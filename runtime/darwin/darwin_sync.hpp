#pragma once

// Futex-based synchronisation for the Darwin layer (runtime audit D1, D3, D8; docs/runtime-audit.md, stage 2 item 3).
//
// FutexSemaphore is the counting semaphore behind dispatch_semaphore (darwin_dispatch.cpp) and the Mach semaphores
// (darwin_threads.cpp). It follows libdispatch's own design (a signed count whose negative values are waiters, and a
// count handed to exactly one waiter): a signal with nobody waiting is one atomic operation and no system call, a wait
// with a free count is one CAS, a waiter spins briefly before it sleeps, a signal wakes ONE sleeper, and a timed wait
// that expires while a signal hands it the count either takes that count or withdraws, in one CAS, so no count is lost.
//
// unfair_lock_* serve os_unfair_lock with the lock word layout the runtime always used (0 free, 1 held, 2 held with
// possible sleepers; a private futex on the word), plus a bounded adaptive spin before sleeping.
//
// A signal does not wake a thread for every count it hands over (0.3.72, set_wake_chain): see FutexSemaphore::signal.
// Where waits are usually over within tens of microseconds a waiter stays awake for them (0.3.73), with its core
// standing still rather than spinning (0.3.75): see wait_registered.
//
// set_legacy_sync(true) (launcher debug mode "Runtime A/B", set by the runner before any game thread exists) puts
// dispatch semaphores, Mach semaphores and os_unfair_lock back on the code paths used before stage 2.

#include <pthread.h>

#include <atomic>
#include <cstdint>
#include <ctime>
#include <vector>

namespace machlator::darwin {

// A/B switch: true = the pre-stage-2 implementations (std::mutex + condition_variable dispatch semaphores, bionic
// sem_t Mach semaphores, os_unfair_lock without a spin). Called once by the runner before the game's threads exist;
// without a call the futex path is used. The mode is logged once.
void set_legacy_sync(bool legacy);

// A/B switch, before the game's threads exist: false = every signal wakes one sleeper itself, as before 0.3.72, and a
// waiter sleeps after the fixed short spin whatever its semaphore's waits are like (so no waiting in place either).
void set_wake_chain(bool on);

namespace detail {
extern std::atomic<bool> g_legacy_sync;
extern std::atomic<void (*)() noexcept> g_before_sleep;
}  // namespace detail

// Called by a thread before it sleeps in one of the waits here (the runner sets OpenGL's, gfx::gl::before_sleep).
inline void set_before_sleep(void (*fn)() noexcept) { detail::g_before_sleep.store(fn, std::memory_order_release); }
inline void before_sleep() noexcept {
    if (auto* const fn = detail::g_before_sleep.load(std::memory_order_acquire)) fn();
}

// --- What each thread waits for, for the log ("Thread waits"; performance diagnostics alone) ---------------------------
// A frame of a program for Intel is often long while no thread of it is busy: each waits for another. The kernel says how
// long a thread slept, these say for what, and for semaphores and condition variables which thread ended the wait.
enum class WaitFor : uint8_t { kSemaphore, kCondition, kTime, kRunLoop, kPicture };
inline constexpr size_t kWaitKinds = 5;
struct ThreadWaits {
    struct By {
        int tid = 0;
        uint64_t ns = 0;
    };
    int tid = 0;
    uint64_t ns[kWaitKinds] = {};
    uint32_t count[kWaitKinds] = {};
    By by[6];  // who ended them, in no order; tid 0: no more
};
void set_count_waits(bool on);
std::vector<ThreadWaits> take_thread_waits();  // since the last call; one caller

namespace detail {
extern std::atomic<bool> g_count_waits;
}
inline bool counting_waits() noexcept { return detail::g_count_waits.load(std::memory_order_relaxed); }

// Around a wait. One inside another belongs to the outer one.
class WaitNote {
public:
    explicit WaitNote(WaitFor kind) noexcept {
        if (counting_waits()) begin(kind);
    }
    ~WaitNote() {
        if (on_) end();
    }
    WaitNote(const WaitNote&) = delete;
    WaitNote& operator=(const WaitNote&) = delete;
    void ended_by(int tid) noexcept { by_ = tid; }

private:
    void begin(WaitFor kind) noexcept;
    void end() noexcept;
    uint64_t from_ = 0;
    int by_ = 0;
    WaitFor kind_ = WaitFor::kSemaphore;
    bool on_ = false;
};

// True on a thread that runs blocks of dispatch queues (darwin_dispatch.cpp).
bool on_dispatch_worker() noexcept;

inline bool legacy_sync() noexcept { return detail::g_legacy_sync.load(std::memory_order_relaxed); }

// Logs the synchronisation mode the first time it is called (set_legacy_sync, or the first semaphore created).
void log_sync_mode_once();

// Which user a semaphore belongs to, for the statistics line.
enum class SemKind : uint8_t { Dispatch = 0, Mach = 1, Other = 2 };

// On cache lines of its own (40 bytes otherwise): a pool of workers has a semaphore each, made one after the other, and a
// signal to one would disturb the thread that spins or stands still on its neighbour.
class alignas(64) FutexSemaphore {
public:
    explicit FutexSemaphore(int32_t initial = 0, SemKind kind = SemKind::Other) noexcept;
    FutexSemaphore(const FutexSemaphore&) = delete;
    FutexSemaphore& operator=(const FutexSemaphore&) = delete;

    // Re-initialises a semaphore no thread is using (see idle()). Counts are >= 0: a negative initial value means
    // registered waiters in this design, so callers refuse it (Darwin does too) and it is clamped to 0 here.
    void reset(int32_t initial) noexcept;

    // A semaphore from a pool whose memory is reused for semaphores only and never goes back to the heap. A signaller
    // still looks at the semaphore (who sleeps, who is on the way) after the waiter it released has returned - and
    // perhaps destroyed it, which a program may do right after its wait. give_back(): no thread waits on it any more.
    static FutexSemaphore* take(int32_t initial, SemKind kind);
    static void give_back(FutexSemaphore* sem);

    // Adds one count. With a waiter the count is handed to exactly one of them and true is returned (the
    // dispatch_semaphore_signal "a thread was woken" result); with none it stays free and false is returned.
    bool signal() noexcept;
    // Releases every waiter registered now (each gets a count) and leaves the count at 0, as Mach
    // semaphore_signal_all does; returns how many were released. With nobody waiting the count is unchanged.
    uint32_t signal_all() noexcept;

    bool try_wait() noexcept;
    void wait() noexcept;
    // `deadline` is absolute CLOCK_MONOTONIC. False = timed out (the semaphore is then as if never waited on).
    bool wait_until(const timespec& deadline) noexcept;
    // Relative timeout in nanoseconds (<= 0: try_wait).
    bool wait_for_ns(int64_t ns) noexcept;
    // A wait that thread_abort can end (Mach semaphore_wait / semaphore_timedwait): ends without a count, as a timeout
    // does, once *abort_word differs from abort_seen (null: never). ns < 0: no time limit; 0: try_wait.
    // `slice()` true: sleep at most 50 ms at a time, looking at the word between (see thread_aborts_made); asked before
    // every sleep.
    enum class WaitResult : uint8_t { Got, TimedOut, Aborted };
    WaitResult wait_abortable(int64_t ns, const std::atomic<uint32_t>* abort_word, uint32_t abort_seen,
                              bool (*slice)() noexcept) noexcept;

    // Diagnostics. count(): > 0 free counts, < 0 minus the waiters still owed a count.
    int32_t count() const noexcept;
    // No waiter registered, no handed-over count pending, nobody asleep: safe to reset().
    bool idle() const noexcept;

private:
    static constexpr uint32_t kAvgWaitStart = 200'000;  // a new one: no long spin until its waits prove short
    static constexpr int32_t kInPlaceGainStart = -15'000;
    struct AbortWatch {
        const std::atomic<uint32_t>* word;
        uint32_t seen;
        bool (*slice)() noexcept;
        bool aborted;  // out
    };
    bool wait_registered(const timespec* deadline, AbortWatch* abort = nullptr) noexcept;
    uint64_t spin_budget_ns() const noexcept;
    void note_wait(uint64_t ns) noexcept;
    void wake_sleepers(uint32_t on_the_way, int count, bool by_woken) noexcept;
    void woken_arrived() noexcept;
    bool take_handoff() noexcept;
    uint32_t* futex_word() noexcept;

    // High 32 bits: the count (int32, negative = registered waiters not yet served). Low 32 bits: counts handed to
    // registered waiters and not yet taken ("handoffs"); this half is the futex word sleepers wait on.
    std::atomic<uint64_t> state_;
    std::atomic<uint32_t> sleepers_{0};  // threads that may be inside FUTEX_WAIT (signal skips the wake when 0)
    std::atomic<uint32_t> waking_{0};    // threads woken and not running yet (never more than there are)
    std::atomic<uint64_t> wake_clock_{0};  // spin clock at the last wake
    std::atomic<uint32_t> avg_wait_ns_{kAvgWaitStart};  // how long its waits last: a moving average, clipped
    std::atomic<int32_t> in_place_gain_ns_{kInPlaceGainStart};  // what not sleeping gains a wait: a moving average
    std::atomic<int32_t> signalled_by_{0};  // the thread that last handed a count over (counting_waits)
    // Atomic: a signaller may still read it for the statistics while the pool gives the semaphore to its next user.
    std::atomic<SemKind> kind_;
    unsigned kind() const noexcept { return static_cast<unsigned>(kind_.load(std::memory_order_relaxed)); }
};

// The condition variable behind the game's pthread_cond_t (0.5.14). Bionic's puts every waiter to sleep at once, and every
// signal to it is a system call of the thread that signals. A game that hands its render thread work in small pieces
// (The Witcher: 10 000 waits a second, each some 50 us) spent half of its main thread's time on those. This one is made
// as bionic's is, a number every signal changes, with two differences: a thread whose waits are short on the whole stays
// awake for up to 100 us, its core standing still, as FutexSemaphore's waiters do; and a signal with nobody asleep is one
// atomic operation.
//   state_ = number (high half, the futex word) | sleepers (low half). A signal is one fetch_add and, with sleepers,
//   FUTEX_WAKE on the address, after which it takes the threads it woke off the sleepers; a thread that leaves its sleep any
//   other way (deadline, number changed) takes itself off. The woken thread may have destroyed the variable by then: its
//   memory stays a CondVar's (see take()), and the count is right whoever has it next.
//   A waiter reads the number while it still holds the mutex, so no signal after that is missed.
// A cache line each: a write to a neighbour would end the wait of a core that stands still here (wait_for_write), and
// signals from several threads to different variables would share a line.
class alignas(64) CondVar {
public:
    CondVar() = default;
    CondVar(const CondVar&) = delete;
    CondVar& operator=(const CondVar&) = delete;

    // `deadline` is absolute on `clock` (CLOCK_REALTIME or CLOCK_MONOTONIC); null: none. 0, ETIMEDOUT, EINVAL for a
    // deadline that is no time, or what unlocking the mutex gave. May return 0 without a signal, as POSIX allows.
    int wait(pthread_mutex_t* m, clockid_t clock, const timespec* deadline) noexcept;
    void signal() noexcept { wake(1); }
    void broadcast() noexcept { wake(INT32_MAX); }

    // From a pool whose memory is used for these only: a thread on its way out of a wait still takes itself off the
    // sleepers after another one has destroyed the variable (allowed right after a broadcast). The state goes on.
    static CondVar* take();
    static void give_back(CondVar* c);

private:
    void wake(int count) noexcept;
    uint32_t* futex_word() noexcept { return reinterpret_cast<uint32_t*>(&state_) + 1; }  // little endian

    std::atomic<uint64_t> state_{0};
    std::atomic<int32_t> signalled_by_{0};  // counting_waits
};

// os_unfair_lock. `word` is the game's 32-bit lock (OS_UNFAIR_LOCK_INIT = 0). Flags: OS_UNFAIR_LOCK_ADAPTIVE_SPIN
// (0x40000) gets the long adaptive spin, no flag a short one; OS_UNFAIR_LOCK_DATA_SYNCHRONIZATION (0x10000) is a
// kernel scheduling hint with no Linux equivalent. Each distinct flags value is logged once with its caller.
void unfair_lock_lock(uint32_t* word, uint32_t flags, const void* caller) noexcept;
bool unfair_lock_trylock(uint32_t* word) noexcept;
void unfair_lock_unlock(uint32_t* word) noexcept;
// The flags log alone (used by the legacy path, so both modes report what the game passes).
void unfair_lock_note_flags(uint32_t flags, const void* caller) noexcept;

// Totals since start (slow paths only; the fast paths count nothing).
struct SemStats {
    uint64_t slow_waits = 0;   // waits that found no free count and registered as waiters
    uint64_t spin_hits = 0;    // of those, served while spinning (no sleep)
    uint64_t sleeps = 0;       // FUTEX_WAIT calls
    uint64_t timeouts = 0;     // timed waits that expired without a count
    uint64_t late_handoffs = 0;  // timed waits whose timeout fired while a signal handed them a count (taken: success)
    uint64_t handoffs = 0;     // signals that handed their count to a waiter
    uint64_t wake_calls = 0;   // FUTEX_WAKE system calls made by signals
    uint64_t chain_wakes = 0;  // FUTEX_WAKE system calls made by threads a signal had woken
    uint64_t wakes_left = 0;   // signals that made none, because threads they count on were already on the way
    uint64_t long_spins = 0;   // waits that stayed awake longer than the fixed spin, because waits there are short
    uint64_t long_spin_ns = 0;  // the time they spun or stood still
    uint64_t long_spin_hits = 0;  // of them, served in that time
    static constexpr int kLengths = 7;
    uint64_t length[kLengths] = {};  // slow waits by their length: under 5, 15, 40, 100, 300, 1000 us, longer
};
struct CondStats {
    uint64_t waits = 0;       // pthread_cond_wait and its timed forms
    uint64_t stayed = 0;      // of them, those that stayed awake for a while
    uint64_t stay_hits = 0;   // ... and were signalled in that time
    uint64_t stay_ns = 0;     // the time they stood still
    uint64_t sleeps = 0;      // FUTEX_WAIT calls
    uint64_t signals = 0;     // signals and broadcasts
    uint64_t wake_calls = 0;  // of them, those that made a system call
    uint64_t lock_waits = 0;  // the mutex was still held when a waiter came back, and it slept for it
};
struct SyncStats {
    SemStats sem[3];               // indexed by SemKind
    CondStats cond;
    uint64_t lock_contended = 0;   // os_unfair_lock acquisitions that missed the first CAS
    uint64_t lock_spin_hits = 0;   // of those, acquired while spinning
    uint64_t lock_sleeps = 0;      // FUTEX_WAIT calls
};
SyncStats sync_stats() noexcept;
// One "Darwin sync" log line with what happened since the previous call (called with the "Darwin threads" line).
void log_sync_stats();

}  // namespace machlator::darwin
