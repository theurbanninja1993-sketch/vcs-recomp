// See ps2_perf_overlay.h. Runs on the host thread.
#include "runtime/ps2_perf_overlay.h"
#include "runtime/ps2_platform.h"

#include "raylib.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdio>
#include <functional>
#include <thread>
#include <vector>

uint32_t ps2PerfItemsFromNames(const std::string &names)
{
    uint32_t items = 0;
    for (size_t start = 0; start <= names.size();)
    {
        const size_t comma = std::min(names.find(',', start), names.size());
        for (const PS2PerfItemInfo &item : kPerfItems)
            if (names.compare(start, comma - start, item.name) == 0)
                items |= item.bit;
        start = comma + 1u;
    }
    return items;
}

std::string ps2PerfItemsToNames(uint32_t items)
{
    std::string names;
    for (const PS2PerfItemInfo &item : kPerfItems)
        if ((items & item.bit) != 0u)
            names += (names.empty() ? "" : ",") + std::string(item.name);
    return names;
}

namespace
{
    constexpr size_t kHistory = 1000, kGraph = 180;

    struct Overlay
    {
        double lastDraw = -1.0, sampleAt = -1.0, pictureAt = -1.0;
        PS2PerfFrame last, sample;
        uint64_t windows = 0;
        std::array<float, kHistory> times{}; // ms between different pictures
        size_t count = 0, next = 0, sampleCount = 0;
        double cpu = 0.0;
        int shownFps = 0, gameFps = 0, drawnFps = 0, windowFps = 0, lowFps = 0;
        double meanMs = 0.0, worstMs = 0.0, cpuShare = 0.0;
        size_t memoryMb = 0;

        float back(size_t n) const { return times[(next + kHistory - 1u - n) % kHistory]; } // 0: the latest
    };

    void takeSample(Overlay &o, const PS2PerfFrame &frame, double now)
    {
        const double elapsed = now - o.sampleAt;
        const auto rate = [&](uint64_t to, uint64_t from)
        { return to >= from ? static_cast<int>(static_cast<double>(to - from) / elapsed + 0.5) : 0; };
        o.shownFps = rate(frame.shown, o.sample.shown);
        o.gameFps = rate(frame.vblanks, o.sample.vblanks);
        o.drawnFps = rate(frame.drawn, o.sample.drawn);
        o.windowFps = static_cast<int>(static_cast<double>(o.windows) / elapsed + 0.5);
        o.windows = 0;

        double sum = 0.0, worst = 0.0;
        const size_t count = std::min(o.sampleCount, o.count);
        for (size_t i = 0; i < count; ++i)
        {
            sum += o.back(i);
            worst = std::max<double>(worst, o.back(i));
        }
        o.meanMs = count != 0u ? sum / static_cast<double>(count) : 0.0;
        o.worstMs = worst;
        o.sampleCount = 0;

        std::vector<float> sorted(o.times.begin(), o.times.begin() + static_cast<std::ptrdiff_t>(o.count));
        const size_t slowest = std::max<size_t>(1u, sorted.size() / 100u);
        o.lowFps = 0;
        if (sorted.size() >= 100u)
        {
            std::partial_sort(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(slowest), sorted.end(), std::greater<float>());
            double ms = 0.0;
            for (size_t i = 0; i < slowest; ++i)
                ms += sorted[i];
            o.lowFps = static_cast<int>(1000.0 * static_cast<double>(slowest) / ms + 0.5);
        }

        const double cpu = ps2ProcessCpuSeconds();
        o.cpuShare = 100.0 * (cpu - o.cpu) / elapsed / std::max(1u, std::thread::hardware_concurrency());
        o.cpu = cpu;
        o.memoryMb = ps2ProcessResidentMb();
        o.sample = frame;
        o.sampleAt = now;
    }
}

void ps2PerfOverlayDraw(uint32_t items, const PS2PerfFrame &frame)
{
    static Overlay o;
    const double now = GetTime();
    if (o.lastDraw < 0.0 || now - o.lastDraw > 1.0) // just switched on
    {
        o = Overlay{};
        o.sampleAt = o.pictureAt = now;
        o.sample = o.last = frame;
        o.cpu = ps2ProcessCpuSeconds();
    }
    o.lastDraw = now;
    ++o.windows;
    if (frame.shown != o.last.shown)
    {
        o.times[o.next] = static_cast<float>((now - o.pictureAt) * 1000.0);
        o.next = (o.next + 1u) % kHistory;
        o.count = std::min(o.count + 1u, kHistory);
        ++o.sampleCount;
        o.pictureAt = now;
    }
    o.last = frame;
    if (now - o.sampleAt >= 0.5)
        takeSample(o, frame, now);

    const int size = std::max(20, GetScreenHeight() / 54), line = size + size / 5, left = size / 2;
    int y = size / 2;
    const auto text = [&](uint32_t item, Color color, const char *what)
    {
        if ((items & item) == 0u)
            return;
        DrawText(what, left + 1, y + 1, size, Color{0, 0, 0, 200});
        DrawText(what, left, y, size, color);
        y += line;
    };
    text(kPerfShown, SKYBLUE, TextFormat("shown %d fps", o.shownFps));
    text(kPerfGame, LIME, TextFormat("game %d fps", o.gameFps));
    text(kPerfDrawn, ORANGE, TextFormat("drawn %d fps", o.drawnFps));
    text(kPerfWindow, RAYWHITE, TextFormat("window %d fps", o.windowFps));
    text(kPerfLow, GOLD, o.lowFps != 0 ? TextFormat("1%% low %d fps", o.lowFps) : "1% low ...");
    text(kPerfFrameTime, RAYWHITE, TextFormat("frame time %.1f ms, longest %.1f", o.meanMs, o.worstMs));
    text(kPerfSmooth, SKYBLUE, !frame.smooth        ? "smooth motion off"
                               : frame.between == 0u ? "smooth motion paused"
                                                     : TextFormat("smooth motion +%d fps", std::max(0, o.shownFps - o.drawnFps)));
    if (frame.width != 0u)
        text(kPerfResolution, RAYWHITE, TextFormat("%ux%u (%ux), window %dx%d", frame.width, frame.height, frame.scale, GetScreenWidth(), GetScreenHeight()));
    else
        text(kPerfResolution, RAYWHITE, TextFormat("window %dx%d", GetScreenWidth(), GetScreenHeight()));
    text(kPerfProcessor, RAYWHITE, TextFormat("processor %.0f%%", o.cpuShare));
    text(kPerfMemory, RAYWHITE, TextFormat("memory %.1f GB", static_cast<double>(o.memoryMb) / 1024.0));
    if ((items & kPerfGraph) != 0u)
    {
        // To 40 ms; the line is 16.7 ms, a picture of 60.
        const int bar = std::max(1, size / 14), width = static_cast<int>(kGraph) * bar, height = size * 3;
        const float perMs = static_cast<float>(height) / 40.0f;
        y += size / 5;
        DrawRectangle(left, y, width, height, Color{0, 0, 0, 140});
        for (size_t i = 0; i < std::min(kGraph, o.count); ++i)
        {
            const float ms = o.back(i);
            const int tall = std::clamp(static_cast<int>(ms * perMs + 0.5f), 1, height);
            DrawRectangle(left + width - static_cast<int>(i + 1u) * bar, y + height - tall, bar, tall, ms > 34.0f ? RED : ms > 20.0f ? ORANGE : LIME);
        }
        DrawRectangle(left, y + height - static_cast<int>(16.7f * perMs), width, 1, Color{255, 255, 255, 120});
    }
}
