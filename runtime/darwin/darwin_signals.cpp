#include "darwin_abi.hpp"
#include "signal_registers.hpp"
#include "signal_registers_x86.hpp"

#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/ucontext.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <thread>

#include "../core/logger.hpp"
#include "../game/game_runner.hpp"  // report_fault: the runtime's crash report for a guest-handled fatal signal
#include "../loader/lazy_code.hpp"
#include "../x86/guest.hpp"
#include "no_stop.hpp"

extern "C" bool darwin_is_jit_address(uintptr_t addr);  // darwin_memory.cpp

namespace machlator::darwin {
namespace {

constexpr const char* kTag = "MLR_SIG";

struct DarwinSigaction {
    void* handler;  // void (*)(int) or void (*)(int, siginfo_t*, void*)
    uint32_t sa_mask;
    int32_t sa_flags;
};

int darwin_sig_to_linux(int dsig) {
    switch (dsig) {
        case 7: return 0;         // Darwin SIGEMT: no Linux signal (7 is SIGBUS there)
        case 29: return 0;        // Darwin SIGINFO: no Linux signal (29 is SIGIO there)
        case 10: return SIGBUS;   // Darwin SIGBUS=10 -> Linux 7
        case 12: return SIGSYS;   // Darwin SIGSYS=12 -> Linux 31
        case 16: return SIGURG;   // Darwin SIGURG=16 -> Linux 23
        case 17: return SIGSTOP;  // Darwin SIGSTOP=17 -> Linux 19
        case 18: return SIGTSTP;  // Darwin SIGTSTP=18 -> Linux 20
        case 19: return SIGCONT;  // Darwin SIGCONT=19 -> Linux 18
        case 20: return SIGCHLD;  // Darwin SIGCHLD=20 -> Linux 17
        case 23: return SIGIO;    // Darwin SIGIO=23 -> Linux 29
        case 30: return SIGUSR1;  // Darwin SIGUSR1=30 -> Linux 10
        case 31: return SIGUSR2;  // Darwin SIGUSR2=31 -> Linux 12
        default: return dsig;     // 1..6, 8, 9, 11(SIGSEGV), 13..15 match
    }
}

void darwin_sigset_to_linux(uint32_t dmask, sigset_t* lset) {
    sigemptyset(lset);
    for (int s = 1; s < 32; ++s) {
        if (dmask & (1u << (s - 1))) {
            int ls = darwin_sig_to_linux(s);
            if (ls > 0 && ls < 64) sigaddset(lset, ls);
        }
    }
    // A game may block every signal on a thread (sigfillset), or in a handler's mask. With code that comes at its first
    // use (loader/lazy_code.hpp) each such use is a fault on the thread that runs it, and a fault while SIGSEGV is
    // blocked ends the process at once, without a report. So the fault signals are never among those a game blocks then;
    // it cannot tell, since a fault it had blocked would have ended it on a Mac as well.
    // An Intel program's code is translated as it is reached, which rests on faults as well.
    if (loader::lazy_code::wanted() || x86::active()) {
        sigdelset(lset, SIGSEGV);
        sigdelset(lset, SIGBUS);
    }
}

uint32_t linux_sigset_to_darwin(const sigset_t* lset) {
    uint32_t dmask = 0;
    if (!lset) return 0;
    for (int s = 1; s < 32; ++s) {
        int ls = darwin_sig_to_linux(s);
        if (ls > 0 && sigismember(lset, ls) == 1) {
            dmask |= (1u << (s - 1));
        }
    }
    return dmask;
}

// Darwin sigprocmask how: SIG_BLOCK=1, SIG_UNBLOCK=2, SIG_SETMASK=3
// Linux sigprocmask how:  SIG_BLOCK=0, SIG_UNBLOCK=1, SIG_SETMASK=2
int darwin_how_to_linux(int dhow) {
    if (dhow == 1) return SIG_BLOCK;
    if (dhow == 2) return SIG_UNBLOCK;
    if (dhow == 3) return SIG_SETMASK;
    return SIG_SETMASK;
}

}  // namespace

// sigsuspend(): always -1 with EINTR once a handler has run.
extern "C" int darwin_sigsuspend(const uint32_t* set) {
    sigset_t lset{};
    darwin_sigset_to_linux(set ? *set : 0, &lset);
    const int r = sigsuspend(&lset);
    sync_darwin_errno_from_host();
    return r;
}

extern "C" int darwin_sigprocmask(int how, const uint32_t* set, uint32_t* oset) {
    sigset_t lset{};
    sigset_t loset{};
    if (set) darwin_sigset_to_linux(*set, &lset);
    int r = sigprocmask(darwin_how_to_linux(how), set ? &lset : nullptr, oset ? &loset : nullptr);
    if (r == 0 && oset) *oset = linux_sigset_to_darwin(&loset);
    if (r < 0) sync_darwin_errno_from_host();
    return r;
}

extern "C" int darwin_pthread_sigmask(int how, const uint32_t* set, uint32_t* oset) {
    sigset_t lset{};
    sigset_t loset{};
    if (set) darwin_sigset_to_linux(*set, &lset);
    int r = pthread_sigmask(darwin_how_to_linux(how), set ? &lset : nullptr, oset ? &loset : nullptr);
    if (r == 0 && oset) *oset = linux_sigset_to_darwin(&loset);
    return linux_errno_to_darwin(r);
}

namespace {
// Fatal signals stay with the runtime's crash handlers (they log the faulting thread, registers and the guest call
// chain, then hand on to the system for a tombstone). A guest handler for them would get Linux siginfo/ucontext
// layouts where it reads Darwin ones (UE4's FMacPlatformCrashContext reports "access memory at address 0x0" from the
// wrong si_addr offset and then spins forever). The guest's handler is kept aside, so the guest reads back what it set.
bool runtime_keeps_signal(int lsig) {
    return lsig == SIGSEGV || lsig == SIGBUS || lsig == SIGILL || lsig == SIGFPE || lsig == SIGTRAP ||
           lsig == SIGABRT || lsig == SIGSYS;
}
// Exception: a plain handler(int) without SA_SIGINFO is a probe (OpenSSL's armcap runs an instruction under a SIGILL
// handler that siglongjmps back) and reads no layout, so it is installed; the runtime's handler comes back as soon as
// the guest restores what it had (SIG_DFL or its crash handler).
DarwinSigaction g_guest_fatal_actions[65] = {};
struct sigaction g_runtime_fatal_actions[65] = {};
bool g_runtime_fatal_saved[65] = {};

bool is_probe_handler(const DarwinSigaction* act) {
    const auto h = reinterpret_cast<uintptr_t>(act->handler);
    return h > 1 && !(act->sa_flags & 0x0040 /* SA_SIGINFO */);
}

// MACHLATOR_TRACE_SIGNALS=1: before a guest crash handler for a fatal signal runs, the runtime writes its own crash
// report (registers, guest call chain, memory at the registers). Such a handler is installed with a plain
// handler(int), so it gets no siginfo and cannot say where the fault was; and a handler that hangs instead of writing
// its own dump leaves nothing behind at all (No Man's Sky 4.70 deadlocks in pthread_mutex_lock inside its
// HandleSignal). Read once, from darwin_sigaction (never from a signal handler).
bool trace_guest_faults() {
    static const bool on = [] {
        const char* v = std::getenv("MACHLATOR_TRACE_SIGNALS");
        return v && *v && std::strcmp(v, "0") != 0;
    }();
    return on;
}
// A bad memory access is reported without the variable as well (0 turns that off): a game whose handler only prints
// "Caught SIGSEGV" and ends left a log with no word of where (No Man's Sky 7.15, log 2026-12-19 171304). One report
// per signal, so a game that tests addresses this way on purpose gets a single one.
bool trace_guest_fault(int lsig) {
    static const bool off = [] {
        const char* v = std::getenv("MACHLATOR_TRACE_SIGNALS");
        return v && std::strcmp(v, "0") == 0;
    }();
    return trace_guest_faults() || (!off && (lsig == SIGSEGV || lsig == SIGBUS));
}

// What the guest set for each signal it handles itself (by Linux number), and whether the kernel calls
// guest_signal_thunk for it (a real handler) or has SIG_DFL / SIG_IGN / something the guest never set.
DarwinSigaction g_guest_actions[65] = {};
bool g_guest_thunked[65] = {};
bool g_trace_logged[65] = {};
void guest_signal_thunk(int lsig, siginfo_t* info, void* uctx);
void guest_fault_trace_thunk(int lsig, siginfo_t* info, void* uctx);
// Watches a guest fatal-signal handler that never returns (defined with the handler entry below). Only armed with
// MACHLATOR_TRACE_SIGNALS=1: darwin_sigaction sets g_watch_guest_handlers.
void start_guest_handler_watchdog();
// Set by darwin_sigaction below (never from a handler) and read by the handler entry; the arming is opt-in with
// the trace. Declared here because the definition is with the handler entry, further down.
extern std::atomic<bool> g_watch_guest_handlers;
bool intel_has_handler(int lsig);
bool intel_handles_fault(int lsig, uint64_t addr, int code, uint32_t err, x86::Registers& r);

}  // namespace

extern "C" int darwin_sigaction(int sig, const DarwinSigaction* act, DarwinSigaction* oact) {
    int lsig = darwin_sig_to_linux(sig);
    const bool fatal = lsig > 0 && lsig < 65 && runtime_keeps_signal(lsig);
    if (fatal && lsig != SIGABRT && lsig != SIGSYS && x86::active()) {
        // An Intel program's own faults come from the translator, with the program's registers (intel_handles_fault); the
        // signals themselves are the runtime's.
        const DarwinSigaction previous = g_guest_fatal_actions[lsig];
        if (act) {
            g_guest_fatal_actions[lsig] = *act;
            x86::set_fault_handler(&intel_has_handler, &intel_handles_fault);
        }
        if (oact) *oact = previous;
        return 0;
    }
    // A plain handler(int) for a fatal signal is wrapped below (trace_guest_fault), so the runtime's crash report is
    // written before the handler runs (the report says so; the handler itself still runs unchanged).
    const bool trace_guest = fatal && act && is_probe_handler(act) && trace_guest_fault(lsig);
    if (fatal) {
        if (trace_guest_faults()) {
            g_watch_guest_handlers.store(true, std::memory_order_relaxed);
            start_guest_handler_watchdog();  // a guest fatal handler may not return: guest_handler_watchdog
        }
        const DarwinSigaction previous = g_guest_fatal_actions[lsig];
        if (act) {
            if (!g_runtime_fatal_saved[lsig]) {
                sigaction(lsig, nullptr, &g_runtime_fatal_actions[lsig]);
                g_runtime_fatal_saved[lsig] = true;
            }
            g_guest_fatal_actions[lsig] = *act;
            if (trace_guest && !g_trace_logged[lsig]) {
                g_trace_logged[lsig] = true;
                MLR_LOGI(kTag, "Signal %d (Darwin %d), guest crash handler %p: the "
                         "runtime's crash report is written before it runs", lsig, sig, act->handler);
            }
        }
        if (!act || !is_probe_handler(act)) {
            if (act) {
                sigaction(lsig, &g_runtime_fatal_actions[lsig], nullptr);
                if (reinterpret_cast<uintptr_t>(act->handler) > 1) {
                    MLR_LOGI(kTag, "Guest crash handler %p for signal %d (Darwin %d) kept aside: the runtime's crash "
                             "handler stays", act->handler, lsig, sig);
                }
            }
            if (oact) *oact = previous;
            return 0;
        }
        // A probe handler: installed below like any other; the guest reads back its own previous action.
        if (oact) {
            *oact = previous;
            oact = nullptr;
        }
    }
    // Darwin signals without a Linux counterpart (SIGEMT 7, SIGINFO 29): accepted, never delivered. Their numbers
    // are other signals on Linux (SIGBUS, SIGIO), which until 2026-12-08 got the handler instead.
    if (lsig <= 0 || lsig >= 65) {
        if (sig == 7 || sig == 29) {
            if (oact) *oact = DarwinSigaction{};
            return 0;
        }
        *darwin_errno_ptr() = kDarwinEINVAL;
        return -1;
    }
    // A guest handler is entered through guest_signal_thunk, which gives it the Darwin signal number and Darwin's
    // siginfo_t / ucontext_t. Until 2026-12-08 the handler itself was installed and got the Linux number (SIGUSR1 is 10
    // here and 30 on Darwin, where 10 is SIGBUS) and the Linux layouts. SIG_DFL / SIG_IGN go to the kernel as they are.
    const DarwinSigaction previous_guest = g_guest_actions[lsig];
    const bool previous_thunked = g_guest_thunked[lsig];
    struct sigaction lact{};
    struct sigaction loact{};
    if (act) {
        const bool real_handler = reinterpret_cast<uintptr_t>(act->handler) > 1;
        if (real_handler) {
            lact.sa_sigaction = trace_guest ? &guest_fault_trace_thunk : &guest_signal_thunk;
            lact.sa_flags = SA_SIGINFO;
            if (trace_guest) lact.sa_flags |= SA_ONSTACK;  // the report reads the faulting stack, not ours
        } else {
            lact.sa_handler = reinterpret_cast<void (*)(int)>(act->handler);
            lact.sa_flags = 0;
        }
        if (act->sa_flags & 0x0002 /* SA_RESTART */) lact.sa_flags |= SA_RESTART;
        if (act->sa_flags & 0x0004 /* SA_RESETHAND */) lact.sa_flags |= SA_RESETHAND;
        if (act->sa_flags & 0x0010 /* SA_NODEFER */) lact.sa_flags |= SA_NODEFER;
        // Darwin's bit values differ from Linux's; until 2026-12-09 these three were dropped, so a handler meant for
        // the alternate stack (a stack-overflow handler) ran on the overflowed stack.
        if (act->sa_flags & 0x0001 /* SA_ONSTACK */) lact.sa_flags |= SA_ONSTACK;
        if (act->sa_flags & 0x0008 /* SA_NOCLDSTOP */) lact.sa_flags |= SA_NOCLDSTOP;
        if (act->sa_flags & 0x0020 /* SA_NOCLDWAIT */) lact.sa_flags |= SA_NOCLDWAIT;
        darwin_sigset_to_linux(act->sa_mask, &lact.sa_mask);
        // Published before the kernel can call the thunk for it.
        g_guest_actions[lsig] = *act;
        g_guest_thunked[lsig] = real_handler;
    }
    int r = sigaction(lsig, act ? &lact : nullptr, oact ? &loact : nullptr);
    if (r < 0 && act) {
        g_guest_actions[lsig] = previous_guest;
        g_guest_thunked[lsig] = previous_thunked;
    }
    if (r == 0 && oact) {
        if (previous_thunked) {
            *oact = previous_guest;  // what the guest set, not the thunk
        } else {
            oact->handler = (loact.sa_flags & SA_SIGINFO)
                                ? reinterpret_cast<void*>(loact.sa_sigaction)
                                : reinterpret_cast<void*>(loact.sa_handler);
            oact->sa_mask = linux_sigset_to_darwin(&loact.sa_mask);
            oact->sa_flags = 0;
            if (loact.sa_flags & SA_SIGINFO) oact->sa_flags |= 0x0040;
            if (loact.sa_flags & SA_ONSTACK) oact->sa_flags |= 0x0001;
            if (loact.sa_flags & SA_RESTART) oact->sa_flags |= 0x0002;
            if (loact.sa_flags & SA_RESETHAND) oact->sa_flags |= 0x0004;
            if (loact.sa_flags & SA_NOCLDSTOP) oact->sa_flags |= 0x0008;
            if (loact.sa_flags & SA_NODEFER) oact->sa_flags |= 0x0010;
            if (loact.sa_flags & SA_NOCLDWAIT) oact->sa_flags |= 0x0020;
        }
    }
    if (r < 0) sync_darwin_errno_from_host();
    return r;
}

// --- Faults in the guest's JIT code go to the guest's handler, in Darwin layouts ----------------------------------------
// A JIT runtime turns faults in the code it generated into language exceptions: Mono's SIGSEGV handler
// (mono_sigsegv_signal_handler -> mono_arch_handle_exception) maps a fault at a managed null dereference to a
// NullReferenceException by rewriting the interrupted context (PC to its exception trampoline) and returning. Songs of
// Conquest (Unity Mono, 0.1.95) installs it for SIGSEGV / SIGBUS / SIGFPE / SIGILL; above, the runtime keeps its
// crash handler for those, so without this any managed NullReferenceException would end the process as a crash.
// Only a hardware fault (si_code > 0) whose PC is in MAP_JIT memory is dispatched, and only to a guest SA_SIGINFO
// handler. The handler gets Darwin's siginfo_t, ucontext_t and arm64 mcontext (es / ss / ns); what it changed in ss and
// ns is written back into the Linux context. If it changed nothing it did not handle the fault: the runtime's crash
// report follows as before. A fault anywhere else (the runtime, Android, the guest's own images) never goes there.
namespace {
// Darwin siginfo_t (the si_* names are macros in Bionic's headers, hence d_*).
struct DarwinSiginfo {
    int32_t d_signo;
    int32_t d_errno;
    int32_t d_code;
    int32_t d_pid;
    uint32_t d_uid;
    int32_t d_status;
    void* d_addr;
    uint64_t d_value;
    int64_t d_band;
    uint64_t pad[7];
};
static_assert(sizeof(DarwinSiginfo) == 104);
static_assert(offsetof(DarwinSiginfo, d_addr) == 24);

struct DarwinUcontext {
    int32_t uc_onstack;
    uint32_t uc_sigmask;
    void* ss_sp;  // uc_stack
    size_t ss_size;
    int32_t ss_flags;
    void* uc_link;
    size_t uc_mcsize;
    DarwinMcontext64* uc_mcontext;
};
static_assert(sizeof(DarwinUcontext) == 56);
static_assert(offsetof(DarwinUcontext, uc_mcontext) == 48);

int linux_sig_to_darwin(int lsig) {
    switch (lsig) {
        case SIGBUS: return 10;
        case SIGSYS: return 12;
        case SIGURG: return 16;
        case SIGSTOP: return 17;
        case SIGTSTP: return 18;
        case SIGCONT: return 19;
        case SIGCHLD: return 20;
        case SIGIO: return 23;
        case SIGUSR1: return 30;
        case SIGUSR2: return 31;
        default: return lsig;
    }
}

// si_code of a hardware fault. SEGV_*, BUS_* and TRAP_* have the same numbers; FPE_* and ILL_* are ordered differently.
int linux_fault_code_to_darwin(int lsig, int code) {
    if (lsig == SIGFPE) {
        static const int kFpe[] = {0, 7, 8, 1, 2, 3, 4, 5, 6};  // INTDIV INTOVF FLTDIV FLTOVF FLTUND FLTRES FLTINV FLTSUB
        return code >= 1 && code <= 8 ? kFpe[code] : code;
    }
    if (lsig == SIGILL) {
        static const int kIll[] = {0, 1, 4, 5, 2, 3, 6, 7, 8};  // ILLOPC ILLOPN ILLADR ILLTRP PRVOPC PRVREG COPROC BADSTK
        return code >= 1 && code <= 8 ? kIll[code] : code;
    }
    return code;
}

std::atomic<uint64_t> g_guest_faults_handled{0};

bool intel_has_handler(int lsig) {
    return lsig > 0 && lsig < 65 && reinterpret_cast<uintptr_t>(g_guest_fatal_actions[lsig].handler) > 1;
}
// A fault of the program's own code (a null reference of Mono's or .NET's, a probe of the processor): its handler runs as
// an ordinary call and may send the thread anywhere. With SA_ONSTACK it runs on the stack the program gave sigaltstack:
// Mono's handler writes the frame the thread goes on with right below the interrupted stack pointer, where its own frames
// were while it ran on the same stack (Moonlighter, 2026-12-29: a jump to a number of the game's at the first null
// reference).
bool intel_handles_fault(int lsig, uint64_t addr, int code, uint32_t err, x86::Registers& r) {
    if (!intel_has_handler(lsig)) return false;
    const DarwinSigaction act = g_guest_fatal_actions[lsig];
    if (act.sa_flags & 0x0004 /* SA_RESETHAND */) g_guest_fatal_actions[lsig] = {};
    const int dsig = linux_sig_to_darwin(lsig);
    const uint64_t n = g_guest_faults_handled.fetch_add(1, std::memory_order_relaxed);
    const uint64_t at = r.rip;
    const bool own_stack = (act.sa_flags & 0x0001 /* SA_ONSTACK */) && x86::to_signal_stack();
    if (n < 4) {  // before it runs: a crash handler of the game's own does not come back
        MLR_LOGI(kTag, "Fault of the program's code at %#llx, signal %d, address %#llx: its handler %p is called%s (first 4 logged)",
                 static_cast<unsigned long long>(at), lsig, static_cast<unsigned long long>(addr), act.handler,
                 own_stack ? " on its signal stack" : "");
        MLR_LOGI(kTag, "  rax %#llx rcx %#llx rdx %#llx rbx %#llx rsp %#llx rbp %#llx rsi %#llx rdi %#llx",
                 static_cast<unsigned long long>(r.gpr[0]), static_cast<unsigned long long>(r.gpr[1]),
                 static_cast<unsigned long long>(r.gpr[2]), static_cast<unsigned long long>(r.gpr[3]),
                 static_cast<unsigned long long>(r.gpr[4]), static_cast<unsigned long long>(r.gpr[5]),
                 static_cast<unsigned long long>(r.gpr[6]), static_cast<unsigned long long>(r.gpr[7]));
    }
    if (!(act.sa_flags & 0x0040 /* SA_SIGINFO */)) {
        x86::callable(reinterpret_cast<void (*)(int)>(act.handler))(dsig);
    } else {
        DarwinSiginfo info{};
        info.d_signo = dsig;
        info.d_code = linux_fault_code_to_darwin(lsig, code);
        info.d_addr = reinterpret_cast<void*>(addr);
        DarwinMcontextX86 mc{};
        mc.trapno = lsig == SIGFPE ? 0 : lsig == SIGTRAP ? 3 : lsig == SIGILL ? 6 : 14;
        mc.err = err;
        mc.faultvaddr = addr;
        registers_to_darwin(r, &mc);
        DarwinUcontext uc{};
        uc.uc_mcsize = sizeof mc;
        uc.uc_mcontext = reinterpret_cast<DarwinMcontext64*>(&mc);
        x86::callable(reinterpret_cast<void (*)(int, DarwinSiginfo*, DarwinUcontext*)>(act.handler))(dsig, &info, &uc);
        registers_from_darwin(mc, &r);
    }
    if (n < 4) {
        MLR_LOGI(kTag, "Fault of the program's code at %#llx: its handler goes on at %#llx", static_cast<unsigned long long>(at),
                 static_cast<unsigned long long>(r.rip));
    }
    return true;
}

// --- A guest crash handler that never returns ----------------------------------------------------------------------
// A guest's own handler for a fatal signal may block for ever: No Man's Sky 4.70's HandleSignal waits in
// pthread_mutex_lock, and the game then shows a black window with nothing in the log (mac-experiment/recon/01). Two
// seconds after such a handler was entered, the watchdog writes the runtime's report (when the trace did not already),
// says the handler did not return and ends the process - a reported crash instead of a hang.
//
// Part of MACHLATOR_TRACE_SIGNALS=1: a build without the trace never arms a watch (g_watch_guest_handlers, set from
// darwin_sigaction), so it can never end a run over a handler that does not come back. A watch is armed only for the
// signals a handler is likely to wait on for ever (SIGSEGV, SIGBUS, SIGABRT) - a probe handler (SIGILL / SIGTRAP for a
// CPU-feature test) recovers by siglongjmp and never returns through our frame, so it must not leave one armed. The
// watch is per thread (a free slot of g_watch): a second thread entering a handler does not overwrite or disarm the
// first. The handler side only stores a few words and a copy of the siginfo / ucontext (async-signal-safe); the thread
// itself is started from darwin_sigaction, never from a handler.
constexpr int64_t kGuestHandlerLimitNs = 2'000'000'000LL;
constexpr int kMaxWatchedGuestHandlers = 8;
struct GuestHandlerWatch {
    std::atomic<int64_t> deadline{0};  // CLOCK_MONOTONIC ns the handler must return by; 0 = free, 1 = being armed
    std::atomic<int> sig{0};
    siginfo_t info{};
    ucontext_t uctx{};
};
GuestHandlerWatch g_watch[kMaxWatchedGuestHandlers];
std::atomic<bool> g_watch_started{false};
// Set once from darwin_sigaction (never from a handler) when MACHLATOR_TRACE_SIGNALS=1 is on; the handler side reads it
// to decide whether to arm a watch. An atomic so the handler's thread sees the writer's store.
std::atomic<bool> g_watch_guest_handlers{false};
thread_local int t_watch_slot = -1;  // slot arm_guest_handler_watch took on this thread, -1 = none

int64_t monotonic_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec;
}

void guest_handler_watchdog() {
    for (;;) {
        const int64_t now = monotonic_ns();
        for (int i = 0; i < kMaxWatchedGuestHandlers; ++i) {
            const int64_t deadline = g_watch[i].deadline.load(std::memory_order_acquire);
            if (deadline <= 1 || now < deadline) continue;  // 0 = free, 1 = being armed
            const int sig = g_watch[i].sig.load(std::memory_order_relaxed);
            machlator::game::report_fault(sig, &g_watch[i].info, &g_watch[i].uctx,
                                          "  (the guest's crash handler did not return within 2 s: the process is ended "
                                          "here, the log above is all there is)\n");
            _exit(128 + sig);
        }
        usleep(50 * 1000);
    }
}

void start_guest_handler_watchdog() {
    if (g_watch_started.exchange(true, std::memory_order_acq_rel)) return;
    std::thread(guest_handler_watchdog).detach();
}

// Takes a free slot and publishes the deadline last, so the watchdog never reads a half-written entry (1 = claimed).
void arm_guest_handler_watch(int lsig, siginfo_t* info, void* uctx) {
    for (int i = 0; i < kMaxWatchedGuestHandlers; ++i) {
        int64_t expect = 0;
        if (!g_watch[i].deadline.compare_exchange_strong(expect, 1, std::memory_order_acq_rel)) continue;
        g_watch[i].sig.store(lsig, std::memory_order_relaxed);
        if (info) std::memcpy(&g_watch[i].info, info, sizeof(siginfo_t));
        if (uctx) std::memcpy(&g_watch[i].uctx, uctx, sizeof(ucontext_t));
        t_watch_slot = i;
        g_watch[i].deadline.store(monotonic_ns() + kGuestHandlerLimitNs, std::memory_order_release);
        return;
    }
}

void disarm_guest_handler_watch() {
    if (t_watch_slot < 0) return;
    g_watch[t_watch_slot].deadline.store(0, std::memory_order_release);
    t_watch_slot = -1;
}

// Entry of every guest signal handler (darwin_sigaction): the handler gets the Darwin signal number and, with
// SA_SIGINFO, Darwin's siginfo_t and a ucontext_t with the interrupted thread's registers. The thread goes on with what the
// handler left there: .NET's collector stops a thread by a signal, waits in the handler, moves objects and writes their
// new addresses into these registers. Until 0.5.96 that was dropped, and the thread went on with the old addresses
// (nxnative's shader translator: another shader failed or came out wrong in every run).
void call_guest_handler(int lsig, siginfo_t* info, void* uctx) {
    if (lsig <= 0 || lsig >= 65) return;
    // sent by a thread, not a fault: it may come later (no_stop.hpp)
    if (info && info->si_code <= 0 && (x86::not_now(lsig, info) || stop_put_off(lsig, info))) return;
    const DarwinSigaction act = g_guest_actions[lsig];
    if (reinterpret_cast<uintptr_t>(act.handler) <= 1) return;
    if (act.sa_flags & 0x0004 /* SA_RESETHAND */) {  // the kernel went back to SIG_DFL when it called us
        g_guest_actions[lsig].handler = nullptr;
        g_guest_thunked[lsig] = false;
    }
    const int saved_errno = errno;
    const int dsig = linux_sig_to_darwin(lsig);
    // Armed only with MACHLATOR_TRACE_SIGNALS=1 (g_watch_guest_handlers), and only for the signals a guest handler
    // is likely to wait on for ever (No Man's Sky's HandleSignal does it on SIGSEGV): a probe handler (SIGILL /
    // SIGTRAP for a CPU-feature test) recovers by siglongjmp and never comes back through this frame, so it must not
    // leave a watch armed.
    const bool watched = g_watch_guest_handlers.load(std::memory_order_relaxed) &&
                         (lsig == SIGSEGV || lsig == SIGBUS || lsig == SIGABRT);
    if (!(act.sa_flags & 0x0040 /* SA_SIGINFO */)) {
        if (watched) arm_guest_handler_watch(lsig, info, uctx);
        if (x86::active()) x86::call_in_signal(uctx, act.handler, static_cast<uint64_t>(dsig), 0, 0, act.sa_flags & 1 /* SA_ONSTACK */);
        else reinterpret_cast<void (*)(int)>(act.handler)(dsig);
        if (watched) disarm_guest_handler_watch();
        errno = saved_errno;
        return;
    }
    DarwinSiginfo dinfo{};
    dinfo.d_signo = dsig;
    DarwinMcontext64 mc{};
    DarwinUcontext duc{};
    duc.uc_mcsize = sizeof(DarwinMcontext64);
    duc.uc_mcontext = &mc;
    if (info) {
        dinfo.d_errno = info->si_errno;
        if (info->si_code > 0) {  // raised by the kernel for this thread: a fault code and address
            dinfo.d_code = linux_fault_code_to_darwin(lsig, info->si_code);
            dinfo.d_addr = info->si_addr;
            dinfo.d_pid = getpid();
            dinfo.d_uid = getuid();
        } else {  // sent (kill, pthread_kill, sigqueue, a timer): SI_USER is 0 on both systems
            dinfo.d_pid = info->si_pid;
            dinfo.d_uid = info->si_uid;
            if (lsig == SIGCHLD) dinfo.d_status = info->si_status;
        }
    }
    if (x86::active()) {
        // The registers are for reading: a thread stopped in the middle of translated code goes on as it was.
        x86::Registers r{};
        if (!uctx || !x86::program_state(uctx, &r.rip, r.gpr)) r = {};
        r.rflags = 0x202;
        r.fcw = 0x37f;
        r.mxcsr = 0x1f80;
        DarwinMcontextX86 own{};
        registers_to_darwin(r, &own);
        duc.uc_mcsize = sizeof own;
        duc.uc_mcontext = reinterpret_cast<DarwinMcontext64*>(&own);
        if (watched) arm_guest_handler_watch(lsig, info, uctx);
        x86::call_in_signal(uctx, act.handler, static_cast<uint64_t>(dsig), reinterpret_cast<uint64_t>(&dinfo),
                            reinterpret_cast<uint64_t>(&duc), act.sa_flags & 1 /* SA_ONSTACK */);
        if (watched) disarm_guest_handler_watch();
        errno = saved_errno;
        return;
    }
#if defined(__aarch64__)
    if (auto* uc = static_cast<ucontext_t*>(uctx)) {
        mc.far = reinterpret_cast<uint64_t>(dinfo.d_addr);
        registers_to_darwin(uc->uc_mcontext, &mc);
        duc.uc_sigmask = linux_sigset_to_darwin(&uc->uc_sigmask);
        duc.ss_sp = uc->uc_stack.ss_sp;
        duc.ss_size = uc->uc_stack.ss_size;
        duc.ss_flags = uc->uc_stack.ss_flags;
    }
#else
    (void)uctx;
#endif
    if (watched) arm_guest_handler_watch(lsig, info, uctx);
    const DarwinMcontext64 before = mc;
    reinterpret_cast<void (*)(int, DarwinSiginfo*, DarwinUcontext*)>(act.handler)(dsig, &dinfo, &duc);
#if defined(__aarch64__)
    if (uctx) registers_from_darwin(before, mc, &static_cast<ucontext_t*>(uctx)->uc_mcontext);
#else
    (void)before;
#endif
    if (watched) disarm_guest_handler_watch();
    errno = saved_errno;
}

// The kernel's entry for a guest handler: the handler alone (as before).
void guest_signal_thunk(int lsig, siginfo_t* info, void* uctx) { call_guest_handler(lsig, info, uctx); }

// The kernel's entry for a traced signal (trace_guest_fault, darwin_sigaction): the runtime's crash report first, then the
// guest's handler, unchanged. A fault in JIT code the guest turns into an exception is handled as without the trace
// (Mono's NullReferenceException), not reported. A handler that hangs (No Man's Sky's does) leaves the report.
void guest_fault_trace_thunk(int lsig, siginfo_t* info, void* uctx) {
    if (guest_fault_dispatch(lsig, info, uctx)) return;
    // One report per signal number: a game's own probes (SIGILL for CPU features, HttpClient and PlayFab take
    // one each) repeat, and each report costs a few hundred lines and a stack walk - after the first, the
    // guest's handler gets its signals as it always did.
    static std::atomic<bool> s_reported[65];
    if (lsig > 0 && lsig < 65 && !s_reported[lsig].exchange(true, std::memory_order_acq_rel)) {
        machlator::game::report_fault(lsig, info, uctx,
                                     "  (the guest's own handler runs after this report: if the game goes on, it "
                                     "caught this itself; if that handler hangs, nothing else is written)\n");
    }
    call_guest_handler(lsig, info, uctx);
}
}  // namespace

namespace {
struct FaultRange {
    std::atomic<uintptr_t> start{0};  // 0 = free; written last
    uintptr_t end = 0;
};
FaultRange g_fault_ranges[64];
std::mutex g_fault_ranges_mtx;
std::atomic<bool> g_guest_takes_page_faults{false};
std::atomic<void (*)(void*, size_t)> g_exec_memory_hook{nullptr};
std::atomic<void (*)(void*, size_t, bool)> g_code_room_hook{nullptr};

// Faults whose guest handler is running, for a handler that ends the process instead of coming back
// (report_fault_being_handled). Taken and left by the faulting thread alone.
struct RunningFault {
    std::atomic<pid_t> tid{0};
    int sig = 0;
    void* info = nullptr;
    void* uctx = nullptr;
};
RunningFault g_running_faults[32];

struct RunningFaultScope {
    RunningFault* slot = nullptr;
    RunningFaultScope(int sig, void* info, void* uctx) {
        const pid_t tid = gettid();
        for (RunningFault& f : g_running_faults) {
            pid_t none = 0;
            if (!f.tid.compare_exchange_strong(none, -1, std::memory_order_acq_rel)) continue;
            f.sig = sig;
            f.info = info;
            f.uctx = uctx;
            f.tid.store(tid, std::memory_order_release);
            slot = &f;
            return;
        }
    }
    ~RunningFaultScope() {
        if (slot) slot->tid.store(0, std::memory_order_release);
    }
};

// A handler that came back and changed nothing: the access runs again, as on a Mac. Again and again at one place
// within a moment means nobody makes the page accessible: false, the runtime's crash report follows. (The same
// instruction at the same address once a frame is the game's ordinary work, hence the time.)
bool try_access_again(uintptr_t pc, uintptr_t addr) {
    struct Last {
        std::atomic<uint64_t> key{0};
        std::atomic<int64_t> ns{0};
        std::atomic<uint32_t> n{0};
    };
    static Last last[256];
    const auto tid = static_cast<uint64_t>(gettid());
    Last& l = last[(tid * 0x9E3779B97F4A7C15ull) >> 56];
    const uint64_t key = (pc * 31) ^ (static_cast<uint64_t>(addr) << 7) ^ (tid << 44) ^ 1;
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const int64_t now = ts.tv_sec * 1000000000ll + ts.tv_nsec;
    const bool same = l.key.exchange(key, std::memory_order_relaxed) == key &&
                      now - l.ns.exchange(now, std::memory_order_relaxed) < 1000000;
    if (!same) {
        l.ns.store(now, std::memory_order_relaxed);
        l.n.store(0, std::memory_order_relaxed);
        return true;
    }
    return l.n.fetch_add(1, std::memory_order_relaxed) < 200;
}

bool in_guest_fault_range(uintptr_t pc) {
    for (const FaultRange& r : g_fault_ranges) {
        const uintptr_t start = r.start.load(std::memory_order_acquire);
        if (start != 0 && pc >= start && pc < r.end) return true;
    }
    return false;
}
}  // namespace

void add_guest_fault_range(uintptr_t start, uintptr_t end) {
    std::lock_guard lock(g_fault_ranges_mtx);
    for (FaultRange& r : g_fault_ranges) {
        if (r.start.load(std::memory_order_relaxed) != 0) continue;
        r.end = end;
        r.start.store(start, std::memory_order_release);
        return;
    }
    MLR_LOGW(kTag, "No room for another guest fault range (%#lx)", static_cast<unsigned long>(start));
}

void set_guest_takes_page_faults(bool on) {
    g_guest_takes_page_faults.store(on, std::memory_order_release);
    MLR_LOGI(kTag, "Refused memory accesses go to the program's own handler first: %s", on ? "yes" : "no");
}

void set_exec_memory_hook(void (*hook)(void*, size_t), void (*room)(void*, size_t, bool)) {
    g_code_room_hook.store(room, std::memory_order_release);
    g_exec_memory_hook.store(hook, std::memory_order_release);
}

void (*code_room_hook())(void*, size_t, bool) { return g_code_room_hook.load(std::memory_order_acquire); }

void before_memory_becomes_executable(void* addr, size_t len, int prot) {
    auto* const hook = g_exec_memory_hook.load(std::memory_order_acquire);
    if (!hook || !(prot & PROT_EXEC) || (prot & PROT_WRITE) || len == 0) return;
    const auto start = reinterpret_cast<uintptr_t>(addr);
    if (darwin_is_jit_address(start)) return;
    if (!in_guest_fault_range(start) || !in_guest_fault_range(start + len - 1)) add_guest_fault_range(start, start + len);
    hook(addr, len);
}

void report_fault_being_handled(const char* follow_up) {
    const pid_t tid = gettid();
    for (const RunningFault& f : g_running_faults) {
        if (f.tid.load(std::memory_order_acquire) != tid) continue;
        machlator::game::report_fault(f.sig, f.info, f.uctx, follow_up);
        return;
    }
}

bool guest_fault_dispatch(int lsig, void* info_raw, void* uctx_raw) {
#if defined(__aarch64__)
    if (!(lsig == SIGSEGV || lsig == SIGBUS || lsig == SIGILL || lsig == SIGFPE || lsig == SIGTRAP)) return false;
    auto* info = static_cast<siginfo_t*>(info_raw);
    auto* uc = static_cast<ucontext_t*>(uctx_raw);
    if (!info || !uc || info->si_code <= 0) return false;  // sent by a thread (kill, abort): not a fault
    const DarwinSigaction act = g_guest_fatal_actions[lsig];
    if (reinterpret_cast<uintptr_t>(act.handler) <= 1 || !(act.sa_flags & 0x0040 /* SA_SIGINFO */)) return false;
    const auto fault_pc = static_cast<uintptr_t>(uc->uc_mcontext.pc);
    // A page the program made read-only itself, written by whatever code (set_guest_takes_page_faults).
    const bool page_fault = (lsig == SIGSEGV || lsig == SIGBUS) && g_guest_takes_page_faults.load(std::memory_order_acquire);
    if (!page_fault && !darwin_is_jit_address(fault_pc) && !in_guest_fault_range(fault_pc)) return false;

    const int dsig = linux_sig_to_darwin(lsig);
    DarwinSiginfo dinfo{};
    dinfo.d_signo = dsig;
    dinfo.d_code = linux_fault_code_to_darwin(lsig, info->si_code);
    dinfo.d_pid = getpid();
    dinfo.d_uid = getuid();
    dinfo.d_addr = info->si_addr;

    DarwinMcontext64 mc{};
    mc.far = reinterpret_cast<uint64_t>(info->si_addr);
    if (const uint8_t* esr = find_frame_record(uc->uc_mcontext, kFrameEsr, 16)) {
        uint64_t v = 0;
        std::memcpy(&v, esr + 8, 8);
        mc.esr = static_cast<uint32_t>(v);
    }
    // EXC_BAD_ACCESS 1, EXC_BAD_INSTRUCTION 2, EXC_ARITHMETIC 3, EXC_BREAKPOINT 6
    mc.exception = lsig == SIGILL ? 2 : lsig == SIGFPE ? 3 : lsig == SIGTRAP ? 6 : 1;
    registers_to_darwin(uc->uc_mcontext, &mc);
    const DarwinMcontext64 before = mc;

    DarwinUcontext duc{};
    duc.uc_onstack = 1;
    duc.uc_sigmask = linux_sigset_to_darwin(&uc->uc_sigmask);
    duc.ss_sp = uc->uc_stack.ss_sp;
    duc.ss_size = uc->uc_stack.ss_size;
    duc.ss_flags = uc->uc_stack.ss_flags;
    duc.uc_mcsize = sizeof(DarwinMcontext64);
    duc.uc_mcontext = &mc;

    const uint64_t n = g_guest_faults_handled.fetch_add(1, std::memory_order_relaxed);
    {
        const RunningFaultScope running(lsig, info_raw, uctx_raw);
        reinterpret_cast<void (*)(int, DarwinSiginfo*, DarwinUcontext*)>(act.handler)(dsig, &dinfo, &duc);
    }

    if (!registers_from_darwin(before, mc, &uc->uc_mcontext)) {
        // Not handled: the runtime's crash report follows. A page fault's handler answers by making the page writable.
        return page_fault && try_access_again(fault_pc, reinterpret_cast<uintptr_t>(info->si_addr));
    }
    if (n < 4) {
        MLR_LOGI(kTag, "Fault in JIT or managed code (signal %d, Darwin %d, code %d, addr %p, pc %#llx) handled by the guest's "
                 "handler %p: resumes at %#llx (first 4 logged)", lsig, dsig, info->si_code, info->si_addr,
                 static_cast<unsigned long long>(before.pc), act.handler, static_cast<unsigned long long>(mc.pc));
    }
    return true;
#else
    (void)lsig; (void)info_raw; (void)uctx_raw;
    return false;
#endif
}

extern "C" void* darwin_signal(int sig, void* handler) {
    DarwinSigaction act{handler, 0, 2 /* SA_RESTART: signal() is BSD's on macOS, a call it interrupts goes on */};
    DarwinSigaction old{};
    if (darwin_sigaction(sig, &act, &old) != 0) {
        return reinterpret_cast<void*>(-1);
    }
    return old.handler;
}

// Pure ARM64 Darwin jmp_buf (192B) / sigjmp_buf (196B) layout:
// +0..+175:  x19..x30, sp, d8..d15 (21 * 8 = 168 bytes)
// +176..+179: savemask (int32)
// +180..+183: saved darwin sigmask (uint32)
#if defined(__aarch64__)
extern "C" int darwin_setjmp(void* env);
extern "C" void darwin_longjmp(void* env, int val);
extern "C" int darwin_sigsetjmp(void* env, int savemask);
extern "C" void darwin_siglongjmp(void* env, int val);

extern "C" void mlr_save_sigmask_helper(void* env, int savemask) {
    *reinterpret_cast<int32_t*>(static_cast<uint8_t*>(env) + 176) = savemask;
    if (savemask != 0) {
        uint32_t mask = 0;
        darwin_sigprocmask(1 /* SIG_BLOCK */, nullptr, &mask);
        *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(env) + 180) = mask;
    }
}

extern "C" void mlr_restore_sigmask_helper(void* env) {
    int32_t savemask = *reinterpret_cast<const int32_t*>(static_cast<const uint8_t*>(env) + 176);
    if (savemask != 0) {
        uint32_t mask = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(env) + 180);
        darwin_sigprocmask(3 /* SIG_SETMASK */, &mask, nullptr);
    }
}

__asm__(
    ".text\n"
    ".align 4\n"
    ".global darwin_setjmp\n"
    ".type darwin_setjmp, %function\n"
    "darwin_setjmp:\n"
    "  mov x1, #0\n"
    ".global darwin_sigsetjmp\n"
    ".type darwin_sigsetjmp, %function\n"
    "darwin_sigsetjmp:\n"
    "  stp x19, x20, [x0, #0]\n"
    "  stp x21, x22, [x0, #16]\n"
    "  stp x23, x24, [x0, #32]\n"
    "  stp x25, x26, [x0, #48]\n"
    "  stp x27, x28, [x0, #64]\n"
    "  stp x29, x30, [x0, #80]\n"
    "  mov x9, sp\n"
    "  str x9, [x0, #96]\n"
    "  stp d8,  d9,  [x0, #104]\n"
    "  stp d10, d11, [x0, #120]\n"
    "  stp d12, d13, [x0, #136]\n"
    "  stp d14, d15, [x0, #152]\n"
    "  stp x29, x30, [sp, #-16]!\n"
    "  bl  mlr_save_sigmask_helper\n"
    "  ldp x29, x30, [sp], #16\n"
    "  mov w0, #0\n"
    "  ret\n"

    ".align 4\n"
    ".global darwin_longjmp\n"
    ".type darwin_longjmp, %function\n"
    "darwin_longjmp:\n"
    ".global darwin_siglongjmp\n"
    ".type darwin_siglongjmp, %function\n"
    "darwin_siglongjmp:\n"
    "  stp x0, x1, [sp, #-16]!\n"
    "  bl  mlr_restore_sigmask_helper\n"
    "  ldp x0, x1, [sp], #16\n"
    "  ldp x19, x20, [x0, #0]\n"
    "  ldp x21, x22, [x0, #16]\n"
    "  ldp x23, x24, [x0, #32]\n"
    "  ldp x25, x26, [x0, #48]\n"
    "  ldp x27, x28, [x0, #64]\n"
    "  ldp x29, x30, [x0, #80]\n"
    "  ldr x9, [x0, #96]\n"
    "  mov sp, x9\n"
    "  ldp d8,  d9,  [x0, #104]\n"
    "  ldp d10, d11, [x0, #120]\n"
    "  ldp d12, d13, [x0, #136]\n"
    "  ldp d14, d15, [x0, #152]\n"
    "  cmp w1, #0\n"
    "  csinc w0, w1, wzr, ne\n"
    "  ret\n"
);
#endif

}  // namespace machlator::darwin
