#include "runtime/gs/gs_thread_sampler.h"

std::atomic<const char *> g_ps2SamplerPhase{nullptr};

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{
    constexpr int kMaxFrames = 24;

    std::string moduleName(DWORD64 address, std::unordered_map<HMODULE, std::string> &names)
    {
        HMODULE module = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                reinterpret_cast<LPCWSTR>(address), &module) ||
            module == nullptr)
            return "?";
        auto it = names.find(module);
        if (it != names.end())
            return it->second;
        char path[MAX_PATH] = {};
        GetModuleFileNameA(module, path, MAX_PATH);
        std::string name = path;
        const size_t slash = name.find_last_of("\\/");
        if (slash != std::string::npos)
            name = name.substr(slash + 1);
        names.emplace(module, name);
        return name;
    }

    void samplerLoop(HANDLE target, DWORD64 stackLow, DWORD64 stackHigh, std::string path, std::string label)
    {
        const DWORD64 exeBase = reinterpret_cast<DWORD64>(GetModuleHandleW(nullptr));
        std::unordered_map<HMODULE, std::string> names;
        std::unordered_map<std::string, uint64_t> leafModules;
        std::unordered_map<DWORD64, uint64_t> leafExe, firstExe, secondExe;
        uint64_t samples = 0;
        // PS2X_GSGPU_SAMPLE_DEPTH: frames to unwind (1: just where the thread is).
        const char *depthEnv = std::getenv("PS2X_GSGPU_SAMPLE_DEPTH");
        const int maxFrames = depthEnv != nullptr ? std::clamp(std::atoi(depthEnv), 1, kMaxFrames) : 1;
        std::unordered_map<std::string, uint64_t> phaseModules;
        std::unordered_map<std::string, uint64_t> dllLeaves;
        // Inside a DLL: the first word on the stack that points into the exe's code,
        // usually the return address of the exe function that called into it (a
        // stack scan, not an unwind, which was not reliable under Wine).
        std::unordered_map<std::string, uint64_t> dllCallers;
        // <file>.timeline: per ~1000 samples (about a second), the window's busiest
        // phases and exe leaves, appended - so a burst is not averaged into the run.
        std::unordered_map<std::string, uint64_t> windowPhases;
        std::unordered_map<DWORD64, uint64_t> windowLeaves;
        const DWORD windowStart = GetTickCount();
        FILE *timeline = std::fopen((path + ".timeline").c_str(), "w");
        DWORD64 exeCodeBegin = exeBase, exeCodeEnd = exeBase;
        {
            const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(exeBase);
            const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(exeBase + dos->e_lfanew);
            exeCodeBegin = exeBase + nt->OptionalHeader.BaseOfCode;
            exeCodeEnd = exeCodeBegin + nt->OptionalHeader.SizeOfCode;
        }
        for (;;)
        {
            Sleep(1);
            // Nothing that can take a lock (the heap included) while the target
            // is suspended: it may be holding it.
            DWORD64 frames[kMaxFrames];
            int count = 0;
            DWORD64 scannedCaller = 0;
            if (SuspendThread(target) == static_cast<DWORD>(-1))
                return; // the thread is gone
            const char *phase = g_ps2SamplerPhase.load(std::memory_order_relaxed);
            CONTEXT context{};
            context.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
            if (GetThreadContext(target, &context))
            {
                // Every read of the target's stack stays inside its stack region: an
                // unwind that goes wrong must end the walk, not fault the process.
                auto onStack = [&](DWORD64 address)
                { return address >= stackLow && address + 8u <= stackHigh && (address & 7u) == 0u; };
                if (context.Rip < exeCodeBegin || context.Rip >= exeCodeEnd)
                    for (DWORD64 at = context.Rsp & ~7ull, i = 0; i < 48u && onStack(at); ++i, at += 8u)
                    {
                        const DWORD64 word = *reinterpret_cast<const DWORD64 *>(at);
                        if (word >= exeCodeBegin && word < exeCodeEnd)
                        {
                            scannedCaller = word;
                            break;
                        }
                    }
                for (; count < maxFrames && context.Rip != 0 && onStack(context.Rsp); ++count)
                {
                    frames[count] = context.Rip;
                    if (count + 1 == maxFrames)
                    {
                        ++count;
                        break;
                    }
                    DWORD64 imageBase = 0;
                    PRUNTIME_FUNCTION function = RtlLookupFunctionEntry(context.Rip, &imageBase, nullptr);
                    if (function == nullptr)
                    {
                        // A leaf function: the return address is at the stack top.
                        context.Rip = *reinterpret_cast<DWORD64 *>(context.Rsp);
                        context.Rsp += 8;
                        continue;
                    }
                    const DWORD64 rspBefore = context.Rsp;
                    PVOID handlerData = nullptr;
                    DWORD64 establisher = 0;
                    RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, context.Rip, function, &context, &handlerData,
                                     &establisher, nullptr);
                    if (context.Rsp <= rspBefore) // frames only go up the stack
                        break;
                }
            }
            ResumeThread(target);
            if (count == 0)
                continue;
            ++samples;
            const std::string leafModule = moduleName(frames[0], names);
            leafModules[leafModule]++;
            {
                // Leaf offset inside a DLL, to resolve against its exports.
                HMODULE module = nullptr;
                if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                       reinterpret_cast<LPCWSTR>(frames[0]), &module) &&
                    module != nullptr && reinterpret_cast<DWORD64>(module) != exeBase)
                {
                    char text[96];
                    std::snprintf(text, sizeof(text), "%s+%llx %s", leafModule.c_str(),
                                  static_cast<unsigned long long>(frames[0] - reinterpret_cast<DWORD64>(module)),
                                  phase != nullptr ? phase : "none");
                    dllLeaves[text]++;
                    if (scannedCaller != 0u)
                    {
                        std::snprintf(text, sizeof(text), "%s<-%llx %s", leafModule.c_str(),
                                      static_cast<unsigned long long>(scannedCaller - exeBase), phase != nullptr ? phase : "none");
                        dllCallers[text]++;
                    }
                }
            }
            phaseModules[std::string(phase != nullptr ? phase : "none") + " " + leafModule]++;
            windowPhases[std::string(phase != nullptr ? phase : "none") + "/" + leafModule]++;
            if (moduleName(frames[0], names) == moduleName(exeBase, names))
                windowLeaves[frames[0] - exeBase]++;
            if (timeline != nullptr && samples % 1000u == 0u)
            {
                std::vector<std::pair<uint64_t, std::string>> rows;
                for (const auto &[key, value] : windowPhases)
                    rows.emplace_back(value, key);
                std::sort(rows.rbegin(), rows.rend());
                std::fprintf(timeline, "t=%.1f", (GetTickCount() - windowStart) / 1000.0);
                for (size_t i = 0; i < rows.size() && i < 8u; ++i)
                    std::fprintf(timeline, " %s=%llu", rows[i].second.c_str(), static_cast<unsigned long long>(rows[i].first));
                std::vector<std::pair<uint64_t, DWORD64>> leaves;
                for (const auto &[key, value] : windowLeaves)
                    leaves.emplace_back(value, key);
                std::sort(leaves.rbegin(), leaves.rend());
                std::fprintf(timeline, " |");
                for (size_t i = 0; i < leaves.size() && i < 6u; ++i)
                    std::fprintf(timeline, " %llx=%llu", static_cast<unsigned long long>(leaves[i].second),
                                 static_cast<unsigned long long>(leaves[i].first));
                std::fprintf(timeline, "\n");
                std::fflush(timeline);
                windowPhases.clear();
                windowLeaves.clear();
            }
            const std::string exeName = moduleName(exeBase, names);
            int exeSeen = 0;
            for (int i = 0; i < count && exeSeen < 2; ++i)
            {
                if (moduleName(frames[i], names) != exeName)
                    continue;
                const DWORD64 rva = frames[i] - exeBase;
                if (i == 0)
                    leafExe[rva]++;
                (exeSeen == 0 ? firstExe : secondExe)[rva]++;
                ++exeSeen;
            }
            if (samples % 2000u == 0u)
            {
                FILE *out = std::fopen(path.c_str(), "w");
                if (out == nullptr)
                    continue;
                std::fprintf(out, "label %s\nsamples %llu\nexe %s\n", label.c_str(),
                             static_cast<unsigned long long>(samples), exeName.c_str());
                auto dump = [&](const char *kind, const auto &map)
                {
                    std::vector<std::pair<uint64_t, std::string>> rows;
                    for (const auto &[key, value] : map)
                    {
                        char text[64];
                        if constexpr (std::is_same_v<std::decay_t<decltype(key)>, std::string>)
                            std::snprintf(text, sizeof(text), "%s", key.c_str());
                        else
                            std::snprintf(text, sizeof(text), "%llx", static_cast<unsigned long long>(key));
                        rows.emplace_back(value, text);
                    }
                    std::sort(rows.rbegin(), rows.rend());
                    for (size_t i = 0; i < rows.size() && i < 400u; ++i)
                        std::fprintf(out, "%s %s %llu\n", kind, rows[i].second.c_str(),
                                     static_cast<unsigned long long>(rows[i].first));
                };
                dump("module", leafModules);
                dump("phase", phaseModules);
                dump("dllleaf", dllLeaves);
                dump("dllcaller", dllCallers);
                dump("leaf", leafExe);
                dump("first", firstExe);
                dump("second", secondExe);
                std::fclose(out);
            }
        }
    }
}

void ps2StartThreadSampler(const char *label)
{
    const char *path = std::getenv("PS2X_GSGPU_SAMPLE");
    if (path == nullptr || *path == '\0')
        return;
    HANDLE self = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &self,
                         THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0))
        return;
    // This thread's stack region (stacks grow down from its top).
    MEMORY_BASIC_INFORMATION region{};
    const DWORD64 here = reinterpret_cast<DWORD64>(&region);
    if (VirtualQuery(&region, &region, sizeof(region)) == 0)
        return;
    const DWORD64 stackHigh = reinterpret_cast<DWORD64>(region.BaseAddress) + region.RegionSize;
    const DWORD64 stackLow = here > (8u << 20) ? here - (8u << 20) : 0u; // generous: frames below `here` come and go
    std::thread(samplerLoop, self, stackLow, stackHigh, std::string(path), std::string(label)).detach();
}
#else
void ps2StartThreadSampler(const char *)
{
}
#endif
