#pragma once

#include <cstdint>
#include <cstdlib>
#include <cstring>

// When did a part of the picture turn white while the rest stayed? Death Stranding (test build 0.6.38): the player saw the
// textures of some things turn white and come back; metal_runtime_flash_rule.hpp only knows flashes of (nearly) the whole
// screen, and a probe the player asks for by hand came too late every time.
//
// White is told by the darkest of the three channels: a red or blue thing lighting up is no white one. The patch must hold
// together, the picture around it must stand (a turned camera changes everything), and a bright thing that moved leaves as
// much behind it as it covers, so that is none either.
//
// This part decides; it knows no Vulkan (tests/test_metal_logic/flash_rule_test.cpp). Not a part of the shader translator.

namespace machlator::gfx::metal::white_patch {

constexpr uint32_t kSide = 24;               // the picture is cut into 24 x 24 cells, whatever its shape
constexpr uint32_t kCells = kSide * kSide;
constexpr uint32_t kBack = 4;                // compared with the picture so many frames before
constexpr uint32_t kFewest = 8;              // cells of the smallest patch (1.4 % of the picture)
constexpr uint32_t kMost = kCells * 2 / 5;   // a larger one is another view, a menu, a flash
constexpr int kRise = 45;                    // of 255, in the darkest channel
constexpr int kMoved = 18;                   // a cell outside the patch whose brightness changed by more has changed
constexpr uint32_t kLongest = 1800;          // frames after which it is taken for how the thing looks now

struct Grid {
    uint64_t frame = 0;
    uint8_t low[kCells] = {};   // the darkest channel, mean of the cell
    uint8_t luma[kCells] = {};  // the brightness
};

struct Patch {
    uint64_t first = 0, last = 0;                 // frames: the first white one, the last white one
    uint32_t cells = 0;
    uint32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;      // the cells it lies in, x1 / y1 included
    int before = 0, now = 0;                      // the darkest channel over the patch
    uint8_t mask[kCells] = {};
};

enum class Step {
    kNothing,
    kTurnedWhite,  // this picture is the first one with the patch
    kBack,         // this picture is the first one without it again
    kLost,         // the view changed, or it stayed: nothing more is said about it
};

// Cells outside the patch and not next to it: how many there are, and how many of them changed.
inline void around(const Grid& a, const Grid& b, const uint8_t* mask, uint32_t& cells, uint32_t& changed) {
    cells = changed = 0;
    for (uint32_t i = 0; i < kCells; ++i) {
        const int x = static_cast<int>(i % kSide), y = static_cast<int>(i / kSide);
        bool near = false;
        for (int dy = -1; dy <= 1 && !near; ++dy) {
            for (int dx = -1; dx <= 1 && !near; ++dx) {
                const int nx = x + dx, ny = y + dy;
                near = nx >= 0 && ny >= 0 && nx < static_cast<int>(kSide) && ny < static_cast<int>(kSide) &&
                       mask[static_cast<uint32_t>(ny) * kSide + static_cast<uint32_t>(nx)] != 0;
            }
        }
        if (near) continue;
        ++cells;
        if (std::abs(static_cast<int>(b.luma[i]) - static_cast<int>(a.luma[i])) > kMoved) ++changed;
    }
}

// Whether a part of `b` is white that was not in `a`, the rest being the same picture.
inline bool find(const Grid& a, const Grid& b, Patch& out) {
    uint8_t up[kCells] = {};
    uint32_t ups = 0, downs = 0;
    for (uint32_t i = 0; i < kCells; ++i) {
        const int d = static_cast<int>(b.low[i]) - static_cast<int>(a.low[i]);
        if (d >= kRise && b.low[i] * 2 >= a.low[i] * 3) {
            up[i] = 1;
            ++ups;
        } else if (d <= -kRise) {
            ++downs;
        }
    }
    if (ups < kFewest || ups > kMost || downs * 2 > ups) return false;
    // The largest piece that holds together.
    uint8_t seen[kCells] = {};
    uint32_t stack[kCells];
    uint32_t best = 0;
    Patch p;
    for (uint32_t s = 0; s < kCells; ++s) {
        if (!up[s] || seen[s]) continue;
        uint8_t piece[kCells] = {};
        uint32_t n = 0, top = 0;
        stack[top++] = s;
        seen[s] = 1;
        while (top != 0) {
            const uint32_t i = stack[--top];
            piece[i] = 1;
            ++n;
            const uint32_t x = i % kSide, y = i / kSide;
            const auto go = [&](uint32_t j) {
                if (up[j] && !seen[j]) {
                    seen[j] = 1;
                    stack[top++] = j;
                }
            };
            if (x > 0) go(i - 1);
            if (x + 1 < kSide) go(i + 1);
            if (y > 0) go(i - kSide);
            if (y + 1 < kSide) go(i + kSide);
        }
        if (n > best) {
            best = n;
            std::memcpy(p.mask, piece, sizeof(piece));
        }
    }
    if (best < kFewest || best * 2 < ups) return false;
    uint32_t rest = 0, moved = 0;
    around(a, b, up, rest, moved);
    if (moved * 8 > rest) return false;
    p.cells = best;
    p.x0 = p.y0 = kSide;
    uint32_t before = 0, now = 0;
    for (uint32_t i = 0; i < kCells; ++i) {
        if (!p.mask[i]) continue;
        const uint32_t x = i % kSide, y = i / kSide;
        if (x < p.x0) p.x0 = x;
        if (y < p.y0) p.y0 = y;
        if (x > p.x1) p.x1 = x;
        if (y > p.y1) p.y1 = y;
        before += a.low[i];
        now += b.low[i];
    }
    p.before = static_cast<int>(before / best);
    p.now = static_cast<int>(now / best);
    p.first = p.last = b.frame;
    out = p;
    return true;
}

class Watch {
public:
    // The pictures in the order they were shown.
    Step take(const Grid& g, Patch& out) {
        if (!white_) {
            if (n_ >= kBack) {
                const Grid& ref = ring_[n_ % kBack];  // the oldest
                if (find(ref, g, patch_)) {
                    ref_ = ref;
                    white_ = true;
                    frames_ = 1;
                    out = patch_;
                    return Step::kTurnedWhite;
                }
            }
            ring_[n_++ % kBack] = g;
            return Step::kNothing;
        }
        uint32_t still = 0, rest = 0, moved = 0;
        for (uint32_t i = 0; i < kCells; ++i) {
            if (patch_.mask[i] && static_cast<int>(g.low[i]) - static_cast<int>(ref_.low[i]) >= kRise / 2) ++still;
        }
        around(ref_, g, patch_.mask, rest, moved);
        const bool lost = moved * 3 > rest || ++frames_ > kLongest;
        const bool back = still * 3 < patch_.cells;
        if (!lost && !back) {
            patch_.last = g.frame;
            return Step::kNothing;
        }
        out = patch_;
        white_ = false;
        n_ = 0;
        ring_[n_++] = g;
        return lost ? Step::kLost : Step::kBack;
    }

private:
    Grid ring_[kBack];
    uint64_t n_ = 0;
    Grid ref_;
    Patch patch_;
    bool white_ = false;
    uint32_t frames_ = 0;
};

}  // namespace machlator::gfx::metal::white_patch
