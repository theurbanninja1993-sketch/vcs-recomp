#pragma once

// The GS swizzle tables the GPU renderers upload (OpenGL and Vulkan): for each
// page layout, the pixel index within a page of (x, y) at block 0. Built from
// GSMem's own read functions, so they match the CPU renderer exactly.

#include <cstdint>
#include <vector>

namespace gsswizzle
{
    // Swizzle tables uploaded to the GPU, one per page layout: pixel index
    // within a page for (x, y) at block 0 (base blocks add whole blocks).
    struct SwizzleClass
    {
        uint32_t width, height, offset;
    };
    constexpr SwizzleClass kSwizzleClasses[8] = {
        {64u, 32u, 0u},      // C32 (also C24, T8H, T4HL, T4HH)
        {64u, 32u, 2048u},   // Z32 (also Z24)
        {64u, 64u, 4096u},   // C16
        {64u, 64u, 8192u},   // C16S
        {64u, 64u, 12288u},  // Z16
        {64u, 64u, 16384u},  // Z16S
        {128u, 64u, 20480u}, // T8
        {128u, 128u, 28672u} // T4
    };
    constexpr uint32_t kSwizzleEntries = 28672u + 16384u;

    std::vector<uint32_t> buildSwizzleTables();
}
