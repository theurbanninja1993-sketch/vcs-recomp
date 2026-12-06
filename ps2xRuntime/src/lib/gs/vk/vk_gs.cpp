#include "runtime/gs/vk/vk_gs.h"

#if defined(PS2X_HAS_VULKAN)

#include "runtime/gs/gs_swizzle_tables.h"
#include "runtime/gs/ps2_gs_memory.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <iostream>

namespace gsvk
{
    namespace
    {
        constexpr uint8_t PSM_CT24 = 0x01, PSM_CT32 = 0x00;
    }


    DrawSetup describeDraw(const GSDrawState &state, uint32_t targetWidth, uint32_t targetHeight, uint32_t clutSlot)
    {
        // Mirrors Renderer::applyDrawState (gs_gpu_renderer.cpp); keep in step.
        DrawSetup setup;
        const GSContext &ctx = state.context;
        DrawParams &params = setup.params;
        PipelineKey &key = setup.pipeline;

        const uint32_t ztst = static_cast<uint32_t>((ctx.test >> 17) & 3u);
        setup.useDepth = ztst != 1u || !ctx.zbuf.zmask;
        key.depth = setup.useDepth;
        key.depthFunc = static_cast<uint8_t>(ztst);
        key.depthWrite = setup.useDepth && !ctx.zbuf.zmask;

        const uint32_t fbmsk = ctx.frame.fbmsk;
        key.colorMask = static_cast<uint8_t>(((fbmsk & 0xFFu) != 0xFFu ? 1u : 0u) |
                                             ((fbmsk & 0xFF00u) != 0xFF00u ? 2u : 0u) |
                                             ((fbmsk & 0xFF0000u) != 0xFF0000u ? 4u : 0u) |
                                             ((fbmsk & 0xFF000000u) != 0xFF000000u && ctx.frame.psm != PSM_CT24 ? 8u : 0u));

        // Blend: Cv = (A - B) * C / 128 + D, A/B/D in {Cs, Cd, 0}, C in {As, Ad, FIX}.
        const uint64_t alpha = ctx.alpha;
        const uint32_t a = alpha & 3u, b = (alpha >> 2) & 3u, c = (alpha >> 4) & 3u, d = (alpha >> 6) & 3u;
        const float sk = float(a == 0u) - float(b == 0u), sc = float(d == 0u);
        const float dk = float(a == 1u) - float(b == 1u), dc = float(d == 1u);
        if (state.prim.abe)
        {
            key.blend = true;
            if (dk < 0.0f && dc == 0.0f)
                key.equation = 1; // Cs*as - Cd*|ad|
            else if (sk < 0.0f && sc == 0.0f)
                key.equation = 2; // Cd*ad - Cs*|as|
        }
        params.blend[0] = sk;
        params.blend[1] = sc;
        params.blend[2] = dk;
        params.blend[3] = dc;
        params.flags2[0] = state.prim.abe ? 1 : 0;
        params.flags2[1] = static_cast<int32_t>(c);
        params.flags2[2] = state.pabe ? 1 : 0;
        params.target[0] = static_cast<float>(targetWidth);
        params.target[1] = static_cast<float>(targetHeight);
        params.fog[3] = static_cast<float>((alpha >> 32) & 0xFFu);

        const uint64_t test = ctx.test;
        params.flags1[0] = static_cast<int32_t>(test & 1u);
        params.flags1[1] = static_cast<int32_t>((test >> 1) & 7u);
        params.flags1[2] = static_cast<int32_t>((test >> 4) & 0xFFu);
        params.flags1[3] = static_cast<int32_t>((test >> 12) & 3u);
        const bool date = ((test >> 14) & 1u) != 0u;
        params.flags2[3] = date ? 1 : 0;
        params.flags3[0] = static_cast<int32_t>((test >> 15) & 1u);
        params.flags3[1] = (ctx.fba & 1u) != 0u && ctx.frame.psm == PSM_CT32 ? 1 : 0;
        setup.readsTarget = date || (state.prim.abe && c == 1u);

        params.flags0[0] = state.prim.tme ? 1 : 0;
        params.flags0[1] = static_cast<int32_t>(ctx.tex0.tfx);
        params.flags0[2] = static_cast<int32_t>(ctx.tex0.tcc);
        params.flags0[3] = state.prim.fge ? 1 : 0;
        params.fog[0] = float(state.fogR);
        params.fog[1] = float(state.fogG);
        params.fog[2] = float(state.fogB);
        if (state.prim.tme)
        {
            const uint64_t clamp = ctx.clamp;
            params.tex[0] = ctx.tex0.tbp0;
            params.tex[1] = ctx.tex0.tbw;
            params.tex[2] = ctx.tex0.psm;
            params.tex[3] = ctx.tex0.cpsm;
            params.tex2[0] = ctx.tex0.csm;
            params.tex2[1] = ctx.tex0.csa;
            params.tex2[2] = static_cast<uint32_t>(clamp & 0xFu);
            params.tex2[3] = state.linearFilter ? 1u : 0u;
            params.region[0] = static_cast<int32_t>((clamp >> 4) & 0x3FFu);
            params.region[1] = static_cast<int32_t>((clamp >> 14) & 0x3FFu);
            params.region[2] = static_cast<int32_t>((clamp >> 24) & 0x3FFu);
            params.region[3] = static_cast<int32_t>((clamp >> 34) & 0x3FFu);
            params.texSize[0] = static_cast<int32_t>(state.textureWidth);
            params.texSize[1] = static_cast<int32_t>(state.textureHeight);
            params.texa[0] = state.texa.ta0;
            params.texa[1] = state.texa.ta1;
            params.texa[2] = state.texa.aem ? 1u : 0u;
        }
        params.flags3[3] = 0; // textures from local memory (render-target sources: the backend)
        params.flags3[2] = 0; // no replacement images yet
        params.clut[0] = static_cast<int32_t>(clutSlot * 512u);

        setup.scissor[0] = std::max<int32_t>(0, ctx.scissor.x0);
        setup.scissor[1] = std::max<int32_t>(0, ctx.scissor.y0);
        setup.scissor[2] = std::min<int32_t>(ctx.scissor.x1, static_cast<int32_t>(targetWidth) - 1);
        setup.scissor[3] = std::min<int32_t>(ctx.scissor.y1, static_cast<int32_t>(targetHeight) - 1);
        return setup;
    }

    void appendPrimitive(const GSDrawState &state, const GSVertex *vertices, uint8_t vertexCount, uint32_t scale,
                         std::vector<Vertex> &out)
    {
        // Mirrors Renderer::appendPrimitiveTo (gs_gpu_renderer.cpp); keep in step.
        const GSContext &ctx = state.context;
        const float halfPixel = 0.5f / static_cast<float>(scale);
        const float ofx = static_cast<float>(ctx.xyoffset.ofx) / 16.0f - halfPixel;
        const float ofy = static_cast<float>(ctx.xyoffset.ofy) / 16.0f - halfPixel;
        const float texW = static_cast<float>(state.textureWidth);
        const float texH = static_cast<float>(state.textureHeight);
        auto makeVertex = [&](const GSVertex &v, const GSVertex &colorSource) -> Vertex
        {
            Vertex o{};
            o.x = v.x - ofx;
            o.y = v.y - ofy;
            o.z = static_cast<uint32_t>(std::clamp(v.z + 0.5, 0.0, 4294967295.0));
            o.rgba = colorSource.r | (colorSource.g << 8) | (colorSource.b << 16) |
                     (static_cast<uint32_t>(colorSource.a) << 24);
            if (state.prim.fst)
            {
                o.s = (static_cast<float>(v.u) / 16.0f) / texW;
                o.t = (static_cast<float>(v.v) / 16.0f) / texH;
                o.q = 1.0f;
            }
            else
            {
                o.s = v.s;
                o.t = v.t;
                o.q = v.q;
            }
            o.fog = static_cast<float>(v.fog) / 255.0f;
            return o;
        };

        if (state.prim.type == GS_PRIM_SPRITE)
        {
            if (vertexCount < 2u)
                return;
            const GSVertex &v0 = vertices[0];
            const GSVertex &v1 = vertices[1];
            Vertex a = makeVertex(v0, v1);
            Vertex b = makeVertex(v1, v1);
            if (state.prim.fst)
            {
                a.s = (static_cast<float>(v0.u) / 16.0f) / texW;
                a.t = (static_cast<float>(v0.v) / 16.0f) / texH;
                b.s = (static_cast<float>(v1.u) / 16.0f) / texW;
                b.t = (static_cast<float>(v1.v) / 16.0f) / texH;
            }
            else
            {
                const float q0 = std::fabs(v0.q) > 0.0f ? std::fabs(v0.q) : 1.0f;
                const float q1 = std::fabs(v1.q) > 0.0f ? std::fabs(v1.q) : 1.0f;
                a.s = v0.s / q0;
                a.t = v0.t / q0;
                b.s = v1.s / q1;
                b.t = v1.t / q1;
            }
            a.q = b.q = 1.0f;
            a.z = b.z;
            a.fog = b.fog;
            Vertex c = a, d = a;
            c.x = b.x;
            c.s = b.s;
            d.y = b.y;
            d.t = b.t;
            for (const Vertex &v : {a, c, d, c, b, d})
                out.push_back(v);
            return;
        }
        if (vertexCount < 3u)
            return;
        const GSVertex &flat = vertices[2]; // flat shading: the last vertex's colour
        for (int i = 0; i < 3; ++i)
            out.push_back(makeVertex(vertices[i], state.prim.iip ? vertices[i] : flat));
    }

    // ------------------------------------------------------------------ GsGpu

    namespace
    {
        constexpr VkFormat kColorFormat = VK_FORMAT_R8G8B8A8_UNORM;
        constexpr VkFormat kDepthFormat = VK_FORMAT_D32_SFLOAT;
        // Bindings (tools/gen_vk_shaders.py): DrawParams 0, loose uniforms 7,
        // storage buffers 8 + GL binding (VRAM 8, swizzle 9, CLUT 10, staging
        // 11), textures 16 + GL unit.
        constexpr uint32_t kBindDrawParams = 0, kBindLoose = 7, kBindVram = 8, kBindSwizzle = 9, kBindClut = 10,
                           kBindStaging = 11;
        constexpr uint32_t kBindSource = 16, kBindTarget = 17, kBindRtTex = 19, kBindReplTex = 20;
        constexpr VkDeviceSize kUniformRingBytes = 4u << 20, kVertexRingBytes = 32u << 20,
                               kStagingRingBytes = 16u << 20;

        uint32_t streamBits(uint32_t psm)
        {
            return static_cast<uint32_t>(GSMem::BitsPerPixel(static_cast<GSMem::PixelStorageMode>(psm)));
        }
    }

    GsGpu::GsGpu(Context &vk) : m_vk(vk)
    {
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(m_vk.physicalDevice(), &props);
        m_uboAlign = std::max<VkDeviceSize>(props.limits.minUniformBufferOffsetAlignment, 16);
        m_ssboAlign = std::max<VkDeviceSize>(props.limits.minStorageBufferOffsetAlignment, 16);

        const VkBufferUsageFlags storage =
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        const VkMemoryPropertyFlags device = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        const VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        const std::vector<uint32_t> swizzle = gsswizzle::buildSwizzleTables();
        if (!makeBuffer(m_vram, kVramBytes, storage, device) ||
            !makeBuffer(m_swizzle, swizzle.size() * sizeof(uint32_t), storage, device) ||
            !makeBuffer(m_clut, VkDeviceSize(kClutSlots) * 512u * sizeof(uint32_t), storage, device) ||
            // Read back by the CPU: cached memory where there is some.
            !makeBuffer(m_readback, kVramBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                        host | VK_MEMORY_PROPERTY_HOST_CACHED_BIT) ||
            !makeBuffer(m_uniforms.buffer, kUniformRingBytes, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, host) ||
            !makeBuffer(m_vertices.buffer, kVertexRingBytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, host) ||
            !makeBuffer(m_staging.buffer, kStagingRingBytes,
                        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, host))
            return;
        if (!makeImage(kColorFormat, VK_IMAGE_USAGE_SAMPLED_BIT, 1, 1, false, m_dummy, m_dummyMemory, m_dummyView))
            return;

        VkSamplerCreateInfo samplerInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        samplerInfo.magFilter = samplerInfo.minFilter = VK_FILTER_NEAREST;
        samplerInfo.addressModeU = samplerInfo.addressModeV = samplerInfo.addressModeW =
            VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        if (vkCreateSampler(m_vk.device(), &samplerInfo, nullptr, &m_sampler) != VK_SUCCESS)
        {
            fail("sampler");
            return;
        }

        const VkShaderStageFlags all = VK_SHADER_STAGE_ALL;
        const VkDescriptorSetLayoutBinding bindings[] = {
            {kBindDrawParams, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, all, nullptr},
            {kBindLoose, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, all, nullptr},
            {kBindVram, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, all, nullptr},
            {kBindSwizzle, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, all, nullptr},
            {kBindClut, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, all, nullptr},
            {kBindStaging, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 1, all, nullptr},
            {kBindSource, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, all, nullptr},
            {kBindTarget, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, all, nullptr},
            {kBindRtTex, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, all, nullptr},
            {kBindReplTex, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, all, nullptr},
        };
        VkDescriptorSetLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        layoutInfo.bindingCount = static_cast<uint32_t>(std::size(bindings));
        layoutInfo.pBindings = bindings;
        if (vkCreateDescriptorSetLayout(m_vk.device(), &layoutInfo, nullptr, &m_setLayout) != VK_SUCCESS)
        {
            fail("descriptor set layout");
            return;
        }
        VkPipelineLayoutCreateInfo pipelineLayoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pipelineLayoutInfo.setLayoutCount = 1;
        pipelineLayoutInfo.pSetLayouts = &m_setLayout;
        if (vkCreatePipelineLayout(m_vk.device(), &pipelineLayoutInfo, nullptr, &m_layout) != VK_SUCCESS)
        {
            fail("pipeline layout");
            return;
        }
        // Two sets per render target plus the base one.
        constexpr uint32_t kSets = 4096;
        const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 2 * kSets},
                                              {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3 * kSets},
                                              {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, kSets},
                                              {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4 * kSets}};
        VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        poolInfo.maxSets = kSets;
        poolInfo.poolSizeCount = static_cast<uint32_t>(std::size(sizes));
        poolInfo.pPoolSizes = sizes;
        if (vkCreateDescriptorPool(m_vk.device(), &poolInfo, nullptr, &m_pool) != VK_SUCCESS)
        {
            fail("descriptor pool");
            return;
        }
        m_baseSet = makeSet(m_dummyView, m_dummyView);
        if (m_baseSet == VK_NULL_HANDLE)
            return;

        m_hostToLocal = computePipeline("hostToLocal");
        m_localToLocal = computePipeline("localToLocal");
        m_clutLoad = computePipeline("clutLoad");
        m_resolve = computePipeline("resolve");
        PipelineKey loadColorKey;
        m_loadColor = graphicsPipeline("loadColor", loadColorKey, true, false, false);
        PipelineKey loadDepthKey;
        loadDepthKey.depth = true;
        loadDepthKey.depthFunc = 1; // always
        loadDepthKey.depthWrite = true;
        m_loadDepth = graphicsPipeline("loadDepth", loadDepthKey, false, true, false);
        if (!m_error.empty())
            return;

        // The swizzle tables once; VRAM and the CLUT pool start zeroed.
        VkCommandBuffer cmd = commands();
        if (cmd == VK_NULL_HANDLE)
            return;
        const VkDeviceSize swizzleBytes = swizzle.size() * sizeof(uint32_t);
        const VkDeviceSize offset = alloc(m_staging, swizzleBytes, 16, swizzleBytes);
        std::memcpy(static_cast<uint8_t *>(m_staging.buffer.mapped) + offset, swizzle.data(), swizzleBytes);
        const VkBufferCopy region{offset, 0, swizzleBytes};
        vkCmdCopyBuffer(commands(), m_staging.buffer.buffer, m_swizzle.buffer, 1, &region);
        vkCmdFillBuffer(commands(), m_vram.buffer, 0, VK_WHOLE_SIZE, 0u);
        vkCmdFillBuffer(commands(), m_clut.buffer, 0, VK_WHOLE_SIZE, 0u);
        barrier();
        if (!flush())
            return;
        m_ok = true;
    }

    GsGpu::~GsGpu()
    {
        VkDevice device = m_vk.device();
        if (m_commands != VK_NULL_HANDLE)
            flush();
        vkDeviceWaitIdle(device);
        for (auto &entry : m_drawPipelines)
            vkDestroyPipeline(device, entry.second, nullptr);
        for (VkPipeline p : {m_hostToLocal, m_localToLocal, m_clutLoad, m_loadColor, m_loadDepth, m_resolve})
            if (p != VK_NULL_HANDLE)
                vkDestroyPipeline(device, p, nullptr);
        for (auto &t : m_targets)
        {
            vkDestroyImageView(device, t->view, nullptr);
            vkDestroyImage(device, t->image, nullptr);
            vkFreeMemory(device, t->memory, nullptr);
            vkDestroyImageView(device, t->feedbackView, nullptr);
            vkDestroyImage(device, t->feedback, nullptr);
            vkFreeMemory(device, t->feedbackMemory, nullptr);
        }
        vkDestroyImageView(device, m_dummyView, nullptr);
        vkDestroyImage(device, m_dummy, nullptr);
        vkFreeMemory(device, m_dummyMemory, nullptr);
        vkDestroySampler(device, m_sampler, nullptr);
        vkDestroyDescriptorPool(device, m_pool, nullptr);
        vkDestroyPipelineLayout(device, m_layout, nullptr);
        vkDestroyDescriptorSetLayout(device, m_setLayout, nullptr);
        for (Buffer *b : {&m_vram, &m_swizzle, &m_clut, &m_readback, &m_uniforms.buffer, &m_vertices.buffer,
                          &m_staging.buffer})
            freeBuffer(*b);
    }

    bool GsGpu::fail(const std::string &why)
    {
        if (m_error.empty())
        {
            m_error = why;
            std::cerr << "[vk] error: " << why << std::endl;
        }
        return false;
    }

    bool GsGpu::makeBuffer(Buffer &b, VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags props)
    {
        VkDevice device = m_vk.device();
        VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        info.size = size;
        info.usage = usage;
        if (vkCreateBuffer(device, &info, nullptr, &b.buffer) != VK_SUCCESS)
            return fail("buffer creation");
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(device, b.buffer, &req);
        VkMemoryAllocateInfo allocInfo{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocInfo.allocationSize = req.size;
        allocInfo.memoryTypeIndex = m_vk.findMemoryType(req.memoryTypeBits, props);
        if (allocInfo.memoryTypeIndex == UINT32_MAX && (props & VK_MEMORY_PROPERTY_HOST_CACHED_BIT))
            allocInfo.memoryTypeIndex =
                m_vk.findMemoryType(req.memoryTypeBits, props & ~VkMemoryPropertyFlags(VK_MEMORY_PROPERTY_HOST_CACHED_BIT));
        if (allocInfo.memoryTypeIndex == UINT32_MAX ||
            vkAllocateMemory(device, &allocInfo, nullptr, &b.memory) != VK_SUCCESS ||
            vkBindBufferMemory(device, b.buffer, b.memory, 0) != VK_SUCCESS)
            return fail("buffer memory");
        if ((props & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) &&
            vkMapMemory(device, b.memory, 0, VK_WHOLE_SIZE, 0, &b.mapped) != VK_SUCCESS)
            return fail("buffer map");
        b.size = size;
        return true;
    }

    void GsGpu::freeBuffer(Buffer &b)
    {
        VkDevice device = m_vk.device();
        if (b.mapped != nullptr)
            vkUnmapMemory(device, b.memory);
        if (b.buffer != VK_NULL_HANDLE)
            vkDestroyBuffer(device, b.buffer, nullptr);
        if (b.memory != VK_NULL_HANDLE)
            vkFreeMemory(device, b.memory, nullptr);
        b = Buffer{};
    }

    bool GsGpu::makeImage(VkFormat format, VkImageUsageFlags usage, uint32_t w, uint32_t h, bool depth,
                          VkImage &image, VkDeviceMemory &memory, VkImageView &view)
    {
        VkDevice device = m_vk.device();
        VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = format;
        info.extent = {w, h, 1};
        info.mipLevels = 1;
        info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.tiling = VK_IMAGE_TILING_OPTIMAL;
        info.usage = usage;
        info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vkCreateImage(device, &info, nullptr, &image) != VK_SUCCESS)
            return fail("image creation");
        VkMemoryRequirements req{};
        vkGetImageMemoryRequirements(device, image, &req);
        VkMemoryAllocateInfo allocInfo{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocInfo.allocationSize = req.size;
        allocInfo.memoryTypeIndex = m_vk.findMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (allocInfo.memoryTypeIndex == UINT32_MAX ||
            vkAllocateMemory(device, &allocInfo, nullptr, &memory) != VK_SUCCESS ||
            vkBindImageMemory(device, image, memory, 0) != VK_SUCCESS)
            return fail("image memory");
        VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        viewInfo.image = image;
        viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        viewInfo.format = format;
        viewInfo.subresourceRange = {depth ? VkImageAspectFlags(VK_IMAGE_ASPECT_DEPTH_BIT)
                                           : VkImageAspectFlags(VK_IMAGE_ASPECT_COLOR_BIT),
                                     0, 1, 0, 1};
        if (vkCreateImageView(device, &viewInfo, nullptr, &view) != VK_SUCCESS)
            return fail("image view");
        return true;
    }

    VkShaderModule GsGpu::module(const char *program, const char *stage)
    {
        const uint32_t *words = nullptr;
        size_t count = 0;
        if (!findShader(program, stage, words, count))
        {
            fail(std::string("no SPIR-V for ") + program + "." + stage);
            return VK_NULL_HANDLE;
        }
        VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        info.codeSize = count * sizeof(uint32_t);
        info.pCode = words;
        VkShaderModule shader = VK_NULL_HANDLE;
        if (vkCreateShaderModule(m_vk.device(), &info, nullptr, &shader) != VK_SUCCESS)
            fail(std::string("shader module ") + program + "." + stage);
        return shader;
    }

    VkPipeline GsGpu::computePipeline(const char *program)
    {
        VkShaderModule shader = module(program, "comp");
        if (shader == VK_NULL_HANDLE)
            return VK_NULL_HANDLE;
        VkComputePipelineCreateInfo info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        info.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        info.stage.module = shader;
        info.stage.pName = "main";
        info.layout = m_layout;
        VkPipeline pipeline = VK_NULL_HANDLE;
        if (vkCreateComputePipelines(m_vk.device(), VK_NULL_HANDLE, 1, &info, nullptr, &pipeline) != VK_SUCCESS)
        {
            pipeline = VK_NULL_HANDLE;
            fail(std::string("compute pipeline ") + program);
        }
        vkDestroyShaderModule(m_vk.device(), shader, nullptr);
        return pipeline;
    }

    VkPipeline GsGpu::graphicsPipeline(const char *program, const PipelineKey &key, bool colorAttachment,
                                       bool depthAttachment, bool vertexInput)
    {
        VkShaderModule vert = module(program, "vert");
        VkShaderModule frag = module(program, "frag");
        VkPipeline pipeline = VK_NULL_HANDLE;
        if (vert != VK_NULL_HANDLE && frag != VK_NULL_HANDLE)
        {
            VkPipelineShaderStageCreateInfo stages[2]{};
            stages[0].sType = stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
            stages[0].module = vert;
            stages[0].pName = "main";
            stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
            stages[1].module = frag;
            stages[1].pName = "main";

            // The GL renderer's vertex array (Renderer::initGpuObjects).
            const VkVertexInputBindingDescription binding{0, sizeof(Vertex), VK_VERTEX_INPUT_RATE_VERTEX};
            const VkVertexInputAttributeDescription attributes[] = {
                {0, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(Vertex, x)},
                {1, 0, VK_FORMAT_R32_UINT, offsetof(Vertex, z)},
                {2, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(Vertex, rgba)},
                {3, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(Vertex, s)},
                {4, 0, VK_FORMAT_R32_SFLOAT, offsetof(Vertex, fog)},
            };
            VkPipelineVertexInputStateCreateInfo vertexInfo{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
            if (vertexInput)
            {
                vertexInfo.vertexBindingDescriptionCount = 1;
                vertexInfo.pVertexBindingDescriptions = &binding;
                vertexInfo.vertexAttributeDescriptionCount = static_cast<uint32_t>(std::size(attributes));
                vertexInfo.pVertexAttributeDescriptions = attributes;
            }
            VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
            assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
            VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
            viewport.viewportCount = 1;
            viewport.scissorCount = 1;
            VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
            raster.polygonMode = VK_POLYGON_MODE_FILL;
            raster.cullMode = VK_CULL_MODE_NONE;
            raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
            raster.lineWidth = 1.0f;
            VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
            multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
            VkPipelineDepthStencilStateCreateInfo depth{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
            static const VkCompareOp kFuncs[4] = {VK_COMPARE_OP_NEVER, VK_COMPARE_OP_ALWAYS,
                                                  VK_COMPARE_OP_GREATER_OR_EQUAL, VK_COMPARE_OP_GREATER};
            depth.depthTestEnable = key.depth ? VK_TRUE : VK_FALSE;
            depth.depthWriteEnable = key.depth && key.depthWrite ? VK_TRUE : VK_FALSE;
            depth.depthCompareOp = kFuncs[key.depthFunc & 3u];
            // GL: colour = src * 1 (+/-) dst * src1, alpha replaced.
            VkPipelineColorBlendAttachmentState attachment{};
            attachment.blendEnable = key.blend ? VK_TRUE : VK_FALSE;
            static const VkBlendOp kOps[3] = {VK_BLEND_OP_ADD, VK_BLEND_OP_SUBTRACT, VK_BLEND_OP_REVERSE_SUBTRACT};
            attachment.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
            attachment.dstColorBlendFactor = VK_BLEND_FACTOR_SRC1_COLOR;
            attachment.colorBlendOp = kOps[std::min<uint32_t>(key.equation, 2u)];
            attachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
            attachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
            attachment.alphaBlendOp = VK_BLEND_OP_ADD;
            attachment.colorWriteMask = key.colorMask & 0xFu;
            VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
            blend.attachmentCount = colorAttachment ? 1u : 0u;
            blend.pAttachments = &attachment;
            const VkDynamicState dynamics[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
            VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
            dynamic.dynamicStateCount = 2;
            dynamic.pDynamicStates = dynamics;
            VkPipelineRenderingCreateInfo rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
            const VkFormat colorFormat = kColorFormat;
            rendering.colorAttachmentCount = colorAttachment ? 1u : 0u;
            rendering.pColorAttachmentFormats = &colorFormat;
            rendering.depthAttachmentFormat = depthAttachment ? kDepthFormat : VK_FORMAT_UNDEFINED;

            VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
            info.pNext = &rendering;
            info.stageCount = 2;
            info.pStages = stages;
            info.pVertexInputState = &vertexInfo;
            info.pInputAssemblyState = &assembly;
            info.pViewportState = &viewport;
            info.pRasterizationState = &raster;
            info.pMultisampleState = &multisample;
            info.pDepthStencilState = &depth;
            info.pColorBlendState = &blend;
            info.pDynamicState = &dynamic;
            info.layout = m_layout;
            if (vkCreateGraphicsPipelines(m_vk.device(), VK_NULL_HANDLE, 1, &info, nullptr, &pipeline) != VK_SUCCESS)
            {
                pipeline = VK_NULL_HANDLE;
                fail(std::string("graphics pipeline ") + program);
            }
        }
        if (vert != VK_NULL_HANDLE)
            vkDestroyShaderModule(m_vk.device(), vert, nullptr);
        if (frag != VK_NULL_HANDLE)
            vkDestroyShaderModule(m_vk.device(), frag, nullptr);
        return pipeline;
    }

    VkPipeline GsGpu::drawPipeline(const PipelineKey &key)
    {
        auto it = m_drawPipelines.find(key.packed());
        if (it != m_drawPipelines.end())
            return it->second;
        VkPipeline pipeline = graphicsPipeline("draw", key, true, key.depth, true);
        if (pipeline != VK_NULL_HANDLE)
            m_drawPipelines.emplace(key.packed(), pipeline);
        return pipeline;
    }

    VkDescriptorSet GsGpu::makeSet(VkImageView source, VkImageView target)
    {
        VkDescriptorSetAllocateInfo allocInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        allocInfo.descriptorPool = m_pool;
        allocInfo.descriptorSetCount = 1;
        allocInfo.pSetLayouts = &m_setLayout;
        VkDescriptorSet set = VK_NULL_HANDLE;
        if (vkAllocateDescriptorSets(m_vk.device(), &allocInfo, &set) != VK_SUCCESS)
        {
            fail("descriptor set (too many render targets?)");
            return VK_NULL_HANDLE;
        }
        const VkDescriptorBufferInfo buffers[] = {{m_uniforms.buffer.buffer, 0, sizeof(DrawParams)},
                                                  {m_uniforms.buffer.buffer, 0, kLooseRange},
                                                  {m_vram.buffer, 0, VK_WHOLE_SIZE},
                                                  {m_swizzle.buffer, 0, VK_WHOLE_SIZE},
                                                  {m_clut.buffer, 0, VK_WHOLE_SIZE},
                                                  {m_staging.buffer.buffer, 0, kStagingRange}};
        const uint32_t bufferBindings[] = {kBindDrawParams, kBindLoose, kBindVram, kBindSwizzle, kBindClut, kBindStaging};
        const VkDescriptorType bufferTypes[] = {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC,
                                                VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC,
                                                VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                                VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                                VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                                VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC};
        const VkDescriptorImageInfo images[] = {{m_sampler, source, VK_IMAGE_LAYOUT_GENERAL},
                                                {m_sampler, target, VK_IMAGE_LAYOUT_GENERAL},
                                                {m_sampler, m_dummyView, VK_IMAGE_LAYOUT_GENERAL},
                                                {m_sampler, m_dummyView, VK_IMAGE_LAYOUT_GENERAL}};
        const uint32_t imageBindings[] = {kBindSource, kBindTarget, kBindRtTex, kBindReplTex};
        VkWriteDescriptorSet writes[10]{};
        for (uint32_t i = 0; i < 10; ++i)
        {
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet = set;
            writes[i].descriptorCount = 1;
            if (i < 6)
            {
                writes[i].dstBinding = bufferBindings[i];
                writes[i].descriptorType = bufferTypes[i];
                writes[i].pBufferInfo = &buffers[i];
            }
            else
            {
                writes[i].dstBinding = imageBindings[i - 6];
                writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                writes[i].pImageInfo = &images[i - 6];
            }
        }
        vkUpdateDescriptorSets(m_vk.device(), 10, writes, 0, nullptr);
        return set;
    }

    VkCommandBuffer GsGpu::commands()
    {
        if (m_commands != VK_NULL_HANDLE)
            return m_commands;
        m_commands = m_vk.beginOneShot();
        if (m_commands == VK_NULL_HANDLE)
        {
            fail("command buffer");
            return VK_NULL_HANDLE;
        }
        // New images (the dummy, new targets) start in GENERAL, which every
        // pass here uses for every image.
        std::vector<VkImageMemoryBarrier2> images;
        auto toGeneral = [&](VkImage image, bool depth)
        {
            VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            b.srcStageMask = VK_PIPELINE_STAGE_2_NONE;
            b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = image;
            b.subresourceRange = {depth ? VkImageAspectFlags(VK_IMAGE_ASPECT_DEPTH_BIT)
                                        : VkImageAspectFlags(VK_IMAGE_ASPECT_COLOR_BIT),
                                  0, 1, 0, 1};
            images.push_back(b);
        };
        if (!m_dummyReady)
        {
            toGeneral(m_dummy, false);
            m_dummyReady = true;
        }
        for (Target *t : m_newTargets)
        {
            toGeneral(t->image, t->depth);
            if (t->feedback != VK_NULL_HANDLE)
                toGeneral(t->feedback, false);
        }
        m_newTargets.clear();
        // The previous submission's writes, visible to this one.
        VkMemoryBarrier2 memory{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        memory.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        memory.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
        memory.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        memory.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.memoryBarrierCount = 1;
        dep.pMemoryBarriers = &memory;
        dep.imageMemoryBarrierCount = static_cast<uint32_t>(images.size());
        dep.pImageMemoryBarriers = images.data();
        vkCmdPipelineBarrier2(m_commands, &dep);
        return m_commands;
    }

    void GsGpu::barrier()
    {
        // Every pass reads what the one before wrote (local memory, targets,
        // the CLUT pool), and may overwrite what it read. Coarse, but in
        // order like the GL renderer's glMemoryBarrier calls.
        VkMemoryBarrier2 memory{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        memory.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        memory.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
        memory.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        memory.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.memoryBarrierCount = 1;
        dep.pMemoryBarriers = &memory;
        vkCmdPipelineBarrier2(commands(), &dep);
        ++m_stats.passes;
    }

    void GsGpu::makeRoom(VkDeviceSize vertices, VkDeviceSize uniforms, VkDeviceSize staging)
    {
        // Everything one pass needs must come from the same submission: if
        // any ring is short, flush first, so no allocation flushes midway
        // (which would let the next pass reuse this pass's data).
        auto fits = [](const Ring &ring, VkDeviceSize bytes, VkDeviceSize align)
        { return bytes == 0u || (ring.used + align - 1u) / align * align + bytes <= ring.buffer.size; };
        if (!fits(m_vertices, vertices, sizeof(Vertex)) || !fits(m_uniforms, uniforms, m_uboAlign) ||
            !fits(m_staging, staging, m_ssboAlign))
            flush();
    }

    VkDeviceSize GsGpu::alloc(Ring &ring, VkDeviceSize bytes, VkDeviceSize align, VkDeviceSize reserve)
    {
        const VkDeviceSize need = std::max(bytes, reserve);
        VkDeviceSize offset = (ring.used + align - 1u) / align * align;
        if (offset + need > ring.buffer.size)
        {
            // Full: run what uses it, then start over.
            flush();
            offset = 0;
        }
        ring.used = offset + bytes;
        return offset;
    }

    GsGpu::Loose GsGpu::looseBlock(const char *program)
    {
        const VkDeviceSize offset = alloc(m_uniforms, kLooseRange, m_uboAlign, kLooseRange);
        uint8_t *data = static_cast<uint8_t *>(m_uniforms.buffer.mapped) + offset;
        std::memset(data, 0, kLooseRange);
        (void)program;
        return {data, offset};
    }

    void GsGpu::setLoose(const Loose &block, const char *program, const char *member, const void *value, size_t bytes)
    {
        uint32_t offset = 0, blockBytes = 0;
        if (!findLooseUniform(program, member, offset, blockBytes) || offset + bytes > kLooseRange)
        {
            fail(std::string("no uniform ") + program + "." + member);
            return;
        }
        std::memcpy(block.data + offset, value, bytes);
    }

    void GsGpu::bind(VkPipelineBindPoint point, VkPipeline pipeline, VkDescriptorSet set, VkDeviceSize drawParams,
                     VkDeviceSize loose, VkDeviceSize staging)
    {
        VkCommandBuffer cmd = commands();
        vkCmdBindPipeline(cmd, point, pipeline);
        // Dynamic offsets in binding order: DrawParams (0), loose (7), staging (11).
        const uint32_t offsets[3] = {static_cast<uint32_t>(drawParams), static_cast<uint32_t>(loose),
                                     static_cast<uint32_t>(staging)};
        vkCmdBindDescriptorSets(cmd, point, m_layout, 0, 1, &set, 3, offsets);
    }

    bool GsGpu::flush()
    {
        if (m_commands == VK_NULL_HANDLE)
            return m_error.empty();
        VkCommandBuffer cmd = m_commands;
        m_commands = VK_NULL_HANDLE;
        const bool submitted = m_vk.submitAndWait(cmd);
        m_uniforms.used = m_vertices.used = m_staging.used = 0;
        ++m_stats.flushes;
        if (!submitted)
            return fail("submit (device lost or timed out)");
        return m_error.empty();
    }

    void GsGpu::uploadVram(uint32_t offset, uint32_t bytes, const uint8_t *data)
    {
        if (bytes == 0u || offset >= kVramBytes)
            return;
        bytes = std::min(bytes, kVramBytes - offset);
        makeRoom(0, 0, bytes + 16u);
        const VkDeviceSize staged = alloc(m_staging, bytes, 16, bytes);
        std::memcpy(static_cast<uint8_t *>(m_staging.buffer.mapped) + staged, data, bytes);
        const VkBufferCopy region{staged, offset, bytes};
        vkCmdCopyBuffer(commands(), m_staging.buffer.buffer, m_vram.buffer, 1, &region);
        barrier();
    }

    bool GsGpu::downloadVram(uint8_t *out)
    {
        const VkBufferCopy region{0, 0, kVramBytes};
        vkCmdCopyBuffer(commands(), m_vram.buffer, m_readback.buffer, 1, &region);
        barrier();
        if (!flush())
            return false;
        std::memcpy(out, m_readback.mapped, kVramBytes);
        return true;
    }

    bool GsGpu::downloadClut(uint32_t slot, std::vector<uint32_t> &out)
    {
        const VkDeviceSize bytes = 512u * sizeof(uint32_t);
        const VkBufferCopy region{VkDeviceSize(slot) * bytes, 0, bytes};
        vkCmdCopyBuffer(commands(), m_clut.buffer, m_readback.buffer, 1, &region);
        barrier();
        if (!flush())
            return false;
        const uint32_t *words = static_cast<const uint32_t *>(m_readback.mapped);
        out.assign(words, words + 512u);
        return true;
    }

    void GsGpu::hostToLocal(uint32_t dbp, uint32_t dbw, uint32_t dpsm, uint32_t dsax, uint32_t dsay, uint32_t rrw,
                            uint32_t first, uint32_t pixels, const uint8_t *data, size_t bytes)
    {
        if (pixels == 0u || bytes == 0u)
            return;
        if (bytes > kStagingRange)
        {
            fail("host transfer larger than the staging range");
            return;
        }
        // Whole words: the shader reads the stream as uints.
        const VkDeviceSize padded = (bytes + 3u) & ~VkDeviceSize(3u);
        makeRoom(0, kLooseRange + m_uboAlign, kStagingRange + m_ssboAlign);
        const VkDeviceSize staged = alloc(m_staging, padded, m_ssboAlign, kStagingRange);
        uint8_t *dst = static_cast<uint8_t *>(m_staging.buffer.mapped) + staged;
        std::memcpy(dst, data, bytes);
        std::memset(dst + bytes, 0, padded - bytes);
        const Loose loose = looseBlock("hostToLocal");
        const uint32_t dest[4] = {dbp, std::max<uint32_t>(dbw, 1u), dpsm, rrw};
        const uint32_t pos[4] = {dsax, dsay, first, pixels};
        const uint32_t bits = streamBits(dpsm);
        setLoose(loose, "hostToLocal", "u_dest", dest, sizeof(dest));
        setLoose(loose, "hostToLocal", "u_pos", pos, sizeof(pos));
        setLoose(loose, "hostToLocal", "u_bits", &bits, sizeof(bits));
        bind(VK_PIPELINE_BIND_POINT_COMPUTE, m_hostToLocal, m_baseSet, 0, loose.offset, staged);
        vkCmdDispatch(commands(), (pixels + 63u) / 64u, 1u, 1u);
        barrier();
    }

    void GsGpu::localToLocal(uint32_t sbp, uint32_t sbw, uint32_t spsm, uint32_t ssax, uint32_t ssay, uint32_t dbp,
                             uint32_t dbw, uint32_t dpsm, uint32_t dsax, uint32_t dsay, uint32_t rrw, uint32_t rrh,
                             uint32_t dir, bool overlap)
    {
        if (rrw == 0u || rrh == 0u)
            return;
        makeRoom(0, kLooseRange + m_uboAlign, 0);
        const Loose loose = looseBlock("localToLocal");
        const uint32_t source[4] = {sbp, std::max<uint32_t>(sbw, 1u), spsm, ssax};
        const uint32_t dest[4] = {dbp, std::max<uint32_t>(dbw, 1u), dpsm, dsax};
        const uint32_t rect[4] = {rrw, rrh, ssay, dsay};
        const uint32_t mode[2] = {dir, overlap ? 1u : 0u};
        setLoose(loose, "localToLocal", "u_source", source, sizeof(source));
        setLoose(loose, "localToLocal", "u_dest", dest, sizeof(dest));
        setLoose(loose, "localToLocal", "u_rect", rect, sizeof(rect));
        setLoose(loose, "localToLocal", "u_mode", mode, sizeof(mode));
        bind(VK_PIPELINE_BIND_POINT_COMPUTE, m_localToLocal, m_baseSet, 0, loose.offset, 0);
        vkCmdDispatch(commands(), overlap ? 1u : (rrw * rrh + 63u) / 64u, 1u, 1u);
        barrier();
    }

    void GsGpu::copyClutSlot(uint32_t from, uint32_t to)
    {
        if (from == to)
            return;
        const VkDeviceSize bytes = 512u * sizeof(uint32_t);
        const VkBufferCopy region{VkDeviceSize(from) * bytes, VkDeviceSize(to) * bytes, bytes};
        vkCmdCopyBuffer(commands(), m_clut.buffer, m_clut.buffer, 1, &region);
        barrier();
    }

    void GsGpu::clutLoad(uint32_t cpsm, uint32_t cbp, uint32_t csm, uint32_t csa, uint32_t cbw, uint32_t cou,
                         uint32_t cov, bool fourBit, uint32_t slot)
    {
        makeRoom(0, kLooseRange + m_uboAlign, 0);
        const Loose loose = looseBlock("clutLoad");
        const uint32_t clut[4] = {cpsm, cbp, csm, csa};
        const uint32_t clut2[4] = {cbw, cou, cov, fourBit ? 1u : 0u};
        const uint32_t base = slot * 512u;
        setLoose(loose, "clutLoad", "u_clut", clut, sizeof(clut));
        setLoose(loose, "clutLoad", "u_clut2", clut2, sizeof(clut2));
        setLoose(loose, "clutLoad", "u_clutBase", &base, sizeof(base));
        bind(VK_PIPELINE_BIND_POINT_COMPUTE, m_clutLoad, m_baseSet, 0, loose.offset, 0);
        vkCmdDispatch(commands(), 1u, 1u, 1u);
        barrier();
    }

    GsGpu::Target *GsGpu::makeTarget(bool depth, uint32_t width, uint32_t height)
    {
        auto target = std::make_unique<Target>();
        target->depth = depth;
        target->width = width;
        target->height = height;
        if (depth)
        {
            if (!makeImage(kDepthFormat, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                           width, height, true, target->image, target->memory, target->view))
                return nullptr;
        }
        else if (!makeImage(kColorFormat,
                            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                            width, height, false, target->image, target->memory, target->view) ||
                 !makeImage(kColorFormat, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, width,
                            height, false, target->feedback, target->feedbackMemory, target->feedbackView))
            return nullptr;
        target->resolveSet = makeSet(target->view, m_dummyView);
        target->drawSet = depth ? m_baseSet : makeSet(m_dummyView, target->feedbackView);
        if (target->resolveSet == VK_NULL_HANDLE || target->drawSet == VK_NULL_HANDLE)
            return nullptr;
        // Moved to GENERAL at the start of the next command buffer; a buffer
        // already being recorded gets it now.
        m_newTargets.push_back(target.get());
        if (m_commands != VK_NULL_HANDLE)
            flush();
        m_targets.push_back(std::move(target));
        return m_targets.back().get();
    }

    void GsGpu::loadRows(Target &target, uint32_t block, uint32_t bw, uint32_t psm, uint32_t y0, uint32_t rows)
    {
        if (rows == 0u || y0 >= target.height)
            return;
        rows = std::min(rows, target.height - y0);
        const char *program = target.depth ? "loadDepth" : "loadColor";
        makeRoom(0, kLooseRange + m_uboAlign, 0);
        const Loose loose = looseBlock(program);
        const uint32_t buffer[3] = {block, std::max<uint32_t>(bw, 1u), psm};
        const uint32_t scale = 1u;
        setLoose(loose, program, "u_buffer", buffer, sizeof(buffer));
        setLoose(loose, program, "u_scale", &scale, sizeof(scale));
        VkCommandBuffer cmd = commands();
        VkRenderingAttachmentInfo attachment{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        attachment.imageView = target.view;
        attachment.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; // the other rows stay
        attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
        rendering.renderArea = {{0, static_cast<int32_t>(y0)}, {target.width, rows}};
        rendering.layerCount = 1;
        if (target.depth)
            rendering.pDepthAttachment = &attachment;
        else
        {
            rendering.colorAttachmentCount = 1;
            rendering.pColorAttachments = &attachment;
        }
        vkCmdBeginRendering(cmd, &rendering);
        bind(VK_PIPELINE_BIND_POINT_GRAPHICS, target.depth ? m_loadDepth : m_loadColor, m_baseSet, 0, loose.offset, 0);
        const VkViewport viewport{0.0f, 0.0f, float(target.width), float(target.height), 0.0f, 1.0f};
        const VkRect2D scissor{{0, static_cast<int32_t>(y0)}, {target.width, rows}};
        vkCmdSetViewport(cmd, 0, 1, &viewport);
        vkCmdSetScissor(cmd, 0, 1, &scissor);
        vkCmdDraw(cmd, 3, 1, 0, 0);
        vkCmdEndRendering(cmd);
        barrier();
    }

    void GsGpu::resolveRows(Target &target, uint32_t block, uint32_t bw, uint32_t psm, uint32_t y0, uint32_t rows)
    {
        if (rows == 0u || y0 >= target.height)
            return;
        rows = std::min(rows, target.height - y0);
        makeRoom(0, kLooseRange + m_uboAlign, 0);
        const Loose loose = looseBlock("resolve");
        const uint32_t buffer[4] = {block, std::max<uint32_t>(bw, 1u), psm, target.depth ? 1u : 0u};
        const uint32_t range[3] = {y0, rows, target.width};
        const uint32_t scale = 1u;
        setLoose(loose, "resolve", "u_buffer", buffer, sizeof(buffer));
        setLoose(loose, "resolve", "u_rows", range, sizeof(range));
        setLoose(loose, "resolve", "u_scale", &scale, sizeof(scale));
        bind(VK_PIPELINE_BIND_POINT_COMPUTE, m_resolve, target.resolveSet, 0, loose.offset, 0);
        vkCmdDispatch(commands(), (target.width + 63u) / 64u, (rows + 3u) / 4u, 1u);
        barrier();
    }

    void GsGpu::draw(Target &color, Target *depth, const DrawSetup &setup, const Vertex *vertices, size_t count)
    {
        if (count == 0u)
            return;
        if (setup.useDepth && depth == nullptr)
        {
            fail("draw needs a depth target");
            return;
        }
        const int32_t x0 = setup.scissor[0], y0 = setup.scissor[1];
        int32_t x1 = setup.scissor[2], y1 = setup.scissor[3];
        // The render area has to fit every attachment; a depth buffer can be
        // shorter than the frame (GL draws the intersection too).
        x1 = std::min<int32_t>(x1, static_cast<int32_t>(color.width) - 1);
        y1 = std::min<int32_t>(y1, static_cast<int32_t>(color.height) - 1);
        if (setup.useDepth)
        {
            x1 = std::min<int32_t>(x1, static_cast<int32_t>(depth->width) - 1);
            y1 = std::min<int32_t>(y1, static_cast<int32_t>(depth->height) - 1);
        }
        if (x1 < x0 || y1 < y0)
            return;
        VkPipeline pipeline = drawPipeline(setup.pipeline);
        if (pipeline == VK_NULL_HANDLE)
            return;
        const VkDeviceSize vertexBytes = count * sizeof(Vertex);
        if (vertexBytes > m_vertices.buffer.size)
        {
            fail("draw batch larger than the vertex ring");
            return;
        }
        makeRoom(vertexBytes + sizeof(Vertex), 2u * (kLooseRange + m_uboAlign), 0);
        const VkDeviceSize vertexOffset = alloc(m_vertices, vertexBytes, sizeof(Vertex), vertexBytes);
        std::memcpy(static_cast<uint8_t *>(m_vertices.buffer.mapped) + vertexOffset, vertices, vertexBytes);
        const VkDeviceSize paramsOffset = alloc(m_uniforms, sizeof(DrawParams), m_uboAlign, kLooseRange);
        std::memcpy(static_cast<uint8_t *>(m_uniforms.buffer.mapped) + paramsOffset, &setup.params, sizeof(DrawParams));
        const Loose loose = looseBlock("draw");
        const int32_t alphaPass = 0;
        setLoose(loose, "draw", "u_alphaPass", &alphaPass, sizeof(alphaPass));

        VkCommandBuffer cmd = commands();
        if (setup.readsTarget)
        {
            // GL samples the bound target after a texture barrier; here the
            // draw samples a copy taken just before it (the same values).
            VkImageCopy region{};
            region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.dstSubresource = region.srcSubresource;
            region.srcOffset = region.dstOffset = {x0, y0, 0};
            region.extent = {static_cast<uint32_t>(x1 - x0 + 1), static_cast<uint32_t>(y1 - y0 + 1), 1};
            vkCmdCopyImage(cmd, color.image, VK_IMAGE_LAYOUT_GENERAL, color.feedback, VK_IMAGE_LAYOUT_GENERAL, 1,
                           &region);
            barrier();
        }
        VkRenderingAttachmentInfo colorAttachment{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        colorAttachment.imageView = color.view;
        colorAttachment.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        colorAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        colorAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingAttachmentInfo depthAttachment = colorAttachment;
        const VkRect2D area{{x0, y0}, {static_cast<uint32_t>(x1 - x0 + 1), static_cast<uint32_t>(y1 - y0 + 1)}};
        VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
        rendering.renderArea = area;
        rendering.layerCount = 1;
        rendering.colorAttachmentCount = 1;
        rendering.pColorAttachments = &colorAttachment;
        if (setup.useDepth)
        {
            depthAttachment.imageView = depth->view;
            rendering.pDepthAttachment = &depthAttachment;
        }
        vkCmdBeginRendering(cmd, &rendering);
        bind(VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline, color.drawSet, paramsOffset, loose.offset, 0);
        const VkViewport viewport{0.0f, 0.0f, float(color.width), float(color.height), 0.0f, 1.0f};
        vkCmdSetViewport(cmd, 0, 1, &viewport);
        vkCmdSetScissor(cmd, 0, 1, &area);
        vkCmdBindVertexBuffers(cmd, 0, 1, &m_vertices.buffer.buffer, &vertexOffset);
        vkCmdDraw(cmd, static_cast<uint32_t>(count), 1, 0, 0);
        vkCmdEndRendering(cmd);
        barrier();
        ++m_stats.draws;
        m_stats.vertices += count;
    }
}

#endif
