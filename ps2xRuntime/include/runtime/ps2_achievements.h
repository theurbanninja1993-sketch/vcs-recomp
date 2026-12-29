#pragma once

// A local achievement set: the port's own, evaluated against the game's memory.
//
// The evaluator is rcheevos (MIT), the same library RetroAchievements clients
// use, and the conditions are written in its format - so a set written here is
// portable if RetroAchievements ever accepts recompilations. It does not today
// (see docs/vcs-handoff.md, open work item 16), and this is the route the owner
// chose instead: our own set, our own file, no network and no account.
//
// The set is a file beside the port, unlocks live beside the settings, and
// nothing here opens a socket. The engine has no UI of its own beyond the unlock
// banner; the list is drawn by the settings panel, which reads it through
// ps2AchievementsView().

#include <cstdint>
#include <string>
#include <vector>

// One achievement, as the panel needs it.
struct Ps2AchievementView
{
    uint32_t id = 0;
    std::string title;
    std::string description;
    std::string category;
    std::string picture;        // achievements/<picture>.png beside the runner
    int points = 0;
    bool unlocked = false;
    bool hidden = false;        // its name is kept back until it is unlocked
    bool hasProgress = false;   // the condition reports "n of m"
    std::string progress;       // formatted by rcheevos, e.g. "12/99"
};

// Loads the set and restores what has been unlocked. `rdram` is the guest's 32 MB,
// which is where every condition reads from. Safe to call more than once.
void ps2AchievementsInit(uint8_t *rdram);

// Values a condition can test that are not in the guest's memory because the game
// works them out on the spot: value n is read at kPs2AchievementValueBase + 4 * n.
// The game's hook names the function; without one they read as 0.
constexpr uint32_t kPs2AchievementValueBase = 0x02000000u;
using Ps2AchievementValueFn = uint32_t (*)(const uint8_t *rdram, uint32_t index);
void ps2AchievementsSetValues(Ps2AchievementValueFn fn);

// Evaluates every achievement against the guest's memory. Called once per
// presented frame, so it must stay cheap: thirty conditions are a few hundred
// reads, which is nothing beside a frame of emulation.
void ps2AchievementsFrame(uint8_t *rdram);

// The unlocks to show now, oldest first; forgotten a few seconds after they appear.
// The settings panel draws them in the menu's style (ps2menu::achievementPopup).
struct Ps2AchievementPopup
{
    std::string title, description, picture;
    int points = 0;
    double age = 0.0; // seconds
};
constexpr double kPs2AchievementPopupSeconds = 7.0;
std::vector<Ps2AchievementPopup> ps2AchievementsPopups();
void ps2AchievementsPanelDrawsPopups(); // the panel is there: no plain banners
void ps2AchievementsShowExample(); // what a pop-up looks like, from the set; unlocks nothing
bool ps2AchievementsLauncherShows(); // RecompLauncher is connected and says it shows them

// The notices below and, in builds without the settings menu, the unlocks.
void ps2AchievementsDrawOverlay();
// Any thread: a short notice banner (heading + one line), in the achievement
// banner's style, for the port's own messages to the player (drawn by
// ps2AchievementsDrawOverlay for `seconds`).
void ps2ShowNotice(const std::string &heading, const std::string &body, double seconds = 5.0, bool bottomRight = false);

// The set, for the panel to list. Cheap enough to call every frame the panel is
// open, and it is the only thing the panel needs from here.
std::vector<Ps2AchievementView> ps2AchievementsView();

// Whether the player is cheating - .pnach patches, or the game's own cheat codes
// if the set names the flag they set - in which case nothing unlocks.
bool ps2AchievementsCheating();
bool ps2AchievementsCheatBlocked();

// Forgets every unlock, and clears the hit counts with them.
void ps2AchievementsReset();

// The file the set was read from, whether there was one, and what it calls itself.
// The panel says so rather than showing an empty list with no explanation.
const std::string &ps2AchievementsSetPath();
const std::string &ps2AchievementsSetName();
bool ps2AchievementsLoaded();

// How many the set holds, and how many are unlocked.
int ps2AchievementsTotal();
int ps2AchievementsUnlocked();
