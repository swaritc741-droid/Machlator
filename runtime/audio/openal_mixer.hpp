#pragma once

// The sounds of a program that plays them through macOS' own OpenAL.framework: its buffers, sources and listener, and how
// they become one stereo sound (OpenAL 1.1's specification). The functions of the library itself are in openal.cpp. No
// lock in here: the caller holds one around every call.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <vector>

namespace machlator::audio::openal {

constexpr int32_t kInitial = 0x1011, kPlaying = 0x1012, kPaused = 0x1013, kStopped = 0x1014;
constexpr int32_t kUndetermined = 0x1030, kStatic = 0x1028, kStreaming = 0x1029;
constexpr int32_t kInvalidName = 0xA001, kInvalidEnum = 0xA002, kInvalidValue = 0xA003, kInvalidOperation = 0xA004;

struct Vec {
    float x = 0, y = 0, z = 0;
};
inline Vec operator-(Vec a, Vec b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline float dot(Vec a, Vec b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline float length(Vec a) { return std::sqrt(dot(a, a)); }
inline Vec cross(Vec a, Vec b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }

struct Buffer {
    int32_t channels = 1, bits = 16, rate = 44100;
    std::vector<float> samples;  // one frame after another
    int64_t frames() const { return static_cast<int64_t>(samples.size()) / channels; }
    int32_t bytes() const { return static_cast<int32_t>(static_cast<int64_t>(samples.size()) * (bits / 8)); }
};
using BufferRef = std::shared_ptr<Buffer>;

// False: not one of OpenAL's formats.
inline bool make_buffer(Buffer& b, int32_t format, const void* data, int32_t bytes, int32_t rate) {
    switch (format) {
        case 0x1100: b.channels = 1, b.bits = 8; break;
        case 0x1101: b.channels = 1, b.bits = 16; break;
        case 0x1102: b.channels = 2, b.bits = 8; break;
        case 0x1103: b.channels = 2, b.bits = 16; break;
        case 0x10010: b.channels = 1, b.bits = 32; break;
        case 0x10011: b.channels = 2, b.bits = 32; break;
        default: return false;
    }
    b.rate = rate;
    const size_t frames = static_cast<size_t>(std::max(bytes, 0)) / static_cast<size_t>(b.channels * b.bits / 8);
    const size_t n = data ? frames * static_cast<size_t>(b.channels) : 0;
    b.samples.assign(data ? n : frames * static_cast<size_t>(b.channels), 0.0f);
    const auto* const p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < n; ++i) {
        if (b.bits == 8) {
            b.samples[i] = (static_cast<float>(p[i]) - 128.0f) / 128.0f;
        } else if (b.bits == 16) {
            int16_t v;
            std::memcpy(&v, p + i * 2, 2);
            b.samples[i] = static_cast<float>(v) / 32768.0f;
        } else {
            std::memcpy(&b.samples[i], p + i * 4, 4);
        }
    }
    return true;
}

struct Source {
    const void* context = nullptr;
    int32_t state = kInitial, type = kUndetermined;
    bool looping = false, relative = false;
    float pitch = 1, gain = 1, min_gain = 0, max_gain = 1;
    float reference = 1, rolloff = 1, max_distance = 3.402823466e38f;
    float cone_inner = 360, cone_outer = 360, cone_outer_gain = 0;
    Vec position, velocity, direction;
    struct Queued {
        uint32_t name = 0;  // 0: the empty buffer
        BufferRef buffer;
    };
    std::vector<Queued> queue;
    size_t at = 0;          // the queued buffer that plays; those in front of it are processed
    int64_t frame = 0;      // the next frame of it to be read
    // Resampling: four frames around the place that plays, and how far it is between the middle two.
    std::array<std::array<float, 2>, 4> window{};
    double between = 0;
    int32_t tail = 0;       // frames of silence read since the last sound ended
    float left = 0, right = 0;  // the volume of each side when the last piece ended
    bool fresh = true;      // nothing of it was heard yet: it starts at its volume, without a slope

    void rewind() {
        at = 0;
        frame = 0;
        window = {};
        between = 0;
        tail = 0;
        fresh = true;
        while (at < queue.size() && length_of(at) == 0) ++at;
    }
    int64_t length_of(size_t i) const { return queue[i].buffer ? queue[i].buffer->frames() : 0; }
    int32_t processed() const {
        if (state == kStopped) return static_cast<int32_t>(queue.size());
        if (state == kInitial || looping) return 0;
        return static_cast<int32_t>(std::min(at, queue.size()));
    }
    const Buffer* playing() const { return at < queue.size() ? queue[at].buffer.get() : nullptr; }

    // The next frame, both sides; silence past the end.
    std::array<float, 2> read() {
        if (at >= queue.size()) {
            ++tail;
            return {};
        }
        tail = 0;
        const Buffer& b = *queue[at].buffer;
        const float* const s = b.samples.data() + frame * b.channels;
        const std::array<float, 2> v{s[0], b.channels == 2 ? s[1] : s[0]};
        if (++frame >= b.frames()) {
            frame = 0;
            bool any = false;
            do {
                if (++at >= queue.size() && looping && !any) {
                    at = 0;
                    any = true;  // once around: a queue of empty buffers must not hang
                }
            } while (at < queue.size() && length_of(at) == 0);
        }
        return v;
    }
    // Where in the whole queue, in frames of the buffer that plays.
    int64_t frame_in_queue() const {
        if (state != kPlaying && state != kPaused) return 0;
        int64_t n = frame;
        for (size_t i = 0; i < at && i < queue.size(); ++i) n += length_of(i);
        return n;
    }
    // False: past the end.
    bool seek(int64_t to) {
        int64_t n = to;
        for (size_t i = 0; i < queue.size(); ++i) {
            if (n < length_of(i)) {
                rewind();
                at = i;
                frame = n;
                return true;
            }
            n -= length_of(i);
        }
        return false;
    }
};

struct Listener {
    float gain = 1;
    Vec position, velocity, at{0, 0, -1}, up{0, 1, 0};
};

struct World {
    std::map<uint32_t, BufferRef> buffers;
    std::map<uint32_t, Source> sources;
    uint32_t next_name = 1;
    Listener listener;
    int32_t distance_model = 0xD002;  // inverse, clamped
    float doppler = 1, doppler_velocity = 1, speed_of_sound = 343.3f;
};

inline float distance_gain(const World& w, const Source& s, float d) {
    const float ref = s.reference, roll = s.rolloff, most = s.max_distance;
    const int32_t m = w.distance_model;
    if (m == 0xD002 || m == 0xD004 || m == 0xD006) {
        if (most < ref) return 1.0f;
        d = std::clamp(d, ref, most);
    }
    switch (m) {
        case 0xD001:
        case 0xD002: {
            const float under = ref + roll * (d - ref);
            return ref > 0 && under > 0 ? ref / under : 1.0f;
        }
        case 0xD003:
        case 0xD004: return most > ref ? std::clamp(1.0f - roll * (std::min(d, most) - ref) / (most - ref), 0.0f, 1.0f) : 1.0f;
        case 0xD005:
        case 0xD006: return ref > 0 && d > 0 ? std::pow(d / ref, -roll) : 1.0f;
        default: return 1.0f;
    }
}

struct Heard {
    float left = 0, right = 0, pitch = 1;
};
inline Heard hear(const World& w, const Source& s, int32_t channels) {
    Heard h;
    h.pitch = s.pitch;
    const float loud = w.listener.gain;
    if (channels != 1) {  // a stereo sound has no place
        h.left = h.right = std::clamp(s.gain, s.min_gain, s.max_gain) * loud;
        return h;
    }
    const Vec to = s.relative ? s.position : s.position - w.listener.position;
    const float d = length(to);
    float g = s.gain * distance_gain(w, s, d);
    if (d > 0 && s.cone_inner < 360 && length(s.direction) > 0) {
        const float c = std::clamp(-dot(to, s.direction) / (d * length(s.direction)), -1.0f, 1.0f);
        const float angle = std::acos(c) * 2.0f * 57.29577951f;
        if (angle >= s.cone_outer) {
            g *= s.cone_outer_gain;
        } else if (angle > s.cone_inner) {
            g *= 1.0f + (s.cone_outer_gain - 1.0f) * (angle - s.cone_inner) / (s.cone_outer - s.cone_inner);
        }
    }
    g = std::clamp(g, s.min_gain, s.max_gain) * loud;
    float side = 0;  // -1 = left, 1 = right
    if (d > 0) {
        Vec right{1, 0, 0};
        if (!s.relative) right = cross(w.listener.at, w.listener.up);
        if (const float n = length(right); n > 0) side = std::clamp(dot(to, right) / (n * d), -1.0f, 1.0f);
    }
    // Straight ahead both sides are full; to one side the other fades out.
    const float turn = (side + 1.0f) * 0.78539816f;
    h.left = g * std::min(1.0f, std::cos(turn) * 1.41421356f);
    h.right = g * std::min(1.0f, std::sin(turn) * 1.41421356f);
    if (w.doppler > 0 && d > 0) {
        const float speed = w.speed_of_sound * w.doppler_velocity;
        const Vec sl{-to.x, -to.y, -to.z};
        const float vl = s.relative ? 0.0f : dot(sl, w.listener.velocity) / d, vs = dot(sl, s.velocity) / d;
        const float top = speed - w.doppler * std::min(vl, speed / w.doppler), under = speed - w.doppler * std::min(vs, speed / w.doppler);
        if (top > 0 && under > speed * 0.01f) h.pitch *= top / under;
    }
    return h;
}

// Adds what is heard of all sources to `out` (left, right, left, ...). True: something plays.
inline bool mix(World& w, float* out, uint32_t frames, double rate) {
    bool any = false;
    for (auto& [name, s] : w.sources) {
        if (s.state != kPlaying) continue;
        any = true;
        const Buffer* b = s.playing();
        const Heard h = hear(w, s, b ? b->channels : 1);
        // The queue ran out: what is left of the last frames goes past, then it has stopped.
        const double step_of_buffer = b ? std::clamp(static_cast<double>(b->rate) * h.pitch / rate, 0.0, 64.0) : 1.0;
        if (s.fresh) {
            s.left = h.left;
            s.right = h.right;
            s.between = 0;
            s.window[0] = {};
            for (size_t i = 1; i < 4; ++i) s.window[i] = s.read();
            s.fresh = false;
        }
        const float dl = (h.left - s.left) / static_cast<float>(frames), dr = (h.right - s.right) / static_cast<float>(frames);
        for (uint32_t i = 0; i < frames; ++i) {
            const auto t = static_cast<float>(s.between);
            std::array<float, 2> v;
            for (size_t c = 0; c < 2; ++c) {  // a curve through the four frames (Catmull-Rom)
                const float p0 = s.window[0][c], p1 = s.window[1][c], p2 = s.window[2][c], p3 = s.window[3][c];
                v[c] = p1 + 0.5f * t * (p2 - p0 + t * (2 * p0 - 5 * p1 + 4 * p2 - p3 + t * (3 * (p1 - p2) + p3 - p0)));
            }
            s.left += dl;
            s.right += dr;
            out[i * 2] += v[0] * s.left;
            out[i * 2 + 1] += v[1] * s.right;
            s.between += step_of_buffer;
            while (s.between >= 1.0) {
                s.between -= 1.0;
                s.window[0] = s.window[1];
                s.window[1] = s.window[2];
                s.window[2] = s.window[3];
                s.window[3] = s.read();
            }
            if (s.tail >= 3) break;  // the last frame of sound has gone past
        }
        s.left = h.left;
        s.right = h.right;
        if (s.tail >= 3) s.state = kStopped;
    }
    return any;
}

}  // namespace machlator::audio::openal
