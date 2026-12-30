// Runtime prompt art: the button prompts follow the live bindings.
//
// See ps2_prompt_art.h. Two families are generated:
//  - keyboard: keycaps labelled with the key bound to the action each PS2
//    button serves (same labels as the shipped art: W/LMB/S/E, arrows,
//    SPACE/Q/RMB for the map icons);
//  - controller sets: the glyph of the host button that currently reaches
//    each PS2 button (hostButtonForPs2), so Classic / Modern / Custom
//    layouts - and the on-foot / in-vehicle contexts - are reflected in the
//    art. Face buttons are letter or PlayStation-symbol discs, shoulders /
//    sticks / menu buttons are pills, host D-pad inputs are arrows.
//
// The runtime cannot reuse the Python tools, so everything is drawn with
// raylib's image API and exported as DDS files. Alpha is written in the GS scale
// (0x80 = opaque) the replacement pipeline expects.
#include "runtime/gs/gs_texture_capture.h"
#include "runtime/gs/gs_texture_replacements.h"
#include "runtime/ps2_prompt_art.h"

#include "runtime/ps2_platform.h"

#include "runtime/ps2_host_settings.h"
#include "runtime/ps2_mods.h"

#include "raylib.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <cmath>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace
{
    // Write through a temporary name and rename. The texture-replacement index
    // watches this folder and reloads a file as soon as its stamp changes; a
    // direct ExportImage on Windows was caught mid-write ("Failed to open
    // file" then "cannot decode PNG") and the prompt art was dropped for that
    // refresh. A rename is atomic on both platforms, and the .tmp name does not
    // parse as a replacement key.
    // Half the size. Colours count by their alpha, so an edge does not pick up
    // the colour of the empty pixels next to it.
    std::vector<uint8_t> halved(const uint8_t *from, int width, int height)
    {
        const int w = width / 2, h = height / 2;
        std::vector<uint8_t> to(static_cast<size_t>(w) * h * 4u);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
            {
                const uint8_t *row = from + (static_cast<size_t>(y) * 2u * width + x * 2u) * 4u;
                const uint8_t *p[4] = {row, row + 4, row + width * 4u, row + width * 4u + 4};
                const unsigned alpha = p[0][3] + p[1][3] + p[2][3] + p[3][3];
                uint8_t *out = to.data() + (static_cast<size_t>(y) * w + x) * 4u;
                for (int c = 0; c < 3; ++c)
                {
                    unsigned sum = 0;
                    for (const uint8_t *q : p)
                        sum += q[c] * (alpha != 0u ? q[3] : 1u);
                    out[c] = static_cast<uint8_t>(alpha != 0u ? (sum + alpha / 2u) / alpha : sum / 4u);
                }
                out[3] = static_cast<uint8_t>((alpha + 2u) / 4u);
            }
        return to;
    }

    // Writes the picture as an uncompressed DDS file with its smaller sizes: it
    // is drawn at a fraction of its size, which without them is ragged. No
    // compression, because the art is written and read again during play.
    bool exportAtomically(Image &image, const fs::path &path)
    {
        ImageFormat(&image, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
        const uint8_t *top = static_cast<const uint8_t *>(image.data);
        // Most pictures stay the same when the player gets into a car: those
        // are not written (and not loaded by the renderer) again.
        std::error_code ec;
        static std::map<fs::path, uint64_t> s_written;
        uint64_t hash = 1469598103934665603ull;
        for (size_t at = 0, bytes = static_cast<size_t>(image.width) * image.height * 4u; at + 8u <= bytes; at += 8u)
        {
            uint64_t word;
            std::memcpy(&word, top + at, 8u);
            hash = (hash ^ word) * 1099511628211ull;
            hash ^= hash >> 32;
        }
        if (const auto it = s_written.find(path); it != s_written.end() && it->second == hash && fs::exists(path, ec))
            return true;
        s_written.erase(path);
        std::vector<std::vector<uint8_t>> levels;
        for (int w = image.width, h = image.height; levels.size() < 3u && w >= 64 && h >= 64 && w % 2 == 0 && h % 2 == 0;
             w /= 2, h /= 2)
            levels.push_back(halved(levels.empty() ? top : levels.back().data(), w, h));
        uint32_t header[37] = {0x20534444u /* "DDS " */, 124u, 0x2100Fu, static_cast<uint32_t>(image.height),
                               static_cast<uint32_t>(image.width), static_cast<uint32_t>(image.width) * 4u, 0u,
                               static_cast<uint32_t>(levels.size() + 1u)};
        header[19] = 32u;         // the pixel format's size
        header[20] = 4u;          // a FourCC follows
        header[21] = 0x30315844u; // "DX10"
        header[27] = 0x401008u;   // a texture with mip levels
        header[32] = 28u;         // DXGI_FORMAT_R8G8B8A8_UNORM
        header[33] = 3u;          // 2D
        header[35] = 1u;
        // The leading dot keeps the temporary name from parsing as a
        // replacement key while it exists (parseFileName rejects it).
        const fs::path temp = path.parent_path() / (".tmp-" + path.filename().string());
        {
            std::ofstream out(temp, std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char *>(header), sizeof(header));
            out.write(reinterpret_cast<const char *>(top), static_cast<std::streamsize>(image.width) * image.height * 4);
            for (const std::vector<uint8_t> &level : levels)
                out.write(reinterpret_cast<const char *>(level.data()), static_cast<std::streamsize>(level.size()));
            out.close();
            if (!out)
            {
                fs::remove(temp, ec);
                return false;
            }
        }
        for (int attempt = 0; attempt < 10; ++attempt)
        {
            fs::rename(temp, path, ec);
            if (!ec)
            {
                s_written[path] = hash;
                return true;
            }
            // Windows does not replace a file while the renderer reads it.
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        fs::remove(temp, ec);
        return false;
    }

    // The tables name the pictures as the game's textures are dumped (.png).
    fs::path artFileName(const char *name) { return fs::path(name).replace_extension(".dds"); }

    using namespace ps2controls;

    // The prompts are runtime art, so their resolution is ours to choose. At the
    // internal scale of 3x or 4x a 64 px prompt is stretched to two or three
    // hundred pixels on screen and reads as low-res next to the rest of the UI
    // (especially with a texture pack that upscales everything else). They are
    // generated at the size the display actually needs instead; the game maps
    // them onto its own quad with its own uv, so a larger texture costs nothing
    // but memory. PS2X_PROMPT_ART_SIZE overrides it for testing.
    int promptArtSize()
    {
        static const int s_size = []()
        {
            const char *env = std::getenv("PS2X_PROMPT_ART_SIZE");
            const int size = env ? std::atoi(env) : 256;
            return size >= 32 ? size : 256;
        }();
        return s_size;
    }

    // ---------------------------------------------------------------- tables
    // Which PS2 button each prompt texture shows (ps2controls order). The keys
    // are the names the replacement pipeline gives an upload
    // (<tex0hash>-<cluthash>-<tex0bits>.png), so they are per game: Vice City's
    // are the built-in default and other titles register theirs through
    // ps2PromptArtSetTables (game_overrides.cpp, where the disc is identified).
    using TextureArt = Ps2PromptTextureArt;
    using SheetCell = Ps2PromptSheetCell;
    using SheetArt = Ps2PromptSheetArt;

    const TextureArt kVcsTextures[] = {
        {"60a3a644467171e5-acbe9ae672fed823-00001113.png", 14}, // Cross
        {"d0d9f396c36b7411-bd20758f94447ef8-00001113.png", 12}, // Triangle
        {"a1b7cc92002291c5-b97a81b80c22e4c8-00001113.png", 4},  // D-pad Up
        {"47e8e408d74357d8-b97a81b80c22e4c8-00001113.png", 6},  // D-pad Down
        {"784c33b4a3241b19-b97a81b80c22e4c8-00001113.png", 7},  // D-pad Left
        {"3c60f292c5015937-b97a81b80c22e4c8-00001113.png", 5},  // D-pad Right
        {"c075546801b74bf1-6b7c470bee19b607-00001113.png", 15}, // map Target (Square)
        {"1c274bfc4808cd11-21fc390fe03ad8c0-00001113.png", 10}, // map Zoom L (L1)
        {"23ece69c64b71407-f6ce098a91a7ac7b-00001113.png", 11}, // map Zoom R (R1)
    };

    // The font-atlas cells the tutorial prompts live in (make_font_sheet.py).
    const SheetCell kVcsSheetCells[] = {
        // The places the font's own symbol table gives.
        {0, 230, 22, 22, 15},   // square
        {22, 230, 22, 22, 14},  // cross
        {44, 230, 22, 22, 13},  // circle
        {213, 207, 22, 22, 12}, // triangle
    };
    // Free places for the keys of the help texts: the rest of the last row, then
    // glyphs none of the game's languages uses. game_overrides.cpp (vcsFindSymbol)
    // gives the game the same places through ps2PromptHelpCells.
    const SheetCell kVcsKeyCells[] = {
        {67, 230, 22, 22, 0}, {90, 230, 22, 22, 0}, {113, 230, 22, 22, 0}, {136, 230, 22, 22, 0},
        {159, 230, 22, 22, 0}, {182, 230, 22, 22, 0}, {205, 230, 22, 22, 0}, {228, 230, 22, 22, 0},
        {12, 207, 22, 22, 0}, {35, 207, 22, 22, 0}, {58, 207, 22, 22, 0}, {81, 207, 22, 22, 0},
        {104, 207, 22, 22, 0}, {127, 207, 22, 22, 0}, {68, 115, 22, 22, 0}, {96, 115, 22, 22, 0},
    };
    const SheetArt kVcsSheets[] = {
        {"3ece7b57667e958b-f663bcea3bca5023-00002213.png", kVcsSheetCells,
         sizeof(kVcsSheetCells) / sizeof(kVcsSheetCells[0]), kVcsKeyCells,
         sizeof(kVcsKeyCells) / sizeof(kVcsKeyCells[0])},
    };

    const Ps2PromptArtTables kVcsTables{kVcsTextures, sizeof(kVcsTextures) / sizeof(kVcsTextures[0]), kVcsSheets,
                                        sizeof(kVcsSheets) / sizeof(kVcsSheets[0])};

    std::atomic<const Ps2PromptArtTables *> g_tables{nullptr};

    const Ps2PromptArtTables &promptTables()
    {
        const Ps2PromptArtTables *tables = g_tables.load(std::memory_order_acquire);
        return tables != nullptr ? *tables : kVcsTables;
    }

    // Keyboard: the action whose bound key each PS2 button's keycap shows.
    int keyboardActionFor(int ps2Button)
    {
        // In the game's menus the keyboard uses the fixed menu actions, not
        // the gameplay bindings.
        if (ps2controls::currentContext() == ps2controls::Menus)
        {
            switch (ps2Button)
            {
            case 14: return MenuAccept; // Cross
            case 13:
            case 12: return MenuBack; // Circle / Triangle
            case 4: return MenuUp;
            case 6: return MenuDown;
            case 7: return MenuLeft;
            case 5: return MenuRight;
            case 15: return MapTarget; // Square: Target On/Off on the map
            default: break;
            }
        }
        const bool driving = ps2controls::currentContext() == ps2controls::InVehicle;
        switch (ps2Button)
        {
        case 14: return driving ? MoveForward : Sprint; // Cross
        case 13: return Fire; // Circle
        case 12: return EnterVehicle; // Triangle
        case 15: return driving ? MoveBackward : Jump; // Square
        case 10: return driving ? Radio : Interact; // L1
        case 11: return driving ? Handbrake : Aim; // R1
        case 8: return driving ? LookLeft : NextWeapon; // L2
        case 9: return driving ? LookRight : NextWeapon; // R2
        case 1: return driving ? Horn : kNone; // L3
        case 2: return driving ? SideMission : LookBehind; // R3
        case 0: return ps2controls::CameraMode; // (raylib also names a type CameraMode)
        case 4: return MenuUp;
        case 6: return MenuDown;
        case 7: return MenuLeft;
        case 5: return MenuRight;
        default: return kNone;
        }
    }

    // The actions the help texts name with a key of its own, the common ones
    // first. (Accelerate, fire, ... are face buttons, which have their cells.)
    const int kHelpActions[] = {MoveLeft, MoveRight, LookLeft, LookRight, Radio, Horn, SideMission, LookBehind,
                                ps2controls::CameraMode, Interact, Handbrake, Aim, NextWeapon, VehicleLeanBack,
                                VehicleLeanForward, MoveForward, MoveBackward};

    int firstBinding(int action)
    {
        const auto &keys = ps2HostSettings().keys[action];
        return keys[0] != kNone ? keys[0] : keys[1];
    }

    size_t helpKeyCellCount()
    {
        const Ps2PromptArtTables &tables = promptTables();
        size_t count = tables.sheetCount > 0 ? SIZE_MAX : 0;
        for (size_t i = 0; i < tables.sheetCount; ++i)
            count = std::min(count, tables.sheets[i].keyCellCount);
        return count;
    }

    // What the free cells show. Keyboard: one action per cell, keys that name
    // themselves with one letter first (the best cells come first), each key
    // once. Controllers: the host buttons that reach the PS2 buttons the texts
    // write out, on foot or in a vehicle.
    std::vector<int> helpCells(const std::string &set)
    {
        std::vector<int> cells;
        const size_t room = helpKeyCellCount();
        if (set != "keyboard")
        {
            if (forklift() == 1) // the forks (helpButtonText)
            {
                const bool classic = ps2HostSettings().gamepadLayout == GamepadLayout::Classic;
                cells = classic ? std::vector<int>{PadUp, PadDown} : std::vector<int>{kPs2StickRightUp, kPs2StickRightDown};
                if (room < cells.size())
                    cells.clear();
            }
            for (const int ps2Button : {10, 11, 8, 9, 1, 2, 0}) // L1 R1 L2 R2 L3 R3 Select
                for (const int context : {static_cast<int>(OnFoot), static_cast<int>(InVehicle)})
                {
                    const int host = hostButtonForPs2(ps2Button, context);
                    if (host != kNone && cells.size() < room && std::find(cells.begin(), cells.end(), host) == cells.end())
                        cells.push_back(host);
                }
            for (const int stick : {kPs2StickLeft, kPs2StickRight, kPs2StickLeftSides, kPs2StickLeftUpDown})
                if (cells.size() < room)
                    cells.push_back(stick);
            return cells;
        }
        std::vector<std::string> labels;
        for (const bool letters : {true, false})
            for (int action : kHelpActions)
            {
                // There is no room for all: in a forklift its keys, for a bike's.
                if (forklift() == 1 && (action == VehicleLeanBack || action == VehicleLeanForward))
                    action = action == VehicleLeanBack ? ForkDown : ForkUp;
                const std::string label = promptBindingName(firstBinding(action));
                if (label.empty() || (label.size() == 1u) != letters || cells.size() >= room ||
                    std::find(labels.begin(), labels.end(), label) != labels.end())
                    continue;
                labels.push_back(label);
                cells.push_back(action);
            }
        return cells;
    }

    // The set whose help cells are in the art on disk: 0 none, 1 keyboard,
    // 2 a controller.
    std::atomic<int> g_helpCellsDrawn{0};
    // What they show, by the key's name for the keyboard, and how often that
    // changed. The game thread asks (ps2PromptHelpSlot).
    std::mutex g_drawnMutex;
    std::vector<int> g_drawnCells;
    std::vector<std::string> g_drawnLabels;
    std::atomic<int> g_drawnChanges{0};

    // The context the art is drawn for: the pad's prediction on a menu
    // toggle, or the real pad context (-1 = follow it).
    std::atomic<int> g_artContext{-1};

    int artContextValue()
    {
        const int c = g_artContext.load(std::memory_order_relaxed);
        return c >= 0 ? c : currentContext();
    }

    // ------------------------------------------------------- controller sets
    struct SetStyle
    {
        bool psSymbols;          // faces are the PlayStation shapes
        bool whiteStyle;         // DualSense: white disc with gray symbol
        Color ring;              // 0 alpha = no ring
        const char *face[4];     // PadA..PadY labels
        Color faceColor[4];
        const char *shoulder[4]; // PadLB, PadRB, PadLT, PadRT
        const char *stick[2];    // PadLS, PadRS
        const char *back;
        const char *start;
    };
    const SetStyle kSetXbox = {
        false, false, {0, 0, 0, 0},
        {"A", "B", "X", "Y"},
        {{16, 124, 16, 255}, {211, 47, 47, 255}, {0, 120, 215, 255}, {242, 196, 0, 255}},
        {"LB", "RB", "LT", "RT"}, {"LS", "RS"}, "VIEW", "MENU"};
    const SetStyle kSetSteam = {
        false, false, {102, 192, 244, 255},
        {"A", "B", "X", "Y"},
        {{245, 245, 245, 255}, {245, 245, 245, 255}, {245, 245, 245, 255}, {245, 245, 245, 255}},
        {"L1", "R1", "L2", "R2"}, {"L3", "R3"}, "VIEW", "MENU"};
    const SetStyle kSetSwitch = {
        false, false, {230, 0, 18, 255},
        {"B", "A", "Y", "X"},
        {{245, 245, 245, 255}, {245, 245, 245, 255}, {245, 245, 245, 255}, {245, 245, 245, 255}},
        {"L", "R", "ZL", "ZR"}, {"LS", "RS"}, "MINUS", "PLUS"};
    const SetStyle kSetDualsense = {
        true, true, {0, 0, 0, 0},
        {nullptr, nullptr, nullptr, nullptr}, {},
        {"L1", "R1", "L2", "R2"}, {"L3", "R3"}, "CREATE", "OPTIONS"};
    const SetStyle kSetDualshock = {
        true, false, {0, 0, 0, 0},
        {nullptr, nullptr, nullptr, nullptr}, {},
        {"L1", "R1", "L2", "R2"}, {"L3", "R3"}, "SHARE", "OPTIONS"};

    const SetStyle *setStyle(const std::string &set)
    {
        if (set == "xbox")
            return &kSetXbox;
        if (set == "steam")
            return &kSetSteam;
        if (set == "switch")
            return &kSetSwitch;
        if (set == "dualsense")
            return &kSetDualsense;
        if (set == "dualshock")
            return &kSetDualshock;
        return nullptr;
    }

    const char *setName(const SetStyle &style)
    {
        for (const char *name : {"xbox", "steam", "switch", "dualsense", "dualshock"})
            if (setStyle(name) == &style)
                return name;
        return "";
    }

    // The pack's PlayStation symbol colours (sampled from the Color SVGs):
    // cross blue, circle red, square pink, triangle teal.
    const Color kPsSymbolColor[4] = {{118, 126, 225, 255}, {247, 95, 102, 255}, {246, 157, 200, 255}, {107, 228, 223, 255}};
    const Color kDiscDark = {28, 28, 32, 255};
    const Color kPillFill = {32, 38, 46, 255};
    const Color kPillRim = {138, 148, 166, 255};
    const Color kLabelLight = {232, 236, 242, 255};
    const Color kArrowColor = {245, 245, 245, 255};

    // ------------------------------------------------------------- utilities
    const Font &promptFont()
    {
        static const Font s_font = []()
        {
            static const char *kPaths[] = {
                "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf",
                "/usr/share/fonts/dejavu/DejaVuSans-Bold.ttf",
                "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
                "/usr/share/fonts/TTF/DejaVuSans.ttf",
                "C:/Windows/Fonts/segoeuib.ttf",
                "C:/Windows/Fonts/arialbd.ttf",
                "C:/Windows/Fonts/segoeui.ttf",
            };
            Font none{};
            if (!IsWindowReady())
                return none; // raylib not initialised yet
            // The default set is ASCII only; the d-pad keycaps want arrows.
            int codepoints[99];
            int count = 0;
            for (int c = 32; c <= 126; ++c)
                codepoints[count++] = c;
            for (int c = 0x2190; c <= 0x2193; ++c)
                codepoints[count++] = c;
            for (const char *path : kPaths)
                if (FileExists(path))
                {
                    Font font = LoadFontEx(path, promptArtSize(), codepoints, count);
                    if (font.texture.id != 0)
                        return font;
                }
            return none;
        }();
        return s_font;
    }

    // A rounded rectangle with smooth edges: each pixel is covered by its
    // distance to the outline.
    void roundedRect(Image *img, Rectangle rec, float radius, Color color)
    {
        uint8_t *data = static_cast<uint8_t *>(img->data); // GenImageColor: RGBA
        const float hw = rec.width * 0.5f, hh = rec.height * 0.5f;
        const float cx = rec.x + hw, cy = rec.y + hh;
        radius = std::min({radius, hw, hh});
        const int x0 = std::max(0, static_cast<int>(rec.x) - 1), x1 = std::min(img->width, static_cast<int>(rec.x + rec.width) + 2);
        const int y0 = std::max(0, static_cast<int>(rec.y) - 1), y1 = std::min(img->height, static_cast<int>(rec.y + rec.height) + 2);
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x)
            {
                const float dx = std::abs(x + 0.5f - cx) - (hw - radius), dy = std::abs(y + 0.5f - cy) - (hh - radius);
                const float outside = std::hypot(std::max(dx, 0.0f), std::max(dy, 0.0f)) + std::min(std::max(dx, dy), 0.0f) - radius;
                const float cover = std::clamp(0.5f - outside, 0.0f, 1.0f) * color.a / 255.0f;
                if (cover <= 0.0f)
                    continue;
                uint8_t *p = data + (static_cast<size_t>(y) * img->width + x) * 4u;
                const float under = p[3] / 255.0f * (1.0f - cover), alpha = cover + under;
                const uint8_t over[3] = {color.r, color.g, color.b};
                for (int c = 0; c < 3; ++c)
                    p[c] = static_cast<uint8_t>((over[c] * cover + p[c] * under) / alpha + 0.5f);
                p[3] = static_cast<uint8_t>(alpha * 255.0f + 0.5f);
            }
    }

    // From four times the size, for the shapes drawn without smooth edges.
    void shrinkByFour(Image *img)
    {
        const std::vector<uint8_t> half = halved(static_cast<const uint8_t *>(img->data), img->width, img->height);
        const std::vector<uint8_t> quarter = halved(half.data(), img->width / 2, img->height / 2);
        Image small = GenImageColor(img->width / 4, img->height / 4, BLANK);
        std::memcpy(small.data, quarter.data(), quarter.size());
        UnloadImage(*img);
        *img = small;
    }

    void drawCenteredText(Image *img, const Font &font, const char *text, float fontSize, int cx, int cy, float maxWidth,
                          Color color)
    {
        if (font.texture.id == 0 || text == nullptr || *text == 0)
            return;
        float fs = fontSize;
        Vector2 m = MeasureTextEx(font, text, fs, 0);
        if (m.x > maxWidth && m.x > 0.0f)
        {
            fs *= maxWidth / m.x;
            m = MeasureTextEx(font, text, fs, 0);
        }
        ImageDrawTextEx(img, font, text, (Vector2){cx - m.x / 2, cy - m.y / 2}, fs, 0, color);
    }

    Image makeDiscRaw(int big, Color fill, Color ring)
    {
        Image img = GenImageColor(big, big, BLANK);
        const float c = big * 0.5f;
        const float r = big * 0.47f;
        if (ring.a != 0)
            ImageDrawCircleV(&img, (Vector2){c, c}, r, ring);
        ImageDrawCircleV(&img, (Vector2){c, c}, ring.a != 0 ? r - std::max(2.0f, big / 12.0f) : r, fill);
        return img;
    }

    Image makeLabelDisc(const SetStyle &style, const char *label, Color color, int size, const Font &font)
    {
        const int big = size * 4;
        Image img = makeDiscRaw(big, kDiscDark, style.ring);
        drawCenteredText(&img, font, label, big * 0.5f, big / 2, big / 2, big * 0.6f, color);
        shrinkByFour(&img);
        return img;
    }

    // The pictures made so far: drawing one takes milliseconds, and the player
    // getting in and out of cars asks for the same ones again. The caller owns
    // the copy.
    template <typename Make>
    Image remembered(const std::string &name, int size, Make make)
    {
        static std::map<std::string, Image> s_images;
        const std::string key = name + "|" + std::to_string(size);
        auto it = s_images.find(key);
        if (it == s_images.end())
        {
            if (s_images.size() >= 128u) // many key bindings tried out
            {
                for (auto &[_, image] : s_images)
                    UnloadImage(image);
                s_images.clear();
            }
            it = s_images.emplace(key, make()).first;
        }
        return ImageCopy(it->second);
    }

    // prompts/<set>/<file> as it is, `size` pixels square. No data = no such file.
    Image loadPicture(const std::string &set, const std::string &file, int size)
    {
        const fs::path path = fs::path(ps2PromptsDirectory()) / set / file;
        std::error_code ec;
        if (!fs::exists(path, ec))
            return {};
        Image img = LoadImage(path.string().c_str());
        if (img.data == nullptr)
            return {};
        ImageFormat(&img, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
        if (img.width != size || img.height != size)
            ImageResize(&img, size, size);
        return img;
    }

    Image drawKeycap(const std::string &label, int size, const Font &font)
    {
        // A mouse with the button lit says more than its initials.
        static const std::pair<const char *, const char *> kMouse[] = {
            {"LMB", "left"}, {"RMB", "right"}, {"MMB", "middle"}, {"MOUSE WHEEL", "wheel"}};
        for (const auto &[name, button] : kMouse)
            if (label == name)
                if (Image mouse = loadPicture("keyboard", "button_mouse_" + std::string(button) + ".png", size); mouse.data != nullptr)
                    return mouse;
        Image img = GenImageColor(size, size, BLANK);
        const float pad = static_cast<float>(std::max(2, size / 16));
        const float rim = static_cast<float>(std::max(2, size / 16));
        // Two-word labels ("MOUSE WHEEL") stack so each line stays legible.
        std::string line1 = label;
        std::string line2;
        const size_t space = label.find(' ');
        if (space != std::string::npos && label.size() > 6)
        {
            line1 = label.substr(0, space);
            line2 = label.substr(space + 1);
        }
        // Long labels ("ENTER", "BKSP", "RMB") read better on a wide key, like
        // a real Enter / Backspace key: the key uses the full tile width and
        // the label gets the key's full height instead of a square's.
        const bool wide = line2.empty() && line1.size() >= 3;
        const float keyH = wide ? size * 0.58f : static_cast<float>(size) - 2 * pad - 1;
        const float keyY = (size - keyH) * 0.5f;
        const Rectangle rec = {pad, keyY, static_cast<float>(size) - 2 * pad - 1, keyH};
        roundedRect(&img, rec, wide ? keyH * 0.3f : rec.width * 0.22f, kPillRim);
        const Rectangle inner = {rec.x + rim, rec.y + rim, rec.width - 2 * rim, rec.height - 2 * rim};
        roundedRect(&img, inner, wide ? inner.height * 0.3f : inner.width * 0.2f, kPillFill);
        if (!line2.empty())
        {
            float fs = inner.height * 0.5f;
            for (const std::string &line : {line1, line2})
            {
                const Vector2 m = MeasureTextEx(font, line.c_str(), fs, 0);
                if (m.x > inner.width * 0.9f && m.x > 0.0f)
                    fs *= inner.width * 0.9f / m.x;
            }
            drawCenteredText(&img, font, line1.c_str(), fs, size / 2, static_cast<int>(size * 0.5f - fs * 0.55f),
                             inner.width * 0.9f, kLabelLight);
            drawCenteredText(&img, font, line2.c_str(), fs, size / 2, static_cast<int>(size * 0.5f + fs * 0.55f),
                             inner.width * 0.9f, kLabelLight);
        }
        else
        {
            drawCenteredText(&img, font, line1.c_str(), wide ? inner.height * 1.2f : size * 0.5f, size / 2, size / 2,
                             inner.width * (wide ? 0.96f : 0.8f), kLabelLight);
        }
        return img;
    }

    Image makeKeycap(const std::string &label, int size, const Font &font)
    {
        return remembered("key " + label, size, [&] { return drawKeycap(label, size, font); });
    }

    // fill: the fraction of the canvas height the pill occupies. The flat
    // 0.44 band is the shoulder-button look for the map icons; the font-atlas
    // cells pass a taller fill so the label stays readable in the tutorials.
    Image makePill(const char *label, int size, const Font &font, float fill = 0.44f)
    {
        Image img = GenImageColor(size, size, BLANK);
        const float pad = static_cast<float>(std::max(2, size / 16));
        const float rim = static_cast<float>(std::max(2, size / 16));
        const float top = size * (1.0f - fill) * 0.5f;
        const float bot = size - top - 1;
        const Rectangle rec = {pad, top, size - 2 * pad - 1, bot - top};
        roundedRect(&img, rec, (bot - top) * 0.5f, kPillRim);
        const Rectangle inner = {rec.x + rim, rec.y + rim, rec.width - 2 * rim, rec.height - 2 * rim};
        roundedRect(&img, inner, inner.height * 0.45f, kPillFill);
        drawCenteredText(&img, font, label, (bot - top) * 0.62f, size / 2, size / 2, inner.width * 0.72f, kLabelLight);
        return img;
    }

    Image makeArrow(int host, int size)
    {
        const int big = size * 4;
        Image img = GenImageColor(big, big, BLANK);
        const float c = big * 0.5f;
        const float head = big * 0.30f; // half-size of the arrow head
        const float stem = big * 0.09f;
        const float len = big * 0.34f;
        switch (host)
        {
        case PadUp:
            ImageDrawTriangle(&img, (Vector2){c, c - len}, (Vector2){c - head, c - len + head},
                              (Vector2){c + head, c - len + head}, kArrowColor);
            ImageDrawRectangleRec(&img, (Rectangle){c - stem / 2, c - len + head, stem, len + head}, kArrowColor);
            break;
        case PadDown:
            ImageDrawTriangle(&img, (Vector2){c, c + len}, (Vector2){c - head, c + len - head},
                              (Vector2){c + head, c + len - head}, kArrowColor);
            ImageDrawRectangleRec(&img, (Rectangle){c - stem / 2, c - len, stem, len + head}, kArrowColor);
            break;
        case PadLeft:
            ImageDrawTriangle(&img, (Vector2){c - len, c}, (Vector2){c - len + head, c - head},
                              (Vector2){c - len + head, c + head}, kArrowColor);
            ImageDrawRectangleRec(&img, (Rectangle){c - len + head, c - stem / 2, len + head, stem}, kArrowColor);
            break;
        default:
            ImageDrawTriangle(&img, (Vector2){c + len, c}, (Vector2){c + len - head, c - head},
                              (Vector2){c + len - head, c + head}, kArrowColor);
            ImageDrawRectangleRec(&img, (Rectangle){c - len, c - stem / 2, len + head, stem}, kArrowColor);
            break;
        }
        shrinkByFour(&img);
        return img;
    }

    Image makePsSymbolDisc(const SetStyle &style, int symbol, int size)
    {
        const int big = size * 4;
        const Color fill = style.whiteStyle ? Color{255, 255, 255, 255} : Color{51, 51, 51, 255};
        const Color sym = style.whiteStyle ? Color{128, 128, 128, 255} : kPsSymbolColor[symbol];
        Image img = makeDiscRaw(big, fill, {0, 0, 0, 0});
        const float c = big * 0.5f;
        const float t = big * 0.11f; // symbol stroke
        const float r = big * 0.27f; // symbol extent
        switch (symbol)
        {
        case 0: // cross
        {
            const float d = r * 0.78f;
            ImageDrawLineEx(&img, (Vector2){c - d, c - d}, (Vector2){c + d, c + d}, static_cast<int>(t), sym);
            ImageDrawLineEx(&img, (Vector2){c - d, c + d}, (Vector2){c + d, c - d}, static_cast<int>(t), sym);
            break;
        }
        case 1: // circle
            ImageDrawCircleV(&img, (Vector2){c, c}, r, sym);
            ImageDrawCircleV(&img, (Vector2){c, c}, r - t, fill);
            break;
        case 2: // square
        {
            const float s = r * 1.8f;
            ImageDrawRectangleRec(&img, (Rectangle){c - s / 2, c - s / 2, s, s}, sym);
            ImageDrawRectangleRec(&img, (Rectangle){c - s / 2 + t, c - s / 2 + t, s - 2 * t, s - 2 * t}, fill);
            break;
        }
        default: // triangle
        {
            const Vector2 a = {c, c - r * 1.15f}, b = {c - r, c + r * 0.85f}, d = {c + r, c + r * 0.85f};
            ImageDrawTriangle(&img, a, b, d, sym);
            const Vector2 g = {(a.x + b.x + d.x) / 3, (a.y + b.y + d.y) / 3};
            const float f = std::min(0.6f, t / (r * 0.7f));
            auto toward = [&](Vector2 p)
            { return Vector2{p.x + (g.x - p.x) * f, p.y + (g.y - p.y) * f}; };
            ImageDrawTriangle(&img, toward(a), toward(b), toward(d), fill);
            break;
        }
        }
        shrinkByFour(&img);
        return img;
    }

    // prompts/<set>/button_<name>.png, by the host button (tools/prompt_art; a
    // player can put others there). No data = no such file.
    Image loadHostGlyph(const SetStyle &style, int host, int size)
    {
        static const char *const kNames[] = {"a", "b", "x", "y", "lb", "rb", "lt", "rt", "ls", "rs",
                                             "back", "start", "up", "down", "left", "right",
                                             "stick_l", "stick_r", "stick_l_sides", "stick_l_updown", "stick_r_up", "stick_r_down"};
        static_assert(PadA == 0 && PadLB == 4 && PadLT == 6 && PadLS == 8 && PadBack == 10 && PadUp == 12 &&
                      PadDown == 13 && PadLeft == 14 && PadRight == 15 && kPs2StickLeft == kHostButtonCount);
        if (host < 0 || host >= kPs2StickPicturesEnd)
            return {};
        return loadPicture(setName(style), "button_" + std::string(kNames[host]) + ".png", size);
    }

    Image drawHostGlyph(const SetStyle &style, int host, int size, const Font &font, float pillFill = 0.44f)
    {
        if (Image file = loadHostGlyph(style, host, size); file.data != nullptr)
            return file;
        switch (host)
        {
        case PadA:
        case PadB:
        case PadX:
        case PadY:
        {
            const int i = host - PadA;
            if (style.psSymbols)
                return makePsSymbolDisc(style, i, size);
            return makeLabelDisc(style, style.face[i], style.faceColor[i], size, font);
        }
        case PadLB:
        case PadRB:
        case PadLT:
        case PadRT:
            return makePill(style.shoulder[host - PadLB], size, font, pillFill);
        case PadBack:
            return makePill(style.back, size, font, pillFill);
        case PadStart:
            return makePill(style.start, size, font, pillFill);
        case PadLS:
        case PadRS:
            return makeLabelDisc(style, style.stick[host - PadLS], {245, 245, 245, 255}, size, font);
        case kPs2StickLeft:
        case kPs2StickRight:
        case kPs2StickLeftSides:
        case kPs2StickLeftUpDown:
        case kPs2StickRightUp:
        case kPs2StickRightDown:
            return makeLabelDisc(style, host == kPs2StickRight || host >= kPs2StickRightUp ? "R" : "L", {245, 245, 245, 255}, size, font);
        default: // host D-pad directions
            return makeArrow(host, size);
        }
    }

    Image makeHostGlyph(const SetStyle &style, int host, int size, const Font &font, float pillFill = 0.44f)
    {
        const std::string name = std::string(setName(style)) + " " + std::to_string(host) + (pillFill > 0.5f ? " cell" : "");
        return remembered(name, size, [&] { return drawHostGlyph(style, host, size, font, pillFill); });
    }

    std::string bindingLabel(int action)
    {
        const auto &keys = ps2HostSettings().keys[action];
        const int binding = keys[0] != kNone ? keys[0] : keys[1];
        switch (binding)
        {
        case KEY_UP: return "\u2191"; // the d-pad keycaps use arrows, like the
        case KEY_DOWN: return "\u2193"; // shipped art (promptBindingName spells
        case KEY_LEFT: return "\u2190"; // them out for menu text instead)
        case KEY_RIGHT: return "\u2192";
        default: break;
        }
        std::string s = promptBindingName(binding);
        return s.empty() ? std::string("?") : s;
    }

    // 0..255 authored alpha -> the GS scale the replacement pipeline uses.
    void toGsAlpha(Image &img)
    {
        if (img.format != PIXELFORMAT_UNCOMPRESSED_R8G8B8A8)
            ImageFormat(&img, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
        unsigned char *p = static_cast<unsigned char *>(img.data);
        for (int i = 0; i < img.width * img.height; ++i, p += 4)
            p[3] = static_cast<unsigned char>((p[3] * 128 + 127) / 255);
    }

    void mix(uint64_t &h, int v)
    {
        h ^= static_cast<uint64_t>(static_cast<uint32_t>(v));
        h *= 1099511628211ull;
    }

    // The effective content signature: only changes when the drawn art would
    // change (Classic layouts hash the same in both pad contexts, so riding a
    // bike does not rewrite anything).
    uint64_t effectiveSignature(const std::string &set)
    {
        uint64_t h = 1469598103934665603ull;
        for (char c : set)
            mix(h, c);
        mix(h, static_cast<uint64_t>(promptArtSize())); // a size change must rewrite the art
        const Ps2PromptArtTables &tables = promptTables();
        if (set == "keyboard")
        {
            auto mixKeys = [&h](int ps2Button)
            {
                const int action = keyboardActionFor(ps2Button);
                for (int k = 0; k < 2; ++k)
                    mix(h, action != kNone ? ps2HostSettings().keys[action][k] : kNone);
            };
            mix(h, currentContext() == Menus); // the mouse prompts below
            for (size_t i = 0; i < tables.textureCount; ++i)
                mixKeys(tables.textures[i].ps2Button);
            for (size_t i = 0; i < tables.sheetCount; ++i)
                for (size_t c = 0; c < tables.sheets[i].cellCount; ++c)
                    mixKeys(tables.sheets[i].cells[c].ps2Button);
            for (const int action : helpCells(set))
                mix(h, firstBinding(action));
            return h;
        }
        const int context = artContextValue();
        for (size_t i = 0; i < tables.textureCount; ++i)
            mix(h, hostButtonForPs2(tables.textures[i].ps2Button, context));
        for (size_t i = 0; i < tables.sheetCount; ++i)
            for (size_t c = 0; c < tables.sheets[i].cellCount; ++c)
                mix(h, hostButtonForPs2(tables.sheets[i].cells[c].ps2Button, context));
        for (const int host : helpCells(set))
            mix(h, host);
        return h;
    }
} // namespace

void ps2PromptArtSetTables(const Ps2PromptArtTables *tables)
{
    g_tables.store(tables, std::memory_order_release);
}

void ps2PromptArtSetContext(int context)
{
    g_artContext.store(context, std::memory_order_relaxed);
}

std::vector<unsigned char> ps2PromptArtPreview(const std::string &set, int buttonOrAction, int size)
{
    std::vector<unsigned char> rgba;
    const SetStyle *style = setStyle(set);
    Image img{};
    if (set == "keyboard")
        img = makeKeycap(bindingLabel(buttonOrAction), size, promptFont());
    else if (style != nullptr)
        img = makeHostGlyph(*style, buttonOrAction, size, promptFont(), 0.62f);
    if (img.data == nullptr)
        return rgba;
    ImageFormat(&img, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
    const unsigned char *p = static_cast<const unsigned char *>(img.data);
    rgba.assign(p, p + static_cast<size_t>(img.width) * img.height * 4u);
    UnloadImage(img);
    return rgba;
}

std::string ps2PromptArtDirectory()
{
    return (ps2ConfigDirectory() / "prompts_rt").string();
}

int ps2PromptHelpSlot(const std::string &set, int wanted)
{
    const bool keyboard = set == "keyboard";
    if (wanted < 0 || set.empty() || g_helpCellsDrawn.load(std::memory_order_acquire) != (keyboard ? 1 : 2) ||
        (keyboard && wanted >= kActionCount))
        return -1;
    const std::string label = keyboard ? promptBindingName(firstBinding(wanted)) : std::string();
    const std::lock_guard lock(g_drawnMutex);
    for (size_t i = 0; i < g_drawnCells.size(); ++i)
        if (keyboard ? !label.empty() && g_drawnLabels[i] == label : g_drawnCells[i] == wanted)
            return static_cast<int>(i);
    return -1;
}

int ps2PromptHelpDrawn()
{
    return g_helpCellsDrawn.load(std::memory_order_acquire) + 4 * g_drawnChanges.load(std::memory_order_acquire);
}

const Ps2PromptSheetCell *ps2PromptHelpCells(size_t &count)
{
    const Ps2PromptArtTables &tables = promptTables();
    count = tables.sheetCount > 0 ? helpKeyCellCount() : 0;
    return count > 0 ? tables.sheets[0].keyCells : nullptr;
}

namespace
{
    // The font a sheet's pictures are drawn into, as RGBA and at least 1024
    // wide (the game's is 256 x 256): the one of a texture pack, the shipped
    // one, or the game's own, captured. Kept until the file changes.
    const Image &sheetBase(const char *fileName, const std::string &set)
    {
        struct Base
        {
            std::string path;
            uint64_t stamp = 0;
            Image image{};
        };
        static std::map<std::string, Base> s_bases;
        std::error_code ec;
        const std::string pack = ps2ModsTextureFile(fileName);
        const fs::path shipped = fs::path(ps2PromptsDirectory()) / set / fileName;
        const fs::path captured = fs::path(ps2PromptArtDirectory()) / "_base" / fileName;
        const std::string own = (fs::exists(shipped, ec) ? shipped : captured).string();
        Base &base = s_bases[fileName];
        for (const std::string &path : {pack, own})
        {
            if (path.empty() || !fs::exists(path, ec))
                continue; // not captured yet
            const uint64_t stamp = gsrepl::stampForFile(path);
            if (base.image.data != nullptr && base.path == path && base.stamp == stamp)
                return base.image;
            gsrepl::Image file;
            std::string error;
            std::vector<uint8_t> rgba;
            uint32_t w = 0, h = 0;
            const bool loaded = gsrepl::loadImage(path, file, error) && gsrepl::decodeRgba(file, rgba, w, h);
            if (!loaded || w != h || w < 256u || w % 256u != 0u)
            {
                std::cerr << "[prompts] cannot draw into " << path << (error.empty() ? "" : ": " + error) << std::endl;
                continue;
            }
            Image image = GenImageColor(static_cast<int>(w), static_cast<int>(h), BLANK);
            std::memcpy(image.data, rgba.data(), rgba.size());
            if (w < 1024u)
                ImageResize(&image, 1024, 1024);
            if (base.image.data != nullptr)
                UnloadImage(base.image);
            base = {path, stamp, image};
            return base.image;
        }
        static const Image s_none{};
        return s_none;
    }
} // namespace

bool ps2PromptArtRefreshIfNeeded()
{
    const std::string set = ps2CurrentPromptSet();
    if (set.empty() || g_helpCellsDrawn.load(std::memory_order_relaxed) != (set == "keyboard" ? 1 : 2))
        g_helpCellsDrawn.store(0, std::memory_order_release);
    if (set.empty())
        return false; // Original: nothing to do
    const Font &font = promptFont();
    if (font.texture.id == 0)
        return false; // no usable font: the shipped art stays in use
    const bool keyboard = set == "keyboard";
    const SetStyle *style = keyboard ? nullptr : setStyle(set);
    if (!keyboard && style == nullptr)
        return false;

    static uint64_t s_appliedSig = 0;
    static std::string s_appliedSet;
    static int s_appliedContext = -1;
    static uint64_t s_pendingSig = 0;
    static std::string s_pendingSet;
    static int s_pendingFrames = 0;

    const int context = artContextValue();
    uint64_t sig = effectiveSignature(set);
    // The HUD tutorial sheet is drawn over the game's own font texture, captured
    // from the running game (it comes from the disc, so it cannot ship with the
    // source). Until the capture lands the sheet is skipped; when it does, the
    // art is written again.
    const Ps2PromptArtTables &tablesForSheets = promptTables();
    static bool s_sheetBaseSeen = false;
    {
        std::error_code ec;
        bool haveBase = true;
        static bool s_requested = false;
        for (size_t i = 0; i < tablesForSheets.sheetCount; ++i)
        {
            const char *sheetName = tablesForSheets.sheets[i].fileName;
            const fs::path captured = fs::path(ps2PromptArtDirectory()) / "_base" / sheetName;
            if (fs::exists(fs::path(ps2PromptsDirectory()) / set / sheetName, ec) || fs::exists(captured, ec))
                continue;
            haveBase = false;
            if (!s_requested)
                gsTextureCaptureRequest(sheetName, captured.string());
        }
        if (!haveBase && !s_requested)
            s_requested = true;
        if (haveBase && !s_sheetBaseSeen)
        {
            s_sheetBaseSeen = true;
            s_appliedSig = 0; // write the art again, now with the sheet
        }
        sig ^= s_sheetBaseSeen ? 0x5EE7ull : 0u;
        for (size_t i = 0; i < tablesForSheets.sheetCount; ++i) // a texture pack switched on or off
            sig = sig * 31u ^ std::hash<std::string>{}(ps2ModsTextureFile(tablesForSheets.sheets[i].fileName));
    }
    if (sig == s_appliedSig && set == s_appliedSet)
    {
        s_pendingFrames = 0;
        return false;
    }
    // Debounce: bindings and the pad context can settle a moment after a
    // change (settings UI, vehicle entry); rewrite once the state is stable.
    // The menu context is a deliberate, stable change (the pause flag), so
    // entering or leaving the game's menus rewrites on the very first frame
    // that sees it - otherwise the map shows the gameplay keys for a moment.
    const int debounce = (context == ps2controls::Menus || s_appliedContext == ps2controls::Menus) ? 1 : 45;
    if (sig != s_pendingSig || set != s_pendingSet)
    {
        s_pendingSig = sig;
        s_pendingSet = set;
        s_pendingFrames = 0;
    }
    if (++s_pendingFrames < debounce)
        return false;

    const auto started = std::chrono::steady_clock::now();
    std::error_code ec;
    const fs::path outDir = fs::path(ps2PromptArtDirectory()) / set;
    fs::create_directories(outDir, ec);
    std::set<fs::path> written;

    auto glyphFor = [&](int ps2Button, int size, bool cell = false) -> Image
    {
        if (keyboard)
        {
            // The map zoom is the mouse wheel for the keyboard set: one prompt
            // on the first icon, nothing on the second (the pair collapses).
            const bool inMenus = ps2controls::currentContext() == ps2controls::Menus;
            if (ps2Button == 10 && inMenus)
                return makeKeycap("MOUSE WHEEL", size, font);
            if (ps2Button == 11 && inMenus)
                return GenImageColor(size, size, BLANK);
            // The map target: the mouse's left button (Space works too).
            if (ps2Button == 15 && ps2controls::currentContext() == ps2controls::Menus)
                return makeKeycap("LMB", size, font);
            return makeKeycap(bindingLabel(keyboardActionFor(ps2Button)), size, font);
        }
        const int host = hostButtonForPs2(ps2Button, context);
        if (host == kNone)
        {
            Image none{};
            return none; // keep the shipped art for this button
        }
        // The font-atlas cells are drawn small in the HUD tutorials, so a pill
        // that lands there (a shoulder bound to a face button) fills the cell
        // instead of keeping the flat map-icon band.
        return makeHostGlyph(*style, host, size, font, cell ? 0.8f : 0.44f);
    };

    const Ps2PromptArtTables &tables = promptTables();
    for (size_t i = 0; i < tables.textureCount; ++i)
    {
        const TextureArt &t = tables.textures[i];
        Image img = glyphFor(t.ps2Button, promptArtSize());
        if (img.data == nullptr)
            continue;
        toGsAlpha(img);
        if (exportAtomically(img, outDir / artFileName(t.fileName)))
            written.insert(artFileName(t.fileName));
        UnloadImage(img);
    }

    const std::vector<int> help = helpCells(set);
    std::vector<std::string> helpLabels;
    for (const int cell : help)
        helpLabels.push_back(keyboard ? promptBindingName(firstBinding(cell)) : std::string());
    // The game's letters may be narrower than their cells (cellWidth): a button
    // is made that much lower to stay round. The low shoulder bars are made
    // taller instead, to stay readable; the triggers keep the cell's height.
    const auto shapeForCell = [&](Image cap, int host)
    {
        if (tables.cellWidth >= 1.0f || cap.data == nullptr || host == PadLT || host == PadRT)
            return cap;
        const bool bar = host == PadLB || host == PadRB;
        const int w = cap.width, h = cap.height, scaled = static_cast<int>(std::lround(h * (bar ? 1.3f : tables.cellWidth)));
        ImageResize(&cap, w, scaled);
        ImageResizeCanvas(&cap, w, h, 0, (h - scaled) / 2, BLANK);
        return cap;
    };
    size_t sheetsWritten = 0;
    for (size_t s = 0; s < tables.sheetCount; ++s)
    {
        const SheetArt &sheetArt = tables.sheets[s];
        // Copied: the font itself changes only with the mods.
        Image sheet = ImageCopy(sheetBase(sheetArt.fileName, set));
        if (sheet.data == nullptr)
            continue;
        const int scale = sheet.width / 256;
        const auto drawCell = [&](const SheetCell &at, Image cap)
        {
            const SheetCell cell{at.x * scale, at.y * scale, at.w * scale, at.h * scale, at.ps2Button};
            ImageDrawRectangleRec(&sheet, {(float)cell.x, (float)cell.y, (float)cell.w, (float)cell.h}, BLANK);
            ImageResize(&cap, cell.w, cell.h);
            toGsAlpha(cap);
            ImageDraw(&sheet, cap, {0, 0, (float)cap.width, (float)cap.height},
                      {(float)cell.x, (float)cell.y, (float)cell.w, (float)cell.h}, WHITE);
            UnloadImage(cap);
        };
        for (size_t c = 0; c < sheetArt.cellCount; ++c)
        {
            Image cap = glyphFor(sheetArt.cells[c].ps2Button, std::max(40, sheetArt.cells[c].h * scale), true);
            if (cap.data != nullptr) // else leave the cell as shipped
                drawCell(sheetArt.cells[c],
                         keyboard ? cap : shapeForCell(cap, hostButtonForPs2(sheetArt.cells[c].ps2Button, context)));
        }
        for (size_t c = 0; c < help.size() && c < sheetArt.keyCellCount; ++c)
        {
            const int size = std::max(40, sheetArt.keyCells[c].h * scale);
            drawCell(sheetArt.keyCells[c], keyboard ? makeKeycap(bindingLabel(help[c]), size, font)
                                                    : shapeForCell(makeHostGlyph(*style, help[c], size, font, 0.8f), help[c]));
        }
        if (exportAtomically(sheet, outDir / artFileName(sheetArt.fileName)))
        {
            written.insert(artFileName(sheetArt.fileName));
            ++sheetsWritten;
        }
        UnloadImage(sheet);
    }
    {
        const std::lock_guard lock(g_drawnMutex);
        if (help != g_drawnCells || helpLabels != g_drawnLabels)
            g_drawnChanges.fetch_add(1, std::memory_order_acq_rel);
        g_drawnCells = help;
        g_drawnLabels = helpLabels;
    }
    g_helpCellsDrawn.store(sheetsWritten == 0 || sheetsWritten != tables.sheetCount ? 0 : keyboard ? 1 : 2,
                           std::memory_order_release);
    // The folder is authoritative: remove the others so dropped mappings fall
    // back to the shipped art instead of an outdated override. Last, so the
    // renderer never looks for one that is about to be written again.
    std::vector<fs::path> stale;
    for (const fs::directory_entry &entry : fs::directory_iterator(outDir, ec))
        if (entry.is_regular_file(ec) && (entry.path().extension() == ".png" || entry.path().extension() == ".dds") &&
            !written.contains(entry.path().filename()))
            stale.push_back(entry.path());
    for (const fs::path &path : stale)
        fs::remove(path, ec);

    s_appliedSig = sig;
    s_appliedSet = set;
    s_appliedContext = context;
    s_pendingFrames = 0;
    if (std::getenv("PS2X_PROMPT_TRACE") != nullptr)
        std::cerr << "[prompts] runtime art written for " << set << " (" << outDir.string() << ") in "
                  << std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count() << " ms" << std::endl;
    return true;
}
