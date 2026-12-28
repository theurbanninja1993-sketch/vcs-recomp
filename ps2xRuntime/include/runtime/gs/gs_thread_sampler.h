#pragma once

// PS2X_GSGPU_SAMPLE=<file> (Windows): samples the calling thread's stack about
// every millisecond from a helper thread and writes a summary to <file> every
// few seconds: which module the thread is in (our exe, the GL driver, the
// system), and the addresses in our exe on its stack, so time spent inside the
// driver is charged to the renderer function that called it. Addresses are
// offsets from the exe's base; resolve them with llvm-nm on the same exe.
// A Windows profiler is not something a player has, and the NVIDIA driver's
// cost cannot be reproduced on the development machine.
void ps2StartThreadSampler(const char *label);

#include <atomic>

// What the sampled thread is doing, set by the renderer's main entry points so a
// sample inside the GL driver is charged to the work that called it (walking
// the stack instead is what the sampler does with PS2X_GSGPU_SAMPLE_DEPTH > 1,
// but suspended-thread unwinding was not reliable under Wine).
extern std::atomic<const char *> g_ps2SamplerPhase;

struct Ps2SamplerPhase
{
    const char *previous;
    // One writer (the sampled thread): a load and a store, no locked exchange,
    // since this runs for every primitive.
    explicit Ps2SamplerPhase(const char *phase) : previous(g_ps2SamplerPhase.load(std::memory_order_relaxed))
    {
        g_ps2SamplerPhase.store(phase, std::memory_order_relaxed);
    }
    ~Ps2SamplerPhase() { g_ps2SamplerPhase.store(previous, std::memory_order_relaxed); }
    Ps2SamplerPhase(const Ps2SamplerPhase &) = delete;
    Ps2SamplerPhase &operator=(const Ps2SamplerPhase &) = delete;
};
