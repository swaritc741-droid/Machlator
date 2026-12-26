#pragma once

// A heap of its own for the Vulkan driver (Turnip only; on by default, MACHLATOR_DRIVER_HEAP=0 turns it off).
//
// Turnip's shader compiler makes and frees millions of small blocks per pipeline, on several threads at once, and
// Android's allocator (scudo) checks and locks for every one of them. vk_driver_hook.cpp points the driver's own imports
// of malloc / free / ... here; nobody else in the process is touched.
//
// How it works: address space is reserved once. It is cut into units of 64 KiB; a page is 1 unit (blocks up to 8 KiB) or
// 8 units (up to 64 KiB) and holds blocks of one size. Every thread has a heap that owns pages and takes blocks from
// them without a lock. A block freed by another thread goes onto its page's second list (atomic), which the owner
// collects when it runs out. A page without live blocks goes back to the pool, whose memory beyond kKeepBytes is given
// back to the system. A heap whose thread ended is taken over, with its pages, by the next new thread.
//
// Blocks above 64 KiB and aligned requests stay with the system's allocator, and a pointer from outside the reserved
// range is always handed to it: blocks the driver made before the switch, or got from libc (strdup, getline), are freed
// where they came from.
//
// Needs libc only (no C++ runtime), like the hook that uses it; tests/test_metal_logic/driver_heap_test.cpp runs it on a PC.

#include <errno.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>

namespace machlator::gfx::vk::driver_heap {

constexpr size_t kUnitShift = 16;
constexpr size_t kUnit = size_t{1} << kUnitShift;
constexpr size_t kArenaBytes = size_t{4} << 30;
constexpr size_t kUnits = kArenaBytes >> kUnitShift;
constexpr size_t kSmallMost = 8 * 1024;    // pages of one unit
constexpr size_t kMost = 64 * 1024;        // pages of kBigUnits units
constexpr uint32_t kBigUnits = 8;
constexpr size_t kKeepBytes = 32u << 20;   // free pages whose memory stays (per page size)
constexpr int kClasses = 44;

struct RealHeap {
    void* (*malloc_fn)(size_t) = nullptr;
    void (*free_fn)(void*) = nullptr;
    void* (*realloc_fn)(void*, size_t) = nullptr;
    size_t (*usable_fn)(const void*) = nullptr;
};

struct Heap;
struct Page {
    void* free = nullptr;        // owner's list
    void* freed_outside = nullptr;  // atomic: blocks other threads freed
    Heap* owner = nullptr;
    Page* next = nullptr;        // in the owner's list of the class, or in the pool
    Page* prev = nullptr;
    uint32_t used = 0;           // blocks handed out and not back on `free`
    uint32_t cut = 0;            // blocks cut from the page so far
    uint32_t blocks = 0;
    uint32_t block_size = 0;
    uint32_t back = 0;           // units to the page's first unit
    uint8_t cls = 0;
    bool full = false;           // in the owner's list of full pages
    bool kept = false;           // in the pool: its memory was not given back
};

struct List {
    Page* head = nullptr;
    Page* tail = nullptr;
};

struct Heap {
    List pages[kClasses];  // head = the page in use
    List full[kClasses];
    Heap* next = nullptr;  // heaps without a thread
};

struct Stats {
    uint64_t units_cut = 0;    // address space used so far, in units
    uint64_t pages_live = 0;   // units of pages in use
    uint64_t pages_peak = 0;
    uint64_t heaps = 0;
};

inline RealHeap g_real;
inline char* g_base = nullptr;  // set last: non-null = on
inline Page* g_pages = nullptr;  // one per unit
inline pthread_key_t g_key;
inline pthread_mutex_t g_pool_mtx = PTHREAD_MUTEX_INITIALIZER;
inline Page* g_pool[2] = {};      // free pages of one unit, of kBigUnits
inline size_t g_pool_kept[2] = {};  // bytes of them that still hold memory
inline uint64_t g_pool_reused = 0;  // pages taken from the pool again (g_pool_mtx)
inline uint64_t g_settle_seen = 0;  // g_pool_reused at the last settle()
inline size_t g_cut_units = 0;
inline Heap* g_idle_heaps = nullptr;
inline Stats g_stats;

inline bool ours(const void* p) {
    return g_base && static_cast<size_t>(reinterpret_cast<uintptr_t>(p) - reinterpret_cast<uintptr_t>(g_base)) < kArenaBytes;
}

// Classes: 16-byte steps up to 128, then four per doubling up to 64 KiB.
inline int class_of(size_t n) {
    if (n <= 128) return n == 0 ? 0 : static_cast<int>((n - 1) >> 4);
    const int top = 63 - __builtin_clzll(static_cast<unsigned long long>(n - 1));  // n - 1 in [2^top, 2^(top+1))
    return 8 + (top - 7) * 4 + static_cast<int>(((n - 1) >> (top - 2)) & 3);
}
inline size_t class_size(int c) {
    if (c < 8) return static_cast<size_t>(c + 1) * 16;
    const int top = 7 + (c - 8) / 4;
    return (size_t{1} << top) + (static_cast<size_t>((c - 8) % 4 + 1) << (top - 2));
}

inline void list_add_front(List& l, Page* p) {
    p->prev = nullptr;
    p->next = l.head;
    if (l.head) l.head->prev = p;
    else l.tail = p;
    l.head = p;
}
inline void list_add_back(List& l, Page* p) {
    p->next = nullptr;
    p->prev = l.tail;
    if (l.tail) l.tail->next = p;
    else l.head = p;
    l.tail = p;
}
inline void list_remove(List& l, Page* p) {
    (p->prev ? p->prev->next : l.head) = p->next;
    (p->next ? p->next->prev : l.tail) = p->prev;
    p->next = p->prev = nullptr;
}

inline char* page_memory(const Page* p) { return g_base + (static_cast<size_t>(p - g_pages) << kUnitShift); }

inline Page* pool_take(int kind) {
    const uint32_t units = kind ? kBigUnits : 1;
    pthread_mutex_lock(&g_pool_mtx);
    Page* p = g_pool[kind];
    if (p) {
        g_pool[kind] = p->next;
        if (p->kept) g_pool_kept[kind] -= units * kUnit;
        ++g_pool_reused;
    } else if (g_cut_units + units <= kUnits) {
        p = g_pages + g_cut_units;
        for (uint32_t i = 0; i < units; ++i) p[i].back = i;
        g_cut_units += units;
        g_stats.units_cut = g_cut_units;
    }
    if (p) {
        g_stats.pages_live += units;
        if (g_stats.pages_live > g_stats.pages_peak) g_stats.pages_peak = g_stats.pages_live;
    }
    pthread_mutex_unlock(&g_pool_mtx);
    return p;
}

inline void pool_give(Page* p) {
    const int kind = p->block_size > kSmallMost ? 1 : 0;
    const uint32_t units = kind ? kBigUnits : 1;
    pthread_mutex_lock(&g_pool_mtx);
    g_stats.pages_live -= units;
    p->owner = nullptr;
    p->kept = g_pool_kept[kind] + units * kUnit <= kKeepBytes;
    if (p->kept) {
        g_pool_kept[kind] += units * kUnit;
    } else {
        const int e = errno;
        madvise(page_memory(p), units * kUnit, MADV_DONTNEED);  // reads as zeros when used again
        errno = e;
    }
    p->prev = nullptr;
    p->next = g_pool[kind];
    g_pool[kind] = p;
    pthread_mutex_unlock(&g_pool_mtx);
}

// Blocks other threads freed come back to the owner.
inline void collect(Page* p) {
    void* b = __atomic_exchange_n(&p->freed_outside, nullptr, __ATOMIC_ACQUIRE);
    while (b) {
        void* n = *static_cast<void**>(b);
        *static_cast<void**>(b) = p->free;
        p->free = b;
        --p->used;
        b = n;
    }
}

inline Heap* new_heap() {
    pthread_mutex_lock(&g_pool_mtx);
    Heap* h = g_idle_heaps;
    if (h) g_idle_heaps = h->next;
    else ++g_stats.heaps;
    pthread_mutex_unlock(&g_pool_mtx);
    if (!h) {
        void* m = mmap(nullptr, (sizeof(Heap) + 4095) & ~size_t{4095}, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED) return nullptr;
        h = static_cast<Heap*>(m);  // zeros are an empty heap
    }
    h->next = nullptr;
    if (pthread_setspecific(g_key, h) != 0) {
        pthread_mutex_lock(&g_pool_mtx);
        h->next = g_idle_heaps;
        g_idle_heaps = h;
        pthread_mutex_unlock(&g_pool_mtx);
        return nullptr;
    }
    return h;
}

// The thread ended: its heap waits, pages and all, for the next one. A destructor that runs later gets another heap.
inline void on_thread_end(void* v) {
    auto* h = static_cast<Heap*>(v);
    pthread_mutex_lock(&g_pool_mtx);
    h->next = g_idle_heaps;
    g_idle_heaps = h;
    pthread_mutex_unlock(&g_pool_mtx);
}

inline void* take_from(Page* p) {
    void* b = p->free;
    if (b) {
        p->free = *static_cast<void**>(b);
    } else if (p->cut < p->blocks) {
        b = page_memory(p) + static_cast<size_t>(p->cut++) * p->block_size;
    } else {
        return nullptr;
    }
    ++p->used;
    return b;
}

__attribute__((noinline)) inline void* take_slow(Heap* h, int c) {
    List& l = h->pages[c];
    // The page in use is spent: full pages wait in a list of their own until a block of theirs is freed.
    while (Page* p = l.head) {
        collect(p);
        if (void* b = take_from(p)) return b;
        list_remove(l, p);
        p->full = true;
        list_add_back(h->full[c], p);
    }
    // Blocks that other threads freed in full pages: a few pages each time, the oldest first.
    List& f = h->full[c];
    for (int i = 0; i < 8 && f.head; ++i) {
        Page* p = f.head;
        list_remove(f, p);
        if (__atomic_load_n(&p->freed_outside, __ATOMIC_RELAXED)) {
            collect(p);
            p->full = false;
            list_add_front(l, p);
            return take_from(p);
        }
        list_add_back(f, p);
    }
    const size_t size = class_size(c);
    const int kind = size > kSmallMost ? 1 : 0;
    Page* p = pool_take(kind);
    if (!p) return nullptr;
    p->free = nullptr;
    p->freed_outside = nullptr;
    p->used = p->cut = 0;
    p->block_size = static_cast<uint32_t>(size);
    p->blocks = static_cast<uint32_t>((kind ? kBigUnits * kUnit : kUnit) / size);
    p->cls = static_cast<uint8_t>(c);
    p->full = false;
    p->owner = h;
    list_add_front(l, p);
    return take_from(p);
}

inline void* heap_malloc(size_t n) {
    if (n <= kMost) {
        auto* h = static_cast<Heap*>(pthread_getspecific(g_key));
        if (!h) h = new_heap();
        if (h) {
            const int c = class_of(n);
            if (Page* p = h->pages[c].head) {
                if (void* b = take_from(p)) return b;
            }
            if (void* b = take_slow(h, c)) return b;
        }
    }
    return g_real.malloc_fn(n);  // too large, or the range is used up
}

inline void heap_free(void* ptr) {
    if (!ours(ptr)) {
        g_real.free_fn(ptr);
        return;
    }
    Page* p = g_pages + (static_cast<size_t>(static_cast<char*>(ptr) - g_base) >> kUnitShift);
    p -= p->back;
    auto* h = static_cast<Heap*>(pthread_getspecific(g_key));
    if (!h || p->owner != h) {
        void* old = __atomic_load_n(&p->freed_outside, __ATOMIC_RELAXED);
        do {
            *static_cast<void**>(ptr) = old;
        } while (!__atomic_compare_exchange_n(&p->freed_outside, &old, ptr, true, __ATOMIC_RELEASE, __ATOMIC_RELAXED));
        return;
    }
    *static_cast<void**>(ptr) = p->free;
    p->free = ptr;
    --p->used;
    if (p->full) {
        p->full = false;
        list_remove(h->full[p->cls], p);
        list_add_back(h->pages[p->cls], p);
    }
    if (p->used == 0 && h->pages[p->cls].head != p) {  // the page in use stays, or it would come and go
        list_remove(h->pages[p->cls], p);
        pool_give(p);
    }
}

inline size_t heap_usable_size(const void* ptr) {
    if (!ours(ptr)) return g_real.usable_fn(ptr);
    const Page* p = g_pages + (static_cast<size_t>(static_cast<const char*>(ptr) - g_base) >> kUnitShift);
    return (p - p->back)->block_size;
}

inline void* heap_calloc(size_t a, size_t b) {
    size_t n = 0;
    if (__builtin_mul_overflow(a, b, &n)) {
        errno = ENOMEM;
        return nullptr;
    }
    void* p = heap_malloc(n);
    if (p) memset(p, 0, n);
    return p;
}

inline void* heap_realloc(void* ptr, size_t n) {
    if (!ptr) return heap_malloc(n);
    if (!ours(ptr)) return g_real.realloc_fn(ptr, n);
    if (n == 0) {
        heap_free(ptr);
        return nullptr;
    }
    const size_t had = heap_usable_size(ptr);
    if (n <= had && (n >= had / 2 || had <= 128)) return ptr;
    void* q = heap_malloc(n);
    if (!q) return nullptr;
    memcpy(q, ptr, had < n ? had : n);
    heap_free(ptr);
    return q;
}

// Reserves the range. False = no address space (or already on): the driver keeps the system's allocator.
inline bool start(const RealHeap& real) {
    if (g_base || !real.malloc_fn || !real.free_fn || !real.realloc_fn || !real.usable_fn) return false;
    void* m = mmap(nullptr, kArenaBytes + kUnit, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (m == MAP_FAILED) return false;
    void* t = mmap(nullptr, kUnits * sizeof(Page), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (t == MAP_FAILED || pthread_key_create(&g_key, &on_thread_end) != 0) {
        if (t != MAP_FAILED) munmap(t, kUnits * sizeof(Page));
        munmap(m, kArenaBytes + kUnit);
        return false;
    }
    g_real = real;
    g_pages = static_cast<Page*>(t);
    // Names for the log's "Other anonymous memory by name" (0x53564d41 = PR_SET_VMA, 0 = PR_SET_VMA_ANON_NAME; a kernel
    // without such names answers EINVAL).
    prctl(0x53564d41, 0, m, kArenaBytes + kUnit, "mlr_driver_heap");
    prctl(0x53564d41, 0, t, kUnits * sizeof(Page), "mlr_driver_heap_pages");
    const uintptr_t at = (reinterpret_cast<uintptr_t>(m) + kUnit - 1) & ~uintptr_t{kUnit - 1};
    __atomic_store_n(&g_base, reinterpret_cast<char*>(at), __ATOMIC_RELEASE);
    return true;
}

// The device is short of memory: what the free pages still hold goes back. Returns the bytes. A page in the pool has no
// live block, and the lock keeps it there meanwhile.
inline size_t trim() {
    if (!__atomic_load_n(&g_base, __ATOMIC_ACQUIRE)) return 0;
    const int e = errno;
    size_t gone = 0;
    pthread_mutex_lock(&g_pool_mtx);
    for (int kind = 0; kind < 2; ++kind) {
        const size_t bytes = (kind ? kBigUnits : 1) * kUnit;
        for (Page* p = g_pool[kind]; p && g_pool_kept[kind] != 0; p = p->next) {
            if (!p->kept) continue;
            madvise(page_memory(p), bytes, MADV_DONTNEED);  // reads as zeros when used again
            p->kept = false;
            g_pool_kept[kind] -= bytes;
            gone += bytes;
        }
    }
    pthread_mutex_unlock(&g_pool_mtx);
    errno = e;
    return gone;
}

// Called now and then (the runtime's memory line, every ten seconds or so). The free pages keep up to kKeepBytes of each
// size for the next blocks, which is what a run of compiles wants: pages come and go all the time. Once the compiles
// are over nobody takes one, and that memory (46 MiB in a log of Assassin's Creed Shadows, 2026-12-24: 442 MiB of
// addresses for 396 MiB in use) lay there for the rest of the run. So: if no page was taken from the pool since the call
// before, what the free pages hold goes back; while pages are taken, nothing changes. Returns the bytes given back.
inline size_t settle() {
    if (!__atomic_load_n(&g_base, __ATOMIC_ACQUIRE)) return 0;
    pthread_mutex_lock(&g_pool_mtx);
    const bool idle = g_pool_reused == g_settle_seen;
    g_settle_seen = g_pool_reused;
    pthread_mutex_unlock(&g_pool_mtx);
    return idle ? trim() : 0;
}

inline Stats stats() {
    pthread_mutex_lock(&g_pool_mtx);
    const Stats s = g_stats;
    pthread_mutex_unlock(&g_pool_mtx);
    return s;
}

}  // namespace machlator::gfx::vk::driver_heap
