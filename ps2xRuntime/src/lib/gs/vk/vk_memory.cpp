#include "runtime/gs/vk/vk_memory.h"

#if defined(PS2X_HAS_VULKAN)

#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/gs_swizzle_tables.h"
#include "runtime/gs/ps2_gs_memory.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <random>

namespace gsvk
{
    namespace
    {
        constexpr VkDeviceSize kVramBytes = 4u * 1024u * 1024u;
        // Bindings (tools/gen_vk_shaders.py): uniform blocks 0-7, storage
        // buffers 8 + GL binding.
        constexpr uint32_t kBindLoose = 7, kBindVram = 8, kBindSwizzle = 9, kBindClut = 10, kBindStaging = 11;
        // One host transfer's stream at most (a full 4 MB upload).
        constexpr VkDeviceSize kStagingBytes = kVramBytes;
        constexpr VkDeviceSize kUniformBytes = 256;
        std::vector<uint8_t> g_base; // memoryTest's starting memory (debug counts)

        uint32_t streamBits(uint32_t psm)
        {
            return static_cast<uint32_t>(GSMem::BitsPerPixel(static_cast<GSMem::PixelStorageMode>(psm)));
        }
    }

    GsMemory::GsMemory(Context &vk) : m_vk(vk)
    {
        const VkBufferUsageFlags storage =
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        const std::vector<uint32_t> swizzle = gsswizzle::buildSwizzleTables();
        if (std::getenv("PS2X_VK_MEMTEST_DEBUG"))
        {
            uint64_t sum = 0;
            for (uint32_t v : swizzle)
                sum += v;
            std::cerr << "[vk] memtest swizzle tables: " << swizzle.size() << " entries, sum " << sum << std::endl;
        }
        if (!makeBuffer(m_vram, kVramBytes, storage, false) ||
            !makeBuffer(m_swizzle, swizzle.size() * sizeof(uint32_t), storage, false) ||
            !makeBuffer(m_clut, kClutSlots * 512u * sizeof(uint32_t), storage, false) ||
            !makeBuffer(m_staging, kStagingBytes, storage, false) ||
            // Host-visible: what the CPU writes before a copy in, or reads after
            // a copy out.
            !makeBuffer(m_hostIo, kVramBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                        true) ||
            !makeBuffer(m_uniforms, kUniformBytes, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, true))
            return;

        // The swizzle tables, once; VRAM and the CLUT pool start zeroed.
        std::memcpy(m_hostIo.mapped, swizzle.data(), swizzle.size() * sizeof(uint32_t));
        if (!copyBuffer(m_hostIo.buffer, m_swizzle.buffer, swizzle.size() * sizeof(uint32_t)))
            return;
        std::memset(m_hostIo.mapped, 0, kVramBytes);
        if (!copyBuffer(m_hostIo.buffer, m_vram.buffer, kVramBytes) ||
            !copyBuffer(m_hostIo.buffer, m_clut.buffer, m_clut.size))
            return;

        // One descriptor set for the transfer programs: the binding numbers
        // are the shaders' own, unused ones are simply not read.
        const VkDescriptorSetLayoutBinding bindings[] = {
            {kBindLoose, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {kBindVram, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {kBindSwizzle, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {kBindClut, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {kBindStaging, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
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
        if (vkCreatePipelineLayout(m_vk.device(), &pipelineLayoutInfo, nullptr, &m_pipelineLayout) != VK_SUCCESS)
        {
            fail("pipeline layout");
            return;
        }
        const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1},
                                              {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4}};
        VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        poolInfo.maxSets = 1;
        poolInfo.poolSizeCount = 2;
        poolInfo.pPoolSizes = sizes;
        VkDescriptorSetAllocateInfo allocInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        if (vkCreateDescriptorPool(m_vk.device(), &poolInfo, nullptr, &m_pool) != VK_SUCCESS)
        {
            fail("descriptor pool");
            return;
        }
        allocInfo.descriptorPool = m_pool;
        allocInfo.descriptorSetCount = 1;
        allocInfo.pSetLayouts = &m_setLayout;
        if (vkAllocateDescriptorSets(m_vk.device(), &allocInfo, &m_set) != VK_SUCCESS)
        {
            fail("descriptor set");
            return;
        }
        const VkDescriptorBufferInfo infos[] = {{m_uniforms.buffer, 0, kUniformBytes},
                                                {m_vram.buffer, 0, VK_WHOLE_SIZE},
                                                {m_swizzle.buffer, 0, VK_WHOLE_SIZE},
                                                {m_clut.buffer, 0, VK_WHOLE_SIZE},
                                                {m_staging.buffer, 0, VK_WHOLE_SIZE}};
        VkWriteDescriptorSet writes[5]{};
        for (uint32_t i = 0; i < 5; ++i)
        {
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet = m_set;
            writes[i].dstBinding = bindings[i].binding;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = bindings[i].descriptorType;
            writes[i].pBufferInfo = &infos[i];
        }
        vkUpdateDescriptorSets(m_vk.device(), 5, writes, 0, nullptr);

        if (!makeProgram(m_hostToLocal, "hostToLocal") || !makeProgram(m_localToLocal, "localToLocal") ||
            !makeProgram(m_clutLoad, "clutLoad"))
            return;
        m_ok = true;
    }

    GsMemory::~GsMemory()
    {
        VkDevice device = m_vk.device();
        vkDeviceWaitIdle(device);
        for (Program *p : {&m_hostToLocal, &m_localToLocal, &m_clutLoad})
            if (p->pipeline != VK_NULL_HANDLE)
                vkDestroyPipeline(device, p->pipeline, nullptr);
        if (m_pool != VK_NULL_HANDLE)
            vkDestroyDescriptorPool(device, m_pool, nullptr);
        if (m_pipelineLayout != VK_NULL_HANDLE)
            vkDestroyPipelineLayout(device, m_pipelineLayout, nullptr);
        if (m_setLayout != VK_NULL_HANDLE)
            vkDestroyDescriptorSetLayout(device, m_setLayout, nullptr);
        for (Buffer *b : {&m_vram, &m_swizzle, &m_clut, &m_staging, &m_hostIo, &m_uniforms})
            freeBuffer(*b);
    }

    bool GsMemory::fail(const std::string &why)
    {
        if (m_error.empty())
            m_error = why;
        return false;
    }

    bool GsMemory::makeBuffer(Buffer &b, VkDeviceSize size, VkBufferUsageFlags usage, bool hostVisible)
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
            req.memoryTypeBits, hostVisible ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
                                            : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (alloc.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(device, &alloc, nullptr, &b.memory) != VK_SUCCESS ||
            vkBindBufferMemory(device, b.buffer, b.memory, 0) != VK_SUCCESS)
            return fail("buffer memory");
        if (hostVisible && vkMapMemory(device, b.memory, 0, size, 0, &b.mapped) != VK_SUCCESS)
            return fail("buffer map");
        b.size = size;
        return true;
    }

    void GsMemory::freeBuffer(Buffer &b)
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

    bool GsMemory::makeProgram(Program &p, const char *name)
    {
        const uint32_t *words = nullptr;
        size_t count = 0;
        if (!findShader(name, "comp", words, count))
            return fail(std::string("no SPIR-V for ") + name);
        VkShaderModuleCreateInfo moduleInfo{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        moduleInfo.codeSize = count * sizeof(uint32_t);
        moduleInfo.pCode = words;
        VkShaderModule module = VK_NULL_HANDLE;
        if (vkCreateShaderModule(m_vk.device(), &moduleInfo, nullptr, &module) != VK_SUCCESS)
            return fail(std::string("shader module ") + name);
        VkComputePipelineCreateInfo info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        info.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        info.stage.module = module;
        info.stage.pName = "main";
        info.layout = m_pipelineLayout;
        const VkResult result = vkCreateComputePipelines(m_vk.device(), VK_NULL_HANDLE, 1, &info, nullptr, &p.pipeline);
        vkDestroyShaderModule(m_vk.device(), module, nullptr);
        if (result != VK_SUCCESS)
            return fail(std::string("compute pipeline ") + name);
        p.name = name;
        return true;
    }

    bool GsMemory::setUniform(const Program &p, const char *member, const void *value, size_t bytes)
    {
        uint32_t offset = 0, blockBytes = 0;
        if (!findLooseUniform(p.name, member, offset, blockBytes) || offset + bytes > kUniformBytes)
            return fail(std::string("no uniform ") + p.name + "." + member);
        std::memcpy(static_cast<uint8_t *>(m_uniforms.mapped) + offset, value, bytes);
        return true;
    }

    bool GsMemory::copyBuffer(VkBuffer from, VkBuffer to, VkDeviceSize bytes, VkDeviceSize fromOffset,
                              VkDeviceSize toOffset)
    {
        VkCommandBuffer commands = m_vk.beginOneShot();
        if (commands == VK_NULL_HANDLE)
            return fail("command buffer");
        const VkBufferCopy region{fromOffset, toOffset, bytes};
        vkCmdCopyBuffer(commands, from, to, 1, &region);
        return m_vk.submitAndWait(commands) || fail("copy submit");
    }

    bool GsMemory::dispatch(const Program &p, uint32_t groups, bool hostStaging)
    {
        VkCommandBuffer commands = m_vk.beginOneShot();
        if (commands == VK_NULL_HANDLE)
            return fail("command buffer");
        if (hostStaging)
        {
            // The stream was written to the host buffer; move it to the
            // device-local staging buffer the shader reads.
            const VkBufferCopy region{0, 0, kStagingBytes};
            vkCmdCopyBuffer(commands, m_hostIo.buffer, m_staging.buffer, 1, &region);
            VkMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
            barrier.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
            barrier.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            barrier.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            barrier.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT;
            VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            dep.memoryBarrierCount = 1;
            dep.pMemoryBarriers = &barrier;
            vkCmdPipelineBarrier2(commands, &dep);
        }
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, p.pipeline);
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, m_pipelineLayout, 0, 1, &m_set, 0, nullptr);
        vkCmdDispatch(commands, groups, 1, 1);
        return m_vk.submitAndWait(commands) || fail(std::string("dispatch ") + p.name);
    }

    bool GsMemory::writeAll(const uint8_t *data)
    {
        std::memcpy(m_hostIo.mapped, data, kVramBytes);
        return copyBuffer(m_hostIo.buffer, m_vram.buffer, kVramBytes);
    }

    bool GsMemory::readAll(std::vector<uint8_t> &out)
    {
        if (!copyBuffer(m_vram.buffer, m_hostIo.buffer, kVramBytes))
            return false;
        out.assign(static_cast<const uint8_t *>(m_hostIo.mapped), static_cast<const uint8_t *>(m_hostIo.mapped) + kVramBytes);
        return true;
    }

    bool GsMemory::readClut(uint32_t slot, std::vector<uint32_t> &out)
    {
        const VkDeviceSize bytes = 512u * sizeof(uint32_t);
        if (!copyBuffer(m_clut.buffer, m_hostIo.buffer, bytes, slot * bytes, 0))
            return false;
        const uint32_t *words = static_cast<const uint32_t *>(m_hostIo.mapped);
        out.assign(words, words + 512u);
        return true;
    }

    bool GsMemory::hostToLocal(uint32_t dbp, uint32_t dbw, uint32_t dpsm, uint32_t dsax, uint32_t dsay, uint32_t rrw,
                               uint32_t first, uint32_t pixels, const uint8_t *data, size_t bytes)
    {
        if (pixels == 0u)
            return true;
        if (bytes > kStagingBytes)
            return fail("transfer larger than the staging buffer");
        std::memcpy(m_hostIo.mapped, data, bytes);
        const uint32_t dest[4] = {dbp, std::max<uint32_t>(dbw, 1u), dpsm, rrw};
        const uint32_t pos[4] = {dsax, dsay, first, pixels};
        const uint32_t bits = streamBits(dpsm);
        return setUniform(m_hostToLocal, "u_dest", dest, sizeof(dest)) &&
               setUniform(m_hostToLocal, "u_pos", pos, sizeof(pos)) &&
               setUniform(m_hostToLocal, "u_bits", &bits, sizeof(bits)) &&
               dispatch(m_hostToLocal, (pixels + 63u) / 64u, true);
    }

    bool GsMemory::localToLocal(uint32_t sbp, uint32_t sbw, uint32_t spsm, uint32_t ssax, uint32_t ssay,
                                uint32_t dbp, uint32_t dbw, uint32_t dpsm, uint32_t dsax, uint32_t dsay, uint32_t rrw,
                                uint32_t rrh, uint32_t dir, bool overlap)
    {
        if (rrw == 0u || rrh == 0u)
            return true;
        const uint32_t source[4] = {sbp, std::max<uint32_t>(sbw, 1u), spsm, ssax};
        const uint32_t dest[4] = {dbp, std::max<uint32_t>(dbw, 1u), dpsm, dsax};
        const uint32_t rect[4] = {rrw, rrh, ssay, dsay};
        const uint32_t mode[2] = {dir, overlap ? 1u : 0u};
        return setUniform(m_localToLocal, "u_source", source, sizeof(source)) &&
               setUniform(m_localToLocal, "u_dest", dest, sizeof(dest)) &&
               setUniform(m_localToLocal, "u_rect", rect, sizeof(rect)) &&
               setUniform(m_localToLocal, "u_mode", mode, sizeof(mode)) &&
               dispatch(m_localToLocal, overlap ? 1u : (rrw * rrh + 63u) / 64u, false);
    }

    bool GsMemory::clutLoad(uint32_t cpsm, uint32_t cbp, uint32_t csm, uint32_t csa, uint32_t cbw, uint32_t cou,
                            uint32_t cov, bool fourBit, uint32_t slot)
    {
        const uint32_t clut[4] = {cpsm, cbp, csm, csa};
        const uint32_t clut2[4] = {cbw, cou, cov, fourBit ? 1u : 0u};
        const uint32_t base = slot * 512u;
        return setUniform(m_clutLoad, "u_clut", clut, sizeof(clut)) &&
               setUniform(m_clutLoad, "u_clut2", clut2, sizeof(clut2)) &&
               setUniform(m_clutLoad, "u_clutBase", &base, sizeof(base)) && dispatch(m_clutLoad, 1u, false);
    }

    // ------------------------------------------------------------------ test

    bool memoryTest(Context &vk)
    {
        GsMemory gpu(vk);
        if (!gpu.ok())
        {
            std::cerr << "[vk] memory: setup failed (" << gpu.error() << ")" << std::endl;
            return false;
        }
        std::vector<uint8_t> cpuVram(kVramBytes, 0u);
        GSCpuBackend cpu;
        cpu.Initialize(cpuVram.data(), static_cast<uint32_t>(kVramBytes));

        std::mt19937 rng(1234u);
        auto randomBytes = [&](size_t n)
        {
            std::vector<uint8_t> v(n);
            for (uint8_t &b : v)
                b = static_cast<uint8_t>(rng());
            return v;
        };

        uint32_t operations = 0;
        std::string firstFailure;
        auto compareVram = [&](const std::string &what) -> bool
        {
            std::vector<uint8_t> gpuVram;
            if (!gpu.readAll(gpuVram))
            {
                firstFailure = what + ": readback failed";
                return false;
            }
            if (std::getenv("PS2X_VK_MEMTEST_DEBUG"))
            {
                size_t diff = 0, gpuChanged = 0, cpuChanged = 0;
                for (size_t i = 0; i < kVramBytes; ++i)
                {
                    diff += gpuVram[i] != cpuVram[i];
                    gpuChanged += gpuVram[i] != g_base[i];
                    cpuChanged += cpuVram[i] != g_base[i];
                }
                std::cerr << "[vk] memtest " << what << ": differ " << diff << ", gpu changed " << gpuChanged
                          << ", cpu changed " << cpuChanged << std::endl;
            }
            for (size_t i = 0; i < kVramBytes; ++i)
                if (gpuVram[i] != cpuVram[i])
                {
                    char text[96];
                    std::snprintf(text, sizeof(text), ": byte 0x%zx is %02x, CPU %02x", i, gpuVram[i], cpuVram[i]);
                    firstFailure = what + text;
                    return false;
                }
            return true;
        };

        // 1. Host -> local in every pixel format, at odd positions and widths,
        //    over memory that already holds data (so partial-word formats
        //    must keep the neighbouring bits).
        {
            const std::vector<uint8_t> base = randomBytes(kVramBytes);
            g_base = base;
            std::memcpy(cpuVram.data(), base.data(), kVramBytes);
            if (!gpu.writeAll(base.data()))
            {
                std::cerr << "[vk] memory: initial write failed (" << gpu.error() << ")" << std::endl;
                return false;
            }
        }
        struct Upload
        {
            uint32_t psm, dbp, dbw, x, y, w, h;
        };
        const Upload uploads[] = {
            {0x00, 0, 10, 3, 5, 97, 33},      // CT32
            {0x01, 512, 4, 1, 2, 60, 17},     // CT24
            {0x02, 1024, 8, 7, 9, 130, 21},   // CT16
            {0x0A, 2048, 6, 0, 0, 64, 64},    // CT16S
            {0x13, 3000, 4, 5, 11, 129, 40},  // T8
            {0x14, 3500, 2, 13, 3, 255, 70},  // T4
            {0x1B, 4096, 4, 2, 2, 50, 30},    // T8H
            {0x24, 5000, 4, 1, 1, 66, 20},    // T4HL
            {0x2C, 5000, 4, 9, 4, 66, 20},    // T4HH (same buffer as T4HL)
            {0x30, 6000, 8, 4, 7, 100, 50},   // Z32
            {0x31, 7000, 4, 0, 3, 77, 13},    // Z24
            {0x32, 8000, 8, 6, 6, 120, 44},   // Z16
            {0x3A, 9000, 8, 3, 1, 90, 37},    // Z16S
        };
        bool same = true;
        for (const Upload &u : uploads)
        {
            const uint32_t pixels = u.w * u.h;
            const size_t bytes = (static_cast<size_t>(pixels) * streamBits(u.psm) + 7u) / 8u;
            const std::vector<uint8_t> stream = randomBytes((bytes + 15u) & ~size_t(15u));
            GSTransferCommand command;
            command.bitbltbuf.dbp = u.dbp;
            command.bitbltbuf.dbw = static_cast<uint8_t>(u.dbw);
            command.bitbltbuf.dpsm = static_cast<uint8_t>(u.psm);
            command.trxpos.dsax = static_cast<uint16_t>(u.x);
            command.trxpos.dsay = static_cast<uint16_t>(u.y);
            command.trxreg.rrw = static_cast<uint16_t>(u.w);
            command.trxreg.rrh = static_cast<uint16_t>(u.h);
            command.direction = 0; // host -> local
            cpu.BeginTransfer(command);
            cpu.UploadImage(stream.data(), static_cast<uint32_t>(bytes));
            // The GPU side in two pieces, as a stream split across GIF packets.
            // GIF packets carry whole 128-bit words: a split never cuts a
            // pixel. 32 pixels is a whole number of words in every format.
            const uint32_t half = (pixels / 2u) & ~31u;
            const size_t halfBytes = (static_cast<size_t>(half) * streamBits(u.psm)) / 8u;
            same = gpu.hostToLocal(u.dbp, u.dbw, u.psm, u.x, u.y, u.w, 0, half, stream.data(), halfBytes + 16u) &&
                   gpu.hostToLocal(u.dbp, u.dbw, u.psm, u.x, u.y, u.w, half, pixels - half,
                                   stream.data() + halfBytes, stream.size() - halfBytes);
            char what[48];
            std::snprintf(what, sizeof(what), "upload psm 0x%02x", u.psm);
            if (!same)
            {
                firstFailure = std::string(what) + ": " + gpu.error();
                break;
            }
            ++operations;
            if (!(same = compareVram(what)))
                break;
        }

        // 2. Local -> local: plain, mirrored (DIR), format-converting and
        //    overlapping copies.
        struct Copy
        {
            uint32_t spsm, sbp, sbw, sx, sy, dpsm, dbp, dbw, dx, dy, w, h, dir;
        };
        const Copy copies[] = {
            {0x00, 0, 10, 3, 5, 0x00, 10000, 10, 0, 0, 97, 33, 0},  // CT32 -> CT32
            {0x02, 1024, 8, 7, 9, 0x02, 11000, 8, 2, 2, 64, 21, 3}, // CT16, mirrored both ways
            {0x13, 3000, 4, 5, 11, 0x13, 12000, 4, 0, 1, 128, 40, 1},
            {0x14, 3500, 2, 13, 3, 0x14, 12500, 2, 3, 3, 200, 60, 2},
            {0x00, 0, 10, 0, 0, 0x00, 0, 10, 8, 4, 64, 32, 0},      // overlapping (same buffer)
        };
        for (const Copy &c : copies)
        {
            if (!same)
                break;
            // Overlap, as the GL renderer decides it: the same page ranges.
            const bool overlap = c.sbp == c.dbp;
            GSTransferCommand command;
            command.bitbltbuf.sbp = c.sbp;
            command.bitbltbuf.sbw = static_cast<uint8_t>(c.sbw);
            command.bitbltbuf.spsm = static_cast<uint8_t>(c.spsm);
            command.bitbltbuf.dbp = c.dbp;
            command.bitbltbuf.dbw = static_cast<uint8_t>(c.dbw);
            command.bitbltbuf.dpsm = static_cast<uint8_t>(c.dpsm);
            command.trxpos.ssax = static_cast<uint16_t>(c.sx);
            command.trxpos.ssay = static_cast<uint16_t>(c.sy);
            command.trxpos.dsax = static_cast<uint16_t>(c.dx);
            command.trxpos.dsay = static_cast<uint16_t>(c.dy);
            command.trxpos.dir = static_cast<uint8_t>(c.dir);
            command.trxreg.rrw = static_cast<uint16_t>(c.w);
            command.trxreg.rrh = static_cast<uint16_t>(c.h);
            command.direction = 2; // local -> local
            cpu.BeginTransfer(command);
            same = gpu.localToLocal(c.sbp, c.sbw, c.spsm, c.sx, c.sy, c.dbp, c.dbw, c.dpsm, c.dx, c.dy, c.w, c.h,
                                    c.dir, overlap);
            char what[64];
            std::snprintf(what, sizeof(what), "copy psm 0x%02x dir %u%s", c.spsm, c.dir, overlap ? " overlap" : "");
            if (!same)
            {
                firstFailure = std::string(what) + ": " + gpu.error();
                break;
            }
            ++operations;
            same = compareVram(what);
        }

        // 3. CLUT loads: 32- and 16-bit palettes, CSM1 and CSM2, 4- and 8-bit.
        struct ClutCase
        {
            uint32_t cpsm, cbp, csm, csa, psm, cbw, cou, cov;
        };
        const ClutCase cluts[] = {
            {0x00, 0, 0, 0, 0x13, 0, 0, 0},   // CT32, T8, CSM1
            {0x00, 0, 0, 3, 0x14, 0, 0, 0},   // CT32, T4, CSA 3
            {0x02, 1024, 0, 17, 0x14, 0, 0, 0}, // CT16, T4, CSA 17
            {0x02, 1024, 0, 0, 0x13, 0, 0, 0},  // CT16, T8
            {0x0A, 2048, 1, 0, 0x14, 4, 1, 3},  // CT16S, CSM2
        };
        uint32_t slot = 1;
        for (const ClutCase &c : cluts)
        {
            if (!same)
                break;
            GSTex0Reg tex0;
            tex0.psm = static_cast<uint8_t>(c.psm);
            tex0.cbp = c.cbp;
            tex0.cpsm = static_cast<uint8_t>(c.cpsm);
            tex0.csm = static_cast<uint8_t>(c.csm);
            tex0.csa = static_cast<uint8_t>(c.csa);
            tex0.cld = 1; // load now
            GSTexClutReg texclut;
            texclut.cbw = static_cast<uint8_t>(c.cbw);
            texclut.cou = static_cast<uint8_t>(c.cou);
            texclut.cov = static_cast<uint16_t>(c.cov);
            cpu.LoadClut(tex0, texclut);
            // The GPU pool starts each slot empty, the CPU table carries the
            // previous palette: load the previous case's palette first too.
            const bool fourBit = c.psm == 0x14u || c.psm == 0x24u || c.psm == 0x2Cu;
            same = gpu.clutLoad(c.cpsm, c.cbp, c.csm, c.csa, c.cbw, c.cou, c.cov, fourBit, slot);
            std::vector<uint32_t> table;
            same = same && gpu.readClut(slot, table);
            char what[64];
            std::snprintf(what, sizeof(what), "clut cpsm 0x%02x csm %u csa %u", c.cpsm, c.csm, c.csa);
            if (!same)
            {
                firstFailure = std::string(what) + ": " + gpu.error();
                break;
            }
            ++operations;
            // Compare the entries this load wrote (the rest of a GPU slot is
            // zero, the CPU table keeps older palettes there).
            const auto &cpuTable = cpu.clutTable();
            const bool sixteen = c.cpsm == 0x02u || c.cpsm == 0x0Au;
            const uint32_t count = fourBit ? 16u : 256u;
            const uint32_t base = (c.csa & (sixteen ? 0x1Fu : 0x0Fu)) << 4;
            for (uint32_t e = 0; e < count && same; ++e)
            {
                const uint32_t index = ((c.csm == 0u && !sixteen && !fourBit) ? e : base + e) & (sixteen ? 0x1FFu : 0xFFu);
                for (uint32_t half = 0; half < (sixteen ? 1u : 2u) && same; ++half)
                {
                    const uint32_t i = index + half * 256u;
                    if ((table[i] & 0xFFFFu) != cpuTable[i])
                    {
                        char text[64];
                        std::snprintf(text, sizeof(text), ": entry %u is %04x, CPU %04x", i, table[i], cpuTable[i]);
                        firstFailure = std::string(what) + text;
                        same = false;
                    }
                }
            }
            ++slot;
        }

        std::cerr << "[vk] memory: " << operations << " transfers and CLUT loads "
                  << (same ? "match the CPU renderer" : "DIFFER: " + firstFailure) << std::endl;
        return same;
    }
}

#endif
