#pragma once
// The game's sound while its screen is hidden (the player is in another app, or the phone's screen is off). Every sound
// output of the runtime asks here: the three AAudio callbacks of audio_shim.cpp and the movies' own stream (av_media.cpp).

#include <atomic>
#include <cstdint>
#include <mutex>

namespace machlator::audio {

enum class HiddenSound : uint8_t {
    kHeard,  // the screen is shown
    // The game goes on: its sound is taken from it as always, at the device's pace, and what plays is silence. Its sound
    // engine notices nothing (one whose output stops while the game still sends it orders fills up and waits).
    kMuted,
    // The game stands still, and its sound with it: nothing is taken from it, and it goes on where it stopped.
    kHeld,
};

inline std::atomic<HiddenSound> g_hidden_sound{HiddenSound::kHeard};
inline HiddenSound hidden_sound() { return g_hidden_sound.load(std::memory_order_relaxed); }

// A clock that can be stopped: what is given to it is any steady clock. One word holds its whole state, so that a reader
// never sees a stop without the time it belongs to: twice the time lost so far while it runs, twice the time it shows
// plus one while it stands.
class HeldClock {
public:
    // `clock` gives the steady clock's time. It is read again when the clock here was stopped or started meanwhile: a
    // thread that lost the processor between the two would else be off by the whole time the clock stood.
    template <class Clock>
    int64_t read(Clock clock) const {
        for (int64_t s = state_.load();;) {
            const int64_t now = clock();
            const int64_t again = state_.load();
            if (again == s) return at(s, now);
            s = again;
        }
    }
    bool held() const { return (state_.load() & 1) != 0; }
    // One caller at a time (set_hidden_sound).
    void hold(int64_t now) {
        if (!held()) state_.store(at(state_.load(), now) * 2 + 1);
    }
    void go(int64_t now) {
        if (held()) state_.store((now - at(state_.load(), now)) * 2);
    }

private:
    static int64_t at(int64_t s, int64_t now) { return (s & 1) ? s >> 1 : now - (s >> 1); }
    std::atomic<int64_t> state_{0};
};

// The movies' clock, in microseconds of CLOCK_MONOTONIC: it stands while the sound is held.
inline HeldClock g_movie_clock;

// Returns whether that is a change. Any thread.
inline bool set_hidden_sound(HiddenSound s, int64_t now_us) {
    static std::mutex mtx;
    std::lock_guard lock(mtx);
    if (s == HiddenSound::kHeld) g_movie_clock.hold(now_us);
    else g_movie_clock.go(now_us);
    return g_hidden_sound.exchange(s, std::memory_order_relaxed) != s;
}

}  // namespace machlator::audio
