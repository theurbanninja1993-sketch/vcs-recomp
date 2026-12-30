#include "runtime/gs/vk/vk_share.h"

#if defined(PS2X_HAS_VULKAN)
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <vulkan/vulkan_win32.h>
#endif
#include "runtime/gs/gpu/gl_context.h"

#include <algorithm>
#include <cstring>
#include <iostream>

namespace gsvk
{
    namespace
    {
#if defined(_WIN32)
        constexpr VkExternalMemoryHandleTypeFlagBits kHandle = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
        constexpr const char *kGlExtension = "GL_EXT_memory_object_win32";
#else
        constexpr VkExternalMemoryHandleTypeFlagBits kHandle = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
        constexpr const char *kGlExtension = "GL_EXT_memory_object_fd";
#endif
        constexpr VkImageUsageFlags kUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        // GL_EXT_memory_object's names (glcorearb.h has none of them).
        constexpr GLenum kDedicatedMemoryObject = 0x9581, kHandleTypeOpaqueFd = 0x9586, kHandleTypeOpaqueWin32 = 0x9587,
                         kNumDeviceUuids = 0x9596, kDeviceUuid = 0x9597;
    }

    struct GlShare::Functions
    {
        PFNGLGETSTRINGIPROC getStringi = nullptr;
        PFNGLGETTEXTURESUBIMAGEPROC getTextureSubImage = nullptr;
        void(APIENTRY *createMemoryObjects)(GLsizei, GLuint *) = nullptr;
        void(APIENTRY *deleteMemoryObjects)(GLsizei, const GLuint *) = nullptr;
        void(APIENTRY *memoryObjectParameteriv)(GLuint, GLenum, const GLint *) = nullptr;
        void(APIENTRY *textureStorageMem2D)(GLuint, GLsizei, GLenum, GLsizei, GLsizei, GLuint, GLuint64) = nullptr;
        void(APIENTRY *getUnsignedBytei)(GLenum, GLuint, GLubyte *) = nullptr;
#if defined(_WIN32)
        void(APIENTRY *importMemory)(GLuint, GLuint64, GLenum, void *) = nullptr;
        PFN_vkGetMemoryWin32HandleKHR exportMemory = nullptr;
#else
        void(APIENTRY *importMemory)(GLuint, GLuint64, GLenum, GLint) = nullptr;
        PFN_vkGetMemoryFdKHR exportMemory = nullptr;
#endif
    };

    GlShare::GlShare(Context &vk, VkFormat format) : m_vk(vk), m_format(format) {}

    std::unique_ptr<GlShare> GlShare::create(Context &vk, VkFormat format, int how, std::string &error)
    {
        if (!vk.externalMemory())
        {
            error = "the Vulkan driver shares no memory";
            return nullptr;
        }
        if (gsgpu::g_hostSharedGlContext.load(std::memory_order_relaxed) == 0u)
        {
            error = "no window";
            return nullptr;
        }
        std::unique_ptr<GlShare> share(new GlShare(vk, format));
        share->m_how = how;
        share->m_gl = std::make_unique<gsgpu::GLContext>();
        if (!share->m_gl->create(error))
            return nullptr;
        if (!share->m_gl->sharedWithHost())
        {
            error = "no OpenGL context sharing with the window's";
            return nullptr;
        }
        share->m_functions = std::make_unique<Functions>();
        Functions &f = *share->m_functions;
        const auto load = [](auto &function, const char *name)
        {
            function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(gsgpu::GLContext::function(name));
            return function != nullptr;
        };
        auto &gl = share->m_gl->gl;
        if (!load(f.getStringi, "glGetStringi"))
        {
            error = "no glGetStringi";
            return nullptr;
        }
        bool memoryObject = false, handles = false;
        GLint count = 0;
        gl.glGetIntegerv(GL_NUM_EXTENSIONS, &count);
        for (GLint i = 0; i < count; ++i)
            if (const char *name = reinterpret_cast<const char *>(f.getStringi(GL_EXTENSIONS, static_cast<GLuint>(i))))
            {
                memoryObject = memoryObject || std::strcmp(name, "GL_EXT_memory_object") == 0;
                handles = handles || std::strcmp(name, kGlExtension) == 0;
            }
        if (!memoryObject || !handles)
        {
            error = std::string("the OpenGL driver has no ") + kGlExtension;
            return nullptr;
        }
        if (!load(f.getTextureSubImage, "glGetTextureSubImage") || !load(f.createMemoryObjects, "glCreateMemoryObjectsEXT") ||
            !load(f.deleteMemoryObjects, "glDeleteMemoryObjectsEXT") ||
            !load(f.memoryObjectParameteriv, "glMemoryObjectParameterivEXT") ||
            !load(f.textureStorageMem2D, "glTextureStorageMem2DEXT") ||
            !load(f.getUnsignedBytei, "glGetUnsignedBytei_vEXT") ||
#if defined(_WIN32)
            !load(f.importMemory, "glImportMemoryWin32HandleEXT"))
#else
            !load(f.importMemory, "glImportMemoryFdEXT"))
#endif
        {
            error = "missing OpenGL memory object functions";
            return nullptr;
        }
#if defined(_WIN32)
        f.exportMemory = reinterpret_cast<PFN_vkGetMemoryWin32HandleKHR>(
            vkGetDeviceProcAddr(vk.device(), "vkGetMemoryWin32HandleKHR"));
#else
        f.exportMemory = reinterpret_cast<PFN_vkGetMemoryFdKHR>(vkGetDeviceProcAddr(vk.device(), "vkGetMemoryFdKHR"));
#endif
        if (f.exportMemory == nullptr)
        {
            error = "missing Vulkan memory export function";
            return nullptr;
        }
        // The window's card must be this one: memory cannot be shared otherwise.
        VkPhysicalDeviceIDProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        properties.pNext = &id;
        vkGetPhysicalDeviceProperties2(vk.physicalDevice(), &properties);
        GLint devices = 0;
        gl.glGetIntegerv(kNumDeviceUuids, &devices);
        bool same = false;
        for (GLint i = 0; i < devices && !same; ++i)
        {
            GLubyte uuid[VK_UUID_SIZE] = {};
            f.getUnsignedBytei(kDeviceUuid, static_cast<GLuint>(i), uuid);
            same = std::memcmp(uuid, id.deviceUUID, VK_UUID_SIZE) == 0;
        }
        if (!same)
        {
            error = "the window is on another graphics card";
            return nullptr;
        }
        VkPhysicalDeviceExternalImageFormatInfo external{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO};
        external.handleType = kHandle;
        VkPhysicalDeviceImageFormatInfo2 info{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2};
        info.pNext = &external;
        info.format = format;
        info.type = VK_IMAGE_TYPE_2D;
        info.tiling = VK_IMAGE_TILING_OPTIMAL;
        info.usage = kUsage;
        VkExternalImageFormatProperties externalProperties{VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
        VkImageFormatProperties2 formatProperties{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
        formatProperties.pNext = &externalProperties;
        if (vkGetPhysicalDeviceImageFormatProperties2(vk.physicalDevice(), &info, &formatProperties) != VK_SUCCESS ||
            (externalProperties.externalMemoryProperties.externalMemoryFeatures &
             VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT) == 0u)
        {
            error = "the Vulkan driver does not share this picture format";
            return nullptr;
        }
        while (gl.glGetError() != GL_NO_ERROR)
        {
        }
        return share;
    }

    GlShare::~GlShare()
    {
        if (m_functions)
        {
            for (Picture &picture : m_pictures)
                free(picture);
            for (Retired &retired : m_retired)
                free(retired.picture);
        }
    }

    bool GlShare::make(Picture &picture, uint32_t width, uint32_t height)
    {
        VkDevice device = m_vk.device();
        VkExternalMemoryImageCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
        external.handleTypes = kHandle;
        VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        info.pNext = &external;
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = m_format;
        info.extent = {width, height, 1};
        info.mipLevels = 1;
        info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.tiling = VK_IMAGE_TILING_OPTIMAL;
        info.usage = kUsage;
        info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vkCreateImage(device, &info, nullptr, &picture.image) != VK_SUCCESS)
            return false;
        VkMemoryRequirements req{};
        vkGetImageMemoryRequirements(device, picture.image, &req);
        VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
        dedicated.image = picture.image;
        VkExportMemoryAllocateInfo exported{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO};
        exported.pNext = m_how < 3 ? &dedicated : nullptr;
        exported.handleTypes = kHandle;
        VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        alloc.pNext = &exported;
        alloc.allocationSize = req.size;
        alloc.memoryTypeIndex = m_vk.findMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (alloc.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(device, &alloc, nullptr, &picture.memory) != VK_SUCCESS ||
            vkBindImageMemory(device, picture.image, picture.memory, 0) != VK_SUCCESS)
            return false;

        auto &gl = m_gl->gl;
        Functions &f = *m_functions;
        f.createMemoryObjects(1, &picture.glMemory);
        const GLint yes = GL_TRUE;
        if (m_how < 3)
            f.memoryObjectParameteriv(picture.glMemory, kDedicatedMemoryObject, &yes);
#if defined(_WIN32)
        VkMemoryGetWin32HandleInfoKHR get{VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR};
        get.memory = picture.memory;
        get.handleType = kHandle;
        HANDLE handle = nullptr;
        if (f.exportMemory(device, &get, &handle) != VK_SUCCESS || handle == nullptr)
            return false;
        f.importMemory(picture.glMemory, req.size, kHandleTypeOpaqueWin32, handle);
        // The import does not take it over, and a driver that works through its
        // calls on another thread may not have looked at it yet.
        picture.handle = handle;
#else
        VkMemoryGetFdInfoKHR get{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
        get.memory = picture.memory;
        get.handleType = kHandle;
        int fd = -1;
        if (f.exportMemory(device, &get, &fd) != VK_SUCCESS || fd < 0)
            return false;
        f.importMemory(picture.glMemory, req.size, kHandleTypeOpaqueFd, fd); // the descriptor is OpenGL's now
#endif
        gl.glCreateTextures(GL_TEXTURE_2D, 1, &picture.glTexture);
        f.textureStorageMem2D(picture.glTexture, 1, GL_RGBA8, static_cast<GLsizei>(width), static_cast<GLsizei>(height),
                              picture.glMemory, 0u);
        gl.glTextureParameteri(picture.glTexture, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        gl.glTextureParameteri(picture.glTexture, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        picture.width = width;
        picture.height = height;
        const bool ok = gl.glGetError() == GL_NO_ERROR;
        if (m_how >= 2)
            gl.glFinish();
        else
            gl.glFlush(); // the texture, for the window's context
        return ok;
    }

    void GlShare::free(Picture &picture)
    {
        if (picture.glTexture != 0u)
            m_gl->gl.glDeleteTextures(1, &picture.glTexture);
        if (picture.glMemory != 0u)
            m_functions->deleteMemoryObjects(1, &picture.glMemory);
#if defined(_WIN32)
        if (picture.handle != nullptr)
        {
            m_gl->gl.glFinish();
            CloseHandle(picture.handle);
        }
#endif
        if (picture.image != VK_NULL_HANDLE)
            vkDestroyImage(m_vk.device(), picture.image, nullptr);
        if (picture.memory != VK_NULL_HANDLE)
            vkFreeMemory(m_vk.device(), picture.memory, nullptr);
        picture = Picture{};
    }

    const GlShare::Picture *GlShare::next(uint32_t width, uint32_t height)
    {
        for (auto it = m_retired.begin(); it != m_retired.end();)
        {
            if (--it->left != 0u)
            {
                ++it;
                continue;
            }
            free(it->picture);
            it = m_retired.erase(it);
        }
        m_next = (m_next + 1u) % kPictures;
        Picture &picture = m_pictures[m_next];
        if (picture.width < width || picture.height < height)
        {
            // Grow-only: the display size churns through logos and movies.
            const uint32_t w = std::max(width, picture.width), h = std::max(height, picture.height);
            if (picture.image != VK_NULL_HANDLE)
                m_retired.push_back({picture, kPictures});
            picture = Picture{};
            if (!make(picture, w, h))
            {
                free(picture);
                return nullptr;
            }
        }
        return &picture;
    }

    bool GlShare::read(const Picture &picture, uint32_t width, uint32_t height, std::vector<uint8_t> &rows)
    {
        rows.resize(static_cast<size_t>(width) * height * 4u);
        m_functions->getTextureSubImage(picture.glTexture, 0, 0, 0, 0, static_cast<GLsizei>(width),
                                        static_cast<GLsizei>(height), 1, GL_RGBA, GL_UNSIGNED_BYTE,
                                        static_cast<GLsizei>(rows.size()), rows.data());
        return m_gl->gl.glGetError() == GL_NO_ERROR;
    }

    void GlShare::setFilter(const Picture &picture, bool smooth)
    {
        const GLint filter = smooth ? GL_LINEAR : GL_NEAREST;
        m_gl->gl.glTextureParameteri(picture.glTexture, GL_TEXTURE_MIN_FILTER, filter);
        m_gl->gl.glTextureParameteri(picture.glTexture, GL_TEXTURE_MAG_FILTER, filter);
        m_gl->gl.glFlush();
    }
}
#endif
