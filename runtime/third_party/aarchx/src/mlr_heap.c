/*
 * The translator's own heap (Machlator): why there is one is said in include/ocerz/mlr_heap.h.
 *
 * Blocks of a few sizes, cut from areas of 1 MB and kept in a list for each size when they are given back; what is
 * larger than 64 KB is a mapping of its own. 16 bytes in front of a block say how much it holds.
 */
#define _GNU_SOURCE
#include "ocerz/types.h"

#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>

enum { HEAD = 16, SMALL = 1024, LARGE = 65536, CLASSES = SMALL / 16 + 1 + 6 * 4, AREA = 1 << 20 };

typedef struct Block {
    size_t room;            /* what it holds without this head; a mapping of its own: more than LARGE */
    struct Block *next;     /* while it is free */
} Block;
_Static_assert(sizeof(Block) == HEAD, "a block's data begin on 16 bytes");

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static Block *g_free[CLASSES];
static char *g_at, *g_end;

/* n: 1 ... LARGE. Up to 1 KB in steps of 16 bytes, then four sizes to each doubling. */
static int class_of(size_t n, size_t *room)
{
    if (n <= SMALL) {
        *room = (n + 15) & ~(size_t)15;
        return (int)(*room / 16);
    }
    const int top = 63 - __builtin_clzll((unsigned long long)n - 1);   /* 2^top < n <= 2^(top + 1) */
    const size_t step = (size_t)1 << (top - 2);
    const size_t steps = (n - ((size_t)1 << top) + step - 1) / step;   /* 1 ... 4 */
    *room = ((size_t)1 << top) + steps * step;
    return SMALL / 16 + (top - 10) * 4 + (int)steps;
}

static void *map(size_t n)
{
    void *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}
static size_t whole_pages(size_t n) { return (n + HEAD + 0x3fff) & ~(size_t)0x3fff; }

/* *fresh: the memory comes from the system and is zero */
static void *take(size_t n, int *fresh)
{
    *fresh = 1;
    if (n > SIZE_MAX / 2)
        return NULL;
    if (n > LARGE) {
        const size_t len = whole_pages(n);
        Block *b = map(len);
        if (!b)
            return NULL;
        b->room = len - HEAD;
        return b + 1;
    }
    size_t room;
    const int c = class_of(n ? n : 1, &room);
    ocerz_lock(&g_lock);
    Block *b = g_free[c];
    if (b) {
        g_free[c] = b->next;
        *fresh = 0;
    } else {
        if ((size_t)(g_end - g_at) < room + HEAD) {   /* the rest of the old area stays unused */
            char *area = map(AREA);
            if (!area) {
                ocerz_unlock(&g_lock);
                return NULL;
            }
            g_at = area;
            g_end = area + AREA;
        }
        b = (Block *)g_at;
        g_at += room + HEAD;
        b->room = room;
    }
    ocerz_unlock(&g_lock);
    return b + 1;
}

void *ocerz_malloc(size_t n)
{
    int fresh;
    return take(n, &fresh);
}

void *ocerz_calloc(size_t n, size_t size)
{
    size_t all;
    int fresh;
    if (__builtin_mul_overflow(n, size, &all))
        return NULL;
    void *p = take(all, &fresh);
    if (p && !fresh)
        memset(p, 0, all);
    return p;
}

void ocerz_free(void *p)
{
    if (!p)
        return;
    Block *b = (Block *)p - 1;
    if (b->room > LARGE) {
        munmap(b, b->room + HEAD);
        return;
    }
    size_t room;
    const int c = class_of(b->room, &room);
    ocerz_lock(&g_lock);
    b->next = g_free[c];
    g_free[c] = b;
    ocerz_unlock(&g_lock);
}

void *ocerz_realloc(void *p, size_t n)
{
    if (!p)
        return ocerz_malloc(n);
    Block *b = (Block *)p - 1;
    const size_t had = b->room;
    if (n <= had)
        return p;
    if (had > LARGE && n <= SIZE_MAX / 2) {
        const size_t len = whole_pages(n);
        Block *moved = mremap(b, had + HEAD, len, MREMAP_MAYMOVE);
        if (moved == MAP_FAILED)
            return NULL;
        moved->room = len - HEAD;
        return moved + 1;
    }
    void *q = ocerz_malloc(n);
    if (!q)
        return NULL;
    memcpy(q, p, had);
    ocerz_free(p);
    return q;
}

char *ocerz_strdup(const char *s)
{
    const size_t n = strlen(s) + 1;
    char *p = ocerz_malloc(n);
    if (p)
        memcpy(p, s, n);
    return p;
}
