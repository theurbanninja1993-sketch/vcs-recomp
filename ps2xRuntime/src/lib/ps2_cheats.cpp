#include "runtime/ps2_cheats.h"

#include "raylib.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <deque>
#include <iostream>
#include <mutex>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

extern std::atomic<bool> g_ps2SettingsMenuOpen; // ps2_host_settings.cpp

namespace
{
    const Ps2Cheat *g_cheats = nullptr;
    int g_count = 0;

    // The combo being played: one entry per button, each held for kDown
    // VBlanks and released for kUp before the next (the games read the pad
    // at 30 fps, so every press must last more than one of their frames).
    constexpr uint64_t kDown = 6, kUp = 6;
    std::mutex g_mutex;
    std::deque<uint32_t> g_queue;
    uint64_t g_stepStart = 0;
    bool g_stepDown = false;

    uint32_t buttonBit(const std::string &name)
    {
        static const std::pair<const char *, uint32_t> kNames[] = {
            {"up", 0x0010},   {"right", 0x0020},    {"down", 0x0040},   {"left", 0x0080},  {"l2", 0x0100},
            {"r2", 0x0200},   {"l1", 0x0400},       {"r1", 0x0800},     {"triangle", 0x1000},
            {"circle", 0x2000}, {"cross", 0x4000}, {"square", 0x8000}};
        for (const auto &[n, bit] : kNames)
            if (name == n)
                return bit;
        return 0u;
    }
}

void ps2CheatsRegister(const Ps2Cheat *cheats, int count)
{
    g_cheats = cheats;
    g_count = count;
}

int ps2CheatsCount()
{
    return g_count;
}

const Ps2Cheat *ps2CheatsAt(int index)
{
    return (index >= 0 && index < g_count) ? &g_cheats[index] : nullptr;
}

void ps2CheatsActivate(int index)
{
    const Ps2Cheat *cheat = ps2CheatsAt(index);
    if (cheat == nullptr)
        return;
    std::lock_guard<std::mutex> lock(g_mutex);
    std::string combo = cheat->combo, name;
    for (size_t i = 0; i <= combo.size(); ++i)
    {
        const char c = i < combo.size() ? combo[i] : ',';
        if (c == ',')
        {
            if (const uint32_t bit = buttonBit(name))
                g_queue.push_back(bit);
            name.clear();
        }
        else if (c != ' ')
            name += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    g_queue.push_back(0u); // a gap before the next cheat
    std::cerr << "[cheats] " << cheat->name << std::endl;
}

bool ps2CheatsBusy()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    return !g_queue.empty();
}

extern std::atomic<bool> g_ps2DumpRamRequest; // ps2_pad.cpp (F8)

uint32_t ps2CheatsInjectedButtons(uint64_t vsyncTick)
{
    // PS2X_CHEAT_TEST=<vsync>:<index>[,...] (scripted tests): activate cheat
    // <index> at that VBlank, with a RAM snapshot (as F8) 60 VBlanks before
    // and 120 after, for checking what it changed.
    {
        static const char *s_test = std::getenv("PS2X_CHEAT_TEST");
        struct Step
        {
            uint64_t at;
            int index;
            int stage; // 0 waiting, 1 snapshot before taken, 2 activated, 3 done
        };
        static std::vector<Step> s_plan = []()
        {
            std::vector<Step> plan;
            if (s_test == nullptr)
                return plan;
            std::string all = s_test, item;
            for (size_t i = 0; i <= all.size(); ++i)
                if (i == all.size() || all[i] == ',')
                {
                    const size_t colon = item.find(':');
                    if (colon != std::string::npos)
                        plan.push_back({std::strtoull(item.c_str(), nullptr, 10), std::atoi(item.c_str() + colon + 1), 0});
                    item.clear();
                }
                else
                    item += all[i];
            return plan;
        }();
        for (Step &step : s_plan)
        {
            if (step.stage == 0 && vsyncTick + 60 >= step.at)
            {
                g_ps2DumpRamRequest.store(true);
                step.stage = 1;
            }
            else if (step.stage == 1 && vsyncTick >= step.at)
            {
                ps2CheatsActivate(step.index);
                step.at = vsyncTick + 240; // after its 8 buttons (~100 VBlanks)
                step.stage = 2;
            }
            else if (step.stage == 2 && vsyncTick >= step.at)
            {
                g_ps2DumpRamRequest.store(true);
                step.stage = 3;
            }
        }
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_queue.empty())
        return 0u;
    // Held while the settings menu is open: activated there, it goes in once
    // the menu closes, in view.
    if (g_ps2SettingsMenuOpen.load(std::memory_order_relaxed))
    {
        g_stepStart = 0;
        return 0u;
    }
    if (g_stepStart == 0 || vsyncTick < g_stepStart)
    {
        g_stepStart = vsyncTick;
        g_stepDown = true;
    }
    if (g_stepDown && vsyncTick - g_stepStart >= kDown)
    {
        g_stepDown = false;
        g_stepStart = vsyncTick;
    }
    else if (!g_stepDown && vsyncTick - g_stepStart >= kUp)
    {
        g_queue.pop_front();
        g_stepStart = g_queue.empty() ? 0 : vsyncTick;
        g_stepDown = true;
        if (g_queue.empty())
            return 0u;
    }
    return g_stepDown ? g_queue.front() : 0u;
}

void ps2CheatsHostButtons(uint32_t classicButtonsDown)
{
    // The last buttons pressed (newest last), matched against each combo.
    static uint32_t s_previous = 0;
    static std::deque<uint32_t> s_recent;
    const uint32_t pressed = classicButtonsDown & ~s_previous;
    s_previous = classicButtonsDown;
    if (pressed == 0u || ps2CheatsBusy())
        return;
    for (uint32_t bit = 1u; bit <= 0x8000u; bit <<= 1)
        if (pressed & bit)
            s_recent.push_back(bit);
    while (s_recent.size() > 16u)
        s_recent.pop_front();
    for (int i = 0; i < g_count; ++i)
    {
        std::vector<uint32_t> combo;
        std::string name;
        const std::string text = g_cheats[i].combo;
        for (size_t k = 0; k <= text.size(); ++k)
        {
            const char c = k < text.size() ? text[k] : ',';
            if (c == ',')
            {
                if (const uint32_t bit = buttonBit(name))
                    combo.push_back(bit);
                name.clear();
            }
            else if (c != ' ')
                name += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        if (combo.empty() || s_recent.size() < combo.size())
            continue;
        if (std::equal(combo.begin(), combo.end(), s_recent.end() - static_cast<std::ptrdiff_t>(combo.size())))
        {
            ps2CheatsActivate(i);
            s_recent.clear();
            return;
        }
    }
}

void ps2CheatsTypedKeys()
{
    // The last letters typed; a cheat's word at the end activates it.
    static std::string s_typed;
    for (int c = GetCharPressed(); c > 0; c = GetCharPressed())
    {
        if (c >= 'a' && c <= 'z')
            c -= 32;
        if (c < 'A' || c > 'Z')
            continue;
        s_typed += static_cast<char>(c);
        if (s_typed.size() > 32)
            s_typed.erase(0, s_typed.size() - 32);
        for (int i = 0; i < g_count; ++i)
        {
            const char *word = g_cheats[i].word;
            const size_t n = word ? std::strlen(word) : 0u;
            if (n >= 4 && s_typed.size() >= n && s_typed.compare(s_typed.size() - n, n, word) == 0)
            {
                ps2CheatsActivate(i);
                s_typed.clear();
                break;
            }
        }
    }
}
