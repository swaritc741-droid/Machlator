#include "../../runtime/graphics/metal/mali_texture_budget.hpp"
#include "../../runtime/graphics/metal/metal_runtime_group_rules.hpp"

#include <cstdio>
#include <vector>

using machlator::gfx::metal::mali::texture_side;
using machlator::gfx::metal::mali::is_g715;
using machlator::gfx::metal::mali::working_set_bytes;
using machlator::gfx::metal::group_rules::narrow_simd_groups;

int main() {
    int failed = 0;
    const auto check = [&failed](bool ok, const char* name) {
        if (!ok) {
            ++failed;
            std::fprintf(stderr, "FAIL: %s\n", name);
        }
    };
    check(texture_side(0, false, true) == 64, "G715 has a memory-safe default");
    check(texture_side(256, true, true) == 64, "G715 clamps 256 to 64");
    check(texture_side(64, true, true) == 64, "G715 preserves a smaller limit");
    check(texture_side(0, true, true) == 0, "explicit disable remains disabled");
    check(texture_side(256, true, false) == 256, "other GPUs keep 256");
    check(is_g715(0x13B5, "Mali-G715"), "G715 name detected");
    check(!is_g715(0x13B5, "Mali-G720"), "G720 is not G715");
    check(working_set_bytes(1536ULL << 20, true) == 1024ULL << 20, "G715 working set capped at 1024 MiB");
    check(working_set_bytes(1536ULL << 20, false) == 1536ULL << 20, "other GPUs keep their working set");

    std::vector<uint32_t> w{
        0x07230203u, 0x00010500u, 0, 20, 0,
        (4u << 16) | 32u, 10, 32, 0,
        (7u << 16) | 345u, 10, 11, 1, 1, 12, 13
    };
    const auto n = narrow_simd_groups(w, 16);
    check(n.shuffles == 1 && n.changed(), "shuffle narrowed");
    check(w[3] > 20, "SPIR-V bound raised");
    bool bitwise_and = false, lane_clamped = false;
    for (size_t i = 5; i < w.size(); i += w[i] >> 16) {
        const uint32_t count = w[i] >> 16, op = w[i] & 0xffffu;
        if (count == 0) break;
        if (op == 197) bitwise_and = true;
        if ((op == 345 || op == 346) && count >= 7) lane_clamped = w[i + 5] != 13;
    }
    check(bitwise_and, "shuffle gets a lane clamp instruction");
    check(lane_clamped, "shuffle lane operand uses a new masked id");
    return failed ? 1 : 0;
}
