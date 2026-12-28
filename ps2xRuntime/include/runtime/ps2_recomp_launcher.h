#pragma once

// Tells RecompLauncher which achievements were earned, when it started the game.
//
// RecompLauncher sets RL_SESSION to a local pipe (Windows) or socket path (Linux) and
// shows, stores and syncs the achievements itself; the port only says "this one was
// earned". Nothing here talks to a server. Started any other way, every call returns
// at once. Our own code, from the published description of the channel (version 1,
// github.com/elripalda/RecompAchievements, docs/SPEC.md); its licence allows any game
// to do that. docs/recomplauncher.md has the rest.
//
// One thread only (the achievements' own), and nothing ever waits.

#include <string>

// Once, before anything else. `game` is the entry's name at RecompLauncher.
void ps2LauncherStart(const std::string &game, const std::string &version);
// Once per frame: connects again if need be, sends what is waiting, reads the answers.
void ps2LauncherFrame();
// `earlier`: the player already had it (from a loaded save or an earlier session).
void ps2LauncherEvent(const std::string &name, bool earlier);
void ps2LauncherSaveLoaded();
// Unlocks from now on are not to be ranked: one word, e.g. "cheats".
void ps2LauncherCasual(const std::string &reason);
// Whether the launcher shows the unlock itself, so the port should not.
bool ps2LauncherShowsUnlocks();
