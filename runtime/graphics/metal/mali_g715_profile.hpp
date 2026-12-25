#pragma once

#include <cstdint>
#include <cstring>

namespace machlator::gfx::metal::device_profile {

inline bool skip_compute_transform_mesh_by_default(uint32_t vendor_id, const char* device_name) {
    return vendor_id != 0x13B5 || !device_name || std::strstr(device_name, "Mali-G715") == nullptr;
}

}  // namespace machlator::gfx::metal::device_profile
