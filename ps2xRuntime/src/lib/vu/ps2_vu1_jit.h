#ifndef PS2_VU1_JIT_H
#define PS2_VU1_JIT_H

// Inline helpers for recompiled VU1 microprograms (tools/vu1_recomp.cpp).
// Generated code runs on VU1Interpreter's own state, so every helper here
// mirrors the interpreter's behaviour exactly (verified with vu1_replay);
// instruction fields are template/constant arguments.

#include "runtime/ps2_vu1.h"

#include <algorithm>
#include <cmath>
#include <smmintrin.h>
#include <cstdio>
#include <cstring>
#include <limits>
#include <vector>

// Generated programs sit between PS2X_VU1_BEGIN and PS2X_VU1_END. The build
// compiles them a second time with PS2X_VU1_AVX defined: the same programs in
// namespace ps2x_vu1_avx, as AVX code, which the runtime picks when the CPU has
// AVX (VEX encoding alone made them ~6% faster). Only the generated functions
// are retargeted; this header's helpers stay baseline code, so the copies of
// them the linker keeps are safe to run anywhere.
#if defined(PS2X_VU1_AVX) && defined(__clang__)
#define PS2X_VU1_BEGIN                                                                          \
    _Pragma("clang attribute push(__attribute__((target(\"avx\"))), apply_to = function)") \
        namespace ps2x_vu1_avx                                                                  \
    {
#define PS2X_VU1_END \
    }                \
    _Pragma("clang attribute pop")
#elif defined(PS2X_VU1_AVX)
// GCC drops what follows a _Pragma in a macro, so the braces go before them.
#define PS2X_VU1_BEGIN namespace ps2x_vu1_avx { _Pragma("GCC push_options") _Pragma("GCC target(\"avx\")")
#define PS2X_VU1_END } _Pragma("GCC pop_options")
#else
#define PS2X_VU1_BEGIN
#define PS2X_VU1_END
#endif

// Pairs reachable from startPC: `normal` are executed as ordinary pairs (branch
// targets, fall-throughs), `delay` as branch / E-bit delay slots.
void ps2Vu1ProgramPairs(const uint8_t *code, uint32_t codeSize, uint32_t startPC, std::vector<uint32_t> &normal,
                        std::vector<uint32_t> &delay, const uint32_t *roots = nullptr, uint32_t rootCount = 0);

// What a fast loop or block (vu1_recomp) returns when it leaves the work to the
// exact code. With PS2X_VU1_FAST_STATS defined, how often and at which check is
// printed at exit (single-threaded use, tools/vif1_replay.cpp).
#ifdef PS2X_VU1_FAST_STATS
struct Vu1FastSite
{
    const char *function;
    int line;
    unsigned long long count = 0;
    ~Vu1FastSite() { std::printf("fast %s %d %llu\n", function, line, count); }
};
#define PS2X_VU1_FAST_COUNT(kind) ([](const char *function) { static Vu1FastSite site{function, kind}; ++site.count; return 0; }(__func__))
#define PS2X_VU1_REFUSE PS2X_VU1_FAST_COUNT(__LINE__)
#define PS2X_VU1_FAST_ENTER (void)PS2X_VU1_FAST_COUNT(0)
#else
#define PS2X_VU1_REFUSE 0
#define PS2X_VU1_FAST_ENTER (void)0
#endif

struct VU1Jit
{
    using V = VU1Interpreter;

    static constexpr uint8_t lane(uint32_t component) { return static_cast<uint8_t>(1u << (3u - component)); }

    static VU1State &st(V &vu) { return vu.m_state; }

    // PS2 operands: denormals read as signed zero, Inf/NaN as signed FLT_MAX.
    __attribute__((always_inline)) static inline float N(float value)
    {
        uint32_t bits;
        std::memcpy(&bits, &value, 4);
        const uint32_t exponent = bits & 0x7F800000u;
        const uint32_t sign = bits & 0x80000000u;
        // Branch-free selects: these conditions depend on data.
        bits = exponent == 0u ? sign : bits;
        bits = exponent == 0x7F800000u ? (sign | 0x7F7FFFFFu) : bits;
        std::memcpy(&value, &bits, 4);
        return value;
    }

    __attribute__((always_inline)) static inline int32_t floatToInt(float value, float scale)
    {
        const double scaled = static_cast<double>(value) * static_cast<double>(scale);
        if (scaled >= static_cast<double>(std::numeric_limits<int32_t>::max()))
            return std::numeric_limits<int32_t>::max();
        if (scaled <= static_cast<double>(std::numeric_limits<int32_t>::min()))
            return std::numeric_limits<int32_t>::min();
        return static_cast<int32_t>(scaled);
    }

    __attribute__((always_inline)) static inline float f32(uint32_t bits)
    {
        float value;
        std::memcpy(&value, &bits, 4);
        return value;
    }

    // ------------------------------------------------------------ cycles

    // FNV-1a over the 32-bit words of code[start, end): a region's content.
    static inline uint64_t codeHash(const uint8_t *code, uint32_t start, uint32_t end)
    {
        uint64_t hash = 1469598103934665603ull;
        for (uint32_t pc = start; pc + 4u <= end; pc += 4u)
        {
            uint32_t word;
            std::memcpy(&word, code + pc, 4);
            for (int i = 0; i < 4; ++i)
            {
                hash ^= (word >> (8 * i)) & 0xFFu;
                hash *= 1099511628211ull;
            }
        }
        return hash;
    }
    // Which 256-byte chunks of a compiled region still hold the code it was compiled
    // from (bit i: chunk i), recomputed once per code upload. A register jump stays
    // in the region's compiled code when every chunk its target reaches is intact.
    static inline uint64_t regionChunks(V &vu, uint64_t &checkedGeneration, uint64_t &intact, uint32_t start,
                                        uint32_t end, const uint64_t *chunkHashes)
    {
        if (vu.m_compiledCode == nullptr)
            return 0u;
        if (vu.m_lookupGeneration != checkedGeneration)
        {
            checkedGeneration = vu.m_lookupGeneration;
            intact = 0u;
            for (uint32_t i = 0; start + i * 256u < end && i < 64u; ++i)
            {
                const uint32_t from = start + i * 256u;
                const uint32_t to = std::min(end, from + 256u);
                if (codeHash(vu.m_compiledCode, from, to) == chunkHashes[i])
                    intact |= 1ull << i;
            }
        }
        return intact;
    }
    // Whether a compiled region's code is all still loaded, checked once per code
    // upload (the generation counter): then a jump through a register can stay in
    // the region's compiled code instead of handing over to be checked.
    static inline bool regionIntact(V &vu, uint64_t &checkedGeneration, bool &intact, uint32_t start, uint32_t end,
                                    uint64_t hash)
    {
        if (vu.m_compiledCode == nullptr)
            return false;
        // Set by lookupCompiled, which every compiled run goes through; the code
        // cannot change while a program runs.
        const uint64_t generation = vu.m_lookupGeneration;
        if (generation != checkedGeneration)
        {
            checkedGeneration = generation;
            intact = codeHash(vu.m_compiledCode, start, end) == hash;
        }
        return intact;
    }

    __attribute__((always_inline)) static inline uint64_t now(const V &vu) { return vu.m_cycle; }
    __attribute__((always_inline)) static inline void noteFlagless(V &vu) { vu.m_ranFlagless = true; }

    __attribute__((always_inline)) static inline bool atBudget(V &vu, uint64_t cyc, uint64_t budgetEnd) { return cyc >= budgetEnd || vu.m_stopRequested; }

    // Compiled code commits flag entries lazily (syncFlags); before handing
    // back to the interpreter its commit schedule must include them again.
    __attribute__((always_inline)) static inline void leave(V &vu, uint64_t cyc)
    {
        // Generated code keeps the cycle count in a local (`cyc`); it is written
        // back before anything that reads vu.m_cycle and on every exit.
        vu.m_cycle = cyc;
        // The interpreter commits ready flags at the end of every cycle.
        // Lazy compiled flags already ready at this exit must be committed
        // now; leaving them pending makes flushPipelines advance an extra
        // cycle even when all architectural writes have completed.
        syncFlags(vu, cyc);
        if (vu.m_flagCount != 0u)
            vu.m_nextCommitCycle = std::min(vu.m_nextCommitCycle, vu.m_flagPipeline[vu.m_flagHead].readyCycle);
    }
    static inline int ended(V &vu, uint64_t cyc)
    {
        leave(vu, cyc);
        return VU1CompiledEnded;
    }
    static inline int leaveAt(V &vu, uint64_t cyc, uint32_t pc)
    {
        leave(vu, cyc);
        vu.m_state.pc = pc;
        return VU1CompiledContinue;
    }
    // Before reading MAC/status/clip: commit the flag entries ready now.
    // VU1Interpreter::commitFlags, inlined into compiled code.
    __attribute__((always_inline)) static inline void syncFlags(V &vu, uint64_t cyc)
    {
        uint32_t count = vu.m_flagCount, head = vu.m_flagHead;
        if (count == 0u)
            return;
        uint32_t mac = vu.m_state.mac, status = vu.m_state.status, clip = vu.m_state.clip;
        while (count != 0u)
        {
            auto &entry = vu.m_flagPipeline[head];
            if (entry.readyCycle > cyc)
                break;
            if (entry.writesMac)
                mac = entry.mac;
            if (entry.writesStatus)
            {
                const uint32_t current = entry.status & 0xFu;
                status = (status & 0xFF0u) | current | ((current | entry.extraSticky) << 6);
            }
            if (entry.writesSticky)
                status = (status & 0x03Fu) | (entry.status & 0xFC0u);
            if (entry.writesClip)
                clip = entry.clip;
            entry.valid = false;
            head = (head + 1u) & (VU1Interpreter::kMaxFlagEntries - 1u);
            --count;
        }
        vu.m_state.mac = mac;
        vu.m_state.status = status;
        vu.m_state.clip = clip;
        vu.m_flagHead = head;
        vu.m_flagCount = count;
    }
    __attribute__((always_inline)) static inline VU1Interpreter::FlagPipelineEntry *allocFlags(V &vu, uint64_t cyc)
    {
        if (vu.m_flagCount == VU1Interpreter::kMaxFlagEntries)
            syncFlags(vu, cyc); // the interpreter would have committed the ready ones already
        if (vu.m_flagCount == VU1Interpreter::kMaxFlagEntries)
            return nullptr;
        auto &entry = vu.m_flagPipeline[(vu.m_flagHead + vu.m_flagCount++) & (VU1Interpreter::kMaxFlagEntries - 1u)];
        entry.readyCycle = cyc + VU1Interpreter::kFmacLatency;
        entry.issueCycle = cyc;
        entry.mac = entry.status = entry.extraSticky = entry.clip = 0u;
        entry.valid = true;
        entry.writesMac = entry.writesStatus = entry.writesSticky = entry.writesClip = false;
        return &entry;
    }

    static inline int exitAt(V &vu, uint64_t cyc, uint32_t pc)
    {
        leave(vu, cyc);
        vu.m_state.pc = pc;
        return VU1CompiledBudget;
    }

    // Leaving in a branch delay slot: the interpreter finishes the branch.
    static inline int exitInDelaySlot(V &vu, uint64_t cyc, uint32_t pc, bool taken, uint32_t target)
    {
        leave(vu, cyc);
        vu.m_state.pc = pc;
        if (taken)
        {
            vu.m_state.branchPending = true;
            vu.m_state.branchTarget = target;
            vu.m_state.branchDelay = 0u;
        }
        return VU1CompiledBudget;
    }

    // commitReadyPipelines for the fast-commit model (no queued VF/VI/ACC
    // writes): flags, Q, P and stores, in the interpreter's order.
    __attribute__((noinline, cold)) static void commitSlow(V &vu)
    {
        if (vu.m_vfMask | vu.m_viMask | vu.m_accMask)
        {
            vu.commitReadyPipelines();
            return;
        }
        uint64_t next = UINT64_MAX;
        const uint64_t cycle = vu.m_cycle;
        if (vu.m_fdiv.valid)
        {
            if (vu.m_fdiv.readyCycle <= cycle)
            {
                vu.m_state.q = vu.m_fdiv.value;
                const uint32_t currentDi = vu.m_fdiv.statusDi & 0x30u;
                vu.m_state.status = (vu.m_state.status & 0xFCFu) | currentDi | (currentDi << 6);
                vu.m_fdiv = {};
            }
            else
                next = std::min(next, vu.m_fdiv.readyCycle);
        }
        for (uint32_t live = vu.m_efuMask; live != 0u; live &= live - 1u)
        {
            const uint32_t index = static_cast<uint32_t>(__builtin_ctz(live));
            auto &entry = vu.m_efu[index];
            if (entry.readyCycle <= cycle)
            {
                vu.m_state.p = entry.value;
                entry.valid = false;
                vu.m_efuMask &= ~(1u << index);
            }
            else
                next = std::min(next, entry.readyCycle);
        }
        for (uint32_t live = vu.m_storeMask; live != 0u; live &= live - 1u)
        {
            const uint32_t index = static_cast<uint32_t>(__builtin_ctz(live));
            auto &store = vu.m_storePipeline[index];
            if (store.readyCycle > cycle)
            {
                next = std::min(next, store.readyCycle);
                continue;
            }
            if (vu.m_activeVuData && store.address + 16u <= vu.m_activeVuDataSize)
            {
                uint32_t *words = reinterpret_cast<uint32_t *>(vu.m_activeVuData + store.address);
                for (uint32_t c = 0; c < 4u; ++c)
                    if (store.laneMask & lane(c))
                        std::memcpy(&words[c], &store.words[c], 4);
            }
            store.valid = false;
            vu.m_storeMask &= ~(1u << index);
        }
        vu.m_nextCommitCycle = next;
    }

    // Q/P/store commits (flag entries are committed lazily, see syncFlags).
    __attribute__((always_inline)) static inline void commit(V &vu, uint64_t cyc)
    {
        if (__builtin_expect(cyc >= vu.m_nextCommitCycle, 0))
        {
            vu.m_cycle = cyc;
            commitSlow(vu);
        }
    }

    __attribute__((always_inline)) static inline void endCycle(V &vu, uint64_t &cyc)
    {
        ++cyc; // state.cycles is refreshed when run() returns
        commit(vu, cyc);
        if (vu.m_xgkick.active)
        {
            vu.m_cycle = cyc;
            vu.progressXgkick();
        }
    }
    // Programs with FSSET/FCSET keep the interpreter's per-cycle flag commits
    // (FSSET replaces sticky bits, so its order against Q commits matters).
    __attribute__((always_inline)) static inline void endCycleEagerFlags(V &vu, uint64_t &cyc)
    {
        endCycle(vu, cyc);
        syncFlags(vu, cyc);
    }

    // The interpreter's stall loop; false when the budget ran out.
    template <typename Ready>
    __attribute__((always_inline)) static inline bool stall(V &vu, uint64_t &cyc, uint64_t budgetEnd, Ready ready)
    {
        uint64_t r = ready();
        if (__builtin_expect(r <= cyc, 1))
            return cyc < budgetEnd;
        // A stall that ends before the next commit, with no PATH1 transfer in
        // progress: advanceTo would only move the cycle on (its quiet jump,
        // progressXgkick doing nothing), and nothing it commits could change
        // `ready`. The cycle lives in `cyc` here, as in endCycle.
        if (r < budgetEnd && r < vu.m_nextCommitCycle && !vu.m_xgkick.active)
        {
            cyc = r;
            return true;
        }
        vu.m_cycle = cyc;
        while (r > vu.m_cycle)
        {
            if (r >= budgetEnd)
            {
                vu.advanceTo(budgetEnd);
                break;
            }
            vu.advanceTo(r);
            cyc = vu.m_cycle;
            r = ready();
        }
        cyc = vu.m_cycle;
        return cyc < budgetEnd;
    }

    template <uint8_t reg, uint8_t lanes>
    __attribute__((always_inline)) static inline uint64_t vf(const V &vu, uint64_t r)
    {
        if (vu.m_vfRegReady[reg] <= r)
            return r;
        for (uint32_t c = 0; c < 4u; ++c)
            if (lanes & lane(c))
                r = std::max(r, vu.m_vfReady[reg][c]);
        return r;
    }
    template <uint8_t reg>
    __attribute__((always_inline)) static inline uint64_t vi(const V &vu, uint64_t r) { return std::max(r, vu.m_viReady[reg]); }
    template <uint8_t lanes>
    __attribute__((always_inline)) static inline uint64_t acc(const V &vu, uint64_t r)
    {
        for (uint32_t c = 0; c < 4u; ++c)
            if (lanes & lane(c))
                r = std::max(r, vu.m_accReady[c]);
        return r;
    }
    __attribute__((always_inline)) static inline uint64_t fdiv(const V &vu, uint64_t r) { return vu.m_fdiv.valid ? std::max(r, vu.m_fdiv.readyCycle) : r; }
    __attribute__((always_inline)) static inline uint64_t efuResource(const V &vu, uint64_t r) { return std::max(r, vu.m_efuResourceReady); }
    __attribute__((always_inline)) static inline uint64_t waitP(const V &vu, uint64_t r)
    {
        for (const auto &entry : vu.m_efu)
            if (entry.valid)
                r = std::max(r, entry.readyCycle);
        return r;
    }
    __attribute__((always_inline)) static inline uint64_t xgkick(const V &vu, uint64_t cyc, uint64_t r) { return vu.m_xgkick.active ? std::max(r, cyc + 1u) : r; }

    template <uint8_t reg, uint8_t lanes, uint32_t latency>
    __attribute__((always_inline)) static inline void markVf(V &vu, uint64_t cyc)
    {
        const uint64_t ready = cyc + latency;
        for (uint32_t c = 0; c < 4u; ++c)
            if (lanes & lane(c))
                vu.m_vfReady[reg][c] = ready;
        vu.m_vfRegReady[reg] = std::max(vu.m_vfRegReady[reg], ready);
    }
    template <uint8_t reg, uint32_t latency>
    __attribute__((always_inline)) static inline void markVi(V &vu, uint64_t cyc) { vu.m_viReady[reg] = cyc + latency; }
    // Deferred marks (vu1_recomp keeps a write's cycle in a local and stores the
    // ready time only where code outside the block could look at it).
    template <uint8_t reg, uint8_t lanes>
    __attribute__((always_inline)) static inline void markVfAt(V &vu, uint64_t ready)
    {
        for (uint32_t c = 0; c < 4u; ++c)
            if (lanes & lane(c))
                vu.m_vfReady[reg][c] = ready;
        vu.m_vfRegReady[reg] = std::max(vu.m_vfRegReady[reg], ready);
    }
    template <uint8_t reg>
    __attribute__((always_inline)) static inline void markViAt(V &vu, uint64_t ready) { vu.m_viReady[reg] = ready; }
    template <uint8_t lanes>
    __attribute__((always_inline)) static inline void markAcc(V &vu, uint64_t cyc)
    {
        for (uint32_t c = 0; c < 4u; ++c)
            if (lanes & lane(c))
                vu.m_accReady[c] = cyc + 1u; // kAccForwardLatency
    }

    // ------------------------------------------------------- VI branches

    template <uint8_t reg>
    __attribute__((always_inline)) static inline int32_t branchVi(const V &vu)
    {
        if (reg == 0u)
            return 0;
        if (vu.m_viBranchBackupValid && vu.m_viBranchBackupReg == reg)
            return vu.m_viBranchBackupValue;
        return vu.m_state.vi[reg];
    }
    // branchVi for programs that keep VI in a local (`value` is VI[reg] there).
    template <uint8_t reg>
    __attribute__((always_inline)) static inline int32_t branchViL(const V &vu, int32_t value)
    {
        if (reg == 0u)
            return 0;
        if (vu.m_viBranchBackupValid && vu.m_viBranchBackupReg == reg)
            return vu.m_viBranchBackupValue;
        return value;
    }
    __attribute__((always_inline)) static inline void clearBranchBackup(V &vu) { vu.m_viBranchBackupValid = false; }
    // No interpreter-queued VF write is pending (queueVfWrite; commit would
    // apply it later). A loop's steady copy relies on this when it normalises
    // the VF registers it only reads once, at entry (vu1_recomp emitSteadyCopy).
    __attribute__((always_inline)) static inline bool vfQueueIdle(const V &vu) { return vu.m_vfMask == 0u; }
    template <uint8_t reg>
    __attribute__((always_inline)) static inline void recordBranchBackup(V &vu, int32_t oldValue)
    {
        vu.m_viBranchBackupValue = oldValue;
        vu.m_viBranchBackupReg = reg;
        vu.m_viBranchBackupValid = true;
    }

    // ------------------------------------------------------------- FMAC

    template <uint8_t dest>
    __attribute__((always_inline)) static inline void applyDest(float *dst, const float *result)
    {
        if (dest & 0x8u)
            dst[0] = result[0];
        if (dest & 0x4u)
            dst[1] = result[1];
        if (dest & 0x2u)
            dst[2] = result[2];
        if (dest & 0x1u)
            dst[3] = result[3];
    }

    // Sticky flags of a product-sum's exact product (calculateFmacProductSticky).
    __attribute__((always_inline)) static inline uint32_t productFlags(float left, float right)
    {
        // Operands are normalized (no denormals/Inf/NaN). With biased
        // exponents ea, eb the product lies in [2^(ea+eb-254), 2^(ea+eb-252)),
        // safely inside the normal float range for 128 <= ea+eb <= 379.
        uint32_t lb, rb;
        std::memcpy(&lb, &left, 4);
        std::memcpy(&rb, &right, 4);
        const uint32_t sign = ((lb ^ rb) >> 31) << 1;
        const uint32_t ea = (lb >> 23) & 0xFFu, eb = (rb >> 23) & 0xFFu;
        if (ea == 0u || eb == 0u)
            return sign | 0x1u;
        if (ea + eb >= 128u && ea + eb <= 379u)
            return sign;
        const double product = static_cast<double>(left) * static_cast<double>(right);
        const double magnitude = std::fabs(product);
        uint32_t flags = std::signbit(product) ? 0x2u : 0u;
        if (magnitude == 0.0)
            flags |= 0x1u;
        else if (magnitude > static_cast<double>(std::numeric_limits<float>::max()))
            flags |= 0x8u;
        else if (magnitude < static_cast<double>(std::numeric_limits<float>::min()))
            flags |= 0x5u;
        return flags & 0xFu;
    }

    // Normalize, queue MAC/status (4-cycle flag pipeline) and store an FMAC
    // result (applyFmacDest / applyFmacDestAcc).
    // exactZero: lanes (component bit c) whose result is known exact, so a
    // zero there is a true zero (ADD/SUB, or MUL by a zero operand) and
    // needs no exact recomputation.
    // Flags = false: the program reads no MAC/status flags (generator
    // analysis), so none are queued.
    // Spill: programs that keep VF/ACC in locals (vu1_recomp's local register
    // pass) pass a callable that stores them to VU1State, because the exact
    // recomputation below reads the operands from there.
    struct NoSpill
    {
        void operator()() const {}
    };
    template <uint8_t dest, bool Flags = true, typename Spill = NoSpill>
    __attribute__((always_inline)) static inline void fmacFinish(V &vu, uint64_t cyc, uint32_t instr, float *result, float *dst,
                                                                 uint32_t extraSticky, uint32_t exactZero = 0u, Spill spill = Spill{})
    {
        uint32_t mac = 0u, status = 0u;
        bool slow = false;
        for (uint32_t c = 0; c < 4u; ++c)
        {
            if (!(dest & lane(c)))
                continue;
            uint32_t bits;
            std::memcpy(&bits, &result[c], 4);
            const uint32_t exponent = (bits >> 23) & 0xFFu;
            const bool normal = exponent - 2u <= 251u;
            const uint32_t zero = ((bits << 1) == 0u && (exactZero & (1u << c))) ? 1u : 0u;
            slow |= !normal && !zero;
            const uint32_t sign = bits >> 31;
            mac |= (zero * lane(c)) | ((sign * lane(c)) << 4);
            status |= zero | (sign << 1);
        }
        if (slow)
        {
            uint8_t laneFlags[4] = {0, 0, 0, 0};
            vu.m_currentUpperInstruction = instr;
            spill();
            vu.normalizeFmacResult(result, dest, laneFlags);
            mac = status = 0u;
            for (uint32_t c = 0; c < 4u; ++c)
            {
                if (!(dest & lane(c)))
                    continue;
                const uint32_t flags = laneFlags[c];
                const uint32_t l = lane(c);
                mac |= ((flags & 1u) ? l : 0u) | ((flags & 2u) ? l << 4 : 0u) | ((flags & 4u) ? l << 8 : 0u) |
                       ((flags & 8u) ? l << 12 : 0u);
                status |= flags;
            }
        }
        if (Flags && dest != 0u)
        {
            if (auto *entry = allocFlags(vu, cyc))
            {
                entry->mac = mac;
                entry->status = status;
                entry->extraSticky = extraSticky;
                entry->writesMac = true;
                entry->writesStatus = true;
            }
            else
            {
                vu.reportReservedInstruction(true, 0xFFFFFFFFu);
            }
        }
        applyDest<dest>(dst, result);
    }

    // ------------------------------------------------------------- SIMD
    // Four-lane versions of the FMAC helpers (SSE2). SSE arithmetic is the
    // same IEEE single precision under the same MXCSR rounding as the scalar
    // code, so results are identical; rare cases fall back to the scalar
    // exact path.

    // Lane bits in component order (bit c = component c) of a DEST mask.
    static constexpr int destBits(uint8_t dest)
    {
        return ((dest >> 3) & 1) | (((dest >> 2) & 1) << 1) | (((dest >> 1) & 1) << 2) | ((dest & 1) << 3);
    }
    // Component-order bits -> MAC lane order (x = bit 3).
    static inline uint32_t laneBits(int bits)
    {
        static constexpr uint8_t kReverse[16] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};
        return kReverse[bits & 15];
    }

    __attribute__((always_inline)) static inline __m128 load4(const float *p) { return _mm_loadu_ps(p); }

    __attribute__((always_inline)) static inline __m128 N4(__m128 v)
    {
        __m128i bits = _mm_castps_si128(v);
        const __m128i exponent = _mm_and_si128(bits, _mm_set1_epi32(0x7F800000));
        const __m128i zero = _mm_cmpeq_epi32(exponent, _mm_setzero_si128());
        const __m128i inf = _mm_cmpeq_epi32(exponent, _mm_set1_epi32(0x7F800000));
        // Zero/denormal: keep the sign only. Inf/NaN: mantissa all ones, then the
        // exponent one lower (no borrow reaches the sign) = sign | 0x7F7FFFFF.
        bits = _mm_andnot_si128(_mm_and_si128(zero, _mm_set1_epi32(0x7FFFFFFF)), bits);
        bits = _mm_or_si128(bits, _mm_and_si128(inf, _mm_set1_epi32(0x007FFFFF)));
        bits = _mm_sub_epi32(bits, _mm_and_si128(inf, _mm_set1_epi32(0x00800000)));
        return _mm_castsi128_ps(bits);
    }

    // FTOIn: truncation of value * 2^n with saturation (floatToInt); the
    // power-of-two scale is exact in float, so no double is needed.
    __attribute__((always_inline)) static inline __m128 ftoi4(__m128 value, float scale)
    {
        const __m128 scaled = _mm_mul_ps(value, _mm_set1_ps(scale));
        const __m128i truncated = _mm_cvttps_epi32(scaled);
        // cvttps gives INT_MIN for |x| >= 2^31; positive overflow saturates up.
        const __m128 overflow = _mm_cmpge_ps(scaled, _mm_set1_ps(2147483648.0f));
        const __m128i result = _mm_or_si128(_mm_andnot_si128(_mm_castps_si128(overflow), truncated),
                                            _mm_and_si128(_mm_castps_si128(overflow), _mm_set1_epi32(0x7FFFFFFF)));
        return _mm_castsi128_ps(result);
    }
    // ITOFn: int -> float (MXCSR rounding, as static_cast) divided by 2^n.
    __attribute__((always_inline)) static inline __m128 itof4(__m128 bits, float divisor)
    {
        const __m128 value = _mm_cvtepi32_ps(_mm_castps_si128(bits));
        return divisor == 1.0f ? value : _mm_div_ps(value, _mm_set1_ps(divisor));
    }
    __attribute__((always_inline)) static inline __m128 abs4(__m128 value)
    {
        return _mm_and_ps(value, _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF)));
    }

    // Component bits where either operand is zero (a zero product is exact).
    __attribute__((always_inline)) static inline int zeroOperands(__m128 a, __m128 b)
    {
        const __m128 zero = _mm_setzero_ps();
        return _mm_movemask_ps(_mm_or_ps(_mm_cmpeq_ps(a, zero), _mm_cmpeq_ps(b, zero)));
    }

    template <uint8_t dest>
    __attribute__((always_inline)) static inline void store4(float *dst, __m128 value)
    {
        if constexpr (dest == 0xFu)
        {
            _mm_storeu_ps(dst, value);
        }
        else
        {
            const __m128 mask = _mm_castsi128_ps(_mm_set_epi32((dest & 1) ? -1 : 0, (dest & 2) ? -1 : 0,
                                                               (dest & 4) ? -1 : 0, (dest & 8) ? -1 : 0));
            _mm_storeu_ps(dst, _mm_or_ps(_mm_and_ps(mask, value), _mm_andnot_ps(mask, _mm_loadu_ps(dst))));
        }
    }

    // Sticky product flags of a product-sum over DEST lanes (productFlags).
    template <uint8_t dest>
    __attribute__((always_inline)) static inline uint32_t productFlags4(__m128 a, __m128 b)
    {
        constexpr int dm = destBits(dest);
        const __m128i ab = _mm_castps_si128(a), bb = _mm_castps_si128(b);
        const __m128i ea = _mm_and_si128(_mm_srli_epi32(ab, 23), _mm_set1_epi32(0xFF));
        const __m128i eb = _mm_and_si128(_mm_srli_epi32(bb, 23), _mm_set1_epi32(0xFF));
        const __m128i zero = _mm_or_si128(_mm_cmpeq_epi32(ea, _mm_setzero_si128()), _mm_cmpeq_epi32(eb, _mm_setzero_si128()));
        const __m128i sum = _mm_add_epi32(ea, eb);
        const __m128i safe = _mm_and_si128(_mm_cmpgt_epi32(sum, _mm_set1_epi32(127)), _mm_cmplt_epi32(sum, _mm_set1_epi32(380)));
        const int unsafe = ~_mm_movemask_ps(_mm_castsi128_ps(_mm_or_si128(zero, safe))) & dm;
        if (__builtin_expect(unsafe != 0, 0))
        {
            alignas(16) float av[4], bv[4];
            _mm_store_ps(av, a);
            _mm_store_ps(bv, b);
            uint32_t flags = 0u;
            for (uint32_t c = 0; c < 4u; ++c)
                if (dm & (1 << c))
                    flags |= productFlags(av[c], bv[c]);
            return flags;
        }
        const int sign = _mm_movemask_ps(_mm_xor_ps(a, b)) & dm;
        const int zeroBits = _mm_movemask_ps(_mm_castsi128_ps(zero)) & dm;
        return (sign ? 0x2u : 0u) | (zeroBits ? 0x1u : 0u);
    }

    // fmacFinish for a four-lane result (exactZero in component bits).
    template <uint8_t dest, bool Flags = true, typename Spill = NoSpill>
    __attribute__((always_inline)) static inline void fmac4(V &vu, uint64_t cyc, uint32_t instr, __m128 r, float *dst, uint32_t extraSticky,
                                                            int exactZero, Spill spill = Spill{})
    {
        constexpr int dm = destBits(dest);
        const __m128i bits = _mm_castps_si128(r);
        // Exponent in [2, 253] in one add and compare: exponent bits + 0x7F000000
        // lands in [0x80000000, 0xFE000000) - signed, below -0x02000000 - exactly
        // for those. Every lane normal (the usual case) means no lane is zero either.
        const __m128i shifted = _mm_add_epi32(_mm_and_si128(bits, _mm_set1_epi32(0x7F800000)), _mm_set1_epi32(0x7F000000));
        const int normalBits = _mm_movemask_ps(_mm_castsi128_ps(_mm_cmpgt_epi32(_mm_set1_epi32(-0x02000000), shifted))) & dm;
        int zeroBits = 0;
        if (__builtin_expect(normalBits != dm, 0))
            zeroBits = _mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(_mm_slli_epi32(bits, 1), _mm_setzero_si128()))) &
                       exactZero & dm;
        if (__builtin_expect(((normalBits | zeroBits) ^ dm) != 0, 0))
        {
            alignas(16) float tmp[4];
            _mm_store_ps(tmp, r);
            fmacFinish<dest, Flags>(vu, cyc, instr, tmp, dst, extraSticky, static_cast<uint32_t>(exactZero), spill);
            return;
        }
        if constexpr (Flags && dest != 0u)
        {
            const int signBits = _mm_movemask_ps(r) & dm;
            if (auto *entry = allocFlags(vu, cyc))
            {
                entry->mac = laneBits(zeroBits) | (laneBits(signBits) << 4);
                entry->status = (zeroBits ? 0x1u : 0u) | (signBits ? 0x2u : 0u);
                entry->extraSticky = extraSticky;
                entry->writesMac = true;
                entry->writesStatus = true;
            }
            else
            {
                vu.reportReservedInstruction(true, 0xFFFFFFFFu);
            }
        }
        store4<dest>(dst, r);
    }

    // ------------------------------------------------------- memory, misc

    __attribute__((always_inline)) static inline uint8_t *data(V &vu) { return vu.m_activeVuData; }
    __attribute__((always_inline)) static inline uint32_t dataSize(const V &vu) { return vu.m_activeVuDataSize; }

    // SQ/ISW: the interpreter commits stores at the next cycle boundary, before
    // anything can observe them (loads of later pairs, XGKICK progress after
    // the commit), so writing them now is equivalent.
    __attribute__((always_inline)) static inline void store(V &vu, uint64_t cyc, uint32_t address, const uint32_t words[4], uint8_t laneMask)
    {
        (void)cyc;
        uint32_t *memory = reinterpret_cast<uint32_t *>(vu.m_activeVuData + address);
        for (uint32_t c = 0; c < 4u; ++c)
            if (laneMask & lane(c))
                std::memcpy(&memory[c], &words[c], 4);
    }

    // DIV / SQRT / RSQRT: the interpreter's results and Q pipeline (queueQ),
    // compiled in: a DIV per vertex made the interpreter call one of the
    // costliest things a transform program did. Operands arrive normalized.
    __attribute__((always_inline)) static inline void queueQ(V &vu, uint64_t cyc, float value, uint32_t latency, uint32_t statusDi)
    {
        vu.m_fdiv.valid = true;
        vu.m_fdiv.readyCycle = cyc + latency;
        vu.m_nextCommitCycle = std::min(vu.m_nextCommitCycle, vu.m_fdiv.readyCycle);
        vu.m_fdiv.value = N(value);
        vu.m_fdiv.statusDi = statusDi & 0x30u;
    }
    __attribute__((always_inline)) static inline void div(V &vu, uint64_t cyc, float num, float den)
    {
        if (den == 0.0f)
            queueQ(vu, cyc, std::signbit(num) != std::signbit(den) ? -std::numeric_limits<float>::max() : std::numeric_limits<float>::max(),
                   7u, num == 0.0f ? 0x10u : 0x20u);
        else
            queueQ(vu, cyc, N(num / den), 7u, 0u);
    }
    __attribute__((always_inline)) static inline void sqrt(V &vu, uint64_t cyc, float value)
    {
        queueQ(vu, cyc, std::sqrt(std::fabs(value)), 7u, value < 0.0f ? 0x10u : 0u);
    }
    __attribute__((always_inline)) static inline void rsqrt(V &vu, uint64_t cyc, float num, float radicand)
    {
        const float den = std::sqrt(std::fabs(radicand));
        if (den != 0.0f)
            queueQ(vu, cyc, N(num / den), 13u, radicand < 0.0f ? 0x10u : 0u);
        else
            queueQ(vu, cyc, std::signbit(num) ? -std::numeric_limits<float>::max() : std::numeric_limits<float>::max(), 13u,
                   num == 0.0f ? 0x10u : 0x20u);
    }

    // Uncommon instructions run through the interpreter's own implementation.
    static inline void execUpper(V &vu, uint64_t cyc, uint32_t instr)
    {
        vu.m_cycle = cyc;
        vu.execUpper(instr);
    }
    static inline void execLower(V &vu, uint64_t cyc, uint32_t instr, uint32_t upper)
    {
        vu.m_cycle = cyc;
        vu.execLower(instr, vu.m_activeVuData, vu.m_activeVuDataSize, *vu.m_activeGs, vu.m_activeMemory, upper);
    }
    // CLIP: judgement of vf[fs].xyz against |vf[ft].w| (raw bits), queued
    // through the flag pipeline like queueClip.
    // Always inlined: programs keeping VF in locals pass them here, and an
    // out-of-line call would make the whole register file escape to memory.
    __attribute__((always_inline)) static inline void clip(V &vu, uint64_t cyc, const float *xyz, const float *w)
    {
        uint32_t wBits;
        std::memcpy(&wBits, &w[3], 4);
        const int32_t limit = (wBits & 0x7F800000u) != 0u ? static_cast<int32_t>(wBits & 0x7FFFFFFFu) : 0x007FFFFF;
        auto exceeds = [limit](float value, uint32_t signMask)
        {
            uint32_t bits;
            std::memcpy(&bits, &value, 4);
            bits ^= signMask;
            int32_t ordered;
            std::memcpy(&ordered, &bits, 4);
            return ordered > limit;
        };
        uint32_t flags = 0u;
        if (exceeds(xyz[0], 0u)) flags |= 0x01u;
        if (exceeds(xyz[0], 0x80000000u)) flags |= 0x02u;
        if (exceeds(xyz[1], 0u)) flags |= 0x04u;
        if (exceeds(xyz[1], 0x80000000u)) flags |= 0x08u;
        if (exceeds(xyz[2], 0u)) flags |= 0x10u;
        if (exceeds(xyz[2], 0x80000000u)) flags |= 0x20u;
        vu.m_workingClip = ((vu.m_workingClip << 6) | (flags & 0x3Fu)) & 0xFFFFFFu;
        if (auto *entry = allocFlags(vu, cyc))
        {
            entry->clip = vu.m_workingClip;
            entry->writesClip = true;
        }
        else
        {
            vu.reportReservedInstruction(true, 0xFFFFFFFDu);
        }
    }

    // ------------------------------------------------------- fast loops
    // For the functions vu1_recomp's makeFast writes (see "fast loops" there). They run with
    // the VU's MXCSR (kVuCsr in ps2_vu1_core.cpp): rounding toward zero, which turns
    // an overflow into the largest finite number, and denormals off, which makes
    // tiny operands and results signed zeros. With finite operands that is the
    // PS2's arithmetic without looking at anything.

    // Inf/NaN bits as a number: +-FLT_MAX. Denormals stay, arithmetic ignores them.
    __attribute__((always_inline)) static inline __m128 finite4(__m128 v)
    {
        __m128i bits = _mm_min_epi32(_mm_castps_si128(v), _mm_set1_epi32(0x7F7FFFFF)); // positive ones
        bits = _mm_min_epu32(bits, _mm_set1_epi32(static_cast<int32_t>(0xFF7FFFFFu)));  // negative ones
        return _mm_castsi128_ps(bits);
    }
    // ACC + product, ACC - product. The checked paths (fmac4) look at a sum that comes
    // out near the ends of the float range, or as zero, again: whether the sum of
    // the real product is zero, too small or too large for a float, and which sign
    // it has. That matters for a product that is itself too large (here it is the
    // largest float) when ACC is as large and has the other sign, so it is done here
    // too, if the product may be that large (`Check`). Not done: a zero that should
    // have the other sign because the product's last bits were cut off.
    // PS2X_VU1_FAST_EXACT does all of it, to compare with the checked paths.
    template <bool Subtract>
    __attribute__((noinline, cold)) static __m128 repairedSum(__m128 acc, __m128 product, __m128 a, __m128 b)
    {
        alignas(16) float x[4], y[4], z[4], r[4];
        _mm_store_ps(x, acc);
        _mm_store_ps(y, a);
        _mm_store_ps(z, b);
        _mm_store_ps(r, Subtract ? _mm_sub_ps(acc, product) : _mm_add_ps(acc, product));
        for (int c = 0; c < 4; ++c)
        {
            uint32_t bits;
            std::memcpy(&bits, &r[c], 4);
            const uint32_t exponent = (bits >> 23) & 0xFFu;
            if (exponent - 2u <= 251u || (r[c] == 0.0f && (y[c] == 0.0f || z[c] == 0.0f)))
                continue;
            const double wide = static_cast<double>(y[c]) * static_cast<double>(z[c]);
            const double exact = Subtract ? static_cast<double>(x[c]) - wide : static_cast<double>(x[c]) + wide;
            const float sign = std::signbit(exact) ? -1.0f : 1.0f;
            if (std::fabs(exact) > static_cast<double>(std::numeric_limits<float>::max()))
                r[c] = sign * std::numeric_limits<float>::max();
            else if (std::fabs(exact) < static_cast<double>(std::numeric_limits<float>::min()))
                r[c] = sign * 0.0f;
        }
        return _mm_load_ps(r);
    }
    template <int components, bool Subtract, bool Check>
    __attribute__((always_inline)) static inline __m128 sumOfProduct(__m128 acc, __m128 product, __m128 a, __m128 b)
    {
#ifdef PS2X_VU1_FAST_EXACT
        return repairedSum<Subtract>(acc, product, a, b);
#endif
        if constexpr (Check)
        {
            const __m128 size = _mm_and_ps(product, _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF)));
            if (__builtin_expect((_mm_movemask_ps(_mm_cmpge_ps(size, _mm_set1_ps(std::numeric_limits<float>::max()))) & components) != 0, 0))
                return repairedSum<Subtract>(acc, product, a, b);
        }
        return Subtract ? _mm_sub_ps(acc, product) : _mm_add_ps(acc, product);
    }
    template <int c>
    __attribute__((always_inline)) static inline __m128 splat(__m128 v) { return _mm_shuffle_ps(v, v, _MM_SHUFFLE(c, c, c, c)); }
    template <int c>
    __attribute__((always_inline)) static inline float component(__m128 v) { return _mm_cvtss_f32(splat<c>(v)); }
    // Whether N4 would leave these components (bit c: component c) as they are.
    template <int components>
    __attribute__((always_inline)) static inline bool isNormal(__m128 v)
    {
        return (_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(_mm_castps_si128(N4(v)), _mm_castps_si128(v)))) & components) == components;
    }
    // |v| < 2^60: products of two such numbers fit in a float (kTame in vu1_recomp).
    template <int components>
    __attribute__((always_inline)) static inline bool isTame(__m128 v)
    {
        const __m128 size = _mm_and_ps(v, _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF)));
        return (_mm_movemask_ps(_mm_cmplt_ps(size, _mm_set1_ps(0x1p60f))) & components) == components;
    }
    // VU memory by quadword number; `mask` is its size - 1, a power of two - 1.
    __attribute__((always_inline)) static inline uint8_t *at(uint8_t *memory, uint32_t mask, uint32_t quadword)
    {
        return memory + ((quadword * 16u) & mask);
    }
    __attribute__((always_inline)) static inline __m128 lq(uint8_t *memory, uint32_t mask, uint32_t quadword)
    {
        return _mm_loadu_ps(reinterpret_cast<const float *>(at(memory, mask, quadword)));
    }
    template <int components>
    __attribute__((always_inline)) static inline void sq(uint8_t *memory, uint32_t mask, uint32_t quadword, __m128 v)
    {
        uint8_t *to = at(memory, mask, quadword);
        if constexpr (components == 15)
            _mm_storeu_ps(reinterpret_cast<float *>(to), v);
        else
        {
            const __m128i bits = _mm_castps_si128(v);
            const auto put = [to](int c, int32_t word) { std::memcpy(to + c * 4, &word, 4); };
            if constexpr ((components & 1) != 0) put(0, _mm_cvtsi128_si32(bits));
            if constexpr ((components & 2) != 0) put(1, _mm_extract_epi32(bits, 1));
            if constexpr ((components & 4) != 0) put(2, _mm_extract_epi32(bits, 2));
            if constexpr ((components & 8) != 0) put(3, _mm_extract_epi32(bits, 3));
        }
    }
    template <int c>
    __attribute__((always_inline)) static inline int32_t ilw(uint8_t *memory, uint32_t mask, uint32_t quadword)
    {
        int16_t value;
        std::memcpy(&value, at(memory, mask, quadword) + c * 4, 2);
        return value;
    }
    __attribute__((always_inline)) static inline __m128 mfir(int32_t value)
    {
        return _mm_castsi128_ps(_mm_set1_epi32(static_cast<int16_t>(value)));
    }
    template <int c>
    __attribute__((always_inline)) static inline int32_t mtir(__m128 v)
    {
        return static_cast<int16_t>(_mm_extract_epi16(_mm_castps_si128(v), c * 2));
    }
    // DIV / SQRT / RSQRT of finite operands; `di`: the status bits they set.
    __attribute__((always_inline)) static inline float fastDiv(float num, float den, uint32_t &di)
    {
        di = 0u;
        if (__builtin_expect(den == 0.0f, 0))
        {
            di = num == 0.0f ? 0x10u : 0x20u;
            return std::signbit(num) != std::signbit(den) ? -std::numeric_limits<float>::max() : std::numeric_limits<float>::max();
        }
        return num / den;
    }
    __attribute__((always_inline)) static inline float fastSqrt(float value, uint32_t &di)
    {
        di = value < 0.0f ? 0x10u : 0u;
        return _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(std::fabs(value))));
    }
    __attribute__((always_inline)) static inline float fastRsqrt(float num, float radicand, uint32_t &di)
    {
        const float den = _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(std::fabs(radicand))));
        di = radicand < 0.0f ? 0x10u : 0u;
        if (__builtin_expect(den == 0.0f, 0))
        {
            di = num == 0.0f ? 0x10u : 0x20u;
            return std::signbit(num) ? -std::numeric_limits<float>::max() : std::numeric_limits<float>::max();
        }
        return num / den;
    }
    __attribute__((always_inline)) static inline uint32_t statusAfterQ(uint32_t status, uint32_t di)
    {
        return (status & 0xFCFu) | di | (di << 6);
    }

    // fmac4 for a result that stays in a register: queues its flags.
    template <uint8_t dest, typename Spill>
    __attribute__((always_inline)) static inline __m128 fmacFlags(V &vu, uint64_t cyc, uint32_t instr, __m128 r, uint32_t extraSticky, int exactZero,
                                                                  Spill spill)
    {
        constexpr int dm = destBits(dest);
        const __m128i shifted = _mm_add_epi32(_mm_and_si128(_mm_castps_si128(r), _mm_set1_epi32(0x7F800000)), _mm_set1_epi32(0x7F000000));
        if (__builtin_expect((_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpgt_epi32(_mm_set1_epi32(-0x02000000), shifted))) & dm) != dm, 0))
        {
            alignas(16) float value[4];
            _mm_store_ps(value, r);
            fmac4<dest>(vu, cyc, instr, r, value, extraSticky, exactZero, spill);
            return _mm_load_ps(value);
        }
        const int signBits = _mm_movemask_ps(r) & dm;
        if (auto *entry = allocFlags(vu, cyc))
        {
            entry->mac = laneBits(signBits) << 4;
            entry->status = signBits ? 0x2u : 0u;
            entry->extraSticky = extraSticky;
            entry->writesMac = true;
            entry->writesStatus = true;
        }
        else
        {
            vu.reportReservedInstruction(true, 0xFFFFFFFFu);
        }
        return r;
    }
    // clip() for operands in registers.
    __attribute__((always_inline)) static inline void clip4(V &vu, uint64_t cyc, __m128 xyz, __m128 w)
    {
        const __m128i bits = _mm_castps_si128(xyz);
        const int32_t wBits = _mm_extract_epi32(_mm_castps_si128(w), 3);
        const __m128i limit = _mm_set1_epi32((wBits & 0x7F800000) != 0 ? wBits & 0x7FFFFFFF : 0x007FFFFF);
        const uint32_t above = static_cast<uint32_t>(_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpgt_epi32(bits, limit))));
        const uint32_t below = static_cast<uint32_t>(
            _mm_movemask_ps(_mm_castsi128_ps(_mm_cmpgt_epi32(_mm_xor_si128(bits, _mm_set1_epi32(INT32_MIN)), limit))));
        const uint32_t flags = (above & 1u) | (below & 1u) << 1 | (above & 2u) << 1 | (below & 2u) << 2 | (above & 4u) << 2 | (below & 4u) << 3;
        vu.m_workingClip = ((vu.m_workingClip << 6) | flags) & 0xFFFFFFu;
        if (auto *entry = allocFlags(vu, cyc))
        {
            entry->clip = vu.m_workingClip;
            entry->writesClip = true;
        }
        else
        {
            vu.reportReservedInstruction(true, 0xFFFFFFFDu);
        }
    }

    template <uint8_t reg, uint8_t lanes>
    __attribute__((always_inline)) static inline bool vfReadyBy(const V &vu, uint64_t cycle)
    {
        return vu.m_vfRegReady[reg] <= cycle || vf<reg, lanes>(vu, 0u) <= cycle;
    }
    template <uint8_t reg>
    __attribute__((always_inline)) static inline bool viReadyBy(const V &vu, uint64_t cycle) { return vu.m_viReady[reg] <= cycle; }
    // Nothing the interpreter queued is waiting, and VU memory is what lq/sq expect.
    __attribute__((always_inline)) static inline bool fastReady(const V &vu)
    {
        const uint32_t size = vu.m_activeVuDataSize;
        return (vu.m_vfMask | vu.m_viMask | vu.m_accMask | vu.m_storeMask) == 0u && !vu.m_stopRequested &&
               vu.m_activeVuData != nullptr && size >= 16u && (size & (size - 1u)) == 0u;
    }
    // A Q result on its way: for a loop that uses Q.
    __attribute__((always_inline)) static inline bool qPending(const V &vu) { return vu.m_fdiv.valid; }
    __attribute__((always_inline)) static inline uint64_t qReady(const V &vu) { return vu.m_fdiv.readyCycle; }
    __attribute__((always_inline)) static inline bool qReadyBy(const V &vu, uint64_t cycle) { return !vu.m_fdiv.valid || vu.m_fdiv.readyCycle <= cycle; }
    __attribute__((always_inline)) static inline float qValue(const V &vu) { return vu.m_fdiv.value; }
    __attribute__((always_inline)) static inline uint32_t qStatus(const V &vu) { return vu.m_fdiv.statusDi & 0x30u; }
    __attribute__((always_inline)) static inline void setQPending(V &vu, uint64_t readyCycle, float value, uint32_t di)
    {
        vu.m_fdiv.valid = true;
        vu.m_fdiv.readyCycle = readyCycle;
        vu.m_fdiv.value = value;
        vu.m_fdiv.statusDi = di;
    }
    __attribute__((always_inline)) static inline void clearQPending(V &vu) { vu.m_fdiv = {}; }

    // What PATH1 still has to read of the packet an XGKICK started: first byte in
    // the low half, length in the high half (0: nothing). PATH1 is moved up to `cyc`
    // first. A loop that stores nowhere in it may let PATH1 wait and catch up when
    // it is done: the same bytes are sent, with the same end cycle.
    __attribute__((noinline)) static uint64_t kickRegion(V &vu, uint64_t cyc)
    {
        vu.m_cycle = cyc;
        vu.progressXgkick();
        const auto &kick = vu.m_xgkick;
        if (!kick.active)
            return 0u;
        const uint32_t size = vu.m_activeVuDataSize, mask = size - 1u;
        const uint64_t everything = static_cast<uint64_t>(size) << 32;
        uint32_t end = kick.currentTagEnd != 0u ? kick.currentTagEnd : kick.copiedBytes; // as packet offsets
        bool last = kick.currentTagEnd != 0u && kick.currentTagEop;
        while (!last)
        {
            // The next GIFtag; it lies in the region, so the loop leaves it alone.
            if (end - kick.copiedBytes >= size)
                return everything;
            uint64_t tag;
            std::memcpy(&tag, vu.m_activeVuData + ((kick.sourceAddress + end) & mask & ~15u), 8);
            const uint32_t loops = static_cast<uint32_t>(tag & 0x7FFFu), format = static_cast<uint32_t>((tag >> 58) & 3u);
            const uint32_t registers = ((tag >> 60) & 15u) != 0u ? static_cast<uint32_t>((tag >> 60) & 15u) : 16u;
            if (format == 3u)
                return everything;
            end += 16u + (format == 0u ? loops * registers * 16u : format == 1u ? ((loops * registers + 1u) & ~1u) * 8u : loops * 16u);
            last = ((tag >> 15) & 1u) != 0u;
        }
        const uint32_t length = end - kick.copiedBytes;
        if (length >= size || (kick.sourceAddress & 15u) != 0u)
            return everything;
        return static_cast<uint64_t>(length) << 32 | ((kick.sourceAddress + kick.copiedBytes) & mask);
    }
    __attribute__((always_inline)) static inline bool kicking(const V &vu) { return vu.m_xgkick.active; }
    // After the loop: everything that goes by cycles catches up with `cyc`.
    __attribute__((always_inline)) static inline void fastLeave(V &vu, uint64_t cyc)
    {
        vu.m_cycle = cyc;
        if (vu.m_efuMask == 0u)
            vu.m_nextCommitCycle = vu.m_fdiv.valid ? vu.m_fdiv.readyCycle : UINT64_MAX;
        else
            vu.m_nextCommitCycle = 0u; // commitSlow finds out
        commit(vu, cyc);
        if (vu.m_xgkick.active)
            vu.progressXgkick();
    }
};

#endif
