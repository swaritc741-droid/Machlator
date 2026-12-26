#include "game_recorder.hpp"

#include <algorithm>
#include <cstring>

#if defined(__ANDROID__) && !defined(MLR_LINUX_HOST)

#include <aaudio/AAudio.h>
#include <android/native_window.h>
#include <fcntl.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <media/NdkMediaMuxer.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <chrono>
#include <cmath>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "../core/logger.hpp"
#include "recorder_picture.hpp"
#include "recorder_time.hpp"

namespace machlator::media::recorder {
namespace {

constexpr const char* kTag = "MLR_RECORD";
constexpr int64_t kSoundDelayNs = 250'000'000;  // a stream's blocks come at most this late to the mix
constexpr uint64_t kMinFree = 300ull << 20;     // the storage left at which a recording ends by itself
// The wait for a finished picture; one that comes ends it. In between there is only sound to pass on: a packet each 21 ms,
// and the rings hold half a second. 8 ms up to 0.5.89: two to four rounds a picture, each several messages to the codecs' threads.
constexpr int64_t kPictureWaitUs = 20'000;
constexpr int32_t kColorSurface = 0x7F000789, kColorNv12 = 21, kColorI420 = 19;
constexpr uint32_t kKeyFrame = 1;  // AMEDIACODEC_BUFFER_FLAG_KEY_FRAME: in the NDK's headers since API 34 only

int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// --- The outputs' sound on its way to the recorder's thread. One ring per output, written by its own audio thread only and
// read by the recorder's: no lock on either side. Kept once made (an audio callback may still be inside at the end).
constexpr uint32_t kBlockFrames = 512, kBlocks = 128, kOutputs = 12;
struct Block {
    int64_t time_ns;
    uint32_t rate, frames;
    float pcm[kBlockFrames * 2];
};
struct Output {
    std::atomic<const void*> key{nullptr};
    std::atomic<uint32_t> in{0}, out{0};
    std::atomic<uint32_t> lost{0};
    int64_t heard_ns = 0;  // the recorder's thread: when a block was last there
    Block blocks[kBlocks];
};
std::atomic<Output*> g_outputs{nullptr};

template <class Sample>
void tap(const void* key, const Sample* pcm, uint32_t frames, uint32_t channels, uint32_t rate) {
    Output* const outputs = g_outputs.load(std::memory_order_acquire);
    if (!outputs || !pcm || channels == 0 || rate == 0) return;
    Output* o = nullptr;
    for (uint32_t i = 0; i < kOutputs && !o; ++i) {
        const void* k = outputs[i].key.load(std::memory_order_acquire);
        if (k == key || (k == nullptr && (outputs[i].key.compare_exchange_strong(k, key, std::memory_order_acq_rel) || k == key))) {
            o = &outputs[i];
        }
    }
    if (!o) return;
    int64_t time = now_ns();
    auto value = [&](uint32_t f, uint32_t c) {
        const Sample s = pcm[static_cast<size_t>(f) * channels + c];
        if constexpr (sizeof(Sample) == 2) return static_cast<float>(s) * (1.0f / 32768.0f);
        else return static_cast<float>(s);
    };
    for (uint32_t done = 0; done < frames;) {
        const uint32_t in = o->in.load(std::memory_order_relaxed);
        if (in - o->out.load(std::memory_order_acquire) >= kBlocks) {
            o->lost.fetch_add(frames - done, std::memory_order_relaxed);
            return;
        }
        Block& b = o->blocks[in % kBlocks];
        b.time_ns = time;
        b.rate = rate;
        b.frames = std::min(kBlockFrames, frames - done);
        for (uint32_t i = 0; i < b.frames; ++i) {
            const uint32_t f = done + i;
            float l = value(f, 0), r = channels > 1 ? value(f, 1) : l;
            if (channels >= 6) {  // L R C LFE Ls Rs (Lb Rb)
                const float c = value(f, 2) * 0.7071f;
                l = (l + c + value(f, 4) * 0.7071f) * 0.6f;
                r = (r + c + value(f, 5) * 0.7071f) * 0.6f;
            }
            b.pcm[i * 2] = l;
            b.pcm[i * 2 + 1] = r;
        }
        o->in.store(in + 1, std::memory_order_release);
        done += b.frames;
        time += static_cast<int64_t>(b.frames) * 1'000'000'000 / rate;
    }
}

// --- One recording.
struct Packet {
    bool video;
    AMediaCodecBufferInfo info;
    std::vector<uint8_t> data;
};

// A video encoder at work. Two of them until EncoderContest has chosen.
struct VideoWay {
    AMediaCodec* codec = nullptr;
    std::string name;
    PictureLayout layout;           // of the pictures from memory
    int64_t last_given_us = -1;     // give_frame's thread, then close()
    ShownTimes times;               // Session::mtx
    std::atomic<uint64_t> done{0};  // pictures it has finished
    // The recorder's thread only.
    AMediaFormat* told = nullptr;  // its output's format, until the muxer has it
    std::vector<Packet> packets;   // what it made before it was chosen
    int64_t last_video_us = -1;
    bool end = false;
};

struct Session {
    Format format;
    VideoWay ways[2];                   // [0]: the phone's encoder; [1]: the one on the processor, or none
    std::atomic<int> chosen{-1};        // the way the file is made of; set once, under mtx
    std::atomic<bool> let_go{false};    // give_frame no longer touches the other
    std::atomic<uint64_t> pictures{0};  // taken by one of them at least
    EncoderContest contest;             // mtx
    bool adopted = false;               // the recorder's thread: the chosen one's track is in the muxer
    AMediaCodec* audio = nullptr;
    ANativeWindow* window = nullptr;  // of ways[0]; null: the frames come through give_frame
    AMediaMuxer* muxer = nullptr;
    int fd = -1;
    std::thread thread;
    std::atomic<bool> ending{false};
    std::atomic<uint64_t> bytes{0};
    AAudioStream* mic = nullptr;        // open(), then the recorder's thread
    std::atomic<bool> mic_dead{false};  // its device went away (a headset pulled out)
    std::atomic<bool> mic_on{false};
    int64_t mic_tried_ns = 0;

    std::mutex mtx;
    int64_t start_ns = 0;    // mtx; 0 = no frame yet
    std::string failed;      // mtx

    // The recorder's thread only.
    std::unique_ptr<SoundTrack> track;
    SoundTrack::Voice voices[kOutputs];
    int64_t audio_frames = 0;
    ssize_t video_track = -1, audio_track = -1;
    bool muxing = false, audio_end = false, audio_end_sent = false;
    uint64_t video_packets = 0;
    std::vector<Packet> early;  // before the muxer knows both tracks

    void fail(const std::string& why) {
        std::lock_guard lk(mtx);
        if (!failed.empty()) return;
        failed = why;
        MLR_LOGE(kTag, "The recording stops: %s", why.c_str());
    }
    bool has_failed() {
        std::lock_guard lk(mtx);
        return !failed.empty();
    }
    VideoWay& way() { return ways[std::max(0, chosen.load(std::memory_order_acquire))]; }
};

std::mutex g_open_mtx;
std::unique_ptr<Session> g_session;  // g_open_mtx for open / close; the functions between them run while it stands

constexpr const char* kCpuEncoder = "c2.android.avc.encoder";  // Android's own, H.264

AMediaFormat* video_format(const Format& f, bool hevc, int32_t color, bool cpu = false) {
    // Bits per pixel and frame: a game's picture in motion with small letters on it. HEVC needs about two thirds of it.
    static constexpr double kBits[] = {0.07, 0.13, 0.22};
    const double fps = std::clamp<double>(f.fps, 30.0, 120.0);
    // Twice the frames do not need twice the bits: neighbours are closer to each other.
    const double frames = fps <= 60.0 ? fps : 60.0 + (fps - 60.0) * 0.5;
    double bits = kBits[std::min<uint32_t>(f.quality, 2)] * f.width * f.height * frames * (hevc ? 0.67 : 1.0);
    bits = std::clamp(bits, 3e6, 100e6);
    if (cpu) bits = std::min(bits * 1.3, 12e6);  // it makes the simplest H.264, and takes no more than that
    AMediaFormat* m = AMediaFormat_new();
    AMediaFormat_setString(m, "mime", hevc ? "video/hevc" : "video/avc");
    AMediaFormat_setInt32(m, "width", static_cast<int32_t>(f.width));
    AMediaFormat_setInt32(m, "height", static_cast<int32_t>(f.height));
    AMediaFormat_setInt32(m, "color-format", color);
    AMediaFormat_setInt32(m, "bitrate", static_cast<int32_t>(bits));
    AMediaFormat_setInt32(m, "bitrate-mode", 1);  // variable
    AMediaFormat_setInt32(m, "frame-rate", static_cast<int32_t>(std::lround(fps)));
    AMediaFormat_setInt32(m, "i-frame-interval", 2);
    AMediaFormat_setInt32(m, "max-bframes", 0);  // the frames come out in the order they went in (ShownTimes)
    AMediaFormat_setInt32(m, "priority", 0);     // real time
    // The clock the encoder is given. A recording begun in a slow place goes on in a faster one.
    AMediaFormat_setInt32(m, "operating-rate", static_cast<int32_t>(std::lround(std::max(fps, 60.0))));
    AMediaFormat_setInt32(m, "color-standard", 1);  // BT.709, limited range, SDR
    AMediaFormat_setInt32(m, "color-range", 2);
    AMediaFormat_setInt32(m, "color-transfer", 3);
    return m;
}

// How the encoder wants its pictures in memory. False: it does not say.
bool input_layout(AMediaCodec* c, const Format& f, bool planar, PictureLayout& out) {
    AMediaFormat* const m = AMediaCodec_getInputFormat(c);
    if (!m) return false;
    int32_t row = 0, rows = 0;
    const bool told = AMediaFormat_getInt32(m, "stride", &row) && AMediaFormat_getInt32(m, "slice-height", &rows);
    AMediaFormat_delete(m);
    out = {f.width, f.height, static_cast<uint32_t>(std::max(row, 0)), static_cast<uint32_t>(std::max(rows, 0)), planar};
    return told && out.valid();
}

bool start_video(Session& s, bool hevc, int32_t color) {
    const char* const mime = hevc ? "video/hevc" : "video/avc";
    const bool surface = color == kColorSurface;
    AMediaCodec* c = AMediaCodec_createEncoderByType(mime);
    if (!c) return false;
    AMediaFormat* m = video_format(s.format, hevc, color);
    media_status_t r = AMediaCodec_configure(c, m, nullptr, nullptr, AMEDIACODEC_CONFIGURE_FLAG_ENCODE);
    ANativeWindow* w = nullptr;
    if (r == AMEDIA_OK && surface) r = AMediaCodec_createInputSurface(c, &w);
    if (r == AMEDIA_OK && (w || !surface)) r = AMediaCodec_start(c);
    const bool laid_out = r == AMEDIA_OK && !surface && input_layout(c, s.format, color == kColorI420, s.ways[0].layout);
    if (r != AMEDIA_OK || (surface ? !w : !laid_out)) {
        MLR_LOGW(kTag, "%s encoder: %ux%u refused (%d%s): %s", mime, s.format.width, s.format.height, static_cast<int>(r),
                 r == AMEDIA_OK ? ", no picture layout" : "", AMediaFormat_toString(m));
        if (w) ANativeWindow_release(w);
        AMediaCodec_delete(c);
        AMediaFormat_delete(m);
        return false;
    }
    char* name = nullptr;
    const bool named = AMediaCodec_getName(c, &name) == AMEDIA_OK && name;
    MLR_LOGI(kTag, "Video encoder %s: %s", named ? name : "?", AMediaFormat_toString(m));
    s.ways[0].name = named ? name : "?";
    if (named) AMediaCodec_releaseName(c, name);
    AMediaFormat_delete(m);
    if (surface) {
        MLR_LOGI(kTag, "Its pictures go through its surface (RGBA)");
    } else {
        MLR_LOGI(kTag, "Its pictures come from memory: %s, %u bytes a line, %u lines", s.ways[0].layout.planar ? "I420" : "NV12",
                 s.ways[0].layout.row, s.ways[0].layout.rows);
    }
    s.ways[0].codec = c;
    s.window = w;
    return true;
}

// The encoder on the processor beside the phone's (EncoderContest). Without it the recording goes on with the phone's alone.
bool start_cpu_video(Session& s) {
    VideoWay& w = s.ways[1];
    if (s.ways[0].name.rfind("c2.android.", 0) == 0 || s.ways[0].name.rfind("OMX.google.", 0) == 0) return false;
    AMediaCodec* const c = AMediaCodec_createCodecByName(kCpuEncoder);
    if (!c) return false;
    AMediaFormat* const m = video_format(s.format, false, kColorNv12, true);
    media_status_t r = AMediaCodec_configure(c, m, nullptr, nullptr, AMEDIACODEC_CONFIGURE_FLAG_ENCODE);
    if (r == AMEDIA_OK) r = AMediaCodec_start(c);
    if (r == AMEDIA_OK && !input_layout(c, s.format, false, w.layout)) {
        w.layout = {s.format.width, s.format.height, s.format.width, s.format.height, false};  // give_to looks at the buffer's size
    }
    MLR_LOGI(kTag, "Encoder on the processor %s: %s%s", kCpuEncoder, r == AMEDIA_OK ? "" : "refused, ", AMediaFormat_toString(m));
    AMediaFormat_delete(m);
    if (r != AMEDIA_OK || !w.layout.valid()) {
        AMediaCodec_delete(c);
        return false;
    }
    w.codec = c;
    w.name = kCpuEncoder;
    return true;
}

// Which encoder goes on, when that can be told; from both threads.
void settle(Session& s, bool ends) {
    std::lock_guard lk(s.mtx);
    if (s.chosen.load(std::memory_order_relaxed) >= 0) return;
    const int64_t since = s.start_ns ? now_ns() - s.start_ns : 0;
    const int c = s.contest.look(since, s.pictures.load(), s.ways[0].done.load(), s.ways[1].done.load(), ends);
    if (c < 0) return;
    const EncoderContest::Counts& n = s.contest.counted;
    MLR_LOGI(kTag, "Two encoders for %.1f s: of %llu pictures %s finished %llu, %s %llu; the recording goes on with %s",
             static_cast<double>(since) / 1e9, static_cast<unsigned long long>(n.pictures), s.ways[0].name.c_str(),
             static_cast<unsigned long long>(n.block), s.ways[1].name.c_str(), static_cast<unsigned long long>(n.cpu),
             s.ways[c].name.c_str());
    s.chosen.store(c, std::memory_order_release);
}

// One of two encoders failed: the recording goes on with the other. False: that one is all there is.
bool other_goes_on(Session& s, const VideoWay& failed) {
    const int k = &failed == &s.ways[1] ? 1 : 0;
    std::lock_guard lk(s.mtx);
    const int chosen = s.chosen.load(std::memory_order_relaxed);
    if (chosen >= 0) return chosen != k;
    MLR_LOGW(kTag, "%s failed; %s goes on alone", s.ways[k].name.c_str(), s.ways[1 - k].name.c_str());
    s.chosen.store(1 - k, std::memory_order_release);
    return true;
}

// No more pictures. The recorder's thread goes on taking what the encoder has ready, so a place in it comes free.
void end_video(Session& s) {
    VideoWay& w = s.way();
    if (s.window) {
        AMediaCodec_signalEndOfInputStream(w.codec);
        return;
    }
    for (int tries = 0; tries < 100; ++tries) {
        const ssize_t i = AMediaCodec_dequeueInputBuffer(w.codec, 20'000);
        if (i >= 0) {
            AMediaCodec_queueInputBuffer(w.codec, static_cast<size_t>(i), 0, 0, static_cast<uint64_t>(w.last_given_us + 1),
                                         AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
            return;
        }
        if (i != AMEDIACODEC_INFO_TRY_AGAIN_LATER) return;
    }
}

bool start_audio(Session& s) {
    AMediaCodec* c = AMediaCodec_createEncoderByType("audio/mp4a-latm");
    if (!c) return false;
    AMediaFormat* m = AMediaFormat_new();
    AMediaFormat_setString(m, "mime", "audio/mp4a-latm");
    AMediaFormat_setInt32(m, "sample-rate", SoundTrack::kRate);
    AMediaFormat_setInt32(m, "channel-count", 2);
    AMediaFormat_setInt32(m, "bitrate", 192000);
    AMediaFormat_setInt32(m, "aac-profile", 2);  // LC
    const bool ok = AMediaCodec_configure(c, m, nullptr, nullptr, AMEDIACODEC_CONFIGURE_FLAG_ENCODE) == AMEDIA_OK &&
                    AMediaCodec_start(c) == AMEDIA_OK;
    AMediaFormat_delete(m);
    if (!ok) {
        AMediaCodec_delete(c);
        return false;
    }
    s.audio = c;
    return true;
}

aaudio_data_callback_result_t mic_heard(AAudioStream* stream, void*, void* pcm, int32_t frames) {
    if (frames > 0) {
        tap_sound(stream, static_cast<const float*>(pcm), static_cast<uint32_t>(frames),
                  static_cast<uint32_t>(AAudioStream_getChannelCount(stream)),
                  static_cast<uint32_t>(AAudioStream_getSampleRate(stream)));
    }
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}
void mic_error(AAudioStream*, void* user, aaudio_result_t) { static_cast<Session*>(user)->mic_dead.store(true); }

void close_mic(Session& s) {
    s.mic_on.store(false, std::memory_order_relaxed);
    if (!s.mic) return;
    AAudioStream_requestStop(s.mic);
    AAudioStream_close(s.mic);
    s.mic = nullptr;
}

bool open_mic(Session& s) {
    s.mic_tried_ns = now_ns();
    s.mic_dead.store(false);
    aaudio_result_t r = AAUDIO_OK;
    // As for a call first: the phone then takes its own speaker out of the voice, or the game would be heard twice.
    for (const aaudio_input_preset_t preset : {AAUDIO_INPUT_PRESET_VOICE_COMMUNICATION, AAUDIO_INPUT_PRESET_GENERIC}) {
        AAudioStreamBuilder* b = nullptr;
        if ((r = AAudio_createStreamBuilder(&b)) != AAUDIO_OK) break;
        AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_INPUT);
        AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_FLOAT);
        AAudioStreamBuilder_setSampleRate(b, SoundTrack::kRate);
        AAudioStreamBuilder_setChannelCount(b, 1);
        AAudioStreamBuilder_setInputPreset(b, preset);
        AAudioStreamBuilder_setDataCallback(b, mic_heard, &s);
        AAudioStreamBuilder_setErrorCallback(b, mic_error, &s);
        r = AAudioStreamBuilder_openStream(b, &s.mic);
        AAudioStreamBuilder_delete(b);
        if (r == AAUDIO_OK) r = AAudioStream_requestStart(s.mic);
        if (r == AAUDIO_OK) {
            s.mic_on.store(true, std::memory_order_relaxed);
            MLR_LOGI(kTag, "Microphone: %d Hz, %d channel(s), preset %d", AAudioStream_getSampleRate(s.mic),
                     AAudioStream_getChannelCount(s.mic), static_cast<int>(preset));
            return true;
        }
        if (s.mic) AAudioStream_close(s.mic);
        s.mic = nullptr;
    }
    MLR_LOGW(kTag, "No microphone: %s", AAudio_convertResultToText(r));
    return false;
}

void write(Session& s, bool video, const uint8_t* data, const AMediaCodecBufferInfo& info) {
    const ssize_t track = video ? s.video_track : s.audio_track;
    if (AMediaMuxer_writeSampleData(s.muxer, static_cast<size_t>(track), data, &info) != AMEDIA_OK) {
        s.fail("the file could not be written");
        return;
    }
    s.bytes.fetch_add(static_cast<uint64_t>(info.size), std::memory_order_relaxed);
}

void start_muxer_if_ready(Session& s) {
    if (s.muxing || s.video_track < 0 || (s.audio && s.audio_track < 0)) return;
    if (AMediaMuxer_start(s.muxer) != AMEDIA_OK) {
        s.fail("the MP4 file could not be started");
        return;
    }
    s.muxing = true;
    for (const Packet& p : s.early) write(s, p.video, p.data.data(), p.info);
    s.early.clear();
}

// The chosen encoder's track and what it has made so far go into the file; the other one ends.
void adopt(Session& s) {
    const int chosen = s.chosen.load(std::memory_order_acquire);
    if (chosen < 0) return;
    if (VideoWay& other = s.ways[1 - chosen]; other.codec && s.let_go.load(std::memory_order_acquire)) {
        AMediaCodec_stop(other.codec);
        AMediaCodec_delete(other.codec);
        other.codec = nullptr;
        other.packets = {};
    }
    VideoWay& w = s.ways[chosen];
    if (s.adopted || !w.told) return;
    s.video_track = AMediaMuxer_addTrack(s.muxer, w.told);
    if (s.video_track < 0) s.fail("the MP4 file does not take the encoder's format");
    AMediaFormat_delete(std::exchange(w.told, nullptr));
    s.adopted = true;
    s.video_packets = w.packets.size();
    for (Packet& p : w.packets) s.early.push_back(std::move(p));
    w.packets = {};
    // Each track's packets are in the order of their times already.
    std::stable_sort(s.early.begin(), s.early.end(),
                     [](const Packet& a, const Packet& b) { return a.info.presentationTimeUs < b.info.presentationTimeUs; });
    start_muxer_if_ready(s);
}

// Everything an encoder has ready; the first wait at most `wait_us`. `w`: a video encoder; null: the sound's.
void drain(Session& s, VideoWay* w, int64_t wait_us) {
    const bool video = w != nullptr;
    AMediaCodec* const codec = video ? w->codec : s.audio;
    bool& end = video ? w->end : s.audio_end;
    while (codec && !end) {
        AMediaCodecBufferInfo info{};
        const ssize_t i = AMediaCodec_dequeueOutputBuffer(codec, &info, wait_us);
        wait_us = 0;
        if (i == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
            AMediaFormat* m = AMediaCodec_getOutputFormat(codec);
            if (video) {
                if (w->told) AMediaFormat_delete(w->told);
                w->told = m;
                adopt(s);
                continue;
            }
            s.audio_track = AMediaMuxer_addTrack(s.muxer, m);
            if (s.audio_track < 0) s.fail("the MP4 file does not take the encoder's format");
            AMediaFormat_delete(m);
            start_muxer_if_ready(s);
            continue;
        }
        if (i == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) continue;
        if (i < 0) {
            if (i == AMEDIACODEC_INFO_TRY_AGAIN_LATER || (video && other_goes_on(s, *w))) return;
            s.fail(video ? "the video encoder stopped" : "the sound encoder stopped");
            return;
        }
        size_t cap = 0;
        const uint8_t* const buf = AMediaCodec_getOutputBuffer(codec, static_cast<size_t>(i), &cap);
        if (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) end = true;
        if (buf && info.size > 0 && !(info.flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG)) {
            info.offset = 0;
            if (video) {
                std::lock_guard lk(s.mtx);
                const int64_t us = (w->times.shown(info.presentationTimeUs * 1000) - s.start_ns) / 1000;
                info.presentationTimeUs = std::max(us, w->last_video_us + 1);
                w->last_video_us = info.presentationTimeUs;
                w->done.fetch_add(1, std::memory_order_relaxed);
                if (s.adopted) ++s.video_packets;
            }
            info.flags &= kKeyFrame;
            // s.fail() takes s.mtx, which is free again here.
            if (video && !s.adopted) {
                if (w->packets.size() >= 1500) s.fail("the video encoder gave no format");
                else w->packets.push_back({video, info, std::vector<uint8_t>(buf, buf + info.size)});
            } else if (s.muxing) {
                write(s, video, buf, info);
            } else if (s.early.size() < 3000) {
                s.early.push_back({video, info, std::vector<uint8_t>(buf, buf + info.size)});
            } else {
                s.fail("an encoder gave no format");
            }
        }
        AMediaCodec_releaseOutputBuffer(codec, static_cast<size_t>(i), false);
    }
}

// The outputs' sound since the last call into the track, and what is finished of it into the encoder.
void feed_sound(Session& s, int64_t start_ns) {
    if (!s.audio || start_ns == 0 || s.audio_end_sent) return;
    if (!s.track) s.track = std::make_unique<SoundTrack>(start_ns);
    Output* const outputs = g_outputs.load(std::memory_order_acquire);
    for (uint32_t i = 0; outputs && i < kOutputs; ++i) {
        Output& o = outputs[i];
        uint32_t out = o.out.load(std::memory_order_relaxed);
        // The place of an output that ended (a movie, a queue of one sound) goes to another.
        const int64_t now = now_ns();
        if (out != o.in.load(std::memory_order_acquire) || o.heard_ns == 0) {
            o.heard_ns = now;
        } else if (o.key.load(std::memory_order_relaxed) && now - o.heard_ns > 10'000'000'000) {
            o.key.store(nullptr, std::memory_order_release);
            s.voices[i] = {};
        }
        for (const uint32_t in = o.in.load(std::memory_order_acquire); out != in; ++out) {
            const Block& b = o.blocks[out % kBlocks];
            s.track->add(s.voices[i], b.time_ns, b.pcm, b.frames, b.rate);
            o.out.store(out + 1, std::memory_order_release);
        }
    }
    const bool ending = s.ending.load(std::memory_order_acquire);
    const int64_t until = now_ns() - (ending ? 0 : kSoundDelayNs);
    float pcm[1024 * 2];
    for (;;) {
        // The encoder's buffer first: what is taken from the track has to go somewhere.
        if (!ending && until - start_ns < (s.track->taken() + 1024) * 1'000'000'000 / SoundTrack::kRate) return;
        const ssize_t i = AMediaCodec_dequeueInputBuffer(s.audio, ending ? 5000 : 0);
        if (i < 0) return;
        size_t cap = 0;
        auto* const buf = reinterpret_cast<int16_t*>(AMediaCodec_getInputBuffer(s.audio, static_cast<size_t>(i), &cap));
        const uint32_t n = buf ? s.track->take(pcm, static_cast<uint32_t>(std::min<size_t>(1024, cap / 4)), until) : 0;
        for (uint32_t k = 0; k < n * 2; ++k) buf[k] = static_cast<int16_t>(std::lround(pcm[k] * 32767.0f));
        const bool last = ending && n < 1024;
        AMediaCodec_queueInputBuffer(s.audio, static_cast<size_t>(i), 0, n * 4,
                                     static_cast<uint64_t>(s.audio_frames * 1'000'000 / SoundTrack::kRate),
                                     last ? AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM : 0);
        s.audio_frames += n;
        if (last) {
            s.audio_end_sent = true;
            return;
        }
    }
}

void run(Session& s) {
    pthread_setname_np(pthread_self(), "mlr-rec-file");
    int64_t end_by = 0, space_at = 0;
    while (!s.has_failed()) {
        int64_t start = 0;
        {
            std::lock_guard lk(s.mtx);
            start = s.start_ns;
        }
        if (s.mic_dead.load() && now_ns() - s.mic_tried_ns > 1'000'000'000) {
            close_mic(s);
            if (!open_mic(s)) s.mic_dead.store(true);  // again in a second
        }
        feed_sound(s, start);
        drain(s, nullptr, 0);
        if (s.chosen.load(std::memory_order_acquire) < 0) {
            drain(s, &s.ways[0], 0);
            drain(s, &s.ways[1], 4000);
            settle(s, false);
        } else {
            adopt(s);
            drain(s, &s.way(), kPictureWaitUs);
        }
        const int64_t now = now_ns();
        if (s.ending.load(std::memory_order_acquire)) {
            if (end_by == 0) end_by = now + 4'000'000'000;
            if (start == 0 || (s.adopted && s.way().end && (!s.audio || s.audio_end)) || now > end_by) break;
        } else if (now - space_at > 2'000'000'000) {
            space_at = now;
            struct statvfs v{};
            if (::fstatvfs(s.fd, &v) == 0 && static_cast<uint64_t>(v.f_bavail) * v.f_frsize < kMinFree) s.fail("the storage is full");
        }
    }
}

void free_codecs(Session& s) {
    for (AMediaCodec* c : {s.ways[0].codec, s.ways[1].codec, s.audio}) {
        if (!c) continue;
        AMediaCodec_stop(c);
        AMediaCodec_delete(c);
    }
    s.ways[0].codec = s.ways[1].codec = s.audio = nullptr;
    for (VideoWay& w : s.ways) {
        if (w.told) AMediaFormat_delete(std::exchange(w.told, nullptr));
    }
    if (s.window) ANativeWindow_release(s.window);
    s.window = nullptr;
}

}  // namespace

std::atomic<bool> g_tapping{false};

void tap_sound_now(const void* key, const float* pcm, uint32_t frames, uint32_t channels, uint32_t rate) {
    tap(key, pcm, frames, channels, rate);
}
void tap_sound_now(const void* key, const int16_t* pcm, uint32_t frames, uint32_t channels, uint32_t rate) {
    tap(key, pcm, frames, channels, rate);
}

bool open(const Format& format, ANativeWindow** surface, std::string* error) {
    std::lock_guard lk(g_open_mtx);
    auto no = [&](const char* why) {
        if (error) *error = why;
        MLR_LOGE(kTag, "No recording: %s (%s)", why, format.path.c_str());
        return false;
    };
    if (g_session) return no("a recording is running already");
    auto s = std::make_unique<Session>();
    s->format = format;
    s->fd = ::open(format.path.c_str(), O_CREAT | O_TRUNC | O_RDWR | O_CLOEXEC, 0664);
    if (s->fd < 0) return no("the file could not be made");
    auto drop = [&](const char* why) {
        close_mic(*s);
        free_codecs(*s);
        if (s->muxer) AMediaMuxer_delete(s->muxer);
        ::close(s->fd);
        ::unlink(format.path.c_str());
        return no(why);
    };
    bool ok = false;
    for (const bool hevc : {true, false}) {
        if (hevc && !format.hevc) continue;
        for (const int32_t color : {kColorNv12, kColorI420, kColorSurface}) {
            if (!ok && (color == kColorSurface || !format.surface)) ok = start_video(*s, hevc, color);
        }
    }
    if (!ok) return drop("the phone's video encoder refused this size");
    if (s->window || !start_cpu_video(*s)) s->chosen.store(0);
    if (!start_audio(*s)) {
        MLR_LOGW(kTag, "No sound encoder: the recording has no sound");
    } else if (format.microphone) {
        open_mic(*s);
    }
    s->muxer = AMediaMuxer_new(s->fd, AMEDIAMUXER_OUTPUT_FORMAT_MPEG_4);
    if (!s->muxer) return drop("the MP4 file could not be started");
    if (format.turn) AMediaMuxer_setOrientationHint(s->muxer, format.turn);
    if (!g_outputs.load(std::memory_order_acquire)) g_outputs.store(new Output[kOutputs], std::memory_order_release);
    MLR_LOGI(kTag, "Recording %ux%u, turned %d degrees for the player, about %u frames a second, quality %u -> %s", format.width,
             format.height, format.turn, format.fps, format.quality, format.path.c_str());
    g_session = std::move(s);
    Session& live = *g_session;
    live.thread = std::thread([&live] { run(live); });
    *surface = live.window;
    return true;
}

namespace {
void frame_begins(Session* s, VideoWay& w, int64_t from_ns, int64_t to_ns, int64_t shown_ns);

Given give_to(Session* s, VideoWay& w, const uint8_t* nv12, uint32_t row, int64_t shown_ns, int64_t wait_us) {
    const ssize_t i = AMediaCodec_dequeueInputBuffer(w.codec, wait_us);
    if (i == AMEDIACODEC_INFO_TRY_AGAIN_LATER) return Given::Busy;
    size_t cap = 0;
    uint8_t* const to = i >= 0 ? AMediaCodec_getInputBuffer(w.codec, static_cast<size_t>(i), &cap) : nullptr;
    if (!to || cap < w.layout.least_bytes()) {
        MLR_LOGE(kTag, "The buffer of %s: %zd, %zu bytes, %zu needed", w.name.c_str(), i, cap, w.layout.least_bytes());
        return Given::Failed;
    }
    put_picture(nv12, row, w.layout, to);
    frame_begins(s, w, shown_ns, shown_ns, shown_ns);  // before the encoder can give it back
    w.last_given_us = std::max(shown_ns / 1000, w.last_given_us + 1);
    return AMediaCodec_queueInputBuffer(w.codec, static_cast<size_t>(i), 0, std::min(cap, w.layout.bytes()),
                                        static_cast<uint64_t>(w.last_given_us), 0) == AMEDIA_OK
               ? Given::Taken
               : Given::Failed;
}

// The picture for both encoders; one that has no room soon goes without it, one that fails leaves the recording to the other.
Given give_both(Session* s, const uint8_t* nv12, uint32_t row, int64_t shown_ns) {
    Given each[2];
    for (int k = 0; k < 2; ++k) each[k] = give_to(s, s->ways[k], nv12, row, shown_ns, 0);
    for (int k = 0; k < 2; ++k) {
        if (each[k] == Given::Busy) each[k] = give_to(s, s->ways[k], nv12, row, shown_ns, 3000);
    }
    if (each[0] == Given::Failed && each[1] == Given::Failed) return Given::Failed;
    for (int k = 0; k < 2; ++k) {
        if (each[k] == Given::Failed) return other_goes_on(*s, s->ways[k]) ? each[1 - k] : Given::Failed;
    }
    return each[0] == Given::Taken ? each[0] : each[1];
}
}  // namespace

Given give_frame(const uint8_t* nv12, uint32_t row, int64_t shown_ns) {
    Session* const s = g_session.get();
    if (!s || s->has_failed()) return Given::Failed;
    const int chosen = s->chosen.load(std::memory_order_acquire);
    if (chosen >= 0) s->let_go.store(true, std::memory_order_release);
    const Given given = chosen < 0 ? give_both(s, nv12, row, shown_ns) : give_to(s, s->ways[chosen], nv12, row, shown_ns, 5000);
    if (given == Given::Taken) s->pictures.fetch_add(1, std::memory_order_relaxed);
    if (given == Given::Failed) s->fail("the video encoder took no picture");
    return given;
}

void frame_sent(int64_t from_ns, int64_t to_ns, int64_t shown_ns) {
    if (Session* const s = g_session.get()) frame_begins(s, s->ways[0], from_ns, to_ns, shown_ns);
}

namespace {
void frame_begins(Session* s, VideoWay& w, int64_t from_ns, int64_t to_ns, int64_t shown_ns) {
    const bool first = !g_tapping.load(std::memory_order_relaxed);
    if (first) {
        // What is still in the rings is from the recording before; nobody reads or writes them now.
        Output* const outputs = g_outputs.load(std::memory_order_acquire);
        for (uint32_t i = 0; outputs && i < kOutputs; ++i) {
            outputs[i].lost.store(0, std::memory_order_relaxed);
            outputs[i].out.store(outputs[i].in.load(std::memory_order_relaxed), std::memory_order_relaxed);
            outputs[i].heard_ns = 0;
            outputs[i].key.store(nullptr, std::memory_order_relaxed);
        }
    }
    {
        std::lock_guard lk(s->mtx);
        w.times.sent(from_ns, to_ns, shown_ns);
        if (s->start_ns == 0) s->start_ns = shown_ns;
    }
    if (first) g_tapping.store(true, std::memory_order_release);
}
}  // namespace

std::string failure() {
    Session* const s = g_session.get();
    if (!s) return "";
    std::lock_guard lk(s->mtx);
    return s->failed;
}

uint64_t bytes_written() {
    Session* const s = g_session.get();
    return s ? s->bytes.load(std::memory_order_relaxed) : 0;
}

bool microphone_running() {
    Session* const s = g_session.get();
    return s && s->mic_on.load(std::memory_order_relaxed);
}

bool close(std::string* error) {
    std::lock_guard lk(g_open_mtx);
    if (!g_session) return false;
    Session& s = *g_session;
    const int64_t t0 = now_ns();
    g_tapping.store(false, std::memory_order_release);
    settle(s, true);
    s.let_go.store(true, std::memory_order_release);  // this is give_frame's thread
    end_video(s);
    s.ending.store(true, std::memory_order_release);
    if (s.thread.joinable()) s.thread.join();
    close_mic(s);
    free_codecs(s);
    std::string why = s.failed;
    bool ok = s.muxing && s.video_packets > 0;
    // A recording cut short by a failure is still a file as far as it goes.
    if (s.muxing && AMediaMuxer_stop(s.muxer) != AMEDIA_OK) {
        ok = false;
        if (why.empty()) why = "the file could not be finished";
    }
    AMediaMuxer_delete(s.muxer);
    ::fsync(s.fd);
    ::close(s.fd);
    if (!ok) {
        if (why.empty()) why = "the game showed no frame";
        ::unlink(s.format.path.c_str());
    }
    uint32_t lost = 0, outputs_used = 0;
    if (Output* const outputs = g_outputs.load(std::memory_order_acquire)) {
        for (uint32_t i = 0; i < kOutputs; ++i) {
            lost += outputs[i].lost.load(std::memory_order_relaxed);
            outputs_used += outputs[i].key.load(std::memory_order_relaxed) != nullptr;
        }
    }
    MLR_LOGI(kTag, "Recording %s: %.1f s, %llu video frames in the file, %.1f s of sound from %u outputs (%u frames lost), %llu "
             "MiB, finished in %lld ms%s%s",
             ok ? "saved" : "failed", static_cast<double>(std::max<int64_t>(0, s.way().last_video_us)) / 1e6,
             static_cast<unsigned long long>(s.video_packets), static_cast<double>(s.audio_frames) / SoundTrack::kRate,
             outputs_used, lost, static_cast<unsigned long long>(s.bytes.load() >> 20),
             static_cast<long long>((now_ns() - t0) / 1'000'000), why.empty() ? "" : ": ", why.c_str());
    if (error) *error = why;
    g_session.reset();
    return ok;
}

}  // namespace machlator::media::recorder

#else

namespace machlator::media::recorder {

std::atomic<bool> g_tapping{false};
bool open(const Format&, ANativeWindow**, std::string* error) {
    if (error) *error = "recording needs Android";
    return false;
}
Given give_frame(const uint8_t*, uint32_t, int64_t) { return Given::Failed; }
void frame_sent(int64_t, int64_t, int64_t) {}
std::string failure() { return ""; }
uint64_t bytes_written() { return 0; }
bool microphone_running() { return false; }
bool close(std::string*) { return false; }
void tap_sound_now(const void*, const float*, uint32_t, uint32_t, uint32_t) {}
void tap_sound_now(const void*, const int16_t*, uint32_t, uint32_t, uint32_t) {}

}  // namespace machlator::media::recorder

#endif
