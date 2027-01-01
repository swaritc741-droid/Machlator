#include "objc_runtime.hpp"

#include <dlfcn.h>
#include <pthread.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <map>
#include <unordered_map>
#include <shared_mutex>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "../core/controller_use.hpp"
#include "../core/logger.hpp"
#include "objc_ivars.hpp"

// Fallback IMP for unimplemented selectors (assembly below): logs, then returns nil / 0 in x0, x1 and d0-d3.
extern "C" void mlr_objc_unimplemented_sel();
extern "C" void* darwin_NSConcreteStackBlock[32];   // darwin_dispatch.cpp
extern "C" void* darwin_NSConcreteMallocBlock[32];
extern "C" void* darwin_NSConcreteGlobalBlock[32];
extern "C" void* darwin_Block_copy(void* blk);
extern "C" void darwin_Block_release(void* blk);
// Host libc++abi (the game's C++ frames already use it as ___gxx_personality_v0).
extern "C" int __gxx_personality_v0(int, int, uint64_t, void*, void*);
extern "C" void* __cxa_begin_catch(void* exception_object);
extern "C" void __cxa_end_catch();

// --- objc_msgSend method cache ------------------------------------------------------------------------------------
// Until 0.1.78 every objc_msgSend (metal-cpp sends ~15-25k per frame from the game's render threads) took the global
// g_objc_mtx, did two hash lookups on the receiver and built a std::string from the selector for every class level it
// searched (a heap allocation for selectors longer than 22 characters). Now a global open-addressing cache maps
// (isa, SEL pointer) -> IMP. mlr_objc_msgSend probes it in assembly without locks or register spills; a miss takes the
// C++ slow path (mlr_objc_lookup_imp), which searches the class tables by selector NAME (so selectors that were not
// interned still resolve correctly) and inserts the result.
//
// Concurrency: entries are filled in place, only into empty slots, and never change afterwards: the writer stores
// sel and imp, then publishes isa with a release store; readers load isa with acquire. A grown table is a fresh copy
// published through mlr_objc_imp_cache. Method registration (startup, lazily registered classes) drops the whole
// table (pointer set to null, the next miss builds a new one). Old tables are never freed: a reader may still be
// probing one; they are small and only replaced when the cache grows or methods change.
namespace machlator::objc {
struct ImpCacheEntry {
    std::atomic<uintptr_t> isa;  // 0 = empty slot
    std::atomic<uintptr_t> sel;
    std::atomic<uintptr_t> imp;
    uintptr_t pad;
};
struct ImpCache {
    uint64_t mask;   // capacity - 1 (capacity is a power of two)
    uint64_t shift;  // 64 - log2(capacity): slot = ((isa ^ (sel << 7)) * kImpHashMul) >> shift
    uint64_t mul;    // kImpHashMul (read by the assembly probe)
    uint64_t count;  // filled slots (guarded by g_imp_cache_mtx)
    ImpCacheEntry entries[1];
};
static_assert(sizeof(ImpCacheEntry) == 32, "mlr_objc_msgSend indexes entries with lsl #5");
static_assert(offsetof(ImpCache, entries) == 32, "mlr_objc_msgSend expects the entries at +32");
}  // namespace machlator::objc

extern "C" __attribute__((visibility("hidden"))) std::atomic<machlator::objc::ImpCache*> mlr_objc_imp_cache{nullptr};

namespace machlator::objc {
namespace {

constexpr const char* kTag = "MLR_OBJC";
constexpr uint64_t kHostObjMagic = 0x4D32444F424A4331ULL;  // "MlrOBJC1"
constexpr uint64_t kImpHashMul = 0x9E3779B97F4A7C15ULL;
constexpr uint64_t kImpCacheMinCapacity = 1024;

// 32 bytes in front of every host object: with calloc's 16-byte alignment the object itself is 16-byte aligned, as
// on Darwin (the 24-byte header before 0.1.96 put objects at 8 mod 16).
struct HostObjHeader {
    uint64_t magic;
    std::atomic<int32_t> refcount;
    std::atomic<uint32_t> flags;  // kHdr* bits (zero from calloc)
    void (*dtor)(ObjcObject*);
    ObjcClass* cls;  // class at allocation time (object accounting, autorelease policy)
};
static_assert(sizeof(HostObjHeader) == 32, "host objects must stay 16-byte aligned");
constexpr uint32_t kHdrAssoc = 1;    // objc_setAssociatedObject was used on it
constexpr uint32_t kHdrOwed = 2;     // autorelease_owed: its creating pool holds an entry for it
constexpr uint32_t kHdrVouched = 4;  // vouch_unkept: that pool may release it
constexpr uint32_t kHdrFactory = 8;  // mark_factory_ref: one of its references belongs to nobody
constexpr uint32_t kHdrWeak = 16;    // a __weak variable pointed at it once: g_weak_table may have an entry

std::mutex g_objc_mtx;  // classes, selectors, method tables, associated objects
std::unordered_map<std::string, ObjcClass*, SelNameHash, std::equal_to<>> g_classes;
std::unordered_map<std::string, SEL, SelNameHash, std::equal_to<>> g_selectors;
struct Association {
    void* value = nullptr;
    bool owned = false;  // retained or copied: released when replaced or when the object goes
};
std::unordered_map<void*, std::unordered_map<const void*, Association>> g_assoc_objects;
// Raw guest class / metaclass pointer -> host class. Written only while an image's ObjC metadata is registered.
std::shared_mutex g_raw_mtx;
std::unordered_map<const void*, ObjcClass*> g_raw_class_map;
void* g_empty_cache[2] = {nullptr, nullptr};

ObjcClass* g_ns_object_class = nullptr;
ObjcClass* g_pool_class = nullptr;  // NSAutoreleasePool (register_objc_runtime)
ObjcClass* g_ns_object_meta = nullptr;

std::mutex g_imp_cache_mtx;  // cache writers (insert, grow, invalidate)
std::vector<ImpCache*> g_imp_cache_retired;  // replaced tables (kept alive: readers may still probe them)
std::atomic<uint64_t> g_imp_slow_lookups{0};
std::atomic<uint64_t> g_imp_invalidations{0};
std::atomic<uint64_t> g_imp_epoch{0};  // bumped by every invalidation (under g_imp_cache_mtx)
// objc_msgSendSuper2 lookups (runtime audit O4): same table layout and rules as mlr_objc_imp_cache, keyed by
// (ObjcSuper::super_class as the game passes it, SEL). Dropped together with the objc_msgSend cache, and filled only
// on the new paths (see set_legacy_paths). Small first table: every invalidation retires the current one.
std::atomic<ImpCache*> g_super_cache{nullptr};
constexpr uint64_t kSuperCacheMinCapacity = 64;

// --- A/B switch (set_legacy_paths, runtime audit O4 / O10) ---
// Read on every hot path, so it sits alone on its cache line: the counters written next to it in .bss would
// otherwise keep invalidating the line that every thread reads.
struct alignas(64) LegacyPathsFlag {
    std::atomic<bool> on{false};
};
LegacyPathsFlag g_legacy_paths;
std::atomic<bool> g_legacy_paths_set{false};  // set_legacy_paths was called (register_objc_runtime stays quiet)
inline bool legacy() { return g_legacy_paths.on.load(std::memory_order_relaxed); }

// The main executable's mapping (register_macho_objc_metadata): host address - slide = game vm address.
std::atomic<uintptr_t> g_main_span_start{0}, g_main_span_end{0};
std::atomic<intptr_t> g_main_slide{0};

// Game vm address of a host address inside the main executable, 0 outside it.
uint64_t game_vm_of(const void* p) {
    const auto u = reinterpret_cast<uintptr_t>(p);
    const uintptr_t lo = g_main_span_start.load(std::memory_order_relaxed);
    const uintptr_t hi = g_main_span_end.load(std::memory_order_relaxed);
    if (!lo || u < lo || u >= hi) return 0;
    return static_cast<uint64_t>(static_cast<intptr_t>(u) - g_main_slide.load(std::memory_order_relaxed));
}

// "tid 'name'" of the calling thread, for log lines.
struct ThreadLabel {
    char text[48];
    ThreadLabel() {
        char name[32] = "?";
        pthread_getname_np(pthread_self(), name, sizeof(name));
        std::snprintf(text, sizeof(text), "%d '%s'", static_cast<int>(gettid()), name);
    }
};

// Autorelease checkpoint statistics (log_object_stats).
std::atomic<uint64_t> g_ckpt_hits{0}, g_ckpt_drained{0}, g_ckpt_with_pool{0};

// --- Raw guest class -> host class without a lock (runtime audit O4) ---
// normalize_class runs on every alloc, -class, isKindOfClass and slow lookup. Under g_raw_mtx each call did two atomic
// read-modify-writes on the shared_mutex's one cache line, which every game thread shares (about 6000
// NSAutoreleasePool alloc + release pairs per frame alone, each normalizing twice). The map only changes while an
// image's ObjC metadata is registered, so it is mirrored into an open-addressing table that readers probe without a
// lock, like the objc_msgSend cache: a slot is filled once (value first, then the key with a release store; a key that
// is set again only gets a new value), a grown table is a fresh copy published with a release store, and replaced
// tables are never freed (a reader may still be probing one; with doubling growth they add up to less than the live
// table). Writers hold g_raw_mtx exclusively and update g_raw_class_map in the same critical section, so the legacy
// path (which keeps reading the std::unordered_map) and this table always agree.
constexpr uint64_t kRawMapMinCapacity = 1024;
struct RawMapEntry {
    std::atomic<uintptr_t> key;  // raw class / metaclass pointer, 0 = empty slot
    std::atomic<ObjcClass*> value;
};
struct RawMap {
    uint64_t mask;   // capacity - 1 (a power of two)
    uint64_t shift;  // 64 - log2(capacity)
    uint64_t count;  // filled slots (written under g_raw_mtx only)
    RawMapEntry entries[1];
};
std::atomic<RawMap*> g_raw_map{nullptr};
std::vector<RawMap*> g_raw_map_retired;  // replaced tables, kept alive for readers (written under g_raw_mtx)

uint64_t raw_map_slot(const RawMap* m, uintptr_t key) { return ((key >> 3) * kImpHashMul) >> m->shift; }

void raw_map_put(RawMap* m, uintptr_t key, ObjcClass* value) {
    for (uint64_t i = raw_map_slot(m, key);; i = (i + 1) & m->mask) {
        RawMapEntry& e = m->entries[i];
        const uintptr_t k = e.key.load(std::memory_order_relaxed);
        if (k == key) {
            e.value.store(value, std::memory_order_release);
            return;
        }
        if (k == 0) {
            e.value.store(value, std::memory_order_relaxed);
            e.key.store(key, std::memory_order_release);
            ++m->count;
            return;
        }
    }
}

// Caller holds the map's write lock (the map and its `count` are written only there).
void raw_map_grow_put(std::atomic<RawMap*>& slot, std::vector<RawMap*>& retired, uintptr_t key, ObjcClass* value) {
    RawMap* m = slot.load(std::memory_order_relaxed);
    if (m && (m->count + 1) * 2 <= m->mask + 1) {
        raw_map_put(m, key, value);
        return;
    }
    // Grow (or create) at load factor 1/2, so a probe always meets an empty slot quickly.
    const uint64_t cap = m ? (m->mask + 1) * 2 : kRawMapMinCapacity;
    uint32_t bits = 0;
    while ((1ULL << bits) < cap) ++bits;
    auto* n = static_cast<RawMap*>(std::calloc(1, offsetof(RawMap, entries) + sizeof(RawMapEntry) * (1ULL << bits)));
    if (!n) {
        // A missing entry would silently turn a guest class into a bogus host class: stop here, as alloc_object does.
        MLR_LOGE(kTag, "calloc failed for a class map (%llu slots)", static_cast<unsigned long long>(cap));
        std::abort();
    }
    n->mask = (1ULL << bits) - 1;
    n->shift = 64 - bits;
    if (m) {
        for (uint64_t i = 0; i <= m->mask; ++i) {
            const uintptr_t k = m->entries[i].key.load(std::memory_order_relaxed);
            if (k) raw_map_put(n, k, m->entries[i].value.load(std::memory_order_relaxed));
        }
        retired.push_back(m);
    }
    slot.store(n, std::memory_order_release);
    raw_map_put(n, key, value);
}

// Caller holds g_raw_mtx exclusively (and writes g_raw_class_map in the same critical section).
void raw_map_set_locked(const void* raw, ObjcClass* host) {
    const auto key = reinterpret_cast<uintptr_t>(raw);
    if (key == 0) return;
    raw_map_grow_put(g_raw_map, g_raw_map_retired, key, host);
}

// Host class of a raw guest class / metaclass pointer; nullptr when `p` is none (a host class, an object, nil).
ObjcClass* raw_map_find(const void* p) {
    const RawMap* m = g_raw_map.load(std::memory_order_acquire);
    if (!m || !p) return nullptr;
    const auto key = reinterpret_cast<uintptr_t>(p);
    for (uint64_t i = raw_map_slot(m, key);; i = (i + 1) & m->mask) {
        const RawMapEntry& e = m->entries[i];
        const uintptr_t k = e.key.load(std::memory_order_acquire);
        if (k == key) return e.value.load(std::memory_order_acquire);
        if (k == 0) return nullptr;
    }
}

// --- Programs written in Swift (set_raw_class_identity, objc_runtime.hpp) ---------------------------------------------
std::atomic<bool> g_raw_identity{false};
inline bool raw_identity() { return g_raw_identity.load(std::memory_order_relaxed); }
// A class object of an image that is on no list: the ready-made specialisations of Swift's generic classes
// (_ContiguousArrayStorage<Int> of its own library). objc4 sets such a class up at its first message. nullptr when `ptr`
// is no such class.
ObjcClass* realize_unlisted_class(void* ptr);

ObjcClass* normalize_class(void* ptr) {
    if (!ptr) return nullptr;
    if (!legacy()) {
        ObjcClass* host = raw_map_find(ptr);
        if (!host && raw_identity()) host = realize_unlisted_class(ptr);
        return host ? host : static_cast<ObjcClass*>(ptr);
    }
    std::shared_lock lock(g_raw_mtx);
    auto it = g_raw_class_map.find(ptr);
    if (it != g_raw_class_map.end()) return it->second;
    return static_cast<ObjcClass*>(ptr);
}

// --- The runtime's own classes ---------------------------------------------------------------------------------------
// normalize_class() hands back a pointer it does not know unchanged: a raw class object of a guest image that was never
// registered, or a stale value. The class-chain walks are the only code that dereferences a class pointer, so each step
// asks this table first: reading `cur->methods` out of foreign bytes is a wrong answer at best, and an unmapped page is
// how No Man's Sky 4.70 died in its first second - `mlr_objc_lookup_imp`, `cur->methods.find("level")`, with cur =
// 0xaaab3f800000 (mac-experiment/recon/02-fault-2026-12-17.md). Classes are created at start-up and by
// objc_allocateClassPair, never freed, so readers probe without a lock (like the raw-class map) and writers grow the
// table under their own mutex.
std::atomic<RawMap*> g_host_class_map{nullptr};
std::vector<RawMap*> g_host_class_map_retired;  // replaced tables, kept alive for readers (written under the mutex)
std::mutex g_host_class_mtx;

void register_host_class(ObjcClass* cls) {
    if (!cls) return;
    std::lock_guard lock(g_host_class_mtx);
    raw_map_grow_put(g_host_class_map, g_host_class_map_retired, reinterpret_cast<uintptr_t>(cls), cls);
}

namespace {
// A chain step the runtime cannot take: `cur` is not one of its classes (raw guest metadata that never got normalized, a
// stale pointer). The walk stops and the selector answers "not implemented"; logged once per (pointer, selector), up to
// 64 per run - a game's first second is what matters. Called without g_objc_mtx held (it builds a string).
void log_foreign_class(const void* self, const void* isa, const void* cur, const char* where, const char* op, int depth) {
    static std::mutex s_mtx;
    static std::unordered_set<std::string> s_seen;
    char key[64];
    std::snprintf(key, sizeof(key), "%p|%s", cur, op ? op : "?");
    {
        std::lock_guard lock(s_mtx);
        if (s_seen.size() >= 64 || !s_seen.emplace(key).second) return;
    }
    MLR_LOGW(kTag, "ObjC lookup: '%s' on %p: %s is %p at depth %d, not a class the runtime created (isa %p) - the chain "
             "stops there and the selector answers \"not implemented\"", op ? op : "?", self, where, cur, depth, isa);
}

// dispatch_class_of() could not name a receiver's class at all: it is not a host object of the runtime (no header in
// front, so there is nothing to fall back on) or the header's class is not one of ours. Once per object.
void log_no_host_class(const void* obj, const void* isa) {
    static std::mutex s_mtx;
    static std::unordered_set<const void*> s_seen;
    {
        std::lock_guard lock(s_mtx);
        if (s_seen.size() >= 16 || !s_seen.insert(obj).second) return;
    }
    MLR_LOGW(kTag, "ObjC: receiver %p holds %p as its isa, which is no class of the runtime, and it has no header of "
             "the runtime's either - messages to it answer \"not implemented\"", obj, isa);
}

// --- The isa the runtime wrote into memory of the game's own ---------------------------------------------------------
// objc_constructInstance / object_setClass put an isa into memory the runtime did not allocate, so such an object has no
// header to heal from when the game writes over that isa - which No Man's Sky 4.70 does: 1.0f over the low half of its
// window's isa (mac-experiment/recon/02-fault-2026-12-17.md). The class each of those objects was given is remembered
// here, and dispatch_class_of() puts it back. Bounded: a game with thousands of such objects keeps what it has.
std::mutex g_guest_isa_mtx;
std::unordered_map<const void*, ObjcClass*> g_guest_isa;
constexpr size_t kGuestIsaMax = 4096;

void remember_guest_isa(void* obj, ObjcClass* cls) {
    if (!obj || !cls) return;
    std::lock_guard lock(g_guest_isa_mtx);
    if (g_guest_isa.size() >= kGuestIsaMax) return;
    g_guest_isa[obj] = cls;
}

ObjcClass* guest_isa_of(const void* obj) {
    std::lock_guard lock(g_guest_isa_mtx);
    const auto it = g_guest_isa.find(obj);
    return it == g_guest_isa.end() ? nullptr : it->second;
}

// The game wrote over a host object's isa slot; dispatch_class_of() put back the class the object was allocated with.
// Once per object: a game that writes into an object's first bytes does it to one or two objects, not every message.
void log_isa_repair(const void* obj, const void* isa, const void* cls) {
    static std::mutex s_mtx;
    static std::unordered_set<const void*> s_seen;
    {
        std::lock_guard lock(s_mtx);
        if (s_seen.size() >= 16 || !s_seen.insert(obj).second) return;
    }
    const auto* const c = static_cast<const ObjcClass*>(cls);
    MLR_LOGW(kTag, "ObjC: the game wrote over the isa of object %p (it holds %p, not a class); the class the object was "
             "allocated with is back in place (%p, %s)", obj, isa, cls, (c && c->name) ? c->name : "?");
}
}  // namespace

// Superclass link read without g_objc_mtx (isKindOfClass on the new paths). The links are written only while an
// image's metadata is registered (register_macho_objc_metadata stores them with release), never torn on AArch64.
ObjcClass* superclass_of(const ObjcClass* c) { return __atomic_load_n(&c->superclass, __ATOMIC_ACQUIRE); }

// --- Per-thread statistics (runtime audit O4) ---
// The object and autorelease counters were shared atomics: every alloc and release did two read-modify-writes on its
// class's cache line (ObjcClass::live / created: the same line for every NSAutoreleasePool of every thread), every
// pool push, autorelease and pool release one more on a g_ar_* counter. On the new paths each thread adds to its own
// block instead (still an atomic add, but on a line no other thread writes, so it costs a few cycles and no cache-line
// transfer) and log_object_stats sums the blocks. Blocks are never freed: they stay on g_stats_all, which the logger
// walks without a lock, and the block of an exited thread goes to the next new thread, which keeps adding to the same
// totals. An update that arrives after the owner gave its block back (a later thread-exit destructor releasing an
// object) is still an atomic add, so two writers on one block lose nothing.
enum StatId : unsigned {
    kStArAdded,       // autoreleases that went into a pool (g_ar_added on the legacy paths)
    kStArReleased,    // objects released by pool pops / checkpoint (g_ar_released)
    kStArNoPool,      // autoreleases on a thread with no pool open (g_ar_no_pool)
    kStArPushes,      // pools pushed (g_ar_pushes)
    kStArIgnored,     // autoreleases ignored, class not pool-managed (g_ar_ignored)
    kStPoolReused,    // NSAutoreleasePool objects taken from the thread's free list
    kStPoolFresh,     // NSAutoreleasePool objects calloc'ed (free list empty)
    kStSuperHits,     // objc_msgSendSuper2 lookups answered by g_super_cache
    kStSuperMisses,   // objc_msgSendSuper2 lookups under g_objc_mtx
    kStKindOf,        // -isKindOfClass: / objc_opt_isKindOfClass on the lock-free path
    kStRvElided,      // objc_retainAutoreleasedReturnValue / claim took the callee's reference: no pool, no retain
    kStRvNotManaged,  // objc_autoreleaseReturnValue of a class that is not pool-managed (no hand-off, see below)
    kStRvOutside,     // objc_autoreleaseReturnValue returning outside the game image (our C++ called the method)
    kStRvNoMarker,    // objc_autoreleaseReturnValue whose caller has no `mov x29, x29` after the call
    kStRvStale,       // a hand-off that the next call did not claim (given to the pool instead)
    kStOwedMade,      // autorelease_owed: objects handed out at +0 whose creating pool took an entry
    kStOwedNoPool,    // autorelease_owed on a thread with no pool open (the object stays, as before 0.3.65)
    kStOwedVouched,   // vouch_unkept: a use that keeps no pointer
    kStOwedReleased,  // released when the creating pool closed (vouched for)
    kStOwedLeft,      // the creating pool closed with nobody vouching: the object stays, as before 0.3.65
    kStOwedAutoreleased,  // of kStOwedMade: owed because the game autoreleased it (ObjcClass::owed_on_autorelease)
    kStFresh,         // autorelease_fresh: objects our factories made for an ARC program, given to its pools
    kStOwedKept,      // keep_owed took an owed object out of its pool's reach: never released by it (issue 28)
    kStCount
};
struct ClassStats {
    std::atomic<int64_t> live{0};
    std::atomic<uint64_t> created{0};
    std::atomic<uint64_t> ignored{0};
};
constexpr uint32_t kClassStatsChunk = 128;   // classes per chunk (3 KiB, allocated when the thread first counts one)
constexpr uint32_t kClassStatsChunks = 128;  // index limit 16384; a class past it keeps its shared atomics
// Cache-line aligned, like the blocks: two threads' allocations never share a line.
struct alignas(64) ClassStatsChunk {
    ClassStats c[kClassStatsChunk];
};
struct alignas(64) ThreadStats {
    std::atomic<uint64_t> n[kStCount]{};
    std::atomic<ClassStatsChunk*> chunks[kClassStatsChunks]{};
    ThreadStats* next_all = nullptr;   // registry link, set before the block is published on g_stats_all
    ThreadStats* next_free = nullptr;  // free-list link (g_stats_mtx)
};
std::atomic<ThreadStats*> g_stats_all{nullptr};
std::mutex g_stats_mtx;               // the free list below
ThreadStats* g_stats_free = nullptr;  // blocks of exited threads
std::atomic<uint32_t> g_next_stats_index{1};  // next ObjcClass::stats_index (0 = none)
struct PoolTls;
// The thread's own pointers, in one variable: a function that needs both looks the thread up once. Trivially
// destructible, so still valid during thread-exit destructors.
struct ThreadSlots {
    ThreadStats* stats = nullptr;
    PoolTls* pool = nullptr;
    bool pool_ended = false;  // the thread's first PoolTls went at thread exit
};
thread_local ThreadSlots t_slots;

void note_thread_stats_attached();  // defined with PoolTls: its destructor gives the block back at thread exit

ThreadStats* attach_thread_stats() {
    ThreadStats* s = nullptr;
    {
        std::lock_guard lock(g_stats_mtx);
        s = g_stats_free;
        if (s) {
            g_stats_free = s->next_free;
            s->next_free = nullptr;
        }
    }
    if (!s) {
        s = new ThreadStats();
        ThreadStats* head = g_stats_all.load(std::memory_order_relaxed);
        do {
            s->next_all = head;
        } while (!g_stats_all.compare_exchange_weak(head, s, std::memory_order_release, std::memory_order_relaxed));
    }
    t_slots.stats = s;
    note_thread_stats_attached();
    return s;
}

// Thread exit: the block goes to the free list. t_slots keeps pointing at it (see above: late adds stay exact).
void detach_thread_stats() {
    ThreadStats* s = t_slots.stats;
    if (!s) return;
    std::lock_guard lock(g_stats_mtx);
    s->next_free = g_stats_free;
    g_stats_free = s;
}

inline ThreadStats* thread_stats() {
    ThreadStats* s = t_slots.stats;
    return s ? s : attach_thread_stats();
}
inline void stat_add(StatId id, uint64_t v = 1) { thread_stats()->n[id].fetch_add(v, std::memory_order_relaxed); }
// The shared counter on the legacy paths, the thread's block otherwise.
inline void count_event(StatId id, std::atomic<uint64_t>& shared, uint64_t v = 1) {
    if (legacy()) {
        shared.fetch_add(v, std::memory_order_relaxed);
    } else {
        stat_add(id, v);
    }
}
uint64_t stat_total(StatId id) {
    uint64_t sum = 0;
    for (const ThreadStats* s = g_stats_all.load(std::memory_order_acquire); s; s = s->next_all) {
        sum += s->n[id].load(std::memory_order_relaxed);
    }
    return sum;
}

// The calling thread's counters of `cls`, nullptr when the class has no index (it then uses its shared atomics).
ClassStats* class_stats(const ObjcClass* cls) {
    const uint32_t idx = cls->stats_index;
    if (idx == 0 || idx >= kClassStatsChunk * kClassStatsChunks) return nullptr;
    std::atomic<ClassStatsChunk*>& slot = thread_stats()->chunks[idx / kClassStatsChunk];
    ClassStatsChunk* chunk = slot.load(std::memory_order_acquire);
    if (!chunk) {
        // Normally only the owner writes here; the CAS covers a late writer on a block handed to a new thread.
        auto* fresh = new ClassStatsChunk();
        if (slot.compare_exchange_strong(chunk, fresh, std::memory_order_acq_rel, std::memory_order_acquire)) {
            chunk = fresh;
        } else {
            delete fresh;
        }
    }
    return &chunk->c[idx % kClassStatsChunk];
}

void count_object_created(ObjcClass* cls) {
    if (!legacy()) {
        if (ClassStats* cs = class_stats(cls)) {
            cs->live.fetch_add(1, std::memory_order_relaxed);
            cs->created.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    cls->live.fetch_add(1, std::memory_order_relaxed);
    cls->created.fetch_add(1, std::memory_order_relaxed);
}
void count_object_freed(ObjcClass* cls) {
    if (!legacy()) {
        if (ClassStats* cs = class_stats(cls)) {
            cs->live.fetch_sub(1, std::memory_order_relaxed);
            return;
        }
    }
    cls->live.fetch_sub(1, std::memory_order_relaxed);
}
void count_autorelease_ignored(ObjcClass* cls) {
    if (!legacy()) {
        if (ClassStats* cs = class_stats(cls)) {
            cs->ignored.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    cls->autorelease_ignored.fetch_add(1, std::memory_order_relaxed);
}

uint64_t imp_slot(const ImpCache* c, uintptr_t isa, uintptr_t sel) {
    return ((isa ^ (sel << 7)) * kImpHashMul) >> c->shift;
}

ImpCache* new_imp_cache(uint64_t capacity) {
    uint32_t bits = 0;
    while ((1ULL << bits) < capacity) ++bits;
    const size_t bytes = offsetof(ImpCache, entries) + sizeof(ImpCacheEntry) * (1ULL << bits);
    auto* c = static_cast<ImpCache*>(std::calloc(1, bytes));
    if (!c) return nullptr;
    c->mask = (1ULL << bits) - 1;
    c->shift = 64 - bits;
    c->mul = kImpHashMul;
    c->count = 0;
    return c;
}

// Caller holds g_imp_cache_mtx.
void imp_cache_put_locked(ImpCache* c, uintptr_t isa, uintptr_t sel, uintptr_t imp) {
    for (uint64_t i = imp_slot(c, isa, sel);; i = (i + 1) & c->mask) {
        ImpCacheEntry& e = c->entries[i];
        const uintptr_t k = e.isa.load(std::memory_order_relaxed);
        if (k == 0) {
            e.sel.store(sel, std::memory_order_relaxed);
            e.imp.store(imp, std::memory_order_relaxed);
            e.isa.store(isa, std::memory_order_release);
            ++c->count;
            return;
        }
        if (k == isa && e.sel.load(std::memory_order_relaxed) == sel) return;  // raced with another inserter
    }
}

// `epoch` is g_imp_epoch read before the lookup that produced `imp`: a method registered (or classes linked) while
// that lookup ran bumps the epoch, and the possibly stale result is then not cached. `table` is mlr_objc_imp_cache or
// g_super_cache.
void imp_cache_insert_into(std::atomic<ImpCache*>& table, uint64_t min_capacity, uintptr_t isa, uintptr_t sel,
                           uintptr_t imp, uint64_t epoch) {
    if (isa == 0 || sel == 0 || imp == 0) return;
    std::lock_guard lock(g_imp_cache_mtx);
    if (g_imp_epoch.load(std::memory_order_relaxed) != epoch) return;
    ImpCache* c = table.load(std::memory_order_relaxed);
    if (!c || (c->count + 1) * 2 > c->mask + 1) {
        // Grow (or create): keep the load factor <= 1/2, so a probe always meets an empty slot quickly.
        const uint64_t cap = c ? (c->mask + 1) * 2 : min_capacity;
        ImpCache* n = new_imp_cache(cap);
        if (!n) return;
        if (c) {
            for (uint64_t i = 0; i <= c->mask; ++i) {
                const uintptr_t k = c->entries[i].isa.load(std::memory_order_relaxed);
                if (k) {
                    imp_cache_put_locked(n, k, c->entries[i].sel.load(std::memory_order_relaxed),
                                         c->entries[i].imp.load(std::memory_order_relaxed));
                }
            }
            g_imp_cache_retired.push_back(c);
        }
        table.store(n, std::memory_order_release);
        c = n;
    }
    imp_cache_put_locked(c, isa, sel, imp);
}

void imp_cache_insert(uintptr_t isa, uintptr_t sel, uintptr_t imp, uint64_t epoch) {
    imp_cache_insert_into(mlr_objc_imp_cache, kImpCacheMinCapacity, isa, sel, imp, epoch);
}

// The C++ twin of the probe in mlr_objc_msgSend: the cached IMP of (key, sel), 0 on a miss. Lock-free; entries are
// published before their key (release), which is read with acquire.
uintptr_t imp_cache_probe(const ImpCache* c, uintptr_t key, uintptr_t sel) {
    for (uint64_t i = imp_slot(c, key, sel);; i = (i + 1) & c->mask) {
        const ImpCacheEntry& e = c->entries[i];
        const uintptr_t k = e.isa.load(std::memory_order_acquire);
        if (k == 0) return 0;
        if (k == key && e.sel.load(std::memory_order_relaxed) == sel) return e.imp.load(std::memory_order_relaxed);
    }
}

// Method tables or class links changed: every cached lookup may be stale (objc_msgSend and objc_msgSendSuper2 alike).
void imp_cache_invalidate() {
    std::lock_guard lock(g_imp_cache_mtx);
    g_imp_epoch.fetch_add(1, std::memory_order_relaxed);
    ImpCache* c = mlr_objc_imp_cache.exchange(nullptr, std::memory_order_acq_rel);
    if (c) {
        g_imp_cache_retired.push_back(c);
        g_imp_invalidations.fetch_add(1, std::memory_order_relaxed);
    }
    if (ImpCache* s = g_super_cache.exchange(nullptr, std::memory_order_acq_rel)) g_imp_cache_retired.push_back(s);
    x86::methods_changed();
}

// The IMP that unimplemented selectors resolve to (mlr_objc_unimplemented_sel, cached like any IMP).
IMP unimplemented_imp() { return ::machlator::x86::host_fn(&mlr_objc_unimplemented_sel); }

}  // namespace

bool lookup_is_cached(const ObjcObject* self, SEL sel) {
    const ImpCache* c = mlr_objc_imp_cache.load(std::memory_order_acquire);
    return c && self && self->isa &&
           imp_cache_probe(c, reinterpret_cast<uintptr_t>(self->isa), reinterpret_cast<uintptr_t>(sel)) != 0;
}

// True for a class object the runtime created itself (register_class, the NSObject roots, objc_allocateClassPair).
// normalize_class() hands back a pointer it does not know unchanged (a raw class object of a guest image, a stale
// value); the class-chain walks ask this before they read `cls->methods`, so foreign memory is never read as a class.
bool is_host_class(const void* p) {
    const RawMap* m = g_host_class_map.load(std::memory_order_acquire);
    if (!m || !p) return false;
    const auto key = reinterpret_cast<uintptr_t>(p);
    for (uint64_t i = raw_map_slot(m, key);; i = (i + 1) & m->mask) {
        const RawMapEntry& e = m->entries[i];
        const uintptr_t k = e.key.load(std::memory_order_acquire);
        if (k == key) return true;
        if (k == 0) return false;
    }
}

void set_raw_class_identity(bool on) {
    g_raw_identity.store(on, std::memory_order_relaxed);
    if (on) g_foreign_seen.store(true, std::memory_order_relaxed);
}
bool raw_class_identity() { return raw_identity(); }
ObjcClass* guest_class(ObjcClass* cls) { return cls && cls->raw ? static_cast<ObjcClass*>(cls->raw) : cls; }
ObjcClass* host_class(const void* cls) { return normalize_class(const_cast<void*>(cls)); }

namespace {
// Whether the object counts its references itself: Swift's own objects come from swift_allocObject, without the header
// alloc_object puts in front, and their root class has its own -retain, -release and so on. objc_retain and the like send
// the message then, as objc4 does for a class with custom reference counting.
bool counts_itself(const ObjcObject* obj) {
    if (!raw_identity()) return false;
    const ObjcClass* c = normalize_class(obj->isa);  // itself: a class made at run time below such a one
    return c && is_host_class(c) && c->own_count;
}
template <typename R = void*>
R tell(ObjcObject* obj, const char* sel) {
    return reinterpret_cast<R (*)(ObjcObject*, SEL)>(&mlr_objc_msgSend)(obj, register_selector(sel));
}
}  // namespace

ImpCacheStats imp_cache_stats() {
    ImpCacheStats s;
    s.slow_lookups = g_imp_slow_lookups.load(std::memory_order_relaxed);
    s.invalidations = g_imp_invalidations.load(std::memory_order_relaxed);
    std::lock_guard lock(g_imp_cache_mtx);
    if (const ImpCache* c = mlr_objc_imp_cache.load(std::memory_order_relaxed)) {
        s.entries = c->count;
        s.capacity = c->mask + 1;
    }
    return s;
}

bool selector_known(std::string_view name) {
    std::lock_guard lock(g_objc_mtx);
    return g_selectors.find(name) != g_selectors.end();
}

SEL register_selector(const char* name) {
    if (!name) return nullptr;
    std::lock_guard lock(g_objc_mtx);
    auto it = g_selectors.find(std::string_view(name));
    if (it != g_selectors.end()) return it->second;
    char* interned = strdup(name);
    g_selectors.emplace(interned, interned);
    return interned;
}

namespace {
ObjcClass* create_class_pair_locked(const char* name, ObjcClass* superclass, size_t instance_size) {
    auto* meta = new ObjcClass();
    meta->name = strdup(name);
    meta->is_metaclass = true;
    meta->superclass = superclass ? superclass->isa : g_ns_object_meta;
    meta->isa = g_ns_object_meta ? g_ns_object_meta : meta;
    meta->instance_size = sizeof(ObjcClass);
    meta->stats_index = g_next_stats_index.fetch_add(1, std::memory_order_relaxed);
    register_host_class(meta);

    auto* cls = new ObjcClass();
    cls->name = meta->name;
    cls->isa = meta;
    cls->superclass = superclass;
    cls->instance_size = superclass ? std::max(instance_size, superclass->instance_size) : instance_size;
    cls->host_alloc = superclass && superclass->host_alloc;
    cls->stats_index = g_next_stats_index.fetch_add(1, std::memory_order_relaxed);
    register_host_class(cls);
    return cls;
}

ObjcClass* make_isolated_class(const char* name, ObjcClass* superclass, size_t instance_size) {
    std::lock_guard lock(g_objc_mtx);
    return create_class_pair_locked(name, superclass, instance_size);
}
}  // namespace

namespace {
bool of_program(const ObjcClass* c) { return c->from_game || c->made_by_program; }
// The runtime's own classes from `cls` down. Few and at start-up only: the table of all classes is walked. Caller holds
// g_objc_mtx.
template <typename Fn>
void each_host_class_below_locked(ObjcClass* cls, Fn fn) {
    fn(cls);
    for (const auto& [name, k] : g_classes) {
        if (k == cls || of_program(k)) continue;
        int depth = 0;
        const ObjcClass* up = k;
        while (up && up != cls && !of_program(up) && depth++ < 64) up = up->superclass;
        if (up == cls) fn(k);
    }
}
void widen_class_locked(ObjcClass* cls, size_t instance_size) {
    if (cls->instance_size >= instance_size) return;
    each_host_class_below_locked(cls, [&](ObjcClass* k) { k->instance_size = std::max(k->instance_size, instance_size); });
}
}  // namespace

void widen_class(ObjcClass* cls, size_t instance_size) {
    if (!cls) return;
    std::lock_guard lock(g_objc_mtx);
    widen_class_locked(cls, instance_size);
}

ObjcClass* register_class(const char* name, ObjcClass* superclass, size_t instance_size) {
    std::lock_guard lock(g_objc_mtx);
    if (auto it = g_classes.find(std::string_view(name)); it != g_classes.end()) {
        if (!of_program(it->second)) widen_class_locked(it->second, instance_size);
        return it->second;
    }
    ObjcClass* cls = create_class_pair_locked(name, superclass, instance_size);
    g_classes.emplace(cls->name, cls);
    return cls;
}

namespace {
std::unordered_set<const ObjcClass*> g_placeholders;  // guarded by g_objc_mtx

// what a weak import of a class is bound to (SymbolResolver::resolve)
void* class_for_weak_import(const char* name, bool metaclass) {
    std::lock_guard lock(g_objc_mtx);
    const auto it = g_classes.find(std::string_view(name));
    if (it == g_classes.end() || of_program(it->second) || g_placeholders.count(it->second)) return nullptr;
    return metaclass ? it->second->isa : it->second;
}
}  // namespace

ObjcClass* register_placeholder_class(const char* name) {
    if (ObjcClass* const known = lookup_class(name)) return known;
    ObjcClass* const cls = register_class(strdup(name), g_ns_object_class);
    std::lock_guard lock(g_objc_mtx);
    g_placeholders.insert(cls);
    return cls;
}

// --- Class clusters (objc_runtime.hpp, set_storage_class) ---------------------------------------------------------------
namespace {
// A class of the program's that is not foreign has one below it that is (Swift's __SwiftNativeNSString, which leaves
// -length to the classes below): [super ...] from there and class_getMethodImplementation of it may be for either kind.
std::atomic<bool> g_mixed_foreign{false};

// The program's classes from `cls` up, until fn says true. Caller holds g_objc_mtx.
template <typename Fn>
bool any_of_program(ObjcClass* cls, Fn fn) {
    int depth = 0;
    for (ObjcClass* c = cls; c && depth < 64 && is_host_class(c) && of_program(c); c = normalize_class(superclass_of(c)), ++depth) {
        if (fn(c)) return true;
    }
    return false;
}

// Caller holds g_objc_mtx. The answer is kept with the state of the method tables it was found in (g_imp_epoch): Swift hangs
// its base classes below NSArray and the others only once it runs.
bool foreign_class_locked(ObjcClass* cls) {
    if (!cls || cls->is_metaclass || !is_host_class(cls) || !of_program(cls)) return false;
    const uint64_t epoch = g_imp_epoch.load(std::memory_order_acquire);
    const uint64_t kept = cls->foreign_state.load(std::memory_order_acquire);
    if (kept >> 1 == epoch + 1) return (kept & 1) != 0;
    ObjcClass* storage = cls;
    for (int depth = 0; storage && depth < 64 && is_host_class(storage) && storage->primitives.empty(); ++depth) {
        storage = normalize_class(superclass_of(storage));
    }
    bool foreign = storage && is_host_class(storage) && !storage->primitives.empty();
    for (size_t i = 0; foreign && i < storage->primitives.size(); ++i) {
        const std::string_view sel(storage->primitives[i]);
        foreign = any_of_program(cls, [&](ObjcClass* c) { return c->methods.find(sel) != c->methods.end(); });
    }
    cls->foreign_state.store(((epoch + 1) << 1) | (foreign ? 1 : 0), std::memory_order_release);
    if (foreign) g_foreign_seen.store(true, std::memory_order_relaxed);
    if (foreign && !g_mixed_foreign.load(std::memory_order_acquire) &&
        any_of_program(cls, [](ObjcClass* c) { return !foreign_class_locked(c); })) {
        g_mixed_foreign.store(true, std::memory_order_release);
        imp_cache_invalidate();  // [super ...] was cached for one kind only
    }
    return foreign;
}

// The method for a receiver, given the one found in the table of `in`.
IMP for_receiver_locked(const ObjcClass* in, SEL op, IMP found, bool foreign) {
    if (!foreign || in->foreign_methods.empty()) return found;
    const auto it = in->foreign_methods.find(std::string_view(op));
    // Another method than the adapter was made for: a category of the program's has replaced ours, and that one asks as any
    // code of the program's does.
    return it != in->foreign_methods.end() && it->second.own == found ? it->second.adapter : found;
}
// The same where only the class is known whose methods are asked for. An adapter looks at its receiver again.
bool perhaps_foreign_locked(ObjcClass* cls) {
    return cls && is_host_class(cls) && of_program(cls) &&
           (foreign_class_locked(cls) || g_mixed_foreign.load(std::memory_order_acquire));
}
}  // namespace

void set_storage_class(ObjcClass* cls, std::initializer_list<const char*> primitives) {
    if (!cls) return;
    std::vector<SEL> sels;
    for (const char* p : primitives) sels.push_back(register_selector(p));
    {
        std::lock_guard lock(g_objc_mtx);
        cls->primitives = std::move(sels);
    }
    imp_cache_invalidate();
}
void set_foreign_method(ObjcClass* cls, const char* sel_name, IMP own, IMP adapter) {
    if (!cls || !sel_name || !own || !adapter) return;
    {
        std::lock_guard lock(g_objc_mtx);
        cls->foreign_methods[sel_name] = ForeignMethod{own, adapter};
    }
    imp_cache_invalidate();
}
bool is_foreign(const void* obj) {
    if (!foreign_seen()) return false;
    auto* const cls = const_cast<ObjcClass*>(object_class(obj));
    if (!cls || !is_host_class(cls) || !of_program(cls)) return false;
    const uint64_t kept = cls->foreign_state.load(std::memory_order_acquire);
    if (kept >> 1 == g_imp_epoch.load(std::memory_order_acquire) + 1) return (kept & 1) != 0;
    std::lock_guard lock(g_objc_mtx);
    return foreign_class_locked(cls);
}
bool has_own_method(const void* obj, const char* sel) {
    auto* const cls = const_cast<ObjcClass*>(object_class(obj));
    if (!cls || !sel) return false;
    std::lock_guard lock(g_objc_mtx);
    return any_of_program(cls, [&](ObjcClass* c) { return c->methods.find(std::string_view(sel)) != c->methods.end(); });
}
IMP storage_method(const void* obj, SEL sel) {
    auto* c = const_cast<ObjcClass*>(object_class(obj));
    if (!sel) return nullptr;
    std::lock_guard lock(g_objc_mtx);
    for (int depth = 0; c && depth < 64 && is_host_class(c); c = normalize_class(superclass_of(c)), ++depth) {
        if (of_program(c)) continue;
        if (const auto it = c->methods.find(std::string_view(sel)); it != c->methods.end()) return it->second;
    }
    return nullptr;
}
IMP method_of_class(const ObjcClass* cls, SEL sel) {
    ObjcClass* const start = cls ? normalize_class(const_cast<ObjcClass*>(cls)) : nullptr;
    if (!start || !sel) return nullptr;
    std::lock_guard lock(g_objc_mtx);
    const bool foreign = perhaps_foreign_locked(start);
    ObjcClass* c = start;
    for (int depth = 0; c && depth < 64 && is_host_class(c); c = normalize_class(superclass_of(c)), ++depth) {
        if (const auto it = c->methods.find(std::string_view(sel)); it != c->methods.end()) {
            return for_receiver_locked(c, sel, it->second, foreign);
        }
    }
    return nullptr;
}

void register_method(ObjcClass* cls, const char* sel_name, IMP imp) {
    if (!cls || !sel_name || !imp) return;
    SEL s = register_selector(sel_name);
    {
        std::lock_guard lock(g_objc_mtx);
        cls->methods[s] = imp;
    }
    imp_cache_invalidate();
}

void register_class_method(ObjcClass* cls, const char* sel_name, IMP imp) {
    if (!cls || !cls->isa || !sel_name || !imp) return;
    SEL s = register_selector(sel_name);
    {
        std::lock_guard lock(g_objc_mtx);
        cls->isa->methods[s] = imp;
        // NSObject's own is what everything else gets, and the pools have a way of their own (rt_objc_alloc).
        if ((std::strcmp(sel_name, "alloc") == 0 || std::strcmp(sel_name, "allocWithZone:") == 0) && cls != g_ns_object_class &&
            cls != g_pool_class && !of_program(cls)) {
            each_host_class_below_locked(cls, [](ObjcClass* k) { k->host_alloc = true; });
        }
    }
    imp_cache_invalidate();
}

ObjcClass* lookup_class(const char* name) {
    if (!name) return nullptr;
    std::lock_guard lock(g_objc_mtx);
    auto it = g_classes.find(std::string_view(name));
    return (it != g_classes.end()) ? it->second : nullptr;
}

std::vector<ObjcClass*> game_classes_implementing(const char* sel) {
    std::vector<ObjcClass*> out;
    if (!sel) return out;
    {
        std::lock_guard lock(g_objc_mtx);
        for (const auto& [name, cls] : g_classes) {
            if (cls && cls->from_game && cls->methods.find(std::string_view(sel)) != cls->methods.end()) out.push_back(cls);
        }
    }
    std::sort(out.begin(), out.end(), [](const ObjcClass* a, const ObjcClass* b) {
        return std::strcmp(a->name ? a->name : "", b->name ? b->name : "") < 0;
    });
    return out;
}

// What Swift's library sets (objc4: objc_setHook_getClass, objc_setHook_getImageName, objc_setHook_lazyClassNamer). Each
// setter hands back the hook before it, which the new one calls for what it does not know; the first ones know nothing.
namespace {
using GetClassHook = bool (*)(const char* name, ObjcClass** out);
using ImageNameHook = bool (*)(ObjcClass* cls, const char** out);
using ClassNamerHook = const char* (*)(ObjcClass* cls);
std::atomic<GetClassHook> g_get_class_hook{+[](const char*, ObjcClass**) { return false; }};
std::atomic<ImageNameHook> g_image_name_hook{+[](ObjcClass*, const char**) { return false; }};
std::atomic<ClassNamerHook> g_class_namer_hook{+[](ObjcClass*) -> const char* { return nullptr; }};
template <typename Hook>
void set_hook(std::atomic<Hook>& slot, Hook hook, Hook* before) {
    // `before` first: another thread may call the new hook the moment it is there.
    Hook old = slot.load(std::memory_order_acquire);
    do {
        if (before) *before = old;
    } while (!slot.compare_exchange_weak(old, hook, std::memory_order_acq_rel));
}
}  // namespace

const char* class_name(ObjcClass* cls) {
    ObjcClass* c = cls ? normalize_class(cls) : nullptr;
    if (!c || !is_host_class(c)) return nullptr;
    if (c->name_pending) {
        const char* given = g_class_namer_hook.load(std::memory_order_acquire)(guest_class(c));
        if (given) {
            std::lock_guard lock(g_objc_mtx);
            if (c->name_pending) {
                c->name = given;  // Swift's own copy, kept for good
                if (c->isa) c->isa->name = given;
                g_classes.emplace(given, c);
                c->name_pending = false;
            }
        }
    }
    return c->name;
}

ObjcClass* find_class_for_program(const char* name) {
    if (!name) return nullptr;
    if (ObjcClass* c = lookup_class(name)) return guest_class(c);
    ObjcClass* found = nullptr;
    return g_get_class_hook.load(std::memory_order_acquire)(name, &found) ? found : nullptr;
}

// Game-facing objc_lookUpClass / objc_getClass / NSClassFromString: a nil class silently turns every message to
// it into a no-op (how MTLVertexDescriptor went missing until 0.1.15), so unknown names are logged once.
ObjcClass* rt_lookup_class_logged(const char* name) {
    if (name) note_controller_api(name);
    ObjcClass* c = find_class_for_program(name);
    if (!c && name) {
        static std::mutex s_mtx;
        static std::unordered_set<std::string> s_seen;
        bool first = false;
        {
            std::lock_guard lock(s_mtx);
            first = s_seen.size() < 512 && s_seen.insert(name).second;
        }
        if (first) {
            MLR_LOGW(kTag, "objc_lookUpClass(\"%s\") -> nil: class not implemented (caller LR=%p)", name,
                     __builtin_return_address(0));
        }
    }
    return c;
}

// --- Objects in memory of the game's own allocator (objc_runtime.hpp) -------------------------------------------------
// No header can stand in front of such an object, so what the runtime keeps about it lies behind it: class_getInstanceSize
// answers with room for it, and objc_constructInstance fills it in. Its isa is always the runtime's class, so one load and
// a bit test tell every other object apart; nothing is ever read in front of these objects (the first one of a page has
// memory there that may not be mapped).
namespace {
struct GameObjTrailer {
    uint64_t magic;
    std::atomic<int32_t> refcount;
    std::atomic<uint32_t> flags;  // kHdrAssoc, kHdrWeak
};
static_assert(sizeof(GameObjTrailer) == 16);
constexpr uint64_t kGameObjMagic = 0x4D4C5247414D454FULL;
constexpr uint32_t kGameClassesMax = 64;
ObjcClass* g_game_mem_classes[kGameClassesMax] = {};
std::atomic<uint32_t> g_game_mem_count{0};
std::atomic<uint64_t> g_game_mem_mask{0};
std::atomic<uint64_t> g_game_mem_made{0}, g_game_mem_freed{0};
std::vector<std::string> g_game_mem_roots;  // written before any image is registered
std::vector<std::string> g_dealloc_roots;   // the same

inline uint64_t game_mem_bit(const void* isa) {
    return 1ULL << ((static_cast<uint64_t>(reinterpret_cast<uintptr_t>(isa)) * kImpHashMul) >> 58);
}
inline size_t game_obj_body(const ObjcClass* cls) { return (cls->instance_size + 15) & ~size_t{15}; }

// The trailer of an object in the game's memory; nullptr for any other object.
inline GameObjTrailer* game_obj(const ObjcObject* obj) {
    const uint64_t mask = g_game_mem_mask.load(std::memory_order_acquire);
    if (mask == 0) return nullptr;
    const void* const isa = obj->isa;
    if (!(mask & game_mem_bit(isa))) return nullptr;
    const uint32_t n = g_game_mem_count.load(std::memory_order_acquire);
    for (uint32_t i = 0; i < n; ++i) {
        const ObjcClass* const cls = g_game_mem_classes[i];
        if (static_cast<const void*>(cls) != isa) continue;
        auto* t = reinterpret_cast<GameObjTrailer*>(const_cast<uint8_t*>(reinterpret_cast<const uint8_t*>(obj)) +
                                                    game_obj_body(cls));
        return t->magic == (kGameObjMagic ^ reinterpret_cast<uintptr_t>(obj)) ? t : nullptr;
    }
    return nullptr;
}
}  // namespace

void add_game_memory_root(const char* class_name) {
    if (class_name) g_game_mem_roots.emplace_back(class_name);
}

void mark_game_memory_class(ObjcClass* cls) {
    const uint32_t n = g_game_mem_count.load(std::memory_order_relaxed);
    if (!cls || cls->game_memory || n >= kGameClassesMax) return;
    cls->game_memory = true;
    g_game_mem_classes[n] = cls;
    g_game_mem_count.store(n + 1, std::memory_order_release);
    g_game_mem_mask.fetch_or(game_mem_bit(cls), std::memory_order_release);
}

void add_dealloc_root(const char* class_name) {
    if (class_name) g_dealloc_roots.emplace_back(class_name);
}

bool mark_dealloc_class(ObjcClass* cls) {
    if (!cls || cls->custom_alloc || cls->custom_alloc_with_zone) return false;
    cls->dealloc_always = true;
    return true;
}

// --- Object life cycle of the game's classes (objc_runtime.hpp) ------------------------------------------------------
namespace {
// Off by default since 0.1.77: on in 0.1.74-0.1.76 it crashed Palworld (a guest -dealloc freed through the game's own
// allocator memory this runtime had allocated: "FMallocBinned2 Attempt to realloc an unrecognized block"). Launcher Debug
// "Object life cycle (test)" turns it on.
std::atomic<bool> g_lifecycle{false};
std::atomic<uint64_t> g_lc_constructed{0}, g_lc_deallocs{0}, g_lc_destructed{0};
// The count an object carries while its -dealloc runs: a retain / release pair inside it (objc4 allows them) must
// not reach zero again. The memory is freed after -dealloc and the destructors, whatever the count is then.
constexpr int32_t kDeallocatingCount = 1 << 29;

// Constructors of the class chain, root first (objc4 object_cxxConstructFromClass).
void run_cxx_constructors(ObjcObject* obj, ObjcClass* cls) {
    ObjcClass* chain[64];
    int n = 0;
    for (ObjcClass* c = cls; c && n < 64; c = c->superclass) chain[n++] = c;
    static const SEL s_ctor = register_selector(".cxx_construct");
    for (int i = n - 1; i >= 0; --i) {
        if (IMP f = chain[i]->own_cxx_construct) {
            reinterpret_cast<void* (*)(void*, SEL)>(f)(obj, s_ctor);
            g_lc_constructed.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

// The destructors of the class chain, leaf first (objc4 object_cxxDestructFromClass).
void run_cxx_destructors(ObjcObject* obj, ObjcClass* cls) {
    static const SEL s_dtor = register_selector(".cxx_destruct");
    for (ObjcClass* c = cls; c; c = c->superclass) {
        if (IMP f = c->own_cxx_destruct) {
            reinterpret_cast<void (*)(void*, SEL)>(f)(obj, s_dtor);
            g_lc_destructed.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

// The object whose -dealloc chain runs on this thread, and whether it reached NSObject's -dealloc (objc4: that one
// destroys the instance and frees it; a class whose -dealloc does not call [super dealloc] keeps or frees the memory
// itself, as Unreal's FApplePlatformObject does through its own allocator).
thread_local ObjcObject* t_dealloc_obj = nullptr;
thread_local bool t_dealloc_reached_root = false;
std::atomic<uint64_t> g_lc_kept{0};  // -dealloc chains that did not end in NSObject's: memory not freed by us

// The last reference went: -dealloc (when a class of the chain has one), then the destructors. Returns whether the
// runtime frees the memory now (false: the class's own -dealloc took the object over without [super dealloc]).
bool run_dealloc(ObjcObject* obj, HostObjHeader* hdr) {
    ObjcClass* cls = hdr->cls;
    hdr->refcount.store(kDeallocatingCount, std::memory_order_relaxed);
    bool has_dealloc = false;
    for (ObjcClass* c = cls; c; c = c->superclass) {
        if (c->own_dealloc) { has_dealloc = true; break; }
    }
    if (!has_dealloc) {
        run_cxx_destructors(obj, cls);
        return true;
    }
    ObjcObject* const saved_obj = t_dealloc_obj;
    const bool saved_reached = t_dealloc_reached_root;
    t_dealloc_obj = obj;
    t_dealloc_reached_root = false;
    static const SEL s_dealloc = register_selector("dealloc");
    mlr_objc_msgSend(obj, s_dealloc);  // the most derived -dealloc; [super dealloc] ends in NSObject's (ns_dealloc)
    const bool reached = t_dealloc_reached_root;
    t_dealloc_obj = saved_obj;
    t_dealloc_reached_root = saved_reached;
    g_lc_deallocs.fetch_add(1, std::memory_order_relaxed);
    if (!reached) g_lc_kept.fetch_add(1, std::memory_order_relaxed);
    return reached;
}

// NSObject -dealloc: the end of a [super dealloc] chain. The destructors run here (objc4 objc_destructInstance); the
// memory is freed by release_object once -dealloc has returned. Sent outside release_object (a game calling -dealloc
// itself) it does nothing.
void ns_dealloc(ObjcObject* self, SEL) {
    if (!self || self != t_dealloc_obj || t_dealloc_reached_root) return;
    t_dealloc_reached_root = true;
    HostObjHeader* hdr = reinterpret_cast<HostObjHeader*>(reinterpret_cast<uint8_t*>(self) - sizeof(HostObjHeader));
    run_cxx_destructors(self, hdr->cls);
}
}  // namespace

void set_object_lifecycle(bool on) { g_lifecycle.store(on, std::memory_order_relaxed); }
bool object_lifecycle() { return g_lifecycle.load(std::memory_order_relaxed); }

namespace {
std::atomic<bool> g_arc_program{false}, g_free_fresh{true};
}  // namespace
void set_arc_program(bool on) {
    g_arc_program.store(on, std::memory_order_relaxed);
    set_object_lifecycle(on);
}
bool arc_program() { return g_arc_program.load(std::memory_order_relaxed); }
void set_fresh_objects_freed(bool on) { g_free_fresh.store(on, std::memory_order_relaxed); }
bool fresh_objects_freed() { return arc_program() && g_free_fresh.load(std::memory_order_relaxed); }

ObjcObject* alloc_object(ObjcClass* cls, size_t size_bytes) {
    cls = normalize_class(cls);  // raw guest class -> host class (lock-free on the new paths)
    size_t cls_sz = cls ? cls->instance_size : sizeof(ObjcObject);
    if (cls_sz > 64ULL * 1024 * 1024) {
        MLR_LOGE(kTag, "Suspicious instance_size=%zu for class %p (%s), clamping",
                 cls_sz, static_cast<void*>(cls), (cls && cls->name) ? cls->name : "?");
        cls_sz = sizeof(ObjcObject);
    }
    size_t body_sz = std::max<size_t>(std::max<size_t>(size_bytes, cls_sz), sizeof(ObjcObject));
    // Such an instance made here ([super allocWithZone:] up to NSObject's) is an ordinary object: zeros where game_obj looks.
    if (cls && cls->game_memory) body_sz = std::max(body_sz, game_obj_body(cls) + sizeof(GameObjTrailer));
    auto* raw = static_cast<uint8_t*>(std::calloc(1, sizeof(HostObjHeader) + body_sz));
    if (!raw) {
        MLR_LOGE(kTag, "calloc failed in alloc_object(body_sz=%zu)", body_sz);
        std::abort();
    }
    auto* hdr = reinterpret_cast<HostObjHeader*>(raw);
    hdr->magic = kHostObjMagic;
    hdr->refcount.store(1, std::memory_order_relaxed);
    hdr->dtor = nullptr;
    hdr->cls = cls;
    if (cls) count_object_created(cls);
    auto* obj = reinterpret_cast<ObjcObject*>(raw + sizeof(HostObjHeader));
    obj->isa = guest_class(cls);
    // objc4 runs the constructors at every allocation; only the destruction side follows the life cycle switch.
    if (cls && cls->cxx_construct_in_chain) run_cxx_constructors(obj, cls);
    return obj;
}

namespace {
bool is_valid_heap_objc_ptr(const void* p) {
    uintptr_t u = reinterpret_cast<uintptr_t>(p) & 0x00FFFFFFFFFFFFFFULL;
    return u >= 0x10000ULL && (u & 0x7ULL) == 0;
}
// An object in the game's memory has no header: an empty one, which no caller takes for one of ours.
HostObjHeader g_no_header{};
HostObjHeader* header_of(ObjcObject* obj) {
    if (game_obj(obj)) return &g_no_header;
    return reinterpret_cast<HostObjHeader*>(reinterpret_cast<uint8_t*>(obj) - sizeof(HostObjHeader));
}
}  // namespace

// Logging half of mlr_objc_unimplemented_sel: once per (class, selector), with the guest call site (objc_msgSend
// branches to the IMP, so the stub's LR is the instruction after the caller's bl) and the thread. Runs on every such
// message, so the "already logged" check stays cheap (pointer pair, no string building). The receiver is checked
// before its isa is read: the slow path also hands this IMP to receivers that are no heap object at all.
namespace {
// The class a method lookup starts from (heals an isa the game wrote over); defined with the object helpers below.
ObjcClass* dispatch_class_of(ObjcObject* obj);
}  // namespace

extern "C" void mlr_objc_log_unimplemented(void* self, SEL op, void* caller) {
    struct PairHash {
        size_t operator()(const std::pair<const void*, const void*>& p) const noexcept {
            return std::hash<const void*>{}(p.first) * 31 ^ std::hash<const void*>{}(p.second);
        }
    };
    static std::mutex s_warn_mtx;
    static std::unordered_set<std::pair<const void*, const void*>, PairHash> s_warned;
    const bool valid = is_valid_heap_objc_ptr(self);
    const ObjcObject* obj = static_cast<const ObjcObject*>(self);
    // dispatch_class_of, not `normalize_class(obj->isa)` with a shape check: an isa the game wrote over passed the
    // shape check and `cls->name` below then faulted on it (0.4.53, No Man's Sky 4.70). It also heals such an isa.
    const ObjcClass* cls = valid ? dispatch_class_of(const_cast<ObjcObject*>(obj)) : nullptr;
    // Invalid receivers share one key per selector (their "class" would be whatever the pointer points at).
    const void* key_cls = valid ? static_cast<const void*>(cls) : reinterpret_cast<const void*>(1);
    // The pairs this thread already took to the table below: a game may send an unimplemented selector on a hot path
    // from several threads, and until 2026-12-08 every such message took s_warn_mtx.
    struct SeenPair {
        const void* cls = nullptr;
        const void* sel = nullptr;
    };
    thread_local SeenPair t_seen[64];
    SeenPair& slot = t_seen[((reinterpret_cast<uintptr_t>(key_cls) >> 4) ^ (reinterpret_cast<uintptr_t>(op) >> 3)) & 63];
    if (slot.cls == key_cls && slot.sel == op && op != nullptr) return;
    bool first = false;
    {
        std::lock_guard lock(s_warn_mtx);
        first = s_warned.size() < 4096 && s_warned.insert({key_cls, op}).second;
    }
    slot.cls = key_cls;
    slot.sel = op;
    if (!first) return;
    const char* cls_name = !valid ? "<invalid receiver>" : (cls && cls->name) ? cls->name : "<no class>";
    const char kind = (cls && cls->is_metaclass) ? '+' : '-';
    const ThreadLabel thread;
    if (const uint64_t vm = game_vm_of(caller)) {
        MLR_LOGW(kTag, "Unimplemented ObjC selector: %c[%s %s] (receiver %p), called from game vm 0x%llx, thread %s",
                 kind, cls_name, op ? op : "<null>", self, static_cast<unsigned long long>(vm), thread.text);
    } else {
        MLR_LOGW(kTag, "Unimplemented ObjC selector: %c[%s %s] (receiver %p), called from %p (outside the game "
                 "image), thread %s", kind, cls_name, op ? op : "<null>", self, caller, thread.text);
    }
}

uint64_t game_vm_address(const void* host_addr) { return game_vm_of(host_addr); }

const ObjcClass* object_class(const void* obj) {
    if (!is_valid_heap_objc_ptr(obj)) return nullptr;
    void* isa = static_cast<const ObjcObject*>(obj)->isa;
    return isa ? normalize_class(isa) : nullptr;
}

namespace {
void weak_clear_for(ObjcObject* obj, const std::atomic<uint32_t>& flags);

// Blocks are not host objects (no header in front): a heap block keeps its count in its flags. Until 0.3.8 objc_retain and
// objc_release did nothing on one, so every block ARC code copied (objc_retainBlock ... objc_release) stayed for ever.
bool is_malloc_block(const ObjcObject* obj) {
    return static_cast<const void*>(obj->isa) == static_cast<const void*>(darwin_NSConcreteMallocBlock);
}
// The references objc_setAssociatedObject took for an object that is being freed.
void drop_associations(ObjcObject* obj) {
    std::unordered_map<const void*, Association> gone;
    {
        std::lock_guard lock(g_objc_mtx);
        auto it = g_assoc_objects.find(obj);
        if (it == g_assoc_objects.end()) return;
        gone.swap(it->second);
        g_assoc_objects.erase(it);
    }
    for (auto& [key, a] : gone) {
        if (a.owned) release_object(static_cast<ObjcObject*>(a.value));
    }
}

// The last reference of an object in the game's memory went: its -dealloc, which ends in objc_destructInstance and gives
// the memory back. Nothing of the object may be read once that has run.
void release_game_object(ObjcObject* obj, GameObjTrailer* t) {
    if (t->refcount.fetch_sub(1, std::memory_order_seq_cst) != 1) return;
    weak_clear_for(obj, t->flags);
    t->refcount.store(kDeallocatingCount, std::memory_order_relaxed);
    count_object_freed(static_cast<ObjcClass*>(obj->isa));
    g_lc_deallocs.fetch_add(1, std::memory_order_relaxed);
    g_game_mem_freed.fetch_add(1, std::memory_order_relaxed);
    static const SEL s_dealloc = register_selector("dealloc");
    mlr_objc_msgSend(obj, s_dealloc);
}

// The reference count of an object of the runtime or of the game's memory; nullptr for anything else.
std::atomic<int32_t>* count_of(ObjcObject* obj) {
    if (!is_valid_heap_objc_ptr(obj)) return nullptr;
    if (GameObjTrailer* const t = game_obj(obj)) return &t->refcount;
    if (counts_itself(obj)) return nullptr;
    HostObjHeader* const hdr = header_of(obj);
    return hdr->magic == kHostObjMagic ? &hdr->refcount : nullptr;
}
}  // namespace

void retain_object(ObjcObject* obj) {
    if (!is_valid_heap_objc_ptr(obj)) return;
    if (GameObjTrailer* const t = game_obj(obj)) {
        t->refcount.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (counts_itself(obj)) {
        tell(obj, "retain");
        return;
    }
    auto* hdr = reinterpret_cast<HostObjHeader*>(reinterpret_cast<uint8_t*>(obj) - sizeof(HostObjHeader));
    if (hdr->magic == kHostObjMagic) {
        hdr->refcount.fetch_add(1, std::memory_order_relaxed);
    } else if (is_malloc_block(obj)) {
        darwin_Block_copy(obj);  // counts up, as on macOS: one count whichever API is used (objc_release, Block_release)
    }
}

bool try_retain_object(ObjcObject* obj) {
    if (is_valid_heap_objc_ptr(obj) && counts_itself(obj)) return tell<bool>(obj, "retainWeakReference");
    std::atomic<int32_t>* const count = count_of(obj);
    if (!count) return false;
    int32_t rc = count->load(std::memory_order_relaxed);
    while (rc > 0) {
        if (count->compare_exchange_weak(rc, rc + 1, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            return true;
        }
    }
    return false;  // the last reference is gone: its dtor runs or ran
}

int64_t retain_count(const ObjcObject* obj) {
    if (!obj) return 0;
    if (const std::atomic<int32_t>* const count = count_of(const_cast<ObjcObject*>(obj))) {
        const int32_t rc = count->load(std::memory_order_relaxed);
        return rc > 0 ? rc : 1;
    }
    return 1;
}

// --- Weak references (objc_storeWeak / objc_loadWeakRetained / objc_destroyWeak / objc_initWeak ...) ------------------
// A table object -> the __weak variables that point at it. When the object's last reference goes, the variables are
// set to nil under the table's lock before the memory is freed; objc_loadWeakRetained takes a reference only from an
// object whose count is not already zero, under the same lock, so it never resurrects one being freed. Objects that
// are not ours (no host header) are stored as plain pointers and never cleared.
namespace {
std::mutex g_weak_mtx;
std::unordered_map<ObjcObject*, std::vector<void**>> g_weak_table;

bool host_object(ObjcObject* obj) {
    return is_valid_heap_objc_ptr(obj) && header_of(obj)->magic == kHostObjMagic;
}

// The class a method lookup starts from, or nullptr when the pointer is not a host object the runtime knows. Two things
// make this more than `normalize_class(obj->isa)`:
//  - a raw guest class object as isa is normalized to the runtime's class (as everywhere);
//  - the isa slot itself may have been written over by the game. No Man's Sky 4.70 stores 1.0f into the low half of
//    its window's isa between two messages to it (0xaaaad090b540 became 0xaaaa3f800000), and every later message to
//    that window then found no class. The header in front of the object still holds the class alloc_object gave it -
//    the runtime's own record, kept out of the object's reach - so the isa is healed from it and the repair is logged
//    once per object (mac-experiment/recon/02-fault-2026-12-17.md).
ObjcClass* dispatch_class_of(ObjcObject* obj) {
    if (!obj || !is_valid_heap_objc_ptr(obj)) return nullptr;
    ObjcClass* const isa = normalize_class(obj->isa);
    if (is_host_class(isa)) return isa;
    if (!host_object(obj)) {  // an object of the game's own memory (objc_constructInstance): no header in front
        ObjcClass* const remembered = guest_isa_of(obj);  // the isa the runtime wrote into it
        if (is_host_class(remembered)) {
            log_isa_repair(obj, obj->isa, remembered);
            obj->isa = remembered;
            return remembered;
        }
        log_no_host_class(obj, obj->isa);
        return nullptr;
    }
    ObjcClass* const at_alloc = header_of(obj)->cls;
    if (!is_host_class(at_alloc)) {
        log_no_host_class(obj, obj->isa);
        return nullptr;
    }
    log_isa_repair(obj, obj->isa, at_alloc);
    obj->isa = guest_class(at_alloc);  // the runtime's record wins: the fast path and the caches see a class again
    return at_alloc;
}

// The class name for a log line, without reading an isa the runtime does not know.
const char* class_name_of(ObjcObject* obj) {
    const ObjcClass* cls = dispatch_class_of(obj);
    return (cls && cls->name) ? cls->name : nullptr;
}
void weak_unregister_locked(ObjcObject* obj, void** slot) {
    auto it = g_weak_table.find(obj);
    if (it == g_weak_table.end()) return;
    auto& v = it->second;
    v.erase(std::remove(v.begin(), v.end(), slot), v.end());
    if (v.empty()) g_weak_table.erase(it);
}
void weak_register_locked(ObjcObject* obj, void** slot) { g_weak_table[obj].push_back(slot); }
// The object is being freed: its weak variables become nil. No lock for an object that never had one (kHdrWeak).
// The flag is read after the count went to zero, and weak_store reads the count after it set the flag (all seq_cst): one
// of the two sees the other, so either this waits for the entry or the variable becomes nil there.
void weak_clear_for(ObjcObject* obj, const std::atomic<uint32_t>& flags) {
    if (!(flags.load(std::memory_order_seq_cst) & kHdrWeak)) return;
    std::lock_guard lock(g_weak_mtx);
    auto it = g_weak_table.find(obj);
    if (it == g_weak_table.end()) return;
    for (void** slot : it->second) {
        if (*slot == obj) *slot = nullptr;
    }
    g_weak_table.erase(it);
}
// The same for an object that counts for itself (weak_store).
void clear_weak_of(ObjcObject* obj) {
    const std::atomic<uint32_t> watched{kHdrWeak};
    weak_clear_for(obj, watched);
}
bool ns_responds_to(ObjcObject* self, SEL, SEL target);
}  // namespace

void* weak_store(void** slot, void* value) {
    if (!slot) return value;
    auto* nv = static_cast<ObjcObject*>(value);
    // An object that counts for itself says whether it is on its way out, and is told that somebody watches it: it then
    // ends through objc_destructInstance, which clears the variable (clear_weak_of).
    const bool own = nv && is_valid_heap_objc_ptr(nv) && counts_itself(nv);
    if (own) {
        if (!tell<bool>(nv, "allowsWeakReference")) {
            nv = nullptr;
        } else if (ns_responds_to(nv, nullptr, "_setWeaklyReferenced")) {
            tell<void>(nv, "_setWeaklyReferenced");
        }
    }
    std::lock_guard lock(g_weak_mtx);
    auto* old = static_cast<ObjcObject*>(*slot);
    if (old && (count_of(old) || (is_valid_heap_objc_ptr(old) && counts_itself(old)))) weak_unregister_locked(old, slot);
    if (own) {
        *slot = nv;
        if (nv) weak_register_locked(nv, slot);
        return nv;
    }
    // An object already on its way out is stored as nil, as objc4 does for a deallocating object.
    const std::atomic<int32_t>* const count = nv ? count_of(nv) : nullptr;
    if (count) {
        GameObjTrailer* const t = game_obj(nv);
        (t ? t->flags : header_of(nv)->flags).fetch_or(kHdrWeak, std::memory_order_seq_cst);  // before the table has it
        const int32_t n = count->load(std::memory_order_seq_cst);
        if (n <= 0 || n >= kDeallocatingCount / 2) nv = nullptr;
    }
    *slot = nv;
    if (nv && count) weak_register_locked(nv, slot);
    return nv;
}

void* weak_load_retained(void** slot) {
    if (!slot) return nullptr;
    std::lock_guard lock(g_weak_mtx);
    auto* obj = static_cast<ObjcObject*>(*slot);
    if (!obj) return nullptr;
    if (is_valid_heap_objc_ptr(obj) && counts_itself(obj)) return tell<bool>(obj, "retainWeakReference") ? obj : nullptr;
    std::atomic<int32_t>* const count = count_of(obj);
    if (!count) return obj;
    auto& rc = *count;
    int32_t n = rc.load(std::memory_order_acquire);
    while (n > 0 && !rc.compare_exchange_weak(n, n + 1, std::memory_order_acq_rel)) {}
    return n <= 0 ? nullptr : obj;
}

void weak_destroy(void** slot) { weak_store(slot, nullptr); }

void weak_move(void** dst, void** src) {  // objc_moveWeak: dst takes src's object, src becomes nil
    if (!dst || !src) return;
    void* obj = weak_load_retained(src);
    weak_store(dst, obj);
    weak_store(src, nullptr);
    if (obj) release_object(static_cast<ObjcObject*>(obj));
}

namespace {
// make_immortal: far from 0 on both sides, and below what weak_store takes for a dying object (kDeallocatingCount / 2).
constexpr int32_t kImmortalCount = 1 << 27;
static_assert(kImmortalCount < kDeallocatingCount / 2);
[[gnu::noinline]] void note_released_too_often(ObjcObject* obj, const HostObjHeader* hdr, const void* caller) {
    static std::atomic<uint32_t> s_logs{0};
    if (s_logs.fetch_add(1, std::memory_order_relaxed) >= 8) return;
    MLR_LOGW(kTag, "ObjC: %s %p, which lives for the whole run, is released more often than it was retained (caller %p; "
             "first 8 logged): it stays", hdr->cls && hdr->cls->name ? hdr->cls->name : "?", static_cast<void*>(obj), caller);
}
}  // namespace

void make_immortal(ObjcObject* obj) {
    std::atomic<int32_t>* const count = is_valid_heap_objc_ptr(obj) ? count_of(obj) : nullptr;
    if (count) count->fetch_add(kImmortalCount, std::memory_order_relaxed);
}

void release_object(ObjcObject* obj) {
    if (!is_valid_heap_objc_ptr(obj)) return;
    if (GameObjTrailer* const t = game_obj(obj)) {
        release_game_object(obj, t);
        return;
    }
    if (counts_itself(obj)) {
        tell(obj, "release");
        return;
    }
    auto* hdr = reinterpret_cast<HostObjHeader*>(reinterpret_cast<uint8_t*>(obj) - sizeof(HostObjHeader));
    if (hdr->magic == kHostObjMagic) {
        const int32_t before = hdr->refcount.fetch_sub(1, std::memory_order_seq_cst);  // seq_cst: weak_clear_for
        if (before == kImmortalCount) note_released_too_often(obj, hdr, __builtin_return_address(0));
        if (before == 1) {
            weak_clear_for(obj, hdr->flags);
            if (hdr->cls && hdr->cls->lifecycle_in_chain &&
                (hdr->cls->dealloc_always || g_lifecycle.load(std::memory_order_relaxed))) {
                // The class's own -dealloc took the object over (no [super dealloc]): its memory is not ours to free.
                if (!run_dealloc(obj, hdr)) return;
            }
            if (hdr->flags.load(std::memory_order_acquire) & kHdrAssoc) drop_associations(obj);
            if (hdr->dtor) hdr->dtor(obj);
            if (hdr->cls) {
                // A guest class's instance freed by its last release, at Debug level (the launcher's --debug): the first
                // few, with the caller, so a run can tell whether an object a game still uses went away
                // (mac-experiment/recon/02: No Man's Sky 4.70's window is freed between two messages to it).
                if (min_log_level() <= LogLevel::Debug && hdr->cls->from_game) {
                    static std::atomic<uint32_t> s_guest_frees{0};
                    if (s_guest_frees.fetch_add(1, std::memory_order_relaxed) < 16) {
                        MLR_LOGD(kTag, "ObjC: freed the last reference of a %s instance (%p), caller %p",
                                 hdr->cls->name ? hdr->cls->name : "?", static_cast<void*>(obj),
                                 __builtin_return_address(0));
                    }
                }
                count_object_freed(hdr->cls);
            }
            hdr->magic = 0;  // a stale extra release of freed memory must not run the dtor twice
            std::free(hdr);
        }
    } else if (is_malloc_block(obj)) {
        darwin_Block_release(obj);
    }
}

void set_object_dtor(ObjcObject* obj, void (*dtor)(ObjcObject*)) {
    if (!is_valid_heap_objc_ptr(obj)) return;
    HostObjHeader* const hdr = header_of(obj);
    if (hdr->magic == kHostObjMagic) hdr->dtor = dtor;
}

// --- Autorelease pools --------------------------------------------------------------------------------------------
// Until 0.1.95 objc_autorelease was the identity, objc_autoreleasePoolPop did nothing and NSAutoreleasePool did not
// exist (objc_lookUpClass("NSAutoreleasePool") -> nil in every log since 0.1.15, from the game's Metal backend): no
// object returned at +0 was ever released. See docs/optimization-audit-3.md, A1.
namespace {
std::atomic<bool> g_autorelease_enabled{true};
std::atomic<uint64_t> g_ar_added{0}, g_ar_released{0}, g_ar_no_pool{0}, g_ar_pushes{0}, g_ar_ignored{0};

// --- Objects owed to a pool (0.3.65) ---
// Foundation's convenience constructors (+stringWithFormat:, +stringWithUTF8String: ...) return an object that the
// current pool releases. Ours returned it with one reference that nobody released, because host code keeps such
// objects by plain pointer in many places (containers that do not retain, see frameworks_core.cpp), so honouring
// autorelease for the whole class would free objects that are still pointed at. A Unity game's Metal code names every
// pass, buffer and texture with such a string: The Long Dark made 340-400 of them a frame and the count of live
// NSString objects reached a million in 80 s of play (log 0.3.60 153211).
// So the release is tied to a use that is known to keep nothing: the constructor puts a tagged entry for the object
// into the thread's innermost pool (autorelease_owed), a method that reads the object and keeps no pointer vouches for
// it (vouch_unkept: -setLabel:, -pushDebugGroup: ...), and when that pool closes the object is released if somebody
// vouched and left as it was otherwise. An object that was vouched for is therefore released exactly when Foundation
// would release it; everything else behaves as before.
constexpr uintptr_t kOwedEntry = 1;  // low bit of a PoolTls::objs entry (objects are 16-byte aligned)

// Who autoreleases objects of classes that are not pool-managed (a counted no-op that leaves the reference for good):
// the return addresses the calls came from, for the "ObjC objects" log line. The Long Dark showed 140-170 such calls a
// frame on NSString (log 0.3.60 153211) and nothing said from where. One slot per return address, found by a short
// probe; an address that finds no slot is not counted (the table holds the first 64 call sites seen).
struct IgnoredCaller {
    std::atomic<uintptr_t> ra{0};
    std::atomic<const ObjcClass*> cls{nullptr};  // of the latest call from there
    std::atomic<uint64_t> n{0};
};
constexpr unsigned kIgnoredCallers = 64;
IgnoredCaller g_ignored_callers[kIgnoredCallers];

void note_ignored_caller(const ObjcClass* cls, const void* ra) {
    const auto u = reinterpret_cast<uintptr_t>(ra);
    if (!u) return;
    auto i = static_cast<unsigned>((static_cast<uint64_t>(u >> 2) * kImpHashMul) >> 58);
    for (unsigned k = 0; k < 8; ++k, i = (i + 1) % kIgnoredCallers) {
        IgnoredCaller& c = g_ignored_callers[i];
        uintptr_t cur = c.ra.load(std::memory_order_relaxed);
        if (cur == 0 && c.ra.compare_exchange_strong(cur, u, std::memory_order_relaxed)) cur = u;
        if (cur != u) continue;
        c.cls.store(cls, std::memory_order_relaxed);
        c.n.fetch_add(1, std::memory_order_relaxed);
        return;
    }
}

// For the log: "game vm 0x..." inside the main executable, "runtime+0x..." inside this library (tools resolve it with
// the build's symbols), the plain address in any other image of the game (the log's "Mapped ... at" lines place it).
std::string caller_place(uintptr_t ra) {
    char b[64];
    if (const uint64_t vm = game_vm_of(reinterpret_cast<const void*>(ra))) {
        std::snprintf(b, sizeof(b), "game vm 0x%llx", static_cast<unsigned long long>(vm));
        return b;
    }
    Dl_info own{}, at{};
    if (dladdr(reinterpret_cast<const void*>(&caller_place), &own) && dladdr(reinterpret_cast<const void*>(ra), &at) &&
        own.dli_fbase && at.dli_fbase == own.dli_fbase) {
        std::snprintf(b, sizeof(b), "runtime+0x%zx", static_cast<size_t>(ra - reinterpret_cast<uintptr_t>(own.dli_fbase)));
        return b;
    }
    std::snprintf(b, sizeof(b), "0x%zx", static_cast<size_t>(ra));
    return b;
}

void owed_pool_closed(ObjcObject* obj) {
    HostObjHeader* hdr = header_of(obj);
    if (hdr->magic != kHostObjMagic) return;  // freed by an unbalanced release of the game
    const uint32_t was = hdr->flags.fetch_and(~(kHdrOwed | kHdrVouched), std::memory_order_acq_rel);
    if ((was & (kHdrOwed | kHdrVouched)) == (kHdrOwed | kHdrVouched)) {
        stat_add(kStOwedReleased);
        release_object(obj);
    } else if (was & kHdrOwed) {
        stat_add(kStOwedLeft);
    }
}

struct PoolTls {
    static constexpr size_t kNoMark = ~size_t{0};
    static constexpr uint32_t kFreePoolObjs = 16;  // deeper than the game's pool nesting on any one thread
    std::vector<ObjcObject*> objs;  // autoreleased objects, oldest first
    uint32_t depth = 0;             // pools open on this thread
    bool warned = false;
    bool owns_stats = false;  // this thread attached a ThreadStats block: hand it back at thread exit
    size_t checkpoint_mark = kNoMark;  // objs.size() at the previous autorelease checkpoint hit (kNoMark = none yet)
    // The runtime's own frame pool on this thread (set_frame_pools): its mark (kNoMark = none open), the pool depth
    // with it innermost, and whether a frame was presented from this thread since it was last renewed.
    size_t frame_mark = kNoMark;
    uint32_t frame_depth = 0;
    bool frame_pending = false;
    // Runtime audit O10: the object objc_autoreleaseReturnValue handed to the caller at +1 instead of autoreleasing
    // it; the caller's objc_retainAutoreleasedReturnValue (right after the `mov x29, x29` marker) takes it.
    ObjcObject* rv_handoff = nullptr;
    // Runtime audit O4: NSAutoreleasePool objects of drained pools (header magic cleared), reused by the next +alloc
    // on this thread instead of a free() + calloc() pair per pool.
    uint32_t n_free_pool_objs = 0;
    ObjcObject* free_pool_objs[kFreePoolObjs] = {};

    void drain_to(size_t mark) {
        // Releasing may autorelease more objects or open and close pools: always take the newest entry.
        const bool shared_counter = legacy();
        uint64_t released = 0;
        while (objs.size() > mark) {
            ObjcObject* o = objs.back();
            objs.pop_back();
            if (reinterpret_cast<uintptr_t>(o) & kOwedEntry) {  // autorelease_owed: released only if vouched for
                owed_pool_closed(reinterpret_cast<ObjcObject*>(reinterpret_cast<uintptr_t>(o) & ~kOwedEntry));
                continue;
            }
            if (shared_counter) {
                g_ar_released.fetch_add(1, std::memory_order_relaxed);
            } else {
                ++released;
            }
            release_object(o);
        }
        if (released) stat_add(kStArReleased, released);
    }
    // A hand-off that the next runtime call did not claim (the protocol says it must): the object goes to the pool,
    // which is what objc_autoreleaseReturnValue would have done with it.
    void flush_handoff() {
        ObjcObject* h = rv_handoff;
        rv_handoff = nullptr;
        stat_add(kStRvStale);
        autorelease_made(h);
    }
    // Thread exit: objc4 also releases what is left. Not a destructor: what is released here may use the pool again.
    void finish() {
        if (rv_handoff) flush_handoff();
        drain_to(0);
        for (uint32_t i = 0; i < n_free_pool_objs; ++i) std::free(header_of(free_pool_objs[i]));
        n_free_pool_objs = 0;
        if (owns_stats) detach_thread_stats();
    }
};
// The end of the thread's PoolTls. The game's pthread-key destructors run after the destructors of thread_local objects
// and may autorelease too: while the PoolTls was such an object itself, they wrote into its freed vector. They get a new
// one, which ends with a key of our own (its destructor is called again as long as somebody makes one, up to the
// system's four rounds).
void end_pool_tls(PoolTls* p) {
    if (!p) return;
    t_slots.pool = p;  // emulated thread_locals may be gone, and made anew, by the time a key's destructor runs
    p->finish();
    t_slots.pool = nullptr;
    t_slots.pool_ended = true;
    delete p;
}
[[gnu::noinline]] PoolTls& make_pool_tls() {
    auto* p = new PoolTls;
    t_slots.pool = p;
    if (!t_slots.pool_ended) {
        struct AtExit {
            ~AtExit() { end_pool_tls(t_slots.pool); }
        };
        static thread_local AtExit t_at_exit;
        (void)&t_at_exit;
    } else {
        static const pthread_key_t s_key = [] {
            pthread_key_t k{};
            pthread_key_create(&k, +[](void* last) { end_pool_tls(static_cast<PoolTls*>(last)); });
            return k;
        }();
        pthread_setspecific(s_key, p);
    }
    return *p;
}
inline PoolTls& pool_tls() {
    PoolTls* const p = t_slots.pool;
    return p ? *p : make_pool_tls();
}

void note_thread_stats_attached() { pool_tls().owns_stats = true; }


// +alloc / objc_alloc of NSAutoreleasePool on the new paths: an object from the thread's free list, reset to what
// alloc_object returns (zeroed body, one reference, counted as created), or a fresh one when the list is empty.
ObjcObject* pool_object_alloc(ObjcClass* cls) {
    PoolTls& t = pool_tls();
    if (t.n_free_pool_objs == 0) {
        stat_add(kStPoolFresh);
        return alloc_object(cls, cls->instance_size);
    }
    ObjcObject* obj = t.free_pool_objs[--t.n_free_pool_objs];
    HostObjHeader* hdr = header_of(obj);
    std::memset(static_cast<void*>(obj), 0, cls->instance_size);  // the body alloc_object made for this class
    hdr->refcount.store(1, std::memory_order_relaxed);
    hdr->dtor = nullptr;
    hdr->flags.store(0, std::memory_order_relaxed);
    hdr->cls = cls;
    hdr->magic = kHostObjMagic;
    obj->isa = cls;
    count_object_created(cls);
    stat_add(kStPoolReused);
    return obj;
}

// -drain / -release of an NSAutoreleasePool on the new paths, after its pool was popped: keeps the object for the next
// +alloc when this is its last reference. false = not recyclable here (another reference, a dtor, a subclass, or the
// list is full): the caller releases it as before.
bool pool_object_recycle(ObjcObject* obj) {
    HostObjHeader* hdr = header_of(obj);
    if (hdr->magic != kHostObjMagic || hdr->cls != g_pool_class || hdr->cls == nullptr || hdr->dtor) return false;
    PoolTls& t = pool_tls();
    if (t.n_free_pool_objs >= PoolTls::kFreePoolObjs) return false;
    int32_t expected = 1;
    if (!hdr->refcount.compare_exchange_strong(expected, 0, std::memory_order_acq_rel)) return false;
    hdr->magic = 0;  // as for freed memory: a stale retain / release of it is ignored, and no dtor runs
    count_object_freed(hdr->cls);
    t.free_pool_objs[t.n_free_pool_objs++] = obj;
    return true;
}
}  // namespace

void set_autorelease_enabled(bool enabled) { g_autorelease_enabled.store(enabled, std::memory_order_relaxed); }
bool autorelease_enabled() { return g_autorelease_enabled.load(std::memory_order_relaxed); }

void set_pool_managed(ObjcClass* cls, bool managed) {
    if (cls) cls->pool_managed.store(managed, std::memory_order_relaxed);
}
void set_owed_on_autorelease(ObjcClass* cls, bool on) {
    if (cls) cls->owed_on_autorelease.store(on, std::memory_order_relaxed);
}

size_t set_pool_managed_by_prefix(std::initializer_list<const char*> prefixes) {
    size_t n = 0;
    std::lock_guard lock(g_objc_mtx);
    for (auto& [name, cls] : g_classes) {
        for (const char* p : prefixes) {
            if (name.compare(0, std::strlen(p), p) == 0) {
                cls->pool_managed.store(true, std::memory_order_relaxed);
                ++n;
                break;
            }
        }
    }
    return n;
}

void* autorelease_pool_push() {
    PoolTls& t = pool_tls();
    ++t.depth;
    count_event(kStArPushes, g_ar_pushes);
    // Token = number of objects below this pool + 1 (never null). Popping an outer pool also pops the inner ones.
    return reinterpret_cast<void*>(static_cast<uintptr_t>(t.objs.size()) + 1);
}

namespace {
std::atomic<bool> g_frame_pools{false};
std::atomic<uint64_t> g_fp_renewed{0}, g_fp_released{0}, g_fp_waits{0}, g_fp_lost{0};

// A frame was presented from this thread and the game has just closed one of its pools: the runtime's frame pool is
// renewed when it is the innermost pool (no pool of the game open above it), so it only ever releases what was
// autoreleased in the game's outer scope since the previous renewal, a frame or more ago - what a pool around each
// frame would release. Opened the first time inside a pool of the game, never on a thread without one.
void frame_pool_renew(PoolTls& t) {
    if (t.frame_mark != PoolTls::kNoMark) {
        if (t.depth != t.frame_depth) {  // a pool of the game is open above the frame pool
            g_fp_waits.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        const size_t n = t.objs.size() > t.frame_mark ? t.objs.size() - t.frame_mark : 0;
        t.drain_to(t.frame_mark);
        if (t.depth) --t.depth;
        t.frame_mark = PoolTls::kNoMark;
        g_fp_released.fetch_add(n, std::memory_order_relaxed);
    }
    t.frame_pending = false;
    if (t.depth == 0) return;
    t.frame_mark = t.objs.size();
    ++t.depth;
    t.frame_depth = t.depth;
    if (g_fp_renewed.fetch_add(1, std::memory_order_relaxed) == 0) {
        const ThreadLabel thread;
        MLR_LOGI(kTag, "Frame autorelease pool: first opened on thread %s (inside %u pool(s) of the game); renewed after "
                 "each frame this thread presents", thread.text, t.depth - 1);
    }
}
}  // namespace

void set_frame_pools(bool on) { g_frame_pools.store(on, std::memory_order_relaxed); }

void autorelease_frame_presented() {
    if (!g_frame_pools.load(std::memory_order_relaxed)) return;
    pool_tls().frame_pending = true;
}

void autorelease_pool_pop(void* token) {
    if (!token) return;
    PoolTls& t = pool_tls();
    if (t.rv_handoff) t.flush_handoff();  // never on a correct handshake; the pool then still releases the object
    const size_t mark = static_cast<size_t>(reinterpret_cast<uintptr_t>(token) - 1);
    if (t.depth) --t.depth;
    // A pool of the game below the frame pool was closed (pools close in order: with the frame pool innermost, the
    // depth falls under it): the frame pool's objects go with it.
    if (t.frame_mark != PoolTls::kNoMark && t.depth < t.frame_depth) {
        t.frame_mark = PoolTls::kNoMark;
        if (t.depth) --t.depth;
        g_fp_lost.fetch_add(1, std::memory_order_relaxed);
    }
    if (mark <= t.objs.size()) t.drain_to(mark);
    if (t.frame_pending) frame_pool_renew(t);
}

std::atomic<uintptr_t> g_autorelease_checkpoint_ra{0};

// One iteration of the checkpointed loop has ended (see objc_runtime.hpp). The first hit only records the mark:
// whatever the thread autoreleased before it (the loop's setup and its first iteration, a handful of objects) stays,
// as it would under objc4. Every later hit releases what was autoreleased since the previous one. A thread that does
// have a pool open is left alone: its pool pops will release the objects.
void autorelease_checkpoint_hit() {
    PoolTls& t = pool_tls();
    if (t.rv_handoff) t.flush_handoff();
    g_ckpt_hits.fetch_add(1, std::memory_order_relaxed);
    if (t.depth != 0) {
        if (g_ckpt_with_pool.fetch_add(1, std::memory_order_relaxed) == 0) {
            const ThreadLabel thread;
            MLR_LOGW(kTag, "Autorelease checkpoint: hit on thread %s with %u pool(s) open; nothing released there",
                     thread.text, t.depth);
        }
        return;
    }
    if (t.checkpoint_mark == PoolTls::kNoMark || t.objs.size() < t.checkpoint_mark) {
        if (t.checkpoint_mark == PoolTls::kNoMark) {
            const ThreadLabel thread;
            MLR_LOGI(kTag, "Autorelease checkpoint: first hit on thread %s (no pool open, %zu objects autoreleased "
                     "before it stay); from now on each hit releases what the thread autoreleased since the last",
                     thread.text, t.objs.size());
        }
        t.checkpoint_mark = t.objs.size();
        return;
    }
    const size_t n = t.objs.size() - t.checkpoint_mark;
    if (n) {
        t.drain_to(t.checkpoint_mark);
        g_ckpt_drained.fetch_add(n, std::memory_order_relaxed);
    }
}

namespace {
ObjcObject* autorelease_from(ObjcObject* obj, const void* ra);
bool owe_to_pool(ObjcObject* obj, HostObjHeader* hdr);
}
ObjcObject* autorelease_object(ObjcObject* obj) { return autorelease_from(obj, __builtin_return_address(0)); }

namespace {
// An object that counts for itself: the pool sends it -release (release_object).
ObjcObject* autorelease_own_count(ObjcObject* obj) {
    PoolTls& t = pool_tls();
    t.objs.push_back(obj);
    count_event(kStArAdded, g_ar_added);
    if (t.depth == 0) count_event(kStArNoPool, g_ar_no_pool);
    return obj;
}
// `ra`: where the call came from (the game's code for objc_autorelease and -autorelease, ours otherwise).
ObjcObject* autorelease_from(ObjcObject* obj, const void* ra) {
    if (!is_valid_heap_objc_ptr(obj)) return obj;
    if (counts_itself(obj)) return autorelease_own_count(obj);
    if (game_obj(obj)) {
        if (!autorelease_enabled()) return obj;
        PoolTls& t = pool_tls();
        t.objs.push_back(obj);
        count_event(kStArAdded, g_ar_added);
        if (t.depth == 0) count_event(kStArNoPool, g_ar_no_pool);
        return obj;
    }
    auto* hdr = reinterpret_cast<HostObjHeader*>(reinterpret_cast<uint8_t*>(obj) - sizeof(HostObjHeader));
    if (hdr->magic != kHostObjMagic) {
        if (is_malloc_block(obj) && autorelease_enabled()) pool_tls().objs.push_back(obj);
        return obj;  // else a constant / static object: nothing to release
    }
    ObjcClass* cls = hdr->cls;
    if (!cls || !cls->pool_managed.load(std::memory_order_relaxed) || !autorelease_enabled()) {
        // A string the game autoreleases itself (one call site of Unity's player did so 50-90 times a frame in
        // Saleblazers, log 0.3.67 175705, and those strings stayed for good): owed to the pool like a string from a
        // convenience constructor, so released with it only after a use that keeps nothing.
        if (cls && cls->owed_on_autorelease.load(std::memory_order_relaxed) && owe_to_pool(obj, hdr)) {
            stat_add(kStOwedAutoreleased);
            return obj;
        }
        if (cls) {
            count_autorelease_ignored(cls);
            note_ignored_caller(cls, ra);
        }
        count_event(kStArIgnored, g_ar_ignored);
        return obj;
    }
    PoolTls& t = pool_tls();
    t.objs.push_back(obj);
    count_event(kStArAdded, g_ar_added);
    if (t.depth == 0) {
        // No pool on this thread: the object lives until the thread exits, as with objc4 (which logs "autoreleased
        // with no pool in place - just leaking"). Named once per thread so that a busy pool-less thread shows up.
        count_event(kStArNoPool, g_ar_no_pool);
        if (!t.warned && t.objs.size() >= 4096) {
            t.warned = true;
            MLR_LOGW(kTag, "Autorelease: this thread has released no pool for %zu autoreleased objects (latest "
                     "class %s): they stay alive until the thread exits", t.objs.size(), cls->name ? cls->name : "?");
        }
    }
    return obj;
}
}  // namespace

namespace {
// true: the thread's innermost pool took an entry for the (host) object. false: nothing changed (no pool open, the
// legacy paths, autorelease off, or the object has an entry already: one reference per object is owed at a time).
bool owe_to_pool(ObjcObject* obj, HostObjHeader* hdr) {
    if (legacy() || !autorelease_enabled()) return false;
    PoolTls& t = pool_tls();
    if (t.depth == 0) {  // nothing would release it on macOS either
        stat_add(kStOwedNoPool);
        return false;
    }
    if (hdr->flags.fetch_or(kHdrOwed, std::memory_order_acq_rel) & kHdrOwed) return false;
    t.objs.push_back(reinterpret_cast<ObjcObject*>(reinterpret_cast<uintptr_t>(obj) | kOwedEntry));
    stat_add(kStOwedMade);
    return true;
}
}  // namespace

ObjcObject* autorelease_made(ObjcObject* obj) {
    if (is_valid_heap_objc_ptr(obj) && counts_itself(obj)) return autorelease_own_count(obj);
    if (!arc_program() || !autorelease_enabled() || !is_valid_heap_objc_ptr(obj) || header_of(obj)->magic != kHostObjMagic) {
        return autorelease_object(obj);
    }
    PoolTls& t = pool_tls();
    t.objs.push_back(obj);
    count_event(kStArAdded, g_ar_added);
    if (t.depth == 0) count_event(kStArNoPool, g_ar_no_pool);
    return obj;
}

ObjcObject* autorelease_fresh(ObjcObject* obj) {
    if (!fresh_objects_freed()) return autorelease_object(obj);
    if (obj) stat_add(kStFresh);
    return autorelease_made(obj);
}

ObjcObject* retain_autorelease(ObjcObject* obj, const void* ra) {
    if (!is_valid_heap_objc_ptr(obj)) return obj;
    retain_object(obj);
    if (counts_itself(obj)) return autorelease_own_count(obj);
    if (fresh_objects_freed()) return autorelease_made(obj);  // the reference is this call's own, whatever the class
    HostObjHeader* hdr = header_of(obj);
    if (hdr->magic == kHostObjMagic && hdr->cls && hdr->cls->owed_on_autorelease.load(std::memory_order_relaxed) &&
        !legacy() && autorelease_enabled()) {
        PoolTls& t = pool_tls();
        if (t.depth != 0) {
            t.objs.push_back(obj);
            count_event(kStArAdded, g_ar_added);
            return obj;
        }
    }
    return autorelease_from(obj, ra);
}

ObjcObject* autorelease_owed(ObjcObject* obj) {
    if (!is_valid_heap_objc_ptr(obj)) return obj;
    HostObjHeader* hdr = header_of(obj);
    if (hdr->magic == kHostObjMagic) owe_to_pool(obj, hdr);
    return obj;
}

void vouch_unkept(void* p) {
    auto* obj = static_cast<ObjcObject*>(p);
    if (!is_valid_heap_objc_ptr(obj)) return;
    HostObjHeader* hdr = header_of(obj);
    if (hdr->magic != kHostObjMagic) return;  // a constant of the game: nothing to release
    uint32_t f = hdr->flags.load(std::memory_order_relaxed);
    while ((f & (kHdrOwed | kHdrVouched)) == kHdrOwed) {
        if (hdr->flags.compare_exchange_weak(f, f | kHdrVouched, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            stat_add(kStOwedVouched);
            return;
        }
    }
}

void keep_owed(void* p) {
    auto* obj = static_cast<ObjcObject*>(p);
    if (!is_valid_heap_objc_ptr(obj)) return;
    HostObjHeader* hdr = header_of(obj);
    if (hdr->magic != kHostObjMagic) return;
    if (hdr->flags.load(std::memory_order_relaxed) & kHdrOwed) {
        if (hdr->flags.fetch_and(~(kHdrOwed | kHdrVouched), std::memory_order_acq_rel) & kHdrOwed) stat_add(kStOwedKept);
    }
}

void mark_factory_ref(ObjcObject* obj) {
    if (!is_valid_heap_objc_ptr(obj)) return;
    HostObjHeader* hdr = header_of(obj);
    if (hdr->magic == kHostObjMagic) hdr->flags.fetch_or(kHdrFactory, std::memory_order_acq_rel);
}

void drop_factory_ref(void* p) {
    auto* obj = static_cast<ObjcObject*>(p);
    if (!is_valid_heap_objc_ptr(obj)) return;
    HostObjHeader* hdr = header_of(obj);
    if (hdr->magic != kHostObjMagic || !(hdr->flags.load(std::memory_order_acquire) & kHdrFactory)) return;
    // The only reference: the caller took none of its own (code without ARC uses the object until its pool closes).
    if (hdr->refcount.load(std::memory_order_acquire) < 2) return;
    if (!(hdr->flags.fetch_and(~kHdrFactory, std::memory_order_acq_rel) & kHdrFactory)) return;
    release_object(obj);
}

void unkept_arg_method(void*, SEL, void* arg) { vouch_unkept(arg); }

// --- Return-value handshake (runtime audit O10) ---
// ARC code that keeps a returned object emits `bl <call>; mov x29, x29; bl objc_retainAutoreleasedReturnValue`, and a
// method returning an object at +0 ends with `b objc_autoreleaseReturnValue`. objc4 elides the pair: when the
// instruction at objc_autoreleaseReturnValue's return address (the caller's return point, since the callee
// tail-called it) is that marker, the object is not autoreleased but handed over in TLS at +1, and
// objc_retainAutoreleasedReturnValue takes it instead of retaining. The marker means the very next thing the caller
// does is that call with the same object in x0, so the hand-off cannot leak; still, it is claimed only for the same
// object, and an unclaimed one goes to the pool at the next claim, pool pop, checkpoint or thread exit.
// It is applied only where it is valid and changes nothing but the pool round trip:
//  - the return address must lie in the game image (and is read only then). A game method called from our C++
//    (mlr_objc_msgSend from a framework shim) returns into our code, which never claims.
//  - only for instances of pool-managed classes. For the others autorelease_object is a counted no-op, so the
//    retain in objc_retainAutoreleasedReturnValue left one reference for ever; a hand-off would let the game's
//    release free an object that host code may still hold without a retain (ObjcClass::pool_managed).
// Our own framework methods never call objc_autoreleaseReturnValue (they autorelease in C++), so this only touches
// methods implemented in the game binary.
// Measured in the 2.5 macOS binary (work/cp2077_bin, scan of __text): 66 `mov x29, x29` markers, every one followed by
// `bl objc_retainAutoreleasedReturnValue`; one `b objc_autoreleaseReturnValue` (vm 0x100499f34, a Wwise
// AVAudioEngine sink function returning an AVAudioFormat, 4 of the marker call sites call it). AVAudioFormat is not
// pool-managed, so in this build the hand-off is not expected to fire; the "ObjC paths" log line counts every case.
namespace {
constexpr uint32_t kArcReturnMarker = 0xAA1D03FD;  // mov x29, x29

ObjcObject* autorelease_return_value(ObjcObject* obj, const void* ra) {
    if (!is_valid_heap_objc_ptr(obj)) return obj;
    if (counts_itself(obj)) return autorelease_own_count(obj);
    HostObjHeader* hdr = header_of(obj);
    // Constant / static object: autorelease_object ignores it too. One in the game's memory goes to the pool.
    if (hdr->magic != kHostObjMagic) return game_obj(obj) ? autorelease_object(obj) : obj;
    ObjcClass* cls = hdr->cls;
    if (!cls || !(cls->pool_managed.load(std::memory_order_relaxed) || arc_program()) || !autorelease_enabled()) {
        stat_add(kStRvNotManaged);
        return autorelease_object(obj);
    }
    const auto ra_u = reinterpret_cast<uintptr_t>(ra);
    if (game_vm_of(ra) == 0 || (ra_u & 3) != 0) {
        stat_add(kStRvOutside);
        return autorelease_made(obj);
    }
    uint32_t insn = 0;
    std::memcpy(&insn, ra, sizeof(insn));  // __TEXT of the game image is mapped r-x
    if (insn != kArcReturnMarker) {
        stat_add(kStRvNoMarker);
        return autorelease_made(obj);
    }
    PoolTls& t = pool_tls();
    if (t.rv_handoff) t.flush_handoff();
    t.rv_handoff = obj;
    return obj;
}

// objc_retainAutoreleasedReturnValue / objc_claimAutoreleasedReturnValue / objc_unsafeClaimAutoreleasedReturnValue:
// true when `obj` is the object handed over at +1 (that reference is now the caller's). A different pending object
// was not claimed by its caller: it goes to the pool as objc_autoreleaseReturnValue would have put it.
bool take_return_value(ObjcObject* obj) {
    PoolTls& t = pool_tls();
    ObjcObject* h = t.rv_handoff;
    if (!h) return false;
    if (h == obj) {
        t.rv_handoff = nullptr;
        stat_add(kStRvElided);
        return true;
    }
    t.flush_handoff();
    return false;
}
}  // namespace

void log_object_stats(double secs, uint64_t frames) {
    struct Row {
        const char* name;
        int64_t live;
        uint64_t created, ignored;
    };
    static std::unordered_map<const ObjcClass*, std::pair<uint64_t, uint64_t>> s_prev;  // created, ignored
    static uint64_t s_added = 0, s_released = 0, s_no_pool = 0, s_pushes = 0;
    // Per-thread class counters (new paths) summed by stats_index; the shared atomics of the class (legacy paths, or
    // a class without an index) are added below, so a switch of the paths at any time keeps the totals right.
    struct ClassSum {
        int64_t live = 0;
        uint64_t created = 0, ignored = 0;
    };
    const uint32_t n_indices = std::min(g_next_stats_index.load(std::memory_order_relaxed),
                                        kClassStatsChunk * kClassStatsChunks);
    std::vector<ClassSum> sums(n_indices);
    for (const ThreadStats* s = g_stats_all.load(std::memory_order_acquire); s; s = s->next_all) {
        for (uint32_t c = 0; c < kClassStatsChunks && c * kClassStatsChunk < n_indices; ++c) {
            const ClassStatsChunk* chunk = s->chunks[c].load(std::memory_order_acquire);
            if (!chunk) continue;
            for (uint32_t j = 0; j < kClassStatsChunk && c * kClassStatsChunk + j < n_indices; ++j) {
                ClassSum& sum = sums[c * kClassStatsChunk + j];
                sum.live += chunk->c[j].live.load(std::memory_order_relaxed);
                sum.created += chunk->c[j].created.load(std::memory_order_relaxed);
                sum.ignored += chunk->c[j].ignored.load(std::memory_order_relaxed);
            }
        }
    }
    std::vector<Row> rows;
    int64_t total_live = 0;
    {
        std::lock_guard lock(g_objc_mtx);
        for (const auto& [name, cls] : g_classes) {
            const ClassSum per_thread = cls->stats_index < n_indices ? sums[cls->stats_index] : ClassSum{};
            const int64_t live = cls->live.load(std::memory_order_relaxed) + per_thread.live;
            const uint64_t created = cls->created.load(std::memory_order_relaxed) + per_thread.created;
            const uint64_t ignored = cls->autorelease_ignored.load(std::memory_order_relaxed) + per_thread.ignored;
            auto& prev = s_prev[cls];
            Row r{cls->name, live, created - prev.first, ignored - prev.second};
            prev = {created, ignored};
            total_live += live;
            if (live > 0 || r.created || r.ignored) rows.push_back(r);
        }
    }
    const double f = static_cast<double>(frames ? frames : 1);
    std::string by_live, by_ignored;
    char buf[160];
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.live > b.live; });
    for (size_t i = 0; i < rows.size() && i < 10; ++i) {
        std::snprintf(buf, sizeof(buf), " %s=%lld(+%.1f/frame)", rows[i].name ? rows[i].name : "?",
                      static_cast<long long>(rows[i].live), static_cast<double>(rows[i].created) / f);
        by_live += buf;
    }
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.ignored > b.ignored; });
    for (size_t i = 0; i < rows.size() && i < 6 && rows[i].ignored; ++i) {
        std::snprintf(buf, sizeof(buf), " %s=%.1f/frame", rows[i].name ? rows[i].name : "?",
                      static_cast<double>(rows[i].ignored) / f);
        by_ignored += buf;
    }
    // Where those ignored autoreleases came from: the busiest call sites of this window.
    {
        struct Site {
            uintptr_t ra;
            const ObjcClass* cls;
            uint64_t n;
        };
        static uint64_t s_seen[kIgnoredCallers] = {};
        std::vector<Site> sites;
        for (unsigned i = 0; i < kIgnoredCallers; ++i) {
            const uint64_t n = g_ignored_callers[i].n.load(std::memory_order_relaxed);
            if (n > s_seen[i]) {
                sites.push_back({g_ignored_callers[i].ra.load(std::memory_order_relaxed),
                                 g_ignored_callers[i].cls.load(std::memory_order_relaxed), n - s_seen[i]});
            }
            s_seen[i] = n;
        }
        std::sort(sites.begin(), sites.end(), [](const Site& a, const Site& b) { return a.n > b.n; });
        if (!sites.empty()) by_ignored += " | called from:";
        for (size_t i = 0; i < sites.size() && i < 5; ++i) {
            std::snprintf(buf, sizeof(buf), " %s at %s=%.1f/frame", sites[i].cls && sites[i].cls->name ? sites[i].cls->name : "?",
                          caller_place(sites[i].ra).c_str(), static_cast<double>(sites[i].n) / f);
            by_ignored += buf;
        }
    }
    const uint64_t added = g_ar_added.load(std::memory_order_relaxed) + stat_total(kStArAdded);
    const uint64_t released = g_ar_released.load(std::memory_order_relaxed) + stat_total(kStArReleased);
    const uint64_t no_pool = g_ar_no_pool.load(std::memory_order_relaxed) + stat_total(kStArNoPool);
    const uint64_t pushes = g_ar_pushes.load(std::memory_order_relaxed) + stat_total(kStArPushes);
    // Autorelease checkpoint of the frame-generation present thread: hits, objects it released (they are part of
    // "released by pools" too), hits on a thread that had a pool open.
    static uint64_t s_ckpt_hits = 0, s_ckpt_drained = 0;
    const uint64_t ckpt_hits = g_ckpt_hits.load(std::memory_order_relaxed);
    const uint64_t ckpt_drained = g_ckpt_drained.load(std::memory_order_relaxed);
    std::string ckpt;
    if (g_autorelease_checkpoint_ra.load(std::memory_order_relaxed) == 0) {
        ckpt = "not armed";
    } else {
        std::snprintf(buf, sizeof(buf), "%llu hits, %.1f/frame released, %llu hits with a pool open",
                      static_cast<unsigned long long>(ckpt_hits - s_ckpt_hits),
                      static_cast<double>(ckpt_drained - s_ckpt_drained) / f,
                      static_cast<unsigned long long>(g_ckpt_with_pool.load(std::memory_order_relaxed)));
        ckpt = buf;
    }
    MLR_LOGI(kTag, "ObjC objects %.1fs: %lld live | most live (created per frame):%s | autorelease%s: %.1f/frame "
             "added, %.1f/frame released by pools, %.1f pools/frame, %.1f/frame on threads without a pool, %llu "
             "waiting | frame-generation present checkpoint: %s | not pool-managed (autorelease ignored):%s",
             secs, static_cast<long long>(total_live), by_live.c_str(), autorelease_enabled() ? "" : " (OFF)",
             static_cast<double>(added - s_added) / f, static_cast<double>(released - s_released) / f,
             static_cast<double>(pushes - s_pushes) / f, static_cast<double>(no_pool - s_no_pool) / f,
             static_cast<unsigned long long>(added - released), ckpt.c_str(),
             by_ignored.empty() ? " none" : by_ignored.c_str());
    MLR_LOGI(kTag, "ObjC object life cycle (game classes, whole run): %s | .cxx_construct %llu, -dealloc %llu, "
             ".cxx_destruct %llu | objects in the game's own memory: %llu made, %llu freed by their -dealloc",
             object_lifecycle() ? "on" : "off",
             static_cast<unsigned long long>(g_lc_constructed.load(std::memory_order_relaxed)),
             static_cast<unsigned long long>(g_lc_deallocs.load(std::memory_order_relaxed)),
             static_cast<unsigned long long>(g_lc_destructed.load(std::memory_order_relaxed)),
             static_cast<unsigned long long>(g_game_mem_made.load(std::memory_order_relaxed)),
             static_cast<unsigned long long>(g_game_mem_freed.load(std::memory_order_relaxed)));
    if (g_frame_pools.load(std::memory_order_relaxed)) {
        MLR_LOGI(kTag, "Frame autorelease pools (whole run): renewed %llu, objects released %llu, renewals waiting for "
                 "a pool of the game %llu, closed with a pool of the game %llu",
                 static_cast<unsigned long long>(g_fp_renewed.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_fp_released.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_fp_waits.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_fp_lost.load(std::memory_order_relaxed)));
    }
    s_added = added;
    s_released = released;
    s_no_pool = no_pool;
    s_pushes = pushes;
    s_ckpt_hits = ckpt_hits;
    s_ckpt_drained = ckpt_drained;

    // Runtime audit O4 / O10 fast paths (counted on the new paths only; the legacy paths have no such counters).
    if (legacy()) {
        MLR_LOGI(kTag, "ObjC paths %.1fs: LEGACY (set_legacy_paths(true): shared_mutex normalize_class, shared "
                 "counters, calloc'ed NSAutoreleasePool objects, isKindOfClass and super sends under the runtime "
                 "mutex, no return-value handshake)", secs);
        return;
    }
    static uint64_t s_st[kStCount] = {};
    uint64_t d[kStCount];
    for (unsigned i = 0; i < kStCount; ++i) {
        const uint64_t now = stat_total(static_cast<StatId>(i));
        d[i] = now - s_st[i];
        s_st[i] = now;
    }
    auto pf = [&](StatId id) { return static_cast<double>(d[id]) / f; };
    if (arc_program()) {
        MLR_LOGI(kTag, "Objects made for an ARC program (data, texts and lists of files, JSON trees counted once each) %.1fs: "
                 "%.1f/frame given to its pools, %llu in the whole run%s", secs, pf(kStFresh),
                 static_cast<unsigned long long>(s_st[kStFresh]),
                 fresh_objects_freed() ? "" : " (OFF: MACHLATOR_FACTORY_OBJECTS=0, they stay for good)");
    }
    MLR_LOGI(kTag, "ObjC paths %.1fs: new | NSAutoreleasePool objects %.1f/frame reused from the thread's free list, "
             "%.1f/frame allocated | super sends %.1f/frame from the cache, %.1f/frame looked up under the mutex | "
             "isKindOfClass %.1f/frame without the mutex | return-value handshake: %.1f/frame elided, pooled "
             "because: %.1f/frame class not pool-managed, %.1f/frame caller outside the game image, %.1f/frame no "
             "mov x29,x29 marker; %llu unclaimed hand-offs",
             secs, pf(kStPoolReused), pf(kStPoolFresh), pf(kStSuperHits), pf(kStSuperMisses), pf(kStKindOf),
             pf(kStRvElided), pf(kStRvNotManaged), pf(kStRvOutside), pf(kStRvNoMarker),
             static_cast<unsigned long long>(d[kStRvStale]));
    // Objects owed to a pool (autorelease_owed): how many the constructors handed out, how many a use that keeps no
    // pointer vouched for, how many the closing pool released, how many stayed because nobody vouched, and how many
    // were kept (keep_owed: put in a container that does not retain, or kept by the runtime) - those stay for good.
    MLR_LOGI(kTag, "Objects owed to a pool %.1fs (strings and data our methods made or the game autoreleased): "
             "%.1f/frame made (%.1f of them autoreleased by the game), %.1f/frame read or used as a Metal label, "
             "%.1f/frame released when their pool closed, %.1f/frame left (no such use), %.1f/frame with no pool open "
             "(left), %.1f/frame kept by a container that does not retain or by the runtime (left)",
             secs, pf(kStOwedMade), pf(kStOwedAutoreleased), pf(kStOwedVouched), pf(kStOwedReleased), pf(kStOwedLeft),
             pf(kStOwedNoPool), pf(kStOwedKept));
}

// +initialize: before the first message to a class or to an instance of it, superclasses first, once. The first message
// always misses the method cache, so the slow path is the place. Never sent before 0.3.8.
namespace {
std::recursive_mutex g_initialize_mtx;  // another thread's first message waits for the method to return, as in objc4
bool initialize_pending(ObjcClass* cls) {
    for (ObjcClass* c = cls; c && is_host_class(c); c = normalize_class(c->superclass)) {
        if (c->needs_initialize.load(std::memory_order_acquire)) return true;
    }
    return false;
}
// false: a +initialize of the chain has not returned yet (this call comes from inside it). What is looked up then must not
// be cached, or another thread's message would find it there and not wait.
bool run_initialize(ObjcClass* cls) {
    ObjcClass* chain[64];
    int n = 0;
    for (ObjcClass* c = cls; c && n < 64; c = normalize_class(c->superclass)) {
        if (!is_host_class(c)) {  // a link the runtime did not create: the +initialize chain ends there
            log_foreign_class(cls, nullptr, c, "a superclass link", "initialize", n);
            break;
        }
        if (c->needs_initialize.load(std::memory_order_acquire)) chain[n++] = c;
    }
    if (n == 0) return true;
    std::lock_guard lock(g_initialize_mtx);
    while (n-- > 0) {
        ObjcClass* c = chain[n];
        if (c->initializing || !c->needs_initialize.load(std::memory_order_acquire)) continue;
        c->initializing = true;  // messages +initialize itself sends to the class go through
        MLR_LOGI(kTag, "+[%s initialize]", c->name ? c->name : "?");
        {
            AutoreleasePoolScope pool;
            reinterpret_cast<void (*)(ObjcClass*, SEL)>(c->own_initialize)(guest_class(c), register_selector("initialize"));
        }
        c->needs_initialize.store(false, std::memory_order_release);
    }
    return !initialize_pending(cls);
}
std::atomic<bool> g_any_initialize{false};
}  // namespace

// Slow path of mlr_objc_msgSend (cache miss, or a receiver the assembly probe does not handle).
extern "C" IMP mlr_objc_lookup_imp(ObjcObject* self, SEL op) {
    if (!is_valid_heap_objc_ptr(self) || !op) return unimplemented_imp();
    g_imp_slow_lookups.fetch_add(1, std::memory_order_relaxed);
    const uint64_t epoch = g_imp_epoch.load(std::memory_order_acquire);
    ObjcClass* cls = nullptr;
    if (!legacy()) {
        // A raw guest class object as receiver: class method of its host class.
        ObjcClass* host = raw_map_find(self);
        if (!host && raw_identity()) host = realize_unlisted_class(self);
        if (host) cls = host->isa;
    } else {
        std::shared_lock lock(g_raw_mtx);
        if (auto it = g_raw_class_map.find(self); it != g_raw_class_map.end()) {
            cls = it->second->isa;  // a raw guest class object as receiver: class method of its host class
        }
    }
    // The cache is keyed by the receiver's isa, so a result is cacheable only when it follows from the isa alone. A
    // raw guest class receiver qualifies when its raw metaclass maps to the same host metaclass.
    // class_of also heals an isa the game wrote over (from the object's header), so a message to such an object still
    // finds its method.
    ObjcClass* const isa_cls = dispatch_class_of(self);
    bool cacheable = isa_cls != nullptr && (!cls || cls == isa_cls);
    if (!cls) cls = isa_cls;
    // Not one of the runtime's classes: a raw guest class object that never got normalized, or a stale pointer. Reading
    // cur->methods out of it is how No Man's Sky 4.70 died (normalize_class hands unknown pointers back unchanged).
    if (!cls) return unimplemented_imp();
    if (!is_host_class(cls)) {
        static std::atomic<uint32_t> s_bad_cls{0};
        if (s_bad_cls.fetch_add(1, std::memory_order_relaxed) < 16) {
            MLR_LOGW(kTag, "ObjC lookup: class %p of receiver %p (isa %p) is not a class the runtime created, for "
                     "selector '%s' - answering \"not implemented\"", static_cast<const void*>(cls),
                     static_cast<const void*>(self), self->isa, op);
        }
        return unimplemented_imp();
    }
    if (g_any_initialize.load(std::memory_order_acquire)) {
        if (cls->is_metaclass) {  // a class method: the class is the receiver itself
            ObjcClass* raw_self_cls = normalize_class(self);
            if (is_host_class(raw_self_cls) && !run_initialize(raw_self_cls)) cacheable = false;
        } else if (!run_initialize(cls)) {
            cacheable = false;
        }
    }
    IMP found = unimplemented_imp();
    const void* foreign = nullptr;  // a chain step the runtime cannot take (logged once the lock is released)
    const char* foreign_where = nullptr;
    int foreign_depth = 0;
    {
        std::lock_guard lock(g_objc_mtx);
        const bool own_storage = foreign_class_locked(cls);  // set_storage_class
        int depth = 0;
        for (ObjcClass* cur = cls; cur != nullptr && depth < 64; ++depth) {
            if (!is_host_class(cur)) {
                cacheable = false;
                foreign = cur;
                foreign_where = depth == 0 ? "the receiver's class" : "a superclass link";
                foreign_depth = depth;
                break;
            }
            if (auto it = cur->methods.find(std::string_view(op)); it != cur->methods.end()) {
                found = for_receiver_locked(cur, op, it->second, own_storage);
                break;
            }
            cur = normalize_class(cur->superclass);
        }
    }
    if (foreign) log_foreign_class(self, self->isa, foreign, foreign_where, op, foreign_depth);
    if (cacheable) {
        imp_cache_insert(reinterpret_cast<uintptr_t>(self->isa), reinterpret_cast<uintptr_t>(op),
                         reinterpret_cast<uintptr_t>(found), epoch);
    }
    return found;
}

namespace {
IMP super_lookup_locked(ObjcSuper* sup, SEL op) {
    ObjcClass* current = normalize_class(sup->super_class);
    // objc_msgSendSuper2 passes the CURRENT class (whose method invokes [super ...])
    // in sup->super_class, so lookup MUST start at current->superclass.
    ObjcClass* start = current ? normalize_class(current->superclass) : nullptr;
    std::lock_guard lock(g_objc_mtx);
    const bool own_storage = perhaps_foreign_locked(current);
    int depth = 0;
    for (ObjcClass* cur = start; cur != nullptr && depth < 64;
         cur = normalize_class(cur->superclass), ++depth) {
        if (!is_host_class(cur)) {
            log_foreign_class(sup->receiver, current, cur, depth == 0 ? "the superclass" : "a superclass link", op,
                              depth);
            return unimplemented_imp();
        }
        if (auto it = cur->methods.find(std::string_view(op)); it != cur->methods.end()) {
            return for_receiver_locked(cur, op, it->second, own_storage);
        }
    }
    return unimplemented_imp();
}
}  // namespace

// Lookup half of mlr_objc_msgSendSuper2. On the new paths (runtime audit O4) answered from g_super_cache without a
// lock: the result depends only on (super_class as passed, SEL), i.e. on the raw-class map, the superclass links and
// the method tables, and every change to those runs imp_cache_invalidate (which drops this table too). A miss looks
// up under g_objc_mtx as before and caches the result, the unimplemented-selector IMP included (as objc_msgSend's
// cache does), unless an invalidation ran meanwhile (epoch check in imp_cache_insert_into).
extern "C" IMP mlr_objc_lookup_super_imp(ObjcSuper* sup, SEL op) {
    if (!sup || !sup->receiver || !sup->super_class || !op) {
        return unimplemented_imp();
    }
    if (legacy()) return super_lookup_locked(sup, op);
    const auto key = reinterpret_cast<uintptr_t>(sup->super_class);
    const auto sel = reinterpret_cast<uintptr_t>(op);
    if (const ImpCache* c = g_super_cache.load(std::memory_order_acquire)) {
        if (const uintptr_t imp = imp_cache_probe(c, key, sel)) {
            stat_add(kStSuperHits);
            return reinterpret_cast<IMP>(imp);
        }
    }
    stat_add(kStSuperMisses);
    const uint64_t epoch = g_imp_epoch.load(std::memory_order_acquire);
    const IMP found = super_lookup_locked(sup, op);
    imp_cache_insert_into(g_super_cache, kSuperCacheMinCapacity, key, sel, reinterpret_cast<uintptr_t>(found), epoch);
    return found;
}

// Lookup half of mlr_objc_msgSendSuper (the original objc_msgSendSuper): struct objc_super's class is where the search
// STARTS (the superclass itself), not the current class as in objc_msgSendSuper2.
extern "C" IMP mlr_objc_lookup_super1_imp(ObjcSuper* sup, SEL op) {
    if (!sup || !sup->receiver || !sup->super_class || !op) return unimplemented_imp();
    ObjcClass* start = normalize_class(sup->super_class);
    ObjcClass* const receiver_class = const_cast<ObjcClass*>(object_class(sup->receiver));
    std::lock_guard lock(g_objc_mtx);
    const bool own_storage = foreign_class_locked(receiver_class);
    int depth = 0;
    for (ObjcClass* cur = start; cur != nullptr && depth < 64; cur = normalize_class(cur->superclass), ++depth) {
        if (!is_host_class(cur)) {
            log_foreign_class(sup->receiver, start, cur, "the superclass", op, depth);
            return unimplemented_imp();
        }
        if (auto it = cur->methods.find(std::string_view(op)); it != cur->methods.end()) {
            return for_receiver_locked(cur, op, it->second, own_storage);
        }
    }
    return unimplemented_imp();
}

#if defined(__aarch64__)
#if defined(__ARM_FEATURE_RCPC)
#define MLR_LOAD_ACQUIRE "ldapr"
#else  // the device tests are built for plain armv8
#define MLR_LOAD_ACQUIRE "ldar"
#endif
// mlr_objc_msgSend fast path: probe mlr_objc_imp_cache for (isa, SEL) and tail-jump to the IMP. Only x9-x17 are
// touched, so the argument registers (x0-x8, q0-q7) reach the IMP unchanged. A null table, an empty slot (miss) or
// a receiver that fails the heap-pointer check (misaligned / below 64 KiB, the C++ is_valid_heap_objc_ptr test)
// goes to the slow path, which saves the argument registers around mlr_objc_lookup_imp.
__asm__(
    ".text\n"
    ".align 4\n"
    ".global mlr_objc_msgSend\n"
    ".type mlr_objc_msgSend, %function\n"
    "mlr_objc_msgSend:\n"
    "  cbz x0, 1f\n"
    "  tst x0, #7\n"
    "  b.ne 3f\n"
    "  and x9, x0, #0x00ffffffffffffff\n"
    "  cmp x9, #16, lsl #12\n" /* 0x10000 */
    "  b.lo 3f\n"
    "  ldr x9, [x0]\n"                       /* isa */
    "  adrp x10, mlr_objc_imp_cache\n"
    "  ldr x10, [x10, :lo12:mlr_objc_imp_cache]\n"
    "  cbz x10, 3f\n"
    "  ldp x11, x12, [x10]\n"                /* mask, shift */
    "  ldr x14, [x10, #16]\n"                /* hash multiplier */
    "  eor x13, x9, x1, lsl #7\n"
    "  mul x13, x13, x14\n"
    "  lsr x13, x13, x12\n"
    "  add x15, x10, #32\n"                  /* entries */
    "4:\n"
    "  add x16, x15, x13, lsl #5\n"
    /* The entry's isa: acquire, for sel / imp are published before it with a release store and must be read after it.
       ldapr is enough: nothing here depends on the order against an earlier store-release of this thread, which is what
       ldar would wait for. */
    "  " MLR_LOAD_ACQUIRE " x17, [x16]\n"
    "  cbz x17, 3f\n"
    "  cmp x17, x9\n"
    "  b.ne 5f\n"
    "  ldr x17, [x16, #8]\n"
    "  cmp x17, x1\n"
    "  b.ne 5f\n"
    "  ldr x16, [x16, #16]\n"
    "  br x16\n"
    "5:\n"
    "  add x13, x13, #1\n"
    "  and x13, x13, x11\n"
    "  b 4b\n"
    "3:\n"
    "  stp x29, x30, [sp, #-224]!\n"
    "  mov x29, sp\n"
    "  stp x0, x1, [sp, #16]\n"
    "  stp x2, x3, [sp, #32]\n"
    "  stp x4, x5, [sp, #48]\n"
    "  stp x6, x7, [sp, #64]\n"
    "  str x8, [sp, #80]\n"
    "  stp q0, q1, [sp, #96]\n"
    "  stp q2, q3, [sp, #128]\n"
    "  stp q4, q5, [sp, #160]\n"
    "  stp q6, q7, [sp, #192]\n"
    "  bl  mlr_objc_lookup_imp\n"
    "  mov x16, x0\n"
    "  ldp q6, q7, [sp, #192]\n"
    "  ldp q4, q5, [sp, #160]\n"
    "  ldp q2, q3, [sp, #128]\n"
    "  ldp q0, q1, [sp, #96]\n"
    "  ldr x8, [sp, #80]\n"
    "  ldp x6, x7, [sp, #64]\n"
    "  ldp x4, x5, [sp, #48]\n"
    "  ldp x2, x3, [sp, #32]\n"
    "  ldp x0, x1, [sp, #16]\n"
    "  ldp x29, x30, [sp], #224\n"
    "  br  x16\n"
    /* nil receiver: objc4 returns 0 in x0 / x1 and d0-d3 (integer pairs, double and HFA struct returns such as an
       NSRect of four doubles). Memory behind x8 (larger struct returns) is left as it is, as in objc4. */
    "1:\n"
    "  mov x0, #0\n"
    "  mov x1, #0\n"
    "  fmov d0, xzr\n"
    "  fmov d1, xzr\n"
    "  fmov d2, xzr\n"
    "  fmov d3, xzr\n"
    "  ret\n"

    ".align 4\n"
    ".global mlr_objc_msgSendSuper2\n"
    ".type mlr_objc_msgSendSuper2, %function\n"
    "mlr_objc_msgSendSuper2:\n"
    "  cbz x0, 2f\n"
    "  ldr x16, [x0]\n"
    "  cbz x16, 2f\n"
    "  stp x29, x30, [sp, #-224]!\n"
    "  mov x29, sp\n"
    "  stp x0, x1, [sp, #16]\n"
    "  stp x2, x3, [sp, #32]\n"
    "  stp x4, x5, [sp, #48]\n"
    "  stp x6, x7, [sp, #64]\n"
    "  str x8, [sp, #80]\n"
    "  stp q0, q1, [sp, #96]\n"
    "  stp q2, q3, [sp, #128]\n"
    "  stp q4, q5, [sp, #160]\n"
    "  stp q6, q7, [sp, #192]\n"
    "  bl  mlr_objc_lookup_super_imp\n"
    "  mov x16, x0\n"
    "  ldp q6, q7, [sp, #192]\n"
    "  ldp q4, q5, [sp, #160]\n"
    "  ldp q2, q3, [sp, #128]\n"
    "  ldp q0, q1, [sp, #96]\n"
    "  ldr x8, [sp, #80]\n"
    "  ldp x6, x7, [sp, #64]\n"
    "  ldp x4, x5, [sp, #48]\n"
    "  ldp x2, x3, [sp, #32]\n"
    "  ldp x0, x1, [sp, #16]\n"
    "  ldp x29, x30, [sp], #224\n"
    "  ldr x0, [x0]\n" /* replace ObjcSuper* with receiver in x0 */
    "  br  x16\n"
    "2:\n"
    "  mov x0, #0\n"
    "  mov x1, #0\n"
    "  fmov d0, xzr\n"
    "  fmov d1, xzr\n"
    "  fmov d2, xzr\n"
    "  fmov d3, xzr\n"
    "  ret\n"

    ".align 4\n"
    ".global mlr_objc_msgSendSuper\n"
    ".type mlr_objc_msgSendSuper, %function\n"
    "mlr_objc_msgSendSuper:\n"
    "  cbz x0, 2b\n"
    "  ldr x16, [x0]\n"
    "  cbz x16, 2b\n"
    "  stp x29, x30, [sp, #-224]!\n"
    "  mov x29, sp\n"
    "  stp x0, x1, [sp, #16]\n"
    "  stp x2, x3, [sp, #32]\n"
    "  stp x4, x5, [sp, #48]\n"
    "  stp x6, x7, [sp, #64]\n"
    "  str x8, [sp, #80]\n"
    "  stp q0, q1, [sp, #96]\n"
    "  stp q2, q3, [sp, #128]\n"
    "  stp q4, q5, [sp, #160]\n"
    "  stp q6, q7, [sp, #192]\n"
    "  bl  mlr_objc_lookup_super1_imp\n"
    "  mov x16, x0\n"
    "  ldp q6, q7, [sp, #192]\n"
    "  ldp q4, q5, [sp, #160]\n"
    "  ldp q2, q3, [sp, #128]\n"
    "  ldp q0, q1, [sp, #96]\n"
    "  ldr x8, [sp, #80]\n"
    "  ldp x6, x7, [sp, #64]\n"
    "  ldp x4, x5, [sp, #48]\n"
    "  ldp x2, x3, [sp, #32]\n"
    "  ldp x0, x1, [sp, #16]\n"
    "  ldp x29, x30, [sp], #224\n"
    "  ldr x0, [x0]\n" /* replace ObjcSuper* with receiver in x0 */
    "  br  x16\n"

    /* IMP of unimplemented selectors. Reached by br from objc_msgSend / objc_msgSendSuper2, so x30 is the guest call
       site. Logs (mlr_objc_log_unimplemented, once per class + selector), then returns like a message to nil: 0 in
       x0 / x1 and d0-d3 whatever the method's return type. */
    ".align 4\n"
    ".global mlr_objc_unimplemented_sel\n"
    ".type mlr_objc_unimplemented_sel, %function\n"
    "mlr_objc_unimplemented_sel:\n"
    "  stp x29, x30, [sp, #-16]!\n"
    "  mov x29, sp\n"
    "  mov x2, x30\n"
    "  bl  mlr_objc_log_unimplemented\n"
    "  ldp x29, x30, [sp], #16\n"
    "  mov x0, #0\n"
    "  mov x1, #0\n"
    "  fmov d0, xzr\n"
    "  fmov d1, xzr\n"
    "  fmov d2, xzr\n"
    "  fmov d3, xzr\n"
    "  ret\n"
);
#else
// No objc_msgSend outside AArch64; the symbol only keeps the lookup functions above linkable.
extern "C" void mlr_objc_unimplemented_sel() {}
#endif

namespace {

// Apple ARM64 Mach-O internal ObjC ABI structs
struct RawObjcMethod {
    uint64_t name;   // const char*
    uint64_t types;  // const char*
    uint64_t imp;    // IMP
};

struct RawObjcMethodList {
    uint32_t entsize_and_flags;
    uint32_t count;
};

struct RawObjcClassRo {
    uint32_t flags;
    uint32_t instance_start;
    uint32_t instance_size;
    uint32_t reserved;
    uint64_t ivar_layout;
    uint64_t name;
    uint64_t base_methods;
    uint64_t base_protocols;
    uint64_t ivars;
    uint64_t weak_ivar_layout;
    uint64_t base_properties;
};

struct RawObjcClass {
    uint64_t isa;
    uint64_t superclass;
    uint64_t cache;
    uint64_t vtable;
    uint64_t data;  // pointer to class_ro_t (low bits are flags)
};

// --- Protocols ---
struct RawObjcProtocol {
    uint64_t isa;
    uint64_t name;       // const char*
    uint64_t protocols;  // RawObjcProtocolList*: what it adopts
    // methods, properties and sizes follow
};
struct RawObjcProtocolList {
    uint64_t count;
    uint64_t list[1];  // RawObjcProtocol*
};
std::shared_mutex g_protocol_mtx;
// What a class lists itself, with everything those protocols adopt.
std::unordered_map<const ObjcClass*, std::unordered_set<std::string>> g_class_protocols;
std::unordered_map<std::string, void*> g_protocols;  // of the program's images, by name: the first image's copy
std::atomic<uint32_t> g_protocol_gen{1};             // one up with every change of the two

const char* protocol_name(const void* protocol) {
    const auto* p = static_cast<const RawObjcProtocol*>(protocol);
    return p && p->name ? reinterpret_cast<const char*>(p->name) : nullptr;
}
void collect_protocol(const void* protocol, std::unordered_set<std::string>& out);
void collect_protocols(uint64_t list_addr, std::unordered_set<std::string>& out) {
    const auto* l = reinterpret_cast<const RawObjcProtocolList*>(list_addr);
    for (uint64_t i = 0; l && i < l->count && i < 4096; ++i) collect_protocol(reinterpret_cast<const void*>(l->list[i]), out);
}
void collect_protocol(const void* protocol, std::unordered_set<std::string>& out) {
    const char* name = protocol_name(protocol);
    if (name && out.insert(name).second) collect_protocols(static_cast<const RawObjcProtocol*>(protocol)->protocols, out);
}
void note_class_protocols(const ObjcClass* cls, uint64_t list_addr) {
    if (!cls || !list_addr) return;
    std::unique_lock lock(g_protocol_mtx);
    collect_protocols(list_addr, g_class_protocols[cls]);
    g_protocol_gen.fetch_add(1, std::memory_order_release);
}
// The protocol that Metal's protocol `p` adopts; "" for one that adopts NSObject only.
std::string_view metal_protocol_above(std::string_view p) {
    static constexpr std::pair<std::string_view, std::string_view> kAdopts[] = {
        {"MTLTexture", "MTLResource"},
        {"MTLBuffer", "MTLResource"},
        {"MTLAccelerationStructure", "MTLResource"},
        {"MTLIndirectCommandBuffer", "MTLResource"},
        {"MTLResource", "MTLAllocation"},
        {"MTLHeap", "MTLAllocation"},
        {"MTLRenderPipelineState", "MTLAllocation"},
        {"MTLComputePipelineState", "MTLAllocation"},
        {"MTLRenderCommandEncoder", "MTLCommandEncoder"},
        {"MTLParallelRenderCommandEncoder", "MTLCommandEncoder"},
        {"MTLComputeCommandEncoder", "MTLCommandEncoder"},
        {"MTLBlitCommandEncoder", "MTLCommandEncoder"},
        {"MTLAccelerationStructureCommandEncoder", "MTLCommandEncoder"},
        {"MTL4RenderCommandEncoder", "MTL4CommandEncoder"},
        {"MTL4ComputeCommandEncoder", "MTL4CommandEncoder"},
        {"MTLSharedEvent", "MTLEvent"},
        {"CAMetalDrawable", "MTLDrawable"},
    };
    for (const auto& [from, to] : kAdopts) {
        if (from == p) return to;
    }
    return {};
}
bool conforms_uncached(const ObjcClass* cls, std::string_view name) {
    if (name == "NSObject") return true;
    std::shared_lock lock(g_protocol_mtx);
    for (const ObjcClass* c = cls; c; c = __atomic_load_n(&c->superclass, __ATOMIC_ACQUIRE)) {
        if (const auto it = g_class_protocols.find(c); it != g_class_protocols.end() && it->second.count(std::string(name))) {
            return true;
        }
        const std::string_view n = c->name ? c->name : "";
        if (c->from_game || n.size() < 4 || (n.substr(0, 3) != "Mlr" && n.substr(0, 3) != "MLR")) continue;
        std::string_view p = n.substr(3);
        if (p.substr(0, 3) != "MTL" && p != "CAMetalDrawable") continue;
        for (; !p.empty(); p = metal_protocol_above(p)) {
            if (p == name) return true;
        }
        // The Metal 4 encoders are built on the classic ones, which is nobody's business: they are not those.
        return false;
    }
    return false;
}

// Base NSObject methods
// NSObject +allocWithZone: (the zone is ignored, as in objc4).
ObjcObject* ns_alloc_with_zone(ObjcClass* cls, SEL, void*) {
    ObjcClass* norm = normalize_class(cls);
    return alloc_object(norm, norm ? norm->instance_size : sizeof(ObjcObject));
}
// NSObject +alloc: with the object life cycle on, a game class that overrides +allocWithZone: gets it (objc4
// _objc_rootAlloc -> [cls allocWithZone:nil] for a class with custom AWZ). A class of add_game_memory_root always does.
ObjcObject* ns_alloc(ObjcClass* cls, SEL) {
    ObjcClass* norm = normalize_class(cls);
    if (norm && norm->custom_alloc_with_zone && (norm->game_memory || g_lifecycle.load(std::memory_order_relaxed))) {
        static const SEL s_awz = register_selector("allocWithZone:");
        return static_cast<ObjcObject*>(mlr_objc_msgSend(cls, s_awz, nullptr));
    }
    return ns_alloc_with_zone(cls, nullptr, nullptr);
}
// objc_alloc / objc_opt_new: a class with its own +alloc gets the message (objc4 callAlloc with custom AWZ), one of the
// runtime's as well as one of the game's.
bool sends_alloc(ObjcClass* norm) {
    if (!norm) return false;
    if (norm->host_alloc) return true;
    return (norm->custom_alloc || norm->custom_alloc_with_zone) &&
           (norm->game_memory || norm->raw || g_lifecycle.load(std::memory_order_relaxed));
}
ObjcObject* ns_init(ObjcObject* self, SEL) { return self; }
// +new is +alloc then -init sent to the instance: a class's own -init (MTLRenderPassDescriptor's makes its attachment
// objects) must run. Calling NSObject's -init directly left such instances half-built (Lies of P's render pass pool
// makes its descriptors with +new: -colorAttachments was nil and the first render pass crashed).
ObjcObject* ns_new(ObjcClass* cls, SEL s) {
    static const SEL s_init = register_selector("init");
    static const SEL s_alloc = register_selector("alloc");
    ObjcClass* norm = normalize_class(cls);
    void* obj = sends_alloc(norm) ? mlr_objc_msgSend(cls, s_alloc) : ns_alloc(cls, s);
    return static_cast<ObjcObject*>(mlr_objc_msgSend(obj, s_init));
}
ObjcObject* ns_retain(ObjcObject* self, SEL) { retain_object(self); return self; }
void ns_release(ObjcObject* self, SEL) { release_object(self); }
ObjcObject* ns_autorelease(ObjcObject* self, SEL) { return autorelease_from(self, __builtin_return_address(0)); }

// NSAutoreleasePool: -init opens a pool on the calling thread, -release / -drain pop it (and free the object).
// The game's Metal backend creates and drains thousands of them per frame (metal-cpp NS::AutoreleasePool: +alloc,
// -init, -release through objc_msgSend). On the new paths (runtime audit O4) +alloc takes a drained object from the
// thread's free list (pool_object_alloc / pool_object_recycle) instead of calloc + free.
struct NSAutoreleasePoolObj : ObjcObject {
    void* token;
};
ObjcObject* nspool_alloc(ObjcClass* cls, SEL s) {
    if (!legacy() && g_pool_class && normalize_class(cls) == g_pool_class) return pool_object_alloc(g_pool_class);
    return ns_alloc(cls, s);  // legacy paths, or a subclass (its instance size may differ)
}
ObjcObject* nspool_init(NSAutoreleasePoolObj* self, SEL) {
    if (self) self->token = autorelease_pool_push();
    return self;
}
ObjcObject* nspool_new(ObjcClass* cls, SEL s) {
    return nspool_init(static_cast<NSAutoreleasePoolObj*>(nspool_alloc(cls, s)), s);
}
void nspool_drain(NSAutoreleasePoolObj* self, SEL) {
    if (!self) return;
    void* token = self->token;
    self->token = nullptr;
    autorelease_pool_pop(token);
    if (!legacy() && is_valid_heap_objc_ptr(self) && pool_object_recycle(self)) return;
    release_object(self);
}
void nspool_add_object(NSAutoreleasePoolObj*, SEL, ObjcObject* obj) { autorelease_object(obj); }
// -class and objc_opt_class: a class (or metaclass) object answers itself, like +[NSObject class] and objc4's
// objc_opt_class ("cls->isMetaClass() ? obj : cls"); an instance answers its isa. Before the runtime audit of
// 2026-11-30 both returned the isa for class receivers too, so [SomeClass class] gave the metaclass. A raw guest class pointer answers the host
// class it was registered as, which is what the rewritten __objc_classrefs hold.
ObjcClass* class_of(ObjcObject* self) {
    if (!self || !is_valid_heap_objc_ptr(self) || !self->isa) return nullptr;
    const ObjcClass* isa = normalize_class(self->isa);
    if (isa && isa->is_metaclass) return guest_class(normalize_class(self));
    return self->isa;
}
ObjcClass* ns_class(ObjcObject* self, SEL) { return class_of(self); }
// -isKindOfClass: / objc_opt_isKindOfClass. The walk reads only the raw-class map and the superclass links, never a
// method table, so on the new paths (runtime audit O4) it takes no lock: normalize_class is lock-free and the links
// are read atomically (superclass_of). The legacy path took the exclusive g_objc_mtx, which every thread doing a type
// check contended for (and which never guarded the links anyway: register_macho_objc_metadata writes them without
// it). The depth limit matches the method lookups; a receiver that cannot be an object answers NO, as a message to it
// through objc_msgSend would.
bool ns_is_kind_of(ObjcObject* self, SEL, ObjcClass* cls) {
    if (!legacy()) {
        stat_add(kStKindOf);
        if (!self || !is_valid_heap_objc_ptr(self)) return false;
        const ObjcClass* target = normalize_class(cls);
        int depth = 0;
        for (const ObjcClass* c = dispatch_class_of(self); c != nullptr && depth < 64;
             c = normalize_class(superclass_of(c)), ++depth) {
            if (!is_host_class(c)) break;  // a chain link the runtime did not create: no match, nothing to read
            if (c == target) return true;
        }
        return false;
    }
    std::lock_guard lock(g_objc_mtx);
    ObjcClass* target = normalize_class(cls);
    for (ObjcClass* c = self ? dispatch_class_of(self) : nullptr; c; c = normalize_class(c->superclass)) {
        if (!is_host_class(c)) break;
        if (c == target) return true;
    }
    return false;
}
bool ns_responds_to(ObjcObject* self, SEL, SEL target) {
    if (!self || !target) return false;
    // From the method cache when the selector was sent or asked for before: a game asks its delegates every frame.
    const bool cached = !legacy() && is_valid_heap_objc_ptr(self);
    if (cached) {
        if (const ImpCache* cache = mlr_objc_imp_cache.load(std::memory_order_acquire)) {
            if (const uintptr_t imp = imp_cache_probe(cache, reinterpret_cast<uintptr_t>(self->isa), reinterpret_cast<uintptr_t>(target))) {
                return imp != reinterpret_cast<uintptr_t>(unimplemented_imp());
            }
        }
    }
    const uint64_t epoch = g_imp_epoch.load(std::memory_order_acquire);
    ObjcClass* const cls = dispatch_class_of(self);
    IMP found = nullptr;
    bool whole = true;  // the chain was walked to its end
    {
        std::lock_guard lock(g_objc_mtx);
        const bool own_storage = foreign_class_locked(cls);
        int depth = 0;
        for (ObjcClass* c = cls; c; c = normalize_class(c->superclass), ++depth) {
            if (!is_host_class(c) || depth >= 64) {
                whole = false;
                break;
            }
            if (auto it = c->methods.find(std::string_view(target)); it != c->methods.end()) {
                found = for_receiver_locked(c, target, it->second, own_storage);
                break;
            }
        }
    }
    // Asking does not send +initialize, so nothing is kept while one is due: the first message has to miss the cache.
    if (cached && cls && whole && !cls->is_metaclass && !initialize_pending(cls)) {
        imp_cache_insert(reinterpret_cast<uintptr_t>(self->isa), reinterpret_cast<uintptr_t>(target),
                         reinterpret_cast<uintptr_t>(found ? found : unimplemented_imp()), epoch);
    }
    return found != nullptr;
}
// -[NSObject methodSignatureForSelector:]: nil, which is Foundation's answer for a selector the receiver does not
// implement (callers probe optional API with it before building an NSInvocation). Host methods carry no type
// encodings, so an implemented selector has no NSMethodSignature either: that case is logged as a gap, once per
// class + selector, because the caller will then treat the method as missing.
void* ns_method_signature(ObjcObject* self, SEL, SEL target) {
    const bool responds = ns_responds_to(self, nullptr, target);
    // not self->isa->name: an isa the game wrote over must not fault here (0.4.53, No Man's Sky 4.70)
    const char* const name = class_name_of(self);
    const char* cls_name = name ? name : "<nil>";
    static std::mutex s_mtx;
    static std::unordered_set<std::string> s_logged;
    const std::string key = std::string(cls_name) + "::" + (target ? target : "<null>");
    std::lock_guard lock(s_mtx);
    if (s_logged.insert(key).second) {
        if (responds) {
            MLR_LOGW(kTag, "[%s methodSignatureForSelector:%s] -> nil: implemented, but NSMethodSignature is not "
                     "supported (the caller sees the method as missing)", cls_name, target ? target : "<null>");
        } else {
            MLR_LOGI(kTag, "[%s methodSignatureForSelector:%s] -> nil (not implemented)", cls_name,
                     target ? target : "<null>");
        }
    }
    return nullptr;
}

// Runtime C API
void* rt_objc_alloc(ObjcClass* cls) {
    ObjcClass* norm = normalize_class(cls);
    // objc4's objc_alloc sends +alloc when the class overrides it, as NSAutoreleasePool does here (nspool_alloc).
    if (norm && norm == g_pool_class && !legacy()) return pool_object_alloc(norm);
    if (sends_alloc(norm)) {
        static const SEL s_alloc = register_selector("alloc");
        return mlr_objc_msgSend(cls, s_alloc);
    }
    return alloc_object(norm, norm ? norm->instance_size : sizeof(ObjcObject));
}
void* rt_objc_alloc_init(ObjcClass* cls) {
    static const SEL s_init = register_selector("init");
    void* obj = rt_objc_alloc(cls);
    return mlr_objc_msgSend(obj, s_init);
}
void* rt_objc_retain(void* obj) {
    retain_object(static_cast<ObjcObject*>(obj));
    return obj;
}
// objc4's objc_release sends -release to a class with its own retain/release, as NSAutoreleasePool has: clang turns
// `[pool release]` into an objc_release call (Palworld, UE 5). Freeing the pool object without popping its pool left
// every object autoreleased in it waiting for an outer pop that never came: 0.1.62 log 162337, "autorelease ... 79770
// waiting", MlrMTLRenderCommandEncoder +27 live per frame, "NSAutoreleasePool objects 0.0/frame reused".
void rt_objc_release(void* obj) {
    auto* o = static_cast<ObjcObject*>(obj);
    if (g_pool_class && is_valid_heap_objc_ptr(o) && !counts_itself(o)) {
        const HostObjHeader* hdr = header_of(o);
        if (hdr->magic == kHostObjMagic && hdr->cls == g_pool_class) {
            nspool_drain(static_cast<NSAutoreleasePoolObj*>(o), nullptr);
            return;
        }
    }
    release_object(o);
}
// The return-value pair: on the legacy paths it is not elided (the callee's reference goes to the pool, the caller
// takes its own; same net result, a pool pop later). On the new paths (runtime audit O10) objc4's handshake: when the
// caller carries the `mov x29, x29` marker, the callee's reference is handed over and both halves are skipped (see
// autorelease_return_value for where that applies). For classes that are not pool-managed autorelease_object does
// nothing and the pair leaves one reference for ever, as before 0.1.96, on both paths.
// In an ARC program (set_arc_program) both are honoured for every class: the reference is one the compiler took.
void* rt_objc_autorelease(void* obj) {
    if (arc_program()) return autorelease_made(static_cast<ObjcObject*>(obj));
    return autorelease_from(static_cast<ObjcObject*>(obj), __builtin_return_address(0));
}
// The game reaches this through its __stubs (adrp / ldr / br x16), which keep x30: our return address is the one the
// game's method would have returned to, i.e. the caller's return point when the method tail-called us.
void* rt_objc_autoreleaseReturnValue(void* obj) {
    if (legacy()) return autorelease_object(static_cast<ObjcObject*>(obj));
    return autorelease_return_value(static_cast<ObjcObject*>(obj), __builtin_return_address(0));
}
void* rt_objc_retainAutoreleasedReturnValue(void* obj) {
    if (!legacy() && take_return_value(static_cast<ObjcObject*>(obj))) return obj;
    return rt_objc_retain(obj);
}
// Not imported by the 2.5 game binary (only objc_retainAutoreleasedReturnValue is); provided with objc4's semantics so
// that the handshake is complete. claim = retain-or-take (no marker needed in objc4 since macOS 13); unsafeClaim =
// the caller keeps nothing: a handed-over reference is released at once, otherwise the object stays in its pool.
void* rt_objc_claimAutoreleasedReturnValue(void* obj) { return rt_objc_retainAutoreleasedReturnValue(obj); }
void* rt_objc_unsafeClaimAutoreleasedReturnValue(void* obj) {
    if (!legacy() && take_return_value(static_cast<ObjcObject*>(obj))) release_object(static_cast<ObjcObject*>(obj));
    return obj;
}
void* rt_objc_retainAutorelease(void* obj) {
    if (legacy()) {
        rt_objc_retain(obj);
        return autorelease_from(static_cast<ObjcObject*>(obj), __builtin_return_address(0));
    }
    if (arc_program()) {
        rt_objc_retain(obj);
        return autorelease_made(static_cast<ObjcObject*>(obj));
    }
    return retain_autorelease(static_cast<ObjcObject*>(obj), __builtin_return_address(0));
}
// objc4's objc_retainAutoreleaseReturnValue: retain, then the return-value half of the handshake.
void* rt_objc_retainAutoreleaseReturnValue(void* obj) {
    rt_objc_retain(obj);
    return rt_objc_autoreleaseReturnValue(obj);
}
// --- Introspection (first user: Unreal Engine 4.27, Lies of P; carried over from that game's port) -------------------
// ue4::imp_cache<id<MTL...>>::Register caches the IMP of every Metal method once per class through
// class_getMethodImplementation and calls it directly afterwards; an unimplemented selector gets the logging IMP that
// objc_msgSend would have used (objc4 returns _objc_msgForward there).
IMP class_method_implementation(ObjcClass* cls, SEL sel) {
    ObjcClass* c = cls ? normalize_class(cls) : nullptr;
    if (!c || !sel) return unimplemented_imp();
    std::lock_guard lock(g_objc_mtx);
    const bool own_storage = perhaps_foreign_locked(c);
    for (int depth = 0; c != nullptr && depth < 64; c = normalize_class(c->superclass), ++depth) {
        if (!is_host_class(c)) {
            log_foreign_class(cls, nullptr, c, depth == 0 ? "the class" : "a superclass link", sel, depth);
            return unimplemented_imp();
        }
        if (auto it = c->methods.find(std::string_view(sel)); it != c->methods.end()) {
            return for_receiver_locked(c, sel, it->second, own_storage);
        }
    }
    return unimplemented_imp();
}
IMP rt_class_getMethodImplementation(ObjcClass* cls, SEL sel) { return x86::program_fn(class_method_implementation(cls, sel)); }
// --- Classes made at run time (first user: Unity's Mono, Songs of Conquest 0.1.95: mono_threads_init_dead_letter
// makes "MonoDeadLetter", a subclass of NSObject with its own -dealloc that calls [super dealloc] through
// objc_msgSendSuper). The class is usable as soon as objc_allocateClassPair returns; objc_registerClassPair only
// confirms it. extraBytes widen the instances as in objc4.
ObjcClass* rt_objc_allocateClassPair(ObjcClass* superclass, const char* name, size_t extra_bytes) {
    if (!name) return nullptr;
    if (lookup_class(name)) {
        MLR_LOGW(kTag, "objc_allocateClassPair(\"%s\"): a class of that name exists -> nil (as objc4)", name);
        return nullptr;
    }
    ObjcClass* super = superclass ? normalize_class(superclass) : nullptr;
    const size_t size = (super ? super->instance_size : sizeof(ObjcObject)) + extra_bytes;
    ObjcClass* cls = register_class(name, super, size);
    if (cls) cls->dynamic_unregistered = cls->made_by_program = true;
    if (cls && super) cls->host_alloc = super->host_alloc;
    if (cls && super && super->raw) {  // below a class of a Swift program: Swift reads the superclass link itself
        __atomic_store_n(&cls->superclass, guest_class(super), __ATOMIC_RELEASE);
        cls->own_count = super->own_count;
        cls->custom_alloc = super->custom_alloc;
        cls->custom_alloc_with_zone = super->custom_alloc_with_zone;
        cls->lifecycle_in_chain = super->lifecycle_in_chain;
        cls->cxx_construct_in_chain = super->cxx_construct_in_chain;
    }
    MLR_LOGI(kTag, "objc_allocateClassPair(%s, \"%s\", extra %zu) -> %p (instance size %zu), caller=%p",
             super && super->name ? super->name : "nil", name, extra_bytes, static_cast<void*>(cls), size,
             __builtin_return_address(0));
    return cls;
}
void rt_objc_registerClassPair(ObjcClass* cls) {
    ObjcClass* c = cls && is_host_class(cls) ? normalize_class(cls) : nullptr;
    if (c) {
        std::lock_guard lock(g_objc_mtx);
        c->dynamic_unregistered = false;
    }
    MLR_LOGI(kTag, "objc_registerClassPair(%s)", c && c->name ? c->name : "nil");
}
// class_addMethod: NO when the class itself already implements the selector (a superclass's method is overridden).
bool rt_class_addMethod(ObjcClass* cls, SEL sel, IMP imp, const char* types) {
    ObjcClass* c = cls ? normalize_class(cls) : nullptr;
    if (!c || !sel || !imp) return false;
    imp = x86::callable_method(imp, types);
    {
        std::lock_guard lock(g_objc_mtx);
        if (c->methods.find(std::string_view(sel)) != c->methods.end()) return false;
        c->methods.emplace(sel, imp);
    }
    imp_cache_invalidate();
    MLR_LOGI(kTag, "class_addMethod(%s%s, %s, %p, \"%s\")", c->is_metaclass ? "meta " : "", c->name ? c->name : "?", sel,
             imp, types ? types : "");
    return true;
}
size_t rt_class_getInstanceSize(ObjcClass* cls) {
    const ObjcClass* c = cls ? normalize_class(cls) : nullptr;
    if (c && c->game_memory) return game_obj_body(c) + sizeof(GameObjTrailer);  // the runtime's record goes behind it
    return c ? c->instance_size : 0;
}
// objc_constructInstance / objc_destructInstance: the caller owns the memory (UE4 placement-constructs ObjC objects in
// its own allocations); the runtime only sets the isa. Associated objects of such an instance are not cleared.
void* rt_objc_constructInstance(ObjcClass* cls, void* bytes) {
    if (!cls || !bytes) return nullptr;
    if (ObjcClass* const norm = normalize_class(cls); norm && norm->game_memory) {
        auto* const obj = static_cast<ObjcObject*>(bytes);
        auto* const t = reinterpret_cast<GameObjTrailer*>(static_cast<uint8_t*>(bytes) + game_obj_body(norm));
        obj->isa = norm;
        t->refcount.store(1, std::memory_order_relaxed);
        t->flags.store(0, std::memory_order_relaxed);
        t->magic = kGameObjMagic ^ reinterpret_cast<uintptr_t>(obj);
        count_object_created(norm);
        g_game_mem_made.fetch_add(1, std::memory_order_relaxed);
        if (norm->cxx_construct_in_chain) run_cxx_constructors(obj, norm);
        return obj;
    }
    static_cast<ObjcObject*>(bytes)->isa = guest_class(normalize_class(cls));
    remember_guest_isa(bytes, cls);  // the game owns this memory: no header, so keep the class it was given
    return bytes;
}
void* rt_objc_destructInstance(void* p) {
    auto* const obj = static_cast<ObjcObject*>(p);
    if (!is_valid_heap_objc_ptr(obj)) return p;
    if (GameObjTrailer* const t = game_obj(obj)) {
        run_cxx_destructors(obj, static_cast<ObjcClass*>(obj->isa));
        if (t->flags.load(std::memory_order_acquire) & kHdrAssoc) drop_associations(obj);
        t->magic = 0;  // the caller gives the memory away next: a late release of this address does nothing
    } else if (counts_itself(obj)) {  // Swift, before it frees an object that ObjC code watched or hung values on
        clear_weak_of(obj);
        run_cxx_destructors(obj, normalize_class(obj->isa));
        drop_associations(obj);
    }
    return p;
}
ObjcClass* rt_object_getClass(void* obj) {
    if (!obj || !is_valid_heap_objc_ptr(obj)) return nullptr;
    if (raw_identity()) normalize_class(obj);  // a class asked before its first message: its metaclass is known from here on
    return static_cast<ObjcObject*>(obj)->isa;
}
ObjcClass* rt_object_setClass(void* obj, ObjcClass* cls) {
    if (!obj || !is_valid_heap_objc_ptr(obj)) return nullptr;
    ObjcClass* old = static_cast<ObjcObject*>(obj)->isa;
    // Unreal sets the class objc_constructInstance has just set, for every object it makes: no reason to drop the cache.
    if (normalize_class(old) == normalize_class(cls) && game_obj(static_cast<ObjcObject*>(obj))) return old;
    static_cast<ObjcObject*>(obj)->isa = guest_class(normalize_class(cls));
    remember_guest_isa(obj, cls);
    imp_cache_invalidate();  // the cache is keyed by isa: an isa swap to a class with other methods must not hit
    return old;
}
// Atomic copy of a C++ ivar (non-trivial property type): objc4 serialises on a striped spinlock keyed by address.
void rt_objc_copyCppObjectAtomic(void* dest, const void* src, void (*copy_helper)(void*, const void*)) {
    static std::mutex s_mtx;
    std::lock_guard lock(s_mtx);
    if (copy_helper) x86::callable(copy_helper)(dest, src);
}
void* rt_objc_autoreleasePoolPush() { return autorelease_pool_push(); }
void rt_objc_autoreleasePoolPop(void* token) { autorelease_pool_pop(token); }
void rt_objc_storeStrong(void** location, void* obj) {
    void* prev = *location;
    if (obj != prev) {
        rt_objc_retain(obj);
        *location = obj;
        rt_objc_release(prev);
    }
}
ObjcClass* rt_objc_opt_class(void* obj) { return class_of(static_cast<ObjcObject*>(obj)); }
bool rt_objc_opt_isKindOfClass(void* obj, ObjcClass* cls) {
    return ns_is_kind_of(static_cast<ObjcObject*>(obj), nullptr, cls);
}
bool rt_objc_opt_respondsToSelector(void* obj, SEL sel) {
    return ns_responds_to(static_cast<ObjcObject*>(obj), nullptr, sel);
}
void* copy_for_property(void* value);  // below
void* rt_objc_getAssociatedObject(void* obj, const void* key) {
    std::lock_guard lock(g_objc_mtx);
    auto oit = g_assoc_objects.find(obj);
    if (oit == g_assoc_objects.end()) return nullptr;
    auto kit = oit->second.find(key);
    return (kit != oit->second.end()) ? kit->second.value : nullptr;
}
// policy: 0 assign, 1 / 01401 retain, 3 / 01403 copy (objc/runtime.h). The kept references go with the object
// (drop_associations, release_object). Until 0.3.8 nothing was kept or cleaned: the value could be freed while the object
// still pointed at it, and a new object at a freed one's address inherited its associations.
void rt_objc_setAssociatedObject(void* obj, const void* key, void* value, uintptr_t policy) {
    if (!obj) return;
    const bool owned = value && (policy & 1) != 0;
    if (owned) value = (policy & 2) ? copy_for_property(value) : rt_objc_retain(value);
    auto* const target = static_cast<ObjcObject*>(obj);
    const bool own_count = is_valid_heap_objc_ptr(target) && counts_itself(target);
    // A Swift object then ends through objc_destructInstance, which lets the values go (objc4 tells it the same way).
    if (own_count && value && ns_responds_to(target, nullptr, "_noteAssociatedObjects")) tell<void>(target, "_noteAssociatedObjects");
    Association old{};
    {
        std::lock_guard lock(g_objc_mtx);
        if (value) {
            Association& slot = g_assoc_objects[obj][key];
            old = slot;
            slot = {value, owned};
            auto* o = static_cast<ObjcObject*>(obj);
            if (is_valid_heap_objc_ptr(o) && !own_count) {
                if (GameObjTrailer* const t = game_obj(o)) {
                    t->flags.fetch_or(kHdrAssoc, std::memory_order_release);
                } else if (header_of(o)->magic == kHostObjMagic) {
                    header_of(o)->flags.fetch_or(kHdrAssoc, std::memory_order_release);
                }
            }
        } else if (auto it = g_assoc_objects.find(obj); it != g_assoc_objects.end()) {
            if (auto k = it->second.find(key); k != it->second.end()) {
                old = k->second;
                it->second.erase(k);
            }
            if (it->second.empty()) g_assoc_objects.erase(it);
        }
    }
    if (old.owned) rt_objc_release(old.value);
}
void rt_objc_copyStruct(void* dest, const void* src, ptrdiff_t size, bool /*atomic*/, bool /*hasStrong*/) {
    if (dest && src && size > 0) std::memcpy(dest, src, static_cast<size_t>(size));
}
// Compiler-synthesized accessors of `atomic` / non-trivial ObjC properties (objc4 objc-accessors.mm).
// Before 0.1.20 getProperty returned nil and the setters did nothing: every such property of the game's
// own classes read as nil (e.g. -[GameApplicationDelegate connectedControllers], so the controller was
// never assigned to a player). Atomic slots are guarded by address-striped locks like objc4's PropertyLocks.
std::mutex& property_lock(const void* slot) {
    static std::mutex s_locks[64];
    return s_locks[(reinterpret_cast<uintptr_t>(slot) >> 4) & 63];
}
void* rt_objc_getProperty(void* self, SEL /*cmd*/, ptrdiff_t offset, bool atomic) {
    if (!self) return nullptr;
    void** slot = reinterpret_cast<void**>(static_cast<uint8_t*>(self) + offset);
    if (!atomic) return *slot;
    std::lock_guard lock(property_lock(slot));
    return *slot;  // +0 (no autorelease pools here; objc4 returns retain+autorelease, net +0)
}
// new_value comes with the reference the slot keeps.
void set_property_owned(void* self, ptrdiff_t offset, void* new_value, bool atomic) {
    if (!self) {
        rt_objc_release(new_value);
        return;
    }
    void** slot = reinterpret_cast<void**>(static_cast<uint8_t*>(self) + offset);
    void* old = nullptr;
    if (atomic) {
        std::lock_guard lock(property_lock(slot));
        old = *slot;
        *slot = new_value;
    } else {
        old = *slot;
        *slot = new_value;
    }
    rt_objc_release(old);
}
void set_property_impl(void* self, ptrdiff_t offset, void* new_value, bool atomic) {
    set_property_owned(self, offset, rt_objc_retain(new_value), atomic);
}
void rt_objc_setProperty_atomic(void* self, SEL /*cmd*/, void* new_value, ptrdiff_t offset) {
    set_property_impl(self, offset, new_value, true);
}
void rt_objc_setProperty_nonatomic(void* self, SEL /*cmd*/, void* new_value, ptrdiff_t offset) {
    set_property_impl(self, offset, new_value, false);
}
// `copy` properties: the slot takes the result of -copyWithZone: (+1). Until 0.3.8 the object itself was kept: a block on
// the caller's stack was read after its function had returned, and a mutable string changed under the property.
void* copy_for_property(void* value) {
    auto* obj = static_cast<ObjcObject*>(value);
    if (!is_valid_heap_objc_ptr(obj)) return value;
    if (obj->isa == reinterpret_cast<void*>(darwin_NSConcreteStackBlock) ||
        obj->isa == reinterpret_cast<void*>(darwin_NSConcreteMallocBlock)) return darwin_Block_copy(obj);
    static const SEL s_copy = register_selector("copyWithZone:");
    if (!ns_responds_to(obj, nullptr, s_copy)) {
        static std::atomic<uint32_t> s_logs{0};
        if (s_logs.fetch_add(1, std::memory_order_relaxed) < 8) {
            const ObjcClass* c = normalize_class(class_of(obj));
            MLR_LOGW(kTag, "A `copy` property is given a %s, which has no -copyWithZone:: the object itself is kept "
                     "(first 8 logged)", c && c->name ? c->name : "?");
        }
        return rt_objc_retain(obj);
    }
    return reinterpret_cast<void* (*)(void*, SEL, void*)>(&mlr_objc_msgSend)(obj, s_copy, nullptr);
}
void rt_objc_setProperty_atomic_copy(void* self, SEL /*cmd*/, void* new_value, ptrdiff_t offset) {
    set_property_owned(self, offset, copy_for_property(new_value), true);
}
void rt_objc_setProperty_nonatomic_copy(void* self, SEL /*cmd*/, void* new_value, ptrdiff_t offset) {
    set_property_owned(self, offset, copy_for_property(new_value), false);
}
// The one function all of them were before 10.8; programs for older systems still call it. should_copy: 1 -copy, 2 -mutableCopy.
void rt_objc_setProperty(void* self, SEL /*cmd*/, ptrdiff_t offset, void* new_value, bool atomic, signed char should_copy) {
    if (should_copy == 2 && new_value) {
        static const SEL s_mutable = register_selector("mutableCopy");
        set_property_owned(self, offset, reinterpret_cast<void* (*)(void*, SEL)>(&mlr_objc_msgSend)(new_value, s_mutable), atomic);
    } else if (should_copy) {
        set_property_owned(self, offset, copy_for_property(new_value), atomic);
    } else {
        set_property_impl(self, offset, new_value, atomic);
    }
}
void* rt_objc_getProtocol(const char* name) {
    if (!name) return nullptr;
    std::shared_lock lock(g_protocol_mtx);
    const auto it = g_protocols.find(name);
    return it != g_protocols.end() ? it->second : nullptr;
}
// Called by fast enumeration when the collection's mutation counter changed under it. Foundation raises
// NSGenericException ("Collection was mutated while being enumerated"); nothing here can catch that, so this logs the
// collection and the guest call site, then aborts.
void rt_objc_enumerationMutation(void* obj) {
    const bool valid = is_valid_heap_objc_ptr(obj) && static_cast<ObjcObject*>(obj)->isa;
    const ObjcClass* cls = valid ? normalize_class(static_cast<ObjcObject*>(obj)->isa) : nullptr;
    void* caller = __builtin_return_address(0);
    const ThreadLabel thread;
    MLR_LOGE(kTag, "objc_enumerationMutation: collection %p (%s) was mutated while being enumerated; called from %p "
             "(game vm 0x%llx), thread %s. Aborting (Foundation raises NSGenericException here).", obj,
             (cls && cls->name) ? cls->name : "?", caller, static_cast<unsigned long long>(game_vm_of(caller)),
             thread.text);
    std::abort();
}
// objc4 forwards both to libc++abi: with ___objc_personality_v0 = __gxx_personality_v0 (register_objc_runtime) the
// exception that reaches an @catch / @finally landing pad is a C++ exception and must be begun and ended as one.
void* rt_objc_begin_catch(void* exc) { return __cxa_begin_catch(exc); }
void rt_objc_end_catch() { __cxa_end_catch(); }

}  // namespace

void release_as_objc_release(ObjcObject* obj) { rt_objc_release(obj); }

void load_raw_method_list(ObjcClass* target, uint64_t base_methods_addr) {
    if (!target || !base_methods_addr) return;
    const auto* mlist = reinterpret_cast<const RawObjcMethodList*>(base_methods_addr);
    bool is_small = (mlist->entsize_and_flags & 0x80000000u) != 0;
    uint32_t entsize = mlist->entsize_and_flags & 0xFFFFu;
    const uint8_t* ptr = reinterpret_cast<const uint8_t*>(mlist) + sizeof(RawObjcMethodList);
    if (!is_small && entsize >= sizeof(RawObjcMethod)) {
        for (uint32_t m = 0; m < mlist->count; ++m) {
            const auto* meth = reinterpret_cast<const RawObjcMethod*>(ptr + m * entsize);
            if (meth->name && meth->imp) {
                register_method(target, reinterpret_cast<const char*>(meth->name),
                                x86::callable_method(reinterpret_cast<void*>(meth->imp),
                                                     reinterpret_cast<const char*>(meth->types)));
            }
        }
    } else if (is_small && entsize == 12) {
        for (uint32_t m = 0; m < mlist->count; ++m) {
            const int32_t* offs = reinterpret_cast<const int32_t*>(ptr + m * 12);
            const int8_t* base = reinterpret_cast<const int8_t*>(offs);
            const char* const* mname_ptr = reinterpret_cast<const char* const*>(base + offs[0]);
            const void* imp = reinterpret_cast<const void*>(base + 8 + offs[2]);
            if (mname_ptr && *mname_ptr && imp) {
                register_method(target, *mname_ptr,
                                x86::callable_method(const_cast<void*>(imp),
                                                     reinterpret_cast<const char*>(base + 4 + offs[1])));
            }
        }
    }
}

namespace {
struct PendingLoad {
    ObjcClass* cls;
    IMP imp;
    const char* category;  // nullptr: the class's own
};
std::vector<PendingLoad> g_pending_loads;  // the loading thread only
// The implementation `name` has in this very method list (nullptr: not there).
IMP find_raw_method(uint64_t list_addr, std::string_view name) {
    if (!list_addr) return nullptr;
    const auto* mlist = reinterpret_cast<const RawObjcMethodList*>(list_addr);
    const bool is_small = (mlist->entsize_and_flags & 0x80000000u) != 0;
    const uint32_t entsize = mlist->entsize_and_flags & 0xFFFFu;
    const auto* ptr = reinterpret_cast<const uint8_t*>(mlist) + sizeof(RawObjcMethodList);
    for (uint32_t m = 0; m < mlist->count; ++m) {
        if (!is_small && entsize >= sizeof(RawObjcMethod)) {
            const auto* meth = reinterpret_cast<const RawObjcMethod*>(ptr + m * entsize);
            if (meth->name && name == reinterpret_cast<const char*>(meth->name))
                return x86::callable_method(reinterpret_cast<void*>(meth->imp), "v@:");
        } else if (is_small && entsize == 12) {
            const auto* offs = reinterpret_cast<const int32_t*>(ptr + m * 12);
            const auto* base = reinterpret_cast<const int8_t*>(offs);
            const char* const* sel = reinterpret_cast<const char* const*>(base + offs[0]);
            if (*sel && name == *sel) return x86::callable_method(const_cast<int8_t*>(base + 8 + offs[2]), "v@:");
        }
    }
    return nullptr;
}

}  // namespace

void run_pending_loads() {
    std::vector<PendingLoad> loads;
    loads.swap(g_pending_loads);
    for (const PendingLoad& l : loads) {
        MLR_LOGI(kTag, "+[%s%s%s load]", l.cls->name ? l.cls->name : "?", l.category ? " / " : "",
                 l.category ? l.category : "");
        AutoreleasePoolScope pool;
        reinterpret_cast<void (*)(ObjcClass*, SEL)>(l.imp)(guest_class(l.cls), register_selector("load"));
    }
}

namespace {
void (*g_constant_array_hook)(void*, size_t) = nullptr;
void (*g_constant_dictionary_hook)(void*, size_t) = nullptr;
}  // namespace
void set_constant_array_hook(void (*fn)(void* first, size_t count)) { g_constant_array_hook = fn; }
void set_constant_dictionary_hook(void (*fn)(void* first, size_t count)) { g_constant_dictionary_hook = fn; }

namespace {
struct PendingClass {
    RawObjcClass* raw;
    const RawObjcClassRo* ro;
    ObjcClass* host;
};

// The raw -> host mapping of a class and its metaclass. Both views of the map change together (normalize_class reads the
// lock-free one on the new paths, g_raw_class_map on the legacy paths).
void map_raw_class(RawObjcClass* rc, ObjcClass* host) {
    std::unique_lock lock(g_raw_mtx);
    g_raw_class_map[rc] = host;
    raw_map_set_locked(rc, host);
    if (rc->isa && host->isa) {
        g_raw_class_map[reinterpret_cast<const void*>(rc->isa)] = host->isa;
        raw_map_set_locked(reinterpret_cast<const void*>(rc->isa), host->isa);
    }
    if (raw_identity()) {
        host->raw = rc;
        if (host->isa) host->isa->raw = reinterpret_cast<void*>(rc->isa);
    }
}

// Its superclass (known by now), its methods and its class's methods.
void link_guest_class(const PendingClass& pc) {
    ObjcClass* super_cls = g_ns_object_class;
    if (pc.raw->superclass) {
        super_cls = normalize_class(reinterpret_cast<void*>(pc.raw->superclass));
    } else if (raw_identity()) {
        super_cls = nullptr;  // a root of its own, as Swift's SwiftObject: nothing of NSObject's is in it
    }
    // Atomic stores: isKindOfClass reads the links without a lock on the new paths (superclass_of).
    __atomic_store_n(&pc.host->superclass, super_cls, __ATOMIC_RELEASE);
    if (pc.host->isa && super_cls && super_cls->isa) {
        __atomic_store_n(&pc.host->isa->superclass, super_cls->isa, __ATOMIC_RELEASE);
    } else if (pc.host->isa && !super_cls) {
        __atomic_store_n(&pc.host->isa->superclass, pc.host, __ATOMIC_RELEASE);  // a root metaclass's superclass, objc4
    }
    load_raw_method_list(pc.host, pc.ro->base_methods);
    note_class_protocols(pc.host, pc.ro->base_protocols);
    if (pc.raw->isa && pc.host->isa) {
        const auto* meta_rc = reinterpret_cast<const RawObjcClass*>(pc.raw->isa);
        const auto* meta_ro = reinterpret_cast<const RawObjcClassRo*>(meta_rc->data & ~0x7ULL);
        if (meta_ro) {
            load_raw_method_list(pc.host->isa, meta_ro->base_methods);
        }
    }
    {
        std::lock_guard lock(g_objc_mtx);
        auto own = [&](const char* sel) -> IMP {
            auto it = pc.host->methods.find(std::string_view(sel));
            return it != pc.host->methods.end() ? it->second : nullptr;
        };
        pc.host->own_cxx_construct = own(".cxx_construct");
        pc.host->own_cxx_destruct = own(".cxx_destruct");
        pc.host->own_dealloc = own("dealloc");
        pc.host->from_game = true;
        if (pc.host->isa) {
            pc.host->isa->from_game = true;
            if (auto it = pc.host->isa->methods.find(std::string_view("initialize"));
                it != pc.host->isa->methods.end() && it->second) {
                pc.host->own_initialize = it->second;
                pc.host->needs_initialize.store(true, std::memory_order_release);
                g_any_initialize.store(true, std::memory_order_release);
            }
        }
    }
    MLR_LOGI(kTag, "Registered guest ObjC class: %s (inst=%u)", pc.host->name, pc.ro->instance_size);
}

struct TraitCounts {
    size_t with_lifecycle = 0, with_custom_alloc = 0, with_ctor = 0, in_game_memory = 0;
};
// Whether an instance needs the object life cycle (constructors at +alloc, -dealloc and destructors at the last
// release): any class from it up to the root has one of them. Superclasses of other images are linked already.
void note_class_traits(const PendingClass& pc, TraitCounts& n) {
    bool any = false, ctor = false, host_alloc = false;
    for (const ObjcClass* c = pc.host; c; c = c->superclass) {
        if (c->host_alloc) host_alloc = true;
        if (c->own_cxx_construct || c->own_cxx_destruct || c->own_dealloc) any = true;
        if (c->own_cxx_construct) ctor = true;
    }
    pc.host->lifecycle_in_chain = any;
    pc.host->cxx_construct_in_chain = ctor;
    pc.host->host_alloc = host_alloc;
    n.with_lifecycle += any ? 1 : 0;
    n.with_ctor += ctor ? 1 : 0;
    // Class methods of the game's classes in the chain (a +alloc of the runtime's classes: host_alloc, above).
    bool alloc = false, awz = false, game_root = false, dealloc_root = false;
    {
        std::lock_guard lock(g_objc_mtx);
        for (const ObjcClass* c = pc.host; c && c != g_ns_object_class; c = c->superclass) {
            if (!c->isa || !c->from_game) continue;
            alloc = alloc || c->isa->methods.count("alloc") != 0;
            awz = awz || c->isa->methods.count("allocWithZone:") != 0;
            for (const std::string& r : g_game_mem_roots) game_root = game_root || (c->name && r == c->name);
            for (const std::string& r : g_dealloc_roots) dealloc_root = dealloc_root || (c->name && r == c->name);
        }
    }
    if (pc.host->raw) {
        std::lock_guard lock(g_objc_mtx);
        bool own = false;
        for (const ObjcClass* c = pc.host; c && c->from_game && !own; c = c->superclass) {
            own = c->methods.count("retain") != 0 || c->methods.count("release") != 0;
        }
        pc.host->own_count = own;
    }
    pc.host->custom_alloc = alloc;
    pc.host->custom_alloc_with_zone = awz;
    n.with_custom_alloc += (alloc || awz) ? 1 : 0;
    if (game_root && (alloc || awz)) {
        mark_game_memory_class(pc.host);
        n.in_game_memory += pc.host->game_memory ? 1 : 0;
    }
    if (dealloc_root && mark_dealloc_class(pc.host)) {
        MLR_LOGI(kTag, "ObjC: the last release of a %s sends its -dealloc", pc.host->name ? pc.host->name : "?");
    }
}
}  // namespace

namespace {
using LoadImageFunc = void (*)(const void* mach_header);
std::mutex g_load_image_mtx;
std::vector<const void*> g_registered_images;
std::vector<LoadImageFunc> g_load_image_funcs;
// Where the images lie, for readers without a lock.
struct ImageSpan {
    uintptr_t start, end;
};
constexpr uint32_t kMaxImageSpans = 1024;
ImageSpan g_image_spans[kMaxImageSpans];
std::atomic<uint32_t> g_image_span_count{0};
bool in_an_image(uintptr_t p) {
    const uint32_t n = g_image_span_count.load(std::memory_order_acquire);
    for (uint32_t i = 0; i < n; ++i) {
        if (p >= g_image_spans[i].start && p < g_image_spans[i].end) return true;
    }
    return false;
}
}  // namespace

void register_macho_objc_metadata(const loader::LoadedImage& img) {
    if (img.parsed.header.filetype == macho::kMhExecute) {
        g_main_slide.store(img.slide, std::memory_order_relaxed);
        g_main_span_end.store(img.span_start + img.span_size, std::memory_order_relaxed);
        g_main_span_start.store(img.span_start, std::memory_order_relaxed);
    }

    for (const char* seg_name : {"__DATA", "__DATA_CONST"}) {
        if (const auto* sec = img.parsed.find_section(seg_name, "__objc_arrayobj"); sec && g_constant_array_hook) {
            g_constant_array_hook(reinterpret_cast<void*>(img.vm_to_host(sec->addr)), sec->size / 24);
        }
        if (const auto* sec = img.parsed.find_section(seg_name, "__objc_dictobj"); sec && g_constant_dictionary_hook) {
            g_constant_dictionary_hook(reinterpret_cast<void*>(img.vm_to_host(sec->addr)), sec->size / 40);
        }
    }

    // Intern all __objc_selrefs pointers so selector comparisons work
    for (const char* seg_name : {"__DATA", "__DATA_CONST"}) {
        if (const auto* sec = img.parsed.find_section(seg_name, "__objc_selrefs")) {
            auto** refs = reinterpret_cast<const char**>(img.vm_to_host(sec->addr));
            size_t cnt = sec->size / sizeof(char*);
            for (size_t i = 0; i < cnt; ++i) {
                if (refs[i]) refs[i] = register_selector(refs[i]);
            }
        }
    }

    // Pass 1: register all guest classes from __objc_classlist and record raw -> host ObjcClass* mapping
    std::vector<PendingClass> pending;

    for (const char* seg_name : {"__DATA_CONST", "__DATA"}) {
        if (const auto* sec = img.parsed.find_section(seg_name, "__objc_classlist")) {
            auto** raw_classes = reinterpret_cast<RawObjcClass**>(img.vm_to_host(sec->addr));
            size_t cnt = sec->size / sizeof(RawObjcClass*);
            for (size_t i = 0; i < cnt; ++i) {
                RawObjcClass* rc = raw_classes[i];
                if (!rc) continue;
                auto* ro = reinterpret_cast<const RawObjcClassRo*>(rc->data & ~0x7ULL);
                if (!ro || !ro->name) continue;
                const char* cname = reinterpret_cast<const char*>(ro->name);
                const size_t inst_size = std::max<size_t>(ro->instance_size, sizeof(ObjcObject));
                ObjcClass* existing = lookup_class(cname);
                ObjcClass* registered = nullptr;
                if (existing && (existing->from_game || raw_identity())) {
                    // Another guest image already defined a class with this name (e.g. HttpClient.framework and
                    // PlayFabMultiplayerFramework_macOS both embed private SessionDelegate / RequestBodyStream classes
                    // with incompatible HC_CALL struct layouts). Isolate this image's RawObjcClass* onto its own
                    // ObjcClass* so neither image clobbers the other's methods or instance_size; __objc_classrefs in
                    // each image then bind to its own class via g_raw_class_map.
                    registered = make_isolated_class(cname, g_ns_object_class, inst_size);
                    MLR_LOGW(kTag, "Duplicate guest ObjC class '%s' (inst=%u, existing inst=%zu): isolated per image",
                             cname, ro->instance_size, existing->instance_size);
                } else {
                    registered = register_class(cname, g_ns_object_class, inst_size);
                    // The runtime has a class of that name: the game's variables need their room in it all the same.
                    registered->instance_size = std::max(registered->instance_size, inst_size);
                }
                map_raw_class(rc, registered);
                pending.push_back({rc, ro, registered});
            }
        }
    }

    // Pass 1b: instances of a class whose superclass is larger than the compiler took it for (objc_ivars.hpp). The superclass
    // first, for it may grow as well; one of another image has its size already.
    {
        std::unordered_map<const void*, size_t> of_image;
        for (size_t i = 0; i < pending.size(); ++i) of_image.emplace(pending[i].raw, i);
        std::vector<bool> laid_out(pending.size());
        uint32_t moved = 0;
        auto lay_out = [&](auto&& self, size_t i) -> void {
            if (laid_out[i]) return;
            laid_out[i] = true;
            const PendingClass& pc = pending[i];
            const auto* raw_super = reinterpret_cast<void*>(pc.raw->superclass);
            if (!raw_super) return;
            if (const auto s = of_image.find(raw_super); s != of_image.end()) self(self, s->second);
            const ObjcClass* super = normalize_class(const_cast<void*>(raw_super));
            if (!super || super == pc.host) return;
            const uint32_t by = move_ivars(pc.ro->instance_start, super->instance_size,
                                           reinterpret_cast<const RawObjcIvarList*>(pc.ro->ivars));
            if (by == 0) return;
            pc.host->instance_size = std::max<size_t>(pc.host->instance_size, size_t{pc.ro->instance_size} + by);
            if (++moved <= 32) {
                MLR_LOGI(kTag, "Guest class %s lies behind %s, which has %zu bytes where the compiler expected %u: its variables "
                         "move by %u bytes, an instance has %zu", pc.host->name, super->name ? super->name : "?",
                         super->instance_size, pc.ro->instance_start, by, pc.host->instance_size);
            }
        };
        for (size_t i = 0; i < pending.size(); ++i) lay_out(lay_out, i);
    }

    // Pass 2: link superclasses (including guest-to-guest) & load instance + class methods
    for (const auto& pc : pending) link_guest_class(pc);
    TraitCounts traits;
    for (const auto& pc : pending) note_class_traits(pc, traits);
    MLR_LOGI(kTag, "Guest classes with .cxx_construct / .cxx_destruct / -dealloc in their chain: %zu of %zu (constructors "
             "run at +alloc: %zu), with their own +alloc / +allocWithZone: %zu, of them in the game's own memory, with "
             "their -dealloc: %zu (object life cycle of the others %s%s)", traits.with_lifecycle, pending.size(),
             traits.with_ctor, traits.with_custom_alloc, traits.in_game_memory, object_lifecycle() ? "on" : "off",
             arc_program() ? "; an ARC program: its autoreleases count for every class" : "");
    // Pass 2b: categories (__objc_catlist), after every class of the image is known. Lies of P (UE4) adds methods to
    // host classes this way (NSThread +gameThread / -isGameThread, NSWindow, NSApplication, NSString helpers), and to
    // its own classes. category_t: name, cls, instanceMethods, classMethods, protocols, instanceProperties. cls is a
    // bind to _OBJC_CLASS_$_X (a host class, or the placeholder made for a class nobody provides) or a rebase to a raw
    // guest class. Category methods replace methods of the same name, as objc4 attaches them in front.
    struct RawObjcCategory {
        uint64_t name;
        uint64_t cls;
        uint64_t instance_methods;
        uint64_t class_methods;
        uint64_t protocols;
        uint64_t instance_properties;
    };
    size_t categories = 0, categories_without_class = 0;
    for (const char* seg_name : {"__DATA_CONST", "__DATA"}) {
        if (const auto* sec = img.parsed.find_section(seg_name, "__objc_catlist")) {
            auto** cats = reinterpret_cast<RawObjcCategory**>(img.vm_to_host(sec->addr));
            const size_t cnt = sec->size / sizeof(RawObjcCategory*);
            for (size_t i = 0; i < cnt; ++i) {
                const RawObjcCategory* cat = cats[i];
                if (!cat) continue;
                const char* cat_name = cat->name ? reinterpret_cast<const char*>(cat->name) : "?";
                ObjcClass* target = cat->cls ? normalize_class(reinterpret_cast<void*>(cat->cls)) : nullptr;
                // normalize_class hands back what it does not know: a Swift class that was never registered is not one of
                // ours to add methods to (Crimson Desert ended here, issues 87 and 95).
                if (!target || !is_host_class(target)) {
                    ++categories_without_class;
                    MLR_LOGW(kTag, "ObjC category (%s) on a class that is not loaded (cls %p): its methods are not "
                             "attached", cat_name, reinterpret_cast<void*>(cat->cls));
                    continue;
                }
                load_raw_method_list(target, cat->instance_methods);
                if (target->isa) load_raw_method_list(target->isa, cat->class_methods);
                note_class_protocols(target, cat->protocols);
                ++categories;
                MLR_LOGI(kTag, "ObjC category %s(%s) attached", target->name ? target->name : "?", cat_name);
            }
        }
    }
    if (categories || categories_without_class) {
        MLR_LOGI(kTag, "ObjC categories: %zu attached, %zu without a class", categories, categories_without_class);
    }

    // The image's protocols, for objc_getProtocol.
    for (const char* seg_name : {"__DATA_CONST", "__DATA"}) {
        if (const auto* sec = img.parsed.find_section(seg_name, "__objc_protolist")) {
            auto** list = reinterpret_cast<void**>(img.vm_to_host(sec->addr));
            std::unique_lock lock(g_protocol_mtx);
            for (size_t i = 0; list && i < sec->size / sizeof(void*); ++i) {
                if (const char* name = protocol_name(list[i])) g_protocols.emplace(name, list[i]);
            }
        }
    }

    // Superclass links changed outside the method tables: cached lookups through these classes may be stale.
    imp_cache_invalidate();

    // Pass 3: rewrite __objc_classrefs and __objc_superrefs from RawObjcClass* to host ObjcClass*
    for (const char* seg_name : {"__DATA", "__DATA_CONST"}) {
        for (const char* sec_name : {"__objc_classrefs", "__objc_superrefs"}) {
            if (const auto* sec = img.parsed.find_section(seg_name, sec_name)) {
                auto** refs = reinterpret_cast<void**>(img.vm_to_host(sec->addr));
                size_t cnt = sec->size / sizeof(void*);
                for (size_t i = 0; i < cnt; ++i) {
                    if (refs[i]) {
                        refs[i] = guest_class(normalize_class(refs[i]));
                    }
                }
            }
        }
    }

    // Pass 4: queued for run_pending_loads (the image's import stubs are not executable yet): +load of the classes, then of the categories that have one (__objc_nlclslist / __objc_nlcatlist), before
    // the image's static initializers, as dyld does. Each is called directly: +load is not inherited or overridden.
    auto call_load = [](ObjcClass* cls, uint64_t class_methods, const char* category) {
        const IMP imp = find_raw_method(class_methods, "load");
        if (cls && imp) g_pending_loads.push_back({cls, imp, category});
    };
    for (const char* seg_name : {"__DATA_CONST", "__DATA"}) {
        if (const auto* sec = img.parsed.find_section(seg_name, "__objc_nlclslist")) {
            auto** raw = reinterpret_cast<RawObjcClass**>(img.vm_to_host(sec->addr));
            for (size_t i = 0; raw && i < sec->size / sizeof(void*); ++i) {
                if (!raw[i] || !raw[i]->isa) continue;
                const auto* meta = reinterpret_cast<const RawObjcClass*>(raw[i]->isa);
                const auto* ro = reinterpret_cast<const RawObjcClassRo*>(meta->data & ~0x7ULL);
                if (ro) call_load(normalize_class(raw[i]), ro->base_methods, nullptr);
            }
        }
    }
    for (const char* seg_name : {"__DATA_CONST", "__DATA"}) {
        if (const auto* sec = img.parsed.find_section(seg_name, "__objc_nlcatlist")) {
            auto** cats = reinterpret_cast<RawObjcCategory**>(img.vm_to_host(sec->addr));
            for (size_t i = 0; cats && i < sec->size / sizeof(void*); ++i) {
                if (!cats[i] || !cats[i]->cls) continue;
                call_load(normalize_class(reinterpret_cast<void*>(cats[i]->cls)), cats[i]->class_methods,
                          cats[i]->name ? reinterpret_cast<const char*>(cats[i]->name) : "?");
            }
        }
    }

    // Who asked to be told of images (objc_addLoadImageFunc: Swift looks through each one's types and conformances).
    std::vector<LoadImageFunc> told;
    {
        std::lock_guard lock(g_load_image_mtx);
        g_registered_images.push_back(reinterpret_cast<const void*>(img.base));
        if (const uint32_t n = g_image_span_count.load(std::memory_order_relaxed); n < kMaxImageSpans) {
            g_image_spans[n] = {img.span_start, img.span_start + img.span_size};
            g_image_span_count.store(n + 1, std::memory_order_release);
        }
        told = g_load_image_funcs;
    }
    for (LoadImageFunc fn : told) fn(reinterpret_cast<const void*>(img.base));
}

namespace {
// Classes that Swift makes or finishes while the program runs: generic ones, and those whose size depends on a type of
// another library. Everything of the class lies in memory of Swift's, laid out as in an image.
std::recursive_mutex g_late_class_mtx;
ObjcClass* register_late_class(void* cls, const void* in_place_of) {
    auto* rc = static_cast<RawObjcClass*>(cls);
    if (!rc) return nullptr;
    std::lock_guard one_at_a_time(g_late_class_mtx);
    const auto* ro = reinterpret_cast<const RawObjcClassRo*>(rc->data & ~0x7ULL);
    if (!ro) return nullptr;
    // Swift has laid its variables out behind the superclass as the compiler saw it, and written their offsets down where
    // `ivars` points to. They move behind the superclass as it is, as those of an image's classes do (objc4 does it here too).
    const auto size_behind = [&](const ObjcClass* self) {
        const ObjcClass* up = rc->superclass ? normalize_class(reinterpret_cast<void*>(rc->superclass)) : nullptr;
        const uint32_t by = up && up != self && is_host_class(up)
                                ? move_ivars(ro->instance_start, up->instance_size, reinterpret_cast<const RawObjcIvarList*>(ro->ivars))
                                : 0;
        return std::max<size_t>(size_t{ro->instance_size} + by, sizeof(ObjcObject));
    };
    if (ObjcClass* known = raw_map_find(rc)) {  // of an image's list
        known->instance_size = size_behind(known);
        return known;
    }
    const size_t inst_size = size_behind(nullptr);
    const char* name = reinterpret_cast<const char*>(ro->name);
    ObjcClass* host = make_isolated_class(name ? name : "(a generic Swift class)", g_ns_object_class, inst_size);
    host->name_pending = name == nullptr;
    if (name) {
        std::lock_guard lock(g_objc_mtx);
        g_classes.emplace(host->name, host);
    }
    map_raw_class(rc, host);
    if (in_place_of && in_place_of != rc) {
        std::unique_lock lock(g_raw_mtx);
        g_raw_class_map[in_place_of] = host;
        raw_map_set_locked(in_place_of, host);
    }
    const PendingClass pc{rc, ro, host};
    link_guest_class(pc);
    TraitCounts traits;
    note_class_traits(pc, traits);
    imp_cache_invalidate();
    return host;
}
ObjcClass* realize_unlisted_class(void* ptr) {
    const auto at = reinterpret_cast<uintptr_t>(ptr);
    if ((at & 7) != 0 || is_host_class(ptr) || !in_an_image(at) || !in_an_image(at + sizeof(RawObjcClass) - 1)) return nullptr;
    // Two flags of Swift's in `data`, and a metaclass that says it is one: nothing else in an image looks like this.
    const auto* rc = static_cast<const RawObjcClass*>(ptr);
    if ((rc->data & 3) == 0 || (rc->isa & 7) != 0 || !in_an_image(rc->isa)) return nullptr;
    const uint64_t ro = reinterpret_cast<const RawObjcClass*>(rc->isa)->data & ~0x7ULL;
    if (!in_an_image(ro) || (reinterpret_cast<const RawObjcClassRo*>(ro)->flags & 1) == 0) return nullptr;
    return register_late_class(ptr, nullptr);
}
// objc_readClassPair(cls, image info): the class itself when it could be used as it is.
void* rt_objc_readClassPair(void* cls, const void*) { return register_late_class(cls, nullptr) ? cls : nullptr; }
// _objc_realizeClassFromSwift(cls, previously): `previously` is cls, or the stub an image has for it.
void* rt_objc_realizeClassFromSwift(void* cls, void* previously) {
    return register_late_class(cls, previously) ? cls : nullptr;
}
// Swift puts its native collections' base classes below NSArray, NSDictionary and so on when it starts.
void* rt_class_setSuperclass(ObjcClass* cls, ObjcClass* new_super) {
    ObjcClass* c = cls ? normalize_class(cls) : nullptr;
    ObjcClass* up = new_super ? normalize_class(new_super) : nullptr;
    if (!c || !is_host_class(c) || (up && !is_host_class(up))) return nullptr;
    ObjcClass* before = normalize_class(superclass_of(c));
    __atomic_store_n(&c->superclass, up, __ATOMIC_RELEASE);
    if (up && up->host_alloc) c->host_alloc = true;
    if (c->isa) __atomic_store_n(&c->isa->superclass, up ? up->isa : c, __ATOMIC_RELEASE);
    if (auto* rc = static_cast<RawObjcClass*>(c->raw)) {
        rc->superclass = reinterpret_cast<uint64_t>(guest_class(up));
        if (auto* meta = reinterpret_cast<RawObjcClass*>(rc->isa)) {
            meta->superclass = reinterpret_cast<uint64_t>(up ? guest_class(up->isa) : static_cast<ObjcClass*>(c->raw));
        }
    }
    imp_cache_invalidate();
    return guest_class(before);
}
void rt_objc_addLoadImageFunc(LoadImageFunc fn) {
    if (!fn) return;
    std::vector<const void*> now;
    {
        std::lock_guard lock(g_load_image_mtx);
        g_load_image_funcs.push_back(fn);
        now = g_registered_images;
    }
    for (const void* header : now) fn(header);
}
}  // namespace

namespace {
void log_paths_mode(const char* source) {
    if (legacy()) {
        MLR_LOGI(kTag, "ObjC runtime paths: LEGACY (%s): shared_mutex normalize_class, shared object / autorelease "
                 "counters, calloc'ed NSAutoreleasePool objects, isKindOfClass and objc_msgSendSuper2 under the runtime "
                 "mutex, no return-value handshake", source);
    } else {
        MLR_LOGI(kTag, "ObjC runtime paths: new (%s): lock-free normalize_class, per-thread object / autorelease "
                 "counters, NSAutoreleasePool free list, isKindOfClass without the mutex, objc_msgSendSuper2 cache, "
                 "return-value handshake (mov x29,x29)", source);
    }
}
}  // namespace

void set_legacy_paths(bool legacy_on) {
    g_legacy_paths.on.store(legacy_on, std::memory_order_relaxed);
    g_legacy_paths_set.store(true, std::memory_order_relaxed);
    log_paths_mode("set_legacy_paths");
}

bool legacy_paths() { return legacy(); }

void add_protocols(ObjcClass* cls, std::initializer_list<const char*> names) {
    if (!cls) return;
    std::unique_lock lock(g_protocol_mtx);
    for (const char* n : names) g_class_protocols[cls].insert(n);
    g_protocol_gen.fetch_add(1, std::memory_order_release);
}
bool class_conforms_to(const ObjcClass* cls, const char* name) {
    return cls && name && conforms_uncached(normalize_class(const_cast<ObjcClass*>(cls)), name);
}
bool class_conforms(const ObjcClass* cls, const void* protocol) {
    if (!cls || !protocol) return false;
    // Asked for every encoder and texture by a program that sorts its objects this way: the last answers of this thread.
    struct Answer {
        const ObjcClass* cls;
        const void* protocol;
        uint32_t gen;
        bool yes;
    };
    static thread_local Answer t_answers[32];
    const uint32_t gen = g_protocol_gen.load(std::memory_order_acquire);
    const uintptr_t h = (reinterpret_cast<uintptr_t>(cls) >> 5) ^ (reinterpret_cast<uintptr_t>(protocol) >> 3);
    Answer& a = t_answers[(h ^ (h >> 7)) & 31];
    if (a.cls == cls && a.protocol == protocol && a.gen == gen) return a.yes;
    const bool yes = class_conforms_to(cls, protocol_name(protocol));
    a = {cls, protocol, gen, yes};
    return yes;
}

// --- ObjC runtime reflection API (objc/runtime.h) -------------------------------------------------------------------
// Resolved eagerly by LWJGL's org.lwjgl.system.macosx.ObjCRuntime$Functions.<clinit> (99 symbols) and used by Cocoa
// bridges / GLFW. Everything backed by Machlator's real tables (g_classes, g_selectors, g_objc_mtx, g_assoc_objects)
// answers honestly; unmodelled metadata (ivars, properties, protocols, block-IMP trampolines) answers empty / nullptr
// rather than failing dlsym. Existing rt_* functions (rt_objc_setAssociatedObject, rt_class_addMethod, etc.) are kept
// untouched.
namespace {
struct ReflMethod {
    ObjcClass* cls;
    SEL sel;  // interned selector string (lives for the process)
};
std::mutex g_refl_mtx;

ReflMethod* refl_method_handle(ObjcClass* cls, SEL sel) {
    if (!cls || !sel) return nullptr;
    SEL interned = register_selector(sel);
    std::lock_guard lock(g_refl_mtx);
    static std::map<std::pair<ObjcClass*, const char*>, ReflMethod*> cache;
    const auto key = std::make_pair(cls, interned);
    auto it = cache.find(key);
    if (it == cache.end()) it = cache.emplace(key, new ReflMethod{cls, interned}).first;
    return it->second;
}

IMP refl_lookup_imp(ObjcClass* cls, SEL sel) {
    if (!cls || !sel) return nullptr;
    std::lock_guard lock(g_objc_mtx);
    for (ObjcClass* c = cls; c; c = normalize_class(superclass_of(c))) {
        if (!is_host_class(c)) break;
        if (auto it = c->methods.find(std::string_view(sel)); it != c->methods.end()) return it->second;
    }
    return nullptr;
}

const char* refl_class_getName(ObjcClass* cls) {
    const char* name = class_name(cls);
    return name ? name : "nil";
}
ObjcClass* refl_class_getSuperclass(ObjcClass* cls) {
    ObjcClass* c = cls ? normalize_class(cls) : nullptr;
    return c ? guest_class(normalize_class(superclass_of(c))) : nullptr;
}
bool refl_class_isMetaClass(ObjcClass* cls) {
    ObjcClass* c = cls ? normalize_class(cls) : nullptr;
    return c && c->is_metaclass;
}
ObjcClass* refl_objc_getMetaClass(const char* name) {
    ObjcClass* c = normalize_class(find_class_for_program(name));
    return c ? guest_class(c->isa) : nullptr;
}
bool refl_class_respondsToSelector(ObjcClass* cls, SEL sel) {
    ObjcClass* c = cls ? normalize_class(cls) : nullptr;
    return c && sel && refl_lookup_imp(c, sel) != nullptr;
}
IMP refl_class_replaceMethod(ObjcClass* cls, SEL sel, IMP imp, const char* types) {
    ObjcClass* c = cls ? normalize_class(cls) : nullptr;
    if (!c || !sel || !imp) return nullptr;
    imp = x86::callable_method(imp, types);
    SEL interned = register_selector(sel);
    IMP prev = nullptr;
    {
        std::lock_guard lock(g_objc_mtx);
        if (auto it = c->methods.find(std::string_view(interned)); it != c->methods.end()) prev = it->second;
        c->methods[interned] = imp;
    }
    imp_cache_invalidate();
    return x86::program_fn(prev);
}
void* refl_class_getInstanceMethod(ObjcClass* cls, SEL sel) {
    ObjcClass* c = cls ? normalize_class(cls) : nullptr;
    return (c && sel && refl_lookup_imp(c, sel)) ? refl_method_handle(c, sel) : nullptr;
}
void* refl_class_getClassMethod(ObjcClass* cls, SEL sel) {
    ObjcClass* c = cls ? normalize_class(cls) : nullptr;
    ObjcClass* meta = c ? c->isa : nullptr;
    return (meta && sel && refl_lookup_imp(meta, sel)) ? refl_method_handle(meta, sel) : nullptr;
}
void* refl_class_copyMethodList(ObjcClass* cls, unsigned int* out_count) {
    ObjcClass* c = cls ? normalize_class(cls) : nullptr;
    std::vector<std::string> names;  // the selectors are made after the lock: register_selector takes it too
    if (c) {
        std::lock_guard lock(g_objc_mtx);
        names.reserve(c->methods.size());
        for (const auto& entry : c->methods) names.emplace_back(entry.first);
    }
    std::vector<SEL> sels;
    sels.reserve(names.size());
    for (const std::string& name : names) sels.push_back(register_selector(name.c_str()));
    if (out_count) *out_count = static_cast<unsigned int>(sels.size());
    if (sels.empty()) return nullptr;
    auto** list = static_cast<ReflMethod**>(std::calloc(sels.size() + 1, sizeof(ReflMethod*)));
    for (size_t i = 0; i < sels.size(); ++i) list[i] = refl_method_handle(c, sels[i]);
    return list;
}
SEL refl_method_getName(const ReflMethod* m) { return m ? m->sel : nullptr; }
IMP refl_method_getImplementation(const ReflMethod* m) { return m ? x86::program_fn(refl_lookup_imp(m->cls, m->sel)) : nullptr; }
IMP refl_method_setImplementation(ReflMethod* m, IMP imp) {
    return (m && imp) ? refl_class_replaceMethod(m->cls, m->sel, imp, nullptr) : nullptr;
}
void refl_method_exchangeImplementations(ReflMethod* a, ReflMethod* b) {
    if (!a || !b) return;
    IMP ia = refl_lookup_imp(a->cls, a->sel);
    IMP ib = refl_lookup_imp(b->cls, b->sel);
    {
        std::lock_guard lock(g_objc_mtx);
        if (ib) a->cls->methods[a->sel] = ib;
        if (ia) b->cls->methods[b->sel] = ia;
    }
    imp_cache_invalidate();
}
const char* refl_method_getTypeEncoding(const ReflMethod*) { return "v@:"; }
unsigned int refl_method_getNumberOfArguments(const ReflMethod*) { return 2; }
void refl_method_getReturnType(const ReflMethod*, char* dst, size_t dst_len) {
    if (dst && dst_len) std::snprintf(dst, dst_len, "v");
}
char* refl_method_copyReturnType(const ReflMethod*) { return strdup("v"); }
void refl_method_getArgumentType(const ReflMethod*, unsigned int idx, char* dst, size_t dst_len) {
    if (!dst || !dst_len) return;
    const char* t = idx == 0 ? "@" : (idx == 1 ? ":" : "");
    std::snprintf(dst, dst_len, "%s", t);
}
char* refl_method_copyArgumentType(const ReflMethod*, unsigned int idx) {
    const char* t = idx == 0 ? "@" : (idx == 1 ? ":" : nullptr);
    return t ? strdup(t) : nullptr;
}
const char* refl_sel_getName(SEL sel) { return sel ? sel : "<null selector>"; }
SEL refl_sel_getUid(const char* name) { return name ? register_selector(name) : nullptr; }
bool refl_sel_isEqual(SEL a, SEL b) { return a == b || (a && b && std::strcmp(a, b) == 0); }

const char* refl_object_getClassName(void* obj) {
    const char* name = obj ? class_name(rt_object_getClass(obj)) : nullptr;
    return name ? name : "nil";
}
void* refl_object_copy(void* obj, size_t extra_bytes) {
    if (!obj || !is_valid_heap_objc_ptr(obj)) return nullptr;
    ObjcClass* c = rt_object_getClass(obj);
    c = c ? normalize_class(c) : nullptr;
    if (!c) return nullptr;
    if (!c->from_game) {
        static std::atomic<int> s_logged{0};
        if (s_logged.fetch_add(1, std::memory_order_relaxed) < 4) {
            MLR_LOGW(kTag, "object_copy(%s): host class cannot be bitwise-copied (nullptr)", c->name ? c->name : "?");
        }
        return nullptr;
    }
    const size_t sz = std::max(c->instance_size, sizeof(ObjcObject)) + extra_bytes;
    void* copy = alloc_object(c, sz);
    if (copy) std::memcpy(copy, obj, std::max(c->instance_size, sizeof(ObjcObject)));
    return copy;
}
void* refl_object_dispose(void* obj) {
    if (obj && is_valid_heap_objc_ptr(obj)) release_object(static_cast<ObjcObject*>(obj));
    return nullptr;
}
void* refl_class_createInstance(ObjcClass* cls, size_t extra_bytes) {
    ObjcClass* c = cls ? normalize_class(cls) : nullptr;
    if (!c) return nullptr;
    if (c->host_alloc && extra_bytes == 0) return rt_objc_alloc(cls);
    return alloc_object(c, std::max(c->instance_size, sizeof(ObjcObject)) + extra_bytes);
}
// --- Instance variables added at run time (class_addIvar) --------------------------------------------------------
// A class made with objc_allocateClassPair may take ivars until objc_registerClassPair. Each is placed after the
// superclass's ivars and the ivars already added, aligned as the caller asks (log2, as objc/runtime.h defines), and
// the instance size is rounded up to a pointer boundary as in objc4. Names and type encodings are copied: the caller's
// strings (Rust CString in objc2's ClassBuilder) do not outlive the call.
ObjcIvar* refl_ivar_find_own(ObjcClass* c, const char* name) {
    if (!c || !name) return nullptr;
    for (ObjcIvar& iv : c->ivars) {
        if (iv.name && std::strcmp(iv.name, name) == 0) return &iv;
    }
    return nullptr;
}
bool refl_class_addIvar(ObjcClass* cls, const char* name, size_t size, uint8_t alignment, const char* types) {
    if (!cls || !is_host_class(cls) || !name || !*name) return false;
    ObjcClass* c = normalize_class(cls);
    if (!c || c->is_metaclass || c->from_game) return false;
    ObjcClass* const inside = c;
    std::lock_guard lock(g_objc_mtx);
    if (!c->dynamic_unregistered) return false;  // as objc4: only before objc_registerClassPair
    if (c->live.load(std::memory_order_relaxed) != 0) return false;
    if (refl_ivar_find_own(c, name)) return false;
    for (const auto& entry : g_classes) {
        ObjcClass* other = entry.second;
        if (other == c) continue;
        for (ObjcClass* s = other->superclass; s; s = s->superclass) {
            if (s == c) return false;  // a subclass already has the old size
        }
    }
    if (size > UINT32_MAX) return false;  // as objc4: an ivar's size and the instance size are 32-bit
    const uint8_t log2_align = std::min<uint8_t>(alignment, 20);
    const size_t align = size_t{1} << log2_align;
    if (c->instance_size > SIZE_MAX - (align - 1)) return false;
    const size_t offset = (c->instance_size + align - 1) & ~(align - 1);
    if (size > SIZE_MAX - offset) return false;
    const size_t end = offset + size;
    if (end > SIZE_MAX - (sizeof(void*) - 1)) return false;
    ObjcIvar iv;
    iv.name = strdup(name);
    iv.type = types ? strdup(types) : nullptr;
    iv.offset = static_cast<ptrdiff_t>(offset);
    iv.size = size;
    iv.alignment = log2_align;
    c->ivars.push_back(iv);
    c->instance_size = (end + sizeof(void*) - 1) & ~(sizeof(void*) - 1);
    const size_t new_size = c->instance_size;
    MLR_LOGI(kTag, "class_addIvar(%s, %s, size %zu, align 2^%u, \"%s\") -> %p offset %zu (instance size %zu), caller=%p",
             c->name ? c->name : "?", name, size, log2_align, types ? types : "", static_cast<void*>(inside), offset,
             new_size, __builtin_return_address(0));
    return true;
}
ObjcIvar* refl_class_getInstanceVariable(ObjcClass* cls, const char* name) {
    if (!cls || !is_host_class(cls) || !name) return nullptr;
    ObjcClass* c = normalize_class(cls);
    std::lock_guard lock(g_objc_mtx);
    for (int depth = 0; c && is_host_class(c) && depth < 64; c = normalize_class(c->superclass), ++depth) {
        if (ObjcIvar* iv = refl_ivar_find_own(c, name)) return iv;
    }
    return nullptr;
}
void* refl_class_copyIvarList(ObjcClass* cls, unsigned int* out_count) {
    ObjcClass* c = cls && is_host_class(cls) ? normalize_class(cls) : nullptr;
    if (!c) {
        if (out_count) *out_count = 0;
        return nullptr;
    }
    std::lock_guard lock(g_objc_mtx);
    const size_t n = c->ivars.size();
    if (out_count) *out_count = static_cast<unsigned int>(n);
    if (n == 0) return nullptr;
    auto** list = static_cast<ObjcIvar**>(std::calloc(n + 1, sizeof(ObjcIvar*)));
    for (size_t i = 0; i < n; ++i) list[i] = &c->ivars[i];
    return list;
}
const char* refl_ivar_getName(ObjcIvar* iv) { return iv ? iv->name : nullptr; }
const char* refl_ivar_getTypeEncoding(ObjcIvar* iv) { return iv ? iv->type : nullptr; }
ptrdiff_t refl_ivar_getOffset(ObjcIvar* iv) { return iv ? iv->offset : 0; }
void* refl_object_getIvar(void* obj, ObjcIvar* iv) {
    if (!obj || !iv || iv->offset < 0 || !is_valid_heap_objc_ptr(obj)) return nullptr;
    void* value = nullptr;
    std::memcpy(&value, static_cast<uint8_t*>(obj) + iv->offset, sizeof(value));
    return value;
}
void refl_object_setIvar(void* obj, ObjcIvar* iv, void* value) {
    if (!obj || !iv || iv->offset < 0 || !is_valid_heap_objc_ptr(obj)) return;
    std::memcpy(static_cast<uint8_t*>(obj) + iv->offset, &value, sizeof(value));
}
ObjcIvar* refl_object_getInstanceVariable(void* obj, const char* name, void** out) {
    if (out) *out = nullptr;
    if (!obj || !name || !is_valid_heap_objc_ptr(obj)) return nullptr;
    ObjcClass* c = rt_object_getClass(obj);
    ObjcIvar* iv = refl_class_getInstanceVariable(c, name);
    if (iv && out) *out = refl_object_getIvar(obj, iv);
    return iv;
}
void* refl_object_setInstanceVariable(void* obj, const char* name, void* value) {
    if (!obj || !name || !is_valid_heap_objc_ptr(obj)) return nullptr;
    ObjcClass* c = rt_object_getClass(obj);
    ObjcIvar* iv = refl_class_getInstanceVariable(c, name);
    if (!iv) return nullptr;
    void* old = refl_object_getIvar(obj, iv);
    refl_object_setIvar(obj, iv, value);
    return old;
}
void refl_objc_removeAssociatedObjects(void* obj) {
    if (obj) drop_associations(static_cast<ObjcObject*>(obj));
}
void refl_objc_disposeClassPair(ObjcClass*) {}
int refl_objc_getClassList(ObjcClass** buffer, int buffer_count) {
    std::lock_guard lock(g_objc_mtx);
    int n = 0;
    for (const auto& [name, cls] : g_classes) {
        (void)name;
        if (buffer && n < buffer_count) buffer[n] = guest_class(cls);
        ++n;
    }
    return n;
}
ObjcClass** refl_objc_copyClassList(unsigned int* out_count) {
    std::lock_guard lock(g_objc_mtx);
    auto** list = static_cast<ObjcClass**>(std::calloc(g_classes.size() + 1, sizeof(ObjcClass*)));
    unsigned int n = 0;
    for (const auto& [name, cls] : g_classes) {
        (void)name;
        list[n++] = guest_class(cls);
    }
    if (out_count) *out_count = n;
    return list;
}
std::unordered_map<ObjcClass*, int> g_refl_versions;  // g_refl_mtx
int refl_class_getVersion(ObjcClass* cls) {
    ObjcClass* c = cls ? normalize_class(cls) : nullptr;
    if (!c) return 0;
    std::lock_guard lock(g_refl_mtx);
    auto it = g_refl_versions.find(c);
    return it == g_refl_versions.end() ? 0 : it->second;
}
void refl_class_setVersion(ObjcClass* cls, int v) {
    ObjcClass* c = cls ? normalize_class(cls) : nullptr;
    if (!c) return;
    std::lock_guard lock(g_refl_mtx);
    g_refl_versions[c] = v;
}
void* refl_empty_list(unsigned int* out_count) {
    if (out_count) *out_count = 0;
    return nullptr;  // objc4 returns NULL when count is 0 (free(NULL) is safe)
}
struct ReflMethodDescription {
    SEL name;
    const char* types;
};
}  // namespace

void register_objc_runtime(loader::SymbolResolver& resolver) {
    resolver.set_class_finder(&class_for_weak_import);
    if (!g_ns_object_class) {
        g_ns_object_meta = new ObjcClass();
        // Swift reads the word at this place of a class it does not know as `data` and its two low bits as flags.
        alignas(16) static const char s_nsobject[] = "NSObject";
        g_ns_object_meta->name = s_nsobject;
        g_ns_object_meta->is_metaclass = true;
        g_ns_object_meta->isa = g_ns_object_meta;

        g_ns_object_class = new ObjcClass();
        g_ns_object_class->name = s_nsobject;
        g_ns_object_class->isa = g_ns_object_meta;
        g_ns_object_meta->superclass = g_ns_object_class;
        g_ns_object_meta->stats_index = g_next_stats_index.fetch_add(1, std::memory_order_relaxed);
        g_ns_object_class->stats_index = g_next_stats_index.fetch_add(1, std::memory_order_relaxed);
        register_host_class(g_ns_object_meta);
        register_host_class(g_ns_object_class);

        {
            std::lock_guard lock(g_objc_mtx);
            g_classes["NSObject"] = g_ns_object_class;
        }

        register_class_method(g_ns_object_class, "alloc", ::machlator::x86::host_fn(&ns_alloc));
        register_class_method(g_ns_object_class, "new", ::machlator::x86::host_fn(&ns_new));
        // +allocWithZone: of NSObject: frameworks_core_extra.inl replaces this one (it sends +alloc to the runtime's
        // own classes).
        register_class_method(g_ns_object_class, "allocWithZone:", ::machlator::x86::host_fn(&ns_alloc_with_zone));
        register_method(g_ns_object_class, "init", ::machlator::x86::host_fn(&ns_init));
        register_method(g_ns_object_class, "retain", ::machlator::x86::host_fn(&ns_retain));
        register_method(g_ns_object_class, "release", ::machlator::x86::host_fn(&ns_release));
        register_method(g_ns_object_class, "autorelease", ::machlator::x86::host_fn(&ns_autorelease));
        // The end of a game class's [super dealloc] chain: the destructors run there and the runtime frees the memory
        // after -dealloc returned (release_object, run_dealloc).
        register_method(g_ns_object_class, "dealloc", ::machlator::x86::host_fn(&ns_dealloc));
        register_method(g_ns_object_class, "class", ::machlator::x86::host_fn(&ns_class));
        register_method(g_ns_object_class, "isKindOfClass:", ::machlator::x86::host_fn(&ns_is_kind_of));
        register_method(g_ns_object_class, "respondsToSelector:", ::machlator::x86::host_fn(&ns_responds_to));
        register_method(g_ns_object_class, "methodSignatureForSelector:", ::machlator::x86::host_fn(&ns_method_signature));

        // The game's Metal backend brackets its work with NSAutoreleasePool objects (metal-cpp NS::AutoreleasePool).
        ObjcClass* pool_cls = register_class("NSAutoreleasePool", g_ns_object_class, sizeof(NSAutoreleasePoolObj));
        g_pool_class = pool_cls;
        // Own +alloc (it was NSObject's) for the per-thread free list of pool objects; on the legacy paths it
        // forwards to ns_alloc.
        register_class_method(pool_cls, "alloc", ::machlator::x86::host_fn(&nspool_alloc));
        register_class_method(pool_cls, "new", ::machlator::x86::host_fn(&nspool_new));
        register_method(pool_cls, "init", ::machlator::x86::host_fn(&nspool_init));
        register_method(pool_cls, "drain", ::machlator::x86::host_fn(&nspool_drain));
        register_method(pool_cls, "release", ::machlator::x86::host_fn(&nspool_drain));
        register_method(pool_cls, "addObject:", ::machlator::x86::host_fn(&nspool_add_object));
    }

    auto reg = [&](const char* name, auto ptr) {
        resolver.register_host_library_symbol("libobjc.A.dylib", name, ::machlator::x86::host_fn(ptr));
    };

    reg("_OBJC_CLASS_$_NSObject", g_ns_object_class);
    reg("_OBJC_METACLASS_$_NSObject", g_ns_object_meta);
    // Foundation's class, implemented here: libRenoirCore (Control) makes its pools with [NSAutoreleasePool new] by
    // class reference, not by name (unresolved in 0.1.67 log 174258).
    if (g_pool_class) {
        resolver.register_host_symbol("_OBJC_CLASS_$_NSAutoreleasePool", g_pool_class);
        resolver.register_host_symbol("_OBJC_METACLASS_$_NSAutoreleasePool", g_pool_class->isa);
    }
    reg("__objc_empty_cache", g_empty_cache);
    reg("_objc_msgSend", &mlr_objc_msgSend);
    reg("_objc_msgSendSuper2", &mlr_objc_msgSendSuper2);
    reg("_objc_msgSendSuper", &mlr_objc_msgSendSuper);
    reg("_objc_allocateClassPair", &rt_objc_allocateClassPair);
    reg("_objc_registerClassPair", &rt_objc_registerClassPair);
    // The garbage collector macOS has not had since 10.12: a thread that makes itself known to it (Legion TD 2's interface)
    for (const char* s : {"_objc_registerThreadWithCollector", "_objc_unregisterThreadWithCollector",
                          "_objc_assertRegisteredThreadWithCollector"}) {
        reg(s, +[]() {});
    }
    reg("_class_addMethod", &rt_class_addMethod);
    reg("_objc_alloc", &rt_objc_alloc);
    reg("_objc_alloc_init", &rt_objc_alloc_init);
    // objc4's objc_allocWithZone ([cls allocWithZone:nil]; the zone is ignored on macOS too) and objc_opt_self ([obj
    // self], which is the object itself). Swift code of Assassin's Creed Shadows imports both (2026-12-18).
    reg("_objc_allocWithZone", &rt_objc_alloc);
    reg("_objc_opt_self", +[](void* obj) -> void* { return obj; });
    // objc4's objc_opt_new: [cls new] (first seen: Stray 1.5 makes its objects with it; unresolved, they were nil and
    // the application never got a delegate).
    reg("_objc_opt_new", +[](ObjcClass* cls) -> void* { return cls ? ns_new(cls, nullptr) : nullptr; });
    reg("_objc_retain", &rt_objc_retain);
    reg("_objc_release", &rt_objc_release);
    reg("_objc_autorelease", &rt_objc_autorelease);
    reg("_objc_autoreleaseReturnValue", &rt_objc_autoreleaseReturnValue);
    reg("_objc_retainAutoreleasedReturnValue", &rt_objc_retainAutoreleasedReturnValue);
    reg("_objc_claimAutoreleasedReturnValue", &rt_objc_claimAutoreleasedReturnValue);
    reg("_objc_unsafeClaimAutoreleasedReturnValue", &rt_objc_unsafeClaimAutoreleasedReturnValue);
    reg("_objc_retainAutorelease", &rt_objc_retainAutorelease);
    reg("_objc_retainAutoreleaseReturnValue", &rt_objc_retainAutoreleaseReturnValue);
    reg("_class_getMethodImplementation", &rt_class_getMethodImplementation);
    reg("_class_getInstanceSize", &rt_class_getInstanceSize);
    reg("_objc_constructInstance", &rt_objc_constructInstance);
    reg("_objc_destructInstance", &rt_objc_destructInstance);
    reg("_object_getClass", &rt_object_getClass);
    reg("_object_setClass", &rt_object_setClass);
    // Reflection API (objc/runtime.h) — keeps existing rt_* registrations untouched.
    reg("_class_getName", &refl_class_getName);
    reg("_class_getSuperclass", &refl_class_getSuperclass);
    reg("_class_isMetaClass", &refl_class_isMetaClass);
    reg("_class_getVersion", &refl_class_getVersion);
    reg("_class_setVersion", &refl_class_setVersion);
    reg("_class_replaceMethod", &refl_class_replaceMethod);
    reg("_class_respondsToSelector", &refl_class_respondsToSelector);
    reg("_class_getInstanceMethod", &refl_class_getInstanceMethod);
    reg("_class_getClassMethod", &refl_class_getClassMethod);
    reg("_class_copyMethodList", &refl_class_copyMethodList);
    reg("_class_createInstance", &refl_class_createInstance);
    reg("_class_addIvar", &refl_class_addIvar);
    reg("_class_getInstanceVariable", &refl_class_getInstanceVariable);
    reg("_class_getClassVariable", +[](ObjcClass*, const char*) -> void* { return nullptr; });
    reg("_class_copyIvarList", &refl_class_copyIvarList);
    reg("_class_getIvarLayout", +[](ObjcClass*) -> const uint8_t* { return nullptr; });
    reg("_class_setIvarLayout", +[](ObjcClass*, const uint8_t*) {});
    reg("_class_getWeakIvarLayout", +[](ObjcClass*) -> const uint8_t* { return nullptr; });
    reg("_class_setWeakIvarLayout", +[](ObjcClass*, const uint8_t*) {});
    reg("_class_addProperty", +[](ObjcClass*, const char*, const void*, unsigned int) -> bool { return false; });
    reg("_class_replaceProperty", +[](ObjcClass*, const char*, const void*, unsigned int) {});
    reg("_class_getProperty", +[](ObjcClass*, const char*) -> void* { return nullptr; });
    reg("_class_copyPropertyList", +[](ObjcClass*, unsigned int* out) -> void* { return refl_empty_list(out); });
    reg("_class_addProtocol", +[](ObjcClass* c, void* p) -> bool {
        c = normalize_class(c);
        if (!c || !protocol_name(p) || class_conforms(c, p)) return false;
        std::unique_lock lock(g_protocol_mtx);
        collect_protocol(p, g_class_protocols[c]);
        g_protocol_gen.fetch_add(1, std::memory_order_release);
        return true;
    });
    // Of the class itself, not of the classes above it (objc/runtime.h).
    reg("_class_conformsToProtocol", +[](ObjcClass* c, void* p) -> bool {
        const char* name = protocol_name(p);
        c = normalize_class(c);
        if (!c || !name) return false;
        if (!c->from_game) return class_conforms_to(c, name);
        std::shared_lock lock(g_protocol_mtx);
        const auto it = g_class_protocols.find(c);
        return it != g_class_protocols.end() && it->second.count(name) != 0;
    });
    reg("_class_copyProtocolList", +[](ObjcClass*, unsigned int* out) -> void* { return refl_empty_list(out); });
    reg("_class_getImageName", +[](ObjcClass* cls) -> const char* {
        const char* name = nullptr;
        return cls && g_image_name_hook.load(std::memory_order_acquire)(cls, &name) ? name : nullptr;
    });
    // What Swift's library asks of the ObjC runtime (libswiftCore, macOS 13 on).
    reg("_objc_setHook_getClass", +[](GetClassHook h, GetClassHook* before) { set_hook(g_get_class_hook, h, before); });
    reg("_objc_setHook_getImageName", +[](ImageNameHook h, ImageNameHook* before) { set_hook(g_image_name_hook, h, before); });
    reg("_objc_setHook_lazyClassNamer", +[](ClassNamerHook h, ClassNamerHook* before) { set_hook(g_class_namer_hook, h, before); });
    reg("_objc_addLoadImageFunc", &rt_objc_addLoadImageFunc);
    reg("_objc_readClassPair", &rt_objc_readClassPair);
    reg("__objc_realizeClassFromSwift", &rt_objc_realizeClassFromSwift);
    reg("_class_setSuperclass", &rt_class_setSuperclass);
    reg("__objc_rootAutorelease", +[](ObjcObject* obj) -> ObjcObject* {
        return is_valid_heap_objc_ptr(obj) && counts_itself(obj) ? autorelease_own_count(obj) : autorelease_made(obj);
    });
    reg("_ivar_getName", &refl_ivar_getName);
    reg("_ivar_getOffset", &refl_ivar_getOffset);
    reg("_ivar_getTypeEncoding", &refl_ivar_getTypeEncoding);
    reg("_method_getName", &refl_method_getName);
    reg("_method_getImplementation", &refl_method_getImplementation);
    reg("_method_setImplementation", &refl_method_setImplementation);
    reg("_method_exchangeImplementations", &refl_method_exchangeImplementations);
    reg("_method_getTypeEncoding", &refl_method_getTypeEncoding);
    reg("_method_getNumberOfArguments", &refl_method_getNumberOfArguments);
    reg("_method_getReturnType", &refl_method_getReturnType);
    reg("_method_copyReturnType", &refl_method_copyReturnType);
    reg("_method_getArgumentType", &refl_method_getArgumentType);
    reg("_method_copyArgumentType", &refl_method_copyArgumentType);
    reg("_objc_getMetaClass", &refl_objc_getMetaClass);
    reg("_objc_disposeClassPair", &refl_objc_disposeClassPair);
    reg("_objc_getClassList", &refl_objc_getClassList);
    reg("_objc_copyClassList", &refl_objc_copyClassList);
    reg("_objc_copyImageNames", +[](unsigned int* out) -> void* { return refl_empty_list(out); });
    reg("_objc_copyClassNamesForImage", +[](const char*, unsigned int* out) -> void* { return refl_empty_list(out); });
    reg("_objc_allocateProtocol", +[](const char*) -> void* { return nullptr; });
    reg("_objc_registerProtocol", +[](void*) {});
    reg("_objc_copyProtocolList", +[](unsigned int* out) -> void* { return refl_empty_list(out); });
    reg("_objc_removeAssociatedObjects", &refl_objc_removeAssociatedObjects);
    reg("_objc_setEnumerationMutationHandler", +[](void*) {});
    reg("_object_copy", &refl_object_copy);
    reg("_object_dispose", &refl_object_dispose);
    reg("_object_getClassName", &refl_object_getClassName);
    reg("_object_getIndexedIvars", +[](void* obj) -> void* {
        if (!obj || !is_valid_heap_objc_ptr(obj)) return nullptr;
        ObjcClass* c = rt_object_getClass(obj);
        c = c ? normalize_class(c) : nullptr;
        return static_cast<uint8_t*>(obj) + (c ? c->instance_size : sizeof(ObjcObject));
    });
    reg("_object_getIvar", &refl_object_getIvar);
    reg("_object_setIvar", &refl_object_setIvar);
    reg("_object_getInstanceVariable", &refl_object_getInstanceVariable);
    reg("_object_setInstanceVariable", &refl_object_setInstanceVariable);
    reg("_property_getName", +[](void*) -> const char* { return nullptr; });
    reg("_property_getAttributes", +[](void*) -> const char* { return nullptr; });
    reg("_property_copyAttributeList", +[](void*, unsigned int* out) -> void* { return refl_empty_list(out); });
    reg("_property_copyAttributeValue", +[](void*, const char*) -> char* { return nullptr; });
    reg("_protocol_getName", +[](void* p) -> const char* { return protocol_name(p); });
    reg("_protocol_isEqual", +[](void* a, void* b) -> bool {
        const char *x = protocol_name(a), *y = protocol_name(b);
        return a == b || (x && y && std::strcmp(x, y) == 0);
    });
    reg("_protocol_conformsToProtocol", +[](void* p, void* above) -> bool {
        const char* name = protocol_name(above);
        std::unordered_set<std::string> all;
        if (p) collect_protocol(p, all);
        return name && all.count(name) != 0;
    });
    reg("_protocol_getMethodDescription", +[](void*, SEL, bool, bool) -> ReflMethodDescription {
        return {nullptr, nullptr};
    });
    reg("_protocol_copyMethodDescriptionList", +[](void*, bool, bool, unsigned int* out) -> void* {
        return refl_empty_list(out);
    });
    reg("_protocol_getProperty", +[](void*, const char*, bool, bool) -> void* { return nullptr; });
    reg("_protocol_copyPropertyList", +[](void*, unsigned int* out) -> void* { return refl_empty_list(out); });
    reg("_protocol_copyProtocolList", +[](void*, unsigned int* out) -> void* { return refl_empty_list(out); });
    reg("_protocol_addMethodDescription", +[](void*, SEL, const char*, bool, bool) {});
    reg("_protocol_addProperty", +[](void*, const char*, const void*, unsigned int, bool, bool) {});
    reg("_protocol_addProtocol", +[](void*, void*) {});
    reg("_sel_getName", &refl_sel_getName);
    reg("_sel_getUid", &refl_sel_getUid);
    reg("_sel_isEqual", &refl_sel_isEqual);
    reg("_imp_implementationWithBlock", +[](void*) -> IMP { return nullptr; });
    reg("_imp_getBlock", +[](IMP) -> void* { return nullptr; });
    reg("_imp_removeBlock", +[](IMP) -> bool { return false; });
    reg("_objc_copyCppObjectAtomic", &rt_objc_copyCppObjectAtomic);
    reg("_objc_autoreleasePoolPush", &rt_objc_autoreleasePoolPush);
    reg("_objc_autoreleasePoolPop", &rt_objc_autoreleasePoolPop);
    reg("_objc_storeStrong", &rt_objc_storeStrong);
    // __weak variables (Control's input.dylib imports them; until 0.1.69 they were unresolved).
    reg("_objc_storeWeak", +[](void** slot, void* obj) -> void* { return weak_store(slot, obj); });
    reg("_objc_storeWeakOrNil", +[](void** slot, void* obj) -> void* { return weak_store(slot, obj); });
    reg("_objc_initWeak", +[](void** slot, void* obj) -> void* {
        if (!slot) return nullptr;
        *slot = nullptr;  // the variable is not initialised yet: its old content is no object
        return weak_store(slot, obj);
    });
    reg("_objc_initWeakOrNil", +[](void** slot, void* obj) -> void* {
        if (!slot) return nullptr;
        *slot = nullptr;
        return weak_store(slot, obj);
    });
    reg("_objc_loadWeakRetained", +[](void** slot) -> void* { return weak_load_retained(slot); });
    reg("_objc_loadWeak", +[](void** slot) -> void* {
        void* o = weak_load_retained(slot);
        return o ? rt_objc_autorelease(static_cast<ObjcObject*>(o)) : nullptr;
    });
    reg("_objc_destroyWeak", +[](void** slot) { weak_destroy(slot); });
    reg("_objc_copyWeak", +[](void** dst, void** src) {
        if (!dst) return;
        *dst = nullptr;
        void* o = weak_load_retained(src);
        weak_store(dst, o);
        if (o) release_object(static_cast<ObjcObject*>(o));
    });
    reg("_objc_moveWeak", +[](void** dst, void** src) {
        if (!dst) return;
        *dst = nullptr;
        weak_move(dst, src);
    });
    // objc_retainBlock: a stack block is copied to the heap, a heap block gets a reference (Block_copy).
    reg("_objc_retainBlock", +[](void* blk) -> void* { return blk ? darwin_Block_copy(blk) : nullptr; });
    reg("_objc_opt_class", &rt_objc_opt_class);
    reg("_objc_opt_isKindOfClass", &rt_objc_opt_isKindOfClass);
    reg("_objc_opt_respondsToSelector", &rt_objc_opt_respondsToSelector);
    reg("_sel_registerName", &register_selector);
    reg("_objc_lookUpClass", &rt_lookup_class_logged);
    reg("_objc_getClass", &rt_lookup_class_logged);
    reg("_objc_getRequiredClass", &rt_lookup_class_logged);
    reg("_objc_getProtocol", &rt_objc_getProtocol);
    reg("_objc_getProperty", &rt_objc_getProperty);
    reg("_objc_setProperty", &rt_objc_setProperty);
    reg("_objc_setProperty_atomic", &rt_objc_setProperty_atomic);
    reg("_objc_setProperty_nonatomic", &rt_objc_setProperty_nonatomic);
    reg("_objc_setProperty_atomic_copy", &rt_objc_setProperty_atomic_copy);
    reg("_objc_setProperty_nonatomic_copy", &rt_objc_setProperty_nonatomic_copy);
    // @synchronized(obj): a recursive lock kept for the object's address (Palworld, UE 5, imports both). The locks
    // are never freed: a game synchronizes on a handful of long-lived objects.
    struct SyncLocks {
        std::mutex mtx;
        std::unordered_map<void*, std::unique_ptr<std::recursive_mutex>> table;
        std::recursive_mutex* get(void* obj, bool create) {
            std::lock_guard lock(mtx);
            auto it = table.find(obj);
            if (it != table.end()) return it->second.get();
            if (!create) return nullptr;
            return (table[obj] = std::make_unique<std::recursive_mutex>()).get();
        }
    };
    static SyncLocks sync_locks;
    reg("_objc_sync_enter", +[](void* obj) -> int {
        if (obj) sync_locks.get(obj, true)->lock();
        return 0;
    });
    reg("_objc_sync_exit", +[](void* obj) -> int {
        if (!obj) return 0;
        std::recursive_mutex* m = sync_locks.get(obj, false);
        if (!m) return -1;  // OBJC_SYNC_NOT_OWNING_THREAD_ERROR: never entered
        m->unlock();
        return 0;
    });
    reg("_objc_getAssociatedObject", &rt_objc_getAssociatedObject);
    reg("_objc_setAssociatedObject", &rt_objc_setAssociatedObject);
    reg("_objc_copyStruct", &rt_objc_copyStruct);
    reg("_objc_enumerationMutation", &rt_objc_enumerationMutation);
    reg("_objc_begin_catch", &rt_objc_begin_catch);
    reg("_objc_end_catch", &rt_objc_end_catch);
    // objc4's __objc_personality_v0 is a forwarder to __gxx_personality_v0 (ObjC exceptions are C++ exceptions whose
    // @catch type is an objc_ehtype_t). In this game only the Wwise AVAudioEngine sink (20 functions at vm
    // 0x100498240..0x10049adcc) uses it: ARC cleanups and four @catch sites. Before the runtime audit of
    // 2026-11-30 it returned 0 (_URC_NO_REASON), which libunwind's search phase turns into _URC_FATAL_PHASE1_ERROR:
    // any exception unwinding through one of those frames ended in std::terminate. OBJC_EHTYPE_$_NSException carries a
    // real host type_info vtable (frameworks_ext.cpp), so its can_catch() answers "no" to every C++ exception, as
    // objc4's does.
    reg("___objc_personality_v0", &__gxx_personality_v0);

    if (!g_legacy_paths_set.load(std::memory_order_relaxed)) log_paths_mode("default; set_legacy_paths not called");
}

// Blocks are Objective-C objects whose isa is one of the _NSConcrete*Block words (darwin_dispatch.cpp). UE4's mtlpp
// keeps completion handlers in ns::Object<block> and calls -retain / -release through a method table it builds with
// class_getMethodImplementation(object_getClass(block), ...): without classes behind those words the table held
// "unimplemented" stubs and the first command buffer commit crashed reading a class name out of block memory (Lies of
// P port). The classes follow libclosure: a stack block's -retain does nothing and its -copy makes the heap copy; a
// malloc block's -retain / -copy count up, -release down; global blocks are never freed.
void register_block_classes() {
    struct BlockClass {
        void* raw;
        const char* name;
        IMP retain;
        IMP release;
    };
    const IMP self_imp = ::machlator::x86::host_fn(+[](void* self, SEL) -> void* { return self; });
    const IMP noop_imp = ::machlator::x86::host_fn(+[](void*, SEL) {});
    const IMP copy_imp = ::machlator::x86::host_fn(+[](void* self, SEL) -> void* { return darwin_Block_copy(self); });
    const IMP release_imp = ::machlator::x86::host_fn(+[](void* self, SEL) { darwin_Block_release(self); });
    const IMP autorelease_imp = ::machlator::x86::host_fn(+[](void* self, SEL) -> void* {
        return autorelease_object(static_cast<ObjcObject*>(self));
    });
    const BlockClass block_classes[] = {
        {darwin_NSConcreteStackBlock, "__NSStackBlock__", self_imp, noop_imp},
        {darwin_NSConcreteMallocBlock, "__NSMallocBlock__", copy_imp, release_imp},
        {darwin_NSConcreteGlobalBlock, "__NSGlobalBlock__", self_imp, noop_imp},
    };
    for (const BlockClass& b : block_classes) {
        ObjcClass* c = register_class(b.name, g_ns_object_class, sizeof(ObjcObject));
        register_method(c, "retain", b.retain);
        register_method(c, "release", b.release);
        register_method(c, "copy", b.raw == darwin_NSConcreteGlobalBlock ? self_imp : copy_imp);
        register_method(c, "copyWithZone:", b.raw == darwin_NSConcreteGlobalBlock ? self_imp : copy_imp);
        register_method(c, "autorelease", b.raw == darwin_NSConcreteMallocBlock ? autorelease_imp : self_imp);
        register_method(c, "dealloc", noop_imp);
        std::unique_lock lock(g_raw_mtx);
        g_raw_class_map[b.raw] = c;
        raw_map_set_locked(b.raw, c);
    }
}

void set_associated_object(void* obj, const void* key, void* value, uintptr_t policy) {
    rt_objc_setAssociatedObject(obj, key, value, policy);
}

}  // namespace machlator::objc
