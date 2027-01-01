#pragma once

// The fire-time decisions of a CFRunLoopTimer, without the ObjC run loop around it (tests/test_frameworks).

#include <cmath>

namespace machlator::frameworks {

// True when the first fire date is close enough to one interval from now that a repeating NSTimer, which first fires
// one interval after it is scheduled, already starts at that date.
inline bool cf_timer_first_is_interval(double fire_at, double interval, double now) {
    constexpr double kSlack = 0.001;
    return interval > 0.0 && std::fabs((fire_at - now) - interval) <= kSlack;
}

// The fire date after one at fire_at, skipping intervals already past. The answer is at least one interval after
// fire_at and strictly after now: a timer a little early inside the tolerance above has still had this firing.
inline double cf_timer_next_fire(double fire_at, double interval, double now) {
    if (interval <= 0.0) return fire_at;
    double intervals = std::floor((now - fire_at) / interval) + 1.0;
    if (intervals < 1.0) intervals = 1.0;
    if (intervals > 1.0 && fire_at + (intervals - 1.0) * interval > now) intervals -= 1.0;
    const double next = fire_at + intervals * interval;
    // No loop up to it: with an interval too small for the date's precision, one more interval changes nothing.
    return next > now ? next : std::fmax(now + interval, std::nextafter(now, HUGE_VAL));
}

}  // namespace machlator::frameworks
