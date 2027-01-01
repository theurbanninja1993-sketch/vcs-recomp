#include "runtime/ps2_pad.h"
#include "runtime/ps2_pad_motion_report.h"
#include "runtime/ps2_host_settings.h"
#include "MiniTest.h"
#include "ps2_stubs.h"
#include "ps2_syscalls.h"
#include "Stubs/Pad.h"

#include <cmath>
#include <vector>
#include <cstdint>
#include <string>

namespace ps2_game_overrides::detail
{
    std::string helpButtonText(const std::string &entry, const std::string &original, const std::string &set, int context,
                               std::string (*picture)(int slot) = nullptr);
}


namespace
{
    constexpr uint32_t kPadDataAddr = 0x1000;

    constexpr uint16_t kPadBtnSelect = 1u << 0;
    constexpr uint16_t kPadBtnL3 = 1u << 1;
    constexpr uint16_t kPadBtnR3 = 1u << 2;
    constexpr uint16_t kPadBtnStart = 1u << 3;
    constexpr uint16_t kPadBtnUp = 1u << 4;
    constexpr uint16_t kPadBtnRight = 1u << 5;
    constexpr uint16_t kPadBtnDown = 1u << 6;
    constexpr uint16_t kPadBtnLeft = 1u << 7;
    constexpr uint16_t kPadBtnL2 = 1u << 8;
    constexpr uint16_t kPadBtnR2 = 1u << 9;
    constexpr uint16_t kPadBtnL1 = 1u << 10;
    constexpr uint16_t kPadBtnR1 = 1u << 11;
    constexpr uint16_t kPadBtnTriangle = 1u << 12;
    constexpr uint16_t kPadBtnCircle = 1u << 13;
    constexpr uint16_t kPadBtnCross = 1u << 14;
    constexpr uint16_t kPadBtnSquare = 1u << 15;

    void setRegU32(R5900Context &ctx, int reg, uint32_t value)
    {
        ctx.r[reg] = _mm_set_epi64x(0, static_cast<int64_t>(value));
    }

    void openPadPort(R5900Context &ctx, std::vector<uint8_t> &rdram, uint32_t port = 0, uint32_t slot = 0)
    {
        setRegU32(ctx, 4, port);
        setRegU32(ctx, 5, slot);
        setRegU32(ctx, 6, kPadDataAddr + 0x200u);
        ps2_stubs::scePadPortOpen(rdram.data(), &ctx, nullptr);
    }

    void closePadPort(R5900Context &ctx, std::vector<uint8_t> &rdram, uint32_t port = 0, uint32_t slot = 0)
    {
        setRegU32(ctx, 4, port);
        setRegU32(ctx, 5, slot);
        ps2_stubs::scePadPortClose(rdram.data(), &ctx, nullptr);
    }

    void runPadRead(R5900Context &ctx, std::vector<uint8_t> &rdram)
    {
        setRegU32(ctx, 4, 0u);
        setRegU32(ctx, 5, 0u);
        setRegU32(ctx, 6, kPadDataAddr); // a2
        ps2_stubs::scePadRead(rdram.data(), &ctx, nullptr);
    }

    uint16_t readButtons(const std::vector<uint8_t> &rdram)
    {
        const uint8_t *data = rdram.data() + kPadDataAddr;
        return static_cast<uint16_t>(data[2] | (data[3] << 8));
    }
}

void register_pad_input_tests()
{
    MiniTest::Case("PadInput", [](TestCase &tc)
                   {
        tc.Run("videos keep 4:3 on a wider picture unless switched off", [](TestCase &t)
        {
            const auto is = [](float a, float b) { return a > b - 0.001f && a < b + 0.001f; };
            PS2HostSettings s;
            t.IsTrue(s.videosKeepShape, "on by default");
            t.IsTrue(is(s.displayAspect(1920, 1080, true), 4.0f / 3.0f) && is(s.displayAspect(1920, 1080, false), 4.0f / 3.0f), "4:3 is always 4:3");
            for (const auto aspect : {PS2HostSettings::Aspect::Widescreen, PS2HostSettings::Aspect::Stretch})
            {
                s.aspect = aspect;
                s.videosKeepShape = true;
                const float play = aspect == PS2HostSettings::Aspect::Widescreen ? 16.0f / 9.0f : 21.0f / 9.0f;
                t.IsTrue(is(s.displayAspect(2520, 1080, true), 4.0f / 3.0f), "a video keeps its shape");
                t.IsTrue(is(s.displayAspect(2520, 1080, false), play), "play does not change");
                s.videosKeepShape = false;
                t.IsTrue(is(s.displayAspect(2520, 1080, true), play), "switched off: as before");
            }
        });

        tc.Run("Circle / B goes back in the menus and is shown for it, in both layouts", [](TestCase &t)
        {
            namespace pc = ps2controls;
            constexpr int kTriangle = 12, kCircle = 13;
            for (const pc::GamepadLayout layout : {pc::GamepadLayout::Classic, pc::GamepadLayout::Modern})
            {
                int map[pc::kContextCount][pc::kHostButtonCount];
                pc::presetGamepad(layout, map);
                t.Equals(map[pc::Menus][pc::PadB], kTriangle, "the games' menus read Triangle as back");
                t.Equals(map[pc::Menus][pc::PadY], pc::kNone, "Triangle does nothing there");
            }
            int classic[pc::kContextCount][pc::kHostButtonCount];
            pc::presetGamepad(pc::GamepadLayout::Classic, classic);
            t.Equals(classic[pc::OnFoot][pc::PadB], kCircle, "play is unchanged");
        });

        tc.Run("the Modern layout drives with the triggers only, Cross / A is the handbrake", [](TestCase &t)
        {
            namespace pc = ps2controls;
            constexpr int kL2 = 8, kR2 = 9, kR1 = 11, kCircle = 13, kCross = 14, kSquare = 15;
            int map[pc::kContextCount][pc::kHostButtonCount];
            pc::presetGamepad(pc::GamepadLayout::Modern, map);
            const int *car = map[pc::InVehicle];
            for (int b = 0; b < pc::kHostButtonCount; ++b)
            {
                t.Equals(car[b] == kCross, b == pc::PadRT, "only the right trigger accelerates");
                t.Equals(car[b] == kSquare, b == pc::PadLT, "only the left trigger brakes");
            }
            t.Equals(car[pc::PadA], kR1, "handbrake");
            t.Equals(car[pc::PadRB], kCircle, "shoot");
            t.Equals(car[pc::PadX], kL2, "look left");
            t.Equals(car[pc::PadB], kR2, "look right");
        });

        tc.Run("a mouse drive-by takes the side looked at when fire is pressed, until it is released", [](TestCase &t)
               {
            auto next = PSPadBackend::nextSideFire;
            t.Equals(next(0, true, false, true, 0.2f), 0, "looking forward: fire as before");
            t.Equals(next(0, true, false, true, -1.4f), -1, "left");
            t.Equals(next(0, true, false, true, 1.4f), 1, "right");
            t.Equals(next(0, true, false, true, 3.0f), 0, "behind is no side");
            t.Equals(next(-1, true, true, true, 0.0f), -1, "kept while fire is held");
            t.Equals(next(0, true, true, true, 1.4f), 0, "turning while firing forward changes nothing");
            t.Equals(next(-1, false, true, true, -1.4f), 0, "ends with the release");
            t.Equals(next(0, true, false, false, -1.4f), 0, "not in helicopters");
            t.Equals(next(-1, true, true, false, -1.4f), 0, "nor after getting out");
        });

        tc.Run("a held button fires once, and never when the press began in a menu", [](TestCase &t)
               {
            Ps2HoldButton hold;
            t.IsFalse(hold.update(true, false, 10.0, 0.75), "just pressed");
            t.IsTrue(hold.update(true, false, 10.8, 0.75), "held long enough");
            t.IsFalse(hold.update(true, false, 12.0, 0.75), "once per press");
            hold.update(false, false, 12.1, 0.75);
            t.IsFalse(hold.update(true, true, 13.0, 0.75), "scrolling a menu");
            t.IsFalse(hold.update(true, true, 15.0, 0.75), "however long");
            t.IsFalse(hold.update(true, false, 16.0, 0.75), "nor once the menu has closed");
            hold.update(false, false, 16.1, 0.75);
            hold.update(true, false, 17.0, 0.75);
            t.IsTrue(hold.update(true, false, 17.8, 0.75), "a new press counts again");
            Ps2HoldButton key;
            t.IsTrue(key.update(true, false, 1.0, 0.0), "a tap fires at once");
        });

        tc.Run("binding a controller button by action: two actions trade places", [](TestCase &t)
               {
            namespace pc = ps2controls;
            int map[pc::kContextCount][pc::kHostButtonCount];
            pc::presetGamepad(pc::GamepadLayout::Modern, map);
            int *car = map[pc::InVehicle];
            // Accelerate (Cross, 14) from RT to A, which was the handbrake (R1, 11).
            pc::bindPadAction(car, 14, pc::PadA, pc::PadRT);
            t.Equals(car[pc::PadA], 14, "A accelerates");
            t.Equals(car[pc::PadRT], 11, "RT took the handbrake");
            pc::bindPadAction(car, 14, pc::PadLS, pc::kNone);
            t.Equals(car[pc::PadLS], 14, "an alternate is added");
            t.Equals(car[pc::PadA], 14, "and the first stays");
            pc::bindPadAction(car, 14, pc::PadA, pc::PadLS);
            t.Equals(car[pc::PadLS], pc::kNone, "the same action twice on one button: the other is free");
            pc::bindPadAction(car, 14, pc::kNone, pc::PadA);
            t.Equals(car[pc::PadA], pc::kNone, "cleared");
            for (int b = 0; b < pc::kPs2ButtonCount; ++b)
            {
                t.IsTrue(pc::padActionName(pc::OnFoot, b) != nullptr, "every button has an action on foot");
                t.IsTrue(pc::padActionName(pc::InVehicle, b) != nullptr, "and in vehicles");
            }
        });

        tc.Run("LCS help texts name the player's own keys and buttons", [](TestCase &t)
               {
            namespace pc = ps2controls;
            using ps2_game_overrides::detail::helpButtonText;
            PS2HostSettings &settings = ps2HostSettings();
            const PS2HostSettings before = settings;
            pc::defaultKeys(settings.keys);
            pc::presetGamepad(pc::GamepadLayout::Modern, settings.gamepadMap);
            t.Equals(helpButtonText("C0VELL", "L2 button", "keyboard", pc::OnFoot), std::string("Q"), "look left");
            t.Equals(helpButtonText("C0VEHN", "L3 button", "keyboard", pc::OnFoot), std::string("H"), "horn");
            t.Equals(helpButtonText("C0VELB", "L2 button + R2 button", "keyboard", pc::InVehicle), std::string("C"), "behind");
            t.Equals(helpButtonText("C0VESTR", "left analog stick", "keyboard", pc::InVehicle), std::string("A and D"), "steer");
            t.Equals(helpButtonText("C0FLUP", "up directional button", "keyboard", pc::InVehicle), std::string("UP"), "raise the forks");
            t.Equals(helpButtonText("C0FLDN", "down directional button", "keyboard", pc::InVehicle), std::string("DOWN"), "lower them");
            t.Equals(helpButtonText("C0FLUP", "up directional button", "xbox", pc::InVehicle), std::string("up directional button"), "Classic: the D-pad");
            settings.gamepadLayout = pc::GamepadLayout::Modern;
            t.Equals(helpButtonText("C0FLUP", "up directional button", "xbox", pc::InVehicle), std::string("right analog stick up"), "Modern: the stick");
            t.Equals(helpButtonText("C0VEWEP", "~O~", "keyboard", pc::InVehicle), std::string("~O~"), "symbols stay");
            t.Equals(helpButtonText("C0VELL", "L2 button", "", pc::InVehicle), std::string("L2 button"), "original prompts");
            t.Equals(helpButtonText("C0VELL", "L2 button", "xbox", pc::OnFoot), std::string("X button"), "Modern, in vehicles");
            t.Equals(helpButtonText("C0PDCWE", "L2 and R2 buttons", "xbox", pc::InVehicle), std::string("LB and RB buttons"), "on foot");
            t.Equals(helpButtonText("C0HERO", "L2 button and R2 button", "keyboard", pc::InVehicle), std::string("Q and E"), "helicopters");
            t.Equals(helpButtonText("C0HERO", "Tasten L2 und R2", "keyboard", pc::InVehicle), std::string("Q / E"), "other languages: only keys");
            t.Equals(helpButtonText("C0PDLOO", "rechter Analog-Regler", "keyboard", pc::OnFoot), std::string("rechter Analog-Regler"), "and no English words");
            t.Equals(helpButtonText("C0PDLOO", "right analog stick", "xbox", pc::OnFoot), std::string("right analog stick"), "a stick without its picture");
            t.Equals(helpButtonText("C0AMMOV", "left analog stick, or directional buttons", "xbox", pc::OnFoot),
                     std::string("left analog stick, or directional buttons"), "and with more words");
            settings.keys[pc::Horn][0] = settings.keys[pc::Horn][1] = pc::kNone;
            t.Equals(helpButtonText("C0VEHN", "L3 button", "keyboard", pc::OnFoot), std::string("L3 button"), "no key: as it was");
            settings = before;
        });

        tc.Run("keys saved before look left / right: F alone enters, the horn leaves Q", [](TestCase &t)
               {
            namespace pc = ps2controls;
            int keys[pc::kActionCount][2];
            pc::defaultKeys(keys);
            t.Equals(keys[pc::EnterVehicle][0], 70, "F by default");
            t.Equals(keys[pc::EnterVehicle][1], pc::kNone, "and nothing else");
            keys[pc::EnterVehicle][0] = 69, keys[pc::EnterVehicle][1] = 70;
            keys[pc::Horn][0] = 81;
            pc::migrateKeys(keys);
            t.Equals(keys[pc::EnterVehicle][0], 70, "E goes");
            t.Equals(keys[pc::EnterVehicle][1], pc::kNone, "F moves up");
            t.Equals(keys[pc::Horn][0], 72, "H");
            keys[pc::EnterVehicle][0] = 69;
            pc::migrateKeys(keys);
            t.Equals(keys[pc::EnterVehicle][0], 70, "never without a key");
        });

        tc.Run("menu keys saved up to v0.1.22: only the old defaults change", [](TestCase &t)
               {
            namespace pc = ps2controls;
            int keys[pc::kActionCount][2];
            pc::defaultKeys(keys);
            keys[pc::MenuBack][0] = 259, keys[pc::MenuBack][1] = pc::kNone; // Backspace
            keys[pc::MenuUp][0] = 265, keys[pc::MenuUp][1] = 87;            // the arrow, W
            keys[pc::MenuDown][0] = 75, keys[pc::MenuDown][1] = pc::kNone;  // K: the player's own
            pc::migrateMenuKeys(keys);
            t.Equals(keys[pc::MenuBack][0], 256, "Esc");
            t.Equals(keys[pc::MenuBack][1], 259, "and Backspace still");
            t.Equals(keys[pc::MenuUp][0], 87, "W first");
            t.Equals(keys[pc::MenuUp][1], 265, "then the arrow");
            t.Equals(keys[pc::MenuDown][0], 75, "the player's own key stays");
            t.Equals(keys[pc::MapLegend][0], 258, "Tab");
            pc::defaultKeys(keys);
            keys[pc::MapTarget][0] = 258;                                    // the player's Tab
            keys[pc::MenuAccept][1] = 256;                                   // and Esc
            keys[pc::MenuBack][0] = 259, keys[pc::MenuBack][1] = pc::kNone;
            pc::migrateMenuKeys(keys);
            t.Equals(keys[pc::MapTarget][0], 258, "their Tab stays the target");
            t.Equals(keys[pc::MapLegend][0], pc::kNone, "and not the legend as well");
            t.Equals(keys[pc::MenuBack][0], 259, "their Esc is not Back as well");
        });

        tc.Run("the right stick counts as held past its rest offset", [](TestCase &t)
        {
            t.IsFalse(ps2StickHeld(0.05f, -0.06f), "a worn stick at rest");
            // A DualSense (1) and Steam's copy of it (3).
            Ps2PadUse pads[4];
            pads[1].usable = pads[3].usable = pads[3].copy = true;
            t.Equals(ps2ChooseGamepad(pads, -1, 99.0), 1, "nothing used yet: the real pad");
            pads[3].used = pads[3].touched = true;
            t.Equals(ps2ChooseGamepad(pads, 1, 0.1), 1, "the copy lets go a little later");
            t.Equals(ps2ChooseGamepad(pads, 1, 2.0), 3, "only the virtual pad is used: a pad Steam alone can read");
            pads[1].used = pads[1].touched = true;
            t.Equals(ps2ChooseGamepad(pads, 3, 0.0), 1, "the real pad takes over at once");
            pads[1] = Ps2PadUse{};
            t.Equals(ps2ChooseGamepad(pads, 1, 0.1), 3, "unplugged: what is left");
            // The menus' cursor: the mouse shows it, a controller hides it.
            {
                Ps2PointerUse use;
                t.IsTrue(use.update(1.0, false, false, 0.0f, false), "shown before anything is used");
                t.IsFalse(use.update(2.0, true, false, 0.0f, false), "a controller hides it");
                t.IsFalse(use.update(2.1, false, true, 50.0f, false), "Steam's mouse from the controller does not count");
                t.IsFalse(use.update(3.0, false, false, 400.0f, true), "the jump as a menu opens does not count");
                t.IsFalse(use.update(4.0, false, false, 2.0f, false), "a shaken desk does not count");
                t.IsFalse(use.update(5.0, false, false, 2.0f, false), "nor another time");
                t.IsFalse(use.update(5.1, false, false, 2.0f, false), "slow motion...");
                t.IsTrue(use.update(5.2, false, false, 2.0f, false), "...shows it");
                use.update(6.0, true, false, 0.0f, false);
                t.IsTrue(use.update(7.0, false, true, 0.0f, false), "a click shows it");
            }
            t.IsTrue(ps2ForkStick(0.0f, -1.0f) == 1 && ps2ForkStick(0.1f, 0.8f) == -1, "the forks up and down");
            t.IsTrue(ps2ForkStick(0.9f, -0.5f) == 0 && ps2ForkStick(0.0f, 0.2f) == 0, "not while turning the camera");
            t.IsTrue(ps2StickHeld(0.0f, 0.3f) && ps2StickHeld(-0.2f, 0.0f), "pushed");
        });

        tc.Run("motion aiming: directions, tilt, drift", [](TestCase &t)
        {
            constexpr float kStep = 0.004f, kDegrees = 57.29578f;
            const auto turn = [&](Ps2GyroFilter &f, float x, float y, float z, float upY, float upZ, int samples, float &right, float &up)
            {
                const float gyro[3] = {x, y, z}, accel[3] = {0.0f, upY, upZ};
                for (int i = 0; i < samples; ++i)
                    f.sample(gyro, accel, kStep);
                f.take(right, up);
                right *= kDegrees, up *= kDegrees;
            };
            const auto near = [](float a, float b) { return std::fabs(a - b) < 0.5f; };
            float right = 0.0f, up = 0.0f;
            Ps2GyroFilter flat;
            turn(flat, 0.0f, -90.0f, 0.0f, 1.0f, 0.0f, 125, right, up); // half a second, clockwise from above
            t.IsTrue(near(right, 45.0f) && near(up, 0.0f), "flat: a turn to the right");
            turn(flat, 60.0f, 0.0f, 0.0f, 1.0f, 0.0f, 125, right, up);
            t.IsTrue(near(right, 0.0f) && near(up, 30.0f), "the front lifted looks up");
            // Held at 45 degrees, the same turn about the vertical is in two axes.
            Ps2GyroFilter tilted;
            turn(tilted, 0.0f, -63.64f, -63.64f, 0.7071f, 0.7071f, 125, right, up);
            t.IsTrue(near(right, 45.0f), "tilted: as far as when flat");
            // A sensor at rest that reads 1 degree a second is not a turn.
            Ps2GyroFilter drifting;
            turn(drifting, 1.0f, 1.0f, 0.0f, 1.0f, 0.0f, 300, right, up);
            turn(drifting, 1.0f, 1.0f, 0.0f, 1.0f, 0.0f, 2500, right, up);
            t.IsTrue(std::fabs(right) < 0.05f && std::fabs(up) < 0.05f, "drift is learnt while the pad lies still");
        });

        tc.Run("motion sensors in the USB reports of PlayStation pads", [](TestCase &t)
        {
            const auto put = [](uint8_t *p, int v) { p[0] = static_cast<uint8_t>(v), p[1] = static_cast<uint8_t>(v >> 8); };
            const auto near = [](float a, float b) { return std::fabs(a - b) < 0.01f; };
            for (const bool dualSense : {true, false})
            {
                Ps2MotionReport pad;
                t.IsTrue(pad.setPad(0x054cu, dualSense ? 0x0ce6u : 0x09ccu), "a pad it knows");
                uint8_t calibration[41] = {pad.calibrationReport()};
                // 540 degrees a second is 8640, 9000 and 8000 units; 1 g is 8192, off by 100 on the third axis.
                const int range[3] = {8640, 9000, 8000};
                for (int i = 0; i < 3; ++i)
                {
                    put(calibration + (dualSense ? 7 + i * 4 : 7 + i * 2), range[i]);
                    put(calibration + (dualSense ? 9 + i * 4 : 13 + i * 2), -range[i]);
                    put(calibration + 23 + i * 4, 8192 + (i == 2 ? 100 : 0));
                    put(calibration + 25 + i * 4, -8192 + (i == 2 ? 100 : 0));
                }
                put(calibration + 19, 540), put(calibration + 21, 540);
                t.IsTrue(pad.calibrate(calibration, sizeof calibration), "calibration");
                uint8_t report[64] = {0x01};
                const int at = dualSense ? 16 : 13;
                put(report + at, 864), put(report + at + 2, -900), put(report + at + 4, 800);
                put(report + at + 6, 0), put(report + at + 8, 8192), put(report + at + 10, 100);
                float gyro[3], accel[3], seconds = 1.0f;
                put(report + (dualSense ? 28 : 10), 0xfff0); // about to run over
                t.IsTrue(pad.read(report, sizeof report, gyro, accel, seconds) && seconds == 0.0f, "the first has no time");
                t.IsTrue(near(gyro[0], 54.0f) && near(gyro[1], -54.0f) && near(gyro[2], 54.0f), "degrees a second");
                t.IsTrue(near(accel[0], 0.0f) && near(accel[1], 1.0f) && near(accel[2], 0.0f), "g");
                // 4 ms later: 12000 thirds of a microsecond, or 750 times 16/3.
                const int later = 0xfff0 + (dualSense ? 12000 : 750);
                put(report + (dualSense ? 28 : 10), later);
                if (dualSense)
                    report[30] = 1;
                t.IsTrue(pad.read(report, sizeof report, gyro, accel, seconds) && std::fabs(seconds - 0.004f) < 1.0e-6f, "its clock");
                report[0] = 0x31;
                t.IsFalse(pad.read(report, sizeof report, gyro, accel, seconds), "another report");
                calibration[7] = calibration[8] = 0;
                t.IsTrue(pad.setPad(0x054cu, 0x0ce6u) && !pad.calibrate(calibration, 10), "too short");
            }
            Ps2MotionReport other;
            t.IsFalse(other.setPad(0x045eu, 0x0ce6u) || other.setPad(0x054cu, 0x0268u), "other pads");
        });

        tc.Run("scePadRead uses override state", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            ps2_stubs::scePadInit(rdram.data(), &ctx, nullptr);
            openPadPort(ctx, rdram);

            const uint16_t buttons = static_cast<uint16_t>(0xFFFFu & ~kPadBtnCross & ~kPadBtnStart);
            ps2_stubs::setPadOverrideState(buttons, 0x00, 0xFF, 0x10, 0xEE);

            runPadRead(ctx, rdram);

            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadRead should return 1");
            t.Equals(readButtons(rdram), buttons, "button bitmask should match override state");
            const uint8_t *data = rdram.data() + kPadDataAddr;
            t.Equals(data[4], static_cast<uint8_t>(0x10), "rx should match override");
            t.Equals(data[5], static_cast<uint8_t>(0xEE), "ry should match override");
            t.Equals(data[6], static_cast<uint8_t>(0x00), "lx should match override");
            t.Equals(data[7], static_cast<uint8_t>(0xFF), "ly should match override");

            ps2_stubs::clearPadOverrideState();
            closePadPort(ctx, rdram);
        });

        tc.Run("scePadRead button bits are active-low", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            ps2_stubs::scePadInit(rdram.data(), &ctx, nullptr);
            openPadPort(ctx, rdram);

            struct ButtonCase
            {
                uint16_t mask;
                const char *name;
            };

            const ButtonCase cases[] = {
                {kPadBtnSelect, "select"},
                {kPadBtnL3, "l3"},
                {kPadBtnR3, "r3"},
                {kPadBtnStart, "start"},
                {kPadBtnUp, "up"},
                {kPadBtnRight, "right"},
                {kPadBtnDown, "down"},
                {kPadBtnLeft, "left"},
                {kPadBtnL2, "l2"},
                {kPadBtnR2, "r2"},
                {kPadBtnL1, "l1"},
                {kPadBtnR1, "r1"},
                {kPadBtnTriangle, "triangle"},
                {kPadBtnCircle, "circle"},
                {kPadBtnCross, "cross"},
                {kPadBtnSquare, "square"}};

            for (const auto &entry : cases)
            {
                const uint16_t buttons = static_cast<uint16_t>(0xFFFFu & ~entry.mask);
                ps2_stubs::setPadOverrideState(buttons, 0x80, 0x80, 0x80, 0x80);
                runPadRead(ctx, rdram);

                t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadRead should succeed for opened ports");
                const uint16_t mask = readButtons(rdram);
                t.IsTrue((mask & entry.mask) == 0, std::string("button should be active-low: ").append(entry.name));
            }

            ps2_stubs::clearPadOverrideState();
            closePadPort(ctx, rdram);
        });

        tc.Run("scePadGetButtonMask returns all buttons", [](TestCase &t)
               {
            R5900Context ctx;
            ps2_stubs::scePadGetButtonMask(nullptr, &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(0xFFFF), "button mask should be 0xFFFF");
        });

        tc.Run("basic pad init/port/state functions return expected values", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            ps2_stubs::scePadInit(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadInit should succeed");

            ps2_stubs::scePadInit2(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadInit2 should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadGetState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(0), "closed port should report DISCONNECTED");

            openPadPort(ctx, rdram);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadPortOpen should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadGetState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(6), "scePadGetState should return STABLE");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadGetReqState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(0), "scePadGetReqState should return completed");

            ps2_stubs::scePadGetPortMax(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(2), "scePadGetPortMax should be 2");

            setRegU32(ctx, 4, 0u);
            ps2_stubs::scePadGetSlotMax(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadGetSlotMax should be 1");

            ps2_stubs::scePadGetModVersion(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(0x0200), "scePadGetModVersion should be 0x0200");

            closePadPort(ctx, rdram);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadPortClose should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadGetState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(0), "closed port should return DISCONNECTED after close");
        });

        tc.Run("pad command state reports EXECCMD once before returning STABLE", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            ps2_stubs::scePadInit(rdram.data(), &ctx, nullptr);
            openPadPort(ctx, rdram);

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 1u);
            setRegU32(ctx, 7, 3u);
            ps2_stubs::scePadSetMainMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetMainMode should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadGetState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(5), "first state after mode command should be EXECCMD");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadGetState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(6), "second state after mode command should return STABLE");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadEnterPressMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadEnterPressMode should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadGetState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(5), "first state after press-mode command should be EXECCMD");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadGetState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(6), "second state after press-mode command should return STABLE");

            closePadPort(ctx, rdram);
        });

        tc.Run("pad info and mode helpers return consistent values", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            ps2_stubs::scePadInit(rdram.data(), &ctx, nullptr);
            openPadPort(ctx, rdram);

            setRegU32(ctx, 6, static_cast<uint32_t>(-1));
            ps2_stubs::scePadInfoAct(rdram.data(), &ctx, nullptr);
            t.IsTrue(static_cast<uint32_t>(getRegU32(&ctx, 2)) >= 1u, "scePadInfoAct should report at least one actuator descriptor");

            ps2_stubs::scePadInfoComb(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(0), "scePadInfoComb should return 0");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 1);
            setRegU32(ctx, 7, 0);
            ps2_stubs::scePadInfoMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(4), "scePadInfoMode CURID should return digital at open");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 4);
            setRegU32(ctx, 7, static_cast<uint32_t>(-1));
            ps2_stubs::scePadInfoMode(rdram.data(), &ctx, nullptr);
            t.IsTrue(static_cast<uint32_t>(getRegU32(&ctx, 2)) >= 1u, "scePadInfoMode table count should be non-zero");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadInfoPressMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadInfoPressMode should report pressure support");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 0u);
            setRegU32(ctx, 7, 3u);
            ps2_stubs::scePadSetMainMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetMainMode should accept digital mode");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 1u);
            setRegU32(ctx, 7, 0u);
            ps2_stubs::scePadInfoMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(4), "CURID should switch to digital mode");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 1u);
            setRegU32(ctx, 7, 3u);
            ps2_stubs::scePadSetMainMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetMainMode should accept analog mode");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 4);
            setRegU32(ctx, 7, 0u);
            ps2_stubs::scePadInfoMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(7), "mode table entry should return DualShock in analog mode");

            closePadPort(ctx, rdram);
        });

        tc.Run("pads open in digital mode and switch to analog on scePadSetMainMode", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            ps2_stubs::scePadInit(rdram.data(), &ctx, nullptr);
            openPadPort(ctx, rdram);

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadGetState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(6), "freshly opened port should report STABLE");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 1);
            setRegU32(ctx, 7, 0);
            ps2_stubs::scePadInfoMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(4), "scePadInfoMode CURID should return digital at open");

            runPadRead(ctx, rdram);
            const uint8_t *data = rdram.data() + kPadDataAddr;
            t.Equals(data[1], static_cast<uint8_t>(0x41), "mode byte should be 0x41 (digital) at open");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 1);
            setRegU32(ctx, 7, 3);
            ps2_stubs::scePadSetMainMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetMainMode should succeed switching to analog");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 1);
            setRegU32(ctx, 7, 0);
            ps2_stubs::scePadInfoMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(7), "scePadInfoMode CURID should return analog after SetMainMode");

            // scePadSetMainMode queues a one-shot EXECCMD transient state; pump scePadGetState
            // once so the port settles back to STABLE before reading, mirroring the existing
            // "pad command state reports EXECCMD once before returning STABLE" test.
            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadGetState(rdram.data(), &ctx, nullptr);

            runPadRead(ctx, rdram);
            t.Equals(data[1], static_cast<uint8_t>(0x73), "mode byte should be 0x73 (analog) after SetMainMode");

            closePadPort(ctx, rdram);
        });

        tc.Run("pad setters return success", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            ps2_stubs::scePadInit(rdram.data(), &ctx, nullptr);
            openPadPort(ctx, rdram);

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadSetActAlign(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetActAlign should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadSetActDirect(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetActDirect should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 0xFFFFu);
            ps2_stubs::scePadSetButtonInfo(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetButtonInfo should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 1u);
            setRegU32(ctx, 7, 3u);
            ps2_stubs::scePadSetMainMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetMainMode should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadSetReqState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetReqState should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadSetVrefParam(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetVrefParam should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadSetWarningLevel(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(0), "scePadSetWarningLevel should return 0");

            ps2_stubs::scePadEnd(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadEnd should succeed");

            openPadPort(ctx, rdram);
            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadEnterPressMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadEnterPressMode should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadExitPressMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadExitPressMode should succeed");

            closePadPort(ctx, rdram);
        });

        tc.Run("scePadRead fills pressure bytes and honors button info mask", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            ps2_stubs::scePadInit(rdram.data(), &ctx, nullptr);
            openPadPort(ctx, rdram);

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 0xFFFFu);
            ps2_stubs::scePadSetButtonInfo(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetButtonInfo should accept all buttons");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadEnterPressMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadEnterPressMode should enable pressure data");

            const uint16_t pressedButtons = static_cast<uint16_t>(0xFFFFu &
                                                                   ~kPadBtnLeft &
                                                                   ~kPadBtnUp &
                                                                   ~kPadBtnTriangle &
                                                                   ~kPadBtnCross &
                                                                   ~kPadBtnL1 &
                                                                   ~kPadBtnR2);
            ps2_stubs::setPadOverrideState(pressedButtons, 0x80, 0x80, 0x80, 0x80);
            runPadRead(ctx, rdram);

            const uint8_t *data = rdram.data() + kPadDataAddr;
            t.Equals(data[8], static_cast<uint8_t>(0x00), "right pressure should be clear when not pressed");
            t.Equals(data[9], static_cast<uint8_t>(0xFF), "left pressure should be populated when pressed");
            t.Equals(data[10], static_cast<uint8_t>(0xFF), "up pressure should be populated when pressed");
            t.Equals(data[11], static_cast<uint8_t>(0x00), "down pressure should be clear when not pressed");
            t.Equals(data[12], static_cast<uint8_t>(0xFF), "triangle pressure should be populated when pressed");
            t.Equals(data[13], static_cast<uint8_t>(0x00), "circle pressure should be clear when not pressed");
            t.Equals(data[14], static_cast<uint8_t>(0xFF), "cross pressure should be populated when pressed");
            t.Equals(data[15], static_cast<uint8_t>(0x00), "square pressure should be clear when not pressed");
            t.Equals(data[16], static_cast<uint8_t>(0xFF), "L1 pressure should be populated when pressed");
            t.Equals(data[17], static_cast<uint8_t>(0x00), "L2 pressure should be clear when not pressed");
            t.Equals(data[18], static_cast<uint8_t>(0x00), "R1 pressure should be clear when not pressed");
            t.Equals(data[19], static_cast<uint8_t>(0xFF), "R2 pressure should be populated when pressed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, static_cast<uint32_t>(kPadBtnL1 | kPadBtnR2));
            ps2_stubs::scePadSetButtonInfo(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetButtonInfo should narrow the enabled pressure mask");

            runPadRead(ctx, rdram);

            t.Equals(data[9], static_cast<uint8_t>(0x00), "masked-out direction pressure should clear");
            t.Equals(data[10], static_cast<uint8_t>(0x00), "masked-out direction pressure should clear");
            t.Equals(data[12], static_cast<uint8_t>(0x00), "masked-out face-button pressure should clear");
            t.Equals(data[14], static_cast<uint8_t>(0x00), "masked-out face-button pressure should clear");
            t.Equals(data[16], static_cast<uint8_t>(0xFF), "enabled L1 pressure should remain populated");
            t.Equals(data[19], static_cast<uint8_t>(0xFF), "enabled R2 pressure should remain populated");

            ps2_stubs::clearPadOverrideState();
            closePadPort(ctx, rdram);
        });

        tc.Run("pad string helpers map state codes", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            setRegU32(ctx, 4, 1);
            setRegU32(ctx, 5, kPadDataAddr);
            ps2_stubs::scePadStateIntToStr(rdram.data(), &ctx, nullptr);
            t.IsTrue(std::string(reinterpret_cast<const char *>(rdram.data() + kPadDataAddr)).find("FINDPAD") != std::string::npos,
                     "state 1 should map to FINDPAD");

            setRegU32(ctx, 4, 0);
            setRegU32(ctx, 5, kPadDataAddr + 64);
            ps2_stubs::scePadStateIntToStr(rdram.data(), &ctx, nullptr);
            t.IsTrue(std::string(reinterpret_cast<const char *>(rdram.data() + kPadDataAddr + 64)).find("DISCONNECTED") != std::string::npos,
                     "state 0 should map to DISCONNECTED");

            setRegU32(ctx, 4, 1);
            setRegU32(ctx, 5, kPadDataAddr + 128);
            ps2_stubs::scePadReqIntToStr(rdram.data(), &ctx, nullptr);
            t.IsTrue(std::string(reinterpret_cast<const char *>(rdram.data() + kPadDataAddr + 128)).find("BUSY") != std::string::npos,
                     "req state 1 should map to BUSY");
        });
        tc.Run("scePadGetFrameCount increments", [](TestCase &t)
               {
            R5900Context ctx;
            ps2_stubs::scePadGetFrameCount(nullptr, &ctx, nullptr);
            const uint32_t first = getRegU32(&ctx, 2);
            ps2_stubs::scePadGetFrameCount(nullptr, &ctx, nullptr);
            const uint32_t second = getRegU32(&ctx, 2);
            t.Equals(second, first + 1, "frame count should increment");
        });

        tc.Run("scePadStateIntToStr and scePadReqIntToStr write strings", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            setRegU32(ctx, 4, 6);
            setRegU32(ctx, 5, kPadDataAddr);
            ps2_stubs::scePadStateIntToStr(rdram.data(), &ctx, nullptr);
            const char *stateStr = reinterpret_cast<const char *>(rdram.data() + kPadDataAddr);
            t.IsTrue(std::string(stateStr).find("STABLE") != std::string::npos, "state string should include STABLE");

            setRegU32(ctx, 4, 0);
            setRegU32(ctx, 5, kPadDataAddr + 64);
            ps2_stubs::scePadReqIntToStr(rdram.data(), &ctx, nullptr);
            const char *reqStr = reinterpret_cast<const char *>(rdram.data() + kPadDataAddr + 64);
            t.IsTrue(std::string(reqStr).find("COMPLETE") != std::string::npos, "req string should include COMPLETE");
        });
    });
}
