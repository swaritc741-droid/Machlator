#!/usr/bin/env python3
"""GpuAllocator's book-keeping and how much free space its blocks keep: on this PC, through WSL, with a VkContext that does
nothing (the real one needs the Vulkan headers and a device)."""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path, PureWindowsPath

ROOT = Path(__file__).resolve().parents[2]
OUT = "/tmp/mlr_gpu_allocator_test"
LOGGER = """#pragma once
#define MLR_LOGI(...) ((void)0)
#define MLR_LOGW(...) ((void)0)
#define MLR_LOGE(...) ((void)0)
"""
CONTEXT = """#pragma once
#include <cstdint>
using VkDeviceSize = uint64_t;
using VkDeviceAddress = uint64_t;
typedef struct VkDeviceMemory_T* VkDeviceMemory;
typedef struct VkBuffer_T* VkBuffer;
typedef struct VkDevice_T* VkDevice;
#define VK_NULL_HANDLE nullptr
struct VkMemoryRequirements { VkDeviceSize size, alignment; uint32_t memoryTypeBits; };
enum VkResult { VK_SUCCESS = 0 };
enum { VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT = 2, VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO = 1,
       VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO = 2, VK_BUFFER_USAGE_TRANSFER_DST_BIT = 1,
       VK_BUFFER_USAGE_TRANSFER_SRC_BIT = 2, VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT = 4, VK_SHARING_MODE_EXCLUSIVE = 0 };
struct VkBufferCreateInfo { int sType; VkDeviceSize size; uint32_t usage; int sharingMode; };
struct VkBufferDeviceAddressInfo { int sType; VkBuffer buffer; };
constexpr VkDeviceSize VK_WHOLE_SIZE = ~0ull;
inline uint64_t g_handle = 1;
inline VkDeviceSize g_size = 0;
inline VkDeviceAddress g_address = 0x1ff000000ull;  // the first block of 32 MiB crosses a 4 GiB boundary
inline VkResult vkCreateBuffer(VkDevice, const VkBufferCreateInfo* b, void*, VkBuffer* o) {
    g_size = b->size;
    *o = reinterpret_cast<VkBuffer>(g_handle++);
    return VK_SUCCESS;
}
inline void vkGetBufferMemoryRequirements(VkDevice, VkBuffer, VkMemoryRequirements* r) { *r = {g_size, 256, ~0u}; }
inline VkResult vkBindBufferMemory(VkDevice, VkBuffer, VkDeviceMemory, VkDeviceSize) { return VK_SUCCESS; }
inline VkResult vkMapMemory(VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize, int, void** p) {
    *p = reinterpret_cast<void*>(0x1000);
    return VK_SUCCESS;
}
inline void vkUnmapMemory(VkDevice, VkDeviceMemory) {}
inline void vkDestroyBuffer(VkDevice, VkBuffer, void*) {}
inline VkDeviceAddress vkGetBufferDeviceAddress(VkDevice, const VkBufferDeviceAddressInfo*) {
    const VkDeviceAddress at = g_address;
    g_address += 64ull << 20;
    return at;
}
namespace machlator::gfx::vk {
class VkContext {
public:
    enum AllocKind { kAllocBuffer, kAllocImage, kAllocPool };
    VkDevice device() { return nullptr; }
    uint32_t memory_type_flags(uint32_t) { return VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT; }
    bool allocate_pool_block(VkDeviceSize s, uint32_t, VkDeviceMemory& m) {
        m = reinterpret_cast<VkDeviceMemory>(g_handle++);
        ++made;
        now += s;
        return true;
    }
    void free_pool_block(VkDeviceMemory, VkDeviceSize s, bool) { now -= s; }
    void note_pool_block(VkDeviceSize s, bool was_made) { now += was_made ? s : -s; }
    void free_device_memory(VkDeviceMemory, VkDeviceSize s, uint8_t) { freed += s; }
    bool supports_bda() { return true; }
    static void mark_background_alloc_thread() {}
    uint64_t made = 0, now = 0, freed = 0;
};
}  // namespace machlator::gfx::vk
"""


def wsl_path(p: Path) -> str:
    w = PureWindowsPath(p)
    return "/mnt/" + w.drive[0].lower() + "/" + "/".join(w.parts[1:])


def main() -> int:
    root = wsl_path(ROOT)
    vk, core = f"{OUT}/runtime/graphics/vulkan", f"{OUT}/runtime/core"
    script = ["set -e", f"rm -rf {OUT}", f"mkdir -p {vk} {core}",
              f"cp {root}/runtime/graphics/vulkan/gpu_allocator.cpp {root}/runtime/graphics/vulkan/gpu_allocator.hpp "
              f"{root}/runtime/graphics/vulkan/kept_memory.hpp {vk}/",
              f"cp {root}/runtime/core/thread_annotations.hpp {core}/",
              f"cat > {core}/logger.hpp <<'EOF'\n{LOGGER}EOF",
              f"cat > {vk}/vk_context.hpp <<'EOF'\n{CONTEXT}EOF"]
    for kind, flags in (("O2", "-O2"), ("asan", "-O1 -fsanitize=address,undefined")):
        script.append(f"g++ -std=c++20 {flags} -Wall -Wextra -Wno-missing-field-initializers -Wno-subobject-linkage -g -pthread -I{OUT} "
                      f"{root}/tests/test_metal_logic/gpu_allocator_test.cpp -o {OUT}/{kind}")
        script.append(f"echo '== gpu_allocator {kind}' && {OUT}/{kind} </dev/null")
    return subprocess.run(["wsl", "-e", "bash", "-s"], input="\n".join(script).encode()).returncode


if __name__ == "__main__":
    sys.exit(main())
