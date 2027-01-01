#pragma once

// GS work on the Vulkan device (docs/vulkan-renderer-plan.md, 2.3-2.5): local
// memory (VRAM, swizzle tables, CLUT pool) as storage buffers, render targets,
// and every GPU pass the renderer needs - host->local and local->local
// transfers, CLUT loads, target loads and resolves, draws - with the OpenGL
// renderer's shaders (vk_shaders.inc), bindings and per-draw values.
//
// Passes are recorded into one command buffer, each followed by a memory
// barrier, and run when flush() submits it (and waits). Per-pass data (uniform
// blocks, vertices, upload streams) comes from rings that flush() empties; a
// ring that fills up flushes on its own. Which rows of which target are
// current is the caller's business (GSVkBackend), as is when to flush.

#if defined(PS2X_HAS_VULKAN)

#include "runtime/gs/gs_types.h"
#include "runtime/gs/vk/vk_context.h"
#include "runtime/gs/vk/vk_share.h"

#include <cstdint>
#include <initializer_list>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "runtime/gs/gs_texture_replacements.h"
#include <new>
#include <tuple>
#include <unordered_map>

namespace gsvk
{
    // The draw program's vertex (same layout as the GL renderer's).
    struct Vertex
    {
        float x, y;
        float z; // GS depth steps, with a fraction where the game gave one
        uint32_t rgba;
        float s, t, q;
        float fog;
    };
    static_assert(sizeof(Vertex) == 32, "Vertex layout");

    // Vectors that leave new elements as they are: they are written right after.
    template <typename T>
    struct Uninitialised : std::allocator<T>
    {
        template <typename U>
        struct rebind
        {
            using other = Uninitialised<U>;
        };
        template <typename U>
        void construct(U *at) noexcept
        {
            ::new (static_cast<void *>(at)) U;
        }
        template <typename U, typename... Args>
        void construct(U *at, Args &&...args)
        {
            ::new (static_cast<void *>(at)) U(std::forward<Args>(args)...);
        }
    };
    using VertexList = std::vector<Vertex, Uninitialised<Vertex>>;

    // The draw program's per-draw values; layout of kDrawParamsGlsl (std140).
    struct DrawParams
    {
        uint32_t tex[4] = {}, tex2[4] = {};
        int32_t region[4] = {};
        float blend[4] = {};
        uint32_t texa[4] = {};
        int32_t texSize[4] = {};
        float fog[4] = {}, target[4] = {};
        int32_t flags0[4] = {}, flags1[4] = {}, flags2[4] = {}, flags3[4] = {};
        int32_t clut[4] = {}; // palette slot's first entry; a decoded texture's first texel
        int32_t ovl[4] = {};  // the GL renderer's block overlay: not used here
    };
    static_assert(sizeof(DrawParams) == 14 * 16, "DrawParams must match the std140 block");

    // The fixed-function state a draw selects; one pipeline per distinct value.
    struct PipelineKey
    {
        bool blend = false;
        uint8_t equation = 0; // 0 add, 1 subtract (Cs - Cd), 2 reverse subtract
        uint8_t colorMask = 0xF;
        bool depth = false;    // a depth target is attached and tested
        uint8_t depthFunc = 1; // GS ZTST: never, always, gequal, greater
        bool depthWrite = false;
        uint8_t kind = 0; // the draw program: Renderer::DrawKind (any, plain, target, pool)
        // What the picture so far is multiplied by: the shader's second output,
        // or 0, 1 or a constant of the draw (much cheaper to blend; see the GL
        // renderer's applyDrawState).
        uint8_t factor = 0; // 0 the shader's, 1 zero, 2 one, 3 DrawSetup::blendFactor
        bool tests = true;  // the shader may drop pixels
        uint32_t packed() const
        {
            return uint32_t(blend) | uint32_t(equation) << 1 | uint32_t(colorMask) << 3 | uint32_t(depth) << 7 |
                   uint32_t(depthFunc) << 8 | uint32_t(depthWrite) << 10 | uint32_t(kind) << 11 |
                   uint32_t(factor) << 13 | uint32_t(tests) << 15;
        }
    };

    // Everything one GS draw state means for a draw: the GL renderer's
    // applyDrawState without its target bookkeeping.
    struct DrawSetup
    {
        PipelineKey pipeline;
        DrawParams params;
        float blendFactor = 0.0f;
        bool useDepth = false;
        bool readsTarget = false; // DATE or Ad blending: sample the target
        int32_t scissor[4] = {};  // x0, y0, x1, y1 in GS pixels, inclusive, clipped to the target
        // What the draw reads from local memory and the CLUT pool, for
        // ordering it against other passes.
        bool textured = false, indexed = false;
        bool decoded = false; // the texture is in the texel pool (from texel params.clut[1])
        uint32_t texBp = 0, texBw = 0, texPsm = 0, texW = 0, texH = 0; // the texture's rectangle
        uint32_t clutSlot = 0;
        // Settings > Fix tree transparency (the GL renderer's drawAlphaBatch):
        // 0 one draw; 1 the whole batch twice, alpha-passing fragments with
        // depth writes then failing ones without (the Stories foliage state);
        // 2 the same per group of non-overlapping triangles.
        uint8_t alphaSplit = 0;
    };

    // Bytes of local memory a buffer of `height` rows covers: whole pages from
    // its base page (the GL renderer's bufferRange).
    void vramRange(uint32_t block, uint32_t bw, uint32_t height, uint32_t psm, uint32_t &begin, uint32_t &end);
    DrawSetup describeDraw(const GSDrawState &state, uint32_t targetWidth, uint32_t targetHeight, uint32_t clutSlot);

    // A primitive's vertices as the GL renderer builds them (sprites become two
    // triangles; GS pixel centres moved to GL/Vulkan's).
    void appendPrimitive(const GSDrawState &state, const GSVertex *vertices, uint8_t count, uint32_t scale,
                         VertexList &out);
    // Triangle corners as they are (flat shading is settled before): what the
    // former makes of them, 16 bytes at a time.
    void appendCorners(const GSDrawState &state, const GSVertex *vertices, size_t count, uint32_t scale,
                       VertexList &out);

    class GsGpu
    {
    public:
        static constexpr uint32_t kVramBytes = 4u * 1024u * 1024u;
        // Palettes in the pool: slot s holds 512 entries from s * 512.
        static constexpr uint32_t kClutSlots = 4096;

        struct Rect // pixels (scale 1), both ends included
        {
            int32_t x0 = 0, y0 = 0, x1 = -1, y1 = -1;
            bool inside(const Rect &r) const { return x0 >= r.x0 && y0 >= r.y0 && x1 <= r.x1 && y1 <= r.y1; }
            bool meets(const Rect &r) const { return x0 <= r.x1 && r.x0 <= x1 && y0 <= r.y1 && r.y0 <= y1; }
        };

        struct Target
        {
            bool depth = false;
            uint32_t id = 0;
            uint32_t width = 0, height = 0; // pixels (scale 1)
            VkImage image = VK_NULL_HANDLE;
            VkDeviceMemory memory = VK_NULL_HANDLE;
            VkImageView view = VK_NULL_HANDLE;
            // Colour targets: the copy a draw that reads the target samples.
            VkImage feedback = VK_NULL_HANDLE;
            VkDeviceMemory feedbackMemory = VK_NULL_HANDLE;
            VkImageView feedbackView = VK_NULL_HANDLE;
            // Where its alpha is still the target's: in copyArea, but not in what
            // was drawn since.
            bool copied = false;
            Rect copyArea;
            std::vector<Rect> drawnSince;
            uint64_t copyFrame = 0;
            uint32_t wholeCopies = 0; // in copyFrame
            VkDescriptorSet drawSet = VK_NULL_HANDLE;    // samples the feedback copy (17)
            VkDescriptorSet resolveSet = VK_NULL_HANDLE; // samples the target (16)
        };

        explicit GsGpu(Context &vk);
        ~GsGpu();
        GsGpu(const GsGpu &) = delete;
        GsGpu &operator=(const GsGpu &) = delete;

        // False once anything failed; error() says what first.
        bool ok() const { return m_ok && m_error.empty(); }
        const std::string &error() const { return m_error; }
        Context &context() { return m_vk; }

        // --- local memory
        void uploadVram(uint32_t offset, uint32_t bytes, const uint8_t *data);
        // Runs of whole 256-byte blocks (first, count) of `vram`, in one pass.
        void uploadBlocks(const std::vector<std::pair<uint32_t, uint32_t>> &runs, const uint8_t *vram);
        // Written before everything recorded so far for this submission: only
        // for places nothing in it reads yet (submissionId tells).
        void uploadTexels(uint32_t firstTexel, const uint32_t *texels, uint32_t count);
        void uploadClut(uint32_t slot, const uint16_t *entries);
        uint32_t texelCount() const { return static_cast<uint32_t>(m_texels.size / 4u); }
        uint64_t submissionId() const { return m_submissionId; }
        // Flushes, then copies all 4 MB out.
        bool downloadVram(uint8_t *out);
        bool downloadClut(uint32_t slot, std::vector<uint32_t> &out);
        // Host -> local: `pixels` pixels of the transfer from pixel `first`.
        void hostToLocal(uint32_t dbp, uint32_t dbw, uint32_t dpsm, uint32_t dsax, uint32_t dsay, uint32_t rrw,
                         uint32_t first, uint32_t pixels, const uint8_t *data, size_t bytes);
        // Local -> local; `overlap` copies in order on one thread.
        void localToLocal(uint32_t sbp, uint32_t sbw, uint32_t spsm, uint32_t ssax, uint32_t ssay, uint32_t dbp,
                          uint32_t dbw, uint32_t dpsm, uint32_t dsax, uint32_t dsay, uint32_t rrw, uint32_t rrh,
                          uint32_t dir, bool overlap);
        void copyClutSlot(uint32_t from, uint32_t to);
        void clutLoad(uint32_t cpsm, uint32_t cbp, uint32_t csm, uint32_t csa, uint32_t cbw, uint32_t cou,
                      uint32_t cov, bool fourBit, uint32_t slot);

        // --- targets
        // Sizes are GS pixels; images are `scale` times that (internal
        // resolution). The scale changes only with no targets (resetTargets).
        uint32_t scale() const { return m_scale; }
        void setScale(uint32_t scale) { m_scale = scale < 1u ? 1u : scale; }
        void resetTargets();
        Target *makeTarget(bool depth, uint32_t width, uint32_t height);
        // Rows [y0, y0 + rows) of the target from / to the buffer at
        // (block, bw, psm) in local memory.
        void loadRows(Target &target, uint32_t block, uint32_t bw, uint32_t psm, uint32_t y0, uint32_t rows);
        void resolveRows(Target &target, uint32_t block, uint32_t bw, uint32_t psm, uint32_t y0, uint32_t rows);
        // rtSource: a colour target holding the texture, sampled at the internal
        // resolution in place of local memory (setup.params.flags3[3] = the
        // scale); the draw's own target is sampled through a copy.
        // replacement: a texture-pack image (createReplacement) sampled in
        // place of local memory (setup.params.flags3[2] = 1) with sampler
        // variant replSampler (4 linear | 2 clamp S | 1 clamp T).
        // indices: triangles over the vertices; none: every three of them.
        void draw(Target &color, Target *depth, const DrawSetup &setup, const Vertex *vertices, size_t count,
                  Target *rtSource = nullptr, uint32_t replacement = 0, uint32_t replSampler = 0,
                  const uint16_t *indices = nullptr, size_t indexCount = 0);

        // Texture-pack images: 0 when the device cannot take the format (BCn
        // without textureCompressionBC) or on failure. Release waits for the
        // GPU (only when the pack changes).
        uint32_t createReplacement(const gsrepl::Image &image);
        void releaseReplacement(uint32_t id);

        // The display: one or two circuits (target, read origin and size in
        // GS pixels; c2 may be null) merged as the CRTC does - the GL
        // renderer's compose program - at the internal resolution, then
        // scaled down to fit maxWidth x maxHeight when given (0 = no cap), and
        // read back as RGBA8 rows. Ends the frame: everything recorded goes to
        // the GPU, and takeFrame has the rows once it is done.
        struct Circuit
        {
            Target *target = nullptr;
            uint32_t x = 0, y = 0, width = 0, height = 0;
        };
        bool compose(const Circuit &c1, const Circuit *c2, uint32_t bgcolor, float modeAlpha, bool slbg,
                     uint32_t maxWidth, uint32_t maxHeight, uint64_t tick);
        // A finished display: its rows, or (glTexture not 0) an OpenGL texture
        // with it at the top left, glWidth x glHeight in all (vk_share.h).
        struct Display
        {
            std::vector<uint8_t> pixels;
            uint32_t width = 0, height = 0;
            uint32_t glTexture = 0, glWidth = 0, glHeight = 0;
            uint64_t tick = 0; // as compose was given it
        };
        // The newest finished display not taken yet (older ones are dropped);
        // `wait`: the last one composed, waited for.
        bool takeFrame(Display &display, bool wait = false);
        void dropFrames(); // none of those composed so far is wanted any more
        // Work recorded without a display to compose: the next frame's.
        void endFrame();

        // Runs everything recorded and waits for it.
        bool flush();
        // Sends what is recorded so far to the GPU without waiting, so it
        // works while the game records the rest of the frame.
        void submit();
        bool recording() const { return m_commands != VK_NULL_HANDLE; }

        // The lowest and highest alpha of a replacement's texels.
        std::pair<uint32_t, uint32_t> replacementAlpha(uint32_t id) const
        {
            const auto it = m_replImages.find(id);
            return it == m_replImages.end() ? std::pair<uint32_t, uint32_t>{0u, 255u}
                                            : std::pair<uint32_t, uint32_t>{it->second.alphaLow, it->second.alphaHigh};
        }
        struct Stats
        {
            uint64_t flushes = 0, submits = 0, uploads = 0, uploadBytes = 0, passes = 0, barriers = 0, renderPasses = 0, draws = 0, vertices = 0;
        };
        Stats takeStats()
        {
            Stats s = m_stats;
            m_stats = {};
            return s;
        }

    private:
        struct Buffer
        {
            VkBuffer buffer = VK_NULL_HANDLE;
            VkDeviceMemory memory = VK_NULL_HANDLE;
            void *mapped = nullptr;
            VkDeviceSize size = 0;
        };
        struct Ring
        {
            Buffer buffer;
            VkDeviceSize used = 0; // in the current frame's part: from frame * part
            VkDeviceSize part = 0;
        };
        // Frames the GPU may still be working on while the next is recorded:
        // each has its part of the rings, its command buffers and a readback.
        static constexpr uint32_t kFrames = 3;
        struct Frame
        {
            uint64_t value = 0; // the last submission of it
            std::vector<VkCommandBuffer> commands;
            std::vector<Buffer> uploads; // replacement staging
            Buffer readback;
            uint32_t width = 0, height = 0;
            uint64_t composed = 0; // when (m_composed), 0: nothing to take
            uint64_t tick = 0;
            VkQueryPool times = VK_NULL_HANDLE; // PS2X_VK_TIMERS
            std::vector<uint8_t> spans;         // the kind of work from each timestamp to the next
            bool rows = false; // the readback has it
            GlShare::Picture shared; // and this, with an image
        };
        Frame m_frames[kFrames];
        uint32_t m_frame = 0;
        uint64_t m_composed = 0;
        void recycle(Frame &frame);
        // PS2X_VK_TIMERS=1: the GPU's time by kind of work.
        void copyTarget(Target &color, const Rect &area);
        enum Work : uint8_t { kWorkDraw, kWorkLoad, kWorkResolve, kWorkFeedback, kWorkTransfer, kWorkPresent, kWorkNone, kWorkKinds };
        static constexpr uint32_t kTimestamps = 4096;
        void work(Work kind);
        double m_workMs[kWorkKinds] = {};
        uint32_t m_workFrames = 0;
        float m_timestampPeriod = 0.0f; // 0: no timers
        // Sharing with OpenGL: settled at the first display, and trusted once
        // some pictures were the same both ways.
        uint64_t m_frameNumber = 0; // endFrame calls
        std::unique_ptr<GlShare> m_share;
        bool m_shareTried = false;
        uint32_t m_shareProven = 0;
        std::vector<uint8_t> m_shareRows;
        static constexpr VkDeviceSize kLooseRange = 256;
        static constexpr VkDeviceSize kStagingRange = kVramBytes;

        bool fail(const std::string &why);
        bool makeBuffer(Buffer &b, VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags props);
        void freeBuffer(Buffer &b);
        bool makeImage(VkFormat format, VkImageUsageFlags usage, uint32_t w, uint32_t h, bool depth, VkImage &image,
                       VkDeviceMemory &memory, VkImageView &view);
        VkShaderModule module(const char *program, const char *stage);
        VkPipeline computePipeline(const char *program);
        VkPipeline graphicsPipeline(const char *program, const PipelineKey &key, bool colorAttachment,
                                    bool depthAttachment, bool vertexInput);
        VkPipeline drawPipeline(const PipelineKey &key);
        VkDescriptorSet makeSet(VkImageView source, VkImageView target, VkImageView overlay = VK_NULL_HANDLE,
                                VkImageView rtTex = VK_NULL_HANDLE, VkImageView repl = VK_NULL_HANDLE,
                                VkSampler replSampler = VK_NULL_HANDLE, VkDescriptorPool pool = VK_NULL_HANDLE);
        struct ReplImage
        {
            VkImage image = VK_NULL_HANDLE;
            VkDeviceMemory memory = VK_NULL_HANDLE;
            VkImageView view = VK_NULL_HANDLE;
            uint8_t alphaLow = 0, alphaHigh = 255; // gsrepl::Image's
        };
        std::unordered_map<uint32_t, ReplImage> m_replImages;
        uint32_t m_nextRepl = 1;
        VkSampler m_replSamplers[8] = {};
        // Draw sets sampling a replacement: (draw target's feedback, image,
        // sampler) from their own pool, emptied when it fills.
        VkDescriptorPool m_replPool = VK_NULL_HANDLE;
        std::map<std::tuple<VkImageView, VkImageView, uint32_t>, VkDescriptorSet> m_replSets;
        // Draw sets sampling a render target: (draw target's feedback, source).
        std::map<std::pair<VkImageView, VkImageView>, VkDescriptorSet> m_rtSets;

        // The command buffer being recorded (begun on first use).
        VkCommandBuffer commands();
        // The copies that go before it (uploadTexels, uploadClut).
        VkCommandBuffer prologue();
        VkCommandBuffer m_prologue = VK_NULL_HANDLE;
        uint64_t m_submissionId = 1;
        // What the draws of m_commands set last (reset with it).
        struct Bound
        {
            VkPipeline pipeline = VK_NULL_HANDLE;
            VkRect2D scissor{{-1, -1}, {0, 0}};
            bool vertices = false;
            float blendFactor = 0.0f;
            VkDeviceSize allPasses = ~VkDeviceSize{0}; // the loose block with u_alphaPass 0
        } m_bound;
        // Ordering. Each pass names what it reads and writes (local memory
        // bytes, CLUT slots, target images, in one address space); a barrier
        // goes in only when it touches something an earlier pass since the
        // last barrier wrote, or writes something one read. Draws to the same
        // targets share one render pass while nothing else intervenes.
        struct Span
        {
            uint64_t begin, end;
        };
        static constexpr uint64_t kClutSpace = 1ull << 32, kTargetSpace = 2ull << 32;
        static Span vramSpan(uint32_t begin, uint32_t end) { return {begin, end}; }
        static Span clutSpan(uint32_t slot) { return {kClutSpace + slot * 2048ull, kClutSpace + (slot + 1ull) * 2048ull}; }
        static Span targetSpan(const Target &t) { return {kTargetSpace + t.id * 2ull, kTargetSpace + t.id * 2ull + 1u}; }
        static Span feedbackSpan(const Target &t) { return {kTargetSpace + t.id * 2ull + 1u, kTargetSpace + t.id * 2ull + 2u}; }
        // Ends an open render pass; puts in a barrier if the pass conflicts.
        void beginPass(std::initializer_list<Span> reads, std::initializer_list<Span> writes);
        void beginPass(const std::vector<Span> &reads, const std::vector<Span> &writes);
        // The local-memory bytes of a rectangle of a buffer, appended to out.
        static void rectSpans(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                              std::vector<Span> &out);
        std::vector<Span> m_spans;
        bool conflicts(const Span *reads, size_t readCount, const Span *writes, size_t writeCount,
                       const Span *ignore, size_t ignoreCount) const;
        void record(const Span *reads, size_t readCount, const Span *writes, size_t writeCount);
        void endRendering();
        void barrier();
        void hostBarrier();
        std::vector<Span> m_pendingReads, m_pendingWrites;
        uint32_t m_scale = 1;
        void destroyTarget(Target &t);
        // Presentation: the composed display, a downscaled copy, a readback.
        struct Image
        {
            VkImage image = VK_NULL_HANDLE;
            VkDeviceMemory memory = VK_NULL_HANDLE;
            VkImageView view = VK_NULL_HANDLE;
            uint32_t width = 0, height = 0;
        };
        bool ensureImage(Image &img, uint32_t width, uint32_t height, VkImageUsageFlags usage);
        void destroyImage(Image &img);
        Image m_present, m_presentSmall;
        VkPipeline m_compose = VK_NULL_HANDLE;
        std::map<std::pair<VkImageView, VkImageView>, VkDescriptorSet> m_composeSets;
        std::vector<VkImage> m_newImages; // to GENERAL at the next command buffer
        uint64_t m_lastSubmit = 0;
        uint32_t m_passesInBuffer = 0;
        void maybeSubmit();
        Target *m_openColor = nullptr, *m_openDepth = nullptr;
        bool m_rendering = false;
        // Ring space; flushes (when the ring is full) before returning it.
        // `reserve` bytes from the offset must fit (a descriptor's range).
        void makeRoom(VkDeviceSize vertices, VkDeviceSize uniforms, VkDeviceSize staging);
        VkDeviceSize alloc(Ring &ring, VkDeviceSize bytes, VkDeviceSize align, VkDeviceSize reserve);
        // A loose-uniform block for `program`, written member by member.
        struct Loose
        {
            uint8_t *data;
            VkDeviceSize offset;
        };
        Loose looseBlock(const char *program);
        void setLoose(const Loose &block, const char *program, const char *member, const void *value, size_t bytes);
        void bind(VkPipelineBindPoint point, VkPipeline pipeline, VkDescriptorSet set, VkDeviceSize drawParams,
                  VkDeviceSize loose, VkDeviceSize staging);

        Context &m_vk;
        bool m_ok = false;
        std::string m_error;
        VkCommandBuffer m_commands = VK_NULL_HANDLE;
        VkDeviceSize m_uboAlign = 256, m_ssboAlign = 256;
        Stats m_stats;

        Buffer m_vram, m_swizzle, m_clut, m_readback, m_texels;
        Ring m_uniforms, m_vertices, m_staging;
        VkSampler m_sampler = VK_NULL_HANDLE;
        VkImage m_dummy = VK_NULL_HANDLE;
        VkDeviceMemory m_dummyMemory = VK_NULL_HANDLE;
        VkImageView m_dummyView = VK_NULL_HANDLE, m_dummyArrayView = VK_NULL_HANDLE;
        bool m_dummyReady = false;
        VkDescriptorSetLayout m_setLayout = VK_NULL_HANDLE;
        VkPipelineLayout m_layout = VK_NULL_HANDLE;
        VkDescriptorPool m_pool = VK_NULL_HANDLE;
        VkDescriptorSet m_baseSet = VK_NULL_HANDLE;
        VkPipeline m_hostToLocal = VK_NULL_HANDLE, m_localToLocal = VK_NULL_HANDLE, m_clutLoad = VK_NULL_HANDLE;
        VkPipeline m_loadColor = VK_NULL_HANDLE, m_loadDepth = VK_NULL_HANDLE, m_resolve = VK_NULL_HANDLE;
        std::map<uint32_t, VkPipeline> m_drawPipelines;
        std::vector<std::unique_ptr<Target>> m_targets;
        std::vector<Target *> m_newTargets; // images still to move to GENERAL layout
    };

    // Self-tests (PS2X_VK_PROBE=1), each printing one "[vk] ..." line:
    // transfers and CLUT loads against the CPU renderer, and draws against
    // the OpenGL and CPU renderers.
    bool memoryTest(Context &vk);
    bool drawTest(Context &vk);
}

#endif
