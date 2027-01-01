#pragma once

#include <atomic>
#include <cstddef>

namespace machlator::core {

// Memory the runtime backs when it is first touched (sparse placement heaps, graphics/metal heapmem): its addresses
// are reserved without access, and a SIGSEGV there (SEGV_ACCERR) goes to this hook first, from the runtime's crash
// handler on the faulting thread. true = the address is accessible now and the instruction runs again; false = not
// such memory, the fault goes on as a crash.
using MemoryFaultHook = bool (*)(void* addr);
inline std::atomic<MemoryFaultHook> g_memory_fault_hook{nullptr};

// The kernel does not fault on such memory when a system call writes into it (read() into a buffer there fails with
// EFAULT): the guest's read wrappers make the range accessible first.
using MemoryPrepareHook = void (*)(const void* addr, size_t len);
inline std::atomic<MemoryPrepareHook> g_memory_prepare_hook{nullptr};

// GPU memory that lies at addresses of the program's own (graphics/metal sharedmem). While a range's contents move, an
// access to it waits in the first hook (from the crash handler, true = run it again); the second is called before the
// program unmaps memory or maps something else over it; the third makes the program's mprotect calls.
inline std::atomic<MemoryFaultHook> g_memory_moving_hook{nullptr};
using MemoryUnmapHook = void (*)(void* addr, size_t len);
inline std::atomic<MemoryUnmapHook> g_memory_unmap_hook{nullptr};

inline void before_unmap(void* addr, size_t len) {
    if (auto h = g_memory_unmap_hook.load(std::memory_order_acquire); h && addr && len) h(addr, len);
}

using MemoryProtectHook = int (*)(void* addr, size_t len, int prot);
inline std::atomic<MemoryProtectHook> g_memory_protect_hook{nullptr};

// Whether some of the range is such GPU memory: the program's madvise must not drop its pages.
using MemoryKeepHook = bool (*)(const void* addr, size_t len);
inline std::atomic<MemoryKeepHook> g_memory_keep_hook{nullptr};
inline bool pages_must_stay(const void* addr, size_t len) {
    const auto h = g_memory_keep_hook.load(std::memory_order_acquire);
    return h && addr && len && h(addr, len);
}

// The program maps [src, src + len) a second time, over what lies at `dst` (vm_remap). Linux cannot do that with ordinary
// memory of a process; memory shared with the GPU can be in two places. false: it was not done, nothing at `dst` changed
// or the program has to map it anew.
using MemoryTwiceHook = bool (*)(void* src, size_t len, void* dst);
inline std::atomic<MemoryTwiceHook> g_memory_twice_hook{nullptr};

// Cold CPU-copy buffers (graphics/metal mirrors): read-only until the game writes to them again.
// A SIGSEGV (SEGV_ACCERR) there goes to g_mirror_fault_hook on the faulting thread (async-signal safe). The kernel
// answers a system call that writes there with EFAULT instead of a fault: each is announced before it starts and once
// more when it is over (darwin/cold_memory.hpp KernelWrite), and the pages stay writable for as long as it takes.
inline std::atomic<MemoryFaultHook> g_mirror_fault_hook{nullptr};
using MemoryKernelWriteHook = void (*)(const void* addr, size_t len, bool begins);
inline std::atomic<MemoryKernelWriteHook> g_mirror_kernel_write_hook{nullptr};

inline void prepare_memory(const void* addr, size_t len) {
    if (auto h = g_memory_prepare_hook.load(std::memory_order_acquire); h && addr && len) h(addr, len);
}

}  // namespace machlator::core
