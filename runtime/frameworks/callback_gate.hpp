#pragma once

// The callbacks a worker thread makes into the game and the game's "cancel", which on a Mac runs on the thread the
// callbacks come on: after it no callback runs, and games free what the callbacks use right behind it. Here the
// callbacks have a thread of their own, so cancel() waits for one that is running.
//
// No lock is held while a callback runs. The wait has an end: a callback may itself wait for the thread that cancels
// (dispatch_sync to the main queue, a lock of the game's), and then neither could go on. A cancel from inside the callback
// does not wait. Free of the runtime: tests/test_frameworks/callback_gate_test.cpp runs it on the PC.

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace machlator::frameworks {

class CallbackGate {
public:
    static constexpr std::chrono::milliseconds kLongestWait{250};

    // Runs `fn` unless cancelled. One worker thread at a time.
    template <typename Fn>
    bool call(Fn&& fn) {
        {
            std::lock_guard lock(mtx_);
            if (cancelled_) return false;
            running_ = true;
            worker_ = std::this_thread::get_id();
        }
        struct Done {  // also when the callback leaves by an exception
            CallbackGate& g;
            ~Done() {
                std::lock_guard lock(g.mtx_);
                g.running_ = false;
                g.done_.notify_all();
            }
        } done{*this};
        fn();
        return true;
    }
    // After it no callback starts. False: one was still running when the wait ended.
    bool cancel() {
        std::unique_lock lock(mtx_);
        cancelled_ = true;
        if (!running_ || worker_ == std::this_thread::get_id()) return true;
        return done_.wait_for(lock, kLongestWait, [&] { return !running_; });
    }
    bool cancelled() {
        std::lock_guard lock(mtx_);
        return cancelled_;
    }

private:
    std::mutex mtx_;
    std::condition_variable done_;
    std::thread::id worker_;
    bool running_ = false;
    bool cancelled_ = false;
};

}  // namespace machlator::frameworks
