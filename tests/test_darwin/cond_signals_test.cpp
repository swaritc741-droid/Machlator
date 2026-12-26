// CondVar (runtime/darwin/darwin_sync.cpp), the condition variable behind the game's pthread_cond_t, on this PC: no signal is
// lost, no thread is counted twice as asleep, whatever ends its wait, and signals after the one that wakes a sleeper make no
// system call. Run through run_cond_signals_test.py; 'times' as the first argument prints what a signal costs.
#include <atomic>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstring>
#include <deque>
#include <pthread.h>
#include <random>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <vector>
#include "darwin/darwin_sync.hpp"
using namespace machlator::darwin;

static std::atomic<int> g_checks{0}, g_failed{0};
#define CHECK(x) do { ++g_checks; if (!(x)) { ++g_failed; std::printf("FAILED %d: %s\n", __LINE__, #x); } } while (0)

static timespec in_ns(long ns) {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    t.tv_nsec += ns;
    t.tv_sec += t.tv_nsec / 1000000000L;
    t.tv_nsec %= 1000000000L;
    return t;
}

// Sleepers the variable believes to have, read from its state (low half).
static uint32_t sleepers(const CondVar* c) {
    return static_cast<uint32_t>(__atomic_load_n(reinterpret_cast<const uint64_t*>(c), __ATOMIC_SEQ_CST));
}

// Producers and consumers of a queue: every item arrives, with timed waits, broadcasts and signals mixed.
static void queue(int producers, int consumers, int items, bool timed) {
    CondVar* c = CondVar::take();
    pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    std::deque<int> q;
    std::atomic<long> sum{0};
    std::atomic<int> taken{0};
    const int total = producers * items;
    std::vector<std::thread> v;
    for (int k = 0; k < consumers; ++k) v.emplace_back([&, k] {
        std::mt19937 rng(static_cast<unsigned>(k));
        pthread_mutex_lock(&m);
        while (taken < total) {
            if (q.empty()) {
                const timespec end = in_ns(1000 + static_cast<long>(rng() % 200000));
                const int r = c->wait(&m, CLOCK_MONOTONIC, timed && (rng() & 1) ? &end : nullptr);
                if (r != 0 && r != ETIMEDOUT) CHECK(r == 0);
                continue;
            }
            sum += q.front();
            q.pop_front();
            if (++taken == total) c->broadcast();
        }
        pthread_mutex_unlock(&m);
    });
    for (int k = 0; k < producers; ++k) v.emplace_back([&, k] {
        std::mt19937 rng(static_cast<unsigned>(100 + k));
        for (int i = 1; i <= items; ++i) {
            pthread_mutex_lock(&m);
            q.push_back(i);
            const bool inside = rng() & 1;
            if (inside) c->signal();
            pthread_mutex_unlock(&m);
            if (!inside) c->signal();
            if (rng() % 64 == 0) usleep(rng() % 300);
        }
    });
    for (auto& t : v) t.join();
    CHECK(sum == static_cast<long>(producers) * items * (items + 1) / 2);
    CHECK(sleepers(c) == 0);
    CondVar::give_back(c);
}

// One thread waits for its turn, the other gives it: a lost signal hangs here (the runner's time limit).
static void ping_pong(int n) {
    CondVar* c[2] = {CondVar::take(), CondVar::take()};
    pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    int turn = 0;
    auto side = [&](int me) {
        for (int i = 0; i < n; ++i) {
            pthread_mutex_lock(&m);
            while (turn != me) c[me]->wait(&m, CLOCK_MONOTONIC, nullptr);
            turn = 1 - me;
            pthread_mutex_unlock(&m);
            c[1 - me]->signal();
        }
    };
    std::thread a(side, 0), b(side, 1);
    a.join();
    b.join();
    CHECK(sleepers(c[0]) == 0 && sleepers(c[1]) == 0);
    CondVar::give_back(c[0]);
    CondVar::give_back(c[1]);
}

// A variable destroyed right after the broadcast that released its waiters and taken by the next user at once.
static void reuse(int rounds) {
    for (int i = 0; i < rounds; ++i) {
        CondVar* c = CondVar::take();
        pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
        bool go = false;
        std::atomic<int> in{0};
        std::vector<std::thread> v;
        for (int k = 0; k < 4; ++k) v.emplace_back([&] {
            pthread_mutex_lock(&m);
            ++in;
            while (!go) c->wait(&m, CLOCK_MONOTONIC, nullptr);
            pthread_mutex_unlock(&m);
        });
        while (in != 4) std::this_thread::yield();
        if (i & 1) usleep(200);
        pthread_mutex_lock(&m);
        go = true;
        pthread_mutex_unlock(&m);
        c->broadcast();
        CondVar::give_back(c);
        CondVar* d = CondVar::take();
        CHECK(d == c);
        const timespec soon = in_ns(20000);
        pthread_mutex_t m2 = PTHREAD_MUTEX_INITIALIZER;
        pthread_mutex_lock(&m2);
        const int r = d->wait(&m2, CLOCK_MONOTONIC, &soon);
        CHECK(r == 0 || r == ETIMEDOUT);
        pthread_mutex_unlock(&m2);
        for (auto& t : v) t.join();
        CHECK(sleepers(d) == 0);
        CondVar::give_back(d);
    }
}

// A sleeper and a burst of signals: the first makes the system call, the others find nobody left to wake.
static void burst() {
    CondVar* c = CondVar::take();
    pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    uint64_t calls = 0, sent = 0;
    const int rounds = 300, n = 1000;
    for (int i = 0; i < rounds; ++i) {
        bool in = false;
        std::thread t([&] {
            pthread_mutex_lock(&m);
            in = true;
            c->wait(&m, CLOCK_MONOTONIC, nullptr);
            pthread_mutex_unlock(&m);
        });
        for (;;) {
            pthread_mutex_lock(&m);
            const bool there = in;
            pthread_mutex_unlock(&m);
            if (there && sleepers(c) == 1) break;
            std::this_thread::yield();
        }
        usleep(100);  // into the kernel
        const CondStats a = sync_stats().cond;
        for (int k = 0; k < n; ++k) c->signal();
        const CondStats b = sync_stats().cond;
        calls += b.wake_calls - a.wake_calls;
        sent += b.signals - a.signals;
        t.join();
    }
    std::printf("%llu signals to one sleeper at a time (%d of them): %llu system calls\n",
                static_cast<unsigned long long>(sent), rounds, static_cast<unsigned long long>(calls));
    CHECK(sent == static_cast<uint64_t>(rounds) * n);
#ifndef COND_BEFORE
    CHECK(calls < static_cast<uint64_t>(rounds) * 3);
#endif
    CondVar::give_back(c);
}

static double each_ns(int threads, bool one_variable) {
    std::vector<CondVar*> c;
    for (int i = 0; i < threads; ++i) c.push_back(CondVar::take());
    const int n = 3000000;
    std::vector<std::thread> v;
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < threads; ++i) v.emplace_back([&, i] {
        for (int k = 0; k < n; ++k) c[one_variable ? 0 : static_cast<size_t>(i)]->signal();
    });
    for (auto& t : v) t.join();
    const double ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count() / n;
    for (CondVar* x : c) CondVar::give_back(x);
    return ns;
}

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc > 1 && !std::strcmp(argv[1], "times")) {
        burst();
        for (int threads : {1, 4}) {
            std::printf("a signal nobody waits for, %d thread(s), a variable each: %.1f ns\n", threads, each_ns(threads, false));
        }
        return 0;
    }
    queue(3, 3, 20000, false);
    queue(1, 6, 30000, true);
    queue(6, 2, 10000, true);
    ping_pong(40000);
    reuse(1500);
    burst();
    std::printf("%d checks, %d failed\n", g_checks.load(), g_failed.load());
    _Exit(g_failed ? 1 : 0);
}