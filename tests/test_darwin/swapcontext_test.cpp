// Darwin's swapcontext on arm64. The runner extracts the context assembly of
// runtime/darwin/darwin_libsystem_ext.cpp unchanged (apart from Mach-O directives/symbol names), so this program runs
// the same instructions as the runtime: two coroutines made by makecontext swap many times while probe values are in
// every callee-saved general and NEON register. After each resume both the live registers and the context saved for
// the coroutine are checked, as are fp/lr/sp/pc and swapcontext's 0.

#include <pthread.h>
#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>

#ifndef MLR_HAVE_SWAPCONTEXT
#error "the runner defines MLR_HAVE_SWAPCONTEXT"
#endif
#ifndef MLR_SWAPCONTEXT_REGISTERED
#error "the runner defines MLR_SWAPCONTEXT_REGISTERED"
#endif

extern "C" int mlr_darwin_getcontext(void* ucp);
extern "C" int mlr_darwin_setcontext(const void* ucp);
extern "C" void mlr_darwin_makecontext(void* ucp, void (*func)(), int argc, ...);
extern "C" [[noreturn]] void mlr_ctx_restore(const void* mctx);
extern "C" void mlr_ctx_start();

namespace {

// Darwin arm64 ucontext_t: uc_onstack @0, uc_sigmask @4, uc_stack {ss_sp @8, ss_size @16, ss_flags @24}, uc_link @32,
// uc_mcsize @40, uc_mcontext @48 (a pointer into the same block here), machine context @64.
struct alignas(16) Ctx {
    uint8_t bytes[1024];
};

template <typename T>
T& at(void* base, size_t off) { return *reinterpret_cast<T*>(static_cast<uint8_t*>(base) + off); }
template <typename T>
const T& at(const void* base, size_t off) { return *reinterpret_cast<const T*>(static_cast<const uint8_t*>(base) + off); }

int g_checks = 0, g_failed = 0;
void check(bool ok, const char* what) {
    ++g_checks;
    if (ok) return;
    if (g_failed < 40) std::printf("FAIL: %s\n", what);
    ++g_failed;
}

}  // namespace

// The test-side C parts of the context code. They follow runtime/darwin/darwin_libsystem_ext.cpp; the assembly under
// test is the runtime's own, extracted by the runner.
extern "C" void* mlr_ctx_fill(void* ucp) {
    sigset_t cur;
    pthread_sigmask(SIG_BLOCK, nullptr, &cur);
    static_assert(sizeof(cur) == sizeof(uint32_t));
    uint32_t mask = 0;
    std::memcpy(&mask, &cur, sizeof(mask));
    stack_t alt{};
    sigaltstack(nullptr, &alt);
    at<int32_t>(ucp, 0) = (alt.ss_flags & SS_ONSTACK) ? 1 : 0;
    at<uint32_t>(ucp, 4) = mask;
    void* stack_lo = nullptr;
    size_t stack_size = 0;
    if (alt.ss_flags & SS_ONSTACK) {
        stack_lo = alt.ss_sp;
        stack_size = alt.ss_size;
    } else {
        stack_size = pthread_get_stacksize_np(pthread_self());
        stack_lo = static_cast<uint8_t*>(pthread_get_stackaddr_np(pthread_self())) - stack_size;
    }
    at<void*>(ucp, 8) = stack_lo;
    at<uint64_t>(ucp, 16) = stack_size;
    at<int32_t>(ucp, 24) = (alt.ss_flags & SS_ONSTACK) ? 1 : 0;
    at<void*>(ucp, 32) = nullptr;
    at<uint64_t>(ucp, 40) = 816;
    void* mctx = static_cast<uint8_t*>(ucp) + 64;
    at<void*>(ucp, 48) = mctx;
    std::memset(mctx, 0, 16);
    return mctx;
}

extern "C" int mlr_darwin_setcontext(const void* ucp) {
    if (!ucp || at<uint64_t>(ucp, 40) == 0) return -1;
    mlr_ctx_restore(static_cast<const uint8_t*>(ucp) + 64);
}

extern "C" void mlr_makecontext_args(void* ucp, void (*func)(), int argc, const uint64_t* args) {
    if (!ucp) return;
    void* mctx = static_cast<uint8_t*>(ucp) + 64;
    at<void*>(ucp, 48) = mctx;
    auto* ss_sp = at<uint8_t*>(ucp, 8);
    const uint64_t ss_size = at<uint64_t>(ucp, 16);
    if (!ss_sp || argc < 0 || argc > 262144) {
        at<uint64_t>(ucp, 40) = 0;
        return;
    }
    std::memset(ss_sp, 0, ss_size);
    const uintptr_t fp = (reinterpret_cast<uintptr_t>(ss_sp) + ss_size) & ~uintptr_t{15};
    const int padded = std::max(argc, 8);
    const uintptr_t sp = (fp - 4 * static_cast<uintptr_t>(padded)) & ~uintptr_t{15};
    auto* slots = reinterpret_cast<int32_t*>(sp);
    for (int i = 0; i < argc; ++i) slots[i] = static_cast<int32_t>(args[i]);
    at<uint64_t>(mctx, 248) = fp;
    at<uint64_t>(mctx, 256) = reinterpret_cast<uint64_t>(&mlr_ctx_start);
    at<uint64_t>(mctx, 264) = sp;
    at<uint64_t>(mctx, 272) = reinterpret_cast<uint64_t>(&mlr_ctx_start);
    at<uint64_t>(mctx, 168) = reinterpret_cast<uint64_t>(ucp);
    at<uint64_t>(mctx, 176) = reinterpret_cast<uint64_t>(func);
    at<uint64_t>(ucp, 40) = 816;
}

extern "C" void mlr_makecontext_stk(void* ucp, void (*func)(), int argc, const uint64_t* stack_args) {
    mlr_makecontext_args(ucp, func, argc, stack_args);
}

extern "C" void mlr_ctx_done(void*) {
    std::printf("FAIL: a makecontext coroutine returned; this test uses an explicit switch back to its main context\n");
    _exit(4);
}

#if MLR_HAVE_SWAPCONTEXT
extern "C" int mlr_darwin_swapcontext(void* oucp, const void* ucp);
extern "C" int mlr_swap_probe(void* self, void* other, uint64_t base, uint64_t* observed);

// Puts base+1..base+10 in x19-x28 and base+0x101..base+0x108 (as bits) in d8-d15, then calls swapcontext. On resume it
// writes the live registers to observed[0..17]; observed[18..20] are the fp, sp and return address swapcontext should
// have saved. The probe's own callee-saved registers are restored before it returns to C++.
__asm__(
    ".text\n"
    ".globl _mlr_swap_probe\n"
    ".p2align 2\n"
    "_mlr_swap_probe:\n"
    "    stp x29, x30, [sp, #-176]!\n"
    "    mov x29, sp\n"
    "    stp x19, x20, [sp, #16]\n"
    "    stp x21, x22, [sp, #32]\n"
    "    stp x23, x24, [sp, #48]\n"
    "    stp x25, x26, [sp, #64]\n"
    "    stp x27, x28, [sp, #80]\n"
    "    stp d8, d9, [sp, #96]\n"
    "    stp d10, d11, [sp, #112]\n"
    "    stp d12, d13, [sp, #128]\n"
    "    stp d14, d15, [sp, #144]\n"
    "    str x3, [sp, #160]\n"
    "    mov x9, sp\n"
    "    str x29, [x3, #144]\n"
    "    str x9, [x3, #152]\n"
    "    adr x9, Lswap_probe_resume\n"
    "    str x9, [x3, #160]\n"
    "    add x19, x2, #1\n"
    "    add x20, x2, #2\n"
    "    add x21, x2, #3\n"
    "    add x22, x2, #4\n"
    "    add x23, x2, #5\n"
    "    add x24, x2, #6\n"
    "    add x25, x2, #7\n"
    "    add x26, x2, #8\n"
    "    add x27, x2, #9\n"
    "    add x28, x2, #10\n"
    "    add x9, x2, #257\n"
    "    fmov d8, x9\n"
    "    add x9, x2, #258\n"
    "    fmov d9, x9\n"
    "    add x9, x2, #259\n"
    "    fmov d10, x9\n"
    "    add x9, x2, #260\n"
    "    fmov d11, x9\n"
    "    add x9, x2, #261\n"
    "    fmov d12, x9\n"
    "    add x9, x2, #262\n"
    "    fmov d13, x9\n"
    "    add x9, x2, #263\n"
    "    fmov d14, x9\n"
    "    add x9, x2, #264\n"
    "    fmov d15, x9\n"
    "    bl _mlr_darwin_swapcontext\n"
    "Lswap_probe_resume:\n"
    "    ldr x3, [sp, #160]\n"
    "    stp x19, x20, [x3]\n"
    "    stp x21, x22, [x3, #16]\n"
    "    stp x23, x24, [x3, #32]\n"
    "    stp x25, x26, [x3, #48]\n"
    "    stp x27, x28, [x3, #64]\n"
    "    fmov x9, d8\n"
    "    str x9, [x3, #80]\n"
    "    fmov x9, d9\n"
    "    str x9, [x3, #88]\n"
    "    fmov x9, d10\n"
    "    str x9, [x3, #96]\n"
    "    fmov x9, d11\n"
    "    str x9, [x3, #104]\n"
    "    fmov x9, d12\n"
    "    str x9, [x3, #112]\n"
    "    fmov x9, d13\n"
    "    str x9, [x3, #120]\n"
    "    fmov x9, d14\n"
    "    str x9, [x3, #128]\n"
    "    fmov x9, d15\n"
    "    str x9, [x3, #136]\n"
    "    ldp d14, d15, [sp, #144]\n"
    "    ldp d12, d13, [sp, #128]\n"
    "    ldp d10, d11, [sp, #112]\n"
    "    ldp d8, d9, [sp, #96]\n"
    "    ldp x27, x28, [sp, #80]\n"
    "    ldp x25, x26, [sp, #64]\n"
    "    ldp x23, x24, [sp, #48]\n"
    "    ldp x21, x22, [sp, #32]\n"
    "    ldp x19, x20, [sp, #16]\n"
    "    ldp x29, x30, [sp], #176\n"
    "    ret\n");
#endif

#if MLR_HAVE_SWAPCONTEXT
namespace {

uint64_t word(const Ctx& c, size_t off) {
    uint64_t v = 0;
    std::memcpy(&v, c.bytes + off, sizeof(v));
    return v;
}

constexpr size_t kMctx = 64;
constexpr int kTurnsPerCoroutine = 24;
Ctx g_main, g_co[2];
alignas(16) uint8_t g_stacks[2][256 * 1024];
int g_entries[2] = {};
int g_probe_checks = 0;
int g_turns_left = 2 * kTurnsPerCoroutine;
int g_final_coroutine = -1;

void check_probe(const Ctx& self, uint64_t base, const uint64_t* observed, int rc) {
    ++g_probe_checks;
    check(rc == 0, "swapcontext returned 0 in a resumed coroutine");
    for (int i = 0; i < 10; ++i) {
        check(observed[i] == base + i + 1, "live x19-x28 kept over swapcontext");
        check(word(self, kMctx + 168 + 8 * i) == base + i + 1, "saved context keeps x19-x28");
    }
    for (int i = 0; i < 8; ++i) {
        check(observed[10 + i] == base + 0x101 + i, "live d8-d15 kept over swapcontext");
        check(word(self, kMctx + 416 + 16 * i) == base + 0x101 + i, "saved context keeps d8-d15");
    }
    check(word(self, kMctx + 16) == 0, "saved context resumes with x0 = 0");
    check(word(self, kMctx + 248) == observed[18], "saved context keeps fp");
    check(word(self, kMctx + 264) == observed[19], "saved context keeps sp");
    check(word(self, kMctx + 256) == observed[20], "saved context keeps lr");
    check(word(self, kMctx + 272) == observed[20], "saved context resumes at swapcontext's return");
    check(word(self, 32) == reinterpret_cast<uintptr_t>(&g_main), "swapcontext keeps uc_link");
}

void coroutine(int which) {
    const int other = 1 - which;
    for (;;) {
        const int turn = g_entries[which]++;
        const bool last = --g_turns_left == 0;
        if (last) g_final_coroutine = which;
        const uint64_t base = 0x4d00000000000000ULL + 0x1000ULL * which + 0x20ULL * turn;
        uint64_t observed[21] = {};
        const int rc = mlr_swap_probe(&g_co[which], last ? static_cast<void*>(&g_main) : static_cast<void*>(&g_co[other]),
                                          base, observed);
        check_probe(g_co[which], base, observed, rc);
        if (g_turns_left == 0) {
            mlr_darwin_swapcontext(&g_co[which], &g_main);  // both coroutines end back in main after their last check
            return;
        }
    }
}

}  // namespace
#endif

int main() {
    if (!MLR_HAVE_SWAPCONTEXT) check(false, "mlr_darwin_swapcontext is not in the extracted context assembly");
    if (!MLR_SWAPCONTEXT_REGISTERED) check(false, "_swapcontext is not registered for libSystem.B.dylib");
#if MLR_HAVE_SWAPCONTEXT
    if (MLR_SWAPCONTEXT_REGISTERED) {
        for (int i = 0; i < 2; ++i) {
            check(mlr_darwin_getcontext(&g_co[i]) == 0, "getcontext for a coroutine");
            *reinterpret_cast<void**>(g_co[i].bytes + 8) = g_stacks[i];
            *reinterpret_cast<size_t*>(g_co[i].bytes + 16) = sizeof(g_stacks[i]);
            *reinterpret_cast<void**>(g_co[i].bytes + 32) = &g_main;
            mlr_darwin_makecontext(&g_co[i], reinterpret_cast<void (*)()>(&coroutine), 1, i);
        }
        check(mlr_darwin_swapcontext(&g_main, &g_co[0]) == 0, "the first switch into coroutine 0 returns 0");
        check(g_final_coroutine >= 0, "a coroutine made the final switch back to main");
        if (g_final_coroutine >= 0) {
            check(mlr_darwin_swapcontext(&g_main, &g_co[g_final_coroutine]) == 0,
                  "resuming the final coroutine returns 0 in main");
            check(mlr_darwin_swapcontext(&g_main, &g_co[1 - g_final_coroutine]) == 0,
                  "resuming the other coroutine returns 0 in main");
        }
        check(g_entries[0] == kTurnsPerCoroutine, "coroutine 0 ran every turn");
        check(g_entries[1] == kTurnsPerCoroutine, "coroutine 1 ran every turn");
        check(g_probe_checks == 2 * kTurnsPerCoroutine, "every coroutine swap was resumed and checked");
        check(mlr_darwin_swapcontext(nullptr, &g_main) == -1, "swapcontext with a null oucp fails");
        check(mlr_darwin_swapcontext(&g_main, nullptr) == -1, "swapcontext with a null ucp fails");
    }
#endif
    std::printf("swapcontext: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
