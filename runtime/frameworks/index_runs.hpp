#pragma once
// The numbers of an NSIndexSet: runs [start, end) of indexes, kept apart and in order. No Objective-C here, so that
// tests/test_layer can check it as it is.

#include <cstdint>
#include <iterator>
#include <map>

namespace machlator::frameworks {

class IndexRuns {
public:
    using Runs = std::map<uint64_t, uint64_t>;  // start -> end
    static constexpr uint64_t kNone = static_cast<uint64_t>(INT64_MAX);  // NSNotFound

    const Runs& runs() const { return runs_; }
    bool operator==(const IndexRuns& o) const { return runs_ == o.runs_; }
    void clear() { runs_.clear(); }

    void add(uint64_t at, uint64_t n) {
        if (n == 0) return;
        uint64_t start = at, end = end_of(at, n);
        auto it = runs_.upper_bound(start);
        if (it != runs_.begin() && std::prev(it)->second >= start) --it;  // touches the run before
        while (it != runs_.end() && it->first <= end) {
            start = it->first < start ? it->first : start;
            end = it->second > end ? it->second : end;
            it = runs_.erase(it);
        }
        runs_.emplace(start, end);
    }
    void remove(uint64_t at, uint64_t n) {
        if (n == 0) return;
        const uint64_t end = end_of(at, n);
        auto it = runs_.upper_bound(at);
        if (it != runs_.begin() && std::prev(it)->second > at) --it;
        while (it != runs_.end() && it->first < end) {
            const auto [a, b] = *it;
            it = runs_.erase(it);
            if (a < at) runs_.emplace(a, at);
            if (b > end) runs_.emplace(end, b);
        }
    }
    void add(const IndexRuns& o) {
        const Runs from = o.runs_;  // may be this very set
        for (const auto& [a, b] : from) add(a, b - a);
    }
    void remove(const IndexRuns& o) {
        const Runs from = o.runs_;
        for (const auto& [a, b] : from) remove(a, b - a);
    }

    // How many of [at, at + n) are in the set.
    uint64_t count_in(uint64_t at, uint64_t n) const {
        const uint64_t end = end_of(at, n);
        uint64_t sum = 0;
        auto it = runs_.upper_bound(at);
        if (it != runs_.begin()) --it;
        for (; it != runs_.end() && it->first < end; ++it) {
            const uint64_t a = it->first > at ? it->first : at, b = it->second < end ? it->second : end;
            if (b > a) sum += b - a;
        }
        return sum;
    }
    uint64_t count() const {
        uint64_t sum = 0;
        for (const auto& [a, b] : runs_) sum += b - a;
        return sum;
    }
    bool has(uint64_t i) const { return count_in(i, 1) == 1; }
    uint64_t first() const { return runs_.empty() ? kNone : runs_.begin()->first; }
    uint64_t last() const { return runs_.empty() ? kNone : runs_.rbegin()->second - 1; }
    // The nearest index that is not below / not above `i`.
    uint64_t at_or_after(uint64_t i) const {
        if (has(i)) return i;
        const auto it = runs_.upper_bound(i);
        return it == runs_.end() ? kNone : it->first;
    }
    uint64_t at_or_before(uint64_t i) const {
        if (has(i)) return i;
        const auto it = runs_.upper_bound(i);
        return it == runs_.begin() ? kNone : std::prev(it)->second - 1;
    }

private:
    static uint64_t end_of(uint64_t at, uint64_t n) { return n > UINT64_MAX - at ? UINT64_MAX : at + n; }
    Runs runs_;
};

}  // namespace machlator::frameworks
