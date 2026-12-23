// runtime/darwin/memory_pressure.hpp (run_pure_logic_test.py).
#include <cstdio>
#include <initializer_list>

#include "../../runtime/darwin/memory_pressure.hpp"

using namespace machlator::darwin;

static int g_failed = 0;
static void check(bool ok, const char* what) {
    if (!ok) {
        ++g_failed;
        std::printf("FAIL: %s\n", what);
    }
}

int main() {
    using P = MemoryPressure;
    constexpr uint64_t total = 11170;
    // The run of 2026-12-22, MiB: it plays at 1.9 GB, then its targets pile up.
    P now = P::kNormal;
    int told = 0;
    for (const uint64_t avail : {1982, 1911, 1888, 1950, 2009, 1571}) {
        const P next = memory_pressure(avail, total, now);
        told += pressure_told(now, next, 0);
        now = next;
    }
    check(now == P::kNormal && told == 0, "a game in good order hears nothing");
    now = memory_pressure(1000, total, now);
    check(now == P::kWarn, "a warning under a tenth");
    check(memory_pressure(1200, total, now) == P::kWarn, "a little more is no end of it");
    check(memory_pressure(1600, total, now) == P::kNormal, "clearly more is");
    now = memory_pressure(607, total, now);
    check(now == P::kCritical, "critical before Android ends the game");
    check(memory_pressure(800, total, now) == P::kCritical, "critical stays until clearly more is free");
    check(memory_pressure(1000, total, now) == P::kWarn, "then a warning");
    check(memory_pressure(3000, total, now) == P::kNormal, "or nothing");
    check(pressure_told(P::kWarn, P::kCritical, 0), "a new level is told");
    check(!pressure_told(P::kCritical, P::kCritical, 1'000'000'000), "not every second");
    check(pressure_told(P::kCritical, P::kCritical, 5'000'000'000), "critical again while it lasts");
    check(!pressure_told(P::kWarn, P::kWarn, 60'000'000'000), "a warning once");
    check(memory_pressure(1, 0, P::kCritical) == P::kNormal, "no figures, no word");
    check(pressure_bit(P::kNormal) == 1 && pressure_bit(P::kWarn) == 2 && pressure_bit(P::kCritical) == 4, "the flags");
    std::printf("memory_pressure_test: %d failed\n", g_failed);
    return g_failed ? 1 : 0;
}
