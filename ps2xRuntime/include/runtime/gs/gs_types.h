#pragma once

#include <cstddef>
#include "runtime/ps2_camera.h"
#include <array>
#include <cstdint>
#include <cstring>
#if defined(__SSE2__)
#include <emmintrin.h>
#endif
#include <vector>

enum GSPrimType : uint8_t
{
    GS_PRIM_POINT = 0,
    GS_PRIM_LINE = 1,
    GS_PRIM_LINESTRIP = 2,
    GS_PRIM_TRIANGLE = 3,
    GS_PRIM_TRISTRIP = 4,
    GS_PRIM_TRIFAN = 5,
    GS_PRIM_SPRITE = 6,
};

enum GSPsm : uint8_t
{
    GS_PSM_CT32 = 0,
    GS_PSM_CT24 = 1,
    GS_PSM_CT16 = 2,
    GS_PSM_CT16S = 10,
    GS_PSM_T8 = 19,
    GS_PSM_T4 = 20,
    GS_PSM_T8H = 27,
    GS_PSM_T4HL = 36,
    GS_PSM_T4HH = 44,
    GS_PSM_Z32 = 48,
    GS_PSM_Z24 = 49,
    GS_PSM_Z16 = 50,
    GS_PSM_Z16S = 58,
};

enum GSGifFormat : uint8_t
{
    GIF_FMT_PACKED = 0,
    GIF_FMT_REGLIST = 1,
    GIF_FMT_IMAGE = 2,
    GIF_FMT_DISABLED = 3,
};

enum GSRegId : uint8_t
{
    GS_REG_PRIM = 0x00,
    GS_REG_RGBAQ = 0x01,
    GS_REG_ST = 0x02,
    GS_REG_UV = 0x03,
    GS_REG_XYZF2 = 0x04,
    GS_REG_XYZ2 = 0x05,
    GS_REG_TEX0_1 = 0x06,
    GS_REG_TEX0_2 = 0x07,
    GS_REG_CLAMP_1 = 0x08,
    GS_REG_CLAMP_2 = 0x09,
    GS_REG_FOG = 0x0A,
    GS_REG_XYZF3 = 0x0C,
    GS_REG_XYZ3 = 0x0D,
    GS_REG_AD = 0x0F,
    GS_REG_TEX1_1 = 0x14,
    GS_REG_TEX1_2 = 0x15,
    GS_REG_TEX2_1 = 0x16,
    GS_REG_TEX2_2 = 0x17,
    GS_REG_XYOFFSET_1 = 0x18,
    GS_REG_XYOFFSET_2 = 0x19,
    GS_REG_PRMODECONT = 0x1A,
    GS_REG_PRMODE = 0x1B,
    GS_REG_TEXCLUT = 0x1C,
    GS_REG_SCANMSK = 0x22,
    GS_REG_MIPTBP1_1 = 0x34,
    GS_REG_MIPTBP1_2 = 0x35,
    GS_REG_MIPTBP2_1 = 0x36,
    GS_REG_MIPTBP2_2 = 0x37,
    GS_REG_TEXA = 0x3B,
    GS_REG_FOGCOL = 0x3D,
    GS_REG_TEXFLUSH = 0x3F,
    GS_REG_SCISSOR_1 = 0x40,
    GS_REG_SCISSOR_2 = 0x41,
    GS_REG_ALPHA_1 = 0x42,
    GS_REG_ALPHA_2 = 0x43,
    GS_REG_DIMX = 0x44,
    GS_REG_DTHE = 0x45,
    GS_REG_COLCLAMP = 0x46,
    GS_REG_TEST_1 = 0x47,
    GS_REG_TEST_2 = 0x48,
    GS_REG_PABE = 0x49,
    GS_REG_FBA_1 = 0x4A,
    GS_REG_FBA_2 = 0x4B,
    GS_REG_FRAME_1 = 0x4C,
    GS_REG_FRAME_2 = 0x4D,
    GS_REG_ZBUF_1 = 0x4E,
    GS_REG_ZBUF_2 = 0x4F,
    GS_REG_BITBLTBUF = 0x50,
    GS_REG_TRXPOS = 0x51,
    GS_REG_TRXREG = 0x52,
    GS_REG_TRXDIR = 0x53,
    GS_REG_HWREG = 0x54,
    GS_REG_SIGNAL = 0x60,
    GS_REG_FINISH = 0x61,
    GS_REG_LABEL = 0x62,
};

struct GSVertex
{
    float x = 0.0f;
    float y = 0.0f;
    double z = 0.0;
    uint8_t r = 0;
    uint8_t g = 0;
    uint8_t b = 0;
    uint8_t a = 0;
    float q = 1.0f;
    float s = 0.0f;
    float t = 0.0f;
    uint16_t u = 0;
    uint16_t v = 0;
    uint8_t fog = 0;
};
static_assert(sizeof(GSVertex) == 40, "gsCopyVertex and the GS frontend's vertex store assume 40 bytes");

// Copies a vertex as 16 + 16 + 8 bytes at offsets 0, 16 and 32, the pieces the
// GS frontend writes one with. A plain assignment copies the 37 bytes before
// the tail padding, the last 8 from offset 29: those loads span pieces of a
// vertex that was just stored, cannot take their data from the pending stores
// and wait for them to reach the cache (each primitive's vertices are copied
// out straight after they are written: ~12% of the GS frontend thread).
inline void gsCopyVertex(GSVertex &dst, const GSVertex &src) noexcept
{
#if defined(__SSE2__)
    // Spelled out: where GCC takes the place for a rarely used one, its memcpy
    // of 40 bytes is a `rep movsl`, a string instruction of some thirty cycles.
    auto *to = reinterpret_cast<unsigned char *>(&dst);
    const auto *from = reinterpret_cast<const unsigned char *>(&src);
    const __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i *>(from));
    const __m128i b = _mm_loadu_si128(reinterpret_cast<const __m128i *>(from + 16));
    uint64_t c;
    std::memcpy(&c, from + 32, sizeof(c));
    _mm_storeu_si128(reinterpret_cast<__m128i *>(to), a);
    _mm_storeu_si128(reinterpret_cast<__m128i *>(to + 16), b);
    std::memcpy(to + 32, &c, sizeof(c));
#else
    std::memcpy(static_cast<void *>(&dst), static_cast<const void *>(&src), sizeof(GSVertex));
#endif
}

struct GSFrameReg
{
    uint32_t fbp = 0;
    uint32_t fbw = 0;
    uint8_t psm = 0;
    uint32_t fbmsk = 0;
    bool operator==(const GSFrameReg &) const = default;
};

struct GSZbufReg
{
    uint32_t zbp = 0;
    uint8_t psm = 0;
    bool zmask = false;
    bool operator==(const GSZbufReg &) const = default;
};

struct GSScissorReg
{
    uint16_t x0 = 0;
    uint16_t x1 = 0;
    uint16_t y0 = 0;
    uint16_t y1 = 0;
    bool operator==(const GSScissorReg &) const = default;
};

struct GSTex0Reg
{
    uint32_t tbp0 = 0;
    uint8_t tbw = 0;
    uint8_t psm = 0;
    uint8_t tw = 0;
    uint8_t th = 0;
    uint8_t tcc = 0;
    uint8_t tfx = 0;
    uint32_t cbp = 0;
    uint8_t cpsm = 0;
    uint8_t csm = 0;
    uint8_t csa = 0;
    uint8_t cld = 0;
    bool operator==(const GSTex0Reg &) const = default;
};

struct GSXYOffsetReg
{
    uint16_t ofx = 0;
    uint16_t ofy = 0;
    bool operator==(const GSXYOffsetReg &) const = default;
};

struct GSTexaReg
{
    uint8_t ta0 = 0;
    bool aem = false;
    uint8_t ta1 = 0;
    bool operator==(const GSTexaReg &) const = default;
};

struct GSTexClutReg
{
    uint8_t cbw = 0;
    uint8_t cou = 0;
    uint16_t cov = 0;
    bool operator==(const GSTexClutReg &) const = default;
};

struct GSContext
{
    GSFrameReg frame;
    GSScissorReg scissor;
    GSTex0Reg tex0;
    GSXYOffsetReg xyoffset;
    GSZbufReg zbuf;
    uint64_t tex1 = 0;
    uint64_t miptbp1 = 0;
    uint64_t miptbp2 = 0;
    uint64_t clamp = 0;
    uint64_t alpha = 0;
    uint64_t test = 0;
    uint64_t fba = 0;
    bool operator==(const GSContext &) const = default;
};

struct GSPrimReg
{
    GSPrimType type = GS_PRIM_POINT;
    bool iip = false;
    bool tme = false;
    bool fge = false;
    bool abe = false;
    bool aa1 = false;
    bool fst = false;
    bool ctxt = false;
    bool fix = false;
    bool operator==(const GSPrimReg &) const = default;
};

struct GSBitBltBuf
{
    uint32_t sbp = 0;
    uint8_t sbw = 0;
    uint8_t spsm = 0;
    uint32_t dbp = 0;
    uint8_t dbw = 0;
    uint8_t dpsm = 0;
};

struct GSTrxPos
{
    uint16_t ssax = 0;
    uint16_t ssay = 0;
    uint16_t dsax = 0;
    uint16_t dsay = 0;
    uint8_t dir = 0;
};

struct GSTrxReg
{
    uint16_t rrw = 0;
    uint16_t rrh = 0;
};

struct GSDrawState
{
    GSContext context{};
    GSPrimReg prim{};
    GSTexaReg texa{};
    GSTexClutReg texclut{};
    bool pabe = false;
    uint64_t scanmsk = 0;
    uint64_t dimx = 0;
    uint64_t dthe = 0;
    uint64_t colclamp = 0;
    uint8_t fogR = 0;
    uint8_t fogG = 0;
    uint8_t fogB = 0;
    uint16_t textureWidth = 1;
    uint16_t textureHeight = 1;
    bool linearFilter = false;

    // Member-wise: these structs have padding, so memcmp is not a comparison.
    bool operator==(const GSDrawState &) const = default;
};

struct GSPrimitiveBatch
{
    std::array<GSVertex, 3> vertices{};
    uint8_t vertexCount = 0;
    GSDrawState state{};
};

struct GSTransferCommand
{
    GSBitBltBuf bitbltbuf{};
    GSTrxPos trxpos{};
    GSTrxReg trxreg{};
    uint32_t direction = 3;
};

struct GSTransferSnapshot
{
    uint32_t x = 0;
    uint32_t y = 0;
    uint32_t totalPixels = 0;
    uint32_t copiedPixels = 0;
    uint32_t direction = 3;
    size_t localToHostPendingBytes = 0;
};

struct GSPresentationRequest
{
    uint64_t pmode = 0;
    uint64_t smode2 = 0;
    uint64_t dispfb1 = 0;
    uint64_t display1 = 0;
    uint64_t dispfb2 = 0;
    uint64_t display2 = 0;
    uint64_t bgcolor = 0;
    uint64_t vsyncTick = 0;
    GSFrameReg contextFrames[2]{};
    GSFrameReg preferredSource{};
    uint32_t preferredDestFbp = 0;
    bool hasPreferredSource = false;
    // The game's camera when this picture was latched (on the game's own
    // thread, at the VBlank that hands the picture over), so the renderer pairs
    // each composed picture with the camera that drew it. Frame interpolation
    // needs that pairing exact: a camera sampled by the host loop arrives a
    // compose early or late, and the warp then sweeps to a view and snaps back.
    Ps2CameraState camera{};
    bool hasCamera = false;
};

// Presentation pixel buffers are megabytes at a high internal scale; a fresh
// one per frame meant an mmap and ~a thousand page faults on the render
// thread and an munmap on the game thread. Spent buffers come back here and
// are reused (any thread).
void gsRecycleFrameBuffer(std::vector<uint8_t> &&buffer);
std::vector<uint8_t> gsTakeFrameBuffer();

// Set by the runtime: reads the game's current camera (game thread).
extern bool (*g_gsCameraSampler)(Ps2CameraState &out);

// Pictures in between: how far each is from the last picture (0) to the one it
// is drawn with (1), and the VBlank in which the game sent that one.
struct GSLayerTimes
{
    float at[3] = {};
    uint64_t tick = 0;
};

// What the host knows about the latched picture, for frame interpolation.
struct HostPicture
{
    uint32_t glTexture = 0, glWidth = 0, glHeight = 0;
    uint32_t glDepth = 0; // the scene's depth beside glTexture (0: none)
    uint32_t glMask = 0;  // overlay (HUD) mask beside glTexture, R8 (0: none)
    uint32_t glScene = 0, glFull = 0; // world before the HUD / finished buffer
    uint32_t width = 0, height = 0;
    void *glFence = nullptr;
    uint64_t vsyncTick = 0;
    uint64_t frameId = 0;
    bool hasCamera = false;
    Ps2CameraState camera{};
    // The pictures between the last one and this one, in the same
    // place of textures of glTexture's size (glFence is for them too).
    uint32_t between = 0, glBetween[3] = {};
    GSLayerTimes betweenTimes;
    bool fresh = true; // not the picture before again
};

struct PresentationFrame
{
    std::vector<uint8_t> pixels;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t rowPixels = 0; // pixels per row in `pixels`; 0 = the 640-wide host frame layout
    uint32_t displayFbp = 0;
    uint32_t sourceFbp = 0;
    bool usedPreferred = false;
    // When the renderer shares the host window's GL context it hands the
    // composed display over as a GL texture instead of CPU pixels, and the
    // host draws that directly (no readback, no upload).
    uint32_t glTexture = 0;
    uint32_t glDepth = 0; // frame interpolation: the scene's depth, same size
    uint32_t glMask = 0;  // and the overlay (HUD) mask, R8
    uint32_t glScene = 0; // the world before the HUD (RGBA8), and
    uint32_t glFull = 0;  // the same buffer finished (world + HUD)
    uint32_t glWidth = 0;
    uint32_t glHeight = 0;
    // Nothing newer than the frame the caller already has (an asynchronous
    // backend hands each finished frame over once): keep showing that one.
    bool unchanged = false;
    // Host-side frame interpolation (ps2_host_interp.cpp): the fence the host
    // context waits on before sampling glTexture (the renderer writes it from
    // its own context, and a flush alone does not order the two), the VBlank
    // the picture was requested at, and the camera it was drawn with.
    void *glFence = nullptr;
    uint64_t vsyncTick = 0;
    bool hasCamera = false;
    Ps2CameraState camera{};
    uint32_t between = 0, glBetween[3] = {}; // see HostPicture
    GSLayerTimes betweenTimes;
    bool fresh = true;

    explicit operator bool() const
    {
        if (width == 0u || height == 0u)
            return false;
        return !pixels.empty() || glTexture != 0u;
    }
};

enum class GSSyncReason : uint8_t
{
    Finish,
    LocalToHost,
    Presentation,
    DebugReadback,
    Reset,
};
