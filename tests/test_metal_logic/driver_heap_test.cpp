// The driver's own heap (runtime/graphics/vulkan/driver_heap.hpp) on a PC: sizes, contents, blocks freed by other threads,
// threads that end, memory given back, also by trim() while others allocate. Built and run by run_metal_logic_test.py.
#include <errno.h>
#include <malloc.h>
#include <pthread.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "../../runtime/graphics/vulkan/driver_heap.hpp"

using namespace machlator::gfx::vk;

static int g_bad = 0;
#define CHECK(c)                                                    \
    do {                                                            \
        if (!(c)) {                                                 \
            printf("FAILED line %d: %s\n", __LINE__, #c);           \
            __atomic_fetch_add(&g_bad, 1, __ATOMIC_RELAXED);        \
        }                                                           \
    } while (0)

static unsigned next_rand(unsigned& s) { return s = s * 1664525u + 1013904223u, s >> 8; }

// A block filled with its own pattern; checked before it is freed, by whoever frees it.
struct Block {
    unsigned char* p;
    size_t n;
    unsigned char v;
};
static void fill(Block& b) { memset(b.p, b.v, b.n); }
static bool intact(const Block& b) {
    for (size_t i = 0; i < b.n; ++i) {
        if (b.p[i] != b.v) return false;
    }
    return true;
}
static size_t some_size(unsigned& s) {
    const unsigned r = next_rand(s) % 100;
    if (r < 70) return next_rand(s) % 256;
    if (r < 92) return next_rand(s) % 4096;
    if (r < 99) return next_rand(s) % 66000;
    return next_rand(s) % 300000;
}

static constexpr int kSlots = 512;
static Block g_shared[kSlots];
static pthread_mutex_t g_shared_mtx = PTHREAD_MUTEX_INITIALIZER;

static bool g_trim_on = false;
static void* trimmer(void*) {
    while (__atomic_load_n(&g_trim_on, __ATOMIC_ACQUIRE)) {
        driver_heap::trim();
        usleep(2000);
    }
    return nullptr;
}

static void* worker(void* a) {
    unsigned s = static_cast<unsigned>(reinterpret_cast<uintptr_t>(a)) * 7919u + 1u;
    static constexpr int kMine = 3000;
    auto* mine = static_cast<Block*>(calloc(kMine, sizeof(Block)));
    for (int i = 0; i < 400000; ++i) {
        Block& b = mine[next_rand(s) % kMine];
        if (b.p) {
            if (!intact(b)) CHECK(!"block changed by a stranger");
            const unsigned what = next_rand(s) % 10;
            if (what == 0) {  // grow or shrink
                const size_t n = some_size(s);
                const size_t both = n < b.n ? n : b.n;
                auto* q = static_cast<unsigned char*>(driver_heap::heap_realloc(b.p, n));
                if (n == 0) {
                    b.p = nullptr;
                    if (q) driver_heap::heap_free(q);
                    continue;
                }
                Block c{q, both, b.v};
                if (!intact(c)) CHECK(!"realloc lost contents");
                b.p = q;
                b.n = n;
                fill(b);
            } else if (what < 4) {  // another thread frees it
                pthread_mutex_lock(&g_shared_mtx);
                Block& sh = g_shared[next_rand(s) % kSlots];
                const Block old = sh;
                sh = b;
                pthread_mutex_unlock(&g_shared_mtx);
                b.p = nullptr;
                if (old.p) {
                    if (!intact(old)) CHECK(!"shared block changed");
                    driver_heap::heap_free(old.p);
                }
            } else {
                driver_heap::heap_free(b.p);
                b.p = nullptr;
            }
        } else {
            b.n = some_size(s);
            b.v = static_cast<unsigned char>(next_rand(s));
            if (next_rand(s) % 4 == 0) {
                b.p = static_cast<unsigned char*>(driver_heap::heap_calloc(1, b.n));
                Block z{b.p, b.n, 0};
                if (!intact(z)) CHECK(!"calloc is not zero");
            } else {
                b.p = static_cast<unsigned char*>(driver_heap::heap_malloc(b.n));
            }
            if (!b.p || (reinterpret_cast<uintptr_t>(b.p) & 15) != 0) CHECK(!"no block, or not aligned to 16");
            if (driver_heap::heap_usable_size(b.p) < b.n) CHECK(!"block too small");
            fill(b);
        }
    }
    for (int i = 0; i < kMine; ++i) {
        if (mine[i].p) driver_heap::heap_free(mine[i].p);
    }
    free(mine);
    return nullptr;
}

int main() {
    using namespace driver_heap;
    for (size_t n = 1; n <= kMost; ++n) {
        const int c = class_of(n);
        if (c < 0 || c >= kClasses || class_size(c) < n || (c > 0 && class_size(c - 1) >= n)) {
            printf("FAILED: size %zu gets class %d of %zu bytes\n", n, c, class_size(c));
            return 1;
        }
    }
    CHECK(class_size(kClasses - 1) == kMost);
    for (int c = 0; c < kClasses; ++c) CHECK(class_size(c) % 16 == 0);

    void* before = malloc(100);
    RealHeap real;
    real.malloc_fn = &malloc;
    real.free_fn = &free;
    real.realloc_fn = &realloc;
    real.usable_fn = [](const void* p) { return malloc_usable_size(const_cast<void*>(p)); };
    CHECK(trim() == 0);  // before there is a heap
    CHECK(start(real));
    CHECK(!start(real));
    CHECK(!ours(before) && !ours(nullptr));
    before = heap_realloc(before, 5000);  // the system's block stays the system's
    CHECK(!ours(before));
    heap_free(before);
    heap_free(nullptr);
    CHECK(heap_calloc(SIZE_MAX / 2, 4) == nullptr);
    void* a = heap_malloc(0);
    CHECK(a && ours(a));
    heap_free(a);
    void* big = heap_malloc(kMost + 1);
    CHECK(big && !ours(big));
    heap_free(big);

    for (int round = 0; round < 4; ++round) {  // later rounds take over the heaps of threads that ended
        pthread_t t[8], low;
        g_trim_on = round % 2 == 1;  // the phone is short of memory all the time
        if (g_trim_on) pthread_create(&low, nullptr, &trimmer, nullptr);
        const bool trims = g_trim_on;
        for (long i = 0; i < 8; ++i) pthread_create(&t[i], nullptr, &worker, reinterpret_cast<void*>(round * 8 + i + 1));
        for (auto& x : t) pthread_join(x, nullptr);
        __atomic_store_n(&g_trim_on, false, __ATOMIC_RELEASE);
        if (trims) pthread_join(low, nullptr);
    }
    for (Block& b : g_shared) {
        if (b.p) heap_free(b.p);
        b.p = nullptr;
    }
    const Stats s = stats();
    printf("heaps %llu, live %llu KiB, at most %llu MiB, addresses %llu MiB\n", (unsigned long long)s.heaps,
           (unsigned long long)(s.pages_live * 64), (unsigned long long)(s.pages_peak >> 4), (unsigned long long)(s.units_cut >> 4));
    CHECK(s.heaps <= 9);

    // A compile's worth of memory taken and freed by one thread goes back to the system, all but what is kept.
    const uint64_t live0 = stats().pages_live;
    static void* many[200000];
    for (auto*& p : many) memset(p = heap_malloc(1000), 1, 1000);
    const uint64_t live1 = stats().pages_live;
    for (auto* p : many) heap_free(p);
    CHECK(live1 - live0 > 2500);
    CHECK(stats().pages_live <= live0 + 4);
    CHECK(g_pool_kept[0] <= kKeepBytes && g_pool_kept[1] <= kKeepBytes);

    // Short of memory: what free pages keep goes back, live blocks stay, and the pages serve again.
    static Block some[2000];
    for (size_t i = 0; i < 2000; ++i) {
        some[i] = {static_cast<unsigned char*>(heap_malloc(100 + i * 9)), 100 + i * 9, static_cast<unsigned char>(i)};
        fill(some[i]);
    }
    const auto pages_there = [] {  // of the free pages of 64 KiB
        size_t n = 0;
        unsigned char in[kUnit / 4096];
        for (Page* p = g_pool[0]; p; p = p->next) {
            if (mincore(page_memory(p), kUnit, in) != 0) continue;
            for (const unsigned char c : in) n += c & 1;
        }
        return n;
    };
    const size_t kept = g_pool_kept[0] + g_pool_kept[1], there = pages_there();
    errno = 77;
    CHECK(trim() == kept && kept > 0);
    CHECK(errno == 77);
    CHECK(g_pool_kept[0] == 0 && g_pool_kept[1] == 0 && trim() == 0);
    printf("trim: %zu KiB given back; pages of free memory there: %zu before, %zu after\n", kept >> 10, there, pages_there());
    CHECK(pages_there() == 0);
    for (Block& b : some) CHECK(intact(b));
    for (auto*& p : many) memset(p = heap_malloc(1000), 1, 1000);
    for (Block& b : some) CHECK(intact(b));
    for (auto* p : many) heap_free(p);
    for (Block& b : some) heap_free(b.p);
    CHECK(g_pool_kept[0] <= kKeepBytes && g_pool_kept[1] <= kKeepBytes);

    // The compiles are over: settle() gives back what the free pages hold, but not while pages are still taken.
    {
        CHECK(g_pool_kept[0] > 0);            // the run above left free pages with their memory
        CHECK(settle() == 0);                 // pages were taken since the last look: the compiles may go on
        CHECK(g_pool_kept[0] > 0);
        const size_t held = g_pool_kept[0] + g_pool_kept[1];
        static void* busy[4000];
        for (auto*& p : busy) memset(p = heap_malloc(1000), 2, 1000);  // takes pages from the pool
        CHECK(settle() == 0);                 // still in use
        for (auto* p : busy) heap_free(p);    // pages come back, none is taken
        const size_t now = g_pool_kept[0] + g_pool_kept[1];
        errno = 55;
        CHECK(settle() == now && now > 0);    // nothing taken between two looks: given back
        CHECK(errno == 55);
        CHECK(g_pool_kept[0] == 0 && g_pool_kept[1] == 0 && pages_there() == 0);
        CHECK(settle() == 0);                 // nothing left to give
        for (auto*& p : busy) memset(p = heap_malloc(1000), 3, 1000);  // and the pages serve again
        for (auto* p : busy) {
            CHECK(static_cast<unsigned char*>(p)[999] == 3);
            heap_free(p);
        }
        printf("settle: %zu KiB held after the run, %zu KiB given back once no page was taken\n", held >> 10, now >> 10);
    }
    printf(g_bad ? "%d FAILED\n" : "driver heap: all checks passed\n", g_bad);
    return g_bad ? 1 : 0;
}
