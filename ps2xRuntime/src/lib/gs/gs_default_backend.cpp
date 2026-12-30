// Which renderer the GS starts with. In a file of its own, so that tests of the
// GS frontend can link without the GPU renderers (ps2xTest/gs_cache).
#include "runtime/gs/gs_backend.h"
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/gs_gpu_backend.h"
#include "runtime/gs/gs_threaded_backend.h"
#include "runtime/gs/vk/vk_backend.h"
#include "runtime/ps2_host_settings.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

// The CPU rasterizer runs on its own thread unless PS2X_GS_SYNC is set.
std::unique_ptr<GSRasterBackend> gsMakeDefaultBackend()
{
    // PS2X_GS_SYNC=1: the single-threaded CPU rasterizer (debug / replay tools).
    if (std::getenv("PS2X_GS_SYNC"))
        return std::make_unique<GSCpuBackend>();
    // The GPU renderer is the default. It is the only renderer with texture
    // replacement (button prompts, texture packs) and the internal-resolution
    // upscale, and it keeps the main thread nearly idle; the CPU rasterizer
    // has neither and burns a core. Losing it silently looks like a broken
    // port, so make it explicit and opt out with PS2X_GS_GPU=0.
    // PS2X_GS_GPU=1 still forces the GPU renderer. If the GL 4.5 context
    // cannot be created, GSGpuBackend falls back to its own CPU path.
    // The player picks it in F2 > Display > Renderer (settings key
    // "renderer", applied at start); PS2X_GS_GPU=0/1 overrides that for
    // test runs.
    const char *gpuEnv = std::getenv("PS2X_GS_GPU");
    PS2HostSettings::Renderer choice = ps2HostSettingsRendererChoice();
    if (const char *env = std::getenv("PS2X_GS_RENDERER"); env != nullptr && *env != '\0')
    {
        const std::string name = env;
        choice = name == "vulkan" ? PS2HostSettings::Renderer::Vulkan
                 : name == "cpu"  ? PS2HostSettings::Renderer::Cpu
                                  : PS2HostSettings::Renderer::OpenGL;
    }
    bool useCpu = choice == PS2HostSettings::Renderer::Cpu;
    if (gpuEnv != nullptr && *gpuEnv != '\0')
        useCpu = std::string(gpuEnv) == "0" || std::string(gpuEnv) == "off";
    if (!useCpu && choice == PS2HostSettings::Renderer::Vulkan)
    {
        // Experimental: where Vulkan cannot start, OpenGL takes over.
        std::string error;
        if (auto vulkan = gsvk::makeBackend(error))
        {
            // PS2X_VK_THREAD=0: on the caller's thread, as a test.
            const char *env = std::getenv("PS2X_VK_THREAD");
            if (env != nullptr && std::atoi(env) == 0)
                return vulkan;
            return std::make_unique<GSGpuBackend>(std::move(vulkan));
        }
        std::cerr << "[gs] Vulkan renderer unavailable (" << error << "): using OpenGL" << std::endl;
    }
    if (!useCpu)
        return std::make_unique<GSGpuBackend>();
    std::cerr << "[gs] CPU rasterizer (" << (gpuEnv != nullptr && *gpuEnv != '\0' ? "PS2X_GS_GPU=0" : "renderer=cpu")
              << "): texture replacement and the internal resolution setting are unavailable" << std::endl;
    // PS2X_GS_THREADS picks the number of banded rasterizer workers.
    // ~60% of hardware threads leaves room for the EE and VIF1/VU1 threads;
    // more workers oversubscribe and starve VU1 (20-thread i7: 12 best,
    // 16 much slower).
    uint32_t workers = std::clamp<uint32_t>(std::thread::hardware_concurrency() * 3u / 5u, 1u, 12u);
    if (const char *env = std::getenv("PS2X_GS_THREADS"))
        workers = std::clamp<uint32_t>(static_cast<uint32_t>(std::strtoul(env, nullptr, 10)), 1u, 32u);
    return std::make_unique<GSThreadedBackend>([]()
                                               { return std::make_unique<GSCpuBackend>(); },
                                               workers);
}
