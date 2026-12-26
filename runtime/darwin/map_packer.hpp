#pragma once

#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <utility>
#include <vector>

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

// Small anonymous mappings of a game, placed one right beside the other.
//
// Linux gives a process 65530 mappings, macOS sets no such limit. Neighbours with the same rights and name are one mapping
// to Linux, but a game that carries a Windows allocator over never has any: it maps 64 KiB more than it needs, takes the
// 64 KiB aligned part and unmaps the rest. The kernel places mappings from the top down, so beside every block a hole stays
// that is too small for the next one (Assassin's Creed Shadows, 2026-12-23: 41120 blocks were 39342 mappings, 55300 in the
// whole process). Here a block goes right above the one before, or into the smallest hole that has room for it; the game's
// own cutting then leaves blocks that touch.
//
// Nothing is reserved and nothing is ever mapped over: a place is only asked for with MAP_FIXED_NOREPLACE, and one that
// somebody else has taken meanwhile is forgotten. The kernel's own placements start at the far end of the same room.
namespace machlator::darwin {

class MapPacker {
public:
    // Blocks that can hold no 2 MiB page: those the kernel may back with one stay where the kernel puts them.
    static constexpr size_t kLargest = (size_t{2} << 20) - 1;
    static constexpr uintptr_t kAlign = 16384;  // macOS's page: every mapping starts on one

    struct Stats {
        uint64_t placed = 0;    // blocks, of the run
        uint64_t refilled = 0;  // of those, into a hole
        uint64_t taken = 0;     // places somebody else had taken
        size_t arenas = 0, holes = 0;
        uint64_t hole_bytes = 0;
    };

    // A new private anonymous mapping of `len` bytes; MAP_FAILED: no place here, the caller lets the kernel choose.
    void* map(size_t len, int prot, int flags) {
        const auto page = static_cast<size_t>(::getpagesize());
        if (len == 0 || len > kLargest || off_.load(std::memory_order_relaxed)) return MAP_FAILED;
        len = (len + page - 1) & ~(page - 1);
        for (int tries = 0; tries < 8; ++tries) {
            bool hole = false;
            uintptr_t want = 0;
            {
                std::lock_guard lock(m_);
                want = take_locked(len, page, &hole);
            }
            if (!want) return MAP_FAILED;
            void* const p = ::mmap(reinterpret_cast<void*>(want), len, prot, flags | MAP_FIXED_NOREPLACE, -1, 0);
            const int err = errno;
            if (p == reinterpret_cast<void*>(want)) {
                // The blocks become one large mapping, which the kernel could back with 2 MiB pages: memory the game never
                // asked for. Apart they never had one.
                ::madvise(p, len, MADV_NOHUGEPAGE);
                std::lock_guard lock(m_);
                ++stats_.placed;
                if (hole) ++stats_.refilled;
                return p;
            }
            if (p != MAP_FAILED) {  // a kernel before 4.17 takes the flag for a mere hint
                ::munmap(p, len);
                off_.store(true, std::memory_order_relaxed);
                return MAP_FAILED;
            }
            std::lock_guard lock(m_);
            if (err != EEXIST) {  // no memory, or no mapping left
                give_locked(want, want + len);
                errno = err;
                return MAP_FAILED;
            }
            ++stats_.taken;
            // At the growing end: the room is used up from the other side as well, the next block opens another one.
            if (!hole) close_locked(want);
        }
        return MAP_FAILED;
    }

    // [start, start + len) is unmapped: room again, if it lies in ours.
    void unmapped(uintptr_t start, size_t len) {
        const auto page = static_cast<size_t>(::getpagesize());
        const uintptr_t end = start + ((len + page - 1) & ~(page - 1));
        if (end <= start) return;
        std::lock_guard lock(m_);
        give_locked(start, end);
    }

    Stats stats() {
        std::lock_guard lock(m_);
        Stats s = stats_;
        s.arenas = arenas_.size();
        s.holes = holes_.size();
        for (const auto& [at, n] : holes_) s.hole_bytes += n;
        return s;
    }

private:
    // Address space the blocks grow into from `begin`; from `tail` on nothing of ours was ever there.
    struct Arena {
        uintptr_t begin, tail, end;
    };
    static constexpr size_t kArenaBytes = size_t{32} << 30, kMostArenas = 8;

    static uintptr_t up(uintptr_t a) { return (a + kAlign - 1) & ~(kAlign - 1); }

    void add_hole(uintptr_t s, uintptr_t e) {
        if (s >= e) return;
        holes_[s] = e - s;
        by_len_.emplace(e - s, s);
    }
    std::map<uintptr_t, size_t>::iterator drop_hole(std::map<uintptr_t, size_t>::iterator it) {
        by_len_.erase({it->second, it->first});
        return holes_.erase(it);
    }

    // The place for `len` bytes, no longer free here; 0 = none.
    uintptr_t take_locked(size_t len, size_t page, bool* hole) {
        // The smallest hole with room. One of at least len + slack always has it, a smaller one if it starts right.
        const size_t slack = kAlign > page ? kAlign - page : 0;
        auto it = by_len_.lower_bound({len, 0});
        for (int look = 0; it != by_len_.end(); ++look) {
            const uintptr_t hs = it->second, he = hs + it->first, s = up(hs);
            if (s + len <= he) {
                drop_hole(holes_.find(hs));
                add_hole(hs, s);
                add_hole(s + len, he);
                *hole = true;
                return s;
            }
            if (look == 16 && it->first < len + slack) it = by_len_.lower_bound({len + slack, 0});
            else ++it;
        }
        *hole = false;
        for (int fresh = 0; fresh < 2; ++fresh) {
            if (!arenas_.empty()) {
                Arena& a = arenas_.back();
                const uintptr_t s = up(a.tail);
                if (s + len <= a.end) {
                    add_hole(a.tail, s);
                    a.tail = s + len;
                    return s;
                }
            }
            if (!open_locked()) break;
        }
        return 0;
    }

    bool open_locked() {
        if (arenas_.size() >= kMostArenas) return false;
        for (size_t n = kArenaBytes; n >= (size_t{1} << 30); n /= 4) {
            void* const p = ::mmap(nullptr, n, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
            if (p == MAP_FAILED) continue;
            ::munmap(p, n);
            const auto at = reinterpret_cast<uintptr_t>(p);
            if (at < (uintptr_t{1} << 32)) return false;  // __PAGEZERO of a Mac process, the Java heap on Android
            for (const Arena& a : arenas_) {
                if (at < a.tail && a.begin < at + n) return false;  // memory of ours went without unmapped() being told
            }
            arenas_.push_back({up(at), up(at), at + n});
            return true;
        }
        return false;
    }

    // Nothing more is placed at the growing end `at` of the last arena; its holes stay in use.
    void close_locked(uintptr_t at) {
        if (arenas_.empty()) return;
        Arena& a = arenas_.back();
        if (at < a.begin || at >= a.end) return;
        a.end = a.tail;
    }

    void give_locked(uintptr_t start, uintptr_t end) {
        for (Arena& a : arenas_) {
            uintptr_t s = start > a.begin ? start : a.begin, e = end < a.tail ? end : a.tail;
            if (s >= e) continue;
            auto it = holes_.lower_bound(s);
            if (it != holes_.begin()) {
                const auto prev = std::prev(it);
                if (prev->first >= a.begin && prev->first + prev->second >= s) it = prev;
            }
            while (it != holes_.end() && it->first <= e && it->first >= a.begin && it->first < a.tail) {
                if (it->first < s) s = it->first;
                if (it->first + it->second > e) e = it->first + it->second;
                it = drop_hole(it);
            }
            if (e == a.tail && a.tail != a.end) a.tail = s;  // the growing end goes back
            else add_hole(s, e);
        }
    }

    std::atomic<bool> off_{false};
    std::mutex m_;  // a leaf: no call out of here while it is held but the kernel's
    std::vector<Arena> arenas_;
    std::map<uintptr_t, size_t> holes_;              // start -> length, inside [begin, tail) of one arena
    std::set<std::pair<size_t, uintptr_t>> by_len_;  // the same holes by length
    Stats stats_;
};

}  // namespace machlator::darwin
