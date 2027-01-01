// _CGDisplayBestModeForParameters and ...AndRefreshRate set exactMatch on a full match. The exact-match decision
// is asked through runtime/frameworks/old_mac_display_mode.hpp.

#include "../../runtime/frameworks/old_mac_display_mode.hpp"

#include <cstdio>

namespace {

int g_failed = 0;

void eq(const char* what, bool got, bool want) {
    if (got != want) {
        ++g_failed;
        std::printf("FAIL %s: got %d, want %d\n", what, got ? 1 : 0, want ? 1 : 0);
    }
}

}  // namespace

int main() {
    using machlator::frameworks::old_mac_logic::DisplayModeValues;
    using machlator::frameworks::old_mac_logic::display_mode_exact;
    constexpr DisplayModeValues mode{1920, 1080, 32, 60.0};

    eq("full match without a rate", display_mode_exact(mode, 1920, 1080, 32, 0.0, false), true);
    eq("full match with the rate", display_mode_exact(mode, 1920, 1080, 32, 60.0, true), true);
    eq("another width is not exact", display_mode_exact(mode, 1280, 1080, 32, 60.0, true), false);
    eq("another depth is not exact", display_mode_exact(mode, 1920, 1080, 16, 60.0, true), false);
    eq("another rate is not exact", display_mode_exact(mode, 1920, 1080, 32, 30.0, true), false);

    std::printf(g_failed ? "display mode exact match: FAILED (%d)\n" : "display mode exact match: OK\n", g_failed);
    return g_failed ? 1 : 0;
}
