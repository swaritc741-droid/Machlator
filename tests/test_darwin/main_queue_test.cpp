// The main queue and the run loop's own work (runtime/darwin/darwin_dispatch.cpp), and queues that are released too often.
// Built with the real dispatch and ObjC runtimes and run on the PC (run_main_queue_test.py).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <thread>

#include "../../runtime/objc/objc_runtime.hpp"

extern "C" {
extern uint8_t darwin_dispatch_main_q[256];
void darwin_dispatch_drain_main_queue();
bool darwin_dispatch_main_queue_held();
uint64_t darwin_dispatch_main_queue_blocks_run();
void darwin_dispatch_set_main_queue_waker(void (*)());
void darwin_main_run_loop_perform_f(void* ctx, void (*fn)(void*));
void darwin_dispatch_async_f(void* queue, void* ctx, void (*fn)(void*));
void* darwin_dispatch_get_global_queue(long, unsigned long);
void* darwin_dispatch_queue_create(const char*, void*);
void* darwin_dispatch_semaphore_create(long);
long darwin_dispatch_semaphore_signal(void*);
long darwin_dispatch_semaphore_wait(void*, uint64_t);
}

using machlator::objc::ObjcObject;

static int g_checks = 0, g_failed = 0;
static void check(bool ok, const char* what) {
    ++g_checks;
    if (ok) return;
    ++g_failed;
    std::printf("FAILED: %s\n", what);
}
static void call(void* p) {
    auto* f = static_cast<std::function<void()>*>(p);
    (*f)();
    delete f;
}
static void on_main(std::function<void()> f) { darwin_dispatch_async_f(darwin_dispatch_main_q, new std::function<void()>(std::move(f)), &call); }
static void on_loop(std::function<void()> f) { darwin_main_run_loop_perform_f(new std::function<void()>(std::move(f)), &call); }
static std::atomic<int> g_wakes{0};

// Work arrives in the order it was posted, whichever way; what comes meanwhile waits for the next turn.
static void order() {
    std::string log;
    on_main([&] { log += 'a'; on_main([&] { log += 'd'; }); });
    on_loop([&] { log += 'b'; });
    on_main([&] { log += 'c'; });
    darwin_dispatch_drain_main_queue();
    check(log == "abc", "one turn runs what was there, in order");
    darwin_dispatch_drain_main_queue();
    check(log == "abcd", "the next turn runs what came meanwhile");
}

// Path of Exile 2: the frame is a block of the main queue, waits for its jobs and runs the run loop meanwhile.
static void a_frame_never_starts_inside_a_frame() {
    int depth = 0, deepest = 0, frames = 0;
    bool loop_work = false, held = false, waiting_after = false;
    std::function<void()> frame = [&] {
        ++frames;
        ++depth;
        deepest = std::max(deepest, depth);
        if (frames == 1) {
            on_main(frame);  // the display link's next tick
            on_loop([&] { loop_work = true; });
            const uint64_t before = darwin_dispatch_main_queue_blocks_run();
            for (int i = 0; i < 5; ++i) darwin_dispatch_drain_main_queue();  // CFRunLoopRunInMode in the wait
            check(darwin_dispatch_main_queue_blocks_run() == before + 1, "only the run loop's own work ran inside");
            held = darwin_dispatch_main_queue_held();
            g_wakes = 0;
        }
        --depth;
    };
    on_main(frame);
    darwin_dispatch_drain_main_queue();
    waiting_after = darwin_dispatch_main_queue_held();
    check(frames == 1 && deepest == 1, "the second frame waits for the first");
    check(loop_work, "the run loop's own work runs inside a block of the main queue");
    check(held && !waiting_after, "held: only inside a block, while others wait");
    check(g_wakes > 0, "the run loop is woken for the blocks left waiting");
    darwin_dispatch_drain_main_queue();
    check(frames == 2 && deepest == 1, "the second frame runs at the next turn");
}

// A run loop inside -performSelectorOnMainThread: serves the main queue, as on macOS.
static void a_loop_inside_the_loops_work() {
    bool block = false, seen = false;
    on_loop([&] {
        on_main([&] { block = true; });
        darwin_dispatch_drain_main_queue();
        seen = block;
    });
    darwin_dispatch_drain_main_queue();
    check(seen, "a run loop inside the run loop's own work runs main-queue blocks");
    // Unless a block of the main queue is further out.
    bool inner = false, inner_seen = false;
    on_main([&] {
        on_loop([&] {
            on_main([&] { inner = true; });
            darwin_dispatch_drain_main_queue();
            inner_seen = inner;
        });
        darwin_dispatch_drain_main_queue();
    });
    darwin_dispatch_drain_main_queue();
    check(!inner_seen, "not when a main-queue block is further out");
    darwin_dispatch_drain_main_queue();
    check(inner, "that block runs afterwards");
}

// Mario Kart 8 (nxnative) released the global queue once too often, on one of its own workers.
static void released_too_often(void* queue, const char* what) {
    void* done = darwin_dispatch_semaphore_create(0);
    struct Job { void *queue, *done; } job{queue, done};
    for (int round = 0; round < 8; ++round) {
        darwin_dispatch_async_f(queue, &job, +[](void* p) {
            auto* j = static_cast<Job*>(p);
            for (int i = 0; i < 4; ++i) machlator::objc::release_object(static_cast<ObjcObject*>(j->queue));
            darwin_dispatch_semaphore_signal(j->done);
        });
        machlator::objc::release_object(static_cast<ObjcObject*>(queue));
    }
    for (int round = 0; round < 8; ++round) darwin_dispatch_semaphore_wait(done, ~0ull);
    std::atomic<bool> ran{false};
    struct Last { std::atomic<bool>* ran; void* done; } last{&ran, done};
    darwin_dispatch_async_f(queue, &last, +[](void* p) {
        static_cast<Last*>(p)->ran->store(true);
        darwin_dispatch_semaphore_signal(static_cast<Last*>(p)->done);
    });
    darwin_dispatch_semaphore_wait(done, ~0ull);
    check(ran.load(), what);
    check(machlator::objc::retain_count(static_cast<ObjcObject*>(queue)) > 1000, "a queue is never destroyed");
}

int main() {
    darwin_dispatch_set_main_queue_waker(+[] { ++g_wakes; });
    order();
    a_frame_never_starts_inside_a_frame();
    a_loop_inside_the_loops_work();
    released_too_often(darwin_dispatch_get_global_queue(0, 0), "the global queue works on");
    released_too_often(darwin_dispatch_queue_create("a serial one", nullptr), "a serial queue works on");
    std::printf("main queue: %d checks, %d failed\n", g_checks, g_failed);
    std::fflush(stdout);
    std::_Exit(g_failed ? 1 : 0);  // the queues' workers live on
}
