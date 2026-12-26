#pragma once

// A driver's memory map taken to an address of our choosing.
//
// VK_EXT_map_memory_placed does that by itself (VkContext::map_block_at). Qualcomm's driver 891.17 offers the extension, says
// VK_SUCCESS and maps the memory somewhere else: the sparse heaps then have no CPU view, nothing a game writes reaches the GPU
// and the picture stays white (Assassin's Creed Shadows, 2026-12-24). There the driver maps where it likes and the mapping is
// moved, which the kernel allows for a mapping as a whole. At the old address a reservation stays behind: the driver unmaps
// that range later, by its own notes, and would otherwise unmap what somebody else has put there meanwhile.
//
// Knows no Vulkan: tests/test_metal_logic/placed_move_test.cpp.

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <sys/mman.h>
#include <unistd.h>

namespace machlator::gfx::vk {

enum class MoveResult {
    kMoved,    // `to` has the memory, `from` a reservation
    kRefused,  // nothing changed
    kHole,     // moved, but `from` went to another mapping in between: the driver must never unmap it
};

// Moves the mapping [from, from + size) over whatever is at `to`.
inline MoveResult move_mapping(void* from, size_t size, void* to) {
    const auto page = static_cast<uintptr_t>(getpagesize());
    if (!from || !to || from == to || size == 0) return MoveResult::kRefused;
    if ((reinterpret_cast<uintptr_t>(from) | reinterpret_cast<uintptr_t>(to) | size) & (page - 1)) return MoveResult::kRefused;
    // KGSL finds the page of a fault by the distance from where the mapping begins. Where this is a part of a larger one, it
    // begins elsewhere after the move: every page is asked for before it.
    for (size_t at = 0; at < size; at += page) (void)*(static_cast<const volatile uint8_t*>(from) + at);
    if (::mremap(from, size, size, MREMAP_MAYMOVE | MREMAP_FIXED, to) != to) return MoveResult::kRefused;
#ifndef MAP_FIXED_NOREPLACE
    constexpr int kNoReplace = 0x100000;
#else
    constexpr int kNoReplace = MAP_FIXED_NOREPLACE;
#endif
    void* const kept = ::mmap(from, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | kNoReplace, -1, 0);
    if (kept == from) return MoveResult::kMoved;
    if (kept != MAP_FAILED) ::munmap(kept, size);  // a kernel before 4.17 takes the address for a wish
    return MoveResult::kHole;
}

// The range becomes a reservation again: what is mapped there goes.
inline bool reserve_again(void* at, size_t size) {
    return ::mmap(at, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) == at;
}

// Whether each page of [at, at + size) begins with `first` + its number. Reads through a pipe: memory that cannot be read
// makes the answer false and raises no signal.
inline bool pages_hold(const void* at, size_t size, uint32_t first) {
    int fds[2] = {-1, -1};
    if (::pipe(fds) != 0) return false;
    const auto page = static_cast<size_t>(getpagesize());
    bool ok = true;
    for (size_t i = 0; ok && i * page < size; ++i) {
        uint32_t v = 0;
        ssize_t n;
        do n = ::write(fds[1], static_cast<const uint8_t*>(at) + i * page, sizeof(v)); while (n < 0 && errno == EINTR);
        ok = n == static_cast<ssize_t>(sizeof(v));
        if (!ok) break;
        do n = ::read(fds[0], &v, sizeof(v)); while (n < 0 && errno == EINTR);
        ok = n == static_cast<ssize_t>(sizeof(v)) && v == first + static_cast<uint32_t>(i);
    }
    ::close(fds[0]);
    ::close(fds[1]);
    return ok;
}

inline void mark_pages(void* at, size_t size, uint32_t first) {
    const auto page = static_cast<size_t>(getpagesize());
    for (size_t i = 0; i * page < size; ++i) {
        const uint32_t v = first + static_cast<uint32_t>(i);
        std::memcpy(static_cast<uint8_t*>(at) + i * page, &v, sizeof(v));
    }
}

}  // namespace machlator::gfx::vk
