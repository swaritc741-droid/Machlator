#pragma once

// The order between the GPU and a network on the phone's NPU that works within the frame. The command buffer writes the
// network's input, sets the first event of a pair and waits for the second one; a thread here sees the first, runs the
// network and sets the second. So each pair handed out must be let go in every case, or the GPU would stand still: also when
// the network fails, when the thread ends, and when the command buffer was never sent to the GPU (then a later one's first
// event comes, for the GPU takes them in their order).
//
// Vulkan and the NPU are behind Hooks: tests/test_metal_logic/nfru_queue_test.cpp.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

namespace machlator::gfx::nfru {

class JobQueue {
   public:
    static constexpr uint32_t kPairs = 16;  // of events; one is used again 16 frames later, when the GPU is long past it
    struct Hooks {
        std::function<void()> begin;                     // the thread's first call
        std::function<void(uint32_t)> reset;             // both events of a pair, before it is handed out
        std::function<int(uint32_t)> reached;            // the pair's first event: 1 set, 0 not yet, -1 the device is lost
        std::function<bool(uint32_t, double*)> run;      // the network, on one of the two halves of its buffer; milliseconds
        std::function<void(uint32_t)> let_go;            // sets the pair's second event
        std::function<void(bool)> awake;                 // frames come / no frame came for a while
    };
    struct Job {
        uint32_t pair = 0, slot = 0;
    };
    struct Stats {
        uint64_t runs = 0, lost = 0, failed = 0;  // lost: its picture never reached the GPU
        uint32_t failed_in_a_row = 0;
        double run_ms = 0;  // smoothed
    };

    explicit JobQueue(Hooks hooks) : hooks_(std::move(hooks)), thread_([this] { loop(); }) {}
    ~JobQueue() {
        {
            std::lock_guard lock(mtx_);
            stop_.store(true, std::memory_order_relaxed);
        }
        cv_.notify_all();
        thread_.join();
    }
    JobQueue(const JobQueue&) = delete;
    JobQueue& operator=(const JobQueue&) = delete;

    // The recording thread, for a frame whose command buffer waits for the network. False: the thread is that far behind that a
    // pair could still be in use, and the frame has to do without.
    bool push(Job* job) {
        {
            std::lock_guard lock(mtx_);
            if (jobs_.size() + 4 > kPairs) return false;
            *job = {next_ % kPairs, next_ & 1u};
            ++next_;
            hooks_.reset(job->pair);
            jobs_.push_back(*job);
        }
        cv_.notify_one();
        return true;
    }
    Stats stats() const {
        std::lock_guard lock(mtx_);
        return stats_;
    }

   private:
    using Clock = std::chrono::steady_clock;
    static constexpr std::chrono::milliseconds kRest{500};      // without a frame: the NPU may sleep
    static constexpr std::chrono::milliseconds kLongest{1500};  // from the recording of a frame to its place on the GPU
    static constexpr std::chrono::microseconds kLook{80};       // between two looks at the event

    bool later_one_there(uint32_t pair) {
        std::lock_guard lock(mtx_);
        for (const Job& j : jobs_) {
            if (j.pair != pair && hooks_.reached(j.pair) == 1) return true;
        }
        return false;
    }
    // The GPU has written the network's input.
    bool wait_for(uint32_t pair) {
        const Clock::time_point from = Clock::now();
        // It gets there about as long after the recording as it did in the last frames: no need to look for most of that.
        const auto sleep = std::min(std::chrono::duration<double, std::micro>(wait_us_ * 0.7), std::chrono::duration<double, std::micro>(15000));
        if (sleep > std::chrono::microseconds(300)) std::this_thread::sleep_for(sleep);
        while (!stop_.load(std::memory_order_relaxed)) {
            const int there = hooks_.reached(pair);
            if (there == 1) {
                const double us = std::chrono::duration<double, std::micro>(Clock::now() - from).count();
                wait_us_ = wait_us_ == 0 ? us : wait_us_ * 0.8 + us * 0.2;
                return true;
            }
            if (there < 0 || Clock::now() - from > kLongest) return false;
            if (later_one_there(pair)) return hooks_.reached(pair) == 1;
            std::this_thread::sleep_for(kLook);
        }
        return false;
    }
    void loop() {
        hooks_.begin();
        bool awake = false;
        std::unique_lock lock(mtx_);
        while (!stop_.load(std::memory_order_relaxed)) {
            const auto work = [&] { return stop_.load(std::memory_order_relaxed) || !jobs_.empty(); };
            if (jobs_.empty()) {
                if (!awake) {
                    cv_.wait(lock, work);
                } else if (!cv_.wait_for(lock, kRest, work)) {
                    awake = false;
                    lock.unlock();
                    hooks_.awake(false);
                    lock.lock();
                }
                continue;
            }
            const Job job = jobs_.front();
            lock.unlock();
            if (!awake) hooks_.awake(true);
            awake = true;
            const bool there = wait_for(job.pair);
            double ms = 0;
            const bool ran = there && hooks_.run(job.slot, &ms);
            hooks_.let_go(job.pair);
            lock.lock();
            jobs_.pop_front();
            if (!there) {
                ++stats_.lost;
            } else if (!ran) {
                ++stats_.failed;
                ++stats_.failed_in_a_row;
            } else {
                stats_.run_ms = stats_.runs == 0 ? ms : stats_.run_ms * 0.95 + ms * 0.05;
                ++stats_.runs;
                stats_.failed_in_a_row = 0;
            }
        }
        for (const Job& j : jobs_) hooks_.let_go(j.pair);
        jobs_.clear();
        lock.unlock();
        if (awake) hooks_.awake(false);
    }

    const Hooks hooks_;
    mutable std::mutex mtx_;
    std::condition_variable cv_;
    std::deque<Job> jobs_;  // the front one stays in it while it is worked on
    uint32_t next_ = 0;
    Stats stats_;
    std::atomic<bool> stop_{false};
    double wait_us_ = 0;  // the thread's own
    std::thread thread_;  // last: it uses all of the above
};

}  // namespace machlator::gfx::nfru