/* The x86-64 side of the core test: freestanding, every function of the host by its own address. */
#include "core_test.h"
#include <stdarg.h>
#include <emmintrin.h>

static const Host *H;
/* the compiler knows only of functions that they return twice */
void *setjmp_at;
int set_jump(void *) __attribute__((returns_twice));
__asm__(".globl set_jump\nset_jump:\n  movabsq $setjmp_at, %rax\n  jmpq *(%rax)\n");
#define CHECK(got, want) do { const u64 g_ = (u64)(got), w_ = (u64)(want); H->check(g_ == w_, #got, g_, w_); } while (0)
#define CHECKF(got, want) do { const double g_ = (got), w_ = (want); H->check(g_ == w_, #got, (u64)(g_ * 1000), (u64)(w_ * 1000)); } while (0)

void *memset(void *p, int c, unsigned long n) { char *q = p; while (n--) *q++ = (char)c; return p; }
void *memcpy(void *d, const void *s, unsigned long n) { char *q = d; const char *r = s; while (n--) *q++ = *r++; return d; }
static int same(const char *a, const char *b) { while (*a && *a == *b) a++, b++; return *a == *b; }
#define CHECKS(got, want) H->check(same(got, want), got, 0, 0)

/* ---- calls out ---- */
static void calls(void)
{
    CHECK(H->ten(1, 2, -3, 4, 5, 6, 7, 8, -9, 10), 1 + 2 * 2 + 3 * -3 + 4 * 4 + 5 * 5 + 6 * 6 + 7 * 7 + 8 * 8 + 9 * -9 + 10 * 10);
    CHECKF(H->mixed(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12), 1 + 2 * 2 + 3 * 3 + 4 * 4 + 5 * 5 + 6 * 6 + 7 * 7 + 8 * 8 + 9 * 9 + 10 * 10 + 11 * 11 + 12 * 12.0);
    CHECK(H->small_out(0x1ff), -1);
    CHECK(H->int_out(-5), (u64)(long long)-5);
    CHECKF(H->float_out(1.5f, 2), 3.0f);
    Pt p = H->pt((Pt){ 1, 2 }, 3);
    CHECKF(p.x, 3.0);
    CHECKF(p.y, 6.0);
    Col c = H->col((Col){ 1, 2, 3, 4 }, 2);
    CHECKF(c.r + 10 * c.g + 100 * c.b + 1000 * c.a, 8642.0f);
    Rect r = H->rect((Rect){ 1, 2, 3, 4 }, 2);
    CHECKF(r.x + 10 * r.y + 100 * r.w + 1000 * r.h, 8642.0);
    Range g = H->range((Range){ 5, 6 }, 7);
    CHECK(g.loc, 12);
    CHECK(g.len, 42);
    Big b = H->big((Big){ 1, 2, 3 }, 10);
    CHECK(b.a + 100 * b.b + 10000 * b.c, 11 + 1200 + 130000);
    Small s = H->small((Small){ -1, 2, 3 }, 4);
    CHECK(s.a, (u64)(long long)3);
    CHECK(s.b, 6);
    CHECK(s.c, 7);
    CHECK(H->no_signature(40, 2), 42);
    CHECKF(H->long_double(1.25L, 4), 5.0);
}

static int via_list(char *to, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = H->vsnprintf(to, 200, fmt, ap);
    va_end(ap);
    return n;
}
static void variadics(void)
{
    char t[200];
    H->snprintf(t, 200, "%d %s %.2f %c %lld %x %5.1f|%-4d|%*d", -5, "abc", 1.25, 'z', -1234567890123ll, 0xbeefu, 2.5, 7, 6, 42);
    CHECKS(t, "-5 abc 1.25 z -1234567890123 beef   2.5|7   |    42");
    H->snprintf(t, 200, "%d %d %d %d %d %d %f %f %f %f %f %f %f %f %f %d", 1, 2, 3, 4, 5, 6, 1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0, 7);
    CHECKS(t, "1 2 3 4 5 6 1.000000 2.000000 3.000000 4.000000 5.000000 6.000000 7.000000 8.000000 9.000000 7");
    H->snprintf(t, 200, "%2$s %1$d %3$Lf", 9, "x", 1.5L);
    CHECKS(t, "x 9 1.500000");
    CHECK(via_list(t, "%s-%d-%g-%d-%d-%d-%d-%g", "q", 1, 0.5, 2, 3, 4, 5, 2.5), 19);
    CHECKS(t, "q-1-0.5-2-3-4-5-2.5");
    int a = 0; float f = 0; double d = 0; char w[8] = { 0 };
    CHECK(H->sscanf("12 1.5 2.5 word", "%d %f %lf %7s", &a, &f, &d, w), 4);
    CHECK(a, 12);
    CHECKF(f, 1.5f);
    CHECKF(d, 2.5);
    CHECKS(w, "word");
}

/* ---- calls back ---- */
static int depth_seen;
static int cmp_int(const void *a, const void *b) { return *(const int *)a - *(const int *)b; }
static int cmp_nested(const void *a, const void *b)
{
    int v[5] = { *(const int *)b & 7, 3, 1, 2, 0 };
    if (depth_seen++ < 40)
        H->sort(v, 5, 4, cmp_int);
    return cmp_int(a, b);
}
static double weigh(double acc, int i, float half) { return acc + i * half; }
static Pt move_pt(Pt p, int i) { return (Pt){ p.x + i, p.y * 2 }; }
static Big move_big(Big b, int i) { return (Big){ b.a + (u64)i, b.b * 2, b.c ^ 1 }; }
static u64 raw8(u64 a, u64 b, u64 c, u64 d, u64 e, u64 f, u64 g, u64 h) { return a + 2 * b + 3 * c + 4 * d + 5 * e + 6 * f + 7 * g + 8 * h; }
static void callbacks(void)
{
    int v[200];
    u32 x = 1;
    for (int i = 0; i < 200; i++) { x = x * 1103515245 + 12345; v[i] = (int)(x >> 8) % 1000; }
    H->sort(v, 200, 4, cmp_nested);
    int ok = 1;
    for (int i = 1; i < 200; i++) ok &= v[i - 1] <= v[i];
    CHECK(ok, 1);
    CHECKF(H->fold(weigh, 11), 27.5);
    Pt p = H->map_pt(move_pt, (Pt){ 1, 1 }, 5);
    CHECKF(p.x + p.y, 43.0);
    Big b = H->map_big(move_big, (Big){ 1, 1, 0 }, 5);
    CHECK(b.a + 1000 * b.b + b.c, 11 + 32000 + 1);
    CHECK(H->call_raw(raw8), 204);
}

/* ---- long jumps ---- */
static u64 jb[40], jb2[40];
static int cmp_jump(const void *a, const void *b) { (void)a; (void)b; H->longjmp(jb, 7); }
__attribute__((noinline)) static int down(int n) { if (n == 0) H->longjmp(jb2, 5); volatile int k = n; int r = down(n - 1); return r + k; }
static void jumps(void)
{
    volatile int kept = 11, times = 0;
    int r = set_jump(jb2);
    if (r == 0) { times++; down(2000); }
    CHECK(r, 5);
    CHECK(kept, 11);
    int v[4] = { 4, 3, 2, 1 };
    for (volatile int i = 0; i < 50; i++) {
        r = set_jump(jb);
        if (r == 0) { times++; H->sort(v, 4, 4, cmp_jump); times += 1000; }
        CHECK(r, 7);
    }
    CHECK(times, 51);
    H->sort(v, 4, 4, cmp_int);
    CHECK(v[0], 1);
}

/* ---- code the program makes and changes ---- */
static void own_code(void)
{
    unsigned char *c = H->code_pages(65536);
    static const unsigned char code[] = { 0xb8, 0, 0, 0, 0, 0x01, 0xf8, 0xc3 };   /* mov eax, imm; add eax, edi; ret */
    int ok = 1;
    for (int i = 0; i < 300; i++) {
        memcpy(c, code, sizeof code);
        *(int *)(c + 1) = i;
        int (*f)(int) = (int (*)(int))(void *)c;
        ok &= f(1000) == 1000 + i;
        ok &= f(2) == 2 + i;
    }
    CHECK(ok, 1);
    /* a call the program patches, with data on the same page */
    unsigned *count = (unsigned *)(c + 2048);
    *count = 0;
    static const unsigned char inc[] = { 0xff, 0x05, 0xfa, 0x07, 0, 0, 0xc3 };    /* inc dword [rip + 2042] */
    memcpy(c, inc, sizeof inc);
    for (int i = 0; i < 2000; i++) ((void (*)(void))(void *)c)();
    CHECK(*count, 2000);
}

/* ---- threads and atomics ---- */
static u64 shared, spin, turn[2], hits;
static void *worker(void *arg)
{
    u64 n = 0;
    char t[40];
    for (int i = 0; i < 3000; i++) {
        __atomic_fetch_add(&shared, 1, __ATOMIC_SEQ_CST);
        while (__atomic_exchange_n(&spin, 1, __ATOMIC_ACQUIRE)) ;
        hits++;
        __atomic_store_n(&spin, 0, __ATOMIC_RELEASE);
        if (i % 100 == 0) { H->snprintf(t, 40, "%d", i); n += (u64)t[0]; }
    }
    int v[6] = { 5, 4, 3, 2, 1, 0 };
    H->sort(v, 6, 4, cmp_nested);
    return (void *)((u64)arg * 2 + (u64)v[0]);
}
static void threads(void)
{
    u64 id[6];
    for (u64 i = 0; i < 6; i++) CHECK(H->thread(&id[i], worker, (void *)i), 0);
    u64 sum = 0;
    for (int i = 0; i < 6; i++) { void *r = 0; H->join(id[i], &r); sum += (u64)r; }
    CHECK(sum, 30);
    CHECK(shared, 18000);
    CHECK(hits, 18000);
}

/* ---- messages ---- */
static u64 guest_method(void *self, const char *sel, u64 a, u64 b) { (void)sel; return *(u64 *)((char *)self + 8) + a * b; }
void *guest_imp(void) { return (void *)guest_method; }
static void messages(void)
{
    u64 (*send)(void *, const char *, u64, u64) = (u64 (*)(void *, const char *, u64, u64))H->msgSend;
    double (*sendf)(void *, const char *, double) = (double (*)(void *, const char *, double))H->msgSend;
    for (int i = 0; i < 100; i++) {
        CHECK(send(H->objects[0], "guest", 6, 7), 142);
        CHECK(send(H->objects[1], "guest", 6, 7), 242);
        CHECK(send(H->objects[0], "host", 6, 7), 113);
    }
    CHECKF(sendf(H->objects[1], "half", 5.0), 2.5);
    CHECK(send(0, "guest", 6, 7), 0);
    CHECKF(sendf(0, "half", 5.0), 0.0);
}

/* ---- arithmetic ---- */
static u64 rotl(u64 v, int n) { return v << n | v >> (64 - n); }
__attribute__((noinline)) static u64 mix(u64 n)
{
    u64 a = 0x9e3779b97f4a7c15ull, b = 1, c = 0;
    for (u64 i = 0; i < n; i++) {
        a = rotl(a * 5, 7) * 9 + i;
        b ^= a >> 11; b += (u64)((unsigned char)a) * (unsigned short)b;
        c += (unsigned __int128)a * b >> 64;
        if ((int)c < (int)b) c -= i / ((a & 31) + 1);
        b = (b & 0xffff0000ffffull) | (u64)(signed char)a << 20;
    }
    return a ^ b ^ c;
}
__attribute__((noinline)) static double sse(int n)
{
    float v[64], w[64];
    for (int i = 0; i < 64; i++) { v[i] = (float)i * 0.5f; w[i] = 64.0f - (float)i; }
    double sum = 0;
    for (int k = 0; k < n; k++) {
        __m128 acc = _mm_setzero_ps();
        for (int i = 0; i < 64; i += 4) {
            __m128 a = _mm_loadu_ps(v + i), b = _mm_loadu_ps(w + i);
            __m128 m = _mm_cmplt_ps(a, b);
            acc = _mm_add_ps(acc, _mm_or_ps(_mm_and_ps(m, _mm_mul_ps(a, b)), _mm_andnot_ps(m, _mm_sub_ps(a, b))));
        }
        acc = _mm_add_ps(acc, _mm_shuffle_ps(acc, acc, 0x4e));
        acc = _mm_add_ps(acc, _mm_shuffle_ps(acc, acc, 0xb1));
        sum += _mm_cvtss_f32(acc) + _mm_cvtsd_f64(_mm_sqrt_sd(_mm_setzero_pd(), _mm_set_sd(k)));
    }
    return sum;
}
u64 host_mix(u64 n);
__attribute__((noinline)) static int fib(int n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }
__attribute__((noinline)) static u64 deep(u64 n) { volatile u64 k = n; return n ? deep(n - 1) + (k & 1) : 0; }
__attribute__((noinline)) static u64 deep_host(u64 n) { volatile u64 k = n; return n ? deep_host(n - 1) + (u64)H->sin_like((int)(k & 1)) : 0; }
static void sums(void)
{
    CHECK(mix(200000), H->objects[2]);
    u64 bits; double d = sse(2000); memcpy(&bits, &d, 8);
    CHECK(bits, (u64)H->objects[3]);
    CHECK(fib(24), 46368);
    CHECK(deep(40000), 20000);
    CHECK(deep_host(30000), 15000 * 3 + 15000 * 2);
}

/* ---- faults ---- */
static volatile u64 fault_seen;
static void handler(int sig, u64 addr) { fault_seen = addr + (u64)sig; H->longjmp(jb, 3); }
static void faults(void)
{
    H->on_fault((void *)handler);
    for (volatile int i = 0; i < 20; i++) {
        fault_seen = 0;
        int r = set_jump(jb);
        if (r == 0) { H->fault_page[4] = 1; r = -1; }
        CHECK(r, 3);
        CHECK(fault_seen, (u64)H->fault_page + 16 + 11);
    }
    int r = set_jump(jb);
    if (r == 0) r = *(volatile int *)0x10;
    CHECK(r, 3);
    CHECK(fault_seen, 0x10 + 11);
}


/* ---- indirect calls: a pointer that stays the same, one that alternates, and many ---- */
static u64 ic_a(u64 x) { return x * 3 + 1; }
static u64 ic_b(u64 x) { return x ^ 0x55; }
static u64 ic_c(u64 x) { return x - 7; }
/* volatile: keep the compiler from devirtualising the calls (it otherwise
   turns a constant function pointer into a direct call, and the time is gone) */
static u64 (*volatile ic_tbl[3])(u64) = { ic_a, ic_b, ic_c };
__attribute__((noinline)) static u64 ic_mono(u64 n) { u64 (*f)(u64) = ic_tbl[0]; u64 s = 0; for (u64 i = 0; i < n; i++) { s += f(i); f = ic_tbl[0]; } return s; }
__attribute__((noinline)) static u64 ic_two(u64 n, int alt) { u64 (*f)(u64) = alt ? ic_tbl[1] : ic_tbl[0]; u64 s = 0; for (u64 i = 0; i < n; i++) { s += f(i); f = (f == ic_tbl[0]) ? ic_tbl[1] : ic_tbl[0]; } return s; }
__attribute__((noinline)) static u64 ic_three(u64 n) { u64 s = 0; for (u64 i = 0; i < n; i++) s += ic_tbl[i % 3](i); return s; }
static u64 ic_sum(u64 n)
{
    u64 v = 0, t = H->now();
    v += ic_mono(n);
    H->speed("an indirect call, one target", H->now() - t, n);
    t = H->now();
    v += ic_two(n, 1);
    H->speed("an indirect call, two targets", H->now() - t, n);
    t = H->now();
    v += ic_three(n);
    H->speed("an indirect call, three targets", H->now() - t, n);
    return v;
}

static void speeds(void)
{
    u64 t = H->now();
    int k = 0;
    for (int i = 0; i < 1000000; i++) k += H->sin_like(i);
    H->speed("a call of a host function", H->now() - t, 1000000);
    u64 (*send)(void *, const char *, u64, u64) = (u64 (*)(void *, const char *, u64, u64))H->msgSend;
    t = H->now();
    for (int i = 0; i < 1000000; i++) k += (int)send(H->objects[0], "guest", 6, 7);
    H->speed("a message to a guest method", H->now() - t, 1000000);
    t = H->now();
    H->fold(weigh, 1000000);
    H->speed("a call back", H->now() - t, 1000000);
    t = H->now();
    mix(3000000);
    H->speed("a round of arithmetic", H->now() - t, 3000000);
    t = H->now();
    fib(27);
    H->speed("a guest call", H->now() - t, 832040);
    k += (int)ic_sum(1000000);
    static volatile int sink; sink = k;
}

/* ---- a program that makes code all the time, as Mono does: a method more, then all of them run ---- */
static void makes_code(void)
{
    /* mov ecx, 50; xor eax, eax; again: add eax, edi; dec ecx; jnz again; add eax, imm32; ret */
    static const unsigned char code[] = { 0xb9, 50, 0, 0, 0, 0x31, 0xc0, 0x01, 0xf8, 0xff, 0xc9, 0x75, 0xfa, 0x05, 0, 0, 0, 0, 0xc3 };
    unsigned char *c = H->code_pages(65536);
    int ok = 1;
    const u64 t = H->now();
    u64 calls = 0;
    for (int i = 0; i < 160; i++) {
        unsigned char *at = c + i * 64;
        memcpy(at, code, sizeof code);
        *(int *)(at + 14) = i;
        for (int round = 0; round < 8; round++)
            for (int k = 0; k <= i; k++, calls++)
                ok &= ((int (*)(int))(void *)(c + k * 64))(3) == 150 + k;
    }
    CHECK(ok, 1);
    H->speed("a call where code is being made", H->now() - t, calls);
}

int entry(const Host *host, u64 which)
{
    H = host;
    setjmp_at = (void *)host->setjmp;
    static void (*const all[])(void) = { calls, variadics, callbacks, jumps, own_code, threads, messages, sums, faults, speeds, makes_code };
    if (which >= sizeof all / sizeof *all) return 0;
    all[which]();
    return 1;
}
