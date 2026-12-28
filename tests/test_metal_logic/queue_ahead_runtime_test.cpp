// The runtime's side of the second command queue rule (metal_runtime_submit_queue_ahead.inl) with its real threads and locks:
// a thread stands for the GPU, the rest of the Metal runtime is what this file declares. The rule alone, without a clock:
// queue_ahead_test.cpp. Built and run by run_metal_logic_test.py.

#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../../runtime/graphics/metal/metal_runtime_queue_ahead.hpp"

static std::atomic<int> g_failed{0};
#define CHECK(x) \
    do { \
        if (!(x)) { \
            std::printf("FAILED %s:%d  %s\n", __FILE__, __LINE__, #x); \
            ++g_failed; \
        } \
    } while (0)

// --- what the runtime around it looks like from there --------------------------------------------------------------

static std::mutex g_log_mtx;
static std::string g_log;
__attribute__((format(printf, 2, 3))) static void log_line(const char*, const char* fmt, ...) {
    char text[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    std::lock_guard lock(g_log_mtx);
    g_log += text;
    g_log += '\n';
}
static std::string take_log() {
    std::lock_guard lock(g_log_mtx);
    return std::exchange(g_log, {});
}
#define MLR_LOGI(...) log_line(__VA_ARGS__)
#define MLR_LOGW(...) log_line(__VA_ARGS__)
#define VK_NULL_HANDLE nullptr

namespace machlator::darwin {
void apply_runtime_thread_policy(const char*) {}
namespace placement {
void note_commit() {}
}  // namespace placement
}  // namespace machlator::darwin

namespace machlator::objc {
struct ObjcObject {
    std::atomic<int> refs{1};
    std::atomic<int>* alive = nullptr;
};
struct AutoreleasePoolScope {
    AutoreleasePoolScope() {}
    ~AutoreleasePoolScope() {}
};
void retain_object(ObjcObject* o) { o->refs.fetch_add(1); }
void release_object(ObjcObject* o);
}  // namespace machlator::objc

namespace machlator::gfx::framegen {
// No armed() here: with a Lossless.dll and frame generation off it is true all the time, and says nothing about frames.
std::atomic<bool> g_wanted{false};
bool wanted() { return g_wanted.load(); }
}  // namespace machlator::gfx::framegen

namespace machlator::gfx::metal {
namespace {
constexpr const char* kTag = "test";

struct MlrMTLCommandBuffer : objc::ObjcObject {
    bool told = false;  // staging_check::on_game_commit
    const void* queue = nullptr;
    void* cmd = this;
    void* pending_present = nullptr;
    void* acquire_sem = nullptr;
    bool signals_event = false, skip_in_flight_wait = false, apart = false, goes_on = false;
    std::vector<int> host_read_writes;
    std::atomic<bool> has_compute{false}, has_render{false}, beyond_compute{false};
    int32_t commit_tid = 0;
    uint64_t submit_seq = 0;
    int64_t submit_ns = 0, commit_call_ns = 0;
    // Of this test.
    int id = 0;
    int64_t runs_ns = 0;
    int event = 0;         // which of the two, and ...
    uint64_t signals = 0;  // ... the value it gets
};

struct PendingPresent {
    bool active = false, skip_in_flight_wait = false;
    int32_t game_tid = 0;
    uint64_t submit_seq = 0;
};

int64_t mono_now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
void sleep_ns(int64_t ns) { std::this_thread::sleep_for(std::chrono::nanoseconds(ns)); }

namespace mtl_events { std::atomic<uint32_t> g_used{0}; }
namespace enqueue_order { std::atomic<uint32_t> g_used{0}; }
namespace ev_order { std::atomic<uint64_t> g_waits{0}; }
namespace low_latency { std::atomic<bool> g_on{false}; }
namespace limit_at_present { std::atomic<bool> g_on{false}; }
namespace heapmem { bool tex_place_on() { return false; } }
namespace external_fg { bool active(int64_t) { return false; } }
namespace game_fg { bool active(int64_t) { return false; } }
namespace scheduled_dispatch { thread_local bool t_handler_thread = false; }
namespace plain_present_stats { void note_wait(int64_t) {} }
namespace staging_check { void on_game_commit(MlrMTLCommandBuffer* cb) { cb->told = true; } }
namespace stage0 {
enum PaceKind { kPaceInFlight };
void note_pace(PaceKind, int64_t, int64_t) {}
}  // namespace stage0
thread_local bool t_completion_thread = false;
std::atomic<bool> g_submit_failed{false};
bool legacy_recording_lock() { return false; }
bool fsr_present_on() { return false; }

void cb_commit_final(MlrMTLCommandBuffer* cb, PendingPresent& pp);
bool cb_may_join(const MlrMTLCommandBuffer* cb);
void cb_commit_joined(const std::vector<MlrMTLCommandBuffer*>& first, MlrMTLCommandBuffer* last, PendingPresent& pp);
void present_after_commit(const PendingPresent& pp);

std::mutex g_done_mtx;
std::condition_variable g_done_cv;
uint64_t g_done_seq = 0, g_event[2]{};  // under g_done_mtx

namespace in_flight {
std::mutex g_mtx;
uint64_t g_last = 0;
uint64_t push(uint64_t seq) {
    std::lock_guard lock(g_mtx);
    return std::exchange(g_last, seq);
}
uint64_t last() {
    std::lock_guard lock(g_mtx);
    return g_last;
}
int64_t wait(uint64_t seq) {
    std::unique_lock lock(g_done_mtx);
    g_done_cv.wait(lock, [seq] { return g_done_seq >= seq; });
    return 0;
}
}  // namespace in_flight

#include "../../runtime/graphics/metal/metal_runtime_submit_queue_ahead.inl"

// --- the GPU, -commit, the present ----------------------------------------------------------------------------------

std::mutex g_submit_mtx;
uint64_t g_seq = 0;              // under g_submit_mtx, both
std::vector<int> g_order;        // the ids as they were submitted
std::mutex g_gpu_mtx;
std::condition_variable g_gpu_cv;
std::deque<MlrMTLCommandBuffer*> g_gpu;  // under g_gpu_mtx
std::atomic<int64_t> g_idle_ns{0};
std::atomic<int> g_alive{0};
std::atomic<uint64_t> g_presents{0}, g_joined{0};
std::atomic<int64_t> g_present_takes_ns{0};  // the next present_after_commit: the log lines of ten seconds
std::atomic<uint64_t> g_last_present{0};

void gpu_main() {
    t_completion_thread = true;
    int64_t free_at = mono_now_ns();
    for (;;) {
        std::vector<MlrMTLCommandBuffer*> all;  // one submission: nothing is told before all of it is done
        {
            std::unique_lock lock(g_gpu_mtx);
            do {
                g_gpu_cv.wait(lock, [] { return !g_gpu.empty(); });
                all.push_back(g_gpu.front());
                g_gpu.pop_front();
            } while (all.back()->goes_on);
        }
        const int64_t start = std::max(free_at, all.back()->submit_ns);
        g_idle_ns.fetch_add(start - free_at);
        free_at = start;
        for (const MlrMTLCommandBuffer* cb : all) free_at += cb->runs_ns;
        if (const int64_t left = free_at - mono_now_ns(); left > 0) sleep_ns(left);
        const int64_t done = mono_now_ns();
        for (MlrMTLCommandBuffer* cb : all) {
            queue_ahead::on_done(cb, cb->submit_seq, cb == all.front() ? free_at - start : 0, done);
            {
                std::lock_guard lock(g_done_mtx);
                g_done_seq = cb->submit_seq;
                g_event[cb->event] = std::max(g_event[cb->event], cb->signals);
            }
            g_done_cv.notify_all();
            objc::release_object(cb);
        }
    }
}

void busy(int64_t ns) {
    for (const int64_t end = mono_now_ns() + ns; mono_now_ns() < end;) {}
}
void cb_submit_locked(MlrMTLCommandBuffer* cb) {  // under g_submit_mtx
    if (queue_ahead::t_pump) CHECK(cb->told);  // held: the upload check knew of it at the game's -commit
    cb->submit_seq = ++g_seq;
    cb->submit_ns = mono_now_ns();
    queue_ahead::on_number(cb);
    g_order.push_back(cb->id);
    {
        std::lock_guard gpu(g_gpu_mtx);
        g_gpu.push_back(cb);
    }
    g_gpu_cv.notify_one();
}
void cb_commit(const std::vector<MlrMTLCommandBuffer*>& first, MlrMTLCommandBuffer* cb, PendingPresent& pp) {
    for (MlrMTLCommandBuffer* f : first) {
        CHECK(!f->pending_present && !f->signals_event && f->host_read_writes.empty());
        objc::retain_object(f);
        f->goes_on = true;
    }
    objc::retain_object(cb);  // the GPU's
    pp.active = cb->pending_present != nullptr;
    pp.skip_in_flight_wait = cb->skip_in_flight_wait;
    std::lock_guard lock(g_submit_mtx);
    for (MlrMTLCommandBuffer* f : first) cb_submit_locked(f);
    cb_submit_locked(cb);
    pp.submit_seq = cb->submit_seq;
}
void cb_commit_final(MlrMTLCommandBuffer* cb, PendingPresent& pp) {
    if (queue_ahead::on_own_thread()) busy(150'000);  // what one costs that thread on the phone
    else cb->commit_tid = static_cast<int32_t>(gettid());
    cb_commit({}, cb, pp);
}
bool cb_may_join(const MlrMTLCommandBuffer* cb) { return cb->id % 11 != 0; }  // some may not
void cb_commit_joined(const std::vector<MlrMTLCommandBuffer*>& first, MlrMTLCommandBuffer* last, PendingPresent& pp) {
    CHECK(!first.empty() && queue_ahead::on_own_thread());
    for (const MlrMTLCommandBuffer* f : first) CHECK(cb_may_join(f));
    busy(100'000 + 50'000 * static_cast<int64_t>(first.size() + 1));
    g_joined.fetch_add(first.size());
    cb_commit(first, last, pp);
}

void present_after_commit(const PendingPresent& pp) {
    if (const int64_t ns = g_present_takes_ns.exchange(0); ns != 0) sleep_ns(ns);
    CHECK(g_last_present.exchange(pp.submit_seq) < pp.submit_seq);  // in their order, whichever thread it is
    g_presents.fetch_add(1);
    const uint64_t before = in_flight::push(pp.submit_seq);
    if (!pp.skip_in_flight_wait) in_flight::wait(before);
}

void commit(MlrMTLCommandBuffer* cb) {
    cb->commit_call_ns = mono_now_ns();
    if (!queue_ahead::admit(cb)) return;
    PendingPresent pp;
    cb_commit_final(cb, pp);
    if (pp.active) present_after_commit(pp);
}

void wait_event(int event, uint64_t value) {
    std::unique_lock lock(g_done_mtx);
    g_done_cv.wait(lock, [event, value] { return g_event[event] >= value; });
}

// -waitUntilCompleted
void wait_completed(const MlrMTLCommandBuffer* cb) {
    queue_ahead::wait_for(cb);
    in_flight::wait(cb->submit_seq);
}

// --- the game: Death Stranding's frame as the runs 124728 and 174427 show it (queue_ahead_test.cpp) -----------------
// The main thread: works on, -waitUntilCompleted for the first command buffer of the frame before (done long ago), works on,
// waits for that frame's depth pyramid, commits two command buffers of culling in a queue of their own, waits for them,
// encodes the frame and commits it at once: forty-two command buffers, 25 ms of GPU work.
constexpr int kFrame[] = {300, 150, 400, 150, 200, 350, 300, 250, 300, 7400, 500, 200, 200, 200, 200, 200, 400, 400, 400, 500, 300,
                          200, 500, 1300, 400, 1400, 300, 1600, 500, 300, 400, 300, 300, 1300, 1500, 200, 200, 200, 200, 200, 200, 200};
constexpr int kFrameN = static_cast<int>(std::size(kFrame)), kPyramid = 10;

int g_frames_queue, g_other_queue;

struct Game {
    std::vector<int> frames;  // the ids of everything but the culling, in the order of -commit
    std::vector<int> culls;
    int ids = 0;
    uint64_t event = 0, pyramids = 0;
    int64_t waited = 0;
    double cpu = 1.0;  // 1: as fast as in 124728
    MlrMTLCommandBuffer* first = nullptr;  // of the frame before, retained

    void work(int64_t us) { sleep_ns(static_cast<int64_t>(static_cast<double>(us) * 1000 * cpu)); }

    MlrMTLCommandBuffer* make(const void* queue, int64_t runs_ns) {
        auto* cb = new MlrMTLCommandBuffer;
        cb->alive = &g_alive;
        g_alive.fetch_add(1);
        cb->queue = queue;
        cb->runs_ns = runs_ns;
        cb->id = ++ids;
        return cb;
    }
    void frame(const std::function<void(int, MlrMTLCommandBuffer*)>& at = {}) {
        work(6500);
        if (first) {
            wait_completed(first);
            objc::release_object(std::exchange(first, nullptr));
        }
        work(2600);
        wait_event(1, pyramids);
        work(300);
        for (int i = 0; i < 2; ++i) {
            MlrMTLCommandBuffer* cb = make(&g_other_queue, 250'000);
            cb->has_compute = true;
            cb->signals_event = true;
            cb->signals = ++event;
            culls.push_back(cb->id);
            commit(cb);
            objc::release_object(cb);
        }
        const int64_t t0 = mono_now_ns();
        wait_event(0, event);
        waited += mono_now_ns() - t0;
        work(5200);
        for (int i = 0; i < kFrameN; ++i) {
            MlrMTLCommandBuffer* cb = make(&g_frames_queue, kFrame[i] * 1000);
            cb->has_render = true;
            cb->beyond_compute = true;
            if (i == 0) objc::retain_object(first = cb);
            if (i == kPyramid) {
                cb->event = 1;
                cb->signals = ++pyramids;
                cb->signals_event = true;
            }
            if (i == 20) cb->host_read_writes.push_back(1);  // copies a texture for the CPU
            if (i + 1 == kFrameN) cb->pending_present = cb;
            frames.push_back(cb->id);
            commit(cb);
            if (at) at(i, cb);
            objc::release_object(cb);
        }
    }
    // Until all of it is done; then everything went out once, the frames in the order of -commit, and nothing is left over.
    void finish() {
        if (first) objc::release_object(std::exchange(first, nullptr));
        for (int n = 0; n < 5000; ++n) {
            {
                std::lock_guard lock(g_submit_mtx);
                if (g_order.size() == frames.size() + culls.size()) break;
            }
            sleep_ns(1'000'000);
        }
        uint64_t last;
        {
            std::lock_guard lock(g_submit_mtx);
            last = g_seq;
            CHECK(g_order.size() == frames.size() + culls.size());
            std::vector<int> f, c;
            for (int id : g_order) (std::binary_search(culls.begin(), culls.end(), id) ? c : f).push_back(id);
            CHECK(f == frames);
            CHECK(c == culls);
        }
        in_flight::wait(last);
        for (int n = 0; n < 2000 && g_alive.load() != 0; ++n) sleep_ns(1'000'000);
        CHECK(g_alive.load() == 0);
        CHECK(!queue_ahead::any_held());
    }
};

struct Result {
    double idle_ms = 0, wait_ms = 0, frame_ms = 0;
    int failed = 0;
};

Result play(bool on) {
    constexpr int kFrames = 48, kFrom = 12;
    std::thread(gpu_main).detach();
    Game g;
    g.cpu = on ? 1.23 : 1.0;  // the speed of the run the switch was on in
    int64_t t0 = 0, idle0 = 0;
    for (int f = 0; f < kFrames; ++f) {
        if (f == kFrom) {
            t0 = mono_now_ns();
            idle0 = g_idle_ns.load();
            g.waited = 0;
            queue_ahead::log_window(1.0, 1);
            take_log();
        }
        if (on && f == kFrames / 2) g_present_takes_ns = 76'000'000;  // as in 174427 at 17:45:09
        g.frame();
    }
    constexpr double kN = kFrames - kFrom;
    Result r;
    r.frame_ms = static_cast<double>(mono_now_ns() - t0) / kN / 1e6;
    r.idle_ms = static_cast<double>(g_idle_ns.load() - idle0) / kN / 1e6;
    r.wait_ms = static_cast<double>(g.waited) / kN / 1e6;
    queue_ahead::log_window(1.0, static_cast<uint64_t>(kN));
    const std::string log = take_log();
    CHECK(log.find(on ? "(goes in front)" : "(in the order of -commit: switched off)") != std::string::npos);
    std::printf("%s", log.c_str());
    g.finish();
    CHECK(g_presents.load() == kFrames);
    std::printf("%.1f command buffers a frame in one submission with the next\n", static_cast<double>(g_joined.load()) / kFrames);
    CHECK(on ? g_joined.load() > 8 * kFrames : g_joined.load() == 0);
    return r;
}

// What comes in between: frame generation switched on and off, the game asking for its next drawable or waiting for a command
// buffer that is held, low latency, MTLEvents.
Result disturb(bool) {
    std::thread(gpu_main).detach();
    Game g;
    int held_seen = 0;
    const auto count = [&held_seen](int, MlrMTLCommandBuffer*) { held_seen += queue_ahead::any_held() ? 1 : 0; };
    for (int f = 0; f < 8; ++f) g.frame(count);
    CHECK(held_seen > 0);
    for (int f = 0; f < 3; ++f) {
        g.frame([](int i, MlrMTLCommandBuffer* cb) {
            if (i == 20) queue_ahead::let_go();  // -nextDrawable found no image
            if (i == 30) wait_completed(cb);
        });
    }
    // In the middle of a frame that is held; the present of the one before keeps its thread, and this one's comes after it.
    g.frame();
    g_present_takes_ns = 60'000'000;
    g.frame([](int i, MlrMTLCommandBuffer*) {
        if (i == 25) framegen::g_wanted = true;
    });
    held_seen = 0;
    for (int f = 0; f < 3; ++f) g.frame(count);
    CHECK(held_seen == 0);
    queue_ahead::log_window(1.0, 1);
    CHECK(take_log().find("(in the order of -commit: frame generation is on)") != std::string::npos);
    framegen::g_wanted = false;
    held_seen = 0;
    for (int f = 0; f < 3; ++f) g.frame(count);
    CHECK(held_seen > 0);
    low_latency::g_on = true;
    for (int f = 0; f < 2; ++f) g.frame();
    queue_ahead::log_window(1.0, 1);
    CHECK(take_log().find("(in the order of -commit: low latency is on)") != std::string::npos);
    low_latency::g_on = false;
    for (int f = 0; f < 3; ++f) g.frame();
    // The first MTLEvent of the run, in the middle of a frame.
    g.frame([](int i, MlrMTLCommandBuffer*) {
        if (i != 25) return;
        mtl_events::g_used = 1;
        queue_ahead::wait_empty();
        CHECK(!queue_ahead::any_held());
    });
    held_seen = 0;
    for (int f = 0; f < 2; ++f) g.frame(count);
    CHECK(held_seen == 0);
    g.finish();
    return {};
}

// The switch is read once in a run, so every case has a process of its own.
Result in_child(bool on, Result (*fn)(bool)) {
    int fd[2];
    if (pipe(fd) != 0) std::abort();
    std::fflush(stdout);
    const pid_t pid = fork();
    if (pid == 0) {
        if (on) setenv("MACHLATOR_QUEUE_AHEAD", "1", 1);
        else unsetenv("MACHLATOR_QUEUE_AHEAD");
        alarm(40);  // a thread that waits for ever
        Result r = fn(on);
        r.failed = g_failed.load();
        std::fflush(stdout);
        const ssize_t n = write(fd[1], &r, sizeof(r));
        _exit(n == static_cast<ssize_t>(sizeof(r)) ? 0 : 1);
    }
    close(fd[1]);
    Result r;
    const bool whole = read(fd[0], &r, sizeof(r)) == static_cast<ssize_t>(sizeof(r));
    close(fd[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    CHECK(whole && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(r.failed == 0);
    return r;
}
}  // namespace

int run() {
    // Times of real threads: on a busy PC a second and a third try.
    bool as_wanted = false;
    for (int n = 0; n < 3 && !as_wanted; ++n) {
        const Result off = in_child(false, play), on = in_child(true, play);
        std::printf("switched off: GPU idle %.1f ms a frame, waited %.1f ms for the culling, a frame %.1f ms\n", off.idle_ms, off.wait_ms,
                    off.frame_ms);
        std::printf("switched on:  GPU idle %.1f ms a frame, waited %.1f ms for the culling, a frame %.1f ms\n", on.idle_ms, on.wait_ms,
                    on.frame_ms);
        as_wanted = off.idle_ms > 3.0 && on.idle_ms < 1.5 && on.wait_ms < off.wait_ms / 2 && on.frame_ms < off.frame_ms - 3.0;
    }
    CHECK(as_wanted);
    in_child(true, disturb);
    std::printf(g_failed ? "queue_ahead_runtime: %d checks FAILED\n" : "queue_ahead_runtime: all checks passed\n", g_failed.load());
    return g_failed ? 1 : 0;
}
}  // namespace machlator::gfx::metal

namespace machlator::objc {
void release_object(ObjcObject* o) {
    if (o->refs.fetch_sub(1) != 1) return;
    o->alive->fetch_sub(1);
    delete static_cast<gfx::metal::MlrMTLCommandBuffer*>(o);
}
}  // namespace machlator::objc

int main() { return machlator::gfx::metal::run(); }
