#pragma once

// GS drawing on the Vulkan device (docs/vulkan-renderer-plan.md, 2.4): render
// targets, the passes that move them to and from GS local memory (loadColor,
// loadDepth, resolve) and the draw program, with the OpenGL renderer's
// shaders, vertex layout, blend setup and per-draw values.
//
// Like GsMemory, each pass records, submits and waits: this is the core the
// backend will drive, checked against the CPU renderer by drawTest. Target
// tracking (which rows are dirty or stale, aliasing, render-to-texture) is the
// backend's job and is not here.

#if defined(PS2X_HAS_VULKAN)

#include "runtime/gs/gs_types.h"
#include "runtime/gs/vk/vk_context.h"
#include "runtime/gs/vk/vk_memory.h"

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
        bool depth = false; // a depth target is attached and tested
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
        int32_t scissor[4] = {}; // x0, y0, x1, y1 in GS pixels, inclusive, clipped to the target
    };
    DrawSetup describeDraw(const GSDrawState &state, uint32_t targetWidth, uint32_t targetHeight, uint32_t clutSlot);

    // A primitive's vertices as the GL renderer builds them (sprites become two
    // triangles; GS pixel centres moved to GL/Vulkan's).
    void appendPrimitive(const GSDrawState &state, const GSVertex *vertices, uint8_t count, uint32_t scale,
                         std::vector<Vertex> &out);

    class GsDraw
    {
    public:
        struct Target
        {
            bool depth = false;
            uint32_t block = 0, bw = 0, psm = 0;
            uint32_t width = 0, height = 0; // GS pixels
            VkImage image = VK_NULL_HANDLE;
            VkDeviceMemory memory = VK_NULL_HANDLE;
            VkImageView view = VK_NULL_HANDLE;
            // Colour targets: the copy a draw that reads the target samples.
            VkImage feedback = VK_NULL_HANDLE;
            VkDeviceMemory feedbackMemory = VK_NULL_HANDLE;
            VkImageView feedbackView = VK_NULL_HANDLE;
        };

        GsDraw(Context &vk, GsMemory &memory, uint32_t scale);
        ~GsDraw();
        GsDraw(const GsDraw &) = delete;
        GsDraw &operator=(const GsDraw &) = delete;

        bool ok() const { return m_ok; }
        const std::string &error() const { return m_error; }

        Target *makeTarget(bool depth, uint32_t block, uint32_t bw, uint32_t psm, uint32_t height);
        // Target <- local memory, whole target.
        bool load(Target &target);
        // Local memory <- target, whole target.
        bool resolve(Target &target);
        bool draw(Target &color, Target *depth, const DrawSetup &setup, const std::vector<Vertex> &vertices);

    private:
        struct Buffer
        {
            VkBuffer buffer = VK_NULL_HANDLE;
            VkDeviceMemory memory = VK_NULL_HANDLE;
            void *mapped = nullptr;
            VkDeviceSize size = 0;
        };

        bool fail(const std::string &why);
        bool makeBuffer(Buffer &b, VkDeviceSize size, VkBufferUsageFlags usage);
        bool makeImage(VkFormat format, VkImageUsageFlags usage, uint32_t w, uint32_t h, bool depth, VkImage &image,
                       VkDeviceMemory &memory, VkImageView &view);
        VkShaderModule module(const char *program, const char *stage);
        VkPipeline graphicsPipeline(const char *program, const PipelineKey &key, bool colorAttachment,
                                    bool depthAttachment, bool vertexInput);
        VkPipeline drawPipeline(const PipelineKey &key);
        bool setLoose(const char *program, const char *member, const void *value, size_t bytes);
        // Binds the sampled images: the resolve source (16) and the target a
        // draw reads (17).
        void bindImages(VkImageView source, VkImageView feedback);
        VkCommandBuffer begin();
        bool submit(VkCommandBuffer commands, const char *what);

        Context &m_vk;
        GsMemory &m_memory;
        uint32_t m_scale;
        bool m_ok = false;
        std::string m_error;

        Buffer m_drawParams, m_loose, m_vertices;
        VkSampler m_sampler = VK_NULL_HANDLE;
        VkImage m_dummy = VK_NULL_HANDLE;
        VkDeviceMemory m_dummyMemory = VK_NULL_HANDLE;
        VkImageView m_dummyView = VK_NULL_HANDLE;
        VkDescriptorSetLayout m_setLayout = VK_NULL_HANDLE;
        VkPipelineLayout m_layout = VK_NULL_HANDLE;
        VkDescriptorPool m_pool = VK_NULL_HANDLE;
        VkDescriptorSet m_set = VK_NULL_HANDLE;
        VkPipeline m_loadColor = VK_NULL_HANDLE, m_loadDepth = VK_NULL_HANDLE, m_resolve = VK_NULL_HANDLE;
        std::map<uint32_t, VkPipeline> m_drawPipelines;
        std::vector<std::unique_ptr<Target>> m_targets;
    };

    // Draws a set of GS states (flat and Gouraud triangles, sprites, blending,
    // textures from memory and through a CLUT, bilinear, depth and alpha
    // tests, fog, DATE, frame masks) with Vulkan and with the CPU renderer and
    // compares the frame and depth buffers. One "[vk] draw: ..." line, with a
    // line per case that differs; true when all match.
    bool drawTest(Context &vk);
}

#endif
