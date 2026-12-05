#pragma once

// GS local memory on the Vulkan device (docs/vulkan-renderer-plan.md, 2.3):
// the 4 MB VRAM, the swizzle tables and the CLUT pool as storage buffers, and
// the transfer programs that write them (hostToLocal, localToLocal,
// clutLoad) - the same shaders, bindings and uniforms as the OpenGL renderer.
//
// Each operation records, submits and waits. That is right for checking the
// results against the CPU renderer; the renderer proper will batch them into
// its frame's command buffer.

#if defined(PS2X_HAS_VULKAN)

#include "runtime/gs/vk/vk_context.h"

#include <cstdint>
#include <string>
#include <vector>

namespace gsvk
{
    class GsMemory
    {
    public:
        // Palettes in the pool: slot s holds 512 entries from s * 512.
        static constexpr uint32_t kClutSlots = 64;

        explicit GsMemory(Context &vk);
        ~GsMemory();
        GsMemory(const GsMemory &) = delete;
        GsMemory &operator=(const GsMemory &) = delete;

        bool ok() const { return m_ok; }
        // The storage buffers, for the draw passes (bindings 8, 9, 10).
        VkBuffer vram() const { return m_vram.buffer; }
        VkBuffer swizzle() const { return m_swizzle.buffer; }
        VkBuffer clutPool() const { return m_clut.buffer; }
        const std::string &error() const { return m_error; }

        // Whole-memory access, for setup and checks.
        bool writeAll(const uint8_t *data);
        bool readAll(std::vector<uint8_t> &out);
        bool readClut(uint32_t slot, std::vector<uint32_t> &out);

        // Host -> local: `pixels` pixels of the transfer from pixel `first`
        // (the GS stream may arrive in pieces), as the GL renderer dispatches.
        bool hostToLocal(uint32_t dbp, uint32_t dbw, uint32_t dpsm, uint32_t dsax, uint32_t dsay, uint32_t rrw,
                         uint32_t first, uint32_t pixels, const uint8_t *data, size_t bytes);
        // Local -> local; `overlap` copies in order on one thread.
        bool localToLocal(uint32_t sbp, uint32_t sbw, uint32_t spsm, uint32_t ssax, uint32_t ssay, uint32_t dbp,
                          uint32_t dbw, uint32_t dpsm, uint32_t dsax, uint32_t dsay, uint32_t rrw, uint32_t rrh,
                          uint32_t dir, bool overlap);
        // CLUT load into pool slot `slot`.
        bool clutLoad(uint32_t cpsm, uint32_t cbp, uint32_t csm, uint32_t csa, uint32_t cbw, uint32_t cou,
                      uint32_t cov, bool fourBit, uint32_t slot);

    private:
        struct Buffer
        {
            VkBuffer buffer = VK_NULL_HANDLE;
            VkDeviceMemory memory = VK_NULL_HANDLE;
            void *mapped = nullptr;
            VkDeviceSize size = 0;
        };
        struct Program
        {
            VkPipeline pipeline = VK_NULL_HANDLE;
            const char *name = nullptr;
            uint32_t uniformBytes = 0;
        };

        bool makeBuffer(Buffer &b, VkDeviceSize size, VkBufferUsageFlags usage, bool hostVisible);
        void freeBuffer(Buffer &b);
        bool makeProgram(Program &p, const char *name);
        // Writes a LooseUniforms member by name (offsets from vk_shaders.inc).
        bool setUniform(const Program &p, const char *member, const void *value, size_t bytes);
        bool dispatch(const Program &p, uint32_t groups, bool hostStaging);
        bool copyBuffer(VkBuffer from, VkBuffer to, VkDeviceSize bytes, VkDeviceSize fromOffset = 0,
                        VkDeviceSize toOffset = 0);
        bool fail(const std::string &why);

        Context &m_vk;
        bool m_ok = false;
        std::string m_error;

        Buffer m_vram, m_swizzle, m_clut, m_staging, m_hostIo, m_uniforms;
        VkDescriptorSetLayout m_setLayout = VK_NULL_HANDLE;
        VkPipelineLayout m_pipelineLayout = VK_NULL_HANDLE;
        VkDescriptorPool m_pool = VK_NULL_HANDLE;
        VkDescriptorSet m_set = VK_NULL_HANDLE;
        Program m_hostToLocal, m_localToLocal, m_clutLoad;
    };

    // Runs host->local uploads in every pixel format, local->local copies
    // (plain, mirrored and overlapping) and CLUT loads on both the Vulkan
    // memory and the CPU renderer, then compares VRAM and palettes byte for
    // byte. One "[vk] memory: ..." line; true when everything matches.
    bool memoryTest(Context &vk);
}

#endif
