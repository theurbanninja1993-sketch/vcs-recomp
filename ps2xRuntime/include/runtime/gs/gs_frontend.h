#ifndef PS2_GS_FRONTEND_H
#define PS2_GS_FRONTEND_H

#include <atomic>
#include "runtime/ps2_spinlock.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "runtime/gs/gs_backend.h"

struct Vif1ScreenMotion;

struct GSDebugSnapshot
{
    GSContext ctx[2]{};
    GSPrimReg prim{};
    GSTexaReg texa{};
    GSTexClutReg texclut{};
    uint64_t scanmsk = 0;
    uint64_t dimx = 0;
    uint64_t dthe = 0;
    uint64_t colclamp = 0;
    GSBitBltBuf bitbltbuf{};
    GSTrxPos trxpos{};
    GSTrxReg trxreg{};
    uint32_t trxdir = 0;
    uint32_t transferX = 0;
    uint32_t transferY = 0;
    uint32_t transferTotalPixels = 0;
    uint32_t transferCopiedPixels = 0;
    uint32_t lastDisplayBaseBytes = 0;
    GSFrameReg preferredDisplaySourceFrame{};
    uint32_t preferredDisplayDestFbp = 0;
    bool hasPreferredDisplaySource = false;
    uint32_t hostPresentationWidth = 0;
    uint32_t hostPresentationHeight = 0;
    uint32_t hostPresentationDisplayFbp = 0;
    uint32_t hostPresentationSourceFbp = 0;
    bool hostPresentationUsedPreferred = false;
    bool hasHostPresentationFrame = false;
    size_t localToHostPendingBytes = 0;
};

// Show the game's two-circuit flicker-filter blend (true, as on a PS2) or
// only one circuit (sharper). Set from the host settings.

extern std::atomic<bool> g_gsFlickerFilter;
extern std::atomic<bool> g_gsFixTreeTransparency;

enum
class GSDebugEventKind : uint8_t
{
    GifTag = 0,
    Register = 1,
    Draw = 2,
    Transfer = 3,
    Present = 4,
};

struct GSDebugHistoryEntry
{
    uint64_t seq = 0;
    uint64_t vsyncTick = 0;
    uint32_t frameIndex = 0;
    GSDebugEventKind kind = GSDebugEventKind::Register;

    uint8_t reg = 0;
    uint64_t regValue = 0;

    uint32_t gifSizeBytes = 0;
    uint32_t gifNloop = 0;
    uint8_t gifFlg = 0;
    uint8_t gifNreg = 0;

    GSPrimReg prim{};
    GSFrameReg frame{};
    GSZbufReg zbuf{};
    GSTex0Reg tex0{};
    GSScissorReg scissor{};
    uint64_t test = 0;
    uint64_t alpha = 0;

    uint32_t vertexCount = 0;
    float xMin = 0.0f;
    float xMax = 0.0f;
    float yMin = 0.0f;
    float yMax = 0.0f;
    double zMin = 0.0;
    double zMax = 0.0;
    uint8_t aMin = 0;
    uint8_t aMax = 0;

    GSBitBltBuf bitbltbuf{};
    GSTrxPos trxpos{};
    GSTrxReg trxreg{};
    uint32_t trxdir = 0;
    uint32_t transferPixels = 0;

    uint32_t displayFbp = 0;
    uint32_t sourceFbp = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    bool usedPreferred = false;
};

class GS
{
public:
    GS();
    ~GS();

    void init(uint8_t *vram, uint32_t vramSize, struct GSRegisters *privRegs = nullptr);
    void reset();
    void setRasterBackend(std::unique_ptr<GSRasterBackend> backend);

    void processGIFPacket(const uint8_t *data, uint32_t sizeBytes);
    // A packet of one IMAGE tag, by its data alone. The bytes stay where they
    // are, unchanged, until endStableImages: an image sent again is known by that.
    void processStableImage(const uint8_t *data, uint32_t sizeBytes);
    void endStableImages();
    bool processNativePackedGIFPacket(const uint8_t *data, uint32_t sizeBytes);
    void uploadImageNative(uint64_t bitbltbuf,
                           uint64_t trxpos,
                           uint64_t trxreg,
                           uint64_t trxdir,
                           const uint8_t *data,
                           uint32_t sizeBytes);
    void writeRegister(uint8_t regAddr, uint64_t value);

    const uint8_t *lockDisplaySnapshot(uint32_t &outSize);
    void unlockDisplaySnapshot();
    uint32_t getLastDisplayBaseBytes() const;
    const GSFrameReg &getContextFrame(int index) const
    {
        return m_ctx[(index != 0) ? 1 : 0].frame;
    }
    GSDebugSnapshot getDebugSnapshot() const;
    std::vector<GSDebugHistoryEntry> getDebugHistory() const;
    void clearDebugHistory();
    bool isDebugHistoryPaused() const;
    void setDebugHistoryPaused(bool paused);
    bool getPreferredDisplaySource(GSFrameReg &outSource, uint32_t &outDestFbp) const;
    void latchHostPresentationFrame();
    // The composed display as a GL texture, when the GPU renderer shares the
    // host window's context: the host draws it directly instead of uploading
    // pixels. Returns 0 when the frame is a CPU one (then use
    // copyLatchedHostPresentationFrame). The texture belongs to the renderer
    // and stays valid until it is reused a couple of frames later.
    // outWidth/outHeight are the texture's size; the picture is the
    // outUsedWidth x outUsedHeight rect at its top-left (the renderer's present
    // textures only grow, so after the internal scale drops the rest of the
    // texture still holds an older, larger picture).
    uint32_t latchedHostPresentationGlTexture(uint32_t &outWidth, uint32_t &outHeight, uint32_t &outUsedWidth,
                                              uint32_t &outUsedHeight) const;
    // Counts pictures the backend actually produced, not presents: a repeat
    // present (the game drawing slower than the host presents) does not move it.
    // Hosts use the difference to report what the player sees.
    // The latched picture with what frame interpolation needs (false: none).
    bool latchedHostPicture(HostPicture &out) const;
    uint64_t latchedPresentationFrameId() const { return m_hostPresentationFrameId.load(std::memory_order_relaxed); }

    // Frame interpolation: ask the renderer for a frame synthesized from the last
    // composed one, warped forward by half the last camera motion, and hand back
    // its GL texture (0 when it cannot make one). Blocking - the caller draws it
    // immediately - and only meaningful when the renderer shares the host's
    // context, since the texture is a plain GL id.
    uint32_t synthesizeFrame(float phase, uint32_t &outWidth, uint32_t &outHeight);
    // Non-blocking: request a frame for displayTime (steady_clock seconds);
    // latestSynthesis returns the newest finished one (texture 0 = show the
    // plain picture).
    void requestSynthesis(double displayTime);
    bool latestSynthesis(uint32_t &texture, uint32_t &width, uint32_t &height, uint64_t &seq);
    // The same frame as pixels, when the platform cannot share GL contexts (see
    // gs_gpu_renderer.h). False and an empty buffer when the texture route is used.
    bool latestSynthesisPixels(std::vector<uint8_t> &pixels);

    // Hands the latched frame to the caller (no copy when it is already packed
    // at its width, which the upscaled GPU path always is), so this is not
    // const: it takes the frame.
    bool copyLatchedHostPresentationFrame(std::vector<uint8_t> &outPixels,
                                          uint32_t &outWidth,
                                          uint32_t &outHeight,
                                          uint32_t *outDisplayFbp = nullptr,
                                          uint32_t *outSourceFbp = nullptr,
                                          bool *outUsedPreferred = nullptr,
                                          uint64_t *outFrameId = nullptr);
    bool clearFramebufferContext(uint32_t contextIndex, uint32_t rgba);
    bool clearActiveFramebuffer(uint32_t rgba);
    // The first `height` rows of the buffers the display reads, whatever is being drawn to.
    void clearDisplayedBuffers(uint32_t height, uint32_t rgba);
    uint64_t nativeImageUploadCount() const { return m_nativeImageUploadCount; }
    uint64_t nativePackedGIFPacketCount() const { return m_nativePackedGIFPacketCount; }

    uint32_t consumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes);

    void refreshDisplaySnapshot();

    void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value);
    uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const;

    // Around some packets that come one after another from one thread: the lock
    // is taken once for them all (each packet then only re-enters it), and
    // draws with the same state are handed on together, not packet by packet.
    // Others wait for the lock that long, so a run should be a few packets.
    void beginPacketRun();
    void endPacketRun();
    // After endPacketRun, with no lock held: until the backend has room for more.
    void waitForBackendSpace();

    // The pictures between two of the game's own (ps2_vif1_inbetween.h), drawn
    // beside its own one, each to a layer of the backend's, with the same
    // registers. PS2Memory's InBetweenSink, one to one; from the thread that
    // sends the packets, inside a packet run.
    void beginInBetween(unsigned count, const Vif1ScreenMotion *motion);
    void setInBetweenSource(bool fromVu1);
    void processInBetweenPacket(unsigned picture, const uint8_t *data, uint32_t sizeBytes);
    void endInBetween(unsigned count, bool usable);

private:
    void snapshotVRAM();
    void writeRegisterUnlocked(uint8_t regAddr, uint64_t value);
    void logRegisterWrite(uint8_t regAddr, uint64_t value);
    void writeRegisterPacked(uint8_t regDesc, uint64_t lo, uint64_t hi);
    void setCurrentColor(uint32_t rgba);
    uint32_t processPackedStRgbaqXyzf2(const uint8_t *data, uint32_t offset, uint32_t nloop);
    void stageStripVertices(const uint8_t *qw, uint32_t count);
    void beginTransferUnlocked(uint64_t bitbltbuf, uint64_t trxpos, uint64_t trxreg, uint64_t trxdir);
    void uploadImageNativeUnlocked(uint64_t bitbltbuf,
                                   uint64_t trxpos,
                                   uint64_t trxreg,
                                   uint64_t trxdir,
                                   const uint8_t *data,
                                   uint32_t sizeBytes);
    void vertexKick(bool drawing);

    void recordDebugEventUnlocked(GSDebugHistoryEntry entry);
    GSDebugHistoryEntry makeDebugEventUnlocked(GSDebugEventKind kind) const;
    void recordGifTagDebugEventUnlocked(uint32_t sizeBytes, uint32_t nloop, uint8_t flg, uint32_t nreg);
    void recordRegisterDebugEventUnlocked(uint8_t regAddr, uint64_t value);
    void recordDrawDebugEventUnlocked(int vertexCount);
    void recordTransferDebugEventUnlocked();
    void recordPresentDebugEventUnlocked(uint32_t displayFbp, uint32_t sourceFbp, uint32_t width, uint32_t height, bool usedPreferred);

    void processImageData(const uint8_t *data, uint32_t sizeBytes, bool stable = false);
    bool tryProcessNativeImageUploadPacket(const uint8_t *data, uint32_t sizeBytes);
    GSDrawState buildDrawState(bool halfFieldOffset) const;
    bool halfFieldOffsetActive() const;
    // Brings m_drawBatch.state up to date; true when it may differ from the
    // state the backend was last given.
    bool refreshDrawState();
    void updatePreferredDisplaySourceForDraw(const GSDrawState &state, uint8_t vertexCount, const GSVertex *vertices);
    // Hands the staged primitives to the backend (SubmitDrawRun). Called
    // before every other backend command, before the draw state changes, and
    // before m_stateMutex is released by the entry points that kick vertices
    // (by endPacketRun, inside a run), so the stage is empty whenever the lock
    // is free.
    void flushStagedDraws();
    struct Stage;
    void submitStage(Stage &stage, const GSVertex *vertices);
    void stageFor();
    void flushStagedLayers();
    const GSVertex *movedVertices(unsigned picture);
    void leaveInBetweenPacket(); // back to the game's own packets
    struct StagedDrawFlush
    {
        GS &gs;
        ~StagedDrawFlush()
        {
            if (!gs.m_inPacketRun)
                gs.flushStagedDraws();
        }
    };
    GSPresentationRequest buildPresentationRequestUnlocked() const;


    GSContext &activeContext();

    uint8_t *m_localMemoryStorage = nullptr;
    uint32_t m_localMemorySize = 0u;
    struct GSRegisters *m_privRegs = nullptr;
    mutable Ps2SpinLock m_stateMutex;
    bool m_inPacketRun = false; // only the owner of m_stateMutex touches this
    std::atomic<bool> m_backendFull{false}; // from endPacketRun until the wait is over: the backend stays
    mutable std::mutex m_backendLifetimeMutex;
    mutable std::mutex m_presentationMutex;

    GSContext m_ctx[2];
    GSPrimReg m_prim{};
    GSPrimReg m_primRegister{};
    GSPrimReg m_prmodeRegister{};

    // Kept together and in this order: setCurrentColor writes them as one word.
    uint8_t m_curR = 0x80, m_curG = 0x80, m_curB = 0x80, m_curA = 0x80;
    float m_curQ = 1.0f;
    float m_curS = 0.0f, m_curT = 0.0f;
    uint16_t m_curU = 0, m_curV = 0;
    uint8_t m_curFog = 0;
    uint8_t m_fogR = 0, m_fogG = 0, m_fogB = 0;

    bool m_prmodecont = true;
    bool m_pabe = false;
    uint64_t m_scanmsk = 0;
    uint64_t m_dimx = 0;
    uint64_t m_dthe = 0;
    uint64_t m_colclamp = 0;
    GSTexaReg m_texa{0u, false, 0u};
    GSTexClutReg m_texclut{0u, 0u, 0u};

    GSBitBltBuf m_bitbltbuf{};
    GSTrxPos m_trxpos{};
    GSTrxReg m_trxreg{};
    uint32_t m_trxdir = 3;


    static constexpr int kMaxVerts = 6;
    GSVertex m_vtxQueue[kMaxVerts];
    int m_vtxCount = 0;
    int m_vtxIndex = 0;

    // The draw state of the last submitted primitive. Rebuilt only after a
    // register write that can change it: every primitive used to rebuild the
    // whole state and the backend compared it member by member.
    GSPrimitiveBatch m_drawBatch{};
    bool m_drawStateDirty = true;
    bool m_drawStateSent = false; // m_drawBatch.state went to the current backend
    bool m_drawHalfField = false;  // built with the half-height field offset dropped

    // Primitives kicked but not yet handed to the backend: all drawn with
    // m_drawBatch.state, vertexCount vertices each.
    static constexpr uint32_t kStagedVertices = 384u;
    struct Stage
    {
        // Triangles (vertexCount 3) go as indices: each corner is in `vertices`
        // once, however many triangles of a strip use it.
        GSVertex vertices[kStagedVertices];
        uint16_t indices[kStagedVertices * 3u];
        uint32_t corners = 0u; // of `vertices` in use, for triangles
        uint32_t primitives = 0u;
        uint8_t vertexCount = 0u;
    };
    Stage m_ownStage;
    Stage *m_stage = &m_ownStage; // or a picture in between's, during its packets
    // Where m_vtxQueue's vertices are in the stage (-1: not staged).
    int16_t m_vtxStagedAt[kMaxVerts] = {-1, -1, -1, -1, -1, -1};

    // Corners already seen (place on screen in the high half, depth in the low),
    // by a hash of the place, for settleDepth.
    std::array<uint64_t, 8192> m_seenCorners{};
    uint32_t settleDepth(uint32_t xy, uint32_t z, uint32_t tolerance);
    bool m_stagedStateChanged = false; // since the last SubmitDrawRun or such
    struct InBetween;
    std::unique_ptr<InBetween> m_inBetween; // null until there are such pictures
    bool m_layersOn = false;                // there are now: the backend's layers are in use

    std::vector<uint8_t> m_displaySnapshot;
    std::mutex m_snapshotMutex;
    uint32_t m_lastDisplayBaseBytes = 0;
    GSFrameReg m_preferredDisplaySourceFrame{};
    uint32_t m_preferredDisplayDestFbp = 0;
    bool m_hasPreferredDisplaySource = false;
    // The camera of the picture last copied to the display (frame interpolation).
    Ps2CameraState m_displayCamera{};
    bool m_hasDisplayCamera = false;
    uint64_t m_sceneCameraPos = ~1ull; // stream position of the last scene-camera lookup
    std::vector<uint8_t> m_hostPresentationFrame;
    uint32_t m_hostPresentationWidth = 0;
    uint32_t m_hostPresentationRowPixels = 0; // 0: kHostFrameWidth
    uint32_t m_hostPresentationHeight = 0;
    uint32_t m_hostPresentationDisplayFbp = 0;
    uint32_t m_hostPresentationSourceFbp = 0;
    bool m_hostPresentationUsedPreferred = false;
    bool m_hasHostPresentationFrame = false;
    uint32_t m_hostPresentationGlTexture = 0; // non-zero: a GPU frame (no pixels)
    void *m_hostPresentationGlFence = nullptr;
    uint32_t m_hostPresentationBetween = 0, m_hostPresentationGlBetween[3] = {};
    bool m_hostPresentationFresh = true;
    GSLayerTimes m_hostPresentationBetweenTimes;
    uint32_t m_hostPresentationGlDepth = 0;
    uint32_t m_hostPresentationGlMask = 0;
    uint32_t m_hostPresentationGlScene = 0, m_hostPresentationGlFull = 0;
    uint64_t m_hostPresentationVsyncTick = 0;
    bool m_hostPresentationHasCamera = false;
    Ps2CameraState m_hostPresentationCamera{};
    uint32_t m_hostPresentationGlWidth = 0;
    uint32_t m_hostPresentationGlHeight = 0;
    // Every GS input (packet, register, image upload) bumps the sequence; the
    // frame id only changes when a new picture is actually latched, so the
    // host can skip recomposing and re-uploading a repeat present.
    uint64_t m_gsInputSeq = 0;
    // Sentinel: the first latch always presents.
    uint64_t m_hostPresentationInputSeq = ~0ull;
    // GS input alone does not make a new picture: when drawing the next frame
    // spans a VBlank (slow or few cores), the game is drawing into the hidden
    // buffer and the displayed one is unchanged. A latch is new only when the
    // display setup changed or something wrote into a displayed buffer (or the
    // preferred display source) since the last one. Ranges are local-memory
    // blocks [begin, end), set at each latch; draws compare against them only
    // when the draw state or the ranges change (m_drawHitsDisplay caches it).
    struct BlockRange
    {
        uint32_t begin = 0, end = 0;
    };
    void setDisplayRangesUnlocked(const GSPresentationRequest &request);
    bool rangeHitsDisplay(uint32_t baseBlock, uint32_t bufferWidth, uint8_t psm, uint32_t y0, uint32_t y1) const;
    void refreshDrawHitsDisplay();
    void noteTransferWrite();
    std::array<BlockRange, 3> m_displayRanges{};
    uint32_t m_displayRangeCount = 0;
    bool m_displayRangesChanged = true;
    bool m_drawHitsDisplay = true;
    bool m_displayWritten = true;
    bool m_hasLatchedRequest = false;
    GSPresentationRequest m_latchedRequest{};
    uint32_t m_presentsSinceNew = 0;
    char m_displayWrittenBy[128] = ""; // PS2X_GS_PRESENT_STATS: the first write since the last latch
    std::atomic<uint64_t> m_hostPresentationFrameId{0};
    uint64_t m_nativeImageUploadCount = 0;
    uint64_t m_nativePackedGIFPacketCount = 0;

    static constexpr size_t kDebugHistoryCapacity = 512;
    std::array<GSDebugHistoryEntry, kDebugHistoryCapacity> m_debugHistory{};
    size_t m_debugHistoryWrite = 0;
    size_t m_debugHistoryCount = 0;
    uint64_t m_debugNextSeq = 1;
    uint32_t m_debugFrameIndex = 0;
    uint64_t m_debugLastVsyncTick = UINT64_MAX;
    bool m_debugHistoryPaused = true;

    std::unique_ptr<GSRasterBackend> m_backend;
};

#endif
