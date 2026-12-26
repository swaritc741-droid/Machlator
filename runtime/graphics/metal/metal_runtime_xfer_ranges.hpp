// Which GPU addresses a run of buffer copies and fills has read and written since the last barrier in front of a transfer:
// the next copy needs one only when it touches what they wrote, or writes what they read (xfer_begin_locked).
//
// A full table takes no more, and then the barrier comes although nothing overlaps. Up to 0.5.95 it had 16 places, two for
// each copy: games that copy a hundred separate pieces a frame got a barrier with every eighth of them (Resident Evil Village
// 17.8 a frame beside 113.7 copies without one, Path of Exile 2 19.0 beside 134.0, Civilization VI 14.0 beside 99.3).
//
// No Vulkan here: tests/test_metal_logic/xfer_ranges_test.cpp runs it on a PC. All zero is an empty table: a command buffer
// is made of zeroed memory.
#pragma once

#include <cstdint>

namespace machlator::gfx::metal {

struct XferRanges {
    static constexpr uint32_t kMost = 64;  // copies in one run
    struct Range {
        uint64_t begin, end;  // begin == end: nothing
        bool touches(const Range& o) const { return begin < end && o.begin < o.end && begin < o.end && o.begin < end; }
    };

    // Whether a copy reading `rd` and writing `wr` may run beside those noted.
    bool takes(const Range& rd, const Range& wr) const {
        if (n_read == kMost || n_written == kMost) return false;
        for (uint32_t i = 0; i < n_written; ++i) {
            if (wr.touches(written[i]) || rd.touches(written[i])) return false;
        }
        for (uint32_t i = 0; i < n_read; ++i) {
            if (wr.touches(read[i])) return false;
        }
        return true;
    }
    // After takes(), or after clear().
    void add(const Range& rd, const Range& wr) {
        if (rd.begin < rd.end) read[n_read++] = rd;
        if (wr.begin < wr.end) written[n_written++] = wr;
    }
    void clear() { n_read = n_written = 0; }

    uint32_t n_read = 0, n_written = 0;
    Range read[kMost], written[kMost];
};

}  // namespace machlator::gfx::metal
