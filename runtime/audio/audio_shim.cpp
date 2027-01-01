#include "audio_shim.hpp"

#if defined(__ANDROID__) || defined(MLR_LINUX_HOST)
#include <aaudio/AAudio.h>
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <dirent.h>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#include <unordered_set>
#include <utility>
#include <vector>

#include "../core/logger.hpp"
#include "../darwin/thread_policy.hpp"
#include "../loader/macho_mapper.hpp"
#include "../media/game_recorder.hpp"
#include "../objc/objc_runtime.hpp"
#include "audio_abi.hpp"
#include "audio_channels.hpp"
#include "audio_converter.hpp"
#include "audio_mixer.hpp"
#include "av_graph.hpp"
#include "hidden_sound.hpp"
#include "pi_mutex.hpp"

namespace machlator::frameworks {
void* cf_make_string(const std::string& utf8);  // frameworks_core.cpp: a new CFString, +1
// darwin_compat_shims.cpp; weak: the device tests link the audio code without it (no run loops there).
__attribute__((weak)) void* rl_source_create_host(void* info, void (*perform)(void*));
__attribute__((weak)) void rl_source_schedule_host(void* run_loop, void* source, void* mode, bool add);
}

namespace machlator::audio {
namespace {

constexpr const char* kTag = "MLR_AUD";

std::string fourcc_str(uint32_t v) {
    std::string s;
    for (int sh = 24; sh >= 0; sh -= 8) {
        char c = static_cast<char>((v >> sh) & 0xFF);
        s.push_back((c >= 32 && c < 127) ? c : '?');
    }
    return s;
}

#if defined(__ANDROID__) || defined(MLR_LINUX_HOST)
// How much of an output stream's sound lies ready. A low latency stream starts with two bursts (384 frames, 8 ms): a
// callback that asks for 512 frames, or one that waits for a core while the game has every core busy, leaves the device
// without sound for a moment and the player hears a crackle. The buffer starts at two callbacks and grows by a burst each
// time the device ran dry, up to the stream's capacity, as AAudio's documentation advises.
struct OutputBuffer {
    std::atomic<int32_t> size{0}, dry{0};
    int32_t seen = 0;  // the audio thread's
    // Before the stream starts. `callback_frames`: what one callback is asked for, 0 = a burst.
    void opened(AAudioStream* s, int32_t callback_frames) {
        const int32_t burst = std::max(1, AAudioStream_getFramesPerBurst(s));
        const int32_t want = std::max(callback_frames, burst) * 2;
        const int32_t have = AAudioStream_getBufferSizeInFrames(s);
        const int32_t got = want > have ? AAudioStream_setBufferSizeInFrames(s, want) : have;
        size.store(got > 0 ? got : have);
        seen = 0;
    }
    void callback(AAudioStream* s) {
        const int32_t n = AAudioStream_getXRunCount(s);
        if (n <= seen) return;
        dry.fetch_add(n - seen, std::memory_order_relaxed);
        seen = n;
        const int32_t now = AAudioStream_getBufferSizeInFrames(s);
        if (now >= AAudioStream_getBufferCapacityInFrames(s)) return;
        const int32_t got = AAudioStream_setBufferSizeInFrames(s, now + std::max(1, AAudioStream_getFramesPerBurst(s)));
        if (got > 0) size.store(got, std::memory_order_relaxed);
    }
};
#endif

// One instance stands for both an AUGraph and its output unit (AUGraphNodeInfo hands the graph out as the
// unit), and for a unit made with AudioComponentInstanceNew. `format` is the client-side format the guest
// set on the input scope (kAudioUnitProperty_StreamFormat); the render callback is called with an
// AudioBufferList laid out for it and its output is converted to the interleaved float AAudio stream.
// A mixer node ('aumx') of a graph is an instance of its own with `mixer`; the output plays it once they are connected.
struct AUGraphInstance;
struct AudioComponentDescription {
    uint32_t type, subtype, manufacturer, flags, flags_mask;
};
struct GraphNode {
    int32_t id;
    AudioComponentDescription desc;
    AUGraphInstance* unit;
};
struct AUGraphInstance {
    std::unique_ptr<MixerUnit> mixer;         // this is a mixer unit
    std::atomic<MixerUnit*> source{nullptr};  // the mixer this output plays instead of `callback`
    std::mutex nodes_mtx;
    std::vector<GraphNode> nodes;  // a graph's
    PiMutex notify_mtx;
    std::vector<CallbackStruct> notifies;  // an output unit's; a mixer has its own
    AURenderCallback callback = nullptr;
    void* refcon = nullptr;
    StreamDesc format = default_stream_desc();
    uint32_t sample_rate = 48000;
    uint32_t channels = 2;  // AAudio stream channel count (<= 2)
    std::atomic<bool> running{false};
    // Render diagnostics (audio thread only, read by the log lines it writes itself).
    uint64_t render_calls = 0;
    uint64_t rendered_frames = 0;
    uint64_t error_calls = 0;
    float peak = 0.0f;
    std::chrono::steady_clock::time_point next_report{};
    std::vector<float> planar;  // kMaxRenderChannels * kMaxFramesPerSlice scratch
#if defined(__ANDROID__) || defined(MLR_LINUX_HOST)
    AAudioStream* stream = nullptr;
    OutputBuffer buffer;
    uint32_t gaps = 0;  // the audio thread's: callbacks whose sound ended early
#endif
    std::atomic<int> in_callback{0};  // the render callback is running (AudioOutputUnitStop waits for it)
    std::atomic<bool> disposed{false};  // instances are never deleted: a second dispose or a late start finds this set
};
thread_local const AUGraphInstance* t_rendering = nullptr;
struct RenderMark {
    AUGraphInstance* g;
    explicit RenderMark(AUGraphInstance* graph) : g(graph) {
        if (!g) return;
        g->in_callback.fetch_add(1);
        t_rendering = g;
    }
    ~RenderMark() {
        if (!g) return;
        t_rendering = nullptr;
        g->in_callback.fetch_sub(1);
    }
};

// Output gain (launcher / in-game panel "Volume", 0.1.41). Wwise's mix is mastered for desktop speakers and
// headphones: log 090608 shows it passed through at full scale (peaks 0.1-0.77), which sounds quiet on a phone
// speaker at full system volume. The gain applies to every AAudio stream; above kKnee a soft limiter bends the
// samples toward 1.0 instead of clipping them.
std::atomic<float> g_output_gain{2.0f};

// Set when the app is ending (NSApp -run returns): no audio callback may enter the game's code after that, because
// the game is about to free the objects those callbacks read while the AAudio threads are still running.
std::atomic<bool> g_audio_exit{false};

// The last step of every output: the gain, or silence while the game's screen is hidden (hidden_sound.hpp).
void apply_output_gain(float* buf, size_t n) {
    if (hidden_sound() != HiddenSound::kHeard) {
        std::memset(buf, 0, n * sizeof(float));
        return;
    }
    const float g = g_output_gain.load(std::memory_order_relaxed);
    if (g == 1.0f) return;
    constexpr float kKnee = 0.8f;
    constexpr float kRange = 1.0f - kKnee;
    for (size_t i = 0; i < n; ++i) {
        const float y = buf[i] * g;
        const float a = std::fabs(y);
        buf[i] = a <= kKnee ? y : std::copysign(kKnee + kRange * std::tanh((a - kKnee) / kRange), y);
    }
}

// Every AUGraph / AudioUnit instance ever made: audio_shutdown_for_exit walks them. Instances are never deleted
// (dispose_au_graph keeps them), so the pointers stay valid for the whole process.
std::mutex g_au_instances_mtx;
std::vector<AUGraphInstance*> g_au_instances;

AUGraphInstance* new_au_instance() {
    auto* g = new AUGraphInstance();
    std::lock_guard lock(g_au_instances_mtx);
    g_au_instances.push_back(g);
    return g;
}

#if defined(__ANDROID__) || defined(MLR_LINUX_HOST)
// True when the game's sound ends inside the callback's frames: samples first, nothing but exact zeros at the end. A
// sound engine that did not have its next block ready fills the rest like this.
bool ends_early(const float* out, size_t frames, size_t channels) {
    constexpr size_t kTail = 16;
    if (frames < kTail * 4) return false;
    const size_t n = frames * channels;
    for (size_t i = n - kTail * channels; i < n; ++i) {
        if (out[i] != 0.0f) return false;
    }
    float first = 0.0f;
    for (size_t i = 0; i < n / 4; ++i) first = std::max(first, std::fabs(out[i]));
    return first > 0.001f;
}

// Reads `n` samples of channel `c` from the guest-rendered buffers as floats, one into every `out_step`-th of `out`.
void read_channel(const StreamDesc& fmt, const AudioBufferList* abl, uint32_t c, size_t n, float* out, size_t out_step) {
    const bool planar = (fmt.mFormatFlags & kFmtFlagNonInterleaved) != 0;
    const auto* base = static_cast<const uint8_t*>(abl->mBuffers[planar ? c : 0].mData);
    if (!base) {
        for (size_t f = 0; f < n; ++f) out[f * out_step] = 0.0f;
        return;
    }
    const size_t bytes = pcm_sample_bytes(fmt);
    if (planar) return read_pcm_samples(fmt, base, bytes, n, out, out_step);
    read_pcm_samples(fmt, base + c * bytes, bytes * std::max<uint32_t>(1, fmt.mChannelsPerFrame), n, out, out_step);
}

// The output unit's own render notifications, before and after a slice.
void notify_output(AUGraphInstance* g, uint32_t when, const AudioTimeStamp& ts, uint32_t frames, AudioBufferList* abl) {
    std::array<CallbackStruct, 8> list;
    size_t n;
    {
        std::lock_guard lock(g->notify_mtx);
        n = std::min(g->notifies.size(), list.size());
        std::copy_n(g->notifies.begin(), n, list.begin());
    }
    for (size_t i = 0; i < n; ++i) {
        uint32_t flags = when;
        list[i].proc(list[i].refcon, &flags, &ts, 0, frames, abl);
    }
}

// A graph whose output plays a mixer.
void render_mixer(AUGraphInstance* g, MixerUnit& mixer, float* out, uint32_t out_ch, uint32_t frames) {
    constexpr uint32_t kSlice = MixerUnit::kSlice;
    float left[kSlice], right[kSlice];
    for (uint32_t done = 0; done < frames;) {
        const uint32_t n = std::min(frames - done, kSlice);
        AudioTimeStamp ts{};
        ts.mSampleTime = static_cast<double>(g->rendered_frames);
        ts.mHostTime = static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
        ts.mRateScalar = 1.0;
        ts.mFlags = 0x7;  // SampleTimeValid | HostTimeValid | RateScalarValid
        struct {
            uint32_t n;
            AudioBuffer b[2];
        } planes{2, {{1, n * 4, left}, {1, n * 4, right}}};
        auto* abl = reinterpret_cast<AudioBufferList*>(&planes);
        notify_output(g, kRenderFlagPreRender, ts, n, abl);
        mixer.render(left, right, n, ts.mHostTime);
        notify_output(g, kRenderFlagPostRender, ts, n, abl);
        float* dst = out + static_cast<size_t>(done) * out_ch;
        for (uint32_t f = 0; f < n; ++f) {
            for (uint32_t c = 0; c < out_ch; ++c) dst[static_cast<size_t>(f) * out_ch + c] = c == 0 ? left[f] : right[f];
            g->peak = std::max(g->peak, std::max(std::fabs(left[f]), std::fabs(right[f])));
        }
        ++g->render_calls;
        g->rendered_frames += n;
        done += n;
    }
}

aaudio_data_callback_result_t aaudio_callback(
    AAudioStream* stream,
    void* user_data,
    void* audio_data,
    int32_t num_frames) {
    auto* g = static_cast<AUGraphInstance*>(user_data);
    const uint32_t out_ch = g ? g->channels : 2;
    auto* out = static_cast<float*>(audio_data);
    const size_t out_bytes = static_cast<size_t>(num_frames) * out_ch * sizeof(float);
    if (g_audio_exit.load(std::memory_order_acquire)) {
        if (g) g->running.store(false, std::memory_order_relaxed);
        std::memset(audio_data, 0, out_bytes);
        return AAUDIO_CALLBACK_RESULT_STOP;
    }
    const RenderMark mark(g);
    if (g) g->buffer.callback(stream);
    if (g && hidden_sound() == HiddenSound::kHeld) {
        std::memset(audio_data, 0, out_bytes);
        return g->disposed.load() ? AAUDIO_CALLBACK_RESULT_STOP : AAUDIO_CALLBACK_RESULT_CONTINUE;
    }
    MixerUnit* const mixer = g ? g->source.load() : nullptr;
    if (!g || (!g->callback && !mixer) || !g->running.load()) {
        std::memset(audio_data, 0, out_bytes);
        return g && g->disposed.load() ? AAUDIO_CALLBACK_RESULT_STOP : AAUDIO_CALLBACK_RESULT_CONTINUE;
    }

    const StreamDesc fmt = g->format;
    const uint32_t src_ch = std::clamp<uint32_t>(fmt.mChannelsPerFrame, 1, kMaxRenderChannels);
    const bool non_interleaved = (fmt.mFormatFlags & kFmtFlagNonInterleaved) != 0;
    const uint32_t bytes_per_sample = std::max<uint32_t>(1, fmt.mBitsPerChannel / 8);
    if (g->planar.size() < static_cast<size_t>(kMaxRenderChannels) * kMaxFramesPerSlice * 2) {
        g->planar.assign(static_cast<size_t>(kMaxRenderChannels) * kMaxFramesPerSlice * 2, 0.0f);  // 8-byte samples fit
    }

    // AudioBufferList with one buffer per channel (non-interleaved) or a single interleaved buffer.
    alignas(16) uint8_t abl_storage[sizeof(uint32_t) * 2 + sizeof(AudioBuffer) * kMaxRenderChannels]{};
    auto* abl = reinterpret_cast<AudioBufferList*>(abl_storage);

    uint32_t done = 0;
    if (mixer) {
        render_mixer(g, *mixer, out, out_ch, static_cast<uint32_t>(num_frames));
        done = static_cast<uint32_t>(num_frames);
    }
    while (done < static_cast<uint32_t>(num_frames)) {
        const uint32_t n = std::min<uint32_t>(static_cast<uint32_t>(num_frames) - done, kMaxFramesPerSlice);
        auto* scratch = reinterpret_cast<uint8_t*>(g->planar.data());
        std::memset(scratch, 0, static_cast<size_t>(src_ch) * n * bytes_per_sample);
        if (non_interleaved) {
            abl->mNumberBuffers = src_ch;
            for (uint32_t c = 0; c < src_ch; ++c) {
                abl->mBuffers[c].mNumberChannels = 1;
                abl->mBuffers[c].mDataByteSize = n * bytes_per_sample;
                abl->mBuffers[c].mData = scratch + static_cast<size_t>(c) * kMaxFramesPerSlice * 8;
            }
        } else {
            abl->mNumberBuffers = 1;
            abl->mBuffers[0].mNumberChannels = src_ch;
            abl->mBuffers[0].mDataByteSize = n * src_ch * bytes_per_sample;
            abl->mBuffers[0].mData = scratch;
        }

        uint32_t flags = 0;
        AudioTimeStamp ts{};
        ts.mSampleTime = static_cast<double>(g->rendered_frames);
        ts.mHostTime = static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
        ts.mRateScalar = 1.0;
        ts.mFlags = 0x7;  // SampleTimeValid | HostTimeValid | RateScalarValid
        notify_output(g, kRenderFlagPreRender, ts, n, abl);
        const int32_t err = g->callback(g->refcon, &flags, &ts, 0, n, abl);
        notify_output(g, kRenderFlagPostRender, ts, n, abl);
        ++g->render_calls;
        g->rendered_frames += n;
        if (g->render_calls == 1) {
            MLR_LOGI(kTag, "AU render callback: first call (%u frames, %u ch %s, %u-bit %s) -> err %d, flags 0x%x",
                     n, src_ch, non_interleaved ? "planar" : "interleaved", fmt.mBitsPerChannel,
                     (fmt.mFormatFlags & kFmtFlagFloat) ? "float" : "int", err, flags);
        }
        float* dst = out + static_cast<size_t>(done) * out_ch;
        if (err != 0) {
            ++g->error_calls;
            std::memset(dst, 0, static_cast<size_t>(n) * out_ch * sizeof(float));
        } else {
            for (uint32_t c = 0; c < out_ch; ++c) read_channel(fmt, abl, std::min(c, src_ch - 1), n, dst + c, out_ch);
            float peak = g->peak;
            for (size_t i = 0; i < static_cast<size_t>(n) * out_ch; ++i) peak = std::max(peak, std::fabs(dst[i]));
            g->peak = peak;
        }
        done += n;
    }
    if (ends_early(out, static_cast<size_t>(num_frames), out_ch)) ++g->gaps;
    apply_output_gain(out, static_cast<size_t>(num_frames) * out_ch);
    media::recorder::tap_sound(g, out, static_cast<uint32_t>(num_frames), out_ch, static_cast<uint32_t>(g->sample_rate));

    const auto now = std::chrono::steady_clock::now();
    if (now >= g->next_report) {
        if (g->next_report.time_since_epoch().count() != 0) {
            MLR_LOGI(kTag, "AU render: %llu calls, %llu frames, %llu errors, peak %.4f since last report; device ran dry %d "
                     "times, game's sound ended early %u times; buffer %d frames",
                     static_cast<unsigned long long>(g->render_calls), static_cast<unsigned long long>(g->rendered_frames),
                     static_cast<unsigned long long>(g->error_calls), static_cast<double>(g->peak),
                     g->buffer.dry.exchange(0, std::memory_order_relaxed), std::exchange(g->gaps, 0u),
                     g->buffer.size.load(std::memory_order_relaxed));
            if (mixer) {
                const MixerUnit::Stats st = mixer->stats();
                MLR_LOGI(kTag, "AU mixer: %u sounds playing, %llu callback errors (last %d)", st.playing,
                         static_cast<unsigned long long>(st.errors), st.last_error);
            }
            g->peak = 0.0f;
        }
        g->next_report = now + std::chrono::seconds(10);
    }
    // Disposed from this callback, which cannot close its own stream: STOP ends it.
    return g->disposed.load() ? AAUDIO_CALLBACK_RESULT_STOP : AAUDIO_CALLBACK_RESULT_CONTINUE;
}

// --- A dead stream is opened again (AUGraph / AudioUnit output) ------------------------------------------------------
// AAudio ends a stream when the output device changes (headphones plugged or pulled, Bluetooth connecting): it reports
// AAUDIO_ERROR_DISCONNECTED and never calls the data callback again. The AVAudioEngine path has reopened its stream
// since 0.1.95; this path and the AudioQueue one had no error callback until 2026-12-08, so a game on them stayed silent
// until its next start. A stream may not be closed from its own error callback: a short-lived thread closes it and opens
// a new one on the current default device. g_au_streams_mtx guards every open / close / swap of AUGraphInstance::stream
// and the `disposed` checks before them (the data callback takes no lock, so closing under it cannot deadlock; a
// dispose from the callback takes none either).
std::mutex g_au_streams_mtx;

void au_aaudio_error_callback(AAudioStream* stream, void* user, aaudio_result_t error);

// Opens and starts g's output stream. The caller holds g_au_streams_mtx and g->stream is null.
aaudio_result_t au_open_stream_locked(AUGraphInstance* g) {
    AAudioStreamBuilder* builder = nullptr;
    aaudio_result_t rc = AAudio_createStreamBuilder(&builder);
    if (rc != AAUDIO_OK || !builder) return rc != AAUDIO_OK ? rc : AAUDIO_ERROR_NO_MEMORY;
    AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setSampleRate(builder, static_cast<int32_t>(g->sample_rate));
    AAudioStreamBuilder_setChannelCount(builder, static_cast<int32_t>(g->channels));
    AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_FLOAT);
    AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setDataCallback(builder, aaudio_callback, g);
    AAudioStreamBuilder_setErrorCallback(builder, au_aaudio_error_callback, g);
    MLR_LOG_STEP(kTag, "AAudio: the game's sound stream is opened and started");
    rc = AAudioStreamBuilder_openStream(builder, &g->stream);
    AAudioStreamBuilder_delete(builder);
    if (rc != AAUDIO_OK || !g->stream) {
        g->stream = nullptr;
        return rc != AAUDIO_OK ? rc : AAUDIO_ERROR_INTERNAL;
    }
    g->buffer.opened(g->stream, 0);
    const aaudio_result_t start_rc = AAudioStream_requestStart(g->stream);
    MLR_LOGI(kTag, "AAudio stream started (%u Hz, %u ch; device rate %d, burst %d, buffer %d of %d, start rc %d)", g->sample_rate,
             g->channels, AAudioStream_getSampleRate(g->stream), AAudioStream_getFramesPerBurst(g->stream),
             g->buffer.size.load(), AAudioStream_getBufferCapacityInFrames(g->stream), start_rc);
    return AAUDIO_OK;
}

void au_stream_restart_worker(AUGraphInstance* g, AAudioStream* dead) {
    std::unique_lock lock(g_au_streams_mtx);
    if (g_audio_exit.load(std::memory_order_acquire) || g->disposed.load() || g->stream != dead)
        return;  // exiting, disposed meanwhile, or replaced already
    AAudioStream_requestStop(dead);
    AAudioStream_close(dead);  // waits for a running data callback
    g->stream = nullptr;
    if (g->disposed.load()) return;  // by that callback
    aaudio_result_t rc = au_open_stream_locked(g);
    // The new device is not ready at once (Bluetooth): a few more attempts.
    for (int i = 0; i < 10 && rc != AAUDIO_OK; ++i) {
        lock.unlock();
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        lock.lock();
        if (g_audio_exit.load(std::memory_order_acquire) || g->disposed.load() || g->stream) return;
        rc = au_open_stream_locked(g);
    }
    if (g_audio_exit.load(std::memory_order_acquire)) return;
    MLR_LOGI(kTag, "AU output: AAudio stream reopened after an error: %s",
             rc == AAUDIO_OK ? "ok" : AAudio_convertResultToText(rc));
}

void au_aaudio_error_callback(AAudioStream* stream, void* user, aaudio_result_t error) {
    if (g_audio_exit.load(std::memory_order_acquire)) return;
    MLR_LOGW(kTag, "AU output: AAudio stream error %d (%s): reopening the stream", static_cast<int>(error),
             AAudio_convertResultToText(error));
    std::thread(au_stream_restart_worker, static_cast<AUGraphInstance*>(user), stream).detach();
}
#endif

int32_t new_au_graph(AUGraphInstance** out_graph) {
    if (out_graph) *out_graph = new_au_instance();
    return 0;
}
// FMOD disposes its output unit twice when its init fails (on the failure, then in System::release). Instances are
// kept, so the second call finds the mark instead of freed memory or a new unit at the same address.
int32_t dispose_au_graph(AUGraphInstance* g) {
    if (!g) return 0;
    // From its own render callback a unit is only marked: its stream and buffer are in use, and a close that holds the
    // lock may be waiting for this callback. The callback then stops the stream, which is never closed.
    const bool own_callback = t_rendering == g;
#if defined(__ANDROID__) || defined(MLR_LINUX_HOST)
    std::unique_lock lock(g_au_streams_mtx, std::defer_lock);
    if (!own_callback) lock.lock();  // au_graph_start checks `disposed` under it
#endif
    if (g->disposed.exchange(true)) {
        MLR_LOGW(kTag, "AUGraph / AudioUnit %p disposed again: ignored", static_cast<void*>(g));
        return -50;
    }
    g->running.store(false);
    MLR_LOGI(kTag, "AUGraph / AudioUnit %p disposed%s", static_cast<void*>(g), own_callback ? " from its own callback" : "");
    if (own_callback) return 0;
#if defined(__ANDROID__) || defined(MLR_LINUX_HOST)
    if (g->stream) {
        AAudioStream_requestStop(g->stream);
        AAudioStream_close(g->stream);
        g->stream = nullptr;
    }
#endif
    g->source.store(nullptr);
    if (g->mixer) g->mixer->release();
    {
        std::lock_guard nodes_lock(g->nodes_mtx);
        for (const GraphNode& n : g->nodes) {
            if (n.unit != g && !n.unit->disposed.exchange(true)) n.unit->mixer->release();
        }
    }
    std::vector<float>().swap(g->planar);
    return 0;
}
int32_t au_graph_open(AUGraphInstance*) { return 0; }
int32_t au_graph_close(AUGraphInstance*) { return 0; }
int32_t au_graph_init(AUGraphInstance*) { return 0; }
// What a game's sounds on a mixer did: the first ones, so that a game without sound shows how far it came.
void log_mixer_bus(const MixerUnit::BusReport& r) {
    static std::atomic<uint32_t> s_logged{0};
    if (s_logged.fetch_add(1, std::memory_order_relaxed) >= 120) return;
    if (r.started) {
        MLR_LOGI(kTag, "Mixer bus %u: a sound starts (%.0f Hz, %u ch, %u bits)", r.bus, r.rate, r.channels, r.bits);
    } else {
        MLR_LOGI(kTag, "Mixer bus %u: the sound ends after %llu frames (%llu callbacks, %llu silent, %u errors), peak %.4f", r.bus,
                 static_cast<unsigned long long>(r.frames), static_cast<unsigned long long>(r.calls),
                 static_cast<unsigned long long>(r.silent), r.errors, static_cast<double>(r.peak));
    }
}
// The mixer unit a component description names, if it is one.
std::unique_ptr<MixerUnit> make_mixer(const AudioComponentDescription& d) {
    if (d.type != fourcc("aumx")) return nullptr;
    if (d.subtype == fourcc("3dem") || d.subtype == fourcc("3dmx")) return std::make_unique<MixerUnit>(MixerUnit::Kind::Spatial);
    if (d.subtype == fourcc("mcmx")) return std::make_unique<MixerUnit>(MixerUnit::Kind::MultiChannel);
    if (d.subtype == fourcc("smxr")) return std::make_unique<MixerUnit>(MixerUnit::Kind::Stereo);
    return nullptr;
}
// The unit of a node; the graph itself for every node that is no mixer.
AUGraphInstance* node_unit(AUGraphInstance* g, int32_t node) {
    std::lock_guard lock(g->nodes_mtx);
    for (const GraphNode& n : g->nodes) {
        if (n.id == node) return n.unit;
    }
    return g;
}
int32_t au_graph_add_node(AUGraphInstance* g, const AudioComponentDescription* desc, int32_t* out_node) {
    static std::atomic<int32_t> s_node{1};
    const int32_t id = s_node.fetch_add(1);
    if (g && desc) {
        GraphNode n{id, *desc, g};
        if (auto mixer = make_mixer(*desc)) {
            mixer->set_bus_report(&log_mixer_bus);
            n.unit = new_au_instance();
            n.unit->mixer = std::move(mixer);
        }
        MLR_LOGI(kTag, "AUGraph node %d: '%s' '%s'%s", id, fourcc_str(desc->type).c_str(), fourcc_str(desc->subtype).c_str(),
                 n.unit != g ? " (a mixer of its own)" : "");
        std::lock_guard lock(g->nodes_mtx);
        g->nodes.push_back(n);
    }
    if (out_node) *out_node = id;
    return 0;
}
int32_t au_graph_node_info(AUGraphInstance* g, int32_t node, AudioComponentDescription* out_desc, void** out_unit) {
    if (!g) return -50;
    if (out_unit) *out_unit = node_unit(g, node);
    if (out_desc) {
        std::lock_guard lock(g->nodes_mtx);
        for (const GraphNode& n : g->nodes) {
            if (n.id == node) *out_desc = n.desc;
        }
    }
    return 0;
}
int32_t au_graph_connect(AUGraphInstance* g, int32_t from, uint32_t, int32_t to, uint32_t bus) {
    if (!g) return -50;
    AUGraphInstance* const src = node_unit(g, from);
    AUGraphInstance* const dst = node_unit(g, to);
    if (!src->mixer) return 0;
    if (dst->mixer) return dst->mixer->set_source(bus, src->mixer.get());
    g->source.store(src->mixer.get());
    return 0;
}
int32_t au_graph_disconnect(AUGraphInstance* g, int32_t node, uint32_t bus) {
    if (!g) return -50;
    AUGraphInstance* const dst = node_unit(g, node);
    if (dst->mixer) return dst->mixer->set_source(bus, nullptr);
    g->source.store(nullptr);
    return 0;
}
int32_t au_graph_stop(AUGraphInstance* g);
int32_t au_graph_remove_node(AUGraphInstance* g, int32_t node) {
    if (!g) return -50;
    AUGraphInstance* const unit = node_unit(g, node);
    std::vector<AUGraphInstance*> others;
    {
        std::lock_guard lock(g->nodes_mtx);
        std::erase_if(g->nodes, [&](const GraphNode& n) { return n.id == node; });
        for (const GraphNode& n : g->nodes) others.push_back(n.unit);
    }
    if (!unit->mixer) return 0;
    // Nothing plays it any more; the unit itself stays until the graph's end (the audio thread may be in it).
    for (AUGraphInstance* o : others) {
        if (o->mixer) o->mixer->forget_source(unit->mixer.get());
    }
    MixerUnit* was = unit->mixer.get();
    g->source.compare_exchange_strong(was, nullptr);
    return 0;
}
int32_t au_graph_set_input_cb(AUGraphInstance* g, int32_t node, uint32_t bus, const CallbackStruct* s) {
    if (!g || !s) return 0;
    AUGraphInstance* const unit = node_unit(g, node);
    if (unit->mixer) return unit->mixer->set_callback(bus, *s);
    g->callback = s->proc;
    g->refcon = s->refcon;
    MLR_LOGI(kTag, "AUGraphSetNodeInputCallback registered: proc=%p", reinterpret_cast<void*>(g->callback));
    return 0;
}
int32_t au_add_render_notify(AUGraphInstance* u, AURenderCallback proc, void* refcon) {
    if (!u || !proc) return -50;
    if (u->mixer) {
        u->mixer->add_notify({proc, refcon});
        return 0;
    }
    std::lock_guard lock(u->notify_mtx);
    u->notifies.push_back({proc, refcon});
    return 0;
}
int32_t au_remove_render_notify(AUGraphInstance* u, AURenderCallback proc, void* refcon) {
    if (!u) return -50;
    if (u->mixer) {
        u->mixer->remove_notify({proc, refcon});
        return 0;
    }
    std::lock_guard lock(u->notify_mtx);
    std::erase_if(u->notifies, [&](const CallbackStruct& n) { return n.proc == proc && n.refcon == refcon; });
    return 0;
}
int32_t audio_unit_set_parameter(AUGraphInstance* u, uint32_t id, uint32_t scope, uint32_t elem, float value, uint32_t) {
    return u && u->mixer ? u->mixer->set_parameter(id, scope, elem, value) : 0;
}
int32_t audio_unit_get_parameter(AUGraphInstance* u, uint32_t id, uint32_t scope, uint32_t elem, float* out) {
    if (!u || !out) return -50;
    if (u->mixer) return u->mixer->get_parameter(id, scope, elem, *out);
    if (id != 14) return kAUInvalidParameterError;
    *out = 1.0f;  // kHALOutputParam_Volume: the output's own volume is not changed here
    return 0;
}
int32_t au_graph_start(AUGraphInstance* g) {
    if (!g || g->disposed.load()) return -50;
    g->running.store(true);
    const MixerUnit* const mixer = g->source.load();
    const double client_rate = mixer ? mixer->out_rate() : g->format.mSampleRate;
    if (client_rate >= 8000.0 && client_rate <= 192000.0) {
        const auto rate = static_cast<uint32_t>(client_rate);
#if defined(__ANDROID__) || defined(MLR_LINUX_HOST)
        if (rate != g->sample_rate && t_rendering != g) {
            // The stream of the last start plays at the old rate: the sound would be too high or too low.
            std::lock_guard lock(g_au_streams_mtx);
            if (g->stream) {
                AAudioStream_requestStop(g->stream);
                AAudioStream_close(g->stream);
                g->stream = nullptr;
            }
        }
#endif
        g->sample_rate = rate;
    }
    g->channels = 2;  // mono is duplicated, channels past the second are dropped (read_sample)
    MLR_LOGI(kTag, "AU start: client format %.0f Hz, %u ch, flags 0x%x, %u bits, callback %p",
             g->format.mSampleRate, g->format.mChannelsPerFrame, g->format.mFormatFlags, g->format.mBitsPerChannel,
             reinterpret_cast<void*>(g->callback));
    if (mixer) MLR_LOGI(kTag, "AU start: the output plays a mixer unit at %.0f Hz", client_rate);
#if defined(__ANDROID__) || defined(MLR_LINUX_HOST)
    {
        std::lock_guard lock(g_au_streams_mtx);
        if (g->disposed.load()) {  // disposed by another thread since the check above
            g->running.store(false);
            return -50;
        }
        if (!g->stream) {
            const aaudio_result_t open_rc = au_open_stream_locked(g);
            if (open_rc != AAUDIO_OK) {
                MLR_LOGE(kTag, "AAudio openStream failed (%d): AU output stays silent", open_rc);
            }
        }
    }
#endif
    return 0;
}
int32_t au_graph_stop(AUGraphInstance* g) {
    if (!g) return 0;
    if (g->running.exchange(false)) MLR_LOGI(kTag, "AU stop: %p", static_cast<void*>(g));
    // CoreAudio returns once the render callback is over: the game frees what the callback reads right after. Called
    // from the callback itself it must not wait.
    if (t_rendering == g) return 0;
    for (int i = 0; i < 500 && g->in_callback.load() != 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    if (g->in_callback.load() != 0) MLR_LOGW(kTag, "AudioOutputUnitStop: the render callback did not end in 0.5 s");
    return 0;
}

struct HostOutput {
    void (*render)(void*, float*, uint32_t);
    void* user;
};

// --- CoreAudio HAL (AudioObject*) ---
// One system object (kAudioObjectSystemObject = 1) and one output device: the AAudio stream (stereo
// float32 @ 48 kHz). Answers follow the CoreAudio property contract (type and size per selector); an
// unknown selector returns kAudioHardwareUnknownPropertyError and is logged once. The previous stub
// wrote u32 1 for every property: kAudioDevicePropertyMute read as "muted", VolumeScalar (float) as
// 1.4e-45, and ASBD / AudioBufferList / channel-layout replies were 4 bytes of a larger struct.
struct AudioObjectPropertyAddress {
    uint32_t mSelector;
    uint32_t mScope;
    uint32_t mElement;
};

constexpr uint32_t kHalSystemObject = 1;
constexpr uint32_t kHalOutputDevice = 2;
constexpr uint32_t kHalOutputStream = 3;
constexpr uint32_t kHalScopeInput = fourcc("inpt");
constexpr int32_t kHalUnknownPropertyError = static_cast<int32_t>(fourcc("who?"));
constexpr int32_t kHalBadObjectError = 560947818;  // '!obj'
constexpr uint32_t kHalChannels = 2;
constexpr double kHalSampleRate = 48000.0;

// Fills `out` with the property value; false = unknown property for that object.
bool hal_property(uint32_t obj, const AudioObjectPropertyAddress& a, std::vector<uint8_t>& out) {
    auto put = [&out](const auto& v) {
        out.resize(sizeof(v));
        std::memcpy(out.data(), &v, sizeof(v));
    };
    const bool input = a.mScope == kHalScopeInput;
    const uint32_t sel = a.mSelector;
    if (obj == kHalSystemObject) {
        if (sel == fourcc("dOut") || sel == fourcc("sOut")) { put(kHalOutputDevice); return true; }
        if (sel == fourcc("dIn ")) { put(uint32_t{0}); return true; }  // no input device (kAudioObjectUnknown)
        if (sel == fourcc("dev#")) { put(kHalOutputDevice); return true; }
        return false;
    }
    if (obj != kHalOutputDevice && obj != kHalOutputStream) return false;
    if (sel == fourcc("name")) {                                                     // DeviceName: C string
        static constexpr char kName[] = "Built-in Output";
        out.assign(kName, kName + sizeof(kName));
        return true;
    }
    if (sel == fourcc("nsrt")) { put(kHalSampleRate); return true; }                // NominalSampleRate (Float64)
    if (sel == fourcc("fsiz")) { put(uint32_t{512}); return true; }                 // BufferFrameSize
    if (sel == fourcc("livn") || sel == fourcc("goin") || sel == fourcc("gone")) { put(uint32_t{1}); return true; }
    if (sel == fourcc("mute")) { put(uint32_t{0}); return true; }
    if (sel == fourcc("volm") || sel == fourcc("vmvc")) { put(1.0f); return true; }  // VolumeScalar / VirtualMainVolume
    if (sel == fourcc("tran")) { put(fourcc("bltn")); return true; }                // TransportType: built-in
    if (sel == fourcc("ssrc")) { put(fourcc("ispk")); return true; }                // DataSource: internal speaker
    if (sel == fourcc("ltnc") || sel == fourcc("saft")) { put(uint32_t{0}); return true; }
    if (sel == fourcc("stm#")) {
        if (input) { out.clear(); return true; }
        put(kHalOutputStream);
        return true;
    }
    if (sel == fourcc("dch2")) { put(std::array<uint32_t, 2>{1, 2}); return true; }  // PreferredChannelsForStereo
    if (sel == fourcc("slay")) {                                                     // StreamConfiguration
        struct { uint32_t n; uint32_t pad; uint32_t ch; uint32_t bytes; void* data; } abl{};
        abl.n = input ? 0 : 1;
        abl.ch = input ? 0 : kHalChannels;
        if (input) { put(uint32_t{0}); out.resize(8); } else { put(abl); }
        return true;
    }
    if (sel == fourcc("srnd")) {                                                     // PreferredChannelLayout
        struct { uint32_t tag; uint32_t bitmap; uint32_t ndesc; uint8_t desc[20]; } lay{};
        lay.tag = (101U << 16) | 2U;  // kAudioChannelLayoutTag_Stereo
        put(lay);
        return true;
    }
    if (sel == fourcc("sfmt") || sel == fourcc("pft ")) {                           // Stream (virtual/physical) format
        struct { double sr; uint32_t id, flags, bpp, fpp, bpf, cpf, bpc, res; } asbd{
            kHalSampleRate, fourcc("lpcm"), 0x9U /* float | packed */, 4 * kHalChannels, 1, 4 * kHalChannels,
            kHalChannels, 32, 0};
        put(asbd);
        return true;
    }
    return false;
}

// The properties that are a CFString the caller releases (a new one per query); null for any other.
const char* hal_string(uint32_t obj, uint32_t sel) {
    if (obj == kHalSystemObject) return sel == fourcc("lnam") ? "Audio System" : nullptr;
    if (obj != kHalOutputDevice && obj != kHalOutputStream) return nullptr;
    if (sel == fourcc("lnam")) return "Built-in Output";                             // Name
    if (sel == fourcc("lmak")) return "Apple Inc.";                                  // Manufacturer
    if (obj != kHalOutputDevice) return nullptr;
    if (sel == fourcc("uid ")) return "BuiltInSpeakerDevice";                        // DeviceUID
    if (sel == fourcc("muid")) return "Speaker";                                     // ModelUID
    return nullptr;
}

// Logs a property the HAL shim does not implement, once per (call, object, selector, scope).
void log_hal_query(const char* what, uint32_t obj, const AudioObjectPropertyAddress* a, bool known) {
    if (known || !a) return;
    static std::mutex mtx;
    static std::vector<uint64_t> seen;
    const uint64_t key = (static_cast<uint64_t>(a->mSelector) << 32) ^ (static_cast<uint64_t>(a->mScope) << 8) ^ obj ^
                         (std::string_view(what).size() << 60);
    {
        std::lock_guard lock(mtx);
        if (std::find(seen.begin(), seen.end(), key) != seen.end()) return;
        seen.push_back(key);
    }
    MLR_LOGW(kTag, "%s(obj=%u, '%s' scope='%s' elem=%u): property not implemented -> 'who?'", what, obj,
             fourcc_str(a->mSelector).c_str(), fourcc_str(a->mScope).c_str(), a->mElement);
}

int32_t audio_object_get_size(uint32_t obj, const AudioObjectPropertyAddress* a, uint32_t, const void*, uint32_t* out_size) {
    if (!a || !out_size) return kHalUnknownPropertyError;
    if (hal_string(obj, a->mSelector)) {
        *out_size = sizeof(void*);
        return 0;
    }
    std::vector<uint8_t> v;
    const bool known = hal_property(obj, *a, v);
    log_hal_query("AudioObjectGetPropertyDataSize", obj, a, known);
    if (!known) return (obj == kHalSystemObject || obj == kHalOutputDevice || obj == kHalOutputStream) ? kHalUnknownPropertyError : kHalBadObjectError;
    *out_size = static_cast<uint32_t>(v.size());
    return 0;
}
int32_t audio_object_get_data(uint32_t obj, const AudioObjectPropertyAddress* a, uint32_t, const void*, uint32_t* io_size, void* out_data) {
    if (!a || !io_size) return kHalUnknownPropertyError;
    if (const char* s = hal_string(obj, a->mSelector)) {
        if (!out_data || *io_size < sizeof(void*)) return static_cast<int32_t>(fourcc("!siz"));  // BadPropertySizeError
        void* const str = frameworks::cf_make_string(s);
        std::memcpy(out_data, &str, sizeof(str));
        *io_size = sizeof(str);
        return 0;
    }
    std::vector<uint8_t> v;
    const bool known = hal_property(obj, *a, v);
    log_hal_query("AudioObjectGetPropertyData", obj, a, known);
    if (!known) return (obj == kHalSystemObject || obj == kHalOutputDevice || obj == kHalOutputStream) ? kHalUnknownPropertyError : kHalBadObjectError;
    const uint32_t n = std::min<uint32_t>(*io_size, static_cast<uint32_t>(v.size()));
    if (out_data && n) std::memcpy(out_data, v.data(), n);
    *io_size = n;
    return 0;
}
int32_t audio_object_set_data(uint32_t obj, const AudioObjectPropertyAddress* a, uint32_t, const void*, uint32_t size, const void*) {
    if (a) {
        MLR_LOGI(kTag, "AudioObjectSetPropertyData(obj=%u, '%s' scope='%s' elem=%u, %u bytes): accepted, not applied", obj,
                 fourcc_str(a->mSelector).c_str(), fourcc_str(a->mScope).c_str(), a->mElement, size);
    }
    return 0;
}

struct AVBlockLiteral {
    void* isa;
    int flags;
    int reserved;
    int32_t (*invoke)(void* block, uint8_t* is_silence, const void* ts, uint32_t frame_count, void* output_data);
    void* descriptor;
};

struct CoreAudioTimeStamp {
    double mSampleTime = 0.0;
    uint64_t mHostTime = 0;
    double mRateScalar = 1.0;
    uint64_t mWordClockTime = 0;
    uint32_t mSMPTETime[6]{};
    uint32_t mFlags = 0x7;  // SampleTimeValid | HostTimeValid | RateScalarValid
    uint32_t mReserved = 0;
};

struct CoreAudioBuffer {
    uint32_t mNumberChannels = 1;
    uint32_t mDataByteSize = 0;
    void* mData = nullptr;
};

// Largest channel count of a source node. Wwise's ambisonic main mix is HOA_ACN_SN3D with (order+1)^2 channels:
// the game's default config 0x224 is 5th order = 36 channels; 64 covers 7th order (Atmos 9.1.6 is only 16).
constexpr uint32_t kAvMaxChannels = 64;
constexpr uint32_t kAvOutChannels = 2;  // the AAudio stream is stereo float32

struct CoreAudioBufferListN {
    uint32_t mNumberBuffers = 0;
    CoreAudioBuffer mBuffers[kAvMaxChannels]{};
};

struct AVSourceEntry {
    void* node = nullptr;     // AVAudioSourceNode instance
    void* engine = nullptr;   // AVAudioEngine it is attached to
    AVBlockLiteral* block = nullptr;
    uint32_t sample_rate = 48000;
    uint32_t channels = 2;
    uint32_t layout_tag = 0;
    bool interleaved = false;
    bool connected = false;
    bool positioned = false;
    float pos[3]{};
    float volume = 1.0f;
    std::array<uint32_t, kAvMaxChannels> labels{};
    // Stereo downmix of every source channel (layout labels, AVAudio3DMixing position for mono, volume).
    std::array<float, kAvMaxChannels> gain_l{};
    std::array<float, kAvMaxChannels> gain_r{};
};

struct AVEngineEntry {
    void* engine = nullptr;
    bool running = false;
};

struct AVAudioState {
    // Held by the AAudio callback for the whole mix: once a graph mutator (stop, disconnect, node/engine dealloc)
    // returns, no render block it removed is still running.
    PiMutex mtx;
    std::vector<AVSourceEntry> sources;
    std::vector<AVEngineEntry> engines;
    uint32_t sample_rate = 48000;
    std::atomic<uint64_t> sample_cursor{0};
    std::vector<float> scratch;  // kAvMaxChannels planes of kMaxChunk frames (also used interleaved)
#if defined(__ANDROID__) || defined(MLR_LINUX_HOST)
    AAudioStream* stream = nullptr;
#endif
};

AVAudioState& av_audio_state() {
    static AVAudioState s;
    return s;
}

bool stream_open(const AVAudioState& st) {
#if defined(__ANDROID__) || defined(MLR_LINUX_HOST)
    return st.stream != nullptr;
#else
    (void)st;
    return false;
#endif
}

// --- Output mode and the cost of the audio path (runtime audit O2, audio_shim.hpp) ---------------------------------
std::atomic<bool> g_legacy_spatial{false};

// What the game's profile did for the output mode (note_output_mode); shown in the engine-start and "Audio 10.0s" lines
// so a log proves which path the game took.
std::atomic<const char*> g_mode_note{"nothing patched"};

const char* output_mode_text() { return g_legacy_spatial.load(std::memory_order_relaxed) ? "spatial (legacy)" : "stereo"; }

// Cost of the AAudio mixer callback (av_aaudio_callback), summed by the callback and taken by the stats thread.
std::atomic<uint64_t> g_mix_ns{0};
std::atomic<uint64_t> g_mix_max_ns{0};
std::atomic<uint64_t> g_mix_calls{0};
std::atomic<uint64_t> g_mix_pulls{0};  // render blocks invoked (live source nodes, per 2048-frame chunk)

int64_t monotonic_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec;
}

// --- AudioQueue (output) ------------------------------------------------------------------------------------
// Used by libBink2MacArm64 for movie sound (its only audio import). Apple semantics implemented: buffers are
// played in enqueue order once AudioQueueStart was called; every buffer that finished playing (or was discarded
// by AudioQueueReset) is handed back through the output callback, on a queue-owned thread (Bink passes no run
// loop). Bink paces playback by these returned buffers, so a queue that never returns them stalls the movie.
struct AQStreamDesc {  // AudioStreamBasicDescription
    double mSampleRate;
    uint32_t mFormatID;
    uint32_t mFormatFlags;
    uint32_t mBytesPerPacket;
    uint32_t mFramesPerPacket;
    uint32_t mBytesPerFrame;
    uint32_t mChannelsPerFrame;
    uint32_t mBitsPerChannel;
    uint32_t mReserved;
};
struct AQBuffer {  // AudioQueueBuffer (LP64 layout)
    uint32_t mAudioDataBytesCapacity;
    void* mAudioData;
    uint32_t mAudioDataByteSize;
    void* mUserData;
    uint32_t mPacketDescriptionCapacity;
    void* mPacketDescriptions;
    uint32_t mPacketDescriptionCount;
};
static_assert(sizeof(AQBuffer) == 56, "AudioQueueBuffer layout");
static_assert(offsetof(AQBuffer, mAudioDataByteSize) == 16, "AudioQueueBuffer layout");
using AQOutputCallback = void (*)(void* user, void* queue, AQBuffer* buffer);

constexpr uint32_t kFmtLinearPCM = 0x6C70636D;  // 'lpcm'
// kFmtFlagFloat / kFmtFlagSignedInt / kFmtFlagNonInterleaved: defined with StreamDesc above.

struct AudioQueueObj {
    AQStreamDesc fmt{};
    AQOutputCallback cb = nullptr;
    void* user = nullptr;
    uint32_t id = 0;
    enum class Sample { Unsupported, F32, S16, S32 } sample = Sample::Unsupported;
    uint32_t channels = 2;
    uint32_t bytes_per_frame = 0;

    std::mutex mtx;
    std::condition_variable cv;
    std::deque<AQBuffer*> queued;  // playing order; front is partially consumed up to front_off bytes
    uint32_t front_off = 0;
    std::deque<AQBuffer*> done;    // to hand back through cb
    std::vector<AQBuffer*> owned;
    bool started = false;
    bool quit = false;
    std::thread worker;
    std::thread::id worker_id;
    void* rl_source = nullptr;  // what the queue is to the run loop it was made for (aq_new_output)
    void* run_loop = nullptr;
    void* run_loop_mode = nullptr;  // retained
    uint64_t frames_played = 0;
    uint64_t underrun_frames = 0;
    uint64_t enqueued = 0;
    uint64_t returned = 0;
#if defined(__ANDROID__) || defined(MLR_LINUX_HOST)
    AAudioStream* stream = nullptr;
#endif
};

std::atomic<uint32_t> g_aq_ids{0};

float aq_sample(const AudioQueueObj& q, const uint8_t* frame, uint32_t ch) {
    switch (q.sample) {
        case AudioQueueObj::Sample::F32: {
            float v;
            std::memcpy(&v, frame + ch * 4, 4);
            return v;
        }
        case AudioQueueObj::Sample::S16: {
            int16_t v;
            std::memcpy(&v, frame + ch * 2, 2);
            return static_cast<float>(v) * (1.0f / 32768.0f);
        }
        case AudioQueueObj::Sample::S32: {
            int32_t v;
            std::memcpy(&v, frame + ch * 4, 4);
            return static_cast<float>(v) * (1.0f / 2147483648.0f);
        }
        default:
            return 0.0f;
    }
}

#if defined(__ANDROID__) || defined(MLR_LINUX_HOST)
aaudio_data_callback_result_t aq_aaudio_callback(AAudioStream*, void* user, void* audio_data, int32_t num_frames) {
    auto* q = static_cast<AudioQueueObj*>(user);
    if (g_audio_exit.load(std::memory_order_acquire)) {
        const uint32_t ch = q ? q->channels : 2;
        std::memset(audio_data, 0, static_cast<size_t>(num_frames) * ch * sizeof(float));
        return AAUDIO_CALLBACK_RESULT_STOP;
    }
    float* out = static_cast<float*>(audio_data);
    const uint32_t ch = q->channels;
    if (hidden_sound() == HiddenSound::kHeld) {
        if (num_frames > 0) std::memset(audio_data, 0, static_cast<size_t>(num_frames) * ch * sizeof(float));
        return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }
    uint32_t written = 0;
    bool returned_any = false;
    {
        std::lock_guard lock(q->mtx);
        while (written < static_cast<uint32_t>(num_frames) && q->started && !q->queued.empty()) {
            AQBuffer* b = q->queued.front();
            const uint32_t size = std::min(b->mAudioDataByteSize, b->mAudioDataBytesCapacity);
            const uint32_t avail_frames = q->bytes_per_frame ? (size - std::min(size, q->front_off)) / q->bytes_per_frame : 0;
            const uint32_t n = std::min(avail_frames, static_cast<uint32_t>(num_frames) - written);
            const auto* src = static_cast<const uint8_t*>(b->mAudioData) + q->front_off;
            for (uint32_t f = 0; f < n; ++f) {
                for (uint32_t c = 0; c < ch; ++c) out[(written + f) * ch + c] = aq_sample(*q, src + f * q->bytes_per_frame, c);
            }
            written += n;
            q->front_off += n * q->bytes_per_frame;
            if (avail_frames == n) {  // buffer drained (or empty / partial trailing frame)
                q->queued.pop_front();
                q->front_off = 0;
                q->done.push_back(b);
                returned_any = true;
            }
        }
        q->frames_played += written;
        if (q->started) q->underrun_frames += static_cast<uint32_t>(num_frames) - written;
    }
    if (written < static_cast<uint32_t>(num_frames)) {
        std::memset(out + written * ch, 0, (static_cast<size_t>(num_frames) - written) * ch * sizeof(float));
    }
    apply_output_gain(out, static_cast<size_t>(written) * ch);
    media::recorder::tap_sound(q, out, static_cast<uint32_t>(num_frames), ch, static_cast<uint32_t>(q->fmt.mSampleRate));
    if (returned_any) q->cv.notify_one();
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

// A dead stream is opened again, as for the AU output (au_stream_restart_worker says why). g_aq_streams_mtx guards the
// set of queues that may have a stream and every open / close / swap of AudioQueueObj::stream; it is never taken with
// q->mtx held (the data callback takes q->mtx, and a close waits for that callback).
std::mutex g_aq_streams_mtx;
std::unordered_set<AudioQueueObj*> g_aq_live;

void aq_aaudio_error_callback(AAudioStream* stream, void* user, aaudio_result_t error);

// Opens (does not start) q's stream. The caller holds g_aq_streams_mtx and q->stream is null.
aaudio_result_t aq_open_stream_locked(AudioQueueObj* q) {
    AAudioStreamBuilder* builder = nullptr;
    aaudio_result_t rc = AAudio_createStreamBuilder(&builder);
    if (rc != AAUDIO_OK || !builder) return rc != AAUDIO_OK ? rc : AAUDIO_ERROR_NO_MEMORY;
    AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setSampleRate(builder, static_cast<int32_t>(q->fmt.mSampleRate));
    AAudioStreamBuilder_setChannelCount(builder, static_cast<int32_t>(q->channels));
    AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_FLOAT);
    AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setDataCallback(builder, aq_aaudio_callback, q);
    AAudioStreamBuilder_setErrorCallback(builder, aq_aaudio_error_callback, q);
    rc = AAudioStreamBuilder_openStream(builder, &q->stream);
    AAudioStreamBuilder_delete(builder);
    if (rc != AAUDIO_OK || !q->stream) {
        q->stream = nullptr;
        return rc != AAUDIO_OK ? rc : AAUDIO_ERROR_INTERNAL;
    }
    return AAUDIO_OK;
}

void aq_stream_restart_worker(AudioQueueObj* q, AAudioStream* dead) {
    std::unique_lock lock(g_aq_streams_mtx);
    if (g_audio_exit.load(std::memory_order_acquire) || g_aq_live.count(q) == 0 || q->stream != dead)
        return;  // exiting, disposed meanwhile, or replaced already
    AAudioStream_requestStop(dead);
    AAudioStream_close(dead);  // waits for a running data callback
    q->stream = nullptr;
    aaudio_result_t rc = aq_open_stream_locked(q);
    for (int i = 0; i < 10 && rc != AAUDIO_OK; ++i) {
        lock.unlock();
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        lock.lock();
        if (g_aq_live.count(q) == 0 || q->stream) return;
        rc = aq_open_stream_locked(q);
    }
    bool started;  // a queue stopped meanwhile starts its stream with the next AudioQueueStart
    {
        std::lock_guard qlock(q->mtx);
        started = q->started;
    }
    if (rc == AAUDIO_OK && started) AAudioStream_requestStart(q->stream);
    MLR_LOGI(kTag, "AudioQueue #%u: AAudio stream reopened after an error: %s", q->id,
             rc == AAUDIO_OK ? "ok" : AAudio_convertResultToText(rc));
}

void aq_aaudio_error_callback(AAudioStream* stream, void* user, aaudio_result_t error) {
    if (g_audio_exit.load(std::memory_order_acquire)) return;
    MLR_LOGW(kTag, "AudioQueue: AAudio stream error %d (%s): reopening the stream", static_cast<int>(error),
             AAudio_convertResultToText(error));
    std::thread(aq_stream_restart_worker, static_cast<AudioQueueObj*>(user), stream).detach();
}
#endif

void aq_worker(AudioQueueObj* q) {
    machlator::darwin::apply_runtime_thread_policy("audio-queue");  // docs/runtime-audit.md D4
    std::unique_lock lock(q->mtx);
    while (true) {
        q->cv.wait(lock, [&] { return q->quit || !q->done.empty(); });
        if (q->quit) break;
        AQBuffer* b = q->done.front();
        q->done.pop_front();
        ++q->returned;
        lock.unlock();
        if (q->cb) q->cb(q->user, q, b);
        lock.lock();
    }
}

int32_t aq_new_output(const AQStreamDesc* fmt, AQOutputCallback cb, void* user, void* run_loop, void* run_loop_mode,
                      uint32_t flags, void** out) {
    if (!fmt || !out) return -50;  // kAudio_ParamError
    auto* q = new AudioQueueObj();
    q->fmt = *fmt;
    q->cb = cb;
    q->user = user;
    q->id = g_aq_ids.fetch_add(1) + 1;
    q->channels = std::clamp(fmt->mChannelsPerFrame, 1u, 8u);
    q->bytes_per_frame = fmt->mBytesPerFrame;
    if (fmt->mFormatID == kFmtLinearPCM && !(fmt->mFormatFlags & kFmtFlagNonInterleaved)) {
        if ((fmt->mFormatFlags & kFmtFlagFloat) && fmt->mBitsPerChannel == 32) q->sample = AudioQueueObj::Sample::F32;
        else if ((fmt->mFormatFlags & kFmtFlagSignedInt) && fmt->mBitsPerChannel == 16) q->sample = AudioQueueObj::Sample::S16;
        else if ((fmt->mFormatFlags & kFmtFlagSignedInt) && fmt->mBitsPerChannel == 32) q->sample = AudioQueueObj::Sample::S32;
    }
    if (q->bytes_per_frame == 0) q->bytes_per_frame = q->channels * std::max(1u, fmt->mBitsPerChannel / 8);
    MLR_LOGI(kTag, "AudioQueueNewOutput #%u: %.0f Hz fmt='%c%c%c%c' flags=0x%x %u ch %u bits %u B/frame cb=%p user=%p "
             "runloop=%p mode=%p qflags=0x%x -> %s", q->id, fmt->mSampleRate, (fmt->mFormatID >> 24) & 0xFF,
             (fmt->mFormatID >> 16) & 0xFF, (fmt->mFormatID >> 8) & 0xFF, fmt->mFormatID & 0xFF, fmt->mFormatFlags,
             fmt->mChannelsPerFrame, fmt->mBitsPerChannel, fmt->mBytesPerFrame, reinterpret_cast<void*>(cb), user,
             run_loop, run_loop_mode, flags,
             q->sample == AudioQueueObj::Sample::Unsupported ? "UNSUPPORTED sample format (plays silence)" : "ok");
    if (run_loop) {
        // The queue is a source of that run loop, as on macOS, though its callbacks run on the queue's own thread: a run
        // loop with no source in it returns at once. SDL 3's audio thread does nothing but CFRunLoopRunInMode(0.1 s) in a
        // loop and took a whole core (found in an FNA game).
        if (frameworks::rl_source_create_host && frameworks::rl_source_schedule_host) {
            q->rl_source = frameworks::rl_source_create_host(q, nullptr);
            q->run_loop = run_loop;
            q->run_loop_mode = run_loop_mode;
            if (run_loop_mode) objc::retain_object(static_cast<objc::ObjcObject*>(run_loop_mode));
            if (q->rl_source) frameworks::rl_source_schedule_host(run_loop, q->rl_source, run_loop_mode, true);
        }
        MLR_LOGI(kTag, "AudioQueue #%u: callback run loop %p requested; callbacks run on the queue thread, the run loop "
                 "waits with the queue as its source (%s)", q->id, run_loop, q->rl_source ? "yes" : "no");
    }
    q->worker = std::thread(aq_worker, q);
    q->worker_id = q->worker.get_id();
    *out = q;
    return 0;
}

int32_t aq_allocate_buffer(void* aq, uint32_t size, AQBuffer** out) {
    auto* q = static_cast<AudioQueueObj*>(aq);
    if (!q || !out) return -50;
    auto* b = static_cast<AQBuffer*>(std::calloc(1, sizeof(AQBuffer)));
    b->mAudioDataBytesCapacity = size;
    b->mAudioData = std::calloc(1, std::max<uint32_t>(size, 16));
    {
        std::lock_guard lock(q->mtx);
        q->owned.push_back(b);
    }
    *out = b;
    return 0;
}

int32_t aq_allocate_buffer_with_packets(void* aq, uint32_t size, uint32_t num_packet_descs, AQBuffer** out) {
    int32_t r = aq_allocate_buffer(aq, size, out);
    if (r != 0 || !out || !*out) return r;
    if (num_packet_descs > 0) {
        // AudioStreamPacketDescription (LP64): mStartOffset (8), mVariableFramesInPacket (4), mDataByteSize (4) = 16 bytes.
        (*out)->mPacketDescriptions = std::calloc(num_packet_descs, 16);
        (*out)->mPacketDescriptionCapacity = (*out)->mPacketDescriptions ? num_packet_descs : 0;
    }
    return 0;
}

int32_t aq_enqueue_buffer(void* aq, AQBuffer* b, uint32_t num_packet_descs, const void* packet_descs) {
    auto* q = static_cast<AudioQueueObj*>(aq);
    if (!q || !b) return -50;
    if (num_packet_descs > 0 && packet_descs && b->mPacketDescriptions && b->mPacketDescriptionCapacity > 0) {
        const uint32_t n = std::min(num_packet_descs, b->mPacketDescriptionCapacity);
        std::memcpy(b->mPacketDescriptions, packet_descs, static_cast<size_t>(n) * 16);
        b->mPacketDescriptionCount = n;
    } else if (num_packet_descs == 0) {
        b->mPacketDescriptionCount = 0;
    }
    std::lock_guard lock(q->mtx);
    q->queued.push_back(b);
    ++q->enqueued;
    return 0;
}

int32_t aq_enqueue_buffer_with_params(void* aq, AQBuffer* b, uint32_t num_packet_descs, const void* packet_descs,
                                      uint32_t /*trim_start*/, uint32_t /*trim_end*/, uint32_t /*num_params*/,
                                      const void* /*params*/, const void* /*start_time*/, void* out_actual_start_time) {
    if (out_actual_start_time) std::memset(out_actual_start_time, 0, 64);  // sizeof(AudioTimeStamp)
    return aq_enqueue_buffer(aq, b, num_packet_descs, packet_descs);
}

int32_t aq_start(void* aq, const void*) {
    auto* q = static_cast<AudioQueueObj*>(aq);
    if (!q) return -50;
#if defined(__ANDROID__) || defined(MLR_LINUX_HOST)
    {
        std::lock_guard slock(g_aq_streams_mtx);
        g_aq_live.insert(q);
        if (!q->stream) {
            const aaudio_result_t r = aq_open_stream_locked(q);
            if (r != AAUDIO_OK) MLR_LOGW(kTag, "AudioQueue #%u: AAudio openStream failed (%d)", q->id, r);
        }
    }
#endif
    {
        std::lock_guard lock(q->mtx);
        q->started = true;
    }
#if defined(__ANDROID__) || defined(MLR_LINUX_HOST)
    {
        std::lock_guard slock(g_aq_streams_mtx);
        if (q->stream) {
            AAudioStream_requestStart(q->stream);
            MLR_LOGI(kTag, "AudioQueueStart #%u: AAudio %d Hz %d ch", q->id, AAudioStream_getSampleRate(q->stream),
                     AAudioStream_getChannelCount(q->stream));
        }
    }
#endif
    return 0;
}

// Discards the queued buffers; each goes back through the output callback (Apple: the callback is invoked for
// every buffer the reset removed).
int32_t aq_reset(void* aq) {
    auto* q = static_cast<AudioQueueObj*>(aq);
    if (!q) return -50;
    size_t n;
    {
        std::lock_guard lock(q->mtx);
        n = q->queued.size();
        while (!q->queued.empty()) {
            q->done.push_back(q->queued.front());
            q->queued.pop_front();
        }
        q->front_off = 0;
    }
    q->cv.notify_one();
    MLR_LOGI(kTag, "AudioQueueReset #%u: %zu queued buffers returned", q->id, n);
    return 0;
}

// The buffers stay queued: AudioQueueStart goes on where it was.
int32_t aq_pause(void* aq) {
    auto* q = static_cast<AudioQueueObj*>(aq);
    if (!q) return -50;
#if defined(__ANDROID__) || defined(MLR_LINUX_HOST)
    {
        std::lock_guard slock(g_aq_streams_mtx);
        if (q->stream) AAudioStream_requestPause(q->stream);
    }
#endif
    std::lock_guard lock(q->mtx);
    q->started = false;
    return 0;
}

int32_t aq_stop(void* aq, uint8_t /*immediate*/) {
    auto* q = static_cast<AudioQueueObj*>(aq);
    if (!q) return -50;
#if defined(__ANDROID__) || defined(MLR_LINUX_HOST)
    {
        std::lock_guard slock(g_aq_streams_mtx);
        if (q->stream) AAudioStream_requestStop(q->stream);
    }
#endif
    size_t n;
    {
        std::lock_guard lock(q->mtx);
        q->started = false;
        n = q->queued.size();
        while (!q->queued.empty()) {
            q->done.push_back(q->queued.front());
            q->queued.pop_front();
        }
        q->front_off = 0;
    }
    q->cv.notify_one();
    MLR_LOGI(kTag, "AudioQueueStop #%u: %zu queued buffers returned", q->id, n);
    return 0;
}

int32_t aq_flush(void* aq) {
    return aq ? 0 : -50;
}

int32_t aq_set_property(void* aq, uint32_t prop_id, const void*, uint32_t size) {
    if (!aq) return -50;
    static std::atomic<uint32_t> s_logs{0};
    if (s_logs.fetch_add(1, std::memory_order_relaxed) < 8) {
        MLR_LOGI(kTag, "AudioQueueSetProperty: prop='%c%c%c%c' (0x%08x) size=%u -> ok",
                 (prop_id >> 24) & 0xFF, (prop_id >> 16) & 0xFF, (prop_id >> 8) & 0xFF, prop_id & 0xFF, prop_id, size);
    }
    return 0;
}

int32_t aq_set_offline_render_format(void* aq, const AQStreamDesc*, const void*) {
    if (!aq) return -50;
    static std::atomic<bool> s_logged{false};
    if (!s_logged.exchange(true, std::memory_order_relaxed)) {
        MLR_LOGW(kTag, "AudioQueueSetOfflineRenderFormat: offline rendering is not implemented (-66687)");
    }
    return -66687;  // kAudioQueueErr_InvalidOfflineMode
}

int32_t aq_offline_render(void* aq, const void*, AQBuffer*, uint32_t) {
    if (!aq) return -50;
    static std::atomic<bool> s_logged{false};
    if (!s_logged.exchange(true, std::memory_order_relaxed)) {
        MLR_LOGW(kTag, "AudioQueueOfflineRender: offline rendering is not implemented (-66687)");
    }
    return -66687;  // kAudioQueueErr_InvalidOfflineMode
}

int32_t af_open_with_callbacks(void*, void*, void*, void*, void*, uint32_t file_type_hint, void** out_af) {
    if (out_af) *out_af = nullptr;
    static std::atomic<bool> s_logged{false};
    if (!s_logged.exchange(true, std::memory_order_relaxed)) {
        MLR_LOGW(kTag, "AudioFileOpenWithCallbacks(hint=0x%08x): AudioFile decoder is not implemented (unsupported)",
                 file_type_hint);
    }
    return 0x6F703F3F;  // kAudioFileOperationNotSupportedError ('op??')
}

int32_t af_unsupported() {
    static std::atomic<bool> s_logged{false};
    if (!s_logged.exchange(true, std::memory_order_relaxed)) {
        MLR_LOGW(kTag, "AudioFile*: AudioFile decoder is not implemented (unsupported)");
    }
    return 0x6F703F3F;  // kAudioFileOperationNotSupportedError
}

int32_t aq_dispose(void* aq, bool /*immediate*/) {
    auto* q = static_cast<AudioQueueObj*>(aq);
    if (!q) return -50;
#if defined(__ANDROID__) || defined(MLR_LINUX_HOST)
    {
        std::lock_guard slock(g_aq_streams_mtx);
        g_aq_live.erase(q);  // a restart worker that has not run yet finds the queue gone
        if (q->stream) {
            AAudioStream_requestStop(q->stream);
            AAudioStream_close(q->stream);  // waits for a running data callback
            q->stream = nullptr;
        }
    }
#endif
    {
        std::lock_guard lock(q->mtx);
        q->quit = true;
        q->started = false;
    }
    q->cv.notify_one();
    if (q->rl_source) {
        frameworks::rl_source_schedule_host(q->run_loop, q->rl_source, q->run_loop_mode, false);
        objc::release_object(static_cast<objc::ObjcObject*>(q->rl_source));
        q->rl_source = nullptr;
    }
    if (q->run_loop_mode) {
        objc::release_object(static_cast<objc::ObjcObject*>(q->run_loop_mode));
        q->run_loop_mode = nullptr;
    }
    MLR_LOGI(kTag, "AudioQueueDispose #%u: %llu enqueued, %llu returned, %llu frames played, %llu underrun", q->id,
             static_cast<unsigned long long>(q->enqueued), static_cast<unsigned long long>(q->returned),
             static_cast<unsigned long long>(q->frames_played), static_cast<unsigned long long>(q->underrun_frames));
    if (std::this_thread::get_id() == q->worker_id) {
        // Disposed from inside its own output callback: the worker exits after the callback returns. Leak the
        // queue object (tiny) instead of freeing memory the running worker still uses.
        q->worker.detach();
        return 0;
    }
    if (q->worker.joinable()) q->worker.join();
    for (AQBuffer* b : q->owned) {
        std::free(b->mAudioData);
        std::free(b->mPacketDescriptions);
        std::free(b);
    }
    delete q;
    return 0;
}

constexpr int32_t kAvFramesPerCallback = 512;

// --- AudioChannelLayout -> labels -> stereo downmix ---------------------------------------------------------------
struct TagLabels {
    uint32_t tag_hi;  // tag >> 16
    std::vector<uint32_t> labels;
};

// Channel order of the fixed-layout tags (CoreAudioBaseTypes.h). The game's AkAVAudioEngineSink maps Wwise channel
// configs to Mono, Stereo, StereoHeadphones, DVD_4, MPEG_3_0_A, ITU_2_2, MPEG_5_1_A, WAVE_7_1, Atmos_5_1_2,
// Atmos_7_1_2, Atmos_7_1_4 (its table at 0x107ef6648) and otherwise to UseChannelBitmap or HOA_ACN_SN3D.
const std::vector<TagLabels>& tag_label_table() {
    constexpr uint32_t L = kLblLeft, R = kLblRight, C = kLblCenter, LFE = kLblLFE, Ls = kLblLeftSurround,
                       Rs = kLblRightSurround, Lc = kLblLeftCenter, Rc = kLblRightCenter, Cs = kLblCenterSurround,
                       Rls = kLblRearSurroundLeft, Rrs = kLblRearSurroundRight, Lw = kLblLeftWide, Rw = kLblRightWide,
                       Vhl = kLblVerticalHeightLeft, Vhr = kLblVerticalHeightRight, Ltm = kLblLeftTopMiddle,
                       Rtm = kLblRightTopMiddle, Ltr = kLblLeftTopRear, Rtr = kLblRightTopRear;
    static const std::vector<TagLabels> table = {
        {100, {kLblMono}},
        {101, {L, R}},
        {102, {kLblHeadphonesLeft, kLblHeadphonesRight}},
        {103, {kLblLeftTotal, kLblRightTotal}},
        {106, {L, R}},  // Binaural
        {107, {kLblAmbisonicW, kLblAmbisonicX, kLblAmbisonicY, kLblAmbisonicZ}},
        {108, {L, R, Ls, Rs}},
        {109, {L, R, Rls, Rrs, C}},
        {110, {L, R, Rls, Rrs, C, Cs}},
        {113, {L, R, C}},
        {114, {C, L, R}},
        {115, {L, R, C, Cs}},
        {116, {C, L, R, Cs}},
        {117, {L, R, C, Ls, Rs}},
        {118, {L, R, Ls, Rs, C}},
        {119, {L, C, R, Ls, Rs}},
        {120, {C, L, R, Ls, Rs}},
        {121, {L, R, C, LFE, Ls, Rs}},
        {122, {L, R, Ls, Rs, C, LFE}},
        {123, {L, C, R, Ls, Rs, LFE}},
        {124, {C, L, R, Ls, Rs, LFE}},
        {125, {L, R, C, LFE, Ls, Rs, Cs}},
        {126, {L, R, C, LFE, Ls, Rs, Lc, Rc}},
        {127, {C, Lc, Rc, L, R, Ls, Rs, LFE}},
        {128, {L, R, C, LFE, Ls, Rs, Rls, Rrs}},
        {131, {L, R, Cs}},
        {132, {L, R, Ls, Rs}},
        {133, {L, R, LFE}},
        {185, {L, R, Rls, Rrs}},
        {186, {L, R, C, Rls, Rrs}},
        {187, {L, R, C, LFE, Rls, Rrs}},
        {188, {L, R, C, LFE, Cs, Ls, Rs}},
        {189, {L, R, C, LFE, Rls, Rrs, Ls, Rs}},
        {192, {L, R, C, LFE, Ls, Rs, Rls, Rrs, Vhl, Vhr, Ltr, Rtr}},
        {193, {L, R, C, LFE, Ls, Rs, Rls, Rrs, Lw, Rw, Vhl, Vhr, Ltm, Rtm, Ltr, Rtr}},
        {194, {L, R, C, LFE, Ls, Rs, Ltm, Rtm}},
        {195, {L, R, C, LFE, Ls, Rs, Vhl, Vhr, Ltr, Rtr}},
        {196, {L, R, C, LFE, Ls, Rs, Rls, Rrs, Ltm, Rtm}},
    };
    return table;
}

void warn_unknown_layout_once(const char* what, uint32_t value) {
    static std::mutex mtx;
    static std::vector<std::pair<const char*, uint32_t>> seen;
    const std::pair<const char*, uint32_t> key{what, value};
    {
        std::lock_guard lock(mtx);
        if (std::find(seen.begin(), seen.end(), key) != seen.end()) return;
        seen.push_back(key);
    }
    MLR_LOGW(kTag, "AudioChannelLayout: %s 0x%08x not decoded; its channels are mixed to the centre", what, value);
}

// Equal-power pan of a mono AVAudio3DMixing point source. AVAudioEnvironmentNode coordinates: listener at the
// origin facing -Z, +X to the right. The sink sets rolloffFactor 0 (Wwise applies distance attenuation itself),
// so only the direction matters; sources behind the listener fold to the front.
void pan_gains(const float pos[3], float& gl, float& gr) {
    const float x = pos[0], z = pos[2];
    float pan = 0.0f;
    const float r = std::sqrt(x * x + z * z);
    if (r > 1e-6f) pan = std::clamp(x / r, -1.0f, 1.0f);
    const float theta = (pan + 1.0f) * 0.78539816f;  // 0 .. pi/2
    gl = std::cos(theta);
    gr = std::sin(theta);
}

void recompute_gains(AVSourceEntry& e) {
    e.gain_l.fill(0.0f);
    e.gain_r.fill(0.0f);
    if (e.channels == 1) {
        float gl = 0.70710678f, gr = 0.70710678f;
        if (e.positioned) pan_gains(e.pos, gl, gr);
        e.gain_l[0] = gl * e.volume;
        e.gain_r[0] = gr * e.volume;
        return;
    }
    for (uint32_t c = 0; c < e.channels && c < kAvMaxChannels; ++c) {
        float gl, gr;
        label_gains(e.labels[c], e.layout_tag, gl, gr);
        e.gain_l[c] = gl * e.volume;
        e.gain_r[c] = gr * e.volume;
    }
}

AVSourceEntry* find_source(AVAudioState& st, void* node) {
    for (auto& e : st.sources) {
        if (e.node == node) return &e;
    }
    return nullptr;
}

AVEngineEntry& engine_entry(AVAudioState& st, void* engine) {
    for (auto& e : st.engines) {
        if (e.engine == engine) return e;
    }
    st.engines.push_back({engine, false});
    return st.engines.back();
}

bool engine_running(const AVAudioState& st, void* engine) {
    for (const auto& e : st.engines) {
        if (e.engine == engine) return e.running;
    }
    return false;
}

bool source_live(const AVAudioState& st, const AVSourceEntry& e) {
    return e.connected && e.block && e.block->invoke && engine_running(st, e.engine);
}

#if defined(__ANDROID__) || defined(MLR_LINUX_HOST)
constexpr uint32_t kMaxChunk = 2048;

OutputBuffer g_av_buffer;
std::atomic<uint32_t> g_av_gaps{0};

aaudio_data_callback_result_t av_aaudio_callback(
    AAudioStream* stream,
    void*,
    void* audio_data,
    int32_t num_frames) {
    if (g_audio_exit.load(std::memory_order_acquire)) {
        if (num_frames > 0) {
            std::memset(audio_data, 0, static_cast<size_t>(num_frames) * kAvOutChannels * sizeof(float));
        }
        return AAUDIO_CALLBACK_RESULT_STOP;
    }
    auto& st = av_audio_state();
    float* out = static_cast<float*>(audio_data);
    if (num_frames <= 0) return AAUDIO_CALLBACK_RESULT_CONTINUE;
    if (hidden_sound() == HiddenSound::kHeld) {
        std::memset(audio_data, 0, static_cast<size_t>(num_frames) * kAvOutChannels * sizeof(float));
        return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }
    g_av_buffer.callback(stream);
    // Timed from before the lock: a wait for st.mtx is part of what this callback costs the device's deadline.
    const int64_t t0 = monotonic_ns();
    uint64_t pulls = 0;
    std::memset(out, 0, static_cast<size_t>(num_frames) * kAvOutChannels * sizeof(float));

    std::lock_guard lock(st.mtx);
    float* scratch = st.scratch.data();

    uint32_t remaining = static_cast<uint32_t>(num_frames);
    uint32_t offset = 0;
    while (remaining > 0) {
        const uint32_t chunk = std::min(remaining, kMaxChunk);
        float* dst = out + offset * kAvOutChannels;

        CoreAudioTimeStamp ts{};
        const uint64_t cur = st.sample_cursor.fetch_add(chunk, std::memory_order_relaxed);
        ts.mSampleTime = static_cast<double>(cur);
        ts.mHostTime = cur * 1000000000ULL / std::max(1u, st.sample_rate);

        for (const auto& src : st.sources) {
            if (!source_live(st, src)) continue;
            const uint32_t sch = std::clamp(src.channels, 1u, kAvMaxChannels);
            uint8_t is_silence = 0;
            CoreAudioBufferListN abl{};
            if (src.interleaved) {
                std::memset(scratch, 0, static_cast<size_t>(chunk) * sch * sizeof(float));
                abl.mNumberBuffers = 1;
                abl.mBuffers[0].mNumberChannels = sch;
                abl.mBuffers[0].mDataByteSize = chunk * sch * sizeof(float);
                abl.mBuffers[0].mData = scratch;
            } else {
                abl.mNumberBuffers = sch;
                for (uint32_t c = 0; c < sch; ++c) {
                    float* plane = scratch + static_cast<size_t>(c) * kMaxChunk;
                    std::memset(plane, 0, static_cast<size_t>(chunk) * sizeof(float));
                    abl.mBuffers[c].mNumberChannels = 1;
                    abl.mBuffers[c].mDataByteSize = chunk * sizeof(float);
                    abl.mBuffers[c].mData = plane;
                }
            }
            const int32_t rc = ::machlator::x86::callable(src.block->invoke)(src.block, &is_silence, &ts, chunk, &abl);
            ++pulls;
            if (rc != 0 || is_silence) continue;
            for (uint32_t c = 0; c < sch; ++c) {
                const float gl = src.gain_l[c], gr = src.gain_r[c];
                if (gl == 0.0f && gr == 0.0f) continue;
                const float* in = src.interleaved ? scratch + c : scratch + static_cast<size_t>(c) * kMaxChunk;
                const size_t stride = src.interleaved ? sch : 1;
                for (uint32_t f = 0; f < chunk; ++f) {
                    const float s = in[f * stride];
                    dst[f * 2] += s * gl;
                    dst[f * 2 + 1] += s * gr;
                }
            }
        }
        if (node_graph().active()) node_graph().render(dst, chunk, st.sample_rate);
        offset += chunk;
        remaining -= chunk;
    }
    if (ends_early(out, static_cast<size_t>(num_frames), kAvOutChannels)) g_av_gaps.fetch_add(1, std::memory_order_relaxed);
    apply_output_gain(out, static_cast<size_t>(num_frames) * kAvOutChannels);
    media::recorder::tap_sound(&st, out, static_cast<uint32_t>(num_frames), kAvOutChannels, static_cast<uint32_t>(st.sample_rate));
    // Two vDSO clock reads and four relaxed atomics per ~10 ms callback. The max is only raised here and reset by
    // the stats thread, hence the compare-exchange.
    const uint64_t dt = static_cast<uint64_t>(std::max<int64_t>(0, monotonic_ns() - t0));
    g_mix_ns.fetch_add(dt, std::memory_order_relaxed);
    g_mix_calls.fetch_add(1, std::memory_order_relaxed);
    g_mix_pulls.fetch_add(pulls, std::memory_order_relaxed);
    uint64_t prev_max = g_mix_max_ns.load(std::memory_order_relaxed);
    while (dt > prev_max && !g_mix_max_ns.compare_exchange_weak(prev_max, dt, std::memory_order_relaxed)) {
    }
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

void open_av_stream_locked(AVAudioState& st);

// AAudio reports a dead stream here (AAUDIO_ERROR_DISCONNECTED when the output device changes: headphones plugged
// or pulled, Bluetooth connecting, ...). Until 0.1.95 no error callback was set, so the game went silent until the
// next launch. The stream must not be closed from this callback: a worker closes it and opens a new one on the
// current default device.
std::atomic<bool> g_av_restart_pending{false};
std::atomic<uint32_t> g_av_errors{0};  // counts the error callbacks: one that comes while the worker runs is not lost

// True: the sound plays, or no engine wants it.
bool av_stream_restart_once() {
    if (g_audio_exit.load(std::memory_order_acquire)) return true;
    auto& st = av_audio_state();
    AAudioStream* old = nullptr;
    {
        std::lock_guard lock(st.mtx);
        old = st.stream;
        st.stream = nullptr;
    }
    if (old) {
        // Outside the lock: close waits for a running data callback, and the callback takes st.mtx.
        AAudioStream_requestStop(old);
        AAudioStream_close(old);
    }
    {
        std::lock_guard lock(st.mtx);
        bool any_running = false;
        for (const auto& e : st.engines) any_running = any_running || e.running;
        if (any_running) open_av_stream_locked(st);
        MLR_LOGI(kTag, "AVAudioEngine AAudio stream reopened after an error: %s",
                 st.stream ? "ok" : (any_running ? "FAILED" : "no engine running"));
        return st.stream || !any_running;
    }
}
void av_stream_restart_worker() {
    for (;;) {
        if (g_audio_exit.load(std::memory_order_acquire)) {
            g_av_restart_pending.store(false);
            return;
        }
        uint32_t seen = g_av_errors.load();
        for (int i = 0; i < 10; ++i) {
            const bool ok = av_stream_restart_once();
            const uint32_t now = g_av_errors.load();
            if (ok && now == seen) break;  // else: the new stream died as well (a second quick change of the output)
            seen = now;
            std::this_thread::sleep_for(std::chrono::milliseconds(ok ? 100 : 500));
        }
        g_av_restart_pending.store(false);
        // An error between the last check and the line above started no worker.
        if (g_av_errors.load() == seen || g_av_restart_pending.exchange(true)) return;
    }
}

void av_aaudio_error_callback(AAudioStream* /*stream*/, void* /*user*/, aaudio_result_t error) {
    if (g_audio_exit.load(std::memory_order_acquire)) return;
    MLR_LOGW(kTag, "AVAudioEngine AAudio stream error %d (%s): reopening the stream", static_cast<int>(error),
             AAudio_convertResultToText(error));
    g_av_errors.fetch_add(1);
    if (g_av_restart_pending.exchange(true)) return;
    std::thread(av_stream_restart_worker).detach();
}

void open_av_stream_locked(AVAudioState& st) {
    if (g_audio_exit.load(std::memory_order_acquire) || st.stream) return;
    st.scratch.assign(static_cast<size_t>(kAvMaxChannels) * kMaxChunk, 0.0f);
    AAudioStreamBuilder* builder = nullptr;
    if (AAudio_createStreamBuilder(&builder) != AAUDIO_OK || !builder) {
        MLR_LOGW(kTag, "AVAudioEngine: AAudio_createStreamBuilder failed");
        return;
    }
    AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setSampleRate(builder, static_cast<int32_t>(st.sample_rate));
    AAudioStreamBuilder_setChannelCount(builder, static_cast<int32_t>(kAvOutChannels));
    AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_FLOAT);
    AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    // Pull 512 frames per callback like a default macOS IO buffer (the device burst is 192 frames).
    AAudioStreamBuilder_setFramesPerDataCallback(builder, kAvFramesPerCallback);
    AAudioStreamBuilder_setDataCallback(builder, av_aaudio_callback, nullptr);
    AAudioStreamBuilder_setErrorCallback(builder, av_aaudio_error_callback, nullptr);
    if (AAudioStreamBuilder_openStream(builder, &st.stream) == AAUDIO_OK && st.stream) {
        g_av_buffer.opened(st.stream, kAvFramesPerCallback);
        AAudioStream_requestStart(st.stream);
        MLR_LOGI(kTag, "AVAudioEngine AAudio stream started (%u Hz, %u ch, sources=%zu, %d frames/callback, burst %d, buffer "
                 "%d of %d)",
                 st.sample_rate, kAvOutChannels, st.sources.size(), AAudioStream_getFramesPerDataCallback(st.stream),
                 AAudioStream_getFramesPerBurst(st.stream), g_av_buffer.size.load(),
                 AAudioStream_getBufferCapacityInFrames(st.stream));
    } else {
        st.stream = nullptr;
        MLR_LOGW(kTag, "AVAudioEngine AAudio openStream failed");
    }
    AAudioStreamBuilder_delete(builder);
}
#endif

// One source bus as the log shows it: "36 ch ambisonic order 5 ACN/SN3D (tag 0x00be0024)", "2 ch stereo (tag ...)".
std::string bus_text(uint32_t tag, uint32_t channels) {
    char b[96];
    const uint32_t hi = tag & 0xFFFF0000u;
    if (hi == kTagHoaAcnSn3d || hi == kTagHoaAcnN3d) {
        const auto order = static_cast<int>(std::lround(std::sqrt(static_cast<double>(channels)))) - 1;
        std::snprintf(b, sizeof(b), "%u ch ambisonic order %d %s (tag 0x%08x)", channels, order,
                      hi == kTagHoaAcnSn3d ? "ACN/SN3D" : "ACN/N3D", tag);
        return b;
    }
    const char* name = nullptr;
    switch (tag >> 16) {
        case 100: name = "mono"; break;
        case 101: name = "stereo"; break;
        case 102: name = "stereo headphones"; break;
        case 106: name = "binaural"; break;
        case 0: name = "channel descriptions"; break;
        case 1: name = "channel bitmap"; break;
        default: name = "layout"; break;
    }
    std::snprintf(b, sizeof(b), "%u ch %s (tag 0x%08x)", channels, name, tag);
    return b;
}

// --- "Audio 10.0s (O2)" line --------------------------------------------------------------------------------------
// The point of the stereo mode is CPU time on Wwise's own thread, AK::AudioMgr (it renders the busses and voices).
// The metal runtime's per-thread lines only show the busiest threads, so AK::AudioMgr can drop out of them once it is
// cheaper; this line always names it. It also shows the other Wwise threads (names starting "AK::") and what our
// AAudio mixer costs, so both ends of the path are in one place. Runs on its own thread (mlr-aud-stats), started by
// the first AVAudioEngine start; one /proc/self/task walk (~75 threads) every 10 s.

// The CPU clock of one thread of this process (run time in ns, the first field of /proc/<tid>/schedstat):
// MAKE_THREAD_CPUCLOCK(tid, CPUCLOCK_SCHED) of the kernel's include/linux/posix-timers.h, as in perf_hint.cpp. The
// kernel lets a process read the clocks of its own threads; a thread that has ended answers EINVAL.
bool thread_cpu_ns(int tid, int64_t* out) {
    const auto clock = static_cast<clockid_t>((~static_cast<uint32_t>(tid) << 3) | 6u);
    timespec ts{};
    if (clock_gettime(clock, &ts) != 0) return false;
    *out = static_cast<int64_t>(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec;
    return true;
}

std::string thread_comm(int tid) {
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/self/task/%d/comm", tid);
    std::string name;
    if (FILE* f = std::fopen(path, "re")) {
        char b[64] = {};
        if (std::fgets(b, sizeof(b), f)) name = b;
        std::fclose(f);
    }
    while (!name.empty() && (name.back() == '\n' || name.back() == ' ')) name.pop_back();
    return name;
}

struct WwiseThread {
    int tid = 0;
    bool audio_mgr = false;  // comm is exactly "AK::AudioMgr"
    int64_t last_ns = 0;
};

// The process's threads named "AK::*", with their CPU clocks now. Threads seen in `prev` keep their old reading in
// last_ns (the caller takes the delta); new ones start from now and are counted from the next window.
std::vector<WwiseThread> scan_wwise_threads(const std::vector<WwiseThread>& prev, std::vector<int64_t>* now_ns) {
    std::vector<WwiseThread> out;
    now_ns->clear();
    DIR* d = opendir("/proc/self/task");
    if (!d) return out;
    while (const dirent* e = readdir(d)) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        const int tid = std::atoi(e->d_name);
        const std::string n = thread_comm(tid);
        if (n.rfind("AK::", 0) != 0) continue;
        int64_t cur = 0;
        if (!thread_cpu_ns(tid, &cur)) continue;  // ended between readdir and now
        WwiseThread t;
        t.tid = tid;
        t.audio_mgr = n == "AK::AudioMgr";
        t.last_ns = cur;
        for (const auto& p : prev) {
            if (p.tid == tid) t.last_ns = p.last_ns;
        }
        out.push_back(t);
        now_ns->push_back(cur);
    }
    closedir(d);
    return out;
}

[[noreturn]] void audio_stats_loop() {
    pthread_setname_np(pthread_self(), "mlr-aud-stats");
    std::vector<WwiseThread> threads;
    std::vector<int64_t> now_ns;
    threads = scan_wwise_threads({}, &now_ns);  // baseline: the first window already has a value
    int64_t t_prev = monotonic_ns();
    for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(10));
        const int64_t t_now = monotonic_ns();
        const double win_ns = static_cast<double>(std::max<int64_t>(1, t_now - t_prev));
        t_prev = t_now;

        threads = scan_wwise_threads(threads, &now_ns);
        int64_t mgr_ns = 0, other_ns = 0;
        int mgr_tid = 0;
        size_t others = 0;
        for (size_t i = 0; i < threads.size(); ++i) {
            const int64_t delta = std::max<int64_t>(0, now_ns[i] - threads[i].last_ns);
            if (threads[i].audio_mgr) {
                mgr_ns += delta;
                mgr_tid = threads[i].tid;
            } else {
                other_ns += delta;
                ++others;
            }
            threads[i].last_ns = now_ns[i];
        }

        const uint64_t mix_ns = g_mix_ns.exchange(0, std::memory_order_relaxed);
        const uint64_t mix_max = g_mix_max_ns.exchange(0, std::memory_order_relaxed);
        const uint64_t calls = g_mix_calls.exchange(0, std::memory_order_relaxed);
        const uint64_t pulls = g_mix_pulls.exchange(0, std::memory_order_relaxed);
        if (calls == 0 && mgr_ns == 0 && other_ns == 0) continue;  // nothing played (paused / in the background)
        int32_t dry = 0, buffer = 0;
        uint32_t gaps = 0;
#if defined(__ANDROID__) || defined(MLR_LINUX_HOST)
        dry = g_av_buffer.dry.exchange(0, std::memory_order_relaxed);
        buffer = g_av_buffer.size.load(std::memory_order_relaxed);
        gaps = g_av_gaps.exchange(0, std::memory_order_relaxed);
#endif

        char mgr[96];
        if (mgr_tid != 0) {
            std::snprintf(mgr, sizeof(mgr), "AK::AudioMgr %.1f %% of a core (tid %d)", 100.0 * mgr_ns / win_ns, mgr_tid);
        } else {
            std::snprintf(mgr, sizeof(mgr), "AK::AudioMgr not found among the process's threads");
        }
        MLR_LOGI(kTag,
                 "Audio %.1fs (O2): output %s, %s; %s; other AK:: threads %.1f %% (%zu); mixer callback %.1f %% "
                 "(%llu calls, avg %.0f us, max %.0f us, %.1f sources/call); device ran dry %d times, game's sound ended "
                 "early %u times; buffer %d frames",
                 win_ns / 1e9, output_mode_text(), g_mode_note.load(std::memory_order_relaxed), mgr, 100.0 * other_ns / win_ns, others,
                 100.0 * static_cast<double>(mix_ns) / win_ns, static_cast<unsigned long long>(calls),
                 calls ? static_cast<double>(mix_ns) / 1e3 / static_cast<double>(calls) : 0.0,
                 static_cast<double>(mix_max) / 1e3,
                 calls ? static_cast<double>(pulls) / static_cast<double>(calls) : 0.0, dry, gaps, buffer);
    }
}

void start_audio_stats_once() {
    static std::atomic<bool> started{false};
    if (started.exchange(true, std::memory_order_acq_rel)) return;
    std::thread(audio_stats_loop).detach();
}

}  // namespace

ChannelLayoutDesc describe_channel_layout_tag(uint32_t tag) {
    ChannelLayoutDesc d;
    d.tag = tag;
    const uint32_t hi = tag >> 16;
    if (tag == kTagUseChannelDescriptions || tag == kTagUseChannelBitmap) return d;  // need the full struct
    if ((tag & 0xFFFF0000u) == kTagHoaAcnSn3d || (tag & 0xFFFF0000u) == kTagHoaAcnN3d) {
        d.channels = tag & 0xFFFFu;
        for (uint32_t i = 0; i < d.channels; ++i) d.labels.push_back(kLblHoaAcn0 | i);
        d.known = true;
        return d;
    }
    for (const auto& t : tag_label_table()) {
        if (t.tag_hi == hi && t.labels.size() == (tag & 0xFFFFu)) {
            d.labels.assign(t.labels.begin(), t.labels.end());
            d.channels = static_cast<uint32_t>(d.labels.size());
            d.known = true;
            return d;
        }
    }
    d.channels = tag & 0xFFFFu;
    d.labels.assign(d.channels, kLblUnknown);
    warn_unknown_layout_once("tag", tag);
    return d;
}

ChannelLayoutDesc describe_channel_layout(const void* acl) {
    if (!acl) return {};
    const auto* p = static_cast<const uint8_t*>(acl);
    uint32_t tag, bitmap, ndesc;
    std::memcpy(&tag, p, 4);
    std::memcpy(&bitmap, p + 4, 4);
    std::memcpy(&ndesc, p + 8, 4);
    if (tag == kTagUseChannelBitmap) {
        ChannelLayoutDesc d;
        d.tag = tag;
        for (uint32_t bit = 0; bit < 18; ++bit) {
            if (bitmap & (1u << bit)) d.labels.push_back(bit + 1);  // kAudioChannelBit_X == 1 << (label X - 1)
        }
        if (bitmap >> 18) warn_unknown_layout_once("channel bitmap", bitmap);
        d.channels = static_cast<uint32_t>(d.labels.size());
        d.known = d.channels > 0;
        return d;
    }
    if (tag == kTagUseChannelDescriptions) {
        ChannelLayoutDesc d;
        d.tag = tag;
        d.known = true;
        for (uint32_t i = 0; i < ndesc && i < 64; ++i) {  // AudioChannelDescription: label, flags, coordinates[3]
            uint32_t label;
            std::memcpy(&label, p + 12 + static_cast<size_t>(i) * 20, 4);
            if (label == 0 || label == kLblUnknown) {
                d.known = false;
                warn_unknown_layout_once("channel description label", label);
            }
            d.labels.push_back(label);
        }
        d.channels = static_cast<uint32_t>(d.labels.size());
        return d;
    }
    return describe_channel_layout_tag(tag);
}

ChannelLayoutDesc default_channel_layout(uint32_t channels) {
    if (channels == 1) return describe_channel_layout_tag((100u << 16) | 1);
    if (channels == 2) return describe_channel_layout_tag((101u << 16) | 2);
    ChannelLayoutDesc d;
    d.tag = (147u << 16) | channels;  // kAudioChannelLayoutTag_DiscreteInOrder
    d.channels = channels;
    d.labels.assign(channels, kLblUnknown);
    return d;
}

extern "C" void* darwin_Block_copy(void* blk);
extern "C" void darwin_Block_release(void* blk);

// The entry's copy of the render block is released when the entry lets it go: refused, replaced for the same node, or
// forgotten with the node (until 2026-12-09 never: one block per voice leaked, and the game makes them by the hundred).
void av_source_register(void* node, void* render_block, double sample_rate, const ChannelLayoutDesc& layout,
                        bool interleaved) {
    auto& st = av_audio_state();
    AVBlockLiteral* copied = render_block ? static_cast<AVBlockLiteral*>(darwin_Block_copy(render_block)) : nullptr;
    if (!copied || !copied->invoke) {
        MLR_LOGW(kTag, "AVAudioSourceNode %p: render block %p has no invoke; node stays silent", node, render_block);
        if (copied) darwin_Block_release(copied);
        return;
    }
    const uint32_t channels = layout.channels;
    if (channels < 1 || channels > kAvMaxChannels) {
        MLR_LOGW(kTag, "AVAudioSourceNode %p: %u channels (layout tag 0x%08x) not supported (max %u); node stays silent",
                 node, channels, layout.tag, kAvMaxChannels);
        darwin_Block_release(copied);
        return;
    }
    AVBlockLiteral* replaced = nullptr;
    std::unique_lock lock(st.mtx);
    if (sample_rate >= 8000.0 && sample_rate <= 192000.0) st.sample_rate = static_cast<uint32_t>(sample_rate);
    AVSourceEntry* e = find_source(st, node);
    if (!e) {
        st.sources.push_back({});
        e = &st.sources.back();
        e->node = node;
    }
    if (e->block != copied) replaced = e->block;
    e->block = copied;
    e->sample_rate = st.sample_rate;
    e->channels = channels;
    e->layout_tag = layout.tag;
    e->interleaved = interleaved;
    e->connected = false;
    e->labels.fill(kLblUnknown);
    for (uint32_t c = 0; c < channels && c < layout.labels.size(); ++c) e->labels[c] = layout.labels[c];
    recompute_gains(*e);

    if (channels >= 2) {  // the bus nodes (main mix, passthrough); mono object voices come by the hundred
        MLR_LOGI(kTag, "AVAudioSourceNode %p: %u Hz, %u ch, layout tag 0x%08x%s", node, e->sample_rate, channels,
                 layout.tag, layout.known ? "" : " (channel labels not decoded)");
    }
    lock.unlock();  // the render callback invokes blocks under st.mtx: the old one is out of its reach now
    if (replaced) darwin_Block_release(replaced);
}

void av_source_forget(void* node) {
    auto& st = av_audio_state();
    std::vector<AVBlockLiteral*> blocks;
    {
        std::lock_guard lock(st.mtx);
        auto end = std::remove_if(st.sources.begin(), st.sources.end(), [&](const AVSourceEntry& e) { return e.node == node; });
        for (auto it = end; it != st.sources.end(); ++it) {
            if (it->block) blocks.push_back(it->block);
        }
        st.sources.erase(end, st.sources.end());
    }
    for (AVBlockLiteral* b : blocks) darwin_Block_release(b);
}

void av_source_set_position(void* node, float x, float y, float z) {
    auto& st = av_audio_state();
    std::lock_guard lock(st.mtx);
    if (AVSourceEntry* e = find_source(st, node)) {
        e->pos[0] = x;
        e->pos[1] = y;
        e->pos[2] = z;
        e->positioned = true;
        recompute_gains(*e);
    }
}

void av_source_get_position(void* node, float* x, float* y, float* z) {
    auto& st = av_audio_state();
    std::lock_guard lock(st.mtx);
    const AVSourceEntry* e = find_source(st, node);
    if (x) *x = e ? e->pos[0] : 0.0f;
    if (y) *y = e ? e->pos[1] : 0.0f;
    if (z) *z = e ? e->pos[2] : 0.0f;
}

void av_source_set_volume(void* node, float volume) {
    auto& st = av_audio_state();
    std::lock_guard lock(st.mtx);
    if (AVSourceEntry* e = find_source(st, node)) {
        e->volume = volume;
        recompute_gains(*e);
    }
}

float av_source_volume(void* node) {
    auto& st = av_audio_state();
    std::lock_guard lock(st.mtx);
    const AVSourceEntry* e = find_source(st, node);
    return e ? e->volume : 1.0f;
}

void av_engine_attach(void* engine, void* node) {
    auto& st = av_audio_state();
    std::lock_guard lock(st.mtx);
    engine_entry(st, engine);
    if (AVSourceEntry* e = find_source(st, node)) e->engine = engine;
}

void av_engine_detach(void* engine, void* node) {
    auto& st = av_audio_state();
    std::lock_guard lock(st.mtx);
    if (AVSourceEntry* e = find_source(st, node); e && e->engine == engine) {
        e->engine = nullptr;
        e->connected = false;
    }
}

void av_engine_set_connected(void* engine, void* node, bool connected) {
    auto& st = av_audio_state();
    std::lock_guard lock(st.mtx);
    AVSourceEntry* e = find_source(st, node);
    if (!e) return;  // not a source node (environment / mixer node)
    if (connected && !e->engine) e->engine = engine;
    e->connected = connected;
}

void av_engine_start(void* engine) {
    start_audio_stats_once();  // outside st.mtx: it may create a thread
    auto& st = av_audio_state();
    std::lock_guard lock(st.mtx);
    AVEngineEntry& en = engine_entry(st, engine);
    if (!en.running) {
        // What Wwise renders into this engine (runtime audit O2): its connected multichannel busses (the main mix and,
        // in the spatial path, the stereo passthrough) and its mono object voices (spatial path only; they are
        // connected one by one while they play). Stereo mode shows one "2 ch stereo" bus and no voices.
        size_t attached = 0, connected = 0, mono = 0, mono_connected = 0;
        std::string busses;
        for (const auto& s : st.sources) {
            if (s.engine != engine) continue;
            ++attached;
            if (s.connected) ++connected;
            if (s.channels == 1) {
                ++mono;
                if (s.connected) ++mono_connected;
                continue;
            }
            if (!s.connected) continue;
            if (!busses.empty()) busses += " + ";
            busses += bus_text(s.layout_tag, s.channels);
        }
        if (busses.empty()) busses = "no multichannel bus connected";
        MLR_LOGI(kTag,
                 "AVAudioEngine %p start: %zu source nodes attached, %zu connected; Wwise renders %s, %zu mono object "
                 "voices (%zu connected); audio output mode %s, %s",
                 engine, attached, connected, busses.c_str(), mono, mono_connected, output_mode_text(),
                 g_mode_note.load(std::memory_order_relaxed));
        if (const NodeGraph::Count c = node_graph().count(engine); c.players + c.mixers + c.effects) {
            const double rate = node_graph().rate_of(engine);
            MLR_LOGI(kTag, "AVAudioEngine %p: %zu player nodes, %zu mixers, %zu effects at %.0f Hz", engine, c.players,
                     c.mixers, c.effects, rate);
            // The stream runs at the rate of the source nodes; without any, at the players'.
            if (attached == 0 && !stream_open(st) && rate >= 8000.0 && rate <= 192000.0) st.sample_rate = static_cast<uint32_t>(rate);
        }
    }
    en.running = true;
    node_graph().set_running(engine, true);
#if defined(__ANDROID__) || defined(MLR_LINUX_HOST)
    open_av_stream_locked(st);
#endif
}

void av_engine_stop(void* engine) {
    auto& st = av_audio_state();
    std::lock_guard lock(st.mtx);
    engine_entry(st, engine).running = false;
    node_graph().set_running(engine, false);
    MLR_LOGI(kTag, "AVAudioEngine %p stop", engine);
}

void av_engine_forget(void* engine) {
    node_graph().forget_engine(engine);
    auto& st = av_audio_state();
    std::lock_guard lock(st.mtx);
    for (auto& s : st.sources) {
        if (s.engine == engine) {
            s.engine = nullptr;
            s.connected = false;
        }
    }
    st.engines.erase(std::remove_if(st.engines.begin(), st.engines.end(), [&](const AVEngineEntry& e) { return e.engine == engine; }),
                     st.engines.end());
}

bool av_engine_is_running(void* engine) {
    auto& st = av_audio_state();
    std::lock_guard lock(st.mtx);
    return engine_running(st, engine);
}

void set_legacy_spatial_output(bool legacy) {
    g_legacy_spatial.store(legacy, std::memory_order_relaxed);
    // Usually called before the log file is open: this line then only reaches logcat, the profile that applies it repeats it.
    MLR_LOGI(kTag, "Audio output mode set: %s",
             legacy ? "spatial (legacy: Wwise renders its 36-channel ambisonic bed + object voices, folded to stereo)"
                    : "stereo (Wwise renders a 2-channel main mix)");
}

bool legacy_spatial_output() { return g_legacy_spatial.load(std::memory_order_relaxed); }

void set_output_gain_percent(int percent) {
    const int p = std::clamp(percent, 25, 400);
    static std::atomic<bool> s_logged{false};
    const float old = g_output_gain.exchange(static_cast<float>(p) / 100.0f, std::memory_order_relaxed);
    if (old != static_cast<float>(p) / 100.0f || !s_logged.exchange(true)) {
        MLR_LOGI(kTag, "Audio output gain: %d%% (%+.1f dB, soft limiter above -1.9 dBFS)", p,
                 20.0 * std::log10(static_cast<double>(p) / 100.0));
    }
}

void note_output_mode(const char* text) { g_mode_note.store(text, std::memory_order_relaxed); }

void set_screen_hidden(HiddenSound sound) {
    if (!set_hidden_sound(sound, monotonic_ns() / 1000)) return;
    MLR_LOGI(kTag, "Audio output: %s", sound == HiddenSound::kHeard   ? "heard again, the game's screen is back"
                                       : sound == HiddenSound::kMuted ? "silent, the game's screen is hidden; the game goes on"
                                                                      : "held, the game's screen is hidden and the game stands still");
}

// --- AudioUnit properties (AUHAL output unit) ---
constexpr uint32_t kAUPropLatency = 12;
constexpr uint32_t kAUPropMaxFramesPerSlice = 14;
constexpr uint32_t kAUPropShouldAllocateBuffer = 51;
constexpr uint32_t kAUOutPropCurrentDevice = 2000;
constexpr uint32_t kAUOutPropIsRunning = 2001;
constexpr uint32_t kAUOutPropEnableIO = 2003;
constexpr uint32_t kAUOutPropHasIO = 2006;

void log_au_property_once(const char* what, uint32_t prop, uint32_t scope, uint32_t elem, const char* note) {
    static std::mutex mtx;
    static std::vector<uint64_t> seen;
    const uint64_t key = (static_cast<uint64_t>(prop) << 24) ^ (static_cast<uint64_t>(scope) << 8) ^ elem ^
                         (static_cast<uint64_t>(what[9]) << 56);
    {
        std::lock_guard lock(mtx);
        if (std::find(seen.begin(), seen.end(), key) != seen.end()) return;
        seen.push_back(key);
    }
    MLR_LOGI(kTag, "%s(prop %u, scope %u, elem %u): %s", what, prop, scope, elem, note);
}

int32_t audio_unit_set_property(AUGraphInstance* u, uint32_t prop, uint32_t scope, uint32_t elem, const void* data,
                                uint32_t size) {
    if (!u) return -50;
    if (u->mixer) {
        const int32_t r = u->mixer->set_property(prop, scope, elem, data, size);
        if (r == MixerUnit::kNotHandled) {
            log_au_property_once("AudioUnitSetProperty", prop, scope, elem, "mixer: accepted, not applied");
            return 0;
        }
        if (r != 0) MLR_LOGW(kTag, "mixer unit: property %u (scope %u, bus %u, %u bytes) refused: %d", prop, scope, elem, size, r);
        return r;
    }
    if (prop == kAUPropStreamFormat) {
        if (!data || size < sizeof(StreamDesc)) return kAUInvalidPropertyValueError;
        StreamDesc d{};
        std::memcpy(&d, data, sizeof(d));
        MLR_LOGI(kTag, "AudioUnitSetProperty(StreamFormat, scope %u, elem %u): %.0f Hz '%s' flags 0x%x, %u ch, %u bits, "
                 "%u bytes/frame", scope, elem, d.mSampleRate, fourcc_str(d.mFormatID).c_str(), d.mFormatFlags,
                 d.mChannelsPerFrame, d.mBitsPerChannel, d.mBytesPerFrame);
        // The input scope is the side the render callback feeds; the output scope of an AUHAL is the device side.
        if (scope == kAUScopeInput) {
            const bool supported = d.mFormatID == fourcc("lpcm") && d.mChannelsPerFrame >= 1 &&
                                   d.mChannelsPerFrame <= kMaxRenderChannels &&
                                   (((d.mFormatFlags & kFmtFlagFloat) && (d.mBitsPerChannel == 32 || d.mBitsPerChannel == 64)) ||
                                    ((d.mFormatFlags & kFmtFlagSignedInt) && (d.mBitsPerChannel == 16 || d.mBitsPerChannel == 32)));
            if (!supported) {
                MLR_LOGW(kTag, "AudioUnitSetProperty(StreamFormat): unsupported client format, refused");
                return kAUInvalidPropertyValueError;
            }
            u->format = d;
        }
        return 0;
    }
    if (prop == kAUPropSetRenderCallback) {
        if (!data || size < sizeof(void*) * 2) return kAUInvalidPropertyValueError;
        struct CallbackStruct {
            AURenderCallback proc;
            void* refcon;
        } s{};
        std::memcpy(&s, data, sizeof(s));
        u->callback = s.proc;
        u->refcon = s.refcon;
        MLR_LOGI(kTag, "AudioUnitSetProperty(SetRenderCallback): proc=%p", reinterpret_cast<void*>(s.proc));
        return 0;
    }
    log_au_property_once("AudioUnitSetProperty", prop, scope, elem, "accepted, not applied");
    return 0;
}

int32_t audio_unit_get_property(AUGraphInstance* u, uint32_t prop, uint32_t scope, uint32_t elem, void* out_data,
                                uint32_t* io_size) {
    if (!io_size) return -50;
    std::vector<uint8_t> v;
    auto put = [&v](const auto& x) {
        v.resize(sizeof(x));
        std::memcpy(v.data(), &x, sizeof(x));
    };
    if (u && u->mixer) {
        v.resize(64);
        uint32_t n = 0;
        const int32_t r = u->mixer->get_property(prop, scope, elem, v.data(), n);
        if (r == 0) {
            if (out_data) std::memcpy(out_data, v.data(), std::min(*io_size, n));
            *io_size = std::min(*io_size, n);
        }
        if (r != MixerUnit::kNotHandled) return r;
    }
    switch (prop) {
        case kAUPropStreamFormat:
            if (scope == kAUScopeInput && u) {
                put(u->format);
            } else {
                StreamDesc dev = default_stream_desc();  // device side: what the AAudio stream gets
                put(dev);
            }
            break;
        case kAUPropSampleRate: put(kHalSampleRate); break;
        case kAUPropElementCount: put(uint32_t{1}); break;
        case kAUPropLatency: put(0.0); break;
        case kAUPropMaxFramesPerSlice: put(kMaxFramesPerSlice); break;
        case kAUPropShouldAllocateBuffer: put(uint32_t{1}); break;
        case kAUOutPropCurrentDevice: put(kHalOutputDevice); break;
        case kAUOutPropIsRunning: put(uint32_t{u && u->running.load() ? 1U : 0U}); break;
        case kAUOutPropEnableIO: put(uint32_t{scope == kAUScopeInput ? 0U : 1U}); break;
        case kAUOutPropHasIO: put(uint32_t{scope == kAUScopeInput ? 0U : 1U}); break;
        default:
            log_au_property_once("AudioUnitGetProperty", prop, scope, elem, "not implemented -> kAudioUnitErr_InvalidProperty");
            return kAUInvalidPropertyError;
    }
    const uint32_t n = std::min<uint32_t>(*io_size, static_cast<uint32_t>(v.size()));
    if (out_data && n) std::memcpy(out_data, v.data(), n);
    *io_size = n;
    return 0;
}

// AudioUnitGetPropertyInfo: how large the answer above is, and whether the property can be set.
int32_t audio_unit_get_property_info(AUGraphInstance* u, uint32_t prop, uint32_t scope, uint32_t elem, uint32_t* out_size,
                                     uint8_t* out_writable) {
    uint32_t size = 0;
    int32_t r = 0;
    if (prop == 23 /* kAudioUnitProperty_SetRenderCallback: only set */) {
        size = 16;
    } else {
        uint8_t answer[64];
        size = sizeof(answer);
        r = audio_unit_get_property(u, prop, scope, elem, answer, &size);
        if (r != 0) size = 0;
    }
    if (out_size) *out_size = size;
    if (out_writable) {
        *out_writable = r == 0 && (prop == 23 || prop == kAUPropStreamFormat || prop == kAUPropSampleRate || prop == kAUPropMaxFramesPerSlice ||
                                   prop == kAUOutPropCurrentDevice || prop == kAUOutPropEnableIO);
    }
    return r;
}

// Called on the main thread when -[NSApplication run] returns to a quitting game. On a Mac NSApplicationMain never
// returns: the process exits and CoreAudio callbacks stop before C++ destructors could free what they read. Here the
// shim does return, so the game's main runs its teardown while the AAudio callback threads are still calling into the
// game's audio engine. Silence every callback, close the streams (AAudioStream_close waits for a callback in flight)
// and stop the AudioQueue / AVAudioEngine pull paths before that teardown begins.
void audio_shutdown_for_exit() {
    if (g_audio_exit.exchange(true, std::memory_order_acq_rel)) return;
    MLR_LOGI(kTag, "Audio shutdown for exit: stopping output callbacks before the game frees its audio engine");
    if (void (*stop)() = node_graph().on_exit.load()) stop();
#if defined(__ANDROID__) || defined(MLR_LINUX_HOST)
    {
        std::vector<AUGraphInstance*> graphs;
        {
            std::lock_guard lock(g_au_instances_mtx);
            graphs = g_au_instances;
        }
        std::lock_guard lock(g_au_streams_mtx);
        for (AUGraphInstance* g : graphs) {
            if (!g) continue;
            g->running.store(false, std::memory_order_relaxed);
            if (AAudioStream* s = g->stream) {
                g->stream = nullptr;  // a restart worker that has not run yet finds the graph closed
                AAudioStream_requestStop(s);
                AAudioStream_close(s);
            }
        }
    }
    {
        std::vector<AudioQueueObj*> queues;
        {
            std::lock_guard lock(g_aq_streams_mtx);
            queues.assign(g_aq_live.begin(), g_aq_live.end());
            g_aq_live.clear();
            for (AudioQueueObj* q : queues) {
                if (!q) continue;
                if (AAudioStream* s = q->stream) {
                    q->stream = nullptr;
                    AAudioStream_requestStop(s);
                    AAudioStream_close(s);
                }
            }
        }
        for (AudioQueueObj* q : queues) {
            {
                std::lock_guard lock(q->mtx);
                q->started = false;
                q->quit = true;
            }
            q->cv.notify_one();
            if (std::this_thread::get_id() != q->worker_id && q->worker.joinable()) q->worker.join();
        }
    }
    {
        auto& st = av_audio_state();
        AAudioStream* s = nullptr;
        {
            std::lock_guard lock(st.mtx);
            for (AVEngineEntry& e : st.engines) e.running = false;
            s = st.stream;
            st.stream = nullptr;
        }
        if (s) {  // outside st.mtx: the callback takes it
            AAudioStream_requestStop(s);
            AAudioStream_close(s);
        }
    }
#endif
}

void* host_output_open(uint32_t rate, void (*render)(void* user, float* out, uint32_t frames), void* user) {
    AUGraphInstance* const g = new_au_instance();
    g->format = default_stream_desc();
    g->format.mSampleRate = rate;
    g->format.mFormatID = kFormatLpcm;
    g->format.mFormatFlags = kFmtFlagFloat | kFmtFlagPacked;
    g->format.mChannelsPerFrame = 2;
    g->format.mBitsPerChannel = 32;
    g->format.mBytesPerFrame = g->format.mBytesPerPacket = 8;
    g->format.mFramesPerPacket = 1;
    g->refcon = new HostOutput{render, user};
    g->callback = [](void* p, uint32_t*, const AudioTimeStamp*, uint32_t, uint32_t frames, AudioBufferList* abl) -> int32_t {
        const auto* const o = static_cast<const HostOutput*>(p);
        o->render(o->user, static_cast<float*>(abl->mBuffers[0].mData), frames);
        return 0;
    };
    au_graph_start(g);
    return g;
}

void register_audio_shims(loader::SymbolResolver& resolver) {
    register_openal(resolver);
    auto reg_at = [&](const char* name, auto ptr) {
        resolver.register_host_library_symbol("AudioToolbox", name, ::machlator::x86::host_fn(ptr));
    };
    reg_at("_NewAUGraph", &new_au_graph);
    reg_at("_DisposeAUGraph", &dispose_au_graph);
    reg_at("_AUGraphOpen", &au_graph_open);
    reg_at("_AUGraphClose", &au_graph_close);
    reg_at("_AUGraphInitialize", &au_graph_init);
    reg_at("_AUGraphAddNode", &au_graph_add_node);
    reg_at("_AUGraphNodeInfo", &au_graph_node_info);
    reg_at("_AUGraphConnectNodeInput", &au_graph_connect);
    reg_at("_AUGraphSetNodeInputCallback", &au_graph_set_input_cb);
    reg_at("_AUGraphStart", &au_graph_start);
    reg_at("_AUGraphStop", &au_graph_stop);
    reg_at("_AUGraphIsRunning", +[](AUGraphInstance* g, uint8_t* out) -> int32_t {
        if (!g || !out) return -50;
        *out = g->running.load() ? 1 : 0;
        return 0;
    });
    reg_at("_AudioUnitSetProperty", &audio_unit_set_property);
    reg_at("_AudioUnitGetProperty", &audio_unit_get_property);
    reg_at("_AudioUnitGetPropertyInfo", &audio_unit_get_property_info);
    reg_at("_AudioUnitInitialize", +[](void*) -> int32_t { return 0; });
    reg_at("_AudioUnitSetParameter", &audio_unit_set_parameter);
    reg_at("_AudioUnitGetParameter", &audio_unit_get_parameter);
    reg_at("_AudioUnitAddRenderNotify", &au_add_render_notify);
    reg_at("_AudioUnitRemoveRenderNotify", &au_remove_render_notify);
    reg_at("_AUGraphAddRenderNotify", &au_add_render_notify);
    reg_at("_AUGraphRemoveRenderNotify", &au_remove_render_notify);
    reg_at("_AUGraphDisconnectNodeInput", &au_graph_disconnect);
    reg_at("_AUGraphRemoveNode", &au_graph_remove_node);
    reg_at("_AudioConverterNew", +[](const StreamDesc* src, const StreamDesc* dst, AudioConverter** out) -> int32_t {
        const int32_t r = audio_converter_new(src, dst, out);
        static std::atomic<int> s_logs{0};
        if (src && dst && (r != 0 || s_logs.load() < 16) && s_logs.fetch_add(1) < 64) {
            MLR_LOGI(kTag, "AudioConverterNew: '%s' %.0f Hz, %u ch, %u bits, flags 0x%x -> '%s' %.0f Hz, %u ch, %u bits, flags 0x%x: %s",
                     fourcc_str(src->mFormatID).c_str(), src->mSampleRate, src->mChannelsPerFrame, src->mBitsPerChannel,
                     src->mFormatFlags, fourcc_str(dst->mFormatID).c_str(), dst->mSampleRate, dst->mChannelsPerFrame,
                     dst->mBitsPerChannel, dst->mFormatFlags, r == 0 ? "ok" : "not supported ('fmt?')");
        }
        return r;
    });
    reg_at("_AudioConverterDispose", &audio_converter_dispose);
    reg_at("_AudioConverterReset", &audio_converter_reset);
    reg_at("_AudioConverterSetProperty", &audio_converter_set_property);
    reg_at("_AudioConverterGetProperty", &audio_converter_get_property);
    reg_at("_AudioConverterGetPropertyInfo", &audio_converter_get_property_info);
    reg_at("_AudioConverterFillComplexBuffer", &audio_converter_fill_complex_buffer);
    reg_at("_AudioConverterConvertBuffer", &audio_converter_convert_buffer);
    reg_at("_AudioConverterConvertComplexBuffer", &audio_converter_convert_complex_buffer);
    reg_at("_AudioUnitUninitialize", +[](void*) -> int32_t { return 0; });
    reg_at("_AudioOutputUnitStart", +[](AUGraphInstance* u) -> int32_t { return au_graph_start(u); });
    reg_at("_AudioOutputUnitStop", &au_graph_stop);
    reg_at("_AudioComponentFindNext", +[](void* prev, const void*) -> void* {
        return prev ? nullptr : reinterpret_cast<void*>(1);  // one component; NULL ends the caller's loop over them
    });
    reg_at("_AudioComponentInstanceNew", +[](void*, void** out_unit) -> int32_t {
        if (out_unit) *out_unit = new_au_instance();
        return 0;
    });
    reg_at("_AudioComponentInstanceDispose", &dispose_au_graph);
    // The same by the Component Manager, which was the way before 10.6 (Torchlight II). A ComponentDescription begins with
    // the type; the units' types are 'au..'.
    const auto reg_old = [&](const char* name, auto ptr) {
        resolver.register_host_library_symbol("CoreServices", name, ::machlator::x86::host_fn(ptr));
    };
    reg_old("_FindNextComponent", +[](void* prev, const uint32_t* wanted) -> void* {
        const bool unit = wanted && (*wanted == 0 || *wanted >> 16 == 0x6175);
        return prev || !unit ? nullptr : reinterpret_cast<void*>(1);
    });
    reg_old("_CountComponents", +[](const uint32_t* wanted) -> long {
        return wanted && (*wanted == 0 || *wanted >> 16 == 0x6175) ? 1 : 0;
    });
    reg_old("_OpenAComponent", +[](void* component, void** out_unit) -> int32_t {
        if (!component || !out_unit) return -50;
        *out_unit = new_au_instance();
        return 0;
    });
    reg_old("_OpenComponent", +[](void* component) -> void* { return component ? new_au_instance() : nullptr; });
    reg_old("_CloseComponent", &dispose_au_graph);
    // The one component AudioComponentFindNext gives. Its version, 0xMMMMmmbb, is a plain 1.7.0.
    reg_at("_AudioComponentInstanceGetComponent", +[](void* unit) -> void* {
        return unit ? reinterpret_cast<void*>(1) : nullptr;
    });
    reg_at("_AudioComponentGetVersion", +[](void* component, uint32_t* version) -> int32_t {
        if (!component || !version) return -50;
        *version = 0x00010700u;
        return 0;
    });
    reg_at("_AudioQueueNewOutput", &aq_new_output);
    // Recording: no input device here (kAudioQueueErr_InvalidDevice).
    reg_at("_AudioQueueNewInput", +[](const void*, void*, void*, void*, void*, uint32_t, void** out) -> int32_t {
        if (out) *out = nullptr;
        return -66680;
    });
    reg_at("_AudioQueueAllocateBuffer", &aq_allocate_buffer);
    reg_at("_AudioQueueAllocateBufferWithPacketDescriptions", &aq_allocate_buffer_with_packets);
    reg_at("_AudioQueueEnqueueBuffer", &aq_enqueue_buffer);
    reg_at("_AudioQueueEnqueueBufferWithParameters", &aq_enqueue_buffer_with_params);
    reg_at("_AudioQueueStart", &aq_start);
    reg_at("_AudioQueueStop", &aq_stop);
    reg_at("_AudioQueuePause", &aq_pause);
    reg_at("_AudioQueueFlush", &aq_flush);
    reg_at("_AudioQueueReset", &aq_reset);
    reg_at("_AudioQueueDispose", &aq_dispose);
    reg_at("_AudioQueueSetProperty", &aq_set_property);
    reg_at("_AudioQueueSetOfflineRenderFormat", &aq_set_offline_render_format);
    reg_at("_AudioQueueOfflineRender", &aq_offline_render);
    reg_at("_AudioFileOpenWithCallbacks", &af_open_with_callbacks);
    reg_at("_AudioFileClose", +[](void*) -> int32_t { return 0; });
    reg_at("_AudioFileGetPropertyInfo", +[](void*, uint32_t, uint32_t*, uint32_t*) -> int32_t { return af_unsupported(); });
    reg_at("_AudioFileGetProperty", +[](void*, uint32_t, uint32_t*, void*) -> int32_t { return af_unsupported(); });
    reg_at("_AudioFileReadPacketData", +[](void*, uint8_t, uint32_t*, void*, int64_t, uint32_t*, void*) -> int32_t {
        return af_unsupported();
    });

    auto reg_ca = [&](const char* name, auto ptr) {
        resolver.register_host_library_symbol("CoreAudio", name, ::machlator::x86::host_fn(ptr));
    };
    reg_ca("_AudioObjectGetPropertyDataSize", &audio_object_get_size);
    reg_ca("_AudioObjectGetPropertyData", &audio_object_get_data);
    reg_ca("_AudioObjectSetPropertyData", &audio_object_set_data);

    // NSString constant (Apple CFConstantString layout; isa = NSString). It was a nil pointer: an observer
    // registered for it with name:nil would receive every notification posted.
    struct ConstStr {
        void* isa;
        uint64_t flags;
        const char* str;
        uint64_t len;
    };
    static constexpr char kCfgChange[] = "AVAudioEngineConfigurationChangeNotification";
    static ConstStr s_cfg_change{objc::lookup_class("NSString"), 0x7c8, kCfgChange, sizeof(kCfgChange) - 1};
    static void* s_cfg_change_ptr = &s_cfg_change;
    resolver.register_host_library_symbol("AVFAudio", "_AVAudioEngineConfigurationChangeNotification", &s_cfg_change_ptr);
}

}  // namespace machlator::audio
