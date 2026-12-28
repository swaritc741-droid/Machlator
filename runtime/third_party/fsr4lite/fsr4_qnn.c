// Part of Machlator's libmlr_fsr4lite.so. From Winlator-NeuralScale v6 (https://github.com/michaelisomer-cyber/Winlator-NeuralScale,
// commit 6d102e3386093368311ae5a1592a44b04d535591, app/src/main/cpp/fsr4npu/fsr4_qnn.c), GPL-3.0 (LICENSE in this folder).
// Changed for Machlator on 2026-12-19: the other networks and their calls are left out; the network description comes from memory; the phone's Hexagon
// version picks the files, and the stub is loaded before libQnnHtp.so asks for it; names, log.
//
// Clean-room Qualcomm QNN HTP runtime management and zero-copy AHardwareBuffer/dmabuf
// shared tensor binding.
// Adapted from BananaNative's verified SM8850 (Adreno 840 / Hexagon HTP v81) runtime.
#define _GNU_SOURCE
#include "fsr4_qnn.h"

#include <android/dlext.h>
#include <android/hardware_buffer.h>
#include "fsr4lite_port.h"
#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <time.h>
#include <unistd.h>

#define F4_LOGI(...) mlr_fsr4l_log(4, "NPU", __VA_ARGS__)
#define F4_LOGW(...) mlr_fsr4l_log(5, "NPU", __VA_ARGS__)
#define F4_LOGE(...) mlr_fsr4l_log(6, "NPU", __VA_ARGS__)

typedef struct {
    int version;
    int numFds;
    int numInts;
    int data[];
} fsr4_native_handle;

typedef int (*pfn_remote_handle_control)(uint32_t req, void *data, uint32_t len);
typedef void *(*pfn_rpcmem_alloc)(int heapid, uint32_t flags, int size);
typedef void (*pfn_rpcmem_free)(void *po);
typedef int (*pfn_rpcmem_to_fd)(void *po);
typedef Qnn_ErrorHandle_t (*pfn_qnn_get_providers)(const QnnInterface_t ***list, uint32_t *n);
typedef Qnn_ErrorHandle_t (*pfn_qnn_sys_get_providers)(const QnnSystemInterface_t ***list, uint32_t *n);
typedef const fsr4_native_handle *(*pfn_ahb_get_native_handle)(const AHardwareBuffer *buf);

typedef struct {
    int refs;
    void *lib_stub;
    char power_mode[32];
    void *lib_cdsp, *lib_sys, *lib_htp, *lib_prep;
    const QnnSystemInterface_ImplV1_11_t *S;
    const QnnInterface_ImplV2_36_t *Q;
    Qnn_LogHandle_t logger;
    Qnn_BackendHandle_t backend;
    Qnn_DeviceHandle_t device;
    const QnnHtpDevice_PerfInfrastructure_t *perf;
    uint32_t power_id;
    int has_power_id;
    size_t dline;
} qnn_rt;

static pthread_mutex_t g_rt_mu = PTHREAD_MUTEX_INITIALIZER;
static qnn_rt g_rt;
// When a graph ran last (microseconds). Beside g_rt: graphs of different networks run at the same time, without g_rt_mu.
static int64_t g_last_exec_us;
static char g_held_mode[16], g_wanted_mode[16];  // wl_fsr4_qnn_hold_power_mode (g_rt_mu)
static char g_qnn_last_err[64] = "none";

static void set_qnn_err(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_qnn_last_err, sizeof g_qnn_last_err, fmt, ap);
    va_end(ap);
}

const char *wl_fsr4_qnn_last_error(void) {
    return g_qnn_last_err;
}

typedef struct {
    AHardwareBuffer *ahb;
    void *lib_nativewin;
    void *lib_rpc;
    void *rpc_ptr;
    pfn_rpcmem_free rpc_free;
    int is_heap;
    int dmabuf_fd;
    uint8_t *mapped;
    size_t bytes;
} qnn_ahb;

typedef struct {
    int ready;
    int nslots;
    int urgent;
    Qnn_ContextHandle_t ctx;
    Qnn_GraphHandle_t graph;
    Qnn_Tensor_t in_t[2], out_t[2];
    Qnn_MemHandle_t in_mh[2], out_mh[2];
    char *names[4];
    uint32_t *dims[4];
    uint8_t *dyns[4];
    void *qextra[4];
} qnn_graph;

struct wl_fsr4_qnn {
    char dir[512];
    int has_rt;
    pthread_mutex_t exec_mu;  // one run of this network at a time, and none while it goes
    size_t dline;
    qnn_ahb buf;
    qnn_graph presets[2];
};

static double mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec * 1e-6;
}

static size_t query_dcache_line(void) {
#if defined(__aarch64__)
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    size_t sz = (size_t)4u << ((ctr >> 16) & 0xfu);
    return sz >= 16u ? sz : 64u;
#else
    return 64u;
#endif
}

static void civac_range(const void *ptr, size_t bytes, size_t line) {
#if defined(__aarch64__)
    if (!ptr || !bytes) return;
    uintptr_t p = (uintptr_t)ptr & ~(uintptr_t)(line - 1);
    uintptr_t end = ((uintptr_t)ptr + bytes + line - 1) & ~(uintptr_t)(line - 1);
    for (; p < end; p += line) __asm__ volatile("dc civac, %0" : : "r"(p) : "memory");
    __asm__ volatile("dsb sy" : : : "memory");
#else
    (void)ptr; (void)bytes; (void)line;
#endif
}

static int qnn_log_verbose(void) {
    const char *e = getenv("MACHLATOR_FSR4_NPU_LOG");
    return e && atoi(e) >= 2;
}

static void qnn_log_cb(const char *fmt, uint32_t level, uint64_t ts, va_list args) {
    (void)ts;
    if (!fmt) return;
    if (level > QNN_LOG_LEVEL_WARN && !qnn_log_verbose()) return;
    char msg[512];
    vsnprintf(msg, sizeof msg, fmt, args);
    size_t n = strlen(msg);
    while (n > 0 && (msg[n - 1] == '\n' || msg[n - 1] == '\r')) msg[--n] = 0;
    if (level <= QNN_LOG_LEVEL_ERROR) F4_LOGE("QNN: %s", msg);
    else F4_LOGI("QNN: %s", msg);
}

static void ensure_adsp_path(const char *fsr4_dir) {
    char adsp[600];
    snprintf(adsp, sizeof adsp, "%s/adsp", fsr4_dir);
    const char *cur = getenv("ADSP_LIBRARY_PATH");
    if (cur && strstr(cur, adsp)) return;
    char next[1536];
    if (cur && *cur) snprintf(next, sizeof next, "%s;%s", adsp, cur);
    else snprintf(next, sizeof next, "%s;/vendor/dsp/cdsp;/vendor/lib/rfsa/adsp;/system/lib/rfsa/adsp", adsp);
    setenv("ADSP_LIBRARY_PATH", next, 1);
}

typedef struct android_namespace_t *(*pfn_get_exported_ns)(const char *name);

static struct android_namespace_t *get_sphal_ns(void) {
    static int probed = 0;
    static struct android_namespace_t *ns = NULL;
    if (probed) return ns;
    probed = 1;
    pfn_get_exported_ns fn = (pfn_get_exported_ns)dlsym(RTLD_DEFAULT, "android_get_exported_namespace");
    if (!fn) {
        void *h = dlopen("libdl_android.so", RTLD_NOW | RTLD_LOCAL);
        if (!h) h = dlopen("/system/lib64/libdl_android.so", RTLD_NOW | RTLD_LOCAL);
        if (h) fn = (pfn_get_exported_ns)dlsym(h, "android_get_exported_namespace");
    }
    if (fn) {
        ns = fn("sphal");
        if (ns) F4_LOGI("Acquired Android 'sphal' linker namespace for Hexagon FastRPC/QNN");
    }
    return ns;
}

static void *dlopen_in_sphal(const char *path, int flags) {
    struct android_namespace_t *ns = get_sphal_ns();
    if (!ns) return NULL;
    android_dlextinfo ext;
    memset(&ext, 0, sizeof ext);
    ext.flags = ANDROID_DLEXT_USE_NAMESPACE;
    ext.library_namespace = ns;
    return android_dlopen_ext(path, flags, &ext);
}

// ---- The Hexagon version of this phone ----
// A skel (the part that runs on the NPU) and its stub are made for one version. Every chip since the Snapdragon 8 Gen 2 is
// listed by its model; the platform's name comes second, for several chips share one (SM8735 calls itself "sun", as the
// SM8750 does, and has an older NPU: Qualcomm's library asks for the V73 stub there, and with the V75 files made no device).
static const char *htp_arch(void) {
    static const struct { const char *model, *arch; } k_models[] = {
        {"SM8550", "73"}, {"QCS8550", "73"}, {"SM8635", "73"}, {"SM8735", "73"},
        {"SM8650", "75"},
        {"SM8750", "79"}, {"CQ8725", "79"},
        {"SM8845", "81"}, {"SM8850", "81"},
    };
    static const struct { const char *platform, *arch; } k_platforms[] = {
        {"kalama", "73"}, {"cliffs", "73"}, {"pineapple", "75"}, {"sun", "79"}, {"canoe", "81"},
    };
    static char s_env[8];
    const char *e = getenv("MACHLATOR_HTP_ARCH");
    if (e && strlen(e) == 2 && isdigit((unsigned char)e[0]) && isdigit((unsigned char)e[1])) {
        snprintf(s_env, sizeof s_env, "%s", e);
        return s_env;
    }
    static const char *const model_props[] = {"ro.soc.model", "ro.vendor.qti.soc_model"};
    static const char *const platform_props[] = {"ro.board.platform", "ro.vendor.qti.soc_name"};
    char v[PROP_VALUE_MAX];
    for (size_t p = 0; p < 2; p++) {
        if (__system_property_get(model_props[p], v) <= 0) continue;
        for (size_t i = 0; i < sizeof k_models / sizeof k_models[0]; i++)
            if (!strncasecmp(v, k_models[i].model, strlen(k_models[i].model))) return k_models[i].arch;
    }
    for (size_t p = 0; p < 2; p++) {
        if (__system_property_get(platform_props[p], v) <= 0) continue;
        for (size_t i = 0; i < sizeof k_platforms / sizeof k_platforms[0]; i++)
            if (!strcasecmp(v, k_platforms[i].platform)) return k_platforms[i].arch;
    }
    return NULL;
}

// The libraries of the folder, unless it lacks this phone's skel: then the phone's own, where its maker offers them.
static void *dlopen_qnn_lib_flags(const char *fsr4_dir, const char *soname, int flags) {
    const char *arch = htp_arch();
    char full[640];
    snprintf(full, sizeof full, "%s/adsp/libQnnHtpV%sSkel.so", fsr4_dir, arch ? arch : "");
    if (!arch || access(full, R_OK) == 0) {
        snprintf(full, sizeof full, "%s/lib/%s", fsr4_dir, soname);
        if (access(full, R_OK) == 0) {
            void *h = dlopen_in_sphal(full, flags);  // where libcdsprpc.so is the vendor's
            if (h) return h;
            h = dlopen(full, flags);
            if (h) return h;
            F4_LOGW("%s: %s", soname, dlerror());
        }
    }
    void *h = dlopen_in_sphal(soname, flags);
    if (h) return h;
    return dlopen(soname, flags);
}

static void *dlopen_qnn_lib(const char *fsr4_dir, const char *soname) {
    return dlopen_qnn_lib_flags(fsr4_dir, soname, RTLD_NOW | RTLD_LOCAL);
}

static void *dlopen_cdsprpc(void) {
    void *h = dlopen_in_sphal("libcdsprpc.so", RTLD_NOW | RTLD_GLOBAL);
    if (!h) h = dlopen_in_sphal("/vendor/lib64/libcdsprpc.so", RTLD_NOW | RTLD_GLOBAL);
    if (!h) h = dlopen("/vendor/lib64/libcdsprpc.so", RTLD_NOW | RTLD_GLOBAL);
    if (!h) h = dlopen("/system/vendor/lib64/libcdsprpc.so", RTLD_NOW | RTLD_GLOBAL);
    if (!h) h = dlopen("libcdsprpc.so", RTLD_NOW | RTLD_GLOBAL);
    return h;
}

static void request_unsigned_pd(qnn_rt *rt) {
    rt->lib_cdsp = dlopen_cdsprpc();
    if (!rt->lib_cdsp) return;
    pfn_remote_handle_control ctl = (pfn_remote_handle_control)dlsym(rt->lib_cdsp, "remote_handle_control");
    if (!ctl) return;
    struct { uint32_t domain; uint32_t enable; } req = {3u, 1u};
    int rc = ctl(4u, &req, (uint32_t)sizeof req);
    if (rc != 0) F4_LOGW("remote_handle_control unsigned PD returned %d (continuing)", rc);
}

static int extract_ahb_dmabuf(qnn_ahb *b, uint64_t min_bytes) {
    pfn_ahb_get_native_handle get_nh = (pfn_ahb_get_native_handle)dlsym(RTLD_DEFAULT, "AHardwareBuffer_getNativeHandle");
    if (!get_nh) {
        b->lib_nativewin = dlopen("libnativewindow.so", RTLD_NOW | RTLD_LOCAL);
        if (b->lib_nativewin) get_nh = (pfn_ahb_get_native_handle)dlsym(b->lib_nativewin, "AHardwareBuffer_getNativeHandle");
    }
    if (get_nh) {
        const fsr4_native_handle *nh = get_nh(b->ahb);
        if (nh && nh->numFds > 0 && nh->numFds <= 32) {
            for (int i = 0; i < nh->numFds; i++) {
                int f = nh->data[i];
                if (f < 0) continue;
                off_t sz = lseek(f, 0, SEEK_END);
                if (sz >= 0) lseek(f, 0, SEEK_SET);
                if (sz >= (off_t)min_bytes) {
                    int dupfd = dup(f);
                    if (dupfd >= 0) return dupfd;
                }
            }
        }
    }
    int sv[2] = {-1, -1};
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return -1;
    int s = AHardwareBuffer_sendHandleToUnixSocket(b->ahb, sv[0]);
    if (s != 0) { close(sv[0]); close(sv[1]); return -1; }
    char payload[256], cbuf[CMSG_SPACE(sizeof(int) * 16)];
    struct iovec iov = {payload, sizeof payload};
    struct msghdr msg;
    memset(&msg, 0, sizeof msg);
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof cbuf;
    ssize_t nr = recvmsg(sv[1], &msg, MSG_CMSG_CLOEXEC);
    close(sv[0]);
    close(sv[1]);
    if (nr < 0) return -1;
    int out_fd = -1;
    for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm)) {
        if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
            int n = (int)((cm->cmsg_len - CMSG_LEN(0)) / sizeof(int));
            int *fds = (int *)CMSG_DATA(cm);
            for (int i = 0; i < n; i++) {
                off_t sz = fds[i] >= 0 ? lseek(fds[i], 0, SEEK_END) : -1;
                if (fds[i] >= 0 && sz >= 0) lseek(fds[i], 0, SEEK_SET);
                if (out_fd < 0 && fds[i] >= 0 && sz >= (off_t)min_bytes) out_fd = fds[i];
                else if (fds[i] >= 0) close(fds[i]);
            }
        }
    }
    return out_fd;
}

static void qnn_ahb_free(qnn_ahb *b) {
    if (b->rpc_ptr) {
        if (b->rpc_free) b->rpc_free(b->rpc_ptr);
        b->rpc_ptr = NULL;
        b->mapped = NULL;
        b->dmabuf_fd = -1;
    } else if (b->is_heap) {
        free(b->mapped);
        b->mapped = NULL;
        b->is_heap = 0;
    } else {
        if (b->mapped) { munmap(b->mapped, b->bytes); b->mapped = NULL; }
        if (b->dmabuf_fd >= 0) { close(b->dmabuf_fd); b->dmabuf_fd = -1; }
    }
    if (b->ahb) { AHardwareBuffer_release(b->ahb); b->ahb = NULL; }
    if (b->lib_nativewin) { dlclose(b->lib_nativewin); b->lib_nativewin = NULL; }
    if (b->lib_rpc) { dlclose(b->lib_rpc); b->lib_rpc = NULL; }
    b->rpc_free = NULL;
    b->bytes = 0;
}

static int qnn_ahb_alloc(qnn_ahb *b, size_t bytes, size_t dline) {
    memset(b, 0, sizeof *b);
    b->dmabuf_fd = -1;
    b->bytes = bytes;

    // Tier 1 & 2: AHardwareBuffer BLOB (zero-copy Adreno GPU + Hexagon HTP when supported)
    AHardwareBuffer_Desc desc;
    memset(&desc, 0, sizeof desc);
    desc.width = (uint32_t)bytes;
    desc.height = 1;
    desc.layers = 1;
    desc.format = AHARDWAREBUFFER_FORMAT_BLOB;
    desc.usage = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN | (1ULL << 24);
    if (AHardwareBuffer_allocate(&desc, &b->ahb) != 0 || !b->ahb) {
        desc.usage = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN;
        if (AHardwareBuffer_allocate(&desc, &b->ahb) != 0) b->ahb = NULL;
    }
    if (b->ahb) {
        b->dmabuf_fd = extract_ahb_dmabuf(b, (uint64_t)bytes);
        if (b->dmabuf_fd >= 0) {
            void *mp = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, b->dmabuf_fd, 0);
            if (mp != MAP_FAILED) {
                b->mapped = (uint8_t *)mp;
                memset(b->mapped, 0, bytes);
                civac_range(b->mapped, bytes, dline);
                return 1;
            }
            F4_LOGW("mmap AHB dmabuf(%zu B) failed errno=%d; trying rpcmem fallback", bytes, errno);
            close(b->dmabuf_fd);
            b->dmabuf_fd = -1;
        } else {
            F4_LOGW("extract_ahb_dmabuf(%zu B) failed; trying rpcmem fallback", bytes);
        }
        AHardwareBuffer_release(b->ahb);
        b->ahb = NULL;
    }

    // Tier 3: FastRPC rpcmem ION buffer (works on all Qualcomm SoCs including non-AHB drivers)
    b->lib_rpc = dlopen_cdsprpc();
    if (b->lib_rpc) {
        pfn_rpcmem_alloc p_alloc = (pfn_rpcmem_alloc)dlsym(b->lib_rpc, "rpcmem_alloc");
        pfn_rpcmem_free  p_free  = (pfn_rpcmem_free)dlsym(b->lib_rpc, "rpcmem_free");
        pfn_rpcmem_to_fd p_tofd  = (pfn_rpcmem_to_fd)dlsym(b->lib_rpc, "rpcmem_to_fd");
        if (p_alloc && p_free && p_tofd) {
            void *p = p_alloc(25 /* RPCMEM_HEAP_ID_SYSTEM */, 1 /* RPCMEM_DEFAULT_FLAGS */, (int)bytes);
            if (p) {
                int fd = p_tofd(p);
                if (fd >= 0) {
                    b->rpc_ptr = p;
                    b->rpc_free = p_free;
                    b->dmabuf_fd = fd;
                    b->mapped = (uint8_t *)p;
                    memset(b->mapped, 0, bytes);
                    civac_range(b->mapped, bytes, dline);
                    F4_LOGI("Allocated %zu B QNN tensor buffer via FastRPC rpcmem (fd=%d)", bytes, fd);
                    return 1;
                }
                p_free(p);
            }
        }
    }

    // Tier 4: Plain heap buffer (paired with QNN_TENSORMEMTYPE_RAW fallback in graph_load_locked)
    b->mapped = (uint8_t *)calloc(1, bytes);
    if (!b->mapped) {
        set_qnn_err("qnn_alloc_oom");
        qnn_ahb_free(b);
        return 0;
    }
    b->is_heap = 1;
    F4_LOGW("Allocated %zu B QNN tensor buffer via heap fallback (QNN RAW memType)", bytes);
    return 1;
}

// A V73 has no clock of its own for the matrix unit (HMX): Qualcomm's library refuses a whole setting that asks for one.
static int has_hmx_clock(void) {
    const char *arch = htp_arch();
    return !arch || atoi(arch) >= 75;
}

static int apply_power_profile(qnn_rt *rt, const char *mode) {
    const char *eff_mode = (mode && *mode) ? mode : "balanced";
    if (!rt->has_power_id) {
        const QnnHtpDevice_Infrastructure_t *infra = NULL;
        if (!rt->Q || !rt->Q->deviceGetInfrastructure ||
            rt->Q->deviceGetInfrastructure(&infra) != QNN_SUCCESS_CODE ||
            !infra || infra->infraType != QNN_HTP_DEVICE_INFRA_TYPE_PERF)
            return -1;
        rt->perf = &infra->perfInfra;
        if (!rt->perf->createPowerConfigId || !rt->perf->setPowerConfig) return -1;
        if (rt->perf->createPowerConfigId(0, 0, &rt->power_id) != QNN_SUCCESS_CODE) return -1;
        rt->has_power_id = 1;
    } else {
        if (!rt->perf || !rt->perf->setPowerConfig) return -1;
        if (strcmp(rt->power_mode, eff_mode) == 0) return 0;
    }

    // Gaming-aware Hexagon HTP power profiles (with HMX_TIMEOUT_INTERVAL_US + runtime gear shifting):
    //  - idle      : withdraws Bus/Core/HMX votes (DISABLE) during pause menus / loading (>500 ms idle)
    //  - async_eco : POWER_SAVER, 500 us sleepLat, 0 us RPC poll, SVS2->SVS->NOM, HMX SVS + 250 us timeout
    //  - async_mid : POWER_SAVER, 200 us sleepLat, 0 us RPC poll, SVS2->NOM->NOM, HMX NOM + 500 us timeout
    //  - low       : POWER_SAVER, 200 us sleepLat, 0 us RPC poll, SVS2->SVS->NOM, HMX SVS + 250 us timeout
    //  - balanced  : PERF, 100 us sleepLat, 150 us RPC poll, SVS2->NOM->TURBO, HMX NOM/TUR + 1000 us timeout
    //  - turbo     : PERF, 100 us sleepLat, 1000 us RPC poll, SVS->TURBO->MAX, HMX TUR + 2000 us timeout
    //  - burst     : pinned awake (sleepDisable=1), 9999 us poll, MAX pinned (benchmark mode)
    uint32_t dcvs_mode      = QNN_HTP_POWERMODE_PERF;
    uint32_t sleep_disable  = 0u;
    uint32_t sleep_lat_us   = 100u;
    uint32_t rpc_poll_us    = 150u;
    uint32_t min_corner     = QNN_HTP_VCORNER_SVS2;
    uint32_t tgt_corner     = QNN_HTP_VCORNER_NOM;
    uint32_t max_corner     = QNN_HTP_VCORNER_TURBO;
    uint32_t hmx_min        = QNN_HTP_EXP_VCORNER_LOW_SVS;
    uint32_t hmx_tgt        = QNN_HTP_EXP_VCORNER_NOM;
    uint32_t hmx_max        = QNN_HTP_EXP_VCORNER_TUR;
    uint32_t hmx_perf       = QNN_HTP_CLK_PERF_HIGH;
    uint32_t hmx_timeout_us = 1000u;
    int is_idle = 0;

    if (!strcmp(eff_mode, "idle")) {
        is_idle        = 1;
        dcvs_mode      = QNN_HTP_POWERMODE_POWER_SAVER;
        sleep_disable  = 0u;
        sleep_lat_us   = 500u;
        rpc_poll_us    = 0u;
        min_corner     = QNN_HTP_VCORNER_DISABLE;
        tgt_corner     = QNN_HTP_VCORNER_DISABLE;
        max_corner     = QNN_HTP_VCORNER_DISABLE;
        hmx_min        = QNN_HTP_EXP_VCORNER_DISABLE;
        hmx_tgt        = QNN_HTP_EXP_VCORNER_DISABLE;
        hmx_max        = QNN_HTP_EXP_VCORNER_DISABLE;
        hmx_perf       = QNN_HTP_CLK_PERF_LOW;
        hmx_timeout_us = 250u;
    } else if (!strcmp(eff_mode, "async_eco")) {
        dcvs_mode      = QNN_HTP_POWERMODE_POWER_SAVER;
        sleep_disable  = 0u;
        sleep_lat_us   = 500u;
        rpc_poll_us    = 0u;
        min_corner     = QNN_HTP_VCORNER_SVS2;
        tgt_corner     = QNN_HTP_VCORNER_SVS;
        max_corner     = QNN_HTP_VCORNER_NOM;
        hmx_min        = QNN_HTP_EXP_VCORNER_LOW_SVS;
        hmx_tgt        = QNN_HTP_EXP_VCORNER_SVS;
        hmx_max        = QNN_HTP_EXP_VCORNER_SVS;
        hmx_perf       = QNN_HTP_CLK_PERF_LOW;
        hmx_timeout_us = 250u;
    } else if (!strcmp(eff_mode, "async_mid")) {
        dcvs_mode      = QNN_HTP_POWERMODE_POWER_SAVER;
        sleep_disable  = 0u;
        sleep_lat_us   = 200u;
        rpc_poll_us    = 0u;
        min_corner     = QNN_HTP_VCORNER_SVS2;
        tgt_corner     = QNN_HTP_VCORNER_NOM;
        max_corner     = QNN_HTP_VCORNER_NOM;
        hmx_min        = QNN_HTP_EXP_VCORNER_LOW_SVS;
        hmx_tgt        = QNN_HTP_EXP_VCORNER_NOM;
        hmx_max        = QNN_HTP_EXP_VCORNER_NOM;
        hmx_perf       = QNN_HTP_CLK_PERF_LOW;
        hmx_timeout_us = 500u;
    } else if (!strcmp(eff_mode, "burst")) {
        dcvs_mode      = QNN_HTP_POWERMODE_PERF;
        sleep_disable  = 1u;
        sleep_lat_us   = 100u;
        rpc_poll_us    = 9999u;
        min_corner     = QNN_HTP_VCORNER_MAX;
        tgt_corner     = QNN_HTP_VCORNER_MAX;
        max_corner     = QNN_HTP_VCORNER_MAX;
        hmx_min        = QNN_HTP_EXP_VCORNER_MAX;
        hmx_tgt        = QNN_HTP_EXP_VCORNER_MAX;
        hmx_max        = QNN_HTP_EXP_VCORNER_MAX;
        hmx_timeout_us = 0u;
    } else if (!strcmp(eff_mode, "turbo")) {
        dcvs_mode      = QNN_HTP_POWERMODE_PERF;
        sleep_disable  = 0u;
        sleep_lat_us   = 100u;
        rpc_poll_us    = 1000u;
        min_corner     = QNN_HTP_VCORNER_SVS;
        tgt_corner     = QNN_HTP_VCORNER_TURBO;
        max_corner     = QNN_HTP_VCORNER_MAX;
        hmx_min        = QNN_HTP_EXP_VCORNER_SVS;
        hmx_tgt        = QNN_HTP_EXP_VCORNER_TUR;
        hmx_max        = QNN_HTP_EXP_VCORNER_TUR;
        hmx_timeout_us = 2000u;
    } else if (!strcmp(eff_mode, "low")) {
        dcvs_mode      = QNN_HTP_POWERMODE_POWER_SAVER;
        sleep_disable  = 0u;
        sleep_lat_us   = 200u;
        rpc_poll_us    = 0u;
        min_corner     = QNN_HTP_VCORNER_SVS2;
        tgt_corner     = QNN_HTP_VCORNER_SVS;
        max_corner     = QNN_HTP_VCORNER_NOM;
        hmx_min        = QNN_HTP_EXP_VCORNER_LOW_SVS;
        hmx_tgt        = QNN_HTP_EXP_VCORNER_SVS;
        hmx_max        = QNN_HTP_EXP_VCORNER_SVS;
        hmx_perf       = QNN_HTP_CLK_PERF_LOW;
        hmx_timeout_us = 250u;
    }

    QnnHtpPerfInfrastructure_PowerConfig_t dcvs, lat, poll, hmx, hmx_to;
    memset(&dcvs, 0, sizeof dcvs);
    dcvs.option = QNN_HTP_POWER_OPT_DCVS_V3;
    dcvs.dcvsV3Config.contextId = rt->power_id;
    dcvs.dcvsV3Config.setDcvsEnable = 1; dcvs.dcvsV3Config.dcvsEnable = is_idle ? 0u : 1u;
    dcvs.dcvsV3Config.powerMode = dcvs_mode;
    dcvs.dcvsV3Config.setSleepLatency = 1; dcvs.dcvsV3Config.sleepLatency = sleep_lat_us;
    dcvs.dcvsV3Config.setSleepDisable = 1; dcvs.dcvsV3Config.sleepDisable = sleep_disable;
    dcvs.dcvsV3Config.setBusParams = 1;
    dcvs.dcvsV3Config.busVoltageCornerMin = min_corner;
    dcvs.dcvsV3Config.busVoltageCornerTarget = tgt_corner;
    dcvs.dcvsV3Config.busVoltageCornerMax = max_corner;
    dcvs.dcvsV3Config.setCoreParams = 1;
    dcvs.dcvsV3Config.coreVoltageCornerMin = min_corner;
    dcvs.dcvsV3Config.coreVoltageCornerTarget = tgt_corner;
    dcvs.dcvsV3Config.coreVoltageCornerMax = max_corner;

    memset(&lat, 0, sizeof lat);
    lat.option = QNN_HTP_POWER_OPT_RPC_CONTROL_LATENCY;
    lat.rpcControlLatencyConfig = sleep_lat_us;

    memset(&poll, 0, sizeof poll);
    poll.option = QNN_HTP_POWER_OPT_RPC_POLLING_TIME;
    poll.rpcPollingTimeConfig = rpc_poll_us;

    memset(&hmx, 0, sizeof hmx);
    hmx.option = QNN_HTP_POWER_OPT_HMX_V2;
    hmx.hmxV2Config.hmxPickDefault = 0;
    hmx.hmxV2Config.hmxVoltageCornerMin = hmx_min;
    hmx.hmxV2Config.hmxVoltageCornerTarget = hmx_tgt;
    hmx.hmxV2Config.hmxVoltageCornerMax = hmx_max;
    hmx.hmxV2Config.hmxPerfMode = hmx_perf;

    memset(&hmx_to, 0, sizeof hmx_to);
    hmx_to.option = QNN_HTP_POWER_OPT_HMX_TIMEOUT_INTERVAL_US;
    hmx_to.hmxTimeoutIntervalUsConfig = hmx_timeout_us;

    int applied_hmx_to = 0;
    const int hmx_clock = has_hmx_clock();
    Qnn_ErrorHandle_t rc = 1;
    if (hmx_clock && hmx_timeout_us > 0u) {
        const QnnHtpPerfInfrastructure_PowerConfig_t *cfgs5[] = {&dcvs, &lat, &poll, &hmx, &hmx_to, NULL};
        rc = rt->perf->setPowerConfig(rt->power_id, cfgs5);
        if (rc == QNN_SUCCESS_CODE) applied_hmx_to = 1;
    }
    if (hmx_clock && rc != QNN_SUCCESS_CODE) {
        const QnnHtpPerfInfrastructure_PowerConfig_t *cfgs4[] = {&dcvs, &lat, &poll, &hmx, NULL};
        rc = rt->perf->setPowerConfig(rt->power_id, cfgs4);
    }
    if (rc != QNN_SUCCESS_CODE) {
        const QnnHtpPerfInfrastructure_PowerConfig_t *cfgs3[] = {&dcvs, &lat, &poll, NULL};
        rc = rt->perf->setPowerConfig(rt->power_id, cfgs3);
    }
    if (rc != QNN_SUCCESS_CODE) return -1;

    if (rt->power_mode != eff_mode) {
        snprintf(rt->power_mode, sizeof rt->power_mode, "%s", eff_mode);
    }
    F4_LOGI("QNN HTP power profile='%s' sleepDisable=%u sleepLat=%uus rpcPoll=%uus hmxTo=%uus(%d) core=0x%x..0x%x..0x%x hmx=0x%x..0x%x..0x%x%s",
            eff_mode, sleep_disable, sleep_lat_us, rpc_poll_us, hmx_timeout_us, applied_hmx_to,
            min_corner, tgt_corner, max_corner, hmx_min, hmx_tgt, hmx_max, hmx_clock ? "" : " (not on this chip)");
    return 0;
}

int wl_fsr4_qnn_set_power_mode(const char *power_mode) {
    if (!power_mode || !*power_mode) return -1;
    pthread_mutex_lock(&g_rt_mu);
    if (g_held_mode[0]) {
        snprintf(g_wanted_mode, sizeof g_wanted_mode, "%s", power_mode);
        pthread_mutex_unlock(&g_rt_mu);
        return 0;
    }
    // Prevent a dormant worker thread (e.g. Full NPU after switching to Lite NPU, or vice versa)
    // from wiping shared HTP voltage corners to "idle" while another NPU graph is actively running!
    const double last_ms = (double)__atomic_load_n(&g_last_exec_us, __ATOMIC_RELAXED) * 1e-3;
    if (strcmp(power_mode, "idle") == 0 && last_ms > 0.0 && (mono_ms() - last_ms) < 450.0) {
        pthread_mutex_unlock(&g_rt_mu);
        return 0;
    }
    int rc = -1;
    if (g_rt.refs > 0 && g_rt.has_power_id && g_rt.perf) {
        rc = apply_power_profile(&g_rt, power_mode);
        if (rc == 0) snprintf(g_wanted_mode, sizeof g_wanted_mode, "%s", power_mode);
    }
    pthread_mutex_unlock(&g_rt_mu);
    return rc;
}

void wl_fsr4_qnn_hold_power_mode(const char *power_mode) {
    pthread_mutex_lock(&g_rt_mu);
    const int on = power_mode && *power_mode;
    if (on ? strcmp(g_held_mode, power_mode) != 0 : g_held_mode[0] != 0) {
        snprintf(g_held_mode, sizeof g_held_mode, "%s", on ? power_mode : "");
        if (g_rt.refs > 0 && g_rt.has_power_id && g_rt.perf) {
            (void)apply_power_profile(&g_rt, on ? power_mode : (g_wanted_mode[0] ? g_wanted_mode : "idle"));
        }
    }
    pthread_mutex_unlock(&g_rt_mu);
}

void wl_fsr4_pin_worker_non_prime(const char *worker_name) {
    long ncpus_l = sysconf(_SC_NPROCESSORS_CONF);
    int ncpus = (ncpus_l > 0 && ncpus_l <= 32) ? (int)ncpus_l : 8;
    if (ncpus < 4) return;

    long freqs[32];
    long max_freq = 0;
    int freq_count = 0;
    for (int i = 0; i < ncpus; i++) {
        freqs[i] = 0;
        char path[96];
        snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", i);
        FILE *f = fopen(path, "r");
        if (f) {
            long khz = 0;
            if (fscanf(f, "%ld", &khz) == 1 && khz > 0) {
                freqs[i] = khz;
                if (khz > max_freq) max_freq = khz;
                freq_count++;
            }
            fclose(f);
        }
    }

    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    int pinned = 0;
    uint32_t mask = 0u;
    if (freq_count >= 4 && max_freq > 0) {
        for (int i = 0; i < ncpus; i++) {
            if (freqs[i] > 0 && freqs[i] < max_freq) {
                CPU_SET(i, &cpuset);
                mask |= (1u << i);
                pinned++;
            }
        }
    }
    // Fallback if cpufreq sysfs is unreadable on non-root / strict SELinux: exclude top 2 Prime CPUs on 8-core SoCs
    if (pinned < 2 && ncpus >= 8) {
        CPU_ZERO(&cpuset);
        pinned = 0;
        mask = 0u;
        int limit = ncpus - 2;
        if (limit > 6) limit = 6;
        for (int i = 0; i < limit; i++) {
            CPU_SET(i, &cpuset);
            mask |= (1u << i);
            pinned++;
        }
    }
    if (pinned >= 2) {
        if (sched_setaffinity(0, sizeof cpuset, &cpuset) == 0) {
            F4_LOGI("Pinned %s worker to %d non-Prime CPUs (mask=0x%x, max_prime=%ldkHz)",
                    worker_name ? worker_name : "npu", pinned, mask, max_freq);
        }
    }
}

static void rt_teardown_locked(void) {
    qnn_rt *rt = &g_rt;
    if (rt->has_power_id && rt->perf) {
        // The whole "idle" profile, not a bare list of votes: a setting with power mode 0 and sleep latency 0 was
        // refused here (error 13003), while the library takes this profile.
        (void)apply_power_profile(rt, "idle");
        if (rt->perf->destroyPowerConfigId) rt->perf->destroyPowerConfigId(rt->power_id);
        rt->has_power_id = 0;
    }
    if (rt->device && rt->Q && rt->Q->deviceFree) rt->Q->deviceFree(rt->device);
    if (rt->backend && rt->Q && rt->Q->backendFree) rt->Q->backendFree(rt->backend);
    if (rt->logger && rt->Q && rt->Q->logFree) rt->Q->logFree(rt->logger);
    if (rt->lib_prep) dlclose(rt->lib_prep);
    if (rt->lib_htp) dlclose(rt->lib_htp);
    if (rt->lib_sys) dlclose(rt->lib_sys);
    if (rt->lib_stub) dlclose(rt->lib_stub);
    if (rt->lib_cdsp) dlclose(rt->lib_cdsp);
    memset(rt, 0, sizeof *rt);
    g_held_mode[0] = g_wanted_mode[0] = 0;
}

static int rt_acquire_locked(const char *fsr4_dir, const char *power_mode) {
    if (g_rt.refs > 0) {
        g_rt.refs++;
        return 1;
    }
    memset(&g_rt, 0, sizeof g_rt);
    g_rt.dline = query_dcache_line();
    snprintf(g_rt.power_mode, sizeof g_rt.power_mode, "%s", (power_mode && *power_mode) ? power_mode : "balanced");

    ensure_adsp_path(fsr4_dir);
    F4_LOGI("Hexagon V%s, files in %s", htp_arch() ? htp_arch() : "? (unknown chip)", fsr4_dir);
    request_unsigned_pd(&g_rt);

    // libQnnHtp.so opens the stub and the compiler by their bare names, and no search path leads to the folder: a library
    // that is loaded already is found by its name.
    if (htp_arch()) {
        char stub[48];
        snprintf(stub, sizeof stub, "libQnnHtpV%sStub.so", htp_arch());
        g_rt.lib_stub = dlopen_qnn_lib_flags(fsr4_dir, stub, RTLD_NOW | RTLD_GLOBAL);
        if (!g_rt.lib_stub) F4_LOGW("%s does not load: %s", stub, dlerror());
    }
    g_rt.lib_sys = dlopen_qnn_lib(fsr4_dir, "libQnnSystem.so");
    if (!g_rt.lib_sys) {
        set_qnn_err("qnn_dlopen_sys");
        F4_LOGE("dlopen libQnnSystem.so failed (dir=%s): %s", fsr4_dir, dlerror());
        rt_teardown_locked();
        return 0;
    }
    g_rt.lib_htp = dlopen_qnn_lib(fsr4_dir, "libQnnHtp.so");
    if (!g_rt.lib_htp) {
        set_qnn_err("qnn_dlopen_htp");
        F4_LOGE("dlopen libQnnHtp.so failed (dir=%s): %s", fsr4_dir, dlerror());
        rt_teardown_locked();
        return 0;
    }

    pfn_qnn_sys_get_providers sys_gp = (pfn_qnn_sys_get_providers)dlsym(g_rt.lib_sys, "QnnSystemInterface_getProviders");
    pfn_qnn_get_providers qnn_gp = (pfn_qnn_get_providers)dlsym(g_rt.lib_htp, "QnnInterface_getProviders");
    const QnnSystemInterface_t **slist = NULL;
    const QnnInterface_t **qlist = NULL;
    uint32_t nsys = 0, nqnn = 0;
    if (!sys_gp || !qnn_gp || sys_gp(&slist, &nsys) != QNN_SUCCESS_CODE || qnn_gp(&qlist, &nqnn) != QNN_SUCCESS_CODE) {
        set_qnn_err("qnn_providers");
        F4_LOGE("QNN provider discovery failed");
        rt_teardown_locked();
        return 0;
    }

    for (uint32_t i = 0; i < nsys; i++) {
        if (slist[i] && slist[i]->systemApiVersion.major == 1) { g_rt.S = &slist[i]->v1_11; break; }
    }
    for (uint32_t i = 0; i < nqnn; i++) {
        if (qlist[i] && qlist[i]->apiVersion.coreApiVersion.major == 2) { g_rt.Q = &qlist[i]->v2_36; break; }
    }
    if (!g_rt.S || !g_rt.Q || !g_rt.S->systemContextCreate || !g_rt.S->systemContextGetBinaryInfo || !g_rt.S->systemContextFree ||
        !g_rt.Q->backendCreate || !g_rt.Q->deviceCreate || !g_rt.Q->contextCreateFromBinary ||
        !g_rt.Q->graphRetrieve || !g_rt.Q->graphExecute || !g_rt.Q->memRegister) {
        set_qnn_err("qnn_iface_fns");
        F4_LOGE("missing required QNN interface functions");
        rt_teardown_locked();
        return 0;
    }

    if (g_rt.Q->logCreate) {
        uint32_t qll = qnn_log_verbose() ? QNN_LOG_LEVEL_INFO : QNN_LOG_LEVEL_WARN;
        g_rt.Q->logCreate(qnn_log_cb, qll, &g_rt.logger);
    }
    Qnn_ErrorHandle_t be = g_rt.Q->backendCreate(g_rt.logger, NULL, &g_rt.backend);
    if (be != QNN_SUCCESS_CODE || !g_rt.backend) {
        set_qnn_err("qnn_backend_0x%llx", (unsigned long long)be);
        F4_LOGE("backendCreate failed rc=0x%llx", (unsigned long long)be);
        rt_teardown_locked();
        return 0;
    }

    QnnHtpDevice_CustomConfig_t pd_cfg;
    memset(&pd_cfg, 0, sizeof pd_cfg);
    pd_cfg.option = QNN_HTP_DEVICE_CONFIG_OPTION_SIGNEDPD;
    pd_cfg.useSignedProcessDomain.deviceId = 0;
    pd_cfg.useSignedProcessDomain.useSignedProcessDomain = false;
    QnnDevice_Config_t dev_cfg;
    memset(&dev_cfg, 0, sizeof dev_cfg);
    dev_cfg.option = QNN_DEVICE_CONFIG_OPTION_CUSTOM;
    dev_cfg.customConfig = &pd_cfg;
    const QnnDevice_Config_t *dev_cfgs[] = {&dev_cfg, NULL};
    Qnn_ErrorHandle_t de = g_rt.Q->deviceCreate(g_rt.logger, dev_cfgs, &g_rt.device);
    if (de != QNN_SUCCESS_CODE || !g_rt.device) {
        F4_LOGW("deviceCreate(unsignedPD) rc=0x%llx; retrying with default device config", (unsigned long long)de);
        g_rt.device = NULL;
        de = g_rt.Q->deviceCreate(g_rt.logger, NULL, &g_rt.device);
    }
    if (de != QNN_SUCCESS_CODE || !g_rt.device) {
        set_qnn_err("qnn_dev_0x%llx", (unsigned long long)de);
        F4_LOGE("deviceCreate failed rc=0x%llx", (unsigned long long)de);
        rt_teardown_locked();
        return 0;
    }

    if (apply_power_profile(&g_rt, g_rt.power_mode) == 0)
        F4_LOGI("HTP runtime initialized (power=%s)", g_rt.power_mode);
    else
        F4_LOGI("HTP runtime initialized without perf vote");

    g_rt.refs = 1;
    return 1;
}

static void rt_release_locked(void) {
    if (g_rt.refs <= 0) return;
    if (--g_rt.refs == 0) rt_teardown_locked();
}

static uint8_t *read_bin_file(const char *path, size_t *out_sz) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long len = ftell(f);
    if (len <= 0 || len > 128L * 1024L * 1024L || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
    uint8_t *buf = (uint8_t *)malloc((size_t)len);
    if (!buf) { fclose(f); return NULL; }
    size_t got = fread(buf, 1, (size_t)len, f);
    fclose(f);
    if (got != (size_t)len) { free(buf); return NULL; }
    *out_sz = (size_t)len;
    return buf;
}

static void tensor_fields(const Qnn_Tensor_t *t, uint32_t *rank, uint32_t **dims, uint32_t *dtype, const char **name, uint8_t **dyn, Qnn_QuantizeParams_t **qp) {
    if (t->version == QNN_TENSOR_VERSION_2) {
        if (rank) *rank = t->v2.rank;
        if (dims) *dims = t->v2.dimensions;
        if (dtype) *dtype = t->v2.dataType;
        if (name) *name = t->v2.name;
        if (dyn) *dyn = t->v2.isDynamicDimensions;
        if (qp) *qp = (Qnn_QuantizeParams_t *)&t->v2.quantizeParams;
    } else {
        if (rank) *rank = t->v1.rank;
        if (dims) *dims = t->v1.dimensions;
        if (dtype) *dtype = t->v1.dataType;
        if (name) *name = t->v1.name;
        if (dyn) *dyn = NULL;
        if (qp) *qp = (Qnn_QuantizeParams_t *)&t->v1.quantizeParams;
    }
}

static int clone_tensor(const Qnn_Tensor_t *src, Qnn_Tensor_t *dst, char **name_out, uint32_t **dims_out, uint8_t **dyn_out, void **qextra_out) {
    *dst = *src;
    uint32_t rank = 0, dtype = 0;
    uint32_t *sdims = NULL;
    uint8_t *sdyn = NULL;
    const char *sname = NULL;
    Qnn_QuantizeParams_t *sqp = NULL;
    tensor_fields(src, &rank, &sdims, &dtype, &sname, &sdyn, &sqp);
    (void)dtype;
    if (rank > 8) return 0;

    char *nc = sname ? strdup(sname) : strdup("");
    uint32_t *dc = (rank && sdims) ? (uint32_t *)malloc(rank * sizeof(uint32_t)) : NULL;
    uint8_t *dyc = (rank && sdyn) ? (uint8_t *)malloc(rank) : NULL;
    if (!nc || (rank && sdims && !dc) || (rank && sdyn && !dyc)) {
        free(nc); free(dc); free(dyc);
        return 0;
    }
    if (dc) memcpy(dc, sdims, rank * sizeof(uint32_t));
    if (dyc) memcpy(dyc, sdyn, rank);

    void *qx = NULL;
    Qnn_QuantizeParams_t qp = *sqp;
    if (qp.encodingDefinition == QNN_DEFINITION_DEFINED && qp.quantizationEncoding == QNN_QUANT_ENC_AXIS_SCALE_OFFSET &&
        qp.axisScaleOffsetEncoding.numScaleOffsets && qp.axisScaleOffsetEncoding.scaleOffset) {
        size_t bytes = qp.axisScaleOffsetEncoding.numScaleOffsets * sizeof(Qnn_ScaleOffset_t);
        qx = malloc(bytes);
        if (!qx) { free(nc); free(dc); free(dyc); return 0; }
        memcpy(qx, qp.axisScaleOffsetEncoding.scaleOffset, bytes);
        qp.axisScaleOffsetEncoding.scaleOffset = (Qnn_ScaleOffset_t *)qx;
    }

    if (dst->version == QNN_TENSOR_VERSION_2) {
        dst->v2.name = nc;
        dst->v2.dimensions = dc;
        dst->v2.isDynamicDimensions = dyc;
        dst->v2.quantizeParams = qp;
    } else {
        dst->v1.name = nc;
        dst->v1.dimensions = dc;
        dst->v1.quantizeParams = qp;
    }
    *name_out = nc;
    *dims_out = dc;
    *dyn_out = dyc;
    *qextra_out = qx;
    return 1;
}

static void graph_unload_locked(qnn_graph *g) {
    for (int s = 0; s < 2; s++) {
        if (g->in_mh[s]) { if (g_rt.Q && g_rt.Q->memDeRegister) g_rt.Q->memDeRegister(&g->in_mh[s], 1); g->in_mh[s] = NULL; }
        if (g->out_mh[s]) { if (g_rt.Q && g_rt.Q->memDeRegister) g_rt.Q->memDeRegister(&g->out_mh[s], 1); g->out_mh[s] = NULL; }
    }
    if (g->ctx) { if (g_rt.Q && g_rt.Q->contextFree) g_rt.Q->contextFree(g->ctx, NULL); g->ctx = NULL; }
    for (int k = 0; k < 4; k++) {
        free(g->names[k]); g->names[k] = NULL;
        free(g->dims[k]); g->dims[k] = NULL;
        free(g->dyns[k]); g->dyns[k] = NULL;
        free(g->qextra[k]); g->qextra[k] = NULL;
    }
    g->graph = NULL;
    g->nslots = 0;
    g->ready = 0;
}

static int graph_load_locked(qnn_graph *g, const char *dir, const char *file, const qnn_ahb *buf,
                             int nslots, const uint64_t *in_offs, const uint64_t *out_offs) {
    if (g->ready) return 1;
    if (nslots < 1 || nslots > 2) return 0;

    char path[600];
    snprintf(path, sizeof path, "%s/%s", dir, file);
    size_t bin_sz = 0;
    uint8_t *bin = read_bin_file(path, &bin_sz);
    if (!bin) {
        F4_LOGI("no compiled graph yet: %s", path);
        return 0;
    }

    QnnSystemContext_Handle_t sys_ctx = NULL;
    if (g_rt.S->systemContextCreate(&sys_ctx) != QNN_SUCCESS_CODE || !sys_ctx) {
        set_qnn_err("qnn_sysctx");
        free(bin);
        return 0;
    }

    const QnnSystemContext_BinaryInfo_t *bi = NULL;
    Qnn_ContextBinarySize_t bi_sz = 0;
    Qnn_ErrorHandle_t bie = g_rt.S->systemContextGetBinaryInfo(sys_ctx, bin, (uint64_t)bin_sz, &bi, &bi_sz);
    if (bie != QNN_SUCCESS_CODE || !bi) {
        set_qnn_err("qnn_bininfo_0x%llx", (unsigned long long)bie);
        g_rt.S->systemContextFree(sys_ctx);
        free(bin);
        return 0;
    }

    uint32_t ngraphs = 0;
    QnnSystemContext_GraphInfo_t *graphs = NULL;
    if (bi->version == 1) { ngraphs = bi->contextBinaryInfoV1.numGraphs; graphs = bi->contextBinaryInfoV1.graphs; }
    else if (bi->version == 2) { ngraphs = bi->contextBinaryInfoV2.numGraphs; graphs = bi->contextBinaryInfoV2.graphs; }
    else if (bi->version == 3) { ngraphs = bi->contextBinaryInfoV3.numGraphs; graphs = bi->contextBinaryInfoV3.graphs; }
    if (!ngraphs || !graphs) {
        set_qnn_err("qnn_nographs");
        g_rt.S->systemContextFree(sys_ctx);
        free(bin);
        return 0;
    }

    const char *gname = NULL;
    uint32_t nin = 0, nout = 0;
    Qnn_Tensor_t *gin = NULL, *gout = NULL;
    if (graphs[0].version == 1) {
        gname = graphs[0].graphInfoV1.graphName;
        nin = graphs[0].graphInfoV1.numGraphInputs; gin = graphs[0].graphInfoV1.graphInputs;
        nout = graphs[0].graphInfoV1.numGraphOutputs; gout = graphs[0].graphInfoV1.graphOutputs;
    } else if (graphs[0].version == 2) {
        gname = graphs[0].graphInfoV2.graphName;
        nin = graphs[0].graphInfoV2.numGraphInputs; gin = graphs[0].graphInfoV2.graphInputs;
        nout = graphs[0].graphInfoV2.numGraphOutputs; gout = graphs[0].graphInfoV2.graphOutputs;
    } else if (graphs[0].version == 3) {
        gname = graphs[0].graphInfoV3.graphName;
        nin = graphs[0].graphInfoV3.numGraphInputs; gin = graphs[0].graphInfoV3.graphInputs;
        nout = graphs[0].graphInfoV3.numGraphOutputs; gout = graphs[0].graphInfoV3.graphOutputs;
    }
    if (!gname || nin < 1 || nout < 1 || !gin || !gout) {
        set_qnn_err("qnn_ginfo");
        g_rt.S->systemContextFree(sys_ctx);
        free(bin);
        return 0;
    }

    char gname_copy[256];
    snprintf(gname_copy, sizeof gname_copy, "%s", gname);

    for (int s = 0; s < nslots; s++) {
        if (!clone_tensor(&gin[0], &g->in_t[s], &g->names[s], &g->dims[s], &g->dyns[s], &g->qextra[s]) ||
            !clone_tensor(&gout[0], &g->out_t[s], &g->names[2 + s], &g->dims[2 + s], &g->dyns[2 + s], &g->qextra[2 + s])) {
            set_qnn_err("qnn_clone");
            g_rt.S->systemContextFree(sys_ctx);
            free(bin);
            graph_unload_locked(g);
            return 0;
        }
    }
    g_rt.S->systemContextFree(sys_ctx);

    Qnn_ErrorHandle_t ce = 1;
    if (g->urgent) {
        QnnContext_Config_t prio;
        memset(&prio, 0, sizeof prio);
        prio.option = QNN_CONTEXT_CONFIG_OPTION_PRIORITY;
        prio.priority = QNN_PRIORITY_HIGH;
        const QnnContext_Config_t *cfgs[] = {&prio, NULL};
        ce = g_rt.Q->contextCreateFromBinary(g_rt.backend, g_rt.device, (const void **)cfgs, bin, (uint64_t)bin_sz, &g->ctx, NULL);
        if (ce != QNN_SUCCESS_CODE || !g->ctx) {
            F4_LOGW("%s: the NPU gives no priority (rc=0x%llx): it waits its turn", file, (unsigned long long)ce);
            g->ctx = NULL;
            ce = 1;
        }
    }
    if (ce != QNN_SUCCESS_CODE)
        ce = g_rt.Q->contextCreateFromBinary(g_rt.backend, g_rt.device, NULL, bin, (uint64_t)bin_sz, &g->ctx, NULL);
    free(bin);
    if (ce != QNN_SUCCESS_CODE || !g->ctx) {
        set_qnn_err("qnn_loadctx_0x%llx", (unsigned long long)ce);
        F4_LOGE("contextCreateFromBinary(%s) failed rc=0x%llx", file, (unsigned long long)ce);
        graph_unload_locked(g);
        return 0;
    }
    Qnn_ErrorHandle_t re = g_rt.Q->graphRetrieve(g->ctx, gname_copy, &g->graph);
    if (re != QNN_SUCCESS_CODE || !g->graph) {
        set_qnn_err("qnn_retrieve_0x%llx", (unsigned long long)re);
        F4_LOGE("graphRetrieve(%s) failed rc=0x%llx", gname_copy, (unsigned long long)re);
        graph_unload_locked(g);
        return 0;
    }

    int use_raw_fallback = (buf->dmabuf_fd < 0);
    for (int s = 0; s < nslots; s++) {
        Qnn_Tensor_t *ts[2] = {&g->in_t[s], &g->out_t[s]};
        Qnn_MemHandle_t *mhs[2] = {&g->in_mh[s], &g->out_mh[s]};
        uint64_t offs[2] = {in_offs[s], out_offs[s]};

        for (int io = 0; io < 2; io++) {
            uint32_t rank = 0, dtype = 0;
            uint32_t *dims = NULL;
            tensor_fields(ts[io], &rank, &dims, &dtype, NULL, NULL, NULL);

            int reg_ok = 0;
            if (!use_raw_fallback) {
                QnnMemHtp_Descriptor_t hd;
                memset(&hd, 0, sizeof hd);
                hd.type = QNN_HTP_MEM_SHARED_BUFFER;
                hd.size = (uint64_t)buf->bytes;
                hd.sharedBufferConfig.fd = buf->dmabuf_fd;
                hd.sharedBufferConfig.offset = offs[io];

                Qnn_MemDescriptor_t md;
                memset(&md, 0, sizeof md);
                md.memShape.numDim = rank;
                md.memShape.dimSize = dims;
                md.dataType = dtype;
                md.memType = QNN_MEM_TYPE_CUSTOM;
                md.customInfo = &hd;

                Qnn_ErrorHandle_t mr = g_rt.Q->memRegister(g->ctx, &md, 1, mhs[io]);
                if (mr == QNN_SUCCESS_CODE && *mhs[io]) {
                    reg_ok = 1;
                    if (ts[io]->version == QNN_TENSOR_VERSION_2) {
                        ts[io]->v2.memType = QNN_TENSORMEMTYPE_MEMHANDLE;
                        ts[io]->v2.memHandle = *mhs[io];
                    } else {
                        ts[io]->v1.memType = QNN_TENSORMEMTYPE_MEMHANDLE;
                        ts[io]->v1.memHandle = *mhs[io];
                    }
                } else {
                    F4_LOGW("memRegister(%s slot=%d io=%d) rc=0x%llx; falling back to QNN RAW clientBuf",
                            file, s, io, (unsigned long long)mr);
                    use_raw_fallback = 1;
                }
            }
            if (!reg_ok) {
                size_t elem_sz = 1u;
                if (dtype == QNN_DATATYPE_FLOAT_16 || dtype == 0x0316 || dtype == 0x0416) elem_sz = 2u;
                else if (dtype == QNN_DATATYPE_FLOAT_32 || dtype == QNN_DATATYPE_INT_32 ||
                         dtype == QNN_DATATYPE_UINT_32 || dtype == QNN_DATATYPE_SFIXED_POINT_32) elem_sz = 4u;
                size_t nbytes = elem_sz;
                for (uint32_t d = 0; d < rank && dims; d++) nbytes *= dims[d];
                if (ts[io]->version == QNN_TENSOR_VERSION_2) {
                    ts[io]->v2.memType = QNN_TENSORMEMTYPE_RAW;
                    ts[io]->v2.clientBuf.data = buf->mapped + offs[io];
                    ts[io]->v2.clientBuf.dataSize = (uint32_t)nbytes;
                } else {
                    ts[io]->v1.memType = QNN_TENSORMEMTYPE_RAW;
                    ts[io]->v1.clientBuf.data = buf->mapped + offs[io];
                    ts[io]->v1.clientBuf.dataSize = (uint32_t)nbytes;
                }
            }
        }
    }

    g->nslots = nslots;
    g->ready = 1;
    F4_LOGI("loaded HTP graph %s (%s)", file, gname_copy);
    return 1;
}

void *wl_fsr4_qnn_ahb(const wl_fsr4_qnn *q) { return q ? q->buf.ahb : NULL; }
void *wl_fsr4_qnn_mapped(const wl_fsr4_qnn *q) { return q ? q->buf.mapped : NULL; }

static Qnn_Tensor_t make_param_tensor(const char *name, uint32_t dtype,
                                      uint32_t rank, uint32_t *dims,
                                      void *data, uint32_t data_size) {
    Qnn_Tensor_t t;
    memset(&t, 0, sizeof t);
    t.version = QNN_TENSOR_VERSION_1;
    t.v1.name = name;
    t.v1.type = QNN_TENSOR_TYPE_STATIC;
    t.v1.dataFormat = QNN_TENSOR_DATA_FORMAT_FLAT_BUFFER;
    t.v1.dataType = dtype;
    t.v1.quantizeParams.encodingDefinition = QNN_DEFINITION_UNDEFINED;
    t.v1.quantizeParams.quantizationEncoding = QNN_QUANT_ENC_UNDEFINED;
    t.v1.rank = rank;
    t.v1.dimensions = dims;
    t.v1.memType = QNN_TENSORMEMTYPE_RAW;
    t.v1.clientBuf.data = data;
    t.v1.clientBuf.dataSize = data_size;
    return t;
}

static int compile_wpack_attempt_locked(const char *fsr4_dir, const uint8_t *wpk, size_t wpk_sz,
                                        const char *cache_rel, const char *graph_name, int use_custom_cfg) {
    if (!graph_name || !*graph_name) graph_name = "fsr4_v07_i8";
    if (!g_rt.Q || !g_rt.Q->contextCreate || !g_rt.Q->graphCreate ||
        !g_rt.Q->graphAddNode || !g_rt.Q->graphFinalize ||
        !g_rt.Q->tensorCreateGraphTensor || !g_rt.Q->contextGetBinarySize ||
        !g_rt.Q->contextGetBinary) {
        set_qnn_err("qnn_no_compile_fns");
        F4_LOGE("QNN interface missing graph-compile functions");
        return 0;
    }

    // Ensure libQnnHtpPrepare.so is globally loaded for on-device HTP graph compilation
    if (!g_rt.lib_prep) {
        g_rt.lib_prep = dlopen_qnn_lib_flags(fsr4_dir, "libQnnHtpPrepare.so", RTLD_NOW | RTLD_GLOBAL);
        if (!g_rt.lib_prep) {
            F4_LOGW("libQnnHtpPrepare.so preload failed (%s); relying on HTP internal loader", dlerror());
        }
    }

    WlWpkHeader hdr;
    memcpy(&hdr, wpk, sizeof hdr);
    size_t tensors_off = sizeof(WlWpkHeader) + WL_FSR4_PASS0_WB_BYTES;
    size_t ops_off = tensors_off + (size_t)hdr.num_tensors * sizeof(WlWpkTensor);
    size_t payload_off = ops_off + (size_t)hdr.num_ops * sizeof(WlWpkOp);
    if (payload_off + hdr.payload_bytes > wpk_sz) {
        set_qnn_err("qnn_wpk_trunc");
        F4_LOGE("%s wpack truncated (%zu < %zu)", graph_name, wpk_sz, payload_off + hdr.payload_bytes);
        return 0;
    }

    const WlWpkTensor *wt = (const WlWpkTensor *)(wpk + tensors_off);
    const WlWpkOp *wo = (const WlWpkOp *)(wpk + ops_off);
    uint8_t *payload = (uint8_t *)(wpk + payload_off);

    Qnn_ContextHandle_t ctx = NULL;
    Qnn_ErrorHandle_t rc = g_rt.Q->contextCreate(g_rt.backend, g_rt.device, NULL, &ctx);
    if (rc != QNN_SUCCESS_CODE || !ctx) {
        set_qnn_err("qnn_ctx_0x%llx", (unsigned long long)rc);
        F4_LOGE("QnnContext_create failed rc=0x%llx", (unsigned long long)rc);
        return 0;
    }

    QnnHtpGraph_CustomConfig_t htp_opt, htp_vtcm;
    memset(&htp_opt, 0, sizeof htp_opt);
    htp_opt.option = QNN_HTP_GRAPH_CONFIG_OPTION_OPTIMIZATION;
    htp_opt.optimizationOption.type = QNN_HTP_GRAPH_OPT_FINALIZE_FLAG;
    htp_opt.optimizationOption.floatValue = 3.0f;

    memset(&htp_vtcm, 0, sizeof htp_vtcm);
    htp_vtcm.option = QNN_HTP_GRAPH_CONFIG_OPTION_VTCM_SIZE;
    htp_vtcm.vtcmSizeInMB = 8u;

    QnnGraph_Config_t gc0 = { QNN_GRAPH_CONFIG_OPTION_CUSTOM, { .customConfig = &htp_opt } };
    QnnGraph_Config_t gc1 = { QNN_GRAPH_CONFIG_OPTION_CUSTOM, { .customConfig = &htp_vtcm } };
    const QnnGraph_Config_t *gcfg[3] = { &gc0, &gc1, NULL };

    Qnn_GraphHandle_t graph = NULL;
    if (use_custom_cfg) {
        rc = g_rt.Q->graphCreate(ctx, graph_name, gcfg, &graph);
        if (rc != QNN_SUCCESS_CODE || !graph) {
            F4_LOGW("QnnGraph_create(%s O=3,vtcm=8) rc=0x%llx; retrying with default graph config", graph_name, (unsigned long long)rc);
            rc = g_rt.Q->graphCreate(ctx, graph_name, NULL, &graph);
        }
    } else {
        rc = g_rt.Q->graphCreate(ctx, graph_name, NULL, &graph);
    }
    if (rc != QNN_SUCCESS_CODE || !graph) {
        set_qnn_err("qnn_gcreate_0x%llx", (unsigned long long)rc);
        F4_LOGE("QnnGraph_create failed rc=0x%llx", (unsigned long long)rc);
        g_rt.Q->contextFree(ctx, NULL);
        return 0;
    }

    Qnn_Tensor_t *qt = (Qnn_Tensor_t *)calloc(hdr.num_tensors, sizeof(Qnn_Tensor_t));
    uint32_t (*qdims)[4] = (uint32_t (*)[4])calloc(hdr.num_tensors, sizeof(uint32_t[4]));
    char (*qnames)[32] = (char (*)[32])calloc(hdr.num_tensors, sizeof(char[32]));
    if (!qt || !qdims || !qnames) {
        set_qnn_err("qnn_oom");
        free(qt); free(qdims); free(qnames);
        g_rt.Q->contextFree(ctx, NULL);
        return 0;
    }

    int ok = 1;
    for (uint32_t i = 0; i < hdr.num_tensors; i++) {
        WlWpkTensor td;
        memcpy(&td, &wt[i], sizeof td);
        snprintf(qnames[i], 32,
                 (td.kind == WPK_TK_APP_WRITE)    ? "input_u8"  :
                 (td.kind == WPK_TK_APP_READ)     ? "output_u8" :
                 (td.kind == WPK_TK_APP_WRITE_S8) ? "input_s8"  :
                 (td.kind == WPK_TK_APP_READ_S8)  ? "output_s8" : "t_%u", i);
        for (int k = 0; k < 4; k++) qdims[i][k] = td.dims[k];

        Qnn_Tensor_t *t = &qt[i];
        t->version = QNN_TENSOR_VERSION_1;
        t->v1.name = qnames[i];
        t->v1.dataFormat = QNN_TENSOR_DATA_FORMAT_FLAT_BUFFER;
        t->v1.quantizeParams.encodingDefinition = QNN_DEFINITION_DEFINED;
        t->v1.quantizeParams.quantizationEncoding = QNN_QUANT_ENC_SCALE_OFFSET;
        t->v1.quantizeParams.scaleOffsetEncoding.scale = td.scale;
        t->v1.quantizeParams.scaleOffsetEncoding.offset = td.offset;
        t->v1.rank = td.rank;
        t->v1.dimensions = qdims[i];
        t->v1.memType = QNN_TENSORMEMTYPE_RAW;

        if (td.kind == WPK_TK_APP_WRITE) {
            t->v1.type = QNN_TENSOR_TYPE_APP_WRITE;
            t->v1.dataType = QNN_DATATYPE_UFIXED_POINT_8;
        } else if (td.kind == WPK_TK_APP_READ) {
            t->v1.type = QNN_TENSOR_TYPE_APP_READ;
            t->v1.dataType = QNN_DATATYPE_UFIXED_POINT_8;
        } else if (td.kind == WPK_TK_NATIVE) {
            t->v1.type = QNN_TENSOR_TYPE_NATIVE;
            t->v1.dataType = QNN_DATATYPE_UFIXED_POINT_8;
        } else if (td.kind == WPK_TK_APP_WRITE_S8) {
            t->v1.type = QNN_TENSOR_TYPE_APP_WRITE;
            t->v1.dataType = QNN_DATATYPE_SFIXED_POINT_8;
        } else if (td.kind == WPK_TK_APP_READ_S8) {
            t->v1.type = QNN_TENSOR_TYPE_APP_READ;
            t->v1.dataType = QNN_DATATYPE_SFIXED_POINT_8;
        } else if (td.kind == WPK_TK_NATIVE_S8) {
            t->v1.type = QNN_TENSOR_TYPE_NATIVE;
            t->v1.dataType = QNN_DATATYPE_SFIXED_POINT_8;
        } else if (td.kind == WPK_TK_STATIC_U8) {
            t->v1.type = QNN_TENSOR_TYPE_STATIC;
            t->v1.dataType = QNN_DATATYPE_UFIXED_POINT_8;
            t->v1.clientBuf.data = payload + td.data_offset;
            t->v1.clientBuf.dataSize = td.data_size;
        } else if (td.kind == WPK_TK_STATIC_S8) {
            t->v1.type = QNN_TENSOR_TYPE_STATIC;
            t->v1.dataType = QNN_DATATYPE_SFIXED_POINT_8;
            t->v1.clientBuf.data = payload + td.data_offset;
            t->v1.clientBuf.dataSize = td.data_size;
        } else {
            t->v1.type = QNN_TENSOR_TYPE_STATIC;
            t->v1.dataType = QNN_DATATYPE_SFIXED_POINT_32;
            t->v1.clientBuf.data = payload + td.data_offset;
            t->v1.clientBuf.dataSize = td.data_size;
        }

        rc = g_rt.Q->tensorCreateGraphTensor(graph, t);
        if (rc != QNN_SUCCESS_CODE) {
            set_qnn_err("qnn_t%u_0x%llx", i, (unsigned long long)rc);
            F4_LOGE("tensorCreateGraphTensor(%u kind=%u) failed rc=0x%llx", i, td.kind, (unsigned long long)rc);
            ok = 0;
            break;
        }
    }

    for (uint32_t i = 0; ok && i < hdr.num_ops; i++) {
        WlWpkOp od;
        memcpy(&od, &wo[i], sizeof od);
        char op_name[32], p_name0[40], p_name1[40];
        snprintf(op_name, sizeof op_name, "op_%u", i);

        Qnn_Tensor_t ins[3];
        for (uint32_t k = 0; k < od.num_ins && k < 3; k++) ins[k] = qt[od.in_ids[k]];
        Qnn_Tensor_t out_t = qt[od.out_id];

        Qnn_Param_t params[4];
        memset(params, 0, sizeof params);
        uint32_t nparams = 0;

        uint32_t stride_d[2] = { od.p0, od.p0 }, stride_dim[1] = { 2 };
        uint32_t pad_d[4] = { od.p1, od.p1, od.p1, od.p1 }, pad_dim[2] = { 2, 2 };
        uint32_t pad4_d[8] = { 0u, 0u, od.p0, od.p1, od.p2, od.p3, 0u, 0u }, pad4_dim[2] = { 4, 2 };
        uint32_t d2s_d[2] = { od.p0, od.p0 }, d2s_dim[1] = { 2 };
        int32_t  slice_d[12]; uint32_t slice_dim[2] = { 4, 3 };

        const char *type_name = NULL;
        if (od.op_type == WPK_OP_CONV2D) {
            type_name = "Conv2d";
            snprintf(p_name0, sizeof p_name0, "op_%u_stride", i);
            snprintf(p_name1, sizeof p_name1, "op_%u_pad", i);
            params[nparams].paramType = QNN_PARAMTYPE_TENSOR;
            params[nparams].name = "stride";
            params[nparams].tensorParam = make_param_tensor(p_name0, QNN_DATATYPE_UINT_32, 1, stride_dim, stride_d, sizeof stride_d);
            nparams++;
            params[nparams].paramType = QNN_PARAMTYPE_TENSOR;
            params[nparams].name = "pad_amount";
            params[nparams].tensorParam = make_param_tensor(p_name1, QNN_DATATYPE_UINT_32, 2, pad_dim, pad_d, sizeof pad_d);
            nparams++;
            params[nparams].paramType = QNN_PARAMTYPE_SCALAR;
            params[nparams].name = "group";
            params[nparams].scalarParam.dataType = QNN_DATATYPE_UINT_32;
            params[nparams].scalarParam.uint32Value = od.p2 ? od.p2 : 1u;
            nparams++;
        } else if (od.op_type == WPK_OP_RELU) {
            type_name = "Relu";
        } else if (od.op_type == WPK_OP_ADD) {
            type_name = "ElementWiseAdd";
        } else if (od.op_type == WPK_OP_CONCAT) {
            type_name = "Concat";
            params[nparams].paramType = QNN_PARAMTYPE_SCALAR;
            params[nparams].name = "axis";
            params[nparams].scalarParam.dataType = QNN_DATATYPE_UINT_32;
            params[nparams].scalarParam.uint32Value = od.p0;
            nparams++;
        } else if (od.op_type == WPK_OP_SLICE_CH) {
            type_name = "StridedSlice";
            uint32_t *idims = qdims[od.in_ids[0]];
            slice_d[0] = 0; slice_d[1] = (int32_t)idims[0]; slice_d[2] = 1;
            slice_d[3] = 0; slice_d[4] = (int32_t)idims[1]; slice_d[5] = 1;
            slice_d[6] = 0; slice_d[7] = (int32_t)idims[2]; slice_d[8] = 1;
            slice_d[9] = (int32_t)od.p0; slice_d[10] = (int32_t)od.p1; slice_d[11] = 1;
            snprintf(p_name0, sizeof p_name0, "op_%u_ranges", i);
            params[nparams].paramType = QNN_PARAMTYPE_TENSOR;
            params[nparams].name = "ranges";
            params[nparams].tensorParam = make_param_tensor(p_name0, QNN_DATATYPE_INT_32, 2, slice_dim, slice_d, sizeof slice_d);
            nparams++;
        } else if (od.op_type == WPK_OP_DEPTH_TO_SPACE) {
            type_name = "DepthToSpace";
            snprintf(p_name0, sizeof p_name0, "op_%u_bs", i);
            params[nparams].paramType = QNN_PARAMTYPE_TENSOR;
            params[nparams].name = "block_size";
            params[nparams].tensorParam = make_param_tensor(p_name0, QNN_DATATYPE_UINT_32, 1, d2s_dim, d2s_d, sizeof d2s_d);
            nparams++;
            params[nparams].paramType = QNN_PARAMTYPE_SCALAR;
            params[nparams].name = "mode";
            params[nparams].scalarParam.dataType = QNN_DATATYPE_UINT_32;
            params[nparams].scalarParam.uint32Value = od.p1; /* 0 = DCR */
            nparams++;
        } else if (od.op_type == WPK_OP_CONVERT) {
            type_name = "Convert";
        } else if (od.op_type == WPK_OP_SLICE_HW) {
            type_name = "StridedSlice";
            uint32_t *idims = qdims[od.in_ids[0]];
            slice_d[0] = 0; slice_d[1] = (int32_t)idims[0]; slice_d[2] = 1;
            slice_d[3] = (int32_t)od.p0; slice_d[4] = (int32_t)od.p1; slice_d[5] = 1;
            slice_d[6] = (int32_t)od.p2; slice_d[7] = (int32_t)od.p3; slice_d[8] = 1;
            slice_d[9] = 0; slice_d[10] = (int32_t)idims[3]; slice_d[11] = 1;
            snprintf(p_name0, sizeof p_name0, "op_%u_ranges", i);
            params[nparams].paramType = QNN_PARAMTYPE_TENSOR;
            params[nparams].name = "ranges";
            params[nparams].tensorParam = make_param_tensor(p_name0, QNN_DATATYPE_INT_32, 2, slice_dim, slice_d, sizeof slice_d);
            nparams++;
        } else if (od.op_type == WPK_OP_PAD_HW) {
            type_name = "Pad";
            snprintf(p_name0, sizeof p_name0, "op_%u_padamt", i);
            params[nparams].paramType = QNN_PARAMTYPE_TENSOR;
            params[nparams].name = "pad_amount";
            params[nparams].tensorParam = make_param_tensor(p_name0, QNN_DATATYPE_UINT_32, 2, pad4_dim, pad4_d, sizeof pad4_d);
            nparams++;
            params[nparams].paramType = QNN_PARAMTYPE_SCALAR;
            params[nparams].name = "scheme";
            params[nparams].scalarParam.dataType = QNN_DATATYPE_UINT_32;
            params[nparams].scalarParam.uint32Value = 0u; /* CONSTANT */
            nparams++;
            params[nparams].paramType = QNN_PARAMTYPE_SCALAR;
            params[nparams].name = "pad_constant_value";
            params[nparams].scalarParam.dataType = QNN_DATATYPE_FLOAT_32;
            params[nparams].scalarParam.floatValue = 0.0f;
            nparams++;
        }

        for (uint32_t p = 0; p < nparams; p++) {
            if (params[p].paramType == QNN_PARAMTYPE_TENSOR) {
                rc = g_rt.Q->tensorCreateGraphTensor(graph, &params[p].tensorParam);
                if (rc != QNN_SUCCESS_CODE) {
                    set_qnn_err("qnn_pt%u_%u_0x%llx", i, p, (unsigned long long)rc);
                    F4_LOGE("tensorCreateGraphTensor(op=%u param=%s) failed rc=0x%llx",
                            i, params[p].name ? params[p].name : "?", (unsigned long long)rc);
                    ok = 0;
                    break;
                }
            }
        }
        if (!ok) break;

        Qnn_OpConfig_t cfg;
        memset(&cfg, 0, sizeof cfg);
        cfg.version = QNN_OPCONFIG_VERSION_1;
        cfg.v1.name = op_name;
        cfg.v1.packageName = "qti.aisw";
        cfg.v1.typeName = type_name;
        cfg.v1.numOfParams = nparams;
        cfg.v1.params = nparams ? params : NULL;
        cfg.v1.numOfInputs = od.num_ins;
        cfg.v1.inputTensors = ins;
        cfg.v1.numOfOutputs = 1;
        cfg.v1.outputTensors = &out_t;

        rc = g_rt.Q->graphAddNode(graph, cfg);
        if (rc != QNN_SUCCESS_CODE) {
            set_qnn_err("qnn_op%u_%s_0x%llx", i, type_name ? type_name : "?", (unsigned long long)rc);
            F4_LOGE("QnnGraph_addNode(%u %s) failed rc=0x%llx", i, type_name ? type_name : "?", (unsigned long long)rc);
            ok = 0;
            break;
        }
    }

    free(qt); free(qdims); free(qnames);

    if (ok) {
        double t0 = mono_ms();
        F4_LOGI("Compiling %s INT8 (%u ops, custom_cfg=%d) for Hexagon HTP NPU...",
                graph_name, hdr.num_ops, use_custom_cfg);
        rc = g_rt.Q->graphFinalize(graph, NULL, NULL);
        if (rc != QNN_SUCCESS_CODE) {
            set_qnn_err("qnn_fin_0x%llx", (unsigned long long)rc);
            F4_LOGE("QnnGraph_finalize failed rc=0x%llx", (unsigned long long)rc);
            ok = 0;
        } else {
            F4_LOGI("QnnGraph_finalize succeeded in %.1f ms!", mono_ms() - t0);
            Qnn_ContextBinarySize_t bsz = 0, written = 0;
            rc = g_rt.Q->contextGetBinarySize(ctx, &bsz);
            if (rc == QNN_SUCCESS_CODE && bsz > 0) {
                void *bin_out = malloc((size_t)bsz);
                if (bin_out) {
                    rc = g_rt.Q->contextGetBinary(ctx, bin_out, bsz, &written);
                    if (rc == QNN_SUCCESS_CODE && written > 0) {
                        char cache_dir[600], dst_path[1100], tmp_path[1110];
                        snprintf(cache_dir, sizeof cache_dir, "%s/cache", fsr4_dir);
                        mkdir(cache_dir, 0755);
                        snprintf(dst_path, sizeof dst_path, "%s/%s", fsr4_dir, cache_rel);
                        snprintf(tmp_path, sizeof tmp_path, "%s.tmp", dst_path);
                        FILE *f = fopen(tmp_path, "wb");
                        if (f && fwrite(bin_out, 1, (size_t)written, f) == (size_t)written) {
                            fclose(f);
                            rename(tmp_path, dst_path);
                            F4_LOGI("Saved compiled Hexagon HTP binary cache: %s (%llu B)",
                                    dst_path, (unsigned long long)written);
                        } else {
                            if (f) fclose(f);
                            unlink(tmp_path);
                            set_qnn_err("qnn_save_cache");
                            ok = 0;
                        }
                    } else {
                        set_qnn_err("qnn_getbin_0x%llx", (unsigned long long)rc);
                        F4_LOGE("contextGetBinary failed rc=0x%llx", (unsigned long long)rc);
                        ok = 0;
                    }
                    free(bin_out);
                } else {
                    set_qnn_err("qnn_bin_oom");
                    ok = 0;
                }
            } else {
                set_qnn_err("qnn_binsz_0x%llx", (unsigned long long)rc);
                F4_LOGE("contextGetBinarySize failed rc=0x%llx", (unsigned long long)rc);
                ok = 0;
            }
        }
    }

    g_rt.Q->contextFree(ctx, NULL);
    return ok;
}

static int compile_wpack_to_cache_locked(const char *fsr4_dir, const uint8_t *wpk, size_t wpk_sz,
                                         const char *cache_rel, const char *graph_name) {
    if (compile_wpack_attempt_locked(fsr4_dir, wpk, wpk_sz, cache_rel, graph_name, 1)) return 1;
    F4_LOGW("HTP compile(%s) with custom O=3/VTCM=8 config failed (%s); retrying with default graph config",
            graph_name ? graph_name : "?", g_qnn_last_err);
    return compile_wpack_attempt_locked(fsr4_dir, wpk, wpk_sz, cache_rel, graph_name, 0);
}

static wl_fsr4_qnn *init_wpack(const char *fsr4_dir, const uint8_t *wpk, size_t wpk_sz,
                               const char *cache_name, const char *graph_name,
                               const char *power_mode, size_t total_ahb_bytes,
                               const uint64_t in_offs[2], const uint64_t out_offs[2], int urgent) {
    set_qnn_err("none");
    if (!fsr4_dir || !*fsr4_dir || !wpk || !cache_name || !in_offs || !out_offs || total_ahb_bytes == 0u) {
        set_qnn_err("qnn_nodir");
        return NULL;
    }
    char cache_rel[160];
    snprintf(cache_rel, sizeof cache_rel, "cache/%s_v%s.bin", cache_name, htp_arch() ? htp_arch() : "x");
    if (wpk_sz < sizeof(WlWpkHeader) + WL_FSR4_PASS0_WB_BYTES) {
        set_qnn_err("qnn_wpack_open");
        return NULL;
    }
    WlWpkHeader hdr;
    memcpy(&hdr, wpk, sizeof hdr);
    if (hdr.magic != WPK_MAGIC || hdr.version != 1u) {
        set_qnn_err("qnn_wpack_hdr");
        return NULL;
    }

    wl_fsr4_qnn *q = (wl_fsr4_qnn *)calloc(1, sizeof *q);
    if (!q) return NULL;
    q->buf.dmabuf_fd = -1;
    q->dline = query_dcache_line();
    pthread_mutex_init(&q->exec_mu, NULL);
    q->presets[0].urgent = urgent;
    snprintf(q->dir, sizeof q->dir, "%s", fsr4_dir);

    if (!qnn_ahb_alloc(&q->buf, total_ahb_bytes, q->dline)) {
        wl_fsr4_qnn_free(q);
        return NULL;
    }

    pthread_mutex_lock(&g_rt_mu);
    if (!rt_acquire_locked(fsr4_dir, power_mode)) {
        pthread_mutex_unlock(&g_rt_mu);
        wl_fsr4_qnn_free(q);
        return NULL;
    }
    q->has_rt = 1;

    int ok = graph_load_locked(&q->presets[0], q->dir, cache_rel, &q->buf, 2, in_offs, out_offs);
    if (!ok) {
        if (compile_wpack_to_cache_locked(q->dir, wpk, wpk_sz, cache_rel, graph_name)) {
            ok = graph_load_locked(&q->presets[0], q->dir, cache_rel, &q->buf, 2, in_offs, out_offs);
        }
    }
    pthread_mutex_unlock(&g_rt_mu);

    if (!ok) {
        wl_fsr4_qnn_free(q);
        return NULL;
    }
    F4_LOGI("On-device QNN HTP graph '%s' ready (ahb=%zu B, dmabuf=%d, in=[%llu,%llu], out=[%llu,%llu])",
            graph_name ? graph_name : cache_rel, total_ahb_bytes, q->buf.dmabuf_fd,
            (unsigned long long)in_offs[0], (unsigned long long)in_offs[1],
            (unsigned long long)out_offs[0], (unsigned long long)out_offs[1]);
    return q;
}

wl_fsr4_qnn *wl_fsr4_qnn_init_wpack_layout(const char *fsr4_dir, const uint8_t *wpk, size_t wpk_sz,
                                           const char *cache_name, const char *graph_name,
                                           const char *power_mode, size_t total_ahb_bytes,
                                           const uint64_t in_offs[2], const uint64_t out_offs[2]) {
    return init_wpack(fsr4_dir, wpk, wpk_sz, cache_name, graph_name, power_mode, total_ahb_bytes, in_offs, out_offs, 0);
}
wl_fsr4_qnn *wl_fsr4_qnn_init_wpack_urgent(const char *fsr4_dir, const uint8_t *wpk, size_t wpk_sz,
                                           const char *cache_name, const char *graph_name,
                                           const char *power_mode, size_t total_ahb_bytes,
                                           const uint64_t in_offs[2], const uint64_t out_offs[2]) {
    return init_wpack(fsr4_dir, wpk, wpk_sz, cache_name, graph_name, power_mode, total_ahb_bytes, in_offs, out_offs, 1);
}

int wl_fsr4_qnn_exec_offsets_zc(wl_fsr4_qnn *q, int slot,
                                uint64_t in_off, uint32_t in_bytes,
                                uint64_t out_off, uint32_t out_bytes,
                                int zero_copy, double *out_ms) {
    if (!q || (slot != 0 && slot != 1)) return 0;
    // Only clean/invalidate CPU cache when CPU actually touched the buffer (staging memcpy mode).
    // In true GPU<->AHB<->Hexagon zero-copy mode, CPU never reads/writes mapped memory after init,
    // so skipping 16.7 MB of dc civac saves ~0.3-0.6 ms off Sync GPU wait + CPU cycles!
    if (!zero_copy) {
        civac_range(q->buf.mapped + in_off, in_bytes, q->dline);
    }

    // Not g_rt_mu: a run lasts milliseconds, and another network may have to go in between. The runtime stays while this one
    // holds it (has_rt), and QNN's calls for different graphs may come from different threads.
    pthread_mutex_lock(&q->exec_mu);
    qnn_graph *p = &q->presets[0];
    if (!p->ready) {
        pthread_mutex_unlock(&q->exec_mu);
        return 0;
    }
    double t0 = mono_ms();
    __atomic_store_n(&g_last_exec_us, (int64_t)(t0 * 1e3), __ATOMIC_RELAXED);
    Qnn_ErrorHandle_t qe = g_rt.Q->graphExecute(p->graph, &p->in_t[slot], 1, &p->out_t[slot], 1, NULL, NULL);
    double t1 = mono_ms();
    __atomic_store_n(&g_last_exec_us, (int64_t)(t1 * 1e3), __ATOMIC_RELAXED);
    double dt = t1 - t0;
    pthread_mutex_unlock(&q->exec_mu);

    if (!zero_copy) {
        civac_range(q->buf.mapped + out_off, out_bytes, q->dline);
    }
    if (out_ms) *out_ms = dt;
    if (qe != QNN_SUCCESS_CODE) {
        F4_LOGE("QnnGraph_execute(offsets) failed rc=0x%llx", (unsigned long long)qe);
        return 0;
    }
    return 1;
}

void wl_fsr4_qnn_free(wl_fsr4_qnn *q) {
    if (!q) return;
    pthread_mutex_lock(&q->exec_mu);
    pthread_mutex_lock(&g_rt_mu);
    for (int i = 0; i < 2; i++) {
        if (q->presets[i].ready || q->presets[i].ctx) graph_unload_locked(&q->presets[i]);
    }
    if (q->has_rt) {
        rt_release_locked();
        q->has_rt = 0;
    }
    pthread_mutex_unlock(&g_rt_mu);
    pthread_mutex_unlock(&q->exec_mu);
    pthread_mutex_destroy(&q->exec_mu);
    qnn_ahb_free(&q->buf);
    free(q);
}
