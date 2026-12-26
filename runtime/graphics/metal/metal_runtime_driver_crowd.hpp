// How many threads the driver's compiler works for at once. No Vulkan here: tests/test_metal_logic runs it on a PC.
#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>

namespace machlator::gfx::metal {

// A game that hands its pipelines to a concurrent dispatch queue counts on GCD, which runs about as many blocks at once
// as there are cores. Our queues start a worker for every block that finds the others busy (blocks that sleep must not
// hold up the rest), so 38 pipelines were compiled at the same moment on 8 cores (Zelda, 2026-12-23): none was ready
// sooner, and the compiler's working memory grew from 374 to 954 MiB within four seconds, on a phone with 0.6 GB left.
//
// Only workers of a concurrent queue wait for a turn. A thread that draws, the runtime's own compile threads (they have
// limits of their own, pso_wait.hpp and compile_governor.hpp) and every other thread go straight in, but are counted.
// The turn covers the driver's call alone: whoever has one waits for nobody.
class DriverCrowd {
public:
    static constexpr uint32_t kLeast = 2;  // so many of the queue workers compile whatever the other threads do

    // Compiles at once with `cores` cores for them and `left_kib` of memory left in the system (negative: not known).
    static uint32_t limit(int cores, long left_kib) {
        const uint32_t all = std::max(kLeast, static_cast<uint32_t>(std::max(cores, 0)));
        if (left_kib < 0 || left_kib >= 1024 * 1024) return all;
        return left_kib >= 512 * 1024 ? std::max(kLeast, all / 2) : kLeast;
    }

    // `may_wait`: a worker of a concurrent queue. `limit_now()` is asked again a few times a second while threads wait.
    // Returns the nanoseconds waited.
    template <typename LimitNow>
    int64_t enter(bool may_wait, LimitNow&& limit_now) {
        std::unique_lock lk(mtx_);
        int64_t waited = 0;
        if (may_wait) {
            bool had_to = false;
            const auto t0 = std::chrono::steady_clock::now();
            for (;;) {
                const auto now = std::chrono::steady_clock::now();
                if (limit_ == 0 || now - asked_ >= kAskAgain) {
                    limit_ = std::max(kLeast, static_cast<uint32_t>(limit_now()));
                    asked_ = now;
                }
                if (queue_workers_ < kLeast || inside_ < limit_) break;
                had_to = true;
                cv_.wait_for(lk, kAskAgain);
            }
            if (had_to) {
                waited = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
            }
            ++queue_workers_;
        }
        ++inside_;
        most_ = std::max(most_, inside_);
        if (waited > 0) {
            ++waited_count_;
            waited_ns_ += waited;
        }
        return waited;
    }

    void leave(bool may_wait) {
        {
            std::lock_guard lk(mtx_);
            --inside_;
            if (may_wait) --queue_workers_;
        }
        cv_.notify_one();
    }

    struct Stats {
        uint32_t inside, most, limit;
        uint64_t waited_count;
        int64_t waited_ns;
    };
    Stats stats() {
        std::lock_guard lk(mtx_);
        return {inside_, most_, limit_, waited_count_, waited_ns_};
    }

private:
    static constexpr std::chrono::milliseconds kAskAgain{250};
    std::mutex mtx_;
    std::condition_variable cv_;
    // All guarded by mtx_.
    uint32_t inside_ = 0, queue_workers_ = 0, most_ = 0, limit_ = 0;
    std::chrono::steady_clock::time_point asked_{};
    uint64_t waited_count_ = 0;
    int64_t waited_ns_ = 0;
};

}  // namespace machlator::gfx::metal
