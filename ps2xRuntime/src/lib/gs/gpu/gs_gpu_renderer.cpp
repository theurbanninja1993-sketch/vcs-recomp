#include <bit>
#include <atomic>
#include "runtime/gs/gs_frontend.h"
extern int g_gifCurrentPath;
#include <map>
#include "runtime/gs/gpu/gs_gpu_renderer.h"
#include "runtime/gs/gs_thread_sampler.h"

#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/gs_gpu_backend.h"
#include "runtime/gs/gs_fog.h"
#include "runtime/gs/gs_post_passes.h"
#include "runtime/gs/ps2_gs_memory.h"
#include "runtime/gs/gs_swizzle_tables.h"
#include "runtime/ps2_camera.h"
#include "runtime/ps2_host_settings.h" // smoothFiltering: the shared display texture's filter

#include "ThreadNaming.h"
#include "runtime/gs/gs_texture_capture.h"
#include "raylib.h" // PS2X_TEXREPL_DUMP: ExportImage writes the dumped PNGs

#define XXH_INLINE_ALL
#include "xxhash.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <string>

#if defined(_MSC_VER)
#include <intrin.h>
#elif defined(USE_SSE2NEON)
#include "sse2neon.h"
#else
#include <emmintrin.h>
#endif

#include "../../ps2_narrow.h"
namespace fs = std::filesystem;

std::atomic<uint32_t> g_gsGpuScaleRequest{0};
std::atomic<uint64_t> g_gsComposedFrames{0}; // successful GPU composes, for the interp log
std::atomic<float> g_gsInterpLastPhase{-1.0f}; // the phase the last synthesis used (PS2X_INTERP_LOG)
std::atomic<float> g_gsInterpShownYaw{0.0f};    // the camera yaw the host is shown (PS2X_INTERP_LOG)

    // Anisotropic filtering for replacement textures. Owner-measured at the
    // airport with the HD pack: 16 taps per sample at grazing angles cost about
    // half the frame rate (into the 30s), while 4 shows no slowdown at all - and
    // 4 is where anisotropic quality plateaus for most art. So 4 is the default,
    // and PS2X_TEXREPL_ANISO overrides it for testing (1 disables it).
    // The replay cannot measure this: it is GPU sampling cost, and the GPU is
    // asynchronous.
    static float replacementAniso()
    {
        static const float s_aniso = []()
        {
            const char *env = std::getenv("PS2X_TEXREPL_ANISO");
            return env ? static_cast<float>(std::atof(env)) : 4.0f;
        }();
        return s_aniso;
    }

    // PS2X_TEXREPL_SYNC=1: a pack's picture loads when it is first drawn, while
    // the draw waits, instead of on the worker: a replay then gives the same
    // result every time.
    static bool replacementsInOrder()
    {
        static const bool s_inOrder = std::getenv("PS2X_TEXREPL_SYNC") != nullptr;
        return s_inOrder;
    }

std::atomic<bool> g_gsStoriesPostPasses{false};
std::atomic<uint32_t> g_gsSkipPostPasses{0};
std::atomic<float> g_gsFogScale{1.0f}, g_gsFogBias{0.0f}; // gs_fog.h
std::atomic<uint32_t> g_gsFrameRate{60};
std::atomic<bool> g_gsFrameInterp{false};
std::atomic<bool> g_gsModernBlur{false};
std::atomic<float> g_gsModernBlurStrength{0.0f};
// The host window size, published by the main thread each frame (0 = unknown).
// The upscaled display readback is capped to it: the composed frame is only
// ever shown at window size, so transferring more than that is pure waste.
// Draw calls issued to GL. One per state-change flush, so this is the number
// the GPU driver's own threads have to process each frame.
std::atomic<uint64_t> g_gsGpuDraws{0};
namespace
{
    // The statistics above are written by the render thread and only read by
    // the perf log: a plain load and store, no locked add. A locked add is a
    // full fence, and right after a GL call it waits for the driver's
    // command-buffer stores to drain (~800 cycles per draw measured on Mesa).
    // With the opt-in geometry worker a second renderer may count too; a lost
    // update there only skews a statistic.
    inline void gpuStat(std::atomic<uint64_t> &counter, uint64_t amount = 1u)
    {
        counter.store(counter.load(std::memory_order_relaxed) + amount, std::memory_order_relaxed);
    }
}
// GL state calls the cache skipped. Driver-independent: fewer calls is fewer
// calls, so this is the number to measure locally - the fps effect is only
// visible on the owner's driver.
std::atomic<uint64_t> g_gsGpuStateSkips{0};
std::atomic<uint64_t> g_gsGpuUniformSkips{0};
// Row volume of the two sync passes vs the real draws: says whether they are
// pixel-heavy (narrow them) or call-heavy (batch them).
std::atomic<uint64_t> g_gsGpuResolveRows{0};
std::atomic<uint64_t> g_gsGpuLoadRows{0};
std::atomic<uint64_t> g_gsGpuDrawRows{0};
// What the draw path asks the driver to do beyond the draws themselves. Both
// barriers are pipeline-synchronising operations, so their counts say whether
// the driver thread is paying for state churn or for synchronisation.
std::atomic<uint64_t> g_gsGpuResolves{0};
std::atomic<uint64_t> g_gsGpuLoads{0};
std::atomic<uint64_t> g_gsGpuReadbacks{0};
std::atomic<uint64_t> g_gsGpuBarriers{0};    // glTextureBarrier (feedback draws)
std::atomic<uint64_t> g_gsGpuMemBarriers{0}; // glMemoryBarrier (target resolves)
std::atomic<uint64_t> g_gsGpuSyncAlias{0};   // resolves because targets alias
std::atomic<uint64_t> g_gsGpuSyncTexture{0}; // resolves to feed a texture read
std::atomic<uint64_t> g_gsGpuSyncStale{0};   // resolves from the stale-row load path
std::atomic<uint64_t> g_gsGpuTargets{0};     // live targets (views of local memory)
std::atomic<uint32_t> g_gsGpuPresentWidth{0};
std::atomic<uint32_t> g_gsGpuPresentHeight{0};
// Set once the GL path is really running (see the Renderer constructor).
std::atomic<bool> g_gsGpuActive{false};
char g_gsGpuInfo[160]{};
extern std::atomic<uint64_t> g_ps2PresentedFrameCounter; // EeScheduler.cpp (dump index)

// ---------------------------------------------------------- texture capture
namespace
{
    std::mutex g_captureMutex;
    std::map<std::string, std::string> g_captureRequests; // key name -> PNG path
    std::atomic<bool> g_captureWanted{false};
    // Bumped whenever g_captureRequests changes, so the render thread re-reads its
    // parsed copy of the keys only then (see Renderer::captureKeyRequested).
    std::atomic<uint64_t> g_captureGeneration{0};
}

void gsTextureCaptureRequest(const std::string &keyName, const std::string &path)
{
    std::lock_guard<std::mutex> lock(g_captureMutex);
    g_captureRequests[keyName] = path;
    g_captureWanted.store(true, std::memory_order_release);
    g_captureGeneration.fetch_add(1u, std::memory_order_release);
}

// For renderers other than this one (the Vulkan renderer's texture matcher).
bool gsTextureCaptureWanted()
{
    return g_captureWanted.load(std::memory_order_acquire);
}

uint64_t gsTextureCaptureGeneration()
{
    return g_captureGeneration.load(std::memory_order_acquire);
}

void gsTextureCaptureNames(std::vector<std::string> &out)
{
    std::lock_guard<std::mutex> lock(g_captureMutex);
    out.clear();
    for (const auto &entry : g_captureRequests)
        out.push_back(entry.first);
}

std::string gsTextureCaptureTake(const std::string &keyName)
{
    std::lock_guard<std::mutex> lock(g_captureMutex);
    const auto it = g_captureRequests.find(keyName);
    if (it == g_captureRequests.end())
        return {};
    std::string path = it->second;
    g_captureRequests.erase(it);
    g_captureWanted.store(!g_captureRequests.empty(), std::memory_order_release);
    g_captureGeneration.fetch_add(1u, std::memory_order_release);
    return path;
}

// ------------------------------------------------------------- dump worker
// PS2X_TEXREPL_DUMP writes from a background thread: PNG encoding on the
// render thread caused visible stutter while hunting textures. The queue is
// bounded - under backlog new dumps are dropped (this is a hunting tool).
namespace
{
    struct DumpJob
    {
        std::vector<uint8_t> rgba;
        int width = 0, height = 0;
        uint32_t tbp0 = 0, tbw = 0, psm = 0, tw = 0, th = 0;
        uint64_t frame = 0;
        char name[64] = {};
    };
    std::deque<DumpJob> g_dumpQueue;
    std::mutex g_dumpMutex;
    std::condition_variable g_dumpCv;
    std::atomic<bool> g_dumpStop{false};
    std::atomic<uint32_t> g_dumpQueued{0};

    void dumpWorkerThread()
    {
        const char *dir = std::getenv("PS2X_TEXREPL_DUMP");
        if (!dir || !*dir)
            return;
        FILE *index = std::fopen((std::string(dir) + "/_dump_index.log").c_str(), "a");
        for (;;)
        {
            DumpJob job;
            {
                std::unique_lock<std::mutex> lock(g_dumpMutex);
                g_dumpCv.wait(lock, []
                              { return g_dumpStop.load(std::memory_order_relaxed) || !g_dumpQueue.empty(); });
                if (g_dumpQueue.empty())
                {
                    if (g_dumpStop.load(std::memory_order_relaxed))
                        break;
                    continue;
                }
                job = std::move(g_dumpQueue.front());
                g_dumpQueue.pop_front();
            }
            ::Image image{job.rgba.data(), job.width, job.height, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
            ExportImage(image, (std::string(dir) + "/" + job.name).c_str());
            if (index)
            {
                std::fprintf(index, "%s tbp0=%u tbw=%u psm=%u tw=%u th=%u frame=%llu\n", job.name, job.tbp0, job.tbw,
                             job.psm, job.tw, job.th, static_cast<unsigned long long>(job.frame));
                std::fflush(index);
            }
            g_dumpQueued.fetch_sub(1, std::memory_order_relaxed);
        }
        if (index)
            std::fclose(index);
    }

    void enqueueDump(DumpJob &&job)
    {
        static std::thread *s_worker = []()
        {
            auto *thread = new std::thread(dumpWorkerThread);
            thread->detach(); // runs until process exit
            return thread;
        }();
        (void)s_worker;
        {
            std::lock_guard<std::mutex> lock(g_dumpMutex);
            if (g_dumpQueued.load(std::memory_order_relaxed) > 256u)
                return; // backlog: drop rather than grow memory
            g_dumpQueue.push_back(std::move(job));
            g_dumpQueued.fetch_add(1, std::memory_order_relaxed);
        }
        g_dumpCv.notify_one();
    }
}

namespace gsgpu
{
    namespace
    {
        // Adds the scope's duration to a stats counter.
        // Only with PS2X_TEXREPL_STATS (or PS2X_GS_GPU_STATS): two clock reads per
        // upload otherwise showed in the render thread's profile on Windows.
        bool timersWanted()
        {
            static const bool s_wanted =
                std::getenv("PS2X_TEXREPL_STATS") != nullptr || std::getenv("PS2X_GS_GPU_STATS") != nullptr;
            return s_wanted;
        }
        struct ScopeTimer
        {
            double &total;
            bool active = timersWanted();
            std::chrono::steady_clock::time_point start = active ? std::chrono::steady_clock::now()
                                                                 : std::chrono::steady_clock::time_point{};
            ~ScopeTimer()
            {
                if (active)
                    total += std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
            }
        };

        // PS2X_TEXREPL_STATS: replacement-related render-thread time (seconds),
        // reported and reset on each stats line. mirror = decoding uploads into
        // the CPU copy that hashing reads; hash = texture/CLUT hashing.
        double g_texreplMirrorSecs = 0.0;
        double g_texreplHashSecs = 0.0;
        // Bytes behind those costs, per GS format (PSM & 0x3F): mirrored =
        // upload stream bytes decoded into the CPU copy; hashed = bytes the
        // texture hash read. Decides which formats an optimization helps.
        uint64_t g_texreplMirrorBytes[64] = {};
        uint64_t g_texreplHashBytes[64] = {};
        // Mirrored uploads that arrived as the whole image in one piece, and the
        // pieces of images that did not (those take the per-pixel mirror path),
        // with the partial bytes per format.
        uint64_t g_texreplMirrorWhole = 0, g_texreplMirrorPieces = 0;
        uint64_t g_texreplPartialBytes[64] = {};

        constexpr uint32_t kLocalMemoryBytes = 4u * 1024u * 1024u;
        constexpr uint32_t kPageBytes = 8192u;
        constexpr uint32_t kMaxTargetHeight = 1024u;

        // PSM codes (GS TEX0/FRAME/ZBUF encodings; Z formats carry 0x30).
        constexpr uint8_t PSM_CT32 = 0x00, PSM_CT24 = 0x01, PSM_CT16 = 0x02, PSM_CT16S = 0x0A;
        constexpr uint8_t PSM_T8 = 0x13, PSM_T4 = 0x14, PSM_T8H = 0x1B, PSM_T4HL = 0x24, PSM_T4HH = 0x2C;
        constexpr uint8_t PSM_Z32 = 0x30, PSM_Z24 = 0x31, PSM_Z16 = 0x32, PSM_Z16S = 0x3A;


        struct PageShape
        {
            uint32_t width, height;
        };

        PageShape pageShape(uint8_t psm)
        {
            switch (psm)
            {
            case PSM_CT16:
            case PSM_CT16S:
            case PSM_Z16:
            case PSM_Z16S:
                return {64u, 64u};
            case PSM_T8:
                return {128u, 64u};
            case PSM_T4:
                return {128u, 128u};
            default:
                return {64u, 32u};
            }
        }

        bool is16Bit(uint8_t psm)
        {
            return psm == PSM_CT16 || psm == PSM_CT16S || psm == PSM_Z16 || psm == PSM_Z16S;
        }

        bool isPalettized(uint8_t psm)
        {
            return psm == PSM_T8 || psm == PSM_T4 || psm == PSM_T8H || psm == PSM_T4HL || psm == PSM_T4HH;
        }

        uint32_t bitsPerPixel(uint8_t psm)
        {
            return static_cast<uint32_t>(GSMem::BitsPerPixel(static_cast<GSMem::PixelStorageMode>(psm)));
        }

        // Byte range of a buffer: whole pages from the base page.
        void bufferRange(uint32_t block, uint32_t bw, uint32_t height, uint8_t psm, uint32_t &begin, uint32_t &end)
        {
            const PageShape shape = pageShape(psm);
            const uint32_t strideWidth = std::max<uint32_t>(bw, 1u) * 64u;
            const uint32_t pagesWide = (strideWidth + shape.width - 1u) / shape.width;
            const uint32_t pagesHigh = (std::max<uint32_t>(height, 1u) + shape.height - 1u) / shape.height;
            const uint32_t baseBytes = block * 256u;
            begin = baseBytes & ~(kPageBytes - 1u);
            const uint32_t misalign = (baseBytes & (kPageBytes - 1u)) != 0u ? kPageBytes : 0u;
            const uint64_t bytes = static_cast<uint64_t>(pagesWide) * pagesHigh * kPageBytes + misalign;
            end = static_cast<uint32_t>(std::min<uint64_t>(static_cast<uint64_t>(begin) + bytes, kLocalMemoryBytes));
        }


        // ------------------------------------------------------------ shaders

        // VRAM access shared by every shader: swizzled pixel addressing and
        // field reads/writes, mirroring GSMem::PixelStorageTraits.
        const char *kVramGlsl = R"(
layout(std430, binding = 0) coherent buffer VramBuffer { uint vram[]; };
layout(std430, binding = 1) readonly buffer SwizzleBuffer { uint swizzle[]; };

uint psmClass(uint psm)
{
    switch (psm)
    {
    case 0x30u: case 0x31u: return 1u;
    case 0x02u: return 2u;
    case 0x0Au: return 3u;
    case 0x32u: return 4u;
    case 0x3Au: return 5u;
    case 0x13u: return 6u;
    case 0x14u: return 7u;
    default: return 0u;
    }
}

// Page width and height per class, as powers of two: dividing by a value read
// from a table is an emulated integer division on the GPU, and every texel
// read used to do five of them (four texels per pixel when filtering).
const uint kClassWidthLog2[8] = uint[8](6u, 6u, 6u, 6u, 6u, 6u, 7u, 7u);
const uint kClassHeightLog2[8] = uint[8](5u, 5u, 6u, 6u, 6u, 6u, 6u, 7u);
const uint kClassOffset[8] = uint[8](0u, 2048u, 4096u, 8192u, 12288u, 16384u, 20480u, 28672u);

// Word, bit shift and mask of pixel (x, y) of a buffer.
void vramField(uint psm, uint base, uint bw, uint x, uint y, out uint word, out uint shift, out uint mask)
{
    uint cls = psmClass(psm);
    uint wl = kClassWidthLog2[cls], hl = kClassHeightLog2[cls];
    uint page = base / 32u + (y >> hl) * ((bw * 64u) >> wl) + (x >> wl);
    uint addr = (page << (wl + hl)) + ((base & 31u) << (wl + hl - 5u)) +
                swizzle[kClassOffset[cls] + ((y & ((1u << hl) - 1u)) << wl) + (x & ((1u << wl) - 1u))];
    if (cls <= 1u)
    {
        word = ((addr * 4u) & 0x3FFFFCu) >> 2;
        shift = 0u;
        mask = 0xFFFFFFFFu;
        if (psm == 0x01u || psm == 0x31u) mask = 0x00FFFFFFu;
        else if (psm == 0x1Bu) { shift = 24u; mask = 0xFFu; }
        else if (psm == 0x24u) { shift = 24u; mask = 0xFu; }
        else if (psm == 0x2Cu) { shift = 28u; mask = 0xFu; }
    }
    else if (cls <= 5u)
    {
        uint byteAddr = (addr * 2u) & 0x3FFFFEu;
        word = byteAddr >> 2;
        shift = (byteAddr & 2u) * 8u;
        mask = 0xFFFFu;
    }
    else if (cls == 6u)
    {
        uint byteAddr = addr & 0x3FFFFFu;
        word = byteAddr >> 2;
        shift = (byteAddr & 3u) * 8u;
        mask = 0xFFu;
    }
    else
    {
        uint bits = addr * 4u;
        uint byteAddr = (bits >> 3) & 0x3FFFFFu;
        word = byteAddr >> 2;
        shift = (byteAddr & 3u) * 8u + (bits & 7u);
        mask = 0xFu;
    }
}

uint readVram(uint psm, uint base, uint bw, uint x, uint y)
{
    uint word, shift, mask;
    vramField(psm, base, bw, x, y, word, shift, mask);
    return (vram[word] >> shift) & mask;
}

void writeVram(uint psm, uint base, uint bw, uint x, uint y, uint value)
{
    uint word, shift, mask;
    vramField(psm, base, bw, x, y, word, shift, mask);
    if (mask == 0xFFFFFFFFu)
    {
        vram[word] = value;
    }
    else
    {
        // Neighbouring fields of the word may be written concurrently.
        atomicAnd(vram[word], ~(mask << shift));
        atomicOr(vram[word], (value & mask) << shift);
    }
}

uint rgba5551To8888(uint c)
{
    return ((c & 0x1Fu) << 3) | (((c >> 5) & 0x1Fu) << 11) | (((c >> 10) & 0x1Fu) << 19) | (((c >> 15) & 1u) << 31);
}

uint rgba8888To5551(uint c)
{
    return ((c & 0xFFu) >> 3) | ((((c >> 8) & 0xFFu) >> 3) << 5) | ((((c >> 16) & 0xFFu) >> 3) << 10) | ((c >> 31) << 15);
}

bool is16BitPsm(uint psm)
{
    return psm == 0x02u || psm == 0x0Au || psm == 0x32u || psm == 0x3Au;
}
)";

        // The draw program's per-draw values, one std140 block uploaded only when
        // it changes (DrawParams on the CPU side must match it member for member).
        // The defines keep the shader's old uniform names.
        const char *kDrawParamsGlsl = R"(
layout(std140, binding = 0) uniform DrawParams
{
    uvec4 p_tex;     // TBP0, TBW, PSM, CPSM
    uvec4 p_tex2;    // CSM, CSA, WMS | WMT << 2, linear
    ivec4 p_region;  // MINU, MAXU, MINV, MAXV
    vec4 p_blend;    // s_k, s_c, d_k, d_c
    uvec4 p_texa;    // TA0, TA1, AEM
    ivec4 p_texSize; // width, height
    vec4 p_fog;      // fog colour, FIX
    vec4 p_target;   // target width, height
    ivec4 p_flags0;  // TME, TFX, TCC, FGE
    ivec4 p_flags1;  // ATE, ATST, AREF, AFAIL
    ivec4 p_flags2;  // ABE, CSEL, PABE, DATE
    ivec4 p_flags3;  // DATM, FBA, replace, rtScale
    ivec4 p_clut;    // first entry of the palette slot in the pool; first texel of a decoded texture; layer of a replacement
    ivec4 p_ovl;     // block overlay: table word offset, first block, block count
};
#define u_tex p_tex
#define u_tex2 p_tex2
#define u_region p_region
#define u_blend p_blend
#define u_texa p_texa.xyz
#define u_texSize p_texSize.xy
#define u_fogColor p_fog.xyz
#define u_fix p_fog.w
#define u_targetSize p_target.xy
#define u_tme p_flags0.x
#define u_tfx p_flags0.y
#define u_tcc p_flags0.z
#define u_fge p_flags0.w
#define u_ate p_flags1.x
#define u_atst p_flags1.y
#define u_aref p_flags1.z
#define u_afail p_flags1.w
#define u_abe p_flags2.x
#define u_csel p_flags2.y
#define u_pabe p_flags2.z
#define u_date p_flags2.w
#define u_datm p_flags3.x
#define u_fba p_flags3.y
#define u_replace p_flags3.z
#define u_rtScale p_flags3.w
)";

        const char *kVertexShader = R"(#version 450 core
layout(location = 0) in vec2 a_pos;
layout(location = 1) in float a_z;
layout(location = 2) in vec4 a_color;
layout(location = 3) in vec3 a_stq;
layout(location = 4) in float a_fog;
uniform vec2 u_targetSize;
out vec4 v_color;
noperspective out vec3 v_stq;
noperspective out float v_fog;
void main()
{
    vec2 ndc = a_pos / u_targetSize * 2.0 - 1.0;
    gl_Position = vec4(ndc, a_z * (1.0 / 4294967296.0), 1.0);
    v_color = a_color;
    v_stq = a_stq;
    v_fog = a_fog;
}
)";

        const char *kFragmentShader = R"(
// DRAW_KIND: Renderer::DrawKind. What the kind settles is a constant here, and
// the compiler leaves the other ways out.
#if DRAW_KIND == 1
#define IS_TEXTURED false
#elif DRAW_KIND == 0
#define IS_TEXTURED (u_tme != 0)
#else
#define IS_TEXTURED true
#endif
#if DRAW_KIND == 3
#define IS_RUN (u_replace == 3)
#define IS_DECODED true
#define IS_IMAGE false
#elif DRAW_KIND == 0
#define IS_RUN false
#define IS_DECODED (TEXEL_POOL == 0 && u_replace == 2)
#define IS_IMAGE (u_replace == 1)
#else
#define IS_RUN false
#define IS_DECODED false
#define IS_IMAGE false
#endif
#define IS_TARGET (DRAW_KIND == 2)
in vec4 v_color;
noperspective in vec3 v_stq;
noperspective in float v_fog;
#if FACTOR_OUT
layout(location = 0, index = 0) out vec4 o_color;
layout(location = 0, index = 1) out vec4 o_factor;
#else
layout(location = 0) out vec4 o_color; // the factor is the blend state's
vec4 o_factor;
#endif
layout(binding = 1) uniform sampler2D u_target;
uniform int u_alphaPass; // 0 all, 1 alpha pass, 2 alpha fail
layout(binding = 3) uniform sampler2D u_rtTex;
layout(binding = 4) uniform sampler2DArray u_replTex;
// u_replace: 1, the texture is a replacement image (texels with GS-scale alpha);
// 2, it is there decoded, as packed texels (what texel() would decode;
// Renderer::decodedTexture), from texel p_clut.y of the pool; 3, a run of draws:
// as 2, but v_texel says where the primitive's texture is and how it is read, or
// which replacement image it is (PACK_UNITS: arrays of them a run can have).
#if TEXEL_POOL
layout(std430, binding = 5) readonly buffer TexelPool { uint pool[]; };
flat in uint v_texel; // kRunTexel*
ivec2 textureSizeGs()
{
    return IS_RUN ? ivec2(1 << int((v_texel >> 20) & 15u), 1 << int((v_texel >> 24) & 15u)) : u_texSize;
}
bool textureLinear() { return IS_RUN ? (v_texel & 0x40000000u) != 0u : u_tex2.w != 0u; }
bool textureAlpha() { return IS_RUN ? (v_texel & 0x80000000u) != 0u : u_tcc != 0; }
#if PACK_UNITS
layout(binding = 6) uniform sampler2DArray u_packs[PACK_UNITS];
bool isPack() { return IS_RUN && (v_texel & 0x00F00000u) == 0x00F00000u; }
// All pixels of a primitive take the same way through this, so those the mip
// level is worked out from do too.
vec4 packTexel(vec2 st)
{
    vec3 at = vec3(st, float(v_texel & 0x1FFFu));
    switch (int((v_texel >> 13) & 31u))
    {
//PACK_CASES
    }
    return vec4(0.0);
}
#endif
#else
layout(binding = 5) uniform usampler2D u_decTex;
ivec2 textureSizeGs() { return u_texSize; }
bool textureLinear() { return u_tex2.w != 0u; }
bool textureAlpha() { return u_tcc != 0; }
#endif
// u_rtScale: 0, texture read from local memory; else sampled from a render target at this scale.
// u_blend: s_k, s_c, d_k, d_c (alpha_s = C*s_k + s_c, alpha_d = C*d_k + d_c). All in DrawParams.
layout(std430, binding = 2) readonly buffer ClutBuffer { uint clut[]; };
// Block overlay (Renderer::m_ovlEntry): the newest copy of recently uploaded
// blocks, which VRAM gets back later. p_ovl.x is the word offset of the table
// of blocks p_ovl.y .. p_ovl.y + p_ovl.z - 1; an entry is the 256-byte unit of
// the block's data in this buffer, plus one (0: VRAM holds the block).
layout(std430, binding = 4) readonly buffer OverlayBuffer { uint ovl[]; };

uint readTexVram(uint psm, uint base, uint bw, uint x, uint y)
{
    uint word, shift, mask;
    vramField(psm, base, bw, x, y, word, shift, mask);
    uint rel = (word >> 6) - uint(p_ovl.y);
    if (rel < uint(p_ovl.z))
    {
        uint entry = ovl[uint(p_ovl.x) + rel];
        if (entry != 0u)
            return (ovl[(entry - 1u) * 64u + (word & 63u)] >> shift) & mask;
    }
    return (vram[word] >> shift) & mask;
}

uint applyTexa(uint psm, uint texel)
{
    if (psm == 0x00u)
        return texel;
    bool rgbZero = (texel & 0x00FFFFFFu) == 0u;
    uint a = texel >> 24;
    if (psm == 0x01u)
        a = (u_texa.z != 0u && rgbZero) ? 0u : u_texa.x;
    else if (psm == 0x02u || psm == 0x0Au)
        a = ((a & 0x80u) != 0u) ? u_texa.y : ((u_texa.z != 0u && rgbZero) ? 0u : u_texa.x);
    return (texel & 0x00FFFFFFu) | (a << 24);
}

uint lookupClut(uint index)
{
    uint tpsm = u_tex.z, cpsm = u_tex.w, csm = u_tex2.x, csa = u_tex2.y;
    bool sixteenBit = cpsm == 0x02u || cpsm == 0x0Au;
    bool fourBit = tpsm == 0x14u || tpsm == 0x24u || tpsm == 0x2Cu;
    bool eightBit = tpsm == 0x13u || tpsm == 0x1Bu;
    uint clutBase = (csa & (sixteenBit ? 0x1Fu : 0x0Fu)) << 4;
    uint sourceIndex = fourBit ? (index & 0x0Fu) : index;
    uint clutIndex = (clutBase + sourceIndex) & (sixteenBit ? 0x1FFu : 0x0FFu);
    if (!sixteenBit && csm == 0u && eightBit)
        clutIndex = min((sourceIndex & 0xF0u) + clutBase, 240u) + (sourceIndex & 0x0Fu);
    clutIndex += uint(p_clut.x); // the draw's palette slot in the pool
    if (cpsm == 0x00u)
        return clut[clutIndex] | (clut[clutIndex + 256u] << 16);
    if (cpsm == 0x01u)
        return applyTexa(cpsm, (clut[clutIndex] | (clut[clutIndex + 256u] << 16)) & 0x00FFFFFFu);
    if (sixteenBit)
        return applyTexa(cpsm, rgba5551To8888(clut[clutIndex]));
    return 0xFFFF00FFu;
}

int wrapCoordinate(int coordinate, int size, uint mode, int regionMin, int regionMax)
{
    if (mode == 0u) return int(uint(coordinate) & uint(size - 1));
    if (mode == 1u) return clamp(coordinate, 0, size - 1);
    if (mode == 2u) return min(max(coordinate, regionMin), regionMax);
    return int((uint(coordinate) & uint(regionMin)) | uint(regionMax));
}

uint texel(int u, int v)
{
#if TEXEL_POOL
    if (IS_RUN)
    {
        uint widthLog2 = (v_texel >> 20) & 15u;
        int maxU = (1 << int(widthLog2)) - 1, maxV = (1 << int((v_texel >> 24) & 15u)) - 1;
        u = (v_texel & 0x10000000u) != 0u ? clamp(u, 0, maxU) : u & maxU;
        v = (v_texel & 0x20000000u) != 0u ? clamp(v, 0, maxV) : v & maxV;
        return pool[((v_texel & 0xFFFFFu) << 6) + (uint(v) << widthLog2) + uint(u)];
    }
#endif
    u = wrapCoordinate(u, u_texSize.x, u_tex2.z & 3u, u_region.x, u_region.y);
    v = wrapCoordinate(v, u_texSize.y, (u_tex2.z >> 2) & 3u, u_region.z, u_region.w);
    if (IS_DECODED)
#if TEXEL_POOL
        return pool[uint(p_clut.y) + uint(v) * uint(u_texSize.x) + uint(u)];
#else
        return texelFetch(u_decTex, ivec2(u, v), 0).r;
#endif
    uint psm = u_tex.z;
    uint raw = readTexVram(psm, u_tex.x, u_tex.y, uint(u), uint(v));
    switch (psm)
    {
    case 0x00u: case 0x30u: case 0x01u: case 0x31u:
        return applyTexa(psm, raw);
    case 0x02u: case 0x0Au: case 0x32u: case 0x3Au:
        return applyTexa(psm, rgba5551To8888(raw));
    case 0x13u: case 0x1Bu: case 0x14u: case 0x24u: case 0x2Cu:
        return lookupClut(raw & 0xFFu);
    }
    return 0xFFFF00FFu;
}

// Two 8-bit channels (bits 0-7 and 16-23) blended with an 8-bit weight.
uint lerp2(uint a, uint b, uint w)
{
    uint lo = ((a & 0xFFu) * (256u - w) + (b & 0xFFu) * w + 128u) >> 8;
    uint hi = (((a >> 16) & 0xFFu) * (256u - w) + ((b >> 16) & 0xFFu) * w + 128u) >> 8;
    return lo | (hi << 16);
}

// Texel of a render target used as the texture, in target pixels: GS wrap
// modes apply to the GS texel the pixel belongs to, and the colour goes
// through the same format conversion as a local-memory read.
uint rtTexel(int uh, int vh)
{
    int u = int(floor(float(uh) / float(u_rtScale)));
    int v = int(floor(float(vh) / float(u_rtScale)));
    int su = uh - u * u_rtScale, sv = vh - v * u_rtScale;
    u = wrapCoordinate(u, u_texSize.x, u_tex2.z & 3u, u_region.x, u_region.y);
    v = wrapCoordinate(v, u_texSize.y, (u_tex2.z >> 2) & 3u, u_region.z, u_region.w);
    uint c = packUnorm4x8(texelFetch(u_rtTex, ivec2(u * u_rtScale + su, v * u_rtScale + sv), 0));
    uint psm = u_tex.z;
    return applyTexa(psm, is16BitPsm(psm) ? rgba5551To8888(rgba8888To5551(c)) : c);
}

uint sampleTexture(vec2 uv)
{
    if (IS_TARGET)
    {
        // A pixel drawn at GS position p is texel position p + 0.5, so
        // target pixel k (drawn at k / scale) sits at k / scale + 0.5.
        vec2 s = (uv - 0.5) * float(u_rtScale);
        if (u_tex2.w == 0u)
        {
            ivec2 p = ivec2(floor(s + 0.5));
            if (u_tex.z == 0u && (u_tex2.z & 10u) == 0u && p.x >= 0 && p.y >= 0 && p.x < u_texSize.x * u_rtScale &&
                p.y < u_texSize.y * u_rtScale)
                return packUnorm4x8(texelFetch(u_rtTex, p, 0)); // as below
            return rtTexel(p.x, p.y);
        }
        int u0 = int(floor(s.x)), v0 = int(floor(s.y));
        uint wx = uint((s.x - float(u0)) * 256.0 + 0.5);
        uint wy = uint((s.y - float(v0)) * 256.0 + 0.5);
        // Inside the texture and in 32-bit colour (a full-screen pass): the
        // pixels as they are, no wrapping or conversion to do. Same result.
        if (u_tex.z == 0u && (u_tex2.z & 10u) == 0u && u0 >= 0 && v0 >= 0 && u0 + 1 < u_texSize.x * u_rtScale &&
            v0 + 1 < u_texSize.y * u_rtScale)
        {
            ivec2 p = ivec2(u0, v0);
            uvec4 top = uvec4(texelFetch(u_rtTex, p, 0) * 255.0 + 0.5) * (256u - wx) +
                        uvec4(texelFetch(u_rtTex, p + ivec2(1, 0), 0) * 255.0 + 0.5) * wx;
            uvec4 low = uvec4(texelFetch(u_rtTex, p + ivec2(0, 1), 0) * 255.0 + 0.5) * (256u - wx) +
                        uvec4(texelFetch(u_rtTex, p + ivec2(1, 1), 0) * 255.0 + 0.5) * wx;
            uvec4 c = (((top + 128u) >> 8) * (256u - wy) + ((low + 128u) >> 8) * wy + 128u) >> 8;
            return c.r | (c.g << 8) | (c.b << 16) | (c.a << 24);
        }
        uint c00 = rtTexel(u0, v0), c10 = rtTexel(u0 + 1, v0), c01 = rtTexel(u0, v0 + 1), c11 = rtTexel(u0 + 1, v0 + 1);
        uint even = lerp2(lerp2(c00 & 0x00FF00FFu, c10 & 0x00FF00FFu, wx), lerp2(c01 & 0x00FF00FFu, c11 & 0x00FF00FFu, wx), wy);
        uint odd = lerp2(lerp2((c00 >> 8) & 0x00FF00FFu, (c10 >> 8) & 0x00FF00FFu, wx),
                         lerp2((c01 >> 8) & 0x00FF00FFu, (c11 >> 8) & 0x00FF00FFu, wx), wy);
        return even | (odd << 8);
    }
    if (!textureLinear())
        return texel(int(uv.x), int(uv.y));
    vec2 s = uv - 0.5;
    int u0 = int(floor(s.x)), v0 = int(floor(s.y));
    uint wx = uint((s.x - float(u0)) * 256.0 + 0.5);
    uint wy = uint((s.y - float(v0)) * 256.0 + 0.5);
    uint c00 = texel(u0, v0), c10 = texel(u0 + 1, v0), c01 = texel(u0, v0 + 1), c11 = texel(u0 + 1, v0 + 1);
    uint even = lerp2(lerp2(c00 & 0x00FF00FFu, c10 & 0x00FF00FFu, wx), lerp2(c01 & 0x00FF00FFu, c11 & 0x00FF00FFu, wx), wy);
    uint odd = lerp2(lerp2((c00 >> 8) & 0x00FF00FFu, (c10 >> 8) & 0x00FF00FFu, wx),
                     lerp2((c01 >> 8) & 0x00FF00FFu, (c11 >> 8) & 0x00FF00FFu, wx), wy);
    return even | (odd << 8);
}

void main()
{
    vec4 cf = floor(v_color * 255.0 + 0.5);
    vec4 c = cf;
    if (IS_TEXTURED)
    {
        float q = abs(v_stq.z) > 1.0e-8 ? v_stq.z : 1.0;
        vec2 uv = v_stq.xy * (1.0 / q) * vec2(textureSizeGs());
        vec4 ct;
        if (IS_IMAGE)
        {
            ct = floor(texture(u_replTex, vec3(uv / vec2(u_texSize), float(p_clut.z))) * 255.0 + 0.5);
        }
#if TEXEL_POOL && PACK_UNITS
        else if (isPack())
        {
            ct = floor(packTexel(v_stq.xy * (1.0 / q)) * 255.0 + 0.5);
        }
#endif
        else
        {
            uint t = sampleTexture(uv);
            ct = vec4(float(t & 0xFFu), float((t >> 8) & 0xFFu), float((t >> 16) & 0xFFu), float(t >> 24));
        }
        if (u_tfx == 0)
        {
            c.rgb = min(floor(ct.rgb * cf.rgb / 128.0), 255.0);
            c.a = textureAlpha() ? min(floor(ct.a * cf.a / 128.0), 255.0) : cf.a;
        }
        else if (u_tfx == 1)
        {
            c.rgb = ct.rgb;
            c.a = textureAlpha() ? ct.a : cf.a;
        }
        else
        {
            c.rgb = min(floor(ct.rgb * cf.rgb / 128.0) + cf.a, 255.0);
            c.a = textureAlpha() ? ((u_tfx == 2) ? min(ct.a + cf.a, 255.0) : ct.a) : cf.a;
        }
    }
    if (u_fge != 0)
    {
        float f = floor(v_fog * 255.0 + 0.5);
        c.rgb = floor(f * c.rgb / 256.0) + floor((255.0 - f) * u_fogColor / 256.0);
    }

    if (u_ate != 0)
    {
        float aref = float(u_aref);
        bool pass = true;
        switch (u_atst)
        {
        case 0: pass = false; break;
        case 1: pass = true; break;
        case 2: pass = c.a < aref; break;
        case 3: pass = c.a <= aref; break;
        case 4: pass = c.a == aref; break;
        case 5: pass = c.a >= aref; break;
        case 6: pass = c.a > aref; break;
        default: pass = c.a != aref; break;
        }
        // AFAIL: 0 KEEP; FB_ONLY / RGB_ONLY still write colour (Z write is
        // not per-fragment controllable here); ZB_ONLY drops colour.
        if ((u_alphaPass == 1 && !pass) || (u_alphaPass == 2 && pass) ||
            (!pass && (u_afail == 0 || u_afail == 2)))
            discard;
    }

    if (u_date != 0)
    {
        float ad = texelFetch(u_target, ivec2(gl_FragCoord.xy), 0).a * 255.0;
        if ((ad >= 128.0) != (u_datm != 0))
            discard;
    }

    float storedAlpha = c.a;
    if (u_fba != 0)
        storedAlpha = max(storedAlpha, mod(storedAlpha, 128.0) + 128.0);

    if (u_abe != 0)
    {
        float cAlpha = (u_csel == 0) ? c.a
                     : (u_csel == 1) ? floor(texelFetch(u_target, ivec2(gl_FragCoord.xy), 0).a * 255.0 + 0.5)
                     : u_fix;
        float k = cAlpha / 128.0;
        float alphaS = k * u_blend.x + u_blend.y;
        float alphaD = k * u_blend.z + u_blend.w;
        if (u_pabe != 0 && c.a < 128.0)
        {
            alphaS = 1.0;
            alphaD = 0.0;
        }
        o_color = vec4(min(c.rgb * abs(alphaS), 255.0) / 255.0, storedAlpha / 255.0);
        o_factor = vec4(clamp(abs(alphaD), 0.0, 1.0));
    }
    else
    {
        o_color = vec4(c.rgb / 255.0, storedAlpha / 255.0);
        o_factor = vec4(0.0);
    }
}
)";

        // Upscaled display output: the PCRTC merge of the two read circuits
        // (circuit 2 or the background below, circuit 1 blended over it).
        const char *kComposeShader = R"(#version 450 core
layout(binding = 0) uniform sampler2D u_circuit1;
layout(binding = 1) uniform sampler2D u_circuit2;
layout(binding = 2) uniform sampler2D u_overlay1; // screen-space overlay mask for circuit 1
uniform ivec4 u_rect1; // read origin and size in target pixels; size 0 = circuit off
uniform ivec4 u_rect2;
uniform vec3 u_bg;
uniform vec2 u_mode;   // MMOD ALP factor (or < 0: circuit 1's alpha), SLBG
uniform float u_overlayValid; // 0 = no mask (nothing to exclude)
uniform float u_overlayToAlpha; // 1 = put the mask in alpha for the blur pass
uniform float u_overlayDebug; // 1 = show the mask itself (PS2X_OVERLAY_MASK_DEBUG)
out vec4 o_color;
void main()
{
    ivec2 p = ivec2(gl_FragCoord.xy);
    vec3 dst = u_bg;
    if (u_rect2.z > 0 && u_mode.y == 0.0 && p.x < u_rect2.z && p.y < u_rect2.w)
        dst = texelFetch(u_circuit2, u_rect2.xy + p, 0).rgb;
    if (u_rect1.z > 0 && p.x < u_rect1.z && p.y < u_rect1.w)
    {
        vec4 src = texelFetch(u_circuit1, u_rect1.xy + p, 0);
        float factor = u_mode.x >= 0.0 ? u_mode.x : min(1.0, src.a * 2.0);
        dst = mix(dst, src.rgb, factor);
    }
    // The overlay mask: 1 where a screen-space primitive was drawn (the HUD, the
    // minimap). Those do not move with the camera, so the motion blur and frame
    // interpolation must leave them alone. It rides in alpha for the blur pass
    // (0 = leave alone, 1 = warp), and only when something will consume it - the
    // display texture itself must stay opaque.
    float overlay = 0.0;
    if (u_overlayValid > 0.5 && u_rect1.z > 0 && p.x < u_rect1.z && p.y < u_rect1.w)
        overlay = texelFetch(u_overlay1, u_rect1.xy + p, 0).r;
    if (u_overlayDebug > 0.5)
    {
        o_color = vec4(overlay, 0.0, 0.0, 1.0); // red = left alone by the blur
        return;
    }
    o_color = vec4(dst, u_overlayToAlpha > 0.5 ? 1.0 - overlay : 1.0);
}
)";

        // Screen-space overlay mask: 1 wherever an overlay primitive lands. The
        // vertex shader is the draw one, so the geometry lands in the same place.
        const char *kMaskFragmentShader = R"(#version 450 core
out float o_mask;
void main()
{
    o_mask = 1.0;
}
)";

        // The same, for a pass that copies one target into another: the mask
        // follows the image, sampled the same way the draw shader samples the
        // source - the ST is normalized, so it becomes texels via the source's
        // size, then the render-target scale maps into the target's texels.
        const char *kMaskCopyFragmentShader = R"(#version 450 core
noperspective in vec3 v_stq;
uniform sampler2D u_srcMask;
uniform vec2 u_srcSize;   // the source target's size in GS texels
uniform float u_srcScale; // its render-target scale
out float o_mask;
void main()
{
    vec2 uv = v_stq.xy * (1.0 / v_stq.z) * u_srcSize;
    vec2 s = (uv - 0.5) * u_srcScale;
    ivec2 texel = ivec2(floor(s.x + 0.5), floor(s.y + 0.5));
    texel = clamp(texel, ivec2(0), ivec2(u_srcSize * u_srcScale) - 1);
    o_mask = texelFetch(u_srcMask, texel, 0).r;
}
)";

        // Motion blur: smear the composed frame along the camera's own motion.
        // u_warp maps a current screen coordinate to where that content was in
        // the previous frame (see ps2CameraHomography), so uv - prev is the
        // per-pixel screen motion over one frame and the taps run from uv back
        // along it. That is a shutter: the picture is integrated over the
        // interval the frame represents. Deliberately not a blend against the
        // previous frame - that accumulates, and an accumulated frame reads as a
        // sharp double image (ghosting) rather than a blur.
        //
        // The compose puts the overlay mask in alpha (1 = world, 0 = HUD), so the
        // smear is scaled per pixel: the HUD and the minimap are drawn in screen
        // space and do not move with the camera, so they must stay sharp.
        const char *kBlurShader = R"(#version 450 core
layout(binding = 0) uniform sampler2D u_current;
// Column-major, passed as three columns.
uniform vec3 u_warp0;
uniform vec3 u_warp1;
uniform vec3 u_warp2;
uniform vec2 u_size;      // composed size in pixels
uniform float u_shutter;  // smear length in frames of camera motion (0 = off)
out vec4 o_color;
const int kTaps = 6;
void main()
{
    vec2 uv = gl_FragCoord.xy / u_size;
    vec4 cur = texture(u_current, uv);
    // 1 = world, 0 = screen-space overlay. Take the minimum of the neighbours
    // too: the mask is resampled as it travels through the game's frame copies,
    // so its edge can land a texel either side of the HUD, and a pixel adjacent
    // to the HUD that flickers between blurred and sharp reads as the HUD itself
    // jittering.
    vec2 texel = 1.0 / u_size;
    float mask = min(min(min(cur.a, texture(u_current, uv + vec2(texel.x, 0.0)).a),
                         texture(u_current, uv - vec2(texel.x, 0.0)).a),
                     min(texture(u_current, uv + vec2(0.0, texel.y)).a,
                         texture(u_current, uv - vec2(0.0, texel.y)).a));
    if (u_shutter <= 0.0 || mask <= 0.0)
    {
        o_color = vec4(cur.rgb, 1.0);
        return;
    }
    // v-down homography, v-up gl_FragCoord: see the synthesis shader's note.
    vec2 uvD = vec2(uv.x, 1.0 - uv.y);
    vec3 q = mat3(u_warp0, u_warp1, u_warp2) * vec3(uvD, 1.0);
    vec2 prevD = q.xy / q.z;
    vec2 prev = vec2(prevD.x, 1.0 - prevD.y);
    vec2 motion = (uv - prev) * u_shutter * mask;
    vec4 acc = vec4(0.0);
    for (int i = 0; i < kTaps; ++i)
    {
        float t = float(i) / float(kTaps - 1);
        acc += texture(u_current, clamp(uv - motion * t, vec2(0.0), vec2(1.0)));
    }
    o_color = vec4((acc / float(kTaps)).rgb, 1.0);
}
)";

        // Frame interpolation: warp the last composed frame forward by half the
        // last camera motion, so the frame shown between two game pictures is the
        // midpoint of the motion rather than a repeat. The overlays must not move
        // - the HUD is identical in both pictures - so where the mask says overlay
        // the source is taken as-is.
        const char *kSynthShader = R"(#version 450 core
layout(binding = 0) uniform sampler2D u_source;
layout(binding = 1) uniform sampler2D u_mask;
layout(binding = 2) uniform sampler2D u_next; // the newest picture
uniform vec3 u_warp0; // output -> previous picture, column-major
uniform vec3 u_warp1;
uniform vec3 u_warp2;
uniform vec3 u_back0; // output -> newest picture
uniform vec3 u_back1;
uniform vec3 u_back2;
uniform float u_t;         // how far the sweep has got (0 = previous picture)
uniform float u_nextValid;
uniform vec2 u_size;
uniform vec2 u_maskCoordScale; // mask texels per output texel (1 when full size)
uniform float u_maskValid;
layout(binding = 3) uniform sampler2D u_maskNext; // the newest picture's overlay mask
out vec4 o_color;
// The pictures' own overlay masks (snapshotted at their compose, so always
// complete and aligned), eroded by a texel so an edge cannot flicker.
float maskAt(sampler2D m)
{
    ivec2 mp = ivec2(gl_FragCoord.xy * u_maskCoordScale);
    return min(min(min(texelFetch(m, mp, 0).r, texelFetch(m, mp + ivec2(1, 0), 0).r),
                   texelFetch(m, mp + ivec2(-1, 0), 0).r),
               min(texelFetch(m, mp + ivec2(0, 1), 0).r, texelFetch(m, mp + ivec2(0, -1), 0).r));
}
void main()
{
    vec2 uv = gl_FragCoord.xy / u_size;
    if (u_maskValid > 0.5)
    {
        // An overlay (HUD, minimap, text) does not move with the camera: show
        // it where it is, from the newest picture if it is there.
        if (maskAt(u_maskNext) > 0.0 && u_nextValid > 0.5)
        {
            o_color = vec4(texture(u_next, uv).rgb, 1.0);
            return;
        }
        if (maskAt(u_mask) > 0.0)
        {
            o_color = vec4(texture(u_source, uv).rgb, 1.0);
            return;
        }
    }
    // Static pixels: identical at the same screen position in both pictures
    // (with their neighbours) do not move - the HUD, the minimap, text. The
    // overlay mask misses most of VCS's HUD, so this is what keeps it still;
    // in the moving world a pixel almost never matches itself in place, and
    // where it does (flat sky) showing it unwarped looks the same anyway.
    if (u_nextValid > 0.5)
    {
        vec2 texel = 1.0 / vec2(textureSize(u_next, 0));
        float diff = 0.0;
        for (int i = 0; i < 5; ++i)
        {
            vec2 o = i == 0 ? vec2(0.0) : (i == 1 ? vec2(texel.x, 0.0) : (i == 2 ? vec2(-texel.x, 0.0) :
                     (i == 3 ? vec2(0.0, texel.y) : vec2(0.0, -texel.y))));
            vec3 d = abs(texture(u_next, uv + o).rgb - texture(u_source, uv + o).rgb);
            diff = max(diff, max(d.r, max(d.g, d.b)));
        }
        if (diff < 0.02)
        {
            o_color = vec4(texture(u_next, uv).rgb, 1.0);
            return;
        }
    }
    // The homography is built in the picture's v-down convention (see the note
    // in ps2_camera.h) while gl_FragCoord is v-up, so flip around it. The
    // identity case is unaffected - which is why this only ever showed as
    // motion, and looked like the whole screen warping when the mouse moved.
    vec2 uvD = vec2(uv.x, 1.0 - uv.y);
    vec3 q = mat3(u_warp0, u_warp1, u_warp2) * vec3(uvD, 1.0);
    vec2 srcD = q.xy / q.z;
    vec2 src = vec2(srcD.x, 1.0 - srcD.y);
    // Two-way: the previous picture warped forward and the newest one warped
    // back, blended by how far the sweep has got. A single warped picture has
    // nothing for the strip a turn uncovers at the screen edge (it was
    // clamp-stretched: a smeared band appearing and vanishing every game frame)
    // and slides near and far things alike against the true parallax; with two,
    // an uncovered pixel comes from the picture that has it, and parallax
    // errors meet in the middle instead of sliding and snapping.
    vec3 r = mat3(u_back0, u_back1, u_back2) * vec3(uvD, 1.0);
    vec2 nxtD = r.xy / r.z;
    vec2 nxt = vec2(nxtD.x, 1.0 - nxtD.y);
    const float edge = 0.002;
    float inPrev = (all(greaterThanEqual(src, vec2(-edge))) && all(lessThanEqual(src, vec2(1.0 + edge))) && q.z > 0.0) ? 1.0 : 0.0;
    float inNext = (u_nextValid > 0.5 && all(greaterThanEqual(nxt, vec2(-edge))) && all(lessThanEqual(nxt, vec2(1.0 + edge))) && r.z > 0.0) ? 1.0 : 0.0;
    float wPrev = (1.0 - u_t) * inPrev;
    float wNext = u_t * inNext;
    if (wPrev + wNext <= 0.0)
    {
        // Neither covers it with weight: whichever covers it at all.
        wPrev = inPrev;
        wNext = inNext;
    }
    vec3 colour;
    if (wPrev + wNext <= 0.0)
        colour = texture(u_source, clamp(src, vec2(0.0), vec2(1.0))).rgb;
    else
        colour = (texture(u_source, clamp(src, vec2(0.0), vec2(1.0))).rgb * wPrev +
                  texture(u_next, clamp(nxt, vec2(0.0), vec2(1.0))).rgb * wNext) / (wPrev + wNext);
    o_color = vec4(colour, 1.0);
}
)";

        // The composed picture's overlay mask, at the composed size, fetched
        // exactly as the compose fetches it (u_rect1 of the top circuit).
        const char *kMaskSnapShader = R"(#version 450 core
layout(binding = 0) uniform sampler2D u_overlay;
uniform ivec4 u_rect;
uniform float u_valid;
out float o_mask;
void main()
{
    ivec2 p = ivec2(gl_FragCoord.xy);
    o_mask = (u_valid > 0.5 && p.x < u_rect.z && p.y < u_rect.w) ? texelFetch(u_overlay, u_rect.xy + p, 0).r : 0.0;
}
)";

        // gl_Layer in the vertex shader, by either name.
        const char *kLayerExtensions = "#extension GL_ARB_shader_viewport_layer_array : enable\n"
                                       "#extension GL_AMD_vertex_shader_layer : enable\n";

        // Full-target triangle for load passes (rows limited by the scissor).
        const char *kFullscreenVertexShader = R"(#version 450 core
void main()
{
    vec2 p = vec2((gl_VertexID & 1) * 4 - 1, (gl_VertexID & 2) * 2 - 1);
    gl_Position = vec4(p, 0.0, 1.0);
}
)";

        // VRAM -> colour target.
        const char *kLoadColorShader = R"(
uniform uvec3 u_buffer; // block, bw, psm
uniform uint u_scale;   // target pixels per GS pixel (nearest upscale)
out vec4 o_color;
void main()
{
    uint x = uint(gl_FragCoord.x) / u_scale, y = uint(gl_FragCoord.y) / u_scale;
    uint raw = readVram(u_buffer.z, u_buffer.x, u_buffer.y, x, y);
    uint c = is16BitPsm(u_buffer.z) ? rgba5551To8888(raw)
           : (u_buffer.z == 0x01u ? ((raw & 0x00FFFFFFu) | 0x80000000u) : raw);
    o_color = unpackUnorm4x8(c);
}
)";

        // VRAM -> depth target.
        const char *kLoadDepthShader = R"(
uniform uvec3 u_buffer; // block, bw, psm
uniform uint u_scale;
void main()
{
    uint x = uint(gl_FragCoord.x) / u_scale, y = uint(gl_FragCoord.y) / u_scale;
    uint raw = readVram(u_buffer.z, u_buffer.x, u_buffer.y, x, y);
    gl_FragDepth = float(double(raw) * (1.0LF / 4294967296.0LF));
}
)";

        // Target rows -> VRAM.
        const char *kResolveShader = R"(
layout(local_size_x = 64, local_size_y = 4) in;
layout(binding = 0) uniform sampler2D u_source;
uniform uvec4 u_buffer; // block, bw, psm, depth
uniform uvec3 u_rows;   // first row, row count, width
uniform uint u_scale;   // each GS pixel takes the target pixel at its sample point
void main()
{
    uint x = gl_GlobalInvocationID.x, y = gl_GlobalInvocationID.y;
    if (x >= u_rows.z || y >= u_rows.y)
        return;
    y += u_rows.x;
    vec4 t = texelFetch(u_source, ivec2(x * u_scale, y * u_scale), 0);
    uint value;
    if (u_buffer.w != 0u)
    {
        double d = double(t.r) * 4294967296.0LF;
        value = d >= 4294967295.0LF ? 0xFFFFFFFFu : uint(floor(d + 0.0625LF));
    }
    else
    {
        uint c = packUnorm4x8(t);
        value = is16BitPsm(u_buffer.z) ? rgba8888To5551(c) : c;
    }
    writeVram(u_buffer.z, u_buffer.x, u_buffer.y, x, y, value);
}
)";

        // Host -> local transfer of `count` pixels from the staging stream.
        const char *kHostToLocalShader = R"(
layout(local_size_x = 64) in;
layout(std430, binding = 3) readonly buffer StagingBuffer { uint staging[]; };
uniform uvec4 u_dest;  // DBP, DBW, DPSM, RRW
uniform uvec4 u_pos;   // DSAX, DSAY, first pixel, count
uniform uint u_bits;   // stream bits per pixel
uint stagingByte(uint i) { return (staging[i >> 2] >> ((i & 3u) * 8u)) & 0xFFu; }
void main()
{
    uint i = gl_GlobalInvocationID.x;
    if (i >= u_pos.w)
        return;
    uint value;
    if (u_bits == 32u)
        value = staging[i];
    else if (u_bits == 24u)
        value = stagingByte(i * 3u) | (stagingByte(i * 3u + 1u) << 8) | (stagingByte(i * 3u + 2u) << 16);
    else if (u_bits == 16u)
        value = (staging[i >> 1] >> ((i & 1u) * 16u)) & 0xFFFFu;
    else if (u_bits == 8u)
        value = stagingByte(i);
    else
        value = (stagingByte(i >> 1) >> ((i & 1u) * 4u)) & 0xFu;
    uint pixel = u_pos.z + i;
    writeVram(u_dest.z, u_dest.x, u_dest.y, u_pos.x + pixel % u_dest.w, u_pos.y + pixel / u_dest.w, value);
}
)";

        // Local -> local transfer; `u_serial` copies in order on one thread
        // when source and destination overlap.
        const char *kLocalToLocalShader = R"(
layout(local_size_x = 64) in;
uniform uvec4 u_source; // SBP, SBW, SPSM, SSAX
uniform uvec4 u_dest;   // DBP, DBW, DPSM, DSAX
uniform uvec4 u_rect;   // RRW, RRH, SSAY, DSAY
uniform uvec2 u_mode;   // DIR, serial
void copyPixel(uint pixel)
{
    uint x = pixel % u_rect.x, y = pixel / u_rect.x;
    if ((u_mode.x & 2u) != 0u) x = u_rect.x - x - 1u;
    if ((u_mode.x & 1u) != 0u) y = u_rect.y - y - 1u;
    uint value = readVram(u_source.z, u_source.x, u_source.y, x + u_source.w, y + u_rect.z);
    writeVram(u_dest.z, u_dest.x, u_dest.y, x + u_dest.w, y + u_rect.w, value);
}
void main()
{
    uint total = u_rect.x * u_rect.y;
    if (u_mode.y != 0u)
    {
        if (gl_GlobalInvocationID.x == 0u)
            for (uint pixel = 0u; pixel < total; ++pixel)
                copyPixel(pixel);
        return;
    }
    if (gl_GlobalInvocationID.x < total)
        copyPixel(gl_GlobalInvocationID.x);
}
)";

        // CLUT buffer load (GSCpuBackend::LoadClutUnlocked); one entry per
        // invocation. The CLUT holds 512 16-bit entries, one per uint.
        const char *kClutLoadShader = R"(
layout(local_size_x = 256) in;
layout(std430, binding = 2) buffer ClutBuffer { uint clut[]; };
uniform uvec4 u_clut;  // CPSM, CBP, CSM, CSA
uniform uvec4 u_clut2; // CBW, COU, COV, four-bit
uniform uint u_clutBase; // the pool slot being written (entry index)
void main()
{
    uint entry = gl_LocalInvocationID.x;
    uint cpsm = u_clut.x;
    bool fourBit = u_clut2.w != 0u;
    bool sixteenBit = cpsm == 0x02u || cpsm == 0x0Au;
    uint entryCount = fourBit ? 16u : 256u;
    uint destinationBase = (u_clut.w & (sixteenBit ? 0x1Fu : 0x0Fu)) << 4;
    bool csm1Suffix = u_clut.z == 0u && !sixteenBit && !fourBit;
    uint firstEntry = csm1Suffix ? destinationBase : 0u;
    if (entry < firstEntry || entry >= entryCount)
        return;
    uint sourceX, sourceY, sourceWidth = 1u;
    if (u_clut.z == 0u)
    {
        uint index = (entry & ~0x18u) | ((entry & 0x08u) << 1) | ((entry & 0x10u) >> 1);
        sourceX = index & 0x0Fu;
        sourceY = index >> 4;
    }
    else
    {
        sourceWidth = u_clut2.x != 0u ? u_clut2.x : 1u;
        sourceX = (u_clut2.y << 4) + entry;
        sourceY = u_clut2.z;
    }
    uint raw = readVram(cpsm, u_clut.y, sourceWidth, sourceX, sourceY);
    uint destination = (csm1Suffix ? entry : destinationBase + entry) & (sixteenBit ? 0x1FFu : 0x0FFu);
    if (sixteenBit)
    {
        clut[u_clutBase + destination] = raw & 0xFFFFu;
    }
    else
    {
        clut[u_clutBase + destination] = raw & 0xFFFFu;
        clut[u_clutBase + destination + 256u] = raw >> 16;
    }
}
)";

        GLuint compileShader(GL &gl, GLenum type, const std::string &source)
        {
            GLuint shader = gl.glCreateShader(type);
            const char *text = source.c_str();
            gl.glShaderSource(shader, 1, &text, nullptr);
            gl.glCompileShader(shader);
            GLint ok = 0;
            gl.glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
            if (!ok)
            {
                char log[4096];
                gl.glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
                std::cerr << "[gs:gpu] shader compile error:\n"
                          << log << std::endl;
            }
            return shader;
        }

        GLuint linkProgram(GL &gl, std::initializer_list<GLuint> shaders)
        {
            GLuint program = gl.glCreateProgram();
            for (GLuint shader : shaders)
                gl.glAttachShader(program, shader);
            gl.glLinkProgram(program);
            GLint ok = 0;
            gl.glGetProgramiv(program, GL_LINK_STATUS, &ok);
            if (!ok)
            {
                char log[4096];
                gl.glGetProgramInfoLog(program, sizeof(log), nullptr, log);
                std::cerr << "[gs:gpu] program link error:\n"
                          << log << std::endl;
            }
            for (GLuint shader : shaders)
                gl.glDeleteShader(shader);
            return program;
        }
    }

    bool Renderer::DrawKey::operator==(const DrawKey &other) const
    {
        return std::memcmp(this, &other, sizeof(DrawKey)) == 0;
    }

    Renderer::Renderer()
        : m_cpu(std::make_unique<GSCpuBackend>())
    {
        std::string error;
        if (m_context.create(error))
        {
            const auto *renderer = reinterpret_cast<const char *>(m_context.gl.glGetString(GL_RENDERER));
            const auto *version = reinterpret_cast<const char *>(m_context.gl.glGetString(GL_VERSION));
            std::cerr << "[gs:gpu] OpenGL " << (version ? version : "?") << " on " << (renderer ? renderer : "?")
                      << (m_context.sharedWithHost() ? " [shares the window's context]" : " [own context]") << std::endl;
            std::snprintf(g_gsGpuInfo, sizeof(g_gsGpuInfo), "OpenGL %s on %s%s", version ? version : "?",
                          renderer ? renderer : "?", m_context.sharedWithHost() ? ", sharing the window's context" : "");
            m_gpu = std::getenv("PS2X_GS_GPU_CPU") == nullptr; // debug: keep the CPU path
            gsgpu::driverWithoutThreads(1u, m_context.gl.glEnable, m_context.gl.glDebugMessageCallback);
            if (m_gpu)
                initGpuObjects();
            g_gsGpuActive.store(m_gpu, std::memory_order_relaxed);
            if (const char *env = std::getenv("PS2X_GS_SCALE"))
                g_gsGpuScaleRequest.store(static_cast<uint32_t>(std::atoi(env)), std::memory_order_relaxed);
            else
                ps2HostSettingsGpuIdentified(); // Auto's guess depends on this GPU
            // PS2X_GS_PRESENT_SIZE=<w>x<h>: pretend the host window is this
            // size (tests the readback cap without a window).
            if (const char *env = std::getenv("PS2X_GS_PRESENT_SIZE"))
            {
                unsigned w = 0, h = 0;
                if (std::sscanf(env, "%ux%u", &w, &h) == 2)
                {
                    g_gsGpuPresentWidth.store(w, std::memory_order_relaxed);
                    g_gsGpuPresentHeight.store(h, std::memory_order_relaxed);
                }
            }
            m_scale = std::clamp<uint32_t>(g_gsGpuScaleRequest.load(std::memory_order_relaxed), 1u, 8u);
            m_requestedScale.store(m_scale, std::memory_order_relaxed);
        }
        else
        {
            std::cerr << "[gs:gpu] no GPU context (" << error << "); using the CPU rasterizer" << std::endl;
        }
    }

    Renderer::~Renderer()
    {
        stopGeomWorker();
        stopReplacementWorker();
        if (m_gpu && m_vram)
        {
            flushBatch();
            readbackVram(); // leave local memory complete for the owner
        }
        if (m_gpu)
        {
            destroyReadbackRing();
            destroyStreamRing(m_vertexRing);
            destroyStreamRing(m_indexRing);
            destroyStreamRing(m_stagingRing);
            destroyStreamRing(m_uniformRing);
            destroyStreamRing(m_ovlRing);
            if (m_drawParamsBuffer)
                m_context.gl.glDeleteBuffers(1, &m_drawParamsBuffer);
            m_drawParamsBuffer = 0;
            if (std::getenv("PS2X_GS_GPU_TEX_CACHE_STATS"))
                std::cerr << "[gs:texcache] since last report: hits=" << m_statDecodeHits << " decodes=" << m_statDecodeMisses
                          << " uncached=" << m_statDecodeSkips << " entries=" << m_decoded.size()
                          << " MB=" << (m_decodedBytes >> 20) << std::endl;
            clearDecodedTextures();
            if (m_texelBuffer != 0)
                m_context.gl.glDeleteBuffers(1, &m_texelBuffer);
            m_texelBuffer = 0;
        }
        if (std::getenv("PS2X_TEXREPL_STATS") && replacementsActive())
            emitTexreplStats();
        if (std::getenv("PS2X_GS_GPU_STATS"))
        {
            std::cerr << "[gs:gpu] draws=" << m_statDraws << " merged=" << m_statParts << " resolves=" << m_statResolves << " loads=" << m_statLoads
                      << " readbacks=" << m_statReadbacks << " clutLoads=" << m_statClutLoads << " repeatUploads=" << m_statRepeatUploads
                      << " transfers=" << m_statTransfers << " overlayUploads=" << m_statOvlUploads
                      << " overlaySyncs=" << m_statOvlSyncs << " overlayTables=" << m_statOvlSnapshots << std::endl;
            std::cerr << "  time: readback=" << m_timeReadback << " draw=" << m_timeDraw << " present=" << m_timePresent
                      << std::endl;
            for (auto &t : m_targets)
                std::cerr << "  target block=" << t->block << " bw=" << t->bw << " psm=" << int(t->psm) << " depth=" << t->depth
                          << " rows=" << t->usedRows << " bytes=[" << t->beginByte << "," << t->endByte << ")" << std::endl;
            for (auto &r : m_statResolveReasons)
                std::cerr << "  resolves[" << r.first << "]=" << r.second << std::endl;
        }
    }

    void Renderer::setUniformBits(Program &program, GLint location, UniformKind kind, uint32_t count,
                                  const uint32_t *bits)
    {
        if (location < 0)
            return; // inactive uniform: nothing to set
        if (static_cast<size_t>(location) >= program.uniforms.size())
            program.uniforms.resize(static_cast<size_t>(location) + 1u);
        UniformSlot &slot = program.uniforms[static_cast<size_t>(location)];
        if (slot.valid != 0u && slot.count == count && slot.kind == kind &&
            std::memcmp(slot.bits, bits, count * sizeof(uint32_t)) == 0)
        {
            gpuStat(g_gsGpuUniformSkips);
            return;
        }
        slot.valid = 1u;
        slot.count = static_cast<uint8_t>(count);
        slot.kind = kind;
        std::memcpy(slot.bits, bits, count * sizeof(uint32_t));
        GL &gl = m_context.gl;
        switch (kind)
        {
        case UniformKind::Int:
            switch (count)
            {
            case 1u: gl.glProgramUniform1i(program.id, location, static_cast<GLint>(bits[0])); break;
            case 2u: gl.glProgramUniform2i(program.id, location, static_cast<GLint>(bits[0]), static_cast<GLint>(bits[1])); break;
            case 4u: gl.glProgramUniform4i(program.id, location, static_cast<GLint>(bits[0]), static_cast<GLint>(bits[1]), static_cast<GLint>(bits[2]), static_cast<GLint>(bits[3])); break;
            default: break;
            }
            break;
        case UniformKind::Uint:
            switch (count)
            {
            case 1u: gl.glProgramUniform1ui(program.id, location, bits[0]); break;
            case 2u: gl.glProgramUniform2ui(program.id, location, bits[0], bits[1]); break;
            case 3u: gl.glProgramUniform3ui(program.id, location, bits[0], bits[1], bits[2]); break;
            case 4u: gl.glProgramUniform4ui(program.id, location, bits[0], bits[1], bits[2], bits[3]); break;
            default: break;
            }
            break;
        case UniformKind::Float:
        {
            float f[4] = {};
            std::memcpy(f, bits, count * sizeof(uint32_t));
            switch (count)
            {
            case 1u: gl.glProgramUniform1f(program.id, location, f[0]); break;
            case 2u: gl.glProgramUniform2f(program.id, location, f[0], f[1]); break;
            case 3u: gl.glProgramUniform3f(program.id, location, f[0], f[1], f[2]); break;
            case 4u: gl.glProgramUniform4f(program.id, location, f[0], f[1], f[2], f[3]); break;
            default: break;
            }
            break;
        }
        }
    }

    GLint Renderer::uniform(Program &program, const char *name)
    {
        auto it = program.locations.find(name);
        if (it != program.locations.end())
            return it->second;
        const GLint location = m_context.gl.glGetUniformLocation(program.id, name);
        program.locations.emplace(name, location);
        return location;
    }

    // The program of the game's draws. With units for the pictures of a texture
    // pack only while one is loaded: they cost nothing without.
    void Renderer::buildDrawProgram(uint32_t packUnits)
    {
        GL &gl = m_context.gl;
        // Only the Pool program knows the packs.
        const bool packsOnly = m_draws[kDrawAny].id != 0 && packUnits != m_packUnitCount;
        m_packUnitCount = packUnits;
        // Its vertex stage reads u_targetSize from DrawParams; the mask programs
        // keep the plain-uniform kVertexShader.
        std::string vertex = kVertexShader;
        const std::string plain = "uniform vec2 u_targetSize;\n";
        vertex.replace(vertex.find(plain), plain.size(), kDrawParamsGlsl);
        const std::string body = "void main()\n{\n";
        if (m_texelBuffer != 0)
            vertex.replace(vertex.find(body), body.size(),
                           "layout(location = 5) in uint a_texel;\nflat out uint v_texel;\n" + body + "    v_texel = a_texel;\n");
        if (m_layerRoom != 0u)
        {
            // A fog of 0 to 1 leaves the top two bits of its float free.
            const std::string version = "#version 450 core\n", fog = "    v_fog = a_fog;\n",
                              input = "layout(location = 4) in float a_fog;\n";
            vertex.replace(vertex.find(fog), fog.size(),
                           std::string("    v_fog = uintBitsToFloat(a_fogLayer & 0x3FFFFFFFu);\n") +
                               (m_layeredDraws ? "    gl_Layer = int(a_fogLayer >> 30);\n" : ""));
            vertex.replace(vertex.find(input), input.size(), "layout(location = 6) in uint a_fogLayer;\n");
            if (m_layeredDraws)
                vertex.replace(vertex.find(version), version.size(), version + kLayerExtensions);
        }
        std::string cases;
        for (uint32_t i = 0; i < packUnits; ++i)
            cases += "    case " + std::to_string(i) + ": return texture(u_packs[" + std::to_string(i) + "], at);\n";
        std::string fragment = kFragmentShader;
        const std::string mark = "//PACK_CASES\n";
        fragment.replace(fragment.find(mark), mark.size(), cases);
        for (uint32_t i = 0; i < std::size(m_draws); ++i)
        {
            // Twice each: without and with the second colour output (FACTOR_OUT).
            const uint32_t kind = i % kDrawKinds;
            if (kind == kDrawPool ? m_texelBuffer == 0 : packsOnly)
                continue;
            Program &program = m_draws[i];
            if (program.id != 0)
            {
                m_glState.program = ~0u;
                gl.glDeleteProgram(program.id);
            }
            program.uniforms.clear();
            program.locations.clear();
            const std::string source = std::string("#version 450 core\n") + kVramGlsl +
                                       (m_texelBuffer != 0 ? "#define TEXEL_POOL 1\n" : "#define TEXEL_POOL 0\n") +
                                       "#define PACK_UNITS " + std::to_string(kind == kDrawPool ? packUnits : 0u) +
                                       "\n#define DRAW_KIND " + std::to_string(kind) +
                                       "\n#define FACTOR_OUT " + std::to_string(i / kDrawKinds) + "\n" + kDrawParamsGlsl + fragment;
            program.id = linkProgram(gl, {compileShader(gl, GL_VERTEX_SHADER, vertex),
                                          compileShader(gl, GL_FRAGMENT_SHADER, source)});
        }
    }

    void Renderer::initGpuObjects()
    {
        clearUniformCaches(); // program objects may be new
        GL &gl = m_context.gl;
        gl.glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);

        const std::string header = std::string("#version 450 core\n") + kVramGlsl;
        {
            // The decoded textures' buffer (decodedTexture): 128 MiB, which is
            // enough for a district with Ultra detail; it can grow once.
            const char *env = std::getenv("PS2X_GS_TEXEL_POOL");
            m_decoded.clear(); // of an earlier context
            m_decodedBytes = 0;
            m_texelRoom.clear();
            m_texelBuffer = 0;
            if ((env == nullptr || std::atoi(env) != 0) && !m_isGeomWorker)
            {
                const char *budget = std::getenv("PS2X_GS_GPU_TEX_CACHE_MB");
                const uint32_t mib = budget != nullptr ? std::clamp(std::atoi(budget), 16, 128) : 128;
                m_texelRoom.grow(BuddyAllocator::orderOf(mib * ((1u << 20) / (kTexelUnit * 4u)) / 2u + 1u));
                gl.glCreateBuffers(1, &m_texelBuffer);
                gl.glNamedBufferStorage(m_texelBuffer, static_cast<GLsizeiptr>(m_texelRoom.units()) * kTexelUnit * 4, nullptr,
                                        GL_DYNAMIC_STORAGE_BIT);
                gl.glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, m_texelBuffer);
            }
        }
        {
            for (Program &program : m_draws)
                program.id = 0; // of an earlier context
            m_packArrays.clear();
            for (PackUnit &unit : m_packUnits)
                unit = PackUnit{};
            buildDrawProgram(0u);
            GLint layers = 0;
            gl.glGetIntegerv(GL_MAX_ARRAY_TEXTURE_LAYERS, &layers);
            m_packMaxLayers = static_cast<uint32_t>(std::clamp<GLint>(layers, 256, 1 << kPackLayerBits));
        }
        {
            GLint count = 0;
            gl.glGetIntegerv(GL_NUM_EXTENSIONS, &count);
            m_layeredDraws = false;
            for (GLint i = 0; i < count; ++i)
            {
                const auto *name = reinterpret_cast<const char *>(gl.glGetStringi(GL_EXTENSIONS, static_cast<GLuint>(i)));
                if (name != nullptr && (std::strcmp(name, "GL_ARB_shader_viewport_layer_array") == 0 ||
                                        std::strcmp(name, "GL_AMD_vertex_shader_layer") == 0))
                    m_layeredDraws = true;
            }
            // PS2X_GS_LAYERED_DRAWS=0: as on a card without (one draw per layer).
            if (const char *env = std::getenv("PS2X_GS_LAYERED_DRAWS"); env != nullptr && std::atoi(env) == 0)
                m_layeredDraws = false;
        }
        // Instance n of a load goes to layer n, when a framebuffer with layers is bound.
        std::string loadVertex = kFullscreenVertexShader;
        if (m_layeredDraws)
        {
            const std::string version = "#version 450 core\n", body = "void main()\n{\n";
            loadVertex.replace(loadVertex.find(body), body.size(), body + "    gl_Layer = gl_InstanceID;\n");
            loadVertex.replace(loadVertex.find(version), version.size(), version + kLayerExtensions);
        }
        m_loadColor.id = linkProgram(gl, {compileShader(gl, GL_VERTEX_SHADER, loadVertex),
                                          compileShader(gl, GL_FRAGMENT_SHADER, header + kLoadColorShader)});
        m_loadDepth.id = linkProgram(gl, {compileShader(gl, GL_VERTEX_SHADER, loadVertex),
                                          compileShader(gl, GL_FRAGMENT_SHADER, header + kLoadDepthShader)});
        m_resolve.id = linkProgram(gl, {compileShader(gl, GL_COMPUTE_SHADER, header + kResolveShader)});
        m_hostToLocal.id = linkProgram(gl, {compileShader(gl, GL_COMPUTE_SHADER, header + kHostToLocalShader)});
        m_localToLocal.id = linkProgram(gl, {compileShader(gl, GL_COMPUTE_SHADER, header + kLocalToLocalShader)});
        m_clutLoad.id = linkProgram(gl, {compileShader(gl, GL_COMPUTE_SHADER, header + kClutLoadShader)});
        m_compose.id = linkProgram(gl, {compileShader(gl, GL_VERTEX_SHADER, kFullscreenVertexShader),
                                        compileShader(gl, GL_FRAGMENT_SHADER, kComposeShader)});
        m_mask.id = linkProgram(gl, {compileShader(gl, GL_VERTEX_SHADER, kVertexShader),
                                     compileShader(gl, GL_FRAGMENT_SHADER, kMaskFragmentShader)});
        m_maskCopy.id = linkProgram(gl, {compileShader(gl, GL_VERTEX_SHADER, kVertexShader),
                                         compileShader(gl, GL_FRAGMENT_SHADER, kMaskCopyFragmentShader)});
        m_blur.id = linkProgram(gl, {compileShader(gl, GL_VERTEX_SHADER, kFullscreenVertexShader),
                                     compileShader(gl, GL_FRAGMENT_SHADER, kBlurShader)});
        m_synth.id = linkProgram(gl, {compileShader(gl, GL_VERTEX_SHADER, kFullscreenVertexShader),
                                      compileShader(gl, GL_FRAGMENT_SHADER, kSynthShader)});
        m_maskSnap.id = linkProgram(gl, {compileShader(gl, GL_VERTEX_SHADER, kFullscreenVertexShader),
                                         compileShader(gl, GL_FRAGMENT_SHADER, kMaskSnapShader)});
        // A source target that has no mask yet still has to write something: an
        // explicit zero, so the copy overwrites rather than leaving stale bits.
        if (m_zeroMask == 0)
        {
            gl.glCreateTextures(GL_TEXTURE_2D, 1, &m_zeroMask);
            gl.glTextureStorage2D(m_zeroMask, 1, GL_R8, 1, 1);
            gl.glTextureParameteri(m_zeroMask, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            gl.glTextureParameteri(m_zeroMask, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            const uint8_t zero = 0u;
            gl.glTextureSubImage2D(m_zeroMask, 0, 0, 0, 1, 1, GL_RED, GL_UNSIGNED_BYTE, &zero);
        }
        // PS2X_OVERLAY_MASK=1: build the screen-space overlay mask. It is what
        // the motion blur and frame interpolation need to leave the HUD alone;
        // opt-in until one of them owns it.
        m_maskEnabled = std::getenv("PS2X_OVERLAY_MASK") != nullptr;

        gl.glCreateBuffers(1, &m_vramBuffer);
        gl.glNamedBufferStorage(m_vramBuffer, kLocalMemoryBytes, nullptr, GL_DYNAMIC_STORAGE_BIT);
        const std::vector<uint32_t> swizzle = gsswizzle::buildSwizzleTables();
        gl.glCreateBuffers(1, &m_swizzleBuffer);
        gl.glNamedBufferStorage(m_swizzleBuffer, static_cast<GLsizeiptr>(swizzle.size() * sizeof(uint32_t)), swizzle.data(), 0);
        // The palette pool: kClutSlots palettes of 512 entries (see m_clutSlots).
        const std::vector<uint32_t> clut(static_cast<size_t>(kClutSlots) * 512u, 0u);
        gl.glCreateBuffers(1, &m_clutBuffer);
        gl.glNamedBufferStorage(m_clutBuffer, static_cast<GLsizeiptr>(clut.size() * sizeof(uint32_t)), clut.data(),
                                GL_DYNAMIC_STORAGE_BIT); // updated from the CPU (loadClut)
        resetClutPool();
        gl.glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, m_vramBuffer);
        gl.glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, m_swizzleBuffer);
        gl.glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, m_clutBuffer);

        gl.glCreateVertexArrays(1, &m_emptyVao);
        {
            const char *env = std::getenv("PS2X_GS_STREAM_RING");
            m_streamRing = env == nullptr || std::atoi(env) != 0;
            gl.glGetIntegerv(GL_SHADER_STORAGE_BUFFER_OFFSET_ALIGNMENT, &m_ssboAlign);
            m_ssboAlign = std::max<GLint>(m_ssboAlign, 4);
            gl.glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &m_uboAlign);
            m_uboAlign = std::max<GLint>(m_uboAlign, 16);
            for (int i = 0; i < 8; ++i)
            {
                const bool linear = (i & 4) != 0, clampS = (i & 2) != 0, clampT = (i & 1) != 0;
                gl.glCreateSamplers(1, &m_replSamplers[i]);
                gl.glSamplerParameteri(m_replSamplers[i], GL_TEXTURE_MIN_FILTER,
                                       linear ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_NEAREST);
                gl.glSamplerParameteri(m_replSamplers[i], GL_TEXTURE_MAG_FILTER, linear ? GL_LINEAR : GL_NEAREST);
                // Here, not on the texture: while a sampler is bound, the
                // texture's own setting does not count.
                if (linear && replacementAniso() > 1.0f)
                    gl.glSamplerParameterf(m_replSamplers[i], 0x84FE /* GL_TEXTURE_MAX_ANISOTROPY */, replacementAniso());
                gl.glSamplerParameteri(m_replSamplers[i], GL_TEXTURE_WRAP_S, clampS ? GL_CLAMP_TO_EDGE : GL_REPEAT);
                gl.glSamplerParameteri(m_replSamplers[i], GL_TEXTURE_WRAP_T, clampT ? GL_CLAMP_TO_EDGE : GL_REPEAT);
            }
        }
        gl.glCreateVertexArrays(1, &m_vao);
        gl.glEnableVertexArrayAttrib(m_vao, 0);
        gl.glVertexArrayAttribFormat(m_vao, 0, 2, GL_FLOAT, GL_FALSE, offsetof(Vertex, x));
        gl.glEnableVertexArrayAttrib(m_vao, 1);
        gl.glVertexArrayAttribFormat(m_vao, 1, 1, GL_FLOAT, GL_FALSE, offsetof(Vertex, z));
        gl.glEnableVertexArrayAttrib(m_vao, 2);
        gl.glVertexArrayAttribFormat(m_vao, 2, 4, GL_UNSIGNED_BYTE, GL_TRUE, offsetof(Vertex, rgba));
        gl.glEnableVertexArrayAttrib(m_vao, 3);
        gl.glVertexArrayAttribFormat(m_vao, 3, 3, GL_FLOAT, GL_FALSE, offsetof(Vertex, s));
        gl.glEnableVertexArrayAttrib(m_vao, 4);
        gl.glVertexArrayAttribFormat(m_vao, 4, 1, GL_FLOAT, GL_FALSE, offsetof(Vertex, fog));
        for (GLuint attr = 0; attr < 5; ++attr)
            gl.glVertexArrayAttribBinding(m_vao, attr, 0);
        // Runs of draws: the same, and where the texture is.
        gl.glCreateVertexArrays(1, &m_runVao);
        for (GLuint attr = 0; attr < 6; ++attr)
        {
            gl.glEnableVertexArrayAttrib(m_runVao, attr);
            gl.glVertexArrayAttribBinding(m_runVao, attr, attr < 5u ? 0u : 1u);
        }
        gl.glVertexArrayAttribFormat(m_runVao, 0, 2, GL_FLOAT, GL_FALSE, offsetof(Vertex, x));
        gl.glVertexArrayAttribFormat(m_runVao, 1, 1, GL_FLOAT, GL_FALSE, offsetof(Vertex, z));
        gl.glVertexArrayAttribFormat(m_runVao, 2, 4, GL_UNSIGNED_BYTE, GL_TRUE, offsetof(Vertex, rgba));
        gl.glVertexArrayAttribFormat(m_runVao, 3, 3, GL_FLOAT, GL_FALSE, offsetof(Vertex, s));
        gl.glVertexArrayAttribFormat(m_runVao, 4, 1, GL_FLOAT, GL_FALSE, offsetof(Vertex, fog));
        gl.glVertexArrayAttribIFormat(m_runVao, 5, 1, GL_UNSIGNED_INT, 0);
        for (GLuint vao : {m_vao, m_runVao}) // the fog and the layer (see buildDrawProgram)
        {
            gl.glEnableVertexArrayAttrib(vao, 6);
            gl.glVertexArrayAttribIFormat(vao, 6, 1, GL_UNSIGNED_INT, offsetof(Vertex, fog));
            gl.glVertexArrayAttribBinding(vao, 6, 0);
        }
    }

    // After a ring's buffer was made anew.
    void Renderer::bindRings()
    {
        GL &gl = m_context.gl;
        if (m_vertexRing.buffer != 0)
        {
            gl.glVertexArrayVertexBuffer(m_vao, 0, m_vertexRing.buffer, 0, sizeof(Vertex));
            gl.glVertexArrayElementBuffer(m_vao, m_vertexRing.buffer);
            gl.glVertexArrayVertexBuffer(m_runVao, 0, m_vertexRing.buffer, 0, sizeof(Vertex));
            gl.glVertexArrayVertexBuffer(m_runVao, 1, m_vertexRing.buffer, static_cast<GLintptr>(m_vertexRing.size), sizeof(uint32_t));
        }
        if (m_indexRing.buffer != 0)
            gl.glVertexArrayElementBuffer(m_runVao, m_indexRing.buffer);
    }

    // ------------------------------------------------------------------ targets

    Renderer::Target &Renderer::findOrCreateTarget(bool depth, uint32_t block, uint32_t bw, uint8_t psm)
    {
        const bool bits16 = is16Bit(psm);
        for (auto &target : m_targets)
        {
            if (target->depth == depth && target->block == block && target->bw == std::max<uint32_t>(bw, 1u) &&
                is16Bit(target->psm) == bits16)
            {
                if (target->psm != psm)
                {
                    // Same layout class, different format (e.g. CT32 <-> CT24):
                    // the texture's interpretation changes.
                    resolveTarget(*target);
                    resolveGroupEnd();
                    target->psm = psm;
                    if (target->usedRows != 0u)
                    {
                        target->staleY0 = 0u;
                        target->staleY1 = target->usedRows - 1u;
                    }
                }
                return *target;
            }
        }
        auto target = std::make_unique<Target>();
        target->depth = depth;
        target->block = block;
        target->bw = std::max<uint32_t>(bw, 1u);
        target->psm = psm;
        target->width = target->bw * 64u;
        const uint32_t bytesPerPixel = bits16 ? 2u : 4u;
        const uint32_t available = kLocalMemoryBytes - std::min(kLocalMemoryBytes, block * 256u);
        target->height = std::clamp<uint32_t>(available / (target->width * bytesPerPixel), 1u, kMaxTargetHeight);

        GL &gl = m_context.gl;
        const GLenum format = depth ? GL_DEPTH_COMPONENT32F : GL_RGBA8;
        if (m_layerRoom == 0u)
        {
            gl.glCreateTextures(GL_TEXTURE_2D, 1, &target->texture);
            gl.glTextureStorage2D(target->texture, 1, format, static_cast<GLsizei>(target->width * m_scale),
                                  static_cast<GLsizei>(target->height * m_scale));
        }
        else
        {
            gl.glCreateTextures(GL_TEXTURE_2D_ARRAY, 1, &target->array);
            gl.glTextureStorage3D(target->array, 1, format, static_cast<GLsizei>(target->width * m_scale),
                                  static_cast<GLsizei>(target->height * m_scale), static_cast<GLsizei>(1u + m_layerRoom));
            for (unsigned layer = 0; layer <= m_layerRoom; ++layer)
            {
                GLuint &view = layer == 0u ? target->texture : target->layerTexture[layer - 1u];
                gl.glGenTextures(1, &view); // a view's name must be new
                gl.glTextureView(view, GL_TEXTURE_2D, target->array, format, 0, 1, layer, 1);
                gl.glTextureParameteri(view, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                gl.glTextureParameteri(view, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            }
            if (m_layeredDraws)
            {
                gl.glCreateFramebuffers(1, &target->loadAllFramebuffer);
                gl.glNamedFramebufferTexture(target->loadAllFramebuffer, depth ? GL_DEPTH_ATTACHMENT : GL_COLOR_ATTACHMENT0,
                                             target->array, 0);
                gl.glNamedFramebufferDrawBuffer(target->loadAllFramebuffer, depth ? GL_NONE : GL_COLOR_ATTACHMENT0);
            }
        }
        gl.glTextureParameteri(target->texture, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        gl.glTextureParameteri(target->texture, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        gl.glCreateFramebuffers(1, &target->loadFramebuffer);
        if (depth)
        {
            gl.glNamedFramebufferTexture(target->loadFramebuffer, GL_DEPTH_ATTACHMENT, target->texture, 0);
            gl.glNamedFramebufferDrawBuffer(target->loadFramebuffer, GL_NONE);
        }
        else
        {
            gl.glNamedFramebufferTexture(target->loadFramebuffer, GL_COLOR_ATTACHMENT0, target->texture, 0);
            gl.glNamedFramebufferDrawBuffer(target->loadFramebuffer, GL_COLOR_ATTACHMENT0);
        }
        m_targets.push_back(std::move(target));
        return *m_targets.back();
    }

    // Frame interpolation: keep the finished scene's depth (see the header).
    void Renderer::snapshotSceneDepth()
    {
        GL &gl = m_context.gl;
        m_sceneDepthSnapped = true;
        {
            static const bool s_log = std::getenv("PS2X_INTERP_DEPTH_LOG") != nullptr;
            if (s_log)
                std::cerr << "[interp:depth] snapshot after " << m_sceneDepthDraws << " depth draws, present " << m_presentIndex
                          << " frame draw " << m_frameDrawIndex << " depth block " << m_sceneDepth->block << " color block "
                          << (m_sceneDepthColor ? m_sceneDepthColor->block : 0u) << std::endl;
        }
        m_sceneDepthDraws = 0;
        const uint32_t w = std::min(m_sceneDepth->width, 1024u) * m_scale;
        const uint32_t h = std::min(m_sceneDepth->height, 1024u) * m_scale;
        const uint32_t cw = m_sceneDepthColor ? std::min(m_sceneDepthColor->width, 1024u) * m_scale : 0u;
        const uint32_t ch = m_sceneDepthColor ? std::min(m_sceneDepthColor->height, 1024u) * m_scale : 0u;
        if (m_snapDepth[0] == 0 || m_sceneDepthSnapW != w || m_sceneDepthSnapH != h || m_sceneColorW != cw ||
            m_sceneColorH != ch)
        {
            for (int i = 0; i < kSnapQueue; ++i)
            {
                if (m_snapDepth[i] != 0)
                    gl.glDeleteTextures(1, &m_snapDepth[i]);
                if (m_snapWorld[i] != 0)
                    gl.glDeleteTextures(1, &m_snapWorld[i]);
                gl.glCreateTextures(GL_TEXTURE_2D, 1, &m_snapDepth[i]);
                gl.glTextureStorage2D(m_snapDepth[i], 1, GL_DEPTH_COMPONENT32F, static_cast<GLsizei>(w), static_cast<GLsizei>(h));
                m_snapWorld[i] = 0;
                if (cw != 0 && ch != 0)
                {
                    gl.glCreateTextures(GL_TEXTURE_2D, 1, &m_snapWorld[i]);
                    gl.glTextureStorage2D(m_snapWorld[i], 1, GL_RGBA8, static_cast<GLsizei>(cw), static_cast<GLsizei>(ch));
                }
            }
            m_sceneDepthSnapW = w;
            m_sceneDepthSnapH = h;
            m_sceneColorW = cw;
            m_sceneColorH = ch;
            m_snapHead = 0;
            m_snapCount = 0;
        }
        if (m_snapCount == kSnapQueue) // never shown: drop the oldest
        {
            m_snapHead = (m_snapHead + 1) % kSnapQueue;
            --m_snapCount;
        }
        const int slot = (m_snapHead + m_snapCount) % kSnapQueue;
        ++m_snapCount;
        gl.glCopyImageSubData(m_sceneDepth->texture, GL_TEXTURE_2D, 0, 0, 0, 0, m_snapDepth[slot], GL_TEXTURE_2D, 0, 0, 0, 0,
                              static_cast<GLsizei>(w), static_cast<GLsizei>(h), 1);
        // The world without the HUD: LCS draws the world into this buffer,
        // copies it to the display and draws the HUD only there, so the scene
        // buffer at the frame's end is the clean world. Taken with the depth,
        // so the two always belong together.
        m_snapWorldValid[slot] = m_snapWorld[slot] != 0 && m_sceneDepthColor->texture != 0;
        if (m_snapWorldValid[slot])
            gl.glCopyImageSubData(m_sceneDepthColor->texture, GL_TEXTURE_2D, 0, 0, 0, 0, m_snapWorld[slot], GL_TEXTURE_2D, 0, 0,
                                  0, 0, static_cast<GLsizei>(cw), static_cast<GLsizei>(ch), 1);
        m_sceneDepthSnapValid = true;
    }

    Renderer::Target &Renderer::colorTarget(const GSFrameReg &frame)
    {
        return findOrCreateTarget(false, frame.fbp * 32u, frame.fbw, frame.psm);
    }

    Renderer::Target &Renderer::depthTarget(const GSZbufReg &zbuf, uint32_t bw)
    {
        return findOrCreateTarget(true, zbuf.zbp * 32u, bw, zbuf.psm);
    }

    GLuint Renderer::framebufferFor(const Target &color, const Target *depth)
    {
        return framebufferOf(color.texture, depth ? depth->texture : 0u);
    }

    // Two textures of the same kind: one layer of each target, or all of them.
    GLuint Renderer::framebufferOf(GLuint color, GLuint depth)
    {
        const uint64_t key = (static_cast<uint64_t>(color) << 32) | depth;
        auto it = m_framebuffers.find(key);
        if (it != m_framebuffers.end())
            return it->second;
        GL &gl = m_context.gl;
        GLuint fbo = 0;
        gl.glCreateFramebuffers(1, &fbo);
        gl.glNamedFramebufferTexture(fbo, GL_COLOR_ATTACHMENT0, color, 0);
        if (depth != 0u)
            gl.glNamedFramebufferTexture(fbo, GL_DEPTH_ATTACHMENT, depth, 0);
        gl.glNamedFramebufferDrawBuffer(fbo, GL_COLOR_ATTACHMENT0);
        if (gl.glCheckNamedFramebufferStatus(fbo, GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
            std::cerr << "[gs:gpu] incomplete framebuffer (textures " << color << ", " << depth << ")" << std::endl;
        m_framebuffers.emplace(key, fbo);
        return fbo;
    }

    // ------------------------------------------------------------------ layers

    void Renderer::setLayers(unsigned count, const GSLayerTimes &times)
    {
        if (!m_gpu || m_isGeomWorker)
            return;
        count = std::min(count, kMaxLayers);
        flushBatch();
        if (count > m_layerRoom)
            remakeTargets(count);
        if (count != 0u)
        {
            m_layersIdle = 0u;
            m_layerTimes = times;
        }
        m_layers = count;
    }

    // PS2X_INTERP_CHECK=<n>[,<prefix>[,<present>[,<times>]]]: of every n-th picture,
    // how many pixels of those in between differ from the game's own (with
    // PS2X_INTERP_T=1: none may); with a prefix they go to files, with the
    // game's own before and after them, 12 times from that present on.
    void Renderer::checkLayers(uint32_t width, uint32_t height, uint32_t between)
    {
        static const char *s_env = std::getenv("PS2X_INTERP_CHECK");
        static const uint64_t s_every = s_env != nullptr ? std::strtoull(s_env, nullptr, 10) : 0u;
        static uint64_t s_pictures = 0, s_checked = 0, s_same = 0;
        static uint32_t s_written = 0;
        static const std::vector<std::string> s_parts = []()
        {
            std::vector<std::string> parts;
            std::istringstream in(s_env != nullptr ? s_env : "");
            for (std::string part; std::getline(in, part, ',');)
                parts.push_back(part);
            return parts;
        }();
        static const uint64_t s_from = s_parts.size() > 2u ? std::strtoull(s_parts[2].c_str(), nullptr, 10) : 0u;
        static const uint64_t s_times = s_parts.size() > 3u ? std::strtoull(s_parts[3].c_str(), nullptr, 10) : 12u;
        if (s_every == 0u || ++s_pictures % s_every != 0u)
            return;
        GL &gl = m_context.gl;
        const auto read = [&](GLuint texture)
        {
            std::vector<uint8_t> out(static_cast<size_t>(width) * height * 4u);
            gl.glPixelStorei(GL_PACK_ALIGNMENT, 4);
            gl.glGetTextureSubImage(texture, 0, 0, 0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height), 1, GL_RGBA,
                                    GL_UNSIGNED_BYTE, static_cast<GLsizei>(out.size()), out.data());
            return out;
        };
        const auto write = [&](const std::vector<uint8_t> &pixels, const std::string &name)
        {
            if (FILE *f = std::fopen((s_parts[1] + "_" + std::to_string(m_presentIndex) + "_" + name + ".ppm").c_str(), "wb"))
            {
                std::fprintf(f, "P6\n%u %u\n255\n", width, height);
                std::vector<uint8_t> rgb;
                rgb.reserve(pixels.size() / 4u * 3u);
                for (size_t i = 0; i < pixels.size(); i += 4u)
                    rgb.insert(rgb.end(), &pixels[i], &pixels[i] + 3);
                std::fwrite(rgb.data(), 1, rgb.size(), f);
                std::fclose(f);
            }
        };
        const std::vector<uint8_t> own = read(m_presentShared[m_presentSharedIndex]);
        const bool files = s_parts.size() > 1u && s_written < s_times && m_presentIndex >= s_from;
        if (files)
        {
            write(read(m_presentShared[(m_presentSharedIndex + kPresentShared - 1) % kPresentShared]), "before");
            write(own, "own");
        }
        for (uint32_t k = 0; k < between; ++k)
        {
            const std::vector<uint8_t> other = read(m_presentLayer[m_presentSharedIndex][k]);
            uint64_t differ = 0;
            int most = 0;
            uint32_t x0 = width, y0 = height, x1 = 0, y1 = 0;
            for (size_t i = 0; i < own.size(); i += 4u)
            {
                int d = 0;
                for (size_t c = 0; c < 3u; ++c)
                    d = std::max(d, std::abs(static_cast<int>(own[i + c]) - other[i + c]));
                if (d == 0)
                    continue;
                ++differ;
                most = std::max(most, d);
                const uint32_t x = static_cast<uint32_t>(i / 4u % width), y = static_cast<uint32_t>(i / 4u / width);
                x0 = std::min(x0, x), x1 = std::max(x1, x), y0 = std::min(y0, y), y1 = std::max(y1, y);
            }
            ++s_checked;
            s_same += differ == 0u ? 1u : 0u;
            if (differ != 0u)
                std::fprintf(stderr, "[interp:check] present %llu, in between %u: %llu pixels differ, by %d at most, in %u-%u, %u-%u\n",
                             static_cast<unsigned long long>(m_presentIndex), k, static_cast<unsigned long long>(differ), most, x0, x1, y0, y1);
            if (files)
                write(other, "between" + std::to_string(k));
        }
        s_written += files ? 1u : 0u;
        if (s_checked % 50u < between)
            std::fprintf(stderr, "[interp:check] %llu of %llu the same as the game's own; %llu layer copies\n",
                         static_cast<unsigned long long>(s_same), static_cast<unsigned long long>(s_checked),
                         static_cast<unsigned long long>(m_statLayerCopies));
    }

    void Renderer::destroyPresentLayers()
    {
        GL &gl = m_context.gl;
        for (int i = 0; i < kPresentShared; ++i)
            for (unsigned k = 0; k < kMaxLayers; ++k)
                if (m_presentLayer[i][k] != 0u)
                {
                    gl.glDeleteFramebuffers(1, &m_presentLayerFramebuffer[i][k]);
                    gl.glDeleteTextures(1, &m_presentLayer[i][k]);
                    m_presentLayer[i][k] = m_presentLayerFramebuffer[i][k] = 0u;
                }
    }

    // Targets with room for so many layers besides the game's own picture.
    void Renderer::remakeTargets(unsigned layers)
    {
        flushBatch();
        m_syncReason = "layers";
        resolveRange(0u, kLocalMemoryBytes);
        destroyTargets();
        const bool shader = (layers != 0u) != (m_layerRoom != 0u);
        m_layerRoom = layers;
        if (shader)
            buildDrawProgram(m_packUnitCount);
        std::cerr << "[gs:gpu] pictures in between: room for " << layers
                  << (layers == 0u ? "" : m_layeredDraws ? ", drawn together" : ", drawn one after another") << std::endl;
    }

    // What was drawn without layers is the same in all of them.
    void Renderer::freshenLayers(Target &target)
    {
        // (One more than the last time: that one lacks what the others have.)
        if ((!target.layersStale && target.layersDrawn >= m_layers) || target.array == 0u)
            return;
        target.layersStale = false;
        target.layersDrawn = m_layers;
        if (target.usedRows == 0u)
            return;
        GL &gl = m_context.gl;
        for (unsigned layer = 1; layer <= m_layerRoom; ++layer)
            gl.glCopyImageSubData(target.array, GL_TEXTURE_2D_ARRAY, 0, 0, 0, 0, target.array, GL_TEXTURE_2D_ARRAY, 0, 0, 0,
                                  static_cast<GLint>(layer), static_cast<GLsizei>(target.width * m_scale),
                                  static_cast<GLsizei>(target.usedRows * m_scale), 1);
        ++m_statLayerCopies;
    }

    Renderer::LayerScope::LayerScope(Renderer &renderer, unsigned layer) : m_renderer(renderer), m_layer(layer)
    {
        if (layer == 0u)
            return;
        renderer.m_vertices.swap(renderer.m_layerPart[layer - 1u].vertices);
        renderer.m_indices.swap(renderer.m_layerPart[layer - 1u].indices);
        m_first = renderer.m_vertices.size();
    }

    Renderer::LayerScope::~LayerScope()
    {
        if (m_layer == 0u)
            return;
        VertexList &vertices = m_renderer.m_vertices;
        const uint32_t mark = m_layer << 30; // the vertex shader's a_fogLayer
        for (size_t i = m_first; i < vertices.size(); ++i)
        {
            uint32_t bits;
            std::memcpy(&bits, &vertices[i].fog, 4u);
            bits |= mark;
            std::memcpy(&vertices[i].fog, &bits, 4u);
        }
        m_renderer.m_layerVertices += vertices.size() - m_first;
        vertices.swap(m_renderer.m_layerPart[m_layer - 1u].vertices);
        m_renderer.m_indices.swap(m_renderer.m_layerPart[m_layer - 1u].indices);
    }

    // The pending part of the pictures beside the game's own, after its own: with
    // the state applyDrawState has set, or, if that cannot be the same for all of
    // them (it reads a target, or the card cannot choose the layer), each with
    // its own copies of the targets.
    void Renderer::drawLayers(bool readsTarget)
    {
        GL &gl = m_context.gl;
        for (unsigned k = 0; k < m_layers; ++k)
        {
            if (m_layerPart[k].vertices.empty())
                continue;
            if (!m_drawsAllLayers)
            {
                if (m_textureSourceTarget != nullptr)
                    gl.glBindTextureUnit(3, m_textureSourceTarget == m_drawColor
                                                ? feedbackCopy(*m_drawColor, m_drawColor->layerTexture[k])
                                                : m_textureSourceTarget->layerTexture[k]);
                if (readsTarget)
                    gl.glBindTextureUnit(1, m_drawColor->layerTexture[k]);
                bindFramebuffer(framebufferOf(m_drawColor->layerTexture[k], m_drawDepth ? m_drawDepth->layerTexture[k] : 0u));
            }
            m_vertices.swap(m_layerPart[k].vertices);
            m_indices.swap(m_layerPart[k].indices);
            uploadPart();
            gpuMark(GpuWork::Draw);
            drawAlphaBatch(m_firstVertex, m_vertices, m_indices);
            m_vertices.swap(m_layerPart[k].vertices);
            m_indices.swap(m_layerPart[k].indices);
        }
    }

    void Renderer::loadRows(Target &target, uint32_t y0, uint32_t rows)
    {
        const Ps2SamplerPhase samplerPhase{"loadRows"};
        if (rows == 0u)
            return;
        vramBarrierBeforeRead(); // this reads VRAM
        ++m_statLoads;
        // PS2X_GS_LOAD_TRACE=<present>: every load of that frame, with why.
        static const char *s_loadTrace = std::getenv("PS2X_GS_LOAD_TRACE");
        if (s_loadTrace != nullptr && std::strtoull(s_loadTrace, nullptr, 10) == m_presentIndex)
            std::fprintf(stderr, "[gs:load] block=0x%x bw=%u psm=0x%x depth=%d y0=%u rows=%u of %u reason=%s\n", target.block,
                         target.bw, target.psm, target.depth ? 1 : 0, y0, rows, target.usedRows, m_syncReason);
        gpuStat(g_gsGpuLoads, 1u);
        gpuStat(g_gsGpuLoadRows, rows);
        GL &gl = m_context.gl;
        Program &program = target.depth ? m_loadDepth : m_loadColor;
        useProgram(program.id);
        setUniform3ui(program, uniform(program, "u_buffer"), target.block, target.bw, target.psm);
        setUniform1ui(program, uniform(program, "u_scale"), m_scale);
        // Layers that are up to date get the same rows; the others will be copied.
        const bool allLayers = target.array != 0u && !target.layersStale;
        const bool together = allLayers && target.loadAllFramebuffer != 0u;
        bindFramebuffer(together ? target.loadAllFramebuffer : target.loadFramebuffer);
        setViewport(0, 0, static_cast<GLsizei>(target.width * m_scale), static_cast<GLsizei>(target.height * m_scale));
        setScissorTest(true);
        setScissor(0, static_cast<GLint>(y0 * m_scale), static_cast<GLsizei>(target.width * m_scale),
                     static_cast<GLsizei>(rows * m_scale));
        setBlend(false);
        if (target.depth)
        {
            setDepthTest(true);
            setDepthFunc(GL_ALWAYS);
            setDepthMask(GL_TRUE);
        }
        else
        {
            setDepthTest(false);
            setColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        }
        bindVao(m_emptyVao);
        gpuMark(GpuWork::Load);
        if (together)
            gl.glDrawArraysInstanced(GL_TRIANGLES, 0, 3, static_cast<GLsizei>(1u + m_layerRoom));
        else
            gl.glDrawArrays(GL_TRIANGLES, 0, 3);
        gpuEnd();
        m_framebufferWriteSinceBarrier = true;
        if (allLayers && !together)
            for (unsigned layer = 1; layer <= m_layerRoom; ++layer)
                gl.glCopyImageSubData(target.array, GL_TEXTURE_2D_ARRAY, 0, 0, static_cast<GLint>(y0 * m_scale), 0,
                                      target.array, GL_TEXTURE_2D_ARRAY, 0, 0, static_cast<GLint>(y0 * m_scale),
                                      static_cast<GLint>(layer), static_cast<GLsizei>(target.width * m_scale),
                                      static_cast<GLsizei>(rows * m_scale), 1);
        // The in-between frame's copy of the target loads the same rows.
        static const bool s_noMirror = std::getenv("PS2X_INTERP_GEOM_NOMIRROR") != nullptr; // test aid
        if (target.shadowTexture != 0 && !s_noMirror)
        {
            gl.glMemoryBarrier(GL_FRAMEBUFFER_BARRIER_BIT | GL_TEXTURE_UPDATE_BARRIER_BIT);
            gl.glCopyImageSubData(target.texture, GL_TEXTURE_2D, 0, 0, static_cast<GLint>(y0 * m_scale), 0,
                                  target.shadowTexture, GL_TEXTURE_2D, 0, 0, static_cast<GLint>(y0 * m_scale), 0,
                                  static_cast<GLsizei>(target.width * m_scale), static_cast<GLsizei>(rows * m_scale), 1);
        }
    }

    // PS2X_GS_GPU_SKIP_MEMBARRIER: diagnostic only. Drops BOTH resolve barriers
    // (gating just one leaves the other synchronising, so that test reads zero
    // either way). Expect visual artifacts with it on.
    void Renderer::resolveBarrierBegin()
    {
        m_resolveGroupOpen = true;
        // Only a draw into a framebuffer since the last barrier can make this
        // resolve's texture read stale, so that is the condition, not the
        // resolve count.
        if (!m_framebufferWriteSinceBarrier)
            return;
        m_framebufferWriteSinceBarrier = false;
        static const bool s_skip = std::getenv("PS2X_GS_GPU_SKIP_MEMBARRIER") != nullptr;
        if (s_skip)
            return;
        // Ordering prior framebuffer writes against this resolve's texture read.
        // Only GL_FRAMEBUFFER_BARRIER_BIT is needed - the old pair also carried
        // GL_SHADER_STORAGE_BARRIER_BIT, which is about shader storage writes
        // and has nothing to do with a read.
        //
        // PS2X_GS_TEXBARRIER=1: use glTextureBarrier() instead. It is the
        // precise ARB_texture_barrier tool for framebuffer -> texture feedback,
        // but it is specified for *drawing* commands' fetches, and this read is
        // a compute dispatch, so it is not guaranteed here. Try it, do not
        // assume it.
        static const bool s_texBarrier = std::getenv("PS2X_GS_TEXBARRIER") != nullptr;
        if (s_texBarrier)
        {
            gpuStat(g_gsGpuBarriers, 1u);
            m_context.gl.glTextureBarrier();
        }
        else
        {
            gpuStat(g_gsGpuMemBarriers, 1u);
            m_context.gl.glMemoryBarrier(GL_FRAMEBUFFER_BARRIER_BIT);
        }
    }

    void Renderer::resolveGroupEnd()
    {
        // Nothing resolved (resolveRange runs before every upload and usually
        // finds nothing dirty): VRAM was not written, and flagging it anyway put
        // a barrier before each of the thousands of uploads LCS makes a frame.
        if (!m_resolveGroupOpen)
            return;
        m_resolveGroupOpen = false;
        // Not a barrier here: the write is only ordered when something reads
        // VRAM, which is vramBarrierBeforeRead(). Resolves outnumber reads, so
        // this is where the count comes down.
        m_vramWriteSinceBarrier = true;
        m_vramShaderWriteSinceUpdate = true;
    }

    void Renderer::vramBarrierBeforeRead()
    {
        if (!m_vramWriteSinceBarrier)
            return;
        m_vramWriteSinceBarrier = false;
        static const bool s_skip = std::getenv("PS2X_GS_GPU_SKIP_MEMBARRIER") != nullptr;
        if (s_skip)
            return;
        // Ordering the resolves' VRAM writes against the read that follows.
        // Only GL_SHADER_STORAGE_BARRIER_BIT is needed: GL_BUFFER_UPDATE_BARRIER_BIT
        // is about glBufferSubData-style updates, not shader storage writes.
        gpuStat(g_gsGpuMemBarriers, 1u);
        m_context.gl.glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
    }

    void Renderer::resolveTarget(Target &target)
    {
        const Ps2SamplerPhase samplerPhase{"resolve"};
        if (!target.gpuDirty())
            return;
        // PS2X_GS_GPU_SKIP_RESOLVE: diagnostic only, gives the ceiling. Local
        // memory stops being brought up to date, so expect a wrong picture;
        // the point is the frame rate the driver could reach without this work.
        static const bool s_skipResolve = std::getenv("PS2X_GS_GPU_SKIP_RESOLVE") != nullptr;
        if (s_skipResolve)
        {
            target.dirtyY0 = ~0u;
            target.dirtyY1 = 0;
            return;
        }
        ++m_statResolves;
        {
            static const char *s_loadTrace = std::getenv("PS2X_GS_LOAD_TRACE");
            if (s_loadTrace != nullptr && std::strtoull(s_loadTrace, nullptr, 10) == m_presentIndex)
                std::fprintf(stderr, "[gs:resolve] block=0x%x bw=%u psm=0x%x depth=%d y=%u..%u reason=%s\n", target.block,
                             target.bw, target.psm, target.depth ? 1 : 0, target.dirtyY0, target.dirtyY1, m_syncReason);
        }
        gpuStat(g_gsGpuResolveRows, std::min(target.dirtyY1, target.height - 1u) - target.dirtyY0 + 1u);
        ++m_statResolveReasons[m_syncReason];
        gpuStat(g_gsGpuResolves, 1u);
        if (m_syncReason == "alias")
            gpuStat(g_gsGpuSyncAlias, 1u);
        else if (m_syncReason == "texture")
            gpuStat(g_gsGpuSyncTexture, 1u);
        else if (m_syncReason == "stale")
            gpuStat(g_gsGpuSyncStale, 1u);
        GL &gl = m_context.gl;
        resolveBarrierBegin();
        const uint32_t y0 = target.dirtyY0;
        const uint32_t rows = std::min(target.dirtyY1, target.height - 1u) - y0 + 1u;
        useProgram(m_resolve.id);
        setUniform4ui(m_resolve, uniform(m_resolve, "u_buffer"), target.block, target.bw, target.psm,
                               target.depth ? 1u : 0u);
        setUniform3ui(m_resolve, uniform(m_resolve, "u_rows"), y0, rows, target.width);
        setUniform1ui(m_resolve, uniform(m_resolve, "u_scale"), m_scale);
        gl.glBindTextureUnit(0, target.texture);
        gpuMark(GpuWork::Resolve);
        gl.glDispatchCompute((target.width + 63u) / 64u, (rows + 3u) / 4u, 1u);
        gpuEnd();
        // The matching barrier is issued by resolveGroupEnd() at the end of the
        // call site's group, not here.
        if (replacementsActive())
        {
            uint32_t begin = 0, end = 0;
            rowsToBytes(target, y0, y0 + rows - 1u, begin, end);
            markPagesWritten(begin, end, true);
        }
        target.dirtyY0 = ~0u;
        target.dirtyY1 = 0;
    }

    void Renderer::rowsToBytes(const Target &target, uint32_t y0, uint32_t y1, uint32_t &begin, uint32_t &end) const
    {
        const PageShape shape = pageShape(target.psm);
        const uint32_t rowBytes = (target.bw * 64u + shape.width - 1u) / shape.width * kPageBytes;
        const uint32_t baseBytes = target.block * 256u;
        const uint32_t base = baseBytes & ~(kPageBytes - 1u);
        const uint32_t misalign = (baseBytes & (kPageBytes - 1u)) != 0u ? kPageBytes : 0u;
        begin = static_cast<uint32_t>(std::min<uint64_t>(base + uint64_t(y0 / shape.height) * rowBytes, kLocalMemoryBytes));
        end = static_cast<uint32_t>(
            std::min<uint64_t>(base + uint64_t(y1 / shape.height + 1u) * rowBytes + misalign, kLocalMemoryBytes));
    }

    bool Renderer::bytesToRows(const Target &target, uint32_t begin, uint32_t end, uint32_t &y0, uint32_t &y1) const
    {
        const uint32_t lo = std::max(begin, target.beginByte), hi = std::min(end, target.endByte);
        if (lo >= hi || target.usedRows == 0u)
            return false;
        const PageShape shape = pageShape(target.psm);
        const uint32_t rowBytes = (target.bw * 64u + shape.width - 1u) / shape.width * kPageBytes;
        const uint32_t baseBytes = target.block * 256u;
        const uint32_t base = baseBytes & ~(kPageBytes - 1u);
        const uint32_t misalign = (baseBytes & (kPageBytes - 1u)) != 0u ? kPageBytes : 0u;
        // With a misaligned base a memory page holds parts of two buffer pages.
        const uint32_t first = (std::max(lo, base + misalign) - misalign - base) / rowBytes;
        const uint32_t last = (hi - 1u - base) / rowBytes;
        y0 = first * shape.height;
        y1 = std::min((last + 1u) * shape.height - 1u, target.usedRows - 1u);
        return y0 <= y1;
    }

    void Renderer::resolveRange(uint32_t beginByte, uint32_t endByte)
    {
        if (!m_gpu)
            return;
        if (!m_inFlush)
            flushBatch();
        for (auto &target : m_targets)
        {
            if (!target->gpuDirty())
                continue;
            uint32_t begin = 0, end = 0;
            rowsToBytes(*target, target->dirtyY0, target->dirtyY1, begin, end);
            if (begin < endByte && beginByte < end)
                resolveTarget(*target);
        }
        resolveGroupEnd();
    }

    void Renderer::markStaleRows(Target &target, uint32_t beginByte, uint32_t endByte)
    {
        uint32_t y0 = 0, y1 = 0;
        if (!bytesToRows(target, beginByte, endByte, y0, y1))
            return;
        {
            static const char *s_loadTrace = std::getenv("PS2X_GS_LOAD_TRACE");
            if (s_loadTrace != nullptr && std::strtoull(s_loadTrace, nullptr, 10) == m_presentIndex)
                std::fprintf(stderr, "[gs:stale] block=0x%x psm=0x%x depth=%d bytes=0x%x..0x%x rows=%u..%u reason=%s\n",
                             target.block, target.psm, target.depth ? 1 : 0, beginByte, endByte, y0, y1, m_syncReason);
        }
        // Only when the rows going stale hold drawn data: the stale and dirty
        // ranges must not meet (a resolve would write stale rows back over
        // newer memory), but apart they can coexist - and a draw that would
        // join them loads the stale rows first (prepareTargetForDraw).
        if (target.gpuDirty() && y0 <= target.dirtyY1 && target.dirtyY0 <= y1)
        {
            // Attribute it here too: resolveTarget records m_syncReason, and
            // without this the resolves this path triggers are blamed on
            // whatever operation ran before them.
            m_syncReason = "stale";
            resolveTarget(target); // keep its drawn rows; VRAM there is current
            resolveGroupEnd();
        }
        target.staleY0 = std::min(target.staleY0, y0);
        target.staleY1 = std::max(target.staleY1, y1);
    }

    void Renderer::loadStaleRows(Target &target, uint32_t needY0, uint32_t needY1)
    {
        if (!target.stale())
            return;
        // PS2X_GS_FULL_STALE_LOAD=1: the old behaviour, every stale row on any
        // need (a fallback, and the A/B for the change below).
        static const bool s_fullLoad = std::getenv("PS2X_GS_FULL_STALE_LOAD") != nullptr;
        if (s_fullLoad)
        {
            needY0 = 0u;
            needY1 = ~0u;
        }
        uint32_t y0 = target.staleY0, y1 = std::min(target.staleY1, target.usedRows - 1u);
        if (y0 > y1)
        {
            target.staleY0 = ~0u;
            target.staleY1 = 0;
            return;
        }
        // Only the rows the caller needs. A target is often taller than what is
        // drawn or shown (the display buffer gets grown into the memory below
        // it, where the game streams textures every frame), and reloading that
        // part on every draw was most of the GPU's load work - at an upscaled
        // size, 16x the pixels at 4x. The stale range is one interval, so only
        // a cut at either end can be kept; a window inside it loads it all.
        const uint32_t a = std::max(y0, needY0), b = std::min(y1, needY1);
        if (a > b)
            return; // nothing needed is stale
        if (a == y0 && b < y1)
        {
            target.staleY0 = b + 1u; // the tail stays stale
            y1 = b;
        }
        else if (b == y1 && a > y0)
        {
            target.staleY1 = a - 1u; // the head stays stale
            y0 = a;
        }
        else
        {
            target.staleY0 = ~0u;
            target.staleY1 = 0;
        }
        uint32_t begin = 0, end = 0;
        rowsToBytes(target, y0, y1, begin, end);
        touchTargetPages(begin, end);
        m_syncReason = "stale";
        resolveRange(begin, end); // other targets' data there
        loadRows(target, y0, y1 - y0 + 1u);
    }

    Renderer::Target *Renderer::textureSourceTarget(uint32_t tbp0, uint32_t tbw, uint32_t tpsm, uint32_t rows,
                                                    uint32_t needY0, uint32_t needY1)
    {
        const bool tex16 = tpsm == PSM_CT16 || tpsm == PSM_CT16S;
        const bool tex32 = tpsm == PSM_CT32 || tpsm == PSM_CT24;
        if (!tex16 && !tex32)
            return nullptr; // palettized / Z reinterpretations read local memory
        for (auto &candidate : m_targets)
        {
            Target &target = *candidate;
            if (target.depth || target.block != tbp0 || target.bw != std::max<uint32_t>(tbw, 1u) || target.usedRows == 0u)
                continue;
            if (tex16 ? target.psm != tpsm : (target.psm != PSM_CT32 && target.psm != PSM_CT24))
                continue;
            if (rows > target.height)
                return nullptr;
            // Rows it doesn't mirror yet come from VRAM; rows another view of
            // the memory changed since (tracked as stale) are reloaded. Only the
            // rows this draw samples: a texture's height is a power of two, so a
            // 448-row display read as a texture is 1024 rows tall.
            static const bool s_fullLoad = std::getenv("PS2X_GS_FULL_STALE_LOAD") != nullptr;
            needY1 = s_fullLoad ? rows - 1u : std::min(needY1, rows - 1u);
            growTarget(target, needY1 + 1u);
            loadStaleRows(target, needY0, needY1);
            return &target;
        }
        return nullptr;
    }

    GLuint Renderer::feedbackCopy(const Target &target, GLuint layer)
    {
        GL &gl = m_context.gl;
        const uint32_t width = target.width * m_scale, height = target.height * m_scale;
        if (m_feedbackTexture == 0 || m_feedbackWidth < width || m_feedbackHeight < height)
        {
            if (m_feedbackTexture != 0)
                gl.glDeleteTextures(1, &m_feedbackTexture);
            m_feedbackWidth = std::max(m_feedbackWidth, width);
            m_feedbackHeight = std::max(m_feedbackHeight, height);
            gl.glCreateTextures(GL_TEXTURE_2D, 1, &m_feedbackTexture);
            gl.glTextureStorage2D(m_feedbackTexture, 1, GL_RGBA8, static_cast<GLsizei>(m_feedbackWidth),
                                  static_cast<GLsizei>(m_feedbackHeight));
        }
        gpuMark(GpuWork::Feedback);
        gl.glCopyImageSubData(layer != 0u ? layer : target.texture, GL_TEXTURE_2D, 0, 0, 0, 0, m_feedbackTexture, GL_TEXTURE_2D, 0, 0, 0, 0,
                              static_cast<GLsizei>(width), static_cast<GLsizei>(target.usedRows * m_scale), 1);
        gpuEnd();
        return m_feedbackTexture;
    }

    void Renderer::vramWroteRange(uint32_t beginByte, uint32_t endByte)
    {
        if (!m_gpu)
            return;
        for (auto &target : m_targets)
            markStaleRows(*target, beginByte, endByte);
    }

    void Renderer::growTarget(Target &target, uint32_t needRows)
    {
        const uint32_t oldRows = target.usedRows;
        const uint32_t newRows = std::min(needRows, target.height);
        if (newRows <= oldRows)
            return;
        uint32_t begin = 0, end = 0;
        rowsToBytes(target, oldRows, newRows - 1u, begin, end);
        m_syncReason = "grow";
        resolveRange(begin, end);
        target.usedRows = newRows;
        bufferRange(target.block, target.bw, newRows, target.psm, target.beginByte, target.endByte);
        touchTargetPages(begin, end);
        loadRows(target, oldRows, newRows - oldRows);
    }

    void Renderer::prepareTargetForDraw(Target &target, int32_t drawY0, int32_t drawY1)
    {
        const Ps2SamplerPhase samplerPhase{"prepareTarget"};
        growTarget(target, static_cast<uint32_t>(std::max(0, drawY1 + 1)));
        if (drawY1 >= drawY0 && drawY1 >= 0 && target.usedRows != 0u)
        {
            uint32_t begin = 0, end = 0;
            rowsToBytes(target, static_cast<uint32_t>(std::max(0, drawY0)),
                        std::min(static_cast<uint32_t>(drawY1), target.usedRows - 1u), begin, end);

            // Other views of the memory drawn here: their drawn data reaches
            // VRAM first (oldest first, so the newest wins where they
            // overlap), this target picks it up, and they go stale.
            std::vector<Target *> pending;
            for (auto &other : m_targets)
            {
                if (other.get() == &target || other->usedRows == 0u || !other->gpuDirty())
                    continue;
                // Only drawn rows of it that lie in this memory matter: a
                // target's extent can overlap here while its drawn rows are
                // elsewhere (the display buffer grows into the depth buffer
                // below it; resolving all of it on every depth draw was ~110
                // full-buffer resolves a picture in LCS).
                uint32_t y0 = 0, y1 = 0;
                if (bytesToRows(*other, begin, end, y0, y1) && y0 <= other->dirtyY1 && other->dirtyY0 <= y1)
                    pending.push_back(other.get());
            }
            if (!pending.empty())
            {
                std::vector<std::pair<uint32_t, uint32_t>> ranges;
                for (Target *other : pending)
                {
                    uint32_t b = 0, e = 0;
                    rowsToBytes(*other, other->dirtyY0, other->dirtyY1, b, e);
                    ranges.emplace_back(b, e);
                }
                if (target.gpuDirty())
                    pending.push_back(&target);
                std::sort(pending.begin(), pending.end(),
                          [](const Target *a, const Target *b)
                          { return a->drawSeq < b->drawSeq; });
                m_syncReason = "alias";
                for (Target *t : pending)
                    resolveTarget(*t);
                resolveGroupEnd();
                for (const auto &range : ranges)
                    markStaleRows(target, range.first, range.second);
            }
            for (auto &other : m_targets)
                if (other.get() != &target)
                    markStaleRows(*other, begin, end);
            // The rows drawn must be current; the rest of the target can stay
            // stale - unless the dirty range (one interval) would then span
            // stale rows, which a resolve would write back over newer memory.
            const uint32_t y0 = static_cast<uint32_t>(std::max(0, drawY0)), y1 = static_cast<uint32_t>(drawY1);
            loadStaleRows(target, y0, y1);
            if (target.stale())
            {
                const uint32_t d0 = std::min(target.dirtyY0, y0), d1 = target.gpuDirty() ? std::max(target.dirtyY1, y1) : y1;
                if (target.staleY0 <= d1 && d0 <= target.staleY1)
                    loadStaleRows(target);
            }
            return;
        }
        loadStaleRows(target);
    }

    // -------------------------------------------------------------------- draws

    // How the game reads a texture (region modes never have a replacement), as
    // an index in m_replSamplers. Sampler objects: changing the texture's own
    // parameters on every draw costs the driver a revalidation each time.
    static uint8_t packSampler(const GSDrawState &state)
    {
        const uint64_t clamp = state.context.clamp;
        return static_cast<uint8_t>((state.linearFilter ? 4 : 0) | ((clamp & 3u) == 1u ? 2 : 0) | (((clamp >> 2) & 3u) == 1u ? 1 : 0));
    }

    void Renderer::applyDrawState(const DrawKey &key, const GSDrawState &state)
    {
        const Ps2SamplerPhase samplerPhase{"drawState"};
        GL &gl = m_context.gl;
        const GSContext &ctx = state.context;

        Target &color = colorTarget(ctx.frame);
        const uint32_t ztst = static_cast<uint32_t>((ctx.test >> 17) & 3u);
        const bool useDepth = ztst != 1u || !ctx.zbuf.zmask;
        Target *depth = useDepth ? &depthTarget(ctx.zbuf, ctx.frame.fbw) : nullptr;
        if (depth != nullptr && !ctx.zbuf.zmask && !m_isGeomWorker)
        {
            // The next frame's depth clear (Z test ALWAYS) after a scene: keep
            // the finished scene's depth before the clear overwrites it.
            if (ztst == 1u && m_sceneDepth == depth && m_sceneDepthDraws >= 64u &&
                g_gsFrameInterp.load(std::memory_order_relaxed) && !geomInterp())
                snapshotSceneDepth();
            m_sceneDepth = depth;
            m_sceneDepthColor = &color;
            m_sceneDepthSnapped = false;
            ++m_sceneDepthDraws;
        }
        // Rows this draw can touch: scissor clipped to the geometry.
        const int32_t drawY0 = std::max(key.scissor[1], m_batchY0);
        const int32_t drawY1 = std::min(key.scissor[3], m_batchY1);
        prepareTargetForDraw(color, drawY0, drawY1);
        if (depth)
            prepareTargetForDraw(*depth, drawY0, drawY1);
        m_drawColor = &color;
        m_drawDepth = depth;
        if (m_layers != 0u)
        {
            freshenLayers(color);
            if (depth)
                freshenLayers(*depth);
        }

        // Texture: a colour target holding it is sampled directly (keeps an
        // upscaled image's detail through render-to-texture passes);
        // otherwise it is read from VRAM, where targets drawn over it go first.
        GLuint textureSource = 0;
        PackPicture replacement;
        const DecodedTexture *decoded = nullptr;
        bool readsVram = false; // the draw shader reads the texture from local memory
        m_textureSourceTarget = nullptr;
        m_textureSourceWidth = m_textureSourceHeight = 0;
        const bool run = m_drawingRun; // its textures are in the pool, named by the vertices
        if (state.prim.tme && !run)
        {
            if (replacementsActive() && !m_partReplacementKnown)
                uploadLoadedReplacements();
            static const bool s_vramTextures = std::getenv("PS2X_GS_GPU_NO_RT_TEXTURE") != nullptr;
            // The rows the batch samples, from its texture coordinates (texel
            // v = t / q * height). Unknown (wrapping, region modes, q <= 0):
            // the whole texture.
            uint32_t needY0 = 0u, needY1 = state.textureHeight - 1u;
            // Only for formats a target can be sampled in (textureSourceTarget):
            // nearly every texture is palettized, and this divides per vertex.
            if (key.tpsm == PSM_CT32 || key.tpsm == PSM_CT24 || key.tpsm == PSM_CT16 || key.tpsm == PSM_CT16S)
            {
                const uint32_t wmt = static_cast<uint32_t>((ctx.clamp >> 2) & 3u);
                const float texH = static_cast<float>(state.textureHeight);
                float vMin = 1e30f, vMax = -1e30f;
                bool known = wmt <= 1u && pendingVertices() != 0u;
                const auto rowsOf = [&](const VertexList &vertices)
                {
                    for (const Vertex &v : vertices)
                    {
                        if (!(v.q > 0.0f))
                        {
                            known = false;
                            break;
                        }
                        const float tv = v.t / v.q * texH;
                        vMin = std::min(vMin, tv);
                        vMax = std::max(vMax, tv);
                    }
                };
                rowsOf(m_vertices);
                for (unsigned k = 0; k < m_layers; ++k)
                    rowsOf(m_layerPart[k].vertices);
                // REPEAT only stays inside when the range does; CLAMP clamps.
                if (known && wmt == 0u && (vMin < 0.0f || vMax > texH))
                    known = false;
                if (known && vMin == vMin && vMax == vMax)
                {
                    // A texel either side for bilinear filtering.
                    const float lo = std::clamp(std::floor(vMin) - 1.0f, 0.0f, texH - 1.0f);
                    const float hi = std::clamp(std::ceil(vMax) + 1.0f, 0.0f, texH - 1.0f);
                    needY0 = static_cast<uint32_t>(lo);
                    needY1 = static_cast<uint32_t>(hi);
                }
            }
            Target *source = s_vramTextures ? nullptr
                                            : textureSourceTarget(key.tbp0, key.tbw, key.tpsm, state.textureHeight,
                                                                  needY0, needY1);
            if (source)
            {
                m_textureSourceTarget = source;
                m_textureSourceWidth = state.textureWidth;
                m_textureSourceHeight = state.textureHeight;
                textureSource = source == &color ? feedbackCopy(color) : source->texture;
                if (m_layers != 0u)
                    freshenLayers(*source);
            }
            else if (replacementsActive() &&
                     (replacement = m_partReplacementKnown ? m_partReplacement : replacementTexture(state)))
            {
                // Sampled from the replacement image, not local memory.
            }
            else
            {
                uint32_t begin = 0, end = 0;
                bufferRange(key.tbp0, key.tbw, state.textureHeight, static_cast<uint8_t>(key.tpsm), begin, end);
                m_syncReason = "texture";
                resolveRange(begin, end);
                decoded = decodedTexture(state, begin, end);
                readsVram = decoded == nullptr;
                if (readsVram)
                    lazyUploadNeeded();
            }
        }

        m_draw = &m_draws[!state.prim.tme                                      ? kDrawNone
                          : m_texelBuffer != 0 && (run || decoded != nullptr) ? kDrawPool
                          : textureSource != 0                                ? kDrawTarget
                                                                              : kDrawAny];
        // Every layer at once, unless what the draw reads differs between them.
        const bool readsDrawn = ((ctx.test >> 14) & 1u) != 0u || (state.prim.abe && ((ctx.alpha >> 4) & 3u) == 1u);
        m_drawsAllLayers = m_layers != 0u && m_layeredDraws && m_textureSourceTarget == nullptr && !readsDrawn;
        bindFramebuffer(m_drawsAllLayers ? framebufferOf(color.array, depth ? depth->array : 0u) : framebufferFor(color, depth));
        const int scale = static_cast<int>(m_scale);
        setViewport(0, 0, static_cast<GLsizei>(color.width * m_scale), static_cast<GLsizei>(color.height * m_scale));
        setScissorTest(true);
        const int x0 = std::max(0, key.scissor[0]), y0 = std::max(0, key.scissor[1]);
        const int x1 = std::min<int>(key.scissor[2], static_cast<int>(color.width) - 1);
        const int y1 = std::min<int>(key.scissor[3], static_cast<int>(color.height) - 1);
        setScissor(x0 * scale, y0 * scale, std::max(0, x1 - x0 + 1) * scale, std::max(0, y1 - y0 + 1) * scale);
        m_drawY0 = std::max(y0, drawY0);
        m_drawY1 = std::min(y1, drawY1);

        // Depth: GS Z grows towards the viewer.
        if (depth)
        {
            setDepthTest(true);
            static const GLenum funcs[4] = {GL_NEVER, GL_ALWAYS, GL_GEQUAL, GL_GREATER};
            setDepthFunc(funcs[ztst]);
            // Frame interpolation needs every solid thing in the depth buffer,
            // and LCS draws its peds depth-tested but without the depth write:
            // the warp then moved them as the wall behind them. While
            // interpolating, opaque depth-tested draws write depth (anything
            // later that they now hide was behind them anyway; blended draws -
            // shadows, decals, glass - are left alone). PS2X_INTERP_FORCE_ZWRITE=0
            // turns it off.
            static const bool s_forceZ = []()
            {
                const char *env = std::getenv("PS2X_INTERP_FORCE_ZWRITE");
                return env == nullptr || std::atoi(env) != 0;
            }();
            // Alpha-tested draws (foliage: ATE on, ATST not ALWAYS) count as
            // solid even when blended: the test discards the see-through texels,
            // so only the leaves themselves write depth.
            const uint64_t test = ctx.test;
            // Only when failing texels are dropped (AFAIL KEEP) and the
            // reference is meaningful: with a low AREF or AFAIL FB_ONLY the
            // see-through texels still draw, and their depth would stamp the
            // whole card - a halo of "solid" sky the warp drags around.
            const uint32_t atst = (test >> 1) & 7u, aref = (test >> 4) & 0xFFu, afail = (test >> 12) & 3u;
            const bool alphaTested = (test & 1u) != 0u && atst >= 4u && atst <= 6u && aref >= 0x20u && afail == 0u;
            const bool forceZ = s_forceZ && ctx.zbuf.zmask && ztst >= 2u && (!state.prim.abe || alphaTested) &&
                                g_gsFrameInterp.load(std::memory_order_relaxed) && !geomInterp();
            setDepthMask((ctx.zbuf.zmask && !forceZ) ? GL_FALSE : GL_TRUE);
        }
        else
        {
            setDepthTest(false);
        }

        // Frame write mask (whole channels only for now).
        const uint32_t fbmsk = ctx.frame.fbmsk;
        setColorMask((fbmsk & 0xFFu) != 0xFFu, (fbmsk & 0xFF00u) != 0xFF00u, (fbmsk & 0xFF0000u) != 0xFF0000u,
                       (fbmsk & 0xFF000000u) != 0xFF000000u && ctx.frame.psm != PSM_CT24);

        // Every value the draw shader reads, as one block (see kDrawParamsGlsl). It
        // starts from the last draw's, so a draw without texturing keeps the
        // texture fields as they were and more draws find the block unchanged.
        DrawParams params = m_drawParams;
        // Blend: Cv = (A - B) * C / 128 + D, A/B/D in {Cs, Cd, 0}, C in {As, Ad, FIX}.
        const uint64_t alpha = ctx.alpha;
        const uint32_t a = alpha & 3u, b = (alpha >> 2) & 3u, c = (alpha >> 4) & 3u, d = (alpha >> 6) & 3u;
        const float sk = float(a == 0u) - float(b == 0u), sc = float(d == 0u);
        const float dk = float(a == 1u) - float(b == 1u), dc = float(d == 1u);
        if (state.prim.abe)
        {
            setBlend(true);
            GLenum equation = GL_FUNC_ADD;
            if (dk < 0.0f && dc == 0.0f)
                equation = GL_FUNC_SUBTRACT; // Cs*as - Cd*|ad|
            else if (sk < 0.0f && sc == 0.0f)
                equation = GL_FUNC_REVERSE_SUBTRACT; // Cd*ad - Cs*|as|
            // What the picture so far is multiplied by. The shader hands it over per
            // pixel (a second colour output), which costs the GPU half its blending
            // speed or more; when it is one number for the whole draw (C is FIX, or
            // D counts fully or not at all) it is set here instead. Same result.
            // PABE decides per pixel.
            float factor = -1.0f; // the shader's
            if (m_constantBlend && !state.pabe && (dk == 0.0f || c >= 2u))
                factor = std::min(std::abs((c >= 2u ? float((alpha >> 32) & 0xFFu) / 128.0f : 0.0f) * dk + dc), 1.0f);
            if (factor < 0.0f)
                m_draw += kDrawKinds; // the program that has the output
            if (m_glState.blendEquation == -1 || m_glState.blendFactor != factor)
            {
                m_glState.blendFactor = factor;
                if (factor > 0.0f && factor < 1.0f)
                    gl.glBlendColor(factor, factor, factor, factor);
                gl.glBlendFuncSeparate(GL_ONE,
                                       factor < 0.0f    ? GL_SRC1_COLOR
                                       : factor == 0.0f ? GL_ZERO
                                       : factor == 1.0f ? GL_ONE
                                                        : GL_CONSTANT_COLOR,
                                       GL_ONE, GL_ZERO);
            }
            if (m_glState.blendEquation != static_cast<int32_t>(equation))
            {
                m_glState.blendEquation = static_cast<int32_t>(equation);
                gl.glBlendEquationSeparate(equation, GL_FUNC_ADD);
            }
            else
            {
                ++m_glStateSkips;
                gpuStat(g_gsGpuStateSkips);
            }
        }
        else
        {
            setBlend(false);
        }
        params.blend[0] = sk;
        params.blend[1] = sc;
        params.blend[2] = dk;
        params.blend[3] = dc;
        params.flags2[0] = state.prim.abe ? 1 : 0;
        params.flags2[1] = static_cast<int32_t>(c);
        params.flags2[2] = state.pabe ? 1 : 0;
        params.target[0] = static_cast<float>(color.width);
        params.target[1] = static_cast<float>(color.height);
        params.fog[3] = static_cast<float>((alpha >> 32) & 0xFFu);

        // Tests.
        const uint64_t test = ctx.test;
        params.flags1[0] = static_cast<int32_t>(test & 1u);
        params.flags1[1] = static_cast<int32_t>((test >> 1) & 7u);
        params.flags1[2] = static_cast<int32_t>((test >> 4) & 0xFFu);
        params.flags1[3] = static_cast<int32_t>((test >> 12) & 3u);
        const bool date = ((test >> 14) & 1u) != 0u;
        params.flags2[3] = date ? 1 : 0;
        params.flags3[0] = static_cast<int32_t>((test >> 15) & 1u);
        params.flags3[1] = (ctx.fba & 1u) != 0u && ctx.frame.psm == PSM_CT32 ? 1 : 0;

        // Destination reads (DATE, Ad blending) sample the bound target.
        const bool readsTarget = date || (state.prim.abe && c == 1u);
        if (readsTarget)
        {
            gl.glBindTextureUnit(1, color.texture);
            gpuStat(g_gsGpuBarriers, 1u);
            gl.glTextureBarrier();
        }

        // Texture.
        params.flags0[0] = state.prim.tme ? 1 : 0;
        params.flags0[1] = static_cast<int32_t>(ctx.tex0.tfx);
        params.flags0[2] = run ? 0 : static_cast<int32_t>(ctx.tex0.tcc);
        params.flags0[3] = state.prim.fge ? 1 : 0;
        params.fog[0] = float(state.fogR);
        params.fog[1] = float(state.fogG);
        params.fog[2] = float(state.fogB);
        if (state.prim.tme && !run)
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
        params.flags3[3] = textureSource != 0 ? scale : 0;
        if (textureSource != 0)
            gl.glBindTextureUnit(3, textureSource);
        params.flags3[2] = run ? 3 : replacement ? 1 : decoded != nullptr ? 2 : 0;
        if (replacement)
            params.clut[2] = replacement.layer;
        if (decoded != nullptr && m_texelBuffer != 0)
            params.clut[1] = static_cast<int32_t>(decoded->place * kTexelUnit);
        else if (decoded != nullptr && m_glState.decodedTexture != decoded->texture)
        {
            m_glState.decodedTexture = decoded->texture;
            gl.glBindTextureUnit(5, decoded->texture);
        }
        if (!run)
            params.clut[0] = static_cast<int32_t>(m_currentClutSlot * 512u);
        if (readsVram)
            overlayParams(params);
        setDrawParams(params);
        useProgram(m_draw->id);
        if (replacement)
        {
            const uint8_t sampler = packSampler(state);
            const GLuint texture = m_packArrays[replacement.array - 1u].texture;
            if (m_glState.replSampler != m_replSamplers[sampler])
            {
                m_glState.replSampler = m_replSamplers[sampler];
                gl.glBindSampler(4, m_replSamplers[sampler]);
            }
            if (m_glState.replacement != texture)
            {
                m_glState.replacement = texture;
                gl.glBindTextureUnit(4, texture);
            }
        }
        bindVao(run ? m_runVao : m_vao);
    }

    // Creates the target's overlay mask if needed, clears it once per frame, and
    // returns its framebuffer (0 if the target cannot have one). The clear
    // matters because a copy only overwrites the region it covers.
    GLuint Renderer::ensureTargetMask(GL &gl, Target &target)
    {
        if (target.depth || target.texture == 0)
            return 0;
        const uint32_t w = target.width * m_scale, h = target.height * m_scale;
        if (target.maskTexture == 0)
        {
            gl.glCreateTextures(GL_TEXTURE_2D, 1, &target.maskTexture);
            gl.glTextureStorage2D(target.maskTexture, 1, GL_R8, static_cast<GLsizei>(w), static_cast<GLsizei>(h));
            gl.glTextureParameteri(target.maskTexture, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            gl.glTextureParameteri(target.maskTexture, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            gl.glTextureParameteri(target.maskTexture, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            gl.glTextureParameteri(target.maskTexture, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            gl.glCreateFramebuffers(1, &target.maskFramebuffer);
            gl.glNamedFramebufferTexture(target.maskFramebuffer, GL_COLOR_ATTACHMENT0, target.maskTexture, 0);
            gl.glNamedFramebufferDrawBuffer(target.maskFramebuffer, GL_COLOR_ATTACHMENT0);
            target.maskFrame = ~0ull;
        }
        if (target.maskFrame != m_presentIndex)
        {
            target.maskFrame = m_presentIndex;
            const GLfloat zero = 0.0f;
            gl.glClearNamedFramebufferfv(target.maskFramebuffer, GL_COLOR, 0, &zero);
        }
        return target.maskFramebuffer;
    }

    // Marks the pending batch in the target's overlay mask. Only called for
    // primitives with no perspective (see the note in flushBatch): the HUD and
    // the minimap are drawn in screen space, so they do not move with the camera
    // and the blur/interpolation passes must leave them alone.
    void Renderer::drawOverlayMask(GL &gl, Target &target)
    {
        if (ensureTargetMask(gl, target) == 0)
            return;
        // Remember the widest target overlays are drawn into - the scene
        // framebuffer. The compose reads the mask from there, not from the
        // display: the copies that carry it to the display happen on only some
        // frames, and the narrow targets (the minimap's own 128-wide one) are not
        // the frame.
        if (m_overlayTarget == nullptr || target.width > m_overlayTarget->width)
            m_overlayTarget = &target;
        Program &p = m_mask;
        useProgram(p.id);
        setUniform2f(p, uniform(p, "u_targetSize"), static_cast<float>(target.width), static_cast<float>(target.height));
        bindFramebuffer(target.maskFramebuffer);
        setBlend(false);
        setDepthTest(false);
        setColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        // Viewport, scissor and VAO are the ones applyDrawState just set for this
        // same target, and the next draw re-applies all of it.
        // No barrier after: the mask is only ever sampled by later draws, which
        // GL orders after this render without one. (It used to issue
        // glMemoryBarrier here for every overlay draw.)
        drawBatch(0, static_cast<GLsizei>(m_indices.empty() ? m_vertices.size() : m_indices.size()));
    }

    // A screen-space pass that reads one target and writes another is a copy of
    // the frame, and the overlay mask has to travel with it: the HUD is in those
    // pixels, and by compose time the display has been copied through at least
    // one other buffer, so a mask left on the scene target is invisible.
    void Renderer::drawMaskCopy(GL &gl, Target &dst, Target &src)
    {
        if (ensureTargetMask(gl, dst) == 0)
            return;
        // Clearing the source here too means a source with no overlays this frame
        // copies zeros rather than the previous frame's bits.
        ensureTargetMask(gl, src);
        Program &p = m_maskCopy;
        useProgram(p.id);
        setUniform2f(p, uniform(p, "u_targetSize"), static_cast<float>(dst.width), static_cast<float>(dst.height));
        setUniform2f(p, uniform(p, "u_srcSize"), static_cast<float>(m_textureSourceWidth),
                     static_cast<float>(m_textureSourceHeight));
        setUniform1f(p, uniform(p, "u_srcScale"), static_cast<float>(m_scale));
        gl.glBindTextureUnit(0, src.maskTexture != 0 ? src.maskTexture : m_zeroMask);
        bindFramebuffer(dst.maskFramebuffer);
        setBlend(false);
        setDepthTest(false);
        setColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        drawBatch(0, static_cast<GLsizei>(m_indices.empty() ? m_vertices.size() : m_indices.size()));
    }

    void Renderer::drawAlphaBatch(GLint first, const VertexList &vertices, const std::vector<uint16_t> &indices)
    {
        auto &gl = m_context.gl;
        const uint64_t test = m_keyState.context.test;
        const unsigned comparison = (test >> 1) & 7u;
        const GLsizei count = static_cast<GLsizei>(indices.empty() ? vertices.size() : indices.size());
        const GLint batchFirst = m_firstVertex; // the shadow batch is somewhere else
        m_firstVertex = first;
        struct Restore
        {
            GLint &to;
            GLint value;
            ~Restore() { to = value; }
        } restore{m_firstVertex, batchFirst};
        if (!g_gsFixTreeTransparency.load(std::memory_order_relaxed) ||
            (test & 1u) == 0u || ((test >> 12) & 3u) != 1u || comparison == 1u ||
            !m_glState.depthTest || m_glState.depthMask != GL_TRUE)
        {
            drawBatch(0, count);
            return;
        }

        if (comparison == 0u) // Every fragment fails.
        {
            setDepthMask(GL_FALSE);
            drawBatch(0, count);
            setDepthMask(GL_TRUE);
            return;
        }

        const GLint alphaPass = uniform(*m_draw, "u_alphaPass");
        // The Stories foliage state uses source-alpha blending and a high
        // cutoff for depth writes. Draw the solid fragments first, then blend
        // the translucent fragments against that depth. Intersecting foliage
        // can blend differently from primitive order. Keep the ordered path
        // for other states and for render comparisons.
        static const bool orderedAlphaFail = std::getenv("PS2X_GS_ORDERED_ALPHA_FAIL") != nullptr;
        const bool foliageState = m_keyState.prim.tme && m_keyState.prim.abe &&
                                  (m_keyState.context.alpha & 0xffu) == 0x44u &&
                                  m_glState.depthFunc == GL_GEQUAL && (test & (1u << 14)) == 0u &&
                                  comparison == 5u && ((test >> 4) & 255u) == 120u &&
                                  (!m_textureSourceTarget || m_textureSourceTarget != m_drawColor);
        if (foliageState && !orderedAlphaFail)
        {
            gl.glProgramUniform1i(m_draw->id, alphaPass, 1);
            drawBatch(0, count);
            setDepthMask(GL_FALSE);
            gl.glProgramUniform1i(m_draw->id, alphaPass, 2);
            drawBatch(0, count);
            gl.glProgramUniform1i(m_draw->id, alphaPass, 0);
            setDepthMask(GL_TRUE);
            return;
        }

        // Non-overlapping triangles can share the two passes. End the group
        // before any potential overlap to preserve framebuffer and depth order.
        struct Bounds
        {
            float left, right, top, bottom;
        };
        const auto boundsAt = [&](GLsizei i)
        {
            const auto corner = [&](GLsizei n) -> const Vertex &
            { return vertices[indices.empty() ? static_cast<size_t>(n) : indices[static_cast<size_t>(n)]]; };
            const Vertex &a = corner(i), &b = corner(i + 1), &c = corner(i + 2);
            return Bounds{std::min({a.x, b.x, c.x}), std::max({a.x, b.x, c.x}),
                          std::min({a.y, b.y, c.y}), std::max({a.y, b.y, c.y})};
        };
        for (GLsizei begin = 0; begin < count;)
        {
            auto bounds = boundsAt(begin);
            GLsizei end = begin + 3;
            for (; end < count; end += 3)
            {
                const auto next = boundsAt(end);
                if (!(next.right < bounds.left || next.left > bounds.right ||
                      next.bottom < bounds.top || next.top > bounds.bottom))
                    break;
                bounds = {std::min(bounds.left, next.left), std::max(bounds.right, next.right),
                          std::min(bounds.top, next.top), std::max(bounds.bottom, next.bottom)};
            }
            setDepthMask(GL_TRUE);
            gl.glProgramUniform1i(m_draw->id, alphaPass, 1);
            drawBatch(begin, end - begin);
            setDepthMask(GL_FALSE);
            gl.glProgramUniform1i(m_draw->id, alphaPass, 2);
            drawBatch(begin, end - begin);
            begin = end;
        }
        gl.glProgramUniform1i(m_draw->id, alphaPass, 0);
        setDepthMask(GL_TRUE);
    }

    void Renderer::flushBatch()
    {
        closePart();
        drawRun();
    }

    void Renderer::closePart()
    {
        const Ps2SamplerPhase samplerPhase{"flushBatch"};
        if (!m_gpu || pendingVertices() == 0u)
        {
            clearBatch();
            m_haveKey = false;
            return;
        }
        if (((m_keyState.context.test >> 17) & 3u) == 0u) // ZTST NEVER: nothing drawn
        {
            clearBatch();
            m_haveKey = false;
            return;
        }
        // Full-screen passes the settings leave out (gs_post_passes.h). Frame
        // interpolation leaves them all out: they change the display after the
        // world is copied there, so it stops matching the world the HUD split
        // compares it with. PS2X_INTERP_KEEP_BLUR=1 keeps them.
        static const bool s_keepBlur = std::getenv("PS2X_INTERP_KEEP_BLUR") != nullptr;
        const bool interpolating = !s_keepBlur && g_gsFrameInterp.load(std::memory_order_relaxed) &&
                                   g_gsStoriesPostPasses.load(std::memory_order_relaxed);
        if (gsSkipPostPass(m_keyState) || (interpolating && gsStoriesPostPass(m_keyState) != GsPostPass::None))
        {
            clearBatch();
            m_haveKey = false;
            ++m_statBlurSkipped;
            return;
        }
        m_partReplacementKnown = false;
        if (!mergePart())
        {
            drawRun();
            drawPart();
        }
        m_partReplacementKnown = false;
        clearBatch();
        m_haveKey = false;
    }

    namespace
    {
        // A vertex of a run: the unit of the pool its texture starts at (20 bits),
        // log2 of the size (4 bits each), and how it is read.
        constexpr uint32_t kRunTexelWidth = 20u, kRunTexelHeight = 24u;
        constexpr uint32_t kRunTexelClampS = 1u << 28, kRunTexelClampT = 1u << 29, kRunTexelLinear = 1u << 30,
                           kRunTexelAlpha = 1u << 31;
        // Or, with a width no texture has: a picture of a texture pack, its layer
        // (kPackLayerBits) and which of the run's units its array is on (5 bits).
        constexpr uint32_t kRunTexelPack = 15u << kRunTexelWidth;

        uint32_t log2Of(uint32_t size)
        {
            uint32_t bits = 0;
            while ((1u << bits) < size)
                ++bits;
            return bits;
        }
    }

    // The last row that geometry with a lower edge at y touches: its first sample
    // is half a target pixel down (see appendPrimitiveTo), and an edge on a sample
    // leaves it out. One row too many is no harmless guess: at the end of a 256-row
    // buffer it is in the next one's memory, and both were then written to local
    // memory and read back again and again (VCS's glow, five times a picture).
    int32_t Renderer::lastRow(float y) const
    {
        return static_cast<int32_t>(std::ceil(y - 0.5f / static_cast<float>(m_scale) - 1.0f / 1024.0f)) - 1;
    }

    // Whether the run under way may draw to that memory.
    bool Renderer::runDraws(uint32_t beginByte, uint32_t endByte) const
    {
        return m_run.open && ((m_run.draws[0][0] < endByte && beginByte < m_run.draws[0][1]) ||
                              (m_run.draws[1][0] < endByte && beginByte < m_run.draws[1][1]));
    }

    // Adds the pending vertices to the run of draws under way, starting another
    // one if theirs differs in more than the texture. A street in LCS is 2000
    // to 3000 draws a picture, nearly all of them the same but for a texture that
    // was uploaded just before to the same place: 240 to 660 as runs. What each
    // draw costs the driver is the limit on slower PCs (Windows, RX 580: its thread
    // at 89-98% of a core).
    // False: they need a draw of their own, after the run.
    bool Renderer::mergePart()
    {
        // PS2X_GS_MERGE_DRAWS=0: every draw on its own; 2: only those that need
        // two passes (see twoPasses below), which keep the game's order then.
        static const int s_mode = []()
        {
            const char *env = std::getenv("PS2X_GS_MERGE_DRAWS");
            const bool on = std::getenv("PS2X_GS_MERGE_TEST") == nullptr && std::getenv("PS2X_GS_ORDERED_ALPHA_FAIL") == nullptr &&
                            std::getenv("PS2X_GS_TRACE_DRAWS") == nullptr && std::getenv("PS2X_GS_TRACE_FULLSCREEN") == nullptr &&
                            std::getenv("PS2X_FRAME_INTERP_TEST") == nullptr;
            return !on ? 0 : env == nullptr ? 1 : std::atoi(env);
        }();
        // The overlay mask and frame interpolation want to see every draw.
        if (s_mode == 0 || m_texelBuffer == 0 || !m_streamRing || m_isGeomWorker || m_maskEnabled || geomMode() != 0 ||
            g_gsFrameInterp.load(std::memory_order_relaxed) || pendingVertices() > 65536u || (m_layerVertices != 0u && !m_layeredDraws))
            return false;
        const GSDrawState &state = m_keyState;
        const GSContext &ctx = state.context;
        const bool readsTarget = ((ctx.test >> 14) & 1u) != 0u || (state.prim.abe && ((ctx.alpha >> 4) & 3u) == 1u);
        if (readsTarget || (state.prim.tme && ((ctx.clamp & 3u) > 1u || ((ctx.clamp >> 2) & 3u) > 1u)))
            return false;

        // The pending vertices: the game's own picture's, then each layer's. (The
        // vertices say which layer they are for, so one draw does for all.)
        struct Piece
        {
            const VertexList *vertices;
            const std::vector<uint16_t> *indices;
        } pieces[1u + kMaxLayers];
        size_t pieceCount = 0;
        if (!m_vertices.empty())
            pieces[pieceCount++] = {&m_vertices, &m_indices};
        for (unsigned k = 0; k < m_layers && m_layerVertices != 0u; ++k)
            if (!m_layerPart[k].vertices.empty())
                pieces[pieceCount++] = {&m_layerPart[k].vertices, &m_layerPart[k].indices};

        // Bounds, and the range of the colours' alpha (the top byte of lane 3).
        __m128 low = _mm_loadu_ps(&(*pieces[0].vertices)[0].x), high = low;
        __m128i lowBytes = _mm_castps_si128(low), highBytes = lowBytes;
        for (size_t p = 0; p < pieceCount; ++p)
            for (const Vertex &v : *pieces[p].vertices)
            {
                const __m128 xyzc = _mm_loadu_ps(&v.x);
                low = _mm_min_ps(xyzc, low);
                high = _mm_max_ps(xyzc, high);
                lowBytes = _mm_min_epu8(lowBytes, _mm_castps_si128(xyzc));
                highBytes = _mm_max_epu8(highBytes, _mm_castps_si128(xyzc));
            }
        uint32_t alphaLow = static_cast<uint32_t>(_mm_extract_epi16(lowBytes, 7)) >> 8;
        uint32_t alphaHigh = static_cast<uint32_t>(_mm_extract_epi16(highBytes, 7)) >> 8;

        uint32_t texel = 0u;
        PackPicture picture;
        uint32_t begin = 0u, end = 0u;
        if (state.prim.tme)
        {
            if (!replacementsActive())
                return false; // no decoded textures
            bufferRange(m_key.tbp0, m_key.tbw, state.textureHeight, static_cast<uint8_t>(m_key.tpsm), begin, end);
            for (uint32_t page = begin / kPageBytes; page * kPageBytes < end; ++page)
                if (m_targetPages[page] != 0u)
                    return false; // from a render target, or resolved first
            if (runDraws(begin, end))
                return false;
            uploadLoadedReplacements();
            m_partReplacement = replacementTexture(state);
            m_partReplacementKnown = true;
            picture = m_partReplacement;
            uint32_t texLow = 0u, texHigh = 0u;
            if (picture)
            {
                if (m_packUnitCount == 0u)
                    return false;
                texel = picture.layer | kRunTexelPack;
                texLow = picture.alphaLow;
                texHigh = picture.alphaHigh;
            }
            else
            {
                const DecodedTexture *decoded = decodedTexture(state, begin, end);
                if (decoded == nullptr)
                    return false;
                texel = decoded->place | (log2Of(state.textureWidth) << kRunTexelWidth) |
                        (log2Of(state.textureHeight) << kRunTexelHeight) | ((ctx.clamp & 3u) == 1u ? kRunTexelClampS : 0u) |
                        (((ctx.clamp >> 2) & 3u) == 1u ? kRunTexelClampT : 0u) | (state.linearFilter ? kRunTexelLinear : 0u);
                texLow = decoded->alphaLow;
                texHigh = decoded->alphaHigh;
            }
            if (ctx.tex0.tcc)
            {
                texel |= kRunTexelAlpha;
                // As the draw shader works out a pixel's alpha.
                if (ctx.tex0.tfx == 0u)
                {
                    alphaLow = std::min(texLow * alphaLow / 128u, 255u);
                    alphaHigh = std::min(texHigh * alphaHigh / 128u, 255u);
                }
                else if (ctx.tex0.tfx == 2u)
                {
                    alphaLow = std::min(texLow + alphaLow, 255u);
                    alphaHigh = std::min(texHigh + alphaHigh, 255u);
                }
                else
                {
                    alphaLow = texLow;
                    alphaHigh = texHigh;
                }
            }
        }

        // The state they need, given that range: three in four of LCS's
        // alpha-tested, blended draws are solid through and through.
        DrawKey key = m_key;
        key.tex1 = key.clamp = key.clutVersion = 0u;
        key.tbp0 = key.tbw = key.tpsm = key.tw = key.th = key.tcc = 0u;
        key.cbp = key.cpsm = key.csm = key.csa = 0u;
        key.ta0 = key.ta1 = key.aem = key.linear = 0u;
        const DrawKey original = key;
        constexpr uint64_t kAlphaTestBits = 0x3FFFu;
        // With the tree fix: whether a draw with the original state takes two
        // passes, and whether these vertices have anything in the second one.
        bool twoPasses = false, second = false;
        bool originalWorks = true; // with the original state in a run
        if ((key.test & 1u) == 0u)
            key.test &= ~kAlphaTestBits;
        else
        {
            const uint32_t atst = static_cast<uint32_t>(key.test >> 1) & 7u, aref = static_cast<uint32_t>(key.test >> 4) & 0xFFu,
                           afail = static_cast<uint32_t>(key.test >> 12) & 3u;
            const bool splits = g_gsFixTreeTransparency.load(std::memory_order_relaxed) && afail == 1u && key.zmask == 0u;
            // drawAlphaBatch draws its foliageState in two passes, and others
            // group by group to keep the order of the primitives: not in a run.
            const bool foliage = splits && state.prim.tme && state.prim.abe && (ctx.alpha & 0xFFu) == 0x44u &&
                                 ((ctx.test >> 17) & 3u) == 2u && atst == 5u && aref == 120u;
            originalWorks = !splits || foliage;
            const int result = alphaTestRange(atst, aref, alphaLow, alphaHigh);
            if (result == 1)
                key.test &= ~kAlphaTestBits;
            else if (result == 0 && (afail == 0u || afail == 2u))
                return true; // nothing of them is seen
            else if (result == 0 && afail == 1u)
            {
                key.test &= ~kAlphaTestBits;
                if (splits)
                    key.zmask = 1u; // colour only
                second = splits;
            }
            else if (splits)
            {
                if (!foliage || s_mode == 2)
                    return false;
                second = true;
            }
            twoPasses = foliage;
        }
        if (key.abe != 0u)
        {
            const uint32_t a = key.alpha & 3u, b = (key.alpha >> 2) & 3u, c = (key.alpha >> 4) & 3u, d = (key.alpha >> 6) & 3u;
            const uint32_t fix = static_cast<uint32_t>(key.alpha >> 32) & 0xFFu;
            // A factor of 1: (A - B) + D, which is the source for A = Cs, B = D.
            if ((c == 0u ? alphaLow == 128u && alphaHigh == 128u : fix == 128u) && a == 0u && b == d)
            {
                key.abe = key.pabe = 0u;
                key.alpha = 0u;
            }
        }
        else
            key.pabe = 0u;

        const size_t vertexCount = pendingVertices(), vertexBytes = vertexCount * sizeof(Vertex);
        size_t indexCount = 0;
        for (size_t p = 0; p < pieceCount; ++p)
            indexCount += pieces[p].indices->empty() ? pieces[p].vertices->size() : pieces[p].indices->size();
        const size_t indexBytes = indexCount * sizeof(uint16_t);
        bool fresh = false;
        // Solid and see-through textures alternate all the time, so a run whose
        // draws had the same original state goes back to that state rather than
        // end: it is right for all of them.
        bool joins = m_run.open && m_run.vertices + vertexCount <= 65536u &&
                     ringFollows(m_vertexRing, m_run.vertexEnd, vertexBytes) && ringFollows(m_indexRing, m_run.indexEnd, indexBytes);
        int unit = 0; // of the pack picture's array
        if (joins && picture)
            joins = (unit = packUnit(picture.array, packSampler(state))) >= 0;
        if (joins && !(m_run.key == key))
        {
            joins = originalWorks && ((m_run.key == original) || (m_run.oneOriginal && m_run.original == original));
            if (joins && !(m_run.key == original))
                setRunKey(original, twoPasses);
        }
        if (joins)
            m_run.oneOriginal = m_run.oneOriginal && m_run.original == original;
        else
        {
            drawRun();
            m_run.state = state;
            m_run.original = original;
            m_run.oneOriginal = originalWorks;
            m_run.second.clear();
            m_run.packUnits = 0u;
            if (picture)
                unit = packUnit(picture.array, packSampler(state));
            setRunKey(key, twoPasses && key == original);
            const GSContext &to = state.context;
            // The memory it may draw to: what comes before the run is drawn and
            // reads or writes that must not overtake it.
            const auto drawnRange = [&](Target &target, uint32_t (&range)[2])
            {
                const int32_t last = static_cast<int32_t>(target.height) - 1;
                rowsToBytes(target, static_cast<uint32_t>(std::clamp(original.scissor[1], 0, last)),
                            static_cast<uint32_t>(std::clamp(original.scissor[3], 0, last)), range[0], range[1]);
            };
            m_inFlush = true;
            drawnRange(colorTarget(to.frame), m_run.draws[0]);
            m_run.draws[1][0] = m_run.draws[1][1] = 0u;
            if (((original.test >> 17) & 3u) != 1u || original.zmask == 0u)
                drawnRange(depthTarget(to.zbuf, to.frame.fbw), m_run.draws[1]);
            m_inFlush = false;
            m_run.open = true;
            fresh = true;
            if (state.prim.tme && runDraws(begin, end))
            {
                m_run.open = false; // it reads what it draws to
                return false;
            }
            m_run.vertices = 0u;
            m_run.x0 = m_run.y0 = INT32_MAX;
            m_run.x1 = m_run.y1 = INT32_MIN;
        }

        bool vertexRingNew = false, indexRingNew = false;
        const size_t vertexAt = ringAlloc(m_vertexRing, vertexBytes, sizeof(Vertex), 64u << 20, vertexRingNew);
        const size_t indexAt = vertexAt == SIZE_MAX ? SIZE_MAX : ringAlloc(m_indexRing, indexBytes, sizeof(uint16_t), 16u << 20, indexRingNew);
        if (vertexAt == SIZE_MAX || indexAt == SIZE_MAX)
        {
            m_streamRing = false; // could not map: no runs from here on
            m_run.open = m_run.open && !fresh;
            return false;
        }
        if (vertexRingNew || indexRingNew)
            bindRings();
        if (fresh)
        {
            m_run.vertexBegin = vertexAt;
            m_run.indexBegin = indexAt;
        }
        if (picture)
            texel |= static_cast<uint32_t>(unit) << kPackLayerBits;
        std::fill_n(reinterpret_cast<uint32_t *>(m_vertexRing.base + m_vertexRing.size) + vertexAt / sizeof(Vertex), vertexCount, texel);
        uint8_t *vertexTo = m_vertexRing.base + vertexAt;
        uint16_t *to = reinterpret_cast<uint16_t *>(m_indexRing.base + indexAt);
        size_t pieceBase = m_run.vertices;
        for (size_t p = 0; p < pieceCount; ++p)
        {
            const VertexList &vertices = *pieces[p].vertices;
            const std::vector<uint16_t> &indices = *pieces[p].indices;
            std::memcpy(vertexTo, vertices.data(), vertices.size() * sizeof(Vertex));
            vertexTo += vertices.size() * sizeof(Vertex);
            const uint16_t base = static_cast<uint16_t>(pieceBase);
            const size_t count = indices.empty() ? vertices.size() : indices.size();
            if (indices.empty())
                for (size_t i = 0; i < count; ++i)
                    to[i] = static_cast<uint16_t>(base + i);
            else
                for (size_t i = 0; i < count; ++i)
                    to[i] = static_cast<uint16_t>(base + indices[i]);
            if (second) // not copied from `to`: reading mapped memory can be very slow
                for (size_t i = 0; i < count; ++i)
                    m_run.second.push_back(static_cast<uint16_t>(base + (indices.empty() ? i : indices[i])));
            to += count;
            pieceBase += vertices.size();
        }
        m_run.vertexEnd = vertexAt + vertexBytes;
        m_run.indexEnd = indexAt + indexBytes;
        m_run.vertices += static_cast<uint32_t>(vertexCount);
        float lowXy[4], highXy[4];
        _mm_storeu_ps(lowXy, low);
        _mm_storeu_ps(highXy, high);
        m_run.x0 = std::min(m_run.x0, static_cast<int32_t>(std::floor(lowXy[0])));
        m_run.y0 = std::min(m_run.y0, static_cast<int32_t>(std::floor(lowXy[1])));
        m_run.x1 = std::max(m_run.x1, static_cast<int32_t>(std::ceil(highXy[0])) - 1);
        m_run.y1 = std::max(m_run.y1, lastRow(highXy[1]));
        ++m_statParts;
        return true;
    }

    void Renderer::setRunKey(const DrawKey &key, bool twoPasses)
    {
        m_run.key = key;
        m_run.twoPasses = twoPasses;
        GSContext &to = m_run.state.context;
        to.test = key.test;
        to.alpha = key.alpha;
        to.zbuf.zmask = key.zmask != 0u;
        m_run.state.prim.abe = key.abe != 0u;
        m_run.state.pabe = key.pabe != 0u;
    }

    // The unit an array of pack pictures has in the run under way: the one it
    // had before, else one the run does not use, that of the longest ago.
    int Renderer::packUnit(uint16_t array, uint8_t sampler)
    {
        int found = -1;
        for (uint32_t i = 0; i < m_packUnitCount; ++i)
        {
            const PackUnit &unit = m_packUnits[i];
            if (unit.array == array && unit.sampler == sampler)
            {
                found = static_cast<int>(i);
                break;
            }
            if (((m_run.packUnits >> i) & 1u) == 0u && (found < 0 || unit.lastUse < m_packUnits[found].lastUse))
                found = static_cast<int>(i);
        }
        if (found >= 0)
        {
            PackUnit &unit = m_packUnits[found];
            unit.array = array;
            unit.sampler = sampler;
            unit.lastUse = ++m_packUnitUse;
            m_run.packUnits |= 1u << found;
        }
        return found;
    }

    void Renderer::bindPackUnits()
    {
        GL &gl = m_context.gl;
        for (uint32_t i = 0; i < m_packUnitCount; ++i)
        {
            if (((m_run.packUnits >> i) & 1u) == 0u)
                continue;
            PackUnit &unit = m_packUnits[i];
            const GLuint texture = m_packArrays[unit.array - 1u].texture;
            if (unit.texture != texture)
                gl.glBindTextureUnit(kPackFirstUnit + i, unit.texture = texture);
            if (unit.boundSampler != m_replSamplers[unit.sampler])
                gl.glBindSampler(kPackFirstUnit + i, unit.boundSampler = m_replSamplers[unit.sampler]);
        }
    }

    // Draws the run under way, if there is one.
    void Renderer::drawRun()
    {
        if (!m_run.open)
            return;
        m_run.open = false;
        const Ps2SamplerPhase samplerPhase{"drawRun"};
        m_batchX0 = m_run.x0;
        m_batchX1 = m_run.x1;
        m_batchY0 = m_run.y0;
        m_batchY1 = m_run.y1;
        m_inFlush = m_drawingRun = true;
        applyDrawState(m_run.key, m_run.state);
        m_inFlush = m_drawingRun = false;
        bindPackUnits();

        ScopeTimer timer{m_timeDraw};
        gpuMark(GpuWork::Draw);
        GL &gl = m_context.gl;
        const auto draw = [&](size_t indexBegin, size_t indexEnd)
        {
            gl.glDrawElementsBaseVertex(GL_TRIANGLES, static_cast<GLsizei>((indexEnd - indexBegin) / sizeof(uint16_t)),
                                        GL_UNSIGNED_SHORT, reinterpret_cast<const void *>(indexBegin),
                                        static_cast<GLint>(m_run.vertexBegin / sizeof(Vertex)));
        };
        if (m_run.twoPasses)
        {
            // As drawAlphaBatch: the solid texels of all of them, then the
            // others of the draws that have such, against that depth.
            const GLint alphaPass = uniform(*m_draw, "u_alphaPass");
            gl.glProgramUniform1i(m_draw->id, alphaPass, 1);
            draw(m_run.indexBegin, m_run.indexEnd);
            if (!m_run.second.empty())
            {
                const size_t bytes = m_run.second.size() * sizeof(uint16_t);
                bool recreated = false;
                size_t at = ringAlloc(m_indexRing, bytes, sizeof(uint16_t), 16u << 20, recreated);
                if (recreated)
                    bindRings();
                if (at != SIZE_MAX)
                    std::memcpy(m_indexRing.base + at, m_run.second.data(), bytes);
                setDepthMask(GL_FALSE);
                gl.glProgramUniform1i(m_draw->id, alphaPass, 2);
                if (at != SIZE_MAX)
                    draw(at, at + bytes);
                else
                    draw(m_run.indexBegin, m_run.indexEnd);
                setDepthMask(GL_TRUE);
            }
            gl.glProgramUniform1i(m_draw->id, alphaPass, 0);
        }
        else
            draw(m_run.indexBegin, m_run.indexEnd);
        m_framebufferWriteSinceBarrier = true;
        ++m_statDraws;
        gpuStat(g_gsGpuDraws, 1u);
        gpuStat(g_gsGpuDrawRows, static_cast<uint64_t>(std::max(0, m_batchY1 - m_batchY0 + 1)));
        g_gsGpuTargets.store(static_cast<uint64_t>(m_targets.size()), std::memory_order_relaxed);
        markDrawn(m_run.key.zmask == 0u);
    }


    // The pending vertices as a draw of their own.
    void Renderer::drawPart()
    {
        float minY = 0.0f, maxY = 0.0f, minX = 0.0f, maxX = 0.0f;
        // A screen-space overlay has no perspective, so its STQ q stays exactly 1:
        // measured on a gameplay capture, every HUD draw is q == 1.0 and every
        // world draw is 0.006..0.11. But a full-frame pass - the game's own blur
        // display blend, a display copy - is also q == 1, and those are the frame
        // itself, not an overlay. Width tells them apart: the frame is full width
        // and an overlay never is (the widest HUD draw measured is 557 of 640).
        bool overlay = true;
        {
            // x, y in the low two lanes (the z and colour bits above are ignored).
            __m128 low = _mm_set1_ps(1e30f), high = _mm_set1_ps(-1e30f);
            const auto bounds = [&](const VertexList &vertices)
            {
                for (const Vertex &v : vertices)
                {
                    const __m128 xy = _mm_castsi128_ps(_mm_loadl_epi64(reinterpret_cast<const __m128i *>(&v.x)));
                    low = _mm_min_ps(xy, low);
                    high = _mm_max_ps(xy, high);
                }
            };
            bounds(m_vertices);
            for (unsigned k = 0; k < m_layers; ++k)
                bounds(m_layerPart[k].vertices);
            float lowXy[4], highXy[4];
            _mm_storeu_ps(lowXy, low);
            _mm_storeu_ps(highXy, high);
            minX = lowXy[0];
            minY = lowXy[1];
            maxX = highXy[0];
            maxY = highXy[1];
            for (const Vertex &v : m_vertices) // the world's first vertex ends this
                if (!(std::fabs(v.q - 1.0f) < 1e-4f))
                {
                    overlay = false;
                    break;
                }
        }
        if (m_drawColor != nullptr && m_drawColor->width != 0 &&
            maxX - minX >= static_cast<float>(m_drawColor->width) * 0.95f)
            overlay = false;
        m_batchX0 = static_cast<int32_t>(std::floor(minX));
        m_batchX1 = static_cast<int32_t>(std::ceil(maxX)) - 1;
        // PS2X_GS_TRACE_FULLSCREEN: log every draw covering most of its target.
        // The motion-blur signature is a screen-sized quad; this says whether
        // one exists, what it samples, and how it blends.
        {
            static const bool s_traceFull = std::getenv("PS2X_GS_TRACE_FULLSCREEN") != nullptr;
            if (s_traceFull)
            {
                const Target *col = m_drawColor;
                const GSContext &c = m_keyState.context;
                const int32_t bw = col ? static_cast<int32_t>(col->width) : 0;
                const int32_t bh = col ? static_cast<int32_t>(col->height) : 0;
                const int32_t w = m_batchX1 - m_batchX0 + 1, h = m_batchY1 - m_batchY0 + 1;
                if (bw != 0 && w * 2 >= bw && h * 2 >= bh)
                    std::fprintf(stderr,
                                 "[gs:full] target=%dx%d %dx%d at (%d,%d) tme=%d abe=%d a=%d,%d,%d,%d date=%d fbp=%u fbw=%u "
                                 "tbp=%u tbw=%u tw=%u th=%u\n",
                                 bw, bh, w, h, m_batchX0, m_batchY0, m_keyState.prim.tme ? 1 : 0, m_keyState.prim.abe ? 1 : 0,
                                 static_cast<int>(c.alpha & 3u), static_cast<int>((c.alpha >> 2) & 3u),
                                 static_cast<int>((c.alpha >> 4) & 3u), static_cast<int>((c.alpha >> 6) & 3u),
                                 static_cast<int>((c.test >> 14) & 1u), c.frame.fbp, c.frame.fbw, c.tex0.tbp0, c.tex0.tbw, c.tex0.tw,
                                 c.tex0.th);
            }
        }
        // PS2X_GS_TRACE_DRAWS=<presentIndex>: log every draw of one presented
        // frame in order - index, target, texture, depth state, geometry bounds,
        // and the per-primitive perspective divisor and Z range. The last two are
        // the candidates for telling screen-space overlays (q == 1, constant Z)
        // from world geometry, which the blur and interpolation both need.
        // PS2X_FRAME_INTERP_TEST=1: make one synthesized frame and write it (and
        // the frame it came from) out as PGMs, so the warp can be checked by eye
        // from a capture, which has no game running to drive the host path.
        {
            static const bool s_interpTest = std::getenv("PS2X_FRAME_INTERP_TEST") != nullptr;
            static const uint64_t s_testFrame = []()
            {
                const char *env = std::getenv("PS2X_FRAME_INTERP_TEST_FRAME");
                return env ? std::strtoull(env, nullptr, 10) : 45ull;
            }();
            if (s_interpTest && m_presentIndex == s_testFrame && m_prevComposedTexture != 0)
            {
                const uint32_t w = m_prevComposedWidth, h = m_prevComposedHeight;
                std::vector<uint8_t> before(static_cast<size_t>(w) * h * 4u, 0u);
                GL &gl = m_context.gl;
                gl.glMemoryBarrier(GL_TEXTURE_UPDATE_BARRIER_BIT);
                gl.glPixelStorei(GL_PACK_ALIGNMENT, 4);
                gl.glGetTextureSubImage(m_prevComposedTexture, 0, 0, 0, 0, static_cast<GLsizei>(w),
                                        static_cast<GLsizei>(h), 1, GL_RGBA, GL_UNSIGNED_BYTE,
                                        static_cast<GLsizei>(before.size()), before.data());
                uint32_t sw = 0, sh = 0;
                static const float s_testPhase = []()
                {
                    const char *env = std::getenv("PS2X_FRAME_INTERP_PHASE");
                    return env ? static_cast<float>(std::atof(env)) : 0.5f;
                }();
                const GLuint synth = synthesizeHostFrame(s_testPhase, sw, sh);
                if (synth != 0)
                {
                    std::vector<uint8_t> after(static_cast<size_t>(sw) * sh * 4u, 0u);
                    gl.glGetTextureSubImage(synth, 0, 0, 0, 0, static_cast<GLsizei>(sw), static_cast<GLsizei>(sh), 1,
                                            GL_RGBA, GL_UNSIGNED_BYTE, static_cast<GLsizei>(after.size()), after.data());
                    if (const char *dir = std::getenv("PS2X_FRAME_INTERP_DUMP"))
                    {
                        char path[1024];
                        std::snprintf(path, sizeof(path), "%s_source.ppm", dir);
                        if (FILE *f = std::fopen(path, "wb"))
                        {
                            std::fprintf(f, "P6\n%u %u\n255\n", w, h);
                            for (size_t i = 0; i + 3u < before.size(); i += 4u)
                                std::fwrite(&before[i], 1, 3, f);
                            std::fclose(f);
                        }
                        std::snprintf(path, sizeof(path), "%s_synth.ppm", dir);
                        if (FILE *f = std::fopen(path, "wb"))
                        {
                            std::fprintf(f, "P6\n%u %u\n255\n", sw, sh);
                            for (size_t i = 0; i + 3u < after.size(); i += 4u)
                                std::fwrite(&after[i], 1, 3, f);
                            std::fclose(f);
                        }
                        std::cerr << "[gs] frame interp: wrote " << dir << "_source.ppm and " << dir
                                  << "_synth.ppm (" << sw << "x" << sh << ")" << std::endl;
                    }
                }
            }
        }
        {
            static const char *s_traceDraws = std::getenv("PS2X_GS_TRACE_DRAWS");
            if (s_traceDraws != nullptr && !m_vertices.empty() &&
                static_cast<uint64_t>(std::strtoull(s_traceDraws, nullptr, 10)) == m_presentIndex)
            {
                const Target *col = m_drawColor;
                const GSContext &c = m_keyState.context;
                float qmin = m_vertices[0].q, qmax = m_vertices[0].q;
                float zmin = m_vertices[0].z, zmax = m_vertices[0].z;
                float smin = m_vertices[0].s, smax = m_vertices[0].s;
                float tmin = m_vertices[0].t, tmax = m_vertices[0].t;
                for (const Vertex &v : m_vertices)
                {
                    qmin = std::min(qmin, v.q);
                    qmax = std::max(qmax, v.q);
                    zmin = std::min(zmin, v.z);
                    zmax = std::max(zmax, v.z);
                    smin = std::min(smin, v.s);
                    smax = std::max(smax, v.s);
                    tmin = std::min(tmin, v.t);
                    tmax = std::max(tmax, v.t);
                }
                // What the triangles cover, in GS pixels (outside the target too).
                double area = 0.0;
                const size_t corners = m_indices.empty() ? m_vertices.size() : m_indices.size();
                const auto corner = [&](size_t i) -> const Vertex & { return m_vertices[m_indices.empty() ? i : m_indices[i]]; };
                for (size_t i = 0; i + 2u < corners; i += 3u)
                {
                    const Vertex &v0 = corner(i), &v1 = corner(i + 1u), &v2 = corner(i + 2u);
                    area += 0.5 * std::fabs((v1.x - v0.x) * (v2.y - v0.y) - (v2.x - v0.x) * (v1.y - v0.y));
                }
                std::fprintf(stderr,
                             "[gs:draw] n=%llu target=%dx%d %dx%d at (%d,%d) ztst=%u zw=%u tme=%d abe=%d tbp=%u tw=%u "
                             "th=%u psm=%u fbp=%u q=%.4f..%.4f z=%.2f..%.2f st=(%.3f,%.3f)..(%.3f,%.3f) v=%zu rgba=%08x alpha=%llx "
                             "test=%llx fbmsk=%08x tfx=%u tcc=%u area=%.0f clamp=%llx linear=%d\n",
                             (unsigned long long)++m_frameDrawIndex, col ? static_cast<int>(col->width) : 0,
                             col ? static_cast<int>(col->height) : 0, m_batchX1 - m_batchX0 + 1,
                             m_batchY1 - m_batchY0 + 1, m_batchX0, m_batchY0, (c.test >> 17) & 3u, c.zbuf.zmask,
                             m_keyState.prim.tme ? 1 : 0, m_keyState.prim.abe ? 1 : 0, c.tex0.tbp0, c.tex0.tw, c.tex0.th,
                             c.tex0.psm, c.frame.fbp, static_cast<double>(qmin), static_cast<double>(qmax),
                             static_cast<double>(zmin), static_cast<double>(zmax), static_cast<double>(smin),
                             static_cast<double>(tmin), static_cast<double>(smax), static_cast<double>(tmax),
                             m_vertices.size(), static_cast<unsigned>(m_vertices[0].rgba), static_cast<unsigned long long>(c.alpha),
                             static_cast<unsigned long long>(c.test), static_cast<unsigned>(c.frame.fbmsk),
                             static_cast<unsigned>(c.tex0.tfx), static_cast<unsigned>(c.tex0.tcc), area,
                             static_cast<unsigned long long>(c.clamp), m_keyState.linearFilter ? 1 : 0);
            }
        }
        m_batchY0 = static_cast<int32_t>(std::floor(minY));
        m_batchY1 = lastRow(maxY);
        GL &gl = m_context.gl;
        m_inFlush = true;
        applyDrawState(m_key, m_keyState);
        m_inFlush = false;

        ScopeTimer timer{m_timeDraw};
        if (!m_vertices.empty())
        {
            uploadPart();
            gpuMark(GpuWork::Draw);
            // PS2X_GS_TRACE_DRAWS=<n>,time: the GPU time of each draw as well,
            // with the GPU idle before and after it (not with PS2X_GS_GPU_TIMERS).
            static const char *s_traced = std::getenv("PS2X_GS_TRACE_DRAWS");
            static const bool s_timed = s_traced != nullptr && std::strstr(s_traced, ",time") != nullptr;
            GLuint query = 0;
            if (s_timed && !m_gpuTimers && std::strtoull(s_traced, nullptr, 10) == m_presentIndex)
            {
                gl.glFinish();
                gl.glGenQueries(1, &query);
                gl.glBeginQuery(GL_TIME_ELAPSED, query);
            }
            drawAlphaBatch(m_firstVertex, m_vertices, m_indices);
            if (query != 0)
            {
                GLuint64 ns = 0;
                gl.glEndQuery(GL_TIME_ELAPSED);
                gl.glGetQueryObjectui64v(query, GL_QUERY_RESULT, &ns);
                m_gpuFreeQueries.push_back(query);
                std::fprintf(stderr, "[gs:drawtime] n=%llu us=%.1f\n", static_cast<unsigned long long>(m_frameDrawIndex),
                             static_cast<double>(ns) / 1000.0);
            }
        }
        if (m_layerVertices != 0u)
        {
            const GLint firstVertex = m_firstVertex;
            const size_t indexOffset = m_indexOffset;
            drawLayers(((m_keyState.context.test >> 14) & 1u) != 0u ||
                       (m_keyState.prim.abe && ((m_keyState.context.alpha >> 4) & 3u) == 1u));
            m_firstVertex = firstVertex; // the mask's draws below want the picture's own
            m_indexOffset = indexOffset;
        }
        // The in-between frame's copy of this batch, while the GL state is
        // still the draw's (the overlay mask passes below change the program,
        // colour mask and blending).
        static const bool s_noShadowDraw = std::getenv("PS2X_INTERP_GEOM_NOSHADOW") != nullptr; // test aid
        if (!m_shadowVertices.empty() && !s_noShadowDraw)
            drawShadowBatch();
        // The draw span stays open: the next draw adds to it, and any other
        // category (or the frame end) closes it.
        if (m_maskEnabled && m_drawColor != nullptr && !m_isGeomWorker && !m_vertices.empty())
        {
            // An overlay marks itself; a copy of another target carries that
            // target's overlays with it, which is how the mask reaches the
            // display the compose reads.
            if (overlay)
                drawOverlayMask(gl, *m_drawColor);
            else if (m_textureSourceTarget != nullptr)
                drawMaskCopy(gl, *m_drawColor, *m_textureSourceTarget);
        }
        m_framebufferWriteSinceBarrier = true;
        ++m_statDraws;
        gpuStat(g_gsGpuDraws, 1u);
        gpuStat(g_gsGpuDrawRows, static_cast<uint64_t>(std::max(0, m_batchY1 - m_batchY0 + 1)));
        g_gsGpuTargets.store(static_cast<uint64_t>(m_targets.size()), std::memory_order_relaxed);

        markDrawn(!m_keyState.context.zbuf.zmask);
    }

    // m_vertices and m_indices to where drawBatch takes them from.
    void Renderer::uploadPart()
    {
        GL &gl = m_context.gl;
        size_t bytes = m_vertices.size() * sizeof(Vertex);
        const size_t indexBytes = m_indices.size() * sizeof(uint16_t);
        size_t ringOffset = SIZE_MAX;
        if (m_streamRing)
        {
            bool recreated = false;
            ringOffset = ringAlloc(m_vertexRing, bytes + indexBytes, sizeof(Vertex), 64u << 20, recreated);
            if (ringOffset != SIZE_MAX)
            {
                if (recreated)
                    bindRings();
                std::memcpy(m_vertexRing.base + ringOffset, m_vertices.data(), bytes);
                m_indexOffset = ringOffset + bytes;
                if (indexBytes != 0u)
                    std::memcpy(m_vertexRing.base + m_indexOffset, m_indices.data(), indexBytes);
                m_firstVertex = static_cast<GLint>(ringOffset / sizeof(Vertex));
            }
            else
                m_streamRing = false; // could not map: the old path from here on
        }
        if (ringOffset == SIZE_MAX)
        {
            if (!m_indices.empty()) // this path has no index buffer
            {
                m_expanded.clear();
                m_expanded.reserve(m_indices.size());
                for (const uint16_t index : m_indices)
                    m_expanded.push_back(m_vertices[index]);
                m_vertices.swap(m_expanded);
                m_indices.clear();
                bytes = m_vertices.size() * sizeof(Vertex);
            }
            if (bytes > m_vboCapacity)
            {
                if (m_vbo)
                    gl.glDeleteBuffers(1, &m_vbo);
                m_vboCapacity = std::max<size_t>(bytes * 2u, 1u << 20);
                gl.glCreateBuffers(1, &m_vbo);
                gl.glNamedBufferStorage(m_vbo, static_cast<GLsizeiptr>(m_vboCapacity), nullptr, GL_DYNAMIC_STORAGE_BIT);
            }
            gl.glNamedBufferSubData(m_vbo, 0, static_cast<GLsizeiptr>(bytes), m_vertices.data());
            gl.glVertexArrayVertexBuffer(m_vao, 0, m_vbo, 0, sizeof(Vertex));
            m_firstVertex = 0;
        }
    }

    // The targets now hold data VRAM lacks in the drawn rows.
    void Renderer::markDrawn(bool depthWritten)
    {
        auto markDirty = [&](Target *target)
        {
            if (!target)
                return;
            target->drawSeq = ++m_drawSeq;
            target->layersStale = target->layersStale || m_layers == 0u;
            target->layersDrawn = m_layers;
            const uint32_t y0 = static_cast<uint32_t>(std::max(0, m_drawY0)), y1 = static_cast<uint32_t>(std::max(0, m_drawY1));
            if (y0 < target->dirtyY0 || y1 > target->dirtyY1)
            {
                uint32_t begin = 0, end = 0;
                target->dirtyY0 = std::min(target->dirtyY0, y0);
                target->dirtyY1 = std::max(target->dirtyY1, y1);
                rowsToBytes(*target, target->dirtyY0, target->dirtyY1, begin, end);
                touchTargetPages(begin, end);
            }
        };
        markDirty(m_drawColor);
        if (depthWritten)
            markDirty(m_drawDepth);
    }

    void Renderer::clearBatch()
    {
        m_vertices.clear();
        m_indices.clear();
        m_shadowVertices.clear();
        if (m_layerVertices != 0u)
        {
            for (LayerPart &part : m_layerPart)
            {
                part.vertices.clear();
                part.indices.clear();
            }
            m_layerVertices = 0u;
        }
    }

    void Renderer::drawBatch(GLsizei begin, GLsizei count)
    {
        GL &gl = m_context.gl;
        if (m_indices.empty())
            gl.glDrawArrays(GL_TRIANGLES, m_firstVertex + begin, count);
        else
            gl.glDrawElementsBaseVertex(GL_TRIANGLES, count, GL_UNSIGNED_SHORT,
                                        reinterpret_cast<const void *>(m_indexOffset + static_cast<size_t>(begin) * sizeof(uint16_t)),
                                        m_firstVertex);
    }

    void Renderer::indexedRoom(const GSDrawState &state, size_t count)
    {
        if (pendingVertices() + count <= 65536u)
            return;
        closePart();
        prepareSubmitKey(state, false);
    }

    void Renderer::indexInOrder(size_t first)
    {
        if (m_indices.empty())
            return;
        for (size_t i = first; i < m_vertices.size(); ++i)
            m_indices.push_back(static_cast<uint16_t>(i));
    }

    void Renderer::submit(const GSPrimitiveBatch &batch)
    {
        if (!m_gpu)
        {
            m_cpu->Submit(batch);
            return;
        }
        submitPrimitive(batch.state, batch.vertices.data(), batch.vertexCount, true);
    }

    void Renderer::submitPrimitive(const GSDrawState &state, const GSVertex *vertices, uint8_t vertexCount,
                                   bool stateChanged, const GSVertex *blended)
    {
        const Ps2SamplerPhase samplerPhase{"submit"};
        if (!m_gpu)
        {
            GSPrimitiveBatch batch;
            batch.state = state;
            batch.vertexCount = vertexCount;
            std::copy(vertices, vertices + std::min<uint8_t>(vertexCount, 3u), batch.vertices.begin());
            m_cpu->Submit(batch);
            return;
        }
        const GSContext &ctx = state.context;
        const GSPrimType type = state.prim.type;
        // Points and lines (LCS's falling rain is GS lines): drawn as thin
        // triangle pairs one GS pixel wide, through the triangle path, so they
        // get the same texturing, blending, fog and depth. A line's colour is
        // per vertex (Gouraud) or the last vertex's (flat), as the GS does.
        if (type == GS_PRIM_POINT || type == GS_PRIM_LINE || type == GS_PRIM_LINESTRIP)
        {
            GSDrawState tri = state;
            tri.prim.type = GS_PRIM_TRIANGLE;
            GSVertex q[4];
            if (type == GS_PRIM_POINT)
            {
                if (vertexCount < 1u)
                    return;
                for (int i = 0; i < 4; ++i)
                    q[i] = vertices[0];
                q[1].x += 1.0f;
                q[2].y += 1.0f;
                q[3].x += 1.0f;
                q[3].y += 1.0f;
            }
            else
            {
                if (vertexCount < 2u)
                    return;
                const GSVertex &a = vertices[0], &b = vertices[1];
                const float dx = b.x - a.x, dy = b.y - a.y;
                const float len = std::sqrt(dx * dx + dy * dy);
                // PS2X_GS_LINE_LOG=<n> (research): the first n long lines (>
                // 150 GS pixels), as the GS was given them.
                if (static const char *s_ll = std::getenv("PS2X_GS_LINE_LOG"); s_ll != nullptr &&
                    len > (std::getenv("PS2X_GS_LINE_MIN") ? float(std::atof(std::getenv("PS2X_GS_LINE_MIN"))) : 150.0f))
                {
                    static std::atomic<int> s_left{std::atoi(s_ll)};
                    if (s_left.fetch_sub(1) > 0)
                        std::fprintf(stderr,
                                     "[gsline] path %d type %d iip %d tme %d abe %d fge %d ctxt %d tbp %u | a %.1f,%.1f z %.0f rgba "
                                     "%u,%u,%u,%u q %.3f st %.3f,%.3f | b %.1f,%.1f z %.0f rgba %u,%u,%u,%u q %.3f st %.3f,%.3f "
                                     "| ofs %u,%u\n",
                                     g_gifCurrentPath, int(type), state.prim.iip, state.prim.tme, state.prim.abe, state.prim.fge, state.prim.ctxt,
                                     unsigned(ctx.tex0.tbp0), a.x, a.y, a.z, a.r, a.g, a.b, a.a, a.q, a.s, a.t, b.x, b.y, b.z,
                                     b.r, b.g, b.b, b.a, b.q, b.s, b.t, unsigned(ctx.xyoffset.ofx), unsigned(ctx.xyoffset.ofy));
                }
                if (!(len > 0.0f))
                    return;
                const float nx = -dy / len * 0.5f, ny = dx / len * 0.5f; // half a pixel each side
                q[0] = a;
                q[1] = a;
                q[2] = b;
                q[3] = b;
                q[0].x += nx;
                q[0].y += ny;
                q[1].x -= nx;
                q[1].y -= ny;
                q[2].x += nx;
                q[2].y += ny;
                q[3].x -= nx;
                q[3].y -= ny;
                if (!state.prim.iip)
                    q[0].r = q[1].r = b.r, q[0].g = q[1].g = b.g, q[0].b = q[1].b = b.b, q[0].a = q[1].a = b.a;
            }
            const GSVertex t0[3] = {q[0], q[1], q[2]};
            const GSVertex t1[3] = {q[1], q[3], q[2]};
            submitPrimitive(tri, t0, 3u, stateChanged);
            submitPrimitive(tri, t1, 3u, false);
            return;
        }
        const bool lockstep = blended != nullptr && !m_isGeomWorker && geomMode() == 1;
        if (!m_isGeomWorker && geomMode() == 2)
            geomRecordPrim(state, vertices, vertexCount, stateChanged);

        prepareSubmitKey(state, stateChanged);
        if (!m_indices.empty() || m_layers != 0u)
            indexedRoom(state, 6u);
        const LayerScope layer{*this, m_submitLayer};
        const size_t first = m_vertices.size();
        appendPrimitive(state, vertices, vertexCount);
        indexInOrder(first);
        if (lockstep)
            appendPrimitiveTo(state, blended, vertexCount, m_shadowVertices);
    }

    void Renderer::prepareSubmitKey(const GSDrawState &state, bool stateChanged)
    {
        if (stateChanged || !m_submitKeyValid || m_submitKeyClut != m_clutVersion || m_submitKeyScale != m_scale)
        {
            m_submitKey = buildDrawKey(state);
            m_submitKeyValid = true;
            m_submitKeyClut = m_clutVersion;
            m_submitKeyScale = m_scale;
            if (m_haveKey && !(m_submitKey == m_key))
                closePart();
        }
        // Unchanged since the last submit: the batch under way, if any, was started
        // with this same key.
        if (!m_haveKey)
        {
            m_key = m_submitKey;
            m_keyState = state;
            m_haveKey = true;
        }
    }

    void Renderer::submitPrimitives(const GSDrawState &state, const GSVertex *vertices, uint8_t perPrimitive, size_t count,
                                    bool stateChanged, unsigned layer)
    {
        if (count == 0u || layer > m_layers)
            return;
        m_submitLayer = layer;
        const GSPrimType type = state.prim.type;
        const bool triangles = type == GS_PRIM_TRIANGLE || type == GS_PRIM_TRISTRIP || type == GS_PRIM_TRIFAN;
        // Points and lines (converted per primitive), the CPU path and the
        // geometry-interpolation modes keep the one-at-a-time path.
        if (!m_gpu || m_isGeomWorker || geomMode() != 0 || !(triangles || type == GS_PRIM_SPRITE))
        {
            for (size_t i = 0; i < count; ++i)
                submitPrimitive(state, vertices + i * perPrimitive, perPrimitive, stateChanged && i == 0u);
            m_submitLayer = 0u;
            return;
        }
        m_submitLayer = 0u;
        const Ps2SamplerPhase samplerPhase{"submit"};
        // Nothing between these primitives can change the key: the batch is
        // flushed only on a key change, and the CLUT and scale only change
        // through other commands.
        prepareSubmitKey(state, stateChanged);
        if (!m_indices.empty() || m_layers != 0u)
            indexedRoom(state, count * 6u); // a run is far below 65536 / 6 primitives (kRunVertices)
        const LayerScope scope{*this, layer};
        const size_t first = m_vertices.size();
        if (triangles && perPrimitive >= 3u)
        {
            appendTriangles(state, vertices, perPrimitive, count, m_vertices);
            indexInOrder(first);
            return;
        }
        // Doubling: reserve() alone grows to the exact size, a copy per run.
        const size_t needed = m_vertices.size() + count * (type == GS_PRIM_SPRITE ? 6u : 3u);
        if (needed > m_vertices.capacity())
            m_vertices.reserve(std::max(needed, m_vertices.capacity() * 2u));
        for (size_t i = 0; i < count; ++i)
            appendPrimitiveTo(state, vertices + i * perPrimitive, perPrimitive, m_vertices);
        indexInOrder(first);
    }

    void Renderer::submitIndexed(const GSDrawState &state, const GSVertex *vertices, uint32_t vertexCount,
                                 const uint16_t *indices, uint32_t indexCount, bool stateChanged, unsigned layer)
    {
        if (layer > m_layers)
            return;
        m_submitLayer = layer;
        if (!m_gpu || m_isGeomWorker || geomMode() != 0)
        {
            GSVertex corners[3];
            for (uint32_t i = 0; i + 3u <= indexCount; i += 3u)
            {
                for (uint32_t corner = 0; corner < 3u; ++corner)
                    gsCopyVertex(corners[corner], vertices[indices[i + corner]]);
                submitPrimitive(state, corners, 3u, stateChanged && i == 0u);
            }
            m_submitLayer = 0u;
            return;
        }
        m_submitLayer = 0u;
        const Ps2SamplerPhase samplerPhase{"submit"};
        prepareSubmitKey(state, stateChanged);
        if (pendingVertices() + vertexCount > 65536u)
        {
            closePart();
            prepareSubmitKey(state, false);
        }
        const LayerScope scope{*this, layer};
        const size_t base = m_vertices.size();
        if (m_indices.empty())
            for (size_t i = 0; i < base; ++i) // sprites and such before it
                m_indices.push_back(static_cast<uint16_t>(i));
        appendCorners(state, vertices, vertexCount, m_vertices);
        const size_t first = m_indices.size();
        m_indices.resize(first + indexCount);
        uint16_t *to = m_indices.data() + first;
        for (uint32_t i = 0; i < indexCount; ++i)
            to[i] = static_cast<uint16_t>(indices[i] + base);
    }

    Renderer::DrawKey Renderer::buildDrawKey(const GSDrawState &state) const
    {
        const GSContext &ctx = state.context;
        DrawKey key{};
        key.frameBlock = ctx.frame.fbp * 32u;
        key.frameBw = ctx.frame.fbw;
        key.framePsm = ctx.frame.psm;
        key.fbmsk = ctx.frame.fbmsk;
        key.zBlock = ctx.zbuf.zbp * 32u;
        key.zPsm = ctx.zbuf.psm;
        key.zmask = ctx.zbuf.zmask;
        key.zte = static_cast<uint32_t>((ctx.test >> 16) & 1u);
        key.scissor[0] = ctx.scissor.x0;
        key.scissor[1] = ctx.scissor.y0;
        key.scissor[2] = ctx.scissor.x1;
        key.scissor[3] = ctx.scissor.y1;
        key.test = ctx.test;
        key.alpha = state.prim.abe ? ctx.alpha : 0u;
        key.fba = ctx.fba;
        key.tme = state.prim.tme;
        key.fge = state.prim.fge;
        key.abe = state.prim.abe;
        key.pabe = state.pabe;
        if (state.prim.tme)
        {
            key.clamp = ctx.clamp;
            key.tex1 = ctx.tex1;
            key.tbp0 = ctx.tex0.tbp0;
            key.tbw = ctx.tex0.tbw;
            key.tpsm = ctx.tex0.psm;
            key.tw = ctx.tex0.tw;
            key.th = ctx.tex0.th;
            key.tcc = ctx.tex0.tcc;
            key.tfx = ctx.tex0.tfx;
            if (isPalettized(ctx.tex0.psm))
            {
                key.cbp = ctx.tex0.cbp;
                key.cpsm = ctx.tex0.cpsm;
                key.csm = ctx.tex0.csm;
                key.csa = ctx.tex0.csa;
                key.clutVersion = m_clutVersion;
            }
            key.ta0 = state.texa.ta0;
            key.ta1 = state.texa.ta1;
            key.aem = state.texa.aem;
            key.linear = state.linearFilter;
        }
        if (state.prim.fge)
            key.fogColor = state.fogR | (state.fogG << 8) | (state.fogB << 16);
        // Diagnostic only (PS2X_GS_MERGE_TEST): build the key as if every
        // per-draw value could come from the per-draw parameter table, so only
        // framebuffer state, scissor and depth decide a batch. The picture is
        // wrong by design - the point is the draw count and GPU timers, which
        // say what a real per-draw-parameter renderer could save.
        static const int s_mergeTest = []()
        {
            const char *env = std::getenv("PS2X_GS_MERGE_TEST");
            return env ? std::atoi(env) : 0;
        }();
        if (s_mergeTest >= 1)
        {
            key.fbmsk = 0;
            key.zmask = 0;
            key.zte = 0;
            key.test = 0;
            key.alpha = 0;
            key.fba = 0;
            key.tme = 0;
            key.fge = 0;
            key.abe = 0;
            key.pabe = 0;
            key.tbp0 = 0;
            key.tbw = 0;
            key.tpsm = 0;
            key.tw = 0;
            key.th = 0;
            key.tcc = 0;
            key.tfx = 0;
            key.cbp = 0;
            key.cpsm = 0;
            key.csm = 0;
            key.csa = 0;
            key.clutVersion = 0;
            key.ta0 = 0;
            key.ta1 = 0;
            key.aem = 0;
            key.linear = 0;
            key.fogColor = 0;
            key.clamp = 0;
            key.tex1 = 0;
            if (s_mergeTest >= 2)
            {
                // Also merge across scissor and depth-target changes: those need
                // a shader-side scissor and a per-draw depth target to be real,
                // so this level is a pure upper bound.
                key.scissor[0] = key.scissor[1] = key.scissor[2] = key.scissor[3] = 0;
                key.zBlock = 0;
                key.zPsm = 0;
            }
        }
        return key;
    }

    void Renderer::appendPrimitive(const GSDrawState &state, const GSVertex *vertices, uint8_t vertexCount)
    {
        appendPrimitiveTo(state, vertices, vertexCount, m_vertices);
    }

    const float *Renderer::fogTable()
    {
        const float scale = g_gsFogScale.load(std::memory_order_relaxed), bias = g_gsFogBias.load(std::memory_order_relaxed);
        if (scale != m_fogTableScale || bias != m_fogTableBias)
        {
            for (uint32_t fog = 0; fog < 256u; ++fog)
                m_fogTable[fog] = gsVertexFog(fog);
            m_fogTableScale = scale;
            m_fogTableBias = bias;
        }
        return m_fogTable;
    }

    namespace
    {
        // appendPrimitiveTo's makeVertex, 16 bytes at a time.
        struct CornerWriter
        {
            __m128 offset;
            float texW, texH;
            const float *fogs;
            bool fst;

            template <typename Vertex>
            void write(Vertex &to, const GSVertex &v, uint32_t rgba) const
            {
                static_assert(sizeof(Vertex) == 32 && offsetof(Vertex, z) == 8 && offsetof(Vertex, rgba) == 12 &&
                              offsetof(Vertex, s) == 16 && offsetof(Vertex, fog) == 28);
                const __m128d z = _mm_min_sd(_mm_max_sd(_mm_load_sd(&v.z), _mm_setzero_pd()), _mm_set_sd(4294967295.0));
                const uint64_t zColor = static_cast<uint32_t>(_mm_cvtsi128_si32(_mm_castps_si128(_mm_cvtsd_ss(_mm_setzero_ps(), z)))) |
                                        (static_cast<uint64_t>(rgba) << 32);
                const __m128 xy = _mm_sub_ps(_mm_castsi128_ps(_mm_loadl_epi64(reinterpret_cast<const __m128i *>(&v.x))), offset);
                _mm_storeu_si128(reinterpret_cast<__m128i *>(&to.x),
                                 _mm_unpacklo_epi64(_mm_castps_si128(xy), _mm_cvtsi64_si128(static_cast<long long>(zColor))));
                const float fog = fogs[v.fog];
                if (fst)
                {
                    _mm_storeu_ps(&to.s, _mm_setr_ps((static_cast<float>(v.u) / 16.0f) / texW,
                                                     (static_cast<float>(v.v) / 16.0f) / texH, 1.0f, fog));
                }
                else
                {
                    const __m128 colorQst = _mm_loadu_ps(reinterpret_cast<const float *>(&v.r));
                    const __m128 qFog = _mm_shuffle_ps(colorQst, _mm_set_ss(fog), _MM_SHUFFLE(0, 0, 1, 1));
                    _mm_storeu_ps(&to.s, _mm_shuffle_ps(colorQst, qFog, _MM_SHUFFLE(2, 0, 3, 2)));
                }
            }
        };
        static_assert(offsetof(GSVertex, z) == 8 && offsetof(GSVertex, r) == 16 && offsetof(GSVertex, q) == 20 &&
                      offsetof(GSVertex, s) == 24 && offsetof(GSVertex, t) == 28);

        CornerWriter cornerWriter(const GSDrawState &state, uint32_t scale, const float *fogs)
        {
            const float halfPixel = 0.5f / static_cast<float>(scale); // see appendPrimitiveTo
            return {_mm_setr_ps(static_cast<float>(state.context.xyoffset.ofx) / 16.0f - halfPixel,
                                static_cast<float>(state.context.xyoffset.ofy) / 16.0f - halfPixel, 0.0f, 0.0f),
                    static_cast<float>(state.textureWidth), static_cast<float>(state.textureHeight), fogs, state.prim.fst};
        }
    }

    // appendPrimitiveTo for runs of triangles: the same values, into room made once.
    void Renderer::appendTriangles(const GSDrawState &state, const GSVertex *vertices, uint8_t perPrimitive, size_t count,
                                   VertexList &out)
    {
        const CornerWriter writer = cornerWriter(state, m_scale, fogTable());
        const bool gouraud = state.prim.iip;
        const size_t first = out.size();
        out.resize(first + count * 3u);
        Vertex *to = out.data() + first;
        for (size_t i = 0; i < count; ++i, vertices += perPrimitive)
            for (uint32_t corner = 0; corner < 3u; ++corner, ++to)
            {
                uint32_t rgba;
                std::memcpy(&rgba, gouraud ? &vertices[corner].r : &vertices[2].r, 4); // flat: the last vertex's colour
                writer.write(*to, vertices[corner], rgba);
            }
    }

    // Vertices that triangles share, each once (the bulk of every frame).
    void Renderer::appendCorners(const GSDrawState &state, const GSVertex *vertices, size_t count, VertexList &out)
    {
        const CornerWriter writer = cornerWriter(state, m_scale, fogTable());
        const size_t first = out.size();
        out.resize(first + count);
        Vertex *to = out.data() + first;
        for (size_t i = 0; i < count; ++i)
        {
            uint32_t rgba;
            std::memcpy(&rgba, &vertices[i].r, 4);
            writer.write(to[i], vertices[i], rgba);
        }
    }

    void Renderer::appendPrimitiveTo(const GSDrawState &state, const GSVertex *vertices, uint8_t vertexCount,
                                     VertexList &out)
    {
        const GSContext &ctx = state.context;
        const GSPrimType type = state.prim.type;

        // GS pixel centres are at integer coordinates, GL's at +0.5: shifting
        // vertices by half a pixel makes GL sample where the GS does (off by
        // half a pixel, every render-to-texture pass drifts the image).
        // Upscaled, the GS sample point of a pixel is its first sub-pixel's
        // centre: half a target pixel.
        const float halfPixel = 0.5f / static_cast<float>(m_scale);
        const float ofx = static_cast<float>(ctx.xyoffset.ofx) / 16.0f - halfPixel;
        const float ofy = static_cast<float>(ctx.xyoffset.ofy) / 16.0f - halfPixel;
        const float texW = static_cast<float>(state.textureWidth);
        const float texH = static_cast<float>(state.textureHeight);
        auto makeVertex = [&](const GSVertex &v, const GSVertex &colorSource) -> Vertex
        {
            Vertex out{};
            out.x = v.x - ofx;
            out.y = v.y - ofy;
            out.z = static_cast<float>(std::clamp(v.z, 0.0, 4294967295.0));
            out.rgba = colorSource.r | (colorSource.g << 8) | (colorSource.b << 16) | (static_cast<uint32_t>(colorSource.a) << 24);
            if (state.prim.fst)
            {
                out.s = (static_cast<float>(v.u) / 16.0f) / texW;
                out.t = (static_cast<float>(v.v) / 16.0f) / texH;
                out.q = 1.0f;
            }
            else
            {
                out.s = v.s;
                out.t = v.t;
                out.q = v.q;
            }
            out.fog = gsVertexFog(v.fog);
            return out;
        };

        if (type == GS_PRIM_SPRITE)
        {
            if (vertexCount < 2u)
                return;
            const GSVertex &v0 = vertices[0];
            const GSVertex &v1 = vertices[1];
            Vertex a = makeVertex(v0, v1);
            Vertex b = makeVertex(v1, v1);
            // Sprite corners: texel coordinates per corner (STQ divided per vertex).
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
            c.x = b.x; // (x1, y0)
            c.s = b.s;
            d.y = b.y; // (x0, y1)
            d.t = b.t;
            out.push_back(a);
            out.push_back(c);
            out.push_back(d);
            out.push_back(c);
            out.push_back(b);
            out.push_back(d);
            return;
        }

        if (vertexCount < 3u)
            return;
        // Flat shading uses the last vertex's colour.
        const GSVertex &flat = vertices[2];
        for (int i = 0; i < 3; ++i)
            out.push_back(makeVertex(vertices[i], state.prim.iip ? vertices[i] : flat));
    }

    // ------------------------------------------------------------- memory side

    void Renderer::readbackVram()
    {
        const Ps2SamplerPhase samplerPhase{"readbackVram"};
        syncOverlayHome(); // the CPU copy is about to be replaced by VRAM
        flushPendingUpload();
        vramBarrierBeforeRead(); // this reads VRAM
        if (!m_gpu || !m_vram)
            return;
        flushBatch();
        m_syncReason = "readback";
        resolveRange(0u, kLocalMemoryBytes);
        ++m_statReadbacks;
        gpuStat(g_gsGpuReadbacks, 1u);
        ScopeTimer timer{m_timeReadback};
        GL &gl = m_context.gl;
        gl.glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
        gl.glGetNamedBufferSubData(m_vramBuffer, 0, kLocalMemoryBytes, m_vram);
        std::fill(m_pageCpuStale.begin(), m_pageCpuStale.end(), uint8_t{0});
        std::fill(m_blockHashSeq.begin(), m_blockHashSeq.end(), uint64_t{0}); // the copy was replaced
    }

    void Renderer::uploadVram(uint32_t beginByte, uint32_t endByte)
    {
        if (!m_gpu || !m_vram || beginByte >= endByte)
            return;
        flushBatch();
        syncOverlayHome(); // the overlay would hide what this writes
        m_context.gl.glNamedBufferSubData(m_vramBuffer, beginByte, endByte - beginByte, m_vram + beginByte);
        vramWroteRange(beginByte, endByte);
        markPagesWritten(beginByte, endByte, false);
    }

    void Renderer::initialize(uint8_t *vram, uint32_t vramSize)
    {
        invalidateGlState(); // a fresh context has no state cached

        m_vram = vram;
        m_cpu->Initialize(vram, vramSize);
        std::fill(m_blockHashSeq.begin(), m_blockHashSeq.end(), uint64_t{0});
        std::fill(std::begin(m_ovlEntry), std::end(m_ovlEntry), 0u); // new contents: nothing overlaid
        m_ovlCount = 0u;
        listLazyBlocks(); // forgotten: all of it is sent below
        m_ovlDirty = true;
        if (m_gpu && m_vram)
            m_context.gl.glNamedBufferSubData(m_vramBuffer, 0, std::min(vramSize, kLocalMemoryBytes), m_vram);
    }

    void Renderer::reset()
    {
        invalidateGlState(); // a fresh context has no state cached

        flushBatch();
        m_cpu->Reset();
        forgetUploads();
        m_lastClutValid = false;
        resetClutPool();
        m_clutCbp[0] = m_clutCbp[1] = 0u;
        m_submitKeyValid = false;
        m_transferState = {};
        m_transferState.direction = 3u;
        m_cpuTransfer = false;
        if (m_gpu && m_vram)
        {
            for (auto &target : m_targets)
            {
                target->dirtyY0 = ~0u;
                target->dirtyY1 = 0;
            }
            uploadVram(0u, kLocalMemoryBytes);
        }
    }

    void Renderer::loadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
    {
        const Ps2SamplerPhase samplerPhase{"clut"};
        if (!m_gpu)
        {
            m_cpu->LoadClut(tex0, texclut);
            return;
        }
        if (!m_isGeomWorker && geomMode() == 2)
        {
            RecCmd c;
            c.type = RecClut;
            c.a = static_cast<uint32_t>(m_rec.cluts.size());
            m_rec.cluts.emplace_back(tex0, texclut);
            m_rec.cmds.push_back(c);
        }
        const bool fourBit = tex0.psm == PSM_T4 || tex0.psm == PSM_T4HL || tex0.psm == PSM_T4HH;
        const bool eightBit = tex0.psm == PSM_T8 || tex0.psm == PSM_T8H;
        bool load = fourBit || eightBit;
        if (load)
        {
            switch (tex0.cld)
            {
            case 1u:
                break;
            case 2u:
                m_clutCbp[0] = tex0.cbp;
                break;
            case 3u:
                m_clutCbp[1] = tex0.cbp;
                break;
            case 4u:
                load = m_clutCbp[0] != tex0.cbp;
                m_clutCbp[0] = tex0.cbp;
                break;
            case 5u:
                load = m_clutCbp[1] != tex0.cbp;
                m_clutCbp[1] = tex0.cbp;
                break;
            default:
                load = false;
                break;
            }
        }
        const bool sixteenBit = tex0.cpsm == PSM_CT16 || tex0.cpsm == PSM_CT16S;
        const bool thirtyTwoBit = tex0.cpsm == PSM_CT32 || tex0.cpsm == PSM_CT24;
        load = load && (sixteenBit || thirtyTwoBit);

        uint32_t begin = 0, end = 0;
        const uint32_t sourceWidth = tex0.csm == 0u ? 1u : std::max<uint32_t>(texclut.cbw, 1u);
        const uint32_t sourceRows = tex0.csm == 0u ? 16u : static_cast<uint32_t>(texclut.cov) + 1u;
        bufferRange(tex0.cbp, sourceWidth, sourceRows, tex0.cpsm, begin, end);

        // The same palette as the last load, from blocks nobody wrote since (see
        // m_lastClut). Block writes are only tracked while replacements are active.
        static const bool s_noClutSkip = std::getenv("PS2X_GS_NO_CLUT_SKIP") != nullptr;
        const ClutLoadKey key{tex0.cbp, tex0.cpsm, tex0.csm, tex0.csa, fourBit ? 1u : 0u,
                              tex0.csm == 0u ? 0u : texclut.cbw, tex0.csm == 0u ? 0u : texclut.cou,
                              tex0.csm == 0u ? 0u : texclut.cov};
        bool trackable = false;
        if (load && !s_noClutSkip && replacementsActive())
        {
            const uint32_t entries = fourBit ? 16u : 256u;
            if (tex0.csm == 0u)
                trackable = rectBlocks(tex0.cpsm, tex0.cbp, 1u, 0u, 0u, fourBit ? 8u : 16u, fourBit ? 2u : 16u, m_clutBlocks);
            else
                trackable = rectBlocks(tex0.cpsm, tex0.cbp, std::max<uint32_t>(texclut.cbw, 1u),
                                       static_cast<uint32_t>(texclut.cou) * 16u, texclut.cov, entries, 1u, m_clutBlocks);
        }
        const bool unchanged = trackable && m_lastClutValid && key == m_lastClut &&
                               maxBlockWriteSeq(m_clutBlocks) <= m_lastClutSeq && !dirtyTargetOverlaps(begin, end) &&
                               !runDraws(begin, end);
        if (replacementsActive())
        {
            // The palette hash reads the CPU CLUT, which follows the same loads.
            if (unchanged)
                m_cpu->ApplyClutRegisters(tex0);
            else
                m_cpu->LoadClut(tex0, texclut);
        }
        if (unchanged)
            ++m_statClutSkips;
        if (!load || unchanged)
            return;

        m_syncReason = "clut";
        if (dirtyTargetOverlaps(begin, end) || runDraws(begin, end))
            resolveRange(begin, end); // flushes the batch itself
        // Recorded after the resolve: a target resolved into the palette's blocks
        // above is part of what this load read.
        m_lastClut = key;
        m_lastClutValid = trackable;
        m_lastClutSeq = m_writeSeq;

        ++m_statClutLoads;
        GL &gl = m_context.gl;
        // The entries this load writes (as GSCpuBackend::LoadClutUnlocked and the
        // clut-load shader do).
        const uint32_t entryCount = fourBit ? 16u : 256u;
        const uint32_t destinationBase = (tex0.csa & (sixteenBit ? 0x1Fu : 0x0Fu)) << 4;
        const bool csm1Suffix = tex0.csm == 0u && !sixteenBit && !fourBit;
        const uint32_t firstEntry = csm1Suffix ? destinationBase : 0u;
        bool written[512] = {};
        for (uint32_t entry = firstEntry; entry < entryCount; ++entry)
        {
            const uint32_t destination = (csm1Suffix ? entry : destinationBase + entry) & (sixteenBit ? 0x1FFu : 0x0FFu);
            written[destination] = true;
            if (!sixteenBit)
                written[destination + 256u] = true;
        }
        // The palette pool (see m_clutSlots). From the CPU copy when it is current
        // there (the palette came by upload, as they nearly always do): a compute
        // dispatch between draws makes the GPU drain and switch modes, and LCS loads
        // hundreds of palettes a frame.
        static const bool s_computeOnly = std::getenv("PS2X_GS_GPU_COMPUTE_TRANSFERS") != nullptr;
        if (!s_computeOnly && replacementsActive() && cpuVramCurrent(begin, end))
        {
            const auto &table = m_cpu->clutTable(); // LoadClutUnlocked has just written it
            // m_clutUntrusted counts the untrusted entries: nearly always 0, and
            // then there is nothing to mark (this sweep ran for every palette).
            for (uint32_t i = 0; m_clutUntrusted != 0u && i < 512u; ++i)
                if (written[i] && !m_clutEntryTrusted[i])
                {
                    m_clutEntryTrusted[i] = 1u;
                    --m_clutUntrusted;
                }
            if (m_clutUntrusted == 0u)
            {
                // Every entry of the CPU table matches the GPU's: the palette is
                // known by its contents, and one already in the pool costs nothing.
                const uint64_t hash = XXH3_64bits(table.data(), sizeof(uint16_t) * 512u);
                const auto it = m_clutByHash.find(hash);
                if (it != m_clutByHash.end() &&
                    std::memcmp(&m_clutSlotData[it->second * 512u], table.data(), sizeof(uint16_t) * 512u) == 0)
                {
                    ++m_statClutPoolHits;
                    selectClutSlot(it->second);
                    return;
                }
                const uint32_t slot = allocClutSlot();
                std::memcpy(&m_clutSlotData[slot * 512u], table.data(), sizeof(uint16_t) * 512u);
                m_clutByHash[hash] = slot;
                m_clutSlotHash[slot] = hash;
                m_clutSlotKeyed[slot] = 1u;
                uint32_t values[512];
                for (uint32_t i = 0; i < 512u; ++i)
                    values[i] = table[i];
                bufferUpdateBarrier(m_clutShaderWriteSinceUpdate);
                gl.glNamedBufferSubData(m_clutBuffer, static_cast<GLintptr>(slot) * 2048, 2048, values);
                selectClutSlot(slot);
                return;
            }
            // Some entries came from a compute load the CPU table could not follow:
            // a slot of its own, the current palette with this load's entries.
            const uint32_t slot = allocClutSlot();
            bufferUpdateBarrier(m_clutShaderWriteSinceUpdate);
            gl.glCopyNamedBufferSubData(m_clutBuffer, m_clutBuffer, static_cast<GLintptr>(m_currentClutSlot) * 2048,
                                        static_cast<GLintptr>(slot) * 2048, 2048);
            for (uint32_t i = 0; i < 512u;)
            {
                if (!written[i])
                {
                    ++i;
                    continue;
                }
                uint32_t j = i;
                uint32_t values[512];
                while (j < 512u && written[j])
                {
                    values[j - i] = table[j];
                    ++j;
                }
                gl.glNamedBufferSubData(m_clutBuffer, static_cast<GLintptr>(slot) * 2048 + i * 4,
                                        static_cast<GLsizeiptr>((j - i) * 4u), values);
                i = j;
            }
            selectClutSlot(slot);
            return;
        }
        for (uint32_t i = 0; i < 512u; ++i)
            if (written[i] && m_clutEntryTrusted[i])
            {
                m_clutEntryTrusted[i] = 0u;
                ++m_clutUntrusted;
            }
        const uint32_t slot = allocClutSlot();
        bufferUpdateBarrier(m_clutShaderWriteSinceUpdate);
        gl.glCopyNamedBufferSubData(m_clutBuffer, m_clutBuffer, static_cast<GLintptr>(m_currentClutSlot) * 2048,
                                    static_cast<GLintptr>(slot) * 2048, 2048);
        m_clutShaderWriteSinceUpdate = true;
        // Draws already submitted may still read a reused slot: without this the
        // compute write can overtake their fragment shaders (write after read).
        gl.glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT);
        useProgram(m_clutLoad.id);
        setUniform4ui(m_clutLoad, uniform(m_clutLoad, "u_clut"), tex0.cpsm, tex0.cbp, tex0.csm, tex0.csa);
        setUniform4ui(m_clutLoad, uniform(m_clutLoad, "u_clut2"), texclut.cbw, texclut.cou, texclut.cov,
                               fourBit ? 1u : 0u);
        setUniform1ui(m_clutLoad, uniform(m_clutLoad, "u_clutBase"), slot * 512u);
        gpuMark(GpuWork::Transfer);
        gl.glDispatchCompute(1u, 1u, 1u);
        gpuEnd();
        gl.glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
        selectClutSlot(slot);
    }

    void Renderer::resetClutPool()
    {
        // Slot 0 holds the reset palette (all zero, as the CPU table after Reset).
        m_clutByHash.clear();
        std::fill(m_clutSlotKeyed.begin(), m_clutSlotKeyed.end(), uint8_t{0});
        std::fill(m_clutEntryTrusted.begin(), m_clutEntryTrusted.end(), uint8_t{1});
        m_clutUntrusted = 0u;
        m_clutNextSlot = 1u;
        m_currentClutSlot = 0u;
        ++m_clutSlotGeneration[0];
        m_clutVersion = (static_cast<uint64_t>(m_clutSlotGeneration[0]) << 13) | 1u;
    }

    uint32_t Renderer::allocClutSlot()
    {
        // Round robin over the pool; slot 0 is the reset palette and stays. A slot
        // reused while queued draws still read it is ordered by GL for buffer
        // updates; the compute path barriers above.
        const uint32_t slot = m_clutNextSlot;
        m_clutNextSlot = m_clutNextSlot + 1u < kClutSlots ? m_clutNextSlot + 1u : 1u;
        if (m_clutSlotKeyed[slot])
        {
            m_clutByHash.erase(m_clutSlotHash[slot]);
            m_clutSlotKeyed[slot] = 0u;
        }
        ++m_clutSlotGeneration[slot];
        return slot;
    }

    void Renderer::selectClutSlot(uint32_t slot)
    {
        const uint64_t version = (static_cast<uint64_t>(m_clutSlotGeneration[slot]) << 13) | (slot + 1u);
        if (version == m_clutVersion)
            return;
        closePart(); // queued draws read the current slot (DrawParams)
        m_currentClutSlot = slot;
        // Batch key and palette hash cache (hashClut): equal for equal palettes.
        m_clutVersion = version;
    }

    void Renderer::dispatchHostToLocal(const uint8_t *data, uint32_t pixels, uint32_t streamBytes)
    {
        syncOverlayHome();
        flushPendingUpload();
        GL &gl = m_context.gl;
        const size_t bytes = (streamBytes + 3u) & ~3u;
        size_t ringOffset = SIZE_MAX;
        if (m_streamRing)
        {
            bool recreated = false;
            ringOffset = ringAlloc(m_stagingRing, bytes, static_cast<size_t>(m_ssboAlign), 64u << 20, recreated);
            if (ringOffset != SIZE_MAX)
            {
                std::memcpy(m_stagingRing.base + ringOffset, data, streamBytes);
                if (bytes != streamBytes)
                    std::memset(m_stagingRing.base + ringOffset + streamBytes, 0, bytes - streamBytes);
                gl.glBindBufferRange(GL_SHADER_STORAGE_BUFFER, 3, m_stagingRing.buffer, static_cast<GLintptr>(ringOffset),
                                     static_cast<GLsizeiptr>(bytes));
            }
        }
        if (ringOffset == SIZE_MAX)
        {
            if (bytes > m_stagingCapacity)
            {
                if (m_stagingBuffer)
                    gl.glDeleteBuffers(1, &m_stagingBuffer);
                m_stagingCapacity = std::max<size_t>(bytes, 1u << 20);
                gl.glCreateBuffers(1, &m_stagingBuffer);
                gl.glNamedBufferStorage(m_stagingBuffer, static_cast<GLsizeiptr>(m_stagingCapacity), nullptr,
                                        GL_DYNAMIC_STORAGE_BIT);
            }
            gl.glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, m_stagingBuffer);
            if (streamBytes & 3u)
            {
                std::vector<uint8_t> padded(bytes, 0u);
                std::memcpy(padded.data(), data, streamBytes);
                gl.glNamedBufferSubData(m_stagingBuffer, 0, static_cast<GLsizeiptr>(bytes), padded.data());
            }
            else
            {
                gl.glNamedBufferSubData(m_stagingBuffer, 0, static_cast<GLsizeiptr>(bytes), data);
            }
        }
        const auto &buf = m_transfer.bitbltbuf;
        gl.glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); // earlier draws finish reading VRAM first
        useProgram(m_hostToLocal.id);
        setUniform4ui(m_hostToLocal, uniform(m_hostToLocal, "u_dest"), buf.dbp,
                               std::max<uint32_t>(buf.dbw, 1u), buf.dpsm, m_transfer.trxreg.rrw);
        setUniform4ui(m_hostToLocal, uniform(m_hostToLocal, "u_pos"), m_transfer.trxpos.dsax,
                               m_transfer.trxpos.dsay, m_transferState.copiedPixels, pixels);
        setUniform1ui(m_hostToLocal, uniform(m_hostToLocal, "u_bits"), bitsPerPixel(buf.dpsm));
        gpuMark(GpuWork::Transfer);
        gl.glDispatchCompute((pixels + 63u) / 64u, 1u, 1u);
        gpuEnd();
        gl.glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT);
    }

    void Renderer::dispatchLocalToLocal(const GSTransferCommand &command)
    {
        const Ps2SamplerPhase samplerPhase{"localToLocal"};
        syncOverlayHome();
        flushPendingUpload();
        const auto &buf = command.bitbltbuf;
        const uint32_t rrw = command.trxreg.rrw, rrh = command.trxreg.rrh;
        if (rrw == 0u || rrh == 0u)
            return;
        uint32_t srcBegin = 0, srcEnd = 0, dstBegin = 0, dstEnd = 0;
        bufferRange(buf.sbp, buf.sbw, command.trxpos.ssay + rrh, buf.spsm, srcBegin, srcEnd);
        bufferRange(buf.dbp, buf.dbw, command.trxpos.dsay + rrh, buf.dpsm, dstBegin, dstEnd);
        const bool overlap = srcBegin < dstEnd && dstBegin < srcEnd;
        GL &gl = m_context.gl;
        gl.glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); // earlier draws finish reading VRAM first
        useProgram(m_localToLocal.id);
        setUniform4ui(m_localToLocal, uniform(m_localToLocal, "u_source"), buf.sbp,
                               std::max<uint32_t>(buf.sbw, 1u), buf.spsm, command.trxpos.ssax);
        setUniform4ui(m_localToLocal, uniform(m_localToLocal, "u_dest"), buf.dbp,
                               std::max<uint32_t>(buf.dbw, 1u), buf.dpsm, command.trxpos.dsax);
        setUniform4ui(m_localToLocal, uniform(m_localToLocal, "u_rect"), rrw, rrh, command.trxpos.ssay,
                               command.trxpos.dsay);
        setUniform2ui(m_localToLocal, uniform(m_localToLocal, "u_mode"), command.trxpos.dir,
                               overlap ? 1u : 0u);
        gpuMark(GpuWork::Transfer);
        gl.glDispatchCompute(overlap ? 1u : (rrw * rrh + 63u) / 64u, 1u, 1u);
        gpuEnd();
        gl.glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT);
    }

    void Renderer::beginTransfer(const GSTransferCommand &command)
    {
        const Ps2SamplerPhase samplerPhase{"beginTransfer"};
        if (!m_gpu)
        {
            m_cpu->BeginTransfer(command);
            return;
        }
        if (!m_isGeomWorker && geomMode() == 2 && (command.direction == 0u || command.direction == 2u))
        {
            RecCmd c;
            c.type = RecTransfer;
            c.a = static_cast<uint32_t>(m_rec.transfers.size());
            m_rec.transfers.push_back(command);
            m_rec.cmds.push_back(c);
        }
        flushBatch();
        ++m_statTransfers;
        m_transfer = command;
        m_cpuTransfer = false;
        m_transferState = {};
        m_transferState.x = command.trxpos.dsax;
        m_transferState.y = command.trxpos.dsay;
        m_transferState.totalPixels = static_cast<uint32_t>(command.trxreg.rrw) * command.trxreg.rrh;
        m_transferState.direction = command.direction;
        const auto &buf = command.bitbltbuf;

        if (command.direction == 0u || command.direction == 2u)
        {
            // Partial writes must merge with drawn data.
            uint32_t begin = 0, end = 0;
            bufferRange(buf.dbp, buf.dbw, static_cast<uint32_t>(command.trxpos.dsay) + command.trxreg.rrh, buf.dpsm,
                        begin, end);
            m_syncReason = "transferDst";
            resolveRange(begin, end);
        }
        if (command.direction == 1u || command.direction == 2u)
        {
            uint32_t begin = 0, end = 0;
            bufferRange(buf.sbp, buf.sbw, static_cast<uint32_t>(command.trxpos.ssay) + command.trxreg.rrh, buf.spsm,
                        begin, end);
            m_syncReason = "transferSrc";
            resolveRange(begin, end);
        }

        if (replacementsActive() && (command.direction == 0u || command.direction == 2u))
            m_cpu->BeginTransfer(command); // keeps the CPU copy (texture hashing) in step
        if (command.direction == 1u)
        {
            // Local -> host: the CPU backend reads the refreshed local memory.
            readbackVram();
            m_cpu->BeginTransfer(command);
            m_cpuTransfer = true;
        }
        else if (command.direction == 2u)
        {
            dispatchLocalToLocal(command);
            m_vramShaderWriteSinceUpdate = true;
            uint32_t begin = 0, end = 0;
            bufferRange(buf.dbp, buf.dbw, static_cast<uint32_t>(command.trxpos.dsay) + command.trxreg.rrh, buf.dpsm,
                        begin, end);
            vramWroteRange(begin, end);
            markPagesWritten(begin, end, true); // the source may hold GPU-drawn data
            m_transferState.copiedPixels = m_transferState.totalPixels;
            m_transferState.direction = 3u;
        }
        else if (command.direction == 0u && (m_transferState.totalPixels == 0u || command.trxreg.rrw == 0u))
        {
            m_transferState.direction = 3u;
        }
    }

    namespace
    {
        // What is in the i-th block of an image that fills its blocks.
        uint64_t imageHash(uint64_t dataHash, const GSTransferCommand &transfer)
        {
            return XXH3_64bits_withSeed(&dataHash, sizeof(dataHash),
                                        (static_cast<uint64_t>(transfer.bitbltbuf.dpsm) << 32) | transfer.trxreg.rrw);
        }
        uint64_t imageBlockHash(uint64_t image, size_t i)
        {
            return (image ^ (i * 0x9E3779B97F4A7C15ull)) * 0xD6E8FEB86659FD93ull;
        }
    }

    void Renderer::touchTargetPages(uint32_t beginByte, uint32_t endByte)
    {
        for (uint32_t page = beginByte / kPageBytes; page < 512u && page * kPageBytes < endByte; ++page)
            m_targetPages[page] = 1u;
    }

    void Renderer::updateTargetPages()
    {
        std::memset(m_targetPages, 0, sizeof(m_targetPages));
        for (const auto &target : m_targets)
        {
            uint32_t y0 = 0, y1 = 0;
            for (uint32_t page = target->beginByte / kPageBytes; page * kPageBytes < target->endByte; ++page)
                if (bytesToRows(*target, page * kPageBytes, (page + 1u) * kPageBytes, y0, y1) &&
                    (y0 < target->staleY0 || y1 > target->staleY1))
                    m_targetPages[page] = 1u;
            if (target->gpuDirty())
            {
                uint32_t begin = 0, end = 0;
                rowsToBytes(*target, target->dirtyY0, target->dirtyY1, begin, end);
                touchTargetPages(begin, end);
            }
        }
    }

    void Renderer::forgetUploads()
    {
        m_lastUploads.clear();
        for (UploadPlace &place : m_uploadPlaces)
            place.hash = 0u;
    }

    Renderer::UploadPlace &Renderer::uploadPlace(const GSTransferCommand &command)
    {
        const GSBitBltBuf &buf = command.bitbltbuf;
        // DBP DBW DPSM and DSAX DSAY read together. Field by field, GCC kept the
        // bytes on the stack as bytes and read them back as eight, which waits
        // for every write before: 6% of the render thread.
        static_assert(offsetof(GSBitBltBuf, dbw) == offsetof(GSBitBltBuf, dbp) + 4u && offsetof(GSBitBltBuf, dpsm) == offsetof(GSBitBltBuf, dbp) + 5u &&
                      sizeof(GSBitBltBuf) >= offsetof(GSBitBltBuf, dbp) + 8u && offsetof(GSTrxPos, dsay) == offsetof(GSTrxPos, dsax) + 2u);
        uint64_t to;
        uint32_t corner;
        std::memcpy(&to, reinterpret_cast<const unsigned char *>(&buf) + offsetof(GSBitBltBuf, dbp), sizeof(to));
        std::memcpy(&corner, reinterpret_cast<const unsigned char *>(&command.trxpos) + offsetof(GSTrxPos, dsax), sizeof(corner));
        const uint64_t where = (to & 0x3FFFu) | (((to >> 32) & 0x3Fu) << 14) | (((to >> 40) & 0x3Fu) << 20) |
                               (static_cast<uint64_t>(corner & 0x7FFu) << 26) | (static_cast<uint64_t>((corner >> 16) & 0x7FFu) << 37);
        const uint32_t size = command.trxreg.rrw | (static_cast<uint32_t>(command.trxreg.rrh) << 16);
        if (m_uploadPlaces.empty())
            m_uploadPlaces.resize(kUploadPlaces);
        uint32_t slot = static_cast<uint32_t>(((where ^ (static_cast<uint64_t>(size) << 21)) * 0x9E3779B97F4A7C15ull) >> 51); // 13 bits
        for (;; slot = (slot + 1u) % kUploadPlaces)
        {
            UploadPlace &place = m_uploadPlaces[slot];
            if (place.where == where && place.size == size)
                return place;
            if (place.where == ~0ull)
                break;
        }
        if (m_uploadPlaceCount >= kUploadPlaces / 2u)
        {
            m_uploadPlaces.assign(kUploadPlaces, UploadPlace{});
            m_uploadPlaceCount = 0u;
            m_placeBlocks.clear();
            return uploadPlace(command);
        }
        ++m_uploadPlaceCount;
        UploadPlace &place = m_uploadPlaces[slot];
        place.where = where;
        place.size = size;
        const uint64_t bits = static_cast<uint64_t>(command.trxreg.rrw) * command.trxreg.rrh * bitsPerPixel(buf.dpsm);
        uint32_t begin = 0, end = 0;
        bufferRange(buf.dbp, buf.dbw, static_cast<uint32_t>(command.trxpos.dsay) + command.trxreg.rrh, buf.dpsm, begin, end);
        std::vector<uint32_t> blocks;
        if (bits == 0u || (bits & 7u) != 0u || bits / 8u > kLocalMemoryBytes || begin >= end ||
            !rectBlocks(buf.dpsm, buf.dbp, buf.dbw, command.trxpos.dsax, command.trxpos.dsay, command.trxreg.rrw,
                        command.trxreg.rrh, blocks))
            return place;
        place.bytes = static_cast<uint32_t>(bits / 8u);
        place.firstPage = static_cast<uint16_t>(begin / kPageBytes);
        place.lastPage = static_cast<uint16_t>(std::min<uint32_t>((end - 1u) / kPageBytes, 511u));
        place.fills = uploadFillsBlocks(command);
        place.firstBlock = static_cast<uint32_t>(m_placeBlocks.size());
        place.blockCount = static_cast<uint32_t>(blocks.size());
        for (const uint32_t block : blocks)
            m_placeBlocks.push_back(block & 16383u);
        return place;
    }

    // An image that comes whole, into memory that no render target cares about
    // and that both copies of VRAM hold: nearly all of LCS's. What beginTransfer
    // and uploadImage do for it, less what cannot matter then - and nothing at
    // all when it is there already, so that the draws before and after it can
    // stay one batch and the palette need not be read again.
    bool Renderer::transferWholeImage(const GSTransferCommand &command, const uint8_t *data, uint32_t sizeBytes, uint64_t hash)
    {
        if (!m_gpu || command.direction != 0u || hash == 0u || !m_vram || !replacementsActive() || !overlayEnabled())
            return false;
        // The diagnostics uploadImage knows, and the recording for the
        // in-between pictures (geomMode 2), which wants every upload.
        static const bool s_off = []()
        {
            const char *merge = std::getenv("PS2X_GS_MERGE_TEST");
            return std::getenv("PS2X_GS_GPU_COMPUTE_TRANSFERS") != nullptr ||
                   std::getenv("PS2X_GS_NO_REPEAT_SKIP") != nullptr || (merge && std::atoi(merge) >= 2);
        }();
        if (s_off || (!m_isGeomWorker && geomMode() == 2))
            return false;
        UploadPlace &place = uploadPlace(command);
        if (place.bytes == 0u || place.bytes != sizeBytes)
            return false;
        const auto clear = [&]()
        {
            for (uint32_t page = place.firstPage; page <= place.lastPage; ++page)
                if ((m_targetPages[page] | m_pageCpuStale[page]) != 0u)
                    return false;
            return true;
        };
        if (!clear())
            return false;
        const uint32_t *const blocks = m_placeBlocks.data() + place.firstBlock;
        uint64_t written = 0;
        for (uint32_t i = 0; i < place.blockCount; ++i)
            written = std::max(written, m_blockWriteSeq[blocks[i]]);
        if (place.hash == hash && written <= place.seq)
            ++m_statRepeatUploads;
        else
        {
            closePart(); // the draws so far read what was there
            if (runDraws(place.firstPage * kPageBytes, (place.lastPage + 1u) * kPageBytes))
                drawRun();
            if (!clear() || !m_cpu->WriteWholeImage(command, data, sizeBytes))
                return false;
            ++m_writeSeq;
            for (uint32_t page = place.firstPage; page <= place.lastPage; ++page)
                ++m_pageGeneration[page];
            const uint64_t image = place.fills ? imageHash(hash, command) : 0u;
            for (uint32_t i = 0; i < place.blockCount; ++i)
            {
                const uint32_t block = blocks[i];
                m_blockWriteSeq[block] = m_writeSeq;
                markLazyBlock(block);
                if (place.fills)
                {
                    m_blockHash[block] = imageBlockHash(image, i);
                    m_blockHashSeq[block] = m_writeSeq + 1u;
                }
            }
            m_lazyUpload = true;
            place.hash = hash;
            place.seq = m_writeSeq;
        }
        ++m_statTransfers;
        m_transfer = command;
        m_cpuTransfer = false;
        m_transferState = {};
        m_transferState.direction = 3u; // done
        return true;
    }

    void Renderer::transferImage(const GSTransferCommand &command, const uint8_t *data, uint32_t sizeBytes, uint64_t dataHash)
    {
        if (transferWholeImage(command, data, sizeBytes, dataHash))
            return;
        beginTransfer(command);
        uploadImage(data, sizeBytes, dataHash);
        // What a target had there is resolved and stale now: the next image
        // for the place need not come this way.
        updateTargetPages();
    }

    void Renderer::uploadImage(const uint8_t *data, uint32_t sizeBytes, uint64_t dataHash)
    {
        const Ps2SamplerPhase samplerPhase{"upload"};
        if (!m_gpu)
        {
            m_cpu->UploadImage(data, sizeBytes);
            return;
        }
        if (!data || sizeBytes == 0u || m_transferState.direction != 0u)
            return;
        if (!m_isGeomWorker && geomMode() == 2)
        {
            RecCmd c;
            c.type = RecUpload;
            c.a = static_cast<uint32_t>(m_rec.data.size());
            c.b = sizeBytes;
            m_rec.data.insert(m_rec.data.end(), data, data + sizeBytes);
            m_rec.cmds.push_back(c);
        }
        // Whole pixels only (a partial trailing pixel is dropped, as on the CPU path).
        const uint32_t bits = bitsPerPixel(m_transfer.bitbltbuf.dpsm);
        const uint32_t remaining = m_transferState.totalPixels - m_transferState.copiedPixels;
        uint32_t pixels = 0;
        if (bits == 4u)
            pixels = std::min<uint32_t>(remaining, sizeBytes * 2u);
        else
            pixels = std::min<uint32_t>(remaining, sizeBytes / (bits / 8u));
        if (pixels == 0u)
            return;
        const uint32_t streamBytes = bits == 4u ? (pixels + 1u) / 2u : pixels * (bits / 8u);
        // Diagnostic (PS2X_GS_MERGE_TEST=2): skip the ordering flush so draws can
        // merge across the upload, which is what a per-draw texture-parameter
        // renderer could do when the uploads land outside the pending draws'
        // textures. Wrong picture by design; only the draw count and GPU timers
        // are meaningful.
        static const int s_mergeTest = []()
        {
            const char *env = std::getenv("PS2X_GS_MERGE_TEST");
            return env ? std::atoi(env) : 0;
        }();
        if (s_mergeTest < 2)
            flushBatch();
        const auto &buf = m_transfer.bitbltbuf;
        uint32_t begin = 0, end = 0;
        bufferRange(buf.dbp, buf.dbw, static_cast<uint32_t>(m_transfer.trxpos.dsay) + m_transfer.trxreg.rrh, buf.dpsm,
                    begin, end);
        const bool mirrored = replacementsActive();
        static const bool s_computeOnly = std::getenv("PS2X_GS_GPU_COMPUTE_TRANSFERS") != nullptr;
        static const bool s_noRepeatSkip = std::getenv("PS2X_GS_NO_REPEAT_SKIP") != nullptr;
        // A whole image in this one piece, into memory both copies hold: it may be
        // a repeat of the last image sent there (see m_lastUploads).
        const bool wholeImage = !s_computeOnly && !s_noRepeatSkip && mirrored && m_transferState.copiedPixels == 0u &&
                                pixels == m_transferState.totalPixels && cpuVramCurrent(begin, end) &&
                                uploadBlocks(m_uploadBlocks);
        UploadKey key{};
        uint64_t hash = 0;
        if (wholeImage)
        {
            key = UploadKey{buf.dbp, buf.dbw, buf.dpsm, m_transfer.trxpos.dsax, m_transfer.trxpos.dsay,
                            m_transfer.trxreg.rrw, m_transfer.trxreg.rrh};
            hash = dataHash != 0u && streamBytes == sizeBytes ? dataHash : XXH3_64bits(data, streamBytes);
            const auto it = m_lastUploads.find(key);
            if (it != m_lastUploads.end() && it->second.hash == hash && maxBlockWriteSeq(m_uploadBlocks) <= it->second.seq)
            {
                // Already there. The rest is what the upload does besides writing.
                ++m_statRepeatUploads;
                m_cpu->CompleteUploadUnchanged();
                const uint64_t before = m_writeSeq;
                vramWroteRange(begin, end);
                const bool overwritten = maxBlockWriteSeq(m_uploadBlocks) > before; // a target resolved into it
                markPagesWritten(begin, end, false, false);
                // The same bytes again: a block hash taken since the last
                // write stays right (decodedTexture), though the stamp moves.
                m_hashKeep.clear();
                for (const uint32_t block : m_uploadBlocks)
                {
                    const uint32_t b = block & 16383u;
                    if (m_blockHashSeq[b] != 0u && m_blockWriteSeq[b] < m_blockHashSeq[b])
                        m_hashKeep.push_back(b);
                }
                stampBlocks(m_uploadBlocks);
                for (const uint32_t b : m_hashKeep)
                    m_blockHashSeq[b] = m_writeSeq + 1u;
                if (overwritten)
                    m_lastUploads.erase(key);
                else
                    m_lastUploads[key] = UploadRecord{hash, m_writeSeq};
                m_transferState.copiedPixels = m_transferState.totalPixels;
                m_transferState.direction = 3u;
                m_transferState.totalPixels = 0u;
                return;
            }
        }
        if (mirrored)
        {
            ScopeTimer timer{g_texreplMirrorSecs};
            m_cpu->UploadImage(data, sizeBytes);
            g_texreplMirrorBytes[m_transfer.bitbltbuf.dpsm & 0x3Fu] += streamBytes;
            if (m_transferState.copiedPixels == 0u && pixels == m_transferState.totalPixels)
                ++g_texreplMirrorWhole;
            else
            {
                ++g_texreplMirrorPieces;
                g_texreplPartialBytes[m_transfer.bitbltbuf.dpsm & 0x3Fu] += streamBytes;
            }
        }
        // From the CPU copy when it is current over the whole destination: a plain
        // buffer update instead of a compute dispatch (see loadClut).
        if (!s_computeOnly && mirrored && cpuVramCurrent(begin, end))
        {
            // Sent once the transfer is complete (or before anything else touches
            // VRAM on the GPU): a big image arrives in many chunks, and copying the
            // whole destination for each one made loading screens slower.
            // Only from the page row the image starts on: bufferRange covers the
            // buffer from its first row, and a small image low in a big buffer
            // would send all of it.
            const PageShape shape = pageShape(buf.dpsm);
            const uint32_t pagesWide = (std::max<uint32_t>(buf.dbw, 1u) * 64u + shape.width - 1u) / shape.width;
            const uint64_t rowsBegin = static_cast<uint64_t>(buf.dbp) * 256u +
                                       static_cast<uint64_t>(m_transfer.trxpos.dsay / shape.height) * pagesWide * kPageBytes;
            const uint32_t tightBegin = std::max<uint32_t>(
                begin, static_cast<uint32_t>(std::min<uint64_t>(rowsBegin, end)) & ~(kPageBytes - 1u));
            const uint32_t lastPage = std::min<uint32_t>((end - 1u) / kPageBytes, 511u);
            if (wholeImage && lazyUpload())
            {
                // Goes to the overlay if a draw reads it, VRAM gets it later.
            }
            else
            {
                syncOverlayHome(); // the overlay must not hide what this writes
                if (wholeImage)
                {
                    // Only the blocks the image wrote (m_uploadBlocks lists them).
                    for (const uint32_t block : m_uploadBlocks)
                        markPendingBlock(block);
                }
                else
                {
                    for (uint32_t block = tightBegin / 256u; block < (lastPage + 1u) * 32u; ++block)
                        markPendingBlock(block);
                }
                m_pendingUpload = true;
            }
        }
        else
        {
            dispatchHostToLocal(data, pixels, streamBytes);
            m_vramShaderWriteSinceUpdate = true;
        }
        const uint64_t before = m_writeSeq;
        vramWroteRange(begin, end);
        const bool overwritten = wholeImage && maxBlockWriteSeq(m_uploadBlocks) > before;
        markPagesWritten(begin, end, false, !wholeImage);
        if (wholeImage)
        {
            stampBlocks(m_uploadBlocks);
            if (overwritten)
                m_lastUploads.erase(key);
            else
            {
                if (uploadFillsBlocks(m_transfer))
                {
                    // Known without reading them back.
                    const uint64_t image = imageHash(hash, m_transfer);
                    for (size_t i = 0; i < m_uploadBlocks.size(); ++i)
                    {
                        const uint32_t block = m_uploadBlocks[i] & 16383u;
                        m_blockHash[block] = imageBlockHash(image, i);
                        m_blockHashSeq[block] = m_writeSeq + 1u;
                    }
                }
                if (m_lastUploads.size() >= 16384u)
                    m_lastUploads.clear();
                m_lastUploads[key] = UploadRecord{hash, m_writeSeq};
            }
        }

        m_transferState.copiedPixels += pixels;
        if (m_transferState.copiedPixels >= m_transferState.totalPixels)
        {
            m_transferState.direction = 3u;
            m_transferState.totalPixels = 0u;
        }
        else
        {
            const uint32_t rrw = m_transfer.trxreg.rrw;
            m_transferState.x = m_transfer.trxpos.dsax + (m_transferState.copiedPixels % rrw);
            m_transferState.y = m_transfer.trxpos.dsay + (m_transferState.copiedPixels / rrw);
        }
    }

    void Renderer::textureFlush()
    {
        if (!m_gpu)
            m_cpu->TextureFlush();
    }

    void Renderer::syncLocalMemory()
    {
        readbackVram();
    }

    // ------------------------------------------------------ texture replacement

    void Renderer::flushPendingUpload()
    {
        const Ps2SamplerPhase samplerPhase{"pendingUpload"};
        if (!m_pendingUpload)
            return;
        m_pendingUpload = false;
        bufferUpdateBarrier(m_vramShaderWriteSinceUpdate);
        // One update per run of consecutive written blocks.
        uint32_t runBegin = 0u, runEnd = 0u; // blocks [runBegin, runEnd)
        auto send = [&]()
        {
            if (runEnd != runBegin)
                m_context.gl.glNamedBufferSubData(m_vramBuffer, runBegin * 256u, (runEnd - runBegin) * 256u,
                                                  m_vram + runBegin * 256u);
        };
        for (uint32_t group = 0; group < 4u; ++group)
        {
            uint64_t words = m_pendingBlockWords[group];
            m_pendingBlockWords[group] = 0u;
            while (words != 0u)
            {
                const uint32_t wordIndex = group * 64u + static_cast<uint32_t>(std::countr_zero(words));
                words &= words - 1u;
                uint64_t bits = m_pendingBlocks[wordIndex];
                m_pendingBlocks[wordIndex] = 0u;
                while (bits != 0u)
                {
                    const uint32_t first = static_cast<uint32_t>(std::countr_zero(bits));
                    const uint64_t shifted = bits >> first;
                    const uint32_t length = static_cast<uint32_t>(std::countr_one(shifted));
                    const uint32_t begin = wordIndex * 64u + first;
                    if (begin != runEnd)
                    {
                        send();
                        runBegin = begin;
                    }
                    runEnd = begin + length;
                    bits = first + length >= 64u ? 0u : bits & ~((uint64_t{1} << (first + length)) - 1u);
                }
            }
        }
        send();
    }

    bool Renderer::cpuVramCurrent(uint32_t beginByte, uint32_t endByte) const
    {
        if (!m_vram || beginByte >= endByte)
            return false;
        const uint32_t first = beginByte / kPageBytes, last = std::min<uint32_t>((endByte - 1u) / kPageBytes, 511u);
        for (uint32_t page = first; page <= last; ++page)
            if (m_pageCpuStale[page])
                return false;
        return true;
    }

    bool Renderer::overlayEnabled() const
    {
        static const bool s_off = std::getenv("PS2X_GS_GPU_NO_OVERLAY") != nullptr;
        return !s_off && m_gpu && m_streamRing && !m_isGeomWorker && geomMode() == 0;
    }

    bool Renderer::lazyUpload()
    {
        if (!overlayEnabled())
            return false;
        for (const uint32_t block : m_uploadBlocks)
            markLazyBlock(block);
        m_lazyUpload = true;
        return true;
    }

    void Renderer::listLazyBlocks()
    {
        m_lazyList.clear();
        if (!m_lazyUpload)
            return;
        m_lazyUpload = false;
        for (uint32_t group = 0; group < 4u; ++group)
            for (uint64_t words = std::exchange(m_lazyBlockWords[group], 0u); words != 0u; words &= words - 1u)
            {
                const uint32_t word = group * 64u + static_cast<uint32_t>(std::countr_zero(words));
                for (uint64_t bits = std::exchange(m_lazyBlocks[word], 0u); bits != 0u; bits &= bits - 1u)
                    m_lazyList.push_back(word * 64u + static_cast<uint32_t>(std::countr_zero(bits)));
            }
    }

    // The next draw's shader reads local memory. Before its useProgram, which
    // sends what the overlay cannot take.
    void Renderer::lazyUploadNeeded()
    {
        if (!m_lazyUpload)
            return;
        listLazyBlocks();
        if (overlayUpload(m_lazyList))
            return;
        syncOverlayHome(); // the overlay must not hide what this writes
        for (const uint32_t block : m_lazyList)
            markPendingBlock(block);
        m_pendingUpload = true;
    }

    bool Renderer::overlayUpload(const std::vector<uint32_t> &blocks)
    {
        if (blocks.empty() || !overlayEnabled())
            return false;
        uint32_t lo = ~0u, hi = 0u;
        for (const uint32_t block : blocks)
        {
            lo = std::min(lo, block & 16383u);
            hi = std::max(hi, block & 16383u);
        }
        if (hi - lo >= kOverlayBlocks / 2u)
            return false; // a big image: the plain path
        const size_t bytes = blocks.size() * 256u;
        // Blocks still named must not be reached by the ring coming round again
        // (its fences only cover commands already submitted): send them home
        // well before a lap.
        if (m_ovlRing.buffer != 0 && m_ovlBytesSinceSync + bytes + kOverlayBlocks * 4u > m_ovlRing.size / 2u)
            syncOverlayHome();
        if (m_ovlCount != 0u && (lo < m_ovlBase || hi >= m_ovlBase + kOverlayBlocks))
            syncOverlayHome(); // outside the window: start a new one here
        if (m_ovlCount == 0u)
            m_ovlBase = std::min(lo & ~63u, 16384u - kOverlayBlocks);
        bool recreated = false;
        const size_t offset = ringAlloc(m_ovlRing, bytes, 256u, 32u << 20, recreated);
        if (offset == SIZE_MAX)
            return false;
        if (recreated)
        {
            // A new buffer holds none of the blocks named so far (in practice
            // only the first allocation): VRAM gets them from the CPU copy.
            m_ovlBound = 0;
            if (m_ovlCount != 0u)
            {
                syncOverlayHome();
                m_ovlBase = std::min(lo & ~63u, 16384u - kOverlayBlocks);
            }
        }
        const uint32_t firstUnit = static_cast<uint32_t>(offset / 256u);
        for (size_t i = 0; i < blocks.size(); ++i)
        {
            const uint32_t block = blocks[i] & 16383u;
            std::memcpy(m_ovlRing.base + offset + i * 256u, m_vram + static_cast<size_t>(block) * 256u, 256u);
            const uint32_t rel = block - m_ovlBase;
            m_ovlEntry[rel] = firstUnit + static_cast<uint32_t>(i) + 1u;
            m_ovlCount = std::max(m_ovlCount, rel + 1u);
        }
        m_ovlBytesSinceSync += bytes;
        m_ovlDirty = true;
        ++m_statOvlUploads;
        return true;
    }

    void Renderer::syncOverlayHome()
    {
        if (m_ovlCount == 0u && !m_lazyUpload)
            return;
        // The CPU copy holds the newest data of every named block: each came
        // from it, and nothing on the GPU wrote them since (that would have
        // come through here first).
        if (m_lazyUpload)
        {
            listLazyBlocks();
            for (const uint32_t block : m_lazyList)
                markPendingBlock(block);
        }
        for (uint32_t rel = 0; rel < m_ovlCount; ++rel)
            if (m_ovlEntry[rel] != 0u)
            {
                markPendingBlock(m_ovlBase + rel);
                m_ovlEntry[rel] = 0u;
            }
        m_ovlCount = 0u;
        m_ovlDirty = true;
        m_ovlBytesSinceSync = 0u;
        ++m_statOvlSyncs;
        m_pendingUpload = true;
        flushPendingUpload();
    }

    void Renderer::overlayParams(DrawParams &params)
    {
        if (m_ovlCount != 0u && m_ovlDirty)
        {
            const size_t bytes = static_cast<size_t>(m_ovlCount) * 4u;
            bool recreated = false;
            const size_t offset = ringAlloc(m_ovlRing, bytes, 256u, 32u << 20, recreated);
            if (offset == SIZE_MAX || recreated)
                syncOverlayHome(); // cannot name them: VRAM gets them now
            else
            {
                std::memcpy(m_ovlRing.base + offset, m_ovlEntry, bytes);
                m_ovlTableWord = static_cast<uint32_t>(offset / 4u);
                m_ovlBytesSinceSync += bytes;
                m_ovlDirty = false;
                ++m_statOvlSnapshots;
            }
        }
        if (m_ovlCount == 0u)
        {
            params.ovl[0] = params.ovl[1] = params.ovl[2] = params.ovl[3] = 0;
            return;
        }
        if (m_ovlBound != m_ovlRing.buffer)
        {
            m_context.gl.glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 4, m_ovlRing.buffer);
            m_ovlBound = m_ovlRing.buffer;
        }
        params.ovl[0] = static_cast<int32_t>(m_ovlTableWord);
        params.ovl[1] = static_cast<int32_t>(m_ovlBase);
        params.ovl[2] = static_cast<int32_t>(m_ovlCount);
        params.ovl[3] = 0;
    }

    void Renderer::bufferUpdateBarrier(bool &shaderWrite)
    {
        if (!shaderWrite)
            return;
        shaderWrite = false;
        m_context.gl.glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
    }

    void Renderer::markPagesWritten(uint32_t beginByte, uint32_t endByte, bool cpuStale, bool blocks)
    {
        if (!replacementsActive() || beginByte >= endByte)
            return;
        const uint32_t first = beginByte / kPageBytes, last = std::min<uint32_t>((endByte - 1u) / kPageBytes, 511u);
        // An upload makes the CPU copy current there again (a page only
        // partly rewritten hashes mixed data: a miss, never a wrong match).
        ++m_writeSeq;
        for (uint32_t page = first; page <= last; ++page)
        {
            ++m_pageGeneration[page];
            m_pageCpuStale[page] = cpuStale ? 1u : 0u;
        }
        if (blocks)
        {
            const uint32_t lastBlock = std::min<uint32_t>((endByte - 1u) / 256u, 16383u);
            for (uint32_t block = beginByte / 256u; block <= lastBlock; ++block)
                m_blockWriteSeq[block] = m_writeSeq;
        }
    }

    bool Renderer::uploadBlocks(std::vector<uint32_t> &out) const
    {
        const auto &buf = m_transfer.bitbltbuf;
        return rectBlocks(buf.dpsm, buf.dbp, buf.dbw, m_transfer.trxpos.dsax, m_transfer.trxpos.dsay,
                          m_transfer.trxreg.rrw, m_transfer.trxreg.rrh, out);
    }

    bool Renderer::uploadFillsBlocks(const GSTransferCommand &transfer)
    {
        uint32_t bw = 0, bh = 0;
        switch (transfer.bitbltbuf.dpsm & 0x3Fu)
        {
        case PSM_CT32: bw = 8u; bh = 8u; break;
        case PSM_CT16: case PSM_CT16S: bw = 16u; bh = 8u; break;
        case PSM_T8: bw = 16u; bh = 16u; break;
        case PSM_T4: bw = 32u; bh = 16u; break;
        default: return false; // some write only part of each word
        }
        return transfer.trxpos.dsax % bw == 0u && transfer.trxreg.rrw % bw == 0u && transfer.trxpos.dsay % bh == 0u &&
               transfer.trxreg.rrh % bh == 0u;
    }

    bool Renderer::rectBlocks(uint8_t psm, uint32_t bp, uint32_t bufferWidth, uint32_t x0, uint32_t y0, uint32_t w,
                              uint32_t h, std::vector<uint32_t> &out)
    {
        uint32_t bw = 0, bh = 0;
        switch (psm & 0x3Fu)
        {
        case PSM_CT32: case PSM_CT24: case 0x30u: case 0x31u: case 0x1Bu: case 0x24u: case 0x2Cu:
            bw = 8u; bh = 8u; break; // the 32-bit layout (Z32/Z24, T8H/T4HL/T4HH)
        case PSM_CT16: case PSM_CT16S: case 0x32u: case 0x3Au:
            bw = 16u; bh = 8u; break;
        case 0x13u: bw = 16u; bh = 16u; break; // T8
        case 0x14u: bw = 32u; bh = 16u; break; // T4
        default: return false;
        }
        const uint32_t x1 = x0 + w, y1 = y0 + h;
        out.clear();
        for (uint32_t y = y0 - y0 % bh; y < y1; y += bh)
            for (uint32_t x = x0 - x0 % bw; x < x1; x += bw)
                out.push_back(GSMem::PixelByteAddress(psm, bp, bufferWidth, x, y) >> 8);
        return !out.empty();
    }

    bool Renderer::dirtyTargetOverlaps(uint32_t beginByte, uint32_t endByte)
    {
        for (auto &target : m_targets)
        {
            if (!target->gpuDirty())
                continue;
            uint32_t begin = 0, end = 0;
            rowsToBytes(*target, target->dirtyY0, target->dirtyY1, begin, end);
            if (begin < endByte && beginByte < end)
                return true;
        }
        return false;
    }

    uint64_t Renderer::maxBlockWriteSeq(const std::vector<uint32_t> &blocks) const
    {
        uint64_t seq = 0;
        for (const uint32_t block : blocks)
            seq = std::max(seq, m_blockWriteSeq[block & 16383u]);
        return seq;
    }

    void Renderer::stampBlocks(const std::vector<uint32_t> &blocks)
    {
        for (const uint32_t block : blocks)
            m_blockWriteSeq[block & 16383u] = m_writeSeq;
    }

    void Renderer::updateReplacements()
    {
        const uint64_t version = gsrepl::currentVersion();
        if (version == m_replVersion)
            return;
        m_replVersion = version;
        if (!m_gpu)
            return; // the CPU rasterizer has no packs, and there are no GL functions
        flushBatch(); // it may use what goes now
        const bool wasActive = replacementsActive();
        m_replIndex = gsrepl::current();
        {
            std::lock_guard lock(m_replMutex);
            m_replRequests.clear();
            m_replPreload.clear();
            m_replPreloadBytes = 0;
            m_replResults.clear();
            m_replResultCount.store(0u, std::memory_order_relaxed);
        }
        m_replPendingUploads.clear();
        // Keep the uploads whose file is unchanged: rewriting the prompt art
        // must not reload the (possibly huge) texture pack with it.
        for (auto it = m_replacements.begin(); it != m_replacements.end();)
        {
            bool keep = false;
            if (m_replIndex)
            {
                const auto file = m_replIndex->files.find(it->first);
                keep = file != m_replIndex->files.end() && it->second.picture &&
                       file->second.stamp == it->second.stamp;
            }
            if (keep)
            {
                ++it;
                continue;
            }
            if (it->second.picture)
                removePackPicture(it->second.picture);
            it = m_replacements.erase(it);
        }
        m_textureHashes.clear();
        m_clutHashKey = ~0ull;
        m_replBits.clear();
        m_packExpected.clear();
        // Runs of a pack's pictures. The prompt art alone is not worth a longer
        // shader. PS2X_GS_MERGE_PACK=<n>: arrays a run can have (0: every
        // picture a draw of its own).
        static const uint32_t s_units = []()
        {
            const char *env = std::getenv("PS2X_GS_MERGE_PACK");
            return env == nullptr ? kPackUnits : static_cast<uint32_t>(std::clamp<int>(std::atoi(env), 0, kPackUnits));
        }();
        uint32_t packUnits = 0u;
        if (m_texelBuffer != 0 && m_replIndex &&
            std::any_of(m_replIndex->files.begin(), m_replIndex->files.end(), [](const auto &file) { return !file.second.inlineLoad; }))
        {
            GLint units = 0;
            m_context.gl.glGetIntegerv(GL_MAX_TEXTURE_IMAGE_UNITS, &units);
            packUnits = std::min(s_units, static_cast<uint32_t>(std::max<GLint>(units, kPackFirstUnit)) - kPackFirstUnit);
        }
        if (packUnits != m_packUnitCount)
            buildDrawProgram(packUnits);
        if (m_replIndex)
        {
            m_replBits.reserve(m_replIndex->files.size());
            for (const auto &file : m_replIndex->files)
                m_replBits.push_back(file.first.bits);
            std::sort(m_replBits.begin(), m_replBits.end());
            m_replBits.erase(std::unique(m_replBits.begin(), m_replBits.end()), m_replBits.end());
        }
        if (!replacementsActive())
        {
            stopReplacementWorker();
            return;
        }
        std::cerr << "[gs:gpu] texture replacement: " << m_replIndex->files.size() << " textures" << std::endl;
        if (!wasActive)
        {
            // The CPU copy of local memory becomes the hashing source: bring
            // it up to date; uploads keep it so from here on.
            readbackVram();
            std::fill(m_pageGeneration.begin(), m_pageGeneration.end(), 0u);
            forgetUploads(); // page writes were not tracked while inactive
        }
        if (!m_replThread.joinable())
        {
            m_replStop = false;
            m_replThread = std::thread(
                [this]()
                {
                    ThreadNaming::SetCurrentThreadName("TexRepl");
                    replacementWorker();
                });
        }
        startReplacementPreload();
    }

    void Renderer::startReplacementPreload()
    {
        // PS2X_TEXREPL_PRELOAD_MB=<n>: the most pack data to preload (0: off).
        // Default: a quarter of the GPU's memory where the driver says
        // (NVX_gpu_memory_info, ATI_meminfo), else 1 GiB. Files past the limit
        // load when first drawn, as before.
        static const long long s_envMb = []()
        {
            const char *env = std::getenv("PS2X_TEXREPL_PRELOAD_MB");
            return env ? std::strtoll(env, nullptr, 10) : -1ll;
        }();
        if (replacementsInOrder())
            return;
        GL &gl = m_context.gl;
        uint64_t limit = 1024ull << 20;
        if (s_envMb >= 0)
            limit = static_cast<uint64_t>(s_envMb) << 20;
        else
        {
            while (gl.glGetError() != GL_NO_ERROR)
            {
            }
            GLint kb[4] = {};
            gl.glGetIntegerv(0x9048 /* GL_GPU_MEMORY_INFO_TOTAL_AVAILABLE_MEMORY_NVX */, kb);
            if (gl.glGetError() != GL_NO_ERROR || kb[0] <= 0)
            {
                kb[0] = 0;
                gl.glGetIntegerv(0x87FC /* GL_TEXTURE_FREE_MEMORY_ATI */, kb);
                if (gl.glGetError() != GL_NO_ERROR)
                    kb[0] = 0;
            }
            if (kb[0] > 0)
                limit = std::min<uint64_t>(limit, static_cast<uint64_t>(kb[0]) * 1024ull / 4u);
        }
        if (limit == 0u || !m_replIndex)
            return;
        uint64_t queued = 0, files = 0, skipped = 0;
        std::deque<std::pair<gsrepl::Key, std::string>> preload;
        for (const auto &[key, entry] : m_replIndex->files)
        {
            if (entry.inlineLoad)
                continue; // the prompt art loads inline anyway
            Replacement &replacement = m_replacements[key];
            if (replacement.requested || replacement.picture)
                continue;
            std::error_code ec;
            const uint64_t bytes = std::filesystem::file_size(entry.path, ec);
            if (ec || queued + bytes > limit)
            {
                ++skipped;
                continue;
            }
            queued += bytes;
            ++files;
            ++m_packExpected[bytes];
            replacement.requested = true;
            replacement.preload = true;
            replacement.stamp = entry.stamp;
            preload.emplace_back(key, entry.path);
        }
        if (preload.empty())
            return;
        {
            std::lock_guard lock(m_replMutex);
            for (auto &item : preload)
                m_replPreload.push_back(std::move(item));
        }
        m_replCv.notify_one();
        std::cerr << "[gs:gpu] texture pack preload: " << files << " files, " << (queued >> 20) << " MiB"
                  << (skipped ? " (" + std::to_string(skipped) + " left to load when drawn)" : std::string()) << std::endl;
    }

    // Room for `layers` pictures, keeping those there are.
    bool Renderer::resizePackArray(PackArray &array, uint32_t layers)
    {
        GL &gl = m_context.gl;
        while (gl.glGetError() != GL_NO_ERROR)
        {
        }
        GLuint texture = 0;
        gl.glCreateTextures(GL_TEXTURE_2D_ARRAY, 1, &texture);
        gl.glTextureStorage3D(texture, static_cast<GLsizei>(array.levels), array.format, static_cast<GLsizei>(array.width),
                              static_cast<GLsizei>(array.height), static_cast<GLsizei>(layers));
        if (gl.glGetError() != GL_NO_ERROR)
        {
            std::cerr << "[gs:gpu] no room for " << layers << " pack pictures of " << array.width << "x" << array.height << std::endl;
            gl.glDeleteTextures(1, &texture);
            return false;
        }
        gl.glTextureParameteri(texture, GL_TEXTURE_MAX_LEVEL, static_cast<GLint>(array.levels) - 1);
        if (array.texture != 0)
        {
            for (uint32_t level = 0; level < array.levels; ++level)
                gl.glCopyImageSubData(array.texture, GL_TEXTURE_2D_ARRAY, static_cast<GLint>(level), 0, 0, 0, texture,
                                      GL_TEXTURE_2D_ARRAY, static_cast<GLint>(level), 0, 0, 0,
                                      static_cast<GLsizei>(std::max(1u, array.width >> level)),
                                      static_cast<GLsizei>(std::max(1u, array.height >> level)), static_cast<GLsizei>(array.used));
            forgetPackTexture(array.texture);
        }
        array.texture = texture;
        array.layers = layers;
        return true;
    }

    // Deletes it; its name may come back for another one.
    void Renderer::forgetPackTexture(GLuint texture)
    {
        if (m_glState.replacement == texture)
            m_glState.replacement = ~0u;
        for (PackUnit &unit : m_packUnits)
            if (unit.texture == texture)
                unit.texture = ~0u;
        m_context.gl.glDeleteTextures(1, &texture);
    }

    Renderer::PackPicture Renderer::addPackPicture(const gsrepl::Image &image)
    {
        const auto &top = image.levels[0];
        const uint32_t levels = static_cast<uint32_t>(image.levels.size());
        size_t bytes = 0;
        for (const auto &l : image.levels)
            bytes += l.data.size();
        // The files of its size still to come, which are of its shape (a DDS
        // file: 128 bytes and the levels, or 148).
        uint32_t expected = 0;
        for (const uint32_t header : {128u, 148u})
            if (const auto it = m_packExpected.find(bytes + header); it != m_packExpected.end() && it->second != 0u)
                expected += it->second--;
        constexpr size_t kArrayBytes = 512u << 20;
        const uint32_t limit = std::clamp<uint32_t>(static_cast<uint32_t>(kArrayBytes / std::max<size_t>(bytes, 1u)), 1u, m_packMaxLayers);
        const auto fits = [&](const PackArray &array)
        {
            return array.texture != 0 && array.format == image.glFormat && array.width == top.width && array.height == top.height &&
                   array.levels == levels;
        };
        PackArray *to = nullptr;
        for (PackArray &array : m_packArrays)
            if (fits(array) && (!array.free.empty() || array.used < array.layers))
                to = &array;
        for (size_t i = 0; i < m_packArrays.size() && to == nullptr; ++i)
            if (PackArray &array = m_packArrays[i]; fits(array) && array.layers < limit &&
                                                    resizePackArray(array, std::min(limit, array.layers + std::max(array.layers, expected))))
                to = &array;
        if (to == nullptr)
        {
            PackArray array;
            array.format = image.glFormat;
            array.width = top.width;
            array.height = top.height;
            array.levels = levels;
            if (!resizePackArray(array, std::clamp(expected, std::min(limit, bytes < (1u << 20) ? 4u : 1u), limit)))
                return {};
            size_t at = 0;
            while (at < m_packArrays.size() && m_packArrays[at].texture != 0)
                ++at;
            if (at == m_packArrays.size())
                m_packArrays.emplace_back();
            m_packArrays[at] = std::move(array);
            to = &m_packArrays[at];
        }
        PackPicture picture;
        picture.array = static_cast<uint16_t>(to - m_packArrays.data() + 1);
        if (to->used < to->layers)
            picture.layer = static_cast<uint16_t>(to->used++);
        else
        {
            picture.layer = to->free.back();
            to->free.pop_back();
        }
        picture.alphaLow = image.alphaLow;
        picture.alphaHigh = image.alphaHigh;
        GL &gl = m_context.gl;
        for (uint32_t level = 0; level < levels; ++level)
        {
            const auto &l = image.levels[level];
            if (image.compressed)
                gl.glCompressedTextureSubImage3D(to->texture, static_cast<GLint>(level), 0, 0, picture.layer,
                                                 static_cast<GLsizei>(l.width), static_cast<GLsizei>(l.height), 1, image.glFormat,
                                                 static_cast<GLsizei>(l.data.size()), l.data.data());
            else
                gl.glTextureSubImage3D(to->texture, static_cast<GLint>(level), 0, 0, picture.layer, static_cast<GLsizei>(l.width),
                                       static_cast<GLsizei>(l.height), 1, GL_RGBA, GL_UNSIGNED_BYTE, l.data.data());
        }
        m_replUploadedThisFrame += bytes;
        return picture;
    }

    void Renderer::removePackPicture(const PackPicture &picture)
    {
        PackArray &array = m_packArrays[picture.array - 1u];
        array.free.push_back(picture.layer);
        if (array.free.size() < array.used)
            return;
        forgetPackTexture(array.texture);
        array = PackArray{};
        for (PackUnit &unit : m_packUnits)
            if (unit.array == picture.array)
                unit = PackUnit{0u, 0u, 0u, unit.texture, unit.boundSampler};
    }

    bool Renderer::uploadReplacement(const gsrepl::Key &key, const gsrepl::Image &image)
    {
        auto it = m_replacements.find(key);
        if (it == m_replacements.end() || image.levels.empty())
            return false;
        it->second.picture = addPackPicture(image);
        if (!it->second.picture)
            return false;
        ++m_statReplLoaded;
        return true;
    }

    void Renderer::stopReplacementWorker()
    {
        if (!m_replThread.joinable())
            return;
        {
            std::lock_guard lock(m_replMutex);
            m_replStop = true;
        }
        m_replCv.notify_all();
        m_replThread.join();
    }

    void Renderer::replacementWorker()
    {
        for (;;)
        {
            // Loaded by the preload but not uploaded yet: past this the preload
            // waits (the uploads drain within the per-frame budget).
            constexpr size_t kPreloadAhead = 64u << 20;
            std::pair<gsrepl::Key, std::string> request;
            bool preload = false;
            {
                std::unique_lock lock(m_replMutex);
                for (;;)
                {
                    if (m_replStop)
                        return;
                    if (!m_replRequests.empty())
                        break;
                    if (!m_replPreload.empty() && m_replPreloadBytes < kPreloadAhead)
                    {
                        preload = true;
                        break;
                    }
                    if (m_replPreload.empty())
                        m_replCv.wait(lock);
                    else
                        m_replCv.wait_for(lock, std::chrono::milliseconds(5));
                }
                auto &queue = preload ? m_replPreload : m_replRequests;
                request = std::move(queue.front());
                queue.pop_front();
            }
            auto image = std::make_unique<gsrepl::Image>();
            std::string error;
            if (!gsrepl::loadImage(request.second, *image, error))
            {
                std::cerr << "[gs:gpu] replacement " << request.second << ": " << error << std::endl;
                image.reset();
            }
            else
                gsrepl::measureAlpha(*image);
            std::lock_guard lock(m_replMutex);
            if (preload && image)
                for (const auto &l : image->levels)
                    m_replPreloadBytes += l.data.size();
            m_replResults.emplace_back(request.first, std::move(image));
            m_replResultCount.fetch_add(1u, std::memory_order_release);
        }
    }

    void Renderer::takeReplacementResults()
    {
        if (m_replResultCount.load(std::memory_order_acquire) == 0u)
            return;
        std::lock_guard lock(m_replMutex);
        // What a draw asked for goes ahead of the preload's backlog.
        for (auto &result : m_replResults)
        {
            const auto it = m_replacements.find(result.first);
            if (it != m_replacements.end() && !it->second.preload)
                m_replPendingUploads.push_front(std::move(result));
            else
                m_replPendingUploads.push_back(std::move(result));
        }
        m_replResults.clear();
        m_replResultCount.store(0u, std::memory_order_relaxed);
    }

    void Renderer::uploadPending(std::pair<gsrepl::Key, std::unique_ptr<gsrepl::Image>> &result)
    {
        auto it = m_replacements.find(result.first);
        if (it == m_replacements.end())
            return; // index changed meanwhile
        if (it->second.preload)
        {
            it->second.preload = false;
            if (result.second)
            {
                size_t bytes = 0;
                for (const auto &l : result.second->levels)
                    bytes += l.data.size();
                std::lock_guard lock(m_replMutex);
                m_replPreloadBytes -= std::min(bytes, m_replPreloadBytes);
            }
            m_replCv.notify_one();
        }
        // A file that was loading while the index changed arrives twice.
        if (result.second && !it->second.picture)
            uploadReplacement(result.first, *result.second); // a failed file stays "requested"
    }

    Renderer::PackPicture Renderer::preloadedNow(const gsrepl::Key &key)
    {
        // A draw wants a texture the preload has not uploaded yet. Loaded: upload
        // it now, over the frame's budget (one texture). Still queued: it moves to
        // the front of the worker's queue, as a draw's request.
        takeReplacementResults();
        for (auto it = m_replPendingUploads.begin(); it != m_replPendingUploads.end(); ++it)
            if (it->first == key)
            {
                auto result = std::move(*it);
                m_replPendingUploads.erase(it);
                uploadPending(result);
                const auto found = m_replacements.find(key);
                return found != m_replacements.end() ? found->second.picture : PackPicture{};
            }
        {
            std::lock_guard lock(m_replMutex);
            for (auto it = m_replPreload.begin(); it != m_replPreload.end(); ++it)
                if (it->first == key)
                {
                    m_replRequests.push_front(std::move(*it));
                    m_replPreload.erase(it);
                    m_replacements[key].preload = false; // a draw's request now (no preload bytes)
                    break;
                }
        }
        m_replCv.notify_one();
        return {}; // loading (or being loaded by the worker right now)
    }

    void Renderer::uploadLoadedReplacements()
    {
        // At most this much texture data per frame: entering a new area can
        // finish dozens of replacements at once, and uploading them all in one
        // frame is a visible hitch (the originals show a few frames longer).
        constexpr size_t kUploadBytesPerFrame = 6u * 1024u * 1024u;
        takeReplacementResults();
        if (m_replPendingUploads.empty() || m_replUploadedThisFrame >= kUploadBytesPerFrame)
            return;
        while (!m_replPendingUploads.empty() && m_replUploadedThisFrame < kUploadBytesPerFrame)
        {
            auto result = std::move(m_replPendingUploads.front());
            m_replPendingUploads.pop_front();
            uploadPending(result);
        }
    }

    uint64_t Renderer::hashTextureMemory(const GSDrawState &state)
    {
        // PCSX2 HashTextureLevel(): whole GS blocks of the texture in block
        // order when it covers whole blocks of a format using all 32 bits of
        // its words; otherwise the expanded texels (palette indices / RGBA).
        const GSTex0Reg &tex0 = state.context.tex0;
        const uint32_t psm = tex0.psm, tbp = tex0.tbp0, tbw = tex0.tbw;
        const uint32_t width = 1u << std::min<uint32_t>(tex0.tw, 10u), height = 1u << std::min<uint32_t>(tex0.th, 10u);
        uint32_t bsx = 8, bsy = 8;
        if (psm == PSM_CT16 || psm == PSM_CT16S || psm == 0x32u || psm == 0x3Au)
            bsx = 16, bsy = 8;
        else if (psm == PSM_T8)
            bsx = 16, bsy = 16;
        else if (psm == PSM_T4)
            bsx = 32, bsy = 16;
        const bool fullWords = psm == PSM_CT32 || psm == 0x30u || psm == PSM_T8 || psm == PSM_T4;
        ++m_statReplHashes;
        XXH3_state_t st;
        XXH3_64bits_reset(&st);
        if (width >= bsx && height >= bsy && fullWords)
        {
            for (uint32_t y = 0; y < height; y += bsy)
                for (uint32_t x = 0; x < width; x += bsx)
                    XXH3_64bits_update(&st, m_vram + (GSMem::PixelByteAddress(psm, tbp, tbw, x, y) & ~255u), 256u);
            g_texreplHashBytes[psm & 0x3Fu] += static_cast<uint64_t>(width / bsx) * (height / bsy) * 256u;
            return XXH3_64bits_digest(&st);
        }
        const bool palettized = isPalettized(static_cast<uint8_t>(psm));
        std::vector<uint8_t> row(static_cast<size_t>(width) * (palettized ? 1u : 4u));
        const uint32_t ta0 = state.texa.ta0, ta1 = state.texa.ta1;
        const bool aem = state.texa.aem;
        for (uint32_t y = 0; y < height; ++y)
        {
            for (uint32_t x = 0; x < width; ++x)
            {
                const uint32_t raw = m_cpu->ReadVram(psm, tbp, tbw, x, y);
                if (palettized)
                {
                    row[x] = static_cast<uint8_t>(raw);
                    continue;
                }
                uint32_t c = raw;
                if (psm == PSM_CT24 || psm == 0x31u)
                    c = (raw & 0x00FFFFFFu) | ((aem && (raw & 0x00FFFFFFu) == 0u) ? 0u : (ta0 << 24));
                else if (is16Bit(static_cast<uint8_t>(psm)))
                {
                    const uint32_t a = (raw & 0x8000u) ? ta1 : ((aem && (raw & 0x7FFFu) == 0u) ? 0u : ta0);
                    c = ((raw & 0x1Fu) << 3) | (((raw >> 5) & 0x1Fu) << 11) | (((raw >> 10) & 0x1Fu) << 19) | (a << 24);
                }
                std::memcpy(row.data() + x * 4u, &c, 4u);
            }
            XXH3_64bits_update(&st, row.data(), row.size());
        }
        g_texreplHashBytes[psm & 0x3Fu] += static_cast<uint64_t>(width) * height * (palettized ? 1u : 4u);
        return XXH3_64bits_digest(&st);
    }

    uint64_t Renderer::hashClut(const GSDrawState &state)
    {
        // PCSX2 GSClut::Read32 buffer: 16 (4-bit) or 256 (8-bit) 32-bit
        // entries in index order; 16-bit palettes expanded with TEXA.
        const GSTex0Reg &tex0 = state.context.tex0;
        const bool fourBit = tex0.psm == PSM_T4 || tex0.psm == PSM_T4HL || tex0.psm == PSM_T4HH;
        const bool sixteen = tex0.cpsm == PSM_CT16 || tex0.cpsm == PSM_CT16S;
        const uint64_t key = (m_clutVersion << 24) ^ (uint64_t(tex0.csa) << 1) ^ (fourBit ? 1u : 0u) ^
                             (uint64_t(tex0.cpsm) << 8) ^
                             (sixteen ? (uint64_t(state.texa.ta0) << 40 ^ uint64_t(state.texa.ta1) << 48 ^ uint64_t(state.texa.aem) << 56) : 0u);
        if (key == m_clutHashKey)
            return m_clutHash;
        const auto &clut = m_cpu->clutTable();
        uint32_t entries[256];
        const uint32_t count = fourBit ? 16u : 256u;
        if (!sixteen)
        {
            const uint32_t csa = (tex0.csa & 15u) << 4;
            for (uint32_t i = 0; i < count; ++i)
            {
                const uint32_t e = fourBit ? csa + i : std::min((i & ~15u) + csa, 240u) + (i & 15u);
                entries[i] = uint32_t(clut[e & 0xFFu]) | (uint32_t(clut[(e & 0xFFu) + 256u]) << 16);
            }
        }
        else
        {
            const uint32_t base = static_cast<uint32_t>(tex0.csa) << 4;
            for (uint32_t i = 0; i < count; ++i)
            {
                const uint32_t raw = clut[(base + i) & 0x1FFu];
                const uint32_t a = (raw & 0x8000u) ? state.texa.ta1 : ((state.texa.aem && (raw & 0x7FFFu) == 0u) ? 0u : state.texa.ta0);
                entries[i] = ((raw & 0x1Fu) << 3) | (((raw >> 5) & 0x1Fu) << 11) | (((raw >> 10) & 0x1Fu) << 19) | (a << 24);
            }
        }
        m_clutHashKey = key;
        m_clutHash = XXH3_64bits(entries, count * 4u);
        return m_clutHash;
    }

    void Renderer::dumpReplacementTexture(const GSDrawState &state, const gsrepl::Key &key)
    {
        const char *dir = std::getenv("PS2X_TEXREPL_DUMP");
        if (!dir || !*dir)
            return;
        DumpJob job;
        if (!decodeReplacementTexture(state, job.rgba, job.width, job.height))
            return;
        const GSTex0Reg &dumpTex0 = state.context.tex0;
        job.tbp0 = dumpTex0.tbp0;
        job.tbw = dumpTex0.tbw;
        job.psm = dumpTex0.psm;
        job.tw = dumpTex0.tw;
        job.th = dumpTex0.th;
        job.frame = g_ps2PresentedFrameCounter.load(std::memory_order_relaxed);
        std::snprintf(job.name, sizeof(job.name), "%016llx-%016llx-%08x.png", static_cast<unsigned long long>(key.tex0Hash),
                      static_cast<unsigned long long>(key.clutHash), key.bits);
        // Encoded off-thread: PNG compression on the render thread stutters.
        enqueueDump(std::move(job));
    }

    bool Renderer::decodeReplacementTexture(const GSDrawState &state, std::vector<uint8_t> &out, int &outWidth,
                                            int &outHeight)
    {
        if (!m_cpu || !m_vram)
            return false;
        const GSContext &ctx = state.context;
        const GSTex0Reg &tex0 = ctx.tex0;
        const uint32_t psm = tex0.psm & 0x3Fu;
        const bool palettized = isPalettized(static_cast<uint8_t>(psm));
        // PS2X_TEXREPL_DUMP_ALL=1: decode best effort even for formats the
        // matcher does not support (raw 32-bit words), so pack authoring can
        // see every drawn texture.
        static const bool s_anyFormat = std::getenv("PS2X_TEXREPL_DUMP_ALL") != nullptr;
        if (!palettized && psm != PSM_CT32 && psm != PSM_CT24 && psm != PSM_CT16 && psm != PSM_CT16S && !s_anyFormat)
            return false;
        const uint32_t width = 1u << std::min<uint32_t>(tex0.tw, 10u);
        const uint32_t height = 1u << std::min<uint32_t>(tex0.th, 10u);
        if (width == 0u || height == 0u)
            return false;
        // Skip very large textures while hunting glyphs: copying 1-4 MB
        // buffers per dump stutters the render thread. 1024 is the largest a
        // texture can be, and Stories titles draw their UI from 1024x1024
        // atlases - at 512 they were dropped, and finding them needed
        // PS2X_TEXREPL_DUMP_MAX lifted by hand. Lower it to skip them again.
        static const uint32_t s_maxEdge = []()
        {
            const char *env = std::getenv("PS2X_TEXREPL_DUMP_MAX");
            return env ? static_cast<uint32_t>(std::strtoul(env, nullptr, 10)) : 1024u;
        }();
        if (width > s_maxEdge || height > s_maxEdge)
            return false;
        // Palette for palettized textures, expanded like hashClut does.
        uint32_t palette[256] = {};
        if (palettized)
        {
            const bool fourBit = tex0.psm == PSM_T4 || tex0.psm == PSM_T4HL || tex0.psm == PSM_T4HH;
            const bool sixteen = tex0.cpsm == PSM_CT16 || tex0.cpsm == PSM_CT16S;
            const auto &clut = m_cpu->clutTable();
            const uint32_t count = fourBit ? 16u : 256u;
            if (!sixteen)
            {
                const uint32_t csa = (tex0.csa & 15u) << 4;
                for (uint32_t i = 0; i < count; ++i)
                {
                    const uint32_t e = fourBit ? csa + i : std::min((i & ~15u) + csa, 240u) + (i & 15u);
                    const uint32_t lo = clut[e & 0xFFu], hi = clut[(e & 0xFFu) + 256u];
                    palette[i] = (lo & 0xFFu) | ((lo >> 8) << 8) | ((hi & 0xFFu) << 16) | ((hi >> 8) << 24);
                }
            }
            else
            {
                const uint32_t base = static_cast<uint32_t>(tex0.csa) << 4;
                for (uint32_t i = 0; i < count; ++i)
                {
                    const uint32_t raw = clut[(base + i) & 0x1FFu];
                    const uint32_t a = (raw & 0x8000u) ? state.texa.ta1
                                                       : ((state.texa.aem && (raw & 0x7FFFu) == 0u) ? 0u : state.texa.ta0);
                    palette[i] = ((raw & 0x1Fu) << 3) | (((raw >> 5) & 0x1Fu) << 11) | (((raw >> 10) & 0x1Fu) << 19) | (a << 24);
                }
            }
        }
        std::vector<uint8_t> rgba(size_t(width) * height * 4u);
        for (uint32_t y = 0; y < height; ++y)
            for (uint32_t x = 0; x < width; ++x)
            {
                const uint32_t raw = m_cpu->ReadVram(psm, tex0.tbp0, tex0.tbw, x, y);
                uint32_t c = raw;
                if (palettized)
                    c = palette[raw & 0xFFu];
                else if (psm == PSM_CT24)
                    c = (raw & 0x00FFFFFFu) | ((state.texa.aem && (raw & 0x00FFFFFFu) == 0u) ? 0u : (state.texa.ta0 << 24));
                else if (is16Bit(static_cast<uint8_t>(psm)))
                {
                    const uint32_t a = (raw & 0x8000u) ? state.texa.ta1
                                                       : ((state.texa.aem && (raw & 0x7FFFu) == 0u) ? 0u : state.texa.ta0);
                    c = ((raw & 0x1Fu) << 3) | (((raw >> 5) & 0x1Fu) << 11) | (((raw >> 10) & 0x1Fu) << 19) | (a << 24);
                }
                std::memcpy(rgba.data() + (size_t(y) * width + x) * 4u, &c, 4u);
            }
        out = std::move(rgba);
        outWidth = static_cast<int>(width);
        outHeight = static_cast<int>(height);
        return true;
    }

    bool Renderer::captureKeyRequested(const gsrepl::Key &key)
    {
        // A request that never matches (VCS's font sheet asked for in LCS) stays
        // pending for good: comparing parsed keys keeps that free per draw, where
        // formatting the name and locking the request map was not.
        const uint64_t generation = g_captureGeneration.load(std::memory_order_acquire);
        if (generation != m_captureGeneration)
        {
            m_captureGeneration = generation;
            m_captureKeys.clear();
            std::lock_guard<std::mutex> lock(g_captureMutex);
            for (const auto &[name, path] : g_captureRequests)
            {
                unsigned long long tex0 = 0, clut = 0;
                unsigned bits = 0;
                if (std::sscanf(name.c_str(), "%16llx-%16llx-%8x", &tex0, &clut, &bits) == 3)
                {
                    gsrepl::Key parsed;
                    parsed.tex0Hash = tex0;
                    parsed.clutHash = clut;
                    parsed.bits = bits;
                    m_captureKeys.push_back(parsed);
                }
            }
        }
        for (const gsrepl::Key &wanted : m_captureKeys)
            if (wanted == key)
                return true;
        return false;
    }

    bool Renderer::replacementBitsPossible(uint32_t bits) const
    {
        return std::binary_search(m_replBits.begin(), m_replBits.end(), bits);
    }

    void Renderer::clearDecodedTextures()
    {
        for (auto &entry : m_decoded)
            forgetDecoded(entry.second);
        m_decoded.clear();
        m_glState.decodedTexture = ~0u;
        m_decodedBytes = 0;
    }

    void Renderer::forgetDecoded(DecodedTexture &entry)
    {
        if (entry.texture != 0)
        {
            if (m_glState.decodedTexture == entry.texture)
                m_glState.decodedTexture = ~0u; // deleting a bound texture unbinds it
            m_context.gl.glDeleteTextures(1, &entry.texture);
        }
        else if (m_texelBuffer != 0)
            m_texelRoom.release(entry.place, entry.order);
    }

    bool Renderer::growTexels(size_t budget)
    {
        const uint32_t units = m_texelRoom.units();
        const size_t bytes = static_cast<size_t>(units) * kTexelUnit * 4u;
        // A place in a run's vertices has 20 bits.
        if (bytes * 2u > budget || units * 2u > (1u << 20))
            return false;
        // The run under way finds its textures at the same places in the copy.
        GL &gl = m_context.gl;
        GLuint larger = 0;
        gl.glCreateBuffers(1, &larger);
        gl.glNamedBufferStorage(larger, static_cast<GLsizeiptr>(bytes * 2u), nullptr, GL_DYNAMIC_STORAGE_BIT);
        gl.glCopyNamedBufferSubData(m_texelBuffer, larger, 0, 0, static_cast<GLsizeiptr>(bytes));
        gl.glDeleteBuffers(1, &m_texelBuffer);
        m_texelBuffer = larger;
        gl.glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, m_texelBuffer);
        m_texelRoom.grow(BuddyAllocator::orderOf(units * 2u));
        std::fprintf(stderr, "[gs:gpu] room for decoded textures: %zu MiB (picture %llu)\n", bytes * 2u >> 20,
                     static_cast<unsigned long long>(m_presentIndex));
        return true;
    }

    const Renderer::DecodedTexture *Renderer::decodedTexture(const GSDrawState &state, uint32_t begin, uint32_t end)
    {
        const Ps2SamplerPhase samplerPhase{"decodedTexture"};
        static const bool s_enabled = []()
        {
            const char *env = std::getenv("PS2X_GS_GPU_TEX_CACHE");
            return env == nullptr || std::atoi(env) != 0;
        }();
        static const bool s_verify = std::getenv("PS2X_GS_GPU_TEX_CACHE_VERIFY") != nullptr;
        static const bool s_stats = std::getenv("PS2X_GS_GPU_TEX_CACHE_STATS") != nullptr;
        static const size_t s_budget = []()
        {
            const char *env = std::getenv("PS2X_GS_GPU_TEX_CACHE_MB");
            return static_cast<size_t>(env ? std::max(16, std::atoi(env)) : 256) << 20;
        }();
        if (s_stats)
        {
            static uint64_t s_lastPresent = 0;
            if (m_presentIndex < s_lastPresent)
                s_lastPresent = m_presentIndex; // a new renderer
            if (m_presentIndex >= s_lastPresent + 100u)
            {
                s_lastPresent = m_presentIndex;
                std::cerr << "[gs:texcache] hits=" << m_statDecodeHits << " decodes=" << m_statDecodeMisses
                          << " uncached=" << m_statDecodeSkips << " entries=" << m_decoded.size()
                          << " MB=" << (m_decodedBytes >> 20) << std::endl;
                m_statDecodeHits = m_statDecodeMisses = m_statDecodeSkips = 0;
            }
        }
        // The CPU copy is only kept in step (and its pages' staleness tracked)
        // while replacements are active.
        if (!s_enabled || m_isGeomWorker || !m_vram || !replacementsActive())
            return nullptr;
        ++m_statDecodeSkips; // undone below when cached
        const GSContext &ctx = state.context;
        const GSTex0Reg &tex0 = ctx.tex0;
        const uint32_t width = state.textureWidth, height = state.textureHeight;
        if (width == 0u || height == 0u || static_cast<uint64_t>(width) * height > (1u << 20))
            return nullptr;
        // Every texel the wrap modes can reach must lie inside the texture:
        // region clamp/repeat can address past it (the VRAM path reads there).
        const uint64_t clamp = ctx.clamp;
        const auto inside = [](uint32_t mode, uint32_t lo, uint32_t hi, uint32_t size)
        { return mode == 2u ? hi < size : mode == 3u ? (lo | hi) < size : true; };
        if (!inside(static_cast<uint32_t>(clamp & 3u), static_cast<uint32_t>((clamp >> 4) & 0x3FFu),
                    static_cast<uint32_t>((clamp >> 14) & 0x3FFu), width) ||
            !inside(static_cast<uint32_t>((clamp >> 2) & 3u), static_cast<uint32_t>((clamp >> 24) & 0x3FFu),
                    static_cast<uint32_t>((clamp >> 34) & 0x3FFu), height))
            return nullptr;
        // The texels must lie in [begin, end): no wider than the buffer's row of
        // pages, and the range not cut at the end of local memory.
        const uint8_t psm = static_cast<uint8_t>(tex0.psm);
        const PageShape shape = pageShape(psm);
        const uint32_t pagesWide = (std::max<uint32_t>(tex0.tbw, 1u) * 64u + shape.width - 1u) / shape.width;
        const uint32_t pagesHigh = (height + shape.height - 1u) / shape.height;
        const uint64_t needBytes = static_cast<uint64_t>(pagesWide) * pagesHigh * kPageBytes +
                                   (((tex0.tbp0 * 256u) & (kPageBytes - 1u)) != 0u ? kPageBytes : 0u);
        if (width > pagesWide * shape.width || end - begin < needBytes || !cpuVramCurrent(begin, end))
            return nullptr;
        // The palette, by its contents: only slots filled from the CPU table. A
        // decode also needs the CPU table to still equal the slot (it can move
        // on while the GPU keeps the slot, see below).
        uint64_t clutKey = 0;
        const bool palettized = isPalettized(psm);
        const auto cpuClutMatches = [&]()
        { return !palettized || XXH3_64bits(m_cpu->clutTable().data(), sizeof(uint16_t) * 512u) == clutKey; };
        if (palettized)
        {
            if (!m_clutSlotKeyed[m_currentClutSlot] || m_clutUntrusted != 0u)
                return nullptr;
            clutKey = m_clutSlotHash[m_currentClutSlot];
        }
        // The bytes: per-block hashes, refreshed for blocks written since.
        // Of the texture's own blocks: its pages hold others too, and one of
        // those changing is not a new texture.
        const uint64_t place = static_cast<uint64_t>(tex0.tbp0) | (static_cast<uint64_t>(tex0.tbw) << 16) |
                               (static_cast<uint64_t>(psm) << 24) | (static_cast<uint64_t>(width) << 32) |
                               (static_cast<uint64_t>(height) << 48);
        if (m_textureBlocks.size() >= 8192u)
            m_textureBlocks.clear();
        const auto [blocks, isNew] = m_textureBlocks.try_emplace(place);
        if (isNew && !rectBlocks(psm, tex0.tbp0, tex0.tbw, 0u, 0u, width, height, blocks->second))
            for (uint32_t block = begin / 256u; block < end / 256u; ++block)
                blocks->second.push_back(block);
        m_decodeHashes.clear();
        for (uint32_t block : blocks->second)
        {
            block &= 16383u;
            if (m_blockHashSeq[block] == 0u || m_blockWriteSeq[block] >= m_blockHashSeq[block])
            {
                m_blockHash[block] = XXH3_64bits(m_vram + static_cast<size_t>(block) * 256u, 256u);
                m_blockHashSeq[block] = m_writeSeq + 1u;
            }
            m_decodeHashes.push_back(m_blockHash[block]);
        }
        const uint64_t params[6] = {
            (static_cast<uint64_t>(tex0.tbp0) << 32) | (static_cast<uint64_t>(tex0.tbw) << 16) | psm,
            (static_cast<uint64_t>(width) << 32) | height,
            (static_cast<uint64_t>(tex0.cpsm) << 32) | (static_cast<uint64_t>(tex0.csm) << 16) | tex0.csa,
            (static_cast<uint64_t>(state.texa.ta0) << 32) | (static_cast<uint64_t>(state.texa.ta1) << 16) |
                (state.texa.aem ? 1u : 0u),
            clutKey,
            XXH3_64bits(m_decodeHashes.data(), m_decodeHashes.size() * sizeof(uint64_t))};
        const uint64_t key = XXH3_64bits(params, sizeof(params));
        GL &gl = m_context.gl;
        const auto found = m_decoded.find(key);
        if (found != m_decoded.end())
        {
            found->second.lastUse = m_presentIndex;
            --m_statDecodeSkips;
            ++m_statDecodeHits;
            if (s_verify && cpuClutMatches())
            {
                m_decodeBuffer.resize(static_cast<size_t>(width) * height);
                m_cpu->DecodeTexture(state, width, height, m_decodeBuffer.data());
                if (XXH3_64bits(m_decodeBuffer.data(), m_decodeBuffer.size() * 4u) != found->second.check)
                    std::cerr << "[gs:texcache] VERIFY FAILED tbp0=" << tex0.tbp0 << " psm=" << unsigned(psm) << " "
                              << width << "x" << height << " present " << m_presentIndex << " bytesSame="
                              << (XXH3_64bits(m_vram + begin, end - begin) == found->second.checkBytes)
                              << std::endl;
            }
            return &found->second;
        }

        // The CPU table has been seen to differ from the slot the GPU still
        // uses (a load the GPU skipped): the decode would not match the draw.
        if (!cpuClutMatches())
            return nullptr;
        // Decode it. Over budget first: drop what the longest time unused (not
        // this present's, which queued draws may still sample).
        const uint32_t bytes = width * height * 4u;
        // The longest unused first, those not used since picture `before`.
        const auto drop = [&](uint64_t before, auto &&enough)
        {
            drawRun(); // it may use some of them
            std::vector<std::pair<uint64_t, uint64_t>> byAge;
            byAge.reserve(m_decoded.size());
            for (const auto &entry : m_decoded)
                if (entry.second.lastUse < before)
                    byAge.emplace_back(entry.second.lastUse, entry.first);
            std::sort(byAge.begin(), byAge.end());
            for (const auto &old : byAge)
            {
                if (enough())
                    break;
                auto it = m_decoded.find(old.second);
                forgetDecoded(it->second);
                m_decodedBytes -= it->second.bytes;
                m_decoded.erase(it);
            }
        };
        if (m_decodedBytes + bytes > s_budget)
            drop(m_presentIndex, [&]() { return m_decodedBytes + bytes <= s_budget * 3u / 4u; });
        DecodedTexture entry;
        if (m_texelBuffer != 0)
        {
            entry.order = static_cast<uint8_t>(BuddyAllocator::orderOf((width * height + kTexelUnit - 1u) / kTexelUnit));
            entry.place = m_texelRoom.allocate(entry.order);
            if (entry.place == BuddyAllocator::kNone)
            {
                // Rather than let the pool grow, which costs a few pictures
                // (RTX 2070 Super: three), textures of a street left behind go.
                constexpr uint64_t kOldPictures = 1800u;
                if (m_presentIndex > kOldPictures)
                    drop(m_presentIndex - kOldPictures, []() { return false; });
                entry.place = m_texelRoom.allocate(entry.order);
            }
            if (entry.place == BuddyAllocator::kNone && growTexels(s_budget))
                entry.place = m_texelRoom.allocate(entry.order);
            if (entry.place == BuddyAllocator::kNone)
                drop(m_presentIndex, [&]()
                     { return entry.place != BuddyAllocator::kNone ||
                              (entry.place = m_texelRoom.allocate(entry.order)) != BuddyAllocator::kNone; });
            if (entry.place == BuddyAllocator::kNone && (entry.place = m_texelRoom.allocate(entry.order)) == BuddyAllocator::kNone)
                return nullptr;
        }
        m_decodeBuffer.resize(static_cast<size_t>(width) * height);
        m_cpu->DecodeTexture(state, width, height, m_decodeBuffer.data());
        uint32_t alphaLow = ~0u, alphaHigh = 0u;
        for (const uint32_t texel : m_decodeBuffer)
        {
            alphaLow = std::min(alphaLow, texel);
            alphaHigh = std::max(alphaHigh, texel);
        }
        entry.alphaLow = static_cast<uint8_t>(alphaLow >> 24);
        entry.alphaHigh = static_cast<uint8_t>(alphaHigh >> 24);
        if (m_texelBuffer != 0)
            gl.glNamedBufferSubData(m_texelBuffer, static_cast<GLintptr>(entry.place) * kTexelUnit * 4, bytes, m_decodeBuffer.data());
        else
        {
            gl.glCreateTextures(GL_TEXTURE_2D, 1, &entry.texture);
            gl.glTextureStorage2D(entry.texture, 1, GL_R32UI, static_cast<GLsizei>(width), static_cast<GLsizei>(height));
            // An integer texture is only complete with nearest filtering.
            gl.glTextureParameteri(entry.texture, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            gl.glTextureParameteri(entry.texture, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            gl.glTextureSubImage2D(entry.texture, 0, 0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height),
                                   GL_RED_INTEGER, GL_UNSIGNED_INT, m_decodeBuffer.data());
        }
        entry.bytes = bytes;
        entry.lastUse = m_presentIndex;
        if (s_verify)
        {
            entry.check = XXH3_64bits(m_decodeBuffer.data(), m_decodeBuffer.size() * 4u);
            entry.checkBytes = XXH3_64bits(m_vram + begin, end - begin);
        }
        m_decodedBytes += bytes;
        --m_statDecodeSkips;
        ++m_statDecodeMisses;
        return &m_decoded.emplace(key, entry).first->second;
    }

    Renderer::PackPicture Renderer::replacementTexture(const GSDrawState &state)
    {
        const Ps2SamplerPhase samplerPhase{"replacement"};
        const GSContext &ctx = state.context;
        const GSTex0Reg &tex0 = ctx.tex0;
        const uint32_t psm = tex0.psm;
        const bool palettized = isPalettized(static_cast<uint8_t>(psm));
        // PS2X_TEXREPL_DUMP_ALL=1: dump textures the matcher refuses
        // (unsupported formats, region clamp) so pack authoring sees every
        // drawn texture; GPU-drawn (CPU-stale) pages are still skipped - the
        // CPU copy holds stale bytes there.
        static const bool s_dumpAll = std::getenv("PS2X_TEXREPL_DUMP_ALL") != nullptr && std::getenv("PS2X_TEXREPL_DUMP") != nullptr;
        if (s_dumpAll)
        {
            const bool supported = palettized || psm == PSM_CT32 || psm == PSM_CT24 || psm == PSM_CT16 || psm == PSM_CT16S;
            const bool unclamped = (ctx.clamp & 3u) < 2u && ((ctx.clamp >> 2) & 3u) < 2u;
            if (!supported || !unclamped)
            {
                uint32_t begin = 0, end = 0;
                bufferRange(tex0.tbp0, tex0.tbw, 1u << std::min<uint32_t>(tex0.th, 10u), static_cast<uint8_t>(psm), begin, end);
                if (begin < end)
                {
                    const bool texa = !palettized && psm != PSM_CT32;
                    gsrepl::Key key;
                    key.tex0Hash = hashTextureMemory(state);
                    key.clutHash = palettized ? hashClut(state) : 0u;
                    key.bits = gsrepl::makeBits(static_cast<uint8_t>(psm), tex0.tw, tex0.th, texa ? state.texa.ta0 : 0u,
                                                texa ? state.texa.aem : 0u, texa ? state.texa.ta1 : 0u);
                    if (m_dumpedTextures.insert(key).second)
                        dumpReplacementTexture(state, key);
                }
            }
        }
        if (!palettized && psm != PSM_CT32 && psm != PSM_CT24 && psm != PSM_CT16 && psm != PSM_CT16S)
            return {};
        if ((ctx.clamp & 3u) >= 2u || ((ctx.clamp >> 2) & 3u) >= 2u)
            return {}; // region clamp / repeat: not supported by replacements
        ++m_statReplDraws;
        const bool texa = !palettized && psm != PSM_CT32;
        const uint32_t bits = gsrepl::makeBits(psm, tex0.tw, tex0.th, texa ? state.texa.ta0 : 0u,
                                               texa ? state.texa.aem : 0u, texa ? state.texa.ta1 : 0u);
        // No replacement file has this format/size/TEXA: no hash can match, so
        // skip hashing the texture and its palette (nearly every draw: the
        // prompt art is a handful of textures). Dumping, capturing and miss
        // logging still see every key.
        static const bool s_everyKey = (std::getenv("PS2X_TEXREPL_DUMP") != nullptr && *std::getenv("PS2X_TEXREPL_DUMP")) ||
                                       std::getenv("PS2X_TEXREPL_LOG_MISSES") != nullptr;
        if (!s_everyKey && !replacementBitsPossible(bits) && !g_captureWanted.load(std::memory_order_acquire))
        {
            ++m_statReplMisses;
            return {};
        }
        uint32_t begin = 0, end = 0;
        bufferRange(tex0.tbp0, tex0.tbw, 1u << std::min<uint32_t>(tex0.th, 10u), static_cast<uint8_t>(psm), begin, end);
        if (begin >= end)
            return {};
        uint64_t generation = 1;
        for (uint32_t page = begin / kPageBytes; page <= std::min<uint32_t>((end - 1u) / kPageBytes, 511u); ++page)
        {
            if (m_pageCpuStale[page])
                return {}; // drawn by the GPU (render-to-texture): never a replacement
            generation += m_pageGeneration[page];
        }
        const uint64_t texKey = uint64_t(tex0.tbp0) | uint64_t(tex0.tbw) << 14 | uint64_t(psm) << 20 | uint64_t(tex0.tw) << 26 |
                                uint64_t(tex0.th) << 30 |
                                (texa ? (uint64_t(state.texa.ta0) << 34 | uint64_t(state.texa.aem) << 42 | uint64_t(state.texa.ta1) << 43) : 0u);
        HashedTexture &hashed = m_textureHashes[texKey];
        if (hashed.generation != generation)
        {
            ScopeTimer timer{g_texreplHashSecs};
            hashed.hash = hashTextureMemory(state);
            hashed.generation = generation;
            hashed.resolved = false; // the bytes changed: resolve again
            hashed.replacement = {};
        }
        gsrepl::Key key;
        key.tex0Hash = hashed.hash;
        if (palettized)
        {
            ScopeTimer timer{g_texreplHashSecs};
            key.clutHash = hashClut(state);
        }
        else
            key.clutHash = 0u;
        key.bits = bits;
        // Read once: getenv per draw takes the C runtime's environment lock on
        // Windows and was a visible share of the render thread there.
        static const char *s_dumpDir = std::getenv("PS2X_TEXREPL_DUMP");
        if (s_dumpDir != nullptr && *s_dumpDir && m_dumpedTextures.insert(key).second)
            dumpReplacementTexture(state, key);
        if (g_captureWanted.load(std::memory_order_acquire) && captureKeyRequested(key))
        {
            char name[64];
            std::snprintf(name, sizeof(name), "%016llx-%016llx-%08x.png", static_cast<unsigned long long>(key.tex0Hash),
                          static_cast<unsigned long long>(key.clutHash), key.bits);
            std::string path;
            {
                std::lock_guard<std::mutex> lock(g_captureMutex);
                const auto it = g_captureRequests.find(name);
                if (it != g_captureRequests.end())
                {
                    path = it->second;
                    g_captureRequests.erase(it);
                    g_captureWanted.store(!g_captureRequests.empty(), std::memory_order_release);
                    g_captureGeneration.fetch_add(1u, std::memory_order_release);
                }
            }
            std::vector<uint8_t> rgba;
            int width = 0, height = 0;
            if (!path.empty() && decodeReplacementTexture(state, rgba, width, height))
            {
                // Once per texture and small (a font sheet): written right here.
                std::error_code ec;
                std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
                ::Image image{rgba.data(), width, height, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
                ExportImage(image, path.c_str());
            }
        }
        // Settled answer from a previous draw of this same texture: one lookup
        // instead of two, and no Key comparison in either map.
        if (hashed.resolved)
        {
            if (hashed.replacement)
                ++m_statReplHits;
            else
                ++m_statReplMisses;
            return hashed.replacement;
        }
        const auto file = m_replIndex->files.find(key);
        if (file == m_replIndex->files.end())
        {
            ++m_statReplMisses;
            hashed.resolved = true; // no replacement for this texture at all
            static const bool s_logMisses = std::getenv("PS2X_TEXREPL_LOG_MISSES") != nullptr;
            if (s_logMisses)
                std::fprintf(stderr, "[texrepl] miss %016llx-%016llx-%08x tbp=%u tbw=%u\n", (unsigned long long)key.tex0Hash,
                             (unsigned long long)key.clutHash, key.bits, tex0.tbp0, tex0.tbw);
            return {};
        }
        ++m_statReplHits;
        Replacement &replacement = m_replacements[key];
        if (replacement.picture)
        {
            hashed.resolved = true;
            hashed.replacement = replacement.picture;
            return replacement.picture;
        }
        if (replacement.requested && replacement.preload)
        {
            if (const PackPicture picture = preloadedNow(key))
            {
                hashed.resolved = true;
                hashed.replacement = picture;
                return picture;
            }
            ++m_statReplWaiting;
            return {};
        }
        if (!replacement.requested)
        {
            replacement.requested = true;
            replacement.stamp = file->second.stamp;
            // The prompt art loads inline, so a pad context change swaps the
            // prompts within the same frame instead of showing the previous
            // keys until the worker catches up. Pack textures always load on
            // the worker: loading them here would stall the render thread
            // while new textures stream in.
            if (file->second.inlineLoad || replacementsInOrder())
            {
                gsrepl::Image image;
                std::string error;
                if (gsrepl::loadImage(file->second.path, image, error) && !image.levels.empty())
                {
                    gsrepl::measureAlpha(image);
                    if (uploadReplacement(key, image))
                    {
                        hashed.resolved = true;
                        hashed.replacement = replacement.picture;
                    }
                    return replacement.picture;
                }
                std::cerr << "[gs:gpu] replacement " << file->second.path << ": " << error << std::endl;
                return {}; // stays "requested": the game's own art shows
            }
            {
                std::lock_guard lock(m_replMutex);
                m_replRequests.emplace_back(key, file->second.path);
            }
            m_replCv.notify_one();
        }
        ++m_statReplWaiting;
        return {}; // loading: the original texture this time
    }

    void Renderer::emitTexreplStats()
    {
        std::cerr << "[texrepl] draws=" << m_statReplDraws << " hits=" << m_statReplHits << " misses=" << m_statReplMisses
                  << " loaded=" << m_statReplLoaded << " waiting=" << m_statReplWaiting << " hashed=" << m_statReplHashes
                  << " textures=" << m_textureHashes.size() << " pendingUploads=" << m_replPendingUploads.size()
                  << " mirrorMs=" << static_cast<int>(g_texreplMirrorSecs * 1000.0)
                  << " hashMs=" << static_cast<int>(g_texreplHashSecs * 1000.0)
                  << " repeatUploads=" << m_statRepeatUploads << " clutLoads=" << m_statClutLoads
                  << " clutSkips=" << m_statClutSkips << " clutPoolHits=" << m_statClutPoolHits;
        std::cerr << " mirrorWhole=" << g_texreplMirrorWhole << " mirrorPieces=" << g_texreplMirrorPieces;
        g_texreplMirrorWhole = g_texreplMirrorPieces = 0;
        for (int pass = 0; pass < 3; ++pass)
        {
            uint64_t *bytes = pass == 0 ? g_texreplMirrorBytes : pass == 1 ? g_texreplHashBytes : g_texreplPartialBytes;
            std::cerr << (pass == 0 ? " mirrorTop=" : pass == 1 ? " hashTop=" : " partialTop=");
            for (int n = 0; n < 3; ++n)
            {
                int best = -1;
                for (int psm = 0; psm < 64; ++psm)
                    if (bytes[psm] != 0u && (best < 0 || bytes[psm] > bytes[best]))
                        best = psm;
                if (best < 0)
                    break;
                std::cerr << (n ? "," : "") << "psm" << std::hex << best << std::dec << ":" << (bytes[best] >> 20)
                          << "MB";
                bytes[best] = 0u;
            }
        }
        std::memset(g_texreplMirrorBytes, 0, sizeof(g_texreplMirrorBytes));
        std::memset(g_texreplHashBytes, 0, sizeof(g_texreplHashBytes));
        std::memset(g_texreplPartialBytes, 0, sizeof(g_texreplPartialBytes));
        g_texreplMirrorSecs = 0.0;
        g_texreplHashSecs = 0.0;
        std::cerr << std::endl;
    }

    PresentationFrame Renderer::present(const GSPresentationRequest &request)
    {
        const Ps2SamplerPhase samplerPhase{"present"};
        {
            static const bool s_timers = std::getenv("PS2X_GS_GPU_TIMERS") != nullptr;
            m_gpuTimers = s_timers && m_gpu;
        }
        ++m_presentIndex;
        m_frameDrawIndex = 0;
        {
            static const bool s_glCalls = std::getenv("PS2X_GS_GL_CALLS") != nullptr;
            if (s_glCalls && m_presentIndex % 300u == 0u)
                reportGlCalls(300u);
        }
        // The overlay mask is what keeps the HUD out of the motion blur, so it is
        // built whenever the blur is on; PS2X_OVERLAY_MASK forces it for testing.
        {
            static const bool s_force = std::getenv("PS2X_OVERLAY_MASK") != nullptr;
            m_maskEnabled = s_force || g_gsModernBlur.load(std::memory_order_relaxed) ||
                            g_gsFrameInterp.load(std::memory_order_relaxed);
        }
        // PS2X_OVERLAY_MASK_DUMP=<path>: once, write the frame's overlay mask out
        // as a PGM so the 3D/overlay split can be checked by eye. Dumped here, at
        // the end of a frame, so it holds every overlay draw.
        if (m_maskEnabled)
        {
            static const char *s_dump = std::getenv("PS2X_OVERLAY_MASK_DUMP");
            // Late enough that the frame has been drawn and copied, like the
            // presents the compose debug uses.
            static const uint64_t s_dumpFrame = []()
            {
                const char *env = std::getenv("PS2X_OVERLAY_MASK_DUMP_FRAME");
                return env ? std::strtoull(env, nullptr, 10) : 0ull;
            }();
            const bool s_dumpRange = s_dumpFrame == 0ull ? (m_presentIndex >= 40u && m_presentIndex <= 46u)
                                                         : m_presentIndex == s_dumpFrame;
            if (s_dump != nullptr && s_dumpRange)
            {
                for (auto &target : m_targets)
                {
                    // The draws set maskFrame to the present index as it was
                    // during the frame; present() has just incremented it.
                    if (target->maskTexture == 0 || target->maskFrame + 1u != m_presentIndex)
                        continue;
                    const uint32_t w = target->width * m_scale, h = target->height * m_scale;
                    std::vector<uint8_t> px(static_cast<size_t>(w) * h, 0u);
                    GL &gl = m_context.gl;
                    gl.glMemoryBarrier(GL_TEXTURE_UPDATE_BARRIER_BIT);
                    gl.glPixelStorei(GL_PACK_ALIGNMENT, 1);
                    gl.glGetTextureSubImage(target->maskTexture, 0, 0, 0, 0, static_cast<GLsizei>(w),
                                            static_cast<GLsizei>(h), 1, GL_RED, GL_UNSIGNED_BYTE,
                                            static_cast<GLsizei>(px.size()), px.data());
                    // One file per target: the mask is built on the scene target
                    // and propagated through the copies, so seeing each hop says
                    // where a mis-mapping creeps in.
                    char path[1024];
                    std::snprintf(path, sizeof(path), "%s.%llu_%u_%ux%u.pgm", s_dump,
                                  (unsigned long long)m_presentIndex, target->block, w, h);
                    if (FILE *f = std::fopen(path, "wb"))
                    {
                        std::fprintf(f, "P5\n%u %u\n255\n", w, h);
                        std::fwrite(px.data(), 1, px.size(), f);
                        std::fclose(f);
                    }
                    std::cerr << "[gs] overlay mask: dumped " << w << "x" << h << " (block " << target->block << ") to "
                              << path << std::endl;
                }
            }
        }
        {
            static const char *s_traceDraws = std::getenv("PS2X_GS_TRACE_DRAWS");
            // Mark the *start* of the traced frame, so the draws that follow are
            // that frame's. (This used to fire on the next present, which made the
            // trace and the mask dump describe different frames - they were off by
            // one, and comparisons between them were meaningless.)
            if (s_traceDraws != nullptr &&
                static_cast<uint64_t>(std::strtoull(s_traceDraws, nullptr, 10)) == m_presentIndex)
                std::fprintf(stderr, "[gs:present] --- start of frame %llu ---\n", (unsigned long long)m_presentIndex);
        }
        // Presentation reads local memory (both circuits, preferred source).
        m_syncReason = "present";
        m_replUploadedThisFrame = 0;
        updateReplacements();
        if (replacementsActive())
        {
            static const bool s_stats = std::getenv("PS2X_TEXREPL_STATS") != nullptr;
            static const uint32_t s_interval = []()
            {
                const char *env = std::getenv("PS2X_TEXREPL_STATS");
                if (!env || !*env || std::strcmp(env, "1") == 0)
                    return 300u;
                return static_cast<uint32_t>(std::strtoul(env, nullptr, 10));
            }();
            static uint32_t s_presents = 0;
            if (s_stats && ++s_presents % s_interval == 0u)
                emitTexreplStats();
        }
        PresentationFrame frame;
        // PS2X_GS_GPU_COMPOSE=1 (default on): compose the display on the GPU
        // at scale 1 as well. The CPU fallback costs a full local-memory
        // readback plus a CPU merge every frame; the GPU path composes into a
        // texture and transfers only the display. Set to 0 for the CPU
        // reference path.
        static const bool s_gpuComposeLowScale = []()
        {
            const char *env = std::getenv("PS2X_GS_GPU_COMPOSE");
            return env == nullptr || std::atoi(env) != 0;
        }();
        if (m_gpu && (m_scale > 1u || s_gpuComposeLowScale))
        {
            // Upscaled: compose from the render targets; local memory (and
            // the CPU composition) only for displays the GPU didn't draw.
            flushBatch();
            ScopeTimer timer{m_timePresent};
            upscalePresentation(request, frame);
            gpuEnd();
        }
        if (!frame && !frame.unchanged)
        {
            readbackVram();
            m_cpu->Sync(GSSyncReason::Presentation);
            m_cpu->TextureFlush();
            ScopeTimer timer{m_timePresent};
            frame = m_cpu->Present(request);
        }
        if (const uint32_t requested = g_gsGpuScaleRequest.load(std::memory_order_relaxed); requested != 0u)
            setScale(requested);
        applyPendingScale(); // between frames
        if (m_layerRoom != 0u && ++m_layersIdle > 600u) // not wanted any more: their memory back
            remakeTargets(0u);
        gpuTimersFrameEnd();
        return frame;
    }

    // Sizes the compose target for the motion blur. Grow-only, like the present
    // pair: the display size churns through the logos and the intro, and
    // recreating this on every change would hitch exactly there.
    void Renderer::ensureBlurTargets(GL &gl, uint32_t width, uint32_t height)
    {
        if (m_composeTexture == 0 || m_composeWidth < width || m_composeHeight < height)
        {
            if (m_composeTexture != 0)
            {
                gl.glDeleteFramebuffers(1, &m_composeFramebuffer);
                gl.glDeleteTextures(1, &m_composeTexture);
            }
            m_composeWidth = std::max(m_composeWidth, width);
            m_composeHeight = std::max(m_composeHeight, height);
            gl.glCreateTextures(GL_TEXTURE_2D, 1, &m_composeTexture);
            gl.glTextureStorage2D(m_composeTexture, 1, GL_RGBA8, static_cast<GLsizei>(m_composeWidth),
                                  static_cast<GLsizei>(m_composeHeight));
            gl.glTextureParameteri(m_composeTexture, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            gl.glTextureParameteri(m_composeTexture, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            gl.glTextureParameteri(m_composeTexture, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            gl.glTextureParameteri(m_composeTexture, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            gl.glCreateFramebuffers(1, &m_composeFramebuffer);
            gl.glNamedFramebufferTexture(m_composeFramebuffer, GL_COLOR_ATTACHMENT0, m_composeTexture, 0);
            gl.glNamedFramebufferDrawBuffer(m_composeFramebuffer, GL_COLOR_ATTACHMENT0);
        }
    }

    void Renderer::destroyBlurTargets()
    {
        GL &gl = m_context.gl;
        if (m_composeTexture != 0)
        {
            gl.glDeleteFramebuffers(1, &m_composeFramebuffer);
            gl.glDeleteTextures(1, &m_composeTexture);
            m_composeTexture = m_composeFramebuffer = 0;
        }
    }

    void Renderer::blurCompose(GL &gl, uint32_t width, uint32_t height, GLuint destinationFramebuffer, bool layer)
    {
        if (layer) // the same smear as the picture it goes with
        {
            blurPass(gl, width, height, destinationFramebuffer);
            return;
        }
        // The present path publishes the camera after the compose, so the value
        // here is the one this frame was built with. Read it twice around the
        // generation counter: the game thread writes it, and a torn read would
        // mix one frame's orientation with another's position.
        Ps2CameraState cur;
        static const char *s_fakeCamera = std::getenv("PS2X_BLUR_FAKE_CAMERA");
        if (s_fakeCamera != nullptr)
        {
            // A synthetic camera, for checking the blur without the game running
            // (a GS capture has no camera of its own): a level camera yawing by
            // this many degrees per presented frame, which smears the world
            // horizontally. Test hook only.
            const float yaw = static_cast<float>(std::atof(s_fakeCamera)) * static_cast<float>(m_presentIndex) *
                              3.14159265f / 180.0f;
            cur.front[0] = std::cos(yaw);
            cur.front[1] = std::sin(yaw);
            cur.front[2] = 0.0f;
            cur.up[0] = 0.0f;
            cur.up[1] = 0.0f;
            cur.up[2] = 1.0f;
            cur.pos[0] = 0.0f;
            cur.pos[1] = 0.0f;
            cur.pos[2] = 16.0f;
            cur.viewX = 0.7f;
            cur.viewY = 0.525f;
            cur.valid = true;
        }
        else
        {
            for (int attempt = 0; attempt < 3; ++attempt)
            {
                const uint64_t before = g_ps2CameraFrame.load(std::memory_order_relaxed);
                cur = g_ps2Camera;
                if (g_ps2CameraFrame.load(std::memory_order_relaxed) == before)
                    break;
            }
        }

        // Depth in world units: 1 unit is about 0.1 m, so 200 is ~20 m, roughly
        // what fills a chase-camera frame. It only scales the translation part -
        // rotation is exact - so raising it is how "too smeary while driving" is
        // dialled back without touching turns.
        static const float s_depth = []()
        {
            const char *env = std::getenv("PS2X_BLUR_DEPTH");
            return env ? static_cast<float>(std::atof(env)) : 200.0f;
        }();

        m_blurWarp = ps2CameraHomography(m_blurPrevCamera, cur, s_depth);
        m_blurPrevCamera = cur;
        blurPass(gl, width, height, destinationFramebuffer);
    }

    void Renderer::blurPass(GL &gl, uint32_t width, uint32_t height, GLuint destinationFramebuffer)
    {
        const Ps2CameraHomography &warp = m_blurWarp;

        // No usable camera (the intro is a cutscene with none) means no motion to
        // smear along: shutter 0 passes the frame through.
        const float shutter = warp.usable ? g_gsModernBlurStrength.load(std::memory_order_relaxed) : 0.0f;

        ensureBlurTargets(gl, width, height);
        {
            static bool s_reported = false;
            if (!s_reported)
            {
                s_reported = true;
                std::cerr << "[gs] motion blur: " << (warp.usable ? "warp" : "no camera") << ", shutter " << shutter
                          << ", " << width << "x" << height << std::endl;
            }
        }
        if (m_blur.id == 0)
        {
            // A compile failure: still get the frame out, unblurred.
            gl.glBlitNamedFramebuffer(m_composeFramebuffer, destinationFramebuffer, 0, 0, static_cast<GLint>(width),
                                      static_cast<GLint>(height), 0, 0, static_cast<GLint>(width),
                                      static_cast<GLint>(height), GL_COLOR_BUFFER_BIT, GL_NEAREST);
            return;
        }
        Program &p = m_blur;
        useProgram(p.id);
        setUniform3f(p, uniform(p, "u_warp0"), warp.m[0], warp.m[1], warp.m[2]);
        setUniform3f(p, uniform(p, "u_warp1"), warp.m[3], warp.m[4], warp.m[5]);
        setUniform3f(p, uniform(p, "u_warp2"), warp.m[6], warp.m[7], warp.m[8]);
        setUniform2f(p, uniform(p, "u_size"), static_cast<float>(width), static_cast<float>(height));
        setUniform1f(p, uniform(p, "u_shutter"), shutter);
        gl.glBindTextureUnit(0, m_composeTexture);
        bindFramebuffer(destinationFramebuffer);
        setViewport(0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height));
        setScissorTest(false);
        setBlend(false);
        setDepthTest(false);
        setColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        bindVao(m_emptyVao);
        gl.glDrawArrays(GL_TRIANGLES, 0, 3);
        gl.glMemoryBarrier(GL_FRAMEBUFFER_BARRIER_BIT | GL_TEXTURE_UPDATE_BARRIER_BIT);
    }

    // Reads the published camera, keeping the previous one. Called once per
    // compose whatever else is enabled: the interpolation deltas are between
    // composed frames, so this must not depend on the blur being on.
    // Seconds on the render thread's steady clock.
    static double interpNow()
    {
        return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    void Renderer::trackCamera(const GSPresentationRequest &request)
    {
        m_interpShifted = false;
        Ps2CameraState cur;
        // The same synthetic camera the blur uses, for testing from a capture
        // (which has no game running to publish a real one).
        static const char *s_fake = std::getenv("PS2X_BLUR_FAKE_CAMERA");
        if (s_fake != nullptr)
        {
            const float yaw = static_cast<float>(std::atof(s_fake)) * static_cast<float>(m_presentIndex) *
                              3.14159265f / 180.0f;
            cur.front[0] = std::cos(yaw);
            cur.front[1] = std::sin(yaw);
            cur.front[2] = 0.0f;
            cur.up[0] = 0.0f;
            cur.up[1] = 0.0f;
            cur.up[2] = 1.0f;
            cur.pos[0] = 0.0f;
            cur.pos[1] = 0.0f;
            cur.pos[2] = 16.0f;
            cur.viewX = 0.7f;
            cur.viewY = 0.525f;
            cur.valid = true;
        }
        else if (request.hasCamera)
        {
            // The camera latched with this very picture, on the game thread.
            cur = request.camera;
        }
        else
        {
            // No camera with the request (a replay): the last published one.
            for (int attempt = 0; attempt < 3; ++attempt)
            {
                const uint64_t before = g_ps2CameraFrame.load(std::memory_order_relaxed);
                cur = g_ps2Camera;
                if (g_ps2CameraFrame.load(std::memory_order_relaxed) == before)
                    break;
            }
        }
        m_requestCamera = cur;
    }

    static bool sameCamera(const Ps2CameraState &a, const Ps2CameraState &b)
    {
        for (int i = 0; i < 3; ++i)
            if (a.front[i] != b.front[i] || a.pos[i] != b.pos[i] || a.up[i] != b.up[i])
                return false;
        return a.viewX == b.viewX && a.viewY == b.viewY && a.valid == b.valid;
    }

    // Frame interpolation pairs each picture with its camera by *picture
    // change*, which the renderer sees exactly (the composed source's drawSeq).
    // VCS draws a new view every 2-4 VBlanks while a picture is composed every
    // VBlank, and the camera that comes with a picture can arrive a compose
    // early or late - pairing by camera change instead made the "previous
    // picture" sometimes already the new one, so the sweep overshot a whole
    // step and snapped back: the jitter.
    //   picture changed -> the old picture and its camera start the pair, and
    //                      the pair waits (pending) for the new picture's camera
    //   pending         -> the first camera that differs is the new picture's,
    //                      early or late (measured: at most one compose late);
    //                      none by the next compose: a still camera
    void Renderer::interpPair(uint64_t contentSeq)
    {
        m_interpShifted = false;
        m_interpPairedNow = false;
        const bool pictureChanged = contentSeq != m_interpContentSeq;
        m_interpContentSeq = contentSeq;
        // PS2X_PICTURE_RATE_LOG=1: new pictures per second, every 2 s.
        static const bool s_rateLog = std::getenv("PS2X_PICTURE_RATE_LOG") != nullptr;
        if (s_rateLog)
        {
            static double s_t0 = interpNow();
            static uint32_t s_pictures = 0;
            s_pictures += pictureChanged ? 1u : 0u;
            const double now = interpNow();
            if (now - s_t0 >= 2.0)
            {
                std::cerr << "[gs] pictures per second: " << s_pictures / (now - s_t0) << " (shadow vertices "
                          << m_shadowVertices.size() << "/" << m_shadowVertices.capacity() << ", vertices "
                          << m_vertices.size() << "/" << m_vertices.capacity() << ")"
                          << std::endl;
                s_t0 = now;
                s_pictures = 0;
            }
        }
        if (pictureChanged)
        {
            m_interpPrevPrevCamera = m_interpPrevCamera;
            m_interpPrevCamera = m_interpCamera; // the camera the old picture was shown with
            m_interpPending = true;
            m_interpPendingComposes = 0;
            m_interpShifted = true;
        }
        if (!m_interpPending)
            return;
        const bool cameraArrived = !sameCamera(m_requestCamera, m_interpPrevCamera);
        if (cameraArrived || ++m_interpPendingComposes > 1)
        {
            m_interpCamera = cameraArrived ? m_requestCamera : m_interpPrevCamera;
            // A cut, or the game snapping the camera round (it recentres by
            // 100+ degrees in a frame or two): warping the old picture across
            // that only smears it. Show plain pictures until the next pair.
            if (cameraArrived)
            {
                const Ps2CameraState &a = m_interpPrevCamera, &b = m_interpCamera;
                const float dot = a.front[0] * b.front[0] + a.front[1] * b.front[1] + a.front[2] * b.front[2];
                const float dx = a.pos[0] - b.pos[0], dy = a.pos[1] - b.pos[1], dz = a.pos[2] - b.pos[2];
                if (dot < 0.9659f /* 15 degrees */ || dx * dx + dy * dy + dz * dz > 9.0f /* 3 units */)
                    m_interpPrevCamera = m_interpCamera;
            }
            m_interpPending = false;
            const double now = interpNow();
            const double gap = now - m_interpPairTime;
            // The interval between game frames, averaged so the sweep has a
            // steady length; a long gap (a load, a pause) is not a frame time.
            if (m_interpHavePrev && gap > 0.004 && gap < 0.25)
                m_interpInterval = std::clamp(m_interpInterval * 0.7 + gap * 0.3, 1.0 / 60.0, 1.0 / 10.0);
            m_interpPairTime = now;
            m_interpHavePrev = m_interpHavePrev || m_interpCamera.valid;
            m_interpPairedNow = cameraArrived;
        }
    }

    // PS2X_GS_PRESENT_SHARE: -1 automatic, 1 forced shared, 0 forced readback.
    // Used by both the present and the synthesis, which must agree on which path
    // is active: the host draws the composed picture at the readback size, so a
    // synthesized frame handed over at the composed size is resampled differently
    // and the picture pulses between the two.
    static int presentShareSetting()
    {
        static const int s_setting = []()
        {
            const char *env = std::getenv("PS2X_GS_PRESENT_SHARE");
            return env != nullptr ? (std::atoi(env) != 0 ? 1 : 0) : -1;
        }();
        return s_setting;
    }

    // The camera at fraction t of the way from prev to cur, and the homography
    // from the previous view to that camera. The synthesized frame is warped
    // *between* the previous and current pictures, never beyond the newest one -
    // extrapolating past it predicts the future, and a camera that accelerates
    // makes the whole picture wobble around the static HUD.
    static bool interpolateCameraHomography(const Ps2CameraState &prev, const Ps2CameraState &cur, float t,
                                            float depth, float out[9], float back[9])
    {
        // Basis rows (right, up, front), the same convention as ps2CameraHomography.
        const auto basis = [](const Ps2CameraState &c, float R[9]) -> bool
        {
            const float f[3] = {c.front[0], c.front[1], c.front[2]};
            const float u[3] = {c.up[0], c.up[1], c.up[2]};
            float r[3] = {f[1] * u[2] - f[2] * u[1], f[2] * u[0] - f[0] * u[2], f[0] * u[1] - f[1] * u[0]};
            const float rl = std::sqrt(r[0] * r[0] + r[1] * r[1] + r[2] * r[2]);
            const float fl = std::sqrt(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
            if (!(rl > 1e-4f) || !(fl > 1e-4f))
                return false;
            for (int i = 0; i < 3; ++i)
            {
                r[i] /= rl;
                R[6 + i] = f[i] / fl;
            }
            R[3] = r[1] * R[8] - r[2] * R[7];
            R[4] = r[2] * R[6] - r[0] * R[8];
            R[5] = r[0] * R[7] - r[1] * R[6];
            R[0] = r[0];
            R[1] = r[1];
            R[2] = r[2];
            return true;
        };
        float Rp[9], Rc[9];
        if (!basis(prev, Rp) || !basis(cur, Rc))
            return false;
        // S = Rp * Rc^T maps the current frame into the previous one; the
        // camera's step from prev to cur is S^T. Walk t of that step from prev.
        float S[9];
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j)
                S[i * 3 + j] = Rp[i * 3] * Rc[j * 3] + Rp[i * 3 + 1] * Rc[j * 3 + 1] + Rp[i * 3 + 2] * Rc[j * 3 + 2];
        const float cosA = std::clamp((S[0] + S[4] + S[8] - 1.0f) * 0.5f, -1.0f, 1.0f);
        const float ang = std::acos(cosA);
        if (ang < 1e-4f)
            return false; // barely moving: the blend below is exact enough
        const float s = 0.5f / std::sin(ang);
        const float ax = (S[7] - S[5]) * s, ay = (S[2] - S[6]) * s, az = (S[3] - S[1]) * s;
        // R = Rot(axis, -t*ang) * Rp
        const float th = -t * ang;
        const float c = std::cos(th), sn = std::sin(th), ic = 1.0f - c;
        const float Rot[9] = {c + ax * ax * ic,     ax * ay * ic - az * sn, ax * az * ic + ay * sn,
                              ay * ax * ic + az * sn, c + ay * ay * ic,      ay * az * ic - ax * sn,
                              az * ax * ic - ay * sn, az * ay * ic + ax * sn, c + az * az * ic};
        float Ri[9];
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j)
                Ri[i * 3 + j] = Rot[i * 3] * Rp[j] + Rot[i * 3 + 1] * Rp[3 + j] + Rot[i * 3 + 2] * Rp[6 + j];
        Ps2CameraState mid = prev;
        for (int i = 0; i < 3; ++i)
        {
            mid.front[i] = Ri[6 + i];
            mid.up[i] = Ri[3 + i];
            mid.pos[i] = prev.pos[i] + t * (cur.pos[i] - prev.pos[i]);
        }
        // The shader samples the source at q for each output pixel, so it needs
        // the mapping output(mid) -> source(prev). (a, b) maps b -> a, so that is
        // (prev, mid) - not (mid, prev), which is its inverse. The inverse is the
        // identity at t = 0, which is why a still camera looked right and every
        // motion went the wrong way.
        const Ps2CameraHomography hm = ps2CameraHomography(prev, mid, depth);
        const Ps2CameraHomography hb = ps2CameraHomography(cur, mid, depth); // output(mid) -> newest
        if (!hm.usable || !hb.usable)
            return false;
        const float inv = hm.m[8] != 0.0f ? 1.0f / hm.m[8] : 1.0f;
        const float invB = hb.m[8] != 0.0f ? 1.0f / hb.m[8] : 1.0f;
        for (int i = 0; i < 9; ++i)
        {
            out[i] = hm.m[i] * inv;
            back[i] = hb.m[i] * invB;
        }
        return true;
    }

}

// The same math for the host-side interpolation (ps2_host_interp.cpp).
bool ps2InterpolateCameraHomography(const Ps2CameraState &prev, const Ps2CameraState &cur, float t, float depth,
                                    float out[9], float back[9])
{
    return gsgpu::interpolateCameraHomography(prev, cur, t, depth, out, back);
}

namespace gsgpu
{
    // PS2X_INTERP_ALIGN=1: at a new game frame, how well does the previous
    // picture warped fully (t=1) to the new camera match the new picture? With
    // the camera paired to the right picture, the warp should beat the unwarped
    // picture; if the camera runs a frame ahead, warping with the pair one frame
    // earlier wins instead. Mean |luma| difference over the central 60%.
    void Renderer::interpAlignCheck()
    {
        static uint64_t s_n = 0;
        if ((++s_n % 4u) != 0u || m_prevComposedTexture == 0 || m_lastComposedTexture == 0 || !m_interpHavePrev ||
            !m_interpPrevCamera.valid || !m_interpCamera.valid)
            return;
        GL &gl = m_context.gl;
        const auto read = [&](GLuint texture, uint32_t w, uint32_t h, std::vector<uint8_t> &out)
        {
            out.assign(size_t(w) * h * 4u, 0u);
            gl.glGetTextureSubImage(texture, 0, 0, 0, 0, static_cast<GLsizei>(w), static_cast<GLsizei>(h), 1, GL_RGBA,
                                    GL_UNSIGNED_BYTE, static_cast<GLsizei>(out.size()), out.data());
        };
        const auto luma = [](const std::vector<uint8_t> &img, uint32_t w, uint32_t h, float u, float v)
        {
            const uint32_t x = std::min(w - 1u, static_cast<uint32_t>(u * w));
            const uint32_t y = std::min(h - 1u, static_cast<uint32_t>(v * h));
            const uint8_t *p = img.data() + (size_t(y) * w + x) * 4u;
            return 0.299f * p[0] + 0.587f * p[1] + 0.114f * p[2];
        };
        const uint32_t w = m_lastComposedWidth, h = m_lastComposedHeight;
        std::vector<uint8_t> cur, prev, warped;
        read(m_lastComposedTexture, w, h, cur);
        read(m_prevComposedTexture, m_prevComposedWidth, m_prevComposedHeight, prev);
        const auto error = [&](const std::vector<uint8_t> &img, uint32_t iw, uint32_t ih)
        {
            double sum = 0.0;
            int n = 0;
            for (int j = 0; j < 48; ++j)
                for (int i = 0; i < 64; ++i)
                {
                    const float u = 0.2f + 0.6f * (i + 0.5f) / 64.0f, v = 0.2f + 0.6f * (j + 0.5f) / 48.0f;
                    sum += std::fabs(luma(img, iw, ih, u, v) - luma(cur, w, h, u, v));
                    ++n;
                }
            return sum / n;
        };
        const double eIdentity = error(prev, m_prevComposedWidth, m_prevComposedHeight);
        const auto warpError = [&]() -> double
        {
            uint32_t sw = 0, sh = 0;
            const GLuint synth = synthesizeHostFrame(1.0f, sw, sh);
            if (synth == 0 || sw == 0 || sh == 0)
                return -1.0;
            read(synth, sw, sh, warped);
            return error(warped, sw, sh);
        };
        const double eNow = warpError();
        // PS2X_INTERP_DUMP_PAIR=<prefix>: once, the previous picture, the frame
        // halfway between, and the newest picture as PPMs (a visual check).
        if (const char *prefix = std::getenv("PS2X_INTERP_DUMP_PAIR"))
        {
            static int s_dumped = 0;
            const float yawStep = std::fabs(std::atan2(m_interpCamera.front[1], m_interpCamera.front[0]) -
                                            std::atan2(m_interpPrevCamera.front[1], m_interpPrevCamera.front[0]));
            if (s_dumped < 1 && yawStep > 0.02f && yawStep < 0.5f)
            {
                ++s_dumped;
                const auto writePpm = [&](const std::string &path, const std::vector<uint8_t> &img, uint32_t iw, uint32_t ih)
                {
                    if (FILE *f = std::fopen(ps2x::narrow(path).c_str(), "wb"))
                    {
                        std::fprintf(f, "P6\n%u %u\n255\n", iw, ih);
                        for (uint32_t y = 0; y < ih; ++y)
                            for (uint32_t x = 0; x < iw; ++x)
                                std::fwrite(img.data() + (size_t(ih - 1u - y) * iw + x) * 4u, 1, 3, f);
                        std::fclose(f);
                    }
                };
                writePpm(std::string(prefix) + "_prev.ppm", prev, m_prevComposedWidth, m_prevComposedHeight);
                writePpm(std::string(prefix) + "_next.ppm", cur, w, h);
                uint32_t sw = 0, sh = 0;
                const GLuint mid = synthesizeHostFrame(0.5f, sw, sh);
                if (mid != 0)
                {
                    read(mid, sw, sh, warped);
                    writePpm(std::string(prefix) + "_mid.ppm", warped, sw, sh);
                }
                for (int i = 0; i < 2 && m_interpMask[i] != 0; ++i)
                {
                    std::vector<uint8_t> m(size_t(m_interpMaskWidth) * m_interpMaskHeight);
                    gl.glGetTextureSubImage(m_interpMask[i], 0, 0, 0, 0, static_cast<GLsizei>(m_interpMaskWidth),
                                            static_cast<GLsizei>(m_interpMaskHeight), 1, GL_RED, GL_UNSIGNED_BYTE,
                                            static_cast<GLsizei>(m.size()), m.data());
                    size_t on = 0;
                    for (uint8_t v : m)
                        on += v != 0;
                    if (FILE *f = std::fopen((std::string(prefix) + "_mask" + std::to_string(i) + ".pgm").c_str(), "wb"))
                    {
                        std::fprintf(f, "P5\n%u %u\n255\n", m_interpMaskWidth, m_interpMaskHeight);
                        for (uint32_t y = 0; y < m_interpMaskHeight; ++y)
                            std::fwrite(m.data() + size_t(m_interpMaskHeight - 1u - y) * m_interpMaskWidth, 1, m_interpMaskWidth, f);
                        std::fclose(f);
                    }
                    std::cerr << "[interp] mask[" << i << "] (" << (i == m_interpMaskCur ? "newest" : "previous")
                              << ") " << m_interpMaskWidth << "x" << m_interpMaskHeight << " set=" << on << std::endl;
                }
                {
                    Target *mt = m_overlayTarget;
                    std::cerr << "[interp] overlayTarget=" << (mt ? mt->block : 0u) << " maskTex=" << (mt ? mt->maskTexture : 0u)
                              << " maskEnabled=" << m_maskEnabled << std::endl;
                }
                std::cerr << "[interp] dumped a pair, yaw step " << yawStep * 57.29578f << " deg" << std::endl;
            }
        }
        // FOV scale sweep (and the reversed direction): which projection makes
        // the warp match the new picture best?
        {
            const Ps2CameraState savedPrev = m_interpPrevCamera, savedCur = m_interpCamera;
            static const float kScales[] = {0.5f, 0.7f, 0.85f, 1.0f, 1.2f, 1.4f, 2.0f};
            std::ostringstream line;
            line << "[alignfov]";
            for (float scale : kScales)
            {
                m_interpPrevCamera.viewX = savedPrev.viewX * scale;
                m_interpPrevCamera.viewY = savedPrev.viewY * scale;
                m_interpCamera.viewX = savedCur.viewX * scale;
                m_interpCamera.viewY = savedCur.viewY * scale;
                line << " s" << scale << "=" << warpError();
            }
            m_interpPrevCamera = savedCur;
            m_interpCamera = savedPrev;
            line << " reversed=" << warpError() << " viewX=" << savedCur.viewX << " viewY=" << savedCur.viewY;
            m_interpPrevCamera = savedPrev;
            m_interpCamera = savedCur;
            std::cerr << line.str() << std::endl;
        }
        double eEarlier = -1.0;
        if (m_interpPrevPrevCamera.valid)
        {
            const Ps2CameraState savedPrev = m_interpPrevCamera, savedCur = m_interpCamera;
            m_interpCamera = m_interpPrevCamera;
            m_interpPrevCamera = m_interpPrevPrevCamera;
            eEarlier = warpError();
            m_interpPrevCamera = savedPrev;
            m_interpCamera = savedCur;
        }
        const float yaw = std::atan2(m_interpCamera.front[1], m_interpCamera.front[0]) -
                          std::atan2(m_interpPrevCamera.front[1], m_interpPrevCamera.front[0]);
        std::cerr << "[align] identity=" << eIdentity << " warpNow=" << eNow << " warpEarlierPair=" << eEarlier
                  << " yawStepDeg=" << yaw * 57.29578f << std::endl;
        invalidateGlState();
    }

    // Warps the last composed frame forward by half the last camera motion and
    // writes it into m_synthTexture. Overlays are copied, not warped: the HUD is
    // identical in the two pictures it sits between, so moving it would be wrong.
    // Returns the texture, or 0 if it cannot make one.
    static float cameraYawDeg(const Ps2CameraState &c)
    {
        return std::atan2(c.front[1], c.front[0]) * 57.29578f;
    }

    // ------------------------------------------- interpolation by geometry
    //
    // After dreamcomp: the GS receives screen-space vertices, so the frame
    // between two game frames is the newer frame's own GS stream replayed with
    // each primitive's vertices blended halfway towards where the same
    // primitive was in the older frame. The render thread records each frame's
    // stream; when a frame ends it snapshots local memory on the GPU (a 4 MiB
    // copy) and hands the pair to a worker - a second renderer on its own
    // thread and GL context - which pairs the primitives, replays the frame
    // from the snapshot and composes the display. The render thread's own cost
    // stays a recording and a buffer copy (a replay costs about what drawing the
    // frame did: LCS streams nearly every texture through a small cache, ~7,000
    // transfers a frame, so the stream cannot be shortened).

    int Renderer::geomMode() const
    {
        // 1: lockstep (each batch drawn twice, see drawShadowBatch); 2: the
        // worker replay (too slow to keep up: 40-50 ms a frame on LCS). Opt-in.
        static const int s_mode = []()
        {
            const char *env = std::getenv("PS2X_INTERP_GEOM");
            return env != nullptr ? std::clamp(std::atoi(env), 0, 2) : 0;
        }();
        return (s_mode != 0 && !m_isGeomWorker && g_gsFrameInterp.load(std::memory_order_relaxed)) ? s_mode : 0;
    }

    bool Renderer::geomInterp() const
    {
        return geomMode() != 0;
    }

    namespace
    {
        uint64_t mix64(uint64_t h, uint64_t v)
        {
            h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
            return h;
        }
        uint64_t stateIdentity(const GSDrawState &s)
        {
            const GSContext &c = s.context;
            uint64_t h = 0;
            h = mix64(h, c.frame.fbp | (uint64_t(c.frame.psm) << 32));
            h = mix64(h, c.zbuf.zbp | (uint64_t(c.zbuf.zmask) << 32));
            // Not the texture's address: LCS streams textures through a cache
            // and the same mesh's texture lands somewhere else each frame.
            h = mix64(h, uint64_t(c.tex0.psm) | (uint64_t(c.tex0.tw) << 8) | (uint64_t(c.tex0.th) << 16));
            h = mix64(h, uint64_t(s.prim.type) | (uint64_t(s.prim.tme) << 8) | (uint64_t(s.prim.abe) << 9) |
                             (uint64_t(s.prim.fst) << 10) | (uint64_t(s.prim.fge) << 11));
            h = mix64(h, c.test);
            h = mix64(h, c.alpha);
            return h;
        }
        // The identity of one primitive: its state and where its texture is
        // sampled (or, untextured, its colours) - the same triangle of the same
        // mesh has the same texture coordinates from frame to frame, wherever it
        // is drawn.
        uint64_t primIdentity(uint64_t stateHash, const GSDrawState &s, const GSVertex *v, uint8_t count)
        {
            uint64_t h = mix64(stateHash, count);
            for (uint8_t i = 0; i < count; ++i)
            {
                if (s.prim.tme)
                {
                    if (s.prim.fst)
                        h = mix64(h, v[i].u | (uint64_t(v[i].v) << 16));
                    else
                    {
                        const float q = v[i].q != 0.0f ? v[i].q : 1.0f;
                        const int64_t su = static_cast<int64_t>(std::lround(double(v[i].s / q) * 4096.0));
                        const int64_t tv = static_cast<int64_t>(std::lround(double(v[i].t / q) * 4096.0));
                        h = mix64(h, uint64_t(su) ^ (uint64_t(tv) << 32));
                    }
                }
                else
                    h = mix64(h, v[i].r | (uint32_t(v[i].g) << 8) | (uint32_t(v[i].b) << 16) | (uint32_t(v[i].a) << 24));
            }
            return h;
        }
        uint64_t s_recStateHash = 0;
        constexpr float kLsCell = 256.0f;
        int32_t lsCell(float v) { return static_cast<int32_t>(std::floor(v * (1.0f / kLsCell))); }
        uint64_t lsCellHash(uint64_t key, int32_t cx, int32_t cy)
        {
            return mix64(mix64(key, static_cast<uint32_t>(cx)), static_cast<uint32_t>(cy));
        }
        uint64_t s_recBoundaries = 0, s_recPictures = 0;
        uint32_t s_recDisplayFbp[2] = {~0u, ~0u};
        bool s_recSawDisplay = false;
        bool geomLog()
        {
            static const bool s_log = std::getenv("PS2X_INTERP_GEOM_LOG") != nullptr;
            return s_log;
        }
    }

    void Renderer::geomRecordPrim(const GSDrawState &state, const GSVertex *vertices, uint8_t count, bool stateChanged)
    {
        // A frame ends with its last draws into the displayed buffer (the copy
        // of the scene and the HUD); the first draw anywhere else after those
        // starts the next frame. (The depth clear is too late: LCS draws the
        // distant city before it.)
        const uint32_t fbp = state.context.frame.fbp;
        const bool toDisplay = fbp == s_recDisplayFbp[0] || fbp == s_recDisplayFbp[1];
        if (toDisplay)
            s_recSawDisplay = true;
        else if (s_recSawDisplay)
        {
            s_recSawDisplay = false;
            if (m_recFramePrims >= 64u)
                geomFrameEnded();
        }
        if (stateChanged || m_recStatePending || m_rec.states.empty())
        {
            m_rec.states.push_back(state);
            s_recStateHash = stateIdentity(state);
            m_recStatePending = false;
        }
        RecCmd c;
        c.type = RecPrim;
        c.count = std::min<uint8_t>(count, 3u);
        c.state = static_cast<uint32_t>(m_rec.states.size() - 1u);
        std::copy(vertices, vertices + c.count, c.v.begin());
        c.key = primIdentity(s_recStateHash, state, vertices, c.count);
        m_rec.cmds.push_back(c);
        ++m_rec.prims;
        ++m_recFramePrims;
        if (m_rec.cmds.size() >= 2048u)
            geomFlushChunk();
    }

    // Hands what has been recorded so far to the worker (a self-contained
    // chunk: its own states, palettes, transfers and image data).
    void Renderer::geomFlushChunk()
    {
        if (m_rec.cmds.empty())
            return;
        if (m_geomStream)
        {
            {
                std::lock_guard<std::mutex> lock(m_geomMutex);
                m_geomStream->chunks.push_back(std::move(m_rec));
            }
            m_geomCv.notify_one();
        }
        m_rec = Recording{};
        m_recStatePending = true;
    }

    void Renderer::geomFrameEnded()
    {
        ++s_recBoundaries;
        geomFlushChunk();
        m_recFramePrims = 0;
        s_recSawDisplay = false;
        ++m_geomEndedSeq;
        if (m_geomStream)
        {
            {
                std::lock_guard<std::mutex> lock(m_geomMutex);
                m_geomStream->done = true;
            }
            m_geomCv.notify_one();
            m_geomStream.reset();
        }
        static const bool s_noWorker = std::getenv("PS2X_INTERP_GEOM_NOWORKER") != nullptr; // test aid
        if (s_noWorker || !m_geomHaveRequest || !m_context.sharedWithHost() || m_geomWorkerFailed.load())
            return;
        if (!m_geomThread.joinable())
            startGeomWorker();

        // The next frame starts here: local memory as it is now is where its
        // replay starts (GPU to GPU), and its commands follow as it draws.
        GL &gl = m_context.gl;
        flushBatch();
        syncOverlayHome();
        flushPendingUpload();
        const int slot = m_geomSnapNext;
        m_geomSnapNext = (m_geomSnapNext + 1) % kGeomSnaps;
        if (m_geomSnap[slot] == 0)
        {
            gl.glCreateBuffers(1, &m_geomSnap[slot]);
            gl.glNamedBufferStorage(m_geomSnap[slot], kLocalMemoryBytes, nullptr, 0);
        }
        gl.glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT | GL_SHADER_STORAGE_BARRIER_BIT);
        gl.glCopyNamedBufferSubData(m_vramBuffer, m_geomSnap[slot], 0, 0, kLocalMemoryBytes);
        auto stream = std::make_shared<GeomStream>();
        stream->fence = gl.glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        gl.glFlush();
        stream->snapshot = m_geomSnap[slot];
        stream->request = m_geomRequest;
        stream->seq = m_geomEndedSeq + 1u; // the frame that ends next
        m_geomStream = stream;
        {
            std::lock_guard<std::mutex> lock(m_geomMutex);
            m_geomStreams.push_back(std::move(stream));
        }
        m_geomCv.notify_one();
    }

    void Renderer::startGeomWorker()
    {
        m_geomStop = false;
        m_geomThread = std::thread([this]()
        {
            ThreadNaming::SetCurrentThreadName("GsGeomInterp");
            std::vector<uint8_t> vram(kLocalMemoryBytes, 0u);
            std::unique_ptr<Renderer> worker = std::make_unique<Renderer>();
            worker->m_isGeomWorker = true;
            if (!worker->m_gpu || !worker->m_context.sharedWithHost())
            {
                std::cerr << "[interp:geom] no shared GL context for the worker; interpolation by geometry off" << std::endl;
                m_geomWorkerFailed.store(true);
                return;
            }
            worker->initialize(vram.data(), kLocalMemoryBytes);
            std::cerr << "[interp:geom] worker ready" << std::endl;
            for (;;)
            {
                std::shared_ptr<GeomStream> stream;
                {
                    std::unique_lock<std::mutex> lock(m_geomMutex);
                    m_geomCv.wait(lock, [this]() { return m_geomStop || !m_geomStreams.empty(); });
                    if (m_geomStop)
                        break;
                    // Behind: skip to the newest frame (its pair will be with a
                    // frame it did not see, so it only seeds the next one).
                    while (m_geomStreams.size() > 1u)
                    {
                        if (m_geomStreams.front()->fence != nullptr)
                            worker->m_context.gl.glDeleteSync(reinterpret_cast<GLsync>(m_geomStreams.front()->fence));
                        m_geomStreams.pop_front();
                    }
                    stream = std::move(m_geomStreams.front());
                    m_geomStreams.pop_front();
                }
                worker->geomWorkerStream(*this, *stream);
            }
            worker.reset(); // its GL objects die with its context, on this thread
        });
    }

    void Renderer::stopGeomWorker()
    {
        if (!m_geomThread.joinable())
            return;
        {
            std::lock_guard<std::mutex> lock(m_geomMutex);
            m_geomStop = true;
        }
        m_geomCv.notify_all();
        m_geomThread.join();
    }

    void Renderer::geomOnPictureChange()
    {
        static const bool s_pic2 = std::getenv("PS2X_INTERP_GEOM_PIC2") != nullptr; // test aid
        if (geomMode() == 1 && !s_pic2)
        {
            m_geomShownSeq = ++m_geomEndedSeq;
            {
                // The interval between pictures, measured here (the camera-based
                // one waits for camera changes, which a still view never has).
                const double now = interpNow();
                const double gap = now - m_geomPairTime;
                if (gap > 0.004 && gap < 0.25)
                    m_geomInterval = std::clamp(m_geomInterval * 0.8 + gap * 0.2, 1.0 / 120.0, 1.0 / 15.0);
                m_geomPairTime = now;
            }
            // The in-between frame is the shadow targets' display, finished
            // together with the real one - when the frame was drawn paired
            // (in a menu or a load there are no frames to pair).
            uint32_t width = 0, height = 0;
            const auto tc0 = std::chrono::steady_clock::now();
            static const bool s_noCompose = std::getenv("PS2X_INTERP_GEOM_NOCOMPOSE") != nullptr; // test aid
            const bool drawn = m_lsShadowDraws != 0u && !s_noCompose;
            m_lsShadowDraws = 0;
            static const bool s_composeReal = std::getenv("PS2X_INTERP_GEOM_COMPOSE_REAL") != nullptr; // test aid
            if (drawn && geomCompose(m_geomRequest, width, height, !s_composeReal) && width != 0u && height != 0u)
            {
                GL &gl = m_context.gl;
                ensureSynthRing(width, height);
                m_synthIndex = (m_synthIndex + 1) % kSynthRing;
                setScissorTest(false);
                gl.glBlitNamedFramebuffer(m_geomFramebuffer, m_synthFramebuffer[m_synthIndex], 0, 0,
                                          static_cast<GLint>(width), static_cast<GLint>(height), 0, 0,
                                          static_cast<GLint>(width), static_cast<GLint>(height), GL_COLOR_BUFFER_BIT,
                                          GL_NEAREST);
                gl.glMemoryBarrier(GL_FRAMEBUFFER_BARRIER_BIT | GL_TEXTURE_UPDATE_BARRIER_BIT);
                // The host shows it only once the GPU has drawn it: sampling it
                // earlier made the host wait for everything queued before it
                // (spikes of ~90 ms).
                {
                    std::lock_guard<std::mutex> lock(m_geomMutex);
                    if (m_geomMidFence[1] != nullptr)
                        gl.glDeleteSync(reinterpret_cast<GLsync>(m_geomMidFence[1]));
                    m_geomMidFence[1] = m_geomMidFence[0];
                    m_geomMidFence[0] = gl.glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
                }
                gl.glFlush(); // the host draws it from its own context
                std::lock_guard<std::mutex> lock(m_geomMutex);
                static const bool s_noPublish = std::getenv("PS2X_INTERP_GEOM_NOPUBLISH") != nullptr; // test aid
                m_geomPubTexture = s_noPublish ? 0u : m_synthTexture[m_synthIndex];
                m_geomPubFence = nullptr;
                m_geomPubWidth = width;
                m_geomPubHeight = height;
                m_geomPubSeq = m_geomShownSeq;
            }
            return;
        }
        ++s_recPictures;
        // The frame's draws into the display are done and the next has not
        // started: it ends here.
        if (s_recSawDisplay && m_recFramePrims >= 64u)
            geomFrameEnded();
        m_geomShownSeq = m_geomEndedSeq;
        m_geomPairTime = interpNow();
    }

    // Worker side: replays one frame as its commands arrive, each paired
    // primitive halfway between its position in the previous frame and its
    // own, and publishes the composed display to `owner`.
    void Renderer::geomWorkerStream(Renderer &owner, GeomStream &stream)
    {
        GL &gl = m_context.gl;
        using GeomClock = std::chrono::steady_clock;
        const auto tStart = GeomClock::now();
        if (stream.fence != nullptr)
        {
            GLsync fence = reinterpret_cast<GLsync>(stream.fence);
            gl.glClientWaitSync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull);
            gl.glDeleteSync(fence);
            stream.fence = nullptr;
        }
        const auto tFence = GeomClock::now();
        // Start from local memory as the frame found it, every target stale.
        flushBatch();
        gl.glCopyNamedBufferSubData(stream.snapshot, m_vramBuffer, 0, 0, kLocalMemoryBytes);
        gl.glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT | GL_SHADER_STORAGE_BARRIER_BIT);
        gl.glGetNamedBufferSubData(m_vramBuffer, 0, kLocalMemoryBytes, m_vram);
        const auto tCopied = GeomClock::now();
        double waitChunks = 0.0, tUpload = 0.0, tClut = 0.0;
        std::fill(m_pageCpuStale.begin(), m_pageCpuStale.end(), uint8_t{0});
        forgetUploads();
        m_lastClutValid = false;
        m_transferState = {};
        m_transferState.direction = 3u;
        m_cpuTransfer = false;
        for (auto &target : m_targets)
        {
            target->dirtyY0 = ~0u;
            target->dirtyY1 = 0;
            if (target->usedRows != 0u)
            {
                target->staleY0 = 0u;
                target->staleY1 = target->usedRows - 1u;
            }
        }
        m_textureSourceTarget = nullptr;
        m_drawColor = m_drawDepth = nullptr;
        m_haveKey = false;
        m_submitKeyValid = false;
        invalidateGlState();

        static const float s_maxJump = []()
        {
            const char *env = std::getenv("PS2X_INTERP_GEOM_JUMP");
            return env ? static_cast<float>(std::atof(env)) : 96.0f;
        }();
        static const float s_t = []()
        {
            const char *env = std::getenv("PS2X_INTERP_GEOM_T");
            return env ? std::clamp(static_cast<float>(std::atof(env)), 0.0f, 1.0f) : 0.5f;
        }();
        const float t = s_t, u = 1.0f - t;
        // The previous frame, for pairing: only if it is the one right before.
        const bool pairable = m_wPrevSeq + 1u == stream.seq && !m_wPrev.empty();
        std::vector<uint8_t> used(pairable ? m_wPrev.size() : 0u, 0u);
        std::vector<RecCmd> seen; // this frame's primitives, the next frame's pairing source
        seen.reserve(m_wPrev.size() + 1024u);
        uint32_t prims = 0, matched = 0;
        GSVertex v[3];
        for (;;)
        {
            Recording chunk;
            const auto tw0 = GeomClock::now();
            {
                std::unique_lock<std::mutex> lock(owner.m_geomMutex);
                owner.m_geomCv.wait(lock, [&]() { return owner.m_geomStop || stream.done || !stream.chunks.empty(); });
                if (owner.m_geomStop)
                    return;
                if (stream.chunks.empty())
                    break; // done
                chunk = std::move(stream.chunks.front());
                stream.chunks.pop_front();
            }
            waitChunks += std::chrono::duration<double, std::milli>(GeomClock::now() - tw0).count();
            bool stateChanged = true;
            uint32_t lastState = ~0u;
            for (const RecCmd &c : chunk.cmds)
            {
                switch (c.type)
                {
                case RecPrim:
                {
                    if (c.state != lastState)
                    {
                        stateChanged = true;
                        lastState = c.state;
                    }
                    ++prims;
                    std::copy(c.v.begin(), c.v.begin() + c.count, v);
                    if (pairable)
                    {
                        // The nearest free primitive with the same identity
                        // (instances of one mesh share it).
                        int32_t best = -1;
                        float bestDist = 0.0f;
                        uint32_t scanned = 0;
                        for (int32_t k = m_wHead[c.key & m_wMask]; k >= 0 && scanned < 32u; k = m_wNext[static_cast<size_t>(k)])
                        {
                            const RecCmd &p = m_wPrev[static_cast<size_t>(k)];
                            if (p.key != c.key || used[static_cast<size_t>(k)])
                                continue;
                            ++scanned;
                            const float dx = p.v[0].x - c.v[0].x, dy = p.v[0].y - c.v[0].y;
                            const float d = dx * dx + dy * dy;
                            if (best < 0 || d < bestDist)
                            {
                                best = k;
                                bestDist = d;
                            }
                        }
                        if (best >= 0)
                        {
                            used[static_cast<size_t>(best)] = 1u;
                            ++matched;
                            const RecCmd &p = m_wPrev[static_cast<size_t>(best)];
                            float jump = 0.0f;
                            for (uint8_t k = 0; k < c.count; ++k)
                                jump = std::max(jump, std::max(std::fabs(c.v[k].x - p.v[k].x), std::fabs(c.v[k].y - p.v[k].y)));
                            if (jump <= s_maxJump)
                            {
                                for (uint8_t k = 0; k < c.count; ++k)
                                {
                                    v[k].x = p.v[k].x + (c.v[k].x - p.v[k].x) * t;
                                    v[k].y = p.v[k].y + (c.v[k].y - p.v[k].y) * t;
                                    v[k].z = p.v[k].z * double(u) + c.v[k].z * double(t);
                                }
                            }
                        }
                    }
                    seen.push_back(c);
                    submitPrimitive(chunk.states[c.state], v, c.count, stateChanged);
                    stateChanged = false;
                    break;
                }
                case RecClut:
                {
                    const auto t0 = GeomClock::now();
                    loadClut(chunk.cluts[c.a].first, chunk.cluts[c.a].second);
                    tClut += std::chrono::duration<double, std::milli>(GeomClock::now() - t0).count();
                    stateChanged = true; // the batch key follows the palette
                    break;
                }
                case RecTransfer:
                {
                    const auto t0 = GeomClock::now();
                    beginTransfer(chunk.transfers[c.a]);
                    tUpload += std::chrono::duration<double, std::milli>(GeomClock::now() - t0).count();
                    break;
                }
                case RecUpload:
                {
                    const auto t0 = GeomClock::now();
                    uploadImage(chunk.data.data() + c.a, c.b);
                    tUpload += std::chrono::duration<double, std::milli>(GeomClock::now() - t0).count();
                    break;
                }
                }
            }
        }
        flushBatch();
        const auto tReplayed = GeomClock::now();

        // This frame becomes the pairing source for the next.
        m_wPrev = std::move(seen);
        m_wPrevSeq = stream.seq;
        uint32_t cap = 1024u;
        while (cap < m_wPrev.size() * 2u)
            cap <<= 1;
        m_wMask = cap - 1u;
        m_wHead.assign(cap, -1);
        m_wNext.assign(m_wPrev.size(), -1);
        for (size_t i = 0; i < m_wPrev.size(); ++i)
        {
            const size_t h = m_wPrev[i].key & m_wMask;
            m_wNext[i] = m_wHead[h];
            m_wHead[h] = static_cast<int32_t>(i);
        }

        const float ratio = prims != 0u ? static_cast<float>(matched) / static_cast<float>(prims) : 0.0f;
        static uint64_t s_frames = 0;
        const bool log = geomLog() && (s_frames++ % 60u) == 0u;
        if (!pairable || ratio < 0.5f)
        {
            if (log)
                std::cerr << "[interp:geom] frame " << stream.seq << ": " << (pairable ? "only " : "no pair, ")
                          << int(ratio * 100.0f) << "% paired, no in-between frame" << std::endl;
            return; // a cut, a load, a menu, or a frame skipped
        }
        uint32_t width = 0, height = 0;
        if (!geomCompose(stream.request, width, height, false) || width == 0u || height == 0u)
            return;
        ensureSynthRing(width, height);
        m_synthIndex = (m_synthIndex + 1) % kSynthRing;
        setScissorTest(false);
        gl.glBlitNamedFramebuffer(m_geomFramebuffer, m_synthFramebuffer[m_synthIndex], 0, 0, static_cast<GLint>(width),
                                  static_cast<GLint>(height), 0, 0, static_cast<GLint>(width), static_cast<GLint>(height),
                                  GL_COLOR_BUFFER_BIT, GL_NEAREST);
        // Done when the GPU gets there: the render thread checks the fence
        // before handing it to the host.
        if (m_synthFence[m_synthIndex] != nullptr)
            gl.glDeleteSync(reinterpret_cast<GLsync>(m_synthFence[m_synthIndex]));
        GLsync done = gl.glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        m_synthFence[m_synthIndex] = done;
        gl.glFlush();
        if (log)
            std::cerr << "[interp:geom] frame " << stream.seq << ": " << prims << " primitives, " << int(ratio * 100.0f)
                      << "% paired; ms: fence " << std::chrono::duration<double, std::milli>(tFence - tStart).count()
                      << " copy " << std::chrono::duration<double, std::milli>(tCopied - tFence).count()
                      << " waiting for chunks " << waitChunks << " uploads " << tUpload << " cluts " << tClut
                      << " total " << std::chrono::duration<double, std::milli>(tReplayed - tStart).count() << std::endl;
        std::lock_guard<std::mutex> lock(owner.m_geomMutex);
        owner.m_geomPubTexture = m_synthTexture[m_synthIndex];
        owner.m_geomPubFence = done;
        owner.m_geomPubWidth = width;
        owner.m_geomPubHeight = height;
        owner.m_geomPubSeq = stream.seq;
    }

    // ---- lockstep

    std::atomic<uint32_t> g_gsGeomDisplayFbp[2] = {~0u, ~0u};

    namespace
    {
        // GS positions are 1/16 px fixed point underneath: exact matches.
        inline uint32_t cornerKey(float x, float y)
        {
            const uint32_t ix = static_cast<uint32_t>(static_cast<int32_t>(x * 16.0f)) & 0xffffu;
            const uint32_t iy = static_cast<uint32_t>(static_cast<int32_t>(y * 16.0f)) & 0xffffu;
            return ((ix << 16) | iy) | 1u; // never 0
        }
        inline size_t cornerSlot(float x, float y)
        {
            return (cornerKey(x, y) * 2654435761u) >> 14; // 18 bits
        }
    }

    void GeomPairer::CamFit::add(const double v[4], const double target[4])
    {
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 4; ++c)
            {
                n[r * 4 + c] += v[r] * v[c];
                b[r * 4 + c] += v[r] * target[c];
            }
        ++count;
    }

    // Least squares for a (target_r = sum_c a[r*4+c] * v_c): Gaussian
    // elimination on the normal equations, with a little ridge.
    bool GeomPairer::CamFit::solve()
    {
        if (count < 12u)
            return false;
        if (ok && count < solvedAt * 2u)
            return true; // recent enough
        double m[4][8];
        double trace = 0.0;
        for (int r = 0; r < 4; ++r)
            trace += n[r * 4 + r];
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 4; ++c)
            {
                m[r][c] = n[r * 4 + c] + (r == c ? trace * 1e-12 : 0.0);
                m[r][4 + c] = b[r * 4 + c];
            }
        for (int col = 0; col < 4; ++col)
        {
            int piv = col;
            for (int r = col + 1; r < 4; ++r)
                if (std::fabs(m[r][col]) > std::fabs(m[piv][col]))
                    piv = r;
            if (std::fabs(m[piv][col]) < 1e-30)
                return ok = false;
            if (piv != col)
                for (int c = 0; c < 8; ++c)
                    std::swap(m[piv][c], m[col][c]);
            for (int r = 0; r < 4; ++r)
                if (r != col)
                {
                    const double f = m[r][col] / m[col][col];
                    for (int c = col; c < 8; ++c)
                        m[r][c] -= f * m[col][c];
                }
        }
        // Rows of m are the inputs; columns 4..7 the targets.
        for (int c = 0; c < 4; ++c)     // input component
            for (int r = 0; r < 4; ++r) // target component
                a[r * 4 + c] = m[c][4 + r] / m[c][c];
        solvedAt = count;
        return ok = true;
    }

    void GeomPairer::frameEnded()
    {
        m_haveFrameA = m_frameFit.solve();
        if (m_haveFrameA)
            std::copy(m_frameFit.a, m_frameFit.a + 16, m_frameA);
        m_frameFit.reset();
        m_meshFit.reset();
        m_framePrims = 0;
        m_sawDisplay = false;
        m_prev.swap(m_cur);
        m_cur.clear();
        m_pairable = !m_prev.empty();
        uint32_t cap = 1024u;
        while (cap < m_prev.size() * 2u)
            cap <<= 1;
        m_mask = cap - 1u;
        m_head.assign(cap, -1);
        m_next.assign(m_prev.size(), -1);
        // By identity and screen cell: the same card is drawn thousands of times
        // (leaves, tiles), and searching all of a card's twins made the lookup
        // quadratic and its pick arbitrary. Inserted last to first, so each
        // chain is in draw order: the next frame draws in nearly the same order.
        for (size_t i = m_prev.size(); i-- > 0;)
        {
            const size_t h = lsCellHash(m_prev[i].key, lsCell(m_prev[i].x[0]), lsCell(m_prev[i].y[0])) & m_mask;
            m_next[i] = m_head[h];
            m_head[h] = static_cast<int32_t>(i);
        }
        m_haveD = false;
        m_used.assign(m_prev.size(), 0u);
        m_lastMatch = -1;
        m_corners.assign(1u << 18, Corner{});
        if (geomLog() && (++m_frames % 120u) == 0u)
        {
            std::cerr << "[interp:geom] lockstep, per 120 frames: primitives in draw order " << m_inOrder << " confident "
                      << m_confident << " ambiguous " << m_ambiguous << " unpaired " << m_unpaired << " (corners placed by camera fit " << m_fitted << "); pairing "
                      << m_ms / 120.0 << " ms a frame" << std::endl;
            m_inOrder = m_confident = m_ambiguous = m_unpaired = m_fitted = 0;
            m_ms = 0.0;
        }
    }

    bool GeomPairer::pair(const GSDrawState &state, const GSVertex *vertices, uint8_t count, bool stateChanged,
                          GSVertex *out)
    {
        // Timed only for PS2X_INTERP_GEOM_LOG (two clock reads per primitive).
        struct Timer
        {
            double *ms;
            std::chrono::steady_clock::time_point t0;
            ~Timer()
            {
                if (ms != nullptr)
                    *ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            }
        } timer{geomLog() ? &m_ms : nullptr, geomLog() ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{}};
        const uint32_t fbp = state.context.frame.fbp;
        if (fbp == g_gsGeomDisplayFbp[0].load(std::memory_order_relaxed) ||
            fbp == g_gsGeomDisplayFbp[1].load(std::memory_order_relaxed))
            m_sawDisplay = true;
        else if (m_sawDisplay)
        {
            m_sawDisplay = false;
            if (m_framePrims >= 64u)
                frameEnded();
        }
        ++m_framePrims;
        const uint8_t n = std::min<uint8_t>(count, 3u);
        std::copy(vertices, vertices + n, out);
        if (stateChanged || m_cur.empty())
        {
            m_stateHash = stateIdentity(state);
            m_haveD = false; // a new mesh: its own motion
            m_meshFit.reset();
        }
        Prim cur;
        cur.key = primIdentity(m_stateHash, state, vertices, n);
        cur.count = n;
        for (uint8_t k = 0; k < n; ++k)
        {
            cur.x[k] = vertices[k].x;
            cur.y[k] = vertices[k].y;
            cur.z[k] = vertices[k].z;
            cur.q[k] = vertices[k].q != 0.0f ? vertices[k].q : 1.0f;
        }
        m_cur.push_back(cur);
        if (!m_pairable || n == 0u)
            return false;

        static const float s_maxJump = []()
        {
            const char *env = std::getenv("PS2X_INTERP_GEOM_JUMP");
            return env ? static_cast<float>(std::atof(env)) : 96.0f;
        }();
        static const float s_t = []()
        {
            const char *env = std::getenv("PS2X_INTERP_GEOM_T");
            return env ? std::clamp(static_cast<float>(std::atof(env)), 0.0f, 1.0f) : 0.5f;
        }();
        static const bool s_order = std::getenv("PS2X_INTERP_GEOM_NOORDER") == nullptr;
        static const bool s_noQ = std::getenv("PS2X_INTERP_GEOM_NOQ") != nullptr;
        static const bool s_screenLerp = std::getenv("PS2X_INTERP_GEOM_SCREENLERP") != nullptr;
        static const bool s_noFit = std::getenv("PS2X_INTERP_GEOM_NOFIT") != nullptr;
        const float t = s_t, u = 1.0f - t;
        const auto jumpTo = [&](const Prim &p)
        {
            float jump = 0.0f;
            for (uint8_t k = 0; k < n; ++k)
                jump = std::max(jump, std::max(std::fabs(cur.x[k] - p.x[k]), std::fabs(cur.y[k] - p.y[k])));
            return jump;
        };
        const bool perspective = state.prim.tme && !state.prim.fst && !s_noQ;
        const auto blend = [&](int32_t index)
        {
            const Prim &p = m_prev[static_cast<size_t>(index)];
            m_used[static_cast<size_t>(index)] = 1u;
            m_lastMatch = index;
            for (uint8_t k = 0; k < n; ++k)
            {
                out[k].x = p.x[k] + (cur.x[k] - p.x[k]) * t;
                out[k].y = p.y[k] + (cur.y[k] - p.y[k]) * t;
                out[k].z = p.z[k] * double(u) + cur.z[k] * double(t);
                // Perspective texturing (STQ): q is 1/w, so the halfway
                // position needs the halfway q, with S and T rescaled to keep
                // the same texel at the corner. Keeping this frame's q bends
                // the texture across big near-camera triangles.
                if (perspective)
                {
                    // Halfway in the world, not on screen: screen position is
                    // x = c + f*X/w, so x*w and w are linear in the camera's
                    // motion; blending those and dividing gives the projected
                    // halfway point. A straight screen-space blend is off by a
                    // different amount at each corner of a near triangle,
                    // which wobbles the texture while moving.
                    const float w0 = 1.0f / p.q[k], w1 = 1.0f / cur.q[k];
                    const bool homogeneous = !s_screenLerp && w0 > 0.0f && w1 > 0.0f;
                    if (homogeneous)
                    {
                        const float w = w0 * u + w1 * t;
                        out[k].x = (p.x[k] * w0 * u + cur.x[k] * w1 * t) / w;
                        out[k].y = (p.y[k] * w0 * u + cur.y[k] * w1 * t) / w;
                        out[k].z = (p.z[k] * double(w0 * u) + cur.z[k] * double(w1 * t)) / double(w);
                    }
                    const float q = homogeneous ? 1.0f / (w0 * u + w1 * t) : p.q[k] * u + cur.q[k] * t;
                    out[k].s = vertices[k].s / cur.q[k] * q;
                    out[k].t = vertices[k].t / cur.q[k] * q;
                    out[k].q = q;
                }
                Corner &c = m_corners[cornerSlot(cur.x[k], cur.y[k])];
                c.key = cornerKey(cur.x[k], cur.y[k]);
                c.dx = out[k].x - cur.x[k];
                c.dy = out[k].y - cur.y[k];
                c.qr = perspective ? out[k].q / cur.q[k] : 1.0f;
                if (perspective && p.q[k] > 0.0f && cur.q[k] > 0.0f)
                {
                    const double w1 = 1.0 / cur.q[k], w0 = 1.0 / p.q[k];
                    const double v[4] = {cur.x[k] * w1, cur.y[k] * w1, w1, 1.0};
                    const double tgt[4] = {p.x[k] * w0, p.y[k] * w0, w0, p.z[k] * w0};
                    m_meshFit.add(v, tgt);
                    m_frameFit.add(v, tgt);
                }
                c.dz = static_cast<float>(out[k].z - cur.z[k]);
            }
            m_qr = perspective ? out[0].q / cur.q[0] : 1.0f;
            m_dx = cur.x[0] - p.x[0];
            m_dy = cur.y[0] - p.y[0];
            m_haveD = true;
        };

        // The game draws a scene in nearly the same order every frame, so the
        // primitive just after the last pairing is almost always this one's
        // counterpart. That tells a tree's identical leaf cards apart where
        // position can't: the nearest twin is often a neighbour's card, and
        // pairing with it makes the card pop.
        // Only when it moved like the last pairing in this mesh: if a row of
        // ground tiles appears or goes, the order shifts by one and every tile
        // after it would pair with its neighbour.
        // With a camera fit, where each corner was last frame if it is still
        // geometry: during a turn or a drive the motion differs across a mesh,
        // so the previous pairing's motion is a poor guide.
        const double *fitA = !perspective || s_noFit ? nullptr
                             : m_meshFit.solve()    ? m_meshFit.a
                             : m_haveFrameA         ? m_frameA
                                                    : nullptr;
        float predX[3] = {}, predY[3] = {};
        bool havePred = fitA != nullptr;
        for (uint8_t k = 0; havePred && k < n; ++k)
        {
            if (!(cur.q[k] > 0.0f))
            {
                havePred = false;
                break;
            }
            const double w1 = 1.0 / cur.q[k];
            const double v[4] = {cur.x[k] * w1, cur.y[k] * w1, w1, 1.0};
            double h[3];
            for (int r = 0; r < 3; ++r)
                h[r] = fitA[r * 4] * v[0] + fitA[r * 4 + 1] * v[1] + fitA[r * 4 + 2] * v[2] + fitA[r * 4 + 3] * v[3];
            if (!(h[2] > 0.0))
            {
                havePred = false;
                break;
            }
            predX[k] = static_cast<float>(h[0] / h[2]);
            predY[k] = static_cast<float>(h[1] / h[2]);
            if (std::fabs(predX[k] - cur.x[k]) > s_maxJump || std::fabs(predY[k] - cur.y[k]) > s_maxJump)
                havePred = false;
        }
        // How far a candidate is from the prediction, and how much off is
        // still the same piece (moving objects and fit error).
        const auto predError = [&](const Prim &p)
        {
            float e = 0.0f, motion = 0.0f;
            for (uint8_t k = 0; k < n; ++k)
            {
                e = std::max(e, std::max(std::fabs(p.x[k] - predX[k]), std::fabs(p.y[k] - predY[k])));
                motion = std::max(motion, std::max(std::fabs(cur.x[k] - predX[k]), std::fabs(cur.y[k] - predY[k])));
            }
            return std::pair<float, float>(e, 3.0f + 0.2f * motion);
        };

        int32_t order = -1;
        float orderDist = 0.0f;
        if (s_order && m_lastMatch >= 0)
        {
            const size_t end = std::min(m_prev.size(), static_cast<size_t>(m_lastMatch) + 5u);
            for (size_t k = static_cast<size_t>(m_lastMatch) + 1u; k < end; ++k)
            {
                const Prim &p = m_prev[k];
                if (m_used[k] != 0u || p.key != cur.key || p.count != n)
                    continue;
                if (jumpTo(p) <= s_maxJump)
                {
                    const float dx = p.x[0] - cur.x[0], dy = p.y[0] - cur.y[0];
                    orderDist = dx * dx + dy * dy;
                    if (havePred && geomLog())
                    {
                        // Diagnostics: prediction error against the draw-order
                        // candidate, in px, and the motion it predicted.
                        static uint64_t s_hist[6] = {}, s_n = 0;
                        const auto [e, tol] = predError(p);
                        const float edges[5] = {1.f, 3.f, 8.f, 20.f, 50.f};
                        int b = 0;
                        while (b < 5 && e > edges[b])
                            ++b;
                        ++s_hist[b];
                        if ((++s_n % 2000000u) == 0u)
                        {
                            std::cerr << "[interp:geom] fit error px <1 " << s_hist[0] << " <3 " << s_hist[1] << " <8 "
                                      << s_hist[2] << " <20 " << s_hist[3] << " <50 " << s_hist[4] << " more " << s_hist[5]
                                      << " (example e " << e << " tol " << tol << " cur " << cur.x[0] << "," << cur.y[0]
                                      << " cand " << p.x[0] << "," << p.y[0] << " pred " << predX[0] << "," << predY[0]
                                      << " q " << cur.q[0] << ")" << std::endl;
                            std::fill(s_hist, s_hist + 6, 0);
                        }
                    }
                    if (havePred && predError(p).first <= predError(p).second)
                    {
                        blend(static_cast<int32_t>(k));
                        ++m_inOrder;
                        return true;
                    }
                    if (m_haveD)
                    {
                        const float ex = cur.x[0] - p.x[0] - m_dx, ey = cur.y[0] - p.y[0] - m_dy;
                        const float tol = 3.0f + 0.25f * std::max(std::fabs(m_dx), std::fabs(m_dy));
                        if (std::fabs(ex) <= tol && std::fabs(ey) <= tol)
                        {
                            blend(static_cast<int32_t>(k));
                            ++m_inOrder;
                            return true;
                        }
                    }
                    else
                        order = static_cast<int32_t>(k); // checked against the nearest below
                }
                break;
            }
        }

        // Out of order (an object appeared, vanished or was sorted
        // differently): the nearest free primitive with the same identity in
        // the 2x2 cells nearest the point, and how near the runner-up is.
        int32_t best = -1;
        float bestDist = 0.0f, secondDist = -1.0f;
        // Searched around the predicted spot when there is one.
        const float ox0 = havePred ? predX[0] : cur.x[0], oy0 = havePred ? predY[0] : cur.y[0];
        const int32_t cx = lsCell(ox0), cy = lsCell(oy0);
        const int32_t sx = (ox0 - static_cast<float>(cx) * kLsCell) < kLsCell * 0.5f ? -1 : 1;
        const int32_t sy = (oy0 - static_cast<float>(cy) * kLsCell) < kLsCell * 0.5f ? -1 : 1;
        for (int32_t oy = 0; oy <= 1; ++oy)
            for (int32_t ox = 0; ox <= 1; ++ox)
            {
                const size_t bucket = lsCellHash(cur.key, cx + ox * sx, cy + oy * sy) & m_mask;
                uint32_t found = 0, visited = 0;
                for (int32_t k = m_head[bucket]; k >= 0 && found < 8u && visited < 64u; k = m_next[static_cast<size_t>(k)])
                {
                    ++visited;
                    const Prim &p = m_prev[static_cast<size_t>(k)];
                    if (p.key != cur.key || m_used[static_cast<size_t>(k)] != 0u)
                        continue;
                    ++found;
                    const float dx = p.x[0] - ox0, dy = p.y[0] - oy0;
                    const float d = dx * dx + dy * dy;
                    if (best < 0 || d < bestDist)
                    {
                        secondDist = best < 0 ? -1.0f : bestDist;
                        best = k;
                        bestDist = d;
                    }
                    else if (secondDist < 0.0f || d < secondDist)
                        secondDist = d;
                }
            }
        // A mesh's first primitive: draw order, unless it is clearly farther
        // than the nearest twin.
        if (order >= 0 && havePred)
        {
            const Prim &o = m_prev[static_cast<size_t>(order)];
            orderDist = (o.x[0] - ox0) * (o.x[0] - ox0) + (o.y[0] - oy0) * (o.y[0] - oy0);
        }
        if (order >= 0 && (best < 0 || order == best || orderDist <= bestDist * 4.0f + 16.0f))
        {
            blend(order);
            ++m_inOrder;
            return true;
        }
        bool confident = best >= 0 && (secondDist < 0.0f || secondDist > bestDist * 4.0f + 16.0f);
        if (havePred && best >= 0 && !confident)
        {
            // Twins a tile apart: the one where the camera says it was.
            const auto [e, tol] = predError(m_prev[static_cast<size_t>(best)]);
            confident = e <= tol && secondDist > tol * tol;
        }
        if (confident && jumpTo(m_prev[static_cast<size_t>(best)]) <= s_maxJump)
        {
            blend(best);
            ++m_confident;
            return true;
        }
        // Unsure or unpaired: move with the rest of its mesh (the last
        // pairing in the same draw state), or stay where it is.
        if (best >= 0)
            ++m_ambiguous;
        else
            ++m_unpaired;
        bool moved = false;
        // PS2X_INTERP_GEOM_TINT: unpaired pieces show red in the in-between
        // frame (green where their corners follow a paired neighbour, blue
        // where the camera fit places them).
        static const bool s_tint = std::getenv("PS2X_INTERP_GEOM_TINT") != nullptr;
        for (uint8_t k = 0; k < n; ++k)
        {
            if (s_tint)
            {
                const Corner &c = m_corners[cornerSlot(cur.x[k], cur.y[k])];
                const bool shared = c.key == cornerKey(cur.x[k], cur.y[k]);
                out[k].r = shared ? 0u : 255u;
                out[k].g = shared ? 255u : 0u;
                out[k].b = 0u;
            }
            const Corner &c = m_corners[cornerSlot(cur.x[k], cur.y[k])];
            if (c.key == cornerKey(cur.x[k], cur.y[k]))
            {
                out[k].x = cur.x[k] + c.dx;
                out[k].y = cur.y[k] + c.dy;
                out[k].z = cur.z[k] + double(c.dz);
                if (perspective)
                {
                    // The texture's perspective moves with the corner too, or
                    // it slides across a re-cut piece of near ground.
                    out[k].q = cur.q[k] * c.qr;
                    out[k].s = vertices[k].s * c.qr;
                    out[k].t = vertices[k].t * c.qr;
                }
                moved = true;
            }
            else if (const double *a = !perspective || s_noFit || cur.q[k] <= 0.0f ? nullptr
                                       : m_meshFit.solve() ? m_meshFit.a
                                       : m_haveFrameA     ? m_frameA
                                                          : nullptr;
                     a != nullptr && [&]()
                     {
                         // Where the camera's motion puts this corner last frame,
                         // then the same world-space halfway as a pairing.
                         const double w1 = 1.0 / cur.q[k];
                         const double v[4] = {cur.x[k] * w1, cur.y[k] * w1, w1, 1.0};
                         double prev[4];
                         for (int r = 0; r < 4; ++r)
                             prev[r] = a[r * 4] * v[0] + a[r * 4 + 1] * v[1] + a[r * 4 + 2] * v[2] + a[r * 4 + 3] * v[3];
                         const double w0 = prev[2];
                         if (!(w0 > 0.0) || std::fabs(prev[0] / w0 - cur.x[k]) > s_maxJump ||
                             std::fabs(prev[1] / w0 - cur.y[k]) > s_maxJump)
                             return false;
                         const double w = w0 * u + w1 * t;
                         out[k].x = static_cast<float>((prev[0] * u + cur.x[k] * w1 * t) / w);
                         out[k].y = static_cast<float>((prev[1] * u + cur.y[k] * w1 * t) / w);
                         out[k].z = (prev[3] * u + cur.z[k] * w1 * t) / w;
                         const float q = static_cast<float>(1.0 / w);
                         out[k].s = vertices[k].s / cur.q[k] * q;
                         out[k].t = vertices[k].t / cur.q[k] * q;
                         out[k].q = q;
                         return true;
                     }())
            {
                ++m_fitted;
                if (s_tint)
                {
                    out[k].r = 0u; // blue: placed by the camera fit
                    out[k].b = 255u;
                }
                moved = true;
            }
            else if (m_haveD)
            {
                out[k].x = cur.x[k] - m_dx * u;
                out[k].y = cur.y[k] - m_dy * u;
                if (perspective)
                {
                    out[k].q = cur.q[k] * m_qr;
                    out[k].s = vertices[k].s * m_qr;
                    out[k].t = vertices[k].t * m_qr;
                }
                moved = true;
            }
        }
        return moved;
    }

    GLuint Renderer::shadowTextureOf(Target &target)
    {
        if (target.shadowTexture != 0)
            return target.shadowTexture;
        GL &gl = m_context.gl;
        gl.glCreateTextures(GL_TEXTURE_2D, 1, &target.shadowTexture);
        gl.glTextureStorage2D(target.shadowTexture, 1, target.depth ? GL_DEPTH_COMPONENT32F : GL_RGBA8,
                              static_cast<GLsizei>(target.width * m_scale), static_cast<GLsizei>(target.height * m_scale));
        gl.glTextureParameteri(target.shadowTexture, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        gl.glTextureParameteri(target.shadowTexture, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        // Starts as the real target is now.
        gl.glMemoryBarrier(GL_FRAMEBUFFER_BARRIER_BIT | GL_TEXTURE_UPDATE_BARRIER_BIT);
        gl.glCopyImageSubData(target.texture, GL_TEXTURE_2D, 0, 0, 0, 0, target.shadowTexture, GL_TEXTURE_2D, 0, 0, 0, 0,
                              static_cast<GLsizei>(target.width * m_scale), static_cast<GLsizei>(target.height * m_scale), 1);
        return target.shadowTexture;
    }

    GLuint Renderer::shadowFramebufferFor(Target &color, Target *depth)
    {
        const GLuint c = shadowTextureOf(color);
        const GLuint d = depth ? shadowTextureOf(*depth) : 0u;
        const uint64_t key = (static_cast<uint64_t>(c) << 32) | d;
        auto it = m_shadowFramebuffers.find(key);
        if (it != m_shadowFramebuffers.end())
            return it->second;
        GL &gl = m_context.gl;
        GLuint fbo = 0;
        gl.glCreateFramebuffers(1, &fbo);
        gl.glNamedFramebufferTexture(fbo, GL_COLOR_ATTACHMENT0, c, 0);
        if (d != 0u)
            gl.glNamedFramebufferTexture(fbo, GL_DEPTH_ATTACHMENT, d, 0);
        gl.glNamedFramebufferDrawBuffer(fbo, GL_COLOR_ATTACHMENT0);
        const GLenum status = gl.glCheckNamedFramebufferStatus(fbo, GL_FRAMEBUFFER);
        std::fprintf(stderr, "[interp:geom] shadow framebuffer %u: color %u (%ux%u block %u) depth %u (%ux%u) status 0x%x\n", fbo, c,
                     color.width, color.height, color.block, d, depth ? depth->width : 0u, depth ? depth->height : 0u, status);
        m_shadowFramebuffers.emplace(key, fbo);
        return fbo;
    }

    GLuint Renderer::shadowFeedbackCopy(Target &target)
    {
        GL &gl = m_context.gl;
        const uint32_t width = target.width * m_scale, height = target.height * m_scale;
        if (m_shadowFeedback == 0 || m_shadowFeedbackWidth < width || m_shadowFeedbackHeight < height)
        {
            if (m_shadowFeedback != 0)
                gl.glDeleteTextures(1, &m_shadowFeedback);
            m_shadowFeedbackWidth = std::max(m_shadowFeedbackWidth, width);
            m_shadowFeedbackHeight = std::max(m_shadowFeedbackHeight, height);
            gl.glCreateTextures(GL_TEXTURE_2D, 1, &m_shadowFeedback);
            gl.glTextureStorage2D(m_shadowFeedback, 1, GL_RGBA8, static_cast<GLsizei>(m_shadowFeedbackWidth),
                                  static_cast<GLsizei>(m_shadowFeedbackHeight));
        }
        gl.glCopyImageSubData(shadowTextureOf(target), GL_TEXTURE_2D, 0, 0, 0, 0, m_shadowFeedback, GL_TEXTURE_2D, 0, 0,
                              0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(target.usedRows * m_scale), 1);
        return m_shadowFeedback;
    }

    // The batch just drawn, again: into the shadow targets, with the
    // in-between frame's positions. Same program, state and textures, except
    // that whatever the draw reads from a target it reads from that target's
    // shadow.
    void Renderer::drawShadowBatch()
    {
        if (m_drawColor == nullptr || m_shadowVertices.size() != m_vertices.size())
            return;
        GL &gl = m_context.gl;
        bindFramebuffer(shadowFramebufferFor(*m_drawColor, m_drawDepth));
        const GSContext &ctx = m_keyState.context;
        const uint64_t test = ctx.test;
        const bool date = ((test >> 14) & 1u) != 0u;
        const uint32_t c = static_cast<uint32_t>((ctx.alpha >> 4) & 3u);
        if (date || (m_keyState.prim.abe && c == 1u))
        {
            gl.glBindTextureUnit(1, shadowTextureOf(*m_drawColor));
            gl.glTextureBarrier();
        }
        if (m_textureSourceTarget != nullptr)
            gl.glBindTextureUnit(3, m_textureSourceTarget == m_drawColor ? shadowFeedbackCopy(*m_drawColor)
                                                                         : shadowTextureOf(*m_textureSourceTarget));
        const size_t bytes = m_shadowVertices.size() * sizeof(Vertex);
        size_t ringOffset = SIZE_MAX;
        GLint first = 0;
        if (m_streamRing)
        {
            bool recreated = false;
            ringOffset = ringAlloc(m_vertexRing, bytes, sizeof(Vertex), 64u << 20, recreated);
            if (ringOffset != SIZE_MAX)
            {
                if (recreated)
                    bindRings();
                std::memcpy(m_vertexRing.base + ringOffset, m_shadowVertices.data(), bytes);
                first = static_cast<GLint>(ringOffset / sizeof(Vertex));
            }
        }
        if (ringOffset == SIZE_MAX)
        {
            // The plain buffer holds the real batch, which has been drawn.
            if (bytes > m_vboCapacity)
            {
                if (m_vbo)
                    gl.glDeleteBuffers(1, &m_vbo);
                m_vboCapacity = std::max<size_t>(bytes * 2u, 1u << 20);
                gl.glCreateBuffers(1, &m_vbo);
                gl.glNamedBufferStorage(m_vbo, static_cast<GLsizeiptr>(m_vboCapacity), nullptr, GL_DYNAMIC_STORAGE_BIT);
            }
            gl.glNamedBufferSubData(m_vbo, 0, static_cast<GLsizeiptr>(bytes), m_shadowVertices.data());
            gl.glVertexArrayVertexBuffer(m_vao, 0, m_vbo, 0, sizeof(Vertex));
        }
        drawAlphaBatch(first, m_shadowVertices, m_indices); // no indices with a shadow batch (submitIndexed)
        ++m_lsShadowDraws;
    }

    void Renderer::ensureSynthRing(uint32_t rw, uint32_t rh)
    {
        GL &gl = m_context.gl;
        if (m_synthTexture[0] != 0 && m_synthWidth >= rw && m_synthHeight >= rh)
            return;
        for (int i = 0; i < kSynthRing; ++i)
        {
            if (m_synthTexture[i] != 0)
            {
                gl.glDeleteFramebuffers(1, &m_synthFramebuffer[i]);
                gl.glDeleteTextures(1, &m_synthTexture[i]);
                m_synthTexture[i] = m_synthFramebuffer[i] = 0;
            }
        }
        m_synthWidth = std::max(m_synthWidth, rw);
        m_synthHeight = std::max(m_synthHeight, rh);
        for (int i = 0; i < kSynthRing; ++i)
        {
            gl.glCreateTextures(GL_TEXTURE_2D, 1, &m_synthTexture[i]);
            gl.glTextureStorage2D(m_synthTexture[i], 1, GL_RGBA8, static_cast<GLsizei>(m_synthWidth),
                                  static_cast<GLsizei>(m_synthHeight));
            gl.glTextureParameteri(m_synthTexture[i], GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            gl.glTextureParameteri(m_synthTexture[i], GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            gl.glTextureParameteri(m_synthTexture[i], GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            gl.glTextureParameteri(m_synthTexture[i], GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            gl.glCreateFramebuffers(1, &m_synthFramebuffer[i]);
            gl.glNamedFramebufferTexture(m_synthFramebuffer[i], GL_COLOR_ATTACHMENT0, m_synthTexture[i], 0);
            gl.glNamedFramebufferDrawBuffer(m_synthFramebuffer[i], GL_COLOR_ATTACHMENT0);
        }
        m_synthIndex = 0;
    }

    // The display as `request` shows it, composed from this renderer's targets
    // into m_geomTexture. False if the GPU cannot compose it.
    bool Renderer::geomCompose(const GSPresentationRequest &request, uint32_t &width, uint32_t &height, bool shadow)
    {
        struct Circuit
        {
            Target *target = nullptr;
            uint32_t x = 0, y = 0, width = 0, height = 0;
        };
        auto circuit = [&](uint64_t dispfb, uint64_t display, Circuit &out) -> bool
        {
            const uint32_t fbp = static_cast<uint32_t>(dispfb & 0x1FFu);
            const uint32_t fbw = static_cast<uint32_t>((dispfb >> 9) & 0x3Fu);
            const uint8_t psm = static_cast<uint8_t>((dispfb >> 15) & 0x1Fu);
            out.x = static_cast<uint32_t>((dispfb >> 32) & 0x7FFu);
            out.y = static_cast<uint32_t>((dispfb >> 43) & 0x7FFu);
            const uint32_t dw = static_cast<uint32_t>((display >> 32) & 0x0FFFu);
            const uint32_t dh = static_cast<uint32_t>((display >> 44) & 0x07FFu);
            const uint32_t magh = static_cast<uint32_t>((display >> 23) & 0x0Fu);
            out.width = (dw + 1u) / (magh + 1u);
            out.height = dh + 1u;
            if (out.width < 64u || out.height < 64u || out.width > 640u || out.height > 512u)
                return false;
            // Found as the present finds it, never created or changed: the
            // display's format (CT24) need not be the one the game draws with
            // (CT32), and findOrCreateTarget would switch the real target's
            // format - that corrupted the real picture.
            for (auto &candidate : m_targets)
            {
                Target &target = *candidate;
                if (target.depth || target.block != fbp * 32u || target.bw != std::max<uint32_t>(fbw, 1u) ||
                    is16Bit(target.psm) != is16Bit(psm))
                    continue;
                if (out.x + out.width > target.width || out.y + out.height > target.usedRows)
                    return false;
                out.target = &target;
                return true;
            }
            return false;
        };
        const bool crt1 = (request.pmode & 1u) != 0u, crt2 = (request.pmode & 2u) != 0u;
        Circuit c1, c2;
        if ((crt1 && !circuit(request.dispfb1, request.display1, c1)) ||
            (crt2 && !circuit(request.dispfb2, request.display2, c2)) || (!crt1 && !crt2))
            return false;
        GL &gl = m_context.gl;
        const uint32_t s = m_scale;
        width = std::max(crt1 ? c1.width : 0u, crt2 ? c2.width : 0u) * s;
        height = std::max(crt1 ? c1.height : 0u, crt2 ? c2.height : 0u) * s;
        if (m_geomTexture == 0 || m_geomWidth < width || m_geomHeight < height)
        {
            if (m_geomTexture != 0)
            {
                gl.glDeleteFramebuffers(1, &m_geomFramebuffer);
                gl.glDeleteTextures(1, &m_geomTexture);
            }
            m_geomWidth = std::max(m_geomWidth, width);
            m_geomHeight = std::max(m_geomHeight, height);
            gl.glCreateTextures(GL_TEXTURE_2D, 1, &m_geomTexture);
            gl.glTextureStorage2D(m_geomTexture, 1, GL_RGBA8, static_cast<GLsizei>(m_geomWidth),
                                  static_cast<GLsizei>(m_geomHeight));
            gl.glCreateFramebuffers(1, &m_geomFramebuffer);
            gl.glNamedFramebufferTexture(m_geomFramebuffer, GL_COLOR_ATTACHMENT0, m_geomTexture, 0);
            gl.glNamedFramebufferDrawBuffer(m_geomFramebuffer, GL_COLOR_ATTACHMENT0);
        }
        if (crt1)
            loadStaleRows(*c1.target, c1.y, c1.y + c1.height - 1u);
        if (crt2)
            loadStaleRows(*c2.target, c2.y, c2.y + c2.height - 1u);
        const bool both = crt1 && crt2;
        const Circuit &top = crt1 ? c1 : c2;
        Program &p = m_compose;
        useProgram(p.id);
        setUniform4i(p, uniform(p, "u_rect1"), static_cast<GLint>(top.x * s), static_cast<GLint>(top.y * s),
                     static_cast<GLint>(top.width * s), static_cast<GLint>(top.height * s));
        if (both)
            setUniform4i(p, uniform(p, "u_rect2"), static_cast<GLint>(c2.x * s), static_cast<GLint>(c2.y * s),
                         static_cast<GLint>(c2.width * s), static_cast<GLint>(c2.height * s));
        else
            setUniform4i(p, uniform(p, "u_rect2"), 0, 0, 0, 0);
        setUniform3f(p, uniform(p, "u_bg"), float(request.bgcolor & 0xFFu) / 255.0f,
                     float((request.bgcolor >> 8) & 0xFFu) / 255.0f, float((request.bgcolor >> 16) & 0xFFu) / 255.0f);
        const bool mmod = ((request.pmode >> 5) & 1u) != 0u, slbg = ((request.pmode >> 7) & 1u) != 0u;
        const float alp = static_cast<float>((request.pmode >> 8) & 0xFFu) / 255.0f;
        setUniform2f(p, uniform(p, "u_mode"), both ? (mmod ? alp : -1.0f) : 1.0f, both && slbg ? 1.0f : 0.0f);
        const GLuint t1 = shadow ? shadowTextureOf(*top.target) : top.target->texture;
        const GLuint t2 = both ? (shadow ? shadowTextureOf(*c2.target) : c2.target->texture) : t1;
        gl.glBindTextureUnit(0, t1);
        gl.glBindTextureUnit(1, t2);
        gl.glBindTextureUnit(2, t1);
        setUniform1f(p, uniform(p, "u_overlayValid"), 0.0f);
        setUniform1f(p, uniform(p, "u_overlayToAlpha"), 0.0f);
        setUniform1f(p, uniform(p, "u_overlayDebug"), 0.0f);
        bindFramebuffer(m_geomFramebuffer);
        setViewport(0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height));
        setScissorTest(false);
        setBlend(false);
        setDepthTest(false);
        setColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        bindVao(m_emptyVao);
        gl.glDrawArrays(GL_TRIANGLES, 0, 3);
        return true;
    }

    bool Renderer::geomHostSelect(double displayTime, uint32_t &texture, uint32_t &width, uint32_t &height)
    {
        GeomHostView v;
        {
            std::lock_guard<std::mutex> lock(m_geomMutex);
            v = m_geomHost;
            // Checked under the lock: the render thread deletes a fence only
            // two pictures later, and only under it.
            if (v.mid != 0 && v.midFence != nullptr)
            {
                const GLenum st = m_context.gl.glClientWaitSync(reinterpret_cast<GLsync>(v.midFence), 0, 0);
                if (st != GL_ALREADY_SIGNALED && st != GL_CONDITION_SATISFIED)
                    v.mid = 0; // not drawn yet: the previous picture a little longer
            }
        }
        if (v.cur == 0)
            return false;
        // Half a game frame behind, so the order is always right: the
        // previous picture, the in-between one, then the new one. Even at
        // twice the game's rate (120 for 60), uneven above it.
        const float t = static_cast<float>((displayTime - v.pairTime) / v.interval);
        width = v.width;
        height = v.height;
        if (t >= 0.75f)
            texture = v.cur;
        else if (t >= 0.25f && v.mid != 0 && std::getenv("PS2X_INTERP_GEOM_NOMIDHOST") == nullptr)
            texture = v.mid;
        else
            texture = v.prev;
        g_gsInterpLastPhase.store(texture == v.cur ? 1.0f : (texture == v.mid ? 0.5f : 0.0f), std::memory_order_relaxed);
        if (geomLog())
        {
            static uint64_t s_cur = 0, s_mid = 0, s_prev = 0, s_notReady = 0;
            ++(texture == v.cur ? s_cur : (texture == v.mid ? s_mid : s_prev));
            if (t >= 0.25f && t < 0.75f && v.mid == 0)
                ++s_notReady;
            if ((s_cur + s_mid + s_prev) % 600u == 0u)
            {
                std::cerr << "[interp:geom] host frames: newest " << s_cur << " in-between " << s_mid << " previous " << s_prev
                          << " (in-between not ready " << s_notReady << ")" << std::endl;
                s_cur = s_mid = s_prev = s_notReady = 0;
            }
        }
        return true;
    }

    GLuint Renderer::synthesizeHostFrame(float phase, uint32_t &outWidth, uint32_t &outHeight)
    {
        if (geomInterp())
        {
            // Half a game frame behind, so the order is always right: the
            // previous picture, then the in-between frame (once the worker has
            // it), then the new picture. Even at twice the game's rate (120 for
            // 60), uneven above it.
            if (m_geomCurTexture == 0)
                return 0;
            GLuint mid = 0;
            void *midFence = nullptr;
            uint32_t mw = 0, mh = 0;
            {
                std::lock_guard<std::mutex> lock(m_geomMutex);
                if (m_geomPubSeq == m_geomShownSeq && m_geomPubTexture != 0)
                {
                    mid = m_geomPubTexture;
                    midFence = m_geomPubFence;
                    mw = m_geomPubWidth;
                    mh = m_geomPubHeight;
                }
            }
            if (mid != 0 && (mw != m_geomCurWidth || mh != m_geomCurHeight))
                mid = 0;
            if (mid != 0 && midFence != nullptr)
            {
                const GLenum st = m_context.gl.glClientWaitSync(reinterpret_cast<GLsync>(midFence), 0, 0);
                if (st != GL_ALREADY_SIGNALED && st != GL_CONDITION_SATISFIED)
                    mid = 0; // not drawn yet
            }
            float t = phase;
            if (phase < 0.0f)
            {
                const double elapsed = (m_synthDisplayTime > 0.0 ? m_synthDisplayTime : interpNow()) - m_geomPairTime;
                static const bool s_int2 = std::getenv("PS2X_INTERP_GEOM_INT2") != nullptr; // test aid
                t = static_cast<float>(elapsed / (geomMode() == 1 && !s_int2 ? m_geomInterval : m_interpInterval));
            }
            static const bool s_phaseLog = std::getenv("PS2X_INTERP_GEOM_PHASE_LOG") != nullptr;
            if (s_phaseLog)
                std::cerr << "[interp:geom] t=" << t << " mid=" << (mid != 0) << " interval=" << m_geomInterval << std::endl;
            outWidth = m_geomCurWidth;
            outHeight = m_geomCurHeight;
            static const bool s_onlyMid = std::getenv("PS2X_INTERP_GEOM_ONLY_MID") != nullptr; // test aid
            if (s_onlyMid && mid != 0)
                return mid;
            const GLuint prev = m_geomPrevTexture != 0 ? m_geomPrevTexture : m_geomCurTexture;
            if (t >= 0.75f)
            {
                g_gsInterpLastPhase.store(1.0f, std::memory_order_relaxed);
                return m_geomCurTexture;
            }
            if (t >= 0.25f && mid != 0)
            {
                g_gsInterpLastPhase.store(0.5f, std::memory_order_relaxed);
                return mid;
            }
            g_gsInterpLastPhase.store(0.0f, std::memory_order_relaxed);
            return prev;
        }
        if (m_synth.id == 0 || m_prevComposedTexture == 0 || !m_interpHavePrev || !m_interpPrevCamera.valid ||
            !m_interpCamera.valid || m_prevComposedWidth == 0 || m_prevComposedHeight == 0)
        {
            // PS2X_SYNTH_WHY=1: say which guard refused, so a synthesis that
            // silently does nothing can be told from one that never runs.
            static const bool s_why = std::getenv("PS2X_SYNTH_WHY") != nullptr;
            if (s_why)
            {
                static uint64_t s_n = 0;
                if ((s_n++ % 60u) == 0u)
                    std::cerr << "[gs] synth refused: program=" << m_synth.id << " prevComposed=" << m_prevComposedTexture
                              << " havePrev=" << m_interpHavePrev << " prevValid=" << m_interpPrevCamera.valid
                              << " curValid=" << m_interpCamera.valid << " size=" << m_lastComposedWidth << "x"
                              << m_lastComposedHeight << std::endl;
            }
            return 0;
        }

        static const float s_depth = []()
        {
            const char *env = std::getenv("PS2X_BLUR_DEPTH");
            // 15: VCS's camera orbits the player at close range, so the near
            // scene dominates the motion. PS2X_INTERP_ALIGN measured the warp
            // removing ~25% of the frame-to-frame difference at 8-20 vs ~10% at
            // 200 and ~2% for pure rotation.
            return env ? static_cast<float>(std::atof(env)) : 15.0f;
        }();
        // Interpolation: this frame shows the picture a fraction t of the way
        // from the previous composed frame to the current one, warped by the
        // interpolated camera. Extrapolation was tried first - warping past the
        // newest picture - and the owner saw it: a camera that accelerates makes
        // the prediction wrong, and the whole frame wobbles around the static
        // HUD. Both endpoints are known here, so the positions are always right.
        // phase < 0: the renderer's own phase - how far the sweep from the
        // previous game frame to the current one has got, on the clock that
        // timed the pair. The host's clock cannot know when the pair changed:
        // it reset the phase at its own VBlank, and when that came before the
        // compose it showed the *old* pair at t=0 - a step back, then forward.
        float t = phase;
        if (phase < 0.0f)
        {
            // A still camera: nothing to interpolate, show the newest picture.
            // (The next pair starts from exactly this picture, so nothing jumps.)
            if (!m_interpPending && sameCamera(m_interpPrevCamera, m_interpCamera))
            {
                g_gsInterpLastPhase.store(1.0f, std::memory_order_relaxed);
                g_gsInterpShownYaw.store(cameraYawDeg(m_interpCamera), std::memory_order_relaxed);
                return 0;
            }
            const double elapsed = (m_synthDisplayTime > 0.0 ? m_synthDisplayTime : interpNow()) - m_interpPairTime;
            // Waiting for the new picture's camera: hold the old picture (t=0),
            // which is what is already on screen.
            t = m_interpPending ? 0.0f : static_cast<float>(elapsed / m_interpInterval);
            // Swept through: the current picture *is* this view, with its own
            // up-to-date content - show it as it is.
            if (t >= 1.0f)
            {
                g_gsInterpLastPhase.store(1.0f, std::memory_order_relaxed);
                g_gsInterpShownYaw.store(cameraYawDeg(m_interpCamera), std::memory_order_relaxed);
                return 0;
            }
        }
        t = std::clamp(t, 0.0f, 1.0f);
        g_gsInterpLastPhase.store(t, std::memory_order_relaxed);
        {
            float a = cameraYawDeg(m_interpPrevCamera), b = cameraYawDeg(m_interpCamera);
            if (b - a > 180.0f)
                b -= 360.0f;
            else if (a - b > 180.0f)
                b += 360.0f;
            g_gsInterpShownYaw.store(a + t * (b - a), std::memory_order_relaxed);
        }
        float ext[9], back[9];
        const float identity[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
        if (t == 0.0f)
        {
            // The old picture exactly as it was (the newest is not blended in).
            std::copy(identity, identity + 9, ext);
            std::copy(identity, identity + 9, back);
        }
        else if (!interpolateCameraHomography(m_interpPrevCamera, m_interpCamera, t, s_depth, ext, back))
        {
            // Barely moving: the linear blend between the two views is exact
            // enough, and it needs no axis-angle path.
            const Ps2CameraHomography hf = ps2CameraHomography(m_interpPrevCamera, m_interpCamera, s_depth);
            const Ps2CameraHomography hr = ps2CameraHomography(m_interpCamera, m_interpPrevCamera, s_depth);
            if (!hf.usable || !hr.usable)
                return 0;
            const float inv = hf.m[8] != 0.0f ? 1.0f / hf.m[8] : 1.0f;
            const float invR = hr.m[8] != 0.0f ? 1.0f / hr.m[8] : 1.0f;
            for (int i = 0; i < 9; ++i)
            {
                ext[i] = t * hf.m[i] * inv + (1.0f - t) * identity[i];
                back[i] = (1.0f - t) * hr.m[i] * invR + t * identity[i];
            }
        }

        GL &gl = m_context.gl;
        const uint32_t w = m_prevComposedWidth, hgt = m_prevComposedHeight;
        // Render the warp at the size the host will draw it, not at the composed
        // size: at internal scale 4 that is a 7x smaller pass, and 180 of these
        // a second stalled the game's own GS feeding during cutscenes. The warp
        // works in normalised coordinates, so only the sampling grid changes.
        uint32_t rw = w, rh = hgt;
        if (!(m_context.sharedWithHost() && presentShareSetting() == 1))
        {
            const uint32_t hostWidth = g_gsGpuPresentWidth.load(std::memory_order_relaxed);
            const uint32_t hostHeight = g_gsGpuPresentHeight.load(std::memory_order_relaxed);
            if (hostWidth != 0u && hostHeight != 0u && hostWidth < w && hostHeight < hgt)
            {
                const double fit = std::min(static_cast<double>(hostWidth) / static_cast<double>(w),
                                            static_cast<double>(hostHeight) / static_cast<double>(hgt));
                rw = std::max<uint32_t>(64u, static_cast<uint32_t>(static_cast<double>(w) * fit) & ~1u);
                rh = std::max<uint32_t>(64u, static_cast<uint32_t>(static_cast<double>(hgt) * fit) & ~1u);
            }
        }
        if (m_synthTexture[0] == 0 || m_synthWidth < rw || m_synthHeight < rh)
        {
            for (int i = 0; i < kSynthRing; ++i)
            {
                if (m_synthTexture[i] != 0)
                {
                    gl.glDeleteFramebuffers(1, &m_synthFramebuffer[i]);
                    gl.glDeleteTextures(1, &m_synthTexture[i]);
                    m_synthTexture[i] = m_synthFramebuffer[i] = 0;
                }
            }
            m_synthWidth = std::max(m_synthWidth, rw);
            m_synthHeight = std::max(m_synthHeight, rh);
            for (int i = 0; i < kSynthRing; ++i)
            {
                gl.glCreateTextures(GL_TEXTURE_2D, 1, &m_synthTexture[i]);
                gl.glTextureStorage2D(m_synthTexture[i], 1, GL_RGBA8, static_cast<GLsizei>(m_synthWidth),
                                      static_cast<GLsizei>(m_synthHeight));
                gl.glTextureParameteri(m_synthTexture[i], GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                gl.glTextureParameteri(m_synthTexture[i], GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                gl.glTextureParameteri(m_synthTexture[i], GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                gl.glTextureParameteri(m_synthTexture[i], GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                gl.glCreateFramebuffers(1, &m_synthFramebuffer[i]);
                gl.glNamedFramebufferTexture(m_synthFramebuffer[i], GL_COLOR_ATTACHMENT0, m_synthTexture[i], 0);
                gl.glNamedFramebufferDrawBuffer(m_synthFramebuffer[i], GL_COLOR_ATTACHMENT0);
            }
            m_synthIndex = 0;
        }
        // Next slot in the ring: whatever is still in flight is left alone.
        m_synthIndex = (m_synthIndex + 1) % kSynthRing;

        const bool maskValid = m_interpMask[0] != 0 && m_interpMaskWidth == w && m_interpMaskHeight == hgt;
        Program &p = m_synth;
        useProgram(p.id);
        setUniform3f(p, uniform(p, "u_warp0"), ext[0], ext[1], ext[2]);
        setUniform3f(p, uniform(p, "u_warp1"), ext[3], ext[4], ext[5]);
        setUniform3f(p, uniform(p, "u_warp2"), ext[6], ext[7], ext[8]);
        setUniform3f(p, uniform(p, "u_back0"), back[0], back[1], back[2]);
        setUniform3f(p, uniform(p, "u_back1"), back[3], back[4], back[5]);
        setUniform3f(p, uniform(p, "u_back2"), back[6], back[7], back[8]);
        setUniform1f(p, uniform(p, "u_t"), t);
        // The newest picture, for the two-way blend: the same size as the
        // previous one, or it is left out.
        const bool nextValid = m_lastComposedTexture != 0 && m_lastComposedWidth == w && m_lastComposedHeight == hgt;
        setUniform1f(p, uniform(p, "u_nextValid"), nextValid ? 1.0f : 0.0f);
        gl.glBindTextureUnit(2, nextValid ? m_lastComposedTexture : m_prevComposedTexture);
        setUniform2f(p, uniform(p, "u_size"), static_cast<float>(rw), static_cast<float>(rh));

        setUniform2f(p, uniform(p, "u_maskCoordScale"), static_cast<float>(w) / static_cast<float>(rw),
                     static_cast<float>(hgt) / static_cast<float>(rh));
        setUniform1f(p, uniform(p, "u_maskValid"), maskValid ? 1.0f : 0.0f);
        gl.glBindTextureUnit(3, maskValid ? m_interpMask[m_interpMaskCur] : m_zeroMask);
        gl.glBindTextureUnit(0, m_prevComposedTexture);
        gl.glBindTextureUnit(1, maskValid ? m_interpMask[m_interpMaskCur ^ 1] : m_zeroMask);
        bindFramebuffer(m_synthFramebuffer[m_synthIndex]);
        setViewport(0, 0, static_cast<GLsizei>(rw), static_cast<GLsizei>(rh));
        setScissorTest(false);
        setBlend(false);
        setDepthTest(false);
        setColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        bindVao(m_emptyVao);
        gl.glDrawArrays(GL_TRIANGLES, 0, 3);
        // The host draws this texture from its own context next, so the writes
        // have to be visible: barrier, then submit. Without the flush the host can
        // sample it before the pass has run, which shows as a black frame - the
        // shared present path does the same thing for the same reason.
        gl.glMemoryBarrier(GL_FRAMEBUFFER_BARRIER_BIT | GL_TEXTURE_UPDATE_BARRIER_BIT);
        gl.glFlush();
        // PS2X_SYNTH_CHECK=1: every 60th synthesized frame, read back both the
        // frame this one was warped from and the synthesized frame itself, and
        // report how bright each is and how much of it is black. Three outcomes
        // mean three different things:
        //   source black, synth black  -> the composed frame was already black
        //   source fine, synth black   -> the warp pass itself is producing black
        //   both fine                  -> the renderer's output is right, so the
        //                                 black is introduced after it, on the way
        //                                 to the display
        // The readback is synchronous, so this is a diagnostic and not a setting:
        // it changes the very timing a race would depend on.
        static const bool s_check = std::getenv("PS2X_SYNTH_CHECK") != nullptr;
        if (s_check)
        {
            static uint64_t s_tick = 0;
            if ((++s_tick % 60u) == 0u)
            {
                auto report = [&](GLuint texture, uint32_t tw, uint32_t th, const char *what)
                {
                    if (texture == 0u || tw == 0u || th == 0u)
                        return;
                    std::vector<uint8_t> px(static_cast<size_t>(tw) * th * 4u, 0u);
                    gl.glPixelStorei(GL_PACK_ALIGNMENT, 4);
                    gl.glGetTextureSubImage(texture, 0, 0, 0, 0, static_cast<GLsizei>(tw), static_cast<GLsizei>(th), 1,
                                            GL_RGBA, GL_UNSIGNED_BYTE, static_cast<GLsizei>(px.size()), px.data());
                    uint64_t sum = 0, black = 0;
                    for (size_t i = 0; i + 3u < px.size(); i += 4u)
                    {
                        const uint32_t luma = px[i] + px[i + 1u] + px[i + 2u];
                        sum += luma;
                        if (luma < 12u)
                            ++black;
                    }
                    const size_t n = static_cast<size_t>(tw) * th;
                    std::cerr << "[gs] synth check " << what << " " << tw << "x" << th << ": mean brightness "
                              << (n != 0u ? static_cast<double>(sum) / static_cast<double>(n * 3u) : 0.0) << ", black "
                              << (n != 0u ? 100.0 * static_cast<double>(black) / static_cast<double>(n) : 0.0) << "%"
                              << std::endl;
                };
                report(m_prevComposedTexture, m_prevComposedWidth, m_prevComposedHeight, "source");
                // The synthesized texture is at the draw size now, not the
                // composed size - reading it at the composed size returned a
                // GL error and a zero buffer, which read as "black".
                report(m_synthTexture[m_synthIndex], rw, rh, "synth ");
            }
        }
        outWidth = rw;
        outHeight = rh;
        // If the host cannot see our textures, come back as pixels instead. The host
        // draws the frame with its own context, so a texture we own is a name it
        // cannot resolve - which is why interpolation does not work on Windows today.
        // PS2X_INTERP_READBACK=1 forces this route anywhere, for testing it on Linux
        // where the share does work.
        m_synthPixelsValid = false;
        static const bool s_forceReadback = std::getenv("PS2X_INTERP_READBACK") != nullptr;
        if (!m_context.sharedWithHost() || s_forceReadback)
        {
            const size_t bytes = static_cast<size_t>(rw) * rh * 4u;
            m_synthPixels.resize(bytes);
            gl.glMemoryBarrier(GL_TEXTURE_UPDATE_BARRIER_BIT | GL_FRAMEBUFFER_BARRIER_BIT);
            gl.glPixelStorei(GL_PACK_ALIGNMENT, 4);
            gl.glGetTextureSubImage(m_synthTexture[m_synthIndex], 0, 0, 0, 0, static_cast<GLsizei>(rw),
                                    static_cast<GLsizei>(rh), 1, GL_RGBA, GL_UNSIGNED_BYTE,
                                    static_cast<GLsizei>(bytes), m_synthPixels.data());
            m_synthPixelsWidth = rw;
            m_synthPixelsHeight = rh;
            m_synthPixelsValid = true;
        }
        return m_synthTexture[m_synthIndex];
    }

    void Renderer::upscalePresentation(const GSPresentationRequest &request, PresentationFrame &frame)
    {
        // Every composed frame is a sample for the interpolation, whatever else is
        // enabled - so this runs before any early return.
        trackCamera(request);
        gpuMark(GpuWork::Present);
        // The host draws the composed frame with raylib between our frames, and
        // if its context shares state with ours those calls change bindings
        // behind the cache's back. Dropping the cache here costs a handful of
        // re-applied calls per frame and removes that whole class of bug.
        invalidateGlState();

        // When every enabled circuit reads a buffer the GPU drew, compose
        // the display from the targets at full resolution (the CPU path's
        // merge); anything else is left to the CPU composition.
        // When the GPU cannot compose this picture (the FMV movies and some
        // cutscenes draw in a way the CPU path handles), the composed pair the
        // interpolation warps between goes stale - and with the display one
        // picture behind, that would freeze the screen on the last composable
        // picture while the movie's audio keeps playing. Drop the pair so the
        // host falls back to the raw picture, and require two fresh composes
        // before interpolating again.
        const auto dropInterpSource = [&]()
        {
            m_lastComposedTexture = 0;
            m_prevComposedTexture = 0;
            m_interpHavePrev = false;
        };
        // Not interpolating (cutscene, or the rate is 60): drop the pair, so
        // that when interpolation resumes it starts from two fresh composes
        // rather than warping across the gap.
        if (!g_gsFrameInterp.load(std::memory_order_relaxed))
            dropInterpSource();
        static const bool s_fieldBob = std::getenv("PS2X_FIELD_BOB") != nullptr;
        if (s_fieldBob)
        {
            dropInterpSource();
            return;
        }
        struct Circuit
        {
            Target *target = nullptr;
            uint32_t x = 0, y = 0, width = 0, height = 0;
        };
        auto circuit = [&](uint64_t dispfb, uint64_t display, Circuit &out) -> bool
        {
            const uint32_t fbp = static_cast<uint32_t>(dispfb & 0x1FFu);
            const uint32_t fbw = static_cast<uint32_t>((dispfb >> 9) & 0x3Fu);
            const uint8_t psm = static_cast<uint8_t>((dispfb >> 15) & 0x1Fu);
            out.x = static_cast<uint32_t>((dispfb >> 32) & 0x7FFu);
            out.y = static_cast<uint32_t>((dispfb >> 43) & 0x7FFu);
            const uint32_t dw = static_cast<uint32_t>((display >> 32) & 0x0FFFu);
            const uint32_t dh = static_cast<uint32_t>((display >> 44) & 0x07FFu);
            const uint32_t magh = static_cast<uint32_t>((display >> 23) & 0x0Fu);
            out.width = (dw + 1u) / (magh + 1u);
            out.height = dh + 1u;
            if (out.width < 64u || out.height < 64u || out.width > 640u || out.height > 512u)
                return false; // the CPU path substitutes defaults here
            for (auto &candidate : m_targets)
            {
                Target &target = *candidate;
                if (target.depth || target.block != fbp * 32u || target.bw != std::max<uint32_t>(fbw, 1u) ||
                    is16Bit(target.psm) != is16Bit(psm))
                    continue;
                if (out.x + out.width > target.width || out.y + out.height > target.usedRows)
                    return false;
                out.target = &target;
                return true;
            }
            return false;
        };
        const bool crt1 = (request.pmode & 1u) != 0u, crt2 = (request.pmode & 2u) != 0u;
        Circuit c1, c2;
        if ((crt1 && !circuit(request.dispfb1, request.display1, c1)) ||
            (crt2 && !circuit(request.dispfb2, request.display2, c2)) || (!crt1 && !crt2))
        {
            dropInterpSource();
            return;
        }
        // A game-specific display source substitution (see GS frontend) is
        // the CPU path's.
        if (request.hasPreferredSource && !(crt1 && crt2) &&
            request.preferredDestFbp == (crt1 ? c1 : c2).target->block / 32u)
        {
            dropInterpSource();
            return;
        }

        GL &gl = m_context.gl;
        const uint32_t s = m_scale;
        const uint32_t width = std::max(crt1 ? c1.width : 0u, crt2 ? c2.width : 0u) * s;
        const uint32_t height = std::max(crt1 ? c1.height : 0u, crt2 ? c2.height : 0u) * s;
        // When the renderer shares the host window's context, the display is
        // composed into one of two exactly-sized textures the host draws
        // directly: no readback, no upload. (Otherwise the growing texture
        // below feeds the CPU readback path.)
        // The pair below is grow-only: it used to be recreated on any
        // display-size change, which churned two full-size textures through the
        // logos/FMV/intro and hitched there.
        // Automatic: at every internal scale, on Linux and Windows. The readback
        // copies through main memory and makes the renderer wait for the GPU: an
        // RX 580 on Windows drew 51 pictures a second at 1x that way, and 58.6
        // shared (2026-12-25, LCS Portland); on the NVIDIA laptop at 3x the copy
        // was ~30% of the render thread (test 11).
        // PS2X_GS_PRESENT_SHARE overrides: 1 forces shared, 0 forces readback.
        const int s_sharePresent = presentShareSetting();
        // Host-side interpolation (the default since 2026-11-22) draws every
        // frame from these shared textures. The old renderer-side synthesis
        // (PS2X_INTERP_OLD=1) shimmers with them and still wants the readback.
        const bool s_oldInterp = std::getenv("PS2X_INTERP_OLD") != nullptr || geomInterp();
        const bool interpOn = g_gsFrameInterp.load(std::memory_order_relaxed);
        const bool autoShare = s_sharePresent < 0 && !(interpOn && s_oldInterp);
        const bool sharePresent = m_context.sharedWithHost() && (s_sharePresent == 1 || autoShare);
        {
            // Say which path is in use when it changes: it depends on the scale and
            // the frame rate setting, so it is not obvious from the outside.
            static int s_reportedPath = -1;
            if (s_reportedPath != (sharePresent ? 1 : 0))
            {
                s_reportedPath = sharePresent ? 1 : 0;
                std::cerr << "[gs] present: " << (sharePresent ? "shared texture" : "readback")
                          << " (scale " << m_scale << ", "
                          << (s_sharePresent < 0 ? "automatic" : "forced by PS2X_GS_PRESENT_SHARE") << ")" << std::endl;
            }
        }
        const uint32_t composedWidth = width, composedHeight = height;
        if (sharePresent)
        {
            // The host draws this texture with raylib, so its filtering has to
            // follow the "smooth filtering" setting here (raylib only sets
            // parameters on textures it loaded itself).
            const GLint filter = ps2HostSettings().smoothFiltering ? GL_LINEAR : GL_NEAREST;
            if (filter != m_presentSharedFilter)
            {
                m_presentSharedFilter = filter;
                for (GLuint texture : m_presentShared)
                {
                    if (texture == 0)
                        continue;
                    gl.glTextureParameteri(texture, GL_TEXTURE_MIN_FILTER, filter);
                    gl.glTextureParameteri(texture, GL_TEXTURE_MAG_FILTER, filter);
                }
            }
        }
        // Grow-only: the display size changes constantly through the logos, the
        // FMV movies and the intro (letterboxing, display-mode switches).
        // Recreating two full-size textures on every change churned VRAM and
        // hitched exactly there; the host samples the used sub-rect instead.
        if (sharePresent && (m_presentShared[0] == 0 || m_presentSharedWidth < width || m_presentSharedHeight < height))
        {
            for (int i = 0; i < kPresentShared; ++i)
            {
                if (m_presentShared[i] != 0)
                    gl.glDeleteTextures(1, &m_presentShared[i]);
                if (m_presentSharedFramebuffer[i] != 0)
                    gl.glDeleteFramebuffers(1, &m_presentSharedFramebuffer[i]);
                m_presentShared[i] = 0;
                m_presentSharedFramebuffer[i] = 0;
            }
            m_presentSharedWidth = std::max(m_presentSharedWidth, width);
            m_presentSharedHeight = std::max(m_presentSharedHeight, height);
            for (int i = 0; i < kPresentShared; ++i)
            {
                gl.glCreateTextures(GL_TEXTURE_2D, 1, &m_presentShared[i]);
                gl.glTextureStorage2D(m_presentShared[i], 1, GL_RGBA8, static_cast<GLsizei>(m_presentSharedWidth),
                                      static_cast<GLsizei>(m_presentSharedHeight));
                // The host samples this with raylib; it can override the filter.
                gl.glTextureParameteri(m_presentShared[i], GL_TEXTURE_MIN_FILTER,
                                       m_presentSharedFilter != 0 ? m_presentSharedFilter : GL_LINEAR);
                gl.glTextureParameteri(m_presentShared[i], GL_TEXTURE_MAG_FILTER,
                                       m_presentSharedFilter != 0 ? m_presentSharedFilter : GL_LINEAR);
                gl.glTextureParameteri(m_presentShared[i], GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                gl.glTextureParameteri(m_presentShared[i], GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                if (m_presentSharedDepth[i] != 0)
                    gl.glDeleteTextures(1, &m_presentSharedDepth[i]);
                if (m_presentSharedMask[i] != 0)
                    gl.glDeleteTextures(1, &m_presentSharedMask[i]);
                gl.glCreateTextures(GL_TEXTURE_2D, 1, &m_presentSharedMask[i]);
                gl.glTextureStorage2D(m_presentSharedMask[i], 1, GL_R8, static_cast<GLsizei>(m_presentSharedWidth),
                                      static_cast<GLsizei>(m_presentSharedHeight));
                gl.glTextureParameteri(m_presentSharedMask[i], GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                gl.glTextureParameteri(m_presentSharedMask[i], GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                gl.glTextureParameteri(m_presentSharedMask[i], GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                gl.glTextureParameteri(m_presentSharedMask[i], GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                for (GLuint *t : {&m_presentSharedFull[i]})
                {
                    if (*t != 0)
                        gl.glDeleteTextures(1, t);
                    gl.glCreateTextures(GL_TEXTURE_2D, 1, t);
                    gl.glTextureStorage2D(*t, 1, GL_RGBA8, static_cast<GLsizei>(m_presentSharedWidth),
                                          static_cast<GLsizei>(m_presentSharedHeight));
                    gl.glTextureParameteri(*t, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                    gl.glTextureParameteri(*t, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                    gl.glTextureParameteri(*t, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                    gl.glTextureParameteri(*t, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                }
                gl.glCreateTextures(GL_TEXTURE_2D, 1, &m_presentSharedDepth[i]);
                gl.glTextureStorage2D(m_presentSharedDepth[i], 1, GL_DEPTH_COMPONENT32F,
                                      static_cast<GLsizei>(m_presentSharedWidth), static_cast<GLsizei>(m_presentSharedHeight));
                gl.glTextureParameteri(m_presentSharedDepth[i], GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                gl.glTextureParameteri(m_presentSharedDepth[i], GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                gl.glTextureParameteri(m_presentSharedDepth[i], GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                gl.glTextureParameteri(m_presentSharedDepth[i], GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                gl.glCreateFramebuffers(1, &m_presentSharedFramebuffer[i]);
                gl.glNamedFramebufferTexture(m_presentSharedFramebuffer[i], GL_COLOR_ATTACHMENT0, m_presentShared[i], 0);
                gl.glNamedFramebufferDrawBuffer(m_presentSharedFramebuffer[i], GL_COLOR_ATTACHMENT0);
            }
        }
        if (!sharePresent && (m_presentTexture == 0 || m_presentWidth < width || m_presentHeight < height))
        {
            if (m_presentTexture != 0)
            {
                gl.glDeleteFramebuffers(1, &m_presentFramebuffer);
                gl.glDeleteTextures(1, &m_presentTexture);
            }
            m_presentWidth = std::max(m_presentWidth, width);
            m_presentHeight = std::max(m_presentHeight, height);
            gl.glCreateTextures(GL_TEXTURE_2D, 1, &m_presentTexture);
            gl.glTextureStorage2D(m_presentTexture, 1, GL_RGBA8, static_cast<GLsizei>(m_presentWidth),
                                  static_cast<GLsizei>(m_presentHeight));
            gl.glCreateFramebuffers(1, &m_presentFramebuffer);
            gl.glNamedFramebufferTexture(m_presentFramebuffer, GL_COLOR_ATTACHMENT0, m_presentTexture, 0);
            gl.glNamedFramebufferDrawBuffer(m_presentFramebuffer, GL_COLOR_ATTACHMENT0);
        }
        if (crt1)
            loadStaleRows(*c1.target, c1.y, c1.y + c1.height - 1u);
        if (crt2)
            loadStaleRows(*c2.target, c2.y, c2.y + c2.height - 1u);

        gpuMark(GpuWork::Present); // the loads above closed it
        const bool both = crt1 && crt2;
        const Circuit &top = crt1 ? c1 : c2; // a lone circuit is drawn as "circuit 1" at full weight
        Program &p = m_compose;
        useProgram(p.id);
        setUniform4i(p, uniform(p, "u_rect1"), static_cast<GLint>(top.x * s), static_cast<GLint>(top.y * s),
                              static_cast<GLint>(top.width * s), static_cast<GLint>(top.height * s));
        if (both)
            setUniform4i(p, uniform(p, "u_rect2"), static_cast<GLint>(c2.x * s), static_cast<GLint>(c2.y * s),
                                  static_cast<GLint>(c2.width * s), static_cast<GLint>(c2.height * s));
        else
            setUniform4i(p, uniform(p, "u_rect2"), 0, 0, 0, 0);
        setUniform3f(p, uniform(p, "u_bg"), float(request.bgcolor & 0xFFu) / 255.0f,
                              float((request.bgcolor >> 8) & 0xFFu) / 255.0f, float((request.bgcolor >> 16) & 0xFFu) / 255.0f);
        const bool mmod = ((request.pmode >> 5) & 1u) != 0u, slbg = ((request.pmode >> 7) & 1u) != 0u;
        const float alp = static_cast<float>((request.pmode >> 8) & 0xFFu) / 255.0f;
        setUniform2f(p, uniform(p, "u_mode"), both ? (mmod ? alp : -1.0f) : 1.0f, both && slbg ? 1.0f : 0.0f);
        gl.glBindTextureUnit(0, top.target->texture);
        gl.glBindTextureUnit(1, both ? c2.target->texture : top.target->texture);
        // Motion blur ("Modern"): the compose draws into its own target and the
        // blur pass reads that and writes the display.
        const bool reproject = g_gsModernBlur.load(std::memory_order_relaxed) && m_blur.id != 0;
        // The overlay mask, so the blur leaves the HUD alone. The mask is per
        // target, and with two display circuits the compose blends them, so it is
        // only usable when both name the same target - which is what field mode
        // does (the two circuits are the two fields of one buffer).
        {
            static const bool s_overlayDebug = std::getenv("PS2X_OVERLAY_MASK_DEBUG") != nullptr;
            // Read the mask from the target the overlays were drawn into (the
            // scene), not from the display: the HUD lives in the scene framebuffer
            // and the copies that carry it to the display happen on only some
            // frames, so a mask read from the display is missing on the others.
            Target *maskTarget = m_overlayTarget != nullptr ? m_overlayTarget : top.target;
            const bool overlayValid = m_maskEnabled && maskTarget->maskTexture != 0;
            gl.glBindTextureUnit(2, overlayValid ? maskTarget->maskTexture : top.target->texture);
            setUniform1f(p, uniform(p, "u_overlayValid"), overlayValid ? 1.0f : 0.0f);
            // In alpha only when the blur will read it: the display texture itself
            // has to stay opaque.
            setUniform1f(p, uniform(p, "u_overlayToAlpha"), (reproject && overlayValid) ? 1.0f : 0.0f);
            setUniform1f(p, uniform(p, "u_overlayDebug"), s_overlayDebug ? 1.0f : 0.0f);
        }
        // Pair pictures with cameras (frame interpolation), by picture change.
        interpPair(both ? std::max(top.target->drawSeq, c2.target->drawSeq) : top.target->drawSeq);
        {
            // The displayed buffer, and the one before it when the game flips
            // between two (a back buffer is drawn while the other is shown).
            const uint32_t shown = static_cast<uint32_t>((crt1 ? request.dispfb1 : request.dispfb2) & 0x1FFu);
            if (shown != s_recDisplayFbp[0])
            {
                s_recDisplayFbp[1] = s_recDisplayFbp[0];
                s_recDisplayFbp[0] = shown;
                g_gsGeomDisplayFbp[1].store(s_recDisplayFbp[1], std::memory_order_relaxed);
                g_gsGeomDisplayFbp[0].store(s_recDisplayFbp[0], std::memory_order_relaxed);
            }
        }
        m_geomRequest = request;
        m_geomHaveRequest = true;
        // (geomOnPictureChange runs after this picture's compose has drawn: it
        // composes the in-between frame with the same program and texture
        // units, which here would replace the ones bound for the real picture.)
        // When this picture starts a new game frame, the last composed picture -
        // the previous game frame - becomes the interpolation source. It is held
        // across the repeats that follow (2-4 VBlanks per game frame), so it is
        // always a copy of its own: the shared present ring is reused every
        // compose. Repeats of the same view leave it alone.
        static const bool s_interpTestKeep = std::getenv("PS2X_FRAME_INTERP_TEST") != nullptr;
        bool sourceCopied = false;
        const bool interpWanted = g_gsFrameInterp.load(std::memory_order_relaxed) || s_interpTestKeep;
        if (interpWanted && m_interpShifted && m_lastComposedTexture != 0 && m_lastComposedWidth == width &&
            m_lastComposedHeight == height)
        {
            GLuint sourceFramebuffer = 0;
            if (m_lastComposedTexture == m_presentTexture)
                sourceFramebuffer = m_presentFramebuffer;
            for (int i = 0; i < kPresentShared && sourceFramebuffer == 0; ++i)
                if (m_lastComposedTexture == m_presentShared[i])
                    sourceFramebuffer = m_presentSharedFramebuffer[i];
            if (sourceFramebuffer != 0)
            {
                // glBlitNamedFramebuffer is affected by the scissor test, and the
                // game leaves its last scissor set from the draw that ended the
                // frame - so without this the copy covers only that small rect and
                // the rest of the interpolation source stays black. That is the
                // "frozen black frame from before the fade-in" the owner saw.
                setScissorTest(false);
                if (m_prevComposedTexture == 0 || m_prevComposedWidth != width || m_prevComposedHeight != height)
                {
                    if (m_prevComposedTexture != 0)
                    {
                        gl.glDeleteFramebuffers(1, &m_prevComposedFramebuffer);
                        gl.glDeleteTextures(1, &m_prevComposedTexture);
                    }
                    gl.glCreateTextures(GL_TEXTURE_2D, 1, &m_prevComposedTexture);
                    gl.glTextureStorage2D(m_prevComposedTexture, 1, GL_RGBA8, static_cast<GLsizei>(width),
                                          static_cast<GLsizei>(height));
                    gl.glTextureParameteri(m_prevComposedTexture, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                    gl.glTextureParameteri(m_prevComposedTexture, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                    gl.glCreateFramebuffers(1, &m_prevComposedFramebuffer);
                    gl.glNamedFramebufferTexture(m_prevComposedFramebuffer, GL_COLOR_ATTACHMENT0,
                                                 m_prevComposedTexture, 0);
                    gl.glNamedFramebufferDrawBuffer(m_prevComposedFramebuffer, GL_COLOR_ATTACHMENT0);
                }
                gl.glBlitNamedFramebuffer(sourceFramebuffer, m_prevComposedFramebuffer, 0, 0, static_cast<GLint>(width),
                                          static_cast<GLint>(height), 0, 0, static_cast<GLint>(width),
                                          static_cast<GLint>(height), GL_COLOR_BUFFER_BIT, GL_NEAREST);
                m_prevComposedWidth = width;
                m_prevComposedHeight = height;
                ++m_prevComposedCopies;
                sourceCopied = true;
            }
        }
        // The old picture's overlay mask goes with it (the newest slot is
        // rewritten after this compose).
        if (sourceCopied)
            m_interpMaskCur ^= 1;
        // A new game frame whose previous picture could not be kept (size
        // change, no composed picture yet): the cameras moved on but the source
        // did not, so warping it would be wrong. Show plain pictures until the
        // next game frame re-establishes the pair.
        if (interpWanted && m_interpShifted && !sourceCopied)
            m_interpHavePrev = false;
        const GLuint displayFramebuffer =
            sharePresent ? m_presentSharedFramebuffer[m_presentSharedIndex] : m_presentFramebuffer;
        if (reproject)
            ensureBlurTargets(gl, width, height);
        bindFramebuffer(reproject ? m_composeFramebuffer : displayFramebuffer);
        setViewport(0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height));
        setScissorTest(false);
        setBlend(false);
        setDepthTest(false);
        setColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        bindVao(m_emptyVao);
        gl.glDrawArrays(GL_TRIANGLES, 0, 3);
        if (reproject)
            blurCompose(gl, width, height, displayFramebuffer);
        // The pictures between the last one and this: the same display, from the
        // targets' other layers.
        uint32_t between = 0;
        const bool freshPicture = m_interpShifted;
        if (sharePresent && freshPicture && m_layerRoom != 0u && !top.target->layersStale && (!both || !c2.target->layersStale))
        {
            between = std::min<uint32_t>(top.target->layersDrawn, m_layerRoom);
            if (m_presentLayerWidth != m_presentSharedWidth || m_presentLayerHeight != m_presentSharedHeight)
            {
                destroyPresentLayers();
                m_presentLayerWidth = m_presentSharedWidth;
                m_presentLayerHeight = m_presentSharedHeight;
            }
            for (uint32_t k = 0; k < between; ++k)
            {
                GLuint &texture = m_presentLayer[m_presentSharedIndex][k];
                GLuint &framebuffer = m_presentLayerFramebuffer[m_presentSharedIndex][k];
                if (texture == 0u)
                {
                    gl.glCreateTextures(GL_TEXTURE_2D, 1, &texture);
                    gl.glTextureStorage2D(texture, 1, GL_RGBA8, static_cast<GLsizei>(m_presentLayerWidth),
                                          static_cast<GLsizei>(m_presentLayerHeight));
                    gl.glTextureParameteri(texture, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                    gl.glTextureParameteri(texture, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                    gl.glCreateFramebuffers(1, &framebuffer);
                    gl.glNamedFramebufferTexture(framebuffer, GL_COLOR_ATTACHMENT0, texture, 0);
                    gl.glNamedFramebufferDrawBuffer(framebuffer, GL_COLOR_ATTACHMENT0);
                }
                gl.glTextureParameteri(texture, GL_TEXTURE_MIN_FILTER, m_presentSharedFilter);
                gl.glTextureParameteri(texture, GL_TEXTURE_MAG_FILTER, m_presentSharedFilter);
                useProgram(p.id);
                gl.glBindTextureUnit(0, top.target->layerTexture[k]);
                gl.glBindTextureUnit(1, both ? c2.target->layerTexture[k] : top.target->layerTexture[k]);
                bindFramebuffer(reproject ? m_composeFramebuffer : framebuffer);
                setViewport(0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height));
                gl.glDrawArrays(GL_TRIANGLES, 0, 3);
                if (reproject)
                    blurCompose(gl, width, height, framebuffer, true);
            }
            if (between != 0u)
                checkLayers(width, height, between);
        }
        m_lastComposedTexture = sharePresent ? m_presentShared[m_presentSharedIndex] : m_presentTexture;
        // Interpolation by geometry: the new picture goes to the host through
        // the synthesis too, right after its midpoint - the presentation
        // readback hands it over one present later, and in between the host
        // would show the older picture after the newer midpoint.
        if (m_interpShifted && geomInterp())
            geomOnPictureChange();
        if (m_interpShifted && geomInterp())
        {
            // The new picture goes to the host through the synthesis too, right
            // after its in-between frame: the presentation readback hands it
            // over one present later, and in between the host would show the
            // older picture after the newer in-between frame.
            if (m_geomCurTexture == 0 || m_geomCurWidth != width || m_geomCurHeight != height)
            {
                for (int i = 0; i < 2; ++i)
                {
                    if (m_geomCurTex[i] != 0)
                    {
                        gl.glDeleteFramebuffers(1, &m_geomCurFbo[i]);
                        gl.glDeleteTextures(1, &m_geomCurTex[i]);
                    }
                    gl.glCreateTextures(GL_TEXTURE_2D, 1, &m_geomCurTex[i]);
                    gl.glTextureStorage2D(m_geomCurTex[i], 1, GL_RGBA8, static_cast<GLsizei>(width),
                                          static_cast<GLsizei>(height));
                    gl.glTextureParameteri(m_geomCurTex[i], GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                    gl.glTextureParameteri(m_geomCurTex[i], GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                    gl.glCreateFramebuffers(1, &m_geomCurFbo[i]);
                    gl.glNamedFramebufferTexture(m_geomCurFbo[i], GL_COLOR_ATTACHMENT0, m_geomCurTex[i], 0);
                    gl.glNamedFramebufferDrawBuffer(m_geomCurFbo[i], GL_COLOR_ATTACHMENT0);
                }
                m_geomCurWidth = width;
                m_geomCurHeight = height;
                m_geomCurTexture = 0;
            }
            m_geomPrevTexture = m_geomCurTexture; // 0 after a resize
            m_geomCurIndex ^= 1;
            setScissorTest(false);
            gl.glBlitNamedFramebuffer(displayFramebuffer, m_geomCurFbo[m_geomCurIndex], 0, 0, static_cast<GLint>(width),
                                      static_cast<GLint>(height), 0, 0, static_cast<GLint>(width),
                                      static_cast<GLint>(height), GL_COLOR_BUFFER_BIT, GL_NEAREST);
            gl.glMemoryBarrier(GL_FRAMEBUFFER_BARRIER_BIT | GL_TEXTURE_UPDATE_BARRIER_BIT);
            gl.glFlush();
            m_geomCurTexture = m_geomCurTex[m_geomCurIndex];
            if (geomMode() == 1)
            {
                // What the host chooses from (geomHostSelect).
                std::lock_guard<std::mutex> lock(m_geomMutex);
                m_geomHost.cur = m_geomCurTexture;
                m_geomHost.prev = m_geomPrevTexture != 0 ? m_geomPrevTexture : m_geomCurTexture;
                m_geomHost.mid = (m_geomPubSeq == m_geomShownSeq && m_geomPubWidth == width && m_geomPubHeight == height)
                                     ? m_geomPubTexture
                                     : 0u;
                m_geomHost.midFence = m_geomHost.mid != 0 ? m_geomMidFence[0] : nullptr;
                m_geomHost.width = width;
                m_geomHost.height = height;
                m_geomHost.pairTime = m_geomPairTime;
                m_geomHost.interval = m_geomInterval;
            }
        }
        m_lastComposedWidth = width;
        m_lastComposedHeight = height;
        g_gsComposedFrames.fetch_add(1u, std::memory_order_relaxed);
        if (interpWanted)
        {
            if (m_interpMask[0] == 0 || m_interpMaskWidth != width || m_interpMaskHeight != height)
            {
                for (int i = 0; i < 2; ++i)
                {
                    if (m_interpMask[i] != 0)
                    {
                        gl.glDeleteFramebuffers(1, &m_interpMaskFramebuffer[i]);
                        gl.glDeleteTextures(1, &m_interpMask[i]);
                    }
                    gl.glCreateTextures(GL_TEXTURE_2D, 1, &m_interpMask[i]);
                    gl.glTextureStorage2D(m_interpMask[i], 1, GL_R8, static_cast<GLsizei>(width), static_cast<GLsizei>(height));
                    gl.glTextureParameteri(m_interpMask[i], GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                    gl.glTextureParameteri(m_interpMask[i], GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                    gl.glCreateFramebuffers(1, &m_interpMaskFramebuffer[i]);
                    gl.glNamedFramebufferTexture(m_interpMaskFramebuffer[i], GL_COLOR_ATTACHMENT0, m_interpMask[i], 0);
                    gl.glNamedFramebufferDrawBuffer(m_interpMaskFramebuffer[i], GL_COLOR_ATTACHMENT0);
                    const float zero = 0.0f;
                    gl.glClearNamedFramebufferfv(m_interpMaskFramebuffer[i], GL_COLOR, 0, &zero);
                }
                m_interpMaskWidth = width;
                m_interpMaskHeight = height;
            }
            Target *snapTarget = m_overlayTarget != nullptr ? m_overlayTarget : top.target;
            const bool snapValid = m_maskEnabled && snapTarget->maskTexture != 0;
            Program &ms = m_maskSnap;
            useProgram(ms.id);
            const int sc = static_cast<int>(m_scale);
            setUniform4i(ms, uniform(ms, "u_rect"), static_cast<GLint>(top.x * sc), static_cast<GLint>(top.y * sc),
                         static_cast<GLint>(top.width * sc), static_cast<GLint>(top.height * sc));
            setUniform1f(ms, uniform(ms, "u_valid"), snapValid ? 1.0f : 0.0f);
            gl.glBindTextureUnit(0, snapValid ? snapTarget->maskTexture : m_zeroMask);
            bindFramebuffer(m_interpMaskFramebuffer[m_interpMaskCur]);
            setViewport(0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height));
            setScissorTest(false);
            setBlend(false);
            setDepthTest(false);
            setColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            bindVao(m_emptyVao);
            gl.glDrawArrays(GL_TRIANGLES, 0, 3);
        }
        static const bool s_align = std::getenv("PS2X_INTERP_ALIGN") != nullptr;
        if (s_align && m_interpPairedNow)
            interpAlignCheck();
        // PS2X_INTERP_SEQ=1: per compose, whether the camera changed (c) and
        // whether the picture's content changed (p, one row across the middle),
        // to measure how far the picture lags the camera latched with it.
        static const bool s_seq = std::getenv("PS2X_INTERP_SEQ") != nullptr;
        if (s_seq && m_lastComposedTexture != 0)
        {
            static std::vector<uint8_t> s_row, s_lastRow;
            s_row.assign(size_t(width) * 4u, 0u);
            gl.glGetTextureSubImage(m_lastComposedTexture, 0, 0, static_cast<GLint>(height / 2u), 0,
                                    static_cast<GLsizei>(width), 1, 1, GL_RGBA, GL_UNSIGNED_BYTE,
                                    static_cast<GLsizei>(s_row.size()), s_row.data());
            const bool pictureChanged = s_row != s_lastRow;
            s_lastRow = s_row;
            static std::string s_line;
            // p: picture changed, c: its camera arrived (pair complete), B: both
            s_line += m_interpPairedNow ? (m_interpShifted ? 'B' : 'c') : (m_interpShifted ? 'p' : '.');
            (void)pictureChanged;
            if (s_line.size() >= 80u)
            {
                std::cerr << "[seq] " << s_line << std::endl;
                s_line.clear();
            }
        }
        // Frame interpolation: the scene's depth beside the picture. The scene is
        // the last depth-writing pass; it lines up with the display when it was
        // drawn into the displayed buffer itself (the usual double buffering).
        // Otherwise there is no depth for this picture.
        GLuint presentDepth = 0, presentScene = 0, presentFull = 0;
        if (sharePresent && interpWanted && m_sceneDepthSnapValid && m_presentSharedDepth[m_presentSharedIndex] != 0)
        {
            // LCS draws the scene into a back buffer (block 4480, depth 8960) and
            // copies it 1:1 to the display (block 0), so the depth target need
            // not belong to the displayed buffer. PS2X_INTERP_DEPTH_STRICT=1
            // takes depth only from the displayed buffer's own pass.
            static const bool s_strict = std::getenv("PS2X_INTERP_DEPTH_STRICT") != nullptr;
            const bool lines = !s_strict || m_sceneDepthColor == top.target;
            const uint32_t sx = top.x * s, sy = top.y * s;
            // The snapshot is taken when the next frame's clear starts, which is
            // before the finished picture reaches the display: measured (edge
            // alignment of colour against depth, LCS at 30 fps), a snapshot
            // belongs to the picture that appears at the next picture change.
            // So the depth is taken when the picture changes and held through
            // its repeats (a later snapshot is already the next scene's).
            const GLuint slot = m_presentSharedDepth[m_presentSharedIndex];
            const int idx = m_presentSharedIndex;
            if (m_interpShifted || m_heldDepthSlot == 0)
            {
                // A new picture: the oldest queued snapshot is its own.
                m_heldDepthSlot = 0;
                m_heldSceneSlot = -1;
                if (m_snapCount > 0)
                {
                    const int q = m_snapHead;
                    m_snapHead = (m_snapHead + 1) % kSnapQueue;
                    --m_snapCount;
                    if (lines && sx + width <= m_sceneDepthSnapW && sy + height <= m_sceneDepthSnapH)
                    {
                        gl.glCopyImageSubData(m_snapDepth[q], GL_TEXTURE_2D, 0, static_cast<GLint>(sx), static_cast<GLint>(sy), 0,
                                              slot, GL_TEXTURE_2D, 0, 0, 0, 0,
                                              static_cast<GLsizei>(width), static_cast<GLsizei>(height), 1);
                        m_heldDepthSlot = slot;
                        if (m_snapWorldValid[q] && sx + width <= m_sceneColorW && sy + height <= m_sceneColorH)
                        {
                            gl.glCopyImageSubData(m_snapWorld[q], GL_TEXTURE_2D, 0, static_cast<GLint>(sx), static_cast<GLint>(sy), 0,
                                                  m_presentSharedFull[idx], GL_TEXTURE_2D, 0, 0, 0, 0,
                                                  static_cast<GLsizei>(width), static_cast<GLsizei>(height), 1);
                            m_heldSceneSlot = idx;
                        }
                    }
                }
            }
            else
            {
                // A repeat of the same picture: carry its depth and world over.
                if (m_heldDepthSlot != slot)
                {
                    gl.glCopyImageSubData(m_heldDepthSlot, GL_TEXTURE_2D, 0, 0, 0, 0, slot, GL_TEXTURE_2D, 0, 0, 0, 0,
                                          static_cast<GLsizei>(width), static_cast<GLsizei>(height), 1);
                    m_heldDepthSlot = slot;
                }
                if (m_heldSceneSlot >= 0 && m_heldSceneSlot != idx)
                {
                    gl.glCopyImageSubData(m_presentSharedFull[m_heldSceneSlot], GL_TEXTURE_2D, 0, 0, 0, 0, m_presentSharedFull[idx],
                                          GL_TEXTURE_2D, 0, 0, 0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height), 1);
                    m_heldSceneSlot = idx;
                }
            }
            presentDepth = m_heldDepthSlot;
            presentFull = m_heldSceneSlot >= 0 ? m_presentSharedFull[idx] : 0u;
            static const bool s_log = std::getenv("PS2X_HOST_INTERP_LOG") != nullptr;
            static uint64_t s_n = 0;
            if (s_log && (++s_n % 120u) == 0u)
                std::cerr << "[interp:depth] scene depth block " << (m_sceneDepth ? m_sceneDepth->block : 0u) << " color block "
                          << (m_sceneDepthColor ? m_sceneDepthColor->block : 0u) << " display block " << top.target->block
                          << " rect " << top.x << "," << top.y << " copied " << (presentDepth != 0) << std::endl;
        }
        // The overlay (HUD) mask this compose snapshotted, beside the picture:
        // the HUD draws no depth, so without it the warp moves the HUD with
        // whatever is behind it.
        GLuint presentMask = 0;
        if (sharePresent && interpWanted && m_interpMask[m_interpMaskCur] != 0 &&
            m_presentSharedMask[m_presentSharedIndex] != 0)
        {
            gl.glCopyImageSubData(m_interpMask[m_interpMaskCur], GL_TEXTURE_2D, 0, 0, 0, 0,
                                  m_presentSharedMask[m_presentSharedIndex], GL_TEXTURE_2D, 0, 0, 0, 0,
                                  static_cast<GLsizei>(width), static_cast<GLsizei>(height), 1);
            presentMask = m_presentSharedMask[m_presentSharedIndex];
        }
        if (sharePresent)
        {
            // Make the write visible to the host's context (it draws this
            // texture next frame; the context's own ordering keeps the GPU
            // work ahead of the sample).
            gl.glMemoryBarrier(GL_TEXTURE_UPDATE_BARRIER_BIT);
            // A fence for the host: a flush only submits, it does not order this
            // context's writes before another context's reads. The host waits on
            // it (glWaitSync) before sampling. The slot's previous fence is four
            // pictures old and long since waited on.
            if (m_presentSharedFence[m_presentSharedIndex] != nullptr)
                gl.glDeleteSync(m_presentSharedFence[m_presentSharedIndex]);
            m_presentSharedFence[m_presentSharedIndex] = gl.glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
            gl.glFlush();
            frame.glFence = m_presentSharedFence[m_presentSharedIndex];
            frame.vsyncTick = request.vsyncTick;
            frame.hasCamera = request.hasCamera;
            frame.camera = request.camera;
            frame.glTexture = m_presentShared[m_presentSharedIndex];
            frame.fresh = freshPicture;
            frame.between = between;
            frame.betweenTimes = m_layerTimes;
            std::copy(std::begin(m_presentLayer[m_presentSharedIndex]), std::end(m_presentLayer[m_presentSharedIndex]), frame.glBetween);
            frame.glDepth = presentDepth;
            frame.glMask = presentMask;
            frame.glScene = presentScene;
            frame.glFull = presentFull;
            frame.glWidth = m_presentSharedWidth;
            frame.glHeight = m_presentSharedHeight;
            frame.width = composedWidth;
            frame.height = composedHeight;
            frame.rowPixels = width;
            frame.displayFbp = frame.sourceFbp = (crt1 ? c1 : c2).target->block / 32u;
            m_presentSharedIndex = (m_presentSharedIndex + 1) % kPresentShared;
            return;
        }

        // The readback is the expensive part of the present and the frame is
        // only ever shown at the host window's size: when the window is
        // smaller than the upscaled frame, downscale on the GPU first (the
        // same bilinear filter the host would apply) and transfer only that.
        // At internal_scale 4 into a 1280x960 window this is ~4x less data.
        uint32_t readWidth = width, readHeight = height;
        GLuint readTexture = m_presentTexture;
        const uint32_t hostWidth = g_gsGpuPresentWidth.load(std::memory_order_relaxed);
        const uint32_t hostHeight = g_gsGpuPresentHeight.load(std::memory_order_relaxed);
        if (hostWidth != 0u && hostHeight != 0u && hostWidth < readWidth && hostHeight < readHeight)
        {
            const double fit = std::min(static_cast<double>(hostWidth) / static_cast<double>(width),
                                        static_cast<double>(hostHeight) / static_cast<double>(height));
            readWidth = std::max<uint32_t>(64u, static_cast<uint32_t>(static_cast<double>(width) * fit) & ~1u);
            readHeight = std::max<uint32_t>(64u, static_cast<uint32_t>(static_cast<double>(height) * fit) & ~1u);
            if (m_readbackTexture == 0 || m_readbackWidth < readWidth || m_readbackHeight < readHeight)
            {
                if (m_readbackTexture != 0)
                {
                    gl.glDeleteFramebuffers(1, &m_readbackFramebuffer);
                    gl.glDeleteTextures(1, &m_readbackTexture);
                }
                m_readbackWidth = std::max(m_readbackWidth, readWidth);
                m_readbackHeight = std::max(m_readbackHeight, readHeight);
                gl.glCreateTextures(GL_TEXTURE_2D, 1, &m_readbackTexture);
                gl.glTextureStorage2D(m_readbackTexture, 1, GL_RGBA8, static_cast<GLsizei>(m_readbackWidth),
                                      static_cast<GLsizei>(m_readbackHeight));
                gl.glCreateFramebuffers(1, &m_readbackFramebuffer);
                gl.glNamedFramebufferTexture(m_readbackFramebuffer, GL_COLOR_ATTACHMENT0, m_readbackTexture, 0);
                gl.glNamedFramebufferDrawBuffer(m_readbackFramebuffer, GL_COLOR_ATTACHMENT0);
            }
            gl.glBlitNamedFramebuffer(m_presentFramebuffer, m_readbackFramebuffer, 0, 0, static_cast<GLint>(width),
                                      static_cast<GLint>(height), 0, 0, static_cast<GLint>(readWidth),
                                      static_cast<GLint>(readHeight), GL_COLOR_BUFFER_BIT, GL_LINEAR);
            readTexture = m_readbackTexture;
        }
        gl.glMemoryBarrier(GL_TEXTURE_UPDATE_BARRIER_BIT | GL_FRAMEBUFFER_BARRIER_BIT);
        gl.glPixelStorei(GL_PACK_ALIGNMENT, 4);
        const uint32_t displayFbp = (crt1 ? c1 : c2).target->block / 32u;
        // Asynchronous by default. A read straight into client memory makes the
        // driver finish every command queued so far before it returns, so the
        // renderer (and the game behind it) waited out the whole frame on the
        // GPU before submitting the next: CPU and GPU never overlapped, and the
        // wait grew with the internal scale. On NVIDIA the wait is a spin in the
        // driver's own thread. Instead the copy goes into a pack buffer with a
        // fence, and the frame handed over is the one copied a present earlier,
        // which is done by the time it is wanted. One frame of display latency.
        // PS2X_GS_ASYNC_READBACK=0 restores the synchronous read.
        static const bool s_asyncReadback = []()
        {
            const char *env = std::getenv("PS2X_GS_ASYNC_READBACK");
            return env == nullptr || std::atoi(env) != 0;
        }();
        if (!s_asyncReadback)
        {
            std::vector<uint8_t> out(static_cast<size_t>(readWidth) * readHeight * 4u);
            gl.glGetTextureSubImage(readTexture, 0, 0, 0, 0, static_cast<GLsizei>(readWidth),
                                    static_cast<GLsizei>(readHeight), 1, GL_RGBA, GL_UNSIGNED_BYTE,
                                    static_cast<GLsizei>(out.size()), out.data());
            frame.pixels = std::move(out);
            frame.width = readWidth;
            frame.height = readHeight;
            frame.rowPixels = readWidth;
            frame.displayFbp = frame.sourceFbp = displayFbp;
        }
        else
        {
            constexpr uint32_t kRing = sizeof(m_readbackRing) / sizeof(m_readbackRing[0]);
            const size_t bytes = static_cast<size_t>(readWidth) * readHeight * 4u;
            ReadbackSlot &slot = m_readbackRing[m_readbackNext];
            if (slot.fence != nullptr)
            {
                // Not collected (the ring wrapped): it is overwritten below.
                gl.glDeleteSync(slot.fence);
                slot.fence = nullptr;
            }
            if (slot.buffer == 0 || slot.capacity < bytes)
            {
                if (slot.buffer != 0)
                {
                    if (slot.mapped != nullptr)
                        gl.glUnmapNamedBuffer(slot.buffer);
                    gl.glDeleteBuffers(1, &slot.buffer);
                }
                slot.mapped = nullptr;
                // In client memory and mapped once: reading a finished copy is
                // then a plain memcpy, where mapping a device buffer per frame
                // could make the driver copy it down there and then.
                gl.glCreateBuffers(1, &slot.buffer);
                const GLbitfield persistent = GL_MAP_READ_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;
                gl.glNamedBufferStorage(slot.buffer, static_cast<GLsizeiptr>(bytes), nullptr,
                                        persistent | GL_CLIENT_STORAGE_BIT);
                slot.mapped = static_cast<const uint8_t *>(
                    gl.glMapNamedBufferRange(slot.buffer, 0, static_cast<GLsizeiptr>(bytes), persistent));
                slot.capacity = bytes;
            }
            gl.glBindBuffer(GL_PIXEL_PACK_BUFFER, slot.buffer);
            gl.glGetTextureSubImage(readTexture, 0, 0, 0, 0, static_cast<GLsizei>(readWidth),
                                    static_cast<GLsizei>(readHeight), 1, GL_RGBA, GL_UNSIGNED_BYTE,
                                    static_cast<GLsizei>(bytes), nullptr);
            gl.glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
            slot.fence = gl.glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
            slot.width = readWidth;
            slot.height = readHeight;
            slot.displayFbp = displayFbp;
            slot.serial = ++m_readbackSerial;
            // Start the GPU on it now rather than at the next flush point.
            gl.glFlush();
            m_readbackNext = (m_readbackNext + 1u) % kRing;

            // Hand over the newest copy the GPU has finished - never wait for
            // one. On a busy driver (an NVIDIA laptop in a dense cutscene) the
            // frame copied a present ago is often not done yet, and waiting for
            // it here held this thread, which backed up the GS frontend, the
            // VU1 worker and the game thread behind it. Nothing finished yet:
            // the host keeps the frame it has, and a later VBlank collects this
            // one (PollPresentation).
            // But never more than three presents in flight: with nothing else
            // holding it back this thread could queue seconds of work ahead
            // of a busy driver, and the newest *finished* frame then lagged
            // just as far - the picture froze for seconds while the game ran
            // on (seen on the laptop once the stream rings stopped stalling).
            // Waiting for the oldest copy keeps the GPU at most three frames
            // behind (two was tight enough that a busy driver's short bursts
            // stalled this thread, and the pipeline behind it, on the laptop).
            constexpr int kMaxInFlight = 3;
            {
                int pending = 0;
                ReadbackSlot *oldest = nullptr;
                for (ReadbackSlot &other : m_readbackRing)
                    if (other.fence != nullptr)
                    {
                        ++pending;
                        if (oldest == nullptr || other.serial < oldest->serial)
                            oldest = &other;
                    }
                // One copy is added per present, so one wait restores the cap.
                if (pending > kMaxInFlight)
                    gl.glClientWaitSync(oldest->fence, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull);
            }
            uint32_t &s_unchangedStreak = m_readbackUnchangedStreak;
            if (ReadbackSlot *ready = newestFinishedReadback())
            {
                takeReadback(*ready, frame);
                readWidth = ready->width;
                readHeight = ready->height;
                // A visible hold: the picture did not change for this many presents.
                if (s_unchangedStreak >= 10u)
                    std::fprintf(stderr, "[gs] display held for %u presents waiting for the GPU\n", s_unchangedStreak);
                s_unchangedStreak = 0;
            }
            else
            {
                frame.unchanged = true;
                ++s_unchangedStreak;
            }
        }
        // PS2X_GS_PRESENT_DUMP=<prefix>: write presented frames 20..80 as binary
        // PPMs <prefix>_NNN.ppm, for A/B checks. Every present, so consecutive
        // frames can be compared - the field alternation shows there.
        if (const char *dumpPath = std::getenv("PS2X_GS_PRESENT_DUMP"))
        {
            static int s_presents = 0;
            ++s_presents;
            if (s_presents >= 20 && s_presents <= 80)
            {
                char path[1024];
                std::snprintf(path, sizeof(path), "%s_%03d.ppm", dumpPath, s_presents);
                if (FILE *f = std::fopen(path, "wb"))
                {
                    std::fprintf(f, "P6\n%u %u\n255\n", readWidth, readHeight);
                    for (size_t i = 0; i < frame.pixels.size(); i += 4u)
                    {
                        const uint8_t rgb[3] = {frame.pixels[i], frame.pixels[i + 1u], frame.pixels[i + 2u]};
                        std::fwrite(rgb, 1, 3, f);
                    }
                    std::fclose(f);
                }
            }
        }
    }

    Renderer::ReadbackSlot *Renderer::newestFinishedReadback()
    {
        GL &gl = m_context.gl;
        ReadbackSlot *newest = nullptr;
        for (ReadbackSlot &slot : m_readbackRing)
        {
            if (slot.fence == nullptr || (newest != nullptr && slot.serial < newest->serial))
                continue;
            const GLenum state = gl.glClientWaitSync(slot.fence, 0, 0);
            if (state == GL_ALREADY_SIGNALED || state == GL_CONDITION_SATISFIED)
                newest = &slot;
        }
        if (newest != nullptr)
            for (ReadbackSlot &slot : m_readbackRing)
                if (slot.fence != nullptr && slot.serial < newest->serial)
                {
                    // Superseded by a newer finished copy.
                    gl.glDeleteSync(slot.fence);
                    slot.fence = nullptr;
                }
        return newest;
    }

    void Renderer::takeReadback(ReadbackSlot &slot, PresentationFrame &frame)
    {
        GL &gl = m_context.gl;
        gl.glClientWaitSync(slot.fence, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull); // finished already, normally
        gl.glDeleteSync(slot.fence);
        slot.fence = nullptr;
        const size_t bytes = static_cast<size_t>(slot.width) * slot.height * 4u;
        if (slot.mapped != nullptr)
        {
            frame.pixels = gsTakeFrameBuffer(); // reuses its capacity
            frame.pixels.assign(slot.mapped, slot.mapped + bytes);
        }
        else if (const void *mapped = gl.glMapNamedBufferRange(slot.buffer, 0, static_cast<GLsizeiptr>(bytes), GL_MAP_READ_BIT))
        {
            // One pass (resize would zero the buffer first).
            const uint8_t *src = static_cast<const uint8_t *>(mapped);
            frame.pixels = gsTakeFrameBuffer(); // reuses its capacity
            frame.pixels.assign(src, src + bytes);
            gl.glUnmapNamedBuffer(slot.buffer);
        }
        else
            frame.pixels.assign(bytes, 0u);
        frame.width = slot.width;
        frame.height = slot.height;
        frame.rowPixels = slot.width;
        frame.displayFbp = frame.sourceFbp = slot.displayFbp;
    }

    bool Renderer::collectPendingReadback(PresentationFrame &frame)
    {
        const Ps2SamplerPhase samplerPhase{"present"};
        if (!m_gpu)
            return false;
        ReadbackSlot *ready = newestFinishedReadback();
        if (ready == nullptr)
            return false;
        takeReadback(*ready, frame);
        m_readbackUnchangedStreak = 0; // the picture moved on
        return true;
    }

    void Renderer::gpuMark(GpuWork work)
    {
        if (!m_gpuTimers)
            return;
        // Consecutive draws share one span. A query pair per draw costs about
        // as much GPU time as the draw itself at ~1000 draws a frame, which
        // made `draw` in the [gs:gputime] line meaningless (test 19/20 read
        // 8-12 ms on the laptop while merging draws changed nothing).
        if (m_gpuQueryOpen && m_gpuOpenWork == work && work == GpuWork::Draw)
            return;
        GL &gl = m_context.gl;
        if (m_gpuQueryOpen)
            gl.glEndQuery(GL_TIME_ELAPSED);
        GLuint query = 0;
        if (!m_gpuFreeQueries.empty())
        {
            query = m_gpuFreeQueries.back();
            m_gpuFreeQueries.pop_back();
        }
        else
            gl.glGenQueries(1, &query);
        gl.glBeginQuery(GL_TIME_ELAPSED, query);
        m_gpuQueryOpen = true;
        m_gpuOpenWork = work;
        m_gpuMarks.push_back({query, work});
    }

    void Renderer::gpuEnd()
    {
        if (!m_gpuQueryOpen)
            return;
        m_context.gl.glEndQuery(GL_TIME_ELAPSED);
        m_gpuQueryOpen = false;
        m_gpuOpenWork = GpuWork::Idle;
    }

    void Renderer::gpuTimersFrameEnd()
    {
        if (!m_gpuTimers)
            return;
        gpuEnd();
        GL &gl = m_context.gl;
        size_t done = 0;
        for (; done < m_gpuMarks.size(); ++done)
        {
            GLint available = 0;
            gl.glGetQueryObjectiv(m_gpuMarks[done].query, GL_QUERY_RESULT_AVAILABLE, &available);
            if (!available)
                break;
            GLuint64 ns = 0;
            gl.glGetQueryObjectui64v(m_gpuMarks[done].query, GL_QUERY_RESULT, &ns);
            m_gpuWorkNs[static_cast<int>(m_gpuMarks[done].work)] += static_cast<double>(ns);
            m_gpuFreeQueries.push_back(m_gpuMarks[done].query);
        }
        m_gpuMarks.erase(m_gpuMarks.begin(), m_gpuMarks.begin() + static_cast<std::ptrdiff_t>(done));
        // PS2X_GS_GPU_TIMERS_FRAMES=<n>: report every n presents (default 300;
        // gs_replay makes a new renderer per pass, so short captures need less).
        static const uint32_t s_timerFrames = []()
        {
            const char *env = std::getenv("PS2X_GS_GPU_TIMERS_FRAMES");
            const long n = env ? std::strtol(env, nullptr, 10) : 300;
            return static_cast<uint32_t>(n > 0 ? n : 300);
        }();
        if (++m_gpuTimerFrames < s_timerFrames)
            return;
        static const char *kNames[] = {"draw", "load", "resolve", "feedback", "transfer", "present", "idle"};
        double total = 0.0;
        std::fprintf(stderr, "[gs:gputime] scale=%u ms/present:", m_scale);
        for (int i = 0; i < static_cast<int>(GpuWork::Idle); ++i)
        {
            std::fprintf(stderr, " %s=%.2f", kNames[i], m_gpuWorkNs[i] / 1e6 / m_gpuTimerFrames);
            total += m_gpuWorkNs[i];
            m_gpuWorkNs[i] = 0.0;
        }
        std::fprintf(stderr, " busy=%.2f ringStalls=%u\n", total / 1e6 / m_gpuTimerFrames, m_ringStalls);
        m_ringStalls = 0;
        m_gpuTimerFrames = 0;
    }

    void Renderer::setDrawParams(const DrawParams &params)
    {
        // As PCSX2's GSDeviceOGL does for its constant buffers: only a block that
        // differs from the bound one is written (to the stream ring) and bound,
        // one call in place of the ~27 glProgramUniform* a draw used to need.
        if (m_drawParamsBound && std::memcmp(&params, &m_drawParams, sizeof(DrawParams)) == 0)
            return;
        m_drawParams = params;
        m_drawParamsBound = true;
        GL &gl = m_context.gl;
        if (m_streamRing)
        {
            bool recreated = false;
            const size_t offset =
                ringAlloc(m_uniformRing, sizeof(DrawParams), static_cast<size_t>(m_uboAlign), 4u << 20, recreated);
            if (offset != SIZE_MAX)
            {
                std::memcpy(m_uniformRing.base + offset, &params, sizeof(DrawParams));
                gl.glBindBufferRange(GL_UNIFORM_BUFFER, 0, m_uniformRing.buffer, static_cast<GLintptr>(offset),
                                     sizeof(DrawParams));
                return;
            }
        }
        // No persistent mapping: one small buffer, updated in place.
        if (m_drawParamsBuffer == 0)
        {
            gl.glCreateBuffers(1, &m_drawParamsBuffer);
            gl.glNamedBufferStorage(m_drawParamsBuffer, sizeof(DrawParams), nullptr, GL_DYNAMIC_STORAGE_BIT);
        }
        gl.glNamedBufferSubData(m_drawParamsBuffer, 0, sizeof(DrawParams), &params);
        gl.glBindBufferBase(GL_UNIFORM_BUFFER, 0, m_drawParamsBuffer);
    }

    size_t Renderer::ringAlloc(StreamRing &ring, size_t bytes, size_t align, size_t initialSize, bool &recreated)
    {
        // Eight segments of a 64 MiB ring: a stall needs the GPU most of a lap
        // behind. (8 MiB in four stalled the NVIDIA laptop in dense cutscenes,
        // where its driver runs well behind the render thread.)
        constexpr int kSegments = 8;
        GL &gl = m_context.gl;
        recreated = false;
        if (ring.buffer == 0 || bytes > ring.size / kSegments)
        {
            destroyStreamRing(ring);
            size_t size = initialSize;
            while (bytes > size / kSegments)
                size *= 2u;
            // Where the ring lives. Without the client-storage and read bits
            // Mesa puts it in video memory: each write goes over PCIe, and the
            // next locked instruction waits until they have all arrived (~10%
            // of this thread on an RX 9070 XT). With them it is ordinary memory
            // the GPU reads. NVIDIA must not: the 2070 Super fell from 59.5 to
            // 53 fps, the GPU at 100%. Windows AMD drivers: not measured yet.
            static const bool s_cached = [&gl]()
            {
                if (const char *env = std::getenv("PS2X_GS_RING_CACHED"))
                    return std::atoi(env) != 0;
                const auto *vendor = reinterpret_cast<const char *>(gl.glGetString(GL_VENDOR));
                const auto *version = reinterpret_cast<const char *>(gl.glGetString(GL_VERSION));
                return vendor != nullptr && version != nullptr && std::strstr(vendor, "AMD") != nullptr &&
                       std::strstr(version, "Mesa") != nullptr;
            }();
            const GLbitfield flags = GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT |
                                     (s_cached ? GL_MAP_READ_BIT : 0u);
            gl.glCreateBuffers(1, &ring.buffer);
            const size_t whole = size + (&ring == &m_vertexRing ? size / 8u : 0u); // see m_vertexRing
            gl.glNamedBufferStorage(ring.buffer, static_cast<GLsizeiptr>(whole), nullptr,
                                    flags | (s_cached ? GL_CLIENT_STORAGE_BIT : 0u));
            ring.base = static_cast<uint8_t *>(gl.glMapNamedBufferRange(ring.buffer, 0, static_cast<GLsizeiptr>(whole), flags));
            if (ring.base == nullptr)
            {
                std::cerr << "[gs:gpu] persistent buffer mapping failed; streaming with glBufferSubData" << std::endl;
                gl.glDeleteBuffers(1, &ring.buffer);
                ring = StreamRing{};
                return SIZE_MAX;
            }
            ring.size = size;
            recreated = true;
        }
        const size_t segmentSize = ring.size / kSegments;
        size_t offset = (ring.head + align - 1u) / align * align;
        // Never straddle two segments: a segment's fence has to come after
        // every command that reads from it.
        if (offset / segmentSize != (offset + bytes - 1u) / segmentSize)
            offset = (offset / segmentSize + 1u) * segmentSize;
        if (offset + bytes > ring.size)
            offset = 0;
        const int segment = static_cast<int>(offset / segmentSize);
        if (segment != ring.segment)
        {
            // Every command reading the segment being left has been submitted.
            if (ring.fence[ring.segment] != nullptr)
                gl.glDeleteSync(ring.fence[ring.segment]);
            ring.fence[ring.segment] = gl.glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
            // The one being entered was last used a full lap ago.
            if (ring.fence[segment] != nullptr)
            {
                if (gl.glClientWaitSync(ring.fence[segment], GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull) != GL_ALREADY_SIGNALED)
                    ++m_ringStalls;
                gl.glDeleteSync(ring.fence[segment]);
                ring.fence[segment] = nullptr;
            }
            ring.segment = segment;
        }
        ring.head = offset + bytes;
        return offset;
    }

    bool Renderer::ringFollows(const StreamRing &ring, size_t end, size_t bytes)
    {
        const size_t segment = ring.size / 8u;
        return ring.buffer != 0 && ring.head == end && end / segment == static_cast<size_t>(ring.segment) &&
               (end + bytes - 1u) / segment == static_cast<size_t>(ring.segment);
    }

    void Renderer::destroyStreamRing(StreamRing &ring)
    {
        GL &gl = m_context.gl;
        for (GLsync &fence : ring.fence)
        {
            if (fence != nullptr)
                gl.glDeleteSync(fence);
            fence = nullptr;
        }
        if (ring.buffer != 0)
        {
            gl.glUnmapNamedBuffer(ring.buffer);
            gl.glDeleteBuffers(1, &ring.buffer);
        }
        ring = StreamRing{};
    }

    void Renderer::destroyReadbackRing()
    {
        GL &gl = m_context.gl;
        for (ReadbackSlot &slot : m_readbackRing)
        {
            if (slot.fence != nullptr)
                gl.glDeleteSync(slot.fence);
            if (slot.buffer != 0)
            {
                if (slot.mapped != nullptr)
                    gl.glUnmapNamedBuffer(slot.buffer);
                gl.glDeleteBuffers(1, &slot.buffer);
            }
            slot = ReadbackSlot{};
        }
    }

    void Renderer::setScale(uint32_t scale)
    {
        m_requestedScale.store(std::clamp<uint32_t>(scale, 1u, 8u), std::memory_order_relaxed);
    }

    void Renderer::applyPendingScale()
    {
        const uint32_t scale = m_requestedScale.load(std::memory_order_relaxed);
        if (!m_gpu || scale == m_scale)
            return;
        // Targets carry everything VRAM lacks: put it there, then rebuild
        // them at the new size from VRAM as they are drawn again.
        flushBatch();
        m_syncReason = "rescale";
        resolveRange(0u, kLocalMemoryBytes);
        destroyTargets();
        m_scale = scale;
        std::cerr << "[gs:gpu] internal resolution x" << m_scale << std::endl;
    }

    void Renderer::destroyTargets()
    {
        GL &gl = m_context.gl;
        for (auto &entry : m_framebuffers)
            gl.glDeleteFramebuffers(1, &entry.second);
        m_framebuffers.clear();
        for (auto &entry : m_shadowFramebuffers)
            gl.glDeleteFramebuffers(1, &entry.second);
        m_shadowFramebuffers.clear();
        if (m_shadowFeedback != 0)
            gl.glDeleteTextures(1, &m_shadowFeedback);
        m_shadowFeedback = 0;
        m_shadowFeedbackWidth = m_shadowFeedbackHeight = 0;
        for (auto &target : m_targets)
        {
            gl.glDeleteFramebuffers(1, &target->loadFramebuffer);
            gl.glDeleteTextures(1, &target->texture);
            if (target->shadowTexture != 0)
                gl.glDeleteTextures(1, &target->shadowTexture);
            for (GLuint view : target->layerTexture)
                if (view != 0u)
                    gl.glDeleteTextures(1, &view);
            if (target->array != 0u)
                gl.glDeleteTextures(1, &target->array);
            if (target->loadAllFramebuffer != 0u)
                gl.glDeleteFramebuffers(1, &target->loadAllFramebuffer);
            if (target->maskTexture != 0)
            {
                gl.glDeleteFramebuffers(1, &target->maskFramebuffer);
                gl.glDeleteTextures(1, &target->maskTexture);
            }
        }
        m_targets.clear();
        updateTargetPages();
        // m_overlayTarget points into m_targets, so it dangles the moment the
        // targets are destroyed. The interpolation samples it, so a stale
        // pointer there would be a read of freed memory.
        m_overlayTarget = nullptr;
        m_sceneDepth = nullptr;
        m_sceneDepthColor = nullptr;
        if (m_feedbackTexture != 0)
            gl.glDeleteTextures(1, &m_feedbackTexture);
        m_feedbackTexture = 0;
        if (m_zeroMask != 0)
            gl.glDeleteTextures(1, &m_zeroMask);
        m_zeroMask = 0;
        m_feedbackWidth = m_feedbackHeight = 0;
        m_drawColor = m_drawDepth = nullptr;
        destroyBlurTargets();
        for (int i = 0; i < kSynthRing; ++i)
        {
            if (m_synthTexture[i] != 0)
            {
                gl.glDeleteFramebuffers(1, &m_synthFramebuffer[i]);
                gl.glDeleteTextures(1, &m_synthTexture[i]);
                m_synthTexture[i] = m_synthFramebuffer[i] = 0;
            }
        }
        if (m_synthReadbackTexture != 0)
        {
            gl.glDeleteFramebuffers(1, &m_synthReadbackFramebuffer);
            gl.glDeleteTextures(1, &m_synthReadbackTexture);
            m_synthReadbackTexture = m_synthReadbackFramebuffer = 0;
        }
        if (m_prevComposedTexture != 0)
        {
            gl.glDeleteFramebuffers(1, &m_prevComposedFramebuffer);
            gl.glDeleteTextures(1, &m_prevComposedTexture);
            m_prevComposedTexture = m_prevComposedFramebuffer = 0;
        }
    }

    bool Renderer::clearFramebuffer(const GSContext &context, uint32_t rgba)
    {
        readbackVram();
        const bool cleared = m_cpu->ClearFramebuffer(context, rgba);
        uploadVram(0u, kLocalMemoryBytes);
        return cleared;
    }

    uint32_t Renderer::consumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
    {
        return m_cpu->ConsumeLocalToHostBytes(dst, maxBytes);
    }

    uint32_t Renderer::readVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y)
    {
        readbackVram();
        m_cpu->TextureFlush();
        return m_cpu->ReadVram(psm, base, bw, x, y);
    }

    void Renderer::writeVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
    {
        readbackVram();
        m_cpu->WriteVram(psm, base, bw, x, y, value);
        uploadVram(0u, kLocalMemoryBytes);
    }

    void Renderer::snapshotVram(std::vector<uint8_t> &out)
    {
        readbackVram();
        m_cpu->SnapshotVram(out);
    }

    GSTransferSnapshot Renderer::transferSnapshot()
    {
        if (!m_gpu || m_cpuTransfer)
            return m_cpu->GetTransferSnapshot();
        return m_transferState;
    }
}
