#include "ThreadNaming.h"
#include "runtime/ps2_spinlock.h"
#include <chrono>
#include <map>
#include <string>
#include "runtime/ps2_memory.h"
#include "runtime/ps2_address.h"
#include "runtime/ps2_platform.h"
#include "runtime/ps2_vu1.h"
#include "ps2_vif1_parallel.h"
#include "runtime/gs/gs_frontend.h"
#include "ps2_log.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <algorithm>
#include <string>
#include <utility>
#include <vector>

extern std::atomic<uint64_t> g_ps2PresentedFrameCounter;

uint64_t ps2Vif1StreamCommitted();
uint64_t ps2Vif1StreamPosition();
// Times the VU1 worker had to block because the bounded GS queue was full.
// Distinguishes a VU1-compute-bound stall from a GS/GPU-bound stall.
std::atomic<uint64_t> g_ps2GsSpaceBlocks{0};
std::atomic<uint32_t> g_ps2InBetweenPictures{0};
std::atomic<double> g_ps2InBetweenShow{0.0}, g_ps2InBetweenStep{0.0};


namespace
{
    // True on the async VIF1 worker thread (see PS2Memory::waitForAsyncVif1).
    thread_local bool t_onAsyncVif1Worker = false;
    // Position in the game's VIF1 batch stream of the GS work being processed
    // on this thread (~0: the game thread itself, i.e. "now"). Lets work done
    // later on the worker threads be matched with what the game did before
    // committing it - the camera a picture was drawn with (frame interpolation).
    thread_local uint64_t t_streamPos = ~0ull;
    std::atomic<uint64_t> g_vif1BatchesCommitted{0};
}

namespace
{
    // PS2X_DMA_SEQ=<startFrame>,<frames>: timeline of DMA processing and EE
    // polls of the DMA control registers (async VIF1 feasibility study).
    struct DmaSeqTrace
    {
        uint64_t start = 0, end = 0;
        bool enabled = false;
        std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
        DmaSeqTrace()
        {
            if (const char *env = std::getenv("PS2X_DMA_SEQ"))
            {
                enabled = true;
                start = std::strtoull(env, nullptr, 10);
                const char *comma = std::strchr(env, ',');
                end = start + (comma ? std::strtoull(comma + 1, nullptr, 10) : 3u);
            }
        }
        bool active() const
        {
            if (!enabled)
                return false;
            const uint64_t frame = g_ps2PresentedFrameCounter.load(std::memory_order_relaxed);
            return frame >= start && frame < end;
        }
        double now() const
        {
            return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count();
        }
    };
    DmaSeqTrace &dmaSeq()
    {
        static DmaSeqTrace trace;
        return trace;
    }
}


namespace
{
    inline void inRange(uint32_t offset, size_t bytes, size_t regionSize, const char *op, uint32_t address)
    {
        if (static_cast<uint64_t>(offset) + static_cast<uint64_t>(bytes) > static_cast<uint64_t>(regionSize))
        {
            throw std::runtime_error(std::string(op) + " out-of-bounds at address: 0x" + std::to_string(address));
        }
    }

    template <typename T>
    inline T loadScalar(const uint8_t *base, uint32_t offset, size_t regionSize, const char *op, uint32_t address)
    {
        inRange(offset, sizeof(T), regionSize, op, address);
        T value{};
        std::memcpy(&value, base + offset, sizeof(T));
        return value;
    }

    template <typename T>
    inline void storeScalar(uint8_t *base, uint32_t offset, size_t regionSize, T value, const char *op, uint32_t address)
    {
        inRange(offset, sizeof(T), regionSize, op, address);
        std::memcpy(base + offset, &value, sizeof(T));
    }

    inline bool isGsPrivReg(uint32_t addr)
    {
        return Ps2AddressInRange(addr, PS2_GS_PRIV_REG_BASE, PS2_GS_PRIV_REG_SIZE);
    }

    inline bool isIoRegister(uint32_t addr)
    {
        return Ps2AddressInRange(addr, PS2_IO_BASE, PS2_IO_SIZE);
    }

    inline uint64_t *gsRegPtr(GSRegisters &gs, uint32_t addr)
    {
        // Support both 64-bit base offsets and +4 dword aliases.
        uint32_t off = (addr - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        switch (off)
        {
        case 0x0000:
            return &gs.pmode;
        case 0x0010:
            return &gs.smode1;
        case 0x0020:
            return &gs.smode2;
        case 0x0030:
            return &gs.srfsh;
        case 0x0040:
            return &gs.synch1;
        case 0x0050:
            return &gs.synch2;
        case 0x0060:
            return &gs.syncv;
        case 0x0070:
            return &gs.dispfb1;
        case 0x0080:
            return &gs.display1;
        case 0x0090:
            return &gs.dispfb2;
        case 0x00A0:
            return &gs.display2;
        case 0x00B0:
            return &gs.extbuf;
        case 0x00C0:
            return &gs.extdata;
        case 0x00D0:
            return &gs.extwrite;
        case 0x00E0:
            return &gs.bgcolor;
        // CSR (offset 0x1000) is intentionally not handled here: it is
        // std::atomic<uint64_t> and no longer converts to uint64_t*. Callers must
        // check for offset 0x1000 themselves and go through writeCsrHalf/
        // writeCsrFull/gs.csr.load() instead of gsRegPtr().
        case 0x1010:
            return &gs.imr;
        case 0x1040:
            return &gs.busdir;
        case 0x1080:
            return &gs.siglblid;
        default:
            return nullptr;
        }
    }

    constexpr uint32_t kGsCsrRegOffset = 0x1000u;

    // Atomically apply a 32-bit write to one half (off=0 low dword, off=4 high
    // dword) of the GS CSR register. Bits 0..1 of the low dword (SIGNAL/FINISH) are
    // write-one-to-clear; everything else is a plain merge. Uses compare_exchange
    // so the whole read-modify-write is a single atomic step -- this register is
    // also touched by the vsync worker (FIELD bit) and the GIF (SIGNAL/FINISH) on
    // other threads, so a load-then-store here would race with them.
    inline void writeCsrHalf(std::atomic<uint64_t> &csr, uint32_t off, uint32_t value)
    {
        constexpr uint32_t kW1cMask = 0x3u;
        uint64_t expected = csr.load();
        uint64_t desired;
        do
        {
            if (off == 0u)
            {
                uint32_t oldLow = static_cast<uint32_t>(expected & 0xFFFFFFFFull);
                uint32_t mergedLow = (oldLow & kW1cMask) | (value & ~kW1cMask);
                desired = (expected & 0xFFFFFFFF00000000ull) | static_cast<uint64_t>(mergedLow);
                desired &= ~static_cast<uint64_t>(value & kW1cMask);
            }
            else
            {
                uint64_t mask = 0xFFFFFFFFull << (off * 8u);
                desired = (expected & ~mask) | (static_cast<uint64_t>(value) << (off * 8u));
            }
        } while (!csr.compare_exchange_weak(expected, desired));
    }

    // Same as writeCsrHalf but for a full 64-bit CSR write (bits 0..1 are still
    // write-one-to-clear against the current value).
    inline void writeCsrFull(std::atomic<uint64_t> &csr, uint64_t value)
    {
        constexpr uint64_t kW1cMask = 0x3ull;
        uint64_t expected = csr.load();
        uint64_t desired;
        do
        {
            desired = (expected & kW1cMask) | (value & ~kW1cMask);
            desired &= ~(value & kW1cMask);
        } while (!csr.compare_exchange_weak(expected, desired));
    }

    constexpr std::array<uint32_t, 4> kEeTimerBases = {
        0x10000000u,
        0x10000800u,
        0x10001000u,
        0x10001800u,
    };
    constexpr uint32_t kEeTimerCountOffset = 0x00u;
    constexpr uint32_t kEeTimerModeOffset = 0x10u;
    constexpr uint32_t kEeTimerCompareOffset = 0x20u;
    constexpr uint32_t kEeTimerHoldOffset = 0x30u;
    constexpr uint32_t kEeTimerModeClksMask = 0x3u;
    constexpr uint32_t kEeTimerModeConfigMask = 0x3FFu;
    constexpr uint32_t kEeTimerModeStatusMask = 0xC00u;
    constexpr uint32_t kEeTimerModeZret = 1u << 6;
    constexpr uint32_t kEeTimerModeCue = 1u << 7;
    constexpr uint32_t kEeTimerModeCmpe = 1u << 8;
    constexpr uint32_t kEeTimerModeOvfe = 1u << 9;
    constexpr uint32_t kEeTimerModeEquf = 1u << 10;
    constexpr uint32_t kEeTimerModeOvff = 1u << 11;
    constexpr uint64_t kEeClockHz = 294912000ull;
    constexpr std::array<uint64_t, 4> kEeTimerClockHz = {
        147456000ull,
        9216000ull,
        576000ull,
        15734ull,
    };

    inline bool decodeEeTimerRegister(uint32_t address, size_t &timerIndex, uint32_t &offset)
    {
        for (size_t index = 0; index < kEeTimerBases.size(); ++index)
        {
            const uint32_t candidateOffset = address - kEeTimerBases[index];
            if (candidateOffset == kEeTimerCountOffset ||
                candidateOffset == kEeTimerModeOffset ||
                candidateOffset == kEeTimerCompareOffset ||
                (index < 2u && candidateOffset == kEeTimerHoldOffset))
            {
                timerIndex = index;
                offset = candidateOffset;
                return true;
            }
        }
        return false;
    }

    constexpr uint64_t ticksUntilMatch(uint32_t count, uint32_t target)
    {
        const uint32_t distance = (target - count) & 0xFFFFu;
        return distance == 0u ? 0x10000ull : static_cast<uint64_t>(distance);
    }

    struct DmaTagView
    {
        uint16_t qwc = 0;
        uint8_t id = 0;
        bool irq = false;
        uint32_t addr = 0;
        uint32_t upper = 0;
    };

    // DMA addresses (tag ADDR, MADR, TADR) select scratchpad with bit 31 (SPR) and
    // carry only the 16KB scratchpad offset; map them onto the 0x70000000 window the
    // rest of the runtime uses. Masking bit 31 off instead turns scratchpad sources
    // (e.g. RenderWare's per-object matrices) into reads of low main RAM.
    inline uint32_t normalizeDmaAddress(uint32_t address)
    {
        if ((address & 0x80000000u) != 0u && (address & 0x7FFFFFFFu) < PS2_SCRATCHPAD_SIZE)
        {
            return PS2_SCRATCHPAD_BASE | (address & 0x7FFFFFFFu);
        }
        return address & 0x7FFFFFFFu;
    }

    inline DmaTagView decodeDmaTag(uint64_t tag)
    {
        DmaTagView out{};
        out.qwc = static_cast<uint16_t>(tag & 0xFFFFu);
        out.id = static_cast<uint8_t>((tag >> 28u) & 0x7u);
        out.irq = ((tag >> 31u) & 0x1ull) != 0ull;
        out.addr = normalizeDmaAddress(static_cast<uint32_t>(tag >> 32u));
        out.upper = static_cast<uint32_t>((tag >> 16u) & 0xFFFFu);
        return out;
    }

    inline uint32_t gifTagNloop(uint64_t tagLo)
    {
        return static_cast<uint32_t>(tagLo & 0x7FFFu);
    }

    inline uint8_t gifTagFlg(uint64_t tagLo)
    {
        return static_cast<uint8_t>((tagLo >> 58u) & 0x3u);
    }

    inline uint32_t gifTagNreg(uint64_t tagLo)
    {
        uint32_t nreg = static_cast<uint32_t>((tagLo >> 60u) & 0xFu);
        return nreg == 0u ? 16u : nreg;
    }

}

// Helpers for GS VRAM addressing (PSMCT32 path).
static inline uint32_t gs_vram_offset(uint32_t basePage, uint32_t x, uint32_t y, uint32_t fbw)
{
    // basePage is in 2048-byte units; fbw is in blocks of 64 pixels.
    uint32_t strideBytes = fbw * 64 * 4;
    return basePage * 2048 + y * strideBytes + x * 4;
}

PS2Memory::PS2Memory()
    : m_rdram(nullptr), m_scratchpad(nullptr), iop_ram(nullptr), m_seenGifCopy(false), m_gsVRAM(nullptr)
{
    ps2SetScratchpadHostPtr(nullptr);
    // VIF1/VU1 run asynchronously by default; PS2X_SYNC_VIF1=1 restores the
    // synchronous path (debugging).
    m_asyncVif1 = std::getenv("PS2X_SYNC_VIF1") == nullptr;
    // ... and GIF packets produced there are parsed on their own thread
    // (PS2X_SYNC_GS=1: on the VIF1 worker, as before).
    m_asyncGs = m_asyncVif1 && std::getenv("PS2X_SYNC_GS") == nullptr;
}

PS2Memory::PS2Memory(Vif1LaneTag)
    : m_rdram(nullptr), m_scratchpad(nullptr), iop_ram(nullptr), m_seenGifCopy(false), m_gsVRAM(nullptr)
{
    m_vif1Lane = true;
    std::memset(&vif1_regs, 0, sizeof(vif1_regs));
    m_vu1Code = new uint8_t[PS2_VU1_CODE_SIZE]();
    m_vu1Data = new uint8_t[PS2_VU1_DATA_SIZE]();
    markVU1CodeModified();
}

PS2Memory::~PS2Memory()
{
    if (m_vif1Worker.joinable())
    {
        {
            std::lock_guard<std::mutex> lock(m_vif1QueueMutex);
            m_vif1Stop = true;
        }
        m_vif1QueueCv.notify_all();
        m_vif1Worker.join();
    }
    if (m_gsThread.joinable())
    {
        {
            std::lock_guard<std::mutex> lock(m_gsQueueMutex);
            m_gsStop = true;
        }
        m_gsQueueCv.notify_all();
        m_gsSpaceCv.notify_all();
        m_gsThread.join();
    }
    if (m_rdram)
    {
        std::free(m_rdram);
        m_rdram = nullptr;
    }

    if (m_scratchpad)
    {
        ps2SetScratchpadHostPtr(nullptr);
        delete[] m_scratchpad;
        m_scratchpad = nullptr;
    }

    if (m_gsVRAM)
    {
        delete[] m_gsVRAM;
        m_gsVRAM = nullptr;
    }

    if (m_vu1Code)
    {
        delete[] m_vu1Code;
        m_vu1Code = nullptr;
    }
    if (m_vu1Data)
    {
        delete[] m_vu1Data;
        m_vu1Data = nullptr;
    }
    if (m_vu0Code)
    {
        delete[] m_vu0Code;
        m_vu0Code = nullptr;
    }
    if (m_vu0Data)
    {
        delete[] m_vu0Data;
        m_vu0Data = nullptr;
    }

    if (iop_ram)
    {
        delete[] iop_ram;
        iop_ram = nullptr;
    }
}

bool PS2Memory::initialize(size_t ramSize)
{
    auto cleanup = [this]()
    {
        std::free(m_rdram);
        delete[] m_scratchpad;
        delete[] iop_ram;
        delete[] m_gsVRAM;
        delete[] m_vu0Code;
        delete[] m_vu0Data;
        delete[] m_vu1Code;
        delete[] m_vu1Data;
        m_rdram = nullptr;
        m_scratchpad = nullptr;
        ps2SetScratchpadHostPtr(nullptr);
        iop_ram = nullptr;
        m_gsVRAM = nullptr;
        m_vu0Code = nullptr;
        m_vu0Data = nullptr;
        m_vu1Code = nullptr;
        m_vu1Data = nullptr;
    };

    cleanup();
    m_seenGifCopy = false;
    m_dmaStartCount.store(0, std::memory_order_relaxed);
    m_gifCopyCount.store(0, std::memory_order_relaxed);
    m_gsWriteCount.store(0, std::memory_order_relaxed);
    m_vifWriteCount.store(0, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(m_completedDmacMutex);
        m_completedDmacCauses.clear();
        m_hasCompletedDmacCauses.store(false, std::memory_order_release);
    }
    m_codeRegions.clear();
    m_path3Masked = false;
    m_path3MaskedFifo.clear();
    m_vif1PendingPath2ImageQwc = 0u;
    m_vif1PendingPath2DirectHl = false;
    resetEeTimers();

    try
    {
        // Allocate main RAM
        // calloc: the part above the game's 32 MB is mostly never touched.
        m_rdram = static_cast<uint8_t *>(std::calloc(static_cast<size_t>(ramSize) + kPs2RamGuardBytes, 1u));
        if (!m_rdram)
            throw std::bad_alloc();
        ps2PreferLargePages(m_rdram, ramSize);

        // Allocate scratchpad
        m_scratchpad = new uint8_t[PS2_SCRATCHPAD_SIZE];
        std::memset(m_scratchpad, 0, PS2_SCRATCHPAD_SIZE);
        ps2SetScratchpadHostPtr(m_scratchpad);

        // Initialize EE TLB entries (R5900 has 48 entries).
        m_tlbEntries.assign(48, TLBEntry{0, 0, 0, false});

        // Allocate IOP RAM
        iop_ram = new uint8_t[2 * 1024 * 1024]; // 2MB

        // Initialize IOP RAM with zeros
        std::memset(iop_ram, 0, 2 * 1024 * 1024);

        // Initialize I/O registers
        m_ioRegisters.clear();
        m_dmacControlWritten = false;

        // Initialize GS registers
        memset(&gs_regs, 0, sizeof(gs_regs));
        // memset zero-fills std::atomic<uint64_t>::csr's bytes, which is not itself
        // a guaranteed-valid atomic store; make the zero-initialization explicit.
        gs_regs.csr.store(0);
        gs_regs.dispfb1 = (0ULL << 0) | (10ULL << 9) | (0ULL << 15) | (0ULL << 32) | (0ULL << 43);
        gs_regs.display1 = (0ULL << 0) | (0ULL << 12) | (0ULL << 23) | (0ULL << 27) | (639ULL << 32) | (447ULL << 44);
        gs_regs.dispfb2 = gs_regs.dispfb1;
        gs_regs.display2 = gs_regs.display1;

        // Allocate GS VRAM (4MB)
        m_gsVRAM = new uint8_t[PS2_GS_VRAM_SIZE];
        std::memset(m_gsVRAM, 0, PS2_GS_VRAM_SIZE);

        m_vu0Code = new uint8_t[PS2_VU0_CODE_SIZE];
        m_vu0Data = new uint8_t[PS2_VU0_DATA_SIZE];
        std::memset(m_vu0Code, 0, PS2_VU0_CODE_SIZE);
        std::memset(m_vu0Data, 0, PS2_VU0_DATA_SIZE);

        m_vu1Code = new uint8_t[PS2_VU1_CODE_SIZE];
        m_vu1Data = new uint8_t[PS2_VU1_DATA_SIZE];
        std::memset(m_vu1Code, 0, PS2_VU1_CODE_SIZE);
        std::memset(m_vu1Data, 0, PS2_VU1_DATA_SIZE);
        markVU0CodeModified();
        markVU1CodeModified();

        // Initialize VIF registers
        memset(&vif0_regs, 0, sizeof(vif0_regs));
        memset(&vif1_regs, 0, sizeof(vif1_regs));

        // Initialize DMA registers
        memset(dma_regs, 0, sizeof(dma_regs));

        return true;
    }
    catch (const std::exception &e)
    {
        std::cerr << "Error initializing PS2 memory: " << e.what() << std::endl;
        cleanup();
        return false;
    }
}

void PS2Memory::resetEeTimers() noexcept
{
    m_eeTimers = {};
    if (std::getenv("PS2X_TIMER_STATE") != nullptr)
        m_eeTimerTrace.resize(192);
}

void PS2Memory::traceEeTimer(char what, uint32_t value) noexcept
{
    if (m_eeTimerTrace.empty())
        return;
    const EeTimer &timer = m_eeTimers[2];
    m_eeTimerTrace[m_eeTimerTraceNext++ % m_eeTimerTrace.size()] = {m_eeTimerCycles, value, timer.count, timer.mode, timer.compare, what};
}

void PS2Memory::printEeTimers() const
{
    for (size_t i = 0; i < m_eeTimers.size(); ++i)
        std::fprintf(stderr, "[timers] T%zu count %04x mode %03x compare %04x pending %u/%u\n", i, m_eeTimers[i].count, m_eeTimers[i].mode,
                     m_eeTimers[i].compare, m_eeTimers[i].pendingCompare, m_eeTimers[i].pendingOverflow);
    const uint64_t size = m_eeTimerTrace.size();
    for (uint64_t i = m_eeTimerTraceNext > size ? m_eeTimerTraceNext - size : 0u; i < m_eeTimerTraceNext; ++i)
    {
        const EeTimerTrace &e = m_eeTimerTrace[i % size];
        std::fprintf(stderr, "[timers] %llu %c %x: count %04x mode %03x compare %04x\n", (unsigned long long)e.cycle, e.what, e.value, e.count,
                     e.mode, e.compare);
    }
    std::fprintf(stderr, "[timers] now %llu\n", (unsigned long long)m_eeTimerCycles);
}

std::atomic<uint64_t> g_eeTimerCountReads[4];
std::atomic<uint64_t> g_eeTimerWraps[4];
std::atomic<uint64_t> g_eeTimerOvfIrqs[4];

uint32_t PS2Memory::advanceEeTimers(uint64_t eeCycles) noexcept
{
    if (eeCycles == 0u)
    {
        return 0u;
    }

    constexpr uint32_t kGifStat = 0x10003020u;
    constexpr uint32_t kGifFqcMask = 0x1F000000u;
    m_ioRegisters[kGifStat] &= ~kGifFqcMask;

    m_eeTimerCycles += eeCycles;
    uint32_t interruptMask = 0u;
    for (size_t index = 0; index < m_eeTimers.size(); ++index)
    {
        EeTimer &timer = m_eeTimers[index];
        if ((timer.mode & kEeTimerModeCue) == 0u)
        {
            continue;
        }

        const uint64_t clockHz = kEeTimerClockHz[timer.mode & kEeTimerModeClksMask];
        const uint64_t wholeSeconds = eeCycles / kEeClockHz;
        const uint64_t remainingCycles = eeCycles % kEeClockHz;
        const uint64_t scaled = remainingCycles * clockHz + timer.clockRemainder;
        const uint64_t ticks = wholeSeconds * clockHz + scaled / kEeClockHz;
        timer.clockRemainder = scaled % kEeClockHz;

        uint64_t compareEvents = 0u;
        uint64_t overflowEvents = 0u;
        if (ticks != 0u)
        {
            const uint32_t oldCount = timer.count & 0xFFFFu;
            const uint32_t compare = timer.compare & 0xFFFFu;
            const uint64_t compareDistance = ticksUntilMatch(oldCount, compare);
            const uint64_t overflowDistance = 0x10000ull - oldCount;
            const bool zeroReturn = (timer.mode & kEeTimerModeZret) != 0u;

            if (zeroReturn)
            {
                // Period compare+1 counts (0 -> 0x10000): count 0..compare.
                const uint64_t period = compare == 0u ? 0x10000ull : static_cast<uint64_t>(compare);
                if (ticks >= compareDistance)
                {
                    const uint64_t remaining = ticks - compareDistance;
                    compareEvents = 1u + remaining / period;
                    timer.count = compare == 0u
                                      ? static_cast<uint32_t>(remaining & 0xFFFFu)
                                      : static_cast<uint32_t>(remaining % compare);
                }
                else
                {
                    timer.count = static_cast<uint32_t>((oldCount + ticks) & 0xFFFFu);
                }
                overflowEvents = (ticks >= overflowDistance && overflowDistance <= compareDistance) ? 1u : 0u;
            }
            else
            {
                if (ticks >= compareDistance)
                    compareEvents = 1u + (ticks - compareDistance) / 0x10000ull;
                overflowEvents = (oldCount + ticks) >> 16u;
                g_eeTimerWraps[index].fetch_add(overflowEvents, std::memory_order_relaxed);
                timer.count = static_cast<uint32_t>((oldCount + ticks) & 0xFFFFu);
            }
        }

        // Real hardware runs the handler within microseconds, well before the
        // next match; here one advance can cover many (e.g. T1 on the bus
        // clock wraps every 0.44 ms, and VCS counts those interrupts as its
        // game clock: dropping them slowed cutscene animation against the
        // dialogue). Keep the surplus and raise it after each acknowledge.
        constexpr uint32_t kMaxPendingTimerEvents = 4096u;
        if ((timer.mode & kEeTimerModeCmpe) != 0u)
            timer.pendingCompare = static_cast<uint32_t>(std::min<uint64_t>(timer.pendingCompare + compareEvents, kMaxPendingTimerEvents));
        else
            timer.pendingCompare = 0u;
        if ((timer.mode & kEeTimerModeOvfe) != 0u)
            timer.pendingOverflow = static_cast<uint32_t>(std::min<uint64_t>(timer.pendingOverflow + overflowEvents, kMaxPendingTimerEvents));
        else
            timer.pendingOverflow = 0u;

        if (timer.pendingCompare != 0u && (timer.mode & kEeTimerModeEquf) == 0u)
        {
            --timer.pendingCompare;
            timer.mode |= kEeTimerModeEquf;
            interruptMask |= 1u << index;
        }
        if (timer.pendingOverflow != 0u && (timer.mode & kEeTimerModeOvff) == 0u)
        {
            --timer.pendingOverflow;
            timer.mode |= kEeTimerModeOvff;
            g_eeTimerOvfIrqs[index].fetch_add(1u, std::memory_order_relaxed);
            interruptMask |= 1u << index;
        }
    }
    if ((interruptMask & 4u) != 0u)
        traceEeTimer('I', static_cast<uint32_t>(eeCycles));
    return interruptMask;
}

uint64_t PS2Memory::cyclesUntilNextEeTimerInterrupt() const noexcept
{
    uint64_t nearest = std::numeric_limits<uint64_t>::max();
    for (const EeTimer &timer : m_eeTimers)
    {
        if ((timer.mode & kEeTimerModeCue) == 0u)
        {
            continue;
        }

        if ((timer.pendingCompare != 0u && (timer.mode & kEeTimerModeEquf) == 0u) ||
            (timer.pendingOverflow != 0u && (timer.mode & kEeTimerModeOvff) == 0u))
        {
            return 1u; // a queued match/overflow is raised on the next advance
        }

        const uint32_t count = timer.count & 0xFFFFu;
        const uint32_t compare = timer.compare & 0xFFFFu;
        const uint64_t compareDistance = ticksUntilMatch(count, compare);
        const uint64_t overflowDistance = 0x10000ull - count;
        uint64_t eventTicks = std::numeric_limits<uint64_t>::max();

        if ((timer.mode & kEeTimerModeCmpe) != 0u &&
            (timer.mode & kEeTimerModeEquf) == 0u)
        {
            eventTicks = compareDistance;
        }
        const bool overflowCanOccur = (timer.mode & kEeTimerModeZret) == 0u ||
                                      overflowDistance <= compareDistance;
        if (overflowCanOccur &&
            (timer.mode & kEeTimerModeOvfe) != 0u &&
            (timer.mode & kEeTimerModeOvff) == 0u)
        {
            eventTicks = std::min(eventTicks, overflowDistance);
        }
        if (eventTicks == std::numeric_limits<uint64_t>::max())
        {
            continue;
        }

        const uint64_t clockHz = kEeTimerClockHz[timer.mode & kEeTimerModeClksMask];
        const uint64_t numerator = eventTicks * kEeClockHz - timer.clockRemainder;
        const uint64_t cycles = (numerator + clockHz - 1u) / clockHz;
        nearest = std::min(nearest, std::max<uint64_t>(1u, cycles));
    }
    return nearest;
}

bool PS2Memory::isScratchpad(uint32_t address) const
{
    return ps2IsScratchpadAddress(address);
}

uint8_t *PS2Memory::mapVuMemory(uint32_t physAddr, uint32_t size, uint32_t &offset, uint32_t &limit)
{
    return const_cast<uint8_t *>(static_cast<const PS2Memory *>(this)->mapVuMemory(physAddr, size, offset, limit));
}

const uint8_t *PS2Memory::mapVuMemory(uint32_t physAddr, uint32_t size, uint32_t &offset, uint32_t &limit) const
{
    // EE access to VU1 micro/data memory must see the finished VIF1 stream.
    if (m_asyncVif1 && physAddr >= PS2_VU1_CODE_BASE && physAddr < PS2_VU1_DATA_BASE + PS2_VU1_DATA_SIZE &&
        !onAsyncVif1Worker())
        const_cast<PS2Memory *>(this)->waitForAsyncVif1("vuMem");
    auto mapRange = [&](uint32_t base, uint32_t rangeSize, const uint8_t *ptr) -> const uint8_t *
    {
        if (!ptr || physAddr < base)
        {
            return nullptr;
        }
        const uint32_t local = physAddr - base;
        if (local >= rangeSize || size > (rangeSize - local))
        {
            return nullptr;
        }
        offset = local;
        limit = rangeSize;
        return ptr;
    };

    if (const uint8_t *ptr = mapRange(PS2_VU0_CODE_BASE, PS2_VU0_CODE_SIZE, m_vu0Code))
    {
        return ptr;
    }
    if (const uint8_t *ptr = mapRange(PS2_VU0_DATA_BASE, PS2_VU0_DATA_SIZE, m_vu0Data))
    {
        return ptr;
    }
    if (const uint8_t *ptr = mapRange(PS2_VU1_CODE_BASE, PS2_VU1_CODE_SIZE, m_vu1Code))
    {
        return ptr;
    }
    return mapRange(PS2_VU1_DATA_BASE, PS2_VU1_DATA_SIZE, m_vu1Data);
}

uint32_t PS2Memory::translateAddress(uint32_t virtualAddress)
{
    if (isScratchpad(virtualAddress))
    {
        return ps2ScratchpadOffset(virtualAddress);
    }

    // EE uncached aliases of main RAM (per PS2 memory map):
    //   0x20000000-0x3FFFFFFF -> 32MB mirror of RDRAM
    // This includes the accelerated window rooted at 0x30100000.
    if (Ps2IsUncachedRamMirrorAddress(virtualAddress))
    {
        return virtualAddress & PS2_RAM_MASK;
    }

    // KSEG0/KSEG1 direct-mapped window.
    if (Ps2IsKseg01Address(virtualAddress))
    {
        return Ps2DirectMappedPhysicalAddress(virtualAddress);
    }

    // In this runtime, low segments are treated as physical-style addresses already.
    if (virtualAddress < 0x80000000)
    {
        return virtualAddress;
    }

    // KSEG2/KSEG3 are TLB mapped.
    if (Ps2IsKseg23Address(virtualAddress))
    {
        for (const auto &entry : m_tlbEntries)
        {
            if (entry.valid)
            {
                // PageMask uses bits [24:13]. Build an address-level mask (plus 4KB base page bits).
                const uint32_t mask = entry.mask & 0x01FFE000u;
                const uint32_t compareMask = ~(mask | 0xFFFu);
                if ((virtualAddress & compareMask) == (entry.vpn & compareMask))
                {
                    // TLB hit
                    const uint32_t pageOffsetMask = mask | 0xFFFu;
                    const uint32_t physBase = entry.pfn << 12;
                    return physBase | (virtualAddress & pageOffsetMask);
                }
            }
        }
        throw std::runtime_error("TLB miss for address: 0x" + std::to_string(virtualAddress));
    }

    return virtualAddress;
}

bool PS2Memory::tlbRead(uint32_t index, uint32_t &vpn, uint32_t &pfn, uint32_t &mask, bool &valid) const
{
    if (index >= m_tlbEntries.size())
    {
        return false;
    }

    const TLBEntry &entry = m_tlbEntries[index];
    vpn = entry.vpn;
    pfn = entry.pfn;
    mask = entry.mask;
    valid = entry.valid;
    return true;
}

bool PS2Memory::tlbWrite(uint32_t index, uint32_t vpn, uint32_t pfn, uint32_t mask, bool valid)
{
    if (index >= m_tlbEntries.size())
    {
        return false;
    }

    TLBEntry &entry = m_tlbEntries[index];
    entry.vpn = vpn & 0xFFFFF000u;
    entry.pfn = pfn & 0x000FFFFFu;
    entry.mask = mask & 0x01FFE000u;
    entry.valid = valid;
    return true;
}

int32_t PS2Memory::tlbProbe(uint32_t vpn) const
{
    const uint32_t normalizedVpn = vpn & 0xFFFFF000u;
    for (uint32_t i = 0; i < static_cast<uint32_t>(m_tlbEntries.size()); ++i)
    {
        const TLBEntry &entry = m_tlbEntries[i];
        if (!entry.valid)
        {
            continue;
        }

        const uint32_t mask = entry.mask & 0x01FFE000u;
        const uint32_t compareMask = ~(mask | 0xFFFu);
        if ((normalizedVpn & compareMask) == (entry.vpn & compareMask))
        {
            return static_cast<int32_t>(i);
        }
    }

    return -1;
}

uint8_t PS2Memory::read8(uint32_t address)
{
    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        return m_scratchpad[physAddr];
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        return m_rdram[physAddr];
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint8_t), vuOffset, vuLimit))
    {
        (void)vuLimit;
        return vuMem[vuOffset];
    }
    else if (isIoRegister(physAddr))
    {
        uint32_t regAddr = physAddr & ~0x3;
        uint32_t value = readIORegister(regAddr);
        uint32_t shift = (physAddr & 3) * 8;
        return static_cast<uint8_t>((value >> shift) & 0xFF);
    }

    return 0;
}

uint16_t PS2Memory::read16(uint32_t address)
{
    if (address & 1)
    {
        throw std::runtime_error("Unaligned 16-bit read at address: 0x" + std::to_string(address));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        return loadScalar<uint16_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, "read16 scratchpad", address);
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        return loadScalar<uint16_t>(m_rdram, physAddr, PS2_RAM_SIZE, "read16 rdram", address);
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint16_t), vuOffset, vuLimit))
    {
        return loadScalar<uint16_t>(vuMem, vuOffset, vuLimit, "read16 vu", address);
    }
    else if (isIoRegister(physAddr))
    {
        uint32_t regAddr = physAddr & ~0x3;
        uint32_t value = readIORegister(regAddr);
        uint32_t shift = (physAddr & 2) * 8;
        return static_cast<uint16_t>((value >> shift) & 0xFFFF);
    }

    return 0;
}

uint32_t PS2Memory::read32(uint32_t address)
{
    if (address & 3)
    {
        throw std::runtime_error("Unaligned 32-bit read at address: 0x" + std::to_string(address));
    }

    if (isGsPrivReg(address))
    {
        uint32_t off = address & 7;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            uint64_t val = gs_regs.csr.load();
            return (uint32_t)(val >> (off * 8));
        }
        uint64_t *reg = gsRegPtr(gs_regs, address);
        if (!reg)
            return 0;
        uint64_t val = *reg;
        return (uint32_t)(val >> (off * 8));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        return loadScalar<uint32_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, "read32 scratchpad", address);
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        return loadScalar<uint32_t>(m_rdram, physAddr, PS2_RAM_SIZE, "read32 rdram", address);
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint32_t), vuOffset, vuLimit))
    {
        return loadScalar<uint32_t>(vuMem, vuOffset, vuLimit, "read32 vu", address);
    }
    else if (isIoRegister(physAddr))
    {
        return readIORegister(physAddr);
    }

    return 0;
}

uint64_t PS2Memory::read64(uint32_t address)
{
    if (address & 7)
    {
        throw std::runtime_error("Unaligned 64-bit read at address: 0x" + std::to_string(address));
    }

    if (isGsPrivReg(address))
    {
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            return gs_regs.csr.load();
        }
        uint64_t *reg = gsRegPtr(gs_regs, address);
        return reg ? *reg : 0;
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        return loadScalar<uint64_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, "read64 scratchpad", address);
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        return loadScalar<uint64_t>(m_rdram, physAddr, PS2_RAM_SIZE, "read64 rdram", address);
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint64_t), vuOffset, vuLimit))
    {
        return loadScalar<uint64_t>(vuMem, vuOffset, vuLimit, "read64 vu", address);
    }

    // 64-bit IO read: compose from the two adjacent 32-bit IO register slots
    // to avoid any side-effects from read32 handlers.
    if (isIoRegister(address))
    {
        uint32_t lo = m_ioRegisters.value(address);
        uint32_t hi = m_ioRegisters.value(address + 4);
        return static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32);
    }
    return (uint64_t)read32(address) | ((uint64_t)read32(address + 4) << 32);
}

__m128i PS2Memory::read128(uint32_t address)
{
    if (address & 15)
    {
        throw std::runtime_error("Unaligned 128-bit read at address: 0x" + std::to_string(address));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        inRange(physAddr, sizeof(__m128i), PS2_SCRATCHPAD_SIZE, "read128 scratchpad", address);
        return _mm_loadu_si128(reinterpret_cast<__m128i *>(&m_scratchpad[physAddr]));
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        inRange(physAddr, sizeof(__m128i), PS2_RAM_SIZE, "read128 rdram", address);
        return _mm_loadu_si128(reinterpret_cast<__m128i *>(&m_rdram[physAddr]));
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(__m128i), vuOffset, vuLimit))
    {
        inRange(vuOffset, sizeof(__m128i), vuLimit, "read128 vu", address);
        return _mm_loadu_si128(reinterpret_cast<const __m128i *>(vuMem + vuOffset));
    }

    // 128-bit reads are primarily for quad-word loads in the EE, which are only valid for RAM areas
    // Return zeroes for unsupported areas
    return _mm_setzero_si128();
}

void PS2Memory::write8(uint32_t address, uint8_t value)
{
    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        m_scratchpad[physAddr] = value;
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        m_rdram[physAddr] = value;
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint8_t), vuOffset, vuLimit))
        {
            (void)vuLimit;
            vuMem[vuOffset] = value;
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        // IO registers - handle byte writes by modifying the appropriate byte in the word
        uint32_t regAddr = physAddr & ~0x3;
        uint32_t shift = (physAddr & 3) * 8;
        uint32_t mask = ~(0xFF << shift);
        uint32_t newValue = (m_ioRegisters[regAddr] & mask) | ((uint32_t)value << shift);
        writeIORegister(regAddr, newValue);
    }
}

void PS2Memory::write16(uint32_t address, uint16_t value)
{
    if (address & 1)
    {
        throw std::runtime_error("Unaligned 16-bit write at address: 0x" + std::to_string(address));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        storeScalar<uint16_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, value, "write16 scratchpad", address);
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        storeScalar<uint16_t>(m_rdram, physAddr, PS2_RAM_SIZE, value, "write16 rdram", address);
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint16_t), vuOffset, vuLimit))
        {
            storeScalar<uint16_t>(vuMem, vuOffset, vuLimit, value, "write16 vu", address);
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        uint32_t regAddr = physAddr & ~0x3;
        uint32_t shift = (physAddr & 2) * 8;
        uint32_t mask = ~(0xFFFF << shift);
        uint32_t newValue = (m_ioRegisters[regAddr] & mask) | ((uint32_t)value << shift);
        writeIORegister(regAddr, newValue);
    }
}

void PS2Memory::write32(uint32_t address, uint32_t value)
{
    if (address & 3)
    {
        throw std::runtime_error("Unaligned 32-bit write at address: 0x" + std::to_string(address));
    }

    if (isGsPrivReg(address))
    {
        uint32_t off = address & 7;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            // CSR: bits 0..1 of the low dword are write-one-to-clear status bits.
            // Done as a single atomic RMW -- see writeCsrHalf's comment.
            writeCsrHalf(gs_regs.csr, off, value);
        }
        else if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            uint64_t mask = 0xFFFFFFFFULL << (off * 8);
            uint64_t newVal = (*reg & ~mask) | ((uint64_t)value << (off * 8));
            *reg = newVal;
        }
        return;
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        storeScalar<uint32_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, value, "write32 scratchpad", address);
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        // Check if this might be code modification
        markModified(address, 4);

        storeScalar<uint32_t>(m_rdram, physAddr, PS2_RAM_SIZE, value, "write32 rdram", address);
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint32_t), vuOffset, vuLimit))
        {
            storeScalar<uint32_t>(vuMem, vuOffset, vuLimit, value, "write32 vu", address);
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        writeIORegister(physAddr, value);
    }
}

void PS2Memory::write64(uint32_t address, uint64_t value)
{
    if (address & 7)
    {
        throw std::runtime_error("Unaligned 64-bit write at address: 0x" + std::to_string(address));
    }

    if (isGsPrivReg(address))
    {
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            // CSR: bits 0..1 are write-one-to-clear status bits. Done as a single
            // atomic RMW -- see writeCsrFull's comment.
            writeCsrFull(gs_regs.csr, value);
        }
        else if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            *reg = value;
        }
        return;
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        storeScalar<uint64_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, value, "write64 scratchpad", address);
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        markModified(address, 8);
        storeScalar<uint64_t>(m_rdram, physAddr, PS2_RAM_SIZE, value, "write64 rdram", address);
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint64_t), vuOffset, vuLimit))
        {
            storeScalar<uint64_t>(vuMem, vuOffset, vuLimit, value, "write64 vu", address);
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        write32(address, (uint32_t)value);
        write32(address + 4, (uint32_t)(value >> 32));
    }
}

void PS2Memory::write128(uint32_t address, __m128i value)
{
    if (address & 15)
    {
        throw std::runtime_error("Unaligned 128-bit write at address: 0x" + std::to_string(address));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (!scratch && physAddr == 0x10004000u) // VIF0_FIFO
    {
        alignas(16) uint8_t fifoData[16];
        _mm_storeu_si128(reinterpret_cast<__m128i *>(fifoData), value);
        processVIF0Data(fifoData, sizeof(fifoData));
        return;
    }
    if (!scratch && physAddr == 0x10005000u) // VIF1_FIFO
    {
        waitForAsyncVif1("fifo");
        alignas(16) uint8_t fifoData[16];
        _mm_storeu_si128(reinterpret_cast<__m128i *>(fifoData), value);
        processVIF1Data(fifoData, sizeof(fifoData));
        return;
    }

    if (scratch)
    {
        inRange(physAddr, sizeof(__m128i), PS2_SCRATCHPAD_SIZE, "write128 scratchpad", address);
        _mm_storeu_si128(reinterpret_cast<__m128i *>(&m_scratchpad[physAddr]), value);
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        markModified(address, 16);
        inRange(physAddr, sizeof(__m128i), PS2_RAM_SIZE, "write128 rdram", address);
        _mm_storeu_si128(reinterpret_cast<__m128i *>(&m_rdram[physAddr]), value);
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(__m128i), vuOffset, vuLimit))
        {
            inRange(vuOffset, sizeof(__m128i), vuLimit, "write128 vu", address);
            _mm_storeu_si128(reinterpret_cast<__m128i *>(vuMem + vuOffset), value);
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        // Non-RAM 128-bit stores are modeled as two 64-bit stores.
        uint64_t lo = _mm_extract_epi64(value, 0);
        uint64_t hi = _mm_extract_epi64(value, 1);

        write64(address, lo);
        write64(address + 8, hi);
    }
}

// Follows a source chain and copies what it sends (with the DMAtags' upper
// halves if CHCR.TTE is set) into out. regs: the channel's registers before,
// then after the chain. Runs at the kick, on the EE thread: a game changes the
// lists again within a millisecond of it (2 of 8000 in LCS), so another thread
// would be too late with its copy.
void PS2Memory::gatherDmaChain(uint32_t channelBase, bool shareRepeats, DmaChainRegs &regs, PendingTransfer &out)
{
    uint32_t tagAddr = regs.tadr;
    uint32_t asr0 = regs.asr0;
    uint32_t asr1 = regs.asr1;
    uint32_t chcr = regs.chcr;
    uint32_t asp = (chcr >> 4) & 0x3u;
    const bool tieEnabled = (chcr & (1u << 7)) != 0u;
    // Big frames (world sectors) easily exceed thousands of tags per chain;
    // the cap only guards against looping chains.
    const int kMaxChainTags = 1 << 20;
    // A corrupt/cyclic chain can otherwise copy without bound and spin
    // the EE here for minutes (the observed dormant-guest stall). Bound
    // the total copied bytes so a bad chain bails quickly instead.
    constexpr uint64_t kMaxChainBytes = 256ull * 1024ull * 1024ull;
    // Sized from this channel's recent chains: started empty (or
    // from a pooled buffer a small chain had used), a big chain
    // grew by reallocation, copying what it had gathered each
    // time - ~3% of the game thread. GIF and VIF0 chains do not
    // come back to the VIF1 pool, so they do not drain it.
    static std::atomic<size_t> s_chainSizeHint[3] = {};
    const size_t chainSlot = channelBase == 0x10009000u ? 0u : channelBase == 0x1000A000u ? 1u : 2u;
    const size_t sizeHint = s_chainSizeHint[chainSlot].load(std::memory_order_relaxed);
    // An eighth more: the next one is rarely the same size.
    Ps2ChainBytes chainBuf = takeVif1ChainBuffer(sizeHint + sizeHint / 8u, channelBase == 0x10009000u);

    // The games send the same textures and palettes again for
    // object after object: 26 MB a frame in a heavy LCS scene,
    // 4.6 MB of it different. Everything is copied now, in one
    // go, so a block sent before in this chain is the same bytes:
    // the copy already made is sent again (PendingTransfer::pieces).
    struct SentBlock
    {
        uint32_t src, bytes, offset, chain;
    };
    constexpr uint32_t kMinRepeatBytes = 512u; // below, copying costs less than a piece
    constexpr size_t kSentBlocks = 4096u;
    static thread_local std::vector<SentBlock> t_sentBlocks(kSentBlocks);
    static thread_local uint32_t t_chain = 0u;
    if (++t_chain == 0u)
    {
        std::fill(t_sentBlocks.begin(), t_sentBlocks.end(), SentBlock{});
        t_chain = 1u;
    }
    std::vector<PendingTransfer::Piece> pieces;
    static thread_local size_t t_lastPieces = 0u;
    if (shareRepeats)
        pieces.reserve(t_lastPieces);
    size_t pieceStart = 0u;
    uint64_t repeatedBytes = 0u;

    // Written through a pointer, with room for a copy to run over by
    // up to 64 bytes. chainBuf learns its size at the end.
    constexpr size_t kOverrun = 64u;
    chainBuf.reserve(64u * 1024u);
    uint8_t *dest = chainBuf.data();
    size_t used = 0u, room = chainBuf.capacity();
    const auto makeRoom = [&](size_t bytes)
    {
        if (room - used >= bytes + kOverrun) [[likely]]
            return;
        chainBuf.setSize(used);
        chainBuf.reserve(std::max(room * 2u, used + bytes + kOverrun));
        dest = chainBuf.data();
        room = chainBuf.capacity();
    };

    auto appendData = [&](uint32_t srcAddr, uint32_t qwCount)
    {
        const uint64_t bytes64 = static_cast<uint64_t>(qwCount) * 16ull;
        uint32_t bytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
        // An address in main memory, as nearly all are, is itself.
        const bool plain = srcAddr < PS2_RAM_SIZE;
        const bool scratch = !plain && isScratchpad(srcAddr);
        uint32_t src = plain ? srcAddr : translateAddress(srcAddr);
        const uint8_t *base2;
        uint32_t maxSz2;
        if (scratch)
        {
            base2 = m_scratchpad;
            maxSz2 = PS2_SCRATCHPAD_SIZE;
        }
        else
        {
            base2 = m_rdram;
            maxSz2 = PS2_RAM_SIZE;
        }

        if (shareRepeats && !scratch && bytes >= kMinRepeatBytes && src < maxSz2 && bytes <= maxSz2 - src)
        {
            const uint32_t slot = ((src >> 4) * 0x9E3779B1u ^ bytes) >> 7;
            SentBlock &sent = t_sentBlocks[slot % kSentBlocks];
            if (sent.chain == t_chain && sent.src == src && sent.bytes == bytes)
            {
                if (used != pieceStart)
                    pieces.push_back({static_cast<uint32_t>(pieceStart), static_cast<uint32_t>(used - pieceStart)});
                pieceStart = used;
                pieces.push_back({sent.offset, bytes});
                repeatedBytes += bytes;
                return;
            }
            sent = {src, bytes, static_cast<uint32_t>(used), t_chain};
        }

        makeRoom(bytes);
        // Most are a few vertices: 64 bytes at a time, past the end.
        if (bytes <= 512u && src < maxSz2 && maxSz2 - src >= bytes + kOverrun) [[likely]]
        {
            const uint8_t *from = base2 + src;
            uint8_t *to = dest + used;
            for (uint32_t at = 0u; at < bytes; at += 64u)
            {
                const __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i *>(from + at));
                const __m128i b = _mm_loadu_si128(reinterpret_cast<const __m128i *>(from + at + 16u));
                const __m128i c = _mm_loadu_si128(reinterpret_cast<const __m128i *>(from + at + 32u));
                const __m128i d = _mm_loadu_si128(reinterpret_cast<const __m128i *>(from + at + 48u));
                _mm_storeu_si128(reinterpret_cast<__m128i *>(to + at), a);
                _mm_storeu_si128(reinterpret_cast<__m128i *>(to + at + 16u), b);
                _mm_storeu_si128(reinterpret_cast<__m128i *>(to + at + 32u), c);
                _mm_storeu_si128(reinterpret_cast<__m128i *>(to + at + 48u), d);
            }
            used += bytes;
            return;
        }

        while (bytes > 0)
        {
            if (src >= maxSz2)
                src = 0;
            uint32_t chunk = bytes;
            if (src + chunk > maxSz2)
                chunk = maxSz2 - src;
            if (chunk == 0)
                break;
            std::memcpy(dest + used, base2 + src, chunk);
            used += chunk;
            bytes -= chunk;
            src += chunk;
        }
    };

    auto appendVifTagData = [&](uint32_t localTagAddr)
    {
        uint32_t tagPhys = 0u;
        const bool plain = localTagAddr < PS2_RAM_SIZE;
        const bool tagScratch = !plain && isScratchpad(localTagAddr);
        tagPhys = plain ? localTagAddr : translateAddress(localTagAddr);

        const uint8_t *localBase = tagScratch ? m_scratchpad : m_rdram;
        const uint32_t localMax = tagScratch ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
        if (tagPhys + 16u > localMax)
            return;

        // CHCR.TTE sends the DMAtag's upper 64 bits to the channel before
        // the tag payload. VIF chains use those bytes for two VIFcodes.
        makeRoom(8u);
        std::memcpy(dest + used, localBase + tagPhys + 8u, 8u);
        used += 8u;
    };

    const bool isVifChannel =
        channelBase == 0x10009000u || channelBase == 0x10008000u;
    const bool transferTagData = isVifChannel && (chcr & 0x40u) != 0u;

    int tagsProcessed = 0;
    uint32_t lastTagUpper = (chcr >> 16) & 0xFFFFu;

    while (tagsProcessed < kMaxChainTags)
    {
        const uint32_t currentTagAddr = tagAddr;
        const bool plainTag = tagAddr < PS2_RAM_SIZE;
        const bool tagInSPR = !plainTag && isScratchpad(tagAddr);
        uint32_t physTag = tagAddr;
        if (!plainTag)
        {
            try
            {
                physTag = translateAddress(tagAddr);
            }
            catch (...)
            {
                break;
            }
        }
        const uint8_t *tagBase;
        uint32_t tagMax;
        if (tagInSPR)
        {
            tagBase = m_scratchpad;
            tagMax = PS2_SCRATCHPAD_SIZE;
        }
        else
        {
            tagBase = m_rdram;
            tagMax = PS2_RAM_SIZE;
        }
        if (physTag + 16 > tagMax)
            break;

        const uint8_t *tp = tagBase + physTag;
        uint64_t tag = loadScalar<uint64_t>(tp, 0, 16, "dma chain tag", tagAddr);
        uint16_t tagQwc = static_cast<uint16_t>(tag & 0xFFFF);
        uint32_t id = static_cast<uint32_t>((tag >> 28) & 0x7);
        const bool irq = ((tag >> 31) & 0x1ull) != 0ull;
        uint32_t addr = normalizeDmaAddress(static_cast<uint32_t>(tag >> 32));
        lastTagUpper = static_cast<uint32_t>((tag >> 16) & 0xFFFFu);
        ++tagsProcessed;

        // A list of references is a run of tags, each to vertices somewhere else
        // in memory: fetch those a few tags ahead.
        if (id == 3u && !tagInSPR)
        {
            constexpr uint32_t kAhead = 6u * 16u;
            if (physTag + kAhead + 16u <= tagMax)
            {
                uint64_t next;
                std::memcpy(&next, tp + kAhead, sizeof(next));
                const uint32_t nextAddr = static_cast<uint32_t>(next >> 32);
                if (((next >> 28) & 0x7u) == 3u && nextAddr < PS2_RAM_SIZE - 128u)
                {
                    _mm_prefetch(reinterpret_cast<const char *>(m_rdram + nextAddr), _MM_HINT_T0);
                    _mm_prefetch(reinterpret_cast<const char *>(m_rdram + nextAddr + 64u), _MM_HINT_T0);
                }
            }
        }

        // PS2X_DMA_RANGE=lo,hi: log chain tags that live in or point into [lo,hi).
        {
            static const std::pair<uint32_t, uint32_t> s_range = []()
            {
                const char *env = std::getenv("PS2X_DMA_RANGE");
                if (!env)
                    return std::pair<uint32_t, uint32_t>{0u, 0u};
                char *end = nullptr;
                const uint32_t lo = static_cast<uint32_t>(std::strtoul(env, &end, 0));
                const uint32_t hi = (end && *end == ',') ? static_cast<uint32_t>(std::strtoul(end + 1, nullptr, 0)) : 0u;
                return std::pair<uint32_t, uint32_t>{lo, hi};
            }();
            static std::atomic<uint32_t> s_rangeLogs{0};
            const uint32_t ta = currentTagAddr & 0x01FFFFFFu;
            const uint32_t aa = addr & 0x01FFFFFFu;
            if (s_range.second != 0u &&
                ((ta >= s_range.first && ta < s_range.second) || (aa >= s_range.first && aa < s_range.second)) &&
                s_rangeLogs.fetch_add(1, std::memory_order_relaxed) < 200u)
            {
                std::cerr << "[dma:range] ch=0x" << std::hex << channelBase << " tag@0x" << currentTagAddr
                          << " id=" << id << " qwc=0x" << tagQwc << " addr=0x" << addr << std::dec << std::endl;
            }
        }
        uint32_t dataAddr = 0;
        bool hasPayload = (tagQwc > 0);
        bool endChain = false;

        switch (id)
        {
        case 0:
            dataAddr = addr;
            tagAddr = tagAddr + 16;
            endChain = true;
            break;
        case 1:
            dataAddr = tagAddr + 16;
            tagAddr = dataAddr + static_cast<uint32_t>(tagQwc) * 16u;
            break;
        case 2:
            dataAddr = tagAddr + 16;
            tagAddr = addr;
            break;
        case 3:
        case 4:
            dataAddr = addr;
            tagAddr = tagAddr + 16;
            break;
        case 5:
            dataAddr = tagAddr + 16;
            {
                const uint32_t retAddr = dataAddr + static_cast<uint32_t>(tagQwc) * 16u;
                if (asp == 0u)
                {
                    asr0 = retAddr;
                    asp = 1u;
                }
                else if (asp == 1u)
                {
                    asr1 = retAddr;
                    asp = 2u;
                }
            }
            tagAddr = addr;
            break;
        case 6:
            dataAddr = tagAddr + 16;
            if (asp == 2u)
            {
                tagAddr = asr1;
                asp = 1u;
            }
            else if (asp == 1u)
            {
                tagAddr = asr0;
                asp = 0u;
            }
            else
            {
                endChain = true;
            }
            break;
        case 7:
            dataAddr = tagAddr + 16;
            endChain = true;
            break;
        default:
            hasPayload = false;
            endChain = true;
            break;
        }

        if (transferTagData)
            appendVifTagData(currentTagAddr);

        if (hasPayload)
            appendData(dataAddr, tagQwc);
        if (used + repeatedBytes > kMaxChainBytes)
        {
            static std::atomic<uint32_t> s_byteLogs{0};
            if (s_byteLogs.fetch_add(1, std::memory_order_relaxed) < 8u)
                std::cerr << "[dma:chain-bytes] ch=0x" << std::hex << channelBase
                          << " tadr=0x" << tagAddr << std::dec << " tags=" << tagsProcessed
                          << " bytes=" << used + repeatedBytes << std::endl;
            break;
        }
        if (irq && tieEnabled)
            endChain = true;
        if (endChain)
            break;
    }

    chainBuf.setSize(used);
    if (shareRepeats)
        t_lastPieces = std::max(pieces.size() + pieces.size() / 8u, t_lastPieces - t_lastPieces / 32u);

    if (tagsProcessed >= kMaxChainTags)
    {
        static std::atomic<uint32_t> s_capLogs{0};
        if (s_capLogs.fetch_add(1, std::memory_order_relaxed) < 8u)
            std::cerr << "[dma:chain-cap] ch=0x" << std::hex << channelBase << " tadr=0x" << tagAddr << std::dec
                      << " tags=" << tagsProcessed << std::endl;
    }
    {
        // The largest recent chain, forgotten slowly (1/32 per chain).
        const size_t hint = s_chainSizeHint[chainSlot].load(std::memory_order_relaxed);
        s_chainSizeHint[chainSlot].store(std::max(chainBuf.size(), hint - hint / 32u),
                                         std::memory_order_relaxed);
    }
    chcr = (chcr & ~(0x3u << 4)) | ((asp & 0x3u) << 4);
    chcr = (chcr & 0x0000FFFFu) | (lastTagUpper << 16);
    regs = {tagAddr, asr0, asr1, chcr};

    if (!chainBuf.empty())
    {
        if (!pieces.empty() && chainBuf.size() != pieceStart)
            pieces.push_back({static_cast<uint32_t>(pieceStart), static_cast<uint32_t>(chainBuf.size() - pieceStart)});
        out.pieces = std::move(pieces);
        out.chainData = std::move(chainBuf);
    }
}

bool PS2Memory::writeIORegister(uint32_t address, uint32_t value)
{
    if (m_asyncVif1 && !t_onAsyncVif1Worker)
    {
        // Setting up the next VIF1 DMA (D1 registers) need not wait for the
        // previous one: a kick copies its data, queues behind the one in
        // flight and completes in order (see pollAsyncVif1). The game kicks
        // each frame's display list without waiting for the last; waiting for
        // the whole VU1+GS pipeline here held the EE - and VBlank delivery,
        // and with it the cutscene audio sync - for 2-3 ms a frame on a slow
        // CPU (ported from the LCS runtime, where it was up to ~35 ms).
        // PS2X_VIF1_KICK_WAIT=1 restores the full wait.
        static const bool s_kickWait = std::getenv("PS2X_VIF1_KICK_WAIT") != nullptr;
        if (address >= 0x10009000u && address < 0x10009100u)
        {
            if (dmaSeq().active())
                std::fprintf(stderr, "[dmaseq] f=%llu t=%.1f write %x=%x\n",
                             static_cast<unsigned long long>(g_ps2PresentedFrameCounter.load()), dmaSeq().now(), address, value);
        }
        if (address >= 0x10009000u && address < 0x10009100u && !s_kickWait)
            waitForVif1KickSlot(address == 0x10009000u ? "d1Chcr" : address == 0x10009010u ? "d1Madr"
                                : address == 0x10009020u ? "d1Qwc" : address == 0x10009030u ? "d1Tadr" : "d1Other");
        else if ((address >= 0x10003C00u && address < 0x10004000u) || (address >= 0x10005000u && address < 0x10006000u) ||
            (address >= 0x10009000u && address < 0x10009100u) || (address >= 0x1000A000u && address < 0x1000A100u))
            waitForAsyncVif1(address == 0x10009000u ? "d1Chcr" : address == 0x10009010u ? "d1Madr" : address == 0x10009020u ? "d1Qwc" : address == 0x10009030u ? "d1Tadr" : (address >= 0x10009000u && address < 0x10009100u) ? "d1Other"
                             : (address >= 0x1000A000u && address < 0x1000A100u) ? "d2Write"
                                                                                  : "vifWrite"); // VIF1 / D1 / GIF DMA state
        else if (address == 0x1000E010u)
            pollAsyncVif1(); // D_STAT acknowledge: apply finished completions; later ones set their bits after
    }
    size_t timerIndex = 0u;
    uint32_t timerOffset = 0u;
    if (decodeEeTimerRegister(address, timerIndex, timerOffset))
    {
        EeTimer &timer = m_eeTimers[timerIndex];
        switch (timerOffset)
        {
        case kEeTimerCountOffset:
            timer.count = value & 0xFFFFu;
            timer.clockRemainder = 0u;
            break;
        case kEeTimerModeOffset:
        {
            const uint32_t previousMode = timer.mode;
            const uint32_t status = (previousMode & kEeTimerModeStatusMask) & ~(value & kEeTimerModeStatusMask);
            timer.mode = (value & kEeTimerModeConfigMask) | status;
            static const bool s_timerDebug = std::getenv("PS2X_TIMER_DEBUG") != nullptr;
            if (s_timerDebug && ((previousMode ^ timer.mode) & kEeTimerModeConfigMask) != 0u)
                std::fprintf(stderr, "[timer] T%zu mode %x -> %x\n", timerIndex, previousMode, timer.mode);
            if (((previousMode ^ timer.mode) & (kEeTimerModeClksMask | kEeTimerModeCue)) != 0u)
            {
                timer.clockRemainder = 0u;
            }
            if ((timer.mode & kEeTimerModeCue) == 0u)
            {
                timer.pendingCompare = 0u;
                timer.pendingOverflow = 0u;
            }
            if (timerIndex == 2u)
                traceEeTimer('m', value);
            break;
        }
        case kEeTimerCompareOffset:
            timer.compare = value & 0xFFFFu;
            if (timerIndex == 2u)
                traceEeTimer('c', value);
            break;
        case kEeTimerHoldOffset:
            timer.hold = value & 0xFFFFu;
            break;
        default:
            return false;
        }
        return true;
    }

    if (isGsPrivReg(address))
    {
        // NB: unreachable from write8/16/32/64 today since those all funnel IO
        // register writes through addresses in PS2_IO_BASE's range, which is
        // disjoint from PS2_GS_PRIV_REG_BASE; kept correct for direct callers.
        m_ioRegisters[address] = value;
        const uint32_t off = address & 7u;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            writeCsrHalf(gs_regs.csr, off, value);
        }
        else if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            const uint64_t mask = 0xFFFFFFFFull << (off * 8u);
            *reg = (*reg & ~mask) | (static_cast<uint64_t>(value) << (off * 8u));
        }
        m_gsWriteCount.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    if (address >= 0x10002000 && address <= 0x10002030)
    {
        if (address == 0x10002010)
        {
            m_ioRegisters[address] = value & ~(1u << 31);
            if (value & (1u << 30))
            {
                m_ioRegisters[0x10002000] = 0;
                m_ioRegisters[0x10002020] = 0;
                m_ioRegisters[0x10002030] = 0;
            }
        }
        else
        {
            m_ioRegisters[address] = value;
        }
        return true;
    }

    if (address == 0x1000E010u)
    {
        const uint32_t current = m_ioRegisters.value(address);
        uint32_t status = current & 0x3FFu;
        uint32_t mask = (current >> 16) & 0x3FFu;

        // D_STAT low bits are W1C status, high bits [16..25] toggle masks on write-one.
        status &= ~(value & 0x3FFu);
        mask ^= ((value >> 16) & 0x3FFu);

        uint32_t next = (current & ~((0x3FFu) | (0x3FFu << 16) | (1u << 31)));
        next |= status | (mask << 16);
        if ((status & mask) != 0u)
            next |= (1u << 31);
        m_ioRegisters[address] = next;
        return true;
    }

    m_ioRegisters[address] = value;

    if (address >= 0x10003C00u && address < 0x10003E00u)
    {
        m_vifWriteCount.fetch_add(1, std::memory_order_relaxed);

        switch (address)
        {
        case 0x10003C10u:     // VIF1_FBRST
            if (value & 0x1u) // RST
            {
                const bool wasPath3Masked = m_path3Masked;
                std::memset(&vif1_regs, 0, sizeof(vif1_regs));
                m_vif1Carry.clear(); // drop any partially received command
                m_vif1PendingPath2ImageQwc = 0u;
                m_vif1PendingPath2DirectHl = false;
                m_path3Masked = false;
                if (wasPath3Masked)
                    flushMaskedPath3Packets();
            }
            if (value & 0x8u) // STC
            {
                vif1_regs.stat &= ~((1u << 8) | (1u << 9) | (1u << 10) | (1u << 11) | (1u << 12) | (1u << 13));
            }
            break;
        case 0x10003C30u:
            vif1_regs.mark = value & 0xFFFFu;
            vif1_regs.stat &= ~(1u << 6); // clear MRK flag on CPU write
            break;
        case 0x10003C40u:
            vif1_regs.cycle = value & 0xFFFFu;
            break;
        case 0x10003C50u:
            vif1_regs.mode = value & 0x3u;
            break;
        case 0x10003C60u:
            vif1_regs.num = value & 0xFFu;
            break;
        case 0x10003C70u:
            vif1_regs.mask = value;
            break;
        case 0x10003C80u:
            vif1_regs.code = value;
            break;
        case 0x10003C90u:
            vif1_regs.itops = value & 0x3FFu;
            break;
        case 0x10003CA0u:
            vif1_regs.base = value & 0x3FFu;
            break;
        case 0x10003CB0u:
            vif1_regs.ofst = value & 0x3FFu;
            break;
        case 0x10003CC0u:
            vif1_regs.tops = value & 0x3FFu;
            break;
        case 0x10003CD0u:
            vif1_regs.itop = value & 0x3FFu;
            break;
        case 0x10003CE0u:
            vif1_regs.top = value & 0x3FFu;
            break;
        default:
            break;
        }

        return true;
    }

    if (address >= 0x10003800u && address < 0x10003A00u)
    {
        m_vifWriteCount.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    if (address >= 0x10008000 && address < 0x1000F000)
    {
        if (address == 0x1000E000u) // D_CTRL
            m_dmacControlWritten = true;
        if ((address & 0xFF) == 0x00 && (value & 0x100))
        {
            if (!dmacEnabled())
            {
                return true;
            }

            const uint32_t channelBase = address & 0xFFFFFF00;
            const uint32_t madr = normalizeDmaAddress(m_ioRegisters[channelBase + 0x10]);
            const uint32_t qwc = m_ioRegisters[channelBase + 0x20];
            m_dmaStartCount.fetch_add(1, std::memory_order_relaxed);

            if (tryProcessScratchpadDma(channelBase, value))
            {
                return true;
            }

            if ((channelBase == 0x1000A000u || channelBase == 0x10009000u || channelBase == 0x10008000u) && (m_gsVRAM || channelBase == 0x10008000u))
            {
                auto enqueueTransfer = [&](uint32_t srcAddr, uint32_t qwCount)
                {
                    if (qwCount == 0)
                        return;
                    const bool scratch = isScratchpad(srcAddr);
                    PendingTransfer pt;
                    pt.fromScratchpad = scratch;
                    pt.srcAddr = srcAddr;
                    pt.qwc = qwCount;
                    if (channelBase == 0x1000A000u)
                        m_pendingGifTransfers.push_back(std::move(pt));
                    else if (channelBase == 0x10009000u)
                        m_pendingVif1Transfers.push_back(std::move(pt));
                    else if (channelBase == 0x10008000u)
                        m_pendingVif0Transfers.push_back(std::move(pt));
                };

                uint32_t chcr = value;
                uint32_t mode = (chcr >> 2) & 0x3;

                if (mode == 0 && qwc > 0)
                {
                    enqueueTransfer(madr, qwc);
                }
                else if (mode == 1)
                {
                    DmaChainRegs regs{normalizeDmaAddress(m_ioRegisters[channelBase + 0x30]), m_ioRegisters[channelBase + 0x40],
                                      m_ioRegisters[channelBase + 0x50], chcr};
                    PendingTransfer pt;
                    pt.fromScratchpad = false;
                    pt.srcAddr = 0;
                    pt.qwc = 0;
                    gatherDmaChain(channelBase, channelBase == 0x10009000u && m_asyncVif1 && !t_onAsyncVif1Worker, regs, pt);
                    m_ioRegisters[channelBase + 0x30] = regs.tadr;
                    m_ioRegisters[channelBase + 0x40] = regs.asr0;
                    m_ioRegisters[channelBase + 0x50] = regs.asr1;
                    m_ioRegisters[channelBase + 0x00] = regs.chcr;
                    if (!pt.chainData.empty())
                    {
                        if (channelBase == 0x1000A000)
                            m_pendingGifTransfers.push_back(std::move(pt));
                        else if (channelBase == 0x10009000u)
                            m_pendingVif1Transfers.push_back(std::move(pt));
                        else if (channelBase == 0x10008000u)
                            m_pendingVif0Transfers.push_back(std::move(pt));
                    }
                }
                else if (qwc > 0)
                {
                    enqueueTransfer(madr, qwc);
                }

                const bool autoProcessTransfers =
                    (channelBase == 0x1000A000u) ? (m_gifPacketCallback || m_gifArbiter != nullptr) : true;
                if (autoProcessTransfers)
                {
                    processPendingTransfers();
                }
            }
        }
        return true;
    }

    if (address >= 0x10000000 && address < 0x10010000)
    {
        if (address >= 0x10000200 && address < 0x10000300)
        {
            return true;
        }
        if (address >= 0x10000000 && address < 0x10000100)
        {
            return true;
        }
    }

    return false;
}

bool PS2Memory::tryProcessScratchpadDma(uint32_t channelBase, uint32_t chcr)
{
    static constexpr uint32_t kSprFromChannel = 0x1000D000u;
    static constexpr uint32_t kSprToChannel = 0x1000D400u;
    if (channelBase != kSprFromChannel && channelBase != kSprToChannel)
        return false;

    const uint32_t mode = (chcr >> 2u) & 0x3u;
    if (mode != 0u)
        return false;

    const uint32_t qwc = m_ioRegisters[channelBase + 0x20u] & 0xFFFFu;
    const uint32_t byteCount = qwc * 16u;
    const uint32_t originalMadr = m_ioRegisters[channelBase + 0x10u] & 0x7FFFFFF0u;
    const uint32_t originalSadr = m_ioRegisters[channelBase + 0x80u] & 0x3FF0u;

    uint32_t mainOffset = 0u;
    try
    {
        mainOffset = translateAddress(originalMadr);
    }
    catch (const std::exception &)
    {
        return false;
    }

    if (mainOffset > PS2_RAM_SIZE || byteCount > PS2_RAM_SIZE - mainOffset)
        return false;

    const bool fromScratchpad = channelBase == kSprFromChannel;
    uint32_t scratchOffset = originalSadr;
    uint32_t bytesLeft = byteCount;
    uint32_t copied = 0u;
    while (bytesLeft != 0u)
    {
        const uint32_t scratchChunk = PS2_SCRATCHPAD_SIZE - scratchOffset;
        const uint32_t chunk = std::min(bytesLeft, scratchChunk);
        if (fromScratchpad)
        {
            std::memcpy(m_rdram + mainOffset + copied, m_scratchpad + scratchOffset, chunk);
            markModified(mainOffset + copied, chunk);
        }
        else
        {
            std::memcpy(m_scratchpad + scratchOffset, m_rdram + mainOffset + copied, chunk);
        }

        copied += chunk;
        bytesLeft -= chunk;
        scratchOffset = (scratchOffset + chunk) & (PS2_SCRATCHPAD_SIZE - 1u);
    }

    m_ioRegisters[channelBase + 0x10u] = (originalMadr + byteCount) & 0x7FFFFFF0u;
    m_ioRegisters[channelBase + 0x20u] = 0u;
    m_ioRegisters[channelBase + 0x80u] = (originalSadr + byteCount) & 0x3FF0u;
    completeDmacChannel(channelBase, fromScratchpad ? 8u : 9u);
    return true;
}

void PS2Memory::completeDmacChannel(uint32_t channelBase, uint32_t cause)
{
    static constexpr uint32_t kDStat = 0x1000E010u;
    m_ioRegisters[channelBase] &= ~0x100u;

    uint32_t dstat = m_ioRegisters.value(kDStat);
    dstat |= 1u << cause;
    const uint32_t status = dstat & 0x3FFu;
    const uint32_t mask = (dstat >> 16u) & 0x3FFu;
    if ((status & mask) != 0u)
        dstat |= 1u << 31u;
    else
        dstat &= ~(1u << 31u);
    m_ioRegisters[kDStat] = dstat;
    queueCompletedDmacCause(cause);
}

bool PS2Memory::onAsyncVif1Worker()
{
    return t_onAsyncVif1Worker;
}

void ps2PcSampleCurrentThread(const char *selectorEnv);

uint64_t ps2Vif1StreamCommitted()
{
    return g_vif1BatchesCommitted.load(std::memory_order_acquire);
}

uint64_t ps2Vif1StreamPosition()
{
    return t_streamPos;
}

namespace
{
    // Spare VIF1 chain buffers kept for the EE (a batch holds one or two, and at
    // most one batch waits behind the worker's), each up to a size that bounds
    // what the pool can hold on to.
    constexpr size_t kVif1FreeChains = 6u;
    constexpr size_t kVif1PooledChainBytes = 8u << 20;
    // GS work queue bound, and the packet buffers kept for reuse: several wake
    // batches' worth (enqueueGsWork), of packet sizes; larger ones (big DIRECT
    // uploads) are freed rather than kept.
    constexpr size_t kGsMaxQueued = 4096u;
    // Packets the producer gathers before taking the queue lock (enqueueGsWork),
    // and the spare packet buffers it keeps for them.
    constexpr size_t kGsPublishBatch = 32u;
    constexpr size_t kGsProducerBuffers = 2u * kGsPublishBatch;
    constexpr size_t kGsFreeBuffers = 1024u;
    constexpr size_t kGsPooledBufferBytes = 64u << 10;
}

// VU1 execution time, nested inside the worker's unpack phase (the MSCAL /
// MSCNT callbacks in ps2_vif1_interpreter.cpp). Only written when
// PS2X_VU1_TIMERS is set.
std::atomic<uint64_t> g_vu1ExecNs{0};
std::atomic<uint64_t> g_vu1ExecCalls{0};
std::atomic<uint64_t> g_vif1Commands{0};
std::atomic<uint64_t> g_vif1CarryBytes{0};
std::atomic<uint64_t> g_vif1CarryCalls{0};
std::atomic<uint64_t> g_vif1OpcodeCounts[128];

// PS2X_VIF1_CAPTURE=<file>,<startFrame>,<batches>: whole VIF1 batches as the
// worker gets them, with the state they start from, for tools/vif1_replay.
// Layout per batch: 'VIFB', data bytes, sizeof(VU1State), pending PATH2 image
// qwords, then VIFRegisters, VU1State, VU1 code, VU1 data, the data.
const VU1State *g_ps2Vu1CaptureState = nullptr;

void PS2Memory::captureVif1Batch(const std::vector<PendingTransfer> &batch)
{
    static FILE *s_file = nullptr;
    static uint64_t s_start = 0;
    static uint32_t s_left = 0;
    static const bool s_init = []()
    {
        if (const char *env = std::getenv("PS2X_VIF1_CAPTURE"))
        {
            const std::string spec(env);
            const size_t c1 = spec.find(','), c2 = spec.rfind(',');
            s_file = std::fopen(spec.substr(0, c1).c_str(), "wb");
            s_start = std::strtoull(spec.c_str() + c1 + 1, nullptr, 10);
            s_left = static_cast<uint32_t>(std::strtoul(spec.c_str() + c2 + 1, nullptr, 10));
        }
        return s_file != nullptr;
    }();
    if (!s_init || s_left == 0u || g_ps2Vu1CaptureState == nullptr ||
        g_ps2PresentedFrameCounter.load(std::memory_order_relaxed) < s_start)
        return;
    uint32_t bytes = 0;
    for (const PendingTransfer &transfer : batch)
        transfer.forEachPiece([&](const uint8_t *, uint32_t size) { bytes += size; });
    const uint32_t header[4] = {0x42464956u, bytes, static_cast<uint32_t>(sizeof(VU1State)), m_vif1PendingPath2ImageQwc};
    std::fwrite(header, sizeof(header), 1, s_file);
    std::fwrite(&vif1_regs, sizeof(vif1_regs), 1, s_file);
    std::fwrite(g_ps2Vu1CaptureState, sizeof(VU1State), 1, s_file);
    std::fwrite(m_vu1Code, 1, PS2_VU1_CODE_SIZE, s_file);
    std::fwrite(m_vu1Data, 1, PS2_VU1_DATA_SIZE, s_file);
    for (const PendingTransfer &transfer : batch)
        transfer.forEachPiece([&](const uint8_t *data, uint32_t size) { std::fwrite(data, 1, size, s_file); });
    std::fflush(s_file);
    if (--s_left == 0u)
        std::cerr << "[vif1:capture] done" << std::endl;
}

void PS2Memory::returnVif1ChainBuffer(Ps2ChainBytes &&buffer)
{
    if (buffer.capacity() == 0u || buffer.capacity() > kVif1PooledChainBytes || m_vif1FreeChains.size() >= kVif1FreeChains)
        return;
    buffer.clear();
    m_vif1FreeChains.push_back(std::move(buffer));
}

Ps2ChainBytes PS2Memory::takeVif1ChainBuffer(size_t sizeHint, bool fromPool)
{
    Ps2ChainBytes buffer;
    if (fromPool)
    {
        std::lock_guard<std::mutex> lock(m_vif1QueueMutex);
        if (!m_vif1FreeChains.empty())
        {
            buffer = std::move(m_vif1FreeChains.back());
            m_vif1FreeChains.pop_back();
        }
    }
    // The buffer is empty, so this copies nothing.
    const size_t wanted = std::min(sizeHint, kVif1PooledChainBytes);
    if (buffer.capacity() < wanted)
        buffer.reserve(wanted);
    return buffer;
}

void PS2Memory::asyncVif1WorkerLoop()
{
    t_onAsyncVif1Worker = true;
    ThreadNaming::SetCurrentThreadName("Vu1Worker");
    // VU1 programs, VIF unpacking and GS packets: nothing here wants
    // round-to-nearest, so stay in the VU's rounding and runs switch nothing.
    ps2VuUseVuRoundingOnThisThread();
    ps2PcSampleCurrentThread("PS2X_PC_SAMPLE_VIF1");
    // PS2X_VU1_TIMERS: where the worker's time goes (waiting for a batch,
    // unpacking it, handing the packets to the GS). Opt-in because it costs
    // two clock reads per phase; the percentages are what matter, not the
    // absolute times.
    static const bool s_timers = std::getenv("PS2X_VU1_TIMERS") != nullptr;
    using Clock = std::chrono::steady_clock;
    double timerWait = 0.0, timerUnpack = 0.0, timerGs = 0.0;
    uint64_t timerBatches = 0, timerBytes = 0, timerTransfers = 0;
    auto ms = [](Clock::time_point a, Clock::time_point b)
    { return std::chrono::duration<double, std::milli>(b - a).count(); };
    auto reportTimers = [&]()
    {
        if (!s_timers || timerBatches < 240)
            return;
        const double total = timerWait + timerUnpack + timerGs;
        const double execMs = static_cast<double>(g_vu1ExecNs.exchange(0, std::memory_order_relaxed)) / 1e6;
        const uint64_t execCalls = g_vu1ExecCalls.exchange(0, std::memory_order_relaxed);
        const uint64_t commands = g_vif1Commands.exchange(0, std::memory_order_relaxed);
        const uint64_t carryBytes = g_vif1CarryBytes.exchange(0, std::memory_order_relaxed);
        const uint64_t carryCalls = g_vif1CarryCalls.exchange(0, std::memory_order_relaxed);
        uint64_t opcodes[128];
        for (int i = 0; i < 128; ++i)
            opcodes[i] = g_vif1OpcodeCounts[i].exchange(0, std::memory_order_relaxed);
        std::fprintf(stderr,
                     "[vu1] batches=%llu transfers=%llu bytes=%.1fMB wait=%.1fms unpack=%.1fms (of which VU1 "
                     "exec %.1fms in %llu kicks) gs=%.1fms | per batch: wait=%.1fus unpack=%.1fus gs=%.1fus "
                     "(unpack %.1fMB/s) | vif commands=%llu (%.1fB/command) carry=%llu calls %.1fMB\n",
                     static_cast<unsigned long long>(timerBatches), static_cast<unsigned long long>(timerTransfers),
                     static_cast<double>(timerBytes) / (1024.0 * 1024.0), timerWait, timerUnpack, execMs,
                     static_cast<unsigned long long>(execCalls), timerGs,
                     total > 0.0 ? timerWait * 1000.0 / static_cast<double>(timerBatches) : 0.0,
                     total > 0.0 ? timerUnpack * 1000.0 / static_cast<double>(timerBatches) : 0.0,
                     total > 0.0 ? timerGs * 1000.0 / static_cast<double>(timerBatches) : 0.0,
                     timerUnpack > 0.0 ? (static_cast<double>(timerBytes) / (1024.0 * 1024.0)) / (timerUnpack / 1000.0) : 0.0,
                     static_cast<unsigned long long>(commands),
                     commands ? static_cast<double>(timerBytes) / static_cast<double>(commands) : 0.0,
                     static_cast<unsigned long long>(carryCalls),
                     static_cast<double>(carryBytes) / (1024.0 * 1024.0));
        // Top opcodes by count, so the unpack target is chosen from numbers.
        {
            std::string top;
            for (int n = 0; n < 6; ++n)
            {
                int best = -1;
                for (int i = 0; i < 128; ++i)
                    if (opcodes[i] != 0 && (best < 0 || opcodes[i] > opcodes[best]))
                        best = i;
                if (best < 0)
                    break;
                char line[64];
                std::snprintf(line, sizeof line, " 0x%02x=%llu (%.0f%%)", best,
                              static_cast<unsigned long long>(opcodes[best]),
                              commands ? 100.0 * static_cast<double>(opcodes[best]) / static_cast<double>(commands) : 0.0);
                top += line;
                opcodes[best] = 0;
            }
            std::fprintf(stderr, "[vu1]   opcodes:%s\n", top.c_str());
        }
        timerWait = timerUnpack = timerGs = 0.0;
        timerBatches = timerBytes = timerTransfers = 0;
    };
    std::vector<PendingTransfer> batch;
    std::vector<Vif1Parallel::Segment> segments;
    uint64_t betweenTick = 0, betweenBatches = 0;
    Vif1InBetween::Stats betweenStats;
    // PS2X_INTERP_T=<0..1>: all pictures in between there (a test: at 1 they are
    // the game's own, bit for bit, at 0 the ones before).
    static const float s_betweenFraction = []()
    {
        const char *env = std::getenv("PS2X_INTERP_T");
        return env != nullptr ? static_cast<float>(std::atof(env)) : -1.0f;
    }();
    for (;;)
    {
        const auto waitStart = s_timers ? Clock::now() : Clock::time_point();
        {
            std::unique_lock<std::mutex> lock(m_vif1QueueMutex);
            // The last batch's buffers go back to the EE (takeVif1ChainBuffer),
            // unless the GS frontend has them (BatchEnd).
            for (PendingTransfer &done : batch)
                returnVif1ChainBuffer(std::move(done.chainData));
            batch.clear();
            m_vif1QueueCv.wait(lock, [this]()
                               { return m_vif1Stop || !m_vif1Batches.empty(); });
            if (m_vif1Batches.empty())
                return;
            batch = std::move(m_vif1Batches.front());
            m_vif1Batches.pop_front();
            static uint64_t s_popped = 0;
            t_streamPos = s_popped++; // batches are popped in commit order
            m_vif1BatchPos = t_streamPos;
            m_vif1WorkerActive = true;
        }
        // A kick waiting for a queue slot (waitForVif1KickSlot) has one now.
        m_vif1IdleCv.notify_all();
        const auto unpackStart = s_timers ? Clock::now() : Clock::time_point();
        if (s_timers)
            timerWait += ms(waitStart, unpackStart);
        captureVif1Batch(batch);
        if (!m_vif1Parallel && m_vif1ParallelFactory && m_asyncGs)
        {
            m_vif1Parallel = m_vif1ParallelFactory();
            m_vif1ParallelFactory = nullptr;
        }
        bool ranParallel = false;
        if (m_vif1Parallel)
        {
            segments.clear();
            for (const PendingTransfer &transfer : batch)
                if (!transfer.chainData.empty())
                    transfer.forEachPiece([&](const uint8_t *data, uint32_t size) { segments.push_back({data, size}); });
            uint32_t between = m_inBetweenSink.begin ? g_ps2InBetweenPictures.load(std::memory_order_relaxed) : 0u;
            float fractions[Vif1InBetween::kMaxPictures] = {};
            // When it was sent, not when this thread came to it: a late thread takes
            // two pictures within a VBlank, and there is nothing between those.
            const uint64_t tick = batch.empty() ? betweenTick : batch.front().vsyncTick, last = std::exchange(betweenTick, tick);
            if (between != 0u && s_betweenFraction >= 0.0f)
                std::fill(std::begin(fractions), std::end(fractions), s_betweenFraction);
            else if (between != 0u)
                between = Vif1InBetween::times(static_cast<double>(tick - last), g_ps2InBetweenShow.load(std::memory_order_relaxed) - static_cast<double>(last),
                                               g_ps2InBetweenStep.load(std::memory_order_relaxed), between, fractions);
            m_vif1Parallel->setInBetween(between, fractions, static_cast<double>(tick - last), tick);
            ranParallel = m_vif1Parallel->run(segments);
            // PS2X_INTERP_STATS=1: what was found to put in between, every 10 s.
            static const bool s_betweenStats = std::getenv("PS2X_INTERP_STATS") != nullptr;
            if (s_betweenStats && between != 0u && ++betweenBatches % 600u == 0u)
            {
                const Vif1InBetween::Stats &now = m_vif1Parallel->inBetweenStats();
                const double n = std::max<double>(1.0, static_cast<double>(now.pictures - betweenStats.pictures));
                std::fprintf(stderr,
                             "[interp] per picture: %.1f objects still, %.1f moved, %.1f people; new %.2f, of them %.2f people, %.2f of "
                             "unknown shape; %llu cuts in %.0f\n",
                             (now.still - betweenStats.still) / n, (now.moved - betweenStats.moved) / n, (now.bones - betweenStats.bones) / n,
                             (now.unmatched - betweenStats.unmatched) / n, (now.unmatchedBones - betweenStats.unmatchedBones) / n,
                             (now.unknown - betweenStats.unknown) / n, static_cast<unsigned long long>(now.cuts - betweenStats.cuts), n);
                betweenStats = now;
            }
        }
        for (PendingTransfer &transfer : batch)
        {
            if (!transfer.chainData.empty() && !ranParallel)
            {
                transfer.forEachPiece([&](const uint8_t *data, uint32_t size)
                                      {
                                          if (m_asyncGs)
                                              setVif1Stable(data, size);
                                          processVIF1Data(data, size);
                                      });
                setVif1Stable(nullptr, 0u);
                if (s_timers)
                {
                    timerBytes += transfer.chainData.size();
                    ++timerTransfers;
                }
            }
        }
        if (s_timers)
            timerUnpack += ms(unpackStart, Clock::now());
        const auto gsStart = s_timers ? Clock::now() : Clock::time_point();
        if (m_asyncGs)
        {
            // Finished once the GS frontend has processed this batch's packets.
            {
                std::lock_guard<std::mutex> lock(m_vif1QueueMutex);
                ++m_gsPendingBatches;
                m_vif1WorkerActive = false;
            }
            GsWorkItem end;
            end.kind = GsWorkItem::Kind::BatchEnd;
            if (ranParallel)
            {
                end.inBetween = m_vif1Parallel->inBetweenPictures();
                end.inBetweenUsable = m_vif1Parallel->inBetweenUsable();
            }
            for (PendingTransfer &transfer : batch)
                if (transfer.chainData.capacity() != 0u)
                    end.chains.push_back(std::move(transfer.chainData));
            enqueueGsWork(std::move(end));
            if (s_timers)
            {
                timerGs += ms(gsStart, Clock::now());
                ++timerBatches;
                reportTimers();
            }
            continue;
        }
        {
            std::lock_guard<Ps2SpinLock> gifLock(m_gifArbiterMutex);
            if (m_gifArbiter)
                m_gifArbiter->drain();
        }
        if (s_timers)
        {
            timerGs += ms(gsStart, Clock::now());
            ++timerBatches;
            reportTimers();
        }
        m_vif1Finished.fetch_add(1u, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(m_vif1QueueMutex);
            m_vif1WorkerActive = false;
        }
        m_vif1IdleCv.notify_all();
    }
}

bool PS2Memory::deferGsWork() const
{
    return m_asyncGs && t_onAsyncVif1Worker;
}

void PS2Memory::enqueueGsWork(GsWorkItem &&item)
{
    item.streamPos = t_streamPos;
    // The producer (the VU1 worker) gathers packets (submitGifPacket builds them
    // in m_gsLocal directly) and hands them over a group at a time: per packet, the queue lock - its cache line and the queue's,
    // last written by the frontend - cost the worker ~4% of its time. Anything
    // but a packet goes at once, with what came before it: a batch's end is what
    // the EE waits for, and nothing waits on a packet alone (PATH3 waits for the
    // batch's end, waitForAsyncVif1).
    const bool urgent = item.kind != GsWorkItem::Kind::Packet && item.kind != GsWorkItem::Kind::Image;
    m_gsLocal.push_back(std::move(item));
    if (urgent || m_gsLocal.size() >= kGsPublishBatch)
        publishGsWork(urgent);
}

void PS2Memory::publishGsWork(bool urgent)
{
    bool wake = false;
    {
        std::unique_lock<std::mutex> lock(m_gsQueueMutex);
        // Bounded so the VU1 worker cannot run far ahead of the GS.
        constexpr size_t kMaxQueued = kGsMaxQueued;
        const size_t adding = m_gsLocal.size();
        if (m_gsQueue.size() + adding > kMaxQueued)
        {
            g_ps2GsSpaceBlocks.fetch_add(1u, std::memory_order_relaxed);
            ++m_gsProducersWaiting;
            m_gsSpaceCv.wait(lock, [this, adding]()
                             { return m_gsQueue.size() + adding <= kMaxQueued || m_gsStop; });
            --m_gsProducersWaiting;
        }
        m_gsQueue.insert(m_gsQueue.end(), std::make_move_iterator(m_gsLocal.begin()), std::make_move_iterator(m_gsLocal.end()));
        while (m_gsProducerBuffers.size() < kGsProducerBuffers && !m_gsFreeBuffers.empty())
        {
            m_gsProducerBuffers.push_back(std::move(m_gsFreeBuffers.back()));
            m_gsFreeBuffers.pop_back();
        }
        if (!m_gsThread.joinable())
            m_gsThread = std::thread([this]()
                                     { gsFrontendLoop(); });
        // Waking the frontend is a system call, and it drains the queue faster than
        // packets come, so it was asleep for nearly each of ~500k packets a second
        // (a tenth of the VU1 worker's time). Wake it for a batch's end and other
        // non-packet work at once, otherwise once some packets have gathered; it
        // also wakes by itself within a millisecond (gsFrontendLoop). At 32 the
        // wake-ups were still ~3% of the VU1 worker; 256 packets are about half
        // that millisecond's worth.
        constexpr size_t kWakeBatch = 256u;
        wake = m_gsConsumerWaiting && (urgent || m_gsQueue.size() >= kWakeBatch);
    }
    m_gsLocal.clear();
    if (wake)
        m_gsQueueCv.notify_one();
}

void PS2Memory::gsFrontendLoop()
{
    ThreadNaming::SetCurrentThreadName("GsFrontend");
    ps2PcSampleCurrentThread("PS2X_PC_SAMPLE_FE");
    // PS2X_GS_FRONTEND_STATS: wall time waiting for work vs processing it (by
    // item kind), every ~5 s, to tell a busy frontend from a blocked one.
    static const bool s_stats = std::getenv("PS2X_GS_FRONTEND_STATS") != nullptr;
    using Clock = std::chrono::steady_clock;
    double idleSeconds = 0.0, packetSeconds = 0.0, otherSeconds = 0.0;
    uint64_t packets = 0, packetBytes = 0;
    auto statStart = Clock::now();
    // Everything queued is taken in one go, and the buffers of the packets done
    // go back in the same lock: per packet, the queue lock and a wake-up each way
    // cost the VU1 worker and this thread a good part of their time on a laptop.
    std::vector<GsWorkItem> batch; // swapped with m_gsQueue: the two keep their capacity
    std::vector<std::vector<uint8_t>> spent;
    std::vector<std::unique_ptr<Vif1PacketBundle>> spentBundles, spentLayers;
    // The arbiter's lock and the GS's are taken for a few packets at a time: per
    // packet, taking and releasing them was a tenth of this thread's work.
    constexpr unsigned kRunPackets = 16u;
    struct PacketRun
    {
        PS2Memory &memory;
        unsigned packets = 0;
        void next()
        {
            if (packets == kRunPackets)
                end();
            if (packets++ != 0u)
                return;
            memory.m_gifArbiterMutex.lock();
            if (memory.m_packetRunBeginCallback)
                memory.m_packetRunBeginCallback();
        }
        void end()
        {
            if (packets == 0u)
                return;
            packets = 0u;
            if (memory.m_packetRunEndCallback)
                memory.m_packetRunEndCallback();
            memory.m_gifArbiterMutex.unlock();
            if (memory.m_packetRunAfterCallback)
                memory.m_packetRunAfterCallback();
        }
    } run{*this};
    for (;;)
    {
        const auto waitStart = s_stats ? Clock::now() : Clock::time_point{};
        bool wakeProducers = false;
        {
            std::unique_lock<std::mutex> lock(m_gsQueueMutex);
            for (auto &buffer : spent)
                if (m_gsFreeBuffers.size() < kGsFreeBuffers && buffer.capacity() <= kGsPooledBufferBytes)
                    m_gsFreeBuffers.push_back(std::move(buffer));
            spent.clear();
            m_gsBundlesOut -= spentBundles.size();
            for (auto &bundle : spentBundles)
                m_gsFreeBundles.push_back(std::move(bundle));
            if (!spentBundles.empty() && m_gsProducersWaiting != 0u)
                m_gsSpaceCv.notify_all();
            spentBundles.clear();
            for (auto &bundle : spentLayers)
                m_gsFreeBundles.push_back(std::move(bundle));
            spentLayers.clear();
            while (m_gsQueue.empty() && !m_gsStop)
            {
                // Timed: packets below the wake batch (enqueueGsWork) are picked up
                // within a millisecond even if no more follow.
                m_gsConsumerWaiting = true;
                m_gsQueueCv.wait_for(lock, std::chrono::milliseconds(1));
                m_gsConsumerWaiting = false;
            }
            if (m_gsQueue.empty())
                return;
            batch.swap(m_gsQueue);
            wakeProducers = m_gsProducersWaiting != 0u;
        }
        if (wakeProducers)
            m_gsSpaceCv.notify_all();
        const auto workStart = s_stats ? Clock::now() : Clock::time_point{};
        if (s_stats)
            idleSeconds += std::chrono::duration<double>(workStart - waitStart).count();
        for (GsWorkItem &item : batch)
        {
            const auto itemStart = s_stats ? Clock::now() : Clock::time_point{};
            switch (item.kind)
            {
            case GsWorkItem::Kind::Packet:
                run.next();
                t_streamPos = item.streamPos;
                submitGifPacketNow(item.path, item.data.data(), static_cast<uint32_t>(item.data.size()), item.drain,
                                   item.path2DirectHl);
                break;
            case GsWorkItem::Kind::Image:
                run.next();
                t_streamPos = item.streamPos;
                submitGifImageNow(item.image, item.imageBytes, item.last, item.path2DirectHl);
                break;
            case GsWorkItem::Kind::Bundle:
            {
                t_streamPos = item.streamPos;
                const unsigned layers = m_inBetweenSink.begin ? item.bundle->layers : 0u;
                std::array<size_t, Vif1InBetween::kMaxPictures> at{};
                // The pictures in between, as far as the real one is.
                const auto layersUpTo = [&](uint32_t program, size_t most)
                {
                    bool first = true;
                    for (unsigned k = 0; k < layers; ++k)
                    {
                        const Vif1PacketBundle &layer = *item.bundle->layer[k];
                        if (at[k] < layer.entries.size() && layer.entries[at[k]].program <= program && std::exchange(first, false))
                        {
                            run.next();
                            std::lock_guard<Ps2SpinLock> gifLock(m_gifArbiterMutex);
                            if (m_gifArbiter && !m_gifArbiter->empty())
                                m_gifArbiter->drain(); // the registers they are drawn with
                        }
                        for (size_t n = 0; n < most && at[k] < layer.entries.size() && layer.entries[at[k]].program <= program; ++at[k], ++n)
                        {
                            run.next();
                            m_inBetweenSink.packet(k, layer.data.data() + layer.entries[at[k]].offset, layer.entries[at[k]].size);
                        }
                    }
                };
                if (layers != 0u)
                {
                    run.next();
                    m_inBetweenSink.begin(layers, item.bundle->motion.data());
                }
                const std::vector<Vif1PacketBundle::Entry> &entries = item.bundle->entries;
                for (size_t e = 0; e < entries.size(); ++e)
                {
                    const Vif1PacketBundle::Entry &entry = entries[e];
                    const bool other = entry.path != GifPathId::Path1 || entry.flushMaskedPath3 || entry.image != nullptr;
                    if (layers != 0u && other)
                        layersUpTo(entry.program, SIZE_MAX); // before it changes what they are drawn with
                    run.next();
                    if (layers != 0u)
                        m_inBetweenSink.source(!other);
                    if (entry.flushMaskedPath3)
                        flushMaskedPath3Packets();
                    else if (entry.image != nullptr)
                        submitGifImageNow(entry.image, entry.size, entry.last, entry.path2DirectHl);
                    else
                        submitGifPacketNow(entry.path, item.bundle->data.data() + entry.offset, entry.size, entry.drain,
                                           entry.path2DirectHl);
                    // Packet by packet, so that the same thing in every picture
                    // comes in a row and is one draw: most objects are drawn in
                    // two passes by one program. PS2X_INTERP_BY_PACKET=0: a
                    // whole stretch for one picture after the other.
                    static const bool s_byPacket = []()
                    {
                        const char *env = std::getenv("PS2X_INTERP_BY_PACKET");
                        return env == nullptr || std::atoi(env) != 0;
                    }();
                    if (s_byPacket && layers != 0u && !other)
                    {
                        if (e + 1u < entries.size() && entries[e + 1u].program != entry.program)
                            layersUpTo(entry.program, SIZE_MAX);
                        else
                            layersUpTo(entry.program, 1u);
                    }
                }
                if (layers != 0u)
                {
                    layersUpTo(~0u, SIZE_MAX);
                    run.next();
                    m_inBetweenSink.begin(0u, nullptr);
                }
                for (unsigned k = 0; k < std::exchange(item.bundle->layers, 0u); ++k)
                {
                    item.bundle->layer[k]->data.clear();
                    item.bundle->layer[k]->entries.clear();
                    spentLayers.push_back(std::move(item.bundle->layer[k]));
                }
                item.bundle->data.clear();
                item.bundle->entries.clear();
                spentBundles.push_back(std::move(item.bundle));
                break;
            }
            case GsWorkItem::Kind::FlushMaskedPath3:
                run.next();
                flushMaskedPath3Packets();
                break;
            case GsWorkItem::Kind::BatchEnd:
            {
                run.end();
                {
                    std::lock_guard<Ps2SpinLock> gifLock(m_gifArbiterMutex);
                    if (m_gifArbiter)
                        m_gifArbiter->drain();
                    if (m_stableImagesEndCallback)
                        m_stableImagesEndCallback();
                    if (m_inBetweenSink.end)
                        m_inBetweenSink.end(item.inBetween, item.inBetweenUsable);
                }
                m_vif1Finished.fetch_add(1u, std::memory_order_release);
                {
                    std::lock_guard<std::mutex> lock(m_vif1QueueMutex);
                    --m_gsPendingBatches;
                    for (Ps2ChainBytes &chain : item.chains)
                        returnVif1ChainBuffer(std::move(chain));
                }
                m_vif1IdleCv.notify_all();
                break;
            }
            }
            if (s_stats)
            {
                const auto now = Clock::now();
                const double seconds = std::chrono::duration<double>(now - itemStart).count();
                if (item.kind == GsWorkItem::Kind::Packet)
                {
                    packetSeconds += seconds;
                    ++packets;
                    packetBytes += item.data.size();
                }
                else
                {
                    otherSeconds += seconds;
                }
                const double window = std::chrono::duration<double>(now - statStart).count();
                if (window >= 5.0)
                {
                    std::fprintf(stderr, "[gsfront] f=%llu window=%.2fs idle=%.2fs packets=%.2fs (%llu, %.1f MB) other=%.2fs\n",
                                 static_cast<unsigned long long>(g_ps2PresentedFrameCounter.load(std::memory_order_relaxed)),
                                 window, idleSeconds, packetSeconds, static_cast<unsigned long long>(packets),
                                 packetBytes / 1048576.0, otherSeconds);
                    idleSeconds = packetSeconds = otherSeconds = 0.0;
                    packets = packetBytes = 0;
                    statStart = now;
                }
            }
            if (item.data.capacity() != 0u)
            {
                item.data.clear();
                spent.push_back(std::move(item.data));
            }
        }
        run.end();
        batch.clear();
    }
}

void PS2Memory::requestPath3Unmask()
{
    if (m_vif1Lane)
    {
        if (!m_vif1LanePackets->inBetween)
        {
            Vif1PacketBundle::Entry &entry = m_vif1LanePackets->entries.emplace_back();
            entry.flushMaskedPath3 = true;
            entry.program = m_vif1LanePackets->program;
        }
        return;
    }
    if (m_vif1Front != nullptr)
        return;
    if (deferGsWork())
    {
        GsWorkItem item;
        item.kind = GsWorkItem::Kind::FlushMaskedPath3;
        enqueueGsWork(std::move(item));
        return;
    }
    flushMaskedPath3Packets();
}

namespace
{
    // PS2X_SYNC_STATS=1: time the EE spends waiting for the VIF1/VU1 worker,
    // per call site, printed every 1200 presented frames.
    struct SyncStats
    {
        std::mutex mutex;
        std::map<std::string, std::pair<uint64_t, double>> sites; // calls, seconds
        uint64_t lastFrame = 0;
    };
    SyncStats &syncStats()
    {
        static SyncStats s_stats;
        return s_stats;
    }
}

namespace
{
    // PS2X_SYNC_STATS: EE waits on the VIF1 / GS pipeline, per site, reported
    // every 1200 presented frames.
    void recordSyncWait(const char *why, double seconds)
    {
        SyncStats &stats = syncStats();
        std::lock_guard<std::mutex> lock(stats.mutex);
        auto &site = stats.sites[why];
        ++site.first;
        site.second += seconds;
        const uint64_t frame = g_ps2PresentedFrameCounter.load(std::memory_order_relaxed);
        if (frame >= stats.lastFrame + 1200u)
        {
            stats.lastFrame = frame;
            std::cerr << "[sync] frame=" << frame;
            for (auto &[name, entry] : stats.sites)
                std::cerr << " " << name << "=" << entry.first << "/" << static_cast<int>(entry.second * 1000.0) << "ms";
            std::cerr << std::endl;
            stats.sites.clear();
        }
    }
}

void PS2Memory::waitForAsyncVif1(const char *why)
{
    if (!m_asyncVif1 || t_onAsyncVif1Worker)
        return;
    static const bool s_stats = std::getenv("PS2X_SYNC_STATS") != nullptr;
    const auto start = s_stats ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    {
        std::unique_lock<std::mutex> lock(m_vif1QueueMutex);
        m_vif1IdleCv.wait(lock, [this]()
                          { return m_vif1Batches.empty() && !m_vif1WorkerActive && m_gsPendingBatches == 0u; });
    }
    pollAsyncVif1();
    if (s_stats)
        recordSyncWait(why, std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
}

// At most one VIF1 batch queued behind the one the worker is on, so the EE
// stays no more than a frame ahead of VU1.
void PS2Memory::waitForVif1KickSlot(const char *why)
{
    if (!m_asyncVif1 || t_onAsyncVif1Worker)
        return;
    static const bool s_stats = std::getenv("PS2X_SYNC_STATS") != nullptr;
    const auto start = s_stats ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    {
        std::unique_lock<std::mutex> lock(m_vif1QueueMutex);
        if (!m_vif1Batches.empty())
            m_vif1IdleCv.wait(lock, [this]() { return m_vif1Batches.empty(); });
    }
    pollAsyncVif1();
    if (s_stats)
        recordSyncWait(why, std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
}

bool PS2Memory::pollAsyncVif1()
{
    if (!m_asyncVif1 || t_onAsyncVif1Worker)
        return false;
    const uint32_t finished = m_vif1Finished.load(std::memory_order_acquire);
    if (finished == m_vif1Applied)
        return false;
    while (m_vif1Applied != finished)
    {
        ++m_vif1Applied;
        completeVif1Dma(m_vif1Applied == m_vif1Kicked);
    }
    if (m_vif1CompletionHook)
        m_vif1CompletionHook();
    return true;
}

void PS2Memory::raiseDStatChannelBit(uint32_t channelBit)
{
    static constexpr uint32_t D_STAT = 0x1000E010u;
    uint32_t dstat = m_ioRegisters.value(D_STAT);
    dstat |= (1u << channelBit);

    const uint32_t status = dstat & 0x3FFu;
    const uint32_t mask = (dstat >> 16) & 0x3FFu;
    if ((status & mask) != 0u)
        dstat |= (1u << 31);
    else
        dstat &= ~(1u << 31);

    m_ioRegisters[D_STAT] = dstat;
}

void PS2Memory::completeVif1Dma(bool latestKick)
{
    static constexpr uint32_t VIF1_CHANNEL = 0x10009000;
    raiseDStatChannelBit(1u);
    queueCompletedDmacCause(1u);
    // An older transfer finishing must not end the one kicked after it.
    if (!latestKick)
        return;
    m_ioRegisters[VIF1_CHANNEL + 0x00] &= ~0x100u;
    m_ioRegisters[VIF1_CHANNEL + 0x20] = 0;
}

void PS2Memory::processPendingTransfers()
{
    struct SeqScope
    {
        bool active;
        double begin;
        uint32_t channels;
        ~SeqScope()
        {
            if (active && channels != 0u)
                std::fprintf(stderr, "[dmaseq] f=%llu t=%.1f kick=%x dur=%.1f\n",
                             static_cast<unsigned long long>(g_ps2PresentedFrameCounter.load()), begin, channels,
                             dmaSeq().now() - begin);
        }
    } seqScope{dmaSeq().active(), dmaSeq().now(),
               (m_pendingGifTransfers.empty() ? 0u : 4u) | (m_pendingVif1Transfers.empty() ? 0u : 2u) |
                   (m_pendingVif0Transfers.empty() ? 0u : 1u)};
    // PATH3 must not overtake PATH1/PATH2 output still being produced.
    if (!m_pendingGifTransfers.empty())
        waitForAsyncVif1("path3");
    const bool hadGif = !m_pendingGifTransfers.empty();
    // A VIF1 kick that only goes to the worker has nothing to do with the
    // arbiter: that is the GS frontend's then, which holds this lock for a
    // packet at a time - and longer when the renderer's queue is full. The EE
    // spun here for ~3% of its time in a heavy LCS scene.
    const bool usesArbiter = hadGif || !m_asyncVif1 || t_onAsyncVif1Worker;
    std::unique_lock<Ps2SpinLock> gifLock(m_gifArbiterMutex, std::defer_lock);
    if (usesArbiter)
        gifLock.lock();
    uint32_t observedGifQwc = 0u;
    for (const auto &transfer : m_pendingGifTransfers)
    {
        const uint64_t transferQwc = !transfer.chainData.empty()
                                         ? (transfer.chainData.size() / 16u)
                                         : transfer.qwc;
        observedGifQwc = static_cast<uint32_t>(std::min<uint64_t>(16u, static_cast<uint64_t>(observedGifQwc) + transferQwc));
    }
    if (observedGifQwc != 0u)
    {
        constexpr uint32_t kGifStat = 0x10003020u;
        constexpr uint32_t kGifFqcMask = 0x1F000000u;
        uint32_t &gifStat = m_ioRegisters[kGifStat];
        gifStat = (gifStat & ~kGifFqcMask) | (observedGifQwc << 24u);
    }

    for (size_t idx = 0; idx < m_pendingGifTransfers.size(); ++idx)
    {
        auto &p = m_pendingGifTransfers[idx];
        if (!p.chainData.empty())
        {
            m_seenGifCopy = true;
            m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
            submitGifPacket(GifPathId::Path3, p.chainData.data(), static_cast<uint32_t>(p.chainData.size()), false);
        }
        else if (p.qwc > 0)
        {
            const uint64_t bytes64 = static_cast<uint64_t>(p.qwc) * 16ull;
            uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
            uint32_t srcPhys = 0;
            try
            {
                srcPhys = translateAddress(p.srcAddr);
            }
            catch (const std::exception &)
            {
                continue;
            }
            if (p.fromScratchpad)
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft >= 16)
                {
                    if (srcPhys >= PS2_SCRATCHPAD_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_SCRATCHPAD_SIZE)
                        chunk = PS2_SCRATCHPAD_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    m_seenGifCopy = true;
                    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
                    submitGifPacket(GifPathId::Path3, m_scratchpad + srcPhys, chunk, false);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
            else
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft >= 16)
                {
                    if (srcPhys >= PS2_RAM_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_RAM_SIZE)
                        chunk = PS2_RAM_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    m_seenGifCopy = true;
                    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
                    submitGifPacket(GifPathId::Path3, m_rdram + srcPhys, chunk, false);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
        }
    }
    m_pendingGifTransfers.clear();

    const bool hadVif0 = !m_pendingVif0Transfers.empty();
    for (auto &p : m_pendingVif0Transfers)
    {
        if (!p.chainData.empty())
        {
            processVIF0Data(p.chainData.data(), static_cast<uint32_t>(p.chainData.size()));
        }
        else if (p.qwc > 0)
        {
            uint32_t srcPhys = 0;
            const uint64_t bytes64 = static_cast<uint64_t>(p.qwc) * 16ull;
            uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
            try
            {
                srcPhys = translateAddress(p.srcAddr);
            }
            catch (const std::exception &)
            {
                continue;
            }
            if (p.fromScratchpad)
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_SCRATCHPAD_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_SCRATCHPAD_SIZE)
                        chunk = PS2_SCRATCHPAD_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF0Data(m_scratchpad + srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
            else
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_RAM_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_RAM_SIZE)
                        chunk = PS2_RAM_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF0Data(srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
        }
    }
    m_pendingVif0Transfers.clear();

    const bool hadVif1 = !m_pendingVif1Transfers.empty();
    bool vif1Deferred = false;
    if (hadVif1 && m_asyncVif1 && !t_onAsyncVif1Worker)
    {
        // Normal-mode transfers reference EE memory: copy now, so the worker
        // never reads memory the EE may reuse once the DMA is complete.
        std::vector<PendingTransfer> batch;
        batch.reserve(m_pendingVif1Transfers.size());
        for (auto &p : m_pendingVif1Transfers)
        {
            if (p.chainData.empty() && p.qwc > 0)
            {
                if (p.chainData.capacity() == 0u)
                    p.chainData = takeVif1ChainBuffer();
                uint32_t srcPhys = 0;
                try
                {
                    srcPhys = translateAddress(p.srcAddr);
                }
                catch (const std::exception &)
                {
                    continue;
                }
                const uint8_t *base = p.fromScratchpad ? m_scratchpad : m_rdram;
                const uint32_t limit = p.fromScratchpad ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
                uint64_t bytesLeft = static_cast<uint64_t>(p.qwc) * 16ull;
                p.chainData.reserve(static_cast<size_t>(bytesLeft));
                while (bytesLeft > 0)
                {
                    if (srcPhys >= limit)
                        srcPhys = 0;
                    const uint32_t chunk = static_cast<uint32_t>(std::min<uint64_t>(bytesLeft, limit - srcPhys));
                    if (chunk == 0)
                        break;
                    p.chainData.append(base + srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
                p.qwc = 0;
            }
            p.vsyncTick = gs_regs.vsyncTick.load(std::memory_order_relaxed);
            if (!p.chainData.empty())
                batch.push_back(std::move(p));
        }
        {
            std::lock_guard<std::mutex> lock(m_vif1QueueMutex);
            m_vif1Batches.push_back(std::move(batch));
            ++m_vif1Kicked;
            g_vif1BatchesCommitted.fetch_add(1u, std::memory_order_release);
            if (!m_vif1Worker.joinable())
                m_vif1Worker = std::thread([this]()
                                           {
                                               ThreadNaming::SetCurrentThreadName("Vif1Worker");
                                               asyncVif1WorkerLoop();
                                           });
        }
        m_vif1QueueCv.notify_one();
        vif1Deferred = true;
    }
    else
    {
        for (auto &p : m_pendingVif1Transfers)
        {
            if (!p.chainData.empty())
            {
                p.forEachPiece([&](const uint8_t *data, uint32_t size) { processVIF1Data(data, size); });
            }
            else if (p.qwc > 0)
            {
                uint32_t srcPhys = 0;
                const uint64_t bytes64 = static_cast<uint64_t>(p.qwc) * 16ull;
                uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
                try
                {
                    srcPhys = translateAddress(p.srcAddr);
                }
                catch (const std::exception &)
                {
                    continue;
                }
                if (p.fromScratchpad)
                {
                    uint32_t bytesLeft = sizeBytes;
                    while (bytesLeft > 0)
                    {
                        if (srcPhys >= PS2_SCRATCHPAD_SIZE)
                            srcPhys = 0;
                        uint32_t chunk = bytesLeft;
                        if (srcPhys + chunk > PS2_SCRATCHPAD_SIZE)
                            chunk = PS2_SCRATCHPAD_SIZE - srcPhys;
                        if (chunk == 0)
                            break;
                        processVIF1Data(m_scratchpad + srcPhys, chunk);
                        bytesLeft -= chunk;
                        srcPhys += chunk;
                    }
                }
                else
                {
                    uint32_t bytesLeft = sizeBytes;
                    while (bytesLeft > 0)
                    {
                        if (srcPhys >= PS2_RAM_SIZE)
                            srcPhys = 0;
                        uint32_t chunk = bytesLeft;
                        if (srcPhys + chunk > PS2_RAM_SIZE)
                            chunk = PS2_RAM_SIZE - srcPhys;
                        if (chunk == 0)
                            break;
                        processVIF1Data(srcPhys, chunk);
                        bytesLeft -= chunk;
                        srcPhys += chunk;
                    }
                }
            }
        }
    }
    m_pendingVif1Transfers.clear();

    if (usesArbiter && m_gifArbiter)
        m_gifArbiter->drain();

    static constexpr uint32_t GIF_CHANNEL = 0x1000A000;
    static constexpr uint32_t VIF0_CHANNEL = 0x10008000;
    static constexpr uint32_t VIF1_CHANNEL = 0x10009000;
    static constexpr uint32_t D_STAT = 0x1000E010u;

    auto raiseDStatChannel = [&](uint32_t channelBit)
    {
        uint32_t dstat = m_ioRegisters.value(D_STAT);
        dstat |= (1u << channelBit);

        const uint32_t status = dstat & 0x3FFu;
        const uint32_t mask = (dstat >> 16) & 0x3FFu;
        if ((status & mask) != 0u)
            dstat |= (1u << 31);
        else
            dstat &= ~(1u << 31);

        m_ioRegisters[D_STAT] = dstat;
    };

    if (hadGif)
    {
        raiseDStatChannel(2u); // GIF channel
        queueCompletedDmacCause(2u);
        m_ioRegisters[GIF_CHANNEL + 0x00] &= ~0x100u;
        m_ioRegisters[GIF_CHANNEL + 0x20] = 0;
    }
    if (hadVif0)
    {
        raiseDStatChannel(0u); // VIF0 channel
        queueCompletedDmacCause(0u);
        m_ioRegisters[VIF0_CHANNEL + 0x00] &= ~0x100u;
        m_ioRegisters[VIF0_CHANNEL + 0x20] = 0;
    }
    if (hadVif1 && !vif1Deferred)
    {
        raiseDStatChannel(1u); // VIF1 channel
        queueCompletedDmacCause(1u);
        m_ioRegisters[VIF1_CHANNEL + 0x00] &= ~0x100u;
        m_ioRegisters[VIF1_CHANNEL + 0x20] = 0;
    }
}

void PS2Memory::queueCompletedDmacCause(uint32_t cause)
{
    std::lock_guard<std::mutex> lock(m_completedDmacMutex);
    m_completedDmacCauses.push_back(cause);
    m_hasCompletedDmacCauses.store(true, std::memory_order_release);
}

std::vector<uint32_t> PS2Memory::consumeCompletedDmacCauses()
{
    std::vector<uint32_t> causes;
    if (!hasCompletedDmacCauses())
        return causes;
    std::lock_guard<std::mutex> lock(m_completedDmacMutex);
    causes.swap(m_completedDmacCauses);
    m_hasCompletedDmacCauses.store(false, std::memory_order_release);
    return causes;
}

void PS2Memory::flushMaskedPath3Packets(bool drainImmediately)
{
    if (m_path3Masked || m_path3MaskedFifo.empty())
        return;

    auto emit = [&](const uint8_t *packetData, uint32_t packetSize)
    {
        if (m_gifArbiter)
            m_gifArbiter->submit(GifPathId::Path3, packetData, packetSize, false);
        else if (m_gifPacketCallback)
            m_gifPacketCallback(packetData, packetSize);
    };

    for (const auto &packet : m_path3MaskedFifo)
    {
        if (packet.size() >= 16u)
            emit(packet.data(), static_cast<uint32_t>(packet.size()));
    }
    m_path3MaskedFifo.clear();

    if (m_gifArbiter && drainImmediately)
        m_gifArbiter->drain();
}

void PS2Memory::setVif1ParallelFactory(std::function<std::unique_ptr<Vif1Parallel>()> factory)
{
    m_vif1ParallelFactory = std::move(factory);
}

void PS2Memory::saveVif1LaneState(VIFRegisters &vif, uint32_t &pendingImage, bool &pendingHl, bool &path3Masked) const
{
    vif = vif1_regs;
    pendingImage = m_vif1PendingPath2ImageQwc;
    pendingHl = m_vif1PendingPath2DirectHl;
    path3Masked = m_path3Masked;
}

void PS2Memory::loadVif1LaneState(const VIFRegisters &vif, uint32_t pendingImage, bool pendingHl, bool path3Masked,
                                  const uint8_t *code, const uint8_t *data, Vif1PacketBundle *packets)
{
    vif1_regs = vif;
    m_vif1PendingPath2ImageQwc = pendingImage;
    m_vif1PendingPath2DirectHl = pendingHl;
    m_path3Masked = path3Masked;
    if (std::memcmp(m_vu1Code, code, PS2_VU1_CODE_SIZE) != 0)
    {
        std::memcpy(m_vu1Code, code, PS2_VU1_CODE_SIZE);
        markVU1CodeModified();
    }
    std::memcpy(m_vu1Data, data, PS2_VU1_DATA_SIZE);
    m_vif1LanePackets = packets;
}

void PS2Memory::endVif1LaneTask()
{
    m_vif1Carry.clear(); // the stream's own incomplete end is kept by the front
    m_vif1LanePackets = nullptr;
}

std::unique_ptr<Vif1PacketBundle> PS2Memory::takeVif1Bundle()
{
    {
        std::lock_guard<std::mutex> lock(m_gsQueueMutex);
        if (!m_gsFreeBundles.empty())
        {
            std::unique_ptr<Vif1PacketBundle> bundle = std::move(m_gsFreeBundles.back());
            m_gsFreeBundles.pop_back();
            return bundle;
        }
    }
    return std::make_unique<Vif1PacketBundle>();
}

// Without a limit the worker ran on while the GPU could not keep up, and the
// packets of seconds of frames, gigabytes, waited in the queue.
void PS2Memory::waitForVif1BundleSpace()
{
    // Few: work waiting here has left the CPU caches when its turn comes, and
    // a frame that is late already then makes all the threads slower. Measured
    // (LCS, 7800X3D + 2070 Super): 256 -> 24, with the shorter GSGpuBackend
    // queue, took a heavy downtown route from 54.5 to 59 fps; 8 was no better.
    constexpr size_t kMaxBundles = 24u;
    std::unique_lock<std::mutex> lock(m_gsQueueMutex);
    if (m_gsBundlesOut < kMaxBundles)
        return;
    ++m_gsProducersWaiting;
    m_gsSpaceCv.wait(lock, [this]() { return m_gsBundlesOut < kMaxBundles || m_gsStop; });
    --m_gsProducersWaiting;
}

void PS2Memory::publishVif1Bundle(std::unique_ptr<Vif1PacketBundle> bundle)
{
    GsWorkItem item;
    item.kind = GsWorkItem::Kind::Bundle;
    item.bundle = std::move(bundle);
    item.streamPos = m_vif1BatchPos;
    bool wake = false;
    {
        std::lock_guard<std::mutex> lock(m_gsQueueMutex);
        ++m_gsBundlesOut;
        m_gsQueue.push_back(std::move(item));
        if (!m_gsThread.joinable())
            m_gsThread = std::thread([this]() { gsFrontendLoop(); });
        wake = m_gsConsumerWaiting;
    }
    if (wake)
        m_gsQueueCv.notify_one();
}

namespace
{
    std::vector<uint8_t> gifImagePacket(const uint8_t *data, uint32_t sizeBytes, bool last)
    {
        std::vector<uint8_t> packet(16u + static_cast<size_t>(sizeBytes), 0u);
        const uint64_t tag = static_cast<uint64_t>((sizeBytes / 16u) & 0x7FFFu) | (last ? 1ull << 15 : 0ull) | (2ull << 58); // IMAGE
        std::memcpy(packet.data(), &tag, sizeof(tag));
        std::memcpy(packet.data() + 16u, data, sizeBytes);
        return packet;
    }
}

void PS2Memory::submitGifPacket(GifPathId pathId, const uint8_t *data, uint32_t sizeBytes, bool drainImmediately, bool path2DirectHl)
{
    if (!data || sizeBytes < 16)
        return;
    if (m_vif1Lane)
    {
        Vif1PacketBundle &bundle = *m_vif1LanePackets;
        if (bundle.inBetween && pathId != GifPathId::Path1)
            return; // sent once, by the real picture's task
        Vif1PacketBundle::Entry &entry = bundle.entries.emplace_back();
        entry.program = bundle.program;
        entry.offset = static_cast<uint32_t>(bundle.data.size());
        entry.size = sizeBytes;
        entry.path = pathId;
        entry.drain = drainImmediately;
        entry.path2DirectHl = path2DirectHl;
        bundle.data.insert(bundle.data.end(), data, data + sizeBytes);
        return;
    }
    if (m_vif1Front != nullptr)
        return; // the lanes send it
    if (deferGsWork())
    {
        // Built in place in the producer's list: moving a just-filled item there
        // reloaded its buffer pointers straight after they were stored, a load
        // that has to wait for the packet copy's stores to drain (~3% of the
        // VU1 worker).
        GsWorkItem &item = m_gsLocal.emplace_back();
        item.path = pathId;
        item.drain = drainImmediately;
        item.path2DirectHl = path2DirectHl;
        if (!m_gsProducerBuffers.empty())
        {
            item.data = std::move(m_gsProducerBuffers.back());
            m_gsProducerBuffers.pop_back();
        }
        item.data.assign(data, data + sizeBytes);
        item.streamPos = t_streamPos;
        if (m_gsLocal.size() >= kGsPublishBatch)
            publishGsWork(false);
        return;
    }
    submitGifPacketNow(pathId, data, sizeBytes, drainImmediately, path2DirectHl);
}

void PS2Memory::submitGifImage(const uint8_t *data, uint32_t sizeBytes, bool last, bool path2DirectHl)
{
    if (m_vif1Front != nullptr)
        return; // the lanes send it
    // The bytes of a command that was split across transfers are in a buffer of
    // processVIF1Data's own.
    const bool stable = data >= m_vif1StableBegin && data < m_vif1StableEnd;
    if (m_vif1Lane && m_vif1LanePackets->inBetween)
        return;
    if (stable && m_vif1Lane)
    {
        Vif1PacketBundle::Entry &entry = m_vif1LanePackets->entries.emplace_back();
        entry.size = sizeBytes;
        entry.path = GifPathId::Path2;
        entry.path2DirectHl = path2DirectHl;
        entry.last = last;
        entry.image = data;
        entry.program = m_vif1LanePackets->program;
        return;
    }
    if (stable && deferGsWork())
    {
        GsWorkItem item;
        item.kind = GsWorkItem::Kind::Image;
        item.path = GifPathId::Path2;
        item.path2DirectHl = path2DirectHl;
        item.last = last;
        item.image = data;
        item.imageBytes = sizeBytes;
        enqueueGsWork(std::move(item));
        return;
    }
    const std::vector<uint8_t> packet = gifImagePacket(data, sizeBytes, last);
    submitGifPacket(GifPathId::Path2, packet.data(), static_cast<uint32_t>(packet.size()), true, path2DirectHl);
}

void PS2Memory::submitGifImageNow(const uint8_t *data, uint32_t sizeBytes, bool last, bool path2DirectHl)
{
    if (m_stableImageCallback)
    {
        std::lock_guard<Ps2SpinLock> gifLock(m_gifArbiterMutex);
        if (m_gifArbiter && m_gifArbiter->empty())
        {
            m_stableImageCallback(data, sizeBytes);
            return;
        }
    }
    const std::vector<uint8_t> packet = gifImagePacket(data, sizeBytes, last);
    submitGifPacketNow(GifPathId::Path2, packet.data(), static_cast<uint32_t>(packet.size()), true, path2DirectHl);
}

void PS2Memory::submitGifPacketNow(GifPathId pathId, const uint8_t *data, uint32_t sizeBytes, bool drainImmediately, bool path2DirectHl)
{
    std::lock_guard<Ps2SpinLock> gifLock(m_gifArbiterMutex);

    if (pathId == GifPathId::Path3)
    {
        if (m_path3Masked)
        {
            m_path3MaskedFifo.emplace_back(data, data + sizeBytes);
            return;
        }
        flushMaskedPath3Packets(false);
    }

    // Nearly every packet (each XGKICK) drains at once into an empty queue: no
    // copy then. Queued packets (PATH3 chains that wait) keep the arbiter's order.
    if (m_gifArbiter && drainImmediately && m_gifArbiter->empty())
    {
        m_gifArbiter->submitAndDrainEmpty(pathId, data, sizeBytes);
        return;
    }
    if (m_gifArbiter)
        m_gifArbiter->submit(pathId, data, sizeBytes, path2DirectHl);
    else if (m_gifPacketCallback)
        m_gifPacketCallback(data, sizeBytes);

    if (m_gifArbiter && drainImmediately)
        m_gifArbiter->drain();
}

void PS2Memory::processGIFPacket(uint32_t srcPhysAddr, uint32_t qwCount)
{
    if (!m_rdram || qwCount == 0)
        return;
    const uint64_t bytes64 = static_cast<uint64_t>(qwCount) * 16ull;
    uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
    uint32_t bytesLeft = sizeBytes;
    while (bytesLeft >= 16)
    {
        if (srcPhysAddr >= PS2_RAM_SIZE)
            srcPhysAddr = 0;
        uint32_t chunk = bytesLeft;
        if (srcPhysAddr + chunk > PS2_RAM_SIZE)
            chunk = PS2_RAM_SIZE - srcPhysAddr;
        if (chunk == 0)
            break;

        m_seenGifCopy = true;
        m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
        submitGifPacket(GifPathId::Path3, m_rdram + srcPhysAddr, chunk);

        bytesLeft -= chunk;
        srcPhysAddr += chunk;
    }
}

void PS2Memory::processGIFPacket(const uint8_t *data, uint32_t sizeBytes)
{
    if (m_gifArbiter)
        submitGifPacket(GifPathId::Path3, data, sizeBytes);
    else if (m_gifPacketCallback && data && sizeBytes >= 16)
        m_gifPacketCallback(data, sizeBytes);
}

bool PS2Memory::tryProcessNativeGifImageUploadChain(GS &gs, uint32_t tadr, uint32_t chcr)
{
    static constexpr uint32_t GIF_CHANNEL = 0x1000A000u;
    static constexpr uint32_t D_STAT = 0x1000E010u;

    if (!m_rdram || !m_gsVRAM || m_path3Masked)
        return false;
    if (m_gifArbiter && !m_gifArbiter->empty())
        return false;
    if ((chcr & 0x100u) == 0u || ((chcr >> 2u) & 0x3u) != 1u)
        return false;
    if ((chcr & (1u << 7u)) != 0u || ((chcr >> 4u) & 0x3u) != 0u)
        return false;

    if (!dmacEnabled())
        return false;

    auto resolveContiguous = [&](uint32_t guestAddr, uint32_t bytes, const uint8_t *&out) -> bool
    {
        try
        {
            const bool scratch = isScratchpad(guestAddr);
            const uint32_t phys = translateAddress(guestAddr);
            const uint8_t *base = scratch ? m_scratchpad : m_rdram;
            const uint32_t limit = scratch ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
            if (!base || phys > limit || bytes > limit - phys)
                return false;
            out = base + phys;
            return true;
        }
        catch (const std::exception &)
        {
            return false;
        }
    };

    auto loadDmaTagAt = [&](uint32_t guestAddr, DmaTagView &out) -> bool
    {
        const uint8_t *ptr = nullptr;
        if (!resolveContiguous(guestAddr, 16u, ptr))
            return false;
        out = decodeDmaTag(loadScalar<uint64_t>(ptr, 0u, 16u, "native gif dma tag", guestAddr));
        return true;
    };

    auto decodeSetupPayload = [&](const uint8_t *payload, uint64_t (&regs)[4]) -> bool
    {
        const uint64_t tagLo = loadScalar<uint64_t>(payload, 0u, 80u, "native gif setup tag", 0u);
        const uint64_t tagHi = loadScalar<uint64_t>(payload, 8u, 80u, "native gif setup regs", 0u);
        if (gifTagNloop(tagLo) != 4u ||
            gifTagFlg(tagLo) != GIF_FMT_PACKED ||
            gifTagNreg(tagLo) != 1u ||
            (tagHi & 0xFull) != 0x0Eull)
        {
            return false;
        }

        static constexpr uint8_t kExpectedRegs[4] = {
            GS_REG_BITBLTBUF,
            GS_REG_TRXPOS,
            GS_REG_TRXREG,
            GS_REG_TRXDIR,
        };

        uint32_t offset = 16u;
        for (uint32_t i = 0; i < 4u; ++i)
        {
            regs[i] = loadScalar<uint64_t>(payload, offset, 80u, "native gif setup value", 0u);
            const uint64_t reg = loadScalar<uint64_t>(payload, offset + 8u, 80u, "native gif setup register", 0u);
            if ((reg & 0xFFu) != kExpectedRegs[i])
                return false;
            offset += 16u;
        }

        const uint32_t trxdirMode = static_cast<uint32_t>(regs[3] & 0x3ull);
        const uint32_t rrw = static_cast<uint32_t>(regs[2] & 0xFFFull);
        const uint32_t rrh = static_cast<uint32_t>((regs[2] >> 32u) & 0xFFFull);
        return trxdirMode == 0u && rrw != 0u && rrh != 0u;
    };

    DmaTagView setupTag{};
    if (!loadDmaTagAt(tadr, setupTag) ||
        setupTag.id != 1u ||
        setupTag.qwc != 5u ||
        setupTag.irq)
    {
        return false;
    }

    const uint8_t *setupPayload = nullptr;
    const uint32_t setupPayloadAddr = tadr + 16u;
    if (!resolveContiguous(setupPayloadAddr, 5u * 16u, setupPayload))
        return false;

    uint64_t setupRegs[4] = {};
    if (!decodeSetupPayload(setupPayload, setupRegs))
        return false;

    uint32_t imageTagDmaAddr = setupPayloadAddr + 5u * 16u;
    DmaTagView imageTagDma{};
    if (!loadDmaTagAt(imageTagDmaAddr, imageTagDma) ||
        imageTagDma.id != 1u ||
        imageTagDma.qwc != 1u ||
        imageTagDma.irq)
    {
        return false;
    }

    const uint8_t *imageGifTag = nullptr;
    if (!resolveContiguous(imageTagDmaAddr + 16u, 16u, imageGifTag))
        return false;

    const uint64_t imageTagLo = loadScalar<uint64_t>(imageGifTag, 0u, 16u, "native gif image tag", imageTagDmaAddr + 16u);
    if (gifTagFlg(imageTagLo) != GIF_FMT_IMAGE)
        return false;

    const uint32_t imageQwc = gifTagNloop(imageTagLo);
    if (imageQwc == 0u)
        return false;

    const uint64_t imageBytes64 = static_cast<uint64_t>(imageQwc) * 16ull;
    if (imageBytes64 > 0xFFFFFFFFull)
        return false;
    const uint32_t imageBytes = static_cast<uint32_t>(imageBytes64);

    const uint32_t payloadTagAddr = imageTagDmaAddr + 32u;
    DmaTagView payloadTag{};
    if (!loadDmaTagAt(payloadTagAddr, payloadTag) ||
        payloadTag.qwc != imageQwc ||
        payloadTag.irq)
    {
        return false;
    }

    uint32_t imageDataAddr = 0u;
    uint32_t finalTadr = payloadTagAddr;
    uint32_t lastTagUpper = payloadTag.upper;
    if (payloadTag.id == 3u || payloadTag.id == 4u)
    {
        imageDataAddr = payloadTag.addr;
        const uint32_t terminalTagAddr = payloadTagAddr + 16u;
        DmaTagView terminalTag{};
        if (!loadDmaTagAt(terminalTagAddr, terminalTag) ||
            terminalTag.qwc != 0u ||
            terminalTag.irq ||
            (terminalTag.id != 0u && terminalTag.id != 7u))
        {
            return false;
        }
        finalTadr = (terminalTag.id == 0u) ? (terminalTagAddr + 16u) : terminalTagAddr;
        lastTagUpper = terminalTag.upper;
    }
    else if (payloadTag.id == 7u)
    {
        imageDataAddr = payloadTagAddr + 16u;
        finalTadr = payloadTagAddr;
    }
    else
    {
        return false;
    }

    const uint8_t *imageData = nullptr;
    if (!resolveContiguous(imageDataAddr, imageBytes, imageData))
        return false;

    m_dmaStartCount.fetch_add(1, std::memory_order_relaxed);
    m_seenGifCopy = true;
    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
    gs.uploadImageNative(setupRegs[0], setupRegs[1], setupRegs[2], setupRegs[3], imageData, imageBytes);

    m_ioRegisters[GIF_CHANNEL + 0x30u] = finalTadr;
    m_ioRegisters[GIF_CHANNEL + 0x40u] = 0u;
    m_ioRegisters[GIF_CHANNEL + 0x50u] = 0u;
    m_ioRegisters[GIF_CHANNEL + 0x00u] = ((chcr & 0x0000FFFFu) | (lastTagUpper << 16u)) & ~0x100u;
    m_ioRegisters[GIF_CHANNEL + 0x20u] = 0u;

    uint32_t dstat = m_ioRegisters.value(D_STAT);
    dstat |= (1u << 2u);
    const uint32_t status = dstat & 0x3FFu;
    const uint32_t mask = (dstat >> 16u) & 0x3FFu;
    if ((status & mask) != 0u)
        dstat |= (1u << 31u);
    else
        dstat &= ~(1u << 31u);
    m_ioRegisters[D_STAT] = dstat;
    queueCompletedDmacCause(2u);
    return true;
}

bool PS2Memory::tryProcessNativeGifPackedChain(GS &gs, uint32_t tadr, uint32_t chcr)
{
    static constexpr uint32_t GIF_CHANNEL = 0x1000A000u;
    static constexpr uint32_t D_STAT = 0x1000E010u;

    if (!m_rdram || !m_gsVRAM || m_path3Masked)
        return false;
    if (m_gifArbiter && !m_gifArbiter->empty())
        return false;
    if ((chcr & 0x100u) == 0u || ((chcr >> 2u) & 0x3u) != 1u)
        return false;
    if ((chcr & (1u << 7u)) != 0u || ((chcr >> 4u) & 0x3u) != 0u)
        return false;

    if (!dmacEnabled())
        return false;

    auto resolveContiguous = [&](uint32_t guestAddr, uint32_t bytes, const uint8_t *&out) -> bool
    {
        try
        {
            const bool scratch = isScratchpad(guestAddr);
            const uint32_t phys = translateAddress(guestAddr);
            const uint8_t *base = scratch ? m_scratchpad : m_rdram;
            const uint32_t limit = scratch ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
            if (!base || phys > limit || bytes > limit - phys)
                return false;
            out = base + phys;
            return true;
        }
        catch (const std::exception &)
        {
            return false;
        }
    };

    const uint8_t *tagPtr = nullptr;
    if (!resolveContiguous(tadr, 16u, tagPtr))
        return false;

    const DmaTagView tag = decodeDmaTag(loadScalar<uint64_t>(tagPtr, 0u, 16u, "native packed gif dma tag", tadr));
    if (tag.id != 7u || tag.qwc == 0u || tag.irq)
        return false;

    const uint64_t payloadBytes64 = static_cast<uint64_t>(tag.qwc) * 16ull;
    if (payloadBytes64 > 0xFFFFFFFFull)
        return false;
    const uint32_t payloadBytes = static_cast<uint32_t>(payloadBytes64);

    const uint8_t *payload = nullptr;
    if (!resolveContiguous(tadr + 16u, payloadBytes, payload))
        return false;
    if (!gs.processNativePackedGIFPacket(payload, payloadBytes))
        return false;

    m_dmaStartCount.fetch_add(1, std::memory_order_relaxed);
    m_seenGifCopy = true;
    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);

    m_ioRegisters[GIF_CHANNEL + 0x30u] = tadr;
    m_ioRegisters[GIF_CHANNEL + 0x40u] = 0u;
    m_ioRegisters[GIF_CHANNEL + 0x50u] = 0u;
    m_ioRegisters[GIF_CHANNEL + 0x00u] = ((chcr & 0x0000FFFFu) | (tag.upper << 16u)) & ~0x100u;
    m_ioRegisters[GIF_CHANNEL + 0x20u] = 0u;

    uint32_t dstat = m_ioRegisters.value(D_STAT);
    dstat |= (1u << 2u);
    const uint32_t status = dstat & 0x3FFu;
    const uint32_t mask = (dstat >> 16u) & 0x3FFu;
    if ((status & mask) != 0u)
        dstat |= (1u << 31u);
    else
        dstat &= ~(1u << 31u);
    m_ioRegisters[D_STAT] = dstat;
    queueCompletedDmacCause(2u);
    return true;
}

int PS2Memory::pollDmaRegisters()
{
    return 0;
}

uint32_t PS2Memory::readIORegister(uint32_t address)
{
    if (m_asyncVif1 && !t_onAsyncVif1Worker)
    {
        if ((address >= 0x10003C00u && address < 0x10004000u) || (address >= 0x10005000u && address < 0x10006000u))
            waitForAsyncVif1("vifRead"); // VIF1 registers / FIFO reflect the stream state
        else if (address >= 0x10008000u && address < 0x1000F000u)
            pollAsyncVif1(); // DMAC: let CHCR.STR / D_STAT observe completion
    }
    if ((address == 0x10009000u || address == 0x1000A000u || address == 0x1000E010u || address == 0x10003C00u) &&
        dmaSeq().active())
        std::fprintf(stderr, "[dmaseq] f=%llu t=%.1f read=%x\n",
                     static_cast<unsigned long long>(g_ps2PresentedFrameCounter.load()), dmaSeq().now(), address);
    size_t timerIndex = 0u;
    uint32_t timerOffset = 0u;
    if (decodeEeTimerRegister(address, timerIndex, timerOffset))
    {
        const EeTimer &timer = m_eeTimers[timerIndex];
        switch (timerOffset)
        {
        case kEeTimerCountOffset:
            g_eeTimerCountReads[timerIndex].fetch_add(1u, std::memory_order_relaxed);
            return timer.count & 0xFFFFu;
        case kEeTimerModeOffset:
            return timer.mode & (kEeTimerModeConfigMask | kEeTimerModeStatusMask);
        case kEeTimerCompareOffset:
            return timer.compare & 0xFFFFu;
        case kEeTimerHoldOffset:
            return timer.hold & 0xFFFFu;
        default:
            return 0u;
        }
    }

    if (isGsPrivReg(address))
    {
        // NB: unreachable from read8/16/32/64 today, same reasoning as the write
        // path above; kept correct for direct callers.
        const uint32_t off = address & 7u;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            return static_cast<uint32_t>((gs_regs.csr.load() >> (off * 8u)) & 0xFFFFFFFFull);
        }
        if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            return static_cast<uint32_t>((*reg >> (off * 8u)) & 0xFFFFFFFFull);
        }
        return 0u;
    }

    if (address >= 0x10002000 && address <= 0x10002030)
    {
        uint32_t val = 0;
        switch (address)
        {
        case 0x10002000:
            val = m_ioRegisters[address];
            break;
        case 0x10002010:
            val = m_ioRegisters[address] & ~(1u << 31);
            break;
        case 0x10002020:
        case 0x10002030:
            val = m_ioRegisters[address];
            break;
        default:
            val = 0;
            break;
        }
        return val;
    }

    if (address == 0x10003020u) // GIF_STAT
    {
        uint32_t stat = m_ioRegisters.value(address);
        const uint32_t mode = m_ioRegisters.value(0x10003010u);
        const uint32_t ctrl = m_ioRegisters.value(0x10003000u);

        // M3R and IMT mirror GIF_MODE, PSE mirrors GIF_CTRL, and M3P is the
        // effective PATH3 mask controlled by the VIF1 MSKPATH3 command.
        stat = (stat & ~0xFu) |
               (mode & 0x1u) |
               (m_path3Masked ? 0x2u : 0u) |
               (mode & 0x4u) |
               (ctrl & 0x8u);
        return stat;
    }

    if (address >= 0x10000000 && address < 0x10010000)
    {
        if (address >= 0x10008000 && address < 0x1000F000)
        {
            if ((address & 0xFF) == 0x00)
            {
                uint32_t channelStatus = m_ioRegisters[address] & ~0x100u;
                m_ioRegisters[address] = channelStatus;
                return channelStatus;
            }
        }

        if (address >= 0x10000200 && address < 0x10000300)
        {
            return 0;
        }

        if (address >= 0x1000F200 && address <= 0x1000F260)
        {
            if (address == 0x1000F230)
            {
                return 0x60000;
            }
            if (address == 0x1000F240)
            {
                return 0xF0000002;
            }
            return 0;
        }
    }

    return m_ioRegisters.value(address);
}

void PS2Memory::registerCodeRegion(uint32_t start, uint32_t end)
{
    if (end <= start)
    {
        std::cerr << "Ignoring invalid code region: start=0x" << std::hex << start
                  << " end=0x" << end << std::dec << std::endl;
        return;
    }

    if ((end - start) > PS2_RAM_SIZE)
    {
        std::cerr << "Ignoring oversized code region: start=0x" << std::hex << start
                  << " end=0x" << end << std::dec << std::endl;
        return;
    }

    for (const auto &existing : m_codeRegions)
    {
        if (existing.start == start && existing.end == end)
        {
            return;
        }
    }

    CodeRegion region;
    region.start = start;
    region.end = end;

    size_t sizeInWords = (end - start + 3u) / 4u;
    region.modified.resize(sizeInWords, false);

    m_codeRegions.push_back(region);
    RUNTIME_LOG("Registered code region: " << std::hex << start << " - " << end << std::dec);
}

bool PS2Memory::isAddressInRegion(uint32_t address, const CodeRegion &region)
{
    return (address >= region.start && address < region.end);
}

bool PS2Memory::isCodeAddress(uint32_t address) const
{
    for (const auto &region : m_codeRegions)
    {
        if (address >= region.start && address < region.end)
        {
            return true;
        }
    }
    return false;
}

void PS2Memory::markModified(uint32_t address, uint32_t size)
{
    if (size == 0)
    {
        return;
    }

    const uint64_t writeEnd = static_cast<uint64_t>(address) + static_cast<uint64_t>(size);
    for (auto &region : m_codeRegions)
    {
        const uint64_t regionStart = region.start;
        const uint64_t regionEnd = region.end;
        if (writeEnd <= regionStart || static_cast<uint64_t>(address) >= regionEnd)
        {
            continue;
        }

        uint32_t overlapStart = static_cast<uint32_t>(std::max<uint64_t>(address, regionStart));
        uint32_t overlapEnd = static_cast<uint32_t>(std::min<uint64_t>(writeEnd, regionEnd));

        for (uint32_t addr = overlapStart; addr < overlapEnd; addr += 4)
        {
            size_t bitIndex = (addr - region.start) / 4;
            if (bitIndex < region.modified.size())
            {
                region.modified[bitIndex] = true;
                RUNTIME_LOG("Marked code at " << std::hex << addr << std::dec << " as modified");
            }
        }
    }
}

bool PS2Memory::isCodeModified(uint32_t address, uint32_t size)
{
    if (size == 0)
    {
        return false;
    }

    const uint64_t writeEnd = static_cast<uint64_t>(address) + static_cast<uint64_t>(size);
    for (const auto &region : m_codeRegions)
    {
        const uint64_t regionStart = region.start;
        const uint64_t regionEnd = region.end;
        if (writeEnd <= regionStart || static_cast<uint64_t>(address) >= regionEnd)
        {
            continue;
        }

        uint32_t overlapStart = static_cast<uint32_t>(std::max<uint64_t>(address, regionStart));
        uint32_t overlapEnd = static_cast<uint32_t>(std::min<uint64_t>(writeEnd, regionEnd));

        for (uint32_t addr = overlapStart; addr < overlapEnd; addr += 4)
        {
            size_t bitIndex = (addr - region.start) / 4;
            if (bitIndex < region.modified.size() && region.modified[bitIndex])
            {
                return true; // Found modified code
            }
        }
    }

    return false; // No modifications found
}

void PS2Memory::clearModifiedFlag(uint32_t address, uint32_t size)
{
    if (size == 0)
    {
        return;
    }

    const uint64_t writeEnd = static_cast<uint64_t>(address) + static_cast<uint64_t>(size);
    for (auto &region : m_codeRegions)
    {
        const uint64_t regionStart = region.start;
        const uint64_t regionEnd = region.end;
        if (writeEnd <= regionStart || static_cast<uint64_t>(address) >= regionEnd)
        {
            continue;
        }

        uint32_t overlapStart = static_cast<uint32_t>(std::max<uint64_t>(address, regionStart));
        uint32_t overlapEnd = static_cast<uint32_t>(std::min<uint64_t>(writeEnd, regionEnd));

        for (uint32_t addr = overlapStart; addr < overlapEnd; addr += 4)
        {
            size_t bitIndex = (addr - region.start) / 4;
            if (bitIndex < region.modified.size())
            {
                region.modified[bitIndex] = false;
            }
        }
    }
}
