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
#define CF_TGT    0x666666661042ull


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

static int g_fail, g_total, g_unsup, g_err, g_trap, g_exc_total, g_exc_ok;
/* failure counts per opcode hex, to summarise a shard without keeping every FAIL line */
#define FOPS_MAX 256
static char g_fop_key[FOPS_MAX][40];
static int g_fop_cnt[FOPS_MAX];
static int g_fop_n;
static void fop_note(const char *ophex)
{
    for (int i = 0; i < g_fop_n; i++)
        if (strcmp(g_fop_key[i], ophex) == 0) { g_fop_cnt[i]++; return; }
    if (g_fop_n < FOPS_MAX) {
        strncpy(g_fop_key[g_fop_n], ophex, sizeof g_fop_key[0] - 1);
        g_fop_key[g_fop_n][sizeof g_fop_key[0] - 1] = 0;
        g_fop_cnt[g_fop_n] = 1;
        g_fop_n++;
    }
}
static long long cur_tcid;
static char cur_ophex[64];
static sigjmp_buf g_jb;
static void segv(int sig) { (void)sig; siglongjmp(g_jb, 1); }

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : "/tmp/binit/cases_sample.txt";
    int maxn = argc > 2 ? atoi(argv[2]) : 0;
    FILE *f = fopen(path, "r");
    if (!f) { perror("open"); return 2; }
    if (arena_map() != 0) return 2;
    ocerz_vm_init(&g_vm);
    ocerz_vm_adopt(&g_vm);
    ocerz_mem_set_guest(CODE_BASE, CODE_BASE + CODE_SIZE, PROT_READ | PROT_EXEC);
    ocerz_mem_set_guest(0x666666660000ull, 0x666666660000ull + 0x2000, PROT_READ | PROT_EXEC);
    memset(ocerz_g2h(CODE_BASE), 0xcc, CODE_SIZE);
    *(uint8_t *)ocerz_g2h(DONE) = 0xf4;
    memset(ocerz_g2h(0x666666661000ull), 0x90, 0x1000);
    signal(SIGSEGV, segv); signal(SIGBUS, segv); signal(SIGILL, segv);
    OcerzCPU *cpu = &g_vm.cpu;
    char line[4096];
    int last_tcid = -1;
    uint64_t page_addr = 0;
    while (fgets(line, sizeof line, f)) {
        if (maxn && g_total >= maxn) break;
        long long tcid; unsigned long long undef;
        char ophex[64];
        unsigned long long ir[8], iflag, imemp, imemv;
        char fr[8][32]; char ffl[32], fmemp[8], fmemv[32]; char fex[48];
        fex[0] = 0;
        char *p = line, *end;
        tcid = strtoll(p, &end, 10); if (end==p) continue; p = end;
        while (*p==' ') p++;
        { char *q = ophex; while (*p && *p!=' ') *q++ = *p++; *q=0; }
        undef = strtoull(p, &end, 10); p = end;
        for (int i=0;i<8;i++) { while(*p==' ')p++; ir[i] = strtoull(p,&end,10); p=end; }
        while(*p==' ')p++; iflag = strtoull(p,&end,10); p=end;
        while(*p==' ')p++; imemp = strtoull(p,&end,10); p=end;
        while(*p==' ')p++; imemv = strtoull(p,&end,10); p=end;
        for (int i=0;i<8;i++) { while(*p==' ')p++; char *q=fr[i]; while(*p && *p!=' ') *q++=*p++; *q=0; }
        while(*p==' ')p++; { char *q=ffl; while(*p && *p!=' ') *q++=*p++; *q=0; }
        while(*p==' ')p++; { char *q=fmemp; while(*p && *p!=' ') *q++=*p++; *q=0; }
        while(*p==' ')p++; { char *q=fmemv; while(*p && *p!=' ') *q++=*p++; *q=0; }
        while(*p==' ')p++; { char *q=fex; while(*p && *p!=' ' && *p!='\n' && *p!='\r') *q++=*p++; *q=0; }

        if (tcid != last_tcid) {
            last_tcid = (int)tcid;
            for (;;) { uint64_t dp[64]; int k = ocerz_mem_disarm_range(G_LO, G_HI, dp, 64); if (k < 64) break; }
            int n = 0; unsigned char ob[32];
            for (const char *h = ophex; h[0] && h[1] && n < 30; h += 2) {
                char b[3] = { h[0], h[1], 0 };
                ob[n++] = (unsigned char)strtoul(b, NULL, 16);
            }
            uint64_t next = 0x666666661000ull;
            page_addr = next - (uint64_t)n;
            uint8_t *c = (uint8_t *)ocerz_g2h(page_addr);
            memcpy(c, ob, n);
            int64_t rel = (int64_t)(DONE - (next + 5));
            uint8_t *j = (uint8_t *)ocerz_g2h(next);
            j[0] = 0xe9; j[1] = (uint8_t)rel; j[2] = (uint8_t)(rel>>8); j[3] = (uint8_t)(rel>>16); j[4] = (uint8_t)(rel>>24);
            ocerz_jit_invalidate_all(&g_vm);
        }

        g_total++;
        ocerz_cpu_reset(cpu);
        static const int ridx[8] = { OCERZ_RAX, OCERZ_RBX, OCERZ_RCX, OCERZ_RDX, OCERZ_R8, OCERZ_R9, OCERZ_RBP, OCERZ_RSP };
        for (int i=0;i<8;i++) cpu->gpr[ridx[i]] = ir[i];
        cpu->rflags = iflag;
        if (imemp) *(uint64_t *)ocerz_g2h(MEM0_ADDR) = imemv;
        if (getenv("BINIT_HI8")) *(uint64_t *)ocerz_g2h(MEM0_ADDR + 8) = 0xC000000000000000ull;
        cpu->rip = page_addr;

        cur_tcid = tcid; strncpy(cur_ophex, ophex, sizeof cur_ophex - 1); cur_ophex[sizeof cur_ophex - 1] = 0;
        int rc = OCERZ_STEP_OK, steps = 0;
        volatile int crashed = 0;
        int use_interp = getenv("BINIT_INTERP") != NULL;
        if (sigsetjmp(g_jb, 1)) crashed = 1;
        else {
            while (cpu->rip != DONE && steps < 16) {
                rc = use_interp ? ocerz_interp_step(&g_vm, cpu) : ocerz_jit_step(&g_vm, cpu);
                steps++;
                if (rc != OCERZ_STEP_OK) break;
            }
        }
        int want_exc = (fex[0] && strcmp(fex, "-") != 0);
        if (want_exc) {
            /* Exception outcome: the dataset records that the instruction raised
               the named fault, not a final state.  AArchX reports it by stopping
               the step (FATAL / REDIRECT) or by delivering a signal. A normal
               completion is a mismatch in the opposite direction. */
            int got_exc = (crashed || rc != OCERZ_STEP_OK);
            g_exc_total++;
            if (got_exc) { g_exc_ok++; continue; }
            g_fail++; printf("FAIL tcid=%lld op=%s want-exc=%s but completed normally\n", tcid, ophex, fex);
            continue;
        }
        if (crashed) { g_trap++; printf("CRASH tcid=%lld %s\n", cur_tcid, cur_ophex); continue; }
        if (steps >= 16) { g_err++; printf("HANG tcid=%lld %s\n", tcid, ophex); continue; }
        if (rc != OCERZ_STEP_OK) { g_unsup++; printf("RC=%d tcid=%lld %s\n", rc, tcid, ophex); continue; }
        ocerz_flags_materialize(cpu);

        int bad = 0; char why[512]; why[0] = 0;
        for (int i=0;i<8;i++) {
            if (fr[i][0] == '-') continue;
            unsigned long long e = strtoull(fr[i], NULL, 10);
            if (cpu->gpr[ridx[i]] != e) {
                bad = 1; size_t l = strlen(why);
                snprintf(why + l, sizeof why - l, " r%d exp=%llx got=%llx;", i, e, (unsigned long long)cpu->gpr[ridx[i]]);
            }
        }
        if (ffl[0] != '-') {
            unsigned long long e = strtoull(ffl, NULL, 10);
            unsigned long long mask = 0;
            static const unsigned long long bits[6] = { OCERZ_CF, OCERZ_PF, OCERZ_AF, OCERZ_ZF, OCERZ_SF, OCERZ_OF };
            for (int i=0;i<6;i++) if (!(undef & (1ull << i))) mask |= bits[i];
            if ((e & mask) != (cpu->rflags & mask)) {
                bad = 1; size_t l = strlen(why);
                snprintf(why + l, sizeof why - l, " flag exp=%llx got=%llx mask=%llx;", e & mask, (unsigned long long)(cpu->rflags & mask), mask);
            }
        }
        if (fmemp[0] == '1' && fmemv[0] != '-') {
            unsigned long long e = strtoull(fmemv, NULL, 10);
            unsigned long long got = *(uint64_t *)ocerz_g2h(MEM0_ADDR);
            if (got != e) { bad = 1; size_t l = strlen(why); snprintf(why + l, sizeof why - l, " mem exp=%llx got=%llx;", e, got); }
        }
        if (bad) { g_fail++; fop_note(ophex); printf("FAIL tcid=%lld op=%s %s\n", tcid, ophex, why); }
    }
    for (int i = 0; i < g_fop_n; i++)
        printf("FAILOP %s %d\n", g_fop_key[i], g_fop_cnt[i]);
    printf("TOTAL %d FAIL %d UNSUP %d ERR %d TRAP %d EXC_WANT %d EXC_GOT %d\n",
           g_total, g_fail, g_unsup, g_err, g_trap, g_exc_total, g_exc_ok);
    return g_fail || g_err || g_trap;
}
