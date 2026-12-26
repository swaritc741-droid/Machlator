#pragma once

// Which shader the driver compiles next, of those the game has made and draws nothing with yet.
//
// Hogwarts Legacy in nxnative hands over 3067 of the 3654 shaders of a run within its first 30 seconds, before its menu, and
// draws with them minutes later: the driver compiled each at the first draw that needed it, 761 shaders in 198 s of its
// time, and the pictures waited (log 20261223_033442). What Turnip compiles for a part of a pipeline depends on the shader
// and the layout, not on the pass (tu_hash_shaders), so it can be done as soon as the shader is there: the part is then in
// the driver's cache.
//
// The newest first: the place the player goes to. A generator puts several functions into one source, and the program makes
// some of them for cases that hardly come (a capture, a draw without pixels). So a function whose name no pipeline has had
// goes behind the others, and once enough pipelines are there it is left alone, until one has its name.
// No Vulkan here, so tests/test_metal_logic runs it on a PC.

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace machlator::gfx::metal {

class ShadersAhead {
public:
    static constexpr uint64_t kTold = 64;  // shaders of pipelines seen: from then on a name none of them had is left alone

    struct Next {
        void* fn = nullptr;    // as offered
        std::string key;
        bool needless = false;  // a pipeline has it by now: only to be let go
    };
    struct Used {
        bool ahead = false;    // it was compiled ahead
        size_t to_do = 0;      // so many left alone until now are worth compiling: next() is to be called for them
    };
    struct Counts {
        size_t put_off = 0;  // jobs owed
        size_t waiting = 0, left = 0;  // left: of the waiting ones, those next() does not give now
        uint64_t used_ahead = 0, used_first = 0;  // shaders of pipelines: compiled ahead, or not in time
    };

    // The game made a function: `key` names its shader, `name` is the function's. True: it is kept here until next() gives it.
    bool offer(const std::string& key, const std::string& name, void* fn) {
        std::lock_guard lock(mtx_);
        if (!shaders_.emplace(key, State::kWaits).second) return false;
        names_[name].waiting.push_back({fn, key, ++count_});
        return true;
    }

    // One to compile now; false: none.
    bool next(Next& out) {
        std::lock_guard lock(mtx_);
        Name* best = nullptr;
        for (auto& [name, n] : names_) {
            if (n.waiting.empty() || (!n.used && told_ >= kTold)) continue;
            if (!best || n.used > best->used || (n.used == best->used && n.waiting.back().at > best->waiting.back().at)) best = &n;
        }
        if (!best) return false;
        Item item = std::move(best->waiting.back());
        best->waiting.pop_back();
        State& s = shaders_[item.key];
        out = {item.fn, std::move(item.key), s != State::kWaits};
        if (s == State::kWaits) s = State::kBegun;
        return true;
    }

    // A job for one shader found too little memory: every shader keeps its place, and the job is owed.
    void put_off() {
        std::lock_guard lock(mtx_);
        ++put_off_;
    }
    // The jobs owed, to be queued again now. `enough` says whether there is memory; it is asked at most once a second.
    template <class Enough>
    size_t take_up(int64_t now_ns, Enough&& enough) {
        {
            std::lock_guard lock(mtx_);
            if (put_off_ == 0 || now_ns < ask_at_) return 0;
            ask_at_ = now_ns + 1'000'000'000;
        }
        if (!enough()) return 0;
        std::lock_guard lock(mtx_);
        return std::exchange(put_off_, 0);
    }

    // next()'s was compiled.
    void done(const std::string& key) {
        std::lock_guard lock(mtx_);
        State& s = shaders_[key];
        if (s == State::kBegun) s = State::kDone;
    }

    // A pipeline is about to be made with this shader.
    Used used(const std::string& key, const std::string& name) {
        std::lock_guard lock(mtx_);
        ++told_;
        Used r;
        const auto [it, fresh] = shaders_.emplace(key, State::kUsed);
        if (fresh || it->second != State::kUsed) {
            r.ahead = !fresh && it->second == State::kDone;
            ++(r.ahead ? used_ahead_ : used_first_);
            it->second = State::kUsed;
        }
        Name& n = names_[name];
        if (!n.used) {
            n.used = true;
            r.to_do = n.waiting.size();
        }
        return r;
    }

    Counts counts() const {
        std::lock_guard lock(mtx_);
        Counts c;
        for (const auto& [name, n] : names_) {
            c.waiting += n.waiting.size();
            if (!n.used && told_ >= kTold) c.left += n.waiting.size();
        }
        c.put_off = put_off_;
        c.used_ahead = used_ahead_;
        c.used_first = used_first_;
        return c;
    }

private:
    enum class State : uint8_t { kWaits, kBegun, kDone, kUsed };
    struct Item {
        void* fn;
        std::string key;
        uint64_t at;
    };
    struct Name {
        bool used = false;
        std::vector<Item> waiting;  // the newest last
    };
    mutable std::mutex mtx_;
    std::unordered_map<std::string, State> shaders_;
    std::unordered_map<std::string, Name> names_;
    size_t put_off_ = 0;
    int64_t ask_at_ = 0;
    uint64_t count_ = 0, told_ = 0, used_ahead_ = 0, used_first_ = 0;
};

// How many shaders are compiled ahead at once: two while the phone is cool, one from a warm one on and for a while after.
//
// They were built by every free thread until the hottest place of the chip was hot, then one at a time with rests, until it
// had cooled down two seconds later, and then by all again: four cores at 3.3 - 3.7 GHz, the two fastest among them, and the
// chip between 81 and 107 C for two minutes (Hogwarts Legacy, log 20261224_010618). All of it was 108 s of work in 110 s,
// which one core does without a stop, at a clock that takes a fraction of the energy; and no picture waits for it.
class AheadCrowd {
public:
    static constexpr int kWarmLevel = 2;                   // compile_gov's level
    static constexpr int64_t kStayNs = 10'000'000'000;     // the chip cools down faster than the phone does
    uint32_t most(int level, int64_t now) {
        if (level >= kWarmLevel) warm_until_ = now + kStayNs;
        return now < warm_until_ ? 1 : 2;
    }

private:
    int64_t warm_until_ = 0;
};

}  // namespace machlator::gfx::metal
