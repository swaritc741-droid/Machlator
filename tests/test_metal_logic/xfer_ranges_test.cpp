// metal_runtime_xfer_ranges.hpp: which buffer copies need a barrier in front of them (run_metal_logic_test.py).
#include "graphics/metal/metal_runtime_xfer_ranges.hpp"

#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

using namespace machlator::gfx::metal;
using Range = XferRanges::Range;

static int g_checks = 0, g_failed = 0;
static void check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) {
        ++g_failed;
        std::printf("FAILED: %s\n", what);
    }
}

int main() {
    auto* r = static_cast<XferRanges*>(std::calloc(1, sizeof(XferRanges)));  // as a command buffer is made
    const Range none{0, 0}, all{0, ~0ull};
    check(r->takes({0, 100}, {200, 300}) && r->takes(all, none) && r->takes(none, all), "an empty table takes anything");

    r->add({0, 100}, {1000, 1100});
    check(r->takes({0, 100}, {1100, 1200}), "two copies may read the same bytes");
    check(r->takes({100, 1000}, {900, 1000}) && r->takes({1100, 1200}, {100, 200}), "neighbours do not touch");
    check(!r->takes({200, 300}, {1050, 1060}), "written twice");
    check(!r->takes({200, 300}, {99, 101}), "written after a read");
    check(!r->takes({1099, 1200}, {2000, 2100}), "read after a write");
    check(!r->takes(all, {2000, 2100}) && !r->takes({2000, 2100}, all), "an unknown address touches everything");
    check(r->takes(none, {500, 600}) && !r->takes(none, {1099, 1100}), "a fill reads nothing");

    r->add(none, {3000, 3100});
    check(r->n_read == 1 && r->n_written == 2 && !r->takes(none, {3000, 3001}), "a fill takes one place");
    r->clear();
    check(r->takes({1000, 1100}, {0, 100}), "nothing left after a barrier");

    // A row of separate copies: a full table is the only barrier.
    uint32_t barriers = 0;
    for (uint64_t i = 0; i < 200; ++i) {
        const Range rd{i * 256, i * 256 + 256}, wr{1'000'000 + i * 512, 1'000'000 + i * 512 + 256};
        if (!r->takes(rd, wr)) {
            ++barriers;
            r->clear();
        }
        r->add(rd, wr);
    }
    check(barriers == 3, "200 copies, 64 in a run");
    r->clear();
    for (uint64_t i = 0; i < XferRanges::kMost; ++i) {
        check(r->takes(none, {i * 16, i * 16 + 16}), "room for a fill");
        r->add(none, {i * 16, i * 16 + 16});
    }
    check(!r->takes(none, {1 << 20, (1 << 20) + 1}) && !r->takes({1 << 20, (1 << 20) + 1}, none), "a full table");

    // Against the rule itself, every earlier copy looked at.
    std::mt19937 rnd(1);
    const auto range = [&rnd] {
        const uint64_t b = rnd() % 3000;
        return rnd() % 8 == 0 ? Range{b, b} : Range{b, b + 1 + rnd() % 40};
    };
    const auto apart = [](const Range& a, const Range& b) {
        for (uint64_t x = a.begin; x < a.end; ++x) {
            if (x >= b.begin && x < b.end) return false;
        }
        return true;
    };
    for (int round = 0; round < 300; ++round) {
        r->clear();
        std::vector<std::pair<Range, Range>> have;
        for (int i = 0; i < 40; ++i) {
            const Range rd = range(), wr = range();
            bool free = true;
            for (const auto& [erd, ewr] : have) free = free && apart(rd, ewr) && apart(wr, ewr) && apart(wr, erd);
            check(r->takes(rd, wr) == free, "the rule");
            if (!free) {
                r->clear();
                have.clear();
            }
            r->add(rd, wr);
            have.emplace_back(rd, wr);
        }
    }
    std::free(r);
    std::printf("transfer ranges: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed != 0;
}
