// PS2X_HOST_RING=<frames>,<file>[,<startHostFrame>]: what the screen actually
// showed, frame by frame, at the display rate.
//
// Frame interpolation was parked with "tearing, smearing and jitter" that no
// measurement reproduced: every existing capture looked at the renderer's
// output, or wrote PNGs and slowed the host 6x. This records a band through
// the middle of every presented frame (the back buffer just before the swap)
// with an asynchronous readback - pixel buffer objects read three frames
// later - so the host keeps its own pace, and writes the lot out once the
// requested number of frames is in. tools/host_ring_analyze.py measures how
// far the picture moved from each shown frame to the next: smooth motion is
// an even step every frame, judder is uneven steps, a repeat is a zero step.
//
// Developer tool: inert unless the variable is set. Needs only the host's own
// GL context (resolved through GLFW, which raylib already links).
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#if defined(_WIN32)
#define PS2X_GLAPI __stdcall
#else
#define PS2X_GLAPI
#endif

extern "C" void *glfwGetProcAddress(const char *name);

namespace
{
    using GLenum = unsigned int;
    using GLuint = unsigned int;
    using GLint = int;
    using GLsizei = int;
    using GLsizeiptr = std::ptrdiff_t;
    using GLintptr = std::ptrdiff_t;
    using GLbitfield = unsigned int;
    using GLsync = struct __GLsync *;
    using GLuint64 = std::uint64_t;

    constexpr GLenum kPixelPackBuffer = 0x88EB;
    constexpr GLenum kStreamRead = 0x88E1;
    constexpr GLenum kMapRead = 0x0001;
    constexpr GLenum kRgba = 0x1908;
    constexpr GLenum kUnsignedByte = 0x1401;
    constexpr GLenum kSyncGpuCommandsComplete = 0x9117;
    constexpr GLbitfield kSyncFlushCommands = 0x00000001;

    struct Gl
    {
        void(PS2X_GLAPI *readPixels)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *) = nullptr;
        void(PS2X_GLAPI *genBuffers)(GLsizei, GLuint *) = nullptr;
        void(PS2X_GLAPI *bindBuffer)(GLenum, GLuint) = nullptr;
        void(PS2X_GLAPI *bufferData)(GLenum, GLsizeiptr, const void *, GLenum) = nullptr;
        void *(PS2X_GLAPI *mapBufferRange)(GLenum, GLintptr, GLsizeiptr, GLbitfield) = nullptr;
        unsigned char(PS2X_GLAPI *unmapBuffer)(GLenum) = nullptr;
        GLsync(PS2X_GLAPI *fenceSync)(GLenum, GLbitfield) = nullptr;
        GLenum(PS2X_GLAPI *clientWaitSync)(GLsync, GLbitfield, GLuint64) = nullptr;
        void(PS2X_GLAPI *deleteSync)(GLsync) = nullptr;

        bool load()
        {
            auto get = [](const char *name) { return glfwGetProcAddress(name); };
            readPixels = reinterpret_cast<decltype(readPixels)>(get("glReadPixels"));
            genBuffers = reinterpret_cast<decltype(genBuffers)>(get("glGenBuffers"));
            bindBuffer = reinterpret_cast<decltype(bindBuffer)>(get("glBindBuffer"));
            bufferData = reinterpret_cast<decltype(bufferData)>(get("glBufferData"));
            mapBufferRange = reinterpret_cast<decltype(mapBufferRange)>(get("glMapBufferRange"));
            unmapBuffer = reinterpret_cast<decltype(unmapBuffer)>(get("glUnmapBuffer"));
            fenceSync = reinterpret_cast<decltype(fenceSync)>(get("glFenceSync"));
            clientWaitSync = reinterpret_cast<decltype(clientWaitSync)>(get("glClientWaitSync"));
            deleteSync = reinterpret_cast<decltype(deleteSync)>(get("glDeleteSync"));
            return readPixels && genBuffers && bindBuffer && bufferData && mapBufferRange && unmapBuffer && fenceSync &&
                   clientWaitSync && deleteSync;
        }
    };

    struct Slot
    {
        GLuint pbo = 0;
        GLsync fence = nullptr;
        double time = 0.0;
        uint32_t flags = 0;
        uint64_t hostFrame = 0;
        bool pending = false;
    };

    struct Ring
    {
        bool configured = false, active = false, done = false;
        int frames = 0;
        uint64_t start = 0;
        std::string path;
        Gl gl;
        static constexpr int kSlots = 4;
        Slot slots[kSlots];
        int bandW = 0, bandH = 0, x0 = 0, y0 = 0;
        std::vector<uint8_t> luma; // frames * bandW * bandH
        std::vector<double> times;
        std::vector<uint32_t> flags;
        std::vector<uint64_t> hostFrames;
        int stored = 0;
        uint64_t hostFrame = 0;
    };

    Ring &ring()
    {
        static Ring r;
        return r;
    }

    void collect(Ring &r, Slot &slot)
    {
        if (!slot.pending)
            return;
        r.gl.clientWaitSync(slot.fence, kSyncFlushCommands, 100000000ull);
        r.gl.deleteSync(slot.fence);
        slot.fence = nullptr;
        slot.pending = false;
        if (r.stored >= r.frames)
            return;
        r.gl.bindBuffer(kPixelPackBuffer, slot.pbo);
        const auto *px = static_cast<const uint8_t *>(
            r.gl.mapBufferRange(kPixelPackBuffer, 0, static_cast<GLsizeiptr>(r.bandW) * r.bandH * 4, kMapRead));
        if (px != nullptr)
        {
            uint8_t *out = r.luma.data() + static_cast<size_t>(r.stored) * r.bandW * r.bandH;
            for (int i = 0; i < r.bandW * r.bandH; ++i)
                out[i] = static_cast<uint8_t>((px[i * 4] * 77 + px[i * 4 + 1] * 150 + px[i * 4 + 2] * 29) >> 8);
            r.gl.unmapBuffer(kPixelPackBuffer);
            r.times[r.stored] = slot.time;
            r.flags[r.stored] = slot.flags;
            r.hostFrames[r.stored] = slot.hostFrame;
            ++r.stored;
        }
        r.gl.bindBuffer(kPixelPackBuffer, 0);
    }

    void write(Ring &r)
    {
        FILE *f = std::fopen(r.path.c_str(), "wb");
        if (f == nullptr)
        {
            std::cerr << "[hostring] cannot write " << r.path << std::endl;
            return;
        }
        const uint32_t header[4] = {0x474E5248u /* 'HRNG' */, static_cast<uint32_t>(r.bandW),
                                    static_cast<uint32_t>(r.bandH), static_cast<uint32_t>(r.stored)};
        std::fwrite(header, sizeof(header), 1, f);
        for (int i = 0; i < r.stored; ++i)
        {
            std::fwrite(&r.times[i], sizeof(double), 1, f);
            std::fwrite(&r.flags[i], sizeof(uint32_t), 1, f);
            const uint32_t frame = static_cast<uint32_t>(r.hostFrames[i]);
            std::fwrite(&frame, sizeof(uint32_t), 1, f);
            std::fwrite(r.luma.data() + static_cast<size_t>(i) * r.bandW * r.bandH, 1,
                        static_cast<size_t>(r.bandW) * r.bandH, f);
        }
        std::fclose(f);
        std::cerr << "[hostring] wrote " << r.stored << " frames (" << r.bandW << "x" << r.bandH << " band) to "
                  << r.path << std::endl;
    }
}

// Whether a capture is configured and not finished (the caller flushes
// raylib's batch first, which only matters while recording).
bool ps2HostRingActive()
{
    static const bool s_set = std::getenv("PS2X_HOST_RING") != nullptr;
    return s_set && !ring().done;
}

// Called once per host frame, after the frame is drawn and before the swap.
// flags: bit 0 = a synthesized (interpolated) frame was drawn.
void ps2HostRingFrame(int screenWidth, int screenHeight, uint32_t flags)
{
    Ring &r = ring();
    if (!r.configured)
    {
        r.configured = true;
        const char *env = std::getenv("PS2X_HOST_RING");
        if (env == nullptr)
        {
            r.done = true;
            return;
        }
        const std::string spec(env);
        const size_t c1 = spec.find(',');
        r.frames = std::atoi(spec.c_str());
        if (c1 == std::string::npos || r.frames <= 0)
        {
            std::cerr << "[hostring] PS2X_HOST_RING=<frames>,<file>[,<startHostFrame>]" << std::endl;
            r.done = true;
            return;
        }
        const size_t c2 = spec.find(',', c1 + 1);
        r.path = spec.substr(c1 + 1, c2 == std::string::npos ? std::string::npos : c2 - c1 - 1);
        r.start = c2 == std::string::npos ? 0u : std::strtoull(spec.c_str() + c2 + 1, nullptr, 10);
        if (!r.gl.load())
        {
            std::cerr << "[hostring] GL functions unavailable" << std::endl;
            r.done = true;
            return;
        }
    }
    if (r.done)
        return;
    const uint64_t frame = r.hostFrame++;
    if (frame < r.start)
        return;
    if (!r.active)
    {
        r.bandW = std::min(1024, screenWidth);
        // PS2X_HOST_RING_FULL=1: the whole height (HUD included).
        r.bandH = std::getenv("PS2X_HOST_RING_FULL") != nullptr ? screenHeight : std::min(256, screenHeight);
        r.x0 = (screenWidth - r.bandW) / 2;
        r.y0 = (screenHeight - r.bandH) / 2;
        r.luma.assign(static_cast<size_t>(r.frames) * r.bandW * r.bandH, 0);
        r.times.assign(r.frames, 0.0);
        r.flags.assign(r.frames, 0);
        r.hostFrames.assign(r.frames, 0);
        for (Slot &slot : r.slots)
        {
            r.gl.genBuffers(1, &slot.pbo);
            r.gl.bindBuffer(kPixelPackBuffer, slot.pbo);
            r.gl.bufferData(kPixelPackBuffer, static_cast<GLsizeiptr>(r.bandW) * r.bandH * 4, nullptr, kStreamRead);
        }
        r.gl.bindBuffer(kPixelPackBuffer, 0);
        r.active = true;
        std::cerr << "[hostring] recording " << r.frames << " frames from host frame " << frame << std::endl;
    }
    Slot &slot = r.slots[frame % Ring::kSlots];
    collect(r, slot); // the read issued kSlots frames ago
    if (r.stored >= r.frames)
    {
        for (Slot &s : r.slots)
            collect(r, s);
        write(r);
        r.done = true;
        return;
    }
    if (r.stored == 0 && std::getenv("PS2X_HOST_RING_DEBUG") != nullptr)
    {
        using GetIntegerv = void(PS2X_GLAPI *)(GLenum, GLint *);
        using GetError = GLenum(PS2X_GLAPI *)();
        auto getIntegerv = reinterpret_cast<GetIntegerv>(glfwGetProcAddress("glGetIntegerv"));
        auto getError = reinterpret_cast<GetError>(glfwGetProcAddress("glGetError"));
        GLint readFbo = -1, drawFbo = -1, readBuf = -1, packBuf = -1;
        getIntegerv(0x8CAA /* READ_FRAMEBUFFER_BINDING */, &readFbo);
        getIntegerv(0x8CA6 /* DRAW_FRAMEBUFFER_BINDING */, &drawFbo);
        getIntegerv(0x0C02 /* READ_BUFFER */, &readBuf);
        getIntegerv(0x88ED /* PIXEL_PACK_BUFFER_BINDING */, &packBuf);
        uint8_t px[4] = {};
        r.gl.readPixels(screenWidth / 2, screenHeight / 2, 1, 1, kRgba, kUnsignedByte, px);
        std::cerr << "[hostring] frame " << frame << " readFbo=" << readFbo << " drawFbo=" << drawFbo << " readBuf=0x"
                  << std::hex << readBuf << std::dec << " packBuf=" << packBuf << " centre=" << int(px[0]) << ","
                  << int(px[1]) << "," << int(px[2]) << " glError=0x" << std::hex << getError() << std::dec
                  << " screen=" << screenWidth << "x" << screenHeight << std::endl;
    }
    r.gl.bindBuffer(kPixelPackBuffer, slot.pbo);
    r.gl.readPixels(r.x0, r.y0, r.bandW, r.bandH, kRgba, kUnsignedByte, nullptr);
    r.gl.bindBuffer(kPixelPackBuffer, 0);
    slot.fence = r.gl.fenceSync(kSyncGpuCommandsComplete, 0);
    slot.time = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    slot.flags = flags;
    slot.hostFrame = frame;
    slot.pending = true;
}
