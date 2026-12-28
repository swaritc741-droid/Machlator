// metal_runtime_flash_rule.hpp: which runs of pictures are a flash; metal_runtime_white_patch_rule.hpp: when a part of the
// picture turned white and came back.
#include <algorithm>
#include <cstdio>
#include <functional>
#include <vector>

#include "graphics/metal/metal_runtime_flash_rule.hpp"
#include "graphics/metal/metal_runtime_white_patch_rule.hpp"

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

namespace wp = machlator::gfx::metal::white_patch;

// What a cell (column, row) of a frame shows: its darkest channel and its brightness.
struct Shown {
    int low, luma;
};
struct Said {
    wp::Step step;
    int frame;
    wp::Patch patch;
};
std::vector<Said> show(int frames, const std::function<Shown(int f, int x, int y)>& at) {
    wp::Watch w;
    std::vector<Said> out;
    for (int f = 0; f < frames; ++f) {
        wp::Grid g;
        g.frame = static_cast<uint64_t>(f);
        for (uint32_t i = 0; i < wp::kCells; ++i) {
            const Shown s = at(f, static_cast<int>(i % wp::kSide), static_cast<int>(i / wp::kSide));
            g.low[i] = static_cast<uint8_t>(std::clamp(s.low, 0, 255));
            g.luma[i] = static_cast<uint8_t>(std::clamp(s.luma, 0, 255));
        }
        wp::Patch p;
        if (const wp::Step step = w.take(g, p); step != wp::Step::kNothing) out.push_back({step, f, p});
    }
    return out;
}
// A road with things beside it.
Shown road(int x, int y) {
    const int l = 40 + (x * 5 + y * 11) % 30;
    return {l - 15, l};
}
bool in(int x, int y, int x0, int y0, int x1, int y1) { return x >= x0 && x <= x1 && y >= y0 && y <= y1; }

void white_patches() {
    // A thing of 5 x 4 cells is white for some frames, one or many.
    for (const int n : {1, 2, 30, 400}) {
        const auto r = show(500, [&](int f, int x, int y) {
            return f >= 20 && f < 20 + n && in(x, y, 6, 10, 10, 13) ? Shown{170, 180} : road(x, y);
        });
        CHECK(r.size() == 2);
        if (r.size() != 2) continue;
        CHECK(r[0].step == wp::Step::kTurnedWhite && r[0].frame == 20 && r[0].patch.cells == 20);
        CHECK(r[0].patch.x0 == 6 && r[0].patch.x1 == 10 && r[0].patch.y0 == 10 && r[0].patch.y1 == 13);
        CHECK(r[0].patch.before < 60 && r[0].patch.now == 170 && r[0].patch.first == 20);
        CHECK(r[1].step == wp::Step::kBack && r[1].frame == 20 + n && r[1].patch.last == static_cast<uint64_t>(19 + n));
    }
    // It comes over three frames, and the picture trembles a little.
    {
        const auto r = show(60, [](int f, int x, int y) {
            Shown s = road(x, y);
            const int noise = (f * 7 + x * 3 + y) % 9 - 4;
            const int up = in(x, y, 14, 3, 19, 6) ? std::clamp(f - 20, 0, 3) * 40 * (f < 40) : 0;
            return Shown{s.low + noise + up, s.luma + noise + up};
        });
        CHECK(r.size() == 2 && r[0].step == wp::Step::kTurnedWhite && r[1].step == wp::Step::kBack && r[1].frame == 40);
    }
    // Two times in one run.
    {
        const auto r = show(110, [](int f, int x, int y) {
            return (f / 25) % 2 == 1 && in(x, y, 0, 0, 3, 3) ? Shown{200, 200} : road(x, y);
        });
        CHECK(r.size() == 4 && r[2].step == wp::Step::kTurnedWhite && r[2].frame == 75);
    }
    // Nothing, a tremble, a slow dawn, a thing that turns red, a mark of the interface.
    CHECK(show(60, [](int, int x, int y) { return road(x, y); }).empty());
    CHECK(show(60, [](int f, int x, int y) { return Shown{road(x, y).low + f % 12, road(x, y).luma + f % 12}; }).empty());
    CHECK(show(200, [](int f, int x, int y) { return Shown{road(x, y).low + f, road(x, y).luma + f}; }).empty());
    CHECK(show(60, [](int f, int x, int y) {
        return f >= 20 && in(x, y, 6, 10, 10, 13) ? Shown{road(x, y).low, 120} : road(x, y);
    }).empty());
    CHECK(show(60, [](int f, int x, int y) { return f >= 20 && in(x, y, 2, 2, 4, 3) ? Shown{250, 250} : road(x, y); }).empty());
    // The whole screen, a cut, a turned camera: not this rule's.
    CHECK(show(60, [](int f, int x, int y) { return f == 20 ? Shown{220, 220} : road(x, y); }).empty());
    CHECK(show(60, [](int f, int x, int y) { return f >= 20 ? Shown{(x * 37 + y * 91) % 200, (x * 37 + y * 91) % 200} : road(x, y); })
              .empty());
    CHECK(show(60, [](int f, int x, int y) {
        const int l = ((x + f) * 53 + y * 29) % 180;
        return Shown{l, l};
    }).empty());
    // A bright thing goes by: as much falls dark behind it as it covers.
    CHECK(show(24, [](int f, int x, int y) { return in(x, y, f, 8, f + 3, 11) ? Shown{200, 200} : road(x, y); }).empty());
    // White, and then the player turns round; white, and it stays so.
    {
        const auto r = show(80, [](int f, int x, int y) {
            if (f >= 50) return Shown{(x * 37 + y * 91) % 200, (x * 37 + y * 91) % 200};
            return f >= 20 && in(x, y, 6, 10, 10, 13) ? Shown{170, 180} : road(x, y);
        });
        CHECK(r.size() == 2 && r[1].step == wp::Step::kLost && r[1].frame == 50);
        const auto s = show(static_cast<int>(wp::kLongest) + 200, [](int f, int x, int y) {
            return f >= 20 && in(x, y, 6, 10, 10, 13) ? Shown{170, 180} : road(x, y);
        });
        CHECK(s.size() == 2 && s[1].step == wp::Step::kLost);
    }
    // At the edge of the picture, and two pieces of which neither is most of it.
    {
        const auto r = show(40, [](int f, int x, int y) { return f == 20 && in(x, y, 20, 20, 23, 23) ? Shown{255, 255} : road(x, y); });
        CHECK(r.size() == 2 && r[0].patch.cells == 16 && r[0].patch.x1 == 23 && r[0].patch.y1 == 23);
    }
    CHECK(show(40, [](int f, int x, int y) {
        return f == 20 && (in(x, y, 0, 0, 2, 2) || in(x, y, 8, 8, 10, 10) || in(x, y, 16, 16, 18, 18)) ? Shown{200, 200} : road(x, y);
    }).empty());
}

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
    white_patches();
    std::printf(g_failed ? "flash_rule: %d FAILED\n" : "flash_rule: passed\n", g_failed);
    return g_failed ? 1 : 0;
}
