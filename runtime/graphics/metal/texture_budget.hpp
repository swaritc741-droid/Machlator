#pragma once

#include <algorithm>
#include <cstdint>

namespace machlator::gfx::metal {

inline constexpr uint32_t kMaliG715TextureMaxSide = 128;

inline uint32_t effective_texture_max_side(uint32_t requested, bool configured, bool mali_g715) {
    if (!mali_g715) return requested;
    if (!configured && requested == 0) return kMaliG715TextureMaxSide;
    return requested == 0 ? 0 : std::min(requested, kMaliG715TextureMaxSide);
}

}  // namespace machlator::gfx::metal
