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
