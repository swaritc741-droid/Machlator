#pragma once

// Which big blocks of heap memory are held ready for the game's next MTLHeap (MACHLATOR_HEAP_RESERVE=1). The decisions
// only: the memory, the thread and the lock are in metal_runtime_mem_heap_reserve.inl, a test on the PC in
// tests/test_metal_logic/heap_reserve_test.cpp.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace machlator::gfx {

class HeapReserve {
public:
    struct Key {
        uint64_t size = 0;
        uint32_t type = 0;  // memory type
        bool operator==(const Key&) const = default;
    };
    struct Held {
        Key key;
        uint64_t mem = 0;  // VkDeviceMemory
    };
    static constexpr uint64_t kLeastSize = 256ULL << 20;  // smaller blocks cost too little to hold memory for
    static constexpr size_t kMost = 2;                    // blocks held, one for each of the last sizes asked for
    // MemAvailable, MiB. Under kFloor one block goes a time, under kSevere all of them. One is made only when kFloor and
    // kMargin stay free after it: without the margin a block made at the floor would go again at once.
    static constexpr long kFloor = 1536, kSevere = 1024, kMargin = 384;

    static constexpr bool worth_holding(uint64_t size) { return size >= kLeastSize; }

    // The game needs a block: a held one (0 = none). Its size counts as the one used last; blocks of a size that falls out
    // of the list for it go to `out`.
    uint64_t take(const Key& k, std::vector<Held>& out) {
        std::erase(sizes_, k);
        sizes_.push_back(k);
        while (sizes_.size() > kMost) {
            const Key old = sizes_.front();
            sizes_.erase(sizes_.begin());
            give(old, out);
        }
        looking_ = true;
        for (auto it = held_.begin(); it != held_.end(); ++it) {
            if (it->key != k) continue;
            const uint64_t mem = it->mem;
            held_.erase(it);
            return mem;
        }
        return 0;
    }

    // `left`: MemAvailable, -1 = not known. What the phone needs back goes to `out`: the block of the size that was not
    // asked for the longest, or all of them.
    void shed(long left, std::vector<Held>& out) {
        if (left < 0 || left >= kFloor) return;
        if (left < kSevere) {
            clear(out);
            return;
        }
        for (const Key& k : sizes_) {
            if (give(k, out)) return;
        }
    }

    // Is there a block to make, and room for it? The size asked for last comes first. "No" stands until the next take().
    bool next(long left, Key& k) {
        if (!looking_) return false;
        for (auto it = sizes_.rbegin(); it != sizes_.rend(); ++it) {
            if (holds(*it)) continue;
            if (left < 0 || left - static_cast<long>(it->size >> 20) < kFloor + kMargin) break;
            k = *it;
            return true;
        }
        looking_ = false;
        return false;
    }
    // The block next() asked for, made without the lock. False: nobody wants it any more, or there was no memory (0).
    bool add(const Key& k, uint64_t mem) {
        if (mem == 0) {
            looking_ = false;
            return false;
        }
        if (holds(k) || std::find(sizes_.begin(), sizes_.end(), k) == sizes_.end()) return false;
        held_.push_back({k, mem});
        return true;
    }

    // Everything held, and none is made until the next take() (the phone asked for memory).
    void clear(std::vector<Held>& out) {
        out.insert(out.end(), held_.begin(), held_.end());
        held_.clear();
        looking_ = false;
    }

    bool looking() const { return looking_; }
    size_t count() const { return held_.size(); }
    uint64_t bytes() const {
        uint64_t b = 0;
        for (const Held& h : held_) b += h.key.size;
        return b;
    }

private:
    bool holds(const Key& k) const {
        return std::any_of(held_.begin(), held_.end(), [&](const Held& h) { return h.key == k; });
    }
    bool give(const Key& k, std::vector<Held>& out) {
        for (auto it = held_.begin(); it != held_.end(); ++it) {
            if (it->key != k) continue;
            out.push_back(*it);
            held_.erase(it);
            return true;
        }
        return false;
    }

    std::vector<Key> sizes_;  // the last sizes asked for, the oldest first
    std::vector<Held> held_;
    bool looking_ = false;    // there may be one to make
};

}  // namespace machlator::gfx
