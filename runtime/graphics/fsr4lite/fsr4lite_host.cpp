#include "fsr4lite_host.hpp"

#if defined(__ANDROID__)
#include <dlfcn.h>
#include <pthread.h>
#include <sys/resource.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>
#endif

#include "../../core/logger.hpp"

namespace machlator::gfx::fsr4lite {

#if defined(__ANDROID__)
namespace {

constexpr const char* kTag = "MLR_FSR4L";
constexpr const char* kLib = "libmlr_fsr4lite.so";

// Mirrors runtime/third_party/fsr4lite/fsr4lite_bridge.h. Keep the two in step.
struct Fsr4lDevice {
    PFN_vkGetInstanceProcAddr get_instance_proc;
    VkInstance instance;
    VkPhysicalDevice physical;
    VkDevice device;
    VkPipelineCache pipeline_cache;
    uint32_t float16, int_dot, compute_derivatives, android_buffers;
};
struct Fsr4lImage {
    VkImage image;
    VkImageView view;
    VkFormat format;
    VkImageLayout layout;
};
struct Fsr4lFrame {
    Fsr4lImage color, depth, motion, output, exposure;
    uint32_t output_storage;
    uint32_t render_w, render_h, out_w, out_h;
    float jitter_x, jitter_y;
    float mv_scale_x, mv_scale_y;
    float pre_exposure;
    uint32_t reset, auto_exposure;
    uint32_t npu;
};
struct Fsr4lResult {
    uint32_t npu;
    uint32_t gpu_us, npu_us;
    const char* reason;
};
using LogFn = void (*)(int prio, const char* tag, const char* msg);
struct Api {
    void (*set_log)(LogFn) = nullptr;
    void* (*create)(const Fsr4lDevice*, uint32_t, uint32_t, int, const char*) = nullptr;
    int (*ready)(const void*) = nullptr;
    const char* (*reason)(const void*) = nullptr;
    const char* (*npu_state)(const void*) = nullptr;
    int (*record)(void*, VkCommandBuffer, const Fsr4lFrame*, Fsr4lResult*) = nullptr;
    void (*destroy)(void*) = nullptr;
};

std::mutex g_mtx;
bool g_tried = false, g_open = false;
Api g_api;
NpuNet g_npu_net;
std::string g_error, g_npu_dir;

void engine_log(int prio, const char* tag, const char* msg) {
    char full[48];
    std::snprintf(full, sizeof(full), "MLR_FSR4L/%s", tag ? tag : "Lite");
    if (prio >= 6) MLR_LOGE(full, "%s", msg);
    else if (prio == 5) MLR_LOGW(full, "%s", msg);
    else MLR_LOGI(full, "%s", msg);
}

template <typename T>
bool bind(void* lib, T& fn, const char* name) {
    fn = reinterpret_cast<T>(dlsym(lib, name));
    if (!fn) g_error = std::string(kLib) + " does not export " + name;
    return fn != nullptr;
}

bool open(std::string* why) {
    std::lock_guard lock(g_mtx);
    if (!g_tried) {
        g_tried = true;
        void* lib = dlopen(kLib, RTLD_NOW | RTLD_LOCAL);
        if (!lib) {
            const char* e = dlerror();
            g_error = std::string(kLib) + " does not load: " + (e ? e : "?");
        } else {
            g_open = bind(lib, g_api.set_log, "fsr4l_set_log") && bind(lib, g_api.create, "fsr4l_create") &&
                     bind(lib, g_api.ready, "fsr4l_ready") && bind(lib, g_api.reason, "fsr4l_reason") &&
                     bind(lib, g_api.npu_state, "fsr4l_npu_state") && bind(lib, g_api.record, "fsr4l_record") &&
                     bind(lib, g_api.destroy, "fsr4l_destroy") && bind(lib, g_npu_net.open, "npunet_open") &&
                     bind(lib, g_npu_net.error, "npunet_error") && bind(lib, g_npu_net.buffer, "npunet_buffer") &&
                     bind(lib, g_npu_net.run, "npunet_run") && bind(lib, g_npu_net.awake, "npunet_awake") &&
                     bind(lib, g_npu_net.close, "npunet_close");
            if (g_open) g_api.set_log(&engine_log);
        }
        if (!g_open) MLR_LOGE(kTag, "FSR 4 Lite: %s", g_error.c_str());
    }
    if (!g_open) *why = g_error;
    return g_open;
}

Fsr4lImage img(const Image& i) { return {i.image, i.view, i.format, i.layout}; }

}  // namespace

void set_npu_files(const std::string& dir, const std::string& arch) {
    std::lock_guard lock(g_mtx);
    g_npu_dir = dir;
    // The engine takes the stub and the skel of the version the player's files are for, also on a chip it does not know.
    // A value from the game's list of variables stays.
    static bool ours = false;
    if (!ours && std::getenv("MACHLATOR_HTP_ARCH")) return;
    ours = !arch.empty();
    if (ours) ::setenv("MACHLATOR_HTP_ARCH", arch.c_str(), 1);
    else ::unsetenv("MACHLATOR_HTP_ARCH");
}
bool npu_files() {
    std::lock_guard lock(g_mtx);
    return !g_npu_dir.empty();
}

const NpuNet* npu_net(std::string* dir, std::string* why) {
    if (!open(why)) return nullptr;
    std::lock_guard lock(g_mtx);
    *dir = g_npu_dir;
    if (dir->empty()) *why = "the NPU's files are not installed";
    return dir->empty() ? nullptr : &g_npu_net;
}

std::shared_ptr<Context> build(vk::VkContext* vk, uint32_t out_w, uint32_t out_h, bool depth_reversed) {
    auto c = std::make_shared<Context>();
    c->w = out_w;
    c->h = out_h;
    c->reversed = depth_reversed;
    if (!open(&c->why)) {
        c->state.store(-1, std::memory_order_release);
        return c;
    }
    const Fsr4lDevice d{vkGetInstanceProcAddr, vk->instance(), vk->physical_device(), vk->device(), vk->pipeline_cache(),
                        vk->supports_float16() ? 1u : 0u, vk->supports_int_dot() ? 1u : 0u,
                        vk->supports_compute_derivatives() ? 1u : 0u, vk->supports_android_buffers() ? 1u : 0u};
    std::string dir;
    {
        std::lock_guard lock(g_mtx);
        dir = g_npu_dir;
    }
    std::thread([c, d, dir] {
        pthread_setname_np(pthread_self(), "mlr_fsr4l_make");
        setpriority(PRIO_PROCESS, static_cast<id_t>(gettid()), 5);  // the game goes first
        const auto t0 = std::chrono::steady_clock::now();
        void* e = g_api.create(&d, c->w, c->h, c->reversed ? 1 : 0, dir.c_str());
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        if (!g_api.ready(e)) {
            c->why = g_api.reason(e);
            MLR_LOGW(kTag, "FSR 4 Lite cannot run at %ux%u: %s", c->w, c->h, c->why.c_str());
            g_api.destroy(e);
            c->state.store(-1, std::memory_order_release);
            return;
        }
        c->engine = e;
        MLR_LOGI(kTag, "FSR 4 Lite for %ux%u (depth %s) was made in %lld ms, in the background", c->w, c->h,
                 c->reversed ? "reversed" : "standard", static_cast<long long>(ms));
        c->state.store(1, std::memory_order_release);
    }).detach();
    return c;
}

bool record(Context& c, VkCommandBuffer cmd, const Frame& f, Result* r, std::string* why) {
    const Fsr4lFrame e{img(f.color), img(f.depth), img(f.motion), img(f.output), img(f.exposure),
                       f.output_storage ? 1u : 0u, f.render_w, f.render_h, f.out_w, f.out_h, f.jitter_x, f.jitter_y,
                       f.mv_scale_x, f.mv_scale_y, f.pre_exposure, f.reset ? 1u : 0u, f.auto_exposure ? 1u : 0u,
                       f.npu ? 1u : 0u};
    Fsr4lResult res{};
    if (!g_api.record(c.engine, cmd, &e, &res)) {
        *why = res.reason ? res.reason : "?";
        return false;
    }
    *r = {res.npu != 0, res.gpu_us, res.npu_us};
    return true;
}

const char* npu_state(const Context& c) { return c.engine ? g_api.npu_state(c.engine) : "standby"; }

void destroy(std::shared_ptr<Context> c) {
    if (!c || !c->engine) return;
    std::thread([c = std::move(c)] {
        pthread_setname_np(pthread_self(), "mlr_fsr4l_drop");
        g_api.destroy(c->engine);
        c->engine = nullptr;
    }).detach();
}

#else

void set_npu_files(const std::string&, const std::string&) {}
bool npu_files() { return false; }
const NpuNet* npu_net(std::string*, std::string* why) {
    *why = "the NPU is used by the Android build only";
    return nullptr;
}
std::shared_ptr<Context> build(vk::VkContext*, uint32_t out_w, uint32_t out_h, bool depth_reversed) {
    auto c = std::make_shared<Context>();
    c->w = out_w;
    c->h = out_h;
    c->reversed = depth_reversed;
    c->why = "FSR 4 Lite is part of the Android build only";
    c->state.store(-1, std::memory_order_release);
    return c;
}
bool record(Context&, VkCommandBuffer, const Frame&, Result*, std::string* why) {
    *why = "FSR 4 Lite is part of the Android build only";
    return false;
}
const char* npu_state(const Context&) { return "standby"; }
void destroy(std::shared_ptr<Context>) {}

#endif

}  // namespace machlator::gfx::fsr4lite
