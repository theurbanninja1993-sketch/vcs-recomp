#include "runtime/gs/gs_fog.h"
#include "runtime/gs/vk/vk_gs.h"

#if defined(PS2X_HAS_VULKAN)

#include "runtime/gs/gs_swizzle_tables.h"
#include "runtime/gs/ps2_gs_memory.h"

#include <algorithm>
#include <emmintrin.h>
#include "runtime/ps2_host_settings.h" // smoothFiltering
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

    void vramRange(uint32_t block, uint32_t bw, uint32_t height, uint32_t psm, uint32_t &begin, uint32_t &end)
    {
        uint32_t pageW = 64u, pageH = 32u;
        switch (psm)
        {
        case 0x02: case 0x0A: case 0x32: case 0x3A:
            pageW = 64u; pageH = 64u; break;
        case 0x13:
            pageW = 128u; pageH = 64u; break;
        case 0x14:
            pageW = 128u; pageH = 128u; break;
        default:
            break;
        }
        constexpr uint32_t kPage = 8192u;
        const uint32_t strideWidth = std::max<uint32_t>(bw, 1u) * 64u;
        const uint32_t pagesWide = (strideWidth + pageW - 1u) / pageW;
        // One page row of slack: x past the stride runs into the next row.
        const uint32_t pagesHigh = (std::max<uint32_t>(height, 1u) + pageH - 1u) / pageH + 1u;
        const uint32_t baseBytes = (block & 0x3FFFu) * 256u;
        begin = baseBytes & ~(kPage - 1u);
        const uint32_t misalign = (baseBytes & (kPage - 1u)) != 0u ? kPage : 0u;
        const uint64_t bytes = uint64_t(pagesWide) * pagesHigh * kPage + misalign;
        end = static_cast<uint32_t>(std::min<uint64_t>(uint64_t(begin) + bytes, GsGpu::kVramBytes));
        if (uint64_t(begin) + bytes > GsGpu::kVramBytes) // addresses wrap to the start: all of it
        {
            begin = 0u;
            end = GsGpu::kVramBytes;
        }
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
            if (!state.pabe && (dk == 0.0f || c >= 2u))
            {
                setup.blendFactor = std::min(
                    std::abs((c >= 2u ? float((alpha >> 32) & 0xFFu) / 128.0f : 0.0f) * dk + dc), 1.0f);
                key.factor = setup.blendFactor == 0.0f ? 1u : setup.blendFactor == 1.0f ? 2u : 3u;
            }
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
        setup.clutSlot = clutSlot;
        if (state.prim.tme)
        {
            setup.textured = true;
            const uint32_t psm = ctx.tex0.psm;
            setup.indexed = psm == 0x13u || psm == 0x14u || psm == 0x1Bu || psm == 0x24u || psm == 0x2Cu;
            // Region clamp/repeat can reach past the texture's own size.
            const uint64_t clamp = ctx.clamp;
            const uint32_t wms = static_cast<uint32_t>(clamp & 3u);
            const uint32_t wmt = static_cast<uint32_t>((clamp >> 2) & 3u);
            uint32_t cols = std::max<uint32_t>(state.textureWidth, 1u);
            uint32_t rows = std::max<uint32_t>(state.textureHeight, 1u);
            if (wms >= 2u)
                cols = std::max<uint32_t>(cols, static_cast<uint32_t>((clamp >> 24) & 0x3FFu) + 1u);
            if (wmt >= 2u)
                rows = std::max<uint32_t>(rows, static_cast<uint32_t>((clamp >> 34) & 0x3FFu) + 1u);
            setup.texBp = ctx.tex0.tbp0;
            setup.texBw = std::max<uint32_t>(ctx.tex0.tbw, 1u);
            setup.texPsm = psm;
            setup.texW = cols;
            setup.texH = rows;
        }

        setup.scissor[0] = std::max<int32_t>(0, ctx.scissor.x0);
        setup.scissor[1] = std::max<int32_t>(0, ctx.scissor.y0);
        setup.scissor[2] = std::min<int32_t>(ctx.scissor.x1, static_cast<int32_t>(targetWidth) - 1);
        setup.scissor[3] = std::min<int32_t>(ctx.scissor.y1, static_cast<int32_t>(targetHeight) - 1);
        return setup;
    }

    void appendPrimitive(const GSDrawState &state, const GSVertex *vertices, uint8_t vertexCount, uint32_t scale,
                         VertexList &out)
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
            o.z = static_cast<float>(std::clamp(v.z, 0.0, 4294967295.0));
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
            o.fog = gsVertexFog(v.fog);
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

    void appendCorners(const GSDrawState &state, const GSVertex *vertices, size_t count, uint32_t scale,
                       VertexList &out)
    {
        // The GL renderer's CornerWriter (gs_gpu_renderer.cpp); keep in step.
        static_assert(offsetof(Vertex, z) == 8 && offsetof(Vertex, rgba) == 12 && offsetof(Vertex, s) == 16 &&
                      offsetof(Vertex, fog) == 28);
        static_assert(offsetof(GSVertex, z) == 8 && offsetof(GSVertex, r) == 16 && offsetof(GSVertex, q) == 20 &&
                      offsetof(GSVertex, s) == 24 && offsetof(GSVertex, t) == 28);
        thread_local float t_fogs[256], t_scale = -1.0f, t_bias = 0.0f;
        const float fogScale = g_gsFogScale.load(std::memory_order_relaxed), fogBias = g_gsFogBias.load(std::memory_order_relaxed);
        if (fogScale != t_scale || fogBias != t_bias)
        {
            for (uint32_t i = 0; i < 256u; ++i)
                t_fogs[i] = gsVertexFog(i);
            t_scale = fogScale;
            t_bias = fogBias;
        }
        const float halfPixel = 0.5f / static_cast<float>(scale);
        const __m128 offset = _mm_setr_ps(static_cast<float>(state.context.xyoffset.ofx) / 16.0f - halfPixel,
                                          static_cast<float>(state.context.xyoffset.ofy) / 16.0f - halfPixel, 0.0f, 0.0f);
        const float texW = static_cast<float>(state.textureWidth), texH = static_cast<float>(state.textureHeight);
        const bool fst = state.prim.fst;
        const size_t first = out.size();
        out.resize(first + count);
        Vertex *to = out.data() + first;
        const float *const fogs = t_fogs;
        for (const GSVertex *v = vertices, *end = vertices + count; v != end; ++v, ++to)
        {
            uint32_t rgba;
            std::memcpy(&rgba, &v->r, 4);
            const __m128d z = _mm_min_sd(_mm_max_sd(_mm_load_sd(&v->z), _mm_setzero_pd()), _mm_set_sd(4294967295.0));
            const uint64_t zColor = static_cast<uint32_t>(_mm_cvtsi128_si32(_mm_castps_si128(_mm_cvtsd_ss(_mm_setzero_ps(), z)))) |
                                    (static_cast<uint64_t>(rgba) << 32);
            const __m128 xy = _mm_sub_ps(_mm_castsi128_ps(_mm_loadl_epi64(reinterpret_cast<const __m128i *>(&v->x))), offset);
            _mm_storeu_si128(reinterpret_cast<__m128i *>(&to->x),
                             _mm_unpacklo_epi64(_mm_castps_si128(xy), _mm_cvtsi64_si128(static_cast<long long>(zColor))));
            const float fog = fogs[v->fog];
            if (fst)
                _mm_storeu_ps(&to->s, _mm_setr_ps((static_cast<float>(v->u) / 16.0f) / texW,
                                                  (static_cast<float>(v->v) / 16.0f) / texH, 1.0f, fog));
            else
            {
                const __m128 colorQst = _mm_loadu_ps(reinterpret_cast<const float *>(&v->r));
                const __m128 qFog = _mm_shuffle_ps(colorQst, _mm_set_ss(fog), _MM_SHUFFLE(0, 0, 1, 1));
                _mm_storeu_ps(&to->s, _mm_shuffle_ps(colorQst, qFog, _MM_SHUFFLE(2, 0, 3, 2)));
            }
        }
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
                           kBindStaging = 11, kBindOverlayBuffer = 12, kBindTexels = 13;
        constexpr uint32_t kBindSource = 16, kBindTarget = 17, kBindOverlay = 18, kBindRtTex = 19, kBindReplTex = 20;
        // Decoded textures, as the GL renderer's pool; the size every device's
        // storage buffer range covers (maxStorageBufferRange).
        constexpr VkDeviceSize kTexelBytes = 128u << 20;
        // For each frame in flight.
        constexpr uint32_t kShareProof = 3; // pictures compared before sharing is trusted
        constexpr VkDeviceSize kUniformRingBytes = 8u << 20, kVertexRingBytes = 16u << 20,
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
            !makeBuffer(m_texels, kTexelBytes, storage, device) ||
            // Read back by the CPU: cached memory where there is some.
            !makeBuffer(m_readback, kVramBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                        host | VK_MEMORY_PROPERTY_HOST_CACHED_BIT) ||
            !makeBuffer(m_uniforms.buffer, kFrames * kUniformRingBytes, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, host) ||
            !makeBuffer(m_vertices.buffer, kFrames * kVertexRingBytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT, host) ||
            !makeBuffer(m_staging.buffer, kFrames * kStagingRingBytes,
                        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, host))
            return;
        if (std::getenv("PS2X_VK_TIMERS") != nullptr)
        {
            VkPhysicalDeviceProperties properties{};
            vkGetPhysicalDeviceProperties(m_vk.physicalDevice(), &properties);
            if (properties.limits.timestampComputeAndGraphics)
                m_timestampPeriod = properties.limits.timestampPeriod;
        }
        m_uniforms.part = kUniformRingBytes;
        m_vertices.part = kVertexRingBytes;
        m_staging.part = kStagingRingBytes;
        if (!makeImage(kColorFormat, VK_IMAGE_USAGE_SAMPLED_BIT, 1, 1, false, m_dummy, m_dummyMemory, m_dummyView))
            return;

        {
            // The draw program samples replacements as arrays.
            VkImageViewCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            info.image = m_dummy;
            info.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
            info.format = kColorFormat;
            info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            if (vkCreateImageView(m_vk.device(), &info, nullptr, &m_dummyArrayView) != VK_SUCCESS)
            {
                fail("image view");
                return;
            }
        }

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
            {kBindOverlayBuffer, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, all, nullptr},
            {kBindTexels, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, all, nullptr},
            {kBindSource, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, all, nullptr},
            {kBindTarget, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, all, nullptr},
            {kBindOverlay, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, all, nullptr},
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
                                              {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 5 * kSets},
                                              {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, kSets},
                                              {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 5 * kSets}};
        VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        poolInfo.maxSets = kSets;
        poolInfo.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
        poolInfo.poolSizeCount = static_cast<uint32_t>(std::size(sizes));
        poolInfo.pPoolSizes = sizes;
        if (vkCreateDescriptorPool(m_vk.device(), &poolInfo, nullptr, &m_pool) != VK_SUCCESS ||
            vkCreateDescriptorPool(m_vk.device(), &poolInfo, nullptr, &m_replPool) != VK_SUCCESS)
        {
            fail("descriptor pool");
            return;
        }
        // Texture-pack samplers, as the GL renderer's m_replSamplers: the
        // game's filter and wrap modes, mipmapped; anisotropic when linear
        // (PS2X_TEXREPL_ANISO, default 4: 16 halved the frame rate at the
        // airport with the HD pack, 4 costs nothing visible).
        for (uint32_t i = 0; i < 8u; ++i)
        {
            const bool linear = (i & 4u) != 0u, clampS = (i & 2u) != 0u, clampT = (i & 1u) != 0u;
            VkSamplerCreateInfo info{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
            info.magFilter = info.minFilter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
            info.mipmapMode = linear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
            info.addressModeU = clampS ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_REPEAT;
            info.addressModeV = clampT ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_REPEAT;
            info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            info.maxLod = VK_LOD_CLAMP_NONE;
            static const float s_aniso = []()
            {
                const char *env = std::getenv("PS2X_TEXREPL_ANISO");
                return env ? static_cast<float>(std::atof(env)) : 4.0f;
            }();
            if (linear && m_vk.maxAnisotropy() > 1.0f && s_aniso > 1.0f)
            {
                info.anisotropyEnable = VK_TRUE;
                info.maxAnisotropy = std::min(s_aniso, m_vk.maxAnisotropy());
            }
            if (vkCreateSampler(m_vk.device(), &info, nullptr, &m_replSamplers[i]) != VK_SUCCESS)
            {
                fail("sampler");
                return;
            }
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
        m_compose = graphicsPipeline("compose", loadColorKey, true, false, false);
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
        flush();
        vkDeviceWaitIdle(device);
        for (auto &entry : m_drawPipelines)
            vkDestroyPipeline(device, entry.second, nullptr);
        for (VkPipeline p : {m_hostToLocal, m_localToLocal, m_clutLoad, m_loadColor, m_loadDepth, m_resolve, m_compose})
            if (p != VK_NULL_HANDLE)
                vkDestroyPipeline(device, p, nullptr);
        for (auto &t : m_targets)
            destroyTarget(*t);
        destroyImage(m_present);
        destroyImage(m_presentSmall);
        m_share.reset();
        for (Frame &frame : m_frames)
        {
            recycle(frame);
            if (frame.times != VK_NULL_HANDLE)
                vkDestroyQueryPool(device, frame.times, nullptr);
            freeBuffer(frame.readback);
        }
        vkDestroyImageView(device, m_dummyArrayView, nullptr);
        vkDestroyImageView(device, m_dummyView, nullptr);
        vkDestroyImage(device, m_dummy, nullptr);
        vkFreeMemory(device, m_dummyMemory, nullptr);
        vkDestroySampler(device, m_sampler, nullptr);
        for (VkSampler sampler : m_replSamplers)
            vkDestroySampler(device, sampler, nullptr);
        for (auto &entry : m_replImages)
        {
            vkDestroyImageView(device, entry.second.view, nullptr);
            vkDestroyImage(device, entry.second.image, nullptr);
            vkFreeMemory(device, entry.second.memory, nullptr);
        }
        vkDestroyDescriptorPool(device, m_replPool, nullptr);
        vkDestroyDescriptorPool(device, m_pool, nullptr);
        vkDestroyPipelineLayout(device, m_layout, nullptr);
        vkDestroyDescriptorSetLayout(device, m_setLayout, nullptr);
        for (Buffer *b : {&m_vram, &m_swizzle, &m_clut, &m_readback, &m_texels, &m_uniforms.buffer, &m_vertices.buffer,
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
            const VkBool32 tests = key.tests ? VK_TRUE : VK_FALSE;
            const VkSpecializationMapEntry entry{0, 0, sizeof(tests)};
            const VkSpecializationInfo constants{1, &entry, sizeof(tests), &tests};
            if (vertexInput) // the draw programs
                stages[1].pSpecializationInfo = &constants;

            // The GL renderer's vertex array (Renderer::initGpuObjects).
            const VkVertexInputBindingDescription binding{0, sizeof(Vertex), VK_VERTEX_INPUT_RATE_VERTEX};
            const VkVertexInputAttributeDescription attributes[] = {
                {0, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(Vertex, x)},
                {1, 0, VK_FORMAT_R32_SFLOAT, offsetof(Vertex, z)},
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
            static const VkBlendFactor kFactors[4] = {VK_BLEND_FACTOR_SRC1_COLOR, VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE,
                                                      VK_BLEND_FACTOR_CONSTANT_COLOR};
            attachment.dstColorBlendFactor = kFactors[key.factor & 3u];
            attachment.colorBlendOp = kOps[std::min<uint32_t>(key.equation, 2u)];
            attachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
            attachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
            attachment.alphaBlendOp = VK_BLEND_OP_ADD;
            attachment.colorWriteMask = key.colorMask & 0xFu;
            VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
            blend.attachmentCount = colorAttachment ? 1u : 0u;
            blend.pAttachments = &attachment;
            const VkDynamicState dynamics[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
                                               VK_DYNAMIC_STATE_BLEND_CONSTANTS};
            VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
            dynamic.dynamicStateCount = 3;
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
        static const char *const kPrograms[8] = {"draw", "drawPlain", "drawTarget", "drawPool",
                                                 "drawFixed", "drawPlainFixed", "drawTargetFixed", "drawPoolFixed"};
        VkPipeline pipeline = graphicsPipeline(kPrograms[(key.kind & 3u) + (key.blend && key.factor == 0u ? 0u : 4u)], key, true, key.depth, true);
        if (pipeline != VK_NULL_HANDLE)
            m_drawPipelines.emplace(key.packed(), pipeline);
        return pipeline;
    }

    VkDescriptorSet GsGpu::makeSet(VkImageView source, VkImageView target, VkImageView overlay, VkImageView rtTex,
                                   VkImageView repl, VkSampler replSampler, VkDescriptorPool pool)
    {
        VkDescriptorSetAllocateInfo allocInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        allocInfo.descriptorPool = pool != VK_NULL_HANDLE ? pool : m_pool;
        allocInfo.descriptorSetCount = 1;
        allocInfo.pSetLayouts = &m_setLayout;
        VkDescriptorSet set = VK_NULL_HANDLE;
        if (vkAllocateDescriptorSets(m_vk.device(), &allocInfo, &set) != VK_SUCCESS)
        {
            if (pool == VK_NULL_HANDLE) // the replacement pool's caller empties it and retries
                fail("descriptor set (too many render targets?)");
            return VK_NULL_HANDLE;
        }
        const VkDescriptorBufferInfo buffers[] = {{m_uniforms.buffer.buffer, 0, sizeof(DrawParams)},
                                                  {m_uniforms.buffer.buffer, 0, kLooseRange},
                                                  {m_vram.buffer, 0, VK_WHOLE_SIZE},
                                                  {m_swizzle.buffer, 0, VK_WHOLE_SIZE},
                                                  {m_clut.buffer, 0, VK_WHOLE_SIZE},
                                                  {m_staging.buffer.buffer, 0, kStagingRange},
                                                  {m_vram.buffer, 0, VK_WHOLE_SIZE}, // no block overlay (p_ovl is 0)
                                                  {m_texels.buffer, 0, VK_WHOLE_SIZE}};
        const uint32_t bufferBindings[] = {kBindDrawParams, kBindLoose, kBindVram, kBindSwizzle, kBindClut, kBindStaging,
                                           kBindOverlayBuffer, kBindTexels};
        const VkDescriptorType bufferTypes[] = {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC,
                                                VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC,
                                                VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                                VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                                VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                                VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC,
                                                VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                                VK_DESCRIPTOR_TYPE_STORAGE_BUFFER};
        const VkDescriptorImageInfo images[] = {{m_sampler, source, VK_IMAGE_LAYOUT_GENERAL},
                                                {m_sampler, target, VK_IMAGE_LAYOUT_GENERAL},
                                                {m_sampler, rtTex != VK_NULL_HANDLE ? rtTex : m_dummyView,
                                                 VK_IMAGE_LAYOUT_GENERAL},
                                                {repl != VK_NULL_HANDLE ? replSampler : m_sampler,
                                                 repl != VK_NULL_HANDLE ? repl : m_dummyArrayView,
                                                 repl != VK_NULL_HANDLE ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                                                                        : VK_IMAGE_LAYOUT_GENERAL},
                                                {m_sampler, overlay != VK_NULL_HANDLE ? overlay : m_dummyView,
                                                 VK_IMAGE_LAYOUT_GENERAL}};
        const uint32_t imageBindings[] = {kBindSource, kBindTarget, kBindRtTex, kBindReplTex, kBindOverlay};
        constexpr uint32_t kBuffers = static_cast<uint32_t>(std::size(bufferBindings)),
                           kWrites = kBuffers + static_cast<uint32_t>(std::size(imageBindings));
        VkWriteDescriptorSet writes[kWrites]{};
        for (uint32_t i = 0; i < kWrites; ++i)
        {
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet = set;
            writes[i].descriptorCount = 1;
            if (i < kBuffers)
            {
                writes[i].dstBinding = bufferBindings[i];
                writes[i].descriptorType = bufferTypes[i];
                writes[i].pBufferInfo = &buffers[i];
            }
            else
            {
                writes[i].dstBinding = imageBindings[i - kBuffers];
                writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                writes[i].pImageInfo = &images[i - kBuffers];
            }
        }
        vkUpdateDescriptorSets(m_vk.device(), kWrites, writes, 0, nullptr);
        return set;
    }

    VkCommandBuffer GsGpu::commands()
    {
        if (m_commands != VK_NULL_HANDLE)
            return m_commands;
        m_commands = m_vk.beginOneShot();
        m_bound = Bound{};
        if (m_commands == VK_NULL_HANDLE)
        {
            fail("command buffer");
            return VK_NULL_HANDLE;
        }
        const float constants[4] = {};
        vkCmdSetBlendConstants(m_commands, constants);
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
        for (VkImage image : m_newImages)
            toGeneral(image, false);
        m_newImages.clear();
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
        endRendering();
        // Every pass reads what the one before wrote (local memory, targets,
        // the CLUT pool), and may overwrite what it read: in order like the GL
        // renderer's glMemoryBarrier calls. Only the stages and accesses the
        // passes use (no host, no ALL_COMMANDS), which lets the driver skip
        // cache flushes it would do for MEMORY_WRITE -> MEMORY_READ.
        constexpr VkPipelineStageFlags2 kStages =
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
            VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
            VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
            VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT; // copies, and the display's scaling blit
        VkMemoryBarrier2 memory{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        memory.srcStageMask = kStages;
        memory.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                               VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT;
        memory.dstStageMask = kStages;
        memory.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
                               VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
                               VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                               VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                               VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_TRANSFER_READ_BIT |
                               VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_UNIFORM_READ_BIT;
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.memoryBarrierCount = 1;
        dep.pMemoryBarriers = &memory;
        vkCmdPipelineBarrier2(commands(), &dep);
        ++m_stats.barriers;
        m_pendingReads.clear();
        m_pendingWrites.clear();
    }

    void GsGpu::endRendering()
    {
        if (!m_rendering)
            return;
        vkCmdEndRendering(m_commands);
        m_rendering = false;
        m_openColor = m_openDepth = nullptr;
    }

    bool GsGpu::conflicts(const Span *reads, size_t readCount, const Span *writes, size_t writeCount,
                          const Span *ignore, size_t ignoreCount) const
    {
        auto overlaps = [](const Span &a, const Span &b) { return a.begin < b.end && b.begin < a.end; };
        auto ignored = [&](const Span &a)
        {
            for (size_t i = 0; i < ignoreCount; ++i)
                if (a.begin == ignore[i].begin && a.end == ignore[i].end)
                    return true;
            return false;
        };
        for (size_t i = 0; i < readCount; ++i)
            if (!ignored(reads[i]))
                for (const Span &w : m_pendingWrites)
                    if (overlaps(reads[i], w))
                        return true;
        for (size_t i = 0; i < writeCount; ++i)
        {
            if (ignored(writes[i]))
                continue;
            for (const Span &w : m_pendingWrites)
                if (overlaps(writes[i], w))
                    return true;
            for (const Span &r : m_pendingReads)
                if (overlaps(writes[i], r))
                    return true;
        }
        return false;
    }

    void GsGpu::record(const Span *reads, size_t readCount, const Span *writes, size_t writeCount)
    {
        m_pendingReads.insert(m_pendingReads.end(), reads, reads + readCount);
        m_pendingWrites.insert(m_pendingWrites.end(), writes, writes + writeCount);
        ++m_stats.passes;
    }

    void GsGpu::rectSpans(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                          std::vector<Span> &out)
    {
        // The 256-byte blocks a rectangle covers, merged; a big rectangle is
        // taken by whole page rows instead (exact enough, and cheap).
        uint32_t bw_ = 8u, bh = 8u;
        switch (psm)
        {
        case 0x02: case 0x0A: case 0x32: case 0x3A:
            bw_ = 16u; bh = 8u; break;
        case 0x13:
            bw_ = 16u; bh = 16u; break;
        case 0x14:
            bw_ = 32u; bh = 16u; break;
        default:
            break;
        }
        if (w == 0u || h == 0u)
            return;
        const uint32_t cx0 = x / bw_, cx1 = (x + w - 1u) / bw_, cy0 = y / bh, cy1 = (y + h - 1u) / bh;
        const uint64_t cells = uint64_t(cx1 - cx0 + 1u) * (cy1 - cy0 + 1u);
        if (cells > 128u)
        {
            uint32_t begin = 0, end = 0;
            vramRange(bp, bw, y + h, psm, begin, end);
            // From the page row of y, not the buffer's first row.
            uint32_t pageH = 32u, pageW = 64u;
            switch (psm)
            {
            case 0x02: case 0x0A: case 0x32: case 0x3A: pageH = 64u; break;
            case 0x13: pageW = 128u; pageH = 64u; break;
            case 0x14: pageW = 128u; pageH = 128u; break;
            default: break;
            }
            const uint32_t pagesWide = (std::max<uint32_t>(bw, 1u) * 64u + pageW - 1u) / pageW;
            const uint64_t skip = uint64_t(y / pageH) * pagesWide * 8192u;
            if (end == kVramBytes && begin == 0u)
                out.push_back(vramSpan(0, kVramBytes));
            else
                out.push_back(vramSpan(static_cast<uint32_t>(std::min<uint64_t>(begin + skip, end)), end));
            return;
        }
        const size_t first = out.size();
        for (uint32_t cy = cy0; cy <= cy1; ++cy)
            for (uint32_t cx = cx0; cx <= cx1; ++cx)
            {
                const uint32_t a = GSMem::PixelByteAddress(psm, bp, std::max<uint32_t>(bw, 1u), cx * bw_, cy * bh) &
                                   (kVramBytes - 1u) & ~255u;
                out.push_back(vramSpan(a, a + 256u));
            }
        std::sort(out.begin() + first, out.end(), [](const Span &a, const Span &b) { return a.begin < b.begin; });
        size_t k = first;
        for (size_t i = first + 1; i < out.size(); ++i)
        {
            if (out[i].begin <= out[k].end)
                out[k].end = std::max(out[k].end, out[i].end);
            else
                out[++k] = out[i];
        }
        out.resize(k + 1);
    }

    void GsGpu::beginPass(const std::vector<Span> &reads, const std::vector<Span> &writes)
    {
        maybeSubmit();
        commands();
        endRendering();
        if (m_pendingReads.size() + m_pendingWrites.size() > 512u ||
            conflicts(reads.data(), reads.size(), writes.data(), writes.size(), nullptr, 0))
            barrier();
        record(reads.data(), reads.size(), writes.data(), writes.size());
    }

    void GsGpu::beginPass(std::initializer_list<Span> reads, std::initializer_list<Span> writes)
    {
        maybeSubmit();
        commands();
        endRendering();
        // A long run of independent passes: the lists stay short.
        if (m_pendingReads.size() + m_pendingWrites.size() > 512u ||
            conflicts(reads.begin(), reads.size(), writes.begin(), writes.size(), nullptr, 0))
            barrier();
        record(reads.begin(), reads.size(), writes.begin(), writes.size());
    }

    void GsGpu::hostBarrier()
    {
        // A copy into the readback buffer, visible to the host after the wait.
        VkMemoryBarrier2 memory{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        memory.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        memory.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        memory.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
        memory.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.memoryBarrierCount = 1;
        dep.pMemoryBarriers = &memory;
        vkCmdPipelineBarrier2(commands(), &dep);
    }

    void GsGpu::makeRoom(VkDeviceSize vertices, VkDeviceSize uniforms, VkDeviceSize staging)
    {
        // Everything one pass needs must come from the same submission: if
        // any ring is short, flush first, so no allocation flushes midway
        // (which would let the next pass reuse this pass's data).
        auto fits = [](const Ring &ring, VkDeviceSize bytes, VkDeviceSize align)
        { return bytes == 0u || (ring.used + align - 1u) / align * align + bytes <= ring.part; };
        if (!fits(m_vertices, vertices, sizeof(Vertex)) || !fits(m_uniforms, uniforms, m_uboAlign) ||
            !fits(m_staging, staging, m_ssboAlign))
            flush();
    }

    VkDeviceSize GsGpu::alloc(Ring &ring, VkDeviceSize bytes, VkDeviceSize align, VkDeviceSize reserve)
    {
        const VkDeviceSize need = std::max(bytes, reserve);
        VkDeviceSize offset = (ring.used + align - 1u) / align * align;
        if (offset + need > ring.part)
        {
            // Full: run what uses it, then start over.
            flush();
            offset = 0;
        }
        ring.used = offset + bytes;
        return m_frame * ring.part + offset;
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
        if (point != VK_PIPELINE_BIND_POINT_GRAPHICS || m_bound.pipeline != pipeline)
            vkCmdBindPipeline(cmd, point, pipeline);
        if (point == VK_PIPELINE_BIND_POINT_GRAPHICS)
            m_bound.pipeline = pipeline;
        // Dynamic offsets in binding order: DrawParams (0), loose (7), staging (11).
        const uint32_t offsets[3] = {static_cast<uint32_t>(drawParams), static_cast<uint32_t>(loose),
                                     static_cast<uint32_t>(staging)};
        vkCmdBindDescriptorSets(cmd, point, m_layout, 0, 1, &set, 3, offsets);
    }

    VkCommandBuffer GsGpu::prologue()
    {
        if (m_prologue != VK_NULL_HANDLE)
            return m_prologue;
        m_prologue = m_vk.beginOneShot();
        if (m_prologue == VK_NULL_HANDLE)
        {
            fail("command buffer");
            return VK_NULL_HANDLE;
        }
        // Earlier submissions may still read the places written here.
        VkMemoryBarrier2 memory{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        memory.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        memory.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
        memory.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        memory.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.memoryBarrierCount = 1;
        dep.pMemoryBarriers = &memory;
        vkCmdPipelineBarrier2(m_prologue, &dep);
        return m_prologue;
    }

    void GsGpu::submit()
    {
        if (m_prologue != VK_NULL_HANDLE)
        {
            // Its writes, visible to what follows (whose command buffers begin
            // with a barrier for all earlier writes).
            VkCommandBuffer first = m_prologue;
            m_prologue = VK_NULL_HANDLE;
            VkMemoryBarrier2 memory{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
            memory.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
            memory.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            memory.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            memory.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            dep.memoryBarrierCount = 1;
            dep.pMemoryBarriers = &memory;
            vkCmdPipelineBarrier2(first, &dep);
            const uint64_t value = m_vk.submit(first);
            m_frames[m_frame].commands.push_back(first);
            if (value == 0u)
                fail("submit");
            else
                m_lastSubmit = value;
        }
        if (m_commands == VK_NULL_HANDLE)
            return;
        ++m_submissionId;
        ++m_stats.submits;
        endRendering();
        work(kWorkNone); // the wait for the next submission is no work
        m_pendingReads.clear();
        m_pendingWrites.clear();
        VkCommandBuffer cmd = m_commands;
        m_commands = VK_NULL_HANDLE;
        m_passesInBuffer = 0;
        const uint64_t value = m_vk.submit(cmd);
        m_frames[m_frame].commands.push_back(cmd);
        if (value == 0u)
            fail("submit");
        else
            m_lastSubmit = value;
    }

    void GsGpu::maybeSubmit()
    {
        // A few hundred passes per submission: the GPU starts on them while
        // the game is still drawing the frame.
        if (m_commands != VK_NULL_HANDLE && ++m_passesInBuffer >= 256u)
            submit();
    }

    void GsGpu::work(Work kind)
    {
        if (m_timestampPeriod == 0.0f)
            return;
        Frame &frame = m_frames[m_frame];
        if ((!frame.spans.empty() && frame.spans.back() == kind) || frame.spans.size() >= kTimestamps)
            return;
        VkCommandBuffer cmd = commands();
        if (frame.times == VK_NULL_HANDLE)
        {
            VkQueryPoolCreateInfo info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
            info.queryType = VK_QUERY_TYPE_TIMESTAMP;
            info.queryCount = kTimestamps;
            if (vkCreateQueryPool(m_vk.device(), &info, nullptr, &frame.times) != VK_SUCCESS)
            {
                m_timestampPeriod = 0.0f;
                return;
            }
        }
        if (frame.spans.empty())
            vkCmdResetQueryPool(cmd, frame.times, 0, kTimestamps); // (a frame starts outside of render passes)
        vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, frame.times, static_cast<uint32_t>(frame.spans.size()));
        frame.spans.push_back(kind);
    }

    // The GPU is done with it.
    void GsGpu::recycle(Frame &frame)
    {
        if (frame.spans.size() > 1u)
        {
            std::vector<uint64_t> at(frame.spans.size());
            if (vkGetQueryPoolResults(m_vk.device(), frame.times, 0, static_cast<uint32_t>(at.size()), at.size() * 8u, at.data(),
                                      8u, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
                for (size_t i = 0; i + 1u < at.size(); ++i)
                    m_workMs[frame.spans[i]] += double(at[i + 1u] - at[i]) * m_timestampPeriod / 1e6;
            if (++m_workFrames == 300u)
            {
                double busy = 0.0;
                for (uint32_t k = 0; k < kWorkNone; ++k)
                    busy += m_workMs[k] /= m_workFrames;
                std::fprintf(stderr,
                             "[gs:vk:gputime] scale=%u ms/frame: draw=%.2f load=%.2f resolve=%.2f feedback=%.2f transfer=%.2f "
                             "present=%.2f busy=%.2f\n",
                             m_scale, m_workMs[0], m_workMs[1], m_workMs[2], m_workMs[3], m_workMs[4], m_workMs[5], busy);
                std::fill(std::begin(m_workMs), std::end(m_workMs), 0.0);
                m_workFrames = 0;
            }
        }
        frame.spans.clear();
        for (VkCommandBuffer cmd : frame.commands)
            m_vk.freeCommands(cmd);
        frame.commands.clear();
        for (Buffer &b : frame.uploads)
            freeBuffer(b);
        frame.uploads.clear();
    }

    void GsGpu::endFrame()
    {
        submit();
        ++m_frameNumber;
        m_frames[m_frame].value = m_lastSubmit;
        m_frame = (m_frame + 1u) % kFrames;
        // The oldest: the GPU is that far behind at most.
        Frame &next = m_frames[m_frame];
        if (next.value != 0u && !m_vk.finished(next.value))
        {
            ++m_stats.flushes;
            if (!m_vk.waitFor(next.value))
            {
                fail("submit (device lost or timed out)");
                return;
            }
        }
        recycle(next);
        m_uniforms.used = m_vertices.used = m_staging.used = 0;
    }

    bool GsGpu::takeFrame(Display &display, bool wait)
    {
        Frame *newest = nullptr;
        for (Frame &frame : m_frames)
            if (frame.composed != 0u && (wait || m_vk.finished(frame.value)) &&
                (newest == nullptr || frame.composed > newest->composed))
                newest = &frame;
        if (newest == nullptr)
            return false;
        if (wait && !m_vk.waitFor(newest->value))
            return fail("submit (device lost or timed out)");
        const uint64_t taken = newest->composed;
        for (Frame &frame : m_frames)
            if (frame.composed <= taken)
                frame.composed = 0u;
        const size_t bytes = static_cast<size_t>(newest->width) * newest->height * 4u;
        display.width = newest->width;
        display.height = newest->height;
        display.tick = newest->tick;
        const GlShare::Picture shared = newest->shared;
        if (newest->rows)
        {
            const uint8_t *rows = static_cast<const uint8_t *>(newest->readback.mapped);
            display.pixels.assign(rows, rows + bytes);
            // The first pictures go both ways. A driver that says it can and
            // hands over something else is found out here, not on the screen.
            // (One colour all over proves nothing.)
            if (m_share && shared.image != VK_NULL_HANDLE &&
                std::memcmp(rows, rows + 4, bytes - 4u) != 0)
            {
                const bool same = m_share->read(shared, newest->width, newest->height, m_shareRows) &&
                                  std::memcmp(m_shareRows.data(), rows, bytes) == 0;
                if (!same)
                {
                    std::cerr << "[gs:vk] a picture shared with OpenGL differs: reading back instead" << std::endl;
                    m_vk.waitFor(m_lastSubmit);
                    m_share.reset();
                    for (Frame &frame : m_frames)
                        frame.shared = {};
                }
                else if (++m_shareProven == kShareProof)
                    std::cerr << "[gs:vk] pictures are shared with OpenGL, no readback" << std::endl;
            }
            return true;
        }
        display.pixels.clear();
        display.glTexture = shared.glTexture;
        display.glWidth = shared.width;
        display.glHeight = shared.height;
        m_share->setFilter(shared, ps2HostSettings().smoothFiltering);
        return true;
    }

    void GsGpu::dropFrames()
    {
        for (Frame &frame : m_frames)
            frame.composed = 0u;
    }

    bool GsGpu::flush()
    {
        if (m_commands == VK_NULL_HANDLE && m_prologue == VK_NULL_HANDLE && m_frames[m_frame].commands.empty() &&
            m_vk.finished(m_lastSubmit))
            return m_error.empty();
        submit();
        const bool submitted = m_lastSubmit == 0u || m_vk.waitFor(m_lastSubmit);
        ++m_stats.flushes;
        if (submitted)
        {
            for (Frame &frame : m_frames)
                recycle(frame);
            m_uniforms.used = m_vertices.used = m_staging.used = 0;
        }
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
        beginPass({}, {vramSpan(offset, offset + bytes)});
        work(kWorkTransfer);
        vkCmdCopyBuffer(commands(), m_staging.buffer.buffer, m_vram.buffer, 1, &region);
    }

    void GsGpu::uploadBlocks(const std::vector<std::pair<uint32_t, uint32_t>> &runs, const uint8_t *vram)
    {
        VkDeviceSize bytes = 0;
        for (const auto &run : runs)
            bytes += VkDeviceSize(run.second) * 256u;
        if (bytes == 0u)
            return;
        makeRoom(0, 0, bytes + 16u);
        VkDeviceSize staged = alloc(m_staging, bytes, 16, bytes);
        std::vector<VkBufferCopy> regions;
        regions.reserve(runs.size());
        m_spans.clear();
        for (const auto &run : runs)
        {
            const uint32_t offset = run.first * 256u, size = run.second * 256u;
            std::memcpy(static_cast<uint8_t *>(m_staging.buffer.mapped) + staged, vram + offset, size);
            regions.push_back({staged, offset, size});
            m_spans.push_back(vramSpan(offset, offset + size));
            staged += size;
        }
        ++m_stats.uploads;
        m_stats.uploadBytes += bytes;
        beginPass(std::vector<Span>{}, m_spans);
        work(kWorkTransfer);
        vkCmdCopyBuffer(commands(), m_staging.buffer.buffer, m_vram.buffer, static_cast<uint32_t>(regions.size()),
                        regions.data());
    }

    void GsGpu::uploadTexels(uint32_t firstTexel, const uint32_t *texels, uint32_t count)
    {
        const VkDeviceSize bytes = VkDeviceSize(count) * 4u;
        makeRoom(0, 0, bytes + 16u);
        const VkDeviceSize staged = alloc(m_staging, bytes, 16, bytes);
        std::memcpy(static_cast<uint8_t *>(m_staging.buffer.mapped) + staged, texels, bytes);
        const VkBufferCopy region{staged, VkDeviceSize(firstTexel) * 4u, bytes};
        if (VkCommandBuffer cmd = prologue(); cmd != VK_NULL_HANDLE)
            vkCmdCopyBuffer(cmd, m_staging.buffer.buffer, m_texels.buffer, 1, &region);
        ++m_stats.uploads;
        m_stats.uploadBytes += bytes;
    }

    void GsGpu::uploadClut(uint32_t slot, const uint16_t *entries)
    {
        constexpr VkDeviceSize bytes = 512u * sizeof(uint32_t);
        makeRoom(0, 0, bytes + 16u);
        const VkDeviceSize staged = alloc(m_staging, bytes, 16, bytes);
        uint32_t *out = reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(m_staging.buffer.mapped) + staged);
        for (uint32_t i = 0; i < 512u; ++i)
            out[i] = entries[i];
        const VkBufferCopy region{staged, VkDeviceSize(slot) * bytes, bytes};
        if (VkCommandBuffer cmd = prologue(); cmd != VK_NULL_HANDLE)
            vkCmdCopyBuffer(cmd, m_staging.buffer.buffer, m_clut.buffer, 1, &region);
        ++m_stats.uploads;
        m_stats.uploadBytes += bytes;
    }

    bool GsGpu::downloadVram(uint8_t *out)
    {
        const VkBufferCopy region{0, 0, kVramBytes};
        beginPass({vramSpan(0, kVramBytes)}, {});
        vkCmdCopyBuffer(commands(), m_vram.buffer, m_readback.buffer, 1, &region);
        hostBarrier();
        if (!flush())
            return false;
        std::memcpy(out, m_readback.mapped, kVramBytes);
        return true;
    }

    bool GsGpu::downloadClut(uint32_t slot, std::vector<uint32_t> &out)
    {
        const VkDeviceSize bytes = 512u * sizeof(uint32_t);
        const VkBufferCopy region{VkDeviceSize(slot) * bytes, 0, bytes};
        beginPass({clutSpan(slot)}, {});
        vkCmdCopyBuffer(commands(), m_clut.buffer, m_readback.buffer, 1, &region);
        hostBarrier();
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
        const uint32_t rrwSafe = std::max<uint32_t>(rrw, 1u);
        const uint32_t row0 = first / rrwSafe, row1 = (first + pixels - 1u) / rrwSafe;
        m_spans.clear();
        rectSpans(dbp, dbw, dpsm, dsax, dsay + row0, rrwSafe, row1 - row0 + 1u, m_spans);
        beginPass(std::vector<Span>{}, m_spans);
        work(kWorkTransfer);
        bind(VK_PIPELINE_BIND_POINT_COMPUTE, m_hostToLocal, m_baseSet, 0, loose.offset, staged);
        vkCmdDispatch(commands(), (pixels + 63u) / 64u, 1u, 1u);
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
        std::vector<Span> src, dst;
        rectSpans(sbp, sbw, spsm, ssax, ssay, rrw, rrh, src);
        rectSpans(dbp, dbw, dpsm, dsax, dsay, rrw, rrh, dst);
        beginPass(src, dst);
        work(kWorkTransfer);
        bind(VK_PIPELINE_BIND_POINT_COMPUTE, m_localToLocal, m_baseSet, 0, loose.offset, 0);
        vkCmdDispatch(commands(), overlap ? 1u : (rrw * rrh + 63u) / 64u, 1u, 1u);
    }

    void GsGpu::copyClutSlot(uint32_t from, uint32_t to)
    {
        if (from == to)
            return;
        const VkDeviceSize bytes = 512u * sizeof(uint32_t);
        const VkBufferCopy region{VkDeviceSize(from) * bytes, VkDeviceSize(to) * bytes, bytes};
        beginPass({clutSpan(from)}, {clutSpan(to)});
        work(kWorkTransfer);
        vkCmdCopyBuffer(commands(), m_clut.buffer, m_clut.buffer, 1, &region);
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
        std::vector<Span> src;
        if (csm == 0u)
            rectSpans(cbp, 1u, cpsm, 0u, 0u, fourBit ? 8u : 16u, fourBit ? 2u : 16u, src);
        else
            rectSpans(cbp, cbw, cpsm, cou * 16u, cov, fourBit ? 16u : 256u, 1u, src);
        beginPass(src, std::vector<Span>{clutSpan(slot)});
        work(kWorkTransfer);
        bind(VK_PIPELINE_BIND_POINT_COMPUTE, m_clutLoad, m_baseSet, 0, loose.offset, 0);
        vkCmdDispatch(commands(), 1u, 1u, 1u);
    }

    GsGpu::Target *GsGpu::makeTarget(bool depth, uint32_t width, uint32_t height)
    {
        auto target = std::make_unique<Target>();
        target->id = static_cast<uint32_t>(m_targets.size());
        target->depth = depth;
        target->width = width;
        target->height = height;
        const uint32_t iw = width * m_scale, ih = height * m_scale;
        if (depth)
        {
            if (!makeImage(kDepthFormat, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                           iw, ih, true, target->image, target->memory, target->view))
                return nullptr;
        }
        else if (!makeImage(kColorFormat,
                            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                            iw, ih, false, target->image, target->memory, target->view) ||
                 !makeImage(kColorFormat, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, iw,
                            ih, false, target->feedback, target->feedbackMemory, target->feedbackView))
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
        const uint32_t scale = m_scale;
        setLoose(loose, program, "u_buffer", buffer, sizeof(buffer));
        setLoose(loose, program, "u_scale", &scale, sizeof(scale));
        std::vector<Span> memory;
        rectSpans(block, bw, psm, 0u, y0, target.width, rows, memory);
        target.copied = false;
        beginPass(memory, std::vector<Span>{targetSpan(target)});
        work(kWorkLoad);
        VkCommandBuffer cmd = commands();
        VkRenderingAttachmentInfo attachment{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        attachment.imageView = target.view;
        attachment.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; // the other rows stay
        attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
        const uint32_t s = m_scale;
        rendering.renderArea = {{0, static_cast<int32_t>(y0 * s)}, {target.width * s, rows * s}};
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
        const VkViewport viewport{0.0f, 0.0f, float(target.width * s), float(target.height * s), 0.0f, 1.0f};
        const VkRect2D scissor{{0, static_cast<int32_t>(y0 * s)}, {target.width * s, rows * s}};
        vkCmdSetViewport(cmd, 0, 1, &viewport);
        vkCmdSetScissor(cmd, 0, 1, &scissor);
        m_bound.scissor = scissor;
        vkCmdDraw(cmd, 3, 1, 0, 0);
        vkCmdEndRendering(cmd);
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
        const uint32_t scale = m_scale;
        setLoose(loose, "resolve", "u_buffer", buffer, sizeof(buffer));
        setLoose(loose, "resolve", "u_rows", range, sizeof(range));
        setLoose(loose, "resolve", "u_scale", &scale, sizeof(scale));
        std::vector<Span> memory;
        rectSpans(block, bw, psm, 0u, y0, target.width, rows, memory);
        beginPass(std::vector<Span>{targetSpan(target)}, memory);
        work(kWorkResolve);
        bind(VK_PIPELINE_BIND_POINT_COMPUTE, m_resolve, target.resolveSet, 0, loose.offset, 0);
        vkCmdDispatch(commands(), (target.width + 63u) / 64u, (rows + 3u) / 4u, 1u);
    }

    // GL samples the bound target after a texture barrier; here a draw samples
    // a copy taken before it (the same values).
    void GsGpu::copyTarget(Target &color, const Rect &area)
    {
        beginPass({targetSpan(color)}, {feedbackSpan(color)});
        work(kWorkFeedback);
        const int32_t sc = static_cast<int32_t>(m_scale);
        VkImageCopy region{};
        region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.dstSubresource = region.srcSubresource;
        region.srcOffset = region.dstOffset = {area.x0 * sc, area.y0 * sc, 0};
        region.extent = {static_cast<uint32_t>((area.x1 - area.x0 + 1) * sc),
                         static_cast<uint32_t>((area.y1 - area.y0 + 1) * sc), 1};
        vkCmdCopyImage(commands(), color.image, VK_IMAGE_LAYOUT_GENERAL, color.feedback, VK_IMAGE_LAYOUT_GENERAL, 1,
                       &region);
        color.copied = true;
        color.copyArea = area;
        color.drawnSince.clear();
    }

    void GsGpu::draw(Target &color, Target *depth, const DrawSetup &setup, const Vertex *vertices, size_t count,
                     Target *rtSource, uint32_t replacement, uint32_t replSampler, const uint16_t *indices,
                     size_t indexCount)
    {
        const ReplImage *repl = nullptr;
        if (replacement != 0u)
        {
            const auto it = m_replImages.find(replacement);
            if (it == m_replImages.end() || rtSource != nullptr)
            {
                fail("draw with an unknown replacement image");
                return;
            }
            repl = &it->second;
        }
        // Its set first, before anything is recorded: a full pool empties
        // only once the GPU is idle (sets of earlier frames may be in use).
        VkDescriptorSet replSet = VK_NULL_HANDLE;
        if (repl != nullptr)
        {
            const auto key = std::make_tuple(color.feedbackView, repl->view, replSampler & 7u);
            auto it = m_replSets.find(key);
            if (it == m_replSets.end())
            {
                auto make = [&]()
                {
                    return makeSet(m_dummyView, color.feedbackView, VK_NULL_HANDLE, VK_NULL_HANDLE, repl->view,
                                   m_replSamplers[replSampler & 7u], m_replPool);
                };
                VkDescriptorSet made = make();
                if (made == VK_NULL_HANDLE)
                {
                    endRendering();
                    flush();
                    vkDeviceWaitIdle(m_vk.device());
                    vkResetDescriptorPool(m_vk.device(), m_replPool, 0);
                    m_replSets.clear();
                    made = make();
                    if (made == VK_NULL_HANDLE)
                    {
                        fail("replacement descriptor set");
                        return;
                    }
                }
                it = m_replSets.emplace(key, made).first;
            }
            replSet = it->second;
        }
        if (rtSource != nullptr && (rtSource->depth || (rtSource == &color && setup.readsTarget)))
        {
            // Both would want the feedback copy for different rows; never
            // produced by the backend (which falls back to local memory).
            fail("draw samples its own target twice");
            return;
        }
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
        PipelineKey pipelineKey = setup.pipeline;
        pipelineKey.tests = setup.params.flags1[0] != 0 || setup.params.flags2[3] != 0;
        if (!pipelineKey.blend)
            pipelineKey.factor = 0u, pipelineKey.equation = 0u;
        pipelineKey.kind = repl != nullptr ? 0u : rtSource != nullptr ? 2u : setup.decoded ? 3u : setup.params.flags0[0] == 0 ? 1u : 0u;
        VkPipeline pipeline = drawPipeline(pipelineKey);
        if (pipeline == VK_NULL_HANDLE)
            return;
        const VkDeviceSize vertexBytes = count * sizeof(Vertex);
        const VkDeviceSize indexBytes = (indexCount * sizeof(uint16_t) + 3u) & ~VkDeviceSize{3};
        if (vertexBytes + indexBytes + 2u * sizeof(Vertex) > m_vertices.part)
        {
            fail("draw batch larger than the vertex ring");
            return;
        }
        makeRoom(vertexBytes + indexBytes + 2u * sizeof(Vertex), 5u * (kLooseRange + m_uboAlign), 0);
        const VkDeviceSize vertexOffset = alloc(m_vertices, vertexBytes, sizeof(Vertex), vertexBytes);
        std::memcpy(static_cast<uint8_t *>(m_vertices.buffer.mapped) + vertexOffset, vertices, vertexBytes);
        VkDeviceSize indexOffset = 0;
        if (indexCount != 0u)
        {
            indexOffset = alloc(m_vertices, indexBytes, 4u, indexBytes);
            std::memcpy(static_cast<uint8_t *>(m_vertices.buffer.mapped) + indexOffset, indices,
                        indexCount * sizeof(uint16_t));
        }
        const VkDeviceSize paramsOffset = alloc(m_uniforms, sizeof(DrawParams), m_uboAlign, kLooseRange);
        std::memcpy(static_cast<uint8_t *>(m_uniforms.buffer.mapped) + paramsOffset, &setup.params, sizeof(DrawParams));
        maybeSubmit();
        VkCommandBuffer cmd = commands();
        Target *depthTarget = setup.useDepth ? depth : nullptr;
        const bool selfSource = rtSource == &color;
        // What reads the target reads its alpha, of the pixels it covers (DATE,
        // Ad blending), from a copy. The copy serves until something else is
        // drawn there: LCS puts reflections on a street with 150 draws that
        // leave the alpha alone.
        const bool writesAlpha = (pipelineKey.colorMask & 8u) != 0u;
        const bool readsAlpha = setup.readsTarget && !selfSource;
        if (readsAlpha || (writesAlpha && color.copied))
        {
            float left = 1e9f, top = 1e9f, right = -1e9f, bottom = -1e9f;
            for (size_t i = 0; i < count; ++i)
            {
                left = std::min(left, vertices[i].x), right = std::max(right, vertices[i].x);
                top = std::min(top, vertices[i].y), bottom = std::max(bottom, vertices[i].y);
            }
            const auto within = [](float at, int32_t low, int32_t high)
            { return static_cast<int32_t>(std::clamp(at, float(low), float(high))); };
            const Rect covered{within(std::floor(left) - 1.0f, x0, x1), within(std::floor(top) - 1.0f, y0, y1),
                               within(std::ceil(right) + 1.0f, x0, x1), within(std::ceil(bottom) + 1.0f, y0, y1)};
            if (readsAlpha)
            {
                // PS2X_VK_COPY_ALWAYS=1 (debug): one for every draw; the picture must not change.
                static const bool s_always = std::getenv("PS2X_VK_COPY_ALWAYS") != nullptr;
                bool current = !s_always && color.copied && covered.inside(color.copyArea);
                for (size_t i = 0; i < color.drawnSince.size() && current; ++i)
                    current = !covered.meets(color.drawnSince[i]);
                if (!current)
                {
                    // All of it at once, for the draws that follow; not if
                    // they undo that each time.
                    if (color.copyFrame != m_frameNumber)
                        color.copyFrame = m_frameNumber, color.wholeCopies = 0u;
                    const bool whole = !writesAlpha && color.wholeCopies < 6u;
                    color.wholeCopies += whole ? 1u : 0u;
                    copyTarget(color, whole ? Rect{x0, y0, x1, y1} : covered);
                    cmd = commands(); // it may have submitted the last one
                }
            }
            if (writesAlpha && color.copied)
            {
                if (color.drawnSince.size() < 32u)
                    color.drawnSince.push_back(covered);
                else
                    color.copied = false;
            }
        }
        else if (selfSource) // as a texture, anywhere in it
        {
            copyTarget(color, Rect{0, 0, int32_t(color.width) - 1, int32_t(color.height) - 1});
            color.copied = false;
            cmd = commands();
        }
        // What the draw touches. Its own attachments may be written again
        // inside one render pass (primitive order keeps blending and depth in
        // sequence); anything else written since the last barrier needs one.
        std::vector<Span> &readList = m_spans;
        readList.clear();
        Span writes[2];
        size_t writeCount = 0;
        readList.push_back(targetSpan(color));
        writes[writeCount++] = targetSpan(color);
        if (depthTarget)
        {
            readList.push_back(targetSpan(*depthTarget));
            writes[writeCount++] = targetSpan(*depthTarget);
        }
        if (setup.indexed && !setup.decoded && rtSource == nullptr && repl == nullptr)
            readList.push_back(clutSpan(setup.clutSlot));
        if (setup.readsTarget || selfSource)
            readList.push_back(feedbackSpan(color));
        if (rtSource != nullptr && !selfSource)
            readList.push_back(targetSpan(*rtSource));
        if (setup.textured && !setup.decoded && rtSource == nullptr && repl == nullptr)
            rectSpans(setup.texBp, setup.texBw, setup.texPsm, 0u, 0u, setup.texW, setup.texH, readList);
        const Span *reads = readList.data();
        const size_t readCount = readList.size();
        const bool sameTargets = m_rendering && m_openColor == &color && m_openDepth == depthTarget;
        const bool conflict = conflicts(reads, readCount, writes, writeCount, writes, sameTargets ? writeCount : 0);
        if (!sameTargets || conflict)
        {
            endRendering();
            if (conflict || m_pendingReads.size() + m_pendingWrites.size() > 512u ||
                this->conflicts(reads, readCount, writes, writeCount, nullptr, 0))
                barrier();
            work(kWorkDraw);
            // The whole target (both attachments) as the render area; each
            // draw scissors itself.
            uint32_t areaW = color.width, areaH = color.height;
            if (depthTarget)
            {
                areaW = std::min(areaW, depthTarget->width);
                areaH = std::min(areaH, depthTarget->height);
            }
            VkRenderingAttachmentInfo colorAttachment{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            colorAttachment.imageView = color.view;
            colorAttachment.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            colorAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            colorAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            VkRenderingAttachmentInfo depthAttachment = colorAttachment;
            VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
            rendering.renderArea = {{0, 0}, {areaW * m_scale, areaH * m_scale}};
            rendering.layerCount = 1;
            rendering.colorAttachmentCount = 1;
            rendering.pColorAttachments = &colorAttachment;
            if (depthTarget)
            {
                depthAttachment.imageView = depthTarget->view;
                rendering.pDepthAttachment = &depthAttachment;
            }
            vkCmdBeginRendering(cmd, &rendering);
            m_rendering = true;
            m_openColor = &color;
            m_openDepth = depthTarget;
            ++m_stats.renderPasses;
            const VkViewport viewport{0.0f, 0.0f, float(color.width * m_scale), float(color.height * m_scale), 0.0f,
                                      1.0f};
            vkCmdSetViewport(cmd, 0, 1, &viewport);
        }
        record(reads, readCount, writes, writeCount);
        const int32_t sc = static_cast<int32_t>(m_scale);
        const VkRect2D area{{x0 * sc, y0 * sc},
                            {static_cast<uint32_t>((x1 - x0 + 1) * sc), static_cast<uint32_t>((y1 - y0 + 1) * sc)}};
        VkDescriptorSet set = color.drawSet;
        if (repl != nullptr)
            set = replSet;
        else if (rtSource != nullptr)
        {
            const VkImageView rtView = selfSource ? color.feedbackView : rtSource->view;
            VkDescriptorSet &cached = m_rtSets[{color.feedbackView, rtView}];
            if (cached == VK_NULL_HANDLE)
                cached = makeSet(m_dummyView, color.feedbackView, VK_NULL_HANDLE, rtView);
            if (cached == VK_NULL_HANDLE)
                return;
            set = cached;
        }
        if (pipelineKey.factor == 3u && m_bound.blendFactor != setup.blendFactor)
        {
            m_bound.blendFactor = setup.blendFactor;
            const float constants[4] = {setup.blendFactor, setup.blendFactor, setup.blendFactor, setup.blendFactor};
            vkCmdSetBlendConstants(cmd, constants);
        }
        if (std::memcmp(&m_bound.scissor, &area, sizeof(area)) != 0)
        {
            vkCmdSetScissor(cmd, 0, 1, &area);
            m_bound.scissor = area;
        }
        if (!m_bound.vertices)
        {
            const VkDeviceSize zero = 0;
            vkCmdBindVertexBuffers(cmd, 0, 1, &m_vertices.buffer.buffer, &zero);
            vkCmdBindIndexBuffer(cmd, m_vertices.buffer.buffer, 0, VK_INDEX_TYPE_UINT16);
            m_bound.vertices = true;
        }
        const uint32_t firstVertex = static_cast<uint32_t>(vertexOffset / sizeof(Vertex));
        const uint32_t firstIndex = static_cast<uint32_t>(indexOffset / sizeof(uint16_t));
        const uint32_t elements = static_cast<uint32_t>(indexCount != 0u ? indexCount : count);
        const auto emit = [&](uint32_t first, uint32_t n)
        {
            if (indexCount != 0u)
                vkCmdDrawIndexed(cmd, n, 1, firstIndex + first, static_cast<int32_t>(firstVertex), 0);
            else
                vkCmdDraw(cmd, n, 1, firstVertex + first, 0);
        };
        if (setup.alphaSplit == 0u || !setup.pipeline.depthWrite)
        {
            if (m_bound.allPasses == ~VkDeviceSize{0})
            {
                const Loose loose = looseBlock("draw");
                const int32_t alphaPass = 0;
                setLoose(loose, "draw", "u_alphaPass", &alphaPass, sizeof(alphaPass));
                m_bound.allPasses = loose.offset;
            }
            bind(VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline, set, paramsOffset, m_bound.allPasses, 0);
            emit(0u, elements);
        }
        else
        {
            // Alpha-passing fragments with depth writes, then the failing
            // ones blended without: the pipeline variant without depth writes
            // and u_alphaPass 1 / 2.
            PipelineKey noWrite = pipelineKey;
            noWrite.depthWrite = false;
            VkPipeline pipelineNoZ = drawPipeline(noWrite);
            if (pipelineNoZ == VK_NULL_HANDLE)
                return;
            const Loose passLoose = looseBlock("draw"), failLoose = looseBlock("draw");
            const int32_t one = 1, two = 2;
            setLoose(passLoose, "draw", "u_alphaPass", &one, sizeof(one));
            setLoose(failLoose, "draw", "u_alphaPass", &two, sizeof(two));
            auto passes = [&](uint32_t first, uint32_t n)
            {
                bind(VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline, set, paramsOffset, passLoose.offset, 0);
                emit(first, n);
                bind(VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineNoZ, set, paramsOffset, failLoose.offset, 0);
                emit(first, n);
            };
            if (setup.alphaSplit == 1u)
                passes(0u, elements);
            else // (never with indices: the backend writes the triangles out)
            {
                // Non-overlapping triangles share the two passes; a group ends
                // before any possible overlap, keeping colour and depth order.
                struct Bounds
                {
                    float left, right, top, bottom;
                };
                auto boundsAt = [&](size_t i)
                {
                    const Vertex &a = vertices[i], &b = vertices[i + 1], &c = vertices[i + 2];
                    return Bounds{std::min({a.x, b.x, c.x}), std::max({a.x, b.x, c.x}), std::min({a.y, b.y, c.y}),
                                  std::max({a.y, b.y, c.y})};
                };
                const size_t whole = count - count % 3u;
                for (size_t begin = 0; begin < whole;)
                {
                    Bounds bounds = boundsAt(begin);
                    size_t end = begin + 3u;
                    for (; end < whole; end += 3u)
                    {
                        const Bounds next = boundsAt(end);
                        if (!(next.right < bounds.left || next.left > bounds.right || next.bottom < bounds.top ||
                              next.top > bounds.bottom))
                            break;
                        bounds = {std::min(bounds.left, next.left), std::max(bounds.right, next.right),
                                  std::min(bounds.top, next.top), std::max(bounds.bottom, next.bottom)};
                    }
                    passes(static_cast<uint32_t>(begin), static_cast<uint32_t>(end - begin));
                    begin = end;
                }
            }
        }
        ++m_stats.draws;
        m_stats.vertices += count;
    }
}


namespace gsvk
{
    void GsGpu::destroyTarget(Target &t)
    {
        VkDevice device = m_vk.device();
        vkDestroyImageView(device, t.view, nullptr);
        vkDestroyImage(device, t.image, nullptr);
        vkFreeMemory(device, t.memory, nullptr);
        vkDestroyImageView(device, t.feedbackView, nullptr);
        vkDestroyImage(device, t.feedback, nullptr);
        vkFreeMemory(device, t.feedbackMemory, nullptr);
        t.view = t.feedbackView = VK_NULL_HANDLE;
        t.image = t.feedback = VK_NULL_HANDLE;
        t.memory = t.feedbackMemory = VK_NULL_HANDLE;
    }

    void GsGpu::resetTargets()
    {
        flush();
        vkDeviceWaitIdle(m_vk.device());
        std::vector<VkDescriptorSet> sets;
        for (auto &t : m_targets)
        {
            if (t->resolveSet != VK_NULL_HANDLE)
                sets.push_back(t->resolveSet);
            if (t->drawSet != VK_NULL_HANDLE && t->drawSet != m_baseSet)
                sets.push_back(t->drawSet);
            destroyTarget(*t);
        }
        for (auto &entry : m_composeSets)
            sets.push_back(entry.second);
        for (auto &entry : m_rtSets)
            sets.push_back(entry.second);
        m_rtSets.clear();
        // Replacement sets name the targets' feedback views too.
        vkResetDescriptorPool(m_vk.device(), m_replPool, 0);
        m_replSets.clear();
        if (!sets.empty())
            vkFreeDescriptorSets(m_vk.device(), m_pool, static_cast<uint32_t>(sets.size()), sets.data());
        m_composeSets.clear();
        m_targets.clear();
        m_newTargets.clear();
    }

    bool GsGpu::ensureImage(Image &img, uint32_t width, uint32_t height, VkImageUsageFlags usage)
    {
        if (img.image != VK_NULL_HANDLE && img.width >= width && img.height >= height)
            return true;
        flush();
        vkDeviceWaitIdle(m_vk.device());
        // Grow-only: the display size churns through logos and movies.
        const uint32_t w = std::max(width, img.width), h = std::max(height, img.height);
        destroyImage(img);
        if (!makeImage(kColorFormat, usage, w, h, false, img.image, img.memory, img.view))
            return false;
        img.width = w;
        img.height = h;
        m_newImages.push_back(img.image);
        return true;
    }

    void GsGpu::destroyImage(Image &img)
    {
        if (img.image == VK_NULL_HANDLE)
            return;
        VkDevice device = m_vk.device();
        for (auto it = m_composeSets.begin(); it != m_composeSets.end();)
            it = it->first.first == img.view || it->first.second == img.view ? m_composeSets.erase(it) : std::next(it);
        vkDestroyImageView(device, img.view, nullptr);
        vkDestroyImage(device, img.image, nullptr);
        vkFreeMemory(device, img.memory, nullptr);
        img = {};
    }

    bool GsGpu::compose(const Circuit &c1, const Circuit *c2, uint32_t bgcolor, float modeAlpha, bool slbg,
                        uint32_t maxWidth, uint32_t maxHeight, uint64_t tick)
    {
        if (c1.target == nullptr || c1.target->depth || (c2 && (c2->target == nullptr || c2->target->depth)))
            return false;
        const uint32_t s = m_scale;
        const uint32_t w = std::max(c1.width, c2 ? c2->width : 0u) * s;
        const uint32_t h = std::max(c1.height, c2 ? c2->height : 0u) * s;
        if (w == 0u || h == 0u)
            return false;
        // Scaled down to the window on the GPU (the bilinear filter the host
        // would apply), so only what is shown is read back.
        uint32_t outW = w, outH = h;
        if (maxWidth != 0u && maxHeight != 0u && maxWidth < w && maxHeight < h)
        {
            const double fit = std::min(double(maxWidth) / w, double(maxHeight) / h);
            outW = std::max<uint32_t>(64u, static_cast<uint32_t>(w * fit) & ~1u);
            outH = std::max<uint32_t>(64u, static_cast<uint32_t>(h * fit) & ~1u);
        }
        const VkImageUsageFlags usage =
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if (!ensureImage(m_present, w, h, usage))
            return false;
        const bool downscale = outW != w || outH != h;
        if (downscale && !ensureImage(m_presentSmall, outW, outH, usage))
            return false;
        const VkDeviceSize bytes = VkDeviceSize(outW) * outH * 4u;
        // This frame's readback: the GPU was done with it when the frame began.
        Frame &frame = m_frames[m_frame];
        frame.composed = 0u;
        if (!m_shareTried)
        {
            m_shareTried = true;
            static const char *s_env = std::getenv("PS2X_GS_PRESENT_SHARE");
            std::string why = "PS2X_GS_PRESENT_SHARE=0";
#if defined(_WIN32)
            // AMD's OpenGL driver (RX 580, 22.20) crashes in a thread of its own
            // soon after it was given one, where nothing here can catch it; no
            // other card was tried on Windows. 1 to 3 try it (see GlShare).
            const int how = s_env != nullptr ? std::atoi(s_env) : 0;
            if (s_env == nullptr)
                why = "not used on Windows";
#else
            const int how = s_env != nullptr ? std::atoi(s_env) : 1;
#endif
            if (how != 0)
                m_share = GlShare::create(m_vk, kColorFormat, how, why);
            if (!m_share)
                std::cerr << "[gs:vk] pictures are read back (" << why << ")" << std::endl;
        }
        frame.shared = {};
        if (m_share)
        {
            if (const GlShare::Picture *picture = m_share->next(outW, outH))
                frame.shared = *picture;
            else
            {
                std::cerr << "[gs:vk] no picture to share with OpenGL: reading back instead" << std::endl;
                m_vk.waitFor(m_lastSubmit);
                m_share.reset();
                for (Frame &other : m_frames)
                    if (other.shared.image != VK_NULL_HANDLE)
                    {
                        other.shared = {};
                        other.composed = other.rows ? other.composed : 0u;
                    }
            }
        }
        frame.rows = frame.shared.image == VK_NULL_HANDLE || m_shareProven < kShareProof;
        if (frame.rows && frame.readback.size < bytes)
        {
            freeBuffer(frame.readback);
            if (!makeBuffer(frame.readback, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                VK_MEMORY_PROPERTY_HOST_CACHED_BIT))
                return false;
        }
        // The two circuits' images (the compose program samples 16 and 17).
        VkImageView v1 = c1.target->view, v2 = c2 ? c2->target->view : c1.target->view;
        VkDescriptorSet &set = m_composeSets[{v1, v2}];
        if (set == VK_NULL_HANDLE)
            set = makeSet(v1, v2);
        if (set == VK_NULL_HANDLE)
            return false;

        makeRoom(0, kLooseRange + m_uboAlign, 0);
        const Loose loose = looseBlock("compose");
        const int32_t rect1[4] = {int32_t(c1.x * s), int32_t(c1.y * s), int32_t(c1.width * s), int32_t(c1.height * s)};
        int32_t rect2[4] = {0, 0, 0, 0};
        if (c2)
        {
            rect2[0] = int32_t(c2->x * s);
            rect2[1] = int32_t(c2->y * s);
            rect2[2] = int32_t(c2->width * s);
            rect2[3] = int32_t(c2->height * s);
        }
        const float bg[3] = {float(bgcolor & 0xFFu) / 255.0f, float((bgcolor >> 8) & 0xFFu) / 255.0f,
                             float((bgcolor >> 16) & 0xFFu) / 255.0f};
        const float mode[2] = {modeAlpha, slbg ? 1.0f : 0.0f};
        const float zero = 0.0f;
        setLoose(loose, "compose", "u_rect1", rect1, sizeof(rect1));
        setLoose(loose, "compose", "u_rect2", rect2, sizeof(rect2));
        setLoose(loose, "compose", "u_bg", bg, sizeof(bg));
        setLoose(loose, "compose", "u_mode", mode, sizeof(mode));
        setLoose(loose, "compose", "u_overlayValid", &zero, sizeof(zero));
        setLoose(loose, "compose", "u_overlayToAlpha", &zero, sizeof(zero));
        setLoose(loose, "compose", "u_overlayDebug", &zero, sizeof(zero));

        const Span presentSpan{kTargetSpace - 2u, kTargetSpace - 1u};
        if (c2)
            beginPass({targetSpan(*c1.target), targetSpan(*c2->target)}, {presentSpan});
        else
            beginPass({targetSpan(*c1.target)}, {presentSpan});
        work(kWorkPresent);
        VkCommandBuffer cmd = commands();
        VkRenderingAttachmentInfo attachment{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        attachment.imageView = m_present.view;
        attachment.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        attachment.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
        rendering.renderArea = {{0, 0}, {w, h}};
        rendering.layerCount = 1;
        rendering.colorAttachmentCount = 1;
        rendering.pColorAttachments = &attachment;
        vkCmdBeginRendering(cmd, &rendering);
        bind(VK_PIPELINE_BIND_POINT_GRAPHICS, m_compose, set, 0, loose.offset, 0);
        const VkViewport viewport{0.0f, 0.0f, float(w), float(h), 0.0f, 1.0f};
        const VkRect2D scissor{{0, 0}, {w, h}};
        vkCmdSetViewport(cmd, 0, 1, &viewport);
        vkCmdSetScissor(cmd, 0, 1, &scissor);
        m_bound.scissor = scissor;
        vkCmdDraw(cmd, 3, 1, 0, 0);
        vkCmdEndRendering(cmd);
        barrier();
        VkImage readImage = m_present.image;
        if (downscale)
        {
            VkImageBlit blit{};
            blit.srcSubresource = blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            blit.srcOffsets[1] = {int32_t(w), int32_t(h), 1};
            blit.dstOffsets[1] = {int32_t(outW), int32_t(outH), 1};
            vkCmdBlitImage(cmd, m_present.image, VK_IMAGE_LAYOUT_GENERAL, m_presentSmall.image,
                           VK_IMAGE_LAYOUT_GENERAL, 1, &blit, VK_FILTER_LINEAR);
            barrier();
            readImage = m_presentSmall.image;
        }
        if (frame.shared.image != VK_NULL_HANDLE)
        {
            // What it held is done with; afterwards it is OpenGL's to read.
            VkImageMemoryBarrier2 ours{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            ours.srcStageMask = ours.dstStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
            ours.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            ours.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            ours.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            ours.srcQueueFamilyIndex = ours.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            ours.image = frame.shared.image;
            ours.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            dep.imageMemoryBarrierCount = 1;
            dep.pImageMemoryBarriers = &ours;
            vkCmdPipelineBarrier2(cmd, &dep);
            VkImageCopy whole{};
            whole.srcSubresource = whole.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            whole.extent = {outW, outH, 1};
            vkCmdCopyImage(cmd, readImage, VK_IMAGE_LAYOUT_GENERAL, frame.shared.image, VK_IMAGE_LAYOUT_GENERAL, 1, &whole);
            VkImageMemoryBarrier2 theirs = ours;
            theirs.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            theirs.dstStageMask = VK_PIPELINE_STAGE_2_NONE;
            theirs.dstAccessMask = 0;
            theirs.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
            theirs.srcQueueFamilyIndex = m_vk.queueFamily();
            theirs.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
            dep.pImageMemoryBarriers = &theirs;
            vkCmdPipelineBarrier2(cmd, &dep);
        }
        if (frame.rows)
        {
            VkBufferImageCopy copy{};
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.imageExtent = {outW, outH, 1};
            vkCmdCopyImageToBuffer(cmd, readImage, VK_IMAGE_LAYOUT_GENERAL, frame.readback.buffer, 1, &copy);
            hostBarrier();
        }
        work(kWorkNone);
        frame.tick = tick;
        frame.width = outW;
        frame.height = outH;
        frame.composed = ++m_composed;
        endFrame();
        return m_error.empty();
    }

    uint32_t GsGpu::createReplacement(const gsrepl::Image &image)
    {
        if (image.levels.empty() || image.levels[0].width == 0u || image.levels[0].height == 0u)
            return 0u;
        VkFormat format = VK_FORMAT_UNDEFINED;
        switch (image.glFormat) // gs_texture_replacements.cpp's GL formats
        {
        case 0x8058u: format = VK_FORMAT_R8G8B8A8_UNORM; break;
        case 0x83F1u: format = VK_FORMAT_BC1_RGBA_UNORM_BLOCK; break;
        case 0x83F2u: format = VK_FORMAT_BC2_UNORM_BLOCK; break;
        case 0x83F3u: format = VK_FORMAT_BC3_UNORM_BLOCK; break;
        case 0x8E8Cu: format = VK_FORMAT_BC7_UNORM_BLOCK; break;
        default: return 0u;
        }
        if (image.compressed && !m_vk.bcTextures())
        {
            static bool s_reported = false;
            if (!s_reported)
                std::cerr << "[gs:vk] this GPU cannot sample BCn textures: compressed texture-pack images are skipped"
                          << std::endl;
            s_reported = true;
            return 0u;
        }
        VkDevice device = m_vk.device();
        const uint32_t levels = static_cast<uint32_t>(image.levels.size());
        ReplImage out;
        VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = format;
        info.extent = {image.levels[0].width, image.levels[0].height, 1};
        info.mipLevels = levels;
        info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.tiling = VK_IMAGE_TILING_OPTIMAL;
        info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vkCreateImage(device, &info, nullptr, &out.image) != VK_SUCCESS)
            return 0u;
        VkMemoryRequirements req{};
        vkGetImageMemoryRequirements(device, out.image, &req);
        VkMemoryAllocateInfo allocInfo{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocInfo.allocationSize = req.size;
        allocInfo.memoryTypeIndex = m_vk.findMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY; // sampled as an array of one
        viewInfo.format = format;
        viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, 1};
        // Staging: each level at a 16-byte offset (a BC block, and 4 bytes).
        VkDeviceSize total = 0;
        for (const auto &l : image.levels)
            total += (l.data.size() + 15u) & ~VkDeviceSize(15u);
        Buffer staging;
        bool ok = allocInfo.memoryTypeIndex != UINT32_MAX &&
                  vkAllocateMemory(device, &allocInfo, nullptr, &out.memory) == VK_SUCCESS &&
                  vkBindImageMemory(device, out.image, out.memory, 0) == VK_SUCCESS;
        if (ok)
        {
            viewInfo.image = out.image;
            ok = vkCreateImageView(device, &viewInfo, nullptr, &out.view) == VK_SUCCESS;
        }
        if (ok)
        {
            const std::string error = m_error;
            ok = makeBuffer(staging, total, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            // A texture that does not fit is not a renderer failure: the
            // original shows instead.
            m_error = error;
        }
        if (!ok)
        {
            if (out.view != VK_NULL_HANDLE)
                vkDestroyImageView(device, out.view, nullptr);
            vkDestroyImage(device, out.image, nullptr);
            if (out.memory != VK_NULL_HANDLE)
                vkFreeMemory(device, out.memory, nullptr);
            freeBuffer(staging);
            return 0u;
        }
        std::vector<VkBufferImageCopy> regions(levels);
        VkDeviceSize offset = 0;
        for (uint32_t i = 0; i < levels; ++i)
        {
            const auto &l = image.levels[i];
            std::memcpy(static_cast<uint8_t *>(staging.mapped) + offset, l.data.data(), l.data.size());
            regions[i] = {};
            regions[i].bufferOffset = offset;
            regions[i].imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, i, 0, 1};
            regions[i].imageExtent = {l.width, l.height, 1};
            offset += (l.data.size() + 15u) & ~VkDeviceSize(15u);
        }
        // Recorded in order with the draws, outside a render pass.
        endRendering();
        VkCommandBuffer cmd = commands();
        VkImageMemoryBarrier toCopy{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        toCopy.srcQueueFamilyIndex = toCopy.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toCopy.image = out.image;
        toCopy.subresourceRange = viewInfo.subresourceRange;
        toCopy.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        toCopy.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toCopy.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                             nullptr, 1, &toCopy);
        vkCmdCopyBufferToImage(cmd, staging.buffer, out.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, levels,
                               regions.data());
        VkImageMemoryBarrier toRead = toCopy;
        toRead.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toRead.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        toRead.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toRead.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr,
                             0, nullptr, 1, &toRead);
        m_frames[m_frame].uploads.push_back(staging);
        const uint32_t id = m_nextRepl++;
        out.alphaLow = image.alphaLow;
        out.alphaHigh = image.alphaHigh;
        m_replImages.emplace(id, out);
        return id;
    }

    void GsGpu::releaseReplacement(uint32_t id)
    {
        const auto it = m_replImages.find(id);
        if (it == m_replImages.end())
            return;
        // Only when the pack changes: wait for the GPU, then drop the image
        // and every set naming it (the pool empties; the rest are remade).
        endRendering();
        flush();
        vkDeviceWaitIdle(m_vk.device());
        vkResetDescriptorPool(m_vk.device(), m_replPool, 0);
        m_replSets.clear();
        VkDevice device = m_vk.device();
        vkDestroyImageView(device, it->second.view, nullptr);
        vkDestroyImage(device, it->second.image, nullptr);
        vkFreeMemory(device, it->second.memory, nullptr);
        m_replImages.erase(it);
    }

}

#endif
