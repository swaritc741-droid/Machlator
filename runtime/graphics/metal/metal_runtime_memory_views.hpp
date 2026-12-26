#pragma once

// Which parts of a program's own memory are GPU memory at the moment (metal_runtime_shared_memory.inl): address ranges
// that never overlap. A piece of GPU memory lies at the address it was made for, and may lie at others too: a program
// that maps a part of its memory a second time gets such a view (metal_runtime_shared_views.inl). No Vulkan and no Metal
// here, so the bookkeeping is tested on the PC (tests/test_metal_logic/memory_views_test.cpp).
//
// It took the place of SharedRegionTable in shared_memory_regions.hpp. That file counts towards the shader translator's
// version (tools/translator_id.py), so it stays as it is: a change to it would empty every game's shader cache.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
#include <memory>
#include <utility>
#include <vector>

namespace machlator::gfx::metal {

// Region: has an int `views`, how many ranges of the table lead to it.
template <class Region>
class MemoryViewTable {
public:
    using Ptr = std::shared_ptr<Region>;
    struct Entry {
        uintptr_t start = 0;
        uintptr_t end = 0;
        Ptr region;
        uint64_t offset = 0;  // where in the region `start` is
        bool view = false;    // a second mapping, not the region's own (that one always covers the whole region)
    };

    enum class Fit {
        kInside,    // the whole range lies in one entry: found[0]
        kFree,      // no region is touched
        kCovers,    // the regions in `found` lie wholly inside the range and nowhere else: a new, larger one takes their place
        kPieces,    // anything else: several regions, or a view, or one cut by the range's edge
    };
    Fit fit(uintptr_t lo, uintptr_t hi, std::vector<Entry>& found) const {
        found = touching(lo, hi);
        if (found.empty()) return Fit::kFree;
        if (found.size() == 1 && found[0].start <= lo && hi <= found[0].end) return Fit::kInside;
        for (const Entry& e : found) {
            if (e.start < lo || e.end > hi || e.region->views != 1) return Fit::kPieces;
        }
        return Fit::kCovers;
    }

    // Every range that shares a byte with [lo, hi), in order.
    std::vector<Entry> touching(uintptr_t lo, uintptr_t hi) const {
        std::vector<Entry> out;
        if (lo >= hi) return out;
        auto it = by_start_.upper_bound(lo);
        if (it != by_start_.begin()) {
            auto before = std::prev(it);
            if (before->second.end > lo) it = before;
        }
        for (; it != by_start_.end() && it->first < hi; ++it) out.push_back(it->second);
        return out;
    }

    // [lo, hi) split at the ranges' edges, in order: parts of regions and, with a null region, what lies between them.
    std::vector<Entry> pieces(uintptr_t lo, uintptr_t hi) const {
        std::vector<Entry> out;
        uintptr_t at = lo;
        for (const Entry& e : touching(lo, hi)) {
            if (e.start > at) out.push_back(Entry{at, e.start, nullptr, 0, false});
            const uintptr_t from = std::max(lo, e.start), to = std::min(hi, e.end);
            out.push_back(Entry{from, to, e.region, e.offset + (from - e.start), e.view});
            at = to;
        }
        if (at < hi) out.push_back(Entry{at, hi, nullptr, 0, false});
        return out;
    }

    // A region at its own address.
    void add(uintptr_t lo, uintptr_t hi, Ptr region) { put(Entry{lo, hi, std::move(region), 0, false}); }
    // [lo, hi) shows the region from `offset` on. Joined with the views beside it where they go on in the same region.
    void add_view(uintptr_t lo, uintptr_t hi, Ptr region, uint64_t offset) {
        Entry e{lo, hi, std::move(region), offset, true};
        auto it = by_start_.lower_bound(lo);
        if (it != by_start_.end() && it->second.view && it->second.start == e.end && it->second.region == e.region &&
            it->second.offset == e.offset + (e.end - e.start)) {
            e.end = it->second.end;
            --e.region->views;
            it = by_start_.erase(it);
        }
        if (it != by_start_.begin()) {
            Entry& before = std::prev(it)->second;
            if (before.view && before.end == e.start && before.region == e.region &&
                e.offset == before.offset + (before.end - before.start)) {
                before.end = e.end;
                return;
            }
        }
        put(std::move(e));
    }
    void remove(uintptr_t lo) {
        const auto it = by_start_.find(lo);
        if (it == by_start_.end()) return;
        --it->second.region->views;
        by_start_.erase(it);
    }
    // Takes [lo, hi) out of the entry that starts at `start`; what is left of it on both sides become (or stay) views.
    void cut(uintptr_t start, uintptr_t lo, uintptr_t hi) {
        const auto it = by_start_.find(start);
        if (it == by_start_.end()) return;
        const Entry e = it->second;
        remove(start);
        if (e.start < lo) put(Entry{e.start, std::min(lo, e.end), e.region, e.offset, true});
        if (hi < e.end) {
            const uintptr_t from = std::max(hi, e.start);
            put(Entry{from, e.end, e.region, e.offset + (from - e.start), true});
        }
    }
    size_t size() const { return by_start_.size(); }

private:
    void put(Entry e) {
        ++e.region->views;
        const uintptr_t at = e.start;
        by_start_[at] = std::move(e);
    }
    std::map<uintptr_t, Entry> by_start_;
};

}  // namespace machlator::gfx::metal
