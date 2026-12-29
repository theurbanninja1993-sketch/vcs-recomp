#pragma once
// What the setup window draws beyond the settings menu's own parts.
#include "runtime/ps2_menu_style.h"

#include <filesystem>

namespace ps2menu
{
    // Where the look comes from: games/<game>, with menu/ and achievements/ in it.
    void useGameFolder(const std::filesystem::path &folder);
    // The large line at the top: `fraction` below 0 draws no bar.
    enum class Mark { Disc, Work, Ready, Problem };
    void card(Mark mark, const char *title, const char *note, float fraction, const char *right = nullptr);
    // One line of a list that only shows how far it is.
    enum class State { Waiting, Now, Done, Problem };
    void line(State state, const char *title, const char *description, const char *right = nullptr);
}
