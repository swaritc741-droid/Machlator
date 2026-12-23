// When a program that asked for them (DISPATCH_SOURCE_TYPE_MEMORYPRESSURE) hears that the system runs out of memory:
// macOS says warn, then critical, before it ends anything. Android has no such call for native code, only the figure
// MemAvailable, and ends the game when that is used up (Mario Kart 8, 2026-12-22: at 607 of 11170 MiB). No dependencies:
// tests/test_darwin/memory_pressure_test.cpp.
#pragma once

#include <cstdint>

namespace machlator::darwin {

enum class MemoryPressure : int { kNormal = 0, kWarn = 1, kCritical = 2 };

// dispatch/source.h: DISPATCH_MEMORYPRESSURE_NORMAL, _WARN, _CRITICAL.
constexpr unsigned long pressure_bit(MemoryPressure p) {
    return p == MemoryPressure::kNormal ? 0x1 : p == MemoryPressure::kWarn ? 0x2 : 0x4;
}

// The level for `avail` of `total` (any unit). A game in good order leaves 15 - 20 % on a 12 GB phone, so a warning comes
// under 10 %, critical under 6.5 %; a level is left only when clearly more is free, or a trim would end its own warning.
constexpr MemoryPressure memory_pressure(uint64_t avail, uint64_t total, MemoryPressure now) {
    if (total == 0) return MemoryPressure::kNormal;
    const uint64_t permille = avail * 1000 / total;
    if (permille < 65) return MemoryPressure::kCritical;
    if (now == MemoryPressure::kCritical && permille < 85) return MemoryPressure::kCritical;
    if (permille < 100) return MemoryPressure::kWarn;
    if (now != MemoryPressure::kNormal && permille < 140) return MemoryPressure::kWarn;
    return MemoryPressure::kNormal;
}

// Whether the program is told: a new level, and critical again every few seconds while it lasts.
constexpr int64_t kCriticalAgainNs = 5'000'000'000;
constexpr bool pressure_told(MemoryPressure before, MemoryPressure now, int64_t since_last_ns) {
    return now != before || (now == MemoryPressure::kCritical && since_last_ns >= kCriticalAgainNs);
}

}  // namespace machlator::darwin
