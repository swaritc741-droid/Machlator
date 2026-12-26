#pragma once

#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "../core/memory_fault_hook.hpp"

// Large blocks of a program's own malloc zone (malloc_create_zone), cut from one stretch of address space.
//
// Android's allocator gives every block above 64 KiB a mapping of its own with an empty page on both sides: two or three
// of the 65530 mappings Linux allows a process, macOS sets no such limit. A game that keeps its whole heap in a zone holds
// tens of thousands of such blocks, and once the limit is reached every new block fails while gigabytes are free (Hogwarts
// Legacy through nxnative, 2026-12-24: 63093 mappings after half an hour, about 33000 of them for malloc's blocks, then
// "Unreal heap: out of memory in Realloc" with 1.45 GB in use). Here all blocks lie in one mapping.
//
// The stretch is cut into units of 64 KiB, so every block starts on such a boundary (the alignment Unreal asks for); what a
// block does not use of its last unit costs address space only. Free runs of units are kept by size and joined with their
// neighbours; memory of a freed block goes back to the system, except for a few megabytes that wait for the next one.
// Anything that does not fit is left to the system's allocator by the caller (nullptr).
namespace machlator::darwin {

class LargeBlocks {
public:
    static constexpr size_t kUnitShift = 16;
    static constexpr size_t kUnit = size_t{1} << kUnitShift;
    static constexpr size_t kLeast = kUnit;               // smaller ones are malloc's: those have no mapping of their own
    static constexpr size_t kMost = size_t{64} << 20;     // above it a mapping of its own is no loss
    static constexpr size_t kKeep = size_t{32} << 20;     // memory of freed blocks that stays

    struct Stats {
        uint64_t blocks = 0, bytes = 0;        // in use
        uint64_t peak_blocks = 0, peak_bytes = 0;
        uint64_t kept_bytes = 0;               // of freed blocks, still backed
        uint64_t refused = 0;                  // blocks there was no room for
        uint64_t end_bytes = 0, room_bytes = 0;  // address space used so far, and all of it
    };

    // `bytes` of address space at most; less where the process does not get as much. False: none, nothing is ever ours.
    bool open(size_t bytes) {
        pthread_mutex_lock(&m_);
        if (!base_) {
            for (size_t n = bytes & ~(kUnit - 1); n >= (size_t{256} << 20); n /= 2) {
                void* const raw = ::mmap(nullptr, n + kUnit, PROT_READ | PROT_WRITE,
                                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
                if (raw == MAP_FAILED) continue;
                const size_t units = n >> kUnitShift;
                void* const table = ::mmap(nullptr, units * sizeof(Unit), PROT_READ | PROT_WRITE,
                                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
                if (table == MAP_FAILED) {
                    ::munmap(raw, n + kUnit);
                    break;
                }
                // Blocks lie side by side in one mapping here; the kernel must not back a small one with 2 MiB pages.
                ::madvise(raw, n + kUnit, MADV_NOHUGEPAGE);
                units_ = static_cast<uint32_t>(units);
                table_ = static_cast<Unit*>(table);
                bytes_ = n;
                const auto at = (reinterpret_cast<uintptr_t>(raw) + kUnit - 1) & ~(kUnit - 1);
                __atomic_store_n(&base_, at, __ATOMIC_RELEASE);  // last: ours() reads it without the lock
                break;
            }
        }
        pthread_mutex_unlock(&m_);
        return base_ != 0;
    }

    void* address() const { return reinterpret_cast<void*>(base_); }
    size_t address_bytes() const { return bytes_; }

    bool ours(const void* p) const {
        const uintptr_t b = __atomic_load_n(&base_, __ATOMIC_ACQUIRE);
        return b && reinterpret_cast<uintptr_t>(p) - b < bytes_;
    }
    static bool fits(size_t n) { return n >= kLeast && n <= kMost; }

    // `clean`: set when the memory is known to be zero. nullptr: no room, or not a size for here.
    void* take(size_t n, bool* clean = nullptr) {
        if (!fits(n) || !__atomic_load_n(&base_, __ATOMIC_ACQUIRE)) return nullptr;
        const uint32_t want = units_of(n);
        pthread_mutex_lock(&m_);
        uint32_t at = find(want);
        bool dirty = false;
        if (at != kNone) {
            const uint32_t run = table_[at].run, kept = table_[at].kept;
            dirty = kept != 0;
            drop(at);
            if (run > want) put(at + want, run - want, std::min(kept, pages_of(run - want)));
        } else if (units_ - end_ >= want) {
            at = end_;
            end_ += want;
        } else {
            ++stats_.refused;
            pthread_mutex_unlock(&m_);
            return nullptr;
        }
        mark_used(at, want, n);
        pthread_mutex_unlock(&m_);
        if (clean) *clean = !dirty;
        return pointer(at);
    }

    // The bytes a block may hold: whole pages, so a block can grow a little where it is.
    size_t size_of(const void* p) const {
        const Unit* const u = used_unit(p);
        return u ? usable(u->bytes) : 0;
    }

    void give(void* p) {
        const Unit* const u = used_unit(p);
        if (!u) return;  // freed twice, or a pointer into a block: malloc would end the process here, the memory is safe
        const auto at = static_cast<uint32_t>(u - table_);
        // The block is still the caller's: no lock is needed for its memory or its entry.
        const uint32_t run = u->run;
        const size_t backed = usable(u->bytes);
        const bool keep = backed <= (size_t{1} << 20) && __atomic_load_n(&stats_.kept_bytes, __ATOMIC_RELAXED) + backed <= kKeep;
        // To the end of its last unit: behind the block may be bytes of one that lay there before.
        const bool gone = !keep && clear(p, static_cast<size_t>(run) << kUnitShift);
        pthread_mutex_lock(&m_);
        if (table_[at].state != kUsed) {  // two threads freed it at once
            pthread_mutex_unlock(&m_);
            return;
        }
        --stats_.blocks;
        stats_.bytes -= backed;
        release(at, run, gone ? 0 : static_cast<uint32_t>(backed >> kPageShift));
        pthread_mutex_unlock(&m_);
    }

    // Another size in the same place; false: the caller has to move it. A block cut below kLeast moves too.
    bool resize(void* p, size_t n) {
        if (!fits(n)) return false;
        const Unit* const u = used_unit(p);
        if (!u) return false;
        const auto at = static_cast<uint32_t>(u - table_);
        const uint32_t want = units_of(n);
        const size_t before = usable(u->bytes), after = usable(n);
        // What a shrink leaves goes back while the block is still whole.
        const size_t whole = static_cast<size_t>(u->run) << kUnitShift;
        const bool cleaned = after < before && clear(static_cast<char*>(p) + after, whole - after);
        bool ok = true;
        pthread_mutex_lock(&m_);
        const uint32_t run = table_[at].run;
        if (want > run) {
            const uint32_t next = at + run, more = want - run;
            if (next == end_ && units_ - end_ >= more) {
                end_ += more;
            } else if (next < end_ && table_[next].state == kFree && table_[next].run >= more) {
                const uint32_t left = table_[next].run - more;
                const uint32_t kept = table_[next].kept;
                drop(next);
                if (left) put(next + more, left, std::min(kept, pages_of(left)));
            } else {
                ok = false;
            }
        }
        if (ok) {
            table_[at].run = want;
            table_[at].bytes = static_cast<uint32_t>(n);
            stats_.bytes += after;
            stats_.bytes -= before;
            stats_.peak_bytes = std::max(stats_.peak_bytes, stats_.bytes);
            if (want < run) release(at + want, run - want, cleaned ? 0 : pages_of(run - want));
        }
        pthread_mutex_unlock(&m_);
        return ok;
    }

    Stats stats() {
        pthread_mutex_lock(&m_);
        Stats s = stats_;
        s.end_bytes = static_cast<uint64_t>(end_) << kUnitShift;
        s.room_bytes = base_ ? bytes_ : 0;
        pthread_mutex_unlock(&m_);
        return s;
    }

    // Memory of freed blocks goes back to the system too (the phone is short of memory).
    size_t trim() {
        pthread_mutex_lock(&m_);
        const size_t kept = stats_.kept_bytes;
        for (int b = 0; b < kBins && kept; ++b) {
            for (uint32_t i = bins_[b]; i != kNone; i = table_[i].next) {
                Unit& u = table_[i];
                if (!u.kept || !clear(pointer(i), static_cast<size_t>(u.run) << kUnitShift)) continue;
                count_kept(-static_cast<int64_t>(u.kept));
                u.kept = 0;
            }
        }
        const size_t left = stats_.kept_bytes;
        pthread_mutex_unlock(&m_);
        return kept - left;
    }

private:
    static constexpr uint32_t kNone = UINT32_MAX;
    static constexpr int kBins = 48;
    enum State : uint8_t { kInside = 0, kUsed = 1, kFree = 2 };
    // One per unit. The first unit of a run says how long it is; the last one of a free run says where it starts, for the
    // neighbour behind it.
    struct Unit {
        uint32_t run;
        uint32_t bytes;       // of a used block, as asked for
        uint32_t next, prev;  // free runs of one bin
        uint32_t start;       // last unit of a free run: its first one + 1 (0: no free run ends here)
        uint32_t kept;        // a free run: pages of freed blocks in it that are still backed (0: all of it reads as zero)
        State state;
    };

    // The pages go back to the system and read as zero from here on. Not those that have become GPU memory (a Metal buffer over
    // the program's own): they keep what is in them, and the kernel's driver might fill them in wrongly. The run stays dirty.
    static bool clear(void* p, size_t n) { return !core::pages_must_stay(p, n) && ::madvise(p, n, MADV_DONTNEED) == 0; }

    static constexpr size_t kPageShift = 12;
    static uint32_t pages_of(uint32_t units) { return units << (kUnitShift - kPageShift); }
    void count_kept(int64_t pages) {  // give() reads it without the lock
        __atomic_store_n(&stats_.kept_bytes, stats_.kept_bytes + (static_cast<uint64_t>(pages) << kPageShift), __ATOMIC_RELAXED);
    }
    static uint32_t units_of(size_t n) { return static_cast<uint32_t>((n + kUnit - 1) >> kUnitShift); }
    static size_t usable(size_t n) {
        static const size_t page = static_cast<size_t>(::getpagesize());
        return (n + page - 1) & ~(page - 1);
    }
    void* pointer(uint32_t at) const { return reinterpret_cast<void*>(base_ + (static_cast<uintptr_t>(at) << kUnitShift)); }
    const Unit* used_unit(const void* p) const {
        const uintptr_t off = reinterpret_cast<uintptr_t>(p) - base_;
        if (off & (kUnit - 1)) return nullptr;
        const Unit* const u = &table_[off >> kUnitShift];
        return u->state == kUsed ? u : nullptr;
    }
    // Runs of 1 - 16 units have a bin each, above that four per doubling.
    static int bin_of(uint32_t run) {
        if (run <= 16) return static_cast<int>(run) - 1;
        const int top = 31 - __builtin_clz(run);
        return std::min(kBins - 1, 16 + (top - 4) * 4 + static_cast<int>((run >> (top - 2)) & 3));
    }

    // The lowest run among the first ones that are long enough: blocks stay together at the front.
    uint32_t find(uint32_t want) const {
        for (int b = bin_of(want); b < kBins; ++b) {
            uint32_t best = kNone;
            int seen = 0;
            for (uint32_t i = bins_[b]; i != kNone; i = table_[i].next) {
                if (table_[i].run < want) continue;
                best = std::min(best, i);
                if (++seen == 16) break;
            }
            if (best != kNone) return best;
        }
        return kNone;
    }
    void mark_used(uint32_t at, uint32_t run, size_t n) {
        Unit& u = table_[at];
        u.state = kUsed;
        u.run = run;
        u.bytes = static_cast<uint32_t>(n);
        ++stats_.blocks;
        stats_.bytes += usable(n);
        stats_.peak_blocks = std::max(stats_.peak_blocks, stats_.blocks);
        stats_.peak_bytes = std::max(stats_.peak_bytes, stats_.bytes);
    }
    // A run becomes free: with its free neighbours it is one, and at the end the stretch grows from there again.
    void release(uint32_t at, uint32_t run, uint32_t kept) {
        table_[at].state = kInside;
        if (at > 0 && table_[at - 1].start) {
            const uint32_t before = table_[at - 1].start - 1;
            kept += table_[before].kept;
            run += at - before;
            at = before;
            drop(at);
        }
        if (const uint32_t next = at + run; next < end_ && table_[next].state == kFree) {
            kept += table_[next].kept;
            run += table_[next].run;
            drop(next);
        }
        // Units past the end count as clean, so only a clean run is given back to it.
        if (at + run == end_ && !kept) end_ = at;
        else put(at, run, kept);
    }
    void put(uint32_t at, uint32_t run, uint32_t kept) {
        Unit& u = table_[at];
        const int b = bin_of(run);
        u.state = kFree;
        u.run = run;
        u.kept = kept;
        count_kept(kept);
        u.prev = kNone;
        u.next = bins_[b];
        if (u.next != kNone) table_[u.next].prev = at;
        bins_[b] = at;
        table_[at + run - 1].start = at + 1;
    }
    // Out of its bin.
    void drop(uint32_t at) {
        Unit& u = table_[at];
        if (u.prev != kNone) table_[u.prev].next = u.next;
        else bins_[bin_of(u.run)] = u.next;
        if (u.next != kNone) table_[u.next].prev = u.prev;
        table_[at + u.run - 1].start = 0;
        count_kept(-static_cast<int64_t>(u.kept));
        u.state = kInside;
    }

    pthread_mutex_t m_ = PTHREAD_MUTEX_INITIALIZER;  // only the kernel and core::pages_must_stay are called while it is held
    uintptr_t base_ = 0;
    size_t bytes_ = 0;
    uint32_t units_ = 0, end_ = 0;  // units behind end_ were never used, or are as good as new
    Unit* table_ = nullptr;
    uint32_t bins_[kBins] = {kNone, kNone, kNone, kNone, kNone, kNone, kNone, kNone, kNone, kNone, kNone, kNone,
                             kNone, kNone, kNone, kNone, kNone, kNone, kNone, kNone, kNone, kNone, kNone, kNone,
                             kNone, kNone, kNone, kNone, kNone, kNone, kNone, kNone, kNone, kNone, kNone, kNone,
                             kNone, kNone, kNone, kNone, kNone, kNone, kNone, kNone, kNone, kNone, kNone, kNone};
    Stats stats_;
};

}  // namespace machlator::darwin
