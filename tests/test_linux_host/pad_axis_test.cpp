#include <cmath>
#include <cstdint>
#include <cstdio>

#include "pad_axis.hpp"

using namespace machlator::linux_host;

static int failures = 0;

static void expect(const char* what, bool ok) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++failures;
}

int main() {
    expect("a stick at rest is zero", stick_axis(0) == 0.0f);
    expect("a stick SDL rests at -1 is zero", stick_axis(-1) == 0.0f);
    expect("the rest is as wide on both sides", stick_axis(128) == 0.0f && stick_axis(-128) == 0.0f);
    expect("the smallest push counts", stick_axis(129) > 0.0f && stick_axis(-129) < 0.0f);
    expect("a pushed stick keeps its value", std::fabs(stick_axis(16384) - 16384.0f / 32767.0f) < 1e-6f);
    expect("a full push is one", stick_axis(INT16_MAX) == 1.0f && stick_axis(INT16_MIN) == -1.0f);
    expect("a trigger keeps its value", trigger_axis(1) > 0.0f && trigger_axis(INT16_MAX) == 1.0f);
    expect("a trigger is never negative", trigger_axis(-1) == 0.0f);
    std::printf("%s\n", failures ? "FAILED" : "OK");
    return failures != 0;
}
