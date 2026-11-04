#pragma once

// RecompLauncher setup step (see https://recomplauncher.com/sdk, "prepare").
//
// The port runs from an extracted disc tree (`game/` beside the executable),
// because the runtime serves the game's file syscalls from a host folder. The
// launcher hands the player's own disc image to this step, which unpacks it
// before the first start and prints the progress lines the launcher shows.
//
// Runs before any runtime or window initialization: no GPU, no audio, no window.
// Returns the process exit code (0 = success).
int ps2xPrepareDisc(int argc, char **argv);
