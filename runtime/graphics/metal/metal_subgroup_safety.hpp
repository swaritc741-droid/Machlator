#pragma once

#include <algorithm>
#include <cstdint>
#include <string>

namespace machlator::gfx::metal {

// In the translator's 64-lane model, runtime_subgroup_lanes() is 32; Mali's physical 16-lane subgroup is one cluster.
constexpr uint32_t simd_cluster_count(uint32_t subgroup_lanes) {
    return subgroup_lanes >= 32 ? 2 : 1;
}

constexpr uint32_t safe_simd_delta(uint32_t delta, uint32_t subgroup_lanes) {
    return subgroup_lanes == 0 ? 0 : std::min(delta, subgroup_lanes - 1);
}

inline std::string subgroup_cache_suffix(uint32_t subgroup_lanes) {
    return subgroup_lanes == 32 ? std::string() : "_s" + std::to_string(subgroup_lanes);
}

}  // namespace machlator::gfx::metal
