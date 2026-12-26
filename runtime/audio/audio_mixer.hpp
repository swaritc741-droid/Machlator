#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "audio_abi.hpp"
#include "audio_resampler.hpp"
#include "pi_mutex.hpp"

// Apple's mixer audio units ('aumx') as nodes of an AUGraph: the 3D mixer ('3dem', '3dmx'), the multichannel mixer ('mcmx')
// and the stereo mixer ('smxr'). Every input bus has a render callback (or another mixer) with its own format, and its own
// gain, place and playback rate; the sum is stereo. Found missing with eON's DirectSound, which is one 3D mixer with a bus
// per playing sound.

namespace machlator::audio {

constexpr int32_t kAUInvalidPropertyError = -10879;
constexpr int32_t kAUInvalidPropertyValueError = -10851;
constexpr int32_t kAUInvalidElementError = -10877;
constexpr int32_t kAUInvalidParameterError = -10878;

constexpr uint32_t kAUPropSampleRate = 2;
constexpr uint32_t kAUPropStreamFormat = 8;
constexpr uint32_t kAUPropElementCount = 11;
constexpr uint32_t kAUPropSetRenderCallback = 23;
constexpr uint32_t kAUProp3DMixerDistanceParams = 3010;
constexpr uint32_t kAUScopeGlobal = 0;
constexpr uint32_t kAUScopeInput = 1;
constexpr uint32_t kAUScopeOutput = 2;

struct CallbackStruct {  // AURenderCallbackStruct
    AURenderCallback proc;
    void* refcon;
};

struct MixerDistanceParams {  // the value of kAudioUnitProperty_3DMixerDistanceParams
    float mReferenceDistance;
    float mMaxDistance;
    float mMaxAttenuation;  // decibels
};

class MixerUnit {
public:
    enum class Kind { Spatial, MultiChannel, Stereo };
    static constexpr uint32_t kMaxBuses = 1024;
    static constexpr uint32_t kSlice = 512;  // frames a callback is asked for at once, as CoreAudio's default

    explicit MixerUnit(Kind kind) : kind_(kind), scratch_(new uint8_t[kMaxRenderChannels * kMaxFramesPerSlice * 8]) {
        (void)SincTables::get();
        set_bus_count(kind == Kind::MultiChannel ? 8 : 64);
    }

    Kind kind() const { return kind_; }

    // A sound put on a bus or taken off it, for a log: called on the thread that did it, outside every lock.
    struct BusReport {
        uint32_t bus;
        bool started;
        double rate;  // the new sound's format
        uint32_t channels, bits;
        uint64_t frames, calls, silent;  // what the sound that ended gave
        uint32_t errors;
        float peak;
    };
    void set_bus_report(void (*f)(const BusReport&)) { report_ = f; }
    double out_rate() const { return out_rate_.load(std::memory_order_relaxed); }

    // --- Properties and parameters (any thread, the callbacks included) ---
    int32_t set_property(uint32_t prop, uint32_t scope, uint32_t elem, const void* data, uint32_t size) {
        if (prop == kAUPropElementCount) {
            uint32_t n;
            if (!data || size < sizeof(n)) return kAUInvalidPropertyValueError;
            std::memcpy(&n, data, sizeof(n));
            if (scope != kAUScopeInput) return n == 1 ? 0 : kAUInvalidPropertyValueError;
            if (n == 0 || n > kMaxBuses) return kAUInvalidPropertyValueError;
            set_bus_count(n);
            return 0;
        }
        if (prop == kAUPropStreamFormat) {
            StreamDesc d;
            if (!data || size < sizeof(d)) return kAUInvalidPropertyValueError;
            std::memcpy(&d, data, sizeof(d));
            if (!is_readable_pcm(d) || !(d.mSampleRate >= 1000.0 && d.mSampleRate <= 384000.0)) return kFormatError;
            if (scope == kAUScopeOutput) {
                out_rate_.store(d.mSampleRate, std::memory_order_relaxed);
                return 0;
            }
            return with_bus(elem, [&](Bus& b) {
                b.set.format = d;
                ++b.set.serial;
            });
        }
        if (prop == kAUPropSampleRate) {
            double r;
            if (!data || size < sizeof(r)) return kAUInvalidPropertyValueError;
            std::memcpy(&r, data, sizeof(r));
            if (!(r >= 1000.0 && r <= 384000.0)) return kAUInvalidPropertyValueError;
            if (scope == kAUScopeOutput) {
                out_rate_.store(r, std::memory_order_relaxed);
                return 0;
            }
            return with_bus(elem, [&](Bus& b) {
                b.set.format.mSampleRate = r;
                ++b.set.serial;
            });
        }
        if (prop == kAUPropSetRenderCallback) {
            CallbackStruct s{};
            if (!data || size < sizeof(s)) return kAUInvalidPropertyValueError;
            std::memcpy(&s, data, sizeof(s));
            return set_callback(elem, s);
        }
        if (prop == kAUProp3DMixerDistanceParams && kind_ == Kind::Spatial) {
            MixerDistanceParams p;
            if (!data || size < sizeof(p)) return kAUInvalidPropertyValueError;
            std::memcpy(&p, data, sizeof(p));
            return with_bus(elem, [&](Bus& b) { b.set.reach = p; });
        }
        return kNotHandled;
    }
    // Copies the value to `out` (at least 40 bytes) and its size to `size`.
    int32_t get_property(uint32_t prop, uint32_t scope, uint32_t elem, void* out, uint32_t& size) {
        auto put = [&](const auto& v) {
            std::memcpy(out, &v, sizeof(v));
            size = sizeof(v);
            return 0;
        };
        if (prop == kAUPropElementCount) {
            std::lock_guard lock(mtx_);
            return put(scope == kAUScopeInput ? count_ : uint32_t{1});
        }
        if (prop == kAUPropStreamFormat || prop == kAUPropSampleRate) {
            StreamDesc d = default_stream_desc();
            if (scope == kAUScopeInput) {
                if (const int32_t e = with_bus(elem, [&](Bus& b) { d = b.set.format; }); e != 0) return e;
            } else {
                d.mSampleRate = out_rate();
            }
            return prop == kAUPropStreamFormat ? put(d) : put(d.mSampleRate);
        }
        if (prop == kAUProp3DMixerDistanceParams && kind_ == Kind::Spatial) {
            MixerDistanceParams p{};
            if (const int32_t e = with_bus(elem, [&](Bus& b) { p = b.set.reach; }); e != 0) return e;
            return put(p);
        }
        return kNotHandled;
    }
    int32_t set_callback(uint32_t bus, const CallbackStruct& s) {
        Bus* changed = nullptr;
        bool had = false;
        StreamDesc format;
        const int32_t e = with_bus(bus, [&](Bus& b) {
            had = b.set.proc != nullptr;
            format = b.set.format;
            b.set.proc = s.proc;
            b.set.refcon = s.refcon;
            b.set.source = nullptr;
            ++b.set.serial;
            changed = &b;
        });
        if (e != 0) return e;
        wait_unused(*changed);
        if (report_) {
            Bus& b = *changed;
            BusReport r{bus, false, format.mSampleRate, format.mChannelsPerFrame, format.mBitsPerChannel, b.frames.exchange(0),
                        b.calls.exchange(0), b.silent.exchange(0), b.errors.exchange(0), b.peak.exchange(0.0f)};
            if (had) report_(r);
            r.started = true;
            if (s.proc) report_(r);
        }
        return 0;
    }
    int32_t set_source(uint32_t bus, MixerUnit* source) {
        Bus* changed = nullptr;
        const int32_t e = with_bus(bus, [&](Bus& b) {
            b.set.proc = nullptr;
            b.set.refcon = nullptr;
            b.set.source = source == this ? nullptr : source;
            ++b.set.serial;
            changed = &b;
        });
        if (e != 0) return e;
        wait_unused(*changed);
        return 0;
    }
    void forget_source(const MixerUnit* source) {
        uint32_t n;
        {
            std::lock_guard lock(mtx_);
            n = static_cast<uint32_t>(buses_.size());
        }
        for (uint32_t i = 0; i < n; ++i) {
            Bus* changed = nullptr;
            {
                std::lock_guard lock(mtx_);
                if (buses_[i]->set.source != source) continue;
                buses_[i]->set.source = nullptr;
                ++buses_[i]->set.serial;
                changed = buses_[i].get();
            }
            wait_unused(*changed);
        }
    }
    int32_t set_parameter(uint32_t id, uint32_t scope, uint32_t elem, float v) {
        if (!std::isfinite(v)) return kAUInvalidPropertyValueError;
        if (scope != kAUScopeInput) {  // the whole mix: its gain or volume only
            if (id != (kind_ == Kind::Spatial ? 3U : 0U)) return kAUInvalidParameterError;
            out_gain_.store(kind_ == Kind::Spatial ? from_db(v) : std::max(0.0f, v), std::memory_order_relaxed);
            return 0;
        }
        int32_t bad = 0;
        const int32_t e = with_bus(elem, [&](Bus& b) {
            if (float* p = parameter(b.set, id)) *p = v;
            else bad = kAUInvalidParameterError;
        });
        return e != 0 ? e : bad;
    }
    int32_t get_parameter(uint32_t id, uint32_t scope, uint32_t elem, float& out) {
        if (scope != kAUScopeInput) return kAUInvalidParameterError;
        int32_t bad = 0;
        const int32_t e = with_bus(elem, [&](Bus& b) {
            if (const float* p = parameter(b.set, id)) out = *p;
            else bad = kAUInvalidParameterError;
        });
        return e != 0 ? e : bad;
    }
    void add_notify(const CallbackStruct& s) {
        std::lock_guard lock(mtx_);
        notifies_.push_back(s);
    }
    void remove_notify(const CallbackStruct& s) {
        std::lock_guard lock(mtx_);
        std::erase_if(notifies_, [&](const CallbackStruct& n) { return n.proc == s.proc && n.refcon == s.refcon; });
    }

    // --- The audio thread ---
    // Writes `frames` frames of the mix, left and right.
    void render(float* left, float* right, uint32_t frames, uint64_t host_time) { render(left, right, frames, host_time, 0); }

    struct Stats {
        uint32_t playing = 0;  // buses with a sound in the last slice
        uint64_t errors = 0;   // callbacks that answered with one
        int32_t last_error = 0;
    };
    Stats stats() const { return {playing_.load(), errors_.load(), last_error_.load()}; }

    // Once nothing renders it any more.
    void release() {
        std::lock_guard lock(mtx_);
        for (auto& b : buses_) {
            b->set = {};
            b->rs.release();
        }
        notifies_.clear();
    }

    // Not of this class: the caller answers it.
    static constexpr int32_t kNotHandled = 0x7fffffff;
    static constexpr int32_t kFormatError = -10868;  // kAudioUnitErr_FormatNotSupported

private:
    struct Settings {
        AURenderCallback proc = nullptr;
        void* refcon = nullptr;
        MixerUnit* source = nullptr;
        uint64_t serial = 0;  // another one: a new sound on the bus
        StreamDesc format = default_stream_desc();
        // The 3D mixer's
        float azimuth = 0.0f;    // degrees, to the right
        float elevation = 0.0f;  // degrees
        float distance = 1.0f;
        float gain_db = 0.0f;
        float rate = 1.0f;
        // Up to the reference distance as loud as it is, then falling as 1 / distance down to -100 dB.
        MixerDistanceParams reach{1.0f, 100000.0f, 100.0f};
        // The others'
        float volume = 1.0f;
        float pan = 0.0f;  // -1..1
        float enable = 1.0f;
    };
    struct Bus {
        Settings set;                      // under mtx_
        std::atomic<bool> rendering{false};  // its callback runs; set under mtx_
        // The audio thread's own
        Resampler rs;
        uint64_t seen = ~uint64_t{0};
        float gain_l = 0.0f, gain_r = 0.0f;
        double sample_time = 0.0;
        // Since the sound was put on it, for the report
        std::atomic<uint64_t> frames{0}, calls{0}, silent{0};
        std::atomic<uint32_t> errors{0};
        std::atomic<float> peak{0.0f};
    };

    void set_bus_count(uint32_t n) {
        std::lock_guard lock(mtx_);
        // Buses are never freed while the unit lives: the audio thread may be in one.
        while (buses_.size() < n) buses_.push_back(std::make_unique<Bus>());
        for (size_t i = n; i < buses_.size(); ++i) {
            const uint64_t serial = buses_[i]->set.serial + 1;
            buses_[i]->set = {};
            buses_[i]->set.serial = serial;
        }
        count_ = n;
    }
    template <typename F>
    int32_t with_bus(uint32_t elem, F&& f) {
        std::lock_guard lock(mtx_);
        if (elem >= count_) return kAUInvalidElementError;
        f(*buses_[elem]);
        return 0;
    }
    // The game frees what the old callback reads once the call is back. From a callback itself there is nothing to wait for.
    void wait_unused(const Bus& b) const {
        if (render_thread_.load() == std::this_thread::get_id()) return;
        for (int i = 0; i < 200 && b.rendering.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    float* parameter(Settings& s, uint32_t id) const {
        switch (kind_) {
            case Kind::Spatial:
                switch (id) {
                    case 0: return &s.azimuth;
                    case 1: return &s.elevation;
                    case 2: return &s.distance;
                    case 3: return &s.gain_db;
                    case 4: return &s.rate;
                    default: return nullptr;
                }
            case Kind::MultiChannel:
                switch (id) {
                    case 0: return &s.volume;
                    case 1: return &s.enable;
                    case 2: return &s.pan;
                    default: return nullptr;
                }
            case Kind::Stereo:
                switch (id) {
                    case 0: return &s.volume;
                    case 1: return &s.pan;
                    default: return nullptr;
                }
        }
        return nullptr;
    }
    static float from_db(float db) { return db <= -120.0f ? 0.0f : std::pow(10.0f, std::min(db, 20.0f) / 20.0f); }

    static float distance_db(const MixerDistanceParams& p, float d) {
        if (!(d > p.mReferenceDistance)) return 0.0f;
        if (d >= p.mMaxDistance || !(p.mMaxDistance > p.mReferenceDistance)) return -p.mMaxAttenuation;
        const float ref = std::max(p.mReferenceDistance, 1e-6f);
        return -p.mMaxAttenuation * std::log(d / ref) / std::log(p.mMaxDistance / ref);
    }
    void gains(const Settings& s, float& l, float& r) const {
        float gain, side;  // side: -1 left .. 1 right
        if (kind_ == Kind::Spatial) {
            constexpr float kRad = 3.14159265f / 180.0f;
            gain = from_db(s.gain_db + distance_db(s.reach, s.distance));
            side = std::sin(s.azimuth * kRad) * std::cos(s.elevation * kRad);
        } else {
            gain = s.enable != 0.0f ? std::max(0.0f, s.volume) : 0.0f;
            side = kind_ == Kind::Stereo ? s.pan * 2.0f - 1.0f : s.pan;  // the stereo mixer's pan is 0..1
        }
        side = std::clamp(side, -1.0f, 1.0f);
        // Both ears hear a sound in the middle at its own level; towards a side the other ear loses it.
        l = gain * std::min(1.0f, std::sqrt(1.0f - side));
        r = gain * std::min(1.0f, std::sqrt(1.0f + side));
    }

    void render(float* left, float* right, uint32_t frames, uint64_t host_time, int depth) {
        std::memset(left, 0, frames * sizeof(float));
        std::memset(right, 0, frames * sizeof(float));
        if (depth > 8) return;  // mixers feeding each other in a circle
        render_thread_.store(std::this_thread::get_id());
        for (uint32_t done = 0; done < frames;) {
            const uint32_t n = std::min(frames - done, kSlice);
            slice(left + done, right + done, n, host_time, depth);
            done += n;
        }
        render_thread_.store(std::thread::id{});
    }
    void slice(float* left, float* right, uint32_t n, uint64_t host_time, int depth) {
        AudioTimeStamp ts{};
        ts.mSampleTime = sample_time_;
        ts.mHostTime = host_time;
        ts.mRateScalar = 1.0;
        ts.mFlags = 0x7;  // SampleTimeValid | HostTimeValid | RateScalarValid
        notify(kRenderFlagPreRender, ts, left, right, n);
        uint32_t playing = 0;
        for (uint32_t i = 0;; ++i) {
            Bus* b;
            Settings s;
            {
                std::lock_guard lock(mtx_);
                if (i >= count_) break;
                b = buses_[i].get();
                if (!b->set.proc && !b->set.source) continue;
                s = b->set;
                b->rendering.store(true);
            }
            mix_bus(*b, s, i, left, right, n, ts, depth);
            b->rendering.store(false);
            ++playing;
        }
        const float g = out_gain_.load(std::memory_order_relaxed);
        if (g != 1.0f) {
            for (uint32_t f = 0; f < n; ++f) {
                left[f] *= g;
                right[f] *= g;
            }
        }
        playing_.store(playing, std::memory_order_relaxed);
        notify(kRenderFlagPostRender, ts, left, right, n);
        sample_time_ += n;
    }
    void notify(uint32_t when, const AudioTimeStamp& ts, float* left, float* right, uint32_t n) {
        std::array<CallbackStruct, 8> list;
        size_t count;
        {
            std::lock_guard lock(mtx_);
            count = std::min(notifies_.size(), list.size());
            std::copy_n(notifies_.begin(), count, list.begin());
        }
        for (size_t i = 0; i < count; ++i) {
            struct {
                uint32_t n;
                AudioBuffer b[2];
            } abl{2, {{1, n * 4, left}, {1, n * 4, right}}};
            uint32_t flags = when;
            list[i].proc(list[i].refcon, &flags, &ts, 0, n, reinterpret_cast<AudioBufferList*>(&abl));
        }
    }
    void mix_bus(Bus& b, const Settings& s, uint32_t index, float* left, float* right, uint32_t n, const AudioTimeStamp& ts,
                 int depth) {
        const uint32_t ch = s.source ? 2U : std::clamp<uint32_t>(s.format.mChannelsPerFrame, 1, kMaxRenderChannels);
        float gl, gr;
        gains(s, gl, gr);
        if (b.seen != s.serial) {
            b.seen = s.serial;
            b.rs.init(std::min<uint32_t>(ch, 2));
            b.gain_l = gl;
            b.gain_r = gr;
            b.sample_time = 0.0;
        }
        const double rate = kind_ == Kind::Spatial ? std::clamp<double>(s.rate, 0.01, 8.0) : 1.0;
        const double in_rate = s.source ? s.source->out_rate() : s.format.mSampleRate;
        const double step = std::clamp(in_rate / out_rate() * rate, 1.0 / 256.0, 64.0);
        for (uint32_t need; (need = b.rs.frames_needed(n, step)) > 0;) pull(b, s, index, ch, std::min(need, kMaxFramesPerSlice), ts, depth);

        float plane[2][kSlice];
        float* const planes[2] = {plane[0], plane[1]};
        b.rs.pull(planes, n, step);
        const float* in_r = b.rs.channels() > 1 ? plane[1] : plane[0];
        // A change of place or gain goes over the slice: a jump would be heard as a click.
        const float dl = (gl - b.gain_l) / static_cast<float>(n), dr = (gr - b.gain_r) / static_cast<float>(n);
        for (uint32_t f = 0; f < n; ++f) {
            left[f] += plane[0][f] * (b.gain_l + dl * static_cast<float>(f + 1));
            right[f] += in_r[f] * (b.gain_r + dr * static_cast<float>(f + 1));
        }
        b.gain_l = gl;
        b.gain_r = gr;
    }
    // Asks the bus's callback for `frames` frames and gives them to its resampler.
    void pull(Bus& b, const Settings& s, uint32_t index, uint32_t ch, uint32_t frames, const AudioTimeStamp& ts, int depth) {
        float* l = b.rs.space(0, frames);
        float* r = b.rs.channels() > 1 ? b.rs.space(1, frames) : nullptr;
        if (s.source) {
            s.source->render(l, r, frames, ts.mHostTime, depth + 1);
            b.rs.commit(frames);
            return;
        }
        const StreamDesc& fmt = s.format;
        const bool planar = (fmt.mFormatFlags & kFmtFlagNonInterleaved) != 0;
        const uint32_t stride = pcm_sample_bytes(fmt);
        const uint32_t plane_bytes = frames * stride;
        uint8_t* const mem = scratch_.get();
        std::memset(mem, 0, static_cast<size_t>(plane_bytes) * ch);
        alignas(16) uint8_t storage[8 + sizeof(AudioBuffer) * kMaxRenderChannels]{};
        auto* abl = reinterpret_cast<AudioBufferList*>(storage);
        auto* buffers = reinterpret_cast<AudioBuffer*>(storage + 8);
        abl->mNumberBuffers = planar ? ch : 1;
        for (uint32_t c = 0; c < abl->mNumberBuffers; ++c) {
            buffers[c] = {planar ? 1 : ch, planar ? plane_bytes : plane_bytes * ch, mem + static_cast<size_t>(c) * plane_bytes};
        }
        AudioTimeStamp t = ts;
        t.mSampleTime = b.sample_time;
        b.sample_time += frames;
        uint32_t flags = 0;
        const int32_t err = s.proc(s.refcon, &flags, &t, index, frames, abl);
        if (err != 0) {
            errors_.fetch_add(1, std::memory_order_relaxed);
            last_error_.store(err, std::memory_order_relaxed);
            b.errors.fetch_add(1, std::memory_order_relaxed);
        }
        const bool silent = err != 0 || (flags & kRenderFlagOutputIsSilence) != 0;
        b.frames.fetch_add(frames, std::memory_order_relaxed);
        b.calls.fetch_add(1, std::memory_order_relaxed);
        if (silent) b.silent.fetch_add(1, std::memory_order_relaxed);
        const auto read = [&](float* out, uint32_t c) {
            const auto* p = static_cast<const uint8_t*>(buffers[planar ? c : 0].mData);  // the callback may have put its own
            if (silent || !p) {
                std::memset(out, 0, frames * sizeof(float));
                return;
            }
            const size_t frame_bytes = planar ? stride : static_cast<size_t>(stride) * ch;
            if (!planar) p += static_cast<size_t>(c) * stride;
            read_pcm_samples(fmt, p, frame_bytes, frames, out);
        };
        read(l, 0);
        if (r) read(r, 1);
        if (!silent) {
            float peak = b.peak.load(std::memory_order_relaxed);
            for (uint32_t f = 0; f < frames; ++f) peak = std::max(peak, std::fabs(l[f]));
            b.peak.store(peak, std::memory_order_relaxed);
        }
        b.rs.commit(frames);
    }

    const Kind kind_;
    // Held for a few reads or writes only, never while a callback runs: a callback sets parameters of its own unit.
    mutable PiMutex mtx_;
    std::vector<std::unique_ptr<Bus>> buses_;
    uint32_t count_ = 0;
    std::vector<CallbackStruct> notifies_;
    std::atomic<double> out_rate_{48000.0};
    std::atomic<float> out_gain_{1.0f};
    std::atomic<std::thread::id> render_thread_{};
    std::atomic<uint32_t> playing_{0};
    std::atomic<uint64_t> errors_{0};
    std::atomic<int32_t> last_error_{0};
    double sample_time_ = 0.0;  // the audio thread's
    std::unique_ptr<uint8_t[]> scratch_;
    void (*report_)(const BusReport&) = nullptr;  // set before the unit plays
};

}  // namespace machlator::audio
