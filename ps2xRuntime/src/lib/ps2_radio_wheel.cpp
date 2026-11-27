#include "runtime/ps2_radio_wheel.h"
#include "runtime/ps2_host_settings.h"
#include "runtime/ps2_music_station.h"

#include "raylib.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace
{
    Ps2RadioWheelGame g_game;
    std::atomic<bool> g_registered{false};
    std::atomic<int> g_choice{-1};
    std::atomic<bool> g_tapRequest{false};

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
    // PS2X_RADIO_WHEEL_SHOW=1 (screenshots): the wheel held open while
    // driving, the fourth entry pointed at.
    if (static const bool s_show = std::getenv("PS2X_RADIO_WHEEL_SHOW") != nullptr; s_show)
    {
        g_state = State::Open;
        g_open.store(true, std::memory_order_relaxed);
        g_selected = std::min(3, entryCount() - 1);
        return false;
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

void ps2RadioWheelDrawBackdrop(const Texture &texture, const Rectangle &src, const Rectangle &dst)
{
    if (!g_open.load(std::memory_order_relaxed))
        return;
    // A smooth blur without a shader: the picture drawn into a small
    // render texture (about 1/10 of the picture, bilinear), then that drawn
    // back up over the picture at offsets on two rings, each copy's alpha
    // chosen so the stack averages (copy k at 1/(k+2)). Drawing the game's
    // own low-resolution picture offset showed its pixels.
    static RenderTexture2D s_small{};
    const int sw = std::max(24, static_cast<int>(dst.width / 10.0f)), sh = std::max(18, static_cast<int>(dst.height / 10.0f));
    if (s_small.id == 0 || s_small.texture.width != sw || s_small.texture.height != sh)
    {
        if (s_small.id != 0)
            UnloadRenderTexture(s_small);
        s_small = LoadRenderTexture(sw, sh);
        SetTextureFilter(s_small.texture, TEXTURE_FILTER_BILINEAR);
    }
    BeginTextureMode(s_small);
    ClearBackground(BLACK);
    DrawTexturePro(texture, src, Rectangle{0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh)},
                   Vector2{0.0f, 0.0f}, 0.0f, WHITE);
    EndTextureMode();
    // A render texture is stored upside down: flip it on the way back.
    const Rectangle smallSrc{0.0f, 0.0f, static_cast<float>(sw), -static_cast<float>(sh)};
    BeginScissorMode(static_cast<int>(dst.x), static_cast<int>(dst.y), static_cast<int>(dst.width),
                     static_cast<int>(dst.height));
    DrawTexturePro(s_small.texture, smallSrc, dst, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
    const float r = dst.height / 90.0f;
    int k = 1;
    for (int ring = 1; ring <= 2; ++ring)
        for (int a = 0; a < 8; ++a)
        {
            const float ang = 0.785398f * static_cast<float>(a) + (ring == 2 ? 0.392699f : 0.0f);
            const Rectangle d{dst.x + std::cos(ang) * r * ring, dst.y + std::sin(ang) * r * ring, dst.width, dst.height};
            const unsigned char alpha = static_cast<unsigned char>(255.0f / static_cast<float>(k + 1));
            DrawTexturePro(s_small.texture, smallSrc, d, Vector2{0.0f, 0.0f}, 0.0f, Color{255, 255, 255, alpha});
            ++k;
        }
    EndScissorMode();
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
        // The station's name inside its disc (its logo once the icons are
        // in), wrapped onto two lines at the middle space when too wide.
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
