/*
 * diff64 -- 64-bit single-instruction differential: interpreter vs JIT.
 *
 * The 64-bit sibling of tests/diff32.c.  Every row of a BiNit-format case file
 * (tests/test_x86/binit_export.py output) seeds the same architectural state, runs one
 * x86-64 instruction through ocerz_interp_step and through ocerz_jit_step, and
 * compares the full result: 16 GPRs, materialized RFLAGS, RIP and the 16-byte
 * mem0 window.  A difference is a JIT-vs-interpreter bug by construction (the
 * interpreter is the reference).
 *
 * Skips a row when either side stops with a non-OK step code (exception rows
 * from the dataset): both sides must agree on whether the step completes, but
 * a step that faults on both is not an architectural comparison.
 *
 * Input: same line format as tests/test_x86/binit_harness.c
 *   tcid ophex undef r0..r7 flag memp memv (expected fields...)
 * Usage: diff64 <cases.txt> [max]
 */
#define _GNU_SOURCE
#include "ocerz/cpu.h"
#include "ocerz/flags.h"
#include "ocerz/interp.h"
#include "ocerz/jit.h"
#include "ocerz/mem.h"
#include "ocerz/vm.h"
#include "ocerz/syscall.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/mman.h>
#include <errno.h>
#include "ocerz/mlr.h"

#define G_LO      0x666600000000ull
#define G_SIZE    0x80000000ull
#define G_HI      (G_LO + G_SIZE)
#define CODE_BASE (G_LO + 0x100000ull)
#define CODE_SIZE 0x3000000ull
#define DONE      (G_LO + 0x7000000ull)
#define MEM0_ADDR 0x666666010100ull
#define MEM_WIN   0x666666010000ull
#define MEM_WIN_SIZE 0x2000

typedef struct {
    uint64_t gpr[16];
    uint64_t rflags;
    uint64_t rip;
    unsigned char mem[16];
} Snap;


/* main's memory model is identity (guest address == host address); this test's data lives in an
   AArchX arena at 0x6666_0000_0000 (a 2 GB flat guest window).  On a 38/39-bit VA host that window
   cannot be mapped at its guest addresses, so map it at a low host base and set ocerz_guest_base so
   every guest address translates by one delta (the original mem.c did the same with its arena). */
#define ARENA_HOST 0x40000000ull

static int arena_map(void)
{
    void *p = mmap((void *)(uintptr_t)ARENA_HOST, (size_t)(G_HI - G_LO), PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) {
        fprintf(stderr, "arena_map(%#llx, %#llx) failed: %d\n", (unsigned long long)ARENA_HOST,
                (unsigned long long)(G_HI - G_LO), errno);
        return -1;
    }
    ocerz_guest_base = ARENA_HOST - G_LO;
    ocerz_arena_lo = G_LO;
    ocerz_arena_hi = G_HI;
    return 0;
}

static OcerzVM g_vm;
static sigjmp_buf g_jb;
static volatile sig_atomic_t g_crashed;
static void on_segv(int s) { (void)s; g_crashed = 1; siglongjmp(g_jb, 1); }

static const int RIDX[8] = { OCERZ_RAX, OCERZ_RBX, OCERZ_RCX, OCERZ_RDX,
                             OCERZ_R8, OCERZ_R9, OCERZ_RBP, OCERZ_RSP };

static void snapshot(OcerzCPU *cpu, Snap *s)
{
    ocerz_flags_materialize(cpu);
    memcpy(s->gpr, cpu->gpr, sizeof s->gpr);
    s->rflags = cpu->rflags;
    s->rip = cpu->rip;
    memcpy(s->mem, ocerz_g2h(MEM0_ADDR), 16);
}

/* returns 1 when the step completed (reached DONE), 0 when either side stopped */
static int run_side(int use_jit, uint64_t page_addr, const unsigned long long *ir,
                    unsigned long long iflag, unsigned long long imemp,
                    unsigned long long imemv, Snap *out)
{
    OcerzCPU *cpu = &g_vm.cpu;
    ocerz_cpu_reset(cpu);
    for (int i = 0; i < 8; i++) cpu->gpr[RIDX[i]] = ir[i];
    cpu->rflags = iflag;
    memset(ocerz_g2h(MEM_WIN), 0, MEM_WIN_SIZE);
    if (imemp) *(uint64_t *)ocerz_g2h(MEM0_ADDR) = imemv;
    cpu->rip = page_addr;

    g_crashed = 0;
    int rc = OCERZ_STEP_OK, steps = 0;
    if (sigsetjmp(g_jb, 1)) g_crashed = 1;
    else {
        while (cpu->rip != DONE && steps < 16) {
            rc = use_jit ? ocerz_jit_step(&g_vm, cpu) : ocerz_interp_step(&g_vm, cpu);
            if (use_jit && rc == OCERZ_EUNSUP)   /* what vm.c's dispatcher does */
                rc = ocerz_interp_step(&g_vm, cpu);
            steps++;
            if (rc != OCERZ_STEP_OK) break;
        }
    }
    if (g_crashed || rc != OCERZ_STEP_OK || steps >= 16)
        return 0;
    snapshot(cpu, out);
    return 1;
}

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: %s <cases.txt> [max]\n", argv[0]); return 2; }
    FILE *f = fopen(argv[1], "r");
    if (!f) { perror("open"); return 2; }
    int maxn = argc > 2 ? atoi(argv[2]) : 0;

    if (arena_map() != 0) return 2;
    ocerz_vm_init(&g_vm);
    ocerz_vm_adopt(&g_vm);
    ocerz_mem_set_guest(CODE_BASE, CODE_BASE + CODE_SIZE, PROT_READ | PROT_EXEC);
    ocerz_mem_set_guest(0x666666660000ull, 0x666666660000ull + 0x2000, PROT_READ | PROT_EXEC);
    memset(ocerz_g2h(CODE_BASE), 0xcc, CODE_SIZE);
    *(uint8_t *)ocerz_g2h(DONE) = 0xf4;
    memset(ocerz_g2h(0x666666660000ull), 0x90, 0x2000);
    signal(SIGSEGV, on_segv); signal(SIGBUS, on_segv); signal(SIGILL, on_segv);

    char line[4096];
    int total = 0, diff = 0, skipped = 0, last_tcid = -1;
    uint64_t page_addr = 0;
    while (fgets(line, sizeof line, f)) {
        if (maxn && total >= maxn) break;
        long long tcid; char ophex[64];
        unsigned long long undef, ir[8], iflag, imemp, imemv;
        char *p = line, *end;
        tcid = strtoll(p, &end, 10); if (end == p) continue; p = end;
        while (*p == ' ') p++;
        { char *q = ophex; while (*p && *p != ' ') *q++ = *p++; *q = 0; }
        undef = strtoull(p, &end, 10); p = end;
        for (int i = 0; i < 8; i++) { while (*p == ' ') p++; ir[i] = strtoull(p, &end, 10); p = end; }
        while (*p == ' ') p++; iflag = strtoull(p, &end, 10); p = end;
        while (*p == ' ') p++; imemp = strtoull(p, &end, 10); p = end;
        while (*p == ' ') p++; imemv = strtoull(p, &end, 10); p = end;
        /* the trailing field is the dataset's exception_kind ('-' for a normal
           outcome).  An exception row has no final state to compare; the
           interp and JIT legitimately stop differently (e.g. syscall), so
           those rows are not a diff64 case. */
        {
            char *last = NULL;
            for (char *q = p; *q; q++)
                if (*q != ' ' && *q != '\n' && *q != '\t' &&
                    (q == p || q[-1] == ' ' || q[-1] == '\t'))
                    last = q;
            if (last && *last != '-' && *last != '\n') {
                skipped++;
                continue;
            }
        }
        (void)undef;

        if (tcid != last_tcid) {
            last_tcid = (int)tcid;
            for (;;) { uint64_t dp[64]; int k = ocerz_mem_disarm_range(G_LO, G_HI, dp, 64); if (k < 64) break; }
            ocerz_jit_invalidate_all(&g_vm);
            int n = 0; unsigned char ob[32];
            for (const char *h = ophex; h[0] && h[1] && n < 30; h += 2) {
                char b[3] = { h[0], h[1], 0 };
                ob[n++] = (unsigned char)strtoul(b, NULL, 16);
            }
            page_addr = 0x666666661000ull - (uint64_t)n;
            memcpy(ocerz_g2h(page_addr), ob, (size_t)n);
            int64_t rel = (int64_t)(DONE - (0x666666661000ull + 5));
            uint8_t *j = (uint8_t *)ocerz_g2h(0x666666661000ull);
            j[0] = 0xe9; j[1] = (uint8_t)rel; j[2] = (uint8_t)(rel >> 8);
            j[3] = (uint8_t)(rel >> 16); j[4] = (uint8_t)(rel >> 24);
        }

        Snap a, b;
        int oka = run_side(0, page_addr, ir, iflag, imemp, imemv, &a);
        int okb = run_side(1, page_addr, ir, iflag, imemp, imemv, &b);
        if (!oka || !okb) {
            skipped++;
            if (oka != okb) { diff++; printf("DIFF-EXIT tcid=%lld op=%s interp=%d jit=%d\n", tcid, ophex, oka, okb); }
            continue;
        }
        total++;
        /* undefined_flags mask from the dataset: bits CF,PF,AF,ZF,SF,OF (0..5).
           Flags the ISA leaves undefined are not compared. */
        uint64_t fbits[6] = { OCERZ_CF, OCERZ_PF, OCERZ_AF, OCERZ_ZF, OCERZ_SF, OCERZ_OF };
        uint64_t fmask = 0;
        for (int i = 0; i < 6; i++) if (!(undef & (1ull << i))) fmask |= fbits[i];
        int bad = 0;
        for (int i = 0; i < 16; i++) if (a.gpr[i] != b.gpr[i]) bad = 1;
        if (((a.rflags ^ b.rflags) & fmask) || a.rip != b.rip || memcmp(a.mem, b.mem, 16)) bad = 1;
        if (bad) {
            diff++;
            if (diff <= 30) {
                printf("DIFF tcid=%lld op=%s", tcid, ophex);
                for (int i = 0; i < 16; i++) if (a.gpr[i] != b.gpr[i])
                    printf(" gpr%d %llx!=%llx", i, (unsigned long long)a.gpr[i], (unsigned long long)b.gpr[i]);
                if (a.rflags != b.rflags) printf(" flags %llx!=%llx", (unsigned long long)a.rflags, (unsigned long long)b.rflags);
                if (a.rip != b.rip) printf(" rip %llx!=%llx", (unsigned long long)a.rip, (unsigned long long)b.rip);
                if (memcmp(a.mem, b.mem, 16)) printf(" mem");
                printf("\n");
            }
        }
    }
    printf("TOTAL %d DIFF %d SKIPPED %d\n", total, diff, skipped);
    return diff ? 1 : 0;
}
