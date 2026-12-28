// runtime/darwin/swift_ticks.hpp: the deadlines of libswift_Concurrency's arm64 half, in 24 MHz ticks, against our clock
// in nanoseconds.
#include "../../runtime/darwin/swift_ticks.hpp"

#include <cstdio>

using namespace machlator::darwin;

static int g_failed = 0;
static void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_failed;
}
static int64_t ns_left(uint64_t when, uint64_t now) {
    return static_cast<int64_t>((deadline_from_ticks(when) & ~kContinuousClock) - now);
}

int main() {
    constexpr uint64_t kMs = 1000000, kSecond = 1000 * kMs;
    // Two deadlines of a phone's log (2026-12-26), with how far back each was read then.
    check(ns_left(0x800001ce117cc97aULL, 0x1ce117cc97aULL + 80705726828000ULL) / static_cast<int64_t>(kMs) == 49,
          "a sleep of 50 ms lies 50 ms ahead");
    check(ns_left(0x800001ce2e06c7c7ULL, 0x1ce2e06c7c7ULL + 80705248212000ULL) / static_cast<int64_t>(kMs) == 19999,
          "one of 20 s lies 20 s ahead");

    const uint64_t uptimes[] = {5 * kSecond, 82690 * kSecond, 90ULL * 86400 * kSecond};
    bool near = true, clock_kept = true;
    for (uint64_t now : uptimes) {
        for (uint64_t wait : {1 * kMs, 10 * kMs, 20 * kSecond, 3600 * kSecond}) {
            for (uint64_t clock : {uint64_t{0}, kContinuousClock}) {
                const uint64_t ticks = clock | ((now + wait) * 3 / 125);
                const int64_t off = ns_left(ticks, now) - static_cast<int64_t>(wait);
                near &= off <= 0 && off > -43;  // a tick is 41.67 ns
                clock_kept &= (deadline_from_ticks(ticks) & kContinuousClock) == clock;
                const uint64_t back = deadline_in_ticks(deadline_from_ticks(ticks));
                near &= back == ticks || back + 1 == ticks;
            }
        }
    }
    check(near, "every wait keeps its length to a tick, after five seconds and after ninety days");
    check(clock_kept, "a deadline stays on its clock");

    check(deadline_from_ticks(0) == 0 && deadline_in_ticks(0) == 0, "now stays now");
    check(deadline_from_ticks(~0ULL) == ~0ULL && deadline_in_ticks(~0ULL) == ~0ULL, "never stays never");
    check(deadline_from_ticks(~1ULL) == ~1ULL, "the wall clock's now is left alone");
    const uint64_t wall = static_cast<uint64_t>(-static_cast<int64_t>(1798275000 * kSecond));
    check(deadline_from_ticks(wall) == wall, "a moment of the wall clock is left alone");
    check(deadline_from_ticks(kContinuousClock) == kContinuousClock, "the continuous clock's now is left alone");
    check(deadline_in_ticks(1) == 1, "the first moment does not turn into now");
    check(deadline_from_ticks(static_cast<uint64_t>(INT64_MAX)) == static_cast<uint64_t>(INT64_MAX),
          "the farthest moment does not wrap");
    check((deadline_from_ticks(kContinuousClock | ((1ULL << 62) - 1)) & kWallClock) == kContinuousClock,
          "the farthest one of the continuous clock does not turn into the wall clock");
    if (g_failed) std::printf("%d FAILED\n", g_failed);
    else std::printf("all passed\n");
    return g_failed ? 1 : 0;
}
