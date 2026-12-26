// metal_runtime_cpu_copy.hpp: when a texture's CPU copy is current, and which passes fill it.

#include <cstdio>

#include "graphics/metal/metal_runtime_cpu_copy.hpp"

namespace {
int g_checks = 0, g_failed = 0;
void check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) {
        ++g_failed;
        std::printf("FAILED: %s\n", what);
    }
}
}  // namespace

int main() {
    using namespace machlator::gfx::metal::cpu_copy;
    check(whole_level(0, 0, 1, 1, 1, 1), "the one texel of an exposure texture");
    check(whole_level(0, 0, 512, 512, 512, 512), "a whole level");
    check(whole_level(0, 0, 600, 600, 512, 512), "more than the level");
    check(!whole_level(0, 0, 256, 512, 512, 512), "its left half");
    check(!whole_level(0, 0, 512, 511, 512, 512), "all but the last row");
    check(!whole_level(1, 0, 512, 512, 512, 512), "not from the first column");
    check(!whole_level(0, 1, 512, 512, 512, 512), "not from the first row");

    check(pass_fills(true, false, false, 0, 0, 16), "a pass into one RGBA32Float texel the game reads");
    check(pass_fills(true, false, false, 0, 0, kPassFillMax), "the largest one");
    check(!pass_fills(true, false, false, 0, 0, kPassFillMax + 1), "one byte more");
    check(!pass_fills(false, false, false, 0, 0, 16), "never read: nothing to fill");
    check(!pass_fills(true, true, false, 0, 0, 16), "through a view");
    check(!pass_fills(true, false, true, 0, 0, 16), "a parallel encoder");
    check(!pass_fills(true, false, false, 1, 0, 16), "another level");
    check(!pass_fills(true, false, false, 0, 1, 16), "another slice");
    check(!pass_fills(true, false, false, 0, 0, 0), "no texels");
    std::printf("cpu_copy: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
