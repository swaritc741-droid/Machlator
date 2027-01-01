#pragma once

// The exact-match decision of the old display-mode API, without the objects around it (tests/test_frameworks).

#include <cstdint>

namespace machlator::frameworks::old_mac_logic {

struct DisplayModeValues {
    uint64_t width, height, bits_per_pixel;
    double refresh_rate;
};

inline bool display_mode_exact(const DisplayModeValues& mode,
                               uint64_t width, uint64_t height, uint64_t bits_per_pixel,
                               double refresh_rate, bool use_refresh_rate) {
    return mode.width == width && mode.height == height && mode.bits_per_pixel == bits_per_pixel &&
           (!use_refresh_rate || mode.refresh_rate == refresh_rate);
}

}  // namespace machlator::frameworks::old_mac_logic
