// A local achievement set: the port's own, evaluated against the game's memory.
//
// Why local, and why rcheevos: docs/vcs-handoff.md, open work item 16. The short
// version is that RetroAchievements excludes recompilations from standalone sets,
// so this is our own set in their condition format - which keeps it portable if
// that rule ever changes.
//
// The set file is read from, in order:
//
//   $PS2X_ACHIEVEMENTS            (so a set can be tried without installing it)
//   <the folder the port runs from>/achievements.toml
//   <the config folder>/achievements.toml
//
// and looks like this:
//
//   [set]
//   name = "Grand Theft Auto: Vice City Stories"
//   version = 1
//
//   [achievement]
//   id = 1
//   title = Soldier
//   description = Complete "Soldier".
//   category = Story
//   points = 10
//   trigger = 0xH...          # a RetroAchievements condition string
//
// `trigger` is parsed by rcheevos and evaluated against the guest's memory, so
// the condition language is theirs, not ours: 0xH1234 is a 16-bit read at that
// address, `=` and `>=` compare, `0xH1234=100.100.` needs a hundred hits, and so
// on. A block with no trigger is listed but never unlocks - which is how the set
// keeps its shape while an address is still being hunted.

#include <mutex>
#include "runtime/ps2_achievements.h"
#include "runtime/ps2_recomp_launcher.h"

#include "runtime/ps2_platform.h"
#include "runtime/ps2_memory.h" // PS2_RAM_MASK: the guest's own wrap
#include "runtime/ps2_host_settings.h" // the .pnach switch, for the cheat rule
#include "runtime/ps2_mods.h"          // and whether any enabled mod patches memory

#include <raylib.h>

#include "rc_runtime.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace
{
    struct Achievement
    {
        uint32_t id = 0;
        std::string title, description, category, trigger;
        std::string event; // what RecompLauncher knows it by; never changes once released
        int points = 0;
        bool hidden = false; // listed without its name until it is unlocked
    };

    // One unlock pop-up, with the time it appeared so it can go again.
    struct Toast
    {
        std::string title, description, picture;
        int points = 0;
        double at = 0.0;
    };

    std::vector<Achievement> s_achievements;
    std::vector<uint32_t> s_unlocked; // in the order they were earned
    std::vector<Toast> s_toasts;
    std::string s_setPath, s_setName;
    bool s_loaded = false;
    bool s_ready = false;
    uint8_t *s_rdram = nullptr;
    rc_runtime_t s_runtime{};
    double s_savedAt = 0.0;
    uint32_t s_cheatFlag = 0; // a 32-bit guest word the set names, or 0 for none
    unsigned s_setVersion = 1;
    uint32_t s_clock = 0;     // the game's milliseconds, saved with the game: a jump is a load
    double s_loadedAt = 0.0;  // when a save was last loaded
    std::string s_launcherId; // the game's name at RecompLauncher
    std::vector<uint32_t> s_recheck; // unlocks older sets may have given wrongly
    std::vector<uint32_t> s_refused; // met while cheating: armed again afterwards
    Ps2AchievementValueFn s_valueFn = nullptr; // values the game hook works out
    long s_peeks = 0;   // how many times the evaluator has read the guest's memory
    long s_events = 0;  // how many events the evaluator has raised
    bool s_cheatBlocked = false; // an unlock was refused because of a cheat

    // Where the two little files live: beside the settings, so a portable folder
    // keeps its achievements with everything else it keeps.
    std::filesystem::path unlockedPath() { return ps2ConfigDirectory() / "achievements.unlocked"; }
    std::filesystem::path progressPath() { return ps2ConfigDirectory() / "achievements.state"; }

    std::string trim(const std::string &text)
    {
        const size_t first = text.find_first_not_of(" \t\r\n");
        if (first == std::string::npos)
            return {};
        const size_t last = text.find_last_not_of(" \t\r\n");
        return text.substr(first, last - first + 1);
    }

    // `key = value`, with the quotes a TOML-ish file may carry stripped, and
    // anything from a `#` on ignored - the same shape the port's other files use.
    bool splitKeyValue(const std::string &line, std::string &key, std::string &value)
    {
        const size_t equals = line.find('=');
        if (equals == std::string::npos)
            return false;
        key = trim(line.substr(0, equals));
        value = trim(line.substr(equals + 1));
        const size_t comment = value.find(" #");
        if (comment != std::string::npos)
            value = trim(value.substr(0, comment));
        if (value.size() >= 2 && value.front() == '"' && value.back() == '"')
            value = value.substr(1, value.size() - 2);
        return !key.empty();
    }

    std::string readFile(const std::filesystem::path &path)
    {
        std::ifstream in(path, std::ios::binary);
        if (!in)
            return {};
        std::ostringstream text;
        text << in.rdbuf();
        return text.str();
    }

    void writeFile(const std::filesystem::path &path, const std::string &text)
    {
        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (out)
            out << text;
    }

    bool isUnlocked(uint32_t id)
    {
        return std::find(s_unlocked.begin(), s_unlocked.end(), id) != s_unlocked.end();
    }

    // The blob is stamped, so one written by a different build or a different set
    // is ignored rather than restored into triggers that then never evaluate.
    constexpr char kProgressMagic[8] = {'P', 'S', '2', 'X', 'A', 'C', 'H', '1'};

    // The two files: which achievements are unlocked (ours, so the list is right
    // even if the evaluator's own state is lost), and rcheevos' progress blob
    // (theirs, which is where hit counts live so a "100 of them" condition can
    // survive a session).
    const Achievement *findAchievement(uint32_t id);

    void saveState()
    {
        std::string text = "#" + std::to_string(s_setVersion) + "\n"; // the set these were earned with
        for (const uint32_t id : s_unlocked)
            text += std::to_string(id) + "\n";
        writeFile(unlockedPath(), text);

        if (s_ready)
        {
            const uint32_t size = rc_runtime_progress_size(&s_runtime, nullptr);
            if (size > 0)
            {
                std::vector<uint8_t> buffer(size);
                if (rc_runtime_serialize_progress_sized(buffer.data(), size, &s_runtime, nullptr) == 0)
                {
                    std::string stamped(kProgressMagic, sizeof kProgressMagic);
                    stamped.append(reinterpret_cast<const char *>(buffer.data()), size);
                    writeFile(progressPath(), stamped);
                }
            }
        }
        s_savedAt = GetTime();
    }

    void loadState()
    {
        std::istringstream in(readFile(unlockedPath()));
        std::string line;
        unsigned earnedWith = 1;
        while (std::getline(in, line))
        {
            const std::string text = trim(line);
            if (!text.empty() && text[0] == '#')
                earnedWith = static_cast<unsigned>(std::strtoul(text.c_str() + 1, nullptr, 10));
            else if (!text.empty())
                s_unlocked.push_back(static_cast<uint32_t>(std::strtoul(text.c_str(), nullptr, 10)));
        }
        if (earnedWith < s_setVersion)
        {
            // The capstone goes too: it stood on the ones that are looked at again.
            std::erase_if(s_unlocked, [](uint32_t id) {
                const Achievement *a = findAchievement(id);
                return std::find(s_recheck.begin(), s_recheck.end(), id) != s_recheck.end() ||
                       (!s_recheck.empty() && a != nullptr && a->trigger.empty());
            });
            saveState();
            return; // the old progress belongs to the old conditions
        }
        if (!s_ready)
            return;
        const std::string blob = readFile(progressPath());
        if (blob.size() <= sizeof kProgressMagic || std::memcmp(blob.data(), kProgressMagic, sizeof kProgressMagic) != 0)
            return; // none, or one this build does not understand
        rc_runtime_deserialize_progress_sized(&s_runtime,
                                              reinterpret_cast<const uint8_t *>(blob.data()) + sizeof kProgressMagic,
                                              static_cast<uint32_t>(blob.size() - sizeof kProgressMagic), nullptr);
    }

    void parseSet(const std::string &text)
    {
        std::istringstream in(text);
        std::string line;
        Achievement current;
        bool inAchievement = false;

        const auto flush = [&]
        {
            if (inAchievement && current.id != 0 && !current.title.empty())
                s_achievements.push_back(current);
            current = Achievement{};
        };

        while (std::getline(in, line))
        {
            const std::string body = trim(line);
            if (body.empty() || body[0] == '#')
                continue;
            if (body.front() == '[' && body.back() == ']')
            {
                const std::string section = trim(body.substr(1, body.size() - 2));
                if (section == "achievement")
                {
                    flush();
                    inAchievement = true;
                }
                else
                {
                    flush();
                    inAchievement = false;
                }
                continue;
            }
            std::string key, value;
            if (!splitKeyValue(body, key, value))
                continue;
            if (!inAchievement)
            {
                if (key == "name")
                    s_setName = value;
                else if (key == "cheat_flag")
                    s_cheatFlag = static_cast<uint32_t>(std::strtoul(value.c_str(), nullptr, 0));
                else if (key == "clock")
                    s_clock = static_cast<uint32_t>(std::strtoul(value.c_str(), nullptr, 0));
                else if (key == "launcher_id")
                    s_launcherId = value;
                else if (key == "version")
                    s_setVersion = static_cast<unsigned>(std::strtoul(value.c_str(), nullptr, 10));
                else if (key == "recheck")
                {
                    std::istringstream ids(value);
                    for (std::string id; std::getline(ids, id, ',');)
                        s_recheck.push_back(static_cast<uint32_t>(std::strtoul(id.c_str(), nullptr, 10)));
                }
                continue;
            }
            if (key == "id")
                current.id = static_cast<uint32_t>(std::strtoul(value.c_str(), nullptr, 10));
            else if (key == "title")
                current.title = value;
            else if (key == "description")
                current.description = value;
            else if (key == "category")
                current.category = value;
            else if (key == "points")
                current.points = std::atoi(value.c_str());
            else if (key == "trigger")
                current.trigger = value;
            else if (key == "event")
                current.event = value;
            else if (key == "hidden")
                current.hidden = std::atoi(value.c_str()) != 0;
        }
        flush();
    }

    // rcheevos reads the guest's memory through this, a byte at a time, wrapped
    // the way the hardware wraps it. It may ask for an address it dereferenced
    // itself (a pointer chain), which is why the mask is applied here and not to
    // the condition.
    uint32_t RC_CCONV readGuestMemory(uint32_t address, uint8_t *buffer, uint32_t numBytes, void *ud)
    {
        const auto *rdram = static_cast<const uint8_t *>(ud);
        if (rdram == nullptr || buffer == nullptr || numBytes == 0)
            return 0;
        ++s_peeks;
        if (address >= kPs2AchievementValueBase)
        {
            const uint32_t value =
                s_valueFn != nullptr ? s_valueFn(rdram, (address - kPs2AchievementValueBase) / 4u) : 0u;
            for (uint32_t i = 0; i < numBytes; ++i)
                buffer[i] = static_cast<uint8_t>(value >> (8u * ((address + i) & 3u)));
            return numBytes;
        }
        for (uint32_t i = 0; i < numBytes; ++i)
            buffer[i] = rdram[(address + i) & PS2_RAM_MASK];
        return numBytes;
    }

    // Earned: remembered, shown (unless RecompLauncher does that) and passed on. What a
    // save brings along the moment it is loaded was earned before this session.
    void unlock(const Achievement &achievement)
    {
        s_unlocked.push_back(achievement.id);
        std::fprintf(stderr, "[achievements] unlocked: %s\n", achievement.title.c_str());
        ps2LauncherEvent(achievement.event, GetTime() - s_loadedAt < 10.0);
        // Their format asks a game to leave the pop-up to RecompLauncher; the player may not.
        const int popups = ps2HostSettings().achievementPopups;
        if (popups == 1 || (popups == 0 && !ps2LauncherShowsUnlocks()))
            s_toasts.push_back({achievement.title, achievement.description, achievement.event, achievement.points, GetTime()});
    }

    // "0.1.16" of a source revision like "stories-v0.1.16-3-g1234567"; empty for others.
    std::string releaseVersion()
    {
#ifdef PS2X_SOURCE_REVISION
        unsigned major = 0, minor = 0, patch = 0;
        for (const char *at = PS2X_SOURCE_REVISION; (at = std::strchr(at, 'v')) != nullptr; ++at)
            if (std::sscanf(at, "v%u.%u.%u", &major, &minor, &patch) == 3)
                return std::to_string(major) + "." + std::to_string(minor) + "." + std::to_string(patch);
#endif
        return {};
    }

    // The clock comes back with a save: backwards, or far ahead.
    void watchForLoad()
    {
        static uint32_t s_last = 0;
        if (s_clock == 0)
            return;
        uint32_t clock = 0;
        std::memcpy(&clock, s_rdram + (s_clock & PS2_RAM_MASK & ~3u), sizeof clock);
        if (clock < s_last || clock - s_last > 5000u)
        {
            s_loadedAt = GetTime();
            ps2LauncherSaveLoaded();
        }
        s_last = clock;
    }

    bool cheating();       // defined below, and used by the unlock handler
    void grantCapstones(); // likewise

    void RC_CCONV onRuntimeEvent(const rc_runtime_event_t *event)
    {
        if (event == nullptr)
            return;
        ++s_events;
        // PS2X_ACHIEVEMENTS_DEBUG=1 prints every state change, which is how a
        // condition that is not behaving is told apart from one whose address is
        // wrong: an ACTIVATED event means the condition parsed and is being read.
        if (std::getenv("PS2X_ACHIEVEMENTS_DEBUG") != nullptr)
            std::fprintf(stderr, "[achievements] event type=%d id=%u value=%d\n", event->type, event->id,
                         event->value);
        if (event->type != RC_RUNTIME_EVENT_ACHIEVEMENT_TRIGGERED)
            return;
        if (cheating())
        {
            // Evaluated, but not earned: the condition is still met, and the list
            // still shows it, which is how a player finds out why nothing is
            // unlocking rather than wondering whether the set is broken.
            s_cheatBlocked = true;
            if (!isUnlocked(event->id))
                s_refused.push_back(event->id);
            return;
        }
        if (isUnlocked(event->id))
            return;
        const auto earned = std::find_if(s_achievements.begin(), s_achievements.end(),
                                         [event](const Achievement &a) { return a.id == event->id; });
        if (earned == s_achievements.end())
            return;
        unlock(*earned);
        // Three at once is already a lot on screen; the oldest goes.
        while (s_toasts.size() > 3)
            s_toasts.erase(s_toasts.begin());
        grantCapstones();
        saveState();
    }

    // Whether the player is cheating, in which case nothing unlocks.
    //
    // Two ways in. The port's own .pnach patches are a switch the port holds, so
    // that one is certain. The game's own cheat codes - button sequences, which
    // the port cannot see the meaning of - are a flag in the game's memory, and
    // the set names its address in `cheat_flag` once it has been found; see the
    // handoff for the recipe (a weather cheat and two dumps isolates it, because
    // weather changes almost nothing else).
    bool cheating()
    {
        // The .pnach switch is on by default and only means "apply patches from the
        // mods I enabled" - most mods have none. What matters is whether an enabled
        // mod actually writes to memory.
        if (ps2HostSettings().pnachCheats)
            for (const PS2ModInfo &mod : ps2Mods())
                if (mod.enabled && mod.patches > 0)
                    return true;
        if (s_cheatFlag != 0 && s_rdram != nullptr)
        {
            uint32_t flag = 0;
            std::memcpy(&flag, s_rdram + (s_cheatFlag & PS2_RAM_MASK & ~3u), sizeof flag);
            return flag != 0;
        }
        return false;
    }

    const Achievement *findAchievement(uint32_t id)
    {
        for (const Achievement &achievement : s_achievements)
            if (achievement.id == id)
                return &achievement;
        return nullptr;
    }

    // rcheevos will not evaluate a trigger whose addresses the client has not
    // said are readable - it is how an emulator tells it that a memory region is
    // not loaded yet. Here the whole 32 MB is mapped, so every address is fine.
    int RC_CCONV everyAddressIsReadable(uint32_t /*address*/) { return 1; }

    // A capstone over the other achievements cannot be a condition on memory, so
    // the port grants it: a trigger-less achievement in the Capstone category
    // unlocks once every achievement that does have a condition is unlocked.
    void grantCapstones()
    {
        // Every achievement, not just the ones with a condition: while the set is
        // still being authored, most of them have none, and a capstone that fired
        // as soon as the first one was earned would be a lie about the set.
        bool anyToEarn = false;
        bool allUnlocked = true;
        for (const Achievement &achievement : s_achievements)
        {
            // Hidden ones are extras: a player who does not know of them, or whose
            // save is past their mission, can still finish the set.
            if (achievement.category == "Capstone" || achievement.hidden)
                continue;
            anyToEarn = true;
            if (!isUnlocked(achievement.id))
                allUnlocked = false;
        }
        if (!anyToEarn || !allUnlocked)
            return;
        for (const Achievement &achievement : s_achievements)
            if (achievement.trigger.empty() && achievement.category == "Capstone" && !isUnlocked(achievement.id))
                unlock(achievement);
    }
}

const std::string &ps2AchievementsSetPath() { return s_setPath; }
const std::string &ps2AchievementsSetName() { return s_setName; }
bool ps2AchievementsLoaded() { return s_loaded; }
void ps2AchievementsSetValues(Ps2AchievementValueFn fn) { s_valueFn = fn; }
int ps2AchievementsTotal() { return static_cast<int>(s_achievements.size()); }
int ps2AchievementsUnlocked() { return static_cast<int>(s_unlocked.size()); }

void ps2AchievementsInit(uint8_t *rdram)
{
    if (s_loaded)
    {
        s_rdram = rdram;
        return;
    }
    s_loaded = true;
    s_rdram = rdram;

    const char *fromEnvironment = std::getenv("PS2X_ACHIEVEMENTS");
    std::vector<std::filesystem::path> candidates;
    if (fromEnvironment != nullptr && fromEnvironment[0] != '\0')
        candidates.emplace_back(fromEnvironment);
    candidates.push_back(ps2ExecutableDirectory() / "achievements.toml");
    candidates.push_back(ps2ConfigDirectory() / "achievements.toml");

    std::string text;
    for (const std::filesystem::path &candidate : candidates)
    {
        text = readFile(candidate);
        if (!text.empty())
        {
            s_setPath = candidate.string();
            break;
        }
    }
    if (text.empty())
    {
        std::fprintf(stderr, "[achievements] no set found (looked for %s)\n", candidates.front().string().c_str());
        return;
    }

    parseSet(text);
    if (s_achievements.empty())
    {
        std::fprintf(stderr, "[achievements] %s holds no achievements\n", s_setPath.c_str());
        return;
    }

    rc_runtime_init(&s_runtime);
    size_t activated = 0;
    for (const Achievement &achievement : s_achievements)
    {
        if (achievement.trigger.empty())
            continue; // listed, but no condition yet - see the file's own comments
        if (rc_runtime_activate_achievement(&s_runtime, achievement.id, achievement.trigger.c_str(), nullptr, 0) == 0)
            ++activated;
        else
            std::fprintf(stderr, "[achievements] could not parse the trigger for %s: %s\n",
                         achievement.title.c_str(), achievement.trigger.c_str());
    }
    s_ready = true;
    loadState();
    // RecompLauncher may not know yet what was earned without it.
    ps2LauncherStart(s_launcherId, releaseVersion());
    for (const Achievement &achievement : s_achievements)
        if (isUnlocked(achievement.id))
            ps2LauncherEvent(achievement.event, true);
    // Validation comes last, and is what makes a trigger evaluable at all: done
    // before the restore, a blob's memref state can leave every trigger sitting
    // there being read and never tested - which looks exactly like a set whose
    // addresses are all wrong.
    rc_runtime_validate_addresses(&s_runtime, onRuntimeEvent, everyAddressIsReadable);
    grantCapstones(); // everything already earned: the capstone is owed
    std::fprintf(stderr, "[achievements] %s: %zu achievements, %zu with a condition, %zu unlocked\n",
                 s_setName.empty() ? s_setPath.c_str() : s_setName.c_str(), s_achievements.size(), activated,
                 s_unlocked.size());
}

// PS2X_ACH_TRACE=0x004CD18C:f,0x0052FC74 prints each watched address whenever its
// value changes, with the game frame it changed on: a byte, or a float with the ":f"
// suffix. How a condition's address is checked against a real session, one frame at
// a time, instead of by two dumps.
static void traceWatchedAddresses(const uint8_t *rdram)
{
    struct Watch
    {
        uint32_t address;
        bool isFloat;
        uint32_t last;
    };
    static bool parsed = false;
    static std::vector<Watch> watches;
    static unsigned long long frame = 0;
    ++frame;
    if (!parsed)
    {
        parsed = true;
        const char *spec = std::getenv("PS2X_ACH_TRACE");
        std::string text = spec != nullptr ? spec : "";
        size_t start = 0;
        while (start < text.size())
        {
            size_t comma = text.find(',', start);
            if (comma == std::string::npos)
                comma = text.size();
            std::string item = text.substr(start, comma - start);
            start = comma + 1;
            Watch watch{0, false, 0xFFFFFFFFu};
            if (item.size() > 2 && item.compare(item.size() - 2, 2, ":f") == 0)
            {
                watch.isFloat = true;
                item.resize(item.size() - 2);
            }
            watch.address = static_cast<uint32_t>(std::strtoul(item.c_str(), nullptr, 16)) & PS2_RAM_MASK;
            watches.push_back(watch);
        }
    }
    for (Watch &watch : watches)
    {
        uint32_t bits = 0;
        if (watch.isFloat)
            std::memcpy(&bits, rdram + watch.address, sizeof bits);
        else
            bits = rdram[watch.address];
        if (bits == watch.last)
            continue;
        watch.last = bits;
        if (watch.isFloat)
        {
            float value = 0.0f;
            std::memcpy(&value, &bits, sizeof value);
            std::fprintf(stderr, "[ach-trace] frame %llu  0x%08X = %g\n", frame, watch.address, value);
        }
        else
        {
            std::fprintf(stderr, "[ach-trace] frame %llu  0x%08X = %u\n", frame, watch.address, bits);
        }
    }
}

// PS2X_ACH_POKE=<seconds>:<hex address>=<value>;... (scripted tests) writes a 32-bit
// word once, that long after the first frame; *<pointer>+<offset> follows a pointer, a second
// +<offset> the one found there.
static void pokeForTests(uint8_t *rdram, const char *spec)
{
    static const double s_start = GetTime();
    static size_t s_done = 0;
    std::istringstream in(spec);
    std::string item;
    for (size_t i = 0; std::getline(in, item, ';'); ++i)
    {
        const size_t colon = item.find(':'), equals = item.find('=');
        if (i < s_done || colon == std::string::npos || equals == std::string::npos)
            continue;
        if (GetTime() - s_start < std::atof(item.c_str()))
            return;
        s_done = i + 1;
        const bool pointer = item[colon + 1] == '*';
        const char *at = item.c_str() + colon + (pointer ? 2 : 1);
        char *end = nullptr;
        uint32_t address = static_cast<uint32_t>(std::strtoul(at, &end, 16)) & PS2_RAM_MASK & ~3u;
        if (pointer)
        {
            while (*end == '+')
            {
                std::memcpy(&address, rdram + address, sizeof address);
                address = (address + static_cast<uint32_t>(std::strtoul(end + 1, &end, 16))) & PS2_RAM_MASK & ~3u;
            }
        }
        const uint32_t value = static_cast<uint32_t>(std::strtoul(item.c_str() + equals + 1, nullptr, 0));
        std::memcpy(rdram + address, &value, sizeof value);
        std::fprintf(stderr, "[ach-poke] 0x%08X = %u\n", address, value);
    }
}

void ps2AchievementsFrame(uint8_t *rdram)
{
    if (!s_ready || rdram == nullptr)
        return;
    s_rdram = rdram;
    if (std::getenv("PS2X_ACH_TRACE") != nullptr)
        traceWatchedAddresses(rdram);
    // Our own test settings that change the game or play it: RecompLauncher counts the
    // session as Casual, said before anything can unlock.
    if (static bool s_asked = false; !std::exchange(s_asked, true))
        for (const char *name : {"PS2X_ACH_POKE", "PS2X_CHEAT_TEST", "PS2X_TELEPORT_TEST", "PS2X_PED_FLOAT_TEST",
                                 "PS2X_MISSION_PASS_TEST", "PS2X_PAD_SCRIPT"})
            if (std::getenv(name) != nullptr)
            {
                ps2LauncherCasual("test settings");
                std::fprintf(stderr, "[achievements] %s is set: this session counts as Casual\n", name);
                break;
            }
    if (static const char *const poke = std::getenv("PS2X_ACH_POKE"); poke != nullptr)
        pokeForTests(rdram, poke);
    // A condition fires once. One that was met while cheating gets another chance
    // when the cheats are gone - but it has to be unmet first, as it is while a
    // clean save loads. Turning a patch off does not hand out what it brought.
    if (!s_refused.empty() && !cheating())
    {
        for (const uint32_t id : s_refused)
            if (const Achievement *achievement = findAchievement(id))
            {
                rc_runtime_deactivate_achievement(&s_runtime, id);
                rc_runtime_activate_achievement(&s_runtime, id, achievement->trigger.c_str(), nullptr, 0);
            }
        rc_runtime_validate_addresses(&s_runtime, onRuntimeEvent, everyAddressIsReadable);
        s_refused.clear();
        s_cheatBlocked = false;
    }
    watchForLoad();
    if (static bool s_told = false; !s_told && cheating())
    {
        s_told = true; // for the rest of the session, as the launcher counts it
        ps2LauncherCasual("cheats");
    }
    rc_runtime_do_frame(&s_runtime, onRuntimeEvent, readGuestMemory, rdram, nullptr);
    ps2LauncherFrame();

    // A set that never fires is either a set whose addresses are wrong or an engine
    // that is not evaluating at all, and the difference is worth being able to see:
    // no reads means nothing was even asked for.
    if (std::getenv("PS2X_ACHIEVEMENTS_DEBUG") != nullptr)
    {
        static double s_lastReport = 0.0;
        static bool s_reportedFirst = false;
        if (!s_reportedFirst)
        {
            s_reportedFirst = true;
            std::fprintf(stderr, "[achievements] debug: first frame evaluated, %ld events, %ld reads\n", s_events,
                         s_peeks);
        }
        if (GetTime() - s_lastReport >= 5.0)
        {
            s_lastReport = GetTime();
            uint32_t cutscene = 0;
            std::memcpy(&cutscene, rdram + (0x6F4D14u & PS2_RAM_MASK), sizeof cutscene);
            std::fprintf(stderr,
                         "[achievements] debug: %u triggers, %ld reads, %ld events; pause flag=%u cutscene flag=%u\n",
                         s_runtime.trigger_count, s_peeks, s_events, rdram[0x4CD2ACu & PS2_RAM_MASK], cutscene);
        }
    }

    // The blob holds hit counts, so it is worth keeping across a crash, not just
    // across a clean exit - but not worth writing every frame either.
    if (GetTime() - s_savedAt > 30.0)
        saveState();
}

bool ps2AchievementsCheating() { return cheating(); }
bool ps2AchievementsCheatBlocked() { return s_cheatBlocked; }

void ps2AchievementsReset()
{
    s_unlocked.clear();
    s_toasts.clear();
    if (s_ready)
        rc_runtime_reset(&s_runtime);
    std::error_code ec;
    std::filesystem::remove(unlockedPath(), ec);
    std::filesystem::remove(progressPath(), ec);
    std::fprintf(stderr, "[achievements] every unlock forgotten\n");
}

std::vector<Ps2AchievementView> ps2AchievementsView()
{
    std::vector<Ps2AchievementView> view;
    view.reserve(s_achievements.size());
    for (const Achievement &achievement : s_achievements)
    {
        Ps2AchievementView row;
        row.id = achievement.id;
        row.title = achievement.title;
        row.description = achievement.description;
        row.category = achievement.category;
        row.picture = achievement.event;
        row.points = achievement.points;
        row.unlocked = isUnlocked(achievement.id);
        if (achievement.hidden && !row.unlocked)
        {
            row.title = "Hidden challenge";
            row.hidden = true;
            row.picture = "hidden";
            row.description = "Unlock it to see what it was.";
            view.push_back(std::move(row));
            continue;
        }
        if (s_ready && !achievement.trigger.empty())
        {
            char buffer[64] = {};
            if (rc_runtime_format_achievement_measured(&s_runtime, achievement.id, buffer, sizeof buffer) != 0 &&
                buffer[0] != '\0')
            {
                row.hasProgress = true;
                row.progress = buffer;
            }
        }
        view.push_back(std::move(row));
    }
    return view;
}

namespace
{
    std::mutex g_noticeMutex;
    std::string g_noticeHeading, g_noticeBody;
    double g_noticeUntil = 0.0, g_noticeSeconds = 0.0;
    bool g_noticeNew = false, g_noticeBottomRight = false;
}

void ps2ShowNotice(const std::string &heading, const std::string &body, double seconds, bool bottomRight)
{
    std::lock_guard<std::mutex> lock(g_noticeMutex);
    g_noticeHeading = heading;
    g_noticeBody = body;
    g_noticeSeconds = seconds;
    g_noticeBottomRight = bottomRight;
    g_noticeNew = true; // timed from its first draw (GetTime is the window thread's)
}

static void drawNotice()
{
    std::string heading, body;
    double until = 0.0, seconds = 0.0;
    bool bottomRight = false;
    {
        std::lock_guard<std::mutex> lock(g_noticeMutex);
        if (g_noticeNew)
        {
            g_noticeNew = false;
            g_noticeUntil = GetTime() + g_noticeSeconds;
        }
        heading = g_noticeHeading;
        body = g_noticeBody;
        until = g_noticeUntil;
        seconds = g_noticeSeconds;
        bottomRight = g_noticeBottomRight;
    }
    const double left = until - GetTime();
    if (left <= 0.0 || body.empty())
        return;
    const float alpha = static_cast<float>(std::min(1.0, std::min(left, seconds - left + 0.25) / 0.5));
    const int headingWidth = MeasureText(heading.c_str(), 18);
    const int bodyWidth = MeasureText(body.c_str(), 24);
    const int boxWidth = std::max(headingWidth, bodyWidth) + 48;
    constexpr int margin = 16;
    const int x = bottomRight ? std::max(0, GetScreenWidth() - boxWidth - margin) : (GetScreenWidth() - boxWidth) / 2;
    const int y = bottomRight ? GetScreenHeight() - 78 - margin : GetScreenHeight() / 2 - 39;
    DrawRectangleRounded(Rectangle{static_cast<float>(x), static_cast<float>(y), static_cast<float>(boxWidth), 78.0f},
                         0.18f, 6, Color{12, 14, 20, static_cast<unsigned char>(230 * alpha)});
    DrawText(heading.c_str(), x + (boxWidth - headingWidth) / 2, y + 12, 18,
             Color{240, 200, 90, static_cast<unsigned char>(255 * alpha)});
    DrawText(body.c_str(), x + (boxWidth - bodyWidth) / 2, y + 38, 24,
             Color{236, 240, 248, static_cast<unsigned char>(255 * alpha)});
}

static bool s_panelDrawsPopups = false;
void ps2AchievementsPanelDrawsPopups() { s_panelDrawsPopups = true; }

std::vector<Ps2AchievementPopup> ps2AchievementsPopups()
{
    const double now = GetTime();
    std::erase_if(s_toasts, [&](const Toast &toast) { return now - toast.at > kPs2AchievementPopupSeconds; });
    std::vector<Ps2AchievementPopup> popups;
    for (const Toast &toast : s_toasts)
        popups.push_back({toast.title, toast.description, toast.picture, toast.points, now - toast.at});
    return popups;
}

void ps2AchievementsShowExample()
{
    static size_t s_next = 0;
    for (size_t i = 0; i < s_achievements.size(); ++i)
    {
        const Achievement &one = s_achievements[s_next++ % s_achievements.size()];
        if (one.hidden)
            continue;
        s_toasts.push_back({one.title, one.description, one.event, one.points, GetTime()});
        break;
    }
    while (s_toasts.size() > 3)
        s_toasts.erase(s_toasts.begin());
}

bool ps2AchievementsLauncherShows() { return ps2LauncherShowsUnlocks(); }

void ps2AchievementsDrawOverlay()
{
    drawNotice();
    // The debug UI is only known to the runner's own files, not to the library.
    if (s_panelDrawsPopups)
        return;
    int y = 64; // clear of the port's own fps overlay, which sits at 10,10
    for (const Ps2AchievementPopup &popup : ps2AchievementsPopups())
    {
        const float alpha = static_cast<float>(std::min(1.0, std::max(0.0, kPs2AchievementPopupSeconds - popup.age)));
        const std::string heading = "ACHIEVEMENT UNLOCKED";
        const int headingWidth = MeasureText(heading.c_str(), 18), bodyWidth = MeasureText(popup.title.c_str(), 24);
        const int boxWidth = std::max(headingWidth, bodyWidth) + 48, x = (GetScreenWidth() - boxWidth) / 2;
        DrawRectangle(x, y, boxWidth, 78, Color{12, 14, 20, static_cast<unsigned char>(225 * alpha)});
        DrawText(heading.c_str(), x + (boxWidth - headingWidth) / 2, y + 12, 18,
                 Color{240, 200, 90, static_cast<unsigned char>(255 * alpha)});
        DrawText(popup.title.c_str(), x + (boxWidth - bodyWidth) / 2, y + 38, 24,
                 Color{236, 240, 248, static_cast<unsigned char>(255 * alpha)});
        y += 92;
    }
}
