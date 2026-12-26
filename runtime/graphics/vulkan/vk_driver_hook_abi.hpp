#pragma once

// Contract between libmachlator.so (vk_driver_loader.cpp) and the libmlr_vkhook.so hook library
// (vk_driver_hook.cpp). The hook is loaded RTLD_GLOBAL into a private linker namespace before a
// private copy of the system libvulkan.so; libvulkan's imports android_load_sphal_library and
// android_dlopen_ext then bind to the hook, which loads the user-chosen driver instead of the
// vendor HAL. The privileged linker entry points the hook needs are passed in from the runtime.

#include <android/dlext.h>
#include <stdint.h>

#include "kgsl_range.hpp"
#include "kgsl_state.hpp"

namespace machlator::gfx::vk {

constexpr uint32_t kVkHookAbiVersion = 4;
constexpr uint64_t kNamespaceTypeShared = 2;  // ANDROID_NAMESPACE_TYPE_SHARED (bionic linker)

using LoaderCreateNamespaceFn = android_namespace_t* (*)(const char* name, const char* ld_library_path,
                                                         const char* default_library_path, uint64_t type,
                                                         const char* permitted_when_isolated_path,
                                                         android_namespace_t* parent, const void* caller_addr);
using LoaderGetExportedNamespaceFn = android_namespace_t* (*)(const char* name);
using LoaderLinkNamespacesFn = bool (*)(android_namespace_t* from, android_namespace_t* to,
                                        const char* shared_libs_sonames);
using DlopenExtRealFn = void* (*)(const char* filename, int flags, const android_dlextinfo* extinfo);

struct VkHookParams {
    uint32_t abi_version;           // kVkHookAbiVersion
    const char* driver_dir;         // copied by the hook
    const char* driver_lib;         // copied by the hook
    const char* hook_lib_dir;       // copied by the hook (default library path of the driver namespace)
    DlopenExtRealFn real_dlopen_ext;  // libdl android_dlopen_ext
    LoaderCreateNamespaceFn create_namespace;
    LoaderGetExportedNamespaceFn get_exported_namespace;
    LoaderLinkNamespacesFn link_namespaces;  // may be null
    const void* caller_addr;        // address inside libdl (namespace-privileged caller)
    uint32_t driver_heap;           // 1 = the driver allocates from a heap of its own (driver_heap.hpp)
};

// What the driver's own heap holds (mlr_vkhook_heap_stats).
struct VkHookHeapStats {
    uint64_t live_bytes, peak_bytes;  // pages in use
    uint64_t reach_bytes;             // address space used so far
    uint64_t thread_heaps;
};

// A KGSL context the driver created with fault info (mlr_vkhook_kgsl_contexts).
struct VkHookKgslContext {
    int fd;       // the driver's /dev/kgsl-3d0
    uint32_t id;  // drawctxt id
};
constexpr int kVkHookMaxKgslContexts = 32;

}  // namespace machlator::gfx::vk

extern "C" {
// Contexts created so far (at most `max`), for IOCTL_KGSL_GET_FAULT_REPORT after a DEVICE_LOST.
typedef int (*MlrVkHookKgslContextsFn)(machlator::gfx::vk::VkHookKgslContext* out, int max);
// 1 = the driver runs on its own heap (`out` filled), 0 = it does not.
typedef int (*MlrVkHookHeapStatsFn)(machlator::gfx::vk::VkHookHeapStats* out);
// Gives the memory of that heap's free pages back to the system. Returns the bytes.
typedef uint64_t (*MlrVkHookHeapTrimFn)(void);
// The kernel calls of the driver that were refused so far. 1 = the hook sees them, 0 = this driver makes them where the hook
// does not look (Qualcomm's: in another of its libraries).
typedef int (*MlrVkHookKgslRefusalsFn)(machlator::gfx::vk::kgsl::Refusals* submits, machlator::gfx::vk::kgsl::Refusals* memory);
// GPU faults the kernel got over and the driver was not told of (kgsl::Survived).
typedef uint64_t (*MlrVkHookFaultsSurvivedFn)(void);
// Watches the calling thread's kernel memory allocations until it is called with null (kgsl_range.hpp). 1 = done; 0 = the
// hook does not see this driver's kernel calls, or too many threads watch theirs.
typedef int (*MlrVkHookWatchAllocFn)(machlator::gfx::vk::kgsl::AllocWatch* watch);
// Returns 0 on success, negative on ABI mismatch / bad parameters.
typedef int (*MlrVkHookInitFn)(const machlator::gfx::vk::VkHookParams* params);
// Returns the hook's accumulated status text; *hal_loaded = 1 when the custom HAL was loaded.
typedef const char* (*MlrVkHookStatusFn)(int* hal_loaded);
}
