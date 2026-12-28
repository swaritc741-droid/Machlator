// What the "Device state" line says of the watts and the GPU's clock (runtime/graphics/metal/metal_runtime_device_readings.hpp).
#include "graphics/metal/metal_runtime_device_readings.hpp"

#include <cmath>
#include <cstdio>

using namespace machlator::gfx::metal::readings;

static int g_failed = 0;
static void check(bool ok, const char* what) {
    if (ok) return;
    ++g_failed;
    std::printf("FAILED: %s\n", what);
}

int main() {
    PowerWindow p;
    check(p.take().empty(), "nothing read, nothing said");
    p.note(0, 11.0);
    p.note(0, 12.0);
    p.note(0, 10.0);
    check(p.take() == "phone 11.0 W (most 12.0)", "the mean and the most of a window");
    check(p.take().empty(), "each window starts empty");
    p.note(0, 9.0);
    p.note(1, 20.0);
    check(p.take() == "phone 9.0 W (most 9.0), then on the charger, 20.0 W into the battery", "plugged in on the way");
    p.note(3, 0.0);
    check(p.take() == "on the charger, the battery at rest", "bypass");
    p.note(-1, 5.0);
    p.note(5, 5.0);
    p.note(0, -1.0);
    p.note(0, NAN);
    check(p.take().empty(), "no such kind, no such watts");

    check(numbers("1200 1050 902\n") == std::vector<uint64_t>{1200, 1050, 902}, "a list of clocks");
    check(numbers("").empty() && numbers("n/a").empty(), "a file without numbers");

    ClockWindow c;
    const std::vector<uint64_t> mhz{1200, 800, 400};
    check(c.look({100, 100, 100}, mhz) == 0.0, "the first look has nothing to compare with");
    check(std::fabs(c.look({200, 100, 200}, mhz) - 800.0) < 0.01, "as long at 1200 as at 400");
    check(c.look({200, 100, 200}, mhz) == 0.0, "an idle GPU has no clock");
    check(c.look({0, 0, 1}, mhz) == 0.0, "counted anew");
    check(c.look({1, 2}, mhz) == 0.0, "lists of two lengths");
    // The measured clock: the time of 512 x 40 operations. The rates seen on the Adreno 825 give its levels.
    const auto seen = [](double ops_a_us, double cycles) {
        const double one = kProbeOps / ops_a_us * 1000.0;
        return probe_mhz(300.0 + kProbeFew * one, 300.0 + kProbeMany * one, cycles);  // 300 ns: the start and the end of a run
    };
    const double turnip[][2] = {{610, 644}, {651, 688}, {722, 763}, {825, 873}, {991, 1050}, {1040, 1100}, {1087.5, 1150}};
    for (const auto& [rate, level] : turnip) check(std::fabs(seen(rate, kProbeCyclesTurnip) - level) < 3.0, "a level on Turnip");
    check(std::fabs(seen(1120, kProbeCyclesQualcomm) - 1150) < 1.0, "the top level on Qualcomm's driver");
    check(probe_mhz(500.0, 500.0, 1.0) == 0.0 && probe_mhz(900.0, 500.0, 1.0) == 0.0, "no time between them");
    check(probe_mhz(0.0, 1e9, 1.0) == 0.0 && probe_mhz(0.0, 10.0, 1.0) == 0.0, "no clock of a graphics chip");
    MeasuredClock own;
    check(own.recent() == 0 && own.line().empty(), "nothing measured");
    for (const double v : {644.3, 0.0, 645.0, 1900.0, 643.0, 644.0}) own.note(v);
    check(own.recent() == 640, "the middle one, in tens");
    check(own.recent() == 0, "each second for itself");
    own.note(1149.0);
    check(own.recent() == 1150, "and the next");
    check(own.line() == "measured 938 MHz, mostly 644 - 1900", "the log has them all: 5625.3 / 6");
    check(own.line().empty(), "and starts anew");

    if (!g_failed) std::printf("device_readings: all passed\n");
    return g_failed ? 1 : 0;
}
