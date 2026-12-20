#pragma once

// What the Baldur's Gate 3 profile (runtime/profiles/bg3) turns on in the Metal layer (metal_runtime_bg3fx.inl). Both stay
// off for every other game. The ideas and the shadow mask shader come from bg3mfx (MIT, see THIRD_PARTY_NOTICES.md).

#include <atomic>

namespace machlator::gfx::metal {

// The sun shadow mask's fragment functions are replaced by ones that read the G-buffer normal (the profile binds it).
inline std::atomic<bool> g_bg3fx_shadow_mask{false};
// The game's FSR 1 gives way to the temporal upscaler of MetalFX (set_mtlfx_upscaler picks which). Cleared when it fails.
inline std::atomic<bool> g_bg3fx_temporal{false};

inline void bg3fx_enable(bool shadow_mask, bool temporal) {
    g_bg3fx_shadow_mask.store(shadow_mask, std::memory_order_relaxed);
    g_bg3fx_temporal.store(temporal, std::memory_order_relaxed);
}
inline bool bg3fx_temporal_on() { return g_bg3fx_temporal.load(std::memory_order_relaxed); }

}  // namespace machlator::gfx::metal
