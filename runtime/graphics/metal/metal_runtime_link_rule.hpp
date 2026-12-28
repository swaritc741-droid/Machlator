// When a driver's refusals to link a pipeline from its library parts mean that it will not do for this game
// (note_link_refused, metal_runtime_pso_gpl.inl, has the numbers seen). No Vulkan here: tests/test_metal_logic (link_rule).
#pragma once

#include <cstdint>

namespace machlator::metal {

inline bool links_refused_too_often(uint64_t refused, uint64_t linked) {
    return refused >= 8 && refused * 20 > refused + linked;
}

}  // namespace machlator::metal
