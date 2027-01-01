// _CGWindowLevelForKey answers what a Mac's CoreGraphics answers for every key 0..20. The production function is
// asked through runtime/frameworks/old_mac_window_level.hpp. On macOS the oracle is the real CGWindowLevelForKey linked from
// CoreGraphics; elsewhere the constants of CGWindowLevel.h.

#include "../../runtime/frameworks/old_mac_window_level.hpp"

#include <cstdint>
#include <cstdio>

#if defined(__APPLE__)
#include <CoreGraphics/CoreGraphics.h>
#endif

namespace {

int g_failed = 0;

void eq(const char* what, int32_t got, int32_t want) {
    if (got != want) {
        ++g_failed;
        std::printf("FAIL %s: got %d, want %d\n", what, got, want);
    }
}

int32_t oracle(int32_t key) {
#if defined(__APPLE__)
    return static_cast<int32_t>(CGWindowLevelForKey(static_cast<CGWindowLevelKey>(key)));
#else
    // CGWindowLevel.h, in CGWindowLevelKey order (base, minimum, desktop, backstop menu, normal, floating,
    // torn-off menu, dock, main menu, status, modal panel, pop-up menu, dragging, screen saver, maximum, overlay,
    // help, utility, desktop icon, cursor, assistive-tech high).
    static constexpr int32_t levels[] = {INT32_MIN, INT32_MIN + 5, INT32_MIN + 25, -20, 0, 3, 3, 20, 24, 25, 8, 101,
                                         500, 1000, INT32_MAX - 16, 102, 200, 19, INT32_MIN + 45, INT32_MAX - 17, 1500};
    return key >= 0 && key < 21 ? levels[key] : 0;
#endif
}

}  // namespace

int main() {
    for (int32_t key = 0; key <= 20; ++key) {
        char what[64];
        std::snprintf(what, sizeof what, "window level key %d", key);
        eq(what, machlator::frameworks::old_mac_logic::window_level(key), oracle(key));
    }
    std::printf(g_failed ? "window levels: FAILED (%d)\n" : "window levels: OK\n", g_failed);
    return g_failed ? 1 : 0;
}
