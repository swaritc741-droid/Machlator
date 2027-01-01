// The PC's Vulkan driver (lavapipe) as a phone's driver without dma-bufs shows itself: the same library behind a driver
// entry point that leaves the dma-buf extensions out of the device's list. Zink then takes the paths it takes there.
// With TEST_FENCES=1 it also has VK_KHR_external_semaphore_fd, which this driver lacks here: a semaphore goes out as an
// eventfd, written when the queue has come to it, and one that came in is waited for by the submit that waits for it.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#define EXPORT __attribute__((visibility("default")))

static void* driver(const char* name) {
    static void* lib;
    if (!lib) lib = dlopen(getenv("TEST_REAL_ICD"), RTLD_NOW | RTLD_LOCAL);
    return lib ? dlsym(lib, name) : NULL;
}

static int with_fences(void) {
    const char* v = getenv("TEST_FENCES");
    return v && strcmp(v, "1") == 0;
}

static PFN_vkEnumerateDeviceExtensionProperties real_list;

static VKAPI_ATTR VkResult VKAPI_CALL list(VkPhysicalDevice dev, const char* layer, uint32_t* count, VkExtensionProperties* out) {
    VkExtensionProperties all[512];
    uint32_t n = 512, kept = 0;
    const VkResult r = real_list(dev, layer, &n, all);
    if (r < 0) return r;
    for (uint32_t i = 0; i < n; ++i) {
        if (strstr(all[i].extensionName, "dma_buf") || strstr(all[i].extensionName, "drm_format_modifier")) continue;
        if (out && kept < *count) out[kept] = all[i];
        ++kept;
    }
    if (with_fences()) {
        if (out && kept < *count) {
            memset(&out[kept], 0, sizeof out[kept]);
            strcpy(out[kept].extensionName, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME);
            out[kept].specVersion = 1;
        }
        ++kept;
    }
    const VkResult done = out && *count < kept ? VK_INCOMPLETE : VK_SUCCESS;
    if (!out || *count > kept) *count = kept;
    return done;
}

typedef PFN_vkVoidFunction (*Get)(VkInstance, const char*);

// --- VK_KHR_external_semaphore_fd, sync_fd handles only ---

static PFN_vkGetDeviceProcAddr real_get;
static PFN_vkCreateDevice real_create;
static pthread_mutex_t queue_mtx = PTHREAD_MUTEX_INITIALIZER;  // submits of this file's between the program's
static struct {
    VkSemaphore semaphore;
    int fd;
} came_in[64];

static VKAPI_ATTR VkResult VKAPI_CALL create_device(VkPhysicalDevice phys, const VkDeviceCreateInfo* ci, const VkAllocationCallbacks* a,
                                                    VkDevice* out) {
    const char* names[256];
    VkDeviceCreateInfo mine = *ci;
    uint32_t n = 0;
    for (uint32_t i = 0; i < ci->enabledExtensionCount && n < 256; ++i) {
        if (strcmp(ci->ppEnabledExtensionNames[i], VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME)) names[n++] = ci->ppEnabledExtensionNames[i];
    }
    mine.enabledExtensionCount = n;
    mine.ppEnabledExtensionNames = names;
    return real_create(phys, &mine, a, out);
}

static VKAPI_ATTR void VKAPI_CALL semaphore_kinds(VkPhysicalDevice phys, const VkPhysicalDeviceExternalSemaphoreInfo* asked,
                                                  VkExternalSemaphoreProperties* out) {
    (void)phys;
    const int fd = asked->handleType == VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
    out->exportFromImportedHandleTypes = out->compatibleHandleTypes = fd ? VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT : 0;
    out->externalSemaphoreFeatures = fd ? VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT | VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT : 0;
}

static VKAPI_ATTR VkResult VKAPI_CALL create_semaphore(VkDevice dev, const VkSemaphoreCreateInfo* ci, const VkAllocationCallbacks* a,
                                                       VkSemaphore* out) {
    VkSemaphoreCreateInfo mine = *ci;
    const VkBaseInStructure* next = (const VkBaseInStructure*)ci->pNext;
    if (next && next->sType == VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO) mine.pNext = next->pNext;
    return ((PFN_vkCreateSemaphore)real_get(dev, "vkCreateSemaphore"))(dev, &mine, a, out);
}

struct Going {
    VkDevice dev;
    VkFence fence;
    int fd;
};

static void* tell(void* p) {
    struct Going* g = p;
    ((PFN_vkWaitForFences)real_get(g->dev, "vkWaitForFences"))(g->dev, 1, &g->fence, VK_TRUE, UINT64_MAX);
    ((PFN_vkDestroyFence)real_get(g->dev, "vkDestroyFence"))(g->dev, g->fence, NULL);
    const uint64_t one = 1;
    if (write(g->fd, &one, sizeof one) != sizeof one) abort();
    close(g->fd);
    free(g);
    return NULL;
}

static VKAPI_ATTR VkResult VKAPI_CALL semaphore_out(VkDevice dev, const VkSemaphoreGetFdInfoKHR* info, int* fd) {
    VkQueue queue;
    ((PFN_vkGetDeviceQueue)real_get(dev, "vkGetDeviceQueue"))(dev, 0, 0, &queue);
    struct Going* g = calloc(1, sizeof *g);
    g->dev = dev;
    *fd = eventfd(0, EFD_CLOEXEC);
    g->fd = dup(*fd);
    const VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    ((PFN_vkCreateFence)real_get(dev, "vkCreateFence"))(dev, &fci, NULL, &g->fence);
    const VkPipelineStageFlags all = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    const VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                             .waitSemaphoreCount = 1,
                             .pWaitSemaphores = &info->semaphore,
                             .pWaitDstStageMask = &all};
    pthread_mutex_lock(&queue_mtx);
    const VkResult r = ((PFN_vkQueueSubmit)real_get(dev, "vkQueueSubmit"))(queue, 1, &si, g->fence);
    pthread_mutex_unlock(&queue_mtx);
    if (r != VK_SUCCESS) return r;
    pthread_t t;
    pthread_create(&t, NULL, tell, g);
    pthread_detach(t);
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL semaphore_in(VkDevice dev, const VkImportSemaphoreFdInfoKHR* info) {
    (void)dev;
    VkResult r = VK_ERROR_OUT_OF_HOST_MEMORY;
    if (!(info->flags & VK_SEMAPHORE_IMPORT_TEMPORARY_BIT)) return VK_ERROR_INVALID_EXTERNAL_HANDLE;
    pthread_mutex_lock(&queue_mtx);
    for (int i = 0; i < 64 && r != VK_SUCCESS; ++i) {
        if (came_in[i].semaphore) continue;
        came_in[i].semaphore = info->semaphore;
        came_in[i].fd = info->fd;
        r = VK_SUCCESS;
    }
    pthread_mutex_unlock(&queue_mtx);
    return r;
}

static PFN_vkQueueSubmit real_submit;

static VKAPI_ATTR VkResult VKAPI_CALL submit(VkQueue queue, uint32_t n, const VkSubmitInfo* infos, VkFence fence) {
    VkSubmitInfo mine[64];
    VkSemaphore left[64][16];
    VkPipelineStageFlags stages[64][16];
    if (n > 64) abort();
    pthread_mutex_lock(&queue_mtx);
    for (uint32_t i = 0; i < n; ++i) {
        mine[i] = infos[i];
        uint32_t kept = 0;
        if (infos[i].waitSemaphoreCount > 16) abort();
        for (uint32_t k = 0; k < infos[i].waitSemaphoreCount; ++k) {
            int fd = -1;
            for (int c = 0; c < 64; ++c) {
                if (came_in[c].semaphore != infos[i].pWaitSemaphores[k] || !came_in[c].semaphore) continue;
                fd = came_in[c].fd;
                came_in[c].semaphore = VK_NULL_HANDLE;
            }
            if (fd >= 0) {
                struct pollfd p = {.fd = fd, .events = POLLIN};
                poll(&p, 1, -1);
                close(fd);
                continue;
            }
            left[i][kept] = infos[i].pWaitSemaphores[k];
            stages[i][kept++] = infos[i].pWaitDstStageMask[k];
        }
        if (kept != infos[i].waitSemaphoreCount) {
            mine[i].waitSemaphoreCount = kept;
            mine[i].pWaitSemaphores = left[i];
            mine[i].pWaitDstStageMask = stages[i];
        }
    }
    const VkResult r = real_submit(queue, n, mine, fence);
    pthread_mutex_unlock(&queue_mtx);
    return r;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL device_function(VkDevice dev, const char* name) {
    if (strcmp(name, "vkGetSemaphoreFdKHR") == 0) return (PFN_vkVoidFunction)semaphore_out;
    if (strcmp(name, "vkImportSemaphoreFdKHR") == 0) return (PFN_vkVoidFunction)semaphore_in;
    if (strcmp(name, "vkCreateSemaphore") == 0) return (PFN_vkVoidFunction)create_semaphore;
    if (strcmp(name, "vkGetDeviceProcAddr") == 0) return (PFN_vkVoidFunction)device_function;
    PFN_vkVoidFunction f = real_get(dev, name);
    if (f && strcmp(name, "vkQueueSubmit") == 0) {
        real_submit = (PFN_vkQueueSubmit)f;
        return (PFN_vkVoidFunction)submit;
    }
    return f;
}

static PFN_vkVoidFunction with_fences_too(const char* name, PFN_vkVoidFunction f) {
    if (!f || !with_fences()) return f;
    if (strcmp(name, "vkGetDeviceProcAddr") == 0) {
        real_get = (PFN_vkGetDeviceProcAddr)f;
        return (PFN_vkVoidFunction)device_function;
    }
    if (strcmp(name, "vkCreateDevice") == 0) {
        real_create = (PFN_vkCreateDevice)f;
        return (PFN_vkVoidFunction)create_device;
    }
    if (strncmp(name, "vkGetPhysicalDeviceExternalSemaphoreProperties", 46) == 0) return (PFN_vkVoidFunction)semaphore_kinds;
    return f;
}

EXPORT PFN_vkVoidFunction vk_icdGetInstanceProcAddr(VkInstance inst, const char* name) {
    Get get = (Get)driver("vk_icdGetInstanceProcAddr");
    PFN_vkVoidFunction f = get ? get(inst, name) : NULL;
    if (f && strcmp(name, "vkEnumerateDeviceExtensionProperties") == 0) {
        real_list = (PFN_vkEnumerateDeviceExtensionProperties)f;
        return (PFN_vkVoidFunction)list;
    }
    return with_fences_too(name, f);
}

EXPORT PFN_vkVoidFunction vk_icdGetPhysicalDeviceProcAddr(VkInstance inst, const char* name) {
    if (strcmp(name, "vkEnumerateDeviceExtensionProperties") == 0) return vk_icdGetInstanceProcAddr(inst, name);
    Get get = (Get)driver("vk_icdGetPhysicalDeviceProcAddr");
    return get ? with_fences_too(name, get(inst, name)) : NULL;
}

EXPORT VkResult vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t* version) {
    VkResult (*negotiate)(uint32_t*) = (VkResult (*)(uint32_t*))driver("vk_icdNegotiateLoaderICDInterfaceVersion");
    return negotiate ? negotiate(version) : VK_ERROR_INCOMPATIBLE_DRIVER;
}
