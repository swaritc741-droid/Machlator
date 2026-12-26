// When the frames of the runtime's own frame generation (FSR 3.1 / LSFG at present) go to the display: how far apart the
// presents of one game frame lie, and when each of them may go out; the same for ordinary frames under a frame rate limit
// (EvenGrid), and a limit held at the present (PresentGrid, HeldPresents). No Vulkan and no clock here, so
// tests/test_metal_logic runs it on a PC against a model of game, GPU and display; metal_runtime_submit_commit.inl and
// metal_runtime_submit_completion.inl use it.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <utility>
#include <vector>

#include "../../frameworks/vsync_pacer.hpp"

namespace machlator::gfx::metal {

// The step between the presents of a game frame, from the game's own pace. Presenting thread only.
//
// The step is a whole number of display refreshes: k of them, where a game frame of `parts` presents takes about k * parts
// or more; the rest of the period falls before the next game frame's first present, which goes out when it is ready (why:
// game_fg::present_step_ns). Every present is on screen equally long only when nothing is left over, so a game a little
// faster than that (kHold refreshes a frame) is held to it: 60 even frames a second look better than 72 uneven ones.
//
// Two things kept the step too long until 0.4.19 (Control, log 145528, 2026-12-16: limit 40 fps, 28 presents a second
// instead of 80, "game frame 85.6 ms, step 41.7 ms"):
//   * the period was measured between game frames that had a generated frame. One left out (no swapchain image in time)
//     made the period twice as long, the step longer, the images scarcer and more frames left out. Every game frame counts
//     here (game_frame), with or without a generated one;
//   * a step that is too long holds the game back itself, and the period measured is then the pacer's own, so it never came
//     down again. While the game waits for the pacer or for swapchain images, the step follows what its frame needs.
class PairStep {
public:
    // A game frame was committed at `now` (ns) and is shown as `parts` frames on a display that refreshes every `vsync` ns;
    // since the last one the game waited `blocked` ns for the pacer and for swapchain images. `need`: what a frame of the
    // game takes without them, the longest of its GPU work, its CPU work and a frame rate limit (the wait runs beside the
    // GPU's work, so the period less the wait is too short for it). Returns the step, 0 while nothing is known.
    int64_t game_frame(int64_t now, uint32_t parts, int64_t vsync, int64_t blocked, int64_t need) {
        const int64_t dt = last_ ? now - last_ : 0;
        last_ = now;
        if (dt <= 0 || dt > kGapNs) {  // the first frame, or a gap (loading, pause): measure again
            seen_ = 0;
            k_ = 0;
            period_ = free_ = 0.0;
        } else if (dt >= kSameFrameNs) {
            // The median of the last few: one long frame (a chain being built, a shader) does not set the step.
            const size_t i = seen_++ % kMedian;
            all_[i] = static_cast<double>(dt);
            own_[i] = static_cast<double>(blocked > kNoWaitNs ? std::clamp(need, std::max<int64_t>(0, dt - blocked), dt) : dt);
            const size_t n = std::min<size_t>(seen_, kMedian);
            const double all = median(all_, n), own = median(own_, n);
            const bool settled = seen_ > kMedian;
            period_ = settled ? period_ + (all - period_) * 0.15 : all;
            free_ = settled ? free_ + (own - free_) * 0.15 : own;
        }
        if (period_ <= 0.0) return 0;
        parts = std::max(1u, parts);
        if (vsync < kVsyncMinNs || vsync > kVsyncMaxNs) return static_cast<int64_t>(period_ / parts);
        const double x = free_ / static_cast<double>(vsync), p = static_cast<double>(parts);
        if (vsync_far(vsync)) k_ = 0;
        if (k_ <= 0 || x >= p * (k_ + 1) - kHold || x < p * k_ - kHold - 0.5) {
            k_ = std::max(1, static_cast<int>((x + kHold) / p));
        }
        vsync_ = vsync;
        // A present a refresh leaves the display no refresh to spare: a frame that lies waiting once lies there for good,
        // also with a game that needs just as long (a limit of 30 on a 60 Hz panel). Such a game counts as held too.
        held_ = x < p * k_ + (k_ == 1 ? 0.15 : -0.15);
        return k_ * vsync;
    }
    // The presents of a game frame take longer than the game would: it waits for them (pair_slot).
    bool held() const { return held_; }
    // Between two commits of game frames, as they come (with the waiting for images in it); 0 = not measured yet.
    int64_t period_ns() const { return static_cast<int64_t>(period_); }
    // What a game frame needs, as far as it is known: the period without the waits. The step follows this one.
    int64_t need_ns() const { return static_cast<int64_t>(free_); }

private:
    static constexpr int64_t kGapNs = 250'000'000, kSameFrameNs = 2'000'000, kNoWaitNs = 500'000;
    static constexpr int64_t kVsyncMinNs = 2'000'000, kVsyncMaxNs = 42'000'000;
    static constexpr size_t kMedian = 5;
    static constexpr double kHold = 0.7;  // refreshes a game frame may be drawn out by, for an even picture

    static double median(std::array<double, kMedian> v, size_t n) {  // a copy: sorted here
        std::sort(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(n));
        return v[(n - 1) / 2];
    }
    // The panel's refresh is an estimate that moves by some ns; another display mode is not.
    bool vsync_far(int64_t v) const { return std::llabs(v - vsync_) * 50 > v; }

    int64_t last_ = 0, vsync_ = 0;
    size_t seen_ = 0;
    std::array<double, kMedian> all_{}, own_{};
    double period_ = 0.0, free_ = 0.0;
    int k_ = 0;
    bool held_ = false;
};

// When a present whose frame was finished at `ready` goes out, the previous one having gone out at `last` (0 = none).
// `first`: the first present of its game frame. One that has to wait for its slot though it is ready shows that the frames
// queue up behind the display's beat, and every later frame is shown that much later: with a game held to exactly two
// steps a frame nothing ever took this queue down (RE Village at 30 fps, log 144911: commit to screen 56 ms instead of
// about 35). Its slot is moved forward a little each time until only `keep` of the wait is left, which still evens out
// frames that finish early or late. `held` (PairStep::held): the wait is what holds the game to the display's beat.
inline int64_t pair_slot(int64_t ready, int64_t last, int64_t step, bool first, bool held, int64_t keep) {
    if (last == 0 || step <= 0) return ready;
    const int64_t slot = last + step;
    const int64_t wait = slot - ready;
    if (wait <= 0) return ready;
    if (!first || held || wait <= keep) return slot;
    return slot - std::min(wait - keep, step / 8);
}

// A held game starts its next frame later by the time its finished frames would otherwise lie waiting for their slots: the
// picture is as even, and what the player does reaches the screen a frame sooner. The delay is learned from the waits.
// A present waits a step at most, because the one before it went out just then. With a present a refresh the step is no
// longer than `keep` (one refresh), so until 2026-12-23 a queue was never seen there: RE Village at 30 + 30 on a 60 Hz panel
// (log 034901) had every present ready 16.5 ms early and sent 50 ms after its commit, against 29 to 38 without the
// queue. So a wait of more than three quarters of the step counts as one.
class HeldStart {
public:
    // `wait`: how long the last game frame's first present waited for its slot. Returns how long to sleep now.
    int64_t delay(bool held, int64_t wait, int64_t step, int64_t keep) {
        if (!held) return delay_ = 0;
        keep = std::min(keep, step * 3 / 4);
        delay_ = std::clamp<int64_t>(delay_ + (wait - keep) / 4, 0, 2 * step);
        return delay_;
    }

private:
    int64_t delay_ = 0;
};

// A frame rate limit held where the pictures go out, not where the next one is asked for: when a picture finished at `ready`
// may be presented. The limiter's grid (vsync::limit_slot): the next ones make a late picture's delay up, one frame's worth
// at most.
class PresentGrid {
public:
    int64_t slot(int64_t ready, int64_t period) {  // period 0: not held
        if (period <= 0) {
            last_ = 0;
            return ready;
        }
        // The panel's period is an estimate that moves by some ns: not a new limit.
        if (last_ == 0 || std::llabs(period - period_) * 50 > period || ready - last_ > 4 * period) {
            period_ = period;
            return last_ = ready;
        }
        last_ = frameworks::vsync::limit_slot(last_, period, ready, period);
        return std::max(last_, ready);
    }

private:
    int64_t last_ = 0, period_ = 0;
};

// The pictures committed and not presented yet while the limit is held at the present, by the submission that shows them.
// The game hears that a picture was shown (its drawables' presented handlers) once both the GPU and the present are done with
// it, whichever comes last: completed() keeps a drawable for shown(), or says that its turn is now. The caller locks.
class HeldPresents {
public:
    void expect(uint64_t seq) { waiting_.push_back({seq, {}}); }
    size_t waiting() const { return waiting_.size(); }
    // The GPU finished submission `seq`. True: `drawable` is kept until its picture was presented.
    bool completed(uint64_t seq, void* drawable) {
        for (Entry& e : waiting_) {
            if (e.seq != seq) continue;
            e.drawables.push_back(drawable);
            return true;
        }
        return false;
    }
    // The picture of submission `seq` was presented, or never will be. Returns the drawables kept for it.
    std::vector<void*> shown(uint64_t seq) {
        std::vector<void*> kept;
        for (size_t i = 0; i < waiting_.size(); ++i) {
            if (waiting_[i].seq != seq) continue;
            kept = std::move(waiting_[i].drawables);
            waiting_.erase(waiting_.begin() + static_cast<std::ptrdiff_t>(i));
            break;
        }
        return kept;
    }

private:
    struct Entry {
        uint64_t seq;
        std::vector<void*> drawables;
    };
    std::vector<Entry> waiting_;  // two or three at most
};

// When an ordinary present goes out under a frame rate limit (MACHLATOR_EVEN_PRESENTS). The limit makes the game's frames
// start evenly; they are finished now earlier, now later, and shown at once some stay on screen for a refresh too few or too
// many (phone logs, limits of 30 and 60 on 120 Hz panels: 68 - 90 % stay for the usual number).
// Here a frame goes out on a grid of the limit's period that lies as late as most frames need. The few worst of the last
// kWindow do not move it: such a frame goes out as soon as it is finished and the next one is on the grid again (with
// vsync::ShownGrid, which waits for the latest frame of all, one long frame in a hundred makes every picture 25 ms older).
// No grid while the finish times are spread over more than a refresh and a quarter: a game slower than its limit is shown
// as it comes.
class EvenGrid {
public:
    // The frame is finished at `now`; period: the limit in whole refreshes; refresh: the panel's (0 = not known). Returns
    // when it goes out. All ns.
    int64_t slot(int64_t now, int64_t period, int64_t refresh) {
        const int64_t away = std::llabs(now - last_);
        if (last_ == 0 || refresh <= 0 || std::llabs(period - period_) * 50 > period || away > 4 * period) {
            period_ = period;  // the first one, another limit, a pause
            seen_ = 0;
            on_ = false;
            return last_ = now;
        }
        last_ += period;
        off_[seen_++ % kWindow] = now - last_;
        if (seen_ % kLook == 0) look(refresh);
        return on_ ? std::max(now, last_) : now;
    }
    void reset() { last_ = 0; }

private:
    static constexpr size_t kWindow = 32, kLook = 8, kWorst = 6;  // one frame in kWorst may be later than the grid

    void look(int64_t refresh) {
        const size_t n = std::min(seen_, kWindow);
        std::array<int64_t, kWindow> s = off_;
        std::sort(s.begin(), s.begin() + static_cast<std::ptrdiff_t>(n));
        const int64_t late = s[n - 1 - n / kWorst], middle = s[n / 2];
        const bool was = std::exchange(on_, late - middle <= refresh * 5 / 4);
        const int64_t move = on_ ? late + refresh / 32 : middle;
        // Later as soon as it is needed, earlier only by most of a refresh: each move is a picture that stays too long or
        // too short (in the test's model smaller steps gain 0 - 2.5 ms and lose up to 5 points of evenness).
        if (on_ && was && move <= 0 && move > -refresh * 3 / 4) return;
        last_ += move;
        for (int64_t& o : off_) o -= move;
    }

    std::array<int64_t, kWindow> off_{};  // when the last frames were finished, against the grid
    int64_t last_ = 0, period_ = 0;
    size_t seen_ = 0;
    bool on_ = false;
};

}  // namespace machlator::gfx::metal
