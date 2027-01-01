#pragma once

// _CGWindowLevelForKey, without CoreGraphics: tested against a Mac's own answers (tests/test_frameworks).

#include <cstdint>
#include <iterator>

namespace machlator::frameworks::old_mac_logic {

inline int32_t window_level(int32_t key) {
    // CGWindowLevel.h, by CGWindowLevelKey
    static constexpr int32_t levels[] = {INT32_MIN, INT32_MIN + 5, INT32_MIN + 25, -20, 0, 3, 3, 20, 24, 25, 8, 101,
                                         500, 1000, INT32_MAX - 16, 102, 200, 19, INT32_MIN + 45, INT32_MAX - 17, 1500};
    return key >= 0 && key < static_cast<int32_t>(std::size(levels)) ? levels[key] : 0;
}

}  // namespace machlator::frameworks::old_mac_logic
