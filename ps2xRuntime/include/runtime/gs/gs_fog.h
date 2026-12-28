#pragma once
// The stories games (LCS, VCS) fog their world linearly between the camera's fog
// distance and its far clip distance. A longer draw distance moves the far clip,
// so the haze thins out to nothing, and with it goes what it hid: far parts of
// the city that the level data leaves out. Every vertex brings its fog factor
// (255 at the fog distance, 0 at the far clip), so the renderers can move the end
// of the haze back without touching the game: factor * scale + bias.
#include <algorithm>
#include <atomic>
#include <cstdint>

// Set by the games' overrides once per frame; 1 and 0 leave the fog alone.
extern std::atomic<float> g_gsFogScale, g_gsFogBias;

inline float gsVertexFog(uint32_t fog)
{
    const float factor = static_cast<float>(fog) / 255.0f;
    const float scale = g_gsFogScale.load(std::memory_order_relaxed);
    if (scale == 1.0f)
        return factor;
    return std::clamp(factor * scale + g_gsFogBias.load(std::memory_order_relaxed), 0.0f, 1.0f);
}
