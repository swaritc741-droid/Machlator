#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#include "audio_channels.hpp"
#include "audio_resampler.hpp"
#include "pi_mutex.hpp"

// The nodes of an AVAudioEngine that play buffers or work on the sound of others: AVAudioPlayerNode, AVAudioMixerNode and
// AVAudioUnitEffect. The engine's source nodes (AVAudioSourceNode) stay where they were, in audio_shim.cpp, which mixes
// this graph's sound into the same stereo stream.
//
// Locks: NodeGraph::mtx_ (held while the sound is made, so what a program takes out of the graph is not used any more when
// the call returns) -> PlayerState::mtx_ -> whatever the Finished hook takes. Scheduling a buffer and play / pause / stop
// take the player's lock only, a volume takes none: the program's own effect runs under the first one, and a thread that
// feeds a player may hold a lock that effect waits for.

namespace machlator::audio {

constexpr uint32_t kGraphMaxChannels = 64;
constexpr uint32_t kGraphSlice = 512;  // frames made at once: a macOS engine's default, which effects are written for

enum class SampleKind : uint8_t { F32, F64, S16, S32 };
constexpr uint32_t sample_bytes(SampleKind k) { return k == SampleKind::F64 ? 8 : k == SampleKind::S16 ? 2 : 4; }

// PCM frames as an AudioBufferList describes them: one plane a channel, or a single one with the channels side by side.
struct PcmView {
    std::array<const void*, kGraphMaxChannels> planes{};
    uint32_t channels = 0;
    uint32_t frames = 0;
    SampleKind kind = SampleKind::F32;
    bool interleaved = false;

    // `n` samples of channel `c`, from frame `at` on, as floats of -1..1.
    void read(uint32_t c, uint32_t at, uint32_t n, float* out) const {
        const void* base = planes[interleaved ? 0 : c];
        if (!base) {
            std::memset(out, 0, n * sizeof(float));
            return;
        }
        const size_t stride = interleaved ? channels : 1;
        const size_t first = static_cast<size_t>(at) * stride + (interleaved ? c : 0);
        const auto copy = [&](auto* p, float scale) {
            p += first;
            for (uint32_t i = 0; i < n; ++i) out[i] = static_cast<float>(p[i * stride]) * scale;
        };
        switch (kind) {
            case SampleKind::F32:
                if (stride == 1) std::memcpy(out, static_cast<const float*>(base) + first, n * sizeof(float));
                else copy(static_cast<const float*>(base), 1.0f);
                break;
            case SampleKind::F64: copy(static_cast<const double*>(base), 1.0f); break;
            case SampleKind::S16: copy(static_cast<const int16_t*>(base), 1.0f / 32768.0f); break;
            case SampleKind::S32: copy(static_cast<const int32_t*>(base), 1.0f / 2147483648.0f); break;
        }
    }
};

// The format of a connection: how many channels, what they are, at which rate.
struct GraphFormat {
    uint32_t channels = 2;
    uint32_t tag = 0;
    std::vector<uint32_t> labels{kLblLeft, kLblRight};
    double rate = 0.0;  // 0: whatever the engine runs at
};

struct NodeLevel {
    std::atomic<float> volume{1.0f};
    std::atomic<float> pan{0.0f};  // -1 left .. 1 right
};

// The buffers a player node was given, in playing order.
class PlayerState {
public:
    // What was given is not needed any more: `owner` is the buffer object, `handler` the program's block. `call`: the
    // buffer was played or the player stopped, so the block is due; otherwise the player itself is going.
    using Finished = void (*)(void* owner, void* handler, int callback_type, bool call);
    struct Item {
        PcmView pcm;
        void* owner = nullptr;
        void* handler = nullptr;
        int callback_type = 0;
        bool loops = false;
    };

    explicit PlayerState(Finished finished) : finished_(finished) {}
    ~PlayerState() { drop_all(false); }
    PlayerState(const PlayerState&) = delete;
    PlayerState& operator=(const PlayerState&) = delete;

    // now: it takes the place of everything given before it (AVAudioPlayerNodeBufferInterrupts); at_loop: as soon as the
    // buffer that loops has come to its end.
    void schedule(Item item, bool now = false, bool at_loop = false) {
        std::lock_guard lock(mtx_);
        if (now) drop_locked(true);
        if (at_loop && !queue_.empty()) queue_.front().loops = false;
        queue_.push_back(std::move(item));
    }
    void play() { playing_.store(true, std::memory_order_relaxed); }
    void pause() { playing_.store(false, std::memory_order_relaxed); }
    void stop() {
        playing_.store(false, std::memory_order_relaxed);
        drop_all(true);
    }
    void drop_all(bool call) {
        std::lock_guard lock(mtx_);
        drop_locked(call);
    }
    bool playing() const { return playing_.load(std::memory_order_relaxed); }
    size_t waiting() const {
        std::lock_guard lock(mtx_);
        return queue_.size();
    }
    uint64_t played() const {
        std::lock_guard lock(mtx_);
        return played_;
    }

    // The next `frames` frames into `channels` planes, silence where there is nothing. False, and nothing written, when all
    // of it is silence.
    bool take(float* const* planes, uint32_t channels, uint32_t frames) {
        if (!playing()) return false;
        std::lock_guard lock(mtx_);
        uint32_t got = 0;
        while (got < frames && !queue_.empty()) {
            const Item& it = queue_.front();
            const uint32_t left = it.pcm.frames > at_ ? it.pcm.frames - at_ : 0;
            const uint32_t n = std::min(left, frames - got);
            for (uint32_t c = 0; n && c < channels; ++c) {
                // A mono buffer on a node of more channels (one connected without a format) is heard on all of them.
                const uint32_t from = it.pcm.channels == 1 ? 0 : c;
                if (from < it.pcm.channels) it.pcm.read(from, at_, n, planes[c] + got);
                else std::memset(planes[c] + got, 0, n * sizeof(float));
            }
            got += n;
            at_ += n;
            if (at_ < it.pcm.frames) continue;
            at_ = 0;
            if (it.loops && it.pcm.frames) continue;
            const Item done = queue_.front();
            queue_.pop_front();
            if (finished_) finished_(done.owner, done.handler, done.callback_type, true);
        }
        if (got == 0) return false;
        for (uint32_t c = 0; got < frames && c < channels; ++c) std::memset(planes[c] + got, 0, (frames - got) * sizeof(float));
        played_ += got;
        return true;
    }

private:
    void drop_locked(bool call) {
        std::deque<Item> all;
        all.swap(queue_);
        at_ = 0;
        for (const Item& it : all) {
            if (finished_) finished_(it.owner, it.handler, it.callback_type, call);
        }
    }

    mutable PiMutex mtx_;
    std::deque<Item> queue_;
    uint32_t at_ = 0;  // frames of the first buffer already played
    uint64_t played_ = 0;
    std::atomic<bool> playing_{false};
    const Finished finished_;
};

class NodeGraph {
public:
    // An effect asks for its input with `pull(pull_ctx, frames, planes, channels)`: the sound of everything connected to it,
    // written over the planes. It leaves its own sound in `planes`; anything but 0 means there is none.
    using Pull = void (*)(void* pull_ctx, uint32_t frames, float* const* planes, uint32_t channels);
    using Effect = int32_t (*)(void* ctx, uint64_t sample_time, double rate, uint32_t frames, float* const* planes,
                               uint32_t channels, Pull pull, void* pull_ctx);

    void add_player(void* obj, std::shared_ptr<NodeLevel> level, std::shared_ptr<PlayerState> player) {
        std::lock_guard lock(mtx_);
        Node& n = add(obj, Kind::Player, std::move(level));
        n.player = std::move(player);
    }
    void add_mixer(void* obj, std::shared_ptr<NodeLevel> level) {
        std::lock_guard lock(mtx_);
        add(obj, Kind::Mixer, std::move(level));
    }
    void add_effect(void* obj, std::shared_ptr<NodeLevel> level) {
        std::lock_guard lock(mtx_);
        add(obj, Kind::Effect, std::move(level));
    }
    // What an effect does with the sound; without it the sound goes through as it is.
    void set_effect(void* obj, Effect effect, void* ctx) {
        std::lock_guard lock(mtx_);
        if (Node* n = find(obj)) {
            n->effect = effect;
            n->effect_ctx = ctx;
        }
    }
    void forget(void* obj) {
        std::unique_ptr<Node> gone;  // its player lets its buffers go after the lock
        std::lock_guard lock(mtx_);
        const auto it = index_.find(obj);
        if (it == index_.end()) return;
        for (auto& n : nodes_) {
            if (n.get() == it->second) {
                gone = std::move(n);
                n = std::move(nodes_.back());
                nodes_.pop_back();
                break;
            }
        }
        index_.erase(it);
        settle();
    }
    bool has(void* obj) const {
        std::lock_guard lock(mtx_);
        return index_.count(obj) != 0;
    }

    void attach(void* engine, void* obj) {
        std::lock_guard lock(mtx_);
        if (Node* n = find(obj)) n->engine = engine;
        settle();
    }
    void detach(void* obj) {
        std::lock_guard lock(mtx_);
        if (Node* n = find(obj)) {
            n->engine = nullptr;
            n->dest = nullptr;
        }
        cut_inputs(obj);
        settle();
    }
    // `dst` may be a node the graph does not have (the engine's output or main mixer): the end of the chain.
    void connect(void* engine, void* src, void* dst, const GraphFormat& format) {
        std::lock_guard lock(mtx_);
        Node* n = find(src);
        if (!n) return;
        if (!n->engine) n->engine = engine;
        n->dest = dst;
        n->format = format;
        n->format.channels = std::clamp(n->format.channels, 1u, kGraphMaxChannels);
        n->format.labels.resize(n->format.channels, kLblUnknown);
        n->resampler = nullptr;
        settle();
    }
    void disconnect(void* src) {
        std::lock_guard lock(mtx_);
        if (Node* n = find(src)) n->dest = nullptr;
        settle();
    }
    void disconnect_inputs(void* dst) {
        std::lock_guard lock(mtx_);
        cut_inputs(dst);
        settle();
    }
    void set_running(void* engine, bool running) {
        std::lock_guard lock(mtx_);
        const auto it = std::find(running_.begin(), running_.end(), engine);
        if (running && it == running_.end()) running_.push_back(engine);
        if (!running && it != running_.end()) running_.erase(it);
        settle();
    }
    void forget_engine(void* engine) {
        std::lock_guard lock(mtx_);
        for (auto& n : nodes_) {
            if (n->engine != engine) continue;
            n->engine = nullptr;
            n->dest = nullptr;
        }
        running_.erase(std::remove(running_.begin(), running_.end(), engine), running_.end());
        settle();
    }

    // The rate the engine's connections ask for, 0 when none does.
    double rate_of(void* engine) const {
        std::lock_guard lock(mtx_);
        for (const auto& n : nodes_) {
            if (n->engine == engine && n->dest && n->format.rate > 0.0) return n->format.rate;
        }
        return 0.0;
    }
    struct Count {
        size_t players = 0, mixers = 0, effects = 0;
    };
    Count count(void* engine) const {
        std::lock_guard lock(mtx_);
        Count c;
        for (const auto& n : nodes_) {
            if (n->engine != engine) continue;
            ++(n->kind == Kind::Player ? c.players : n->kind == Kind::Mixer ? c.mixers : c.effects);
        }
        return c;
    }
    // The program is ending: what hands played buffers back to it stops (audio_shutdown_for_exit calls this).
    std::atomic<void (*)()> on_exit{nullptr};
    // Something of the graph may be heard. Read before the lock is taken, so that an engine without such nodes pays nothing.
    bool active() const { return active_.load(std::memory_order_acquire); }

    // Adds the graph's sound to `frames` stereo frames.
    void render(float* stereo, uint32_t frames, double rate) {
        std::lock_guard lock(mtx_);
        rate_ = rate;
        while (frames) {
            const uint32_t n = std::min(frames, kGraphSlice);
            out_.assign(2 * kGraphSlice, 0.0f);
            float* const planes[2] = {out_.data(), out_.data() + kGraphSlice};
            mix_inputs(nullptr, n, planes, 2);
            for (uint32_t f = 0; f < n; ++f) {
                stereo[2 * f] += planes[0][f];
                stereo[2 * f + 1] += planes[1][f];
            }
            sample_time_ += n;
            stereo += 2 * n;
            frames -= n;
        }
    }

private:
    enum class Kind : uint8_t { Player, Mixer, Effect };
    struct Route {
        uint16_t from, to;
        float gain;
    };
    struct Node {
        void* obj = nullptr;
        Kind kind = Kind::Player;
        void* engine = nullptr;
        void* dest = nullptr;
        GraphFormat format;
        std::shared_ptr<NodeLevel> level;
        std::shared_ptr<PlayerState> player;
        Effect effect = nullptr;
        void* effect_ctx = nullptr;
        std::vector<float> planes;  // an effect's own
        std::unique_ptr<Resampler> resampler;
        // What settle() found out:
        Node* into = nullptr;                             // the effect this node's sound goes to, nullptr: the output
        std::vector<std::shared_ptr<NodeLevel>> through;  // the mixers on the way
        std::vector<Route> routes;
    };

    Node* find(void* obj) const {
        const auto it = index_.find(obj);
        return it != index_.end() ? it->second : nullptr;
    }
    Node& add(void* obj, Kind kind, std::shared_ptr<NodeLevel> level) {
        Node* n = find(obj);
        if (!n) {
            nodes_.push_back(std::make_unique<Node>());
            n = nodes_.back().get();
            index_[obj] = n;
        }
        n->obj = obj;
        n->kind = kind;
        n->level = std::move(level);
        return *n;
    }
    void cut_inputs(void* dst) {
        for (auto& n : nodes_) {
            if (n->dest == dst) n->dest = nullptr;
        }
    }

    // Which channel goes where. The same channels: each to its own. Otherwise a channel goes to its namesake, and one the
    // other side does not have goes to the left and the right as it does in a stereo mix.
    static std::vector<Route> routes(const GraphFormat& from, const GraphFormat* to) {
        std::vector<Route> r;
        const auto add = [&r](size_t a, size_t b, float g) {
            if (g != 0.0f) r.push_back({static_cast<uint16_t>(a), static_cast<uint16_t>(b), g});
        };
        const bool same = to && to->labels == from.labels;
        size_t left = 0, right = 1;
        for (size_t i = 0; to && i < to->labels.size(); ++i) {
            if (to->labels[i] == kLblLeft || to->labels[i] == kLblHeadphonesLeft) left = i;
            if (to->labels[i] == kLblRight || to->labels[i] == kLblHeadphonesRight) right = i;
        }
        for (size_t c = 0; c < from.channels; ++c) {
            if (same) {
                add(c, c, 1.0f);
                continue;
            }
            const uint32_t label = from.labels[c];
            float gl = 0.0f, gr = 0.0f;
            label_gains(label, from.tag, gl, gr);
            if (to && to->channels == 1) {
                add(c, 0, from.channels == 1 ? 1.0f : 0.5f * (gl + gr));
                continue;
            }
            if (to && label != kLblUnknown) {
                const auto it = std::find(to->labels.begin(), to->labels.end(), label);
                if (it != to->labels.end()) {
                    add(c, static_cast<size_t>(it - to->labels.begin()), 1.0f);
                    continue;
                }
            }
            add(c, left, gl);
            add(c, right, gr);
        }
        return r;
    }

    // Follows every player and effect to where its sound goes: the next effect, or the engine's output.
    void settle() {
        live_.clear();
        for (auto& p : nodes_) {
            Node& n = *p;
            n.into = nullptr;
            n.through.clear();
            n.routes.clear();
            if (n.kind == Kind::Mixer || !n.dest || std::find(running_.begin(), running_.end(), n.engine) == running_.end()) {
                continue;
            }
            bool heard = true;
            void* at = n.dest;
            for (size_t steps = 0;; ++steps) {
                Node* next = find(at);
                if (!next) break;  // the output, or the main mixer in front of it
                if (steps > nodes_.size() || next == &n || !next->dest) {
                    heard = false;  // a mixer or an effect that leads nowhere, or round in a circle
                    break;
                }
                if (next->kind == Kind::Effect) {
                    n.into = next;
                    break;
                }
                n.through.push_back(next->level);
                at = next->dest;
            }
            if (!heard) continue;
            n.routes = routes(n.format, n.into ? &n.into->format : nullptr);
            live_.push_back(&n);
        }
        size_t channels = 2;
        for (const Node* n : live_) channels = std::max<size_t>(channels, n->format.channels);
        scratch_.resize(channels * kGraphSlice);
        out_.resize(2 * kGraphSlice);
        for (Node* n : live_) {
            if (n->kind == Kind::Effect) n->planes.resize(static_cast<size_t>(n->format.channels) * kGraphSlice);
        }
        // Two effects that lead into each other are never reached from the output, so they are never run.
        active_.store(!live_.empty(), std::memory_order_release);
    }

    struct PullContext {
        NodeGraph* graph;
        Node* into;
    };
    static void pull_inputs(void* ctx, uint32_t frames, float* const* planes, uint32_t channels) {
        auto* p = static_cast<PullContext*>(ctx);
        frames = std::min(frames, kGraphSlice);
        for (uint32_t c = 0; c < channels; ++c) std::memset(planes[c], 0, frames * sizeof(float));
        p->graph->mix_inputs(p->into, frames, planes, channels);
    }

    // Adds the sound of everything that goes straight into `into` to the planes. mtx_ is held.
    void mix_inputs(Node* into, uint32_t frames, float* const* planes, uint32_t channels) {
        for (Node* n : live_) {
            if (n->into != into) continue;
            std::array<float*, kGraphMaxChannels> own{};
            float* base = n->kind == Kind::Effect ? n->planes.data() : scratch_.data();
            for (uint32_t c = 0; c < n->format.channels; ++c) own[c] = base + static_cast<size_t>(c) * kGraphSlice;
            if (n->kind == Kind::Player ? !play(*n, own.data(), frames) : !work(*n, own.data(), frames)) continue;
            float gain = n->level->volume.load(std::memory_order_relaxed);
            for (const auto& l : n->through) gain *= l->volume.load(std::memory_order_relaxed);
            const float pan = std::clamp(n->level->pan.load(std::memory_order_relaxed), -1.0f, 1.0f);
            for (const Route& r : n->routes) {
                if (r.to >= channels) continue;
                float g = r.gain * gain;
                if (pan != 0.0f && r.to < 2) g *= r.to == 0 ? std::min(1.0f, 1.0f - pan) : std::min(1.0f, 1.0f + pan);
                if (g == 0.0f) continue;
                const float* in = own[r.from];
                float* out = planes[r.to];
                for (uint32_t f = 0; f < frames; ++f) out[f] += in[f] * g;
            }
        }
    }
    bool play(Node& n, float* const* planes, uint32_t frames) {
        const double step = n.format.rate > 0.0 && rate_ > 0.0 ? n.format.rate / rate_ : 1.0;
        if (step == 1.0) return n.player->take(planes, n.format.channels, frames);
        if (!n.resampler) {
            n.resampler = std::make_unique<Resampler>();
            n.resampler->init(n.format.channels);
        }
        if (!n.player->playing()) return false;
        while (const uint32_t need = n.resampler->frames_needed(frames, step)) {
            const uint32_t part = std::min(need, kGraphSlice);
            std::array<float*, kGraphMaxChannels> space{};
            for (uint32_t c = 0; c < n.format.channels; ++c) space[c] = n.resampler->space(c, part);
            if (!n.player->take(space.data(), n.format.channels, part)) {
                for (uint32_t c = 0; c < n.format.channels; ++c) std::memset(space[c], 0, part * sizeof(float));
            }
            n.resampler->commit(part);
        }
        const uint32_t got = n.resampler->pull(planes, frames, step);
        for (uint32_t c = 0; c < n.format.channels; ++c) std::memset(planes[c] + got, 0, (frames - got) * sizeof(float));
        return true;
    }
    bool work(Node& n, float* const* planes, uint32_t frames) {
        PullContext ctx{this, &n};
        if (!n.effect) {
            pull_inputs(&ctx, frames, planes, n.format.channels);
            return true;
        }
        for (uint32_t c = 0; c < n.format.channels; ++c) std::memset(planes[c], 0, frames * sizeof(float));
        return n.effect(n.effect_ctx, sample_time_, rate_, frames, planes, n.format.channels, &pull_inputs, &ctx) == 0;
    }

    mutable PiMutex mtx_;
    std::vector<std::unique_ptr<Node>> nodes_;
    std::unordered_map<void*, Node*> index_;
    std::vector<void*> running_;
    std::vector<Node*> live_;
    std::vector<float> scratch_, out_;
    double rate_ = 48000.0;
    uint64_t sample_time_ = 0;
    std::atomic<bool> active_{false};
};

// The one graph of the process: a node belongs to one engine at a time, and all engines play into one stream.
inline NodeGraph& node_graph() {
    static NodeGraph* const g = new NodeGraph;  // never destroyed: the audio thread may outlive main()
    return *g;
}

}  // namespace machlator::audio
