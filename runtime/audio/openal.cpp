// macOS' own OpenAL.framework (OpenAL 1.1) for programs that play their sound through it: the functions, over the sounds of
// openal_mixer.hpp and an output of audio_shim.cpp. One device, no recording, no effects.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../core/logger.hpp"
#include "../loader/symbol_resolver.hpp"
#include "audio_shim.hpp"
#include "openal_mixer.hpp"
#include "pi_mutex.hpp"
#include "../x86/guest.hpp"

namespace machlator::audio {
namespace {

using namespace openal;
constexpr const char* kTag = "MLR_AL";
constexpr uint32_t kRate = 48000;

struct Device {
    uint32_t magic = 0x414C4456;
};
struct Context {
    Device* device = nullptr;
    bool suspended = false;
};

PiMutex g_mtx;  // everything below; also held by the output's thread while it mixes
World g_world;
Device g_device;
std::vector<Context*> g_contexts;
Context* g_current = nullptr;
int32_t g_al_error = 0, g_alc_error = 0;
void* g_output = nullptr;

using Lock = std::lock_guard<PiMutex>;

void fail(int32_t e) {
    if (g_al_error == 0) g_al_error = e;
}
Source* source_of(uint32_t name) {
    const auto it = g_world.sources.find(name);
    if (it != g_world.sources.end()) return &it->second;
    fail(kInvalidName);
    return nullptr;
}

void render(void*, float* out, uint32_t frames) {
    const Lock lock(g_mtx);
    mix(g_world, out, frames, kRate);
}
void output_wanted() {  // no lock held: opening it waits for its thread
    static std::once_flag s_once;
    std::call_once(s_once, [] {
        g_output = host_output_open(kRate, &render, nullptr);
        MLR_LOGI(kTag, "OpenAL: the program plays through macOS' OpenAL, output at %u Hz", kRate);
    });
}

// ---- alc: the device and its contexts
void* alc_open_device(const char*) { return &g_device; }
int8_t alc_close_device(void* d) { return d == &g_device ? 1 : 0; }
void* alc_create_context(void* d, const int32_t*) {
    const Lock lock(g_mtx);
    if (d != &g_device) {
        g_alc_error = 0xA001;
        return nullptr;
    }
    auto* const c = new Context{&g_device};
    g_contexts.push_back(c);
    return c;
}
bool known_locked(const void* c) { return std::find(g_contexts.begin(), g_contexts.end(), c) != g_contexts.end(); }
int8_t alc_make_current(void* c) {
    const Lock lock(g_mtx);
    if (c && !known_locked(c)) {
        g_alc_error = 0xA002;
        return 0;
    }
    g_current = static_cast<Context*>(c);
    return 1;
}
void alc_destroy_context(void* c) {
    const Lock lock(g_mtx);
    if (!known_locked(c)) {
        g_alc_error = 0xA002;
        return;
    }
    std::erase_if(g_world.sources, [&](const auto& s) { return s.second.context == c; });
    std::erase(g_contexts, static_cast<Context*>(c));
    if (g_current == c) g_current = nullptr;
    delete static_cast<Context*>(c);
}
void* alc_get_current() {
    const Lock lock(g_mtx);
    return g_current;
}
void* alc_device_of(void* c) {
    const Lock lock(g_mtx);
    return known_locked(c) ? static_cast<Context*>(c)->device : nullptr;
}
int32_t alc_get_error(void*) {
    const Lock lock(g_mtx);
    return std::exchange(g_alc_error, 0);
}
bool has_word(std::string_view words, const char* word) {
    if (!word || !*word) return false;
    const std::string_view w(word);
    for (size_t at = words.find(w); at != std::string_view::npos; at = words.find(w, at + 1)) {
        const size_t end = at + w.size();
        if ((at == 0 || words[at - 1] == ' ') && (end == words.size() || words[end] == ' ')) return true;
    }
    return false;
}
constexpr const char* kAlcExtensions = "ALC_ENUMERATION_EXT ALC_ENUMERATE_ALL_EXT ALC_EXT_MAC_OSX ALC_EXT_STATIC_BUFFER";
constexpr const char* kAlExtensions = "AL_EXT_OFFSET AL_EXT_LINEAR_DISTANCE AL_EXT_EXPONENT_DISTANCE AL_EXT_float32 AL_EXT_STATIC_BUFFER";
int8_t alc_is_extension(void*, const char* name) { return has_word(kAlcExtensions, name) ? 1 : 0; }
const char* alc_get_string(void*, int32_t what) {
    switch (what) {
        case 0: return "No Error";
        case 0xA001: return "Invalid Device";
        case 0xA002: return "Invalid Context";
        case 0xA003: return "Invalid Enum";
        case 0xA004: return "Invalid Value";
        case 0xA005: return "Out of Memory";
        case 0x1004:                                // the default device
        case 0x1012: return "Built-in Output";      // of all
        case 0x1005:                                // the list of them, which ends with an empty name
        case 0x1013: return "Built-in Output\0";
        case 0x1006: return kAlcExtensions;
        case 0x310:
        case 0x311: return "\0";  // nothing to record with
        default: break;
    }
    const Lock lock(g_mtx);
    g_alc_error = 0xA003;
    return nullptr;
}
void alc_get_integers(void*, int32_t what, int32_t n, int32_t* out) {
    if (!out || n <= 0) return;
    static constexpr int32_t kAttributes[] = {0x1007, kRate, 0x1008, 94, 0x1009, 0, 0x1010, 240, 0x1011, 16, 0};
    switch (what) {
        case 0x1000: *out = 1; return;
        case 0x1001: *out = 1; return;
        case 0x1002: *out = static_cast<int32_t>(std::size(kAttributes)); return;
        case 0x1003:
            for (int32_t i = 0; i < n && i < static_cast<int32_t>(std::size(kAttributes)); ++i) out[i] = kAttributes[i];
            return;
        case 0x1007: *out = kRate; return;
        case 0x1008: *out = 94; return;
        case 0x1009: *out = 0; return;
        case 0x1010: *out = 240; return;
        case 0x1011: *out = 16; return;
        case 0x312: *out = 0; return;
        default: break;
    }
    const Lock lock(g_mtx);
    g_alc_error = 0xA003;
}

// ---- al: errors, names, state
int32_t al_get_error() {
    const Lock lock(g_mtx);
    return std::exchange(g_al_error, 0);
}
const char* al_get_string(int32_t what) {
    switch (what) {
        case 0: return "No Error";
        case kInvalidName: return "Invalid Name";
        case kInvalidEnum: return "Invalid Enum";
        case kInvalidValue: return "Invalid Value";
        case kInvalidOperation: return "Invalid Operation";
        case 0xA005: return "Out of Memory";
        case 0xB001: return "Apple Computer Inc.";
        case 0xB002: return "1.1";
        case 0xB003: return "Software";
        case 0xB004: return kAlExtensions;
        default: break;
    }
    const Lock lock(g_mtx);
    fail(kInvalidEnum);
    return nullptr;
}
int8_t al_is_extension(const char* name) { return has_word(kAlExtensions, name) ? 1 : 0; }
double get_state(int32_t what) {
    const Lock lock(g_mtx);
    switch (what) {
        case 0xC000: return g_world.doppler;
        case 0xC001: return g_world.doppler_velocity;
        case 0xC003: return g_world.speed_of_sound;
        case 0xD000: return g_world.distance_model;
        default: fail(kInvalidEnum); return 0;
    }
}
template <typename T>
T al_get(int32_t what) {
    return static_cast<T>(get_state(what));
}
template <typename T>
void al_get_v(int32_t what, T* out) {
    if (out) *out = static_cast<T>(get_state(what));
}
void al_distance_model(int32_t m) {
    const Lock lock(g_mtx);
    if (m != 0 && (m < 0xD001 || m > 0xD006)) return fail(kInvalidValue);
    g_world.distance_model = m;
}
template <float World::*Field>
void al_world(float v) {
    const Lock lock(g_mtx);
    if (!(v >= 0) || !std::isfinite(v)) return fail(kInvalidValue);
    g_world.*Field = v;
}

// ---- the listener
void listener_fv(int32_t what, const float* v) {
    const Lock lock(g_mtx);
    if (!v) return fail(kInvalidValue);
    Listener& l = g_world.listener;
    switch (what) {
        case 0x100A: l.gain = std::max(v[0], 0.0f); return;
        case 0x1004: l.position = {v[0], v[1], v[2]}; return;
        case 0x1006: l.velocity = {v[0], v[1], v[2]}; return;
        case 0x100F:
            l.at = {v[0], v[1], v[2]};
            l.up = {v[3], v[4], v[5]};
            return;
        default: return fail(kInvalidEnum);
    }
}
void listener_f(int32_t what, float v) {
    if (what == 0x100A) return listener_fv(what, &v);
    const Lock lock(g_mtx);
    fail(kInvalidEnum);
}
void listener_3f(int32_t what, float a, float b, float c) {
    const float v[3] = {a, b, c};
    if (what == 0x1004 || what == 0x1006) return listener_fv(what, v);
    const Lock lock(g_mtx);
    fail(kInvalidEnum);
}
void listener_3i(int32_t what, int32_t a, int32_t b, int32_t c) {
    listener_3f(what, static_cast<float>(a), static_cast<float>(b), static_cast<float>(c));
}
void listener_iv(int32_t what, const int32_t* v) {
    float f[6] = {};
    for (int i = 0; v && i < (what == 0x100F ? 6 : 3); ++i) f[i] = static_cast<float>(v[i]);
    listener_fv(what, v ? f : nullptr);
}
void get_listener_fv(int32_t what, float* out) {
    const Lock lock(g_mtx);
    if (!out) return fail(kInvalidValue);
    const Listener& l = g_world.listener;
    const auto put = [&](Vec v, int at) { out[at] = v.x, out[at + 1] = v.y, out[at + 2] = v.z; };
    switch (what) {
        case 0x100A: *out = l.gain; return;
        case 0x1004: return put(l.position, 0);
        case 0x1006: return put(l.velocity, 0);
        case 0x100F: put(l.at, 0); return put(l.up, 3);
        default: return fail(kInvalidEnum);
    }
}
void get_listener_f(int32_t what, float* out) {
    if (what == 0x100A) return get_listener_fv(what, out);
    const Lock lock(g_mtx);
    fail(kInvalidEnum);
}
void get_listener_3f(int32_t what, float* a, float* b, float* c) {
    float v[6] = {};
    if (what != 0x1004 && what != 0x1006) {
        const Lock lock(g_mtx);
        return fail(kInvalidEnum);
    }
    get_listener_fv(what, v);
    if (a && b && c) *a = v[0], *b = v[1], *c = v[2];
}

// ---- buffers
void gen_buffers(int32_t n, uint32_t* names) {
    const Lock lock(g_mtx);
    if (n < 0 || (n > 0 && !names)) return fail(kInvalidValue);
    for (int32_t i = 0; i < n; ++i) {
        names[i] = g_world.next_name++;
        g_world.buffers.emplace(names[i], std::make_shared<Buffer>());
    }
}
bool queued_locked(uint32_t name) {
    for (const auto& [n, s] : g_world.sources) {
        for (const Source::Queued& q : s.queue) {
            if (q.name == name) return true;
        }
    }
    return false;
}
void delete_buffers(int32_t n, const uint32_t* names) {
    const Lock lock(g_mtx);
    if (n < 0 || (n > 0 && !names)) return fail(kInvalidValue);
    for (int32_t i = 0; i < n; ++i) {
        if (names[i] == 0) continue;
        if (!g_world.buffers.count(names[i])) return fail(kInvalidName);
        if (queued_locked(names[i])) return fail(kInvalidOperation);
    }
    for (int32_t i = 0; i < n; ++i) g_world.buffers.erase(names[i]);
}
int8_t is_buffer(uint32_t name) {
    const Lock lock(g_mtx);
    return name == 0 || g_world.buffers.count(name) ? 1 : 0;
}
void buffer_data(uint32_t name, int32_t format, const void* data, int32_t bytes, int32_t rate) {
    auto fresh = std::make_shared<Buffer>();
    const bool good = bytes >= 0 && rate > 0;
    const bool known = !good || make_buffer(*fresh, format, data, bytes, rate);
    const Lock lock(g_mtx);
    const auto it = g_world.buffers.find(name);
    if (it == g_world.buffers.end()) return fail(kInvalidName);
    if (!good) return fail(kInvalidValue);
    if (!known) return fail(kInvalidEnum);
    if (queued_locked(name)) return fail(kInvalidOperation);
    it->second = std::move(fresh);
}
void get_buffer_i(uint32_t name, int32_t what, int32_t* out) {
    const Lock lock(g_mtx);
    const auto it = g_world.buffers.find(name);
    if (it == g_world.buffers.end()) return fail(kInvalidName);
    if (!out) return fail(kInvalidValue);
    const Buffer& b = *it->second;
    switch (what) {
        case 0x2001: *out = b.rate; return;
        case 0x2002: *out = b.bits; return;
        case 0x2003: *out = b.channels; return;
        case 0x2004: *out = b.bytes(); return;
        default: return fail(kInvalidEnum);
    }
}
void get_buffer_f(uint32_t name, int32_t what, float* out) {
    int32_t v = 0;
    get_buffer_i(name, what, &v);
    if (out) *out = static_cast<float>(v);
}
void bad_buffer_property() {
    const Lock lock(g_mtx);
    fail(kInvalidEnum);
}

// ---- sources
void gen_sources(int32_t n, uint32_t* names) {
    const Lock lock(g_mtx);
    if (n < 0 || (n > 0 && !names)) return fail(kInvalidValue);
    for (int32_t i = 0; i < n; ++i) {
        names[i] = g_world.next_name++;
        g_world.sources[names[i]].context = g_current;
    }
}
void delete_sources(int32_t n, const uint32_t* names) {
    const Lock lock(g_mtx);
    if (n < 0 || (n > 0 && !names)) return fail(kInvalidValue);
    for (int32_t i = 0; i < n; ++i) {
        if (!g_world.sources.count(names[i])) return fail(kInvalidName);
    }
    for (int32_t i = 0; i < n; ++i) g_world.sources.erase(names[i]);
}
int8_t is_source(uint32_t name) {
    const Lock lock(g_mtx);
    return g_world.sources.count(name) ? 1 : 0;
}
void set_buffer_locked(Source& s, uint32_t name) {
    if (s.state == kPlaying || s.state == kPaused) return fail(kInvalidOperation);
    s.queue.clear();
    s.type = kUndetermined;
    if (name != 0) {
        const auto it = g_world.buffers.find(name);
        if (it == g_world.buffers.end()) return fail(kInvalidValue);
        s.queue.push_back({name, it->second});
        s.type = kStatic;
    }
    s.rewind();
}
void seek_locked(Source& s, int32_t what, double v) {
    if (!(v >= 0)) return fail(kInvalidValue);
    const Buffer* const b = s.queue.empty() ? nullptr : s.queue.front().buffer.get();
    if (!b) return;
    double frame = v;
    if (what == 0x1024) frame = v * b->rate;
    if (what == 0x1026) frame = v / (b->channels * b->bits / 8);
    if (!s.seek(static_cast<int64_t>(frame))) fail(kInvalidValue);
}
void source_fv(uint32_t name, int32_t what, const float* v) {
    const Lock lock(g_mtx);
    Source* const s = source_of(name);
    if (!s) return;
    if (!v) return fail(kInvalidValue);
    const auto positive = [&](float& to) {
        if (!(v[0] >= 0)) return fail(kInvalidValue);
        to = v[0];
    };
    switch (what) {
        case 0x1003:
            if (!(v[0] > 0)) return fail(kInvalidValue);
            s->pitch = v[0];
            return;
        case 0x100A: return positive(s->gain);
        case 0x100D: return positive(s->min_gain);
        case 0x100E: return positive(s->max_gain);
        case 0x1020: return positive(s->reference);
        case 0x1021: return positive(s->rolloff);
        case 0x1022: return positive(s->cone_outer_gain);
        case 0x1023: return positive(s->max_distance);
        case 0x1001: return positive(s->cone_inner);
        case 0x1002: return positive(s->cone_outer);
        case 0x1004: s->position = {v[0], v[1], v[2]}; return;
        case 0x1005: s->direction = {v[0], v[1], v[2]}; return;
        case 0x1006: s->velocity = {v[0], v[1], v[2]}; return;
        case 0x1007: s->looping = v[0] != 0; return;
        case 0x202: s->relative = v[0] != 0; return;
        case 0x1024:
        case 0x1025:
        case 0x1026: return seek_locked(*s, what, v[0]);
        default: return fail(kInvalidEnum);
    }
}
bool of_three(int32_t what) { return what == 0x1004 || what == 0x1005 || what == 0x1006; }
void source_f(uint32_t name, int32_t what, float v) {
    if (!of_three(what)) return source_fv(name, what, &v);
    const Lock lock(g_mtx);
    fail(kInvalidEnum);
}
void source_3f(uint32_t name, int32_t what, float a, float b, float c) {
    const float v[3] = {a, b, c};
    if (of_three(what)) return source_fv(name, what, v);
    const Lock lock(g_mtx);
    fail(kInvalidEnum);
}
void source_i(uint32_t name, int32_t what, int32_t v) {
    if (what == 0x1009) {
        const Lock lock(g_mtx);
        if (Source* const s = source_of(name)) set_buffer_locked(*s, static_cast<uint32_t>(v));
        return;
    }
    source_f(name, what, static_cast<float>(v));
}
void source_3i(uint32_t name, int32_t what, int32_t a, int32_t b, int32_t c) {
    source_3f(name, what, static_cast<float>(a), static_cast<float>(b), static_cast<float>(c));
}
void source_iv(uint32_t name, int32_t what, const int32_t* v) {
    if (!v) return;
    if (of_three(what)) return source_3i(name, what, v[0], v[1], v[2]);
    source_i(name, what, v[0]);
}
// The value of a property, or how many there are of it (0: not one).
int get_source_locked(const Source& s, int32_t what, double* v) {
    const auto put = [&](Vec p) {
        v[0] = p.x, v[1] = p.y, v[2] = p.z;
        return 3;
    };
    const Buffer* const b = s.playing();
    switch (what) {
        case 0x1003: v[0] = s.pitch; return 1;
        case 0x100A: v[0] = s.gain; return 1;
        case 0x100D: v[0] = s.min_gain; return 1;
        case 0x100E: v[0] = s.max_gain; return 1;
        case 0x1020: v[0] = s.reference; return 1;
        case 0x1021: v[0] = s.rolloff; return 1;
        case 0x1022: v[0] = s.cone_outer_gain; return 1;
        case 0x1023: v[0] = s.max_distance; return 1;
        case 0x1001: v[0] = s.cone_inner; return 1;
        case 0x1002: v[0] = s.cone_outer; return 1;
        case 0x1004: return put(s.position);
        case 0x1005: return put(s.direction);
        case 0x1006: return put(s.velocity);
        case 0x1007: v[0] = s.looping; return 1;
        case 0x202: v[0] = s.relative; return 1;
        case 0x1009: v[0] = b ? s.queue[s.at].name : (s.queue.empty() ? 0 : s.queue.front().name); return 1;
        case 0x1010: v[0] = s.state; return 1;
        case 0x1015: v[0] = static_cast<double>(s.queue.size()); return 1;
        case 0x1016: v[0] = s.processed(); return 1;
        case 0x1027: v[0] = s.type; return 1;
        case 0x1024: v[0] = b ? static_cast<double>(s.frame_in_queue()) / b->rate : 0; return 1;
        case 0x1025: v[0] = static_cast<double>(s.frame_in_queue()); return 1;
        case 0x1026: v[0] = b ? static_cast<double>(s.frame_in_queue()) * b->channels * (b->bits / 8) : 0; return 1;
        default: return 0;
    }
}
template <typename T>
void get_source_v(uint32_t name, int32_t what, T* out) {
    const Lock lock(g_mtx);
    const Source* const s = source_of(name);
    if (!s) return;
    double v[3] = {};
    const int n = get_source_locked(*s, what, v);
    if (n == 0) return fail(kInvalidEnum);
    if (!out) return fail(kInvalidValue);
    for (int i = 0; i < n; ++i) out[i] = static_cast<T>(v[i]);
}
template <typename T>
void get_source_1(uint32_t name, int32_t what, T* out) {
    if (!of_three(what)) return get_source_v(name, what, out);
    const Lock lock(g_mtx);
    fail(kInvalidEnum);
}
template <typename T>
void get_source_3(uint32_t name, int32_t what, T* a, T* b, T* c) {
    T v[3] = {};
    if (!of_three(what)) {
        const Lock lock(g_mtx);
        return fail(kInvalidEnum);
    }
    get_source_v(name, what, v);
    if (a && b && c) *a = v[0], *b = v[1], *c = v[2];
}

enum class Do { kPlay, kPause, kStop, kRewind };
template <Do kWhat>
void sources_do(int32_t n, const uint32_t* names) {
    if (kWhat == Do::kPlay) output_wanted();
    const Lock lock(g_mtx);
    if (n < 0 || (n > 0 && !names)) return fail(kInvalidValue);
    for (int32_t i = 0; i < n; ++i) {
        if (!g_world.sources.count(names[i])) return fail(kInvalidName);
    }
    for (int32_t i = 0; i < n; ++i) {
        Source& s = g_world.sources[names[i]];
        switch (kWhat) {
            case Do::kPlay:
                if (s.state != kPaused) {
                    // From the beginning, but a place given before the start counts.
                    const bool placed = s.state == kInitial && (s.at != 0 || s.frame != 0);
                    if (!placed) s.rewind();
                }
                s.state = s.at < s.queue.size() ? kPlaying : kStopped;
                break;
            case Do::kPause:
                if (s.state == kPlaying) s.state = kPaused;
                break;
            case Do::kStop:
                if (s.state != kInitial) s.state = kStopped;
                break;
            case Do::kRewind:
                s.state = kInitial;
                s.rewind();
                break;
        }
    }
}
template <Do kWhat>
void source_do(uint32_t name) {
    sources_do<kWhat>(1, &name);
}
void queue_buffers(uint32_t name, int32_t n, const uint32_t* names) {
    const Lock lock(g_mtx);
    Source* const s = source_of(name);
    if (!s) return;
    if (n < 0 || (n > 0 && !names)) return fail(kInvalidValue);
    if (s->type == kStatic) return fail(kInvalidOperation);
    for (int32_t i = 0; i < n; ++i) {
        if (names[i] != 0 && !g_world.buffers.count(names[i])) return fail(kInvalidName);
    }
    for (int32_t i = 0; i < n; ++i) s->queue.push_back({names[i], names[i] ? g_world.buffers[names[i]] : nullptr});
    if (n > 0) s->type = kStreaming;
    // The one that plays now may have no sound in it.
    while (s->state == kPlaying && s->at < s->queue.size() && s->length_of(s->at) == 0) ++s->at;
}
void unqueue_buffers(uint32_t name, int32_t n, uint32_t* names) {
    const Lock lock(g_mtx);
    Source* const s = source_of(name);
    if (!s) return;
    if (n < 0 || n > s->processed() || (n > 0 && !names)) return fail(kInvalidValue);
    for (int32_t i = 0; i < n; ++i) names[i] = s->queue[static_cast<size_t>(i)].name;
    s->queue.erase(s->queue.begin(), s->queue.begin() + n);
    s->at -= std::min(s->at, static_cast<size_t>(n));
    if (s->state == kStopped) s->rewind();
    if (s->queue.empty() && s->state != kPlaying) s->type = kUndetermined;
}

// ---- what the names mean, for alGetProcAddress and alGetEnumValue
std::map<std::string, void*>& functions() {
    static std::map<std::string, void*> s_functions;
    return s_functions;
}
void* proc_address(const char* name) {
    if (!name) return nullptr;
    const auto it = functions().find(name);
    return it == functions().end() ? nullptr : it->second;
}
void* alc_proc_address(void*, const char* name) { return proc_address(name); }
int32_t enum_value(const char* name) {
    static const std::map<std::string_view, int32_t> kNames = {
        {"AL_NONE", 0}, {"AL_FALSE", 0}, {"AL_TRUE", 1}, {"AL_SOURCE_RELATIVE", 0x202}, {"AL_PITCH", 0x1003},
        {"AL_POSITION", 0x1004}, {"AL_DIRECTION", 0x1005}, {"AL_VELOCITY", 0x1006}, {"AL_LOOPING", 0x1007},
        {"AL_BUFFER", 0x1009}, {"AL_GAIN", 0x100A}, {"AL_SOURCE_STATE", 0x1010}, {"AL_INITIAL", 0x1011},
        {"AL_PLAYING", 0x1012}, {"AL_PAUSED", 0x1013}, {"AL_STOPPED", 0x1014}, {"AL_BUFFERS_QUEUED", 0x1015},
        {"AL_BUFFERS_PROCESSED", 0x1016}, {"AL_FORMAT_MONO8", 0x1100}, {"AL_FORMAT_MONO16", 0x1101},
        {"AL_FORMAT_STEREO8", 0x1102}, {"AL_FORMAT_STEREO16", 0x1103}, {"AL_FORMAT_MONO_FLOAT32", 0x10010},
        {"AL_FORMAT_STEREO_FLOAT32", 0x10011}, {"ALC_DEFAULT_DEVICE_SPECIFIER", 0x1004}, {"ALC_DEVICE_SPECIFIER", 0x1005},
        {"ALC_EXTENSIONS", 0x1006}, {"ALC_FREQUENCY", 0x1007}, {"ALC_REFRESH", 0x1008}, {"ALC_SYNC", 0x1009},
        {"ALC_MONO_SOURCES", 0x1010}, {"ALC_STEREO_SOURCES", 0x1011}, {"ALC_ALL_DEVICES_SPECIFIER", 0x1013},
        {"ALC_DEFAULT_ALL_DEVICES_SPECIFIER", 0x1012}, {"ALC_CAPTURE_DEVICE_SPECIFIER", 0x310}};
    const auto it = name ? kNames.find(name) : kNames.end();
    return it == kNames.end() ? 0 : it->second;
}
int32_t alc_enum_value(void*, const char* name) { return enum_value(name); }

}  // namespace

void register_openal(loader::SymbolResolver& resolver) {
    const auto reg = [&](const char* name, auto fn) {
        void* const at = ::machlator::x86::host_fn(fn);
        resolver.register_host_library_symbol("OpenAL", name, at);
        functions()[name + 1] = at;
    };
    reg("_alcOpenDevice", &alc_open_device);
    reg("_alcCloseDevice", &alc_close_device);
    reg("_alcCreateContext", &alc_create_context);
    reg("_alcMakeContextCurrent", &alc_make_current);
    reg("_alcDestroyContext", &alc_destroy_context);
    reg("_alcGetCurrentContext", &alc_get_current);
    reg("_alcGetContextsDevice", &alc_device_of);
    reg("_alcProcessContext", +[](void*) {});
    reg("_alcSuspendContext", +[](void*) {});  // Apple's does nothing here either
    reg("_alcGetError", &alc_get_error);
    reg("_alcIsExtensionPresent", &alc_is_extension);
    reg("_alcGetProcAddress", &alc_proc_address);
    reg("_alcGetEnumValue", &alc_enum_value);
    reg("_alcGetString", &alc_get_string);
    reg("_alcGetIntegerv", &alc_get_integers);
    reg("_alcCaptureOpenDevice", +[](const char*, uint32_t, int32_t, int32_t) -> void* { return nullptr; });
    reg("_alcCaptureCloseDevice", +[](void*) -> int8_t { return 0; });
    reg("_alcCaptureStart", +[](void*) {});
    reg("_alcCaptureStop", +[](void*) {});
    reg("_alcCaptureSamples", +[](void*, void*, int32_t) {});
    // The rate at which Apple's library mixes; what a program sets is taken note of by nobody.
    reg("_alcMacOSXMixerOutputRate", +[](double) {});
    reg("_alcMacOSXGetMixerOutputRate", +[]() -> double { return kRate; });
    reg("_alcMacOSXRenderingQuality", +[](int32_t) {});
    reg("_alcMacOSXGetRenderingQuality", +[]() -> int32_t { return 0; });
    reg("_alMacOSXRenderChannelCount", +[](int32_t) {});
    reg("_alMacOSXGetRenderChannelCount", +[]() -> int32_t { return 0; });

    reg("_alEnable", +[](int32_t) {});
    reg("_alDisable", +[](int32_t) {});
    reg("_alIsEnabled", +[](int32_t) -> int8_t { return 0; });
    reg("_alGetString", &al_get_string);
    reg("_alGetError", &al_get_error);
    reg("_alIsExtensionPresent", &al_is_extension);
    reg("_alGetProcAddress", &proc_address);
    reg("_alGetEnumValue", &enum_value);
    reg("_alGetBoolean", +[](int32_t w) -> int8_t { return get_state(w) != 0 ? 1 : 0; });
    reg("_alGetInteger", &al_get<int32_t>);
    reg("_alGetFloat", &al_get<float>);
    reg("_alGetDouble", &al_get<double>);
    reg("_alGetBooleanv", &al_get_v<int8_t>);
    reg("_alGetIntegerv", &al_get_v<int32_t>);
    reg("_alGetFloatv", &al_get_v<float>);
    reg("_alGetDoublev", &al_get_v<double>);
    reg("_alDistanceModel", &al_distance_model);
    reg("_alDopplerFactor", &al_world<&World::doppler>);
    reg("_alDopplerVelocity", &al_world<&World::doppler_velocity>);
    reg("_alSpeedOfSound", &al_world<&World::speed_of_sound>);

    reg("_alListenerf", &listener_f);
    reg("_alListener3f", &listener_3f);
    reg("_alListenerfv", &listener_fv);
    reg("_alListeneri", +[](int32_t w, int32_t v) { listener_f(w, static_cast<float>(v)); });
    reg("_alListener3i", &listener_3i);
    reg("_alListeneriv", &listener_iv);
    reg("_alGetListenerf", &get_listener_f);
    reg("_alGetListener3f", &get_listener_3f);
    reg("_alGetListenerfv", &get_listener_fv);

    reg("_alGenBuffers", &gen_buffers);
    reg("_alDeleteBuffers", &delete_buffers);
    reg("_alIsBuffer", &is_buffer);
    reg("_alBufferData", &buffer_data);
    // The program keeps the memory and lets it go when the buffer is gone: a copy does as well.
    reg("_alBufferDataStatic", +[](int32_t name, int32_t format, void* data, int32_t bytes, int32_t rate) {
        buffer_data(static_cast<uint32_t>(name), format, data, bytes, rate);
    });
    reg("_alBufferf", +[](uint32_t, int32_t, float) { bad_buffer_property(); });
    reg("_alBufferfv", +[](uint32_t, int32_t, const float*) { bad_buffer_property(); });
    reg("_alBufferi", +[](uint32_t, int32_t, int32_t) { bad_buffer_property(); });
    reg("_alBufferiv", +[](uint32_t, int32_t, const int32_t*) { bad_buffer_property(); });
    reg("_alGetBufferi", &get_buffer_i);
    reg("_alGetBufferiv", &get_buffer_i);
    reg("_alGetBufferf", &get_buffer_f);
    reg("_alGetBufferfv", &get_buffer_f);

    reg("_alGenSources", &gen_sources);
    reg("_alDeleteSources", &delete_sources);
    reg("_alIsSource", &is_source);
    reg("_alSourcef", &source_f);
    reg("_alSource3f", &source_3f);
    reg("_alSourcefv", &source_fv);
    reg("_alSourcei", &source_i);
    reg("_alSource3i", &source_3i);
    reg("_alSourceiv", &source_iv);
    reg("_alGetSourcef", &get_source_1<float>);
    reg("_alGetSource3f", &get_source_3<float>);
    reg("_alGetSourcefv", &get_source_v<float>);
    reg("_alGetSourcei", &get_source_1<int32_t>);
    reg("_alGetSource3i", &get_source_3<int32_t>);
    reg("_alGetSourceiv", &get_source_v<int32_t>);
    reg("_alSourcePlay", &source_do<Do::kPlay>);
    reg("_alSourcePause", &source_do<Do::kPause>);
    reg("_alSourceStop", &source_do<Do::kStop>);
    reg("_alSourceRewind", &source_do<Do::kRewind>);
    reg("_alSourcePlayv", &sources_do<Do::kPlay>);
    reg("_alSourcePausev", &sources_do<Do::kPause>);
    reg("_alSourceStopv", &sources_do<Do::kStop>);
    reg("_alSourceRewindv", &sources_do<Do::kRewind>);
    reg("_alSourceQueueBuffers", &queue_buffers);
    reg("_alSourceUnqueueBuffers", &unqueue_buffers);
}

}  // namespace machlator::audio
