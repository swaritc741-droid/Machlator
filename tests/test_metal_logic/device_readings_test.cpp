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
    if (!g_failed) std::printf("device_readings: all passed\n");
    return g_failed ? 1 : 0;
}
