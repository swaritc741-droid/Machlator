// Tests of runtime/graphics/metal/metal_runtime_memory_views.hpp: which parts of a program's memory are GPU memory, and where
// the same GPU memory lies a second time.

#include "graphics/metal/metal_runtime_memory_views.hpp"

#include <cstdio>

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
    int views = 0;
};
using Table = MemoryViewTable<R>;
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
    CHECK(t.fit(0x2000, 0x3800, found) == Fit::kPieces);  // out of 1 into 2
    CHECK(t.fit(0x3000, 0x5000, found) == Fit::kCovers);
    CHECK(t.fit(0x2000, 0x5000, found) == Fit::kPieces);
    CHECK(t.fit(0x7000, 0x8800, found) == Fit::kPieces);
}

void second_places() {
    Three three;
    auto& [t, found] = three;
    const Table::Ptr one = t.touching(0x1000, 0x2000)[0].region, two = t.touching(0x3000, 0x4000)[0].region;
    t.add_view(0x20000, 0x21000, one, 0x1000);
    CHECK(one->views == 2);
    // A range over a region that lies elsewhere too does not take its place.
    CHECK(t.fit(0x0, 0x3000, found) == Fit::kPieces);
    CHECK(t.fit(0x8000, 0xA000, found) == Fit::kCovers);
    CHECK(t.fit(0x20000, 0x21000, found) == Fit::kInside);
    CHECK(found[0].region == one && found[0].offset == 0x1000u && found[0].view);
    // Joined with what goes on before and behind it, and only with that.
    t.add_view(0x22000, 0x23000, one, 0x3000);
    CHECK(t.size() == 5u);
    t.add_view(0x21000, 0x22000, one, 0x2000);
    CHECK(t.size() == 4u && one->views == 2);
    CHECK(t.fit(0x20000, 0x23000, found) == Fit::kInside && found[0].end == 0x23000u);
    t.add_view(0x23000, 0x24000, two, 0x0);
    t.add_view(0x24000, 0x25000, one, 0x0);
    CHECK(t.size() == 6u && one->views == 3 && two->views == 2);
    const auto p = t.pieces(0x22800, 0x26000);
    CHECK(p.size() == 4u);
    CHECK(p[0].region == one && p[0].start == 0x22800u && p[0].end == 0x23000u && p[0].offset == 0x3800u);
    CHECK(p[1].region == two && p[1].offset == 0u);
    CHECK(p[2].region == one && p[2].offset == 0u);
    CHECK(!p[3].region && p[3].start == 0x25000u && p[3].end == 0x26000u);
    // A hole in the middle of a view, then its ends.
    t.cut(0x20000, 0x21000, 0x21800);
    CHECK(one->views == 4);
    CHECK(t.fit(0x20000, 0x21000, found) == Fit::kInside && found[0].offset == 0x1000u);
    CHECK(t.fit(0x21800, 0x23000, found) == Fit::kInside && found[0].offset == 0x2800u);
    t.cut(0x20000, 0x0, 0x21800);
    t.cut(0x21800, 0x0, 0x100000);
    t.cut(0x24000, 0x24000, 0x25000);
    CHECK(one->views == 1);
    // The region's own mapping went in part: what is left of it are views.
    t.cut(0x1000, 0x1800, 0x2000);
    CHECK(one->views == 2);
    CHECK(t.fit(0x2000, 0x3000, found) == Fit::kInside && found[0].view && found[0].offset == 0x1000u);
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

}  // namespace

int main() {
    fits();
    larger_and_cut();
    second_places();
    touching();
    std::printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
