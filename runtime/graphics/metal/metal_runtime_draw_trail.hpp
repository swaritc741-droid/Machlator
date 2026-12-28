#pragma once

// Draw trail without the GPU's buffer markers (metal_runtime_diag_trail.inl): which passes have each of their draws put into a
// render pass of its own, and all the command buffers a GPU stopped in. Without Vulkan, tested on the PC
// (tests/test_metal_logic/draw_trail_test.cpp).

#include <cstddef>
#include <cstdint>
#include <vector>

#include "draw_trail.hpp"

namespace machlator::gfx::metal::draw_trail {

// Of a pass the trail wants to take apart, and may: its colours and its depth are all stored, so that it can be ended and gone
// on with after every draw. Two colours or more: the passes a world's materials are drawn in. The thousands of draws into
// shadow maps have none, and a full-screen pass is one draw that the pass before or after it names.
struct PassKind {
    uint32_t colours = 0;
    bool kept = false;     // all of its attachments are stored
    bool special = false;  // parallel, probed, with queries, or with work behind its end
};
enum class Apart { kNo, kNotKept, kYes };
constexpr Apart take_apart(const PassKind& p) {
    if (p.colours < 2 || p.special) return Apart::kNo;
    return p.kept ? Apart::kYes : Apart::kNotKept;
}

// The command buffers the GPU stopped in, in the order it ran them, `most` at the most. A kernel driver that throws the rest of
// a hung submission away goes on with the next one (KGSL): several of them lack numbers, and the ones behind the last hang have
// not begun, which looks the same (nothing arrived).
inline std::vector<Stop> find_stops(const std::vector<Mark>& all, size_t most) {
    std::vector<Stop> out;
    std::vector<Mark> rest = all;
    while (out.size() < most) {
        Stop s = find_stop(rest);
        if (s.marks.empty()) break;
        const uint64_t submit = s.marks.front().submit;
        std::erase_if(rest, [&](const Mark& m) { return m.submit == submit; });
        out.push_back(std::move(s));
    }
    return out;
}

// What the GPU was given for an indirect draw, copied by the GPU itself in front of the draw. kNotCopied in every word: the copy
// did not run.
inline constexpr uint32_t kArgWords = 5;
inline constexpr uint32_t kNotCopied = 0xFEE1DEADu;
constexpr bool copied(const uint32_t (&a)[kArgWords]) {
    for (const uint32_t v : a) {
        if (v != kNotCopied) return true;
    }
    return false;
}

}  // namespace machlator::gfx::metal::draw_trail
