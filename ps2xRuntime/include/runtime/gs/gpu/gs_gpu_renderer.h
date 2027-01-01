#pragma once

#include "runtime/gs/gpu/gs_alpha_range.h"
#include "runtime/gs/gpu/gs_buddy_allocator.h"
#include "runtime/gs/gs_backend.h"
#include "runtime/gs/gpu/gl_context.h"
#include "runtime/gs/gs_texture_replacements.h"
#include "runtime/ps2_camera.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <utility>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class GSCpuBackend;

// GL state calls the state cache skipped (defined in gs_gpu_renderer.cpp).
extern std::atomic<uint64_t> g_gsGpuStateSkips;

namespace gsgpu
{
    // GS rendering state that lives on the GPU backend's render thread.
    //
    // Local memory: a 4 MiB GPU buffer ("VRAM") in the GS's swizzled layout
    // is the reference. Transfers, CLUT loads and texture sampling operate on
    // it directly in shaders. Frame and Z buffers drawn by the GPU live in GL
    // textures ("targets"); each tracks rows it drew that VRAM lacks (resolved
    // into VRAM on demand by a compute pass) and rows VRAM changed since it
    // was filled (reloaded before it is drawn). The CPU copy of local memory
    // (shared with an inner GSCpuBackend, which presents frames) is refreshed
    // from VRAM only when the CPU needs it.
    // Lockstep interpolation by geometry, CPU side (no GL): pairs each
    // primitive with the same one in the previous game frame and gives the
    // in-between positions. Runs on its own thread in the backend, between the
    // GS front end and the render thread (pairing ~110k primitives a frame cost
    // the render thread 16 ms). Frames end at the first draw away from the
    // displayed buffer after its own draws; the render thread publishes the
    // displayed buffer in g_gsGeomDisplayFbp.
    class GeomPairer
    {
    public:
        // Writes the in-between positions into `out` (a copy of `vertices` with
        // x, y, z moved). Returns whether the primitive was paired.
        bool pair(const GSDrawState &state, const GSVertex *vertices, uint8_t count, bool stateChanged, GSVertex *out);

    private:
        struct Prim
        {
            uint64_t key = 0;
            uint8_t count = 0;
            float x[3] = {}, y[3] = {}, q[3] = {};
            double z[3] = {};
        };
        void frameEnded();
        std::vector<Prim> m_cur, m_prev;
        std::vector<int32_t> m_head, m_next;
        uint32_t m_mask = 0;
        uint32_t m_framePrims = 0;
        bool m_sawDisplay = false;
        bool m_pairable = false;
        uint64_t m_stateHash = 0;
        float m_dx = 0.0f, m_dy = 0.0f; // the last confident pairing's motion in this mesh
        bool m_haveD = false;
        std::vector<uint8_t> m_used; // m_prev entries already paired this frame
        int32_t m_lastMatch = -1;
        // This frame's paired corners, by exact screen position, and how far
        // they moved back: unpaired pieces (ground the game re-cut this frame)
        // share corners with paired neighbours and move with them.
        struct Corner
        {
            uint32_t key = 0; // 0 = empty
            float dx = 0.0f, dy = 0.0f;
            float qr = 1.0f; // in-between q / this frame's q
            float dz = 0.0f;
        };
        float m_qr = 1.0f; // the mesh's last pairing's q ratio
        // Camera motion from paired perspective corners: for still geometry,
        // the previous frame's (x*w, y*w, w, z*w) is a linear map of this
        // frame's (x*w, y*w, w, 1). Fitted per mesh (and per frame as a
        // fallback), it places corners that have no pairing.
        struct CamFit
        {
            double n[16] = {}, b[16] = {}, a[16] = {};
            uint32_t count = 0, solvedAt = 0;
            bool ok = false;
            void reset() { *this = CamFit{}; }
            void add(const double v[4], const double target[4]);
            bool solve();
        };
        CamFit m_meshFit, m_frameFit;
        double m_frameA[16] = {};
        bool m_haveFrameA = false;
        std::vector<Corner> m_corners;
        uint64_t m_inOrder = 0, m_fitted = 0;
        uint64_t m_confident = 0, m_ambiguous = 0, m_unpaired = 0, m_frames = 0;
        double m_ms = 0.0;
    };
    extern std::atomic<uint32_t> g_gsGeomDisplayFbp[2];

    class Renderer
    {
    public:
        Renderer();
        ~Renderer();

        void initialize(uint8_t *vram, uint32_t vramSize);
        void reset();

        void submit(const GSPrimitiveBatch &batch);
        // As submit, without the batch copy: `stateChanged` false says `state` is
        // the one the previous call had, so the batch key is not rebuilt.
        // `blended`: lockstep interpolation's in-between positions of the same
        // vertices (GeomPairer), drawn into the shadow targets; nullptr for none.
        void submitPrimitive(const GSDrawState &state, const GSVertex *vertices, uint8_t vertexCount, bool stateChanged,
                             const GSVertex *blended = nullptr);
        // `count` primitives of `perPrimitive` vertices each, all with `state`:
        // the same as that many submitPrimitive calls (stateChanged on the first).
        void submitPrimitives(const GSDrawState &state, const GSVertex *vertices, uint8_t perPrimitive, size_t count,
                              bool stateChanged, unsigned layer = 0u);
        // Triangles as indices into vertices given once each (Gouraud only).
        void submitIndexed(const GSDrawState &state, const GSVertex *vertices, uint32_t vertexCount, const uint16_t *indices,
                           uint32_t indexCount, bool stateChanged, unsigned layer = 0u);
        // Pictures drawn beside the game's own, each to its own copy of every
        // target: so many from here on (0: the game's own only). What is drawn
        // while there are any is in all of them, as submitted for each.
        static constexpr unsigned kMaxLayers = 3u;
        void setLayers(unsigned count, const GSLayerTimes &times);
        void appendPrimitive(const GSDrawState &state, const GSVertex *vertices, uint8_t vertexCount);
        void loadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut);
        void beginTransfer(const GSTransferCommand &command);
        // hash: XXH3 of the data if the caller has it, else 0.
        void uploadImage(const uint8_t *data, uint32_t sizeBytes, uint64_t hash = 0u);
        // beginTransfer and uploadImage of the image's first piece in one.
        void transferImage(const GSTransferCommand &command, const uint8_t *data, uint32_t sizeBytes, uint64_t dataHash);
        void textureFlush();

        // Brings CPU local memory up to date with the GPU.
        void syncLocalMemory();
        PresentationFrame present(const GSPresentationRequest &request);
        // The newest asynchronous presentation readback not handed over yet, if
        // any (see m_readbackRing). Render thread.
        bool collectPendingReadback(PresentationFrame &frame);
        // Frame interpolation: warp the last composed frame forward by half the
        // last camera motion and write it into its own texture, leaving the
        // overlays alone. Returns the texture (0 if it cannot make one). Called
        // from the render thread, through the backend.
        GLuint synthesizeHostFrame(float phase, uint32_t &outWidth, uint32_t &outHeight);
        // The same, with the phase taken for displayTime (steady_clock seconds).
        GLuint synthesizeHostFrameAt(double displayTime, uint32_t &outWidth, uint32_t &outHeight)
        {
            m_synthDisplayTime = displayTime;
            const GLuint texture = synthesizeHostFrame(-1.0f, outWidth, outHeight);
            m_synthDisplayTime = 0.0;
            return texture;
        }
        // The synthesized frame as pixels, for a host that cannot see our textures.
        // `valid` is false whenever the texture route was used instead.
        std::vector<uint8_t> &synthPixels(uint32_t &outWidth, uint32_t &outHeight, bool &valid)
        {
            outWidth = m_synthPixelsWidth;
            outHeight = m_synthPixelsHeight;
            valid = m_synthPixelsValid;
            return m_synthPixels;
        }
        // Lockstep interpolation: the picture the host shows at displayTime
        // (steady_clock seconds) - the previous one, the in-between one or the
        // newest - chosen from what the render thread last published. Any
        // thread; no render-thread round trip, so the host never waits on a
        // busy render queue. False: nothing to show yet.
        bool geomHostSelect(double displayTime, uint32_t &texture, uint32_t &width, uint32_t &height);
        bool clearFramebuffer(const GSContext &context, uint32_t rgba);
        uint32_t consumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes);

        uint32_t readVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y);
        void writeVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value);
        void snapshotVram(std::vector<uint8_t> &out);
        GSTransferSnapshot transferSnapshot();

        [[nodiscard]] bool gpuAvailable() const { return m_gpu; }

        // Internal resolution: render targets are `scale` times the GS size
        // in each direction (1 = native). Changing it rebuilds the targets
        // from local memory.
        void setScale(uint32_t scale);

    private:
        struct Target
        {
            bool depth = false;
            uint32_t block = 0; // base address in 256-byte blocks
            uint32_t bw = 0;    // buffer width in 64-pixel units
            uint8_t psm = 0;
            uint32_t width = 0, height = 0;
            // Rows [0, usedRows) have been drawn or are about to be; the texture
            // only mirrors memory there, and [beginByte, endByte) covers them.
            uint32_t usedRows = 0;
            uint32_t beginByte = 0, endByte = 0;
            GLuint texture = 0;
            GLuint loadFramebuffer = 0; // the texture alone, for load passes
            // Screen-space overlay mask (the HUD, the minimap): 1 where a
            // primitive with no perspective (q == 1) was drawn. The compose reads
            // it so the motion blur and interpolation can leave those pixels
            // alone - they do not move with the camera. Lazily created.
            GLuint maskTexture = 0;
            GLuint maskFramebuffer = 0;
            uint64_t maskFrame = ~0ull; // frame the mask was last cleared for
            // Rows the GPU drew that VRAM lacks, and rows whose texture
            // contents are stale (VRAM changed). A target never has both.
            uint32_t dirtyY0 = ~0u, dirtyY1 = 0;
            uint32_t staleY0 = ~0u, staleY1 = 0;
            uint64_t drawSeq = 0; // last draw into it, to order overlapping resolves
            // Interpolation by geometry, lockstep: the same target as the
            // in-between frame draws it (same format and size).
            GLuint shadowTexture = 0;
            // With layers: all of them, the game's own first. `texture` is then a
            // view of that one, and these are of the others.
            GLuint array = 0;
            GLuint layerTexture[kMaxLayers] = {};
            GLuint loadAllFramebuffer = 0; // `array`
            // The others lack what was drawn while there were no layers.
            bool layersStale = true;
            unsigned layersDrawn = 0; // by the last draw

            [[nodiscard]] bool gpuDirty() const { return dirtyY0 <= dirtyY1; }
            [[nodiscard]] bool stale() const { return staleY0 <= staleY1; }
        };

        struct Vertex
        {
            float x, y;
            float z; // GS depth steps, with a fraction where the game gave one
            uint32_t rgba;
            float s, t, q;
            float fog;
        };
        // Vertices are written right after the list grows: growing does not zero them.
        template <typename T>
        struct UninitializedAllocator : std::allocator<T>
        {
            template <typename U>
            struct rebind
            {
                using other = UninitializedAllocator<U>;
            };
            UninitializedAllocator() = default;
            template <typename U>
            UninitializedAllocator(const UninitializedAllocator<U> &) noexcept {}
            template <typename U>
            void construct(U *p) noexcept { ::new (static_cast<void *>(p)) U; }
            template <typename U, typename... Args>
            void construct(U *p, Args &&...args) { ::new (static_cast<void *>(p)) U(std::forward<Args>(args)...); }
        };
        using VertexList = std::vector<Vertex, UninitializedAllocator<Vertex>>;

        // Everything that selects GL state / uniforms for a draw.
        struct DrawKey
        {
            uint32_t frameBlock, frameBw, framePsm, fbmsk;
            uint32_t zBlock, zPsm, zmask, zte;
            int32_t scissor[4];
            uint64_t test, alpha, clamp, tex1, fba;
            uint32_t tme, fge, abe, pabe;
            uint32_t tbp0, tbw, tpsm, tw, th, tcc, tfx, cbp, cpsm, csm, csa;
            uint64_t clutVersion;
            uint32_t ta0, ta1, aem;
            uint32_t fogColor;
            uint32_t linear;
            bool operator==(const DrawKey &other) const;
        };
        DrawKey buildDrawKey(const GSDrawState &state) const;

        // Uniform values, cached per program and indexed by location so the
        // lookup is a vector index rather than a map probe on the hot path.
        // Uniforms are per-program (glProgramUniform*), so a cached value is
        // only invalidated by another glProgramUniform on the same program -
        // nothing outside the renderer can touch these.
        enum class UniformKind : uint8_t { Int, Uint, Float };
        struct UniformSlot
        {
            uint8_t valid = 0;
            uint8_t count = 0;
            UniformKind kind = UniformKind::Int;
            uint32_t bits[4] = {};
        };
        struct Program
        {
            GLuint id = 0;
            std::unordered_map<const char *, GLint> locations;
            std::vector<UniformSlot> uniforms;
        };
        // Sets a uniform only if it differs. Bit comparison, so floats compare
        // exactly (the same value is stored bit-identically).
        void setUniformBits(Program &program, GLint location, UniformKind kind, uint32_t count, const uint32_t *bits);
        void setUniform1i(Program &p, GLint l, int32_t v) { const uint32_t b[1] = {static_cast<uint32_t>(v)}; setUniformBits(p, l, UniformKind::Int, 1, b); }
        void setUniform2i(Program &p, GLint l, int32_t a, int32_t c) { const uint32_t b[2] = {static_cast<uint32_t>(a), static_cast<uint32_t>(c)}; setUniformBits(p, l, UniformKind::Int, 2, b); }
        void setUniform4i(Program &p, GLint l, int32_t a, int32_t c, int32_t d, int32_t e) { const uint32_t b[4] = {static_cast<uint32_t>(a), static_cast<uint32_t>(c), static_cast<uint32_t>(d), static_cast<uint32_t>(e)}; setUniformBits(p, l, UniformKind::Int, 4, b); }
        void setUniform1ui(Program &p, GLint l, uint32_t a) { const uint32_t b[1] = {a}; setUniformBits(p, l, UniformKind::Uint, 1, b); }
        void setUniform2ui(Program &p, GLint l, uint32_t a, uint32_t c) { const uint32_t b[2] = {a, c}; setUniformBits(p, l, UniformKind::Uint, 2, b); }
        void setUniform3ui(Program &p, GLint l, uint32_t a, uint32_t c, uint32_t d) { const uint32_t b[3] = {a, c, d}; setUniformBits(p, l, UniformKind::Uint, 3, b); }
        void setUniform4ui(Program &p, GLint l, uint32_t a, uint32_t c, uint32_t d, uint32_t e) { const uint32_t b[4] = {a, c, d, e}; setUniformBits(p, l, UniformKind::Uint, 4, b); }
        void setUniform1f(Program &p, GLint l, float v) { uint32_t b[1]; std::memcpy(b, &v, 4); setUniformBits(p, l, UniformKind::Float, 1, b); }
        void setUniform2f(Program &p, GLint l, float a, float c) { uint32_t b[2]; std::memcpy(b, &a, 4); std::memcpy(b + 1, &c, 4); setUniformBits(p, l, UniformKind::Float, 2, b); }
        void setUniform3f(Program &p, GLint l, float a, float c, float d) { uint32_t b[3]; std::memcpy(b, &a, 4); std::memcpy(b + 1, &c, 4); std::memcpy(b + 2, &d, 4); setUniformBits(p, l, UniformKind::Float, 3, b); }
        void setUniform4f(Program &p, GLint l, float a, float c, float d, float e) { uint32_t b[4]; std::memcpy(b, &a, 4); std::memcpy(b + 1, &c, 4); std::memcpy(b + 2, &d, 4); std::memcpy(b + 3, &e, 4); setUniformBits(p, l, UniformKind::Float, 4, b); }

        void initGpuObjects();
        // Clears every program's cached uniform values. initGpuObjects() only
        // reassigns .id, so a recreated context would otherwise keep values
        // cached against the old program objects and skip setting them.
        void clearUniformCaches()
        {
            for (Program &p : m_draws)
                p.uniforms.clear();
            for (Program *p : {&m_loadColor, &m_loadDepth, &m_resolve, &m_hostToLocal, &m_localToLocal,
                               &m_clutLoad, &m_compose, &m_mask, &m_maskCopy, &m_blur, &m_synth})
                p->uniforms.clear();
        }
        // Draws what has been submitted so far.
        void flushBatch();
        // The vertices since the last call are complete: they had one state and
        // one texture. Most of them join the run of draws under way (m_run),
        // which is one draw for the GPU. To be called before the memory they
        // read their texture from, or the palette, changes; what depends on
        // render targets needs flushBatch.
        void closePart();
        bool mergePart();
        void drawPart();
        void drawRun();
        void markDrawn(bool depthWritten);
        bool runDraws(uint32_t beginByte, uint32_t endByte) const;
        int32_t lastRow(float y) const;
        void bindRings();

        // ---- Layers (setLayers)
        // Pending vertices of the pictures beside the game's own, with m_key's
        // state as m_vertices and m_indices are. The top bits of their fog say
        // which layer.
        struct LayerPart
        {
            VertexList vertices;
            std::vector<uint16_t> indices;
        };
        LayerPart m_layerPart[kMaxLayers];
        size_t m_layerVertices = 0; // in all of them
        unsigned m_layers = 0;      // drawn now
        GSLayerTimes m_layerTimes;  // of the last ones
        unsigned m_layerRoom = 0;   // what the targets are made for
        unsigned m_layersIdle = 0;  // presents since they were wanted
        bool m_layeredDraws = false; // the vertex shader can choose the layer
        bool m_drawsAllLayers = false; // applyDrawState has bound all of them
        size_t pendingVertices() const { return m_vertices.size() + m_layerVertices; }
        // While it lives, m_vertices and m_indices are the layer's.
        class LayerScope
        {
        public:
            LayerScope(Renderer &renderer, unsigned layer);
            ~LayerScope();

        private:
            Renderer &m_renderer;
            unsigned m_layer;
            size_t m_first = 0;
        };
        void remakeTargets(unsigned layers);
        void destroyPresentLayers();
        void checkLayers(uint32_t width, uint32_t height, uint32_t between);
        void freshenLayers(Target &target);
        GLuint framebufferOf(GLuint color, GLuint depth);
        void drawLayers(bool readsTarget);
        void uploadPart();
        unsigned m_submitLayer = 0;       // submitPrimitive's
        uint64_t m_statLayerCopies = 0;
        // Creates the target's overlay mask if needed and clears it once per
        // frame; returns its framebuffer (0 if the target cannot have one).
        GLuint ensureTargetMask(GL &gl, Target &target);
        // Draws the pending batch into the target's overlay mask.
        void drawAlphaBatch(GLint first, const VertexList &vertices, const std::vector<uint16_t> &indices);
        // Corners `begin`.. of the batch in the vertex buffer: m_vertices in
        // order, or by m_indices when there are any.
        void drawBatch(GLsizei begin, GLsizei count);
        void clearBatch();
        // Batches with indices hold at most 65536 vertices: starts another one
        // (same key) if `count` more do not fit.
        void indexedRoom(const GSDrawState &state, size_t count);
        // Vertices from `first` on were added in drawing order: their indices,
        // if the batch has any.
        void indexInOrder(size_t first);
        void drawOverlayMask(GL &gl, Target &target);
        // Draws the pending batch into the destination's overlay mask, sampling
        // the source's mask: a screen-space copy of one target into another
        // carries the overlays with it.
        void drawMaskCopy(GL &gl, Target &dst, Target &src);
        void applyDrawState(const DrawKey &key, const GSDrawState &state);
        void snapshotSceneDepth();

        // ---- Frame interpolation by geometry (PS2X_INTERP_GEOM=1, opt-in for now;
        // see the definitions). Recording on the render thread, replay on a
        // worker renderer with its own thread and GL context.
    public:
        struct RecCmd
        {
            uint8_t type = 0; // RecPrim, RecClut, RecTransfer, RecUpload
            uint8_t count = 0;
            uint32_t state = 0;    // RecPrim: index into states
            uint32_t a = 0, b = 0; // RecClut/RecTransfer: index; RecUpload: offset, size
            uint64_t key = 0;      // RecPrim: identity for pairing
            std::array<GSVertex, 3> v{};
        };
        enum : uint8_t { RecPrim = 0, RecClut = 1, RecTransfer = 2, RecUpload = 3 };
        struct Recording
        {
            std::vector<RecCmd> cmds;
            std::vector<GSDrawState> states;
            std::vector<std::pair<GSTex0Reg, GSTexClutReg>> cluts;
            std::vector<GSTransferCommand> transfers;
            std::vector<uint8_t> data;
            uint32_t prims = 0;
            void clear()
            {
                cmds.clear();
                states.clear();
                cluts.clear();
                transfers.clear();
                data.clear();
                prims = 0;
            }
        };
    private:
        // One frame on its way to the worker: where its replay starts, and its
        // commands in chunks as the game draws it (under m_geomMutex).
        struct GeomStream
        {
            GSPresentationRequest request{};
            GLuint snapshot = 0;   // local memory as the frame began
            void *fence = nullptr; // GLsync: the snapshot copy is done
            uint64_t seq = 0;      // the frame's number (m_geomEndedSeq once it ends)
            std::deque<Recording> chunks;
            bool done = false;
        };
        bool geomInterp() const;
        void geomRecordPrim(const GSDrawState &state, const GSVertex *vertices, uint8_t count, bool stateChanged);
        void geomFlushChunk();
        void geomFrameEnded();
        void geomOnPictureChange();
        void startGeomWorker();
        void stopGeomWorker();
        void geomWorkerStream(Renderer &owner, GeomStream &stream);
        bool geomCompose(const GSPresentationRequest &request, uint32_t &width, uint32_t &height, bool shadow);
        void ensureSynthRing(uint32_t rw, uint32_t rh);
        bool m_isGeomWorker = false;
        // Lockstep (PS2X_INTERP_GEOM=1): every batch is drawn a second time,
        // into shadow copies of the targets, with each primitive halfway
        // between where it was in the previous frame and where it is now.
        int geomMode() const; // 0 off, 1 lockstep, 2 worker replay
        GLuint shadowTextureOf(Target &target);
        GLuint shadowFramebufferFor(Target &color, Target *depth);
        GLuint shadowFeedbackCopy(Target &target);
        void drawShadowBatch();
        void appendTriangles(const GSDrawState &state, const GSVertex *vertices, uint8_t perPrimitive, size_t count, VertexList &out);
        void appendCorners(const GSDrawState &state, const GSVertex *vertices, size_t count, VertexList &out);
        const float *fogTable(); // gsVertexFog of 0..255
        float m_fogTable[256] = {};
        float m_fogTableScale = -1.0f, m_fogTableBias = 0.0f;
        void appendPrimitiveTo(const GSDrawState &state, const GSVertex *vertices, uint8_t vertexCount, VertexList &out);
        // The batch key part of submitPrimitive: flushes the batch when the key changes.
        void prepareSubmitKey(const GSDrawState &state, bool stateChanged);
        uint64_t m_lsShadowDraws = 0; // shadow batches drawn since the last picture change
        void *m_geomMidFence[2] = {}; // the two newest in-between pictures' fences (one may still be checked)
        struct GeomHostView // under m_geomMutex
        {
            GLuint cur = 0, prev = 0, mid = 0;
            void *midFence = nullptr; // GLsync: the in-between picture is drawn (render thread deletes it)
            uint32_t width = 0, height = 0;
            double pairTime = 0.0, interval = 1.0 / 60.0;
        } m_geomHost;
        VertexList m_shadowVertices;
        std::unordered_map<uint64_t, GLuint> m_shadowFramebuffers;
        GLuint m_shadowFeedback = 0;
        uint32_t m_shadowFeedbackWidth = 0, m_shadowFeedbackHeight = 0;
        Recording m_rec;                    // the chunk being recorded
        uint32_t m_recFramePrims = 0;       // primitives in the frame so far
        bool m_recStatePending = true;      // the next primitive starts a new state
        std::shared_ptr<GeomStream> m_geomStream;            // the frame being fed
        std::deque<std::shared_ptr<GeomStream>> m_geomStreams; // to the worker (m_geomMutex)
        GSPresentationRequest m_geomRequest{};
        bool m_geomHaveRequest = false;
        uint64_t m_geomEndedSeq = 0, m_geomShownSeq = 0;
        double m_geomPairTime = 0.0;
        double m_geomInterval = 1.0 / 60.0; // between pictures (lockstep)
        static constexpr int kGeomSnaps = 8;
        GLuint m_geomSnap[kGeomSnaps] = {};
        int m_geomSnapNext = 0;
        std::thread m_geomThread;
        std::mutex m_geomMutex;
        std::condition_variable m_geomCv;
        bool m_geomStop = false;
        std::atomic<bool> m_geomWorkerFailed{false};
        GLuint m_geomPubTexture = 0; // the worker's newest in-between frame (worker's texture)
        void *m_geomPubFence = nullptr; // GLsync: it is drawn
        uint32_t m_geomPubWidth = 0, m_geomPubHeight = 0;
        uint64_t m_geomPubSeq = 0;
        GLuint m_geomCurTex[2] = {}, m_geomCurFbo[2] = {}; // the newest picture, for the host
        GLuint m_geomCurTexture = 0, m_geomPrevTexture = 0;
        uint32_t m_geomCurWidth = 0, m_geomCurHeight = 0;
        int m_geomCurIndex = 0;
        GLuint m_geomTexture = 0, m_geomFramebuffer = 0; // worker: the composed replay
        std::vector<RecCmd> m_wPrev;           // worker: the previous frame's primitives
        std::vector<int32_t> m_wHead, m_wNext; // worker: their identities, hashed
        uint32_t m_wMask = 0;
        uint64_t m_wPrevSeq = ~0ull;
        void *m_synthFence[6] = {};            // worker: each ring texture's "drawn" fence (kSynthRing)
        uint32_t m_geomWidth = 0, m_geomHeight = 0;
        uint32_t m_geomMidWidth = 0, m_geomMidHeight = 0;
        GLint uniform(Program &program, const char *name);

        Target &colorTarget(const GSFrameReg &frame);
        Target &depthTarget(const GSZbufReg &zbuf, uint32_t bw);
        Target &findOrCreateTarget(bool depth, uint32_t block, uint32_t bw, uint8_t psm);
        GLuint framebufferFor(const Target &color, const Target *depth);
        void loadRows(Target &target, uint32_t y0, uint32_t rows); // VRAM -> texture
        void resolveTarget(Target &target);                        // texture -> VRAM (dirty rows)
        // Before VRAM [begin, end) is read: resolve targets drawn there.
        void resolveRange(uint32_t beginByte, uint32_t endByte);
        // After VRAM [begin, end) changed: targets there are stale.
        void vramWroteRange(uint32_t beginByte, uint32_t endByte);
        // Before the GPU draws rows [drawY0, drawY1] of `target`: refresh
        // it, and retire other targets aliasing that memory.
        void prepareTargetForDraw(Target &target, int32_t drawY0, int32_t drawY1);
        // Mirror more rows of `target` (fetched from VRAM).
        void growTarget(Target &target, uint32_t needRows);
        // Memory bytes holding rows [y0, y1] of `target` (whole page rows).
        void rowsToBytes(const Target &target, uint32_t y0, uint32_t y1, uint32_t &begin, uint32_t &end) const;
        // Rows of `target` (within its used rows) stored in [begin, end).
        bool bytesToRows(const Target &target, uint32_t begin, uint32_t end, uint32_t &y0, uint32_t &y1) const;
        void markStaleRows(Target &target, uint32_t beginByte, uint32_t endByte);
        // Reloads the stale rows within [needY0, needY1] (all of them by
        // default); the rest stay stale until something needs them.
        void loadStaleRows(Target &target, uint32_t needY0 = 0u, uint32_t needY1 = ~0u);
        // Colour target a draw can sample directly (instead of local memory)
        // for texture TBP0/TBW/PSM covering `rows`; brought up to date.
        Target *textureSourceTarget(uint32_t tbp0, uint32_t tbw, uint32_t tpsm, uint32_t rows, uint32_t needY0,
                                    uint32_t needY1);
        // Scaled copy of `target` for draws sampling the target they render to.
        GLuint feedbackCopy(const Target &target, GLuint layer = 0u);
        // High-resolution version of the CPU-composed presentation frame.
        void upscalePresentation(const GSPresentationRequest &request, PresentationFrame &frame);
        void applyPendingScale();
        void destroyTargets();

        // Texture replacement (PCSX2-format packs, gs_texture_replacements.h):
        // texture memory is hashed from the CPU copy of local memory, kept in
        // step with uploads while a pack is loaded; replacement images load
        // on a worker thread and are sampled in place of the GS texture.
        // On the GPU they are layers of array textures, one array for every
        // shape (format, size, mip levels), so that draws with different ones
        // can go out as one (mergePart).
        struct PackPicture
        {
            uint16_t array = 0; // index in m_packArrays + 1; 0: none
            uint16_t layer = 0;
            uint8_t alphaLow = 0, alphaHigh = 255; // of its texels
            explicit operator bool() const { return array != 0u; }
        };
        struct PackArray
        {
            GLuint texture = 0;
            uint32_t format = 0, width = 0, height = 0, levels = 0;
            uint32_t layers = 0, used = 0; // there are, and taken from the start so far
            std::vector<uint16_t> free;    // of those, given back
        };
        std::vector<PackArray> m_packArrays;
        // Files the preload brings, by size: how large to make an array.
        std::unordered_map<uint64_t, uint32_t> m_packExpected;
        static constexpr uint32_t kPackLayerBits = 13u; // in a run's vertices
        uint32_t m_packMaxLayers = 0;
        PackPicture addPackPicture(const gsrepl::Image &image);
        void removePackPicture(const PackPicture &picture);
        bool resizePackArray(PackArray &array, uint32_t layers); // or makes it
        void forgetPackTexture(GLuint texture);
        // The texture units for the arrays of a run, each with a way to read
        // (m_replSamplers). A run keeps those it uses (Run::packUnits).
        static constexpr uint32_t kPackUnits = 16u, kPackFirstUnit = 6u;
        struct PackUnit
        {
            uint16_t array = 0;
            uint8_t sampler = 0;
            uint64_t lastUse = 0;
            GLuint texture = ~0u, boundSampler = ~0u; // what is bound there now
        };
        PackUnit m_packUnits[kPackUnits];
        uint32_t m_packUnitCount = 0; // the draw program has; 0: no pack loaded, or no runs of its pictures
        uint64_t m_packUnitUse = 0;
        int packUnit(uint16_t array, uint8_t sampler); // -1: the run uses all of them
        void bindPackUnits();
        void buildDrawProgram(uint32_t packUnits);
        // The game's draws, by where their texture comes from: one program that
        // can do all of it makes every pixel pay for the worst of it (registers).
        // Any: local memory or a replacement image; None: untextured; Target:
        // another render target; Pool: decoded textures and runs of draws.
        enum DrawKind : uint32_t { kDrawAny, kDrawNone, kDrawTarget, kDrawPool, kDrawKinds };
        struct Replacement
        {
            PackPicture picture;
            bool requested = false;
            bool preload = false; // queued by the preload (counted in m_replPreloadBytes until uploaded)
            uint64_t stamp = 0;   // the file's stamp the texture was loaded from
        };
        struct HashedTexture
        {
            uint64_t generation = 0; // 1 + sum of its pages' write generations when hashed
            uint64_t hash = 0;
            // The replacement this texture resolves to for this generation, and
            // whether that is settled. The same texture is drawn thousands of
            // times, and re-finding it in both replacement maps on every draw was
            // the pack's per-draw cost. A texture whose load has only been
            // *requested* is deliberately left unresolved, so its id is picked up
            // when the worker delivers it.
            PackPicture replacement;
            bool resolved = false;
        };
        void updateReplacements(); // between frames: a new set of packs
        bool replacementsActive() const { return m_replIndex && !m_replIndex->files.empty(); }
        PackPicture replacementTexture(const GSDrawState &state);
        // Decoded-texture cache: a texture read from local memory, decoded on
        // the CPU from its copy of local memory (kept while replacements are
        // active) and held as an R32UI GL texture of packed RGBA texels, keyed
        // by its bytes and decode parameters. The draw shader then fetches a
        // texel with one texture read instead of swizzle, overlay, VRAM and
        // palette lookups; the filtering math is unchanged, so the result is
        // the same. 0: not cached (the draw reads local memory as before).
        // PS2X_GS_GPU_TEX_CACHE=0 turns it off.
        // They live in one buffer (m_texelBuffer), so that draws with different
        // textures can go out as one (mergePart); PS2X_GS_TEXEL_POOL=0: in GL
        // textures of their own.
        struct DecodedTexture;
        const DecodedTexture *decodedTexture(const GSDrawState &state, uint32_t begin, uint32_t end);
        void clearDecodedTextures();
        struct DecodedTexture
        {
            GLuint texture = 0;               // without the pool
            uint32_t place = 0;               // in the pool, in units
            uint8_t order = 0;                // its size there
            uint8_t alphaLow = 0, alphaHigh = 255; // of its texels
            uint32_t bytes = 0;
            uint64_t lastUse = 0; // m_presentIndex
            uint64_t check = 0;   // hash of the decoded texels (PS2X_GS_GPU_TEX_CACHE_VERIFY)
            uint64_t checkBytes = 0;
        };
        std::unordered_map<uint64_t, DecodedTexture> m_decoded;
        size_t m_decodedBytes = 0;
        static constexpr uint32_t kTexelUnit = 64u; // texels per unit of the pool
        GLuint m_texelBuffer = 0;
        BuddyAllocator m_texelRoom;
        // Doubles the pool, if it may get that large.
        bool growTexels(size_t budget);
        void forgetDecoded(DecodedTexture &entry);
        // Per 256-byte block of the CPU copy: content hash, and m_writeSeq + 1
        // when it was taken (0: none). Stale once m_blockWriteSeq reaches it.
        std::vector<uint64_t> m_blockHash = std::vector<uint64_t>(16384, 0u);
        std::vector<uint64_t> m_blockHashSeq = std::vector<uint64_t>(16384, 0u);
        std::vector<uint64_t> m_decodeHashes;
        std::vector<uint32_t> m_hashKeep; // blocks an identical re-upload leaves hashed
        std::vector<uint32_t> m_decodeBuffer;
        uint64_t m_statDecodeHits = 0, m_statDecodeMisses = 0, m_statDecodeSkips = 0;
        // Whether a texture capture (gsTextureCaptureRequest) wants this key.
        bool captureKeyRequested(const gsrepl::Key &key);
        std::vector<gsrepl::Key> m_captureKeys;
        uint64_t m_captureGeneration = ~0ull;
        // PS2X_TEXREPL_DUMP=<dir>: write every texture the matcher sees as a
        // PNG named by its replacement key (<tex0Hash>-<clutHash>-<bits>.png),
        // the same naming PCSX2 uses. For authoring packs (e.g. button-prompt
        // sets); the RGBA expansion is best effort for identification.
        void dumpReplacementTexture(const GSDrawState &state, const gsrepl::Key &key);
        // The texture as the game drew it, as RGBA (dumps and captures).
        bool decodeReplacementTexture(const GSDrawState &state, std::vector<uint8_t> &rgba, int &width, int &height);
        uint64_t hashTextureMemory(const GSDrawState &state);
        uint64_t hashClut(const GSDrawState &state);
        // CPU-copy bookkeeping for [begin, end): a write happened; `cpuStale`:
        // only VRAM holds it (GPU writes) until the next readback.
        // `blocks`: also stamp every 256-byte block of the range in m_blockWriteSeq
        // (a whole-image upload stamps just its own blocks instead).
        void markPagesWritten(uint32_t beginByte, uint32_t endByte, bool cpuStale, bool blocks = true);
        void replacementWorker();
        void uploadLoadedReplacements();
        void stopReplacementWorker();

        // CPU copy of local memory <-> VRAM.
        void readbackVram();
        void uploadVram(uint32_t beginByte, uint32_t endByte);
        void dispatchHostToLocal(const uint8_t *data, uint32_t pixels, uint32_t streamBytes);
        void dispatchLocalToLocal(const GSTransferCommand &command);

        GLContext m_context;
        bool m_gpu = false;
        std::unique_ptr<GSCpuBackend> m_cpu; // presentation, local->host transfers
        uint8_t *m_vram = nullptr;

        std::shared_ptr<const gsrepl::Index> m_replIndex;
        uint64_t m_replVersion = 0;
        std::unordered_map<gsrepl::Key, Replacement, gsrepl::KeyHash> m_replacements;
        std::unordered_map<uint64_t, HashedTexture> m_textureHashes;
        // The key bits (format, size, TEXA) of every replacement file, sorted.
        // The lookup needs all of the key to match, so a texture whose bits are
        // not here cannot have a replacement and is not hashed at all.
        std::vector<uint32_t> m_replBits;
        bool replacementBitsPossible(uint32_t bits) const;
        std::unordered_set<gsrepl::Key, gsrepl::KeyHash> m_dumpedTextures; // PS2X_TEXREPL_DUMP
        std::vector<uint32_t> m_pageGeneration = std::vector<uint32_t>(512, 0u); // 8 KiB pages of local memory
        std::vector<uint8_t> m_pageCpuStale = std::vector<uint8_t>(512, 0u);
        uint64_t m_clutHashKey = ~0ull, m_clutHash = 0;
        std::thread m_replThread;
        std::mutex m_replMutex;
        std::condition_variable m_replCv;
        bool m_replStop = false;
        std::deque<std::pair<gsrepl::Key, std::string>> m_replRequests;
        // Texture-pack preload: every pack file, loaded by the worker when it
        // has no request from a draw (those come first), so a texture is on the
        // GPU before the game first draws it. m_replPreloadBytes: loaded by the
        // preload and not uploaded yet (the worker waits above a limit).
        std::deque<std::pair<gsrepl::Key, std::string>> m_replPreload;
        size_t m_replPreloadBytes = 0;
        void startReplacementPreload();
        bool uploadReplacement(const gsrepl::Key &key, const gsrepl::Image &image);
        void takeReplacementResults();
        void uploadPending(std::pair<gsrepl::Key, std::unique_ptr<gsrepl::Image>> &result);
        PackPicture preloadedNow(const gsrepl::Key &key);
        std::deque<std::pair<gsrepl::Key, std::unique_ptr<gsrepl::Image>>> m_replResults;
        std::atomic<uint32_t> m_replResultCount{0};
        // Loaded replacements waiting for their GPU upload (render thread only),
        // and the bytes uploaded this frame (a burst is spread over frames).
        std::deque<std::pair<gsrepl::Key, std::unique_ptr<gsrepl::Image>>> m_replPendingUploads;
        size_t m_replUploadedThisFrame = 0;
        uint64_t m_statReplDraws = 0, m_statReplHits = 0, m_statReplMisses = 0, m_statReplLoaded = 0, m_statReplHashes = 0;
        uint64_t m_statReplWaiting = 0; // draws of a pack texture that drew the original: its replacement was loading
        // PS2X_TEXREPL_STATS: prints the accumulated replacement-related
        // render-thread counters (called at the interval and at teardown).
        void emitTexreplStats();

        uint32_t m_scale = 1;
        std::atomic<uint32_t> m_requestedScale{1};
        GLuint m_feedbackTexture = 0;
        uint32_t m_feedbackWidth = 0, m_feedbackHeight = 0;
        std::vector<std::unique_ptr<Target>> m_targets;
        std::unordered_map<uint64_t, GLuint> m_framebuffers; // (color tex, depth tex) -> FBO

        GLuint m_vramBuffer = 0, m_swizzleBuffer = 0, m_clutBuffer = 0, m_stagingBuffer = 0;
        size_t m_stagingCapacity = 0;
        Program m_draws[2 * kDrawKinds]; // DrawKind; + kDrawKinds: also hands over the blend factor
        Program *m_draw = &m_draws[0]; // of the draw being made
        // PS2X_GS_CONSTANT_BLEND=0: every blended draw takes the shader's factor.
        const bool m_constantBlend = std::getenv("PS2X_GS_CONSTANT_BLEND") == nullptr || std::atoi(std::getenv("PS2X_GS_CONSTANT_BLEND")) != 0;
        Program m_loadColor, m_loadDepth, m_resolve, m_hostToLocal, m_localToLocal, m_clutLoad, m_compose;
        // Writes 1 wherever a screen-space overlay primitive lands (see
        // drawOverlayMask); reuses the draw vertex shader so the geometry lands
        // in the same place.
        Program m_mask;
        // Carries a target's overlay mask along when a screen-space pass copies
        // that target into another (the game's copies of the finished frame), so
        // the mask reaches the display the compose reads.
        Program m_maskCopy;
        // The widest target an overlay has been drawn into: the scene framebuffer,
        // where the HUD lives. The compose reads the mask from here rather than
        // from the display, because the copies that carry the mask to the display
        // happen on only some frames - a mask read from the display is missing on
        // the others and the HUD blurs outright. The two rects are the same size
        // and start within a couple of rows of each other, which for a protective
        // region is close enough.
        Target *m_overlayTarget = nullptr;
        // Where the composed rect starts in the overlay mask's texture, in scaled
        // pixels (the compose's u_rect1 origin). The synth must fetch the mask at
        // exactly the same texels the compose does.
        int32_t m_overlayMaskOriginX = 0, m_overlayMaskOriginY = 0;
        // How many times the outgoing picture has been copied into the
        // interpolation source, and the id it holds - a source that never
        // updates is a frozen picture.
        uint64_t m_prevComposedCopies = 0;
        GLuint m_zeroMask = 0; // 1x1 R8 zero, for a source that has no mask yet
        bool m_maskEnabled = false;
        // The target a draw samples as its texture, if it is one (set by
        // applyDrawState): a draw that reads a target is a copy of the frame.
        Target *m_textureSourceTarget = nullptr;
        // The size the game declares for that texture. It is not the target's
        // dimensions: the port's target texture can be taller (it is clamped to
        // what local memory allows), while the game's view of it is this.
        uint32_t m_textureSourceWidth = 0, m_textureSourceHeight = 0;
        GLuint m_presentTexture = 0, m_presentFramebuffer = 0; // upscaled display output
        uint32_t m_presentWidth = 0, m_presentHeight = 0;
        // Motion blur ("Modern"). The compose draws into m_composeFramebuffer, the
        // blur pass reads that and writes the display target. Grow-only, like the
        // present pair. No history: the smear is spatial, along the camera's own
        // motion, so there is nothing to seed and nothing that can accumulate.
        Program m_blur;
        GLuint m_composeTexture = 0, m_composeFramebuffer = 0;
        uint32_t m_composeWidth = 0, m_composeHeight = 0;
        Ps2CameraState m_blurPrevCamera; // the camera of the last composed frame
        Ps2CameraHomography m_blurWarp{};
        // Frame interpolation: the camera of the last two composed frames, the
        // texture the last compose produced, and the texture a synthesized frame
        // is written into. The camera is tracked every compose, not just when the
        // blur is on, because the interpolation deltas need it too.
        Ps2CameraState m_interpPrevCamera, m_interpCamera;
        Ps2CameraState m_interpPrevPrevCamera; // one more back, for PS2X_INTERP_ALIGN
        void interpAlignCheck(); // PS2X_INTERP_ALIGN diagnostic
        bool m_interpHavePrev = false;
        // Game frames, not VBlanks: VCS draws a new view only every 2-4 VBlanks
        // while the renderer composes every VBlank, so the pair shifts only when
        // the picture's camera changes. The shift time and the measured interval
        // between game frames give the phase (render-thread clock).
        bool m_interpShifted = false;    // this compose started a new game frame
        Ps2CameraState m_requestCamera;  // the camera that came with this compose's request
        uint64_t m_interpContentSeq = ~0ull; // drawSeq of the composed source last time
        bool m_interpPending = false;    // picture changed, its camera not seen yet
        int m_interpPendingComposes = 0;
        bool m_interpPairedNow = false;  // a pair completed this compose (diagnostics)
        // Pairs pictures with cameras by picture change (see the definition).
        void interpPair(uint64_t contentSeq);
        double m_interpPairTime = 0.0;   // when the current pair was set (seconds)
        double m_interpInterval = 1.0 / 30.0; // running average between game frames
        GLuint m_lastComposedTexture = 0;
        uint32_t m_lastComposedWidth = 0, m_lastComposedHeight = 0;
        // The picture composed before the newest one: the source the
        // interpolation warps between the previous and current pictures.
        GLuint m_prevComposedTexture = 0, m_prevComposedFramebuffer = 0;
        uint32_t m_prevComposedWidth = 0, m_prevComposedHeight = 0;
        Program m_synth;
        // The overlay mask of each composed picture, snapshotted right after the
        // compose with its own coordinates. The scene's live mask is cleared and
        // rebuilt as the game draws the next frame, so read later (when the host
        // asks for an interpolated frame) it is usually empty - the HUD then got
        // warped with the world. [m_interpMaskCur] is the newest picture's,
        // the other the previous picture's.
        Program m_maskSnap;
        GLuint m_interpMask[2] = {0u, 0u}, m_interpMaskFramebuffer[2] = {0u, 0u};
        uint32_t m_interpMaskWidth = 0, m_interpMaskHeight = 0;
        int m_interpMaskCur = 0;
        // A ring, not a pair. The host *queues* its draws, so several synthesized
        // frames can be in flight at once: at 240 there are three per picture, and
        // a two-deep ring lets the renderer rewrite a texture before the host's
        // draw of it has even executed - the draw then shows a later frame, or a
        // partly rewritten one.
        static constexpr int kSynthRing = 6;
        // A synthesized frame comes back as pixels when the host's context cannot
        // be shared - on Windows the driver refuses, so handing over a texture would
        // be handing over a name the host's context cannot see. Same route the
        // composed frames already take. Sized drawWidth*drawHeight*4.
        std::vector<uint8_t> m_synthPixels;
        uint32_t m_synthPixelsWidth = 0, m_synthPixelsHeight = 0;
        bool m_synthPixelsValid = false;
        GLuint m_synthTexture[kSynthRing] = {}, m_synthFramebuffer[kSynthRing] = {};
        uint32_t m_synthWidth = 0, m_synthHeight = 0;
        double m_synthDisplayTime = 0.0; // > 0: the phase is for this moment
        int m_synthIndex = 0;
        // Downscaled copy of the synthesized frame at the readback size, so the
        // host draws it exactly as it draws the composed picture.
        GLuint m_synthReadbackTexture = 0, m_synthReadbackFramebuffer = 0;
        uint32_t m_synthReadbackWidth = 0, m_synthReadbackHeight = 0;
        // Reads the published camera into m_interpCamera, tracking the previous
        // one. Called once per compose, whatever else is enabled.
        void trackCamera(const GSPresentationRequest &request);
        void ensureBlurTargets(GL &gl, uint32_t width, uint32_t height);
        // Smears the frame the compose just drew along the camera's motion,
        // scaling the smear per pixel by the overlay mask in its alpha, and
        // writes the result into destinationFramebuffer.
        void blurCompose(GL &gl, uint32_t width, uint32_t height, GLuint destinationFramebuffer, bool layer = false);
        void blurPass(GL &gl, uint32_t width, uint32_t height, GLuint destinationFramebuffer);
        void destroyBlurTargets();
        // PS2X_GS_TRACE_DRAWS=<presentIndex>: the presented-frame counter and a
        // per-frame draw counter, for logging one frame's draws in order.
        uint64_t m_presentIndex = 0;
        uint64_t m_frameDrawIndex = 0;
        // Downscale target for the presentation readback (see upscalePresentation).
        GLuint m_readbackTexture = 0, m_readbackFramebuffer = 0;
        uint32_t m_readbackWidth = 0, m_readbackHeight = 0;
        // Asynchronous presentation readback: each present copies into the next
        // pack buffer of this ring and fences it, and hands over the copy made
        // one present earlier, which the GPU has normally finished by then. A
        // synchronous read made the renderer wait for the whole frame on the GPU
        // before it could submit the next one (see upscalePresentation).
        struct ReadbackSlot
        {
            GLuint buffer = 0;
            size_t capacity = 0;
            GLsync fence = nullptr;
            uint32_t width = 0, height = 0;
            uint32_t displayFbp = 0;
            const uint8_t *mapped = nullptr; // persistent client-side mapping, when available
            uint64_t serial = 0;             // issue order, to find the newest finished copy
        };
        ReadbackSlot m_readbackRing[5]; // up to three in flight plus room to issue
        uint32_t m_readbackNext = 0;
        uint64_t m_readbackSerial = 0;
        uint32_t m_readbackUnchangedStreak = 0; // presents without a new picture (logged when long)
        // The newest copy the GPU has finished, without waiting; older pending
        // ones are dropped. nullptr: none is ready yet.
        ReadbackSlot *newestFinishedReadback();
        void destroyReadbackRing();
        // PS2X_GS_GPU_TIMERS=1: where the GPU's time goes. Each draw / dispatch /
        // copy is bracketed by a GL_TIME_ELAPSED query (gpuMark ... gpuEnd), and
        // every 300 presents the milliseconds per present each kind took on the
        // GPU are printed. Diagnostic only.
        enum class GpuWork : uint8_t
        {
            Draw,
            Load,
            Resolve,
            Feedback,
            Transfer,
            Present,
            Idle,
            Count
        };
        void gpuMark(GpuWork work);
        void gpuEnd();
        bool m_gpuQueryOpen = false;
        GpuWork m_gpuOpenWork = GpuWork::Idle;
        void gpuTimersFrameEnd();
        bool m_gpuTimers = false;
        GpuWork m_gpuWork = GpuWork::Idle;
        struct GpuMark
        {
            GLuint query;
            GpuWork work;
        };
        std::vector<GpuMark> m_gpuMarks;      // issued, oldest first
        std::vector<GLuint> m_gpuFreeQueries;
        double m_gpuWorkNs[static_cast<int>(GpuWork::Count)] = {};
        uint32_t m_gpuTimerFrames = 0;
        void takeReadback(ReadbackSlot &slot, PresentationFrame &frame);
        // Double-buffered composed display handed to the host as a texture when
        // the renderer shares the window's GL context (no readback, no upload).
        // Eight, not two: at 120-180 Hz the host can still be sampling a picture
        // when a small ring wraps onto it, host interpolation keeps the previous
        // picture in use as well, and the renderer composes a picture or two
        // ahead of the latch (four slots measured too few: the older picture of
        // the pair was overwritten mid-sweep). Each slot carries the fence the host
        // waits on before sampling it.
        static constexpr int kPresentShared = 8;
        GLuint m_presentShared[kPresentShared] = {};
        GLuint m_presentSharedFramebuffer[kPresentShared] = {};
        GLuint m_presentLayer[kPresentShared][kMaxLayers] = {}; // the pictures in between that go before it
        GLuint m_presentLayerFramebuffer[kPresentShared][kMaxLayers] = {};
        uint32_t m_presentLayerWidth = 0, m_presentLayerHeight = 0;
        GLsync m_presentSharedFence[kPresentShared] = {};
        // Frame interpolation: the scene's depth, copied beside each shared
        // picture (GL_DEPTH_COMPONENT32F, raw GS Z / 2^32), and the depth target
        // the frame's depth-writing draws used last.
        GLuint m_presentSharedDepth[kPresentShared] = {};
        GLuint m_presentSharedMask[kPresentShared] = {}; // the overlay mask, R8
        Target *m_sceneDepth = nullptr;
        Target *m_sceneDepthColor = nullptr;
        // The scene's depth snapshotted when its colour is first read by a draw
        // into another buffer (the copy to the display): by present time the
        // game has started clearing it for the next frame.
        GLuint m_sceneDepthSnap = 0, m_sceneDepthSnapFbo = 0;
        uint32_t m_sceneDepthSnapW = 0, m_sceneDepthSnapH = 0;
        bool m_sceneDepthSnapped = false, m_sceneDepthSnapValid = false;
        // The HUD boundary: the scene's colour copied at the frame's first
        // screen-space (overlay) draw into it - the world without the HUD - and,
        // with the depth snapshot, that and the finished buffer (world + HUD)
        // frozen as a pair. The HUD is where the two differ.
        // Snapshots queue in game order and are handed out one per picture
        // change: now and then the game finishes two frames before the first is
        // shown, and taking the latest paired a picture with the next frame's
        // depth and world (measured: 9 in 1,900 outdoors).
        static constexpr int kSnapQueue = 4;
        GLuint m_snapDepth[kSnapQueue] = {}, m_snapWorld[kSnapQueue] = {};
        bool m_snapWorldValid[kSnapQueue] = {};
        int m_snapHead = 0, m_snapCount = 0;
        GLuint m_pairedFull = 0;
        uint32_t m_sceneColorW = 0, m_sceneColorH = 0;
        bool m_pairedValid = false;
        GLuint m_presentSharedFull[kPresentShared] = {};
        int m_heldSceneSlot = -1;
        GLuint m_heldDepthSlot = 0; // the depth the shown picture was drawn with
        uint32_t m_sceneDepthDraws = 0; // depth-writing draws since the last snapshot
        uint32_t m_presentSharedWidth = 0, m_presentSharedHeight = 0;
        GLint m_presentSharedFilter = 0; // GL_LINEAR / GL_NEAREST, follows the setting
        int m_presentSharedIndex = 0;
        GLuint m_vao = 0, m_emptyVao = 0;
        GLuint m_vbo = 0;
        size_t m_vboCapacity = 0;
        // Streaming without the driver's help: a persistently mapped buffer
        // written ahead of the GPU in eight fenced segments. Rewriting one buffer
        // with glBufferSubData for every draw made the driver stage a hidden
        // copy each time - on NVIDIA most of its per-draw CPU cost, which bound
        // dense cutscenes on a laptop. PS2X_GS_STREAM_RING=0: the old path.
        struct StreamRing
        {
            GLuint buffer = 0;
            uint8_t *base = nullptr;
            size_t size = 0, head = 0;
            int segment = 0;
            GLsync fence[8] = {};
        };
        // The vertex ring's buffer goes on for size / 8 bytes: a word for each
        // vertex, where its texture is (kRunTexel*; read by runs only).
        StreamRing m_vertexRing, m_indexRing, m_stagingRing, m_uniformRing;
        // Offset of `bytes` in the ring (aligned, within one segment), or
        // SIZE_MAX if it cannot be mapped. `recreated`: the buffer is new.
        size_t ringAlloc(StreamRing &ring, size_t bytes, size_t align, size_t initialSize, bool &recreated);
        // Whether `bytes` more would come right after `end`, the end of the last
        // allocation, in the same segment.
        static bool ringFollows(const StreamRing &ring, size_t end, size_t bytes);
        void destroyStreamRing(StreamRing &ring);
        bool m_streamRing = true;
        GLint m_ssboAlign = 256;
        GLint m_uboAlign = 256;
        // The draw program's per-draw values; layout matches kDrawParamsGlsl (std140).
        struct DrawParams
        {
            uint32_t tex[4] = {}, tex2[4] = {};
            int32_t region[4] = {};
            float blend[4] = {};
            uint32_t texa[4] = {};
            int32_t texSize[4] = {};
            float fog[4] = {}, target[4] = {};
            int32_t flags0[4] = {}, flags1[4] = {}, flags2[4] = {}, flags3[4] = {};
            int32_t clut[4] = {};
            int32_t ovl[4] = {}; // overlay table word offset, first block, block count
        };
        static_assert(sizeof(DrawParams) == 14 * 16, "DrawParams must match the std140 block");
        DrawParams m_drawParams{};      // the block bound now
        bool m_drawParamsBound = false; // false: bind the next one whatever it holds
        GLuint m_drawParamsBuffer = 0;  // used when the stream ring cannot be mapped
        void setDrawParams(const DrawParams &params);
        uint32_t m_ringStalls = 0; // fence waits that had to wait (PS2X_GS_GPU_TIMERS)
        GLint m_firstVertex = 0; // of the batch in the vertex buffer (mask draws reuse it)
        // Replacement texture filtering/wrap as sampler objects (index: linear*4
        // + clampS*2 + clampT) rather than texture parameters changed per draw.
        GLuint m_replSamplers[8] = {};
        // Draws that only differ in their textures (and in how those are read),
        // in the rings already, waiting for more of them.
        struct Run
        {
            bool open = false;
            bool twoPasses = false; // alpha test: solid texels first, then the others without depth
            // The state it is drawn with, and the one the game set. `key` is
            // simpler while no draw in it needs more; `original` holds for all
            // of them as long as `oneOriginal`.
            DrawKey key{}, original{};
            bool oneOriginal = false;
            GSDrawState state{};
            std::vector<uint16_t> second; // indices of the draws with texels for the second pass
            size_t vertexBegin = 0, vertexEnd = 0, indexBegin = 0, indexEnd = 0; // bytes in the rings
            uint32_t vertices = 0;
            uint32_t packUnits = 0; // it uses, one bit each
            int32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;
            // Local memory it may draw to (colour, depth): begin, end.
            uint32_t draws[2][2] = {};
        };
        Run m_run;
        GLuint m_runVao = 0;
        bool m_drawingRun = false;
        void setRunKey(const DrawKey &key, bool twoPasses);
        bool m_partReplacementKnown = false; // mergePart has looked for one already
        PackPicture m_partReplacement;
        VertexList m_vertices;
        std::vector<uint16_t> m_indices; // empty: m_vertices are the corners in drawing order
        size_t m_indexOffset = 0;        // of the batch's indices in the vertex ring
        VertexList m_expanded;
        bool m_haveKey = false;
        bool m_inFlush = false; // applyDrawState may resolve memory mid-flush
        // resolveTarget issues the two glMemoryBarrier calls a resolve needs,
        // but only once per *group*: consecutive resolves in one call site are
        // ordered by a single pair. Two barriers per resolve cost ~6 driver
        // points at 250-350 draws/frame (owner-measured, dropping both gains
        // 2.1 fps), and the spec only needs one pair around the writes.
        bool m_resolveGroupOpen = false;
        // A resolve's read of a target texture only needs ordering if something
        // drew into that framebuffer since the last barrier. Every resolve site
        // resolves ~1 target, so per-site grouping coalesces nothing (measured);
        // this is what actually removes barriers - a draw followed by several
        // resolves costs one barrier, not one each.
        bool m_framebufferWriteSinceBarrier = true;

        // GL state cache for the four calls every pass re-issues whether or not
        // they changed. Consecutive passes overwhelmingly use the same program,
        // framebuffer, viewport and VAO (all 8,349 resolves share one program;
        // consecutive draws share a target), so this skips the redundant ones.
        // Driver-independent by construction: fewer calls is fewer calls, which
        // is why the skip count is the number to measure locally.
        //
        // Sentinels rather than a valid flag: no GL name is 0xFFFFFFFF and no
        // viewport component is INT32_MIN, so the first call always applies.
        struct GlStateCache
        {
            uint32_t program = ~0u, framebuffer = ~0u, vao = ~0u;
            int32_t viewport[4] = {INT32_MIN, INT32_MIN, INT32_MIN, INT32_MIN};
            int32_t scissor[4] = {INT32_MIN, INT32_MIN, INT32_MIN, INT32_MIN};
            int32_t scissorTest = -1, depthTest = -1, blend = -1, blendEquation = -1;
            float blendFactor = -2.0f; // -1: the shader's
            int32_t depthFunc = -1, depthMask = -1;
            int32_t colorMask[4] = {-1, -1, -1, -1};
            uint32_t decodedTexture = ~0u; // on unit 5 (decodedTexture)
            uint32_t replacement = ~0u, replSampler = ~0u; // on unit 4
        };
        GlStateCache m_glState;
        uint64_t m_glStateSkips = 0; // GL state calls the cache avoided
        void invalidateGlState()
        {
            m_glState = GlStateCache{};
            m_drawParamsBound = false;
            m_ovlBound = 0;
            for (PackUnit &unit : m_packUnits)
                unit.texture = unit.boundSampler = ~0u;
        }
        void useProgram(GLuint program)
        {
            if ((m_ovlCount != 0u || m_lazyUpload) && programReadsVram(program))
                syncOverlayHome(); // only the draw program reads through the overlay
            if (m_pendingUpload)
                flushPendingUpload(); // everything run with a program can read VRAM
            if (m_glState.program == program) { ++m_glStateSkips; ++g_gsGpuStateSkips; return; }
            m_glState.program = program;
            m_context.gl.glUseProgram(program);
        }
        void bindFramebuffer(GLuint framebuffer)
        {
            if (m_glState.framebuffer == framebuffer) { ++m_glStateSkips; ++g_gsGpuStateSkips; return; }
            m_glState.framebuffer = framebuffer;
            m_context.gl.glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
        }
        void bindVao(GLuint vao)
        {
            if (m_glState.vao == vao) { ++m_glStateSkips; ++g_gsGpuStateSkips; return; }
            m_glState.vao = vao;
            m_context.gl.glBindVertexArray(vao);
        }
        void setScissorTest(bool on)
        {
            const int32_t v = on ? 1 : 0;
            if (m_glState.scissorTest == v) { ++m_glStateSkips; ++g_gsGpuStateSkips; return; }
            m_glState.scissorTest = v;
            if (on) m_context.gl.glEnable(GL_SCISSOR_TEST); else m_context.gl.glDisable(GL_SCISSOR_TEST);
        }
        void setScissor(int32_t x, int32_t y, int32_t w, int32_t h)
        {
            if (m_glState.scissor[0] == x && m_glState.scissor[1] == y && m_glState.scissor[2] == w &&
                m_glState.scissor[3] == h)
            { ++m_glStateSkips; ++g_gsGpuStateSkips; return; }
            m_glState.scissor[0] = x; m_glState.scissor[1] = y; m_glState.scissor[2] = w; m_glState.scissor[3] = h;
            m_context.gl.glScissor(x, y, w, h);
        }
        void setDepthTest(bool on)
        {
            const int32_t v = on ? 1 : 0;
            if (m_glState.depthTest == v) { ++m_glStateSkips; ++g_gsGpuStateSkips; return; }
            m_glState.depthTest = v;
            if (on) m_context.gl.glEnable(GL_DEPTH_TEST); else m_context.gl.glDisable(GL_DEPTH_TEST);
        }
        void setBlend(bool on)
        {
            const int32_t v = on ? 1 : 0;
            if (m_glState.blend == v) { ++m_glStateSkips; ++g_gsGpuStateSkips; return; }
            m_glState.blend = v;
            if (on) m_context.gl.glEnable(GL_BLEND); else m_context.gl.glDisable(GL_BLEND);
        }
        void setDepthFunc(int32_t func)
        {
            if (m_glState.depthFunc == func) { ++m_glStateSkips; ++g_gsGpuStateSkips; return; }
            m_glState.depthFunc = func;
            m_context.gl.glDepthFunc(static_cast<GLenum>(func));
        }
        void setDepthMask(int32_t mask)
        {
            if (m_glState.depthMask == mask) { ++m_glStateSkips; ++g_gsGpuStateSkips; return; }
            m_glState.depthMask = mask;
            m_context.gl.glDepthMask(static_cast<GLboolean>(mask));
        }
        void setColorMask(int32_t r, int32_t g, int32_t b, int32_t a)
        {
            if (m_glState.colorMask[0] == r && m_glState.colorMask[1] == g && m_glState.colorMask[2] == b &&
                m_glState.colorMask[3] == a)
            { ++m_glStateSkips; ++g_gsGpuStateSkips; return; }
            m_glState.colorMask[0] = r; m_glState.colorMask[1] = g; m_glState.colorMask[2] = b; m_glState.colorMask[3] = a;
            m_context.gl.glColorMask(static_cast<GLboolean>(r), static_cast<GLboolean>(g), static_cast<GLboolean>(b),
                                     static_cast<GLboolean>(a));
        }
        void setViewport(int32_t x, int32_t y, int32_t w, int32_t h)
        {
            if (m_glState.viewport[0] == x && m_glState.viewport[1] == y && m_glState.viewport[2] == w &&
                m_glState.viewport[3] == h)
            {
                ++m_glStateSkips;
                ++g_gsGpuStateSkips;
                return;
            }
            m_glState.viewport[0] = x; m_glState.viewport[1] = y; m_glState.viewport[2] = w; m_glState.viewport[3] = h;
            m_context.gl.glViewport(x, y, w, h);
        }
        // A resolve's VRAM write only needs ordering before the next VRAM read.
        // Every reader funnels through loadRows() and readbackVram(), so the
        // barrier is issued there - one per read instead of one per resolve.
        bool m_vramWriteSinceBarrier = false;
        // Shader (compute) writes to VRAM / the CLUT buffer since the last
        // GL_BUFFER_UPDATE_BARRIER_BIT: an API update of the same buffer waits for them.
        bool m_vramShaderWriteSinceUpdate = false;
        bool m_clutShaderWriteSinceUpdate = false;
        // Whether the CPU copy of VRAM is current over [begin, end) (no page drawn by
        // the GPU since it was last brought up to date).
        bool cpuVramCurrent(uint32_t beginByte, uint32_t endByte) const;
        void bufferUpdateBarrier(bool &shaderWrite);
        // VRAM pages written by uploads from the CPU copy and not yet given to the
        // GPU. They go together right before the GPU next uses VRAM (flushBatch,
        // useProgram, the dispatches), so the many small uploads between two
        // draws cost one buffer update per page run, not one each.
        // Whole images uploaded from the CPU copy, by destination: their hash and
        // the write sequence of their pages right after. The same image sent to
        // the same place again, with nothing written there since, is already in
        // both copies of VRAM (LCS resends over half of what it uploads).
        struct UploadKey
        {
            uint32_t dbp, dbw, dpsm, dsax, dsay, rrw, rrh;
            bool operator==(const UploadKey &o) const
            {
                return dbp == o.dbp && dbw == o.dbw && dpsm == o.dpsm && dsax == o.dsax && dsay == o.dsay &&
                       rrw == o.rrw && rrh == o.rrh;
            }
        };
        struct UploadKeyHash
        {
            size_t operator()(const UploadKey &k) const
            {
                return (static_cast<size_t>(k.dbp) * 0x9E3779B1u) ^ (static_cast<size_t>(k.dsax) << 20) ^
                       (static_cast<size_t>(k.dsay) << 8) ^ (static_cast<size_t>(k.rrw) * 31u + k.rrh) ^
                       (static_cast<size_t>(k.dpsm) << 40) ^ (static_cast<size_t>(k.dbw) << 48);
            }
        };
        struct UploadRecord
        {
            uint64_t hash = 0, seq = 0;
        };
        std::unordered_map<UploadKey, UploadRecord, UploadKeyHash> m_lastUploads;
        // The same for the usual case (transferWholeImage), with what follows from
        // the destination alone worked out once: LCS sends 20,000 images a frame
        // to a few hundred places. Open addressing, by the transfer's registers.
        struct UploadPlace
        {
            uint64_t where = ~0ull; // dbp, dbw, dpsm, dsax, dsay; ~0: a free slot
            uint32_t size = 0;      // rrw, rrh
            uint32_t bytes = 0;     // of the image; 0: not for transferWholeImage
            uint32_t firstBlock = 0, blockCount = 0; // in m_placeBlocks
            uint16_t firstPage = 0, lastPage = 0;    // of the buffer, as bufferRange gives it
            bool fills = false;                      // uploadFillsBlocks
            uint64_t hash = 0, seq = 0;              // the last image, as in UploadRecord
        };
        static constexpr uint32_t kUploadPlaces = 8192u;
        std::vector<UploadPlace> m_uploadPlaces;
        uint32_t m_uploadPlaceCount = 0;
        std::vector<uint32_t> m_placeBlocks;
        UploadPlace &uploadPlace(const GSTransferCommand &command);
        void forgetUploads(); // m_lastUploads and the places' images
        bool transferWholeImage(const GSTransferCommand &command, const uint8_t *data, uint32_t sizeBytes, uint64_t hash);
        // Pages where a write matters to some render target: it has drawn rows
        // there, or mirrors them and they are not marked stale yet. Set as soon as
        // that becomes so (touchTargetPages), cleared by updateTargetPages. A
        // target drawn once stays for good: LCS has one of 1 MB where it streams
        // its textures, stale from the first upload on.
        uint8_t m_targetPages[512] = {};
        void touchTargetPages(uint32_t beginByte, uint32_t endByte);
        void updateTargetPages();
        // Write sequence of each 256-byte block (markPagesWritten). Blocks, not
        // pages: many small textures share a page, and each would otherwise
        // count as a write to all the others.
        std::vector<uint64_t> m_blockWriteSeq = std::vector<uint64_t>(16384, 0u);
        uint64_t m_writeSeq = 0;
        std::vector<uint32_t> m_uploadBlocks; // the current image's blocks (uploadBlocks)
        // The current image fills every byte of its blocks: what is in them then
        // follows from the image's hash and each block's place in it.
        static bool uploadFillsBlocks(const GSTransferCommand &transfer);
        // The blocks of a texture, by where and what it is (decodedTexture).
        std::unordered_map<uint64_t, std::vector<uint32_t>> m_textureBlocks;
        // The blocks the current host->local image covers; false for a format
        // without a known block shape.
        bool uploadBlocks(std::vector<uint32_t> &out) const;
        // The 256-byte blocks of a w x h rectangle at (x, y); false for a format
        // without a known block shape.
        static bool rectBlocks(uint8_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                               std::vector<uint32_t> &out);
        // The last palette actually loaded, and the write sequence right after.
        // A TEX0 that would load the same palette from memory nobody wrote since
        // is skipped, as PCSX2's GSClut does (WriteState::IsDirty): no batch flush,
        // no CPU table rebuild, no buffer update. LCS reloads the same palettes
        // hundreds of times a frame, each one ending the draw batch.
        struct ClutLoadKey
        {
            uint32_t cbp = 0, cpsm = 0, csm = 0, csa = 0, fourBit = 0, cbw = 0, cou = 0, cov = 0;
            bool operator==(const ClutLoadKey &o) const
            {
                return cbp == o.cbp && cpsm == o.cpsm && csm == o.csm && csa == o.csa && fourBit == o.fourBit &&
                       cbw == o.cbw && cou == o.cou && cov == o.cov;
            }
        };
        // The palette pool, after PCSX2's GSTextureCache::PaletteMap: palettes stay
        // resident on the GPU, kClutSlots of them, and a draw reads its own slot
        // (DrawParams.clut). A load whose whole table is known on the CPU (every
        // entry trusted) is found by content, so a palette already resident costs
        // no upload; LCS alternates between a few palettes hundreds of times a
        // frame. Entries a compute load wrote are untrusted until a CPU-side load
        // rewrites them, and such palettes get an unkeyed slot.
        static constexpr uint32_t kClutSlots = 4096u;
        std::vector<uint16_t> m_clutSlotData = std::vector<uint16_t>(kClutSlots * 512u, 0u);
        std::vector<uint64_t> m_clutSlotHash = std::vector<uint64_t>(kClutSlots, 0u);
        std::vector<uint8_t> m_clutSlotKeyed = std::vector<uint8_t>(kClutSlots, 0u);
        std::vector<uint32_t> m_clutSlotGeneration = std::vector<uint32_t>(kClutSlots, 0u);
        std::unordered_map<uint64_t, uint32_t> m_clutByHash;
        std::array<uint8_t, 512> m_clutEntryTrusted{};
        uint32_t m_clutUntrusted = 0, m_clutNextSlot = 1, m_currentClutSlot = 0;
        uint32_t allocClutSlot();
        void selectClutSlot(uint32_t slot);
        void resetClutPool();
        ClutLoadKey m_lastClut{};
        bool m_lastClutValid = false;
        uint64_t m_lastClutSeq = 0;
        std::vector<uint32_t> m_clutBlocks;
        bool dirtyTargetOverlaps(uint32_t beginByte, uint32_t endByte);
        uint64_t maxBlockWriteSeq(const std::vector<uint32_t> &blocks) const;
        void stampBlocks(const std::vector<uint32_t> &blocks);
        // Blocks (256 bytes) written into the CPU copy and not yet sent to the
        // GPU copy, one bit each, with a summary bit per non-zero word. Exactly
        // the written blocks are sent: whole 8 KB pages were ~11 MB a frame in
        // LCS (16x16 textures, 8x2 palettes) and overwrote GPU-written blocks
        // that shared the page with stale CPU bytes.
        uint64_t m_pendingBlocks[256] = {};
        uint64_t m_pendingBlockWords[4] = {};
        void markPendingBlock(uint32_t block)
        {
            block &= 16383u;
            m_pendingBlocks[block >> 6] |= uint64_t{1} << (block & 63u);
            m_pendingBlockWords[block >> 12] |= uint64_t{1} << ((block >> 6) & 63u);
        }
        bool m_pendingUpload = false;
        void flushPendingUpload();
        // Block overlay. Writing an upload into the VRAM buffer between two draws
        // makes the driver wait for the earlier draws to finish reading it; LCS
        // uploads ~2000 small textures a present into one slot, and that wait was
        // most of the GPU's draw time (nearly the same at 1x and 4x). Instead a
        // whole-image upload's blocks go into m_ovlRing (persistently mapped, so
        // nothing waits), and the draw shader reads them there through a table of
        // the blocks of one window (m_ovlEntry, snapshotted into the ring when it
        // changed and named in DrawParams::ovl). VRAM gets the blocks back in one
        // update (syncOverlayHome) before anything else reads or writes it on the
        // GPU, before a readback or full re-upload, when an upload falls outside
        // the window, and before the ring could come round to blocks still named.
        static constexpr uint32_t kOverlayBlocks = 512u;
        StreamRing m_ovlRing;
        uint32_t m_ovlEntry[kOverlayBlocks] = {}; // ring unit (256 bytes) + 1 of the block's data; 0: VRAM holds it
        uint32_t m_ovlBase = 0;                   // first block of the window
        uint32_t m_ovlCount = 0;                  // entries in use: highest named + 1
        bool m_ovlDirty = false;                  // m_ovlEntry changed since the last snapshot
        uint32_t m_ovlTableWord = 0;              // ring word offset of the last snapshot
        size_t m_ovlBytesSinceSync = 0;
        GLuint m_ovlBound = 0; // buffer bound at SSBO binding 4
        uint64_t m_statOvlUploads = 0, m_statOvlSyncs = 0, m_statOvlSnapshots = 0;
        bool overlayEnabled() const;
        // Uploaded blocks (already in the CPU copy) on their way to the overlay.
        // They only go there when a draw reads local memory in its shader:
        // nearly every draw has its texture ready (decodedTexture), and most
        // uploads are overwritten by the next one before anything reads them.
        uint64_t m_lazyBlocks[256] = {};
        uint64_t m_lazyBlockWords[4] = {};
        bool m_lazyUpload = false;
        std::vector<uint32_t> m_lazyList;
        void listLazyBlocks(); // into m_lazyList, and forgets them
        bool lazyUpload();     // m_uploadBlocks
        void markLazyBlock(uint32_t block)
        {
            block &= 16383u;
            m_lazyBlocks[block >> 6] |= uint64_t{1} << (block & 63u);
            m_lazyBlockWords[block >> 12] |= uint64_t{1} << ((block >> 6) & 63u);
        }
        void lazyUploadNeeded();
        bool overlayUpload(const std::vector<uint32_t> &blocks); // (already in the CPU copy) into the overlay
        void syncOverlayHome();
        void overlayParams(DrawParams &params);
        bool programReadsVram(GLuint program) const
        {
            return program == m_loadColor.id || program == m_loadDepth.id || program == m_resolve.id ||
                   program == m_hostToLocal.id || program == m_localToLocal.id || program == m_clutLoad.id;
        }
        void vramBarrierBeforeRead();
        void resolveBarrierBegin();
        void resolveGroupEnd();
        DrawKey m_key{};
        GSDrawState m_keyState{};
        // The last submit's key, reused while the draw state, palette and scale
        // stay the same (most primitives): building and comparing it per primitive
        // was a good part of the render thread's time.
        DrawKey m_submitKey{};
        bool m_submitKeyValid = false;
        uint64_t m_submitKeyClut = 0;
        uint32_t m_submitKeyScale = 0;
        Target *m_drawColor = nullptr;
        Target *m_drawDepth = nullptr;
        int32_t m_drawY0 = 0, m_drawY1 = 0;
        // Vertex bounds of the pending batch: rows for the target bookkeeping,
        // x too so a screen-sized draw can be told from a small one.
        int32_t m_batchY0 = 0, m_batchY1 = 0;
        int32_t m_batchX0 = 0, m_batchX1 = 0;
        uint64_t m_drawSeq = 0;

        // CLUT: CBP0/CBP1 registers for the CLD compare modes, and a version
        // bumped per load so batches don't straddle one.
        uint32_t m_clutCbp[2] = {0, 0};
        uint64_t m_clutVersion = 0;

        // Current host->local transfer.
        GSTransferCommand m_transfer{};
        GSTransferSnapshot m_transferState{};
        bool m_cpuTransfer = false; // local->host: served by m_cpu

        uint64_t m_statBlurSkipped = 0; // motion-blur draws dropped
        uint64_t m_statDraws = 0, m_statParts = 0, m_statResolves = 0, m_statLoads = 0, m_statReadbacks = 0, m_statClutLoads = 0, m_statRepeatUploads = 0, m_statClutSkips = 0, m_statClutPoolHits = 0,
                 m_statTransfers = 0;
        const char *m_syncReason = "other";
        std::unordered_map<std::string, uint64_t> m_statResolveReasons;
        double m_timeReadback = 0, m_timeDraw = 0, m_timePresent = 0;
    };
}
