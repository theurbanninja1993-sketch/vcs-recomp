#pragma once
// Room for power-of-two sized pieces in one buffer (the texel pool of the GL
// renderer). Sizes and places are in units; a piece of order n is 2^n units
// and lies at a multiple of its size. Freed neighbours join again.
#include <cstdint>
#include <set>

namespace gsgpu
{
    class BuddyAllocator
    {
    public:
        static constexpr uint32_t kOrders = 21u;
        static constexpr uint32_t kNone = ~0u;

        [[nodiscard]] uint32_t units() const { return m_units; }
        [[nodiscard]] uint32_t used() const { return m_used; }

        void clear()
        {
            for (auto &list : m_free)
                list.clear();
            m_units = m_used = 0u;
        }

        // Makes the buffer 2^order units, all of them free at first; what is
        // in use stays where it is when it grows.
        void grow(uint32_t order)
        {
            if (order >= kOrders)
                return;
            if (m_units == 0u)
            {
                m_units = 1u << order;
                m_free[order].insert(0u);
                return;
            }
            while (m_units < (1u << order))
            {
                // The new half is the old one's neighbour: freed, it joins it.
                const uint32_t half = m_units;
                m_units *= 2u;
                m_used += half;
                release(half, orderOf(half));
            }
        }

        // The place of a free piece of that order, or kNone.
        uint32_t allocate(uint32_t order)
        {
            uint32_t from = order;
            while (from < kOrders && m_free[from].empty())
                ++from;
            if (from >= kOrders)
                return kNone;
            const uint32_t place = *m_free[from].begin();
            m_free[from].erase(m_free[from].begin());
            while (from > order)
            {
                --from;
                m_free[from].insert(place + (1u << from));
            }
            m_used += 1u << order;
            return place;
        }

        void release(uint32_t place, uint32_t order)
        {
            m_used -= 1u << order;
            while (order + 1u < kOrders && (2u << order) <= m_units)
            {
                const auto neighbour = m_free[order].find(place ^ (1u << order));
                if (neighbour == m_free[order].end())
                    break;
                m_free[order].erase(neighbour);
                place &= ~(1u << order);
                ++order;
            }
            m_free[order].insert(place);
        }

        // The smallest order that holds that many units.
        static uint32_t orderOf(uint32_t count)
        {
            uint32_t order = 0;
            while ((1u << order) < count)
                ++order;
            return order;
        }

    private:
        std::set<uint32_t> m_free[kOrders];
        uint32_t m_units = 0, m_used = 0;
    };
}
