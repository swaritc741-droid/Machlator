// Runtime test of the dispatch queues (runtime/darwin/darwin_dispatch.cpp) on this PC: order and exclusion with
// dispatch_sync, dispatch_async and barriers mixed on many threads, suspended queues, the current queue and its specifics,
// an exception out of a block, dispatch_apply (nested, on a serial queue, with a full pool), the order of dispatch_after,
// and timers. Run through run_dispatch_test.py. Arguments: a divisor for the amount of work (a sanitizer build), or
// "times" to print what an idle call costs.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <cstdint>
#include <stdexcept>
extern "C" {
extern uint8_t darwin_dispatch_main_q[256];
extern uint64_t darwin_dispatch_source_type_timer[4];
void darwin_dispatch_async_f(void*, void*, void (*)(void*));
void darwin_dispatch_barrier_async_f(void*, void*, void (*)(void*));
void darwin_dispatch_sync_f(void*, void*, void (*)(void*));
void darwin_dispatch_barrier_sync_f(void*, void*, void (*)(void*));
void darwin_dispatch_apply_f(size_t, void*, void*, void (*)(void*, size_t));
void darwin_dispatch_after_f(uint64_t, void*, void*, void (*)(void*));
void* darwin_dispatch_get_global_queue(long, unsigned long);
void* darwin_dispatch_queue_create(const char*, void*);
void darwin_dispatch_suspend(void*);
void darwin_dispatch_resume(void*);
const char* darwin_dispatch_queue_get_label(void*);
void darwin_dispatch_queue_set_specific(void*, const void*, void*, void (*)(void*));
void* darwin_dispatch_get_specific(const void*);
uint64_t darwin_mach_absolute_time();
void* darwin_dispatch_source_create(const void*, uintptr_t, unsigned long, void*);
void darwin_dispatch_source_set_timer(void*, uint64_t, uint64_t, uint64_t);
void darwin_dispatch_source_set_event_handler_f(void*, void (*)(void*));
uintptr_t darwin_dispatch_source_get_data(void*);
void darwin_dispatch_source_cancel(void*);
}
static std::atomic<int> g_failed{0}, g_checks{0};
#define CHECK(x) do { ++g_checks; if (!(x)) { ++g_failed; std::printf("FAILED %d: %s\n", __LINE__, #x); } } while (0)
using Fn = std::function<void()>;
static void call_del(void* p) { auto* f = static_cast<Fn*>(p); (*f)(); delete f; }
static void call(void* p) { (*static_cast<Fn*>(p))(); }
static void async(void* q, Fn f) { darwin_dispatch_async_f(q, new Fn(std::move(f)), &call_del); }
static void sync(void* q, Fn f) { darwin_dispatch_sync_f(q, &f, &call); }
static void bsync(void* q, Fn f) { darwin_dispatch_barrier_sync_f(q, &f, &call); }
static int concurrent_attr;
static double now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
static void nap(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

int main(int argc, char** argv) {
    const bool times = argc > 1 && !strcmp(argv[1], "times");
    const int k = argc > 1 && !times ? std::max(1, atoi(argv[1])) : 1;
    {   // many producers, sync and async mixed: a plain counter under the queue
        void* q = darwin_dispatch_queue_create("s", nullptr);
        long n = 0; std::vector<std::thread> t;
        for (int i = 0; i < 8; ++i) t.emplace_back([&, i] { for (int j = 0; j < 4000 / k; ++j) { if ((j + i) % 3) sync(q, [&] { ++n; }); else async(q, [&] { ++n; }); } });
        for (auto& x : t) x.join();
        long got = 0; sync(q, [&] { got = n; });
        CHECK(got == 8 * (4000 / k));
    }
    {   // order seen by one thread
        void* q = darwin_dispatch_queue_create("o", nullptr); std::string s; bool good = true;
        for (int r = 0; r < 500 / k; ++r) {
            sync(q, [&] { s.clear(); });
            async(q, [&] { s += 'a'; }); async(q, [&] { s += 'b'; });
            sync(q, [&] { s += 'c'; async(q, [&] { s += 'e'; }); s += 'd'; });
            sync(q, [&] { good = good && s == "abcde"; });
        }
        CHECK(good);
    }
    {   // concurrent queue: readers beside each other, a barrier alone
        void* q = darwin_dispatch_queue_create("c", &concurrent_attr); long v = 0; std::atomic<int> inside{0}; std::atomic<int> bad{0}; std::vector<std::thread> t;
        for (int i = 0; i < 6; ++i) t.emplace_back([&, i] { for (int j = 0; j < 1500 / k; ++j) {
            if (i < 2) bsync(q, [&] { if (inside.fetch_add(100) != 0) ++bad; ++v; inside.fetch_sub(100); });
            else if (i == 2) async(q, [&] { if (inside.fetch_add(1) >= 100) ++bad; volatile long r = v; (void)r; inside.fetch_sub(1); });
            else sync(q, [&] { if (inside.fetch_add(1) >= 100) ++bad; volatile long r = v; (void)r; inside.fetch_sub(1); }); } });
        for (auto& x : t) x.join();
        long got = 0; bsync(q, [&] { got = v; });
        CHECK(got == 2 * (1500 / k) && bad == 0);
        // a sync beside a running sync
        std::atomic<bool> in{false}, out{false};
        std::thread a([&] { sync(q, [&] { in = true; while (!out) nap(1); }); });
        while (!in) nap(1);
        sync(q, [&] { out = true; });
        a.join(); CHECK(out);
    }
    {   // suspended
        void* q = darwin_dispatch_queue_create("sus", nullptr); darwin_dispatch_suspend(q); std::atomic<bool> ran{false};
        std::thread a([&] { sync(q, [&] { ran = true; }); }); nap(60); CHECK(!ran); darwin_dispatch_resume(q); a.join(); CHECK(ran);
        // suspended from inside the block: what comes next waits
        std::atomic<int> x{0}; sync(q, [&] { darwin_dispatch_suspend(q); async(q, [&] { x = 1; }); }); nap(50); CHECK(x == 0); darwin_dispatch_resume(q); sync(q, [] {}); CHECK(x == 1);
    }
    {   // the queue the caller is on, the marker, the specifics
        void *a = darwin_dispatch_queue_create("A", nullptr), *b = darwin_dispatch_queue_create("B", nullptr); static int key; int va = 1, vb = 2;
        darwin_dispatch_queue_set_specific(a, &key, &va, nullptr); darwin_dispatch_queue_set_specific(b, &key, &vb, nullptr);
        CHECK(!strcmp(darwin_dispatch_queue_get_label(nullptr), "com.apple.main-thread") && !darwin_dispatch_get_specific(&key));
        int depth = 0;
        sync(a, [&] { CHECK(!strcmp(darwin_dispatch_queue_get_label(nullptr), "A") && darwin_dispatch_get_specific(&key) == &va);
            sync(b, [&] { CHECK(!strcmp(darwin_dispatch_queue_get_label(nullptr), "B") && darwin_dispatch_get_specific(&key) == &vb); sync(a, [&] { ++depth; }); });
            CHECK(!strcmp(darwin_dispatch_queue_get_label(nullptr), "A")); });
        CHECK(depth == 1 && !darwin_dispatch_get_specific(&key));
        std::atomic<bool> d{false}; async(a, [&] { sync(a, [&] { CHECK(darwin_dispatch_get_specific(&key) == &va); }); d = true; }); while (!d) nap(1);
        // an exception out of the block
        bool caught = false; try { sync(a, [] { throw std::runtime_error("x"); }); } catch (const std::runtime_error&) { caught = true; }
        CHECK(caught); int y = 0; sync(a, [&] { y = 1; }); CHECK(y == 1); d = false; async(a, [&] { d = true; }); while (!d) nap(1);
        CHECK(!darwin_dispatch_get_specific(&key));
        async(a, [] { nap(30); }); caught = false; try { sync(a, [] { throw std::runtime_error("x"); }); } catch (const std::runtime_error&) { caught = true; } CHECK(caught); sync(a, [&] { y = 2; }); CHECK(y == 2);
    }
    void* g = darwin_dispatch_get_global_queue(0, 0);
    {   // apply
        std::vector<int> v(10000); struct C { std::vector<int>* v; } c{&v};
        for (int r = 0; r < 100 / k; ++r) darwin_dispatch_apply_f(v.size(), g, &c, +[](void* p, size_t i) { ++(*static_cast<C*>(p)->v)[i]; });
        bool ok = true; for (int x : v) ok = ok && x == 100 / k; CHECK(ok);
        std::atomic<long> n{0};
        struct N { std::atomic<long>* n; void* g; } nn{&n, g};
        darwin_dispatch_apply_f(40, g, &nn, +[](void* p, size_t) { auto* q = static_cast<N*>(p); darwin_dispatch_apply_f(40, q->g, q, +[](void* p2, size_t) { auto* q2 = static_cast<N*>(p2); darwin_dispatch_apply_f(10, q2->g, q2, +[](void* p3, size_t) { static_cast<N*>(p3)->n->fetch_add(1); }); }); });
        CHECK(n == 16000);
        void* s = darwin_dispatch_queue_create("ser", nullptr); std::string order; darwin_dispatch_apply_f(9, s, &order, +[](void* p, size_t i) { *static_cast<std::string*>(p) += char('0' + i); }); CHECK(order == "012345678");
        // every worker of the pool busy
        std::atomic<bool> stop{false}; std::atomic<int> busy{0};
        for (int i = 0; i < 80; ++i) async(g, [&] { ++busy; while (!stop) nap(1); --busy; });
        while (busy < 64) nap(1);
        n = 0; darwin_dispatch_apply_f(100, g, &n, +[](void* p, size_t) { static_cast<std::atomic<long>*>(p)->fetch_add(1); }); CHECK(n == 100);
        stop = true; nap(100); while (busy) nap(1);
    }
    {   // after
        void* q = darwin_dispatch_queue_create("af", nullptr); std::vector<int> order; const uint64_t base = darwin_mach_absolute_time() + 80000000;
        static std::vector<int>* o; o = &order; struct I { int i; };
        for (int i = 0; i < 50; ++i) darwin_dispatch_after_f(base, q, new I{i}, +[](void* p) { o->push_back(static_cast<I*>(p)->i); delete static_cast<I*>(p); });
        darwin_dispatch_after_f(base - 40000000, q, new I{-1}, +[](void* p) { o->push_back(-1); delete static_cast<I*>(p); });
        const double t0 = now(); static std::atomic<double> hit{0};
        void* slow = darwin_dispatch_queue_create("slow", nullptr);
        darwin_dispatch_after_f(darwin_mach_absolute_time() + 10000000, slow, nullptr, +[](void*) { nap(300); });
        darwin_dispatch_after_f(darwin_mach_absolute_time() + 50000000, q, nullptr, +[](void*) { hit = now(); });
        nap(500); CHECK(hit > 0 && hit - t0 > 0.045 && hit - t0 < 0.2);
        sync(q, [&] { bool ok = order.size() == 51 && order[0] == -1; for (int i = 0; ok && i < 50; ++i) ok = order[i + 1] == i; CHECK(ok); });
        timespec ts{}; clock_gettime(CLOCK_REALTIME, &ts); const uint64_t wall = -(uint64_t(ts.tv_sec) * 1000000000ull + ts.tv_nsec + 50000000ull);
        sync(q, [&] { order.clear(); }); for (int i = 0; i < 50; ++i) darwin_dispatch_after_f(wall, q, new I{i}, +[](void* p) { o->push_back(static_cast<I*>(p)->i); delete static_cast<I*>(p); });
        nap(200); sync(q, [&] { bool ok = order.size() == 50; for (int i = 0; ok && i < 50; ++i) ok = order[i] == i; CHECK(ok); });
        std::atomic<bool> z{false}; darwin_dispatch_after_f(0, q, &z, +[](void* p) { *static_cast<std::atomic<bool>*>(p) = true; }); nap(50); CHECK(z);
    }
    {   // a timer: the data of a firing, and one armed again by its own handler
        void* q = darwin_dispatch_queue_create("ti", nullptr); static void* src; static std::atomic<int> runs{0}; static std::atomic<long> sum{0}, most{0};
        src = darwin_dispatch_source_create(darwin_dispatch_source_type_timer, 0, 0, q);
        darwin_dispatch_source_set_event_handler_f(src, +[](void*) { const long d = (long)darwin_dispatch_source_get_data(src); sum += d; if (d > most) most = d; if (++runs == 1) nap(105); });
        darwin_dispatch_source_set_timer(src, 0, 20000000, 0); darwin_dispatch_resume(src); nap(400); darwin_dispatch_source_cancel(src); nap(30);
        CHECK(most >= 4 && most <= 10);  /* 6 on a quiet PC; the handler's sleep is longer on a busy one */ CHECK(sum >= 15 && sum <= 21); std::printf("timer: %d runs, %ld firings, most %ld\n", runs.load(), sum.load(), most.load());
        static void* s2; static std::atomic<int> r2{0};
        s2 = darwin_dispatch_source_create(darwin_dispatch_source_type_timer, 0, 0, q);
        darwin_dispatch_source_set_event_handler_f(s2, +[](void*) { if (++r2 < 5) { darwin_dispatch_source_set_timer(s2, darwin_mach_absolute_time() + 1000000, ~0ull, 0); nap(10); } });
        darwin_dispatch_source_set_timer(s2, 0, ~0ull, 0); darwin_dispatch_resume(s2); nap(200); CHECK(r2 == 5); darwin_dispatch_source_cancel(s2);
    }
    if (times) {
        void* q = darwin_dispatch_queue_create("b", nullptr); async(q, [] {}); sync(q, [] {}); nap(5); long n = 0;
        double t = now(); for (int i = 0; i < 200000; ++i) darwin_dispatch_sync_f(q, &n, +[](void* p) { ++*static_cast<long*>(p); });
        std::printf("dispatch_sync, idle queue: %.0f ns\n", (now() - t) / 200000 * 1e9);
        std::atomic<long> m{0}; t = now(); for (int i = 0; i < 2000; ++i) darwin_dispatch_apply_f(16, g, &m, +[](void* p, size_t) { static_cast<std::atomic<long>*>(p)->fetch_add(1); });
        std::printf("dispatch_apply, 16 empty iterations: %.1f us\n", (now() - t) / 2000 * 1e6);
        t = now(); for (int i = 0; i < 200; ++i) darwin_dispatch_queue_create("many", nullptr); std::printf("dispatch_queue_create: %.1f us\n", (now() - t) / 200 * 1e6);
    }
    std::printf("%d checks, %d failed\n", g_checks.load(), g_failed.load());
    std::fflush(stdout); _Exit(g_failed ? 1 : 0);
}