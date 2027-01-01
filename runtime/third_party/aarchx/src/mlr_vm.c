/*
 * Running guest code on the threads of a process that is not the guest's (see include/ocerz/mlr.h). Takes the place of
 * the original's src/vm.c, which owns its process: signal handlers, signal masks, thread suspension, Wine.
 *
 * Every host thread has one set of guest registers (OcerzCPU) and one guest stack, made the first time it runs guest
 * code. Host code that calls guest code while guest code further out waits for it uses the same ones: the call saves
 * what the outer frame still needs (the registers a function must keep), runs until the guest function returns, and
 * puts it back. Each such call is a Level. Leaving translated code from anywhere (a fault, a long jump) goes to the
 * level's run loop by a jump of our own, which, unlike siglongjmp, costs no system call: the fault handler does not
 * jump at all, it changes where the interrupted thread goes on and returns, so the kernel puts the signal mask and the
 * signal stack back itself.
 */
#define _GNU_SOURCE
#include <stddef.h>
#include "ocerz/types.h"
#include "ocerz/abi.h"
#include "ocerz/cpu.h"
#include "ocerz/flags.h"
#include "ocerz/interp.h"
#include "ocerz/jit.h"
#include "ocerz/leaf.h"
#include "ocerz/mem.h"
#include "ocerz/mlr.h"
#include "ocerz/vm.h"

#include "ocerz/android_compat.h"

#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

/* ---- what src/jit.c and the interpreter read of the original's debugging aids; all off -------------------------------- */

uint64_t ocerz_exc_trap_rip, ocerz_cxa_throw_rip;
uint64_t ocerz_watch_addr, ocerz_watch_len = 8, ocerz_watch_val, ocerz_watch_shadow;
void ocerz_watch_hit(uint64_t gaddr, int size, uint64_t lo, uint64_t hi) { (void)gaddr; (void)size; (void)lo; (void)hi; }
void (*ocerz_engine_invalidate)(uint64_t addr, uint64_t len);
__thread const char *ocerz_internal_thread;
int ocerz_tier_forked;
void ocerz_vm_tier_forked(OcerzVM *vm) { (void)vm; }
void ocerz_recov_dump(FILE *f) { (void)f; }

/* ---- a jump that keeps to the registers --------------------------------------------------------------------------------- */

typedef struct Jump { uint64_t r[24]; } Jump;

__attribute__((naked, noinline, returns_twice)) static int jump_set(Jump *j)
{
    __asm__("stp x18, x19, [x0]\n"
            "stp x20, x21, [x0, #16]\n"
            "stp x22, x23, [x0, #32]\n"
            "stp x24, x25, [x0, #48]\n"
            "stp x26, x27, [x0, #64]\n"
            "stp x28, x29, [x0, #80]\n"
            "mov x9, sp\n"
            "stp x30, x9, [x0, #96]\n"
            "stp d8, d9, [x0, #112]\n"
            "stp d10, d11, [x0, #128]\n"
            "stp d12, d13, [x0, #144]\n"
            "stp d14, d15, [x0, #160]\n"
            "mov w0, #0\n"
            "ret\n");
}

__attribute__((naked, noinline, noreturn)) static void jump_go(const Jump *j, int answer)
{
    __asm__("ldp x18, x19, [x0]\n"
            "ldp x20, x21, [x0, #16]\n"
            "ldp x22, x23, [x0, #32]\n"
            "ldp x24, x25, [x0, #48]\n"
            "ldp x26, x27, [x0, #64]\n"
            "ldp x28, x29, [x0, #80]\n"
            "ldp x30, x9, [x0, #96]\n"
            "ldp d8, d9, [x0, #112]\n"
            "ldp d10, d11, [x0, #128]\n"
            "ldp d12, d13, [x0, #144]\n"
            "ldp d14, d15, [x0, #160]\n"
            "mov sp, x9\n"
            "mov w0, w1\n"
            "ret\n");
}

/* ---- threads and levels -------------------------------------------------------------------------------------------------- */

enum { BACK_RETRY = 1, BACK_ESCAPE = 2, BACK_JUMPED = 3, BACK_FAULT = 4 };

typedef struct Level {
    struct Level *prev;
    OcerzCPU *cpu;
    uint64_t rsp;      /* where the guest's stack pointer is once the function has returned */
    uint64_t save[7];  /* what the outer level's code still needs: kept[] below, and the rest */
    uint64_t rip, jit_fp, cur_rip, slow_op;
    uint64_t jit_mark;
    Jump jump;
} Level;

typedef struct Thread {
    OcerzCPU cpu;
    struct Thread *prev, *next;
    pthread_t thread;
    uint64_t lo, hi;   /* the guest stack */
    void *map;
    size_t map_len;
    uint64_t alt, alt_len;   /* what the program gave sigaltstack */
    void *sig_map;           /* the host's stack for signal handlers, and what was there before */
    stack_t sig_before;
    int tier_timer;          /* tier_watch: the kernel's number of the thread's timer, -1 for none */
} Thread;

/* A handler of the program is translated and run on the stack the kernel calls the host's handler on. The translator
 * wants some 200 KB, bionic gives 32: every thread that runs guest code has this much. */
enum { SIG_STACK = 768 << 10 };

static void signal_stack(Thread *t)
{
    if (sigaltstack(NULL, &t->sig_before) != 0 || (t->sig_before.ss_flags & SS_ONSTACK) ||
        (!(t->sig_before.ss_flags & SS_DISABLE) && t->sig_before.ss_size >= SIG_STACK))
        return;
    char *map = mmap(NULL, SIG_STACK + 0x4000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (map == MAP_FAILED)
        return;
    mprotect(map, 0x4000, PROT_NONE);
    stack_t own = { .ss_sp = map + 0x4000, .ss_size = SIG_STACK };
    if (sigaltstack(&own, NULL) != 0) {
        munmap(map, SIG_STACK + 0x4000);
        return;
    }
    t->sig_map = map;
}

static OcerzVM *g_vm;
static __thread OcerzCPU *t_cpu;
static __thread Thread *t_thread;
static __thread Level *t_level;
static __thread int t_escape;
static __thread struct { int sig, code; uint32_t err; uint64_t addr; } t_fault;
static __thread uint64_t t_rips[32];
static __thread unsigned t_nrips;

static Thread *g_threads;
static pthread_mutex_t g_threads_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_key_t g_key;
static pthread_once_t g_key_once = PTHREAD_ONCE_INIT;

OcerzVM *ocerz_vm_process(void) { return g_vm; }
OcerzCPU *ocerz_vm_current_cpu(void) { return t_cpu; }
uint64_t ocerz_current_guest_rip(void) { return t_cpu ? t_cpu->rip : 0; }
uint64_t ocerz_current_guest_rsp(void) { return t_cpu ? t_cpu->gpr[OCERZ_RSP] : 0; }
uint64_t ocerz_current_guest_gpr(int i) { return t_cpu && i >= 0 && i < 16 ? t_cpu->gpr[i] : 0; }
uint64_t ocerz_current_dbg_ind_src(void) { return t_cpu ? t_cpu->dbg_ind_src : 0; }

unsigned ocerz_vm_riphist(uint64_t *out, unsigned max)
{
    unsigned n = t_nrips < 32 ? t_nrips : 32;
    if (n > max)
        n = max;
    for (unsigned i = 0; i < n; i++)
        out[i] = t_rips[(t_nrips - 1 - i) & 31];
    return n;
}

/* ---- where the program spends its time ----------------------------------------------------------------------------------
 *
 * The second tier (src/jit.c, "two tiers") lays a hot function out again, the words that run next to each other and those
 * that do not elsewhere, once a thread has been found in it. The original asks the Mach kernel where its threads are. Off
 * macOS it only counted backward edges, a million for each look, so what is hot without a loop of its own, or is spread
 * over many functions, stayed as it was first laid out: 85 % of the instructions of a Mono program ran in blocks of which
 * one word in seven is ever executed, 80 % of its time spread over 427 pages of code.
 *
 * Here every thread that runs guest code has a timer on its own CPU clock: a thread that waits costs nothing. Its signal
 * notes where the thread was, if that was translated code, and a thread of our own hands the places to
 * ocerz_jit_tier_feed, the less often the fewer of them are still in the first tier. The handler touches nothing but the
 * ring and the semaphore: no lock, no memory of the thread's own (thread_local allocates on Android).
 */
enum { TIER_RING = 256, TIER_PCS = 8, TIER_LOOK = 64, TIER_SAMPLE_NS = 5000000 };
static struct {
    uintptr_t lo, len;
    int signal;
    uintptr_t ring[TIER_RING];
    unsigned head;
    int told;
    sem_t some;
} g_tier;

static void tier_sample(int sig, siginfo_t *si, void *ctx)
{
    (void)sig;
    (void)si;
    const uintptr_t pc = (uintptr_t)ocerz_uc_pc(OCERZ_MC((ucontext_t *)ctx));
    if (pc - g_tier.lo >= g_tier.len)
        return;
    __atomic_store_n(&g_tier.ring[__atomic_fetch_add(&g_tier.head, 1, __ATOMIC_SEQ_CST) % TIER_RING], pc, __ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&g_tier.told, __ATOMIC_SEQ_CST) && !__atomic_exchange_n(&g_tier.told, 1, __ATOMIC_SEQ_CST)) {
        const int e = errno;
        sem_post(&g_tier.some);
        errno = e;
    }
}

/* how much of the translations is in pages of 2 MB (madvise in ocerz_jit_create), in MiB */
static unsigned huge_mib(void)
{
    unsigned kb = 0, sum = 0;
    unsigned long lo, hi;
    int ours = 0;
    char line[256];
    FILE *f = fopen("/proc/self/smaps", "re");
    while (f && fgets(line, sizeof line, f)) {
        if (sscanf(line, "%lx-%lx ", &lo, &hi) == 2)
            ours = lo - g_tier.lo < g_tier.len;
        else if (ours && sscanf(line, "AnonHugePages: %u kB", &kb) == 1)
            sum += kb;
    }
    if (f)
        fclose(f);
    return sum >> 10;
}

/* a line in the log when much has been laid out since the last one: the first minutes of a run, then rarely */
static void tier_say(void)
{
    static uint64_t said;
    uint64_t s[15];
    ocerz_jit_tier_stats(s);
    if (s[0] < 32 || s[0] < said * 2)
        return;
    said = s[0];
    ocerz_mlr_logf("translated code: %llu hot places laid out again, %llu blocks; %llu samples, "
                   "%llu of them still in the first tier; %u MiB of the translations in pages of 2 MB",
                   (unsigned long long)s[0], (unsigned long long)s[1], (unsigned long long)s[2],
                   (unsigned long long)s[3], huge_mib());
}

static void *tier_main(void *arg)
{
    OcerzVM *vm = arg;
    pthread_setname_np("x86 tier");
    unsigned at = 0, fed = 0, cold = 0;
    useconds_t nap = 8000;
    for (;;) {
        while (sem_wait(&g_tier.some) != 0)
            ;
        usleep(nap);
        __atomic_store_n(&g_tier.told, 0, __ATOMIC_SEQ_CST);
        const unsigned head = __atomic_load_n(&g_tier.head, __ATOMIC_SEQ_CST);
        if (head - at > TIER_RING)
            at = head - TIER_RING;
        while (at != head) {
            const void *pcs[TIER_PCS];
            int n = 0;
            for (; at != head && n < TIER_PCS; at++) {
                const uintptr_t pc = __atomic_exchange_n(&g_tier.ring[at % TIER_RING], (uintptr_t)0, __ATOMIC_SEQ_CST);
                if (pc)
                    pcs[n++] = (const void *)pc;
            }
            if (n)
                cold += (unsigned)ocerz_jit_tier_feed(vm, pcs, n);
            fed += (unsigned)n;
        }
        if (fed >= TIER_LOOK) {
            nap = cold * 8 >= fed ? 8000 : cold ? 40000 : 250000;
            fed = cold = 0;
            tier_say();
        }
    }
    return NULL;
}

static void tier_start(OcerzVM *vm)
{
    uint64_t lo, hi;
    uint32_t frame;
    const char *off = getenv("OCERZ_TIER_SAMPLES");
    if (!ocerz_jit_tier_on() || (off && atoi(off) == 0))
        return;
    ocerz_jit_arena(&lo, &hi, &frame);
    if (hi <= lo || sem_init(&g_tier.some, 0, 0) != 0)
        return;
    g_tier.lo = (uintptr_t)lo;
    g_tier.len = (uintptr_t)(hi - lo);
    /* + 7 to + 10 are the runtime's own (game_runner.cpp, darwin_libsystem_ext.cpp) */
    const int number = SIGRTMIN + 11;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = tier_sample;
    sa.sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK;
    /* Nothing comes in between: the signal that stops a thread reads the program's registers from the place it interrupted,
     * which must not be this handler (thread_suspend, by which a garbage collector finds what a thread holds). */
    sigfillset(&sa.sa_mask);
    pthread_t t;
    if (sigaction(number, &sa, NULL) != 0 || pthread_create(&t, NULL, tier_main, vm) != 0)
        return;
    pthread_detach(t);
    g_tier.signal = number;
}

static void tier_watch(Thread *t)
{
    t->tier_timer = -1;
    if (!g_tier.signal)
        return;
    struct sigevent ev;
    memset(&ev, 0, sizeof ev);
    ev.sigev_notify = SIGEV_THREAD_ID;
    ev.sigev_signo = g_tier.signal;
#if defined(__BIONIC__)
    ev.sigev_notify_thread_id = gettid();
#else
    ev._sigev_un._tid = gettid();
#endif
    int id = -1;
    if (syscall(SYS_timer_create, CLOCK_THREAD_CPUTIME_ID, &ev, &id) != 0)
        return;
    const struct itimerspec every = { { 0, TIER_SAMPLE_NS }, { 0, TIER_SAMPLE_NS } };
    if (syscall(SYS_timer_settime, id, 0, &every, NULL) == 0)
        t->tier_timer = id;
    else
        syscall(SYS_timer_delete, id);
}

int ocerz_vm_init(OcerzVM *vm)
{
    memset(vm, 0, sizeof *vm);
    vm->cpu.vm = vm;
    ocerz_cpu_reset(&vm->cpu);
    vm->jit_enabled = 1;
    return OCERZ_OK;
}

void ocerz_vm_adopt(OcerzVM *vm)
{
    g_vm = vm;
    vm->jit = ocerz_jit_create(vm);
    tier_start(vm);
}

static void thread_end(void *p)
{
    Thread *t = p;
    ocerz_lock(&g_threads_lock);
    if (t->prev)
        t->prev->next = t->next;
    else
        g_threads = t->next;
    if (t->next)
        t->next->prev = t->prev;
    ocerz_unlock(&g_threads_lock);
    t_cpu = NULL;
    t_thread = NULL;
    if (t->tier_timer >= 0)   /* a signal still on its way comes before the call returns */
        syscall(SYS_timer_delete, t->tier_timer);
    if (t->sig_map && sigaltstack(&t->sig_before, NULL) == 0)
        munmap(t->sig_map, SIG_STACK + 0x4000);
    munmap(t->map, t->map_len);
    free(t);
}

static void make_key(void) { pthread_key_create(&g_key, thread_end); }

OcerzCPU *ocerz_thread_attach(OcerzVM *vm)
{
    if (t_cpu)
        return t_cpu;
    if (!vm)
        return NULL;
    pthread_once(&g_key_once, make_key);

    /* A guest stack as large as the thread's own: whoever made the thread chose its size for the code it runs. The
     * thread's block (%gs) is above it. */
    size_t size = 0;
    pthread_attr_t at;
    if (pthread_getattr_np(pthread_self(), &at) == 0) {
        pthread_attr_getstacksize(&at, &size);
        pthread_attr_destroy(&at);
    }
    const size_t page = 0x4000, block = 0x4000;
    if (size < 1u << 20)
        size = 1u << 20;
    if (size > 64u << 20)
        size = 64u << 20;
    size = (size + page - 1) & ~(page - 1);
    const size_t len = page + size + block;
    char *map = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    Thread *t = NULL;
    if (map == MAP_FAILED || posix_memalign((void **)&t, 64, sizeof *t) != 0) {
        if (map != MAP_FAILED)
            munmap(map, len);
        ocerz_mlr_logf("no memory for a thread's guest stack (%zu bytes)", len);
        return NULL;
    }
    mprotect(map, page, PROT_NONE);
    memset(t, 0, sizeof *t);
    t->thread = pthread_self();
    t->map = map;
    t->map_len = len;
    t->lo = (uint64_t)(uintptr_t)map + page;
    t->hi = t->lo + size;
    OcerzCPU *cpu = &t->cpu;
    cpu->vm = vm;
    ocerz_cpu_reset(cpu);
    static _Atomic int numbers;
    cpu->cpu_number = numbers++;
    cpu->cur_sys_class = -1;
    cpu->host_tid = (uint64_t)gettid();
    cpu->host_pthread = (void *)pthread_self();
    cpu->jit_lock_depth = ocerz_jit_lock_depth_ptr();
    cpu->gs_base = t->hi + 0x100;
    /* %fs is nothing on macOS; code made for Linux (GNU's C++ library, tools/build_gnu_cxx.py) reads its stack guard there */
    static uint64_t nothing[16];
    cpu->fs_base = (uint64_t)(uintptr_t)nothing;
    ocerz_st(cpu->gs_base, 8, cpu->gs_base);
    cpu->gpr[OCERZ_RSP] = t->hi - 16;

    ocerz_lock(&g_threads_lock);
    t->next = g_threads;
    if (g_threads)
        g_threads->prev = t;
    g_threads = t;
    ocerz_unlock(&g_threads_lock);
    pthread_setspecific(g_key, t);
    t_thread = t;
    t_cpu = cpu;
    signal_stack(t);
    tier_watch(t);
    ocerz_jit_thread_appears(vm);
    return cpu;
}

int ocerz_guest_stack(uint64_t pthread, uint64_t *lo, uint64_t *hi)
{
    int found = 0;
    ocerz_lock(&g_threads_lock);
    for (Thread *t = g_threads; t && !found; t = t->next) {
        if (pthread_equal(t->thread, (pthread_t)pthread)) {
            *lo = t->lo;
            *hi = t->hi;
            found = 1;
        }
    }
    ocerz_unlock(&g_threads_lock);
    return found;
}

/* the return addresses the JIT keeps in the registers' structure (only without the host's stack for them) */
static void ras_clear(OcerzCPU *cpu, int (*stale)(const void *, void *), void *arg)
{
    for (int i = 0; i < OCERZ_RAS_SIZE; i++) {
        void *e = __atomic_load_n(&cpu->ras[i].host_entry, __ATOMIC_RELAXED);
        if (e && (!stale || stale(e, arg)))
            __atomic_store_n(&cpu->ras[i].host_entry, (void *)NULL, __ATOMIC_RELEASE);
    }
    if (!stale)
        __atomic_store_n(&cpu->ras_top, 0, __ATOMIC_RELEASE);
}

void ocerz_vm_purge_jit_ras_if(OcerzVM *vm, int (*stale)(const void *, void *), void *arg)
{
    if (!vm)
        return;
    ocerz_lock(&g_threads_lock);
    for (Thread *t = g_threads; t; t = t->next)
        ras_clear(&t->cpu, stale, arg);
    ocerz_unlock(&g_threads_lock);
}
void ocerz_vm_purge_jit_ras(OcerzVM *vm) { ocerz_vm_purge_jit_ras_if(vm, NULL, NULL); }
void ocerz_vm_purge_jit_refs(OcerzVM *vm)
{
    if (!vm)
        return;
    ocerz_lock(&g_threads_lock);
    for (Thread *t = g_threads; t; t = t->next) {
        ras_clear(&t->cpu, NULL, NULL);
        t->cpu.side_blk = NULL;
    }
    ocerz_unlock(&g_threads_lock);
}

/* out of a helper that translated code called, to the run loop, which goes on as if the block had answered r */
void ocerz_vm_jit_escape(int r)
{
    t_escape = r;
    jump_go(&t_level->jump, BACK_ESCAPE);
}

/* ---- running --------------------------------------------------------------------------------------------------------------- */

/* where a guest function called from here returns to: an address no program has code at */
#define RETURNED 0x7ffffffff000ull

uint64_t ocerz_vm_call_sentinel(void) { return RETURNED; }

static void fatal(OcerzCPU *cpu)
{
    char line[256];
    int at = 0;
    for (int i = 0; i < 15 && ocerz_addr_readable(cpu->rip + (uint64_t)i); i++)
        at += snprintf(line + at, sizeof line - (size_t)at, " %02x", (unsigned)ocerz_ld(cpu->rip + (uint64_t)i, 1));
    ocerz_mlr_logf("the translator cannot go on at 0x%llx: the instruction there is%s", (unsigned long long)cpu->rip,
                   at ? line : " not readable");
    for (int i = 0; i < 16; i += 4) {
        snprintf(line, sizeof line, "  r%-2d %016llx %016llx %016llx %016llx", i, (unsigned long long)cpu->gpr[i],
                 (unsigned long long)cpu->gpr[i + 1], (unsigned long long)cpu->gpr[i + 2],
                 (unsigned long long)cpu->gpr[i + 3]);
        ocerz_mlr_logf("%s", line);
    }
    uint64_t rips[32];
    const unsigned n = ocerz_vm_riphist(rips, 32);
    for (unsigned i = 0; i < n; i += 4)
        ocerz_mlr_logf("  before: 0x%llx 0x%llx 0x%llx 0x%llx", (unsigned long long)rips[i],
                       (unsigned long long)(i + 1 < n ? rips[i + 1] : 0), (unsigned long long)(i + 2 < n ? rips[i + 2] : 0),
                       (unsigned long long)(i + 3 < n ? rips[i + 3] : 0));
    uint64_t fp = cpu->gpr[OCERZ_RBP];
    for (int i = 0; i < 24 && ocerz_addr_readable(fp) && ocerz_addr_readable(fp + 8); i++) {
        ocerz_mlr_logf("  called from 0x%llx", (unsigned long long)ocerz_ld(fp + 8, 8));
        const uint64_t up = ocerz_ld(fp, 8);
        if (up <= fp)
            break;
        fp = up;
    }
    abort();
}

/* One instruction by the interpreter. slow_op says so meanwhile, as src/jit.c has it say for the instructions it hands
 * over: a fault in our own code is the program's then (ocerz_vm_fault). */
static int step(OcerzVM *vm, OcerzCPU *cpu)
{
    cpu->slow_op = 1;
    __asm__ volatile("" ::: "memory");
    const int r = ocerz_interp_step(vm, cpu);
    __asm__ volatile("" ::: "memory");
    cpu->slow_op = 0;
    return r;
}

static void run(OcerzVM *vm, OcerzCPU *cpu, Level *lv)
{
    lv->jit_mark = ocerz_jit_thread_mark();
    const int back = jump_set(&lv->jump);
    int r = OCERZ_STEP_OK;
    if (back) {
        cpu->slow_op = 0;
        ocerz_jit_thread_restore(lv->jit_mark);
        if (back == BACK_ESCAPE) {
            r = t_escape;
            if (r == OCERZ_EUNSUP)
                r = step(vm, cpu);
        } else if (back == BACK_FAULT && !ocerz_signal_deliver(cpu, t_fault.sig, t_fault.addr, t_fault.code, t_fault.err)) {
            ocerz_mlr_logf("signal %d at address 0x%llx, which the program did not take", t_fault.sig,
                           (unsigned long long)t_fault.addr);
            r = OCERZ_STEP_FATAL;
        }
    }
    for (;;) {
        if (__builtin_expect(r == OCERZ_STEP_FATAL, 0))
            fatal(cpu);
        if (cpu->rip == RETURNED)
            return;
        t_rips[t_nrips++ & 31] = cpu->rip;
        if (__builtin_expect(cpu->interp_once, 0)) {
            cpu->interp_once = 0;
            r = step(vm, cpu);
            continue;
        }
        r = ocerz_jit_step(vm, cpu);
        if (r == OCERZ_EUNSUP)
            r = step(vm, cpu);
    }
}

static const uint8_t kept[7] = { OCERZ_RSP, OCERZ_RBP, OCERZ_RBX, OCERZ_R12, OCERZ_R13, OCERZ_R14, OCERZ_R15 };

static void level_enter(Level *lv, OcerzCPU *cpu)
{
    lv->prev = t_level;
    lv->cpu = cpu;
    for (unsigned i = 0; i < sizeof kept; i++)
        lv->save[i] = cpu->gpr[kept[i]];
    lv->rip = cpu->rip;
    lv->jit_fp = cpu->jit_fp;
    lv->cur_rip = cpu->cur_rip;
    lv->slow_op = cpu->slow_op;
    cpu->slow_op = 0;
}

static void level_leave(Level *lv)
{
    OcerzCPU *cpu = lv->cpu;
    t_level = lv->prev;
    for (unsigned i = 0; i < sizeof kept; i++)
        cpu->gpr[kept[i]] = lv->save[i];
    cpu->rip = lv->rip;
    cpu->jit_fp = lv->jit_fp;
    cpu->cur_rip = lv->cur_rip;
    cpu->slow_op = lv->slow_op;
}

/* Calls the guest function at func. stack_top: where its stack may begin, below everything the outer frames use. */
int ocerz_vm_call_abi(OcerzVM *vm, uint64_t func, OcerzGuestCall *call, uint64_t stack_top)
{
    OcerzCPU *cpu = t_cpu;
    static const uint8_t args[] = { OCERZ_RDI, OCERZ_RSI, OCERZ_RDX, OCERZ_RCX, OCERZ_R8, OCERZ_R9 };
    Level lv;
    level_enter(&lv, cpu);

    const int nstack = call->nstack < 0 ? 0 : call->nstack;
    uint64_t sp = ((stack_top & ~15ull) - 8 * (uint64_t)nstack) & ~15ull;
    for (int i = 0; i < nstack; i++)
        ocerz_st(sp + 8 * (uint64_t)i, 8, call->stack[i]);
    lv.rsp = sp;
    sp -= 8;
    ocerz_st(sp, 8, RETURNED);
    for (int i = 0; i < 6; i++)
        cpu->gpr[args[i]] = call->gpr[i];
    for (int i = 0; i < 8; i++) {
        cpu->xmm[i].lo = call->xmm[i];
        cpu->xmm[i].hi = 0;
    }
    cpu->gpr[OCERZ_RAX] = 8;   /* a variadic function reads the number of vector registers used here */
    cpu->gpr[OCERZ_RSP] = sp;
    cpu->rip = func;
    t_level = &lv;
    run(vm, cpu, &lv);
    call->rax = cpu->gpr[OCERZ_RAX];
    call->rdx = cpu->gpr[OCERZ_RDX];
    call->xmm0 = cpu->xmm[0].lo;
    call->xmm1 = cpu->xmm[1].lo;
    level_leave(&lv);
    return OCERZ_OK;
}

uint64_t ocerz_vm_call(OcerzVM *vm, uint64_t func, const uint64_t *args, int nargs, uint64_t stack_top)
{
    OcerzGuestCall call;
    memset(&call, 0, offsetof(OcerzGuestCall, stack));
    for (int i = 0; i < nargs && i < 6; i++)
        call.gpr[i] = args[i];
    ocerz_vm_call_abi(vm, func, &call, stack_top);
    return call.rax;
}

uint64_t ocerz_guest_start(uint64_t entry, const uint64_t *words, size_t n)
{
    OcerzCPU *cpu = ocerz_this_cpu();
    if (!cpu)
        return 0;
    const uint64_t rsp = cpu->gpr[OCERZ_RSP];
    const uint64_t sp = (rsp - 256 - 8 * (uint64_t)n) & ~15ull;
    for (size_t i = 0; i < n; i++)
        ocerz_st(sp + 8 * i, 8, words[i]);
    Level lv;
    level_enter(&lv, cpu);
    lv.rsp = sp;
    memset(cpu->gpr, 0, sizeof cpu->gpr);
    cpu->gpr[OCERZ_RSP] = sp;
    cpu->rip = entry;
    t_level = &lv;
    run(cpu->vm, cpu, &lv);
    const uint64_t rax = cpu->gpr[OCERZ_RAX];
    level_leave(&lv);
    return rax;
}

/* ---- exceptions ------------------------------------------------------------------------------------------------------------- */

/*
 * The runtime's unwinder goes over the host's stack. All the guest frames of a level are one frame to it: the block that
 * made the call into the host (its code is described by the runtime, see ocerz_jit_arena), or framed_call below when the
 * interpreter made it. Both have the same personality routine, the runtime's, which reads the guest's frames from here.
 */
int (*ocerz_personality)(int version, int actions, uint64_t cls, void *exception, void *context);

__attribute__((used)) static int framed_personality(int version, int actions, uint64_t cls, void *exception, void *context)
{
    return ocerz_personality ? ocerz_personality(version, actions, cls, exception, context) : 8;   /* go on */
}
__attribute__((used)) static int (*const framed_personality_at)(int, int, uint64_t, void *, void *) = framed_personality;

__attribute__((naked, noinline)) int ocerz_host_call_framed(struct OcerzVM *vm, OcerzCPU *cpu, OcerzHostFn *hf)
{
    __asm__(".cfi_personality 0x9b, framed_personality_at\n"
            "stp x29, x30, [sp, #-16]!\n"
            ".cfi_def_cfa_offset 16\n"
            ".cfi_offset w29, -16\n"
            ".cfi_offset w30, -8\n"
            "mov x29, sp\n"
            "bl ocerz_host_call\n"
            "ldp x29, x30, [sp], #16\n"
            ".cfi_def_cfa_offset 0\n"
            "ret\n");
}

/* The guest frame that made the call into the host whose frame has its stack pointer at host_sp: rip (where the call
 * returns to), rsp (after the return), rbp, rbx, r12 to r15. The level is for the two functions below. */
int ocerz_guest_frame(uint64_t host_sp, void **level, uint64_t regs[8])
{
    Level *lv = t_level, *in = NULL;
    while (lv && (uint64_t)(uintptr_t)lv <= host_sp) {
        in = lv;
        lv = lv->prev;
    }
    if (!lv)
        return 0;
    for (unsigned i = 0; i < sizeof kept; i++)
        regs[1 + i] = in ? in->save[i] : lv->cpu->gpr[kept[i]];
    if (!ocerz_addr_readable(regs[1]))
        return 0;
    regs[0] = ocerz_ld(regs[1], 8);
    regs[1] += 8;
    *level = lv;
    return 1;
}

/* the exception goes on into the host code that called this level */
void ocerz_guest_leave(void *level)
{
    Level *lv = level;
    while (t_level && t_level != lv)
        level_leave(t_level);
    if (t_level) {
        ocerz_jit_thread_restore(lv->jit_mark);
        level_leave(lv);
    }
}

/* on in guest code at regs[0], on the host's stack at or below the level's frame */
void ocerz_guest_land(void *level, const uint64_t regs[8], uint64_t rax, uint64_t rdx)
{
    Level *lv = level;
    OcerzCPU *cpu = lv->cpu;
    t_level = lv;
    cpu->rip = regs[0];
    for (unsigned i = 0; i < sizeof kept; i++)
        cpu->gpr[kept[i]] = regs[1 + i];
    cpu->gpr[OCERZ_RAX] = rax;
    cpu->gpr[OCERZ_RDX] = rdx;
    jump_go(&lv->jump, BACK_JUMPED);
}

/* ---- setjmp and longjmp ------------------------------------------------------------------------------------------------------ */

static int on_alt_stack(const Thread *t, uint64_t sp) { return t->alt_len && sp > t->alt && sp <= t->alt + t->alt_len; }

/* The guest's registers are in cpu and its frames are on its own stack, so a jump inside guest code is a matter of
 * setting them. One that goes over host functions (out of qsort's comparison) leaves those by the jump of the level the
 * target frame belongs to. */
void ocerz_guest_resume(OcerzCPU *cpu, uint64_t rip, uint64_t rsp)
{
    cpu->rip = rip;
    cpu->gpr[OCERZ_RSP] = rsp;
    Level *lv = t_level;
    const Thread *t = t_thread;
    /* a signal handler on its own stack is left by every jump off that stack */
    while (lv && lv->prev && ((on_alt_stack(t, lv->rsp) && !on_alt_stack(t, rsp)) ||
                              (rsp > lv->rsp && rsp <= t->hi && lv->rsp >= t->lo && lv->rsp <= t->hi)))
        lv = lv->prev;
    if (lv != t_level) {
        t_level = lv;
        jump_go(&lv->jump, BACK_JUMPED);
    }
}

int ocerz_host_setjmp(OcerzCPU *cpu, const OcerzHostFn *hf)
{
    (void)hf;
    uint64_t *jb = (uint64_t *)(uintptr_t)cpu->gpr[OCERZ_RDI];
    const uint64_t rsp = cpu->gpr[OCERZ_RSP];
    jb[0] = cpu->gpr[OCERZ_RBX];
    jb[1] = cpu->gpr[OCERZ_RBP];
    jb[2] = cpu->gpr[OCERZ_R12];
    jb[3] = cpu->gpr[OCERZ_R13];
    jb[4] = cpu->gpr[OCERZ_R14];
    jb[5] = cpu->gpr[OCERZ_R15];
    jb[6] = rsp + 8;
    jb[7] = ocerz_ld(rsp, 8);
    jb[8] = cpu->mxcsr;
    cpu->gpr[OCERZ_RAX] = 0;
    return OCERZ_HOST_RETURN;
}

int ocerz_host_longjmp(OcerzCPU *cpu, const OcerzHostFn *hf)
{
    (void)hf;
    const uint64_t *jb = (const uint64_t *)(uintptr_t)cpu->gpr[OCERZ_RDI];
    const uint32_t v = (uint32_t)cpu->gpr[OCERZ_RSI];
    cpu->gpr[OCERZ_RAX] = v ? v : 1;
    cpu->gpr[OCERZ_RBX] = jb[0];
    cpu->gpr[OCERZ_RBP] = jb[1];
    cpu->gpr[OCERZ_R12] = jb[2];
    cpu->gpr[OCERZ_R13] = jb[3];
    cpu->gpr[OCERZ_R14] = jb[4];
    cpu->gpr[OCERZ_R15] = jb[5];
    ocerz_guest_resume(cpu, jb[7], jb[6]);
    return OCERZ_HOST_GO;
}

/* ---- faults --------------------------------------------------------------------------------------------------------------------- */

__attribute__((noreturn, noinline)) static void decode_gave_up(sigjmp_buf *to) { siglongjmp(*to, 1); }

/* the interrupted thread goes on in fn(a0, a1) instead */
static void go_on_at(mcontext_t *mc, uint64_t fn, uint64_t a0, uint64_t a1, uint64_t sp)
{
    ocerz_uc_xs(mc)[0] = a0;
    ocerz_uc_xs(mc)[1] = a1;
    mc->sp = sp & ~15ull;
    ocerz_uc_set_pc(mc, fn);
}

static void back_to_loop(mcontext_t *mc, int why)
{
    Level *lv = t_level;
    go_on_at(mc, (uint64_t)(uintptr_t)jump_go, (uint64_t)(uintptr_t)&lv->jump, (uint64_t)why, lv->jump.r[13]);
}

/* the guest's registers as they were at the instruction the host's pc belongs to */
static int recover(OcerzVM *vm, const mcontext_t *mc, const void *hpc, OcerzCPU *cpu)
{
    uint64_t xs[29], rip;
    memcpy(xs, ocerz_uc_xs(mc), sizeof xs);
    ocerz_leaf_guest_args(ocerz_uc_pc(mc), ocerz_uc_lr(mc), 0, xs);
    ocerz_jit_fault_recover_regs(vm, hpc, xs, cpu);
    ocerz_jit_fault_recover_xmm(vm, hpc, ocerz_uc_vregs(mc), cpu);
    ocerz_jit_fault_recover_flags(vm, hpc, cpu);
    ocerz_flags_materialize(cpu);
    if (!ocerz_jit_fault_rip(vm, hpc, &rip))
        return 0;
    cpu->rip = rip;
    return 1;
}

/* our own code, which the linker gives the ends of */
extern const char __ehdr_start[] __attribute__((visibility("hidden"))), etext[] __attribute__((visibility("hidden")));
static int own_code(uint64_t pc)
{
    return pc - (uint64_t)(uintptr_t)__ehdr_start < (uint64_t)(etext - __ehdr_start);
}

static void hand_over(mcontext_t *mc, int sig, uint64_t addr, int write)
{
    const int mapped = ocerz_addr_committed(addr) == 1;
    t_fault.sig = sig;
    t_fault.addr = addr;
    t_fault.code = mapped ? 2 : 1;
    t_fault.err = 4u | (mapped ? 1u : 0u) | (write ? 2u : 0u);
    back_to_loop(mc, BACK_FAULT);
}

int ocerz_vm_fault(int sig, siginfo_t *si, void *ctx)
{
    OcerzVM *vm = g_vm;
    if (!vm || !vm->jit || !ctx || (sig != SIGSEGV && sig != SIGBUS))
        return 0;
    mcontext_t *mc = OCERZ_MC((ucontext_t *)ctx);
    const uint64_t pc = ocerz_uc_pc(mc), addr = (uint64_t)(uintptr_t)si->si_addr, esr = ocerz_uc_esr(mc);
    const uint32_t ec = (uint32_t)(esr >> 26) & 0x3f;
    const int fetch = ec == 0x20 || ec == 0x21 || pc == addr;
    const int write = !fetch && (esr & (1u << 6));
    const int unaligned = sig == SIGBUS && si->si_code == BUS_ADRALN;
    if (ocerz_jit_decode_recover) {
        go_on_at(mc, (uint64_t)(uintptr_t)decode_gave_up, (uint64_t)(uintptr_t)ocerz_jit_decode_recover, 0,
                 ocerz_uc_sp(mc) - 256);
        return 1;
    }

    OcerzCPU *cpu = t_level ? t_cpu : NULL;
    const void *hpc = (const void *)(uintptr_t)ocerz_leaf_site(pc, ocerz_uc_lr(mc));
    if (hpc)
        hpc = ocerz_jit_arm_site(vm, hpc);
    const int in_jit = cpu && hpc && ocerz_jit_pc_in_arena(vm, hpc);

    if (unaligned && in_jit) {
        /* an ordered load or store the processor makes only at aligned addresses */
        if (ocerz_jit_hotpatch_align(vm, (const void *)(uintptr_t)pc))
            return 1;
        if (recover(vm, mc, hpc, cpu) && ocerz_jit_note_align_fault(vm, hpc, cpu->rip)) {
            cpu->interp_once = 1;
            back_to_loop(mc, BACK_RETRY);
            return 1;
        }
        return 0;
    }

    /* the program wrote where code of it has been translated from */
    if (write) {
        static __thread uint64_t again;
        static __thread int times;
        const int armed = ocerz_mem_exec_write_fault(addr);
        if (armed == 1 || (armed == 2 && (again == addr ? ++times : (again = addr, times = 1)) <= 4)) {
            const int back = in_jit && recover(vm, mc, hpc, cpu);
            if (armed == 1) {
                const uint64_t page = (uint64_t)getpagesize();
                times = 0;
                ocerz_jit_invalidate_range(vm, addr & ~(page - 1), page);
            }
            if (back)
                back_to_loop(mc, BACK_RETRY);
            return 1;
        }
    }

    if (in_jit) {
        const uint32_t word = *(const uint32_t *)(uintptr_t)pc;
        if ((word & 0xffff83e0u) == 0xa9bf03e0u && addr - (ocerz_uc_sp(mc) - 16) < 32) {
            /* no room on the host's stack for another return address: from the loop on there is */
            if (!recover(vm, mc, hpc, cpu))
                return 0;
            cpu->interp_once = 1;
            back_to_loop(mc, BACK_RETRY);
            return 1;
        }
        const int pair = ocerz_jit_fault_pair(hpc);
        if (!pair && (!ocerz_guest_handles || !ocerz_guest_handles(SIGSEGV)))
            return 0;
        if (!recover(vm, mc, hpc, cpu))
            return 0;
        if (pair) {   /* one half of two joined accesses: which one is for the interpreter to say */
            cpu->interp_once = 1;
            back_to_loop(mc, BACK_RETRY);
            return 1;
        }
        hand_over(mc, sig, addr, write);
        return 1;
    }

    /* an instruction of the program the interpreter was at: its registers are in cpu already */
    if (cpu && cpu->slow_op && !fetch && !unaligned && own_code(pc) && ocerz_guest_handles && ocerz_guest_handles(SIGSEGV)) {
        cpu->rip = cpu->cur_rip;
        ocerz_flags_materialize(cpu);
        hand_over(mc, sig, addr, write);
        return 1;
    }

    /* host code called one of the program's functions by its address */
    if (fetch && pc == addr && ocerz_guest_code(addr)) {
        const uint64_t to = ocerz_guest_any(addr, ocerz_uc_lr(mc));
        if (to) {
            ocerz_uc_set_pc(mc, to);
            return 1;
        }
    }
    return 0;
}

void ocerz_registers_read(OcerzCPU *cpu, OcerzRegisters *r)
{
    ocerz_flags_materialize(cpu);
    memcpy(r->gpr, cpu->gpr, sizeof r->gpr);
    r->rip = cpu->rip;
    r->rflags = cpu->rflags;
    r->mxcsr = cpu->mxcsr;
    r->fcw = cpu->fcw;
    r->fsw = cpu->fsw;
    memcpy(r->xmm, cpu->xmm, sizeof r->xmm);
}

void ocerz_registers_write(OcerzCPU *cpu, const OcerzRegisters *r)
{
    memcpy(cpu->gpr, r->gpr, sizeof r->gpr);
    cpu->rip = r->rip;
    cpu->rflags = r->rflags;
    cpu->cc_op = OCERZ_CC_NONE;
    cpu->mxcsr = r->mxcsr;
    memcpy(cpu->xmm, r->xmm, sizeof r->xmm);
}

int ocerz_guest_alt_stack(const uint64_t *now, uint64_t old[2])
{
    if (!ocerz_this_cpu())
        return 0;
    Thread *t = t_thread;
    const uint64_t sp = t->cpu.gpr[OCERZ_RSP];
    if (old) {
        old[0] = t->alt;
        old[1] = t->alt_len;
    }
    const int on = on_alt_stack(t, sp);
    if (now && !on) {
        t->alt = now[0];
        t->alt_len = now[1];
    }
    return on;
}

int ocerz_guest_to_alt_stack(void)
{
    OcerzCPU *cpu = ocerz_this_cpu();
    const Thread *t = t_thread;
    if (!cpu || !t->alt_len || on_alt_stack(t, cpu->gpr[OCERZ_RSP]))
        return 0;
    cpu->gpr[OCERZ_RSP] = (t->alt + t->alt_len) & ~15ull;
    return 1;
}

void ocerz_guest_in_signal(void *ctx, uint64_t fn, uint64_t a, uint64_t b, uint64_t c, int on_alt)
{
    OcerzCPU *cpu = ocerz_this_cpu();
    if (!cpu)
        return;
    /* What a block in the middle of its work keeps in the CPU's structure is put back afterwards; the predicted return
     * addresses are not part of it, they are only looked up. */
    enum { AFTER_RAS = offsetof(OcerzCPU, fp_ckpt), FP_END = offsetof(OcerzCPU, vm) };
    const size_t before = offsetof(OcerzCPU, ras_top);
    unsigned char head[offsetof(OcerzCPU, ras_top)], tail[FP_END - AFTER_RAS];
    Ocerz128 high[16];
    memcpy(head, cpu, before);
    memcpy(tail, (char *)cpu + AFTER_RAS, sizeof tail);
    memcpy(high, cpu->ymmh, sizeof high);
    uint64_t mmx[8];
    memcpy(mmx, cpu->mmx, sizeof mmx);
    uint64_t gpr[16], rip, sp = cpu->gpr[OCERZ_RSP];
    if (ctx && t_level && ocerz_guest_state(ctx, &rip, gpr))
        sp = gpr[OCERZ_RSP];
    const Thread *t = t_thread;
    if (on_alt && t->alt_len && !on_alt_stack(t, sp))
        sp = t->alt + t->alt_len + 256;
    /* 128 bytes below the stack pointer belong to the function that was interrupted */
    const uint64_t args[3] = { a, b, c };
    ocerz_vm_call(cpu->vm, fn, args, 3, (sp - 256) & ~15ull);
    memcpy(cpu, head, before);
    memcpy((char *)cpu + AFTER_RAS, tail, sizeof tail);
    memcpy(cpu->ymmh, high, sizeof high);
    memcpy(cpu->mmx, mmx, sizeof mmx);
}

void ocerz_guest_reset(void)
{
    if (!t_level)
        return;
    t_level = NULL;
    t_cpu->gpr[OCERZ_RSP] = (t_thread->hi - 256) & ~15ull;
}

/* ---- a stop that comes at a wrong moment --------------------------------------------------------------------------- */

static __thread struct { int n; siginfo_t info[8]; } t_late;

int ocerz_guest_not_now(int sig, const siginfo_t *info)
{
    if (!ocerz_critical_depth)
        return 0;
    for (int i = 0; i < t_late.n; i++)
        if (t_late.info[i].si_signo == sig)
            return 1;   /* it waits already: a signal that is pending does not become two */
    if (t_late.n == (int)(sizeof t_late.info / sizeof t_late.info[0]))
        return 0;
    t_late.info[t_late.n] = *info;
    t_late.info[t_late.n].si_signo = sig;
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
    t_late.n++;
    ocerz_critical_late = 1;
    return 1;
}

void ocerz_critical_over(void)
{
    sigset_t all, before;
    sigfillset(&all);
    const int err = errno;
    if (pthread_sigmask(SIG_SETMASK, &all, &before) != 0)
        return;
    for (int i = 0; i < t_late.n; i++)
        syscall(SYS_rt_tgsigqueueinfo, getpid(), gettid(), t_late.info[i].si_signo, &t_late.info[i]);
    t_late.n = 0;
    ocerz_critical_late = 0;
    pthread_sigmask(SIG_SETMASK, &before, NULL);   /* here they come */
    errno = err;
}

int ocerz_guest_state(void *ctx, uint64_t *rip, uint64_t gpr[16])
{
    OcerzVM *vm = g_vm;
    OcerzCPU *cpu = t_cpu;
    if (!vm || !vm->jit || !cpu || !t_level)
        return 0;
    const mcontext_t *mc = ctx ? OCERZ_MC((ucontext_t *)ctx) : NULL;   /* NULL: this thread, in a host function */
    const void *hpc = mc ? (const void *)(uintptr_t)ocerz_leaf_site(ocerz_uc_pc(mc), ocerz_uc_lr(mc)) : NULL;
    if (hpc)
        hpc = ocerz_jit_arm_site(vm, hpc);
    if (hpc && ocerz_jit_stop_state(vm, hpc, ocerz_uc_xs(mc), cpu, rip, gpr))
        return 1;
    /* inside a host function: the registers a function keeps, and the place it returns to */
    memcpy(gpr, cpu->gpr, sizeof cpu->gpr);
    *rip = ocerz_addr_readable(cpu->gpr[OCERZ_RSP]) ? ocerz_ld(cpu->gpr[OCERZ_RSP], 8) : cpu->rip;
    return 2;
}
