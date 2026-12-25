#include "../../runtime/graphics/metal/texture_budget.hpp"

#include <cstdio>

using machlator::gfx::metal::effective_texture_max_side;

namespace {

int g_checks = 0;
int g_failed = 0;

void check(bool ok, const char* name) {
    ++g_checks;
    if (!ok) {
        ++g_failed;
        std::fprintf(stderr, "FAIL: %s\n", name);
    }
}

}  // namespace

int main() {
    using machlator::gfx::metal::kMaliG715TextureMaxSide;
    check(effective_texture_max_side(0, false, true) == kMaliG715TextureMaxSide, "Mali G715 gets a safe default");
    check(effective_texture_max_side(256, true, true) == kMaliG715TextureMaxSide, "Mali G715 clamps higher settings");
    check(effective_texture_max_side(64, true, true) == 64, "Mali G715 preserves lower settings");
    check(effective_texture_max_side(0, true, true) == 0, "explicitly disabled limit stays disabled");
    check(effective_texture_max_side(256, true, false) == 256, "other GPUs keep the requested setting");
    check(effective_texture_max_side(0, false, false) == 0, "other GPUs remain uncapped by default");
    std::printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
