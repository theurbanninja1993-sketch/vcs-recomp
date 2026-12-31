#pragma once

// Cheats without the controller combo: the settings panel's Cheats tab
// activates a cheat with a click, and typing its word on the keyboard (like
// the PC GTAs) does the same. Either way the game's own cheat check gets the
// whole combo at once (no button presses, so nothing else reacts to them), and
// the game applies it and shows "Cheat activated". It only checks while it is
// not paused, so a cheat chosen from a menu happens on the way out.

#include <cstdint>
#include <string>

struct Ps2Cheat
{
    const char *name;  // what it does, as shown in the menu
    const char *word;  // typed on the keyboard (capital letters)
    const char *combo; // the game's PS2 buttons, comma-separated: up down left
                       // right triangle circle cross square l1 r1 l2 r2
};

// Game thread, at startup: the game's cheat list (a static table).
void ps2CheatsRegister(const Ps2Cheat *cheats, int count);
int ps2CheatsCount();
const Ps2Cheat *ps2CheatsAt(int index);

// Any thread: queue a cheat (after any already queued).
void ps2CheatsActivate(int index);
// Whether a cheat is waiting.
bool ps2CheatsBusy();

// Window thread, once per frame while the game has the keyboard: watches the
// typed letters for a cheat word.
void ps2CheatsTypedKeys();

// Window thread, each controller poll, when the controller layout is not
// Classic: the buttons held, by their Classic (PS2) positions (PS2 pad bits).
// A cheat's combo pressed this way is entered for the game as it was meant,
// so the same combos work with Modern / Custom layouts, whose remapping would
// otherwise send the game different buttons.
void ps2CheatsHostButtons(uint32_t classicButtonsDown);

// Game thread, where the game checks the pad for cheats: the next waiting
// cheat as the game's letters (T C X S U D L R, 1 = L1, 2 = R1; oldest first),
// empty when there is none or our menu is open.
std::string ps2CheatsTake();

// Pad read (Kernel/Stubs/Pad.cpp): PS2X_CHEAT_TEST, on the guest VBlank clock.
void ps2CheatsTestStep(uint64_t vsyncTick);
