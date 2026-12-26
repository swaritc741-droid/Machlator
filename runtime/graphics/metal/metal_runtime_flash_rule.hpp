#pragma once

#include <cmath>
#include <cstdint>
#include <cstdlib>

// When is a run of presented pictures a flash? A part of the picture (or all of it) turns much brighter or darker from one
// frame to the next and is back as it was a few frames later. A picture that stays changed is another view, a menu, a cut.
//
// Up to 0.6.6 only a mean brightness 90 above the recent one counted: Assassin's Creed Shadows flashed (the owner saw it) and
// no line came, while the highest brightness of some 10 s windows stood at 99 - 110 over a mean of 28 - 41.
//
// This part decides; it knows no Vulkan (tests/test_metal_logic/flash_rule_test.cpp). Not a part of the shader translator.

namespace machlator::gfx::metal::flash_rule {

constexpr uint32_t kCells = 64;       // 8 x 8 places of the picture
constexpr uint32_t kMostFrames = 8;   // a longer change is no flash
constexpr uint32_t kCalmFrames = 3;   // so many before it, and the change is measured from the oldest of them

struct Picture {
    uint64_t frame = 0;
    double mean = 0.0;  // brightness 0 ... 255 of all cells
    uint8_t cells[kCells] = {};
};

struct Flash {
    uint64_t first = 0, last = 0;       // its frames
    double calm = 0.0, peak = 0.0;      // mean brightness before it, and where it was the furthest from that
    uint64_t peak_frame = 0;
    uint32_t cells = 0;                 // cells that changed in its first frame
    bool white = false;
};

class Watch {
public:
    // The pictures in the order they were shown. True when `p` is the first one after a flash.
    bool take(const Picture& p, Flash& out) {
        if (away_ == 0) {
            if (calm_n_ >= kCalmFrames) {
                const Picture& ref = calm_[calm_n_ % kCalmFrames];  // the oldest
                bool white = false;
                const uint32_t cells = changed(ref, p, white);
                if (cells != 0) {
                    ref_ = ref;
                    now_ = Flash{};
                    now_.first = p.frame;
                    now_.calm = ref.mean;
                    now_.cells = cells;
                    now_.white = white;
                    away_ = 1;
                    note(p);
                    return false;
                }
            }
            calm_[calm_n_++ % kCalmFrames] = p;
            return false;
        }
        if (is_back(p)) {
            out = now_;
            away_ = 0;
            calm_n_ = 0;  // three calm frames again before the next one
            calm_[calm_n_++] = p;
            return true;
        }
        if (++away_ > kMostFrames) {
            away_ = 0;
            calm_n_ = 0;
            calm_[calm_n_++] = p;
            return false;
        }
        note(p);
        return false;
    }

private:
    static constexpr int kCellStep = 40;            // a cell this much brighter or darker has changed
    static constexpr uint32_t kCellsNeeded = 20;    // of 64, all in one direction
    static constexpr int kCellBack = 20;

    // How many cells changed, 0 for no jump.
    static uint32_t changed(const Picture& a, const Picture& b, bool& white) {
        uint32_t up = 0, down = 0;
        for (uint32_t i = 0; i < kCells; ++i) {
            const int d = static_cast<int>(b.cells[i]) - static_cast<int>(a.cells[i]);
            if (d >= kCellStep) ++up;
            if (d <= -kCellStep) ++down;
        }
        const double step = b.mean - a.mean;
        const double far = std::fmax(14.0, 0.35 * a.mean);
        white = step > 0.0;
        const uint32_t n = white ? up : down;
        const uint32_t against = white ? down : up;
        if (n >= kCellsNeeded && against * 4 <= n) return n;
        return std::fabs(step) > far && n > 0 ? n : 0;
    }

    bool is_back(const Picture& p) const {
        if (std::fabs(p.mean - ref_.mean) > std::fmax(6.0, 0.15 * ref_.mean)) return false;
        uint32_t off = 0;
        for (uint32_t i = 0; i < kCells; ++i) {
            if (std::abs(static_cast<int>(p.cells[i]) - static_cast<int>(ref_.cells[i])) > kCellBack) ++off;
        }
        return off * 4 <= kCells;  // the camera may have moved on a little
    }

    void note(const Picture& p) {
        now_.last = p.frame;
        if (std::fabs(p.mean - now_.calm) >= std::fabs(now_.peak - now_.calm) || now_.peak_frame == 0) {
            now_.peak = p.mean;
            now_.peak_frame = p.frame;
        }
    }

    Picture calm_[kCalmFrames];
    uint64_t calm_n_ = 0;
    Picture ref_;
    Flash now_;
    uint32_t away_ = 0;
};

}  // namespace machlator::gfx::metal::flash_rule
