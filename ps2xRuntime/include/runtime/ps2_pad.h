#ifndef PS2_PAD_H
#define PS2_PAD_H

#include "runtime/ps2_host_settings.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>

// The raylib gamepad slot to read (-1: none). The first slot holding a real
// gamepad: slot 0 can be a non-gamepad joystick (a DualSense's motion
// sensors) or one of several pads (Steam Input adds a virtual one).
// The settings' chosen controller (by name) wins when it is connected.
int ps2ActiveGamepad();

// One of the four joystick slots, for the choice below.
struct Ps2PadUse
{
    bool usable = false; // a gamepad GLFW can read
    bool copy = false;   // Steam's virtual pad, which repeats what a real one does
    bool touched = false; // anything off its rest, however little
    bool used = false;    // a button down or a stick well pushed
};
// Which pad to follow: the last one used. A real pad and Steam's copy of it move
// together, and only the real one has motion sensors, its own lights and names:
// the copy counts once no real pad was touched for a second (`realIdle`: seconds).
int ps2ChooseGamepad(const Ps2PadUse (&pads)[4], int current, double realIdle);
// Whether a host button (ps2controls::HostButton) of that pad is down, the
// analog triggers included. For the button table in the settings.
bool ps2HostButtonDown(int hostButton);
const char *ps2GamepadName(int pad); // the device's own name; "" for none
void ps2SetPreferredGamepad(const std::string &name);

// Motion aiming (ps2_pad_gyro.cpp). Read: how far the pad has turned since the
// last call, in radians (right and up positive); false without motion sensors.
// Host thread only.
bool ps2GyroSupported();
bool ps2GyroRead(int pad, float &right, float &up);

// Whether a stick is pushed on purpose (more than a worn stick's rest offset).
inline bool ps2StickHeld(float x, float y)
{
    return x * x + y * y > 0.15f * 0.15f;
}

// The right stick on a forklift's forks: 1 raise, -1 lower, 0 neither. Pushed
// well up or down, so that turning the camera to the sides does not move them.
inline int ps2ForkStick(float x, float y)
{
    const float up = -y, side = x < 0.0f ? -x : x;
    return up > 0.4f && up > side ? 1 : up < -0.4f && -up > side ? -1 : 0;
}

// Whether the mouse, rather than a controller, was used last: the menus show
// their cursor only then. Pure, for the tests; ps2MouseInUse() is the result.
class Ps2PointerUse
{
public:
    // `moved`: pixels since the last frame; `warped`: the cursor was captured,
    // released or a menu opened, which moves it without the player.
    bool update(double now, bool padUsed, bool clicked, float moved, bool warped)
    {
        if (warped)
            m_quietUntil = std::max(m_quietUntil, now + 0.2);
        if (padUsed)
        {
            m_mouse = false;
            m_travel = 0.0f;
            // Steam can turn a controller into a mouse as well.
            m_quietUntil = std::max(m_quietUntil, now + 0.3);
        }
        else if (now >= m_quietUntil)
        {
            if (now - m_movedAt > 0.3)
                m_travel = 0.0f; // a shaken desk is no use of the mouse
            if (moved > 0.0f)
                m_travel += moved, m_movedAt = now;
            if (clicked || m_travel >= 6.0f)
                m_mouse = true;
        }
        return m_mouse;
    }

private:
    bool m_mouse = true;
    float m_travel = 0.0f;
    double m_movedAt = 0.0, m_quietUntil = 0.0;
};
bool ps2MouseInUse();

// A button held for `seconds` fires once. A press that began while blocked
// (scrolling a menu with the same button) never fires, even if it is still
// held after the menu has closed.
class Ps2HoldButton
{
public:
    bool update(bool down, bool blocked, double now, double seconds)
    {
        if (!down)
        {
            m_since = -1.0;
            m_spent = false;
            return false;
        }
        if (blocked)
            m_spent = true;
        if (m_since < 0.0)
            m_since = now;
        if (m_spent || now - m_since < seconds)
            return false;
        m_spent = true;
        return true;
    }

private:
    double m_since = -1.0;
    bool m_spent = false;
};
bool ps2MouseCaptured(); // the game has the mouse (last frame)
// The cursor of the menus; `unit`: a 448th of the picture's height. Host thread.
void ps2DrawMenuCursor(float x, float y, float unit);

// Turns the sensors' readings (deg/s and g; x: the pad's right, y: out of its
// face, z: towards the player) into those angles.
class Ps2GyroFilter
{
public:
    void sample(const float gyro[3], const float accel[3], float seconds);
    void take(float &right, float &up);

private:
    float m_rest[3] = {}, m_low[3] = {}, m_high[3] = {}, m_sum[3] = {};
    float m_time = 0.0f;
    float m_up[3] = {0.0f, 1.0f, 0.0f};
    bool m_upKnown = false;
    float m_right = 0.0f, m_lift = 0.0f;
};

// True when the raylib slot holds a device GLFW recognises as a gamepad: a
// keyboard or mouse exposing a phantom joystick node is not one, and such a
// device can never be auto-selected or read.
bool ps2IsRealGamepad(int pad);

// The emulated game's rumble state, from scePadSetActDirect: the small
// (right/weak) motor then the large (left/strong). This is a state, not an
// event - the game sets it and it stays until changed - so it is stored here
// and pushed to the active controller by updateHostInput on the host thread.
// Nothing in raylib's GLFW backend can do this itself, so each platform drives
// its own device layer (evdev force feedback on Linux, XInput on Windows).
void ps2PadRumbleSetMotors(uint8_t small, uint8_t large);

// The live analog trigger positions (0..1), left then right. Written by the pad
// backend every frame; read by the game-side driving hook so the vehicle's own
// gas pedal can follow the trigger (see game_overrides.cpp).
extern std::atomic<float> g_ps2PadTriggerLeft;
extern std::atomic<float> g_ps2PadTriggerRight;

// Push the current motor state to the active controller. Host (window) thread,
// once a frame, from updateHostInput.
void ps2PadRumbleTick();

// Installs the gamepad mappings GLFW does not ship (plus the user file in the
// config folder). Safe to call at any time: it retries until GLFW is
// initialised, so map it right after InitWindow and before the first pad read.
void ps2ApplyGamepadMappings();

// PS2X_PAD_DEBUG=1 support: a one-line-per-event trace of pad and prompt
// decisions, written to padlog.txt (working directory and the config folder).
bool ps2PadDebugEnabled();
void ps2PadDebugLog(const char *line);

// The active input device, from the gamepad's reported name (the keyboard when
// no gamepad is active). Drives the runtime's prompt wording and the
// button-prompt replacement set.
enum class PS2InputDevice
{
    Keyboard,
    Xbox,
    Steam,
    DualSense,  // PS5
    DualShock,  // PS3/PS4
    Switch,
    Generic
};
PS2InputDevice ps2InputDeviceKind();

// The first time a player gets into a vehicle, a one-off hint names the control
// that turns the radio off, worded for the device they are using. It is shown
// once per save (the card's save folder) and forgotten after that; the runtime
// draws it over the picture for a few seconds.
bool ps2RadioHintText(char *out, size_t size);

class PSPadBackend
{
public:
    PSPadBackend() = default;
    ~PSPadBackend() = default;

    bool readState(int port, int slot, uint8_t *data, size_t size);

    // Host (window) thread, once per displayed frame: mouse capture and
    // motion for mouse look.
    void updateHostInput();

    // Game-specific "player is driving" check, used by the keyboard (W/S drive)
    // and the optional modern gamepad driving controls.
    // Mouse look: radians of yaw (positive = turn right) and pitch (positive =
    // look up) accumulated since the last call; a game hook applies them to
    // its camera. Returns false when the mouse is not captured.
    bool consumeMouseLook(float &yaw, float &pitch)
    {
        yaw = m_lookYaw.exchange(0.0f, std::memory_order_relaxed);
        pitch = m_lookPitch.exchange(0.0f, std::memory_order_relaxed);
        // Another camera had the view meanwhile (aiming without a gun, a
        // cutscene): what was turned during it is no turn of this one.
        const auto now = std::chrono::steady_clock::now();
        if (now - m_lookTakenAt > std::chrono::milliseconds(250))
            yaw = pitch = 0.0f;
        m_lookTakenAt = now;
        return m_mouseCaptured.load(std::memory_order_relaxed) || m_gyroActive.load(std::memory_order_relaxed) ||
               applyFakeMouse(yaw, pitch);
    }

    // Drive-bys with the mouse. The game aims them with its own look left /
    // right (L2 / R2), so firing while the camera is turned well to one side
    // holds that side for the game until the fire button is released.
    // `yaw`: where the vehicle camera looks (radians, positive = right);
    // `allowed`: this vehicle has those side views and no gun of its own.
    void setVehicleLook(float yaw, bool allowed)
    {
        m_vehicleYaw.store(yaw, std::memory_order_relaxed);
        m_vehicleLookAt.store(std::chrono::steady_clock::now().time_since_epoch().count(), std::memory_order_relaxed);
        m_sideFireAllowed.store(allowed, std::memory_order_relaxed);
    }
    bool sideFireAllowed() const
    {
        // Another camera (first person, a cutscene) reports nothing.
        const std::chrono::steady_clock::duration age{std::chrono::steady_clock::now().time_since_epoch().count() -
                                                      m_vehicleLookAt.load(std::memory_order_relaxed)};
        return m_sideFireAllowed.load(std::memory_order_relaxed) && age < std::chrono::milliseconds(250);
    }
    // -1 / 1 while a mouse drive-by holds the left / right side, else 0.
    int sideFire() const { return m_sideFire.load(std::memory_order_relaxed); }
    // The next side for a drive-by (pure, for the tests): `side` is the
    // current one, `down` / `wasDown` the fire key.
    static int nextSideFire(int side, bool down, bool wasDown, bool allowed, float yaw)
    {
        constexpr float kSideways = 0.785f; // 45 degrees
        constexpr float kBackwards = 2.36f; // 135: behind is no side
        if (!down || !allowed)
            return 0;
        if (wasDown)
            return side;
        const float turn = yaw < 0.0f ? -yaw : yaw;
        return turn < kSideways || turn > kBackwards ? 0 : (yaw < 0.0f ? -1 : 1);
    }
    // The buttons the game was given last (bit set = pressed), whatever
    // pressed them.
    void setGameButtons(uint32_t pressed) { m_gameButtons.store(pressed, std::memory_order_relaxed); }
    bool lookingSideways() const { return (m_gameButtons.load(std::memory_order_relaxed) & 0x0300u) != 0u; } // L2 / R2

    // The left stick the game last read (keyboard WASD, gamepad, script)
    // is pushed: the player is being moved.
    bool movingInput() const
    {
        // PS2X_FAKE_MOVING (scripted tests): always moving.
        static const bool s_fake = std::getenv("PS2X_FAKE_MOVING") != nullptr;
        return s_fake || m_movingInput.load(std::memory_order_relaxed);
    }
    // The keyboard is what moves the left stick.
    bool movingKeys() const { return m_movingKeys.load(std::memory_order_relaxed); }
    int forwardKeys() const { return m_forwardKeys.load(std::memory_order_relaxed); } // 1 forward, -1 back
    // The right stick the game last read is pushed up or down.
    bool lookStickUpDown() const { return m_lookStickUpDown.load(std::memory_order_relaxed); }
    // It is pushed at all, and its turn and the motion's are to add up.
    bool lookStickWithMotion() const { return m_lookStickHeld.load(std::memory_order_relaxed) && ps2HostSettings().gyroWithStick; }
    void setLookStick(bool held, bool upDown)
    {
        m_lookStickHeld.store(held, std::memory_order_relaxed);
        m_lookStickUpDown.store(upDown, std::memory_order_relaxed);
    }
    void setMovingInput(bool moving) { m_movingInput.store(moving, std::memory_order_relaxed); }

    using VehicleProbe = bool (*)(const uint8_t *rdram);
    void setVehicleProbe(VehicleProbe probe, const uint8_t *rdram)
    {
        m_vehicleProbe = probe;
        m_rdram = rdram;
    }
    // Whether the vehicle is a forklift, whose forks move with the D-pad's up
    // and down: the keyboard has keys of their own for them.
    void setForkliftProbe(VehicleProbe probe) { m_forkliftProbe = probe; }

    // Whether the game's pause menu / map is open: the pad then uses the fixed
    // menu layout instead of the gameplay one.
    using MenuProbe = bool (*)(const uint8_t *rdram);
    void setMenuProbe(MenuProbe probe, const uint8_t *rdram)
    {
        m_menuProbe = probe;
        m_menuRdram = rdram;
    }

    // Whether a cutscene is playing: the Skip cutscene key only sends Cross
    // then, so it cannot fire during normal gameplay. With no probe set the
    // key is allowed everywhere.
    using CutsceneProbe = bool (*)(const uint8_t *rdram);
    void setCutsceneProbe(CutsceneProbe probe, const uint8_t *rdram)
    {
        m_cutsceneProbe = probe;
        m_cutsceneRdram = rdram;
    }

    // Free aim: whether the player is on foot holding a weapon that free aim
    // applies to (game-specific), and whether the aim button is held for it
    // this frame - the pad then withholds the lock-on button.
    using FreeAimProbe = bool (*)(const uint8_t *rdram);
    void setFreeAimProbe(FreeAimProbe probe, const uint8_t *rdram)
    {
        m_freeAimProbe = probe;
        m_freeAimRdram = rdram;
    }
    bool freeAimHeld() const { return m_freeAimHeld.load(std::memory_order_relaxed); }

private:
    static bool applyFakeMouse(float &yaw, float &pitch); // PS2X_MOUSE_FAKE=<yaw>,<pitch> per camera update (tests)
    FreeAimProbe m_freeAimProbe = nullptr;
    const uint8_t *m_freeAimRdram = nullptr;
    std::atomic<bool> m_freeAimHeld{false};
    std::atomic<float> m_vehicleYaw{0.0f};
    std::atomic<bool> m_sideFireAllowed{false};
    std::atomic<std::chrono::steady_clock::rep> m_vehicleLookAt{0};
    std::atomic<int> m_sideFire{0};
    std::atomic<uint32_t> m_gameButtons{0u};
    void updateGyro(); // host thread: adds the pad's turn to the look below
    std::atomic<bool> m_aimHeld{false};    // on foot, with the aim button (lock on or free aim)
    std::atomic<bool> m_onFoot{false};     // in play, not in a vehicle or a menu
    std::atomic<bool> m_gyroActive{false}; // the pad's turn has the camera
    VehicleProbe m_vehicleProbe = nullptr;
    VehicleProbe m_forkliftProbe = nullptr;
    const uint8_t *m_rdram = nullptr;
    MenuProbe m_menuProbe = nullptr;
    const uint8_t *m_menuRdram = nullptr;
    CutsceneProbe m_cutsceneProbe = nullptr;
    const uint8_t *m_cutsceneRdram = nullptr;
    std::atomic<bool> m_mouseCaptured{false};
    std::chrono::steady_clock::time_point m_lookTakenAt{}; // game thread
    std::atomic<float> m_lookYaw{0.0f}, m_lookPitch{0.0f}; // radians not yet applied
    std::atomic<int> m_wheelSteps{0};
    std::atomic<bool> m_movingInput{false};
    std::atomic<bool> m_lookStickHeld{false}, m_lookStickUpDown{false}, m_movingKeys{false};
    std::atomic<int> m_forwardKeys{0};
    int m_weaponPulse = 0; // pad reads left on a scripted weapon-cycle press (+ next, - previous)
    int m_menuZoomPulse = 0; // the same for the map zoom (wheel in the menu context)
};

#endif

// Window thread: a game override's pause-map mouse handler. Called with mouse
// motion (in the game's 640x448 screen units) and whether the left button was
// clicked, while the mouse is captured; it returns true when the map is open
// and it took them (a click then presses the map's target button, Square).
using Ps2MapMouseHook = bool (*)(float dx, float dy, bool click);
void ps2SetMapMouseHook(Ps2MapMouseHook hook);
void ps2SetMapMouseHook(Ps2MapMouseHook hook, bool (*wantsCapture)());
// Whether the pause menu's map itself has the keys (scroll, zoom, target,
// legend), not the row of pages below it. A game override says so; any thread.
void ps2SetMapOpenProbe(bool (*probe)());
bool ps2MapOpen();
// Whether the game's D-pad or left stick is being pushed (last pad read).
bool ps2PadDirectionHeld();
// A game override's request to press a PS2 button (bit: Select 0 .. Square
// 15) for that many pad reads, while the game's menus are up.
void ps2PadInjectPress(int ps2ButtonBit, int frames);
// A game override calls this every frame a scope, binoculars or camera view is
// up: from then on the mouse wheel zooms it. Returns + to zoom in, - out, 0.
int ps2PadScopeFrame();
bool ps2PadScopeActive();
// The same during play (not only in the game's menus).
void ps2PadInjectGamePress(int ps2ButtonBit, int frames);
// The menu mouse cursor (game screen units, 640 x 448): set by a game
// override, drawn by the runtime over the picture.
void ps2PadSetMenuCursor(bool shown, float x, float y);
bool ps2PadMenuCursor(float &x, float &y);
// F7 presses not yet taken (a playtest marker): returns and clears the count.
int ps2PadTakeMarks();
// The last pad read's buttons (PS2 order, active-low: a pressed button's bit is 0).
uint16_t ps2PadButtons();
// A Y / N key press not yet taken: +1 Y, -1 N, 0 none (game-override prompts).
int ps2PadTakeYesNo();
