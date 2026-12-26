#pragma once

// A range of GPU addresses with memory put under it piece by piece (KGSL's virtual buffer objects), for a Metal heap that
// gets memory only where the game uses it (VkContext::heap_ranges).
//
// Vulkan's own way there is sparse binding: every buffer and texture of the heap is a sparse object with addresses of its
// own, and each is bound to the heap's memory by a command in the GPU's queue. Assassin's Creed Shadows makes hundreds of
// textures a second in its heaps: 204 000 such commands in four minutes, each of them a stop between two submissions. And
// as the same byte has many addresses then, Turnip empties the GPU's cache at every barrier. With whole heaps, which need
// neither, the same game had no GPU fault in 5:25, with this 14 in 4:17 (2026-12-24, one run each).
//
// Here the heap is one VkDeviceMemory whose kernel object is a range without memory. Its resources are ordinary ones bound to
// it, so a byte has one address, as on a Mac, and the kernel is asked directly only when a piece of the heap gets memory or
// loses it. The range comes from the driver's own allocation: Turnip asks the kernel once for each vkAllocateMemory
// (GPUMEM_ALLOC_ID; newer ones GPUOBJ_ALLOC when a flag needs more than 32 bits), and the hook library answers that one call
// with a range (watched_alloc).
//
// Where nothing is bound the kernel maps one page of zeros, as for sparse residency: reads give 0, writes are dropped.
// UAPI: msm_kgsl.h. Only C headers: the hook library has no libc++. Test: tests/test_metal_logic/kgsl_range_test.cpp.

#include "kgsl_state.hpp"

namespace machlator::gfx::vk::kgsl {

struct GpumemAllocId {  // struct kgsl_gpumem_alloc_id (64-bit)
    uint32_t id, flags;
    uint64_t size, mmapsize, gpuaddr, pad[2];
};
struct GpumemFreeId {
    uint32_t id, pad;
};
struct GpumemGetInfo {
    uint64_t gpuaddr;
    uint32_t id, flags;
    uint64_t size, mmapsize, useraddr, pad[4];
};
struct GpuobjAlloc {
    uint64_t size, flags, va_len, mmapsize;
    uint32_t id, metadata_len;
    uint64_t metadata;
};
struct BindRange {  // struct kgsl_gpumem_bind_range
    uint64_t child_offset, target_offset, length;
    uint32_t child_id, op;
};
struct BindRanges {
    uint64_t ranges;
    uint32_t ranges_nents, ranges_size, id, flags;
    int32_t fence_id;
    uint32_t pad;
};
static_assert(sizeof(GpumemAllocId) == 48 && sizeof(GpumemFreeId) == 8 && sizeof(GpumemGetInfo) == 72);
static_assert(sizeof(GpuobjAlloc) == 48 && sizeof(BindRange) == 32 && sizeof(BindRanges) == 32);

constexpr unsigned long kGpumemAllocId = _IOWR(kIoctlType, 0x34, GpumemAllocId);
constexpr unsigned long kGpumemFreeId = _IOWR(kIoctlType, 0x35, GpumemFreeId);
constexpr unsigned long kGpumemGetInfo = _IOWR(kIoctlType, 0x36, GpumemGetInfo);
constexpr unsigned long kGpuobjAlloc = _IOWR(kIoctlType, 0x45, GpuobjAlloc);
constexpr unsigned long kGpumemBindRanges = _IOWR(kIoctlType, 0x56, BindRanges);

constexpr uint64_t kMemVirtual = 1ULL << 34;  // KGSL_MEMFLAGS_VBO
constexpr uint32_t kMemAlignShift = 16, kMemAlignMask = 0x00FF0000u;
constexpr uint32_t kRangeAlign = 20;  // log2: a range begins at a whole MiB
constexpr uint32_t kOpBind = 1, kOpUnbind = 2;

// What one thread's next allocation is to be, and what became of it. Given to the hook library before vkAllocateMemory and
// taken back after it.
struct AllocWatch {
    bool as_range;      // in: a range of addresses without memory
    uint32_t seen;      // allocations of this thread since then
    int fd;             // of the last one: the descriptor it was asked with, its number and address in the kernel
    uint32_t id;
    uint64_t gpuaddr;   // 0: a piece from GPUOBJ_ALLOC
    uint64_t size;
    bool range;         // it is such a range
};

// A range of `size` bytes. 0, or -1 with errno.
template <class Kernel>
int make_range(Kernel&& kernel, int fd, uint64_t size, uint32_t align_log2, uint32_t& id, uint64_t& gpuaddr) {
    GpuobjAlloc a{};
    a.size = size;
    a.flags = kMemVirtual | static_cast<uint64_t>(align_log2) << kMemAlignShift;
    if (ask(kernel, fd, kGpuobjAlloc, &a) != 0) return -1;
    GpumemGetInfo info{};  // that call does not hand the address out
    info.id = a.id;
    if (ask(kernel, fd, kGpumemGetInfo, &info) != 0 || info.gpuaddr == 0) {
        GpumemFreeId f{a.id, 0};
        ask(kernel, fd, kGpumemFreeId, &f);
        errno = ENOMEM;
        return -1;
    }
    id = a.id;
    gpuaddr = info.gpuaddr;
    return 0;
}

// The driver's own call while a watch is on for its thread, GPUMEM_ALLOC_ID or GPUOBJ_ALLOC (Req): as ioctl, `a` filled as the
// driver expects it.
template <class Kernel, class Req>
int watched_alloc(Kernel&& kernel, AllocWatch& w, int fd, unsigned long request, Req& a) {
    ++w.seen;
    w.range = false;
    uint64_t gpuaddr = 0;  // GPUOBJ_ALLOC does not hand it out: the driver asks for it next
    int r;
    if (w.as_range) {
        const uint32_t asked = static_cast<uint32_t>(a.flags & kMemAlignMask) >> kMemAlignShift;
        r = make_range(kernel, fd, a.size, asked > kRangeAlign ? asked : kRangeAlign, a.id, gpuaddr);
        // The driver counts this as memory in use and refuses more when it adds up to the phone's. A range uses none; nobody
        // maps it either (the CPU sees the pieces).
        if (r == 0) a.mmapsize = 4096;
        if constexpr (requires { a.gpuaddr; }) {
            if (r == 0) a.gpuaddr = gpuaddr;
        }
        w.range = r == 0;
    } else {
        r = ask(kernel, fd, request, &a);  // an interrupted call is one allocation all the same
        if constexpr (requires { a.gpuaddr; }) gpuaddr = a.gpuaddr;
    }
    if (r != 0) return r;
    w.fd = fd;
    w.id = a.id;
    w.gpuaddr = gpuaddr;
    w.size = a.size;
    return 0;
}

// `size` bytes of the allocation `child` from its start, at `at` of the range: at once, whatever the GPU is doing. What was
// bound there before is not any more. A bound allocation lives on after its owner freed it, so it is unbound first.
template <class Kernel>
bool bind_child(Kernel&& kernel, int fd, uint32_t range, uint64_t at, uint32_t child, uint64_t size) {
    BindRange one{0, at, size, child, kOpBind};
    BindRanges req{reinterpret_cast<uintptr_t>(&one), 1, sizeof(one), range, 0, 0, 0};
    return ask(kernel, fd, kGpumemBindRanges, &req) == 0;
}

// Takes `child` out of the range again; another allocation bound there since then stays. The range may be gone, and its number
// belong to something else: the kernel takes out nothing but this child, whose number is its own until it is freed.
template <class Kernel>
bool unbind_child(Kernel&& kernel, int fd, uint32_t range, uint64_t at, uint32_t child, uint64_t size) {
    BindRange one{0, at, size, child, kOpUnbind};
    BindRanges req{reinterpret_cast<uintptr_t>(&one), 1, sizeof(one), range, 0, 0, 0};
    return ask(kernel, fd, kGpumemBindRanges, &req) == 0;
}

// Which thread has a watch on (the hook library has no thread_local of its own: the NDK's asks malloc). Zero-initialised.
struct AllocWatches {
    static constexpr int kSlots = 16;
    int count;
    struct Slot {
        int tid;
        AllocWatch* watch;
    } slot[kSlots];
};
// False: every place is taken.
inline bool set_watch(AllocWatches& w, int tid, AllocWatch* watch) {
    for (auto& s : w.slot) {
        int free = 0;
        if (!__atomic_compare_exchange_n(&s.tid, &free, tid, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) continue;
        s.watch = watch;  // read by this thread alone
        __atomic_add_fetch(&w.count, 1, __ATOMIC_ACQ_REL);
        return true;
    }
    return false;
}
inline AllocWatch* find_watch(AllocWatches& w, int tid) {
    if (__atomic_load_n(&w.count, __ATOMIC_ACQUIRE) == 0) return nullptr;
    for (auto& s : w.slot) {
        if (__atomic_load_n(&s.tid, __ATOMIC_ACQUIRE) == tid) return s.watch;
    }
    return nullptr;
}
inline void clear_watch(AllocWatches& w, int tid) {
    for (auto& s : w.slot) {
        if (__atomic_load_n(&s.tid, __ATOMIC_ACQUIRE) != tid) continue;
        s.watch = nullptr;
        __atomic_sub_fetch(&w.count, 1, __ATOMIC_ACQ_REL);
        __atomic_store_n(&s.tid, 0, __ATOMIC_RELEASE);
        return;
    }
}

}  // namespace machlator::gfx::vk::kgsl
