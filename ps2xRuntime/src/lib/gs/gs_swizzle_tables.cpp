#include "runtime/gs/gs_swizzle_tables.h"

#include "runtime/gs/ps2_gs_memory.h"

#include <cstring>

namespace gsswizzle
{
    // Builds the swizzle tables by reading a page of memory whose pixel
    // units hold their own index, so they match GSMem exactly.
    std::vector<uint32_t> buildSwizzleTables()
    {
        GSMem::EnsureLookupTables(); // the probes below read GSMem's tables
        std::vector<uint32_t> tables(kSwizzleEntries, 0u);
        std::vector<uint8_t> memory(GSMem::MEMORY_SIZE, 0u);
        using Reader = uint32_t (*)(uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t);
        struct Probe
        {
            Reader read;
            uint32_t unitBits;
        };
        const Probe probes[8] = {{GSMem::ReadCT32, 32u}, {GSMem::ReadZ32, 32u}, {GSMem::ReadCT16, 16u},
                                 {GSMem::ReadCT16S, 16u}, {GSMem::ReadZ16, 16u}, {GSMem::ReadZ16S, 16u},
                                 {GSMem::ReadP8, 8u}, {GSMem::ReadP4, 4u}};
        for (uint32_t cls = 0; cls < 8u; ++cls)
        {
            const SwizzleClass &shape = kSwizzleClasses[cls];
            const uint32_t units = shape.width * shape.height;
            const uint32_t bw = shape.width / 64u;
            // Each pass stores `unitBits` bits of every unit's index.
            const uint32_t bitsNeeded = 32u - static_cast<uint32_t>(__builtin_clz(units - 1u));
            for (uint32_t shift = 0; shift < bitsNeeded; shift += probes[cls].unitBits)
            {
                for (uint32_t unit = 0; unit < units; ++unit)
                {
                    const uint32_t part = (unit >> shift) & ((probes[cls].unitBits == 32u) ? 0xFFFFFFFFu : ((1u << probes[cls].unitBits) - 1u));
                    const uint32_t bit = unit * probes[cls].unitBits;
                    if (probes[cls].unitBits == 32u)
                        std::memcpy(&memory[bit / 8u], &part, 4u);
                    else if (probes[cls].unitBits == 16u)
                    {
                        const uint16_t v = static_cast<uint16_t>(part);
                        std::memcpy(&memory[bit / 8u], &v, 2u);
                    }
                    else if (probes[cls].unitBits == 8u)
                        memory[bit / 8u] = static_cast<uint8_t>(part);
                    else
                        memory[bit / 8u] = static_cast<uint8_t>((memory[bit / 8u] & ~(0xFu << (bit % 8u))) |
                                                                (part << (bit % 8u)));
                }
                for (uint32_t y = 0; y < shape.height; ++y)
                    for (uint32_t x = 0; x < shape.width; ++x)
                    {
                        const uint32_t value = probes[cls].read(memory.data(), 0u, bw, x, y);
                        tables[shape.offset + y * shape.width + x] |= value << shift;
                    }
            }
        }
        return tables;
    }
}
