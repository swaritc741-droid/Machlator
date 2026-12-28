// The NDK media API on the Linux host, on FFmpeg 8 (libavformat 62, libavcodec 62, libavutil 60, libswresample 6),
// opened at run time.
//
// runtime/frameworks/av_media.cpp plays a game's movies (AVPlayer) through AMediaExtractor / AMediaCodec / AImageReader.
// Extractor and decoders are FFmpeg's: the extractor hands out FFmpeg packets and keeps the stream's parameters in the
// track format, so the decoder made from that format reads them as they are (an MP4's H.264 stays AVCC). Pictures come
// out as byte buffers (I420 or NV12) and sound as float PCM; AImageReader is refused, which is the runtime's own path to
// byte buffers. The package carries a decode-only build of them in lib/; without the libraries every source is refused
// and a movie ends at once, as it did before.
#include <dlfcn.h>
#include <media/NdkImageReader.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaDataSource.h>
#include <media/NdkMediaExtractor.h>
#include <media/NdkMediaFormat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <type_traits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/mathematics.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

namespace {

struct Ff {
    decltype(&avformat_alloc_context) alloc_format = nullptr;
    decltype(&avformat_open_input) open_input = nullptr;
    decltype(&avformat_find_stream_info) find_stream_info = nullptr;
    decltype(&avformat_close_input) close_input = nullptr;
    decltype(&av_read_frame) read_frame = nullptr;
    decltype(&av_seek_frame) seek_frame = nullptr;
    decltype(&avio_alloc_context) avio_alloc = nullptr;
    decltype(&avio_context_free) avio_free = nullptr;
    decltype(&avcodec_find_decoder) find_decoder = nullptr;
    decltype(&avcodec_alloc_context3) alloc_codec = nullptr;
    decltype(&avcodec_free_context) free_codec = nullptr;
    decltype(&avcodec_parameters_to_context) par_to_ctx = nullptr;
    decltype(&avcodec_parameters_alloc) par_alloc = nullptr;
    decltype(&avcodec_parameters_copy) par_copy = nullptr;
    decltype(&avcodec_parameters_free) par_free = nullptr;
    decltype(&avcodec_open2) open_codec = nullptr;
    decltype(&avcodec_send_packet) send_packet = nullptr;
    decltype(&avcodec_receive_frame) receive_frame = nullptr;
    decltype(&avcodec_flush_buffers) flush = nullptr;
    decltype(&av_packet_alloc) packet_alloc = nullptr;
    decltype(&av_packet_free) packet_free = nullptr;
    decltype(&av_packet_unref) packet_unref = nullptr;
    decltype(&av_new_packet) new_packet = nullptr;
    decltype(&av_frame_alloc) frame_alloc = nullptr;
    decltype(&av_frame_free) frame_free = nullptr;
    decltype(&av_frame_unref) frame_unref = nullptr;
    decltype(&av_malloc) malloc = nullptr;
    decltype(&av_free) free = nullptr;
    decltype(&av_rescale_q) rescale_q = nullptr;
    decltype(&av_dict_get) dict_get = nullptr;
    decltype(&av_get_pix_fmt_name) pix_fmt_name = nullptr;
    decltype(&swr_alloc_set_opts2) swr_alloc = nullptr;
    decltype(&swr_init) swr_init = nullptr;
    decltype(&swr_convert) swr_convert = nullptr;
    decltype(&swr_free) swr_free = nullptr;
    // libswscale.so.9, for pictures that are not 4:2:0 already; optional.
    decltype(&sws_getCachedContext) sws_get = nullptr;
    decltype(&sws_scale) sws_scale = nullptr;
    decltype(&sws_freeContext) sws_free = nullptr;
    bool ok = false;
};

const Ff& ff() {
    static Ff f;
    static std::once_flag once;
    std::call_once(once, [] {
        // The package's own build in lib/ beside the runtime first (linux/build_linux.py), then the system's. They are
        // opened dependencies first: each library's own needs are then met by the copies already loaded.
        static const std::string shipped = [] {
            char exe[4096];
            const ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
            if (n <= 0) return std::string();
            const std::string path(exe, static_cast<size_t>(n));
            const size_t slash = path.rfind('/');
            return slash == std::string::npos ? std::string() : path.substr(0, slash) + "/lib/";
        }();
        auto load = [](const char* name) -> void* {
            if (!shipped.empty()) {
                if (void* h = dlopen((shipped + name).c_str(), RTLD_NOW | RTLD_LOCAL)) return h;
            }
            return dlopen(name, RTLD_NOW | RTLD_LOCAL);
        };
        void* util = load("libavutil.so.60");
        void* swr = load("libswresample.so.6");
        void* codec = load("libavcodec.so.62");
        void* fmt = load("libavformat.so.62");
        if (!fmt || !codec || !util || !swr) {
            std::fprintf(stderr, "machlator: movies need FFmpeg 8 (libavformat.so.62, libavcodec.so.62, libavutil.so.60, "
                                 "libswresample.so.6): %s; movies are skipped\n", dlerror());
            return;
        }
        bool all = true;
        auto sym = [&](void* lib, auto& slot, const char* name) {
            slot = reinterpret_cast<std::remove_reference_t<decltype(slot)>>(dlsym(lib, name));
            if (!slot) {
                std::fprintf(stderr, "machlator: FFmpeg has no %s; movies are skipped\n", name);
                all = false;
            }
        };
        sym(fmt, f.alloc_format, "avformat_alloc_context");
        sym(fmt, f.open_input, "avformat_open_input");
        sym(fmt, f.find_stream_info, "avformat_find_stream_info");
        sym(fmt, f.close_input, "avformat_close_input");
        sym(fmt, f.read_frame, "av_read_frame");
        sym(fmt, f.seek_frame, "av_seek_frame");
        sym(fmt, f.avio_alloc, "avio_alloc_context");
        sym(fmt, f.avio_free, "avio_context_free");
        sym(codec, f.find_decoder, "avcodec_find_decoder");
        sym(codec, f.alloc_codec, "avcodec_alloc_context3");
        sym(codec, f.free_codec, "avcodec_free_context");
        sym(codec, f.par_to_ctx, "avcodec_parameters_to_context");
        sym(codec, f.par_alloc, "avcodec_parameters_alloc");
        sym(codec, f.par_copy, "avcodec_parameters_copy");
        sym(codec, f.par_free, "avcodec_parameters_free");
        sym(codec, f.open_codec, "avcodec_open2");
        sym(codec, f.send_packet, "avcodec_send_packet");
        sym(codec, f.receive_frame, "avcodec_receive_frame");
        sym(codec, f.flush, "avcodec_flush_buffers");
        sym(codec, f.packet_alloc, "av_packet_alloc");
        sym(codec, f.packet_free, "av_packet_free");
        sym(codec, f.packet_unref, "av_packet_unref");
        sym(codec, f.new_packet, "av_new_packet");
        sym(util, f.frame_alloc, "av_frame_alloc");
        sym(util, f.frame_free, "av_frame_free");
        sym(util, f.frame_unref, "av_frame_unref");
        sym(util, f.malloc, "av_malloc");
        sym(util, f.free, "av_free");
        sym(util, f.rescale_q, "av_rescale_q");
        sym(util, f.dict_get, "av_dict_get");
        sym(util, f.pix_fmt_name, "av_get_pix_fmt_name");
        sym(swr, f.swr_alloc, "swr_alloc_set_opts2");
        sym(swr, f.swr_init, "swr_init");
        sym(swr, f.swr_convert, "swr_convert");
        sym(swr, f.swr_free, "swr_free");
        if (void* sws = load("libswscale.so.9")) {
            f.sws_get = reinterpret_cast<decltype(f.sws_get)>(dlsym(sws, "sws_getCachedContext"));
            f.sws_scale = reinterpret_cast<decltype(f.sws_scale)>(dlsym(sws, "sws_scale"));
            f.sws_free = reinterpret_cast<decltype(f.sws_free)>(dlsym(sws, "sws_freeContext"));
            if (!f.sws_get || !f.sws_scale || !f.sws_free) f.sws_get = nullptr;
        }
        f.ok = all;
    });
    return f;
}

constexpr AVRational kMicros{1, 1000000};

struct Mime {
    AVCodecID id;
    const char* mime;
};
constexpr Mime kMimes[] = {
    {AV_CODEC_ID_H264, "video/avc"},        {AV_CODEC_ID_HEVC, "video/hevc"},
    {AV_CODEC_ID_VP8, "video/x-vnd.on2.vp8"}, {AV_CODEC_ID_VP9, "video/x-vnd.on2.vp9"},
    {AV_CODEC_ID_AV1, "video/av01"},        {AV_CODEC_ID_MPEG4, "video/mp4v-es"},
    {AV_CODEC_ID_MPEG2VIDEO, "video/mpeg2"}, {AV_CODEC_ID_PRORES, "video/prores"},
    {AV_CODEC_ID_AAC, "audio/mp4a-latm"},   {AV_CODEC_ID_MP3, "audio/mpeg"},
    {AV_CODEC_ID_OPUS, "audio/opus"},       {AV_CODEC_ID_VORBIS, "audio/vorbis"},
    {AV_CODEC_ID_FLAC, "audio/flac"},       {AV_CODEC_ID_AC3, "audio/ac3"},
    {AV_CODEC_ID_EAC3, "audio/eac3"},       {AV_CODEC_ID_ALAC, "audio/alac"},
};

std::string mime_of(const AVCodecParameters* p) {
    for (const Mime& m : kMimes) {
        if (m.id == p->codec_id) return m.mime;
    }
    if (p->codec_type == AVMEDIA_TYPE_AUDIO) {
        return "audio/x-ffmpeg-" + std::to_string(static_cast<int>(p->codec_id));
    }
    return (p->codec_type == AVMEDIA_TYPE_VIDEO ? "video/x-ffmpeg-" : "application/x-ffmpeg-") +
           std::to_string(static_cast<int>(p->codec_id));
}

AVCodecID id_of(const std::string& mime) {
    for (const Mime& m : kMimes) {
        if (mime == m.mime) return m.id;
    }
    for (const char* prefix : {"video/x-ffmpeg-", "audio/x-ffmpeg-"}) {
        if (mime.rfind(prefix, 0) == 0) return static_cast<AVCodecID>(std::atoi(mime.c_str() + std::strlen(prefix)));
    }
    return AV_CODEC_ID_NONE;
}

// A stream's parameters, shared by the track formats and decoders made from them.
struct Params {
    AVCodecParameters* p = nullptr;
    AVRational time_base{1, 1000000};
    ~Params() {
        if (p) ff().par_free(&p);
    }
};

}  // namespace

struct AMediaFormat {
    std::map<std::string, std::string> s;
    std::map<std::string, int64_t> i;
    std::map<std::string, float> f;
    std::shared_ptr<Params> params;
    std::string text;
};

struct AMediaDataSource {
    void* userdata = nullptr;
    AMediaDataSourceReadAt read_at = nullptr;
    AMediaDataSourceGetSize get_size = nullptr;
    AMediaDataSourceClose close = nullptr;
};

struct AMediaExtractor {
    AVFormatContext* fmt = nullptr;
    AVIOContext* io = nullptr;
    // Where the custom I/O reads from: a file descriptor and its window, or the game's data source.
    int fd = -1;
    int64_t base = 0, length = -1, pos = 0;
    AMediaDataSource src;
    std::set<int> selected;
    AVPacket* pkt = nullptr;
    bool have = false;

    ~AMediaExtractor() {
        const Ff& f = ff();
        if (pkt) f.packet_free(&pkt);
        if (fmt) f.close_input(&fmt);
        if (io) {
            f.free(io->buffer);
            f.avio_free(&io);
        }
        if (fd >= 0) ::close(fd);
    }
    // The next packet of a selected track into pkt.
    bool load() {
        const Ff& f = ff();
        if (have) f.packet_unref(pkt);
        have = false;
        while (f.read_frame(fmt, pkt) >= 0) {
            if (selected.count(pkt->stream_index)) {
                have = true;
                return true;
            }
            f.packet_unref(pkt);
        }
        return false;
    }
};

struct AMediaCodec {
    AVCodecID id = AV_CODEC_ID_NONE;
    std::string name;
    AVCodecContext* ctx = nullptr;
    AVPacket* pending = nullptr;  // a packet the decoder did not take yet (EAGAIN)
    bool drain_sent = false, ended = false, eos_told = false;
    AVFrame* frame = nullptr;
    bool frame_ready = false, format_told = false;
    std::vector<uint8_t> in, out;
    bool in_taken = false, out_taken = false;
    AMediaFormat out_format;
    SwrContext* swr = nullptr;
    int swr_rate = 0, swr_channels = 0, swr_fmt = -1;
    SwsContext* sws = nullptr;

    ~AMediaCodec() {
        const Ff& f = ff();
        if (sws) f.sws_free(sws);
        if (pending) f.packet_free(&pending);
        if (frame) f.frame_free(&frame);
        if (swr) f.swr_free(&swr);
        if (ctx) f.free_codec(&ctx);
    }
};

namespace {

int io_read(void* opaque, uint8_t* buf, int size) {
    auto* e = static_cast<AMediaExtractor*>(opaque);
    if (e->length >= 0 && e->pos >= e->length) return AVERROR_EOF;
    if (e->length >= 0) size = static_cast<int>(std::min<int64_t>(size, e->length - e->pos));
    ssize_t n;
    if (e->fd >= 0) {
        n = ::pread(e->fd, buf, static_cast<size_t>(size), e->base + e->pos);
    } else {
        n = e->src.read_at(e->src.userdata, e->pos, buf, static_cast<size_t>(size));
    }
    if (n <= 0) return AVERROR_EOF;
    e->pos += n;
    return static_cast<int>(n);
}

int64_t io_seek(void* opaque, int64_t offset, int whence) {
    auto* e = static_cast<AMediaExtractor*>(opaque);
    if (whence & AVSEEK_SIZE) return e->length;
    switch (whence & ~AVSEEK_FORCE) {
        case SEEK_SET: e->pos = offset; break;
        case SEEK_CUR: e->pos += offset; break;
        case SEEK_END:
            if (e->length < 0) return -1;
            e->pos = e->length + offset;
            break;
        default: return -1;
    }
    return e->pos;
}

media_status_t open_extractor(AMediaExtractor* e, const char* url) {
    const Ff& f = ff();
    if (!f.ok) return AMEDIA_ERROR_UNSUPPORTED;
    e->fmt = f.alloc_format();
    if (!url) {
        constexpr int kBuf = 64 * 1024;
        auto* buf = static_cast<uint8_t*>(f.malloc(kBuf));
        e->io = f.avio_alloc(buf, kBuf, 0, e, &io_read, nullptr, &io_seek);
        e->fmt->pb = e->io;
    }
    if (f.open_input(&e->fmt, url ? url : "", nullptr, nullptr) < 0) {
        e->fmt = nullptr;  // freed by avformat_open_input
        return AMEDIA_ERROR_UNSUPPORTED;
    }
    if (f.find_stream_info(e->fmt, nullptr) < 0) return AMEDIA_ERROR_UNSUPPORTED;
    e->pkt = f.packet_alloc();
    return AMEDIA_OK;
}

void put_output_format(AMediaCodec* c) {
    AMediaFormat& o = c->out_format;
    o = AMediaFormat{};
    const AVFrame* fr = c->frame;
    if (c->ctx->codec_type == AVMEDIA_TYPE_VIDEO) {
        o.s["mime"] = "video/raw";
        o.i["width"] = fr->width;
        o.i["height"] = fr->height;
        o.i["stride"] = fr->width;
        o.i["slice-height"] = fr->height;
        o.i["color-format"] = fr->format == AV_PIX_FMT_NV12 ? 21 : 19;  // COLOR_FormatYUV420SemiPlanar / Planar
        const int standard = fr->colorspace == AVCOL_SPC_BT709 ? 1 : fr->colorspace == AVCOL_SPC_BT2020_NCL ? 6
                             : fr->colorspace == AVCOL_SPC_UNSPECIFIED ? 0 : 2;
        if (standard) o.i["color-standard"] = standard;
        if (fr->color_range != AVCOL_RANGE_UNSPECIFIED) o.i["color-range"] = fr->color_range == AVCOL_RANGE_JPEG ? 1 : 2;
    } else {
        o.s["mime"] = "audio/raw";
        o.i["sample-rate"] = fr->sample_rate;
        o.i["channel-count"] = fr->ch_layout.nb_channels;
        o.i["pcm-encoding"] = 4;  // float
    }
}

// The frame into c->out: I420 / NV12 rows without padding, or interleaved float samples.
bool frame_to_bytes(AMediaCodec* c) {
    const Ff& f = ff();
    const AVFrame* fr = c->frame;
    if (c->ctx->codec_type == AVMEDIA_TYPE_VIDEO) {
        const int w = fr->width, h = fr->height, cw = (w + 1) / 2, ch = (h + 1) / 2;
        const bool nv12 = fr->format == AV_PIX_FMT_NV12;
        c->out.resize(static_cast<size_t>(w) * h + static_cast<size_t>(cw) * ch * 2);
        uint8_t* o = c->out.data();
        if (!nv12 && fr->format != AV_PIX_FMT_YUV420P && fr->format != AV_PIX_FMT_YUVJ420P) {
            // Any other layout (4:2:2, 4:4:4, 10-bit ...) is converted to I420.
            if (f.sws_get) {
                c->sws = f.sws_get(c->sws, w, h, static_cast<AVPixelFormat>(fr->format), w, h, AV_PIX_FMT_YUV420P,
                                   SWS_BILINEAR, nullptr, nullptr, nullptr);
            }
            if (!c->sws) {
                static bool told = false;
                if (!told) {
                    told = true;
                    std::fprintf(stderr, "machlator: movie pictures in %s are not read here (no libswscale.so.9)\n",
                                 f.pix_fmt_name(static_cast<AVPixelFormat>(fr->format)));
                }
                return false;
            }
            uint8_t* planes[4] = {o, o + static_cast<size_t>(w) * h, o + static_cast<size_t>(w) * h + static_cast<size_t>(cw) * ch,
                                  nullptr};
            const int strides[4] = {w, cw, cw, 0};
            f.sws_scale(c->sws, fr->data, fr->linesize, 0, h, planes, strides);
            return true;
        }
        for (int y = 0; y < h; ++y) std::memcpy(o + static_cast<size_t>(y) * w, fr->data[0] + static_cast<size_t>(y) * fr->linesize[0], w);
        o += static_cast<size_t>(w) * h;
        if (nv12) {
            for (int y = 0; y < ch; ++y) std::memcpy(o + static_cast<size_t>(y) * cw * 2, fr->data[1] + static_cast<size_t>(y) * fr->linesize[1], cw * 2);
        } else {
            for (int p = 1; p <= 2; ++p) {
                for (int y = 0; y < ch; ++y) std::memcpy(o + static_cast<size_t>(y) * cw, fr->data[p] + static_cast<size_t>(y) * fr->linesize[p], cw);
                o += static_cast<size_t>(cw) * ch;
            }
        }
        return true;
    }
    const int channels = fr->ch_layout.nb_channels;
    if (!c->swr || c->swr_rate != fr->sample_rate || c->swr_channels != channels || c->swr_fmt != fr->format) {
        if (c->swr) f.swr_free(&c->swr);
        if (f.swr_alloc(&c->swr, &fr->ch_layout, AV_SAMPLE_FMT_FLT, fr->sample_rate, &fr->ch_layout,
                        static_cast<AVSampleFormat>(fr->format), fr->sample_rate, 0, nullptr) < 0 ||
            f.swr_init(c->swr) < 0) {
            if (c->swr) f.swr_free(&c->swr);
            return false;
        }
        c->swr_rate = fr->sample_rate;
        c->swr_channels = channels;
        c->swr_fmt = fr->format;
    }
    c->out.resize(static_cast<size_t>(fr->nb_samples) * channels * sizeof(float));
    uint8_t* dst = c->out.data();
    const int got = f.swr_convert(c->swr, &dst, fr->nb_samples, fr->extended_data, fr->nb_samples);
    if (got < 0) return false;
    c->out.resize(static_cast<size_t>(got) * channels * sizeof(float));
    return true;
}

// Hands the pending packet to the decoder if it takes it now.
void push_pending(AMediaCodec* c) {
    const Ff& f = ff();
    if (!c->pending) return;
    if (f.send_packet(c->ctx, c->pending) != AVERROR(EAGAIN)) f.packet_free(&c->pending);
}

}  // namespace

extern "C" {

const char* AMEDIAFORMAT_KEY_BIT_RATE = "bitrate";
const char* AMEDIAFORMAT_KEY_CHANNEL_COUNT = "channel-count";
const char* AMEDIAFORMAT_KEY_COLOR_FORMAT = "color-format";
const char* AMEDIAFORMAT_KEY_COLOR_RANGE = "color-range";
const char* AMEDIAFORMAT_KEY_COLOR_STANDARD = "color-standard";
const char* AMEDIAFORMAT_KEY_DISPLAY_HEIGHT = "display-height";
const char* AMEDIAFORMAT_KEY_DISPLAY_WIDTH = "display-width";
const char* AMEDIAFORMAT_KEY_DURATION = "durationUs";
const char* AMEDIAFORMAT_KEY_FRAME_RATE = "frame-rate";
const char* AMEDIAFORMAT_KEY_HEIGHT = "height";
const char* AMEDIAFORMAT_KEY_LANGUAGE = "language";
const char* AMEDIAFORMAT_KEY_MIME = "mime";
const char* AMEDIAFORMAT_KEY_PCM_ENCODING = "pcm-encoding";
const char* AMEDIAFORMAT_KEY_SAMPLE_RATE = "sample-rate";
const char* AMEDIAFORMAT_KEY_SLICE_HEIGHT = "slice-height";
const char* AMEDIAFORMAT_KEY_STRIDE = "stride";
const char* AMEDIAFORMAT_KEY_WIDTH = "width";

AMediaFormat* AMediaFormat_new() { return new AMediaFormat(); }
media_status_t AMediaFormat_delete(AMediaFormat* f) {
    delete f;
    return AMEDIA_OK;
}
const char* AMediaFormat_toString(AMediaFormat* f) {
    f->text.clear();
    for (const auto& [k, v] : f->s) f->text += k + "=" + v + " ";
    for (const auto& [k, v] : f->i) f->text += k + "=" + std::to_string(v) + " ";
    for (const auto& [k, v] : f->f) f->text += k + "=" + std::to_string(v) + " ";
    return f->text.c_str();
}
bool AMediaFormat_getInt32(AMediaFormat* f, const char* name, int32_t* out) {
    auto it = f->i.find(name);
    if (it == f->i.end()) return false;
    *out = static_cast<int32_t>(it->second);
    return true;
}
bool AMediaFormat_getInt64(AMediaFormat* f, const char* name, int64_t* out) {
    auto it = f->i.find(name);
    if (it == f->i.end()) return false;
    *out = it->second;
    return true;
}
bool AMediaFormat_getFloat(AMediaFormat* f, const char* name, float* out) {
    auto it = f->f.find(name);
    if (it == f->f.end()) return false;
    *out = it->second;
    return true;
}
bool AMediaFormat_getString(AMediaFormat* f, const char* name, const char** out) {
    auto it = f->s.find(name);
    if (it == f->s.end()) return false;
    *out = it->second.c_str();
    return true;
}
void AMediaFormat_setInt32(AMediaFormat* f, const char* name, int32_t value) { f->i[name] = value; }

AMediaExtractor* AMediaExtractor_new() { return new AMediaExtractor(); }
media_status_t AMediaExtractor_delete(AMediaExtractor* e) {
    delete e;
    return AMEDIA_OK;
}
media_status_t AMediaExtractor_setDataSource(AMediaExtractor* e, const char* location) {
    return location ? open_extractor(e, location) : AMEDIA_ERROR_INVALID_OBJECT;
}
media_status_t AMediaExtractor_setDataSourceFd(AMediaExtractor* e, int fd, off64_t offset, off64_t length) {
    e->fd = ::dup(fd);
    if (e->fd < 0) return AMEDIA_ERROR_UNKNOWN;
    e->base = offset;
    e->length = length;
    return open_extractor(e, nullptr);
}
media_status_t AMediaExtractor_setDataSourceCustom(AMediaExtractor* e, AMediaDataSource* d) {
    if (!d || !d->read_at) return AMEDIA_ERROR_INVALID_OBJECT;
    e->src = *d;
    e->length = d->get_size ? d->get_size(d->userdata) : -1;
    return open_extractor(e, nullptr);
}
size_t AMediaExtractor_getTrackCount(AMediaExtractor* e) { return e->fmt ? e->fmt->nb_streams : 0; }
AMediaFormat* AMediaExtractor_getTrackFormat(AMediaExtractor* e, size_t idx) {
    auto* out = new AMediaFormat();
    if (!e->fmt || idx >= e->fmt->nb_streams) return out;
    const Ff& f = ff();
    const AVStream* st = e->fmt->streams[idx];
    const AVCodecParameters* p = st->codecpar;
    out->s["mime"] = mime_of(p);
    if (st->duration != AV_NOPTS_VALUE) {
        out->i["durationUs"] = f.rescale_q(st->duration, st->time_base, kMicros);
    } else if (e->fmt->duration != AV_NOPTS_VALUE) {
        out->i["durationUs"] = e->fmt->duration;  // AV_TIME_BASE is microseconds
    }
    if (p->bit_rate > 0) out->i["bitrate"] = p->bit_rate;
    if (p->codec_type == AVMEDIA_TYPE_VIDEO) {
        out->i["width"] = p->width;
        out->i["height"] = p->height;
        const AVRational r = st->avg_frame_rate.num > 0 ? st->avg_frame_rate : st->r_frame_rate;
        if (r.num > 0 && r.den > 0) out->f["frame-rate"] = static_cast<float>(r.num) / static_cast<float>(r.den);
    } else if (p->codec_type == AVMEDIA_TYPE_AUDIO) {
        out->i["sample-rate"] = p->sample_rate;
        out->i["channel-count"] = p->ch_layout.nb_channels;
        if (const AVDictionaryEntry* lang = f.dict_get(st->metadata, "language", nullptr, 0)) out->s["language"] = lang->value;
    }
    auto params = std::make_shared<Params>();
    params->p = f.par_alloc();
    f.par_copy(params->p, p);
    params->time_base = st->time_base;
    out->params = std::move(params);
    return out;
}
media_status_t AMediaExtractor_selectTrack(AMediaExtractor* e, size_t idx) {
    if (!e->fmt || idx >= e->fmt->nb_streams) return AMEDIA_ERROR_INVALID_OBJECT;
    e->selected.insert(static_cast<int>(idx));
    return AMEDIA_OK;
}
media_status_t AMediaExtractor_seekTo(AMediaExtractor* e, int64_t us, SeekMode) {
    if (!e->fmt) return AMEDIA_ERROR_INVALID_OBJECT;
    if (ff().seek_frame(e->fmt, -1, us, AVSEEK_FLAG_BACKWARD) < 0) return AMEDIA_ERROR_UNKNOWN;
    e->load();
    return AMEDIA_OK;
}
ssize_t AMediaExtractor_readSampleData(AMediaExtractor* e, uint8_t* buffer, size_t capacity) {
    if (!e->fmt || (!e->have && !e->load())) return -1;
    if (static_cast<size_t>(e->pkt->size) > capacity) return -1;
    std::memcpy(buffer, e->pkt->data, static_cast<size_t>(e->pkt->size));
    return e->pkt->size;
}
int64_t AMediaExtractor_getSampleTime(AMediaExtractor* e) {
    if (!e->fmt || (!e->have && !e->load())) return -1;
    const int64_t ts = e->pkt->pts != AV_NOPTS_VALUE ? e->pkt->pts : e->pkt->dts;
    if (ts == AV_NOPTS_VALUE) return 0;
    return ff().rescale_q(ts, e->fmt->streams[e->pkt->stream_index]->time_base, kMicros);
}
// The track and the size of the current sample, -1 at the end.
int AMediaExtractor_getSampleTrackIndex(AMediaExtractor* e) {
    return e->fmt && (e->have || e->load()) ? e->pkt->stream_index : -1;
}
ssize_t AMediaExtractor_getSampleSize(AMediaExtractor* e) {
    return e->fmt && (e->have || e->load()) ? e->pkt->size : -1;
}
bool AMediaExtractor_advance(AMediaExtractor* e) { return e->fmt && e->load(); }

AMediaDataSource* AMediaDataSource_new() { return new AMediaDataSource(); }
void AMediaDataSource_delete(AMediaDataSource* d) {
    if (d && d->close) d->close(d->userdata);
    delete d;
}
void AMediaDataSource_setUserdata(AMediaDataSource* d, void* userdata) { d->userdata = userdata; }
void AMediaDataSource_setReadAt(AMediaDataSource* d, AMediaDataSourceReadAt f) { d->read_at = f; }
void AMediaDataSource_setGetSize(AMediaDataSource* d, AMediaDataSourceGetSize f) { d->get_size = f; }
void AMediaDataSource_setClose(AMediaDataSource* d, AMediaDataSourceClose f) { d->close = f; }

AMediaCodec* AMediaCodec_createDecoderByType(const char* mime) {
    const Ff& f = ff();
    if (!f.ok || !mime) return nullptr;
    const AVCodecID id = id_of(mime);
    const AVCodec* dec = id != AV_CODEC_ID_NONE ? f.find_decoder(id) : nullptr;
    if (!dec) return nullptr;
    auto* c = new AMediaCodec();
    c->id = id;
    c->name = std::string("ffmpeg.") + dec->name;
    return c;
}
media_status_t AMediaCodec_delete(AMediaCodec* c) {
    delete c;
    return AMEDIA_OK;
}
media_status_t AMediaCodec_configure(AMediaCodec* c, const AMediaFormat* format, ANativeWindow* surface, AMediaCrypto*,
                                     uint32_t) {
    const Ff& f = ff();
    if (surface || !format) return AMEDIA_ERROR_UNSUPPORTED;  // byte buffers only
    const AVCodec* dec = f.find_decoder(c->id);
    c->ctx = dec ? f.alloc_codec(dec) : nullptr;
    if (!c->ctx) return AMEDIA_ERROR_UNKNOWN;
    if (format->params && format->params->p) {
        if (f.par_to_ctx(c->ctx, format->params->p) < 0) return AMEDIA_ERROR_UNKNOWN;
    } else {
        auto get = [&](const char* k) {
            auto it = format->i.find(k);
            return it == format->i.end() ? 0 : static_cast<int>(it->second);
        };
        c->ctx->width = get("width");
        c->ctx->height = get("height");
        c->ctx->sample_rate = get("sample-rate");
    }
    c->ctx->pkt_timebase = kMicros;  // queueInputBuffer's times are microseconds
    c->ctx->thread_count = 0;
    if (f.open_codec(c->ctx, dec, nullptr) < 0) return AMEDIA_ERROR_UNKNOWN;
    c->frame = f.frame_alloc();
    c->in.resize(16u << 20);
    return AMEDIA_OK;
}
media_status_t AMediaCodec_start(AMediaCodec* c) { return c->ctx ? AMEDIA_OK : AMEDIA_ERROR_INVALID_OBJECT; }
media_status_t AMediaCodec_stop(AMediaCodec*) { return AMEDIA_OK; }
media_status_t AMediaCodec_flush(AMediaCodec* c) {
    const Ff& f = ff();
    if (!c->ctx) return AMEDIA_ERROR_INVALID_OBJECT;
    f.flush(c->ctx);
    if (c->pending) f.packet_free(&c->pending);
    if (c->frame_ready) f.frame_unref(c->frame);
    c->frame_ready = c->drain_sent = c->ended = c->eos_told = c->in_taken = c->out_taken = false;
    return AMEDIA_OK;
}
ssize_t AMediaCodec_dequeueInputBuffer(AMediaCodec* c, int64_t) {
    if (!c->ctx || c->in_taken || c->drain_sent) return -1;
    push_pending(c);
    if (c->pending) return -1;
    c->in_taken = true;
    return 0;
}
uint8_t* AMediaCodec_getInputBuffer(AMediaCodec* c, size_t, size_t* out_size) {
    if (out_size) *out_size = c->in.size();
    return c->in.data();
}
media_status_t AMediaCodec_queueInputBuffer(AMediaCodec* c, size_t, off_t offset, size_t size, uint64_t time,
                                            uint32_t flags) {
    const Ff& f = ff();
    c->in_taken = false;
    if (size > 0) {
        AVPacket* p = f.packet_alloc();
        if (f.new_packet(p, static_cast<int>(size)) < 0) {
            f.packet_free(&p);
            return AMEDIA_ERROR_UNKNOWN;
        }
        std::memcpy(p->data, c->in.data() + offset, size);
        p->pts = p->dts = static_cast<int64_t>(time);
        if (f.send_packet(c->ctx, p) == AVERROR(EAGAIN)) c->pending = p;
        else f.packet_free(&p);
    }
    if (flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) {
        push_pending(c);
        if (!c->pending) {
            f.send_packet(c->ctx, nullptr);
            c->drain_sent = true;
        }
    }
    return AMEDIA_OK;
}
ssize_t AMediaCodec_dequeueOutputBuffer(AMediaCodec* c, AMediaCodecBufferInfo* info, int64_t) {
    const Ff& f = ff();
    if (!c->ctx || c->out_taken || c->eos_told) return -1;
    if (!c->frame_ready && !c->ended) {
        const int r = f.receive_frame(c->ctx, c->frame);
        if (r == AVERROR_EOF) {
            c->ended = true;
        } else if (r >= 0) {
            c->frame_ready = true;
        }
        push_pending(c);
    }
    if (c->ended && !c->frame_ready) {
        info->offset = 0;
        info->size = 0;
        info->presentationTimeUs = 0;
        info->flags = AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM;
        c->out.clear();
        c->out_taken = true;
        c->eos_told = true;  // reported once, until a flush
        return 0;
    }
    if (!c->frame_ready) return -1;  // AMEDIACODEC_INFO_TRY_AGAIN_LATER
    if (!c->format_told) {
        put_output_format(c);
        c->format_told = true;
        return AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED;
    }
    const bool ok = frame_to_bytes(c);
    const int64_t ts = c->frame->best_effort_timestamp != AV_NOPTS_VALUE ? c->frame->best_effort_timestamp : c->frame->pts;
    f.frame_unref(c->frame);
    c->frame_ready = false;
    if (!ok) c->out.clear();
    info->offset = 0;
    info->size = static_cast<int32_t>(c->out.size());
    info->presentationTimeUs = ts == AV_NOPTS_VALUE ? 0 : ts;
    info->flags = 0;
    c->out_taken = true;
    return 0;
}
uint8_t* AMediaCodec_getOutputBuffer(AMediaCodec* c, size_t, size_t* out_size) {
    if (out_size) *out_size = c->out.size();
    return c->out.data();
}
media_status_t AMediaCodec_releaseOutputBuffer(AMediaCodec* c, size_t, bool) {
    c->out_taken = false;
    return AMEDIA_OK;
}
AMediaFormat* AMediaCodec_getOutputFormat(AMediaCodec* c) { return new AMediaFormat(c->out_format); }
media_status_t AMediaCodec_getName(AMediaCodec* c, char** out_name) {
    if (!out_name) return AMEDIA_ERROR_INVALID_OBJECT;
    *out_name = strdup(c->name.c_str());
    return AMEDIA_OK;
}
void AMediaCodec_releaseName(AMediaCodec*, char* name) { std::free(name); }

// Pictures go to byte buffers: av_media.cpp takes that path when no image reader is made.
media_status_t AImageReader_new(int32_t, int32_t, int32_t, int32_t, AImageReader** reader) {
    if (reader) *reader = nullptr;
    return AMEDIA_ERROR_UNSUPPORTED;
}
void AImageReader_delete(AImageReader*) {}
media_status_t AImageReader_getWindow(AImageReader*, ANativeWindow** window) {
    if (window) *window = nullptr;
    return AMEDIA_ERROR_UNSUPPORTED;
}
media_status_t AImageReader_acquireNextImage(AImageReader*, AImage** image) {
    if (image) *image = nullptr;
    return AMEDIA_IMGREADER_NO_BUFFER_AVAILABLE;
}
media_status_t AImageReader_acquireLatestImage(AImageReader*, AImage** image) {
    if (image) *image = nullptr;
    return AMEDIA_IMGREADER_NO_BUFFER_AVAILABLE;
}
void AImage_delete(AImage*) {}
media_status_t AImage_getFormat(const AImage*, int32_t*) { return AMEDIA_ERROR_INVALID_OBJECT; }
media_status_t AImage_getWidth(const AImage*, int32_t*) { return AMEDIA_ERROR_INVALID_OBJECT; }
media_status_t AImage_getHeight(const AImage*, int32_t*) { return AMEDIA_ERROR_INVALID_OBJECT; }
media_status_t AImage_getNumberOfPlanes(const AImage*, int32_t*) { return AMEDIA_ERROR_INVALID_OBJECT; }
media_status_t AImage_getPlaneData(const AImage*, int, uint8_t**, int*) { return AMEDIA_ERROR_INVALID_OBJECT; }
media_status_t AImage_getPlanePixelStride(const AImage*, int, int32_t*) { return AMEDIA_ERROR_INVALID_OBJECT; }
media_status_t AImage_getPlaneRowStride(const AImage*, int, int32_t*) { return AMEDIA_ERROR_INVALID_OBJECT; }

}  // extern "C"
