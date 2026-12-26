#pragma once

// A device's memory that lies in many small mappings, in few again (metal_runtime_shared_joins.inl).
//
// A program that learns what its CPU writes by write-protecting pages cuts a mapping in up to three with every page. Linux
// joins ordinary memory again once the protection is the same on both sides; a device's memory (KGSL) it never joins, so
// every place ever cut stays. Elden Ring's 2.2 GB of GPU memory: 700 mappings, a minute later 6,400, two minutes later
// 9,500, and Linux allows a process 65,530.
//
// How: the piece is mapped a second time at some free place in one mapping, every page of it touched there (see
// metal_runtime_second_view.hpp for why), its parts get the protection they have at the program's address, and each part
// moves there in place of the old ones. It is the same memory at both places, so nothing the program or the GPU writes
// meanwhile is lost, and no moment comes at which a write-protected page can be written unnoticed.
//
// Only POSIX calls here, tested on the PC with a shared file (tests/test_metal_logic/one_piece_test.cpp).

#include "metal_runtime_second_view.hpp"

#include <algorithm>
#include <cstdlib>
#include <vector>

namespace machlator::gfx::metal {

// The protection of every page of a range.
class PageProtections {
public:
    static constexpr uint8_t kUnknown = 0xff;
    struct Part {
        uintptr_t lo = 0, hi = 0;
        int prot = 0;
    };

    PageProtections(uintptr_t lo, uintptr_t hi, size_t page) : lo_(lo), page_(page), prot_((hi - lo) / page, kUnknown) {}

    uintptr_t lo() const { return lo_; }
    uintptr_t hi() const { return lo_ + prot_.size() * page_; }

    void set(uintptr_t lo, uintptr_t hi, int prot) {
        lo = std::max(lo, lo_);
        hi = std::min(hi, this->hi());
        if (lo >= hi) return;
        std::fill(prot_.begin() + static_cast<ptrdiff_t>((lo - lo_) / page_),
                  prot_.begin() + static_cast<ptrdiff_t>((hi - lo_ + page_ - 1) / page_), static_cast<uint8_t>(prot));
    }
    // Neighbours with the same protection are one part. Empty when a page's protection is not known.
    std::vector<Part> parts() const {
        std::vector<Part> out;
        for (size_t i = 0; i < prot_.size(); ++i) {
            if (prot_[i] == kUnknown) return {};
            const uintptr_t at = lo_ + i * page_;
            if (out.empty() || out.back().prot != prot_[i]) out.push_back({at, at, prot_[i]});
            out.back().hi = at + page_;
        }
        return out;
    }

private:
    uintptr_t lo_;
    size_t page_;
    std::vector<uint8_t> prot_;
};

// [from, from + len) of an object, mapped in one mapping at a place of its own with all its pages there.
class OnePiece {
public:
    OnePiece(const MemoryObject& o, size_t from, size_t len, size_t page) : len_(len) {
        void* const p = map_piece(o, from, len, nullptr, page);
        if (p != MAP_FAILED) base_ = static_cast<uint8_t*>(p);
    }
    ~OnePiece() {
        if (base_ && moved_ < len_) ::munmap(base_ + moved_, len_ - moved_);
    }
    OnePiece(const OnePiece&) = delete;
    OnePiece& operator=(const OnePiece&) = delete;

    bool ready() const { return base_ != nullptr; }

    // To the parts' addresses, which are one range as long as the piece and hold the same memory now. false: errno says
    // why; what has not moved is there as it was.
    bool move_to(const std::vector<PageProtections::Part>& parts) {
        if (!base_ || moved_ != 0 || parts.empty() || parts.back().hi - parts.front().lo != len_) {
            errno = EINVAL;
            return false;
        }
        const uintptr_t lo = parts.front().lo;
        for (const auto& p : parts) {
            if (p.prot != (PROT_READ | PROT_WRITE) && ::mprotect(base_ + (p.lo - lo), p.hi - p.lo, p.prot) != 0) return false;
        }
        for (const auto& p : parts) {
            const size_t n = p.hi - p.lo;
            if (::mremap(base_ + (p.lo - lo), n, n, MREMAP_MAYMOVE | MREMAP_FIXED, reinterpret_cast<void*>(p.lo)) == MAP_FAILED) {
                return false;
            }
            moved_ += n;
        }
        return true;
    }

private:
    uint8_t* base_ = nullptr;
    size_t len_ = 0, moved_ = 0;
};

// The range and the protection of a line of /proc/self/maps. Twenty thousand of them are read at a time: no sscanf.
inline bool range_of_line(const char* line, uintptr_t& lo, uintptr_t& hi, int& prot) {
    char* end = nullptr;
    lo = std::strtoull(line, &end, 16);
    if (end == line || *end != '-') return false;
    const char* const second = end + 1;
    hi = std::strtoull(second, &end, 16);
    if (end == second || *end != ' ' || hi <= lo) return false;
    for (int i = 1; i <= 4; ++i) {
        if (end[i] == '\0') return false;
    }
    prot = (end[1] == 'r' ? PROT_READ : 0) | (end[2] == 'w' ? PROT_WRITE : 0) | (end[3] == 'x' ? PROT_EXEC : 0);
    return true;
}

}  // namespace machlator::gfx::metal
