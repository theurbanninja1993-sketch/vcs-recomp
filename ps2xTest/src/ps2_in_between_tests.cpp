// Pictures in between (ps2_vif1_inbetween.h): what is taken for the same object
// in the last picture, and where it is put.
#include "ps2_smooth_motion_guard.h"
#include "MiniTest.h"
#include "runtime/ps2_perf_overlay.h"
#include "../../ps2xRuntime/src/lib/ps2_vif1_inbetween.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace
{
    constexpr uint32_t kView = 0x418u, kObject = 0x1E0u, kBones = 0x2B50u;

    uint32_t vifCode(uint32_t op, uint32_t num, uint32_t immediate)
    {
        return (op << 24) | (num << 16) | immediate;
    }

    // An object's set-up program and, after it, its vertices.
    struct Mesh
    {
        std::vector<uint8_t> commands, vertices; // the two may lie apart
        explicit Mesh(uint8_t seed, uint32_t program)
        {
            const auto add = [this](uint32_t code)
            { commands.insert(commands.end(), reinterpret_cast<const uint8_t *>(&code), reinterpret_cast<const uint8_t *>(&code) + 4); };
            add(vifCode(0x14u, 0u, program / 8u));
            if (program == kBones) // the object that people have besides their bones
                add(vifCode(0x14u, 0u, kObject / 8u));
            add(vifCode(0x68u, 8u, 0u)); // UNPACK V3-32
            for (int i = 0; i < 96; ++i)
                vertices.push_back(static_cast<uint8_t>(seed + i));
        }
    };

    struct Scene
    {
        Vif1InBetween between;
        std::vector<uint8_t> data = std::vector<uint8_t>(16384);
        std::vector<Vif1InBetween::Patch> patches;
        std::array<std::vector<float>, Vif1InBetween::kMaxPictures> values;

        void begin(float x, float y, float fraction = 0.5f)
        {
            patches.clear();
            for (auto &v : values)
                v.clear();
            between.begin(1u, &fraction, 1.0);
            const float place[4] = {x, y, 10.0f, 1.0f};
            float view[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, -x, -y, -10.0f, 1};
            std::memcpy(&data[0x04 * 16], view, sizeof view);
            std::memcpy(&data[0x20 * 16], place, sizeof place);
            between.beforeProgram(kView, 0u, data.data(), {}, patches, values);
        }

        // A wheel `spin` radians round, its vertices counted from a point 0.4
        // units off the hub: where the picture in between has the hub.
        std::array<float, 2> wheel(const Mesh &mesh, float x, float z, float spin, bool &moved)
        {
            const float c = std::cos(spin), s = std::sin(spin), hub = 0.4f;
            const float matrix[16] = {c, 0, s, 0, 0, 1, 0, 0, -s, 0, c, 0, x - hub * c, 3.0f, z - hub * s, 1};
            std::memcpy(&data[0x100u * 16], matrix, sizeof matrix);
            const Vif1Stretch stream[] = {{mesh.commands.data(), static_cast<uint32_t>(mesh.commands.size())},
                                          {mesh.vertices.data(), static_cast<uint32_t>(mesh.vertices.size())}};
            const size_t before = patches.size();
            between.beforeProgram(kObject, 0x100u, data.data(), {mesh.commands.data(), stream, stream + 2}, patches, values);
            moved = patches.size() != before;
            if (!moved)
                return {};
            const float *m = &values[0][patches.back().first];
            return {m[12] + hub * m[0], m[14] + hub * m[2]};
        }

        // Where the picture in between has it; NaN: where the game has.
        float object(const Mesh &mesh, float x, float y, uint32_t program = kObject, bool turned = false)
        {
            const float c = turned ? -1.0f : 1.0f;
            const float matrix[16] = {c, 0, 0, 0, 0, c, 0, 0, 0, 0, 1, 0, x, y, 0, 1};
            const uint32_t one = 1u, top = 0x100u, at = program == kBones ? top + 1u : top;
            std::memcpy(&data[top * 16], &one, 4u);
            std::memcpy(&data[at * 16], matrix, sizeof matrix);
            const Vif1Stretch stream[] = {{mesh.commands.data(), static_cast<uint32_t>(mesh.commands.size())},
                                          {mesh.vertices.data(), static_cast<uint32_t>(mesh.vertices.size())}};
            const size_t before = patches.size();
            between.beforeProgram(program, top, data.data(), {mesh.commands.data(), stream, stream + 2}, patches, values);
            return patches.size() == before ? NAN : values[0][patches.back().first + 12u];
        }
    };
}

void register_ps2_in_between_tests()
{
    MiniTest::Case("PS2 pictures in between", [](TestCase &tc)
    {
        tc.Run("what moves is put part of the way, people too, with the vertices in another stretch", [](TestCase &t)
        {
            for (const uint32_t program : {kObject, kBones})
            {
                Scene scene;
                const Mesh mesh(1u, program);
                float at = NAN;
                for (int picture = 0; picture < 4; ++picture)
                {
                    scene.begin(0.0f, 0.0f);
                    at = scene.object(mesh, 5.0f + 0.8f * picture, 3.0f, program);
                    scene.between.finish();
                }
                t.IsTrue(std::fabs(at - (5.0f + 0.8f * 2.5f)) < 1e-3f, "the fourth picture's object should be between the third's place and its own");
            }
        });

        tc.Run("a wheel whose place is not its hub stays on its bike", [](TestCase &t)
        {
            Scene scene;
            const Mesh wheel(3u, kObject);
            float x = 5.0f, spin = 0.0f, worst = 0.0f;
            int missing = 0;
            for (int picture = 0; picture < 120; ++picture)
            {
                const float speed = std::min(0.8f, 0.01f * picture), before = x; // up to 48 m/s
                x += speed, spin += speed / 0.35f;
                scene.begin(0.0f, 0.0f);
                bool moved = false;
                const float bump = 0.01f * std::sin(0.7f * picture), last = 0.01f * std::sin(0.7f * (picture - 1));
                const auto hub = scene.wheel(wheel, x, 1.0f + bump, spin, moved);
                scene.between.finish();
                if (picture < 5)
                    continue;
                missing += moved ? 0 : 1;
                if (moved)
                    worst = std::max({worst, std::fabs(hub[0] - 0.5f * (x + before)), std::fabs(hub[1] - 1.0f - 0.5f * (bump + last))});
            }
            t.IsTrue(missing == 0, "the wheel should be found in every picture, at any speed");
            t.IsTrue(worst < 0.01f, "its hub should go straight on, and is off by up to " + std::to_string(worst));
        });

        tc.Run("a chosen number of pictures a second", [](TestCase &t)
        {
            const auto is = [](SmoothMotionPlan plan, int rate, int each, bool cap)
            { return plan.rate == rate && plan.refreshesEach == each && plan.cap == cap; };
            t.IsTrue(is(SmoothMotionPlan::make(180, 0, true), 180, 1, false), "as the display");
            t.IsTrue(is(SmoothMotionPlan::make(180, 90, true), 90, 2, false), "90 on 180 Hz: two refreshes each");
            t.IsTrue(is(SmoothMotionPlan::make(240, 120, true), 120, 2, false), "120 on 240 Hz: two refreshes each");
            t.IsTrue(is(SmoothMotionPlan::make(165, 82, true), 82, 2, false), "half of 165 Hz");
            t.IsTrue(is(SmoothMotionPlan::make(180, 120, true), 120, 1, true), "120 on 180 Hz: the window at 120");
            t.IsTrue(is(SmoothMotionPlan::make(180, 90, false), 90, 1, true), "without VSync: the window at 90");
            t.IsTrue(is(SmoothMotionPlan::make(144, 180, true), 144, 1, false), "more than the display shows");
            t.IsTrue(is(SmoothMotionPlan::make(0, 0, true), 60, 1, false), "a display that is not known");
            t.IsTrue(SmoothMotionPlan::between(60, true) == 0u && SmoothMotionPlan::between(0, false) == 0u, "nothing to add");
            t.IsTrue(SmoothMotionPlan::between(60, false) == 1u, "30 on 60 Hz: one");
            t.IsTrue(SmoothMotionPlan::between(120, true) == 2u && SmoothMotionPlan::between(144, true) == 3u &&
                         SmoothMotionPlan::between(180, true) == 3u && SmoothMotionPlan::between(240, false) == 3u, "as before above 60");
        });

        tc.Run("the performance display's lines by name", [](TestCase &t)
        {
            t.IsTrue(ps2PerfItemsFromNames(ps2PerfItemsToNames(kPerfDefault)) == kPerfDefault, "the same set back");
            t.IsTrue(ps2PerfItemsFromNames("game,nothing,graph") == (kPerfGame | kPerfGraph), "unknown names are passed over");
            t.IsTrue(ps2PerfItemsFromNames("") == 0u, "none");
        });

        tc.Run("another copy of a thing that stands still is not the same thing", [](TestCase &t)
        {
            Scene scene;
            const Mesh ledge(7u, kObject);
            for (int picture = 0; picture < 3; ++picture)
            {
                scene.begin(0.0f, 0.0f);
                scene.object(ledge, 5.0f, 3.0f);
                scene.between.finish();
            }
            scene.begin(0.1f, 0.0f);
            t.IsTrue(std::isnan(scene.object(ledge, 6.2f, 3.0f)), "a copy a little further should stay in its place");
            scene.between.finish();
            scene.begin(0.2f, 0.0f);
            t.IsTrue(std::isnan(scene.object(ledge, 6.2f, 3.0f)), "and stand still in the next picture");
            t.IsTrue(std::isnan(scene.object(ledge, 6.25f, 3.0f, kObject, true)), "a copy turned round should stay in its place");
            scene.between.finish();
        });

        tc.Run("places counted from another point are no cut", [](TestCase &t)
        {
            Scene scene;
            const Mesh car(9u, kObject);
            for (int picture = 0; picture < 3; ++picture)
            {
                scene.begin(0.4f * picture, 0.0f);
                scene.object(car, 5.0f + 0.4f * picture, 3.0f);
                scene.between.finish();
            }
            scene.begin(0.4f * 3 - 50.0f, -86.6f);
            const float at = scene.object(car, 5.0f + 0.4f * 3 - 50.0f, 3.0f - 86.6f);
            t.IsTrue(std::fabs(at - (5.0f + 0.4f * 2.5f - 50.0f)) < 1e-2f, "the car should go on as before");
            t.IsTrue(scene.between.finish(), "and the camera");
            scene.begin(0.4f * 4 - 45.0f, -86.6f);
            t.IsFalse(scene.between.finish(), "a camera somewhere else nearby is a cut");
        });

        tc.Run("a corner that leaves the GS's range takes its triangles with it", [](TestCase &t)
        {
            // A strip of six corners (ST, XYZF2); the third is past the left edge.
            std::vector<uint32_t> words = {6u | 1u << 15, 2u << 28, 0x42u, 0u};
            for (uint32_t i = 0; i < 6u; ++i)
            {
                const float q = 0.5f;
                uint32_t bits;
                std::memcpy(&bits, &q, 4u);
                words.insert(words.end(), {0u, 0u, bits, 0u, i == 2u ? 0xFFFFFFF0u : 0x8000u, 0x8000u, 0u, 0u});
            }
            const auto drawn = [&](uint32_t i) { return (words[4u + i * 8u + 7u] & 0x8000u) == 0u; };
            uint8_t *packet = reinterpret_cast<uint8_t *>(words.data());
            const uint32_t size = static_cast<uint32_t>(words.size() * 4u);
            t.Equals(Vif1InBetween::dropBroken(packet, size), 3u, "the three triangles it is a corner of");
            t.IsTrue(drawn(1u) && !drawn(2u) && !drawn(3u) && !drawn(4u) && drawn(5u), "and no others");
            const float behind = -0.5f;
            std::memcpy(&words[4u + 5u * 8u + 2u], &behind, 4u);
            t.Equals(Vif1InBetween::dropBroken(packet, size), 1u, "one behind the camera too");
        });

        tc.Run("smooth motion gives way to the game's own pictures", [](TestCase &t)
        {
            // pace(drawn) is what the game manages with that many in between.
            const auto play = [](SmoothMotionGuard &guard, double &now, double seconds, auto pace)
            {
                static thread_local double vblanks, pictures;
                if (now == 0.0)
                    vblanks = pictures = 0.0;
                unsigned drawn = 2u;
                for (const double end = now + seconds; now < end; now += 1.0 / 180.0)
                {
                    drawn = guard.update(now, static_cast<uint64_t>(vblanks), static_cast<uint64_t>(pictures), 1.0, 2u);
                    vblanks += 1.0 / 3.0, pictures += pace(drawn) / 3.0;
                }
                return drawn;
            };
            SmoothMotionGuard fast, slow, scene, half;
            double now = 0.0;
            t.Equals(play(fast, now, 30.0, [](unsigned) { return 1.0; }), 2u, "a fast PC draws all");
            now = 0.0;
            t.Equals(play(slow, now, 12.0, [](unsigned drawn) { return drawn == 2u ? 0.8 : 1.0; }), 1u, "a slow one draws fewer");
            t.Equals(play(slow, now, 60.0, [](unsigned) { return 1.0; }), 2u, "and all again when it can");
            now = 0.0;
            t.Equals(play(scene, now, 20.0, [](unsigned) { return 0.7; }), 2u, "all when fewer does not help");
            now = 0.0;
            t.Equals(play(half, now, 5.0, [](unsigned) { return 0.5; }), 2u, "a cutscene at half the pace is left alone");
        });

        tc.Run("one picture for each time the display shows something else", [](TestCase &t)
        {
            float f[Vif1InBetween::kMaxPictures] = {};
            t.Equals(Vif1InBetween::times(1.0, -7.0, 1.0 / 3.0, 3u, f), 2u, "180 Hz in step with the game: two");
            t.IsTrue(std::fabs(f[0] - 1.0f / 3.0f) < 1e-4f && std::fabs(f[1] - 2.0f / 3.0f) < 1e-4f, "a third and two thirds of the way");
            t.Equals(Vif1InBetween::times(1.0, 0.1, 1.0 / 3.0, 3u, f), 3u, "180 Hz out of step: three");
            t.IsTrue(std::fabs(f[0] - 0.1f) < 1e-4f, "the first where the display is");
            t.Equals(Vif1InBetween::times(1.0, 0.2, 60.0 / 144.0, 3u, f), 2u, "144 Hz: two or three");
            t.Equals(Vif1InBetween::times(2.0, 0.0, 1.0 / 3.0, 3u, f), 2u, "30 pictures a second at 180 Hz: five times, three pictures at most, so two");
            t.IsTrue(std::fabs(f[0] - 1.0f / 3.0f) < 1e-4f && std::fabs(f[1] - 2.0f / 3.0f) < 1e-4f, "each for two refreshes");
            t.Equals(Vif1InBetween::times(1.0, 0.1, 0.25, 3u, f), 3u, "240 Hz out of step: four times, three at most");
            t.IsTrue(std::fabs(f[0] - 0.25f) < 1e-4f && std::fabs(f[2] - 0.75f) < 1e-4f, "evenly apart");
            t.Equals(Vif1InBetween::times(1.0, 0.0, 0.0, 1u, f), 1u, "unknown refresh: evenly apart");
            t.Equals(Vif1InBetween::times(2.0, -6.01, 1.0, 2u, f), 1u, "30 pictures a second at 60 Hz, in step: one");
            t.IsTrue(std::fabs(f[0] - 0.5f) < 0.01f, "half of the way");
            t.IsTrue(Vif1InBetween::times(2.0, 0.5, 1.0, 1u, f) == 1u && std::fabs(f[0] - 0.5f) < 1e-4f, "out of step: the same");
        });
    });
}
