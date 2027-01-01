#ifndef PS2_HOST_SETTINGS_H
#define PS2_HOST_SETTINGS_H

#include "runtime/ps2_perf_overlay.h"
#include <atomic>
#include <string>
#include <vector>

// Controls. PS2 buttons are indices into the pad's button word (bit i,
// active low): 0 Select, 1 L3, 2 R3, 3 Start, 4 Up, 5 Right, 6 Down, 7 Left,
// 8 L2, 9 R2, 10 L1, 11 R1, 12 Triangle, 13 Circle, 14 Cross, 15 Square.
namespace ps2controls
{
    constexpr int kPs2ButtonCount = 16;
    constexpr int kNone = -1;
    const char *ps2ButtonName(int button);

    // Host gamepad buttons (Xbox naming).
    enum HostButton : int
    {
        PadA, PadB, PadX, PadY, PadLB, PadRB, PadLT, PadRT, PadLS, PadRS, PadBack, PadStart,
        PadUp, PadDown, PadLeft, PadRight, kHostButtonCount
    };
    const char *hostButtonName(int button);
    // What a PS2 button does in `context`, in the games' own words
    // ("Accelerate"); nullptr where it does nothing worth binding.
    const char *padActionName(int context, int ps2Button);
    // The host button that currently reaches `ps2Button` in `context`,
    // preferring remapped buttons over the classic identity (kNone if none).
    int hostButtonForPs2(int ps2Button, int context);
    // Pad context (OnFoot / InVehicle / Menus), updated by the pad backend
    // each frame; button-prompt text re-resolves when it changes. Menus is the
    // game's pause menu / map: a fixed layout that keeps its own bindings
    // (classic PS2 by default) so gameplay remaps never break menu navigation.
    void setCurrentContext(int context);
    int currentContext();
    // Whether the player is in a forklift: kNone in a game without one.
    void setForklift(int state);
    int forklift();

    enum Context : int
    {
        OnFoot = 0,
        InVehicle = 1,
        Menus = 2,
        kContextCount
    };

    enum class GamepadLayout : int
    {
        Classic = 0, // the PS2 controls
        Modern = 1,  // GTA V style: triggers fire/aim on foot, gas/brake in vehicles
        Custom = 2,
    };
    // Fills map[context][hostButton] = PS2 button for a preset layout.
    void presetGamepad(GamepadLayout layout, int map[kContextCount][kHostButtonCount]);
    // Puts `ps2Button`'s action on host button `button` in place of
    // `previous` (kNone: in addition). An action that loses `button` takes
    // over `previous`, so swapping two never leaves one without a button.
    void bindPadAction(int map[kHostButtonCount], int ps2Button, int button, int previous);

    // Keyboard / mouse actions; each has two bindings (raylib key codes, or
    // kMouseBase + mouse button).
    constexpr int kMouseBase = 1000;
    enum ActionId : int
    {
        MoveForward, MoveBackward, MoveLeft, MoveRight, Sprint, Jump, Fire, Aim, Interact, NextWeapon,
        EnterVehicle, Handbrake, Horn, CameraMode, LookBehind, Pause, MenuAccept, MenuBack, MenuUp,
        MenuDown, MenuLeft, MenuRight, MapTarget, SkipCutscene,
        // Appended after the menu keys so saved bindings keep their slots.
        VehicleLeanBack, VehicleLeanForward, ReleaseMouse, LookLeft, LookRight, Radio, SideMission,
        ForkUp, ForkDown, MapLegend, kActionCount
    };
    const char *actionName(int action);
    void defaultKeys(int keys[kActionCount][2]);
    // Keys saved before looking left / right had keys of its own: E no longer
    // enters vehicles (F does), and the horn leaves Q.
    void migrateKeys(int keys[kActionCount][2]);
    // Keys saved up to v0.1.22: the game's menus and the map now use the mouse
    // and the left side of the keyboard (Esc, WASD) first. Only rows that still
    // are the old defaults change; the old keys stay as the second ones, and a
    // key the player gave another menu action stays with that one alone.
    void migrateMenuKeys(int keys[kActionCount][2]);
    // The action whose key the map's legend prompt names: MapLegend, or
    // MenuAccept (which works there too) when that has no key.
    int mapLegendPrompt();
    // Display name of a binding ("W", "Mouse Left", "-" for none).
    std::string bindingName(int binding);
    // Compact binding name for on-screen prompts ("W", "LMB", "ENTER",
    // "BKSP", "UP"); empty when the binding is unset.
    std::string promptBindingName(int binding);
}

// Player-facing host settings (display, mouse), edited in the in-game
// settings menu (F2) and kept in <config>/ps2recomp/settings.ini.
// Owned by the window thread; the game thread only reads menuOpen.
struct PS2HostSettings
{
    enum class DisplayMode : int
    {
        Windowed = 0,
        Borderless = 1,  // borderless window covering the monitor
        Fullscreen = 2,  // exclusive fullscreen at the desktop resolution
    };
    enum class Aspect : int
    {
        Standard = 0,   // 4:3, as on a PS2 TV
        Widescreen = 1, // 16:9: pair with the game's own widescreen option
        Stretch = 2,    // fill the window
    };

    DisplayMode displayMode = DisplayMode::Windowed;
    int windowWidth = 960;
    int windowHeight = 720;
    Aspect aspect = Aspect::Standard;
    // The games' videos (opening logos and credits) were made for a 4:3 TV: on a
    // wider picture they keep that shape instead of being stretched.
    bool videosKeepShape = true;
    // Width / height at which the game's picture is shown in a window this size.
    float displayAspect(float screenWidth, float screenHeight, bool videoShown) const
    {
        if (aspect == Aspect::Standard || (videoShown && videosKeepShape))
            return 4.0f / 3.0f;
        return aspect == Aspect::Widescreen ? 16.0f / 9.0f : screenWidth / (screenHeight < 1.0f ? 1.0f : screenHeight);
    }
    bool smoothFiltering = true; // bilinear scaling of the picture (off: sharp pixels)
    // Swap interval. On (default) the buffer swap waits for the display, which
    // is what stops the tearing the port had with only SetTargetFPS(60) - that
    // is a software cap, not a sync. It also lets a VRR display follow the
    // frame rate, so it is the only thing VRR needs: the emulation is fixed at
    // 60 VBlanks/s, so there is nothing above 60 to drive it with yet.
    bool vsync = true;
    // Display refresh rate. The emulation is fixed at 60 VBlanks/s, so anything
    // above 60 is *interpolated*: the host presents faster than the game produces
    // pictures and the frames in between are synthesized by warping the last one
    // forward by a fraction of the last camera motion. 60 shows only the game's
    // own frames. A display that cannot refresh that fast simply blocks at the
    // swap (with VSync on), so this is safe to set high.
    enum class FrameRate : int
    {
        Native = 60,
        Hz120 = 120,
        Hz180 = 180,
        Hz240 = 240,
    };
    FrameRate frameRate = FrameRate::Native; // no longer in the menu; smoothMotion took its place
    // Pictures in between, as many as the display refreshes: drawn from the
    // game's own geometry with everything part of the way (ps2_vif1_inbetween.h).
    bool smoothMotion = false;
    int smoothMotionRate = 0; // pictures a second with it; 0: as many as the display refreshes
    int internalScale = 1;       // GPU renderer resolution multiplier (1 = native 640x448; 0 = Auto, from the window height)
    bool fixTreeTransparency = true; // see-through leaves do not hide what is drawn behind them
    // Which renderer draws the game (takes effect at the next start): OpenGL,
    // or the CPU rasterizer (exact, slow, no texture replacement or upscale).
    // Vulkan is experimental (native resolution, no texture packs; falls
    // back to OpenGL where it cannot start). PS2X_GS_RENDERER=opengl|vulkan|cpu
    // and PS2X_GS_GPU=0/1 still override for test runs.
    enum class Renderer
    {
        OpenGL = 0,
        Cpu = 1,
        Vulkan = 2
    };
    Renderer renderer = Renderer::OpenGL;
    bool flickerFilter = false;  // the game's interlace flicker filter (a vertical blur)
    // The game's motion blur: the picture before is blended over each new one
    // (gs_post_passes.h). Off skips that, so the picture stays sharp. Modern replaces
    // it with a shutter blur along the camera's own motion, so the smear follows
    // the camera instead of sitting on the screen as a fixed ghost; screen-space
    // overlays (the HUD, the minimap) are left alone.
    enum class MotionBlur : int
    {
        PS2 = 0,    // as on the console
        Off = 1,    // skip the game's blur; picture stays sharp
        Modern = 2, // blur along the camera's motion
    };
    MotionBlur motionBlur = MotionBlur::PS2;
    // How far the Modern smear reaches, in frames of camera motion (Modern only).
    // 0.5 is a half-frame shutter, 1.0 a full one.
    float motionBlurStrength = 0.5f;
    bool colourGrading = true; // the games' time-of-day tint
    bool glow = true;          // VCS's glow around bright areas
    float drawDistance = 1.0f;  // multiplier on view / detail distances (1 = original)
    bool preferHighDetailModels = false;
    float trafficDistance = 1.0f; // how far away cars and pedestrians appear (1 = original, to 3)
    float haze = 0.5f;            // with a longer draw distance: 1 = the haze ends where the original's does, 0 = at the new distance
    bool noPopIn = false;         // "Ultra": every distance at its most (very demanding)
    bool highFidelity = false;    // "High fidelity": more than that, for high-end PCs; noPopIn is on too
    float mouseSensitivity = 1.0f;
    bool mouseInvertY = false;
    int mouseVehicleCamera = 0;   // VehicleCameraMode: 0 as San Andreas, 1 quick centring, 2 keeps its angle to the vehicle, 3 keeps its
                                  // direction, 4 as GTA III and Vice City
    int footCamera = 0;           // FootCamera: 0 the player turns along with the mouse, 1 as GTA III and Vice City, 2 as San Andreas
    // Modern free aim: on foot with a gun, the aim button (right mouse; the
    // aim trigger on the Modern/Custom pad layouts) aims where the camera
    // looks, with a crosshair, instead of locking on (the PS2's R1).
    bool freeAim = true;
    int crosshair = 0;            // free aim: which of kPs2Crosshairs (ps2_crosshair.h)
    float crosshairSize = 1.0f;   // times its normal size, 0.5 to 3
    // Motion aiming with a DualSense / DualShock 4: turning the pad turns the
    // camera on foot. 1 = the camera turns exactly as far as the pad.
    enum class Gyro : int { Off = 0, Aiming = 1, Always = 2 };
    Gyro gyro = Gyro::Off;
    float gyroSensitivity = 2.5f;
    bool gyroInvertY = false;
    // The right stick and the motion add up; false: the motion waits while the
    // stick is moved.
    bool gyroWithStick = true;
    // GPS (LCS for now): in a vehicle, a route to the mission marker on the
    // radar, drawn in the game's colour (Gameplay Enhancements tab).
    bool gpsRoute = true;
    bool radioWheel = true; // hold the radio button in a vehicle for a station wheel (Gameplay Enhancements)
    float radioWheelSlowMo = 0.02f; // game speed while the wheel is open (1 = normal)
    float weaponWheelSlowMo = 0.02f; // the same for the weapon wheel
    // The wheel's colours as 0xRRGGBB, or -1 for the game's own default
    // (LCS olive / red, VCS purple / pink).
    int radioWheelTint = -1;   // over the blurred picture
    int radioWheelAccent = -1; // the station name and the pointed-at ring
    bool typedCheats = true;   // typing a cheat's word activates it (F2 > Cheats)
    // Weapon wheel (Gameplay Enhancements): on foot, hold the weapon-cycle
    // button. Icon colours as 0xRRGGBB, or -1 for the game's own; two-tone
    // -1 = the game's default, 0 off, 1 on.
    bool weaponWheel = true;
    int weaponIconColour = -1;
    int weaponIconHighlight = -1;
    int weaponIconTwoTone = -1;
    // 0 = the port's modern icons (weapon_icons/ beside the runner), 1 = the
    // game's original HUD icons. A player's own icons (config/weapon_icons/)
    // win over both.
    int weaponIconStyle = 0;
    // The wheels' name font: 0 = the port's modern font (name_font.png), 1 =
    // the game's own (upscaled).
    int nameFontStyle = 0;
    // The mouse wheel on foot: true opens the weapon wheel (it stays up while
    // scrolling and closes a moment after); false cycles weapons. In a
    // vehicle it always opens the radio wheel.
    bool scrollOpensWheel = true;
    // Save to slot 1 ("Autosave") after each mission pass (LCS; VCS to come).
    bool autosave = true;
    bool missionRetry = true; // LCS: offer to go back to a failed mission's start marker
    // GPS line colours (0xRRGGBB, -1 = the game's: the mission line LCS red /
    // VCS pink, the map-target line the wheel background tint).
    int gpsColour = -1;
    int gpsTargetColour = -1;
    // Pause map: how much faster than the game the keys / stick scroll it.
    float mapScrollSpeed = 3.0f;
    // The map target removes itself when the player reaches it (newer GTAs).
    bool mapTargetAutoClear = true;

    bool musicStation = true;          // play the music folder as a radio station (VCS: the unused 10th station slot)
    float musicStationVolume = 0.8f;
    bool musicShuffle = true;
    bool radioOffEnabled = true; // hold D-pad Down / M toggles "Radio Off" (Mods tab)
    bool pnachCheats = true;            // apply .pnach memory patches from enabled mods
    // Button-prompt replacement set: PCSX2-named glyph textures in
    // prompts/<set>/ next to the executable. Auto follows the active device.
    enum class ButtonPrompts : int
    {
        Auto = 0,
        Xbox,
        Steam,
        Keyboard,
        DualSense,
        DualShock4,
        Switch,
        Off, // original PS2 art / whatever texture packs provide
    };
    ButtonPrompts buttonPrompts = ButtonPrompts::Auto;
    std::vector<std::string> disabledMods; // mod folder names switched off
    bool startupHint = true;   // the first seconds of a run say where the settings are
    int achievementPopups = 0; // 0 unless RecompLauncher says it shows them, 1 always, 2 never
    int achievementPopupCorner = 1; // 0 top right, 1 top left, 2 bottom right, 3 bottom left; the top left keeps the HUD clear
    int achievementSound = 1; // ...with a sound: 0 none, 1 the game's, 2 the classic kind, 3 the player's own
    bool menuSounds = true;    // the settings menu plays the game's own menu sounds
    bool showAtLaunch = false; // open the settings before the game starts, every launch (always on the first)
    bool showFps = false;      // the performance display over the picture (Display options)
    uint32_t perfItems = kPerfDefault; // and what is in it
    // LCS and VCS, experimental: let the game draw a picture every VBlank instead
    // of every other one (see lcsVBlankCounter60/vcsVBlankCounter60). Live.
    // Needs a fast PC: when frames run late the game slows down.
    bool fps60 = false;
    // Experimental present pacing (no 60 cap with VSync, even picture holds).
    // Made the picture jitter on a 180 Hz display, hence off by default.
    bool presentPacing = false;
    // Lock the game's VBlank to the display (VSync on, refresh a multiple of
    // 60 Hz): each picture is held for the same number of refreshes.
    bool displaySync = true;

    std::string controllerName; // controller to use when several are connected ("" = the first)
    ps2controls::GamepadLayout gamepadLayout = ps2controls::GamepadLayout::Classic;
    int gamepadMap[ps2controls::kContextCount][ps2controls::kHostButtonCount]{};
    int keys[ps2controls::kActionCount][2]{};

    PS2HostSettings();
};

PS2HostSettings &ps2HostSettings();
// Reads the settings file (missing file: defaults); PS2X_MOUSE_SENS and
// PS2X_MOUSE_INVERT_Y still override the mouse values.
void ps2HostSettingsLoad();
void ps2HostSettingsSave();
std::string ps2HostSettingsPath();
// The renderer chosen in the settings file, read directly: the GS backend is
// created before the settings are loaded.
PS2HostSettings::Renderer ps2HostSettingsRendererChoice();

// Window thread, once per frame: applies display mode / window size changes
// (made in the menu or by loading) to the host window.
void ps2HostSettingsApplyWindow();
void ps2HostSettingsRequestWindowApply();
// Pushes the renderer settings (internal resolution, flicker filter) to the GS.
void ps2HostSettingsApplyRenderer();
// The GPU renderer is in use (internal resolution only applies to it).
bool ps2HostSettingsGpuRenderer();
// The internal resolution actually used: the setting, or for Auto (0) the
// multiple picked from the window height, capped on mobile/integrated GPUs.
int ps2HostSettingsEffectiveScale();
// What the GPU renderer reported at start-up ("" when it did not start).
// PS2X_GPU_INFO overrides it (tests: see what Auto picks for a given name).
std::string ps2HostSettingsGpuInfo();
// The renderer has reported which GPU it is on. Auto's answer depends on it,
// and the report arrives after the settings were first applied, so this
// re-derives the internal resolution once more.
void ps2HostSettingsGpuIdentified();
// True when the renderer name looks like a mobile or integrated GPU, where
// Auto's size-based guess (3x at 1080p, 4x at 4K) costs more than it shows.
bool ps2GpuNameIsMobile(const std::string &gpuInfo);

// The settings menu is open: the game gets neutral input and the mouse is free.
extern std::atomic<bool> g_ps2SettingsMenuOpen;
// Launch menu: the settings are shown before the game starts (first launch,
// or showAtLaunch); the game thread waits until the player starts the game.
extern std::atomic<bool> g_ps2LaunchMenuPending;
// No settings file existed when the settings were loaded.
bool ps2HostSettingsFirstLaunch();
// The launcher started this process (it sets PS2X_LAUNCHED_FROM_LAUNCHER). What
// the settings menu calls leaving the game depends on it: from the launcher that
// goes back to the game selection, on its own it goes all the way to the desktop.
bool ps2HostLaunchedFromLauncher();

#endif
