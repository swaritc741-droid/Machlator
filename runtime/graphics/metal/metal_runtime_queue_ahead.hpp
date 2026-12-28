#pragma once
// Work of a second MTLCommandQueue that the CPU waits for, in front of a frame that is committed and not begun.
// Device-free: tests/test_metal_logic/queue_ahead_test.cpp. The runtime's side: metal_runtime_submit_queue_ahead.inl.
//
// Two MTLCommandQueues of a Mac run beside each other: without an event between them neither waits for the other. Here both
// go into the one Vulkan queue, in the order of -commit. Death Stranding (2026-12-26) commits a frame of some forty command
// buffers at once; then, while the GPU is at it, its main thread commits the culling of the next frame to a queue of its own,
// half a millisecond of compute work, waits for that on the CPU and only then encodes the next frame. The culling stood
// behind the whole frame before: the main thread waited 10 to 13 ms, was late with the next frame, and the GPU had nothing
// to do for 3 to 4 ms of every frame.
//
// So the GPU gets a frame piece by piece: as much as keeps it busy for a while (kWorkNs), the rest as it gets on. A command
// buffer of the other queue then has only that piece in front of it. Nothing else changes its place: all other command
// buffers keep the order of -commit, whichever queue they come from.
//
// This is done only while such command buffers come (armed()), and only they go in front (Commit::alone): compute work
// without textures, whose end a shared event tells.
//
// The first run in which it acted (174427, 0.6.31) got half of that: the culling still took 10 ms. The game calls
// -waitUntilCompleted once a frame for a command buffer that is long done, and each such call let everything held go
// (let_go() now looks whether that one is held).
//
// In the next one (195350, 0.6.35) the share had grown to 8 - 11 ms, and the culling took 6.6 - 10.4 ms: every pause of the
// GPU made it 1 ms larger, and there were two to five of them in ten seconds, 0.01 ms a frame. Now the pauses have to cost
// something before the share grows (kDryMuchNs), and it starts with half as much.
//
// Short command buffers that go one behind the other are one vkQueueSubmit (together()). The GPU is not told of the end of one
// of them before the last is done, so whatever the CPU waits for is the last of its submission (Commit::joins).

#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>
#include <utility>

namespace machlator::gfx::metal {

class QueueAhead {
public:
    static constexpr int64_t kWorkNs = 2'000'000;        // the GPU has that much to do, by what it took a frame ago ...
    static constexpr int64_t kBehindNs = 500'000;        // ... and that much of it behind the submission that runs ...
    static constexpr size_t kLeast = 2;                  // ... which is not the only one
    static constexpr int64_t kWorkStepNs = 500'000;      // more work when that was not enough
    static constexpr int64_t kWorkMostNs = 6'000'000;
    static constexpr int64_t kDryNs = 200'000;           // a pause of the GPU that counts,
    static constexpr int64_t kDryCapNs = 1'000'000;      // ... for no more than this: a hitch says nothing about the share
    static constexpr int64_t kLookNs = 500'000'000;      // so often the pauses are added up:
    static constexpr int64_t kDryMuchNs = 4'000'000;     // ... from this sum on the share was not enough
    static constexpr int64_t kCalmNs = 2'000'000'000;    // a step less again after so long without that
    static constexpr int64_t kTogetherNs = 1'000'000;    // one submission: so much work at the most, if it is more than one
    static constexpr size_t kTogetherMost = 8;           // ... command buffer, and so many of them
    static constexpr uint32_t kArmAfter = 8;             // so many command buffers of the other queue in a row ...
    static constexpr int64_t kArmedForNs = 250'000'000;  // ... none of them later than this after the one before

    struct Commit {
        void* cb = nullptr;
        const void* queue = nullptr;
        bool alone = false;     // it could run beside anything else (see above)
        bool renders = false;   // it draws or presents: its queue is the one frames are drawn in
        bool presents = false;
        bool joins = false;     // nobody waits for it in particular: the next one may be in its submission
    };
    struct Held {
        void* cb = nullptr;
        const void* queue = nullptr;
        bool presents = false, joins = false, apart = false;
        int64_t since = 0;
        uint64_t ticket = 0;  // of a present: its number among the held ones
    };

    // -commit. True: it stands behind what is held, or because the GPU has enough to do; hold() it. `on`: holding is allowed.
    // `apart`: it is one of the other queue's.
    bool stands(const Commit& c, bool on, int64_t now, bool* apart) {
        if (c.renders) frame_queue_ = c.queue;
        *apart = is_apart(c);
        if (*apart) {
            if (now - last_apart_ > kArmedForNs) in_row_ = 0;
            last_apart_ = now;
            if (in_row_ < kArmAfter) ++in_row_;
            return std::any_of(held_.begin(), held_.end(), [&c](const Held& h) { return h.queue == c.queue; });
        }
        return !held_.empty() || (on && armed(now) && !room());
    }
    // Returns the ticket of a present, 0 for any other.
    uint64_t hold(const Commit& c, int64_t now) {
        held_.push_back({c.cb, c.queue, c.presents, c.joins && !c.presents, is_apart(c), now, c.presents ? ++tickets_ : 0});
        return held_.back().ticket;
    }
    // The ticket of the last present that is held; 0: none.
    uint64_t last_present() const {
        for (auto it = held_.rbegin(); it != held_.rend(); ++it) {
            if (it->presents) return it->ticket;
        }
        return 0;
    }

    // The held one that may go now; nullptr: none. It stays in its place until gone(): what is committed meanwhile goes
    // behind it. `all`: hold nothing any more.
    const Held* next(bool all, int64_t now) const {
        if (held_.empty()) return nullptr;
        return all || urgent_ != 0 || !armed(now) || room() ? &held_.front() : nullptr;
    }
    // So many of the held ones, that one first, go as one submission (1: it goes alone). What is not known to be short goes
    // alone; an urgent one is the last of its submission.
    size_t together() const {
        size_t n = 0, at = at_;
        int64_t sum = 0;
        while (n < held_.size() && n < kTogetherMost && (n == 0 || urgent_ == 0 || n < urgent_)) {
            const Held& h = held_[n];
            const int64_t expect = expected(h.apart, at);
            if (n != 0 && (expect == 0 || sum + expect > kTogetherNs)) break;
            sum += expect;
            if (!h.apart) at = h.presents ? 0 : at + 1;
            ++n;
            if (!h.joins || expect == 0) break;
        }
        return std::max<size_t>(n, 1);
    }
    const Held& held(size_t i) const { return held_[i]; }
    void gone() {
        held_.pop_front();
        if (urgent_ != 0) --urgent_;
    }
    // The CPU waits for `cb`: it goes now, with what stands before it; what stands behind it stays. False: it is not held.
    bool let_go(const void* cb) {
        const auto it = std::find_if(held_.begin(), held_.end(), [cb](const Held& h) { return h.cb == cb; });
        if (it == held_.end()) return false;
        urgent_ = std::max(urgent_, static_cast<size_t>(it - held_.begin()) + 1);
        return true;
    }

    bool empty() const { return held_.empty(); }
    size_t size() const { return held_.size(); }
    bool holds(const void* cb) const {
        return std::any_of(held_.begin(), held_.end(), [cb](const Held& h) { return h.cb == cb; });
    }
    bool armed(int64_t now) const { return in_row_ >= kArmAfter && now - last_apart_ <= kArmedForNs; }

    // A command buffer went into the Vulkan queue, in the order of their numbers. `goes_on`: the next one is in the same
    // submission.
    void submitted(uint64_t seq, bool apart, bool presents, int64_t now, bool goes_on = false) {
        if (dry_since_ != 0) {
            const int64_t dry = now - std::exchange(dry_since_, 0);
            if (dry > kDryNs) {
                ++dry_n_;
                dry_ns_ += dry;
                dry_look_ns_ += std::min(dry, kDryCapNs);
            }
        }
        if (now - look_since_ > kLookNs) {
            if (dry_look_ns_ >= kDryMuchNs) {
                work_ns_ = std::min(work_ns_ + kWorkStepNs, kWorkMostNs);
                calm_since_ = now;
            } else if (work_ns_ > kWorkNs && now - calm_since_ > kCalmNs) {
                work_ns_ = std::max(work_ns_ - kWorkStepNs, kWorkNs);
                calm_since_ = now;
            }
            dry_look_ns_ = 0;
            look_since_ = now;
        }
        const Flying f{seq, apart ? kApart : at_, expected(apart, at_), goes_on};
        if (!apart) at_ = presents ? 0 : at_ + 1;
        flying_.push_back(f);
        flying_ns_ += f.expect;
        if (!goes_on) ++submissions_;
    }
    // The GPU finished it; it ran for `ran_ns` (< 0: not known). With the first one of a submission all of it is done.
    void finished(uint64_t seq, int64_t ran_ns, int64_t now) {
        bool any = false;
        while (!flying_.empty() && flying_.front().seq <= seq) {
            const size_t n = first_submission();
            int64_t sum = 0;
            for (size_t i = 0; i < n; ++i) sum += flying_[i].expect;
            const bool timed = flying_.front().seq == seq && ran_ns >= 0;
            for (size_t i = 0; i < n; ++i) {
                const Flying f = flying_.front();
                if (!f.goes_on) --submissions_;
                flying_.pop_front();
                flying_ns_ -= f.expect;
                if (!timed) continue;
                // Its part of the time, as the parts were a frame ago.
                const int64_t ran = n == 1 ? ran_ns
                                    : sum == 0 ? ran_ns / static_cast<int64_t>(n)
                                               : static_cast<int64_t>(static_cast<double>(ran_ns) * static_cast<double>(f.expect) /
                                                                      static_cast<double>(sum));
                // Half of it from the frame before: a frame with one command buffer more or less moves all places by one.
                int64_t* const t = f.at == kApart ? &apart_ns_ : f.at < kPlaces ? &times_[f.at] : nullptr;
                if (t) *t = *t == 0 ? ran : (*t + ran) / 2;
            }
            any = true;
        }
        if (any && flying_.empty() && !held_.empty()) dry_since_ = now;
    }
    // May the GPU have another one?
    bool room() const {
        if (submissions_ < kLeast || flying_ns_ < work_ns_) return true;
        int64_t behind = flying_ns_;
        for (size_t i = 0, n = first_submission(); i < n; ++i) behind -= flying_[i].expect;
        return behind < kBehindNs;
    }

    int64_t work_ns() const { return work_ns_; }
    // What the GPU was given and has not finished, by what it took a frame ago. What runs counts as a whole.
    int64_t flying_ns() const { return flying_ns_; }
    // The pauses the GPU made while something was held, since the last call.
    uint64_t take_dry(int64_t* ns) {
        *ns = std::exchange(dry_ns_, 0);
        return std::exchange(dry_n_, 0);
    }

private:
    static constexpr size_t kPlaces = 512, kApart = ~size_t{0};
    struct Flying {
        uint64_t seq;
        size_t at;  // its place in its frame
        int64_t expect;
        bool goes_on;
    };

    bool is_apart(const Commit& c) const { return c.alone && frame_queue_ && c.queue != frame_queue_; }
    int64_t expected(bool apart, size_t at) const { return apart ? apart_ns_ : at < kPlaces ? times_[at] : 0; }
    // How many of flying_ are the submission that runs.
    size_t first_submission() const {
        size_t n = 0;
        while (n < flying_.size() && flying_[n].goes_on) ++n;
        return std::min(n + 1, flying_.size());
    }

    std::deque<Held> held_;
    std::deque<Flying> flying_;
    std::array<int64_t, kPlaces> times_{};  // what the command buffer at this place of a frame took
    int64_t apart_ns_ = 0, flying_ns_ = 0, work_ns_ = kWorkNs;
    size_t at_ = 0, submissions_ = 0;
    const void* frame_queue_ = nullptr;
    int64_t last_apart_ = 0;
    uint32_t in_row_ = 0;
    uint64_t tickets_ = 0;
    size_t urgent_ = 0;  // so many of the held ones go at once (let_go)
    int64_t dry_since_ = 0, dry_ns_ = 0, dry_look_ns_ = 0, look_since_ = 0, calm_since_ = 0;
    uint64_t dry_n_ = 0;
};

}  // namespace machlator::gfx::metal
