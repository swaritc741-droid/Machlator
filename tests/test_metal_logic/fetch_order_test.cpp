// Tests of runtime/graphics/metal/metal_runtime_fetch_order.hpp: the barriers of a pass whose draws read its own colour
// attachments, against a list of everything that was written and read before each draw.

#include "graphics/metal/metal_runtime_fetch_order.hpp"

#include <cstdio>
#include <random>
#include <vector>

using namespace machlator::gfx::metal;
using Wait = FetchOrder::Wait;

namespace {

int g_failed = 0, g_checks = 0;
void check(bool ok, int line) {
    ++g_checks;
    if (ok) return;
    if (++g_failed <= 20) std::printf("FAIL line %d\n", line);
}
#define CHECK(x) check((x), __LINE__)

// What Vulkan and the driver ask for, said the long way: every write and every read is kept until a barrier covers it.
struct Pass {
    struct Write {
        bool by_reader;  // the driver orders it before the reading draws that follow it without a break
        bool row_goes_on;
    };
    std::vector<Write> writes;
    int reads = 0;

    explicit Pass(bool begun) {
        writes.push_back({false, false});  // what the pass loaded, or what an earlier command buffer drew
        reads = begun ? 0 : 1;
    }
    Wait needs(bool reading, bool writing) const {
        if (reading) {
            for (const Write& w : writes) {
                if (!w.by_reader || !w.row_goes_on) return Wait::kForWrites;
            }
            return Wait::kNone;
        }
        return writing && reads ? Wait::kForReads : Wait::kNone;
    }
    void draw(Wait done, bool reading, bool writing) {
        if (done == Wait::kForWrites) writes.clear();
        if (done == Wait::kForReads) reads = 0;
        if (!reading) {
            for (Write& w : writes) w.row_goes_on = false;
        }
        if (reading) ++reads;
        if (writing) writes.push_back({reading, reading});
    }
};

void random_passes() {
    std::mt19937 rng(20261228);
    for (int pass = 0; pass < 20000; ++pass) {
        const bool begun = rng() % 4 != 0;
        FetchOrder order;
        if (begun) order.begin_pass();
        Pass model(begun);
        const uint32_t readers = 1 + rng() % 9, writers = rng() % 11;  // of 10
        for (int i = 0; i < 40; ++i) {
            const bool reading = rng() % 10 < readers, writing = rng() % 10 < writers;
            const Wait want = model.needs(reading, writing);
            const Wait got = order.draw(reading, writing);
            CHECK(got == want);
            model.draw(got, reading, writing);
        }
    }
}

// The scene pass of Sniper Elite 4: the sky reads, some 300 draws only write, the lights read with stencil draws between
// them, then more that write.
void one_scene() {
    FetchOrder order;
    order.begin_pass();
    int waits = 0;
    const auto draw = [&](bool reads, bool writes) {
        const Wait w = order.draw(reads, writes);
        waits += w != Wait::kNone;
        return w;
    };
    CHECK(draw(true, true) == Wait::kForWrites);
    CHECK(draw(false, true) == Wait::kForReads);
    for (int i = 0; i < 305; ++i) CHECK(draw(false, true) == Wait::kNone);
    CHECK(draw(true, true) == Wait::kForWrites);
    for (int i = 0; i < 10; ++i) {
        CHECK(draw(false, false) == Wait::kNone);  // marks the light's volume in the stencil
        CHECK(draw(true, true) == Wait::kForWrites);
        CHECK(draw(true, true) == Wait::kNone);
    }
    CHECK(draw(false, true) == Wait::kForReads);
    for (int i = 0; i < 20; ++i) CHECK(draw(false, true) == Wait::kNone);
    CHECK(waits == 14);
    order.begin_pass();
    CHECK(draw(false, true) == Wait::kNone);  // a pass that nothing reads in waits nowhere
    CHECK(draw(false, true) == Wait::kNone);
}

}  // namespace

int main() {
    random_passes();
    one_scene();
    std::printf(g_failed ? "fetch_order: %d of %d FAILED\n" : "fetch_order: PASSED (%d failed, %d checks)\n", g_failed, g_checks);
    return g_failed ? 1 : 0;
}
