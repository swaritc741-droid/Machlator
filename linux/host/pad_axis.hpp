#pragma once

#include <algorithm>
#include <cstdint>

namespace machlator::linux_host {

// SDL scales a stick that rests at 0 to -1, so every frame said that the sticks were in use, and a game that changes between mouse
// and controller by itself (Path of Exile 2) went back to the controller right after each touch.
constexpr int kStickRest = 128;

inline float stick_axis(int16_t v) {
    if (v >= -kStickRest && v <= kStickRest) return 0.0f;
    return std::max(-1.0f, static_cast<float>(v) / 32767.0f);
}

inline float trigger_axis(int16_t v) { return std::max(0.0f, static_cast<float>(v) / 32767.0f); }

}  // namespace machlator::linux_host
