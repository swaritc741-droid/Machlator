// Calls between an Intel program and the runtime: every kind of argument, both ways, libSystem's plain functions.
#include "bench.h"

typedef struct { long a, b, c; } Big;
typedef struct { float x; int n; double y; } Mixed;
typedef struct { float a, b, c, d; } Four;
Big bench_big(long, Big);
Mixed bench_mixed(Mixed, double);
Four bench_four(Four, float);
double bench_many(int, double, long, float, short, double, long, long, double, char, unsigned short, double, double, double, double,
                  double, float, long);
long bench_call_back(long (*)(long, void*), long, void*);
typedef struct { unsigned char state[128]; long off; } Position;
long bench_position(Position, void*, void*);

typedef __builtin_va_list va_list;
int vsnprintf(char*, size_t, const char*, va_list);
void qsort(void*, size_t, size_t, int (*)(const void*, const void*));
void* bsearch(const void*, const void*, size_t, size_t, int (*)(const void*, const void*));
double sin(double);
double pow(double, double);
float sqrtf(float);
double floor(double);
long double sinl(long double);
long double remquol(long double, long double, int*);
long double nexttowardl(long double, long double);
long double strtold(const char*, char**);
double strtod(const char*, char**);
long strtol(const char*, char**, int);
typedef struct { int quot, rem; } div_t;
div_t div(int, int);
int* __error(void);
int open(const char*, int, ...);
ssize_t read(int, void*, size_t);
ssize_t write(int, const void*, size_t);
int close(int);
int unlink(const char*);
int getpid(void);
int pthread_create(void**, const void*, void* (*)(void*), void*);
int pthread_join(void*, void**);
typedef struct { long sig; char opaque[56]; } pthread_mutex_t;
typedef struct { long sig; char opaque[40]; } pthread_cond_t;
int pthread_mutex_lock(pthread_mutex_t*);
int pthread_mutex_unlock(pthread_mutex_t*);
int pthread_cond_wait(pthread_cond_t*, pthread_mutex_t*);
int pthread_cond_broadcast(pthread_cond_t*);
int pthread_key_create(unsigned long*, void (*)(void*));
int pthread_setspecific(unsigned long, const void*);
void* pthread_getspecific(unsigned long);
int pthread_once(void*, void (*)(void));
void* pthread_self(void);
void* pthread_get_stackaddr_np(void*);
size_t pthread_get_stacksize_np(void*);
int setjmp(int*);
void longjmp(int*, int);
void* mmap(void*, size_t, int, int, int, long long);
int mprotect(void*, size_t, int);
int munmap(void*, size_t);
void* dlsym(void*, const char*);
void* dlopen(const char*, int);
char* getenv(const char*);
int setenv(const char*, const char*, int);
typedef void (*Handler)(int);
struct sigaction { union { void* any; } h; uint32_t mask; int flags; };
int sigaction(int, const struct sigaction*, struct sigaction*);
int raise(int);
int sysctlbyname(const char*, void*, size_t*, void*, size_t);
struct utsname { char sys[256], node[256], release[256], version[256], machine[256]; };
int uname(struct utsname*);
uint64_t mach_absolute_time(void);
typedef struct { uint32_t numer, denom; } mach_timebase_info_data_t;
int mach_timebase_info(mach_timebase_info_data_t*);
int usleep(unsigned);
int atexit(void (*)(void));
typedef void* dispatch_queue_t;
dispatch_queue_t dispatch_queue_create(const char*, void*);
void dispatch_async(dispatch_queue_t, void (^)(void));
void dispatch_sync(dispatch_queue_t, void (^)(void));
void dispatch_apply(size_t, dispatch_queue_t, void (^)(size_t));
dispatch_queue_t dispatch_get_global_queue(long, unsigned long);
void* dispatch_semaphore_create(long);
long dispatch_semaphore_wait(void*, uint64_t);
long dispatch_semaphore_signal(void*);
void* _Block_copy(const void*);
void _Block_release(const void*);
int backtrace(void**, int);

static int by_value(const void* a, const void* b) { return *(const int*)a - *(const int*)b; }
static long add_to(long i, void* arg) { return i * *(long*)arg; }
static long call_again(long i, void* arg) { return i ? bench_call_back(add_to, i, arg) : 0; }

static int format_own(char* to, size_t n, const char* fmt, ...)
{
    va_list ap;
    __builtin_va_start(ap, fmt);
    int r = vsnprintf(to, n, fmt, ap);
    __builtin_va_end(ap);
    return r;
}

static void values(void)
{
    Big in = {1, 2, 3};
    Big big = bench_big(10, in);
    check(big.a == 11 && big.b == 4 && big.c == -7, "a structure of 24 bytes, there and back");
    Mixed m = {1.5f, 6, 2.5};
    m = bench_mixed(m, 4);
    check(m.x == 3 && m.n == 7 && m.y == 10, "a structure in both kinds of register");
    Four f = {1, 2, 3, 4};
    f = bench_four(f, 0.5f);
    check(f.a == 0.5f && f.b == 1 && f.c == 1.5f && f.d == 2, "four floats");
    check(bench_many(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18) == 171, "eighteen arguments");
    div_t d = div(17, 5);
    check(d.quot == 3 && d.rem == 2, "div");
    check(sqrtf(16) == 4 && floor(-1.5) == -2 && pow(2, 10) == 1024 && sin(0) == 0, "floating point functions");
    long double third = 1.0L / 3;
    check((double)sinl(third) > 0.3271 && (double)sinl(third) < 0.3272, "a long double function");
    int quotient = 0;
    const long double rest = remquol(29.0L, 3.0L, &quotient), next = nexttowardl(1.0L, 2.0L);
    check(rest == -1.0L && (quotient & 7) == 2, "remquol");
    check(next > 1.0L && next < 1.0000001L, "nexttowardl");
    check((double)strtold("2.75x", 0) == 2.75, "strtold");
    char* end;
    check(strtol("0x1fz", &end, 16) == 31 && *end == 'z', "strtol");
}

static void formats(void)
{
    char t[200];
    snprintf(t, sizeof t, "%d %s %.2f %ld %c %x %5.1f|%-4d|%lld %g", -7, "text", 3.14159, 1L << 40, 'q', 0xbeef, 2.25, 42, -5LL, 0.5);
    check(!strcmp(t, "-7 text 3.14 1099511627776 q beef   2.2|42  |-5 0.5"), "snprintf");
    snprintf(t, sizeof t, "%*d %.*s %Lg %zu %%", 5, 12, 3, "abcdef", 2.5L, (size_t)9);
    check(!strcmp(t, "   12 abc 2.5 9 %"), "snprintf with widths and a long double");
    snprintf(t, sizeof t, "%f %f %f %f %f %f %f %f %f %f %d", 1., 2., 3., 4., 5., 6., 7., 8., 9., 10., 11);
    check(!strcmp(t, "1.000000 2.000000 3.000000 4.000000 5.000000 6.000000 7.000000 8.000000 9.000000 10.000000 11"), "ten doubles");
    check(format_own(t, sizeof t, "%s=%d %.1f", "a", 5, 1.5) == 7 && !strcmp(t, "a=5 1.5"), "vsnprintf");
    int a = 0;
    float b = 0;
    double c = 0;
    char word[20];
    check(sscanf("12 1.5 2.5 hey", "%d %f %lf %19s", &a, &b, &c, word) == 4 && a == 12 && b == 1.5f && c == 2.5 && !strcmp(word, "hey"),
          "sscanf");
}

static void back(void)
{
    int v[100];
    for (int i = 0; i < 100; i++) v[i] = i * 37 % 101;
    qsort(v, 100, sizeof(int), by_value);
    int sorted = 1;
    for (int i = 1; i < 100; i++) sorted &= v[i - 1] < v[i];
    check(sorted, "qsort with the program's function");
    int key = 50;
    int* found = bsearch(&key, v, 100, sizeof(int), by_value);
    check(found && *found == 50, "bsearch");
    long k = 3;
    check(bench_call_back(add_to, 10, &k) == 135, "a function of the program called back");
    check(bench_call_back(call_again, 5, &k) == 30, "called back from inside of a call back");
}

static __thread int t_number = 5;
static __thread char t_text[40];
static Position move_to(void* self, Position to, unsigned which)
{
    Position r = to;
    r.off += *(long*)self + which;
    r.state[127]++;
    return r;
}
static void position(void)
{
    Position at;
    long more = 1000;
    memset(&at, 0, sizeof at);
    at.state[0] = 3;
    at.state[127] = 4;
    at.off = 50000;
    check(bench_position(at, (void*)move_to, &more) == 50000 + 1000 + 8 + 3 + 5, "a stream's position there and back, by value");
}

int pthread_mutexattr_init(void*);
int pthread_mutexattr_settype(void*, int);
int pthread_mutex_init(pthread_mutex_t*, const void*);
int pthread_mutex_trylock(pthread_mutex_t*);
int pthread_mutex_destroy(pthread_mutex_t*);
int pthread_rwlock_rdlock(void*);
int pthread_rwlock_trywrlock(void*);
int pthread_rwlock_unlock(void*);
/* Locks at addresses that are a multiple of 4 only, at every place there is in 16 bytes. */
static void locks_anywhere(void)
{
    static __attribute__((aligned(16))) char room[512];
    int good = 1;
    for (int at = 4; at < 16; at += 4) {
        memset(room, 0, sizeof room);
        pthread_mutex_t* made = (pthread_mutex_t*)(room + at);
        pthread_mutex_t* fixed = (pthread_mutex_t*)(room + 80 + at);
        char* rw = room + 160 + at;   /* 200 bytes */
        pthread_cond_t* cond = (pthread_cond_t*)(room + 400 + at);
        long attr[2];
        pthread_mutexattr_init(attr);
        pthread_mutexattr_settype(attr, 2);
        pthread_mutex_init(made, attr);
        fixed->sig = 0x32AAABA7;
        *(long*)rw = 0x2DA8B3B4;
        cond->sig = 0x3CB0B1BB;
        good &= !pthread_mutex_lock(made) && !pthread_mutex_lock(made) && !pthread_mutex_unlock(made) && !pthread_mutex_unlock(made);
        good &= !pthread_mutex_lock(fixed) && pthread_mutex_trylock(fixed) == 16 && !pthread_mutex_unlock(fixed);
        good &= !pthread_rwlock_rdlock(rw) && pthread_rwlock_trywrlock(rw) == 16 && !pthread_rwlock_unlock(rw);
        good &= !pthread_cond_broadcast(cond);
        good &= !pthread_mutex_destroy(made) && !pthread_mutex_destroy(fixed);
    }
    check(good, "locks at addresses that are no multiple of 8");
}

// Named semaphores: sem_open takes the mode and the value behind the named arguments.
typedef struct { long sec, nsec; } Time;
int* sem_open(const char*, int, ...);
int sem_close(int*);
int sem_unlink(const char*);
int sem_post(int*);
int sem_wait(int*);
int sem_trywait(int*);
int gettimeofday(struct { long sec; int usec; }*, void*);
int pthread_cond_timedwait(pthread_cond_t*, pthread_mutex_t*, const Time*);
static int* g_sem;
static void* posts(void* arg)
{
    usleep(20000);
    sem_post(g_sem);
    return arg;
}
static void named_semaphores(void)
{
    int* const s = sem_open("/bench_semaphore", 0x202, 0644, 2);
    check(s && s != (int*)-1, "sem_open with a value");
    if (!s || s == (int*)-1) return;
    check(sem_open("/bench_semaphore", 0) == s, "the same semaphore by its name");
    check(!sem_wait(s) && !sem_wait(s) && sem_trywait(s) == -1 && *__error() == 35, "the value it was made with");
    void* t = 0;
    g_sem = s;
    pthread_create(&t, 0, posts, 0);
    check(!sem_wait(s) && sem_trywait(s) == -1, "a wait that another thread ends");
    pthread_join(t, 0);
    check(!sem_close(s) && !sem_close(s) && !sem_unlink("/bench_semaphore"), "sem_close, sem_unlink");
    check(sem_open("/bench_semaphore", 0) == (int*)-1 && *__error() == 2, "no such semaphore any more");
}
// A time whose nanoseconds pass a second: Darwin waits for it.
static void late_nanoseconds(void)
{
    pthread_mutex_t lock = {0x32AAABA7};
    pthread_cond_t cond = {0x3CB0B1BB};
    struct { long sec; int usec; } now = {0, 0}, then = {0, 0};
    gettimeofday((void*)&now, 0);
    const Time until = {now.sec - 1, 1000000000l + now.usec * 1000l + 30000000l};
    pthread_mutex_lock(&lock);
    const int r = pthread_cond_timedwait(&cond, &lock, &until);
    pthread_mutex_unlock(&lock);
    gettimeofday((void*)&then, 0);
    const long us = (then.sec - now.sec) * 1000000 + then.usec - now.usec;
    check(r == 60 && us >= 25000, "a timed wait with more nanoseconds than a second has");
}

static pthread_mutex_t g_lock = {0x32AAABA7};
static pthread_cond_t g_cond = {0x3CB0B1BB};
static int g_turn;
static unsigned long g_key;
static int g_destroyed;
static void destroyed(void* p) { __sync_fetch_and_add(&g_destroyed, *(int*)p); }
static struct { long sig; char opaque[8]; } g_once = {0x30B1BCBA};
static int g_onces;
static void once(void) { __sync_fetch_and_add(&g_onces, 1); }

static void* worker(void* arg)
{
    long n = (long)arg;
    static int one = 1;
    pthread_once(&g_once, once);
    pthread_setspecific(g_key, &one);
    t_number += n;
    snprintf(t_text, sizeof t_text, "thread %ld", n);
    pthread_mutex_lock(&g_lock);
    while (g_turn != n) pthread_cond_wait(&g_cond, &g_lock);
    g_turn++;
    pthread_cond_broadcast(&g_cond);
    pthread_mutex_unlock(&g_lock);
    char want[40];
    snprintf(want, sizeof want, "thread %ld", n);
    char* lo = (char*)pthread_get_stackaddr_np(pthread_self()) - pthread_get_stacksize_np(pthread_self());
    int inside = want >= lo && want < (char*)pthread_get_stackaddr_np(pthread_self());
    return (void*)(long)(t_number == 5 + n && !strcmp(want, t_text) && inside && pthread_getspecific(g_key) == &one);
}

static void threads(void)
{
    void* t[8];
    pthread_key_create(&g_key, destroyed);
    for (long i = 0; i < 8; i++) pthread_create(&t[i], 0, worker, (void*)(7 - i));
    int good = 0;
    for (int i = 0; i < 8; i++) {
        void* r = 0;
        pthread_join(t[i], &r);
        good += (int)(long)r;
    }
    check(good == 8, "eight threads: their variables, their stacks, a lock and a condition");
    check(g_destroyed == 8 && g_onces == 1 && t_number == 5, "destructors of thread keys, pthread_once");
}

static void blocks(void)
{
    __block int sum = 0;
    dispatch_queue_t q = dispatch_queue_create("bench", 0);
    for (int i = 1; i <= 10; i++) dispatch_async(q, ^{ sum += i; });
    dispatch_sync(q, ^{ sum *= 2; });
    check(sum == 110, "blocks on a queue");
    __block int hits = 0;
    dispatch_apply(50, dispatch_get_global_queue(0, 0), ^(size_t i) { __sync_fetch_and_add(&hits, (int)i); });
    check(hits == 1225, "dispatch_apply");
    void* done = dispatch_semaphore_create(0);
    int seed = 4;
    int (^kept)(int) = _Block_copy(^(int x) { return x * seed; });
    dispatch_async(dispatch_get_global_queue(0, 0), ^{ dispatch_semaphore_signal(done); });
    check(dispatch_semaphore_wait(done, ~0ull) == 0 && kept(5) == 20, "a copied block, a semaphore");
    _Block_release(kept);
}

static int g_buf[48];
static __attribute__((noinline)) void jump(int depth)
{
    if (depth) jump(depth - 1);
    longjmp(g_buf, 7);
}
static long jump_out(long i, void* arg)
{
    if (i == 2) longjmp(g_buf, 9);
    return 0;
}
static void jumps(void)
{
    volatile int before = 3;
    int r = setjmp(g_buf);
    if (!r) {
        before = 4;
        jump(20);
    }
    check(r == 7 && before == 4, "setjmp and longjmp");
    r = setjmp(g_buf);
    if (!r) bench_call_back(jump_out, 5, 0);
    check(r == 9, "longjmp out of a call back");
    check(bench_call_back(add_to, 3, &(long){1}) == 3, "a call back after it");
}

struct siginfo { int num, err, code, pid, uid, status; void* addr; };
struct mcontext { uint32_t es[4]; uint64_t rax, rbx, rcx, rdx, rdi, rsi, rbp, rsp, r8, r9, r10, r11, r12, r13, r14, r15, rip, rflags; };
struct ucontext { int onstack; uint32_t mask; void* sp; size_t size; int flags; void* link; size_t mcsize; struct mcontext* mc; };
static volatile int g_signals;
static void* volatile g_fault_at;
static void on_user(int sig) { g_signals += sig; }
static void on_fault(int sig, struct siginfo* si, struct ucontext* uc)
{
    g_fault_at = si->addr;
    g_signals++;
    uc->mc->rip += 3;  // over the store of three bytes below
    uc->mc->rax = 77;
}
static void on_two(int sig, struct siginfo* si, struct ucontext* uc)
{
    g_fault_at = si->addr;
    g_signals++;
    uc->mc->rip += ((const uint8_t*)uc->mc->rip)[2] >> 6 ? 4 : 3;  // a displacement of one byte or none
}
static void on_divide(int sig, struct siginfo* si, struct ucontext* uc)
{
    g_signals = sig;
    longjmp(g_buf, 5);
}
static void signals(void)
{
    struct sigaction sa = {{(void*)on_user}, 0, 0};
    sigaction(30, &sa, 0);
    raise(30);
    raise(30);
    check(g_signals == 60, "a handler of the program");
    g_signals = 0;
    sa.h.any = (void*)on_fault;
    sa.flags = 0x40;  // SA_SIGINFO
    sigaction(11, &sa, 0);
    sigaction(10, &sa, 0);
    long out = 1;
    __asm__ volatile("movq $0x1230, %%rcx\n xorl %%eax, %%eax\n movq %%rax, (%%rcx)\n movq %%rax, %0\n" : "=r"(out) : : "rax", "rcx", "memory");
    check(g_signals == 1 && g_fault_at == (void*)0x1230 && out == 77, "a fault mended by the program's handler");
    // two loads side by side, which the translator joins: each is a fault of its own
    sa.h.any = (void*)on_two;
    sigaction(11, &sa, 0);
    sigaction(10, &sa, 0);
    long two = 0;
    for (int i = 0; i < 3; i++) {
        g_signals = 0;
        __asm__ volatile("movq $0x2000, %%rcx\n movl $5, %%eax\n movl $6, %%edx\n movq (%%rcx), %%rax\n movq 8(%%rcx), %%rdx\n"
                         " addq %%rdx, %%rax\n movq %%rax, %0\n" : "=r"(out) : : "rax", "rcx", "rdx", "memory");
        two += g_signals == 2 && g_fault_at == (void*)0x2008 && out == 11;
    }
    check(two == 3, "two joined loads at a wrong address");
    sa.h.any = (void*)on_divide;
    sigaction(8, &sa, 0);
    int r = setjmp(g_buf);
    if (!r) {
        volatile int zero = 0;
        g_signals = 100 / zero;
    }
    check(r == 5 && g_signals == 8, "a division by zero left with longjmp");
}

// what a function of the runtime sees of its caller's registers: those the program keeps over a call
static void registers(void)
{
    long rbx = 0, r14 = 0, good = 0;
    for (int i = 0; i < 2000; i++) {  // enough for the second tier
        __asm__ volatile("movq %%rsp, %%r12\n subq $256, %%rsp\n andq $-16, %%rsp\n"
                         " leaq 0x1234567(%2), %%rbx\n leaq 0x7654321(%2), %%r14\n"
                         " movl $3, %%edi\n callq _bench_register\n movq %%rax, %%r13\n"
                         " movl $14, %%edi\n callq _bench_register\n movq %%r12, %%rsp\n movq %%r13, %0\n movq %%rax, %1\n"
                         : "=m"(rbx), "=m"(r14) : "r"((long)i)
                         : "rax", "rbx", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "memory", "cc");
        good += rbx == 0x1234567 + i && r14 == 0x7654321 + i;
    }
    check(good == 2000, "the caller's kept registers in a function of the runtime");
}

static void memory(void)
{
    // mov eax, edi; add eax, 5; ret
    static const uint8_t code[] = {0x89, 0xf8, 0x83, 0xc0, 0x05, 0xc3};
    uint8_t* p = mmap(0, 65536, 3, 0x1002, -1, 0);
    memcpy(p, code, sizeof code);
    check(mprotect(p, 65536, 5) == 0 && ((int (*)(int))p)(10) == 15, "code made by the program");
    mprotect(p, 65536, 3);
    p[4] = 9;
    mprotect(p, 65536, 5);
    check(((int (*)(int))p)(10) == 19, "changed code");
    munmap(p, 65536);
    p = mmap(0, 4096, 7, 0x1002, -1, 0);  // writable and executable at once, as Mono has it
    memcpy(p, code, sizeof code);
    int a = ((int (*)(int))p)(1);
    p[4] = 6;
    check(a == 6 && ((int (*)(int))p)(1) == 7, "code changed in place");
    int (*print)(char*, size_t, const char*, ...) = dlsym((void*)-2, "snprintf");
    char t[20];
    check(print && print(t, 20, "%d", 5) == 1, "dlsym");
}

// What a garbage collector does: it stops the other threads wherever they are, reads their registers and runs on, also
// through code that has never run before.
int atoi(const char*);
uint32_t pthread_mach_thread_np(void*);
int thread_suspend(uint32_t);
int thread_resume(uint32_t);
int thread_get_state(uint32_t, int, uint32_t*, uint32_t*);
static volatile int g_stop, g_ready;
void keep_registers(volatile int* stop, volatile int* ready);
__asm__(".text\n_keep_registers:\n"
        " pushq %rbp\n pushq %rbx\n pushq %r12\n pushq %r13\n pushq %r14\n pushq %r15\n subq $24, %rsp\n"
        " movq %rdi, (%rsp)\n movq %rsi, 8(%rsp)\n"
        " movl $0x111, %r12d\n movl $0x222, %r13d\n movl $0x333, %r14d\n movl $0x444, %r15d\n movl $0x555, %ebx\n"
        " movl $1, (%rsi)\n"
        "1: leaq L_a_text(%rip), %rdi\n call _strlen\n movl %eax, %edi\n call _abs\n"
        " movq (%rsp), %rax\n cmpl $0, (%rax)\n je 1b\n"
        " addq $24, %rsp\n popq %r15\n popq %r14\n popq %r13\n popq %r12\n popq %rbx\n popq %rbp\n retq\n"
        ".cstring\nL_a_text: .asciz \"abc\"\n.text\n");
static void* keeper(void* arg)
{
    keep_registers(&g_stop, &g_ready);
    return 0;
}
// Registers that change all the time, each value also written to memory: what a stop gives has to be the newest one, not
// what the registers were when the program last called a function. rdi = the place to leave, rsi = where r12 is written.
// One loop that is a block of its own; one of several blocks with a call, a jump through a register and a function of the
// system in it.
void count_in_one_block(volatile int* stop, volatile long* now);
void count_in_many(volatile int* stop, volatile long* now);
__asm__(".text\n_count_in_one_block:\n"
        " pushq %r12\n pushq %r13\n xorl %r12d, %r12d\n"
        "1: incq %r12\n leaq 0x1000(%r12), %r13\n movq %r12, (%rsi)\n cmpl $0, (%rdi)\n je 1b\n"
        " popq %r13\n popq %r12\n retq\n"
        "_count_in_many:\n"
        " pushq %rbp\n pushq %r12\n pushq %r13\n pushq %r14\n pushq %r15\n movq %rdi, %r14\n movq %rsi, %r15\n"
        " xorl %r12d, %r12d\n movl $0x1000, %r13d\n"
        "1: incq %r12\n leaq 0x1000(%r12), %r13\n movq %r12, (%r15)\n testl $1, %r12d\n je 2f\n call 4f\n jmp 3f\n"
        "2: testl $62, %r12d\n jne 3f\n movl %r12d, %edi\n call _abs\n"
        "3: leaq 5f(%rip), %rax\n jmpq *%rax\n"
        "4: pushq %rbp\n movq %rsp, %rbp\n popq %rbp\n retq\n"
        "5: cmpl $0, (%r14)\n je 1b\n"
        " popq %r15\n popq %r14\n popq %r13\n popq %r12\n popq %rbp\n retq\n");
static volatile long g_now[2];
static void* counter(void* arg)
{
    ((long)arg ? count_in_many : count_in_one_block)(&g_stop, &g_now[(long)arg]);
    return 0;
}
static void newest_registers(int n_stops)
{
    void *t[2], *r;
    g_stop = 0;
    for (long k = 0; k < 2; k++) pthread_create(&t[k], 0, counter, (void*)k);
    while (!g_now[0] || !g_now[1]) usleep(100);
    int fine[2] = {0, 0};
    for (int i = 0; i < n_stops; i++) {
        for (int k = 0; k < 2; k++) {
            uint64_t s[21];
            uint32_t n = 42;
            const uint32_t at = pthread_mach_thread_np(t[k]);
            thread_suspend(at);
            const long now = g_now[k];
            const int ok = thread_get_state(at, 4, (uint32_t*)s, &n) == 0 && (s[12] == (uint64_t)now || s[12] == (uint64_t)now + 1) &&
                           (s[13] == s[12] + 0x1000 || s[13] == s[12] + 0xfff);
            fine[k] += ok;
            if (!ok && i - fine[k] < 2) printf("%d: r12 %lx, r13 %lx, written %lx, rip %lx\n", k, (long)s[12], (long)s[13], now, (long)s[16]);
            thread_resume(at);
        }
        usleep(50);
    }
    g_stop = 1;
    for (int k = 0; k < 2; k++) pthread_join(t[k], &r);
    check(fine[0] == n_stops, "the newest registers of a thread stopped in a loop of one block");
    check(fine[1] == n_stops, "the newest registers of a thread stopped in a loop of many blocks");
    if (fine[0] + fine[1] != 2 * n_stops) printf("%d and %d of %d\n", fine[0], fine[1], n_stops);
}
// n functions of their own in new memory, each called once
static int new_code(int n)
{
    int fine = 0;
    uint8_t* p = mmap(0, 65536, 7, 0x1002, -1, 0);
    for (int i = 0; i < n; i++) {
        uint8_t* q = p + 16 * i;  // mov eax, i; ret
        q[0] = 0xb8;
        memcpy(q + 1, &i, 4);
        q[5] = 0xc3;
        fine += ((int (*)(void))q)() == i;
    }
    munmap(p, 65536);
    return fine;
}
static void* code_maker(void* arg)
{
    long bad = 0;
    while (!g_stop) bad += new_code(200) != 200;
    return (void*)bad;
}
static void stops(int n_stops)
{
    void *t[3], *r;
    pthread_create(&t[0], 0, keeper, 0);
    pthread_create(&t[1], 0, code_maker, 0);
    pthread_create(&t[2], 0, code_maker, 0);
    while (!g_ready) usleep(100);
    int stopped = 0, kept = 0, ran = 0;
    for (int i = 0; i < n_stops; i++) {
        uint64_t s[21];  // rax rbx rcx rdx rdi rsi rbp rsp r8 ... r15 rip rflags cs fs gs
        uint32_t n = 42;
        uint32_t at[3];
        for (int k = 0; k < 3; k++) stopped += thread_suspend(at[k] = pthread_mach_thread_np(t[k])) == 0;
        kept += thread_get_state(at[0], 4, (uint32_t*)s, &n) == 0 && s[12] == 0x111 && s[13] == 0x222 && s[14] == 0x333 &&
                s[15] == 0x444 && s[1] == 0x555;
        ran += new_code(5) == 5;
        for (int k = 0; k < 3; k++) thread_resume(at[k]);
    }
    g_stop = 1;
    long bad = 0;
    for (int k = 0; k < 3; k++) {
        pthread_join(t[k], &r);
        bad += (long)r;
    }
    check(stopped == 3 * n_stops && ran == n_stops && !bad, "new code while other threads are stopped");
    check(kept == n_stops, "the registers of a stopped thread");
    if (kept != n_stops) printf("%d of %d\n", kept, n_stops);
}

static void system_(void)
{
    char t[64] = "";
    setenv("BENCH_NAME", "value", 1);
    check(getenv("BENCH_NAME") && !strcmp(getenv("BENCH_NAME"), "value"), "the environment");
    *__error() = 0;
    int fd = open("/nonexistent/file", 0);
    check(fd == -1 && *__error() == 2, "errno");
    char path[64];
    snprintf(path, sizeof path, "/tmp/x86_bench_%d", getpid());
    fd = open(path, 0x601, 0644);  // O_WRONLY | O_CREAT | O_TRUNC
    check(fd >= 0 && write(fd, "hello", 5) == 5 && close(fd) == 0, "a file written");
    fd = open(path, 0);
    check(fd >= 0 && read(fd, t, 64) == 5 && !strcmp(t, "hello"), "and read");
    close(fd);
    unlink(path);
    struct utsname u;
    check(uname(&u) == 0 && !strcmp(u.machine, "x86_64"), "uname");
    int is = 0;
    size_t n = sizeof is;
    check(sysctlbyname("hw.cputype", &is, &n, 0, 0) == 0 && is == 7, "hw.cputype");
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    uint64_t c0 = __builtin_ia32_rdtsc(), t0 = mach_absolute_time();
    usleep(20000);
    uint64_t t1 = mach_absolute_time(), c1 = __builtin_ia32_rdtsc();
    check(tb.numer == tb.denom && t1 - t0 >= 20000000 && t1 - t0 < 400000000, "mach_absolute_time counts nanoseconds");
    check(c1 - c0 >= (t1 - t0) - 1000 && c1 - c0 < (t1 - t0) * 3, "rdtsc");
    uint32_t a, b, c, d;
    __asm__("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    check((d >> 26 & 1) && (c >> 19 & 1), "cpuid: SSE2 and SSE4.1");
}

static int g_ends;
static void at_end(void) { printf(g_ends == 1 ? "ok   atexit\n%s\n" : "FAIL atexit\n%s\n", g_failed ? "failed" : "all passed"); }

// Memory at every address, by several threads at once (the accesses are ordered then, which ARM allows at some addresses only,
// and in memory shared with a video chip at even fewer).
typedef struct { short s; } __attribute__((packed)) Short;
typedef struct { int i; } __attribute__((packed)) Int;
typedef struct { long l; } __attribute__((packed)) Long;
__attribute__((noinline)) static void put2(char* p, int v) { ((volatile Short*)p)->s = (short)v; }
__attribute__((noinline)) static void put4(char* p, int v) { ((volatile Int*)p)->i = v; }
__attribute__((noinline)) static void put8(char* p, long v) { ((volatile Long*)p)->l = v; }
__attribute__((noinline)) static void put_two(char* p, long a, long b) { ((volatile Long*)p)[0].l = a, ((volatile Long*)p)[1].l = b; }
__attribute__((noinline)) static long get2(const char* p) { return ((volatile const Short*)p)->s; }
__attribute__((noinline)) static unsigned get2u(const char* p) { return (unsigned short)((volatile const Short*)p)->s; }
__attribute__((noinline)) static long get4(const char* p) { return ((volatile const Int*)p)->i; }
__attribute__((noinline)) static long get8(const char* p) { return ((volatile const Long*)p)->l; }
__attribute__((noinline)) static long get_two(const char* p) { return ((volatile const Long*)p)[0].l ^ ((volatile const Long*)p)[1].l; }
__attribute__((noinline)) static void add4(char* p, int v) { ((volatile Int*)p)->i += v; }
__attribute__((noinline)) static void add8(char* p, long v) { ((volatile Long*)p)->l += v; }
static long bytes_of(const char* p, int n)  // as a processor reads them, one by one
{
    unsigned long v = 0;
    for (int i = n - 1; i >= 0; i--) v = v << 8 | (unsigned char)((volatile const char*)p)[i];
    return n == 8 ? (long)v : (long)(v << (64 - 8 * n)) >> (64 - 8 * n);
}
static void* at_every_address(void* arg)
{
    char room[96] __attribute__((aligned(64)));
    long wrong = 0;
    const long tag = (long)arg;
    for (int round = 0; round < 300; round++) {
        for (int at = 0; at < 40; at++) {
            char* const p = room + at;
            const long v = (tag + 3) * 0x9E3779B97F4A7C15l * (round * 40 + at + 1);
            memset(room, round, sizeof room);
            put2(p, (int)v);
            wrong += bytes_of(p, 2) != (short)v || get2(p) != (short)v || get2u(p) != (unsigned short)v || room[at + 2] != (char)round;
            put4(p, (int)v);
            add4(p, 77);
            wrong += bytes_of(p, 4) != (int)((unsigned)v + 77) || get4(p) != (int)((unsigned)v + 77) || room[at + 4] != (char)round;
            put8(p, v);
            add8(p, 77);
            wrong += bytes_of(p, 8) != v + 77 || get8(p) != v + 77 || room[at + 8] != (char)round;
            put_two(p, v, ~v);
            wrong += bytes_of(p, 8) != v || bytes_of(p + 8, 8) != ~v || get_two(p) != -1 || room[at + 16] != (char)round;
            wrong += at && room[at - 1] != (char)round;
        }
    }
    return (void*)wrong;
}
static void every_address(void)
{
    void* t[4];
    long wrong = 0;
    for (long i = 0; i < 4; i++) pthread_create(&t[i], NULL, at_every_address, (void*)i);
    for (int i = 0; i < 4; i++) {
        void* r = NULL;
        pthread_join(t[i], &r);
        wrong += (long)r;
    }
    check(wrong == 0, "loads and stores at every address, on four threads");
}

// A program that has another one show a message, the way Unix programs start others. Here none is started: fork has failed,
// for the parent, and everything it had is as before.
int fork(void);
int execlp(const char*, const char*, ...);
__attribute__((noinline)) static void child_part(char* text, volatile long* sum)
{
    for (int i = 0; i < 16; i++) text[i] = 'c';
    *sum = -1;
#if defined(__x86_64__)
    __asm__ volatile("xorl %%ebx, %%ebx\n\txorl %%r12d, %%r12d\n\txorl %%r13d, %%r13d\n\txorl %%r14d, %%r14d\n\txorl %%r15d, %%r15d"
                     : : : "rbx", "r12", "r13", "r14", "r15", "cc");
#endif
    execlp("osascript", "osascript", "-e", "display dialog \"nothing\"", NULL);
    exit(1);
}
__attribute__((noinline)) static int asks_another_program(long a, long b, long c, long d, long e)
{
    char text[32];
    volatile long sum = a + b + c + d + e;
    snprintf(text, sizeof text, "parent %ld", a);
    const int pid = fork();
    if (pid == 0) child_part(text, &sum);
    char now[32];
    snprintf(now, sizeof now, "parent %ld", a);
    return pid == -1 && !strcmp(text, now) && sum == a + b + c + d + e && a * 2 == b && b + a == c && d == a * 4 && e == a * 5;
}
static void child(void)
{
    int good = 0;
    for (long i = 1; i <= 5; i++) good += asks_another_program(i * 1001, i * 2002, i * 3003, i * 4004, i * 5005);
    check(good == 5, "a fork whose child starts nothing");
}

int main(int argc, char** argv, char** envp, char** apple)
{
    check(argc >= 1 && argv[0] && !argv[argc] && envp && apple && apple[0], "main's arguments");
    values();
    formats();
    back();
    registers();
    position();
    locks_anywhere();
    threads();
    named_semaphores();
    late_nanoseconds();
    blocks();
    jumps();
    memory();
    every_address();
    child();
    stops(argc > 1 ? atoi(argv[1]) : 400);
    newest_registers(argc > 1 ? atoi(argv[1]) : 400);
    system_();
    signals();
    g_ends = 1;
    atexit(at_end);
    return g_failed != 0;
}
