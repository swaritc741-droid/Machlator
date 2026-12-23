#pragma once

// When the thermal guard holds the game to 30 fps, from the system's thermal forecast alone (1.0 = the phone throttles).
//
// Up to 0.5.76 it did at 0.90, whatever the forecast was doing. Super Mario Odyssey (2026-12-22, log 205946) played at 60 fps
// with the forecast between 0.89 and 0.90 for 50 seconds, the GPU half idle, and was cut to 30 fps there. In the runs that
// did overheat later it went through 0.90 on its way up: 0.03 to 0.09 in half a minute (six logs of 2026-12-09, 12-20 and
// 12-22). So from 0.90 the guard asks where the forecast will be in a minute, and from 0.94 it no longer asks.
//
// This part decides; it knows no Android (tests/test_metal_logic/heat_hold_test.cpp).

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace machlator::gfx::metal {

class HeatHold {
public:
    static constexpr float kWatch = 0.90f;    // from here on, if it goes on rising
    static constexpr float kAlways = 0.94f;   // from here on in any case
    static constexpr float kSoon = 0.96f;     // "goes on rising": it would be here in a minute
    static constexpr float kRelease = 0.75f;  // well below, so that it does not come and go
    static constexpr int64_t kSec = 1'000'000'000;
    static constexpr int64_t kEvery = 2 * kSec;  // between two looks
    // The rise is the smaller one of the last half minute and the last minute. The first alone takes a waver of 0.02 for a
    // rise, the second alone the minute in which a game warms the phone up to where it then stays.
    static constexpr int64_t kShort = 30 * kSec, kLong = 60 * kSec;

    bool held() const { return held_; }
    // What the forecast rises by in a minute, as the last look saw it; 0 while too little has been seen.
    float rise() const { return rise_; }

    // A look at the forecast (NaN: the phone gives none now). True: the hold began or ended.
    bool look(int64_t now, float forecast) {
        if (std::isnan(forecast)) return false;
        if (n_ != 0 && now - seen(n_ - 1).at > kShort) n_ = 0;  // no frames meanwhile: the phone is in another state
        rise_ = 0.0f;
        if (float by = 0.0f; rise_over(now, forecast, kShort, by)) {
            rise_ = by;
            if (rise_over(now, forecast, kLong, by)) rise_ = std::min(rise_, by);
        }
        ring_[at_] = {now, forecast};
        at_ = (at_ + 1) % kSeen;
        if (n_ < kSeen) ++n_;
        const bool was = held_;
        if (held_) {
            held_ = forecast > kRelease;
        } else {
            held_ = forecast >= kAlways || (forecast >= kWatch && forecast + rise_ >= kSoon);
        }
        return held_ != was;
    }

    // The player switched the guard off. What it has seen stays.
    void let_go() { held_ = false; }

private:
    struct Seen {
        int64_t at = 0;
        float forecast = 0.0f;
    };
    const Seen& seen(size_t i) const { return ring_[(at_ + kSeen - n_ + i) % kSeen]; }  // 0 = the oldest

    // Per minute, since the oldest look at most `back` ago. False: what was seen does not go back that far.
    bool rise_over(int64_t now, float forecast, int64_t back, float& by) const {
        for (size_t i = 0; i < n_; ++i) {
            const int64_t age = now - seen(i).at;
            if (age > back) continue;
            if (age < back - 2 * kEvery) return false;
            by = (forecast - seen(i).forecast) * (static_cast<float>(60 * kSec) / static_cast<float>(age));
            return true;
        }
        return false;
    }

    static constexpr size_t kSeen = 32;  // a little over a minute
    std::array<Seen, kSeen> ring_{};
    size_t at_ = 0, n_ = 0;
    float rise_ = 0.0f;
    bool held_ = false;
};

}  // namespace machlator::gfx::metal
