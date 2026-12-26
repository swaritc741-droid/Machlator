// Threads that touch a sparse heap's memory and the worker that answers them (metal_runtime_heap_faults.hpp), on a PC. Built
// and run by run_metal_logic_test.py.
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

#include <atomic>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "../../runtime/graphics/metal/metal_runtime_heap_faults.hpp"

using namespace machlator::gfx::metal;

static std::atomic<int> g_bad{0};
#define CHECK(c)                                          \
    do {                                                  \
        if (!(c)) {                                       \
            printf("FAILED line %d: %s\n", __LINE__, #c); \
            ++g_bad;                                      \
        }                                                 \
    } while (0)

// The worker with an answer of the test's choice. Every call is written down.
struct Worker {
    struct Call {
        uintptr_t addr;
        FaultAsk ask;
    };
    FaultDesk desk;
    std::function<FaultAnswer(uintptr_t, FaultAsk)> answer;
    std::mutex m;
    std::vector<Call> calls;
    std::atomic<bool> stop{false};
    std::atomic<size_t> unseen{0};
    std::thread t;

    explicit Worker(std::function<FaultAnswer(uintptr_t, FaultAsk)> a, int again_ms = 20) : answer(std::move(a)) {
        t = std::thread([this, again_ms] {
            while (!stop.load()) {
                desk.work([this](uintptr_t addr, FaultAsk ask) {
                    {
                        std::lock_guard lk(m);
                        calls.push_back({addr, ask});
                    }
                    return answer(addr, ask);
                }, again_ms);
                unseen.store(desk.unseen());
            }
        });
    }
    ~Worker() {
        stop.store(true);
        desk.wake();
        t.join();
    }
    size_t count(FaultAsk ask, uintptr_t addr = 0) {
        std::lock_guard lk(m);
        size_t n = 0;
        for (const Call& c : calls) n += c.ask == ask && (!addr || c.addr == addr);
        return n;
    }
    template <class F>
    static bool soon(F f) {
        for (int i = 0; i < 2000; ++i) {
            if (f()) return true;
            usleep(2000);
        }
        return false;
    }
};

int main() {
    {  // Answers reach the thread that asked; a plain failure is not tried again.
        Worker w([](uintptr_t a, FaultAsk) { return a == 0x1000 ? FaultAnswer::kReady : a == 0x2000 ? FaultAnswer::kFailed : FaultAnswer::kGone; });
        CHECK(w.desk.ask(0x1000, 5000) == FaultWait::kReady);
        CHECK(w.desk.ask(0x2000, 5000) == FaultWait::kNo);
        CHECK(w.desk.ask(0x3000, 5000) == FaultWait::kNo);
        usleep(100'000);
        CHECK(w.count(FaultAsk::kAgain) == 0);
        CHECK(w.count(FaultAsk::kWaiting) == 3);
    }
    {  // The GPU's memory could not be mapped: tried again until it can be, then no more.
        std::atomic<bool> room{false};
        Worker w([&](uintptr_t, FaultAsk) { return room.load() ? FaultAnswer::kReady : FaultAnswer::kUnseen; });
        CHECK(w.desk.ask(0x1000, 5000) == FaultWait::kNo);
        CHECK(w.desk.ask(0x2000, 5000) == FaultWait::kNo);
        CHECK(Worker::soon([&] { return w.count(FaultAsk::kAgain, 0x1000) >= 3; }));
        CHECK(w.count(FaultAsk::kAgain, 0x2000) == 0);  // a round ends at the first that cannot be done
        CHECK(w.unseen.load() == 2);
        room.store(true);
        CHECK(Worker::soon([&] { return w.unseen.load() == 0; }));
        CHECK(w.count(FaultAsk::kAgain, 0x2000) == 1);
        const size_t n = w.count(FaultAsk::kAgain);
        usleep(100'000);
        CHECK(w.count(FaultAsk::kAgain) == n);
    }
    {  // What is gone in the meantime is dropped, and the rest still gets its turn.
        std::atomic<bool> gone{false};
        Worker w([&](uintptr_t a, FaultAsk ask) {
            if (ask != FaultAsk::kAgain || !gone.load()) return FaultAnswer::kUnseen;
            return a == 0x1000 ? FaultAnswer::kGone : FaultAnswer::kReady;
        });
        CHECK(w.desk.ask(0x1000, 5000) == FaultWait::kNo);
        CHECK(w.desk.ask(0x2000, 5000) == FaultWait::kNo);
        gone.store(true);
        CHECK(Worker::soon([&] { return w.unseen.load() == 0; }));
    }
    {  // The worker is held up. Threads that stop waiting before it comes to them are served all the same, and their places
       // are free again: many more of them than there are places.
        std::mutex lock;  // what the worker needs
        Worker w([&](uintptr_t, FaultAsk) {
            std::lock_guard lk(lock);
            return FaultAnswer::kReady;
        });
        for (int round = 0; round < 4; ++round) {
            lock.lock();
            std::vector<std::thread> ts;
            std::atomic<int> left{0};
            for (int i = 0; i < 60; ++i) {
                ts.emplace_back([&, i] {
                    left += w.desk.ask(0x100000 * (round + 1) + i, 30) == FaultWait::kLate;
                });
            }
            for (auto& t : ts) t.join();
            CHECK(left == 60);
            lock.unlock();
            // One of them had been taken while its thread still waited; all others after it had left.
            CHECK(Worker::soon([&] { return w.count(FaultAsk::kLeft) + w.count(FaultAsk::kWaiting) == 60u * (round + 1); }));
        }
        CHECK(w.count(FaultAsk::kLeft) >= 4 * 59);
        CHECK(w.desk.ask(0x1000, 5000) == FaultWait::kReady);
    }
    {  // More threads at once than there are places: the rest waits for one, and gives up only when its time is over.
        std::mutex lock;
        Worker w([&](uintptr_t, FaultAsk) {
            std::lock_guard lk(lock);
            return FaultAnswer::kReady;
        });
        lock.lock();
        std::vector<std::thread> ts;
        std::atomic<int> ready{0};
        for (int i = 0; i < FaultDesk::kPlaces + 20; ++i) {
            ts.emplace_back([&, i] { ready += w.desk.ask(0x1000 + i, 20000) == FaultWait::kReady; });
        }
        usleep(300'000);
        CHECK(w.desk.ask(0x500000, 20) == FaultWait::kNoPlace);
        lock.unlock();
        for (auto& t : ts) t.join();
        CHECK(ready == FaultDesk::kPlaces + 20);
        CHECK(w.count(FaultAsk::kWaiting) == FaultDesk::kPlaces + 20);
    }
    {  // Left, and the mapping fails even then: tried again as well.
        std::mutex lock;
        std::atomic<bool> room{false};
        Worker w([&](uintptr_t a, FaultAsk) {
            std::lock_guard lk(lock);
            return a == 0x9000 || room.load() ? FaultAnswer::kReady : FaultAnswer::kUnseen;
        });
        lock.lock();
        std::thread first([&] {
            CHECK(w.desk.ask(0x9000, 5000) == FaultWait::kReady);
        });
        CHECK(Worker::soon([&] { return w.count(FaultAsk::kWaiting, 0x9000) == 1; }));
        CHECK(w.desk.ask(0x1000, 20) == FaultWait::kLate);
        lock.unlock();
        first.join();
        CHECK(Worker::soon([&] { return w.count(FaultAsk::kLeft, 0x1000) == 1 && w.count(FaultAsk::kAgain, 0x1000) >= 1; }));
        room.store(true);
        CHECK(Worker::soon([&] { return w.unseen.load() == 0; }));
    }
    {  // Many threads, waits that run out just as the answer comes: every request is served once and no place is lost.
        std::atomic<uint32_t> seed{1};
        Worker w([&](uintptr_t a, FaultAsk ask) {
            if (ask != FaultAsk::kAgain) usleep(seed.fetch_add(7919) % 300);
            return a % 5 == 0 && ask != FaultAsk::kAgain ? FaultAnswer::kUnseen : FaultAnswer::kReady;
        }, 5);
        constexpr int kThreads = 12, kEach = 200;
        std::atomic<int> ready{0}, late{0}, no{0}, no_place{0};
        std::atomic<int> again{0};  // requests with a place whose first answer is kUnseen
        std::vector<std::thread> ts;
        for (int i = 0; i < kThreads; ++i) {
            ts.emplace_back([&, i] {
                for (int k = 0; k < kEach; ++k) {
                    const uintptr_t a = 1 + static_cast<uintptr_t>(i * kEach + k);
                    const FaultWait r = w.desk.ask(a, k % 4 ? 2 + k % 7 : 0);
                    CHECK(r != FaultWait::kReady || a % 5 != 0);
                    CHECK(r != FaultWait::kNo || a % 5 == 0);
                    ++(r == FaultWait::kReady ? ready : r == FaultWait::kNo ? no : r == FaultWait::kLate ? late : no_place);
                    again += a % 5 == 0 && r != FaultWait::kNoPlace;
                }
            });
        }
        for (auto& t : ts) t.join();
        const size_t asked = size_t(ready + late + no);
        CHECK(asked + no_place == size_t(kThreads * kEach));
        CHECK(Worker::soon([&] { return w.count(FaultAsk::kWaiting) + w.count(FaultAsk::kLeft) == asked; }));
        CHECK(Worker::soon([&] { return w.count(FaultAsk::kAgain) == size_t(again) && w.unseen.load() == 0; }));
        for (int i = 0; i < 3 * FaultDesk::kPlaces; ++i) CHECK(w.desk.ask(0x100001, 5000) == FaultWait::kReady);
        printf("under load: %d answered, %d late, %d without a view, %d without a place\n", ready.load(), late.load(), no.load(), no_place.load());
    }
    printf(g_bad ? "%d checks FAILED\n" : "heap faults: all checks passed\n", g_bad.load());
    return g_bad ? 1 : 0;
}
