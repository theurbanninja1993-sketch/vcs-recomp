#include <GLFW/glfw3.h>
#include "runtime/ps2_retry_screen.h"
#include "runtime/ps2_cheats.h"
#include "runtime/ps2_pad.h"
#include "runtime/ps2_platform.h"
#include "runtime/ps2_mods.h"
#include "runtime/ps2_prompt_art.h"

extern std::atomic<bool> g_ps2DumpRamRequest; // ps2_runtime.cpp
#include "runtime/ps2_host_settings.h"
#include "runtime/ps2_music_station.h"
#include "runtime/ps2_radio_wheel.h"
#include "runtime/ps2_weapon_wheel.h"
#include "runtime/ps2_audio.h"
#include "ps2_host_backend.h"
#include <atomic>
#include <mutex>
#include <set>
#include <thread>
#include <utility>

extern std::atomic<uint64_t> g_ps2PresentedFrameCounter;
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>
#if defined(__linux__)
// Reading a device's capabilities to derive a gamepad mapping (ps2BuildEvdevMapping).
#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <unistd.h>
// <linux/input.h> defines the kernel's own KEY_* scancodes as macros. They
// shadow raylib's KeyboardKey enum for the rest of this file, silently: KEY_M
// became 50 (raylib's KEY_TWO), so the "M" radio toggle listened for "2", and
// KEY_MINUS/KEY_EQUAL/KEY_F7-F9 were wrong the same way. Keep the kernel names
// for the evdev code below, but not over raylib's.
#undef KEY_M
#undef KEY_MINUS
#undef KEY_EQUAL
#undef KEY_F7
#undef KEY_F8
#undef KEY_F9
#undef KEY_Y
#undef KEY_N
#endif

// GLFW's gamepad mappings (from SDL's database, generated into mappings.h at
// build time) only carry the device revisions it knew about. A pad whose
// firmware reports a different revision matches nothing: it is detected, but
// every button and axis reads zero. GLFW can be handed extra mappings at
// runtime, which is how those are fixed without rebuilding.
#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

// Mouse motion while the radio wheel is open (it points at a station then,
// instead of turning the camera); read by readState.
static std::atomic<float> g_radioWheelMouseX{0.0f}, g_radioWheelMouseY{0.0f};
// A game override's pause-map mouse handler (ps2_pad.h): motion in the game's
// 640x448 screen units and left clicks; true = it took the mouse this frame.
std::atomic<int> g_ps2PadMarks{0};
int ps2PadTakeMarks() { return g_ps2PadMarks.exchange(0); }
Ps2MapMouseHook g_ps2MapMouseHook = nullptr;
bool (*g_ps2MapWantsCapture)() = nullptr;
static std::atomic<bool (*)()> g_mapOpenProbe{nullptr};
void ps2SetMapOpenProbe(bool (*probe)()) { g_mapOpenProbe.store(probe, std::memory_order_release); }
bool ps2MapOpen()
{
    bool (*probe)() = g_mapOpenProbe.load(std::memory_order_acquire);
    return probe != nullptr && probe();
}

// PS2X_KEY_TEST=<key>:<first frame>:<last frame>;... (tests): keyboard keys, by
// raylib's numbers, held down without a keyboard.
extern std::atomic<uint64_t> g_ps2VBlankHostTick;
// The clock of the scripted tests here: presented frames, or guest fields as
// the pad script's with PS2X_PAD_SCRIPT_CLOCK=vsync.
static uint64_t testFrame()
{
    static const bool s_vsync = []()
    {
        const char *clock = std::getenv("PS2X_PAD_SCRIPT_CLOCK");
        return clock != nullptr && std::strcmp(clock, "vsync") == 0;
    }();
    return s_vsync ? g_ps2VBlankHostTick.load(std::memory_order_relaxed)
                   : g_ps2PresentedFrameCounter.load(std::memory_order_relaxed);
}
static bool testKeyDown(int key)
{
    struct Hold
    {
        int key;
        unsigned long long from, to;
    };
    static const std::vector<Hold> s_holds = []
    {
        std::vector<Hold> holds;
        const char *at = std::getenv("PS2X_KEY_TEST");
        for (Hold hold{}; at != nullptr && std::sscanf(at, "%d:%llu:%llu", &hold.key, &hold.from, &hold.to) == 3;)
        {
            holds.push_back(hold);
            at = std::strchr(at, ';');
            at = at != nullptr ? at + 1 : nullptr;
        }
        return holds;
    }();
    if (s_holds.empty())
        return false;
    const uint64_t frame = testFrame();
    return std::any_of(s_holds.begin(), s_holds.end(),
                       [&](const Hold &hold) { return hold.key == key && frame >= hold.from && frame <= hold.to; });
}
void ps2SetMapMouseHook(Ps2MapMouseHook hook, bool (*wantsCapture)())
{
    g_ps2MapMouseHook = hook;
    g_ps2MapWantsCapture = wantsCapture;
}
void ps2SetMapMouseHook(Ps2MapMouseHook hook) { ps2SetMapMouseHook(hook, nullptr); }
static std::atomic<int> g_mapTargetPulse{0};
// Presses a game override asks for (ps2PadInjectPress): frames left per PS2
// button bit (Select .. Square), sent while the game's menus are up.
static std::atomic<int> g_injectFrames[16];
static std::atomic<int> g_gameInjectFrames[16]; // presses during play (game overrides)
void ps2PadInjectPress(int ps2ButtonBit, int frames)
{
    if (ps2ButtonBit >= 0 && ps2ButtonBit < 16)
        g_injectFrames[ps2ButtonBit].store(frames, std::memory_order_relaxed);
}
void ps2PadInjectGamePress(int ps2ButtonBit, int frames)
{
    if (ps2ButtonBit >= 0 && ps2ButtonBit < 16)
        g_gameInjectFrames[ps2ButtonBit].store(frames, std::memory_order_relaxed);
}
// A scope, binoculars or camera view is up (game overrides, every frame it is):
// the mouse wheel zooms it. Frames of zoom left: + in, - out.
static std::atomic<double> g_scopeSeenAt{-10.0};
static std::atomic<int> g_scopeZoomPulse{0};
int ps2PadScopeFrame()
{
    if (GetTime() - g_scopeSeenAt.exchange(GetTime(), std::memory_order_relaxed) > 0.25)
        g_scopeZoomPulse.store(0, std::memory_order_relaxed);
    const int pulse = g_scopeZoomPulse.load(std::memory_order_relaxed);
    if (pulse != 0)
        g_scopeZoomPulse.fetch_add(pulse > 0 ? -1 : 1, std::memory_order_relaxed);
    return pulse;
}
bool ps2PadScopeActive() { return GetTime() - g_scopeSeenAt.load(std::memory_order_relaxed) < 0.25; }
static std::atomic<bool> g_menuCursorShown{false};
static std::atomic<float> g_menuCursorX{0.0f}, g_menuCursorY{0.0f};
static std::atomic<double> g_menuCursorAt{0.0};
void ps2PadSetMenuCursor(bool shown, float x, float y)
{
    g_menuCursorAt.store(GetTime(), std::memory_order_relaxed);
    g_menuCursorX.store(x, std::memory_order_relaxed);
    g_menuCursorY.store(y, std::memory_order_relaxed);
    g_menuCursorShown.store(shown, std::memory_order_relaxed);
}
bool ps2PadMenuCursor(float &x, float &y)
{
    x = g_menuCursorX.load(std::memory_order_relaxed);
    y = g_menuCursorY.load(std::memory_order_relaxed);
    // Only while the hook keeps it up to date (it stops when the menu closes
    // or the mouse is released).
    return g_menuCursorShown.load(std::memory_order_relaxed) && GetTime() - g_menuCursorAt.load() < 0.25;
}
void ps2DrawMenuCursor(float x, float y, float u)
{
    const Vector2 a{x, y}, b{x, y + 16.0f * u}, c{x + 11.0f * u, y + 11.0f * u};
    DrawTriangle(Vector2{a.x - 1.5f * u, a.y - 2.5f * u}, Vector2{b.x - 1.5f * u, b.y + 2.0f * u},
                 Vector2{c.x + 2.5f * u, c.y + 1.0f * u}, Color{0, 0, 0, 220});
    DrawTriangle(a, b, c, Color{255, 255, 255, 245});
}
static bool g_mouseInUse = true, g_mouseCapturedNow = false; // host thread
bool ps2MouseInUse() { return g_mouseInUse; }
bool ps2MouseCaptured() { return g_mouseCapturedNow; }
static std::atomic<bool> g_padDirectionHeld{false};
static std::atomic<uint16_t> g_padButtons{0xFFFFu};
uint16_t ps2PadButtons() { return g_padButtons.load(std::memory_order_relaxed); }
static std::atomic<int> g_padYesNo{0};
int ps2PadTakeYesNo() { return g_padYesNo.exchange(0); }
bool ps2PadDirectionHeld() { return g_padDirectionHeld.load(std::memory_order_relaxed); } // frames of the map's "target" button (Square) to send
static std::atomic<float> g_weaponWheelMouseX{0.0f}, g_weaponWheelMouseY{0.0f};
    // Mouse-wheel notches for the wheels (+ clockwise), from the keyboard path.
    std::atomic<int> g_wheelScrollPending{0};

namespace
{
    constexpr uint8_t kPadAnalogMarker = 0x73;
    constexpr uint8_t kPadStickCenter = 0x80;

}

namespace
{
    std::mutex g_preferredPadMutex;
    std::string g_preferredPad;
}

void ps2SetPreferredGamepad(const std::string &name)
{
    std::lock_guard lock(g_preferredPadMutex);
    g_preferredPad = name;
}

// The live trigger positions, for the game-side driving hook (game_overrides.cpp).
std::atomic<float> g_ps2PadTriggerLeft{0.0f};
std::atomic<float> g_ps2PadTriggerRight{0.0f};

// Adds mappings GLFW does not ship, plus an optional user file. Must run with
// GLFW initialised - raylib does that in InitWindow - because
// glfwUpdateGamepadMappings only re-evaluates already-connected joysticks and
// returns GLFW_FALSE while GLFW is down. It is called again on every
// ps2ActiveGamepad() call until it takes, and explicitly right after
// InitWindow, because prompt setup runs earlier during boot.
void ps2ApplyGamepadMappings()
{
    static bool s_done = false;
    if (s_done)
        return;
    // Pads GLFW's database does not carry, or carries with the wrong layout.
    // One mapping per line: GLFW splits on newlines, so two entries sharing a
    // line are parsed as a single (wrong) mapping.
    //
    // Both Xbox pads below report a0/a1 as the left stick, a2/a3 as the right
    // stick, a4/a5 as the triggers and the d-pad as a hat (verified against the
    // devices). The database's nearest sibling for product 0x02ea puts the left
    // trigger on a2, which silently mis-maps the right stick and the triggers.
    static const char *kSupplement =
        // Xbox One S pad over USB reporting firmware revision 0x0517: the
        // database has 0x0408 / 0x0301 / 0x0000 for product 0x02ea on Linux.
        "030000005e040000ea02000017050000,Microsoft X-Box One S pad,a:b0,b:b1,back:b6,dpdown:h0.4,dpleft:h0.8,"
        "dpright:h0.2,dpup:h0.1,guide:b8,leftshoulder:b4,leftstick:b9,lefttrigger:a5,leftx:a0,lefty:a1,rightshoulder:b5,"
        "rightstick:b10,righttrigger:a4,rightx:a2,righty:a3,start:b7,x:b2,y:b3,platform:Linux,\n"
        // The same pad reporting no revision at all.
        "030000005e040000ea02000000000000,Microsoft X-Box One S pad,a:b0,b:b1,back:b6,dpdown:h0.4,dpleft:h0.8,"
        "dpright:h0.2,dpup:h0.1,guide:b8,leftshoulder:b4,leftstick:b9,lefttrigger:a5,leftx:a0,lefty:a1,rightshoulder:b5,"
        "rightstick:b10,righttrigger:a4,rightx:a2,righty:a3,start:b7,x:b2,y:b3,platform:Linux,\n"
        // Xbox Wireless Controller over Bluetooth (product 0x0b20, version
        // 0x0523), and the same device with a zeroed version field as some GLFW
        // builds report it. This driver reports extra buttons (BTN_C, BTN_Z,
        // BTN_TL2, BTN_TR2), and GLFW numbers raw buttons by ascending evdev
        // code, so every index after B is shifted: b3/b4 are X/Y, b6/b7 are
        // LB/RB, b10/b11 are Back/Start, b13/b14 are L3/R3. The right stick is
        // Z/RZ and the triggers are GAS (right) and BRAKE (left). Verified
        // against the device.
"050000005e040000200b000023050000,Xbox Wireless Controller,a:b0,b:b1,x:b3,y:b4,back:b10,start:b11,guide:b12,"
        "leftshoulder:b6,rightshoulder:b7,leftstick:b13,rightstick:b14,lefttrigger:a5,righttrigger:a4,leftx:a0,"
        "lefty:a1,rightx:a2,righty:a3,dpup:h0.1,dpdown:h0.4,dpleft:h0.8,dpright:h0.2,platform:Linux,\n"
        "050000005e040000200b000000000000,Xbox Wireless Controller,a:b0,b:b1,x:b3,y:b4,back:b10,start:b11,guide:b12,"
        "leftshoulder:b6,rightshoulder:b7,leftstick:b13,rightstick:b14,lefttrigger:a5,righttrigger:a4,leftx:a0,"
        "lefty:a1,rightx:a2,righty:a3,dpup:h0.1,dpdown:h0.4,dpleft:h0.8,dpright:h0.2,platform:Linux,\n";
    // A false return means GLFW is not up yet (prompt setup runs before
    // InitWindow), so do not latch - retry on the next call.
    if (!glfwUpdateGamepadMappings(kSupplement))
        return;
    s_done = true;
    std::fprintf(stderr, "[pad] extra gamepad mappings loaded\n");
    // <config>/ps2recomp/gamecontrollerdb.txt: SDL-style lines to drop in for
    // pads GLFW does not know (any entry whose guid matches a connected pad).
    std::error_code error;
    const std::filesystem::path userFile =
        std::filesystem::path(ps2HostSettingsPath()).parent_path() / "gamecontrollerdb.txt";
    if (std::filesystem::exists(userFile, error))
    {
        if (FILE *f = std::fopen(userFile.string().c_str(), "rb"))
        {
            std::string text;
            char buffer[4096];
            size_t read = 0;
            while ((read = std::fread(buffer, 1, sizeof(buffer), f)) > 0)
                text.append(buffer, read);
            std::fclose(f);
            if (!text.empty())
                std::fprintf(stderr, "[pad] %s %s\n", userFile.string().c_str(),
                             glfwUpdateGamepadMappings(text.c_str()) ? "loaded" : "rejected");
        }
    }
}

// The device's own name. raylib's copy (GetGamepadName) has no end when the name
// is 64 letters or longer and then runs on into the next slot's.
const char *ps2GamepadName(int pad)
{
    const char *name = pad >= 0 && pad < 4 ? glfwGetJoystickName(pad) : nullptr;
    return name != nullptr ? name : "";
}

// What the four joystick slots hold, refreshed at most a few times a second.
struct PadSnapshot
{
    bool present[4]{};
    bool mapped[4]{}; // GLFW recognises it as a gamepad
    std::string name[4];        // the raw device name (ps2GamepadName)
    std::string gamepadName[4]; // GLFW's database name, when mapped (semantic:
                                // a DualShock 4's raw name is just "Wireless
                                // Controller", its database name is "PS4 Controller")
    std::string guid[4];        // bus/vendor/product/version, for the vendor check
};

// Probing the bus is not free: GLFW's gamepad queries drain the device's input
// queue and touch /dev/input, and the game reads the pad from the emulated game
// thread while raylib polls from the host thread. Refresh on a timer and answer
// from the snapshot in between - that keeps the per-call cost to a few loads and
// limits the cross-thread GLFW traffic to a handful of calls a second. The copy
// is returned by value: two threads read this, and the names must not be shared.
static PadSnapshot padSnapshot()
{
    static std::mutex s_mutex;
    static PadSnapshot s_snapshot;
    static std::chrono::steady_clock::time_point s_next{};
    std::lock_guard lock(s_mutex);
    const auto now = std::chrono::steady_clock::now();
    if (now >= s_next)
    {
        s_next = now + std::chrono::milliseconds(250);
        for (int i = 0; i < 4; ++i)
        {
            const bool present = IsGamepadAvailable(i);
            s_snapshot.present[i] = present;
            s_snapshot.mapped[i] = present && glfwJoystickIsGamepad(i) != 0;
            const char *name = present ? ps2GamepadName(i) : nullptr;
            s_snapshot.name[i] = name != nullptr ? name : "";
            const char *gamepadName = present ? glfwGetGamepadName(i) : nullptr;
            s_snapshot.gamepadName[i] = gamepadName != nullptr ? gamepadName : "";
            const char *guid = present ? glfwGetJoystickGUID(i) : nullptr;
            s_snapshot.guid[i] = guid != nullptr ? guid : "";
            // Unplugged between these calls: not a pad to read any more.
            s_snapshot.mapped[i] = s_snapshot.mapped[i] && s_snapshot.guid[i].size() == 32;
        }
    }
    return s_snapshot;
}

// A device the game can actually read: present *and* recognised by GLFW's
// gamepad database. Keyboards and mice often expose phantom joystick nodes (the
// owner's Razer keyboard takes two slots) and those must never be auto-selected:
// they report no input at all, which looks exactly like a controller that is
// detected but dead.
bool ps2IsRealGamepad(int pad)
{
    return pad >= 0 && pad < 4 && padSnapshot().mapped[pad];
}

#if defined(__linux__)
// GLFW numbers a joystick's raw buttons and axes by walking the device's evdev
// codes in ascending order (see its openJoystickDevice), so the device's own
// capability bitmap - not its name - is what a mapping has to be written
// against. Two pads with the same buttons can report different codes (the
// Bluetooth Xbox pad reports BTN_C, BTN_Z, BTN_TL2 and BTN_TR2, which shifts
// every index after B), so deriving the mapping from the codes is the only way
// to be right without hard-coding each device.
static bool ps2BuildEvdevMapping(const char *guid, const std::string &name, std::string &out)
{
    static int s_reports = 0;
    const bool trace = ps2PadDebugEnabled() && s_reports < 8;
    auto fail = [&](const char *why) -> bool
    {
        if (trace)
        {
            ++s_reports;
            std::fprintf(stderr, "[pad] no mapping derived for '%s': %s\n", name.c_str(), why);
        }
        return false;
    };
    if (guid == nullptr || std::strlen(guid) != 32)
        return fail("no guid");
    unsigned bytes[16]{};
    for (int i = 0; i < 16; ++i)
        if (std::sscanf(guid + i * 2, "%2x", &bytes[i]) != 1)
            return false;
    const unsigned bus = bytes[0] | (bytes[1] << 8);
    const unsigned vendor = bytes[4] | (bytes[5] << 8);
    const unsigned product = bytes[8] | (bytes[9] << 8);
    const unsigned version = bytes[12] | (bytes[13] << 8);

    DIR *dir = opendir("/dev/input");
    if (dir == nullptr)
        return fail("cannot list /dev/input");
    std::vector<std::string> paths;
    for (dirent *entry = readdir(dir); entry != nullptr; entry = readdir(dir))
        if (std::strncmp(entry->d_name, "event", 5) == 0)
            paths.push_back(std::string("/dev/input/") + entry->d_name);
    closedir(dir);

    bool sawNonGamepad = false;
    for (const std::string &path : paths)
    {
        const int fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            continue;
        struct input_id id{};
        unsigned char keyBits[(KEY_CNT + 7) / 8]{};
        unsigned char absBits[(ABS_CNT + 7) / 8]{};
        // EVIOCGID returns 0, but EVIOCGBIT returns the number of bytes copied
        // (96 for the key bitmap), so a "== 0" test rejects every device.
        const bool ok = ioctl(fd, EVIOCGID, &id) == 0 &&
                        ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keyBits)), keyBits) >= 0 &&
                        ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(absBits)), absBits) >= 0;
        ::close(fd);
        if (!ok || id.bustype != bus || id.vendor != vendor || id.product != product || id.version != version)
            continue;

        const auto has = [](const unsigned char *bits, int code)
        { return (bits[code / 8] & (1 << (code % 8))) != 0; };
        // Only gamepads: sticks plus a face button. A keyboard or mouse posing as
        // a joystick has none of these and must never be mapped.
        if (!has(absBits, ABS_X) || !has(absBits, ABS_Y) ||
            (!has(keyBits, BTN_SOUTH) && !has(keyBits, BTN_GAMEPAD)))
        {
            // A keyboard or mouse with the same ids (a gaming keyboard's phantom
            // joystick node) - never map it. Another node may still be the pad.
            sawNonGamepad = true;
            continue;
        }

        const bool triggerAxes = has(absBits, ABS_GAS) || has(absBits, ABS_BRAKE);
        // With both pairs and no pedals (the PlayStation pads), Z/RZ are the
        // triggers and RX/RY the right stick.
        const bool triggersZr = !triggerAxes && has(absBits, ABS_Z) && has(absBits, ABS_RZ) &&
                                has(absBits, ABS_RX) && has(absBits, ABS_RY);
        const bool rightStickZr = !triggersZr && (has(absBits, ABS_Z) || has(absBits, ABS_RZ));
        // BTN_NORTH is the top button on Sony's and Nintendo's pads, but the
        // left one (X) in the Xbox drivers, which shares its number.
        const bool northOnTop = vendor == 0x054c || vendor == 0x057e;

        std::string map = std::string(guid) + "," + name + ",";
        int index = 0;
        for (int code = BTN_MISC; code < KEY_CNT; ++code)
        {
            if (!has(keyBits, code))
                continue;
            const char *element = nullptr;
            switch (code)
            {
                case BTN_SOUTH: element = "a"; break;
                case BTN_EAST: element = "b"; break;
                case BTN_NORTH: element = northOnTop ? "y" : "x"; break;
                case BTN_WEST: element = northOnTop ? "x" : "y"; break;
                case BTN_TL: element = "leftshoulder"; break;
                case BTN_TR: element = "rightshoulder"; break;
                // The triggers as buttons, only when there are no trigger axes.
                case BTN_TL2: element = triggerAxes || triggersZr ? nullptr : "lefttrigger"; break;
                case BTN_TR2: element = triggerAxes || triggersZr ? nullptr : "righttrigger"; break;
                case BTN_SELECT: element = "back"; break;
                case BTN_START: element = "start"; break;
                case BTN_MODE: element = "guide"; break;
                case BTN_THUMBL: element = "leftstick"; break;
                case BTN_THUMBR: element = "rightstick"; break;
                case BTN_DPAD_UP: element = "dpup"; break;
                case BTN_DPAD_DOWN: element = "dpdown"; break;
                case BTN_DPAD_LEFT: element = "dpleft"; break;
                case BTN_DPAD_RIGHT: element = "dpright"; break;
                default: break; // BTN_C, BTN_Z and friends have no SDL name
            }
            if (element != nullptr)
                map += std::string(element) + ":b" + std::to_string(index) + ",";
            ++index;
        }

        // The kernel's gamepad convention: X/Y the left stick, Z/RZ the right
        // stick, GAS the right trigger and BRAKE the left; pads that report the
        // right stick as RX/RY are handled too.
        int axis = 0;
        bool hat = false;
        for (int code = 0; code < ABS_CNT; ++code)
        {
            if (!has(absBits, code))
                continue;
            if (code >= ABS_HAT0X && code <= ABS_HAT3Y)
            {
                hat = true;
                ++code; // the Y half of the hat pair
                continue;
            }
            const char *element = nullptr;
            switch (code)
            {
                case ABS_X: element = "leftx"; break;
                case ABS_Y: element = "lefty"; break;
                case ABS_Z: element = triggersZr ? "lefttrigger" : "rightx"; break;
                case ABS_RZ: element = triggersZr ? "righttrigger" : "righty"; break;
                case ABS_RX: element = rightStickZr ? nullptr : "rightx"; break;
                case ABS_RY: element = rightStickZr ? nullptr : "righty"; break;
                case ABS_GAS: element = "righttrigger"; break;
                case ABS_BRAKE: element = "lefttrigger"; break;
                default: break;
            }
            if (element != nullptr)
                map += std::string(element) + ":a" + std::to_string(axis) + ",";
            ++axis;
        }
        if (hat)
            map += "dpup:h0.1,dpdown:h0.4,dpleft:h0.8,dpright:h0.2,";
        map += "platform:Linux,";
        out = map;
        return true;
    }
    return fail(sawNonGamepad ? "the matching device is not a gamepad" : "no evdev node with a matching id");
}
#endif

// A pad GLFW has no mapping for is not a gamepad at all: it gets ignored, and
// the port silently reads whichever other device is connected. That is not an
// exotic case - the same controller over USB and over Bluetooth are two
// different GUIDs (bus, product and firmware revision all feed into it), and a
// firmware update changes the revision bytes. Derive a mapping from the device
// itself so it works whatever it reports.
static void ps2MapUnrecognisedPads()
{
#if defined(__linux__)
    // Host thread only. Deriving a mapping walks /dev/input and ioctls every
    // device, which is far too slow to run from the emulated game thread: it
    // stalled the game for a good fraction of a second, which showed up as
    // frame hitches and as the sound engine's audio arriving in bursts.
    if (!ps2IsHostThread())
        return;
    const PadSnapshot snapshot = padSnapshot();
    // A device GLFW has no mapping for is usually not a gamepad at all - a
    // keyboard or mouse exposing a phantom joystick node - and deriving one for
    // those means opening and ioctl'ing the whole input tree for nothing. Only
    // look at names that name a pad family, and only ever try a given GUID once.
    static std::mutex s_mutex;
    static std::set<std::string> s_attempted;
    std::string generated;
    {
        std::lock_guard lock(s_mutex);
        for (int i = 0; i < 4; ++i)
        {
            if (!snapshot.present[i] || snapshot.mapped[i] || snapshot.name[i].empty())
                continue;
            std::string lower = snapshot.name[i];
            std::transform(lower.begin(), lower.end(), lower.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            static const char *const kFamilies[] = {"xbox", "x-box", "dualsense", "dualshock",
                                                    "playstation", "ps4", "ps5", "switch",
                                                    "pro controller", "steam", "8bitdo", "gamepad"};
            bool family = false;
            for (const char *needle : kFamilies)
                family = family || lower.find(needle) != std::string::npos;
            // A PlayStation pad's motion sensors and touchpad are devices of
            // their own with the pad's GUID. They are no gamepads, and a
            // mapping made for one replaces the pad's own, which is right.
            if (!family || lower.find("motion sensors") != std::string::npos || lower.find("touchpad") != std::string::npos)
                continue;
            bool sameAsMapped = false;
            for (int j = 0; j < 4; ++j)
                sameAsMapped = sameAsMapped || (snapshot.mapped[j] && snapshot.guid[j] == snapshot.guid[i]);
            if (sameAsMapped)
                continue;
            const char *guid = glfwGetJoystickGUID(i);
            if (guid == nullptr || s_attempted.count(guid) != 0u)
                continue;
            s_attempted.insert(guid);
            std::string mapping;
            if (ps2BuildEvdevMapping(guid, snapshot.name[i], mapping))
                generated += mapping + "\n";
        }
    }
    if (generated.empty())
        return;
    if (glfwUpdateGamepadMappings(generated.c_str()))
        std::fprintf(stderr, "[pad] derived mapping(s) from the device:\n%s", generated.c_str());
#endif
}

// Host buttons (ps2controls::HostButton) as raylib numbers them.
static const int kRaylibButton[ps2controls::kHostButtonCount] = {
    GAMEPAD_BUTTON_RIGHT_FACE_DOWN, GAMEPAD_BUTTON_RIGHT_FACE_RIGHT, GAMEPAD_BUTTON_RIGHT_FACE_LEFT,
    GAMEPAD_BUTTON_RIGHT_FACE_UP, GAMEPAD_BUTTON_LEFT_TRIGGER_1, GAMEPAD_BUTTON_RIGHT_TRIGGER_1,
    GAMEPAD_BUTTON_LEFT_TRIGGER_2, GAMEPAD_BUTTON_RIGHT_TRIGGER_2, GAMEPAD_BUTTON_LEFT_THUMB,
    GAMEPAD_BUTTON_RIGHT_THUMB, GAMEPAD_BUTTON_MIDDLE_LEFT, GAMEPAD_BUTTON_MIDDLE_RIGHT,
    GAMEPAD_BUTTON_LEFT_FACE_UP, GAMEPAD_BUTTON_LEFT_FACE_DOWN, GAMEPAD_BUTTON_LEFT_FACE_LEFT,
    GAMEPAD_BUTTON_LEFT_FACE_RIGHT};

bool ps2HostButtonDown(int hostButton)
{
    if (hostButton < 0 || hostButton >= ps2controls::kHostButtonCount)
        return false;
    // PS2X_HOST_BUTTON_TEST=<seconds>:<host button> (scripted tests): that
    // button for half a second.
    static const std::pair<double, int> s_test = []()
    {
        double at = -1.0;
        int button = -1;
        if (const char *env = std::getenv("PS2X_HOST_BUTTON_TEST"))
            std::sscanf(env, "%lf:%d", &at, &button);
        return std::make_pair(at, button);
    }();
    if (hostButton == s_test.second && GetTime() >= s_test.first && GetTime() < s_test.first + 0.5)
        return true;
    const int pad = ps2ActiveGamepad();
    if (pad < 0)
        return false;
    if (IsGamepadButtonDown(pad, kRaylibButton[hostButton]))
        return true;
    if (hostButton == ps2controls::PadLT || hostButton == ps2controls::PadRT)
        return GetGamepadAxisMovement(pad, hostButton == ps2controls::PadLT ? GAMEPAD_AXIS_LEFT_TRIGGER
                                                                            : GAMEPAD_AXIS_RIGHT_TRIGGER) > 0.3f;
    return false;
}

int ps2ChooseGamepad(const Ps2PadUse (&pads)[4], int current, double realIdle)
{
    if (current < 0 || current >= 4 || !pads[current].usable)
        current = -1;
    const auto usedPad = [&](bool copy)
    {
        if (current >= 0 && pads[current].copy == copy && pads[current].used)
            return current;
        for (int i = 0; i < 4; ++i)
            if (pads[i].usable && pads[i].copy == copy && pads[i].used)
                return i;
        return -1;
    };
    if (const int real = usedPad(false); real >= 0)
        return real;
    if (realIdle >= 1.0)
        if (const int copy = usedPad(true); copy >= 0)
            return copy;
    if (current >= 0)
        return current;
    for (const bool copy : {false, true})
        for (int i = 0; i < 4; ++i)
            if (pads[i].usable && pads[i].copy == copy)
                return i;
    return -1;
}

int ps2ActiveGamepad()
{
    // Called on every pad read (several times a frame) and again from the host
    // frame loop, and the body below copies a snapshot holding twelve strings
    // and queries GLFW for up to four pads. The answer only changes when the
    // player actually touches something, so compute it once per presented frame
    // and let the rest of that frame's calls be an atomic load. Profiled at
    // ~4.5% of the game thread before this (mostly malloc/free from the
    // snapshot copy), which is a lot for a question with a one-frame answer.
    extern std::atomic<uint64_t> g_ps2PresentedFrameCounter;
    static std::atomic<uint64_t> s_cachedFrame{~0ull};
    static std::atomic<int> s_cachedValue{-1};
    const uint64_t frame = g_ps2PresentedFrameCounter.load(std::memory_order_relaxed);
    if (s_cachedFrame.load(std::memory_order_relaxed) == frame)
        return s_cachedValue.load(std::memory_order_relaxed);

    ps2ApplyGamepadMappings();
    const PadSnapshot snapshot = padSnapshot();
    int active = -1;
    {
        std::lock_guard lock(g_preferredPadMutex);
        if (!g_preferredPad.empty())
        {
            // The pinned name first among real gamepads, then among any joystick
            // (an unrecognised pad is honoured, but say so: it will not respond
            // until it has a mapping, and saying it every call would flood).
            for (int i = 0; i < 4 && active < 0; ++i)
                if (snapshot.mapped[i] && snapshot.name[i] == g_preferredPad)
                    active = i;
            if (active < 0)
            {
                for (int i = 0; i < 4 && active < 0; ++i)
                    if (snapshot.present[i] && snapshot.name[i] == g_preferredPad)
                        active = i;
                static std::string s_warned;
                if (active >= 0 && s_warned != g_preferredPad)
                {
                    s_warned = g_preferredPad;
                    std::fprintf(stderr,
                                 "[pad] '%s' is connected but GLFW has no mapping for it; "
                                 "it will not respond\n",
                                 g_preferredPad.c_str());
                }
            }
        }
    }
    if (active < 0)
    {
        // Automatic: the controller last used. Only real gamepads count, so a
        // keyboard or mouse can never win a slot.
        static std::atomic<int> s_auto{-1};
        // Sticks count as used when moved from where they rested when first
        // seen (some devices rest at -1).
        static float s_rest[4][4];
        static bool s_restKnown[4]{};
        bool sonyPad = false;
        for (int i = 0; i < 4; ++i)
            sonyPad = sonyPad || (snapshot.mapped[i] && snapshot.guid[i].compare(8, 4, "4c05") == 0);
        const auto look = [&](int pad)
        {
            Ps2PadUse use;
            use.usable = snapshot.mapped[pad];
            if (!use.usable)
            {
                s_restKnown[pad] = false;
                return use;
            }
            // Steam's virtual gamepad: vendor 28de, product 11ff. On Windows it
            // (and DS4Windows') is an XInput pad like any other; beside a
            // PlayStation pad, which never is one, it counts as its copy. A
            // real Xbox pad there still works: a copy waits for a second only.
            use.copy = (snapshot.guid[pad].compare(8, 4, "de28") == 0 && snapshot.guid[pad].compare(16, 4, "ff11") == 0) ||
                       (sonyPad && snapshot.guid[pad].compare(0, 12, "78696e707574") == 0); // "xinput"
            if (!s_restKnown[pad])
            {
                for (int axis = 0; axis < 4; ++axis)
                    s_rest[pad][axis] = GetGamepadAxisMovement(pad, axis);
                s_restKnown[pad] = true;
            }
            for (int button = GAMEPAD_BUTTON_LEFT_FACE_UP; button <= GAMEPAD_BUTTON_RIGHT_THUMB; ++button)
                use.used = use.used || IsGamepadButtonDown(pad, button);
            use.touched = use.used;
            for (int axis = 0; axis < 4; ++axis)
            {
                const float off = std::fabs(GetGamepadAxisMovement(pad, axis) - s_rest[pad][axis]);
                use.used = use.used || off > 0.5f;
                use.touched = use.touched || off > 0.15f;
            }
            return use;
        };
        static double s_realTouched = -10.0;
        Ps2PadUse pads[4];
        for (int i = 0; i < 4; ++i)
        {
            pads[i] = look(i);
            if (pads[i].touched && !pads[i].copy)
                s_realTouched = GetTime();
        }
        const int current = ps2ChooseGamepad(pads, s_auto.load(std::memory_order_relaxed), GetTime() - s_realTouched);
        s_auto.store(current, std::memory_order_relaxed);
        active = current;
    }
    static std::atomic<int> s_logged{-2};
    if (s_logged.exchange(active, std::memory_order_relaxed) != active)
    {
        std::string all;
        for (int i = 0; i < 4; ++i)
            if (snapshot.present[i])
                all += " [" + std::to_string(i) + "] " + snapshot.name[i] +
                       (snapshot.mapped[i] ? "" : " (not a gamepad - ignored)");
        if (active >= 0)
            std::fprintf(stderr, "[pad] using controller %d: %s (connected:%s)\n", active,
                         snapshot.name[active].c_str(), all.c_str());
        else
            std::fprintf(stderr, "[pad] no controller (connected:%s)\n", all.empty() ? " none" : all.c_str());
        std::string line = "[pad] selection -> active=" + std::to_string(active);
        if (active >= 0)
            line += " '" + snapshot.name[active] + "'";
        line += " connected:" + all + "\n";
        ps2PadDebugLog(line.c_str());
    }
    s_cachedValue.store(active, std::memory_order_relaxed);
    s_cachedFrame.store(frame, std::memory_order_relaxed);
    return active;
}

// What a connected pad is, from its name: GLFW's own name when the pad is in
// its database, the name from our supplement otherwise ("Microsoft X-Box One
// S pad", hence the hyphenated spelling below).
// What a connected pad is. The raw device name is not enough: a DualShock 4
// reports itself as "Wireless Controller" with no PlayStation wording at all.
// Prefer GLFW's database name (the semantic one - "PS4 Controller") and fall
// back to the vendor id from the GUID.
static PS2InputDevice gamepadDeviceKind(int pad)
{
    if (pad < 0 || pad >= 4)
        return PS2InputDevice::Keyboard;
    const PadSnapshot snapshot = padSnapshot();
    const std::string &preferred = !snapshot.gamepadName[pad].empty() ? snapshot.gamepadName[pad] : snapshot.name[pad];
    std::string name = preferred;
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    unsigned vendor = 0, product = 0;
    const std::string &guid = snapshot.guid[pad];
    if (guid.size() == 32)
    {
        const auto byte = [&guid](int i)
        {
            unsigned value = 0;
            std::sscanf(guid.c_str() + i * 2, "%2x", &value);
            return value;
        };
        vendor = byte(4) | (byte(5) << 8);
        product = byte(8) | (byte(9) << 8);
    }
    // Sony: 0x0ce6 is the DualSense, 0x0df2 the DualSense Edge; the rest are
    // DualShock 3/4.
    const bool sony = vendor == 0x054c;
    const bool sonyPs5 = sony && (product == 0x0ce6 || product == 0x0df2);
    if (name.find("dualsense") != std::string::npos || name.find("ps5") != std::string::npos || sonyPs5)
        return PS2InputDevice::DualSense;
    if (name.find("dualshock") != std::string::npos || name.find("playstation") != std::string::npos ||
        name.find("ps4") != std::string::npos || name.find("ps3") != std::string::npos || sony)
        return PS2InputDevice::DualShock;
    if (name.find("xbox") != std::string::npos || name.find("x-box") != std::string::npos)
        return PS2InputDevice::Xbox;
    if (name.find("steam") != std::string::npos)
        return PS2InputDevice::Steam;
    if (name.find("switch") != std::string::npos || name.find("pro controller") != std::string::npos)
        return PS2InputDevice::Switch;
    return PS2InputDevice::Generic; // e.g. 8BitDo etc.: Xbox-style ABXY layout
}

// The device the player last used is what the automatic prompts follow: the
// keyboard while typing, the pad as soon as it is touched. -1 until something
// is used (then the active pad, or the keyboard with no pad at all).
std::atomic<int> g_lastInputDevice{-1};

bool ps2PadDebugEnabled()
{
    static const bool s_enabled = std::getenv("PS2X_PAD_DEBUG") != nullptr;
    return s_enabled;
}

// Appends one line to padlog.txt in the working directory (like the F8 dumps)
// and in the config folder (~/.config/ps2recomp/padlog.txt), so a run can be
// shared without redirecting stderr, and echoes a short form to stderr.
void ps2PadDebugLog(const char *line)
{
    if (!ps2PadDebugEnabled())
        return;
    static FILE *s_file = std::fopen("padlog.txt", "a");
    static FILE *s_configFile = []() -> FILE *
    {
        const std::filesystem::path path =
            std::filesystem::path(ps2HostSettingsPath()).parent_path() / "padlog.txt";
        return std::fopen(path.string().c_str(), "a");
    }();
    for (FILE *sink : {s_file, s_configFile})
    {
        if (sink != nullptr)
        {
            std::fputs(line, sink);
            std::fflush(sink);
        }
    }
    std::fputs(line, stderr);
}

PS2InputDevice ps2InputDeviceKind()
{
    const int last = g_lastInputDevice.load(std::memory_order_relaxed);
    if (last >= 0)
        return static_cast<PS2InputDevice>(last);
    return gamepadDeviceKind(ps2ActiveGamepad());
}

namespace
{
    // "First time in a car" hint: once per save. The save is identified by the
    // card's save folder (BASLUS-...), which stays the same when the game writes
    // to it, so re-saving does not bring the hint back.
    std::string radioHintSaveKey()
    {
        std::error_code ec;
        std::filesystem::path root;
        if (const char *env = std::getenv("PS2X_MC_ROOT"); env != nullptr && *env != '\0')
            root = env;
        else
            root = ps2ExecutableDirectory() / "mc0";
        std::string key;
        for (const auto &entry : std::filesystem::directory_iterator(root, ec))
        {
            if (ec)
                break;
            if (!entry.is_directory(ec))
                continue;
            if (!key.empty())
                key += "+";
            key += entry.path().filename().string();
        }
        if (key.empty())
            key = "default";
        return key;
    }

    std::filesystem::path radioHintSeenFile()
    {
        return std::filesystem::path(ps2ConfigDirectory()) / "radio_hint_seen.txt";
    }

    bool radioHintAlreadySeen(const std::string &key)
    {
        std::ifstream in(radioHintSeenFile());
        std::string line;
        while (std::getline(in, line))
            if (line == key)
                return true;
        return false;
    }

    void radioHintRemember(const std::string &key)
    {
        std::error_code ec;
        std::filesystem::create_directories(radioHintSeenFile().parent_path(), ec);
        std::ofstream out(radioHintSeenFile(), std::ios::app);
        if (out)
            out << key << "\n";
    }

    double g_radioHintUntil = 0.0;
    std::string g_radioHintText;

    void radioHintForce()
    {
        const bool keyboard = ps2InputDeviceKind() == PS2InputDevice::Keyboard;
        g_radioHintText = keyboard ? "Hold M to turn the radio off" : "Hold D-pad Down to turn the radio off";
        g_radioHintUntil = GetTime() + 7.0;
    }

    void radioHintVehicleEntered()
    {
        static const bool s_off = std::getenv("PS2X_NO_RADIO_HINT") != nullptr;
        if (s_off)
            return;
        const std::string key = radioHintSaveKey();
        if (radioHintAlreadySeen(key))
            return;
        radioHintRemember(key);
        // Same choice the button prompts make: the last device actually used.
        const bool keyboard = ps2InputDeviceKind() == PS2InputDevice::Keyboard;
        g_radioHintText = keyboard ? "Hold M to turn the radio off"
                                   : "Hold D-pad down to turn the radio off";
        g_radioHintUntil = GetTime() + 7.0;
        std::fprintf(stderr, "[radio] hint for save '%s'\n", key.c_str());
    }
}

bool ps2RadioHintText(char *out, size_t size)
{
    if (out == nullptr || size == 0u || g_radioHintUntil == 0.0)
        return false;
    if (GetTime() > g_radioHintUntil)
    {
        g_radioHintUntil = 0.0;
        return false;
    }
    std::snprintf(out, size, "%s", g_radioHintText.c_str());
    return true;
}

static bool padButtonOrStickUsed(int pad)
{
    if (pad < 0)
        return false;
    for (int b = GAMEPAD_BUTTON_LEFT_FACE_UP; b <= GAMEPAD_BUTTON_LEFT_THUMB; ++b)
        if (IsGamepadButtonPressed(pad, static_cast<GamepadButton>(b)))
            return true;
    for (int a = GAMEPAD_AXIS_LEFT_X; a <= GAMEPAD_AXIS_RIGHT_Y; ++a)
        if (std::fabs(GetGamepadAxisMovement(pad, static_cast<GamepadAxis>(a))) > 0.5f)
            return true;
    return false;
}

bool PSPadBackend::readState(int /*port*/, int /*slot*/, uint8_t *data, size_t size)
{
    if (!data || size < 32)
        return false;

    // Auto prompts follow the last used device, not the first connected one:
    // any bound key / mouse button / the wheel means the keyboard, a pad
    // button press or a stick moved past half way means that pad.
    {
        const PS2HostSettings &settings = ps2HostSettings();
        const int pad = ps2ActiveGamepad();
        const bool padUsed = padButtonOrStickUsed(pad);
        bool keyboardUsed = false;
        int keyboardTrigger = -1; // action index*2+slot, or -2 for the mouse wheel
        for (int a = 0; a < ps2controls::kActionCount && !keyboardUsed; ++a)
        {
            for (int slot = 0; slot < 2 && !keyboardUsed; ++slot)
            {
                const int binding = settings.keys[a][slot];
                if (binding == ps2controls::kNone)
                    continue;
                const bool pressed = binding >= ps2controls::kMouseBase
                                         ? IsMouseButtonPressed(binding - ps2controls::kMouseBase)
                                         : IsKeyPressed(binding);
                if (pressed)
                {
                    keyboardUsed = true;
                    keyboardTrigger = a * 2 + slot;
                }
            }
        }
        if (!keyboardUsed && GetMouseWheelMove() != 0.0f)
        {
            keyboardUsed = true;
            keyboardTrigger = -2;
        }
        if (padUsed || keyboardUsed)
        {
            const int device = padUsed ? static_cast<int>(gamepadDeviceKind(pad))
                                       : static_cast<int>(PS2InputDevice::Keyboard);
            static const bool s_debugDevice = std::getenv("PS2X_PAD_DEBUG") != nullptr;
            static int s_lastDevice = -1;
            if (s_debugDevice && device != s_lastDevice)
            {
                if (padUsed)
                    std::fprintf(stderr, "[pad] input device -> %d (controller %d)\n", device, pad);
                else if (keyboardTrigger == -2)
                    std::fprintf(stderr, "[pad] input device -> keyboard (mouse wheel)\n");
                else
                    std::fprintf(stderr, "[pad] input device -> keyboard (action %d slot %d, binding %d)\n",
                                 keyboardTrigger / 2, keyboardTrigger % 2,
                                 settings.keys[keyboardTrigger / 2][keyboardTrigger % 2]);
                s_lastDevice = device;
            }
            g_lastInputDevice.store(device, std::memory_order_relaxed);
        }
    }

    std::memset(data, 0, 32);
    data[0] = 0x01;
    data[1] = kPadAnalogMarker;
    data[2] = 0xFF;
    data[3] = 0xFF;
    data[4] = data[5] = data[6] = data[7] = kPadStickCenter;
    // Radio on/off: hold D-pad Down on the controller for 0.75 s, or press "M" on
    // the keyboard. The Mods settings toggle can disable both. Track skip: a
    // single press of D-pad Right / Left skips the music folder track (the
    // keyboard uses F10 for next). Only while driving and outside every menu:
    // the same D-pad scrolls the menus (and walks, in the Classic layout), and a
    // long scroll used to switch the radio off unnoticed.
    {
        const PS2HostSettings &settings = ps2HostSettings();
        static Ps2HoldButton s_padHold, s_keyHold;
        static bool s_dpadPrev[2] = {};
        static int s_lastStation = -1;    // tuned before the radio went off
        static double s_restoredAt = -10.0;
        const int pad = ps2ActiveGamepad();
        const double now = GetTime();
        const bool blocked = g_ps2SettingsMenuOpen.load(std::memory_order_relaxed) || ps2RetryScreenIsOpen() ||
                             (m_menuProbe && m_menuRdram && m_menuProbe(m_menuRdram)) ||
                             !(m_vehicleProbe && m_rdram && m_vehicleProbe(m_rdram));
        const int station = ps2RadioWheelCurrent();
        if (!blocked && !ps2MusicStationRadioOff() && now - s_restoredAt > 3.0 && station >= 0 &&
            (station != kRadioWheelCustom || ps2MusicStationTrackCount() != 0u))
            s_lastStation = station;
        const bool key = s_keyHold.update(IsKeyDown(KEY_M), blocked, now, 0.0);
        const bool held = s_padHold.update(pad >= 0 && IsGamepadButtonDown(pad, GAMEPAD_BUTTON_LEFT_FACE_DOWN),
                                           blocked || ps2controls::forklift() == 1, now, 0.75); // there it lowers the forks
        if (settings.radioOffEnabled && (key || held))
        {
            const bool off = !ps2MusicStationRadioOff();
            // Off re-tunes the game to its silent slot (see game_overrides.cpp),
            // so on has to tune the station from before again.
            if (!off && station == kRadioWheelOff && s_lastStation >= 0)
            {
                ps2RadioWheelChoose(s_lastStation);
                s_restoredAt = now;
            }
            else
                ps2MusicStationSetRadioOff(off);
            std::fprintf(stderr, "[pad] radio %s (%s) at %.1f s\n", off ? "off" : "on", key ? "M" : "D-pad", now);
        }
        if (pad >= 0)
        {
            const bool dpadNext = IsGamepadButtonDown(pad, GAMEPAD_BUTTON_LEFT_FACE_RIGHT);
            const bool dpadPrev = IsGamepadButtonDown(pad, GAMEPAD_BUTTON_LEFT_FACE_LEFT);
            if (dpadNext && !s_dpadPrev[0] && !blocked)
                ps2MusicStationNextTrack();
            if (dpadPrev && !s_dpadPrev[1] && !blocked)
                ps2MusicStationPrevTrack();
            s_dpadPrev[0] = dpadNext;
            s_dpadPrev[1] = dpadPrev;
        }
        else
        {
            s_dpadPrev[0] = s_dpadPrev[1] = false;
        }
    }

    // Controller buttons and keys still held when the menu closes (Circle /
    // Options closing it, Enter on Resume) stay with the menu until released.
    static bool s_padHeldByMenu = false, s_keysHeldByMenu = false;
    if (g_ps2SettingsMenuOpen.load(std::memory_order_relaxed))
    {
        s_padHeldByMenu = s_keysHeldByMenu = true;
        return true; // the settings menu has the keyboard, mouse and controller
    }

    uint16_t btns = 0xFFFFu;
    // Analog pressure per PS2 button, indexed by its bit (Cross is 14, Square
    // 15, ...). Filled from the analog triggers, which stand in for the
    // pressure-sensitive face buttons the DualShock 2 had.
    uint8_t pressure[16]{};
    // Full trigger travel maps to this raw pressure. The game reads the byte,
    // multiplies it by 4 and clamps at 255 (FUN_002843d8 -> func_284370), so a
    // raw 0..255 saturates at a quarter of the travel and the throttle feels
    // like a switch. 64 puts the game's whole range across the whole travel.
    static const float s_pressureMax = []()
    {
        const char *env = std::getenv("PS2X_PAD_PRESSURE_MAX");
        const float value = env != nullptr ? std::strtof(env, nullptr) : 64.0f;
        return std::clamp(value, 8.0f, 255.0f);
    }();
    auto clearBit = [&btns](uint16_t mask)
    { btns &= ~mask; };
    auto press = [&clearBit](int ps2Button)
    {
        if (ps2Button >= 0 && ps2Button < ps2controls::kPs2ButtonCount)
            clearBit(static_cast<uint16_t>(1u << ps2Button));
    };

    const bool driving = m_vehicleProbe && m_rdram && m_vehicleProbe(m_rdram);
    if (m_forkliftProbe)
        ps2controls::setForklift(driving && m_forkliftProbe(m_rdram) ? 1 : 0);
    {
        static bool s_lastDrivingForHint = false;
        static bool s_testDone = false;
        static const bool s_hintTest = std::getenv("PS2X_RADIO_HINT_TEST") != nullptr;
        if (s_hintTest && !s_testDone)
        {
            s_testDone = true;
            // =1: show it without a car (screenshot test). Anything else: run the
            // real path, including the once-per-save bookkeeping.
            g_radioHintUntil = 0.0;
            if (std::strcmp(std::getenv("PS2X_RADIO_HINT_TEST"), "1") == 0)
                radioHintForce();
            else
                radioHintVehicleEntered();
        }
        else if (driving && !s_lastDrivingForHint)
            radioHintVehicleEntered();
        s_lastDrivingForHint = driving;
    }
    const bool inMenu = m_menuProbe && m_menuRdram && m_menuProbe(m_menuRdram);
    static const bool s_debug = std::getenv("PS2X_PAD_DEBUG") != nullptr;
    static bool s_lastDriving = false, s_lastMenu = false;
    if (s_debug && (driving != s_lastDriving || inMenu != s_lastMenu))
    {
        s_lastDriving = driving;
        s_lastMenu = inMenu;
        std::fprintf(stderr, "[pad] driving=%d menu=%d\n", driving ? 1 : 0, inMenu ? 1 : 0);
    }
    const PS2HostSettings &settings = ps2HostSettings();
    // The game's pause menu / map uses its own fixed layout (classic PS2 by
    // default): gameplay remaps never change how the menus navigate, and the
    // menu layout never leaks into gameplay.
    const int context = inMenu ? ps2controls::Menus : (driving ? ps2controls::InVehicle : ps2controls::OnFoot);
    ps2controls::setCurrentContext(context);
    // Free aim (see PSPadBackend::setFreeAimProbe): the lock-on button (R1)
    // is withheld and the aim is reported instead.
    const bool freeAimAllowed = settings.freeAim && context == ps2controls::OnFoot && m_freeAimProbe != nullptr &&
                                m_freeAimRdram != nullptr && m_freeAimProbe(m_freeAimRdram);
    bool freeAimHeld = false;
    bool moving = false; // movement input this frame (movingInput())
    constexpr int kPs2R1 = 11;
    // The game's pause flag only becomes visible next frame, so the prompt
    // art would show the gameplay keys for one frame after pressing Start.
    // A fresh Start press predicts the toggle for the art only; the pad
    // mapping keeps the real context until the flag is seen. The prompt
    // layers are rebuilt here, early in the frame, so the new art lands
    // before this frame's draw.
    {
        const int pad = ps2ActiveGamepad();
        bool startPressed = pad >= 0 && IsGamepadButtonPressed(pad, GAMEPAD_BUTTON_MIDDLE_RIGHT);
        if (!startPressed)
        {
            auto pressedKey = [](int binding)
            { return binding != ps2controls::kNone && binding < ps2controls::kMouseBase && IsKeyPressed(binding); };
            startPressed = pressedKey(settings.keys[ps2controls::Pause][0]) ||
                           pressedKey(settings.keys[ps2controls::Pause][1]);
        }
        const int predicted = inMenu ? (driving ? ps2controls::InVehicle : ps2controls::OnFoot) : ps2controls::Menus;
        ps2PromptArtSetContext(startPressed ? predicted : -1);
    }
    ps2ModsRefreshButtonPromptsIfNeeded();

    // Gamepad: each host button maps to a PS2 button per context (the
    // Classic / Modern / Custom layout in the settings), sticks as they are.
    const int kGamepad = ps2ActiveGamepad();
    if (kGamepad >= 0)
    {
        bool hostDown[ps2controls::kHostButtonCount]{};
        // How far each host button is pulled, for the analog triggers. The
        // DualShock 2's face buttons were pressure-sensitive and the game reads
        // that pressure - in a vehicle the triggers are accelerate and brake -
        // so an all-or-nothing trigger makes driving either flat out or stopped.
        float hostPressure[ps2controls::kHostButtonCount]{};
        bool anyDown = false;
        for (int b = 0; b < ps2controls::kHostButtonCount; ++b)
        {
            bool down = IsGamepadButtonDown(kGamepad, kRaylibButton[b]);
            // Analog triggers (rest at -1) on pads without trigger buttons.
            if (b == ps2controls::PadLT || b == ps2controls::PadRT)
            {
                const int trigger = (b == ps2controls::PadLT) ? 0 : 1;
                const float axis = GetGamepadAxisMovement(
                    kGamepad, trigger == 0 ? GAMEPAD_AXIS_LEFT_TRIGGER : GAMEPAD_AXIS_RIGHT_TRIGGER);
                // raylib reports a trigger from -1 (released) to 1 (fully
                // pulled). The lowest value ever seen is taken as the rest
                // point, and the axis is only trusted as analog once it has
                // rested low: a pad whose mapping has no trigger axis at all
                // reports something else there, and must not become a throttle
                // that creeps on its own.
                static float s_triggerRest[2] = {0.0f, 0.0f};
                s_triggerRest[trigger] = std::min(s_triggerRest[trigger], axis);
                const float rest = s_triggerRest[trigger];
                hostPressure[b] = (rest <= -0.5f)
                                      ? std::clamp((axis - rest) / (1.0f - rest), 0.0f, 1.0f)
                                      : 0.0f;
                (trigger == 0 ? g_ps2PadTriggerLeft : g_ps2PadTriggerRight)
                    .store(hostPressure[b], std::memory_order_relaxed);
                // A small deadzone counts as pressed, so the full travel feeds
                // the pressure rather than only the upper half.
                down = down || hostPressure[b] > 0.1f;
            }
            hostDown[b] = down;
            anyDown = anyDown || down;
        }
        // Cheat combos by the buttons' Classic positions when the layout
        // remaps them (in Classic the game reads the combos itself).
        {
            static int s_classic[ps2controls::kContextCount][ps2controls::kHostButtonCount];
            static bool s_classicReady = false;
            if (!s_classicReady)
            {
                ps2controls::presetGamepad(ps2controls::GamepadLayout::Classic, s_classic);
                s_classicReady = true;
            }
            const auto &map = ps2HostSettings().gamepadMap;
            if (std::memcmp(map[ps2controls::OnFoot], s_classic[ps2controls::OnFoot], sizeof(s_classic[0])) != 0)
            {
                static const uint32_t kClassicBit[ps2controls::kHostButtonCount] = {
                    0x4000, 0x2000, 0x8000, 0x1000, 0x0400, 0x0800, 0x0100, 0x0200, 0, 0, 0, 0,
                    0x0010, 0x0040, 0x0080, 0x0020};
                uint32_t classic = 0u;
                for (int b = 0; b < ps2controls::kHostButtonCount; ++b)
                    if (hostDown[b])
                        classic |= kClassicBit[b];
                ps2CheatsHostButtons(classic);
            }
        }
        if (s_padHeldByMenu && !anyDown)
            s_padHeldByMenu = false;
        if (!s_padHeldByMenu)
            for (int b = 0; b < ps2controls::kHostButtonCount; ++b)
            {
                // Every button follows the context's map: the menu context keeps
                // the classic layout, so the D-pad (and everything else)
                // navigates the game's menus under every gameplay layout.
                // D-pad Down also holds the radio on/off toggle (above).
                const int ps2Button = settings.gamepadMap[context][b];
                // Pressure is recorded even below the press threshold: a light
                // pull should modulate, not do nothing.
                if (hostPressure[b] > 0.0f && ps2Button >= 0 && ps2Button < 16)
                {
                    const uint8_t value = static_cast<uint8_t>(std::lround(hostPressure[b] * s_pressureMax));
                    if (value > pressure[ps2Button])
                        pressure[ps2Button] = value;
                }
                if (!hostDown[b])
                    continue;
                if (ps2Button == kPs2R1 && freeAimAllowed &&
                    settings.gamepadLayout != ps2controls::GamepadLayout::Classic)
                {
                    freeAimHeld = true;
                    continue;
                }
                press(ps2Button);
            }

        float lx = GetGamepadAxisMovement(kGamepad, GAMEPAD_AXIS_LEFT_X);
        float ly = GetGamepadAxisMovement(kGamepad, GAMEPAD_AXIS_LEFT_Y);
        float rx = GetGamepadAxisMovement(kGamepad, GAMEPAD_AXIS_RIGHT_X);
        float ry = GetGamepadAxisMovement(kGamepad, GAMEPAD_AXIS_RIGHT_Y);
        // The forks are hard to reach with the D-pad while the left stick
        // steers: outside the Classic layout the right one moves them too.
        if (ps2controls::forklift() == 1 && context == ps2controls::InVehicle &&
            settings.gamepadLayout != ps2controls::GamepadLayout::Classic)
        {
            if (const int fork = ps2ForkStick(rx, ry))
                press(fork > 0 ? 4 : 6); // the PS2 pad's D-pad up, down
            ry = 0.0f; // not the camera as well
        }
        data[6] = static_cast<uint8_t>(128 + lx * 127);
        data[7] = static_cast<uint8_t>(128 + ly * 127);
        data[4] = static_cast<uint8_t>(128 + rx * 127);
        data[5] = static_cast<uint8_t>(128 + ry * 127);
        moving = moving || std::fabs(lx) > 0.25f || std::fabs(ly) > 0.25f;
    }

    // Keyboard + mouse (modern GTA PC style by default, rebindable), merged
    // with the gamepad: raylib reports any joystick device as "gamepad
    // available" (e.g. gaming mouse dongles exposing /dev/input/js*), so the
    // keyboard is always read.
    {
        namespace pc = ps2controls;
        const bool captured = m_mouseCaptured.load(std::memory_order_relaxed);
        if (s_keysHeldByMenu)
        {
            s_keysHeldByMenu = false;
            for (int key = KEY_SPACE; key <= KEY_KB_MENU && !s_keysHeldByMenu; ++key)
                s_keysHeldByMenu = IsKeyDown(key);
        }
        auto bindingDown = [captured](int binding)
        {
            if (binding == pc::kNone)
                return false;
            if (binding >= pc::kMouseBase)
                return captured && IsMouseButtonDown(binding - pc::kMouseBase); // a click first captures the mouse
            return !s_keysHeldByMenu && (IsKeyDown(binding) || testKeyDown(binding));
        };
        auto held = [&](int action)
        { return bindingDown(settings.keys[action][0]) || bindingDown(settings.keys[action][1]); };

        enum : int
        {
            Select = 0, L3, R3, Start, Up, Right, Down, Left, L2, R2, L1, R1, Triangle, Circle, Cross, Square
        };
        // Menus and common actions. The menu keys work in the game's menus
        // only (their own row of bindings), and the gameplay bindings do not
        // leak into the menus.
        const bool inMenu = context == ps2controls::Menus;
        // Consume held Pause and Back bindings when the context changes.
        // A single press must not become a different command after opening
        // or closing the menu, even when both actions share a binding.
        auto heldInContext = [&](int action, bool &wasDown, bool &allowed, bool contextChanged)
        {
            const bool down = held(action);
            allowed = down && (!wasDown || (allowed && !contextChanged));
            wasDown = down;
            return allowed;
        };
        static bool s_pauseDown = false, s_backDown = false;
        static bool s_pauseAllowed = false, s_backAllowed = false, s_previousMenu = false;
        const bool contextChanged = inMenu != s_previousMenu;
        s_previousMenu = inMenu;
        const bool pause = heldInContext(pc::Pause, s_pauseDown, s_pauseAllowed, contextChanged);
        const bool back = heldInContext(pc::MenuBack, s_backDown, s_backAllowed, contextChanged);
        if (inMenu)
        {
            if (held(pc::MenuUp))
                press(Up);
            if (held(pc::MenuDown))
                press(Down);
            if (held(pc::MenuLeft))
                press(Left);
            if (held(pc::MenuRight))
                press(Right);
            if (held(pc::MenuAccept))
                press(Cross);
            if (back)
                press(Triangle);
            if (held(pc::MapTarget))
                press(Square); // the map's Target On/Off
            if (held(pc::MapLegend) && ps2MapOpen())
                press(Cross); // Legend On/Off
        }
        // Esc: in the game's menus it is Back (out of a page, then out of the
        // menu), elsewhere it opens the pause menu.
        if (pause)
            press(inMenu ? Triangle : Start);
        // Cutscene skip: Cross, but only while a cutscene plays (when the
        // probe is wired), so it cannot fire during normal gameplay.
        const bool cutscene =
            m_cutsceneProbe == nullptr || (m_cutsceneRdram != nullptr && m_cutsceneProbe(m_cutsceneRdram));
        static bool s_lastCutscene = false;
        if (m_cutsceneProbe != nullptr && cutscene != s_lastCutscene)
        {
            s_lastCutscene = cutscene;
            std::fprintf(stderr, "[pad] cutscene=%d\n", cutscene ? 1 : 0);
        }
        if (held(pc::SkipCutscene) && cutscene)
            press(Cross);
        if (!inMenu)
        {
            if (held(pc::EnterVehicle))
                press(Triangle);
            if (held(pc::CameraMode))
                press(Select);
            if (held(pc::LookBehind))
            {
                // On foot R3; in vehicles both look buttons (R3 starts the
                // side missions there).
                if (driving)
                    press(L2), press(R2);
                else
                    press(R3);
            }
            if (held(pc::SideMission))
                press(R3);
            if (held(pc::Fire))
                press(Circle);
        }
        {
            static bool s_fireDown = false;
            const bool fire = !inMenu && driving && held(pc::Fire);
            const int side = nextSideFire(m_sideFire.load(std::memory_order_relaxed), fire, s_fireDown,
                                          sideFireAllowed(),
                                          m_vehicleYaw.load(std::memory_order_relaxed));
            s_fireDown = fire;
            m_sideFire.store(side, std::memory_order_relaxed);
            if (side != 0)
                press(side < 0 ? L2 : R2);
        }

        // Left stick: WASD; in vehicles forward / back are the pedals. In the
        // game's menus the wheel zooms the map (R1 in, L1 out); navigation is
        // the menu keys above (arrows plus WASD).
        float moveX = 0.0f, moveY = 0.0f;
        if (inMenu && g_mapTargetPulse.load(std::memory_order_relaxed) > 0)
        {
            g_mapTargetPulse.fetch_sub(1, std::memory_order_relaxed);
            press(Square); // the map's "target" (place / remove the marker)
        }
        if (inMenu)
            for (int bit = 0; bit < 16; ++bit)
                if (g_injectFrames[bit].load(std::memory_order_relaxed) > 0)
                {
                    g_injectFrames[bit].fetch_sub(1, std::memory_order_relaxed);
                    press(bit);
                }
        for (int bit = 0; bit < 16; ++bit)
            if (g_gameInjectFrames[bit].load(std::memory_order_relaxed) > 0)
            {
                g_gameInjectFrames[bit].fetch_sub(1, std::memory_order_relaxed);
                press(bit);
            }
        if (inMenu)
        {
            const bool mapOwnsWheel = g_ps2MapWantsCapture && g_ps2MapWantsCapture();
            int zoom = m_wheelSteps.exchange(0, std::memory_order_relaxed);
            if (mapOwnsWheel)
            {
                zoom = 0;
                m_menuZoomPulse = 0;
            }
            if (zoom == 0 && !mapOwnsWheel)
            {
                // The wheel is also read by the mouse-look path when the mouse
                // is captured; either source gives at most one step per frame.
                const float wheel = GetMouseWheelMove();
                if (wheel != 0.0f)
                    zoom = wheel > 0.0f ? 1 : -1;
            }
            // Each notch holds the zoom button for a few frames; scrolling fast
            // queues several steps, so the hold (and the game's own repeat)
            // keeps up instead of one step per notch. The pad's L1/R1 buttons
            // are untouched.
            if (zoom != 0)
                m_menuZoomPulse = std::clamp(m_menuZoomPulse + zoom * 6, -48, 48);
            if (m_menuZoomPulse > 0)
                press(R1);
            else if (m_menuZoomPulse < 0)
                press(L1);
            m_menuZoomPulse += m_menuZoomPulse > 0 ? -1 : (m_menuZoomPulse < 0 ? 1 : 0);
        }
        else
        {
            if (held(pc::MoveLeft))
                moveX -= 1.0f;
            if (held(pc::MoveRight))
                moveX += 1.0f;
            if (driving)
            {
                if (held(pc::MoveForward))
                    press(Cross);
                if (held(pc::MoveBackward))
                    press(Square);
                if (held(pc::Handbrake))
                    press(R1);
                if (held(pc::Horn))
                    press(L3);
                if (held(pc::Radio))
                    press(L1);
                if (held(pc::LookLeft))
                    press(L2);
                if (held(pc::LookRight))
                    press(R2);
                // Bikes: the keyboard has no analog stick, so this pulls the
                // left stick back (hold accelerate for a wheelie) or forward
                // for a stoppie.
                if (held(pc::VehicleLeanBack))
                    moveY += 1.0f;
                if (held(pc::VehicleLeanForward))
                    moveY -= 1.0f;
                if (pc::forklift() == 1 && held(pc::ForkUp))
                    press(Up);
                if (pc::forklift() == 1 && held(pc::ForkDown))
                    press(Down);
            }
            else
            {
                if (held(pc::Sprint))
                    press(Cross);
                if (held(pc::Jump))
                    press(Square);
                if (held(pc::Interact))
                    press(L1);
                if (held(pc::Aim))
                {
                    if (freeAimAllowed)
                        freeAimHeld = true;
                    else
                        press(R1);
                }
                if (held(pc::MoveForward))
                    moveY -= 1.0f;
                if (held(pc::MoveBackward))
                    moveY += 1.0f;
            }
            moving = moving || moveX != 0.0f || moveY != 0.0f;
        }
        m_movingKeys.store(moveX != 0.0f || moveY != 0.0f, std::memory_order_relaxed);
        m_forwardKeys.store(moveY < 0.0f ? 1 : moveY > 0.0f ? -1 : 0, std::memory_order_relaxed);
        if (moveX != 0.0f)
            data[6] = static_cast<uint8_t>(128 + moveX * 127);
        if (moveY != 0.0f)
            data[7] = static_cast<uint8_t>(128 + moveY * 127);

        // Weapon cycling: mouse wheel / the Next weapon key, as short R2
        // (next) / L2 (previous) presses. In the game's menus the wheel is the
        // map zoom instead (above).
        if (!inMenu)
        {
            const int steps = m_wheelSteps.exchange(0, std::memory_order_relaxed);
            // Scroll wheel: opens the weapon wheel on foot and the radio wheel
            // in a vehicle (down = clockwise), or cycles weapons as before
            // (F2 > Gameplay Enhancements > Scroll wheel).
            if (steps != 0 && ps2PadScopeActive())
            {
                // The scope, binoculars or camera: each notch is a sixth of a second of zoom.
                const int notch = settings.fps60 ? 10 : 5;
                g_scopeZoomPulse.store(std::clamp(g_scopeZoomPulse.load(std::memory_order_relaxed) + steps * notch, -8 * notch, 8 * notch),
                                       std::memory_order_relaxed);
            }
            else if (steps != 0 && (driving || (settings.scrollOpensWheel && settings.weaponWheel)))
                g_wheelScrollPending.fetch_add(-steps, std::memory_order_relaxed);
            else if (m_weaponPulse == 0 && steps != 0)
                m_weaponPulse = steps < 0 ? 4 : -4;
            auto pressedNow = [](int binding)
            {
                if (binding == pc::kNone || binding >= pc::kMouseBase)
                    return binding >= pc::kMouseBase && IsMouseButtonPressed(binding - pc::kMouseBase);
                return IsKeyPressed(binding);
            };
            // The Next weapon key holds R2 for as long as it is held: a tap
            // still cycles, a hold opens the weapon wheel (ps2_weapon_wheel).
            auto heldNow = [](int binding)
            {
                if (binding == pc::kNone)
                    return false;
                return binding >= pc::kMouseBase ? IsMouseButtonDown(binding - pc::kMouseBase) : IsKeyDown(binding);
            };
            if (!driving && (heldNow(settings.keys[pc::NextWeapon][0]) || heldNow(settings.keys[pc::NextWeapon][1])))
                press(R2);
            (void)pressedNow;
            if (!driving && m_weaponPulse > 0)
                press(R2);
            if (!driving && m_weaponPulse < 0)
                press(L2);
            m_weaponPulse += m_weaponPulse > 0 ? -1 : (m_weaponPulse < 0 ? 1 : 0);
        }
    }

    // PS2X_FREE_AIM_TEST=<from>-<to>: hold the free aim between those
    // presented frames (headless tests; only where free aim applies).
    {
        static const std::pair<uint64_t, uint64_t> s_test = []()
        {
            unsigned long long from = 0, to = 0;
            if (const char *env = std::getenv("PS2X_FREE_AIM_TEST"))
                std::sscanf(env, "%llu-%llu", &from, &to);
            return std::make_pair(static_cast<uint64_t>(from), static_cast<uint64_t>(to));
        }();
        const uint64_t frame = testFrame();
        if (freeAimAllowed && frame >= s_test.first && frame < s_test.second)
            freeAimHeld = true;
    }
    // Radio wheel (Gameplay Enhancements): in a vehicle the game's L1 is the
    // radio button; a hold opens the wheel, so the press is held back until
    // it is known to be a tap (see ps2_radio_wheel.cpp). While the wheel is
    // open the right stick points at a station, not the camera.
    {
        constexpr int kPs2L1 = 10;
        const bool l1 = (btns & (1u << kPs2L1)) == 0u;
        const float sx = (static_cast<float>(data[4]) - 128.0f) / 127.0f;
        const float sy = (static_cast<float>(data[5]) - 128.0f) / 127.0f;
        const float mdx = g_radioWheelMouseX.exchange(0.0f, std::memory_order_relaxed);
        const float mdy = g_radioWheelMouseY.exchange(0.0f, std::memory_order_relaxed);
        int scroll = g_wheelScrollPending.exchange(0, std::memory_order_relaxed);
        // PS2X_WHEEL_SCROLL_TEST=<seconds>:<notches>[,...] (scripted tests):
        // mouse-wheel notches at those times (+ = down, clockwise).
        {
            static const char *s_test = std::getenv("PS2X_WHEEL_SCROLL_TEST");
            static size_t s_at = 0;
            if (s_test != nullptr && s_test[s_at] != '\0')
            {
                const std::string t = s_test + s_at;
                const size_t colon = t.find(':'), comma = t.find(',');
                if (colon != std::string::npos && GetTime() >= std::atof(t.c_str()))
                {
                    scroll += std::atoi(t.c_str() + colon + 1);
                    std::fprintf(stderr, "[pad] scroll test %d\n", std::atoi(t.c_str() + colon + 1));
                    s_at = comma == std::string::npos ? std::strlen(s_test) : s_at + comma + 1;
                }
            }
        }
        if (scroll != 0 && context == ps2controls::InVehicle)
            ps2RadioWheelScroll(scroll, true);
        else if (scroll != 0 && context == ps2controls::OnFoot)
            ps2WeaponWheelScroll(scroll, true);
        const bool l1ToGame = ps2RadioWheelFilterL1(l1, context == ps2controls::InVehicle, sx, sy, mdx, mdy);
        if (l1ToGame)
            btns &= static_cast<uint16_t>(~(1u << kPs2L1));
        else
        {
            btns |= static_cast<uint16_t>(1u << kPs2L1);
            pressure[kPs2L1] = 0u;
        }
        if (ps2RadioWheelOpen())
            data[4] = data[5] = kPadStickCenter;
    }
    // Weapon wheel (Gameplay Enhancements): on foot, a hold of the game's
    // weapon-cycle button (L2 / R2, wherever the layout puts it) opens the
    // wheel; a tap still cycles (held back until it is known to be a tap).
    {
        constexpr int kPs2L2 = 8, kPs2R2 = 9;
        const bool l2 = (btns & (1u << kPs2L2)) == 0u, r2 = (btns & (1u << kPs2R2)) == 0u;
        const float sx = (static_cast<float>(data[4]) - 128.0f) / 127.0f;
        const float sy = (static_cast<float>(data[5]) - 128.0f) / 127.0f;
        const float mdx = g_weaponWheelMouseX.exchange(0.0f, std::memory_order_relaxed);
        const float mdy = g_weaponWheelMouseY.exchange(0.0f, std::memory_order_relaxed);
        const unsigned toGame = ps2WeaponWheelFilter(l2, r2, context == ps2controls::OnFoot, sx, sy, mdx, mdy);
        for (int k = 0; k < 2; ++k)
        {
            const int bit = k == 0 ? kPs2L2 : kPs2R2;
            if (toGame & (1u << k))
                btns &= static_cast<uint16_t>(~(1u << bit));
            else
            {
                btns |= static_cast<uint16_t>(1u << bit);
                pressure[bit] = 0u;
            }
        }
        if (ps2WeaponWheelOpen())
            data[4] = data[5] = kPadStickCenter;
    }
    m_freeAimHeld.store(freeAimHeld, std::memory_order_relaxed);
    m_onFoot.store(context == ps2controls::OnFoot, std::memory_order_relaxed);
    m_aimHeld.store(context == ps2controls::OnFoot && (freeAimHeld || (btns & (1u << kPs2R1)) == 0u), std::memory_order_relaxed);
    m_movingInput.store(moving, std::memory_order_relaxed);
    {
        // Whether the player is scrolling with the D-pad / left stick (bits 4-7
        // pressed are active-low; sticks off centre), for the map speed-up.
        const bool dpad = (btns & 0x00F0u) != 0x00F0u;
        const bool stick = std::abs(static_cast<int>(data[6]) - 128) > 40 || std::abs(static_cast<int>(data[7]) - 128) > 40;
        g_padDirectionHeld.store(dpad || stick, std::memory_order_relaxed);
        g_padButtons.store(btns, std::memory_order_relaxed);
    }
    if (ps2RetryScreenIsOpen())
    {
        // The retry screen has the pad (it reads g_padButtons): the game sees
        // nothing pressed and the sticks centred.
        btns = 0xFFFFu;
        data[4] = data[5] = data[6] = data[7] = kPadStickCenter;
    }
    data[2] = static_cast<uint8_t>(btns & 0xFF);
    data[3] = static_cast<uint8_t>(btns >> 8);
    // Analog pressure, by PS2 button bit, for readPadPortData to pick up.
    for (int bit = 0; bit < 16; ++bit)
        data[8 + bit] = pressure[bit];
    // PS2X_PAD_DEBUG=1: once a second, what a controller is doing - which pad
    // the port picked, whether the pinned name matched, the host buttons down
    // and the PS2 mask that resulted.
    if (ps2PadDebugEnabled())
    {
        static double s_next = 0.0;
        const double now = GetTime();
        if (now >= s_next)
        {
            s_next = now + 1.0;
            const int pad = ps2ActiveGamepad();
            std::string names;
            for (int i = 0; i < 4; ++i)
            {
                if (!IsGamepadAvailable(i))
                    continue;
                const char *nm = ps2GamepadName(i);
                unsigned mask = 0;
                for (int b = GAMEPAD_BUTTON_LEFT_FACE_UP; b <= GAMEPAD_BUTTON_RIGHT_THUMB; ++b)
                    if (IsGamepadButtonDown(i, static_cast<GamepadButton>(b)))
                        mask |= 1u << b;
                char axes[64];
                std::snprintf(axes, sizeof(axes), "%d,%d,%d,%d", static_cast<int>(GetGamepadAxisMovement(i, 0) * 100.0f),
                              static_cast<int>(GetGamepadAxisMovement(i, 1) * 100.0f),
                              static_cast<int>(GetGamepadAxisMovement(i, 2) * 100.0f),
                              static_cast<int>(GetGamepadAxisMovement(i, 3) * 100.0f));
                names += " [" + std::to_string(i) + "]" + (nm ? nm : "?") +
                         "(mapped=" + (glfwJoystickIsGamepad(i) ? "1" : "0") + ",btn=" + std::to_string(mask) +
                         ",ax=" + axes + ")";
            }
            const char *name = pad >= 0 ? ps2GamepadName(pad) : nullptr;
            std::string pressureText;
            for (int bit = 0; bit < 16; ++bit)
                if (pressure[bit] != 0)
                    pressureText += " " + std::to_string(bit) + ":" + std::to_string(pressure[bit]);
            char line[1024];
            std::snprintf(line, sizeof(line),
                          "[pad] active=%d '%s' pinned='%s' prompts='%s' connected:%s ps2mask=0x%04x axes=%u,%u,%u,%u pressure:%s\n",
                          pad, name ? name : "(none)", ps2HostSettings().controllerName.c_str(),
                          ps2CurrentPromptSet().c_str(), names.c_str(), static_cast<unsigned>(btns), data[6], data[7],
                          data[4], data[5], pressureText.empty() ? " none" : pressureText.c_str());
            ps2PadDebugLog(line);
        }
    }
    return true;
}

bool PSPadBackend::applyFakeMouse(float &yaw, float &pitch)
{
    static const char *s_env = std::getenv("PS2X_MOUSE_FAKE");
    if (!s_env)
        return false;
    static float s_yaw = 0.0f, s_pitch = 0.0f;
    static unsigned long long s_from = 0, s_to = ~0ull; // optional presented-frame window
    static const bool s_parsed = std::sscanf(s_env, "%f,%f,%llu,%llu", &s_yaw, &s_pitch, &s_from, &s_to) >= 1;
    const uint64_t frame = testFrame();
    if (!s_parsed)
        return false;
    if (frame < s_from || frame >= s_to)
        return true; // captured, not moving
    yaw += s_yaw;
    pitch += s_pitch;
    return true;
}

void PSPadBackend::updateGyro()
{
    const PS2HostSettings &settings = ps2HostSettings();
    float right = 0.0f, up = 0.0f;
    bool active = false;
    if (settings.gyro != PS2HostSettings::Gyro::Off)
    {
        // Read even while it is not used, so that nothing piles up and the
        // sensors' rest value stays known.
        active = ps2GyroRead(ps2ActiveGamepad(), right, up);
        // PS2X_GYRO_FAKE=<right>,<up> in degrees a second, for scripted tests.
        static const char *const s_fake = std::getenv("PS2X_GYRO_FAKE");
        float fakeRight = 0.0f, fakeUp = 0.0f;
        if (s_fake != nullptr && std::sscanf(s_fake, "%f,%f", &fakeRight, &fakeUp) == 2)
        {
            const float step = GetFrameTime() * 0.01745329f;
            right = fakeRight * step, up = fakeUp * step;
            active = true;
        }
        active = active && m_onFoot.load(std::memory_order_relaxed) &&
                 (settings.gyro == PS2HostSettings::Gyro::Always || m_aimHeld.load(std::memory_order_relaxed)) &&
                 !g_ps2SettingsMenuOpen.load(std::memory_order_relaxed) && !ps2RetryScreenIsOpen() &&
                 !ps2WeaponWheelOpen() && !ps2RadioWheelOpen();
        // The right stick comes first, unless both are wanted together (the
        // hooks then leave its speed alone). The camera hooks replace the game's own
        // turning speed, which the stick works through, while there is motion
        // to add - and a held controller is never quite still.
        const int pad = ps2ActiveGamepad();
        if (active && pad >= 0 && !settings.gyroWithStick &&
            ps2StickHeld(GetGamepadAxisMovement(pad, GAMEPAD_AXIS_RIGHT_X), GetGamepadAxisMovement(pad, GAMEPAD_AXIS_RIGHT_Y)))
        {
            active = false;
            m_lookYaw.store(0.0f, std::memory_order_relaxed);
            m_lookPitch.store(0.0f, std::memory_order_relaxed);
        }
        if (ps2PadDebugEnabled())
        {
            static float s_right = 0.0f, s_up = 0.0f;
            static double s_next = 0.0;
            s_right += right, s_up += up;
            if (GetTime() >= s_next)
            {
                std::fprintf(stderr, "[gyro] active=%d turned right %.2f, up %.2f degrees in all\n", active ? 1 : 0,
                             s_right * 57.29578f, s_up * 57.29578f);
                s_next = GetTime() + 1.0;
            }
        }
    }
    m_gyroActive.store(active, std::memory_order_relaxed);
    if (!active || (right == 0.0f && up == 0.0f))
        return;
    m_lookYaw.store(m_lookYaw.load(std::memory_order_relaxed) + right * settings.gyroSensitivity, std::memory_order_relaxed);
    m_lookPitch.store(m_lookPitch.load(std::memory_order_relaxed) + up * settings.gyroSensitivity * (settings.gyroInvertY ? -1.0f : 1.0f),
                      std::memory_order_relaxed);
}

// Host thread, once per frame: which of mouse and controller was used last.
static void updateMouseInUse(bool captured)
{
    static Ps2PointerUse s_use;
    static int s_state = -1;
    const int state = (captured ? 1 : 0) | (g_ps2SettingsMenuOpen.load(std::memory_order_relaxed) ? 2 : 0) |
                      (ps2RetryScreenIsOpen() ? 4 : 0) | (IsWindowFocused() ? 8 : 0);
    const bool warped = std::exchange(s_state, state) != state;
    g_mouseCapturedNow = captured;
    const Vector2 delta = GetMouseDelta();
    bool padUsed = padButtonOrStickUsed(ps2ActiveGamepad());
    // PS2X_FAKE_PAD_USED=<seconds>: a controller is used then (scripted tests).
    static const char *const s_fake = std::getenv("PS2X_FAKE_PAD_USED");
    static bool s_faked = false;
    if (s_fake != nullptr && !s_faked && GetTime() >= std::atof(s_fake))
        padUsed = s_faked = true;
    g_mouseInUse = s_use.update(GetTime(), padUsed,
                                IsMouseButtonPressed(MOUSE_BUTTON_LEFT) || IsMouseButtonPressed(MOUSE_BUTTON_RIGHT) ||
                                    GetMouseWheelMove() != 0.0f,
                                std::fabs(delta.x) + std::fabs(delta.y), warped);
}

void PSPadBackend::updateHostInput()
{
    updateMouseInUse(m_mouseCaptured.load(std::memory_order_relaxed));
    ps2SetHostThread();
    ps2MapUnrecognisedPads();
    updateGyro();
    // Before the early returns below: the game's rumble must keep reaching the
    // controller while the settings menu is open or the mouse is released.
    ps2PadRumbleTick();
    // F7: a marker in the log (playtest notes: "it happened here").
    // F8: snapshot EE RAM to ram_f8_<frame>.bin (memory diffing while playing,
    // e.g. finding the radio station variable).
    if (IsKeyPressed(KEY_F8) || IsKeyPressed(KEY_F9))
        g_ps2DumpRamRequest.store(true, std::memory_order_relaxed);
    if (IsKeyPressed(KEY_Y))
        g_padYesNo.store(1);
    if (IsKeyPressed(KEY_N))
        g_padYesNo.store(-1);
    if (IsKeyPressed(KEY_F7))
    {
        g_ps2PadMarks.fetch_add(1);
        std::fprintf(stderr, "[mark] frame=%llu\n", static_cast<unsigned long long>(g_ps2PresentedFrameCounter.load()));
        if (FILE *f = std::fopen("boolwrites.log", "a"))
        {
            std::fprintf(f, "[mark] frame=%llu\n", static_cast<unsigned long long>(g_ps2PresentedFrameCounter.load()));
            std::fclose(f);
        }
    }
    // Click in the window to capture the mouse for mouse look; Left Alt (or
    // losing focus) releases it.
    bool captured = m_mouseCaptured.load(std::memory_order_relaxed);
    // The key (or mouse button) bound to "Release the mouse" - Left Alt by
    // default - gives the cursor back; a left click captures it again.
    auto releaseMousePressed = []()
    {
        const auto &bindings = ps2HostSettings().keys[ps2controls::ReleaseMouse];
        for (int slot = 0; slot < 2; ++slot)
        {
            const int binding = bindings[slot];
            if (binding == ps2controls::kNone)
                continue;
            if (binding >= ps2controls::kMouseBase)
            {
                if (IsMouseButtonPressed(binding - ps2controls::kMouseBase))
                    return true;
            }
            else if (IsKeyPressed(binding))
                return true;
        }
        return false;
    };
    // Track the settings-menu open->close edge *before* the early return below,
    // so a close is noticed even though the menu-open branch returns.
    static bool s_settingsWasOpen = false;
    static bool s_wantCapture = false;
    // The mission retry screen frees the cursor like the settings menu (it is
    // clicked with the real cursor), and the capture comes back after.
    const bool settingsOpenNow = g_ps2SettingsMenuOpen.load(std::memory_order_relaxed) || ps2RetryScreenIsOpen();
    const bool settingsJustClosed = s_settingsWasOpen && !settingsOpenNow;
    s_settingsWasOpen = settingsOpenNow;
    const bool mouseLookMode =
        ps2HostSettings().displayMode != PS2HostSettings::DisplayMode::Windowed;
    static bool s_mapOwnsCapture = false;
    static bool s_mapCaptureReleased = false;
    static bool s_recaptureAfterMap = false;
    const bool mapWantsCapture = !settingsOpenNow && g_ps2MapWantsCapture && g_ps2MapWantsCapture();
    const bool inGameMenu = m_menuProbe && m_menuRdram && m_menuProbe(m_menuRdram);
    if (mapWantsCapture)
        s_recaptureAfterMap = true;
    const bool resumeCapture = s_recaptureAfterMap && !inGameMenu && !settingsOpenNow;
    if (resumeCapture && captured)
        s_recaptureAfterMap = false;
    if (!mapWantsCapture)
    {
        if (s_mapOwnsCapture && captured && !resumeCapture)
        {
            EnableCursor();
            captured = false;
        }
        s_mapOwnsCapture = false;
        s_mapCaptureReleased = false;
    }

    if (settingsOpenNow)
    {
        if (captured)
            EnableCursor();
        m_mouseCaptured.store(false, std::memory_order_relaxed);
        GetMouseDelta();
        return;
    }
    // Auto-capture in fullscreen/borderless: at launch and whenever the settings
    // menu closes. The intent is kept until the window is focused and the
    // capture actually happens, so a slow focus at launch is not lost. A click
    // still captures in any display mode.
    static bool s_didLaunchCapture = false;
    if (!s_didLaunchCapture)
    {
        s_didLaunchCapture = true;
        if (mouseLookMode)
            s_wantCapture = true;
    }
    if (settingsJustClosed)
        s_wantCapture = true;

    const bool clickToCapture = IsMouseButtonPressed(MOUSE_BUTTON_LEFT);
    if (!captured && IsWindowFocused() &&
        (clickToCapture || resumeCapture || (s_wantCapture && mouseLookMode) ||
         (mapWantsCapture && !s_mapCaptureReleased)))
    {
        DisableCursor();
        GetMouseDelta(); // swallow motion made while the cursor was free
        captured = true;
        s_mapOwnsCapture = mapWantsCapture;
        if (resumeCapture)
            s_recaptureAfterMap = false;
        s_wantCapture = false;
    }
    else if (captured && (releaseMousePressed() || !IsWindowFocused()))
    {
        EnableCursor();
        captured = false;
        s_mapOwnsCapture = false;
        s_mapCaptureReleased = mapWantsCapture && IsWindowFocused();
        s_wantCapture = false;
    }
    m_mouseCaptured.store(captured, std::memory_order_relaxed);
    if (!captured)
        return;
    // raylib's DisableCursor() also re-centres the cursor on every call, which
    // zeroes the mouse delta. Re-assert the raw (hidden, uncentred) mode
    // directly instead, so the hide sticks without eating the movement.
    if (GLFWwindow *window = glfwGetCurrentContext())
        glfwSetInputMode(window, GLFW_CURSOR, GLFW_CURSOR_DISABLED);
    // Direct mouse look (applied to the camera by a game hook, see
    // consumeMouseLook). Sensitivity / invert Y come from the settings (F2
    // menu, PS2X_MOUSE_SENS / PS2X_MOUSE_INVERT_Y); '-' / '=' adjust the
    // sensitivity while playing.
    PS2HostSettings &settings = ps2HostSettings();
    if (IsKeyPressed(KEY_MINUS) || IsKeyPressed(KEY_EQUAL))
    {
        settings.mouseSensitivity = std::clamp(settings.mouseSensitivity * (IsKeyPressed(KEY_EQUAL) ? 1.25f : 0.8f), 0.05f, 20.0f);
        ps2HostSettingsSave();
        std::fprintf(stderr, "[pad] mouse sensitivity %.2f\n", settings.mouseSensitivity);
    }
    const float radiansPerPixel = 0.001f * settings.mouseSensitivity;
    const float pitchSign = settings.mouseInvertY ? -1.0f : 1.0f;
    const Vector2 delta = GetMouseDelta();
    // The pause map (a game override says when it is open) takes the mouse:
    // the map follows it and a left click places the map target.
    if (g_ps2MapMouseHook != nullptr)
    {
        const float toGame = 448.0f / static_cast<float>(std::max(1, GetScreenHeight()));
        const bool click = IsMouseButtonPressed(MOUSE_BUTTON_LEFT);
        if (g_ps2MapMouseHook(delta.x * toGame, delta.y * toGame, click))
            return; // the hook presses what a click means (ps2PadInjectPress)
    }
    // The wheels take the mouse while open (the camera holds).
    if (ps2WeaponWheelOpen())
    {
        g_weaponWheelMouseX.store(g_weaponWheelMouseX.load(std::memory_order_relaxed) + delta.x, std::memory_order_relaxed);
        g_weaponWheelMouseY.store(g_weaponWheelMouseY.load(std::memory_order_relaxed) + delta.y, std::memory_order_relaxed);
    }
    else if (ps2RadioWheelOpen())
    {
        g_radioWheelMouseX.store(g_radioWheelMouseX.load(std::memory_order_relaxed) + delta.x, std::memory_order_relaxed);
        g_radioWheelMouseY.store(g_radioWheelMouseY.load(std::memory_order_relaxed) + delta.y, std::memory_order_relaxed);
    }
    else if (delta.x != 0.0f || delta.y != 0.0f)
    {
        m_lookYaw.store(m_lookYaw.load(std::memory_order_relaxed) + delta.x * radiansPerPixel, std::memory_order_relaxed);
        m_lookPitch.store(m_lookPitch.load(std::memory_order_relaxed) - delta.y * radiansPerPixel * pitchSign,
                          std::memory_order_relaxed);
        static const bool s_debug = std::getenv("PS2X_PAD_DEBUG") != nullptr;
        if (s_debug)
            std::fprintf(stderr, "[pad] mouse d=(%.1f,%.1f)\n", delta.x, delta.y);
    }
    const float wheel = GetMouseWheelMove();
    // While a wheel is open the mouse wheel moves its choice: down
    // clockwise, up anticlockwise; otherwise it cycles weapons / zooms.
    if (wheel != 0.0f && ps2WeaponWheelOpen())
        ps2WeaponWheelScroll(wheel < 0.0f ? 1 : -1);
    else if (wheel != 0.0f && ps2RadioWheelOpen())
        ps2RadioWheelScroll(wheel < 0.0f ? 1 : -1);
    else if (wheel != 0.0f)
        m_wheelSteps.fetch_add(wheel > 0.0f ? 1 : -1, std::memory_order_relaxed);
}
