// The C functions libmlr_fsr4lite.so gives to the runtime (runtime/graphics/fsr4lite/fsr4lite_host.cpp, which has a copy of the
// structures). Machlator's own file, under this folder's licence (GPL-3.0, LICENSE).
#pragma once

#include <stdint.h>
#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Fsr4lDevice {
    PFN_vkGetInstanceProcAddr get_instance_proc;
    VkInstance instance;
    VkPhysicalDevice physical;
    VkDevice device;
    VkPipelineCache pipeline_cache;  // may be null
    // What the device was created with.
    uint32_t float16, int_dot, compute_derivatives, android_buffers;
} Fsr4lDevice;

typedef struct Fsr4lImage {
    VkImage image;
    VkImageView view;  // 2D, one level, one layer, the depth aspect alone for depth
    VkFormat format;
    VkImageLayout layout;  // before and after
} Fsr4lImage;

typedef struct Fsr4lFrame {
    Fsr4lImage color, depth, motion, output, exposure;  // exposure.image may be null
    uint32_t output_storage;                            // the output has a storage view and may be written directly
    uint32_t render_w, render_h, out_w, out_h;
    float jitter_x, jitter_y;      // pixels, the shift of the image
    float mv_scale_x, mv_scale_y;  // motion vector -> input pixels
    float pre_exposure;
    uint32_t reset, auto_exposure;
    uint32_t npu;  // the network on the NPU, as soon as it is ready there
} Fsr4lFrame;

typedef struct Fsr4lResult {
    uint32_t npu;  // this frame's network went to the NPU
    uint32_t gpu_us, npu_us;
    const char *reason;
} Fsr4lResult;

typedef void (*Fsr4lLogFn)(int prio, const char *tag, const char *msg);

__attribute__((visibility("default"))) void fsr4l_set_log(Fsr4lLogFn fn);
// Builds the pipelines for one output size: seconds the first time, so on a thread of its own. npu_dir may be empty.
__attribute__((visibility("default"))) void *fsr4l_create(const Fsr4lDevice *d, uint32_t out_w, uint32_t out_h, int depth_inverted, const char *npu_dir);
__attribute__((visibility("default"))) int fsr4l_ready(const void *ctx);  // 0 = it cannot run, fsr4l_reason says why
__attribute__((visibility("default"))) const char *fsr4l_reason(const void *ctx);
__attribute__((visibility("default"))) const char *fsr4l_npu_state(const void *ctx);  // standby, compiling, ready, or what failed
// 1 = recorded. 0 = nothing was.
__attribute__((visibility("default"))) int fsr4l_record(void *ctx, VkCommandBuffer cb, const Fsr4lFrame *f, Fsr4lResult *r);
__attribute__((visibility("default"))) void fsr4l_reset(void *ctx);
// Once the GPU has finished everything recorded with it. Waits for the NPU.
__attribute__((visibility("default"))) void fsr4l_destroy(void *ctx);

// Another small network on the phone's NPU (runtime/graphics/nfru): its description in the form of fsr4_qnn.h (.wpack), its two
// pairs of tensors at in_offs / out_offs of one shared buffer of `bytes`. It goes before the networks above when both want the
// NPU. Compiled for the phone the first time (into npu_dir/cache/), so on a thread of its own. NULL: npunet_error().
__attribute__((visibility("default"))) void *npunet_open(const char *npu_dir, const void *wpack, uint64_t wpack_bytes, const char *name,
                                                         uint64_t bytes, const uint64_t in_offs[2], const uint64_t out_offs[2]);
__attribute__((visibility("default"))) const char *npunet_error(void);
__attribute__((visibility("default"))) void *npunet_buffer(const void *net);  // AHardwareBuffer*, null when it has none
__attribute__((visibility("default"))) void *npunet_mapped(const void *net);
// One run, on the calling thread; the processor touches neither tensor. 0 = it failed.
__attribute__((visibility("default"))) int npunet_run(void *net, int slot, double *ms);
__attribute__((visibility("default"))) void npunet_awake(int on);  // the NPU at its fastest and awake; off when there is nothing to run
__attribute__((visibility("default"))) void npunet_close(void *net);

#ifdef __cplusplus
}
#endif
