#include "cold_memory.hpp"
#include "darwin_abi.hpp"
#include "freed_memory.hpp"
#include "map_packer.hpp"

#include <dlfcn.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "../core/heap_census.hpp"
#include "../core/logger.hpp"
#include "../x86/guest.hpp"
#include "../core/memory_fault_hook.hpp"
#include "../loader/lazy_code.hpp"
#include "../objc/objc_runtime.hpp"
#include "../vfs/net_vfs.hpp"
#include "no_stop.hpp"
#include "memory_names.hpp"

#ifndef PR_SET_VMA
#define PR_SET_VMA 0x53564d41
#define PR_SET_VMA_ANON_NAME 0
#endif

namespace machlator::darwin {
namespace {

constexpr const char* kTag = "MLR_MEM";

// Anonymous memory the game maps itself carries this name in /proc/self/smaps ("[anon:mlr_guest]"), so
// darwin_log_memory_owners() can tell the engine's own pools from the runtime's allocations.
constexpr char kGuestVmaName[] = "mlr_guest";

// The anonymous memory the game has mapped, by who in the game mapped it (the "Game mappings" line; 2026-12-19, Assassin's
// Creed Shadows: 1.9 GiB of them at its title screen, 4.2 GiB a minute into loading the world, and nothing said which
// allocator). The key is three return addresses up the stack: engines map through one wrapper, so one address says little.
struct MapCaller {
    uintptr_t pc[3] = {};
    bool operator<(const MapCaller& o) const { return std::lexicographical_compare(pc, pc + 3, o.pc, o.pc + 3); }
};
struct GuestMap {
    size_t len = 0;
    MapCaller by;
};
std::mutex g_guest_map_mtx;                  // a leaf
std::map<uintptr_t, GuestMap> g_guest_maps;  // start -> live range
uint64_t g_guest_mapped = 0, g_guest_unmapped = 0, g_guest_map_calls = 0, g_guest_unmap_calls = 0;  // run

// Small blocks go side by side (map_packer.hpp). MACHLATOR_PACK_MAPS=0: the kernel places every one, as up to 0.5.93.
bool packs_maps() {
    static const bool s_on = [] {
        const char* v = std::getenv("MACHLATOR_PACK_MAPS");
        return !v || std::strcmp(v, "0") != 0;
    }();
    return s_on;
}
MapPacker& map_packer() {
    static auto* const s_packer = new MapPacker;
    return *s_packer;
}

// Up the frame-pointer chain from `fp` (the Apple arm64 ABI keeps frame records); `first` is the innermost address.
MapCaller map_caller(const void* first, uintptr_t fp) {
    MapCaller c;
    c.pc[0] = reinterpret_cast<uintptr_t>(first);
    int n = 1;
    const auto own = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
    if (fp <= own || fp - own > (1ULL << 20)) return c;  // not a frame of this stack
    for (int depth = 0; depth < 8 && n < 3 && fp != 0 && !(fp & 0xF); ++depth) {
        const auto* rec = reinterpret_cast<const uintptr_t*>(fp);
        const uintptr_t next = rec[0], lr = rec[1] & 0x0000FFFFFFFFFFFFULL;
        if (lr != 0 && lr != c.pc[0]) c.pc[n++] = lr;
        if (next <= fp || next - fp > (1ULL << 20)) break;  // frames go up the stack
        fp = next;
    }
    return c;
}

// [start, start + len) is no longer (what it was) mapped: g_guest_map_mtx held.
uint64_t guest_unmap_locked(uintptr_t start, size_t len) {
    const uintptr_t end = start + len;
    uint64_t gone = 0;
    auto it = g_guest_maps.lower_bound(start);
    if (it != g_guest_maps.begin()) {
        auto prev = std::prev(it);
        if (prev->first + prev->second.len > start) it = prev;
    }
    while (it != g_guest_maps.end() && it->first < end) {
        const uintptr_t s = it->first, e = s + it->second.len;
        const MapCaller by = it->second.by;
        gone += std::min(e, end) - std::max(s, start);
        it = g_guest_maps.erase(it);
        if (s < start) g_guest_maps[s] = GuestMap{start - s, by};
        if (e > end) it = g_guest_maps.emplace(end, GuestMap{e - end, by}).first;
    }
    return gone;
}
void note_guest_map(void* p, size_t len, bool anonymous, const MapCaller& by) {
    const size_t pg = static_cast<size_t>(getpagesize());
    len = (len + pg - 1) / pg * pg;
    std::lock_guard lock(g_guest_map_mtx);
    g_guest_unmapped += guest_unmap_locked(reinterpret_cast<uintptr_t>(p), len);  // mapped over with MAP_FIXED
    if (!anonymous) return;
    g_guest_maps[reinterpret_cast<uintptr_t>(p)] = GuestMap{len, by};
    g_guest_mapped += len;
    ++g_guest_map_calls;
}
void note_guest_unmap(void* p, size_t len) {
    const size_t pg = static_cast<size_t>(getpagesize());
    len = (len + pg - 1) / pg * pg;
    {
        std::lock_guard lock(g_guest_map_mtx);
        if (const uint64_t gone = guest_unmap_locked(reinterpret_cast<uintptr_t>(p), len)) {
            g_guest_unmapped += gone;
            ++g_guest_unmap_calls;
        }
    }
    if (packs_maps()) map_packer().unmapped(reinterpret_cast<uintptr_t>(p), len);  // last: the place may be taken at once
}

// madvise() calls of the game by Darwin advice value (0..15): how often and over how many bytes. Shows whether
// the engine hands memory back at all, and which advice values it really uses.
constexpr int kAdviceSlots = 16;
std::atomic<uint64_t> g_madv_calls[kAdviceSlots];
std::atomic<uint64_t> g_madv_bytes[kAdviceSlots];
std::atomic<uint64_t> g_madv_logged{0};  // bit n: advice n (64 = any other value) already named in the log

// Darwin <sys/mman.h> madvise advice values (xnu bsd/sys/mman.h).
constexpr int kDarwinMadvNormal = 0, kDarwinMadvRandom = 1, kDarwinMadvSequential = 2, kDarwinMadvWillNeed = 3,
              kDarwinMadvDontNeed = 4, kDarwinMadvFree = 5, kDarwinMadvZeroWiredPages = 6,
              kDarwinMadvFreeReusable = 7, kDarwinMadvFreeReuse = 8, kDarwinMadvCanReuse = 9, kDarwinMadvPageout = 10,
              kDarwinMadvZero = 11;

// Linux values newer than some headers.
#ifndef MADV_FREE
#define MADV_FREE 8
#endif
#ifndef MADV_COLD
#define MADV_COLD 20
#endif
#ifndef MADV_PAGEOUT
#define MADV_PAGEOUT 21
#endif

// Darwin mmap() flags beyond those in darwin_abi.hpp (xnu bsd/sys/mman.h).
constexpr int kDarwinMapRename = 0x0020, kDarwinMapNoReserve = 0x0040, kDarwinMapNoExtend = 0x0100,
              kDarwinMapHasSemaphore = 0x0200, kDarwinMapNoCache = 0x0400, kDarwinMapResilientCodesign = 0x2000,
              kDarwinMapResilientMedia = 0x4000, kDarwinMap32Bit = 0x8000, kDarwinMapTranslatedAllowExecute = 0x20000,
              kDarwinMapUnix03 = 0x40000, kDarwinMapTpro = 0x80000;
std::atomic<uint32_t> g_mmap_flags_logged{0};  // flag bits already named in the log

const char* darwin_mmap_flag_name(int bit) {
    switch (bit) {
        case kDarwinMapRename: return "MAP_RENAME";
        case kDarwinMapNoExtend: return "MAP_NOEXTEND";
        case kDarwinMapHasSemaphore: return "MAP_HASSEMAPHORE";
        case kDarwinMapNoCache: return "MAP_NOCACHE";
        case kDarwinMapResilientCodesign: return "MAP_RESILIENT_CODESIGN";
        case kDarwinMapResilientMedia: return "MAP_RESILIENT_MEDIA";
        case kDarwinMap32Bit: return "MAP_32BIT";
        case kDarwinMapTranslatedAllowExecute: return "MAP_TRANSLATED_ALLOW_EXECUTE";
        case kDarwinMapUnix03: return "MAP_UNIX03";
        case kDarwinMapTpro: return "MAP_TPRO";
        default: return "unknown";
    }
}

// Shared, private, fixed, anonymous and no-reserve have Linux equivalents; MAP_JIT is handled by darwin_mmap. Any
// other bit (hints such as MAP_NOCACHE, or flags Linux has no counterpart for) is dropped and named in the log once.
int mmap_flags_darwin_to_linux(int dflags, void* addr, size_t len) {
    int lflags = 0;
    if (dflags & kDarwinMapShared) lflags |= MAP_SHARED;
    if (dflags & kDarwinMapPrivate) lflags |= MAP_PRIVATE;
    if (dflags & kDarwinMapFixed) lflags |= MAP_FIXED;
    if (dflags & kDarwinMapAnon) lflags |= MAP_ANONYMOUS;
    if (dflags & kDarwinMapNoReserve) lflags |= MAP_NORESERVE;
    const uint32_t dropped = static_cast<uint32_t>(dflags) & ~static_cast<uint32_t>(
        kDarwinMapShared | kDarwinMapPrivate | kDarwinMapFixed | kDarwinMapAnon | kDarwinMapNoReserve | kDarwinMapJit);
    for (uint32_t rest = dropped; rest != 0; rest &= rest - 1) {
        const uint32_t bit = rest & (~rest + 1);
        if (g_mmap_flags_logged.fetch_or(bit, std::memory_order_relaxed) & bit) continue;
        MLR_LOGW(kTag, "mmap flag 0x%x (%s) has no Linux counterpart and is dropped (first seen: addr=%p len=%zu, "
                 "flags=0x%x); logged once", bit, darwin_mmap_flag_name(static_cast<int>(bit)), addr, len, dflags);
    }
    return lflags;
}

void log_advice_once(int advice, const char* what, void* addr, size_t len) {
    const uint64_t bit = uint64_t{1} << (advice >= 0 && advice < 63 ? advice : 63);
    if (g_madv_logged.fetch_or(bit, std::memory_order_relaxed) & bit) return;
    MLR_LOGW(kTag, "madvise(%p, %zu, Darwin advice %d): %s; logged once", addr, len, advice, what);
}

// MADV_ZERO: the range reads as zeros afterwards. Whole pages inside it are dropped (MADV_DONTNEED gives
// zero-filled pages on the next touch for the private anonymous memory the game's allocators use, without
// committing them); the partial pages at the two ends are cleared in place.
int madvise_zero(void* addr, size_t len) {
    const auto page = static_cast<uintptr_t>(getpagesize());
    const auto start = reinterpret_cast<uintptr_t>(addr);
    const uintptr_t end = start + len;
    const uintptr_t inner_lo = (start + page - 1) & ~(page - 1);
    const uintptr_t inner_hi = end & ~(page - 1);
    if (inner_lo >= inner_hi || core::pages_must_stay(addr, len)) {
        std::memset(addr, 0, len);
        return 0;
    }
    if (::madvise(reinterpret_cast<void*>(inner_lo), inner_hi - inner_lo, MADV_DONTNEED) != 0) return -1;
    cold::forget(reinterpret_cast<void*>(inner_lo), inner_hi - inner_lo);
    std::memset(addr, 0, inner_lo - start);
    std::memset(reinterpret_cast<void*>(inner_hi), 0, end - inner_hi);
    return 0;
}

}  // namespace

// The low 4 GiB are __PAGEZERO in every macOS arm64 process: a game never owns memory there. On Android it holds the
// Java heap and the boot image of this very process (ART). 0.1.59: Stray's second start (log 151412, 0.1.58) died in
// ART's GC on a corrupted heap reference ("GC tried to mark invalid reference 0xa912ffd0"); a fixed mapping, unmapping
// or protection change from the game in that range would do exactly that, so they are refused and logged.
constexpr uintptr_t kLowEnd = uintptr_t{1} << 32;

// An Intel program may be linked with a __PAGEZERO of a few pages (-pagezero_size 10000) and then owns the low addresses as
// well. LuaJIT for x86-64 cannot do without: it names its objects by 32-bit numbers and tries low addresses until mmap
// gives one. Deponia got none, had no Lua state and went on with a null one (0.6.63). Such a program gets what is free
// there: found in the kernel's list of mappings, taken with MAP_FIXED_NOREPLACE, so that nothing of the phone's own
// (Java's heap and boot image) is ever replaced; and it may change and give back only what it got this way.
namespace low_memory {
static std::atomic<uintptr_t> g_from{0};  // the first address the program may have; 0 = none
static std::mutex g_mtx;                  // leaf, taken under a NoStop
static std::map<uintptr_t, uintptr_t> g_owned;  // [begin, end), apart from each other

static uintptr_t page_up(uintptr_t a) {
    const auto ps = static_cast<uintptr_t>(getpagesize());
    return (a + ps - 1) & ~(ps - 1);
}
static uintptr_t from() { return g_from.load(std::memory_order_acquire); }

static bool owns(uintptr_t lo, uintptr_t hi) {
    if (!from()) return false;
    std::lock_guard lock(g_mtx);
    auto it = g_owned.upper_bound(lo);
    if (it == g_owned.begin()) return false;
    --it;
    return lo >= it->first && page_up(hi) <= it->second;
}
static void add(uintptr_t lo, uintptr_t hi) {
    std::lock_guard lock(g_mtx);
    auto after = g_owned.lower_bound(lo);
    if (after != g_owned.end() && after->first == hi) {
        hi = after->second;
        after = g_owned.erase(after);
    }
    if (after != g_owned.begin()) {
        if (auto before = std::prev(after); before->second == lo) {
            before->second = hi;
            return;
        }
    }
    g_owned.emplace_hint(after, lo, hi);
}
static void remove(uintptr_t lo, uintptr_t hi) {  // inside one range: owns() said so
    std::lock_guard lock(g_mtx);
    auto it = g_owned.upper_bound(lo);
    if (it == g_owned.begin()) return;
    --it;
    const uintptr_t end = it->second;
    if (it->first == lo) g_owned.erase(it);
    else it->second = lo;
    if (hi < end) g_owned.emplace(hi, end);
}

// The first `len` free bytes at or above `at`, below 4 GiB; 0 = none. Allocates nothing.
static uintptr_t find_free(uintptr_t at, size_t len) {
    const int fd = ::open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    uintptr_t candidate = page_up(at), number = 0, begin = 0, found = 0;
    int field = 0;  // 0: the begin of a mapping, 1: its end, 2: the rest of the line
    bool done = false;
    char buf[4096];
    while (!done) {
        const ssize_t r = ::read(fd, buf, sizeof(buf));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        for (ssize_t i = 0; i < r && !done; ++i) {
            const char c = buf[i];
            if (c == '\n') {
                field = 0;
                number = 0;
            } else if (field == 2) {
                continue;
            } else if (field == 0 && c == '-') {
                begin = number;
                number = 0;
                field = 1;
                if (begin >= candidate && begin - candidate >= len) {
                    found = candidate;
                    done = true;
                } else if (begin >= kLowEnd) {
                    done = true;
                }
            } else if (field == 1 && c == ' ') {
                candidate = std::max(candidate, page_up(number));
                field = 2;
            } else {
                number = number * 16 + static_cast<uintptr_t>(c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10);
            }
        }
    }
    ::close(fd);
    return found && found + len <= kLowEnd ? found : 0;
}

// `fixed`: there or nowhere. Otherwise from the wished address upwards, as on a Mac.
static void* map(void* wish, size_t len, int prot, int lflags, int fd, off_t offset, bool fixed) {
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
    const uintptr_t first = from();
    if (!first || len == 0 || len > kLowEnd) return MAP_FAILED;
    lflags = (lflags & ~MAP_FIXED) | MAP_FIXED_NOREPLACE;
    const auto wished = reinterpret_cast<uintptr_t>(wish);
    if (fixed && (wished < first || wished + len > kLowEnd)) return MAP_FAILED;
    uintptr_t at = fixed ? wished : page_up(std::max(wished, first));
    for (int tries = 0; tries < 16; ++tries) {
        if (!fixed && (at = find_free(at, len)) == 0) return MAP_FAILED;
        void* p = ::mmap(reinterpret_cast<void*>(at), len, prot, lflags, fd, offset);
        if (p == reinterpret_cast<void*>(at)) {
            add(at, page_up(at + len));
            static std::atomic<uint32_t> s_n{0};
            if (const uint32_t n = s_n.fetch_add(1, std::memory_order_relaxed); n < 4) {
                MLR_LOGI(kTag, "mmap(addr=%p, len=%zu) below 4 GiB for the program: %p", wish, len, p);
            }
            return p;
        }
        if (p != MAP_FAILED) ::munmap(p, len);  // a kernel older than 4.17 takes the address for a wish
        if (fixed || (p == MAP_FAILED && errno != EEXIST && errno != EPERM)) return MAP_FAILED;
        at += static_cast<uintptr_t>(getpagesize());  // taken by another thread in the meantime, or not for programs
    }
    return MAP_FAILED;
}
}  // namespace low_memory

void allow_low_memory(uint64_t page_zero) {
    if (page_zero >= kLowEnd) return;
    low_memory::g_from.store(std::max<uintptr_t>(static_cast<uintptr_t>(page_zero), 0x10000), std::memory_order_release);
    MLR_LOGI(kTag, "The program's __PAGEZERO is 0x%llx bytes: it may have memory below 4 GiB",
             static_cast<unsigned long long>(page_zero));
}

// Whether a call of the program's is about addresses there that are not its own.
static bool in_art_low_range(const void* addr, size_t len) {
    const auto a = reinterpret_cast<uintptr_t>(addr);
    return a < kLowEnd && len > 0 && !low_memory::owns(a, a + len);
}

// The caller of the refused call, one frame up: the runtime is built with frame pointers (-fno-omit-frame-pointer), which
// is what makes a level above 0 usable here.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wframe-address"
static void log_low_range_refused(const char* fn, const void* addr, size_t len) {
    static std::atomic<uint32_t> s_n{0};
    if (s_n.fetch_add(1, std::memory_order_relaxed) < 16) {
        MLR_LOGW(kTag, "%s(%p, len=0x%zx) refused: below 4 GiB (Darwin __PAGEZERO; on Android the Java heap of this "
                 "process), caller=%p", fn, addr, len, __builtin_return_address(1));
    }
}
#pragma clang diagnostic pop

// --- MAP_JIT memory ------------------------------------------------------------------------------------------------
// On macOS arm64 a MAP_JIT mapping is RWX in the page tables, and pthread_jit_write_protect_np switches, per THREAD,
// whether that thread may write it or execute it (APRR). A JIT (Mono's: mono_valloc with MONO_MMAP_JIT, then
// pthread_jit_write_protect_np(0) around each code write, sys_icache_invalidate after it) writes code on one thread
// while every other thread keeps executing code in the same pages. A process-wide mprotect cannot model a per-thread
// permission: flipping the pages to RW for the writer makes every other thread fault in JIT code. Until 0.1.95 MAP_JIT
// RWX was mapped RW only and nothing ever made it executable: the first call into JIT code would fault (Songs of
// Conquest, Unity Mono: mmap(len 65536, MAP_JIT, RWX) from libmonobdwgc, then pthread_jit_write_protect_np unresolved).
// So the mapping is made RWX, as the kernel shows it on a Mac (an Android app may map anonymous RWX memory: the same
// SELinux execmem right the runtime's own trampolines use); the per-thread switch is recorded and logged, and is the
// guest's discipline as on a Mac. Only memory the guest mapped with MAP_JIT gets this; any other RWX request is still
// refused as on macOS (above). Should the kernel refuse RWX, the mapping is RW and the switch flips every JIT region
// between RW and RX (process-wide: logged as a degraded mode).
namespace {
struct JitRegion {
    std::atomic<uintptr_t> start{0};  // 0 = free slot
    std::atomic<uintptr_t> end{0};
    std::atomic<bool> rwx_active{false};  // true once committed RWX (so toggle mode does not unguard PROT_NONE reserves)
    bool part = false;  // a committed stretch of a reservation that has its own entry (g_jit_mtx); not counted in bytes
};
constexpr int kMaxJitRegions = 1024;
JitRegion g_jit_regions[kMaxJitRegions];
std::mutex g_jit_mtx;
std::atomic<bool> g_jit_toggle_mode{false};     // RWX refused: regions are flipped between RW and RX
std::atomic<uint64_t> g_jit_bytes{0};
std::atomic<uint32_t> g_jit_maps{0};
std::atomic<uint64_t> g_jit_switches{0};
thread_local bool t_jit_write_protected = true;  // macOS: a thread starts with MAP_JIT memory executable

void jit_region_add_locked(uintptr_t start, size_t len, bool rwx_active, bool part) {
    for (auto& r : g_jit_regions) {
        if (r.start.load(std::memory_order_relaxed) == 0) {
            r.end.store(start + len, std::memory_order_relaxed);
            r.rwx_active.store(rwx_active, std::memory_order_relaxed);
            r.part = part;
            r.start.store(start, std::memory_order_release);
            return;
        }
    }
    MLR_LOGW(kTag, "MAP_JIT region table full (%d): %#lx + 0x%zx is not tracked (fault dispatch to the guest's "
             "handler will not see it)", kMaxJitRegions, static_cast<unsigned long>(start), len);
}

void jit_region_add(uintptr_t start, size_t len, bool rwx_active) {
    std::lock_guard lock(g_jit_mtx);
    jit_region_add_locked(start, len, rwx_active, false);
}

// mprotect made [start, start + len) RWX: an active entry for it, if it is part of a reservation. One entry per
// stretch: HotSpot commits its code cache in many small steps, and an entry for each filled the table.
void jit_region_commit(uintptr_t start, size_t len) {
    uintptr_t end = start + len;
    std::lock_guard lock(g_jit_mtx);
    bool reserved = false;
    for (auto& r : g_jit_regions) {
        const uintptr_t rs = r.start.load(std::memory_order_relaxed), re = r.end.load(std::memory_order_relaxed);
        if (rs == 0 || start < rs || end > re) continue;
        if (r.rwx_active.load(std::memory_order_relaxed)) return;  // known already
        reserved = true;
    }
    if (!reserved) return;
    JitRegion* kept = nullptr;
    for (auto& r : g_jit_regions) {
        const uintptr_t rs = r.start.load(std::memory_order_relaxed), re = r.end.load(std::memory_order_relaxed);
        if (rs == 0 || !r.part || re < start || rs > end) continue;  // not touching it
        start = std::min(start, rs);
        end = std::max(end, re);
        if (kept) r.start.store(0, std::memory_order_release);
        else kept = &r;
    }
    if (!kept) {
        jit_region_add_locked(start, end - start, true, true);
        return;
    }
    kept->end.store(end, std::memory_order_relaxed);
    kept->start.store(start, std::memory_order_release);
}

// munmap of [start, start + len): regions inside it are forgotten, a region cut at one end is shortened. A hole in the
// middle of a region keeps the region whole (it only widens what counts as JIT code).
void jit_region_remove(uintptr_t start, size_t len) {
    const uintptr_t end = start + len;
    std::lock_guard lock(g_jit_mtx);
    for (auto& r : g_jit_regions) {
        const uintptr_t rs = r.start.load(std::memory_order_relaxed);
        if (rs == 0) continue;
        const uintptr_t re = r.end.load(std::memory_order_relaxed);
        if (end <= rs || start >= re) continue;
        if (start <= rs && end >= re) {
            r.start.store(0, std::memory_order_release);
            if (!r.part) g_jit_bytes.fetch_sub(re - rs, std::memory_order_relaxed);
        } else if (start <= rs) {
            r.start.store(end, std::memory_order_release);
            if (!r.part) g_jit_bytes.fetch_sub(end - rs, std::memory_order_relaxed);
        } else if (end >= re) {
            r.end.store(start, std::memory_order_release);
            if (!r.part) g_jit_bytes.fetch_sub(re - start, std::memory_order_relaxed);
        }
    }
}

void jit_regions_protect(int prot) {
    std::lock_guard lock(g_jit_mtx);
    for (auto& r : g_jit_regions) {
        const uintptr_t rs = r.start.load(std::memory_order_relaxed);
        if (rs == 0 || !r.rwx_active.load(std::memory_order_relaxed)) continue;
        const uintptr_t re = r.end.load(std::memory_order_relaxed);
        ::mprotect(reinterpret_cast<void*>(rs), re - rs, prot);
        if (prot & PROT_EXEC) __builtin___clear_cache(reinterpret_cast<char*>(rs), reinterpret_cast<char*>(re));
    }
}

void* jit_mmap(void* addr, size_t len, int prot, int lflags, int fd, off_t offset, const void* caller) {
    const uint32_t n = g_jit_maps.fetch_add(1, std::memory_order_relaxed);
    void* p = MAP_FAILED;
    if (!g_jit_toggle_mode.load(std::memory_order_relaxed)) {
        p = ::mmap(addr, len, PROT_READ | PROT_WRITE | PROT_EXEC, lflags, fd, offset);
        if (p == MAP_FAILED && (errno == EACCES || errno == EPERM)) {
            g_jit_toggle_mode.store(true, std::memory_order_relaxed);
            MLR_LOGW(kTag, "MAP_JIT: the kernel refused an RWX mapping (errno %d): JIT memory is RW and "
                     "pthread_jit_write_protect_np flips every JIT region between RW and RX (process-wide, other "
                     "threads executing JIT code meanwhile will fault)", errno);
        }
    }
    if (p == MAP_FAILED && g_jit_toggle_mode.load(std::memory_order_relaxed)) {
        p = ::mmap(addr, len, t_jit_write_protected ? (PROT_READ | PROT_EXEC) : (PROT_READ | PROT_WRITE), lflags,
                   fd, offset);
    }
    if (p == MAP_FAILED) {
        sync_darwin_errno_from_host();
        MLR_LOGW(kTag, "mmap MAP_JIT FAILED(addr=%p, len=%zu, prot=0x%x) errno=%d", addr, len, prot, errno);
        return MAP_FAILED;
    }
    if (lflags & MAP_ANONYMOUS) ::prctl(PR_SET_VMA, PR_SET_VMA_ANON_NAME, p, len, "mlr_jit");
    jit_region_add(reinterpret_cast<uintptr_t>(p), len, true);
    const uint64_t total = g_jit_bytes.fetch_add(len, std::memory_order_relaxed) + len;
    if (n < 8 || (n & (n - 1)) == 0) {
        MLR_LOGI(kTag, "mmap MAP_JIT #%u: %p len=0x%zx %s, caller=%p (JIT memory now %.1f MiB)", n + 1, p, len,
                 g_jit_toggle_mode.load(std::memory_order_relaxed) ? "RW/RX (toggled)" : "RWX (as on a Mac)",
                 caller, static_cast<double>(total) / (1024.0 * 1024.0));
    }
    return p;
}
}  // namespace

// Async-signal-safe: whether addr is inside memory the guest mapped with MAP_JIT (its JIT code).
extern "C" bool darwin_is_jit_address(uintptr_t addr) {
    for (const auto& r : g_jit_regions) {
        const uintptr_t rs = r.start.load(std::memory_order_acquire);
        if (rs != 0 && addr >= rs && addr < r.end.load(std::memory_order_relaxed)) return true;
    }
    return false;
}

// pthread_jit_write_protect_np(enabled): 0 = this thread writes MAP_JIT memory, non-zero = it executes it.
extern "C" void darwin_pthread_jit_write_protect_np(int enabled) {
    const NoStop whole;
    if (x86::active()) return;  // Intel Macs have no such protection
    const bool protect = enabled != 0;
    const uint64_t n = g_jit_switches.fetch_add(1, std::memory_order_relaxed);
    if (n < 4) {
        MLR_LOGI(kTag, "pthread_jit_write_protect_np(%d) #%llu on thread %d, caller=%p: %s", enabled,
                 static_cast<unsigned long long>(n + 1), static_cast<int>(gettid()), __builtin_return_address(0),
                 g_jit_toggle_mode.load(std::memory_order_relaxed)
                     ? "JIT regions flipped (degraded mode)"
                     : "recorded (MAP_JIT memory is RWX here; the guest flushes the icache with sys_icache_invalidate)");
    }
    if (t_jit_write_protected == protect) return;
    t_jit_write_protected = protect;
    if (g_jit_toggle_mode.load(std::memory_order_relaxed)) {
        jit_regions_protect(protect ? (PROT_READ | PROT_EXEC) : (PROT_READ | PROT_WRITE));
    }
}

// pthread_jit_write_protect_supported_np(): 1, as on Apple silicon.
extern "C" int darwin_pthread_jit_write_protect_supported_np() { return 1; }

// An anonymous mapping placed by the kernel starts on a 16 KiB boundary on macOS arm64 (its page size), and games rely
// on it: UE5's FMallocBinned3 asks the OS for 16 KiB-aligned blocks and stops with "FMallocBinned3 alignment was too
// large for OS. Alignment=16384 Ptr=0x754a801000" (Cronos, MallocBinned3.cpp:804) when a 4 KiB-aligned one comes back.
// A block that comes back unaligned is mapped again with room to spare and trimmed; the length stays the caller's.
constexpr uintptr_t kApplePageSize = 16384;
static void* mmap_apple_aligned(size_t len, int prot, int lflags) {
    const auto page = static_cast<uintptr_t>(getpagesize());
    const size_t extra = kApplePageSize - page;
    if (page >= kApplePageSize || len == 0 || len > SIZE_MAX - extra - page) return ::mmap(nullptr, len, prot, lflags, -1, 0);
    void* raw = ::mmap(nullptr, len, prot, lflags, -1, 0);
    if (raw == MAP_FAILED || (reinterpret_cast<uintptr_t>(raw) & (kApplePageSize - 1)) == 0) return raw;
    ::munmap(raw, len);
    const size_t span = ((len + page - 1) & ~(page - 1)) + extra;
    raw = ::mmap(nullptr, span, prot, lflags, -1, 0);
    if (raw == MAP_FAILED) return raw;
    const auto lo = reinterpret_cast<uintptr_t>(raw);
    const uintptr_t start = (lo + kApplePageSize - 1) & ~(kApplePageSize - 1);
    const uintptr_t stop = start + span - extra, end = lo + span;
    if (start > lo) ::munmap(raw, start - lo);
    if (end > stop) ::munmap(reinterpret_cast<void*>(stop), end - stop);
    return reinterpret_cast<void*>(start);
}

// A reservation (PROT_NONE) a program that maps code itself makes for that code (set_exec_memory_hook), with address
// space beside it for what the runtime puts next to the code: a quarter of its size on each side, 16 to 64 MiB. Without
// access and without memory behind it, it costs nothing. The kernel places mappings one below the other, so afterwards
// there may be no free page within a branch of the code (The Legend of Zelda: Ocarina of Time, 2026-12-23).
static void* mmap_with_code_room(size_t len, int lflags) {
    constexpr size_t kMin = 16u << 20, kMax = 64u << 20, kLargest = 1u << 30;
    constexpr uint32_t kMost = 16;  // reservations that get it: the first ones, a program's modules come before its game
    static std::atomic<uint32_t> s_done{0};
    void (*const room_hook)(void*, size_t, bool) = code_room_hook();
    if (!room_hook || len < (1u << 20) || len > kLargest || s_done.load(std::memory_order_relaxed) >= kMost) return MAP_FAILED;
    const size_t whole = (len + kApplePageSize - 1) & ~(kApplePageSize - 1);
    const size_t room = std::clamp((whole / 4) & ~(kApplePageSize - 1), kMin, kMax);
    void* raw = mmap_apple_aligned(room + whole + room, PROT_NONE, lflags);
    if (raw == MAP_FAILED) return raw;
    s_done.fetch_add(1, std::memory_order_relaxed);
    auto* const code = static_cast<uint8_t*>(raw) + room;
    ::prctl(PR_SET_VMA, PR_SET_VMA_ANON_NAME, raw, room, "machlator stub room");
    ::prctl(PR_SET_VMA, PR_SET_VMA_ANON_NAME, code + whole, room, "machlator stub room");
    room_hook(code + whole, room, true);
    room_hook(raw, room, false);
    MLR_LOGI(kTag, "%zu KiB reserved at %p for the program's code, with %zu MiB beside it on each side for the runtime's "
             "stubs", len >> 10, static_cast<void*>(code), room >> 20);
    return code;
}

// How many mappings the process has (lines of /proc/self/maps), 0 = not readable. Linux gives a process 65530; beyond that
// every mmap fails with ENOMEM however much memory is free, the graphics driver's too. Allocates nothing.
constexpr size_t kUsualMapLimit = 65530;
static size_t count_mappings() {
    const int fd = ::open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    char buf[4096];
    size_t n = 0;
    for (;;) {
        const ssize_t r = ::read(fd, buf, sizeof(buf));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        n += static_cast<size_t>(std::count(buf, buf + r, '\n'));
    }
    ::close(fd);
    return n;
}
// After a mapping failed for want of memory (`n`: how many did so far): the count is slow to get, so not every time.
static void log_mapping_count(uint32_t n) {
    if ((n & (n - 1)) != 0) return;
    const size_t have = count_mappings();
    MLR_LOGE(kTag, "mmap failed for want of memory (#%u): the process has %zu mappings%s", n, have,
             have >= kUsualMapLimit - 1000 ? ", as many as Linux allows (65530): that is the reason, not the memory" : "");
}

extern "C" void* darwin_mmap(void* addr, size_t len, int prot, int flags, int fd, off_t offset) {
    const NoStop whole;
    const bool low = low_memory::from() != 0 && ((addr && in_art_low_range(addr, len)) || (!addr && (flags & kDarwinMap32Bit)));
    if (!low && (flags & kDarwinMapFixed) && in_art_low_range(addr, len)) {
        log_low_range_refused("mmap MAP_FIXED", addr, len);
        *darwin_errno_ptr() = kDarwinEINVAL;
        return MAP_FAILED;
    }
    // A non-fixed hint into that range is dropped: the kernel could honour it, and the guards below would then refuse
    // the game's own munmap / mprotect of that memory.
    void* const wish = addr;
    if (!(flags & kDarwinMapFixed) && addr && in_art_low_range(addr, len)) addr = nullptr;
    if (low) flags &= ~kDarwinMap32Bit;
    // macOS on Apple silicon enforces W^X for every native arm64 process: a writable and executable mapping without
    // MAP_JIT is refused by the kernel (xnu vm_map_enter: "curprot cannot be write+execute. failing",
    // KERN_PROTECTION_FAILURE -> mmap fails with EACCES). Android lets an app map RWX, so without this check a game
    // takes a path here that it never takes on a Mac. 0.1.78: Control's UI (Coherent GT with JavaScriptCore) asked
    // for its 64 MiB JIT pool this way (mmap len 0x4002000 prot 7 flags ANON|PRIVATE through Coherent's
    // DefaultMemoryAllocator::VirtualAllocate); on a Mac that fails, WTF::OSAllocator::reserveUncommitted returns null
    // for an executable reservation and JavaScriptCore runs without its JIT. Here it succeeded, the JIT was switched
    // on, and the first jump into JIT code (vmEntryToJavaScript, libCoherentGTJS + 0x432bfc) died with SIGILL.
    if ((prot & PROT_WRITE) && (prot & PROT_EXEC) && !(flags & kDarwinMapJit) && !x86::active()) {
        static std::atomic<uint32_t> s_wx_logged{0};
        if (s_wx_logged.fetch_add(1, std::memory_order_relaxed) < 16) {
            MLR_LOGW(kTag, "mmap(addr=%p, len=%zu [0x%zx], prot=0x%x RWX, flags=0x%x without MAP_JIT) refused with "
                     "EACCES as on macOS arm64 (W^X), caller=%p", addr, len, len, prot, flags,
                     __builtin_return_address(0));
        }
        *darwin_errno_ptr() = kDarwinEACCES;
        return MAP_FAILED;
    }
    int lflags = mmap_flags_darwin_to_linux(flags, addr, len);
    int effective_prot = prot;
    // An Intel program's code is memory to read here; the translator is told below where it is.
    const bool intel = x86::active();
    if (intel) {
        if (prot & PROT_EXEC) effective_prot = (prot & ~PROT_EXEC) | PROT_READ;
        flags &= ~kDarwinMapJit;
    }
    const bool jit_rwx = (flags & kDarwinMapJit) && (prot & PROT_EXEC) && (prot & PROT_WRITE);
    if (jit_rwx) return jit_mmap(addr, len, prot, lflags, fd, offset, __builtin_return_address(0));
    // A file of a network game (runtime/vfs): the mapped range is fetched from the PC first, and the file stays in
    // the cache for this run (a private mapping reads the mirror file's pages as they are).
    if (fd >= 0 && !(lflags & MAP_ANONYMOUS) && vfs::active()) {
        if (const int e = vfs::before_mmap(fd, offset, len); e != 0) {
            errno = e;
            sync_darwin_errno_from_host();
            MLR_LOGE(kTag, "mmap(fd=%d, len=%zu, off=%lld): the PC did not deliver the range", fd, len,
                     static_cast<long long>(offset));
            return MAP_FAILED;
        }
    }
    if (lflags & MAP_FIXED) core::before_unmap(addr, len);
    cold::Change change(addr, lflags & MAP_FIXED ? len : 0);
    const bool anywhere = !addr && (lflags & MAP_ANONYMOUS) && !(lflags & MAP_FIXED);
    void* p = low ? low_memory::map(wish, len, effective_prot, lflags, fd, offset, (lflags & MAP_FIXED) != 0) : MAP_FAILED;
    if (low && p == MAP_FAILED && (lflags & MAP_FIXED)) {
        log_low_range_refused("mmap MAP_FIXED", addr, len);
        *darwin_errno_ptr() = kDarwinEINVAL;
        return MAP_FAILED;
    }
    if (p == MAP_FAILED && anywhere && effective_prot == PROT_NONE && !(flags & kDarwinMapJit)) p = mmap_with_code_room(len, lflags);
    if (p == MAP_FAILED && anywhere && effective_prot == (PROT_READ | PROT_WRITE) && (lflags & MAP_PRIVATE) && !(flags & kDarwinMapJit) &&
        packs_maps()) {
        p = map_packer().map(len, effective_prot, lflags);
    }
    if (p == MAP_FAILED) {
        p = anywhere ? mmap_apple_aligned(len, effective_prot, lflags)
                     : ::mmap(addr, len, effective_prot, lflags, fd, offset);
    }
    if (p == MAP_FAILED) {
        sync_darwin_errno_from_host();
        MLR_LOGW(kTag, "mmap FAILED(addr=%p, len=%zu [0x%zx], prot=0x%x, flags=0x%x, fd=%d, offset=%lld) errno=%d",
                 addr, len, len, prot, flags, fd, static_cast<long long>(offset), errno);
        if (const int err = errno; err == ENOMEM) {
            static std::atomic<uint32_t> s_no_memory{0};
            log_mapping_count(s_no_memory.fetch_add(1, std::memory_order_relaxed) + 1);
            errno = err;
        }
    } else {
        change.unmapped();
        if (intel && ((prot & PROT_EXEC) || (lflags & MAP_FIXED))) {
            x86::set_code(reinterpret_cast<uintptr_t>(p), reinterpret_cast<uintptr_t>(p) + len, prot);
        }
        // A name for the memory statistics only; a kernel without anonymous VMA names refuses it and nothing changes.
        const bool jit = (flags & kDarwinMapJit) != 0;
        if (lflags & MAP_ANONYMOUS) ::prctl(PR_SET_VMA, PR_SET_VMA_ANON_NAME, p, len, jit ? "mlr_jit" : kGuestVmaName);
        if (jit) {
            // A JIT (HotSpot) that reserves its code cache with mmap(PROT_NONE, MAP_JIT) and commits parts of it later
            // with mprotect(RWX): known from here on, so darwin_mprotect() takes it as MAP_JIT memory and
            // guest_fault_dispatch() hands faults in its code to the game's own signal handler.
            jit_region_add(reinterpret_cast<uintptr_t>(p), len, false);
            g_jit_bytes.fetch_add(len, std::memory_order_relaxed);
        } else if (lflags & (MAP_ANONYMOUS | MAP_FIXED)) {
            // This function's own frame record holds the return address already taken: the walk starts at its caller's.
            const auto* fp = static_cast<const uintptr_t*>(__builtin_frame_address(0));
            note_guest_map(p, len, (lflags & MAP_ANONYMOUS) != 0, map_caller(__builtin_return_address(0), fp[0]));
        }
        if (len >= (64ULL << 20)) {
            // A program may look for a free address by trying thousands of them (19000 lines of the 0.4.96 Java log).
            static std::atomic<uint32_t> s_large{0};
            const uint32_t n = s_large.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 256 || (n & (n - 1)) == 0) {
                MLR_LOGI(kTag, "mmap #%u (addr=%p, len=%zu [0x%zx], prot=0x%x) -> %p", n, addr, len, len, prot, p);
            }
        }
    }
    return p;
}

extern "C" int darwin_munmap(void* addr, size_t len) {
    const NoStop whole;
    if (in_art_low_range(addr, len)) {
        log_low_range_refused("munmap", addr, len);
        *darwin_errno_ptr() = kDarwinEINVAL;
        return -1;
    }
    core::before_unmap(addr, len);
    cold::Change change(addr, len);
    // Before the munmap: after it another thread's mmap may get the same address, and its MAP_JIT region would be the
    // one that is forgotten.
    if (len != 0 && (reinterpret_cast<uintptr_t>(addr) & (static_cast<uintptr_t>(getpagesize()) - 1)) == 0) {
        jit_region_remove(reinterpret_cast<uintptr_t>(addr), len);
    }
    if (x86::active()) x86::code_gone(reinterpret_cast<uintptr_t>(addr), reinterpret_cast<uintptr_t>(addr) + len);
    // Before the munmap too: another thread may be given the place at once
    const auto low = reinterpret_cast<uintptr_t>(addr);
    if (low < kLowEnd && len > 0) low_memory::remove(low, low_memory::page_up(low + len));
    int r = ::munmap(addr, len);
    if (r < 0) {
        sync_darwin_errno_from_host();
        if (low < kLowEnd && len > 0) low_memory::add(low, low_memory::page_up(low + len));
    } else {
        change.unmapped();
        note_guest_unmap(addr, len);
    }
    return r;
}

// Memory the game got or gave back through Mach calls (mach_vm_allocate, mach_vm_deallocate): counted and named as its
// own mappings, like mmap's.
extern "C" void darwin_note_vm_allocate(void* p, size_t len, const void* caller) {
    const NoStop whole;
    ::prctl(PR_SET_VMA, PR_SET_VMA_ANON_NAME, p, len, kGuestVmaName);
    MapCaller by;
    by.pc[0] = reinterpret_cast<uintptr_t>(caller);
    note_guest_map(p, len, true, by);
}
extern "C" void darwin_note_vm_deallocate(void* p, size_t len) {
    const NoStop whole;
    if (x86::active()) x86::code_gone(reinterpret_cast<uintptr_t>(p), reinterpret_cast<uintptr_t>(p) + len);
    note_guest_unmap(p, len);
}

extern "C" int darwin_mprotect(void* addr, size_t len, int prot) {
    const NoStop whole;
    if (in_art_low_range(addr, len)) {
        log_low_range_refused("mprotect", addr, len);
        *darwin_errno_ptr() = kDarwinEINVAL;
        return -1;
    }
    // macOS arm64 refuses write+execute here too unless the memory was mapped with MAP_JIT (xnu vm_map_protect).
    // Not enforced yet: logged (outside MAP_JIT memory), so a game that relies on it shows up.
    const bool intel = x86::active();
    if (!intel && (prot & PROT_WRITE) && (prot & PROT_EXEC) && !darwin_is_jit_address(reinterpret_cast<uintptr_t>(addr))) {
        static std::atomic<uint32_t> s_wx_logged{0};
        if (s_wx_logged.fetch_add(1, std::memory_order_relaxed) < 16) {
            MLR_LOGW(kTag, "mprotect(%p, len=0x%zx, prot=0x%x RWX) by caller=%p: macOS arm64 allows this only on "
                     "MAP_JIT memory; passed through", addr, len, prot, __builtin_return_address(0));
        }
    }
    int eff_prot = intel && (prot & PROT_EXEC) ? (prot & ~PROT_EXEC) | PROT_READ : prot;
    const bool rwx = !intel && (prot & PROT_WRITE) && (prot & PROT_EXEC);
    if (rwx && g_jit_toggle_mode.load(std::memory_order_relaxed) &&
        darwin_is_jit_address(reinterpret_cast<uintptr_t>(addr))) {
        eff_prot = t_jit_write_protected ? (PROT_READ | PROT_EXEC) : (PROT_READ | PROT_WRITE);
    }
    // The game's own code that has not been read from its file yet (loader/lazy_code.hpp) comes first: a protection
    // that gives access would show zeros there.
    if (eff_prot != PROT_NONE) machlator::loader::lazy_code::make_present(addr, len);
    machlator::darwin::before_memory_becomes_executable(addr, len, eff_prot);
    const cold::Change change(addr, len);
    const auto protect = core::g_memory_protect_hook.load(std::memory_order_acquire);
    int r = protect ? protect(addr, len, eff_prot) : ::mprotect(addr, len, eff_prot);
    if (r < 0 && rwx && (errno == EACCES || errno == EPERM) &&
        darwin_is_jit_address(reinterpret_cast<uintptr_t>(addr))) {
        g_jit_toggle_mode.store(true, std::memory_order_relaxed);
        eff_prot = t_jit_write_protected ? (PROT_READ | PROT_EXEC) : (PROT_READ | PROT_WRITE);
        r = ::mprotect(addr, len, eff_prot);
    }
    if (r < 0) sync_darwin_errno_from_host();
    if (r == 0 && intel) x86::set_code(reinterpret_cast<uintptr_t>(addr), reinterpret_cast<uintptr_t>(addr) + len, prot);
    if (r == 0 && rwx && darwin_is_jit_address(reinterpret_cast<uintptr_t>(addr))) {
        // Track committed sub-range as active for toggle mode without unguarding surrounding PROT_NONE pages.
        jit_region_commit(reinterpret_cast<uintptr_t>(addr), len);
    }
    if (r == 0 && (eff_prot & PROT_EXEC)) {
        __builtin___clear_cache(static_cast<char*>(addr), static_cast<char*>(addr) + len);
    }
    return r;
}

// Every Darwin advice value is translated by meaning, not passed through as a number (Darwin 4 = "deactivate, keep
// the data" is Linux 4 = "drop the data"; Darwin 5..11 are other things than Linux 5..11):
//   NORMAL / RANDOM / SEQUENTIAL / WILLNEED (0-3)  -> the same Linux hints.
//   DONTNEED (4)          -> MADV_COLD: xnu only deactivates the pages, their contents stay (no-op where the
//                            kernel lacks MADV_COLD).
//   FREE (5), FREE_REUSABLE (7) -> MADV_FREE: the contents may be dropped lazily, the pages count as free;
//                            MADV_DONTNEED where MADV_FREE is refused (EINVAL: shared or file-backed memory).
//   FREE_REUSE (8)        -> nothing: Linux takes a lazily freed page back on the first write by itself.
//   CAN_REUSE (9)         -> 0 ("can be reused"), as xnu answers for anonymous private memory.
//   ZERO_WIRED_PAGES (6)  -> nothing (no wired pages here).
//   PAGEOUT (10)          -> MADV_PAGEOUT, MADV_COLD where refused; contents stay either way.
//   ZERO (11)             -> the range reads as zeros (madvise_zero).
//   anything else         -> EINVAL, as xnu; named in the log once per value.
extern "C" int darwin_madvise(void* addr, size_t len, int advice) {
    if (advice >= 0 && advice < kAdviceSlots) {
        g_madv_calls[advice].fetch_add(1, std::memory_order_relaxed);
        g_madv_bytes[advice].fetch_add(len, std::memory_order_relaxed);
    }
    const bool drops = advice == kDarwinMadvFree || advice == kDarwinMadvFreeReusable || advice == kDarwinMadvZero;
    const cold::Change change(addr, drops ? len : 0);
    int r = 0;
    switch (advice) {
        case kDarwinMadvNormal: r = ::madvise(addr, len, MADV_NORMAL); break;
        case kDarwinMadvRandom: r = ::madvise(addr, len, MADV_RANDOM); break;
        case kDarwinMadvSequential: r = ::madvise(addr, len, MADV_SEQUENTIAL); break;
        case kDarwinMadvWillNeed: r = ::madvise(addr, len, MADV_WILLNEED); break;
        case kDarwinMadvDontNeed:
            r = ::madvise(addr, len, MADV_COLD);
            if (r != 0 && errno == EINVAL) {
                log_advice_once(advice, "MADV_COLD refused by the kernel, treated as a hint only", addr, len);
                r = 0;
            }
            break;
        case kDarwinMadvFree:
        case kDarwinMadvFreeReusable:
            if (core::pages_must_stay(addr, len)) return 0;  // a hint: what is in them does not matter any more
            r = ::madvise(addr, len, MADV_FREE);
            if (r != 0 && errno == EINVAL) {
                log_advice_once(advice, "MADV_FREE refused (EINVAL: not private anonymous memory?), MADV_DONTNEED used "
                                "instead", addr, len);
                r = ::madvise(addr, len, MADV_DONTNEED);
                if (r == 0) cold::forget(addr, len);
            }
            break;
        case kDarwinMadvFreeReuse:
            return 0;
        case kDarwinMadvCanReuse:
        case kDarwinMadvZeroWiredPages:
            log_advice_once(advice, advice == kDarwinMadvCanReuse ? "answered 0 (reusable)" : "no-op (no wired pages)",
                            addr, len);
            return 0;
        case kDarwinMadvPageout:
            r = ::madvise(addr, len, MADV_PAGEOUT);
            if (r != 0 && errno == EINVAL) r = ::madvise(addr, len, MADV_COLD);
            if (r != 0 && errno == EINVAL) r = 0;  // a hint: contents stay either way
            break;
        case kDarwinMadvZero:
            log_advice_once(advice, "MADV_ZERO: whole pages dropped (zero-filled on next touch), partial pages cleared",
                            addr, len);
            r = madvise_zero(addr, len);
            break;
        default:
            log_advice_once(advice, "unknown advice, EINVAL returned", addr, len);
            errno = EINVAL;
            r = -1;
            break;
    }
    if (r < 0) {
        const int err = errno;
        const uint64_t bit = uint64_t{1} << (advice >= 0 && advice < 63 ? advice : 63);
        static std::atomic<uint64_t> s_failure_logged{0};
        if (!(s_failure_logged.fetch_or(bit, std::memory_order_relaxed) & bit) && advice >= 0 && advice < kAdviceSlots) {
            MLR_LOGW(kTag, "madvise(%p, %zu, Darwin advice %d) failed: errno %d (first failure of this advice)", addr,
                     len, advice, err);
        }
        errno = err;
        sync_darwin_errno_from_host();
    }
    return r;
}

// "Game mappings" line: what the game has mapped anonymously by who mapped it (address space, reservations included; how
// much of it is in use is in "Memory by owner").
static void log_guest_maps() {
    struct Sum {
        MapCaller by;
        uint64_t bytes = 0, n = 0, largest = 0;
    };
    std::map<MapCaller, Sum> sums;
    uint64_t live = 0, n = 0, mapped, unmapped, map_calls, unmap_calls;
    {
        std::lock_guard lock(g_guest_map_mtx);
        for (const auto& [start, m] : g_guest_maps) {
            Sum& s = sums[m.by];
            s.by = m.by;
            s.bytes += m.len;
            ++s.n;
            s.largest = std::max<uint64_t>(s.largest, m.len);
            live += m.len;
            ++n;
        }
        mapped = g_guest_mapped;
        unmapped = g_guest_unmapped;
        map_calls = g_guest_map_calls;
        unmap_calls = g_guest_unmap_calls;
    }
    if (!n) return;
    std::vector<Sum> top;
    for (const auto& [by, s] : sums) top.push_back(s);
    std::sort(top.begin(), top.end(), [](const Sum& a, const Sum& b) { return a.bytes > b.bytes; });
    std::string line;
    char b[160];
    for (size_t i = 0; i < top.size() && i < 10; ++i) {
        std::snprintf(b, sizeof(b), " | %.1f MiB in %llu (largest %.1f) from %#llx<%#llx<%#llx", top[i].bytes / 1048576.0,
                      static_cast<unsigned long long>(top[i].n), top[i].largest / 1048576.0,
                      static_cast<unsigned long long>(top[i].by.pc[0]), static_cast<unsigned long long>(top[i].by.pc[1]),
                      static_cast<unsigned long long>(top[i].by.pc[2]));
        line += b;
    }
    MLR_LOGI(kTag, "Game mappings: %llu live, %.1f MiB of address space (run: %.1f MiB mapped in %llu calls, %.1f MiB "
             "unmapped in %llu), %zu callers, the largest%s", static_cast<unsigned long long>(n), live / 1048576.0,
             mapped / 1048576.0, static_cast<unsigned long long>(map_calls), unmapped / 1048576.0,
             static_cast<unsigned long long>(unmap_calls), top.size(), line.c_str());
    if (!packs_maps()) return;
    const MapPacker::Stats s = map_packer().stats();
    MLR_LOGI(kTag, "Small mappings side by side: %llu placed (%llu of them into a hole), %llu places were taken by others; "
             "now %zu holes with %.1f MiB of address space, %zu stretches", static_cast<unsigned long long>(s.placed),
             static_cast<unsigned long long>(s.refilled), static_cast<unsigned long long>(s.taken), s.holes,
             s.hole_bytes / 1048576.0, s.arenas);
}

// MACHLATOR_COLD_MEMORY=1: what the game does not use goes to a file in `dir` (cold_memory.hpp).
void start_cold_memory(const std::string& dir) {
    cold::Options o;
    o.dir = dir;
    o.game_memory = [] {
        cold::Ranges r;
        std::lock_guard lock(g_guest_map_mtx);
        r.reserve(g_guest_maps.size());
        for (const auto& [start, m] : g_guest_maps) r.emplace_back(start, start + m.len);
        return r;
    };
    cold::start(std::move(o));
}

// "Heap census" lines (core/heap_census.hpp): the calls whose blocks of the malloc heap hold most. Addresses of the game as its
// binary has them, those of the runtime and the system as <library>+<offset>.
static void log_heap_holders() {
    namespace hc = core::heap_census;
    if (!hc::on()) return;
    static hc::Holder top[12];  // one thread reports at a time (darwin_log_memory_owners)
    const size_t n = hc::holders(top, std::size(top));
    const hc::Total t = hc::total();
    MLR_LOGI(kTag, "Heap census: %.1f MiB in %lld blocks from the runtime's and the game's calls of malloc, %lld of them of %zu KiB "
             "and more (smaller ones by a sample of 1 in %u)%s; those that hold most:", static_cast<double>(t.bytes) / 1048576.0,
             static_cast<long long>(t.blocks), static_cast<long long>(t.large_blocks), hc::kLargeBytes >> 10, hc::kSmallPart,
             t.missed ? ", more than could be written down" : "");
    for (size_t i = 0; i < n; ++i) {
        std::string by;
        for (uint32_t k = 0; k < top[i].calls; ++k) {
            const auto* const pc = reinterpret_cast<const void*>(top[i].pc[k] - 4);
            char one[96];
            Dl_info info{};
            if (const uint64_t vm = objc::game_vm_address(pc)) {
                std::snprintf(one, sizeof(one), "0x%llx", static_cast<unsigned long long>(vm));
            } else if (dladdr(pc, &info) != 0 && info.dli_fname) {
                const char* const slash = std::strrchr(info.dli_fname, '/');
                std::snprintf(one, sizeof(one), "%.40s+0x%zx", slash ? slash + 1 : info.dli_fname,
                              static_cast<size_t>(reinterpret_cast<uintptr_t>(pc) - reinterpret_cast<uintptr_t>(info.dli_fbase)));
            } else {
                std::snprintf(one, sizeof(one), "0x%llx", static_cast<unsigned long long>(top[i].pc[k]));
            }
            if (k) by += " < ";
            by += one;
        }
        MLR_LOGI(kTag, "Heap census #%zu: %.1f MiB (%+.1f since the last time) in %lld blocks of %.1f KiB on average, made at %s", i + 1,
                 static_cast<double>(top[i].bytes) / 1048576.0, static_cast<double>(top[i].grown) / 1048576.0,
                 static_cast<long long>(top[i].blocks),
                 top[i].blocks > 0 ? static_cast<double>(top[i].bytes) / 1024.0 / static_cast<double>(top[i].blocks) : 0.0,
                 by.empty() ? "?" : by.c_str());
    }
}

// One line with the process's memory by owner: resident and swapped megabytes of every kind of mapping in
// /proc/self/smaps. Reading that file takes tens of milliseconds in a process this size, so the caller runs this on
// a thread of its own, about once a minute.
extern "C" void darwin_log_memory_owners() {
    static std::mutex s_one;
    const std::lock_guard one(s_one);
    log_guest_maps();
    log_heap_holders();
    FILE* f = std::fopen("/proc/self/smaps", "re");
    if (!f) {
        MLR_LOGW(kTag, "Memory by owner: /proc/self/smaps is not readable (errno %d)", errno);
        return;
    }
    enum Owner { kGuest, kHeap, kGpu, kGameFiles, kOtherAnon, kOtherFiles, kCold, kOwners };
    // LazyFree: pages given back with MADV_FREE (Darwin FREE / FREE_REUSABLE) that the kernel has not reclaimed yet.
    // They still count in Rss but are free memory; the resident figures below leave them out.
    unsigned long long rss[kOwners] = {}, swap[kOwners] = {}, lazy[kOwners] = {}, huge = 0;
    size_t maps[kOwners] = {}, all_maps = 0;
    Owner cur = kOtherAnon;
    // "Other anonymous" by the kernel's name for each mapping (memory_names.hpp): static, this thread alone reports.
    static memory_names::Table names;
    names = {};
    memory_names::Entry* named = nullptr;
    char line[768];
    while (std::fgets(line, sizeof(line), f)) {
        unsigned long a = 0, b = 0;
        char perms[8];
        int name_at = 0;
        if (std::sscanf(line, "%lx-%lx %7s %*s %*s %*s %n", &a, &b, perms, &name_at) == 3 && name_at > 0) {
            const char* name = line + name_at;
            named = nullptr;
            if (std::strstr(name, kGuestVmaName)) cur = kGuest;
            else if (std::strstr(name, "[anon:scudo") || std::strstr(name, "[anon:libc_malloc") || std::strstr(name, "[heap]") || std::strstr(name, "mlr_zone")) cur = kHeap;
            else if (std::strstr(name, "kgsl")) cur = kGpu;
            else if (std::strstr(name, cold::kFileName)) cur = kCold;
            else if (std::strstr(name, "memfd:mlr-code")) {  // loader/lazy_code.hpp: memory like any other, with a file's name
                cur = kOtherAnon;
                named = memory_names::row(names, "[anon:game code read at first use]");
            }
            else if (name[0] == '/') cur = (std::strncmp(name, "/storage/", 9) == 0 || std::strncmp(name, "/sdcard/", 8) == 0 ||
                                           std::strstr(name, ".app/")) ? kGameFiles : kOtherFiles;
            else cur = kOtherAnon;
            if (cur == kOtherAnon && !named) named = memory_names::row(names, name);
            if (named) ++named->mappings;
            ++maps[cur];
            ++all_maps;
            continue;
        }
        unsigned long long kb = 0;
        if (std::sscanf(line, "Rss: %llu kB", &kb) == 1) {
            rss[cur] += kb;
            if (named) named->rss_kb += kb;
        } else if (std::sscanf(line, "Swap: %llu kB", &kb) == 1) {
            swap[cur] += kb;
            if (named) named->swap_kb += kb;
        }
        else if (std::sscanf(line, "LazyFree: %llu kB", &kb) == 1) lazy[cur] += kb;
        else if (cur == kGuest && std::sscanf(line, "AnonHugePages: %llu kB", &kb) == 1) huge += kb;
    }
    std::fclose(f);
    unsigned long long lazy_other = 0;
    for (int o = 0; o < kOwners; ++o) {
        rss[o] -= std::min(rss[o], lazy[o]);
        if (o != kGuest) lazy_other += lazy[o];
    }
    char madv[224] = "";
    size_t used = 0;
    for (int i = 0; i < kAdviceSlots && used < sizeof(madv) - 48; ++i) {
        const uint64_t n = g_madv_calls[i].load(std::memory_order_relaxed);
        if (!n) continue;
        used += static_cast<size_t>(std::snprintf(madv + used, sizeof(madv) - used, "%sadvice %d: %llu calls over %llu MiB",
                                                  used ? ", " : "", i, static_cast<unsigned long long>(n),
                                                  static_cast<unsigned long long>(g_madv_bytes[i].load(std::memory_order_relaxed) >> 20)));
    }
    MLR_LOGI(kTag, "Memory by owner, resident + swapped MiB: game's own mappings %llu + %llu (%llu in 2 MiB pages) | "
             "malloc heap %llu + %llu | game memory moved to storage %llu + %llu | "
             "GPU memory mapped %llu + %llu | game files %llu | other anonymous %llu + %llu | other files %llu | "
             "lazily freed (MADV_FREE, not counted above): game %llu, rest %llu | "
             "madvise from the game (Darwin advice numbers): %s",
             rss[kGuest] >> 10, swap[kGuest] >> 10, huge >> 10, rss[kHeap] >> 10, swap[kHeap] >> 10, rss[kCold] >> 10,
             swap[kCold] >> 10, rss[kGpu] >> 10,
             swap[kGpu] >> 10,
             rss[kGameFiles] >> 10, rss[kOtherAnon] >> 10, swap[kOtherAnon] >> 10, rss[kOtherFiles] >> 10,
             lazy[kGuest] >> 10, lazy_other >> 10, madv[0] ? madv : "none so far");
    {
        char rows[1100];
        memory_names::describe(names, 14, rows, sizeof(rows));
        MLR_LOGI(kTag, "Other anonymous memory by name, MiB in memory + swapped in N mappings: %s", rows[0] ? rows : "none");
    }
    if (const loader::lazy_code::Stats c = loader::lazy_code::stats(); c.images) {
        MLR_LOGI(kTag, "Game code read at its first use (MACHLATOR_LAZY_CODE=1): %.1f of %.1f MiB so far (%.0f %%) in %d "
                 "image(s); %llu chunks read in %.1f ms together, the longest %.0f us; %llu waits for another thread's "
                 "read, %llu could not be read",
                 static_cast<double>(c.present_bytes) / 1048576.0, static_cast<double>(c.bytes) / 1048576.0,
                 c.bytes ? 100.0 * static_cast<double>(c.present_bytes) / static_cast<double>(c.bytes) : 0.0, c.images,
                 static_cast<unsigned long long>(c.loads), static_cast<double>(c.load_ns) / 1e6,
                 static_cast<double>(c.longest_ns) / 1e3, static_cast<unsigned long long>(c.waits),
                 static_cast<unsigned long long>(c.failed));
    }
    if (const machlator::darwin::ZoneBlocks z = machlator::darwin::zone_blocks_stats(); z.peak_blocks) {
        MLR_LOGI(kTag, "Large blocks of the game's malloc zones (MACHLATOR_ZONE_BLOCKS=0 turns this off): %llu with %llu MiB in one "
                 "mapping, at most %llu with %llu MiB, %llu had no room", static_cast<unsigned long long>(z.blocks),
                 static_cast<unsigned long long>(z.bytes >> 20), static_cast<unsigned long long>(z.peak_blocks),
                 static_cast<unsigned long long>(z.peak_bytes >> 20), static_cast<unsigned long long>(z.refused));
    }
    char text[320];
    std::snprintf(text, sizeof(text), "Mappings of the process: %zu (Linux allows 65530, then every new one fails): the game's "
                  "own %zu, GPU memory %zu, malloc heap %zu, other anonymous %zu, files %zu", all_maps, maps[kGuest],
                  maps[kGpu], maps[kHeap], maps[kOtherAnon], maps[kGameFiles] + maps[kOtherFiles] + maps[kCold]);
    if (all_maps >= kUsualMapLimit * 8 / 10) {
        MLR_LOGW(kTag, "%s", text);
    } else {
        MLR_LOGI(kTag, "%s", text);
    }
}

extern "C" void darwin_memset_pattern16(void* b, const void* pattern16, size_t len) {
    auto* dst = static_cast<uint8_t*>(b);
    const auto* pat = static_cast<const uint8_t*>(pattern16);
    while (len >= 16) {
        std::memcpy(dst, pat, 16);
        dst += 16;
        len -= 16;
    }
    if (len > 0) {
        std::memcpy(dst, pat, len);
    }
}

extern "C" void darwin_bzero(void* s, size_t n) {
    std::memset(s, 0, n);
}

// sbrk as macOS emulates it: a 4 MiB region reserved on the first call, handed out in order and never returned. A zero
// or negative increment answers the current break; one past the region fails with ENOMEM, and an allocator built on it
// (dlmalloc's MORECORE) then falls back to mmap.
extern "C" void* darwin_sbrk(int incr) {
    constexpr size_t kSize = 4u << 20;
    static std::mutex s_mtx;
    static char* s_base = nullptr;
    static size_t s_used = 0;
    const NoStop whole;
    std::lock_guard lock(s_mtx);
    if (!s_base) {
        void* p = ::mmap(nullptr, kSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p != MAP_FAILED) s_base = static_cast<char*>(p);
    }
    if (!s_base || (incr > 0 && static_cast<size_t>(incr) > kSize - s_used)) {
        errno = ENOMEM;
        sync_darwin_errno_from_host();
        return reinterpret_cast<void*>(-1);
    }
    char* old = s_base + s_used;
    if (incr > 0) s_used += static_cast<size_t>(incr);
    return old;
}

}  // namespace machlator::darwin
