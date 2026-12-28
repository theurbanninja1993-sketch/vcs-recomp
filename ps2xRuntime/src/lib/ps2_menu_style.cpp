// The settings menu's look; see ps2_menu_style.h.
#include "runtime/ps2_menu_style.h"

#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
#include "imgui_internal.h"
#include "raylib.h"
#include "ps2_runtime.h"
#include "runtime/ps2_host_settings.h"
#include "runtime/ps2_platform.h"

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "ps2_menu_fonts.inc"

namespace ps2_vag
{
    bool decode(const uint8_t *data, uint32_t sizeBytes, std::vector<int16_t> &outPcm, uint32_t &outSampleRate);
}

namespace ps2menu
{
    namespace
    {
        struct Theme
        {
            std::string name;
            std::string title = "Settings";
            std::string ribbon = "PC port";
            ImU32 accent = IM_COL32(230, 160, 40, 255), accentText = IM_COL32(255, 255, 255, 255);
            ImU32 text = IM_COL32(233, 238, 242, 255), textDim = IM_COL32(169, 180, 190, 255);
            ImU32 listText = IM_COL32(255, 255, 255, 255), tab = IM_COL32(44, 53, 63, 238);
            ImU32 rowA = IM_COL32(43, 52, 62, 224), rowB = IM_COL32(57, 67, 78, 224), rowHot = IM_COL32(120, 90, 40, 240);
            ImU32 help = IM_COL32(22, 27, 32, 216), popup = IM_COL32(36, 44, 53, 255);
            std::map<std::string, std::string> sounds; // open, move, select, back: see loadSounds
            ImU32 ribbonColour = IM_COL32(201, 164, 92, 255), ribbonText = IM_COL32(27, 20, 8, 255);
        } g_theme;

        struct Art
        {
            bool tried = false;
            Texture2D background{}, character{}, logo{};
        } g_art;
        bool g_reload = false, g_themeRead = false;

        struct Sounds
        {
            bool tried = false;
            ::Sound loaded[4]{}; // by Cue
            ::Sound unlock{};    // the achievement pop-ups'
            std::filesystem::path unlockFile;
            std::filesystem::file_time_type unlockTime{};
        } g_sounds;
        int g_cue = -1;       // the sound this frame asks for; one a frame, the last in Cue's order wins
        ImGuiID g_hovered = 0; // the entry, row or button under the mouse

        ImFont *g_text = nullptr, *g_heading = nullptr;
        float g_unit = 1.0f, g_w = 1280.0f, g_h = 720.0f;
        int g_row = 0;          // stripes
        bool g_lastLit = false; // the row drawn last is pointed at
        std::string g_help;
        bool g_wantRows = false, g_wantList = false;
        bool g_byKeys = false; // ...and shows its cursor at once: chosen with the pad or the keyboard
        bool g_rowsFocused = false, g_rowsShown = false;
        int g_listFocus = 0;

        ImU32 parseColour(const std::string &text, ImU32 fallback)
        {
            if (text.size() != 6 && text.size() != 8)
                return fallback;
            char *end = nullptr;
            const unsigned long v = std::strtoul(text.c_str(), &end, 16);
            if (end == nullptr || *end != '\0')
                return fallback;
            const unsigned long rgba = text.size() == 6 ? (v << 8) | 0xFFu : v;
            return IM_COL32((rgba >> 24) & 0xFF, (rgba >> 16) & 0xFF, (rgba >> 8) & 0xFF, rgba & 0xFF);
        }

        std::filesystem::path ownFolder() // config/menu/<game>
        {
            return ps2ConfigDirectory() / "menu" / (g_theme.name.empty() ? "game" : g_theme.name);
        }

        std::filesystem::path shippedFolder()
        {
            const char *dev = std::getenv("PS2X_MENU_ART"); // development: a folder like games/lcs/menu
            return dev ? std::filesystem::path(dev) : ps2ExecutableDirectory() / "menu";
        }

        void loadTheme()
        {
            if (std::exchange(g_themeRead, true))
                return;
            namespace fs = std::filesystem;
            const fs::path shipped = shippedFolder();
            if (std::ifstream in(shipped / "theme.txt"); in)
            {
                const std::map<std::string, ImU32 *> colours = {
                    {"accent", &g_theme.accent}, {"accent_text", &g_theme.accentText}, {"text", &g_theme.text},
                    {"text_dim", &g_theme.textDim}, {"list_text", &g_theme.listText}, {"tab", &g_theme.tab},
                    {"row_a", &g_theme.rowA}, {"row_b", &g_theme.rowB}, {"row_hot", &g_theme.rowHot},
                    {"help", &g_theme.help}, {"popup", &g_theme.popup}, {"ribbon", &g_theme.ribbonColour},
                    {"ribbon_text", &g_theme.ribbonText}};
                std::string line;
                while (std::getline(in, line))
                {
                    while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
                        line.pop_back();
                    const size_t eq = line.find('=');
                    if (line.empty() || line[0] == '#' || eq == std::string::npos)
                        continue;
                    const std::string key = line.substr(0, eq), value = line.substr(eq + 1);
                    if (key == "name")
                        g_theme.name = value;
                    else if (key == "title")
                        g_theme.title = value;
                    else if (key == "ribbon_name")
                        g_theme.ribbon = value;
                    else if (key.rfind("sound_", 0) == 0)
                        g_theme.sounds[key.substr(6)] = value;
                    else if (const auto it = colours.find(key); it != colours.end())
                        *it->second = parseColour(value, *it->second);
                }
            }
        }

        void loadArt()
        {
            if (g_art.tried)
                return;
            g_art.tried = true;
            loadTheme();
            namespace fs = std::filesystem;
            const fs::path shipped = shippedFolder();
            std::error_code ec;
            // The player's own pictures go before those beside the runner.
            const fs::path own = ownFolder();
            const auto load = [&](const char *stem)
            {
                for (const fs::path &dir : {own, shipped})
                    for (const char *extension : {".png", ".jpg"})
                    {
                        const fs::path file = dir / (std::string(stem) + extension);
                        if (!fs::exists(file, ec))
                            continue;
                        Texture2D t = LoadTexture(file.string().c_str());
                        if (t.id == 0)
                            continue;
                        GenTextureMipmaps(&t);
                        SetTextureFilter(t, TEXTURE_FILTER_TRILINEAR);
                        SetTextureWrap(t, TEXTURE_WRAP_CLAMP);
                        std::fprintf(stderr, "[menu] %s from %s\n", stem, file.string().c_str());
                        return t;
                    }
                return Texture2D{};
            };
            g_art.background = load("background");
            g_art.character = load("character");
            g_art.logo = load("logo");
        }

        // One sample of the game's own sound banks, <bank>.SDT (offset, bytes,
        // rate; 12 bytes each) and <bank>.RAW (PS2 ADPCM).
        bool readSample(const std::filesystem::path &bank, unsigned index, std::vector<int16_t> &pcm, uint32_t &rate)
        {
            uint32_t entry[3] = {};
            std::ifstream table(bank.string() + ".SDT", std::ios::binary), data(bank.string() + ".RAW", std::ios::binary);
            table.seekg(static_cast<std::streamoff>(index) * 12);
            if (!table.read(reinterpret_cast<char *>(entry), sizeof(entry)) || entry[1] < 16u || entry[1] > 1u << 20 ||
                entry[2] < 4000u || entry[2] > 48000u)
                return false;
            std::vector<uint8_t> vag(entry[1]); // each has a VAG header of its own
            data.seekg(entry[0]);
            if (!data.read(reinterpret_cast<char *>(vag.data()), entry[1]))
                return false;
            // The sound chip stops after the first block marked as the end; what
            // follows is never played (in these banks: a loud click).
            for (size_t block = 48; block + 16u <= vag.size(); block += 16)
                if ((vag[block + 1] & 1u) != 0u)
                {
                    vag.resize(block + 16u);
                    break;
                }
            return ps2_vag::decode(vag.data(), static_cast<uint32_t>(vag.size()), pcm, rate) && !pcm.empty();
        }

        // The game's own menu sounds, read from the player's copy of the game.
        // theme.txt: sound_<cue>=<bank below the disc's root>:<sample>[,<right sample>][@<volume>]
        void loadSounds()
        {
            if (g_sounds.tried || !IsAudioDeviceReady())
                return;
            g_sounds.tried = true;
            static const char *const kNames[] = {"move", "select", "back", "open"};
            for (int i = 0; i < 4; ++i)
            {
                const auto it = g_theme.sounds.find(kNames[i]);
                if (it == g_theme.sounds.end())
                    continue;
                char bank[128];
                unsigned left = 0, right = 0;
                if (std::sscanf(it->second.c_str(), "%127[^:]:%u,%u", bank, &left, &right) < 2)
                    continue;
                const bool stereo = it->second.find(',') != std::string::npos;
                const std::filesystem::path path = PS2Runtime::getIoPaths().cdRoot / bank;
                std::vector<int16_t> a, b;
                uint32_t rate = 0;
                if (!readSample(path, left, a, rate) || (stereo && !readSample(path, right, b, rate)))
                {
                    std::fprintf(stderr, "[menu] no %s sound in %s\n", kNames[i], path.string().c_str());
                    continue;
                }
                if (stereo)
                {
                    const size_t frames = std::min(a.size(), b.size());
                    std::vector<int16_t> both(frames * 2);
                    for (size_t f = 0; f < frames; ++f)
                        both[f * 2] = a[f], both[f * 2 + 1] = b[f];
                    a = std::move(both);
                }
                Wave wave{};
                wave.channels = stereo ? 2u : 1u;
                wave.frameCount = static_cast<unsigned>(a.size() / wave.channels);
                wave.sampleRate = rate;
                wave.sampleSize = 16;
                wave.data = a.data();
                g_sounds.loaded[i] = LoadSoundFromWave(wave); // copies the samples
                if (const size_t at = it->second.find('@'); at != std::string::npos)
                    SetSoundVolume(g_sounds.loaded[i], std::clamp(std::strtof(it->second.c_str() + at + 1, nullptr), 0.0f, 2.0f));
                std::fprintf(stderr, "[menu] %s sound: %u frames at %u Hz\n", kNames[i], wave.frameCount, rate);
            }
        }

        // What the player did this frame, for whatever was drawn: a widget
        // chosen, or the cursor moved with the pad or the keyboard.
        void hearInput()
        {
            const ImGuiContext &g = *ImGui::GetCurrentContext();
            const bool clicked = ImGui::IsMouseReleased(ImGuiMouseButton_Left) && g.ActiveIdPreviousFrame != 0 &&
                                 g.HoveredId == g.ActiveIdPreviousFrame && !ImGui::IsMouseDragPastThreshold(ImGuiMouseButton_Left);
            if (clicked || g.NavActivateId != 0)
                sound(Cue::Select);
            // Not when the menu itself puts the cursor somewhere.
            bool direction = false;
            for (const ImGuiKey key : {ImGuiKey_UpArrow, ImGuiKey_DownArrow, ImGuiKey_LeftArrow, ImGuiKey_RightArrow, ImGuiKey_Tab,
                                       ImGuiKey_GamepadDpadUp, ImGuiKey_GamepadDpadDown, ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight})
                direction |= ImGui::IsKeyDown(key);
            if (g.NavJustMovedToId != 0 && direction)
                sound(Cue::Move);
            // The mouse coming onto something, by its own movement: rows, tabs,
            // buttons and the items of open lists alike.
            if (g.HoveredId != g_hovered && g.ActiveId == 0)
            {
                g_hovered = g.HoveredId;
                static double s_last = -1.0; // a quick sweep over many rows is no rattle
                if (g_hovered != 0 && (g.IO.MouseDelta.x != 0.0f || g.IO.MouseDelta.y != 0.0f) && GetTime() - s_last > 0.07)
                {
                    s_last = GetTime();
                    sound(Cue::Move);
                }
            }
        }

        void playCue()
        {
            const int cue = std::exchange(g_cue, -1);
            // The mouse coming back over an entry as the menu opens is not a move.
            static double s_openedAt = -1.0;
            if (cue == static_cast<int>(Cue::Open))
                s_openedAt = GetTime();
            else if (cue == static_cast<int>(Cue::Move) && GetTime() - s_openedAt < 0.2)
                return;
            if (cue < 0 || !ps2HostSettings().menuSounds)
                return;
            static const bool s_trace = std::getenv("PS2X_MENU_SOUND_TRACE") != nullptr;
            const ::Sound &s = g_sounds.loaded[cue];
            if (s.frameCount != 0u)
                PlaySound(s);
            if (s_trace)
                std::fprintf(stderr, "[menu] cue %d at %.2f s: %s\n", cue, GetTime(),
                             s.frameCount != 0u && IsSoundPlaying(s) ? "playing" : "not loaded");
        }

        void measureWindow()
        {
            g_w = static_cast<float>(GetScreenWidth()), g_h = static_cast<float>(GetScreenHeight());
            g_unit = std::max(0.5f, std::min(g_h / 720.0f, g_w / 1180.0f));
        }

        ImTextureID textureId(const Texture2D &t) { return static_cast<ImTextureID>(static_cast<uint64_t>(t.id)); }

        ImU32 faded(ImU32 colour, float alpha)
        {
            ImVec4 c = ImGui::ColorConvertU32ToFloat4(colour);
            c.w *= alpha * ImGui::GetStyle().Alpha;
            return ImGui::ColorConvertFloat4ToU32(c);
        }

        // Letter sizes are whole pixels: ImGui measures and draws them so.
        float letters(float size) { return std::max(8.0f, std::round(size * g_unit)); }

        ImVec2 measure(ImFont *font, float size, const char *text, const char *end = nullptr)
        {
            return font->CalcTextSizeA(size, FLT_MAX, 0.0f, text, end);
        }
        const char *labelEnd(const char *label) { return ImGui::FindRenderedTextEnd(label); }

        // Heading letters are 0.7 of the size tall and start 0.15 below the line's top.
        void heading(ImDrawList *draw, float size, ImVec2 centre, ImU32 colour, const char *text, const char *end = nullptr,
                     ImU32 shadow = 0)
        {
            const ImVec2 box = measure(g_heading, size, text, end);
            const ImVec2 at(std::floor(centre.x - box.x * 0.5f), std::floor(centre.y - size * 0.5f));
            if (shadow != 0)
                draw->AddText(g_heading, size, ImVec2(at.x + size * 0.06f, at.y + size * 0.08f), shadow, text, end);
            draw->AddText(g_heading, size, at, colour, text, end);
        }

        // The slanted block behind the chosen entry; its corners are uneven on purpose.
        void slantedBlock(ImDrawList *draw, ImVec2 a, ImVec2 b, ImU32 colour)
        {
            const float s = 6.0f * g_unit, h = b.y - a.y;
            const ImVec2 shape[4] = {ImVec2(a.x + s * 0.4f, a.y + h * 0.02f), ImVec2(b.x + s, a.y + h * 0.10f),
                                     ImVec2(b.x - s * 0.5f, b.y), ImVec2(a.x - s, b.y - h * 0.04f)};
            ImVec2 under[4];
            for (int i = 0; i < 4; ++i)
                under[i] = ImVec2(shape[i].x + 3.0f * g_unit, shape[i].y + 3.0f * g_unit);
            draw->AddConvexPolyFilled(under, 4, IM_COL32(0, 0, 0, 90));
            draw->AddConvexPolyFilled(shape, 4, colour);
        }

        // What an achievement is marked with: a star, or a cup for finishing a set of them.
        void star(ImDrawList *draw, ImVec2 c, float r, ImU32 colour)
        {
            ImVec2 p[10];
            for (int i = 0; i < 10; ++i)
            {
                const float a = -1.5708f + 0.62832f * i, d = (i & 1) != 0 ? r * 0.45f : r;
                p[i] = ImVec2(c.x + std::cos(a) * d, c.y + std::sin(a) * d);
            }
            draw->AddConcavePolyFilled(p, 10, colour);
        }

        void cup(ImDrawList *draw, ImVec2 c, float r, ImU32 colour)
        {
            const float line = std::max(1.5f, r * 0.17f);
            draw->AddCircle(ImVec2(c.x - r * 0.62f, c.y - r * 0.42f), r * 0.30f, colour, 20, line);
            draw->AddCircle(ImVec2(c.x + r * 0.62f, c.y - r * 0.42f), r * 0.30f, colour, 20, line);
            const ImVec2 bowl[6] = {ImVec2(c.x - r * 0.62f, c.y - r * 0.88f), ImVec2(c.x + r * 0.62f, c.y - r * 0.88f),
                                    ImVec2(c.x + r * 0.55f, c.y - r * 0.15f), ImVec2(c.x + r * 0.22f, c.y + r * 0.24f),
                                    ImVec2(c.x - r * 0.22f, c.y + r * 0.24f), ImVec2(c.x - r * 0.55f, c.y - r * 0.15f)};
            draw->AddConvexPolyFilled(bowl, 6, colour);
            draw->AddRectFilled(ImVec2(c.x - r * 0.11f, c.y + r * 0.20f), ImVec2(c.x + r * 0.11f, c.y + r * 0.62f), colour);
            draw->AddRectFilled(ImVec2(c.x - r * 0.48f, c.y + r * 0.60f), ImVec2(c.x + r * 0.48f, c.y + r * 0.86f), colour, r * 0.08f);
        }

        // An achievement's picture, in colour and in grey for one still to be earned.
        struct Picture
        {
            Texture2D colour{}, grey{};
        };
        std::map<std::string, Picture> g_pictures;

        // The player's own achievement pictures and sound: put here, they come first.
        std::filesystem::path ownAchievements()
        {
            return ps2ConfigDirectory() / "achievements" / (g_theme.name.empty() ? "game" : g_theme.name);
        }

        const Picture &picture(const char *name)
        {
            const auto found = g_pictures.find(name);
            if (found != g_pictures.end())
                return found->second;
            Picture &made = g_pictures[name];
            namespace fs = std::filesystem;
            const std::string file = std::string(name) + ".png";
            std::error_code ec;
            for (const fs::path &dir : {ownAchievements(),
                                        shippedFolder().parent_path() / "achievements"})
            {
                if (*name == '\0' || !fs::exists(dir / file, ec))
                    continue;
                Image image = LoadImage((dir / file).string().c_str());
                if (image.data == nullptr)
                    continue;
                const auto upload = [&]
                {
                    Texture2D t = LoadTextureFromImage(image);
                    GenTextureMipmaps(&t);
                    SetTextureFilter(t, TEXTURE_FILTER_TRILINEAR);
                    SetTextureWrap(t, TEXTURE_WRAP_CLAMP);
                    return t;
                };
                made.colour = upload();
                ImageColorGrayscale(&image);
                ImageFormat(&image, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
                made.grey = upload();
                UnloadImage(image);
                break;
            }
            return made;
        }

        void bar(ImDrawList *draw, ImVec2 a, ImVec2 b, float part, ImU32 back, ImU32 fill)
        {
            const float round = (b.y - a.y) * 0.5f;
            draw->AddRectFilled(a, b, back, round);
            if (part > 0.0f)
                draw->AddRectFilled(a, ImVec2(std::max(a.x + round * 2.0f, a.x + (b.x - a.x) * std::min(part, 1.0f)), b.y), fill, round);
        }

        // The largest size up to `size` at which the line is no wider than `room`.
        float fitting(ImFont *font, float size, float room, const char *text)
        {
            const float wide = measure(font, size, text).x;
            return wide <= room ? size : std::max(8.0f, std::floor(size * room / wide));
        }

        void drawTitle(ImDrawList *draw)
        {
            const float cx = g_w * 0.135f, wide = g_w * 0.205f, top = g_h * 0.05f;
            if (g_art.logo.id != 0)
            {
                const float s = std::min(wide / g_art.logo.width, g_h * 0.40f / g_art.logo.height);
                const ImVec2 size(g_art.logo.width * s, g_art.logo.height * s);
                draw->AddImage(textureId(g_art.logo), ImVec2(cx - size.x * 0.5f, top), ImVec2(cx + size.x * 0.5f, top + size.y));
                return;
            }
            // No logo: the game's name in the menu's own letters, one line per '|'.
            std::vector<std::string> lines(1);
            for (const char c : g_theme.title)
                if (c == '|')
                    lines.emplace_back();
                else
                    lines.back() += c;
            float y = top;
            for (const std::string &line : lines)
            {
                const float size = std::min(wide / std::max(0.01f, measure(g_heading, 1000.0f, line.c_str()).x / 1000.0f), 96.0f * g_unit);
                const ImVec2 box = measure(g_heading, size, line.c_str());
                const ImVec2 at(cx - box.x * 0.5f, y - size * 0.15f);
                const float o = std::max(2.0f, 3.2f * g_unit);
                for (int i = 0; i < 16; ++i)
                    draw->AddText(g_heading, size, ImVec2(at.x + std::cos(i * 0.3927f) * o, at.y + std::sin(i * 0.3927f) * o),
                                  IM_COL32(12, 12, 16, 255), line.c_str());
                draw->AddText(g_heading, size, ImVec2(at.x + o * 0.9f, at.y + o * 1.5f), IM_COL32(12, 12, 16, 255), line.c_str());
                draw->AddText(g_heading, size, at, &line == &lines.front() ? IM_COL32(255, 255, 255, 255) : g_theme.accent, line.c_str());
                y += size * 0.7f + 11.0f * g_unit;
            }
            const float h = 17.0f * g_unit, half = wide * 0.40f, s = 5.0f * g_unit;
            y += 3.0f * g_unit;
            const ImVec2 band[4] = {ImVec2(cx - half - s, y + 1.5f * g_unit), ImVec2(cx + half + s * 0.4f, y),
                                    ImVec2(cx + half + s, y + h), ImVec2(cx - half, y + h + 1.5f * g_unit)};
            draw->AddConvexPolyFilled(band, 4, g_theme.ribbonColour);
            const float ts = letters(11.0f);
            const ImVec2 box = measure(g_text, ts, g_theme.ribbon.c_str());
            draw->AddText(g_text, ts, ImVec2(cx - box.x * 0.5f, y + (h - box.y) * 0.5f + g_unit * 0.5f), g_theme.ribbonText, g_theme.ribbon.c_str());
        }

        ImGuiWindow *childOf(const char *id)
        {
            for (ImGuiWindow *w : ImGui::GetCurrentContext()->Windows)
                if (w->Active && w->ChildId == ImGui::GetCurrentWindow()->GetID(id))
                    return w;
            return nullptr;
        }

        struct Row
        {
            ImVec2 a, b;
            bool lit, chosen;
            int step; // -1 / 1: left / right on the pad or the keyboard
            ImGuiID id;
        };

        bool keyStep(ImGuiKey key, ImGuiID id)
        {
            ImGui::SetKeyOwner(key, id); // left and right change the value, the cursor stays
            return ImGui::IsKeyPressed(key, ImGuiInputFlags_Repeat, id);
        }

        Row beginRow(const char *label, float height = 37.0f)
        {
            Row row{};
            const float h = std::floor(height * g_unit), w = ImGui::GetContentRegionAvail().x;
            row.a = ImGui::GetCursorScreenPos();
            row.b = ImVec2(row.a.x + w, row.a.y + h);
            ImGui::PushStyleColor(ImGuiCol_NavCursor, IM_COL32(0, 0, 0, 0)); // the row's colour shows it
            row.chosen = ImGui::InvisibleButton(label, ImVec2(w, h), ImGuiButtonFlags_EnableNav);
            ImGui::PopStyleColor();
            row.id = ImGui::GetItemID();
            ImGuiContext &g = *ImGui::GetCurrentContext();
            const bool focused = g.NavId == row.id && g.NavCursorVisible;
            row.lit = focused || ImGui::IsItemHovered();
            const bool disabled = (g.LastItemData.ItemFlags & ImGuiItemFlags_Disabled) != 0;
            if (focused && !disabled)
            {
                const int left = (keyStep(ImGuiKey_GamepadDpadLeft, row.id) ? 1 : 0) | (keyStep(ImGuiKey_LeftArrow, row.id) ? 1 : 0);
                const int right = (keyStep(ImGuiKey_GamepadDpadRight, row.id) ? 1 : 0) | (keyStep(ImGuiKey_RightArrow, row.id) ? 1 : 0);
                row.step = right - left;
            }
            ImDrawList *draw = ImGui::GetWindowDrawList();
            draw->AddRectFilled(row.a, row.b, row.lit ? g_theme.rowHot : (g_row & 1) ? g_theme.rowB : g_theme.rowA);
            ++g_row;
            g_lastLit = row.lit || (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) && !g.NavCursorVisible);
            return row;
        }

        ImU32 rowText(const Row &row) { return faded(row.lit ? g_theme.accentText : g_theme.text, 1.0f); }

        void rowLabel(const Row &row, const char *label)
        {
            const float size = letters(15.5f);
            ImGui::GetWindowDrawList()->AddText(g_text, size, ImVec2(row.a.x + 14.0f * g_unit, std::floor((row.a.y + row.b.y - size * 1.2f) * 0.5f)),
                                                rowText(row), label, labelEnd(label));
        }

        void chevron(ImVec2 centre, float direction, ImU32 colour)
        {
            const float s = 4.6f * g_unit;
            const ImVec2 p[3] = {ImVec2(centre.x - direction * s * 0.5f, centre.y - s), ImVec2(centre.x + direction * s * 0.5f, centre.y),
                                 ImVec2(centre.x - direction * s * 0.5f, centre.y + s)};
            ImGui::GetWindowDrawList()->AddPolyline(p, 3, colour, 0, std::max(1.5f, 2.0f * g_unit));
        }

        // The value at the right with its arrows; returns -1 / 1 for a click on one.
        int rowValue(const Row &row, const char *value, bool arrows)
        {
            const float size = letters(15.0f), right = row.b.x - 14.0f * g_unit, cy = (row.a.y + row.b.y) * 0.5f;
            const ImVec2 box = measure(g_text, size, value);
            const float arrow = arrows ? 16.0f * g_unit : 0.0f;
            const float textRight = right - arrow, room = std::max(box.x, arrows ? 34.0f * g_unit : 0.0f), textLeft = textRight - room;
            const ImU32 colour = rowText(row);
            ImGui::GetWindowDrawList()->AddText(g_text, size, ImVec2(std::floor(textLeft + (room - box.x) * 0.5f), std::floor(cy - size * 0.6f)), colour, value);
            if (!arrows)
                return 0;
            chevron(ImVec2(right - 4.0f * g_unit, cy), 1.0f, colour);
            chevron(ImVec2(textLeft - 12.0f * g_unit, cy), -1.0f, colour);
            if (row.chosen && !ImGui::GetCurrentContext()->NavCursorVisible)
            {
                const float x = ImGui::GetIO().MousePos.x;
                if (x >= textRight)
                    return 1;
                if (x >= textLeft - 26.0f * g_unit && x < textLeft)
                    return -1;
            }
            return 0;
        }

        bool openList(const Row &row, const char *label, bool open)
        {
            ImGui::PushID(label);
            if (open)
                ImGui::OpenPopup("##list");
            // Below its row, or above it where there is more room; never past
            // the edge of the screen (a longer list scrolls).
            const float wanted = 400.0f * g_unit, margin = 6.0f * g_unit;
            const float below = g_h - row.b.y - margin, above = row.a.y - margin;
            const bool up = below < wanted && above > below;
            ImGui::SetNextWindowPos(ImVec2(row.b.x, up ? row.a.y : row.b.y), ImGuiCond_Appearing, ImVec2(1.0f, up ? 1.0f : 0.0f));
            ImGui::SetNextWindowSizeConstraints(ImVec2(220.0f * g_unit, 0.0f),
                                                ImVec2(g_w * 0.7f, std::max(60.0f * g_unit, std::min(wanted, up ? above : below))));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f * g_unit, 9.0f * g_unit));
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.0f * g_unit, 6.0f * g_unit));
            ImGui::PushStyleVar(ImGuiStyleVar_ItemInnerSpacing, ImVec2(8.0f * g_unit, 4.0f * g_unit)); // box to its name
            const bool shown = ImGui::BeginPopup("##list", ImGuiWindowFlags_NoSavedSettings);
            if (!shown)
            {
                ImGui::PopStyleVar(3);
                ImGui::PopID();
            }
            return shown;
        }

        void textRow(ImU32 colour, const char *text)
        {
            const float size = letters(13.5f), padX = 14.0f * g_unit, padY = 8.0f * g_unit;
            const float w = ImGui::GetContentRegionAvail().x, wrap = w - padX * 2.0f;
            const ImVec2 at = ImGui::GetCursorScreenPos();
            const ImVec2 box = g_text->CalcTextSizeA(size, FLT_MAX, wrap, text);
            const ImVec2 total(w, std::ceil(box.y + padY * 2.0f));
            ImGui::GetWindowDrawList()->AddRectFilled(at, ImVec2(at.x + total.x, at.y + total.y), (g_row & 1) ? g_theme.rowB : g_theme.rowA);
            ImGui::GetWindowDrawList()->AddText(g_text, size, ImVec2(at.x + padX, at.y + padY), colour, text, nullptr, wrap);
            ImGui::Dummy(total);
            ++g_row;
            g_lastLit = false;
        }

        constexpr int kStyleColours = 36;
        void pushStyle()
        {
            const auto set = [](ImGuiCol item, ImU32 colour) { ImGui::PushStyleColor(item, colour); };
            const ImU32 none = IM_COL32(0, 0, 0, 0);
            const ImU32 soft = (g_theme.accent & ~IM_COL32_A_MASK) | IM_COL32(0, 0, 0, 90);
            const ImU32 half = (g_theme.accent & ~IM_COL32_A_MASK) | IM_COL32(0, 0, 0, 160);
            const ImU32 frame = (g_theme.textDim & ~IM_COL32_A_MASK) | IM_COL32(0, 0, 0, 60);
            const ImU32 line = (g_theme.textDim & ~IM_COL32_A_MASK) | IM_COL32(0, 0, 0, 70);
            set(ImGuiCol_Text, g_theme.text), set(ImGuiCol_TextDisabled, g_theme.textDim);
            set(ImGuiCol_WindowBg, none), set(ImGuiCol_ChildBg, none), set(ImGuiCol_PopupBg, g_theme.popup);
            set(ImGuiCol_Border, line), set(ImGuiCol_FrameBg, frame), set(ImGuiCol_FrameBgHovered, soft);
            set(ImGuiCol_FrameBgActive, half), set(ImGuiCol_CheckMark, g_theme.accent), set(ImGuiCol_SliderGrab, g_theme.accent);
            set(ImGuiCol_SliderGrabActive, g_theme.accent), set(ImGuiCol_Button, frame), set(ImGuiCol_ButtonHovered, half);
            set(ImGuiCol_ButtonActive, g_theme.accent), set(ImGuiCol_Header, soft), set(ImGuiCol_HeaderHovered, half);
            set(ImGuiCol_HeaderActive, g_theme.accent), set(ImGuiCol_Separator, line), set(ImGuiCol_ScrollbarBg, none);
            set(ImGuiCol_ScrollbarGrab, half), set(ImGuiCol_ScrollbarGrabHovered, g_theme.accent);
            set(ImGuiCol_ScrollbarGrabActive, g_theme.accent), set(ImGuiCol_TableHeaderBg, g_theme.tab);
            set(ImGuiCol_TableBorderStrong, line), set(ImGuiCol_TableBorderLight, line);
            set(ImGuiCol_TableRowBg, g_theme.rowA), set(ImGuiCol_TableRowBgAlt, g_theme.rowB);
            set(ImGuiCol_NavCursor, g_theme.accent), set(ImGuiCol_TitleBg, g_theme.accent), set(ImGuiCol_TitleBgActive, g_theme.accent);
            set(ImGuiCol_ModalWindowDimBg, IM_COL32(0, 0, 0, 120)), set(ImGuiCol_TextSelectedBg, half);
            set(ImGuiCol_InputTextCursor, g_theme.text), set(ImGuiCol_TreeLines, line), set(ImGuiCol_NavWindowingDimBg, none);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
            ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 8.0f * g_unit);
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(9.0f * g_unit, 5.0f * g_unit));
            ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(12.0f * g_unit, 5.0f * g_unit));
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.0f * g_unit, 6.0f * g_unit));
        }
        void popStyle()
        {
            ImGui::PopStyleVar(6);
            ImGui::PopStyleColor(kStyleColours);
        }

        float panelLeft() { return g_w * 0.265f; }
        float panelRight() { return g_w * 0.975f; }
        float helpTop() { return g_h - 92.0f * g_unit; }
    }

    void sound(Cue cue)
    {
        g_cue = std::max(g_cue, static_cast<int>(cue));
    }

    void soundNow(Cue cue)
    {
        sound(cue);
        playCue();
    }

    std::string artFolder()
    {
        const std::filesystem::path dir = ownFolder();
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        if (const std::filesystem::path note = dir / "README.txt"; !std::filesystem::exists(note, ec))
            std::ofstream(note) << "Your own pictures for the settings menu. All are optional; .png or .jpg:\n\n"
                                   "logo.png        top left, in place of the game's name.\n"
                                   "                Transparent background, 600 pixels wide or more.\n"
                                   "character.png   on the menu's first page, at the right, as tall as the window.\n"
                                   "                Transparent background, cut off at the bottom edge, 1400 pixels\n"
                                   "                tall or more looks best.\n"
                                   "background.png  behind everything. 16:9, 2560 x 1440 looks best.\n\n"
                                   "Then choose Options > Display > Look for new menu pictures. Take a picture out\n"
                                   "of this folder to go back to the menu's own.\n";
        return dir.string();
    }

    bool hasOwnLogo() { return g_art.logo.id != 0; }
    bool hasCharacter() { return g_art.character.id != 0; }
    void reloadArt() { g_reload = true; }

    void initialize()
    {
        ImFontConfig config;
        config.FontDataOwnedByAtlas = false;
        std::snprintf(config.Name, sizeof(config.Name), "menu text");
        ImFontAtlas *fonts = ImGui::GetIO().Fonts;
        g_text = fonts->AddFontFromMemoryTTF(const_cast<unsigned char *>(kMenuTextFont), sizeof(kMenuTextFont), 16.0f, &config);
        std::snprintf(config.Name, sizeof(config.Name), "menu headings");
        g_heading = fonts->AddFontFromMemoryTTF(const_cast<unsigned char *>(kMenuHeadingFont), sizeof(kMenuHeadingFont), 24.0f, &config);
        if (g_text == nullptr)
            g_text = ImGui::GetFont();
        if (g_heading == nullptr)
            g_heading = g_text;
    }

    static void releaseArt()
    {
        for (Texture2D *t : {&g_art.background, &g_art.character, &g_art.logo})
            if (t->id != 0)
                UnloadTexture(*t);
        g_art = Art{};
        for (auto &[name, p] : g_pictures)
            for (Texture2D *t : {&p.colour, &p.grey})
                if (t->id != 0)
                    UnloadTexture(*t);
        g_pictures.clear();
        g_themeRead = false;
    }

    void shutdown()
    {
        releaseArt();
        for (::Sound &s : g_sounds.loaded)
            if (s.frameCount != 0u && IsAudioDeviceReady())
                UnloadSound(s);
        if (g_sounds.unlock.frameCount != 0u && IsAudioDeviceReady())
            UnloadSound(g_sounds.unlock);
        g_sounds = Sounds{};
    }

    float unit() { return g_unit; }
    ImFont *textFont() { return g_text; }

    void feedStick(int pad)
    {
        static bool s_down[4] = {};
        const float x = pad >= 0 ? GetGamepadAxisMovement(pad, GAMEPAD_AXIS_LEFT_X) : 0.0f;
        const float y = pad >= 0 ? GetGamepadAxisMovement(pad, GAMEPAD_AXIS_LEFT_Y) : 0.0f;
        const float along[4] = {-x, x, -y, y}, across[4] = {std::fabs(y), std::fabs(y), std::fabs(x), std::fabs(x)};
        const ImGuiKey keys[4] = {ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight, ImGuiKey_GamepadDpadUp, ImGuiKey_GamepadDpadDown};
        for (int i = 0; i < 4; ++i)
        {
            const bool down = along[i] > (s_down[i] ? 0.45f : 0.6f) && along[i] > across[i];
            if (down != s_down[i])
                ImGui::GetIO().AddKeyEvent(keys[i], down); // only on a change: the D-pad reports the same keys
            s_down[i] = down;
        }
    }

    void begin(bool keyboardNavigation)
    {
        if (std::exchange(g_reload, false))
            releaseArt(); // here, not when asked: that frame still draws the old ones
        loadArt();
        loadSounds();
        measureWindow();
        ImGuiIO &io = ImGui::GetIO();
        if (keyboardNavigation)
            io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
        else
            io.ConfigFlags &= ~ImGuiConfigFlags_NavEnableKeyboard;
        g_row = 0;
        g_rowsShown = false;
        g_help.clear();
        pushStyle();
        ImGui::PushFont(g_text, letters(15.0f));
        ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(g_w, g_h), ImGuiCond_Always);
        ImGui::Begin("##settings", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoNav);
        ImDrawList *draw = ImGui::GetWindowDrawList();
        if (g_art.background.id != 0)
        {
            // Fills the window; what does not fit is cut off at the sides or the top.
            const float iw = static_cast<float>(g_art.background.width), ih = static_cast<float>(g_art.background.height);
            const float s = std::max(g_w / iw, g_h / ih), u = g_w / (iw * s), v = g_h / (ih * s);
            draw->AddImage(textureId(g_art.background), ImVec2(0.0f, 0.0f), ImVec2(g_w, g_h), ImVec2(0.5f - u * 0.5f, 1.0f - v),
                           ImVec2(0.5f + u * 0.5f, 1.0f));
        }
        else
        {
            const ImU32 top = IM_COL32(62, 72, 83, 255), bottom = IM_COL32(20, 25, 30, 255);
            draw->AddRectFilledMultiColor(ImVec2(0.0f, 0.0f), ImVec2(g_w, g_h), top, top, bottom, bottom);
        }
    }

    void end()
    {
        hearInput();
        playCue();
        g_rowsFocused = false;
        if (ImGuiWindow *nav = ImGui::GetCurrentContext()->NavWindow)
            if (ImGuiWindow *rows = childOf("##rows"); rows != nullptr)
                for (ImGuiWindow *w = nav; w != nullptr; w = w->ParentWindow)
                    g_rowsFocused |= w == rows;
        ImGui::End();
        ImGui::PopFont();
        popStyle();
    }

    void focusRows()
    {
        g_wantRows = true, g_wantList = false;
        g_byKeys = ImGui::GetCurrentContext()->NavCursorVisible;
    }
    void focusList(bool opening)
    {
        g_wantList = true, g_wantRows = false;
        if (opening)
            g_listFocus = 0; // and its cursor shows, so that the first press counts
        g_byKeys = opening || ImGui::GetCurrentContext()->NavCursorVisible;
    }
    bool rowsHaveFocus() { return g_rowsFocused; }

    int list(const char *const *names, int count, int page)
    {
        ImDrawList *draw = ImGui::GetWindowDrawList();
        if (page < 0 && g_art.character.id != 0)
        {
            const float h = g_h * 0.97f, w = h * g_art.character.width / g_art.character.height;
            const float cx = std::min(g_w * 0.70f, g_w - w * 0.5f);
            draw->AddImage(textureId(g_art.character), ImVec2(cx - w * 0.5f, g_h - h), ImVec2(cx + w * 0.5f, g_h));
        }
        drawTitle(draw);

        const float h = std::floor(41.0f * g_unit), w = g_w * 0.185f, cx = g_w * 0.135f;
        ImGui::SetCursorPos(ImVec2(cx - g_w * 0.13f, g_h - h * count - 34.0f * g_unit));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, 0.0f));
        ImGui::BeginChild("##list", ImVec2(g_w * 0.26f, h * count), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        draw = ImGui::GetWindowDrawList();
        ImGuiContext &g = *ImGui::GetCurrentContext();
        int chosen = -1, lit = -1;
        ImGui::PushStyleColor(ImGuiCol_NavCursor, IM_COL32(0, 0, 0, 0));
        for (int i = 0; i < count; ++i)
        {
            ImGui::SetCursorPosX(g_w * 0.13f - w * 0.5f);
            if (ImGui::InvisibleButton(names[i], ImVec2(w, h), ImGuiButtonFlags_EnableNav))
                chosen = i;
            if (g_wantList && i == g_listFocus)
            {
                g_wantList = false;
                ImGui::FocusWindow(ImGui::GetCurrentWindow());
                ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
                ImGui::SetNavCursorVisible(g_byKeys);
            }
            if ((g.NavId == ImGui::GetItemID() && g.NavCursorVisible && g.NavWindow == ImGui::GetCurrentWindow()) || ImGui::IsItemHovered())
                lit = i;
        }
        ImGui::PopStyleColor();
        if (lit >= 0)
            g_listFocus = lit;
        const int marked = lit >= 0 ? lit : page >= 0 ? page : g_listFocus;
        const ImVec2 origin = ImGui::GetWindowPos();
        for (int i = 0; i < count; ++i)
        {
            const ImVec2 centre(cx, origin.y + h * (i + 0.5f));
            const bool open = i == page || i == marked;
            if (open)
                slantedBlock(draw, ImVec2(cx - w * 0.5f, centre.y - h * 0.44f), ImVec2(cx + w * 0.5f, centre.y + h * 0.44f),
                             i == marked ? g_theme.accent : (g_theme.accent & ~IM_COL32_A_MASK) | IM_COL32(0, 0, 0, 150));
            const float size = std::floor(std::min(25.0f * g_unit, 25.0f * g_unit * w * 0.92f / std::max(1.0f, measure(g_heading, 25.0f * g_unit, names[i]).x)));
            heading(draw, size, centre, open ? g_theme.accentText : g_theme.listText, names[i], nullptr, open ? 0 : IM_COL32(0, 0, 0, 170));
        }
        ImGui::EndChild();
        ImGui::PopStyleVar();
        return chosen;
    }

    int tabs(const char *const *names, int count, int current)
    {
        ImDrawList *draw = ImGui::GetWindowDrawList();
        const float x0 = panelLeft(), x1 = panelRight(), y0 = std::floor(g_h * 0.035f), h = std::floor(42.0f * g_unit), gap = 2.0f * g_unit;
        const float w = (x1 - x0 + gap) / count;
        for (int i = 0; i < count; ++i)
        {
            const ImVec2 a(std::floor(x0 + w * i), y0), b(std::floor(x0 + w * (i + 1) - gap), y0 + h);
            ImGui::SetCursorScreenPos(a);
            ImGui::PushID(i);
            if (ImGui::InvisibleButton("##tab", ImVec2(b.x - a.x, b.y - a.y)))
                current = i;
            const bool hovered = ImGui::IsItemHovered();
            ImGui::PopID();
            draw->AddRectFilled(a, b, i == current ? g_theme.accent : hovered ? g_theme.rowHot : g_theme.tab);
            const float size = std::floor(std::min(20.0f * g_unit, 20.0f * g_unit * (b.x - a.x) * 0.92f / std::max(1.0f, measure(g_heading, 20.0f * g_unit, names[i]).x)));
            heading(draw, size, ImVec2((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f), i == current || hovered ? g_theme.accentText : g_theme.textDim, names[i]);
        }
        return current;
    }

    void beginRows(const char *id)
    {
        const float top = std::floor(g_h * 0.035f) + std::floor(42.0f * g_unit) + 2.0f * g_unit;
        ImGui::SetCursorPos(ImVec2(panelLeft(), top));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, 0.0f));
        // The scroll bar stands beside the rows, which are always as wide as the tabs.
        static float s_bar = 0.0f;
        ImGui::BeginChild("##rows", ImVec2(panelRight() - panelLeft() + s_bar, helpTop() - 8.0f * g_unit - top));
        s_bar = ImGui::GetScrollMaxY() > 0.0f ? ImGui::GetStyle().ScrollbarSize : 0.0f;
        if (std::exchange(g_wantRows, false))
        {
            // Now, before the rows: the first one drawn answers the request.
            ImGui::FocusWindow(ImGui::GetCurrentWindow());
            ImGui::NavInitWindow(ImGui::GetCurrentWindow(), true);
            ImGui::SetNavCursorVisible(g_byKeys);
        }
        ImGui::PushID(id);
        static std::map<std::string, float> s_scroll;
        static std::string s_open;
        if (s_open != id)
            ImGui::SetScrollY(s_scroll[id]);
        else
            s_scroll[id] = ImGui::GetScrollY();
        s_open = id;
        g_row = 0;
        g_rowsShown = true;
    }

    void endRows()
    {
        ImGui::PopID();
        ImGui::EndChild();
        ImGui::PopStyleVar();
    }

    void helpStrip(const char *idle)
    {
        const bool about = !g_help.empty();
        const char *text = about ? g_help.c_str() : idle;
        if (text == nullptr || *text == '\0')
            return;
        ImDrawList *draw = ImGui::GetWindowDrawList();
        if (!g_rowsShown)
        {
            // The title page: one line below the list, clear of the character.
            const float small = letters(12.5f), x = g_w * 0.135f - measure(g_text, small, text).x * 0.5f;
            const ImVec2 at(std::max(12.0f * g_unit, x), g_h - 25.0f * g_unit);
            draw->AddText(g_text, small, ImVec2(at.x + 1.0f, at.y + 1.0f), IM_COL32(0, 0, 0, 190), text);
            draw->AddText(g_text, small, at, g_theme.listText, text);
            return;
        }
        const float pad = 12.0f * g_unit;
        const ImVec2 a(panelLeft(), helpTop()), b(panelRight(), g_h - 14.0f * g_unit);
        float size = letters(13.5f);
        const float wrap = b.x - a.x - pad * 2.0f;
        while (size > 9.0f && g_text->CalcTextSizeA(size, FLT_MAX, wrap, text).y > b.y - a.y - pad)
            size -= 1.0f;
        draw->AddRectFilled(a, b, g_theme.help);
        draw->AddRectFilled(a, ImVec2(a.x + 3.0f * g_unit, b.y), g_theme.accent);
        draw->AddText(g_text, size, ImVec2(a.x + pad, a.y + pad * 0.5f), about ? g_theme.text : g_theme.textDim, text, nullptr, wrap);
    }

    void section(const char *name) { section(name, nullptr); }

    void section(const char *name, const char *note)
    {
        const float h = std::floor(33.0f * g_unit), size = letters(17.0f);
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const float w = ImGui::GetContentRegionAvail().x;
        ImDrawList *draw = ImGui::GetWindowDrawList();
        draw->AddRectFilled(at, ImVec2(at.x + w, at.y + h), g_theme.tab);
        draw->AddRectFilled(at, ImVec2(at.x + 4.0f * g_unit, at.y + h), g_theme.accent);
        draw->AddText(g_heading, size, ImVec2(at.x + 14.0f * g_unit, at.y + (h - size) * 0.5f), g_theme.text, name);
        if (note != nullptr)
        {
            const float small = letters(13.5f);
            draw->AddText(g_text, small, ImVec2(at.x + w - 14.0f * g_unit - measure(g_text, small, note).x, std::floor(at.y + (h - small * 1.2f) * 0.5f)),
                          g_theme.textDim, note);
        }
        ImGui::Dummy(ImVec2(w, h));
        g_row = 0;
        g_lastLit = false;
    }

    void achievementSummary(int unlocked, int total, int points, int totalPoints)
    {
        const float h = std::floor(84.0f * g_unit), w = ImGui::GetContentRegionAvail().x;
        const ImVec2 at = ImGui::GetCursorScreenPos();
        ImDrawList *draw = ImGui::GetWindowDrawList();
        draw->AddRectFilled(at, ImVec2(at.x + w, at.y + h), g_theme.tab);
        const float side = 58.0f * g_unit;
        const ImVec2 a(at.x + 18.0f * g_unit, at.y + (h - side) * 0.5f);
        slantedBlock(draw, a, ImVec2(a.x + side, a.y + side), g_theme.accent);
        cup(draw, ImVec2(a.x + side * 0.5f, a.y + side * 0.5f), side * 0.34f, g_theme.accentText);
        const float left = a.x + side + 22.0f * g_unit, right = at.x + w - 18.0f * g_unit;
        char text[64];
        std::snprintf(text, sizeof(text), "%d of %d unlocked", unlocked, total);
        const float big = letters(25.0f), small = letters(14.0f);
        draw->AddText(g_heading, big, ImVec2(left, at.y + 14.0f * g_unit), g_theme.text, text);
        std::snprintf(text, sizeof(text), "%d of %d points", points, totalPoints);
        draw->AddText(g_text, small, ImVec2(right - measure(g_text, small, text).x, at.y + 22.0f * g_unit), g_theme.textDim, text);
        bar(draw, ImVec2(left, at.y + 54.0f * g_unit), ImVec2(right, at.y + 64.0f * g_unit),
            total > 0 ? static_cast<float>(unlocked) / static_cast<float>(total) : 0.0f,
            (g_theme.textDim & ~IM_COL32_A_MASK) | IM_COL32(0, 0, 0, 70), g_theme.accent);
        ImGui::Dummy(ImVec2(w, h));
        g_lastLit = false;
    }

    void achievement(const char *title, const char *description, const char *name, int points, bool unlocked, const char *progress)
    {
        const Row row = beginRow(title, 62.0f);
        ImDrawList *draw = ImGui::GetWindowDrawList();
        const float cy = (row.a.y + row.b.y) * 0.5f, side = 50.0f * g_unit;
        const ImVec2 a(std::floor(row.a.x + 10.0f * g_unit), std::floor(cy - side * 0.5f)), b(a.x + side, a.y + side);
        const ImU32 text = row.lit ? g_theme.accentText : g_theme.text, dim = row.lit ? g_theme.accentText : g_theme.textDim;
        const Picture &shown = picture(name);
        if (shown.colour.id != 0)
            draw->AddImage(textureId(unlocked ? shown.colour : shown.grey), a, b, ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f),
                           unlocked ? IM_COL32_WHITE : IM_COL32(225, 225, 225, 235));
        else
        {
            draw->AddRectFilled(a, b, unlocked ? g_theme.accent : (dim & ~IM_COL32_A_MASK) | IM_COL32(0, 0, 0, 40));
            star(draw, ImVec2(a.x + side * 0.5f, cy), side * 0.34f, unlocked ? g_theme.accentText : (dim & ~IM_COL32_A_MASK) | IM_COL32(0, 0, 0, 150));
        }

        // At the right: the points, and below them how far it is.
        const float right = row.b.x - 16.0f * g_unit, small = letters(12.5f);
        char worth[32];
        std::snprintf(worth, sizeof(worth), "%d", points);
        const float number = letters(19.0f);
        const bool measured = !unlocked && progress != nullptr && *progress != '\0';
        float edge = right - 52.0f * g_unit;
        if (points > 0)
            draw->AddText(g_heading, number, ImVec2(right - measure(g_heading, number, worth).x, std::floor(cy - number * 0.5f)),
                          unlocked && !row.lit ? g_theme.accent : dim, worth);
        if (measured)
        {
            const float wide = 120.0f * g_unit;
            float now = 0.0f, of = 0.0f;
            const bool parts = std::sscanf(progress, "%f/%f", &now, &of) == 2 && of > 0.0f;
            const ImVec2 box = measure(g_text, small, progress);
            draw->AddText(g_text, small, ImVec2(edge - box.x, std::floor(cy - (parts ? box.y + 1.0f * g_unit : box.y * 0.5f))), dim, progress);
            if (parts)
                bar(draw, ImVec2(edge - wide, cy + 5.0f * g_unit), ImVec2(edge, cy + 11.0f * g_unit), now / of,
                    (dim & ~IM_COL32_A_MASK) | IM_COL32(0, 0, 0, 70), row.lit ? g_theme.accentText : g_theme.accent);
            edge -= wide + 14.0f * g_unit;
        }

        const float left = b.x + 16.0f * g_unit, room = edge - left;
        const float first = fitting(g_text, letters(15.5f), room, title), second = fitting(g_text, small, room, description);
        draw->AddText(g_text, first, ImVec2(left, std::floor(cy - 19.0f * g_unit)), unlocked || row.lit ? text : dim, title);
        draw->AddText(g_text, second, ImVec2(left, std::floor(cy + 2.0f * g_unit)), dim, description);
    }

    // The player's own unlock.wav, .ogg or .mp3. Looked for each time, so a file put
    // there while playing is heard at once.
    static std::filesystem::path ownUnlockSound()
    {
        for (const char *name : {"unlock.wav", "unlock.ogg", "unlock.mp3"})
        {
            std::error_code ec;
            const std::filesystem::path file = ownAchievements() / name;
            if (const auto bytes = std::filesystem::file_size(file, ec); !ec && bytes > 0u && bytes <= 8u << 20)
                return file;
        }
        return {};
    }

    bool hasOwnUnlockSound()
    {
        loadTheme();
        return !ownUnlockSound().empty();
    }

    // The chosen sound, else the one of the game's set, else the menu's opening sound.
    static void playUnlock()
    {
        if (!IsAudioDeviceReady())
            return;
        namespace fs = std::filesystem;
        std::error_code ec;
        const int chosen = ps2HostSettings().achievementSound;
        const fs::path shipped = shippedFolder().parent_path() / "achievements";
        fs::path file = chosen == 3 ? ownUnlockSound() : shipped / (chosen == 2 ? "classic.wav" : "unlock.wav");
        if (!fs::exists(file, ec))
            file = shipped / "unlock.wav";
        if (!fs::exists(file, ec))
            file.clear();
        const fs::file_time_type time = file.empty() ? fs::file_time_type{} : fs::last_write_time(file, ec);
        if (file != g_sounds.unlockFile || time != g_sounds.unlockTime)
        {
            if (g_sounds.unlock.frameCount != 0u)
                UnloadSound(g_sounds.unlock);
            g_sounds.unlock = file.empty() ? ::Sound{} : LoadSound(file.string().c_str());
            g_sounds.unlockFile = file, g_sounds.unlockTime = time;
            std::fprintf(stderr, "[menu] achievement sound: %u frames from %s\n", g_sounds.unlock.frameCount, file.string().c_str());
        }
        loadSounds();
        const ::Sound &s = g_sounds.unlock.frameCount != 0u ? g_sounds.unlock : g_sounds.loaded[static_cast<int>(Cue::Open)];
        if (s.frameCount != 0u)
            PlaySound(s);
    }

    std::string achievementFolder()
    {
        const std::filesystem::path dir = ownAchievements();
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        if (const std::filesystem::path note = dir / "README.txt"; !std::filesystem::exists(note, ec))
            std::ofstream(note) << "Your own sound and pictures for the achievements. All are optional:\n\n"
                                   "unlock.wav      played when an achievement unlocks and Pop-up sound is set to\n"
                                   "                Your own. unlock.ogg and unlock.mp3 work too. One to three\n"
                                   "                seconds is best; 8 MB at most.\n"
                                   "<name>.png      an achievement's picture, square, 256 pixels or more. The names\n"
                                   "                are those in the achievements folder beside the game.\n\n"
                                   "A new sound is heard at the next pop-up, a new picture after a restart. Take a\n"
                                   "file out of this folder to go back to the game's own.\n";
        return dir.string();
    }

    void achievementPopup(int slot, const char *title, const char *description, const char *name, int points, double age,
                          double seconds, const char *label)
    {
        measureWindow();
        loadTheme();
        static double s_heard = -1.0; // when the pop-up last heard came up
        const double came = GetTime() - age;
        if (came > s_heard + 0.05)
        {
            s_heard = came;
            if (ps2HostSettings().achievementSound != 0)
                playUnlock();
        }
        // In from the side of its corner, a moment to read it, and out again.
        const float in = std::clamp(static_cast<float>(age / 0.40), 0.0f, 1.0f);
        const float out = std::clamp(static_cast<float>((seconds - age) / 0.35), 0.0f, 1.0f);
        const float there = (1.0f - std::pow(1.0f - in, 3.0f)) * (out * out * (3.0f - 2.0f * out));
        const float w = std::floor(490.0f * g_unit), h = std::floor(82.0f * g_unit), gap = 26.0f * g_unit;
        const int corner = ps2HostSettings().achievementPopupCorner;
        const bool atLeft = (corner & 1) != 0, atBottom = (corner & 2) != 0;
        // The picture stands out 8 units at the left, above and below.
        const float side0 = (atLeft ? 32.0f : 30.0f) * g_unit, away = (1.0f - there) * (w + 50.0f * g_unit);
        const float x = std::floor(atLeft ? side0 - away : g_w - w - side0 + away);
        const float rest = 32.0f * g_unit + (h + gap) * static_cast<float>(slot);
        const float y = std::floor(atBottom ? g_h - h - rest : rest);
        ImDrawList *draw = ImGui::GetForegroundDrawList();
        const auto shade = [&](ImU32 colour) { return faded(colour, there); };

        const float u = g_unit;
        const ImVec2 a(x, y), b(x + w, y + h);
        const auto block = [&](ImVec2 from, ImVec2 to, ImU32 colour)
        {
            const float s = 6.0f * u, t = to.y - from.y;
            const ImVec2 shape[4] = {ImVec2(from.x + s * 0.4f, from.y + t * 0.02f), ImVec2(to.x + s, from.y + t * 0.05f),
                                     ImVec2(to.x - s * 0.5f, to.y), ImVec2(from.x - s, to.y - t * 0.03f)};
            draw->AddConvexPolyFilled(shape, 4, colour);
        };
        block(ImVec2(a.x + 4.0f * u, a.y + 5.0f * u), ImVec2(b.x + 4.0f * u, b.y + 5.0f * u), shade(IM_COL32(0, 0, 0, 110)));
        block(a, b, shade(g_theme.popup));
        // The picture at the left, a little larger than the block, comes up after it.
        const float side = 98.0f * u;
        const float t = std::clamp(static_cast<float>((age - 0.20) / 0.35), 0.0f, 1.0f);
        const float grow = t <= 0.0f ? 0.0f : 1.0f + 2.2f * std::pow(t - 1.0f, 3.0f) + 1.2f * std::pow(t - 1.0f, 2.0f);
        const ImVec2 middle(a.x + side * 0.5f - 8.0f * u, a.y + h * 0.5f);
        block(a, ImVec2(a.x + side - 16.0f * u, b.y), shade(g_theme.accent));
        const Picture &shown = picture(name);
        const float half = std::floor(side * 0.5f * grow);
        if (shown.colour.id != 0 && half >= 1.0f)
        {
            draw->AddRectFilled(ImVec2(middle.x - half + 3.0f * u, middle.y - half + 4.0f * u), ImVec2(middle.x + half + 3.0f * u, middle.y + half + 4.0f * u),
                                shade(IM_COL32(0, 0, 0, 110)));
            draw->AddImage(textureId(shown.colour), ImVec2(middle.x - half, middle.y - half), ImVec2(middle.x + half, middle.y + half),
                           ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f), shade(IM_COL32_WHITE));
        }
        else if (half >= 1.0f)
            star(draw, middle, 25.0f * u * grow, shade(g_theme.accentText));

        const float left = a.x + side + 12.0f * u;
        float right = b.x - 18.0f * u;
        if (points > 0)
        {
            char worth[32];
            std::snprintf(worth, sizeof(worth), "%d", points);
            const float big = letters(30.0f), small = letters(11.0f);
            const float wide = std::max(measure(g_heading, big, worth).x, measure(g_text, small, "points").x), cx = right - wide * 0.5f;
            heading(draw, big, ImVec2(cx, a.y + h * 0.5f - 8.0f * u), shade(g_theme.accent), worth);
            draw->AddText(g_text, small, ImVec2(std::floor(cx - measure(g_text, small, "points").x * 0.5f), std::floor(a.y + h * 0.5f + 10.0f * u)),
                          shade(g_theme.textDim), "points");
            right -= wide + 14.0f * u;
        }
        const float room = right - left;
        const float above = letters(14.0f), large = fitting(g_text, letters(19.0f), room, title);
        draw->AddText(g_heading, above, ImVec2(left, std::floor(a.y + 10.0f * u)), shade(g_theme.accent), label);
        draw->AddText(g_text, large, ImVec2(left, std::floor(a.y + 26.0f * u)), shade(g_theme.text), title);
        // Two lines at most: smaller letters rather than a third.
        float about = letters(12.0f);
        while (about > 8.0f && g_text->CalcTextSizeA(about, FLT_MAX, room, description).y > 27.0f * u)
            about -= 1.0f;
        draw->AddText(g_text, about, ImVec2(left, std::floor(a.y + 50.0f * u)), shade(g_theme.textDim), description, nullptr, room);
    }

    bool toggle(const char *label, bool *value)
    {
        const Row row = beginRow(label);
        rowLabel(row, label);
        rowValue(row, *value ? "On" : "Off", true);
        if (!row.chosen && row.step == 0)
            return false;
        if (row.step != 0)
            sound(Cue::Move);
        *value = !*value;
        return true;
    }

    bool choice(const char *label, int *value, const char *const *names, int count)
    {
        const Row row = beginRow(label);
        rowLabel(row, label);
        const int click = rowValue(row, *value >= 0 && *value < count ? names[*value] : "-", true);
        const int step = click != 0 ? click : row.step;
        const int before = *value;
        if (row.step != 0)
            sound(Cue::Move);
        if (step != 0)
            *value = (*value + step + count) % count;
        else if (row.chosen && count == 2)
            *value = 1 - *value;
        if (count > 2 && openList(row, label, row.chosen && click == 0))
        {
            for (int i = 0; i < count; ++i)
            {
                if (ImGui::Selectable(names[i], i == *value))
                    *value = i;
                if (i == *value && ImGui::IsWindowAppearing())
                    ImGui::SetItemDefaultFocus();
            }
            endList();
        }
        return *value != before;
    }

    bool beginList(const char *label, const char *preview)
    {
        const Row row = beginRow(label);
        rowLabel(row, label);
        rowValue(row, preview, false);
        return openList(row, label, row.chosen);
    }

    void endList()
    {
        ImGui::EndPopup();
        ImGui::PopStyleVar(3);
        ImGui::PopID();
    }

    bool slider(const char *label, float *value, float low, float high, const char *format, bool logarithmic)
    {
        const Row row = beginRow(label);
        rowLabel(row, label);
        ImDrawList *draw = ImGui::GetWindowDrawList();
        const float right = row.b.x - 20.0f * g_unit, left = right - 270.0f * g_unit, cy = (row.a.y + row.b.y) * 0.5f;
        const float before = *value;
        const auto toPart = [&](float v)
        { return std::clamp(logarithmic ? std::log(v / low) / std::log(high / low) : (v - low) / (high - low), 0.0f, 1.0f); };
        const auto toValue = [&](float part)
        { return logarithmic ? low * std::pow(high / low, part) : low + (high - low) * part; };
        const ImGuiIO &io = ImGui::GetIO();
        if (ImGui::IsItemActive() && ImGui::GetCurrentContext()->ActiveIdSource == ImGuiInputSource_Mouse &&
            io.MouseClickedPos[0].x >= left - 12.0f * g_unit)
        {
            *value = toValue(std::clamp((io.MousePos.x - left) / (right - left), 0.0f, 1.0f));
            // Dragging sounds like the steps of the keys.
            if (std::lround(toPart(*value) * 20.0f) != std::lround(toPart(before) * 20.0f))
                sound(Cue::Move);
        }
        else if (row.step != 0)
            *value = toValue(std::clamp(toPart(*value) + 0.05f * row.step, 0.0f, 1.0f));
        if (row.step != 0 && *value != before)
            sound(Cue::Move);
        const float part = toPart(*value), x = left + (right - left) * part, t = 4.0f * g_unit;
        const ImU32 bar = rowText(row);
        draw->AddRectFilled(ImVec2(left, cy - t), ImVec2(right, cy + t), faded((bar & ~IM_COL32_A_MASK) | IM_COL32(0, 0, 0, 70), 1.0f), t);
        draw->AddRectFilled(ImVec2(left, cy - t), ImVec2(std::max(x, left + t * 2.0f), cy + t), row.lit ? bar : faded(g_theme.accent, 1.0f), t);
        draw->AddCircleFilled(ImVec2(x, cy), 8.0f * g_unit, faded(IM_COL32(20, 20, 24, 255), 1.0f), 24);
        draw->AddCircleFilled(ImVec2(x, cy), 6.0f * g_unit, faded(IM_COL32(255, 255, 255, 255), 1.0f), 24);
        draw->AddCircleFilled(ImVec2(x, cy), 2.6f * g_unit, faded(IM_COL32(20, 20, 24, 255), 1.0f), 16);
        char text[32];
        std::snprintf(text, sizeof(text), format, *value);
        const float size = letters(15.0f);
        draw->AddText(g_text, size, ImVec2(left - 18.0f * g_unit - measure(g_text, size, text).x, std::floor(cy - size * 0.6f)), bar, text);
        return *value != before;
    }

    bool action(const char *label, const char *value)
    {
        const Row row = beginRow(label);
        rowLabel(row, label);
        if (value != nullptr)
            rowValue(row, value, false);
        else
            chevron(ImVec2(row.b.x - 18.0f * g_unit, (row.a.y + row.b.y) * 0.5f), 1.0f, rowText(row));
        return row.chosen;
    }

    bool colour(const char *label, int *value, int fallback)
    {
        const Row row = beginRow(label);
        rowLabel(row, label);
        const int shown = *value >= 0 ? *value : fallback;
        const float right = row.b.x - 14.0f * g_unit;
        const ImVec2 a(right - 62.0f * g_unit, row.a.y + 9.0f * g_unit), b(right, row.b.y - 9.0f * g_unit);
        ImDrawList *draw = ImGui::GetWindowDrawList();
        draw->AddRectFilled(a, b, faded(IM_COL32((shown >> 16) & 0xFF, (shown >> 8) & 0xFF, shown & 0xFF, 255), 1.0f));
        draw->AddRect(a, b, rowText(row), 0.0f, 0, std::max(1.0f, 1.5f * g_unit));
        if (*value < 0)
        {
            const float size = letters(13.5f);
            draw->AddText(g_text, size, ImVec2(a.x - 12.0f * g_unit - measure(g_text, size, "Default").x, (row.a.y + row.b.y) * 0.5f - size * 0.6f),
                          rowText(row), "Default");
        }
        bool changed = false;
        if (openList(row, label, row.chosen))
        {
            float rgb[3] = {((shown >> 16) & 0xFF) / 255.0f, ((shown >> 8) & 0xFF) / 255.0f, (shown & 0xFF) / 255.0f};
            ImGui::SetNextItemWidth(230.0f * g_unit);
            if (ImGui::ColorPicker3("##picker", rgb, ImGuiColorEditFlags_NoSidePreview | ImGuiColorEditFlags_NoLabel | ImGuiColorEditFlags_DisplayRGB))
            {
                *value = (static_cast<int>(std::lround(rgb[0] * 255.0f)) << 16) | (static_cast<int>(std::lround(rgb[1] * 255.0f)) << 8) |
                         static_cast<int>(std::lround(rgb[2] * 255.0f));
                changed = true;
            }
            ImGui::BeginDisabled(*value < 0);
            if (ImGui::Button("Back to the default", ImVec2(230.0f * g_unit, 0.0f)))
            {
                *value = -1;
                changed = true;
            }
            ImGui::EndDisabled();
            endList();
        }
        return changed;
    }

    void help(const char *text)
    {
        if (!g_lastLit)
            return;
        if (!g_help.empty())
            g_help += ' ';
        for (const char *p = text; *p != '\0'; ++p)
            g_help += *p == '\n' ? ' ' : *p; // wrapped to the strip's width instead
    }

    void info(const char *format, ...)
    {
        char text[1024];
        va_list args;
        va_start(args, format);
        std::vsnprintf(text, sizeof(text), format, args);
        va_end(args);
        textRow(g_theme.textDim, text);
    }

    void warn(const char *format, ...)
    {
        char text[1024];
        va_list args;
        va_start(args, format);
        std::vsnprintf(text, sizeof(text), format, args);
        va_end(args);
        const float bar = 4.0f * g_unit;
        const ImVec2 at = ImGui::GetCursorScreenPos();
        textRow(g_theme.text, text);
        ImGui::GetWindowDrawList()->AddRectFilled(at, ImVec2(at.x + bar, ImGui::GetItemRectMax().y), g_theme.accent);
    }

    void beginPlain(const char *id)
    {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, g_theme.rowA);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * g_unit, 9.0f * g_unit));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.0f * g_unit, 6.0f * g_unit));
        ImGui::BeginChild(id, ImVec2(0.0f, 0.0f),
                          ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_NavFlattened);
        g_lastLit = false;
    }

    void endPlain()
    {
        ImGui::EndChild();
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor();
    }
}
#endif
