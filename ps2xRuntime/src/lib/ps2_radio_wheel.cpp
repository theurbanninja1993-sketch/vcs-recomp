#include "runtime/ps2_radio_wheel.h"
#include "runtime/ps2_host_settings.h"
#include "runtime/ps2_music_station.h"
#include "runtime/ps2_platform.h"

#include "raylib.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

namespace
{
    Ps2RadioWheelGame g_game;
    std::atomic<bool> g_registered{false};
    std::atomic<int> g_choice{-1};
    std::atomic<bool> g_tapRequest{false};

    // Station icons: decoded images handed over by the game side (any
    // thread), turned into textures on the window thread: the logo as it is
    // (the pointed-at disc) and as a white silhouette (the others), as the
    // Definitive Editions draw them.
    struct Icon
    {
        int w = 0, h = 0;
        std::vector<uint8_t> rgba;
        bool dirty = false, saved = false;
        Texture2D colour{}, white{};
    };
    std::mutex g_iconMutex;
    std::vector<Icon> g_icons;
    bool g_iconsLoadedFromCache = false;

    std::filesystem::path iconPath(int station)
    {
        return ps2ConfigDirectory() / "radio_icons" / g_game.iconKey / ("station_" + std::to_string(station) + ".png");
    }

    // Window thread: new or changed icons become textures (and go to the
    // cache); the first call also loads the cache.
    void refreshIcons()
    {
        if (g_game.iconKey == nullptr)
            return;
        std::lock_guard<std::mutex> lock(g_iconMutex);
        if (g_icons.size() < static_cast<size_t>(g_game.count))
            g_icons.resize(static_cast<size_t>(g_game.count));
        if (!g_iconsLoadedFromCache)
        {
            g_iconsLoadedFromCache = true;
            for (int s = 0; s < g_game.count; ++s)
            {
                Icon &icon = g_icons[static_cast<size_t>(s)];
                if (!icon.rgba.empty())
                    continue;
                std::error_code ec;
                const std::string path = iconPath(s).string();
                if (!std::filesystem::exists(path, ec))
                    continue;
                Image image = LoadImage(path.c_str());
                if (image.data == nullptr)
                    continue;
                ImageFormat(&image, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
                icon.w = image.width;
                icon.h = image.height;
                icon.rgba.assign(static_cast<uint8_t *>(image.data),
                                 static_cast<uint8_t *>(image.data) + static_cast<size_t>(image.width) * image.height * 4u);
                icon.dirty = true;
                icon.saved = true;
                UnloadImage(image);
            }
        }
        for (int s = 0; s < g_game.count; ++s)
        {
            Icon &icon = g_icons[static_cast<size_t>(s)];
            if (!icon.dirty || icon.rgba.empty())
                continue;
            icon.dirty = false;
            Image image{icon.rgba.data(), icon.w, icon.h, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
            if (!icon.saved)
            {
                std::error_code ec;
                std::filesystem::create_directories(iconPath(s).parent_path(), ec);
                ExportImage(image, iconPath(s).string().c_str());
                icon.saved = true;
            }
            if (icon.colour.id != 0)
                UnloadTexture(icon.colour);
            if (icon.white.id != 0)
                UnloadTexture(icon.white);
            icon.colour = LoadTextureFromImage(image);
            std::vector<uint8_t> white(icon.rgba);
            for (size_t k = 0; k < white.size(); k += 4)
                white[k] = white[k + 1] = white[k + 2] = 255;
            Image whiteImage{white.data(), icon.w, icon.h, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
            icon.white = LoadTextureFromImage(whiteImage);
            SetTextureFilter(icon.colour, TEXTURE_FILTER_BILINEAR);
            SetTextureFilter(icon.white, TEXTURE_FILTER_BILINEAR);
        }
    }

    // Hold-to-open: the press is held back this long before it counts as a
    // hold (a shorter one is a tap and reaches the game as a short press).
    constexpr double kHoldSeconds = 0.3;
    constexpr int kTapFrames = 4; // how long a tap's press lasts in the game

    enum class State
    {
        Idle,
        Pending, // pressed, not yet a hold
        Open,
        Tap, // replaying a tap to the game
    };
    State g_state = State::Idle;
    double g_pressedAt = 0.0;
    int g_tapLeft = 0;
    int g_selected = -1;           // index into entries()
    float g_pointX = 0.0f, g_pointY = 0.0f; // the mouse pointer, from the centre
    std::atomic<bool> g_open{false};

    // Around the wheel from the top, clockwise: Radio Off, the stations,
    // Custom Soundtracks (so Off is at the top and Custom just left of it).
    int entryCount() { return g_game.count + 2; }
    int entryId(int i) { return i == 0 ? kRadioWheelOff : (i <= g_game.count ? i - 1 : kRadioWheelCustom); }
    std::string entryName(int i)
    {
        if (i == 0)
            return "Radio Off";
        if (i <= g_game.count)
            return g_game.stations[i - 1];
        return ps2MusicStationName();
    }
    int entryIndexOf(int id)
    {
        if (id >= 0 && id < g_game.count)
            return id + 1;
        if (id == kRadioWheelCustom)
            return g_game.count + 1;
        if (id == kRadioWheelOff)
            return 0;
        return -1;
    }

    // Entry under a direction (x right, y down), the first at the top,
    // then clockwise.
    int entryAt(float x, float y)
    {
        const int n = entryCount();
        float angle = std::atan2(x, -y); // 0 up, clockwise
        if (angle < 0.0f)
            angle += 6.2831853f;
        const float step = 6.2831853f / static_cast<float>(n);
        return static_cast<int>(std::floor(angle / step + 0.5f)) % n;
    }

    void close(bool commit)
    {
        if (commit && g_selected >= 0)
        {
            g_choice.store(entryId(g_selected), std::memory_order_relaxed);
            std::fprintf(stderr, "[radio wheel] chose %s\n", entryName(g_selected).c_str());
        }
        g_state = State::Idle;
        g_open.store(false, std::memory_order_relaxed);
    }
}

void ps2RadioWheelRegister(const Ps2RadioWheelGame &game)
{
    g_game = game;
    g_registered.store(game.stations != nullptr && game.count > 0, std::memory_order_release);
}

void ps2RadioWheelSetIcon(int station, int width, int height, const uint8_t *rgba)
{
    if (station < 0 || station >= 64 || width <= 0 || height <= 0 || rgba == nullptr)
        return;
    std::lock_guard<std::mutex> lock(g_iconMutex);
    if (g_icons.size() <= static_cast<size_t>(station))
        g_icons.resize(static_cast<size_t>(station) + 1u);
    Icon &icon = g_icons[static_cast<size_t>(station)];
    icon.w = width;
    icon.h = height;
    icon.rgba.assign(rgba, rgba + static_cast<size_t>(width) * height * 4u);
    icon.dirty = true;
    icon.saved = false;
}

bool ps2RadioWheelIconsCached()
{
    if (g_game.iconKey == nullptr)
        return true;
    std::error_code ec;
    for (int s = 0; s < g_game.count; ++s)
        if (!std::filesystem::exists(iconPath(s), ec))
            return false;
    return true;
}

void ps2RadioWheelRequestTap()
{
    g_tapRequest.store(true, std::memory_order_relaxed);
}

int ps2RadioWheelTakeChoice()
{
    return g_choice.exchange(-1, std::memory_order_relaxed);
}

bool ps2RadioWheelOpen()
{
    return g_open.load(std::memory_order_relaxed);
}

bool ps2RadioWheelFilterL1(bool l1Down, bool driving, float stickX, float stickY, float mouseDx, float mouseDy)
{
    // PS2X_RADIO_WHEEL_SHOW=1 (screenshots): the wheel held open (on foot
    // too), the fourth entry pointed at.
    if (static const bool s_show = std::getenv("PS2X_RADIO_WHEEL_SHOW") != nullptr; s_show)
    {
        g_state = State::Open;
        g_open.store(true, std::memory_order_relaxed);
        g_selected = std::min(3, entryCount() - 1);
        return false;
    }
    const bool enabled = ps2HostSettings().radioWheel && g_registered.load(std::memory_order_acquire);
    if (!enabled || !driving)
    {
        // Leaving the vehicle (or switching the option off) closes the wheel
        // without tuning; a press being held back is let through.
        const bool wasHolding = g_state == State::Pending || g_state == State::Open;
        if (g_state != State::Idle)
            close(false);
        return l1Down && !wasHolding;
    }
    const double now = GetTime();
    // PS2X_RADIO_WHEEL_TEST=<entry> (scripted tests, which cannot hold a
    // button through the host input): once, 3 s into a drive, choose that
    // entry (station index; "custom" / "off") as if from the wheel.
    {
        static const char *s_test = std::getenv("PS2X_RADIO_WHEEL_TEST");
        static double s_drivingSince = 0.0;
        static bool s_done = false;
        if (s_test != nullptr && !s_done)
        {
            if (s_drivingSince == 0.0)
                s_drivingSince = now;
            else if (now - s_drivingSince > 3.0)
            {
                s_done = true;
                const std::string t = s_test;
                g_selected = entryIndexOf(t == "custom" ? kRadioWheelCustom
                                                        : (t == "off" ? kRadioWheelOff : std::atoi(s_test)));
                close(true);
            }
        }
    }
    switch (g_state)
    {
    case State::Idle:
        if (g_tapRequest.exchange(false, std::memory_order_relaxed))
        {
            g_state = State::Tap;
            g_tapLeft = kTapFrames;
            return true;
        }
        if (!l1Down)
            return false;
        g_state = State::Pending;
        g_pressedAt = now;
        return false;
    case State::Pending:
        if (!l1Down)
        {
            g_state = State::Tap; // a tap: the game gets its press now
            g_tapLeft = kTapFrames;
            return true;
        }
        if (now - g_pressedAt >= kHoldSeconds)
        {
            g_state = State::Open;
            g_open.store(true, std::memory_order_relaxed);
            g_selected = g_game.current ? entryIndexOf(g_game.current()) : -1;
            g_pointX = g_pointY = 0.0f;
        }
        return false;
    case State::Open:
    {
        // Point with the right stick, or move the mouse: its motion is kept
        // as a pointer from the wheel's centre (capped), so a short flick in
        // a direction picks that entry.
        if (std::hypot(stickX, stickY) > 0.5f)
            g_selected = entryAt(stickX, stickY);
        g_pointX += mouseDx;
        g_pointY += mouseDy;
        const float len = std::hypot(g_pointX, g_pointY);
        if (len > 120.0f)
        {
            g_pointX *= 120.0f / len;
            g_pointY *= 120.0f / len;
        }
        if ((mouseDx != 0.0f || mouseDy != 0.0f) && std::hypot(g_pointX, g_pointY) > 30.0f)
            g_selected = entryAt(g_pointX, g_pointY);
        if (!l1Down)
            close(true);
        return false;
    }
    case State::Tap:
        // The tap's press, then idle again (a press during it starts over
        // once it has played out).
        if (--g_tapLeft > 0)
            return true;
        g_state = State::Idle;
        return false;
    }
    return false;
}

namespace
{
    // A separable Gaussian (25 taps, one direction per pass); u_dir is one
    // texel step in the direction blurred.
    const char *kBlurFragment = R"(#version 330
in vec2 fragTexCoord;
in vec4 fragColor;
uniform sampler2D texture0;
uniform vec2 u_dir;
out vec4 finalColor;
void main()
{
    const float sigma = 6.0;
    vec4 sum = vec4(0.0);
    float total = 0.0;
    for (int i = -12; i <= 12; ++i)
    {
        float w = exp(-0.5 * float(i * i) / (sigma * sigma));
        sum += texture(texture0, fragTexCoord + u_dir * float(i)) * w;
        total += w;
    }
    finalColor = vec4((sum / total).rgb, 1.0) * fragColor;
}
)";
    Shader g_blurShader{};
    int g_blurDirLoc = -1;
    RenderTexture2D g_blurA{}, g_blurB{};

    void ensureTarget(RenderTexture2D &target, int w, int h)
    {
        if (target.id != 0 && target.texture.width == w && target.texture.height == h)
            return;
        if (target.id != 0)
            UnloadRenderTexture(target);
        target = LoadRenderTexture(w, h);
        SetTextureFilter(target.texture, TEXTURE_FILTER_BILINEAR);
        SetTextureWrap(target.texture, TEXTURE_WRAP_CLAMP);
    }
}

void ps2RadioWheelDrawBackdrop(const Texture &texture, const Rectangle &src, const Rectangle &dst)
{
    if (!g_open.load(std::memory_order_relaxed))
        return;
    // The Definitive Editions' soft background: the picture at half size,
    // blurred by a Gaussian across then down (two passes of a small shader),
    // and drawn back up over the picture with bilinear filtering, then a
    // tint over the whole window. (Offset copies of a small picture, the
    // first try, left a visible grid.)
    if (g_blurShader.id == 0)
    {
        g_blurShader = LoadShaderFromMemory(nullptr, kBlurFragment);
        g_blurDirLoc = GetShaderLocation(g_blurShader, "u_dir");
    }
    const int bw = std::max(64, static_cast<int>(dst.width / 2.0f)), bh = std::max(48, static_cast<int>(dst.height / 2.0f));
    ensureTarget(g_blurA, bw, bh);
    ensureTarget(g_blurB, bw, bh);
    const Rectangle full{0.0f, 0.0f, static_cast<float>(bw), static_cast<float>(bh)};
    // A render texture is stored upside down: each copy out of one flips.
    const Rectangle flipped{0.0f, 0.0f, static_cast<float>(bw), -static_cast<float>(bh)};
    BeginTextureMode(g_blurA);
    ClearBackground(BLACK);
    DrawTexturePro(texture, src, full, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
    EndTextureMode();
    const float across[2] = {1.0f / static_cast<float>(bw), 0.0f};
    const float down[2] = {0.0f, 1.0f / static_cast<float>(bh)};
    for (int pass = 0; pass < 2; ++pass) // twice each way: a wider, smoother blur
    {
        BeginTextureMode(g_blurB);
        BeginShaderMode(g_blurShader);
        SetShaderValue(g_blurShader, g_blurDirLoc, across, SHADER_UNIFORM_VEC2);
        DrawTexturePro(g_blurA.texture, flipped, full, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
        EndShaderMode();
        EndTextureMode();
        BeginTextureMode(g_blurA);
        BeginShaderMode(g_blurShader);
        SetShaderValue(g_blurShader, g_blurDirLoc, down, SHADER_UNIFORM_VEC2);
        DrawTexturePro(g_blurB.texture, flipped, full, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
        EndShaderMode();
        EndTextureMode();
    }
    DrawTexturePro(g_blurA.texture, flipped, dst, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
    // The tint over the whole window (the bars beside the picture too).
    DrawRectangle(0, 0, GetScreenWidth(), GetScreenHeight(), Color{g_game.tint[0], g_game.tint[1], g_game.tint[2], 110});
}

void ps2RadioWheelDraw(float x, float y, float w, float h)
{
    if (!g_open.load(std::memory_order_relaxed))
        return;
    // The Definitive Editions' look: a ring of translucent discs over the
    // blurred, tinted picture (no panel behind them), the pointed-at one
    // filled and ringed in the game's colour, its name large in the middle.
    const int n = entryCount();
    const float cx = x + w * 0.5f, cy = y + h * 0.5f;
    const float unit = h / 480.0f;
    const float ring = 160.0f * unit;
    const float disc = std::min(38.0f * unit, ring * 3.14159f / static_cast<float>(n) * 0.82f);
    const Color accent{g_game.accent[0], g_game.accent[1], g_game.accent[2], 255};
    const int fontSize = std::max(9, static_cast<int>(std::lround(13.0f * unit)));
    const int current = g_game.current ? entryIndexOf(g_game.current()) : -1;
    refreshIcons();
    std::lock_guard<std::mutex> iconLock(g_iconMutex);
    for (int i = 0; i < n; ++i)
    {
        const float angle = 6.2831853f * static_cast<float>(i) / static_cast<float>(n);
        const Vector2 at{cx + std::sin(angle) * ring, cy - std::cos(angle) * ring};
        const bool selected = i == g_selected;
        if (selected)
        {
            DrawCircleV(at, disc * 1.08f, accent);
            DrawCircleV(at, disc * 0.94f, Color{250, 250, 250, 240});
        }
        else
        {
            DrawCircleV(at, disc, Color{255, 255, 255, 70});
            if (i == current)
                DrawRing(at, disc - 2.0f * unit, disc, 0.0f, 360.0f, 48, Color{255, 255, 255, 200});
        }
        // The station's logo inside its disc (white, in colour when pointed
        // at), else its name.
        const int station = entryId(i);
        const Icon *icon = nullptr;
        if (station >= 0 && station < static_cast<int>(g_icons.size()) && g_icons[static_cast<size_t>(station)].colour.id != 0)
            icon = &g_icons[static_cast<size_t>(station)];
        if (icon != nullptr)
        {
            const Texture2D &t = selected ? icon->colour : icon->white;
            const float size = disc * 1.55f;
            DrawTexturePro(t, Rectangle{0.0f, 0.0f, static_cast<float>(t.width), static_cast<float>(t.height)},
                           Rectangle{at.x - size * 0.5f, at.y - size * 0.5f, size, size}, Vector2{0.0f, 0.0f}, 0.0f,
                           Color{255, 255, 255, 255});
            continue;
        }
        if (entryId(i) == kRadioWheelOff)
        {
            // The Definitive Editions' "off": a circle with a slash.
            const float r = disc * 0.5f, th = std::max(2.0f, 3.0f * unit);
            const Color c = selected ? accent : Color{255, 255, 255, 235};
            DrawRing(at, r - th, r, 0.0f, 360.0f, 48, c);
            DrawLineEx(Vector2{at.x - r * 0.68f, at.y - r * 0.68f}, Vector2{at.x + r * 0.68f, at.y + r * 0.68f}, th, c);
            continue;
        }
        // Wrapped onto two lines at the middle space when too wide.
        const std::string name = entryName(i);
        std::string lines[2] = {name, ""};
        if (MeasureText(name.c_str(), fontSize) > static_cast<int>(disc * 1.7f))
        {
            const size_t mid = name.size() / 2;
            size_t cut = name.rfind(' ', mid);
            const size_t after = name.find(' ', mid);
            if (cut == std::string::npos || (after != std::string::npos && after - mid < mid - cut))
                cut = after;
            if (cut != std::string::npos)
            {
                lines[0] = name.substr(0, cut);
                lines[1] = name.substr(cut + 1);
            }
        }
        const Color colour = selected ? accent : Color{255, 255, 255, 235};
        const int count = lines[1].empty() ? 1 : 2;
        for (int l = 0; l < count; ++l)
        {
            const int tw = MeasureText(lines[l].c_str(), fontSize);
            const float ty = at.y - static_cast<float>(fontSize * count) * 0.5f + static_cast<float>(fontSize * l);
            DrawText(lines[l].c_str(), static_cast<int>(at.x - tw * 0.5f), static_cast<int>(ty), fontSize, colour);
        }
    }
    // The pointed-at entry's name, large in the middle.
    if (g_selected >= 0)
    {
        const std::string name = entryName(g_selected);
        const int big = std::max(14, static_cast<int>(std::lround(30.0f * unit)));
        const int tw = MeasureText(name.c_str(), big);
        DrawText(name.c_str(), static_cast<int>(cx - tw * 0.5f) + 2, static_cast<int>(cy - big * 0.5f) + 2, big,
                 Color{0, 0, 0, 120});
        DrawText(name.c_str(), static_cast<int>(cx - tw * 0.5f), static_cast<int>(cy - big * 0.5f), big, accent);
    }
}
