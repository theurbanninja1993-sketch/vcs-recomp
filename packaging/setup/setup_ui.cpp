// The settings menu's drawing, and two parts of its kind for the setup window.
// Included whole, not linked: the parts use its colours, letters and shapes, which
// are its own business and nobody else's.
#include "../../ps2xRuntime/src/lib/ps2_menu_style.cpp"

#include "setup_ui.h"

// What the menu asks the game for, answered without one.
namespace
{
    std::filesystem::path g_folder;
}
PS2HostSettings::PS2HostSettings() { menuSounds = false, achievementSound = false, achievementPopupCorner = 2; }
PS2HostSettings &ps2HostSettings()
{
    static PS2HostSettings settings;
    return settings;
}
std::filesystem::path ps2ConfigDirectory() { return g_folder / "none"; }
std::filesystem::path ps2ExecutableDirectory() { return g_folder; }
const PS2Runtime::IoPaths &PS2Runtime::getIoPaths()
{
    static PS2Runtime::IoPaths paths;
    return paths;
}
namespace ps2_vag
{
    bool decode(const uint8_t *, uint32_t, std::vector<int16_t> &, uint32_t &) { return false; }
}

namespace ps2menu
{
    void useGameFolder(const std::filesystem::path &folder) { g_folder = folder; }

    namespace
    {
        void tick(ImDrawList *draw, ImVec2 c, float r, ImU32 colour)
        {
            const ImVec2 p[3] = {ImVec2(c.x - r * 0.75f, c.y + r * 0.05f), ImVec2(c.x - r * 0.15f, c.y + r * 0.62f), ImVec2(c.x + r * 0.85f, c.y - r * 0.6f)};
            draw->AddPolyline(p, 3, colour, 0, std::max(2.0f, r * 0.3f));
        }

        void mark(ImDrawList *draw, Mark what, ImVec2 c, float r, ImU32 colour, ImU32 hole)
        {
            switch (what)
            {
            case Mark::Disc:
                draw->AddCircleFilled(c, r, colour, 48);
                draw->AddCircle(c, r * 0.68f, hole, 48, std::max(1.0f, r * 0.05f));
                draw->AddCircleFilled(c, r * 0.30f, hole, 32);
                break;
            case Mark::Work:
            {
                // A cog, turning.
                const float turn = static_cast<float>(std::fmod(GetTime() * 0.7, 6.2832));
                for (int i = 0; i < 8; ++i)
                {
                    const float a = turn + 0.7854f * i, w = 0.20f;
                    const auto at = [&](float angle, float d) { return ImVec2(c.x + std::cos(angle) * d, c.y + std::sin(angle) * d); };
                    draw->AddQuadFilled(at(a - w * 1.25f, r * 0.7f), at(a - w * 0.8f, r), at(a + w * 0.8f, r), at(a + w * 1.25f, r * 0.7f), colour);
                }
                draw->AddCircleFilled(c, r * 0.76f, colour, 40);
                draw->AddCircleFilled(c, r * 0.32f, hole, 32);
                break;
            }
            case Mark::Ready:
            {
                const ImVec2 p[3] = {ImVec2(c.x - r * 0.62f, c.y - r * 0.9f), ImVec2(c.x + r * 0.95f, c.y), ImVec2(c.x - r * 0.62f, c.y + r * 0.9f)};
                draw->AddTriangleFilled(p[0], p[1], p[2], colour);
                break;
            }
            case Mark::Problem:
                draw->AddRectFilled(ImVec2(c.x - r * 0.17f, c.y - r * 0.95f), ImVec2(c.x + r * 0.17f, c.y + r * 0.35f), colour);
                draw->AddCircleFilled(ImVec2(c.x, c.y + r * 0.75f), r * 0.21f, colour, 20);
                break;
            }
        }
    }

    void card(Mark what, const char *title, const char *note, float fraction, const char *right)
    {
        const float h = std::floor((fraction >= 0.0f ? 104.0f : 88.0f) * g_unit), w = ImGui::GetContentRegionAvail().x;
        const ImVec2 at = ImGui::GetCursorScreenPos();
        ImDrawList *draw = ImGui::GetWindowDrawList();
        draw->AddRectFilled(at, ImVec2(at.x + w, at.y + h), g_theme.tab);
        const float side = 58.0f * g_unit;
        const ImVec2 a(at.x + 18.0f * g_unit, at.y + (h - side) * 0.5f);
        slantedBlock(draw, a, ImVec2(a.x + side, a.y + side), g_theme.accent);
        mark(draw, what, ImVec2(a.x + side * 0.5f, a.y + side * 0.5f), side * 0.32f, g_theme.accentText, g_theme.accent);
        const float left = a.x + side + 22.0f * g_unit, edge = at.x + w - 18.0f * g_unit;
        float room = edge - left;
        const float small = letters(14.0f);
        if (right != nullptr && *right != '\0')
        {
            const ImVec2 box = measure(g_text, small, right);
            draw->AddText(g_text, small, ImVec2(edge - box.x, at.y + 20.0f * g_unit), g_theme.textDim, right);
            room -= box.x + 16.0f * g_unit;
        }
        const float big = fitting(g_heading, letters(25.0f), room, title);
        draw->AddText(g_heading, big, ImVec2(left, at.y + 14.0f * g_unit), g_theme.text, title);
        float about = small;
        const float tall = fraction >= 0.0f ? 20.0f * g_unit : 38.0f * g_unit;
        while (about > 9.0f && g_text->CalcTextSizeA(about, FLT_MAX, edge - left, note).y > tall)
            about -= 1.0f;
        draw->AddText(g_text, about, ImVec2(left, at.y + 47.0f * g_unit), g_theme.textDim, note, nullptr, edge - left);
        if (fraction >= 0.0f)
            bar(draw, ImVec2(left, at.y + 75.0f * g_unit), ImVec2(edge, at.y + 85.0f * g_unit), std::clamp(fraction, 0.0f, 1.0f),
                (g_theme.textDim & ~IM_COL32_A_MASK) | IM_COL32(0, 0, 0, 70), g_theme.accent);
        ImGui::Dummy(ImVec2(w, h));
        g_lastLit = false;
    }

    void line(State state, const char *title, const char *description, const char *right)
    {
        const float h = std::floor(50.0f * g_unit), w = ImGui::GetContentRegionAvail().x;
        const ImVec2 at = ImGui::GetCursorScreenPos();
        ImDrawList *draw = ImGui::GetWindowDrawList();
        draw->AddRectFilled(at, ImVec2(at.x + w, at.y + h), (g_row & 1) ? g_theme.rowB : g_theme.rowA);
        ++g_row;
        const float side = 32.0f * g_unit;
        const ImVec2 a(std::floor(at.x + 14.0f * g_unit), std::floor(at.y + (h - side) * 0.5f)), b(a.x + side, a.y + side);
        const ImVec2 c((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f);
        const ImU32 faint = (g_theme.textDim & ~IM_COL32_A_MASK) | IM_COL32(0, 0, 0, 55);
        draw->AddRectFilled(a, b, state == State::Waiting ? faint : g_theme.accent);
        if (state == State::Done)
            tick(draw, c, side * 0.3f, g_theme.accentText);
        else if (state == State::Problem)
            mark(draw, Mark::Problem, c, side * 0.3f, g_theme.accentText, g_theme.accent);
        else if (state == State::Now)
            mark(draw, Mark::Work, c, side * 0.36f, g_theme.accentText, g_theme.accent);
        const float left = b.x + 16.0f * g_unit, edge = at.x + w - 16.0f * g_unit, small = letters(12.5f);
        float room = edge - left;
        if (right != nullptr && *right != '\0')
        {
            const ImVec2 box = measure(g_text, small, right);
            draw->AddText(g_text, small, ImVec2(edge - box.x, std::floor(at.y + (h - box.y) * 0.5f)), g_theme.textDim, right);
            room -= box.x + 16.0f * g_unit;
        }
        const ImU32 name = state == State::Waiting ? g_theme.textDim : g_theme.text;
        draw->AddText(g_text, fitting(g_text, letters(15.0f), room, title), ImVec2(left, std::floor(at.y + 7.0f * g_unit)), name, title);
        draw->AddText(g_text, fitting(g_text, small, room, description), ImVec2(left, std::floor(at.y + 27.0f * g_unit)), g_theme.textDim, description);
        ImGui::Dummy(ImVec2(w, h));
        g_lastLit = false;
    }
}
