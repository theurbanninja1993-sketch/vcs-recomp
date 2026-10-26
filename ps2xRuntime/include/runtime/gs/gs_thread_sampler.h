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
