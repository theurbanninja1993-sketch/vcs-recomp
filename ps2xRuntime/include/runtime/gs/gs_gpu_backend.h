#pragma once

#include "runtime/gs/gs_backend.h"
#include "runtime/ps2_spinlock.h"

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace gsgpu
{
    class Renderer;
    class GeomPairer;
}

// GS raster backend that renders with the GPU (see docs/gpu-renderer.md).
// Every call is executed in order on a dedicated render thread that owns the
// GL context; calls returning data wait for the render thread.
// Internal resolution the GPU renderer should use (render targets this many
// times the GS size; 0 = no request). Set from the host settings; applied
// between frames. PS2X_GS_SCALE sets the starting value.
extern std::atomic<uint32_t> g_gsGpuScaleRequest;
// Settings > Display > Frame rate. 60 shows only the game's own frames; above
// that the host presents faster and the frames in between are synthesized.
extern std::atomic<uint32_t> g_gsFrameRate;
// True while the host is presenting faster than the game and synthesizing the
// frames in between. The overlay mask is needed then as much as for the blur: a
// synthesized frame must not move the HUD.
extern std::atomic<bool> g_gsFrameInterp;
// "Modern": blur the composed frame along the camera's motion, leaving the
// screen-space overlays (the HUD, the minimap) sharp. Strength is how far the
// smear reaches, in frames of camera motion.
extern std::atomic<bool> g_gsModernBlur;
extern std::atomic<float> g_gsModernBlurStrength;

namespace gsgpu
{
    // Publishes the host window's native GL context (see gl_context.h); call
    // from the main thread once the window exists.
    void publishHostGlContext();
}
// Host window size in pixels, published by the main thread (0 = unknown).
// The upscaled display readback is capped to it.
extern std::atomic<uint32_t> g_gsGpuPresentWidth;
extern std::atomic<uint32_t> g_gsGpuPresentHeight;

// True once the GPU renderer is actually rasterizing. The GPU backend falls
// back to its own CPU path when the GL 4.5 context cannot be created, and that
// fallback has neither texture replacement nor the internal-resolution scale,
// so the settings UI must not claim the features are available.
extern std::atomic<bool> g_gsGpuActive;

// The GL version and renderer the GPU path got ("OpenGL 4.6 (Core Profile) Mesa
// ..."), empty until it starts. Written once at start-up; the settings UI shows
// it, which is the only way to see it on Windows (no console there).
extern char g_gsGpuInfo[160];

class GSGpuBackend final : public GSRasterBackend
{
public:
    GSGpuBackend();
    // The same queue and thread for another renderer (Vulkan) in place of the
    // OpenGL one: everything it is asked happens on the render thread, in order.
    explicit GSGpuBackend(std::unique_ptr<GSRasterBackend> other);
    ~GSGpuBackend() override;

    void Initialize(uint8_t *vram, uint32_t vramSize) override;
    void Reset() override;

    void Submit(const GSPrimitiveBatch &batch) override;
    void SubmitDraw(const GSPrimitiveBatch &batch, bool stateChanged) override;
    void SubmitDrawRun(const GSDrawState &state, uint8_t vertexCount, const GSVertex *vertices,
                       uint32_t primitiveCount, bool stateChanged) override;
    void SubmitIndexedTriangles(const GSDrawState &state, const GSVertex *vertices, uint32_t vertexCount,
                                const uint16_t *indices, uint32_t triangleCount, bool stateChanged) override;
    unsigned MaxLayers() const override;
    void SetLayers(unsigned count, const GSLayerTimes &times) override;
    void SetLayer(unsigned layer) override { m_submitLayer = static_cast<uint8_t>(layer); }
    void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) override;
    void BeginTransfer(const GSTransferCommand &command) override;
    void UploadImage(const uint8_t *data, uint32_t sizeBytes) override;
    void UploadStableImage(const uint8_t *data, uint32_t sizeBytes) override;
    void EndStableImages() override;

    void Flush() override;
    bool QueueFull() const override { return m_queueFull.load(std::memory_order_relaxed); }
    void WaitForSpace() override;
    void TextureFlush() override;
    void Sync(GSSyncReason reason) override;
    PresentationFrame Present(const GSPresentationRequest &request) override;
    bool PollPresentation(PresentationFrame &out) override;

    // Blocking round trip to the render thread (see GSRasterBackend).
    uint32_t SynthesizeFrame(float phase, uint32_t &width, uint32_t &height) override;
    void RequestSynthesis(double displayTime) override;
    bool LatestSynthesis(uint32_t &texture, uint32_t &width, uint32_t &height, uint64_t &seq) override;
    bool LatestSynthesisPixels(std::vector<uint8_t> &pixels) override;

    bool ClearFramebuffer(const GSContext &context, uint32_t rgba) override;
    uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) override;

    uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override;
    void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override;
    void SnapshotVram(std::vector<uint8_t> &out) const override;
    GSTransferSnapshot GetTransferSnapshot() const override;

private:
    // RequestSynthesis / LatestSynthesis: one request in flight at a time.
    std::atomic<bool> m_synthInFlight{false};
    std::mutex m_synthResultMutex;
    uint32_t m_synthResultTexture = 0, m_synthResultWidth = 0, m_synthResultHeight = 0;
    std::vector<uint8_t> m_synthResultPixels; // non-empty when the host gets pixels, not a texture
    bool m_synthResultPixelsValid = false;
    uint64_t m_synthResultSeq = 0;
    enum class CommandType : uint8_t
    {
        State, // draw state for the following Submits
        Submit,    // one primitive in `vertices` (the interpolation pairing path)
        SubmitRun, // runVertices vertices of the batch's vertex stream from runBegin: primitives of vertexCount each
        SubmitIndexed, // those vertices once each, and runIndices indices into them from indexBegin: triangles
        LoadClut,
        BeginTransfer,
        UploadImage,
        TransferImage, // a BeginTransfer and the UploadImage right after it
        SetLayers,     // `layer` of them from here on
        ReleaseChunks, // nothing before this needs the payload's chunks any more
        TextureFlush,
        Call,
    };

    // The big or rare parts of a command. Transfers, uploads and palette loads,
    // tens of thousands a frame in LCS, do without: a payload each was a cache
    // miss or two on either thread.
    struct Payload
    {
        GSDrawState state{};
        std::vector<uint8_t> data; // an upload in several pieces, or a big one
        std::vector<std::unique_ptr<uint8_t[]>> chunks; // ReleaseChunks
        std::function<void()> call;
    };
    // Only with PS2X_INTERP_GEOM=1: the pairing thread matches primitives one
    // command each.
    struct PairedPrimitive
    {
        std::array<GSVertex, 3> vertices{};
        std::array<GSVertex, 3> blended{}; // the in-between positions, if Command::hasBlend
    };
    struct Run // SubmitRun, SubmitIndexed
    {
        uint32_t begin = 0, vertices = 0;
        uint32_t indexBegin = 0, indices = 0; // SubmitIndexed
    };
    struct ClutLoad
    {
        GSTex0Reg tex0{};
        GSTexClutReg texclut{};
    };
    struct Command
    {
        CommandType type = CommandType::Call;
        uint8_t vertexCount = 0;
        bool hasBlend = false;
        uint8_t layer = 0; // SubmitRun, SubmitIndexed: 0 the game's own picture
        uint32_t uploadBytes = 0; // UploadImage, TransferImage
        union
        {
            Run run;
            GSTransferCommand transfer; // BeginTransfer, TransferImage
            ClutLoad clut;              // LoadClut
            GSLayerTimes layers;        // SetLayers
        };
        const uint8_t *uploadData = nullptr; // in a chunk; null: payload->data
        uint64_t uploadHash = 0;             // see finishUploadLocked
        std::unique_ptr<PairedPrimitive> paired; // Submit
        std::unique_ptr<Payload> payload;

        Command() : run() {}
        const uint8_t *upload() const { return uploadData != nullptr ? uploadData : payload ? payload->data.data() : nullptr; }

        static Command make(CommandType type)
        {
            Command command;
            command.type = type;
            command.payload = std::make_unique<Payload>();
            return command;
        }
    };
    // Producer side (under m_pendingMutex): state sent with the last State.
    GSDrawState m_lastState{};
    bool m_haveLastState = false;
    uint8_t m_submitLayer = 0; // of the submissions to come (only the frontend's thread)
    // Render thread: state of the next Submit.
    GSDrawState m_currentState{};
    bool m_stateChanged = true; // a State command since the last Submit

    // Commands collect in a producer-side batch that moves to the render
    // queue every kBatchCommands, or at once when `urgent` (anything that
    // waits for or must promptly reach the render thread).
    void enqueue(Command &&command, bool urgent = false);
    void enqueueLocked(Command &&command, bool urgent = false); // m_pendingMutex held
    void flushPendingLocked(bool urgent = false); // m_pendingMutex held
    void finishUploadLocked(); // m_pendingMutex held
    // Uploaded bytes on their way to the render thread: in chunks that go back
    // with a ReleaseChunks behind the last command that points into them.
    static constexpr uint32_t kChunkBytes = 1u << 20;
    const uint8_t *keepLocked(const uint8_t *data, uint32_t sizeBytes); // at most kChunkBytes
    void releaseChunksLocked();
    void uploadLocked(const uint8_t *kept, const uint8_t *data, uint32_t sizeBytes, uint64_t hash);
    // The images of the current EndStableImages period, by where they are: an
    // image sent again needs neither a copy nor a look at its bytes.
    struct StableImage
    {
        const uint8_t *data = nullptr, *kept = nullptr;
        uint64_t hash = 0;
        uint32_t bytes = 0, period = 0;
    };
    std::vector<StableImage> m_stableImages; // the rest under m_pendingMutex
    uint32_t m_stablePeriod = 1;
    std::vector<std::unique_ptr<uint8_t[]>> m_chunks, m_freeChunks;
    uint32_t m_chunkUsed = 0;
    std::vector<std::unique_ptr<uint8_t[]>> m_spentChunks; // under m_mutex
    void takeSpentLocked(); // both mutexes held
    std::unique_ptr<Payload> takePayloadLocked(); // m_pendingMutex held
    // A command with a payload from the recycled ones (m_pendingMutex held).
    // Payloads are freed on the render thread otherwise, and a free on another
    // thread than the malloc contends for the producer's heap lock: hundreds of
    // state changes and palette loads a frame made that a fifth of the render
    // thread's time.
    Command makeLocked(CommandType type);
    // Runs `fn` on the render thread after everything queued before it.
    void runSync(const std::function<void()> &fn, const char *why = "other") const;
    void renderLoop();
    void execute(Command &command);

    std::unique_ptr<gsgpu::Renderer> m_renderer; // render thread only
    std::unique_ptr<GSRasterBackend> m_other;    // render thread only; m_renderer stays null then
    void executeOther(Command &command);

    // Lockstep interpolation by geometry (PS2X_INTERP_GEOM=1): commands pass
    // through a pairing thread on their way to the render thread, which gives
    // each primitive its in-between position (gsgpu::GeomPairer).
    bool m_pairing = false;
    std::atomic<gsgpu::Renderer *> m_hostRenderer{nullptr}; // set once the render thread has made it
    std::atomic<double> m_hostDisplayTime{0.0};
    uint64_t m_hostSelectSeq = 0;
    std::unique_ptr<gsgpu::GeomPairer> m_pairer; // pairing thread only
    std::thread m_pairThread;
    std::mutex m_pairMutex;
    std::condition_variable m_pairWork, m_pairSpace;
    std::vector<Command> m_pairIn;
    bool m_pairStop = false;
    void pairLoop();
    void toRenderQueue(std::vector<Command> &batch); // m_mutex not held

    // Last frame the render thread presented (Present returns it without
    // waiting; PS2X_GS_GPU_SYNC_PRESENT=1 presents synchronously).
    std::mutex m_frameMutex;
    PresentationFrame m_lastFrame;
    // Bumped whenever m_lastFrame is replaced; m_lastHandedSeq is the one the
    // caller was last given, so PollPresentation knows if it has a newer one.
    uint64_t m_lastFrameSeq = 0, m_lastHandedSeq = 0;

    mutable std::mutex m_mutex;
    mutable std::condition_variable m_workAvailable;
    // The render thread waits on it (under m_mutex): not, for a while (woken
    // only for some work at once), or until there is anything to do.
    enum class RenderWait : uint8_t { No, Briefly, ForAnything };
    RenderWait m_renderWait = RenderWait::No;
    mutable std::condition_variable m_space;
    std::atomic<bool> m_queueFull{false}; // changed under m_mutex
    bool m_urgent = false; // under m_mutex: somebody waits for what is queued
    bool queueFullLocked(size_t times) const; // m_mutex held: at `times` the usual bounds
    mutable std::vector<Command> m_queue;
    // SubmitRun vertices travel beside the commands, one stream per batch (no
    // allocation per run): m_pendingVertices with m_pending, m_queueVertices
    // with m_queue, m_execVertices with the batch the render thread is running.
    mutable std::vector<GSVertex> m_queueVertices;
    std::vector<GSVertex> m_pendingVertices; // under m_pendingMutex
    const GSVertex *m_execVertices = nullptr; // render thread
    // SubmitIndexed's indices, the same way. Relative to their run's first vertex.
    mutable std::vector<uint16_t> m_queueIndices;
    std::vector<uint16_t> m_pendingIndices;
    const uint16_t *m_execIndices = nullptr;
    mutable std::vector<std::unique_ptr<Payload>> m_spentPayloads; // under m_mutex: render thread is done with them
    Ps2LightMutex m_pendingMutex; // the frontend takes it for every small piece of work
    std::vector<Command> m_pending;
    std::vector<std::unique_ptr<Payload>> m_freePayloads; // under m_pendingMutex
    std::atomic<size_t> m_freePayloadsApprox{0}; // its size, for the render thread's cap
    bool m_stop = false;
    std::thread m_thread;
};
