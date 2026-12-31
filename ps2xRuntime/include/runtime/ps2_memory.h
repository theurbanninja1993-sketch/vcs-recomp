#ifndef PS2_MEMORY_H
#define PS2_MEMORY_H

#include <memory>
#include <cstddef>
#include "runtime/ps2_spinlock.h"
#include <cstdint>
#include "runtime/ps2_spinlock.h"
#include <array>
#include <functional>
#include <vector>
#include <unordered_map>
#include <atomic>
#include <iostream>
#include <mutex>
#include <deque>
#include <condition_variable>
#include <thread>

#include "gs/ps2_gif_arbiter.h"
#include "ps2_chain_bytes.h"
#if defined(_MSC_VER)
#include <intrin.h>
#elif defined(USE_SSE2NEON)
#include "sse2neon.h"
#else
#include <immintrin.h> // For SSE/AVX instructions
#include <smmintrin.h> // For SSE4.1 instructions
#endif

class GS;

// What the game is told it has, and all its own allocations come from.
constexpr uint32_t PS2_GUEST_RAM_SIZE = 32u * 1024u * 1024u;
// What can be addressed. The part above the game's 32 MB belongs to the port:
// data for the game to read that would not fit (see stories_tiles.cpp). Pages
// nothing writes to cost no memory.
#if defined(PLATFORM_VITA)
constexpr uint32_t PS2_RAM_SIZE = PS2_GUEST_RAM_SIZE;
#else
constexpr uint32_t PS2_RAM_SIZE = 128u * 1024u * 1024u;
#endif
constexpr uint32_t PS2_RAM_MASK = PS2_RAM_SIZE - 1u;
// Allocated past the end of RAM, so that generated code's accesses need only one test.
inline constexpr uint32_t kPs2RamGuardBytes = 64u;
constexpr uint32_t PS2_RAM_BASE = 0x00000000;          // Physical base of RDRAM
constexpr uint32_t PS2_SCRATCHPAD_BASE = 0x70000000;
constexpr uint32_t PS2_SCRATCHPAD_ALIAS_BASE = 0xF0000000;
constexpr uint32_t PS2_SCRATCHPAD_SIZE = 16u * 1024u;  // 16KB
constexpr uint32_t PS2_IO_BASE = 0x10000000;           // Base for many I/O regs (Timers, DMAC, INTC)
constexpr uint32_t PS2_IO_SIZE = 0x10000;              // 64KB
constexpr uint32_t PS2_BIOS_BASE = 0x1FC00000;         // Or BFC00000 depending on KSEG
constexpr uint32_t PS2_BIOS_SIZE = 4u * 1024u * 1024u; // 4MB

constexpr uint32_t PS2_VU0_CODE_BASE = 0x11000000; // Base address as seen from EE
constexpr uint32_t PS2_VU0_DATA_BASE = 0x11004000;
constexpr uint32_t PS2_VU0_CODE_SIZE = 4u * 1024u; // 4KB Micro Memory
constexpr uint32_t PS2_VU0_DATA_SIZE = 4u * 1024u; // 4KB Data Memory (VU Mem)

constexpr uint32_t PS2_VU1_CODE_BASE = 0x11008000;
constexpr uint32_t PS2_VU1_DATA_BASE = 0x1100C000;
constexpr uint32_t PS2_VU1_MEM_BASE = PS2_VU1_CODE_BASE; // Alias used by older code paths
constexpr uint32_t PS2_VU1_CODE_SIZE = 16u * 1024u;      // 16KB Micro Memory
constexpr uint32_t PS2_VU1_DATA_SIZE = 16u * 1024u;      // 16KB Data Memory (VU Mem)

constexpr uint32_t PS2_GS_BASE = 0x12000000;
constexpr uint32_t PS2_GS_PRIV_REG_BASE = PS2_GS_BASE; // GS Privileged Registers
constexpr uint32_t PS2_GS_PRIV_REG_SIZE = 0x2000;
constexpr size_t PS2_GS_VRAM_SIZE = 4u * 1024u * 1024u; // 4MB GS VRAM

inline constexpr uint32_t PS2_FIO_O_RDONLY = 0x0001;
inline constexpr uint32_t PS2_FIO_O_WRONLY = 0x0002;
inline constexpr uint32_t PS2_FIO_O_RDWR = 0x0003;
inline constexpr uint32_t PS2_FIO_O_NBLOCK = 0x0010;
inline constexpr uint32_t PS2_FIO_O_APPEND = 0x0100;
inline constexpr uint32_t PS2_FIO_O_CREAT = 0x0200;
inline constexpr uint32_t PS2_FIO_O_TRUNC = 0x0400;
inline constexpr uint32_t PS2_FIO_O_EXCL = 0x0800;
inline constexpr uint32_t PS2_FIO_O_NOWAIT = 0x8000;

inline constexpr uint32_t PS2_FIO_SEEK_SET = 0;
inline constexpr uint32_t PS2_FIO_SEEK_CUR = 1;
inline constexpr uint32_t PS2_FIO_SEEK_END = 2;

inline constexpr uint32_t PS2_FIO_S_IFDIR = 0x1000;
inline constexpr uint32_t PS2_FIO_S_IFREG = 0x2000;

static_assert((PS2_RAM_SIZE & (PS2_RAM_SIZE - 1u)) == 0u, "PS2_RAM_SIZE must be a power of two");
static_assert(PS2_RAM_MASK == (PS2_RAM_SIZE - 1u), "PS2_RAM_MASK must match PS2_RAM_SIZE");

inline std::atomic<uint8_t *> &ps2ScratchpadHostPtrStorage()
{
    static std::atomic<uint8_t *> ptr{nullptr};
    return ptr;
}

inline void ps2SetScratchpadHostPtr(uint8_t *ptr)
{
    ps2ScratchpadHostPtrStorage().store(ptr, std::memory_order_relaxed);
}

inline uint8_t *ps2GetScratchpadHostPtr()
{
    return ps2ScratchpadHostPtrStorage().load(std::memory_order_relaxed);
}

inline bool ps2IsScratchpadAddress(uint32_t addr)
{
    if (addr >= PS2_SCRATCHPAD_BASE && addr < (PS2_SCRATCHPAD_BASE + PS2_SCRATCHPAD_SIZE))
    {
        return true;
    }

    if ((addr & 0x80000000u) != 0u)
    {
        const uint32_t lower = addr & 0x7FFFFFFFu;
        return lower >= PS2_SCRATCHPAD_BASE &&
               lower < (PS2_SCRATCHPAD_BASE + PS2_SCRATCHPAD_SIZE);
    }

    return false;
}

inline uint32_t ps2ScratchpadOffset(uint32_t addr)
{
    if (addr >= PS2_SCRATCHPAD_BASE && addr < (PS2_SCRATCHPAD_BASE + PS2_SCRATCHPAD_SIZE))
    {
        return addr - PS2_SCRATCHPAD_BASE;
    }

    const uint32_t lower = addr & 0x7FFFFFFFu;
    return lower - PS2_SCRATCHPAD_BASE;
}

inline bool ps2ResolveGuestPointer(uint32_t addr, uint32_t &offset, bool &scratch)
{
    if (ps2IsScratchpadAddress(addr))
    {
        scratch = true;
        offset = ps2ScratchpadOffset(addr);
        return true;
    }

    uint32_t phys = 0;
    if (addr < 0x20000000u)
    {
        phys = addr;
    }
    else if ((addr >= 0x20000000u && addr < 0x40000000u) ||
             (addr >= 0x80000000u && addr < 0xC0000000u))
    {
        phys = addr & 0x1FFFFFFFu;
    }

    if (phys >= PS2_RAM_SIZE)
    {
        phys &= PS2_RAM_MASK;
    }

    scratch = false;
    offset = phys;
    return true;
}
inline uint8_t *getMemPtr(uint8_t *rdram, uint32_t addr)
{
    if (rdram == nullptr)
    {
        return nullptr;
    }

    uint32_t offset = 0;
    bool scratch = false;
    if (!ps2ResolveGuestPointer(addr, offset, scratch))
    {
        return nullptr;
    }

    if (scratch)
    {
        uint8_t *scratchpad = ps2GetScratchpadHostPtr();
        return scratchpad ? (scratchpad + offset) : nullptr;
    }
    return rdram + offset;
}

inline const uint8_t *getConstMemPtr(const uint8_t *rdram, uint32_t addr)
{
    if (rdram == nullptr)
    {
        return nullptr;
    }

    uint32_t offset = 0;
    bool scratch = false;
    if (!ps2ResolveGuestPointer(addr, offset, scratch))
    {
        return nullptr;
    }

    if (scratch)
    {
        const uint8_t *scratchpad = ps2GetScratchpadHostPtr();
        return scratchpad ? (scratchpad + offset) : nullptr;
    }
    return rdram + offset;
}

// PS2 GS (Graphics Synthesizer) registers
struct GSRegisters
{
    uint64_t pmode;    // Pixel mode
    uint64_t smode1;   // Sync mode 1
    uint64_t smode2;   // Sync mode 2
    uint64_t srfsh;    // Refresh control
    uint64_t synch1;   // Synchronization control 1
    uint64_t synch2;   // Synchronization control 2
    uint64_t syncv;    // Synchronization control V
    uint64_t dispfb1;  // Display buffer 1
    uint64_t display1; // Display area 1
    uint64_t dispfb2;  // Display buffer 2
    uint64_t display2; // Display area 2
    uint64_t extbuf;   // External buffer
    uint64_t extdata;  // External data
    uint64_t extwrite; // External write
    uint64_t bgcolor;  // Background color
    std::atomic<uint64_t> csr;
    std::atomic<uint64_t> vsyncTick;
    uint64_t imr;      // Interrupt mask
    uint64_t busdir;   // Bus direction
    uint64_t siglblid; // Signal label ID
};
static_assert(sizeof(GSRegisters) == (20u * sizeof(uint64_t)), "GSRegisters layout changed unexpectedly");
static_assert(alignof(GSRegisters) == alignof(uint64_t), "GSRegisters alignment must remain 64-bit");
static_assert(std::atomic<uint64_t>::is_always_lock_free, "GS CSR atomic must be lock-free on all supported targets");

// PS2 VIF (VPU Interface) registers
struct VIFRegisters
{
    uint32_t stat;   // Status
    uint32_t fbrst;  // VIF Force Break
    uint32_t err;    // Error status
    uint32_t mark;   // Interrupt control
    uint32_t cycle;  // Transfer mode
    uint32_t mode;   // Mode control
    uint32_t num;    // Data amount counter
    uint32_t mask;   // Data mask
    uint32_t code;   // VIFcode
    uint32_t itops;  // ITOP save
    uint32_t base;   // Base address
    uint32_t ofst;   // Offset
    uint32_t tops;   // TOPS
    uint32_t itop;   // ITOP
    uint32_t top;    // TOP
    uint32_t row[4]; // Transfer row data
    uint32_t col[4]; // Transfer column data
};
static_assert(sizeof(VIFRegisters) == (23u * sizeof(uint32_t)), "VIFRegisters layout changed unexpectedly");

// PS2 DMA registers
struct DMARegisters
{
    uint32_t chcr; // Channel control
    uint32_t madr; // Memory address
    uint32_t qwc;  // Quadword count
    uint32_t tadr; // Tag address
    uint32_t asr0; // Address stack 0
    uint32_t asr1; // Address stack 1
    uint32_t sadr; // Source address
};
static_assert(sizeof(DMARegisters) == (7u * sizeof(uint32_t)), "DMARegisters layout changed unexpectedly");

struct JumpTable
{
    uint32_t address = 0;          // Base address of the jump table
    uint32_t baseRegister = 0;     // Register used for index
    std::vector<uint32_t> targets; // Jump targets
};

class Vif1Parallel;
struct Vif1PacketBundle;
struct Vif1ScreenMotion;

// Pictures wanted between two of the game's own (0: none), made by running its
// VIF1 stream again with the camera and what moves part of the way
// (ps2_vif1_inbetween.h). Set by the host, read for every batch.
extern std::atomic<uint32_t> g_ps2InBetweenPictures;
// When the display will show something: at `show` and every `step` from there,
// in VBlanks of the game's clock, less what a picture is late. A picture in
// between is made for each of those times. A step of 0: not known, they are
// evenly apart.
extern std::atomic<double> g_ps2InBetweenShow, g_ps2InBetweenStep;

// Stored I/O register values by address; 0 until written. Registers of the
// 64 KB block at PS2_IO_BASE sit in an array (one DMA start touches about ten
// of them), others such as the GS privileged ones in a map.
class IoRegisterFile
{
public:
    uint32_t &operator[](uint32_t address)
    {
        return isBlock(address) ? m_block[(address & 0xFFFFu) >> 2u] : m_other[address];
    }
    [[nodiscard]] uint32_t value(uint32_t address) const
    {
        if (isBlock(address)) [[likely]]
            return m_block[(address & 0xFFFFu) >> 2u];
        const auto it = m_other.find(address);
        return it != m_other.end() ? it->second : 0u;
    }
    void clear()
    {
        m_block.fill(0u);
        m_other.clear();
    }

private:
    static constexpr bool isBlock(uint32_t address) { return (address & 0xFFFF0003u) == PS2_IO_BASE; }

    std::array<uint32_t, 0x4000> m_block{};
    std::unordered_map<uint32_t, uint32_t> m_other;
};

class PS2Memory
{
public:
    PS2Memory();
    ~PS2Memory();

    PS2Memory(const PS2Memory &) = delete;
    PS2Memory &operator=(const PS2Memory &) = delete;
    PS2Memory(PS2Memory &&) = delete;
    PS2Memory &operator=(PS2Memory &&) = delete;

    // Initialize memory
    bool initialize(size_t ramSize = PS2_RAM_SIZE);

    // Memory access methods
    uint8_t *getRDRAM() { return m_rdram; }
    uint8_t *getScratchpad() { return m_scratchpad; }
    uint8_t *getIOPRAM() { return iop_ram; }
    uint64_t dmaStartCount() const { return m_dmaStartCount.load(std::memory_order_relaxed); }
    uint64_t gifCopyCount() const { return m_gifCopyCount.load(std::memory_order_relaxed); }
    uint64_t gsWriteCount() const { return m_gsWriteCount.load(std::memory_order_relaxed); }
    uint64_t vifWriteCount() const { return m_vifWriteCount.load(std::memory_order_relaxed); }
    uint64_t getVU0CodeGeneration() const { return m_vu0CodeGeneration.load(std::memory_order_relaxed); }
    uint64_t getVU1CodeGeneration() const { return m_vu1CodeGeneration.load(std::memory_order_relaxed); }

    // Read/write memory
    uint8_t read8(uint32_t address);
    uint16_t read16(uint32_t address);
    uint32_t read32(uint32_t address);
    uint64_t read64(uint32_t address);
    __m128i read128(uint32_t address);

    void write8(uint32_t address, uint8_t value);
    void write16(uint32_t address, uint16_t value);
    void write32(uint32_t address, uint32_t value);
    void write64(uint32_t address, uint64_t value);
    void write128(uint32_t address, __m128i value);

    // TLB handling
    uint32_t translateAddress(uint32_t virtualAddress);
    bool tlbRead(uint32_t index, uint32_t &vpn, uint32_t &pfn, uint32_t &mask, bool &valid) const;
    bool tlbWrite(uint32_t index, uint32_t vpn, uint32_t pfn, uint32_t mask, bool valid);
    int32_t tlbProbe(uint32_t vpn) const;
    size_t tlbEntryCount() const { return m_tlbEntries.size(); }

    // Hardware register interface
    bool writeIORegister(uint32_t address, uint32_t value);
    uint32_t readIORegister(uint32_t address);

    // EE timers advance from the scheduler's emulated EE-cycle clock. The
    // returned mask uses bits 0..3 for newly raised TIM0..TIM3 interrupts.
    uint32_t advanceEeTimers(uint64_t eeCycles) noexcept;
    [[nodiscard]] uint64_t cyclesUntilNextEeTimerInterrupt() const noexcept;
    void resetEeTimers() noexcept;
    // Diagnostics (PS2X_TIMER_STATE): the timers and what last happened to timer 2.
    void printEeTimers() const;
    void traceEeTimer(char what, uint32_t value) noexcept;

    using GifPacketCallback = std::function<void(const uint8_t *, uint32_t)>;
    void setGifPacketCallback(GifPacketCallback cb) { m_gifPacketCallback = std::move(cb); }
    void setGifArbiter(GifArbiter *arbiter) { m_gifArbiter = arbiter; }
    // PATH2 image data that stays where it is until `end` (GS::processStableImage).
    // Without these it goes as packets like everything else.
    // Around some packets in a row on the GS frontend thread (GS::beginPacketRun),
    // and after them, when no lock is held (GS::waitForBackendSpace).
    void setPacketRunCallbacks(std::function<void()> begin, std::function<void()> end, std::function<void()> after)
    {
        m_packetRunBeginCallback = std::move(begin);
        m_packetRunEndCallback = std::move(end);
        m_packetRunAfterCallback = std::move(after);
    }
    void setStableImageCallbacks(GifPacketCallback image, std::function<void()> end)
    {
        m_stableImageCallback = std::move(image);
        m_stableImagesEndCallback = std::move(end);
    }

    using Vu1MscalCallback = std::function<void(uint32_t startPC, uint32_t top, uint32_t itop)>;
    void setVu1MscalCallback(Vu1MscalCallback cb) { m_vu1MscalCallback = std::move(cb); }
    using Vu1MscntCallback = std::function<void(uint32_t top, uint32_t itop)>;
    void setVu1MscntCallback(Vu1MscntCallback cb) { m_vu1MscntCallback = std::move(cb); }

    uint8_t *getVU1Code() { return m_vu1Code; }
    const uint8_t *getVU1Code() const { return m_vu1Code; }
    uint8_t *getVU1Data() { return m_vu1Data; }
    const uint8_t *getVU1Data() const { return m_vu1Data; }
    uint8_t *getVU0Code() { return m_vu0Code; }
    const uint8_t *getVU0Code() const { return m_vu0Code; }
    uint8_t *getVU0Data() { return m_vu0Data; }
    const uint8_t *getVU0Data() const { return m_vu0Data; }

    bool isPath3Masked() const { return m_path3Masked; }
    void requestPath3Unmask();
    void flushMaskedPath3Packets(bool drainImmediately = true);

    void submitGifPacket(GifPathId pathId, const uint8_t *data, uint32_t sizeBytes, bool drainImmediately = true, bool path2DirectHl = false);
    // The data of a PATH2 image whose tag came before it, as a packet of its own.
    void submitGifImage(const uint8_t *data, uint32_t sizeBytes, bool last, bool path2DirectHl);
    void processGIFPacket(uint32_t srcPhysAddr, uint32_t qwCount);
    void processGIFPacket(const uint8_t *data, uint32_t sizeBytes);
    bool tryProcessNativeGifImageUploadChain(GS &gs, uint32_t tadr, uint32_t chcr);
    bool tryProcessNativeGifPackedChain(GS &gs, uint32_t tadr, uint32_t chcr);
    void processVIF0Data(uint32_t srcPhysAddr, uint32_t sizeBytes);
    void processVIF0Data(const uint8_t *data, uint32_t sizeBytes);
    void processVIF1Data(uint32_t srcPhysAddr, uint32_t sizeBytes);
    void processVIF1Data(const uint8_t *data, uint32_t sizeBytes);
    void processPendingTransfers();

    // Async VIF1 (default; PS2X_SYNC_VIF1=1 disables): a VIF1 DMA kick hands its data to a
    // worker thread that runs the VIF1 stream (VU1 microprograms, PATH1/PATH2
    // GIF output) while the EE continues, as on real hardware. The channel
    // stays busy (CHCR.STR) until the EE applies the completion.
    // EE side: blocks until the worker is idle, then applies completions.
    // `why` labels the call site for PS2X_SYNC_STATS.
    void waitForAsyncVif1(const char *why = "other");

    // For Vif1Parallel.
    struct Vif1LaneTag
    {
    };
    explicit PS2Memory(Vif1LaneTag);
    void setVif1ParallelFactory(std::function<std::unique_ptr<Vif1Parallel>()> factory);
    // Where the pictures in between go; on the GS frontend's thread.
    struct InBetweenSink
    {
        // The packets to come belong to this many pictures in between, too
        // (0: not any more); `motion`: how the camera moved, for each.
        std::function<void(unsigned count, const Vif1ScreenMotion *motion)> begin;
        // The real packets to come are VU1's own (each picture gets its own
        // version), or not (drawn as they are, moved by `motion`).
        std::function<void(bool fromVu1)> source;
        std::function<void(unsigned picture, const uint8_t *data, uint32_t size)> packet;
        // The batch, one picture of the game's, is over. Not usable: a cut.
        std::function<void(unsigned count, bool usable)> end;
    };
    void setInBetweenSink(InBetweenSink sink) { m_inBetweenSink = std::move(sink); }
    void setVif1Front(Vif1Parallel *front) { m_vif1Front = front; }
    [[nodiscard]] bool vif1CommandPending() const { return !m_vif1Carry.empty(); }
    void saveVif1LaneState(VIFRegisters &vif, uint32_t &pendingImage, bool &pendingHl, bool &path3Masked) const;
    void loadVif1LaneState(const VIFRegisters &vif, uint32_t pendingImage, bool pendingHl, bool path3Masked, const uint8_t *code,
                           const uint8_t *data, Vif1PacketBundle *packets);
    void endVif1LaneTask();
    std::unique_ptr<Vif1PacketBundle> takeVif1Bundle();
    void waitForVif1BundleSpace(); // the worker, between batches: not too far ahead of the GS
    void publishVif1Bundle(std::unique_ptr<Vif1PacketBundle> bundle); // any thread, in stream order
    // Setting up the next VIF1 DMA: wait only for a free queue slot (at most
    // one batch behind the one in flight), not for the whole pipeline.
    void waitForVif1KickSlot(const char *why);
    // EE side: applies finished batches (CHCR/D_STAT/DMAC cause); returns true
    // if any completed (the caller should dispatch DMAC handlers).
    bool pollAsyncVif1();
    [[nodiscard]] bool asyncVif1Enabled() const { return m_asyncVif1; }
    [[nodiscard]] static bool onAsyncVif1Worker();
    // Runs on the EE thread whenever completions are applied.
    void setAsyncVif1CompletionHook(std::function<void()> hook) { m_vif1CompletionHook = std::move(hook); }
    std::vector<uint32_t> consumeCompletedDmacCauses();
    // Asked after every register write; the lock only when there is something.
    bool hasCompletedDmacCauses() const { return m_hasCompletedDmacCauses.load(std::memory_order_acquire); }

    int pollDmaRegisters();

    // Track code modifications for self-modifying code
    void registerCodeRegion(uint32_t start, uint32_t end);
    bool isCodeAddress(uint32_t address) const;
    bool isCodeModified(uint32_t address, uint32_t size);
    void clearModifiedFlag(uint32_t address, uint32_t size);

    // GS register accessors
    GSRegisters &gs() { return gs_regs; }
    const GSRegisters &gs() const { return gs_regs; }
    uint8_t *getGSVRAM() { return m_gsVRAM; }
    const uint8_t *getGSVRAM() const { return m_gsVRAM; }
    bool hasSeenGifCopy() const { return m_seenGifCopy; }
    // Main RAM (32MB)
    uint8_t *m_rdram;

    // Scratchpad memory (16KB)
    uint8_t *m_scratchpad;

    // IOP RAM (2MB)
    uint8_t *iop_ram;

    bool m_seenGifCopy;
    std::atomic<uint64_t> m_dmaStartCount{0};
    std::atomic<uint64_t> m_gifCopyCount{0};
    std::atomic<uint64_t> m_gsWriteCount{0};
    std::atomic<uint64_t> m_vifWriteCount{0};
    std::atomic<uint64_t> m_vu0CodeGeneration{0};
    std::atomic<uint64_t> m_vu1CodeGeneration{0};
    // I/O registers
    IoRegisterFile m_ioRegisters;
    bool m_dmacControlWritten = false;
    // Transfers run until the program first writes D_CTRL with DMAE clear.
    [[nodiscard]] bool dmacEnabled() const { return !m_dmacControlWritten || (m_ioRegisters.value(0x1000E000u) & 1u) != 0u; }

    // Registers
    GSRegisters gs_regs;
    uint8_t *m_gsVRAM;
    VIFRegisters vif0_regs;
    VIFRegisters vif1_regs;
    DMARegisters dma_regs[10]; // 10 DMA channels

    // TLB entries
    struct TLBEntry
    {
        uint32_t vpn;
        uint32_t pfn;
        uint32_t mask;
        bool valid;
    };

    std::vector<TLBEntry> m_tlbEntries;

    GifPacketCallback m_gifPacketCallback;
    GifArbiter *m_gifArbiter = nullptr;
    Vu1MscalCallback m_vu1MscalCallback;
    Vu1MscntCallback m_vu1MscntCallback;

    uint8_t *m_vu0Code = nullptr;
    uint8_t *m_vu0Data = nullptr;
    uint8_t *m_vu1Code = nullptr;
    uint8_t *m_vu1Data = nullptr;
    bool m_path3Masked = false;
    uint32_t m_vif1PendingPath2ImageQwc = 0u;
    bool m_vif1PendingPath2DirectHl = false;
    std::vector<std::vector<uint8_t>> m_path3MaskedFifo;

    // A DMA channel's registers a source chain changes.
    struct DmaChainRegs
    {
        uint32_t tadr = 0, asr0 = 0, asr1 = 0, chcr = 0;
    };
    struct PendingTransfer
    {
        bool fromScratchpad = false;
        uint32_t srcAddr = 0;
        uint32_t qwc = 0;
        uint64_t vsyncTick = 0; // VIF1's worker: when the game sent it
        Ps2ChainBytes chainData;
        // A chain that sends a block more than once (writeIORegister) holds it
        // once: the stream is these stretches of chainData in order, or all of
        // it when there are none.
        struct Piece
        {
            uint32_t offset, size;
        };
        std::vector<Piece> pieces;

        template <typename Fn> // fn(const uint8_t *data, uint32_t size)
        void forEachPiece(Fn &&fn) const
        {
            if (pieces.empty())
                fn(chainData.data(), static_cast<uint32_t>(chainData.size()));
            for (const Piece &piece : pieces)
                fn(chainData.data() + piece.offset, piece.size);
        }
    };
    std::vector<PendingTransfer> m_pendingGifTransfers;
    std::vector<PendingTransfer> m_pendingVif0Transfers;
    std::vector<PendingTransfer> m_pendingVif1Transfers;
    void gatherDmaChain(uint32_t channelBase, bool shareRepeats, DmaChainRegs &regs, PendingTransfer &out);

    // VU1 on several threads (ps2_vif1_parallel.cpp). A lane is a PS2Memory with
    // only the VIF1 / VU1 side, whose GIF packets go to a bundle.
    friend class Vif1Parallel;
    Vif1Parallel *m_vif1Front = nullptr;           // set during its walk of the stream
    std::unique_ptr<Vif1Parallel> m_vif1Parallel; // made by the worker
    std::function<std::unique_ptr<Vif1Parallel>()> m_vif1ParallelFactory;
    InBetweenSink m_inBetweenSink;
    bool m_vif1Lane = false;
    uint64_t m_vif1BatchPos = 0; // t_streamPos of the batch the worker is on
    Vif1PacketBundle *m_vif1LanePackets = nullptr;
    std::vector<uint8_t> m_vif1Carry; // bytes of an incomplete trailing VIF1 command
    std::vector<std::unique_ptr<Vif1PacketBundle>> m_gsFreeBundles; // guarded by m_gsQueueMutex
    size_t m_gsBundlesOut = 0;                                      // published, not processed yet; same mutex
    void asyncVif1WorkerLoop();
    void captureVif1Batch(const std::vector<PendingTransfer> &batch);
    void completeVif1Dma(bool latestKick);

    // GIF work produced on the VIF1 worker (PATH1 XGKICKs, PATH2 DIRECT,
    // PATH3 unmask flushes) runs in order on a separate GS frontend thread so
    // VU1 does not wait for packet parsing. A batch counts as finished (D_STAT,
    // waitForAsyncVif1) only once its GIF work has been processed.
    struct GsWorkItem
    {
        enum class Kind : uint8_t
        {
            Packet,
            Image,  // submitGifImage
            Bundle, // a Vif1Parallel task's packets
            FlushMaskedPath3,
            BatchEnd
        };
        Kind kind = Kind::Packet;
        GifPathId path = GifPathId::Path1;
        bool drain = true;
        bool path2DirectHl = false;
        bool last = false;              // Kind::Image: its end
        std::vector<uint8_t> data;
        const uint8_t *image = nullptr; // Kind::Image: in the batch's chain buffers
        uint32_t imageBytes = 0;
        std::unique_ptr<Vif1PacketBundle> bundle; // Kind::Bundle
        unsigned inBetween = 0;            // Kind::BatchEnd: pictures in between it had
        bool inBetweenUsable = false;
        std::vector<Ps2ChainBytes> chains; // Kind::BatchEnd: the batch's, not needed any more
        uint64_t streamPos = ~0ull; // see t_streamPos (ps2_memory.cpp)
    };
    void gsFrontendLoop();
    void enqueueGsWork(GsWorkItem &&item);
    void publishGsWork(bool urgent);
    bool deferGsWork() const;
    void submitGifPacketNow(GifPathId pathId, const uint8_t *data, uint32_t sizeBytes, bool drainImmediately, bool path2DirectHl);
    void submitGifImageNow(const uint8_t *data, uint32_t sizeBytes, bool last, bool path2DirectHl);
    // The stretch of a batch's chain buffer being unpacked (VU1 worker, lanes):
    // it stays until the GS has processed the batch.
    const uint8_t *m_vif1StableBegin = nullptr, *m_vif1StableEnd = nullptr;
    void setVif1Stable(const uint8_t *data, uint32_t sizeBytes)
    {
        m_vif1StableBegin = data;
        m_vif1StableEnd = data + sizeBytes;
    }
    GifPacketCallback m_stableImageCallback;
    std::function<void()> m_stableImagesEndCallback;
    std::function<void()> m_packetRunBeginCallback, m_packetRunEndCallback, m_packetRunAfterCallback;
    bool m_asyncGs = false;
    std::thread m_gsThread;
    std::mutex m_gsQueueMutex;
    std::condition_variable m_gsQueueCv;
    std::condition_variable m_gsSpaceCv;
    std::vector<GsWorkItem> m_gsQueue; // swapped whole with the frontend's batch: no allocation per item
    std::vector<std::vector<uint8_t>> m_gsFreeBuffers; // guarded by m_gsQueueMutex
    // Packet buffers the producer (the VU1 worker, the only thread that defers GS
    // work) took from m_gsFreeBuffers while it held the lock to enqueue anyway,
    // so taking one per packet needs no lock of its own.
    std::vector<std::vector<uint8_t>> m_gsProducerBuffers;
    // Work the producer has gathered but not yet put on m_gsQueue (enqueueGsWork);
    // only the producer touches it.
    std::vector<GsWorkItem> m_gsLocal;
    bool m_gsStop = false;
    // Who is asleep on the queue (under m_gsQueueMutex): a notify is sent only
    // when someone is waiting for it, not once per packet.
    bool m_gsConsumerWaiting = false;
    uint32_t m_gsProducersWaiting = 0;
    uint32_t m_gsPendingBatches = 0; // guarded by m_vif1QueueMutex
    void raiseDStatChannelBit(uint32_t channelBit);
    bool m_asyncVif1 = false;
    std::thread m_vif1Worker;
    std::mutex m_vif1QueueMutex;
    std::condition_variable m_vif1QueueCv;
    std::condition_variable m_vif1IdleCv;
    std::deque<std::vector<PendingTransfer>> m_vif1Batches;
    // VIF1 chain buffers the worker is done with (guarded by m_vif1QueueMutex):
    // the EE fills a batch's buffers and the worker frees them, so without this
    // every batch was a large allocation on one thread and a free on another
    // (heap growth and trimming, arena lock contention, fresh pages to fault in).
    std::vector<Ps2ChainBytes> m_vif1FreeChains;
    // An empty buffer for a DMA chain's data with room for sizeHint bytes (up
    // to what the pool keeps). Only VIF1 chains come back to the pool (the
    // worker returns them), so only they should take from it.
    Ps2ChainBytes takeVif1ChainBuffer(size_t sizeHint = 0u, bool fromPool = true);
    void returnVif1ChainBuffer(Ps2ChainBytes &&buffer); // m_vif1QueueMutex held
    bool m_vif1WorkerActive = false; // guarded by m_vif1QueueMutex
    bool m_vif1Stop = false;          // guarded by m_vif1QueueMutex
    std::atomic<uint32_t> m_vif1Finished{0};
    uint32_t m_vif1Applied = 0; // EE thread only
    uint32_t m_vif1Kicked = 0;  // batches queued; EE thread only
    std::function<void()> m_vif1CompletionHook;
    // The GIF arbiter (and masked-PATH3 FIFO) is fed by both the EE and the
    // VIF1 worker.
    Ps2SpinLock m_gifArbiterMutex;
    std::mutex m_completedDmacMutex;
    std::vector<uint32_t> m_completedDmacCauses;
    std::atomic<bool> m_hasCompletedDmacCauses{false}; // written under m_completedDmacMutex

    struct CodeRegion
    {
        uint32_t start;
        uint32_t end;
        std::vector<bool> modified; // Bitmap of modified 4-byte blocks
    };
    std::vector<CodeRegion> m_codeRegions;

    bool isAddressInRegion(uint32_t address, const CodeRegion &region);
    void markModified(uint32_t address, uint32_t size);
    // Numbers are unique over all instances: compiled programs remember, per
    // thread, which generation they checked, and a thread may serve several
    // memories (see Vif1Parallel).
    static uint64_t nextCodeGeneration()
    {
        static std::atomic<uint64_t> s_next{0};
        return s_next.fetch_add(1, std::memory_order_relaxed) + 1u;
    }
    void markVU0CodeModified() { m_vu0CodeGeneration.store(nextCodeGeneration(), std::memory_order_relaxed); }
    void markVU1CodeModified() { m_vu1CodeGeneration.store(nextCodeGeneration(), std::memory_order_relaxed); }
    bool isScratchpad(uint32_t address) const;
    uint8_t *mapVuMemory(uint32_t physAddr, uint32_t size, uint32_t &offset, uint32_t &limit);
    const uint8_t *mapVuMemory(uint32_t physAddr, uint32_t size, uint32_t &offset, uint32_t &limit) const;
    struct EeTimer
    {
        uint32_t count = 0;
        uint32_t mode = 0;
        uint32_t compare = 0;
        uint32_t hold = 0;
        uint64_t clockRemainder = 0;
        // Compare matches / overflows that happened while the previous one's
        // flag was still set (one advance can span many when the EE count
        // skips ahead); raised one by one as the handler acknowledges.
        uint32_t pendingCompare = 0;
        uint32_t pendingOverflow = 0;
    };

    std::array<EeTimer, 4> m_eeTimers{};
    struct EeTimerTrace
    {
        uint64_t cycle;
        uint32_t value, count, mode, compare;
        char what;
    };
    std::vector<EeTimerTrace> m_eeTimerTrace; // a ring, empty unless asked for
    uint64_t m_eeTimerCycles = 0, m_eeTimerTraceNext = 0;
    bool tryProcessScratchpadDma(uint32_t channelBase, uint32_t chcr);
    void completeDmacChannel(uint32_t channelBase, uint32_t cause);
    void queueCompletedDmacCause(uint32_t cause);
};

#endif // PS2_MEMORY_H
