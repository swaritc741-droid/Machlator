// metal_runtime_readback_run.hpp: copies out of textures put together (run_metal_logic_test.py).
#include "graphics/metal/metal_runtime_readback_run.hpp"

#include <cstdio>
#include <random>
#include <string>

using namespace machlator::gfx::metal;

static int g_checks = 0, g_failed = 0;
static void check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) {
        ++g_failed;
        std::printf("FAILED: %s\n", what);
    }
}

struct Region {
    int id = 0;
};
using Run = ReadbackRun<Region>;

static ReadbackImage image(uint64_t id, int32_t from = 5, uint32_t aspect = 1) { return {id, aspect, 3, 2, from, 5}; }
static std::string recorded(const Run& r) {
    std::string s;
    r.each([&s](uint64_t img, uint64_t buf, const Region* regions, size_t n) {
        s += std::to_string(img) + ">" + std::to_string(buf) + ":";
        for (size_t i = 0; i < n; ++i) s += std::to_string(regions[i].id) + ",";
        s += " ";
    });
    return s;
}

int main() {
    Run r;
    check(r.empty() && r.copies() == 0 && recorded(r).empty(), "nothing at first");
    check(r.takes(0, 100), "the first copy");
    r.add(image(1, 7), 50, 0, 100, {1});
    r.add(image(1), 50, 256, 300, {2});
    r.add(image(2), 50, 512, 600, {3});
    r.add(image(1), 50, 768, 800, {4});
    r.add(image(1), 51, 1024, 1100, {5});
    check(r.copies() == 5 && r.images().size() == 2, "each image once");
    check(recorded(r) == "1>50:1,2, 2>50:3, 1>50:4, 1>51:5, ", "in their order, neighbours of one image and buffer together");
    check(r.images()[0].from == 7 && r.images()[1].from == 5, "an image keeps the layout it was found in");
    check(r.takes(1100, 1200) && r.takes(100, 256) && r.takes(300, 512), "behind the others or between them");
    check(!r.takes(99, 101) && !r.takes(0, 1) && !r.takes(290, 700) && !r.takes(0, ~0ull) && !r.takes(1099, 1101), "not over one of them");

    r.add({1, 2, 9, 1, 5, 5}, 50, 2000, 2001, {6});
    check(r.images()[0].aspect == 3 && r.images()[0].mips == 9 && r.images()[0].layers == 2, "all that is copied of an image changes its layout");

    r.clear();
    check(r.empty() && r.images().empty() && r.takes(0, 100) && recorded(r).empty(), "empty again");
    for (size_t i = 0; i < Run::kMost; ++i) {
        check(r.takes(i * 10, i * 10 + 10), "room for the next");
        r.add(image(i % 7), 1, i * 10, i * 10 + 10, {static_cast<int>(i)});
    }
    check(!r.takes(100000, 100010), "a full run");

    // The quick answer for a row is the same as looking at every copy.
    std::mt19937 rnd(1);
    for (int round = 0; round < 300; ++round) {
        Run run;
        std::vector<std::pair<uint64_t, uint64_t>> have;
        for (int i = 0; i < 40; ++i) {
            const uint64_t b = rnd() % 4000, e = b + 1 + rnd() % 60;
            bool free = true;
            for (const auto& [x, y] : have) free = free && (e <= x || y <= b);
            if (run.takes(b, e) != free) {
                check(false, "overlaps found");
                break;
            }
            if (!free) continue;
            run.add(image(rnd() % 5), 1, b, e, {i});
            have.emplace_back(b, e);
        }
        check(run.copies() == have.size(), "all that fit");
    }
    std::printf("readback run: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed != 0;
}