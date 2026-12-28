// See fsr4lite_bridge.h. Machlator's own file, under this folder's licence (GPL-3.0, LICENSE).
#include "fsr4lite_bridge.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "fsr412_lite.h"
#include "fsr4_qnn.h"
#include "fsr4lite_port.h"

// ---- data/: AMD's shaders, the weights and the network descriptions, as they came ----
#define MLR_DATA(sym, file)                                                                                            \
    __asm__(".pushsection .rodata.mlr_fsr4l,\"a\"\n.balign 16\n.hidden " #sym "\n.globl " #sym "\n" #sym ":\n.incbin \"data/" file "\"\n"  \
            ".hidden " #sym "_end\n.globl " #sym "_end\n" #sym "_end:\n.popsection\n");                                  \
    extern const unsigned char sym[], sym##_end[];

MLR_DATA(mlr_l4_0000, "0000.spv")
MLR_DATA(mlr_l4_0001, "0001.spv")
MLR_DATA(mlr_l4_0002, "0002.spv")
MLR_DATA(mlr_l4_0003, "0003.spv")
MLR_DATA(mlr_l4_0004, "0004.spv")
MLR_DATA(mlr_l4_0005, "0005.spv")
MLR_DATA(mlr_l4_0006, "0006.spv")
MLR_DATA(mlr_l4_0007, "0007.spv")
MLR_DATA(mlr_l4_0008, "0008.spv")
MLR_DATA(mlr_l4_0009, "0009.spv")
MLR_DATA(mlr_l4_0010, "0010.spv")
MLR_DATA(mlr_l4_0013, "0013.spv")
MLR_DATA(mlr_l4_late, "late_picture.spv")  // ours: late_picture.comp
MLR_DATA(mlr_l4_weights, "weights.bin")
MLR_DATA(mlr_l4_net_s8, "fsr412_lite_zc_s8.wpack")
MLR_DATA(mlr_l4_net_i8, "fsr412_lite_zc_i8.wpack")

const void *mlr_fsr4l_data(const char *name, size_t *size) {
#define E(sym, file) {file, sym, sym##_end}
    const struct { const char *name; const unsigned char *from, *to; } k[] = {
        E(mlr_l4_0000, "0000.spv"), E(mlr_l4_0001, "0001.spv"), E(mlr_l4_0002, "0002.spv"), E(mlr_l4_0003, "0003.spv"),
        E(mlr_l4_0004, "0004.spv"), E(mlr_l4_0005, "0005.spv"), E(mlr_l4_0006, "0006.spv"), E(mlr_l4_0007, "0007.spv"),
        E(mlr_l4_0008, "0008.spv"), E(mlr_l4_0009, "0009.spv"), E(mlr_l4_0010, "0010.spv"), E(mlr_l4_0013, "0013.spv"),
        E(mlr_l4_late, "late_picture.spv"),
        E(mlr_l4_weights, "weights.bin"), E(mlr_l4_net_s8, "fsr412_lite_zc_s8.wpack"), E(mlr_l4_net_i8, "fsr412_lite_zc_i8.wpack"),
    };
#undef E
    for (size_t i = 0; i < sizeof k / sizeof k[0]; i++) {
        if (!strcmp(k[i].name, name)) {
            *size = (size_t)(k[i].to - k[i].from);
            return k[i].from;
        }
    }
    return NULL;
}

// ---- log ----
static Fsr4lLogFn g_log;
void fsr4l_set_log(Fsr4lLogFn fn) { __atomic_store_n(&g_log, fn, __ATOMIC_RELEASE); }
void mlr_fsr4l_log(int prio, const char *tag, const char *fmt, ...) {
    const Fsr4lLogFn fn = __atomic_load_n(&g_log, __ATOMIC_ACQUIRE);
    if (!fn) return;
    char msg[768];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    fn(prio, tag, msg);
}

// ---- the engine ----
static int fill(WlVkDispatch *v, const Fsr4lDevice *d) {
    memset(v, 0, sizeof *v);
    v->instance = d->instance;
    v->phys_dev = d->physical;
    v->device = d->device;
    v->pipeline_cache = d->pipeline_cache;
    v->has_f16 = (int)d->float16;
    v->has_int_dot = (int)d->int_dot;
    v->has_compute_derivs = (int)d->compute_derivatives;
    v->has_ext_ahb = (int)d->android_buffers;
    int ok = 1;
#define I(n) do { v->n = (PFN_vk##n)(void *)d->get_instance_proc(d->instance, "vk" #n); if (!v->n) { mlr_fsr4l_log(6, "Lite", "no vk" #n); ok = 0; } } while (0)
    I(GetPhysicalDeviceProperties);
    I(GetPhysicalDeviceProperties2);
    I(GetPhysicalDeviceMemoryProperties);
    I(GetPhysicalDeviceFormatProperties);
    I(GetPhysicalDeviceQueueFamilyProperties);
    I(GetDeviceProcAddr);
#undef I
    if (!ok) return 0;
#define D_(n) (v->n = (PFN_vk##n)(void *)v->GetDeviceProcAddr(d->device, "vk" #n))
#define D(n) do { if (!D_(n)) { mlr_fsr4l_log(6, "Lite", "no vk" #n); ok = 0; } } while (0)
    D(CreateBuffer); D(DestroyBuffer); D(GetBufferMemoryRequirements); D(BindBufferMemory);
    D(AllocateMemory); D(FreeMemory); D(MapMemory); D(UnmapMemory);
    D(CreateImage); D(DestroyImage); D(GetImageMemoryRequirements); D(BindImageMemory);
    D(CreateImageView); D(DestroyImageView); D(CreateSampler); D(DestroySampler);
    D(CreateShaderModule); D(DestroyShaderModule);
    D(CreateDescriptorSetLayout); D(DestroyDescriptorSetLayout); D(CreateDescriptorPool); D(DestroyDescriptorPool);
    D(AllocateDescriptorSets); D(UpdateDescriptorSets); D(CmdBindDescriptorSets);
    D(CreatePipelineLayout); D(DestroyPipelineLayout); D(CreateComputePipelines); D(DestroyPipeline);
    D(CmdBindPipeline); D(CmdDispatch); D(CmdPipelineBarrier); D(CmdClearColorImage); D(CmdFillBuffer); D(CmdCopyBuffer);
    D(CmdBlitImage); D(CmdCopyImage);
    D(CreateEvent); D(DestroyEvent); D(SetEvent); D(ResetEvent); D(CmdWaitEvents);
    D(CreateQueryPool); D(DestroyQueryPool); D(CmdResetQueryPool); D(CmdWriteTimestamp); D(GetQueryPoolResults);
    if (v->has_ext_ahb && !D_(GetAndroidHardwareBufferPropertiesANDROID)) v->has_ext_ahb = 0;
#undef D
#undef D_
    VkPhysicalDeviceSubgroupProperties sg = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
    VkPhysicalDeviceProperties2 p = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &sg};
    v->GetPhysicalDeviceProperties2(d->physical, &p);
    if (!(sg.supportedOperations & VK_SUBGROUP_FEATURE_QUAD_BIT) || !(sg.supportedStages & VK_SHADER_STAGE_COMPUTE_BIT)) {
        mlr_fsr4l_log(5, "Lite", "the driver has no quad operations in compute shaders");
        return 0;
    }
    v->has_timestamps = p.properties.limits.timestampComputeAndGraphics == VK_TRUE;
    v->timestamp_period = p.properties.limits.timestampPeriod;
    return ok;
}

void *fsr4l_create(const Fsr4lDevice *d, uint32_t out_w, uint32_t out_h, int depth_inverted, const char *npu_dir) {
    WlVkDispatch v;
    if (!fill(&v, d)) return NULL;
    return wl_fsr412_lite_create(&v, out_w, out_h, depth_inverted, npu_dir, "balanced");
}
int fsr4l_ready(const void *ctx) { return wl_fsr412_lite_is_gpu_ready((const WlFsr412Lite *)ctx); }
const char *fsr4l_reason(const void *ctx) {
    return ctx ? wl_fsr412_lite_fail_reason((const WlFsr412Lite *)ctx) : "the driver lacks something it needs";
}
const char *fsr4l_npu_state(const void *ctx) { return wl_fsr412_lite_npu_state((const WlFsr412Lite *)ctx); }
void fsr4l_reset(void *ctx) { wl_fsr412_lite_reset((WlFsr412Lite *)ctx); }
void fsr4l_destroy(void *ctx) { wl_fsr412_lite_destroy((WlFsr412Lite *)ctx); }

static WlFsr4ImageRef ref(const Fsr4lImage *i, uint32_t w, uint32_t h) {
    WlFsr4ImageRef r;
    memset(&r, 0, sizeof r);
    r.vk_image = (uint64_t)(uintptr_t)i->image;
    r.vk_view = (uint64_t)(uintptr_t)i->view;
    r.vk_format = (uint32_t)i->format;
    r.vk_layout = (uint32_t)i->layout;
    r.width = w;
    r.height = h;
    return r;
}

int fsr4l_record(void *ctx, VkCommandBuffer cb, const Fsr4lFrame *f, Fsr4lResult *res) {
    WlFsr4FrameDesc d;
    memset(&d, 0, sizeof d);
    d.color = ref(&f->color, f->render_w, f->render_h);
    d.depth = ref(&f->depth, f->render_w, f->render_h);
    d.motion = ref(&f->motion, f->render_w, f->render_h);
    d.output = ref(&f->output, f->out_w, f->out_h);
    d.exposure = ref(&f->exposure, 1, 1);
    d.render_w = f->render_w;
    d.render_h = f->render_h;
    d.output_w = f->out_w;
    d.output_h = f->out_h;
    d.jitter_x = f->jitter_x;
    d.jitter_y = f->jitter_y;
    d.mv_scale_x = f->mv_scale_x;
    d.mv_scale_y = f->mv_scale_y;
    d.pre_exposure = f->pre_exposure;
    d.flags = WLFSR4_FLAG_HDR | (f->reset ? WLFSR4_FLAG_RESET : 0u) | (f->auto_exposure ? WLFSR4_FLAG_AUTO_EXPOSURE : 0u);
    int npu = 0;
    memset(res, 0, sizeof *res);
    const int rc = wl_fsr412_lite_dispatch((WlFsr412Lite *)ctx, cb, &d, f->color.image, f->color.format, f->render_w, f->render_h,
                                           f->depth.image, f->depth.format, f->motion.image, f->motion.format,
                                           f->exposure.image, f->exposure.format, f->output.image, f->output.format,
                                           f->output_storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0, f->out_w, f->out_h, (int)f->npu,
                                           &npu, &res->gpu_us, &res->npu_us, NULL, &res->reason);
    res->npu = (uint32_t)npu;
    return rc == 2;
}

// ---- another network ----
void *npunet_open(const char *npu_dir, const void *wpack, uint64_t wpack_bytes, const char *name, uint64_t bytes, const uint64_t in_offs[2],
                  const uint64_t out_offs[2]) {
    return wl_fsr4_qnn_init_wpack_urgent(npu_dir, (const uint8_t *)wpack, (size_t)wpack_bytes, name, name, "burst", (size_t)bytes,
                                         in_offs, out_offs);
}
const char *npunet_error(void) { return wl_fsr4_qnn_last_error(); }
void *npunet_buffer(const void *net) { return wl_fsr4_qnn_ahb((const wl_fsr4_qnn *)net); }
void *npunet_mapped(const void *net) { return wl_fsr4_qnn_mapped((const wl_fsr4_qnn *)net); }
int npunet_run(void *net, int slot, double *ms) { return wl_fsr4_qnn_exec_offsets_zc((wl_fsr4_qnn *)net, slot, 0, 0, 0, 0, 1, ms); }
void npunet_awake(int on) { wl_fsr4_qnn_hold_power_mode(on ? "burst" : NULL); }
void npunet_close(void *net) { wl_fsr4_qnn_free((wl_fsr4_qnn *)net); }
