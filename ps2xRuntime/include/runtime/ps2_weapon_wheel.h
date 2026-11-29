#pragma once

// Weapon wheel (Gameplay Enhancements): on foot, hold the game's weapon-cycle
// button (PS2 L2 / R2, whatever host button the layout puts there) and a
// ring of the player's weapon slots opens; point with the right stick or the
// mouse and let go to switch. A tap still cycles weapons as before.
//
// The game override registers how to read the player's slots and applies a
// chosen slot on the game thread; the wheel shares the radio wheel's
// backdrop, colours, slow motion and name font (ps2_radio_wheel.h).

#include <cstdint>

constexpr int kWeaponWheelSlots = 10;

struct Ps2WeaponSlot
{
    int type = -1;  // the game's weapon type, -1 for an empty slot
    int clip = 0;   // ammo in the clip
    int total = 0;  // ammo in all (clip included)
};

struct Ps2WeaponWheelGame
{
    int slotCount = kWeaponWheelSlots;
    // Window thread: the player's slots and the current slot; false when
    // there is no player (menus, loading).
    bool (*read)(Ps2WeaponSlot *slots, int &current) = nullptr;
    // Display name of a weapon type ("" when unknown), and whether a type
    // shows ammo (guns, thrown weapons) or not (melee).
    const char *(*name)(int type) = nullptr;
    bool (*showsAmmo)(int type) = nullptr;
    // Icon colours: body and highlight (0xRRGGBB), and whether the game's
    // default is two-tone (body + highlight) or one colour.
    int iconColour = 0xE6CA84;
    int iconHighlight = 0xFFF0C0;
    bool twoTone = false;
};

// Game thread, at startup.
void ps2WeaponWheelRegister(const Ps2WeaponWheelGame &game);
// Game thread, once per frame: the slot the player chose since the last
// call, or -1.
int ps2WeaponWheelTakeChoice();
// Any thread: a weapon type's icon (RGBA, straight alpha): the game's own
// HUD texture, the port's modern icon, or the player's own. The wheel picks
// (the player's, else a texture pack's, else modern or original as the
// "weapon_icon_style" setting says), cuts it out and recolours it.
enum class Ps2WeaponIconSource
{
    Game,
    Port,
    Player,
};
void ps2WeaponWheelSetIcon(int type, int width, int height, const uint8_t *rgba,
                           Ps2WeaponIconSource source = Ps2WeaponIconSource::Game);
// The player's own icons: <config>/weapon_icons (created), for the panel.
const char *ps2WeaponWheelPlayerIconFolder();
// Any thread: how a PCSX2 texture pack names that icon (the palette half of
// the name and the format bits; ps2_stories_xtx.h). An enabled mod with a
// matching file replaces the game's icon (an HD pack's weapon icons).
void ps2WeaponWheelSetIconModKey(int type, uint64_t clutHash, uint32_t gsBits);

// Window thread, from the pad backend once per read: whether the game's L2 /
// R2 are pressed this frame (bit 0 L2, bit 1 R2, as returned). `onFoot`:
// the wheel opens only there. Stick and mouse as for the radio wheel.
unsigned ps2WeaponWheelFilter(bool l2Down, bool r2Down, bool onFoot, float stickX, float stickY, float mouseDx,
                              float mouseDy);
bool ps2WeaponWheelOpen();
// Window thread: move the choice by mouse-wheel notches (+ clockwise).
// `mayOpen`: when closed, open it in mouse-wheel mode (no button held, closes
// itself a moment after the last notch).
void ps2WeaponWheelScroll(int steps, bool mayOpen = false);
// Window thread, in the overlay pass: the wheel over the picture rectangle.
void ps2WeaponWheelDraw(float x, float y, float w, float h);
// The registered game's icon defaults, for the settings panel.
bool ps2WeaponWheelDefaultIconColours(int &colour, int &highlight, bool &twoTone);
