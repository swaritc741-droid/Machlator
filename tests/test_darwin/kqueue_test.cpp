// The game's kqueue (darwin_sysctl_env.cpp) on this PC: what kevent() reports and when a waiting thread wakes.
// run_kqueue_test.py builds it with the runtime's own file as a static Android program and runs it through WSL.

#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <thread>

#include "darwin/darwin_abi.hpp"

extern "C" int __android_log_print(int, const char*, const char*, ...) { return 0; }
namespace machlator::darwin {
static thread_local int t_errno;
int guest_fd_adopt(int fd) { return fd; }
int* darwin_errno_ptr() { return &t_errno; }
}  // namespace machlator::darwin

using machlator::darwin::DarwinTimespec;
extern "C" int darwin_kqueue();
extern "C" int darwin_kevent(int, const void*, int, void*, int, const DarwinTimespec*);
extern "C" int darwin_sysctlbyname(const char*, void*, size_t*, const void*, size_t);
extern "C" void darwin_set_reported_memory(uint64_t);

namespace {

int g_checks = 0, g_failed = 0;
#define CHECK(c)                                                    \
    do {                                                            \
        ++g_checks;                                                 \
        if (!(c)) {                                                 \
            ++g_failed;                                             \
            std::printf("FAILED line %d: %s\n", __LINE__, #c);      \
        }                                                           \
    } while (0)

struct Ev {
    uintptr_t ident;
    int16_t filter;
    uint16_t flags;
    uint32_t fflags;
    intptr_t data;
    void* udata;
};
constexpr int16_t kRead = -1, kWrite = -2, kProc = -5, kTimer = -7, kUser = -10;
constexpr uint16_t kAdd = 1, kDelete = 2, kDisable = 8, kEnable = 4, kOneshot = 0x10, kClear = 0x20, kReceipt = 0x40,
                   kDispatch = 0x80, kError = 0x4000, kEof = 0x8000;
constexpr uint32_t kTrigger = 0x01000000;

Ev ev(int id, int16_t filter, int flags, uint32_t fflags = 0, intptr_t data = 0) {
    return Ev{static_cast<uintptr_t>(id), filter, static_cast<uint16_t>(flags), fflags, data, nullptr};
}

int change(int kq, Ev c) { return darwin_kevent(kq, &c, 1, nullptr, 0, nullptr); }

int64_t now_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// kevent() for up to `n` events; ms < 0: without a timeout.
int get(int kq, Ev* out, int n, int ms) {
    const DarwinTimespec ts{ms / 1000, (ms % 1000) * 1'000'000L};
    return darwin_kevent(kq, nullptr, 0, out, n, ms < 0 ? nullptr : &ts);
}

struct Pair {
    int a = -1, b = -1;
    Pair() {
        int sv[2];
        if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sv) == 0) a = sv[0], b = sv[1];
    }
    ~Pair() {
        if (a >= 0) ::close(a);
        if (b >= 0) ::close(b);
    }
    void send(int n = 1) const {
        char buf[64]{};
        (void)!::write(b, buf, n);
    }
    int drain() const {
        char buf[256];
        return static_cast<int>(::read(a, buf, sizeof(buf)));
    }
};

template <typename F>
std::thread after_ms(int ms, F f) {
    return std::thread([=] {
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        f();
    });
}

void test_level() {
    const int kq = darwin_kqueue();
    Pair p;
    Ev e[4];
    CHECK(change(kq, ev(p.a, kRead, kAdd)) == 0);
    CHECK(get(kq, e, 4, 0) == 0);
    p.send(3);
    CHECK(get(kq, e, 4, -1) == 1 && e[0].filter == kRead && e[0].ident == static_cast<uintptr_t>(p.a) && e[0].data == 3);
    CHECK(get(kq, e, 4, 0) == 1);  // still there: reported again
    CHECK(p.drain() == 3);
    CHECK(get(kq, e, 4, 0) == 0);
    ::shutdown(p.b, SHUT_WR);
    CHECK(get(kq, e, 4, 100) == 1 && (e[0].flags & kEof));
    ::close(kq);
}

// EV_CLEAR: each arrival once, at once, and a socket that stays writable says so once.
void test_edges() {
    const int kq = darwin_kqueue();
    Pair p;
    Ev e[4];
    const Ev both[2] = {ev(p.a, kRead, kAdd | kClear | kReceipt), ev(p.a, kWrite, kAdd | kClear | kReceipt)};
    Ev receipts[2]{};
    CHECK(darwin_kevent(kq, both, 2, receipts, 2, nullptr) == 2 && (receipts[0].flags & kError) && receipts[0].data == 0);
    CHECK(get(kq, e, 4, 100) == 1 && e[0].filter == kWrite);
    int64_t t0 = now_us();
    CHECK(get(kq, e, 4, 300) == 0);  // writable all the time: no further word of it
    CHECK(now_us() - t0 >= 299'000);

    int64_t worst = 0;
    for (int i = 0; i < 30; ++i) {
        int64_t sent = 0;
        std::thread t = after_ms(16, [&] {
            sent = now_us();
            p.send();
        });
        bool read = false;
        while (!read) {
            const int n = get(kq, e, 4, 1000);
            const int64_t got = now_us();
            CHECK(n > 0);
            if (n <= 0) break;
            for (int k = 0; k < n; ++k) read = read || e[k].filter == kRead;
            if (read) {
                t.join();
                if (got - sent > worst) worst = got - sent;
            }
        }
        if (t.joinable()) t.join();
        CHECK(p.drain() == 1);
    }
    std::printf("  a packet every 16 ms on an EV_CLEAR socket: seen at the latest %.2f ms after it was sent\n", worst / 1000.0);
    CHECK(worst < 15'000);

    // Two registrations ready, room for one: the other one is not lost.
    Pair q;
    CHECK(change(kq, ev(q.a, kRead, kAdd | kClear)) == 0);
    while (get(kq, e, 4, 0) > 0) {}
    p.send();
    q.send();
    int seen_p = 0, seen_q = 0;
    for (int i = 0; i < 6 && get(kq, e, 1, 20) == 1; ++i) {
        if (e[0].filter != kRead) continue;
        ++(e[0].ident == static_cast<uintptr_t>(p.a) ? seen_p : seen_q);
    }
    CHECK(seen_p == 1 && seen_q == 1);

    // Disabled while data comes, enabled again: told then.
    CHECK(change(kq, ev(q.a, kRead, kDisable)) == 0);
    q.send();
    CHECK(get(kq, e, 4, 20) == 0);
    CHECK(change(kq, ev(q.a, kRead, kEnable)) == 0);
    CHECK(get(kq, e, 4, 100) == 1 && e[0].ident == static_cast<uintptr_t>(q.a) && e[0].data == 2);

    // EV_DISPATCH: one event, then off until enabled.
    CHECK(change(kq, ev(q.a, kRead, kAdd | kClear | kDispatch)) == 0);
    CHECK(get(kq, e, 4, 100) == 1);
    q.send();
    CHECK(get(kq, e, 4, 20) == 0);
    CHECK(change(kq, ev(q.a, kRead, kEnable)) == 0);
    CHECK(get(kq, e, 4, 100) == 1);

    // EV_ONESHOT: gone after its event.
    CHECK(change(kq, ev(q.a, kRead, kAdd | kClear | kOneshot)) == 0);
    CHECK(get(kq, e, 4, 100) == 1);
    CHECK(change(kq, ev(q.a, kRead, kDelete)) == -1 && machlator::darwin::t_errno == 2);

    // A file: epoll refuses it, kqueue reports it as readable.
    const int f = ::open("/proc/self/exe", O_RDONLY);
    CHECK(change(kq, ev(f, kRead, kAdd | kClear)) == 0);
    CHECK(get(kq, e, 4, 100) == 1 && e[0].ident == static_cast<uintptr_t>(f));
    ::close(f);
    ::close(kq);
}

// What another thread changes reaches a thread that waits already.
void test_wakes() {
    const int kq = darwin_kqueue();
    Pair p;
    Ev e[4];
    p.send();
    int64_t t0 = now_us();
    // Nothing registered yet: the wait goes on until something is (macOS), it does not return empty.
    std::thread t = after_ms(30, [&] { change(kq, ev(p.a, kRead, kAdd)); });
    CHECK(get(kq, e, 4, -1) == 1 && e[0].filter == kRead);
    CHECK(now_us() - t0 >= 29'000 && now_us() - t0 < 60'000);
    t.join();
    p.drain();

    t0 = now_us();
    t = after_ms(30, [&] { change(kq, ev(7, kTimer, kAdd | kOneshot, 0, 5)); });
    CHECK(get(kq, e, 4, 2000) == 1 && e[0].filter == kTimer && e[0].ident == 7);
    CHECK(now_us() - t0 >= 34'000 && now_us() - t0 < 70'000);
    t.join();

    CHECK(change(kq, ev(1, kUser, kAdd | kClear)) == 0);
    t0 = now_us();
    t = after_ms(30, [&] { change(kq, ev(1, kUser, 0, kTrigger)); });
    CHECK(get(kq, e, 4, -1) == 1 && e[0].filter == kUser);
    CHECK(now_us() - t0 < 60'000);
    t.join();
    CHECK(get(kq, e, 4, 0) == 0);

    // Two threads wait: each gets one of two triggers.
    CHECK(change(kq, ev(2, kUser, kAdd | kClear)) == 0);
    int got[2] = {0, 0};
    std::thread w0([&] { Ev x; got[0] = get(kq, &x, 1, 2000); });
    std::thread w1([&] { Ev x; got[1] = get(kq, &x, 1, 2000); });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    t0 = now_us();
    const Ev both[2] = {ev(1, kUser, 0, kTrigger), ev(2, kUser, 0, kTrigger)};
    CHECK(darwin_kevent(kq, both, 2, nullptr, 0, nullptr) == 0);
    w0.join();
    w1.join();
    CHECK(got[0] == 1 && got[1] == 1 && now_us() - t0 < 50'000);
    ::close(kq);
}

// Two threads wait, each with room for one event, and two EV_CLEAR events come at once: whoever wakes first reads both out
// of epoll, and the other one must still get the second: now, not when its own time is up.
void test_two_waiters() {
    const int kq = darwin_kqueue();
    Pair p, q;
    Ev e[4];
    CHECK(change(kq, ev(p.a, kRead, kAdd | kClear)) == 0);
    CHECK(change(kq, ev(q.a, kRead, kAdd | kClear)) == 0);
    int64_t worst = 0;
    bool all = true;
    for (int i = 0; i < 300 && all; ++i) {
        Ev x[2]{};
        int n[2] = {0, 0};
        std::thread w0([&] { n[0] = get(kq, &x[0], 1, 1000); });
        std::thread w1([&] { n[1] = get(kq, &x[1], 1, 1000); });
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        const int64_t t0 = now_us();
        p.send();
        q.send();
        w0.join();
        w1.join();
        const int64_t took = now_us() - t0;
        if (took > worst) worst = took;
        all = n[0] == 1 && n[1] == 1 && x[0].ident != x[1].ident && took < 500'000;
        if (!all) std::printf("  round %d: %d and %d events after %.0f ms\n", i, n[0], n[1], took / 1000.0);
        p.drain();
        q.drain();
    }
    CHECK(all);
    std::printf("  two threads, two sockets at once: both back at the latest %.2f ms after\n", worst / 1000.0);
    CHECK(get(kq, e, 4, 0) == 0);
    ::close(kq);
}

// dup2() puts another file at a registered number while the old one stays open elsewhere.
void test_replaced() {
    using machlator::darwin::kqueue_dup2;
    const int kq = darwin_kqueue();
    Pair p, q;
    Ev e[4];
    CHECK(change(kq, ev(p.a, kRead, kAdd | kClear)) == 0);
    const int old = ::dup(p.a);
    CHECK(kqueue_dup2(9999, p.a) == -1);  // fails: nothing has changed
    p.send();
    CHECK(get(kq, e, 4, 100) == 1);
    CHECK(kqueue_dup2(q.a, p.a) == p.a);
    CHECK(change(kq, ev(p.a, kRead, kAdd | kClear)) == 0);  // the new file at that number
    p.send();
    CHECK(get(kq, e, 4, 30) == 0);  // the old file's bytes are not the new one's event
    q.send(2);
    CHECK(get(kq, e, 4, 100) == 1 && e[0].ident == static_cast<uintptr_t>(p.a) && e[0].data == 2);
    ::close(old);
    ::close(kq);
}

void test_timers() {
    const int kq = darwin_kqueue();
    Ev e[2];
    int64_t worst = 0;
    for (int i = 0; i < 50; ++i) {
        const int64_t t0 = now_us();
        const Ev c = ev(0, kTimer, kAdd | kEnable | kOneshot, 0x2 /* NOTE_USECONDS */, 3000);
        const DarwinTimespec ts{0, 100'000'000};
        CHECK(darwin_kevent(kq, &c, 1, e, 1, &ts) == 1);
        const int64_t late = now_us() - t0 - 3000;
        CHECK(late >= 0);
        if (late > worst) worst = late;
    }
    std::printf("  a timer of 3 ms: at the latest %.2f ms late\n", worst / 1000.0);
    CHECK(change(kq, ev(1, kTimer, kAdd | kClear, 0, 10)) == 0);
    const int64_t t0 = now_us();
    for (int i = 0; i < 5; ++i) CHECK(get(kq, e, 1, -1) == 1);
    CHECK(now_us() - t0 >= 49'000 && now_us() - t0 < 90'000);
    ::close(kq);
}

void test_closed() {
    const int kq = darwin_kqueue();
    Ev e[4];
    {
        Pair p;
        p.send();
        CHECK(change(kq, ev(p.a, kRead, kAdd)) == 0);
        CHECK(change(kq, ev(p.a, kWrite, kAdd | kClear)) == 0);
        machlator::darwin::kqueue_note_close(p.a);  // as darwin_close() does
    }
    Pair again;  // the numbers are used again
    again.send();
    CHECK(get(kq, e, 4, 30) == 0);

    // The kqueue is closed under a waiting thread.
    const int copy = ::dup(kq);
    machlator::darwin::kqueue_note_dup(kq, copy);
    int r = 0, err = 0;
    std::thread w([&] {
        Ev x;
        r = get(copy, &x, 1, 3000);
        err = machlator::darwin::t_errno;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    machlator::darwin::kqueue_note_close(kq);
    ::close(kq);
    CHECK(change(copy, ev(9, kUser, kAdd | kClear)) == 0);  // a duplicate keeps it
    const int64_t t0 = now_us();
    machlator::darwin::kqueue_note_close(copy);
    ::close(copy);
    w.join();
    CHECK(r == -1 && err == 9 && now_us() - t0 < 50'000);

    // Only a filter that is not served: answered at once, as before.
    const int other = darwin_kqueue();
    CHECK(change(other, ev(1, kProc, kAdd)) == 0);
    CHECK(get(other, e, 4, -1) == 0);
    machlator::darwin::kqueue_note_close(other);
    ::close(other);
}

// The same file's sysctlbyname: a 64-bit number into the buffer the caller has.
void test_sysctl_width() {
    int64_t wide = -1;
    size_t n = sizeof(wide);
    CHECK(darwin_sysctlbyname("hw.cachelinesize", &wide, &n, nullptr, 0) == 0 && n == 8 && wide == 64);
    int32_t narrow[2] = {-1, -1};
    n = 4;
    CHECK(darwin_sysctlbyname("hw.cachelinesize", narrow, &n, nullptr, 0) == 0 && n == 4 && narrow[0] == 64 && narrow[1] == -1);
    darwin_set_reported_memory(8ull << 30);
    CHECK(darwin_sysctlbyname("hw.memsize", narrow, &n, nullptr, 0) == -1 && machlator::darwin::t_errno == 34);  // ERANGE
    n = 2;
    CHECK(darwin_sysctlbyname("hw.cachelinesize", narrow, &n, nullptr, 0) == -1 && machlator::darwin::t_errno == 12);  // ENOMEM
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    test_sysctl_width();
    test_level();
    test_edges();
    test_wakes();
    test_two_waiters();
    test_replaced();
    test_timers();
    test_closed();
    std::printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
