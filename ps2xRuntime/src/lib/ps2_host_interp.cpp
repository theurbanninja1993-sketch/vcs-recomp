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

#include "raylib.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <vector>

#if defined(_WIN32)
#define PS2X_GLAPI __stdcall
#else
#define PS2X_GLAPI
#endif

extern "C" void *glfwGetProcAddress(const char *name);
extern std::atomic<int64_t> g_ps2VBlankHostNs;    // EeScheduler.cpp
extern std::atomic<uint64_t> g_ps2VBlankHostTick; // EeScheduler.cpp

namespace
{
    constexpr double kVBlankSeconds = 1001.0 / 60000.0; // NTSC field

    struct Picture
    {
        uint32_t texture = 0, glWidth = 0, glHeight = 0;
        double tick = 0.0; // the VBlank it was requested at (its game time)
        Ps2CameraState camera{};
    };

    struct State
    {
        bool loaded = false;
        Shader shader{};
        int locNext = -1, locWarp[3] = {-1, -1, -1}, locBack[3] = {-1, -1, -1}, locT = -1, locUvScale = -1,
            locTexel = -1, locOneWay = -1;
        using WaitSync = void(PS2X_GLAPI *)(void *, unsigned int, uint64_t);
        WaitSync waitSync = nullptr;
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

    bool load(State &s)
    {
        if (s.loaded)
            return s.shader.id != 0;
        s.loaded = true;
        s.waitSync = reinterpret_cast<State::WaitSync>(glfwGetProcAddress("glWaitSync"));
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
        return dot < 0.9659f /* 15 degrees */ || dx * dx + dy * dy + dz * dz > 9.0f /* 3 units */;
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
    if (!pic.hasCamera || !pic.camera.valid)
    {
        s.history.clear();
        s.history.push_back({pic.glTexture, pic.glWidth, pic.glHeight, static_cast<double>(pic.vsyncTick), pic.camera});
        return;
    }
    Picture entry{pic.glTexture, pic.glWidth, pic.glHeight, static_cast<double>(pic.vsyncTick), pic.camera};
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

bool ps2HostInterpDraw(const GS &gs, Rectangle srcRect, Rectangle dstRect)
{
    State &s = state();
    if (!load(s))
        return false;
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
