#include "runtime/gs/vk/vk_context.h"
#include "runtime/gs/vk/vk_gs.h"

#include <cstdlib>
#include <cstring>
#include <iostream>
#include <vector>

namespace gsvk
{
#if !defined(PS2X_HAS_VULKAN)
    bool compiledIn() { return false; }

    bool selfTest()
    {
        std::cerr << "[vk] not built into this runner (PS2X_VULKAN=OFF)" << std::endl;
        return false;
    }
#else
    bool compiledIn() { return true; }

    namespace
    {
        struct ShaderBlob
        {
            const char *program;
            const char *stage;
            const uint32_t *words;
            size_t count;
        };
        struct LooseUniform
        {
            const char *program;
            const char *stage;
            const char *member;
            uint32_t offset;
            uint32_t blockBytes;
        };
#include "vk_shaders.inc"
    }

    bool findShader(const char *program, const char *stage, const uint32_t *&words, size_t &count)
    {
        for (const ShaderBlob &blob : kShaderBlobs)
            if (std::strcmp(blob.program, program) == 0 && std::strcmp(blob.stage, stage) == 0)
            {
                words = blob.words;
                count = blob.count;
                return true;
            }
        return false;
    }

    bool findLooseUniform(const char *program, const char *member, uint32_t &offset, uint32_t &blockBytes)
    {
        for (const LooseUniform &u : kLooseUniforms)
            if (std::strcmp(u.program, program) == 0 && std::strcmp(u.member, member) == 0)
            {
                offset = u.offset;
                blockBytes = u.blockBytes;
                return true;
            }
        return false;
    }

    uint32_t loadAllShaders(Context &vk, std::string &failed)
    {
        uint32_t loaded = 0;
        for (const ShaderBlob &blob : kShaderBlobs)
        {
            VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            info.codeSize = blob.count * sizeof(uint32_t);
            info.pCode = blob.words;
            VkShaderModule module = VK_NULL_HANDLE;
            if (vkCreateShaderModule(vk.device(), &info, nullptr, &module) == VK_SUCCESS)
            {
                ++loaded;
                vkDestroyShaderModule(vk.device(), module, nullptr);
            }
            else
            {
                failed += std::string(failed.empty() ? "" : ", ") + blob.program + "." + blob.stage;
            }
        }
        return loaded;
    }

    namespace
    {
        // The renderer needs timeline semaphores and synchronization2 (core
        // in 1.3); 1.2 devices are accepted when they expose them.
        constexpr uint32_t kMinApi = VK_API_VERSION_1_2;

        VKAPI_ATTR VkBool32 VKAPI_CALL onValidation(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                                                     VkDebugUtilsMessageTypeFlagsEXT,
                                                     const VkDebugUtilsMessengerCallbackDataEXT *data, void *)
        {
            if (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT && data && data->pMessage)
                std::cerr << "[vk:validation] " << data->pMessage << std::endl;
            return VK_FALSE;
        }

        bool layerAvailable(const char *name)
        {
            uint32_t count = 0;
            vkEnumerateInstanceLayerProperties(&count, nullptr);
            std::vector<VkLayerProperties> layers(count);
            vkEnumerateInstanceLayerProperties(&count, layers.data());
            for (const VkLayerProperties &layer : layers)
                if (std::strcmp(layer.layerName, name) == 0)
                    return true;
            return false;
        }

        // Discrete GPU first, then integrated, then anything; PS2X_VK_DEVICE=<n>
        // picks by index (as listed in the log) for multi-GPU machines.
        int deviceRank(const VkPhysicalDeviceProperties &p)
        {
            switch (p.deviceType)
            {
            case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:
                return 3;
            case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU:
                return 2;
            case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:
                return 1;
            default:
                return 0; // CPU (llvmpipe/lavapipe) last
            }
        }
    }

    std::unique_ptr<Context> Context::create(std::string &error)
    {
        std::unique_ptr<Context> context(new Context());
        if (!context->init(error))
            return nullptr;
        return context;
    }

    bool Context::init(std::string &error)
    {
        if (volkInitialize() != VK_SUCCESS)
        {
            error = "no Vulkan loader on this system";
            return false;
        }
        const uint32_t loaderVersion = volkGetInstanceVersion();
        if (loaderVersion < kMinApi)
        {
            error = "the Vulkan loader is older than 1.2";
            return false;
        }

        const bool validation = std::getenv("PS2X_VK_VALIDATION") != nullptr &&
                                layerAvailable("VK_LAYER_KHRONOS_validation");
        std::vector<const char *> layers, extensions;
        if (validation)
        {
            layers.push_back("VK_LAYER_KHRONOS_validation");
            extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        }

        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.pApplicationName = "PS2Recomp";
        app.pEngineName = "PS2Recomp GS";
        app.apiVersion = loaderVersion >= VK_API_VERSION_1_3 ? VK_API_VERSION_1_3 : VK_API_VERSION_1_2;
        VkInstanceCreateInfo instanceInfo{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        instanceInfo.pApplicationInfo = &app;
        instanceInfo.enabledLayerCount = static_cast<uint32_t>(layers.size());
        instanceInfo.ppEnabledLayerNames = layers.data();
        instanceInfo.enabledExtensionCount = static_cast<uint32_t>(extensions.size());
        instanceInfo.ppEnabledExtensionNames = extensions.data();
        if (vkCreateInstance(&instanceInfo, nullptr, &m_instance) != VK_SUCCESS)
        {
            error = "vkCreateInstance failed";
            return false;
        }
        volkLoadInstance(m_instance);

        if (validation)
        {
            VkDebugUtilsMessengerCreateInfoEXT info{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
            info.messageSeverity =
                VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
            info.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                               VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
            info.pfnUserCallback = onValidation;
            vkCreateDebugUtilsMessengerEXT(m_instance, &info, nullptr, &m_messenger);
        }

        uint32_t count = 0;
        vkEnumeratePhysicalDevices(m_instance, &count, nullptr);
        std::vector<VkPhysicalDevice> devices(count);
        vkEnumeratePhysicalDevices(m_instance, &count, devices.data());
        if (devices.empty())
        {
            error = "no Vulkan device";
            return false;
        }

        int forced = -1;
        if (const char *env = std::getenv("PS2X_VK_DEVICE"))
            forced = std::atoi(env);
        int bestRank = -1;
        for (uint32_t i = 0; i < count; ++i)
        {
            VkPhysicalDeviceProperties props{};
            vkGetPhysicalDeviceProperties(devices[i], &props);

            VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
            VkPhysicalDeviceSynchronization2Features sync2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES};
            VkPhysicalDeviceDynamicRenderingFeatures dynamicRendering{
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES};
            sync2.pNext = &dynamicRendering;
            f12.pNext = &sync2;
            VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
            features.pNext = &f12;
            vkGetPhysicalDeviceFeatures2(devices[i], &features);

            uint32_t familyCount = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &familyCount, nullptr);
            std::vector<VkQueueFamilyProperties> families(familyCount);
            vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &familyCount, families.data());
            int family = -1;
            for (uint32_t q = 0; q < familyCount && family < 0; ++q)
                if ((families[q].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) ==
                    (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT))
                    family = static_cast<int>(q);

            // The draw program blends with a second fragment output (dual
            // source), and passes render without render pass objects.
            const bool usable = props.apiVersion >= kMinApi && f12.timelineSemaphore && sync2.synchronization2 &&
                                dynamicRendering.dynamicRendering && features.features.dualSrcBlend && family >= 0;
            std::cerr << "[vk] device " << i << ": " << props.deviceName << " (Vulkan "
                      << VK_API_VERSION_MAJOR(props.apiVersion) << "." << VK_API_VERSION_MINOR(props.apiVersion)
                      << ")" << (usable ? "" : " - not usable (needs 1.2, timeline semaphores, synchronization2, dynamic rendering, dual-source blending)")
                      << std::endl;
            if (!usable)
                continue;
            const int rank = (forced == static_cast<int>(i)) ? 100 : deviceRank(props);
            if (rank > bestRank)
            {
                bestRank = rank;
                m_physical = devices[i];
                m_queueFamily = static_cast<uint32_t>(family);
                m_deviceName = props.deviceName;
                m_apiVersion = props.apiVersion;
            }
        }
        if (m_physical == VK_NULL_HANDLE)
        {
            error = "no usable Vulkan device";
            return false;
        }
        vkGetPhysicalDeviceMemoryProperties(m_physical, &m_memory);

        const float priority = 1.0f;
        VkDeviceQueueCreateInfo queueInfo{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        queueInfo.queueFamilyIndex = m_queueFamily;
        queueInfo.queueCount = 1;
        queueInfo.pQueuePriorities = &priority;

        VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
        f12.timelineSemaphore = VK_TRUE;
        VkPhysicalDeviceSynchronization2Features sync2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES};
        sync2.synchronization2 = VK_TRUE;
        VkPhysicalDeviceDynamicRenderingFeatures dynamicRendering{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES};
        dynamicRendering.dynamicRendering = VK_TRUE;
        sync2.pNext = &dynamicRendering;
        f12.pNext = &sync2;
        VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        features.pNext = &f12;
        // 64-bit floats: loadDepth and resolve convert 32-bit GS depth exactly
        // through doubles. Enabled where the device has them; devices without
        // (some integrated GPUs) will need a float path for those two.
        {
            VkPhysicalDeviceFeatures supported{};
            vkGetPhysicalDeviceFeatures(m_physical, &supported);
            m_float64 = supported.shaderFloat64 == VK_TRUE;
            features.features.shaderFloat64 = supported.shaderFloat64;
            features.features.dualSrcBlend = VK_TRUE;
            // The shared VRAM declaration is writable (the transfer programs
            // write it), so the fragment programs that only read it still
            // need this.
            features.features.fragmentStoresAndAtomics = supported.fragmentStoresAndAtomics;
            // Texture packs ship DDS files in BC1/2/3/7; anisotropic filtering
            // keeps them sharp at grazing angles (as the GL renderer).
            features.features.textureCompressionBC = supported.textureCompressionBC;
            features.features.samplerAnisotropy = supported.samplerAnisotropy;
            m_bc = supported.textureCompressionBC == VK_TRUE;
            if (supported.samplerAnisotropy == VK_TRUE)
            {
                VkPhysicalDeviceProperties props{};
                vkGetPhysicalDeviceProperties(m_physical, &props);
                m_maxAnisotropy = props.limits.maxSamplerAnisotropy;
            }
        }

        // synchronization2 is core in 1.3; on a 1.2 device it is the extension.
        std::vector<const char *> deviceExtensions;
        if (m_apiVersion < VK_API_VERSION_1_3)
        {
            deviceExtensions.push_back(VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME);
            deviceExtensions.push_back(VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME);
        }

        {
#if defined(_WIN32)
            const char *name = "VK_KHR_external_memory_win32";
#else
            const char *name = "VK_KHR_external_memory_fd";
#endif
            uint32_t extensionCount = 0;
            vkEnumerateDeviceExtensionProperties(m_physical, nullptr, &extensionCount, nullptr);
            std::vector<VkExtensionProperties> available(extensionCount);
            vkEnumerateDeviceExtensionProperties(m_physical, nullptr, &extensionCount, available.data());
            for (const VkExtensionProperties &extension : available)
                m_externalMemory = m_externalMemory || std::strcmp(extension.extensionName, name) == 0;
            if (m_externalMemory)
                deviceExtensions.push_back(name);
        }

        VkDeviceCreateInfo deviceInfo{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        deviceInfo.pNext = &features;
        deviceInfo.queueCreateInfoCount = 1;
        deviceInfo.pQueueCreateInfos = &queueInfo;
        deviceInfo.enabledExtensionCount = static_cast<uint32_t>(deviceExtensions.size());
        deviceInfo.ppEnabledExtensionNames = deviceExtensions.data();
        if (vkCreateDevice(m_physical, &deviceInfo, nullptr, &m_device) != VK_SUCCESS)
        {
            error = "vkCreateDevice failed";
            return false;
        }
        volkLoadDevice(m_device);
        // On a 1.2 device synchronization2 is the KHR extension: same function,
        // other name.
        if (vkCmdPipelineBarrier2 == nullptr)
            vkCmdPipelineBarrier2 = vkCmdPipelineBarrier2KHR;
        if (vkCmdWriteTimestamp2 == nullptr)
            vkCmdWriteTimestamp2 = vkCmdWriteTimestamp2KHR;
        if (vkCmdBeginRendering == nullptr)
        {
            vkCmdBeginRendering = vkCmdBeginRenderingKHR;
            vkCmdEndRendering = vkCmdEndRenderingKHR;
        }
        if (vkCmdPipelineBarrier2 == nullptr || vkCmdBeginRendering == nullptr)
        {
            error = "synchronization2 or dynamic rendering functions missing";
            return false;
        }
        vkGetDeviceQueue(m_device, m_queueFamily, 0, &m_queue);

        VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        poolInfo.queueFamilyIndex = m_queueFamily;
        if (vkCreateCommandPool(m_device, &poolInfo, nullptr, &m_pool) != VK_SUCCESS)
        {
            error = "vkCreateCommandPool failed";
            return false;
        }

        VkSemaphoreTypeCreateInfo timelineType{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
        timelineType.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        VkSemaphoreCreateInfo semaphoreInfo{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        semaphoreInfo.pNext = &timelineType;
        if (vkCreateSemaphore(m_device, &semaphoreInfo, nullptr, &m_timeline) != VK_SUCCESS)
        {
            error = "timeline semaphore creation failed";
            return false;
        }
        return true;
    }

    Context::~Context()
    {
        if (m_device != VK_NULL_HANDLE)
        {
            vkDeviceWaitIdle(m_device);
            if (m_timeline != VK_NULL_HANDLE)
                vkDestroySemaphore(m_device, m_timeline, nullptr);
            if (m_pool != VK_NULL_HANDLE)
                vkDestroyCommandPool(m_device, m_pool, nullptr);
            vkDestroyDevice(m_device, nullptr);
        }
        if (m_messenger != VK_NULL_HANDLE)
            vkDestroyDebugUtilsMessengerEXT(m_instance, m_messenger, nullptr);
        if (m_instance != VK_NULL_HANDLE)
            vkDestroyInstance(m_instance, nullptr);
    }

    uint32_t Context::findMemoryType(uint32_t typeBits, VkMemoryPropertyFlags properties) const
    {
        for (uint32_t i = 0; i < m_memory.memoryTypeCount; ++i)
            if ((typeBits & (1u << i)) && (m_memory.memoryTypes[i].propertyFlags & properties) == properties)
                return i;
        return UINT32_MAX;
    }

    VkCommandBuffer Context::beginOneShot()
    {
        VkCommandBufferAllocateInfo info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        info.commandPool = m_pool;
        info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        info.commandBufferCount = 1;
        VkCommandBuffer commands = VK_NULL_HANDLE;
        if (vkAllocateCommandBuffers(m_device, &info, &commands) != VK_SUCCESS)
            return VK_NULL_HANDLE;
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(commands, &begin);
        return commands;
    }

    bool Context::submitAndWait(VkCommandBuffer commands)
    {
        vkEndCommandBuffer(commands);
        const uint64_t signal = ++m_timelineValue;
        VkTimelineSemaphoreSubmitInfo timeline{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
        timeline.signalSemaphoreValueCount = 1;
        timeline.pSignalSemaphoreValues = &signal;
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.pNext = &timeline;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &commands;
        submit.signalSemaphoreCount = 1;
        submit.pSignalSemaphores = &m_timeline;
        bool ok = vkQueueSubmit(m_queue, 1, &submit, VK_NULL_HANDLE) == VK_SUCCESS;
        if (ok)
        {
            VkSemaphoreWaitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
            wait.semaphoreCount = 1;
            wait.pSemaphores = &m_timeline;
            wait.pValues = &signal;
            ok = vkWaitSemaphores(m_device, &wait, 5'000'000'000ull) == VK_SUCCESS;
        }
        vkFreeCommandBuffers(m_device, m_pool, 1, &commands);
        return ok;
    }

    uint64_t Context::submit(VkCommandBuffer commands)
    {
        vkEndCommandBuffer(commands);
        const uint64_t signal = ++m_timelineValue;
        VkTimelineSemaphoreSubmitInfo timeline{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
        timeline.signalSemaphoreValueCount = 1;
        timeline.pSignalSemaphoreValues = &signal;
        VkSubmitInfo submitInfo{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submitInfo.pNext = &timeline;
        submitInfo.commandBufferCount = 1;
        submitInfo.pCommandBuffers = &commands;
        submitInfo.signalSemaphoreCount = 1;
        submitInfo.pSignalSemaphores = &m_timeline;
        return vkQueueSubmit(m_queue, 1, &submitInfo, VK_NULL_HANDLE) == VK_SUCCESS ? signal : 0u;
    }

    bool Context::waitFor(uint64_t value)
    {
        VkSemaphoreWaitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
        wait.semaphoreCount = 1;
        wait.pSemaphores = &m_timeline;
        wait.pValues = &value;
        return vkWaitSemaphores(m_device, &wait, 5'000'000'000ull) == VK_SUCCESS;
    }

    bool Context::finished(uint64_t value) const
    {
        uint64_t now = 0;
        return vkGetSemaphoreCounterValue(m_device, m_timeline, &now) == VK_SUCCESS && now >= value;
    }

    void Context::freeCommands(VkCommandBuffer commands)
    {
        vkFreeCommandBuffers(m_device, m_pool, 1, &commands);
    }

    bool selfTest()
    {
        std::string error;
        std::unique_ptr<Context> vk = Context::create(error);
        if (!vk)
        {
            std::cerr << "[vk] unavailable: " << error << std::endl;
            return false;
        }
        VkDevice device = vk->device();
        constexpr uint32_t kSize = 64;
        constexpr VkDeviceSize kBytes = kSize * kSize * 4;

        // An off-screen colour target, as the renderer's frame buffers will be.
        VkImageCreateInfo imageInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        imageInfo.imageType = VK_IMAGE_TYPE_2D;
        imageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
        imageInfo.extent = {kSize, kSize, 1};
        imageInfo.mipLevels = 1;
        imageInfo.arrayLayers = 1;
        imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        imageInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                          VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory imageMemory = VK_NULL_HANDLE;
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory bufferMemory = VK_NULL_HANDLE;
        bool ok = vkCreateImage(device, &imageInfo, nullptr, &image) == VK_SUCCESS;
        if (ok)
        {
            VkMemoryRequirements req{};
            vkGetImageMemoryRequirements(device, image, &req);
            VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            alloc.allocationSize = req.size;
            alloc.memoryTypeIndex = vk->findMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            ok = alloc.memoryTypeIndex != UINT32_MAX && vkAllocateMemory(device, &alloc, nullptr, &imageMemory) == VK_SUCCESS &&
                 vkBindImageMemory(device, image, imageMemory, 0) == VK_SUCCESS;
        }
        // The readback buffer (host-visible), as the first present path uses.
        if (ok)
        {
            VkBufferCreateInfo bufferInfo{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            bufferInfo.size = kBytes;
            bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            ok = vkCreateBuffer(device, &bufferInfo, nullptr, &buffer) == VK_SUCCESS;
        }
        if (ok)
        {
            VkMemoryRequirements req{};
            vkGetBufferMemoryRequirements(device, buffer, &req);
            VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            alloc.allocationSize = req.size;
            alloc.memoryTypeIndex = vk->findMemoryType(
                req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            ok = alloc.memoryTypeIndex != UINT32_MAX && vkAllocateMemory(device, &alloc, nullptr, &bufferMemory) == VK_SUCCESS &&
                 vkBindBufferMemory(device, buffer, bufferMemory, 0) == VK_SUCCESS;
        }

        // Clear to a known colour on the GPU, then copy it to the buffer.
        const VkClearColorValue colour{{0.25f, 0.5f, 0.75f, 1.0f}};
        VkCommandBuffer commands = ok ? vk->beginOneShot() : VK_NULL_HANDLE;
        ok = ok && commands != VK_NULL_HANDLE;
        if (ok)
        {
            const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            auto barrier = [&](VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 srcStage,
                               VkAccessFlags2 srcAccess, VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess)
            {
                VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
                b.srcStageMask = srcStage;
                b.srcAccessMask = srcAccess;
                b.dstStageMask = dstStage;
                b.dstAccessMask = dstAccess;
                b.oldLayout = from;
                b.newLayout = to;
                b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                b.image = image;
                b.subresourceRange = range;
                VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
                dep.imageMemoryBarrierCount = 1;
                dep.pImageMemoryBarriers = &b;
                vkCmdPipelineBarrier2(commands, &dep);
            };
            barrier(VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, 0,
                    VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            vkCmdClearColorImage(commands, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &colour, 1, &range);
            barrier(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COPY_BIT,
                    VK_ACCESS_2_TRANSFER_READ_BIT);
            VkBufferImageCopy region{};
            region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.imageExtent = {kSize, kSize, 1};
            vkCmdCopyImageToBuffer(commands, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &region);
            ok = vk->submitAndWait(commands);
        }

        uint32_t wrong = 0;
        if (ok)
        {
            void *mapped = nullptr;
            ok = vkMapMemory(device, bufferMemory, 0, kBytes, 0, &mapped) == VK_SUCCESS;
            if (ok)
            {
                const uint8_t *px = static_cast<const uint8_t *>(mapped);
                for (uint32_t i = 0; i < kSize * kSize; ++i)
                {
                    // 0.25/0.5/0.75 in UNORM8: 64, 128, 191 (+-1 for rounding).
                    const auto near = [](uint8_t v, int want) { return std::abs(static_cast<int>(v) - want) <= 1; };
                    if (!near(px[i * 4 + 0], 64) || !near(px[i * 4 + 1], 128) || !near(px[i * 4 + 2], 191) ||
                        px[i * 4 + 3] != 255)
                        ++wrong;
                }
                vkUnmapMemory(device, bufferMemory);
            }
        }

        if (buffer != VK_NULL_HANDLE)
            vkDestroyBuffer(device, buffer, nullptr);
        if (bufferMemory != VK_NULL_HANDLE)
            vkFreeMemory(device, bufferMemory, nullptr);
        if (image != VK_NULL_HANDLE)
            vkDestroyImage(device, image, nullptr);
        if (imageMemory != VK_NULL_HANDLE)
            vkFreeMemory(device, imageMemory, nullptr);

        // The renderer's programs (tools/gen_vk_shaders.py), as shader modules.
        std::string failedShaders;
        const uint32_t shaders = loadAllShaders(*vk, failedShaders);
        const uint32_t shaderTotal = static_cast<uint32_t>(sizeof(kShaderBlobs) / sizeof(kShaderBlobs[0]));
        std::cerr << "[vk] shader modules: " << shaders << "/" << shaderTotal << " loaded"
                  << (failedShaders.empty() ? "" : " (failed: " + failedShaders + ")") << std::endl;

        // 2.3: GS local memory, the transfer programs and CLUT loads,
        // checked against the CPU renderer.
        const bool memory = memoryTest(*vk);
        // 2.4: the draw program and the target passes, against the CPU renderer.
        const bool drawn = drawTest(*vk);

        const bool passed = ok && wrong == 0 && shaders == shaderTotal && memory && drawn;
        std::cerr << "[vk] " << vk->deviceName() << " (Vulkan " << VK_API_VERSION_MAJOR(vk->apiVersion()) << "."
                  << VK_API_VERSION_MINOR(vk->apiVersion()) << "." << VK_API_VERSION_PATCH(vk->apiVersion())
                  << "): off-screen clear and readback "
                  << (passed ? "passed" : (ok ? "gave wrong pixels" : "failed")) << std::endl;
        return passed;
    }
#endif
}
