#include "runtime/ps2_radio_wheel.h"
#include "runtime/ps2_weapon_wheel.h"
#include "runtime/ps2_host_settings.h"
#include "runtime/ps2_music_station.h"
#include "runtime/ps2_platform.h"
#include "runtime/gs/gs_texture_replacements.h"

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
    std::atomic<bool> g_available{true}; // the vehicle has a radio
    std::atomic<bool> g_tapRequest{false};

    // Station icons: decoded images handed over by the game side (any
    // thread), turned into textures on the window thread: the logo as it is
    // (the pointed-at disc) and as a white silhouette (the others), as the
    // Definitive Editions draw them.
    struct Icon
    {
        int w = 0, h = 0;
        std::vector<uint8_t> rgba;
        int modW = 0, modH = 0; // a mod's replacement, drawn instead when set
        std::vector<uint8_t> modRgba;
        bool dirty = false, saved = false;
        Texture2D colour{}, white{};
    };
    std::mutex g_iconMutex;
    std::vector<Icon> g_icons;
    // Custom Soundtracks' logo: custom_logo.png beside the executable (or
    // PS2X_CUSTOM_LOGO; ps2MusicStationLogoPath), loaded at the first draw.
    // The name font (ps2RadioWheelSetFont): pixels from any thread, made a
    // texture on the window thread.
    struct NameFont
    {
        std::vector<uint8_t> rgba;
        int w = 0, h = 0;
        const Ps2RadioWheelGlyph *glyphs = nullptr;
        int count = 0, lineHeight = 0, space = 0;
        float size = 1.0f;
        int sheetScale = 1; // the sheet as stored is this many times the game's
        bool dirty = false;
        Texture2D texture{};
    };
    NameFont g_font;   // Original: the game's own font, from its files
    NameFont g_modern; // Modern: the port's (name_font.png + .txt beside the runner, or the player's in config/)
    std::vector<Ps2RadioWheelGlyph> g_modernGlyphs;
    bool g_modernTried = false;
    NameFont *g_use = &g_font; // the one drawing now

    const Ps2RadioWheelGlyph *findGlyph(char c)
    {
        for (int i = 0; i < g_use->count; ++i)
            if (g_use->glyphs[i].c == c)
                return &g_use->glyphs[i];
        return nullptr;
    }

    // Width in sheet pixels of one line in the name font.
    float fontLineWidth(const std::string &text)
    {
        float width = 0.0f;
        for (const char c : text)
        {
            const Ps2RadioWheelGlyph *g = findGlyph(c);
            width += g != nullptr ? static_cast<float>(g->padLeft + g->w + g->padRight) : static_cast<float>(g_use->space);
        }
        return width;
    }

    void drawFontLine(const std::string &text, float x, float y, float scale, Color colour)
    {
        for (const char c : text)
        {
            const Ps2RadioWheelGlyph *g = findGlyph(c);
            if (g == nullptr)
            {
                x += g_use->space * scale;
                continue;
            }
            x += g->padLeft * scale;
            DrawTexturePro(g_use->texture,
                           Rectangle{static_cast<float>(g->x * g_use->sheetScale), static_cast<float>(g->y * g_use->sheetScale),
                                     static_cast<float>(g->w * g_use->sheetScale), static_cast<float>(g->h * g_use->sheetScale)},
                           Rectangle{x, y + g->yOffset * scale, g->w * scale, g->h * scale}, Vector2{0.0f, 0.0f}, 0.0f,
                           colour);
            x += (g->w + g->padRight) * scale;
        }
    }

    // A name too wide for the middle splits at the space nearest its centre.
    std::vector<std::string> splitName(const std::string &name, bool tooWide)
    {
        if (!tooWide)
            return {name};
        size_t best = std::string::npos;
        for (size_t i = 0; i < name.size(); ++i)
            if (name[i] == ' ' && (best == std::string::npos ||
                                   std::abs(static_cast<long>(i) - static_cast<long>(name.size() / 2)) <
                                       std::abs(static_cast<long>(best) - static_cast<long>(name.size() / 2))))
                best = i;
        if (best == std::string::npos)
            return {name};
        return {name.substr(0, best), name.substr(best + 1)};
    }

    // A colour from the settings (0xRRGGBB), or the game's own when -1.
    Color wheelColour(int setting, const unsigned char (&fallback)[3])
    {
        if (setting < 0)
            return Color{fallback[0], fallback[1], fallback[2], 255};
        return Color{static_cast<unsigned char>((setting >> 16) & 0xFF), static_cast<unsigned char>((setting >> 8) & 0xFF),
                     static_cast<unsigned char>(setting & 0xFF), 255};
    }

    // The Modern name font: name_font.png and name_font.txt (the glyph
    // table: "line <h> space <w> size <s>", then "<code> x y w h yOffset
    // padLeft padRight" per glyph), the player's in config/ first, else the
    // port's beside the runner. Window thread, at the first draw.
    void loadModernFont()
    {
        if (g_modernTried)
            return;
        g_modernTried = true;
        for (const std::filesystem::path &dir : {ps2ConfigDirectory(), ps2ExecutableDirectory()})
        {
            std::error_code ec;
            const std::filesystem::path png = dir / "name_font.png", txt = dir / "name_font.txt";
            if (!std::filesystem::exists(png, ec) || !std::filesystem::exists(txt, ec))
                continue;
            FILE *f = std::fopen(txt.string().c_str(), "r");
            if (f == nullptr)
                continue;
            char line[256];
            int lineHeight = 0, space = 0;
            float size = 1.0f;
            g_modernGlyphs.clear();
            while (std::fgets(line, sizeof(line), f))
            {
                if (line[0] == '#')
                    continue;
                int code, x, y, w, h, yo, pl, pr;
                if (std::sscanf(line, "line %d space %d size %f", &lineHeight, &space, &size) >= 2)
                    continue;
                if (std::sscanf(line, "%d %d %d %d %d %d %d %d", &code, &x, &y, &w, &h, &yo, &pl, &pr) == 8 && code > 32 &&
                    code < 127)
                    g_modernGlyphs.push_back(Ps2RadioWheelGlyph{static_cast<char>(code), static_cast<uint16_t>(x),
                                                                static_cast<uint16_t>(y), static_cast<uint16_t>(w),
                                                                static_cast<uint16_t>(h), static_cast<int8_t>(std::clamp(yo, -128, 127)),
                                                                static_cast<int8_t>(std::clamp(pl, -128, 127)),
                                                                static_cast<int8_t>(std::clamp(pr, -128, 127))});
            }
            std::fclose(f);
            Image image = LoadImage(png.string().c_str());
            if (image.data == nullptr || g_modernGlyphs.empty() || lineHeight <= 0)
            {
                UnloadImage(image);
                continue;
            }
            ImageFormat(&image, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
            const auto *p = static_cast<const uint8_t *>(image.data);
            g_modern.rgba.assign(p, p + static_cast<size_t>(image.width) * image.height * 4u);
            g_modern.w = image.width;
            g_modern.h = image.height;
            UnloadImage(image);
            g_modern.glyphs = g_modernGlyphs.data();
            g_modern.count = static_cast<int>(g_modernGlyphs.size());
            g_modern.lineHeight = lineHeight;
            g_modern.space = space;
            g_modern.size = size > 0.0f ? size : 1.0f;
            g_modern.sheetScale = 1;
            g_modern.dirty = true;
            std::fprintf(stderr, "[wheels] name font: %s (%d glyphs)\n", png.string().c_str(), g_modern.count);
            return;
        }
    }

    // The name large in the middle (both wheels): the game's radio font when
    // it has been read, else the overlay's; a too-wide name on two lines; an
    // optional smaller line under it (the weapon wheel's ammo). Caller holds
    // g_iconMutex.
    void drawCentreName(const std::string &name, const std::string &sub, float cx, float cy, float unit,
                        float maxWidth, Color accent)
    {
        loadModernFont();
        g_use = (ps2HostSettings().nameFontStyle == 0 && g_modern.count > 0) ? &g_modern : &g_font;
        if (!sub.empty())
            cy -= 12.0f * unit; // the name and its line centred as a pair
        float bottom = cy;
        if (g_use->dirty)
        {
            g_use->dirty = false;
            if (g_use->texture.id != 0)
                UnloadTexture(g_use->texture);
            Image image{g_use->rgba.data(), g_use->w, g_use->h, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
            g_use->texture = LoadTextureFromImage(image);
            GenTextureMipmaps(&g_use->texture);
            SetTextureFilter(g_use->texture, TEXTURE_FILTER_TRILINEAR);
        }
        if (g_use->texture.id != 0)
        {
            // The game's radio font (VCS: its script), as the station pop-up.
            const float scale = 50.0f * unit * g_use->size / static_cast<float>(std::max(1, g_use->lineHeight));
            const auto lines = splitName(name, fontLineWidth(name) * scale > maxWidth);
            const float lineH = g_use->lineHeight * scale;
            float ty = cy - lineH * static_cast<float>(lines.size()) * 0.5f;
            for (const std::string &line : lines)
            {
                const float tx = cx - fontLineWidth(line) * scale * 0.5f;
                drawFontLine(line, tx + 2.0f * unit, ty + 2.0f * unit, scale, Color{0, 0, 0, 150});
                drawFontLine(line, tx, ty, scale, accent);
                ty += lineH;
            }
            bottom = ty;
        }
        else
        {
            const int big = std::max(14, static_cast<int>(std::lround(30.0f * unit)));
            const auto lines = splitName(name, MeasureText(name.c_str(), big) > maxWidth);
            float ty = cy - big * 1.1f * static_cast<float>(lines.size()) * 0.5f;
            for (const std::string &line : lines)
            {
                const int tw = MeasureText(line.c_str(), big);
                DrawText(line.c_str(), static_cast<int>(cx - tw * 0.5f) + 2, static_cast<int>(ty) + 2, big,
                         Color{0, 0, 0, 120});
                DrawText(line.c_str(), static_cast<int>(cx - tw * 0.5f), static_cast<int>(ty), big, accent);
                ty += big * 1.1f;
            }
            bottom = ty;
        }
        if (!sub.empty())
        {
            const int small = std::max(10, static_cast<int>(std::lround(17.0f * unit)));
            const int tw = MeasureText(sub.c_str(), small);
            const float sy = bottom + 6.0f * unit;
            DrawText(sub.c_str(), static_cast<int>(cx - tw * 0.5f) + 1, static_cast<int>(sy) + 1, small, Color{0, 0, 0, 140});
            DrawText(sub.c_str(), static_cast<int>(cx - tw * 0.5f), static_cast<int>(sy), small, Color{235, 235, 235, 220});
        }
    }

    Texture2D g_customLogo{};
    bool g_customLogoTried = false;

    void loadCustomLogo()
    {
        if (g_customLogoTried)
            return;
        g_customLogoTried = true;
        const std::string path = ps2MusicStationLogoPath();
        std::error_code ec;
        if (!std::filesystem::exists(path, ec))
            return;
        g_customLogo = LoadTexture(path.c_str());
        if (g_customLogo.id != 0)
        {
            GenTextureMipmaps(&g_customLogo);
            SetTextureFilter(g_customLogo, TEXTURE_FILTER_TRILINEAR);
        }
    }
    bool g_iconsLoadedFromCache = false;

    std::filesystem::path iconPath(int station)
    {
        return ps2ConfigDirectory() / "radio_icons" / g_game.iconKey / ("station_" + std::to_string(station) + ".png");
    }

    // Texture-pack replacements of the icons: per station the key set by the
    // game override; re-matched whenever the enabled mods change.
    struct ModKey
    {
        uint64_t clutHash = 0;
        uint32_t bits = 0;
    };
    std::mutex g_modKeyMutex;
    std::vector<ModKey> g_modKeys;
    uint64_t g_modKeysVersion = 0, g_modKeysApplied = ~0ull;
    uint64_t g_modIndexApplied = ~0ull;

    void refreshModIcons()
    {
        std::vector<ModKey> keys;
        uint64_t keysVersion;
        {
            std::lock_guard<std::mutex> lock(g_modKeyMutex);
            keys = g_modKeys;
            keysVersion = g_modKeysVersion;
        }
        const uint64_t indexVersion = gsrepl::currentVersion();
        if (keys.empty() || (keysVersion == g_modKeysApplied && indexVersion == g_modIndexApplied))
            return;
        g_modKeysApplied = keysVersion;
        g_modIndexApplied = indexVersion;
        const std::shared_ptr<const gsrepl::Index> index = gsrepl::current();
        for (size_t s = 0; s < keys.size(); ++s)
        {
            const ModKey &key = keys[s];
            const gsrepl::Entry *entry = nullptr;
            if (index != nullptr && key.clutHash != 0)
                for (const auto &[k, e] : index->files)
                    if (k.clutHash == key.clutHash && k.bits == key.bits && !e.inlineLoad)
                    {
                        entry = &e;
                        break;
                    }
            if (entry == nullptr)
            {
                ps2RadioWheelSetIconOverride(static_cast<int>(s), 0, 0, nullptr);
                continue;
            }
            // Through the pack loader, BCn decoded on the CPU: raylib cannot
            // decode BC7, and reading its buffer as RGBA read past the end.
            gsrepl::Image image;
            std::string error;
            std::vector<uint8_t> rgba;
            uint32_t w = 0, h = 0;
            if (gsrepl::loadImage(entry->path, image, error) && gsrepl::decodeRgba(image, rgba, w, h))
            {
                ps2RadioWheelSetIconOverride(static_cast<int>(s), static_cast<int>(w), static_cast<int>(h), rgba.data());
                std::fprintf(stderr, "[radio wheel] station %zu icon from mod: %s\n", s, entry->path.c_str());
            }
            else
            {
                ps2RadioWheelSetIconOverride(static_cast<int>(s), 0, 0, nullptr);
                std::fprintf(stderr, "[radio wheel] station %zu: mod icon %s not usable (%s)\n", s,
                             entry->path.c_str(), error.empty() ? "unsupported format" : error.c_str());
            }
        }
    }

    // Window thread: new or changed icons become textures (and go to the
    // cache); the first call also loads the cache.
    void refreshIcons()
    {
        if (g_game.iconKey == nullptr)
            return;
        refreshModIcons();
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
            if (!icon.dirty || (icon.rgba.empty() && icon.modRgba.empty()))
                continue;
            icon.dirty = false;
            if (!icon.saved && !icon.rgba.empty())
            {
                Image original{icon.rgba.data(), icon.w, icon.h, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
                std::error_code ec;
                std::filesystem::create_directories(iconPath(s).parent_path(), ec);
                ExportImage(original, iconPath(s).string().c_str());
                icon.saved = true;
            }
            const bool mod = !icon.modRgba.empty();
            std::vector<uint8_t> &source = mod ? icon.modRgba : icon.rgba;
            const int w = mod ? icon.modW : icon.w, h = mod ? icon.modH : icon.h;
            Image image{source.data(), w, h, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
            if (icon.colour.id != 0)
                UnloadTexture(icon.colour);
            if (icon.white.id != 0)
                UnloadTexture(icon.white);
            icon.colour = LoadTextureFromImage(image);
            std::vector<uint8_t> white(source);
            for (size_t k = 0; k < white.size(); k += 4)
                white[k] = white[k + 1] = white[k + 2] = 255;
            Image whiteImage{white.data(), w, h, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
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
    bool g_scrollMode = false; // opened by the mouse wheel: closes itself
    double g_lastScroll = 0.0;
    constexpr double kScrollCloseSeconds = 1.5;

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
        g_scrollMode = false;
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
    // Into the cache now (not when the wheel is next drawn), so a later start
    // has it even if the wheel is never opened this session.
    icon.saved = false;
    if (g_game.iconKey != nullptr)
    {
        std::error_code ec;
        std::filesystem::create_directories(iconPath(station).parent_path(), ec);
        Image image{icon.rgba.data(), width, height, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
        icon.saved = ExportImage(image, iconPath(station).string().c_str());
    }
}

void ps2RadioWheelSetIconOverride(int station, int width, int height, const uint8_t *rgba)
{
    if (station < 0 || station >= 64)
        return;
    std::lock_guard<std::mutex> lock(g_iconMutex);
    if (g_icons.size() <= static_cast<size_t>(station))
        g_icons.resize(static_cast<size_t>(station) + 1u);
    Icon &icon = g_icons[static_cast<size_t>(station)];
    if (rgba == nullptr || width <= 0 || height <= 0)
    {
        if (icon.modRgba.empty())
            return;
        icon.modRgba.clear();
        icon.modW = icon.modH = 0;
    }
    else
    {
        icon.modW = width;
        icon.modH = height;
        icon.modRgba.assign(rgba, rgba + static_cast<size_t>(width) * height * 4u);
        // PCSX2 packs keep the PS2's alpha range (0x80 = opaque), which the
        // GS draw doubles; an image whose alpha never exceeds 0x80 is in
        // that range, so scale it to 0..255 like the game's own logos.
        uint8_t maxAlpha = 0;
        for (size_t k = 3; k < icon.modRgba.size(); k += 4)
            maxAlpha = std::max(maxAlpha, icon.modRgba[k]);
        if (maxAlpha <= 0x80u)
            for (size_t k = 3; k < icon.modRgba.size(); k += 4)
                icon.modRgba[k] = static_cast<uint8_t>(std::min(255, icon.modRgba[k] * 2));
    }
    icon.dirty = true;
}

void ps2RadioWheelSetIconModKey(int station, uint64_t clutHash, uint32_t gsBits)
{
    if (station < 0 || station >= 64)
        return;
    std::lock_guard<std::mutex> lock(g_modKeyMutex);
    if (g_modKeys.size() <= static_cast<size_t>(station))
        g_modKeys.resize(static_cast<size_t>(station) + 1u);
    g_modKeys[static_cast<size_t>(station)] = ModKey{clutHash, gsBits};
    ++g_modKeysVersion;
}

void ps2RadioWheelSetFont(int width, int height, const uint8_t *rgba, const Ps2RadioWheelGlyph *glyphs,
                          int glyphCount, int lineHeight, int spaceAdvance, float size)
{
    if (width <= 0 || height <= 0 || rgba == nullptr || glyphs == nullptr || glyphCount <= 0)
        return;
    std::lock_guard<std::mutex> lock(g_iconMutex);
    // The game's sheet is small (a 256 px sheet drawn at about 2.5x): it is
    // enlarged 4x with a smooth (bicubic) resize and its edges sharpened
    // again, so the letters stay clean instead of blurry at the wheel's size.
    // The layout scales exactly, so the glyph boxes still fit (times 4).
    constexpr int kUp = 4;
    std::vector<uint8_t> pixels(rgba, rgba + static_cast<size_t>(width) * height * 4u);
    Image image{pixels.data(), width, height, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
    Image big = ImageCopy(image);
    ImageResize(&big, width * kUp, height * kUp);
    auto *p = static_cast<uint8_t *>(big.data);
    for (int i = 0; i < width * kUp * height * kUp; ++i)
    {
        float a = std::clamp((p[i * 4 + 3] / 255.0f - 0.12f) / 0.40f, 0.0f, 1.0f); // low cut: thin strokes stay
        a = a * a * (3.0f - 2.0f * a);
        p[i * 4 + 0] = p[i * 4 + 1] = p[i * 4 + 2] = 255; // white: tinted when drawn
        p[i * 4 + 3] = static_cast<uint8_t>(a * 255.0f + 0.5f);
    }
    g_font.rgba.assign(p, p + static_cast<size_t>(width) * kUp * height * kUp * 4u);
    UnloadImage(big);
    g_font.sheetScale = kUp;
    g_font.w = width * kUp;
    g_font.h = height * kUp;
    g_font.glyphs = glyphs;
    g_font.count = glyphCount;
    g_font.lineHeight = lineHeight;
    g_font.space = spaceAdvance;
    g_font.size = size > 0.0f ? size : 1.0f;
    g_font.dirty = true;
}

bool ps2RadioWheelDefaultColours(int &tint, int &accent)
{
    if (g_game.count <= 0)
        return false;
    tint = (g_game.tint[0] << 16) | (g_game.tint[1] << 8) | g_game.tint[2];
    accent = (g_game.accent[0] << 16) | (g_game.accent[1] << 8) | g_game.accent[2];
    return true;
}

void ps2WheelColours(unsigned char tint[3], unsigned char accent[3])
{
    const Color t = wheelColour(ps2HostSettings().radioWheelTint, g_game.tint);
    const Color a = wheelColour(ps2HostSettings().radioWheelAccent, g_game.accent);
    tint[0] = t.r, tint[1] = t.g, tint[2] = t.b;
    accent[0] = a.r, accent[1] = a.g, accent[2] = a.b;
}

void ps2WheelDrawCentreName(const char *name, const char *sub, float cx, float cy, float unit, float maxWidth)
{
    std::lock_guard<std::mutex> lock(g_iconMutex);
    drawCentreName(name ? name : "", sub ? sub : "", cx, cy, unit, maxWidth,
                   wheelColour(ps2HostSettings().radioWheelAccent, g_game.accent));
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

void ps2RadioWheelChoose(int entry)
{
    g_choice.store(entry, std::memory_order_relaxed);
}

int ps2RadioWheelCurrent()
{
    return g_registered && g_game.current ? g_game.current() : -1;
}

void ps2RadioWheelSetAvailable(bool available)
{
    g_available.store(available, std::memory_order_relaxed);
}

void ps2RadioWheelScroll(int steps, bool mayOpen)
{
    if (steps == 0)
        return;
    mayOpen = mayOpen && g_available.load(std::memory_order_relaxed);
    if (mayOpen && g_state == State::Idle && !ps2HostSettings().radioWheel && g_registered)
    {
        // Without the radio wheel the mouse wheel changes the station itself,
        // both ways. The game takes a moment to tune: until then the next
        // notch goes on from the one just asked for.
        static int s_asked = -1;
        static double s_askedAt = -10.0;
        const double now = GetTime();
        const int n = entryCount();
        int at = now - s_askedAt < 1.5 && s_asked >= 0 ? s_asked : g_game.current ? entryIndexOf(g_game.current()) : -1;
        if (at < 0)
            return;
        for (int i = std::abs(steps); i > 0; --i)
            do
                at = (at + (steps > 0 ? 1 : n - 1)) % n;
            while (entryId(at) == kRadioWheelCustom && ps2MusicStationTrackCount() == 0u);
        s_asked = at;
        s_askedAt = now;
        ps2RadioWheelChoose(entryId(at));
        std::fprintf(stderr, "[radio wheel] mouse wheel: %s\n", entryName(at).c_str());
        return;
    }
    if (g_state == State::Idle && mayOpen && ps2HostSettings().radioWheel && g_registered)
    {
        g_state = State::Open;
        g_scrollMode = true;
        g_open.store(true, std::memory_order_relaxed);
        g_selected = g_game.current ? entryIndexOf(g_game.current()) : -1;
    }
    if (g_state != State::Open)
        return;
    g_lastScroll = GetTime();
    const int n = entryCount();
    const int from = g_selected < 0 ? 0 : g_selected;
    g_selected = ((from + steps) % n + n) % n;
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
    // With the wheel switched off, a press asked for by ps2RadioWheelRequestTap
    // (the mouse wheel's choice in VCS) is still played.
    const bool tap = g_state == State::Tap || (g_state == State::Idle && g_tapRequest.load(std::memory_order_relaxed));
    const bool enabled = (ps2HostSettings().radioWheel || tap) && g_registered.load(std::memory_order_acquire);
    if (!enabled || !driving || !g_available.load(std::memory_order_relaxed))
    {
        // Leaving the vehicle (or switching the option off) closes the wheel
        // without tuning; a press being held back is let through.
        const bool wasHolding = g_state == State::Pending || g_state == State::Open;
        if (g_state != State::Idle)
            close(false);
        return l1Down && !wasHolding;
    }
    const double now = GetTime();
    // PS2X_RADIO_WHEEL_TEST=<entry>[,<entry>...] (scripted tests, which
    // cannot hold a button through the host input): 3 s into a drive, then
    // every 6 s (PS2X_RADIO_WHEEL_TEST_SECONDS), choose the next entry
    // (station index; "custom" / "off") as if from the wheel, which is open for
    // the last PS2X_RADIO_WHEEL_TEST_OPEN seconds before (default 0).
    {
        static const char *s_test = std::getenv("PS2X_RADIO_WHEEL_TEST");
        static const auto seconds = [](const char *name, double otherwise)
        {
            const char *env = std::getenv(name);
            return env != nullptr ? std::atof(env) : otherwise;
        };
        static const double s_every = seconds("PS2X_RADIO_WHEEL_TEST_SECONDS", 6.0);
        static const double s_open = seconds("PS2X_RADIO_WHEEL_TEST_OPEN", 0.0);
        static double s_next = 0.0;
        static size_t s_at = 0;
        if (s_test != nullptr && s_test[s_at] != '\0')
        {
            if (s_open > 0.0 && s_next != 0.0 && now > s_next - s_open)
                g_open.store(true, std::memory_order_relaxed);
            if (s_next == 0.0)
                s_next = now + 3.0;
            else if (now > s_next)
            {
                s_next = now + s_every;
                std::string t = s_test + s_at;
                const size_t comma = t.find(',');
                s_at += comma == std::string::npos ? t.size() : comma + 1;
                t = t.substr(0, comma);
                g_selected = entryIndexOf(t == "custom" ? kRadioWheelCustom
                                                        : (t == "off" ? kRadioWheelOff : std::atoi(t.c_str())));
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
        if (g_scrollMode)
        {
            if (GetTime() - g_lastScroll > kScrollCloseSeconds)
                close(true);
            return false;
        }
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
    if (!g_open.load(std::memory_order_relaxed) && !ps2WeaponWheelOpen())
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
    const Color tint = wheelColour(ps2HostSettings().radioWheelTint, g_game.tint);
    DrawRectangle(0, 0, GetScreenWidth(), GetScreenHeight(), Color{tint.r, tint.g, tint.b, 110});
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
    const Color accent = wheelColour(ps2HostSettings().radioWheelAccent, g_game.accent);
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
        if (station == kRadioWheelCustom)
            loadCustomLogo();
        if (station == kRadioWheelCustom && g_customLogo.id != 0)
        {
            const unsigned char shade = selected ? 255 : 110;
            const float size = disc * 1.55f;
            DrawTexturePro(g_customLogo,
                           Rectangle{0.0f, 0.0f, static_cast<float>(g_customLogo.width), static_cast<float>(g_customLogo.height)},
                           Rectangle{at.x - size * 0.5f, at.y - size * 0.5f, size, size}, Vector2{0.0f, 0.0f}, 0.0f,
                           Color{shade, shade, shade, 255});
            continue;
        }
        const Icon *icon = nullptr;
        if (station >= 0 && station < static_cast<int>(g_icons.size()) && g_icons[static_cast<size_t>(station)].colour.id != 0)
            icon = &g_icons[static_cast<size_t>(station)];
        if (icon != nullptr)
        {
            // In colour, darkened until pointed at (as the pause menu's
            // Audio page shows the logos it has not highlighted).
            const Texture2D &t = icon->colour;
            const unsigned char shade = selected ? 255 : 110;
            const float size = disc * 1.55f;
            DrawTexturePro(t, Rectangle{0.0f, 0.0f, static_cast<float>(t.width), static_cast<float>(t.height)},
                           Rectangle{at.x - size * 0.5f, at.y - size * 0.5f, size, size}, Vector2{0.0f, 0.0f}, 0.0f,
                           Color{shade, shade, shade, 255});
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
        drawCentreName(entryName(g_selected), "", cx, cy, unit, (ring - disc) * 1.6f, accent);
    }
}
