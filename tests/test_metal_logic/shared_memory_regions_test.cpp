// Tests of runtime/graphics/metal/shared_memory_regions.hpp: which parts of a program's memory are GPU memory.

#include "graphics/metal/shared_memory_regions.hpp"

#include <cstdio>
#include <cstring>

using namespace machlator::gfx::metal;

namespace {

int g_failed = 0, g_checks = 0;
void check(bool ok, int line) {
    ++g_checks;
    if (ok) return;
    std::printf("FAIL line %d\n", line);
    ++g_failed;
}
#define CHECK(x) check((x), __LINE__)

struct R {
    int id;
};
using Table = SharedRegionTable<R>;
using Fit = Table::Fit;

struct Three {
    Table t;
    std::vector<Table::Entry> found;
    Three() {
        t.add(0x1000, 0x3000, std::make_shared<R>(R{1}));
        t.add(0x3000, 0x4000, std::make_shared<R>(R{2}));
        t.add(0x8000, 0x9000, std::make_shared<R>(R{3}));
    }
};

void fits() {
    Three three;
    auto& [t, found] = three;
    CHECK(t.fit(0x1000, 0x3000, found) == Fit::kInside);
    CHECK(found[0].region->id == 1);
    CHECK(t.fit(0x2000, 0x3000, found) == Fit::kInside);
    CHECK(t.fit(0x3000, 0x4000, found) == Fit::kInside);
    CHECK(found[0].region->id == 2);
    CHECK(t.fit(0x4000, 0x8000, found) == Fit::kFree);
    CHECK(found.empty());
    CHECK(t.fit(0x0, 0x1000, found) == Fit::kFree);
    CHECK(t.fit(0x9000, 0xA000, found) == Fit::kFree);
}

void larger_and_cut() {
    Three three;
    auto& [t, found] = three;
    CHECK(t.fit(0x1000, 0x4000, found) == Fit::kCovers);  // both, edge to edge
    CHECK(found.size() == 2u);
    CHECK(t.fit(0x0, 0xA000, found) == Fit::kCovers);
    CHECK(found.size() == 3u);
    CHECK(t.fit(0x7000, 0x9000, found) == Fit::kCovers);
    CHECK(t.fit(0x2000, 0x3800, found) == Fit::kOverlaps);  // out of 1 into 2
    CHECK(t.fit(0x3000, 0x5000, found) == Fit::kCovers);
    CHECK(t.fit(0x2000, 0x5000, found) == Fit::kOverlaps);
    CHECK(t.fit(0x7000, 0x8800, found) == Fit::kOverlaps);
}

void touching() {
    Three three;
    auto& [t, found] = three;
    CHECK(t.touching(0x2FFF, 0x3001).size() == 2u);
    CHECK(t.touching(0x4000, 0x8000).size() == 0u);
    CHECK(t.touching(0x8FFF, 0x9000).size() == 1u);
    CHECK(t.touching(0x2000, 0x2000).size() == 0u);
    t.remove(0x3000);
    CHECK(t.touching(0x2FFF, 0x3001).size() == 1u);
    CHECK(t.size() == 2u);
}

std::vector<MemoryPart> g_read_only;
bool movable(uintptr_t lo, uintptr_t hi, std::vector<MapsLine> lines) {
    size_t i = 0;
    return movable_memory(lo, hi, [&](MapsLine& l) {
        if (i == lines.size()) return false;
        l = lines[i++];
        return true;
    }, [](uintptr_t a, uintptr_t b) { return a >= 0x10000 && b <= 0x12000; }, g_read_only);
}

void what_can_move() {
    const MapsLine a{0x1000, 0x3000, true, true}, b{0x3000, 0x5000, true, true};
    CHECK(movable(0x1000, 0x5000, {a, b}));
    CHECK(movable(0x2000, 0x4000, {a, b}));
    CHECK(g_read_only.empty());
    CHECK(!movable(0x2000, 0x6000, {a, b}));                                // ends too early
    CHECK(!movable(0x0, 0x2000, {a, b}));                                   // starts before
    CHECK(!movable(0x1000, 0x6000, {a, {0x4000, 0x6000, true, true}}));     // a gap
    CHECK(!movable(0x1000, 0x5000, {a, {0x3000, 0x5000, true, true, true}}));         // code
    CHECK(!movable(0x1000, 0x5000, {a, {0x3000, 0x5000, false, false}}));             // not readable
    CHECK(!movable(0x1000, 0x5000, {a, {0x3000, 0x5000, true, true, false, true}}));  // somebody else's too
    CHECK(movable(0x1000, 0x3000, {{0x0, 0x1000}, a, {0x3000, 0x5000}}));   // the neighbours do not matter
    CHECK(!movable(0x1000, 0x2000, {}));
    CHECK(!movable(0x1000, 0x1000, {a}));
}

void write_protected_parts() {
    const MapsLine a{0x1000, 0x3000, true, true}, ro{0x3000, 0x5000, true, false}, ro2{0x5000, 0x6000, true, false},
        b{0x6000, 0x8000, true, true}, ro3{0x8000, 0x9000, true, false};
    CHECK(movable(0x1000, 0x8800, {a, ro, ro2, b, ro3}));
    CHECK(g_read_only.size() == 2u);
    CHECK(g_read_only[0].lo == 0x3000 && g_read_only[0].hi == 0x6000);
    CHECK(g_read_only[1].lo == 0x8000 && g_read_only[1].hi == 0x8800);
    CHECK(movable(0x2000, 0x4000, {a, ro}));
    CHECK(g_read_only.size() == 1u && g_read_only[0].hi == 0x4000);
    CHECK(!movable(0x3000, 0x5000, {a, ro}));  // read-only as a whole
}

void own_regions() {
    const MapsLine ours{0x10000, 0x12000, true, true, false, true}, after{0x12000, 0x13000, true, true},
        theirs{0x12000, 0x13000, true, true, false, true};
    CHECK(movable(0x10000, 0x12000, {ours}));
    CHECK(movable(0x10000, 0x13000, {ours, after}));
    CHECK(!movable(0x10000, 0x13000, {ours, theirs}));
}

// What the kernel driver does with a page touched for the first time after an mprotect has split the mapping: it takes the
// page at the same distance from the new piece's start.
void moved_pages() {
    constexpr size_t kPage = 4096, kPages = 16;
    std::vector<uint8_t> from(kPage * kPages), right, wrong(kPage * kPages);
    for (size_t p = 0; p < kPages; ++p) std::memset(from.data() + p * kPage, static_cast<int>(p), kPage);
    right = from;
    const PageMarks marks(from.data(), from.size(), kPage);
    size_t first = 99;
    CHECK(marks.pages() == kPages);
    CHECK(marks.differing(right.data(), first) == 0u && first == 99u);
    const size_t split = 9;
    for (size_t p = 0; p < kPages; ++p) {
        std::memcpy(wrong.data() + p * kPage, from.data() + (p < split ? p : p - split) * kPage, kPage);
    }
    CHECK(marks.differing(wrong.data(), first) == kPages - split && first == split);
    // The last page need not be whole, and one changed word on the way counts.
    const PageMarks part(from.data(), kPage + 100, kPage);
    CHECK(part.pages() == 2u);
    CHECK(part.differing(right.data(), first) == 0u);
    right[kPage + 3] ^= 1;
    CHECK(part.differing(right.data(), first) == 1u && first == 1u);
}

}  // namespace

int main() {
    fits();
    larger_and_cut();
    touching();
    what_can_move();
    write_protected_parts();
    own_regions();
    moved_pages();
    std::printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
