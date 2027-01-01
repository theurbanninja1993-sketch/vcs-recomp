#include <cmath>
#include "runtime/ps2_host_settings.h"
#include "runtime/ps2_crosshair.h"

#include "runtime/ps2_platform.h"

#include "raylib.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/gs_gpu_backend.h"
#include "runtime/gs/gs_post_passes.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>

std::atomic<bool> g_ps2SettingsMenuOpen{false};
std::atomic<bool> g_ps2LaunchMenuPending{false};

namespace ps2controls
{
    const char *ps2ButtonName(int button)
    {
        static const char *kNames[kPs2ButtonCount] = {"Select", "L3", "R3", "Start", "D-pad Up", "D-pad Right",
                                                      "D-pad Down", "D-pad Left", "L2", "R2", "L1", "R1",
                                                      "Triangle", "Circle", "Cross", "Square"};
        return button >= 0 && button < kPs2ButtonCount ? kNames[button] : "(none)";
    }

    const char *hostButtonName(int button)
    {
        static const char *kNames[kHostButtonCount] = {"A", "B", "X", "Y", "LB", "RB", "LT", "RT", "Left stick click",
                                                       "Right stick click", "Back / View", "Start / Menu",
                                                       "D-pad Up", "D-pad Down", "D-pad Left", "D-pad Right"};
        return button >= 0 && button < kHostButtonCount ? kNames[button] : "?";
    }

    const char *padActionName(int context, int ps2Button)
    {
        // By PS2 button: Select, L3, R3, Start, Up, Right, Down, Left, L2, R2,
        // L1, R1, Triangle, Circle, Cross, Square. As the games' standard
        // control setup reads them (their help texts name most of these).
        static const char *kFoot[kPs2ButtonCount] = {
            "Camera mode", "Melee / free aim while targeting", "Look behind", "Pause", "D-pad: forward", "D-pad: right",
            "D-pad: back", "D-pad: left", "Previous weapon / target", "Next weapon / target", "Action / answer the phone",
            "Aim / lock on", "Enter vehicle / pick up", "Fire / attack", "Sprint", "Jump"};
        static const char *kVehicle[kPs2ButtonCount] = {
            "Camera mode", "Horn / siren", "Side missions (taxi, vigilante ...)", "Pause", "D-pad: up", "D-pad: steer right",
            "D-pad: down", "D-pad: steer left", "Look left (helicopter: turn)", "Look right (helicopter: turn)",
            "Radio (hold: radio wheel)", "Handbrake", "Get out", "Fire / drive-by", "Accelerate", "Brake / reverse"};
        static const char *kMenus[kPs2ButtonCount] = {
            nullptr, nullptr, nullptr, "Close the menu", "Up", "Right", "Down", "Left", nullptr, nullptr,
            "Map: zoom out", "Map: zoom in", "Back", nullptr, "Accept", "Map: set target"};
        if (ps2Button < 0 || ps2Button >= kPs2ButtonCount)
            return nullptr;
        return context == Menus ? kMenus[ps2Button] : context == InVehicle ? kVehicle[ps2Button] : kFoot[ps2Button];
    }

    void bindPadAction(int map[kHostButtonCount], int ps2Button, int button, int previous)
    {
        if (button == previous)
            return;
        const int displaced = button == kNone ? kNone : map[button];
        if (previous != kNone)
            map[previous] = displaced == ps2Button ? kNone : displaced;
        if (button != kNone)
            map[button] = ps2Button;
    }

    namespace
    {
        std::atomic<int> g_currentContext{OnFoot};
        std::atomic<int> g_forklift{kNone};
    }

    void setForklift(int state) { g_forklift.store(state, std::memory_order_relaxed); }
    int forklift() { return g_forklift.load(std::memory_order_relaxed); }

    void setCurrentContext(int context)
    {
        g_currentContext.store(context, std::memory_order_relaxed);
    }

    int currentContext()
    {
        return g_currentContext.load(std::memory_order_relaxed);
    }

    int hostButtonForPs2(int ps2Button, int context)
    {
        if (ps2Button < 0 || ps2Button >= kPs2ButtonCount)
            return kNone;
        if (context < 0 || context >= kContextCount)
            context = OnFoot;
        int classic[kContextCount][kHostButtonCount];
        presetGamepad(GamepadLayout::Classic, classic);
        const PS2HostSettings &settings = ps2HostSettings();
        int first = kNone, remapped = kNone;
        for (int b = 0; b < kHostButtonCount; ++b)
        {
            if (settings.gamepadMap[context][b] != ps2Button)
                continue;
            if (first == kNone)
                first = b;
            // A button that only serves this PS2 input in a remapped layout is
            // the more honest answer ("Modern": RT fires, not B).
            if (remapped == kNone && settings.gamepadMap[context][b] != classic[context][b])
                remapped = b;
        }
        return remapped != kNone ? remapped : first;
    }

    namespace
    {
        enum Ps2 : int
        {
            Select = 0, L3, R3, Start, Up, Right, Down, Left, L2, R2, L1, R1, Triangle, Circle, Cross, Square
        };
    }

    void presetGamepad(GamepadLayout layout, int map[kContextCount][kHostButtonCount])
    {
        // Classic: the PS2 pad, button for button.
        static const int kClassic[kHostButtonCount] = {Cross, Circle, Square, Triangle, L1, R1, L2, R2, L3, R3,
                                                       Select, Start, Up, Down, Left, Right};
        for (int context = 0; context < kContextCount; ++context)
            for (int b = 0; b < kHostButtonCount; ++b)
                map[context][b] = kClassic[b];
        // Menus keep this map in every layout: menu navigation must not depend
        // on the gameplay bindings (and vice versa). One modern convention on
        // top: Circle / B goes back, and only that. The games' menus read
        // Triangle as back, so Circle sends it and Triangle itself sends
        // nothing. Square (the map's target) stays.
        map[Menus][PadB] = Triangle;
        map[Menus][PadY] = kNone;
        if (layout != GamepadLayout::Modern)
            return;
        // Modern (GTA V style). On foot: RT fire, LT aim / lock on, bumpers
        // cycle weapons, B is the action button.
        int *foot = map[OnFoot];
        foot[PadRT] = Circle;
        foot[PadLT] = R1;
        foot[PadLB] = L2;
        foot[PadRB] = R2;
        foot[PadB] = L1;
        // In vehicles, as in GTA VI: RT accelerate, LT brake / reverse, A
        // handbrake, RB shoot, left stick click horn, Y get out. LB stays the
        // radio. X and B look left and right (both: behind): these games aim
        // drive-bys that way, and helicopters turn with the same two buttons.
        int *car = map[InVehicle];
        car[PadRT] = Cross;
        car[PadLT] = Square;
        car[PadA] = R1;
        car[PadRB] = Circle;
        car[PadX] = L2;
        car[PadB] = R2;
    }

    void migrateKeys(int keys[kActionCount][2])
    {
        int(&enter)[2] = keys[EnterVehicle];
        for (int &key : enter)
            if (key == KEY_E)
                key = kNone;
        if (enter[0] == kNone)
            std::swap(enter[0], enter[1]);
        if (enter[0] == kNone)
            enter[0] = KEY_F;
        for (int &key : keys[Horn])
            if (key == KEY_Q)
                key = KEY_H;
    }

    void migrateMenuKeys(int keys[kActionCount][2])
    {
        int now[kActionCount][2];
        defaultKeys(now);
        static constexpr int kOld[][3] = {{MenuBack, KEY_BACKSPACE, kNone}, {MenuUp, KEY_UP, KEY_W}, {MenuDown, KEY_DOWN, KEY_S},
                                          {MenuLeft, KEY_LEFT, KEY_A}, {MenuRight, KEY_RIGHT, KEY_D}};
        const auto used = [&](int key, std::initializer_list<int> actions)
        {
            return std::any_of(actions.begin(), actions.end(), [&](int a) { return keys[a][0] == key || keys[a][1] == key; });
        };
        const bool escTaken = used(KEY_ESCAPE, {MenuAccept, MenuUp, MenuDown, MenuLeft, MenuRight, MapTarget});
        for (const auto &[action, first, second] : kOld)
            if (keys[action][0] == first && keys[action][1] == second && !(action == MenuBack && escTaken))
                std::copy_n(now[action], 2, keys[action]);
        // (Pause is Back in the menus.)
        if (used(KEY_TAB, {Pause, MenuBack, MenuUp, MenuDown, MenuLeft, MenuRight, MapTarget}))
            keys[MapLegend][0] = keys[MapLegend][1] = kNone;
    }

    int mapLegendPrompt()
    {
        const int(&legend)[2] = ps2HostSettings().keys[MapLegend];
        return legend[0] != kNone || legend[1] != kNone ? MapLegend : MenuAccept;
    }

    const char *actionName(int action)
    {
        static const char *kNames[kActionCount] = {
            "Move forward / accelerate", "Move back / brake", "Move / steer left", "Move / steer right", "Sprint",
            "Jump", "Fire / attack", "Aim / lock on", "Action", "Next weapon", "Enter / exit vehicle", "Handbrake",
            "Horn", "Camera mode", "Look behind", "Pause", "Menu: accept", "Menu: back", "Menu: up", "Menu: down",
            "Menu: left", "Menu: right", "Map: target", "Skip cutscene",
            "Vehicle: lean back (wheelie)", "Vehicle: lean forward (stoppie)", "Release the mouse (mouse look)",
            "Vehicle: look left", "Vehicle: look right", "Radio (hold: radio wheel)", "Side missions (taxi, vigilante ...)",
            "Forklift: raise the forks", "Forklift: lower the forks", "Map: legend on / off"};
        return action >= 0 && action < kActionCount ? kNames[action] : "?";
    }

    void defaultKeys(int keys[kActionCount][2])
    {
        for (int a = 0; a < kActionCount; ++a)
            keys[a][0] = keys[a][1] = kNone;
        auto set = [&](int action, int first, int second = kNone)
        {
            keys[action][0] = first;
            keys[action][1] = second;
        };
        set(MoveForward, KEY_W);
        set(MoveBackward, KEY_S);
        set(MoveLeft, KEY_A);
        set(MoveRight, KEY_D);
        set(Sprint, KEY_LEFT_SHIFT);
        set(Jump, KEY_SPACE);
        set(Fire, kMouseBase + MOUSE_BUTTON_LEFT);
        set(Aim, kMouseBase + MOUSE_BUTTON_RIGHT);
        set(Interact, KEY_Q);
        set(NextWeapon, KEY_TAB);
        set(EnterVehicle, KEY_F);
        set(Handbrake, KEY_SPACE);
        set(Horn, KEY_H);
        // Only read in vehicles, so Q can be the action key on foot.
        set(LookLeft, KEY_Q);
        set(LookRight, KEY_E);
        set(Radio, KEY_R);
        set(SideMission, KEY_T);
        set(CameraMode, KEY_V);
        set(LookBehind, KEY_C);
        // In a vehicle the keyboard has no analog stick: pull the left stick
        // back with Shift (hold accelerate for a wheelie).
        set(VehicleLeanBack, KEY_LEFT_SHIFT);
        set(VehicleLeanForward, KEY_LEFT_CONTROL);
        set(ForkUp, KEY_UP);
        set(ForkDown, KEY_DOWN);
        // Release the mouse from the window (click to capture it again).
        set(ReleaseMouse, KEY_LEFT_ALT);
        set(Pause, KEY_ESCAPE, KEY_P);
        set(MenuAccept, KEY_ENTER, KEY_KP_ENTER);
        set(MenuBack, KEY_ESCAPE, KEY_BACKSPACE);
        // The menu keys: WASD plus the arrows (the menu context ignores the
        // gameplay bindings, so the movement keys need their own menu row).
        // The prompts show the first of each: the map takes the mouse and the
        // left hand, which need not move.
        set(MenuUp, KEY_W, KEY_UP);
        set(MenuDown, KEY_S, KEY_DOWN);
        set(MenuLeft, KEY_A, KEY_LEFT);
        set(MenuRight, KEY_D, KEY_RIGHT);
        set(MapTarget, KEY_SPACE); // Square on the map
        set(MapLegend, KEY_TAB);   // Cross on the map (MenuAccept works there too)
        set(SkipCutscene, KEY_ENTER, KEY_KP_ENTER); // Cross, like every GTA cutscene skip
    }

    std::string bindingName(int binding)
    {
        if (binding == kNone)
            return "-";
        if (binding >= kMouseBase)
        {
            static const char *kMouse[] = {"Mouse Left", "Mouse Right", "Mouse Middle", "Mouse 4", "Mouse 5",
                                           "Mouse 6", "Mouse 7"};
            const int button = binding - kMouseBase;
            return button >= 0 && button < 7 ? kMouse[button] : "Mouse ?";
        }
        if ((binding >= KEY_A && binding <= KEY_Z) || (binding >= KEY_ZERO && binding <= KEY_NINE))
            return std::string(1, static_cast<char>(binding));
        if (binding >= KEY_F1 && binding <= KEY_F12)
            return "F" + std::to_string(binding - KEY_F1 + 1);
        if (binding >= KEY_KP_0 && binding <= KEY_KP_9)
            return "Num " + std::to_string(binding - KEY_KP_0);
        switch (binding)
        {
        case KEY_SPACE: return "Space";
        case KEY_ESCAPE: return "Esc";
        case KEY_ENTER: return "Enter";
        case KEY_KP_ENTER: return "Num Enter";
        case KEY_TAB: return "Tab";
        case KEY_BACKSPACE: return "Backspace";
        case KEY_INSERT: return "Insert";
        case KEY_DELETE: return "Delete";
        case KEY_HOME: return "Home";
        case KEY_END: return "End";
        case KEY_PAGE_UP: return "Page Up";
        case KEY_PAGE_DOWN: return "Page Down";
        case KEY_UP: return "Up";
        case KEY_DOWN: return "Down";
        case KEY_LEFT: return "Left";
        case KEY_RIGHT: return "Right";
        case KEY_LEFT_SHIFT: return "Left Shift";
        case KEY_RIGHT_SHIFT: return "Right Shift";
        case KEY_LEFT_CONTROL: return "Left Ctrl";
        case KEY_RIGHT_CONTROL: return "Right Ctrl";
        case KEY_LEFT_ALT: return "Left Alt";
        case KEY_RIGHT_ALT: return "Right Alt";
        case KEY_CAPS_LOCK: return "Caps Lock";
        case KEY_GRAVE: return "`";
        case KEY_MINUS: return "-";
        case KEY_EQUAL: return "=";
        case KEY_LEFT_BRACKET: return "[";
        case KEY_RIGHT_BRACKET: return "]";
        case KEY_BACKSLASH: return "\\";
        case KEY_SEMICOLON: return ";";
        case KEY_APOSTROPHE: return "'";
        case KEY_COMMA: return ",";
        case KEY_PERIOD: return ".";
        case KEY_SLASH: return "/";
        default: return "Key " + std::to_string(binding);
        }
    }

    std::string promptBindingName(int binding)
    {
        if (binding == kNone)
            return {};
        if (binding >= kMouseBase)
        {
            static const char *kMouse[] = {"LMB", "RMB", "MMB", "M4", "M5", "M6", "M7"};
            const int button = binding - kMouseBase;
            return button >= 0 && button < 7 ? kMouse[button] : std::string("MOUSE");
        }
        if ((binding >= KEY_A && binding <= KEY_Z) || (binding >= KEY_ZERO && binding <= KEY_NINE))
            return std::string(1, static_cast<char>(binding));
        if (binding >= KEY_F1 && binding <= KEY_F12)
            return "F" + std::to_string(binding - KEY_F1 + 1);
        if (binding >= KEY_KP_0 && binding <= KEY_KP_9)
            return "NUM " + std::to_string(binding - KEY_KP_0);
        switch (binding)
        {
        case KEY_SPACE: return "SPACE";
        case KEY_ESCAPE: return "ESC";
        case KEY_ENTER:
        case KEY_KP_ENTER: return "ENTER";
        case KEY_TAB: return "TAB";
        case KEY_BACKSPACE: return "BKSP";
        case KEY_LEFT_SHIFT:
        case KEY_RIGHT_SHIFT: return "SHIFT";
        case KEY_LEFT_CONTROL:
        case KEY_RIGHT_CONTROL: return "CTRL";
        case KEY_LEFT_ALT:
        case KEY_RIGHT_ALT: return "ALT";
        case KEY_UP: return "UP";
        case KEY_DOWN: return "DOWN";
        case KEY_LEFT: return "LEFT";
        case KEY_RIGHT: return "RIGHT";
        case KEY_MINUS: return "-";
        case KEY_EQUAL: return "=";
        case KEY_LEFT_BRACKET: return "[";
        case KEY_RIGHT_BRACKET: return "]";
        case KEY_BACKSLASH: return "\\";
        case KEY_SEMICOLON: return ";";
        case KEY_APOSTROPHE: return "'";
        case KEY_COMMA: return ",";
        case KEY_PERIOD: return ".";
        case KEY_SLASH: return "/";
        default: return "KEY";
        }
    }
}

PS2HostSettings::PS2HostSettings()
{
    ps2controls::presetGamepad(gamepadLayout, gamepadMap);
    ps2controls::defaultKeys(keys);
}

namespace
{
    PS2HostSettings g_settings;
    bool g_windowApplyPending = false;
    bool g_firstLaunch = false;

    int clampMode(int value) { return std::clamp(value, 0, 2); }
}

PS2HostSettings &ps2HostSettings()
{
    return g_settings;
}

namespace
{
    PS2HostSettings::Renderer rendererFromName(const std::string &name)
    {
        if (name == "cpu")
            return PS2HostSettings::Renderer::Cpu;
        if (name == "vulkan")
            return PS2HostSettings::Renderer::Vulkan;
        return PS2HostSettings::Renderer::OpenGL;
    }

    const char *rendererName(PS2HostSettings::Renderer renderer)
    {
        switch (renderer)
        {
        case PS2HostSettings::Renderer::Cpu:
            return "cpu";
        case PS2HostSettings::Renderer::Vulkan:
            return "vulkan";
        default:
            return "opengl";
        }
    }
}

std::string ps2HostSettingsPath()
{
    // ps2ConfigDirectory() is the user config folder, or the build's own folder
    // in portable mode (see ps2_platform.h).
    return (ps2ConfigDirectory() / "settings.ini").string();
}

void ps2HostSettingsLoad()
{
    PS2HostSettings &s = g_settings;
    std::ifstream in(ps2HostSettingsPath());
    g_firstLaunch = !in.is_open();
    std::string line;
    bool hadKeys = false;
    int keysVersion = 1;
    while (std::getline(in, line))
    {
        const size_t eq = line.find('=');
        if (line.empty() || line[0] == '#' || line[0] == ';' || eq == std::string::npos)
            continue;
        const std::string key = line.substr(0, eq);
        const std::string value = line.substr(eq + 1);
        const char *v = value.c_str();
        if (key == "display_mode")
            s.displayMode = static_cast<PS2HostSettings::DisplayMode>(clampMode(std::atoi(v)));
        else if (key == "window_width")
            s.windowWidth = std::clamp(std::atoi(v), 320, 16384);
        else if (key == "window_height")
            s.windowHeight = std::clamp(std::atoi(v), 240, 16384);
        else if (key == "videos_keep_shape")
            s.videosKeepShape = std::atoi(v) != 0;
        else if (key == "aspect")
            s.aspect = static_cast<PS2HostSettings::Aspect>(clampMode(std::atoi(v)));
        else if (key == "smooth_filtering")
            s.smoothFiltering = std::atoi(v) != 0;
        else if (key == "mouse_sensitivity")
            s.mouseSensitivity = std::clamp(std::strtof(v, nullptr), 0.05f, 20.0f);
        else if (key == "internal_scale")
            s.internalScale = std::clamp(std::atoi(v), 0, 4); // 0 = Auto
        else if (key == "tree_transparency") // was fix_tree_transparency, off unless asked for
            s.fixTreeTransparency = std::atoi(v) != 0;
        else if (key == "renderer")
            s.renderer = rendererFromName(value);
        else if (key == "flicker_filter")
            s.flickerFilter = std::atoi(v) != 0;
        else if (key == "vsync")
            s.vsync = std::atoi(v) != 0;
        else if (key == "smooth_motion")
            s.smoothMotion = std::atoi(v) != 0;
        else if (key == "smooth_motion_rate")
            s.smoothMotionRate = std::clamp(std::atoi(v), 0, 1000);
        else if (key == "frame_rate")
        {
            const int hz = std::atoi(v);
            s.frameRate = hz >= 240 ? PS2HostSettings::FrameRate::Hz240
                                    : (hz >= 180 ? PS2HostSettings::FrameRate::Hz180
                                                 : (hz >= 120 ? PS2HostSettings::FrameRate::Hz120
                                                              : PS2HostSettings::FrameRate::Native));
        }
        else if (key == "motion_blur")
            // Off, or PS2 for anything else: Modern is parked (env-only), and a
            // settings file from when it was in the menu could say 2, which must
            // not become an out-of-range value for a two-item combo.
            s.motionBlur = std::atoi(v) == 1 ? PS2HostSettings::MotionBlur::Off : PS2HostSettings::MotionBlur::PS2;
        else if (key == "colour_grading")
            s.colourGrading = std::atoi(v) != 0;
        else if (key == "glow")
            s.glow = std::atoi(v) != 0;
        else if (key == "motion_blur_strength")
            s.motionBlurStrength = std::clamp(std::strtof(v, nullptr), 0.0f, 1.5f);
        else if (key == "field_of_view")
            (void)v; // field_of_view: removed (the game has its own FOV options)
        else if (key == "draw_distance")
            s.drawDistance = std::clamp(std::strtof(v, nullptr), 0.5f, 6.0f);
        else if (key == "prefer_high_detail_models")
            s.preferHighDetailModels = std::atoi(v) != 0;
        else if (key == "traffic_distance")
            s.trafficDistance = std::clamp(std::strtof(v, nullptr), 1.0f, 3.0f);
        else if (key == "no_pop_in")
            s.noPopIn = std::atoi(v) != 0 || s.highFidelity;
        else if (key == "high_fidelity")
        {
            s.highFidelity = std::atoi(v) != 0;
            s.noPopIn = s.noPopIn || s.highFidelity;
        }
        else if (key == "haze")
            s.haze = std::clamp(std::strtof(v, nullptr), 0.0f, 1.0f);
        else if (key == "mouse_vehicle_camera")
            s.mouseVehicleCamera = std::clamp(std::atoi(v), 0, 4);
        else if (key == "foot_camera")
            s.footCamera = std::clamp(std::atoi(v), 0, 2);
        else if (key == "mouse_turns_player" && std::atoi(v) == 0) // up to v0.1.22
            s.footCamera = 2;
        else if (key == "free_aim")
            s.freeAim = std::atoi(v) != 0;
        else if (key == "crosshair")
            s.crosshair = std::clamp(std::atoi(v), 0, kPs2CrosshairCount - 1);
        else if (key == "crosshair_size")
            s.crosshairSize = std::clamp(static_cast<float>(std::atof(v)), 0.5f, 3.0f);
        else if (key == "gyro")
            s.gyro = static_cast<PS2HostSettings::Gyro>(std::clamp(std::atoi(v), 0, 2));
        else if (key == "gyro_sensitivity")
            s.gyroSensitivity = std::clamp(std::strtof(v, nullptr), 0.25f, 8.0f);
        else if (key == "gyro_invert_y")
            s.gyroInvertY = std::atoi(v) != 0;
        else if (key == "gyro_with_stick")
            s.gyroWithStick = std::atoi(v) != 0;
        else if (key == "gps_route")
            s.gpsRoute = std::atoi(v) != 0;
        else if (key == "radio_wheel")
            s.radioWheel = std::atoi(v) != 0;
        else if (key == "weapon_wheel_slowmo")
            s.weaponWheelSlowMo = std::clamp(static_cast<float>(std::atof(v)), 0.01f, 1.0f);
        else if (key == "radio_wheel_slowmo")
            s.radioWheelSlowMo = std::clamp(static_cast<float>(std::atof(v)), 0.01f, 1.0f);
        else if (key == "startup_hint")
            s.startupHint = std::atoi(v) != 0;
        else if (key == "achievement_popups")
            s.achievementPopups = std::clamp(std::atoi(v), 0, 2);
        else if (key == "achievement_popup_corner")
            s.achievementPopupCorner = std::clamp(std::atoi(v), 0, 3);
        else if (key == "achievement_sound")
            s.achievementSound = std::clamp(std::atoi(v), 0, 3);
        else if (key == "menu_sounds")
            s.menuSounds = std::atoi(v) != 0;
        else if (key == "typed_cheats")
            s.typedCheats = std::atoi(v) != 0;
        else if (key == "weapon_wheel")
            s.weaponWheel = std::atoi(v) != 0;
        else if (key == "map_target_auto_clear")
            s.mapTargetAutoClear = std::atoi(v) != 0;
        else if (key == "map_scroll_speed")
            s.mapScrollSpeed = std::clamp(static_cast<float>(std::atof(v)), 1.0f, 8.0f);
        else if (key == "autosave")
            s.autosave = std::atoi(v) != 0;
        else if (key == "mission_retry")
            s.missionRetry = std::atoi(v) != 0;
        else if (key == "scroll_opens_wheel")
            s.scrollOpensWheel = std::atoi(v) != 0;
        else if (key == "name_font_style")
            s.nameFontStyle = std::atoi(v) == 1 ? 1 : 0;
        else if (key == "weapon_icon_style")
            s.weaponIconStyle = std::atoi(v) == 1 ? 1 : 0;
        else if (key == "weapon_icon_two_tone")
            s.weaponIconTwoTone = (std::strcmp(v, "default") == 0 || *v == '\0') ? -1 : (std::atoi(v) != 0 ? 1 : 0);
        else if (key == "radio_wheel_tint" || key == "radio_wheel_accent" || key == "weapon_icon_colour" ||
                 key == "weapon_icon_highlight" || key == "gps_colour" || key == "gps_target_colour")
        {
            // "#RRGGBB" / "RRGGBB", or empty / "default" for the game's own.
            const char *hex = (*v == '#') ? v + 1 : v;
            char *end = nullptr;
            const long value = std::strtol(hex, &end, 16);
            const int colour = (*hex != '\0' && end == hex + 6 && value >= 0) ? static_cast<int>(value) : -1;
            (key == "radio_wheel_tint"     ? s.radioWheelTint
             : key == "radio_wheel_accent" ? s.radioWheelAccent
             : key == "weapon_icon_colour" ? s.weaponIconColour
             : key == "gps_colour"         ? s.gpsColour
             : key == "gps_target_colour"  ? s.gpsTargetColour
                                           : s.weaponIconHighlight) = colour;
        }
        else if (key == "mouse_invert_y")
            s.mouseInvertY = std::atoi(v) != 0;
        else if (key == "music_station")
            s.musicStation = std::atoi(v) != 0;
        else if (key == "music_station_volume")
            s.musicStationVolume = std::clamp(std::strtof(v, nullptr), 0.0f, 1.0f);
        else if (key == "music_shuffle")
            s.musicShuffle = std::atoi(v) != 0;
        else if (key == "radio_off_enabled")
            s.radioOffEnabled = std::atoi(v) != 0;
        else if (key == "controller")
            s.controllerName = value;
        else if (key == "pnach_cheats")
            s.pnachCheats = std::atoi(v) != 0;
        else if (key == "button_prompts")
            s.buttonPrompts = static_cast<PS2HostSettings::ButtonPrompts>(std::clamp(std::atoi(v), 0, 7));
        else if (key == "mods_disabled")
        {
            s.disabledMods.clear();
            size_t start = 0;
            while (start <= value.size())
            {
                const size_t bar = value.find('|', start);
                const std::string name = value.substr(start, bar == std::string::npos ? std::string::npos : bar - start);
                if (!name.empty())
                    s.disabledMods.push_back(name);
                if (bar == std::string::npos)
                    break;
                start = bar + 1;
            }
        }
        else if (key == "show_at_launch")
            s.showAtLaunch = std::atoi(v) != 0;
        else if (key == "show_fps")
            s.showFps = std::atoi(v) != 0;
        else if (key == "performance_items")
            s.perfItems = ps2PerfItemsFromNames(value);
        else if (key == "fps60")
            s.fps60 = std::atoi(v) != 0;
        else if (key == "present_pacing")
            s.presentPacing = std::atoi(v) != 0;
        else if (key == "display_sync")
            s.displaySync = std::atoi(v) != 0;
        else if (key == "gamepad_layout")
        {
            s.gamepadLayout = static_cast<ps2controls::GamepadLayout>(clampMode(std::atoi(v)));
            if (s.gamepadLayout != ps2controls::GamepadLayout::Custom)
                ps2controls::presetGamepad(s.gamepadLayout, s.gamepadMap);
        }
        else if (key.rfind("pad_", 0) == 0 && s.gamepadLayout == ps2controls::GamepadLayout::Custom)
        {
            // pad_<context>_<host button>=<ps2 button>
            int context = 0, button = 0;
            if (std::sscanf(key.c_str(), "pad_%d_%d", &context, &button) == 2 && context >= 0 &&
                context < ps2controls::kContextCount && button >= 0 && button < ps2controls::kHostButtonCount)
                s.gamepadMap[context][button] = std::clamp(std::atoi(v), ps2controls::kNone, ps2controls::kPs2ButtonCount - 1);
        }
        else if (key == "keys_version")
            keysVersion = std::atoi(v);
        else if (key.rfind("key_", 0) == 0)
        {
            hadKeys = true;
            // key_<action>=<binding>,<binding>
            int action = 0, first = ps2controls::kNone, second = ps2controls::kNone;
            if (std::sscanf(key.c_str(), "key_%d", &action) == 1 && action >= 0 && action < ps2controls::kActionCount &&
                std::sscanf(v, "%d,%d", &first, &second) >= 1)
            {
                s.keys[action][0] = first;
                s.keys[action][1] = second;
            }
        }
    }
    if (hadKeys && keysVersion < 2)
        ps2controls::migrateKeys(s.keys);
    if (hadKeys && keysVersion < 3)
        ps2controls::migrateMenuKeys(s.keys);
    if (std::getenv("PS2X_MODERN_DRIVING") && s.gamepadLayout == ps2controls::GamepadLayout::Classic)
    {
        s.gamepadLayout = ps2controls::GamepadLayout::Modern; // the old switch for trigger driving
        ps2controls::presetGamepad(s.gamepadLayout, s.gamepadMap);
    }
    if (const char *env = std::getenv("PS2X_MOUSE_SENS"))
        s.mouseSensitivity = std::clamp(std::strtof(env, nullptr), 0.05f, 20.0f);
    if (std::getenv("PS2X_MOUSE_INVERT_Y"))
        s.mouseInvertY = true;
    // The launcher's own mode: a fullscreen launcher starts the game fullscreen and a
    // windowed one starts it in a window. Either fullscreen kind already chosen in F2
    // is kept; otherwise fullscreen means borderless.
    if (const char *env = std::getenv("PS2X_DISPLAY_MODE"))
    {
        const std::string mode = env;
        if (mode == "windowed")
            s.displayMode = PS2HostSettings::DisplayMode::Windowed;
        else if (mode == "fullscreen" && s.displayMode == PS2HostSettings::DisplayMode::Windowed)
            s.displayMode = PS2HostSettings::DisplayMode::Borderless;
    }
    g_windowApplyPending = true;
    ps2HostSettingsApplyRenderer();
}

bool ps2GpuNameIsMobile(const std::string &gpuInfo)
{
    // Matching a driver string is crude, but the alternative - a number that
    // is true for every GPU - does not exist. Anything not recognised keeps
    // the size-based guess, so a desktop card is never held back by a miss.
    std::string name;
    name.reserve(gpuInfo.size());
    for (char c : gpuInfo)
        name.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    auto has = [&name](const char *needle) { return name.find(needle) != std::string::npos; };
    if (has("laptop")) // NVIDIA mobile parts ("... RTX 3050 Laptop GPU")
        return true;
    if (has("mobile")) // AMD mobile parts ("... RX 6600M" is caught below)
        return true;
    if (has("intel") && !has("arc")) // an Intel iGPU; Arc is a discrete card
        return true;
    if (has("apple m")) // Apple silicon (integrated, shared memory)
        return true;
    if (has("radeon(tm) graphics") || has("radeon graphics") || has("vega")) // AMD APUs
        return true;
    if (has("mali") || has("adreno")) // ARM parts, should one ever appear
        return true;
    // AMD mobile naming: "RX 6600M", "RX 7600M XT" - a digit run ending in 'm'
    // directly after "rx ".
    for (size_t at = name.find("rx "); at != std::string::npos; at = name.find("rx ", at + 1))
    {
        size_t i = at + 3;
        while (i < name.size() && std::isdigit(static_cast<unsigned char>(name[i])))
            ++i;
        if (i > at + 3 && i < name.size() && name[i] == 'm')
            return true;
    }
    return false;
}

namespace
{
    // What Auto picks from the window alone.
    int autoScaleFromWindow()
    {
        const int height = IsWindowReady() ? GetScreenHeight() : 1080;
        const int wanted = static_cast<int>(std::ceil(0.9 * static_cast<double>(std::max(height, 1)) / 448.0));
        return std::clamp(wanted, 1, 4);
    }

    // Auto is a guess from the window, and on a mobile or integrated GPU the
    // guess is too generous: the downtown scene and the Leone drive-off are
    // GPU-bound at 3x even on an RTX 3050 Laptop, while 2x is smooth there.
    // PS2X_AUTO_SCALE_MAX overrides the cap (1-4) for testing and for anyone
    // whose GPU the name match gets wrong.
    int autoScaleCap()
    {
        if (const char *env = std::getenv("PS2X_AUTO_SCALE_MAX"))
            return std::clamp(std::atoi(env), 1, 4);
        return ps2GpuNameIsMobile(ps2HostSettingsGpuInfo()) ? 2 : 4;
    }

    // Auto's measured cap: lowered a step at a time while the game keeps
    // missing VBlanks at 3x or 4x (see autoScaleFollowPerformance). A GPU name
    // cannot tell an RTX 2070 at 4x from one that keeps up; the frames can.
    int g_autoPerfCap = 4;
}

extern std::atomic<uint64_t> g_ps2VBlankCount, g_ps2VBlankLateCount; // EeScheduler.cpp

namespace
{
    // Called each host frame while Auto is selected. Every 10 s it looks at
    // the share of VBlanks that were late; two windows in a row over 10 %
    // at 3x or above drop Auto one step. It never goes below 2x (below that
    // the VU1 worker, not the GPU, limits: test 19) and never climbs back in
    // the same session, so it cannot oscillate. The first minute (boot,
    // movies, the first load) is not judged. PS2X_AUTO_SCALE_ADAPT=0 turns
    // it off.
    void autoScaleFollowPerformance(int currentScale)
    {
        static const bool s_off = [] {
            const char *env = std::getenv("PS2X_AUTO_SCALE_ADAPT");
            return env != nullptr && std::atoi(env) == 0;
        }();
        if (s_off || currentScale < 3 || std::getenv("PS2X_GS_SCALE") != nullptr)
            return;
        static double s_windowStart = -1.0;
        static uint64_t s_count0 = 0, s_late0 = 0;
        static int s_badWindows = 0;
        const double now = GetTime();
        const uint64_t count = g_ps2VBlankCount.load(std::memory_order_relaxed);
        const uint64_t late = g_ps2VBlankLateCount.load(std::memory_order_relaxed);
        if (s_windowStart < 0.0 || now < 60.0)
        {
            s_windowStart = now;
            s_count0 = count;
            s_late0 = late;
            return;
        }
        if (now - s_windowStart < 10.0)
            return;
        const uint64_t vblanks = count - s_count0, missed = late - s_late0;
        s_windowStart = now;
        s_count0 = count;
        s_late0 = late;
        if (vblanks < 300) // paused or loading: no verdict
            return;
        const double share = static_cast<double>(missed) / static_cast<double>(vblanks);
        s_badWindows = share > 0.10 ? s_badWindows + 1 : 0;
        if (s_badWindows < 2)
            return;
        s_badWindows = 0;
        g_autoPerfCap = std::max(2, currentScale - 1);
        std::cerr << "[settings] internal resolution auto: " << currentScale << "x -> " << g_autoPerfCap
                  << "x (" << static_cast<int>(share * 100.0 + 0.5) << "% of VBlanks late)" << std::endl;
    }
}

// Auto: the smallest whole multiple of the PS2's 448 lines that roughly covers
// the window (90% of its height), 1x-4x. 720p -> 2x, 1080p -> 3x (rendered at
// 1344 lines and scaled down, sharper than a fractional 2.25x would be), 1440p
// -> 3x, 4K -> 4x. The renderer only works in whole multiples. Mobile and
// integrated GPUs stop at 2x (see autoScaleCap).
int ps2HostSettingsEffectiveScale()
{
    if (g_settings.internalScale >= 1)
        return g_settings.internalScale;
    return std::clamp(std::min({autoScaleFromWindow(), autoScaleCap(), g_autoPerfCap}), 1, 4);
}

void ps2HostSettingsGpuIdentified()
{
    // The renderer reports its GPU after the settings were first applied, and
    // Auto's answer depends on it. Derive it again; an explicit scale (saved
    // or PS2X_GS_SCALE) wins and is left alone.
    if (g_settings.internalScale >= 1 || std::getenv("PS2X_GS_SCALE") != nullptr)
        return;
    const int wanted = autoScaleFromWindow();
    const int scale = ps2HostSettingsEffectiveScale();
    g_gsGpuScaleRequest.store(static_cast<uint32_t>(scale), std::memory_order_relaxed);
    const bool capped = scale < wanted;
    if (std::getenv("PS2X_AUTO_SCALE_TRACE") != nullptr || capped)
        std::cerr << "[settings] internal resolution auto: " << scale << "x"
                  << (capped ? " (capped from " + std::to_string(wanted) + "x for a mobile/integrated GPU)" : " (window)")
                  << ", GPU '" << ps2HostSettingsGpuInfo() << "'" << std::endl;
}

void ps2HostSettingsApplyRenderer()
{
    // PS2X_GS_SCALE (tests) wins over the saved value at startup.
    static const char *s_envScale = std::getenv("PS2X_GS_SCALE");
    static bool s_first = true;
    if (!(s_first && s_envScale))
        g_gsGpuScaleRequest.store(static_cast<uint32_t>(ps2HostSettingsEffectiveScale()), std::memory_order_relaxed);
    s_first = false;
    g_gsFixTreeTransparency.store(g_settings.fixTreeTransparency, std::memory_order_relaxed);
    g_gsFlickerFilter.store(g_settings.flickerFilter, std::memory_order_relaxed);
    // PS2X_FRAME_RATE sets how many pictures a second to show. Without it the host
    // loop does, from smoothMotion and the display; the saved frame_rate is from
    // an older kind of interpolation and is ignored.
    static const char *s_envRate = std::getenv("PS2X_FRAME_RATE");
    if (s_envRate != nullptr)
        g_gsFrameRate.store(static_cast<uint32_t>(std::max(60, std::atoi(s_envRate))), std::memory_order_relaxed);
    // Both Off and Modern drop the game's own blur accumulation: Off leaves the
    // picture sharp, Modern replaces the smear with its own. Keeping the game's
    // blur as well would blend two different ghosts.
    //
    // Modern is parked: it is not in the settings menu, and only
    // PS2X_MODERN_BLUR=1 turns it on, because it smears the HUD on frames where
    // the game draws the HUD after the copy that carries the overlay mask to the
    // display (see the note in the renderer). Frame interpolation needs the same
    // mask, so the fix belongs with that work.
    static const char *s_envModern = std::getenv("PS2X_MODERN_BLUR");
    static const char *s_envStrength = std::getenv("PS2X_MODERN_BLUR_STRENGTH");
    const bool modern = s_envModern != nullptr && std::atoi(s_envModern) != 0;
    const float strength = s_envStrength != nullptr ? std::strtof(s_envStrength, nullptr) : g_settings.motionBlurStrength;
    const auto bit = [](GsPostPass pass) { return 1u << static_cast<uint32_t>(pass); };
    uint32_t skip = 0u;
    if (modern || g_settings.motionBlur == PS2HostSettings::MotionBlur::Off)
        skip |= bit(GsPostPass::Trail) | bit(GsPostPass::Soften);
    if (!g_settings.colourGrading)
        skip |= bit(GsPostPass::Grade);
    if (!g_settings.glow)
        skip |= bit(GsPostPass::Glow);
    g_gsSkipPostPasses.store(skip, std::memory_order_relaxed);
    g_gsModernBlur.store(modern, std::memory_order_relaxed);
    g_gsModernBlurStrength.store(modern ? strength : 0.0f, std::memory_order_relaxed);
}

bool ps2HostSettingsFirstLaunch()
{
    return g_firstLaunch;
}

std::string ps2HostSettingsGpuInfo()
{
    // A test hook: PS2X_GPU_INFO lets a run see what Auto decides for a GPU
    // name without owning that GPU.
    if (const char *env = std::getenv("PS2X_GPU_INFO"); env != nullptr && *env != '\0')
        return env;
    return g_gsGpuInfo;
}

PS2HostSettings::Renderer ps2HostSettingsRendererChoice()
{
    std::ifstream in(ps2HostSettingsPath());
    std::string line;
    PS2HostSettings::Renderer choice = PS2HostSettings::Renderer::OpenGL;
    while (std::getline(in, line))
    {
        if (line.rfind("renderer=", 0) == 0)
        {
            std::string value = line.substr(9);
            while (!value.empty() && (value.back() == '\r' || value.back() == ' '))
                value.pop_back();
            choice = rendererFromName(value);
        }
    }
    return choice;
}

bool ps2HostSettingsGpuRenderer()
{
    // The renderer actually running. The GPU backend reports its own state and
    // falls back to a CPU path when it cannot create a GL 4.5 context; this
    // used to report whether PS2X_GS_GPU was set, which greyed out the internal
    // resolution control on every launch once the GPU path became the default.
    return g_gsGpuActive.load(std::memory_order_relaxed);
}

namespace
{
    // A radio wheel colour for the settings file: "#RRGGBB", or "default".
    std::string hexColour(int colour)
    {
        if (colour < 0)
            return "default";
        char text[8];
        std::snprintf(text, sizeof(text), "#%06X", colour & 0xFFFFFF);
        return text;
    }
}

void ps2HostSettingsSave()
{
    const PS2HostSettings &s = g_settings;
    const std::string path = ps2HostSettingsPath();
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
    std::ofstream out(path, std::ios::trunc);
    if (!out)
    {
        std::fprintf(stderr, "[settings] cannot write %s\n", path.c_str());
        return;
    }
    out << "# PS2Recomp host settings (also editable in game: pause menu > Display and PC > PC Options)\n"
        << "show_at_launch=" << (s.showAtLaunch ? 1 : 0) << "\n"
        << "show_fps=" << (s.showFps ? 1 : 0) << "\n"
        << "performance_items=" << ps2PerfItemsToNames(s.perfItems) << "\n"
        << "fps60=" << (s.fps60 ? 1 : 0) << "\n"
        << "present_pacing=" << (s.presentPacing ? 1 : 0) << "\n"
        << "display_sync=" << (s.displaySync ? 1 : 0) << "\n"
        << "pnach_cheats=" << (s.pnachCheats ? 1 : 0) << "\n"
        << "button_prompts=" << static_cast<int>(s.buttonPrompts) << "\n";
    out << "mods_disabled=";
    for (size_t i = 0; i < s.disabledMods.size(); ++i)
        out << (i ? "|" : "") << s.disabledMods[i];
    out << "\n"
        << "display_mode=" << static_cast<int>(s.displayMode) << "\n"
        << "window_width=" << s.windowWidth << "\n"
        << "window_height=" << s.windowHeight << "\n"
        << "aspect=" << static_cast<int>(s.aspect) << "\n"
        << "videos_keep_shape=" << (s.videosKeepShape ? 1 : 0) << "\n"
        << "smooth_filtering=" << (s.smoothFiltering ? 1 : 0) << "\n"
        << "internal_scale=" << s.internalScale << "\n"
        << "vsync=" << (s.vsync ? 1 : 0) << "\n"
        << "pnach_cheats=" << (s.pnachCheats ? 1 : 0) << "\n"
        << "tree_transparency=" << (s.fixTreeTransparency ? 1 : 0) << "\n"
        << "renderer=" << rendererName(s.renderer) << "\n"
        << "flicker_filter=" << (s.flickerFilter ? 1 : 0) << "\n"
        << "vsync=" << (s.vsync ? 1 : 0) << "\n"
        << "frame_rate=" << static_cast<int>(s.frameRate) << "\n"
        << "smooth_motion=" << (s.smoothMotion ? 1 : 0) << "\n"
        << "smooth_motion_rate=" << s.smoothMotionRate << "\n"
        << "motion_blur=" << static_cast<int>(s.motionBlur) << "\n"
        << "motion_blur_strength=" << s.motionBlurStrength << "\n"
        << "colour_grading=" << (s.colourGrading ? 1 : 0) << "\n"
        << "glow=" << (s.glow ? 1 : 0) << "\n"

        << "draw_distance=" << s.drawDistance << "\n"
        << "prefer_high_detail_models=" << (s.preferHighDetailModels ? 1 : 0) << "\n"
        << "traffic_distance=" << s.trafficDistance << "\n"
        << "no_pop_in=" << (s.noPopIn ? 1 : 0) << "\n"
        << "high_fidelity=" << (s.highFidelity ? 1 : 0) << "\n"
        << "haze=" << s.haze << "\n"
        << "mouse_sensitivity=" << s.mouseSensitivity << "\n"
        << "mouse_invert_y=" << (s.mouseInvertY ? 1 : 0) << "\n"
        << "mouse_vehicle_camera=" << s.mouseVehicleCamera << "\n"
        << "foot_camera=" << s.footCamera << "\n"
        << "free_aim=" << (s.freeAim ? 1 : 0) << "\n"
        << "crosshair=" << s.crosshair << "\n"
        << "crosshair_size=" << s.crosshairSize << "\n"
        << "gyro=" << static_cast<int>(s.gyro) << "\n"
        << "gyro_sensitivity=" << s.gyroSensitivity << "\n"
        << "gyro_invert_y=" << (s.gyroInvertY ? 1 : 0) << "\n"
        << "gyro_with_stick=" << (s.gyroWithStick ? 1 : 0) << "\n"
        << "gps_route=" << (s.gpsRoute ? 1 : 0) << "\n"
        << "radio_wheel=" << (s.radioWheel ? 1 : 0) << "\n"
        << "radio_wheel_slowmo=" << s.radioWheelSlowMo << "\n"
        << "weapon_wheel_slowmo=" << s.weaponWheelSlowMo << "\n"
        << "radio_wheel_tint=" << hexColour(s.radioWheelTint) << "\n"
        << "radio_wheel_accent=" << hexColour(s.radioWheelAccent) << "\n"
        << "startup_hint=" << (s.startupHint ? 1 : 0) << "\n"
        << "achievement_popups=" << s.achievementPopups << "\n"
        << "achievement_popup_corner=" << s.achievementPopupCorner << "\n"
        << "achievement_sound=" << s.achievementSound << "\n"
        << "menu_sounds=" << (s.menuSounds ? 1 : 0) << "\n"
        << "typed_cheats=" << (s.typedCheats ? 1 : 0) << "\n"
        << "weapon_wheel=" << (s.weaponWheel ? 1 : 0) << "\n"
        << "weapon_icon_style=" << s.weaponIconStyle << "\n"
        << "name_font_style=" << s.nameFontStyle << "\n"
        << "scroll_opens_wheel=" << (s.scrollOpensWheel ? 1 : 0) << "\n"
        << "autosave=" << (s.autosave ? 1 : 0) << "\n"
        << "mission_retry=" << (s.missionRetry ? 1 : 0) << "\n"
        << "gps_colour=" << hexColour(s.gpsColour) << "\n"
        << "map_scroll_speed=" << s.mapScrollSpeed << "\n"
        << "map_target_auto_clear=" << (s.mapTargetAutoClear ? 1 : 0) << "\n"
        << "gps_target_colour=" << hexColour(s.gpsTargetColour) << "\n"
        << "weapon_icon_colour=" << hexColour(s.weaponIconColour) << "\n"
        << "weapon_icon_highlight=" << hexColour(s.weaponIconHighlight) << "\n"
        << "weapon_icon_two_tone="
        << (s.weaponIconTwoTone < 0 ? std::string("default") : std::to_string(s.weaponIconTwoTone)) << "\n"
        << "controller=" << s.controllerName << "\n"
        << "music_station=" << (s.musicStation ? 1 : 0) << "\n"
        << "music_station_volume=" << s.musicStationVolume << "\n"
        << "music_shuffle=" << (s.musicShuffle ? 1 : 0) << "\n"
        << "radio_off_enabled=" << (s.radioOffEnabled ? 1 : 0) << "\n"
        << "gamepad_layout=" << static_cast<int>(s.gamepadLayout) << "\n"
        << "keys_version=3\n";
    out << "mods_disabled=";
    for (size_t i = 0; i < s.disabledMods.size(); ++i)
        out << (i ? "|" : "") << s.disabledMods[i];
    out << "\n";
    // Load sees the layout before the per-button lines.
    if (s.gamepadLayout == ps2controls::GamepadLayout::Custom)
        for (int context = 0; context < ps2controls::kContextCount; ++context)
            for (int button = 0; button < ps2controls::kHostButtonCount; ++button)
                out << "pad_" << context << "_" << button << "=" << s.gamepadMap[context][button] << "\n";
    for (int action = 0; action < ps2controls::kActionCount; ++action)
        out << "key_" << action << "=" << s.keys[action][0] << "," << s.keys[action][1] << "  # "
            << ps2controls::actionName(action) << "\n";
}

void ps2HostSettingsRequestWindowApply()
{
    g_windowApplyPending = true;
}

void ps2HostSettingsApplyWindow()
{
    PS2HostSettings &s = g_settings;
    // Auto internal resolution follows the window: re-evaluate when it
    // changes size (a scale change rebuilds the render targets, so only then).
    if (s.internalScale == 0)
    {
        static int s_lastAuto = 0;
        autoScaleFollowPerformance(ps2HostSettingsEffectiveScale());
        const int scale = ps2HostSettingsEffectiveScale();
        if (std::getenv("PS2X_AUTO_SCALE_TRACE") != nullptr)
            std::cerr << "[settings] auto scale: " << scale << "x (window wants " << autoScaleFromWindow()
                      << "x, cap " << autoScaleCap() << "x, saved " << s.internalScale << ", GPU '"
                      << ps2HostSettingsGpuInfo() << "')" << std::endl;
        if (scale != s_lastAuto)
        {
            s_lastAuto = scale;
            static const char *s_envScale = std::getenv("PS2X_GS_SCALE");
            if (s_envScale == nullptr)
                g_gsGpuScaleRequest.store(static_cast<uint32_t>(scale), std::memory_order_relaxed);
        }
    }
    // Applied every call (the host calls this each frame) so the toggle takes
    // effect at once; the static keeps the GL call from being re-issued.
    static int s_appliedVsync = -1;
    if (s_appliedVsync != (s.vsync ? 1 : 0))
    {
        s_appliedVsync = s.vsync ? 1 : 0;
        if (s.vsync)
            SetWindowState(FLAG_VSYNC_HINT);
        else
            ClearWindowState(FLAG_VSYNC_HINT);
    }
    // Borderless at startup on Windows can come out misplaced: the first
    // apply runs before the window has settled on its monitor and DPI scale,
    // and the resize Windows makes right after leaves the borderless window
    // offset (toggling it off and on fixed it). So for the first seconds,
    // check that the borderless window covers its monitor and, if not,
    // re-apply - at most twice, logged either way.
    {
        static int s_frames = 0, s_retries = 0;
        static bool s_reported = false;
        ++s_frames;
        if (s.displayMode == PS2HostSettings::DisplayMode::Borderless && IsWindowState(FLAG_BORDERLESS_WINDOWED_MODE) &&
            s_frames >= 20 && s_frames <= 600 && s_frames % 20 == 0 && !g_windowApplyPending)
        {
            const int monitor = GetCurrentMonitor();
            const Vector2 monitorPos = GetMonitorPosition(monitor);
            const Vector2 windowPos = GetWindowPosition();
            const int mw = GetMonitorWidth(monitor), mh = GetMonitorHeight(monitor);
            const int ww = GetScreenWidth(), wh = GetScreenHeight();
            const bool covers = std::abs(windowPos.x - monitorPos.x) < 2.0f && std::abs(windowPos.y - monitorPos.y) < 2.0f &&
                                std::abs(ww - mw) < 2 && std::abs(wh - mh) < 2;
            if (!covers && s_retries < 2)
            {
                ++s_retries;
                std::fprintf(stderr,
                             "[window] borderless misplaced (window %dx%d at %.0f,%.0f, monitor %d %dx%d at %.0f,%.0f): "
                             "re-applying (%d)\n",
                             ww, wh, windowPos.x, windowPos.y, monitor, mw, mh, monitorPos.x, monitorPos.y, s_retries);
                ToggleBorderlessWindowed();
                ToggleBorderlessWindowed();
            }
            else if (!s_reported && (covers || s_retries >= 2))
            {
                s_reported = true;
                std::fprintf(stderr, "[window] borderless %s (window %dx%d at %.0f,%.0f, monitor %d %dx%d at %.0f,%.0f)\n",
                             covers ? "ok" : "still misplaced after re-applying", ww, wh, windowPos.x, windowPos.y, monitor,
                             mw, mh, monitorPos.x, monitorPos.y);
            }
        }
    }
    if (!g_windowApplyPending)
    {
        // Remember a window resized by hand.
        if (s.displayMode == PS2HostSettings::DisplayMode::Windowed && !IsWindowFullscreen() &&
            !IsWindowState(FLAG_BORDERLESS_WINDOWED_MODE) && IsWindowResized())
        {
            s.windowWidth = GetScreenWidth();
            s.windowHeight = GetScreenHeight();
        }
        return;
    }
    g_windowApplyPending = false;

    // Leave the current mode first, then enter the requested one.
    if (IsWindowFullscreen() && s.displayMode != PS2HostSettings::DisplayMode::Fullscreen)
        ToggleFullscreen();
    if (IsWindowState(FLAG_BORDERLESS_WINDOWED_MODE) && s.displayMode != PS2HostSettings::DisplayMode::Borderless)
        ToggleBorderlessWindowed();

    switch (s.displayMode)
    {
    case PS2HostSettings::DisplayMode::Windowed:
    {
        const int monitor = GetCurrentMonitor();
        const int width = std::min(s.windowWidth, std::max(320, GetMonitorWidth(monitor)));
        const int height = std::min(s.windowHeight, std::max(240, GetMonitorHeight(monitor)));
        SetWindowSize(width, height);
        const Vector2 monitorPos = GetMonitorPosition(monitor);
        SetWindowPosition(static_cast<int>(monitorPos.x) + (GetMonitorWidth(monitor) - width) / 2,
                          static_cast<int>(monitorPos.y) + (GetMonitorHeight(monitor) - height) / 2);
        break;
    }
    case PS2HostSettings::DisplayMode::Borderless:
        if (!IsWindowState(FLAG_BORDERLESS_WINDOWED_MODE))
            ToggleBorderlessWindowed();
        break;
    case PS2HostSettings::DisplayMode::Fullscreen:
        if (!IsWindowFullscreen())
        {
            const int monitor = GetCurrentMonitor();
            SetWindowSize(GetMonitorWidth(monitor), GetMonitorHeight(monitor));
            ToggleFullscreen();
        }
        break;
    }
}

bool ps2HostLaunchedFromLauncher()
{
    // Read once: the environment cannot change under us, and this is asked every
    // frame the settings menu draws.
    static const bool launched = []
    {
        const char *value = std::getenv("PS2X_LAUNCHED_FROM_LAUNCHER");
        return value != nullptr && *value != '\0' && std::string(value) != "0";
    }();
    return launched;
}
