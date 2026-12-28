#ifndef PS2_PROMPT_ART_H
#define PS2_PROMPT_ART_H

#include <cstddef>
#include <string>
#include <vector>

// Which game's art the prompt tables describe. Each PS2 title uploads its own
// textures, so the replacement keys differ per game and the tables live where
// the game's identity is known (game_overrides.cpp), not here.
struct Ps2PromptTextureArt
{
    const char *fileName; // <tex0hash>-<cluthash>-<tex0bits>.png as the dump names it
    int ps2Button;
};

struct Ps2PromptSheetCell
{
    int x, y, w, h;
    int ps2Button;
};

// One font atlas whose cells hold button glyphs (the HUD tutorial prompts).
struct Ps2PromptSheetArt
{
    const char *fileName;
    const Ps2PromptSheetCell *cells;
    size_t cellCount;
};

struct Ps2PromptArtTables
{
    const Ps2PromptTextureArt *textures;
    size_t textureCount;
    const Ps2PromptSheetArt *sheets;
    size_t sheetCount;
};

// Selects the tables for the running game. Called once from the game override
// that matches the disc (Vice City's are the built-in default, so only the
// other titles need to call this). Passing null restores the default.
void ps2PromptArtSetTables(const Ps2PromptArtTables *tables);

// Runtime-generated prompt art.
//
// The shipped prompts/<set>/ textures are baked by the Python tools with the
// classic bindings. This module regenerates the prompt textures so they
// follow the live bindings instead:
//  - the keyboard set's keycaps are labelled with the bound keys;
//  - the controller sets' glyphs show the host button that currently reaches
//    each PS2 button (Classic / Modern / Custom layouts and the on-foot /
//    in-vehicle contexts included).
// The art is written to <config>/ps2recomp/prompts_rt/<set>/ and picked up
// by the prompt loader, which reads that folder after the shipped
// prompts/<set>/ files (last wins). Rewrites are debounced while bindings
// and the pad context settle.
std::string ps2PromptArtDirectory();

// One prompt picture of `set` as RGBA, `size` pixels square, for the settings
// menu: a controller button (ps2controls::PadA...), or for the keyboard set the
// key bound to an action (ps2controls::ActionId). Empty for an unknown set.
// Main thread, with the window open.
std::vector<unsigned char> ps2PromptArtPreview(const std::string &set, int buttonOrAction, int size);

// Regenerates the runtime art when the drawn result would change. Returns
// true when files were (re)written and the replacement index needs a refresh.
bool ps2PromptArtRefreshIfNeeded();

// The pad context the art is drawn for. The pad backend sets the predicted
// context on a fresh Start press (the game's pause flag only becomes visible
// next frame, which used to leave one frame of gameplay keys on the map);
// -1 follows the real pad context again.
void ps2PromptArtSetContext(int context);

#endif
