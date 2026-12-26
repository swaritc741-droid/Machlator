#pragma once

// The pixels of a PNG or JPEG file for AppKit's NSBitmapImageRep (frameworks_appkit_extra.inl). The system's own decoders do
// the work, opened when the first picture is read: AImageDecoder on Android (GIF and BMP too), libpng16 and libjpeg elsewhere.
// Nothing links them. tests/test_frameworks/image_decode_test.cpp runs the Linux side.

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>

namespace machlator::frameworks::img {

struct FreePixels {
    void operator()(uint8_t* p) const { std::free(p); }
};
using Pixels = std::unique_ptr<uint8_t, FreePixels>;  // from malloc

// Rows from the top, one right after the other; alpha is not multiplied into the colours, as in the file.
struct PixelLayout {
    uint32_t width = 0, height = 0;
    uint32_t samples = 0;  // 1 grey, 2 grey and alpha, 3 RGB, 4 RGBA
    uint32_t bits = 8;     // of one sample: 8 or 16 (in the machine's byte order)
    size_t bytes() const { return size_t{width} * height * samples * (bits / 8); }
};

// The layout AppKit gives a PNG's pixels: a palette becomes RGB, fewer than 8 bits become 8, and transparency kept beside the
// pixels (a tRNS chunk) becomes an alpha channel. Read from the file's first chunks. false: not a PNG.
bool read_png_layout(const uint8_t* file, size_t n, PixelLayout* out);

// The picture in exactly `want`, the layout its header was read as: a program asks for samples and bytes a row before it asks
// for the pixels. Null, with the reason in `why`: damaged, of another size, a kind this system cannot read, no memory.
Pixels decode_image(const uint8_t* file, size_t n, const PixelLayout& want, std::string* why);

// Pixels of 8 bits with `has` samples, those of `want` or RGBA, in the layout `want`.
Pixels to_layout(Pixels px, uint32_t has, const PixelLayout& want);

// Whether this system has a decoder for them (for the tests).
bool can_decode_png();
bool can_decode_jpeg();

}  // namespace machlator::frameworks::img
