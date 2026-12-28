#include "uncached_memory.hpp"

#include <sys/mman.h>
#include <ucontext.h>

#include <algorithm>
#include <mutex>
#include <shared_mutex>
#include <type_traits>
#include <vector>

#ifdef __ANDROID__
#include <sys/prctl.h>
#endif

#include "logger.hpp"

namespace machlator::core::uncached {

namespace {

uintptr_t plain(const void* p) { return reinterpret_cast<uintptr_t>(p) & 0x00FFFFFFFFFFFFFFull; }

template <class T>
T load(const T* p) {
    return __atomic_load_n(p, __ATOMIC_RELAXED);
}
template <class T>
void store(T* p, T v) {
    __atomic_store_n(p, v, __ATOMIC_RELAXED);
}

template <class T>
T changed(Instruction::Kind kind, T old, T v) {
    using S = std::make_signed_t<T>;
    switch (kind) {
        case Instruction::kAdd: return static_cast<T>(old + v);
        case Instruction::kClr: return static_cast<T>(old & static_cast<T>(~v));
        case Instruction::kEor: return static_cast<T>(old ^ v);
        case Instruction::kSet: return static_cast<T>(old | v);
        case Instruction::kSmax: return static_cast<S>(old) > static_cast<S>(v) ? old : v;
        case Instruction::kSmin: return static_cast<S>(old) < static_cast<S>(v) ? old : v;
        case Instruction::kUmax: return std::max(old, v);
        case Instruction::kUmin: return std::min(old, v);
        default: return v;
    }
}

uint64_t get(const Registers& r, unsigned n) { return n == 31 ? 0 : *r.x[n]; }
void put(const Registers& r, unsigned n, uint64_t v) {
    if (n != 31) *r.x[n] = v;
}

template <class T>
void one(const Instruction& i, const Registers& r, T* p, bool guarded) {
    const T s = static_cast<T>(get(r, i.rs)), t = static_cast<T>(get(r, i.rt));
    const bool compare = i.kind == Instruction::kCas;
    const auto next = [&](T old) { return !compare ? changed(i.kind, old, s) : old == s ? t : old; };
    T old;
    if (guarded) {
        old = rmw(p, next);
    } else {
        old = load(p);
        while (!__atomic_compare_exchange_n(p, &old, next(old), true, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
        }
    }
    put(r, compare ? i.rs : i.rt, old);
}

// CASP: two registers next to each other against two words next to each other.
template <class T>
void pair(const Instruction& i, const Registers& r, T* p, bool guarded) {
    const T want[2] = {static_cast<T>(get(r, i.rs)), static_cast<T>(get(r, i.rs + 1u))};
    const T with[2] = {static_cast<T>(get(r, i.rt)), static_cast<T>(get(r, i.rt + 1u))};
    T old[2];
#if defined(__aarch64__)
    if (!guarded) {
        using Both = std::conditional_t<sizeof(T) == 8, unsigned __int128, uint64_t>;
        constexpr unsigned kHalf = sizeof(T) * 8;
        Both seen = static_cast<Both>(want[1]) << kHalf | want[0];
        const Both put_there = static_cast<Both>(with[1]) << kHalf | with[0];
        __atomic_compare_exchange_n(reinterpret_cast<Both*>(p), &seen, put_there, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        old[0] = static_cast<T>(seen);
        old[1] = static_cast<T>(seen >> kHalf);
    } else
#else
    (void)guarded;  // the PC's tests: the lock is enough
#endif
    {
        const Locked lock(p);
        old[0] = load(p);
        old[1] = load(p + 1);
        if (old[0] == want[0] && old[1] == want[1]) {
            store(p, with[0]);
            store(p + 1, with[1]);
        }
    }
    put(r, i.rs, old[0]);
    put(r, i.rs + 1u, old[1]);
}

void mark(uintptr_t begin, uintptr_t end, uint8_t v) {
    uint8_t* const t = g_regions.load(std::memory_order_relaxed);
    const size_t last = region_of(reinterpret_cast<const void*>(end - 1));
    for (size_t i = region_of(reinterpret_cast<const void*>(begin)); i <= last; ++i) __atomic_store_n(t + i, v, __ATOMIC_RELAXED);
}

// Takes `gone` out of the table; its first and last 2 MiB may be another range's too.
void unmark(const Range& gone) {
    mark(gone.begin, gone.end, 0);
    constexpr uintptr_t kRegion = uintptr_t{1} << kRegionShift;
    const uintptr_t lo = gone.begin & ~(kRegion - 1), hi = (gone.end + kRegion - 1) & ~(kRegion - 1);
    for (const Range& r : g_ranges.list) {
        if (r.begin < hi && lo < r.end) mark(std::max(r.begin, lo), std::min(r.end, hi), 1);
    }
}

}  // namespace

bool enable() {
    if (on()) return true;
    constexpr size_t kBytes = size_t{1} << kIndexBits;
    void* const p = mmap(nullptr, kBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) return false;
#if defined(PR_SET_VMA) && defined(PR_SET_VMA_ANON_NAME)
    prctl(PR_SET_VMA, PR_SET_VMA_ANON_NAME, reinterpret_cast<uintptr_t>(p), kBytes,
          reinterpret_cast<uintptr_t>("machlator uncached memory"));
#endif
    g_regions.store(static_cast<uint8_t*>(p), std::memory_order_release);
    return true;
}

void add(const void* p, size_t bytes) {
    if (!on() || !p || bytes == 0) return;
    const Range r{plain(p), plain(p) + bytes};
    const std::unique_lock lock(g_ranges.mtx);
    auto& l = g_ranges.list;
    // What still stands there was unmapped unseen: the kernel gives an address out once.
    std::vector<Range> stale;
    std::erase_if(l, [&](const Range& o) {
        const bool over = o.begin < r.end && r.begin < o.end;
        if (over) stale.push_back(o);
        return over;
    });
    for (const Range& o : stale) unmark(o);
    l.insert(std::lower_bound(l.begin(), l.end(), r, [](const Range& a, const Range& b) { return a.begin < b.begin; }), r);
    mark(r.begin, r.end, 1);
}

void remove(const void* p) {
    if (!on() || !p) return;
    const std::unique_lock lock(g_ranges.mtx);
    auto& l = g_ranges.list;
    const auto it = std::find_if(l.begin(), l.end(), [&](const Range& r) { return r.begin == plain(p); });
    if (it == l.end()) return;
    const Range gone = *it;
    l.erase(it);
    unmark(gone);
}

bool decode(uint32_t w, Instruction& out) {
    out.rt = w & 31u;
    out.rn = (w >> 5) & 31u;
    out.rs = (w >> 16) & 31u;
    out.bytes = static_cast<uint8_t>(1u << (w >> 30));
    // CAS: size 001000 1 A 1 Rs R 11111 Rn Rt
    if ((w & 0x3FA07C00u) == 0x08A07C00u) {
        out.kind = Instruction::kCas;
        return true;
    }
    // CASP: 0 sz 001000 0 A 1 Rs R 11111 Rn Rt, the first of each pair even
    if ((w & 0xBFA07C00u) == 0x08207C00u) {
        out.kind = Instruction::kCasp;
        out.bytes = (w >> 30) ? 16 : 8;
        return ((out.rs | out.rt) & 1u) == 0;
    }
    // LDADD and its family, SWP: size 111000 A R 1 Rs o3 opc 00 Rn Rt. With o3 only opc 0 is one of them (4 is LDAPR).
    if ((w & 0x3F200C00u) == 0x38200000u) {
        const uint32_t opc = (w >> 12) & 7u;
        if ((w & 0x8000u) != 0 && opc != 0) return false;
        out.kind = (w & 0x8000u) != 0 ? Instruction::kSwp : static_cast<Instruction::Kind>(opc);
        return true;
    }
    return false;
}

bool run(uint32_t word, const Registers& regs, bool refused) {
    Instruction i;
    if (!decode(word, i) || i.rn == 31) return false;
    auto* const at = reinterpret_cast<void*>(*regs.x[i.rn]);
    const bool guarded = refused || contains(at);
    static std::atomic<bool> s_told{false};
    if (guarded && !refused && !s_told.load(std::memory_order_relaxed) && !s_told.exchange(true)) {
        MLR_LOGI("MLR_RUN", "Atomics: the game keeps objects with locks or counters in uncached GPU memory (first at %p)", at);
    }
    if (i.kind == Instruction::kCasp) {
        if (i.bytes == 16) pair(i, regs, static_cast<uint64_t*>(at), guarded);
        else pair(i, regs, static_cast<uint32_t*>(at), guarded);
        return true;
    }
    switch (i.bytes) {
        case 1: one(i, regs, static_cast<uint8_t*>(at), guarded); break;
        case 2: one(i, regs, static_cast<uint16_t*>(at), guarded); break;
        case 4: one(i, regs, static_cast<uint32_t*>(at), guarded); break;
        default: one(i, regs, static_cast<uint64_t*>(at), guarded); break;
    }
    return true;
}

bool on_bus_error(void* ucontext) {
#if defined(__aarch64__)
    if (!ucontext) return false;
    auto& m = static_cast<ucontext_t*>(ucontext)->uc_mcontext;
    Registers r;
    for (unsigned n = 0; n < 31; ++n) r.x[n] = reinterpret_cast<uint64_t*>(&m.regs[n]);
    if (!run(*reinterpret_cast<const uint32_t*>(m.pc), r, true)) return false;
    m.pc += 4;
    return true;
#else
    (void)ucontext;
    return false;
#endif
}

}  // namespace machlator::core::uncached
