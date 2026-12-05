#include "runtime/gs/vk/vk_draw.h"

#if defined(PS2X_HAS_VULKAN)

#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/gs_gpu_backend.h"
#include "runtime/gs/ps2_gs_memory.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <random>

namespace gsvk
{
    namespace
    {
        constexpr VkFormat kColorFormat = VK_FORMAT_R8G8B8A8_UNORM;
        constexpr VkFormat kDepthFormat = VK_FORMAT_D32_SFLOAT;
        // Bindings (tools/gen_vk_shaders.py): DrawParams 0, loose uniforms 7,
        // VRAM 8, swizzle 9, CLUT pool 10, textures 16 + GL unit.
        constexpr uint32_t kBindDrawParams = 0, kBindLoose = 7, kBindVram = 8, kBindSwizzle = 9, kBindClut = 10;
        constexpr uint32_t kBindSource = 16, kBindTarget = 17, kBindRtTex = 19, kBindReplTex = 20;
        constexpr VkDeviceSize kVertexBytes = 4u << 20;
        constexpr uint8_t PSM_CT24 = 0x01, PSM_CT32 = 0x00;

        void fullBarrier(VkCommandBuffer commands)
        {
            // Each pass is its own submission: make the previous one's writes
            // visible to everything this one does.
            VkMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
            barrier.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            barrier.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
            barrier.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            barrier.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            dep.memoryBarrierCount = 1;
            dep.pMemoryBarriers = &barrier;
            vkCmdPipelineBarrier2(commands, &dep);
        }
    }

    // ------------------------------------------------------ state translation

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

    // ------------------------------------------------------------------ GsDraw

    GsDraw::GsDraw(Context &vk, GsMemory &memory, uint32_t scale) : m_vk(vk), m_memory(memory), m_scale(scale)
    {
        if (!makeBuffer(m_drawParams, 256, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT) ||
            !makeBuffer(m_loose, 256, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT) ||
            !makeBuffer(m_vertices, kVertexBytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT))
            return;
        if (!makeImage(kColorFormat, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, 1, 1, false, m_dummy,
                       m_dummyMemory, m_dummyView))
            return;

        VkSamplerCreateInfo samplerInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        samplerInfo.magFilter = samplerInfo.minFilter = VK_FILTER_NEAREST;
        samplerInfo.addressModeU = samplerInfo.addressModeV = samplerInfo.addressModeW =
            VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        samplerInfo.maxLod = 0.0f;
        if (vkCreateSampler(m_vk.device(), &samplerInfo, nullptr, &m_sampler) != VK_SUCCESS)
        {
            fail("sampler");
            return;
        }

        const VkShaderStageFlags all = VK_SHADER_STAGE_ALL;
        const VkDescriptorSetLayoutBinding bindings[] = {
            {kBindDrawParams, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, all, nullptr},
            {kBindLoose, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, all, nullptr},
            {kBindVram, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, all, nullptr},
            {kBindSwizzle, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, all, nullptr},
            {kBindClut, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, all, nullptr},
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
        const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2},
                                              {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3},
                                              {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4}};
        VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        poolInfo.maxSets = 1;
        poolInfo.poolSizeCount = 3;
        poolInfo.pPoolSizes = sizes;
        if (vkCreateDescriptorPool(m_vk.device(), &poolInfo, nullptr, &m_pool) != VK_SUCCESS)
        {
            fail("descriptor pool");
            return;
        }
        VkDescriptorSetAllocateInfo allocInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        allocInfo.descriptorPool = m_pool;
        allocInfo.descriptorSetCount = 1;
        allocInfo.pSetLayouts = &m_setLayout;
        if (vkAllocateDescriptorSets(m_vk.device(), &allocInfo, &m_set) != VK_SUCCESS)
        {
            fail("descriptor set");
            return;
        }
        const VkDescriptorBufferInfo buffers[] = {{m_drawParams.buffer, 0, sizeof(DrawParams)},
                                                  {m_loose.buffer, 0, 256},
                                                  {m_memory.vram(), 0, VK_WHOLE_SIZE},
                                                  {m_memory.swizzle(), 0, VK_WHOLE_SIZE},
                                                  {m_memory.clutPool(), 0, VK_WHOLE_SIZE}};
        VkWriteDescriptorSet writes[5]{};
        for (uint32_t i = 0; i < 5; ++i)
        {
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet = m_set;
            writes[i].dstBinding = bindings[i].binding;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = bindings[i].descriptorType;
            writes[i].pBufferInfo = &buffers[i];
        }
        vkUpdateDescriptorSets(m_vk.device(), 5, writes, 0, nullptr);
        bindImages(m_dummyView, m_dummyView);

        // Compute: resolve.
        {
            VkShaderModule shader = module("resolve", "comp");
            if (shader == VK_NULL_HANDLE)
                return;
            VkComputePipelineCreateInfo info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
            info.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
            info.stage.module = shader;
            info.stage.pName = "main";
            info.layout = m_layout;
            const VkResult result =
                vkCreateComputePipelines(m_vk.device(), VK_NULL_HANDLE, 1, &info, nullptr, &m_resolve);
            vkDestroyShaderModule(m_vk.device(), shader, nullptr);
            if (result != VK_SUCCESS)
            {
                fail("resolve pipeline");
                return;
            }
        }
        PipelineKey loadColorKey;
        loadColorKey.colorMask = 0xF;
        m_loadColor = graphicsPipeline("loadColor", loadColorKey, true, false, false);
        PipelineKey loadDepthKey;
        loadDepthKey.depth = true;
        loadDepthKey.depthFunc = 1; // always
        loadDepthKey.depthWrite = true;
        m_loadDepth = graphicsPipeline("loadDepth", loadDepthKey, false, true, false);
        if (m_loadColor == VK_NULL_HANDLE || m_loadDepth == VK_NULL_HANDLE)
            return;

        // The dummy image starts in the layout everything here uses.
        VkCommandBuffer commands = begin();
        if (commands == VK_NULL_HANDLE)
            return;
        VkImageMemoryBarrier2 toGeneral{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        toGeneral.srcStageMask = VK_PIPELINE_STAGE_2_NONE;
        toGeneral.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        toGeneral.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT;
        toGeneral.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        toGeneral.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        toGeneral.srcQueueFamilyIndex = toGeneral.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toGeneral.image = m_dummy;
        toGeneral.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.imageMemoryBarrierCount = 1;
        dep.pImageMemoryBarriers = &toGeneral;
        vkCmdPipelineBarrier2(commands, &dep);
        if (!submit(commands, "dummy image"))
            return;
        m_ok = true;
    }

    GsDraw::~GsDraw()
    {
        VkDevice device = m_vk.device();
        vkDeviceWaitIdle(device);
        for (auto &entry : m_drawPipelines)
            vkDestroyPipeline(device, entry.second, nullptr);
        for (VkPipeline p : {m_loadColor, m_loadDepth, m_resolve})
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
        for (Buffer *b : {&m_drawParams, &m_loose, &m_vertices})
        {
            if (b->mapped != nullptr)
                vkUnmapMemory(device, b->memory);
            vkDestroyBuffer(device, b->buffer, nullptr);
            vkFreeMemory(device, b->memory, nullptr);
        }
    }

    bool GsDraw::fail(const std::string &why)
    {
        if (m_error.empty())
            m_error = why;
        return false;
    }

    bool GsDraw::makeBuffer(Buffer &b, VkDeviceSize size, VkBufferUsageFlags usage)
    {
        VkDevice device = m_vk.device();
        VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        info.size = size;
        info.usage = usage;
        if (vkCreateBuffer(device, &info, nullptr, &b.buffer) != VK_SUCCESS)
            return fail("buffer creation");
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(device, b.buffer, &req);
        VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        alloc.allocationSize = req.size;
        alloc.memoryTypeIndex = m_vk.findMemoryType(
            req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (alloc.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(device, &alloc, nullptr, &b.memory) != VK_SUCCESS ||
            vkBindBufferMemory(device, b.buffer, b.memory, 0) != VK_SUCCESS ||
            vkMapMemory(device, b.memory, 0, size, 0, &b.mapped) != VK_SUCCESS)
            return fail("buffer memory");
        std::memset(b.mapped, 0, size);
        b.size = size;
        return true;
    }

    bool GsDraw::makeImage(VkFormat format, VkImageUsageFlags usage, uint32_t w, uint32_t h, bool depth,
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
        VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        alloc.allocationSize = req.size;
        alloc.memoryTypeIndex = m_vk.findMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (alloc.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(device, &alloc, nullptr, &memory) != VK_SUCCESS ||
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

    VkShaderModule GsDraw::module(const char *program, const char *stage)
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

    VkPipeline GsDraw::graphicsPipeline(const char *program, const PipelineKey &key, bool colorAttachment,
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
            // GL: one = src*1 (+/-) dst*src1 for colour, alpha replaced.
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

    VkPipeline GsDraw::drawPipeline(const PipelineKey &key)
    {
        auto it = m_drawPipelines.find(key.packed());
        if (it != m_drawPipelines.end())
            return it->second;
        VkPipeline pipeline = graphicsPipeline("draw", key, true, key.depth, true);
        if (pipeline != VK_NULL_HANDLE)
            m_drawPipelines.emplace(key.packed(), pipeline);
        return pipeline;
    }

    bool GsDraw::setLoose(const char *program, const char *member, const void *value, size_t bytes)
    {
        uint32_t offset = 0, blockBytes = 0;
        if (!findLooseUniform(program, member, offset, blockBytes) || offset + bytes > 256u)
            return fail(std::string("no uniform ") + program + "." + member);
        std::memcpy(static_cast<uint8_t *>(m_loose.mapped) + offset, value, bytes);
        return true;
    }

    void GsDraw::bindImages(VkImageView source, VkImageView feedback)
    {
        const VkDescriptorImageInfo images[] = {{m_sampler, source, VK_IMAGE_LAYOUT_GENERAL},
                                                {m_sampler, feedback, VK_IMAGE_LAYOUT_GENERAL},
                                                {m_sampler, m_dummyView, VK_IMAGE_LAYOUT_GENERAL},
                                                {m_sampler, m_dummyView, VK_IMAGE_LAYOUT_GENERAL}};
        const uint32_t bindings[] = {kBindSource, kBindTarget, kBindRtTex, kBindReplTex};
        VkWriteDescriptorSet writes[4]{};
        for (uint32_t i = 0; i < 4; ++i)
        {
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet = m_set;
            writes[i].dstBinding = bindings[i];
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[i].pImageInfo = &images[i];
        }
        vkUpdateDescriptorSets(m_vk.device(), 4, writes, 0, nullptr);
    }

    VkCommandBuffer GsDraw::begin()
    {
        VkCommandBuffer commands = m_vk.beginOneShot();
        if (commands == VK_NULL_HANDLE)
        {
            fail("command buffer");
            return VK_NULL_HANDLE;
        }
        fullBarrier(commands);
        return commands;
    }

    bool GsDraw::submit(VkCommandBuffer commands, const char *what)
    {
        return m_vk.submitAndWait(commands) || fail(std::string("submit ") + what);
    }

    GsDraw::Target *GsDraw::makeTarget(bool depth, uint32_t block, uint32_t bw, uint32_t psm, uint32_t height)
    {
        auto target = std::make_unique<Target>();
        target->depth = depth;
        target->block = block;
        target->bw = std::max<uint32_t>(bw, 1u);
        target->psm = psm;
        target->width = target->bw * 64u;
        target->height = height;
        const uint32_t w = target->width * m_scale, h = target->height * m_scale;
        if (depth)
        {
            if (!makeImage(kDepthFormat, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, w, h,
                           true, target->image, target->memory, target->view))
                return nullptr;
        }
        else if (!makeImage(kColorFormat,
                            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                            w, h, false, target->image, target->memory, target->view) ||
                 !makeImage(kColorFormat, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, w, h, false,
                            target->feedback, target->feedbackMemory, target->feedbackView))
            return nullptr;

        VkCommandBuffer commands = begin();
        if (commands == VK_NULL_HANDLE)
            return nullptr;
        VkImageMemoryBarrier2 barriers[2]{};
        uint32_t count = 0;
        for (VkImage image : {target->image, target->feedback})
        {
            if (image == VK_NULL_HANDLE)
                continue;
            VkImageMemoryBarrier2 &b = barriers[count++];
            b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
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
        }
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.imageMemoryBarrierCount = count;
        dep.pImageMemoryBarriers = barriers;
        vkCmdPipelineBarrier2(commands, &dep);
        if (!submit(commands, "target layout"))
            return nullptr;
        m_targets.push_back(std::move(target));
        return m_targets.back().get();
    }

    bool GsDraw::load(Target &target)
    {
        const char *program = target.depth ? "loadDepth" : "loadColor";
        const uint32_t buffer[3] = {target.block, target.bw, target.psm};
        if (!setLoose(program, "u_buffer", buffer, sizeof(buffer)) ||
            !setLoose(program, "u_scale", &m_scale, sizeof(m_scale)))
            return false;
        bindImages(m_dummyView, m_dummyView);
        VkCommandBuffer commands = begin();
        if (commands == VK_NULL_HANDLE)
            return false;
        const uint32_t w = target.width * m_scale, h = target.height * m_scale;
        VkRenderingAttachmentInfo attachment{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        attachment.imageView = target.view;
        attachment.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        attachment.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
        rendering.renderArea = {{0, 0}, {w, h}};
        rendering.layerCount = 1;
        if (target.depth)
            rendering.pDepthAttachment = &attachment;
        else
        {
            rendering.colorAttachmentCount = 1;
            rendering.pColorAttachments = &attachment;
        }
        vkCmdBeginRendering(commands, &rendering);
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, target.depth ? m_loadDepth : m_loadColor);
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, m_layout, 0, 1, &m_set, 0, nullptr);
        const VkViewport viewport{0.0f, 0.0f, float(w), float(h), 0.0f, 1.0f};
        const VkRect2D scissor{{0, 0}, {w, h}};
        vkCmdSetViewport(commands, 0, 1, &viewport);
        vkCmdSetScissor(commands, 0, 1, &scissor);
        vkCmdDraw(commands, 3, 1, 0, 0);
        vkCmdEndRendering(commands);
        return submit(commands, program);
    }

    bool GsDraw::resolve(Target &target)
    {
        const uint32_t buffer[4] = {target.block, target.bw, target.psm, target.depth ? 1u : 0u};
        const uint32_t rows[3] = {0u, target.height, target.width};
        if (!setLoose("resolve", "u_buffer", buffer, sizeof(buffer)) ||
            !setLoose("resolve", "u_rows", rows, sizeof(rows)) ||
            !setLoose("resolve", "u_scale", &m_scale, sizeof(m_scale)))
            return false;
        bindImages(target.view, m_dummyView);
        VkCommandBuffer commands = begin();
        if (commands == VK_NULL_HANDLE)
            return false;
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, m_resolve);
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, m_layout, 0, 1, &m_set, 0, nullptr);
        vkCmdDispatch(commands, (target.width + 63u) / 64u, (target.height + 3u) / 4u, 1u);
        return submit(commands, "resolve");
    }

    bool GsDraw::draw(Target &color, Target *depth, const DrawSetup &setup, const std::vector<Vertex> &vertices)
    {
        if (vertices.empty())
            return true;
        if (vertices.size() * sizeof(Vertex) > kVertexBytes)
            return fail("too many vertices");
        if (setup.useDepth && depth == nullptr)
            return fail("draw needs a depth target");
        const int32_t x0 = setup.scissor[0], y0 = setup.scissor[1], x1 = setup.scissor[2], y1 = setup.scissor[3];
        if (x1 < x0 || y1 < y0)
            return true;
        VkPipeline pipeline = drawPipeline(setup.pipeline);
        if (pipeline == VK_NULL_HANDLE)
            return false;
        std::memcpy(m_vertices.mapped, vertices.data(), vertices.size() * sizeof(Vertex));
        std::memcpy(m_drawParams.mapped, &setup.params, sizeof(DrawParams));
        const int32_t alphaPass = 0;
        if (!setLoose("draw", "u_alphaPass", &alphaPass, sizeof(alphaPass)))
            return false;
        bindImages(m_dummyView, color.feedbackView);

        VkCommandBuffer commands = begin();
        if (commands == VK_NULL_HANDLE)
            return false;
        const uint32_t w = color.width * m_scale, h = color.height * m_scale;
        if (setup.readsTarget)
        {
            // GL samples the bound target after a texture barrier; Vulkan
            // samples a copy taken before the draw (the same values).
            VkImageCopy region{};
            region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.dstSubresource = region.srcSubresource;
            region.extent = {w, h, 1};
            vkCmdCopyImage(commands, color.image, VK_IMAGE_LAYOUT_GENERAL, color.feedback, VK_IMAGE_LAYOUT_GENERAL, 1,
                           &region);
            fullBarrier(commands);
        }
        VkRenderingAttachmentInfo colorAttachment{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        colorAttachment.imageView = color.view;
        colorAttachment.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        colorAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        colorAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingAttachmentInfo depthAttachment = colorAttachment;
        VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
        rendering.renderArea = {{0, 0}, {w, h}};
        rendering.layerCount = 1;
        rendering.colorAttachmentCount = 1;
        rendering.pColorAttachments = &colorAttachment;
        if (setup.useDepth)
        {
            depthAttachment.imageView = depth->view;
            rendering.pDepthAttachment = &depthAttachment;
        }
        vkCmdBeginRendering(commands, &rendering);
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, m_layout, 0, 1, &m_set, 0, nullptr);
        const VkViewport viewport{0.0f, 0.0f, float(w), float(h), 0.0f, 1.0f};
        const int32_t s = static_cast<int32_t>(m_scale);
        const VkRect2D scissor{{x0 * s, y0 * s},
                               {static_cast<uint32_t>((x1 - x0 + 1) * s), static_cast<uint32_t>((y1 - y0 + 1) * s)}};
        vkCmdSetViewport(commands, 0, 1, &viewport);
        vkCmdSetScissor(commands, 0, 1, &scissor);
        const VkDeviceSize offset = 0;
        vkCmdBindVertexBuffers(commands, 0, 1, &m_vertices.buffer, &offset);
        vkCmdDraw(commands, static_cast<uint32_t>(vertices.size()), 1, 0, 0);
        vkCmdEndRendering(commands);
        return submit(commands, "draw");
    }

    // ------------------------------------------------------------------ test

    namespace
    {
        GSVertex vtx(float x, float y, uint32_t z, uint32_t rgba, float s = 0.0f, float t = 0.0f, float q = 1.0f,
                     uint8_t fog = 0)
        {
            GSVertex v;
            v.x = x;
            v.y = y;
            v.z = z;
            v.r = rgba & 0xFFu;
            v.g = (rgba >> 8) & 0xFFu;
            v.b = (rgba >> 16) & 0xFFu;
            v.a = rgba >> 24;
            v.s = s;
            v.t = t;
            v.q = q;
            // Fixed-point texel coordinates for FST draws: s, t are texels.
            v.u = static_cast<uint16_t>(s * 16.0f);
            v.v = static_cast<uint16_t>(t * 16.0f);
            v.fog = fog;
            return v;
        }

        struct Case
        {
            const char *name;
            GSDrawState state;
            std::vector<std::vector<GSVertex>> prims;
        };
    }

    bool drawTest(Context &vk)
    {
        GsMemory memory(vk);
        if (!memory.ok())
        {
            std::cerr << "[vk] draw: memory setup failed (" << memory.error() << ")" << std::endl;
            return false;
        }
        GsDraw gpu(vk, memory, 1);
        if (!gpu.ok())
        {
            std::cerr << "[vk] draw: setup failed (" << gpu.error() << ")" << std::endl;
            return false;
        }

        // Layout: frame 256x128 CT32 at page 0, Z32 at page 16, a T8 texture
        // (128x64) at block 0x2000, a CT32 one (64x64) at 0x2800, a CT32
        // palette (16x16) at 0x3000.
        constexpr uint32_t kFbw = 4, kWidth = 256, kHeight = 128, kZbp = 16;
        constexpr uint32_t kT8 = 0x2000, kCt32Tex = 0x2800, kPalette = 0x3000;
        const size_t vramBytes = 4u << 20;
        std::vector<uint8_t> cpuVram(vramBytes, 0u);
        GSCpuBackend cpu;
        cpu.Initialize(cpuVram.data(), static_cast<uint32_t>(vramBytes));
        std::mt19937 rng(99u);
        {
            for (uint8_t &b : cpuVram)
                b = static_cast<uint8_t>(rng());
            // Depth starts at values a 32-bit float holds exactly (the GL
            // renderer's depth targets are float, like these).
            for (size_t i = kZbp * 32u * 256u; i < kZbp * 32u * 256u + kWidth * kHeight * 4u; i += 4)
            {
                const uint32_t z = (rng() & 0x3FFu) << 12;
                std::memcpy(&cpuVram[i], &z, 4);
            }
        }
        auto upload = [&](uint32_t dbp, uint32_t dbw, uint32_t psm, uint32_t w, uint32_t h,
                          const std::vector<uint8_t> &data)
        {
            GSTransferCommand command;
            command.bitbltbuf.dbp = dbp;
            command.bitbltbuf.dbw = static_cast<uint8_t>(dbw);
            command.bitbltbuf.dpsm = static_cast<uint8_t>(psm);
            command.trxreg.rrw = static_cast<uint16_t>(w);
            command.trxreg.rrh = static_cast<uint16_t>(h);
            command.direction = 0;
            cpu.BeginTransfer(command);
            cpu.UploadImage(data.data(), static_cast<uint32_t>(data.size()));
        };
        std::vector<uint8_t> t8(128 * 64), ct32Tex(64 * 64 * 4), palette(256 * 4);
        for (size_t i = 0; i < t8.size(); ++i)
            t8[i] = static_cast<uint8_t>((i % 128) / 8 + 16 * ((i / 128) / 8)); // 8x8 checks of indices
        for (size_t i = 0; i < ct32Tex.size(); ++i)
            ct32Tex[i] = static_cast<uint8_t>(rng());
        for (size_t i = 0; i < palette.size(); ++i)
            palette[i] = static_cast<uint8_t>(i % 4 == 3 ? (rng() & 0xFFu) : rng());
        upload(kT8, 2, 0x13, 128, 64, t8);
        upload(kCt32Tex, 1, 0x00, 64, 64, ct32Tex);
        upload(kPalette, 1, 0x00, 16, 16, palette);
        GSTex0Reg clutTex0;
        clutTex0.psm = 0x13;
        clutTex0.cbp = kPalette;
        clutTex0.cpsm = 0x00;
        clutTex0.cld = 1;
        cpu.LoadClut(clutTex0, GSTexClutReg{});
        if (!memory.writeAll(cpuVram.data()) || !memory.clutLoad(0x00, kPalette, 0, 0, 0, 0, 0, false, 1))
        {
            std::cerr << "[vk] draw: initial upload failed (" << memory.error() << ")" << std::endl;
            return false;
        }

        GsDraw::Target *color = gpu.makeTarget(false, 0, kFbw, 0x00, kHeight);
        GsDraw::Target *depth = gpu.makeTarget(true, kZbp * 32u, kFbw, 0x30, kHeight);
        if (color == nullptr || depth == nullptr)
        {
            std::cerr << "[vk] draw: targets failed (" << gpu.error() << ")" << std::endl;
            return false;
        }

        GSDrawState base;
        base.context.frame.fbp = 0;
        base.context.frame.fbw = kFbw;
        base.context.frame.psm = 0x00;
        base.context.scissor.x0 = 0;
        base.context.scissor.y0 = 0;
        base.context.scissor.x1 = kWidth - 1;
        base.context.scissor.y1 = kHeight - 1;
        base.context.zbuf.zbp = kZbp;
        base.context.zbuf.psm = 0x30;
        base.context.zbuf.zmask = true;
        base.context.test = (1ull << 16) | (1ull << 17); // ZTE, ZTST always
        base.colclamp = 1;
        base.prim.type = GS_PRIM_TRIANGLE;
        base.prim.iip = true;

        std::vector<Case> cases;
        auto add = [&](const char *name, auto edit, std::vector<std::vector<GSVertex>> prims)
        {
            Case c{name, base, std::move(prims)};
            edit(c.state);
            cases.push_back(std::move(c));
        };
        const auto none = [](GSDrawState &) {};
        add("flat triangle", [](GSDrawState &s) { s.prim.iip = false; },
            {{vtx(10, 5, 0, 0xFF0000FFu), vtx(200.5f, 20.25f, 0, 0xFF00FF00u), vtx(60.75f, 120, 0, 0x80FF8040u)}});
        add("gouraud triangle", none,
            {{vtx(3, 3, 0, 0xFF0000FFu), vtx(250, 40, 0, 0xFF00FF00u), vtx(100, 127, 0, 0x40FF0000u)},
             {vtx(250, 127, 0, 0x12345678u), vtx(180, 2.5f, 0, 0xFFFFFFFFu), vtx(130.125f, 90, 0, 0x00000000u)}});
        add("sprite, alpha blend",
            [](GSDrawState &s)
            {
                s.prim.type = GS_PRIM_SPRITE;
                s.prim.abe = true;
                s.context.alpha = 0x44; // (Cs - Cd) * As + Cd
            },
            {{vtx(16, 16, 0, 0), vtx(200, 100, 0, 0x403080F0u)}});
        add("subtract, FIX",
            [](GSDrawState &s)
            {
                s.prim.abe = true;
                s.context.alpha = 0xA4ull | (0x60ull << 32); // (Cs - Cd) * FIX, clamped
            },
            {{vtx(0, 0, 0, 0xFF808080u), vtx(255, 0, 0, 0xFFFFFFFFu), vtx(128, 127, 0, 0xFF202020u)}});
        add("blend with destination alpha",
            [](GSDrawState &s)
            {
                s.prim.abe = true;
                s.context.alpha = 0x11; // (Cd - Cs) * Ad + Cs
            },
            {{vtx(5, 120, 0, 0xFF2040FFu), vtx(240, 100, 0, 0x80FF4020u), vtx(120, 8, 0, 0x2000FF00u)}});
        add("T8 texture through the CLUT",
            [&](GSDrawState &s)
            {
                s.prim.type = GS_PRIM_SPRITE;
                s.prim.tme = true;
                s.prim.fst = true;
                s.context.tex0.tbp0 = kT8;
                s.context.tex0.tbw = 2;
                s.context.tex0.psm = 0x13;
                s.context.tex0.tw = 7;
                s.context.tex0.th = 6;
                s.context.tex0.tcc = 1;
                s.context.tex0.tfx = 0; // modulate
                s.context.tex0.cbp = kPalette;
                s.context.tex0.cpsm = 0x00;
                s.context.clamp = 1u | (1u << 2);
                s.textureWidth = 128;
                s.textureHeight = 64;
            },
            {{vtx(20, 10, 0, 0, 0, 0), vtx(148, 74, 0, 0x80808080u, 128, 64)},
             {vtx(150, 60, 0, 0, 10, 5), vtx(250, 125, 0, 0x60A0FF80u, 60, 40)}});
        add("CT32 texture, perspective, bilinear",
            [&](GSDrawState &s)
            {
                s.prim.tme = true;
                s.context.tex0.tbp0 = kCt32Tex;
                s.context.tex0.tbw = 1;
                s.context.tex0.psm = 0x00;
                s.context.tex0.tw = 6;
                s.context.tex0.th = 6;
                s.context.tex0.tcc = 1;
                s.context.tex0.tfx = 1; // decal
                s.context.tex1 = (1ull << 5) | (1ull << 6);
                s.linearFilter = true;
                s.textureWidth = 64;
                s.textureHeight = 64;
            },
            {{vtx(10, 10, 0, 0xFFFFFFFFu, 0.0f, 0.0f, 1.0f), vtx(240, 20, 0, 0xFFFFFFFFu, 0.5f, 0.0f, 0.5f),
              vtx(30, 120, 0, 0xFFFFFFFFu, 0.0f, 2.0f, 2.0f)}});
        add("depth test and write",
            [](GSDrawState &s)
            {
                s.context.zbuf.zmask = false;
                s.context.test = (1ull << 16) | (2ull << 17); // GEQUAL
            },
            {{vtx(10, 10, 0x200000, 0xFF0000FFu), vtx(200, 30, 0x200000, 0xFF0000FFu), vtx(60, 120, 0x200000, 0xFF0000FFu)},
             {vtx(40, 5, 0x100000, 0xFF00FF00u), vtx(250, 60, 0x100000, 0xFF00FF00u), vtx(90, 127, 0x100000, 0xFF00FF00u)},
             {vtx(100, 0, 0x300000, 0xFFFF0000u), vtx(255, 127, 0x300000, 0xFFFF0000u), vtx(0, 100, 0x300000, 0xFFFF0000u)}});
        add("depth, interpolated Z, greater",
            [](GSDrawState &s)
            {
                s.context.zbuf.zmask = false;
                s.context.test = (1ull << 16) | (3ull << 17);
            },
            {{vtx(0, 0, 0x000000, 0xFF0000FFu), vtx(255, 10, 0x3FF000, 0xFF00FF00u), vtx(20, 127, 0x200000, 0xFFFF0000u)}});
        add("alpha test (GEQUAL 0x40, keep)",
            [](GSDrawState &s) { s.context.test = (1ull << 16) | (1ull << 17) | 1u | (5u << 1) | (0x40u << 4); },
            {{vtx(0, 0, 0, 0x00FF00FFu), vtx(255, 64, 0, 0x8000FF00u), vtx(0, 127, 0, 0x30FFFF00u)}});
        add("fog",
            [](GSDrawState &s)
            {
                s.prim.fge = true;
                s.fogR = 0x20;
                s.fogG = 0x80;
                s.fogB = 0xE0;
            },
            {{vtx(5, 5, 0, 0xFFFFFFFFu, 0, 0, 1, 255), vtx(250, 50, 0, 0xFF4080C0u, 0, 0, 1, 0),
              vtx(60, 125, 0, 0xFF808080u, 0, 0, 1, 128)}});
        add("frame mask (green kept)", [](GSDrawState &s) { s.context.frame.fbmsk = 0x0000FF00u; },
            {{vtx(0, 0, 0, 0xFF0000FFu), vtx(255, 0, 0, 0xFFFF00FFu), vtx(128, 127, 0, 0xFF00FFFFu)}});
        add("destination alpha test (DATE)",
            [](GSDrawState &s) { s.context.test = (1ull << 16) | (1ull << 17) | (1ull << 14); },
            {{vtx(0, 0, 0, 0xFFFFFFFFu), vtx(255, 0, 0, 0xFFFFFFFFu), vtx(128, 127, 0, 0xFFFFFFFFu)}});
        add("XY offset",
            [](GSDrawState &s)
            {
                s.context.xyoffset.ofx = 2048u * 16u;
                s.context.xyoffset.ofy = 2048u * 16u;
            },
            {{vtx(2048 + 30, 2048 + 4, 0, 0xFF123456u), vtx(2048 + 220.5f, 2048 + 70, 0, 0xFF654321u),
              vtx(2048 + 10, 2048 + 126, 0, 0xFFABCDEFu)}});
        add("FBA (alpha bit 7 set)", [](GSDrawState &s) { s.context.fba = 1; },
            {{vtx(0, 0, 0, 0x10FF0000u), vtx(255, 0, 0, 0x10FF0000u), vtx(0, 127, 0, 0x10FF0000u)}});

        // The OpenGL renderer, headless, as the reference: Vulkan runs its
        // shaders and should give the same bytes. The CPU renderer is exact
        // GS arithmetic; both GPU renderers differ from it by interpolation.
        const uint32_t savedScale = g_gsGpuScaleRequest.load();
        g_gsGpuScaleRequest.store(1u);
        std::vector<uint8_t> glMemory(vramBytes, 0u);
        GSGpuBackend gl;
        gl.Initialize(glMemory.data(), static_cast<uint32_t>(vramBytes));

        struct Diff
        {
            uint32_t color = 0, depth = 0, other = 0, maxChannel = 0;
            int x = -1, y = -1;
            uint32_t a = 0, b = 0;
            bool same() const { return color == 0 && depth == 0 && other == 0; }
        };
        auto compare = [&](std::vector<uint8_t> &a, std::vector<uint8_t> &b)
        {
            Diff d;
            for (uint32_t y = 0; y < kHeight; ++y)
                for (uint32_t x = 0; x < kWidth; ++x)
                {
                    const uint32_t ga = GSMem::ReadCT32(a.data(), 0, kFbw, x, y);
                    const uint32_t gb = GSMem::ReadCT32(b.data(), 0, kFbw, x, y);
                    if (ga != gb)
                    {
                        if (d.color++ == 0)
                        {
                            d.x = static_cast<int>(x);
                            d.y = static_cast<int>(y);
                            d.a = ga;
                            d.b = gb;
                        }
                        for (int ch = 0; ch < 4; ++ch)
                            d.maxChannel = std::max<uint32_t>(
                                d.maxChannel, static_cast<uint32_t>(std::abs(int((ga >> (ch * 8)) & 0xFF) -
                                                                             int((gb >> (ch * 8)) & 0xFF))));
                    }
                    if (GSMem::ReadZ32(a.data(), kZbp * 32u, kFbw, x, y) != GSMem::ReadZ32(b.data(), kZbp * 32u, kFbw, x, y))
                        ++d.depth;
                }
            // Nothing else in memory may change.
            const size_t frameEnd = kWidth * kHeight * 4u, depthBegin = kZbp * 32u * 256u,
                         depthEnd = depthBegin + kWidth * kHeight * 4u;
            for (size_t i = 0; i < vramBytes; ++i)
                if ((i >= frameEnd && i < depthBegin) || i >= depthEnd)
                    d.other += a[i] != b[i];
            return d;
        };
        auto describe = [](const char *what, const Diff &d)
        {
            char text[200];
            std::snprintf(text, sizeof(text), "%s %u px (max %u/channel, first (%d,%d) %08x vs %08x), %u depth, %u other",
                          what, d.color, d.maxChannel, d.x, d.y, d.a, d.b, d.depth, d.other);
            return std::string(text);
        };

        uint32_t sameAsGl = 0, sameAsCpu = 0;
        for (const Case &c : cases)
        {
            // All three start each case from the same memory: the CPU
            // renderer's (one CT32 1024x1024 upload covers all 4 MB).
            std::vector<uint8_t> linear(vramBytes);
            for (uint32_t y = 0; y < 1024u; ++y)
                for (uint32_t x = 0; x < 1024u; ++x)
                {
                    const uint32_t v = GSMem::ReadCT32(cpuVram.data(), 0, 16, x, y);
                    std::memcpy(&linear[(y * 1024u + x) * 4u], &v, 4);
                }
            GSTransferCommand whole;
            whole.bitbltbuf.dbw = 16;
            whole.trxreg.rrw = 1024;
            whole.trxreg.rrh = 1024;
            whole.direction = 0;
            gl.BeginTransfer(whole);
            gl.UploadImage(linear.data(), static_cast<uint32_t>(linear.size()));
            gl.LoadClut(clutTex0, GSTexClutReg{});
            if (!memory.writeAll(cpuVram.data()) || !gpu.load(*color) || !gpu.load(*depth))
            {
                std::cerr << "[vk] draw: " << c.name << ": load failed (" << gpu.error() << memory.error() << ")"
                          << std::endl;
                g_gsGpuScaleRequest.store(savedScale);
                return false;
            }
            std::vector<Vertex> vertices;
            for (const auto &prim : c.prims)
            {
                GSPrimitiveBatch batch;
                batch.state = c.state;
                batch.vertexCount = static_cast<uint8_t>(prim.size());
                std::copy(prim.begin(), prim.end(), batch.vertices.begin());
                cpu.Submit(batch);
                gl.Submit(batch);
                appendPrimitive(c.state, prim.data(), batch.vertexCount, 1, vertices);
            }
            const DrawSetup setup = describeDraw(c.state, color->width, color->height, 1);
            if (!gpu.draw(*color, setup.useDepth ? depth : nullptr, setup, vertices) || !gpu.resolve(*color) ||
                !gpu.resolve(*depth))
            {
                std::cerr << "[vk] draw: " << c.name << ": failed (" << gpu.error() << ")" << std::endl;
                g_gsGpuScaleRequest.store(savedScale);
                return false;
            }
            std::vector<uint8_t> vkVram, glVram;
            if (!memory.readAll(vkVram))
                return false;
            gl.Flush();
            gl.Sync(GSSyncReason::DebugReadback);
            gl.SnapshotVram(glVram);
            if (glVram.size() != vramBytes)
            {
                std::cerr << "[vk] draw: OpenGL renderer snapshot failed" << std::endl;
                g_gsGpuScaleRequest.store(savedScale);
                return false;
            }

            const Diff vkGl = compare(vkVram, glVram), vkCpu = compare(vkVram, cpuVram),
                       glCpu = compare(glVram, cpuVram);
            sameAsGl += vkGl.same();
            sameAsCpu += vkCpu.same();
            if (!vkGl.same() || std::getenv("PS2X_VK_DRAWTEST_VERBOSE"))
                std::cerr << "[vk] draw: " << c.name << ": " << describe("Vulkan vs GL", vkGl) << "; "
                          << describe("Vulkan vs CPU", vkCpu) << "; " << describe("GL vs CPU", glCpu) << std::endl;
            // The next case starts from the CPU's result.
        }
        g_gsGpuScaleRequest.store(savedScale);
        std::cerr << "[vk] draw: " << cases.size() << " cases: " << sameAsGl << " identical to the OpenGL renderer, "
                  << sameAsCpu << " identical to the CPU renderer" << std::endl;
        return sameAsGl == cases.size();
    }
}

#endif
