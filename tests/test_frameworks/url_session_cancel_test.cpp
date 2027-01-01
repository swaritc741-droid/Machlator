// cancelling an NSURLSessionTask before resume puts it into canceling at once, starts exactly one worker that
// reports NSURLErrorCancelled, and completes it. The pure resume/cancel decisions come from
// runtime/frameworks/url_session_task.hpp; FakeTask below mirrors the scheduling shape of start_url_task in
// frameworks_foundation_more.inl (one retain, then the callback on a worker thread, never inside cancel).

#include "../../runtime/frameworks/url_session_task.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

namespace {

int g_checks = 0;
int g_failed = 0;

void check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) {
        ++g_failed;
        std::printf("FAIL: %s\n", what);
    }
}
void eq(int64_t got, int64_t want, const char* what) {
    ++g_checks;
    if (got != want) {
        ++g_failed;
        std::printf("FAIL: %s: got %lld, want %lld\n", what, static_cast<long long>(got), static_cast<long long>(want));
    }
}

struct FakeTask {
    std::atomic<int64_t> state{1};  // 0 running, 1 suspended, 2 canceling, 3 completed
    std::atomic<int> starts{0};
    std::atomic<int> retained{0};
    std::atomic<int> callbacks{0};
    std::atomic<int> error{0};
    std::atomic<bool> release{false};
    std::atomic<bool> done{false};
    std::thread::id callback_thread;

    // The shape of start_url_task: a reference for the worker is taken before the thread is made, and the worker's
    // cancellation report is its callback. `release` lets a test look at the task while the worker exists.
    void start() {
        ++starts;
        ++retained;
        std::thread([this] {
            while (!release.load(std::memory_order_acquire)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            if (state.load() == 2) {
                error.store(-999);  // NSURLErrorCancelled
                callback_thread = std::this_thread::get_id();
                ++callbacks;
            }
            state.store(3);
            --retained;
            done.store(true, std::memory_order_release);
        }).detach();
    }

    void cancel() {
        if (machlator::frameworks::url_task_cancel_state(state) == machlator::frameworks::UrlTaskCancel::kUnstarted) start();
    }
    bool resume() {
        if (!machlator::frameworks::url_task_resume_state(state)) return false;
        start();
        return true;
    }
    bool finish() {
        release.store(true, std::memory_order_release);
        if (starts.load() == 0) return false;
        while (!done.load(std::memory_order_acquire)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return true;
    }
};

void check_reported(FakeTask& t, const char* prefix) {
    check(t.finish(), (std::string(prefix) + ": the cancellation is reported").c_str());
    eq(t.callbacks.load(), 1, (std::string(prefix) + ": exactly one cancellation callback").c_str());
    eq(t.error.load(), -999, (std::string(prefix) + ": the error is NSURLErrorCancelled").c_str());
    eq(t.state.load(), 3, (std::string(prefix) + ": the task ends completed").c_str());
    eq(t.retained.load(), 0, (std::string(prefix) + ": the worker's reference is let go").c_str());
}

}  // namespace

int main() {
    const std::thread::id caller = std::this_thread::get_id();

    {
        FakeTask t;
        t.cancel();
        eq(t.state.load(), 2, "cancel before resume enters canceling at once");
        eq(t.starts.load(), 1, "cancel before resume starts one worker");
        eq(t.retained.load(), 1, "that worker holds one reference while it runs");
        check_reported(t, "cancel before resume");
        check(t.callback_thread != caller && t.callback_thread != std::thread::id(),
              "the cancellation callback does not run on the caller's stack inside cancel");
    }
    {
        FakeTask t;
        t.cancel();
        t.cancel();
        eq(t.starts.load(), 1, "cancel twice starts no second worker");
        check_reported(t, "cancel twice");
    }
    {
        FakeTask t;
        t.cancel();
        check(!t.resume(), "resume after cancel is refused");
        eq(t.starts.load(), 1, "cancel then resume causes no second start");
        check_reported(t, "cancel then resume");
    }
    {
        FakeTask t;
        check(t.resume(), "a suspended task resumes");
        t.cancel();
        eq(t.state.load(), 2, "cancel of a running task enters canceling");
        eq(t.starts.load(), 1, "cancel of a running task starts no second worker");
        check_reported(t, "cancel running");
    }
    {
        FakeTask first, second;
        for (FakeTask* t : {&first, &second}) {
            if (machlator::frameworks::url_task_cancel_state(t->state) == machlator::frameworks::UrlTaskCancel::kUnstarted) t->start();
        }
        eq(first.starts.load(), 1, "invalidateAndCancel starts its first unstarted task once");
        eq(second.starts.load(), 1, "invalidateAndCancel starts its second unstarted task once");
        for (FakeTask* t : {&first, &second}) {
            if (machlator::frameworks::url_task_cancel_state(t->state) == machlator::frameworks::UrlTaskCancel::kUnstarted) t->start();
        }
        eq(first.starts.load() + second.starts.load(), 2, "a repeated invalidateAndCancel starts nothing again");
        check_reported(first, "invalidate first");
        check_reported(second, "invalidate second");
    }

    int race_failures = 0;
    for (int i = 0; i < 100; ++i) {
        FakeTask t;
        std::thread a([&] { t.cancel(); });
        std::thread b([&] { t.resume(); });
        a.join();
        b.join();
        if (t.starts.load() != 1 || !t.finish() || t.callbacks.load() != 1 || t.error.load() != -999 || t.state.load() != 3) {
            ++race_failures;
        }
    }
    eq(race_failures, 0, "racing cancel and resume start exactly one worker every time");

    std::printf("url session cancel: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
