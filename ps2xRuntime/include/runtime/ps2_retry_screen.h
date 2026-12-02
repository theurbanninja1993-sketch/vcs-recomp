#pragma once

// A full-screen "Mission Failed! Retry?" choice drawn by the runtime over the
// picture (window thread), with the game's input held while it is up. Art and
// font: retry/ beside the runner (games/<game>/retry in the source tree);
// without them it draws plain boxes and the overlay font.

// Open the screen (any thread). Confirm starts highlighted.
void ps2RetryScreenOpen();
bool ps2RetryScreenIsOpen();
// The choice once made (any thread): +1 confirm, -1 cancel, 0 none yet. Taking
// it clears it; the screen closes when the choice is made.
int ps2RetryScreenTakeChoice();
// Window thread, after the picture: draw and read keys, pad and mouse.
void ps2RetryScreenDraw();
// Called (window thread) the moment a choice is made, before the game's own
// code next runs - e.g. to undo a pause the game could otherwise wait on.
using Ps2RetryCloseHook = void (*)(int choice);
void ps2RetryScreenSetCloseHook(Ps2RetryCloseHook hook);
// Sounds the screen asks for, oldest first (any thread): 1 move, 2 confirm,
// 3 cancel, 0 none - played by the game override with the game's own menu
// sounds.
int ps2RetryScreenTakeSound();
// A black curtain over the picture (any thread): up at once, and faded out
// over half a second when lowered - hides a game override's scene changes.
void ps2CurtainSet(bool up);
