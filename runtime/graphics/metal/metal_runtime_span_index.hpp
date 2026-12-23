#pragma once

// Ordered live-span offsets of one resource kind of a Metal placement heap. The key is (offset, handle), so removal
// is exact even when many spans share an offset. for_overlap_candidates() uses the longest length ever inserted
// (a conservative bound, never shrunk) to bound how far back an overlap can start; it may still yield spans that end
// before the query, which the caller checks.
// Only the audit index lives here: the spans themselves and their payloads stay with the caller.

#include <cstddef>
#include <cstdint>
#include <set>
#include <utility>

namespace machlator::gfx::metal {

class SpanOffsetIndex {
public:
    void insert(uint64_t off, uint64_t len, uint64_t handle) {
        by_off_.emplace(off, handle);
        if (len > max_len_) max_len_ = len;
    }

    void erase(uint64_t off, uint64_t handle) { by_off_.erase(Key(off, handle)); }

    template <typename F>
    void for_overlap_candidates(uint64_t off, uint64_t end, F&& fn) const {
        const uint64_t first = off > max_len_ ? off - max_len_ : 0;
        for (auto it = by_off_.lower_bound(Key(first, 0)); it != by_off_.end() && it->first < end; ++it) {
            fn(it->first, it->second);
        }
    }

    size_t size() const { return by_off_.size(); }
    uint64_t max_len() const { return max_len_; }

private:
    using Key = std::pair<uint64_t, uint64_t>;  // offset, handle
    std::set<Key> by_off_;
    uint64_t max_len_ = 0;
};

}  // namespace machlator::gfx::metal
