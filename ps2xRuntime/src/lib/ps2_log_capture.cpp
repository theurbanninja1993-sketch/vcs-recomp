#include "runtime/ps2_log_capture.h"

#include "ps2_runtime.h"
#include "runtime/ee_scheduler.h"
#include "runtime/ps2_host_settings.h"
#include "runtime/ps2_mods.h"
#include "runtime/ps2_platform.h"

#define XXH_INLINE_ALL
#include "xxhash.h"


#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#define ps2_pipe(fds) _pipe(fds, 1 << 16, _O_BINARY)
#define ps2_dup _dup
#define ps2_dup2 _dup2
#define ps2_read _read
#define ps2_write _write
#define ps2_close _close
#define _fileno_compat _fileno
#include <dbghelp.h>
#else
#include <csignal>
#include <execinfo.h>
#include <fcntl.h>
#include <sys/sysinfo.h>
#include <ucontext.h>
#include <sys/utsname.h>
#include <unistd.h>
#define ps2_pipe(fds) pipe(fds)
#define ps2_dup dup
#define ps2_dup2 dup2
#define ps2_read read
#define ps2_write write
#define ps2_close close
#define _fileno_compat fileno
extern char **environ;
#endif

#ifndef PS2X_SOURCE_REVISION
#define PS2X_SOURCE_REVISION "unknown"
#endif

extern std::atomic<uint64_t> g_ps2PresentedFrameCounter; // ps2_memory.cpp
extern std::atomic<uint64_t> g_ps2AudioFramesUnderrun;   // ps2_audio.cpp
extern std::atomic<bool> g_gsVulkanActive;               // vk_backend.cpp

namespace
{
    std::mutex g_mutex;
    std::string g_tail; // the end of this session's output
    constexpr size_t kTailBytes = 512u * 1024u;
    std::FILE *g_file = nullptr;
    std::filesystem::path g_sessionPath;
    std::string g_commandLine;
    std::atomic<bool> g_started{false};

    std::atomic<double> g_recentFps{0.0};
    std::atomic<double> g_lastFrameTime{0.0};
    std::chrono::steady_clock::time_point g_start = std::chrono::steady_clock::now();

    // Frame-rate history for the report: one sample per second of play (the
    // launch menu left out), the last 5 min. Three rates, because the window's
    // alone cannot tell a slow game from a fast one: the host loop presents at
    // its own rate whether or not the game made a new picture.
    //   window: frames the host presented;
    //   game:   the emulated VBlank clock, 60 at full speed (below it the
    //           whole game runs slow);
    //   drawn:  new pictures the game made (30 is the game's own rate, 60
    //           with the 60 FPS option).
    struct FpsSample
    {
        float window = 0.0f, game = 0.0f, drawn = 0.0f;
    };
    std::mutex g_fpsMutex;
    std::vector<FpsSample> g_fpsHistory;
    std::atomic<double> g_recentGameFps{0.0};
    std::atomic<double> g_recentDrawnFps{0.0};

    // The launch menu (settings before the game starts) holds the game thread,
    // so no frames and no audio come while it is open. Kept apart so neither
    // reads as a stuck or slow game.
    std::atomic<double> g_launchMenuSeconds{0.0};
    std::atomic<uint64_t> g_launchMenuUnderrun{0};

    std::atomic<PS2Runtime *> g_runtime{nullptr};

    const char *statusName(EeThreadStatus s)
    {
        switch (s)
        {
        case EeThreadStatus::Running: return "running";
        case EeThreadStatus::Ready: return "ready";
        case EeThreadStatus::Waiting: return "waiting";
        case EeThreadStatus::WaitingSuspended: return "waiting+suspended";
        case EeThreadStatus::Suspended: return "suspended";
        case EeThreadStatus::Dormant: return "dormant";
        }
        return "?";
    }

    const char *waitName(EeWaitReason r)
    {
        switch (r)
        {
        case EeWaitReason::None: return "";
        case EeWaitReason::Sleep: return "sleep";
        case EeWaitReason::Semaphore: return "semaphore";
        case EeWaitReason::EventFlag: return "event flag";
        case EeWaitReason::VSync: return "vsync";
        case EeWaitReason::External: return "external";
        case EeWaitReason::Mpeg: return "mpeg";
        }
        return "?";
    }

    // What the game's threads are doing: the kernel snapshot the F1 debugger
    // shows (published by the scheduler under its own small lock, so this
    // cannot hang on a stuck game thread; when the game is stuck it is the
    // state it stopped in).
    std::string describeGameState()
    {
        PS2Runtime *runtime = g_runtime.load(std::memory_order_acquire);
        if (runtime == nullptr)
            return "  (not available yet)\n";
        const EeKernelSnapshot snap = runtime->eeScheduler().snapshot();
        char line[256];
        std::string text;
        std::snprintf(line, sizeof(line),
                      "  scheduler update %llu, EE cycle %llu, running thread %d, executing game code: %s\n"
                      "  last PC 0x%08X RA 0x%08X SP 0x%08X\n",
                      static_cast<unsigned long long>(snap.sequence), static_cast<unsigned long long>(snap.eeCycle),
                      snap.runningThreadId, runtime->eeScheduler().isExecutingGuest() ? "yes" : "no",
                      runtime->m_debugPc.load(std::memory_order_relaxed), runtime->m_debugRa.load(std::memory_order_relaxed),
                      runtime->m_debugSp.load(std::memory_order_relaxed));
        text += line;
        for (const EeThreadSnapshot &t : snap.threads)
        {
            if (t.status == EeThreadStatus::Dormant)
                continue;
            std::snprintf(line, sizeof(line), "  thread %2d prio %3d %-17s %s%s%s pc 0x%08X ra 0x%08X entry 0x%08X\n", t.id,
                          t.currentPriority, statusName(t.status), waitName(t.waitReason),
                          t.waitReason == EeWaitReason::Semaphore || t.waitReason == EeWaitReason::EventFlag ? " #" : "",
                          t.waitReason == EeWaitReason::Semaphore || t.waitReason == EeWaitReason::EventFlag
                              ? std::to_string(t.waitId).c_str()
                              : "",
                          t.pc, t.ra, t.entry);
            text += line;
        }
        for (const EeSemaphoreSnapshot &s : snap.semaphores)
            if (s.waiters > 0)
            {
                std::snprintf(line, sizeof(line), "  semaphore %d: count %d/%d, %u waiting\n", s.id, s.count, s.maxCount,
                              s.waiters);
                text += line;
            }
        return text;
    }

    char g_perfPath[1024] = {};
    std::atomic<bool> g_perfOn{false};

    double secondsNow()
    {
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - g_start).count();
    }

    std::string timestamp(const char *format)
    {
        const std::time_t t = std::time(nullptr);
        std::tm tm{};
#if defined(_WIN32)
        localtime_s(&tm, &t);
#else
        localtime_r(&t, &tm);
#endif
        char text[64];
        std::strftime(text, sizeof(text), format, &tm);
        return text;
    }

    void append(const char *data, size_t size)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_file != nullptr)
        {
            std::fwrite(data, 1, size, g_file);
            std::fflush(g_file); // on disk now: a freeze or crash keeps it
        }
        g_tail.append(data, size);
        if (g_tail.size() > kTailBytes + kTailBytes / 4)
            g_tail.erase(0, g_tail.size() - kTailBytes);
    }

    void note(const std::string &text)
    {
        const std::string line = text + "\n";
        append(line.data(), line.size());
    }

    // Copies the pipe that stdout/stderr now write to into the log, and on to
    // the original stream when there was one (a terminal, a redirect).
    void pumpThread(int readFd, int originalFd)
    {
        char buffer[4096];
        for (;;)
        {
            const int n = static_cast<int>(ps2_read(readFd, buffer, sizeof(buffer)));
            if (n <= 0)
                break;
            append(buffer, static_cast<size_t>(n));
            if (originalFd >= 0)
                (void)ps2_write(originalFd, buffer, static_cast<unsigned>(n));
        }
    }

    // The game's VBlank count and its new-picture count, 0 before the
    // runtime is known.
    void readGameCounters(uint64_t &vblanks, uint64_t &pictures)
    {
        vblanks = pictures = 0;
        if (PS2Runtime *runtime = g_runtime.load(std::memory_order_acquire))
        {
            vblanks = runtime->eeScheduler().currentVSyncTick();
            pictures = runtime->gs().latchedPresentationFrameId();
        }
    }

    // The game presents frames all the time (menus, loading screens and
    // pauses included), so none for a while means the game thread is stuck,
    // except while the launch menu holds it.
    void watchdogThread()
    {
        uint64_t lastFrame = g_ps2PresentedFrameCounter.load(std::memory_order_relaxed);
        uint64_t secondStart = lastFrame, vblankStart = 0, pictureStart = 0;
        readGameCounters(vblankStart, pictureStart);
        double lastChange = secondsNow(), secondTime = lastChange, lastTick = lastChange;
        bool stalled = false, seenFrames = false, stuckNoted = false;
        for (;;)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            const double now = secondsNow();
            const uint64_t frame = g_ps2PresentedFrameCounter.load(std::memory_order_relaxed);
            if (g_ps2LaunchMenuPending.load(std::memory_order_relaxed))
            {
                // Not a stall and not play: count it apart and start the
                // frame-rate second afresh once the game starts.
                g_launchMenuSeconds.store(g_launchMenuSeconds.load(std::memory_order_relaxed) + (now - lastTick),
                                          std::memory_order_relaxed);
                g_launchMenuUnderrun.store(g_ps2AudioFramesUnderrun.load(std::memory_order_relaxed),
                                           std::memory_order_relaxed);
                lastTick = now;
                lastFrame = secondStart = frame;
                readGameCounters(vblankStart, pictureStart);
                lastChange = secondTime = now;
                continue;
            }
            lastTick = now;
            if (frame != lastFrame)
            {
                if (stalled)
                    note("[watchdog] frames resumed after " + std::to_string(static_cast<int>(now - lastChange)) +
                         " s (frame " + std::to_string(frame) + ")");
                stalled = false;
                seenFrames = true;
                lastFrame = frame;
                lastChange = now;
                g_lastFrameTime.store(now, std::memory_order_relaxed);
            }
            else if (seenFrames && !stalled && now - lastChange >= 5.0)
            {
                stalled = true;
                note("[watchdog] no new frame for 5 s at frame " + std::to_string(frame) + " (" +
                     timestamp("%H:%M:%S") + "); audio gaps so far " +
                     std::to_string(g_ps2AudioFramesUnderrun.load(std::memory_order_relaxed) / 48u) + " ms" +
                     ". The game thread looks stuck - please send this log. Game state:\n" + describeGameState());
                stuckNoted = false;
            }
            else if (stalled && !stuckNoted && now - lastChange >= 20.0)
            {
                // Again later: the same PCs mean blocked; moved ones, a loop.
                stuckNoted = true;
                note("[watchdog] still no new frame after 20 s. Game state now:\n" + describeGameState());
            }
            {
                // PS2X_REPORT_AFTER=<s>: write a debug report once, that many
                // seconds into play (tests, and players without the F2 menu).
                static const double s_reportAfter = []
                {
                    const char *v = std::getenv("PS2X_REPORT_AFTER");
                    return v != nullptr ? std::atof(v) : 0.0;
                }();
                static bool s_reported = false;
                if (s_reportAfter > 0.0 && !s_reported &&
                    now - g_launchMenuSeconds.load(std::memory_order_relaxed) >= s_reportAfter)
                {
                    s_reported = true;
                    std::string error;
                    if (ps2WriteDebugReport("Window: (report written by PS2X_REPORT_AFTER)\n", error).empty())
                        note("[debug] PS2X_REPORT_AFTER: " + error);
                }
            }
            if (now - secondTime >= 1.0)
            {
                // Keep the scheduler's snapshot fresh: it publishes one only
                // when asked, and a stuck game thread no longer can.
                if (!stalled)
                    if (PS2Runtime *runtime = g_runtime.load(std::memory_order_acquire))
                        (void)runtime->eeScheduler().snapshot();
                uint64_t vblanks = 0, pictures = 0;
                readGameCounters(vblanks, pictures);
                const double span = now - secondTime;
                const double fps = static_cast<double>(frame - secondStart) / span;
                // The counters only go up; a reset (a new runtime) reads as 0.
                const double gameFps = vblanks >= vblankStart ? static_cast<double>(vblanks - vblankStart) / span : 0.0;
                const double drawnFps =
                    pictures >= pictureStart ? static_cast<double>(pictures - pictureStart) / span : 0.0;
                g_recentFps.store(fps, std::memory_order_relaxed);
                g_recentGameFps.store(gameFps, std::memory_order_relaxed);
                g_recentDrawnFps.store(drawnFps, std::memory_order_relaxed);
                secondStart = frame;
                vblankStart = vblanks;
                pictureStart = pictures;
                secondTime = now;
                std::lock_guard<std::mutex> lock(g_fpsMutex);
                g_fpsHistory.push_back(
                    {static_cast<float>(fps), static_cast<float>(gameFps), static_cast<float>(drawnFps)});
                if (g_fpsHistory.size() > 300)
                    g_fpsHistory.erase(g_fpsHistory.begin());
            }
        }
    }

    // ---- Crash reports -------------------------------------------------
    // Written from the crash itself, so only simple calls: the paths are
    // prepared at startup, the text goes out with raw writes.
    char g_crashText[1024];      // logs/crash-<start time>.txt
    char g_crashDump[1024];      // logs/crash-<start time>.dmp (Windows)
    char g_crashRevision[128];
    std::atomic<bool> g_crashing{false};

    void crashWrite(int fd, const char *text)
    {
        (void)ps2_write(fd, text, static_cast<unsigned>(std::strlen(text)));
    }

    void crashWriteHex(int fd, const char *label, uint64_t value)
    {
        char line[96];
        std::snprintf(line, sizeof(line), "%s0x%016llx\n", label, static_cast<unsigned long long>(value));
        crashWrite(fd, line);
    }

    // The end of the session log (already on disk; this copy is for one file
    // to send).
    void crashWriteTail(int fd)
    {
        crashWrite(fd, "\n== Log (end) ==\n");
        if (g_mutex.try_lock())
        {
            const size_t keep = std::min<size_t>(g_tail.size(), 64u * 1024u);
            (void)ps2_write(fd, g_tail.data() + g_tail.size() - keep, static_cast<unsigned>(keep));
            g_mutex.unlock();
        }
        else
            crashWrite(fd, "(log busy at the crash; see session-latest.log)\n");
    }

    // The crash report so far, into the session log too: RecompLauncher sends
    // the newest .log with a crash report, not our .txt.
    void crashCopyIntoLog()
    {
        if (g_file == nullptr)
            return;
#if defined(_WIN32)
        const int in = _open(g_crashText, _O_RDONLY | _O_BINARY);
#else
        const int in = open(g_crashText, O_RDONLY);
#endif
        if (in < 0)
            return;
        const int out = _fileno_compat(g_file);
        crashWrite(out, "\n========== CRASH ==========\n");
        char buffer[4096];
        int n;
        while ((n = static_cast<int>(ps2_read(in, buffer, sizeof(buffer)))) > 0)
            (void)ps2_write(out, buffer, static_cast<unsigned>(n));
        crashWrite(out, "===========================\n");
        ps2_close(in);
    }

    void crashNoteInLog(const char *what)
    {
        if (g_file != nullptr)
        {
            char line[1400];
            std::snprintf(line, sizeof(line), "\n[crash] %s - report: %s\n", what, g_crashText);
            (void)ps2_write(_fileno_compat(g_file), line, static_cast<unsigned>(std::strlen(line)));
        }
    }

#if defined(_WIN32)
    const char *exceptionName(DWORD code)
    {
        switch (code)
        {
        case EXCEPTION_ACCESS_VIOLATION: return "access violation";
        case EXCEPTION_STACK_OVERFLOW: return "stack overflow";
        case EXCEPTION_ILLEGAL_INSTRUCTION: return "illegal instruction";
        case EXCEPTION_INT_DIVIDE_BY_ZERO: return "integer divide by zero";
        case EXCEPTION_PRIV_INSTRUCTION: return "privileged instruction";
        case EXCEPTION_IN_PAGE_ERROR: return "in-page error (file or disk read failed)";
        case EXCEPTION_ARRAY_BOUNDS_EXCEEDED: return "array bounds exceeded";
        case EXCEPTION_DATATYPE_MISALIGNMENT: return "misaligned data";
        case 0xC0000409: return "stack buffer overrun / fail-fast";
        case 0xE06D7363: return "unhandled C++ exception";
        default: return "exception";
        }
    }

    // "module.dll+0x1234" for a code address.
    void crashWriteAddress(int fd, const char *prefix, uint64_t address)
    {
        HMODULE module = nullptr;
        char name[MAX_PATH] = "?";
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCSTR>(address), &module) &&
            module != nullptr)
        {
            char full[MAX_PATH];
            if (GetModuleFileNameA(module, full, MAX_PATH))
            {
                const char *slash = std::strrchr(full, '\\');
                std::snprintf(name, sizeof(name), "%s", slash ? slash + 1 : full);
            }
        }
        char line[400];
        std::snprintf(line, sizeof(line), "%s0x%016llx  %s+0x%llx\n", prefix, static_cast<unsigned long long>(address),
                      name,
                      static_cast<unsigned long long>(module ? address - reinterpret_cast<uint64_t>(module) : 0));
        crashWrite(fd, line);
    }

    LONG WINAPI crashFilter(EXCEPTION_POINTERS *info)
    {
        if (g_crashing.exchange(true))
            return EXCEPTION_CONTINUE_SEARCH;
        const EXCEPTION_RECORD *rec = info->ExceptionRecord;
        const int fd = _open(g_crashText, _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY, 0644);
        if (fd >= 0)
        {
            crashWrite(fd, "PS2Recomp crash report\nSource revision: ");
            crashWrite(fd, g_crashRevision);
            char line[256];
            std::snprintf(line, sizeof(line), "\nThread: %lu\n\nException 0x%08lX: %s", GetCurrentThreadId(),
                          static_cast<unsigned long>(rec->ExceptionCode), exceptionName(rec->ExceptionCode));
            crashWrite(fd, line);
            if (rec->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && rec->NumberParameters >= 2)
            {
                std::snprintf(line, sizeof(line), " (%s address 0x%llx)",
                              rec->ExceptionInformation[0] == 0 ? "reading" : rec->ExceptionInformation[0] == 1 ? "writing"
                                                                                                               : "executing",
                              static_cast<unsigned long long>(rec->ExceptionInformation[1]));
                crashWrite(fd, line);
            }
            crashWrite(fd, "\n");
            crashWriteAddress(fd, "At: ", reinterpret_cast<uint64_t>(rec->ExceptionAddress));
#if defined(_M_X64) || defined(__x86_64__)
            const CONTEXT *c = info->ContextRecord;
            crashWrite(fd, "\n== Registers ==\n");
            crashWriteHex(fd, "RIP ", c->Rip);
            crashWriteHex(fd, "RSP ", c->Rsp);
            crashWriteHex(fd, "RBP ", c->Rbp);
            crashWriteHex(fd, "RAX ", c->Rax);
            crashWriteHex(fd, "RBX ", c->Rbx);
            crashWriteHex(fd, "RCX ", c->Rcx);
            crashWriteHex(fd, "RDX ", c->Rdx);
            crashWriteHex(fd, "RSI ", c->Rsi);
            crashWriteHex(fd, "RDI ", c->Rdi);
            crashWriteHex(fd, "R8  ", c->R8);
            crashWriteHex(fd, "R9  ", c->R9);
            crashWriteHex(fd, "R10 ", c->R10);
            crashWriteHex(fd, "R11 ", c->R11);
            crashWriteHex(fd, "R12 ", c->R12);
            crashWriteHex(fd, "R13 ", c->R13);
            crashWriteHex(fd, "R14 ", c->R14);
            crashWriteHex(fd, "R15 ", c->R15);
            // Stack: unwind from the crash with the x64 unwind tables.
            crashWrite(fd, "\n== Stack ==\n");
            CONTEXT walk = *c;
            for (int frame = 0; frame < 64 && walk.Rip != 0; ++frame)
            {
                char prefix[16];
                std::snprintf(prefix, sizeof(prefix), "#%-2d ", frame);
                crashWriteAddress(fd, prefix, walk.Rip);
                DWORD64 imageBase = 0;
                PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(walk.Rip, &imageBase, nullptr);
                if (fn == nullptr)
                {
                    // A leaf function: the return address is on top of the stack.
                    if (IsBadReadPtr(reinterpret_cast<void *>(walk.Rsp), 8))
                        break;
                    walk.Rip = *reinterpret_cast<DWORD64 *>(walk.Rsp);
                    walk.Rsp += 8;
                    continue;
                }
                void *handlerData = nullptr;
                DWORD64 establisher = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, walk.Rip, fn, &walk, &handlerData, &establisher, nullptr);
            }
#endif
            _close(fd);
            crashCopyIntoLog();
            const int tail = _open(g_crashText, _O_WRONLY | _O_APPEND | _O_BINARY);
            if (tail >= 0)
            {
                crashWriteTail(tail);
                _close(tail);
            }
        }
        // A minidump for a debugger, through dbghelp.dll (part of Windows).
        if (HMODULE dbghelp = LoadLibraryA("dbghelp.dll"))
        {
            using DumpFn = BOOL(WINAPI *)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE, PMINIDUMP_EXCEPTION_INFORMATION,
                                          PMINIDUMP_USER_STREAM_INFORMATION, PMINIDUMP_CALLBACK_INFORMATION);
            if (auto dump = reinterpret_cast<DumpFn>(GetProcAddress(dbghelp, "MiniDumpWriteDump")))
            {
                HANDLE file = CreateFileA(g_crashDump, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (file != INVALID_HANDLE_VALUE)
                {
                    MINIDUMP_EXCEPTION_INFORMATION mei{GetCurrentThreadId(), info, FALSE};
                    dump(GetCurrentProcess(), GetCurrentProcessId(), file,
                         static_cast<MINIDUMP_TYPE>(MiniDumpWithThreadInfo | MiniDumpWithIndirectlyReferencedMemory), &mei,
                         nullptr, nullptr);
                    CloseHandle(file);
                }
            }
        }
        crashNoteInLog(exceptionName(rec->ExceptionCode));
        return EXCEPTION_CONTINUE_SEARCH; // Windows' own error handling after this
    }
#else
    const char *signalName(int sig)
    {
        switch (sig)
        {
        case SIGSEGV: return "SIGSEGV (invalid memory access)";
        case SIGBUS: return "SIGBUS (bad memory access)";
        case SIGFPE: return "SIGFPE (arithmetic error)";
        case SIGILL: return "SIGILL (illegal instruction)";
        case SIGABRT: return "SIGABRT (aborted)";
        default: return "signal";
        }
    }

    void crashSignal(int sig, siginfo_t *info, void *uc)
    {
        if (!g_crashing.exchange(true))
        {
            const int fd = open(g_crashText, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd >= 0)
            {
                crashWrite(fd, "PS2Recomp crash report\nSource revision: ");
                crashWrite(fd, g_crashRevision);
                crashWrite(fd, "\n\nSignal: ");
                crashWrite(fd, signalName(sig));
                crashWrite(fd, "\n");
                crashWriteHex(fd, "Fault address: ", reinterpret_cast<uint64_t>(info->si_addr));
#if defined(__x86_64__)
                const auto *ctx = static_cast<const ucontext_t *>(uc);
                crashWriteHex(fd, "RIP: ", static_cast<uint64_t>(ctx->uc_mcontext.gregs[REG_RIP]));
                crashWriteHex(fd, "RSP: ", static_cast<uint64_t>(ctx->uc_mcontext.gregs[REG_RSP]));
#else
                (void)uc;
#endif
                crashWrite(fd, "\n== Stack ==\n");
                void *frames[64];
                const int count = backtrace(frames, 64);
                backtrace_symbols_fd(frames, count, fd);
                close(fd);
                crashCopyIntoLog();
                const int tail = open(g_crashText, O_WRONLY | O_APPEND);
                if (tail >= 0)
                {
                    crashWriteTail(tail);
                    close(tail);
                }
            }
            crashNoteInLog(signalName(sig));
        }
        // The normal ending (core dump, exit status) after the report.
        signal(sig, SIG_DFL);
        raise(sig);
    }
#endif

    void installCrashHandler()
    {
        const std::string stamp = timestamp("%Y%m%d-%H%M%S");
        const std::filesystem::path dir = ps2LogDirectory();
        std::snprintf(g_crashText, sizeof(g_crashText), "%s", (dir / ("crash-" + stamp + ".txt")).string().c_str());
        std::snprintf(g_crashDump, sizeof(g_crashDump), "%s", (dir / ("crash-" + stamp + ".dmp")).string().c_str());
        std::snprintf(g_crashRevision, sizeof(g_crashRevision), "%s", PS2X_SOURCE_REVISION);
#if defined(_WIN32)
        SetUnhandledExceptionFilter(crashFilter);
#else
        // On its own stack, so a stack overflow can still be reported.
        static std::vector<char> s_altStack(64 * 1024);
        stack_t ss{};
        ss.ss_sp = s_altStack.data();
        ss.ss_size = s_altStack.size();
        sigaltstack(&ss, nullptr);
        void *warm[1];
        (void)backtrace(warm, 1); // loads libgcc now, not inside the handler
        struct sigaction action{};
        action.sa_sigaction = crashSignal;
        action.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigemptyset(&action.sa_mask);
        for (const int sig : {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT})
            sigaction(sig, &action, nullptr);
#endif
    }

    std::string readFile(const std::filesystem::path &path)
    {
        std::ifstream in(path, std::ios::binary);
        std::stringstream ss;
        ss << in.rdbuf();
        return ss.str();
    }

    std::string osDescription()
    {
#if defined(_WIN32)
        // RtlGetVersion reports the real build (GetVersionEx is capped by the
        // manifest).
        using RtlGetVersionFn = LONG(WINAPI *)(OSVERSIONINFOW *);
        OSVERSIONINFOW info{};
        info.dwOSVersionInfoSize = sizeof(info);
        if (HMODULE ntdll = GetModuleHandleA("ntdll.dll"))
            if (auto fn = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion")))
                fn(&info);
        std::string text = "Windows " + std::to_string(info.dwMajorVersion) + "." + std::to_string(info.dwMinorVersion) +
                           " build " + std::to_string(info.dwBuildNumber);
        // Wine / Proton say so here.
        if (HMODULE ntdll = GetModuleHandleA("ntdll.dll"))
            if (auto wine = reinterpret_cast<const char *(*)()>(GetProcAddress(ntdll, "wine_get_version")))
                text += " (Wine " + std::string(wine()) + ")";
        return text;
#else
        std::string text;
        const std::string release = readFile("/etc/os-release");
        const size_t at = release.find("PRETTY_NAME=");
        if (at != std::string::npos)
        {
            std::string name = release.substr(at + 12, release.find('\n', at) - at - 12);
            name.erase(std::remove(name.begin(), name.end(), '"'), name.end());
            text = name;
        }
        utsname u{};
        if (uname(&u) == 0)
            text += std::string(text.empty() ? "" : ", ") + u.sysname + " " + u.release + " " + u.machine;
        return text.empty() ? "Linux" : text;
#endif
    }

    std::string cpuDescription()
    {
        std::string name;
#if defined(_WIN32)
        HKEY key;
        if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", 0, KEY_READ, &key) ==
            ERROR_SUCCESS)
        {
            char value[256] = {};
            DWORD size = sizeof(value) - 1;
            if (RegQueryValueExA(key, "ProcessorNameString", nullptr, nullptr, reinterpret_cast<LPBYTE>(value), &size) ==
                ERROR_SUCCESS)
                name = value;
            RegCloseKey(key);
        }
#else
        const std::string info = readFile("/proc/cpuinfo");
        const size_t at = info.find("model name");
        if (at != std::string::npos)
        {
            const size_t colon = info.find(':', at);
            name = info.substr(colon + 2, info.find('\n', colon) - colon - 2);
        }
#endif
        while (!name.empty() && name.back() == ' ')
            name.pop_back();
        return (name.empty() ? std::string("unknown CPU") : name) + ", " +
               std::to_string(std::thread::hardware_concurrency()) + " threads";
    }

    std::string memoryDescription()
    {
#if defined(_WIN32)
        MEMORYSTATUSEX status{};
        status.dwLength = sizeof(status);
        if (GlobalMemoryStatusEx(&status))
            return std::to_string(status.ullTotalPhys >> 20) + " MiB total, " + std::to_string(status.ullAvailPhys >> 20) +
                   " MiB free";
#else
        struct sysinfo info{};
        if (sysinfo(&info) == 0)
            return std::to_string((static_cast<uint64_t>(info.totalram) * info.mem_unit) >> 20) + " MiB total, " +
                   std::to_string((static_cast<uint64_t>(info.freeram) * info.mem_unit) >> 20) + " MiB free";
#endif
        return "unknown";
    }

    // PS2X_* switches in the environment: anything a developer turned on.
    std::string debugSwitches()
    {
        std::string text;
#if defined(_WIN32)
        char **env = _environ;
#else
        char **env = environ;
#endif
        for (; env != nullptr && *env != nullptr; ++env)
            if (std::strncmp(*env, "PS2X_", 5) == 0)
                text += std::string("  ") + *env + "\n";
        return text.empty() ? "  (none)\n" : text;
    }
}

void ps2LogCaptureStart(int argc, char **argv)
{
    if (g_started.exchange(true))
        return;
    for (int i = 0; i < argc; ++i)
        g_commandLine += std::string(i ? " " : "") + (argv[i] ? argv[i] : "");

    std::error_code ec;
    const std::filesystem::path dir = ps2LogDirectory();
    g_sessionPath = dir / "session-latest.log";
    if (std::filesystem::exists(g_sessionPath, ec))
        std::filesystem::rename(g_sessionPath, dir / "session-previous.log", ec);
    g_file = std::fopen(g_sessionPath.string().c_str(), "wb");

    note("PS2Recomp session log, " + timestamp("%Y-%m-%d %H:%M:%S") + ", source " PS2X_SOURCE_REVISION);
    note("Command line: " + g_commandLine);

    // stdout/stderr into a pipe that the pump copies to the log. The Windows
    // GUI build starts without them; NUL gives them descriptors first.
#if defined(_WIN32)
    if (_fileno(stdout) < 0)
        (void)std::freopen("NUL", "w", stdout);
    if (_fileno(stderr) < 0)
        (void)std::freopen("NUL", "w", stderr);
    const bool hadConsole = GetStdHandle(STD_ERROR_HANDLE) != nullptr &&
                            GetStdHandle(STD_ERROR_HANDLE) != INVALID_HANDLE_VALUE;
#else
    const bool hadConsole = true;
#endif
    int fds[2];
    if (ps2_pipe(fds) != 0)
        return;
    const int originalErr = hadConsole ? ps2_dup(_fileno_compat(stderr)) : -1;
    std::fflush(stdout);
    std::fflush(stderr);
    ps2_dup2(fds[1], _fileno_compat(stdout));
    ps2_dup2(fds[1], _fileno_compat(stderr));
    ps2_close(fds[1]);
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    std::setvbuf(stdout, nullptr, _IOLBF, 4096);
    std::thread(pumpThread, fds[0], originalErr).detach();
    std::thread(watchdogThread).detach();
    if (std::getenv("PS2X_NO_CRASH_HANDLER") == nullptr) // for running under a debugger
        installCrashHandler();
    // PS2X_CRASH_TEST=1: crash on purpose 5 s in (testing the crash report).
    if (std::getenv("PS2X_CRASH_TEST") != nullptr)
        std::thread([]()
                    {
                        std::this_thread::sleep_for(std::chrono::seconds(5));
                        note("[debug] PS2X_CRASH_TEST: crashing now");
                        volatile int *bad = nullptr;
                        *bad = 1;
                    })
            .detach();
}

void ps2LogSetRuntime(PS2Runtime *runtime)
{
    g_runtime.store(runtime, std::memory_order_release);
}

std::filesystem::path ps2LogLastCrashReport()
{
    // The newest crash-*.txt not from this run.
    std::filesystem::path best;
    std::filesystem::file_time_type bestTime{};
    std::error_code ec;
    for (const auto &entry : std::filesystem::directory_iterator(ps2LogDirectory(), ec))
    {
        const std::string name = entry.path().filename().string();
        if (name.rfind("crash-", 0) != 0 || entry.path().extension() != ".txt" || entry.path().string() == g_crashText)
            continue;
        const auto when = entry.last_write_time(ec);
        if (best.empty() || when > bestTime)
        {
            best = entry.path();
            bestTime = when;
        }
    }
    return best;
}

std::filesystem::path ps2LogDirectory()
{
    std::filesystem::path dir = ps2ConfigDirectory() / "logs";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir;
}

std::string ps2LogCaptureTail(size_t maxBytes)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_tail.size() <= maxBytes)
        return g_tail;
    return g_tail.substr(g_tail.size() - maxBytes);
}

std::string ps2WriteDebugReport(const std::string &displayInfo, std::string &error)
{
    const std::filesystem::path path = ps2LogDirectory() / ("report-" + timestamp("%Y%m%d-%H%M%S") + ".txt");
    std::ofstream out(path, std::ios::binary);
    if (!out)
    {
        error = "cannot write " + path.string();
        return {};
    }
    const PS2Runtime::IoPaths &io = PS2Runtime::getIoPaths();
    std::error_code ec;
    out << "PS2Recomp debug report, " << timestamp("%Y-%m-%d %H:%M:%S") << "\n\n";
    out << "== Build ==\n";
    out << "Source revision: " PS2X_SOURCE_REVISION "\n";
    out << "Built: " __DATE__ " " __TIME__ "\n";
#if defined(_WIN32)
    out << "Platform: Windows build\n";
#else
    out << "Platform: Linux build\n";
#endif
    out << "Command line: " << g_commandLine << "\n";
    {
        // Which game and disc: the US releases by name, and a hash of the
        // executable so a different region or a modified image shows.
        const std::string elf = readFile(io.elfPath);
        const std::string name = io.elfPath.filename().string();
        const char *game = name == "SLUS_214.23" ? "Liberty City Stories (USA)"
                           : name == "SLUS_215.90" ? "Vice City Stories (USA)"
                                                   : "unrecognised";
        char hash[24];
        std::snprintf(hash, sizeof(hash), "%016llx",
                      static_cast<unsigned long long>(XXH3_64bits(elf.data(), elf.size())));
        out << "Game: " << game << ", " << name << " (" << elf.size() << " bytes, xxh3 " << hash << ")\n";
        out << "Game executable: " << io.elfPath.string() << "\n";
    }
    out << "Game folder: " << io.cdRoot.string() << "\n";
    out << "Config folder: " << ps2ConfigDirectory().string() << "\n\n";

    out << "== System ==\n";
    out << "OS: " << osDescription() << "\n";
    out << "CPU: " << cpuDescription() << "\n";
    out << "Memory: " << memoryDescription() << "\n";
    out << "GPU: " << ps2HostSettingsGpuInfo() << "\n";
    out << "Renderer: " << (g_gsVulkanActive.load(std::memory_order_relaxed) ? "Vulkan (experimental)"
                             : ps2HostSettingsGpuRenderer()                    ? "GPU"
                                                                               : "CPU (software)") << "\n";
    out << displayInfo << "\n";

    out << "== Performance ==\n";
    {
        uint64_t vblanks = 0, pictures = 0;
        readGameCounters(vblanks, pictures);
        const double menu = g_launchMenuSeconds.load(std::memory_order_relaxed);
        out << "Session time: " << static_cast<int>(secondsNow()) << " s";
        if (menu >= 1.0)
            out << " (" << static_cast<int>(menu) << " s of it in the launch menu, before the game started)";
        out << "\nFrames presented: " << g_ps2PresentedFrameCounter.load(std::memory_order_relaxed)
            << ", new pictures: " << pictures << ", game VBlanks: " << vblanks << "\n";
    }
    out << "Rates: window = frames the host presented; game = the emulated VBlank clock, 60 at full speed "
           "(below 60 the whole game runs slow); drawn = new pictures the game made (30 is the game's own "
           "rate, 60 with the 60 FPS option)\n";
    out << "Last second: window " << g_recentFps.load(std::memory_order_relaxed) << ", game "
        << g_recentGameFps.load(std::memory_order_relaxed) << ", drawn "
        << g_recentDrawnFps.load(std::memory_order_relaxed) << " fps; since the last frame: "
        << ps2LogSecondsSinceFrame() << " s\n";
    {
        // The counter is missing 48 kHz sample frames, not events.
        const uint64_t total = g_ps2AudioFramesUnderrun.load(std::memory_order_relaxed);
        const uint64_t menu = std::min(total, g_launchMenuUnderrun.load(std::memory_order_relaxed));
        out << "Audio gaps: " << static_cast<double>(total - menu) / 48000.0
            << " s of silence filled in during play (loading screens add some)";
        if (menu != 0u)
            out << ", plus " << static_cast<double>(menu) / 48000.0 << " s while the launch menu was open";
        out << "\n";
    }
    {
        std::lock_guard<std::mutex> lock(g_fpsMutex);
        if (!g_fpsHistory.empty())
        {
            const auto summary = [&](const char *name, float FpsSample::*rate)
            {
                float lo = g_fpsHistory[0].*rate, hi = lo, sum = 0.0f;
                for (const FpsSample &sample : g_fpsHistory)
                {
                    lo = std::min(lo, sample.*rate);
                    hi = std::max(hi, sample.*rate);
                    sum += sample.*rate;
                }
                out << "  " << name << ": min " << lo << ", average " << sum / static_cast<float>(g_fpsHistory.size())
                    << ", max " << hi << " fps\n";
            };
            const auto perSecond = [&](const char *name, float FpsSample::*rate)
            {
                out << "Per second, " << name << " (oldest first):";
                for (size_t i = 0; i < g_fpsHistory.size(); ++i)
                    out << (i % 20 == 0 ? "\n  " : " ") << static_cast<int>(g_fpsHistory[i].*rate + 0.5f);
                out << "\n";
            };
            out << "Last " << g_fpsHistory.size() << " s of play:\n";
            summary("game  ", &FpsSample::game);
            summary("drawn ", &FpsSample::drawn);
            summary("window", &FpsSample::window);
            perSecond("game", &FpsSample::game);
            perSecond("drawn", &FpsSample::drawn);
            perSecond("window", &FpsSample::window);
        }
    }
    out << "\n== Game state ==\n" << describeGameState();
    out << "\n== Mods ==\n";
    if (ps2Mods().empty())
        out << "  (none)\n";
    for (const PS2ModInfo &mod : ps2Mods())
        out << "  " << mod.name << (mod.enabled ? "" : " (disabled)") << ": " << mod.textures << " textures, "
            << mod.patches << " patches\n";
    out << "\n== Debug switches ==\n" << debugSwitches();
    out << "\n== settings.ini ==\n" << readFile(ps2HostSettingsPath()) << "\n";
    out << "== Log (end of this session; the whole log: " << g_sessionPath.filename().string() << ") ==\n";
    out << ps2LogCaptureTail(256u * 1024u);
    if (!out)
    {
        error = "writing " + path.string() + " failed";
        return {};
    }
    note("[debug] report written: " + path.string());
    return path.string();
}

void ps2PerfRecordingSet(bool on)
{
    if (on && !g_perfOn.load())
    {
        const std::string path = (ps2LogDirectory() / ("perf-" + timestamp("%Y%m%d-%H%M%S") + ".txt")).string();
        std::snprintf(g_perfPath, sizeof(g_perfPath), "%s", path.c_str());
        if (std::FILE *f = std::fopen(g_perfPath, "w"))
        {
            std::fprintf(f, "# Frame timings, one line every 5 s (the first line has nothing to compare with).\n"
                            "# fps/frameMs: the window; gameFps: the game's VBlank rate; drawnFps: new pictures.\n"
                            "# runs: how many host frames each picture stayed up (1 = every frame new at 60).\n");
            std::fclose(f);
        }
        g_perfOn.store(true);
        note("[debug] recording frame timings to " + path);
    }
    else if (!on && g_perfOn.exchange(false))
        note(std::string("[debug] frame timings saved: ") + g_perfPath);
}

bool ps2PerfRecordingOn()
{
    return g_perfOn.load(std::memory_order_relaxed);
}

const char *ps2PerfLogPath()
{
    static const char *s_env = std::getenv("PS2X_PERF_LOG");
    if (s_env != nullptr && *s_env != '\0')
        return s_env;
    return g_perfOn.load(std::memory_order_relaxed) ? g_perfPath : nullptr;
}

double ps2ThreadCpuSeconds()
{
#if defined(_WIN32)
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user))
        return 0.0;
    const auto ticks = [](const FILETIME &t) { return (static_cast<uint64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime; };
    return (ticks(kernel) + ticks(user)) * 1e-7;
#else
    timespec t{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
#endif
}

double ps2LogRecentFps()
{
    return g_recentFps.load(std::memory_order_relaxed);
}

double ps2LogSecondsSinceFrame()
{
    const double last = g_lastFrameTime.load(std::memory_order_relaxed);
    return last > 0.0 ? secondsNow() - last : 0.0;
}

std::filesystem::path ps2LogSessionPath()
{
    return g_sessionPath;
}
