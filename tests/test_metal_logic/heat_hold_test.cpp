// heat_hold.hpp: when the thermal guard holds the game to 30 fps. The curves are the "Device state" lines of real logs, one
// value in ten seconds.

#include <cmath>
#include <cstdio>
#include <initializer_list>
#include <vector>

#include "graphics/metal/heat_hold.hpp"

namespace {
using machlator::gfx::metal::HeatHold;
constexpr int64_t kSec = HeatHold::kSec;

int g_checks = 0, g_failed = 0;
void check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) {
        ++g_failed;
        std::printf("FAILED: %s\n", what);
    }
}

// Second at which the hold begins (-1: never), a look every two seconds along the curve.
int held_at(HeatHold& h, const std::vector<float>& curve, int from = 0) {
    for (int t = 0; t <= static_cast<int>(curve.size() - 1) * 10; t += 2) {
        const size_t i = static_cast<size_t>(t / 10);
        const float a = curve[i], b = i + 1 < curve.size() ? curve[i + 1] : a;
        if (h.look((from + t) * kSec, a + (b - a) * static_cast<float>(t % 10) / 10.0f) && h.held()) return t;
    }
    return -1;
}
int held_at(std::vector<float> curve) {
    HeatHold h;
    return held_at(h, curve);
}
}  // namespace

int main() {
    // Super Mario Odyssey, 2026-12-22, 205946: 60 fps with the GPU half idle.
    check(held_at({.81f, .81f, .84f, .87f, .89f, .89f, .89f, .90f, .90f, .90f, .90f}) == -1, "level at 0.90: the game keeps its rate");
    check(held_at({.89f, .90f, .91f, .90f, .91f, .90f, .91f, .91f, .92f, .91f, .92f}) == -1, "wavers a little above 0.90");
    check(held_at({.89f, .88f, .88f, .88f, .90f, .91f, .91f, .90f, .88f}) >= 40, "0.03 within half a minute, from below: a rise");
    check(held_at({.90f, .90f, .91f, .88f, .88f, .90f, .91f, .91f, .89f, .88f, .90f, .91f}) == -1, "down and up again is none");

    // Runs that did overheat: held within ten seconds of 0.90 or by 0.94.
    int t = held_at({.54f, .60f, .65f, .71f, .76f, .80f, .84f, .86f, .87f, .87f, .88f, .89f, .93f, .94f, .96f, .96f, .97f, .99f});
    check(t >= 110 && t <= 130, "150950: up to 1.06 later");
    t = held_at({.82f, .82f, .82f, .82f, .82f, .83f, .87f, .92f, .95f, .95f, .97f, .99f, 1.00f});
    check(t >= 60 && t <= 76, "001629: at once, it climbs fast");
    t = held_at({.80f, .80f, .81f, .83f, .84f, .86f, .88f, .90f, .92f, .93f, .95f, .94f, .96f, .98f, 1.01f});
    check(t >= 68 && t <= 80, "235337");
    t = held_at({.87f, .84f, .83f, .83f, .84f, .85f, .85f, .86f, .86f, .86f, .87f, .87f, .87f, .90f, .92f, .93f, .93f});
    check(t >= 128 && t <= 142, "002816");
    t = held_at({.77f, .78f, .79f, .79f, .80f, .81f, .84f, .87f, .89f, .92f, .93f});
    check(t >= 82 && t <= 92, "001533");

    // The start of a game on a phone that is hot already: nothing is known of its way there.
    {
        HeatHold h;
        check(!h.look(0, .91f) && !h.held(), "0.91 at the first look: it waits for more");
        check(!h.look(2 * kSec, .93f) && !h.held(), "two seconds tell nothing");
        check(h.look(4 * kSec, .94f) && h.held(), "0.94: in any case");
        check(!h.look(6 * kSec, .80f) && h.held(), "0.80: still held");
        check(!h.look(8 * kSec, NAN) && h.held(), "no forecast changes nothing");
        check(h.look(10 * kSec, .75f) && !h.held(), "0.75: over");
    }
    // It is over, and the phone warms up again.
    {
        HeatHold h;
        std::vector<float> up{.80f, .84f, .88f, .92f, .96f}, down{.90f, .82f, .74f};
        check(held_at(h, up) >= 0, "held the first time");
        bool ended = false;
        for (int i = 0; i < 3; ++i) ended |= h.look((50 + 10 * i) * kSec, down[static_cast<size_t>(i)]) && !h.held();
        check(ended, "it ended");
        check(held_at(h, up, 80) >= 0, "held the second time");
    }
    // A pause of a minute: the rise is not taken from before it.
    {
        HeatHold h;
        h.look(0, .60f);
        h.look(2 * kSec, .60f);
        check(!h.look(62 * kSec, .91f) && h.rise() == 0.0f, "after a pause the old values do not count");
        for (int i = 1; i <= 30; ++i) h.look((62 + 2 * i) * kSec, .91f);
        check(!h.held() && std::fabs(h.rise()) < 0.001f, "level since then");
    }
    {
        HeatHold h;
        h.look(0, .95f);
        h.let_go();
        check(!h.held(), "switched off by the player");
        check(h.look(2 * kSec, .95f) && h.held(), "and on again");
    }
    // The rise is per minute, whatever the time between two looks.
    {
        HeatHold h;
        for (int i = 0; i <= 15; ++i) h.look(2 * i * kSec, .50f + .002f * static_cast<float>(i));
        check(std::fabs(h.rise() - .06f) < .003f, "0.03 in half a minute is 0.06 in one");
    }
    std::printf("heat_hold: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
