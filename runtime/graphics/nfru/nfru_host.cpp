#include "nfru_host.hpp"

#include <mutex>

#if defined(__ANDROID__)
#include <pthread.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <thread>
#include <vector>

#include "../fsr4lite/fsr4lite_host.hpp"
#include "nfru_net.hpp"
#endif

#include "../../core/logger.hpp"

namespace machlator::gfx::nfru {
namespace {
std::mutex g_mtx;
std::string g_file;
}  // namespace

void set_file(const std::string& path) {
    std::lock_guard lock(g_mtx);
    g_file = path;
}

#if defined(__ANDROID__)

namespace {
constexpr const char* kTag = "MLR_NFRU";

uint32_t memory_type(vk::VkContext* vk, uint32_t bits) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(vk->physical_device(), &mp);
    for (const VkMemoryPropertyFlags want : {VkMemoryPropertyFlags(VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT), VkMemoryPropertyFlags(0)}) {
        for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
            if ((bits >> i & 1u) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
        }
    }
    return UINT32_MAX;
}

// The NPU's shared buffer as a buffer of the GPU's. Null = done, else why not.
const char* import_buffer(Net& n, AHardwareBuffer* ahb, VkDeviceSize bytes) {
    const VkDevice dev = n.vk->device();
    const auto properties = reinterpret_cast<PFN_vkGetAndroidHardwareBufferPropertiesANDROID>(
        vkGetDeviceProcAddr(dev, "vkGetAndroidHardwareBufferPropertiesANDROID"));
    if (!ahb || !properties) return "the NPU's memory cannot be shared with the GPU";
    VkExternalMemoryBufferCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
    external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;
    VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    ci.pNext = &external;
    ci.size = bytes;
    ci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (vkCreateBuffer(dev, &ci, nullptr, &n.buffer) != VK_SUCCESS) return "no GPU buffer over the NPU's memory";
    VkMemoryRequirements need{};
    vkGetBufferMemoryRequirements(dev, n.buffer, &need);
    VkAndroidHardwareBufferPropertiesANDROID have{VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID};
    if (properties(dev, ahb, &have) != VK_SUCCESS || have.allocationSize < need.size) return "the GPU does not take the NPU's memory";
    const uint32_t type = memory_type(n.vk, have.memoryTypeBits & need.memoryTypeBits);
    if (type == UINT32_MAX) return "no GPU memory type for the NPU's memory";
    VkImportAndroidHardwareBufferInfoANDROID import{VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID};
    import.buffer = ahb;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.pNext = &import;
    ai.allocationSize = have.allocationSize;
    ai.memoryTypeIndex = type;
    if (vkAllocateMemory(dev, &ai, nullptr, &n.memory) != VK_SUCCESS || vkBindBufferMemory(dev, n.buffer, n.memory, 0) != VK_SUCCESS)
        return "the NPU's memory could not be imported into the GPU";
    return nullptr;
}

void drop(Net& n, const fsr4lite::NpuNet* npu) {
    n.queue.reset();
    const VkDevice dev = n.vk->device();
    for (uint32_t i = 0; i < JobQueue::kPairs; ++i) {
        for (VkEvent* e : {&n.reached[i], &n.done[i]}) {
            if (*e != VK_NULL_HANDLE) vkDestroyEvent(dev, *e, nullptr);
            *e = VK_NULL_HANDLE;
        }
    }
    if (n.buffer != VK_NULL_HANDLE) vkDestroyBuffer(dev, n.buffer, nullptr);
    if (n.memory != VK_NULL_HANDLE) vkFreeMemory(dev, n.memory, nullptr);
    n.buffer = VK_NULL_HANDLE;
    n.memory = VK_NULL_HANDLE;
    if (n.npu && npu) npu->close(n.npu);
    n.npu = nullptr;
}

// Everything but the last step. Empty = it went well.
std::string make(Net& n, const fsr4lite::NpuNet** npu_out) {
    std::string why, dir;
    const fsr4lite::NpuNet* npu = fsr4lite::npu_net(&dir, &why);
    if (!npu) return why;
    *npu_out = npu;
    std::string path;
    {
        std::lock_guard lock(g_mtx);
        path = g_file;
    }
    std::vector<uint8_t> file;
    {
        std::ifstream f(path, std::ios::binary);
        file.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }
    if (file.empty()) return "the network's file cannot be read";
    NetData data;
    if (!read_network(file, data, why)) return why;
    n.answer_step = data.answer_step();
    const std::vector<uint8_t> wpack = describe_network(data, n.w, n.h);
    if (wpack.empty()) return "no network for a picture of this size";
    uint32_t hash = 2166136261u;  // FNV-1a: the compiled network is kept by the description it was made of
    for (const uint8_t b : wpack) hash = (hash ^ b) * 16777619u;
    char name[64];
    std::snprintf(name, sizeof(name), "nfru_%ux%u_%08x", n.w, n.h, hash);
    constexpr VkDeviceSize kAlign = 65536;
    const auto up = [](VkDeviceSize v) { return (v + kAlign - 1) & ~(kAlign - 1); };
    n.in_bytes = VkDeviceSize(n.w) * n.h * kNetIn;
    n.out_bytes = VkDeviceSize(n.w) * n.h * kNetOut;
    n.in_offs[1] = up(n.in_bytes);
    n.out_offs[0] = 2 * n.in_offs[1];
    n.out_offs[1] = n.out_offs[0] + up(n.out_bytes);
    const VkDeviceSize bytes = n.out_offs[1] + up(n.out_bytes);
    const uint64_t in[2] = {n.in_offs[0], n.in_offs[1]}, out[2] = {n.out_offs[0], n.out_offs[1]};
    n.npu = npu->open(dir.c_str(), wpack.data(), wpack.size(), name, bytes, in, out);
    if (!n.npu) return std::string("the NPU does not take the network (") + npu->error() + ")";
    if (const char* no = import_buffer(n, static_cast<AHardwareBuffer*>(npu->buffer(n.npu)), bytes)) return no;
    const VkEventCreateInfo ei{VK_STRUCTURE_TYPE_EVENT_CREATE_INFO, nullptr, 0};
    for (uint32_t i = 0; i < JobQueue::kPairs; ++i) {
        if (vkCreateEvent(n.vk->device(), &ei, nullptr, &n.reached[i]) != VK_SUCCESS ||
            vkCreateEvent(n.vk->device(), &ei, nullptr, &n.done[i]) != VK_SUCCESS)
            return "no events for the order between the GPU and the NPU";
    }
    return "";
}

JobQueue::Hooks hooks_of(Net* n, const fsr4lite::NpuNet* npu) {
    JobQueue::Hooks h;
    const VkDevice dev = n->vk->device();
    h.begin = [] {
        pthread_setname_np(pthread_self(), "mlr_nfru");
        // The GPU stands still until this thread has seen the frame and sent it on.
        setpriority(PRIO_PROCESS, static_cast<id_t>(gettid()), -8);
        prctl(PR_SET_TIMERSLACK, 5000ul, 0ul, 0ul, 0ul);
    };
    h.reset = [n, dev](uint32_t i) {
        vkResetEvent(dev, n->reached[i]);
        vkResetEvent(dev, n->done[i]);
    };
    h.reached = [n, dev](uint32_t i) {
        const VkResult r = vkGetEventStatus(dev, n->reached[i]);
        return r == VK_EVENT_SET ? 1 : r == VK_EVENT_RESET ? 0 : -1;
    };
    h.run = [n, npu](uint32_t slot, double* ms) { return npu->run(n->npu, static_cast<int>(slot), ms) != 0; };
    h.let_go = [n, dev](uint32_t i) { vkSetEvent(dev, n->done[i]); };
    h.awake = [npu](bool on) { npu->awake(on ? 1 : 0); };
    return h;
}
}  // namespace

const char* missing() {
    if (!fsr4lite::npu_files()) return "the NPU's files are not installed";
    std::lock_guard lock(g_mtx);
    return g_file.empty() ? "the network's file is not downloaded" : nullptr;
}

std::shared_ptr<Net> open(vk::VkContext* vk, uint32_t out_w, uint32_t out_h, std::function<const char*()> also) {
    auto n = std::make_shared<Net>();
    n->vk = vk;
    n->out_w = out_w;
    n->out_h = out_h;
    n->w = net_side(out_w);
    n->h = net_side(out_h);
    if (!vk->supports_android_buffers()) {
        n->why = "the graphics driver cannot share memory with the NPU";
        n->state.store(-1, std::memory_order_release);
        return n;
    }
    std::thread([n, also = std::move(also)] {
        pthread_setname_np(pthread_self(), "mlr_nfru_make");
        setpriority(PRIO_PROCESS, static_cast<id_t>(gettid()), 5);  // the game goes first
        const auto t0 = std::chrono::steady_clock::now();
        const fsr4lite::NpuNet* npu = nullptr;
        std::string why = make(*n, &npu);
        if (why.empty()) {
            if (const char* no = also()) why = no;
        }
        if (!why.empty()) {
            drop(*n, npu);
            n->why = why;
            MLR_LOGW(kTag, "NFRU cannot run at %ux%u: %s", n->out_w, n->out_h, why.c_str());
            n->state.store(-1, std::memory_order_release);
            return;
        }
        n->queue = std::make_unique<JobQueue>(hooks_of(n.get(), npu));
        MLR_LOGI(kTag, "NFRU for %ux%u: its network (%ux%u) is ready on the NPU, made in %.0f ms in the background", n->out_w,
                 n->out_h, n->w, n->h,
                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        n->state.store(1, std::memory_order_release);
    }).detach();
    return n;
}

bool begin(Net& n, Turn* t) {
    JobQueue::Job j;
    if (n.state.load(std::memory_order_acquire) != 1 || !n.queue->push(&j)) return false;
    *t = {n.reached[j.pair], n.done[j.pair], j.slot};
    return true;
}

void close(std::shared_ptr<Net> n) {
    if (!n || n->state.load(std::memory_order_acquire) != 1) return;
    std::thread([n = std::move(n)] {
        pthread_setname_np(pthread_self(), "mlr_nfru_drop");
        std::string dir, why;
        drop(*n, fsr4lite::npu_net(&dir, &why));
    }).detach();
}

#else

const char* missing() { return "it is part of the Android build only"; }
std::shared_ptr<Net> open(vk::VkContext* vk, uint32_t out_w, uint32_t out_h, std::function<const char*()>) {
    auto n = std::make_shared<Net>();
    n->vk = vk;
    n->out_w = out_w;
    n->out_h = out_h;
    n->why = missing();
    n->state.store(-1, std::memory_order_release);
    return n;
}
bool begin(Net&, Turn*) { return false; }
void close(std::shared_ptr<Net>) {}

#endif

}  // namespace machlator::gfx::nfru
