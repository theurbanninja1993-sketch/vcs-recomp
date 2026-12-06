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

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace gsvk
{
    // The draw program's vertex (same layout as the GL renderer's).
    struct Vertex
    {
        float x, y;
        uint32_t z;
        uint32_t rgba;
        float s, t, q;
        float fog;
    };
    static_assert(sizeof(Vertex) == 32, "Vertex layout");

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
        int32_t clut[4] = {};
    };
    static_assert(sizeof(DrawParams) == 13 * 16, "DrawParams must match the std140 block");

    // The fixed-function state a draw selects; one pipeline per distinct value.
    struct PipelineKey
    {
        bool blend = false;
        uint8_t equation = 0; // 0 add, 1 subtract (Cs - Cd), 2 reverse subtract
        uint8_t colorMask = 0xF;
        bool depth = false;    // a depth target is attached and tested
        uint8_t depthFunc = 1; // GS ZTST: never, always, gequal, greater
        bool depthWrite = false;
        uint32_t packed() const
        {
            return uint32_t(blend) | uint32_t(equation) << 1 | uint32_t(colorMask) << 3 | uint32_t(depth) << 7 |
                   uint32_t(depthFunc) << 8 | uint32_t(depthWrite) << 10;
        }
    };

    // Everything one GS draw state means for a draw: the GL renderer's
    // applyDrawState without its target bookkeeping.
    struct DrawSetup
    {
        PipelineKey pipeline;
        DrawParams params;
        bool useDepth = false;
        bool readsTarget = false; // DATE or Ad blending: sample the target
        int32_t scissor[4] = {};  // x0, y0, x1, y1 in GS pixels, inclusive, clipped to the target
    };
    DrawSetup describeDraw(const GSDrawState &state, uint32_t targetWidth, uint32_t targetHeight, uint32_t clutSlot);

    // A primitive's vertices as the GL renderer builds them (sprites become two
    // triangles; GS pixel centres moved to GL/Vulkan's).
    void appendPrimitive(const GSDrawState &state, const GSVertex *vertices, uint8_t count, uint32_t scale,
                         std::vector<Vertex> &out);

    class GsGpu
    {
    public:
        static constexpr uint32_t kVramBytes = 4u * 1024u * 1024u;
        // Palettes in the pool: slot s holds 512 entries from s * 512.
        static constexpr uint32_t kClutSlots = 4096;

        struct Target
        {
            bool depth = false;
            uint32_t width = 0, height = 0; // pixels (scale 1)
            VkImage image = VK_NULL_HANDLE;
            VkDeviceMemory memory = VK_NULL_HANDLE;
            VkImageView view = VK_NULL_HANDLE;
            // Colour targets: the copy a draw that reads the target samples.
            VkImage feedback = VK_NULL_HANDLE;
            VkDeviceMemory feedbackMemory = VK_NULL_HANDLE;
            VkImageView feedbackView = VK_NULL_HANDLE;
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
        Target *makeTarget(bool depth, uint32_t width, uint32_t height);
        // Rows [y0, y0 + rows) of the target from / to the buffer at
        // (block, bw, psm) in local memory.
        void loadRows(Target &target, uint32_t block, uint32_t bw, uint32_t psm, uint32_t y0, uint32_t rows);
        void resolveRows(Target &target, uint32_t block, uint32_t bw, uint32_t psm, uint32_t y0, uint32_t rows);
        void draw(Target &color, Target *depth, const DrawSetup &setup, const Vertex *vertices, size_t count);

        // Runs everything recorded and waits for it.
        bool flush();
        bool recording() const { return m_commands != VK_NULL_HANDLE; }

        struct Stats
        {
            uint64_t flushes = 0, passes = 0, draws = 0, vertices = 0;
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
            VkDeviceSize used = 0;
        };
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
        VkDescriptorSet makeSet(VkImageView source, VkImageView target);

        // The command buffer being recorded (begun on first use).
        VkCommandBuffer commands();
        void barrier();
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

        Buffer m_vram, m_swizzle, m_clut, m_readback;
        Ring m_uniforms, m_vertices, m_staging;
        VkSampler m_sampler = VK_NULL_HANDLE;
        VkImage m_dummy = VK_NULL_HANDLE;
        VkDeviceMemory m_dummyMemory = VK_NULL_HANDLE;
        VkImageView m_dummyView = VK_NULL_HANDLE;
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
