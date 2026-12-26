#pragma once

// When a request for GPU memory is refused before the driver is asked (VkContext::alloc_memory, create_buffer). GPU memory is
// the machine's RAM here, and one request with a size nobody meant (Factorio 2.1.28: 7.7 GiB from a width and height that
// were never set) can end the game and, on a Linux handheld, its compositor and Steam with it. Metal and Vulkan have an answer
// for that: nil, VK_ERROR_OUT_OF_DEVICE_MEMORY.
//
// Header only and without Vulkan: tests/test_metal_logic/alloc_guard_test.cpp.

#include <algorithm>
#include <cstdint>
#include <cstdlib>

namespace machlator::gfx::vk {

struct AllocLimits {
    uint64_t driver_max = 0;  // the driver's maxMemoryAllocationSize; 0 = not known
    uint64_t ram = 0;         // the machine's RAM; 0 = not known
    uint64_t reserve = 0;     // RAM that stays free for the rest of the system; 0 = the driver alone decides
};

enum class AllocRefuse : uint8_t {
    kAllow = 0,
    kNeverFits,   // a size nobody meant: alloc_never_fits
    kOverRam,     // all GPU memory together would leave less than the reserve of the RAM
    kNoHeadroom,  // the system would be left with less than the reserve
};

// One buffer or texture no driver makes: above the driver's own limit for an allocation, and above 4 GiB, Turnip's limit. Not
// above a lower limit alone: Qualcomm's driver says 1 GiB, and may give more than it promises.
inline bool alloc_never_fits(const AllocLimits& l, uint64_t bytes) { return bytes > std::max<uint64_t>(l.driver_max, 4ULL << 30); }

// `one`: the memory of one buffer or texture. Not a heap's, which holds many, may be of any size, and has another way out when
// the driver says no. `gpu_total`: GPU memory the process holds. `available`: the kernel's MemAvailable, 0 = not looked at.
inline AllocRefuse check_alloc(const AllocLimits& l, uint64_t bytes, bool one, uint64_t gpu_total, uint64_t available) {
    if (one && alloc_never_fits(l, bytes)) return AllocRefuse::kNeverFits;
    if (l.reserve == 0) return AllocRefuse::kAllow;
    if (l.ram > l.reserve && gpu_total + bytes > l.ram - l.reserve) return AllocRefuse::kOverRam;
    if (available != 0 && (available <= l.reserve || bytes > available - l.reserve)) return AllocRefuse::kNoHeadroom;
    return AllocRefuse::kAllow;
}

// The reserve without MACHLATOR_MEM_RESERVE_MIB: an eighth of the RAM, 512 MiB to 1.5 GiB. None on Android: a heavy game runs
// with less than that available all the time there (the system ends other apps and packs memory as it needs it), and a texture
// refused ends most games.
inline uint64_t default_alloc_reserve(uint64_t ram, bool android) {
    if (android || ram == 0) return 0;
    return std::clamp<uint64_t>(ram / 8, 512ULL << 20, 1536ULL << 20);
}

// A variable that holds a number of MiB. false: not set or not a number.
inline bool parse_mib(const char* value, uint64_t& bytes) {
    if (!value || *value < '0' || *value > '9') return false;
    char* end = nullptr;
    const unsigned long long mib = std::strtoull(value, &end, 10);
    if (*end != '\0' || mib > (UINT64_MAX >> 20)) return false;
    bytes = uint64_t{mib} << 20;
    return true;
}

}  // namespace machlator::gfx::vk
