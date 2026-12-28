#pragma once
// The settings menu's look: a full-window picture, a list at the left, tabs and
// striped rows at the right. Only drawing and choosing; the settings themselves
// are in ps2_debug_panel.cpp. The art and the colours come with the game
// (games/<game>/menu, beside the runner); without them the menu is plain.
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
#include "imgui.h"

#include <string>

namespace ps2menu
{
    void initialize(); // after rlImGuiSetup: the fonts
    void shutdown();   // before the GL context goes

    // The game's own menu sounds. Choosing and moving are heard by themselves;
    // these are for what only the caller knows. One a frame, the later one wins.
    enum class Cue { Move, Select, Back, Open };
    void sound(Cue cue);
    void soundNow(Cue cue); // outside begin / end

    // The player's own pictures (logo, character, background): the folder, made
    // with a note in it, and reading them again.
    std::string artFolder();
    bool hasOwnUnlockSound();
    std::string achievementFolder(); // the same for achievements: unlock.wav and pictures
    void reloadArt();
    bool hasOwnLogo();
    bool hasCharacter();

    float unit(); // one pixel of a 1280 x 720 design
    ImFont *textFont();

    // The left stick moves like the D-pad. Before rlImGuiBegin, every frame.
    void feedStick(int pad);

    // The whole screen; everything below goes between the two.
    void begin(bool keyboardNavigation);
    void end();

    // The list at the left. `page` is the open page, -1 for none (the title
    // page, with the character). Returns the entry that was chosen, or -1.
    int list(const char *const *names, int count, int page);
    // The tabs of the open page; returns the one that is open now.
    int tabs(const char *const *names, int count, int current);
    // The rows go between these; `id` keeps each page's own scroll position.
    void beginRows(const char *id);
    void endRows();
    void focusRows(); // the pad's cursor goes to the first row
    void focusList(bool opening = false); // ...and back to the list
    bool rowsHaveFocus();
    // The strip at the bottom: what the pointed at row does, else `idle`.
    void helpStrip(const char *idle);

    // Rows. All return true when the value was changed (or the row chosen).
    void section(const char *name);
    bool toggle(const char *label, bool *value);
    bool choice(const char *label, int *value, const char *const *names, int count);
    bool slider(const char *label, float *value, float low, float high, const char *format, bool logarithmic = false);
    bool action(const char *label, const char *value = nullptr);
    // 0xRRGGBB, or -1 for the game's own colour (`fallback`).
    bool colour(const char *label, int *value, int fallback);
    // A row that opens a list of the caller's own items (ImGui::Selectable...).
    bool beginList(const char *label, const char *preview);
    void endList();
    // About the row before: shown in the strip while that row is pointed at.
    void help(const char *text);
    // The achievements page: how far the set is, and one achievement (a row that
    // only shows; `progress` is "n/m" or empty). `picture` is achievements/<picture>.png
    // beside the runner, or the player's own in config/achievements/<game>; without one, a star.
    void achievementSummary(int unlocked, int total, int points, int totalPoints);
    void achievement(const char *title, const char *description, const char *picture, int points, bool unlocked,
                     const char *progress);
    // An unlock over the game (between rlImGuiBegin and rlImGuiEnd, menu open or
    // not), in the corner the player chose; `slot` counts from that corner's edge.
    // Its sound comes with its first draw.
    void achievementPopup(int slot, const char *title, const char *description, const char *picture, int points,
                          double age, double seconds, const char *heading = "Achievement unlocked");
    // A section's name with something at its right.
    void section(const char *name, const char *note);
    // Lines of their own among the rows.
    void info(const char *format, ...) IM_FMTARGS(1);
    void warn(const char *format, ...) IM_FMTARGS(1);
    // Ordinary ImGui items on the rows' background.
    void beginPlain(const char *id);
    void endPlain();
}
#endif
