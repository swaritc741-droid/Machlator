// The translator's core on its own: x86-64 code calls arm64 functions of every shape, is called back, jumps, faults,
// writes code of its own and runs on many threads. Built and run by run_core_test.py.
#include "core_test.h"

#include "ocerz/cpu.h"
#include "ocerz/mem.h"
#include "ocerz/mlr.h"
#include "ocerz/vm.h"

#include <elf.h>
#include <math.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#undef stderr
#undef stdout
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

/* a static program has no loader to ask */
void *dlsym(void *h, const char *name) { (void)h; (void)name; return NULL; }
int dladdr(const void *at, void *info) { (void)at; (void)info; return 0; }

static _Atomic int g_ok, g_bad;
static void check(int ok, const char *what, u64 got, u64 want)
{
    if (ok) { g_ok++; return; }
    if (g_bad++ < 40) printf("  FAILED %s: %lx, not %lx\n", what, got, want);
}
static u64 ten(u64 a, u32 b, signed char c, unsigned short d, u64 e, u64 f, u64 g, u32 h, signed char i, u64 j)
{ return a + 2 * b + (u64)(3 * c) + 4 * d + 5 * e + 6 * f + 7 * g + 8 * h + (u64)(long long)(9 * i) + 10 * j; }
static double mixed(int a, double b, float c, u64 d, double e, float f, double g, double h, float i, double j, float k, double l)
{ return a + 2 * b + 3 * c + 4 * (double)d + 5 * e + 6 * f + 7 * g + 8 * h + 9 * i + 10 * j + 11 * k + 12 * l; }
static signed char small_out(int v) { return (signed char)v; }
static int int_out(long long v) { return (int)v; }
static float float_out(float a, float b) { return a * b; }
static Pt pt(Pt p, double by) { return (Pt){ p.x * by, p.y * by }; }
static Col col(Col c, float by) { return (Col){ c.r * by, c.g * by, c.b * by, c.a * by }; }
static Rect rect(Rect r, double by) { return (Rect){ r.x * by, r.y * by, r.w * by, r.h * by }; }
static Range range(Range r, u64 by) { return (Range){ r.loc + by, r.len * by }; }
static Big big(Big b, u64 by) { Big o = { b.a + by, b.b + by, b.c + by }; b.a = b.b = b.c = 0; __asm__ volatile("" : : "r"(&b) : "memory"); return o; }
static Small small(Small s, int by) { return (Small){ s.a + by, (short)(s.b + by), (char)(s.c + by) }; }
/* The runtime's variadic functions take what arm64 Mac code passes: everything after the named arguments in eight-byte
 * slots on the stack, a long double as a double, and a va_list that points at such slots. */
static va_list slots_list(uint64_t *slots)
{
    va_list ap;
    memset(&ap, 0, sizeof ap);
    ap.__stack = slots;
    return ap;
}
static const char *no_long(const char *fmt, char *to)
{
    char *q = to;
    for (; *fmt; fmt++) if (*fmt != 'L') *q++ = *fmt;
    *q = 0;
    return to;
}
static int list_snprintf(char *to, u64 n, const char *fmt, uint64_t *slots) { char f[300]; return vsnprintf(to, n, no_long(fmt, f), slots_list(slots)); }
static int list_sscanf(const char *from, const char *fmt, uint64_t *slots) { return vsscanf(from, fmt, slots_list(slots)); }
__attribute__((naked)) static int mac_snprintf(char *to, u64 n, const char *fmt, ...) { __asm__("mov x3, sp\n b %0" : : "S"(list_snprintf)); }
__attribute__((naked)) static int mac_sscanf(const char *from, const char *fmt, ...) { __asm__("mov x2, sp\n b %0" : : "S"(list_sscanf)); }
static double fold(double (*f)(double, int, float), int n) { double a = 0; for (int i = 0; i < n; i++) a = f(a, i, 0.5f); return a; }
static Pt map_pt(Pt (*f)(Pt, int), Pt p, int n) { for (int i = 0; i < n; i++) p = f(p, i); return p; }
static Big map_big(Big (*f)(Big, int), Big p, int n) { for (int i = 0; i < n; i++) p = f(p, i); return p; }
static void *code_pages(u64 bytes)
{
    void *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    ocerz_mem_set_guest((u64)p, (u64)p + bytes, PROT_READ | PROT_WRITE | PROT_EXEC);
    return p;
}
static u64 no_signature(u64 a, u64 b) { return a + b; }
static double long_double(double v, int by) { return v * by; }
static int long_double_special(struct OcerzCPU *cpu, const struct OcerzHostFn *fn)
{
    (void)fn;
    u64 mant; uint16_t se;
    memcpy(&mant, (void *)(cpu->gpr[OCERZ_RSP] + 8), 8);
    memcpy(&se, (void *)(cpu->gpr[OCERZ_RSP] + 16), 2);
    extern double ocerz_f80_double(uint64_t mant, uint16_t se);
    double d = long_double(ocerz_f80_double(mant, se), (int)cpu->gpr[OCERZ_RDI]);
    memcpy(&cpu->xmm[0].lo, &d, 8);
    return OCERZ_HOST_RETURN;
}
static u64 call_raw(u64 (*f)(u64, u64, u64, u64, u64, u64, u64, u64)) { return f(1, 2, 3, 4, 5, 6, 7, 8); }
static u64 now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (u64)t.tv_sec * 1000000000ull + (u64)t.tv_nsec; }
static void speed(const char *what, u64 ns, u64 times) { printf("  %-32s %.1f ns\n", what, (double)ns / (double)times); }
static int sin_like(int i) { return i + 2; }

typedef struct { u64 cls, base; } Object;
static Object g_objects[2] = { { 0x1000, 100 }, { 0x2000, 200 } };
static u64 g_guest_imp;
static u64 host_method(void *self, const char *sel, u64 a, u64 b) { (void)sel; return ((Object *)self)->base + a + b; }
static double half(void *self, const char *sel, double v) { (void)self; (void)sel; return v / 2; }
static u64 lookup(uint64_t self, uint64_t sel, uint64_t *cls)
{
    *cls = ((Object *)self)->cls;
    const char *s = (const char *)sel;
    return !strcmp(s, "guest") ? g_guest_imp : !strcmp(s, "host") ? (u64)host_method : (u64)half;
}

static u64 g_handler;
static void on_fault(void *h) { g_handler = (u64)h; }
static int handles(int sig) { (void)sig; return g_handler != 0; }
static int deliver(struct OcerzCPU *cpu, int sig, uint64_t addr, int code, uint32_t err)
{
    (void)code; (void)err;
    const uint64_t sp = ((cpu->gpr[OCERZ_RSP] - 256) & ~15ull) - 8;
    *(uint64_t *)sp = cpu->rip;
    cpu->gpr[OCERZ_RSP] = sp;
    cpu->gpr[OCERZ_RDI] = (u64)sig;
    cpu->gpr[OCERZ_RSI] = addr;
    cpu->rip = g_handler;
    return 1;
}

static struct sigaction g_old[2];
static void on_signal(int sig, siginfo_t *si, void *ctx)
{
    if (ocerz_vm_fault(sig, si, ctx)) return;
    uint64_t rip = 0, gpr[16];
    ocerz_guest_state(ctx, &rip, gpr);
    const ucontext_t *uc = ctx;
    printf("signal %d at %p, pc %lx lr %lx, guest at %lx\n", sig, si->si_addr, (u64)uc->uc_mcontext.pc, (u64)uc->uc_mcontext.regs[30], (u64)rip);
    fflush(stdout);
    _exit(3);
}
static void signal_stack(void)
{
    stack_t ss = { .ss_sp = malloc(65536), .ss_size = 65536 };
    sigaltstack(&ss, NULL);
}
typedef struct { void *(*fn)(void *); void *arg; } Start;
static void *start(void *p) { Start s = *(Start *)p; free(p); signal_stack(); return s.fn(s.arg); }
static int thread(u64 *id, void *(*fn)(void *), void *arg)
{
    Start *s = malloc(sizeof *s);
    *s = (Start){ fn, arg };
    pthread_t t;
    int r = pthread_create(&t, NULL, start, s);
    *id = (u64)t;
    return r;
}
static int join(u64 id, void **out) { return pthread_join((pthread_t)id, out); }
static void log_line(const char *l) { printf("  [translator] %s\n", l); }

static u64 host_mix(u64 n)
{
    u64 a = 0x9e3779b97f4a7c15ull, b = 1, c = 0;
    for (u64 i = 0; i < n; i++) {
        a *= 5; a = (a << 7 | a >> 57) * 9 + i;
        b ^= a >> 11; b += (u64)((unsigned char)a) * (unsigned short)b;
        c += (u64)((unsigned __int128)a * b >> 64);
        if ((int)c < (int)b) c -= i / ((a & 31) + 1);
        b = (b & 0xffff0000ffffull) | (u64)(signed char)a << 20;
    }
    return a ^ b ^ c;
}
static double host_sse(int n)
{
    double sum = 0;
    for (int k = 0; k < n; k++) {
        float acc[4] = { 0 };
        for (int i = 0; i < 64; i++) {
            const float a = (float)i * 0.5f, b = 64.0f - (float)i;
            const float t = a < b ? a * b : a - b;
            acc[i & 3] = acc[i & 3] + t;
        }
        const float x = acc[0] + acc[2], y = acc[1] + acc[3];
        const float all = x + y;
        sum += (double)all + sqrt((double)k);
    }
    return sum;
}

/* The packer of the store's records (mlr_store.c): what it packs comes out the same, and damaged data is refused without a
 * byte written outside. */
size_t ocerz_lz4_pack_scratch(void);
size_t ocerz_lz4_pack(uint8_t *to, size_t room, const uint8_t *from, size_t n, void *scratch);
size_t ocerz_lz4_unpack(uint8_t *to, size_t room, const uint8_t *from, size_t n);

static void packer(void)
{
    enum { MOST = 200000, EDGE = 64 };
    uint8_t *in = malloc(MOST), *packed = malloc(MOST + EDGE), *out = malloc(MOST + EDGE);
    void *scratch = malloc(ocerz_lz4_pack_scratch());
    unsigned seed = 1;
#define RND() (seed = seed * 1103515245u + 12345u, seed >> 16)
    u64 wrong = 0, smaller = 0, outside = 0, refused = 0;
    for (int round = 0; round < 1200; round++) {
        size_t n = round < 80 ? (size_t)round : round % 100 == 0 ? MOST : RND() % 5000;
        const int kind = round % 6;
        for (size_t i = 0; i < n; i++)
            in[i] = kind == 0 ? 0 : kind == 1 ? (uint8_t)RND() : kind == 2 ? (uint8_t)(i % 3) :
                    kind == 3 ? (i > 40 && i / 16 % 4 ? in[i - 1 - i / 16 * 7 % 40] : (uint8_t)RND()) :
                    kind == 4 ? (uint8_t)(i / 300) : (uint8_t)"translated code of a program "[i % 29];
        if (kind == 5 && n > 100) in[n / 2] ^= 1;
        memset(packed, 0xa5, MOST + EDGE);
        const size_t room = round % 7 == 3 ? n / 3 : n;
        size_t z = ocerz_lz4_pack(packed, room, in, n, scratch);
        if (z > room) wrong++;
        for (int i = 0; i < EDGE; i++) outside += packed[room + i] != 0xa5;
        if (!z) { refused += kind != 1 && n > 200 && room == n; continue; }
        if (z < n / 2) smaller++;
        memset(out, 0x5a, n + EDGE);
        if (ocerz_lz4_unpack(out, n, packed, z) != n || memcmp(in, out, n)) wrong++;
        for (int bad = 0; bad < 6; bad++) {
            const size_t at = RND() % z;
            const uint8_t was = packed[at];
            packed[at] = (uint8_t)RND();
            const size_t r = ocerz_lz4_unpack(out, n, packed, bad & 1 ? z : RND() % (z + 1));
            if (r > n) wrong++;
            packed[at] = was;
        }
        for (int i = 0; i < EDGE; i++) outside += out[n + i] != 0x5a;
    }
    check(wrong == 0, "packed and unpacked again", wrong, 0);
    check(refused == 0, "what repeats is packed", refused, 0);
    check(outside == 0, "the packer stays in its buffers", outside, 0);
    check(smaller > 500, "what repeats gets smaller", smaller, 500);
    free(in); free(packed); free(out); free(scratch);
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 4096);
    FILE *f = fopen(argv[1], "rb");
    static char elf[1 << 20];
    const size_t n = f ? fread(elf, 1, sizeof elf, f) : 0;
    if (!n) { printf("no guest program\n"); return 1; }
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)elf;
    const Elf64_Phdr *ph = (const Elf64_Phdr *)(elf + eh->e_phoff);
    ocerz_mlr_log = log_line;
    struct OcerzVM *vm = ocerz_mlr_start(argc > 3 ? atoi(argv[3]) : 0);
    if (!vm || !vm->jit) { printf("the translator does not start\n"); return 1; }
    for (int i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type != PT_LOAD) continue;
        const u64 lo = ph[i].p_vaddr & ~0xfffull, hi = (ph[i].p_vaddr + ph[i].p_memsz + 0xfff) & ~0xfffull;
        if (mmap((void *)lo, hi - lo, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) { perror("mmap"); return 1; }
        memcpy((void *)ph[i].p_vaddr, elf + ph[i].p_offset, ph[i].p_filesz);
        if (ph[i].p_flags & PF_X) {
            mprotect((void *)lo, hi - lo, PROT_READ);
            ocerz_mem_set_guest(lo, hi, PROT_READ | PROT_EXEC);
        }
    }
    signal_stack();
    struct sigaction sa = { .sa_sigaction = on_signal, .sa_flags = SA_SIGINFO | SA_ONSTACK };
    sigaction(SIGSEGV, &sa, &g_old[0]);
    sigaction(SIGBUS, &sa, &g_old[1]);

#define FN(name, sig) ocerz_host_add((const void *)name, sig, #name, NULL, 0)
    FN(check, "v(ipLL)");
    FN(ten, "L(LubHLLLubL)");
    FN(mixed, "d(idfLdfddfdfd)");
    FN(small_out, "b(i)");
    FN(int_out, "i(l)");
    FN(float_out, "f(ff)");
    FN(pt, "{dd}({dd}d)");
    FN(col, "{ffff}({ffff}f)");
    FN(rect, "{dddd}({dddd}d)");
    FN(range, "{LL}({LL}L)");
    FN(big, "{LLL}({LLL}L)");
    FN(small, "{ihb}({ihb}i)");
    ocerz_host_add_va((const void *)mac_snprintf, "i(pLp)", "snprintf", OCERZ_VA_PRINTF, 2, 0);
    ocerz_host_add_va((const void *)list_snprintf, "i(pLpp)", "vsnprintf", OCERZ_VA_PRINTF, 2, 1);
    ocerz_host_add_va((const void *)mac_sscanf, "i(pp)", "sscanf", OCERZ_VA_SCANF, 1, 0);
    FN(qsort, "v(pLLc{i(pp)})");
    FN(fold, "d(c{d(dif)}i)");
    FN(map_pt, "{dd}(c{{dd}({dd}i)}{dd}i)");
    FN(map_big, "{LLL}(c{{LLL}({LLL}i)}{LLL}i)");
    ocerz_host_add((const void *)setjmp, NULL, "setjmp", ocerz_host_setjmp, 0);
    ocerz_host_add((const void *)longjmp, NULL, "longjmp", ocerz_host_longjmp, 0);
    FN(code_pages, "p(L)");
    FN(thread, "i(pc{p(p)}p)");
    FN(join, "i(Lp)");
    ocerz_host_add((const void *)lookup, NULL, "msgSend", ocerz_host_msgsend, OCERZ_HF_MSGSEND);
    ocerz_method_lookup = lookup;
    FN(host_method, "L(ppLL)");
    FN(half, "d(ppd)");
    ocerz_host_add((const void *)long_double, NULL, "long_double", long_double_special, 0);
    FN(call_raw, "L(p)");
    FN(on_fault, "v(p)");
    FN(now, "L()");
    FN(speed, "v(pLL)");
    FN(sin_like, "i(i)");
    ocerz_guest_handles = handles;
    ocerz_guest_fault = deliver;

    static Host h;
    h = (Host){ check, ten, mixed, small_out, int_out, float_out, pt, col, rect, range, big, small,
                mac_snprintf, (void *)list_snprintf, mac_sscanf,
                (void (*)(void *, u64, u64, int (*)(const void *, const void *)))qsort, fold, map_pt, map_big,
                (int (*)(void *))setjmp, (void *)longjmp, code_pages, thread, join,
                (u64 (*)(void *, const char *, ...))lookup, { &g_objects[0], &g_objects[1], 0, 0 }, no_signature,
                (double (*)(long double, int))long_double, call_raw, 0, on_fault, now, speed, sin_like };
    h.objects[2] = (void *)host_mix(200000);
    double d = host_sse(2000);
    memcpy(&h.objects[3], &d, 8);
    h.fault_page = mmap(NULL, 65536, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    /* guest_imp is found by its place in the symbol table */
    const Elf64_Shdr *sh = (const Elf64_Shdr *)(elf + eh->e_shoff);
    for (int i = 0; i < eh->e_shnum; i++) {
        if (sh[i].sh_type != SHT_SYMTAB) continue;
        const Elf64_Sym *sy = (const Elf64_Sym *)(elf + sh[i].sh_offset);
        const char *str = elf + sh[sh[i].sh_link].sh_offset;
        for (u64 k = 0; k < sh[i].sh_size / sizeof *sy; k++)
            if (!strcmp(str + sy[k].st_name, "guest_imp")) g_guest_imp = ocerz_guest_call(sy[k].st_value, NULL, 0);
    }
    int (*entry)(const Host *, u64) = (int (*)(const Host *, u64))ocerz_guest_callable(eh->e_entry, "i(pL)");
    static const char *const names[] = { "calls", "variadics", "callbacks", "jumps", "own code", "threads", "messages", "sums", "faults", "speeds", "makes code" };
    const int only = argc > 2 ? atoi(argv[2]) : -1;
    packer();
    for (u64 i = 0; i < 11; i++) {
        if (only >= 0 && (u64)only != i) continue;
        printf("%s\n", names[i]);
        entry(&h, i);
    }
    { extern unsigned long long ocerz_churn_refused; printf("  instructions refused a translation: %llu\n", ocerz_churn_refused); }
    printf("checks: %d good, %d bad\n", g_ok, g_bad);
    return g_bad != 0;
}
