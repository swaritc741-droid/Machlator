#pragma once

// A recorded picture on its way from the GPU's buffer (NV12, metal_runtime_recorder.inl) into the video encoder's own
// (game_recorder.cpp). No Android here (tests/test_audio/recorder_time_test.cpp).

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace machlator::media {

// How much of a picture's width and height Android's own H.264 encoder takes (its table, media_codecs_sw.xml): 2048 pixels
// a side, 8192 blocks of 16x16. 1: all of it.
inline double processor_share(uint32_t width, uint32_t height) {
    const auto fits = [&](double k) {
        const auto w = static_cast<uint32_t>(width * k + 0.5), h = static_cast<uint32_t>(height * k + 0.5);
        return std::max(w, h) <= 2048 && ((w + 15) / 16) * ((h + 15) / 16) <= 8192;
    };
    double k = 1.0;
    while (k > 0.05 && !fits(k)) k -= 0.005;
    return k;
}

// How an encoder wants a 4:2:0 picture in memory.
struct PictureLayout {
    uint32_t width = 0, height = 0;  // even
    uint32_t row = 0;                // bytes from one line of luma to the next
    uint32_t rows = 0;               // lines of luma, those past `height` included, before the colour begins
    bool planar = false;             // I420 (a plane of Cb, a plane of Cr, rows half as long) and not NV12

    bool valid() const { return width && height && !((width | height) & 1) && row >= width && rows >= height && !(planar && (row & 1)); }
    size_t bytes() const { return static_cast<size_t>(row) * rows * 3 / 2; }
    // Up to the picture's last pixel: some encoders give a buffer without the rest of the last line.
    size_t least_bytes() const {
        const size_t luma = static_cast<size_t>(row) * rows;
        if (!planar) return luma + static_cast<size_t>(row) * (height / 2 - 1) + width;
        return luma + static_cast<size_t>(row / 2) * (rows / 2) + static_cast<size_t>(row / 2) * (height / 2 - 1) + width / 2;
    }
};

// `from`: NV12, `from_row` bytes a line, the colour right after `to.height` lines.
inline void put_picture(const uint8_t* from, uint32_t from_row, const PictureLayout& to, uint8_t* out) {
    for (uint32_t y = 0; y < to.height; ++y) std::memcpy(out + static_cast<size_t>(y) * to.row, from + static_cast<size_t>(y) * from_row, to.width);
    const uint8_t* const colour = from + static_cast<size_t>(to.height) * from_row;
    uint8_t* const out_colour = out + static_cast<size_t>(to.rows) * to.row;
    if (!to.planar) {
        for (uint32_t y = 0; y < to.height / 2; ++y) {
            std::memcpy(out_colour + static_cast<size_t>(y) * to.row, colour + static_cast<size_t>(y) * from_row, to.width);
        }
        return;
    }
    const uint32_t half = to.row / 2;
    uint8_t* const out_cr = out_colour + static_cast<size_t>(half) * (to.rows / 2);
    for (uint32_t y = 0; y < to.height / 2; ++y) {
        const uint8_t* const c = colour + static_cast<size_t>(y) * from_row;
        uint8_t* const cb = out_colour + static_cast<size_t>(y) * half;
        uint8_t* const cr = out_cr + static_cast<size_t>(y) * half;
        for (uint32_t x = 0; x < to.width / 2; ++x) {
            cb[x] = c[x * 2];
            cr[x] = c[x * 2 + 1];
        }
    }
}

}  // namespace machlator::media