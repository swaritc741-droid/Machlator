// Float constants keep their bits (widen_float / narrow_double, runtime/graphics/metal/air_module.hpp), and a piece of work in the
// ordinary floating-point mode (runtime/core/plain_float_mode.hpp) on a thread that a game has put into another one.

#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <thread>

#include "core/plain_float_mode.hpp"
#include "graphics/metal/air_module.hpp"

#if defined(__x86_64__)
#include <xmmintrin.h>
#endif

using machlator::PlainFloatMode;
using machlator::gfx::metal::air::narrow_double;
using machlator::gfx::metal::air::widen_float;

namespace {
int g_checks = 0, g_failed = 0;
void check(bool ok, const std::string& what) {
    ++g_checks;
    if (ok || ++g_failed > 20) return;
    std::printf("FAILED: %s\n", what.c_str());
}
std::string hex(uint64_t v) {
    char b[32];
    std::snprintf(b, sizeof b, "%#llx", static_cast<unsigned long long>(v));
    return b;
}

// A thread as some engines keep theirs: tiny numbers are 0, rounding goes down.
void game_mode() {
#if defined(__x86_64__)
    _mm_setcsr(_mm_getcsr() | 0x8040u | 0x2000u);
#elif defined(__aarch64__)
    __asm__ volatile("msr fpcr, %0" : : "r"(uint64_t{0x1800000}) : "memory");
#endif
}

double by_the_processor(uint32_t bits) {
    volatile float f = std::bit_cast<float>(bits);
    return f;
}
uint32_t by_the_processor(double d) {
    volatile double v = d;
    volatile float f = static_cast<float>(v);
    return std::bit_cast<uint32_t>(static_cast<float>(f));
}

uint64_t next(uint64_t& s) {
    s ^= s << 13;
    s ^= s >> 7;
    return s ^= s << 17;
}

void conversions(const char* where) {
    const std::string at = std::string(where) + ": ";
    // There and back, for every kind of float: all ends of all exponents, and what lies between.
    uint64_t seed = 0x9E3779B97F4A7C15;
    for (uint32_t high = 0; high < 512; ++high) {
        for (uint32_t i = 0; i < 200; ++i) {
            const uint32_t m = i < 8 ? i : i < 16 ? 0x7FFFFF - (i - 8) : i < 24 ? 0x400000 + (i - 20) : static_cast<uint32_t>(next(seed)) & 0x7FFFFF;
            const uint32_t bits = high << 23 | m;
            const double d = widen_float(bits);
            check(narrow_double(d) == bits, at + hex(bits) + " there and back is " + hex(narrow_double(d)));
            check((d != d) == ((bits & 0x7FFFFFFF) > 0x7F800000), at + hex(bits) + ": a number and no number are told apart");
        }
    }
    check(widen_float(1) == 0x1p-149, at + "the smallest float");
    check(widen_float(0x807FFFFF) == -0x1.fffffcp-127, at + "the largest of the tiny ones, below 0");
    check(widen_float(0x3F800000) == 1.0 && widen_float(0xC0490FDB) == -0x1.921fb6p+1, at + "ordinary numbers");
    check(std::signbit(widen_float(0x80000000)) && widen_float(0x80000000) == 0.0, at + "minus 0");
    check(narrow_double(0x1p-150) == 0, at + "half of the smallest float goes to the even one, 0");
    check(narrow_double(0x1.8p-149) == 2, at + "one and a half of the smallest go to the even one, 2");
    check(narrow_double(0x1.000001p-150) == 1, at + "a little more than the half goes up");
    check(narrow_double(0x1.ffffffp-127) == 0x00800000, at + "rounded up to the first ordinary number");
    check(narrow_double(5e-324) == 0 && narrow_double(-5e-324) == 0x80000000, at + "the smallest double");
    check(narrow_double(1e300) == 0x7F800000 || std::string(where) != "ordinary thread", at + "too large: infinity");
    // A NaN whose bits a float has no room for stays one.
    check((narrow_double(std::bit_cast<double>(uint64_t{0x7FF0000000000001})) & 0x7FFFFFFF) > 0x7F800000, at + "a NaN stays one");
}
}  // namespace

int main() {
    conversions("ordinary thread");
    // The same answers as the processor's, where the processor may be asked.
    uint64_t seed = 88172645463325252;
    for (int i = 0; i < 400000; ++i) {
        const uint64_t r = next(seed);
        const uint32_t bits = static_cast<uint32_t>(r >> 7);
        if ((bits & 0x7FFFFFFF) <= 0x7F800000) {
            check(std::bit_cast<uint64_t>(widen_float(bits)) == std::bit_cast<uint64_t>(by_the_processor(bits)), "widening " + hex(bits));
        }
        // Exponents about those of floats, the tiny ones above all.
        const uint64_t e = i & 1 ? 1023 - 155 + r % 40 : 1023 - 200 + r % 400;
        const double d = std::bit_cast<double>((next(seed) & 0x800FFFFFFFFFFFFFull) | e << 52);
        check(narrow_double(d) == by_the_processor(d), "narrowing " + hex(std::bit_cast<uint64_t>(d)));
    }
    {
        const PlainFloatMode plain;
        check(!plain.other(), "an ordinary thread is taken for one of a game");
    }

    std::thread([] {
        game_mode();
        const uint32_t before = PlainFloatMode().was();
        check(PlainFloatMode().other(), "the game's mode is not seen");
        check(by_the_processor(uint32_t{1}) == 0.0, "the thread does not flush tiny numbers: the test shows nothing");
        conversions("a game's thread");
        {
            const PlainFloatMode plain;
            check(plain.other() && plain.was() == before, "the register as it was");
            check(by_the_processor(uint32_t{1}) == 0x1p-149, "a tiny number within the work");
            check(by_the_processor(1.0 + 0x1.8p-24) == 0x3F800001, "rounding within the work");
            {
                const PlainFloatMode again;
                check(!again.other(), "one work within another");
            }
            check(by_the_processor(uint32_t{1}) == 0x1p-149, "a tiny number after the inner work");
        }
        const uint32_t after = PlainFloatMode().was();
        check(after == before, "the game's mode is not given back: " + hex(after));
        check(by_the_processor(uint32_t{1}) == 0.0 && by_the_processor(1.0 + 0x1.8p-24) == 0x3F800000, "the game's own rules after the work");
    }).join();

    if (g_failed) {
        std::printf("%d of %d checks failed\n", g_failed, g_checks);
        return 1;
    }
    std::printf("plain float mode: %d checks passed\n", g_checks);
    return 0;
}
