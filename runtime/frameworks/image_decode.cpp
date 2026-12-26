#include "image_decode.hpp"

#include <dlfcn.h>

#include <algorithm>
#include <csetjmp>
#include <cstring>

#ifdef __ANDROID__
#include <android/bitmap.h>
#include <android/imagedecoder.h>
#endif

namespace machlator::frameworks::img {
namespace {

uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
bool is_png(const uint8_t* b, size_t n) { return n >= 33 && std::memcmp(b, "\x89PNG\r\n\x1a\n", 8) == 0 && std::memcmp(b + 12, "IHDR", 4) == 0; }
Pixels room(size_t bytes) { return Pixels(static_cast<uint8_t*>(std::malloc(bytes))); }

template <typename Fn>
bool find(void* lib, const char* name, Fn& fn) {
    fn = reinterpret_cast<Fn>(::dlsym(lib, name));
    return fn != nullptr;
}

#ifdef __ANDROID__

struct AndroidDecoder {
    decltype(&AImageDecoder_createFromBuffer) create = nullptr;
    decltype(&AImageDecoder_delete) destroy = nullptr;
    decltype(&AImageDecoder_getHeaderInfo) header = nullptr;
    decltype(&AImageDecoderHeaderInfo_getWidth) width = nullptr;
    decltype(&AImageDecoderHeaderInfo_getHeight) height = nullptr;
    decltype(&AImageDecoder_setAndroidBitmapFormat) set_format = nullptr;
    decltype(&AImageDecoder_setUnpremultipliedRequired) set_straight_alpha = nullptr;
    decltype(&AImageDecoder_decodeImage) decode = nullptr;
    bool ok = false;
};
const AndroidDecoder& android_decoder() {
    static const AndroidDecoder api = [] {
        AndroidDecoder a;
        if (void* h = ::dlopen("libjnigraphics.so", RTLD_NOW | RTLD_LOCAL)) {
            a.ok = find(h, "AImageDecoder_createFromBuffer", a.create) && find(h, "AImageDecoder_delete", a.destroy) &&
                   find(h, "AImageDecoder_getHeaderInfo", a.header) && find(h, "AImageDecoderHeaderInfo_getWidth", a.width) &&
                   find(h, "AImageDecoderHeaderInfo_getHeight", a.height) &&
                   find(h, "AImageDecoder_setAndroidBitmapFormat", a.set_format) &&
                   find(h, "AImageDecoder_setUnpremultipliedRequired", a.set_straight_alpha) &&
                   find(h, "AImageDecoder_decodeImage", a.decode);
        }
        return a;
    }();
    return api;
}

// The colours stay those of the file: without AImageDecoder_setDataSpace nothing is converted.
Pixels decode_android(const uint8_t* file, size_t n, const PixelLayout& want, std::string* why) {
    const AndroidDecoder& api = android_decoder();
    AImageDecoder* d = nullptr;
    if (!api.ok || api.create(file, n, &d) != ANDROID_IMAGE_DECODER_SUCCESS || !d) {
        *why = api.ok ? "not a picture Android reads" : "no AImageDecoder";
        return nullptr;
    }
    const std::unique_ptr<AImageDecoder, decltype(api.destroy)> gone(d, api.destroy);
    const AImageDecoderHeaderInfo* const info = api.header(d);
    // A JPEG turned by its EXIF data comes out turned here, and as it lies in the file on a Mac.
    if (static_cast<uint32_t>(api.width(info)) != want.width || static_cast<uint32_t>(api.height(info)) != want.height) {
        *why = "another size than in its header";
        return nullptr;
    }
    const size_t row = size_t{want.width} * 4;
    Pixels px = room(row * want.height);
    if (!px || api.set_format(d, ANDROID_BITMAP_FORMAT_RGBA_8888) != ANDROID_IMAGE_DECODER_SUCCESS ||
        api.set_straight_alpha(d, true) != ANDROID_IMAGE_DECODER_SUCCESS ||
        api.decode(d, px.get(), row, row * want.height) != ANDROID_IMAGE_DECODER_SUCCESS) {
        *why = px ? "damaged" : "no memory";
        return nullptr;
    }
    return to_layout(std::move(px), 4, want);
}

#else  // libpng16 and libjpeg, by the parts of their public ABI used here

// png_image of libpng 1.6's simplified interface.
struct PngImage {
    void* opaque;
    uint32_t version;  // 1
    uint32_t width, height;
    uint32_t format;  // of the pixels asked for: samples - 1 is grey, grey and alpha, RGB, RGBA, 8 bits each
    uint32_t flags, colormap_entries, warning_or_error;
    char message[64];
};
static_assert(sizeof(PngImage) == 104 && offsetof(PngImage, message) == 36);

struct PngApi {
    int (*begin)(PngImage*, const void*, size_t) = nullptr;
    int (*finish)(PngImage*, const void*, void*, int32_t, void*) = nullptr;
    void (*free)(PngImage*) = nullptr;
    bool ok = false;
};
const PngApi& png_api() {
    static const PngApi api = [] {
        PngApi a;
        if (void* h = ::dlopen("libpng16.so.16", RTLD_NOW | RTLD_LOCAL)) {
            a.ok = find(h, "png_image_begin_read_from_memory", a.begin) && find(h, "png_image_finish_read", a.finish) &&
                   find(h, "png_image_free", a.free);
        }
        return a;
    }();
    return api;
}

Pixels decode_png(const uint8_t* file, size_t n, const PixelLayout& want, std::string* why) {
    const PngApi& api = png_api();
    if (!api.ok) {
        *why = "no libpng16.so.16";
        return nullptr;
    }
    PngImage image{};
    image.version = 1;
    Pixels px;
    if (api.begin(&image, file, n) && image.width == want.width && image.height == want.height) {
        px = room(size_t{want.width} * want.height * want.samples);
        image.format = want.samples - 1;
        image.flags |= 4;  // PNG_IMAGE_FLAG_16BIT_sRGB: without it 16 bits are taken for linear light and come out far brighter
        if (px && !api.finish(&image, nullptr, px.get(), 0 /* rows without a gap */, nullptr)) px.reset();
    }
    if (!px) *why = image.message[0] ? image.message : "no memory";
    api.free(&image);
    return px ? to_layout(std::move(px), want.samples, want) : nullptr;
}

// jpeg_decompress_struct up to the last field used here: so far it is the same in both versions of the library. What follows
// is the library's; jpeg_CreateDecompress compares the size it is told with its own.
struct JpegDecompress {
    void *err, *mem, *progress, *client_data;
    int is_decompressor, global_state;
    void* src;
    uint32_t image_width, image_height;
    int num_components, jpeg_color_space, out_color_space;
    unsigned scale_num, scale_denom;
    double output_gamma;
    int buffered_image, raw_data_out, dct_method, do_fancy_upsampling, do_block_smoothing, quantize_colors, dither_mode,
        two_pass_quantize, desired_number_of_colors, enable_1pass_quant, enable_external_quant, enable_2pass_quant;
    uint32_t output_width, output_height;
    int out_color_components, output_components, rec_outbuf_height, actual_number_of_colors;
    void* colormap;
    uint32_t output_scanline;
    uint8_t rest[656 - 172];
};
static_assert(sizeof(JpegDecompress) == 656 && offsetof(JpegDecompress, output_width) == 136 &&
              offsetof(JpegDecompress, output_scanline) == 168);
constexpr int kJpegGrey = 1, kJpegRgb = 2;  // J_COLOR_SPACE

struct JpegErrors {  // jpeg_error_mgr
    void (*error_exit)(JpegDecompress*);
    void (*emit_message)(JpegDecompress*, int);
    void (*output_message)(JpegDecompress*);
    void (*format_message)(JpegDecompress*, char*);
    uint8_t rest[168 - 32];
};

struct JpegApi {
    int version = 0;      // JPEG_LIB_VERSION; 0: no library
    size_t whole = 0;     // sizeof(jpeg_decompress_struct) in it
    void* (*std_error)(JpegErrors*) = nullptr;
    void (*create)(JpegDecompress*, int, size_t) = nullptr;
    void (*destroy)(JpegDecompress*) = nullptr;
    void (*mem_src)(JpegDecompress*, const unsigned char*, unsigned long) = nullptr;
    int (*read_header)(JpegDecompress*, int) = nullptr;
    int (*start)(JpegDecompress*) = nullptr;
    unsigned (*read_scanlines)(JpegDecompress*, uint8_t**, unsigned) = nullptr;
};
const JpegApi& jpeg_api() {
    static const JpegApi api = [] {
        struct { const char* file; int version; size_t whole; } const kLibraries[] = {{"libjpeg.so.62", 62, 632}, {"libjpeg.so.8", 80, 656}};
        for (const auto& l : kLibraries) {
            JpegApi a;
            void* const h = ::dlopen(l.file, RTLD_NOW | RTLD_LOCAL);
            if (h && find(h, "jpeg_std_error", a.std_error) && find(h, "jpeg_CreateDecompress", a.create) &&
                find(h, "jpeg_destroy_decompress", a.destroy) && find(h, "jpeg_mem_src", a.mem_src) &&
                find(h, "jpeg_read_header", a.read_header) && find(h, "jpeg_start_decompress", a.start) &&
                find(h, "jpeg_read_scanlines", a.read_scanlines)) {
                a.version = l.version;
                a.whole = l.whole;
                return a;
            }
        }
        return JpegApi{};
    }();
    return api;
}

Pixels decode_jpeg(const uint8_t* file, size_t n, const PixelLayout& want, std::string* why) {
    const JpegApi& api = jpeg_api();
    if (api.version == 0 || (want.samples != 1 && want.samples != 3) || want.bits != 8) {
        *why = api.version == 0 ? "no libjpeg.so.62 or libjpeg.so.8" : "neither grey nor RGB with 8 bits";
        return nullptr;
    }
    // An error leaves the library with longjmp: all that changes on the way lives here, not in local variables.
    struct Run {
        JpegErrors err;  // first: error_exit finds the rest by it
        JpegDecompress c;
        std::jmp_buf jump;
        char text[200];  // JMSG_LENGTH_MAX
        bool whole;
    };
    const std::unique_ptr<Run> run(new Run{});
    Pixels px = room(want.bytes());
    if (!px) {
        *why = "no memory";
        return nullptr;
    }
    run->c.err = api.std_error(&run->err);
    run->err.error_exit = +[](JpegDecompress* c) {
        Run* const r = static_cast<Run*>(c->err);
        r->err.format_message(c, r->text);
        std::longjmp(r->jump, 1);
    };
    run->err.emit_message = +[](JpegDecompress*, int) {};  // warnings: a file cut short is grey from there on, as elsewhere
    if (setjmp(run->jump) == 0) {
        JpegDecompress& c = run->c;
        api.create(&c, api.version, api.whole);
        api.mem_src(&c, file, static_cast<unsigned long>(n));
        api.read_header(&c, 1);
        c.out_color_space = want.samples == 1 ? kJpegGrey : kJpegRgb;
        if (c.num_components == static_cast<int>(want.samples) && c.image_width == want.width && c.image_height == want.height) {
            api.start(&c);
            while (c.output_components == c.num_components && c.output_width == want.width && c.output_scanline < want.height) {
                uint8_t* row = px.get() + size_t{c.output_scanline} * want.width * want.samples;
                if (api.read_scanlines(&c, &row, 1) != 1) break;
            }
            run->whole = c.output_scanline == want.height;
        }
    }
    api.destroy(&run->c);
    if (!run->whole) {
        *why = run->text[0] ? run->text : "another picture than in its header";
        px.reset();
    }
    return px;
}

#endif

}  // namespace

bool read_png_layout(const uint8_t* file, size_t n, PixelLayout* out) {
    if (!file || !is_png(file, n)) return false;
    *out = {};
    out->width = be32(file + 16);
    out->height = be32(file + 20);
    out->bits = file[24] == 16 ? 16 : 8;
    bool beside = false;  // a tRNS chunk: it comes before the pixels
    for (size_t at = 8; n - at >= 12;) {
        const size_t len = be32(file + at);
        const uint8_t* const type = file + at + 4;
        beside = std::memcmp(type, "tRNS", 4) == 0;
        if (beside || std::memcmp(type, "IDAT", 4) == 0 || len > n - at - 12) break;
        at += 12 + len;
    }
    switch (file[25]) {  // the colour type
        case 0: out->samples = beside ? 2 : 1; break;
        case 2:
        case 3: out->samples = beside ? 4 : 3; break;
        case 4: out->samples = 2; break;
        case 6: out->samples = 4; break;
        default: return false;
    }
    return out->width != 0 && out->height != 0;
}

Pixels to_layout(Pixels px, uint32_t has, const PixelLayout& want) {
    if (!px || (has == want.samples && want.bits == 8)) return px;
    const uint32_t samples = want.samples;
    const size_t count = size_t{want.width} * want.height;
    const uint32_t alpha_from = has == 4 && samples == 2 ? 3 : 1;  // grey and alpha out of RGBA
    const uint8_t* in = px.get();
    if (want.bits == 8) {
        // Fewer samples than there are: written over what was read already.
        uint8_t* out = px.get();
        for (size_t i = 0; i < count; ++i, in += has, out += samples) {
            out[0] = in[0];
            if (samples == 2) out[1] = in[alpha_from];
            if (samples == 3) out[1] = in[1], out[2] = in[2];
        }
        if (void* less = std::realloc(px.get(), want.bytes())) {
            px.release();
            px.reset(static_cast<uint8_t*>(less));
        }
        return px;
    }
    Pixels wide = room(want.bytes());
    if (!wide) return nullptr;
    uint8_t* out = wide.get();
    for (size_t i = 0; i < count; ++i, in += has) {
        for (uint32_t s = 0; s < samples; ++s, out += 2) {
            const uint16_t v = static_cast<uint16_t>(in[s == 1 && samples == 2 ? alpha_from : s] * 257);  // 255 -> 65535
            std::memcpy(out, &v, 2);
        }
    }
    return wide;
}

Pixels decode_image(const uint8_t* file, size_t n, const PixelLayout& want, std::string* why) {
    // Sides beyond 65535 are in no picture of a game; below, no product here leaves 64 bits.
    if (!file || want.width == 0 || want.height == 0 || std::max(want.width, want.height) > 65535 || want.samples == 0 ||
        want.samples > 4 || (want.bits != 8 && want.bits != 16)) {
        *why = "not a layout pixels are kept in";
        return nullptr;
    }
#ifdef __ANDROID__
    return decode_android(file, n, want, why);
#else
    if (is_png(file, n)) return decode_png(file, n, want, why);
    if (n >= 2 && file[0] == 0xFF && file[1] == 0xD8) return decode_jpeg(file, n, want, why);
    *why = "neither a PNG nor a JPEG";
    return nullptr;
#endif
}

#ifdef __ANDROID__
bool can_decode_png() { return android_decoder().ok; }
bool can_decode_jpeg() { return android_decoder().ok; }
#else
bool can_decode_png() { return png_api().ok; }
bool can_decode_jpeg() { return jpeg_api().version != 0; }
#endif

}  // namespace machlator::frameworks::img
