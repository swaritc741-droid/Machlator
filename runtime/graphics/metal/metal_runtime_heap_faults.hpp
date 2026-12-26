#pragma once
// A thread touched memory of a sparse heap that has no access yet (metal_runtime_mem_heaps.inl, on_memory_fault). It is in
// a signal handler and may hold any lock, so it only leaves the address here and waits; one worker thread does the work.
// Device-free: tests/test_metal_logic/heap_faults_test.cpp.
//
// The thread does not wait for ever: it may hold a lock the worker needs. When its time is up, or the worker could do
// nothing, it goes on with pages of its own that read as zeros. For memory the GPU has filled already that is a wrong
// answer nothing would correct later, since the CPU does not fault there again. So the worker also takes requests whose
// thread has left (up to 0.5.92 it passed over them, and their places were never free again), and tries again every
// second where the GPU's memory could not be mapped.

#include <errno.h>
#include <semaphore.h>
#include <time.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace machlator::gfx::metal {

// Who is behind a request the worker takes.
enum class FaultAsk {
    kWaiting,  // the thread waits for the answer
    kLeft,     // it stopped waiting before the worker came to it: it has pages of its own by now
    kAgain,    // an earlier answer was kUnseen
};
enum class FaultAnswer {
    kReady,   // the access can run again
    kFailed,  // no memory for it
    kUnseen,  // the GPU's memory is there, but the CPU could not be given sight of it: asked again later
    kGone,    // nothing to do there (any more)
};

enum class FaultWait {
    kReady,    // the access can run again
    kNo,       // the worker could do nothing now
    kLate,     // no answer in time; the worker still gets to it
    kNoPlace,  // no answer in time, and the request never got a place: as many threads as there are places wait already
};

class FaultDesk {
public:
    static constexpr int kPlaces = 128;
    static constexpr size_t kMaxUnseen = 1024;

    FaultDesk() {
        sem_init(&work_, 0, 0);
        for (Place& p : places_) sem_init(&p.done, 0, 0);
    }
    FaultDesk(const FaultDesk&) = delete;
    FaultDesk& operator=(const FaultDesk&) = delete;

    // On the thread that faulted; async-signal-safe.
    FaultWait ask(uintptr_t addr, int wait_ms) {
        const int64_t until = now_ms() + wait_ms;
        Place* p = take_place();
        while (!p) {
            if (now_ms() >= until) return FaultWait::kNoPlace;
            const timespec ms{0, 1'000'000};
            nanosleep(&ms, nullptr);
            p = take_place();
        }
        p->addr = addr;
        p->ready.store(false, std::memory_order_relaxed);
        p->state.store(kPosted, std::memory_order_release);
        sem_post(&work_);
        if (!wait_for(p->done, static_cast<int>(std::max<int64_t>(until - now_ms(), 0)))) {
            int exp = kPosted;
            if (p->state.compare_exchange_strong(exp, kAbandoned, std::memory_order_acq_rel)) {
                return FaultWait::kLate;  // the worker frees the place
            }
            while (sem_wait(&p->done) != 0) {  // answered just now
            }
        }
        const bool ready = p->ready.load(std::memory_order_relaxed);
        p->state.store(kFree, std::memory_order_release);
        return ready ? FaultWait::kReady : FaultWait::kNo;
    }

    // One round of the worker: waits for requests (while there is something to try again, `again_ms` at most) and answers
    // them. `serve(addr, FaultAsk) -> FaultAnswer`.
    template <class Serve>
    void work(Serve&& serve, int again_ms) {
        if (unseen_.empty()) {
            while (sem_wait(&work_) != 0) {
            }
        } else {
            wait_for(work_, again_ms);
        }
        for (Place& p : places_) {
            const int st = p.state.load(std::memory_order_acquire);
            if (st != kPosted && st != kAbandoned) continue;
            const uintptr_t addr = p.addr;
            const FaultAnswer a = serve(addr, st == kPosted ? FaultAsk::kWaiting : FaultAsk::kLeft);
            if (a == FaultAnswer::kUnseen && unseen_.size() < kMaxUnseen) {
                if (unseen_.empty()) again_at_ = now_ms() + again_ms;
                unseen_.push_back(addr);
            }
            p.ready.store(a == FaultAnswer::kReady, std::memory_order_relaxed);
            int exp = kPosted;
            if (p.state.compare_exchange_strong(exp, kAnswered, std::memory_order_acq_rel)) {
                sem_post(&p.done);
            } else {
                p.state.store(kFree, std::memory_order_release);  // nobody waits for it
            }
        }
        if (unseen_.empty() || now_ms() < again_at_) return;
        size_t i = 0;  // up to the first that still cannot be done: what stops it stops the others too
        while (i < unseen_.size() && serve(unseen_[i], FaultAsk::kAgain) != FaultAnswer::kUnseen) ++i;
        unseen_.erase(unseen_.begin(), unseen_.begin() + static_cast<std::ptrdiff_t>(i));
        again_at_ = now_ms() + again_ms;
    }

    void wake() { sem_post(&work_); }
    size_t unseen() const { return unseen_.size(); }  // the worker's own thread

private:
    enum : int { kFree = 0, kClaimed, kPosted, kAnswered, kAbandoned };
    struct Place {
        std::atomic<int> state{kFree};
        uintptr_t addr = 0;
        std::atomic<bool> ready{false};
        sem_t done;
    };

    Place* take_place() {
        for (Place& p : places_) {
            int exp = kFree;
            if (p.state.compare_exchange_strong(exp, kClaimed, std::memory_order_acq_rel)) return &p;
        }
        return nullptr;
    }
    static int64_t now_ms() {
        timespec t{};
        clock_gettime(CLOCK_MONOTONIC, &t);
        return static_cast<int64_t>(t.tv_sec) * 1000 + t.tv_nsec / 1'000'000;
    }
    static bool wait_for(sem_t& s, int ms) {
        timespec dl{};
        clock_gettime(CLOCK_REALTIME, &dl);
        dl.tv_sec += ms / 1000;
        dl.tv_nsec += static_cast<long>(ms % 1000) * 1'000'000;
        if (dl.tv_nsec >= 1'000'000'000) {
            dl.tv_nsec -= 1'000'000'000;
            ++dl.tv_sec;
        }
        int r;
        while ((r = sem_timedwait(&s, &dl)) != 0 && errno == EINTR) {
        }
        return r == 0;
    }

    Place places_[kPlaces];
    sem_t work_;
    std::vector<uintptr_t> unseen_;  // the worker's
    int64_t again_at_ = 0;
};

}  // namespace machlator::gfx::metal
