#include "darwin_libsystem_ext.hpp"

#include <fcntl.h>
#include <ifaddrs.h>
#include <linux/fs.h>
#include <linux/futex.h>
#include <linux/if_link.h>
#include <malloc.h>
#include <net/if.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netpacket/packet.h>
#include <pthread.h>
#include <regex.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/times.h>
#include <sys/uio.h>
#include <sys/utsname.h>
#include <termios.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <thread>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <locale.h>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "../core/logger.hpp"
#include "../x86/guest.hpp"
#include "../core/memory_fault_hook.hpp"
#include "cold_memory.hpp"
#include "clone_tree.hpp"
#include "darwin_abi.hpp"
#include "darwin_fts.hpp"
#include "fork_in_place.hpp"
#include "guest_pthread.hpp"
#include "icmp_dgram.hpp"
#include "darwin_libarchive.hpp"
#include "expat_api.hpp"
#include "thread_policy.hpp"
#include "../vfs/net_vfs.hpp"
#include "no_stop.hpp"

#include <dlfcn.h>

extern "C" int darwin_dladdr(const void* address, void* info);  // darwin_sysctl_env.cpp

extern "C" {  // compiler-rt
_Complex double __muldc3(double, double, double, double);
_Complex double __divdc3(double, double, double, double);
_Complex float __mulsc3(float, float, float, float);
_Complex float __divsc3(float, float, float, float);
}

namespace machlator::darwin {
extern "C" FILE* darwin_fopen(const char* path, const char* mode);
extern "C" ssize_t darwin_read(int fd, void* buf, size_t n);
extern "C" int darwin_pthread_attr_set_qos_class_np(DarwinPthreadAttr* attr, int qos, int rel);
extern "C" int darwin_pthread_create(pthread_t* thread, const DarwinPthreadAttr* attr, void* (*start)(void*), void* arg);
extern "C" int darwin_pthread_get_qos_class_np(pthread_t thr, int* qos, int* rel);
extern "C" unsigned darwin_if_nametoindex(const char* name);  // darwin_sysctl_env.cpp
extern "C" int darwin_sysctlnametomib(const char* name, int* mibp, size_t* sizep);  // darwin_sysctl_env.cpp
extern "C" void darwin_qos_note_main_thread();
}  // namespace machlator::darwin

// --- Darwin ucontext (arm64) ------------------------------------------------------------------------------------------
// The layout and the code follow Apple's libplatform (src/ucontext/arm64: getcontext.s, _setcontext.s, _ctx_start.s,
// asm_help.h; generic/makecontext.c, setcontext.c, getmcontext.c):
//   ucontext_t: uc_onstack @0 (int), uc_sigmask @4 (uint32), uc_stack {ss_sp @8, ss_size @16, ss_flags @24},
//   uc_link @32, uc_mcsize @40, uc_mcontext @48 (pointer), __mcontext_data @64 (816 bytes: exception state 16,
//   thread state 272, NEON state 528).
//   In the machine context: x0 @16, x19..x28 @168.., fp @248, lr @256, sp @264, pc @272, cpsr @280, v8..v15 (their
//   low halves d8..d15) @416 + 16 * (n - 8).
// getcontext keeps what a call keeps (x19-x28, fp, lr, sp, d8-d15) and makes the saved x0 zero, so setcontext returns a
// second time from getcontext with 0. swapcontext saves the same into oucp (a resume of it is swapcontext returning 0)
// and resumes ucp. makecontext puts up to 8 int arguments in w0-w7 through _ctx_start, which calls
// the function with x19 = the context and x20 = the function; when it returns, uc_link is resumed or, when there is
// none, the process exits with status 0.
extern "C" void* mlr_ctx_fill(void* ucp);
extern "C" void mlr_ctx_done(void* ucp);
extern "C" void mlr_makecontext_args(void* ucp, void (*func)(), int argc, const uint64_t* args);
extern "C" void mlr_makecontext_stk(void* ucp, void (*func)(), int argc, const uint64_t* stack_args);
extern "C" [[noreturn]] void mlr_ctx_restore(const void* mctx);
extern "C" void mlr_ctx_start();
extern "C" int mlr_darwin_sem_open_impl(const char* name, int oflag, uint64_t mode, uint64_t value, void** out);
__asm__(
    ".text\n"
    ".globl mlr_darwin_getcontext\n"
    ".type mlr_darwin_getcontext, %function\n"
    ".p2align 2\n"
    "mlr_darwin_getcontext:\n"
    "    stp x29, x30, [sp, #-16]!\n"
    "    mov x29, sp\n"
    "    bl mlr_ctx_fill\n"  // x0 = &__mcontext_data; x19-x28, d8-d15 are kept by the C code
    "    ldp x29, x30, [sp], #16\n"
    "    mov x11, sp\n"
    "    stp x29, x30, [x0, #248]\n"
    "    str x11, [x0, #264]\n"
    "    str x30, [x0, #272]\n"
    "    stp x19, x20, [x0, #168]\n"
    "    stp x21, x22, [x0, #184]\n"
    "    stp x23, x24, [x0, #200]\n"
    "    stp x25, x26, [x0, #216]\n"
    "    stp x27, x28, [x0, #232]\n"
    "    str xzr, [x0, #16]\n"
    "    str d8, [x0, #416]\n"
    "    str d9, [x0, #432]\n"
    "    str d10, [x0, #448]\n"
    "    str d11, [x0, #464]\n"
    "    str d12, [x0, #480]\n"
    "    str d13, [x0, #496]\n"
    "    str d14, [x0, #512]\n"
    "    str d15, [x0, #528]\n"
    "    mov x0, #0\n"
    "    ret\n"
    ".size mlr_darwin_getcontext, .-mlr_darwin_getcontext\n"
    "\n"
    // swapcontext(oucp, ucp): the saved frame is the caller's, so a resume of oucp is this call returning 0. Then
    // ucp is taken as in setcontext (a tail call: its error is this call's error).
    ".globl mlr_darwin_swapcontext\n"
    ".type mlr_darwin_swapcontext, %function\n"
    ".p2align 2\n"
    "mlr_darwin_swapcontext:\n"
    "    cbz x0, .Lmlr_swapcontext_invalid\n"
    "    cbz x1, .Lmlr_swapcontext_invalid\n"
    "    stp x29, x30, [sp, #-32]!\n"
    "    mov x29, sp\n"
    "    ldr x2, [x0, #32]\n"  // uc_link is the caller's setting, not a part of the current context
    "    stp x1, x2, [sp, #16]\n"
    "    bl mlr_ctx_fill\n"  // x0 = oucp's &__mcontext_data; x19-x28, d8-d15 are kept by the C code
    "    ldp x1, x2, [sp, #16]\n"
    "    ldp x29, x30, [sp], #32\n"
    "    str x2, [x0, #-32]\n"  // uc_link at ucp+32, with x0 = ucp+64
    "    mov x11, sp\n"
    "    stp x29, x30, [x0, #248]\n"
    "    str x11, [x0, #264]\n"
    "    str x30, [x0, #272]\n"
    "    stp x19, x20, [x0, #168]\n"
    "    stp x21, x22, [x0, #184]\n"
    "    stp x23, x24, [x0, #200]\n"
    "    stp x25, x26, [x0, #216]\n"
    "    stp x27, x28, [x0, #232]\n"
    "    str xzr, [x0, #16]\n"
    "    str d8, [x0, #416]\n"
    "    str d9, [x0, #432]\n"
    "    str d10, [x0, #448]\n"
    "    str d11, [x0, #464]\n"
    "    str d12, [x0, #480]\n"
    "    str d13, [x0, #496]\n"
    "    str d14, [x0, #512]\n"
    "    str d15, [x0, #528]\n"
    "    mov x0, x1\n"
    "    b mlr_darwin_setcontext\n"
    ".Lmlr_swapcontext_invalid:\n"
    "    mov x0, xzr\n"  // setcontext(nullptr) gives EINVAL without touching a context
    "    b mlr_darwin_setcontext\n"
    ".size mlr_darwin_swapcontext, .-mlr_darwin_swapcontext\n"
    "\n"
    ".globl mlr_ctx_restore\n"
    ".type mlr_ctx_restore, %function\n"
    ".p2align 2\n"
    "mlr_ctx_restore:\n"
    "    ldp x19, x20, [x0, #168]\n"
    "    ldp x21, x22, [x0, #184]\n"
    "    ldp x23, x24, [x0, #200]\n"
    "    ldp x25, x26, [x0, #216]\n"
    "    ldp x27, x28, [x0, #232]\n"
    "    ldr d8, [x0, #416]\n"
    "    ldr d9, [x0, #432]\n"
    "    ldr d10, [x0, #448]\n"
    "    ldr d11, [x0, #464]\n"
    "    ldr d12, [x0, #480]\n"
    "    ldr d13, [x0, #496]\n"
    "    ldr d14, [x0, #512]\n"
    "    ldr d15, [x0, #528]\n"
    "    ldp x10, x12, [x0, #248]\n"
    "    ldr x11, [x0, #264]\n"
    "    ldr x13, [x0, #272]\n"  // pc: resumes where the context says (equal to lr in the contexts made here)
    "    mov sp, x11\n"
    "    mov x29, x10\n"
    "    mov x30, x12\n"
    "    mov x0, #0\n"
    "    br x13\n"
    ".size mlr_ctx_restore, .-mlr_ctx_restore\n"
    "\n"
    ".globl mlr_ctx_start\n"
    ".type mlr_ctx_start, %function\n"
    ".p2align 2\n"
    "mlr_ctx_start:\n"
    "    ldp w0, w1, [sp], #32\n"
    "    ldp w2, w3, [sp, #-24]\n"
    "    ldp w4, w5, [sp, #-16]\n"
    "    ldp w6, w7, [sp, #-8]\n"
    "    blr x20\n"
    "    mov sp, x29\n"
    "    mov x0, x19\n"
    "    bl mlr_ctx_done\n"
    "    brk #666\n"
    ".size mlr_ctx_start, .-mlr_ctx_start\n"
    "\n"
    // makecontext(ucp, func, argc, ...): Darwin passes every variadic argument on the stack, in 8-byte slots.
    ".globl mlr_darwin_makecontext\n"
    ".type mlr_darwin_makecontext, %function\n"
    ".p2align 2\n"
    "mlr_darwin_makecontext:\n"
    "    mov x3, sp\n"
    "    b mlr_makecontext_stk\n"
    ".size mlr_darwin_makecontext, .-mlr_darwin_makecontext\n"
    "\n"
    // sem_open(name, oflag, ...): mode and value are variadic (on the stack) and read only with O_CREAT. The result
    // comes back through a slot on this frame.
    ".globl mlr_darwin_sem_open\n"
    ".type mlr_darwin_sem_open, %function\n"
    ".p2align 2\n"
    "mlr_darwin_sem_open:\n"
    "    ldr x2, [sp]\n"
    "    ldr x3, [sp, #8]\n"
    "    stp x29, x30, [sp, #-32]!\n"
    "    mov x29, sp\n"
    "    add x4, sp, #16\n"
    "    bl mlr_darwin_sem_open_impl\n"
    "    ldr x0, [sp, #16]\n"
    "    ldp x29, x30, [sp], #32\n"
    "    ret\n"
    ".size mlr_darwin_sem_open, .-mlr_darwin_sem_open\n"
    "\n"
    // execl / execlp / execle(path, arg0, ...): arg1 and what follows, up to the null pointer (and execle's environment
    // behind it), are variadic: on the stack. lr stays the caller's.
    ".globl mlr_darwin_execl\n"
    ".type mlr_darwin_execl, %function\n"
    ".p2align 2\n"
    "mlr_darwin_execl:\n"
    "    mov x2, sp\n"
    "    b mlr_execl_stk\n"
    ".size mlr_darwin_execl, .-mlr_darwin_execl\n"
    "\n"
    ".globl mlr_darwin_execle\n"
    ".type mlr_darwin_execle, %function\n"
    ".p2align 2\n"
    "mlr_darwin_execle:\n"
    "    mov x2, sp\n"
    "    b mlr_execle_stk\n"
    ".size mlr_darwin_execle, .-mlr_darwin_execle\n");
extern "C" int mlr_darwin_execl(const char* path, const char* arg0);
extern "C" int mlr_darwin_execle(const char* path, const char* arg0);
extern "C" void mlr_darwin_makecontext();
// Declared with its arguments: an Intel program's call is made from the type. As "void*()" it got none of them, sem_open
// failed, and every named semaphore of such a program with it: Dying Light never started the thread that streams the large
// levels of its textures, and its file queue ran round and round on a core.
extern "C" void* mlr_darwin_sem_open(const char* name, int oflag, ...);

namespace machlator::darwin {
namespace {

constexpr const char* kTag = "MLR_SYS";

void set_err(int darwin_err) { *darwin_errno_ptr() = darwin_err; }
int fail_host() {
    sync_darwin_errno_from_host();
    return -1;
}

std::string caller_text(const void* caller) {
    char t[32];
    std::snprintf(t, sizeof(t), "%p", caller);
    return t;
}

// A segment (`sect` null) or a section of an image in memory, found through its header.
// The program's image an address is in (darwin_dladdr knows the host's libraries too, which have no Mach-O header).
bool image_of_address(const void* address, Dl_info* image) {
    if (!darwin_dladdr(address, image) || !image->dli_fbase) return false;
    uint32_t magic = 0;
    std::memcpy(&magic, image->dli_fbase, 4);
    return magic == 0xfeedfacfu;
}
// keymgr's pointers: a number names each, and a thread holds one from the get to the set. The same thread may get it again.
struct Keyed {
    std::recursive_mutex mtx;
    void* ptr = nullptr;
    void* lock() {
        mtx.lock();
        return ptr;
    }
};
Keyed& keyed(uint32_t key) {
    static std::mutex s_mtx;
    static auto& s_all = *new std::unordered_map<uint32_t, Keyed*>;
    std::lock_guard lock(s_mtx);
    Keyed*& k = s_all[key];
    if (!k) k = new Keyed;
    return *k;
}
hostent* ip_node_by_name(const char* name, int family, int, int* error) {
    constexpr int kDarwinInet6 = 30;
    const int af = family == kDarwinInet6 ? AF_INET6 : AF_INET;
    hostent* const h = name ? ::gethostbyname2(name, af) : nullptr;
    if (!h) {
        if (error) *error = h_errno ? h_errno : HOST_NOT_FOUND;  // the numbers are the same on both systems
        return nullptr;
    }
    size_t count = 0;
    while (h->h_addr_list[count]) ++count;
    const size_t length = static_cast<size_t>(h->h_length), text = std::strlen(h->h_name) + 1;
    // one block: the structure, the ends of both lists, the addresses, the name
    char* const block = static_cast<char*>(std::calloc(1, sizeof(hostent) + (count + 2) * sizeof(char*) + count * length + text));
    if (!block) return nullptr;
    auto* const out = reinterpret_cast<hostent*>(block);
    auto** const list = reinterpret_cast<char**>(block + sizeof(hostent));
    char* const addresses = reinterpret_cast<char*>(list + count + 2);
    for (size_t i = 0; i < count; ++i) {
        list[i] = addresses + i * length;
        std::memcpy(list[i], h->h_addr_list[i], length);
    }
    out->h_name = static_cast<char*>(std::memcpy(addresses + count * length, h->h_name, text));
    out->h_aliases = list + count + 1;
    out->h_addrtype = family;
    out->h_length = h->h_length;
    out->h_addr_list = list;
    return out;
}
uint8_t* mapped_part(const uint8_t* mh, const char* seg, const char* sect, unsigned long* size) {
    if (size) *size = 0;
    if (!mh || !seg) return nullptr;
    uint32_t magic = 0, ncmds = 0;
    std::memcpy(&magic, mh, 4);
    std::memcpy(&ncmds, mh + 16, 4);
    if (magic != 0xfeedfacfu) return nullptr;
    // The slide: where the header is, less the vmaddr of the segment that maps the file's start (__TEXT). It may come
    // after the segment asked for.
    intptr_t slide = 0;
    bool have_slide = false;
    uint64_t found = 0, found_size = 0;
    bool have_part = false;
    const uint8_t* p = mh + 32;
    for (uint32_t i = 0; i < ncmds; ++i) {
        uint32_t cmd = 0, csize = 0;
        std::memcpy(&cmd, p, 4);
        std::memcpy(&csize, p + 4, 4);
        if (cmd == 0x19) {  // LC_SEGMENT_64: section_64 entries of 80 bytes follow the 72-byte command
            uint64_t vmaddr = 0, vmsize = 0, fileoff = 0, filesize = 0;
            uint32_t nsects = 0;
            std::memcpy(&vmaddr, p + 24, 8);
            std::memcpy(&vmsize, p + 32, 8);
            std::memcpy(&fileoff, p + 40, 8);
            std::memcpy(&filesize, p + 48, 8);
            std::memcpy(&nsects, p + 64, 4);
            if (!have_slide && fileoff == 0 && filesize != 0) {
                slide = reinterpret_cast<intptr_t>(mh) - static_cast<intptr_t>(vmaddr);
                have_slide = true;
            }
            if (!have_part && !sect && std::strncmp(reinterpret_cast<const char*>(p + 8), seg, 16) == 0) {
                found = vmaddr;
                found_size = vmsize;
                have_part = true;
            }
            for (uint32_t s = 0; sect && !have_part && s < nsects; ++s) {
                const uint8_t* sc = p + 72 + 80 * s;
                if (std::strncmp(reinterpret_cast<const char*>(sc), sect, 16) != 0 ||
                    std::strncmp(reinterpret_cast<const char*>(sc + 16), seg, 16) != 0) {
                    continue;
                }
                std::memcpy(&found, sc + 32, 8);
                std::memcpy(&found_size, sc + 40, 8);
                have_part = true;
            }
        }
        if (csize == 0) break;
        p += csize;
    }
    if (!have_slide || !have_part) return nullptr;
    if (size) *size = static_cast<unsigned long>(found_size);
    return reinterpret_cast<uint8_t*>(static_cast<intptr_t>(found) + slide);
}

struct LaunchData {  // launch_data_t, as far as a message to launchd needs it
    int type;
    std::string text;
};

// One line per name for a call that answers with a refusal or a partial result.
void log_once(const char* name, const void* caller, const char* what) {
    static std::mutex s_mtx;
    static std::unordered_set<std::string> s_seen;
    {
        std::lock_guard lock(s_mtx);
        if (s_seen.size() > 4096 || !s_seen.insert(name).second) return;
    }
    MLR_LOGW(kTag, "%s: %s (called from %s; logged once)", name, what, caller_text(caller).c_str());
}
#define SYS_ONCE(name, what) log_once(name, __builtin_return_address(0), what)

int futex_wait(std::atomic<uint32_t>* addr, uint32_t expected, const timespec* timeout = nullptr) {
    return static_cast<int>(syscall(SYS_futex, reinterpret_cast<uint32_t*>(addr), FUTEX_WAIT_PRIVATE, expected,
                                    timeout, nullptr, 0));
}
void futex_wake(std::atomic<uint32_t>* addr, int n) {
    syscall(SYS_futex, reinterpret_cast<uint32_t*>(addr), FUTEX_WAKE_PRIVATE, n, nullptr, nullptr, 0);
}

// Darwin signal numbers <-> Linux (1..6, 8, 9, 11, 13..15, 21, 22, 24..28 are the same).
int darwin_sig_to_host(int sig) {
    switch (sig) {
        case 7: return -1;  // SIGEMT
        case 10: return SIGBUS;
        case 12: return SIGSYS;
        case 16: return SIGURG;
        case 17: return SIGSTOP;
        case 18: return SIGTSTP;
        case 19: return SIGCONT;
        case 20: return SIGCHLD;
        case 23: return SIGIO;
        case 29: return -1;  // SIGINFO
        case 30: return SIGUSR1;
        case 31: return SIGUSR2;
        default: return (sig > 0 && sig < 32) ? sig : -1;
    }
}
int host_sig_to_darwin(int sig) {
    for (int d = 1; d < 32; ++d) {
        if (darwin_sig_to_host(d) == sig) return d;
    }
    return -1;
}
void darwin_sigset_to_host(uint32_t mask, sigset_t* out) {
    sigemptyset(out);
    for (int d = 1; d < 32; ++d) {
        if (!(mask & (1u << (d - 1)))) continue;
        const int h = darwin_sig_to_host(d);
        if (h > 0) sigaddset(out, h);
    }
}
uint32_t host_sigset_to_darwin(const sigset_t* in) {
    uint32_t mask = 0;
    for (int h = 1; h < 32; ++h) {
        if (sigismember(in, h) != 1) continue;
        const int d = host_sig_to_darwin(h);
        if (d > 0) mask |= 1u << (d - 1);
    }
    return mask;
}

// Darwin struct timeval: tv_sec (8 bytes), tv_usec (int32) + 4 bytes of padding the caller may leave unset.
struct DarwinTimeval {
    int64_t tv_sec;
    int32_t tv_usec;
    int32_t pad;
};
static_assert(sizeof(DarwinTimeval) == 16);
timeval tv_from_darwin(const DarwinTimeval& d) { return timeval{static_cast<time_t>(d.tv_sec), static_cast<suseconds_t>(d.tv_usec)}; }
DarwinTimeval tv_to_darwin(const timeval& h) { return DarwinTimeval{h.tv_sec, static_cast<int32_t>(h.tv_usec), 0}; }

}  // namespace

// =====================================================================================================================
// ucontext
// =====================================================================================================================
namespace {
constexpr size_t kUcMcsize = 40, kUcMcontext = 48, kUcMcontextData = 64, kMcontextSize = 816;
constexpr size_t kUcSigmask = 4, kUcStackSp = 8, kUcStackSize = 16, kUcStackFlags = 24, kUcLink = 32;
template <typename T>
T& at(void* base, size_t off) { return *reinterpret_cast<T*>(static_cast<uint8_t*>(base) + off); }
template <typename T>
const T& at(const void* base, size_t off) { return *reinterpret_cast<const T*>(static_cast<const uint8_t*>(base) + off); }
}  // namespace

}  // namespace machlator::darwin

using namespace machlator::darwin;

// getcontext's C part (libplatform's populate_signal_stack_context): signal mask, stack, link, machine context size.
extern "C" void* mlr_ctx_fill(void* ucp) {
    sigset_t cur;
    pthread_sigmask(SIG_BLOCK, nullptr, &cur);
    stack_t alt{};
    sigaltstack(nullptr, &alt);
    at<int32_t>(ucp, 0) = (alt.ss_flags & SS_ONSTACK) ? 1 : 0;
    at<uint32_t>(ucp, kUcSigmask) = host_sigset_to_darwin(&cur);
    void* stack_lo = nullptr;
    size_t stack_size = 0;
    if (alt.ss_flags & SS_ONSTACK) {
        stack_lo = alt.ss_sp;
        stack_size = alt.ss_size;
    } else {
        pthread_attr_t a;
        if (pthread_getattr_np(pthread_self(), &a) == 0) {
            pthread_attr_getstack(&a, &stack_lo, &stack_size);
            pthread_attr_destroy(&a);
        }
    }
    at<void*>(ucp, kUcStackSp) = stack_lo;
    at<uint64_t>(ucp, kUcStackSize) = stack_size;
    at<int32_t>(ucp, kUcStackFlags) = (alt.ss_flags & SS_ONSTACK) ? 1 : 0;
    at<void*>(ucp, kUcLink) = nullptr;
    at<uint64_t>(ucp, kUcMcsize) = kMcontextSize;
    void* mctx = static_cast<uint8_t*>(ucp) + kUcMcontextData;
    at<void*>(ucp, kUcMcontext) = mctx;
    std::memset(mctx, 0, 16);  // exception state: none
    return mctx;
}

extern "C" int mlr_darwin_setcontext(const void* ucp) {
    if (!ucp || at<uint64_t>(ucp, kUcMcsize) == 0) {
        set_err(kDarwinEINVAL);
        return -1;
    }
    sigset_t mask;
    darwin_sigset_to_host(at<uint32_t>(ucp, kUcSigmask), &mask);
    pthread_sigmask(SIG_SETMASK, &mask, nullptr);
    // As libplatform: the machine context inside the ucontext, whatever uc_mcontext points at.
    mlr_ctx_restore(static_cast<const uint8_t*>(ucp) + kUcMcontextData);
}

extern "C" void mlr_makecontext_args(void* ucp, void (*func)(), int argc, const uint64_t* args) {
    if (!ucp) return;
    void* mctx = static_cast<uint8_t*>(ucp) + kUcMcontextData;
    at<void*>(ucp, kUcMcontext) = mctx;
    auto* ss_sp = at<uint8_t*>(ucp, kUcStackSp);
    const uint64_t ss_size = at<uint64_t>(ucp, kUcStackSize);
    if (!ss_sp || argc < 0 || argc > 262144 /* NCARGS */) {
        at<uint64_t>(ucp, kUcMcsize) = 0;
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
    at<uint64_t>(mctx, 168) = reinterpret_cast<uint64_t>(ucp);   // x19
    at<uint64_t>(mctx, 176) = reinterpret_cast<uint64_t>(func);  // x20
    at<uint64_t>(ucp, kUcMcsize) = kMcontextSize;
}

extern "C" void mlr_makecontext_stk(void* ucp, void (*func)(), int argc, const uint64_t* stack_args) {
    mlr_makecontext_args(ucp, func, argc, stack_args);
}

extern "C" void mlr_ctx_done(void* ucp) {
    void* link = at<void*>(ucp, kUcLink);
    if (!link) {
        MLR_LOGW(kTag, "makecontext function returned with no uc_link: the process exits with status 0, as on macOS");
        machlator::flush_log();
        ::_exit(0);
    }
    at<uint64_t>(ucp, kUcMcsize) = 0;
    mlr_darwin_setcontext(link);
    __builtin_trap();
}

namespace machlator::darwin {
namespace {

// =====================================================================================================================
// Named semaphores (renderer.dylib): sem_open / sem_close / sem_unlink / sem_post / sem_wait / sem_trywait
// =====================================================================================================================
// Darwin has only named POSIX semaphores. Each name is one counter in this process (no other process can open it
// here); the counter is a futex word. sem_t* is the object's address. Darwin limits: SEM_VALUE_MAX 32767, a name of at
// most PSEMNAMLEN 31 characters.
struct NamedSem {
    std::atomic<uint32_t> value{0};
    std::atomic<uint32_t> waiters{0};
    int opens = 0;
    bool unlinked = false;
    std::string name;
};
std::mutex g_sem_mtx;
std::unordered_map<std::string, NamedSem*> g_sems;
std::unordered_set<NamedSem*> g_sem_live;

NamedSem* sem_checked(void* s) {
    std::lock_guard lock(g_sem_mtx);
    auto* n = static_cast<NamedSem*>(s);
    return g_sem_live.count(n) ? n : nullptr;
}

int sem_post_impl(void* s) {
    NamedSem* n = sem_checked(s);
    if (!n) {
        set_err(kDarwinEINVAL);
        return -1;
    }
    // Both seq_cst: with less the load may pass the count, a waiter that counted itself in between then finds 0 and sleeps,
    // and nobody wakes it.
    n->value.fetch_add(1, std::memory_order_seq_cst);
    if (n->waiters.load(std::memory_order_seq_cst)) futex_wake(&n->value, 1);
    return 0;
}
bool sem_try_take(NamedSem* n) {
    uint32_t v = n->value.load(std::memory_order_relaxed);
    while (v > 0) {
        if (n->value.compare_exchange_weak(v, v - 1, std::memory_order_acquire)) return true;
    }
    return false;
}
int sem_wait_impl(void* s) {
    NamedSem* n = sem_checked(s);
    if (!n) {
        set_err(kDarwinEINVAL);
        return -1;
    }
    while (!sem_try_take(n)) {
        n->waiters.fetch_add(1, std::memory_order_seq_cst);
        if (n->value.load(std::memory_order_seq_cst) == 0) futex_wait(&n->value, 0);
        n->waiters.fetch_sub(1, std::memory_order_acq_rel);
    }
    return 0;
}
int sem_trywait_impl(void* s) {
    NamedSem* n = sem_checked(s);
    if (!n) {
        set_err(kDarwinEINVAL);
        return -1;
    }
    if (sem_try_take(n)) return 0;
    set_err(kDarwinEAGAIN);
    return -1;
}
void sem_drop_locked(NamedSem* n) {
    if (n->opens == 0 && n->unlinked) {
        g_sem_live.erase(n);
        delete n;
    }
}
int sem_close_impl(void* s) {
    std::lock_guard lock(g_sem_mtx);
    auto* n = static_cast<NamedSem*>(s);
    if (!g_sem_live.count(n) || n->opens <= 0) {
        set_err(kDarwinEINVAL);
        return -1;
    }
    --n->opens;
    sem_drop_locked(n);
    return 0;
}
int sem_unlink_impl(const char* name) {
    std::lock_guard lock(g_sem_mtx);
    auto it = name ? g_sems.find(name) : g_sems.end();
    if (it == g_sems.end()) {
        set_err(kDarwinENOENT);
        return -1;
    }
    NamedSem* n = it->second;
    g_sems.erase(it);
    n->unlinked = true;
    sem_drop_locked(n);
    return 0;
}
int sem_unsupported(void*) {
    SYS_ONCE("sem_init/sem_destroy/sem_getvalue", "unnamed semaphores do not exist on macOS: -1 (ENOSYS)");
    set_err(kDarwinENOSYS);
    return -1;
}

}  // namespace
}  // namespace machlator::darwin

extern "C" int mlr_darwin_sem_open_impl(const char* name, int oflag, uint64_t mode, uint64_t value, void** out) {
    constexpr int kOCreat = 0x200, kOExcl = 0x800;
    void* const kSemFailed = reinterpret_cast<void*>(intptr_t{-1});  // SEM_FAILED
    *out = kSemFailed;
    (void)mode;
    if (!name) {
        set_err(kDarwinEINVAL);
        return 0;
    }
    if (std::strlen(name) > 31) {
        set_err(kDarwinENAMETOOLONG);
        return 0;
    }
    std::lock_guard lock(g_sem_mtx);
    auto it = g_sems.find(name);
    if (it != g_sems.end()) {
        if ((oflag & kOCreat) && (oflag & kOExcl)) {
            set_err(kDarwinEEXIST);
            return 0;
        }
        ++it->second->opens;
        *out = it->second;
        return 0;
    }
    if (!(oflag & kOCreat)) {
        set_err(kDarwinENOENT);
        return 0;
    }
    if (static_cast<uint32_t>(value) > 32767) {
        set_err(kDarwinEINVAL);
        return 0;
    }
    auto* n = new NamedSem;
    n->value.store(static_cast<uint32_t>(value));
    n->opens = 1;
    n->name = name;
    g_sems[name] = n;
    g_sem_live.insert(n);
    MLR_LOGI(kTag, "sem_open('%s', create, value %u) -> %p", name, static_cast<unsigned>(value), static_cast<void*>(n));
    *out = n;
    return 0;
}

namespace machlator::darwin {
namespace {

// =====================================================================================================================
// Mach threads (libWTF: JavaScriptCore's garbage collector suspends each thread and reads its registers)
// =====================================================================================================================
// A Mach thread port here is the kernel thread id (mach_thread_self, pthread_mach_thread_np). thread_suspend sends the
// thread a real-time signal; its handler stores the registers of the interrupted code and waits on a futex until
// thread_resume. Suspensions nest (a count, as Mach's). The handler only uses async-signal-safe calls (futex, gettid).
constexpr int kKernSuccess = 0, kKernInvalidArgument = 4, kKernFailure = 5;
constexpr int kArmThreadState = 1, kArmThreadState64 = 6, kArmExceptionState64 = 7, kArmNeonState64 = 17;
constexpr uint32_t kThreadState64Count = 68, kNeonState64Count = 130, kExceptionState64Count = 4;

struct ThreadSlot {
    std::atomic<int32_t> tid{0};
    std::atomic<uint32_t> parked{0};      // 1 while the thread waits in the handler
    std::atomic<uint32_t> resume_gen{0};  // bumped by thread_resume
    int suspend_count = 0;                // under g_suspend_mtx
    uint64_t regs[34] = {};               // x0..x28, fp, lr, sp, pc, cpsr
    uint32_t fpsr = 0, fpcr = 0;
    bool have_fp = false;
    __uint128_t v[32] = {};
    // thread_set_state on the parked thread: the handler writes these back into its signal frame before it returns.
    bool regs_dirty = false, fp_dirty = false;
    // thread_abort / thread_abort_safely while suspended: an interrupting signal follows the resume.
    bool abort_pending = false;
    // thread_abort / thread_abort_safely made on the thread, counted: a Mach semaphore wait it is in ends with
    // KERN_ABORTED (thread_abort_counter).
    std::atomic<uint32_t> aborts{0};
    // an Intel program: its registers, in the processor's numbering
    uint64_t intel[16] = {}, rip = 0;
};
constexpr int kMaxSlots = 1024;
ThreadSlot g_slots[kMaxSlots];
std::mutex g_suspend_mtx;
int g_suspend_signal = 0;

ThreadSlot* slot_find(int32_t tid) {
    for (auto& s : g_slots) {
        if (s.tid.load(std::memory_order_acquire) == tid) return &s;
    }
    return nullptr;
}
ThreadSlot* slot_get(int32_t tid) {
    if (ThreadSlot* s = slot_find(tid)) return s;
    for (auto& s : g_slots) {
        int32_t expected = 0;
        if (s.tid.compare_exchange_strong(expected, tid, std::memory_order_acq_rel)) return &s;
    }
    // A table of dead threads' slots: a slot whose thread is gone is taken over.
    for (auto& s : g_slots) {
        const int32_t t = s.tid.load(std::memory_order_acquire);
        if (s.suspend_count == 0 && syscall(SYS_tgkill, getpid(), t, 0) != 0) {
            s.tid.store(tid, std::memory_order_release);
            return &s;
        }
    }
    return nullptr;
}

#if !defined(__aarch64__)
// The PC bench (tests/test_swift): a thread parks, its registers are not read.
void suspend_handler(int sig, siginfo_t* info, void*) {
    if (stop_put_off(sig, info)) return;
    const int saved_errno = errno;
    ThreadSlot* s = slot_find(static_cast<int32_t>(syscall(SYS_gettid)));
    if (s) {
        const uint32_t gen = s->resume_gen.load(std::memory_order_acquire);
        s->regs_dirty = s->fp_dirty = s->have_fp = false;
        s->parked.store(1, std::memory_order_release);
        futex_wake(&s->parked, 8);
        while (s->resume_gen.load(std::memory_order_acquire) == gen) futex_wait(&s->resume_gen, gen);
        s->parked.store(0, std::memory_order_release);
        futex_wake(&s->parked, 8);
    }
    errno = saved_errno;
}
#else
void suspend_handler(int sig, siginfo_t* info, void* uc_raw) {
    if (x86::not_now(sig, info) || stop_put_off(sig, info)) return;
    const int saved_errno = errno;
    ThreadSlot* s = slot_find(static_cast<int32_t>(syscall(SYS_gettid)));
    if (!s) {
        errno = saved_errno;
        return;
    }
    const uint32_t gen = s->resume_gen.load(std::memory_order_acquire);
    auto* uc = static_cast<ucontext_t*>(uc_raw);
    s->regs_dirty = s->fp_dirty = false;
    const mcontext_t& m = uc->uc_mcontext;
    for (int i = 0; i < 31; ++i) s->regs[i] = m.regs[i];  // x0..x28, fp (x29), lr (x30)
    s->regs[31] = m.sp;
    s->regs[32] = m.pc;
    s->regs[33] = m.pstate;
    if (x86::active()) {
        if (!x86::program_state(uc, &s->rip, s->intel)) {
            std::memset(s->intel, 0, sizeof s->intel);
            s->rip = 0;
        }
    }
    s->have_fp = false;
    // The FP/SIMD record in the signal frame (struct fpsimd_context, magic 0x46508001).
    const auto* rec = reinterpret_cast<const uint8_t*>(m.__reserved);
    for (size_t off = 0; off + 8 <= sizeof(m.__reserved);) {
        uint32_t magic, size;
        std::memcpy(&magic, rec + off, 4);
        std::memcpy(&size, rec + off + 4, 4);
        if (magic == 0 || size == 0) break;
        if (magic == 0x46508001 && size >= 16 + 512) {
            std::memcpy(&s->fpsr, rec + off + 8, 4);
            std::memcpy(&s->fpcr, rec + off + 12, 4);
            std::memcpy(s->v, rec + off + 16, 512);
            s->have_fp = true;
            break;
        }
        off += size;
    }
    s->parked.store(1, std::memory_order_release);
    futex_wake(&s->parked, 8);
    while (s->resume_gen.load(std::memory_order_acquire) == gen) futex_wait(&s->resume_gen, gen);
    if (s->regs_dirty) {
        // thread_set_state: x0..x28, fp, lr, sp, pc; of CPSR only the condition flags.
        auto& wm = uc->uc_mcontext;
        for (int i = 0; i < 31; ++i) wm.regs[i] = s->regs[i];
        wm.sp = s->regs[31];
        wm.pc = s->regs[32];
        wm.pstate = (wm.pstate & ~0xf0000000ull) | (s->regs[33] & 0xf0000000ull);
        s->regs_dirty = false;
    }
    if (s->fp_dirty) {
        auto* wrec = reinterpret_cast<uint8_t*>(uc->uc_mcontext.__reserved);
        for (size_t off = 0; off + 8 <= sizeof(uc->uc_mcontext.__reserved);) {
            uint32_t magic, size;
            std::memcpy(&magic, wrec + off, 4);
            std::memcpy(&size, wrec + off + 4, 4);
            if (magic == 0 || size == 0) break;
            if (magic == 0x46508001 && size >= 16 + 512) {
                std::memcpy(wrec + off + 8, &s->fpsr, 4);
                std::memcpy(wrec + off + 12, &s->fpcr, 4);
                std::memcpy(wrec + off + 16, s->v, 512);
                break;
            }
            off += size;
        }
        s->fp_dirty = false;
    }
    s->parked.store(0, std::memory_order_release);
    futex_wake(&s->parked, 8);
    errno = saved_errno;
}
#endif

void install_suspend_handler() {
    static std::once_flag s_once;
    std::call_once(s_once, [] {
        g_suspend_signal = SIGRTMIN + 9;
        struct sigaction sa {};
        sa.sa_sigaction = &suspend_handler;
        sa.sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK;
        sigemptyset(&sa.sa_mask);
        if (sigaction(g_suspend_signal, &sa, nullptr) != 0) {
            MLR_LOGE(kTag, "Mach thread suspension: sigaction(%d) failed: %s", g_suspend_signal, std::strerror(errno));
            g_suspend_signal = 0;
        } else {
            MLR_LOGI(kTag, "Mach thread suspension: signal %d parks a suspended thread", g_suspend_signal);
        }
    });
}

// thread_abort / thread_abort_safely: Mach makes a thread blocked in a system call return from it (interrupted). Here
// a real-time signal whose handler does nothing and is installed WITHOUT SA_RESTART: a blocking call the thread is in
// returns EINTR (Darwin's number is the same, 4), as Mono's mono_threads_suspend_abort_syscall expects; a thread that
// is not in a system call just runs the empty handler.
int g_abort_signal = 0;
std::atomic<bool> g_aborts_made{false};
void abort_handler(int, siginfo_t*, void*) {}
void install_abort_handler() {
    static std::once_flag s_once;
    std::call_once(s_once, [] {
        g_abort_signal = SIGRTMIN + 10;
        struct sigaction sa {};
        sa.sa_sigaction = &abort_handler;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;  // no SA_RESTART: that is the point
        sigemptyset(&sa.sa_mask);
        if (sigaction(g_abort_signal, &sa, nullptr) != 0) {
            MLR_LOGE(kTag, "thread_abort: sigaction(%d) failed: %s", g_abort_signal, std::strerror(errno));
            g_abort_signal = 0;
        } else {
            MLR_LOGI(kTag, "thread_abort: signal %d interrupts a blocking system call (EINTR)", g_abort_signal);
        }
    });
}
void send_abort_signal(int32_t tid) {
    install_abort_handler();
    if (g_abort_signal) syscall(SYS_tgkill, getpid(), tid, g_abort_signal);
}

bool wait_parked(ThreadSlot* s, uint32_t want, int timeout_ms) {
    for (int waited = 0; s->parked.load(std::memory_order_acquire) != want;) {
        timespec ts{0, 10 * 1000 * 1000};
        futex_wait(&s->parked, want ? 0u : 1u, &ts);
        if ((waited += 10) >= timeout_ms) return s->parked.load(std::memory_order_acquire) == want;
    }
    return true;
}

}  // namespace

int mach_thread_suspend(uint32_t port) {
    install_suspend_handler();
    const auto tid = static_cast<int32_t>(port);
    if (!g_suspend_signal || tid <= 0) return kKernInvalidArgument;
    std::unique_lock lock(g_suspend_mtx);
    ThreadSlot* s = slot_get(tid);
    if (!s) return kKernFailure;
    if (s->suspend_count++ > 0) return kKernSuccess;
    if (tid == static_cast<int32_t>(gettid())) {
        // A thread suspending itself sleeps until another thread resumes it.
        lock.unlock();
        syscall(SYS_tgkill, getpid(), tid, g_suspend_signal);
        return kKernSuccess;
    }
    if (syscall(SYS_tgkill, getpid(), tid, g_suspend_signal) != 0) {
        --s->suspend_count;
        return kKernInvalidArgument;  // the thread is gone
    }
    if (!wait_parked(s, 1, 5000)) {
        MLR_LOGW(kTag, "thread_suspend(%d): the thread did not stop within 5 s (signal %d blocked?)", tid,
                 g_suspend_signal);
        // It will park when the signal arrives; the count stays, so thread_resume releases it then.
    }
    return kKernSuccess;
}

int mach_thread_resume(uint32_t port) {
    const auto tid = static_cast<int32_t>(port);
    std::unique_lock lock(g_suspend_mtx);
    ThreadSlot* s = slot_find(tid);
    if (!s || s->suspend_count <= 0) return kKernFailure;
    if (--s->suspend_count > 0) return kKernSuccess;
    const bool abort_after = s->abort_pending;
    s->abort_pending = false;
    s->resume_gen.fetch_add(1, std::memory_order_acq_rel);
    futex_wake(&s->resume_gen, 8);
    wait_parked(s, 0, 2000);
    if (abort_after) send_abort_signal(tid);
    return kKernSuccess;
}

// --- pthread_create_suspended_np ------------------------------------------------------------------------------------
// Darwin creates the thread with its Mach thread suspended: nothing of the start routine runs until the creator calls
// thread_resume(pthread_mach_thread_np(t)) (usually after thread_policy_set). Here the thread is created, and before
// the game's routine it waits on its slot's resume counter, its suspension count set to 1 by the creator before the
// creator gets the handle back, so a thread_resume made at once is never lost. Until 0.4.62 the name was unresolved
// (a stub that returned 0 and created nothing): Assassin's Creed Shadows creates its main 'G4' threads so, found no
// thread and stopped itself ("Failed to create G4 thread", SIGSEGV at 0xdead00000004, 2026-12-18).
namespace {
struct SuspendedStart {
    void* (*fn)(void*);
    void* arg;
    std::atomic<uint32_t> ready{0};  // 1: slot and gen are set (or the thread is not held: slot stays null)
    ThreadSlot* slot = nullptr;
    uint32_t gen = 0;
};

void* suspended_start(void* p) {
    auto* st = static_cast<SuspendedStart*>(p);
    while (st->ready.load(std::memory_order_acquire) == 0) futex_wait(&st->ready, 0);
    void* (*const fn)(void*) = st->fn;
    void* const arg = st->arg;
    ThreadSlot* const slot = st->slot;
    const uint32_t gen = st->gen;
    delete st;
    if (slot) {
        while (slot->resume_gen.load(std::memory_order_acquire) == gen) futex_wait(&slot->resume_gen, gen);
    }
    return fn(arg);
}

int pthread_create_suspended(pthread_t* thread, const DarwinPthreadAttr* attr, void* (*fn)(void*), void* arg) {
    auto* st = new SuspendedStart{fn, arg};
    pthread_t t = 0;
    const int rc = darwin_pthread_create(&t, attr, &suspended_start, st);
    if (rc != 0) {
        delete st;
        return rc;
    }
    const pthread_t host = guest_to_host(t);
    const auto tid = host ? static_cast<int32_t>(pthread_gettid_np(host)) : 0;
    {
        std::lock_guard lock(g_suspend_mtx);
        if (ThreadSlot* s = tid > 0 ? slot_get(tid) : nullptr) {
            s->suspend_count = 1;
            st->slot = s;
            st->gen = s->resume_gen.load(std::memory_order_acquire);
        }
    }
    const bool held = st->slot != nullptr;
    st->ready.store(1, std::memory_order_release);  // st belongs to the new thread from here on
    futex_wake(&st->ready, 1);
    static std::atomic<uint32_t> s_logged{0};
    if (s_logged.fetch_add(1, std::memory_order_relaxed) < 16) {
        MLR_LOGI(kTag, "pthread_create_suspended_np(start=%p) from %s -> thread %d, %s", reinterpret_cast<void*>(fn),
                 caller_text(__builtin_return_address(0)).c_str(), static_cast<int>(tid),
                 held ? "waits for thread_resume" : "NOT held (no slot for it): runs at once");
    }
    if (thread) *thread = t;
    return 0;
}

// --- os_unfair_recursive_lock: {os_unfair_lock ourl_lock; uint32_t ourl_count;} -------------------------------------
// The lock word holds the owner's thread id (its Mach port here), bit 31 set when a thread may sleep on it; ourl_count
// counts the owner's extra acquisitions. Unresolved until 0.4.62 (stubs: trylock said "busy", lock and unlock did
// nothing), first called by Assassin's Creed Shadows' static initializers.
struct RecursiveLock {
    std::atomic<uint32_t> word;
    uint32_t count;
};
constexpr uint32_t kRlWaiters = 0x80000000u;

bool rl_try(RecursiveLock* l, uint32_t me) {
    uint32_t cur = l->word.load(std::memory_order_relaxed);
    if ((cur & ~kRlWaiters) == me) {
        ++l->count;
        return true;
    }
    uint32_t expected = 0;
    return l->word.compare_exchange_strong(expected, me, std::memory_order_acquire, std::memory_order_relaxed);
}

void rl_lock(RecursiveLock* l) {
    if (!l) return;
    const auto me = static_cast<uint32_t>(gettid());
    if (rl_try(l, me)) return;
    for (;;) {
        uint32_t cur = l->word.load(std::memory_order_relaxed);
        if (cur == 0) {
            // Taken after a wait: others may still sleep on it, so the waiters bit goes with it.
            if (l->word.compare_exchange_weak(cur, me | kRlWaiters, std::memory_order_acquire, std::memory_order_relaxed)) return;
            continue;
        }
        if (!(cur & kRlWaiters) &&
            !l->word.compare_exchange_weak(cur, cur | kRlWaiters, std::memory_order_relaxed, std::memory_order_relaxed)) {
            continue;
        }
        futex_wait(&l->word, cur | kRlWaiters);
    }
}

void rl_unlock(RecursiveLock* l) {
    if (!l) return;
    const auto me = static_cast<uint32_t>(gettid());
    const uint32_t cur = l->word.load(std::memory_order_relaxed);
    if ((cur & ~kRlWaiters) != me) {
        static std::atomic<uint32_t> s_logged{0};
        if (s_logged.fetch_add(1, std::memory_order_relaxed) < 4) {
            MLR_LOGW(kTag, "os_unfair_recursive_lock_unlock(%p) by thread %u, held by %u: ignored (macOS would stop the "
                     "program)", static_cast<void*>(l), me, cur & ~kRlWaiters);
        }
        return;
    }
    if (l->count > 0) {
        --l->count;
        return;
    }
    if (l->word.exchange(0, std::memory_order_release) & kRlWaiters) futex_wake(&l->word, 1);
}
static_assert(sizeof(RecursiveLock) == 8, "os_unfair_recursive_lock is 8 bytes");
}  // namespace

namespace {
// x86_THREAD_STATE64 (4), x86_THREAD_STATE (7: {flavor, count} in front), x86_FLOAT_STATE64 (5), x86_EXCEPTION_STATE64 (6)
constexpr int kX86ThreadState64 = 4, kX86FloatState64 = 5, kX86ExceptionState64 = 6, kX86ThreadState = 7;
constexpr uint32_t kX86State64Count = 42, kX86Float64Count = 131, kX86Exception64Count = 4;
bool intel_flavor(int flavor) { return flavor >= kX86ThreadState64 && flavor <= kX86ThreadState; }
int fill_intel_state(const ThreadSlot& s, int flavor, uint32_t* state, uint32_t* count) {
    const uint32_t need = flavor == kX86ThreadState64 ? kX86State64Count : flavor == kX86ThreadState ? kX86State64Count + 2
                          : flavor == kX86FloatState64 ? kX86Float64Count : kX86Exception64Count;
    if (*count < need) return kKernInvalidArgument;
    std::memset(state, 0, need * 4);
    *count = need;
    if (flavor == kX86FloatState64 || flavor == kX86ExceptionState64) return kKernSuccess;
    if (flavor == kX86ThreadState) {
        state[0] = kX86ThreadState64;
        state[1] = kX86State64Count;
        state += 2;
    }
    uint64_t out[21] = {};  // rax, rbx, rcx, rdx, rdi, rsi, rbp, rsp, r8 .. r15, rip, rflags, cs, fs, gs
    static constexpr int kOrder[16] = {0, 3, 1, 2, 7, 6, 5, 4, 8, 9, 10, 11, 12, 13, 14, 15};
    for (int i = 0; i < 16; ++i) out[i] = s.intel[kOrder[i]];
    out[16] = s.rip;
    out[17] = 0x202;
    out[18] = 0x2b;
    std::memcpy(state, out, sizeof out);
    return kKernSuccess;
}
int fill_state(const ThreadSlot& s, int flavor, uint32_t* state, uint32_t* count) {
    if (x86::active()) return fill_intel_state(s, flavor, state, count);
    if (flavor == kArmThreadState64 || flavor == kArmThreadState) {
        uint32_t* out = state;
        if (flavor == kArmThreadState) {  // arm_unified_thread_state: {flavor, count} then the 64-bit state
            if (*count < kThreadState64Count + 2) return kKernInvalidArgument;
            out[0] = kArmThreadState64;
            out[1] = kThreadState64Count;
            out += 2;
        } else if (*count < kThreadState64Count) {
            return kKernInvalidArgument;
        }
        std::memcpy(out, s.regs, 33 * 8);                    // x0..x28, fp, lr, sp, pc
        out[66] = static_cast<uint32_t>(s.regs[33]);           // cpsr
        out[67] = 0;                                           // flags / padding
        *count = flavor == kArmThreadState ? kThreadState64Count + 2 : kThreadState64Count;
        return kKernSuccess;
    }
    if (flavor == kArmNeonState64) {
        if (*count < kNeonState64Count) return kKernInvalidArgument;
        std::memcpy(state, s.v, 512);
        state[128] = s.fpsr;
        state[129] = s.fpcr;
        *count = kNeonState64Count;
        return kKernSuccess;
    }
    if (flavor == kArmExceptionState64) {  // far, esr, exception: no exception is being handled
        if (*count < kExceptionState64Count) return kKernInvalidArgument;
        std::memset(state, 0, 16);
        *count = kExceptionState64Count;
        return kKernSuccess;
    }
    return kKernInvalidArgument;
}
}  // namespace

int mach_thread_get_state(uint32_t port, int flavor, uint32_t* state, uint32_t* count) {
    if (!state || !count) return kKernInvalidArgument;
    const auto tid = static_cast<int32_t>(port);
    if (x86::active() ? !intel_flavor(flavor)
                      : flavor != kArmThreadState64 && flavor != kArmThreadState && flavor != kArmNeonState64 &&
                            flavor != kArmExceptionState64) {
        MLR_LOGW(kTag, "thread_get_state(flavor %d) from %s: not a flavor of this processor (KERN_INVALID_ARGUMENT)", flavor,
                 caller_text(__builtin_return_address(0)).c_str());
        return kKernInvalidArgument;
    }
    if (tid == static_cast<int32_t>(gettid())) {
        // The calling thread's own state: what it is at this call (macOS gives the state at the kernel entry).
        ThreadSlot me;
        if (x86::active()) {
            x86::program_state(nullptr, &me.rip, me.intel);
            return fill_state(me, flavor, state, count);
        }
#if defined(__aarch64__)
        __asm__ volatile(
            "stp x19, x20, [%0, #152]\n"
            "stp x21, x22, [%0, #168]\n"
            "stp x23, x24, [%0, #184]\n"
            "stp x25, x26, [%0, #200]\n"
            "stp x27, x28, [%0, #216]\n"
            "stp x29, x30, [%0, #232]\n"
            "mov x9, sp\n"
            "str x9, [%0, #248]\n"
            "adr x9, .\n"
            "str x9, [%0, #256]\n"
            :
            : "r"(me.regs)
            : "x9", "memory");
#endif
        return fill_state(me, flavor, state, count);
    }
    std::unique_lock lock(g_suspend_mtx);
    ThreadSlot* s = slot_find(tid);
    const bool suspended = s && s->suspend_count > 0 && s->parked.load(std::memory_order_acquire) == 1;
    if (suspended) return fill_state(*s, flavor, state, count);
    lock.unlock();
    // A running thread: stopped for the read, as the kernel reads the saved state of a thread that is not running.
    if (mach_thread_suspend(port) != kKernSuccess) return kKernInvalidArgument;
    int rc;
    {
        std::lock_guard l2(g_suspend_mtx);
        ThreadSlot* t = slot_find(tid);
        rc = t ? fill_state(*t, flavor, state, count) : kKernFailure;
    }
    mach_thread_resume(port);
    return rc;
}

// thread_set_state(thread, flavor, state, count): ARM_THREAD_STATE64 (6), ARM_UNIFIED_THREAD_STATE (1, a {flavor 6,
// count} header then the 64-bit state) and ARM_NEON_STATE64 (17). Mono's suspend machinery on macOS
// (mono_threads_suspend_begin_async_resume) reads a suspended thread with thread_get_state, points its PC at a
// callback and writes it back before thread_resume. A parked thread takes the new state when it resumes; a running one
// is stopped for the write and resumed, as Mach does it.
int mach_thread_set_state(uint32_t port, int flavor, const uint32_t* state, uint32_t count) {
    if (!state) return kKernInvalidArgument;
    const auto tid = static_cast<int32_t>(port);
    if (x86::active() || (flavor != kArmThreadState64 && flavor != kArmThreadState && flavor != kArmNeonState64)) {
        MLR_LOGW(kTag, "thread_set_state(flavor %d, count %u) from %s: not supported (KERN_INVALID_ARGUMENT)", flavor,
                 count, caller_text(__builtin_return_address(0)).c_str());
        return kKernInvalidArgument;
    }
    const uint32_t* in = state;
    if (flavor == kArmThreadState) {
        if (count < kThreadState64Count + 2 || state[0] != static_cast<uint32_t>(kArmThreadState64)) {
            return kKernInvalidArgument;
        }
        in += 2;
    } else if (flavor == kArmThreadState64 && count < kThreadState64Count) {
        return kKernInvalidArgument;
    } else if (flavor == kArmNeonState64 && count < kNeonState64Count) {
        return kKernInvalidArgument;
    }
    if (tid == static_cast<int32_t>(gettid())) {
        MLR_LOGW(kTag, "thread_set_state(flavor %d) on the calling thread from %s: not supported (KERN_FAILURE)", flavor,
                 caller_text(__builtin_return_address(0)).c_str());
        return kKernFailure;
    }
    auto apply = [&](ThreadSlot& s) {
        if (flavor == kArmNeonState64) {
            std::memcpy(s.v, in, 512);
            s.fpsr = in[128];
            s.fpcr = in[129];
            s.fp_dirty = s.have_fp;
        } else {
            std::memcpy(s.regs, in, 33 * 8);  // x0..x28, fp, lr, sp, pc
            s.regs[33] = in[66];               // cpsr
            s.regs_dirty = true;
        }
    };
    static std::atomic<uint32_t> s_logged{0};
    if (s_logged.fetch_add(1, std::memory_order_relaxed) < 4) {
        MLR_LOGI(kTag, "thread_set_state(thread %d, flavor %d) from %s (first 4 logged)", tid, flavor,
                 caller_text(__builtin_return_address(0)).c_str());
    }
    {
        std::lock_guard lock(g_suspend_mtx);
        ThreadSlot* s = slot_find(tid);
        if (s && s->suspend_count > 0 && s->parked.load(std::memory_order_acquire) == 1) {
            apply(*s);
            return kKernSuccess;
        }
    }
    if (mach_thread_suspend(port) != kKernSuccess) return kKernInvalidArgument;
    int rc = kKernFailure;
    {
        std::lock_guard lock(g_suspend_mtx);
        ThreadSlot* s = slot_find(tid);
        if (s && s->parked.load(std::memory_order_acquire) == 1) {
            apply(*s);
            rc = kKernSuccess;
        }
    }
    mach_thread_resume(port);
    return rc;
}

// thread_abort / thread_abort_safely: a suspended thread is interrupted when it is resumed (Mono suspends, aborts,
// resumes); a running one at once. A Mach semaphore wait the thread is in returns KERN_ABORTED, as on Darwin: Mono's
// shutdown wakes its thread pool workers out of semaphore_timedwait so (mono_threads_suspend_abort_syscall), and the
// workers then see the abort and end. Until 0.4.59 the waits took the interruption for any signal and slept on, and
// Mono's main thread waited for them for good (Nine Sols' Exit, issue 39).
int mach_thread_abort(uint32_t port, bool safely) {
    const auto tid = static_cast<int32_t>(port);
    if (tid <= 0) return kKernInvalidArgument;
    static std::atomic<uint32_t> s_logged{0};
    if (s_logged.fetch_add(1, std::memory_order_relaxed) < 4) {
        MLR_LOGI(kTag, "thread_abort%s(thread %d) from %s (first 4 logged)", safely ? "_safely" : "", tid,
                 caller_text(__builtin_return_address(0)).c_str());
    }
    if (tid == static_cast<int32_t>(gettid())) return kKernSuccess;  // not in a system call right now
    {
        std::lock_guard lock(g_suspend_mtx);
        ThreadSlot* s = slot_get(tid);
        if (s) {
            // Before the signal: the interrupted wait finds the count changed.
            g_aborts_made.store(true, std::memory_order_seq_cst);
            s->aborts.fetch_add(1, std::memory_order_seq_cst);
        }
        if (s && s->suspend_count > 0) {
            s->abort_pending = true;
            return kKernSuccess;
        }
    }
    install_abort_handler();
    if (!g_abort_signal) return kKernFailure;
    return syscall(SYS_tgkill, getpid(), tid, g_abort_signal) == 0 ? kKernSuccess : kKernInvalidArgument;
}

const std::atomic<uint32_t>* thread_abort_counter() noexcept {
    thread_local ThreadSlot* t_slot = nullptr;  // the thread's own: a slot changes hands only when its thread is gone
    const auto me = static_cast<int32_t>(gettid());
    ThreadSlot* s = t_slot;
    if (!s || s->tid.load(std::memory_order_acquire) != me) {
        std::lock_guard lock(g_suspend_mtx);
        s = t_slot = slot_get(me);
    }
    return s ? &s->aborts : nullptr;
}

bool thread_aborts_made() noexcept { return g_aborts_made.load(std::memory_order_seq_cst); }

namespace {

// thread_info(thread, flavor, info, *count): THREAD_BASIC_INFO 3, THREAD_IDENTIFIER_INFO 4, THREAD_EXTENDED_INFO 5,
// from /proc/self/task/<tid>/stat (state, utime, stime in clock ticks, priority, nice).
struct ProcTaskStat {
    char state = 'R';
    uint64_t utime_ticks = 0, stime_ticks = 0;
    long nice = 0;
    char comm[64] = {};
};
bool read_task_stat(int32_t tid, ProcTaskStat& out) {
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/self/task/%d/stat", tid);
    FILE* f = std::fopen(path, "re");
    if (!f) return false;
    char buf[1024];
    const size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
    std::fclose(f);
    buf[n] = 0;
    char* open = std::strchr(buf, '(');
    char* close = std::strrchr(buf, ')');
    if (!open || !close) return false;
    std::snprintf(out.comm, sizeof(out.comm), "%.*s", static_cast<int>(close - open - 1), open + 1);
    // after ")": state ppid pgrp session tty tpgid flags minflt cminflt majflt cmajflt utime stime cutime cstime
    // priority nice
    unsigned long long ut = 0, st = 0;
    long prio = 0, nice = 0;
    char state = 'R';
    if (std::sscanf(close + 2, "%c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu %*d %*d %ld %ld", &state, &ut, &st,
                    &prio, &nice) < 3) {
        return false;
    }
    out.state = state;
    out.utime_ticks = ut;
    out.stime_ticks = st;
    out.nice = nice;
    return true;
}

int mach_thread_info(uint32_t port, int flavor, int32_t* info, uint32_t* count) {
    if (!info || !count) return kKernInvalidArgument;
    const auto tid = static_cast<int32_t>(port);
    ProcTaskStat ps;
    if (!read_task_stat(tid, ps)) return kKernInvalidArgument;  // no such thread
    const long hz = sysconf(_SC_CLK_TCK) > 0 ? sysconf(_SC_CLK_TCK) : 100;
    const uint64_t user_us = ps.utime_ticks * 1000000ULL / static_cast<uint64_t>(hz);
    const uint64_t sys_us = ps.stime_ticks * 1000000ULL / static_cast<uint64_t>(hz);
    // TH_STATE_RUNNING 1, STOPPED 2, WAITING 3, UNINTERRUPTIBLE 4, HALTED 5
    const int run_state = ps.state == 'R' ? 1 : ps.state == 'S' ? 3 : ps.state == 'D' ? 4 : ps.state == 'T' ? 2 : 5;
    int suspend_count = 0;
    {
        std::lock_guard lock(g_suspend_mtx);
        if (ThreadSlot* s = slot_find(tid)) suspend_count = s->suspend_count;
    }
    const int priority = std::clamp(31 - static_cast<int>(ps.nice), 0, 63);
    if (flavor == 3) {  // THREAD_BASIC_INFO
        if (*count < 10) return kKernInvalidArgument;
        int32_t b[10] = {static_cast<int32_t>(user_us / 1000000), static_cast<int32_t>(user_us % 1000000),
                         static_cast<int32_t>(sys_us / 1000000), static_cast<int32_t>(sys_us % 1000000),
                         0 /* cpu_usage */, 1 /* POLICY_TIMESHARE */, run_state, 0 /* flags */, suspend_count, 0};
        std::memcpy(info, b, sizeof(b));
        *count = 10;
        return kKernSuccess;
    }
    if (flavor == 4) {  // THREAD_IDENTIFIER_INFO: thread_id, thread_handle, dispatch_qaddr
        if (*count < 6) return kKernInvalidArgument;
        const uint64_t v[3] = {static_cast<uint64_t>(tid), static_cast<uint64_t>(tid), 0};
        std::memcpy(info, v, sizeof(v));
        *count = 6;
        return kKernSuccess;
    }
    if (flavor == 5) {  // THREAD_EXTENDED_INFO
        if (*count < 28) return kKernInvalidArgument;
        struct {
            uint64_t user_ns, system_ns;
            int32_t cpu_usage, policy, run_state, flags, sleep_time, curpri, priority, maxpriority;
            char name[64];
        } e{};
        static_assert(sizeof(e) == 112);
        e.user_ns = user_us * 1000;
        e.system_ns = sys_us * 1000;
        e.policy = 1;
        e.run_state = run_state;
        e.curpri = e.priority = priority;
        e.maxpriority = 63;
        std::snprintf(e.name, sizeof(e.name), "%s", ps.comm);
        std::memcpy(info, &e, sizeof(e));
        *count = 28;
        return kKernSuccess;
    }
    MLR_LOGW(kTag, "thread_info(flavor %d) from %s: not answered (KERN_INVALID_ARGUMENT)", flavor,
             caller_text(__builtin_return_address(0)).c_str());
    return kKernInvalidArgument;
}

// --- pthread *_np -----------------------------------------------------------------------------------------------------
pthread_t g_game_main = 0;
}  // namespace
bool on_game_main_thread() { return pthread_equal(pthread_self(), g_game_main) != 0; }
namespace {
std::mutex g_port_mtx;
std::unordered_map<uint32_t, pthread_t> g_pthread_by_port;

// `t` may be the game's handle (guest_pthread.hpp); the map holds host pthread_t values. The name is noted in the handle:
// allocators and lock libraries ask for the calling thread's at every lock, and each time took g_port_mtx.
uint32_t port_of(pthread_t asked) {
    if (!asked) asked = pthread_self();
    if (const uint32_t known = guest_port(asked)) return known;
    pthread_t t = asked;
    t = guest_to_host(t);
    if (!t) return 0;  // MACH_PORT_NULL: the thread is gone
    const pid_t tid = pthread_equal(t, pthread_self()) ? gettid() : pthread_gettid_np(t);
    {
        std::lock_guard lock(g_port_mtx);
        g_pthread_by_port[static_cast<uint32_t>(tid)] = t;
    }
    if (tid > 0) guest_set_port(asked, static_cast<uint32_t>(tid));  // after the map has it
    return static_cast<uint32_t>(tid);
}

struct StackOverride {
    pthread_t thread;
    uint8_t* lo;
    size_t size;
};
std::mutex g_stack_override_mtx;
std::vector<StackOverride> g_stack_overrides;

bool thread_stack(pthread_t t, uint8_t** lo, size_t* size) {
    {
        std::lock_guard lock(g_stack_override_mtx);
        for (const StackOverride& o : g_stack_overrides) {
            if (pthread_equal(o.thread, t)) {
                *lo = o.lo;
                *size = o.size;
                return true;
            }
        }
    }
    pthread_attr_t a;
    if (pthread_getattr_np(t, &a) != 0) return false;
    void* base = nullptr;
    size_t sz = 0;
    pthread_attr_getstack(&a, &base, &sz);
    pthread_attr_destroy(&a);
    *lo = static_cast<uint8_t*>(base);
    *size = sz;
    return base != nullptr;
}

// --- mach_vm_remap ------------------------------------------------------------------------------------------------------
struct MapInfo {
    uintptr_t lo = 0, hi = 0;
    int prot = 0;
    bool shared = false;
};
bool find_mapping(uintptr_t addr, MapInfo& out) {
    FILE* f = std::fopen("/proc/self/maps", "re");
    if (!f) return false;
    char line[512];
    bool found = false;
    while (std::fgets(line, sizeof(line), f)) {
        unsigned long lo = 0, hi = 0;
        char perms[8] = {};
        if (std::sscanf(line, "%lx-%lx %7s", &lo, &hi, perms) != 3) continue;
        if (addr >= lo && addr < hi) {
            out.lo = lo;
            out.hi = hi;
            out.prot = (perms[0] == 'r' ? PROT_READ : 0) | (perms[1] == 'w' ? PROT_WRITE : 0) |
                       (perms[2] == 'x' ? PROT_EXEC : 0);
            out.shared = perms[3] == 's';
            found = true;
            break;
        }
    }
    std::fclose(f);
    return found;
}

// [addr, addr + len) is private memory that can be read and not written, all of one protection: a copy of it cannot be told from
// a second mapping, as long as it stays so.
bool only_read(uintptr_t addr, size_t len, int* prot) {
    FILE* f = std::fopen("/proc/self/maps", "re");
    if (!f) return false;
    char line[512];
    uintptr_t next = addr;
    while (next < addr + len && std::fgets(line, sizeof(line), f)) {
        unsigned long lo = 0, hi = 0;
        char perms[8] = {};
        if (std::sscanf(line, "%lx-%lx %7s", &lo, &hi, perms) != 3 || hi <= next) continue;
        const int p = PROT_READ | (perms[2] == 'x' ? PROT_EXEC : 0);
        if (lo > next || perms[0] != 'r' || perms[1] == 'w' || perms[3] == 's' || (next != addr && p != *prot)) break;
        *prot = p;
        next = hi;
    }
    std::fclose(f);
    return next >= addr + len;
}

// mach_vm_remap(target, *address, size, mask, flags, src_task, src_address, copy, *cur_prot, *max_prot, inheritance)
int mach_vm_remap_impl(uint32_t, uint64_t* address, uint64_t size, uint64_t mask, int flags, uint32_t,
                       uint64_t src, int copy, int* cur_prot, int* max_prot, int) {
    constexpr int kAnywhere = 0x1, kOverwrite = 0x4000;
    constexpr int kNoSpace = 3, kInvalidAddress = 1;
    if (!address || size == 0) return kKernInvalidArgument;
    const uint64_t pg = static_cast<uint64_t>(getpagesize());
    const uint64_t src_off = src & (pg - 1);
    if (size > UINT64_MAX - src_off - (pg - 1)) return kKernInvalidArgument;
    const size_t len = static_cast<size_t>((size + src_off + pg - 1) & ~(pg - 1));
    const uintptr_t src_page = static_cast<uintptr_t>(src & ~(pg - 1));
    void* want = (flags & kAnywhere) ? nullptr : reinterpret_cast<void*>(*address);
    if (want && reinterpret_cast<uintptr_t>(want) < (uintptr_t{1} << 32)) return kNoSpace;  // ART's heap lives there
    (void)mask;
    // A piece of the program's memory over a range it has reserved (a console game's virtual memory pool): memory shared with
    // the GPU can be in two places. A second address anywhere is not worth that much: those callers have another way.
    if (const auto twice = core::g_memory_twice_hook.load(std::memory_order_acquire); twice && !copy && want && (flags & kOverwrite)) {
        cold::Change change(want, len);
        if (twice(reinterpret_cast<void*>(src_page), len, want)) {
            change.unmapped();
            *address = reinterpret_cast<uint64_t>(want) + (src & (pg - 1));
            if (cur_prot) *cur_prot = PROT_READ | PROT_WRITE;
            if (max_prot) *max_prot = PROT_READ | PROT_WRITE;
            return kKernSuccess;
        }
    }
    // Code and constants shared with a second address (.NET compiled ahead of time makes the entries it hands to C that way: pages
    // of stubs from its own program, each beside a page of data; Hytale, 2026-12-26: refused, the game took it for a lack of memory
    // and closed). Linux has no second mapping of private memory, and here none is needed.
    MapInfo mi;
    if (!copy && only_read(src_page, len, &mi.prot) && !(x86::program_rights(src_page, 0, nullptr, nullptr) & PROT_WRITE)) {
        copy = 1;
    } else if (!find_mapping(src_page, mi) || src_page + len > mi.hi) {
        return kInvalidAddress;
    }
    void* dst = MAP_FAILED;
    if (want && (flags & kOverwrite) && (copy || mi.shared)) core::before_unmap(want, len);
    cold::Change change(want, want && (flags & kOverwrite) ? len : 0);
    if (copy) {
        const int fixed = want ? ((flags & kOverwrite) ? MAP_FIXED : 0x100000 /* MAP_FIXED_NOREPLACE */) : 0;
        dst = ::mmap(want, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | fixed, -1, 0);
        if (dst == MAP_FAILED) return kNoSpace;
        std::memcpy(dst, reinterpret_cast<void*>(src_page), len);
        if (mi.prot & PROT_EXEC) __builtin___clear_cache(static_cast<char*>(dst), static_cast<char*>(dst) + len);
        if (::mprotect(dst, len, mi.prot) != 0) {
            MLR_LOGW(kTag, "mach_vm_remap: %zu bytes at %p stay without their protection (%d): errno %d", len, dst, mi.prot, errno);
        }
    } else if (mi.shared) {
        // A shared mapping: mremap with old size 0 maps the same pages a second time.
        const int mflags = MREMAP_MAYMOVE | (want ? MREMAP_FIXED : 0);
        dst = want ? ::mremap(reinterpret_cast<void*>(src_page), 0, len, mflags, want)
                   : ::mremap(reinterpret_cast<void*>(src_page), 0, len, mflags);
        if (dst == MAP_FAILED) return kNoSpace;
    } else {
        MLR_LOGW(kTag, "mach_vm_remap(share 0x%llx, %llu bytes) from %s: private memory that is written to cannot be mapped "
                 "twice on Linux: KERN_FAILURE",
                 static_cast<unsigned long long>(src), static_cast<unsigned long long>(size),
                 caller_text(__builtin_return_address(0)).c_str());
        return kKernFailure;
    }
    change.unmapped();
    const int rights = x86::program_rights(src_page, mi.prot, nullptr, nullptr);
    const auto to = reinterpret_cast<uintptr_t>(dst);
    if (x86::active()) x86::set_code(to, to + len, rights);  // a second place of an Intel program's code is code as well
    *address = reinterpret_cast<uint64_t>(dst) + (src & (pg - 1));
    if (cur_prot) *cur_prot = rights;
    if (max_prot) *max_prot = PROT_READ | PROT_WRITE | PROT_EXEC;
    return kKernSuccess;
}

// --- this process's figures -------------------------------------------------------------------------------------------
// proc_pid_rusage(pid, flavor, rusage_info_v<flavor>*): .NET's Process and Environment.CpuUsage. Of this process only; what Linux
// does not count stays 0.
int proc_pid_rusage_impl(int pid, int flavor, void* out) {
    static constexpr size_t kSizes[] = {96, 144, 160, 232, 296, 304, 464};
    if (flavor < 0 || flavor > 6 || !out) {
        set_err(kDarwinEINVAL);
        return -1;
    }
    if (pid != getpid()) {
        set_err(kDarwinESRCH);
        return -1;
    }
    uint64_t v[58] = {};  // rusage_info_v6; a uuid of two words first
    static_assert(sizeof(v) == 464);
    rusage ru{};
    ::getrusage(RUSAGE_SELF, &ru);
    const auto ns = [](const timeval& t) { return static_cast<uint64_t>(t.tv_sec) * 1000000000u + static_cast<uint64_t>(t.tv_usec) * 1000u; };
    v[2] = ns(ru.ru_utime);
    v[3] = ns(ru.ru_stime);
    v[6] = static_cast<uint64_t>(ru.ru_majflt);
    if (FILE* f = std::fopen("/proc/self/statm", "re")) {
        unsigned long long size = 0, resident = 0, shared = 0;
        if (std::fscanf(f, "%llu %llu %llu", &size, &resident, &shared) == 3) {
            const uint64_t page = static_cast<uint64_t>(getpagesize());
            v[8] = resident * page;
            v[9] = (resident - std::min(resident, shared)) * page;  // phys_footprint: without what belongs to files
        }
        std::fclose(f);
    }
    static const uint64_t s_started = [] {  // in mach_absolute_time's ticks: nanoseconds here
        unsigned long long ticks = 0;
        if (FILE* f = std::fopen("/proc/self/stat", "re")) {
            char line[1024] = {};
            if (std::fgets(line, sizeof(line), f)) {
                const char* at = std::strrchr(line, ')');  // the name before it may hold spaces; field 22 is the start
                for (int field = 2; at && field < 22; ++field) at = std::strchr(at + 1, ' ');
                if (at) ticks = std::strtoull(at + 1, nullptr, 10);
            }
            std::fclose(f);
        }
        timespec up{}, mono{};
        ::clock_gettime(CLOCK_BOOTTIME, &up);
        ::clock_gettime(CLOCK_MONOTONIC, &mono);
        const auto of = [](const timespec& t) { return static_cast<int64_t>(t.tv_sec) * 1000000000 + t.tv_nsec; };
        const int64_t start = static_cast<int64_t>(ticks) * (1000000000 / std::max(1L, ::sysconf(_SC_CLK_TCK)));
        return static_cast<uint64_t>(std::max<int64_t>(1, of(mono) - (of(up) - start)));
    }();
    v[10] = s_started;
    v[34] = v[9];  // lifetime_max_phys_footprint (v4): at least what there is now
    std::memcpy(out, v, kSizes[flavor]);
    return 0;
}

// setattrlist(path, attrlist*, buffer, size, options): a file's times. .NET sets a creation time with it, which a Linux file system
// does not keep: taken and dropped, as a Mac does with a disk that has none.
struct DarwinAttrList {
    uint16_t bitmapcount, reserved;
    uint32_t common, vol, dir, file, fork;
};
// `set_times` with two times to leave alone: whether the file is there (utimensat does not look then).
int set_attributes(const DarwinAttrList* al, const void* buf, size_t size, const std::function<int(const timespec*)>& set_times) {
    constexpr uint32_t kCreated = 0x200, kModified = 0x400, kChanged = 0x800, kAccessed = 0x1000, kBackup = 0x2000;
    if (!al || !buf || al->bitmapcount != 5) {
        set_err(kDarwinEINVAL);
        return -1;
    }
    if ((al->common & ~(kCreated | kModified | kChanged | kAccessed | kBackup)) || al->vol || al->dir || al->file || al->fork) {
        MLR_LOGW(kTag, "setattrlist: attributes 0x%x/0x%x/0x%x/0x%x/0x%x are not supported (ENOTSUP)", al->common, al->vol, al->dir,
                 al->file, al->fork);
        set_err(kDarwinENOTSUP);
        return -1;
    }
    timespec t[2] = {{0, UTIME_OMIT}, {0, UTIME_OMIT}};
    size_t at = 0;
    for (const uint32_t bit : {kCreated, kModified, kChanged, kAccessed, kBackup}) {  // the order in the buffer
        if (!(al->common & bit)) continue;
        DarwinTimespec d{};
        if (at + sizeof(d) > size) {
            set_err(kDarwinEINVAL);
            return -1;
        }
        std::memcpy(&d, static_cast<const char*>(buf) + at, sizeof(d));
        at += sizeof(d);
        if (bit == kModified) t[1] = ts_from_darwin(d);
        if (bit == kAccessed) t[0] = ts_from_darwin(d);
    }
    return set_times(t) == 0 ? 0 : fail_host();
}
int setattrlist_impl(const char* path, const DarwinAttrList* al, const void* buf, size_t size, uint32_t options) {
    const std::string host = remap_darwin_path(path);
    note_host_path_changed(host);
    const int flags = (options & 1 /* FSOPT_NOFOLLOW */) ? AT_SYMLINK_NOFOLLOW : 0;
    return set_attributes(al, buf, size, [&](const timespec* t) {
        struct stat st {};
        if (t[0].tv_nsec == UTIME_OMIT && t[1].tv_nsec == UTIME_OMIT) return ::fstatat(AT_FDCWD, host.c_str(), &st, flags);
        return ::utimensat(AT_FDCWD, host.c_str(), t, flags);
    });
}
int fsetattrlist_impl(int fd, const DarwinAttrList* al, const void* buf, size_t size, uint32_t) {
    return set_attributes(al, buf, size, [&](const timespec* t) {
        struct stat st {};
        return t[0].tv_nsec == UTIME_OMIT && t[1].tv_nsec == UTIME_OMIT ? ::fstat(fd, &st) : ::futimens(fd, t);
    });
}

// --- file calls -------------------------------------------------------------------------------------------------------
int utimes_impl(const char* path, const DarwinTimeval* tv) {
    const std::string host = remap_darwin_path(path);
    note_host_path_changed(host);
    timeval h[2];
    if (tv) {
        h[0] = tv_from_darwin(tv[0]);
        h[1] = tv_from_darwin(tv[1]);
    }
    return ::utimes(host.c_str(), tv ? h : nullptr) == 0 ? 0 : fail_host();
}
int futimes_impl(int fd, const DarwinTimeval* tv) {
    timeval h[2];
    if (tv) {
        h[0] = tv_from_darwin(tv[0]);
        h[1] = tv_from_darwin(tv[1]);
    }
    return ::futimes(fd, tv ? h : nullptr) == 0 ? 0 : fail_host();
}
int futimens_impl(int fd, const DarwinTimespec* ts) {
    timespec h[2];
    if (ts) {
        h[0] = ts_from_darwin(ts[0]);
        h[1] = ts_from_darwin(ts[1]);
    }
    return ::futimens(fd, ts ? h : nullptr) == 0 ? 0 : fail_host();
}

// Darwin struct statfs (arm64, 64-bit inodes): 2168 bytes.
struct DarwinStatfs {
    uint32_t f_bsize;
    int32_t f_iosize;
    uint64_t f_blocks, f_bfree, f_bavail, f_files, f_ffree;
    int32_t f_fsid[2];
    uint32_t f_owner, f_type, f_flags, f_fssubtype;
    char f_fstypename[16];
    char f_mntonname[1024];
    char f_mntfromname[1024];
    uint32_t f_flags_ext;
    uint32_t f_reserved[7];
};
static_assert(sizeof(DarwinStatfs) == 2168);
int fstatfs_impl(int fd, DarwinStatfs* out) {
    if (!out) {
        set_err(kDarwinEFAULT);
        return -1;
    }
    struct statvfs sv {};
    if (::fstatvfs(fd, &sv) != 0) return fail_host();
    std::memset(out, 0, sizeof(*out));
    out->f_bsize = static_cast<uint32_t>(sv.f_frsize ? sv.f_frsize : sv.f_bsize);
    out->f_iosize = static_cast<int32_t>(sv.f_bsize);
    out->f_blocks = sv.f_blocks;
    out->f_bfree = sv.f_bfree;
    out->f_bavail = sv.f_bavail;
    out->f_files = sv.f_files;
    out->f_ffree = sv.f_ffree;
    out->f_owner = getuid();
    out->f_type = 0x1a;  // apfs, as statfs answers for a path
    std::strncpy(out->f_fstypename, "apfs", sizeof(out->f_fstypename) - 1);
    std::strncpy(out->f_mntonname, "/", sizeof(out->f_mntonname) - 1);
    std::strncpy(out->f_mntfromname, "/dev/disk1s1", sizeof(out->f_mntfromname) - 1);
    return 0;
}

// getfsstat(buf, bytes, flags): the mounted volumes; one here, the root. buf null: how many there are.
int getfsstat_impl(DarwinStatfs* buf, int bytes, int) {
    if (!buf) return 1;
    if (bytes < static_cast<int>(sizeof(DarwinStatfs))) return 0;
    const char* home = std::getenv("HOME");
    const int fd = ::open(home ? home : "/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return fail_host();
    const int r = fstatfs_impl(fd, buf);
    ::close(fd);
    return r == 0 ? 1 : -1;
}

// getmntinfo(&list, flags): the same list in memory of the library's own.
int getmntinfo_impl(DarwinStatfs** list, int flags) {
    static DarwinStatfs s_root;
    if (!list) {
        set_err(kDarwinEFAULT);
        return 0;
    }
    *list = &s_root;
    return std::max(getfsstat_impl(&s_root, sizeof(s_root), flags), 0);  // 0 with errno for a failure
}

// The groups of a user: the one asked about, no more. Android's own (inet, sdcard_rw ...) say nothing to a Mac program.
int getgrouplist_impl(const char*, int base, int* groups, int* count) {
    if (!count) return -1;
    const bool room = groups && *count >= 1;
    if (room) groups[0] = base;
    *count = 1;
    return room ? 0 : -1;
}
int getgroups_impl(int size, gid_t* groups) {
    if (size == 0) return 1;
    if (size < 0 || !groups) {
        set_err(size < 0 ? kDarwinEINVAL : kDarwinEFAULT);
        return -1;
    }
    groups[0] = getgid();
    return 1;
}

int mkstemps_impl(char* tmpl, int suffix) {
    const size_t n = tmpl ? std::strlen(tmpl) : 0;
    if (suffix < 0 || n < static_cast<size_t>(suffix) + 6) {
        set_err(kDarwinEINVAL);
        return -1;
    }
    std::string host = remap_darwin_path(tmpl);
    vfs::prepare_create(host);  // a network game's folder: the file lands in the overlay (runtime/vfs)
    const int fd = guest_fd_adopt(::mkstemps(host.data(), suffix));
    if (fd < 0) return fail_host();
    // The generated letters back into the caller's template.
    const size_t s = static_cast<size_t>(suffix), m = host.size();
    for (size_t i = 0; i < 6 && s + i < m; ++i) tmpl[n - 1 - s - i] = host[m - 1 - s - i];
    return fd;
}

int getpeereid_impl(int fd, uid_t* uid, gid_t* gid) {
    struct ucred c {};
    socklen_t len = sizeof(c);
    if (::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &c, &len) != 0) return fail_host();
    if (uid) *uid = c.uid;
    if (gid) *gid = c.gid;
    return 0;
}

// macOS: sendfile(file, socket, offset, &len, headers and trailers, flags). *len: in, how many bytes of the file at
// most (0: to its end), headers included; out, how many bytes went out, also when it fails (EAGAIN).
struct DarwinSfHdtr {
    const struct iovec* headers;
    int hdr_cnt;
    const struct iovec* trailers;
    int trl_cnt;
};
int sendfile_impl(int file, int sock, off_t offset, off_t* len, const DarwinSfHdtr* hd, int) {
    const off_t limit = len ? *len : 0;
    off_t sent = 0;
    if (len) *len = 0;
    auto vec = [&](const struct iovec* v, int n) {
        for (int i = 0; v && i < n; ++i) {
            size_t done = 0;
            while (done < v[i].iov_len) {
                const ssize_t w = ::send(sock, static_cast<const char*>(v[i].iov_base) + done, v[i].iov_len - done,
                                         MSG_NOSIGNAL);
                if (w < 0 && errno == EINTR) continue;
                if (w <= 0) return false;
                done += static_cast<size_t>(w);
                sent += w;
            }
        }
        return true;
    };
    bool ok = !hd || vec(hd->headers, hd->hdr_cnt);
    while (ok && (limit == 0 || sent < limit)) {
        const size_t want = limit == 0 ? 0x100000 : static_cast<size_t>(std::min<off_t>(limit - sent, 0x100000));
        const ssize_t w = ::sendfile(sock, file, &offset, want);
        if (w < 0 && errno == EINTR) continue;
        if (w < 0) ok = false;
        if (w <= 0) break;
        sent += w;
    }
    if (ok && hd) ok = vec(hd->trailers, hd->trl_cnt);
    const int e = errno;
    if (len) *len = sent;
    if (ok) return 0;
    errno = e;
    return fail_host();
}

// POSIX shared memory: Android has none. A file of the app's temporary folder does the same for the programs of one app.
// The mode is not read (Apple passes a variadic argument on the stack); the file is the app's own.
std::string shm_file(const char* name) {
    const char* tmp = std::getenv("TMPDIR");
    std::string n = name ? name : "";
    for (char& c : n) {
        if (c == '/') c = '_';
    }
    return (tmp ? std::string(tmp) : std::string("/data/local/tmp")) + "/mlr_shm_" + n;
}
int shm_open_impl(const char* name, int flags) {
    int h = (flags & 3) | O_CLOEXEC;
    if (flags & 0x0200) h |= O_CREAT;
    if (flags & 0x0400) h |= O_TRUNC;
    if (flags & 0x0800) h |= O_EXCL;
    const int fd = guest_fd_adopt(::open(shm_file(name).c_str(), h, 0600));
    return fd < 0 ? fail_host() : fd;
}
int shm_unlink_impl(const char* name) { return ::unlink(shm_file(name).c_str()) == 0 ? 0 : fail_host(); }

// GSS.framework (Kerberos / NTLM sign-in, imported by Mono's System.Net.Security): not here. Every call answers
// GSS_S_UNAVAILABLE; without this the stub's 0 meant "complete", with nothing in the results.
uint32_t gss_unavailable(uint32_t* minor) {
    if (minor) *minor = 0;
    return 16u << 16;
}
uint32_t gss_released(uint32_t* minor) {
    if (minor) *minor = 0;
    return 0;
}

int fsctl_impl(const char* path, unsigned long request, void*, unsigned int) {
    MLR_LOGW(kTag, "fsctl('%s', 0x%lx) from %s: file-system controls of APFS/HFS+ do not exist on Android's file "
             "systems: -1 (ENOTSUP)", path ? path : "(null)", request, caller_text(__builtin_return_address(0)).c_str());
    set_err(kDarwinENOTSUP);
    return -1;
}

// A Mac's extended attributes (com.apple.quarantine and the like): no file here has one, so a name is always "not found"
// (ENOATTR) for a file that exists.
int no_xattr(const char* path) {
    struct stat st{};
    if (!path || ::stat(remap_darwin_path(path).c_str(), &st) != 0) return fail_host();
    set_err(kDarwinENOATTR);
    return -1;
}

// Through darwin_read for every part, so that a network game's file reads through its cache; ends at a short read.
ssize_t readv_impl(int fd, const iovec* iov, int count) {
    if (count < 0 || count > 1024 || (count > 0 && !iov)) {
        set_err(22);  // EINVAL
        return -1;
    }
    ssize_t total = 0;
    for (int i = 0; i < count; ++i) {
        if (iov[i].iov_len == 0) continue;
        const ssize_t r = darwin_read(fd, iov[i].iov_base, iov[i].iov_len);
        if (r < 0) return total > 0 ? total : -1;
        total += r;
        if (static_cast<size_t>(r) < iov[i].iov_len) break;
    }
    return total;
}

int mkfifo_impl(const char* path, uint32_t mode) {
    if (!path) {
        set_err(14);  // EFAULT
        return -1;
    }
    const std::string host = remap_darwin_path(path);
    note_host_path_changed(host);
    return ::mkfifo(host.c_str(), mode & 07777) == 0 ? 0 : fail_host();
}

// The bytes (COPYFILE_DATA 8) and the mode and times (COPYFILE_STAT 2) of `in` (whose stat is `st`) into `out`.
int copy_fd_contents(int in, int out, const struct stat& st, uint32_t flags) {
    int rc = 0;
    if (flags & 8) {
        std::vector<char> buf(1 << 20);
        for (;;) {
            const ssize_t n = ::read(in, buf.data(), buf.size());
            if (n < 0) {
                rc = fail_host();
                break;
            }
            if (n == 0) break;
            for (ssize_t done = 0; done < n;) {
                const ssize_t w = ::write(out, buf.data() + done, static_cast<size_t>(n - done));
                if (w < 0) {
                    rc = fail_host();
                    break;
                }
                done += w;
            }
            if (rc) break;
        }
    }
    if (rc == 0 && (flags & 2)) {
        ::fchmod(out, st.st_mode & 07777);
        const timespec times[2] = {st.st_atim, st.st_mtim};
        ::futimens(out, times);
    }
    return rc;
}

// clonefile(src, dst, flags): a copy that shares its blocks with the original (FICLONE) where the file system can do
// that. Android's ext4 and f2fs cannot; there the bytes are copied, which the caller cannot tell apart. Until 0.5.67 the
// answer was ENOTSUP, a Mac volume's without clones: a program that keeps its saves by cloning the whole folder
// (nxnative's save transactions) then mounted them read-only. A folder is cloned with all it holds, and what was made is
// taken away again if a part fails, so `dst` is whole or not there.
int clonefile_impl(const char* src, const char* dst, uint32_t flags) {
    if (!src || !dst) {
        set_err(14);  // EFAULT
        return -1;
    }
    std::string hs = remap_darwin_path(src);
    // A network game's file (runtime/vfs): the source is fetched whole, the copy lands in the overlay.
    const vfs::OpenPlan dplan = vfs::plan_open(remap_darwin_path(dst), O_WRONLY | O_CREAT | O_EXCL, true);
    const std::string& hd = dplan.path;
    note_host_path_changed(hd);
    if (!vfs::ensure_file(hs) || dplan.err) {
        set_err(kDarwinEIO);
        return -1;
    }
    while (hs.size() > 1 && hs.back() == '/') hs.pop_back();
    if (!(flags & 1u)) {  // without CLONE_NOFOLLOW a link at the top is followed
        char real[PATH_MAX];
        if (::realpath(hs.c_str(), real)) hs = real;
    }
    std::string to = hd;
    while (to.size() > 1 && to.back() == '/') to.pop_back();
    if (to.compare(0, hs.size() + 1, hs + "/") == 0) {  // into itself
        set_err(22);  // EINVAL
        return -1;
    }
    const int err = clone_tree(hs, to);
    if (err == 0) return 0;
    errno = err;
    return fail_host();
}

// copyfile(from, to, state, flags): COPYFILE_DATA 8 copies the bytes, COPYFILE_STAT 2 the mode and times; ACLs and
// extended attributes (1, 4) are not kept on Android's files and are skipped, as macOS skips them where a volume has
// none. COPYFILE_EXCL 1 << 17, COPYFILE_RECURSIVE 1 << 15 (a folder is refused: ENOTSUP).
int copyfile_impl(const char* from, const char* to, void* state, uint32_t flags) {
    if (state) SYS_ONCE("copyfile", "a copyfile_state_t is not used: the call copies as with NULL");
    if (flags & (1u << 15)) {
        set_err(kDarwinENOTSUP);
        return -1;
    }
    const std::string hf = remap_darwin_path(from);
    const int oflags = O_WRONLY | O_CREAT | O_CLOEXEC | ((flags & (1u << 17)) ? O_EXCL : O_TRUNC);
    // A network game's file (runtime/vfs): the source is fetched whole, the copy lands in the overlay.
    const vfs::OpenPlan tplan = vfs::plan_open(remap_darwin_path(to), oflags, true);
    const std::string& ht = tplan.path;
    note_host_path_changed(ht);
    if (!vfs::ensure_file(hf) || tplan.err) {
        set_err(kDarwinEIO);
        return -1;
    }
    const int in = ::open(hf.c_str(), O_RDONLY | O_CLOEXEC);
    if (in < 0) return fail_host();
    struct stat st {};
    if (::fstat(in, &st) != 0 || S_ISDIR(st.st_mode)) {
        ::close(in);
        set_err(S_ISDIR(st.st_mode) ? kDarwinEISDIR : kDarwinEIO);
        return -1;
    }
    const int out = ::open(ht.c_str(), oflags, st.st_mode & 07777);
    if (out < 0) {
        const int r = fail_host();
        ::close(in);
        return r;
    }
    const int rc = copy_fd_contents(in, out, st, flags);
    ::close(in);
    ::close(out);
    return rc;
}

// fcopyfile(from_fd, to_fd, state, flags): copyfile between two open descriptors (guest descriptors are host ones),
// the bytes from each one's current offset, as macOS copies them. 0.3.35: unresolved, so .NET's File.Copy
// (SystemNative_CopyFile: fcopyfile(in, out, NULL, COPYFILE_ALL)) left the copy empty: Paralives' new game is a copy
// of Main.mod/DefaultNewGames, and loading the empty copy threw NullReferenceException in SavedGameManager.LoadNewGame.
int fcopyfile_impl(int from_fd, int to_fd, void* state, uint32_t flags) {
    if (state) SYS_ONCE("fcopyfile", "a copyfile_state_t is not used: the call copies as with NULL");
    struct stat st {};
    if (::fstat(from_fd, &st) != 0) return fail_host();
    if (S_ISDIR(st.st_mode)) {
        set_err(kDarwinEISDIR);
        return -1;
    }
    return copy_fd_contents(from_fd, to_fd, st, flags);
}

// --- uname, confstr, getpwuid -----------------------------------------------------------------------------------------
// struct utsname on Darwin: five fields of 256 characters. The values are the macOS this runtime presents (sysctl
// kern.ostype / kern.osrelease / kern.version / hw.machine, darwin_sysctl_env.cpp).
int uname_impl(char* out) {
    if (!out) {
        set_err(kDarwinEFAULT);
        return -1;
    }
    std::memset(out, 0, 5 * 256);
    struct utsname h {};
    ::uname(&h);
    std::snprintf(out, 256, "Darwin");
    std::snprintf(out + 256, 256, "%s", h.nodename[0] ? h.nodename : "localhost");
    std::snprintf(out + 512, 256, "24.5.0");
    std::snprintf(out + 768, 256,
                  "Darwin Kernel Version 24.5.0: Thu Apr 17 11:00:00 PDT 2025; root:xnu-11417.121.6~2/%s",
                  x86::active() ? "RELEASE_X86_64" : "RELEASE_ARM64_T8132");
    std::snprintf(out + 1024, 256, "%s", x86::active() ? "x86_64" : "arm64");
    return 0;
}

std::string env_dir(const char* var, const char* fallback) {
    const char* v = std::getenv(var);
    std::string s = (v && *v) ? v : fallback;
    if (s.empty() || s.back() != '/') s += '/';
    return s;
}
// confstr: _CS_PATH 1; _CS_DARWIN_USER_DIR 65536, _CS_DARWIN_USER_TEMP_DIR 65537, _CS_DARWIN_USER_CACHE_DIR 65538
// (macOS answers with a trailing '/'). The length with the terminating NUL; 0 and EINVAL for an unknown name.
size_t confstr_impl(int name, char* buf, size_t len) {
    std::string v;
    switch (name) {
        case 1: v = "/usr/bin:/bin:/usr/sbin:/sbin"; break;
        case 65536: v = env_dir("HOME", "/data/local/tmp"); break;
        case 65537: v = env_dir("TMPDIR", "/data/local/tmp"); break;
        case 65538: v = env_dir("HOME", "/data/local/tmp") + "Library/Caches/"; break;
        default:
            MLR_LOGW(kTag, "confstr(%d) from %s: not a known name (EINVAL)", name,
                     caller_text(__builtin_return_address(0)).c_str());
            set_err(kDarwinEINVAL);
            return 0;
    }
    if (buf && len) {
        const size_t n = std::min(len - 1, v.size());
        std::memcpy(buf, v.data(), n);
        buf[n] = 0;
    }
    return v.size() + 1;
}

// Darwin struct passwd (72 bytes): name, passwd, uid, gid, change, class, gecos, dir, shell, expire.
struct DarwinPasswd {
    const char* pw_name;
    const char* pw_passwd;
    uint32_t pw_uid;
    uint32_t pw_gid;
    int64_t pw_change;
    const char* pw_class;
    const char* pw_gecos;
    const char* pw_dir;
    const char* pw_shell;
    int64_t pw_expire;
};
static_assert(sizeof(DarwinPasswd) == 72);
void fill_passwd(DarwinPasswd* p, uint32_t uid, const char* name, const char* home) {
    p->pw_name = name;
    p->pw_passwd = "*";
    p->pw_uid = uid;
    p->pw_gid = uid;
    p->pw_change = 0;
    p->pw_class = "";
    p->pw_gecos = "Player";
    p->pw_dir = home;
    p->pw_shell = "/bin/zsh";
    p->pw_expire = 0;
}
// The one user of this process: the app's uid, named "player" (NSUserName), home = HOME.
DarwinPasswd* getpwuid_impl(uint32_t uid) {
    if (uid != getuid() && uid != geteuid()) return nullptr;  // macOS: no entry, errno untouched
    // Made once and then only read. Up to 0.4.98 every call assigned the static string again: a thread that still read
    // the answer before it had freed memory, and two callers at once freed the string twice or cut its end off in
    // memory that was no longer theirs. An entry has the same contents every time, as on a Mac.
    static const std::string s_home = [] {
        std::string h = env_dir("HOME", "/data/local/tmp");
        if (h.size() > 1) h.pop_back();
        return h;
    }();
    static DarwinPasswd s_pw = [] {
        DarwinPasswd p{};
        fill_passwd(&p, getuid(), "player", s_home.c_str());
        return p;
    }();
    return &s_pw;
}
int getpwuid_r_impl(uint32_t uid, DarwinPasswd* pw, char* buf, size_t buflen, DarwinPasswd** result) {
    if (result) *result = nullptr;
    if (uid != getuid() && uid != geteuid()) return 0;  // not found
    std::string home = env_dir("HOME", "/data/local/tmp");
    if (home.size() > 1) home.pop_back();
    const size_t need = 7 + home.size() + 1;
    if (!pw || !buf || buflen < need) return kDarwinERANGE;
    std::memcpy(buf, "player", 7);
    std::memcpy(buf + 7, home.c_str(), home.size() + 1);
    fill_passwd(pw, uid, buf, buf + 7);
    if (result) *result = pw;
    return 0;
}
// getpwnam_r: the one user, "player" (see getpwuid_impl); any other name is not found (0, *result NULL).
int getpwnam_r_impl(const char* name, DarwinPasswd* pw, char* buf, size_t buflen, DarwinPasswd** result) {
    if (result) *result = nullptr;
    if (!name || std::strcmp(name, "player") != 0) return 0;
    return getpwuid_r_impl(getuid(), pw, buf, buflen, result);
}
// struct group has the same layout in both libraries (name, passwd, gid, members); the one group is the user's own,
// "player", with the user as its member. getgrgid_r / getgrnam_r: 0 with *result NULL when not found, ERANGE when the
// buffer is too small.
struct DarwinGroup {
    char* gr_name;
    char* gr_passwd;
    uint32_t gr_gid;
    char** gr_mem;
};
static_assert(sizeof(DarwinGroup) == 32);
int group_r(uint32_t gid, DarwinGroup* gr, char* buf, size_t buflen, DarwinGroup** result) {
    if (result) *result = nullptr;
    if (gid != getgid() && gid != getegid()) return 0;
    // buf: [char* mem[2]] "player\0" "*\0"
    const size_t need = 2 * sizeof(char*) + 7 + 2;
    if (!gr || !buf || buflen < need) return kDarwinERANGE;
    auto** mem = reinterpret_cast<char**>(buf);
    char* name = buf + 2 * sizeof(char*);
    std::memcpy(name, "player", 7);
    std::memcpy(name + 7, "*", 2);
    mem[0] = name;
    mem[1] = nullptr;
    gr->gr_name = name;
    gr->gr_passwd = name + 7;
    gr->gr_gid = gid;
    gr->gr_mem = mem;
    if (result) *result = gr;
    return 0;
}

// --- regex: NetBSD's regex in Bionic and Apple's (from FreeBSD / TRE) share regex_t's 32-byte layout, the flag bits and
// the error numbers; regoff_t is 64-bit in both. Darwin-only cflags: REG_ENHANCED 0x100, REG_MINIMAL 0x200.
int regcomp_impl(regex_t* re, const char* pattern, int cflags) {
    if (cflags & 0x300) {
        SYS_ONCE("regcomp", "REG_ENHANCED / REG_MINIMAL (Apple extensions) are not available: compiled without them");
    }
    return ::regcomp(re, pattern, cflags & 0xff);
}

// --- sendmsg / recvmsg: Darwin msghdr has 32-bit iovlen / controllen; control messages have a 12-byte header aligned
// to 4 (Linux: 16 bytes, aligned to 8). SOL_SOCKET is 0xffff on Darwin, 1 on Linux; SCM_RIGHTS is 1 on both.
struct DarwinMsghdr {
    void* msg_name;
    uint32_t msg_namelen;
    iovec* msg_iov;
    int32_t msg_iovlen;
    void* msg_control;
    uint32_t msg_controllen;
    int32_t msg_flags;
};
static_assert(sizeof(DarwinMsghdr) == 48);
constexpr size_t dalign(size_t n) { return (n + 3) & ~size_t{3}; }
constexpr int kDarwinSolSocket = 0xffff;

int af_to_host(int af) { return af == 30 ? AF_INET6 : af; }
int af_to_darwin(int af) { return af == AF_INET6 ? 30 : af; }
socklen_t sockaddr_to_host(const void* in, socklen_t len, sockaddr_storage& h) {
    std::memset(&h, 0, sizeof(h));
    if (!in || len < 2) return 0;
    const socklen_t n = std::min<socklen_t>(len, sizeof(h));
    std::memcpy(&h, in, n);
    h.ss_family = static_cast<sa_family_t>(af_to_host(static_cast<const uint8_t*>(in)[1]));
    return n;
}
socklen_t sockaddr_to_darwin(const sockaddr_storage& h, socklen_t hlen, void* out, socklen_t cap) {
    uint8_t tmp[sizeof(sockaddr_storage)] = {};
    std::memcpy(tmp, &h, std::min<size_t>(hlen, sizeof(tmp)));
    tmp[0] = static_cast<uint8_t>(hlen);
    tmp[1] = static_cast<uint8_t>(af_to_darwin(h.ss_family));
    if (out && cap) std::memcpy(out, tmp, std::min<socklen_t>(cap, hlen));
    return hlen;
}
int msg_flags_to_host(int f) {
    int h = f & (MSG_OOB | MSG_PEEK | MSG_DONTROUTE);
    if (f & 0x8) h |= MSG_EOR;
    if (f & 0x40) h |= MSG_WAITALL;
    if (f & 0x80) h |= MSG_DONTWAIT;
    if (f & 0x80000) h |= MSG_NOSIGNAL;
    return h;
}
int msg_flags_to_darwin(int h) {
    int f = h & (MSG_OOB | MSG_PEEK | MSG_DONTROUTE);
    if (h & MSG_EOR) f |= 0x8;
    if (h & MSG_TRUNC) f |= 0x10;
    if (h & MSG_CTRUNC) f |= 0x20;
    return f;
}
// Darwin control messages -> Linux. false when a message cannot be expressed (EINVAL).
bool cmsgs_to_host(const DarwinMsghdr* m, std::vector<uint8_t>& out) {
    out.clear();
    const auto* p = static_cast<const uint8_t*>(m->msg_control);
    for (size_t off = 0; p && off + 12 <= m->msg_controllen;) {
        uint32_t len;
        int32_t level, type;
        std::memcpy(&len, p + off, 4);
        std::memcpy(&level, p + off + 4, 4);
        std::memcpy(&type, p + off + 8, 4);
        if (len < 12 || off + len > m->msg_controllen) return false;
        const size_t data = len - 12;
        const size_t at_ = out.size();
        out.resize(at_ + CMSG_SPACE(data));
        auto* c = reinterpret_cast<cmsghdr*>(out.data() + at_);
        c->cmsg_len = CMSG_LEN(data);
        c->cmsg_level = level == kDarwinSolSocket ? SOL_SOCKET : level;
        c->cmsg_type = type;
        if (level != kDarwinSolSocket || type != SCM_RIGHTS) {
            SYS_ONCE("sendmsg control message", "a control message other than SCM_RIGHTS is passed with its numbers as is");
        }
        std::memcpy(CMSG_DATA(c), p + off + 12, data);
        off += dalign(len);
    }
    return true;
}
// Linux control messages -> Darwin, into the caller's buffer; sets MSG_CTRUNC when it does not fit.
uint32_t cmsgs_to_darwin(msghdr& hm, DarwinMsghdr* m) {
    auto* out = static_cast<uint8_t*>(m->msg_control);
    const uint32_t cap = out ? m->msg_controllen : 0;
    uint32_t used = 0;
    for (cmsghdr* c = CMSG_FIRSTHDR(&hm); c; c = CMSG_NXTHDR(&hm, c)) {
        const size_t data = c->cmsg_len - CMSG_LEN(0);
        const uint32_t len = static_cast<uint32_t>(12 + data);
        if (used + len > cap) {
            m->msg_flags |= 0x20;  // MSG_CTRUNC
            break;
        }
        const int32_t level = c->cmsg_level == SOL_SOCKET ? kDarwinSolSocket : c->cmsg_level;
        const int32_t type = c->cmsg_type;
        std::memcpy(out + used, &len, 4);
        std::memcpy(out + used + 4, &level, 4);
        std::memcpy(out + used + 8, &type, 4);
        std::memcpy(out + used + 12, CMSG_DATA(c), data);
        used += static_cast<uint32_t>(std::min<size_t>(dalign(len), cap - used));
    }
    return used;
}
// Socket journal (MLR_NET, 0.2.22: a Palworld join left no trace below HTTP): per socket its creation, bind, connect,
// the first datagrams sent and received with their addresses, and every error other than "would block" with both errno
// values -- at most kJournalPerFd lines per socket and kJournalTotal in all. Addresses are the game's peers (servers,
// relays, players); no payload is logged.
namespace sockjournal {
constexpr uint32_t kJournalPerFd = 6;
constexpr uint32_t kJournalTotal = 600;
std::mutex g_mtx;
std::unordered_map<int, uint32_t> g_lines;  // fd -> lines logged since socket() / accept()
uint32_t g_total = 0;
constexpr const char* kNetTag = "MLR_NET";

std::string addr_text(const sockaddr_storage& h) {
    char ip[INET6_ADDRSTRLEN] = "?";
    if (h.ss_family == AF_INET) {
        const auto* a = reinterpret_cast<const sockaddr_in*>(&h);
        inet_ntop(AF_INET, &a->sin_addr, ip, sizeof(ip));
        return std::string(ip) + ":" + std::to_string(ntohs(a->sin_port));
    }
    if (h.ss_family == AF_INET6) {
        const auto* a = reinterpret_cast<const sockaddr_in6*>(&h);
        inet_ntop(AF_INET6, &a->sin6_addr, ip, sizeof(ip));
        return "[" + std::string(ip) + "]:" + std::to_string(ntohs(a->sin6_port));
    }
    return "family " + std::to_string(h.ss_family);
}
// Whether one more line for `fd` may be logged (`fresh`: the socket was just made, its count restarts).
bool take(int fd, bool fresh = false) {
    std::lock_guard lock(g_mtx);
    if (g_total >= kJournalTotal) return false;
    uint32_t& n = g_lines[fd];
    if (fresh) n = 0;
    if (n >= kJournalPerFd) return false;
    ++n;
    ++g_total;
    return true;
}
const char* type_text(int type) {
    switch (type & 0xf) {
        case SOCK_STREAM: return "TCP";
        case SOCK_DGRAM: return "UDP";
        case SOCK_RAW: return "raw";
        default: return "other";
    }
}
// "errno 101 (Linux) = 51 (Darwin) Network is unreachable"
std::string err_text(int host_errno) {
    return "errno " + std::to_string(host_errno) + " (Linux) = " + std::to_string(linux_errno_to_darwin(host_errno)) +
           " (Darwin) " + std::strerror(host_errno);
}
bool would_block(int e) { return e == EAGAIN || e == EWOULDBLOCK || e == EINPROGRESS || e == EINTR; }
}  // namespace sockjournal

bool sockjournal_take(int fd) { return sockjournal::take(fd); }
bool sockjournal_would_block(int e) { return sockjournal::would_block(e); }
std::string sockjournal_addr(const sockaddr_storage& h) { return sockjournal::addr_text(h); }
std::string sockjournal_err(int e) { return sockjournal::err_text(e); }

ssize_t sendmsg_impl(int fd, const DarwinMsghdr* m, int flags) {
    if (!m) {
        set_err(kDarwinEFAULT);
        return -1;
    }
    sockaddr_storage name{};
    msghdr hm{};
    if (m->msg_name) {
        hm.msg_name = &name;
        hm.msg_namelen = sockaddr_to_host(m->msg_name, m->msg_namelen, name);
    }
    hm.msg_iov = m->msg_iov;
    hm.msg_iovlen = static_cast<size_t>(std::max(m->msg_iovlen, 0));
    std::vector<uint8_t> ctl;
    if (m->msg_control && m->msg_controllen) {
        if (!cmsgs_to_host(m, ctl)) {
            set_err(kDarwinEINVAL);
            return -1;
        }
        hm.msg_control = ctl.data();
        hm.msg_controllen = ctl.size();
    }
    const ssize_t n = ::sendmsg(fd, &hm, msg_flags_to_host(flags) | MSG_NOSIGNAL);
    const int e = errno;
    if ((n >= 0 || !sockjournal_would_block(e)) && sockjournal_take(fd)) {
        MLR_LOGD("MLR_NET", "sendmsg(fd %d, %s) -> %s", fd, m->msg_name ? sockjournal_addr(name).c_str() : "connected peer",
                 n >= 0 ? (std::to_string(n) + " bytes").c_str() : sockjournal_err(e).c_str());
    }
    errno = e;
    return n < 0 ? fail_host() : n;
}
ssize_t recvmsg_impl(int fd, DarwinMsghdr* m, int flags) {
    if (!m) {
        set_err(kDarwinEFAULT);
        return -1;
    }
    sockaddr_storage name{};
    msghdr hm{};
    hm.msg_name = m->msg_name ? &name : nullptr;
    hm.msg_namelen = m->msg_name ? sizeof(name) : 0;
    hm.msg_iov = m->msg_iov;
    hm.msg_iovlen = static_cast<size_t>(std::max(m->msg_iovlen, 0));
    std::vector<uint8_t> ctl;
    if (m->msg_control && m->msg_controllen) {
        ctl.resize(m->msg_controllen * 2 + 64);  // Linux headers are larger
        hm.msg_control = ctl.data();
        hm.msg_controllen = ctl.size();
    }
    const cold::KernelWrites kernel_writes(hm.msg_iov, hm.msg_iovlen);
    const ssize_t n = ::recvmsg(fd, &hm, msg_flags_to_host(flags));
    const int e = errno;
    if ((n >= 0 || !sockjournal_would_block(e)) && sockjournal_take(fd)) {
        MLR_LOGD("MLR_NET", "recvmsg(fd %d) -> %s from %s", fd,
                 n >= 0 ? (std::to_string(n) + " bytes").c_str() : sockjournal_err(e).c_str(),
                 n >= 0 && m->msg_name && hm.msg_namelen ? sockjournal_addr(name).c_str() : "-");
    }
    errno = e;
    if (n < 0) return fail_host();
    if (m->msg_name) m->msg_namelen = sockaddr_to_darwin(name, hm.msg_namelen, m->msg_name, m->msg_namelen);
    m->msg_flags = msg_flags_to_darwin(hm.msg_flags);
    m->msg_controllen = hm.msg_controllen ? cmsgs_to_darwin(hm, m) : 0;
    return n;
}

// --- Sockets with Darwin addresses (0.2.20) -------------------------------------------------------------------------
// The game builds and reads sockaddrs in Darwin's layout (sa_len in byte 0, the family in byte 1, AF_INET6 = 30) and
// its flags with Darwin's values (MSG_WAITALL 0x40 is Linux's MSG_DONTWAIT; MSG_DONTWAIT is 0x80). Until 0.2.20
// socket / connect / bind / sendto / recvfrom / accept / getaddrinfo went to Bionic as they were: an address the game
// filled in itself (a UDP socket bound to INADDR_ANY, as the EOS SDK's P2P layer does) read as family 0x0210 and
// failed with EAFNOSUPPORT, socket(AF_INET6) asked Linux for AF_TIPC, and getaddrinfo gave Linux sockaddrs that the
// game's getsockname / recvmsg (already converted) did not match. Now every address crosses in Darwin's form, and a
// send never raises SIGPIPE (Darwin code relies on SO_NOSIGPIPE, which Linux does not have).

// Sockets for ping (icmp_dgram.hpp). recv and recvfrom turn their replies into macOS's; recvmsg and read do not.
std::atomic<bool> g_icmp_any{false};
std::mutex g_icmp_mtx;
std::unordered_map<int, icmp::EchoIds> g_icmp_ids;  // by descriptor, under g_icmp_mtx

void icmp_socket_made(int fd) {
    std::lock_guard lock(g_icmp_mtx);
    g_icmp_ids[fd] = {};
    if (!g_icmp_any.exchange(true)) {
        MLR_LOGI(sockjournal::kNetTag, "The game pings (an ICMP datagram socket): replies get their IP header and the "
                 "identifier that was sent, as on a Mac");
    }
}

bool is_icmp_socket(int fd) {
    if (!g_icmp_any.load(std::memory_order_relaxed)) return false;
    std::lock_guard lock(g_icmp_mtx);
    const auto it = g_icmp_ids.find(fd);
    if (it == g_icmp_ids.end()) return false;
    int type = 0, protocol = 0;
    socklen_t tl = sizeof(type), pl = sizeof(protocol);
    if (::getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &tl) == 0 && type == SOCK_DGRAM &&
        ::getsockopt(fd, SOL_SOCKET, SO_PROTOCOL, &protocol, &pl) == 0 && protocol == IPPROTO_ICMP) {
        return true;
    }
    g_icmp_ids.erase(it);  // closed since: the number is something else's now
    return false;
}

void icmp_sent(int fd, const void* buf, size_t n) {
    if (!buf || !is_icmp_socket(fd)) return;
    std::lock_guard lock(g_icmp_mtx);
    g_icmp_ids[fd].sent(buf, n);
}

// recvfrom of such a socket.
ssize_t icmp_receive(int fd, void* buf, size_t n, int host_flags, sockaddr_storage& from, socklen_t& from_len) {
    if (!buf || n <= icmp::kIpHeader) {
        return ::recvfrom(fd, buf, n, host_flags, reinterpret_cast<sockaddr*>(&from), &from_len);
    }
    std::vector<uint8_t> in(std::min<size_t>(n - icmp::kIpHeader, 65535));
    const ssize_t r = ::recvfrom(fd, in.data(), in.size(), host_flags, reinterpret_cast<sockaddr*>(&from), &from_len);
    const int e = errno;
    if (r >= 0) {
        sockaddr_storage own{};
        socklen_t ol = sizeof(own);
        (void)::getsockname(fd, reinterpret_cast<sockaddr*>(&own), &ol);
        std::lock_guard lock(g_icmp_mtx);
        return static_cast<ssize_t>(icmp::to_darwin(static_cast<uint8_t*>(buf), n, in.data(), static_cast<size_t>(r), g_icmp_ids[fd],
                                                    reinterpret_cast<const sockaddr_in&>(from).sin_addr.s_addr,
                                                    reinterpret_cast<const sockaddr_in&>(own).sin_addr.s_addr));
    }
    errno = e;
    return r;
}

int socket_impl(int domain, int type, int protocol) {
    const int fd = ::socket(af_to_host(domain), type, protocol);
    const int e = errno;
    if (fd < 0) {
        MLR_LOGW(sockjournal::kNetTag, "socket(family %d, %s, proto %d) failed: %s", domain,
                 sockjournal::type_text(type), protocol, sockjournal::err_text(e).c_str());
        errno = e;
        return fail_host();
    }
    const int gfd = guest_fd_adopt(fd);
    if (af_to_host(domain) == AF_INET && type == SOCK_DGRAM && protocol == IPPROTO_ICMP) icmp_socket_made(gfd);
    if (sockjournal::take(gfd, true)) {
        MLR_LOGD(sockjournal::kNetTag, "socket(%s, %s, proto %d) -> fd %d", af_to_host(domain) == AF_INET6 ? "IPv6" :
                 af_to_host(domain) == AF_INET ? "IPv4" : "other family", sockjournal::type_text(type), protocol, gfd);
    }
    return gfd;
}
int connect_impl(int fd, const void* addr, socklen_t len) {
    sockaddr_storage h{};
    const socklen_t hl = sockaddr_to_host(addr, len, h);
    const int r = ::connect(fd, addr ? reinterpret_cast<const sockaddr*>(&h) : nullptr, hl);
    const int e = errno;
    if (sockjournal::take(fd)) {
        MLR_LOGI(sockjournal::kNetTag, "connect(fd %d, %s) -> %s", fd, sockjournal::addr_text(h).c_str(),
                 r == 0 ? "0" : (e == EINPROGRESS ? "in progress (non-blocking)" : sockjournal::err_text(e).c_str()));
    }
    errno = e;
    return r == 0 ? 0 : fail_host();
}
int bind_impl(int fd, const void* addr, socklen_t len) {
    sockaddr_storage h{};
    const socklen_t hl = sockaddr_to_host(addr, len, h);
    const int r = ::bind(fd, addr ? reinterpret_cast<const sockaddr*>(&h) : nullptr, hl);
    const int e = errno;
    if (sockjournal::take(fd)) {
        MLR_LOGD(sockjournal::kNetTag, "bind(fd %d, %s) -> %s", fd, sockjournal::addr_text(h).c_str(),
                 r == 0 ? "0" : sockjournal::err_text(e).c_str());
    }
    errno = e;
    return r == 0 ? 0 : fail_host();
}
ssize_t send_impl(int fd, const void* buf, size_t n, int flags) {
    icmp_sent(fd, buf, n);
    const ssize_t r = ::send(fd, buf, n, msg_flags_to_host(flags) | MSG_NOSIGNAL);
    if (r < 0) {
        const int e = errno;
        if (!sockjournal::would_block(e) && sockjournal::take(fd)) {
            MLR_LOGW(sockjournal::kNetTag, "send(fd %d, %zu bytes) failed: %s", fd, n, sockjournal::err_text(e).c_str());
        }
        errno = e;
        return fail_host();
    }
    return r;
}
ssize_t sendto_impl(int fd, const void* buf, size_t n, int flags, const void* addr, socklen_t len) {
    sockaddr_storage h{};
    const socklen_t hl = addr ? sockaddr_to_host(addr, len, h) : 0;
    icmp_sent(fd, buf, n);
    const ssize_t r = ::sendto(fd, buf, n, msg_flags_to_host(flags) | MSG_NOSIGNAL,
                               addr ? reinterpret_cast<const sockaddr*>(&h) : nullptr, hl);
    const int e = errno;
    if ((r >= 0 || !sockjournal::would_block(e)) && sockjournal::take(fd)) {
        MLR_LOGD(sockjournal::kNetTag, "sendto(fd %d, %zu bytes, %s) -> %s", fd, n,
                 addr ? sockjournal::addr_text(h).c_str() : "connected peer",
                 r >= 0 ? std::to_string(r).c_str() : sockjournal::err_text(e).c_str());
    }
    errno = e;
    return r < 0 ? fail_host() : r;
}
// A close() from another thread ends a blocked recv / accept on macOS; on Linux the call sleeps on. While one of these
// is in a call that may block, darwin_close shuts the socket down first (socket_wait_wake).
struct SocketWait {
    int fd;
    explicit SocketWait(int f) : fd(f) { socket_wait_add(fd, 1); }
    ~SocketWait() {
        const int e = errno;
        socket_wait_add(fd, -1);
        errno = e;
    }
    SocketWait(const SocketWait&) = delete;
    SocketWait& operator=(const SocketWait&) = delete;
};

ssize_t recv_impl(int fd, void* buf, size_t n, int flags) {
    const cold::KernelWrite kernel_write(buf, n);
    const SocketWait wait(fd);
    sockaddr_storage from{};
    socklen_t from_len = sizeof(from);
    const ssize_t r = is_icmp_socket(fd) ? icmp_receive(fd, buf, n, msg_flags_to_host(flags), from, from_len)
                                         : ::recv(fd, buf, n, msg_flags_to_host(flags));
    if (r < 0) {
        const int e = errno;
        if (!sockjournal::would_block(e) && sockjournal::take(fd)) {
            MLR_LOGW(sockjournal::kNetTag, "recv(fd %d) failed: %s", fd, sockjournal::err_text(e).c_str());
        }
        errno = e;
        return fail_host();
    }
    return r;
}
ssize_t recvfrom_impl(int fd, void* buf, size_t n, int flags, void* addr, socklen_t* len) {
    const cold::KernelWrite kernel_write(buf, n);
    sockaddr_storage h{};
    socklen_t hl = sizeof(h);
    const SocketWait wait(fd);
    const ssize_t r = is_icmp_socket(fd)
                          ? icmp_receive(fd, buf, n, msg_flags_to_host(flags), h, hl)
                          : ::recvfrom(fd, buf, n, msg_flags_to_host(flags), reinterpret_cast<sockaddr*>(&h), &hl);
    const int e = errno;
    if ((r >= 0 || !sockjournal::would_block(e)) && sockjournal::take(fd)) {
        MLR_LOGD(sockjournal::kNetTag, "recvfrom(fd %d) -> %s from %s", fd,
                 r >= 0 ? (std::to_string(r) + " bytes").c_str() : sockjournal::err_text(e).c_str(),
                 r >= 0 && hl ? sockjournal::addr_text(h).c_str() : "-");
    }
    errno = e;
    if (r < 0) return fail_host();
    if (addr && len) *len = hl ? sockaddr_to_darwin(h, hl, addr, *len) : 0;
    return r;
}
int accept_impl(int fd, void* addr, socklen_t* len) {
    sockaddr_storage h{};
    socklen_t hl = sizeof(h);
    const SocketWait wait(fd);
    const int c = ::accept(fd, reinterpret_cast<sockaddr*>(&h), &hl);
    if (c < 0) return fail_host();
    // macOS hands the listening socket's O_NONBLOCK on to the new one, Linux does not: a program that counts on it would
    // stand in its first recv.
    if (const int fl = ::fcntl(fd, F_GETFL); fl >= 0 && (fl & O_NONBLOCK)) ::fcntl(c, F_SETFL, fl | O_NONBLOCK);
    if (addr && len) *len = sockaddr_to_darwin(h, hl, addr, *len);
    const int gc = guest_fd_adopt(c);
    if (sockjournal::take(gc, true)) {
        MLR_LOGI(sockjournal::kNetTag, "accept(fd %d) -> fd %d from %s", fd, gc, sockjournal::addr_text(h).c_str());
    }
    return gc;
}

// Darwin struct addrinfo has Bionic's field order (ai_canonname before ai_addr); its addresses are Darwin's.
// Darwin AI_* flags differ from both Bionic and glibc:
//   Darwin: AI_PASSIVE 0x0001, AI_CANONNAME 0x0002, AI_NUMERICHOST 0x0004, AI_ALL 0x0100, AI_ADDRCONFIG 0x0400,
//           AI_V4MAPPED 0x0800, AI_NUMERICSERV 0x1000.
//   glibc:  AI_PASSIVE 0x0001, AI_CANONNAME 0x0002, AI_NUMERICHOST 0x0004, AI_V4MAPPED 0x0008, AI_ALL 0x0010,
//           AI_ADDRCONFIG 0x0020, AI_NUMERICSERV 0x0400.
//   Bionic: AI_PASSIVE 0x0001, AI_CANONNAME 0x0002, AI_NUMERICHOST 0x0004, AI_NUMERICSERV 0x0008,
//           AI_ADDRCONFIG 0x0400 (Bionic refuses AI_V4MAPPED / AI_ALL with EAI_BADFLAGS, so on Android we synthesize
//           IPv4-mapped IPv6 results manually below when the caller asked for AF_INET6 + AI_V4MAPPED).
// Also translate EAI_* return codes back to Darwin's positive BSD numbers (glibc uses negative EAI_* values).
struct DarwinAddrinfo {
    int ai_flags;
    int ai_family;
    int ai_socktype;
    int ai_protocol;
    socklen_t ai_addrlen;
    char* ai_canonname;
    void* ai_addr;
    DarwinAddrinfo* ai_next;
};
constexpr int kDarwinAiAll = 0x0100;
constexpr int kDarwinAiAddrConfig = 0x0400;
constexpr int kDarwinAiV4Mapped = 0x0800;
constexpr int kDarwinAiNumericServ = 0x1000;

int ai_flags_to_host(int f) {
    int h = 0;
    if (f & 0x0001) h |= AI_PASSIVE;
    if (f & 0x0002) h |= AI_CANONNAME;
    if (f & 0x0004) h |= AI_NUMERICHOST;
    if (f & kDarwinAiAddrConfig) h |= AI_ADDRCONFIG;
    if (f & kDarwinAiNumericServ) h |= AI_NUMERICSERV;
#if !defined(__ANDROID__)
    if (f & kDarwinAiV4Mapped) h |= AI_V4MAPPED;
    if (f & kDarwinAiAll) h |= AI_ALL;
#endif
    return h;
}
int eai_to_darwin(int rc) {
    switch (rc) {
        case 0: return 0;
        case EAI_AGAIN: return 2;
        case EAI_BADFLAGS: return 3;
        case EAI_FAIL: return 4;
        case EAI_FAMILY: return 5;
        case EAI_MEMORY: return 6;
#ifdef EAI_NODATA
        case EAI_NODATA: return 7;
#endif
        case EAI_NONAME: return 8;
        case EAI_SERVICE: return 9;
        case EAI_SOCKTYPE: return 10;
        case EAI_SYSTEM: return 11;
        case EAI_OVERFLOW: return 14;
        default: return 4;  // EAI_FAIL
    }
}
int getaddrinfo_impl(const char* node, const char* service, const DarwinAddrinfo* hints, DarwinAddrinfo** res) {
    if (!res) return 4;  // Darwin EAI_FAIL
    *res = nullptr;
    const bool want_v4mapped = hints && hints->ai_family == 30 && (hints->ai_flags & kDarwinAiV4Mapped);
    const bool want_all = hints && (hints->ai_flags & kDarwinAiAll);
    addrinfo hh{};
    if (hints) {
        hh.ai_flags = ai_flags_to_host(hints->ai_flags);
        hh.ai_family = af_to_host(hints->ai_family);
        hh.ai_socktype = hints->ai_socktype;
        hh.ai_protocol = hints->ai_protocol;
    }
    addrinfo* host = nullptr;
    int rc = ::getaddrinfo(node, service, hints ? &hh : nullptr, &host);
#if defined(__ANDROID__)
    // Bionic rejects AI_V4MAPPED/AI_ALL; synthesize ::ffff:a.b.c.d from an AF_INET lookup when AF_INET6 failed or AI_ALL.
    addrinfo* host4 = nullptr;
    if (want_v4mapped && (rc != 0 || want_all)) {
        addrinfo hh4 = hh;
        hh4.ai_family = AF_INET;
        if (::getaddrinfo(node, service, &hh4, &host4) == 0 && host4) {
            if (rc != 0) rc = 0;
        }
    }
#else
    (void)want_v4mapped;
    (void)want_all;
    addrinfo* host4 = nullptr;
#endif
    if (rc != 0) {
        if (rc == EAI_SYSTEM) set_err(linux_errno_to_darwin(errno));
        return eai_to_darwin(rc);
    }
    DarwinAddrinfo** tail = res;
    auto append_list = [&](const addrinfo* list, bool map_v4_to_v6) {
        for (const addrinfo* a = list; a; a = a->ai_next) {
            if (!a->ai_addr || a->ai_addrlen < 2) continue;
            const size_t cn = a->ai_canonname ? std::strlen(a->ai_canonname) + 1 : 0;
            auto* block = static_cast<uint8_t*>(std::calloc(1, sizeof(DarwinAddrinfo) + sizeof(sockaddr_storage) + cn));
            if (!block) break;
            auto* d = reinterpret_cast<DarwinAddrinfo*>(block);
            d->ai_flags = hints ? hints->ai_flags : 0;
            d->ai_socktype = a->ai_socktype;
            d->ai_protocol = a->ai_protocol;
            sockaddr_storage h{};
            socklen_t hl = 0;
            if (map_v4_to_v6 && a->ai_family == AF_INET && a->ai_addrlen >= sizeof(sockaddr_in)) {
                const auto* s4 = reinterpret_cast<const sockaddr_in*>(a->ai_addr);
                auto* s6 = reinterpret_cast<sockaddr_in6*>(&h);
                s6->sin6_family = AF_INET6;
                s6->sin6_port = s4->sin_port;
                s6->sin6_addr.s6_addr[10] = 0xff;
                s6->sin6_addr.s6_addr[11] = 0xff;
                std::memcpy(&s6->sin6_addr.s6_addr[12], &s4->sin_addr, 4);
                hl = sizeof(sockaddr_in6);
                d->ai_family = 30;  // Darwin AF_INET6
            } else {
                hl = std::min<socklen_t>(a->ai_addrlen, sizeof(h));
                std::memcpy(&h, a->ai_addr, hl);
                d->ai_family = af_to_darwin(a->ai_family);
            }
            d->ai_addr = block + sizeof(DarwinAddrinfo);
            d->ai_addrlen = sockaddr_to_darwin(h, hl, d->ai_addr, sizeof(sockaddr_storage));
            if (cn) {
                d->ai_canonname = reinterpret_cast<char*>(block + sizeof(DarwinAddrinfo) + sizeof(sockaddr_storage));
                std::memcpy(d->ai_canonname, a->ai_canonname, cn);
            }
            *tail = d;
            tail = &d->ai_next;
        }
    };
    append_list(host, false);
    if (host4) append_list(host4, true);
    if (host) ::freeaddrinfo(host);
    if (host4) ::freeaddrinfo(host4);
    return *res ? 0 : 8;  // Darwin EAI_NONAME
}
void freeaddrinfo_impl(DarwinAddrinfo* p) {
    while (p) {
        DarwinAddrinfo* next = p->ai_next;
        std::free(p);
        p = next;
    }
}

// --- getifaddrs: Darwin struct ifaddrs (same field order), sockaddrs with sa_len, AF_INET6 30, link-layer entries as
// AF_LINK (18) sockaddr_dl with an if_data record, IFF_MULTICAST 0x8000 (Linux 0x1000).
struct DarwinIfaddrs {
    DarwinIfaddrs* ifa_next;
    char* ifa_name;
    uint32_t ifa_flags;
    void* ifa_addr;
    void* ifa_netmask;
    void* ifa_dst;  // ifa_dstaddr / ifa_broadaddr (a macro name in Bionic's ifaddrs.h)
    void* ifa_data_;
};

size_t darwin_sockaddr_size(const sockaddr* sa) {
    if (!sa) return 0;
    switch (sa->sa_family) {
        case AF_INET: return sizeof(sockaddr_in);
        case AF_INET6: return sizeof(sockaddr_in6);
        case AF_PACKET: {
            const auto* ll = reinterpret_cast<const sockaddr_ll*>(sa);
            return 8 + std::max<size_t>(12, IFNAMSIZ + ll->sll_halen);
        }
        default: return 0;
    }
}
// Writes the Darwin form of `sa` at `out` (darwin_sockaddr_size bytes).
void put_darwin_sockaddr(const sockaddr* sa, const char* ifname, uint8_t* out) {
    const size_t n = darwin_sockaddr_size(sa);
    if (sa->sa_family == AF_PACKET) {
        const auto* ll = reinterpret_cast<const sockaddr_ll*>(sa);
        const size_t nlen = std::min<size_t>(std::strlen(ifname), IFNAMSIZ);
        out[0] = static_cast<uint8_t>(n);
        out[1] = 18;  // AF_LINK
        const uint16_t index = static_cast<uint16_t>(ll->sll_ifindex);
        std::memcpy(out + 2, &index, 2);
        out[4] = ll->sll_hatype == 1 ? 6 /* IFT_ETHER */ : ll->sll_hatype == 772 ? 0x18 /* IFT_LOOP */ : 1;
        out[5] = static_cast<uint8_t>(nlen);
        out[6] = ll->sll_halen;
        out[7] = 0;
        std::memcpy(out + 8, ifname, nlen);
        std::memcpy(out + 8 + nlen, ll->sll_addr, ll->sll_halen);
        return;
    }
    std::memcpy(out, sa, n);
    out[0] = static_cast<uint8_t>(n);
    out[1] = static_cast<uint8_t>(af_to_darwin(sa->sa_family));
}
int getifaddrs_impl(DarwinIfaddrs** list) {
    if (!list) {
        set_err(kDarwinEFAULT);
        return -1;
    }
    *list = nullptr;
    ifaddrs* host = nullptr;
    if (::getifaddrs(&host) != 0) return fail_host();
    DarwinIfaddrs** tail = list;
    for (ifaddrs* h = host; h; h = h->ifa_next) {
        const sockaddr* addrs[3] = {h->ifa_addr, h->ifa_netmask, h->ifa_dstaddr};
        if (h->ifa_addr && !darwin_sockaddr_size(h->ifa_addr)) continue;  // a family macOS does not list
        const bool link = h->ifa_addr && h->ifa_addr->sa_family == AF_PACKET;
        size_t total = sizeof(DarwinIfaddrs) + std::strlen(h->ifa_name) + 1 + (link ? sizeof(DarwinIfData) : 0) + 8;
        for (const sockaddr* sa : addrs) total += (darwin_sockaddr_size(sa) + 7) & ~size_t{7};
        auto* block = static_cast<uint8_t*>(std::calloc(1, total));
        if (!block) break;
        auto* d = reinterpret_cast<DarwinIfaddrs*>(block);
        size_t off = sizeof(DarwinIfaddrs);
        void** slots[3] = {&d->ifa_addr, &d->ifa_netmask, &d->ifa_dst};
        for (int i = 0; i < 3; ++i) {
            if (!addrs[i] || !darwin_sockaddr_size(addrs[i])) continue;
            // A link entry's netmask has no meaning on macOS; Linux gives none either.
            put_darwin_sockaddr(addrs[i], h->ifa_name, block + off);
            *slots[i] = block + off;
            off += (darwin_sockaddr_size(addrs[i]) + 7) & ~size_t{7};
        }
        if (link) {
            auto* id = reinterpret_cast<DarwinIfData*>(block + off);
            const auto* ll = reinterpret_cast<const sockaddr_ll*>(h->ifa_addr);
            id->ifi_type = ll->sll_hatype == 1 ? 6 : ll->sll_hatype == 772 ? 0x18 : 1;
            id->ifi_addrlen = ll->sll_halen;
            id->ifi_hdrlen = 14;
            if (const auto* st = static_cast<const rtnl_link_stats*>(h->ifa_data)) {
                id->ifi_ipackets = st->rx_packets;
                id->ifi_opackets = st->tx_packets;
                id->ifi_ibytes = st->rx_bytes;
                id->ifi_obytes = st->tx_bytes;
                id->ifi_ierrors = st->rx_errors;
                id->ifi_oerrors = st->tx_errors;
                id->ifi_iqdrops = st->rx_dropped;
                id->ifi_imcasts = st->multicast;
                id->ifi_collisions = st->collisions;
            }
            d->ifa_data_ = id;
            off += sizeof(DarwinIfData);
        }
        d->ifa_name = reinterpret_cast<char*>(block + off);
        std::strcpy(d->ifa_name, h->ifa_name);
        uint32_t f = h->ifa_flags & 0x3ff;
        if (h->ifa_flags & IFF_MULTICAST) f |= 0x8000;
        d->ifa_flags = f;
        *tail = d;
        tail = &d->ifa_next;
    }
    ::freeifaddrs(host);
    return 0;
}
void freeifaddrs_impl(DarwinIfaddrs* list) {
    while (list) {
        DarwinIfaddrs* next = list->ifa_next;
        std::free(list);
        list = next;
    }
}

// --- termios: Darwin struct termios is 72 bytes (64-bit flag words, 20 control characters, speeds as numbers). A game
// on a phone has no terminal: isatty is false for every descriptor, so the common answer is ENOTTY, as macOS gives for
// a file or a pipe. A real terminal (none exists for an app) would be converted below.
struct DarwinTermios {
    uint64_t c_iflag, c_oflag, c_cflag, c_lflag;
    uint8_t c_cc[20];
    uint8_t pad[4];
    uint64_t c_ispeed, c_ospeed;
};
static_assert(sizeof(DarwinTermios) == 72);
struct FlagPair {
    uint64_t darwin;
    tcflag_t host;
};
constexpr FlagPair kIflags[] = {{0x1, IGNBRK}, {0x2, BRKINT}, {0x4, IGNPAR}, {0x8, PARMRK}, {0x10, INPCK},
                                {0x20, ISTRIP}, {0x40, INLCR}, {0x80, IGNCR}, {0x100, ICRNL}, {0x200, IXON},
                                {0x400, IXOFF}, {0x800, IXANY}, {0x2000, IMAXBEL}, {0x4000, IUTF8}};
constexpr FlagPair kOflags[] = {{0x1, OPOST}, {0x2, ONLCR}, {0x4, TAB3}, {0x10, OCRNL}, {0x20, ONOCR}, {0x40, ONLRET}};
constexpr FlagPair kCflags[] = {{0x400, CSTOPB}, {0x800, CREAD},   {0x1000, PARENB},
                                {0x2000, PARODD}, {0x4000, HUPCL}, {0x8000, CLOCAL}};
constexpr FlagPair kLflags[] = {{0x1, ECHOKE},  {0x2, ECHOE},    {0x4, ECHOK},       {0x8, ECHO},
                                {0x10, ECHONL}, {0x20, ECHOPRT}, {0x40, ECHOCTL},    {0x80, ISIG},
                                {0x100, ICANON}, {0x400, IEXTEN}, {0x400000, TOSTOP}, {0x800000, FLUSHO},
                                {0x20000000, PENDIN}, {0x80000000, NOFLSH}};
// Darwin c_cc index -> Linux c_cc index.
constexpr int kCcMap[][2] = {{0, VEOF},     {1, VEOL},   {2, VEOL2},  {3, VERASE},  {4, VWERASE}, {5, VKILL},
                             {6, VREPRINT}, {8, VINTR},  {9, VQUIT},  {10, VSUSP},  {12, VSTART}, {13, VSTOP},
                             {14, VLNEXT},  {15, VDISCARD}, {16, VMIN}, {17, VTIME}};
constexpr struct {
    speed_t host;
    uint64_t baud;
} kSpeeds[] = {{B0, 0},          {B50, 50},         {B75, 75},         {B110, 110},       {B134, 134},
               {B150, 150},      {B200, 200},       {B300, 300},       {B600, 600},       {B1200, 1200},
               {B1800, 1800},    {B2400, 2400},     {B4800, 4800},     {B9600, 9600},     {B19200, 19200},
               {B38400, 38400},  {B57600, 57600},   {B115200, 115200}, {B230400, 230400}, {B460800, 460800},
               {B921600, 921600}};
uint64_t speed_to_baud(speed_t s) {
    for (const auto& e : kSpeeds) {
        if (e.host == s) return e.baud;
    }
    return 9600;
}
speed_t baud_to_speed(uint64_t b) {
    for (const auto& e : kSpeeds) {
        if (e.baud == b) return e.host;
    }
    return B9600;
}
int tcgetattr_impl(int fd, DarwinTermios* out) {
    termios t{};
    if (::tcgetattr(fd, &t) != 0) return fail_host();
    if (!out) {
        set_err(kDarwinEFAULT);
        return -1;
    }
    std::memset(out, 0, sizeof(*out));
    for (const auto& p : kIflags) if (t.c_iflag & p.host) out->c_iflag |= p.darwin;
    for (const auto& p : kOflags) if ((t.c_oflag & p.host) == p.host) out->c_oflag |= p.darwin;
    for (const auto& p : kCflags) if (t.c_cflag & p.host) out->c_cflag |= p.darwin;
    switch (t.c_cflag & CSIZE) {
        case CS6: out->c_cflag |= 0x100; break;
        case CS7: out->c_cflag |= 0x200; break;
        case CS8: out->c_cflag |= 0x300; break;
        default: break;
    }
    if (t.c_cflag & CRTSCTS) out->c_cflag |= 0x30000;
    for (const auto& p : kLflags) if (t.c_lflag & p.host) out->c_lflag |= p.darwin;
    for (const auto& m : kCcMap) out->c_cc[m[0]] = t.c_cc[m[1]];
    out->c_ispeed = speed_to_baud(cfgetispeed(&t));
    out->c_ospeed = speed_to_baud(cfgetospeed(&t));
    return 0;
}
int tcsetattr_impl(int fd, int action, const DarwinTermios* in) {
    if (!in) {
        set_err(kDarwinEFAULT);
        return -1;
    }
    termios t{};
    if (::tcgetattr(fd, &t) != 0) return fail_host();
    t.c_iflag = t.c_oflag = t.c_lflag = 0;
    t.c_cflag &= ~(CSIZE | CSTOPB | CREAD | PARENB | PARODD | HUPCL | CLOCAL | CRTSCTS);
    for (const auto& p : kIflags) if (in->c_iflag & p.darwin) t.c_iflag |= p.host;
    for (const auto& p : kOflags) if (in->c_oflag & p.darwin) t.c_oflag |= p.host;
    for (const auto& p : kCflags) if (in->c_cflag & p.darwin) t.c_cflag |= p.host;
    const tcflag_t sizes[4] = {CS5, CS6, CS7, CS8};
    t.c_cflag |= sizes[(in->c_cflag >> 8) & 3];
    if (in->c_cflag & 0x30000) t.c_cflag |= CRTSCTS;
    for (const auto& p : kLflags) if (in->c_lflag & p.darwin) t.c_lflag |= p.host;
    for (const auto& m : kCcMap) t.c_cc[m[1]] = in->c_cc[m[0]];
    cfsetispeed(&t, baud_to_speed(in->c_ispeed));
    cfsetospeed(&t, baud_to_speed(in->c_ospeed));
    return ::tcsetattr(fd, action & 3, &t) == 0 ? 0 : fail_host();  // TCSASOFT 0x10 has no Linux meaning
}

// --- setitimer / getitimer: struct itimerval is two Darwin timevals. ITIMER_REAL/VIRTUAL/PROF are 0/1/2 on both.
int setitimer_impl(int which, const DarwinTimeval* nv, DarwinTimeval* ov) {
    itimerval hn{}, ho{};
    if (nv) {
        hn.it_interval = tv_from_darwin(nv[0]);
        hn.it_value = tv_from_darwin(nv[1]);
    }
    if (::setitimer(which, nv ? &hn : nullptr, &ho) != 0) return fail_host();
    if (ov) {
        ov[0] = tv_to_darwin(ho.it_interval);
        ov[1] = tv_to_darwin(ho.it_value);
    }
    return 0;
}
int getitimer_impl(int which, DarwinTimeval* ov) {
    itimerval ho{};
    if (::getitimer(which, &ho) != 0) return fail_host();
    if (ov) {
        ov[0] = tv_to_darwin(ho.it_interval);
        ov[1] = tv_to_darwin(ho.it_value);
    }
    return 0;
}

// --- exec / posix_spawn: the program named is a macOS executable (or a path of the Mac); Android's kernel cannot run a
// Mach-O file. exec replaces the calling program, and the runner does that inside this process (set_exec_handler): a
// small launcher in front of the game (Valheim's Contents/MacOS/load, 0.3.12 log 20261210_205458) ends in one.
// posix_spawn would need a second process beside this one: macOS's own answers for a program that cannot run, ENOENT
// when the path does not exist, else ENOEXEC. LLVM's ExecuteAndWait (libmetalirconverter) reports it to its caller.
int exec_error(const char* path, const char* what, const void* caller) {
    const std::string host = path ? remap_darwin_path(path) : std::string();
    struct stat st {};
    const bool exists = !host.empty() && ::stat(host.c_str(), &st) == 0;
    MLR_LOGW(kTag, "%s('%s') from %s: a macOS program cannot be run on Android -> %s", what, path ? path : "(null)",
             caller_text(caller).c_str(), exists ? "ENOEXEC" : "ENOENT");
    return exists ? kDarwinENOEXEC : kDarwinENOENT;
}
loader::SymbolResolver* g_resolver = nullptr;
ExecPrepareFn g_exec_prepare = nullptr;  // set before the game runs
void (*g_exec_commit)() = nullptr;
bool (*g_exec_possible)(const std::string&) = nullptr;

std::vector<std::string> string_list(char* const* list) {
    std::vector<std::string> out;
    for (; list && *list; ++list) out.emplace_back(*list);
    return out;
}
// True when the runner takes the program: every object made here is gone when this returns, so exec_commit may leave the
// stack without unwinding it. False: errno is set.
[[gnu::noinline]] bool exec_accepted(const char* what, const char* path, char* const* argv, char* const* envp,
                                     bool has_env, const void* caller) {
    if (!path || !*path) {
        set_err(kDarwinENOENT);
        return false;
    }
    if (!g_exec_prepare || !g_exec_commit) {
        set_err(exec_error(path, what, caller));
        return false;
    }
    MLR_LOGI(kTag, "%s('%s') from %s", what, path, caller_text(caller).c_str());
    const int err = g_exec_prepare(remap_darwin_path(path), string_list(argv), string_list(envp), has_env);
    if (err != 0) set_err(err);
    return err == 0;
}
// execl's arguments as one array: arg0, then the stack's up to the null pointer. `after` = what follows that pointer.
[[gnu::noinline]] bool execl_accepted(const char* what, const char* path, const char* arg0, char* const* stack,
                                      bool with_env, const void* caller) {
    std::vector<char*> argv;
    char* const* after = stack;
    if (arg0) {
        argv.push_back(const_cast<char*>(arg0));
        while (*after) argv.push_back(*after++);
        ++after;
    }
    argv.push_back(nullptr);
    char* const* envp = with_env ? *reinterpret_cast<char* const* const*>(after) : nullptr;
    return exec_accepted(what, path, argv.data(), envp, with_env, caller);
}

// --- exec in the child's part of a fork (fork_in_place.hpp): the way a Mac program starts another one beside itself.
// The program is handed to the runner as posix_spawn's is (spawn_program), and the child's part is over: fork returns
// in the parent. A program the runner does not take is exec's error, and the child's part goes on to its own _exit.
[[gnu::noinline]] int spawn_from_list(const char* path, const char* arg0, char* const* stack, bool search, const void* caller) {
    std::vector<char*> argv;
    if (arg0) {
        argv.push_back(const_cast<char*>(arg0));
        for (char* const* a = stack; *a; ++a) argv.push_back(*a);
    }
    argv.push_back(nullptr);
    return spawn_program(nullptr, path, argv.data(), search, caller);
}
// Nothing with a destructor is alive when the child's part ends: fork_in_place::end_child leaves without unwinding.
int exec_in_fork_child(const char* what, const char* path, int err) {
    if (err != 0) {
        MLR_LOGW(kTag, "%s('%s') in the child's part of fork: the program is not started (Darwin errno %d), the call "
                 "returns -1 as a failed exec does", what, path ? path : "(null)", err);
        set_err(err);
        return -1;
    }
    MLR_LOGI(kTag, "%s('%s') in the child's part of fork: taken as the start of that program; the child's part ends "
             "here and fork returns in the parent", what, path ? path : "(null)");
    fork_in_place::end_child(true);
}

int execv_impl(const char* path, char* const* argv) {
    if (fork_in_place::in_child())
        return exec_in_fork_child("execv", path, spawn_program(nullptr, path, argv, false, __builtin_return_address(0)));
    if (exec_accepted("execv", path, argv, nullptr, false, __builtin_return_address(0))) g_exec_commit();
    return -1;
}
int execvp_impl(const char* path, char* const* argv) {
    if (fork_in_place::in_child())
        return exec_in_fork_child("execvp", path, spawn_program(nullptr, path, argv, true, __builtin_return_address(0)));
    if (exec_accepted("execvp", path, argv, nullptr, false, __builtin_return_address(0))) g_exec_commit();
    return -1;
}
int execve_impl(const char* path, char* const* argv, char* const* envp) {
    if (fork_in_place::in_child())
        return exec_in_fork_child("execve", path, spawn_program(nullptr, path, argv, false, __builtin_return_address(0), envp));
    if (exec_accepted("execve", path, argv, envp, true, __builtin_return_address(0))) g_exec_commit();
    return -1;
}
}  // namespace
extern "C" int mlr_execl_stk(const char* path, const char* arg0, char* const* stack) {
    if (fork_in_place::in_child())
        return exec_in_fork_child("execl", path, spawn_from_list(path, arg0, stack, true, __builtin_return_address(0)));
    if (execl_accepted("execl", path, arg0, stack, false, __builtin_return_address(0))) g_exec_commit();
    return -1;
}
extern "C" int mlr_execle_stk(const char* path, const char* arg0, char* const* stack) {
    if (fork_in_place::in_child())
        return exec_in_fork_child("execle", path, spawn_from_list(path, arg0, stack, false, __builtin_return_address(0)));
    if (execl_accepted("execle", path, arg0, stack, true, __builtin_return_address(0))) g_exec_commit();
    return -1;
}
void set_exec_handler(ExecPrepareFn prepare, void (*commit)(), bool (*possible)(const std::string& path)) {
    g_exec_prepare = prepare;
    g_exec_commit = commit;
    g_exec_possible = possible;
}
namespace {
SpawnFn g_spawn = nullptr;
std::atomic<int> g_spawned_pid{70000};  // numbers given out for programs started this way (no real process)
}  // namespace
void set_spawn_handler(SpawnFn spawn) { g_spawn = spawn; }

// --- small programs of a Mac -----------------------------------------------------------------------------------------
// Some games ask the system who it is by running `uname` or `sw_vers` and reading what they print. ScourgeBringer
// (0.6.63) looks for its files in Contents/Resources only when uname says Darwin; .NET found Android's own
// /system/bin/uname in PATH, which could not be started here (and would have said Linux). They are answered in place:
// the text goes where the child's standard output goes, and wait() finds a child that has ended with 0.
std::optional<std::string> mac_tool_output(const std::string& path, const std::vector<std::string>& args) {
    const size_t slash = path.rfind('/');
    const std::string dir = slash == std::string::npos ? "" : path.substr(0, slash);
    const std::string tool = slash == std::string::npos ? path : path.substr(slash + 1);
    static constexpr const char* kFolders[] = {"", "/usr/bin", "/bin", "/usr/sbin", "/sbin", "/system/bin"};
    if (std::none_of(std::begin(kFolders), std::end(kFolders), [&](const char* f) { return dir == f; })) return std::nullopt;
    std::vector<std::string> options(args.begin() + (args.empty() ? 0 : 1), args.end());
    if (tool == "uname") {
        std::vector<char> n(5 * 256);
        uname_impl(n.data());
        std::string letters;
        for (const std::string& o : options) {
            if (o.size() < 2 || o[0] != '-') return std::nullopt;
            letters += o.substr(1);
        }
        if (letters.empty()) letters = "s";
        if (letters.find('a') != std::string::npos) letters = "snrvm";
        std::string out;
        // The order is uname's own, whatever order the options came in.
        for (const auto& [letter, field] : {std::pair{'s', 0}, {'n', 1}, {'r', 2}, {'v', 3}, {'m', 4}, {'p', 5}}) {
            if (letters.find(letter) == std::string::npos) continue;
            out += (out.empty() ? "" : " ") + (field == 5 ? std::string(x86::active() ? "i386" : "arm") : std::string(&n[field * 256]));
        }
        return out + "\n";
    }
    if (tool == "sw_vers") {
        std::string option = options.empty() ? "" : options[0];
        if (option.rfind("--", 0) == 0) option.erase(0, 1);
        if (option.empty()) return "ProductName:\t\tmacOS\nProductVersion:\t\t15.5\nBuildVersion:\t\t24F74\n";
        if (option == "-productName") return "macOS\n";
        if (option == "-productVersion") return "15.5\n";
        if (option == "-buildVersion") return "24F74\n";
        return std::nullopt;
    }
    if (tool == "arch" && options.empty()) return x86::active() ? "i386\n" : "arm64\n";
    return std::nullopt;
}

namespace {
// Children that ended in place, until the parent has waited for them. The status is wait()'s (the exit code << 8).
struct EndedChild {
    int pid;
    int status;
};
std::mutex g_children_mtx;
std::vector<EndedChild> g_children;
// The child `pid` (0 or less: any), or pid 0. Taken off the list unless `keep`.
EndedChild ended_child(int pid, bool keep) {
    std::lock_guard lock(g_children_mtx);
    const auto it = std::find_if(g_children.begin(), g_children.end(), [&](const EndedChild& c) { return pid <= 0 || c.pid == pid; });
    if (it == g_children.end()) return {0, 0};
    const EndedChild found = *it;
    if (!keep) g_children.erase(it);
    return found;
}

// The program that takes this one's place when it has nothing left to do (start_waiting_program). The game's main thread's.
struct WaitingProgram {
    std::atomic<int> pid{0};  // 0: none
    std::string path, cwd;
    std::vector<std::string> argv, env;
    bool has_env = false;
    int fds[3] = {-1, -1, -1};
    std::chrono::steady_clock::time_point since;
};
WaitingProgram& waiting_program() {
    static auto* p = new WaitingProgram;
    return *p;
}

// Whether an image of the program was linked with a library that windows and pictures are made with.
bool program_has_windows() {
    using Count = uint32_t (*)();
    using Header = const uint8_t* (*)(uint32_t);
    static const auto count = reinterpret_cast<Count>(g_resolver ? g_resolver->find("", "__dyld_image_count") : nullptr);
    static const auto header = reinterpret_cast<Header>(g_resolver ? g_resolver->find("", "__dyld_get_image_header") : nullptr);
    if (!count || !header) return true;
    for (uint32_t i = 0; i < count(); ++i) {
        const uint8_t* const mh = header(i);
        if (!mh) continue;
        uint32_t ncmds;
        std::memcpy(&ncmds, mh + 16, 4);
        const uint8_t* p = mh + 32;
        for (uint32_t k = 0; k < ncmds; ++k) {
            uint32_t cmd, size;
            std::memcpy(&cmd, p, 4);
            std::memcpy(&size, p + 4, 4);
            if (cmd == 0xc || cmd == 0x80000018 || cmd == 0x8000001f || cmd == 0x80000023) {
                uint32_t name_off;
                std::memcpy(&name_off, p + 8, 4);
                const std::string install(reinterpret_cast<const char*>(p + name_off));
                const std::string leaf = install.substr(install.rfind('/') + 1);
                for (const char* const w : {"AppKit", "Cocoa", "Carbon", "Metal", "OpenGL", "QuartzCore", "SwiftUI"}) {
                    if (leaf == w) return true;
                }
            }
            p += size;
        }
    }
    return false;
}

// Takes the program for later; false: it cannot take this one's place.
bool keep_waiting_program(int pid, const std::string& path, const std::vector<std::string>& argv, char* const* envp, const int* fds) {
    WaitingProgram& w = waiting_program();
    if (!g_exec_prepare || !g_exec_possible || w.pid.load() != 0 || !on_game_main_thread() || program_has_windows()) return false;
    for (int i = 0; fds && i < 3; ++i) {
        struct stat st {};
        if (fds[i] >= 0 && ::fstat(fds[i], &st) == 0 && (S_ISFIFO(st.st_mode) || S_ISSOCK(st.st_mode))) {
            MLR_LOGI(kTag, "'%s' would write to the program that starts it: they cannot run one after the other", path.c_str());
            return false;
        }
    }
    if (!g_exec_possible(path)) return false;
    char cwd[4096];
    w.path = path;
    w.cwd = fork_in_place::in_child() && fork_in_place::state().cwd[0] ? fork_in_place::state().cwd
            : ::getcwd(cwd, sizeof(cwd))                               ? cwd
                                                                       : "";
    w.argv = argv;
    w.env = string_list(envp);
    w.has_env = envp != nullptr;
    for (int i = 0; i < 3; ++i) w.fds[i] = fds && fds[i] >= 0 ? ::fcntl(fds[i], F_DUPFD_CLOEXEC, 3) : -1;
    w.since = std::chrono::steady_clock::now();
    w.pid = pid;
    MLR_LOGI(kTag, "'%s' takes the place of the program that starts it, once that one only waits for it or ends (child %d)",
             path.c_str(), pid);
    return true;
}

// The program `pid` (0 or less: any) is due. True: exec_commit() is to be called, with nothing of ours left on the stack.
[[gnu::noinline]] bool waiting_program_accepted(int pid) {
    WaitingProgram& w = waiting_program();
    const int child = w.pid.load();
    if (child == 0 || (pid > 0 && pid != child) || !on_game_main_thread()) return false;
    w.pid = 0;
    if (!w.cwd.empty()) [[maybe_unused]] const int moved = ::chdir(w.cwd.c_str());
    const int err = g_exec_prepare(w.path, std::move(w.argv), std::move(w.env), w.has_env);
    for (int i = 0; i < 3; ++i) {
        if (w.fds[i] < 0) continue;
        if (err == 0) ::dup2(w.fds[i], i);
        ::close(w.fds[i]);
        w.fds[i] = -1;
    }
    if (err == 0) return true;
    std::lock_guard lock(g_children_mtx);
    g_children.push_back({child, 127 << 8});  // what a shell says of a program that could not be started
    return false;
}

// wait() for a program that has not begun: 0 with WNOHANG while the caller may still have other things to do.
bool still_to_begin(int pid, int options) {
    WaitingProgram& w = waiting_program();
    const int child = w.pid.load();
    if (child == 0 || (pid > 0 && pid != child) || ended_child(pid, true).pid != 0) return false;
    if ((options & 1) != 0 && std::chrono::steady_clock::now() - w.since < std::chrono::seconds(1)) return true;
    if (waiting_program_accepted(pid)) g_exec_commit();
    return false;
}

int waitpid_impl(int pid, int* status, int options) {
    if (still_to_begin(pid, options)) return 0;
    const EndedChild c = ended_child(pid, false);
    if (c.pid == 0) {
        set_err(kDarwinECHILD);
        return -1;
    }
    if (status) *status = c.status;
    return c.pid;
}
// waitid(idtype, id, info, options): P_PID is 1; WNOWAIT 0x20 leaves the child to be waited for again.
struct ChildInfo {  // the begin of macOS's siginfo_t; the host's headers have macros for its names
    int32_t signo, error, code, pid;
    uint32_t uid;
    int32_t status;
};
int waitid_impl(int idtype, uint32_t id, ChildInfo* info, int options) {
    if (still_to_begin(idtype == 1 ? static_cast<int>(id) : 0, options)) {
        if (info) *info = {};
        return 0;
    }
    const EndedChild c = ended_child(idtype == 1 ? static_cast<int>(id) : 0, (options & 0x20) != 0);
    if (c.pid == 0) {
        set_err(kDarwinECHILD);
        return -1;
    }
    if (info) *info = {20 /* SIGCHLD */, 0, 1 /* CLD_EXITED */, c.pid, ::getuid(), c.status >> 8};
    return 0;
}
// posix_spawn's file actions: only what becomes of descriptors 0 - 2 matters here.
struct SpawnFiles {
    int fds[3] = {-1, -1, -1};
};
int spawn_files_init_impl(SpawnFiles** files) {
    if (!files) return kDarwinEINVAL;
    *files = new SpawnFiles();
    return 0;
}
int spawn_files_destroy_impl(SpawnFiles** files) {
    if (!files) return kDarwinEINVAL;
    delete *files;
    *files = nullptr;
    return 0;
}
int spawn_files_dup2_impl(SpawnFiles** files, int from, int to) {
    if (!files || !*files) return kDarwinEINVAL;
    int(&fds)[3] = (*files)->fds;
    if (to >= 0 && to < 3) fds[to] = from >= 0 && from < 3 && fds[from] >= 0 ? fds[from] : from;
    return 0;
}
// Runs one of the programs above for the child `pid`; false: it is none of them.
bool run_mac_tool(int pid, const char* path, const std::vector<std::string>& args, int out_fd) {
    const std::optional<std::string> text = mac_tool_output(path, args);
    if (!text) return false;
    std::string line = *text;
    for (char& c : line) c = c == '\n' || c == '\t' ? ' ' : c;
    MLR_LOGI(kTag, "'%s' (%zu argument(s)) is answered by the runtime: %s-> fd %d; child %d has ended with 0", path,
             args.size() - 1, line.c_str(), out_fd, pid);
    if (out_fd >= 0) [[maybe_unused]] const ssize_t n = ::write(out_fd, text->data(), text->size());
    std::lock_guard lock(g_children_mtx);
    g_children.push_back({pid, 0});
    return true;
}
}  // namespace

void start_waiting_program() {
    if (waiting_program_accepted(0)) g_exec_commit();
}

int spawn_program(pid_t* pid, const char* path, char* const* argv, bool search, const void* caller, char* const* envp,
                  const int* fds) {
    if (pid) *pid = 0;
    if (!path || !*path) return kDarwinENOENT;
    std::vector<std::string> args = string_list(argv);
    if (args.empty()) args.emplace_back(path);
    if (fork_in_place::in_child()) {
        const fork_in_place::State& child = fork_in_place::state();
        if (run_mac_tool(child.child_pid, path, args, child.fds[1])) return 0;
    }
    std::string text;
    for (const std::string& a : args) text += (text.empty() ? "" : " ") + a;
    // `open` (/usr/bin/open, or found in PATH by posix_spawnp) is Launch Services' tool: the handler reads its arguments.
    const char* slash = std::strrchr(path, '/');
    const bool open_tool = std::strcmp(path, "/usr/bin/open") == 0 || (search && !slash && std::strcmp(path, "open") == 0);
    std::string host = open_tool ? std::string("open") : remap_darwin_path(path);
    if (!open_tool && host[0] != '/' && fork_in_place::in_child() && fork_in_place::state().cwd[0]) {
        host = std::string(fork_in_place::state().cwd) + "/" + host;
    }
    // A program that asks for a Linux desktop's tools wants to know whether this is one: with any other error Slay the Spire's
    // launcher takes the Mac for Linux.
    if (search && !slash) {
        for (const char* const tool : {"lsb_release", "xdg-open", "xdg-user-dir", "zenity", "kdialog", "gsettings", "xrandr", "systemctl"}) {
            if (std::strcmp(path, tool) != 0) continue;
            MLR_LOGI(kTag, "spawn('%s'): no Mac has it (ENOENT)", path);
            return kDarwinENOENT;
        }
    }
    if (!g_spawn) {
        MLR_LOGW(kTag, "spawn('%s': %s) from %s: no runner to take it", path, text.c_str(), caller_text(caller).c_str());
        return exec_error(path, "posix_spawn", caller);
    }
    MLR_LOGI(kTag, "spawn('%s': %s) from %s", path, text.c_str(), caller_text(caller).c_str());
    int err = g_spawn(host, args);
    if (err == 0) {
        if (pid) *pid = g_spawned_pid.fetch_add(1, std::memory_order_relaxed);
    } else if (err == kDarwinENOEXEC && !open_tool) {
        const bool forked = fork_in_place::in_child();
        const int child = forked ? fork_in_place::state().child_pid : g_spawned_pid.fetch_add(1, std::memory_order_relaxed);
        if (keep_waiting_program(child, host, args, envp, forked ? fork_in_place::state().fds : fds)) {
            err = 0;
            if (pid) *pid = child;
        }
    }
    return err;
}

// --- fork / vfork ---------------------------------------------------------------------------------------------------
// No second process: the child's part of the caller runs first, in this thread, up to its exec or _exit, then fork
// returns again with the child's pid (fork_in_place.hpp says why and how). The Long Dark 2.61 starts its WINTERMUTE
// build with fork + exec (ExternalProcess.RunCommand; 0.3.63 log 20261213_162927: "fork: no child processes: -1
// (ENOSYS)", and the game quit with nothing started).
// A child's part that starts nothing makes the fork a failed one: -1, as every fork was before 0.3.64. Valheim's Mono
// runs /bin/ln this way (System.Diagnostics.Process); with a pid it would wait for a process that does not exist.
bool in_fork_child() { return fork_in_place::in_child(); }

void end_fork_child_on_exit(const char* what, int code) {
    if (!fork_in_place::in_child()) return;
    MLR_LOGI(kTag, "%s(%d) in the child's part of fork: the child ends without having started a program", what, code);
    machlator::flush_log();  // a program that asks another one to show its error may end itself next
    fork_in_place::end_child(false);
}

namespace {
int fork_impl() {
    const int pid = g_spawned_pid.fetch_add(1, std::memory_order_relaxed);
    MLR_LOGI(kTag, "fork() from %s: no second process here - the child's part of the caller runs first, in this thread, "
             "up to its exec or _exit; then fork returns %d in the parent", caller_text(__builtin_return_address(0)).c_str(), pid);
    if (fork_in_place::state().tid.load(std::memory_order_relaxed) == 0) x86::keep_for_parent();
    const int r = fork_in_place::begin(pid);
    if (r != 0 && r != fork_in_place::kNotPossible) x86::back_to_parent();
    if (r < 0) {
        if (r == fork_in_place::kNothingStarted) {
            MLR_LOGI(kTag, "fork(): no program was started, so there is no child: -1 (EAGAIN) in the parent");
        } else {
            MLR_LOGW(kTag, "fork(): not possible now (another fork is in its child's part, or the caller's frames "
                     "cannot be followed): -1 (EAGAIN)");
        }
        set_err(35);  // EAGAIN
        return -1;
    }
    if (r > 0) {
        MLR_LOGI(kTag, "fork(): the child's part has ended; the caller goes on as the parent of %d", r);
        if (ended_child(r, true).pid != 0) ::raise(SIGCHLD);  // a program answered in place: its end is news to the parent
    }
    return r;
}
// setsid() in the child's part is the child making a session of its own: nothing to do for a program that is started
// by the launcher. Anywhere else the process is a group leader already, which is macOS's EPERM.
int setsid_impl() {
    if (fork_in_place::in_child()) return fork_in_place::state().child_pid;
    set_err(1);  // EPERM
    return -1;
}

// One of the runtime's own small programs, started with posix_spawn.
bool spawn_mac_tool(pid_t* pid, const char* path, SpawnFiles* const* files, char* const* argv) {
    if (!path || !*path) return false;
    std::vector<std::string> args = string_list(argv);
    if (args.empty()) args.emplace_back(path);
    const int child = g_spawned_pid.fetch_add(1, std::memory_order_relaxed);
    if (!run_mac_tool(child, path, args, files && *files ? (*files)->fds[1] : -1)) return false;
    if (pid) *pid = child;
    ::raise(SIGCHLD);
    return true;
}
int posix_spawn_impl(pid_t* pid, const char* path, SpawnFiles* const* files, const void*, char* const* argv, char* const* envp) {
    if (spawn_mac_tool(pid, path, files, argv)) return 0;
    return spawn_program(pid, path, argv, false, __builtin_return_address(0), envp, files && *files ? (*files)->fds : nullptr);
}
int posix_spawnp_impl(pid_t* pid, const char* path, SpawnFiles* const* files, const void*, char* const* argv, char* const* envp) {
    if (spawn_mac_tool(pid, path, files, argv)) return 0;
    return spawn_program(pid, path, argv, true, __builtin_return_address(0), envp, files && *files ? (*files)->fds : nullptr);
}

// --- NSVersionOfLinkTimeLibrary(name): the current_version of the library the main executable was linked with, from
// its LC_LOAD_DYLIB commands; -1 when it was not linked with it (dyld's rule: the install name's leaf equals the name,
// or is "lib<name>" followed by '.' or '_').
int32_t ns_version_of_link_time_library(const char* name) {
    if (!name || !g_resolver) return -1;
    using GetHeader = const void* (*)(uint32_t);
    static const auto get_header =
        reinterpret_cast<GetHeader>(g_resolver->resolve("libSystem.B.dylib", "__dyld_get_image_header", true));
    const auto* mh = get_header ? static_cast<const uint8_t*>(get_header(0)) : nullptr;
    if (!mh) return -1;
    uint32_t ncmds;
    std::memcpy(&ncmds, mh + 16, 4);
    const uint8_t* p = mh + 32;
    const std::string want = name, lib = "lib" + want;
    for (uint32_t i = 0; i < ncmds; ++i) {
        uint32_t cmd, size;
        std::memcpy(&cmd, p, 4);
        std::memcpy(&size, p + 4, 4);
        if (cmd == 0xc || cmd == 0x80000018 || cmd == 0x8000001f || cmd == 0x80000023) {
            uint32_t name_off, current;
            std::memcpy(&name_off, p + 8, 4);
            std::memcpy(&current, p + 16, 4);
            std::string install(reinterpret_cast<const char*>(p + name_off));
            const std::string leaf = install.substr(install.rfind('/') + 1);
            const bool match = leaf == want || (leaf.size() > lib.size() && leaf.compare(0, lib.size(), lib) == 0 &&
                                                (leaf[lib.size()] == '.' || leaf[lib.size()] == '_'));
            if (match) return static_cast<int32_t>(current);
        }
        p += size;
    }
    return -1;
}

}  // namespace

const SystemLocale& system_locale() {
    static const SystemLocale s_locale = [] {
        SystemLocale l;
        const char* env = std::getenv("MACHLATOR_LOCALE");
        std::string tag = (env && *env) ? env : "en-US";
        // BCP 47: language[-script][-REGION][-...]
        std::vector<std::string> parts;
        for (size_t s = 0; s <= tag.size();) {
            const size_t e = tag.find_first_of("-_", s);
            parts.push_back(tag.substr(s, e == std::string::npos ? std::string::npos : e - s));
            if (e == std::string::npos) break;
            s = e + 1;
        }
        l.language = parts.empty() || parts[0].empty() ? "en" : parts[0];
        for (size_t i = 1; i < parts.size(); ++i) {
            const std::string& p = parts[i];
            if (p.size() == 2 && std::isalpha(static_cast<unsigned char>(p[0]))) {
                l.country = p;
                for (char& c : l.country) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
                break;
            }
        }
        if (l.country.empty()) l.country = l.language == "en" ? "US" : "";
        l.identifier = l.country.empty() ? l.language : l.language + "_" + l.country;
        l.tag = l.country.empty() ? l.language : l.language + "-" + l.country;
        static const std::unordered_map<std::string, std::pair<const char*, const char*>> kCurrency = {
            {"US", {"USD", "$"}},   {"RU", {"RUB", "₽"}}, {"GB", {"GBP", "£"}}, {"JP", {"JPY", "¥"}},
            {"CN", {"CNY", "¥"}}, {"KR", {"KRW", "₩"}}, {"BR", {"BRL", "R$"}}, {"PL", {"PLN", "zł"}},
            {"UA", {"UAH", "₴"}}, {"TR", {"TRY", "₺"}}, {"IN", {"INR", "₹"}}, {"CA", {"CAD", "$"}},
            {"AU", {"AUD", "$"}},   {"MX", {"MXN", "$"}},      {"KZ", {"KZT", "₸"}}, {"BY", {"BYN", "Br"}},
            {"CH", {"CHF", "CHF"}}, {"SE", {"SEK", "kr"}},     {"NO", {"NOK", "kr"}},     {"DK", {"DKK", "kr"}},
            {"CZ", {"CZK", "Kč"}}, {"TW", {"TWD", "$"}},  {"HK", {"HKD", "$"}},
        };
        static const std::unordered_set<std::string> kEuro = {"DE", "FR", "ES", "IT", "NL", "BE", "AT", "PT", "FI",
                                                              "IE", "GR", "SK", "SI", "LT", "LV", "EE", "LU", "MT", "CY"};
        if (auto it = kCurrency.find(l.country); it != kCurrency.end()) {
            l.currency = it->second.first;
            l.currency_symbol = it->second.second;
        } else if (kEuro.count(l.country)) {
            l.currency = "EUR";
            l.currency_symbol = "€";
        } else {
            l.currency = "USD";
            l.currency_symbol = "$";
        }
        const std::string& lang = l.language;
        const bool dot = lang == "en" || lang == "ja" || lang == "zh" || lang == "ko" || lang == "th" || lang == "he";
        l.decimal_separator = dot ? "." : ",";
        if (dot) l.grouping_separator = ",";
        else if (lang == "ru" || lang == "uk" || lang == "fr" || lang == "pl" || lang == "cs" || lang == "sv" ||
                 lang == "nb" || lang == "fi" || lang == "kk" || lang == "be") l.grouping_separator = " ";
        else l.grouping_separator = ".";
        l.metric = !(l.country == "US" || l.country == "LR" || l.country == "MM");
        MLR_LOGI(kTag, "System locale: '%s' -> %s (language %s, region %s, currency %s)", tag.c_str(),
                 l.identifier.c_str(), l.language.c_str(), l.country.c_str(), l.currency.c_str());
        return l;
    }();
    return s_locale;
}

void set_thread_stack_override(void* lo, size_t size) {
    const pthread_t self = pthread_self();
    std::lock_guard lock(g_stack_override_mtx);
    for (auto it = g_stack_overrides.begin(); it != g_stack_overrides.end(); ++it) {
        if (pthread_equal(it->thread, self)) {
            g_stack_overrides.erase(it);
            break;
        }
    }
    if (lo) g_stack_overrides.push_back({self, static_cast<uint8_t*>(lo), size});
    MLR_LOGI(kTag, "Thread %d: stack for pthread_get_stackaddr_np / _stacksize_np %s %p..%p", static_cast<int>(gettid()),
             lo ? "is now the runtime's" : "is the thread's own again", lo,
             lo ? static_cast<void*>(static_cast<uint8_t*>(lo) + size) : nullptr);
}

// --- POSIX asynchronous reads (aio_*) -------------------------------------------------------------------------------
// Bionic has none. Assassin's Creed Shadows' file streaming queues its reads with aio_read, waits in aio_suspend, polls
// aio_error (EINPROGRESS = 36) and takes the result with aio_return (2026-12-18); unresolved, every read "finished"
// with 0 bytes at once. Here a few worker threads do the reads with darwin_pread (the runtime's own read path: short
// and failed reads are completed and logged as for the game's other reads), in the order they were queued.
// Darwin's struct aiocb (80 bytes): fildes@0 (int), offset@8, buf@16, nbytes@24, reqprio@32, sigevent@40 (32 bytes:
// notify@40, signo@44, value@48, function@56, attributes@64), lio_opcode@72 (LIO_READ 1, LIO_WRITE 2).
extern "C" ssize_t darwin_pread(int fd, void* buf, size_t n, off_t off);
extern "C" ssize_t darwin_pwrite(int fd, const void* buf, size_t n, off_t off);
namespace {
constexpr int kDarwinEInProgress = 36, kDarwinEAgain = 35, kDarwinEInval = 22, kDarwinECanceled = 89;
struct AioState {
    bool done = false;
    bool started = false;
    int err = 0;
    ssize_t ret = 0;
};
struct AioQueue {
    std::mutex mtx;
    std::condition_variable work_cv, done_cv;
    std::unordered_map<const void*, AioState> state;
    std::deque<std::pair<const void*, bool>> queue;  // the request and whether it writes
    int threads = 0;
};
AioQueue& aio() {
    static AioQueue* q = new AioQueue;  // never destroyed: workers may still run at exit
    return *q;
}
void aio_worker() {
    pthread_setname_np(pthread_self(), "mlr-aio");
    AioQueue& q = aio();
    for (;;) {
        std::pair<const void*, bool> job;
        {
            std::unique_lock lock(q.mtx);
            q.work_cv.wait(lock, [&] { return !q.queue.empty(); });
            job = q.queue.front();
            q.queue.pop_front();
            auto it = q.state.find(job.first);
            if (it == q.state.end() || it->second.done) continue;  // cancelled meanwhile
            it->second.started = true;
        }
        const auto* cb = static_cast<const uint8_t*>(job.first);
        int fd;
        int64_t off;
        void* buf;
        uint64_t n;
        std::memcpy(&fd, cb, 4);
        std::memcpy(&off, cb + 8, 8);
        std::memcpy(&buf, cb + 16, 8);
        std::memcpy(&n, cb + 24, 8);
        const ssize_t r = job.second ? darwin_pwrite(fd, buf, n, off) : darwin_pread(fd, buf, n, off);
        const int err = r < 0 ? *darwin_errno_ptr() : 0;
        {
            std::lock_guard lock(q.mtx);
            auto it = q.state.find(job.first);
            if (it != q.state.end()) {
                it->second.done = true;
                it->second.ret = r;
                it->second.err = err;
            }
        }
        q.done_cv.notify_all();
    }
}
int aio_queue_request(void* cb, bool write) {
    if (!cb) {
        set_err(kDarwinEInval);
        return -1;
    }
    int notify = 0;
    std::memcpy(&notify, static_cast<const uint8_t*>(cb) + 40, 4);
    if (notify != 0) {
        static std::atomic<bool> s_logged{false};
        if (!s_logged.exchange(true)) {
            MLR_LOGW(kTag, "aio_%s: completion notice %d (SIGEV_SIGNAL 1 / SIGEV_THREAD 3) is not sent; the game has to poll "
                     "with aio_error / aio_suspend", write ? "write" : "read", notify);
        }
    }
    AioQueue& q = aio();
    {
        std::lock_guard lock(q.mtx);
        q.state[cb] = AioState{};
        q.queue.emplace_back(cb, write);
        if (q.threads < 4) {
            // Up to four readers, started as the requests come.
            ++q.threads;
            std::thread(&aio_worker).detach();
            if (q.threads == 1) MLR_LOGI(kTag, "aio: reads queued by the game run on up to 4 threads 'mlr-aio'");
        }
    }
    q.work_cv.notify_one();
    return 0;
}
// A thread that does nothing but ask (the Chrome engine's file queue does while a read runs) would keep a core busy for the
// whole read: after a run of questions without a pause between them each further one sleeps for a moment, or until a request
// is done. One question a frame never waits.
int aio_error_impl(const void* cb) {
    using Clock = std::chrono::steady_clock;
    static thread_local struct {
        const void* cb = nullptr;
        int run = 0;
        Clock::time_point last{};
    } t_asked;
    AioQueue& q = aio();
    std::unique_lock lock(q.mtx);
    auto it = q.state.find(cb);
    if (it != q.state.end() && !it->second.done) {
        const auto now = Clock::now();
        const bool again = t_asked.cb == cb && now - t_asked.last < std::chrono::microseconds(10);
        t_asked.cb = cb;
        t_asked.run = again ? t_asked.run + 1 : 0;
        if (t_asked.run > 64) {
            q.done_cv.wait_for(lock, std::chrono::microseconds(200));
            it = q.state.find(cb);
        }
        t_asked.last = Clock::now();
    }
    if (it == q.state.end()) {
        set_err(kDarwinEInval);
        return -1;
    }
    return it->second.done ? it->second.err : kDarwinEInProgress;
}
ssize_t aio_return_impl(void* cb) {
    AioQueue& q = aio();
    std::lock_guard lock(q.mtx);
    auto it = q.state.find(cb);
    if (it == q.state.end() || !it->second.done) {
        set_err(kDarwinEInval);
        return -1;
    }
    const AioState s = it->second;
    q.state.erase(it);
    if (s.ret < 0) set_err(s.err);
    return s.ret;
}
// aio_suspend(list, n, timeout): returns when one of the listed requests is done (or not known: nothing to wait for).
int aio_suspend_impl(const void* const* list, int n, const timespec* timeout) {
    AioQueue& q = aio();
    auto any_done = [&] {
        for (int i = 0; i < n; ++i) {
            if (!list[i]) continue;
            auto it = q.state.find(list[i]);
            if (it == q.state.end() || it->second.done) return true;
        }
        return false;
    };
    std::unique_lock lock(q.mtx);
    if (!list || n <= 0) return 0;
    if (!timeout) {
        q.done_cv.wait(lock, any_done);
        return 0;
    }
    const auto limit = std::chrono::seconds(timeout->tv_sec) + std::chrono::nanoseconds(timeout->tv_nsec);
    if (q.done_cv.wait_for(lock, limit, any_done)) return 0;
    set_err(kDarwinEAgain);
    return -1;
}
// aio_cancel(fd, cb): requests not started yet are cancelled (ECANCELED); one being read is left to finish.
int aio_cancel_impl(int fd, void* cb) {
    AioQueue& q = aio();
    int cancelled = 0, running = 0;
    {
        std::lock_guard lock(q.mtx);
        for (auto& [req, st] : q.state) {
            if (st.done) continue;
            int req_fd;
            std::memcpy(&req_fd, req, 4);
            if (cb ? req != cb : req_fd != fd) continue;
            if (st.started) {
                ++running;
            } else {
                st.done = true;
                st.ret = -1;
                st.err = kDarwinECanceled;
                ++cancelled;
            }
        }
    }
    q.done_cv.notify_all();
    return running ? 0x4 /*AIO_NOTCANCELED*/ : cancelled ? 0x2 /*AIO_CANCELED*/ : 0x1 /*AIO_ALLDONE*/;
}

// processor_cpu_load_info for each core: user, system, idle, nice ticks (100 per second). /proc/stat when it can be
// read (Android keeps it from apps since 8.0); otherwise every core idle since boot, which tells the game "no load".
int host_processor_info_impl(uint32_t, int flavor, uint32_t* out_count, uint32_t** out_info, uint32_t* out_info_count) {
    constexpr int kProcessorCpuLoadInfo = 2;
    if (flavor != kProcessorCpuLoadInfo || !out_count || !out_info || !out_info_count) return kKernInvalidArgument;
    const int ncpu = static_cast<int>(sysconf(_SC_NPROCESSORS_CONF)) > 0 ? static_cast<int>(sysconf(_SC_NPROCESSORS_CONF)) : 1;
    const size_t bytes = static_cast<size_t>(ncpu) * 4 * sizeof(uint32_t);
    void* mem = ::mmap(nullptr, (bytes + 4095) & ~size_t{4095}, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) return kKernFailure;
    auto* info = static_cast<uint32_t*>(mem);
    bool from_proc = false;
    if (FILE* f = std::fopen("/proc/stat", "re")) {
        char line[256];
        while (std::fgets(line, sizeof(line), f)) {
            int cpu = -1;
            unsigned long long user = 0, nice = 0, sys_t = 0, idle = 0;
            if (std::sscanf(line, "cpu%d %llu %llu %llu %llu", &cpu, &user, &nice, &sys_t, &idle) == 5 && cpu >= 0 &&
                cpu < ncpu) {
                info[cpu * 4 + 0] = static_cast<uint32_t>(user);
                info[cpu * 4 + 1] = static_cast<uint32_t>(sys_t);
                info[cpu * 4 + 2] = static_cast<uint32_t>(idle);
                info[cpu * 4 + 3] = static_cast<uint32_t>(nice);
                from_proc = true;
            }
        }
        std::fclose(f);
    }
    if (!from_proc) {
        timespec up{};
        clock_gettime(CLOCK_BOOTTIME, &up);
        const auto ticks = static_cast<uint32_t>(up.tv_sec * 100 + up.tv_nsec / 10000000);
        for (int c = 0; c < ncpu; ++c) info[c * 4 + 2] = ticks;
    }
    static std::atomic<bool> s_logged{false};
    if (!s_logged.exchange(true)) {
        MLR_LOGI(kTag, "host_processor_info(PROCESSOR_CPU_LOAD_INFO): %d cores, %s", ncpu,
                 from_proc ? "from /proc/stat" : "/proc/stat closed to apps: every core told idle");
    }
    *out_count = static_cast<uint32_t>(ncpu);
    *out_info = info;  // the caller frees it with vm_deallocate
    *out_info_count = static_cast<uint32_t>(ncpu * 4);
    return kKernSuccess;
}

// connectx(socket, endpoints, associd, flags, iov, iovcnt, len, connid): a connect to the endpoints' destination; no
// data is sent with it (*len = 0, the caller sends it afterwards). sa_endpoints_t: srcif@0, srcaddr@8, srcaddrlen@16,
// dstaddr@24, dstaddrlen@32.
int connectx_impl(int fd, const void* eps, uint32_t, uint32_t, const void*, uint32_t, size_t* len, uint32_t* connid) {
    if (len) *len = 0;
    if (connid) *connid = 0;
    if (!eps) {
        set_err(kDarwinEInval);
        return -1;
    }
    const auto* e = static_cast<const uint8_t*>(eps);
    const void* dst;
    uint32_t dst_len;
    std::memcpy(&dst, e + 24, 8);
    std::memcpy(&dst_len, e + 32, 4);
    return connect_impl(fd, dst, static_cast<socklen_t>(dst_len));
}
}  // namespace

void register_libsystem_ext(loader::SymbolResolver& resolver) {
    g_resolver = &resolver;
    g_game_main = pthread_self();
    darwin_qos_note_main_thread();
    auto reg = [&](const char* lib, const char* name, auto fn) {
        resolver.register_host_library_symbol(lib, name, ::machlator::x86::host_fn(fn));
    };
    const char* sys = "libSystem.B.dylib";

    // Named semaphores
    reg(sys, "_sem_open", &mlr_darwin_sem_open);
    reg(sys, "_sem_close", &sem_close_impl);
    reg(sys, "_sem_unlink", &sem_unlink_impl);
    reg(sys, "_sem_post", &sem_post_impl);
    reg(sys, "_sem_wait", &sem_wait_impl);
    reg(sys, "_sem_trywait", &sem_trywait_impl);
    reg(sys, "_sem_init", +[](void*, int, unsigned) -> int { return sem_unsupported(nullptr); });
    reg(sys, "_sem_destroy", &sem_unsupported);
    reg(sys, "_sem_getvalue", +[](void*, int*) -> int { return sem_unsupported(nullptr); });

    // Contexts
    reg(sys, "_getcontext", &mlr_darwin_getcontext);
    reg(sys, "_setcontext", &mlr_darwin_setcontext);
    reg(sys, "_swapcontext", &mlr_darwin_swapcontext);
    reg(sys, "_makecontext", &mlr_darwin_makecontext);

    // Mach threads
    reg(sys, "_mach_thread_self", +[]() -> uint32_t { return port_of(pthread_self()); });
    reg(sys, "_pthread_mach_thread_np", +[](pthread_t t) -> uint32_t { return port_of(t); });
    reg(sys, "_pthread_from_mach_thread_np", +[](uint32_t port) -> pthread_t {
        if (port == static_cast<uint32_t>(gettid())) return guest_pthread_self();
        pthread_t host = 0;
        {
            std::lock_guard lock(g_port_mtx);
            auto it = g_pthread_by_port.find(port);
            if (it != g_pthread_by_port.end()) host = it->second;
        }
        return host ? guest_of_host(host) : 0;
    });
    reg(sys, "_thread_suspend", +[](uint32_t t) -> int { return mach_thread_suspend(t); });
    reg(sys, "_thread_resume", +[](uint32_t t) -> int { return mach_thread_resume(t); });
    reg(sys, "_thread_get_state", +[](uint32_t t, int flavor, uint32_t* state, uint32_t* count) -> int {
        return mach_thread_get_state(t, flavor, state, count);
    });
    reg(sys, "_thread_set_state", +[](uint32_t t, int flavor, const uint32_t* state, uint32_t count) -> int {
        return mach_thread_set_state(t, flavor, state, count);
    });
    reg(sys, "_thread_abort", +[](uint32_t t) -> int { return mach_thread_abort(t, false); });
    reg(sys, "_thread_abort_safely", +[](uint32_t t) -> int { return mach_thread_abort(t, true); });
    reg(sys, "_thread_info", &mach_thread_info);
    reg(sys, "_pthread_create_suspended_np", &pthread_create_suspended);
    // Asynchronous reads (see aio_queue_request).
    reg(sys, "_aio_read", +[](void* cb) -> int { return aio_queue_request(cb, false); });
    reg(sys, "_aio_write", +[](void* cb) -> int { return aio_queue_request(cb, true); });
    reg(sys, "_aio_error", &aio_error_impl);
    reg(sys, "_aio_return", &aio_return_impl);
    reg(sys, "_aio_suspend", &aio_suspend_impl);
    reg(sys, "_aio_cancel", &aio_cancel_impl);
    reg(sys, "_host_processor_info", &host_processor_info_impl);
    reg(sys, "_connectx", &connectx_impl);
    // libSystem calls of WebKit's WTF / JavaScriptCore (Ultralight, in Assassin's Creed Shadows 2026-12-18).
    reg(sys, "_memmem", +[](const void* h, size_t hl, const void* n, size_t nl) -> void* {
        return memmem(h, hl, n, nl);
    });
    reg(sys, "_memset_pattern8", +[](void* dst, const void* pattern, size_t len) {
        fill_pattern(dst, pattern, 8, len);
    });
    // mincore: Darwin's vector holds one char per page like Linux's (MINCORE_INCORE = 1 is the same bit).
    reg(sys, "_mincore", +[](void* addr, size_t len, char* vec) -> int {
        const int r = mincore(addr, len, reinterpret_cast<unsigned char*>(vec));
        if (r != 0) set_err(linux_errno_to_darwin(errno));
        return r;
    });
    // thread_switch(thread, option, time): with SWITCH_OPTION_WAIT 2 and OSLOCK_WAIT 5 (milliseconds) or
    // DISPATCH_CONTENTION 3 (microseconds) the thread sleeps that long, with the others it gives way, as sched_yield.
    // Spin locks call it between their tries.
    reg(sys, "_thread_switch", +[](uint32_t, int option, uint32_t time) -> int {
        const uint64_t ns = option == 2 || option == 5 ? time * 1'000'000ull : option == 3 ? time * 1'000ull : 0;
        if (ns == 0) return darwin_sched_yield();  // 0 = KERN_SUCCESS
        const timespec ts{static_cast<time_t>(ns / 1'000'000'000), static_cast<long>(ns % 1'000'000'000)};
        ::nanosleep(&ts, nullptr);
        return kKernSuccess;
    });
    reg(sys, "_mach_approximate_time", +[]() -> uint64_t {
        timespec ts{};
        clock_gettime(CLOCK_MONOTONIC_COARSE, &ts);
        // mach_absolute_time's units here are nanoseconds (mach_timebase_info 1/1).
        return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
    });
    // mach_error(text, code): the text and what the code means, to stderr. In the log here.
    reg(sys, "_mach_error", +[](const char* text, int code) { MLR_LOGW(kTag, "mach_error: %s (0x%x)", text ? text : "", code); });
    reg(sys, "_mach_error_string", +[](int kr) -> const char* {
        switch (kr) {
            case 0: return "(os/kern) successful";
            case 1: return "(os/kern) invalid address";
            case 2: return "(os/kern) protection failure";
            case 3: return "(os/kern) no space available";
            case 4: return "(os/kern) invalid argument";
            case 5: return "(os/kern) failure";
            case 15: return "(os/kern) invalid name";
            case 46: return "(os/kern) not supported";
            default: return "(os/kern) unknown error code";
        }
    });
    // Called from the event handler of a MACH_RECV source, which never fires here (darwin_dispatch.cpp).
    reg(sys, "_mach_msg_server_once", +[](void*, uint32_t, uint32_t, int) -> int {
        return 0x10004003;  // MACH_RCV_TIMED_OUT
    });
    // getsegmentdata(mh, segname, &size): the segment's address in memory (its vmaddr moved by the image's slide).
    // getsectiondata(mh, segname, sectname, &size): the same for a section.
    reg(sys, "_getsegmentdata", +[](const uint8_t* mh, const char* seg, unsigned long* size) -> uint8_t* {
        return mapped_part(mh, seg, nullptr, size);
    });
    reg(sys, "_getsectiondata", +[](const uint8_t* mh, const char* seg, const char* sect, unsigned long* size) -> uint8_t* {
        if (size) *size = 0;
        return sect ? mapped_part(mh, seg, sect, size) : nullptr;
    });
    // _dyld_find_unwind_sections(address, &sections): the unwind tables of the image an address is in, and the keyed
    // pointers of the process (keymgr): what an unwinder linked into the program itself finds its frames with. Without them
    // the first C++ exception of such a program ended it (ScourgeBringer, 2026-12-29).
    struct UnwindSections {
        const void* header;
        const void* dwarf;
        uint64_t dwarf_size;
        const void* compact;
        uint64_t compact_size;
    };
    reg(sys, "__dyld_find_unwind_sections", +[](const void* address, UnwindSections* out) -> bool {
        Dl_info image{};
        if (!out || !image_of_address(address, &image)) return false;
        const auto* header = static_cast<const uint8_t*>(image.dli_fbase);
        unsigned long dwarf = 0, compact = 0;
        UnwindSections found{};
        found.header = header;
        found.dwarf = mapped_part(header, "__TEXT", "__eh_frame", &dwarf);
        found.compact = mapped_part(header, "__TEXT", "__unwind_info", &compact);
        found.dwarf_size = dwarf;
        found.compact_size = compact;
        *out = found;
        return true;
    });
    reg(sys, "__keymgr_get_and_lock_processwide_ptr", +[](uint32_t key) -> void* { return keyed(key).lock(); });
    reg(sys, "__keymgr_get_and_lock_processwide_ptr_2", +[](uint32_t key, void** out) -> int {
        void* const p = keyed(key).lock();
        if (out) *out = p;
        return 0;
    });
    reg(sys, "__keymgr_set_and_unlock_processwide_ptr", +[](uint32_t key, void* p) -> int {
        keyed(key).ptr = p;
        keyed(key).mtx.unlock();
        return 0;
    });
    reg(sys, "__keymgr_unlock_processwide_ptr", +[](uint32_t key) -> int {
        keyed(key).mtx.unlock();
        return 0;
    });
    // getipnodebyname(name, family, flags, &error), an answer of its own that freehostent gives back
    reg(sys, "_getipnodebyname", &ip_node_by_name);
    reg(sys, "_freehostent", +[](hostent* h) { std::free(h); });
    // What a crash reporter in the game asks of the process (Assassin's Creed Shadows, 2026-12-18). Unresolved, each
    // returned 0 = KERN_SUCCESS with its outputs left unset. Refused instead: the reporter has nothing to inspect.
    reg(sys, "_pid_for_task", +[](uint32_t, int* pid) -> int {
        if (pid) *pid = getpid();
        return kKernSuccess;
    });
    reg(sys, "_mach_vm_read", +[](uint32_t, uint64_t, uint64_t, uint64_t* data, uint32_t* count) -> int {
        if (data) *data = 0;
        if (count) *count = 0;
        return kKernFailure;
    });
    reg(sys, "_exc_server", +[](const void*, void*) -> int { return 0; });  // no Mach exception message ever comes
    reg(sys, "_sysctlnametomib", &darwin_sysctlnametomib);
    // Vouchers (QoS / importance tracking that follows work between processes): none here.
    reg(sys, "_voucher_adopt", +[](void*) -> void* { return nullptr; });
    reg(sys, "_os_release", +[](void* obj) {
        if (obj) {
            static std::atomic<bool> s_logged{false};
            if (!s_logged.exchange(true)) {
                MLR_LOGI(kTag, "os_release(%p) from %s: left alone (no OS object of the runtime is released this way)", obj,
                         caller_text(__builtin_return_address(0)).c_str());
            }
        }
    });
    reg(sys, "_os_unfair_recursive_lock_lock_with_options", +[](void* l, uint32_t) {
        rl_lock(static_cast<RecursiveLock*>(l));
    });
    reg(sys, "_os_unfair_recursive_lock_trylock", +[](void* l) -> bool {
        return l && rl_try(static_cast<RecursiveLock*>(l), static_cast<uint32_t>(gettid()));
    });
    reg(sys, "_os_unfair_recursive_lock_unlock", +[](void* l) { rl_unlock(static_cast<RecursiveLock*>(l)); });
    reg(sys, "_os_unfair_recursive_lock_owned", +[](void* l) -> bool {
        return l && (static_cast<RecursiveLock*>(l)->word.load(std::memory_order_relaxed) & ~kRlWaiters) ==
                        static_cast<uint32_t>(gettid());
    });
    // objc's variant: unlocks only when held once (true), otherwise leaves it as it is (false).
    reg(sys, "_os_unfair_recursive_lock_tryunlock4objc", +[](void* l) -> bool {
        auto* rl = static_cast<RecursiveLock*>(l);
        if (!rl || (rl->word.load(std::memory_order_relaxed) & ~kRlWaiters) != static_cast<uint32_t>(gettid()) ||
            rl->count != 0) {
            return false;
        }
        rl_unlock(rl);
        return true;
    });
    // Exception ports: set and accepted; a fault arrives here as a signal (the runtime's handlers), never as a Mach
    // exception message, so the port never receives one -- as on a Mac where no exception happens.
    reg(sys, "_task_set_exception_ports", +[](uint32_t, uint32_t mask, uint32_t port, int behavior, int flavor) -> int {
        MLR_LOGI(kTag, "task_set_exception_ports(mask 0x%x, port 0x%x, behavior %d, flavor %d) from %s: accepted; faults "
                 "are delivered as signals here", mask, port, behavior, flavor,
                 caller_text(__builtin_return_address(0)).c_str());
        return kKernSuccess;
    });
    reg(sys, "_thread_set_exception_ports", +[](uint32_t, uint32_t, uint32_t, int, int) -> int { return kKernSuccess; });

    // pthread *_np
    reg(sys, "_pthread_main_np", +[]() -> int { return on_game_main_thread() ? 1 : 0; });
    // A QoS override of another thread: nothing to raise here (thread_policy.hpp goes by the thread's own class). The
    // token only has to be one.
    reg(sys, "_pthread_override_qos_class_start_np", +[](pthread_t, int, int) -> void* {
        static int s_token;
        return &s_token;
    });
    reg(sys, "_pthread_override_qos_class_end_np", +[](void*) -> int { return 0; });
    // Darwin's stackaddr is the stack's top (highest address); size is the whole stack.
    reg(sys, "_pthread_get_stackaddr_np", +[](pthread_t t) -> void* {
        uint8_t* lo = nullptr;
        size_t size = 0;
        const pthread_t h = t ? guest_to_host(t) : pthread_self();
        if (uintptr_t low = 0, high = 0; h && x86::program_stack(h, &low, &high)) return reinterpret_cast<void*>(high);
        return h && thread_stack(h, &lo, &size) ? lo + size : nullptr;
    });
    reg(sys, "_pthread_get_stacksize_np", +[](pthread_t t) -> size_t {
        uint8_t* lo = nullptr;
        size_t size = 0;
        const pthread_t h = t ? guest_to_host(t) : pthread_self();
        if (uintptr_t low = 0, high = 0; h && x86::program_stack(h, &low, &high)) return high - low;
        return h && thread_stack(h, &lo, &size) ? size : 0;
    });
    reg(sys, "_pthread_attr_set_qos_class_np", &darwin_pthread_attr_set_qos_class_np);
    reg(sys, "_pthread_get_qos_class_np", &darwin_pthread_get_qos_class_np);
    // The thread's scheduling: SCHED_OTHER (1) at 31, the priority of every thread that was given none. A class of service
    // does not change this answer on a Mac. Up to 0.6.60 the main thread had 47 here, the highest there is, and PopcornFX
    // stopped at its own check of it (Legion TD 2, log of 2026-12-29).
    reg(sys, "_pthread_getschedparam", +[](pthread_t, int* policy, int* param) -> int {
        if (policy) *policy = 1;
        if (param) *param = 31;
        return 0;
    });

    // Memory
    reg(sys, "_host_page_size", +[](uint32_t, uint64_t* size) -> int {
        if (!size) return kKernInvalidArgument;
        *size = static_cast<uint64_t>(getpagesize());
        return kKernSuccess;
    });
    reg(sys, "_mach_vm_remap", &mach_vm_remap_impl);
    reg(sys, "_vm_remap", &mach_vm_remap_impl);
    // vm_write(task, address, data, count): into the process itself; memory that cannot be written is an answer here,
    // not a fault.
    const auto vm_write_impl = +[](uint32_t, uint64_t addr, uint64_t data, uint32_t count) -> int {
        // Code an Intel program made is write-protected once it has been translated. A write of ours is taken for the
        // program's own and lifts that; the kernel's would be refused.
        uintptr_t lo = addr, hi = addr + count;
        if (count && (x86::program_rights(addr, 0, &lo, &hi) & PROT_WRITE) && hi >= addr + count) {
            std::memcpy(reinterpret_cast<void*>(addr), reinterpret_cast<const void*>(data), count);
            return kKernSuccess;
        }
        iovec local{reinterpret_cast<void*>(data), count};
        iovec remote{reinterpret_cast<void*>(addr), count};
        return ::process_vm_writev(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(count)
                   ? kKernSuccess
                   : 1 /* KERN_INVALID_ADDRESS */;
    };
    reg(sys, "_vm_write", vm_write_impl);
    reg(sys, "_mach_vm_write", vm_write_impl);
    // A task's role (foreground application ...): the system's business here.
    reg(sys, "_task_policy_set", +[](uint32_t, int, const void*, uint32_t) -> int { return kKernSuccess; });
    // The memory left before iOS ends the process; a Mac has no such limit and answers 0.
    reg(sys, "_os_proc_available_memory", +[]() -> size_t { return 0; });
    // Instructions and cycles of the calling thread: a program may not read them here.
    reg(sys, "_thread_selfcounts", +[](int, void* out, size_t n) -> int {
        if (out) std::memset(out, 0, n);
        set_err(kDarwinENOTSUP);
        return -1;
    });
    // The size malloc would really give: a multiple of 16, as bionic's allocator and Apple's small sizes have it.
    reg(sys, "_malloc_good_size", +[](size_t n) -> size_t { return n == 0 ? 16 : (n + 15) & ~size_t{15}; });
    // mergesort(base, count, size, compare): the stable one of BSD's sorts.
    reg(sys, "_mergesort", +[](void* base, size_t count, size_t width, int (*compare)(const void*, const void*)) -> int {
        if (!base || width == 0 || !compare) {
            set_err(22);  // EINVAL
            return -1;
        }
        auto* const bytes = static_cast<uint8_t*>(base);
        const std::vector<uint8_t> from(bytes, bytes + count * width);
        std::vector<size_t> at(count);
        for (size_t i = 0; i < count; ++i) at[i] = i;
        std::stable_sort(at.begin(), at.end(), [&](size_t a, size_t b) {
            return compare(from.data() + a * width, from.data() + b * width) < 0;
        });
        for (size_t i = 0; i < count; ++i) std::memcpy(bytes + i * width, from.data() + at[i] * width, width);
        return 0;
    });
    // qsort_b / bsearch_b: the comparison is a block (its function at +16 takes the block first).
    reg(sys, "_qsort_b", +[](void* base, size_t count, size_t width, void* block) {
        if (!base || width == 0 || !block || count < 2) return;
        const auto compare = x86::callable(*reinterpret_cast<int (**)(void*, const void*, const void*)>(static_cast<uint8_t*>(block) + 16));
        auto* const bytes = static_cast<uint8_t*>(base);
        const std::vector<uint8_t> from(bytes, bytes + count * width);
        std::vector<size_t> at(count);
        for (size_t i = 0; i < count; ++i) at[i] = i;
        std::stable_sort(at.begin(), at.end(), [&](size_t a, size_t b) {
            return compare(block, from.data() + a * width, from.data() + b * width) < 0;
        });
        for (size_t i = 0; i < count; ++i) std::memcpy(bytes + i * width, from.data() + at[i] * width, width);
    });
    reg(sys, "_bsearch_b", +[](const void* key, const void* base, size_t count, size_t width, void* block) -> const void* {
        if (!base || !block) return nullptr;
        const auto compare = x86::callable(*reinterpret_cast<int (**)(void*, const void*, const void*)>(static_cast<uint8_t*>(block) + 16));
        size_t lo = 0, hi = count;
        while (lo < hi) {
            const size_t mid = lo + (hi - lo) / 2;
            const void* const at = static_cast<const uint8_t*>(base) + mid * width;
            const int c = compare(block, key, at);
            if (c == 0) return at;
            if (c < 0) hi = mid; else lo = mid + 1;
        }
        return nullptr;
    });
    // What thread_policy_set was told is not kept: every thread has the default policy, and that is the answer.
    reg(sys, "_thread_policy_get", +[](uint32_t, uint32_t flavor, int* info, uint32_t* count, int* get_default) -> int {
        if (info && count) std::memset(info, 0, std::min<uint32_t>(*count, 16) * sizeof(int));
        if (info && count && *count >= 1 && flavor == 1 /* THREAD_EXTENDED_POLICY */) info[0] = 1;  // timeshare
        if (get_default) *get_default = 1;
        return kKernSuccess;
    });
    // System notifications by polling: none is registered here (NOTIFY_STATUS_FAILED), as a Mac answers a name it
    // cannot serve.
    reg(sys, "_notify_register_check", +[](const char*, int* token) -> uint32_t {
        if (token) *token = -1;
        return 1000000;
    });
    reg(sys, "_notify_get_state", +[](int, uint64_t* state) -> uint32_t {
        if (state) *state = 0;
        return 1000000;
    });
    reg(sys, "_notify_check", +[](int, int* check) -> uint32_t {
        if (check) *check = 0;
        return 1000000;
    });
    // Folder walk
    reg(sys, "_fts_open", &darwin_fts_open);
    reg(sys, "_fts_read", &darwin_fts_read);
    reg(sys, "_fts_children", &darwin_fts_children);
    reg(sys, "_fts_set", &darwin_fts_set);
    reg(sys, "_fts_close", &darwin_fts_close);
    // Network
    reg(sys, "_getservbyname", &::getservbyname);  // struct servent is the same on both systems
    reg(sys, "_disconnectx", +[](int fd, uint32_t, uint32_t) -> int {
        sockaddr none{};
        none.sa_family = AF_UNSPEC;
        return ::connect(fd, &none, sizeof(none)) == 0 ? 0 : fail_host();
    });
    for (const char* n : {"_htonl", "_ntohl"}) reg(sys, n, +[](uint32_t v) -> uint32_t { return __builtin_bswap32(v); });
    for (const char* n : {"_htons", "_ntohs"}) reg(sys, n, +[](uint16_t v) -> uint16_t { return __builtin_bswap16(v); });
    // Bonjour: no such service here (kDNSServiceErr_ServiceNotRunning), with nothing left unset.
    reg(sys, "_DNSServiceSetDispatchQueue", +[](void*, void*) -> int32_t { return -65563; });
    reg(sys, "_DNSServiceReconfirmRecord", +[](uint32_t, uint32_t, const char*, uint16_t, uint16_t, uint16_t,
                                              const void*) -> int32_t { return -65563; });
    for (const char* n : {"_DNSServiceResolve", "_DNSServiceGetAddrInfo", "_DNSServiceBrowse", "_DNSServiceQueryRecord",
                          "_DNSServiceCreateConnection"}) {
        reg(sys, n, +[](void** ref) -> int32_t {
            if (ref) *ref = nullptr;
            return -65563;
        });
    }
    // mlock is limited by RLIMIT_MEMLOCK on Android (64 KiB for an app): a larger request fails as on a Mac over its
    // limit (EAGAIN / ENOMEM), which callers treat as "not locked".
    reg(sys, "_mlock", +[](const void* a, size_t n) -> int { return ::mlock(a, n) == 0 ? 0 : fail_host(); });
    reg(sys, "_munlock", +[](const void* a, size_t n) -> int { return ::munlock(a, n) == 0 ? 0 : fail_host(); });
    // sys_cache_control(function, start, len): kCacheFunctionPrepareForExecution 1, kCacheFunctionFlushDcache 2.
    reg(sys, "_sys_cache_control", +[](int function, void* start, size_t len) -> int {
        auto* b = static_cast<char*>(start);
        if (function == 1) {
            __builtin___clear_cache(b, b + len);
            return 0;
        }
        if (function == 2) {
            for (uintptr_t p = reinterpret_cast<uintptr_t>(b) & ~uintptr_t{63}; p < reinterpret_cast<uintptr_t>(b) + len; p += 64) {
                __asm__ volatile("dc cvac, %0" : : "r"(p) : "memory");
            }
            __asm__ volatile("dsb ish" : : : "memory");
            return 0;
        }
        return kDarwinENOTSUP;
    });
    reg(sys, "_sys_icache_invalidate", +[](void* start, size_t len) {
        __builtin___clear_cache(static_cast<char*>(start), static_cast<char*>(start) + len);
    });
    // ___clear_cache(begin, end): compiler-rt/libSystem builtin that clang lowers __builtin___clear_cache to.
    // Takes (begin, end) rather than (start, len); without it any guest JIT using the clang builtin runs stale icache.
    reg(sys, "___clear_cache", +[](void* begin, void* end) {
        if (begin && end > begin) __builtin___clear_cache(static_cast<char*>(begin), static_cast<char*>(end));
    });

    // Files
    reg(sys, "_dup", +[](int fd) -> int {
        const int r = guest_fd_adopt(::dup(fd));  // the game's: its close() may close it
        if (r < 0) return fail_host();
        kqueue_note_dup(fd, r);
        vfs::dup_fd(fd, r);  // a network game's file reads through its cache through the copy too
        return r;
    });
    reg(sys, "_fchmod", +[](int fd, mode_t m) -> int { return ::fchmod(fd, m & 07777) == 0 ? 0 : fail_host(); });
    // fchown: an app may not give a file away; macOS refuses a change of owner the same way (EPERM), and the same
    // owner is accepted.
    reg(sys, "_fchown", +[](int fd, uid_t u, gid_t g) -> int { return ::fchown(fd, u, g) == 0 ? 0 : fail_host(); });
    reg(sys, "_chown", +[](const char* path, uid_t u, gid_t g) -> int { return ::chown(path, u, g) == 0 ? 0 : fail_host(); });
    reg(sys, "_fchdir", +[](int fd) -> int { return ::fchdir(fd) == 0 ? 0 : fail_host(); });
    // struct tms is four 64-bit counts on both systems, in ticks of 1/100 s.
    reg(sys, "_times", +[](struct tms* t) -> clock_t {
        const clock_t r = ::times(t);
        if (r == static_cast<clock_t>(-1)) sync_darwin_errno_from_host();
        return r;
    });
    // The log of sign-ins and the list of all processes: empty here.
    reg(sys, "_setutxent", +[]() {});
    reg(sys, "_endutxent", +[]() {});
    reg(sys, "_getutxent", +[]() -> void* { return nullptr; });
    reg(sys, "_proc_listpids", +[](uint32_t, uint32_t, void*, int) -> int { return 0; });
    // proc_listallpids(pids, bytes): the count; without a buffer an estimate that leaves room, as macOS does (.NET asks again for as
    // long as the list fills its array). An app sees only itself.
    reg(sys, "_proc_listallpids", +[](int* pids, int bytes) -> int {
        if (!pids) return 21;
        if (bytes < static_cast<int>(sizeof(int))) return 0;
        pids[0] = getpid();
        return 1;
    });
    reg(sys, "_proc_pid_rusage", &proc_pid_rusage_impl);
    reg(sys, "_setattrlist", &setattrlist_impl);
    reg(sys, "_fsetattrlist", &fsetattrlist_impl);
    // A dispatch queue's thread may get a signal meant for the process: always so here.
    reg(sys, "_dispatch_allow_send_signals", +[](int) -> int { return 0; });
    // The compiler's helpers for complex numbers.
    reg(sys, "___muldc3", &__muldc3);
    reg(sys, "___mulsc3", &__mulsc3);
    reg(sys, "___divdc3", &__divdc3);
    reg(sys, "___divsc3", &__divsc3);
    reg(sys, "_utimes", &utimes_impl);
    reg(sys, "_futimes", &futimes_impl);
    reg(sys, "_futimens", &futimens_impl);
    reg(sys, "_fstatfs", &fstatfs_impl);
    reg(sys, "_isatty", +[](int fd) -> int {
        if (::isatty(fd)) return 1;
        sync_darwin_errno_from_host();
        return 0;
    });
    reg(sys, "_fsctl", &fsctl_impl);
    // What the Mono runtime of FNA games imports beyond the rest (Terraria, 0.4.91 log: each an "UNRESOLVED import",
    // whose stub answers 0; isxdigit was called at once, as Mono reads an assembly's public key token).
    reg(sys, "_getfsstat", &getfsstat_impl);
    // What .NET's runtime for programs built ahead of time (NativeAOT) imports beyond the rest (Hytale, log 184027).
    reg(sys, "_getmntinfo", &getmntinfo_impl);
    reg(sys, "_getgrouplist", &getgrouplist_impl);
    reg(sys, "_getgroups", &getgroups_impl);
    reg(sys, "_getgroups$DARWIN_EXTSN", &getgroups_impl);
    reg(sys, "_setgroups", +[](int, const gid_t*) -> int {
        set_err(1);  // EPERM: only the superuser may
        return -1;
    });
    reg(sys, "_getsid", +[](pid_t pid) -> pid_t {
        const pid_t r = ::getsid(pid);
        return r >= 0 ? r : static_cast<pid_t>(fail_host());
    });
    reg(sys, "_mkstemps", &mkstemps_impl);
    reg(sys, "_getpeereid", &getpeereid_impl);
    reg(sys, "_sendfile", &sendfile_impl);
    reg(sys, "_shm_open", &shm_open_impl);
    reg(sys, "_shm_unlink", &shm_unlink_impl);
    reg(sys, "_lchflags", +[](const char*, uint32_t) -> int { return 0; });  // file flags: as _chflags, accepted
    reg(sys, "_seteuid", +[](uid_t u) -> int {
        if (u == ::geteuid()) return 0;
        set_err(1);  // EPERM
        return -1;
    });
    reg(sys, "___stpcpy_chk", +[](char* d, const char* s, size_t) -> char* { return ::stpcpy(d, s); });
    reg(sys, "___stpncpy_chk", +[](char* d, const char* s, size_t n, size_t) -> char* { return ::stpncpy(d, s, n); });
    reg(sys, "_isascii", +[](int c) -> int { return (c & ~0x7f) == 0; });
    reg(sys, "_isdigit", +[](int c) -> int { return c >= '0' && c <= '9'; });
    reg(sys, "_isxdigit", +[](int c) -> int {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    });
    reg(sys, "_isalpha", +[](int c) -> int { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); });
    reg(sys, "_isalnum", +[](int c) -> int {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    });
    reg(sys, "_isupper", +[](int c) -> int { return c >= 'A' && c <= 'Z'; });
    reg(sys, "_islower", +[](int c) -> int { return c >= 'a' && c <= 'z'; });
    reg(sys, "_isprint", +[](int c) -> int { return c >= 0x20 && c < 0x7f; });
    reg(sys, "_isgraph", +[](int c) -> int { return c > 0x20 && c < 0x7f; });
    reg(sys, "_iscntrl", +[](int c) -> int { return (c >= 0 && c < 0x20) || c == 0x7f; });
    reg(sys, "_ispunct", +[](int c) -> int {
        return c > 0x20 && c < 0x7f && !((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'));
    });
    reg(sys, "_tolower", +[](int c) -> int { return c >= 'A' && c <= 'Z' ? c + 32 : c; });
    reg(sys, "_toupper", +[](int c) -> int { return c >= 'a' && c <= 'z' ? c - 32 : c; });
    {
        const char* const gss = "/System/Library/Frameworks/GSS.framework/Versions/A/GSS";
        for (const char* n : {"_gss_accept_sec_context", "_gss_acquire_cred", "_gss_acquire_cred_with_password",
                              "_gss_display_name", "_gss_display_status", "_gss_import_name", "_gss_indicate_mechs",
                              "_gss_init_sec_context", "_gss_inquire_context", "_gss_unwrap", "_gss_wrap"}) {
            reg(gss, n, &gss_unavailable);
        }
        for (const char* n : {"_gss_delete_sec_context", "_gss_release_buffer", "_gss_release_cred",
                              "_gss_release_name", "_gss_release_oid_set"}) {
            reg(gss, n, &gss_released);
        }
        reg(gss, "_gss_oid_equal", +[](const void* a, const void* b) -> int { return a == b; });
    }
    reg(sys, "_clonefile", &clonefile_impl);
    reg(sys, "_copyfile", &copyfile_impl);
    reg(sys, "_fcopyfile", &fcopyfile_impl);
    reg(sys, "_fopen$DARWIN_EXTSN", &darwin_fopen);
    reg(sys, "_readv", &readv_impl);  // struct iovec is the same on both systems
    reg(sys, "_mkfifo", &mkfifo_impl);
    reg(sys, "_mknod", +[](const char*, uint16_t, int32_t) -> int {
        errno = EPERM;  // as for a user who is not root
        return fail_host();
    });
    reg(sys, "_getxattr", +[](const char* path, const char*, void*, size_t, uint32_t, int) -> ssize_t {
        return no_xattr(path);
    });
    reg(sys, "_removexattr", +[](const char* path, const char*, int) -> int { return no_xattr(path); });
    reg(sys, "_setxattr", +[](const char* path, const char*, const void*, size_t, uint32_t, int) -> int {
        no_xattr(path);  // a file that is not there keeps its own error
        if (*darwin_errno_ptr() == kDarwinENOATTR) set_err(kDarwinENOTSUP);  // as a disk without them answers
        return -1;
    });
    // getattrlistbulk(dirfd, attributes, buffer, size, options): a folder's names and attributes in one call. Not here, and
    // said so (ENOTSUP, a volume that does not have the call): unresolved, its 0 meant "no more entries", so any folder
    // looked empty. readdir is what a program has left. Unity's player links to it.
    reg(sys, "_getattrlistbulk", +[](int, void*, void*, size_t, uint64_t) -> int {
        static std::atomic<bool> s_logged{false};
        if (!s_logged.exchange(true)) {
            MLR_LOGW(kTag, "getattrlistbulk from %s: not available, -1 (ENOTSUP; logged once)",
                     caller_text(__builtin_return_address(0)).c_str());
        }
        set_err(kDarwinENOTSUP);
        return -1;
    });

    // System, users, time
    reg(sys, "_uname", &uname_impl);
    reg(sys, "_confstr", &confstr_impl);
    reg(sys, "_getpwuid", &getpwuid_impl);
    reg(sys, "_getpwuid_r", &getpwuid_r_impl);
    reg(sys, "_getpwnam_r", &getpwnam_r_impl);
    reg(sys, "_getgrgid_r", +[](uint32_t gid, DarwinGroup* gr, char* buf, size_t len, DarwinGroup** res) -> int {
        return group_r(gid, gr, buf, len, res);
    });
    reg(sys, "_getgrnam_r", +[](const char* name, DarwinGroup* gr, char* buf, size_t len, DarwinGroup** res) -> int {
        if (res) *res = nullptr;
        if (!name || std::strcmp(name, "player") != 0) return 0;
        return group_r(getgid(), gr, buf, len, res);
    });
    // getpriority: PRIO_PROCESS / PGRP / USER are 0 / 1 / 2 on both; -1 with errno set only on an error (a nice of -1 is
    // a valid answer, so errno is cleared first, as the caller does).
    reg(sys, "_getpriority", +[](int which, id_t who) -> int {
        if (which > 2) {  // PRIO_DARWIN_THREAD 3, PRIO_DARWIN_PROCESS 4: 0 = not in the background state
            return 0;
        }
        errno = 0;
        const int r = ::getpriority(which, who);
        if (r == -1 && errno) return fail_host();
        return r;
    });
    reg(sys, "_asctime", static_cast<char* (*)(const tm*)>(&::asctime));
    reg(sys, "_ctime", static_cast<char* (*)(const time_t*)>(&::ctime));
    reg(sys, "_alarm", &::alarm);  // SIGALRM is 14 on both
    reg(sys, "_setitimer", &setitimer_impl);
    reg(sys, "_getitimer", &getitimer_impl);
    reg(sys, "_strxfrm_l", +[](char* d, const char* s, size_t n, locale_t loc) -> size_t {
        return loc ? ::strxfrm_l(d, s, n, loc) : ::strxfrm(d, s, n);
    });
    // EAI_* are the BSD numbers in both libraries (1 ADDRFAMILY .. 14 OVERFLOW).
    reg(sys, "_gai_strerror", +[](int code) -> const char* { return ::gai_strerror(code); });
    reg(sys, "_regcomp", &regcomp_impl);
    reg(sys, "_regexec", &::regexec);
    reg(sys, "_regerror", &::regerror);
    reg(sys, "_regfree", &::regfree);
    reg(sys, "_NSVersionOfLinkTimeLibrary", &ns_version_of_link_time_library);
    reg(sys, "_NSVersionOfRunTimeLibrary", &ns_version_of_link_time_library);

    // Network
    reg(sys, "_getifaddrs", &getifaddrs_impl);
    reg(sys, "_freeifaddrs", &freeifaddrs_impl);
    reg(sys, "_if_nametoindex", &darwin_if_nametoindex);
    reg(sys, "_sendmsg", &sendmsg_impl);
    reg(sys, "_recvmsg", &recvmsg_impl);
    reg(sys, "_socket", &socket_impl);
    reg(sys, "_connect", &connect_impl);
    reg(sys, "_bind", &bind_impl);
    reg(sys, "_send", &send_impl);
    reg(sys, "_sendto", &sendto_impl);
    reg(sys, "_recv", &recv_impl);
    reg(sys, "_recvfrom", &recvfrom_impl);
    reg(sys, "_accept", &accept_impl);
    reg(sys, "_getaddrinfo", &getaddrinfo_impl);
    reg(sys, "_freeaddrinfo", &freeaddrinfo_impl);

    // Terminal
    reg(sys, "_tcgetattr", &tcgetattr_impl);
    reg(sys, "_tcsetattr", &tcsetattr_impl);

    // Processes
    reg(sys, "_execv", &execv_impl);
    reg(sys, "_execve", &execve_impl);
    reg(sys, "_execl", &mlr_darwin_execl);
    reg(sys, "_execlp", &mlr_darwin_execl);
    reg(sys, "_execle", &mlr_darwin_execle);
    reg(sys, "_execvp", &execvp_impl);
    reg(sys, "_fork", &fork_impl);
    reg(sys, "_vfork", &fork_impl);
    reg(sys, "_setsid", &setsid_impl);
    reg(sys, "_posix_spawn", &posix_spawn_impl);
    reg(sys, "_posix_spawnp", &posix_spawnp_impl);
    reg(sys, "_posix_spawn_file_actions_init", &spawn_files_init_impl);
    reg(sys, "_posix_spawn_file_actions_destroy", &spawn_files_destroy_impl);
    reg(sys, "_posix_spawn_file_actions_adddup2", &spawn_files_dup2_impl);
    reg(sys, "_waitpid", &waitpid_impl);
    reg(sys, "_waitid", &waitid_impl);
    reg(sys, "_wait", +[](int* status) -> int { return waitpid_impl(-1, status, 0); });
    reg(sys, "_wait3", +[](int* status, int options, void*) -> int { return waitpid_impl(-1, status, options); });
    reg(sys, "_wait4", +[](int pid, int* status, int options, void*) -> int { return waitpid_impl(pid, status, options); });
    reg(sys, "_posix_spawn_file_actions_addopen", +[](void*, int, const char*, int, mode_t) -> int { return 0; });
    reg(sys, "_posix_spawn_file_actions_addclose", +[](void*, int) -> int { return 0; });
    // libproc: which processes have a file open, and what a descriptor of a process is. An app sees only itself here.
    reg(sys, "_proc_listpidspath", +[](uint32_t, uint32_t, const char*, uint32_t, void*, int) -> int {
        SYS_ONCE("proc_listpidspath", "other processes are not visible to an app: none");
        return 0;
    });
    reg(sys, "_proc_pidfdinfo", +[](int, int, int, void*, int) -> int {
        SYS_ONCE("proc_pidfdinfo", "no descriptor information: 0 bytes, ESRCH");
        set_err(kDarwinESRCH);
        return 0;
    });
    // launchd (libsteam_api asks it about the Steam client's port): there is none here, so no message gets an answer.
    reg(sys, "_launch_data_alloc", +[](int type) -> void* { return new LaunchData{type, {}}; });
    reg(sys, "_launch_data_new_string", +[](const char* text) -> void* {
        return new LaunchData{9 /* LAUNCH_DATA_STRING */, text ? text : ""};
    });
    // The dictionary would own what is put in; nobody reads it back, so the value is freed at once.
    reg(sys, "_launch_data_dict_insert", +[](LaunchData* dict, LaunchData* value, const char*) -> bool {
        if (value != dict) delete value;
        return dict != nullptr;
    });
    reg(sys, "_launch_data_free", +[](LaunchData* d) { delete d; });
    reg(sys, "_launch_msg", +[](const LaunchData*) -> void* {
        SYS_ONCE("launch_msg", "there is no launchd here: NULL, ECONNREFUSED");
        set_err(61);
        return nullptr;
    });

    // ncurses (libdxcompiler: LLVM's Process::FileHasColors / terminal width). There is no terminal and no terminfo
    // database for the game: setupterm fails with *errret = 0 ("terminal not found"), which LLVM reads as "no colours".
    const char* nc = "libncurses.5.4.dylib";
    reg(nc, "_setupterm", +[](const char* term, int fd, int* errret) -> int {
        static std::atomic<bool> s_logged{false};
        if (!s_logged.exchange(true)) {
            MLR_LOGI(kTag, "setupterm('%s', fd %d): no terminal here -> ERR, errret 0 (logged once)", term ? term : "",
                     fd);
        }
        if (errret) *errret = 0;
        return -1;  // ERR
    });
    reg(nc, "_tigetnum", +[](const char*) -> int { return -2; });  // no terminal: not a numeric capability
    reg(nc, "_set_curterm", +[](void*) -> void* { return nullptr; });
    reg(nc, "_del_curterm", +[](void*) -> int { return 0; });  // OK

    // libcurl (platform.dylib calls only curl_global_init; the curl it uses is inside libCoherentGTCore).
    reg("libcurl.4.dylib", "_curl_global_init", +[](long flags) -> int {
        MLR_LOGI(kTag, "curl_global_init(0x%lx) -> CURLE_OK", flags);
        return 0;
    });

    // libarchive (libmetalirconverter: MetalLibObjectWriter::writeSources and CreateDepArchiveForModule pack the shader
    // sources / dependencies into a tar.bz2 in memory): darwin_libarchive.cpp.
    reg("libbz2.1.0.dylib", "_BZ2_bzBuffToBuffCompress", &mlr_bz2_buff_to_buff_compress);
    reg("libbz2.1.0.dylib", "_BZ2_bzBuffToBuffDecompress", &mlr_bz2_buff_to_buff_decompress);
    register_expat(resolver);
    const char* la = "libarchive.2.dylib";
    reg(la, "_archive_write_new", &mlr_archive_write_new);
    reg(la, "_archive_write_set_format_pax_restricted", &mlr_archive_write_set_format_pax_restricted);
    reg(la, "_archive_write_add_filter_bzip2", &mlr_archive_write_add_filter_bzip2);
    reg(la, "_archive_write_open_memory", &mlr_archive_write_open_memory);
    reg(la, "_archive_write_open", &mlr_archive_write_open);
    reg(la, "_archive_write_header", &mlr_archive_write_header);
    reg(la, "_archive_write_data", &mlr_archive_write_data);
    reg(la, "_archive_write_close", &mlr_archive_write_close);
    reg(la, "_archive_write_free", &mlr_archive_write_free);
    reg(la, "_archive_error_string", &mlr_archive_error_string);
    reg(la, "_archive_entry_new", &mlr_archive_entry_new);
    reg(la, "_archive_entry_free", &mlr_archive_entry_free);
    reg(la, "_archive_entry_clear", &mlr_archive_entry_clear);
    reg(la, "_archive_entry_set_pathname", &mlr_archive_entry_set_pathname);
    reg(la, "_archive_entry_set_size", &mlr_archive_entry_set_size);
    reg(la, "_archive_entry_set_filetype", &mlr_archive_entry_set_filetype);
    reg(la, "_archive_entry_set_perm", &mlr_archive_entry_set_perm);
    MLR_LOGI(kTag, "libSystem extensions registered (semaphores, Mach threads, contexts, POSIX structure translation)");
}

}  // namespace machlator::darwin
