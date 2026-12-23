#pragma once

// Which parts of a program's own memory are GPU memory at the moment (metal_runtime_shared_memory.inl): address ranges
// that never overlap. No Vulkan and no Metal here, so the bookkeeping is tested on the PC
// (tests/test_metal_logic/shared_memory_regions_test.cpp).

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <map>
#include <memory>
#include <vector>

namespace machlator::gfx::metal {

template <class Region>
class SharedRegionTable {
public:
    using Ptr = std::shared_ptr<Region>;
    struct Entry {
        uintptr_t start = 0;
        uintptr_t end = 0;
        Ptr region;
    };

    enum class Fit {
        kInside,    // the whole range lies in one region: found[0]
        kFree,      // no region is touched
        kCovers,    // the regions in `found` lie wholly inside the range: a new, larger one takes their place
        kOverlaps,  // a region is cut by the range's edge
    };
    Fit fit(uintptr_t lo, uintptr_t hi, std::vector<Entry>& found) const {
        found = touching(lo, hi);
        if (found.empty()) return Fit::kFree;
        if (found.size() == 1 && found[0].start <= lo && hi <= found[0].end) return Fit::kInside;
        for (const Entry& e : found) {
            if (e.start < lo || e.end > hi) return Fit::kOverlaps;
        }
        return Fit::kCovers;
    }

    // Every region that shares a byte with [lo, hi), in order.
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

    void add(uintptr_t lo, uintptr_t hi, Ptr region) { by_start_[lo] = Entry{lo, hi, std::move(region)}; }
    void remove(uintptr_t lo) { by_start_.erase(lo); }
    size_t size() const { return by_start_.size(); }

private:
    std::map<uintptr_t, Entry> by_start_;
};

// One line of /proc/self/maps, as far as moving memory needs it.
struct MapsLine {
    uintptr_t lo = 0, hi = 0;
    bool read = false, write = false, exec = false;
    bool shared = false;  // a file's or a device's pages: others may see them too
};
struct MemoryPart {
    uintptr_t lo = 0, hi = 0;
};
// Can the contents of [lo, hi) move to other pages? `next` gives the lines in address order (false: no more), `ours`
// says whether shared pages are a region of ours. Yes when the range is mapped without a gap, all of it readable, none
// of it executed or shared with somebody else, and some of it writable: memory that is read-only as a whole is a file's
// or a finished upload's. `read_only`: its parts the program has write-protected (to find out what is written there).
template <class Next, class Ours>
bool movable_memory(uintptr_t lo, uintptr_t hi, Next&& next, Ours&& ours, std::vector<MemoryPart>& read_only) {
    read_only.clear();
    uintptr_t at = lo;
    bool writable = false;
    MapsLine l;
    while (at < hi && next(l)) {
        if (l.hi <= at) continue;
        const uintptr_t end = l.hi < hi ? l.hi : hi;
        if (l.lo > at || !l.read || l.exec || (l.shared && !ours(at, end))) return false;
        if (l.write) {
            writable = true;
        } else if (!read_only.empty() && read_only.back().hi == at) {
            read_only.back().hi = end;
        } else {
            read_only.push_back({at, end});
        }
        at = end;
    }
    return at >= hi && lo < hi && writable;
}

// A few words of every page of a range, noted before its contents move. differing() reads every page at the new place,
// which is half of its purpose (see make_region: no page may be left untouched), and counts those that hold something else.
class PageMarks {
public:
    PageMarks(const void* from, size_t size, size_t page) : page_(page), marks_((size + page - 1) / page) {
        for (size_t i = 0; i < marks_.size(); ++i) marks_[i] = mark(from, i, size);
        size_ = size;
    }
    size_t differing(const void* at, size_t& first) const {
        size_t n = 0;
        for (size_t i = 0; i < marks_.size(); ++i) {
            if (mark(at, i, size_) == marks_[i]) continue;
            if (n++ == 0) first = i;
        }
        return n;
    }
    size_t pages() const { return marks_.size(); }

private:
    uint64_t mark(const void* base, size_t i, size_t size) const {
        const auto* p = static_cast<const uint8_t*>(base) + i * page_;
        const size_t end = std::min(page_, size - i * page_);
        uint64_t h = 0xcbf29ce484222325ull;
        for (size_t at = 0; at + 8 <= end; at += 256) {
            uint64_t w = 0;
            std::memcpy(&w, p + at, 8);
            h = (h ^ w) * 0x100000001b3ull;
            h ^= h >> 29;
        }
        return h;
    }
    size_t page_, size_ = 0;
    std::vector<uint64_t> marks_;
};

}  // namespace machlator::gfx::metal
