#pragma once

#include <sched.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <mutex>
#include <shared_mutex>
#include <vector>

// GPU memory the CPU reaches past its caches. Arm's Mali driver has no memory that is both cached and coherent on chips
// whose GPU does not look into the CPU's caches, so an MTLBuffer the game writes is uncached there. A Mac's never is: NBA
// 2K26 keeps whole objects with their locks in a 64 MiB buffer. Loads and stores work, but such a chip has no atomic
// instructions for that memory: `casal` ended the game with SIGBUS (BUS_OBJERR, issue 178), and on other phones the log ends
// at that place because the phone restarted (issues 192 and 193).
//
// So atomics on it are done here: a load and a store under a lock in ordinary memory. Everybody who does an atomic there
// has to come this way. The game's own instructions do through stubs (game/uncached_atomics.cpp), the runtime's locks on
// the game's memory through cas() and rmw() below, and what is left through on_bus_error(), where the chip reports the
// fault. Plain stores need nothing: a value that does not change is not written, so an exchange that finds a lock taken
// cannot undo the release that comes at the same moment.
namespace machlator::core::uncached {

// A byte for every 2 MiB of the address space, not 0 where such memory is mapped: what every atomic asks first. The top
// byte of an address is a tag and does not count.
constexpr unsigned kRegionShift = 21, kIndexBits = 27;

inline std::atomic<uint8_t*> g_regions{nullptr};  // null: off

struct Range {
    uintptr_t begin, end;
};
// Sorted, apart from each other; never destroyed: the game's threads outlive main.
struct Ranges {
    std::shared_mutex mtx;
    std::vector<Range> list;
};
inline Ranges& g_ranges = *new Ranges;

inline size_t region_of(const void* p) {
    return (reinterpret_cast<uintptr_t>(p) >> kRegionShift) & ((size_t{1} << kIndexBits) - 1);
}

// Before the game's code is loaded. False: no address space for the table.
bool enable();
inline bool on() { return g_regions.load(std::memory_order_relaxed) != nullptr; }

// Memory that was mapped uncached, and that is unmapped (before it is).
void add(const void* p, size_t bytes);
void remove(const void* p);

// `p` may be such memory (the same 2 MiB), and: it is.
inline bool maybe(const void* p) {
    const uint8_t* const t = g_regions.load(std::memory_order_relaxed);
    return __builtin_expect(t != nullptr, 0) && __atomic_load_n(t + region_of(p), __ATOMIC_RELAXED) != 0;
}
inline bool contains(const void* p) {
    const uintptr_t a = reinterpret_cast<uintptr_t>(p) & 0x00FFFFFFFFFFFFFFull;
    const std::shared_lock lock(g_ranges.mtx);
    const auto& l = g_ranges.list;
    const auto it = std::upper_bound(l.begin(), l.end(), a, [](uintptr_t v, const Range& r) { return v < r.begin; });
    return it != l.begin() && a < std::prev(it)->end;
}
inline bool holds(const void* p) { return maybe(p) && contains(p); }

struct alignas(64) LockWord {
    std::atomic<uint32_t> v{0};
};
inline LockWord g_locks[256];

// The lock over the 16 bytes `p` lies in.
class Locked {
public:
    explicit Locked(const void* p) : word_(of(p)) {
        for (unsigned spins = 0; word_.exchange(1, std::memory_order_acquire) != 0;) {
            while (word_.load(std::memory_order_relaxed) != 0) {
                if (++spins > 100) sched_yield();
            }
        }
        // The memory itself is read and written plainly; the fences order it with everything else for the other cores.
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }
    ~Locked() {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        word_.store(0, std::memory_order_release);
    }
    Locked(const Locked&) = delete;
    Locked& operator=(const Locked&) = delete;

private:
    static std::atomic<uint32_t>& of(const void* p) {
        const uint64_t a = (reinterpret_cast<uintptr_t>(p) & 0x00FFFFFFFFFFFFFFull) >> 4;
        return g_locks[(a * 0x9E3779B97F4A7C15ull) >> 56].v;
    }
    std::atomic<uint32_t>& word_;
};

// For the runtime's own atomics on the game's memory, where holds() says yes. The old value; the new one is change(old).
template <class T, class Change>
T rmw(T* p, Change change) {
    const Locked lock(p);
    const T old = __atomic_load_n(p, __ATOMIC_RELAXED);
    const T now = change(old);
    if (now != old) __atomic_store_n(p, now, __ATOMIC_RELAXED);
    return old;
}
template <class T>
bool cas(T* p, T want, T put) {
    return rmw(p, [&](T v) { return v == want ? put : v; }) == want;
}

// One atomic instruction of ARMv8.1 (CAS, CASP, LDADD and its family, SWP).
struct Instruction {
    enum Kind : uint8_t { kAdd, kClr, kEor, kSet, kSmax, kSmin, kUmax, kUmin, kSwp, kCas, kCasp } kind;
    uint8_t bytes;       // of the memory, 1 - 16
    uint8_t rs, rt, rn;  // 31: xzr; for rn sp
};
bool decode(uint32_t word, Instruction& out);

// Where the registers of the interrupted code are kept.
struct Registers {
    uint64_t* x[31];
};
// Does what `word` would: under the lock when its address is uncached memory (or `refused`: the CPU has just said so), as
// a real atomic when not. False: not such an instruction.
bool run(uint32_t word, const Registers& regs, bool refused = false);

// SIGBUS, BUS_OBJERR: when the instruction is such an atomic, does it and moves on behind it. `ucontext`: ucontext_t*.
bool on_bus_error(void* ucontext);

}  // namespace machlator::core::uncached
