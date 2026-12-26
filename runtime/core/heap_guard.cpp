#include "heap_guard.hpp"
#include "mac_blocks.hpp"

#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <ctime>

namespace machlator::core::heap_guard {
namespace {

// A block in the arena:
//   Slot | the caller's bytes, `room` of them (the size rounded up to 16) | kTail bytes | a copy of the caller's bytes
// What lies between the asked size and the copy holds kTailByte; the copy is written when the block is freed.
struct Slot {
    uint32_t magic;
    uint32_t size;
    uint32_t alloc_stack, free_stack;  // ids of g_stacks, 0 = not known
    uint32_t next;                     // the freed block after this one in its class's queue (unit index + 1), 0 = none
    uint32_t state;
    uint64_t front;                    // right before the caller's bytes: kFront ^ the slot's address
};
static_assert(sizeof(Slot) == 32);

constexpr uint32_t kMagic = 0x6d6c7248;
constexpr uint32_t kLive = 0x11111111, kFreed = 0x22222222;
constexpr uint64_t kFront = 0x9d5fa7c3e1b96b2dULL;
constexpr uint8_t kTailByte = 0xa7;
constexpr size_t kTail = 16;
constexpr size_t kUnit = 16;
constexpr int kClasses = static_cast<int>(kMostBytes / kUnit);
constexpr size_t kArena = size_t{1} << 30;
constexpr size_t kChunk = 64 * 1024;
constexpr size_t kChunks = kArena / kChunk;
constexpr size_t kKeepPerClass = 6u << 20;  // freed blocks of one class kept aside, in bytes of the arena
constexpr int kDepth = 12;

constexpr size_t room_of(int cls) { return (static_cast<size_t>(cls) + 1) * kUnit; }
constexpr size_t slot_bytes(int cls) { return sizeof(Slot) + 2 * room_of(cls) + kTail; }

struct Class {
    pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;
    uint32_t head = 0, tail = 0;  // freed blocks, oldest first (unit index + 1)
    size_t kept = 0;              // ... how many
    uintptr_t carve = 0, carve_end = 0;
    uint64_t live = 0;
};

struct Stack {
    std::atomic<uint64_t> hash{0};
    std::atomic<uint32_t> ready{0};
    uint32_t n = 0;
    uintptr_t pc[kDepth] = {};
};
constexpr size_t kStacks = size_t{1} << 16;

enum class What : uint8_t { kAfterFree, kPastEnd, kBeforeStart, kDoubleFree, kHeader };
struct Report {
    std::atomic<bool> ready{false};
    What what = What::kAfterFree;
    bool freed = false;
    uintptr_t user = 0;
    uint32_t size = 0, first = 0, changed = 0;  // first changed byte (from the block's start), how many
    uint8_t was[16] = {}, now[16] = {};         // from the 16-byte line the first one lies in
    uint32_t shown = 0;                         // how many of those bytes are known
    uint32_t alloc_stack = 0, free_stack = 0, before_stack = 0, caller_stack = 0;
    int64_t seen_ns = 0, good_ns = 0;
};
constexpr size_t kReports = 48;

std::atomic<uintptr_t> g_base{0};
std::atomic<bool> g_on{false};
std::atomic<size_t> g_next_chunk{0};
std::atomic<uint8_t> g_chunk_class[kChunks];  // class + 1, 0 = not handed out
Class g_class[kClasses];
Stack* g_stacks = nullptr;
Report g_reports[kReports];
std::atomic<uint64_t> g_found{0};
size_t g_written = 0;  // g_reports written to the log (g_write_mtx)
pthread_mutex_t g_write_mtx = PTHREAD_MUTEX_INITIALIZER;
std::atomic<int64_t> g_last_check_ns{0};
std::atomic<uint64_t> g_full{0};
LineFn g_line = nullptr;
AddrFn g_addr = nullptr;

// What each thread keeps: whether it is in this module's own work (its allocations go to the system's malloc then) and
// the bounds of its stack. NOT thread_local: the emulated ones of the NDK's default (this library's too until 0.5.82) take
// their memory from malloc, which is this module again: 0.4.99 ran out of stack that way in the first thread made after
// the start. The values lie in the keys themselves, nothing is allocated for them. Made by start(), used only after it.
pthread_key_t g_key_inside, g_key_lo, g_key_hi;
bool inside() { return pthread_getspecific(g_key_inside) != nullptr; }
void set_inside(bool on) { pthread_setspecific(g_key_inside, on ? &g_key_inside : nullptr); }

int64_t now_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec;
}

uint8_t* user_of(Slot* s) { return reinterpret_cast<uint8_t*>(s + 1); }
Slot* slot_at(uint32_t unit_plus_1) {
    return reinterpret_cast<Slot*>(g_base.load(std::memory_order_relaxed) + (size_t{unit_plus_1} - 1) * kUnit);
}
uint32_t unit_of(const Slot* s) {
    return static_cast<uint32_t>((reinterpret_cast<uintptr_t>(s) - g_base.load(std::memory_order_relaxed)) / kUnit) + 1;
}
int class_of_addr(uintptr_t a) {
    const size_t c = (a - g_base.load(std::memory_order_relaxed)) / kChunk;
    return static_cast<int>(g_chunk_class[c].load(std::memory_order_acquire)) - 1;
}
uint64_t front_of(const Slot* s) { return kFront ^ reinterpret_cast<uintptr_t>(s); }

// The call stack above `frame`, kept once per distinct stack. Follows the frame pointers as long as they stay on this
// thread's stack (a game's own fibre stacks give one address).
uint32_t stack_id(const void* frame) {
    if (!frame || !g_stacks) return 0;
    uintptr_t stack_lo = reinterpret_cast<uintptr_t>(pthread_getspecific(g_key_lo));
    uintptr_t stack_hi = reinterpret_cast<uintptr_t>(pthread_getspecific(g_key_hi));
    if (stack_hi == 0) {
        stack_hi = 1;
        pthread_attr_t at;
        if (pthread_getattr_np(pthread_self(), &at) == 0) {
            void* lo = nullptr;
            size_t n = 0;
            if (pthread_attr_getstack(&at, &lo, &n) == 0 && lo && n) {
                stack_lo = reinterpret_cast<uintptr_t>(lo);
                stack_hi = stack_lo + n;
            }
            pthread_attr_destroy(&at);
        }
        pthread_setspecific(g_key_lo, reinterpret_cast<void*>(stack_lo));
        pthread_setspecific(g_key_hi, reinterpret_cast<void*>(stack_hi));
    }
    uintptr_t pc[kDepth];
    uint32_t n = 0;
    uintptr_t fp = reinterpret_cast<uintptr_t>(frame);
    uint64_t h = 0xcbf29ce484222325ULL;
#if defined(__aarch64__)
    // A signed return address (libc++'s operator new, the system's libraries) differs with the stack pointer: without
    // its signature the same stack is the same entry.
    const uintptr_t code_mask = (fp < (uintptr_t{1} << 39) ? uintptr_t{1} << 39 : uintptr_t{1} << 48) - 1;
#else
    const uintptr_t code_mask = ~uintptr_t{0};
#endif
    while (n < kDepth && (fp & 7) == 0) {
        const bool on_stack = fp >= stack_lo && fp + 16 <= stack_hi;
        if (!on_stack && n > 0) break;
        const auto* rec = reinterpret_cast<const uintptr_t*>(fp);  // the first one is the caller's own live frame
        if (rec[1] == 0) break;
        pc[n] = rec[1] & code_mask;
        h = (h ^ pc[n++]) * 0x100000001b3ULL;
        if (!on_stack || rec[0] <= fp) break;
        fp = rec[0];
    }
    if (n == 0) return 0;
    h ^= h >> 29;
    if (h == 0) h = 1;
    for (size_t probe = 0; probe < 24; ++probe) {
        const size_t i = (h + probe) & (kStacks - 1);
        Stack& s = g_stacks[i];
        uint64_t have = s.hash.load(std::memory_order_acquire);
        if (have == 0 && s.hash.compare_exchange_strong(have, h, std::memory_order_acq_rel)) {
            s.n = n;
            std::memcpy(s.pc, pc, n * sizeof(pc[0]));
            s.ready.store(1, std::memory_order_release);
            return static_cast<uint32_t>(i) + 1;
        }
        if (have == h) return static_cast<uint32_t>(i) + 1;
    }
    return 0;
}

// The block before this one in its chunk: the usual writer of a damaged front.
Slot* slot_before(const Slot* s, int cls) {
    const uintptr_t a = reinterpret_cast<uintptr_t>(s), base = g_base.load(std::memory_order_relaxed);
    const uintptr_t chunk = base + (a - base) / kChunk * kChunk;
    return a >= chunk + slot_bytes(cls) ? reinterpret_cast<Slot*>(a - slot_bytes(cls)) : nullptr;
}

void note(What what, Slot* s, int cls, uint32_t first, uint32_t changed, const uint8_t* was, const uint8_t* now,
          uint32_t shown, uint32_t caller) {
    const uint64_t i = g_found.fetch_add(1, std::memory_order_acq_rel);
    if (i >= kReports) return;
    Report& r = g_reports[i];
    r.what = what;
    r.freed = s->state == kFreed;
    r.user = reinterpret_cast<uintptr_t>(user_of(s));
    r.size = s->size;
    r.first = first;
    r.changed = changed;
    r.shown = std::min<uint32_t>(shown, sizeof(r.was));
    if (was) std::memcpy(r.was, was, r.shown);
    if (now) std::memcpy(r.now, now, r.shown);
    r.alloc_stack = s->alloc_stack;
    r.free_stack = s->state == kFreed ? s->free_stack : 0;
    const Slot* b = slot_before(s, cls);
    r.before_stack = what == What::kBeforeStart && b && b->magic == kMagic ? b->alloc_stack : 0;
    r.caller_stack = caller;
    r.seen_ns = now_ns();
    r.good_ns = g_last_check_ns.load(std::memory_order_relaxed);
    r.ready.store(true, std::memory_order_release);
}

// Compares [have, have + n) with `want` (null: kTailByte everywhere), notes a difference and takes the bytes as they
// are now, so it is told once. `at`: offset of the range from the block's start.
void compare(What what, Slot* s, int cls, uint8_t* have, uint8_t* want, size_t n, uint32_t at) {
    if (want ? std::memcmp(have, want, n) == 0 : false) return;
    size_t first = n;
    uint32_t changed = 0;
    for (size_t i = 0; i < n; ++i) {
        if (have[i] == (want ? want[i] : kTailByte)) continue;
        if (first == n) first = i;
        ++changed;
    }
    if (changed == 0) return;
    const size_t line = want ? first / 16 * 16 : first;
    uint8_t was[16] = {};
    const size_t shown = std::min<size_t>(sizeof(was), n - line);
    for (size_t i = 0; i < shown; ++i) was[i] = want ? want[line + i] : kTailByte;
    note(what, s, cls, at + static_cast<uint32_t>(first), changed, was, have + line, static_cast<uint32_t>(shown), 0);
    if (want) {
        std::memcpy(want, have, n);
    } else {
        std::memset(have, kTailByte, n);
    }
}

// One block (its class's lock held). false: its own record is damaged, the block is left alone from now on.
bool check_slot(Slot* s, int cls) {
    if (s->magic != kMagic || (s->state != kLive && s->state != kFreed) || s->size > room_of(cls)) {
        if (s->magic != 0 && s->magic != ~kMagic) {  // 0: not handed out yet
            note(What::kHeader, s, cls, 0, 0, nullptr, nullptr, 0, 0);
            s->magic = ~kMagic;
        }
        return false;
    }
    if (s->front != front_of(s)) {
        const uint64_t want = front_of(s);
        note(What::kBeforeStart, s, cls, 0, 0, reinterpret_cast<const uint8_t*>(&want),
             reinterpret_cast<const uint8_t*>(&s->front), 8, 0);
        s->front = want;
    }
    uint8_t* u = user_of(s);
    const size_t room = room_of(cls);
    compare(What::kPastEnd, s, cls, u + s->size, nullptr, room + kTail - s->size, s->size);
    if (s->state == kFreed && s->size) compare(What::kAfterFree, s, cls, u, u + room + kTail, s->size, 0);
    return true;
}

// Every block; `wait` false (the crash handler): classes whose lock is held are left out.
void check_all(bool wait) {
    const uintptr_t base = g_base.load(std::memory_order_relaxed);
    const int64_t begun = now_ns();
    const size_t chunks = std::min(g_next_chunk.load(std::memory_order_acquire), kChunks);
    for (size_t c = 0; c < chunks; ++c) {
        const int cls = static_cast<int>(g_chunk_class[c].load(std::memory_order_acquire)) - 1;
        if (cls < 0) continue;
        Class& k = g_class[cls];
        if (wait) {
            pthread_mutex_lock(&k.mtx);
        } else if (pthread_mutex_trylock(&k.mtx) != 0) {
            continue;
        }
        const uintptr_t chunk = base + c * kChunk;
        uintptr_t end = chunk + kChunk / slot_bytes(cls) * slot_bytes(cls);
        if (k.carve > chunk && k.carve <= end) end = k.carve;
        for (uintptr_t a = chunk; a + slot_bytes(cls) <= end; a += slot_bytes(cls)) {
            check_slot(reinterpret_cast<Slot*>(a), cls);
        }
        pthread_mutex_unlock(&k.mtx);
    }
    g_last_check_ns.store(begun, std::memory_order_relaxed);
}

void write_stack(uint32_t id, const char* title) {
    if (id == 0 || id > kStacks || !g_line || !g_addr) return;
    const Stack& s = g_stacks[id - 1];
    if (!s.ready.load(std::memory_order_acquire)) return;
    g_line(title);
    for (uint32_t i = 0; i < s.n && i < kDepth; ++i) g_addr(s.pc[i], "    ");
}

void hex(char* out, size_t cap, const uint8_t* b, uint32_t n) {
    size_t k = 0;
    if (cap) out[0] = '\0';
    for (uint32_t i = 0; i < n && k + 4 < cap; ++i) {
        k += static_cast<size_t>(std::snprintf(out + k, cap - k, i ? " %02x" : "%02x", b[i]));
    }
}

void write_report(const Report& r, size_t number) {
    static const char* const kWhat[] = {"written after it was freed", "written past its end", "written before its start",
                                        "freed a second time", "its record in the heap check was overwritten"};
    char l[420], was[52], now[52];
    hex(was, sizeof(was), r.was, r.shown);
    hex(now, sizeof(now), r.now, r.shown);
    int n = std::snprintf(l, sizeof(l), "\n[HEAP CHECK #%zu] a %u-byte %s block at 0x%llx: %s", number, r.size,
                          r.freed ? "freed" : "live", static_cast<unsigned long long>(r.user),
                          kWhat[static_cast<size_t>(r.what)]);
    if (r.changed) {
        n += std::snprintf(l + n, sizeof(l) - static_cast<size_t>(n), ", %u byte(s) from +%u", r.changed, r.first);
    }
    if (r.shown) {
        n += std::snprintf(l + n, sizeof(l) - static_cast<size_t>(n), "\n  was %s\n  now %s", was, now);
    }
    std::snprintf(l + n, sizeof(l) - static_cast<size_t>(n), "\n  seen at %.3f s, still sound at %.3f s (uptime clock)\n",
                  static_cast<double>(r.seen_ns) / 1e9, static_cast<double>(r.good_ns) / 1e9);
    g_line(l);
    write_stack(r.alloc_stack, "  allocated by:\n");
    write_stack(r.free_stack, "  freed by:\n");
    write_stack(r.caller_stack, "  freed again by:\n");
    write_stack(r.before_stack, "  the block right before it was allocated by:\n");
}

void write_reports() {  // g_write_mtx held
    const size_t have = static_cast<size_t>(std::min<uint64_t>(g_found.load(std::memory_order_acquire), kReports));
    while (g_written < have && g_reports[g_written].ready.load(std::memory_order_acquire)) {
        write_report(g_reports[g_written], g_written + 1);
        ++g_written;
    }
}

void* check_thread(void*) {
    set_inside(true);
#if defined(__linux__)
    pthread_setname_np(pthread_self(), "mlr-heap-check");
#endif
    int64_t told_ns = now_ns();
    for (;;) {
        ::usleep(400'000);
        const uint64_t found = check();
        const int64_t now = now_ns();
        if (now - told_ns < 30'000'000'000) continue;
        told_ns = now;
        uint64_t live = 0, kept = 0;
        for (Class& k : g_class) {
            pthread_mutex_lock(&k.mtx);
            live += k.live;
            kept += k.kept;
            pthread_mutex_unlock(&k.mtx);
        }
        char l[220];
        std::snprintf(l, sizeof(l), "[HEAP CHECK] %llu small blocks in use, %llu freed ones watched, %zu MiB; damaged so "
                      "far: %llu; allocations that found the check's memory full: %llu\n",
                      static_cast<unsigned long long>(live), static_cast<unsigned long long>(kept),
                      std::min(g_next_chunk.load(std::memory_order_relaxed), kChunks) * kChunk >> 20,
                      static_cast<unsigned long long>(found),
                      static_cast<unsigned long long>(g_full.load(std::memory_order_relaxed)));
        g_line(l);
    }
    return nullptr;
}

struct Inside {
    const bool before = inside();
    Inside() { set_inside(true); }
    ~Inside() { set_inside(before); }
};

}  // namespace

bool on() { return g_on.load(std::memory_order_relaxed); }

bool owns(const void* p) {
    const uintptr_t base = g_base.load(std::memory_order_relaxed);
    return base != 0 && reinterpret_cast<uintptr_t>(p) - base < kArena;
}

bool start(LineFn line, AddrFn addr, bool thread) {
    if (on()) return true;
    static const bool s_keys = pthread_key_create(&g_key_inside, nullptr) == 0 &&
                               pthread_key_create(&g_key_lo, nullptr) == 0 && pthread_key_create(&g_key_hi, nullptr) == 0;
    if (!s_keys) return false;
    Inside in;
    void* st = mmap(nullptr, kStacks * sizeof(Stack), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE,
                    -1, 0);
    void* m = mmap(nullptr, kArena, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (st == MAP_FAILED || m == MAP_FAILED) {
        if (st != MAP_FAILED) munmap(st, kStacks * sizeof(Stack));
        if (m != MAP_FAILED) munmap(m, kArena);
        return false;
    }
    g_stacks = static_cast<Stack*>(st);  // all zero: Stack's initial state
    g_line = line;
    g_addr = addr;
    g_last_check_ns.store(now_ns(), std::memory_order_relaxed);
    g_base.store(reinterpret_cast<uintptr_t>(m), std::memory_order_release);
    g_on.store(true, std::memory_order_release);
    if (thread) {
        pthread_t t;
        if (pthread_create(&t, nullptr, &check_thread, nullptr) == 0) pthread_detach(t);
    }
    return true;
}

void* alloc(size_t size, const void* frame) {
    if (size > kMostBytes || !g_on.load(std::memory_order_acquire) || inside()) return nullptr;
    Inside in;
    const int cls = size == 0 ? 0 : static_cast<int>((size - 1) / kUnit);
    const size_t bytes = slot_bytes(cls);
    const uint32_t stack = stack_id(frame);
    Class& k = g_class[cls];
    pthread_mutex_lock(&k.mtx);
    Slot* s = nullptr;
    while (!s && k.kept * bytes > kKeepPerClass) {  // the oldest freed block, checked once more
        Slot* old = slot_at(k.head);
        const uint32_t next = old->next;
        const bool sound = check_slot(old, cls) && old->state == kFreed;
        --k.kept;
        if (next == 0 || k.kept == 0) {
            k.head = k.tail = 0;
            k.kept = 0;
        } else {
            k.head = next;
        }
        if (sound) s = old;
    }
    if (!s) {
        if (k.carve + bytes > k.carve_end) {
            const size_t c = g_next_chunk.load(std::memory_order_relaxed) < kChunks
                                 ? g_next_chunk.fetch_add(1, std::memory_order_acq_rel) : kChunks;
            if (c >= kChunks) {
                pthread_mutex_unlock(&k.mtx);
                g_full.fetch_add(1, std::memory_order_relaxed);
                return nullptr;
            }
            k.carve = g_base.load(std::memory_order_relaxed) + c * kChunk;
            k.carve_end = k.carve + kChunk;
            g_chunk_class[c].store(static_cast<uint8_t>(cls + 1), std::memory_order_release);
        }
        s = reinterpret_cast<Slot*>(k.carve);
        k.carve += bytes;
    }
    s->magic = kMagic;
    s->size = static_cast<uint32_t>(size);
    s->alloc_stack = stack;
    s->free_stack = 0;
    s->next = 0;
    s->state = kLive;
    s->front = front_of(s);
    uint8_t* u = user_of(s);
    std::memset(u + size, kTailByte, room_of(cls) + kTail - size);
    ++k.live;
    pthread_mutex_unlock(&k.mtx);
    return u;
}

void free(void* p, const void* frame) {
    Inside in;
    const uintptr_t a = reinterpret_cast<uintptr_t>(p);
    const int cls = class_of_addr(a);
    if (cls < 0) return;
    Slot* s = static_cast<Slot*>(p) - 1;
    const uint32_t stack = stack_id(frame);
    Class& k = g_class[cls];
    const int saved_errno = errno;
    pthread_mutex_lock(&k.mtx);
    if (check_slot(s, cls)) {
        if (s->state == kFreed) {
            note(What::kDoubleFree, s, cls, 0, 0, nullptr, nullptr, 0, stack);
        } else {
            uint8_t* u = user_of(s);
            std::memcpy(u + room_of(cls) + kTail, u, s->size);
            s->state = kFreed;
            s->free_stack = stack;
            s->next = 0;
            const uint32_t unit = unit_of(s);
            if (k.tail) slot_at(k.tail)->next = unit;
            else k.head = unit;
            k.tail = unit;
            ++k.kept;
            if (k.live) --k.live;
        }
    }
    pthread_mutex_unlock(&k.mtx);
    errno = saved_errno;
}

size_t size_of(const void* p) {
    const Slot* s = static_cast<const Slot*>(p) - 1;
    return s->magic == kMagic ? s->size : 0;
}

uint64_t check() {
    if (!on()) return 0;
    Inside in;
    check_all(true);
    pthread_mutex_lock(&g_write_mtx);
    if (g_line) write_reports();
    pthread_mutex_unlock(&g_write_mtx);
    return g_found.load(std::memory_order_acquire);
}

void report_from_crash(const uintptr_t* values, int count) {
    if (!on() || !g_line) return;
    Inside in;
    check_all(false);
    if (pthread_mutex_trylock(&g_write_mtx) == 0) {
        write_reports();
        pthread_mutex_unlock(&g_write_mtx);
    }
    char l[256];
    std::snprintf(l, sizeof(l), "  Heap check (MACHLATOR_HEAP_GUARD): %llu damaged block(s) found in this run%s\n",
                  static_cast<unsigned long long>(g_found.load(std::memory_order_acquire)),
                  g_found.load(std::memory_order_acquire) ? "" : " - no small block of the runtime or the game was written by a stranger");
    g_line(l);
    const uintptr_t base = g_base.load(std::memory_order_relaxed);
    uintptr_t told[4] = {};
    int n_told = 0;
    for (int i = 0; i < count && n_told < 4; ++i) {
        if (values[i] - base >= kArena) continue;
        const int cls = class_of_addr(values[i]);
        if (cls < 0) continue;
        const uintptr_t chunk = base + (values[i] - base) / kChunk * kChunk;
        const uintptr_t at = chunk + (values[i] - chunk) / slot_bytes(cls) * slot_bytes(cls);
        if (at + slot_bytes(cls) > chunk + kChunk || std::find(told, told + n_told, at) != told + n_told) continue;
        const Slot* s = reinterpret_cast<const Slot*>(at);
        if (s->magic != kMagic) continue;
        told[n_told++] = at;
        std::snprintf(l, sizeof(l), "  0x%llx lies at %+lld of a %s %u-byte block\n", static_cast<unsigned long long>(values[i]),
                      static_cast<long long>(values[i] - at) - static_cast<long long>(sizeof(Slot)),
                      s->state == kFreed ? "FREED" : "live", s->size);
        g_line(l);
        write_stack(s->alloc_stack, "  allocated by:\n");
        if (s->state == kFreed) write_stack(s->free_stack, "  freed by:\n");
    }
}

}  // namespace machlator::core::heap_guard

// --- The runtime's calls of the system's malloc (the linker's --wrap: tools/build_apk.py, android-app/CMakeLists.txt) ----
// Also what the game gets as malloc, free and the rest: its symbol table takes these functions' addresses. A block of the
// arena never reaches the system's allocator: getline is the one call that would reallocate the caller's block itself.
#if defined(__ANDROID__) || defined(MLR_HEAP_GUARD_WRAP)
namespace hg = machlator::core::heap_guard;
extern "C" {
void* __real_malloc(size_t);
void* __real_calloc(size_t, size_t);
void* __real_realloc(void*, size_t);
void __real_free(void*);
int __real_posix_memalign(void**, size_t, size_t);
size_t __real_malloc_usable_size(const void*);
ssize_t __real_getline(char**, size_t*, FILE*);

#define MLR_WRAP __attribute__((noinline, visibility("hidden")))

namespace {
struct System {
    static void* malloc(size_t n) { return __real_malloc(n); }
    static void* calloc(size_t a, size_t b) { return __real_calloc(a, b); }
    static void* realloc(void* p, size_t n) { return __real_realloc(p, n); }
    static void free(void* p) { __real_free(p); }
    static void* aligned(size_t n) {
        void* p = nullptr;
        return __real_posix_memalign(&p, 16, n) == 0 ? p : nullptr;
    }
};
}  // namespace
namespace mac = machlator::core::mac_blocks;

MLR_WRAP void* __wrap_malloc(size_t n) {
    if (hg::on()) {
        if (void* p = hg::alloc(n, __builtin_frame_address(0))) return p;
    }
    return mac::make<System>(n);
}
MLR_WRAP void* __wrap_calloc(size_t a, size_t b) {
    size_t n = 0;
    if (hg::on() && !__builtin_mul_overflow(a, b, &n)) {
        if (void* p = hg::alloc(n, __builtin_frame_address(0))) return std::memset(p, 0, n);
    }
    return mac::make_zeroed<System>(a, b);
}
MLR_WRAP void __wrap_free(void* p) {
    if (p && hg::owns(p)) {
        hg::free(p, __builtin_frame_address(0));
        return;
    }
    __real_free(p);
}
MLR_WRAP void* __wrap_realloc(void* p, size_t n) {
    if (!p) {
        if (hg::on()) {
            if (void* q = hg::alloc(n, __builtin_frame_address(0))) return q;
        }
        return mac::make<System>(n);
    }
    if (!hg::owns(p)) return mac::resize<System>(p, n);
    if (n == 0) {
        hg::free(p, __builtin_frame_address(0));
        return nullptr;
    }
    void* q = hg::alloc(n, __builtin_frame_address(0));
    if (!q) q = mac::make<System>(n);
    if (!q) return nullptr;
    std::memcpy(q, p, std::min(n, hg::size_of(p)));
    hg::free(p, __builtin_frame_address(0));
    return q;
}
MLR_WRAP int __wrap_posix_memalign(void** out, size_t align, size_t n) {
    if (hg::on() && out && align <= 16 && align >= sizeof(void*) && (align & (align - 1)) == 0) {
        if (void* p = hg::alloc(n, __builtin_frame_address(0))) {
            *out = p;
            return 0;
        }
    }
    return __real_posix_memalign(out, align == sizeof(void*) ? 16 : align, n);
}
MLR_WRAP size_t __wrap_malloc_usable_size(const void* p) {
    return p && hg::owns(p) ? hg::size_of(p) : __real_malloc_usable_size(p);
}
MLR_WRAP ssize_t __wrap_getline(char** line, size_t* cap, FILE* f) {
    if (line && *line && hg::owns(*line)) {
        const size_t n = hg::size_of(*line);
        char* q = static_cast<char*>(__real_malloc(n ? n : 1));
        if (!q) {
            errno = ENOMEM;
            return -1;
        }
        std::memcpy(q, *line, n);
        hg::free(*line, __builtin_frame_address(0));
        *line = q;
        if (cap) *cap = n;
    }
    return __real_getline(line, cap, f);
}
}  // extern "C"

int machlator::core::heap_guard::system_alignment() {
    void* blocks[24];
    uintptr_t all = 0;
    for (size_t i = 0; i < std::size(blocks); ++i) all |= reinterpret_cast<uintptr_t>(blocks[i] = __real_malloc(1 + i % 8));
    for (void* p : blocks) __real_free(p);
    return static_cast<int>(all & (~all + 1));
}
#else
int machlator::core::heap_guard::system_alignment() { return 16; }
#endif
