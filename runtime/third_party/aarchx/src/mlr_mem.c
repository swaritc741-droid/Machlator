/*
 * Guest memory for Machlator: the process's own (see include/ocerz/mlr.h).
 *
 * A guest address is the host address, whoever mapped it. All this file keeps is which 4 KB pages hold x86 code, and,
 * for those the guest may write (the JIT of a game that has one), which of them the translator has read code from: such
 * a page is write-protected, the write faults, and the fault handler gives the page back and drops the translations of
 * it. The host's page size is asked for once: with 16 KB pages the protection covers four guest pages at a time.
 */
#include "ocerz/jit.h"
#include "ocerz/vm.h"
#include "ocerz/types.h"
#include "ocerz/mem.h"
#include "ocerz/mlr.h"

#include <fcntl.h>
#include <stdatomic.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

uint64_t ocerz_guest_base;
uint64_t ocerz_guest_slide;
uint64_t ocerz_low_base;
uint64_t ocerz_top_base;
/* every address a process can have: a fault anywhere may be the guest's */
uint64_t ocerz_arena_lo = 0x1000;
uint64_t ocerz_arena_hi = 1ull << 47;
int ocerz_low_spec_ok;
uint8_t *ocerz_commpage;
uint8_t *ocerz_pin_map;
int ocerz_wine_process;

uint8_t *ocerz_pg_top[1u << 17];

static pthread_mutex_t g_map_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int g_armed;

#define LEAF_BYTES ((size_t)1 << 18)

static uint64_t host_page(void)
{
    static uint64_t size;
    if (!size)
        size = (uint64_t)sysconf(_SC_PAGESIZE);
    return size;
}

static uint8_t *leaf_of(uint64_t a, int make)
{
    if (a >> 47)
        return NULL;
    uint8_t **at = &ocerz_pg_top[a >> 30];
    if (!*at && make) {
        void *p = mmap(NULL, LEAF_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED)
            return NULL;
        __atomic_store_n(at, (uint8_t *)p, __ATOMIC_RELEASE);
    }
    return *at;
}

void ocerz_mem_set_guest(uint64_t lo, uint64_t hi, int prot)
{
    lo &= ~0xfffull;
    hi = (hi + 0xfff) & ~0xfffull;
    uint8_t now = prot & PROT_EXEC ? OCERZ_PG_EXEC | (prot & PROT_WRITE ? OCERZ_PG_WRITE : 0) : 0;
    int was_code = 0;
    ocerz_lock(&g_map_lock);
    for (uint64_t p = lo; p < hi;) {
        uint8_t *leaf = leaf_of(p, now != 0);
        if (!leaf) {   /* nothing of this gigabyte is known: go on behind it */
            p = (p | 0x3fffffff) + 1;
            continue;
        }
        uint8_t *f = &leaf[(p >> 12) & 0x3ffff];
        if (*f & OCERZ_PG_ARMED)
            atomic_fetch_sub_explicit(&g_armed, 1, memory_order_relaxed);
        was_code |= *f & OCERZ_PG_EXEC;
        __atomic_store_n(f, now, __ATOMIC_RELEASE);
        p += 0x1000;
    }
    ocerz_unlock(&g_map_lock);
    /* A program that makes code at run time opens the pages for writing and closes them again: what was translated from
     * them before may be old. */
    if (was_code && ocerz_vm_process())
        ocerz_jit_invalidate_range(ocerz_vm_process(), lo, hi - lo);
}

/* ---- writes to code that has been translated ---------------------------------------------------------------------- */

int ocerz_mem_arm_exec(uint64_t lo, uint64_t hi)
{
    if (hi <= lo)
        return 0;
    const uint64_t size = host_page();
    int n = 0;
    for (uint64_t p = lo & ~(size - 1); p < hi; p += size) {
        unsigned f = 0;
        for (uint64_t g = p; g < p + size; g += 0x1000)
            f |= ocerz_page_flags(g);
        if ((f & (OCERZ_PG_EXEC | OCERZ_PG_WRITE | OCERZ_PG_ARMED)) != (OCERZ_PG_EXEC | OCERZ_PG_WRITE))
            continue;
        ocerz_lock(&g_map_lock);
        uint8_t *leaf = leaf_of(p, 0);
        uint8_t *at = leaf ? &leaf[(p >> 12) & 0x3ffff] : NULL;
        if (at && !(*at & OCERZ_PG_ARMED) && mprotect((void *)(uintptr_t)p, size, PROT_READ) == 0) {
            __atomic_store_n(at, *at | OCERZ_PG_ARMED, __ATOMIC_RELEASE);
            atomic_fetch_add_explicit(&g_armed, 1, memory_order_relaxed);
            n++;
        }
        ocerz_unlock(&g_map_lock);
    }
    return n;
}

static int disarm_page(uint64_t page, uint64_t size)
{
    int hit = 0;
    ocerz_lock(&g_map_lock);
    uint8_t *leaf = leaf_of(page, 0);
    uint8_t *at = leaf ? &leaf[(page >> 12) & 0x3ffff] : NULL;
    if (at && (*at & OCERZ_PG_ARMED)) {
        if (mprotect((void *)(uintptr_t)page, size, PROT_READ | PROT_WRITE) == 0) {
            __atomic_store_n(at, *at & (uint8_t)~OCERZ_PG_ARMED, __ATOMIC_RELEASE);
            atomic_fetch_sub_explicit(&g_armed, 1, memory_order_relaxed);
            hit = 1;
        }
    } else if (at && (*at & OCERZ_PG_WRITE)) {
        hit = 2;   /* another thread's write gave it back meanwhile */
    }
    ocerz_unlock(&g_map_lock);
    return hit;
}

int ocerz_mem_exec_write_fault(uint64_t gaddr)
{
    const uint64_t size = host_page();
    return disarm_page(gaddr & ~(size - 1), size);
}

int ocerz_mem_disarm_range(uint64_t lo, uint64_t hi, uint64_t *pages, int max)
{
    if (hi <= lo || !ocerz_mem_armed_any())
        return 0;
    const uint64_t size = host_page();
    int n = 0;
    for (uint64_t p = lo & ~(size - 1); p < hi && n < max; p += size)
        if ((ocerz_page_flags(p) & OCERZ_PG_ARMED) && disarm_page(p, size) == 1)
            pages[n++] = p;
    return n;
}

int ocerz_mem_armed_any(void) { return atomic_load_explicit(&g_armed, memory_order_relaxed) > 0; }

/* ---- what is at an address ----------------------------------------------------------------------------------------- */

/* where process_vm_readv is missing (qemu's user emulation): write() says EFAULT for memory it cannot read */
static size_t read_by_pipe(void *to, uint64_t from, size_t n)
{
    int fd[2];
    if (syscall(SYS_pipe2, fd, O_CLOEXEC | O_NONBLOCK) != 0)
        return 0;
    size_t done = 0;
    while (done < n) {
        size_t part = 4096 - ((from + done) & 4095);
        if (part > n - done)
            part = n - done;
        ssize_t w = write(fd[1], (const void *)(uintptr_t)(from + done), part);
        if (w <= 0 || read(fd[0], (char *)to + done, (size_t)w) != w)
            break;
        done += (size_t)w;
    }
    close(fd[0]);
    close(fd[1]);
    return done;
}

size_t ocerz_safe_read(void *to, uint64_t from, size_t n)
{
    struct iovec here = { to, n }, there = { (void *)(uintptr_t)from, n };
    ssize_t got = syscall(SYS_process_vm_readv, getpid(), &here, 1ul, &there, 1ul, 0ul);
    if (got < 0 && errno == ENOSYS)
        return read_by_pipe(to, from, n);
    return got < 0 ? 0 : (size_t)got;
}

int ocerz_addr_readable(uint64_t gaddr)
{
    uint8_t b;
    return gaddr >= 0x1000 && !(gaddr >> 47) && ocerz_safe_read(&b, gaddr, 1) == 1;
}

int ocerz_addr_committed(uint64_t gaddr) { return ocerz_addr_readable(gaddr) ? 1 : 0; }

int ocerz_addr_prot(uint64_t gaddr)
{
    if (!ocerz_addr_readable(gaddr))
        return -1;
    unsigned f = ocerz_page_flags(gaddr);
    return PROT_READ | (f & OCERZ_PG_EXEC ? PROT_EXEC : 0) | (f & OCERZ_PG_WRITE ? PROT_WRITE : 0);
}

int ocerz_commit_fault_page(uint64_t gaddr)
{
    (void)gaddr;
    return 0;
}

unsigned ocerz_host_region_prot(uint64_t gaddr, uint64_t *base, uint64_t *size)
{
    (void)gaddr;
    if (base) *base = 0;
    if (size) *size = 0;
    return ~0u;
}

/* ---- host code: the mappings that can be executed, read again only for an address none of them holds ------------- */

static struct { uint64_t lo, hi; } g_text[1024];
static int g_text_n;
static pthread_mutex_t g_text_lock = PTHREAD_MUTEX_INITIALIZER;

/* /proc/self/maps line by line, without the C library's streams, which take memory; -1: the end */
typedef struct { int fd, at, n; char buf[4096]; } Lines;
static int line_of(Lines *in, char *line, int size)
{
    for (int len = 0;;) {
        if (in->at == in->n) {
            in->at = 0;
            in->n = (int)TEMP_FAILURE_RETRY(read(in->fd, in->buf, sizeof in->buf));
            if (in->n <= 0) {
                in->n = 0;
                return -1;
            }
        }
        const char c = in->buf[in->at++];
        if (c == '\n') {
            line[len] = '\0';
            return len;
        }
        if (len < size - 1)
            line[len++] = c;
    }
}

static int text_has(uint64_t a)
{
    for (int i = 0; i < g_text_n; i++)
        if (a >= g_text[i].lo && a < g_text[i].hi)
            return 1;
    return 0;
}

int ocerz_host_code(uint64_t a)
{
    if (a < 0x1000 || a >> 47 || (a & 3) || ocerz_guest_code(a))
        return 0;
    ocerz_lock(&g_text_lock);
    int hit = text_has(a);
    if (!hit) {
        Lines in = { .fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC) };
        if (in.fd >= 0) {
            char line[128];
            g_text_n = 0;
            while (line_of(&in, line, sizeof line) >= 0) {
                char *end;
                uint64_t lo = strtoull(line, &end, 16), hi = *end == '-' ? strtoull(end + 1, &end, 16) : 0;
                if (hi <= lo || end[0] != ' ' || end[3] != 'x')
                    continue;
                /* neighbours are one: the area of the translations can be in thousands of pieces */
                if (g_text_n && g_text[g_text_n - 1].hi == lo) {
                    g_text[g_text_n - 1].hi = hi;
                } else if (g_text_n < (int)(sizeof g_text / sizeof g_text[0])) {
                    g_text[g_text_n].lo = lo;
                    g_text[g_text_n].hi = hi;
                    g_text_n++;
                }
            }
            close(in.fd);
            hit = text_has(a);
        }
    }
    ocerz_unlock(&g_text_lock);
    return hit;
}

/* ---- memory for guest stacks --------------------------------------------------------------------------------------- */

uint64_t ocerz_map_anywhere(uint64_t len, int prot)
{
    void *p = mmap(NULL, len, prot & (PROT_READ | PROT_WRITE), MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return p == MAP_FAILED ? 0 : (uint64_t)(uintptr_t)p;
}

int ocerz_unmap(uint64_t gaddr, uint64_t len)
{
    return munmap((void *)(uintptr_t)gaddr, len) == 0 ? OCERZ_OK : OCERZ_ENOMEM;
}
