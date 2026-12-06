#include "runtime/ps2_weapon_wheel.h"
#include "runtime/ps2_host_settings.h"
#include "runtime/ps2_radio_wheel.h"
#include "runtime/ps2_platform.h"
#include "runtime/gs/gs_texture_replacements.h"

#include "raylib.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

// The Definitive Editions' weapon wheel, for the Stories games: a ring of
// curved segments, one per weapon slot, over the radio wheel's blurred and
// tinted picture; the pointed-at slot filled in the game's colour, its
// weapon's name in the game's radio font in the middle with the ammo under
// it. The icons are the game's own HUD icons (white art in a dark frame),
// cut out of the frame and recoloured to the settings.
namespace
{
    Ps2WeaponWheelGame g_game;
    std::atomic<bool> g_registered{false};
    std::atomic<int> g_choice{-1};

    // ---- Icons -----------------------------------------------------------
    struct Icon
    {
        int w = 0, h = 0;
        std::vector<uint8_t> rgba; // as the game has it
        int portW = 0, portH = 0, playerW = 0, playerH = 0;
        std::vector<uint8_t> portRgba, playerRgba; // the port's modern icon, the player's own
        int styleFor = -1;                          // the icon style the texture was made for
        Texture2D texture{};       // recoloured
        uint64_t styledFor = 0;    // the colour key the texture was made for
        // A texture pack's replacement (as loaded), used instead when set.
        int modW = 0, modH = 0;
        std::vector<uint8_t> modRgba;
        uint64_t clutHash = 0;
        uint32_t gsBits = 0;
    };
    uint64_t g_modIndexApplied = ~0ull;
    bool g_modKeysChanged = false;

    // Scale2x (EPX): doubles pixel art, rounding its stair-step edges while
    // keeping it sharp. Twice: the 64 x 64 HUD icons become 256 x 256, which
    // then scale down smoothly (mipmaps) to the wheel's size.
    std::vector<uint8_t> scale2x(const std::vector<uint8_t> &in, int w, int h)
    {
        std::vector<uint8_t> out(static_cast<size_t>(w) * h * 16);
        auto px = [&](int x, int y) -> uint32_t
        {
            x = std::clamp(x, 0, w - 1), y = std::clamp(y, 0, h - 1);
            uint32_t v;
            std::memcpy(&v, in.data() + (static_cast<size_t>(y) * w + x) * 4, 4);
            return v;
        };
        auto put = [&](int x, int y, uint32_t v) { std::memcpy(out.data() + (static_cast<size_t>(y) * w * 2 + x) * 4, &v, 4); };
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
            {
                const uint32_t p = px(x, y), a = px(x, y - 1), b = px(x + 1, y), c = px(x - 1, y), d = px(x, y + 1);
                uint32_t e0 = p, e1 = p, e2 = p, e3 = p;
                if (c == a && c != d && a != b)
                    e0 = a;
                if (a == b && a != c && b != d)
                    e1 = b;
                if (d == c && d != b && c != a)
                    e2 = c;
                if (b == d && b != a && d != c)
                    e3 = d;
                put(x * 2, y * 2, e0), put(x * 2 + 1, y * 2, e1), put(x * 2, y * 2 + 1, e2), put(x * 2 + 1, y * 2 + 1, e3);
            }
        return out;
    }
    std::mutex g_iconMutex;
    std::vector<Icon> g_icons; // by weapon type

    // The settings' icon colours, else the game's.
    void iconColours(int &body, int &highlight, bool &twoTone)
    {
        const PS2HostSettings &s = ps2HostSettings();
        body = s.weaponIconColour >= 0 ? s.weaponIconColour : g_game.iconColour;
        highlight = s.weaponIconHighlight >= 0 ? s.weaponIconHighlight : g_game.iconHighlight;
        twoTone = s.weaponIconTwoTone >= 0 ? s.weaponIconTwoTone != 0 : g_game.twoTone;
    }

    // The icon (light art with a dark outline; the game's in a dark rounded
    // frame) as a cut-out in the given colours: the art keeps its shading,
    // a thin dark outline stays around it, the frame goes; with the
    // gradient on, its colour runs from the main to the second colour.
    std::vector<uint8_t> restyle(const Icon &icon, int body, int highlight, bool twoTone, int &outW, int &outH)
    {
        // The source: the player's own icon, else the port's modern one (the
        // setting), else the game's - from a texture pack when one replaces
        // it. A pack replaces the game's art, so it stands in for the
        // original style only; small art is upscaled first (Scale2x, until
        // at least 256 wide).
        const bool modern = ps2HostSettings().weaponIconStyle == 0 && !icon.portRgba.empty();
        const std::vector<uint8_t> *pick = &icon.rgba;
        int w = icon.w, h = icon.h;
        if (!icon.playerRgba.empty())
            pick = &icon.playerRgba, w = icon.playerW, h = icon.playerH;
        else if (modern)
            pick = &icon.portRgba, w = icon.portW, h = icon.portH;
        else if (!icon.modRgba.empty())
            pick = &icon.modRgba, w = icon.modW, h = icon.modH;
        std::vector<uint8_t> src = *pick;
        while (w < 256 && w * h <= 128 * 128)
        {
            src = scale2x(src, w, h);
            w *= 2, h *= 2;
        }
        const int radius = std::max(1, w / 32); // the outline, ~2 px of a 64 px icon
        std::vector<uint8_t> lum(static_cast<size_t>(w) * h), art(static_cast<size_t>(w) * h);
        for (int i = 0; i < w * h; ++i)
        {
            const uint8_t *p = src.data() + i * 4;
            lum[i] = static_cast<uint8_t>((p[0] + p[1] + p[2]) / 3);
            art[i] = p[3] > 40 && lum[i] > 90;
        }
        // Gradient (the setting): the art's colour blends diagonally from the
        // main colour (bottom left) to the second colour (top right) across
        // the art's own box, so each icon runs along its weapon.
        int ax0 = w, ay0 = h, ax1 = -1, ay1 = -1;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
                if (art[y * w + x])
                    ax0 = std::min(ax0, x), ay0 = std::min(ay0, y), ax1 = std::max(ax1, x), ay1 = std::max(ay1, y);
        const float spanX = std::max(1, ax1 - ax0), spanY = std::max(1, ay1 - ay0);
        auto rgb = [](int c, int k) { return (c >> (16 - 8 * k)) & 0xFF; };
        // The outline: the art grown by `radius` (two passes, across then down).
        std::vector<uint8_t> across(static_cast<size_t>(w) * h, 0), nearArt(static_cast<size_t>(w) * h, 0);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
            {
                for (int dx = -radius; dx <= radius; ++dx)
                    if (x + dx >= 0 && x + dx < w && art[y * w + x + dx])
                    {
                        across[y * w + x] = 1;
                        break;
                    }
            }
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
                for (int dy = -radius; dy <= radius; ++dy)
                    if (y + dy >= 0 && y + dy < h && across[(y + dy) * w + x])
                    {
                        nearArt[y * w + x] = 1;
                        break;
                    }
        std::vector<uint8_t> out(static_cast<size_t>(w) * h * 4, 0);
        int x0 = w, y0 = h, x1 = -1, y1 = -1;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
            {
                const int i = y * w + x;
                if (!nearArt[i])
                    continue;
                uint8_t *o = out.data() + i * 4;
                if (art[i])
                {
                    const float t = std::clamp((lum[i] - 90) / 165.0f, 0.0f, 1.0f);
                    const float shade = 0.55f + 0.45f * t; // the art's own shading kept
                    // 0 at the bottom left of the art, 1 at the top right.
                    const float g = twoTone ? std::clamp(((x - ax0) / spanX + (ay1 - y) / spanY) * 0.5f, 0.0f, 1.0f) : 0.0f;
                    for (int k = 0; k < 3; ++k)
                        o[k] = static_cast<uint8_t>(
                            std::min(255.0f, (rgb(body, k) * (1.0f - g) + rgb(highlight, k) * g) * shade));
                }
                else
                    o[0] = 20, o[1] = 14, o[2] = 20; // the outline
                o[3] = src[i * 4 + 3];
                x0 = std::min(x0, x), y0 = std::min(y0, y), x1 = std::max(x1, x), y1 = std::max(y1, y);
            }
        if (x1 < x0)
        {
            outW = outH = 0;
            return {};
        }
        // Cropped to the art, on a square canvas so every icon scales alike.
        const int cw = x1 - x0 + 1, ch = y1 - y0 + 1, side = std::max(cw, ch);
        std::vector<uint8_t> sq(static_cast<size_t>(side) * side * 4, 0);
        const int ox = (side - cw) / 2, oy = (side - ch) / 2;
        for (int y = 0; y < ch; ++y)
            std::copy_n(out.data() + ((y0 + y) * w + x0) * 4, cw * 4, sq.data() + ((oy + y) * side + ox) * 4);
        outW = outH = side;
        return sq;
    }

    // Window thread: texture-pack replacements of the icons, re-matched when
    // the enabled mods change (as the radio wheel's logos). Caller holds
    // g_iconMutex.
    void refreshModIcons()
    {
        const uint64_t version = gsrepl::currentVersion();
        if (version == g_modIndexApplied && !g_modKeysChanged)
            return;
        g_modIndexApplied = version;
        g_modKeysChanged = false;
        const std::shared_ptr<const gsrepl::Index> index = gsrepl::current();
        for (Icon &icon : g_icons)
        {
            const bool had = !icon.modRgba.empty();
            icon.modRgba.clear();
            icon.modW = icon.modH = 0;
            if (index != nullptr && icon.clutHash != 0)
                for (const auto &[k, e] : index->files)
                    if (k.clutHash == icon.clutHash && k.bits == icon.gsBits && !e.inlineLoad)
                    {
                        // Through the pack loader: packs ship block-compressed DDS
                        // (BC7) that raylib cannot decode - reading its buffer as
                        // RGBA read past the end and crashed the wheel.
                        gsrepl::Image image;
                        std::string error;
                        uint32_t w = 0, h = 0;
                        if (gsrepl::loadImage(e.path, image, error) && gsrepl::decodeRgba(image, icon.modRgba, w, h))
                        {
                            icon.modW = static_cast<int>(w), icon.modH = static_cast<int>(h);
                            // PCSX2 packs keep the PS2's alpha range (0x80 = opaque).
                            uint8_t maxAlpha = 0;
                            for (size_t k = 3; k < icon.modRgba.size(); k += 4)
                                maxAlpha = std::max(maxAlpha, icon.modRgba[k]);
                            if (maxAlpha <= 0x80u)
                                for (size_t k = 3; k < icon.modRgba.size(); k += 4)
                                    icon.modRgba[k] = static_cast<uint8_t>(std::min(255, icon.modRgba[k] * 2));
                            std::fprintf(stderr, "[weapon wheel] icon from mod: %s\n", e.path.c_str());
                        }
                        else
                        {
                            icon.modRgba.clear();
                            std::fprintf(stderr, "[weapon wheel] mod icon %s not usable (%s)\n", e.path.c_str(),
                                         error.empty() ? "unsupported format" : error.c_str());
                        }
                        break;
                    }
            if (had || !icon.modRgba.empty())
                icon.styledFor = 0; // remake
        }
    }

    // Window thread: the icon's texture in the current colours.
    const Texture2D *iconTexture(int type)
    {
        if (type < 0 || type >= static_cast<int>(g_icons.size()) ||
            (g_icons[type].rgba.empty() && g_icons[type].portRgba.empty() && g_icons[type].playerRgba.empty()))
            return nullptr;
        Icon &icon = g_icons[type];
        int body, highlight;
        bool twoTone;
        iconColours(body, highlight, twoTone);
        const uint64_t key = (static_cast<uint64_t>(body) << 25) ^ (static_cast<uint64_t>(highlight) << 1) ^ (twoTone ? 1u : 0u);
        const int style = ps2HostSettings().weaponIconStyle;
        if (icon.texture.id == 0 || icon.styledFor != key || icon.styleFor != style)
        {
            int w = 0, h = 0;
            std::vector<uint8_t> styled = restyle(icon, body, highlight, twoTone, w, h);
            if (icon.texture.id != 0)
                UnloadTexture(icon.texture);
            icon.texture = Texture2D{};
            if (w > 0)
            {
                Image image{styled.data(), w, h, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
                icon.texture = LoadTextureFromImage(image);
                GenTextureMipmaps(&icon.texture);
                SetTextureFilter(icon.texture, TEXTURE_FILTER_TRILINEAR);
            }
            icon.styledFor = key;
            icon.styleFor = style;
        }
        return icon.texture.id != 0 ? &icon.texture : nullptr;
    }

    // ---- Input ------------------------------------------------------------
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
    unsigned g_tapButtons = 0; // which of L2 / R2 the tap replays
    unsigned g_heldButton = 0; // the button that opened it
    int g_selected = -1;       // slot
    float g_pointX = 0.0f, g_pointY = 0.0f;
    std::atomic<bool> g_open{false};
    bool g_scrollMode = false;  // opened by the mouse wheel: closes itself
    double g_lastScroll = 0.0;
    constexpr double kScrollCloseSeconds = 1.5;
    constexpr double kHoldSeconds = 0.3;
    constexpr int kTapFrames = 4;

    Ps2WeaponSlot g_slots[kWeaponWheelSlots];
    int g_current = -1;

    int slotCount() { return std::clamp(g_game.slotCount, 1, kWeaponWheelSlots); }
    bool owned(int slot) { return slot >= 0 && slot < slotCount() && (slot == 0 || g_slots[slot].type > 0); }

    // Segment k sits at angle k * step clockwise from the bottom (slot 0, the
    // fists, at the bottom, as on the Definitive Editions).
    int slotAt(float x, float y)
    {
        const int n = slotCount();
        float angle = std::atan2(-x, y); // 0 down, clockwise
        if (angle < 0.0f)
            angle += 6.2831853f;
        const float step = 6.2831853f / static_cast<float>(n);
        return static_cast<int>(std::floor(angle / step + 0.5f)) % n;
    }

    void close(bool commit)
    {
        g_scrollMode = false;
        if (commit && g_selected >= 0 && owned(g_selected) && g_selected != g_current)
        {
            g_choice.store(g_selected, std::memory_order_relaxed);
            const char *name = g_game.name ? g_game.name(g_slots[g_selected].type) : "";
            std::fprintf(stderr, "[weapon wheel] chose slot %d (%s)\n", g_selected, name);
        }
        g_state = State::Idle;
        g_open.store(false, std::memory_order_relaxed);
    }

    void refreshSlots()
    {
        int current = -1;
        Ps2WeaponSlot slots[kWeaponWheelSlots];
        if (g_game.read && g_game.read(slots, current))
        {
            std::copy(std::begin(slots), std::end(slots), std::begin(g_slots));
            g_current = current;
        }
    }
}

void ps2WeaponWheelRegister(const Ps2WeaponWheelGame &game)
{
    g_game = game;
    g_registered.store(true, std::memory_order_release);
}

int ps2WeaponWheelTakeChoice()
{
    return g_choice.exchange(-1, std::memory_order_relaxed);
}

const char *ps2WeaponWheelPlayerIconFolder()
{
    static const std::string s_dir = []()
    {
        const std::filesystem::path dir = ps2ConfigDirectory() / "weapon_icons";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        return dir.string();
    }();
    return s_dir.c_str();
}

void ps2WeaponWheelSetIcon(int type, int width, int height, const uint8_t *rgba, Ps2WeaponIconSource source)
{
    if (type < 0 || type >= 256 || width <= 0 || height <= 0 || rgba == nullptr)
        return;
    std::lock_guard<std::mutex> lock(g_iconMutex);
    if (g_icons.size() <= static_cast<size_t>(type))
        g_icons.resize(static_cast<size_t>(type) + 1u);
    Icon &icon = g_icons[static_cast<size_t>(type)];
    const std::vector<uint8_t> pixels(rgba, rgba + static_cast<size_t>(width) * height * 4u);
    switch (source)
    {
    case Ps2WeaponIconSource::Game:
        icon.w = width, icon.h = height, icon.rgba = pixels;
        break;
    case Ps2WeaponIconSource::Port:
        icon.portW = width, icon.portH = height, icon.portRgba = pixels;
        break;
    case Ps2WeaponIconSource::Player:
        icon.playerW = width, icon.playerH = height, icon.playerRgba = pixels;
        break;
    }
    icon.styledFor = 0; // remade at the next draw
}

void ps2WeaponWheelSetIconModKey(int type, uint64_t clutHash, uint32_t gsBits)
{
    if (type < 0 || type >= 256)
        return;
    std::lock_guard<std::mutex> lock(g_iconMutex);
    if (g_icons.size() <= static_cast<size_t>(type))
        g_icons.resize(static_cast<size_t>(type) + 1u);
    g_icons[static_cast<size_t>(type)].clutHash = clutHash;
    g_icons[static_cast<size_t>(type)].gsBits = gsBits;
    g_modKeysChanged = true;
}

void ps2WeaponWheelScroll(int steps, bool mayOpen)
{
    if (steps == 0)
        return;
    if (g_state == State::Idle && mayOpen && ps2HostSettings().weaponWheel && g_registered.load(std::memory_order_acquire))
    {
        refreshSlots();
        g_state = State::Open;
        g_scrollMode = true;
        g_open.store(true, std::memory_order_relaxed);
        g_selected = g_current;
    }
    if (g_state != State::Open)
        return;
    g_lastScroll = GetTime();
    refreshSlots();
    const int n = slotCount();
    int s = g_selected < 0 ? g_current : g_selected;
    const int dir = steps > 0 ? 1 : -1;
    for (int k = 0; k < std::abs(steps); ++k)
        for (int tries = 0; tries < n; ++tries)
        {
            s = ((s + dir) % n + n) % n;
            if (owned(s))
                break;
        }
    if (owned(s))
        g_selected = s;
}

bool ps2WeaponWheelOpen()
{
    return g_open.load(std::memory_order_relaxed);
}

bool ps2WeaponWheelDefaultIconColours(int &colour, int &highlight, bool &twoTone)
{
    if (!g_registered.load(std::memory_order_acquire))
        return false;
    colour = g_game.iconColour;
    highlight = g_game.iconHighlight;
    twoTone = g_game.twoTone;
    return true;
}

unsigned ps2WeaponWheelFilter(bool l2Down, bool r2Down, bool onFoot, float stickX, float stickY, float mouseDx,
                              float mouseDy)
{
    const unsigned down = (l2Down ? 1u : 0u) | (r2Down ? 2u : 0u);
    // PS2X_WEAPON_WHEEL_SHOW=<slot>[@<seconds>] (screenshots): held open from
    // that many seconds after start, that slot pointed at.
    static const char *s_show = std::getenv("PS2X_WEAPON_WHEEL_SHOW");
    if (s_show != nullptr && GetTime() >= (std::strchr(s_show, '@') ? std::atof(std::strchr(s_show, '@') + 1) : 0.0))
    {
        refreshSlots();
        g_state = State::Open;
        g_open.store(true, std::memory_order_relaxed);
        g_selected = std::atoi(s_show);
        return 0u;
    }
    const bool enabled = ps2HostSettings().weaponWheel && g_registered.load(std::memory_order_acquire);
    if (!enabled || !onFoot)
    {
        const bool wasHolding = g_state == State::Pending || g_state == State::Open;
        if (g_state != State::Idle && g_state != State::Tap)
            close(false);
        if (g_state == State::Tap)
        {
            if (--g_tapLeft > 0)
                return g_tapButtons;
            g_state = State::Idle;
        }
        return wasHolding ? 0u : down;
    }
    const double now = GetTime();
    // PS2X_WEAPON_WHEEL_TEST=<slot>[,<slot>...] (scripted tests): 3 s on
    // foot, then every 4 s, choose that slot as if from the wheel.
    {
        static const char *s_test = std::getenv("PS2X_WEAPON_WHEEL_TEST");
        static double s_next = 0.0;
        static size_t s_at = 0;
        if (s_test != nullptr && s_test[s_at] != '\0')
        {
            if (s_next == 0.0)
                s_next = now + 3.0;
            else if (now > s_next)
            {
                s_next = now + 4.0;
                std::string t = s_test + s_at;
                const size_t comma = t.find(',');
                s_at += comma == std::string::npos ? t.size() : comma + 1;
                refreshSlots();
                g_selected = std::atoi(t.substr(0, comma).c_str());
                close(true);
            }
        }
    }
    switch (g_state)
    {
    case State::Idle:
        if (down == 0u)
            return 0u;
        g_state = State::Pending;
        g_heldButton = down;
        g_pressedAt = now;
        return 0u;
    case State::Pending:
        if ((down & g_heldButton) == 0u)
        {
            g_state = State::Tap; // a tap: the game gets its press now
            g_tapButtons = g_heldButton;
            g_tapLeft = kTapFrames;
            return g_tapButtons;
        }
        if (now - g_pressedAt >= kHoldSeconds)
        {
            refreshSlots();
            g_state = State::Open;
            g_open.store(true, std::memory_order_relaxed);
            g_selected = g_current;
            g_pointX = g_pointY = 0.0f;
        }
        return 0u;
    case State::Open:
    {
        refreshSlots();
        auto point = [](float x, float y)
        {
            const int slot = slotAt(x, y);
            if (owned(slot))
                g_selected = slot;
        };
        if (g_scrollMode)
        {
            // Mouse-wheel mode: no button held, the mouse ignored; it closes
            // (switching) a moment after the last notch.
            if (now - g_lastScroll > kScrollCloseSeconds)
                close(true);
            return 0u;
        }
        if (std::hypot(stickX, stickY) > 0.5f)
            point(stickX, stickY);
        g_pointX += mouseDx;
        g_pointY += mouseDy;
        const float len = std::hypot(g_pointX, g_pointY);
        if (len > 120.0f)
        {
            g_pointX *= 120.0f / len;
            g_pointY *= 120.0f / len;
        }
        if ((mouseDx != 0.0f || mouseDy != 0.0f) && std::hypot(g_pointX, g_pointY) > 30.0f)
            point(g_pointX, g_pointY);
        if ((down & g_heldButton) == 0u)
            close(true);
        return 0u;
    }
    case State::Tap:
        if (--g_tapLeft > 0)
            return g_tapButtons;
        g_state = State::Idle;
        return 0u;
    }
    return 0u;
}

namespace
{
    // raylib's shapes have no anti-aliasing: a ring segment drawn as a core
    // shrunk by half a pixel plus a faint copy grown by half a pixel, so its
    // edges blend over about a pixel instead of stair-stepping.
    void drawSoftRing(Vector2 c, float inner, float outer, float a0, float a1, Color col)
    {
        const float a = col.a / 255.0f;
        const float fringe = a * 0.5f;
        const float core = 1.0f - (1.0f - a) / (1.0f - fringe); // the two together = a
        const float mid = std::max(1.0f, (inner + outer) * 0.5f);
        const float px = 0.7f, da = px / mid * 57.29578f;
        const int segs = std::max(24, static_cast<int>((a1 - a0) / 1.5f));
        DrawRing(c, std::max(0.0f, inner - px), outer + px, a0 - da, a1 + da, segs,
                 Color{col.r, col.g, col.b, static_cast<unsigned char>(fringe * 255.0f)});
        DrawRing(c, inner + px, outer - px, a0 + da, a1 - da, segs,
                 Color{col.r, col.g, col.b, static_cast<unsigned char>(std::clamp(core, 0.0f, 1.0f) * 255.0f)});
    }
}

void ps2WeaponWheelDraw(float x, float y, float w, float h)
{
    if (!g_open.load(std::memory_order_relaxed))
        return;
    const int n = slotCount();
    const float cx = x + w * 0.5f, cy = y + h * 0.5f;
    const float unit = h / 480.0f;
    const float outer = 205.0f * unit, inner = 128.0f * unit;
    unsigned char tint[3], accent[3];
    ps2WheelColours(tint, accent);
    // VCS: light segments (its Definitive Edition); LCS: dark, from the tint.
    const bool light = g_game.twoTone;
    // As the later Definitive Edition wheels: the other slots see-through,
    // the chosen one solid (VCS: translucent white / solid white; LCS: the
    // dark tint / a lighter one), plus the accent band below.
    const Color segment = light ? Color{236, 232, 240, 150}
                                : Color{static_cast<unsigned char>(tint[0] / 4), static_cast<unsigned char>(tint[1] / 4),
                                        static_cast<unsigned char>(tint[2] / 4), 125};
    const Color chosen = light ? Color{255, 255, 255, 245}
                               : Color{static_cast<unsigned char>(std::min(255, tint[0] / 2 + 12)),
                                       static_cast<unsigned char>(std::min(255, tint[1] / 2 + 12)),
                                       static_cast<unsigned char>(std::min(255, tint[2] / 2 + 12)), 215};
    const float step = 360.0f / static_cast<float>(n), gap = 1.2f;
    std::lock_guard<std::mutex> lock(g_iconMutex);
    refreshModIcons();
    for (int k = 0; k < n; ++k)
    {
        // raylib's angles: 0 = right, clockwise on screen; the slot k sits
        // at k * step clockwise from the bottom (90).
        const float mid = 90.0f + k * step;
        const bool selected = k == g_selected;
        // The chosen slot gets an accent band just outside the ring (as the
        // Definitive Editions' wheel): the slot juts out by the band's width.
        const float a0 = mid - step * 0.5f + gap, a1 = mid + step * 0.5f - gap;
        drawSoftRing(Vector2{cx, cy}, inner, outer, a0, a1, selected ? chosen : segment);
        if (selected)
            drawSoftRing(Vector2{cx, cy}, outer, outer + 7.0f * unit, a0, a1, Color{accent[0], accent[1], accent[2], 240});
        if (!owned(k))
            continue;
        const int type = k == 0 && g_slots[0].type < 0 ? 0 : g_slots[k].type;
        const float r = (inner + outer) * 0.5f, a = mid * 3.14159265f / 180.0f;
        const Vector2 at{cx + std::cos(a) * r, cy + std::sin(a) * r};
        const float size = (outer - inner) * 0.78f;
        if (const Texture2D *t = iconTexture(type))
        {
            const unsigned char shade = 255; // full brightness; the chosen slot shows by its segment
            DrawTexturePro(*t, Rectangle{0, 0, static_cast<float>(t->width), static_cast<float>(t->height)},
                           Rectangle{at.x - size * 0.5f, at.y - size * 0.5f, size, size}, Vector2{0, 0}, 0.0f,
                           Color{shade, shade, shade, 255});
        }
        else if (g_game.name)
        {
            // No icon (yet): the name, small, shrunk to fit the segment.
            const char *name = g_game.name(type);
            int fs = std::max(8, static_cast<int>(12.0f * unit));
            while (fs > 6 && MeasureText(name, fs) > size)
                --fs;
            DrawText(name, static_cast<int>(at.x - MeasureText(name, fs) * 0.5f), static_cast<int>(at.y - fs * 0.5f),
                     fs, light ? Color{60, 40, 60, 230} : Color{230, 230, 230, 220});
        }
    }
    // The pointed-at weapon's name in the middle, its ammo under it.
    if (g_selected >= 0 && owned(g_selected) && g_game.name)
    {
        const Ps2WeaponSlot &slot = g_slots[g_selected];
        const int type = std::max(0, slot.type);
        std::string ammo;
        if (g_game.showsAmmo && g_game.showsAmmo(type) && slot.total > 0)
            ammo = std::to_string(slot.clip) + " / " + std::to_string(std::max(0, slot.total - slot.clip));
        ps2WheelDrawCentreName(g_game.name(type), ammo.c_str(), cx, cy, unit, inner * 1.7f);
    }
}
