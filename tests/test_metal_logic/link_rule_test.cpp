// When a driver that refuses links is given up (metal_runtime_link_rule.hpp).
#include "../../runtime/graphics/metal/metal_runtime_link_rule.hpp"

#include <cstdio>

using machlator::metal::links_refused_too_often;

static int g_failed = 0;
static void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    g_failed += !ok;
}

int main() {
    // Two runs of HITMAN that ended inside a link: what had been refused and made by then.
    check(links_refused_too_often(21, 251), "HITMAN, the first run");
    check(links_refused_too_often(31, 132), "HITMAN, the second run");
    check(links_refused_too_often(8, 132), "HITMAN, the second run at its eighth refusal, however many it had made");
    // Runs of other games with the same driver that went on.
    check(!links_refused_too_often(20, 909), "AC Shadows");
    check(!links_refused_too_often(3, 66), "AC Shadows, a short run");
    check(!links_refused_too_often(2, 63), "Baldur's Gate 3");
    check(!links_refused_too_often(3, 454), "Baldur's Gate 3, a longer run");
    check(!links_refused_too_often(7, 0), "a few alone are not enough");
    check(!links_refused_too_often(0, 0), "nothing linked yet");
    return g_failed ? 1 : 0;
}
