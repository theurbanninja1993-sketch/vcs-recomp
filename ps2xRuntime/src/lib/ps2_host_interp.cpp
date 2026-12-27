// Frame interpolation on the host thread, at draw time.
//
// The first design synthesized frames on the renderer's thread and the host
// drew "the latest finished one" - requested for an earlier refresh, queued
// behind ~1000 GS batches per picture - so the phase on screen lagged by a
// varying number of refreshes and stepped backwards when it caught up; and the
// textures crossed contexts with only a flush. Measured with PS2X_HOST_RING
// (tools/host_ring_analyze.py): 83 of 599 steps went backwards at 180 Hz.
//
// Here the renderer only publishes each picture (a ring of shared textures, a
// fence each, the VBlank it was requested at and the camera that drew it, from
// the VIF1-stamped camera stream). The host keeps the last few *distinct*
// pictures, places "now" on the game's VBlank clock, shows the game a fixed
// latency behind it, and warps the bracketing pair itself in one pass - so the
// phase of every shown frame is exactly the phase of its refresh.
//
// Measured on a steady turn at 180 Hz (LCS, PS2X_HOST_RING): native 30 fps
// gives even 1.2 px steps every refresh (sd 0.23, no repeats, none backwards);
// with the 60 fps patch, no backward steps (the old path: 83 of 599).
//
// Inert unless frame interpolation is on (frame rate above 60, or
// PS2X_FRAME_INTERP); PS2X_INTERP_OLD=1 keeps the renderer-side path.
// Diagnostics: PS2X_HOST_INTERP_LOG=1/2/3, PS2X_INTERP_LATENCY (VBlanks added
// to the longest recent picture gap, default 1), PS2X_INTERP_FOV_SCALE,
// PS2X_HOST_INTERP_ONEWAY=1.
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_camera.h"
#include "runtime/ps2_memory.h"

#include "raylib.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

#if defined(_WIN32)
#define PS2X_GLAPI __stdcall
#else
#define PS2X_GLAPI
#endif

extern "C" void *glfwGetProcAddress(const char *name);
extern std::atomic<int64_t> g_ps2GenlockPeriodNs; // ps2_runtime.cpp: above 0 while the game follows the display
extern std::atomic<int64_t> g_ps2VBlankHostNs;    // EeScheduler.cpp
extern std::atomic<uint64_t> g_ps2VBlankHostTick; // EeScheduler.cpp

namespace
{
    constexpr double kVBlankSeconds = 1001.0 / 60000.0; // NTSC field

    struct Picture
    {
        uint32_t texture = 0, glWidth = 0, glHeight = 0;
        uint32_t depth = 0; // the scene's depth (GL_DEPTH_COMPONENT32F), 0: none
        uint32_t mask = 0;  // overlay (HUD) mask, R8, 0: none
        uint32_t scene = 0, full = 0; // world before the HUD / finished buffer (0: none)
        uint32_t width = 0, height = 0; // the picture's area in the texture
        double tick = 0.0; // the VBlank it was requested at (its game time)
        Ps2CameraState camera{};
    };

    struct State
    {
        bool loaded = false;
        Shader shader{};
        int locNext = -1, locWarp[3] = {-1, -1, -1}, locBack[3] = {-1, -1, -1}, locT = -1, locUvScale = -1,
            locTexel = -1, locOneWay = -1;
        Shader depthShader{};
        int dNext = -1, dDepthA = -1, dDepthB = -1, dR = -1, dP = -1, dView = -1, dT = -1, dUvScale = -1, dTexel = -1,
            dZ = -1, dAgree = -1, dMaskA = -1, dMaskB = -1, dHud = -1, dSplit = -1, dDebugHud = -1;
        uint32_t zeroMask = 0;
        using WaitSync = void(PS2X_GLAPI *)(void *, unsigned int, uint64_t);
        WaitSync waitSync = nullptr;
        using GetTexImage = void(PS2X_GLAPI *)(unsigned int, int, unsigned int, unsigned int, int, void *);
        GetTexImage getTexImage = nullptr;
        using ActiveTexture = void(PS2X_GLAPI *)(unsigned int);
        using BindTexture = void(PS2X_GLAPI *)(unsigned int, unsigned int);
        ActiveTexture activeTexture = nullptr;
        BindTexture bindTexture = nullptr;
        uint64_t lastFrameId = ~0ull;
        std::vector<Picture> history; // oldest first, distinct cameras only
    };

    State &state()
    {
        static State s;
        return s;
    }

    // GLSL 330 (the host window's context can be 3.3 core, e.g. NVIDIA on
    // Windows): raylib's default vertex shader feeds fragTexCoord, texture0 is
    // the previous picture and texNext the newest. The warp math and its
    // conventions are the renderer's synthesis shader's, unchanged, except that
    // fragTexCoord is already v-down (row 0 is the picture's top), so there is
    // no flip.
    const char *kFragment = R"(#version 330
in vec2 fragTexCoord;
in vec4 fragColor;
uniform sampler2D texture0; // previous picture
uniform sampler2D texNext;  // newest picture
uniform vec3 u_warp0;       // output -> previous picture (v-down, normalised)
uniform vec3 u_warp1;
uniform vec3 u_warp2;
uniform vec3 u_back0;       // output -> newest picture
uniform vec3 u_back1;
uniform vec3 u_back2;
uniform float u_t;          // 0 = previous picture, 1 = newest
uniform vec2 u_uvScale;     // picture-normalised -> texture coordinates
uniform vec2 u_texel;       // one texel in texture coordinates
uniform float u_oneWay;     // 1: the previous picture warped forward only
out vec4 finalColor;
void main()
{
    vec2 uvD = fragTexCoord / u_uvScale;
    // Static pixels (HUD, minimap, text): identical in place in both pictures,
    // with their neighbours - show them unwarped.
    float diff = 0.0;
    for (int i = 0; i < 5; ++i)
    {
        vec2 o = i == 0 ? vec2(0.0) : (i == 1 ? vec2(u_texel.x, 0.0) : (i == 2 ? vec2(-u_texel.x, 0.0) :
                 (i == 3 ? vec2(0.0, u_texel.y) : vec2(0.0, -u_texel.y))));
        vec3 d = abs(texture(texNext, fragTexCoord + o).rgb - texture(texture0, fragTexCoord + o).rgb);
        diff = max(diff, max(d.r, max(d.g, d.b)));
    }
    // Near-exact identity, not "similar": the HUD is bit-identical from one
    // picture to the next, while a moving world almost never is. The renderer's
    // 2% threshold held still most of a dark, low-contrast room (measured: the
    // interpolated steps shrank to a fifth).
    if (diff < 0.006)
    {
        finalColor = vec4(texture(texNext, fragTexCoord).rgb, 1.0);
        return;
    }
    vec3 q = mat3(u_warp0, u_warp1, u_warp2) * vec3(uvD, 1.0);
    vec2 src = q.xy / q.z;
    vec3 r = mat3(u_back0, u_back1, u_back2) * vec3(uvD, 1.0);
    vec2 nxt = r.xy / r.z;
    const float edge = 0.002;
    float inPrev = (all(greaterThanEqual(src, vec2(-edge))) && all(lessThanEqual(src, vec2(1.0 + edge))) && q.z > 0.0) ? 1.0 : 0.0;
    float inNext = (all(greaterThanEqual(nxt, vec2(-edge))) && all(lessThanEqual(nxt, vec2(1.0 + edge))) && r.z > 0.0) ? 1.0 : 0.0;
    float wPrev = (1.0 - u_t) * inPrev;
    float wNext = u_t * inNext * (1.0 - u_oneWay);
    if (wPrev + wNext <= 0.0)
    {
        wPrev = inPrev;
        wNext = inNext;
    }
    vec3 a = texture(texture0, clamp(src, vec2(0.0), vec2(1.0)) * u_uvScale).rgb;
    vec3 b = texture(texNext, clamp(nxt, vec2(0.0), vec2(1.0)) * u_uvScale).rgb;
    vec3 colour = wPrev + wNext <= 0.0 ? a : (a * wPrev + b * wNext) / (wPrev + wNext);
    finalColor = vec4(colour, 1.0);
}
)";

    // The depth-aware warp. Each picture comes with the scene's depth (raw GS Z
    // / 2^32; view distance = u_zA / (Z - u_zB), fitted on LCS by reprojection
    // error between dumped pictures, PS2X_INTERP_DUMP). For every output pixel
    // the point it shows is found in each picture by fixed-point iteration -
    // guess a distance, project into the picture, read that picture's depth
    // there, repeat - so every pixel moves by its own distance: no parallax
    // error, nothing doubled. The two pictures are blended only where they
    // agree; where they disagree (something the camera does not explain - a
    // walking ped, a disocclusion) the picture nearer in time is shown alone.
    const char *kDepthFragment = R"(#version 330
in vec2 fragTexCoord;
in vec4 fragColor;
uniform sampler2D texture0; // picture A (older)
uniform sampler2D texNext;  // picture B (newer)
uniform sampler2D depthA;
uniform sampler2D depthB;
uniform sampler2D maskA;    // overlay (HUD) masks: nonzero where the HUD is
uniform sampler2D maskB;
uniform vec3 u_R[9];        // camera bases as rows (right, up, front): A, B, shown
uniform vec3 u_P[3];        // camera positions relative to the shown camera
uniform vec2 u_view[3];     // tan(half fov) x, y
uniform float u_t;
uniform vec2 u_uvScale;
uniform vec2 u_texel;
uniform vec2 u_z;           // distance = u_z.x / (Z - u_z.y)
uniform float u_agree;      // max colour difference blended
uniform float u_hudTest;    // 1: detect screen-fixed pixels (HUD)
uniform float u_debugHud;   // PS2X_INTERP_DEBUG_HUD=1: tint the HUD-classified pixels
uniform float u_split;      // 1: texture0/texNext are the worlds without HUD; maskB is B's finished buffer
out vec4 finalColor;

float dist(sampler2D d, vec2 uv)
{
    float z = texture(d, uv * u_uvScale).r * 4294967296.0;
    return z > u_z.y + 1.0 ? u_z.x / (z - u_z.y) : 1.0e6;
}
vec3 rayOf(vec2 uv, vec2 view) { return vec3((uv.x - 0.5) * 2.0 * view.x, (0.5 - uv.y) * 2.0 * view.y, 1.0); }
// world (relative to the shown camera) -> picture uv; z: distance along its axis
vec3 project(vec3 X, int k)
{
    vec3 c = X - u_P[k];
    vec3 v = vec3(dot(u_R[k * 3], c), dot(u_R[k * 3 + 1], c), dot(u_R[k * 3 + 2], c));
    return vec3(v.x / v.z / (2.0 * u_view[k].x) + 0.5, 0.5 - v.y / v.z / (2.0 * u_view[k].y), v.z);
}
vec3 unproject(vec2 uv, float d, int k)
{
    vec3 r = rayOf(uv, u_view[k]) * d;
    return u_P[k] + r.x * u_R[k * 3] + r.y * u_R[k * 3 + 1] + r.z * u_R[k * 3 + 2];
}
// Find where the output pixel's point lies in picture k, starting the search
// at distance dT. w: 1 found, 0 not. dOut: the distance of the surface found.
vec2 search(vec2 uvOut, sampler2D d, int k, float dT, out float w, out float dOut)
{
    vec3 rayT = rayOf(uvOut, u_view[2]);
    vec3 rayW = rayT.x * u_R[6] + rayT.y * u_R[7] + rayT.z * u_R[8];
    vec3 q = vec3(uvOut, 1.0);
    for (int i = 0; i < 6; ++i)
    {
        q = project(rayW * dT, k);
        vec2 uv = clamp(q.xy, vec2(0.0), vec2(1.0));
        vec3 X = unproject(uv, dist(d, uv), k);
        dT = max(dot(X, u_R[8]), 0.05);
    }
    // Consistency: the point found must project back onto this pixel.
    vec2 uv = clamp(q.xy, vec2(0.0), vec2(1.0));
    float du = dist(d, uv);
    vec3 X = unproject(uv, du, k);
    vec3 back = project(X, 2);
    float err = length((back.xy - uvOut) / u_texel * u_uvScale);
    bool inside = all(greaterThanEqual(q.xy, vec2(0.0))) && all(lessThanEqual(q.xy, vec2(1.0))) && q.z > 0.0;
    w = inside ? err : 1.0e9; // the caller judges the reprojection error
    dOut = du;
    return uv;
}
// At an outline the depth under the output pixel may belong to the other
// side of the edge, so search from both a near and a far start. If both are
// consistent the nearer surface hides the farther one. If neither is, report
// the farther landing so an uncovered gap fills with background, not with a
// smear of the object's edge.
vec2 locate(vec2 uvOut, sampler2D d, int k, out float w, out float dOut)
{
    float wN, dN, wF, dF;
    vec2 uvN = search(uvOut, d, k, dist(d, uvOut), wN, dN);
    vec2 uvF = search(uvOut, d, k, 1.0e6, wF, dF);
    // wN/wF hold reprojection errors (px). The usual (near-start) answer wins
    // whenever it is plausible; the far start only rescues pixels where it
    // clearly fails and the far answer is exact - a solid surface is never
    // replaced by what lies behind it.
    w = 1.0; dOut = dN;
    if (wN < 1.5) return uvN;
    if (wN > 4.0 && wF < 0.75 && dF > dN * 1.5) { dOut = dF; return uvF; }
    w = 0.0;
    return uvN;
}
void main()
{
    vec2 uvD = fragTexCoord / u_uvScale;
    // Static pixels (HUD, minimap, text): identical in both pictures.
    float diff = 0.0;
    for (int i = 0; i < 5; ++i)
    {
        vec2 o = i == 0 ? vec2(0.0) : (i == 1 ? vec2(u_texel.x, 0.0) : (i == 2 ? vec2(-u_texel.x, 0.0) :
                 (i == 3 ? vec2(0.0, u_texel.y) : vec2(0.0, -u_texel.y))));
        vec3 d = abs(texture(texNext, fragTexCoord + o).rgb - texture(texture0, fragTexCoord + o).rgb);
        diff = max(diff, max(d.r, max(d.g, d.b)));
    }
    if (u_split > 0.0)
    {
        // The HUD boundary: the newest picture's HUD is exactly where its
        // finished buffer differs from its world.
        vec3 full = texture(maskB, fragTexCoord).rgb;
        vec3 hd = abs(full - texture(texNext, fragTexCoord).rgb);
        if (max(hd.r, max(hd.g, hd.b)) > 0.004)
        {
            finalColor = vec4(u_debugHud > 0.0 ? mix(full, vec3(1.0, 0.0, 1.0), 0.6) : full, 1.0);
            return;
        }
    }
    else if (diff < 0.006)
    {
        finalColor = vec4(texture(texNext, fragTexCoord).rgb, 1.0);
        return;
    }
    float wA, wB, dA, dB;
    vec2 uvA = locate(uvD, depthA, 0, wA, dA);
    vec2 uvB = locate(uvD, depthB, 1, wB, dB);
    vec3 a = texture(texture0, uvA * u_uvScale).rgb;
    vec3 b = texture(texNext, uvB * u_uvScale).rgb;
    // The HUD sits still on screen while the world moves under it, and it
    // draws no depth. So test both readings over a neighbourhood: if the two
    // pictures match better unwarped than warped, this is the HUD (or
    // something else fixed to the screen) - show it unwarped.
    if (u_hudTest > 0.0 && u_split <= 0.0)
    {
        float still = 0.0, moved = 0.0;
        for (int j = -1; j <= 1; ++j)
            for (int i = -1; i <= 1; ++i)
            {
                vec2 o = vec2(float(i), float(j)) * 2.0 * u_texel;
                vec2 on = o / u_uvScale;
                vec3 s0 = texture(texture0, fragTexCoord + o).rgb - texture(texNext, fragTexCoord + o).rgb;
                vec3 s1 = texture(texture0, (uvA + on) * u_uvScale).rgb - texture(texNext, (uvB + on) * u_uvScale).rgb;
                still += dot(abs(s0), vec3(1.0));
                moved += dot(abs(s1), vec3(1.0));
            }
        if (still < moved * 0.5)
        {
            finalColor = vec4(texture(texNext, fragTexCoord).rgb, 1.0);
            return;
        }
    }
    vec3 colour;
    if (wA > 0.0 && wB > 0.0)
    {
        // Agreement over a small neighbourhood, so the decision is solid
        // across a moving object (peds draw no depth, so the camera cannot
        // explain them) rather than flickering pixel by pixel.
        float worst = 0.0;
        for (int i = 0; i < 5; ++i)
        {
            vec2 o = (i == 0 ? vec2(0.0) : (i == 1 ? vec2(3.0, 0.0) : (i == 2 ? vec2(-3.0, 0.0) :
                     (i == 3 ? vec2(0.0, 3.0) : vec2(0.0, -3.0))))) * u_texel / u_uvScale;
            vec3 ca = texture(texture0, (uvA + o) * u_uvScale).rgb;
            vec3 cb = texture(texNext, (uvB + o) * u_uvScale).rgb;
            vec3 dd = abs(ca - cb);
            worst = max(worst, max(dd.r, max(dd.g, dd.b)));
        }
        colour = worst < u_agree ? mix(a, b, u_t) : (u_t < 0.5 ? a : b);
    }
    else if (wA > 0.0)
        colour = a;
    else if (wB > 0.0)
        colour = b;
    else
        colour = u_t < 0.5 ? a : b;
    finalColor = vec4(colour, 1.0);
}
)";

    bool load(State &s)
    {
        if (s.loaded)
            return s.shader.id != 0;
        s.loaded = true;
        s.waitSync = reinterpret_cast<State::WaitSync>(glfwGetProcAddress("glWaitSync"));
        s.getTexImage = reinterpret_cast<State::GetTexImage>(glfwGetProcAddress("glGetTextureImage"));
        s.activeTexture = reinterpret_cast<State::ActiveTexture>(glfwGetProcAddress("glActiveTexture"));
        s.bindTexture = reinterpret_cast<State::BindTexture>(glfwGetProcAddress("glBindTexture"));
        s.shader = LoadShaderFromMemory(nullptr, kFragment);
        if (s.shader.id == 0 || !IsShaderValid(s.shader))
        {
            std::cerr << "[interp:host] warp shader failed to compile; interpolation off" << std::endl;
            s.shader.id = 0;
            return false;
        }
        s.locNext = GetShaderLocation(s.shader, "texNext");
        const char *warp[3] = {"u_warp0", "u_warp1", "u_warp2"};
        const char *back[3] = {"u_back0", "u_back1", "u_back2"};
        for (int i = 0; i < 3; ++i)
        {
            s.locWarp[i] = GetShaderLocation(s.shader, warp[i]);
            s.locBack[i] = GetShaderLocation(s.shader, back[i]);
        }
        s.locT = GetShaderLocation(s.shader, "u_t");
        s.locUvScale = GetShaderLocation(s.shader, "u_uvScale");
        s.locTexel = GetShaderLocation(s.shader, "u_texel");
        s.locOneWay = GetShaderLocation(s.shader, "u_oneWay");
        s.depthShader = LoadShaderFromMemory(nullptr, kDepthFragment);
        if (s.depthShader.id == 0 || !IsShaderValid(s.depthShader))
        {
            std::cerr << "[interp:host] depth warp shader failed to compile; camera-only warp" << std::endl;
            s.depthShader.id = 0;
        }
        else
        {
            Shader &d = s.depthShader;
            s.dNext = GetShaderLocation(d, "texNext");
            s.dDepthA = GetShaderLocation(d, "depthA");
            s.dDepthB = GetShaderLocation(d, "depthB");
            s.dR = GetShaderLocation(d, "u_R");
            s.dP = GetShaderLocation(d, "u_P");
            s.dView = GetShaderLocation(d, "u_view");
            s.dT = GetShaderLocation(d, "u_t");
            s.dUvScale = GetShaderLocation(d, "u_uvScale");
            s.dTexel = GetShaderLocation(d, "u_texel");
            s.dZ = GetShaderLocation(d, "u_z");
            s.dAgree = GetShaderLocation(d, "u_agree");
            s.dHud = GetShaderLocation(d, "u_hudTest");
            s.dSplit = GetShaderLocation(d, "u_split");
            s.dDebugHud = GetShaderLocation(d, "u_debugHud");
            s.dMaskA = GetShaderLocation(d, "maskA");
            s.dMaskB = GetShaderLocation(d, "maskB");
            // A 1x1 empty mask for pictures that came without one.
            Image blank = GenImageColor(1, 1, Color{0, 0, 0, 0});
            s.zeroMask = LoadTextureFromImage(blank).id;
            UnloadImage(blank);
        }
        std::cerr << "[interp:host] host-side frame interpolation ready" << std::endl;
        return true;
    }

    bool sameCamera(const Ps2CameraState &a, const Ps2CameraState &b)
    {
        for (int i = 0; i < 3; ++i)
            if (a.front[i] != b.front[i] || a.pos[i] != b.pos[i] || a.up[i] != b.up[i])
                return false;
        return true;
    }

    // A cut, or the game snapping the camera round: warping across it smears.
    bool isCut(const Ps2CameraState &a, const Ps2CameraState &b)
    {
        const float dot = a.front[0] * b.front[0] + a.front[1] * b.front[1] + a.front[2] * b.front[2];
        const float dx = a.pos[0] - b.pos[0], dy = a.pos[1] - b.pos[1], dz = a.pos[2] - b.pos[2];
        return dot < 0.7071f /* 45 degrees: a fast mouse turn is not a cut */ || dx * dx + dy * dy + dz * dz > 9.0f /* 3 units */;
    }

    Texture2D asTexture(const Picture &p)
    {
        Texture2D t{};
        t.id = p.texture;
        t.width = static_cast<int>(p.glWidth);
        t.height = static_cast<int>(p.glHeight);
        t.mipmaps = 1;
        t.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
        return t;
    }
}

static bool g_interpDumpKey = false;

// Orders the host context's next commands after the renderer's writes to a
// shared present texture (a GPU-side wait: it does not block this thread).
// The renderer composes in its own context and fences each slot; drawing the
// slot without this wait relies on both contexts sharing one GPU queue, which
// Mesa happens to give and NVIDIA does not (the host then samples a slot that
// is still being composed and still holds the picture from 8 presents ago).
void ps2HostWaitPictureFence(void *fence)
{
    using WaitSync = void(PS2X_GLAPI *)(void *, unsigned int, uint64_t);
    using ClientWaitSync = unsigned int(PS2X_GLAPI *)(void *, unsigned int, uint64_t);
    static const WaitSync s_waitSync = reinterpret_cast<WaitSync>(glfwGetProcAddress("glWaitSync"));
    if (fence == nullptr || s_waitSync == nullptr)
        return;
    // PS2X_PRESENT_FENCE_STATS=1: how often the picture was not finished yet
    // when the host first drew it (without the wait, those draws showed a
    // partly composed slot).
    static const bool s_stats = std::getenv("PS2X_PRESENT_FENCE_STATS") != nullptr;
    if (s_stats)
    {
        static const ClientWaitSync s_clientWait =
            reinterpret_cast<ClientWaitSync>(glfwGetProcAddress("glClientWaitSync"));
        static uint64_t s_waits = 0, s_pending = 0;
        constexpr unsigned int kTimeoutExpired = 0x911B; // GL_TIMEOUT_EXPIRED
        if (s_clientWait != nullptr && s_clientWait(fence, 0u, 0u) == kTimeoutExpired)
            ++s_pending;
        if (++s_waits % 600u == 0u)
            std::cerr << "[present:fence] pictures=" << s_waits << " unfinished-at-first-draw=" << s_pending << std::endl;
    }
    s_waitSync(fence, 0u, ~0ull /* GL_TIMEOUT_IGNORED */);
}
// PS2X_INTERP_DUMP=<dir>,<firstTick>,<count>: write pictures, their depth and
// camera out (calibration of the depth mapping; tools/interp_depth_fit.py).
static void dumpPicture(State &s, const Picture &p)
{
    static const char *s_env = std::getenv("PS2X_INTERP_DUMP");
    if (s_env == nullptr || s.getTexImage == nullptr)
        return;
    static std::string s_dir;
    static double s_first = 0.0;
    static int s_left = -1;
    if (s_left >= 0 && g_interpDumpKey)
    {
        g_interpDumpKey = false;
        s_left = 8; // F6: the next 8 pictures, from now
        s_first = 0.0;
        std::cerr << "[interp:host] F6: dumping the next 8 pictures" << std::endl;
    }
    if (s_left < 0)
    {
        std::string e = s_env;
        const size_t c1 = e.find(','), c2 = e.find(',', c1 + 1);
        s_dir = e.substr(0, c1);
        s_first = c1 != std::string::npos ? std::atof(e.c_str() + c1 + 1) : 0.0;
        s_left = c2 != std::string::npos ? std::atoi(e.c_str() + c2 + 1) : 4;
    }
    if (s_left == 0 || p.tick < s_first)
        return;
    --s_left;
    const size_t n = size_t(p.glWidth) * p.glHeight;
    std::vector<uint8_t> rgba(n * 4u);
    std::vector<float> z(n);
    s.getTexImage(p.texture, 0, 0x1908 /*GL_RGBA*/, 0x1401 /*UNSIGNED_BYTE*/, int(rgba.size()), rgba.data());
    if (p.depth != 0)
        s.getTexImage(p.depth, 0, 0x1902 /*GL_DEPTH_COMPONENT*/, 0x1406 /*FLOAT*/, int(z.size() * 4u), z.data());
    const std::string base = s_dir + "/pic_" + std::to_string(uint64_t(p.tick));
    if (FILE *f = std::fopen((base + ".bin").c_str(), "wb"))
    {
        const uint32_t hdr[4] = {p.glWidth, p.glHeight, p.width, p.height};
        std::fwrite(hdr, 4, 4, f);
        std::fwrite(&p.camera, sizeof(p.camera), 1, f);
        std::fwrite(rgba.data(), 1, rgba.size(), f);
        std::fwrite(z.data(), 4, z.size(), f);
        std::vector<uint8_t> m(n, 0u);
        if (p.mask != 0)
            s.getTexImage(p.mask, 0, 0x1903 /*GL_RED*/, 0x1401, int(m.size()), m.data());
        std::fwrite(m.data(), 1, m.size(), f);
        std::vector<uint8_t> full(n * 4u, 0u);
        if (p.full != 0)
            s.getTexImage(p.full, 0, 0x1908, 0x1401, int(full.size()), full.data());
        std::fwrite(full.data(), 1, full.size(), f);
        std::fclose(f);
    }
    std::cerr << "[interp:host] dumped " << base << std::endl;
}

// Take in the latched picture (once per host frame). False: no usable picture.
static void observe(State &s, const GS &gs)
{
    HostPicture pic;
    const bool got = gs.latchedHostPicture(pic);
    {
        static const bool s_log = std::getenv("PS2X_HOST_INTERP_LOG") != nullptr;
        static uint64_t s_n = 0;
        if (s_log && (s_n++ % 180u) == 0u)
            std::cerr << "[interp:host] latched got=" << got << " tex=" << pic.glTexture << " frameId=" << pic.frameId
                      << " tick=" << pic.vsyncTick << " hasCamera=" << pic.hasCamera << " camValid=" << pic.camera.valid
                      << " fence=" << pic.glFence << std::endl;
    }
    // An empty latch is normal: the GPU backend is asynchronous, and a VBlank
    // whose picture is not finished yet latches nothing - the picture arrives
    // at a later latch. Nothing new, then; keep the history.
    if (!got)
        return;
    if (pic.frameId == s.lastFrameId)
        return;
    s.lastFrameId = pic.frameId;
    // The renderer wrote this texture from its own context: order our reads
    // after its writes (a GPU-side wait, it does not block the host).
    if (pic.glFence != nullptr && s.waitSync != nullptr)
        s.waitSync(pic.glFence, 0u, ~0ull /* GL_TIMEOUT_IGNORED */);
    // A different picture size (the internal scale changed): the older
    // pictures were composed at the old size, and the draw samples one source
    // rect for both, so start over rather than blend across the change.
    if (!s.history.empty() && (s.history.back().width != pic.width || s.history.back().height != pic.height))
        s.history.clear();
    if (!pic.hasCamera || !pic.camera.valid)
    {
        s.history.clear();
        s.history.push_back({pic.glTexture, pic.glWidth, pic.glHeight, pic.glDepth, pic.glMask, pic.glScene, pic.glFull, pic.width, pic.height,
                             static_cast<double>(pic.vsyncTick), pic.camera});
        return;
    }
    Picture entry{pic.glTexture, pic.glWidth, pic.glHeight, pic.glDepth, pic.glMask, pic.glScene, pic.glFull, pic.width, pic.height,
                  static_cast<double>(pic.vsyncTick), pic.camera};
    dumpPicture(s, entry);
    if (!s.history.empty() && s.history.back().camera.valid && sameCamera(s.history.back().camera, pic.camera))
    {
        // The same game frame shown again (a field flip, a repeat present):
        // not a new position. Adopt its texture - same content, a newer slot,
        // so the ring's oldest slots can be reused safely - but keep the time
        // the content first appeared.
        Picture &last = s.history.back();
        last.texture = pic.glTexture;
        last.glWidth = pic.glWidth;
        last.glHeight = pic.glHeight;
        last.depth = pic.glDepth;
        last.mask = pic.glMask;
        last.scene = pic.glScene;
        last.full = pic.glFull;
        return;
    }
    if (!s.history.empty() && s.history.back().camera.valid && isCut(s.history.back().camera, pic.camera))
        s.history.clear();
    s.history.push_back(entry);
    if (s.history.size() > 8u)
        s.history.erase(s.history.begin());
}

// Draws the interpolated picture into dst (srcRect: the texture area the
// normal path draws). False: nothing drawn, draw the latched picture as usual.
// One picture from the history, unwarped. The fallbacks draw from the history
// rather than handing back to the caller: the latest latched picture can be
// newer than the history's newest (handed over this very frame), and showing it
// for one refresh and then the interpolation again was a jump forward and back.
static bool drawPlain(const Picture &p, Rectangle srcRect, Rectangle dstRect)
{
    DrawTexturePro(asTexture(p), srcRect, dstRect, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
    return true;
}

// PS2X_HOST_INTERP_LOG=1: why a frame was not interpolated (every 120th).
static void why(const char *reason, const State &s, double show = 0.0)
{
    static const char *s_env = std::getenv("PS2X_HOST_INTERP_LOG");
    static const int s_level = s_env ? std::atoi(s_env) : 0;
    static uint64_t s_n = 0;
    if (s_level <= 0 || (s_level < 2 && (s_n++ % 120u) != 0u))
        return;
    std::cerr << "[interp:host] " << reason << " history=" << s.history.size();
    for (const Picture &p : s.history)
        std::cerr << " [tick " << p.tick << " cam " << p.camera.valid << " yaw " << p.camera.front[0] << "]";
    std::cerr << " show=" << show << std::endl;
}

// Camera basis as rows (right, up, front), orthonormalised.
static void cameraRows(const float f0[3], const float u0[3], float R[9])
{
    float f[3] = {f0[0], f0[1], f0[2]};
    const float fl = std::sqrt(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
    for (float &v : f)
        v /= fl;
    float r[3] = {f[1] * u0[2] - f[2] * u0[1], f[2] * u0[0] - f[0] * u0[2], f[0] * u0[1] - f[1] * u0[0]};
    const float rl = std::sqrt(r[0] * r[0] + r[1] * r[1] + r[2] * r[2]);
    for (float &v : r)
        v /= rl;
    const float u[3] = {r[1] * f[2] - r[2] * f[1], r[2] * f[0] - r[0] * f[2], r[0] * f[1] - r[1] * f[0]};
    for (int i = 0; i < 3; ++i)
    {
        R[i] = r[i];
        R[3 + i] = u[i];
        R[6 + i] = f[i];
    }
}

static float envFloat(const char *name, float fallback)
{
    const char *env = std::getenv(name);
    return env ? static_cast<float>(std::atof(env)) : fallback;
}

static bool drawDepth(State &s, const Picture &pa, const Picture &pb, float t, Rectangle srcRect, Rectangle dstRect)
{
    // Fitted on LCS (indoor turn and walk, 5 picture pairs): distance =
    // 3e5 / raw Z, and the view 0.85x the flat-warp calibration's.
    static const float s_zA = envFloat("PS2X_INTERP_ZA", 3.0e5f);
    static const float s_zB = envFloat("PS2X_INTERP_ZB", 0.0f);
    static const float s_fov = envFloat("PS2X_INTERP_DEPTH_FOV", 0.85f);
    static const float s_agree = envFloat("PS2X_INTERP_AGREE", 0.08f);
    const Ps2CameraState &ca = pa.camera, &cb = pb.camera;
    // The shown camera: positions and look vectors interpolated.
    float ft[3], ut[3], pt[3];
    for (int i = 0; i < 3; ++i)
    {
        ft[i] = ca.front[i] + (cb.front[i] - ca.front[i]) * t;
        ut[i] = ca.up[i] + (cb.up[i] - ca.up[i]) * t;
        pt[i] = ca.pos[i] + (cb.pos[i] - ca.pos[i]) * t;
    }
    float R[27], P[9], V[6];
    cameraRows(ca.front, ca.up, R);
    cameraRows(cb.front, cb.up, R + 9);
    cameraRows(ft, ut, R + 18);
    for (int i = 0; i < 3; ++i)
    {
        P[i] = ca.pos[i] - pt[i];
        P[3 + i] = cb.pos[i] - pt[i];
        P[6 + i] = 0.0f;
    }
    V[0] = ca.viewX * s_fov;
    V[1] = ca.viewY * s_fov;
    V[2] = cb.viewX * s_fov;
    V[3] = cb.viewY * s_fov;
    V[4] = (ca.viewX + (cb.viewX - ca.viewX) * t) * s_fov;
    V[5] = (ca.viewY + (cb.viewY - ca.viewY) * t) * s_fov;
    // With the HUD boundary, warp the worlds and put B's HUD back on top.
    static const bool s_noSplit = std::getenv("PS2X_INTERP_NOSPLIT") != nullptr;
    // LCS composes the world in its scene buffer, copies it to the display and
    // draws the HUD there: the scene buffer at the frame's end (full) is the
    // world, and the HUD is where the displayed picture differs from it.
    const bool split = !s_noSplit && pa.full != 0 && pb.full != 0;
    Texture2D ta = asTexture(pa), tb = asTexture(pb);
    const uint32_t displayB = pb.texture;
    if (split)
    {
        ta.id = pa.full;
        tb.id = pb.full;
    }
    const float splitF = split ? 1.0f : 0.0f;
    Texture2D da = ta, db = tb;
    da.id = pa.depth;
    db.id = pb.depth;
    const float uvScale[2] = {srcRect.width / static_cast<float>(std::max(1, ta.width)),
                              srcRect.height / static_cast<float>(std::max(1, ta.height))};
    const float texel[2] = {1.0f / static_cast<float>(std::max(1, ta.width)),
                            1.0f / static_cast<float>(std::max(1, ta.height))};
    const float z[2] = {s_zA, s_zB};
    Shader &sh = s.depthShader;
    BeginShaderMode(sh);
    SetShaderValueV(sh, s.dR, R, SHADER_UNIFORM_VEC3, 9);
    SetShaderValueV(sh, s.dP, P, SHADER_UNIFORM_VEC3, 3);
    SetShaderValueV(sh, s.dView, V, SHADER_UNIFORM_VEC2, 3);
    SetShaderValue(sh, s.dT, &t, SHADER_UNIFORM_FLOAT);
    SetShaderValue(sh, s.dUvScale, uvScale, SHADER_UNIFORM_VEC2);
    SetShaderValue(sh, s.dTexel, texel, SHADER_UNIFORM_VEC2);
    SetShaderValue(sh, s.dZ, z, SHADER_UNIFORM_VEC2);
    SetShaderValue(sh, s.dAgree, &s_agree, SHADER_UNIFORM_FLOAT);
    static const float s_hud = envFloat("PS2X_INTERP_HUD_TEST", 1.0f);
    SetShaderValue(sh, s.dHud, &s_hud, SHADER_UNIFORM_FLOAT);
    SetShaderValueTexture(sh, s.dNext, tb);
    SetShaderValueTexture(sh, s.dDepthA, da);
    SetShaderValueTexture(sh, s.dDepthB, db);
    Texture2D ma = ta, mb = tb;
    ma.id = pa.mask != 0 ? pa.mask : s.zeroMask;
    mb.id = split ? displayB : (pb.mask != 0 ? pb.mask : s.zeroMask);
    SetShaderValue(sh, s.dSplit, &splitF, SHADER_UNIFORM_FLOAT);
    static const float s_debugHud = envFloat("PS2X_INTERP_DEBUG_HUD", 0.0f);
    SetShaderValue(sh, s.dDebugHud, &s_debugHud, SHADER_UNIFORM_FLOAT);
    // raylib binds at most four extra textures per draw; the masks go on
    // units 6 and 7 by hand (raylib does not use them).
    const int unitA = 6, unitB = 7;
    SetShaderValue(sh, s.dMaskA, &unitA, SHADER_UNIFORM_INT);
    SetShaderValue(sh, s.dMaskB, &unitB, SHADER_UNIFORM_INT);
    s.activeTexture(0x84C0u + 6u);
    s.bindTexture(0x0DE1u, ma.id);
    s.activeTexture(0x84C0u + 7u);
    s.bindTexture(0x0DE1u, mb.id);
    s.activeTexture(0x84C0u);
    DrawTexturePro(ta, srcRect, dstRect, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
    EndShaderMode();
    return true;
}

bool ps2HostInterpDraw(const GS &gs, Rectangle srcRect, Rectangle dstRect)
{
    State &s = state();
    if (!load(s))
        return false;
    if (IsKeyPressed(KEY_F6))
        g_interpDumpKey = true;
    observe(s, gs);
    if (s.history.size() < 2u)
    {
        why("fewer than two pictures", s);
        return false;
    }

    // Now on the game's VBlank clock, and the game time to show: a fixed
    // latency behind - one picture interval plus a VBlank, so the picture that
    // ends the pair has normally been composed and handed over already.
    const int64_t vblankNs = g_ps2VBlankHostNs.load(std::memory_order_acquire);
    const double vblankTick = static_cast<double>(g_ps2VBlankHostTick.load(std::memory_order_relaxed));
    const int64_t nowNs =
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (vblankNs == 0)
        return false;
    const double since = std::clamp(static_cast<double>(nowNs - vblankNs) * 1e-9 / kVBlankSeconds, 0.0, 2.0);
    const Picture &newest = s.history.back();
    // The latency: the longest recent gap between pictures (the game skips a
    // VBlank now and then, and draws every other one without the 60 fps
    // patch) plus a VBlank for the asynchronous hand-over. It eases toward
    // that target rather than jumping: making it follow the last pair's gap
    // moved the shown time by a whole VBlank in one refresh whenever the gap
    // changed - a lurch on screen.
    double longest = 1.0;
    for (size_t i = 1; i < s.history.size(); ++i)
        longest = std::max(longest, std::min(s.history[i].tick - s.history[i - 1u].tick, 4.0));
    static const double s_extra = []()
    {
        const char *env = std::getenv("PS2X_INTERP_LATENCY");
        return env ? std::atof(env) : 1.0;
    }();
    const double target = longest + s_extra;
    static double s_latency = 0.0;
    static int64_t s_lastNs = 0;
    const double dt = s_lastNs != 0 ? std::clamp(static_cast<double>(nowNs - s_lastNs) * 1e-9, 0.0, 0.1) : 0.0;
    s_lastNs = nowNs;
    if (s_latency <= 0.0)
        s_latency = target;
    else
    {
        // At most 10% speed change: a quarter VBlank of slack per 2.5 VBlanks.
        const double step = 0.1 * dt / kVBlankSeconds;
        s_latency += std::clamp(target - s_latency, -step, step);
    }
    const double show = vblankTick + since - s_latency;

    // The pair around that time.
    size_t b = s.history.size() - 1u;
    while (b > 0u && s.history[b - 1u].tick >= show)
        --b;
    if (b == 0u || show >= s.history[b].tick)
    {
        why(b == 0u ? "before the history" : "past the newest", s, show);
        return drawPlain(b == 0u ? s.history.front() : s.history.back(), srcRect, dstRect);
    }
    const Picture &pa = s.history[b - 1u];
    const Picture &pb = s.history[b];
    const double span = pb.tick - pa.tick;
    if (span <= 0.0 || span > 8.0)
        return drawPlain(s.history.back(), srcRect, dstRect); // a pause or a load, not a game frame
    const float t = static_cast<float>(std::clamp((show - pa.tick) / span, 0.0, 1.0));
    {
        static const char *s_log = std::getenv("PS2X_HOST_INTERP_LOG");
        if (s_log != nullptr && std::atoi(s_log) >= 2)
            std::cerr << "[interp:host] f vb=" << vblankTick << "+" << since << " show=" << show << " pair=" << pa.tick
                      << "->" << pb.tick << " tex=" << pa.texture << "->" << pb.texture << " t=" << t << " newest=" << newest.tick << " n=" << s.history.size() << std::endl;
    }

    static const float s_depth = []()
    {
        const char *env = std::getenv("PS2X_BLUR_DEPTH");
        return env ? static_cast<float>(std::atof(env)) : 15.0f;
    }();
    // The view's half-angle tangents: the camera readers assume 4:3 defaults
    // (LCS: 0.7 / 0.525); PS2X_INTERP_FOV_SCALE scales them (calibration aid).
    static const float s_fovScale = []()
    {
        const char *env = std::getenv("PS2X_INTERP_FOV_SCALE");
        return env ? static_cast<float>(std::atof(env)) : 1.0f;
    }();
    static const bool s_noDepth = std::getenv("PS2X_INTERP_NODEPTH") != nullptr;
    {
        static uint64_t s_n = 0;
        if ((s_n++ % 600u) == 0u)
            std::cerr << "[interp:host] path: depth " << (pa.depth != 0) << (pb.depth != 0) << " world " << (pa.full != 0)
                      << (pb.full != 0) << " shader " << (s.depthShader.id != 0) << std::endl;
    }
    if (!s_noDepth && s.depthShader.id != 0 && s.activeTexture != nullptr && s.bindTexture != nullptr && pa.depth != 0 && pb.depth != 0)
        return drawDepth(s, pa, pb, t, srcRect, dstRect);
    Ps2CameraState ca = pa.camera, cb = pb.camera;
    ca.viewX *= s_fovScale;
    ca.viewY *= s_fovScale;
    cb.viewX *= s_fovScale;
    cb.viewY *= s_fovScale;
    float warp[9], back[9];
    if (!ps2InterpolateCameraHomography(ca, cb, t, s_depth, warp, back))
    {
        why("homography refused", s, show);
        // Barely moving: the nearer picture is exact enough.
        return drawPlain(t < 0.5f ? pa : pb, srcRect, dstRect);
    }

    {
        static const char *s_log = std::getenv("PS2X_HOST_INTERP_LOG");
        if (s_log != nullptr && std::atoi(s_log) >= 3)
        {
            const float ya = std::atan2(pa.camera.front[1], pa.camera.front[0]) * 57.29578f;
            const float yb = std::atan2(pb.camera.front[1], pb.camera.front[0]) * 57.29578f;
            // Where the picture centre lands in the previous picture, in pixels
            // of a 960-wide view: the warp's horizontal motion at this t.
            const float qx = (warp[0] * 0.5f + warp[3] * 0.5f + warp[6]) / (warp[2] * 0.5f + warp[5] * 0.5f + warp[8]);
            std::cerr << "[interp:host] warp t=" << t << " yawA=" << ya << " yawB=" << yb << " dYaw=" << (yb - ya)
                      << " centre->prev dx=" << (qx - 0.5f) * 960.0f << "px viewX=" << pa.camera.viewX << std::endl;
        }
    }
    const Texture2D ta = asTexture(pa), tb = asTexture(pb);
    // srcRect is in pixels of the texture the normal path draws; the warp works
    // in picture-normalised coordinates over that same area.
    const float uvScale[2] = {srcRect.width / static_cast<float>(std::max(1, ta.width)),
                              srcRect.height / static_cast<float>(std::max(1, ta.height))};
    const float texel[2] = {1.0f / static_cast<float>(std::max(1, ta.width)),
                            1.0f / static_cast<float>(std::max(1, ta.height))};
    BeginShaderMode(s.shader);
    for (int i = 0; i < 3; ++i)
    {
        SetShaderValue(s.shader, s.locWarp[i], warp + i * 3, SHADER_UNIFORM_VEC3);
        SetShaderValue(s.shader, s.locBack[i], back + i * 3, SHADER_UNIFORM_VEC3);
    }
    SetShaderValue(s.shader, s.locT, &t, SHADER_UNIFORM_FLOAT);
    SetShaderValue(s.shader, s.locUvScale, uvScale, SHADER_UNIFORM_VEC2);
    SetShaderValue(s.shader, s.locTexel, texel, SHADER_UNIFORM_VEC2);
    // Two-way by default (the newest picture warped back as well, blended by
    // t): it fills the strip a turn uncovers and meets parallax errors in the
    // middle. Measured on a steady turn at 180 Hz: even 1.2 px steps, sd 0.23,
    // no repeats, no backward steps; one-way left a seam at every picture.
    // PS2X_HOST_INTERP_ONEWAY=1 for comparison.
    static const float s_oneWay = std::getenv("PS2X_HOST_INTERP_ONEWAY") != nullptr ? 1.0f : 0.0f;
    SetShaderValue(s.shader, s.locOneWay, &s_oneWay, SHADER_UNIFORM_FLOAT);
    SetShaderValueTexture(s.shader, s.locNext, tb);
    DrawTexturePro(ta, srcRect, dstRect, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
    EndShaderMode();
    return true;
}

// ------------------------------------------------------------------------
// The pictures in between as the renderer drew them (HostPicture::glBetween):
// nothing to make here, only the one whose time has come to be shown.

namespace
{
    struct Shown
    {
        uint32_t texture = 0;
        double tick = 0.0;  // its game time, in VBlanks
        bool between = false;
        void *fence = nullptr;  // until it has been waited for
    };

    // The display's refreshes, from the times at which this thread gets to
    // draw: each is late by a little that varies, their distance is not.
    class Refreshes
    {
    public:
        // Now; returns how many refreshes have passed since the last time.
        double tick(int64_t nowNs)
        {
            const double passed = m_last != 0 ? static_cast<double>(nowNs - m_last) * 1e-9 : 0.0;
            m_last = nowNs;
            if (passed <= 0.0 || passed > 0.1)
                return 0.0;
            m_intervals[m_next++ % kCount] = passed;
            if (m_next % 32u == 0u && m_next >= kCount)
            {
                std::array<double, kCount> sorted = m_intervals;
                std::nth_element(sorted.begin(), sorted.begin() + kCount / 2, sorted.end());
                const double middle = sorted[kCount / 2];
                double sum = 0.0, count = 0.0;
                for (double interval : m_intervals)
                    if (interval > 0.7 * middle && interval < 1.3 * middle)
                        sum += interval, count += 1.0;
                const double now = sum / count;
                m_period = m_period > 0.0 && std::fabs(now - m_period) < 0.02 * m_period ? m_period + 0.1 * (now - m_period) : now;
                m_steady = count > 0.8 * kCount;
            }
            return m_period > 0.0 ? std::max(1.0, std::round(passed / m_period)) : 0.0;
        }
        double period() const { return m_steady ? m_period : 0.0; } // seconds; 0: there is no beat

    private:
        static constexpr size_t kCount = 128;
        std::array<double, kCount> m_intervals{};
        size_t m_next = 0;
        int64_t m_last = 0;
        double m_period = 0.0;
        bool m_steady = false;
    };

    struct BetweenState
    {
        uint64_t lastFrameId = ~0ull;
        std::vector<Shown> pictures; // oldest first
        uint32_t glWidth = 0, glHeight = 0, width = 0, height = 0;
        double lastFresh = 0.0;  // the game's last own picture
        double longest = 1.0;    // recent gaps between its own
        double latency = 0.0;
        double show = -1.0;      // the time being shown
        double shownTick = -1.0; // of the picture shown last
        int64_t lastNs = 0;
        Refreshes refreshes;
        double target = -1.0;    // the time a picture is wanted for: `show`, held while there are fewer pictures than refreshes
        double wait = 0.0;       // of the latency
        int64_t sentBefore = 0;  // VBlanks from a picture's sending to its own time
        int64_t sentOther = 0;
        unsigned sentOthers = 0; // in a row
        uint64_t frames = 0, repeats = 0, early = 0, late = 0, back = 0, skips = 0;
        double apart = 0.0, apartSum = 0.0;
    };
}

// The game's own pictures seen so far (host thread), for SmoothMotionGuard.
uint64_t g_ps2HostOwnPictures = 0;
// Different pictures shown so far, and refreshes for each at least (SmoothMotionPlan).
uint64_t g_ps2HostShownPictures = 0;
uint32_t g_ps2HostRefreshesEach = 1;

bool ps2HostBetweenDraw(const GS &gs, Rectangle srcRect, Rectangle dstRect)
{
    static BetweenState s;
    // Only while the pictures follow one another: a different size or a break
    // of some VBlanks (a load, a cutscene) starts over.
    HostPicture pic;
    if (gs.latchedHostPicture(pic) && pic.frameId != s.lastFrameId)
    {
        s.lastFrameId = pic.frameId;
        if (pic.width != s.width || pic.height != s.height || pic.glWidth != s.glWidth || pic.glHeight != s.glHeight)
        {
            s.pictures.clear();
            s.width = pic.width, s.height = pic.height, s.glWidth = pic.glWidth, s.glHeight = pic.glHeight;
        }
        const double tick = static_cast<double>(pic.vsyncTick);
        if (!pic.fresh && !s.pictures.empty())
            s.pictures.back().texture = pic.glTexture, s.pictures.back().fence = pic.glFence; // the same again, in a newer place
        else
        {
            const double gap = s.pictures.empty() ? 1.0 : tick - s.lastFresh;
            if (gap <= 0.0 || gap > 8.0)
                s.pictures.clear();
            const double span = std::clamp(gap, 1.0, 4.0);
            for (uint32_t k = 0; k < pic.between && k < 3u; ++k)
                s.pictures.push_back({pic.glBetween[k], tick - span * (1.0 - pic.betweenTimes.at[k]), true, pic.glFence});
            if (pic.between != 0u)
            {
                const int64_t sent = static_cast<int64_t>(pic.vsyncTick - pic.betweenTimes.tick);
                s.sentOthers = sent != s.sentBefore && sent == s.sentOther ? s.sentOthers + 1u : 0u;
                s.sentOther = sent;
                if (s.sentOthers >= 4u)
                    s.sentBefore = sent;
            }
            s.pictures.push_back({pic.glTexture, tick, false, pic.glFence});
            ++g_ps2HostOwnPictures;
            s.lastFresh = tick;
            s.longest = std::max(span, s.longest - 0.02); // down again within a second or so
        }
        // The renderer's ring holds eight presents.
        while (s.pictures.size() > 1u && s.pictures.front().tick < tick - 5.0)
            s.pictures.erase(s.pictures.begin());
    }
    const int64_t vblankNs = g_ps2VBlankHostNs.load(std::memory_order_acquire);
    if (s.pictures.empty() || vblankNs == 0)
        return false;

    // Now on the game's VBlank clock, less a latency: a picture is handed over a
    // VBlank after its own time, and the ones before it are to be shown first.
    const double vblankTick = static_cast<double>(g_ps2VBlankHostTick.load(std::memory_order_relaxed));
    const int64_t nowNs =
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    // The game's VBlank, or as many refreshes of the display while it follows it.
    const int64_t genlock = g_ps2GenlockPeriodNs.load(std::memory_order_relaxed);
    const double vblankSeconds = genlock > 0 ? static_cast<double>(genlock) * 1e-9 : kVBlankSeconds;
    const double since = std::clamp(static_cast<double>(nowNs - vblankNs) * 1e-9 / vblankSeconds, 0.0, 2.0);
    const double passed = s.lastNs != 0 ? std::clamp(static_cast<double>(nowNs - s.lastNs) * 1e-9, 0.0, 0.1) / vblankSeconds : 0.0;
    s.lastNs = nowNs;
    const double refreshes = s.refreshes.tick(nowNs);
    const double step = IsWindowState(FLAG_VSYNC_HINT) ? s.refreshes.period() / vblankSeconds : 0.0; // in VBlanks
    static const double s_extra = envFloat("PS2X_INTERP_LATENCY", 1.0f);
    const double latency = s.longest + s_extra + s.wait;
    if (s.latency <= 0.0)
        s.latency = latency;
    s.latency += std::clamp(latency - s.latency, -0.1 * passed, 0.1 * passed);
    const double measured = vblankTick + since - s.latency;
    // The display's refreshes are even and this thread's clock readings are
    // not: go on by whole refreshes, and only lean towards the readings.
    if (step <= 0.0 || refreshes <= 0.0 || s.show < 0.0 || std::fabs(measured - s.show) > 1.0)
        s.show = measured;
    else
    {
        s.show += step * refreshes;
        s.show += 0.05 * (measured - s.show);
    }
    // Tell the maker of the pictures when they will be shown (g_ps2InBetweenShow).
    // With more refreshes than it can make pictures: every second, every third.
    const uint32_t most = g_ps2InBetweenPictures.load(std::memory_order_relaxed);
    const double every = step > 0.0 ? std::max<double>(g_ps2HostRefreshesEach, std::ceil(s.longest / (step * (most + 1.0)) - 0.05)) : 1.0;
    const double stride = step * every;
    if (s.show >= s.target + stride - 0.5 * step || s.show < s.target - step)
    {
        s.target = s.show;
        g_ps2InBetweenShow.store(s.show - static_cast<double>(s.sentBefore), std::memory_order_relaxed);
        g_ps2InBetweenStep.store(stride, std::memory_order_relaxed);
        // The display in step with the game (genlock): wait a little longer, so
        // that every n-th time is that of the game's own picture. One less to
        // make, and those are drawn in any case.
        const double perVBlank = stride > 0.0 ? std::round(1.0 / stride) : 0.0;
        if (genlock > 0 && perVBlank >= 1.0 && std::fabs(perVBlank * stride - 1.0) < 0.02)
        {
            const double off = s.show * perVBlank - std::round(s.show * perVBlank);
            s.wait += std::clamp(off * stride, -0.005, 0.005);
            if (s.wait > 0.85 * stride)
                s.wait -= stride;
            else if (s.wait < -0.15 * stride)
                s.wait += stride;
        }
    }

    // The picture nearest to that time; when two are about as near, the one
    // that keeps the steps even.
    size_t best = 0;
    double bestApart = 1e30;
    for (size_t i = 0; i < s.pictures.size(); ++i)
    {
        double apart = std::fabs(s.pictures[i].tick - s.target);
        if (s.shownTick >= 0.0 && std::fabs(s.pictures[i].tick - s.shownTick - stride) < 0.02)
            apart -= 0.15 * step;
        if (apart < bestApart)
            bestApart = apart, best = i;
    }
    Shown &shown = s.pictures[best];
    ps2HostWaitPictureFence(std::exchange(shown.fence, nullptr));

    ++s.frames;
    s.apart = std::max(s.apart, std::fabs(shown.tick - s.target));
    s.apartSum += std::fabs(shown.tick - s.target);
    if (shown.tick != s.shownTick)
        ++g_ps2HostShownPictures;
    if (shown.tick == s.shownTick)
        ++s.repeats;
    else if (shown.tick < s.shownTick)
        ++s.back;
    else if (s.shownTick >= 0.0 && shown.tick - s.shownTick > 1.5 * std::max(stride, 0.01))
        ++s.skips;
    if (s.show > s.pictures.back().tick + 0.5 * step)
        ++s.late; // nothing newer yet
    if (s.show < s.pictures.front().tick - 0.5 * step)
        ++s.early;
    s.shownTick = shown.tick;
    static const char *s_log = std::getenv("PS2X_HOST_INTERP_LOG");
    static const int s_level = s_log != nullptr ? std::atoi(s_log) : 0;
    if (s_level >= 2)
        std::fprintf(stderr, "[interp:host] vb %.0f+%.3f show %.3f picture %.3f%s of %zu, newest %.3f\n", vblankTick, since, s.show,
                     shown.tick, shown.between ? " between" : "", s.pictures.size(), s.pictures.back().tick);
    if (s_level >= 1 && s.frames % 600u == 0u)
    {
        std::fprintf(stderr,
                     "[interp:host] 600 refreshes of %.3f VBlanks: repeats %llu, skips %llu, back %llu, nothing newer %llu, too old %llu; "
                     "latency %.2f; from the wanted time %.3f on average, %.3f at most\n",
                     step, static_cast<unsigned long long>(s.repeats), static_cast<unsigned long long>(s.skips),
                     static_cast<unsigned long long>(s.back), static_cast<unsigned long long>(s.late),
                     static_cast<unsigned long long>(s.early), s.latency, s.apartSum / 600.0, s.apart);
        s.apart = s.apartSum = 0.0;
        s.repeats = s.skips = s.back = s.late = s.early = 0;
    }

    Picture p;
    p.texture = shown.texture;
    p.glWidth = s.glWidth;
    p.glHeight = s.glHeight;
    return drawPlain(p, srcRect, dstRect);
}
