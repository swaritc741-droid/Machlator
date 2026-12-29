#pragma once

#include <atomic>
#include <cstdint>

// The address of the GPU fault that a Mesa driver (PanVK on kbase) names in its own log: "... fatal error: status 0x..c3
// (exception 0xc3), sideband 0x<address>". Those drivers have no VK_EXT_device_fault, so this is the only address the
// runtime gets. 0 until a fault was named; the first one stays (written by the capture thread in game_runner.cpp).
namespace machlator::core {
inline std::atomic<uint64_t> g_driver_fault_va{0};
}
