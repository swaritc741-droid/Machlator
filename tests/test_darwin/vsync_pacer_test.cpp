// runtime/frameworks/vsync_pacer.hpp: display link ticks on the panel's refreshes. Simulated time, no devices.
// Runs on a Linux PC and on the phone (tests/test_darwin/run_native_helpers_test.py):
//   g++ -std=c++20 -O2 tests/test_darwin/vsync_pacer_test.cpp && ./a.out
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <utility>

#include "../../runtime/frameworks/vsync_pacer.hpp"

namespace vs = machlator::frameworks::vsync;

static int g_checks = 0, g_failed = 0;
static void check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) {
        ++g_failed;
        std::fprintf(stderr, "FAIL: %s\n", what);
    }
}

static uint32_t g_seed = 12345;
static int64_t rnd(int64_t lo, int64_t hi) {  // lo..hi inclusive, repeatable
    g_seed = g_seed * 1664525u + 1013904223u;
    return lo + static_cast<int64_t>((g_seed >> 8) % static_cast<uint32_t>(hi - lo + 1));
}

constexpr int64_t kMs = 1'000'000;
constexpr int64_t kVp120 = 8'279'000;      // the test phone's panel at "120 Hz"
constexpr int64_t kTold60 = 16'666'666;    // what a game told 60 Hz paces by
constexpr int64_t kEpoch = 5'000'000'000;  // the panel's refreshes are kEpoch + i * period

// The newest refresh at or before `now`, as a late callback reports it (the report is `lag` old at most).
static vs::Panel panel_at(int64_t now, int64_t true_period, int64_t est_period, int64_t lag) {
    const int64_t seen = now - rnd(0, lag);
    const int64_t i = (seen - kEpoch) / true_period;
    return {kEpoch + i * true_period, est_period};
}
static bool on_grid(int64_t t, int64_t period) { return (t - kEpoch) % period == 0; }

// A game behind the frame rate limiter: the next frame arrives `mean` +- `spread` after the one before went on.
// Returns frames a second, times 100; `closest` = the smallest distance of two frames.
static int64_t limited_fps_x100(int64_t period, int64_t make_up, int64_t mean, int64_t spread, int64_t* closest = nullptr) {
    int64_t now = kEpoch, slot = 0, went = 0;
    constexpr int kFrames = 20'000;
    if (closest) *closest = INT64_MAX;
    for (int i = 0; i < kFrames; ++i) {
        slot = vs::limit_slot(slot, period, now, make_up);
        const int64_t go = slot > now ? slot : now;
        if (closest && i > 0 && go - went < *closest) *closest = go - went;
        went = go;
        now = go + mean + 1'000 * rnd(-spread / 1'000, spread / 1'000);  // in us: rnd has 24 bits
    }
    return 100LL * kFrames * 1'000'000'000 / (went - kEpoch);
}

int main() {
    // 1. 60 Hz told on the 120.8 Hz panel: every tick on a refresh, always two refreshes apart, for 5000 ticks
    //    (the free timer slipped a refresh every 76 ticks).
    {
        int64_t last = 0, now = kEpoch + 3 * kMs;
        bool grid = true, two = true, n2 = true;
        for (int i = 0; i < 5000; ++i) {
            const vs::Tick t = vs::next_tick(last, kTold60, panel_at(now, kVp120, kVp120, 9 * kMs), now);
            grid = grid && on_grid(t.at_ns, kVp120) && t.at_ns > now;
            if (last) two = two && t.at_ns - last == 2 * kVp120;
            n2 = n2 && t.refreshes == 2 && t.period_ns == 2 * kVp120;
            last = t.at_ns;
            now = last + rnd(50'000, 6 * kMs);  // the callback's own work before the next call
        }
        check(grid, "ticks fall on refreshes of the panel and lie in the future");
        check(two, "ticks are exactly two refreshes apart, with no slip in 5000 ticks");
        check(n2, "the tick says two refreshes and their length as its period");
    }
    // 2. The same with an estimate of the refresh interval that is 0.02 % off: the ticks still follow the true
    //    refreshes, because each one is placed against a refresh that was seen.
    {
        const int64_t est = kVp120 + kVp120 / 5000;
        int64_t last = 0, now = kEpoch + 1 * kMs;
        bool near = true;
        int64_t first = 0;
        for (int i = 0; i < 5000; ++i) {
            const vs::Tick t = vs::next_tick(last, kTold60, panel_at(now, kVp120, est, 5 * kMs), now);
            if (!first) first = t.at_ns;
            const int64_t off = (t.at_ns - kEpoch) % kVp120;
            const int64_t dist = off < kVp120 - off ? off : kVp120 - off;
            near = near && dist < kVp120 / 100;  // within 1 % of a refresh
            last = t.at_ns;
            now = last + rnd(50'000, 4 * kMs);
        }
        const int64_t refreshes = (last - first + kVp120 / 2) / kVp120;
        check(near, "with a slightly wrong interval every tick stays within 1 % of a true refresh");
        check(refreshes == 2 * 4999, "5000 ticks span exactly 9998 refreshes: none gained or lost");
    }
    // 3. A callback that ran long: whole periods are skipped and the ticks stay on the same refreshes.
    {
        const vs::Tick a = vs::next_tick(0, kTold60, {kEpoch, kVp120}, kEpoch + 1 * kMs);
        const int64_t late = a.at_ns + 2 * kVp120 * 2 + 5 * kMs;  // 2.6 periods after the tick
        const vs::Tick b = vs::next_tick(a.at_ns, kTold60, panel_at(late, kVp120, kVp120, 0), late);
        check(b.at_ns == a.at_ns + 3 * 2 * kVp120, "after a long callback the next tick is three periods on");
        check(((b.at_ns - a.at_ns) / kVp120) % 2 == 0, "and on a refresh of the same parity");
    }
    // 4. The first tick.
    {
        const int64_t now = kEpoch + 100 * kVp120 + 3 * kMs;
        const vs::Tick t = vs::next_tick(0, kTold60, panel_at(now, kVp120, kVp120, 0), now);
        check(on_grid(t.at_ns, kVp120) && t.at_ns > now && t.at_ns - now <= 2 * kVp120, "the first tick is the next refresh");
    }
    // 5. A 60 Hz panel: every refresh. A 90 Hz panel with 60 Hz told: no whole number fits, the timer is free.
    {
        const int64_t vp60 = 16'558'000, vp90 = 11'111'111;
        int64_t last = 0, now = kEpoch + kMs;
        bool one = true;
        for (int i = 0; i < 200; ++i) {
            const vs::Tick t = vs::next_tick(last, kTold60, panel_at(now, vp60, vp60, 3 * kMs), now);
            one = one && t.refreshes == 1 && on_grid(t.at_ns, vp60) && (!last || t.at_ns - last == vp60);
            last = t.at_ns;
            now = last + rnd(50'000, 5 * kMs);
        }
        check(one, "on a 60 Hz panel the tick is every refresh");
        last = 0;
        now = kEpoch + kMs;
        bool free_timer = true;
        for (int i = 0; i < 200; ++i) {
            const vs::Tick t = vs::next_tick(last, kTold60, panel_at(now, vp90, vp90, 3 * kMs), now);
            free_timer = free_timer && t.refreshes == 0 && t.period_ns == kTold60 && (!last || t.at_ns - last == kTold60);
            last = t.at_ns;
            now = last + rnd(50'000, 5 * kMs);
        }
        check(free_timer, "60 Hz told on a 90 Hz panel: the timer stays free at the told period");
    }
    // 6. Nothing known of the panel, or nothing seen for a while: the free timer, as before.
    {
        const int64_t now = kEpoch + 7 * kMs;
        const vs::Tick a = vs::next_tick(now - 3 * kMs, kTold60, {}, now);
        check(a.refreshes == 0 && a.at_ns == now - 3 * kMs + kTold60, "no panel: the previous tick plus the told period");
        const vs::Tick b = vs::next_tick(now - 3 * kMs, kTold60, {now - 400 * kMs, kVp120}, now);
        check(b.refreshes == 0 && b.period_ns == kTold60, "a refresh last seen 400 ms ago is not followed");
        const vs::Tick c = vs::next_tick(now - 900 * kMs, kTold60, {}, now);
        check(c.at_ns == now + kTold60, "a free timer far behind starts again from now");
        const vs::Tick d = vs::next_tick(0, 0, {kEpoch, kVp120}, now);
        check(d.at_ns == 0 && d.period_ns == 0, "no told period: nothing");
    }
    // 7. The panel drops from 120 to 60 Hz while a game runs: the ticks go on, on its refreshes.
    {
        int64_t last = 0, now = kEpoch + kMs;
        for (int i = 0; i < 50; ++i) {
            last = vs::next_tick(last, kTold60, panel_at(now, kVp120, kVp120, 2 * kMs), now).at_ns;
            now = last + rnd(50'000, 3 * kMs);
        }
        bool ok = true;
        const int64_t vp60 = 2 * kVp120;  // the same grid, every other refresh
        for (int i = 0; i < 50; ++i) {
            const vs::Tick t = vs::next_tick(last, kTold60, panel_at(now, vp60, vp60, 2 * kMs), now);
            ok = ok && t.refreshes == 1 && on_grid(t.at_ns, vp60) && t.at_ns > last;
            last = t.at_ns;
            now = last + rnd(50'000, 3 * kMs);
        }
        check(ok, "after the panel went to 60 Hz every tick is one of its refreshes");
    }
    // 7a. The game is told the panel's own rate: every refresh. Then the panel goes down to 60 Hz and up again: every
    //     refresh of it all the same.
    {
        constexpr int64_t kTold120 = 8'333'333;
        int64_t last = 0, now = kEpoch + kMs;
        bool every = true, slow = true, again = true;
        const int64_t vp60 = 2 * kVp120;
        for (int i = 0; i < 600; ++i) {
            const int64_t vp = i >= 200 && i < 400 ? vp60 : kVp120;
            const vs::Tick t = vs::next_tick(last, kTold120, panel_at(now, vp, vp, 2 * kMs), now);
            const bool ok = t.refreshes == 1 && t.period_ns == vp && on_grid(t.at_ns, vp) && t.at_ns > now &&
                            (i % 200 == 0 || t.at_ns - last == vp);
            (i < 200 ? every : i < 400 ? slow : again) &= ok;
            last = t.at_ns;
            now = last + rnd(50'000, 6 * kMs);
        }
        check(every, "120 Hz told on the 120.8 Hz panel: a tick on every refresh");
        check(slow, "the panel at 60 Hz with 120 told: a tick on every refresh of it");
        check(again, "and back at 120 Hz: every refresh again");
        const int64_t vp30 = 33'200'000;
        const vs::Tick t = vs::next_tick(0, kTold60, panel_at(now, vp30, vp30, 0), now);
        check(t.refreshes == 1 && t.period_ns == vp30, "a 30 Hz panel with 60 told: its refreshes");
    }
    // 7b. A frame rate limit as whole refreshes.
    {
        check(vs::limit_period(16'666'666, kVp120) == 2 * kVp120, "60 fps = two refreshes of the 120.8 Hz panel");
        check(vs::limit_period(33'333'333, kVp120) == 4 * kVp120, "30 fps = four");
        check(vs::limit_period(8'333'333, kVp120) == kVp120, "120 fps = one");
        check(vs::limit_period(22'222'222, kVp120) == 22'222'222, "45 fps is no whole number of them: the limit as it is");
        check(vs::limit_period(16'666'666, 11'111'111) == 16'666'666, "60 fps on a 90 Hz panel: as it is");
        check(vs::limit_period(16'666'666, 0) == 16'666'666 && vs::limit_period(8'333'333, 33'000'000) == 8'333'333,
              "an unknown or slower panel changes nothing");
    }
    // 7c. The limiter's grid: late frames are made up, up to one frame.
    {
        const int64_t p = 2 * kVp120;  // 60.4 fps
        check(vs::limit_slot(0, p, kEpoch, p) == kEpoch, "the first frame goes at once");
        check(vs::limit_slot(kEpoch, p, kEpoch + 5 * kMs, p) == kEpoch + p, "an early frame waits for its slot");
        check(vs::limit_slot(kEpoch, p, kEpoch + p + 3 * kMs, p) == kEpoch + p, "a late one leaves the grid where it is");
        check(vs::limit_slot(kEpoch, p, kEpoch + 3 * p, p) == kEpoch + 2 * p, "no more than one frame is made up");
        check(vs::limit_slot(kEpoch, p, kEpoch + p + 3 * kMs, 0) == kEpoch + p + 3 * kMs, "nothing is made up with 0");
        // The game of the report: 61 fps by itself, its frames a few ms early or late.
        const int64_t before = limited_fps_x100(p, 0, 16'400'000, 4 * kMs);
        const int64_t after = limited_fps_x100(p, p, 16'400'000, 4 * kMs);
        std::printf("limit 60, a game of 61 fps with uneven frames: %.2f fps before, %.2f now\n",
                    static_cast<double>(before) / 100, static_cast<double>(after) / 100);
        check(before < 5'900, "without making up: the 58 fps of the report");
        check(after >= 5'990 && after <= 6'045, "with it: 60");
        check(limited_fps_x100(p, p, 5 * kMs, 4 * kMs) <= 6'045, "a fast game gets no more than the limit");
        const int64_t slow = limited_fps_x100(p, p, 25 * kMs, 4 * kMs);
        check(slow >= 3'980 && slow <= 4'020, "a slow game is not held back: 40 stays 40");
        int64_t closest = 0;
        limited_fps_x100(p, p, 1 * kMs, 0, &closest);
        check(closest == p, "even frames stay a period apart");
        // A hitch of three frames: one frame is made up, then the game is on the grid again.
        int64_t slot = kEpoch, now = kEpoch + 3 * p + 1 * kMs;
        int hurried = 0;
        for (int i = 0; i < 6; ++i) {
            slot = vs::limit_slot(slot, p, now, p);
            if (slot <= now) ++hurried; else now = slot;
            now += 4 * kMs;
        }
        check(hurried >= 1 && hurried <= 3 && slot <= now, "a hitch is followed by a few quick frames, not by a run of them");
        // A frame generator's drawables (two per game frame, asked for together) keep their distance.
        slot = kEpoch;
        now = kEpoch + 3 * p;
        const int64_t first = vs::limit_slot(slot, p / 2, now, 0);
        check(first == now && vs::limit_slot(first, p / 2, now, 0) == now + p / 2, "a frame generator's two frames stay half a period apart");
    }
    // 7b. How often the timers of the game's run loop fire.
    {
        const int64_t told = 8'333'333, p60 = 2 * kVp120;
        check(vs::timer_period(0, true, told, kVp120, 0) == kVp120, "a timer of 0 s: once per refresh of the panel");
        check(vs::timer_period(0, false, told, kVp120, 0) == kVp120, "also when it is not known to start the frames");
        check(vs::timer_period(0, true, told, 0, 0) == told, "the rate the game was told when the panel is not known");
        check(vs::timer_period(0, true, told, p60, 0) == p60, "the panel went down to 60 Hz");
        check(vs::timer_period(16'666'667, true, told, kVp120, 0) == p60, "60 frames a second: every second refresh");
        check(vs::timer_period(33'333'333, true, told, kVp120, p60) == 4 * kVp120, "the game's own 30 stays under a limit of 60");
        check(vs::timer_period(0, true, told, kVp120, 33'333'333) == 4 * kVp120, "a limit of 30");
        check(vs::timer_period(0, true, told, kVp120, 22'222'222) == 22'222'222, "a limit of 45 is no whole number of refreshes");
        check(vs::timer_period(250'000'000, false, told, kVp120, 33'333'333) == 250'000'000, "another timer keeps its interval");
        check(vs::timer_period(20'000'000, false, told, kVp120, 33'333'333) == 20'000'000, "and is not held by the limit");
        // The player's loop as the runtime runs it: frames of 6 ms, 12 s. 0.3.75 gave 62.5 for every one of these.
        for (const auto& [hold, want] : {std::pair<int64_t, int64_t>{0, 12'079}, {p60, 6'039}, {4 * kVp120, 3'020}}) {
            int64_t due = kEpoch, now = kEpoch, frames = 0;
            while (now < kEpoch + 12'000 * kMs) {
                if (now < due) now = due;
                due = vs::limit_slot(due, vs::timer_period(0, true, told, kVp120, hold), now, kVp120);
                now += 6 * kMs + rnd(-2 * kMs, 2 * kMs);
                ++frames;
            }
            const int64_t fps = frames * 100 / 12;
            check(fps >= want - 20 && fps <= want + 20, "the game's loop runs at the panel's rate or the limit");
        }
    }
    // 7c. Frames started by a timer and shown on a grid: even, late ones move it, and it comes back.
    {
        const int64_t p = 2 * kVp120;
        auto tick_after = [](int64_t t) { return kEpoch + (t - kEpoch + kVp120 - 1) / kVp120 * kVp120; };
        int worst_at_once = 0, worst_grid = 0;
        for (int phase = 0; phase < 8; ++phase) {
            vs::ShownGrid g;
            int uneven_at_once = 0, uneven_grid = 0;
            int64_t last_once = 0, last_grid = 0;
            for (int i = 0; i < 2000; ++i) {
                const int64_t ready = kEpoch + i * p + phase * kMs + rnd(-2 * kMs, 2 * kMs) + 20 * kMs;
                const int64_t seen = tick_after(ready);
                const int64_t shown = tick_after(g.slot(seen + rnd(50'000, 250'000), p, kVp120) - 300'000);
                if (i > 100) {
                    uneven_at_once += seen - last_once != p;
                    uneven_grid += shown - last_grid != p;
                }
                last_once = seen;
                last_grid = shown;
            }
            worst_at_once = std::max(worst_at_once, uneven_at_once);
            worst_grid = std::max(worst_grid, uneven_grid);
        }
        std::printf("limit 60 on 120.8 Hz, frames ready +-2 ms: at worst %.0f %% uneven when shown at once, %.1f %% on the grid\n",
                    worst_at_once / 19.0, worst_grid / 19.0);
        check(worst_at_once > 500, "shown at once they are uneven at an unlucky moment");
        check(worst_grid < 40, "on the grid they are even");
        vs::ShownGrid g;
        int64_t now = kEpoch;
        auto held = [&](int64_t t) { return g.slot(t, p, kVp120) - t; };
        for (int i = 0; i < 100; ++i) held(now += p);
        check(held(now += p) == 0, "a steady game is not held");
        now += p + p * 9 / 10;  // one frame almost a whole frame late
        check(held(now) == 0, "a late frame is shown at once");
        now += p / 10;
        check(held(now) > p / 2, "the ones after it wait: they keep their distance");
        int64_t h = 0;
        int frames = 0;
        for (; frames < 400 && (frames == 0 || h >= kVp120); ++frames) h = held(now += p);
        check(h < kVp120 && frames <= 130, "two windows later no frame waits for a refresh any more");
        now += 60 * p;
        check(held(now) == 0 && held(now + p) == 0, "after a pause it starts anew");
        check(g.slot(now + p + 3 * kMs, 2 * p, kVp120) == now + p + 3 * kMs, "and with a new limit");
        g.reset();
        check(g.slot(now + p + 4 * kMs, p, kVp120) == now + p + 4 * kMs, "and after a reset");
    }
    // 8. The interval between refreshes from callback times: steady, with callbacks left out, and after a change.
    {
        vs::PeriodEstimator e;
        int64_t t = kEpoch;
        for (int i = 0; i < 400; ++i) {
            t += kVp120 * (i % 17 == 5 ? 2 : i % 41 == 9 ? 3 : 1) + rnd(-20'000, 20'000);
            e.on_refresh(t);
        }
        const int64_t off = e.period_ns() > kVp120 ? e.period_ns() - kVp120 : kVp120 - e.period_ns();
        check(off * 200 < kVp120, "the interval is found within 0.5 % although callbacks were left out");
        e.on_refresh(t + 5'000'000'000);  // a pause (the app was in the background)
        check(e.period_ns() != 0 && (e.period_ns() > kVp120 ? e.period_ns() - kVp120 : kVp120 - e.period_ns()) * 200 < kVp120,
              "a pause does not change the estimate");
        const int64_t vp90 = 11'111'111;
        t += 5'000'000'000;
        for (int i = 0; i < 40; ++i) {
            t += vp90;
            e.on_refresh(t);
        }
        const int64_t off90 = e.period_ns() > vp90 ? e.period_ns() - vp90 : vp90 - e.period_ns();
        check(off90 * 200 < vp90, "after the panel changed its rate the new interval is found");
        // 120 -> 60 -> 120 Hz and 120 -> 40 Hz: whole multiples of the old interval.
        for (const int64_t times : {2, 3}) {
            vs::PeriodEstimator s;
            int64_t at = kEpoch;
            const auto near = [&](int64_t want) {
                return (s.period_ns() > want ? s.period_ns() - want : want - s.period_ns()) * 200 < want;
            };
            for (int i = 0; i < 50; ++i) s.on_refresh(at += kVp120 + rnd(-20'000, 20'000));
            for (int i = 0; i < 8; ++i) s.on_refresh(at += kVp120 * times);
            check(near(kVp120), "a few callbacks left out are not a slower panel");
            for (int i = 0; i < 20; ++i) s.on_refresh(at += kVp120 * times + rnd(-20'000, 20'000));
            check(near(kVp120 * times), "a panel gone to a whole fraction of its rate is followed");
            for (int i = 0; i < 20; ++i) s.on_refresh(at += kVp120 + rnd(-20'000, 20'000));
            check(near(kVp120), "and back");
        }
        vs::PeriodEstimator mixed;  // thinned callbacks of an unchanged panel, two and three refreshes apart
        int64_t mt = kEpoch;
        for (int i = 0; i < 10; ++i) mixed.on_refresh(mt += kVp120);
        for (int i = 0; i < 60; ++i) mixed.on_refresh(mt += kVp120 * (2 + i / 5 % 2));
        check(mixed.period_ns() * 100 < kVp120 * 102, "callbacks left out irregularly change nothing");
        vs::PeriodEstimator fresh;
        check(fresh.on_refresh(kEpoch) == 0, "one refresh says nothing yet");
        check(fresh.on_refresh(kEpoch + kVp120) == kVp120, "two refreshes give the interval");
    }
    std::printf("vsync pacer: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
