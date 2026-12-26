#pragma once

// "Only what is drawn" (MACHLATOR_ONLY_DRAWN=1, a test; Debug > Runtime switches): a shader or a pipeline is compiled when a
// draw or a dispatch asks for it, and not because one may ask some day. The price: things come into the picture a moment
// later, and a pass that cannot be drawn without them stands still for them.
//
// What it is measured against (0.5.99, 2026-12-24). Path of Exile: 3113 pipelines of the scene built after the game's call in
// 3 min, 329 of them had been drawn with before they were ready; one thread was inside the driver's compiler from the
// start to the end, at 90 - 106 C. Elden Ring in nxnative: 985 shaders compiled ahead of their draws in 144 s; of the 413
// drawn with, 31 were ready.
//
// Left out while it is on:
//   * before the start: all but the pipelines the game would stand still for (StartupBuild::kLeast), and the shaders of the
//     last runs;
//   * while the game runs: what the start has left (BgRank::kRest), shaders ahead of their draws (kShader), kernels for the
//     group size they are likely to be dispatched with (kAhead), the shader caches of the game's profile;
//   * render pipelines the game makes ahead of its draws: set aside until one is drawn with (BuildRank::kAside), in Metal and
//     in Vulkan games;
//   * the full compile of a linked pipeline, but for those drawn with in every frame now, and the one that only fills the
//     driver's cache for the next start.
// Compute pipelines are built during the game's call where it calls Vulkan itself, as without the switch: what a dispatch
// left out would have computed may be needed for good.

#include <cstdlib>

namespace machlator::gfx::metal {

inline bool only_drawn() {
    static const bool on = [] {
        const char* const v = std::getenv("MACHLATOR_ONLY_DRAWN");
        return v && v[0] == '1';
    }();
    return on;
}

}  // namespace machlator::gfx::metal
