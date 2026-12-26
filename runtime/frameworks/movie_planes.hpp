#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace machlator::frameworks {

// One plane of a decoder's image as the image reader hands it out.
struct MoviePlane {
    const uint8_t* at = nullptr;
    int64_t length = 0;     // bytes the system says there are; 0 = not said
    int32_t row = 0;        // from one row to the next
    int32_t pixel = 0;      // from one value to the next in a row
};

// Whether a w x h picture (even sizes) lies in these three planes as plain rows. null: it does, else why not.
//
// Samsung's decoder on an Exynos 1580 gives its own compressed layout under the name of the ordinary one: 7680 bytes a row
// for a picture of 1920 (its blocks of 128 bytes, 60 beside each other), no brightness values in them, and memory for fewer
// rows than the picture has, so reading it as rows ended the game (issue 188: Resident Evil Village's first movie). An
// ordinary row is the picture's width, rounded up for the hardware.
inline const char* movie_planes_unreadable(const MoviePlane (&p)[3], int w, int h) {
    if (w < 2 || h < 2) return "no size";
    for (const MoviePlane& plane : p) {
        if (!plane.at) return "a plane without memory";
    }
    if (p[0].pixel != 1) return "the brightness values do not follow each other";
    if (p[0].row < w) return "rows shorter than the picture";
    if (p[0].row > std::max(2 * w, w + 1024)) return "rows far longer than the picture: not plain rows, a compressed layout";
    const int64_t luma = static_cast<int64_t>(p[0].row) * (h - 1) + w;
    if (p[0].length > 0 && p[0].length < luma) return "less memory than rows";
    for (int i = 1; i < 3; ++i) {
        if (p[i].pixel != 1 && p[i].pixel != 2) return "colour values in an unknown order";
        const int64_t row = static_cast<int64_t>(w / 2 - 1) * p[i].pixel + 1;
        if (p[i].row < row) return "colour rows shorter than the picture";
        if (p[i].length > 0 && p[i].length < static_cast<int64_t>(p[i].row) * (h / 2 - 1) + row) return "less memory than colour rows";
        if (p[i].at > p[0].at && p[i].at - p[0].at < luma) return "the colours begin inside the brightness rows";
    }
    return nullptr;
}

}  // namespace machlator::frameworks
