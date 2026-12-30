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
    // Free places in the atlas for the other keys and buttons the help texts
    // name (ps2PromptHelpSlot); ps2Button is unused.
    const Ps2PromptSheetCell *keyCells = nullptr;
    size_t keyCellCount = 0;
};

struct Ps2PromptArtTables
{
    const Ps2PromptTextureArt *textures;
    size_t textureCount;
    const Ps2PromptSheetArt *sheets;
    size_t sheetCount;
    float cellWidth = 1.0f; // how wide the text's cells are drawn for their height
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

// Pictures of a stick to move, not to click: the left one, the right one, the
// left one to the sides or up and down, the right one up, down. Numbered after the host buttons.
enum Ps2StickPicture
{
    kPs2StickLeft = 16,
    kPs2StickRight,
    kPs2StickLeftSides,
    kPs2StickLeftUpDown,
    kPs2StickRightUp,
    kPs2StickRightDown,
    kPs2StickPicturesEnd
};

// The games only have pictures of the face buttons and write the others out
// ("L2 button"). The atlases' free cells get the rest: a keycap for every key
// the help texts name (steering, horn, ...), or the controller's shoulders and
// sticks. Which cell shows `wanted` - a ps2controls::ActionId for the keyboard
// set, a host button (PadLB...) or Ps2StickPicture for the others - or -1 while none does.
int ps2PromptHelpSlot(const std::string &set, int wanted);
// Another number whenever the cells show other pictures.
int ps2PromptHelpDrawn();
// The free cells of the running game's first atlas.
const Ps2PromptSheetCell *ps2PromptHelpCells(size_t &count);

// Regenerates the runtime art when the drawn result would change. Returns
// true when files were (re)written and the replacement index needs a refresh.
bool ps2PromptArtRefreshIfNeeded();

// The pad context the art is drawn for. The pad backend sets the predicted
// context on a fresh Start press (the game's pause flag only becomes visible
// next frame, which used to leave one frame of gameplay keys on the map);
// -1 follows the real pad context again.
void ps2PromptArtSetContext(int context);

#endif
