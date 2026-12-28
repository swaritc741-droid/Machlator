#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace machlator::gfx::vk {

struct VkDriverConfig;
namespace kgsl {
struct AllocWatch;
}

// Builds a private Vulkan loader whose HAL is the custom driver from cfg (driver_dir/driver_lib):
// bypasses the app's linker namespace restrictions, loads libmlr_vkhook.so into a private namespace
// and a soname-patched copy of /system/lib64/libvulkan.so next to it. The HAL itself is only loaded
// on vkCreateInstance; check custom_driver_hal_loaded() afterwards.
// Returns the libvulkan copy handle, or nullptr with every failing step logged.
void* open_custom_vulkan_loader(const VkDriverConfig& cfg);

// Hook status text (each step it took, including failures) — empty when the hook is not loaded.
std::string custom_driver_status();
// True once the hook has loaded the custom HAL for the loader copy.
bool custom_driver_hal_loaded();

// The driver's own heap (driver_heap.hpp, on unless MACHLATOR_DRIVER_HEAP=0); false when the driver uses the system's.
struct DriverHeapStats {
    uint64_t live_bytes, peak_bytes;  // pages in use
    uint64_t reach_bytes;             // address space used so far
    uint64_t thread_heaps;
};
bool custom_driver_heap_stats(DriverHeapStats* out);
// Gives the memory of its free pages back to the system; the bytes, 0 without that heap.
uint64_t custom_driver_heap_trim();
// The same, but only when no free page was taken again since the call before (the compiles are over): called every ten
// seconds or so with the memory line.
uint64_t custom_driver_heap_settle();

// Watches the calling thread's kernel memory allocations through a custom driver until it is called with null
// (kgsl_range.hpp). False: this driver's kernel calls are not seen.
bool custom_driver_watch_alloc(kgsl::AllocWatch* watch);

// GPU faults the kernel got over and the custom driver was not told of (kgsl_state.hpp): the game goes on, what the GPU
// had left to do in the submission that faulted is missing. Any thread, one call and one atomic load.
uint64_t custom_driver_faults_survived();
// The last GPU fault as the kernel counts it, for the log: how many the driver's context has had, in which of its submissions
// the last one was and how far the GPU is. Empty: not known.
std::string kernel_fault_place();

// After a DEVICE_LOST on a custom driver (Turnip has no VK_EXT_device_fault): logs the page faults the kernel kept for
// the driver's contexts and returns their addresses. Empty result with a log line when there is nothing to report.
std::vector<uint64_t> log_kgsl_faults();

// After a DEVICE_LOST, with any driver of an Adreno: which of a custom driver's kernel calls were refused and why, and for
// each of this process's KGSL contexts the GPU faults the kernel counted and how far it had got (kgsl_state.hpp).
void log_kgsl_state();

// How many GPU faults the kernel has counted in this app's contexts so far; -1: it does not tell (not an Adreno).
int kgsl_faults_counted();

}  // namespace machlator::gfx::vk
