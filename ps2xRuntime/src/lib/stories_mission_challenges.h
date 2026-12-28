#pragma once

// The hidden mission challenges of the two Stories games' achievement sets: "pass
// this mission in under two minutes", "without the truck catching fire", "on the
// first try". A condition in achievements.toml sees one moment of memory; these need
// what happened during a mission, so they are followed here and reported as a value
// (vcsAchievementValue and lcsAchievementValue in game_overrides.cpp).
//
// Only reads the guest's memory, and keeps no pointers into it, so it can be tested
// without a game, by any program that hands it 32 MB. The addresses are
// facts about the US versions and belong to those two games only.

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace stories
{
    enum class ChallengeKind
    {
        FirstTry,        // passed with no failure since a save was last loaded
        MinPlayerHealth, // the player's health never fell below `limit`
        MinCarHealth,    // a script vehicle's health never fell below `limit`
        TimeLimit,       // passed within `limit` ms of control
        ChaseLimit,      // passed within `limit` ms of a script variable reaching `from`, or before it
    };

    struct Challenge
    {
        const char *passKey;   // what the game records when the mission is passed
        const char *textTable; // the mission's text table, loaded as it starts
        ChallengeKind kind;
        uint32_t limit;
        uint32_t variable = 0; // script variable (offset): the vehicle's handle, or the chase's stage
        uint32_t from = 0;     // ChaseLimit: the stage at which the chase is on
        uint32_t gate = 0;     // script variable that must be 1 for the vehicle to count, 0 = always
    };

    struct ChallengeGame
    {
        uint32_t scriptSpace;  // pointer to the script variables
        uint32_t missionFlag;  // holds the offset of the "on a mission" variable
        uint32_t passKey;      // 8 characters
        uint32_t passCount;    // missions passed, saved with the game
        uint32_t text;         // pointer to the text object; the table's name is at +0x23
        uint32_t clock;        // the game's own milliseconds: stops in the menu, saved with the game
        uint32_t players, playerIndex;
        uint32_t health;       // float in the player's ped
        uint32_t controlsOff;  // u16, 0 while the player has control (0: not known, always counts)
        uint32_t vehiclePool;  // pointer to {objects, generations, count}
        uint32_t vehicleSize, vehicleHealth;
        std::array<Challenge, 4> challenges;
    };

    class ChallengeTracker
    {
    public:
        explicit ChallengeTracker(const ChallengeGame &game) : m_game(game) {}

        // Once per game frame. `cheating`: whatever is passed now does not count.
        void frame(const uint8_t *ram, bool cheating)
        {
            for (uint32_t &shown : m_shown)
                if (shown != 0u)
                    --shown;

            const uint32_t clock = word(ram, m_game.clock);
            const uint32_t passes = word(ram, m_game.passCount);
            // The clock is saved with the game, so loading one moves it: back, or
            // far ahead. Whatever was going on is gone, and the first try is anew.
            const bool loaded = !m_running || clock < m_clock || clock - m_clock > 5000u;
            const uint32_t elapsed = loaded ? 0u : clock - m_clock;
            m_clock = clock;
            if (loaded)
            {
                m_running = true;
                m_passes = passes;
                m_failed.fill(false);
                m_current = -1;
                m_ended = 0u;
                m_on = m_over = false;
                return;
            }

            const uint32_t space = word(ram, m_game.scriptSpace);
            const uint32_t flag = word(ram, m_game.missionFlag);
            const bool scripts = space >= 0x00100000u && space < kRam - 0x20000u;
            const bool on = scripts && flag != 0u && flag < 0x20000u && word(ram, space + flag) != 0u;
            const auto variable = [&](uint32_t offset) { return scripts ? word(ram, space + offset) : 0u; };

            // Passed? The count goes up as the name is written, with the mission
            // flag still set or just cleared.
            const bool passed = passes == m_passes + 1u;
            m_passes = passes;
            if (passed && m_current >= 0 && named(ram + m_game.passKey, m_game.challenges[m_current].passKey))
            {
                m_over = on; // the script clears its flag a little later: not another start
                finish(cheating);
                m_on = on;
                return;
            }

            if (m_ended != 0u && --m_ended == 0u)
            {
                fail();
                m_current = -1;
            }
            m_over = m_over && on;
            if (m_over)
                return;
            if (!on)
            {
                if (m_on && m_current >= 0)
                    m_ended = kGrace; // a failure, unless a pass follows at once
                m_on = false;
                return;
            }

            const int mission = running(ram);
            if (!m_on || mission != m_current)
            {
                // The flag rose again before the grace ran out: the last one failed.
                if (m_ended != 0u)
                    fail();
                m_ended = 0u;
                m_current = mission;
                m_time = m_chase = 0u;
                m_chasing = m_carSeen = m_cheated = false;
                m_lowest = 1.0e9f;
                m_stage = mission >= 0 ? variable(m_game.challenges[mission].variable) : 0u;
                if (mission >= 0)
                    std::fprintf(stderr, "[challenge] %s started%s\n", m_game.challenges[mission].passKey,
                                 m_failed[mission] ? " (not the first try)" : "");
            }
            m_on = true;
            if (m_current < 0)
                return;

            const Challenge &challenge = m_game.challenges[m_current];
            m_cheated = m_cheated || cheating;
            if (m_game.controlsOff == 0u || half(ram, m_game.controlsOff) == 0u)
                m_time += elapsed;
            if (challenge.kind == ChallengeKind::MinPlayerHealth)
            {
                const uint32_t ped = word(ram, m_game.players + uint32_t(ram[m_game.playerIndex]) * 0x190u);
                if (ped >= 0x00100000u && ped < kRam - 0x1000u)
                    m_lowest = std::min(m_lowest, real(ram, ped + m_game.health));
            }
            else if (challenge.kind == ChallengeKind::MinCarHealth)
            {
                // Counts once the vehicle has been seen in order: the variable can
                // still name the last attempt's wreck as the mission starts.
                const uint32_t car = challenge.gate == 0u || variable(challenge.gate) == 1u
                                         ? vehicle(ram, variable(challenge.variable))
                                         : 0u;
                if (car != 0u)
                {
                    const float health = real(ram, car + m_game.vehicleHealth);
                    m_carSeen = m_carSeen || health >= float(challenge.limit);
                    if (m_carSeen)
                        m_lowest = std::min(m_lowest, health);
                }
            }
            else if (challenge.kind == ChallengeKind::ChaseLimit)
            {
                // From the change, not the value: a retry starts with the last
                // attempt's stage still in the variable.
                const uint32_t stage = variable(challenge.variable);
                if (m_chasing)
                    m_chase += elapsed;
                else if (m_stage < challenge.from && stage >= challenge.from)
                    m_chasing = true;
                m_stage = stage;
            }
        }

        // 1 for a second after challenge `index` was met, else 0: a condition fires
        // on the change, and one refused for cheating does not come back later.
        uint32_t value(uint32_t index) const { return index < m_shown.size() && m_shown[index] != 0u ? 1u : 0u; }

    private:
        static constexpr uint32_t kRam = 0x02000000u;
        static constexpr uint32_t kGrace = 120u, kShown = 60u; // frames

        static uint32_t word(const uint8_t *ram, uint32_t at)
        {
            uint32_t v = 0u;
            if (at <= kRam - 4u)
                std::memcpy(&v, ram + at, 4);
            return v;
        }
        static uint16_t half(const uint8_t *ram, uint32_t at)
        {
            uint16_t v = 0u;
            std::memcpy(&v, ram + at, 2);
            return v;
        }
        static float real(const uint8_t *ram, uint32_t at)
        {
            float v = 0.0f;
            std::memcpy(&v, ram + at, 4);
            return v;
        }
        static bool named(const uint8_t *text, const char *name)
        {
            return std::strncmp(reinterpret_cast<const char *>(text), name, 8) == 0;
        }

        int running(const uint8_t *ram) const
        {
            const uint32_t text = word(ram, m_game.text);
            if (text < 0x00100000u || text >= kRam - 0x100u)
                return -1;
            for (size_t i = 0; i < m_game.challenges.size(); ++i)
                if (named(ram + text + 0x23u, m_game.challenges[i].textTable))
                    return int(i);
            return -1;
        }

        // A script's vehicle handle: slot << 8 | generation.
        uint32_t vehicle(const uint8_t *ram, uint32_t handle) const
        {
            const uint32_t pool = word(ram, m_game.vehiclePool);
            const uint32_t slot = handle >> 8;
            if (m_game.vehiclePool == 0u || handle == 0u || pool < 0x00100000u || pool >= kRam - 16u ||
                slot >= std::min(word(ram, pool + 8u), 0x400u))
                return 0u;
            const uint32_t objects = word(ram, pool), generations = word(ram, pool + 4u);
            if (generations < 0x00100000u || generations >= kRam - 0x400u || ram[generations + slot] != (handle & 0xFFu))
                return 0u;
            const uint32_t car = objects + slot * m_game.vehicleSize;
            return objects >= 0x00100000u && car < kRam - m_game.vehicleSize ? car : 0u;
        }

        void fail()
        {
            m_failed[m_current] = true;
            std::fprintf(stderr, "[challenge] %s failed\n", m_game.challenges[m_current].passKey);
        }

        void finish(bool cheating)
        {
            const Challenge &challenge = m_game.challenges[m_current];
            bool met = false;
            switch (challenge.kind)
            {
            case ChallengeKind::FirstTry:
                met = !m_failed[m_current];
                break;
            case ChallengeKind::MinPlayerHealth:
                met = m_lowest >= float(challenge.limit) && m_lowest < 1.0e9f;
                break;
            case ChallengeKind::MinCarHealth:
                met = m_carSeen && m_lowest >= float(challenge.limit);
                break;
            case ChallengeKind::TimeLimit:
                met = m_time < challenge.limit;
                break;
            case ChallengeKind::ChaseLimit:
                met = !m_chasing || m_chase < challenge.limit;
                break;
            }
            const bool counts = met && !m_cheated && !cheating;
            std::fprintf(stderr, "[challenge] %s passed: %s (%.1f s, chase %.1f s, lowest health %.0f%s)\n",
                         challenge.passKey, counts ? "met" : met ? "met, but with cheats" : "not met", m_time / 1000.0,
                         m_chase / 1000.0, m_lowest < 1.0e9f ? double(m_lowest) : -1.0,
                         m_failed[m_current] ? ", not the first try" : "");
            if (counts)
                m_shown[m_current] = kShown;
            m_current = -1;
            m_ended = 0u;
        }

        const ChallengeGame &m_game;
        bool m_running = false, m_on = false, m_over = false, m_cheated = false;
        uint32_t m_clock = 0u, m_passes = 0u, m_ended = 0u;
        int m_current = -1;
        uint32_t m_time = 0u, m_chase = 0u, m_stage = 0u;
        bool m_chasing = false, m_carSeen = false;
        float m_lowest = 1.0e9f;
        std::array<bool, 4> m_failed{};
        std::array<uint32_t, 4> m_shown{};
    };

    // Vice City Stories (US). Time limits are the owner's to settle after playing.
    inline constexpr ChallengeGame kVcsChallenges{
        0x0048741Cu, 0x004CD3D4u, 0x004CD1C0u, 0x004CD1C8u, 0x0048A2A0u, 0x004CD104u, 0x004E4910u, 0x004CD128u,
        0x4E4u, 0u, 0x00487A98u, 0x8C0u, 0x27Cu,
        {{
            // Phil's truck; a vehicle burns below 250. (The Pay 'n' Spray stop at the
            // end of the chase is part of the mission, whatever state it is in.)
            {"PHI_A01", "PHI_A1", ChallengeKind::MinCarHealth, 250u, 0x55FCu},
            {"LAN_B01", "LAN_B1", ChallengeKind::MinPlayerHealth, 50u},
            // The helicopter, while the mission shows its health bar (1000 to 250):
            // half of the bar. Its crash at the end is the mission's own.
            {"LAN_C05", "LAN_C5", ChallengeKind::MinCarHealth, 625u, 0x5424u, 0u, 0x5AE8u},
            {"DIA_C05", "DIA_C5", ChallengeKind::FirstTry, 0u},
        }}};

    // Liberty City Stories (US).
    inline constexpr ChallengeGame kLcsChallenges{
        0x003CF0F4u, 0x003D9C10u, 0x003D9F18u, 0x003D9E84u, 0x003D89B8u, 0x003D9B70u, 0x00408E40u, 0x003D9BC8u,
        0u, 0x00408CE2u, 0u, 0u, 0u,
        {{
            {"VIC6", "VIC6", ChallengeKind::TimeLimit, 180000u},
            {"JDT2", "JDT2", ChallengeKind::TimeLimit, 120000u},
            // Wayne reaches his bike as the stage goes from 2 to 4; the mission ends with him.
            {"MAR4", "MAR4", ChallengeKind::ChaseLimit, 60000u, 0x3DE0u, 4u},
            {"SALH5", "SALH5", ChallengeKind::FirstTry, 0u},
        }}};
}
