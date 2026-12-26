// metal_runtime_pass_overlap.hpp: which render passes may begin while the fragment work of the pass before still runs.
#include <cstdio>
#include <initializer_list>
#include <vector>

#include "graphics/metal/metal_runtime_pass_overlap.hpp"

using namespace machlator::gfx::metal::pass_overlap;

static int g_failed = 0, g_checks = 0;
#define CHECK(c)                                                  \
    do {                                                          \
        ++g_checks;                                               \
        if (!(c)) {                                               \
            ++g_failed;                                           \
            std::printf("FAIL line %d: %s\n", __LINE__, #c);      \
        }                                                         \
    } while (0)

namespace {

struct Module {
    std::vector<uint32_t> w{0x07230203u, 0x00010500u, 0, 100, 0};
    Module& op(uint32_t code, std::initializer_list<uint32_t> args) {
        w.push_back(static_cast<uint32_t>(args.size() + 1) << 16 | code);
        w.insert(w.end(), args);
        return *this;
    }
};

// Pointer types 10 + storage class: Output 3, Private 6, Function 7, StorageBuffer 12, PhysicalStorageBuffer 5349.
Module with_types() {
    Module m;
    for (const uint32_t sc : {3u, 6u, 7u, 12u}) m.op(32, {10 + sc, sc, 1});
    m.op(32, {30, 5349, 1});
    return m;
}

}  // namespace

int main() {
    // --- what a shader does
    CHECK(access_of({}) == kAll);
    CHECK(access_of(Module{}.op(17, {1}).w) == kLooked);
    CHECK(access_of(with_types().op(59, {13, 50, 3}).op(62, {50, 9}).w) == kLooked);  // its own output
    CHECK(access_of(with_types().op(59, {17, 50, 7}).op(65, {17, 51, 50, 8}).op(62, {51, 9}).w) == kLooked);
    CHECK(access_of(with_types().op(120, {30, 50, 8}).op(61, {1, 51, 50}).w) == kLooked);  // reads through an address
    CHECK(access_of(with_types().op(120, {30, 50, 8}).op(62, {50, 9}).w) == (kLooked | kWritesMemory));
    CHECK(access_of(with_types().op(59, {22, 50, 12}).op(65, {22, 51, 50, 8}).op(62, {51, 9}).w) ==
          (kLooked | kWritesMemory));
    CHECK(access_of(with_types().op(62, {77, 9}).w) == (kLooked | kWritesMemory));  // a pointer from nowhere
    CHECK(access_of(with_types().op(234, {1, 50, 51, 2, 3, 4}).w) == (kLooked | kWritesMemory));  // OpAtomicIAdd
    CHECK(access_of(with_types().op(99, {50, 51, 52}).w) == (kLooked | kWritesMemory));           // OpImageWrite
    CHECK(access_of(with_types().op(60, {1, 50, 51, 52, 53}).w) == kAll);                         // OpImageTexelPointer
    for (const uint32_t op : {87u, 88u, 89u, 91u, 95u, 96u, 98u, 305u, 313u, 320u}) {
        CHECK(access_of(Module{}.op(op, {1, 50, 51, 52}).w) == (kLooked | kReadsImages));
    }
    CHECK(access_of(Module{}.op(103, {1, 50, 51, 52}).w) == kLooked);  // OpImageQuerySizeLod reads no texel
    {  // cut short, or a length of 0
        Module m = with_types();
        m.w.push_back(5u << 16 | 61);
        CHECK(access_of(m.w) == kAll);
        m = with_types();
        m.w.push_back(0);
        CHECK(access_of(m.w) == kAll);
    }
    CHECK(vertices_wait(kNotLooked) && fragments_write(kNotLooked));
    CHECK(!vertices_wait(kLooked) && !fragments_write(kLooked));
    CHECK(vertices_wait(kLooked | kReadsImages) && !fragments_write(kLooked | kReadsImages));
    CHECK(vertices_wait(kLooked | kWritesMemory) && fragments_write(kLooked | kWritesMemory));

    // --- one command buffer
    {
        Chain c;
        CHECK(!c.may_overlap());  // the first pass
        c.pass_began(false);
        CHECK(c.may_overlap());
        c.pass_began(true);
        CHECK(c.may_overlap());
        c.fragments_wrote();  // in the overlapping pass
        CHECK(!c.may_overlap());
        c.pass_began(false);  // this one waited for it
        CHECK(c.may_overlap());
        c.fragments_wrote();  // and writes itself
        CHECK(!c.may_overlap());
        c.pass_began(false);
        c.other_work();
        CHECK(!c.may_overlap());
        c.pass_began(true);  // cannot happen; must not open the chain
        CHECK(!c.may_overlap());
    }

    // --- passes seen before
    {
        History h;
        CHECK(!h.may_overlap(1));
        h.ended(1, false);
        CHECK(h.may_overlap(1) && !h.may_overlap(2));
        h.ended(1, true);
        for (int i = 0; i < History::kHold; ++i) {
            CHECK(!h.may_overlap(1));
            h.ended(1, false);
        }
        CHECK(h.may_overlap(1));
        h.ended(2, true);  // needed at first sight
        CHECK(!h.may_overlap(2));
        for (uint64_t p = 10; p < 10 + 2 * History::kMost; ++p) h.ended(p, false);  // views made anew every frame
        CHECK(!h.may_overlap(2));  // forgotten: waits
        h.ended(1, false);
        CHECK(h.may_overlap(1));
    }

    std::printf("pass_overlap: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}