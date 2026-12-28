#include "vk_context.hpp"

#include <dlfcn.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>

#include "../../core/logger.hpp"
#include "../../core/plain_float_mode.hpp"
#include "../../core/uncached_memory.hpp"
#include "patient_waits.hpp"

#define MLR_VK_DEFINE_PFN(name) __attribute__((visibility("hidden"))) PFN_##name name = nullptr;
MLR_VK_FUNCTIONS(MLR_VK_DEFINE_PFN)
MLR_VK_RT_FUNCTIONS(MLR_VK_DEFINE_PFN)
#undef MLR_VK_DEFINE_PFN

namespace machlator::gfx::vk {
namespace {
constexpr const char* kTag = "MLR_VK";

#define MLR_VK_COUNT(name) +1u
constexpr unsigned kDeviceFunctionCount = 0u MLR_VK_DEVICE_FUNCTIONS(MLR_VK_COUNT);
#undef MLR_VK_COUNT

// set_device_dispatch(); atomic only because the setter may run on another thread than VkContext::init.
std::atomic<bool> g_device_dispatch{true};

// File name of the library `fn` lies in ("?" when unknown): shows in the log whether vkCmdDraw goes to the loader
// (libvulkan.so) or straight to the driver (vulkan.adreno.so, a custom HAL).
const char* library_of(const void* fn) {
    Dl_info info{};
    if (!fn || !dladdr(fn, &info) || !info.dli_fname) return "?";
    const char* slash = std::strrchr(info.dli_fname, '/');
    return slash ? slash + 1 : info.dli_fname;
}

// pipeline_destroys()
std::atomic<uint64_t> g_pipes_destroyed{0};
std::atomic<int64_t> g_pipe_destroyed_ns{0};
PFN_vkDestroyPipeline g_destroy_pipeline = nullptr;  // the driver's

VKAPI_ATTR void VKAPI_CALL counted_destroy_pipeline(VkDevice device, VkPipeline pipeline, const VkAllocationCallbacks* alloc) {
    if (pipeline == VK_NULL_HANDLE) return;
    g_pipes_destroyed.fetch_add(1, std::memory_order_relaxed);
    g_pipe_destroyed_ns.store(std::chrono::steady_clock::now().time_since_epoch() / std::chrono::nanoseconds(1),
                              std::memory_order_relaxed);
    g_destroy_pipeline(device, pipeline, alloc);
}

// make_waits_patient(): the driver's functions, and what asks them.
PFN_vkWaitForFences g_wait_fences = nullptr;
PFN_vkGetFenceStatus g_fence_status = nullptr;
PFN_vkQueueWaitIdle g_queue_idle = nullptr;
PFN_vkDeviceWaitIdle g_device_idle = nullptr;
patient_waits::State g_waits;

int64_t wait_clock() { return std::chrono::steady_clock::now().time_since_epoch() / std::chrono::nanoseconds(1); }
void wait_nap(int64_t ns) { std::this_thread::sleep_for(std::chrono::nanoseconds(ns)); }

template <class Call>
VkResult ask_again(uint64_t timeout, const char* what, Call&& call) {
    const uint64_t before = g_waits.wrong.load(std::memory_order_relaxed);
    const VkResult r = patient_waits::wait(g_waits, timeout, call, wait_clock, wait_nap);
    const uint64_t now = g_waits.wrong.load(std::memory_order_relaxed);
    static std::atomic<uint64_t> s_told{0};
    if (now != before && now >= s_told.load(std::memory_order_relaxed)) {
        s_told.store(now * 2, std::memory_order_relaxed);
        MLR_LOGW(kTag, "%s was interrupted and answered with an error it may not give (%llu such answers so far): asked again, "
                 "answer %d", what, static_cast<unsigned long long>(now), static_cast<int>(r));
    }
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL patient_wait_fences(VkDevice d, uint32_t n, const VkFence* f, VkBool32 all, uint64_t timeout) {
    return ask_again(timeout, "vkWaitForFences", [&](uint64_t left) { return g_wait_fences(d, n, f, all, left); });
}
VKAPI_ATTR VkResult VKAPI_CALL patient_fence_status(VkDevice d, VkFence f) {
    return patient_waits::poll(g_waits, [&] { return g_fence_status(d, f); }, wait_clock);
}
VKAPI_ATTR VkResult VKAPI_CALL patient_queue_idle(VkQueue q) {
    return ask_again(UINT64_MAX, "vkQueueWaitIdle", [&](uint64_t) { return g_queue_idle(q); });
}
VKAPI_ATTR VkResult VKAPI_CALL patient_device_idle(VkDevice d) {
    return ask_again(UINT64_MAX, "vkDeviceWaitIdle", [&](uint64_t) { return g_device_idle(d); });
}

void count_pipeline_destroys() {
    if (!vkDestroyPipeline || vkDestroyPipeline == &counted_destroy_pipeline) return;
    g_destroy_pipeline = vkDestroyPipeline;
    vkDestroyPipeline = &counted_destroy_pipeline;
}

// A driver compiles on the thread that asks, and works out constants there: in the ordinary mode, whatever the game's is.
PFN_vkCreateGraphicsPipelines g_create_graphics = nullptr;
PFN_vkCreateComputePipelines g_create_compute = nullptr;

VKAPI_ATTR VkResult VKAPI_CALL plain_create_graphics(VkDevice d, VkPipelineCache c, uint32_t n, const VkGraphicsPipelineCreateInfo* ci,
                                                     const VkAllocationCallbacks* a, VkPipeline* out) {
    const PlainFloatMode plain;
    return g_create_graphics(d, c, n, ci, a, out);
}
VKAPI_ATTR VkResult VKAPI_CALL plain_create_compute(VkDevice d, VkPipelineCache c, uint32_t n, const VkComputePipelineCreateInfo* ci,
                                                    const VkAllocationCallbacks* a, VkPipeline* out) {
    const PlainFloatMode plain;
    return g_create_compute(d, c, n, ci, a, out);
}

// note_uncached_maps(): the driver's functions, the types whose memory the CPU sees uncached, and what there is of it.
PFN_vkAllocateMemory g_allocate = nullptr;
PFN_vkFreeMemory g_free = nullptr;
PFN_vkMapMemory g_map = nullptr;
PFN_vkUnmapMemory g_unmap = nullptr;
uint32_t g_uncached_types = 0;
struct Uncached {
    VkDeviceSize size = 0;
    void* at = nullptr;  // where the CPU sees it; null: nowhere
};
std::mutex g_uncached_mtx;
auto& g_uncached = *new std::unordered_map<VkDeviceMemory, Uncached>;  // never destroyed: the game's threads outlive main

VKAPI_ATTR VkResult VKAPI_CALL noted_allocate(VkDevice d, const VkMemoryAllocateInfo* ai, const VkAllocationCallbacks* a, VkDeviceMemory* out) {
    const VkResult r = g_allocate(d, ai, a, out);
    if (r != VK_SUCCESS || ((g_uncached_types >> ai->memoryTypeIndex) & 1u) == 0) return r;
    for (auto* n = static_cast<const VkBaseInStructure*>(ai->pNext); n; n = n->pNext) {
        if (n->sType == VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT) return r;  // the program's own pages
    }
    const std::lock_guard lock(g_uncached_mtx);
    g_uncached[*out] = {ai->allocationSize, nullptr};
    return r;
}
// The CPU loses sight of `memory`. Under g_uncached_mtx.
void forget_map(Uncached& u) {
    if (u.at) core::uncached::remove(u.at);
    u.at = nullptr;
}
VKAPI_ATTR void VKAPI_CALL noted_free(VkDevice d, VkDeviceMemory memory, const VkAllocationCallbacks* a) {
    {
        const std::lock_guard lock(g_uncached_mtx);
        if (const auto it = g_uncached.find(memory); it != g_uncached.end()) {
            forget_map(it->second);
            g_uncached.erase(it);
        }
    }
    g_free(d, memory, a);
}
VKAPI_ATTR VkResult VKAPI_CALL noted_map(VkDevice d, VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize size, VkMemoryMapFlags flags,
                                         void** out) {
    const VkResult r = g_map(d, memory, offset, size, flags, out);
    if (r != VK_SUCCESS || !*out) return r;
    const std::lock_guard lock(g_uncached_mtx);
    if (const auto it = g_uncached.find(memory); it != g_uncached.end()) {
        forget_map(it->second);
        it->second.at = *out;
        core::uncached::add(*out, static_cast<size_t>(size == VK_WHOLE_SIZE ? it->second.size - offset : size));
    }
    return r;
}
VKAPI_ATTR void VKAPI_CALL noted_unmap(VkDevice d, VkDeviceMemory memory) {
    note_map(memory, nullptr);
    g_unmap(d, memory);
}

void compile_in_plain_mode() {
    if (!vkCreateGraphicsPipelines || !vkCreateComputePipelines || vkCreateGraphicsPipelines == &plain_create_graphics) return;
    g_create_graphics = std::exchange(vkCreateGraphicsPipelines, &plain_create_graphics);
    g_create_compute = std::exchange(vkCreateComputePipelines, &plain_create_compute);
}
}  // namespace

PipelineDestroys pipeline_destroys() {
    return {g_pipes_destroyed.load(std::memory_order_relaxed), g_pipe_destroyed_ns.load(std::memory_order_relaxed)};
}

void make_waits_patient() {
    if (!vkWaitForFences || !vkGetFenceStatus || !vkQueueWaitIdle || !vkDeviceWaitIdle || vkWaitForFences == &patient_wait_fences) return;
    g_wait_fences = std::exchange(vkWaitForFences, &patient_wait_fences);
    g_fence_status = std::exchange(vkGetFenceStatus, &patient_fence_status);
    g_queue_idle = std::exchange(vkQueueWaitIdle, &patient_queue_idle);
    g_device_idle = std::exchange(vkDeviceWaitIdle, &patient_device_idle);
}

void note_uncached_maps(const VkPhysicalDeviceMemoryProperties& types) {
    if (!vkAllocateMemory || !vkFreeMemory || !vkMapMemory || !vkUnmapMemory || vkMapMemory == &noted_map) return;
    for (uint32_t i = 0; i < types.memoryTypeCount; ++i) {
        if (types.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) g_uncached_types |= 1u << i;
    }
    g_allocate = std::exchange(vkAllocateMemory, &noted_allocate);
    g_free = std::exchange(vkFreeMemory, &noted_free);
    g_map = std::exchange(vkMapMemory, &noted_map);
    g_unmap = std::exchange(vkUnmapMemory, &noted_unmap);
}

void note_map(VkDeviceMemory memory, void* at) {
    if (g_uncached_types == 0) return;
    const std::lock_guard lock(g_uncached_mtx);
    const auto it = g_uncached.find(memory);
    if (it == g_uncached.end()) return;
    forget_map(it->second);
    if (!at) return;
    it->second.at = at;
    core::uncached::add(at, static_cast<size_t>(it->second.size));
}

void set_device_dispatch(bool device_table) {
    g_device_dispatch.store(device_table, std::memory_order_relaxed);
}

void load_vulkan_device_functions(VkDevice device) {
    if (!g_device_dispatch.load(std::memory_order_relaxed)) {
        MLR_LOGI(kTag, "Vulkan dispatch: loader trampolines (device table off by setting): 0 of %u device-level entry "
                 "points re-resolved; vkCmdDraw in %s", kDeviceFunctionCount,
                 library_of(reinterpret_cast<const void*>(vkCmdDraw)));
        count_pipeline_destroys();
        compile_in_plain_mode();
        return;
    }
    if (device == VK_NULL_HANDLE || !vkGetDeviceProcAddr) {
        MLR_LOGE(kTag, "Vulkan dispatch: no device / vkGetDeviceProcAddr, staying on the loader trampolines");
        return;
    }
    // Runs on the thread that creates the device, before the Metal runtime, the game's threads and the frame
    // generation libraries exist (game_runner: VkContext::init precedes register_metal_framework). So nothing reads
    // these pointers while they change, and wrappers installed later (the call-accounting thunks of
    // install_vk_call_accounting) wrap the device's addresses instead of being overwritten by them. LSFG
    // resolves its own tables from vkGetInstanceProcAddr and never see these pointers.
    unsigned resolved = 0, moved = 0, kept = 0;
#define MLR_VK_DEVICE(name)                                                                                    \
    if (auto fn = reinterpret_cast<PFN_##name>(vkGetDeviceProcAddr(device, #name))) {                          \
        if (fn != name) ++moved;                                                                               \
        name = fn;                                                                                             \
        ++resolved;                                                                                            \
    } else {                                                                                                   \
        ++kept;                                                                                                \
        MLR_LOGW(kTag, "Vulkan dispatch: vkGetDeviceProcAddr(%s) = NULL, keeping the loader's %p", #name,      \
                 reinterpret_cast<const void*>(name));                                                         \
    }
    MLR_VK_DEVICE_FUNCTIONS(MLR_VK_DEVICE)
#undef MLR_VK_DEVICE
    MLR_LOGI(kTag, "Vulkan dispatch: device table (vkGetDeviceProcAddr): %u of %u device-level entry points "
             "re-resolved (%u at a new address), %u kept on the loader; vkCmdDraw in %s",
             resolved, kDeviceFunctionCount, moved, kept, library_of(reinterpret_cast<const void*>(vkCmdDraw)));
    count_pipeline_destroys();
    compile_in_plain_mode();
}

void* open_system_vulkan_loader() {
#ifdef __ANDROID__
    constexpr const char* kLoader = "libvulkan.so";
#else
    // glibc systems ship the Khronos loader under its soname only; libvulkan.so is the -dev package's link.
    constexpr const char* kLoader = "libvulkan.so.1";
#endif
    void* h = dlopen(kLoader, RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        const char* err = dlerror();
        MLR_LOGE(kTag, "dlopen(%s) failed: %s", kLoader, err ? err : "?");
    }
    return h;
}

void reset_vulkan_functions() {
#define MLR_VK_RESET(name) name = nullptr;
    MLR_VK_FUNCTIONS(MLR_VK_RESET)
    MLR_VK_RT_FUNCTIONS(MLR_VK_RESET)
#undef MLR_VK_RESET
}

bool load_vulkan_ray_tracing_functions(VkDevice device) {
    unsigned unresolved = 0;
#define MLR_VK_DEVICE(name)                                                                       \
    name = reinterpret_cast<PFN_##name>(vkGetDeviceProcAddr(device, #name));                      \
    if (!name) {                                                                                  \
        ++unresolved;                                                                             \
        MLR_LOGE(kTag, "Ray tracing entry point %s is not provided by the driver", #name);        \
    }
    MLR_VK_RT_FUNCTIONS(MLR_VK_DEVICE)
#undef MLR_VK_DEVICE
    return unresolved == 0;
}

bool load_vulkan_global_functions(void* loader, const char* label) {
    reset_vulkan_functions();
    if (!loader) return false;
    unsigned found = 0, missing = 0;
#define MLR_VK_DLSYM(name)                                                   \
    name = reinterpret_cast<PFN_##name>(dlsym(loader, #name));               \
    if (name) ++found; else ++missing;
    MLR_VK_FUNCTIONS(MLR_VK_DLSYM)
#undef MLR_VK_DLSYM
    MLR_LOGI(kTag, "Vulkan loader [%s]: %u entry points exported, %u left for vkGetInstanceProcAddr",
             label ? label : "?", found, missing);
    if (!vkGetInstanceProcAddr || !vkCreateInstance) {
        MLR_LOGE(kTag, "Vulkan loader [%s] lacks vkGetInstanceProcAddr/vkCreateInstance", label ? label : "?");
        return false;
    }
    return true;
}

void load_vulkan_instance_functions(VkInstance instance) {
    unsigned unresolved = 0;
#define MLR_VK_INSTANCE(name)                                                                     \
    if (!name) {                                                                                  \
        name = reinterpret_cast<PFN_##name>(vkGetInstanceProcAddr(instance, #name));              \
        if (name) {                                                                               \
            MLR_LOGI(kTag, "Vulkan entry point %s resolved via vkGetInstanceProcAddr", #name);    \
        } else {                                                                                  \
            ++unresolved;                                                                         \
            MLR_LOGE(kTag, "Vulkan entry point %s is not provided by the loader/driver", #name);  \
        }                                                                                         \
    }
    MLR_VK_FUNCTIONS(MLR_VK_INSTANCE)
#undef MLR_VK_INSTANCE
    if (unresolved) MLR_LOGE(kTag, "%u Vulkan entry points unresolved", unresolved);
}

}  // namespace machlator::gfx::vk
