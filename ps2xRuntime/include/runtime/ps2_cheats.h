#pragma once

// Cheats without the controller combo: the settings panel's Cheats tab
// activates a cheat with a click, and typing its word on the keyboard (like
// the PC GTAs) does the same. Either way the runtime plays the game's own PS2
// button combo into the pad, so the game itself checks it, applies it and
// shows "Cheat activated". No game code is changed.

#include <cstdint>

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

// Any thread: queue a cheat's combo (after any already queued).
void ps2CheatsActivate(int index);
// Whether a combo is being played right now.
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

// Pad read (Kernel/Stubs/Pad.cpp): the buttons the queued combo holds down
// now (PS2 pad bits, as PS2X_PAD_SCRIPT), stepped on the guest VBlank clock.
uint32_t ps2CheatsInjectedButtons(uint64_t vsyncTick);
