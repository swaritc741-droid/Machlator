// metal_runtime_flash_rule.hpp: which runs of pictures are a flash.
#include <algorithm>
#include <cstdio>
#include <functional>
#include <vector>

#include "graphics/metal/metal_runtime_flash_rule.hpp"

using namespace machlator::gfx::metal::flash_rule;

namespace {

int g_failed = 0;
void check(bool ok, const char* what, int line) {
    if (ok) return;
    ++g_failed;
    std::printf("FAIL line %d: %s\n", line, what);
}
#define CHECK(c) check((c), #c, __LINE__)

// The brightness of a cell of a frame.
using Scene = std::function<int(int frame, int cell)>;

std::vector<Flash> play(int frames, const Scene& at) {
    Watch w;
    std::vector<Flash> out;
    for (int f = 0; f < frames; ++f) {
        Picture p;
        p.frame = static_cast<uint64_t>(f);
        double sum = 0.0;
        for (uint32_t c = 0; c < kCells; ++c) {
            p.cells[c] = static_cast<uint8_t>(std::clamp(at(f, static_cast<int>(c)), 0, 255));
            sum += p.cells[c];
        }
        p.mean = sum / kCells;
        Flash x;
        if (w.take(p, x)) out.push_back(x);
    }
    return out;
}

int ground(int cell) { return 20 + (cell * 7) % 40; }

}  // namespace

int main() {
    // The run of Assassin's Creed Shadows this is for: about 40, one to three frames at about 105.
    for (int n = 1; n <= 3; ++n) {
        const auto r = play(40, [&](int f, int c) { return ground(c) + (f >= 20 && f < 20 + n ? 65 : 0); });
        CHECK(r.size() == 1);
        if (r.size() == 1) {
            CHECK(r[0].white && r[0].first == 20 && r[0].last == static_cast<uint64_t>(19 + n));
            CHECK(r[0].cells == kCells && r[0].peak > r[0].calm + 60);
        }
    }
    // Nothing happens, or little.
    CHECK(play(60, [](int, int c) { return ground(c); }).empty());
    CHECK(play(60, [](int f, int c) { return ground(c) + (f % 5 == 0 ? 8 : 0); }).empty());
    // Another view that stays: a cut, a menu, the camera turned to the sky for a second.
    CHECK(play(60, [](int f, int c) { return ground(c) + (f >= 20 ? 90 : 0); }).empty());
    CHECK(play(60, [](int f, int c) { return ground(c) + (f >= 20 && f < 42 ? 90 : 0); }).empty());
    // A black loading screen, however long, and a slow fade.
    CHECK(play(200, [](int f, int c) { return f < 100 ? 0 : ground(c); }).empty());
    CHECK(play(120, [](int f, int c) { return ground(c) + std::min(f, 60); }).empty());
    // One dark frame.
    {
        const auto r = play(40, [](int f, int c) { return f == 25 ? 0 : 60 + ground(c); });
        CHECK(r.size() == 1 && !r[0].white && r[0].first == 25 && r[0].last == 25);
    }
    // Only the upper third turns white; the mean moves as well, but the cells tell first.
    {
        const auto r = play(40, [](int f, int c) { return ground(c) + (f == 22 && c < 24 ? 120 : 0); });
        CHECK(r.size() == 1 && r[0].white && r[0].cells == 24);
    }
    // A flash that grows and goes over some frames is seen from the frame it left the calm ones.
    {
        const int add[] = {15, 30, 60, 80, 60, 30, 10};
        const auto r = play(40, [&](int f, int c) { return ground(c) + (f >= 20 && f < 27 ? add[f - 20] : 0); });
        CHECK(r.size() == 1 && r[0].white && r[0].peak_frame == 23);
    }
    // Two of them, with the camera moving a little all the time.
    {
        const auto r = play(80, [](int f, int c) {
            return ground(c) + (f % 7) + (f == 20 || f == 50 || f == 51 ? 70 : 0);
        });
        CHECK(r.size() == 2 && r[0].first == 20 && r[1].first == 50 && r[1].last == 51);
    }
    // The first frames of a run have nothing to be compared with.
    CHECK(play(3, [](int f, int c) { return ground(c) + (f == 1 ? 90 : 0); }).empty());
    std::printf(g_failed ? "flash_rule: %d FAILED\n" : "flash_rule: passed\n", g_failed);
    return g_failed ? 1 : 0;
}
