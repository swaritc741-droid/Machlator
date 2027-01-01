#pragma once

// A garbage collector stops the other threads wherever they are (thread_suspend, or a signal whose handler waits) and may
// ask the system for memory while they stand: its list of objects to look at has grown, say. On macOS that is a system
// call and nothing more. Here mmap and its relatives keep books under a lock, and a thread stopped with that lock would
// hold up the collector for good. Under a NoStop the stop is put off until the thread is out.

#include <atomic>
#include <cerrno>
#include <csignal>
#include <iterator>

#include <sys/syscall.h>
#include <unistd.h>

namespace machlator::darwin {

inline constinit thread_local int t_no_stop = 0;     // NoStops this thread is under
inline constinit thread_local int t_stops_late = 0;  // signals that wait for the end of the last one
inline constinit thread_local siginfo_t t_late_stops[4] = {};

// In the handler of such a signal: true when it has to return at once; the signal comes again.
inline bool stop_put_off(int sig, const siginfo_t* info) {
    if (t_no_stop == 0 || !info) return false;
    for (int i = 0; i < t_stops_late; ++i) {
        if (t_late_stops[i].si_signo == sig) return true;  // it waits already
    }
    if (t_stops_late == static_cast<int>(std::size(t_late_stops))) return false;
    t_late_stops[t_stops_late] = *info;
    t_late_stops[t_stops_late].si_signo = sig;
    std::atomic_signal_fence(std::memory_order_seq_cst);
    ++t_stops_late;
    return true;
}

inline void send_late_stops() {
    const int saved_errno = errno;
    sigset_t all, before;
    sigfillset(&all);
    if (pthread_sigmask(SIG_SETMASK, &all, &before) != 0) return;
    for (int i = 0; i < t_stops_late; ++i) {
        syscall(SYS_rt_tgsigqueueinfo, getpid(), static_cast<pid_t>(syscall(SYS_gettid)), t_late_stops[i].si_signo,
                &t_late_stops[i]);
    }
    t_stops_late = 0;
    pthread_sigmask(SIG_SETMASK, &before, nullptr);  // here they come
    errno = saved_errno;
}

struct NoStop {
    NoStop() {
        ++t_no_stop;
        std::atomic_signal_fence(std::memory_order_seq_cst);
    }
    ~NoStop() {
        std::atomic_signal_fence(std::memory_order_seq_cst);
        --t_no_stop;
        std::atomic_signal_fence(std::memory_order_seq_cst);
        if (__builtin_expect(t_stops_late, 0) && t_no_stop == 0) send_late_stops();
    }
    NoStop(const NoStop&) = delete;
    NoStop& operator=(const NoStop&) = delete;
};

}  // namespace machlator::darwin
