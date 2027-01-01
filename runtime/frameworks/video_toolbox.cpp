// VideoToolbox decompression sessions for H.264 on the phone's decoder (AMediaCodec), with the CoreMedia objects a
// program builds for them: a format description from parameter sets, a block buffer, a sample buffer.
//
// How the pictures get out of a decoder that gives them later and in another order: picture_decoder.hpp.

#if defined(__ANDROID__) && !defined(MLR_LINUX_HOST)
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#endif

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "../core/logger.hpp"
#include "../objc/objc_runtime.hpp"
#include "av_media.hpp"
#include "frameworks_core.hpp"
#include "h264_stream.hpp"
#include "picture_decoder.hpp"

namespace machlator::frameworks {
namespace {
constexpr const char* kTag = "MLR_AV";

constexpr int32_t kParameterErr = -12902, kInvalidSessionErr = -12903, kPixelFormatErr = -12905, kNoDecoderErr = -12906,
                  kBadDataErr = -12909;
constexpr uint32_t kDoNotOutputFrame = 1u << 1;
constexpr uint32_t kFourccAvc1 = 0x61766331;

using av::MediaTime;

#if defined(__ANDROID__) && !defined(MLR_LINUX_HOST)
// The phone's H.264 decoder, to byte buffers.
class NdkH264 final : public av::PictureCodec {
public:
    static std::unique_ptr<NdkH264> open(int w, int h, const std::vector<uint8_t>& given_sps, const std::vector<uint8_t>& pps) {
        // Every picture is wanted before the next access unit comes, and is known by its time stamp: the order does not matter.
        // Super Mario Odyssey's movies (0.5.69, log 195841) began 0.8 s late and had half of their pictures late, because the
        // decoder held them back to give them in the order they are shown.
        av::SpsOrder order;
        const std::vector<uint8_t> sps = av::without_reordering(given_sps, &order);
        static std::atomic<int> s_logged{0};
        if (s_logged.fetch_add(1, std::memory_order_relaxed) < 4) {
            MLR_LOGI(kTag, "VideoToolbox: the stream lets a decoder hold back %u pictures (%s): %s", order.reorder,
                     !order.ok ? "not read" : order.told ? "told" : "not told", order.ok ? "asked for them at once" : "left as it is");
        }
        // "low-latency": the decoder keeps no picture longer than the stream itself asks for. Not every decoder starts
        // with it.
        for (const bool low_latency : {true, false}) {
            std::unique_ptr<NdkH264> c(new NdkH264(w, h));
            if (c->start(sps, pps, low_latency)) return c;
        }
        return nullptr;
    }
    ~NdkH264() override {
        if (!codec_) return;
        AMediaCodec_stop(codec_);
        AMediaCodec_delete(codec_);
    }
    const std::string& name() const { return name_; }

    Fed feed(const uint8_t* data, size_t n, int64_t key, bool end) override {
        const ssize_t i = AMediaCodec_dequeueInputBuffer(codec_, 0);
        if (i == AMEDIACODEC_INFO_TRY_AGAIN_LATER) return Fed::kFull;
        if (i < 0) return broken("no input buffer", static_cast<int>(i)), Fed::kBroken;
        size_t cap = 0;
        uint8_t* buf = AMediaCodec_getInputBuffer(codec_, static_cast<size_t>(i), &cap);
        const size_t head = end || !parameters_due_ ? 0 : parameters_.size();
        if (!buf || head + n > cap) return broken("an access unit larger than an input buffer", static_cast<int>(n)), Fed::kBroken;
        if (head) std::memcpy(buf, parameters_.data(), head);
        if (n) std::memcpy(buf + head, data, n);
        const media_status_t st = AMediaCodec_queueInputBuffer(codec_, static_cast<size_t>(i), 0, head + n, static_cast<uint64_t>(key),
                                                               end ? AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM : 0);
        if (st != AMEDIA_OK) return broken("input refused", static_cast<int>(st)), Fed::kBroken;
        if (!end) parameters_due_ = false;
        return Fed::kYes;
    }

    Took take(int64_t wait_us, int64_t* key, std::shared_ptr<av::VideoFrame>* picture) override {
        if (ended_) {
            ended_ = false;
            return Took::kEnd;
        }
        for (;;) {
            AMediaCodecBufferInfo bi{};
            const ssize_t i = AMediaCodec_dequeueOutputBuffer(codec_, &bi, wait_us);
            if (i == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
                if (AMediaFormat* f = AMediaCodec_getOutputFormat(codec_)) {
                    layout_.read(f);
                    MLR_LOGI(kTag, "VideoToolbox: %s gives colour format 0x%x, rows of %d bytes, %d rows", name_.c_str(),
                             static_cast<unsigned>(layout_.color), layout_.stride, layout_.slice);
                    AMediaFormat_delete(f);
                }
                continue;
            }
            if (i == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) continue;
            if (i == AMEDIACODEC_INFO_TRY_AGAIN_LATER) return Took::kNothing;
            if (i < 0) return broken("no output", static_cast<int>(i)), Took::kBroken;
            const bool end = (bi.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0;
            if (bi.size <= 0) {
                AMediaCodec_releaseOutputBuffer(codec_, static_cast<size_t>(i), false);
                if (end) return Took::kEnd;
                continue;
            }
            size_t cap = 0;
            const uint8_t* buf = AMediaCodec_getOutputBuffer(codec_, static_cast<size_t>(i), &cap);
            *key = bi.presentationTimeUs;
            if (buf) *picture = av::picture_from_bytes(buf + bi.offset, static_cast<size_t>(bi.size), layout_, width_, height_, *key);
            AMediaCodec_releaseOutputBuffer(codec_, static_cast<size_t>(i), false);
            if (!*picture && lost_++ == 0) {
                MLR_LOGE(kTag, "VideoToolbox: a picture of colour format 0x%x (%d bytes) is not one this reads",
                         static_cast<unsigned>(layout_.color), bi.size);
            }
            ended_ = end;
            return Took::kPicture;
        }
    }

    bool restart() override {
        ended_ = false;
        parameters_due_ = true;  // a flush so early that no picture came out loses the ones given at the start
        return AMediaCodec_flush(codec_) == AMEDIA_OK;
    }

private:
    NdkH264(int w, int h) : width_(w), height_(h) {
        layout_.stride = w;
        layout_.slice = h;
    }
    bool start(const std::vector<uint8_t>& sps, const std::vector<uint8_t>& pps, bool low_latency) {
        codec_ = AMediaCodec_createDecoderByType("video/avc");
        if (!codec_) return false;
        std::vector<uint8_t> first, second;
        av::add_start_code(&first);
        first.insert(first.end(), sps.begin(), sps.end());
        av::add_start_code(&second);
        second.insert(second.end(), pps.begin(), pps.end());
        parameters_ = first;
        parameters_.insert(parameters_.end(), second.begin(), second.end());
        AMediaFormat* f = AMediaFormat_new();
        AMediaFormat_setString(f, AMEDIAFORMAT_KEY_MIME, "video/avc");
        AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_WIDTH, width_);
        AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_HEIGHT, height_);
        AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_COLOR_FORMAT, 21);  // COLOR_FormatYUV420SemiPlanar
        AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_MAX_INPUT_SIZE, std::max(1 << 20, width_ * height_ * 3 / 2));
        AMediaFormat_setBuffer(f, "csd-0", first.data(), first.size());
        AMediaFormat_setBuffer(f, "csd-1", second.data(), second.size());
        if (low_latency) {
            AMediaFormat_setInt32(f, "low-latency", 1);
            // Qualcomm's own: pictures in decoding order, as soon as they are decoded. Other decoders pass over them.
            AMediaFormat_setInt32(f, "vendor.qti-ext-dec-picture-order.enable", 1);
            AMediaFormat_setInt32(f, "vendor.qti-ext-dec-low-latency.enable", 1);
        }
        const bool ok = AMediaCodec_configure(codec_, f, nullptr, nullptr, 0) == AMEDIA_OK && AMediaCodec_start(codec_) == AMEDIA_OK;
        AMediaFormat_delete(f);
        if (!ok) {
            AMediaCodec_delete(codec_);
            codec_ = nullptr;
            return false;
        }
        char* n = nullptr;
        if (AMediaCodec_getName(codec_, &n) == AMEDIA_OK && n) {
            name_ = n;
            AMediaCodec_releaseName(codec_, n);
        }
        if (low_latency) name_ += " (low latency)";
        return true;
    }
    void broken(const char* what, int code) {
        MLR_LOGE(kTag, "VideoToolbox: the decoder %s stopped: %s (%d)", name_.c_str(), what, code);
    }

    const int width_, height_;
    AMediaCodec* codec_ = nullptr;
    std::string name_;
    std::vector<uint8_t> parameters_;  // SPS and PPS with start codes
    bool parameters_due_ = false;
    bool ended_ = false;
    av::ByteLayout layout_;
    uint32_t lost_ = 0;
};
#endif

using OutputCallback = void (*)(void* refcon, void* source, int32_t status, uint32_t info, void* image, MediaTime pts, MediaTime duration);
struct CallbackRecord {  // VTDecompressionOutputCallbackRecord
    OutputCallback fn;
    void* refcon;
};

struct SessionObj : objc::ObjcObject {
    std::mutex mu;
    std::shared_ptr<av::PictureDecoder> decoder;
    av::FormatDescription format;
    CallbackRecord callback{};
    uint32_t pixel_format = av::kPixelFormatNv12;
    bool invalid = false;
    int restarts = 0;
    int64_t last_pts_us = 0;
    uint32_t units = 0;
};
objc::ObjcClass* g_cls_session = nullptr;
void* g_null_allocator = nullptr;  // kCFAllocatorNull: "do not free the bytes"

SessionObj* session_of(void* p) {
    auto* o = static_cast<objc::ObjcObject*>(p);
    return o && g_cls_session && o->isa == g_cls_session ? static_cast<SessionObj*>(o) : nullptr;
}

// This phone's decoder held pictures back in an earlier session: the next one is not given most of a second to show whether
// it does.
std::atomic<bool> g_holds_back{false};

std::shared_ptr<av::PictureDecoder> open_decoder(const av::FormatDescription& f, std::string* name) {
#if defined(__ANDROID__) && !defined(MLR_LINUX_HOST)
    auto codec = NdkH264::open(f.width, f.height, f.sps, f.pps);
    if (!codec) return nullptr;
    if (name) *name = codec->name();
    av::PictureDecoder::Limits limits;
    if (g_holds_back.load(std::memory_order_relaxed)) limits.first_us = 100'000;
    return std::make_shared<av::PictureDecoder>(std::move(codec), f.width, f.height, &av::make_frame, limits);
#else
    return nullptr;  // no decoder on a Linux host: the game is told so
#endif
}

void end_session(SessionObj& s) {
    std::shared_ptr<av::PictureDecoder> decoder;
    {
        std::lock_guard<std::mutex> lock(s.mu);
        s.invalid = true;
        decoder = std::move(s.decoder);
        s.decoder = nullptr;
    }
    if (!decoder) return;
    decoder->close();
    const av::PictureDecoder::Stats st = decoder->stats();
    if (st.late) g_holds_back.store(true, std::memory_order_relaxed);
    MLR_LOGI(kTag, "VideoToolbox: session %p ended: %u access units, %u pictures out of the decoder, %u not there in time; emptied "
             "%u x, decoded again from the key frame %u x%s", static_cast<void*>(&s), s.units, st.pictures, st.given_up, st.drains,
             st.repeats, st.late ? "; it held pictures back" : "");
}

int32_t session_create(void*, void* format, void*, void* attributes, const CallbackRecord* callback, void** out) {
    if (!out) return kParameterErr;
    *out = nullptr;
    const av::FormatDescription* f = av::format_description(format);
    if (!f || !f->video || f->fourcc != kFourccAvc1 || f->sps.empty() || f->pps.empty()) {
        MLR_LOGW(kTag, "VTDecompressionSessionCreate: only H.264 from parameter sets is decoded here: refused");
        return kNoDecoderErr;
    }
    uint32_t want = av::kPixelFormatNv12;
    if (attributes && cf_kind_of(attributes) == CfKind::kDictionary) {
        void* key = cf_make_string("PixelFormatType");
        void* v = objc::mlr_objc_msgSend(attributes, objc::register_selector("objectForKey:"), key);
        if (v && cf_kind_of(v) == CfKind::kArray) {  // in order of preference
            v = objc::mlr_objc_msgSend(v, objc::register_selector("firstObject"));
        }
        if (v) want = static_cast<uint32_t>(number_as_int(v));
        objc::release_object(static_cast<objc::ObjcObject*>(key));
    }
    if (want != av::kPixelFormatNv12 && want != av::kPixelFormatNv12Full && want != av::kPixelFormatBgra && want != av::kPixelFormatI420) {
        MLR_LOGE(kTag, "VTDecompressionSessionCreate: pixel format 0x%08x is not one made here: refused", want);
        return kPixelFormatErr;
    }
    std::string name;
    std::shared_ptr<av::PictureDecoder> decoder = open_decoder(*f, &name);
    if (!decoder) {
        MLR_LOGE(kTag, "VTDecompressionSessionCreate: the phone's H.264 decoder did not start for %dx%d: refused", f->width, f->height);
        return kNoDecoderErr;
    }
    auto* s = objc::make_object<SessionObj>(g_cls_session);
    objc::set_object_dtor(s, +[](objc::ObjcObject* o) {
        auto* x = static_cast<SessionObj*>(o);
        end_session(*x);
        x->~SessionObj();
    });
    s->decoder = std::move(decoder);
    s->format = *f;
    if (callback) s->callback = *callback;
    s->pixel_format = want;
    MLR_LOGI(kTag, "VideoToolbox: session %p: H.264 %dx%d (profile %d, level %d) on %s, pictures '%c%c%c%c'", static_cast<void*>(s),
             f->width, f->height, f->sps.size() > 3 ? f->sps[1] : 0, f->sps.size() > 3 ? f->sps[3] : 0, name.c_str(), char(want >> 24),
             char(want >> 16), char(want >> 8), char(want));
    *out = s;
    return 0;
}

int32_t session_decode(void* session, void* sample, uint32_t flags, void* source, uint32_t* info_out) {
    if (info_out) *info_out = 0;
    SessionObj* s = session_of(session);
    if (!s) return kInvalidSessionErr;
    av::CodedSample c;
    uint8_t* bytes = nullptr;
    size_t size = 0;
    if (!av::coded_sample(sample, &c) || !av::block_view(c.block, &bytes, &size)) return kParameterErr;
    if (c.size) size = std::min(size, c.size);
    std::shared_ptr<av::PictureDecoder> decoder;
    int64_t pts_us = 0;
    uint32_t number = 0;
    {
        std::lock_guard<std::mutex> lock(s->mu);
        if (s->invalid) return kInvalidSessionErr;
        decoder = s->decoder;
        const bool timed = (c.pts.flags & 1) && !(c.pts.flags & 0x1C) && c.pts.timescale > 0;
        pts_us = timed ? static_cast<int64_t>(static_cast<__int128>(c.pts.value) * 1'000'000 / c.pts.timescale) : s->last_pts_us + 1;
        s->last_pts_us = pts_us;
        number = s->units++;
    }
    auto unit = std::make_shared<std::vector<uint8_t>>();
    bool key_frame = false;
    if (!av::to_annex_b(bytes, size, s->format.length_bytes, unit.get(), &key_frame)) {
        static std::atomic<int> s_logged{0};
        if (s_logged.fetch_add(1, std::memory_order_relaxed) < 4) {
            MLR_LOGE(kTag, "VideoToolbox: access unit %u (%zu bytes) is not a sequence of NAL units with their lengths", number, size);
        }
        return kBadDataErr;
    }
    const bool want = !(flags & kDoNotOutputFrame);
    std::shared_ptr<av::VideoFrame> frame;
    bool ok = decoder && decoder->decode(unit, key_frame, pts_us, want, &frame);
    if (!ok) {
        // The decoder was taken away (the system does that to an app out of sight) or gave up. A new one, and a picture
        // in any case: a program that waits for one would wait for ever.
        std::shared_ptr<av::PictureDecoder> again;
        bool may = false;
        {
            std::lock_guard<std::mutex> lock(s->mu);
            if (s->invalid) return kInvalidSessionErr;
            may = s->restarts < 3;
            if (may) ++s->restarts;
        }
        if (may) {
            again = open_decoder(s->format, nullptr);
            MLR_LOGW(kTag, "VideoToolbox: session %p: a new decoder at access unit %u%s", session, number, again ? "" : " did not start");
            std::lock_guard<std::mutex> lock(s->mu);
            if (!s->invalid) s->decoder = again;
        }
        ok = again && again->decode(unit, key_frame, pts_us, want, &frame);
    }
    if (want && !frame) {
        frame = av::make_frame(s->format.width, s->format.height, pts_us);
        std::fill(frame->data.begin(), frame->data.end(), uint8_t{16});
        const size_t luma = frame->y_stride * static_cast<size_t>(frame->height);
        std::fill(frame->data.begin() + static_cast<ptrdiff_t>(std::min(luma, frame->data.size())), frame->data.end(), uint8_t{128});
    }
    void* image = nullptr;
    if (frame) {
        frame->matrix = s->format.matrix ? s->format.matrix : s->format.height >= 720 ? 709 : 601;
        frame->named_matrix = s->format.matrix;
        frame->full_range = s->format.full_range;
        image = av::make_pixel_buffer(std::move(frame), s->pixel_format);
    }
    if (s->callback.fn) s->callback.fn(s->callback.refcon, source, 0, 0, image, c.pts, c.duration);
    if (image) objc::release_object(static_cast<objc::ObjcObject*>(image));
    return 0;
}

int32_t format_from_h264(void*, size_t count, const uint8_t* const* sets, const size_t* sizes, int length_bytes, void** out) {
    if (!out) return -12710;  // kCMFormatDescriptionError_InvalidParameter
    *out = nullptr;
    if (count < 2 || !sets || !sizes || (length_bytes != 1 && length_bytes != 2 && length_bytes != 4)) return -12710;
    av::FormatDescription d;
    d.video = true;
    d.fourcc = kFourccAvc1;
    d.length_bytes = length_bytes;
    av::SpsInfo info;
    for (size_t i = 0; i < count; ++i) {
        if (!sets[i] || sizes[i] == 0) return -12710;
        const int type = sets[i][0] & 31;
        if (type == 7 && d.sps.empty()) {
            info = av::read_sps(sets[i], sizes[i]);
            d.sps.assign(sets[i], sets[i] + sizes[i]);
        } else if (type == 8) {
            if (!d.pps.empty()) av::add_start_code(&d.pps);  // several picture parameter sets go to the decoder as one
            d.pps.insert(d.pps.end(), sets[i], sets[i] + sizes[i]);
        }
    }
    if (!info.ok || d.pps.empty()) {
        MLR_LOGE(kTag, "CMVideoFormatDescriptionCreateFromH264ParameterSets: the parameter sets are not readable (%zu sets)", count);
        return -12712;  // kCMFormatDescriptionError_ValueNotAvailable
    }
    d.width = info.width;
    d.height = info.height;
    d.matrix = info.matrix;
    d.full_range = info.full_range;
    *out = av::make_format_description(std::move(d));
    return *out ? 0 : -12711;
}

struct SampleTiming {  // CMSampleTimingInfo
    MediaTime duration, pts, dts;
};
}  // namespace

void register_video_toolbox(loader::SymbolResolver& resolver) {
    if (!g_cls_session) {
        g_cls_session = objc::register_class("__VTDecompressionSession", objc::lookup_class("NSObject"), sizeof(SessionObj));
    }
    if (auto** p = static_cast<void**>(resolver.resolve("CoreFoundation", "_kCFAllocatorNull", true))) g_null_allocator = *p;
    auto reg = [&](const char* lib, const char* name, auto fn) {
        resolver.register_host_library_symbol(lib, name, ::machlator::x86::host_fn(fn));
    };
    const char* vt = "VideoToolbox";
    reg(vt, "_VTIsHardwareDecodeSupported", +[](uint32_t codec) -> uint8_t { return codec == kFourccAvc1; });
    reg(vt, "_VTDecompressionSessionCreate", &session_create);
    reg(vt, "_VTDecompressionSessionDecodeFrame", &session_decode);
    // Every picture was handed out from inside the decode call; its bytes come when they are read.
    reg(vt, "_VTDecompressionSessionWaitForAsynchronousFrames", +[](void* s) -> int32_t { return session_of(s) ? 0 : kInvalidSessionErr; });
    reg(vt, "_VTDecompressionSessionFinishDelayedFrames", +[](void* s) -> int32_t { return session_of(s) ? 0 : kInvalidSessionErr; });
    reg(vt, "_VTDecompressionSessionInvalidate", +[](void* s) {
        if (SessionObj* o = session_of(s)) end_session(*o);
    });
    const char* cm = "CoreMedia";
    reg(cm, "_CMVideoFormatDescriptionCreateFromH264ParameterSets", &format_from_h264);
    // A description by codec type, size and extensions: for codecs no session here decodes.
    reg(cm, "_CMVideoFormatDescriptionCreate", +[](void*, uint32_t, int32_t, int32_t, void*, void** out) -> int32_t {
        if (out) *out = nullptr;
        return -12712;  // kCMFormatDescriptionError_ValueNotAvailable
    });
    reg(cm, "_CMBlockBufferCreateWithMemoryBlock",
        +[](void*, uint8_t* memory, size_t length, void* block_allocator, const void*, size_t offset, size_t data_length, uint32_t,
            void** out) -> int32_t {
            if (!out) return -12702;
            *out = nullptr;
            if (offset > length || data_length > length - offset) return -12706;  // kCMBlockBufferBadLengthParameterErr
            *out = av::make_block_buffer(memory, offset, data_length, memory && block_allocator != g_null_allocator);
            return *out ? 0 : -12700;
        });
    reg(cm, "_CMBlockBufferReplaceDataBytes", +[](const void* from, void* bb, size_t offset, size_t length) -> int32_t {
        uint8_t* d = nullptr;
        size_t n = 0;
        if (!from || !av::block_view(bb, &d, &n)) return -12702;  // kCMBlockBufferBadCustomBlockSourceErr
        if (offset > n || length > n - offset) return -12706;
        std::memcpy(d + offset, from, length);
        return 0;
    });
    reg(cm, "_CMSampleBufferCreateReady",
        +[](void*, void* block, void* format, int64_t samples, int64_t timings, const SampleTiming* timing, int64_t size_count,
            const size_t* sizes, void** out) -> int32_t {
            if (!out) return -12731;  // kCMSampleBufferError_RequiredParameterMissing
            const MediaTime none{0, 0, 0, 0};
            size_t total = 0;
            if (sizes && size_count == 1) total = sizes[0] * static_cast<size_t>(std::max<int64_t>(samples, 1));
            for (int64_t i = 0; sizes && size_count > 1 && i < size_count; ++i) total += sizes[i];
            const bool timed = timing && timings > 0;
            *out = av::make_coded_sample(block, format, timed ? timing->pts : none, timed ? timing->duration : none, samples, total);
            return *out ? 0 : -12730;  // kCMSampleBufferError_AllocationFailed
        });
}

}  // namespace machlator::frameworks
