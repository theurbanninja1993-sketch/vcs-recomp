#pragma once

// The Vulkan GS renderer (settings: renderer=vulkan; docs/vulkan-renderer-plan.md
// step 2.5). A port of the OpenGL renderer's core: draws are batched by state
// and drawn into render targets; targets are loaded from and resolved to GS
// local memory (kept on the GPU) as the GL renderer decides it - by rows,
// dirty and stale, with aliasing between buffers; transfers and CLUT loads run
// as compute passes. First version: internal scale 1, and presentation reads
// local memory back and composes the picture on the CPU (the GL renderer's
// reference path), so the host window is unchanged. Texture replacement,
// upscaling, frame interpolation and the modern blur stay OpenGL features.

#include "runtime/gs/gs_backend.h"

#include <atomic>
#include <memory>
#include <string>

// True once the Vulkan renderer is drawing; g_gsVulkanInfo names its device.
extern std::atomic<bool> g_gsVulkanActive;
extern char g_gsVulkanInfo[160];

namespace gsvk
{
    // The Vulkan backend, or null (with the reason) where Vulkan cannot run
    // it - no driver, no suitable device - so the caller can fall back.
    std::unique_ptr<GSRasterBackend> makeBackend(std::string &error);
}
