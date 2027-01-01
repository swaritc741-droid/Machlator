// GoogleTest tests of the Darwin calls added for Control that need the phone (arm64 assembly, futexes, signals), run
// against the runtime itself (libmachlator.so of the last build_apk.py run, linked by run_libsystem_ext_test.py
// --device):
//   get / make / set / swapcontext with the Darwin ucontext layout; named semaphores; Mach thread suspend / get_state /
//   resume; libobjc's weak references; the os_log message formatter.

#include <gtest/gtest.h>

#include <pthread.h>
#include <sched.h>
#include <unistd.h>

#include <atomic>
#include <cstring>
#include <string>
#include <thread>

#include "darwin/darwin_libsystem_ext.hpp"
#include "frameworks/darwin_compat_shims.hpp"
#include "loader/symbol_resolver.hpp"
#include "objc/objc_runtime.hpp"

extern "C" int mlr_darwin_sem_open_impl(const char* name, int oflag, uint64_t mode, uint64_t value, void** out);

namespace {

using machlator::loader::SymbolResolver;

SymbolResolver& resolver() {
    static SymbolResolver* r = [] {
        auto* res = new SymbolResolver();
        machlator::objc::register_objc_runtime(*res);
        machlator::darwin::register_libsystem_ext(*res);
        return res;
    }();
    return *r;
}

template <typename Fn>
Fn sym(const char* lib, const char* name) {
    void* p = resolver().resolve(lib, name, false);
    EXPECT_NE(p, nullptr) << name;
    return reinterpret_cast<Fn>(p);
}

constexpr const char* kSys = "/usr/lib/libSystem.B.dylib";
constexpr const char* kObjc = "/usr/lib/libobjc.A.dylib";

// --- ucontext -------------------------------------------------------------------------------------------------------
// Darwin arm64 ucontext_t: uc_onstack @0, uc_sigmask @4, uc_stack {ss_sp @8, ss_size @16, ss_flags @24}, uc_link @32,
// uc_mcsize @40, uc_mcontext @48 (a pointer into the same block here).
struct alignas(16) Ctx {
    uint8_t bytes[1024];
};
Ctx g_main, g_co;
std::atomic<uint64_t> g_sum{0};
std::atomic<int> g_entered{0};

void co_body(uint64_t a, uint64_t b, uint64_t c) {
    g_entered.fetch_add(1);
    g_sum.store(a + b * 10 + c * 100);
}

TEST(DarwinContext, MakecontextRunsAndReturnsToLink) {
    static uint8_t stack[256 * 1024] __attribute__((aligned(16)));
    ASSERT_EQ(mlr_darwin_getcontext(&g_co), 0);
    *reinterpret_cast<void**>(g_co.bytes + 8) = stack;
    *reinterpret_cast<size_t*>(g_co.bytes + 16) = sizeof(stack);
    *reinterpret_cast<void**>(g_co.bytes + 32) = &g_main;
    const uint64_t args[3] = {1, 2, 3};
    mlr_makecontext_args(&g_co, reinterpret_cast<void (*)()>(&co_body), 3, args);
    volatile int pass = 0;
    ASSERT_EQ(mlr_darwin_getcontext(&g_main), 0);
    if (pass == 0) {
        pass = 1;
        mlr_darwin_setcontext(&g_co);  // does not return: co_body runs, then uc_link resumes g_main here
        FAIL() << "setcontext returned";
    }
    EXPECT_EQ(g_entered.load(), 1);
    EXPECT_EQ(g_sum.load(), 321u);
}

TEST(DarwinContext, GetcontextSavesCalleeSavedState) {
    volatile int resumed = 0;
    volatile double d = 2.5;
    Ctx c;
    ASSERT_EQ(mlr_darwin_getcontext(&c), 0);
    EXPECT_EQ(*reinterpret_cast<uint32_t*>(c.bytes + 40), 816u);  // uc_mcsize
    if (resumed++ == 0) mlr_darwin_setcontext(&c);
    EXPECT_EQ(resumed, 2);
    EXPECT_EQ(d, 2.5);
}

using SwapcontextFn = int (*)(void*, const void*);
SwapcontextFn g_swapcontext = nullptr;
Ctx g_swap_main, g_swap_co[2];
int g_swap_started[2] = {}, g_swap_returned[2] = {}, g_swap_bad[2] = {};

void swap_co_body(int which) {
    for (int i = 0; i < 4; ++i) {
        ++g_swap_started[which];
        const int rc = g_swapcontext(&g_swap_co[which], &g_swap_main);
        if (rc == 0) {
            ++g_swap_returned[which];
        } else {
            ++g_swap_bad[which];
        }
    }
    g_swapcontext(&g_swap_co[which], &g_swap_main);  // the last measured switch is checked; this one leaves the coroutine
}

TEST(DarwinContext, SwapcontextSwitchesBetweenCoroutinesAndMain) {
    void* const resolved = resolver().resolve(kSys, "_swapcontext", false);
    ASSERT_NE(resolved, nullptr) << "_swapcontext is not registered";
    g_swapcontext = reinterpret_cast<SwapcontextFn>(resolved);
    static uint8_t stacks[2][256 * 1024] __attribute__((aligned(16)));
    for (int i = 0; i < 2; ++i) {
        g_swap_started[i] = g_swap_returned[i] = g_swap_bad[i] = 0;
        ASSERT_EQ(mlr_darwin_getcontext(&g_swap_co[i]), 0);
        *reinterpret_cast<void**>(g_swap_co[i].bytes + 8) = stacks[i];
        *reinterpret_cast<size_t*>(g_swap_co[i].bytes + 16) = sizeof(stacks[i]);
        const uint64_t args[1] = {static_cast<uint64_t>(i)};
        mlr_makecontext_args(&g_swap_co[i], reinterpret_cast<void (*)()>(&swap_co_body), 1, args);
    }
    for (int round = 0; round < 4; ++round) {
        EXPECT_EQ(g_swapcontext(&g_swap_main, &g_swap_co[0]), 0);
        EXPECT_EQ(g_swapcontext(&g_swap_main, &g_swap_co[1]), 0);
    }
    EXPECT_EQ(g_swapcontext(&g_swap_main, &g_swap_co[0]), 0);  // lets the last measured switch return, then the cleanup
    EXPECT_EQ(g_swapcontext(&g_swap_main, &g_swap_co[1]), 0);
    EXPECT_EQ(g_swap_started[0], 4);
    EXPECT_EQ(g_swap_started[1], 4);
    EXPECT_EQ(g_swap_returned[0], 4);
    EXPECT_EQ(g_swap_returned[1], 4);
    EXPECT_EQ(g_swap_bad[0], 0);
    EXPECT_EQ(g_swap_bad[1], 0);
}

// --- named semaphores -------------------------------------------------------------------------------------------------
TEST(DarwinNamedSemaphore, OpenPostWaitUnlink) {
    using PostFn = int (*)(void*);
    using UnlinkFn = int (*)(const char*);
    auto post = sym<PostFn>(kSys, "_sem_post");
    auto wait = sym<PostFn>(kSys, "_sem_wait");
    auto trywait = sym<PostFn>(kSys, "_sem_trywait");
    auto close = sym<PostFn>(kSys, "_sem_close");
    auto unlink = sym<UnlinkFn>(kSys, "_sem_unlink");
    constexpr int kCreat = 0x200, kExcl = 0x800;  // Darwin O_CREAT / O_EXCL
    unlink("/mlr_test_sem");
    void* const kSemFailed = reinterpret_cast<void*>(intptr_t{-1});
    void* s = nullptr;  // sem_open's result goes to the out slot (the variadic trampoline returns it)
    mlr_darwin_sem_open_impl("/mlr_test_sem", kCreat | kExcl, 0644, 1, &s);
    ASSERT_NE(s, kSemFailed);
    ASSERT_NE(s, nullptr);
    void* again = nullptr;
    mlr_darwin_sem_open_impl("/mlr_test_sem", kCreat | kExcl, 0644, 0, &again);
    EXPECT_EQ(again, kSemFailed);  // EEXIST
    void* missing = nullptr;
    mlr_darwin_sem_open_impl("/mlr_no_such_sem", 0, 0, 0, &missing);
    EXPECT_EQ(missing, kSemFailed);  // ENOENT
    void* same = nullptr;
    mlr_darwin_sem_open_impl("/mlr_test_sem", 0, 0, 0, &same);
    EXPECT_EQ(same, s);
    EXPECT_EQ(trywait(s), 0);   // value 1 -> 0
    EXPECT_EQ(trywait(s), -1);  // EAGAIN
    std::thread t([&] { usleep(20000); post(s); });
    EXPECT_EQ(wait(s), 0);      // woken by the other thread
    t.join();
    EXPECT_EQ(unlink("/mlr_test_sem"), 0);
    EXPECT_EQ(unlink("/mlr_test_sem"), -1);  // ENOENT
    EXPECT_EQ(close(same), 0);
    EXPECT_EQ(close(s), 0);
}

// --- Mach thread suspension -----------------------------------------------------------------------------------------
TEST(DarwinMachThread, SuspendGetStateResume) {
    std::atomic<uint64_t> counter{0};
    std::atomic<bool> stop{false};
    std::atomic<int> tid{0};
    std::thread t([&] {
        tid.store(gettid());
        while (!stop.load(std::memory_order_relaxed)) counter.fetch_add(1, std::memory_order_relaxed);
    });
    while (!tid.load()) sched_yield();
    usleep(10000);
    const uint32_t port = static_cast<uint32_t>(tid.load());
    ASSERT_EQ(machlator::darwin::mach_thread_suspend(port), 0);
    const uint64_t frozen = counter.load();
    usleep(20000);
    EXPECT_EQ(counter.load(), frozen);  // it does not run while suspended
    uint32_t state[68] = {};
    uint32_t count = 68;
    ASSERT_EQ(machlator::darwin::mach_thread_get_state(port, 6 /* ARM_THREAD_STATE64 */, state, &count), 0);
    EXPECT_EQ(count, 68u);
    uint64_t sp = 0, pc = 0;
    std::memcpy(&sp, &state[2 * 31], 8);  // x0..x28, fp, lr, sp, pc, cpsr
    std::memcpy(&pc, &state[2 * 32], 8);
    EXPECT_NE(sp, 0u);
    EXPECT_NE(pc, 0u);
    ASSERT_EQ(machlator::darwin::mach_thread_resume(port), 0);
    usleep(20000);
    EXPECT_GT(counter.load(), frozen);
    stop.store(true);
    t.join();
}

// --- libobjc weak references ----------------------------------------------------------------------------------------
TEST(ObjcWeak, ClearedWhenTheObjectDies) {
    using InitFn = void* (*)(void**, void*);
    using LoadFn = void* (*)(void**);
    using DestroyFn = void (*)(void**);
    auto init_weak = sym<InitFn>(kObjc, "_objc_initWeak");
    auto load_retained = sym<LoadFn>(kObjc, "_objc_loadWeakRetained");
    auto destroy = sym<DestroyFn>(kObjc, "_objc_destroyWeak");
    auto* cls = machlator::objc::lookup_class("NSObject");
    ASSERT_NE(cls, nullptr);
    machlator::objc::ObjcObject* obj = machlator::objc::alloc_object(cls, sizeof(machlator::objc::ObjcObject));
    void* slot = nullptr;
    init_weak(&slot, obj);
    void* got = load_retained(&slot);
    EXPECT_EQ(got, obj);
    machlator::objc::release_object(static_cast<machlator::objc::ObjcObject*>(got));  // the load's +1
    machlator::objc::release_object(obj);                                                 // the last reference
    EXPECT_EQ(load_retained(&slot), nullptr);
    destroy(&slot);
}

// --- os_log ---------------------------------------------------------------------------------------------------------
TEST(OsLog, FormatsPackedArguments) {
    // libtrace buffer: summary, count, then per argument {descriptor (type << 4), size, bytes}.
    const char* text = "shader";
    uint8_t buf[64] = {};
    size_t p = 0;
    buf[p++] = 2;  // summary: has non-scalar
    buf[p++] = 3;  // 3 arguments
    const int32_t n = -42;
    buf[p++] = 0x00; buf[p++] = 4; std::memcpy(buf + p, &n, 4); p += 4;              // %d
    buf[p++] = 0x22; buf[p++] = 8; std::memcpy(buf + p, &text, 8); p += 8;            // %{public}s
    const uint64_t x = 0xbeef;
    buf[p++] = 0x00; buf[p++] = 8; std::memcpy(buf + p, &x, 8); p += 8;               // %llx
    EXPECT_EQ(machlator::frameworks::format_os_log_message("n=%d %{public}s 0x%llx %%", buf, static_cast<uint32_t>(p)),
              "n=-42 shader 0xbeef %");
}

}  // namespace
