// Runtime test of the thread shims (runtime/darwin/darwin_threads.cpp) on this PC: __ulock_wait / os_sync_wait_on_address
// with and without an end, a held mutex that is destroyed, QoS classes of attributes and threads, thread handles and Mach
// port names in key destructors and after the end, Mach semaphore names, the CPU load, locks in uncached GPU memory. Run through
// run_threads_test.py.
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <vector>
#include <sys/mman.h>
#include <unistd.h>
#include <time.h>
#include "darwin/darwin_abi.hpp"
#include "darwin/guest_pthread.hpp"
#include "core/uncached_memory.hpp"
using namespace machlator::darwin;
extern "C" int __android_log_print(int, const char*, const char*, ...) { return 0; }
namespace machlator::darwin {
int32_t* darwin_errno_ptr() { static thread_local int32_t e; return &e; }
int linux_errno_to_darwin(int e) { return e == EAGAIN ? 35 : e == ETIMEDOUT ? 60 : e; }
void sync_darwin_errno_from_host() { *darwin_errno_ptr() = linux_errno_to_darwin(errno); }
const std::atomic<uint32_t>* thread_abort_counter() { static thread_local std::atomic<uint32_t> c{0}; return &c; }
}
extern "C" {
int darwin_ulock_wait(uint32_t, void*, uint64_t, uint32_t); int darwin_ulock_wait2(uint32_t, void*, uint64_t, uint64_t, uint64_t); int darwin_ulock_wake(uint32_t, void*, uint64_t);
int darwin_os_sync_wait_on_address(void*, uint64_t, size_t, uint32_t); int darwin_os_sync_wake_by_address_all(void*, size_t, uint32_t); int darwin_os_sync_wake_by_address_any(void*, size_t, uint32_t);
int darwin_os_sync_wait_on_address_with_timeout(void*, uint64_t, size_t, uint32_t, uint32_t, uint64_t); int darwin_os_sync_wait_on_address_with_deadline(void*, uint64_t, size_t, uint32_t, uint32_t, uint64_t);
int darwin_pthread_mutex_init(DarwinPthreadMutex*, const DarwinPthreadMutexAttr*); int darwin_pthread_mutex_destroy(DarwinPthreadMutex*); int darwin_pthread_mutex_lock(DarwinPthreadMutex*); int darwin_pthread_mutex_trylock(DarwinPthreadMutex*); int darwin_pthread_mutex_unlock(DarwinPthreadMutex*);
int darwin_pthread_rwlock_init(DarwinPthreadRwlock*, const DarwinPthreadRwlockAttr*); int darwin_pthread_rwlock_destroy(DarwinPthreadRwlock*); int darwin_pthread_rwlock_rdlock(DarwinPthreadRwlock*); int darwin_pthread_rwlock_wrlock(DarwinPthreadRwlock*); int darwin_pthread_rwlock_unlock(DarwinPthreadRwlock*); int darwin_pthread_rwlock_trywrlock(DarwinPthreadRwlock*);
void darwin_os_unfair_lock_lock_with_flags(uint32_t*, uint32_t); bool darwin_os_unfair_lock_trylock(uint32_t*); void darwin_os_unfair_lock_unlock(uint32_t*);
int darwin_pthread_attr_init(DarwinPthreadAttr*); int darwin_pthread_attr_destroy(DarwinPthreadAttr*); int darwin_pthread_attr_set_qos_class_np(DarwinPthreadAttr*, int, int); int darwin_pthread_attr_get_qos_class_np(const DarwinPthreadAttr*, int*, int*);
int darwin_pthread_set_qos_class_self_np(int, int); int darwin_pthread_get_qos_class_np(pthread_t, int*, int*);
int darwin_mach_semaphore_create(uint32_t, uint32_t*, int, int); int darwin_mach_semaphore_destroy(uint32_t, uint32_t); int darwin_mach_semaphore_signal(uint32_t); int darwin_mach_semaphore_wait(uint32_t);
int darwin_pthread_cond_init(DarwinPthreadCond*, const DarwinPthreadCondAttr*); int darwin_pthread_cond_destroy(DarwinPthreadCond*); int darwin_pthread_cond_signal(DarwinPthreadCond*); int darwin_pthread_cond_timedwait(DarwinPthreadCond*, DarwinPthreadMutex*, const DarwinTimespec*); int darwin_pthread_cond_timedwait_relative_np(DarwinPthreadCond*, DarwinPthreadMutex*, const DarwinTimespec*);
uint64_t darwin_mach_absolute_time(); int darwin_host_statistics(uint32_t, int, uint32_t*, uint32_t*);
}
static std::atomic<int> g_checks{0}, g_failed{0};
#define CHECK(x) do { ++g_checks; if (!(x)) { ++g_failed; std::printf("FAILED %d: %s\n", __LINE__, #x); } } while (0)
static double now() { timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
template <class T> static void pingpong(uint32_t op) {
    alignas(8) static std::atomic<T> word; word = 0; const int n = 20000;
    std::thread a([&] { for (int i = 0; i < n; ++i) { while (word.load() != 1) darwin_ulock_wait(op, &word, 0, 0); word = 0; darwin_ulock_wake(op, &word, 0); } });
    for (int i = 0; i < n; ++i) { word = 1; darwin_ulock_wake(op | 0x100, &word, 0); while (word.load() != 0) darwin_ulock_wait(op | 0x01000000, &word, 1, 0); }
    a.join(); CHECK(word == 0);
}
// Four threads that count under a lock.
template <class Lock, class Unlock> static bool counts(Lock lock, Unlock unlock) {
    int n = 0; std::vector<std::thread> v;
    for (int t = 0; t < 4; ++t) v.emplace_back([&] { for (int i = 0; i < 20000; ++i) { lock(); ++n; unlock(); } });
    for (auto& t : v) t.join(); return n == 80000;
}
// The host's locks do atomics, which uncached GPU memory may not have: there they stand somewhere else.
static void uncached_locks() {
    namespace un = machlator::core::uncached;
    struct Locks { DarwinPthreadMutex made, fixed; DarwinPthreadCond c; DarwinPthreadRwlock rw, fixed_rw; uint32_t unfair; };
    auto* const g = static_cast<Locks*>(mmap(nullptr, 1 << 21, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    CHECK(un::enable()); un::add(g, sizeof(Locks));
    g->fixed.sig = 0x32AAABA2; g->fixed_rw.sig = 0x2DA8B3B4;  // PTHREAD_RECURSIVE_MUTEX_INITIALIZER, PTHREAD_RWLOCK_INITIALIZER
    CHECK(darwin_pthread_mutex_init(&g->made, nullptr) == 0 && darwin_pthread_rwlock_init(&g->rw, nullptr) == 0 && darwin_pthread_cond_init(&g->c, nullptr) == 0);
    CHECK(darwin_pthread_mutex_lock(&g->fixed) == 0 && darwin_pthread_mutex_lock(&g->fixed) == 0);
    CHECK(darwin_pthread_mutex_unlock(&g->fixed) == 0 && darwin_pthread_mutex_unlock(&g->fixed) == 0);
    CHECK(darwin_pthread_rwlock_rdlock(&g->fixed_rw) == 0 && darwin_pthread_rwlock_trywrlock(&g->fixed_rw) == EBUSY && darwin_pthread_rwlock_unlock(&g->fixed_rw) == 0);
    Locks was; std::memcpy(&was, g, sizeof(was));
    darwin_pthread_mutex_lock(&g->made); darwin_pthread_mutex_lock(&g->fixed); darwin_pthread_rwlock_wrlock(&g->rw); darwin_pthread_rwlock_rdlock(&g->fixed_rw);
    CHECK(std::memcmp(&was, g, sizeof(was)) == 0);  // held, and nothing of it shows in the program's memory
    CHECK(darwin_pthread_mutex_destroy(&g->made) == EBUSY && darwin_pthread_rwlock_trywrlock(&g->rw) != 0);
    DarwinTimespec soon{0, 5000000}; CHECK(darwin_pthread_cond_timedwait_relative_np(&g->c, &g->made, &soon) == 60);
    darwin_pthread_mutex_unlock(&g->made); darwin_pthread_mutex_unlock(&g->fixed); darwin_pthread_rwlock_unlock(&g->rw); darwin_pthread_rwlock_unlock(&g->fixed_rw);
    CHECK(counts([&] { darwin_pthread_mutex_lock(&g->made); }, [&] { darwin_pthread_mutex_unlock(&g->made); }));
    CHECK(counts([&] { darwin_pthread_rwlock_wrlock(&g->fixed_rw); }, [&] { darwin_pthread_rwlock_unlock(&g->fixed_rw); }));
    CHECK(counts([&] { darwin_os_unfair_lock_lock_with_flags(&g->unfair, 0); }, [&] { darwin_os_unfair_lock_unlock(&g->unfair); }) && g->unfair == 0);
    CHECK(darwin_os_unfair_lock_trylock(&g->unfair) && !darwin_os_unfair_lock_trylock(&g->unfair)); darwin_os_unfair_lock_unlock(&g->unfair);
    CHECK(darwin_pthread_mutex_destroy(&g->made) == 0 && g->made.sig == 0 && darwin_pthread_mutex_destroy(&g->made) == 0);
    CHECK(darwin_pthread_mutex_destroy(&g->fixed) == 0 && darwin_pthread_rwlock_destroy(&g->rw) == 0 && darwin_pthread_rwlock_destroy(&g->fixed_rw) == 0 && g->rw.sig == 0);
    DarwinPthreadMutex here; darwin_pthread_mutex_init(&here, nullptr); CHECK(here.sig != 0 && darwin_pthread_mutex_lock(&here) == 0 && darwin_pthread_mutex_unlock(&here) == 0);  // everywhere else as before
    un::remove(g); munmap(g, 1 << 21);
}
int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    { // ulock and os_sync
        pingpong<uint32_t>(1); pingpong<uint64_t>(5);
        alignas(8) uint64_t w = 7; double t = now();
        CHECK(darwin_ulock_wait(1, &w, 7, 30000) == -1 && *darwin_errno_ptr() == 60 && now() - t >= 0.029 && now() - t < 0.5);
        t = now(); CHECK(darwin_ulock_wait2(5 | 0x01000000, &w, 7, 30000000, 0) == -60 && now() - t >= 0.029);
        CHECK(darwin_ulock_wait(1, &w, 8, 0) >= 0 && darwin_ulock_wait(5, &w, 8, 0) >= 0);
        CHECK(darwin_ulock_wait(1 | 0x01000000, (char*)&w + 1, 8, 0) == -EINVAL && darwin_ulock_wait(9 | 0x01000000, &w, 7, 0) == -EINVAL);
        *darwin_errno_ptr() = 5; CHECK(darwin_ulock_wake(1 | 0x01000000, &w, 0) == -2 && *darwin_errno_ptr() == 5); CHECK(darwin_ulock_wake(5, &w, 0) == -1 && *darwin_errno_ptr() == 2);
        for (size_t size : {4, 8}) {
            t = now(); CHECK(darwin_os_sync_wait_on_address_with_timeout(&w, 7, size, 0, 32, 20000000) == -1 && *darwin_errno_ptr() == 60 && now() - t >= 0.019);
            t = now(); CHECK(darwin_os_sync_wait_on_address_with_deadline(&w, 7, size, 0, 32, darwin_mach_absolute_time() + 20000000) == -1 && *darwin_errno_ptr() == 60 && now() - t >= 0.019);
            CHECK(darwin_os_sync_wait_on_address_with_deadline(&w, 7, size, 0, 32, 1) == -1 && *darwin_errno_ptr() == 60);
            CHECK(darwin_os_sync_wait_on_address_with_timeout(&w, 7, size, 0, 32, 0) == -1 && *darwin_errno_ptr() == EINVAL);
            CHECK(darwin_os_sync_wait_on_address_with_timeout(&w, 7, size, 0, 1, 5) == -1 && *darwin_errno_ptr() == EINVAL);
            CHECK(darwin_os_sync_wait_on_address(&w, 9, size, 0) == 0);
            std::atomic<int> woken{0}; std::vector<std::thread> v; for (int i = 0; i < 5; ++i) v.emplace_back([&] { if (darwin_os_sync_wait_on_address(&w, 7, size, 0) >= 0) ++woken; });
            usleep(60000); CHECK(darwin_os_sync_wake_by_address_all(&w, size, 0) == 0); for (auto& x : v) x.join(); CHECK(woken == 5);
        }
    }
    { // a held mutex survives a destroy
        DarwinPthreadMutex m; darwin_pthread_mutex_init(&m, nullptr); darwin_pthread_mutex_lock(&m);
        CHECK(darwin_pthread_mutex_destroy(&m) == EBUSY); int r = 0; std::thread([&] { r = darwin_pthread_mutex_trylock(&m); }).join(); CHECK(r != 0);
        CHECK(darwin_pthread_mutex_unlock(&m) == 0 && darwin_pthread_mutex_destroy(&m) == 0 && m.sig == 0);
    }
    { // times of a timed wait that do not fit: "for ever" as LONG_MAX seconds waits for the signal, a time before 1970 has passed
        DarwinPthreadMutex m; DarwinPthreadCond c; darwin_pthread_mutex_init(&m, nullptr); darwin_pthread_cond_init(&c, nullptr);
        for (int64_t secs : {INT64_MAX, INT64_MAX / 1000, int64_t{1} << 40}) {
            bool go = false; int calls = 0, r = -1; double t = now();
            std::thread a([&] { darwin_pthread_mutex_lock(&m); DarwinTimespec ts{secs, 0}; while (!go && calls < 1000) { ++calls; r = darwin_pthread_cond_timedwait_relative_np(&c, &m, &ts); } darwin_pthread_mutex_unlock(&m); });
            usleep(50000); darwin_pthread_mutex_lock(&m); go = true; darwin_pthread_cond_signal(&c); darwin_pthread_mutex_unlock(&m); a.join();
            CHECK(r == 0 && calls <= 3 && now() - t < 5);
        }
        darwin_pthread_mutex_lock(&m); DarwinTimespec old{-5, 0}, least{INT64_MIN, 0};
        CHECK(darwin_pthread_cond_timedwait(&c, &m, &old) == 60 && darwin_pthread_cond_timedwait(&c, &m, &least) == 60);
        CHECK(darwin_pthread_cond_timedwait_relative_np(&c, &m, &least) == 60);
        timespec wall; clock_gettime(CLOCK_REALTIME, &wall);  // nanoseconds past a second, as a sum without the carry has them
        DarwinTimespec uncarried{wall.tv_sec - 3, wall.tv_nsec + 3200000000ll}; const double from = now();
        CHECK(darwin_pthread_cond_timedwait(&c, &m, &uncarried) == 60 && now() - from > 0.15 && now() - from < 5);
        darwin_pthread_mutex_unlock(&m); darwin_pthread_cond_destroy(&c); darwin_pthread_mutex_destroy(&m);
    }
    { // attributes
        DarwinPthreadAttr a; int q = -1, r = 0; darwin_pthread_attr_init(&a); darwin_pthread_attr_set_qos_class_np(&a, 0x21, 0); darwin_pthread_attr_get_qos_class_np(&a, &q, &r); CHECK(q == 0x21);
        darwin_pthread_attr_init(&a); darwin_pthread_attr_get_qos_class_np(&a, &q, &r); CHECK(q != 0x21); darwin_pthread_attr_destroy(&a);
    }
    { // the class of a thread ends with it: threads until a tid comes again are not needed, the entry count shows
        for (int i = 0; i < 300; ++i) { int q = 0, r; std::thread([&] { darwin_pthread_set_qos_class_self_np(0x09, 0); darwin_pthread_get_qos_class_np(guest_pthread_self(), &q, &r); }).join(); CHECK(q == 0x09); }
    }
    { // a key destructor asks for its own host thread and its port
        static pthread_key_t key; static std::atomic<int> right{0}, runs{0};
        pthread_key_create(&key, +[](void* p) { ++runs; if (guest_pthread_self() == (pthread_t)p && pthread_equal(guest_to_host((pthread_t)p), pthread_self())) ++right; });
        for (int i = 0; i < 50; ++i) std::thread([&] { pthread_t me = guest_pthread_self(); pthread_setspecific(key, (void*)me); }).join();
        CHECK(runs == 50 && right == 50);
        pthread_t gone = 0; uint32_t seen = 0; std::atomic<int> step{0};
        std::thread t([&] { gone = guest_pthread_self(); guest_set_port(gone, 77); seen = guest_port(gone); step = 1; while (step != 2) usleep(100); });
        while (step != 1) usleep(100); CHECK(seen == 77 && guest_port(gone) == 77 && guest_port(guest_pthread_self()) == 0); step = 2; t.join();
        CHECK(guest_port(gone) == 0 && guest_to_host(gone) == 0); guest_set_port(gone, 5); CHECK(guest_port(gone) == 0);
        std::vector<std::thread> v; std::atomic<int> bad{0};
        for (int k = 0; k < 8; ++k) v.emplace_back([&] { for (int i = 0; i < 400; ++i) std::thread([&] { pthread_t me = guest_pthread_self(); if (guest_port(me)) ++bad; guest_set_port(me, gettid()); if (guest_port(me) != (uint32_t)gettid() || guest_port(pthread_self()) != (uint32_t)gettid()) ++bad; }).join(); });
        for (auto& x : v) x.join(); CHECK(bad == 0);
    }
    { // semaphore names
        uint32_t s[4], again; for (auto& x : s) CHECK(darwin_mach_semaphore_create(0, &x, 0, 0) == 0);
        for (auto x : s) CHECK(darwin_mach_semaphore_destroy(0, x) == 0);
        darwin_mach_semaphore_create(0, &again, 0, 1); CHECK(again == s[0]); CHECK(darwin_mach_semaphore_signal(s[3]) != 0); CHECK(darwin_mach_semaphore_wait(again) == 0);
    }
    { uint32_t v[4], n = 4; CHECK(darwin_host_statistics(0, 3, v, &n) == 0 && n == 4 && v[2] > 0); usleep(200000); uint32_t u[4]; darwin_host_statistics(0, 3, u, &n); CHECK(u[2] > v[2]); }
    uncached_locks();
    std::printf("%d checks, %d failed\n", g_checks.load(), g_failed.load()); _Exit(g_failed ? 1 : 0);
}