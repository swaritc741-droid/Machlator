#include "../../runtime/graphics/metal/mali_g715_profile.hpp"

#include <cstdio>

using machlator::gfx::metal::device_profile::skip_compute_transform_mesh_by_default;

int main() {
    const bool ok = !skip_compute_transform_mesh_by_default(0x13B5, "Mali-G715") &&
                    !skip_compute_transform_mesh_by_default(0x13B5, "ARM Mali-G715 MP7") &&
                    skip_compute_transform_mesh_by_default(0x13B5, "Mali-G720") &&
                    skip_compute_transform_mesh_by_default(0x5143, "Mali-G715") &&
                    skip_compute_transform_mesh_by_default(0x13B5, nullptr);
    if (!ok) std::fprintf(stderr, "Mali-G715 profile detection failed\n");
    return ok ? 0 : 1;
}
