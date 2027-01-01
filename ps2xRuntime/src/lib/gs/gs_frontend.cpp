#include "runtime/gs/gs_frontend.h"
#include "ps2_log.h"
#include "runtime/ps2_memory.h"
#include <atomic>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <sstream>
#include <cstddef>
#include <thread>

#include "../ps2_narrow.h"
#include "../ps2_vif1_inbetween.h"

#if defined(_MSC_VER)
#include <intrin.h>
#elif defined(USE_SSE2NEON)
#include "sse2neon.h"
#else
#include <emmintrin.h>
#endif

namespace
{
    // A queued vertex is written whole: two 16-byte stores and an 8-byte one at
    // offsets 0, 16 and 32, the pieces gsCopyVertex copies it with, so the copies
    // that follow at once (into the batch, the backend's stream, the strip shift)
    // take their data straight from the stores. Field by field, each copy waited
    // for thirteen small stores to reach the cache. The fields are loaded one by
    // one as before (they were stored that way) and combined in registers.
    static_assert(offsetof(GSVertex, z) == 8 && offsetof(GSVertex, r) == 16 && offsetof(GSVertex, g) == 17 &&
                      offsetof(GSVertex, b) == 18 && offsetof(GSVertex, a) == 19 && offsetof(GSVertex, q) == 20 &&
                      offsetof(GSVertex, s) == 24 && offsetof(GSVertex, t) == 28 && offsetof(GSVertex, u) == 32 &&
                      offsetof(GSVertex, v) == 34 && offsetof(GSVertex, fog) == 36,
                  "storeQueuedVertex packs GSVertex by these offsets");

    inline void storeQueuedVertex(GSVertex &dst, float x, float y, double z, uint8_t r, uint8_t g, uint8_t b, uint8_t a,
                                  float q, float s, float t, uint16_t u, uint16_t v, uint8_t fog)
    {
        const __m128i xy = _mm_unpacklo_epi32(_mm_castps_si128(_mm_set_ss(x)), _mm_castps_si128(_mm_set_ss(y)));
        const __m128i head = _mm_unpacklo_epi64(xy, _mm_castpd_si128(_mm_set_sd(z)));
        uint32_t qBits, sBits, tBits;
        std::memcpy(&qBits, &q, 4);
        std::memcpy(&sBits, &s, 4);
        std::memcpy(&tBits, &t, 4);
        const uint32_t rgba = static_cast<uint32_t>(r) | (static_cast<uint32_t>(g) << 8) |
                              (static_cast<uint32_t>(b) << 16) | (static_cast<uint32_t>(a) << 24);
        const __m128i middle = _mm_setr_epi32(static_cast<int>(rgba), static_cast<int>(qBits), static_cast<int>(sBits),
                                              static_cast<int>(tBits));
        const uint64_t tail = static_cast<uint64_t>(u) | (static_cast<uint64_t>(v) << 16) | (static_cast<uint64_t>(fog) << 32);
        auto *bytes = reinterpret_cast<unsigned char *>(&dst);
        _mm_storeu_si128(reinterpret_cast<__m128i *>(bytes), head);
        _mm_storeu_si128(reinterpret_cast<__m128i *>(bytes + 16), middle);
        std::memcpy(bytes + 32, &tail, 8);
    }
}
namespace
{
    static constexpr uint32_t kHostFrameWidth = 640u;

    // The eight flags of GSPrimReg, a byte each, from PRIM or PRMODE bits 3-10:
    // IIP TME FGE ABE AA1 FST CTXT FIX.
    uint64_t primRegisterFlags(uint64_t value)
    {
        static_assert(sizeof(GSPrimReg) == 9u && offsetof(GSPrimReg, iip) == 1u && offsetof(GSPrimReg, tme) == 2u &&
                      offsetof(GSPrimReg, fge) == 3u && offsetof(GSPrimReg, abe) == 4u && offsetof(GSPrimReg, aa1) == 5u &&
                      offsetof(GSPrimReg, fst) == 6u && offsetof(GSPrimReg, ctxt) == 7u && offsetof(GSPrimReg, fix) == 8u);
        const uint64_t bits = (((value >> 3) & 0xFFu) * 0x0101010101010101ull) & 0x8040201008040201ull;
        return ((bits + 0x7F7F7F7F7F7F7F7Full) >> 7) & 0x0101010101010101ull;
    }

    GSPrimReg decodePrimRegister(uint64_t value)
    {
        GSPrimReg prim{};
        prim.type = static_cast<GSPrimType>(value & 0x7u);
        const uint64_t flags = primRegisterFlags(value);
        std::memcpy(reinterpret_cast<unsigned char *>(&prim) + 1, &flags, sizeof(flags));
        return prim;
    }

    static inline uint64_t loadLE64(const uint8_t *p)
    {
        uint64_t v;
        std::memcpy(&v, p, 8);
        return v;
    }

    struct PackedGifPacketTag
    {
        uint64_t lo = 0u;
        uint64_t hi = 0u;
        uint32_t payloadOffset = 0u;
        uint32_t nloop = 0u;
        uint32_t nreg = 0u;
        uint8_t regs[16]{};
    };

    template <typename Visitor>
    bool visitPackedGifPacket(const uint8_t *data, uint32_t sizeBytes, Visitor &&visitor)
    {
        uint32_t offset = 0u;
        while (offset + 16u <= sizeBytes)
        {
            PackedGifPacketTag tag{};
            tag.lo = loadLE64(data + offset);
            tag.hi = loadLE64(data + offset + 8u);

            const uint8_t flg = static_cast<uint8_t>((tag.lo >> 58u) & 0x3u);
            if (flg != GIF_FMT_PACKED)
                return false;

            tag.nloop = static_cast<uint32_t>(tag.lo & 0x7FFFu);
            tag.nreg = static_cast<uint32_t>((tag.lo >> 60u) & 0xFu);
            if (tag.nreg == 0u)
                tag.nreg = 16u;

            const uint64_t payloadBytes64 =
                static_cast<uint64_t>(tag.nloop) * static_cast<uint64_t>(tag.nreg) * 16ull;
            if (payloadBytes64 > 0xFFFFFFFFull)
                return false;

            offset += 16u;
            const uint32_t payloadBytes = static_cast<uint32_t>(payloadBytes64);
            if (payloadBytes > sizeBytes - offset)
                return false;

            tag.payloadOffset = offset;
            for (uint32_t i = 0u; i < tag.nreg; ++i)
                tag.regs[i] = static_cast<uint8_t>((tag.hi >> (i * 4u)) & 0xFu);

            if (!visitor(tag))
                return false;

            offset += payloadBytes;
        }

        return offset == sizeBytes;
    }

    bool validatePackedGifPacket(const uint8_t *data, uint32_t sizeBytes)
    {
        return visitPackedGifPacket(data, sizeBytes, [](const PackedGifPacketTag &)
                                    { return true; });
    }

    std::atomic<uint32_t> s_debugGifPacketCount{0};
    std::atomic<uint32_t> s_debugGsRegisterCount{0};
    std::atomic<uint32_t> s_debugGsPackedVertexCount{0};
    std::atomic<uint32_t> s_debugGsVertexKickCount{0};
    std::atomic<uint32_t> s_debugCopyRegCount{0};
    std::atomic<uint32_t> s_debugTexaWriteCount{0};
    std::atomic<uint32_t> s_debugCvFontUploadCount{0};
    std::atomic<uint32_t> s_debugLocalCopyCount{0};
}

extern std::atomic<uint64_t> g_ps2PresentedFrameCounter;

namespace
{
    // PS2X_GS_CAPTURE=<file>,<startFrame>,<frames>: records the GS input stream
    // (GIF packets, register writes, presentation latches with the privileged
    // display registers) plus the starting local memory, for tools/gs_replay.
    // Record: u32 type, u32 size, payload. Types: 1 GIF packet, 2 register
    // write (u8 addr + u64 value), 3 present (GSRegisters bytes), 4 VRAM image.
    struct GsCapture
    {
        FILE *file = nullptr;
        // Records are collected here and written once at the end. Writing them
        // out as they arrive stalls the game: a busy three-second capture is
        // hundreds of megabytes (594 MB measured at the airport), which is far
        // more than a USB stick can absorb while the emulation runs, and the
        // writes happen on the game thread with the GS state mutex held.
        std::vector<uint8_t> data;
        uint64_t startFrame = 0;
        uint64_t endFrame = 0;
        bool configured = false;
        bool started = false;
        bool finished = false;
    };
    GsCapture &gsCapture()
    {
        static GsCapture capture = []()
        {
            GsCapture c;
            if (const char *env = std::getenv("PS2X_GS_CAPTURE"))
            {
                std::string spec(env);
                const auto c1 = spec.find(',');
                const auto c2 = c1 == std::string::npos ? std::string::npos : spec.find(',', c1 + 1);
                c.file = std::fopen(spec.substr(0, c1).c_str(), "wb");
                c.startFrame = c1 == std::string::npos ? 0u : std::strtoull(spec.c_str() + c1 + 1, nullptr, 10);
                c.endFrame = c.startFrame + (c2 == std::string::npos ? 300u : std::strtoull(spec.c_str() + c2 + 1, nullptr, 10));
                c.configured = c.file != nullptr;
            }
            return c;
        }();
        return capture;
    }
    void gsCaptureRecord(uint32_t type, const void *a, uint32_t aSize, const void *b = nullptr, uint32_t bSize = 0)
    {
        GsCapture &c = gsCapture();
        const uint32_t header[2] = {type, aSize + bSize};
        const size_t at = c.data.size();
        c.data.resize(at + sizeof(header) + aSize + bSize);
        std::memcpy(c.data.data() + at, header, sizeof(header));
        if (aSize)
            std::memcpy(c.data.data() + at + sizeof(header), a, aSize);
        if (bSize)
            std::memcpy(c.data.data() + at + sizeof(header) + aSize, b, bSize);
    }
}

namespace
{
    std::atomic<uint32_t> g_gsCaptureRequest{0}; // frames to capture, from the host hotkey
}

// Host thread (F9): capture the next `frames` presented frames to
// gs_capture_<frame>.bin in the working directory.
void ps2GsRequestCapture(uint32_t frames)
{
    g_gsCaptureRequest.store(frames, std::memory_order_relaxed);
}

// Called with the GS state mutex held. Returns true while recording.
static bool gsCaptureActive(GSRasterBackend *backend, bool hasLocalMemory)
{
    GsCapture &c = gsCapture();
    const uint64_t frame = g_ps2PresentedFrameCounter.load(std::memory_order_relaxed);
    if (const uint32_t requested = g_gsCaptureRequest.load(std::memory_order_relaxed);
        requested != 0u && (!c.configured || c.finished))
    {
        g_gsCaptureRequest.store(0u, std::memory_order_relaxed);
        const std::string path = "gs_capture_" + std::to_string(frame) + ".bin";
        c = GsCapture{};
        c.file = std::fopen(ps2x::narrow(path).c_str(), "wb");
        c.startFrame = frame;
        c.endFrame = frame + requested;
        c.configured = c.file != nullptr;
        std::cerr << "[gs:capture] requested: " << path << std::endl;
    }
    if (!c.configured || c.finished)
        return false;
    if (!c.started)
    {
        if (frame < c.startFrame || !backend || !hasLocalMemory)
            return false;
        // Starting image of local memory (all queued drawing finished).
        std::vector<uint8_t> vram;
        backend->SnapshotVram(vram);
        gsCaptureRecord(4u, vram.data(), static_cast<uint32_t>(vram.size()));
        c.started = true;
        std::cerr << "[gs:capture] started at frame " << frame << std::endl;
    }
    if (frame >= c.endFrame)
    {
        c.finished = true;
        if (c.file != nullptr && !c.data.empty())
            std::fwrite(c.data.data(), 1, c.data.size(), c.file);
        std::fclose(c.file);
        c.file = nullptr;
        c.data.clear();
        c.data.shrink_to_fit();
        std::cerr << "[gs:capture] done at frame " << frame << std::endl;
        return false;
    }
    return true;
}


GS::GS()
    : m_backend(gsMakeDefaultBackend())
{
    reset();
}

void GS::init(uint8_t *vram, uint32_t vramSize, GSRegisters *privRegs)
{
    m_localMemoryStorage = vram;
    m_localMemorySize = vramSize;
    m_privRegs = privRegs;
    if (!m_backend)
        m_backend = gsMakeDefaultBackend();
    m_backend->Initialize(vram, vramSize);
    reset();
}

void GS::reset()
{
    std::lock_guard<Ps2SpinLock> lock(m_stateMutex);
    std::memset(m_ctx, 0, sizeof(m_ctx));
    m_drawStateDirty = true;
    m_prim = {};
    m_primRegister = {};
    m_prmodeRegister = {};
    m_curR = 0x80;
    m_curG = 0x80;
    m_curB = 0x80;
    m_curA = 0x80;
    m_curQ = 1.0f;
    m_curS = 0.0f;
    m_curT = 0.0f;
    m_curU = 0;
    m_curV = 0;
    m_curFog = 0;
    m_fogR = 0;
    m_fogG = 0;
    m_fogB = 0;
    m_prmodecont = true;
    m_pabe = false;
    m_scanmsk = 0u;
    m_dimx = 0u;
    m_dthe = 0u;
    m_colclamp = 0u;
    m_texa = {0u, false, 0u};
    m_texclut = {0u, 0u, 0u};
    m_bitbltbuf = {};
    m_trxpos = {};
    m_trxreg = {};
    m_trxdir = 3;
    m_vtxCount = 0;
    m_vtxIndex = 0;
    m_preferredDisplaySourceFrame = {};
    m_preferredDisplayDestFbp = 0;
    m_hasPreferredDisplaySource = false;
    // Only once the GS has been initialised. The constructor calls reset() too,
    // and touching the backend there brings the GPU renderer up before the
    // window exists - which costs it the window's GL share group, and with
    // it the ability to hand a synthesized frame over as a texture, since
    // that one is drawn by the host rather than read back.
    flushStagedDraws();
    if (m_backend && m_localMemoryStorage != nullptr)
    {
        m_backend->Flush();
        m_backend->Sync(GSSyncReason::Reset);
        m_backend->Reset();
    }
    {
        std::lock_guard<std::mutex> presentationLock(m_presentationMutex);
        m_hostPresentationFrame.clear();
        m_hostPresentationWidth = 0u;
        m_hostPresentationHeight = 0u;
        m_hostPresentationDisplayFbp = 0u;
        m_hostPresentationSourceFbp = 0u;
        m_hostPresentationUsedPreferred = false;
        m_hasHostPresentationFrame = false;
    }

    m_debugHistoryWrite = 0;
    m_debugHistoryCount = 0;
    m_debugNextSeq = 1;
    m_debugFrameIndex = 0;
    m_debugLastVsyncTick = UINT64_MAX;

    for (int i = 0; i < 2; ++i)
    {
        m_ctx[i].frame.fbw = 10;
        m_ctx[i].scissor = {0, 639, 0, 447};
        m_ctx[i].xyoffset = {0, 0};
    }
}

GSContext &GS::activeContext()
{
    return m_ctx[m_prim.ctxt ? 1 : 0];
}

void GS::snapshotVRAM()
{
    // Presentation/debug snapshots run outside m_stateMutex so the EE can keep
    // feeding the GS while a backend performs host-side conversion. Keep the
    // selected backend alive and unswappable for the duration of the call.
    std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
    if (!m_backend)
        return;
    std::vector<uint8_t> snapshot;
    m_backend->Sync(GSSyncReason::DebugReadback);
    m_backend->SnapshotVram(snapshot);
    std::lock_guard<std::mutex> lock(m_snapshotMutex);
    m_displaySnapshot.swap(snapshot);
}

const uint8_t *GS::lockDisplaySnapshot(uint32_t &outSize)
{
    m_snapshotMutex.lock();
    if (m_displaySnapshot.empty())
    {
        outSize = 0;
        return nullptr;
    }

    outSize = static_cast<uint32_t>(m_displaySnapshot.size());
    return m_displaySnapshot.data();
}

GSDebugSnapshot GS::getDebugSnapshot() const
{
    std::lock_guard<Ps2SpinLock> lock(m_stateMutex);

    GSDebugSnapshot snapshot{};
    snapshot.ctx[0] = m_ctx[0];
    snapshot.ctx[1] = m_ctx[1];
    snapshot.prim = m_prim;
    snapshot.texa = m_texa;
    snapshot.texclut = m_texclut;
    snapshot.scanmsk = m_scanmsk;
    snapshot.dimx = m_dimx;
    snapshot.dthe = m_dthe;
    snapshot.colclamp = m_colclamp;
    snapshot.bitbltbuf = m_bitbltbuf;
    snapshot.trxpos = m_trxpos;
    snapshot.trxreg = m_trxreg;
    const GSTransferSnapshot transfer = m_backend ? m_backend->GetTransferSnapshot() : GSTransferSnapshot{};
    snapshot.trxdir = transfer.direction;
    snapshot.transferX = transfer.x;
    snapshot.transferY = transfer.y;
    snapshot.transferTotalPixels = transfer.totalPixels;
    snapshot.transferCopiedPixels = transfer.copiedPixels;
    snapshot.lastDisplayBaseBytes = m_lastDisplayBaseBytes;
    snapshot.preferredDisplaySourceFrame = m_preferredDisplaySourceFrame;
    snapshot.preferredDisplayDestFbp = m_preferredDisplayDestFbp;
    snapshot.hasPreferredDisplaySource = m_hasPreferredDisplaySource;
    {
        std::lock_guard<std::mutex> presentationLock(m_presentationMutex);
        snapshot.hostPresentationWidth = m_hostPresentationWidth;
        snapshot.hostPresentationHeight = m_hostPresentationHeight;
        snapshot.hostPresentationDisplayFbp = m_hostPresentationDisplayFbp;
        snapshot.hostPresentationSourceFbp = m_hostPresentationSourceFbp;
        snapshot.hostPresentationUsedPreferred = m_hostPresentationUsedPreferred;
        snapshot.hasHostPresentationFrame = m_hasHostPresentationFrame;
    }
    snapshot.localToHostPendingBytes = transfer.localToHostPendingBytes;
    return snapshot;
}

std::vector<GSDebugHistoryEntry> GS::getDebugHistory() const
{
    std::lock_guard<Ps2SpinLock> lock(m_stateMutex);

    std::vector<GSDebugHistoryEntry> out;
    out.reserve(m_debugHistoryCount);
    const size_t first = (m_debugHistoryWrite + kDebugHistoryCapacity - m_debugHistoryCount) % kDebugHistoryCapacity;
    for (size_t i = 0; i < m_debugHistoryCount; ++i)
    {
        out.push_back(m_debugHistory[(first + i) % kDebugHistoryCapacity]);
    }
    return out;
}

void GS::clearDebugHistory()
{
    std::lock_guard<Ps2SpinLock> lock(m_stateMutex);
    m_debugHistoryWrite = 0;
    m_debugHistoryCount = 0;
    m_debugNextSeq = 1;
    m_debugFrameIndex = 0;
    m_debugLastVsyncTick = UINT64_MAX;
}

bool GS::isDebugHistoryPaused() const
{
    std::lock_guard<Ps2SpinLock> lock(m_stateMutex);
    return m_debugHistoryPaused;
}

void GS::setDebugHistoryPaused(bool paused)
{
    std::lock_guard<Ps2SpinLock> lock(m_stateMutex);
    m_debugHistoryPaused = paused;
}

GSDebugHistoryEntry GS::makeDebugEventUnlocked(GSDebugEventKind kind) const
{
    GSDebugHistoryEntry entry{};
    entry.kind = kind;
    entry.prim = m_prim;
    const uint32_t ci = m_prim.ctxt ? 1u : 0u;
    entry.frame = m_ctx[ci].frame;
    entry.zbuf = m_ctx[ci].zbuf;
    entry.tex0 = m_ctx[ci].tex0;
    entry.scissor = m_ctx[ci].scissor;
    entry.test = m_ctx[ci].test;
    entry.alpha = m_ctx[ci].alpha;
    entry.bitbltbuf = m_bitbltbuf;
    entry.trxpos = m_trxpos;
    entry.trxreg = m_trxreg;
    const GSTransferSnapshot transfer = m_backend ? m_backend->GetTransferSnapshot() : GSTransferSnapshot{};
    entry.trxdir = transfer.direction;
    entry.transferPixels = transfer.totalPixels;
    return entry;
}

void GS::recordDebugEventUnlocked(GSDebugHistoryEntry entry)
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    const uint64_t tick = m_privRegs ? m_privRegs->vsyncTick.load(std::memory_order_acquire) : 0u;
    if (m_debugLastVsyncTick == UINT64_MAX)
    {
        m_debugLastVsyncTick = tick;
    }
    else if (tick != m_debugLastVsyncTick)
    {
        ++m_debugFrameIndex;
        m_debugLastVsyncTick = tick;
    }

    entry.seq = m_debugNextSeq++;
    entry.vsyncTick = tick;
    entry.frameIndex = m_debugFrameIndex;

    m_debugHistory[m_debugHistoryWrite] = entry;
    m_debugHistoryWrite = (m_debugHistoryWrite + 1u) % kDebugHistoryCapacity;
    if (m_debugHistoryCount < kDebugHistoryCapacity)
    {
        ++m_debugHistoryCount;
    }
}

void GS::recordGifTagDebugEventUnlocked(uint32_t sizeBytes, uint32_t nloop, uint8_t flg, uint32_t nreg)
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    GSDebugHistoryEntry entry = makeDebugEventUnlocked(GSDebugEventKind::GifTag);
    entry.gifSizeBytes = sizeBytes;
    entry.gifNloop = nloop;
    entry.gifFlg = flg;
    entry.gifNreg = static_cast<uint8_t>(std::min<uint32_t>(nreg, 16u));
    recordDebugEventUnlocked(entry);
}

void GS::recordRegisterDebugEventUnlocked(uint8_t regAddr, uint64_t value)
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    switch (regAddr)
    {
    case GS_REG_PRIM:
    case GS_REG_TEX0_1:
    case GS_REG_TEX0_2:
    case GS_REG_TEX2_1:
    case GS_REG_TEX2_2:
    case GS_REG_TEXA:
    case GS_REG_TEXCLUT:
    case GS_REG_FRAME_1:
    case GS_REG_FRAME_2:
    case GS_REG_ZBUF_1:
    case GS_REG_ZBUF_2:
    case GS_REG_ALPHA_1:
    case GS_REG_ALPHA_2:
    case GS_REG_TEST_1:
    case GS_REG_TEST_2:
    case GS_REG_SCISSOR_1:
    case GS_REG_SCISSOR_2:
    case GS_REG_XYOFFSET_1:
    case GS_REG_XYOFFSET_2:
    case GS_REG_BITBLTBUF:
    case GS_REG_TRXPOS:
    case GS_REG_TRXREG:
    case GS_REG_TRXDIR:
        break;
    default:
        return;
    }

    GSDebugHistoryEntry entry = makeDebugEventUnlocked(GSDebugEventKind::Register);
    entry.reg = regAddr;
    entry.regValue = value;
    recordDebugEventUnlocked(entry);
}

void GS::recordDrawDebugEventUnlocked(int vertexCount)
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    if (vertexCount <= 0)
    {
        return;
    }

    GSDebugHistoryEntry entry = makeDebugEventUnlocked(GSDebugEventKind::Draw);
    entry.vertexCount = static_cast<uint32_t>(vertexCount);

    const int count = std::min(vertexCount, kMaxVerts);
    entry.xMin = entry.xMax = m_vtxQueue[0].x;
    entry.yMin = entry.yMax = m_vtxQueue[0].y;
    entry.zMin = entry.zMax = m_vtxQueue[0].z;
    entry.aMin = entry.aMax = m_vtxQueue[0].a;

    for (int i = 1; i < count; ++i)
    {
        const GSVertex &v = m_vtxQueue[i];
        entry.xMin = std::min(entry.xMin, v.x);
        entry.xMax = std::max(entry.xMax, v.x);
        entry.yMin = std::min(entry.yMin, v.y);
        entry.yMax = std::max(entry.yMax, v.y);
        entry.zMin = std::min(entry.zMin, v.z);
        entry.zMax = std::max(entry.zMax, v.z);
        entry.aMin = std::min(entry.aMin, v.a);
        entry.aMax = std::max(entry.aMax, v.a);
    }

    recordDebugEventUnlocked(entry);
}

void GS::recordTransferDebugEventUnlocked()
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    GSDebugHistoryEntry entry = makeDebugEventUnlocked(GSDebugEventKind::Transfer);
    entry.transferPixels = m_backend ? m_backend->GetTransferSnapshot().totalPixels : 0u;
    recordDebugEventUnlocked(entry);
}

void GS::recordPresentDebugEventUnlocked(uint32_t displayFbp, uint32_t sourceFbp, uint32_t width, uint32_t height, bool usedPreferred)
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    GSDebugHistoryEntry entry = makeDebugEventUnlocked(GSDebugEventKind::Present);
    entry.displayFbp = displayFbp;
    entry.sourceFbp = sourceFbp;
    entry.width = width;
    entry.height = height;
    entry.usedPreferred = usedPreferred;
    recordDebugEventUnlocked(entry);
}

bool GS::getPreferredDisplaySource(GSFrameReg &outSource, uint32_t &outDestFbp) const
{
    std::lock_guard<Ps2SpinLock> lock(m_stateMutex);
    if (!m_hasPreferredDisplaySource)
    {
        outSource = {};
        outDestFbp = 0u;
        return false;
    }

    outSource = m_preferredDisplaySourceFrame;
    outDestFbp = m_preferredDisplayDestFbp;
    return true;
}

void GS::unlockDisplaySnapshot()
{
    m_snapshotMutex.unlock();
}

uint32_t GS::getLastDisplayBaseBytes() const
{
    return m_lastDisplayBaseBytes;
}

void GS::refreshDisplaySnapshot()
{
    snapshotVRAM();
}

std::atomic<bool> g_gsFlickerFilter{true};
std::atomic<bool> g_gsFixTreeTransparency{false};
bool (*g_gsCameraSampler)(Ps2CameraState &out) = nullptr;

// PS2X_FLIP_SEQ=1: one character per event, in order - P camera processed,
// F frame copied to the display buffer, L new picture latched - to see how the game orders
// them (frame interpolation pairs pictures with cameras by this order).
void ps2InterpEvent(char event)
{
    static const bool s_on = std::getenv("PS2X_FLIP_SEQ") != nullptr;
    if (!s_on)
        return;
    static std::mutex s_mutex;
    static std::string s_line;
    std::lock_guard lock(s_mutex);
    s_line += event;
    if (s_line.size() >= 100u)
    {
        std::cerr << "[flipseq] " << s_line << std::endl;
        s_line.clear();
    }
}

uint64_t ps2Vif1StreamCommitted(); // ps2_memory.cpp
uint64_t ps2Vif1StreamPosition();

// Camera snapshots in game order, stamped with how many VIF1 batches the game
// had committed when it took them (after its camera update for a frame). The
// draws of that frame are committed later, so the camera a picture was drawn
// with is the latest snapshot stamped at or before the picture's batch -
// however far behind the VIF1 / GS worker threads are running.
namespace
{
    struct CameraStamp
    {
        uint64_t stamp = 0;
        Ps2CameraState camera;
    };
    std::mutex g_cameraStreamMutex;
    CameraStamp g_cameraStream[32];
    uint64_t g_cameraStreamCount = 0;
}

void ps2CameraStreamPush(const Ps2CameraState &camera)
{
    const uint64_t stamp = ps2Vif1StreamCommitted();
    std::lock_guard lock(g_cameraStreamMutex);
    g_cameraStream[g_cameraStreamCount % 32u] = {stamp, camera};
    ++g_cameraStreamCount;
}

// The camera of the work at stream position pos (~0: the latest).
static bool cameraStreamLookup(uint64_t pos, Ps2CameraState &out)
{
    std::lock_guard lock(g_cameraStreamMutex);
    const uint64_t available = std::min<uint64_t>(g_cameraStreamCount, 32u);
    for (uint64_t i = 0; i < available; ++i)
    {
        const CameraStamp &entry = g_cameraStream[(g_cameraStreamCount - 1u - i) % 32u];
        if (pos == ~0ull || entry.stamp <= pos)
        {
            out = entry.camera;
            return out.valid;
        }
    }
    return false;
}


GSPresentationRequest GS::buildPresentationRequestUnlocked() const
{
    GSPresentationRequest request{};
    if (!m_privRegs)
        return request;
    request.pmode = m_privRegs->pmode;
    request.smode2 = m_privRegs->smode2;
    request.dispfb1 = m_privRegs->dispfb1;
    request.display1 = m_privRegs->display1;
    request.dispfb2 = m_privRegs->dispfb2;
    request.display2 = m_privRegs->display2;
    request.bgcolor = m_privRegs->bgcolor;
    request.vsyncTick = m_privRegs->vsyncTick.load(std::memory_order_acquire);
    // Flicker filter: games show the frame on both circuits a line apart,
    // blended (a vertical blur against interlace flicker on CRTs). With the
    // filter off only the taller read is shown.
    if (!g_gsFlickerFilter.load(std::memory_order_relaxed) && (request.pmode & 3u) == 3u &&
        (request.dispfb1 & 0x7FFFu) == (request.dispfb2 & 0x7FFFu))
    {
        const uint32_t dh1 = static_cast<uint32_t>((request.display1 >> 44) & 0x7FFu);
        const uint32_t dh2 = static_cast<uint32_t>((request.display2 >> 44) & 0x7FFu);
        request.pmode &= ~uint64_t(dh2 >= dh1 ? 1u : 2u);
    }
    request.contextFrames[0] = m_ctx[0].frame;
    request.contextFrames[1] = m_ctx[1].frame;
    request.preferredSource = m_preferredDisplaySourceFrame;
    request.preferredDestFbp = m_preferredDisplayDestFbp;
    request.hasPreferredSource = m_hasPreferredDisplaySource;
    return request;
}

namespace
{
    // PS2X_GS_PRESENT_STATS=1: report why presents were new (diagnostics).
    const bool g_presentStats = std::getenv("PS2X_GS_PRESENT_STATS") != nullptr;

    // PS2X_GS_PRESENT_STATS: how long a VBlank holds the game thread up in
    // latchHostPresentationFrame, and how much of that is the wait for the
    // state lock, which the GS frontend holds for runs of packets.
    class LatchTimer
    {
    public:
        LatchTimer()
        {
            if (g_presentStats)
                m_start = m_locked = Clock::now();
        }
        void locked()
        {
            if (g_presentStats)
                m_locked = Clock::now();
        }
        ~LatchTimer()
        {
            if (!g_presentStats)
                return;
            static std::vector<float> s_wait, s_all; // one thread latches
            s_wait.push_back(std::chrono::duration<float, std::micro>(m_locked - m_start).count());
            s_all.push_back(std::chrono::duration<float, std::micro>(Clock::now() - m_start).count());
            if (s_all.size() < 600u)
                return;
            std::fprintf(stderr, "[gs:latch] 600 latches, us:");
            for (std::vector<float> *times : {&s_wait, &s_all})
            {
                std::sort(times->begin(), times->end());
                double sum = 0.0;
                for (const float time : *times)
                    sum += time;
                std::fprintf(stderr, " %s mean %.0f p90 %.0f p99 %.0f max %.0f", times == &s_wait ? "lock" : "| all",
                             sum / times->size(), (*times)[times->size() * 9u / 10u],
                             (*times)[times->size() * 99u / 100u], times->back());
                times->clear();
            }
            std::fprintf(stderr, "\n");
        }

    private:
        using Clock = std::chrono::steady_clock;
        Clock::time_point m_start, m_locked;
    };

    // What the compose reads: a change here is a new picture even without a
    // write into the displayed buffers (vsyncTick and the context frames are
    // left out; the context-frame fallback is handled by the caller).
    bool sameDisplaySetup(const GSPresentationRequest &a, const GSPresentationRequest &b)
    {
        if (a.pmode != b.pmode || a.smode2 != b.smode2 || a.dispfb1 != b.dispfb1 || a.display1 != b.display1 ||
            a.dispfb2 != b.dispfb2 || a.display2 != b.display2 || a.bgcolor != b.bgcolor ||
            a.hasPreferredSource != b.hasPreferredSource)
            return false;
        return !a.hasPreferredSource ||
               (a.preferredSource.fbp == b.preferredSource.fbp && a.preferredSource.fbw == b.preferredSource.fbw &&
                a.preferredSource.psm == b.preferredSource.psm && a.preferredDestFbp == b.preferredDestFbp);
    }

    constexpr uint32_t kLocalMemoryBlocks = 16384u; // 4 MiB of 256-byte blocks
    constexpr uint32_t kBlocksPerPage = 32u;

    // Local-memory blocks [begin, end) covering rows y0..y1 of a buffer: whole
    // page rows, so it over-covers (a false hit only costs a recompose).
    void bufferBlockRange(uint32_t baseBlock, uint32_t bufferWidth, uint8_t psm, uint32_t y0, uint32_t y1,
                          uint32_t &begin, uint32_t &end)
    {
        uint32_t pageW = 64u, pageH = 32u;
        switch (psm)
        {
        case 0x02u: case 0x0Au: case 0x32u: case 0x3Au: // CT16, CT16S, Z16, Z16S
            pageH = 64u;
            break;
        case 0x13u: // T8
            pageW = 128u;
            pageH = 64u;
            break;
        case 0x14u: // T4
            pageW = 128u;
            pageH = 128u;
            break;
        default: // 32-bit layouts (CT32/24, Z32/24, T8H, T4HL/HH) and anything unknown
            break;
        }
        const uint32_t pagesPerRow = std::max(1u, (std::max(bufferWidth, 1u) * 64u + pageW - 1u) / pageW);
        if (y1 < y0)
            std::swap(y0, y1);
        begin = baseBlock + (y0 / pageH) * pagesPerRow * kBlocksPerPage;
        end = baseBlock + (y1 / pageH + 1u) * pagesPerRow * kBlocksPerPage;
    }

    bool blockRangesOverlap(uint32_t aBegin, uint32_t aEnd, uint32_t bBegin, uint32_t bEnd)
    {
        return aBegin < bEnd && bBegin < aEnd;
    }
}

void GS::setDisplayRangesUnlocked(const GSPresentationRequest &request)
{
    m_displayRangeCount = 0u;
    auto add = [&](uint32_t baseBlock, uint32_t bufferWidth, uint8_t psm, uint32_t y0, uint32_t y1)
    {
        BlockRange range;
        bufferBlockRange(baseBlock, bufferWidth, psm, y0, y1, range.begin, range.end);
        m_displayRanges[m_displayRangeCount++] = range;
    };
    uint32_t tallest = 0u;
    for (int circuit = 0; circuit < 2; ++circuit)
    {
        if ((request.pmode & (1u << circuit)) == 0u)
            continue;
        const uint64_t dispfb = circuit == 0 ? request.dispfb1 : request.dispfb2;
        const uint64_t display = circuit == 0 ? request.display1 : request.display2;
        const uint32_t fbp = static_cast<uint32_t>(dispfb & 0x1FFu);
        const uint32_t fbw = static_cast<uint32_t>((dispfb >> 9) & 0x3Fu);
        const uint8_t psm = static_cast<uint8_t>((dispfb >> 15) & 0x1Fu);
        const uint32_t dby = static_cast<uint32_t>((dispfb >> 43) & 0x7FFu);
        const uint32_t dh = static_cast<uint32_t>((display >> 44) & 0x7FFu); // display lines - 1: >= buffer rows
        tallest = std::max(tallest, dh);
        add(fbp * kBlocksPerPage, fbw, psm, dby, dby + dh);
    }
    if (request.hasPreferredSource)
        add(request.preferredSource.fbp, request.preferredSource.fbw, request.preferredSource.psm, 0u,
            std::max(tallest, 511u));
    m_displayRangesChanged = true;
}

bool GS::rangeHitsDisplay(uint32_t baseBlock, uint32_t bufferWidth, uint8_t psm, uint32_t y0, uint32_t y1) const
{
    uint32_t begin = 0u, end = 0u;
    bufferBlockRange(baseBlock, bufferWidth, psm, y0, y1, begin, end);
    // Not wrapped at the end of local memory: scissors routinely reach a row
    // past the buffer (LCS draws its scene at page 384 with a 513-row scissor,
    // which would wrap onto the display buffer at block 0 on every draw), and
    // real draws do not run off the end of memory.
    end = std::min(end, kLocalMemoryBlocks);
    for (uint32_t i = 0; i < m_displayRangeCount; ++i)
        if (blockRangesOverlap(begin, end, m_displayRanges[i].begin, std::min(m_displayRanges[i].end, kLocalMemoryBlocks)))
            return true;
    return false;
}

void GS::refreshDrawHitsDisplay()
{
    const GSContext &ctx = m_drawBatch.state.context;
    bool hit = false;
    if (ctx.frame.fbmsk != 0xFFFFFFFFu)
        hit = rangeHitsDisplay(ctx.frame.fbp * kBlocksPerPage, ctx.frame.fbw, ctx.frame.psm, ctx.scissor.y0,
                               ctx.scissor.y1);
    if (!hit && !ctx.zbuf.zmask)
        hit = rangeHitsDisplay(ctx.zbuf.zbp * kBlocksPerPage, ctx.frame.fbw, ctx.zbuf.psm, ctx.scissor.y0,
                               ctx.scissor.y1);
    m_drawHitsDisplay = hit;
    m_displayRangesChanged = false;
}

void GS::noteTransferWrite()
{
    // Host-to-local (0) and local-to-local (2) write local memory.
    if (m_trxdir != 0u && m_trxdir != 2u)
        return;
    if (m_displayWritten || m_trxreg.rrh == 0u)
        return;
    if (rangeHitsDisplay(m_bitbltbuf.dbp, m_bitbltbuf.dbw, m_bitbltbuf.dpsm, m_trxpos.dsay,
                         static_cast<uint32_t>(m_trxpos.dsay) + m_trxreg.rrh - 1u))
    {
        m_displayWritten = true;
        if (g_presentStats)
            std::snprintf(m_displayWrittenBy, sizeof(m_displayWrittenBy), "transfer dir=%u dbp=%u dbw=%u dpsm=%x y %u+%u",
                      m_trxdir, m_bitbltbuf.dbp, unsigned(m_bitbltbuf.dbw), unsigned(m_bitbltbuf.dpsm),
                      unsigned(m_trxpos.dsay), unsigned(m_trxreg.rrh));
    }
}

namespace
{
    std::mutex g_frameBufferPoolMutex;
    std::vector<std::vector<uint8_t>> g_frameBufferPool;
}

void gsRecycleFrameBuffer(std::vector<uint8_t> &&buffer)
{
    if (buffer.capacity() < (64u << 10))
        return; // small ones are cheap to allocate
    std::lock_guard<std::mutex> lock(g_frameBufferPoolMutex);
    if (g_frameBufferPool.size() < 4u)
    {
        buffer.clear();
        g_frameBufferPool.push_back(std::move(buffer));
    }
}

std::vector<uint8_t> gsTakeFrameBuffer()
{
    std::lock_guard<std::mutex> lock(g_frameBufferPoolMutex);
    if (g_frameBufferPool.empty())
        return {};
    std::vector<uint8_t> buffer = std::move(g_frameBufferPool.back());
    g_frameBufferPool.pop_back();
    return buffer;
}

void GS::latchHostPresentationFrame()
{
    GSPresentationRequest request{};
    const uint64_t inputSeq = m_gsInputSeq;
    bool repeat = false;
    LatchTimer timer;
    {
        std::lock_guard<Ps2SpinLock> lock(m_stateMutex);
        timer.locked();
        if (m_privRegs && gsCaptureActive(m_backend.get(), m_localMemoryStorage != nullptr))
            gsCaptureRecord(3u, m_privRegs, sizeof(GSRegisters));
        if (!m_backend || !m_privRegs)
        {
            std::lock_guard<std::mutex> presentationLock(m_presentationMutex);
            m_hostPresentationFrame.clear();
            m_hostPresentationGlTexture = 0u;
            m_hasHostPresentationFrame = false;
            m_hostPresentationWidth = m_hostPresentationHeight = 0u;
            return;
        }
        // Nothing has been fed to the GS since the last latch: this present is
        // a repeat of the picture already latched (the game renders at ~30 Hz
        // and presents at 60 Hz, so half of the presents are repeats). Skip
        // the recompose; the host keeps drawing the texture it already has (or
        // is handed no frame, which it treats the same way). The backend may
        // still have a newer finished frame for it, though (below).
        repeat = inputSeq == m_hostPresentationInputSeq;
        // GS input is not enough either: drawing the next picture often spans
        // a VBlank (slow or few cores), and then the game is drawing into the
        // hidden buffer while the displayed one is unchanged. Recompose only
        // when the display setup changed or something wrote into a displayed
        // buffer; at least every 30 presents regardless, as a safety net.
        // PS2X_GS_PRESENT_ON_ANY_INPUT=1 restores the plain input test.
        static const bool s_anyInput = []()
        {
            const char *env = std::getenv("PS2X_GS_PRESENT_ON_ANY_INPUT");
            return env != nullptr && std::atoi(env) != 0;
        }();
        if (!repeat && !s_anyInput && m_hasLatchedRequest && !m_displayWritten && m_presentsSinceNew < 30u &&
            m_hasHostPresentationFrame &&
            // The CPU compose substitutes a context (draw) buffer for a black
            // display at block 0: every draw may then change the picture.
            (m_hostPresentationUsedPreferred || m_hostPresentationSourceFbp == m_hostPresentationDisplayFbp))
        {
            const GSPresentationRequest next = buildPresentationRequestUnlocked();
            repeat = sameDisplaySetup(next, m_latchedRequest);
        }
        if (g_presentStats)
        {
            static uint32_t s_latches = 0, s_noInput = 0, s_written = 0, s_setup = 0, s_safety = 0, s_other = 0,
                            s_repeatTest = 0;
            ++s_latches;
            if (inputSeq == m_hostPresentationInputSeq)
                ++s_noInput;
            else if (repeat)
                ++s_repeatTest;
            else if (!m_hasLatchedRequest || !m_hasHostPresentationFrame ||
                     !(m_hostPresentationUsedPreferred || m_hostPresentationSourceFbp == m_hostPresentationDisplayFbp))
                ++s_other;
            else if (m_displayWritten)
                ++s_written;
            else if (m_presentsSinceNew >= 30u)
                ++s_safety;
            else
                ++s_setup;
            if (!repeat && m_displayWritten)
            {
                static uint32_t s_shown = 0;
                if (s_shown < 12u)
                {
                    ++s_shown;
                    std::fprintf(stderr, "[gs:present] written by %s; ranges:", m_displayWrittenBy);
                    for (uint32_t i = 0; i < m_displayRangeCount; ++i)
                        std::fprintf(stderr, " [%u,%u)", m_displayRanges[i].begin, m_displayRanges[i].end);
                    std::fprintf(stderr, " dispfb1=%llx dispfb2=%llx pmode=%llx pref=%d/%u->%u\n",
                                 (unsigned long long)m_privRegs->dispfb1, (unsigned long long)m_privRegs->dispfb2,
                                 (unsigned long long)m_privRegs->pmode, m_hasPreferredDisplaySource ? 1 : 0,
                                 m_preferredDisplaySourceFrame.fbp, m_preferredDisplayDestFbp);
                }
            }
            if (s_latches % 300u == 0u)
                std::fprintf(stderr,
                             "[gs:present] 300 latches: no input %u, repeat by display test %u, new: written %u, "
                             "setup %u, safety %u, other %u\n",
                             s_noInput, s_repeatTest, s_written, s_setup, s_safety, s_other);
            if (s_latches % 300u == 0u)
                s_noInput = s_written = s_setup = s_safety = s_other = s_repeatTest = 0;
        }
        if (repeat)
            ++m_presentsSinceNew;
        else
        {
            request = buildPresentationRequestUnlocked();
            m_latchedRequest = request;
            m_hasLatchedRequest = true;
            m_presentsSinceNew = 0u;
            m_displayWritten = false;
            setDisplayRangesUnlocked(request);
            ps2InterpEvent('L');
            if (m_hasDisplayCamera)
            {
                // The camera paired with the picture at the display copy.
                request.camera = m_displayCamera;
                request.hasCamera = true;
            }
            else if (g_gsCameraSampler)
                request.hasCamera = g_gsCameraSampler(request.camera);
        }
    }

    PresentationFrame frame{};
    {
        std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
        if (repeat)
        {
            // The queued present of the last picture (and its asynchronous
            // readback) finish after the call that queued them returned; pick
            // that frame up now rather than when the next picture arrives.
            if (!m_backend || !m_backend->PollPresentation(frame))
                return;
        }
        else if (m_backend)
        {
            m_backend->Flush();
            m_backend->Sync(GSSyncReason::Presentation);
            frame = m_backend->Present(request);
        }
    }
    if (frame.unchanged)
    {
        // The backend has nothing newer than what was latched: keep it.
        m_hostPresentationInputSeq = inputSeq;
        return;
    }

    const bool hasFrame = static_cast<bool>(frame);
    m_hostPresentationInputSeq = inputSeq;
    if (hasFrame)
        ++m_hostPresentationFrameId;
    const uint32_t displayFbp = frame.displayFbp;
    const uint32_t sourceFbp = frame.sourceFbp;
    const uint32_t width = frame.width;
    const uint32_t height = frame.height;
    const uint32_t rowPixels = frame.rowPixels;
    const bool usedPreferred = frame.usedPreferred;
    {
        std::lock_guard<std::mutex> presentationLock(m_presentationMutex);
        gsRecycleFrameBuffer(std::move(m_hostPresentationFrame));
        m_hostPresentationFrame = std::move(frame.pixels);
        m_hostPresentationGlTexture = frame.glTexture;
        m_hostPresentationGlFence = frame.glFence;
        m_hostPresentationBetween = frame.between;
        std::copy(std::begin(frame.glBetween), std::end(frame.glBetween), m_hostPresentationGlBetween);
        m_hostPresentationFresh = frame.fresh;
        m_hostPresentationBetweenTimes = frame.betweenTimes;
        m_hostPresentationGlDepth = frame.glDepth;
        m_hostPresentationGlMask = frame.glMask;
        m_hostPresentationGlScene = frame.glScene;
        m_hostPresentationGlFull = frame.glFull;
        m_hostPresentationVsyncTick = frame.vsyncTick;
        m_hostPresentationHasCamera = frame.hasCamera;
        m_hostPresentationCamera = frame.camera;
        m_hostPresentationGlWidth = frame.glWidth;
        m_hostPresentationGlHeight = frame.glHeight;
        m_hostPresentationWidth = width;
        m_hostPresentationHeight = height;
        m_hostPresentationRowPixels = rowPixels;
        m_hostPresentationDisplayFbp = displayFbp;
        m_hostPresentationSourceFbp = sourceFbp;
        m_hostPresentationUsedPreferred = usedPreferred;
        m_hasHostPresentationFrame = hasFrame;
    }

    if (hasFrame)
    {
        std::lock_guard<Ps2SpinLock> lock(m_stateMutex);
        recordPresentDebugEventUnlocked(displayFbp, sourceFbp, width, height, usedPreferred);
    }
}

bool GS::latchedHostPicture(HostPicture &out) const
{
    std::lock_guard<std::mutex> lock(m_presentationMutex);
    if (!m_hasHostPresentationFrame || m_hostPresentationGlTexture == 0u)
        return false;
    out.glTexture = m_hostPresentationGlTexture;
    out.glWidth = m_hostPresentationGlWidth;
    out.glHeight = m_hostPresentationGlHeight;
    out.width = m_hostPresentationWidth;
    out.height = m_hostPresentationHeight;
    out.glFence = m_hostPresentationGlFence;
    out.glDepth = m_hostPresentationGlDepth;
    out.glMask = m_hostPresentationGlMask;
    out.glScene = m_hostPresentationGlScene;
    out.glFull = m_hostPresentationGlFull;
    out.vsyncTick = m_hostPresentationVsyncTick;
    out.frameId = m_hostPresentationFrameId.load(std::memory_order_relaxed);
    out.hasCamera = m_hostPresentationHasCamera;
    out.camera = m_hostPresentationCamera;
    out.between = m_hostPresentationBetween;
    std::copy(std::begin(m_hostPresentationGlBetween), std::end(m_hostPresentationGlBetween), out.glBetween);
    out.fresh = m_hostPresentationFresh;
    out.betweenTimes = m_hostPresentationBetweenTimes;
    return true;
}

uint32_t GS::latchedHostPresentationGlTexture(uint32_t &outWidth, uint32_t &outHeight, uint32_t &outUsedWidth,
                                              uint32_t &outUsedHeight) const
{
    std::lock_guard<std::mutex> lock(m_presentationMutex);
    if (!m_hasHostPresentationFrame || m_hostPresentationGlTexture == 0u)
    {
        outWidth = outHeight = outUsedWidth = outUsedHeight = 0u;
        return 0u;
    }
    outWidth = m_hostPresentationGlWidth;
    outHeight = m_hostPresentationGlHeight;
    outUsedWidth = std::min(m_hostPresentationWidth, m_hostPresentationGlWidth);
    outUsedHeight = std::min(m_hostPresentationHeight, m_hostPresentationGlHeight);
    if (outUsedWidth == 0u || outUsedHeight == 0u)
    {
        outUsedWidth = outWidth;
        outUsedHeight = outHeight;
    }
    return m_hostPresentationGlTexture;
}

void GS::requestSynthesis(double displayTime)
{
    if (m_backend)
        m_backend->RequestSynthesis(displayTime);
}

bool GS::latestSynthesis(uint32_t &texture, uint32_t &width, uint32_t &height, uint64_t &seq)
{
    return m_backend && m_backend->LatestSynthesis(texture, width, height, seq);
}

bool GS::latestSynthesisPixels(std::vector<uint8_t> &pixels)
{
    return m_backend && m_backend->LatestSynthesisPixels(pixels);
}

uint32_t GS::synthesizeFrame(float phase, uint32_t &outWidth, uint32_t &outHeight)
{
    outWidth = 0;
    outHeight = 0;
    if (!m_backend)
        return 0u;
    return m_backend->SynthesizeFrame(phase, outWidth, outHeight);
}


bool GS::copyLatchedHostPresentationFrame(std::vector<uint8_t> &outPixels,
                                          uint32_t &outWidth,
                                          uint32_t &outHeight,
                                          uint32_t *outDisplayFbp,
                                          uint32_t *outSourceFbp,
                                          bool *outUsedPreferred,
                                          uint64_t *outFrameId)
{
    std::lock_guard<std::mutex> lock(m_presentationMutex);
    if (outFrameId)
        *outFrameId = m_hostPresentationFrameId;
    if (!m_hasHostPresentationFrame || m_hostPresentationFrame.empty())
    {
        outPixels.clear();
        outWidth = 0u;
        outHeight = 0u;
        if (outDisplayFbp)
            *outDisplayFbp = 0u;
        if (outSourceFbp)
            *outSourceFbp = 0u;
        if (outUsedPreferred)
            *outUsedPreferred = false;
        return false;
    }

    outWidth = m_hostPresentationWidth;
    outHeight = m_hostPresentationHeight;
    if (outDisplayFbp)
        *outDisplayFbp = m_hostPresentationDisplayFbp;
    if (outSourceFbp)
        *outSourceFbp = m_hostPresentationSourceFbp;
    if (outUsedPreferred)
        *outUsedPreferred = m_hostPresentationUsedPreferred;

    const size_t packedRowBytes = static_cast<size_t>(outWidth) * 4u;
    const size_t latchRowBytes =
        static_cast<size_t>(m_hostPresentationRowPixels != 0u ? m_hostPresentationRowPixels : kHostFrameWidth) * 4u;
    // Already packed at the same width: hand the latch over instead of
    // copying it. The presentation frame can be a full upscaled screen
    // (several MB at internal_scale > 1) and is consumed once per VBlank.
    if (latchRowBytes == packedRowBytes && m_hostPresentationFrame.size() == packedRowBytes * outHeight)
    {
        outPixels.swap(m_hostPresentationFrame);
        m_hostPresentationFrame.clear();
        m_hasHostPresentationFrame = false;
        m_hostPresentationWidth = m_hostPresentationHeight = 0u;
        return true;
    }
    outPixels.resize(packedRowBytes * static_cast<size_t>(outHeight));
    if (outWidth != 0u && outHeight != 0u)
    {
        const size_t sourceRowBytes = latchRowBytes;
        for (uint32_t y = 0; y < outHeight; ++y)
        {
            const size_t srcOffset = static_cast<size_t>(y) * sourceRowBytes;
            const size_t dstOffset = static_cast<size_t>(y) * packedRowBytes;
            if (srcOffset + packedRowBytes > m_hostPresentationFrame.size() ||
                dstOffset + packedRowBytes > outPixels.size())
            {
                outPixels.clear();
                outWidth = 0u;
                outHeight = 0u;
                if (outDisplayFbp)
                    *outDisplayFbp = 0u;
                if (outSourceFbp)
                    *outSourceFbp = 0u;
                if (outUsedPreferred)
                    *outUsedPreferred = false;
                return false;
            }

            std::memcpy(outPixels.data() + dstOffset,
                        m_hostPresentationFrame.data() + srcOffset,
                        packedRowBytes);
        }
    }
    return true;
}


void GS::processGIFPacket(const uint8_t *data, uint32_t sizeBytes)
{
    std::lock_guard<Ps2SpinLock> lock(m_stateMutex);
    const StagedDrawFlush stagedDrawFlush{*this}; // before the lock is released
    ++m_gsInputSeq;
    if (!data || sizeBytes < 16 || !m_backend)
        return;
    if (gsCaptureActive(m_backend.get(), m_localMemoryStorage != nullptr) && m_stage == &m_ownStage)
        gsCaptureRecord(1u, data, sizeBytes);

    if (tryProcessNativeImageUploadPacket(data, sizeBytes))
        return;

    PS2_IF_AGRESSIVE_LOGS({
        const uint32_t packetIndex = s_debugGifPacketCount.fetch_add(1, std::memory_order_relaxed);
        if (packetIndex < 48u)
        {
            const uint64_t tagLo = loadLE64(data);
            const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
            const uint8_t flg = static_cast<uint8_t>((tagLo >> 58) & 0x3u);
            uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;
            RUNTIME_LOG("[gs:gif] idx=" << packetIndex
                                        << " size=" << sizeBytes
                                        << " nloop=" << nloop
                                        << " flg=" << static_cast<uint32_t>(flg)
                                        << " nreg=" << nreg
                                        << " ctx0fbp=" << m_ctx[0].frame.fbp
                                        << " ctx1fbp=" << m_ctx[1].frame.fbp
                                        << std::endl);
            if (packetIndex < 8u && sizeBytes <= 288u)
            {
                std::ostringstream hex;
                for (uint32_t q = 0; q + 16u <= sizeBytes; q += 16u)
                {
                    hex << " [" << std::hex << loadLE64(data + q + 8u) << ":" << loadLE64(data + q) << "]";
                }
                RUNTIME_LOG("[gs:gif-raw] idx=" << std::dec << packetIndex << hex.str() << std::endl);
            }
        }
    });

    uint32_t offset = 0;
    while (offset + 16 <= sizeBytes)
    {
        uint64_t tagLo = loadLE64(data + offset);
        uint64_t tagHi = loadLE64(data + offset + 8);
        offset += 16;

        m_curQ = 1.0f;

        uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFF);
        uint8_t flg = static_cast<uint8_t>((tagLo >> 58) & 0x3);
        uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xF);
        if (nreg == 0)
            nreg = 16;

        recordGifTagDebugEventUnlocked(sizeBytes, nloop, flg, nreg);

        bool pre = ((tagLo >> 46) & 1) != 0;
        if (pre)
        {
            writeRegisterUnlocked(GS_REG_PRIM, (tagLo >> 47) & 0x7FF);
        }

        uint8_t regs[16];
        for (uint32_t i = 0; i < nreg; ++i)
            regs[i] = static_cast<uint8_t>((tagHi >> (i * 4)) & 0xF);

        if (flg == GIF_FMT_PACKED)
        {
            // ST RGBAQ XYZF2, one vertex per loop: ~94% of the PACKED register
            // writes in LCS gameplay (gs_capture_15636).
            bool fast = nreg == 3u && (tagHi & 0xFFFu) == 0x412u && offset + 48ull * nloop <= sizeBytes;
            PS2_IF_AGRESSIVE_LOGS({ fast = false; }); // writeRegisterPacked logs vertices
            if (fast)
            {
                offset = processPackedStRgbaqXyzf2(data, offset, nloop);
                continue;
            }
            for (uint32_t loop = 0; loop < nloop; ++loop)
            {
                for (uint32_t r = 0; r < nreg; ++r)
                {
                    if (offset + 16 > sizeBytes)
                        return;
                    uint64_t lo = loadLE64(data + offset);
                    uint64_t hi = loadLE64(data + offset + 8);
                    offset += 16;
                    writeRegisterPacked(regs[r], lo, hi);
                }
            }
        }
        else if (flg == GIF_FMT_REGLIST)
        {
            for (uint32_t loop = 0; loop < nloop; ++loop)
            {
                for (uint32_t r = 0; r < nreg; ++r)
                {
                    if (offset + 8 > sizeBytes)
                        return;
                    writeRegisterUnlocked(regs[r], loadLE64(data + offset));
                    offset += 8;
                }
            }
            if ((nloop * nreg) & 1)
                offset += 8;
        }
        else if (flg == GIF_FMT_IMAGE)
        {
            uint32_t imageBytes = nloop * 16;
            if (offset + imageBytes > sizeBytes)
                imageBytes = sizeBytes - offset;
            processImageData(data + offset, imageBytes);
            offset += imageBytes;
        }
    }
}

void GS::beginPacketRun()
{
    m_stateMutex.lock();
    m_inPacketRun = true;
}

void GS::endPacketRun()
{
    m_inPacketRun = false;
    flushStagedDraws();
    if (m_backend && m_backend->QueueFull())
        m_backendFull.store(true, std::memory_order_relaxed);
    m_stateMutex.unlock();
}

void GS::waitForBackendSpace()
{
    if (!m_backendFull.load(std::memory_order_relaxed))
        return;
    m_backend->WaitForSpace();
    m_backendFull.store(false, std::memory_order_release);
}

void GS::processStableImage(const uint8_t *data, uint32_t sizeBytes)
{
    std::lock_guard<Ps2SpinLock> lock(m_stateMutex);
    const StagedDrawFlush stagedDrawFlush{*this};
    ++m_gsInputSeq;
    if (!data || sizeBytes == 0u || !m_backend)
        return;
    if (gsCaptureActive(m_backend.get(), m_localMemoryStorage != nullptr))
    {
        const uint64_t tag[2] = {(sizeBytes / 16u) | (1ull << 15) | (static_cast<uint64_t>(GIF_FMT_IMAGE) << 58), 0u};
        gsCaptureRecord(1u, tag, sizeof(tag), data, sizeBytes);
    }
    m_curQ = 1.0f;
    recordGifTagDebugEventUnlocked(sizeBytes + 16u, sizeBytes / 16u, GIF_FMT_IMAGE, 16u);
    processImageData(data, sizeBytes, true);
}

void GS::endStableImages()
{
    std::lock_guard<Ps2SpinLock> lock(m_stateMutex);
    if (m_backend)
        m_backend->EndStableImages();
}

bool GS::processNativePackedGIFPacket(const uint8_t *data, uint32_t sizeBytes)
{
    std::lock_guard<Ps2SpinLock> lock(m_stateMutex);
    if (!data || sizeBytes < 16u || !m_backend)
        return false;

    if (!validatePackedGifPacket(data, sizeBytes))
        return false;

    const bool processed = visitPackedGifPacket(data, sizeBytes, [&](const PackedGifPacketTag &tag)
                                                {
        m_curQ = 1.0f;

        recordGifTagDebugEventUnlocked(sizeBytes, tag.nloop, GIF_FMT_PACKED, tag.nreg);

        const bool pre = ((tag.lo >> 46u) & 1u) != 0u;
        if (pre)
            writeRegisterUnlocked(GS_REG_PRIM, (tag.lo >> 47u) & 0x7FFu);

        uint32_t offset = tag.payloadOffset;
        for (uint32_t loop = 0u; loop < tag.nloop; ++loop)
        {
            for (uint32_t r = 0u; r < tag.nreg; ++r)
            {
                const uint64_t lo = loadLE64(data + offset);
                const uint64_t hi = loadLE64(data + offset + 8u);
                offset += 16u;
                writeRegisterPacked(tag.regs[r], lo, hi);
            }
        }

        return true; });

    if (!processed)
        return false;

    ++m_nativePackedGIFPacketCount;
    return true;
}

void GS::uploadImageNative(uint64_t bitbltbuf,
                           uint64_t trxpos,
                           uint64_t trxreg,
                           uint64_t trxdir,
                           const uint8_t *data,
                           uint32_t sizeBytes)
{
    std::lock_guard<Ps2SpinLock> lock(m_stateMutex);
    uploadImageNativeUnlocked(bitbltbuf, trxpos, trxreg, trxdir, data, sizeBytes);
}

// The four registers that start a transfer, in the order the games write them.
void GS::beginTransferUnlocked(uint64_t bitbltbuf, uint64_t trxpos, uint64_t trxreg, uint64_t trxdir)
{
    writeRegisterUnlocked(GS_REG_BITBLTBUF, bitbltbuf);
    writeRegisterUnlocked(GS_REG_TRXPOS, trxpos);
    writeRegisterUnlocked(GS_REG_TRXREG, trxreg);
    writeRegisterUnlocked(GS_REG_TRXDIR, trxdir);
}

void GS::uploadImageNativeUnlocked(uint64_t bitbltbuf,
                                   uint64_t trxpos,
                                   uint64_t trxreg,
                                   uint64_t trxdir,
                                   const uint8_t *data,
                                   uint32_t sizeBytes)
{
    if (!data || sizeBytes == 0 || !m_backend)
        return;

    beginTransferUnlocked(bitbltbuf, trxpos, trxreg, trxdir);
    processImageData(data, sizeBytes);
    ++m_nativeImageUploadCount;
}

bool GS::tryProcessNativeImageUploadPacket(const uint8_t *data, uint32_t sizeBytes)
{
    constexpr uint32_t kSetupRegisters = 4u;
    constexpr uint32_t kPackedAdPayloadBytes = kSetupRegisters * 16u;
    constexpr uint64_t kPackedAdDescriptor = 0x0Eull;

    if (!data || sizeBytes < 16u + kPackedAdPayloadBytes + 16u)
        return false;

    const uint64_t setupTagLo = loadLE64(data);
    const uint64_t setupTagHi = loadLE64(data + 8u);
    const uint32_t setupNloop = static_cast<uint32_t>(setupTagLo & 0x7FFFu);
    const uint8_t setupFlg = static_cast<uint8_t>((setupTagLo >> 58u) & 0x3u);
    uint32_t setupNreg = static_cast<uint32_t>((setupTagLo >> 60u) & 0xFu);
    if (setupNreg == 0u)
        setupNreg = 16u;

    if (setupNloop != kSetupRegisters ||
        setupFlg != GIF_FMT_PACKED ||
        setupNreg != 1u ||
        (setupTagHi & 0xFull) != kPackedAdDescriptor)
    {
        return false;
    }

    uint64_t regs[kSetupRegisters] = {};
    uint32_t offset = 16u;
    constexpr uint8_t expectedRegs[kSetupRegisters] = {
        GS_REG_BITBLTBUF,
        GS_REG_TRXPOS,
        GS_REG_TRXREG,
        GS_REG_TRXDIR,
    };

    for (uint32_t i = 0; i < kSetupRegisters; ++i)
    {
        regs[i] = loadLE64(data + offset);
        const uint64_t reg = loadLE64(data + offset + 8u);
        if ((reg & 0xFFu) != expectedRegs[i])
            return false;
        offset += 16u;
    }

    const uint32_t trxdirMode = static_cast<uint32_t>(regs[3] & 0x3ull);
    const uint32_t rrw = static_cast<uint32_t>(regs[2] & 0xFFFull);
    const uint32_t rrh = static_cast<uint32_t>((regs[2] >> 32u) & 0xFFFull);
    if (trxdirMode != 0u || rrw == 0u || rrh == 0u)
        return false;

    if (offset + 16u > sizeBytes)
        return false;

    const uint64_t imageTagLo = loadLE64(data + offset);
    const uint8_t imageFlg = static_cast<uint8_t>((imageTagLo >> 58u) & 0x3u);
    const uint32_t imageNloop = static_cast<uint32_t>(imageTagLo & 0x7FFFu);
    if (imageFlg != GIF_FMT_IMAGE || imageNloop == 0u)
        return false;

    offset += 16u;
    const uint64_t imageBytes64 = static_cast<uint64_t>(imageNloop) * 16ull;
    if (imageBytes64 > 0xFFFFFFFFull)
        return false;
    const uint32_t imageBytes = static_cast<uint32_t>(imageBytes64);
    if (offset == sizeBytes && ((setupTagLo | imageTagLo) & (1ull << 46)) == 0u)
    {
        // Its data comes in the next packet (processStableImage, or an IMAGE
        // tag of its own): how LCS sends all its textures.
        m_curQ = 1.0f;
        recordGifTagDebugEventUnlocked(sizeBytes, kSetupRegisters, GIF_FMT_PACKED, 1u);
        beginTransferUnlocked(regs[0], regs[1], regs[2], regs[3]);
        recordGifTagDebugEventUnlocked(sizeBytes, imageNloop, GIF_FMT_IMAGE, 16u);
        return true;
    }
    if (offset + imageBytes != sizeBytes)
        return false;

    uploadImageNativeUnlocked(regs[0], regs[1], regs[2], regs[3], data + offset, imageBytes);
    return true;
}

// Depth in sixteenths of a step. The Stories games' VU1 programs turn a corner's
// place and depth to fixed point in one go, so an XYZF2 has four bits of depth
// below the lowest the GS takes. A PS2 drops them; far away, a sign's two faces
// are a step or two apart and flicker. The GPU renderers compare the depth with
// them (the CPU rasterizer cuts to steps, as a PS2).
//
// Surfaces that lie exactly on each other (a second layer of light, some signs)
// count on equal depths: ZTST GEQUAL then shows the one drawn last. The VU1
// programs work a corner out in one step, but in two where triangles may leave the
// view, and the two round differently: the same corner comes out some sixteenths of
// a step apart, now and then also a sixteenth of a pixel, and the layer below
// shows, flickering as the camera turns. So a corner that falls that close to an
// earlier one of the picture is taken for the same and gets its place.
//
// A corner in one number: x in bits 0-15, y in 17-32 (sixteenths of a pixel), the
// depth in 34-61, so that one subtraction compares all three.
static constexpr uint64_t kCornerOne = 1ull | (1ull << 17); // a sixteenth each way
static constexpr uint64_t kCornerBias = kCornerOne | (3ull << 34);
static constexpr uint64_t kCornerRoom = 3ull | (3ull << 17) | (7ull << 34);
static const bool s_settleCorners = std::getenv("PS2X_GS_RAW_DEPTH") == nullptr; // off: a PS2's depth, for comparing

// An XYZF2's depth. Large ones (the HUD, the sky) have no use for the fraction,
// and a float no room.
__attribute__((always_inline)) static inline uint32_t cornerDepth(uint32_t word)
{
    const uint32_t depth = word & 0x0FFFFFFFu;
    return depth & (depth < (1u << 24) && s_settleCorners ? ~0u : ~15u);
}

// Returns the earlier corner within a sixteenth of a pixel and three sixteenths of a depth step, or this one.
__attribute__((always_inline)) inline uint64_t GS::settleCorner(uint64_t corner, bool on)
{
    // Slots by the pixel (one in 16 of the few that moved sideways
    // falls in the next and is missed), two to a slot: a sign's faces can be
    // hundreds of corners apart.
    const uint32_t square = static_cast<uint32_t>((corner >> 4 & 0xFFFu) | ((corner >> 21 & 0xFFFu) << 12));
    uint64_t *seen = &m_seenCorners[(square * 2654435761u >> 20) * 2u];
    const uint64_t biased = corner + kCornerBias;
    const auto same = [&](uint64_t earlier)
    {
        const uint64_t apart = biased - earlier; // 0-2, 0-2 and 0-6 when close enough
        return (apart & ~kCornerRoom) == 0u && ((apart + kCornerOne + (1ull << 34)) & ~kCornerRoom) == 0u && on;
    };
    if (same(seen[0]))
        return seen[0];
    if (same(seen[1]))
        return seen[1];
    seen[1] = seen[0];
    seen[0] = corner;
    return corner;
}

// PACKED ST, RGBAQ, XYZF2 repeated `nloop` times from `offset` (all in the
// packet): what writeRegisterPacked does for the three, without the
// per-register dispatch and with the vertex built from the values just read.
uint32_t GS::processPackedStRgbaqXyzf2(const uint8_t *data, uint32_t offset, uint32_t nloop)
{
    m_gsInputSeq += 3ull * nloop;
    m_seenCornersUsed = true;
    for (uint32_t loop = 0; loop < nloop; ++loop, offset += 48u)
    {
        // Once a strip has drawn a triangle (which has seen to the draw state),
        // the rest of the packet's vertices only add to it.
        if (m_vtxCount == 2 && m_stage->primitives != 0u && m_prim.type == GS_PRIM_TRISTRIP && m_stage->vertexCount == 3u &&
            m_vtxStagedAt[0] >= 0 && m_vtxStagedAt[1] >= 0 && !m_drawStateDirty && m_debugHistoryPaused &&
            halfFieldOffsetActive() == m_drawHalfField)
        {
            stageStripVertices(data + offset, nloop - loop);
            return offset + 48u * (nloop - loop);
        }
        const uint8_t *qw = data + offset;
        const uint64_t stLo = loadLE64(qw), stHi = loadLE64(qw + 8);
        const uint64_t colorLo = loadLE64(qw + 16), colorHi = loadLE64(qw + 24);
        const uint64_t xyzLo = loadLE64(qw + 32), xyzHi = loadLE64(qw + 40);
        const uint32_t sBits = static_cast<uint32_t>(stLo), tBits = static_cast<uint32_t>(stLo >> 32);
        const uint32_t qBits = static_cast<uint32_t>(stHi);
        float s, t, q;
        std::memcpy(&s, &sBits, 4);
        std::memcpy(&t, &tBits, 4);
        std::memcpy(&q, &qBits, 4);
        if (q == 0.0f)
            q = 1.0f;
        m_curS = s;
        m_curT = t;
        m_curQ = q;
        const uint8_t r = static_cast<uint8_t>(colorLo & 0xFF), g = static_cast<uint8_t>((colorLo >> 32) & 0xFF);
        const uint8_t b = static_cast<uint8_t>(colorHi & 0xFF), a = static_cast<uint8_t>((colorHi >> 32) & 0xFF);
        setCurrentColor(static_cast<uint32_t>(r) | (static_cast<uint32_t>(g) << 8) | (static_cast<uint32_t>(b) << 16) |
                        (static_cast<uint32_t>(a) << 24));
        const uint64_t corner = settleCorner((xyzLo & 0xFFFFu) | ((xyzLo >> 32 & 0xFFFFu) << 17) | (static_cast<uint64_t>(cornerDepth(static_cast<uint32_t>(xyzHi))) << 34), s_settleCorners);
        const uint16_t x = static_cast<uint16_t>(corner);
        const uint16_t y = static_cast<uint16_t>(corner >> 17);
        const double z = static_cast<double>(static_cast<uint32_t>(corner >> 34)) / 16.0;
        const uint8_t f = static_cast<uint8_t>((xyzHi >> 36) & 0xFF);
        const bool adk = ((xyzHi >> 47) & 1) != 0;
        storeQueuedVertex(m_vtxQueue[m_vtxCount % kMaxVerts], static_cast<float>(x) / 16.0f, static_cast<float>(y) / 16.0f,
                          z, r, g, b, a, q, s, t, m_curU, m_curV, f);
        vertexKick(!adk);
    }
    return offset;
}

// The vertices of a triangle strip that is under way, straight to where
// flushStagedDraws takes them: what storeQueuedVertex and vertexKick do for each,
// without the queue. Moving a strip's last two vertices along it was a third of
// the frontend's work in LCS.
void GS::stageStripVertices(const uint8_t *qw, uint32_t count)
{
    const bool settle = s_settleCorners;
    const __m128d sixteenthStep = _mm_set1_pd(1.0 / 16.0);
    const __m128 sixteenth = _mm_set1_ps(1.0f / 16.0f), one = _mm_set1_ps(1.0f), none = _mm_setzero_ps();
    const __m128 onlyQ = _mm_castsi128_ps(_mm_setr_epi32(0, -1, 0, 0));
    const __m128i colorBytes = _mm_setr_epi8(0, 4, 8, 12, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);
    const uint64_t uv = static_cast<uint64_t>(m_curU) | (static_cast<uint64_t>(m_curV) << 16);
    uint32_t a = static_cast<uint32_t>(m_vtxStagedAt[0]), b = static_cast<uint32_t>(m_vtxStagedAt[1]);
    uint32_t corners = m_stage->corners, primitives = m_stage->primitives;
    for (uint32_t i = 0; i < count; ++i, qw += 48u)
    {
        if (corners == kStagedVertices || primitives == kStagedVertices)
        {
            GSVertex last[2];
            gsCopyVertex(last[0], m_stage->vertices[a]);
            gsCopyVertex(last[1], m_stage->vertices[b]);
            m_stage->corners = corners;
            m_stage->primitives = primitives;
            flushStagedDraws();
            gsCopyVertex(m_stage->vertices[0], last[0]);
            gsCopyVertex(m_stage->vertices[1], last[1]);
            a = 0u;
            b = 1u;
            corners = 2u;
            primitives = 0u;
        }
        const __m128 stq = _mm_loadu_ps(reinterpret_cast<const float *>(qw));
        const __m128i color = _mm_loadu_si128(reinterpret_cast<const __m128i *>(qw + 16));
        const __m128i xyzf = _mm_loadu_si128(reinterpret_cast<const __m128i *>(qw + 32));
        const uint32_t high = static_cast<uint32_t>(_mm_extract_epi32(xyzf, 3));

        const uint64_t place = static_cast<uint64_t>(_mm_cvtsi128_si64(xyzf));
        const uint64_t depth = cornerDepth(static_cast<uint32_t>(_mm_extract_epi32(xyzf, 2)));
        const uint64_t corner = settleCorner((place & 0xFFFFu) | ((place >> 32 & 0xFFFFu) << 17) | (depth << 34), settle);
        const __m128i settled = _mm_cvtsi64_si128(static_cast<long long>((corner & 0xFFFFu) | ((corner >> 17 & 0xFFFFu) << 32)));
        const __m128 xy = _mm_mul_ps(_mm_cvtepi32_ps(settled), sixteenth);
        const __m128i z = _mm_cvtsi32_si128(static_cast<int>(corner >> 34));
        __m128 middle = _mm_shuffle_ps(stq, stq, _MM_SHUFFLE(1, 0, 2, 3)); // -, q, s, t
        middle = _mm_blendv_ps(middle, one, _mm_and_ps(_mm_cmpeq_ps(middle, none), onlyQ));
        const uint64_t tail = uv | (static_cast<uint64_t>((high >> 4) & 0xFFu) << 32);

        auto *to = reinterpret_cast<unsigned char *>(&m_stage->vertices[corners]); // as storeQueuedVertex
        _mm_storeu_si128(reinterpret_cast<__m128i *>(to),
                         _mm_unpacklo_epi64(_mm_castps_si128(xy), _mm_castpd_si128(_mm_mul_pd(_mm_cvtepi32_pd(z), sixteenthStep))));
        _mm_storeu_si128(reinterpret_cast<__m128i *>(to + 16),
                         _mm_blend_epi16(_mm_castps_si128(middle), _mm_shuffle_epi8(color, colorBytes), 0x03));
        std::memcpy(to + 32, &tail, 8);

        // Written either way; kept unless XYZF2's ADC bit says not to draw.
        uint16_t *indices = &m_stage->indices[primitives * 3u];
        indices[0] = static_cast<uint16_t>(a);
        indices[1] = static_cast<uint16_t>(b);
        indices[2] = static_cast<uint16_t>(corners);
        primitives += ((high >> 15) & 1u) ^ 1u;
        a = b;
        b = corners++;
    }
    const GSVertex &last = m_stage->vertices[b];
    m_curS = last.s;
    m_curT = last.t;
    m_curQ = last.q;
    std::memcpy(&m_curR, &last.r, 4); // setCurrentColor
    m_vtxIndex += static_cast<int>(count);
    gsCopyVertex(m_vtxQueue[0], m_stage->vertices[a]);
    gsCopyVertex(m_vtxQueue[1], last);
    // Nothing drawn since a flush above: nothing staged, the queue has the two.
    m_stage->primitives = primitives;
    m_stage->corners = primitives != 0u ? corners : 0u;
    m_vtxStagedAt[0] = primitives != 0u ? static_cast<int16_t>(a) : int16_t{-1};
    m_vtxStagedAt[1] = primitives != 0u ? static_cast<int16_t>(b) : int16_t{-1};
}

// RGBAQ's colour, stored as one 32-bit write: the vertex that follows reads the
// four bytes with one load (storeQueuedVertex), which waited for four byte
// stores to reach the cache when they were written one by one.
void GS::setCurrentColor(uint32_t rgba)
{
    std::memcpy(&m_curR, &rgba, 4);
}

void GS::writeRegisterPacked(uint8_t regDesc, uint64_t lo, uint64_t hi)
{
    ++m_gsInputSeq;
    switch (regDesc)
    {
    case 0x00:
        writeRegisterUnlocked(GS_REG_PRIM, lo & 0x7FF);
        break;
    case 0x01:
        setCurrentColor(static_cast<uint32_t>(lo & 0xFF) | (static_cast<uint32_t>((lo >> 32) & 0xFF) << 8) |
                        (static_cast<uint32_t>(hi & 0xFF) << 16) | (static_cast<uint32_t>((hi >> 32) & 0xFF) << 24));
        break;
    case 0x02:
    {
        uint32_t sBits = static_cast<uint32_t>(lo & 0xFFFFFFFF);
        uint32_t tBits = static_cast<uint32_t>((lo >> 32) & 0xFFFFFFFF);
        uint32_t qBits = static_cast<uint32_t>(hi & 0xFFFFFFFF);
        std::memcpy(&m_curS, &sBits, 4);
        std::memcpy(&m_curT, &tBits, 4);
        std::memcpy(&m_curQ, &qBits, 4);
        if (m_curQ == 0.0f)
            m_curQ = 1.0f;
        break;
    }
    case 0x03:
        m_curU = static_cast<uint16_t>(lo & 0x3FFFu);
        m_curV = static_cast<uint16_t>((lo >> 32) & 0x3FFFu);
        break;
    case 0x04:
    {
        uint16_t x = static_cast<uint16_t>(lo & 0xFFFF);
        uint16_t y = static_cast<uint16_t>((lo >> 32) & 0xFFFF);
        uint32_t z = static_cast<uint32_t>((hi >> 4) & 0xFFFFFF);
        uint8_t f = static_cast<uint8_t>((hi >> 36) & 0xFF);
        bool adk = ((hi >> 47) & 1) != 0;
        PS2_IF_AGRESSIVE_LOGS({
            const uint32_t debugIndex = s_debugGsPackedVertexCount.fetch_add(1, std::memory_order_relaxed);
            if (debugIndex < 64u)
            {
                RUNTIME_LOG("[gs:packed-xyzf] idx=" << debugIndex
                                                    << " x=" << x
                                                    << " y=" << y
                                                    << " z=0x" << std::hex << z
                                                    << std::dec
                                                    << " fog=" << static_cast<uint32_t>(f)
                                                    << " kick=" << static_cast<uint32_t>(!adk ? 1u : 0u)
                                                    << " prim=" << static_cast<uint32_t>(m_prim.type)
                                                    << std::endl);
            }
        });
        storeQueuedVertex(m_vtxQueue[m_vtxCount % kMaxVerts],
                          static_cast<float>(x) / 16.0f,
                          static_cast<float>(y) / 16.0f,
                          static_cast<float>(z),
                          m_curR, m_curG, m_curB, m_curA, m_curQ, m_curS, m_curT, m_curU, m_curV,
                          f);
        vertexKick(!adk);
        break;
    }
    case 0x05:
    {
        uint16_t x = static_cast<uint16_t>(lo & 0xFFFF);
        uint16_t y = static_cast<uint16_t>((lo >> 32) & 0xFFFF);
        uint32_t z = static_cast<uint32_t>(hi & 0xFFFFFFFF);
        bool adk = ((hi >> 47) & 1) != 0;
        PS2_IF_AGRESSIVE_LOGS({
            const uint32_t debugIndex = s_debugGsPackedVertexCount.fetch_add(1, std::memory_order_relaxed);
            if (debugIndex < 64u)
            {
                RUNTIME_LOG("[gs:packed-xyz] idx=" << debugIndex
                                                   << " x=" << x
                                                   << " y=" << y
                                                   << " z=0x" << std::hex << z
                                                   << std::dec
                                                   << " kick=" << static_cast<uint32_t>(!adk ? 1u : 0u)
                                                   << " prim=" << static_cast<uint32_t>(m_prim.type)
                                                   << std::endl);
            }
        });
        storeQueuedVertex(m_vtxQueue[m_vtxCount % kMaxVerts],
                          static_cast<float>(x) / 16.0f,
                          static_cast<float>(y) / 16.0f,
                          static_cast<float>(z),
                          m_curR, m_curG, m_curB, m_curA, m_curQ, m_curS, m_curT, m_curU, m_curV,
                          m_curFog);
        vertexKick(!adk);
        break;
    }
    case 0x0A:
        m_curFog = static_cast<uint8_t>((hi >> 36) & 0xFF);
        break;
    case 0x0C:
    {
        PS2_IF_AGRESSIVE_LOGS({
            const uint32_t debugIndex = s_debugGsPackedVertexCount.fetch_add(1, std::memory_order_relaxed);
            if (debugIndex < 64u)
            {
                RUNTIME_LOG("[gs:packed-xyzf3] idx=" << debugIndex
                                                     << " x=" << static_cast<uint32_t>(lo & 0xFFFFu)
                                                     << " y=" << static_cast<uint32_t>((lo >> 32) & 0xFFFFu)
                                                     << " kick=0"
                                                     << " prim=" << static_cast<uint32_t>(m_prim.type)
                                                     << std::endl);
            }
        });
        storeQueuedVertex(m_vtxQueue[m_vtxCount % kMaxVerts],
                          static_cast<float>(lo & 0xFFFF) / 16.0f,
                          static_cast<float>((lo >> 32) & 0xFFFF) / 16.0f,
                          static_cast<float>((hi >> 4) & 0xFFFFFF),
                          m_curR, m_curG, m_curB, m_curA, m_curQ, m_curS, m_curT, m_curU, m_curV,
                          static_cast<uint8_t>((hi >> 36) & 0xFF));
        vertexKick(false);
        break;
    }
    case 0x0D:
    {
        PS2_IF_AGRESSIVE_LOGS({
            const uint32_t debugIndex = s_debugGsPackedVertexCount.fetch_add(1, std::memory_order_relaxed);
            if (debugIndex < 64u)
            {
                RUNTIME_LOG("[gs:packed-xyz3] idx=" << debugIndex
                                                    << " x=" << static_cast<uint32_t>(lo & 0xFFFFu)
                                                    << " y=" << static_cast<uint32_t>((lo >> 32) & 0xFFFFu)
                                                    << " kick=0"
                                                    << " prim=" << static_cast<uint32_t>(m_prim.type)
                                                    << std::endl);
            }
        });
        storeQueuedVertex(m_vtxQueue[m_vtxCount % kMaxVerts],
                          static_cast<float>(lo & 0xFFFF) / 16.0f,
                          static_cast<float>((lo >> 32) & 0xFFFF) / 16.0f,
                          static_cast<float>(hi & 0xFFFFFFFF),
                          m_curR, m_curG, m_curB, m_curA, m_curQ, m_curS, m_curT, m_curU, m_curV,
                          m_curFog);
        vertexKick(false);
        break;
    }
    case 0x0E:
    {
        uint8_t addr = static_cast<uint8_t>(hi & 0xFF);
        writeRegisterUnlocked(addr, lo);
        break;
    }
    case 0x0F:
        break;
    default:
        writeRegisterUnlocked(regDesc, lo);
        break;
    }
}

void GS::writeRegister(uint8_t regAddr, uint64_t value)
{
    std::lock_guard<Ps2SpinLock> lock(m_stateMutex);
    const StagedDrawFlush stagedDrawFlush{*this}; // before the lock is released
    ++m_gsInputSeq;
    if (gsCaptureActive(m_backend.get(), m_localMemoryStorage != nullptr))
        gsCaptureRecord(2u, &regAddr, 1u, &value, 8u);
    writeRegisterUnlocked(regAddr, value);
}

// PS2X aggressive logs only. Not in writeRegisterUnlocked: the streams made each
// call of it set up most of a kilobyte of stack.
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline, cold))
#endif
void GS::logRegisterWrite(uint8_t regAddr, uint64_t value)
{
    const bool interestingReg =
        regAddr == GS_REG_PRIM ||
        regAddr == GS_REG_RGBAQ ||
        regAddr == GS_REG_ST ||
        regAddr == GS_REG_UV ||
        regAddr == GS_REG_XYZ2 ||
        regAddr == GS_REG_XYZ3 ||
        regAddr == GS_REG_XYZF2 ||
        regAddr == GS_REG_XYZF3 ||
        regAddr == GS_REG_TEX0_1 ||
        regAddr == GS_REG_TEX0_2 ||
        regAddr == GS_REG_TEX2_1 ||
        regAddr == GS_REG_TEX2_2 ||
        regAddr == GS_REG_TEXCLUT ||
        regAddr == GS_REG_TEXA ||
        regAddr == GS_REG_XYOFFSET_1 ||
        regAddr == GS_REG_XYOFFSET_2 ||
        regAddr == GS_REG_SCISSOR_1 ||
        regAddr == GS_REG_SCISSOR_2 ||
        regAddr == GS_REG_FRAME_1 ||
        regAddr == GS_REG_FRAME_2 ||
        regAddr == GS_REG_ALPHA_1 ||
        regAddr == GS_REG_ALPHA_2 ||
        regAddr == GS_REG_TEST_1 ||
        regAddr == GS_REG_TEST_2 ||
        regAddr == GS_REG_BITBLTBUF ||
        regAddr == GS_REG_TRXPOS ||
        regAddr == GS_REG_TRXREG ||
        regAddr == GS_REG_TRXDIR;

    PS2_IF_AGRESSIVE_LOGS({
        if (interestingReg)
        {
            const uint32_t debugIndex = s_debugGsRegisterCount.fetch_add(1, std::memory_order_relaxed);
            if (debugIndex < 128u)
            {
                RUNTIME_LOG("[gs:reg] idx=" << debugIndex
                                            << " reg=0x" << std::hex << static_cast<uint32_t>(regAddr)
                                            << " value=0x" << value
                                            << std::dec
                                            << std::endl);
            }
        }
    });

    const bool isCopyRelevantReg =
        regAddr == GS_REG_PRIM ||
        regAddr == GS_REG_TEX0_2 ||
        regAddr == GS_REG_TEX1_2 ||
        regAddr == GS_REG_ALPHA_2 ||
        regAddr == GS_REG_TEST_2 ||
        regAddr == GS_REG_PABE ||
        regAddr == GS_REG_FRAME_2 ||
        regAddr == GS_REG_XYOFFSET_2 ||
        regAddr == GS_REG_SCISSOR_2;
    PS2_IF_AGRESSIVE_LOGS({
        if (isCopyRelevantReg &&
            s_debugCopyRegCount.fetch_add(1u, std::memory_order_relaxed) < 64u)
        {
            RUNTIME_LOG("[gs:copy-reg] reg=0x"
                        << std::hex << static_cast<uint32_t>(regAddr)
                        << " value=0x" << value
                        << std::dec
                        << " primCtxt=" << static_cast<uint32_t>(m_prim.ctxt)
                        << " ctx0fbp=" << m_ctx[0].frame.fbp
                        << " ctx1fbp=" << m_ctx[1].frame.fbp
                        << std::endl);
        }
    });
    if (regAddr == GS_REG_TEXA)
    {
        PS2_IF_AGRESSIVE_LOGS({
            const uint32_t texaIndex = s_debugTexaWriteCount.fetch_add(1u, std::memory_order_relaxed);
            if (texaIndex < 24u)
            {
                RUNTIME_LOG("[gs:texa] idx=" << texaIndex
                                             << " value=0x" << std::hex << value
                                             << " ta0=0x" << ((value >> 0) & 0xFFu)
                                             << " aem=" << ((value >> 15) & 0x1u)
                                             << " ta1=0x" << ((value >> 32) & 0xFFu)
                                             << std::dec
                                             << std::endl);
            }
        });
    }
}

void GS::writeRegisterUnlocked(uint8_t regAddr, uint64_t value)
{
    PS2_IF_AGRESSIVE_LOGS(logRegisterWrite(regAddr, value));

    // Every register but vertex data and image data can change the draw state
    // (PRIM marks it below, only when it does).
    switch (regAddr)
    {
    case GS_REG_PRIM:
    case GS_REG_RGBAQ:
    case GS_REG_ST:
    case GS_REG_UV:
    case GS_REG_XYZF2:
    case GS_REG_XYZ2:
    case GS_REG_XYZF3:
    case GS_REG_XYZ3:
    case GS_REG_FOG:
    case GS_REG_HWREG:
    case GS_REG_BITBLTBUF:
    case GS_REG_TRXPOS:
    case GS_REG_TRXREG:
    case GS_REG_TRXDIR:
    case GS_REG_TEXFLUSH:
        break;
    default:
        m_drawStateDirty = true;
        break;
    }

    switch (regAddr)
    {
    case GS_REG_PRIM:
    {
        // The type and the eight flags after it, each always written and read
        // whole: the struct copied some other way, its bytes could not be read
        // back until they had reached the cache (6% of this thread).
        const auto typeOf = [](GSPrimReg &prim) { return reinterpret_cast<unsigned char *>(&prim); };
        const auto flagsOf = [](GSPrimReg &prim) { return reinterpret_cast<unsigned char *>(&prim) + 1; };
        const uint64_t flags = primRegisterFlags(value);
        const unsigned char type = static_cast<unsigned char>(value & 0x7u);
        uint64_t flagsBefore;
        std::memcpy(&flagsBefore, flagsOf(m_prim), sizeof(flagsBefore));
        *typeOf(m_primRegister) = type;
        std::memcpy(flagsOf(m_primRegister), &flags, sizeof(flags));
        if (*typeOf(m_prim) != type)
            m_drawStateDirty = true;
        // PRIM always selects the primitive topology. With AC=0, all
        // rendering attributes remain sourced from PRMODE.
        *typeOf(m_prim) = type;
        if (m_prmodecont && flagsBefore != flags)
        {
            std::memcpy(flagsOf(m_prim), &flags, sizeof(flags));
            m_drawStateDirty = true;
        }
        m_vtxCount = 0;
        m_vtxIndex = 0;
        break;
    }
    case GS_REG_RGBAQ:
    {
        setCurrentColor(static_cast<uint32_t>(value));
        uint32_t qBits = static_cast<uint32_t>((value >> 32) & 0xFFFFFFFF);
        std::memcpy(&m_curQ, &qBits, 4);
        if (m_curQ == 0.0f)
            m_curQ = 1.0f;
        break;
    }
    case GS_REG_ST:
    {
        uint32_t sBits = static_cast<uint32_t>(value & 0xFFFFFFFF);
        uint32_t tBits = static_cast<uint32_t>((value >> 32) & 0xFFFFFFFF);
        std::memcpy(&m_curS, &sBits, 4);
        std::memcpy(&m_curT, &tBits, 4);
        break;
    }
    case GS_REG_UV:
    {
        m_curU = static_cast<uint16_t>(value & 0x3FFFu);
        m_curV = static_cast<uint16_t>((value >> 16) & 0x3FFFu);
        break;
    }
    case GS_REG_XYZF2:
    case GS_REG_XYZF3:
    {
        storeQueuedVertex(m_vtxQueue[m_vtxCount % kMaxVerts],
                          static_cast<float>(value & 0xFFFF) / 16.0f,
                          static_cast<float>((value >> 16) & 0xFFFF) / 16.0f,
                          static_cast<double>((value >> 32) & 0xFFFFFF),
                          m_curR, m_curG, m_curB, m_curA, m_curQ, m_curS, m_curT, m_curU, m_curV,
                          static_cast<uint8_t>((value >> 56) & 0xFF));
        vertexKick(regAddr == GS_REG_XYZF2);
        break;
    }
    case GS_REG_XYZ2:
    case GS_REG_XYZ3:
    {
        storeQueuedVertex(m_vtxQueue[m_vtxCount % kMaxVerts],
                          static_cast<float>(value & 0xFFFF) / 16.0f,
                          static_cast<float>((value >> 16) & 0xFFFF) / 16.0f,
                          static_cast<double>((value >> 32) & 0xFFFFFFFF),
                          m_curR, m_curG, m_curB, m_curA, m_curQ, m_curS, m_curT, m_curU, m_curV,
                          m_curFog);
        vertexKick(regAddr == GS_REG_XYZ2);
        break;
    }
    case GS_REG_TEX0_1:
    case GS_REG_TEX0_2:
    {
        int ci = (regAddr == GS_REG_TEX0_2) ? 1 : 0;
        auto &t = m_ctx[ci].tex0;
        t.tbp0 = static_cast<uint32_t>(value & 0x3FFF);
        t.tbw = static_cast<uint8_t>((value >> 14) & 0x3F);
        t.psm = static_cast<uint8_t>((value >> 20) & 0x3F);
        t.tw = static_cast<uint8_t>((value >> 26) & 0xF);
        t.th = static_cast<uint8_t>((value >> 30) & 0xF);
        t.tcc = static_cast<uint8_t>((value >> 34) & 0x1);
        t.tfx = static_cast<uint8_t>((value >> 35) & 0x3);
        t.cbp = static_cast<uint32_t>((value >> 37) & 0x3FFF);
        t.cpsm = static_cast<uint8_t>((value >> 51) & 0xF);
        t.csm = static_cast<uint8_t>((value >> 55) & 0x1);
        t.csa = static_cast<uint8_t>((value >> 56) & 0x1F);
        t.cld = static_cast<uint8_t>((value >> 61) & 0x7);
        flushStagedDraws();
        m_backend->LoadClut(t, m_texclut);
        break;
    }
    case GS_REG_CLAMP_1:
    case GS_REG_CLAMP_2:
    {
        int ci = (regAddr == GS_REG_CLAMP_2) ? 1 : 0;
        m_ctx[ci].clamp = value;
        break;
    }
    case GS_REG_FOG:
        m_curFog = static_cast<uint8_t>((value >> 56) & 0xFF);
        break;
    case GS_REG_TEX1_1:
    case GS_REG_TEX1_2:
    {
        int ci = (regAddr == GS_REG_TEX1_2) ? 1 : 0;
        m_ctx[ci].tex1 = value;
        break;
    }
    case GS_REG_TEX2_1:
    case GS_REG_TEX2_2:
    {
        int ci = (regAddr == GS_REG_TEX2_2) ? 1 : 0;
        auto &t = m_ctx[ci].tex0;
        t.psm = static_cast<uint8_t>((value >> 20) & 0x3F);
        t.cbp = static_cast<uint32_t>((value >> 37) & 0x3FFF);
        t.cpsm = static_cast<uint8_t>((value >> 51) & 0xF);
        t.csm = static_cast<uint8_t>((value >> 55) & 0x1);
        t.csa = static_cast<uint8_t>((value >> 56) & 0x1F);
        t.cld = static_cast<uint8_t>((value >> 61) & 0x7);
        flushStagedDraws();
        m_backend->LoadClut(t, m_texclut);
        break;
    }
    case GS_REG_XYOFFSET_1:
    case GS_REG_XYOFFSET_2:
    {
        int ci = (regAddr == GS_REG_XYOFFSET_2) ? 1 : 0;
        m_ctx[ci].xyoffset.ofx = static_cast<uint16_t>(value & 0xFFFF);
        m_ctx[ci].xyoffset.ofy = static_cast<uint16_t>((value >> 32) & 0xFFFF);
        break;
    }
    case GS_REG_PRMODECONT:
    {
        m_prmodecont = (value & 1) != 0;
        const GSPrimType type = m_primRegister.type;
        m_prim = m_prmodecont ? m_primRegister : m_prmodeRegister;
        m_prim.type = type;
        break;
    }
    case GS_REG_PRMODE:
    {
        m_prmodeRegister = decodePrimRegister(value);
        if (!m_prmodecont)
        {
            const GSPrimType type = m_primRegister.type;
            m_prim = m_prmodeRegister;
            m_prim.type = type;
        }
        break;
    }
    case GS_REG_TEXCLUT:
        m_texclut.cbw = static_cast<uint8_t>(value & 0x3Fu);
        m_texclut.cou = static_cast<uint8_t>((value >> 6) & 0x3Fu);
        m_texclut.cov = static_cast<uint16_t>((value >> 12) & 0x3FFu);
        break;
    case GS_REG_SCISSOR_1:
    case GS_REG_SCISSOR_2:
    {
        int ci = (regAddr == GS_REG_SCISSOR_2) ? 1 : 0;
        m_ctx[ci].scissor.x0 = static_cast<uint16_t>(value & 0x7FF);
        m_ctx[ci].scissor.x1 = static_cast<uint16_t>((value >> 16) & 0x7FF);
        m_ctx[ci].scissor.y0 = static_cast<uint16_t>((value >> 32) & 0x7FF);
        m_ctx[ci].scissor.y1 = static_cast<uint16_t>((value >> 48) & 0x7FF);
        break;
    }
    case GS_REG_ALPHA_1:
    case GS_REG_ALPHA_2:
    {
        int ci = (regAddr == GS_REG_ALPHA_2) ? 1 : 0;
        m_ctx[ci].alpha = value;
        break;
    }
    case GS_REG_TEST_1:
    case GS_REG_TEST_2:
    {
        int ci = (regAddr == GS_REG_TEST_2) ? 1 : 0;
        m_ctx[ci].test = value;
        break;
    }
    case GS_REG_FRAME_1:
    case GS_REG_FRAME_2:
    {
        int ci = (regAddr == GS_REG_FRAME_2) ? 1 : 0;
        // Another picture: settleCorner starts afresh.
        if (m_seenCornersUsed && m_ctx[ci].frame.fbp != (value & 0x1FF))
        {
            m_seenCorners.fill({});
            m_seenCornersUsed = false;
        }
        m_ctx[ci].frame.fbp = static_cast<uint32_t>(value & 0x1FF);
        m_ctx[ci].frame.fbw = static_cast<uint32_t>((value >> 16) & 0x3F);
        m_ctx[ci].frame.psm = static_cast<uint8_t>((value >> 24) & 0x3F);
        m_ctx[ci].frame.fbmsk = static_cast<uint32_t>((value >> 32) & 0xFFFFFFFF);
        break;
    }
    case GS_REG_ZBUF_1:
    case GS_REG_ZBUF_2:
    {
        int ci = (regAddr == GS_REG_ZBUF_2) ? 1 : 0;
        m_ctx[ci].zbuf.zbp = value & 0x1FF;
        m_ctx[ci].zbuf.psm = ((value >> 24) & 0xF) | 0x30;
        m_ctx[ci].zbuf.zmask = (value >> 32) & 1;
        break;
    }
    case GS_REG_FBA_1:
    case GS_REG_FBA_2:
    {
        int ci = (regAddr == GS_REG_FBA_2) ? 1 : 0;
        m_ctx[ci].fba = value;
        break;
    }
    case GS_REG_BITBLTBUF:
    {
        static_assert(sizeof(GSBitBltBuf) == 16u && offsetof(GSBitBltBuf, sbw) == 4u && offsetof(GSBitBltBuf, spsm) == 5u &&
                      offsetof(GSBitBltBuf, dbp) == 8u && offsetof(GSBitBltBuf, dbw) == 12u && offsetof(GSBitBltBuf, dpsm) == 13u);
        const auto half = [](uint32_t part) // xBP, then xBW and xPSM in the two bytes after it
        {
            return static_cast<int64_t>((part & 0x3FFFu) | (static_cast<uint64_t>((part >> 16) & 0x3F3Fu) << 32));
        };
        _mm_storeu_si128(reinterpret_cast<__m128i *>(&m_bitbltbuf),
                         _mm_set_epi64x(half(static_cast<uint32_t>(value >> 32)), half(static_cast<uint32_t>(value))));
        break;
    }
    case GS_REG_TRXPOS:
    {
        // The four coordinates in one go, as BITBLTBUF and TRXREG: they are read
        // as a whole by the TRXDIR that follows (see decodePrimRegister).
        static_assert(offsetof(GSTrxPos, ssay) == 2u && offsetof(GSTrxPos, dsax) == 4u && offsetof(GSTrxPos, dsay) == 6u);
        const uint64_t corners = value & 0x07FF07FF07FF07FFull; // SSAX SSAY DSAX DSAY
        std::memcpy(&m_trxpos, &corners, sizeof(corners));
        m_trxpos.dir = static_cast<uint8_t>((value >> 59) & 0x3);
        break;
    }
    case GS_REG_TRXREG:
    {
        static_assert(sizeof(GSTrxReg) == 4u && offsetof(GSTrxReg, rrh) == 2u);
        const uint32_t size = static_cast<uint32_t>(value & 0xFFFu) | (static_cast<uint32_t>((value >> 32) & 0xFFFu) << 16);
        std::memcpy(&m_trxreg, &size, sizeof(size));
        break;
    }
    case GS_REG_TRXDIR:
    {
        m_trxdir = static_cast<uint32_t>(value & 0x3);

        if (m_backend)
        {
            // Built from the registers as they were written, in the two halves
            // the backend copies it by: neither has to wait for the cache.
            static_assert(offsetof(GSTransferCommand, bitbltbuf) == 0u && offsetof(GSTransferCommand, trxpos) == 16u &&
                          offsetof(GSTrxPos, dir) == 8u && offsetof(GSTransferCommand, trxreg) == 26u &&
                          offsetof(GSTransferCommand, direction) == 32u);
            uint64_t corners;
            uint32_t size;
            std::memcpy(&corners, &m_trxpos, sizeof(corners));
            std::memcpy(&size, &m_trxreg, sizeof(size));
            GSTransferCommand command;
            __m128i *const halves = reinterpret_cast<__m128i *>(&command);
            _mm_storeu_si128(halves, _mm_loadu_si128(reinterpret_cast<const __m128i *>(&m_bitbltbuf)));
            _mm_storeu_si128(halves + 1, _mm_set_epi64x(static_cast<int64_t>(m_trxpos.dir | static_cast<uint64_t>(size) << 16),
                                                        static_cast<int64_t>(corners)));
            command.direction = m_trxdir;
            flushStagedDraws();
            m_backend->BeginTransfer(command);
        }
        noteTransferWrite();
        recordTransferDebugEventUnlocked();
        break;
    }
    case GS_REG_HWREG:
    {
        uint8_t buf[8];
        std::memcpy(buf, &value, 8);
        processImageData(buf, 8);
        break;
    }
    case GS_REG_PABE:
        m_pabe = (value & 1u) != 0u;
        break;
    case GS_REG_FOGCOL:
        m_fogR = static_cast<uint8_t>(value & 0xFFu);
        m_fogG = static_cast<uint8_t>((value >> 8) & 0xFFu);
        m_fogB = static_cast<uint8_t>((value >> 16) & 0xFFu);
        break;
    case GS_REG_TEXFLUSH:
        flushStagedDraws();
        if (m_backend)
            m_backend->TextureFlush();
        break;
    case GS_REG_SCANMSK:
        m_scanmsk = value;
        break;
    case GS_REG_DIMX:
        m_dimx = value;
        break;
    case GS_REG_DTHE:
        m_dthe = value;
        break;
    case GS_REG_COLCLAMP:
        m_colclamp = value;
        break;
    case GS_REG_MIPTBP1_1:
    case GS_REG_MIPTBP1_2:
    {
        const int ci = (regAddr == GS_REG_MIPTBP1_2) ? 1 : 0;
        m_ctx[ci].miptbp1 = value;
        break;
    }
    case GS_REG_MIPTBP2_1:
    case GS_REG_MIPTBP2_2:
    {
        const int ci = (regAddr == GS_REG_MIPTBP2_2) ? 1 : 0;
        m_ctx[ci].miptbp2 = value;
        break;
    }
    case GS_REG_TEXA:
    {
        m_texa.ta0 = static_cast<uint8_t>(value & 0xFFu);
        m_texa.aem = ((value >> 15) & 0x1u) != 0u;
        m_texa.ta1 = static_cast<uint8_t>((value >> 32) & 0xFFu);
        break;
    }
    case GS_REG_SIGNAL:
    {
        if (m_privRegs)
        {
            uint32_t id = static_cast<uint32_t>(value & 0xFFFFFFFF);
            uint32_t mask = static_cast<uint32_t>(value >> 32);
            uint32_t lo = static_cast<uint32_t>(m_privRegs->siglblid & 0xFFFFFFFF);
            lo = (lo & ~mask) | (id & mask);
            m_privRegs->siglblid = (m_privRegs->siglblid & 0xFFFFFFFF00000000ULL) | lo;
            m_privRegs->csr.fetch_or(0x1);
        }
        break;
    }
    case GS_REG_FINISH:
    {
        flushStagedDraws();
        if (m_backend)
        {
            m_backend->Flush();
            m_backend->Sync(GSSyncReason::Finish);
        }
        if (m_privRegs)
            m_privRegs->csr.fetch_or(0x2);
        break;
    }
    case GS_REG_LABEL:
    {
        if (m_privRegs)
        {
            uint32_t id = static_cast<uint32_t>(value & 0xFFFFFFFF);
            uint32_t mask = static_cast<uint32_t>(value >> 32);
            uint32_t hi = static_cast<uint32_t>(m_privRegs->siglblid >> 32);
            hi = (hi & ~mask) | (id & mask);
            m_privRegs->siglblid = (static_cast<uint64_t>(hi) << 32) | (m_privRegs->siglblid & 0xFFFFFFFF);
        }
        break;
    }
    case 0x59:
        if (m_privRegs)
            m_privRegs->dispfb1 = value;
        break;
    case 0x5a:
        if (m_privRegs)
            m_privRegs->display1 = value;
        break;
    case 0x5b:
        if (m_privRegs)
            m_privRegs->dispfb2 = value;
        break;
    case 0x5c:
        if (m_privRegs)
            m_privRegs->display2 = value;
        break;
    case 0x5f:
        if (m_privRegs)
            m_privRegs->bgcolor = value;
        break;
    default:
        break;
    }

    if (!m_debugHistoryPaused) [[unlikely]]
        recordRegisterDebugEventUnlocked(regAddr, value);
}

void GS::vertexKick(bool drawing)
{
    m_vtxStagedAt[m_vtxCount % kMaxVerts] = -1; // just stored there
    ++m_vtxCount;
    ++m_vtxIndex;

    PS2_IF_AGRESSIVE_LOGS({
        const uint32_t debugIndex = s_debugGsVertexKickCount.fetch_add(1, std::memory_order_relaxed);
        if (debugIndex < 96u)
        {
            RUNTIME_LOG("[gs:kick] idx=" << debugIndex
                                         << " drawing=" << static_cast<uint32_t>(drawing ? 1u : 0u)
                                         << " prim=" << static_cast<uint32_t>(m_prim.type)
                                         << " vtxCount=" << m_vtxCount
                                         << std::endl);
        }
    });

    int needed = 0;
    switch (m_prim.type)
    {
    case GS_PRIM_POINT:
        needed = 1;
        break;
    case GS_PRIM_LINE:
        needed = 2;
        break;
    case GS_PRIM_LINESTRIP:
        needed = 2;
        break;
    case GS_PRIM_TRIANGLE:
        needed = 3;
        break;
    case GS_PRIM_TRISTRIP:
        needed = 3;
        break;
    case GS_PRIM_TRIFAN:
        needed = 3;
        break;
    case GS_PRIM_SPRITE:
        needed = 2;
        break;
    default:
        return;
    }

    if (m_vtxCount < needed)
        return;

    if (drawing && m_backend)
    {
        // Staged, handed over a run at a time (flushStagedDraws). A state
        // change hands the staged ones over inside refreshDrawState, with the
        // state they were drawn with.
        if (m_layersOn) [[unlikely]]
            stageFor();
        const bool stateChanged = refreshDrawState();
        m_stagedStateChanged = m_stagedStateChanged || stateChanged;
        if (stateChanged || m_displayRangesChanged)
            refreshDrawHitsDisplay();
        if (m_drawHitsDisplay && !m_displayWritten)
        {
            m_displayWritten = true;
            const GSContext &c = m_drawBatch.state.context;
            if (g_presentStats)
                std::snprintf(m_displayWrittenBy, sizeof(m_displayWrittenBy),
                          "draw fbp=%u fbw=%u psm=%x fbmsk=%x zbp=%u zpsm=%x zmask=%d scissor y %u-%u prim=%u",
                          c.frame.fbp, c.frame.fbw, c.frame.psm, c.frame.fbmsk, c.zbuf.zbp, c.zbuf.psm,
                          c.zbuf.zmask ? 1 : 0, c.scissor.y0, c.scissor.y1, unsigned(m_drawBatch.state.prim.type));
        }
        const uint8_t count = static_cast<uint8_t>(std::min(needed, 3));
        // (Never more triangles than vertices there is room for: what the
        // index list holds.)
        if (m_stage->primitives != 0u &&
            (count != m_stage->vertexCount ||
             (count == 3u ? m_stage->corners + 3u > kStagedVertices || m_stage->primitives == kStagedVertices
                          : (m_stage->primitives + 1u) * count > kStagedVertices)))
            flushStagedDraws();
        if (m_stage->primitives == 0u)
            m_stage->vertexCount = count;
        if (count == 3u)
        {
            uint16_t *indices = &m_stage->indices[m_stage->primitives * 3u];
            for (int i = 0; i < 3; ++i)
            {
                if (m_vtxStagedAt[i] < 0)
                {
                    gsCopyVertex(m_stage->vertices[m_stage->corners], m_vtxQueue[i]);
                    m_vtxStagedAt[i] = static_cast<int16_t>(m_stage->corners++);
                }
                indices[i] = static_cast<uint16_t>(m_vtxStagedAt[i]);
            }
        }
        else
        {
            GSVertex *staged = &m_stage->vertices[m_stage->primitives * count];
            for (uint8_t i = 0; i < count; ++i)
                gsCopyVertex(staged[i], m_vtxQueue[i]);
        }
        ++m_stage->primitives;
        updatePreferredDisplaySourceForDraw(m_drawBatch.state, count, m_vtxQueue);
        recordDrawDebugEventUnlocked(needed);
    }

    switch (m_prim.type)
    {
    case GS_PRIM_LINE:
    case GS_PRIM_TRIANGLE:
    case GS_PRIM_SPRITE:
    case GS_PRIM_POINT:
        m_vtxCount = 0;
        break;
    case GS_PRIM_LINESTRIP:
        gsCopyVertex(m_vtxQueue[0], m_vtxQueue[1]);
        m_vtxCount = 1;
        break;
    case GS_PRIM_TRISTRIP:
        gsCopyVertex(m_vtxQueue[0], m_vtxQueue[1]);
        gsCopyVertex(m_vtxQueue[1], m_vtxQueue[2]);
        m_vtxStagedAt[0] = m_vtxStagedAt[1];
        m_vtxStagedAt[1] = m_vtxStagedAt[2];
        m_vtxCount = 2;
        break;
    case GS_PRIM_TRIFAN:
        gsCopyVertex(m_vtxQueue[1], m_vtxQueue[2]);
        m_vtxStagedAt[1] = m_vtxStagedAt[2];
        m_vtxCount = 2;
        break;
    default:
        m_vtxCount = 0;
        break;
    }
}

void GS::processImageData(const uint8_t *data, uint32_t sizeBytes, bool stable)
{
    ++m_gsInputSeq;
    flushStagedDraws();
    if (!m_backend)
        return;
    if (stable)
        m_backend->UploadStableImage(data, sizeBytes);
    else
        m_backend->UploadImage(data, sizeBytes);
}


bool GS::clearFramebufferContext(uint32_t contextIndex, uint32_t rgba)
{
    std::lock_guard<Ps2SpinLock> lock(m_stateMutex);
    flushStagedDraws();
    return m_backend && m_backend->ClearFramebuffer(m_ctx[(contextIndex != 0u) ? 1 : 0], rgba);
}

bool GS::clearActiveFramebuffer(uint32_t rgba)
{
    std::lock_guard<Ps2SpinLock> lock(m_stateMutex);
    flushStagedDraws();
    return m_backend && m_backend->ClearFramebuffer(activeContext(), rgba);
}

void GS::clearDisplayedBuffers(uint32_t height, uint32_t rgba)
{
    std::lock_guard<Ps2SpinLock> lock(m_stateMutex);
    flushStagedDraws();
    if (!m_backend || !m_privRegs || height == 0u)
        return;
    const uint64_t buffers[2] = {m_privRegs->dispfb1 & 0xFFFFFull, m_privRegs->dispfb2 & 0xFFFFFull}; // FBP, FBW, PSM
    for (unsigned i = 0; i < 2u; ++i)
    {
        if (i == 1u && buffers[1] == buffers[0])
            break;
        GSContext context{};
        context.frame.fbp = static_cast<uint32_t>(buffers[i] & 0x1FFu);
        context.frame.fbw = static_cast<uint32_t>((buffers[i] >> 9) & 0x3Fu);
        context.frame.psm = static_cast<uint8_t>((buffers[i] >> 15) & 0x1Fu);
        if (context.frame.fbw == 0u)
            continue;
        context.scissor.x1 = static_cast<uint16_t>(context.frame.fbw * 64u - 1u);
        context.scissor.y1 = static_cast<uint16_t>(height - 1u);
        m_backend->ClearFramebuffer(context, rgba);
    }
}

uint32_t GS::consumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
{
    std::lock_guard<Ps2SpinLock> lock(m_stateMutex);
    flushStagedDraws();
    return m_backend ? m_backend->ConsumeLocalToHostBytes(dst, maxBytes) : 0u;
}

void GS::setRasterBackend(std::unique_ptr<GSRasterBackend> backend)
{
    if (!backend)
        backend = gsMakeDefaultBackend();

    std::lock_guard<Ps2SpinLock> lock(m_stateMutex);
    while (m_backendFull.load(std::memory_order_acquire))
        std::this_thread::yield(); // waitForBackendSpace still uses it
    std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
    flushStagedDraws(); // to the backend they were drawn for
    leaveInBetweenPacket();
    m_layersOn = false;
    if (m_backend)
    {
        m_backend->Flush();
        m_backend->Sync(GSSyncReason::Reset);

        // The external 4 MiB GS allocation is the backend hand-off format.
        // This keeps hot backend replacement deterministic even when a future
        // GPU backend keeps a private/mirrored local-memory representation.
        if (m_localMemoryStorage && m_localMemorySize != 0u)
        {
            std::vector<uint8_t> localMemory;
            m_backend->SnapshotVram(localMemory);
            const size_t bytes = std::min<size_t>(localMemory.size(), m_localMemorySize);
            if (bytes != 0u)
                std::memcpy(m_localMemoryStorage, localMemory.data(), bytes);
        }
    }

    m_backend = std::move(backend);
    m_drawStateSent = false; // the new backend has been given no state
    m_backend->Initialize(m_localMemoryStorage, m_localMemorySize);
}

uint32_t GS::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    std::lock_guard<Ps2SpinLock> lock(m_stateMutex);
    const_cast<GS *>(this)->flushStagedDraws(); // staged only if re-entered mid-packet
    return m_backend ? m_backend->ReadVram(psm, base, bw, x, y) : 0u;
}

void GS::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    std::lock_guard<Ps2SpinLock> lock(m_stateMutex);
    flushStagedDraws();
    if (m_backend)
        m_backend->WriteVram(psm, base, bw, x, y, value);
}

bool GS::halfFieldOffsetActive() const
{
    // Half-height interlaced output (e.g. VCS movies / loading screens): the
    // game draws alternate fields half a pixel apart (XYOFFSET.OFY +-8) for
    // the TV to interlace. Every field is shown at the same place here, so
    // that offset only makes the picture bob; drop it.
    return m_privRegs && (m_privRegs->smode2 & 1ull) != 0ull && ((m_privRegs->display1 >> 44) & 0x7FFull) < 256ull &&
           ((m_privRegs->display2 >> 44) & 0x7FFull) < 256ull;
}

GSDrawState GS::buildDrawState(bool halfFieldOffset) const
{
    GSDrawState state{};
    state.context = m_ctx[m_prim.ctxt ? 1 : 0];
    if (halfFieldOffset)
        state.context.xyoffset.ofy &= static_cast<uint16_t>(~0xFu);
    state.prim = m_prim;
    state.texa = m_texa;
    state.texclut = m_texclut;
    state.pabe = m_pabe;
    state.scanmsk = m_scanmsk;
    state.dimx = m_dimx;
    state.dthe = m_dthe;
    state.colclamp = m_colclamp;
    state.fogR = m_fogR;
    state.fogG = m_fogG;
    state.fogB = m_fogB;
    state.textureWidth = static_cast<uint16_t>(1u << std::min<uint32_t>(state.context.tex0.tw, 10u));
    state.textureHeight = static_cast<uint16_t>(1u << std::min<uint32_t>(state.context.tex0.th, 10u));
    const uint64_t tex1 = state.context.tex1;
    const uint8_t mmag = static_cast<uint8_t>((tex1 >> 5u) & 0x1u);
    const uint8_t mmin = static_cast<uint8_t>((tex1 >> 6u) & 0x7u);
    state.linearFilter = mmag != 0u || mmin == 1u || (mmin & 0x4u) != 0u;
    return state;
}

bool GS::refreshDrawState()
{
    // The field-offset test reads privileged registers the EE writes directly,
    // so it is checked on every primitive; everything else only changes
    // through writeRegisterUnlocked (or reset), which marks the state dirty.
    const bool halfField = halfFieldOffsetActive();
    if (!m_drawStateDirty && m_drawStateSent && halfField == m_drawHalfField)
        return false;
    const GSDrawState next = buildDrawState(halfField);
    const bool changed = !m_drawStateSent || !(next == m_drawBatch.state);
    if (changed)
        flushStagedDraws(); // they were drawn with the state being replaced
    m_drawBatch.state = next;
    m_drawHalfField = halfField;
    m_drawStateDirty = false;
    m_drawStateSent = true;
    return changed;
}

void GS::submitStage(Stage &stage, const GSVertex *vertices)
{
    if (m_backend && stage.vertexCount == 3u)
        m_backend->SubmitIndexedTriangles(m_drawBatch.state, vertices, stage.corners, stage.indices, stage.primitives,
                                          m_stagedStateChanged);
    else if (m_backend)
        m_backend->SubmitDrawRun(m_drawBatch.state, stage.vertexCount, vertices, stage.primitives, m_stagedStateChanged);
    m_stagedStateChanged = false;
}

void GS::flushStagedDraws()
{
    if (m_layersOn) [[unlikely]]
    {
        flushStagedLayers();
        return;
    }
    if (m_stage->primitives == 0u)
        return;
    std::fill(std::begin(m_vtxStagedAt), std::end(m_vtxStagedAt), int16_t{-1});
    submitStage(*m_stage, m_stage->vertices);
    m_stage->primitives = 0u;
    m_stage->corners = 0u;
}

// ------------------------------------------------------- pictures in between

// What is staged comes from VU1's packets (each picture has its own version of
// them) or from the game's processor: that is drawn in every picture, moved with
// the camera. The two are never staged together.
struct GS::InBetween
{
    unsigned count = 0;
    bool fromVu1 = false;       // the packets that come now
    bool stagedFromVu1 = false; // what is staged
    int picture = -1;           // the one whose packets come now; -1: the game's own
    std::array<Vif1ScreenMotion, Vif1InBetween::kMaxPictures> motion{};
    std::array<Stage, Vif1InBetween::kMaxPictures> stages;
    GSVertex moved[kStagedVertices];

    // The registers a packet of vertices leaves behind, as the game's own did.
    struct Input
    {
        GSVertex queue[kMaxVerts];
        int count = 0, index = 0;
        int16_t stagedAt[kMaxVerts];
        GSPrimReg prim, primRegister, prmodeRegister;
        uint8_t r = 0, g = 0, b = 0, a = 0, fog = 0;
        float s = 0.0f, t = 0.0f, q = 0.0f;
        uint16_t u = 0, v = 0;
    } own;
};

GS::~GS() = default;

// Before a primitive is staged.
void GS::stageFor()
{
    InBetween &between = *m_inBetween;
    if (between.stagedFromVu1 == between.fromVu1)
        return;
    flushStagedDraws();
    between.stagedFromVu1 = between.fromVu1;
}

void GS::flushStagedLayers()
{
    InBetween &between = *m_inBetween;
    std::fill(std::begin(m_vtxStagedAt), std::end(m_vtxStagedAt), int16_t{-1});
    std::fill(std::begin(between.own.stagedAt), std::end(between.own.stagedAt), int16_t{-1});
    if (m_ownStage.primitives != 0u)
        submitStage(m_ownStage, m_ownStage.vertices);
    for (unsigned k = 0; k < between.count; ++k)
    {
        Stage &stage = between.stages[k];
        const bool shared = !between.stagedFromVu1 && m_ownStage.primitives != 0u;
        if (stage.primitives == 0u && !shared)
            continue;
        if (m_backend)
            m_backend->SetLayer(k + 1u);
        if (stage.primitives != 0u)
            submitStage(stage, stage.vertices);
        if (shared)
            submitStage(m_ownStage, movedVertices(k));
        stage.primitives = stage.corners = 0u;
        if (m_backend)
            m_backend->SetLayer(0u);
    }
    m_ownStage.primitives = m_ownStage.corners = 0u;
}

// The game's own processor puts clouds, lights and shadows on the screen itself.
// They have the depth of their place in the world, which says how the camera's
// motion moves them. What has none (the HUD, the sky, copies of the whole
// picture) stays where it is.
const GSVertex *GS::movedVertices(unsigned picture)
{
    InBetween &between = *m_inBetween;
    const Vif1ScreenMotion &motion = between.motion[picture];
    if (!motion.moves)
        return m_ownStage.vertices;
    const uint32_t count = m_ownStage.vertexCount == 3u ? m_ownStage.corners : m_ownStage.primitives * m_ownStage.vertexCount;
    const double *m = motion.m;
    // What the game has cut off at the edge of the screen goes on beyond it: a
    // corner there does not come in.
    const GSContext &context = m_drawBatch.state.context;
    const float left = static_cast<float>(context.xyoffset.ofx) / 16.0f + static_cast<float>(context.scissor.x0);
    const float right = static_cast<float>(context.xyoffset.ofx) / 16.0f + static_cast<float>(context.scissor.x1) + 1.0f;
    const float top = static_cast<float>(context.xyoffset.ofy) / 16.0f + static_cast<float>(context.scissor.y0);
    const float bottom = static_cast<float>(context.xyoffset.ofy) / 16.0f + static_cast<float>(context.scissor.y1) + 1.0f;
    const auto held = [](float from, float to, float low, float high)
    {
        if (std::fabs(from - low) <= 1.0f)
            return std::min(from, to);
        return std::fabs(from - high) <= 1.0f ? std::max(from, to) : to;
    };
    // A shape at a time (the triangles that share corners): all of it, or, if a
    // corner is no place in the world, or is so near that a small step of the
    // camera takes it far, none of it.
    constexpr double kFarthest = 128.0; // pixels: more is no turn of the camera
    // The HUD's icon of a weapon is drawn like a light in the world, flat to the
    // screen at a distance of one.
    constexpr double kHudDepth = 4.0; // of the 24 bits: 0.003% of that distance
    const auto isHud = [&](uint32_t first, uint32_t end)
    {
        for (uint32_t i = first; i < end; ++i)
            if (std::fabs(static_cast<double>(m_ownStage.vertices[i].z) - motion.hudZ) > kHudDepth)
                return false;
        return true;
    };
    const auto move = [&](uint32_t first, uint32_t end)
    {
        if (isHud(first, end))
        {
            for (uint32_t i = first; i < end; ++i)
                gsCopyVertex(between.moved[i], m_ownStage.vertices[i]);
            return;
        }
        for (uint32_t i = first; i < end; ++i)
        {
            const GSVertex &from = m_ownStage.vertices[i];
            GSVertex &to = between.moved[i];
            gsCopyVertex(to, from);
            const double x = from.x, y = from.y, z = std::max(static_cast<double>(from.z), motion.farZ);
            const double w = x * m[3] + y * m[7] + z * m[11] + m[15];
            bool good = from.z > 1.0 && from.z < motion.nearZ && w > 0.2 && w < 5.0;
            if (good)
            {
                to.x = held(from.x, static_cast<float>((x * m[0] + y * m[4] + z * m[8] + m[12]) / w), left, right);
                to.y = held(from.y, static_cast<float>((x * m[1] + y * m[5] + z * m[9] + m[13]) / w), top, bottom);
                if (from.z >= motion.farZ)
                    to.z = std::clamp((x * m[2] + y * m[6] + z * m[10] + m[14]) / w, 0.0, 16777215.0);
                good = std::fabs(to.x - from.x) < kFarthest && std::fabs(to.y - from.y) < kFarthest;
            }
            if (!good)
            {
                for (uint32_t k = first; k < end; ++k)
                    gsCopyVertex(between.moved[k], m_ownStage.vertices[k]);
                return;
            }
        }
    };
    const uint32_t perPrimitive = m_ownStage.vertexCount;
    if (perPrimitive != 3u)
    {
        for (uint32_t i = 0; i < count; i += perPrimitive)
            move(i, i + perPrimitive);
        return between.moved;
    }
    // Corners are in the order in which triangles use them for the first time:
    // a shape ends where a triangle uses none from before.
    uint32_t first = 0, end = 0;
    for (uint32_t i = 0; i < m_ownStage.primitives; ++i)
    {
        const uint16_t *corner = &m_ownStage.indices[i * 3u];
        if (std::min({corner[0], corner[1], corner[2]}) >= end && end != first)
        {
            move(first, end);
            first = end;
        }
        end = std::max<uint32_t>(end, std::max({corner[0], corner[1], corner[2]}) + 1u);
    }
    move(first, count);
    return between.moved;
}

void GS::beginInBetween(unsigned count, const Vif1ScreenMotion *motion)
{
    std::lock_guard<Ps2SpinLock> lock(m_stateMutex);
    leaveInBetweenPacket();
    count = m_backend ? std::min({count, m_backend->MaxLayers(), Vif1InBetween::kMaxPictures}) : 0u;
    if (count == 0u)
    {
        if (m_inBetween)
            m_inBetween->fromVu1 = false; // until endInBetween: still drawn in every picture
        return;
    }
    if (!m_inBetween)
        m_inBetween = std::make_unique<InBetween>();
    InBetween &between = *m_inBetween;
    flushStagedDraws(); // with the motion it was drawn with
    std::copy(motion, motion + count, between.motion.begin());
    between.fromVu1 = false;
    if (m_layersOn && between.count == count)
        return;
    between.count = count;
    between.stagedFromVu1 = false;
    m_layersOn = true;
    GSLayerTimes times;
    for (unsigned k = 0; k < count; ++k)
        times.at[k] = static_cast<float>(motion[k].at);
    times.tick = motion[0].tick;
    m_backend->SetLayers(count, times);
}

void GS::setInBetweenSource(bool fromVu1)
{
    std::lock_guard<Ps2SpinLock> lock(m_stateMutex);
    if (!m_layersOn)
        return;
    leaveInBetweenPacket();
    m_inBetween->fromVu1 = fromVu1;
}

void GS::processInBetweenPacket(unsigned picture, const uint8_t *data, uint32_t sizeBytes)
{
    std::lock_guard<Ps2SpinLock> lock(m_stateMutex);
    if (!m_layersOn || picture >= m_inBetween->count)
        return;
    InBetween &between = *m_inBetween;
    if (between.picture != static_cast<int>(picture))
    {
        if (between.picture < 0)
        {
            InBetween::Input &own = between.own;
            std::copy(std::begin(m_vtxQueue), std::end(m_vtxQueue), own.queue);
            std::copy(std::begin(m_vtxStagedAt), std::end(m_vtxStagedAt), own.stagedAt);
            own.count = m_vtxCount, own.index = m_vtxIndex;
            own.prim = m_prim, own.primRegister = m_primRegister, own.prmodeRegister = m_prmodeRegister;
            own.r = m_curR, own.g = m_curG, own.b = m_curB, own.a = m_curA, own.fog = m_curFog;
            own.s = m_curS, own.t = m_curT, own.q = m_curQ, own.u = m_curU, own.v = m_curV;
        }
        between.picture = static_cast<int>(picture);
        between.fromVu1 = true;
        m_stage = &between.stages[picture];
        m_vtxCount = 0; // a strip never goes on in another packet
        std::fill(std::begin(m_vtxStagedAt), std::end(m_vtxStagedAt), int16_t{-1});
    }
    processGIFPacket(data, sizeBytes);
}

void GS::leaveInBetweenPacket()
{
    if (!m_inBetween || m_inBetween->picture < 0)
        return;
    const InBetween::Input &own = m_inBetween->own;
    std::copy(std::begin(own.queue), std::end(own.queue), m_vtxQueue);
    std::copy(std::begin(own.stagedAt), std::end(own.stagedAt), m_vtxStagedAt);
    m_vtxCount = own.count, m_vtxIndex = own.index;
    if (std::memcmp(&m_prim, &own.prim, sizeof(m_prim)) != 0)
        m_drawStateDirty = true;
    m_prim = own.prim, m_primRegister = own.primRegister, m_prmodeRegister = own.prmodeRegister;
    m_curR = own.r, m_curG = own.g, m_curB = own.b, m_curA = own.a, m_curFog = own.fog;
    m_curS = own.s, m_curT = own.t, m_curQ = own.q, m_curU = own.u, m_curV = own.v;
    m_stage = &m_ownStage;
    m_inBetween->picture = -1;
}

void GS::endInBetween(unsigned count, bool usable)
{
    std::lock_guard<Ps2SpinLock> lock(m_stateMutex);
    (void)count;
    (void)usable; // a cut: the pictures in between are then the new one
    if (!m_layersOn)
        return;
    leaveInBetweenPacket();
    flushStagedDraws();
    m_layersOn = false;
    if (m_backend)
        m_backend->SetLayers(0u, {});
}

void GS::updatePreferredDisplaySourceForDraw(const GSDrawState &state, uint8_t vertexCount, const GSVertex *vertices)
{
    const GSContext &ctx = state.context;
    // The compose reads the scene buffer directly, so a picture's camera is the
    // camera of the latest draw into that buffer: the one the game had when it
    // committed that draw (see cameraStreamLookup). Looked up only when the
    // stream position moves - draws of one batch share it.
    if (m_hasPreferredDisplaySource && ctx.frame.fbp * 32u == m_preferredDisplaySourceFrame.fbp)
    {
        const uint64_t pos = ps2Vif1StreamPosition();
        if (pos != m_sceneCameraPos || pos == ~0ull)
        {
            m_sceneCameraPos = pos;
            Ps2CameraState camera;
            if (cameraStreamLookup(pos, camera))
            {
                m_displayCamera = camera;
                m_hasDisplayCamera = true;
            }
        }
    }
    if (m_hasPreferredDisplaySource && ctx.frame.fbp == m_preferredDisplayDestFbp)
        m_hasPreferredDisplaySource = false;
    if (state.prim.type != GS_PRIM_SPRITE || vertexCount < 2u)
        return;

    const GSVertex &v0 = vertices[0];
    const GSVertex &v1 = vertices[1];
    int x0 = static_cast<int>(v0.x) - (ctx.xyoffset.ofx >> 4);
    int y0 = static_cast<int>(v0.y) - (ctx.xyoffset.ofy >> 4);
    int x1 = static_cast<int>(v1.x) - (ctx.xyoffset.ofx >> 4);
    int y1 = static_cast<int>(v1.y) - (ctx.xyoffset.ofy >> 4);
    if (x0 > x1) std::swap(x0, x1);
    if (y0 > y1) std::swap(y0, y1);
    const int xEnd = x0 + std::max(1, x1 - x0) - 1;
    const int yEnd = y0 + std::max(1, y1 - y0) - 1;
    const uint8_t alphaMode = static_cast<uint8_t>(ctx.alpha & 0xFFu);
    const uint8_t alphaFix = static_cast<uint8_t>((ctx.alpha >> 32u) & 0xFFu);
    const bool displayCopy = state.prim.tme && state.prim.abe && state.prim.fst && state.prim.ctxt &&
                             ctx.frame.fbp != ctx.tex0.tbp0 && alphaMode == 0x64u &&
                             (alphaFix == 0x60u || alphaFix == 0x80u) &&
                             x0 <= 0 && y0 <= 0 && xEnd >= 639 && yEnd >= 447;
    if (displayCopy)
    {
        // The finished frame being copied to the display: its camera is the one
        // the game had when it committed this frame's work.
        ps2InterpEvent('F');
        m_preferredDisplaySourceFrame = {ctx.tex0.tbp0, ctx.tex0.tbw, ctx.tex0.psm, 0u};
        m_preferredDisplayDestFbp = ctx.frame.fbp;
        m_hasPreferredDisplaySource = true;
    }
}
