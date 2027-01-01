#pragma once
// How long a drawable request waits while there is no surface to draw to (wait_for_surface): the game's screen is hidden,
// or has just come back and its surface is on the way.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>

namespace machlator::gfx::metal {

enum class AwayWait : uint8_t {
    kASecond,    // as -[CAMetalLayer nextDrawable] does, then nil: the game goes on at about a frame a second
    kUntilBack,  // as long as the screen is hidden: the game's frame loop stands still
    kShort,      // the game was asked to end while its screen is hidden: its last frames must not take a second each
};

// Any thread.
void set_away_wait(AwayWait how);

namespace away {

inline constexpr std::chrono::milliseconds kSecond{1000};
inline constexpr std::chrono::milliseconds kShortWait{50};

// Waits on `cv` (the caller holds `lk`; `how` is changed under the same mutex and announced on `cv`) until back() or the
// time is over; true when back() held. A change of `how` counts at once, and time spent standing still is not counted.
template <class Back>
bool wait(std::unique_lock<std::mutex>& lk, std::condition_variable& cv, const std::atomic<AwayWait>& how, Back back,
          std::chrono::milliseconds second = kSecond, std::chrono::milliseconds brief = kShortWait) {
    auto began = std::chrono::steady_clock::now();
    for (;;) {
        if (back()) return true;
        const AwayWait m = how.load(std::memory_order_relaxed);
        const auto news = [&] { return back() || how.load(std::memory_order_relaxed) != m; };
        if (m == AwayWait::kUntilBack) {
            cv.wait(lk, news);
            began = std::chrono::steady_clock::now();
        } else if (!cv.wait_until(lk, began + (m == AwayWait::kShort ? brief : second), news)) {
            return false;
        }
    }
}

}  // namespace away
}  // namespace machlator::gfx::metal
