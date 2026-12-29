#pragma once

// Finished pictures handed to the host window's OpenGL context as they are, in
// the graphics card's memory: Vulkan images whose memory OpenGL imports
// (GL_EXT_memory_object). No readback, no upload; the alternative to
// GsGpu's readback buffers, which a driver without it keeps using.

#include "runtime/gs/vk/vk_context.h"

#if defined(PS2X_HAS_VULKAN)
#include <vector>

namespace gsgpu
{
    class GLContext;
}

namespace gsvk
{
    class GlShare
    {
    public:
        // Pictures in turn: the host may be showing one and still drawing the
        // one before while three more are on the GPU (GsGpu::kFrames), and
        // smooth motion keeps some. As many as the OpenGL renderer has.
        static constexpr uint32_t kPictures = 8;

        // Null (with the reason in `error`) when it cannot be done here.
        // `how`: 1; 2 with every import finished before the next; 3 and without
        // the dedicated-memory hint, which Mesa needs (to find out what a driver
        // stumbles over).
        // On the thread that uses it from then on: it has an OpenGL context of its own.
        static std::unique_ptr<GlShare> create(Context &vk, VkFormat format, int how, std::string &error);
        ~GlShare();

        struct Picture
        {
            VkImage image = VK_NULL_HANDLE;
            VkDeviceMemory memory = VK_NULL_HANDLE;
            uint32_t glMemory = 0, glTexture = 0;
            void *handle = nullptr; // Windows: open while OpenGL has the memory
            uint32_t width = 0, height = 0; // the image's: at least what was asked for
        };
        // The next picture to write, of at least this size; null on failure.
        const Picture *next(uint32_t width, uint32_t height);
        // Its rows as OpenGL sees them (RGBA8).
        bool read(const Picture &picture, uint32_t width, uint32_t height, std::vector<uint8_t> &rows);
        void setFilter(const Picture &picture, bool smooth);

    private:
        explicit GlShare(Context &vk, VkFormat format);
        bool make(Picture &picture, uint32_t width, uint32_t height);
        void free(Picture &picture);
        struct Functions;
        Context &m_vk;
        VkFormat m_format;
        int m_how = 1;
        std::unique_ptr<gsgpu::GLContext> m_gl;
        std::unique_ptr<Functions> m_functions;
        Picture m_pictures[kPictures];
        uint32_t m_next = 0;
        // Outgrown: the host may still show them for some pictures more.
        struct Retired
        {
            Picture picture;
            uint32_t left = 0;
        };
        std::vector<Retired> m_retired;
    };
}
#endif
