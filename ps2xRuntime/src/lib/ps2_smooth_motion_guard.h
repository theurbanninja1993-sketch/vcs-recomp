#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

// How to show `wanted` pictures a second (0: as many as the display refreshes).
struct SmoothMotionPlan
{
    int rate = 0;          // pictures a second
    int refreshesEach = 1; // each stays up for as many
    bool cap = false;      // the window itself runs at `rate`

    static SmoothMotionPlan make(int refresh, int wanted, bool vsync)
    {
        SmoothMotionPlan plan;
        const int display = std::max(60, refresh);
        plan.rate = wanted > 60 && (wanted < display || refresh <= 0) ? wanted : display;
        if (plan.rate == display)
            return plan;
        const double each = static_cast<double>(display) / plan.rate;
        if (vsync && refresh > 0 && std::fabs(each - std::round(each)) < 0.03)
            plan.refreshesEach = static_cast<int>(std::lround(each));
        else // even only on a display that refreshes with the window
            plan.cap = true;
        return plan;
    }

    // How many pictures between two of the game's (60 or 30 a second) such a
    // rate can show, at most three; none if the game's own are as many. One less
    // is used while the display is in step with the game. 30 on a 60 Hz display:
    // the one half way always does, a refresh is as long as its distance.
    static unsigned between(int rate, bool game60)
    {
        const int own = game60 ? 60 : 30;
        if (!game60 && rate >= 55 && rate <= 65)
            return 1u;
        return rate < own + 5 ? 0u : std::min(static_cast<unsigned>(rate + own - 5) / static_cast<unsigned>(own), 3u);
    }
};

// Smooth motion on a PC that cannot keep up: the game's own pictures come
// first. When they fall behind for some seconds, fewer are drawn in between;
// when that does not help (a scene the game itself draws slowly), all are drawn
// again. Looks at whole seconds only.
class SmoothMotionGuard
{
public:
    // now: seconds. vblanks, pictures: counts of the game's, always rising.
    // expected: pictures a VBlank. Returns how many of `wanted` to draw.
    unsigned update(double now, uint64_t vblanks, uint64_t pictures, double expected, unsigned wanted)
    {
        if (wanted != m_wanted || now - m_last > 0.5 || now < m_last || vblanks < m_vblanks || pictures < m_pictures)
        {
            if (wanted != m_wanted)
                *this = {};
            m_wanted = wanted;
            m_slow = 0u;
            start(now, vblanks, pictures);
        }
        m_last = now;
        if (now - m_start >= 1.0 && vblanks - m_vblanks >= 30u)
        {
            second(now, static_cast<double>(pictures - m_pictures) / (static_cast<double>(vblanks - m_vblanks) * expected));
            start(now, vblanks, pictures);
        }
        return wanted - std::min(m_fewer, wanted);
    }

private:
    void start(double now, uint64_t vblanks, uint64_t pictures)
    {
        m_start = now, m_vblanks = vblanks, m_pictures = pictures;
    }

    void second(double now, double pace)
    {
        // A load, a menu that stands still; or a scene at half the pace (a
        // cutscene), which is the game's own doing.
        if (pace < 0.2 || (m_trial == 0u && std::fabs(pace - 0.5) < 0.03))
        {
            m_slow = 0u;
            return;
        }
        const bool slow = pace < 0.95;
        if (m_trial != 0u)
        {
            if (--m_trial != 0u)
                return; // the second in which it changed
            if (!slow || pace > m_before + 0.03)
                m_holdUntil = now + m_hold;
            else if (m_fewer < m_wanted)
                ++m_fewer, m_trial = 2u;
            else // not even without any
                m_fewer = m_fewerBefore, m_quietUntil = now + 60.0;
            m_slow = 0u;
            return;
        }
        m_slow = slow ? m_slow + 1u : 0u;
        // Four seconds: loading a save alone is slow for two.
        if (m_slow >= 4u && m_fewer < m_wanted && now >= m_quietUntil)
        {
            if (m_restored >= 0.0)
                m_hold = now - m_restored < 30.0 ? std::min(m_hold * 2.0, 320.0) : 20.0;
            m_restored = -1.0;
            m_fewerBefore = m_fewer++;
            m_before = pace;
            m_trial = 2u;
            m_slow = 0u;
        }
        else if (!slow && m_fewer != 0u && now >= m_holdUntil)
        {
            --m_fewer;
            m_restored = now;
            m_holdUntil = now + m_hold;
        }
    }

    unsigned m_wanted = 0, m_fewer = 0, m_fewerBefore = 0, m_slow = 0, m_trial = 0;
    double m_start = 0.0, m_last = -1.0, m_before = 0.0;
    double m_hold = 20.0, m_holdUntil = 0.0, m_quietUntil = 0.0, m_restored = -1.0;
    uint64_t m_vblanks = 0, m_pictures = 0;
};
