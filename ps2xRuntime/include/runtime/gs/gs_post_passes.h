#pragma once
// The full-screen passes the stories games (LCS, VCS) end a frame with, told
// apart by what each draw does, so that the renderers can leave some out.
//
// The scene is drawn into the display buffer (FBP 140). Then:
//   glow  (VCS) a quarter-size copy is darkened and blurred back and forth
//         between two 256x256 buffers (TBP 13440 / 14464) and added to the
//         display. The same address also holds the 128x128 reflection map of
//         vehicles, which is an ordinary texture and stays.
//   grade a 512-wide copy of the picture (TBP 12288) times the time of day's
//         colour is added: display * (1 + colour).
//   soften the same copy is blended over the display by a fixed amount.
//   trail the front buffer (TBP 0: the picture before this one) is blended
//         over the display by a fixed amount. This is the motion blur.
#include "runtime/gs/gs_types.h"

#include <atomic>
#include <cstdint>

enum class GsPostPass : uint8_t
{
    None,
    Glow,
    Grade,
    Soften,
    Trail,
};

// Set by the games' overrides; nothing is matched otherwise.
extern std::atomic<bool> g_gsStoriesPostPasses;
// Settings > Display. Bits of 1 << GsPostPass: passes to leave out.
extern std::atomic<uint32_t> g_gsSkipPostPasses;

inline GsPostPass gsStoriesPostPass(const GSDrawState &state)
{
    const GSContext &c = state.context;
    if (!state.prim.abe)
        return GsPostPass::None;
    const bool copy256 = c.tex0.tw == 8u && c.tex0.th == 8u && c.tex0.psm == 0u &&
                         (c.tex0.tbp0 == 13440u || c.tex0.tbp0 == 14464u);
    // Every pass of the back and forth names one of the two buffers in TEX0,
    // textured or not, and so does the one that adds the result.
    if (copy256 && (c.frame.fbp == 140u || c.frame.fbp == 420u || c.frame.fbp == 452u))
        return GsPostPass::Glow;
    if (!state.prim.tme || c.frame.fbp != 140u)
        return GsPostPass::None;
    constexpr uint32_t kBlendTowards = 0x64u; // (Cs - Cd) * FIX + Cd
    constexpr uint32_t kAdd = 0x68u;          // Cs * FIX + Cd
    const uint32_t blend = static_cast<uint32_t>(c.alpha & 0xFFu);
    if (c.tex0.tbp0 == 12288u && c.tex0.tw == 9u && c.tex0.th == 9u)
        return blend == kAdd ? GsPostPass::Grade : blend == kBlendTowards ? GsPostPass::Soften : GsPostPass::None;
    if (c.tex0.tbp0 == 0u && blend == kBlendTowards)
        return GsPostPass::Trail;
    return GsPostPass::None;
}

inline bool gsSkipPostPass(const GSDrawState &state)
{
    const uint32_t skip = g_gsSkipPostPasses.load(std::memory_order_relaxed);
    if (skip == 0u || !g_gsStoriesPostPasses.load(std::memory_order_relaxed))
        return false;
    const GsPostPass pass = gsStoriesPostPass(state);
    return pass != GsPostPass::None && ((skip >> static_cast<uint32_t>(pass)) & 1u) != 0u;
}
