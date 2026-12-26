#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

// Blocks as a Mac's malloc gives them: at a multiple of 16 bytes, the smallest too. Android's allocator does the same on
// most phones, but not on all: on an OPPO tablet with Android 17 blocks of up to 8 bytes lay at multiples of 8, and PhysX in
// Baldur's Gate 3 refuses such a block and writes through nullptr (issue 156).
//
// Sys: the system's allocator (heap_guard.cpp; a test has one of its own): malloc, calloc, realloc, free and
// aligned(size), a block at a multiple of 16 or nullptr.
namespace machlator::core::mac_blocks {

constexpr size_t kAlign = 16;

inline bool lies_well(const void* p) { return (reinterpret_cast<uintptr_t>(p) & (kAlign - 1)) == 0; }

// An allocator that puts 8 bytes at a multiple of 8 puts 16 at one of 16, so the first call nearly always does.
inline size_t at_least(size_t n) { return n < kAlign ? kAlign : n; }

template <class Sys>
void* make(size_t n) {
    n = at_least(n);
    void* const p = Sys::malloc(n);
    if (__builtin_expect(lies_well(p), 1)) return p;
    Sys::free(p);
    return Sys::aligned(n);
}

template <class Sys>
void* make_zeroed(size_t count, size_t size) {
    size_t n = 0;
    if (__builtin_mul_overflow(count, size, &n)) return Sys::calloc(count, size);  // refused, with its errno
    n = at_least(n);
    void* const p = Sys::calloc(1, n);
    if (__builtin_expect(lies_well(p), 1)) return p;
    Sys::free(p);
    void* const q = Sys::aligned(n);
    return q ? std::memset(q, 0, n) : nullptr;
}

template <class Sys>
void* resize(void* p, size_t n) {
    if (p && n == 0) return Sys::realloc(p, 0);  // frees it
    n = at_least(n);
    void* const q = Sys::realloc(p, n);
    if (__builtin_expect(lies_well(q), 1)) return q;
    void* const r = Sys::aligned(n);
    if (!r) return q;  // the old block is gone already: one that lies badly is better than none
    std::memcpy(r, q, n);
    Sys::free(q);
    return r;
}

}  // namespace machlator::core::mac_blocks
