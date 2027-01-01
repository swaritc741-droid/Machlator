/*
 * fxstep -- run ONE x86_64 instruction through the AArchX JIT and print the
 * full architectural before/after state as a JSON line, for Focaccia
 * (https://github.com/TUM-DSE/focaccia) symbolic validation.
 *
 * Input (one case per stdin line):
 *   id ophex rflags memv rax rbx rcx rdx rsi rdi rbp rsp r8 r9 r10 r11 r12 r13 r14 r15
 * where memv is the 8-byte little-endian value placed at MEM0_ADDR
 * (BiNit's operand address) and 0 means the memory operand is not used.
 *
 * Output: one JSON object per line:
 *   {"id":..,"pc":"0x..","bytes":"48..","before_rip":..,"before_flags":..,
 *    "before":{16 GPR},"after":{16 GPR},"after_flags":..,"after_rip":..,
 *    "mem_before":"<hex16>","mem_after":"<hex16>"}
 */
#include "ocerz/cpu.h"
#include "ocerz/flags.h"
#include "ocerz/interp.h"
#include "ocerz/jit.h"
#include "ocerz/mem.h"
#include "ocerz/vm.h"
#include "ocerz/mlr.h"
#include "ocerz/syscall.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <signal.h>
#include <setjmp.h>
#include <sys/mman.h>

/* Low addresses: Focaccia's miasm-based disassembler reads through a stream
 * whose length is 0xFFFFFFFF, so the program counter must stay below 4 GB. */
#define G_LO      0x00100000ull
#define G_SIZE    0x80000000ull
#define G_HI      (G_LO + G_SIZE)
#define CODE_BASE (G_LO + 0x100000ull)
#define CODE_SIZE 0x3000000ull
#define DONE      (G_LO + 0x7000000ull)
#define NEXT      (CODE_BASE + 0x4000ull)
#define MEM_WIN   0x01000000ull
#define MEM0_ADDR (MEM_WIN + 0x100ull)
#define MEM_WIN_SIZE 0x2000

static OcerzVM g_vm;
static sigjmp_buf g_jb;
static volatile sig_atomic_t g_crashed;
static void on_segv(int s) { (void)s; g_crashed = 1; siglongjmp(g_jb, 1); }

static const int RIDX[16] = { OCERZ_RAX, OCERZ_RBX, OCERZ_RCX, OCERZ_RDX, OCERZ_RSI,
                              OCERZ_RDI, OCERZ_RBP, OCERZ_RSP, OCERZ_R8, OCERZ_R9,
                              OCERZ_R10, OCERZ_R11, OCERZ_R12, OCERZ_R13, OCERZ_R14,
                              OCERZ_R15 };
static const char *RNAMES[16] = { "RAX","RBX","RCX","RDX","RSI","RDI","RBP","RSP",
                                  "R8","R9","R10","R11","R12","R13","R14","R15" };

static void hex(const unsigned char *b, size_t n, char *out)
{
    static const char *d = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[2*i] = d[b[i] >> 4];
        out[2*i+1] = d[b[i] & 15];
    }
    out[2*n] = 0;
}

int main(int argc, char **argv)
{
    FILE *f = stdin;
    if (argc > 1) { f = fopen(argv[1], "r"); if (!f) { perror("open"); return 2; } }
    if (ocerz_mem_init(G_LO, G_HI) != OCERZ_OK) { fprintf(stderr, "mem_init failed\n"); return 2; }
    if (ocerz_map_fixed(CODE_BASE, CODE_SIZE, PROT_READ | PROT_WRITE) != OCERZ_OK ||
        ocerz_map_fixed(DONE, 0x1000, PROT_READ | PROT_WRITE) != OCERZ_OK ||
        ocerz_map_fixed(MEM_WIN, MEM_WIN_SIZE, PROT_READ | PROT_WRITE) != OCERZ_OK) {
        fprintf(stderr, "map_fixed failed\n"); return 2;
    }
    memset(ocerz_g2h(CODE_BASE), 0xcc, CODE_SIZE);
    *(uint8_t *)ocerz_g2h(DONE) = 0xf4;

    ocerz_vm_init(&g_vm);
    ocerz_vm_adopt(&g_vm);
    signal(SIGSEGV, on_segv); signal(SIGBUS, on_segv); signal(SIGILL, on_segv);
    OcerzCPU *cpu = &g_vm.cpu;

    char line[8192];
    int n = 0;
    while (fgets(line, sizeof line, f)) {
        long long id = 0; char ophex[64] = {0};
        unsigned long long rflags = 0, memv = 0, g[16] = {0};
        char *p = line, *e;
        id = strtoll(p, &e, 10); if (e == p) continue; p = e;
        while (*p == ' ') p++;
        { char *q = ophex; while (*p && *p != ' ' && *p != '\n') *q++ = *p++; *q = 0; }
        while (*p == ' ') p++; rflags = strtoull(p, &e, 16); p = e;
        while (*p == ' ') p++; memv = strtoull(p, &e, 16); p = e;
        for (int i = 0; i < 16; i++) { while (*p == ' ') p++; g[i] = strtoull(p, &e, 16); p = e; }
        if (*(p - 1) == '\n') continue;

        int nb = (int)strlen(ophex) / 2;
        if (nb <= 0 || nb > 15) continue;
        unsigned char ob[16];
        for (int i = 0; i < nb; i++) { char b[3] = { ophex[2*i], ophex[2*i+1], 0 }; ob[i] = (unsigned char)strtoul(b, NULL, 16); }

        uint64_t next = NEXT;
        uint64_t pc = next - (uint64_t)nb;
        /* disarm first: a page holding a live JIT block is write-protected */
        { uint64_t dp[64]; for (;;) { int k = ocerz_mem_disarm_all(dp, 64); if (k < 64) break; } }
        ocerz_jit_invalidate_all(&g_vm);
        uint8_t *c = (uint8_t *)ocerz_g2h(pc);
        memcpy(c, ob, (size_t)nb);
        int64_t rel = (int64_t)(DONE - (next + 5));
        uint8_t *j = (uint8_t *)ocerz_g2h(next);
        j[0] = 0xe9; j[1] = (uint8_t)rel; j[2] = (uint8_t)(rel >> 8); j[3] = (uint8_t)(rel >> 16); j[4] = (uint8_t)(rel >> 24);

        memset(ocerz_g2h(MEM_WIN), 0, MEM_WIN_SIZE);
        *(uint64_t *)ocerz_g2h(MEM0_ADDR) = memv;

        char mb0[33], ma0[33];
        hex((unsigned char *)ocerz_g2h(MEM0_ADDR), 16, mb0);   /* before the step */

        ocerz_cpu_reset(cpu);
        for (int i = 0; i < 16; i++) cpu->gpr[RIDX[i]] = g[i];
        cpu->rflags = rflags;
        cpu->rip = pc;
        g_crashed = 0;
        int rc = OCERZ_STEP_OK, steps = 0;
        if (sigsetjmp(g_jb, 1)) g_crashed = 1;
        else {
            while (cpu->rip != DONE && steps < 8) { rc = ocerz_jit_step(&g_vm, cpu); steps++; if (rc != OCERZ_STEP_OK) break; }
        }
        if (g_crashed || rc != OCERZ_STEP_OK || steps >= 8) {
            printf("{\"id\":%lld,\"error\":\"%s\",\"rc\":%d}\n", id, g_crashed ? "crash" : (rc != OCERZ_STEP_OK ? "rc" : "hang"), rc);
            fflush(stdout); continue;
        }
        ocerz_flags_materialize(cpu);

        hex((unsigned char *)ocerz_g2h(MEM0_ADDR), 16, ma0);

        printf("{\"id\":%lld,\"pc\":\"0x%llx\",\"bytes\":\"%s\",\"before_flags\":\"0x%llx\",\"after_flags\":\"0x%llx\","
               "\"after_rip\":\"0x%llx\",\"mem_before\":\"%s\",\"mem_after\":\"%s\",\"before\":{",
               id, (unsigned long long)pc, ophex, rflags, (unsigned long long)cpu->rflags,
               (unsigned long long)cpu->rip, mb0, ma0);
        for (int i = 0; i < 16; i++)
            printf("%s\"%s\":\"0x%llx\"", i ? "," : "", RNAMES[i], (unsigned long long)g[i]);
        printf("},\"after\":{");
        for (int i = 0; i < 16; i++)
            printf("%s\"%s\":\"0x%llx\"", i ? "," : "", RNAMES[i], (unsigned long long)cpu->gpr[RIDX[i]]);
        printf("}}\n");
        fflush(stdout);
        n++;
    }
    return 0;
}
