#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>

namespace machlator::gfx::metal::mali {

inline constexpr uint32_t kG715TextureSide = 64;
inline constexpr uint64_t kG715WorkingSetBytes = 1024ULL * 1024ULL * 1024ULL;

inline bool is_g715(uint32_t vendor_id, const char* device_name) {
    return vendor_id == 0x13B5 && device_name && std::strstr(device_name, "Mali-G715") != nullptr;
}

inline uint32_t texture_side(uint32_t requested, bool configured, bool g715) {
    if (!g715) return requested;
    if (!configured && requested == 0) return kG715TextureSide;
    return requested == 0 ? 0 : std::min(requested, kG715TextureSide);
}

inline uint64_t working_set_bytes(uint64_t requested, bool g715) {
    if (!g715) return requested;
    return requested == 0 ? kG715WorkingSetBytes
                          : std::min(requested, kG715WorkingSetBytes);
}

inline uint32_t subgroup_lane_mask(uint32_t lanes) {
    if (lanes < 2 || lanes > 32 || (lanes & (lanes - 1)) != 0) return 31;
    return lanes - 1;
}

}  // namespace machlator::gfx::metal::mali
