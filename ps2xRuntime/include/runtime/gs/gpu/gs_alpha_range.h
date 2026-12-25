#pragma once
#include <cstdint>

namespace gsgpu
{
    // What the alpha test (ATST, AREF) says about every alpha in [low, high]:
    // 1 all pass, 0 none does, 2 it depends.
    inline int alphaTestRange(uint32_t atst, uint32_t aref, uint32_t low, uint32_t high)
    {
        switch (atst)
        {
        case 0u: return 0;
        case 1u: return 1;
        case 2u: return high < aref ? 1 : low >= aref ? 0 : 2;
        case 3u: return high <= aref ? 1 : low > aref ? 0 : 2;
        case 4u: return low == aref && high == aref ? 1 : (aref < low || aref > high) ? 0 : 2;
        case 5u: return low >= aref ? 1 : high < aref ? 0 : 2;
        case 6u: return low > aref ? 1 : high <= aref ? 0 : 2;
        default: return (aref < low || aref > high) ? 1 : low == high ? 0 : 2;
        }
    }
}
