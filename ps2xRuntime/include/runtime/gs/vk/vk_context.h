#pragma once

// Vulkan device for the GS renderer (docs/vulkan-renderer-plan.md, step 2).
// Off-screen: no surface and no swapchain - the host window stays OpenGL and
// is handed finished frames. Vulkan is loaded at run time (volk), so a machine
// without a Vulkan driver still starts and keeps the OpenGL renderer.

#include <cstdint>
#include <memory>
#include <string>

#if defined(PS2X_HAS_VULKAN)
#include <volk.h>
#endif

namespace gsvk
{
#if defined(PS2X_HAS_VULKAN)
    class Context
    {
    public:
        // Null (with the reason in `error`) when Vulkan cannot be used here.
        static std::unique_ptr<Context> create(std::string &error);
        ~Context();
        Context(const Context &) = delete;
        Context &operator=(const Context &) = delete;

        VkInstance instance() const { return m_instance; }
        VkPhysicalDevice physicalDevice() const { return m_physical; }
        VkDevice device() const { return m_device; }
        VkQueue queue() const { return m_queue; }
        uint32_t queueFamily() const { return m_queueFamily; }
        const std::string &deviceName() const { return m_deviceName; }
        uint32_t apiVersion() const { return m_apiVersion; }
        // shaderFloat64 enabled (the depth programs use doubles).
        bool float64() const { return m_float64; }
        // Texture packs: BCn images uploaded as they are, anisotropic filtering.
        bool bcTextures() const { return m_bc; }
        float maxAnisotropy() const { return m_maxAnisotropy; }

        // Memory can be handed to OpenGL (vk_share.h).
        bool externalMemory() const { return m_externalMemory; }

        // Memory type with the given bits and properties; UINT32_MAX if none.
        uint32_t findMemoryType(uint32_t typeBits, VkMemoryPropertyFlags properties) const;

        // One-shot work for setup and tests: record into the returned buffer,
        // then submitAndWait runs it and waits (timeline semaphore).
        VkCommandBuffer beginOneShot();
        bool submitAndWait(VkCommandBuffer commands);
        // Submits without waiting: 0 on failure, else the value waitFor
        // takes. The caller frees the buffer (freeCommands) once it is done.
        uint64_t submit(VkCommandBuffer commands);
        bool waitFor(uint64_t value);
        bool finished(uint64_t value) const;
        void freeCommands(VkCommandBuffer commands);

    private:
        Context() = default;
        bool init(std::string &error);

        VkInstance m_instance = VK_NULL_HANDLE;
        VkDebugUtilsMessengerEXT m_messenger = VK_NULL_HANDLE;
        VkPhysicalDevice m_physical = VK_NULL_HANDLE;
        VkDevice m_device = VK_NULL_HANDLE;
        VkQueue m_queue = VK_NULL_HANDLE;
        uint32_t m_queueFamily = 0;
        VkCommandPool m_pool = VK_NULL_HANDLE;
        VkSemaphore m_timeline = VK_NULL_HANDLE;
        uint64_t m_timelineValue = 0;
        VkPhysicalDeviceMemoryProperties m_memory{};
        std::string m_deviceName;
        uint32_t m_apiVersion = 0;
        bool m_float64 = false;
        bool m_bc = false;
        bool m_externalMemory = false;
        float m_maxAnisotropy = 0.0f; // 0: not enabled
    };

    // Creates (and frees) a shader module for every program stage of
    // vk_shaders.inc; returns how many the driver accepted, naming the others.
    uint32_t loadAllShaders(Context &vk, std::string &failed);

    // The renderer's SPIR-V (vk_shaders.inc, from tools/gen_vk_shaders.py):
    // a program stage ("vert", "frag", "comp") by program name, and a loose
    // GL uniform's byte offset in the LooseUniforms block (binding 7).
    bool findShader(const char *program, const char *stage, const uint32_t *&words, size_t &count);
    bool findLooseUniform(const char *program, const char *member, uint32_t &offset, uint32_t &blockBytes);
#endif

    // Whether this build has the Vulkan renderer code at all.
    bool compiledIn();

    // Creates a context, clears an off-screen image on the GPU, copies it back
    // and checks the pixels. Prints one "[vk] ..." line with the result.
    // PS2X_VK_PROBE=1 runs it at startup; tools can call it directly.
    bool selfTest();
}
