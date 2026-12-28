// The unit libswift_Concurrency counts its deadlines in on ARM.
//
// A dispatch_time_t on the uptime or the continuous clock is a moment in the units of mach_absolute_time. Apple's ARM
// chips count 24 MHz ticks there, and Swift's library does not ask mach_timebase_info about it: its arm64 half has the
// 125/3 written in (platform_time in DispatchGlobalExecutor.cpp). mach_absolute_time counts nanoseconds here (timebase 1/1),
// so such a deadline read as it stands lies at 3/125 of the phone's uptime, long past, and Task.sleep came back at once
// (nubia, 2026-12-26). The Intel half of the same library passes nanoseconds.
#pragma once

#include <algorithm>
#include <cstdint>

namespace machlator::darwin {
constexpr uint64_t kContinuousClock = 1ULL << 63;
constexpr uint64_t kWallClock = 3ULL << 62;

// The moments that are no count of ticks: DISPATCH_TIME_NOW, DISPATCH_TIME_FOREVER and the wall clock (-ns).
constexpr bool counts_ticks(uint64_t when) { return when != 0 && when != ~0ULL && (when & kWallClock) != kWallClock; }

constexpr uint64_t scaled_deadline(uint64_t when, uint64_t times, uint64_t by) {
    if (!counts_ticks(when)) return when;
    const uint64_t clock = when & kContinuousClock, count = when & ~kContinuousClock;
    if (count == 0) return when;  // the continuous clock's own "now"
    const uint64_t last = clock ? (1ULL << 62) - 1 : kContinuousClock - 1;
    const unsigned __int128 v = static_cast<unsigned __int128>(count) * times / by;
    return clock | static_cast<uint64_t>(std::clamp<unsigned __int128>(v, 1, last));
}

constexpr uint64_t deadline_from_ticks(uint64_t when) { return scaled_deadline(when, 125, 3); }
constexpr uint64_t deadline_in_ticks(uint64_t when) { return scaled_deadline(when, 3, 125); }
}  // namespace machlator::darwin