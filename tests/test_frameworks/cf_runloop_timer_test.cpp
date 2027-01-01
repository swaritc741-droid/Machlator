// a repeating CFRunLoopTimer's first firing is its fire date, and after it one repeating NSTimer stays in use.
// The pure fire-time decisions are asked through runtime/frameworks/cf_runloop_timer.hpp; the NSTimer count comes
// from a small fake of the scheduling in darwin_compat_shims.cpp, without the ObjC run loop around it.

#include "../../runtime/frameworks/cf_runloop_timer.hpp"

#include <cstdio>

namespace {

int g_failed = 0;

void eq(const char* what, double got, double want) {
    if (got != want) {
        ++g_failed;
        std::printf("FAIL %s: got %.9f, want %.9f\n", what, got, want);
    }
}
void eq(const char* what, int got, int want) {
    if (got != want) {
        ++g_failed;
        std::printf("FAIL %s: got %d, want %d\n", what, got, want);
    }
}
void at_most(const char* what, int got, int want) {
    if (got > want) {
        ++g_failed;
        std::printf("FAIL %s: got %d, want at most %d\n", what, got, want);
    }
}
void yes(const char* what, bool got) {
    if (!got) {
        ++g_failed;
        std::printf("FAIL %s: got false, want true\n", what);
    }
}

// The scheduling shape of darwin_compat_shims.cpp: a repeating NSTimer at once when the first date is one interval
// away, otherwise a one-shot for the first firing and the one repeating NSTimer before the first callout.
struct FakeTimer {
    double fire_at;
    double interval;
    bool first_firing = true;
    bool first_one_shot = false;
    int nstimers = 0;
    int one_shots = 0;
    int repeating = 0;
    double first_delay = -1.0;
    bool repeating_before_callout = false;

    FakeTimer(double fire_at_, double interval_) : fire_at(fire_at_), interval(interval_) {}

    void schedule(double now) {
        const double left = fire_at - now;
        first_one_shot = first_firing && !machlator::frameworks::cf_timer_first_is_interval(fire_at, interval, now);
        ++nstimers;
        if (first_one_shot) {
            ++one_shots;
            first_delay = left > 0.0 ? left : 0.0;
        } else {
            ++repeating;
            first_delay = interval;
        }
    }
    void callout() { repeating_before_callout = repeating != 0; }
    void fired(double now) {
        if (first_one_shot) {
            first_one_shot = false;
            ++nstimers;
            ++repeating;
        }
        first_firing = false;
        fire_at = machlator::frameworks::cf_timer_next_fire(fire_at, interval, now);
        callout();
    }
};

}  // namespace

int main() {
    yes("an interval below the date's precision gives a later date, not an endless loop",
        machlator::frameworks::cf_timer_next_fire(0.0, 1e-10, 8.2e8) > 8.2e8);
    using machlator::frameworks::cf_timer_first_is_interval;
    using machlator::frameworks::cf_timer_next_fire;

    yes("a fire date one interval away starts with the repeating NSTimer",
        cf_timer_first_is_interval(100.5, 0.5, 100.0));
    yes("a little early is still one interval away", cf_timer_first_is_interval(100.4995, 0.5, 100.0));
    yes("a little late is still one interval away", cf_timer_first_is_interval(100.5005, 0.5, 100.0));
    yes("two milliseconds early is not one interval away",
        !cf_timer_first_is_interval(100.498, 0.5, 100.0));
    yes("a far fire date is not one interval away", !cf_timer_first_is_interval(110.0, 0.5, 100.0));

    eq("the next firing stays on the fire-date cadence", cf_timer_next_fire(100.0, 0.5, 100.25), 100.5);
    eq("a long callout skips missed intervals without drifting", cf_timer_next_fire(100.0, 0.5, 101.25), 101.5);
    eq("a firing exactly due is not scheduled twice", cf_timer_next_fire(100.0, 0.5, 100.5), 101.0);
    eq("a firing inside the first-date tolerance still moves on", cf_timer_next_fire(100.0, 0.5, 99.9995), 100.5);

    FakeTimer timer(100.0, 0.5);
    timer.schedule(90.0);
    eq("the first firing waits for a far fire date", timer.first_delay, 10.0);
    double now = 100.0;
    for (int i = 0; i < 100; ++i) {
        timer.fired(now);
        now += 0.5;
    }
    eq("the hundredth firing leaves the true next date", timer.fire_at, 150.0);
    eq("the far first date makes one one-shot NSTimer", timer.one_shots, 1);
    eq("the far first date then makes one repeating NSTimer", timer.repeating, 1);
    yes("the repeating NSTimer is there before the first callout", timer.repeating_before_callout);
    at_most("NSTimers made by one repeating timer over 100 firings", timer.nstimers, 2);

    FakeTimer aligned(100.5, 0.5);
    aligned.schedule(100.0);
    eq("a date one interval away starts as the repeating NSTimer", aligned.first_delay, 0.5);
    now = 100.5;
    for (int i = 0; i < 100; ++i) {
        aligned.fired(now);
        now += 0.5;
    }
    eq("the aligned timer never makes the first one-shot", aligned.one_shots, 0);
    eq("the aligned timer keeps its one repeating NSTimer", aligned.repeating, 1);
    at_most("NSTimers made by the aligned timer over 100 firings", aligned.nstimers, 2);

    FakeTimer past(100.0, 0.5);
    past.schedule(110.0);
    eq("a fire date in the past is due at once", past.first_delay, 0.0);

    std::printf(g_failed ? "cf runloop timer: FAILED (%d)\n" : "cf runloop timer: OK\n", g_failed);
    return g_failed ? 1 : 0;
}
