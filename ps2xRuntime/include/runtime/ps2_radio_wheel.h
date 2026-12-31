#pragma once

// Radio wheel (Gameplay Enhancements): in a vehicle, hold the game's
// next-station button (L1) and a wheel of the stations opens; point with the
// right stick or the mouse and let go to tune. A tap still steps to the next
// station as before (the press is held back until it is known to be a tap).
//
// The game override registers its stations (in the game's own order) and
// applies a chosen entry on the game thread; the pad backend and the overlay
// (window thread) do the rest. Entries are the stations 0..count-1, then
// Custom Soundtracks (the music folder), then Radio Off.

#include <cstdint>

struct Ps2RadioWheelGame
{
    const char *const *stations = nullptr; // display names, the game's station order
    int count = 0;
    // The entry currently tuned (station index, or kRadioWheelCustom /
    // kRadioWheelOff), or -1 when unknown. Read on the window thread.
    int (*current)() = nullptr;
    unsigned char tint[3] = {120, 60, 170}; // over the blurred picture while open
    unsigned char accent[3] = {230, 90, 158}; // the pointed-at station's ring and name (VCS pink)
    // Short game name for the station icon cache (config/radio_icons/<key>/),
    // or nullptr when the game gives no icons.
    const char *iconKey = nullptr;
};
constexpr int kRadioWheelCustom = 1000;
constexpr int kRadioWheelOff = 1001;

// Game thread, at startup.
void ps2RadioWheelRegister(const Ps2RadioWheelGame &game);
// Game thread: whether the vehicle has a radio at all. Without one the wheel
// stays shut and L1 is the game's.
void ps2RadioWheelSetAvailable(bool available);
// Game thread, once per frame: the entry the player chose since the last
// call (station index, kRadioWheelCustom or kRadioWheelOff), or -1.
int ps2RadioWheelTakeChoice();
// Any thread: choose an entry as if picked on the wheel; and the entry tuned
// now (see Ps2RadioWheelGame::current), -1 when unknown.
void ps2RadioWheelChoose(int entry);
int ps2RadioWheelCurrent();
// Game thread: have the pad play one press of L1 to the game (VCS applies a
// choice in its own station-change handler, which runs on that press).
void ps2RadioWheelRequestTap();
// Any thread: a station's icon, decoded by the game override from the game's
// own texture (RGBA, 8 bits per channel, straight alpha), for the wheel; it
// is also saved to the icon cache, so later sessions have it from the start.
void ps2RadioWheelSetIcon(int station, int width, int height, const uint8_t *rgba);
// Any thread: a mod's replacement for a station's icon (null clears it). It
// is drawn in place of the game's icon while set and never cached, so
// disabling the mod brings the original back.
void ps2RadioWheelSetIconOverride(int station, int width, int height, const uint8_t *rgba);
// Any thread: how a texture-pack mod would name the station's icon (the
// palette half of the PCSX2 name and the format bits; see
// ps2_stories_xtx.h). An enabled mod with a matching file replaces the icon.
void ps2RadioWheelSetIconModKey(int station, uint64_t clutHash, uint32_t gsBits);
// One glyph of a bitmap font sheet: its box on the sheet, its offset from
// the line's top, and the space before and after it (negative: overlap, as
// joined script letters do).
struct Ps2RadioWheelGlyph
{
    char c;
    uint16_t x, y, w, h;
    int8_t yOffset, padLeft, padRight;
};
// Any thread: the font for the station name in the middle (the game's own
// radio font, decoded from its files). Without one the overlay's default
// font is used. `glyphs` must outlive the program (a static table);
// `lineHeight` and `spaceAdvance` are in sheet pixels; `size` scales the
// drawn text (1 = a line about a tenth of the screen height).
void ps2RadioWheelSetFont(int width, int height, const uint8_t *rgba, const Ps2RadioWheelGlyph *glyphs,
                          int glyphCount, int lineHeight, int spaceAdvance, float size = 1.0f);
// The registered game's own colours (0xRRGGBB), for the settings panel's
// "default" buttons; false when no game has registered a wheel.
bool ps2RadioWheelDefaultColours(int &tint, int &accent);
// Shared with the weapon wheel: the wheels' colours (the settings, else the
// game's), and the large name in the middle (the game's radio font) with an
// optional smaller line under it. Window thread.
void ps2WheelColours(unsigned char tint[3], unsigned char accent[3]);
void ps2WheelDrawCentreName(const char *name, const char *sub, float cx, float cy, float unit, float maxWidth);
// Whether the icon cache already holds every station's icon.
bool ps2RadioWheelIconsCached();

// Window thread, from the pad backend once per read: whether the game's L1
// is pressed this frame. `l1Down` is what the host input asks for; `driving`
// whether the player is in a vehicle (the wheel only opens there); the
// right stick (-1..1) and the mouse motion since the last call point.
bool ps2RadioWheelFilterL1(bool l1Down, bool driving, float stickX, float stickY, float mouseDx, float mouseDy);
// Window thread: move the choice by mouse-wheel notches (+ clockwise).
void ps2RadioWheelScroll(int steps, bool mayOpen = false);
bool ps2RadioWheelOpen();

// Window thread, in the overlay pass: the wheel over the picture rectangle.
void ps2RadioWheelDraw(float x, float y, float w, float h);
// Window thread, right after the picture is drawn: while the wheel is open,
// the picture again, blurred and tinted, over it. `texture` is a raylib
// Texture2D, `src` / `dst` raylib Rectangles (as used for the picture).
struct Texture;
struct Rectangle;
void ps2RadioWheelDrawBackdrop(const Texture &texture, const Rectangle &src, const Rectangle &dst);
