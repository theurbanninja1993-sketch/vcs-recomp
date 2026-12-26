// The mission retry screen (owner design, 2026-12-01): background art, the
// question in the owner's font, and two slanted boxes, Cancel and Confirm, one
// highlighted. Keys, pad and mouse choose; nothing times out.

#include "runtime/ps2_retry_screen.h"
#include "runtime/ps2_pad.h"
#include "runtime/ps2_platform.h"

#include "raylib.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#if defined(__linux__)
// See ps2_pad.cpp: <linux/input.h> can shadow raylib's key names.
#undef KEY_ENTER
#undef KEY_SPACE
#undef KEY_LEFT
#undef KEY_RIGHT
#undef KEY_A
#undef KEY_D
#undef KEY_BACKSPACE
#endif

namespace
{
    std::atomic<bool> g_open{false};
    std::atomic<int> g_choice{0};
    int g_selected = 1; // 0 Cancel, 1 Confirm
    uint16_t g_lastButtons = 0xFFFFu;
    bool g_justOpened = false;
    std::atomic<Ps2RetryCloseHook> g_closeHook{nullptr};
    std::mutex g_soundMutex;
    std::vector<int> g_sounds;
    void queueSound(int s)
    {
        std::lock_guard<std::mutex> lock(g_soundMutex);
        if (g_sounds.size() < 8)
            g_sounds.push_back(s);
    }

    struct Glyph
    {
        Rectangle src;
        int yOffset; // from the capital line's top, in sheet pixels
        int advance;
    };
    struct Art
    {
        bool tried = false;
        Texture2D background{}, cancel{}, confirm{}, font{};
        Texture2D cancelEdge{}, confirmEdge{}; // white silhouettes: the highlight
        Glyph glyphs[128]{};
        bool hasGlyph[128]{};
        int cap = 0;
    } g_art;

    Texture2D loadTexture(const std::filesystem::path &path)
    {
        std::error_code ec;
        if (!std::filesystem::exists(path, ec))
            return Texture2D{};
        Texture2D t = LoadTexture(path.string().c_str());
        if (t.id != 0)
            SetTextureFilter(t, TEXTURE_FILTER_BILINEAR);
        return t;
    }
    // The button's shape in white (its alpha kept), drawn a little larger
    // behind the selected one as an outline that follows the slant.
    Texture2D loadSilhouette(const std::filesystem::path &path)
    {
        std::error_code ec;
        if (!std::filesystem::exists(path, ec))
            return Texture2D{};
        Image image = LoadImage(path.string().c_str());
        ImageFormat(&image, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
        auto *p = static_cast<unsigned char *>(image.data);
        for (int i = 0; i < image.width * image.height; ++i)
            p[i * 4] = p[i * 4 + 1] = p[i * 4 + 2] = 255;
        Texture2D t = LoadTextureFromImage(image);
        UnloadImage(image);
        if (t.id != 0)
            SetTextureFilter(t, TEXTURE_FILTER_BILINEAR);
        return t;
    }

    void loadArt()
    {
        if (g_art.tried)
            return;
        g_art.tried = true;
        for (const std::filesystem::path &base : {ps2ConfigDirectory() / "retry", ps2ExecutableDirectory() / "retry"})
        {
            std::error_code ec;
            if (!std::filesystem::exists(base / "retry_font.txt", ec))
                continue;
            g_art.background = loadTexture(base / "retry_background.jpg");
            g_art.cancel = loadTexture(base / "retry_button_cancel.png");
            g_art.confirm = loadTexture(base / "retry_button_confirm.png");
            g_art.cancelEdge = loadSilhouette(base / "retry_button_cancel.png");
            g_art.confirmEdge = loadSilhouette(base / "retry_button_confirm.png");
            g_art.font = loadTexture(base / "retry_font.png");
            if (FILE *f = std::fopen((base / "retry_font.txt").string().c_str(), "r"))
            {
                char line[256];
                while (std::fgets(line, sizeof(line), f))
                {
                    int code, x, y, w, h, yo, adv;
                    if (std::sscanf(line, "cap %d", &g_art.cap) == 1)
                        continue;
                    if (std::sscanf(line, "%d %d %d %d %d %d %d", &code, &x, &y, &w, &h, &yo, &adv) == 7 && code > 32 &&
                        code < 128 && !g_art.hasGlyph[code])
                    {
                        g_art.glyphs[code] = Glyph{Rectangle{float(x), float(y), float(w), float(h)}, yo, adv};
                        g_art.hasGlyph[code] = true;
                    }
                }
                std::fclose(f);
            }
            std::fprintf(stderr, "[retry] screen art from %s\n", base.string().c_str());
            return;
        }
        std::fprintf(stderr, "[retry] no retry/ art beside the runner: plain screen\n");
    }

    // Text in the sheet font, `capPx` tall capitals, centred on cx; the
    // overlay font when the sheet is missing.
    float textWidth(const std::string &text, float capPx)
    {
        if (g_art.font.id == 0 || g_art.cap <= 0)
            return float(MeasureText(text.c_str(), int(capPx * 1.4f)));
        const float s = capPx / float(g_art.cap);
        float w = 0.0f;
        for (unsigned char c : text)
            w += (c < 128 && g_art.hasGlyph[c]) ? g_art.glyphs[c].advance * s : g_art.cap * 0.32f * s;
        return w;
    }
    void drawText(const std::string &text, float cx, float top, float capPx, Color colour)
    {
        if (g_art.font.id == 0 || g_art.cap <= 0)
        {
            const int size = int(capPx * 1.4f);
            DrawText(text.c_str(), int(cx - MeasureText(text.c_str(), size) / 2.0f), int(top), size, colour);
            return;
        }
        const float s = capPx / float(g_art.cap);
        float x = cx - textWidth(text, capPx) / 2.0f;
        for (unsigned char c : text)
        {
            if (c < 128 && g_art.hasGlyph[c])
            {
                const Glyph &g = g_art.glyphs[c];
                // A soft shadow, as in the mock.
                const Rectangle dst{x, top + g.yOffset * s, g.src.width * s, g.src.height * s};
                DrawTexturePro(g_art.font, g.src, Rectangle{dst.x + 2.0f * s * 4, dst.y + 2.0f * s * 4, dst.width, dst.height},
                               Vector2{0, 0}, 0.0f, Color{0, 0, 0, static_cast<unsigned char>(colour.a * 0.55f)});
                DrawTexturePro(g_art.font, g.src, dst, Vector2{0, 0}, 0.0f, colour);
                x += g.advance * s;
            }
            else
                x += g_art.cap * 0.32f * s;
        }
    }
}

void ps2RetryScreenOpen()
{
    g_choice.store(0);
    g_open.store(true);
}

bool ps2RetryScreenIsOpen() { return g_open.load(); }

int ps2RetryScreenTakeChoice() { return g_choice.exchange(0); }

void ps2RetryScreenSetCloseHook(Ps2RetryCloseHook hook) { g_closeHook.store(hook); }

int ps2RetryScreenTakeSound()
{
    std::lock_guard<std::mutex> lock(g_soundMutex);
    if (g_sounds.empty())
        return 0;
    const int s = g_sounds.front();
    g_sounds.erase(g_sounds.begin());
    return s;
}

namespace
{
    std::atomic<bool> g_curtainUp{false};
    double g_curtainFadeFrom = -1.0;
}

void ps2CurtainSet(bool up) { g_curtainUp.store(up); }

static void drawCurtain()
{
    const double now = GetTime();
    float alpha = 0.0f;
    if (g_curtainUp.load())
    {
        alpha = 1.0f;
        g_curtainFadeFrom = now;
    }
    else if (g_curtainFadeFrom >= 0.0)
    {
        alpha = 1.0f - static_cast<float>((now - g_curtainFadeFrom) / 0.5);
        if (alpha <= 0.0f)
            g_curtainFadeFrom = -1.0;
    }
    if (alpha > 0.0f)
        DrawRectangle(0, 0, GetScreenWidth(), GetScreenHeight(), Color{0, 0, 0, static_cast<unsigned char>(255.0f * std::min(alpha, 1.0f))});
}

void ps2RetryScreenDraw()
{
    drawCurtain();
    if (!g_open.load())
    {
        g_justOpened = true;
        return;
    }
    loadArt();
    if (g_justOpened)
    {
        g_justOpened = false;
        g_selected = 1;
        g_lastButtons = ps2PadButtons(); // a button held from play does not choose
    }
    const float W = float(GetScreenWidth()), H = float(GetScreenHeight());

    // Background: the art covering the window (cropped, not stretched), dark
    // without it.
    DrawRectangle(0, 0, int(W), int(H), BLACK);
    if (g_art.background.id != 0)
    {
        const float tw = float(g_art.background.width), th = float(g_art.background.height);
        const float scale = std::max(W / tw, H / th);
        const float sw = W / scale, sh = H / scale;
        DrawTexturePro(g_art.background, Rectangle{(tw - sw) / 2.0f, (th - sh) / 2.0f, sw, sh}, Rectangle{0, 0, W, H},
                       Vector2{0, 0}, 0.0f, WHITE);
    }

    // The question (the mock: two lines centred a little above the middle).
    const float cap = H * 0.036f;
    drawText("Mission Failed!", W / 2.0f, H * 0.335f, cap, WHITE);
    drawText("Retry From the Beginning of the Mission?", W / 2.0f, H * 0.39f, cap, WHITE);

    // The two boxes, side by side below.
    const float bw = W * 0.295f;
    const float bh = g_art.cancel.id != 0 ? bw * float(g_art.cancel.height) / float(g_art.cancel.width) : bw * 0.245f;
    const float by = H * 0.585f;
    const Rectangle boxes[2] = {Rectangle{W * 0.5f - bw - W * 0.004f, by, bw, bh}, Rectangle{W * 0.5f + W * 0.004f, by, bw, bh}};
    const char *labels[2] = {"Cancel", "Confirm"};

    // Input: mouse hover / click, keys, pad (edges of the raw pad, which the
    // game does not see while this is open).
    const int selectedBefore = g_selected;
    const Vector2 mouse = GetMousePosition();
    static Vector2 s_lastMouse{-1, -1};
    const bool mouseMoved = mouse.x != s_lastMouse.x || mouse.y != s_lastMouse.y;
    s_lastMouse = mouse;
    int clicked = -1;
    for (int i = 0; i < 2; ++i)
        if (CheckCollisionPointRec(mouse, boxes[i]))
        {
            if (mouseMoved)
                g_selected = i;
            if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT))
                clicked = i;
        }
    // The pad as the game would see it - but a mouse button can be mapped to a
    // pad button (left click = attack = Circle, which is Cancel here), so the
    // pad's buttons do not count while a mouse button is held or just was
    // (owner run: a click on Confirm cancelled).
    static int s_mouseQuiet = 0;
    if (IsMouseButtonDown(MOUSE_BUTTON_LEFT) || IsMouseButtonDown(MOUSE_BUTTON_RIGHT) ||
        IsMouseButtonDown(MOUSE_BUTTON_MIDDLE))
        s_mouseQuiet = 20;
    else if (s_mouseQuiet > 0)
        --s_mouseQuiet;
    const uint16_t buttons = ps2PadButtons();
    auto pressed = [&](uint16_t bit)
    { return s_mouseQuiet == 0 && (buttons & bit) == 0u && (g_lastButtons & bit) != 0u; };
    if (IsKeyPressed(KEY_LEFT) || IsKeyPressed(KEY_A) || pressed(0x0080u))
        g_selected = 0;
    if (IsKeyPressed(KEY_RIGHT) || IsKeyPressed(KEY_D) || pressed(0x0020u))
        g_selected = 1;
    int choice = 0;
    if (clicked >= 0)
        choice = clicked == 1 ? 1 : -1;
    else if (IsKeyPressed(KEY_ENTER) || IsKeyPressed(KEY_SPACE) || pressed(0x4000u))
        choice = g_selected == 1 ? 1 : -1;
    else if (IsKeyPressed(KEY_BACKSPACE) || pressed(0x2000u) || pressed(0x1000u)) // Circle, which sends Triangle in menus
        choice = -1;
    g_lastButtons = buttons;
    if (g_selected != selectedBefore)
        queueSound(1);
    if (choice != 0)
        queueSound(choice > 0 ? 2 : 3);

    for (int i = 0; i < 2; ++i)
    {
        const bool on = g_selected == i;
        const Texture2D &t = i == 0 ? g_art.cancel : g_art.confirm;
        const Texture2D &edge = i == 0 ? g_art.cancelEdge : g_art.confirmEdge;
        const Color tint = on ? Color{255, 255, 255, 255} : Color{165, 165, 165, 230};
        if (on && edge.id != 0)
        {
            const float g = std::max(3.0f, H * 0.0045f); // outline thickness
            DrawTexturePro(edge, Rectangle{0, 0, float(edge.width), float(edge.height)},
                           Rectangle{boxes[i].x - g, boxes[i].y - g, bw + 2 * g, bh + 2 * g}, Vector2{0, 0}, 0.0f,
                           Color{235, 235, 235, 230});
        }
        if (t.id != 0)
            DrawTexturePro(t, Rectangle{0, 0, float(t.width), float(t.height)}, boxes[i], Vector2{0, 0}, 0.0f, tint);
        else
        {
            DrawRectangleRec(boxes[i], on ? Color{40, 16, 18, 240} : Color{20, 8, 10, 220});
            if (on)
                DrawRectangleLinesEx(boxes[i], std::max(2.0f, H * 0.003f), Color{235, 235, 235, 220});
        }
        drawText(labels[i], boxes[i].x + bw / 2.0f, boxes[i].y + bh / 2.0f - cap * 0.5f, cap * 0.95f,
                 on ? WHITE : Color{120, 135, 150, 255});
    }

    if (choice != 0)
    {
        g_choice.store(choice);
        g_open.store(false);
        if (Ps2RetryCloseHook hook = g_closeHook.load())
            hook(choice);
    }
}
