#ifndef PS2_RUNTIME_H
#define PS2_RUNTIME_H

#include <cstring>
#include <chrono>
#include <cstdint>
#include <chrono>
#include <vector>
#include <string>
#include <string_view>
#include <functional>
#if defined(_MSC_VER)
#include <intrin.h>
#elif defined(USE_SSE2NEON)
#include "sse2neon.h"
#else
#include <immintrin.h> // For SSE/AVX instructions
#include <smmintrin.h> // For SSE4.1 instructions
#endif
#include <atomic>
#include <array>
#include <map>
#include <unordered_set>
#include <mutex>
#include <filesystem>
#include <memory>
#include <unordered_map>
#include <unordered_set>

#include "ps2_log.h"
#include "runtime/ps2_address.h"
#include "runtime/gs/ps2_gif_arbiter.h"
#include "runtime/ps2_memory.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_vu1.h"
#include "runtime/ps2_audio.h"
#include "runtime/ps2_pad.h"
#include "runtime/ps2_rom_device.h"
#include "runtime/ps2_vfs.h"
#include "ps2x/iop/iop_types.h"

namespace ps2x::iop
{
    class IopSubsystem;
}

class PS2IopHostAdapter;
class PS2IopTransport;
class IopWorker;
class EeScheduler;
struct EeEvent;

enum PS2Exception
{
    EXCEPTION_TLB_REFILL = 0x02,          // TLB refill/load exception
    EXCEPTION_ADDRESS_ERROR_LOAD = 0x04,  // Address error on load
    EXCEPTION_ADDRESS_ERROR_STORE = 0x05, // Address error on store
    EXCEPTION_SYSCALL = 0x08,             // SYSCALL instruction
    EXCEPTION_BREAKPOINT = 0x09,          // BREAK instruction
    EXCEPTION_RESERVED_INSTRUCTION = 0x0A,
    EXCEPTION_INTEGER_OVERFLOW = 0x0C, // From MIPS spec
    EXCEPTION_TRAP = 0x0D,             // Trap instruction condition met
};

// PS2 CPU context (R5900)
struct R5900Context;

// How generated functions take the guest context. Nothing else touches a running
// function's registers: guest RAM and the runtime's own data never overlap them,
// no callee keeps the pointer, and everything that reads or changes them is handed
// the pointer (syscalls, calls, VU0). Saying so lets the compiler hold guest
// registers in host registers and drop the writes nobody reads; otherwise every
// guest store and every call could read them all. With -DPS2X_PRECISE_GUEST_STATE
// the block is up to date at every instruction, for PS2X_WATCH_WRITE and the like.
#if defined(__clang__)
#define PS2_NOESCAPE __attribute__((noescape))
#else
#define PS2_NOESCAPE
#endif
#if defined(PS2X_PRECISE_GUEST_STATE)
#define PS2_GUEST_CTX R5900Context *
#else
#define PS2_GUEST_CTX PS2_NOESCAPE R5900Context *__restrict
#endif

struct alignas(16) R5900Context
{
    // General Purpose Registers (128-bit)
    __m128i r[32]; // Main registers

    // Control registers
    uint32_t pc;         // Program counter
    uint64_t insn_count; // Instruction counter
    uint64_t hi, lo;     // HI/LO registers for mult/div results
    uint64_t hi1, lo1;   // Secondary HI/LO registers for MULT1/DIV1
    uint32_t sa;         // Shift amount register

    // VU0 registers (when used in macro mode)
    __m128 vu0_vf[32];        // VU0 vector float registers
    uint16_t vi[16];          // VU0 vector integer registers
    float vu0_q;              // VU0 Q register (quotient)
    float vu0_p;              // VU0 P register (EFU result)
    float vu0_i;              // VU0 I register (integer value)
    __m128 vu0_r;             // VU0 R register
    __m128 vu0_acc;           // VU0 ACC accumulator register
    uint16_t vu0_status;      // VU0 status register
    uint32_t vu0_mac_flags;   // VU0 MAC flags
    uint32_t vu0_clip_flags;  // VU0 clipping flags
    uint32_t vu0_clip_flags2; // VU0 clipping flags
    uint32_t vu0_cmsar0;      // VU0 microprogram start address
    uint32_t vu0_cmsar1;      // VU0 microprogram start address
    uint32_t vu0_cmsar2;      // VU0 microprogram start address
    uint32_t vu0_cmsar3;      // VU0 microprogram start address
    uint32_t vu0_vpu_stat;
    uint32_t vu0_vpu_stat2; // extra VPU status (used by CR_VPU_STAT2)
    uint32_t vu0_vpu_stat3; // extra VPU status 3
    uint32_t vu0_vpu_stat4; // extra VPU status 4
    uint32_t vu0_tpc;       // TPC (VU0 PC)
    uint32_t vu0_tpc2;      // second TPC
    uint32_t vu0_fbrst;     // VIF/VU reset register
    uint32_t vu0_fbrst2;    // FBRST2
    uint32_t vu0_fbrst3;    // FBRST3
    uint32_t vu0_fbrst4;    // FBRST4
    uint32_t vu0_itop;
    uint32_t vu0_top;
    uint32_t vu0_info;
    uint32_t vu0_xitop; // VU0 XITOP - input ITOP for VIF/VU sync
    uint32_t vu0_pc;

    float vu0_cf[4]; // VU0 FMAC control floating-point registers

    // COP0 System control registers
    uint32_t cop0_index;
    uint32_t cop0_random;
    uint32_t cop0_entrylo0;
    uint32_t cop0_entrylo1;
    uint32_t cop0_context;
    uint32_t cop0_pagemask;
    uint32_t cop0_wired;
    uint32_t cop0_badvaddr;
    uint32_t cop0_count;
    uint32_t cop0_entryhi;
    uint32_t cop0_compare;
    uint32_t cop0_status;
    uint32_t cop0_cause;
    uint32_t cop0_epc;
    uint32_t cop0_prid;
    uint32_t cop0_config;
    uint32_t cop0_badpaddr;
    uint32_t cop0_debug;
    uint32_t cop0_perf;
    uint32_t cop0_taglo;
    uint32_t cop0_taghi;
    uint32_t cop0_errorepc;

    // LL/SC reservation state (not part of COP0 Status bits).
    uint32_t llbit;
    uint32_t lladdr;

    // Delay slot state tracking
    bool in_delay_slot;
    uint32_t branch_pc;

    // COP2 control registers (VU0 integer + control)
    uint32_t cop2_ccr[32];

    // FPU registers (COP1)
    float f[32];
    float f_acc;    // FPU accumulator
    uint32_t fcr31; // Control/status register

    R5900Context()
    {
        std::memset(this, 0, sizeof(*this));

        // Initialize VU0 registers
        vu0_q = 1.0f; // Q register usually initialized to 1.0

        // Reset COP0 registers
        cop0_random = 47; // Start at maximum value
        // Status as the EE kernel leaves it at handoff. IE (bit 0) and EIE
        // (bit 16) are separate enables and guest code reads both; libkernel's
        // StartThread refuses to run while IE is clear.
        cop0_status = 0x00010001; // EIE | IE
        cop0_prid = 0x00002e20; // CPU ID for R5900

        in_delay_slot = false;
        branch_pc = 0;
    }

    void dump() const
    {
        std::ios_base::fmtflags flags = std::cout.flags();
        std::cout << std::hex << std::setfill('0');
        std::cout << "--- R5900 Context Dump ---\n";
        std::cout << "PC: 0x" << std::setw(8) << pc << "\n";
        std::cout << "HI: 0x" << std::setw(8) << hi << " LO: 0x" << std::setw(8) << lo << "\n";
        std::cout << "HI1:0x" << std::setw(8) << hi1 << " LO1:0x" << std::setw(8) << lo1 << "\n";
        std::cout << "SA: 0x" << std::setw(8) << sa << "\n";
        for (int i = 0; i < 32; ++i)
        {
            std::cout << "R" << std::setw(2) << std::dec << i << ": 0x" << std::hex
                      << std::setw(8) << static_cast<uint32_t>(_mm_extract_epi32(r[i], 3))
                      << std::setw(8) << static_cast<uint32_t>(_mm_extract_epi32(r[i], 2)) << "_"
                      << std::setw(8) << static_cast<uint32_t>(_mm_extract_epi32(r[i], 1))
                      << std::setw(8) << static_cast<uint32_t>(_mm_extract_epi32(r[i], 0)) << "\n";
        }
        std::cout << "Status: 0x" << std::setw(8) << cop0_status
                  << " Cause: 0x" << std::setw(8) << cop0_cause
                  << " EPC: 0x" << std::setw(8) << cop0_epc << "\n";
        std::cout << "--- End Context Dump ---\n";
        std::cout.flags(flags); // Restore format flags
    }

    ~R5900Context() = default;
};

inline uint32_t getRegU32(const R5900Context *ctx, int reg)
{
    // Check if reg is valid (0-31)
    if (reg < 0 || reg > 31)
        return 0;
    if (reg == 0)
        return 0;
    return static_cast<uint32_t>(_mm_extract_epi32(ctx->r[reg], 0));
}

inline void setReturnU32(R5900Context *ctx, uint32_t value)
{
    // R5900 sign-extends 32-bit results into 64-bit GPR, even for unsigned values.
    ctx->r[2] = _mm_set_epi64x(0, static_cast<int64_t>(static_cast<int32_t>(value))); // $v0
}

inline void setReturnS32(R5900Context *ctx, int32_t value)
{
    // Signed 32-bit return should be sign-extended when observed as 64-bit.
    ctx->r[2] = _mm_set_epi64x(0, static_cast<int64_t>(value)); // $v0
}

inline void setReturnU64(R5900Context *ctx, uint64_t value)
{
    // Keep both conventions: full 64-bit value in $v0 and high 32-bit in $v1.
    ctx->r[2] = _mm_set_epi64x(0, static_cast<int64_t>(value));
    ctx->r[3] = _mm_set_epi64x(0, static_cast<int64_t>(static_cast<uint32_t>(value >> 32)));
}

inline constexpr uint32_t PS2_PATH_WATCH_ADDR = 0x01EFFFA0u;
inline constexpr uint32_t PS2_PATH_WATCH_BYTES = 0x200u;

inline uint32_t ps2PathWatchPhysAddr()
{
    return PS2_PATH_WATCH_ADDR & PS2_RAM_MASK;
}

inline uint8_t ps2PathWatchExtractByteFromWrite(uint32_t writeAddr, uint32_t watchAddr, uint64_t valueLo, uint64_t valueHi)
{
    const uint32_t byteIndex = watchAddr - writeAddr;
    if (byteIndex < 8u)
    {
        return static_cast<uint8_t>((valueLo >> (byteIndex * 8u)) & 0xFFu);
    }
    return static_cast<uint8_t>((valueHi >> ((byteIndex - 8u) * 8u)) & 0xFFu);
}

// PS2X_WATCH_BOOL_WRITES: log every guest store of a small value (0/1) into
// the game's data range, with the writing PC. Used to pin down game flags
// (e.g. the display settings the frontend reads back). Debug aid only.
extern bool g_ps2TraceBoolWrites;
extern bool g_ps2WatchGuestStores; // this, or PS2X_WATCH_WRITE
extern std::atomic<uint64_t> g_ps2PresentedFrameCounter;
// Free aim: the host draws a crosshair at the centre of the picture.
extern std::atomic<bool> g_ps2Crosshair;
// When set and true, the IOP (and the sound chip it clocks) runs on game time
// - one VBlank per VBlank - instead of real time. Game-specific: VCS sets it
// to "a cutscene is playing", where the voices must stay with the animation
// even if the emulation falls behind (the price is a gap, not drift).
extern bool (*g_ps2AudioFollowsGameClock)(const uint8_t *rdram);

// PS2X_WATCH_BOOL_WRITES logging (ps2_runtime.cpp). Out of line: with the
// file and the formatting inline, large generated functions stopped inlining
// ps2TraceGuestWrite (every guest store calls it) and called a copy instead.
void ps2LogGuestBoolWrite(uint32_t addr, uint64_t valueLo, const char *op, const R5900Context *ctx);

inline void ps2TraceGuestWrite(uint8_t *rdram,
                               uint32_t guestAddr,
                               uint32_t size,
                               uint64_t valueLo,
                               uint64_t valueHi,
                               const char *op,
                               const R5900Context *ctx)
{
    (void)rdram;
    (void)valueHi;
    if (!g_ps2TraceBoolWrites || size > 4u)
        return;
    const uint32_t addr = guestAddr & PS2_RAM_MASK;
    if (addr < 0x00400000u || addr >= 0x00800000u)
        return; // the game's static data: settings, flags, config
    ps2LogGuestBoolWrite(addr, valueLo, op, ctx);
}

extern uint32_t g_ps2WriteWatchAddr;
extern std::unordered_set<uint32_t> g_ps2WriteWatchSet;
void ps2ReportWatchedWrite(uint32_t addr, uint32_t size, uint64_t value, const R5900Context *ctx, const char *op);

inline void ps2TraceGuestRangeWrite(uint8_t *rdram,
                                    uint32_t guestAddr,
                                    uint32_t size,
                                    const char *op,
                                    const R5900Context *ctx)
{
    (void)rdram;
    // Host-side (HLE) bulk writes into guest memory; see PS2X_WATCH_WRITE.
    bool hit = g_ps2WriteWatchAddr != 0u && (g_ps2WriteWatchAddr - (guestAddr & PS2_RAM_MASK)) < size;
    if (!hit && !g_ps2WriteWatchSet.empty())
        for (uint32_t i = 0; i < size && !hit; ++i)
            hit = g_ps2WriteWatchSet.count((guestAddr & PS2_RAM_MASK) + i) != 0u;
    if (hit)
    {
        ps2ReportWatchedWrite(guestAddr, size, 0u, ctx, op);
    }
}

class PS2Runtime
{
public:
    struct IoPaths
    {
        std::filesystem::path elfPath;
        std::filesystem::path elfDirectory;
        std::filesystem::path hostRoot;
        std::filesystem::path cdRoot;
        std::filesystem::path mcRoot;
        std::filesystem::path cdImage;
    };

    PS2Runtime();
    ~PS2Runtime();

    bool initialize(const char *title = "PS2 Game");
    bool syncCoreSubsystems();
    bool loadELF(const std::string &elfPath);
    void run();

    [[nodiscard]] ps2x::iop::ModuleLoadResult loadIopModule(std::string_view path, const void *arguments = nullptr, uint32_t argumentSize = 0);
    [[nodiscard]] ps2x::iop::ModuleLoadResult loadIopModuleBuffer(uint32_t guestAddress, const void *arguments = nullptr, uint32_t argumentSize = 0);
    [[nodiscard]] bool stopIopModule(int32_t moduleId, int32_t *result = nullptr);
    [[nodiscard]] ps2x::iop::DebugSnapshot iopDebugSnapshot() const;
    uint32_t allocateIopMemory(uint32_t size, uint32_t alignment = 16u);
    bool freeIopMemory(uint32_t address);
    bool readIopMemory(uint32_t address, void *destination, size_t size) const;
    bool writeIopMemory(uint32_t address, const void *source, size_t size);
    bool zeroIopMemory(uint32_t address, size_t size);
    bool isIopMemoryRange(uint32_t address, size_t size) const;

    using DebugUiCallback = void (*)(PS2Runtime &runtime, void *userData);
    void setDebugUiCallbacks(DebugUiCallback initCallback,
                             DebugUiCallback drawCallback,
                             DebugUiCallback shutdownCallback,
                             void *userData);

    using RecompiledFunction = void (*)(uint8_t *, R5900Context *, PS2Runtime *);
    using GuestFunction = void (*)(uint8_t *, PS2_NOESCAPE R5900Context *, PS2Runtime *);
    // A function's own pointer (generated, see callGuest); sorted by address.
    struct GuestCallSlot
    {
        uint32_t address;
        RecompiledFunction *function;
    };
    static void setGuestCallSlots(const GuestCallSlot *slots, uint32_t count) noexcept;

    enum class GuestBranchKind
    {
        DirectJump,
        DirectCall,
        IndirectJump,
        IndirectCall,
        Return,
    };

    enum class MissingFunctionPolicy : uint32_t
    {
        // Strict mode for tests/CI: log the bad target and request the runtime to stop.
        Stop = 0,

        // Debug mode: log once, leave ctx->pc on the bad target, and let the caller unwind.
        ContinueToTarget = 1,

        // Debug mode: same as ContinueToTarget, but triggers a debugger break once on MSVC.
        BreakOnce = 2,

        // Escape hatch only: skip missing calls by returning to fallthrough (it can hide guest bugs)
        SkipCallDebug = 3,
    };

    bool replaceFunction(uint32_t address, RecompiledFunction func);
    // TODO remove this later need to update all tests
    bool registerFunction(uint32_t address, RecompiledFunction func);
    RecompiledFunction lookupFunction(uint32_t address);
    bool hasFunction(uint32_t address) const;
    bool dispatchGuestBranch(uint8_t *rdram,
                             PS2_NOESCAPE R5900Context *ctx,
                             uint32_t targetPc,
                             uint32_t sourcePc,
                             uint32_t fallthroughPc,
                             GuestBranchKind kind,
                             const char *debugName);
    void reportMissingFunction(uint8_t *rdram,
                               R5900Context *ctx,
                               uint32_t targetPc,
                               uint32_t sourcePc,
                               GuestBranchKind kind,
                               const char *debugName);
    void setMissingFunctionPolicy(MissingFunctionPolicy policy);
    MissingFunctionPolicy missingFunctionPolicy() const;
    void resetMissingFunctionReportOnce();

    static const IoPaths &getIoPaths();
    static void setIoPaths(const IoPaths &paths);
    static void configureIoPathsFromElf(const std::string &elfPath);

    void SignalException(PS2_NOESCAPE R5900Context *ctx, PS2Exception exception);

    void executeVU0Microprogram(uint8_t *rdram, PS2_NOESCAPE R5900Context *ctx, uint32_t address);
    void vu0StartMicroProgram(uint8_t *rdram, PS2_NOESCAPE R5900Context *ctx, uint32_t address);
    // For a game's loop over the triangle tests: runs after the call at callPc was
    // decided without the program ("does not touch"), and may move the loop on.
    using Vu0MissHook = void (*)(const uint8_t *rdram, R5900Context *ctx, PS2Runtime &runtime);
    void setVu0MissHook(uint32_t callPc, Vu0MissHook hook)
    {
        m_vu0MissPc = callPc;
        m_vu0MissHook = hook;
    }

public:
    void handleSyscall(uint8_t *rdram, PS2_NOESCAPE R5900Context *ctx);
    void handleSyscall(uint8_t *rdram, PS2_NOESCAPE R5900Context *ctx, uint32_t encodedSyscallId);
    void handleBreak(uint8_t *rdram, PS2_NOESCAPE R5900Context *ctx);

    void handleTrap(uint8_t *rdram, PS2_NOESCAPE R5900Context *ctx);
    void handleTLBR(uint8_t *rdram, PS2_NOESCAPE R5900Context *ctx);
    void handleTLBWI(uint8_t *rdram, PS2_NOESCAPE R5900Context *ctx);
    void handleTLBWR(uint8_t *rdram, PS2_NOESCAPE R5900Context *ctx);
    void handleTLBP(uint8_t *rdram, PS2_NOESCAPE R5900Context *ctx);
    void clearLLBit(PS2_NOESCAPE R5900Context *ctx);
    void configureGuestHeap(uint32_t guestBase, uint32_t guestLimit = PS2_GUEST_RAM_SIZE);
    uint32_t guestMalloc(uint32_t size, uint32_t alignment = 16u);
    uint32_t guestCalloc(uint32_t count, uint32_t size, uint32_t alignment = 16u);
    uint32_t guestRealloc(uint32_t guestAddr, uint32_t newSize, uint32_t alignment = 16u);
    void guestFree(uint32_t guestAddr);
    // Runtime-internal guest buffers (HLE packets, callback data). These come
    // from a reserved arena below the ELF so they never overlap the game's own
    // heap, which starts right after .bss; guestFree() releases either kind.
    uint32_t hleMalloc(uint32_t size, uint32_t alignment = 16u);
    uint32_t guestHeapBase() const;
    uint32_t guestHeapEnd() const;
    uint32_t guestHeapLimit() const;
    uint32_t reserveAsyncCallbackStack(uint32_t size, uint32_t alignment = 16u);

    void drainCompletedDmacHandlers(uint8_t *rdram);
    // Applies finished async VIF1 batches and dispatches their DMAC handlers
    // (EE thread; called from scheduler checkpoints).
    void pollAsyncDma();

    void requestStop();
    bool isStopRequested() const;

    EeScheduler &eeScheduler();
    const EeScheduler &eeScheduler() const;
    void postEeEvent(EeEvent event);
    // EeScheduler::checkpointDue for generated code, which calls it at every
    // backward branch: its inline test (charge the cycles, compare with the
    // scheduler's fast-check limit) without EeScheduler's definition, so the
    // common case is no call - a call there also made loops spill registers.
    [[nodiscard]] bool eeCheckpointDue(uint32_t cycles = 8u) noexcept
    {
        const uint64_t cycle = *m_eeCheckCycle + (cycles != 0u ? cycles : 1u);
        if (cycle < m_eeCheckLimit->load(std::memory_order_relaxed)) [[likely]]
        {
            *m_eeCheckCycle = cycle;
            return false;
        }
        return eeCheckpointDueSlow(cycles);
    }
    bool eeCheckpointDueSlow(uint32_t cycles) noexcept;
    // Before the eeCheckpointDue of a loop that only waits for an interrupt: the
    // cycles of the rounds up to the one that is due, which would all be alike.
    void eeSkipIdleRounds(uint32_t cycles = 8u) noexcept
    {
        const uint64_t cycle = *m_eeCheckCycle;
        const uint64_t limit = m_eeCheckLimit->load(std::memory_order_relaxed);
        if (limit > cycle)
            *m_eeCheckCycle = cycle + (limit - cycle - 1u) / cycles * cycles;
    }

    // A JAL in generated code: dispatchGuestBranch for a call whose target is known,
    // inline. `target` is the function's own pointer, which replaceFunction keeps up
    // to date. False: return to the dispatcher (ctx->pc says where to go on).
    // A stop needs no test here: it makes the next checkpoint due.
    PS2_ALWAYS_INLINE bool callGuest(uint8_t *rdram, PS2_NOESCAPE R5900Context *ctx, RecompiledFunction target, uint32_t targetPc,
                                     uint32_t returnPc)
    {
        ctx->pc = targetPc;
        if (eeCheckpointDue(kGuestCallCycles))
            return false;
        s_guestCalls.pcs[s_guestCalls.count++ % s_guestCalls.pcs.size()] = targetPc;
        uint64_t entrySp;
        std::memcpy(&entrySp, reinterpret_cast<const unsigned char *>(&ctx->r[29]), sizeof(entrySp));
        reinterpret_cast<GuestFunction>(target)(rdram, ctx, this);
        if (ctx->pc == returnPc && !*m_eeUnwindPending) [[likely]]
            return true;
        return guestCallReturned(ctx, targetPc, returnPc, static_cast<uint32_t>(entrySp));
    }
    // The rest of a call's return: the callee stopped, or left the pc alone.
    bool guestCallReturned(PS2_NOESCAPE R5900Context *ctx, uint32_t targetPc, uint32_t returnPc, uint32_t entrySp) noexcept;
    static constexpr uint32_t kGuestCallCycles = 2u;

    // The last guest functions entered, for crash and stall reports.
    struct GuestCallHistory
    {
        std::array<uint32_t, 64> pcs;
        uint64_t count;
    };
    static inline GuestCallHistory s_guestCalls{};
    [[noreturn]] void eeWaitVSyncTicks(uint32_t ticks, uint32_t resumePc);

    struct EeExitHandlerRegistration
    {
        uint32_t function = 0;
        uint32_t argument = 0;
    };
    void addEeExitHandler(int threadId, uint32_t function, uint32_t argument);
    std::vector<EeExitHandlerRegistration> takeEeExitHandlers(int threadId);
    void removeEeExitHandlers(int threadId);
    bool findEeSyscallOverride(uint32_t syscallNumber, uint32_t &handler) const;
    void setEeSyscallOverride(uint8_t *rdram, uint32_t syscallNumber, uint32_t handler);
    void initializeEeKernelState(uint8_t *rdram);

    uint8_t Load8(uint8_t *rdram, PS2_NOESCAPE R5900Context *ctx, uint32_t vaddr);
    uint16_t Load16(uint8_t *rdram, PS2_NOESCAPE R5900Context *ctx, uint32_t vaddr);
    uint32_t Load32(uint8_t *rdram, PS2_NOESCAPE R5900Context *ctx, uint32_t vaddr);
    uint64_t Load64(uint8_t *rdram, PS2_NOESCAPE R5900Context *ctx, uint32_t vaddr);
    __m128i Load128(uint8_t *rdram, PS2_NOESCAPE R5900Context *ctx, uint32_t vaddr);

    void Store8(uint8_t *rdram, PS2_NOESCAPE R5900Context *ctx, uint32_t vaddr, uint8_t value);
    void Store16(uint8_t *rdram, PS2_NOESCAPE R5900Context *ctx, uint32_t vaddr, uint16_t value);
    void Store32(uint8_t *rdram, PS2_NOESCAPE R5900Context *ctx, uint32_t vaddr, uint32_t value);
    void Store64(uint8_t *rdram, PS2_NOESCAPE R5900Context *ctx, uint32_t vaddr, uint64_t value);
    void Store128(uint8_t *rdram, PS2_NOESCAPE R5900Context *ctx, uint32_t vaddr, __m128i value);

    // The same for generated code's inline accesses (READ32 and so on): addresses
    // outside RAM. Without the context (see PS2_GUEST_CTX), and never throwing; an
    // access no memory answers is reported, reads as 0 and the game goes on, which
    // is what it always came down to.
    uint8_t guestLoad8(uint32_t vaddr) noexcept;
    uint16_t guestLoad16(uint32_t vaddr) noexcept;
    uint32_t guestLoad32(uint32_t vaddr) noexcept;
    uint64_t guestLoad64(uint32_t vaddr) noexcept;
    __m128i guestLoad128(uint32_t vaddr) noexcept;
    void guestStore8(uint32_t vaddr, uint8_t value) noexcept;
    void guestStore16(uint32_t vaddr, uint16_t value) noexcept;
    void guestStore32(uint32_t vaddr, uint32_t value) noexcept;
    void guestStore64(uint32_t vaddr, uint64_t value) noexcept;
    void guestStore128(uint32_t vaddr, __m128i value) noexcept;
    // Every guest store, while PS2X_WATCH_WRITE or PS2X_WATCH_BOOL_WRITES is set.
    // The registers it logs can be old (see PS2X_PRECISE_GUEST_STATE).
    void guestStoreWatched(uint32_t addr, uint32_t size, uint64_t valueLo, const char *op) noexcept;
    void kickGifDmaChainFromMMIO(uint8_t *rdram,
                                 R5900Context *ctx,
                                 uint32_t dPcrValue,
                                 uint32_t dStatValue,
                                 uint32_t tadr,
                                 uint32_t chcr);

    static PS2_ALWAYS_INLINE bool isSpecialAddress(uint32_t addr)
    {
        return Ps2IsSpecialAddress(addr);
    }

public:
    inline R5900Context &cpu() { return m_cpuContext; }
    inline const R5900Context &cpu() const { return m_cpuContext; }

    inline PS2Memory &memory() { return m_memory; }
    inline const PS2Memory &memory() const { return m_memory; }

    inline GS &gs() { return m_gs; }
    inline const GS &gs() const { return m_gs; }
    inline GifArbiter &gifArbiter() { return m_gifArbiter; }
    inline const GifArbiter &gifArbiter() const { return m_gifArbiter; }
    inline VU1Interpreter &vu0() { return m_vu0; }
    inline const VU1Interpreter &vu0() const { return m_vu0; }
    inline VU1Interpreter &vu1() { return m_vu1; }
    inline const VU1Interpreter &vu1() const { return m_vu1; }

    inline PS2AudioBackend &audioBackend() { return m_audioBackend; }
    inline const PS2AudioBackend &audioBackend() const { return m_audioBackend; }
    inline PSPadBackend &padBackend() { return m_padBackend; }
    inline const PSPadBackend &padBackend() const { return m_padBackend; }
    inline PS2RomDevice &romDevice() { return m_romDevice; }
    inline const PS2RomDevice &romDevice() const { return m_romDevice; }
    inline PS2Vfs &vfs() { return m_vfs; }
    inline const PS2Vfs &vfs() const { return m_vfs; }

private:
    struct GuestHeapBlock
    {
        uint32_t addr = 0;
        uint32_t size = 0;
        bool free = true;
    };

    static uint32_t alignGuestHeapValue(uint32_t value, uint32_t alignment);
    static bool isGuestHeapAlignmentValid(uint32_t alignment);
    static uint32_t normalizeGuestHeapAlignment(uint32_t alignment);
    uint32_t clampGuestHeapBase(uint32_t guestBase) const;
    uint32_t clampGuestHeapLimit(uint32_t guestLimit) const;
    void resetGuestHeapLocked(uint32_t guestBase, uint32_t guestLimit);
    void ensureGuestHeapInitializedLocked();
    int32_t findGuestHeapBlockIndexLocked(uint32_t guestAddr) const;
    uint32_t allocateGuestBlockLocked(uint32_t size, uint32_t alignment);
    void freeGuestBlockLocked(uint32_t guestAddr);
    void coalesceGuestHeapLocked();
    void HandleIntegerOverflow(R5900Context *ctx);

    [[nodiscard]] ps2x::iop::RpcAbi selectIopRpcAbi(const ps2x::iop::RpcAbiRequest &request) const;
    [[nodiscard]] bool canBindIopRpc(uint32_t sid) const noexcept;
    [[nodiscard]] ps2x::iop::RpcResult handleIopRpc(uint8_t *rdram, R5900Context *ctx, ps2x::iop::RpcRequest request);
    void notifyIopSifTransfer(uint8_t *rdram, const ps2x::iop::SifTransfer &transfer);
    void advanceIopEeCycles(uint64_t eeCycles) noexcept;
    void advanceIopVBlank() noexcept;
    void resetIop();

    friend class PS2IopTransport;
    friend class EeScheduler;

private:
    PS2Memory m_memory;
    GifArbiter m_gifArbiter;
    GS m_gs;
    std::unique_ptr<PS2IopHostAdapter> m_iopHost;
    std::unique_ptr<ps2x::iop::IopSubsystem> m_iopSubsystem;
    // Runs the IOP on its own thread (PS2X_IOP_THREAD=1). Declared after the
    // subsystem so it is destroyed - and its thread joined - first.
    std::unique_ptr<IopWorker> m_iopWorker;
    // Once the first VBlank has been seen the IOP is clocked by real time
    // rather than by the EE's cycles; see advanceIopVBlank.
    bool m_iopClockFromRealTime = false;
    // IOP time follows the VBlank clock (real time), not the EE cycle count
    // (recompiled code over-counts busy stretches): see advanceIopEeCycles.
    uint64_t m_iopEeAllowed = 0; // EE cycles of IOP time real time allows so far
    // When the IOP's allowance was last topped up, so it can be clocked by real
    // time rather than by VBlanks (see advanceIopVBlank).
    std::chrono::steady_clock::time_point m_iopLastReal{};
    PS2AudioBackend m_audioBackend;
    PSPadBackend m_padBackend;
    PS2RomDevice m_romDevice;
    PS2Vfs m_vfs;
    VU1Interpreter m_vu0{VU1Interpreter::Unit::VU0};
    VU1Interpreter m_vu1{VU1Interpreter::Unit::VU1};
    R5900Context m_cpuContext;
    std::unique_ptr<EeScheduler> m_eeScheduler;
    // The scheduler's cycle count and fast-check limit, for eeCheckpointDue
    // (set with the scheduler; before that a limit of 0 sends every check to
    // the full path).
    static inline uint64_t s_noEeCheckCycle = 0u;
    static inline const std::atomic<uint64_t> s_noEeCheckLimit{0u};
    static inline const bool s_noEeUnwind = false;
    const bool *m_eeUnwindPending = &s_noEeUnwind; // EeScheduler::unwindByReturnPending, for callGuest
    uint32_t m_vu0MissPc = 0u; // setVu0MissHook
    Vu0MissHook m_vu0MissHook = nullptr;
    static inline const GuestCallSlot *s_guestCallSlots = nullptr;
    static inline uint32_t s_guestCallSlotCount = 0u;
    static RecompiledFunction *guestCallSlot(uint32_t address) noexcept;
    static void callThroughTable(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    uint64_t *m_eeCheckCycle = &s_noEeCheckCycle;
    const std::atomic<uint64_t> *m_eeCheckLimit = &s_noEeCheckLimit;
    mutable std::mutex m_eeKernelStateMutex;
    std::unordered_map<int, std::vector<EeExitHandlerRegistration>> m_eeExitHandlers;
    std::unordered_map<uint32_t, uint32_t> m_eeSyscallOverrides;
    std::unordered_set<uint32_t> m_eeSyscallMirrorAddresses;
    mutable std::mutex m_guestHeapMutex;
    mutable std::mutex m_asyncCallbackStackMutex;
    std::vector<GuestHeapBlock> m_guestHeapBlocks;
    uint32_t m_guestHeapBase = 0x00100000u;
    uint32_t m_guestHeapEnd = 0x00100000u;
    uint32_t m_guestHeapLimit = PS2_GUEST_RAM_SIZE;
    uint32_t m_guestHeapSuggestedBase = 0x00100000u;
    bool m_guestHeapConfigured = false;
    std::map<uint32_t, uint32_t> m_hleArenaBlocks; // addr -> size, guarded by m_guestHeapMutex
    uint32_t m_asyncCallbackStackFloor = 0x01F00000u;
    uint32_t m_asyncCallbackStackTop = PS2_GUEST_RAM_SIZE;

    std::atomic<uint32_t> m_missingFunctionPolicy{static_cast<uint32_t>(MissingFunctionPolicy::ContinueToTarget)};
    std::atomic<bool> m_missingFunctionReported{false};
    std::atomic<bool> m_stopRequested{false};
    DebugUiCallback m_debugUiInitCallback = nullptr;
    DebugUiCallback m_debugUiDrawCallback = nullptr;
    DebugUiCallback m_debugUiShutdownCallback = nullptr;
    void *m_debugUiUserData = nullptr;
    bool m_debugUiInitialized = false;

public:
    std::atomic<uint32_t> m_debugPc{0};
    std::atomic<uint32_t> m_debugRa{0};
    std::atomic<uint32_t> m_debugSp{0};
    std::atomic<uint32_t> m_debugGp{0};

private:
    struct LoadedModule
    {
        std::string name;
        uint32_t baseAddress;
        size_t size;
        bool active;
    };

    std::vector<LoadedModule> m_loadedModules;
    uint8_t *m_boundRdram = nullptr;
    uint8_t *m_boundGSVram = nullptr;
};

// Generated by ps2xRecomp in ps2xRuntime/src/runner/register_functions.cpp.
extern const uint32_t g_ps2RecompiledFunctionTableBase;
extern const uint32_t g_ps2RecompiledFunctionTableEnd;
extern const uint32_t g_ps2RecompiledFunctionTableSlotCount;
extern PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable[];

#endif // PS2_RUNTIME_H
