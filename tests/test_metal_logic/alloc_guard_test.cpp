// Which requests for GPU memory are refused (runtime/graphics/vulkan/alloc_guard.hpp). Built and run by run_metal_logic_test.py.
#include <cstdint>
#include <cstdio>

#include "../../runtime/graphics/vulkan/alloc_guard.hpp"

using namespace machlator::gfx::vk;

static int g_bad = 0;
#define CHECK(c)                                          \
    do {                                                  \
        if (!(c)) {                                       \
            printf("FAILED line %d: %s\n", __LINE__, #c); \
            ++g_bad;                                      \
        }                                                 \
    } while (0)

constexpr uint64_t M = 1ULL << 20, G = 1ULL << 30;
constexpr uint64_t kTurnip = 0xffffffffULL, kQualcomm = 1 * G;  // maxMemoryAllocationSize of the two drivers

static AllocRefuse ask(const AllocLimits& l, uint64_t bytes, uint64_t held = 0, uint64_t available = 0, bool one = true) {
    return check_alloc(l, bytes, one, held, available);
}

int main() {
    // A phone without the variable: nothing a driver may give is refused, however little RAM is left.
    for (const uint64_t ram : {6 * G, 8 * G, 12 * G, 16 * G}) {
        CHECK(default_alloc_reserve(ram, true) == 0);
        for (const uint64_t driver : {kTurnip, kQualcomm, uint64_t{0}}) {
            const AllocLimits l{driver, ram, default_alloc_reserve(ram, true)};
            for (const uint64_t bytes : {uint64_t{1}, 64 * M, 850 * M, 1 * G + 1, 3 * G, 4 * G}) {
                CHECK(ask(l, bytes, 6 * G, 100 * M) == AllocRefuse::kAllow);
                CHECK(!alloc_never_fits(l, bytes));
            }
            // Factorio 2.1.28's buffer, and a size that was a negative number.
            for (const uint64_t bytes : {uint64_t{8094768512}, ~uint64_t{0}, uint64_t{1} << 63}) {
                CHECK(ask(l, bytes) == AllocRefuse::kNeverFits);
                CHECK(ask(l, bytes, 0, 0, false) == AllocRefuse::kAllow);  // a heap of that size: the driver's to say
            }
        }
    }
    CHECK(!alloc_never_fits({8 * G, 64 * G, 0}, 7 * G));  // a driver that gives more than 4 GiB at once

    // Linux: an eighth of the RAM stays free, 512 MiB to 1.5 GiB.
    CHECK(default_alloc_reserve(0, false) == 0);
    CHECK(default_alloc_reserve(2 * G, false) == 512 * M);
    CHECK(default_alloc_reserve(8 * G, false) == 1 * G);
    CHECK(default_alloc_reserve(15 * G, false) == 1536 * M);
    {
        const AllocLimits l{kTurnip, 8 * G, 1 * G};
        CHECK(ask(l, 1 * G, 6 * G, 3 * G) == AllocRefuse::kAllow);  // 7 GiB of 8
        CHECK(ask(l, 1 * G + 1, 6 * G, 3 * G) == AllocRefuse::kOverRam);
        CHECK(ask(l, 1 * G, 0, 2 * G) == AllocRefuse::kAllow);
        CHECK(ask(l, 1 * G + 1, 0, 2 * G) == AllocRefuse::kNoHeadroom);
        CHECK(ask(l, 1, 0, 1 * G) == AllocRefuse::kNoHeadroom);
        CHECK(ask(l, 1 * G + 1, 0, 2 * G, false) == AllocRefuse::kNoHeadroom);  // heaps too
        CHECK(ask(l, 1 * G + 1, 0, 0) == AllocRefuse::kAllow);                 // not looked at
    }

    uint64_t v = 123;
    CHECK(parse_mib("1024", v) && v == 1 * G);
    CHECK(parse_mib("0", v) && v == 0);
    for (const char* bad : {"", "abc", "100x", "-1", " 1", "99999999999999999999"}) {
        v = 123;
        CHECK(!parse_mib(bad, v) && v == 123);
    }
    CHECK(!parse_mib(nullptr, v));

    if (g_bad == 0) printf("alloc_guard: all checks passed\n");
    return g_bad ? 1 : 0;
}
