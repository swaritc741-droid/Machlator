// AVFAudio for a program that mixes its own sound: AVAudioPlayerNode plays the AVAudioPCMBuffer objects it is handed, one
// after another, an AVAudioMixerNode adds the players up, and an AVAudioUnitEffect runs an audio unit over the sum: one the
// program brings itself, a subclass of AUAudioUnit it registered under a component description. AVAudioConverter turns
// buffers from one format into another. How the sound goes from node to node is audio/av_graph.hpp.
//
// Sniper Elite 4 plays everything this way: 192 player nodes into one mixer, behind it its own audio unit for the last
// touches; every buffer that has been played is filled anew by its completion handler.
//
// A buffer's completion handler runs on a thread of its own, never on the one that makes the sound: it schedules the next
// buffer, and what it does in between is the program's affair. All three moments a program can ask for (the data was taken,
// rendered, played back) are the first one here.

#include <pthread.h>
#include <semaphore.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "../audio/audio_converter.hpp"
#include "../audio/av_graph.hpp"
#include "../core/logger.hpp"
#include "../darwin/thread_policy.hpp"
#include "av_audio_nodes.hpp"
#include "frameworks_core.hpp"

extern "C" void* darwin_Block_copy(void* blk);
extern "C" void darwin_Block_release(void* blk);
extern "C" void* darwin_NSConcreteStackBlock[32];

namespace machlator::frameworks {
namespace {

using audio::AudioBuffer;
using audio::AudioBufferList;
using audio::AudioTimeStamp;
using audio::node_graph;
using objc::ObjcClass;
using objc::ObjcObject;
using objc::SEL;

constexpr const char* kTag = "MLR_AUD";

template <typename R = void*, typename... A>
R msg(const void* obj, const char* sel, A... args) {
    using Fn = R (*)(const void*, SEL, A...);
    return reinterpret_cast<Fn>(&objc::mlr_objc_msgSend)(obj, objc::register_selector(sel), args...);
}

void* retained(void* obj) {
    if (obj) objc::retain_object(static_cast<ObjcObject*>(obj));
    return obj;
}
void release(void* obj) {
    if (obj) objc::release_object(static_cast<ObjcObject*>(obj));
}
// `slot` holds a reference of its own to what it points at.
void keep(void*& slot, void* obj) {
    retained(obj);
    release(std::exchange(slot, obj));
}

void set_error(void** out, int32_t status, const char* what) {
    if (status != 0) MLR_LOGW(kTag, "%s: error %d", what, status);
    if (!out) return;
    static void* const s_domain = cf_make_string("NSOSStatusErrorDomain");
    *out = status ? msg(objc::lookup_class("NSError"), "errorWithDomain:code:userInfo:", s_domain,
                        static_cast<int64_t>(status), static_cast<void*>(nullptr))
                  : nullptr;
}
constexpr int32_t kParamError = -50;
constexpr int32_t kFormatNotSupported = -10868;  // kAudioUnitErr_FormatNotSupported
constexpr int32_t kNoConnection = -10876;        // kAudioUnitErr_NoConnection

struct Block {
    void* isa;
    int32_t flags;
    int32_t reserved;
    void* invoke;
    void* descriptor;
};
struct BlockDescriptor {
    uintptr_t reserved, size;
};

// --- What was played goes back to the program ---------------------------------------------------------------------------
struct Played {
    void* owner;
    void* handler;
    int type;
    bool call;
};
struct Returner {
    audio::PiMutex mtx;
    std::vector<Played> items;
    sem_t some;
    std::atomic<bool> quit{false};
    std::timed_mutex running;  // held while a handler of the program runs
    std::thread::id thread;
    Returner() {
        sem_init(&some, 0, 0);
        items.reserve(1024);
    }
};
Returner& returner() {
    static Returner* const r = new Returner;
    return *r;
}

// Any thread, the one that makes the sound included.
void on_played(void* owner, void* handler, int type, bool call) {
    if (!owner && !handler) return;
    Returner& r = returner();
    {
        std::lock_guard lock(r.mtx);
        r.items.push_back({owner, handler, type, call});
    }
    sem_post(&r.some);
}

void return_loop() {
    pthread_setname_np(pthread_self(), "mlr-aud-played");
    darwin::apply_runtime_thread_policy("audio-queue");
    Returner& r = returner();
    r.thread = std::this_thread::get_id();
    std::vector<Played> now;
    now.reserve(1024);
    for (;;) {
        while (sem_wait(&r.some) != 0) {
        }
        {
            std::lock_guard lock(r.mtx);
            now.swap(r.items);
        }
        for (const Played& p : now) {
            if (p.handler && p.call) {
                std::lock_guard running(r.running);
                if (!r.quit.load(std::memory_order_acquire)) {
                    objc::AutoreleasePoolScope pool;
                    // A plain completion handler takes no argument, one asked for by type is told which: x1 either way.
                    ::machlator::x86::callable(reinterpret_cast<void (*)(void*, int64_t)>(static_cast<Block*>(p.handler)->invoke))(p.handler, p.type);
                }
            }
            if (p.handler) darwin_Block_release(p.handler);
            release(p.owner);
        }
        now.clear();
    }
}
void start_returner() {
    static std::once_flag once;
    std::call_once(once, [] {
        std::thread(return_loop).detach();
        node_graph().on_exit.store(+[] {
            Returner& r = returner();
            r.quit.store(true, std::memory_order_release);
            // One that runs now is waited for, unless it is what ends the program or waits for the thread that does.
            if (std::this_thread::get_id() == r.thread) return;
            if (r.running.try_lock_for(std::chrono::milliseconds(500))) r.running.unlock();
        });
    });
}

// --- AVAudioPCMBuffer ---------------------------------------------------------------------------------------------------
struct PcmObj : ObjcObject {
    void* format = nullptr;
    SoundFormat info;
    audio::SampleKind kind = audio::SampleKind::F32;
    uint32_t capacity = 0, length = 0, frame_bytes = 0, planes = 0;
    void* memory = nullptr;          // its own; none when the program brought the list
    std::vector<uint8_t> list;       // AudioBufferList: the sizes say what is in it
    std::vector<uint8_t> whole;      // the same planes with the sizes of all there is room for
    std::vector<void*> channels;     // where each channel begins
    void* on_free = nullptr;         // -initWithPCMFormat:bufferListNoCopy:deallocator:
    AudioBufferList* abl() { return list.empty() ? nullptr : reinterpret_cast<AudioBufferList*>(list.data()); }
    AudioBufferList* abl_whole() { return whole.empty() ? nullptr : reinterpret_cast<AudioBufferList*>(whole.data()); }
    ~PcmObj() {
        if (on_free) {
            ::machlator::x86::callable(reinterpret_cast<void (*)(void*, const AudioBufferList*)>(static_cast<Block*>(on_free)->invoke))(on_free, abl());
            darwin_Block_release(on_free);
        }
        std::free(memory);
        release(format);
    }
};

size_t list_bytes(uint32_t buffers) { return offsetof(AudioBufferList, mBuffers) + buffers * sizeof(AudioBuffer); }

void set_length(PcmObj* b, uint32_t frames) {
    b->length = std::min(frames, b->capacity);
    for (uint32_t i = 0; i < b->planes; ++i) b->abl()->mBuffers[i].mDataByteSize = b->length * b->frame_bytes;
}

// The planes are `given`'s, or memory of the buffer's own without it.
void* init_pcm(PcmObj* b, void* format, uint32_t capacity, const AudioBufferList* given) {
    if (!b) return nullptr;
    if (!sound_format(format, &b->info) || b->info.layout.channels < 1 || b->info.layout.channels > audio::kGraphMaxChannels ||
        b->info.common_format < 1 || b->info.common_format > 4) {
        MLR_LOGW(kTag, "AVAudioPCMBuffer: a format that is not linear PCM; nil");
        release(b);
        return nullptr;
    }
    keep(b->format, format);
    constexpr audio::SampleKind kKinds[] = {audio::SampleKind::F32, audio::SampleKind::F64, audio::SampleKind::S16,
                                            audio::SampleKind::S32};
    b->kind = kKinds[b->info.common_format - 1];
    const uint32_t ch = b->info.layout.channels, sample = audio::sample_bytes(b->kind);
    const bool side_by_side = b->info.interleaved;
    b->planes = side_by_side ? 1 : ch;
    b->frame_bytes = side_by_side ? sample * ch : sample;
    b->list.assign(list_bytes(b->planes), 0);
    AudioBufferList* l = b->abl();
    l->mNumberBuffers = b->planes;
    if (given) {
        if (given->mNumberBuffers < b->planes) {
            release(b);
            return nullptr;
        }
        std::memcpy(l->mBuffers, given->mBuffers, b->planes * sizeof(AudioBuffer));
        b->capacity = l->mBuffers[0].mDataByteSize / b->frame_bytes;
    } else {
        b->capacity = capacity;
        // Every plane begins at a multiple of 64 bytes.
        const size_t plane = (static_cast<size_t>(std::max(capacity, 1u)) * b->frame_bytes + 63) & ~size_t{63};
        if (posix_memalign(&b->memory, 64, plane * b->planes) != 0) b->memory = nullptr;
        if (!b->memory) {
            release(b);
            return nullptr;
        }
        std::memset(b->memory, 0, plane * b->planes);
        for (uint32_t i = 0; i < b->planes; ++i) {
            l->mBuffers[i] = {side_by_side ? ch : 1, capacity * b->frame_bytes, static_cast<uint8_t*>(b->memory) + i * plane};
        }
    }
    b->whole = b->list;
    for (uint32_t c = 0; c < ch; ++c) {
        b->channels.push_back(side_by_side ? static_cast<uint8_t*>(l->mBuffers[0].mData) + c * sample : l->mBuffers[c].mData);
    }
    set_length(b, given ? b->capacity : 0);
    return b;
}

audio::PcmView view_of(PcmObj* b) {
    audio::PcmView v;
    v.channels = b->info.layout.channels;
    v.frames = b->length;
    v.kind = b->kind;
    v.interleaved = b->info.interleaved;
    for (uint32_t i = 0; i < b->planes; ++i) v.planes[i] = b->abl()->mBuffers[i].mData;
    return v;
}

// --- The nodes ------------------------------------------------------------------------------------------------------------
struct NodeObj : ObjcObject {
    std::shared_ptr<audio::NodeLevel> level = std::make_shared<audio::NodeLevel>();
    void* format = nullptr;  // of the connection it plays into
    void* engine = nullptr;
    ~NodeObj() { release(format); }
};
struct Point3 {
    float x, y, z;
};
struct PlayerObj : NodeObj {
    std::shared_ptr<audio::PlayerState> player = std::make_shared<audio::PlayerState>(&on_played);
    Point3 position{};
    PlayerObj() { node_graph().add_player(this, level, player); }
    ~PlayerObj() { node_graph().forget(this); }
};
struct MixerObj : NodeObj {
    MixerObj() { node_graph().add_mixer(this, level); }
    ~MixerObj() { node_graph().forget(this); }
};

struct ComponentDescription {  // AudioComponentDescription; 20 bytes, so arm64 hands it over by address
    uint32_t type = 0, sub_type = 0, manufacturer = 0, flags = 0, flags_mask = 0;
};
struct EffectObj : NodeObj {
    ComponentDescription desc;
    void* unit = nullptr;   // the AUAudioUnit
    void* block = nullptr;  // its -internalRenderBlock
    std::atomic<bool> bypass{false};
    std::atomic<bool> failed{false};
    EffectObj() { node_graph().add_effect(this, level); }
    ~EffectObj() {
        node_graph().forget(this);  // the block does not run any more
        if (block) darwin_Block_release(block);
        release(unit);
    }
};

// The audio unit's way to its input: an AURenderPullInputBlock.
struct PullBlock {
    Block lit;
    audio::NodeGraph::Pull pull;
    void* ctx;
    float* const* planes;
    uint32_t channels;
};
int32_t pull_block_invoke(PullBlock* b, uint32_t* flags, const AudioTimeStamp*, uint32_t frames, int64_t bus, AudioBufferList* list) {
    if (bus != 0) return kNoConnection;
    if (!list || frames > audio::kGraphSlice) return kParamError;
    float* planes[audio::kGraphMaxChannels];
    const uint32_t n = std::min(list->mNumberBuffers, audio::kGraphMaxChannels);
    for (uint32_t i = 0; i < n; ++i) {
        AudioBuffer& ab = list->mBuffers[i];
        if (ab.mNumberChannels != 1) return kFormatNotSupported;  // a graph's connections are planes of floats
        if (!ab.mData) {
            if (i >= b->channels) return kParamError;
            ab.mData = b->planes[i];
        }
        ab.mDataByteSize = frames * sizeof(float);
        planes[i] = static_cast<float*>(ab.mData);
    }
    b->pull(b->ctx, frames, planes, n);
    if (flags) *flags &= ~audio::kRenderFlagOutputIsSilence;
    return 0;
}

// Runs the audio unit over one slice. The thread that makes the sound; the graph's lock is held.
int32_t run_effect(void* ctx, uint64_t sample_time, double rate, uint32_t frames, float* const* planes, uint32_t channels,
                   audio::NodeGraph::Pull pull, void* pull_ctx) {
    auto* e = static_cast<EffectObj*>(ctx);
    if (e->bypass.load(std::memory_order_relaxed)) {
        pull(pull_ctx, frames, planes, channels);
        return 0;
    }
    static const BlockDescriptor s_descriptor{0, sizeof(PullBlock)};
    PullBlock from{{darwin_NSConcreteStackBlock, 0, 0, reinterpret_cast<void*>(&pull_block_invoke),
                    const_cast<BlockDescriptor*>(&s_descriptor)},
                   pull, pull_ctx, planes, channels};
    alignas(8) uint8_t room[offsetof(AudioBufferList, mBuffers) + audio::kGraphMaxChannels * sizeof(AudioBuffer)];
    auto* list = reinterpret_cast<AudioBufferList*>(room);
    list->mNumberBuffers = channels;
    for (uint32_t c = 0; c < channels; ++c) list->mBuffers[c] = {1, frames * static_cast<uint32_t>(sizeof(float)), planes[c]};
    AudioTimeStamp ts{};
    ts.mSampleTime = static_cast<double>(sample_time);
    ts.mHostTime = static_cast<uint64_t>(static_cast<double>(sample_time) * 1e9 / std::max(1.0, rate));
    ts.mRateScalar = 1.0;
    ts.mFlags = 7;  // sample time, host time, rate scalar
    uint32_t flags = 0;
    // AUInternalRenderBlock(actionFlags, timestamp, frameCount, outputBusNumber, outputData, realtimeEvents, pullInputBlock)
    using Render = int32_t (*)(void*, uint32_t*, const AudioTimeStamp*, uint32_t, int64_t, AudioBufferList*, const void*, void*);
    const int32_t rc = ::machlator::x86::callable(reinterpret_cast<Render>(static_cast<Block*>(e->block)->invoke))(e->block, &flags, &ts, frames, 0, list,
                                                                                         nullptr, &from);
    if (rc != 0) {
        if (!e->failed.exchange(true)) MLR_LOGW(kTag, "The program's audio unit answers %d: no sound of it (said once)", rc);
        return rc;
    }
    for (uint32_t c = 0; c < channels; ++c) {  // it may have pointed the list at memory of its own
        const void* at = list->mBuffers[c].mData;
        if (at && at != planes[c]) std::memcpy(planes[c], at, frames * sizeof(float));
    }
    return (flags & audio::kRenderFlagOutputIsSilence) ? 1 : 0;
}

// --- Audio units of the program ---------------------------------------------------------------------------------------------
struct UnitObj : ObjcObject {
    ComponentDescription desc;
    bool allocated = false, bypass = false;
    uint32_t max_frames = audio::kGraphSlice;
    void* parameters = nullptr;
    ~UnitObj() { release(parameters); }
};
struct BusObj : ObjcObject {
    void* format = nullptr;
    void* name = nullptr;
    bool enabled = true;
    ~BusObj() {
        release(format);
        release(name);
    }
};
struct BusArrayObj : ObjcObject {
    std::vector<void*> busses;
    int64_t type = 1;
    void* unit = nullptr;  // not held: it holds the array
    ~BusArrayObj() {
        for (void* b : busses) release(b);
    }
};

std::mutex g_units_mtx;
std::map<std::tuple<uint32_t, uint32_t, uint32_t>, ObjcClass*> g_units;

// A new object of the class the program registered under this description, +1.
void* make_unit(const ComponentDescription& d, void** error) {
    ObjcClass* cls = nullptr;
    {
        std::lock_guard lock(g_units_mtx);
        const auto it = g_units.find({d.type, d.sub_type, d.manufacturer});
        if (it != g_units.end()) cls = it->second;
    }
    if (!cls) return nullptr;
    void* err = nullptr;
    void* unit = msg(msg(cls, "alloc"), "initWithComponentDescription:options:error:", d, uint32_t{0}, &err);
    if (error) *error = err;
    return unit;
}

// An audio unit gets ready to work: what an engine does with its effects before it starts.
void prepare(EffectObj* e) {
    if (e->block || !e->unit) return;
    if (!msg<bool>(e->unit, "renderResourcesAllocated")) {
        void* error = nullptr;
        if (!msg<bool>(e->unit, "allocateRenderResourcesAndReturnError:", &error)) {
            MLR_LOGW(kTag, "The program's audio unit refuses to get ready: the sound goes past it");
            return;
        }
    }
    void* block = msg(e->unit, "internalRenderBlock");
    if (!block) {
        MLR_LOGW(kTag, "The program's audio unit has no render block: the sound goes past it");
        return;
    }
    e->block = darwin_Block_copy(block);
    node_graph().set_effect(e, &run_effect, e);
    MLR_LOGI(kTag, "The program's own audio unit %s works on the sound", objc::class_name(static_cast<ObjcObject*>(e->unit)->isa));
}

// The format of a connection, on the unit's own bus as well.
void set_bus_format(void* unit, const char* which, void* format) {
    if (!unit || !format) return;
    void* busses = msg(unit, which);
    if (!busses || msg<uint64_t>(busses, "count") == 0) return;
    void* error = nullptr;
    msg<bool>(msg(busses, "objectAtIndexedSubscript:", uint64_t{0}), "setFormat:error:", format, &error);
}

// The nodes each engine holds, and which of them are effects.
std::mutex g_nodes_mtx;
std::unordered_map<void*, std::vector<void*>> g_attached;
ObjcClass* g_cls_effect = nullptr;

bool is_effect(void* node) { return node && msg<bool>(node, "isKindOfClass:", g_cls_effect); }

// --- AVAudioConverter ---------------------------------------------------------------------------------------------------------
struct ConverterObj : ObjcObject {
    audio::AudioConverter* core = nullptr;
    void* from = nullptr;
    void* to = nullptr;
    ~ConverterObj() {
        if (core) audio::audio_converter_dispose(core);
        release(from);
        release(to);
    }
};

struct BlockInput {  // -convertToBuffer:error:withInputFromBlock:
    void* block;
    int64_t status = 0;  // AVAudioConverterInputStatus: 0 there is data, 1 none now, 2 the end
};
constexpr int32_t kNoDataNow = 0x6e6f6e65;  // 'none': ends the filling, is not told to the program
int32_t block_input(audio::AudioConverter*, uint32_t* packets, AudioBufferList* data, audio::AudioStreamPacketDescription**, void* user) {
    auto* in = static_cast<BlockInput*>(user);
    using Fn = void* (*)(void*, uint32_t, int64_t*);
    in->status = 0;
    auto* b = static_cast<PcmObj*>(::machlator::x86::callable(reinterpret_cast<Fn>(static_cast<Block*>(in->block)->invoke))(in->block, *packets, &in->status));
    if (in->status == 1) return kNoDataNow;
    if (in->status != 0 || !b || b->length == 0) {
        in->status = 2;
        *packets = 0;
        return 0;
    }
    *packets = b->length;
    std::memcpy(data->mBuffers, b->abl()->mBuffers, std::min(data->mNumberBuffers, b->planes) * sizeof(AudioBuffer));
    return 0;
}

void schedule(PlayerObj* p, PcmObj* b, uint64_t options, int64_t type, void* handler) {
    if (!p || !b || b->list.empty()) return;
    start_returner();
    audio::PlayerState::Item it;
    it.pcm = view_of(b);
    it.owner = retained(b);
    it.handler = handler ? darwin_Block_copy(handler) : nullptr;
    it.callback_type = static_cast<int>(type);
    it.loops = options & 1;                                             // AVAudioPlayerNodeBufferLoops
    p->player->schedule(it, (options & 2) != 0, (options & 4) != 0);    // ...Interrupts, ...InterruptsAtLoop
}

}  // namespace

// --- The engine's side ----------------------------------------------------------------------------------------------------------
void sound_node_attach(void* engine, void* node) {
    if (!node || !node_graph().has(node)) return;
    static_cast<NodeObj*>(node)->engine = engine;
    {
        std::lock_guard lock(g_nodes_mtx);
        auto& v = g_attached[engine];
        if (std::find(v.begin(), v.end(), node) != v.end()) return;
        v.push_back(retained(node));  // an engine keeps its nodes
    }
    node_graph().attach(engine, node);
}

void sound_node_detach(void* engine, void* node) {
    if (!node || !node_graph().has(node)) return;
    node_graph().detach(node);
    bool held = false;
    {
        std::lock_guard lock(g_nodes_mtx);
        auto& v = g_attached[engine];
        if (const auto it = std::find(v.begin(), v.end(), node); it != v.end()) {
            v.erase(it);
            held = true;
        }
    }
    static_cast<NodeObj*>(node)->engine = nullptr;
    if (held) release(node);
}

void sound_node_connect(void* engine, void* src, void* dst, void* format) {
    if (is_effect(dst)) set_bus_format(static_cast<EffectObj*>(dst)->unit, "inputBusses", format);
    if (!src || !node_graph().has(src)) return;
    auto* n = static_cast<NodeObj*>(src);
    SoundFormat f;
    audio::GraphFormat g;
    if (sound_format(format, &f)) {
        g.channels = f.layout.channels;
        g.tag = f.layout.tag;
        g.labels = f.layout.labels;
        g.rate = f.sample_rate;
    }
    keep(n->format, format);
    if (is_effect(src)) set_bus_format(static_cast<EffectObj*>(src)->unit, "outputBusses", format);
    node_graph().connect(engine, src, dst, g);
}

void sound_node_disconnect_output(void* node) { node_graph().disconnect(node); }
void sound_node_disconnect_input(void* node) { node_graph().disconnect_inputs(node); }

void sound_engine_prepare(void* engine) {
    std::vector<void*> nodes;
    {
        std::lock_guard lock(g_nodes_mtx);
        if (const auto it = g_attached.find(engine); it != g_attached.end()) nodes = it->second;
    }
    for (void* n : nodes) {
        if (is_effect(n)) prepare(static_cast<EffectObj*>(n));
    }
}

void sound_engine_forget(void* engine) {
    std::vector<void*> nodes;
    {
        std::lock_guard lock(g_nodes_mtx);
        if (const auto it = g_attached.find(engine); it != g_attached.end()) {
            nodes = std::move(it->second);
            g_attached.erase(it);
        }
    }
    for (void* n : nodes) release(n);
}

// --- Registration ------------------------------------------------------------------------------------------------------------------
// The rest of the arguments is the function: the text of one may have commas outside brackets.
#define M(cls, sel, ...) objc::register_method(cls, sel, ::machlator::x86::host_fn(__VA_ARGS__))
#define CM(cls, sel, ...) objc::register_class_method(cls, sel, ::machlator::x86::host_fn(__VA_ARGS__))

namespace {

void register_buffers(ObjcClass* nsobject) {
    ObjcClass* base = objc::register_class("AVAudioBuffer", nsobject);
    ObjcClass* c = objc::register_class("AVAudioPCMBuffer", base);
    objc::set_object_type<PcmObj>(c);
    M(c, "initWithPCMFormat:frameCapacity:", +[](PcmObj* b, SEL, void* format, uint32_t frames) -> void* {
        return init_pcm(b, format, frames, nullptr);
    });
    M(c, "initWithPCMFormat:bufferListNoCopy:deallocator:",
      +[](PcmObj* b, SEL, void* format, const AudioBufferList* list, void* deallocator) -> void* {
          if (!list) {
              release(b);
              return nullptr;
          }
          void* r = init_pcm(b, format, 0, list);
          if (r && deallocator) b->on_free = darwin_Block_copy(deallocator);
          return r;
      });
    M(c, "format", +[](PcmObj* b, SEL) -> void* { return b ? b->format : nullptr; });
    M(c, "audioBufferList", +[](PcmObj* b, SEL) -> void* { return b ? b->abl() : nullptr; });
    M(c, "mutableAudioBufferList", +[](PcmObj* b, SEL) -> void* { return b ? b->abl_whole() : nullptr; });
    M(c, "frameCapacity", +[](PcmObj* b, SEL) -> uint32_t { return b ? b->capacity : 0; });
    M(c, "frameLength", +[](PcmObj* b, SEL) -> uint32_t { return b ? b->length : 0; });
    M(c, "setFrameLength:", +[](PcmObj* b, SEL, uint32_t frames) {
        if (b && !b->list.empty()) set_length(b, frames);
    });
    M(c, "stride", +[](PcmObj* b, SEL) -> uint64_t { return b && b->info.interleaved ? b->info.layout.channels : 1; });
    // The channels as samples of that type; NULL for a buffer of another one.
    M(c, "floatChannelData", +[](PcmObj* b, SEL) -> void* {
        return b && b->kind == audio::SampleKind::F32 && !b->channels.empty() ? b->channels.data() : nullptr;
    });
    M(c, "int16ChannelData", +[](PcmObj* b, SEL) -> void* {
        return b && b->kind == audio::SampleKind::S16 && !b->channels.empty() ? b->channels.data() : nullptr;
    });
    M(c, "int32ChannelData", +[](PcmObj* b, SEL) -> void* {
        return b && b->kind == audio::SampleKind::S32 && !b->channels.empty() ? b->channels.data() : nullptr;
    });

    ObjcClass* v = objc::register_class("AVAudioConverter", nsobject);
    objc::set_object_type<ConverterObj>(v);
    M(v, "initFromFormat:toFormat:", +[](ConverterObj* o, SEL, void* from, void* to) -> void* {
        if (!o) return nullptr;
        SoundFormat a, b;
        if (!sound_format(from, &a) || !sound_format(to, &b) || audio::audio_converter_new(&a.desc, &b.desc, &o->core) != 0) {
            MLR_LOGW(kTag, "AVAudioConverter: from %.0f Hz, %u ch, kind %llu to %.0f Hz, %u ch, kind %llu is not possible; nil",
                     a.sample_rate, a.layout.channels, static_cast<unsigned long long>(a.common_format), b.sample_rate,
                     b.layout.channels, static_cast<unsigned long long>(b.common_format));
            o->core = nullptr;
            release(o);
            return nullptr;
        }
        keep(o->from, from);
        keep(o->to, to);
        return o;
    });
    M(v, "inputFormat", +[](ConverterObj* o, SEL) -> void* { return o ? o->from : nullptr; });
    M(v, "outputFormat", +[](ConverterObj* o, SEL) -> void* { return o ? o->to : nullptr; });
    M(v, "reset", +[](ConverterObj* o, SEL) {
        if (o && o->core) audio::audio_converter_reset(o->core);
    });
    // The whole buffer at once. Not for another rate, as on a Mac: that takes the call below.
    M(v, "convertToBuffer:fromBuffer:error:", +[](ConverterObj* o, SEL, PcmObj* out, PcmObj* in, void** error) -> bool {
        if (!o || !o->core || !out || !in || out->list.empty() || in->list.empty() || in->length > out->capacity) {
            set_error(error, kParamError, "-[AVAudioConverter convertToBuffer:fromBuffer:]");
            return false;
        }
        std::vector<uint8_t> room = out->whole;
        const int32_t rc = audio::audio_converter_convert_complex_buffer(o->core, in->length, in->abl(),
                                                                         reinterpret_cast<AudioBufferList*>(room.data()));
        if (rc != 0) {
            set_error(error, rc, "-[AVAudioConverter convertToBuffer:fromBuffer:]");
            return false;
        }
        set_length(out, in->length);
        set_error(error, 0, "");
        return true;
    });
    // AVAudioConverterOutputStatus: 0 the buffer is full or has all there was, 1 the input has run dry, 2 the end, 3 an error.
    M(v, "convertToBuffer:error:withInputFromBlock:", +[](ConverterObj* o, SEL, PcmObj* out, void** error, void* block) -> int64_t {
        if (!o || !o->core || !out || out->list.empty() || !block) {
            set_error(error, kParamError, "-[AVAudioConverter convertToBuffer:withInputFromBlock:]");
            return 3;
        }
        std::vector<uint8_t> room = out->whole;
        BlockInput in{block};
        uint32_t frames = out->capacity;
        const int32_t rc = audio::audio_converter_fill_complex_buffer(o->core, &block_input, &in, &frames,
                                                                      reinterpret_cast<AudioBufferList*>(room.data()), nullptr);
        set_length(out, rc == 0 || rc == kNoDataNow ? frames : 0);
        if (rc != 0 && rc != kNoDataNow) {
            set_error(error, rc, "-[AVAudioConverter convertToBuffer:withInputFromBlock:]");
            return 3;
        }
        set_error(error, 0, "");
        if (in.status == 1 && out->length < out->capacity) return 1;
        return in.status == 2 && out->length == 0 ? 2 : 0;
    });
    for (const char* sel : {"setSampleRateConverterQuality:", "setBitRate:", "setPrimeMethod:"}) {
        M(v, sel, +[](void*, SEL, int64_t) {});
    }
    for (const char* sel : {"setDither:", "setDownmix:"}) M(v, sel, +[](void*, SEL, bool) {});
}

void register_nodes(ObjcClass* nsobject) {
    ObjcClass* node = objc::register_class("AVAudioNode", nsobject);
    objc::set_object_type<NodeObj>(node);
    M(node, "engine", +[](NodeObj* n, SEL) -> void* { return n ? n->engine : nullptr; });
    for (const char* sel : {"numberOfInputs", "numberOfOutputs"}) M(node, sel, +[](void*, SEL) -> uint64_t { return 1; });
    for (const char* sel : {"inputFormatForBus:", "outputFormatForBus:"}) {
        M(node, sel, +[](NodeObj* n, SEL, uint64_t) -> void* { return n && n->format ? n->format : stereo_sound_format(); });
    }
    M(node, "nameForInputBus:", +[](void*, SEL, uint64_t) -> void* { return nullptr; });
    M(node, "nameForOutputBus:", +[](void*, SEL, uint64_t) -> void* { return nullptr; });
    M(node, "lastRenderTime", +[](void*, SEL) -> void* { return nullptr; });
    M(node, "latency", +[](void*, SEL) -> double { return 0.0; });
    M(node, "outputPresentationLatency", +[](void*, SEL) -> double { return 0.0; });
    M(node, "reset", +[](void*, SEL) {});
    // AVAudioMixing, of the nodes that can be a mixer's input, and a mixer's own volume.
    for (const char* sel : {"volume", "outputVolume"}) {
        M(node, sel, +[](NodeObj* n, SEL) -> float { return n && n->level ? n->level->volume.load() : 1.0f; });
    }
    for (const char* sel : {"setVolume:", "setOutputVolume:"}) {
        M(node, sel, +[](NodeObj* n, SEL, float v) {
            if (n && n->level) n->level->volume.store(std::max(0.0f, v));
        });
    }
    M(node, "pan", +[](NodeObj* n, SEL) -> float { return n && n->level ? n->level->pan.load() : 0.0f; });
    M(node, "setPan:", +[](NodeObj* n, SEL, float v) {
        if (n && n->level) n->level->pan.store(std::clamp(v, -1.0f, 1.0f));
    });
    M(node, "destinationForMixer:bus:", +[](void* n, SEL, void*, uint64_t) -> void* { return n; });

    ObjcClass* mixer = objc::register_class("AVAudioMixerNode", node);
    objc::set_object_type<MixerObj>(mixer);
    M(mixer, "nextAvailableInputBus", +[](void*, SEL) -> uint64_t { return 0; });  // any number of nodes play into it

    ObjcClass* player = objc::register_class("AVAudioPlayerNode", node);
    objc::set_object_type<PlayerObj>(player);
    M(player, "scheduleBuffer:completionHandler:", +[](PlayerObj* p, SEL, PcmObj* b, void* handler) { schedule(p, b, 0, 0, handler); });
    M(player, "scheduleBuffer:completionCallbackType:completionHandler:",
      +[](PlayerObj* p, SEL, PcmObj* b, int64_t type, void* handler) { schedule(p, b, 0, type, handler); });
    // A buffer for a later moment is played when its turn comes: there is no clock a program could have named it by
    // (-lastRenderTime is nil).
    M(player, "scheduleBuffer:atTime:options:completionHandler:",
      +[](PlayerObj* p, SEL, PcmObj* b, void*, uint64_t options, void* handler) { schedule(p, b, options, 0, handler); });
    M(player, "scheduleBuffer:atTime:options:completionCallbackType:completionHandler:",
      +[](PlayerObj* p, SEL, PcmObj* b, void*, uint64_t options, int64_t type, void* handler) { schedule(p, b, options, type, handler); });
    M(player, "play", +[](PlayerObj* p, SEL) {
        if (p) p->player->play();
    });
    M(player, "playAtTime:", +[](PlayerObj* p, SEL, void*) {
        if (p) p->player->play();
    });
    M(player, "pause", +[](PlayerObj* p, SEL) {
        if (p) p->player->pause();
    });
    M(player, "stop", +[](PlayerObj* p, SEL) {
        if (p) p->player->stop();
    });
    M(player, "reset", +[](PlayerObj* p, SEL) {
        if (p) p->player->drop_all(true);
    });
    M(player, "isPlaying", +[](PlayerObj* p, SEL) -> bool { return p && p->player->playing(); });
    M(player, "prepareWithFrameCount:", +[](void*, SEL, uint32_t) {});
    M(player, "nodeTimeForPlayerTime:", +[](void*, SEL, void*) -> void* { return nullptr; });
    M(player, "playerTimeForNodeTime:", +[](void*, SEL, void*) -> void* { return nullptr; });
    // A place in space: which side it is on. The distance is the program's affair, as for a source node.
    M(player, "setPosition:", +[](PlayerObj* p, SEL, Point3 at) {
        if (!p) return;
        p->position = at;
        const float r = std::sqrt(at.x * at.x + at.z * at.z);
        p->level->pan.store(r > 1e-6f ? std::clamp(at.x / r, -1.0f, 1.0f) : 0.0f);
    });
    M(player, "position", +[](PlayerObj* p, SEL) -> Point3 { return p ? p->position : Point3{}; });
    for (const char* sel : {"setRate:", "setReverbBlend:", "setObstruction:", "setOcclusion:"}) M(player, sel, +[](void*, SEL, float) {});
    for (const char* sel : {"setSourceMode:", "setRenderingAlgorithm:", "setPointSourceInHeadMode:"}) {
        M(player, sel, +[](void*, SEL, int64_t) {});
    }

    ObjcClass* unit = objc::register_class("AVAudioUnit", node);
    g_cls_effect = objc::register_class("AVAudioUnitEffect", unit);
    objc::set_object_type<EffectObj>(g_cls_effect);
    M(g_cls_effect, "initWithAudioComponentDescription:", +[](EffectObj* e, SEL, ComponentDescription d) -> void* {
        if (!e) return nullptr;
        e->desc = d;
        void* error = nullptr;
        e->unit = make_unit(d, &error);
        if (!e->unit) {
            const auto code = [](uint32_t v) {
                std::string s;
                for (int shift = 24; shift >= 0; shift -= 8) s += static_cast<char>((v >> shift) & 0x7F);
                return s;
            };
            MLR_LOGW(kTag, "AVAudioUnitEffect '%s' '%s' '%s': no such audio unit here, the sound goes through it unchanged",
                     code(d.type).c_str(), code(d.sub_type).c_str(), code(d.manufacturer).c_str());
        }
        return e;
    });
    M(g_cls_effect, "AUAudioUnit", +[](EffectObj* e, SEL) -> void* { return e ? e->unit : nullptr; });
    M(g_cls_effect, "audioComponentDescription", +[](EffectObj* e, SEL) -> ComponentDescription { return e ? e->desc : ComponentDescription{}; });
    M(g_cls_effect, "bypass", +[](EffectObj* e, SEL) -> bool { return e && e->bypass.load(); });
    M(g_cls_effect, "setBypass:", +[](EffectObj* e, SEL, bool on) {
        if (e) e->bypass.store(on);
    });
}

void register_units(ObjcClass* nsobject) {
    ObjcClass* unit = objc::register_class("AUAudioUnit", nsobject);
    objc::set_object_type<UnitObj>(unit);
    CM(unit, "registerSubclass:asComponentDescription:name:version:",
       +[](ObjcClass*, SEL, void* cls, ComponentDescription d, void* name, uint32_t version) {
           std::lock_guard lock(g_units_mtx);
           g_units[{d.type, d.sub_type, d.manufacturer}] = objc::host_class(cls);
           MLR_LOGI(kTag, "The program registers an audio unit of its own: %s (\"%s\", version %u)",
                    objc::class_name(objc::host_class(cls)), name ? cf_string_utf8(name).c_str() : "", version);
       });
    M(unit, "initWithComponentDescription:options:error:", +[](UnitObj* u, SEL, ComponentDescription d, uint32_t, void** error) -> void* {
        if (u) u->desc = d;
        if (error) *error = nullptr;
        return u;
    });
    M(unit, "initWithComponentDescription:error:", +[](void* u, SEL, ComponentDescription d, void** error) -> void* {
        return msg(u, "initWithComponentDescription:options:error:", d, uint32_t{0}, error);
    });
    M(unit, "componentDescription", +[](UnitObj* u, SEL) -> ComponentDescription { return u ? u->desc : ComponentDescription{}; });
    for (const char* sel : {"inputBusses", "outputBusses", "internalRenderBlock", "renderBlock", "componentName", "audioUnitName",
                            "manufacturerName", "audioUnitShortName", "currentPreset", "factoryPresets", "fullState"}) {
        M(unit, sel, +[](void*, SEL) -> void* { return nullptr; });
    }
    M(unit, "allocateRenderResourcesAndReturnError:", +[](UnitObj* u, SEL, void** error) -> bool {
        if (u) u->allocated = true;
        if (error) *error = nullptr;
        return true;
    });
    M(unit, "deallocateRenderResources", +[](UnitObj* u, SEL) {
        if (u) u->allocated = false;
    });
    M(unit, "renderResourcesAllocated", +[](UnitObj* u, SEL) -> bool { return u && u->allocated; });
    M(unit, "maximumFramesToRender", +[](UnitObj* u, SEL) -> uint32_t { return u ? u->max_frames : audio::kGraphSlice; });
    M(unit, "setMaximumFramesToRender:", +[](UnitObj* u, SEL, uint32_t n) {
        if (u) u->max_frames = n;
    });
    M(unit, "parameterTree", +[](UnitObj* u, SEL) -> void* { return u ? u->parameters : nullptr; });
    M(unit, "setParameterTree:", +[](UnitObj* u, SEL, void* tree) {
        if (u) keep(u->parameters, tree);
    });
    M(unit, "shouldBypassEffect", +[](UnitObj* u, SEL) -> bool { return u && u->bypass; });
    M(unit, "setShouldBypassEffect:", +[](UnitObj* u, SEL, bool on) {
        if (u) u->bypass = on;
    });
    M(unit, "reset", +[](void*, SEL) {});
    for (const char* sel : {"latency", "tailTime"}) M(unit, sel, +[](void*, SEL) -> double { return 0.0; });
    for (const char* sel : {"canProcessInPlace", "isMusicDeviceOrEffect", "isRenderingOffline"}) {
        M(unit, sel, +[](void*, SEL) -> bool { return false; });
    }

    ObjcClass* bus = objc::register_class("AUAudioUnitBus", nsobject);
    objc::set_object_type<BusObj>(bus);
    M(bus, "initWithFormat:error:", +[](BusObj* b, SEL, void* format, void** error) -> void* {
        if (b) keep(b->format, format);
        if (error) *error = nullptr;
        return b;
    });
    M(bus, "format", +[](BusObj* b, SEL) -> void* { return b ? b->format : nullptr; });
    M(bus, "setFormat:error:", +[](BusObj* b, SEL, void* format, void** error) -> bool {
        if (b) keep(b->format, format);
        if (error) *error = nullptr;
        return b != nullptr;
    });
    M(bus, "isEnabled", +[](BusObj* b, SEL) -> bool { return b && b->enabled; });
    M(bus, "setEnabled:", +[](BusObj* b, SEL, bool on) {
        if (b) b->enabled = on;
    });
    M(bus, "name", +[](BusObj* b, SEL) -> void* { return b ? b->name : nullptr; });
    M(bus, "setName:", +[](BusObj* b, SEL, void* name) {
        if (b) keep(b->name, name);
    });
    M(bus, "maximumChannelCount", +[](void*, SEL) -> uint32_t { return audio::kGraphMaxChannels; });
    M(bus, "setMaximumChannelCount:", +[](void*, SEL, uint32_t) {});

    ObjcClass* array = objc::register_class("AUAudioUnitBusArray", nsobject);
    objc::set_object_type<BusArrayObj>(array);
    M(array, "initWithAudioUnit:busType:busses:", +[](BusArrayObj* a, SEL, void* owner, int64_t type, void* busses) -> void* {
        if (!a) return nullptr;
        a->unit = owner;
        a->type = type;
        const uint64_t n = busses ? msg<uint64_t>(busses, "count") : 0;
        for (uint64_t i = 0; i < n; ++i) a->busses.push_back(retained(msg(busses, "objectAtIndex:", i)));
        return a;
    });
    M(array, "initWithAudioUnit:busType:", +[](BusArrayObj* a, SEL, void* owner, int64_t type) -> void* {
        if (a) {
            a->unit = owner;
            a->type = type;
        }
        return a;
    });
    M(array, "replaceBusses:", +[](BusArrayObj* a, SEL, void* busses) {
        if (!a) return;
        std::vector<void*> now;
        const uint64_t n = busses ? msg<uint64_t>(busses, "count") : 0;
        for (uint64_t i = 0; i < n; ++i) now.push_back(retained(msg(busses, "objectAtIndex:", i)));
        now.swap(a->busses);
        for (void* b : now) release(b);
    });
    M(array, "count", +[](BusArrayObj* a, SEL) -> uint64_t { return a ? a->busses.size() : 0; });
    M(array, "objectAtIndexedSubscript:", +[](BusArrayObj* a, SEL, uint64_t i) -> void* {
        return a && i < a->busses.size() ? a->busses[i] : nullptr;
    });
    M(array, "busType", +[](BusArrayObj* a, SEL) -> int64_t { return a ? a->type : 1; });
    M(array, "ownerAudioUnit", +[](BusArrayObj* a, SEL) -> void* { return a ? a->unit : nullptr; });
    M(array, "isCountChangeable", +[](void*, SEL) -> bool { return false; });
}

}  // namespace
#undef M
#undef CM

void register_av_audio_nodes(ObjcClass* nsobject) {
    register_buffers(nsobject);
    register_nodes(nsobject);
    register_units(nsobject);
}

}  // namespace machlator::frameworks
