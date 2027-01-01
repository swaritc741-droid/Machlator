#pragma once

// The resume/cancel state decisions of an NSURLSessionTask, without the ObjC object and its worker around it
// (tests/test_frameworks).

#include <atomic>
#include <cstdint>

namespace machlator::frameworks {

enum class UrlTaskCancel : uint8_t {
    kRunning,    // already running: its worker reports the cancellation
    kUnstarted,  // never resumed: a worker has to report the cancellation now
    kNoStart,    // already canceling or completed: nothing new is started
};

// -resume: only a suspended task starts. true = the caller starts its worker.
inline bool url_task_resume_state(std::atomic<int64_t>& state) {
    int64_t suspended = 1;
    return state.compare_exchange_strong(suspended, 0);
}

// -cancel: a running task is marked canceling for the worker it already has; a suspended one is marked canceling too
// and needs a worker whose only work is to report NSURLErrorCancelled.
inline UrlTaskCancel url_task_cancel_state(std::atomic<int64_t>& state) {
    int64_t seen = state.load();
    for (;;) {
        if (seen == 0) {
            if (state.compare_exchange_strong(seen, 2)) return UrlTaskCancel::kRunning;
            continue;
        }
        if (seen == 1) {
            if (state.compare_exchange_strong(seen, 2)) return UrlTaskCancel::kUnstarted;
            continue;
        }
        return UrlTaskCancel::kNoStart;
    }
}

}  // namespace machlator::frameworks
