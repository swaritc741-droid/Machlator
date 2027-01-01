/*
 * Machlator's side of the store of translated code (src/tcache.c, tc_* in src/jit.c).
 *
 * The store keeps what the JIT makes of a program's own files, so that the next start of the game loads it instead of
 * translating it again. The original finds those files through its dyld. Here Machlator's loader maps them, at another
 * place in each run, and says so (ocerz_mlr_image): a block is kept under its image's identity and its offset in it,
 * with a hash of every byte of the program it was made from. A file that changed, or code patched in memory, is
 * translated anew; code a program makes while it runs (Mono, .NET) belongs to no image and is not kept.
 */
#include "ocerz/mlr_heap.h"
#include "ocerz/types.h"
#include "ocerz/dyld.h"
#include "ocerz/jit.h"
#include "ocerz/mlr.h"
#include "ocerz/tcache.h"

#include <pthread.h>
#include <stdatomic.h>
#include <string.h>

/* ---- the images ------------------------------------------------------------------------------------------------------ */

/* Entries are added at the end and never move: the JIT looks a constant up here for nearly every block it stores, with
 * its lock held, and takes no other. */
#define IMAGES 4096
static struct {
    _Atomic uint64_t lo, hi, id;
} g_image[IMAGES];
static _Atomic unsigned g_images, g_generation = 1;
static _Atomic uint64_t g_lowest = UINT64_MAX, g_highest;
static pthread_mutex_t g_image_lock = PTHREAD_MUTEX_INITIALIZER;

void ocerz_mlr_image(uint64_t lo, uint64_t hi, uint64_t ident)
{
    ocerz_lock(&g_image_lock);
    unsigned n = atomic_load(&g_images);
    if (!ident) {
        for (unsigned i = 0; i < n; i++)
            if (atomic_load(&g_image[i].lo) == lo)
                atomic_store(&g_image[i].hi, 0);
    } else if (n < IMAGES && lo < hi) {
        atomic_store(&g_image[n].lo, lo);
        atomic_store(&g_image[n].id, ident);
        atomic_store(&g_image[n].hi, hi);
        if (lo < atomic_load(&g_lowest))
            atomic_store(&g_lowest, lo);
        if (hi > atomic_load(&g_highest))
            atomic_store(&g_highest, hi);
        atomic_store(&g_images, n + 1);
    }
    atomic_fetch_add(&g_generation, 1);
    ocerz_unlock(&g_image_lock);
}

unsigned ocerz_dyld_generation(void) { return atomic_load_explicit(&g_generation, memory_order_acquire); }

int ocerz_dyld_image_ident(uint64_t addr, uint64_t *lo, uint64_t *hi, uint64_t *ident)
{
    if (addr < atomic_load_explicit(&g_lowest, memory_order_relaxed) ||
        addr >= atomic_load_explicit(&g_highest, memory_order_relaxed))
        return 0;
    unsigned n = atomic_load_explicit(&g_images, memory_order_acquire);
    for (unsigned i = n; i-- > 0;) {
        uint64_t end = atomic_load_explicit(&g_image[i].hi, memory_order_acquire);
        uint64_t start = atomic_load_explicit(&g_image[i].lo, memory_order_relaxed);
        if (addr < start || addr >= end)
            continue;
        *lo = start;
        *hi = end;
        *ident = atomic_load_explicit(&g_image[i].id, memory_order_relaxed);
        return 1;
    }
    return 0;
}

int ocerz_dyld_image_of_ident(uint64_t ident, uint64_t *lo, uint64_t *hi)
{
    unsigned n = atomic_load_explicit(&g_images, memory_order_acquire);
    for (unsigned i = 0; i < n; i++) {
        uint64_t end = atomic_load_explicit(&g_image[i].hi, memory_order_acquire);
        if (!end || atomic_load_explicit(&g_image[i].id, memory_order_relaxed) != ident)
            continue;
        *lo = atomic_load_explicit(&g_image[i].lo, memory_order_relaxed);
        *hi = end;
        return 1;
    }
    return 0;
}

/* ---- for the runtime ---------------------------------------------------------------------------------------------------- */

void ocerz_mlr_store(const char *dir, unsigned max_mb, unsigned min_free_mb)
{
    ocerz_tcache_configure(dir, max_mb, min_free_mb);
}

extern void ocerz_jit_tcache_final(void);   /* the flush, and a summary for OCERZ_TCACHE_LOG */

void ocerz_mlr_store_flush(void)
{
    if (ocerz_tcache_native())
        ocerz_jit_tcache_final();
}

/* One line for the log when something changed since the last: the writer calls it now and then, and the end of the run. */
void ocerz_mlr_store_report(void)
{
    static _Atomic unsigned long long said;
    unsigned long long n[4];
    ocerz_jit_store_counts(n);
    unsigned long long now = n[0] + n[1] + n[2] + n[3];
    if (!now || atomic_exchange(&said, now) == now)
        return;
    ocerz_mlr_logf("translated code: %llu pieces taken from storage, %llu translated now and kept (%llu could not be "
                   "written), %llu not usable any more, %llu that cannot be kept; %llu MiB in storage",
                   n[0], n[1], (unsigned long long)ocerz_tcache_dropped(), n[2], n[3],
                   (unsigned long long)(ocerz_tcache_bytes() >> 20));
}

/* ---- LZ4 -------------------------------------------------------------------------------------------------------------------
 * The records are packed as LZ4 blocks (the published block format: a token with two lengths, literals, a 16-bit distance
 * back; matches of at least four bytes, the last five bytes always literals and no match in the last twelve). The
 * original has them from Apple's compression library. */

#define HASH_BITS 12
size_t ocerz_lz4_pack_scratch(void) { return sizeof(uint32_t) << HASH_BITS; }

static inline uint32_t word_at(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static inline uint8_t *put_length(uint8_t *out, size_t n)
{
    for (; n >= 255; n -= 255)
        *out++ = 255;
    *out++ = (uint8_t)n;
    return out;
}

/* one sequence; back == 0: the last one, which has literals only. NULL when it does not fit. */
static uint8_t *put_sequence(uint8_t *out, const uint8_t *end, const uint8_t *literals, size_t n, size_t match, size_t back)
{
    if ((size_t)(end - out) < 1 + n / 255 + 1 + n + 2 + match / 255 + 1)
        return NULL;
    uint8_t *token = out++;
    *token = (uint8_t)((n < 15 ? n : 15) << 4);
    if (n >= 15)
        out = put_length(out, n - 15);
    memcpy(out, literals, n);
    out += n;
    if (!back)
        return out;
    *out++ = (uint8_t)back;
    *out++ = (uint8_t)(back >> 8);
    match -= 4;
    *token |= (uint8_t)(match < 15 ? match : 15);
    return match >= 15 ? put_length(out, match - 15) : out;
}

/* The packed size, or 0 when it does not fit into `room` (it is kept as it is then). */
size_t ocerz_lz4_pack(uint8_t *to, size_t room, const uint8_t *from, size_t n, void *scratch)
{
    uint32_t *last = scratch;   /* where four bytes with this hash were seen, + 1 */
    memset(last, 0, ocerz_lz4_pack_scratch());
    uint8_t *out = to;
    const uint8_t *const end = to + room;
    size_t at = 0, done = 0;
    while (n >= 13 && at < n - 12) {
        uint32_t w = word_at(from + at);
        uint32_t *slot = &last[(w * 2654435761u) >> (32 - HASH_BITS)];
        size_t seen = *slot;
        *slot = (uint32_t)at + 1;
        if (!seen || at - (seen - 1) > 65535 || word_at(from + seen - 1) != w) {
            at += 1 + ((at - done) >> 6);   /* what does not repeat is passed over faster and faster */
            continue;
        }
        size_t back = at - (seen - 1), len = 4;
        while (at + len < n - 5 && from[at + len] == from[at + len - back])
            len++;
        while (at > done && at > back && from[at - 1] == from[at - 1 - back]) {
            at--;
            len++;
        }
        out = put_sequence(out, end, from + done, at - done, len, back);
        if (!out)
            return 0;
        at += len;
        done = at;
    }
    out = put_sequence(out, end, from + done, n - done, 0, 0);
    return out ? (size_t)(out - to) : 0;
}

/* The size of what was packed, or 0 for data that is damaged or larger than `room`. */
size_t ocerz_lz4_unpack(uint8_t *to, size_t room, const uint8_t *from, size_t n)
{
    const uint8_t *p = from, *const end = from + n;
    size_t out = 0;
    while (p < end) {
        unsigned token = *p++;
        size_t len = token >> 4;
        if (len == 15) {
            unsigned more;
            do {
                if (p == end)
                    return 0;
                more = *p++;
                len += more;
            } while (more == 255);
        }
        if (len > (size_t)(end - p) || len > room - out)
            return 0;
        memcpy(to + out, p, len);
        out += len;
        p += len;
        if (p == end)
            return out;
        if (end - p < 2)
            return 0;
        size_t back = p[0] | (size_t)p[1] << 8;
        p += 2;
        if (!back || back > out)
            return 0;
        len = token & 15;
        if (len == 15) {
            unsigned more;
            do {
                if (p == end)
                    return 0;
                more = *p++;
                len += more;
            } while (more == 255);
        }
        len += 4;
        if (len > room - out)
            return 0;
        if (back >= len) {
            memcpy(to + out, to + out - back, len);
            out += len;
        } else {
            for (; len; len--, out++)   /* the match runs into what it makes */
                to[out] = to[out - back];
        }
    }
    return 0;   /* a block ends in literals */
}
