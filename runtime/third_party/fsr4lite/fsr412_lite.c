// Part of Machlator's libmlr_fsr4lite.so. From Winlator-NeuralScale v6 (https://github.com/michaelisomer-cyber/Winlator-NeuralScale,
// commit 6d102e3386093368311ae5a1592a44b04d535591, app/src/main/cpp/fsr4npu/fsr412_lite.c), GPL-3.0 (LICENSE in this folder).
// Changed for Machlator on 2026-12-19: any output size instead of 1920x1080 only (the sizes are patched into AMD's shaders and the network), reversed
// depth, shaders and weights out of the library itself, the hand-over to the NPU without a way to wait for ever, no view cache, no
// mode that stops the frame for the NPU; names, log. 2026-12-23: the NPU's picture, a frame late, is moved to the current frame
// (late_picture.comp).
//
// AMD FSR 4.1.2 Lite INT8 pipeline (GPU integer dot products + Hexagon NPU)
//
// Ported cleanly to C99 from Vela's verified Adreno-compatible LiteContext recorder
// using AMD's genuine FidelityFX SDK v2.4.0 FSR 4.1.2 Lite SPIR-V shaders (0000..0010, 0013)
// and genuine 27,392-byte weights.bin.
#define _GNU_SOURCE
#include "fsr412_lite.h"
#include "fsr4_qnn.h"
#include "fsr4lite_port.h"
#include "fsr_gpu_timer.h"

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define L4_LOGI(...) mlr_fsr4l_log(4, "Lite", __VA_ARGS__)
#define L4_LOGW(...) mlr_fsr4l_log(5, "Lite", __VA_ARGS__)
#define L4_LOGE(...) mlr_fsr4l_log(6, "Lite", __VA_ARGS__)

enum {
    L4_MIN_RENDER_W  = 160u,
    L4_MIN_RENDER_H  = 90u,
    L4_MAX_PIXELS    = 2560u * 1600u,  // of the network's output; a larger one is scaled up from that
    L4_PASSES        = 11u,
    L4_SLOTS         = 16u,   // constants and descriptor sets: up to two a frame, and three frames wait on the GPU
    L4_EVENTS        = 32u,
    L4_NPU_QUEUE     = 16u,
    L4_GRAVES        = 16u,
    L4_WEIGHTS_BYTES = 27392u,
    L4_IMG_HISTORY   = 0,
    L4_IMG_REPROJ    = 1,
    L4_IMG_RECURRENT = 2,
    L4_IMG_COUNTER   = 3,
    L4_IMG_MIP       = 4,
    L4_IMG_EXPOSURE  = 5,
    L4_IMG_OUT       = 6,
    L4_IMG_COUNT     = 7,
};

typedef struct {
    float inv_size[2];
    float scale[2];
    float inv_scale[2];
    float jitter[2];
    float mv_scale[2];
    float tex_size[2];
    float max_render_size[2];
    float motion_vector_jitter_cancellation[2];
    uint32_t width;
    uint32_t height;
    uint32_t reset;
    uint32_t width_lr;
    uint32_t height_lr;
    float pre_exposure;
    float previous_pre_exposure;
    uint32_t rcas_enabled;
    float rcas_sharpness;
    float padding;
} L4OptConsts;

typedef struct {
    uint32_t mips;
    uint32_t groups;
    uint32_t offset[2];
    float inverse_size[2];
    float pre_exposure;
    float pad;
} L4SpdConsts;

// late_picture.comp
typedef struct {
    float size[2];
    float render_size[2];
    float late_render_size[2];
    float jitter[2];
    float late_jitter[2];
    float mv_scale[2];
    float late_gain;
    uint32_t flags;  // L4_LATE_*
    float pad[2];
} L4LateConsts;
enum { L4_LATE_SCENE_KNOWN = 1u, L4_LATE_REVERSED = 2u, L4_LATE_DROP = 4u, L4_LATE_BINDINGS = 9u };

_Static_assert(sizeof(L4LateConsts) == 64, "L4LateConsts size");
_Static_assert(sizeof(L4OptConsts) == 104, "L4OptConsts size");
_Static_assert(sizeof(L4SpdConsts) == 32, "L4SpdConsts size");

typedef struct {
    uint32_t binding;
    uint32_t type;
} L4Bind;

typedef struct {
    const char *spv_file;
    const char *entry;
    uint32_t sizes;  // K_*
    uint32_t ubo_binding;
    uint32_t ubo_size;
    uint32_t binding_count;
    L4Bind bindings[12];
} L4PassDesc;

// The sizes everything else follows from. AMD's shaders are compiled for 1920x1080 and have the numbers below in them as
// constants; l4_patch_spirv puts those of another size in their place.
typedef struct {
    uint32_t w, h;    // the output
    uint32_t nw, nh;  // half of it: what the network works at
    uint32_t hw, hh;  // and a quarter
    uint32_t plane_hi;     // bytes of a 16-channel plane of (nw + 2) x (nh + 2)
    uint32_t half_lo;      // and of one of (hw + 2) x (hh + 2)
    uint32_t out_off;      // where the network's result lies in the scratch buffer
    uint32_t slot_stride;  // the whole scratch buffer
} L4Size;

static uint32_t l4_page(uint32_t v) { return (v + 4095u) & ~4095u; }

static L4Size l4_size_of(uint32_t out_w, uint32_t out_h) {
    while ((uint64_t)out_w * out_h > L4_MAX_PIXELS) {
        out_w = out_w * 3u / 4u;
        out_h = out_h * 3u / 4u;
    }
    L4Size z;
    z.w = (out_w + 3u) & ~3u;
    z.h = (out_h + 3u) & ~3u;
    z.nw = z.w / 2u; z.nh = z.h / 2u;
    z.hw = z.w / 4u; z.hh = z.h / 4u;
    z.plane_hi = (z.nw + 2u) * (z.nh + 2u) * 16u;
    z.half_lo = (z.hw + 2u) * (z.hh + 2u) * 16u;
    z.out_off = l4_page(2u * z.plane_hi);
    z.slot_stride = l4_page(z.out_off + z.plane_hi);
    return z;
}

// Which of the sizes a shader has in it as constants. (0009 also has an int 1920: that one is a weight.)
enum {
    K_NW = 1u << 0, K_NH = 1u << 1, K_NW1 = 1u << 2, K_NH1 = 1u << 3, K_NW2 = 1u << 4,
    K_HW = 1u << 5, K_HH = 1u << 6, K_HW1 = 1u << 7, K_HH1 = 1u << 8, K_HW2 = 1u << 9,
    K_ROW_HI = 1u << 10, K_PLANE_HI = 1u << 11, K_PLANE_HI_Q = 1u << 12, K_OUT = 1u << 13, K_OUT_Q = 1u << 14,
    K_OUT_LO_Q = 1u << 15, K_ROW_LO = 1u << 16, K_HALF_Q = 1u << 17, K_HALF = 1u << 18, K_HALF_4 = 1u << 19,
    K_HALF_8 = 1u << 20, K_HALF_12 = 1u << 21, K_FULL_LO = 1u << 22, K_COUNT = 23,
};

static void l4_size_constants(const L4Size *z, uint32_t v[K_COUNT]) {
    const uint32_t k[K_COUNT] = {
        z->nw, z->nh, z->nw + 1u, z->nh + 1u, z->nw + 2u,
        z->hw, z->hh, z->hw + 1u, z->hh + 1u, z->hw + 2u,
        (z->nw + 2u) * 16u, z->plane_hi, z->plane_hi / 16u, z->out_off, z->out_off / 16u,
        (z->out_off + z->half_lo) / 16u, (z->hw + 2u) * 16u, z->half_lo / 16u, z->half_lo, z->half_lo + 4u,
        z->half_lo + 8u, z->half_lo + 12u, 2u * z->half_lo,
    };
    memcpy(v, k, sizeof k);
}

// Changes the words of a shader of 1920x1080 in place and returns how many words it has then (0 = not as expected).
//  - the constants `uses` names (by their values at 1920x1080) become those of `z`;
//  - depth_inverted: the prepass looks for the nearest of nine depths by "less than"; where 1 is near that is "greater than";
//  - no_derivs: without VK_KHR_compute_shader_derivatives; the shaders declare its quads, but use only quad swaps.
static size_t l4_patch_spirv(uint32_t *w, size_t n, uint32_t uses, const L4Size *z, int depth_inverted, int no_derivs) {
    static const uint32_t k_nearest[8] = {3908u, 3915u, 3925u, 3932u, 3942u, 3952u, 3959u, 3969u};  // result ids in 0000
    const L4Size full = l4_size_of(1920u, 1080u);
    uint32_t from[K_COUNT], to[K_COUNT], seen = 0u, flipped = 0u;
    l4_size_constants(&full, from);
    l4_size_constants(z, to);
    if (n < 5u || w[0] != 0x07230203u) return 0u;
    uint32_t ints[2] = {0u, 0u};  // the ids of uint and int
    size_t r = 5u, o = 5u;
    while (r < n) {
        const uint32_t op = w[r] & 0xffffu, len = w[r] >> 16;
        if (len == 0u || r + len > n) return 0u;
        if (op == 21u && len == 4u && w[r + 2] == 32u) ints[w[r + 3] ? 1 : 0] = w[r + 1];
        if (op == 43u && len == 4u && w[r + 1] && (w[r + 1] == ints[0] || w[r + 1] == ints[1])) {
            for (uint32_t k = 0; k < K_COUNT; k++) {
                if ((uses & (1u << k)) && w[r + 3] == from[k]) {
                    w[r + 3] = to[k];
                    seen |= 1u << k;
                    break;
                }
            }
        }
        if (depth_inverted && op == 184u && len == 5u) {
            for (uint32_t k = 0; k < 8u; k++) {
                if (w[r + 2] == k_nearest[k]) {
                    w[r] = (len << 16) | 186u;  // OpFOrdLessThan -> OpFOrdGreaterThan
                    flipped++;
                }
            }
        }
        const int drop = no_derivs && ((op == 17u && w[r + 1] == 5350u) ||                       // the capability
                                       (op == 16u && len >= 3u && w[r + 2] == 5290u) ||         // the execution mode
                                       (op == 10u && !strncmp((const char *)&w[r + 1], "SPV_KHR_compute_shader_derivatives", (len - 1u) * 4u)));
        if (!drop) {
            if (o != r) memmove(&w[o], &w[r], (size_t)len * 4u);
            o += len;
        }
        r += len;
    }
    if (seen != uses || (depth_inverted && flipped != 8u)) return 0u;
    return o;
}

// Keeps infinite colours out of the network and of its history. Every colour goes through a logarithm on its way in (the game's
// in 0000 and 0013, the history's in 0000, the measuring pass in 0010). An infinite one, from a game's float target that a bright
// light has overflowed, would be infinite in the history ever after: the history is weighed against the new picture, and no weight
// makes it finite again. The output has 64000 there then, and the game's bloom spreads that over the screen (RoboCop, red lights).
// So what has no finite logarithm gets that of the brightest colour the network was made for, 1 in its own scale; in the measuring
// pass the logarithm of 1. What is not a number stays in the colours: the shaders turn it into 0 themselves.
// Returns a new shader (to be freed) and its length, or null: the shader is not as expected, or there is no memory.
static uint32_t *l4_finite_logs(const uint32_t *w, size_t n, size_t *out_words) {
    enum { OP_EXT_IMPORT = 11, OP_EXT_INST = 12, OP_BOOL = 20, OP_FLOAT = 22, OP_VECTOR = 23, OP_FUNCTION = 54, OP_SELECT = 169,
           OP_LESS = 184, OP_LESS_OR_NAN = 185, GLSL_LOG = 28 };
    uint32_t set = 0u, f = 0u, v3 = 0u, b = 0u, b3 = 0u, logs = 0u;
    for (size_t r = 5u; r < n; r += w[r] >> 16) {
        const uint32_t op = w[r] & 0xffffu, len = w[r] >> 16;
        if (len == 0u || r + len > n) return NULL;
        if (op == OP_EXT_IMPORT && !strncmp((const char *)&w[r + 2], "GLSL.std.450", (len - 2u) * 4u)) set = w[r + 1];
        if (op == OP_FLOAT && w[r + 2] == 32u) f = w[r + 1];
        if (op == OP_BOOL) b = w[r + 1];
        if (op == OP_VECTOR && w[r + 3] == 3u && f && w[r + 2] == f) v3 = w[r + 1];
        if (op == OP_VECTOR && w[r + 3] == 3u && b && w[r + 2] == b) b3 = w[r + 1];
        if (op == OP_EXT_INST && w[r + 3] == set && w[r + 4] == GLSL_LOG) {
            if (len != 6u || !(w[r + 1] == f ? b : w[r + 1] == v3 ? b3 : 0u)) return NULL;
            logs++;
        }
    }
    uint32_t *o = (uint32_t *)malloc((n + 24u + logs * 11u) * 4u);
    if (!o) return NULL;
    uint32_t id = w[3];
    const uint32_t most = id++, big = id++, one = id++, most3 = id++, big3 = id++;
    size_t at = 5u;
    int constants = 0;
    memcpy(o, w, 5u * 4u);
#define L4_OP(op, ...) do { const uint32_t a_[] = {__VA_ARGS__}; const uint32_t c_ = (uint32_t)(sizeof a_ / 4u); \
                            o[at] = (c_ + 1u) << 16 | (op); memcpy(&o[at + 1u], a_, sizeof a_); at += c_ + 1u; } while (0)
    for (size_t r = 5u, len; r < n; r += len) {
        const uint32_t op = w[r] & 0xffffu;
        len = w[r] >> 16;
        if (op == OP_FUNCTION && !constants && logs) {
            const float fm = 40.0f, fb = 8.51788044f;  // the shaders' own scale: a logarithm of this is 1
            uint32_t um, ub;
            memcpy(&um, &fm, 4u);
            memcpy(&ub, &fb, 4u);
            L4_OP(43u, f, most, um);
            L4_OP(43u, f, big, ub);
            L4_OP(43u, f, one, 0u);
            if (v3 && b3) {
                L4_OP(44u, v3, most3, most, most, most);
                L4_OP(44u, v3, big3, big, big, big);
            }
            constants = 1;
        }
        memcpy(&o[at], &w[r], len * 4u);
        if (op == OP_EXT_INST && w[r + 3] == set && w[r + 4] == GLSL_LOG) {
            const int vec = w[r + 1] == v3;
            const uint32_t raw = id++, fine = id++;
            o[at + 2u] = raw;
            at += len;
            L4_OP(vec ? OP_LESS_OR_NAN : OP_LESS, vec ? b3 : b, fine, raw, vec ? most3 : most);
            L4_OP(OP_SELECT, w[r + 1], w[r + 2], fine, raw, vec ? big3 : one);
        } else {
            at += len;
        }
    }
#undef L4_OP
    o[3] = id;
    *out_words = at;
    return o;
}

// l4_patch_spirv for a network description of the NPU: its tensors' sizes, and the edges its first and last operation cut off and add.
static int l4_patch_wpack(uint8_t *p, size_t sz, const L4Size *z) {
    const L4Size full = l4_size_of(1920u, 1080u);
    const uint32_t hs[5][2] = {{full.nh + 2u, z->nh + 2u}, {full.nh, z->nh}, {full.hh, z->hh}, {full.hh + 2u, z->hh + 2u}, {full.nh + 1u, z->nh + 1u}};
    const uint32_t ws[5][2] = {{full.nw + 2u, z->nw + 2u}, {full.nw, z->nw}, {full.hw, z->hw}, {full.hw + 2u, z->hw + 2u}, {full.nw + 1u, z->nw + 1u}};
    WlWpkHeader hd;
    if (sz < sizeof hd + WL_FSR4_PASS0_WB_BYTES) return 0;
    memcpy(&hd, p, sizeof hd);
    size_t off = sizeof hd + WL_FSR4_PASS0_WB_BYTES;
    if (hd.magic != WPK_MAGIC || off + (size_t)hd.num_tensors * sizeof(WlWpkTensor) + (size_t)hd.num_ops * sizeof(WlWpkOp) > sz) return 0;
#define L4_RESIZE(v, map, count) do { int ok_ = 0; for (int i_ = 0; i_ < (count) && !ok_; i_++) if ((v) == (map)[i_][0]) { (v) = (map)[i_][1]; ok_ = 1; } if (!ok_) return 0; } while (0)
    L4_RESIZE(hd.in_h, hs, 1); L4_RESIZE(hd.in_w, ws, 1); L4_RESIZE(hd.out_h, hs, 1); L4_RESIZE(hd.out_w, ws, 1);
    memcpy(p, &hd, sizeof hd);
    for (uint32_t i = 0; i < hd.num_tensors; i++, off += sizeof(WlWpkTensor)) {
        WlWpkTensor td;
        memcpy(&td, p + off, sizeof td);
        if (td.kind == WPK_TK_STATIC_U8 || td.kind == WPK_TK_STATIC_S8 || td.kind == WPK_TK_STATIC_S32) continue;
        if (td.rank != 4u) return 0;
        uint32_t th = td.dims[1], tw = td.dims[2];
        L4_RESIZE(th, hs, 4); L4_RESIZE(tw, ws, 4);
        td.dims[1] = th; td.dims[2] = tw;
        memcpy(p + off, &td, sizeof td);
    }
    for (uint32_t i = 0; i < hd.num_ops; i++, off += sizeof(WlWpkOp)) {
        WlWpkOp od;
        memcpy(&od, p + off, sizeof od);
        if (od.op_type != WPK_OP_SLICE_HW) continue;
        uint32_t eh = od.p1, ew = od.p3;
        L4_RESIZE(eh, hs, 5); L4_RESIZE(ew, ws, 5);
        od.p1 = eh; od.p3 = ew;
        memcpy(p + off, &od, sizeof od);
    }
#undef L4_RESIZE
    return 1;
}

static const L4PassDesc kL4Passes[L4_PASSES] = {
    // 0: Aux SPD exposure
    { "0010.spv", "main", 0u, 256u, 32u, 6u,
      {{320u,0u},{0u,2u},{128u,3u},{129u,3u},{130u,3u},{256u,6u}} },
    // 1: Prepass (writes scratch +0 = 962x542x16 int8)
    { "0000.spv", "fsr4_model_v07_fp8_no_scale_prepass", K_ROW_HI | K_PLANE_HI, 257u, 104u, 11u,
      {{320u,0u},{0u,2u},{1u,2u},{2u,2u},{3u,2u},{4u,2u},{17u,2u},{21u,7u},{131u,3u},{141u,7u},{257u,6u}} },
    // 2: pass0_post (halo zero pad)
    { "0001.spv", "fsr4_model_v07_fp8_no_scale_pass0_post", K_NW1 | K_NH1 | K_ROW_HI | K_PLANE_HI, 256u, 144u, 3u,
      {{320u,0u},{141u,7u},{256u,6u}} },
    // 3: pass1 (Block 1: 960x540x16 -> skip r + down 480x270x32)
    { "0002.spv", "fsr4_model_v07_fp8_no_scale_pass1", K_NW | K_NH | K_NW2 | K_PLANE_HI_Q | K_ROW_LO | K_HALF | K_OUT, 257u, 0u, 3u,
      {{320u,0u},{21u,7u},{141u,7u}} },
    // 4: pass1_post A
    { "0003.spv", "fsr4_model_v07_fp8_no_scale_pass1_post", K_NW1 | K_NH1 | K_ROW_HI | K_PLANE_HI, 256u, 144u, 3u,
      {{320u,0u},{141u,7u},{256u,6u}} },
    // 5: pass1_post B
    { "0004.spv", "fsr4_model_v07_fp8_no_scale_pass1_post", K_HW1 | K_HH1 | K_ROW_LO | K_HALF | K_FULL_LO | K_OUT, 256u, 144u, 3u,
      {{320u,0u},{141u,7u},{256u,6u}} },
    // 6: pass2 (Block 2: 480x270x32 -> 480x270x32)
    { "0005.spv", "fsr4_model_v07_fp8_no_scale_pass2", K_HW | K_HH | K_HW2 | K_OUT_Q | K_OUT_LO_Q | K_ROW_LO | K_HALF | K_HALF_4 | K_HALF_8 | K_HALF_12, 256u, 144u, 4u,
      {{320u,0u},{21u,7u},{141u,7u},{256u,6u}} },
    // 7: pass2_post
    { "0006.spv", "fsr4_model_v07_fp8_no_scale_pass2_post", K_HW1 | K_HH1 | K_ROW_LO | K_HALF | K_FULL_LO, 256u, 144u, 3u,
      {{320u,0u},{141u,7u},{256u,6u}} },
    // 8: pass3 (Block 3: 480x270x32 -> upsample 2x + skip r -> 960x540x16 at +16684928)
    { "0007.spv", "fsr4_model_v07_fp8_no_scale_pass3", K_HW | K_HH | K_HW2 | K_HALF_Q | K_NW | K_NH | K_NW2 | K_PLANE_HI_Q | K_ROW_HI | K_OUT, 256u, 144u, 4u,
      {{320u,0u},{21u,7u},{141u,7u},{256u,6u}} },
    // 9: pass3_post
    { "0008.spv", "fsr4_model_v07_fp8_no_scale_pass3_post", K_NW1 | K_NH1 | K_ROW_HI | K_PLANE_HI | K_OUT, 256u, 144u, 3u,
      {{320u,0u},{141u,7u},{256u,6u}} },
    // 10: K1 Postpass (960x540x16 -> feature plane at scratch +0), followed by K2 (0013.spv)
    { "0009.spv", "fsr4_model_v07_fp8_no_scale_postpass", K_ROW_HI | K_OUT | K_PLANE_HI | K_NW, 257u, 104u, 9u,
      {{320u,0u},{3u,2u},{9u,2u},{17u,2u},{129u,3u},{130u,3u},{134u,3u},{141u,7u},{257u,6u}} },
};

typedef struct {
    VkBuffer buf;
    VkDeviceMemory mem;
    uint8_t *mapped;
    VkDeviceSize size;
} L4Buf;

typedef struct {
    VkImage img;
    VkDeviceMemory mem;
    VkImageView view;
    VkFormat fmt;
    uint32_t w, h;
} L4Img;

struct WlFsr412Lite {
    WlVkDispatch vk;
    L4Size z;
    uint32_t tensor_sizes[36];
    int depth_inverted;
    char dir[512];
    char power_mode[32];
    char fail_reason[64];
    int gpu_ready;
    int initialized;
    int need_reset;
    uint32_t mip_w, mip_h;

    VkDeviceSize ubo_stride;
    VkSampler sampler;
    VkDescriptorSetLayout dsl[L4_PASSES];
    VkPipelineLayout pl[L4_PASSES];
    VkPipeline pipe[L4_PASSES];
    VkPipeline pipe_k2;

    L4Img imgs[L4_IMG_COUNT];
    L4Buf scratch;
    L4Buf weights;
    L4Buf staging;
    L4Buf ubo;

    VkDescriptorPool dpool;
    VkDescriptorSet sets[L4_SLOTS][L4_PASSES];
    uint32_t slot_idx;

    float exposure_fill;  // what the exposure image was last cleared to; < 0 = not cleared
    float prev_exposure;
    float prev_jx, prev_jy;
    int have_prev_j;
    uint64_t dispatches;
    WlGpuTimer timer;

    // Passes 3..9 on the Hexagon NPU (prepared when that is first asked for)
    volatile int npu_init_state; // 0=not started, 1=compiling, 2=ready, -1=failed
    int npu_init_started;
    pthread_t npu_init_thr;
    wl_fsr4_qnn *npu_qnn;
    int npu_vk_bound;
    int npu_ahb_staging;
    char npu_fail_reason[64];

    // The scratch buffers the GPU and the NPU share
    VkDeviceMemory npu_ahb_mem;
    uint8_t *npu_ahb_mapped;
    VkBuffer npu_scratch_buf[2];
    int npu_scratch_inited;
    L4Buf npu_retire_buf;
    L4Img npu_color_copy[2];
    L4OptConsts npu_prev_c[2];
    int npu_slot_meta_valid[2];
    uint32_t npu_slot_rw[2], npu_slot_rh[2];

    // The NPU's picture comes a frame late and is moved to the current one (late_picture.comp)
    VkDescriptorSetLayout late_dsl;
    VkPipelineLayout late_pl;
    VkPipeline late_pipe;  // null: the picture is shown where it was
    VkDescriptorSet late_sets[L4_SLOTS];
    L4Img npu_late;        // the picture, before it is moved
    L4Img npu_scene[2];    // of each slot's frame, in render size: its depth (1 near, 0 far) and its vectors
    int npu_scene_valid[2];
    int late_said;

    // One event for each frame, in a ring: the worker sets it, the next frame waits for it on the GPU, and it is reset here
    // when its turn comes again, long after. (The original had one for each of the two slots, reset by the GPU in the frame
    // itself: a frame that reached the GPU after the worker had given up waiting for it took the worker's answer back, and
    // the GPU waited for ever in the next one.)
    VkEvent ev_done[L4_EVENTS];
    uint32_t npu_seq;       // of the last frame given to the worker
    uint32_t npu_failed;    // runs of the network that failed in a row
    pthread_mutex_t npu_mu;
    pthread_cond_t npu_cv;
    pthread_t npu_thr;
    int npu_thr_started;
    volatile int npu_stop;
    int npu_q_slot[L4_NPU_QUEUE];
    uint32_t npu_q_seq[L4_NPU_QUEUE];
    uint32_t npu_q_head;
    uint32_t npu_q_tail;
    uint32_t last_htp_us;

    struct { L4Img img; uint64_t at; } graves[L4_GRAVES];  // images the GPU may still read, and since which dispatch
};

static uint32_t l4_find_mem(const WlVkDispatch *vk, uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties mp;
    vk->GetPhysicalDeviceMemoryProperties(vk->phys_dev, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    }
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        if (bits & (1u << i)) return i;
    }
    return UINT32_MAX;
}

static int l4_make_buf(const WlVkDispatch *vk, L4Buf *b, VkDeviceSize sz,
                       VkBufferUsageFlags usage, int host) {
    memset(b, 0, sizeof *b);
    b->size = sz;
    VkBufferCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = sz, .usage = usage, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    if (vk->CreateBuffer(vk->device, &ci, NULL, &b->buf) != VK_SUCCESS) return 0;
    VkMemoryRequirements mr;
    vk->GetBufferMemoryRequirements(vk->device, b->buf, &mr);
    VkMemoryPropertyFlags want = host ? (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
                                      : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    uint32_t mt = l4_find_mem(vk, mr.memoryTypeBits, want);
    if (mt == UINT32_MAX) return 0;
    VkMemoryAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = mr.size, .memoryTypeIndex = mt,
    };
    if (vk->AllocateMemory(vk->device, &ai, NULL, &b->mem) != VK_SUCCESS) return 0;
    if (vk->BindBufferMemory(vk->device, b->buf, b->mem, 0) != VK_SUCCESS) return 0;
    if (host) {
        void *p = NULL;
        if (vk->MapMemory(vk->device, b->mem, 0, sz, 0, &p) != VK_SUCCESS || !p) return 0;
        b->mapped = (uint8_t *)p;
    }
    return 1;
}

static void l4_free_buf(const WlVkDispatch *vk, L4Buf *b) {
    if (b->mapped && b->mem) vk->UnmapMemory(vk->device, b->mem);
    if (b->buf) vk->DestroyBuffer(vk->device, b->buf, NULL);
    if (b->mem) vk->FreeMemory(vk->device, b->mem, NULL);
    memset(b, 0, sizeof *b);
}

static int l4_make_img(const WlVkDispatch *vk, L4Img *im, uint32_t w, uint32_t h,
                       VkFormat fmt, VkImageUsageFlags usage) {
    memset(im, 0, sizeof *im);
    im->w = w; im->h = h; im->fmt = fmt;
    VkImageCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D, .format = fmt, .extent = {w, h, 1},
        .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    if (vk->CreateImage(vk->device, &ci, NULL, &im->img) != VK_SUCCESS) return 0;
    VkMemoryRequirements mr;
    vk->GetImageMemoryRequirements(vk->device, im->img, &mr);
    uint32_t mt = l4_find_mem(vk, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == UINT32_MAX) return 0;
    VkMemoryAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = mr.size, .memoryTypeIndex = mt,
    };
    if (vk->AllocateMemory(vk->device, &ai, NULL, &im->mem) != VK_SUCCESS) return 0;
    if (vk->BindImageMemory(vk->device, im->img, im->mem, 0) != VK_SUCCESS) return 0;
    VkImageViewCreateInfo vci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = im->img, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fmt,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    if (vk->CreateImageView(vk->device, &vci, NULL, &im->view) != VK_SUCCESS) return 0;
    return 1;
}

static void l4_free_img(const WlVkDispatch *vk, L4Img *im) {
    if (im->view) vk->DestroyImageView(vk->device, im->view, NULL);
    if (im->img) vk->DestroyImage(vk->device, im->img, NULL);
    if (im->mem) vk->FreeMemory(vk->device, im->mem, NULL);
    memset(im, 0, sizeof *im);
}

static void l4_img_bar_asp(const WlVkDispatch *vk, VkCommandBuffer cb, VkImage img,
                           VkImageAspectFlags asp, VkImageLayout oldL, VkImageLayout newL,
                           VkPipelineStageFlags srcS, VkPipelineStageFlags dstS,
                           VkAccessFlags srcA, VkAccessFlags dstA) {
    VkImageMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = srcA, .dstAccessMask = dstA,
        .oldLayout = oldL, .newLayout = newL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img,
        .subresourceRange = { asp, 0, 1, 0, 1 },
    };
    vk->CmdPipelineBarrier(cb, srcS, dstS, 0, 0, NULL, 0, NULL, 1, &b);
}

static void l4_mem_bar(const WlVkDispatch *vk, VkCommandBuffer cb,
                       VkPipelineStageFlags srcS, VkPipelineStageFlags dstS,
                       VkAccessFlags srcA, VkAccessFlags dstA) {
    VkMemoryBarrier mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = srcA, .dstAccessMask = dstA,
    };
    vk->CmdPipelineBarrier(cb, srcS, dstS, 0, 1, &mb, 0, NULL, 0, NULL);
}

static VkImageAspectFlags l4_depth_aspect(VkFormat fmt) {
    switch (fmt) {
        case VK_FORMAT_D16_UNORM_S8_UINT:
        case VK_FORMAT_D24_UNORM_S8_UINT:
        case VK_FORMAT_D32_SFLOAT_S8_UINT:
            return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
        case VK_FORMAT_D16_UNORM:
        case VK_FORMAT_X8_D24_UNORM_PACK32:
        case VK_FORMAT_D32_SFLOAT:
            return VK_IMAGE_ASPECT_DEPTH_BIT;
        default:
            return VK_IMAGE_ASPECT_COLOR_BIT;
    }
}

// An image the GPU may still read is destroyed sixteen dispatches later.
static void l4_bury(WlFsr412Lite *c, L4Img *im) {
    if (!im->img) return;
    uint32_t to = 0u;
    for (uint32_t i = 0; i < L4_GRAVES; i++) {
        if (!c->graves[i].img.img) { to = i; break; }
        if (c->graves[i].at < c->graves[to].at) to = i;
    }
    l4_free_img(&c->vk, &c->graves[to].img);
    c->graves[to].img = *im;
    c->graves[to].at = c->dispatches;
    memset(im, 0, sizeof *im);
}

static void l4_sweep_graves(WlFsr412Lite *c) {
    for (uint32_t i = 0; i < L4_GRAVES; i++) {
        if (c->graves[i].img.img && c->dispatches > c->graves[i].at + 16u) l4_free_img(&c->vk, &c->graves[i].img);
    }
}

static VkPipeline l4_load_pipe(const WlVkDispatch *vk, const char *file, const char *entry, VkPipelineLayout layout,
                               uint32_t sizes, const L4Size *z, int depth_inverted) {
    size_t sz = 0;
    const void *data = mlr_fsr4l_data(file, &sz);
    uint32_t *code = data ? (uint32_t *)malloc(sz) : NULL;
    if (!code) return VK_NULL_HANDLE;
    memcpy(code, data, sz);
    size_t words = l4_patch_spirv(code, sz / 4u, sizes, z, depth_inverted, !vk->has_compute_derivs);
    uint32_t *finite = words ? l4_finite_logs(code, words, &words) : NULL;
    if (finite) {
        free(code);
        code = finite;
    }
    if (!finite) {
        free(code);
        L4_LOGE("%s is not the shader that was expected", file);
        return VK_NULL_HANDLE;
    }
    VkShaderModuleCreateInfo sc = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = words * 4u, .pCode = code,
    };
    VkShaderModule sm = VK_NULL_HANDLE;
    VkResult r = vk->CreateShaderModule(vk->device, &sc, NULL, &sm);
    free(code);
    if (r != VK_SUCCESS || !sm) {
        L4_LOGE("CreateShaderModule(%s) failed (%d)", file, r);
        return VK_NULL_HANDLE;
    }
    VkComputePipelineCreateInfo pc = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT,
            .module = sm, .pName = entry,
        },
        .layout = layout,
    };
    VkPipeline p = VK_NULL_HANDLE;
    r = vk->CreateComputePipelines(vk->device, vk->pipeline_cache, 1, &pc, NULL, &p);
    vk->DestroyShaderModule(vk->device, sm, NULL);
    if (r != VK_SUCCESS) {
        L4_LOGE("CreateComputePipelines(%s:%s) failed (%d)", file, entry, r);
        return VK_NULL_HANDLE;
    }
    return p;
}

// ---- The network on the NPU (passes 3..9), with a buffer both the GPU and the NPU see ----
static wl_fsr4_qnn *l4_open_graph(WlFsr412Lite *c, const char *name) {
    char file[64], cache[96];
    snprintf(file, sizeof file, "%s.wpack", name);
    snprintf(cache, sizeof cache, "%s_%ux%u", name, c->z.w, c->z.h);
    size_t sz = 0;
    const void *data = mlr_fsr4l_data(file, &sz);
    uint8_t *wpk = data ? (uint8_t *)malloc(sz) : NULL;
    if (!wpk) return NULL;
    memcpy(wpk, data, sz);
    wl_fsr4_qnn *q = NULL;
    if (l4_patch_wpack(wpk, sz, &c->z)) {
        const uint64_t in_offs[2]  = { 0u, c->z.slot_stride };
        const uint64_t out_offs[2] = { c->z.out_off, (uint64_t)c->z.slot_stride + c->z.out_off };
        q = wl_fsr4_qnn_init_wpack_layout(c->dir, wpk, sz, cache, name, c->power_mode, 2u * (size_t)c->z.slot_stride,
                                          in_offs, out_offs);
    } else {
        L4_LOGE("%s is not the network that was expected", file);
    }
    free(wpk);
    return q;
}

static void *l4_npu_init_worker(void *arg) {
    WlFsr412Lite *c = (WlFsr412Lite *)arg;
    // The graph in signed bytes needs no conversions; some versions take it only in unsigned ones.
    const char *used_graph = "signed";
    wl_fsr4_qnn *q = l4_open_graph(c, "fsr412_lite_zc_s8");
    if (!q && !c->npu_stop) {
        L4_LOGW("the NPU does not take the signed network (%s): trying the unsigned one", wl_fsr4_qnn_last_error());
        used_graph = "unsigned";
        q = l4_open_graph(c, "fsr412_lite_zc_i8");
    }
    if (!q) {
        snprintf(c->npu_fail_reason, sizeof c->npu_fail_reason, "%s", wl_fsr4_qnn_last_error());
        L4_LOGW("the network does not run on the NPU (%s): it stays on the GPU", c->npu_fail_reason);
        __atomic_store_n(&c->npu_init_state, -1, __ATOMIC_RELEASE);
        return NULL;
    }
    c->npu_qnn = q;
    __atomic_store_n(&c->npu_init_state, 2, __ATOMIC_RELEASE);
    L4_LOGI("the network is ready on the NPU (%s bytes, %ux%u)", used_graph, c->z.w, c->z.h);
    return NULL;
}

static const char *l4_htp_gear_mode(int gear, const char *base_mode) {
    if (gear <= 0) return "async_eco";
    if (gear == 1) return "async_mid";
    return (base_mode && *base_mode) ? base_mode : "balanced";
}

static void *l4_npu_exec_worker(void *arg) {
    WlFsr412Lite *c = (WlFsr412Lite *)arg;
    wl_fsr4_pin_worker_non_prime("fsr412_lite_npu");

    const int is_burst_override = (strcmp(c->power_mode, "burst") == 0);
    int htp_gear = is_burst_override ? 2 : 0; // Async starts in async_eco (0 -> async_mid -> balanced)
    int htp_is_idle = 1;  // the first frame sets its power mode
    double ema_frame_ms = 22.0;
    double ema_htp_ms = 0.0;
    int high_pressure_frames = 0;
    int low_pressure_frames = 0;
    int64_t last_dispatch_ns = 0;

    for (;;) {
        pthread_mutex_lock(&c->npu_mu);
        while (c->npu_q_head == c->npu_q_tail && !c->npu_stop) {
            if (!htp_is_idle && c->npu_qnn) {
                struct timespec dl;
                clock_gettime(CLOCK_REALTIME, &dl);
                dl.tv_nsec += 500000000L; // 500 ms idle drop-off -> release HTP/Bus/HMX vote
                if (dl.tv_nsec >= 1000000000L) { dl.tv_sec++; dl.tv_nsec -= 1000000000L; }
                int wrc = pthread_cond_timedwait(&c->npu_cv, &c->npu_mu, &dl);
                if (wrc == ETIMEDOUT && c->npu_q_head == c->npu_q_tail && !c->npu_stop) {
                    pthread_mutex_unlock(&c->npu_mu);
                    wl_fsr4_qnn_set_power_mode("idle");
                    htp_is_idle = 1;
                    pthread_mutex_lock(&c->npu_mu);
                }
            } else {
                pthread_cond_wait(&c->npu_cv, &c->npu_mu);
            }
        }
        if (c->npu_stop) {
            pthread_mutex_unlock(&c->npu_mu);
            break;
        }
        uint32_t qi = c->npu_q_head % L4_NPU_QUEUE;
        int slot = c->npu_q_slot[qi];
        uint32_t seq = c->npu_q_seq[qi];
        c->npu_q_head++;
        pthread_mutex_unlock(&c->npu_mu);

        if (c->npu_qnn && htp_is_idle) {
            wl_fsr4_qnn_set_power_mode(l4_htp_gear_mode(htp_gear, c->power_mode));
            htp_is_idle = 0;
            last_dispatch_ns = 0;
        }

        // The prepass of this frame writes the network's input on the GPU, which then puts the frame's number into npu_retire_buf.
        // A frame the game never sends to the GPU must not hold the next one, which waits for this one's event: that one says
        // in the third word that it is there, and in the GPU's order this one would have come before it. 1.5 s at most.
        int gpu_ready = 0;
        {
            volatile uint32_t *rp = (volatile uint32_t *)c->npu_retire_buf.mapped;
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            const int64_t until = (int64_t)now.tv_sec * 1000000000LL + now.tv_nsec + 1500000000LL;
            for (int iter = 0; !c->npu_stop; iter++) {
                const int next_came = (int32_t)(__atomic_load_n(&rp[2], __ATOMIC_ACQUIRE) - (seq + 1u)) >= 0;
                if (__atomic_load_n(&rp[slot], __ATOMIC_ACQUIRE) == seq) { gpu_ready = 1; break; }
                if (next_came) break;
                clock_gettime(CLOCK_MONOTONIC, &now);
                if ((int64_t)now.tv_sec * 1000000000LL + now.tv_nsec >= until) break;
                struct timespec ts = { 0, (iter == 0) ? 1000000L : 250000L };
                clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, NULL);
            }
            if (!gpu_ready && !c->npu_stop) L4_LOGW("frame %u did not reach the GPU: it goes without the network", seq);
        }

        if (gpu_ready && c->npu_qnn) {
            const uint64_t off_in  = (uint64_t)slot * c->z.slot_stride;
            const uint64_t off_out = off_in + c->z.out_off;
            if (c->npu_ahb_staging && c->npu_ahb_mapped) {
                uint8_t *qptr = (uint8_t *)wl_fsr4_qnn_mapped(c->npu_qnn);
                if (qptr) memcpy(qptr + off_in, c->npu_ahb_mapped + off_in, c->z.plane_hi);
            }
            double ms = 0.0;
            if (wl_fsr4_qnn_exec_offsets_zc(c->npu_qnn, slot,
                                            off_in, c->z.plane_hi,
                                            off_out, c->z.plane_hi,
                                            !c->npu_ahb_staging, &ms)) {
                c->npu_failed = 0u;
                c->last_htp_us = (uint32_t)(ms * 1000.0 + 0.5);
                if (c->npu_ahb_staging && c->npu_ahb_mapped) {
                    uint8_t *qptr = (uint8_t *)wl_fsr4_qnn_mapped(c->npu_qnn);
                    if (qptr) memcpy(c->npu_ahb_mapped + off_out, qptr + off_out, c->z.plane_hi);
                }

                // Closed-loop adaptive HTP gear shifting in Async mode (zero FPS loss, lowest voltage rail)
                struct timespec ts_now;
                clock_gettime(CLOCK_MONOTONIC, &ts_now);
                int64_t now_ns = (int64_t)ts_now.tv_sec * 1000000000LL + (int64_t)ts_now.tv_nsec;
                if (last_dispatch_ns > 0) {
                    double dt_ms = (double)(now_ns - last_dispatch_ns) * 1e-6;
                    if (dt_ms >= 4.0 && dt_ms <= 250.0) {
                        ema_frame_ms = 0.85 * ema_frame_ms + 0.15 * dt_ms;
                    }
                }
                last_dispatch_ns = now_ns;
                ema_htp_ms = (ema_htp_ms <= 0.0) ? ms : (0.80 * ema_htp_ms + 0.20 * ms);

                if (!is_burst_override) {
                    if (ema_htp_ms > 0.68 * ema_frame_ms) {
                        high_pressure_frames++;
                        low_pressure_frames = 0;
                        if (high_pressure_frames >= 10 && htp_gear < 2) {
                            htp_gear++;
                            high_pressure_frames = 0;
                            const char *next_mode = l4_htp_gear_mode(htp_gear, c->power_mode);
                            L4_LOGI("Async HTP upshift -> '%s' (ema_htp=%.2fms > 68%% of frame=%.2fms)",
                                    next_mode, ema_htp_ms, ema_frame_ms);
                            wl_fsr4_qnn_set_power_mode(next_mode);
                        }
                    } else if (ema_htp_ms < 0.42 * ema_frame_ms) {
                        low_pressure_frames++;
                        high_pressure_frames = 0;
                        if (low_pressure_frames >= 60 && htp_gear > 0) {
                            htp_gear--;
                            low_pressure_frames = 0;
                            const char *next_mode = l4_htp_gear_mode(htp_gear, c->power_mode);
                            L4_LOGI("Async HTP downshift -> '%s' (ema_htp=%.2fms < 42%% of frame=%.2fms)",
                                    next_mode, ema_htp_ms, ema_frame_ms);
                            wl_fsr4_qnn_set_power_mode(next_mode);
                        }
                    } else {
                        high_pressure_frames = 0;
                        low_pressure_frames = 0;
                    }
                }
            } else if (++c->npu_failed >= 3u) {
                snprintf(c->npu_fail_reason, sizeof c->npu_fail_reason, "three runs failed");
                L4_LOGW("three runs of the network on the NPU failed: it goes back to the GPU");
                __atomic_store_n(&c->npu_init_state, -1, __ATOMIC_RELEASE);
            }
        }

        // Always, or the GPU would wait in the next frame for ever.
        c->vk.SetEvent(c->vk.device, c->ev_done[seq % L4_EVENTS]);
    }
    return NULL;
}

static void l4_free_npu_scratch(WlFsr412Lite *c) {
    const WlVkDispatch *vk = &c->vk;
    if (c->npu_ahb_mapped && c->npu_ahb_mem) {
        vk->UnmapMemory(vk->device, c->npu_ahb_mem);
        c->npu_ahb_mapped = NULL;
    }
    for (int s = 0; s < 2; s++) {
        if (c->npu_scratch_buf[s]) {
            vk->DestroyBuffer(vk->device, c->npu_scratch_buf[s], NULL);
            c->npu_scratch_buf[s] = VK_NULL_HANDLE;
        }
    }
    if (c->npu_ahb_mem) {
        vk->FreeMemory(vk->device, c->npu_ahb_mem, NULL);
        c->npu_ahb_mem = VK_NULL_HANDLE;
    }
    c->npu_scratch_inited = 0;
}

static int l4_bind_npu_vk(WlFsr412Lite *c) {
    if (c->npu_vk_bound) return 1;
    const WlVkDispatch *vk = &c->vk;
    const VkDeviceSize slot_sz = c->z.slot_stride;
    const VkDeviceSize ahb_sz  = 2u * (VkDeviceSize)c->z.slot_stride;
    const VkBufferUsageFlags busage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;

    // Bind npu_scratch_buf[0] (+0) and npu_scratch_buf[1] (+slot_stride) directly onto
    // QNN's zero-copy AHardwareBuffer so 0000.spv writes and 0009.spv reads HTP memory directly!
    int imported = 0;
    struct AHardwareBuffer *ahb = c->npu_qnn ? (struct AHardwareBuffer *)wl_fsr4_qnn_ahb(c->npu_qnn) : NULL;
    if (ahb && vk->has_ext_ahb && vk->GetAndroidHardwareBufferPropertiesANDROID) {
        VkExternalMemoryBufferCreateInfo emci = {
            .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
            .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID,
        };
        VkBufferCreateInfo bci = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .pNext = &emci, .size = slot_sz, .usage = busage,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        };
        if (vk->CreateBuffer(vk->device, &bci, NULL, &c->npu_scratch_buf[0]) == VK_SUCCESS &&
            vk->CreateBuffer(vk->device, &bci, NULL, &c->npu_scratch_buf[1]) == VK_SUCCESS) {
            VkMemoryRequirements mr;
            vk->GetBufferMemoryRequirements(vk->device, c->npu_scratch_buf[0], &mr);
            VkAndroidHardwareBufferPropertiesANDROID ahbp = {
                .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID
            };
            if (vk->GetAndroidHardwareBufferPropertiesANDROID(vk->device, ahb, &ahbp) == VK_SUCCESS &&
                mr.alignment > 0 && (slot_sz % mr.alignment) == 0 &&
                mr.size <= slot_sz && ahbp.allocationSize >= ahb_sz) {
                uint32_t mt = l4_find_mem(vk, ahbp.memoryTypeBits & mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
                if (mt == UINT32_MAX) mt = l4_find_mem(vk, ahbp.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
                if (mt != UINT32_MAX) {
                    VkImportAndroidHardwareBufferInfoANDROID imp = {
                        .sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID,
                        .buffer = ahb,
                    };
                    VkMemoryAllocateInfo mai = {
                        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                        .pNext = &imp, .allocationSize = ahbp.allocationSize, .memoryTypeIndex = mt,
                    };
                    if (vk->AllocateMemory(vk->device, &mai, NULL, &c->npu_ahb_mem) == VK_SUCCESS &&
                        vk->BindBufferMemory(vk->device, c->npu_scratch_buf[0], c->npu_ahb_mem, 0u) == VK_SUCCESS &&
                        vk->BindBufferMemory(vk->device, c->npu_scratch_buf[1], c->npu_ahb_mem, slot_sz) == VK_SUCCESS) {
                        c->npu_ahb_staging = 0;
                        imported = 1;
                        L4_LOGI("FSR 4.1.2 Lite NPU: ZERO-COPY AHB scratch[0..1] bound (%llu B, stride=%llu B)",
                                (unsigned long long)ahb_sz, (unsigned long long)slot_sz);
                    }
                }
            }
            if (!imported) l4_free_npu_scratch(c);
        } else {
            l4_free_npu_scratch(c);
        }
    }
    if (!imported) {
        VkBufferCreateInfo bci = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size = slot_sz, .usage = busage, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        };
        if (vk->CreateBuffer(vk->device, &bci, NULL, &c->npu_scratch_buf[0]) != VK_SUCCESS ||
            vk->CreateBuffer(vk->device, &bci, NULL, &c->npu_scratch_buf[1]) != VK_SUCCESS) {
            l4_free_npu_scratch(c);
            return 0;
        }
        VkMemoryRequirements mr;
        vk->GetBufferMemoryRequirements(vk->device, c->npu_scratch_buf[0], &mr);
        uint32_t mt = l4_find_mem(vk, mr.memoryTypeBits,
                                  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (mt == UINT32_MAX || mr.size > slot_sz || (mr.alignment > 0 && (slot_sz % mr.alignment) != 0)) {
            l4_free_npu_scratch(c);
            return 0;
        }
        VkMemoryAllocateInfo mai = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = ahb_sz, .memoryTypeIndex = mt,
        };
        void *mp = NULL;
        if (vk->AllocateMemory(vk->device, &mai, NULL, &c->npu_ahb_mem) != VK_SUCCESS ||
            vk->BindBufferMemory(vk->device, c->npu_scratch_buf[0], c->npu_ahb_mem, 0u) != VK_SUCCESS ||
            vk->BindBufferMemory(vk->device, c->npu_scratch_buf[1], c->npu_ahb_mem, slot_sz) != VK_SUCCESS ||
            vk->MapMemory(vk->device, c->npu_ahb_mem, 0u, ahb_sz, 0u, &mp) != VK_SUCCESS || !mp) {
            l4_free_npu_scratch(c);
            return 0;
        }
        c->npu_ahb_mapped = (uint8_t *)mp;
        c->npu_ahb_staging = 1;
        L4_LOGI("FSR 4.1.2 Lite NPU: host-coherent scratch[0..1] bound (%llu B, 0 pack/unpack)",
                (unsigned long long)ahb_sz);
    }

    if (!l4_make_buf(vk, &c->npu_retire_buf, 64u, VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 1)) {
        l4_free_npu_scratch(c);
        return 0;
    }
    memset(c->npu_retire_buf.mapped, 0, 64u);

    VkEventCreateInfo eci = { .sType = VK_STRUCTURE_TYPE_EVENT_CREATE_INFO };
    for (uint32_t s = 0; s < L4_EVENTS; s++) {
        if (!c->ev_done[s] && vk->CreateEvent(vk->device, &eci, NULL, &c->ev_done[s]) != VK_SUCCESS) return 0;
    }

    if (!c->npu_thr_started) {
        if (pthread_create(&c->npu_thr, NULL, l4_npu_exec_worker, c) != 0) return 0;
        c->npu_thr_started = 1;
    }

    c->npu_vk_bound = 1;
    return 1;
}

// The pass that moves the NPU's late picture. Without it (a driver that refuses it) the picture is shown as it comes.
static void l4_make_late(WlFsr412Lite *c) {
    const WlVkDispatch *vk = &c->vk;
    VkDescriptorSetLayoutBinding bs[L4_LATE_BINDINGS];
    memset(bs, 0, sizeof bs);
    for (uint32_t k = 0; k < L4_LATE_BINDINGS; k++) {
        bs[k].binding = k;
        bs[k].descriptorType = k == 0u ? VK_DESCRIPTOR_TYPE_SAMPLER : k < 6u ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE
                               : k < 8u ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        bs[k].descriptorCount = 1u;
        bs[k].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        if (k == 0u) bs[k].pImmutableSamplers = &c->sampler;
    }
    VkDescriptorSetLayoutCreateInfo dlci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = L4_LATE_BINDINGS, .pBindings = bs,
    };
    if (vk->CreateDescriptorSetLayout(vk->device, &dlci, NULL, &c->late_dsl) == VK_SUCCESS) {
        VkPipelineLayoutCreateInfo plci = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1u, .pSetLayouts = &c->late_dsl,
        };
        if (vk->CreatePipelineLayout(vk->device, &plci, NULL, &c->late_pl) == VK_SUCCESS) {
            c->late_pipe = l4_load_pipe(vk, "late_picture.spv", "main", c->late_pl, 0u, &c->z, 0);
        }
    }
    if (!c->late_pipe) L4_LOGW("no pass to move the NPU's picture: it is shown a frame late");
}

WlFsr412Lite *wl_fsr412_lite_create(const WlVkDispatch *vk, uint32_t out_w, uint32_t out_h, int depth_inverted,
                                    const char *npu_dir, const char *power_mode) {
    if (!vk || !vk->device || out_w < 320u || out_h < 180u) return NULL;
    WlFsr412Lite *c = (WlFsr412Lite *)calloc(1, sizeof *c);
    if (!c) return NULL;
    c->vk = *vk;
    c->z = l4_size_of(out_w, out_h);
    c->depth_inverted = depth_inverted ? 1 : 0;
    {
        const uint32_t sides[9][2] = {{c->z.nw, c->z.nh}, {c->z.w, c->z.h}, {c->z.nw, c->z.nh}, {c->z.hw, c->z.hh}, {c->z.hw, c->z.hh},
                                      {c->z.nw, c->z.nh}, {c->z.w, c->z.h}, {c->z.w, c->z.h}, {c->z.w, c->z.h}};
        for (int i = 0; i < 9; i++) { c->tensor_sizes[i * 4] = sides[i][0]; c->tensor_sizes[i * 4 + 1] = sides[i][1]; }
    }
    c->exposure_fill = -1.0f;
    snprintf(c->dir, sizeof c->dir, "%s", npu_dir ? npu_dir : "");
    snprintf(c->power_mode, sizeof c->power_mode, "%s", (power_mode && *power_mode) ? power_mode : "balanced");
    pthread_mutex_init(&c->npu_mu, NULL);
    pthread_cond_init(&c->npu_cv, NULL);
    wl_gpu_timer_init(&c->timer, vk);

    if (!vk->has_f16 || !vk->has_int_dot) {
        snprintf(c->fail_reason, sizeof c->fail_reason, "the driver has no %s", vk->has_f16 ? "integer dot products" : "16-bit floats in shaders");
        L4_LOGW("not possible: %s", c->fail_reason);
        return c;
    }
    size_t wsz = 0;
    const void *wdata = mlr_fsr4l_data("weights.bin", &wsz);
    if (!wdata || wsz != L4_WEIGHTS_BYTES) {
        snprintf(c->fail_reason, sizeof c->fail_reason, "missing_lite_weights");
        return c;
    }

    VkPhysicalDeviceProperties props;
    memset(&props, 0, sizeof props);
    if (vk->GetPhysicalDeviceProperties) vk->GetPhysicalDeviceProperties(vk->phys_dev, &props);
    VkDeviceSize align = props.limits.minUniformBufferOffsetAlignment ? props.limits.minUniformBufferOffsetAlignment : 256u;
    c->ubo_stride = ((256u + align - 1u) / align) * align;

    VkSamplerCreateInfo sci = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_LINEAR, .minFilter = VK_FILTER_LINEAR,
        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .maxLod = VK_LOD_CLAMP_NONE,
    };
    if (vk->CreateSampler(vk->device, &sci, NULL, &c->sampler) != VK_SUCCESS) {
        snprintf(c->fail_reason, sizeof c->fail_reason, "lite_sampler_fail");
        return c;
    }

    // Build all 11 descriptor set layouts, pipeline layouts, and pipelines + K2 (0013.spv)
    for (uint32_t i = 0; i < L4_PASSES; i++) {
        const L4PassDesc *pd = &kL4Passes[i];
        VkDescriptorSetLayoutBinding bs[12];
        memset(bs, 0, sizeof bs);
        for (uint32_t k = 0; k < pd->binding_count; k++) {
            bs[k].binding = pd->bindings[k].binding;
            bs[k].descriptorType = (VkDescriptorType)pd->bindings[k].type;
            bs[k].descriptorCount = 1u;
            bs[k].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
            if (bs[k].descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER) {
                bs[k].pImmutableSamplers = &c->sampler;
            }
        }
        VkDescriptorSetLayoutCreateInfo dlci = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .bindingCount = pd->binding_count, .pBindings = bs,
        };
        if (vk->CreateDescriptorSetLayout(vk->device, &dlci, NULL, &c->dsl[i]) != VK_SUCCESS) {
            snprintf(c->fail_reason, sizeof c->fail_reason, "lite_dsl_%u", i); return c;
        }
        VkPipelineLayoutCreateInfo plci = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .setLayoutCount = 1u, .pSetLayouts = &c->dsl[i],
        };
        if (vk->CreatePipelineLayout(vk->device, &plci, NULL, &c->pl[i]) != VK_SUCCESS) {
            snprintf(c->fail_reason, sizeof c->fail_reason, "lite_pl_%u", i); return c;
        }
        c->pipe[i] = l4_load_pipe(vk, pd->spv_file, pd->entry, c->pl[i], pd->sizes, &c->z, i == 1u && c->depth_inverted);
        if (!c->pipe[i]) {
            snprintf(c->fail_reason, sizeof c->fail_reason, "lite_pipe_%u", i); return c;
        }
    }
    c->pipe_k2 = l4_load_pipe(vk, "0013.spv", kL4Passes[10].entry, c->pl[10], K_NW, &c->z, 0);
    if (!c->pipe_k2) {
        snprintf(c->fail_reason, sizeof c->fail_reason, "lite_pipe_k2"); return c;
    }

    l4_make_late(c);

    // Internal GPU images
    const VkImageUsageFlags iu = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (!l4_make_img(vk, &c->imgs[L4_IMG_HISTORY],   c->z.w, c->z.h, VK_FORMAT_R16G16B16A16_SFLOAT, iu) ||
        !l4_make_img(vk, &c->imgs[L4_IMG_REPROJ],    c->z.w, c->z.h, VK_FORMAT_R16G16B16A16_SFLOAT, iu) ||
        !l4_make_img(vk, &c->imgs[L4_IMG_RECURRENT], c->z.w, c->z.h, VK_FORMAT_R8G8B8A8_UNORM, iu) ||
        !l4_make_img(vk, &c->imgs[L4_IMG_COUNTER],   1u, 1u, VK_FORMAT_R32_UINT, iu) ||
        !l4_make_img(vk, &c->imgs[L4_IMG_MIP],       (c->z.w + 15u) / 16u, (c->z.h + 15u) / 16u, VK_FORMAT_R32_SFLOAT, iu) ||
        !l4_make_img(vk, &c->imgs[L4_IMG_EXPOSURE],  2u, 1u, VK_FORMAT_R32_SFLOAT, iu | VK_IMAGE_USAGE_TRANSFER_SRC_BIT) ||
        !l4_make_img(vk, &c->imgs[L4_IMG_OUT],       c->z.w, c->z.h, VK_FORMAT_R16G16B16A16_SFLOAT, iu | VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) {
        snprintf(c->fail_reason, sizeof c->fail_reason, "lite_img_alloc"); return c;
    }
    c->mip_w = (c->z.w + 15u) / 16u;
    c->mip_h = (c->z.h + 15u) / 16u;

    // Scratch (25,027,392 B), weights (27,392 B), staging, and UBO ring
    if (!l4_make_buf(vk, &c->scratch, c->z.slot_stride, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, 0) ||
        !l4_make_buf(vk, &c->weights, L4_WEIGHTS_BYTES, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, 0) ||
        !l4_make_buf(vk, &c->staging, L4_WEIGHTS_BYTES, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, 1) ||
        !l4_make_buf(vk, &c->ubo, c->ubo_stride * L4_PASSES * L4_SLOTS, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, 1)) {
        snprintf(c->fail_reason, sizeof c->fail_reason, "lite_buf_alloc"); return c;
    }
    memcpy(c->staging.mapped, wdata, L4_WEIGHTS_BYTES);

    memset(c->ubo.mapped, 0, (size_t)(c->ubo_stride * L4_PASSES * L4_SLOTS));
    for (uint32_t s = 0; s < L4_SLOTS; s++) {
        for (uint32_t i = 2; i < 10; i++) {
            if (kL4Passes[i].ubo_size == 144u) {
                memcpy(c->ubo.mapped + (VkDeviceSize)(s * L4_PASSES + i) * c->ubo_stride,
                       c->tensor_sizes, sizeof c->tensor_sizes);
            }
        }
    }

    VkDescriptorPoolSize ps[5] = {
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,  16u * L4_SLOTS },
        { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,  16u * L4_SLOTS },
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 16u * L4_SLOTS },
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 32u * L4_SLOTS },
        { VK_DESCRIPTOR_TYPE_SAMPLER,        16u * L4_SLOTS },
    };
    VkDescriptorPoolCreateInfo dpci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = (L4_PASSES + 1u) * L4_SLOTS, .poolSizeCount = 5u, .pPoolSizes = ps,
    };
    if (vk->CreateDescriptorPool(vk->device, &dpci, NULL, &c->dpool) != VK_SUCCESS) {
        snprintf(c->fail_reason, sizeof c->fail_reason, "lite_dpool"); return c;
    }
    for (uint32_t s = 0; s < L4_SLOTS; s++) {
        VkDescriptorSetAllocateInfo dsai = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = c->dpool, .descriptorSetCount = L4_PASSES, .pSetLayouts = c->dsl,
        };
        if (vk->AllocateDescriptorSets(vk->device, &dsai, c->sets[s]) != VK_SUCCESS) {
            snprintf(c->fail_reason, sizeof c->fail_reason, "lite_dsets"); return c;
        }
        dsai.descriptorSetCount = 1u;
        dsai.pSetLayouts = &c->late_dsl;
        if (c->late_pipe && vk->AllocateDescriptorSets(vk->device, &dsai, &c->late_sets[s]) != VK_SUCCESS) {
            snprintf(c->fail_reason, sizeof c->fail_reason, "lite_dsets"); return c;
        }
    }

    c->gpu_ready = 1;
    c->need_reset = 1;
    L4_LOGI("ready on the GPU: %ux%u, %u MiB of buffers%s", c->z.w, c->z.h, c->z.slot_stride >> 20, vk->has_compute_derivs ? "" : " (quads by the subgroup)");
    return c;
}

void wl_fsr412_lite_reset(WlFsr412Lite *c) {
    if (!c) return;
    c->need_reset = 1;
    c->have_prev_j = 0;
    c->npu_slot_meta_valid[0] = 0;
    c->npu_slot_meta_valid[1] = 0;
    c->npu_scene_valid[0] = 0;
    c->npu_scene_valid[1] = 0;
}

void wl_fsr412_lite_release_sync_events(WlFsr412Lite *c) {
    if (!c) return;
    c->npu_stop = 1;
    for (uint32_t s = 0; s < L4_EVENTS; s++) {
        if (c->ev_done[s]) c->vk.SetEvent(c->vk.device, c->ev_done[s]);
    }
}

void wl_fsr412_lite_size(const WlFsr412Lite *c, uint32_t *w, uint32_t *h) {
    *w = c ? c->z.w : 0u;
    *h = c ? c->z.h : 0u;
}

int wl_fsr412_lite_is_gpu_ready(const WlFsr412Lite *c) { return c && c->gpu_ready; }
int wl_fsr412_lite_is_npu_ready(const WlFsr412Lite *c) {
    return c && c->gpu_ready && __atomic_load_n(&c->npu_init_state, __ATOMIC_ACQUIRE) == 2;
}
const char *wl_fsr412_lite_npu_state(const WlFsr412Lite *c) {
    if (!c) return "standby";
    int st = __atomic_load_n(&c->npu_init_state, __ATOMIC_ACQUIRE);
    if (st == 2) return "ready";
    if (st == 1) return "compiling";
    if (st < 0) return c->npu_fail_reason[0] ? c->npu_fail_reason : "failed";
    return "standby";
}
const char *wl_fsr412_lite_fail_reason(const WlFsr412Lite *c) {
    return (c && c->fail_reason[0]) ? c->fail_reason : "ok";
}

static int l4_fmt_storage_ok(VkFormat fmt) {
    switch (fmt) {
        case VK_FORMAT_R16G16B16A16_SFLOAT:
        case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
        case VK_FORMAT_R32G32B32A32_SFLOAT:
        case VK_FORMAT_R8G8B8A8_UNORM:
        case VK_FORMAT_B8G8R8A8_UNORM:
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
        case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
            return 1;
        default:
            return 0;
    }
}

static void l4_write_sets(WlFsr412Lite *c, uint32_t slot, VkBuffer scratch_buf,
                          VkImageView vcol, VkImageView vdep, VkImageView vmv,
                          VkImageView vout, VkImageView vpost_col, VkImageLayout post_col_lay,
                          uint32_t pass_mask) {
    VkWriteDescriptorSet ws[80];
    VkDescriptorImageInfo ii[48];
    VkDescriptorBufferInfo bi[48];
    uint32_t nw = 0, ni = 0, nb = 0;

    for (uint32_t i = 0; i < L4_PASSES; i++) {
        if ((pass_mask & (1u << i)) == 0u) continue;
        const L4PassDesc *pd = &kL4Passes[i];
        for (uint32_t k = 0; k < pd->binding_count; k++) {
            uint32_t bn = pd->bindings[k].binding;
            VkDescriptorType ty = (VkDescriptorType)pd->bindings[k].type;
            if (ty == VK_DESCRIPTOR_TYPE_SAMPLER) continue;
            VkWriteDescriptorSet *w = &ws[nw++];
            memset(w, 0, sizeof *w);
            w->sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w->dstSet = c->sets[slot][i];
            w->dstBinding = bn;
            w->descriptorCount = 1u;
            w->descriptorType = ty;
            if (ty == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) {
                bi[nb] = (VkDescriptorBufferInfo){ (bn == 21u) ? c->weights.buf : scratch_buf, 0u, VK_WHOLE_SIZE };
                w->pBufferInfo = &bi[nb++];
            } else if (ty == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) {
                bi[nb] = (VkDescriptorBufferInfo){ c->ubo.buf, (VkDeviceSize)(slot * L4_PASSES + i) * c->ubo_stride, pd->ubo_size };
                w->pBufferInfo = &bi[nb++];
            } else {
                VkImageView v = VK_NULL_HANDLE;
                VkImageLayout lay = VK_IMAGE_LAYOUT_GENERAL;
                if (i == 0u) {
                    if (bn == 0u) { v = vcol; lay = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; }
                    else if (bn == 128u) v = c->imgs[L4_IMG_COUNTER].view;
                    else if (bn == 129u) v = c->imgs[L4_IMG_MIP].view;
                    else if (bn == 130u) v = c->imgs[L4_IMG_EXPOSURE].view;
                } else if (i == 1u) {
                    switch (bn) {
                        case 0u:   v = c->imgs[L4_IMG_HISTORY].view; break;
                        case 1u:   v = vmv; lay = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; break;
                        case 2u:   v = vdep; lay = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; break;
                        case 3u:   v = vcol; lay = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; break;
                        case 4u:   v = c->imgs[L4_IMG_RECURRENT].view; break;
                        case 17u:  v = c->imgs[L4_IMG_EXPOSURE].view; break;
                        case 131u: v = c->imgs[L4_IMG_REPROJ].view; break;
                        default: break;
                    }
                } else if (i == 10u) {
                    switch (bn) {
                        case 3u:   v = vpost_col; lay = post_col_lay; break;
                        case 9u:   v = c->imgs[L4_IMG_REPROJ].view; break;
                        case 17u:  v = c->imgs[L4_IMG_EXPOSURE].view; break;
                        case 129u: v = c->imgs[L4_IMG_HISTORY].view; break;
                        case 130u: v = vout; break;
                        case 134u: v = c->imgs[L4_IMG_RECURRENT].view; break;
                        default: break;
                    }
                }
                ii[ni] = (VkDescriptorImageInfo){ VK_NULL_HANDLE, v, lay };
                w->pImageInfo = &ii[ni++];
            }
        }
    }
    c->vk.UpdateDescriptorSets(c->vk.device, nw, ws, 0u, NULL);
}

static void l4_run_pass(WlFsr412Lite *c, VkCommandBuffer cb, VkPipeline pipe,
                        uint32_t pass, uint32_t slot, uint32_t rw, uint32_t rh, int need_bar) {
    if (need_bar) {
        l4_mem_bar(&c->vk, cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                   VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    }
    c->vk.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    c->vk.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c->pl[pass], 0u, 1u, &c->sets[slot][pass], 0u, NULL);
    const L4Size *z = &c->z;
    uint32_t x = 1u, y = 1u;
    switch (pass) {
        case 0u:  x = (rw + 63u) / 64u; y = (rh + 63u) / 64u; break;
        case 1u:  x = (z->w + 15u) / 16u; y = (z->h + 15u) / 16u; break;
        case 2u: case 4u: case 9u: x = (2u * (z->nw + 2u + z->nh) + 31u) / 32u; break;  // the frame around a plane
        case 3u:  x = (z->w + 63u) / 64u; y = (z->hh + 1u) / 2u; break;
        case 5u: case 7u: x = (2u * (z->hw + 2u + z->hh) + 31u) / 32u; break;
        case 6u: case 8u: x = (z->hw + 63u) / 64u; y = z->hh; break;
        default:  x = (z->nw + 15u) / 16u; y = (z->nh + 15u) / 16u; break;
    }
    c->vk.CmdDispatch(cb, x, y, 1u);
}

static void l4_ensure_color_copy(WlFsr412Lite *c, VkCommandBuffer cb, int s, VkFormat fmt, uint32_t rw, uint32_t rh) {
    L4Img *im = &c->npu_color_copy[s];
    if (im->img && im->fmt == fmt && im->w >= rw && im->h >= rh) return;
    l4_bury(c, im);
    rw = (rw + 63u) & ~63u;  // a game with a changing resolution: not a new one for every step
    rh = (rh + 63u) & ~63u;
    if (l4_make_img(&c->vk, &c->npu_color_copy[s], rw, rh, fmt,
                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        l4_img_bar_asp(&c->vk, cb, c->npu_color_copy[s].img, VK_IMAGE_ASPECT_COLOR_BIT,
                       VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                       VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       0, VK_ACCESS_TRANSFER_WRITE_BIT);
    }
}

// The images of the pass that moves the late picture. 0 = it cannot run in this frame.
static int l4_ensure_late(WlFsr412Lite *c, VkCommandBuffer cb, uint32_t rw, uint32_t rh) {
    if (!c->late_pipe) return 0;
    const VkImageUsageFlags iu = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
    L4Img *want[3] = {&c->npu_late, &c->npu_scene[0], &c->npu_scene[1]};
    int ok = 1;
    for (int i = 0; i < 3; i++) {
        L4Img *im = want[i];
        if (im->view && (i == 0 || (im->w >= rw && im->h >= rh))) continue;
        l4_bury(c, im);
        if (i > 0) c->npu_scene_valid[i - 1] = 0;
        // A game with a changing resolution: not a new one for every step.
        if (!l4_make_img(&c->vk, im, i ? (rw + 63u) & ~63u : c->z.w, i ? (rh + 63u) & ~63u : c->z.h,
                         VK_FORMAT_R16G16B16A16_SFLOAT, iu)) {
            l4_free_img(&c->vk, im);
            ok = 0;
            continue;
        }
        l4_img_bar_asp(&c->vk, cb, im->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                       VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       0, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    }
    return ok;
}

// c->npu_late, the picture of slot `prev`, moved by the current frame's vectors into vout; `ub` and `slot` are the constants and
// the descriptor sets that K2 used (their first part is free there).
static void l4_run_late(WlFsr412Lite *c, VkCommandBuffer cb, uint32_t slot, uint8_t *ub, int cur, const L4OptConsts *k,
                        VkImageView vcol, VkImageView vdep, VkImageView vmv, VkImageView vout) {
    const int prev = cur ^ 1;
    if (!c->late_said) {
        c->late_said = 1;
        L4_LOGI("the NPU's picture, a frame late, is moved to the current frame");
    }
    const L4OptConsts *late = &c->npu_prev_c[prev];
    L4LateConsts lc;
    memset(&lc, 0, sizeof lc);
    lc.size[0] = (float)c->z.w; lc.size[1] = (float)c->z.h;
    memcpy(lc.render_size, k->max_render_size, sizeof lc.render_size);
    memcpy(lc.late_render_size, late->max_render_size, sizeof lc.late_render_size);
    memcpy(lc.jitter, k->jitter, sizeof lc.jitter);
    memcpy(lc.late_jitter, late->jitter, sizeof lc.late_jitter);
    memcpy(lc.mv_scale, k->mv_scale, sizeof lc.mv_scale);
    lc.late_gain = late->pre_exposure > 0.0f ? k->pre_exposure / late->pre_exposure : 1.0f;
    lc.flags = (c->npu_scene_valid[prev] ? L4_LATE_SCENE_KNOWN : 0u) | (c->depth_inverted ? L4_LATE_REVERSED : 0u) |
               (k->reset ? L4_LATE_DROP : 0u);
    memcpy(ub, &lc, sizeof lc);

    const VkImageLayout ro = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, gen = VK_IMAGE_LAYOUT_GENERAL;
    const VkDescriptorImageInfo ii[7] = {
        {VK_NULL_HANDLE, c->npu_late.view, gen}, {VK_NULL_HANDLE, vcol, ro}, {VK_NULL_HANDLE, vdep, ro}, {VK_NULL_HANDLE, vmv, ro},
        {VK_NULL_HANDLE, c->npu_scene[prev].view, gen}, {VK_NULL_HANDLE, vout, gen}, {VK_NULL_HANDLE, c->npu_scene[cur].view, gen},
    };
    const VkDescriptorBufferInfo bi = {c->ubo.buf, (VkDeviceSize)(slot * L4_PASSES) * c->ubo_stride, sizeof lc};
    VkWriteDescriptorSet ws[L4_LATE_BINDINGS - 1u];
    memset(ws, 0, sizeof ws);
    for (uint32_t i = 0; i < L4_LATE_BINDINGS - 1u; i++) {
        ws[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        ws[i].dstSet = c->late_sets[slot];
        ws[i].dstBinding = i + 1u;
        ws[i].descriptorCount = 1u;
        ws[i].descriptorType = i < 5u ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : i < 7u ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        if (i < 7u) ws[i].pImageInfo = &ii[i];
        else ws[i].pBufferInfo = &bi;
    }
    c->vk.UpdateDescriptorSets(c->vk.device, L4_LATE_BINDINGS - 1u, ws, 0u, NULL);
    l4_mem_bar(&c->vk, cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
               VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    c->vk.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c->late_pipe);
    c->vk.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c->late_pl, 0u, 1u, &c->late_sets[slot], 0u, NULL);
    c->vk.CmdDispatch(cb, (c->z.w + 7u) / 8u, (c->z.h + 7u) / 8u, 1u);
}

// The exposure of the frame that is prepared next. With the network on the NPU this comes after the last frame's picture is made:
// that one is weighed with its own exposure. (The original did it before: a change of the exposure was in the late picture and in
// the history it leaves.)
static void l4_update_exposure(WlFsr412Lite *c, VkCommandBuffer cb, VkImage exp_img, VkImageLayout e_old, int run_spd, float pe,
                               int do_reset) {
    const WlVkDispatch *vk = &c->vk;
    if (exp_img) {
        l4_mem_bar(vk, cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                   VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        // Shift previous exposure (0,0)->(1,0) and copy current game ExposureTexture -> (0,0)
        l4_img_bar_asp(vk, cb, exp_img, VK_IMAGE_ASPECT_COLOR_BIT, e_old, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        if (!do_reset) {
            l4_img_bar_asp(vk, cb, c->imgs[L4_IMG_EXPOSURE].img, VK_IMAGE_ASPECT_COLOR_BIT,
                           VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                           VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
            VkImageCopy shift = {
                .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                .srcOffset = { 0, 0, 0 },
                .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                .dstOffset = { 1, 0, 0 },
                .extent = { 1, 1, 1 },
            };
            vk->CmdCopyImage(cb, c->imgs[L4_IMG_EXPOSURE].img, VK_IMAGE_LAYOUT_GENERAL,
                             c->imgs[L4_IMG_EXPOSURE].img, VK_IMAGE_LAYOUT_GENERAL, 1, &shift);
        }
        VkImageBlit eblit = {
            .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .srcOffsets = { {0, 0, 0}, {1, 1, 1} },
            .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .dstOffsets = { {0, 0, 0}, { do_reset ? 2 : 1, 1, 1 } },
        };
        vk->CmdBlitImage(cb, exp_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                         c->imgs[L4_IMG_EXPOSURE].img, VK_IMAGE_LAYOUT_GENERAL, 1, &eblit, VK_FILTER_NEAREST);
        l4_img_bar_asp(vk, cb, exp_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, e_old,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                       VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
        l4_img_bar_asp(vk, cb, c->imgs[L4_IMG_EXPOSURE].img, VK_IMAGE_ASPECT_COLOR_BIT,
                       VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        c->exposure_fill = -1.0f;
    } else if (!run_spd) {
        if (c->exposure_fill != pe) {
            VkClearColorValue fill = { .float32 = { pe, pe, pe, pe } };
            VkImageSubresourceRange rng = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            l4_mem_bar(vk, cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
            vk->CmdClearColorImage(cb, c->imgs[L4_IMG_EXPOSURE].img, VK_IMAGE_LAYOUT_GENERAL, &fill, 1, &rng);
            l4_mem_bar(vk, cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
            c->exposure_fill = pe;
        }
    } else {
        c->exposure_fill = -1.0f;
    }
}

int wl_fsr412_lite_dispatch(WlFsr412Lite *c, VkCommandBuffer cb,
                            const WlFsr4FrameDesc *frame,
                            VkImage color_img, VkFormat color_fmt, uint32_t cw, uint32_t ch,
                            VkImage depth_img, VkFormat depth_fmt,
                            VkImage motion_img, VkFormat motion_fmt,
                            VkImage exp_img, VkFormat exp_fmt,
                            VkImage out_img, VkFormat out_fmt, VkImageUsageFlags out_usage,
                            uint32_t ow, uint32_t oh,
                            int use_npu,
                            int *out_used_npu,
                            uint32_t *out_gpu_us,
                            uint32_t *out_htp_us,
                            uint64_t *out_dispatches,
                            const char **out_reason) {
    (void)cw; (void)ch;
    if (out_used_npu) *out_used_npu = 0;
    if (!c || !c->gpu_ready || !frame || !color_img || !depth_img || !motion_img || !out_img) {
        if (out_reason) *out_reason = (c && c->fail_reason[0]) ? c->fail_reason : "lite_unavailable";
        return 0;
    }

    const WlVkDispatch *vk = &c->vk;
    uint32_t rw = frame->render_w, rh = frame->render_h;
    if (rw < L4_MIN_RENDER_W || rh < L4_MIN_RENDER_H || rw > c->z.w || rh > c->z.h) {
        if (out_reason) *out_reason = "lite_res_unsupported";
        return 0;
    }

    // The NPU's graph is prepared in the background when the NPU is first asked for
    int active_npu = 0;
    if (use_npu) {
        int st = __atomic_load_n(&c->npu_init_state, __ATOMIC_ACQUIRE);
        if (st == 0 && !c->npu_init_started && c->dir[0]) {
            c->npu_init_started = 1;
            __atomic_store_n(&c->npu_init_state, 1, __ATOMIC_RELEASE);
            if (pthread_create(&c->npu_init_thr, NULL, l4_npu_init_worker, c) != 0) {
                __atomic_store_n(&c->npu_init_state, -1, __ATOMIC_RELEASE);
            }
        } else if (st == 2) {
            if (l4_bind_npu_vk(c)) {
                active_npu = 1;
            } else {
                snprintf(c->npu_fail_reason, sizeof c->npu_fail_reason, "no buffer the GPU and the NPU share");
                L4_LOGW("%s: the network stays on the GPU", c->npu_fail_reason);
                __atomic_store_n(&c->npu_init_state, -1, __ATOMIC_RELEASE);
            }
        }
    }

    VkImageView vcol = (VkImageView)(uintptr_t)frame->color.vk_view;
    VkImageView vdep = (VkImageView)(uintptr_t)frame->depth.vk_view;
    VkImageView vmv  = (VkImageView)(uintptr_t)frame->motion.vk_view;
    if (!vcol || !vdep || !vmv) {
        if (out_reason) *out_reason = "lite_view_fail";
        return 0;
    }

    // Tier 1.1: Direct output write from 0013.spv straight into game's out_img (skip CmdBlitImage!)
    int direct_out = (ow == c->z.w && oh == c->z.h &&
                      (out_usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0u &&
                      l4_fmt_storage_ok(out_fmt) &&
                      frame->output.vk_view != 0u);
    VkImageView vout_target = c->imgs[L4_IMG_OUT].view;
    if (direct_out) {
        vout_target = (VkImageView)(uintptr_t)frame->output.vk_view;
    }

    VkImageLayout c_old = frame->color.vk_layout  ? (VkImageLayout)frame->color.vk_layout  : VK_IMAGE_LAYOUT_GENERAL;
    VkImageLayout d_old = frame->depth.vk_layout  ? (VkImageLayout)frame->depth.vk_layout  : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkImageLayout m_old = frame->motion.vk_layout ? (VkImageLayout)frame->motion.vk_layout : VK_IMAGE_LAYOUT_GENERAL;
    VkImageLayout o_old = frame->output.vk_layout ? (VkImageLayout)frame->output.vk_layout : VK_IMAGE_LAYOUT_GENERAL;
    VkImageLayout e_old = frame->exposure.vk_layout ? (VkImageLayout)frame->exposure.vk_layout : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkImageAspectFlags dep_asp = l4_depth_aspect(depth_fmt);

    l4_sweep_graves(c);
    uint32_t tslot = wl_gpu_timer_begin(&c->timer, vk, cb);

    // One-time GPU resource zero-init & weights upload
    if (!c->initialized) {
        VkClearColorValue zero;
        memset(&zero, 0, sizeof zero);
        VkClearColorValue ones = { .float32 = { 1.0f, 1.0f, 1.0f, 1.0f } };
        VkImageSubresourceRange rng = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        for (int i = 0; i < L4_IMG_COUNT; i++) {
            l4_img_bar_asp(vk, cb, c->imgs[i].img, VK_IMAGE_ASPECT_COLOR_BIT,
                           VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                           VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           0, VK_ACCESS_TRANSFER_WRITE_BIT);
            vk->CmdClearColorImage(cb, c->imgs[i].img, VK_IMAGE_LAYOUT_GENERAL,
                                   (i == L4_IMG_EXPOSURE) ? &ones : &zero, 1, &rng);
        }
        vk->CmdFillBuffer(cb, c->scratch.buf, 0, VK_WHOLE_SIZE, 0u);
        VkBufferCopy cp = { 0, 0, L4_WEIGHTS_BYTES };
        vk->CmdCopyBuffer(cb, c->staging.buf, c->weights.buf, 1, &cp);
        l4_mem_bar(vk, cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                   VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        c->initialized = 1;
        c->need_reset = 1;
    }

    // One-time clear of zero-copy NPU scratch buffers so halo/padding bytes start at 0
    if (active_npu && !c->npu_scratch_inited) {
        vk->CmdFillBuffer(cb, c->npu_scratch_buf[0], 0, VK_WHOLE_SIZE, 0u);
        vk->CmdFillBuffer(cb, c->npu_scratch_buf[1], 0, VK_WHOLE_SIZE, 0u);
        l4_mem_bar(vk, cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                   VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        c->npu_scratch_inited = 1;
    }

    // Transition game inputs -> SHADER_READ_ONLY_OPTIMAL
    if (c_old != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        l4_img_bar_asp(vk, cb, color_img, VK_IMAGE_ASPECT_COLOR_BIT, c_old, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                       VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    }
    if (d_old != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        l4_img_bar_asp(vk, cb, depth_img, dep_asp, d_old, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                       VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    }
    if (m_old != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        l4_img_bar_asp(vk, cb, motion_img, VK_IMAGE_ASPECT_COLOR_BIT, m_old, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                       VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    }
    if (direct_out) {
        l4_img_bar_asp(vk, cb, out_img, VK_IMAGE_ASPECT_COLOR_BIT, o_old, VK_IMAGE_LAYOUT_GENERAL,
                       VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_WRITE_BIT);
    }

    // Build OptimizedConstants (104 B) & SPD constants (32 B)
    int do_reset = c->need_reset || ((frame->flags & WLFSR4_FLAG_RESET) != 0);
    c->need_reset = 0;

    int disp_res_mv = (frame->flags & WLFSR4_FLAG_DISPLAY_RES_MV) != 0;
    float mv_w = (float)(disp_res_mv ? ow : rw);
    float mv_h = (float)(disp_res_mv ? oh : rh);
    float mvsx = (frame->mv_scale_x != 0.0f ? frame->mv_scale_x : 1.0f) / mv_w;
    float mvsy = (frame->mv_scale_y != 0.0f ? frame->mv_scale_y : 1.0f) / mv_h;

    float jcx = 0.0f, jcy = 0.0f;
    if ((frame->flags & WLFSR4_FLAG_MV_JITTERED) && c->have_prev_j && !do_reset) {
        jcx = (c->prev_jx - frame->jitter_x) / (float)rw;
        jcy = (c->prev_jy - frame->jitter_y) / (float)rh;
    }
    c->prev_jx = frame->jitter_x;
    c->prev_jy = frame->jitter_y;
    c->have_prev_j = 1;

    float pe = (isfinite(frame->pre_exposure) && frame->pre_exposure > 1e-4f) ? frame->pre_exposure : 1.0f;
    // The exposure: the game's, AMD's own measuring pass where the game asks for an automatic one, or none. None means that the
    // colour is weighed as it is: the shaders divide the exposure by the pre-exposure, so it is cleared to just that.
    const int run_spd = (frame->flags & WLFSR4_FLAG_AUTO_EXPOSURE) != 0u;
    const int have_ext_exp = !run_spd && exp_img != VK_NULL_HANDLE && exp_fmt != VK_FORMAT_UNDEFINED;

    if (!active_npu) l4_update_exposure(c, cb, have_ext_exp ? exp_img : VK_NULL_HANDLE, e_old, run_spd, pe, do_reset);

    L4OptConsts k;
    memset(&k, 0, sizeof k);
    k.inv_size[0] = 1.0f / (float)c->z.w; k.inv_size[1] = 1.0f / (float)c->z.h;
    k.scale[0] = (float)c->z.w / (float)rw; k.scale[1] = (float)c->z.h / (float)rh;
    k.inv_scale[0] = 1.0f / k.scale[0]; k.inv_scale[1] = 1.0f / k.scale[1];
    k.jitter[0] = frame->jitter_x; k.jitter[1] = frame->jitter_y;
    k.mv_scale[0] = mvsx; k.mv_scale[1] = mvsy;
    k.tex_size[0] = (float)c->z.w; k.tex_size[1] = (float)c->z.h;
    k.max_render_size[0] = (float)rw; k.max_render_size[1] = (float)rh;
    k.motion_vector_jitter_cancellation[0] = jcx;
    k.motion_vector_jitter_cancellation[1] = jcy;
    k.width = c->z.w; k.height = c->z.h;
    k.reset = do_reset ? 1u : 0u;
    k.width_lr = rw; k.height_lr = rh;
    k.pre_exposure = pe;
    k.previous_pre_exposure = (do_reset || c->prev_exposure <= 0.0f) ? pe : c->prev_exposure;
    // CRITICAL: 0013.spv (K2) skips inverse Mu-Law de-log when rcas_enabled != 0, leaving raw log-space (grey filter)!
    // Always keep rcas_enabled = 0 so 0013.spv converts Mu-Law back to true linear HDR RGB (as AMD does).
    k.rcas_enabled = 0u;
    k.rcas_sharpness = 0.0f;
    c->prev_exposure = pe;

    uint32_t gx = (rw + 63u) / 64u, gy = (rh + 63u) / 64u;
    uint32_t mips = (uint32_t)floor(log2((double)(rw > rh ? rw : rh)));
    if (mips > 12u) mips = 12u;
    L4SpdConsts spd = { mips, gx * gy, {0u, 0u}, {1.0f / (float)rw, 1.0f / (float)rh}, pe, 0.0f };

    uint32_t slot = c->slot_idx;
    c->slot_idx = (c->slot_idx + 1u) % L4_SLOTS;
    uint8_t *ub = c->ubo.mapped + (VkDeviceSize)(slot * L4_PASSES) * c->ubo_stride;
    memcpy(ub + 0u * c->ubo_stride, &spd, sizeof spd);
    memcpy(ub + 1u * c->ubo_stride, &k, sizeof k);
    memcpy(ub + 10u * c->ubo_stride, &k, sizeof k);

    int wrote_out = 0;
    if (active_npu) {
        // ---- FSR 4.1.2 Lite INT8 NPU (TRUE NON-BLOCKING ASYNC / ZERO-COPY AHB — 0 ms CPU STALL!) ----
        // A frame's network runs while the GPU goes on; its picture is finished in the next frame, which waits for it on the GPU
        // if it has to. Everything below is in the GPU's order, so the two slots need no waiting here.
        uint32_t seq = ++c->npu_seq;
        int cur = (int)(seq & 1u);
        int prev = cur ^ 1;
        vk->ResetEvent(vk->device, c->ev_done[seq % L4_EVENTS]);

        // 0. Say that this frame is there (see the worker), and let everything the last one wrote be seen.
        l4_mem_bar(vk, cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                   VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
        vk->CmdFillBuffer(cb, c->npu_retire_buf.buf, 8u, 4u, seq);
        l4_mem_bar(vk, cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                   VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT);

        // 1. K1/K2 on what the NPU made of the last frame, and that picture moved to this one
        c->npu_scene_valid[cur] = 0;
        if (c->npu_slot_meta_valid[prev] && c->npu_color_copy[prev].view) {
            uint32_t pslot = c->slot_idx;
            c->slot_idx = (c->slot_idx + 1u) % L4_SLOTS;
            uint8_t *pub = c->ubo.mapped + (VkDeviceSize)(pslot * L4_PASSES) * c->ubo_stride;
            memcpy(pub + 10u * c->ubo_stride, &c->npu_prev_c[prev], sizeof(L4OptConsts));
            const int move = l4_ensure_late(c, cb, rw, rh);
            l4_write_sets(c, pslot, c->npu_scratch_buf[prev], vcol, vdep, vmv, move ? c->npu_late.view : vout_target,
                          c->npu_color_copy[prev].view, VK_IMAGE_LAYOUT_GENERAL, (1u << 10));

            wl_gpu_timer_pause(&c->timer, vk, cb, tslot);
            VkMemoryBarrier mb_async = {
                VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_HOST_WRITE_BIT,
                VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT
            };
            vk->CmdWaitEvents(cb, 1u, &c->ev_done[(seq - 1u) % L4_EVENTS],
                              VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                              1u, &mb_async, 0u, NULL, 0u, NULL);
            wl_gpu_timer_resume(&c->timer, vk, cb, tslot);
            l4_run_pass(c, cb, c->pipe[10], 10u, pslot, c->npu_slot_rw[prev], c->npu_slot_rh[prev], 0);
            l4_run_pass(c, cb, c->pipe_k2,  10u, pslot, c->npu_slot_rw[prev], c->npu_slot_rh[prev], 1);
            if (move) {
                l4_run_late(c, cb, pslot, pub, cur, &k, vcol, vdep, vmv, vout_target);
                c->npu_scene_valid[cur] = 1;
            }
            wrote_out = 1;
        }
        l4_update_exposure(c, cb, have_ext_exp ? exp_img : VK_NULL_HANDLE, e_old, run_spd, pe, do_reset);

        // 2. Run prepass(N) directly into npu_scratch_buf[cur]+0 (NO 0001.spv, NO pack!) + save color_copy[cur]
        uint32_t pre_mask = (run_spd ? (1u << 0) : 0u) | (1u << 1);
        l4_write_sets(c, slot, c->npu_scratch_buf[cur], vcol, vdep, vmv, vout_target,
                      vcol, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, pre_mask);
        l4_mem_bar(vk, cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                   VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        if (run_spd) l4_run_pass(c, cb, c->pipe[0], 0u, slot, rw, rh, 0);
        l4_run_pass(c, cb, c->pipe[1], 1u, slot, rw, rh, run_spd ? 1 : 0);

        l4_mem_bar(vk, cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                   VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        vk->CmdFillBuffer(cb, c->npu_retire_buf.buf, (VkDeviceSize)cur * 4u, 4u, seq);
        l4_mem_bar(vk, cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                   VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT);

        // Save frame N's native color for next frame's K1/K2
        l4_ensure_color_copy(c, cb, cur, color_fmt, rw, rh);
        if (c->npu_color_copy[cur].img) {
            l4_img_bar_asp(vk, cb, color_img, VK_IMAGE_ASPECT_COLOR_BIT,
                           VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT);
            VkImageCopy ic = {
                .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                .extent = { rw, rh, 1 },
            };
            vk->CmdCopyImage(cb, color_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                             c->npu_color_copy[cur].img, VK_IMAGE_LAYOUT_GENERAL, 1, &ic);
            l4_img_bar_asp(vk, cb, color_img, VK_IMAGE_ASPECT_COLOR_BIT,
                           VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT);
        }
        c->npu_prev_c[cur] = k;
        c->npu_slot_rw[cur] = rw;
        c->npu_slot_rh[cur] = rh;
        c->npu_slot_meta_valid[cur] = 1;

        pthread_mutex_lock(&c->npu_mu);
        {
            uint32_t qi = c->npu_q_tail % L4_NPU_QUEUE;
            c->npu_q_slot[qi] = cur;
            c->npu_q_seq[qi] = seq;
            c->npu_q_tail++;
        }
        pthread_cond_signal(&c->npu_cv);
        pthread_mutex_unlock(&c->npu_mu);

        if (!wrote_out) {
            // Warmup frame 0: finish pass0_post + passes 3..9 + K1 + K2 on GPU into a separate scratch
            // (use c->scratch.buf so we never race with HTP reading npu_scratch_buf[cur]!)
            uint32_t wslot = c->slot_idx;
            c->slot_idx = (c->slot_idx + 1u) % L4_SLOTS;
            uint8_t *wub = c->ubo.mapped + (VkDeviceSize)(wslot * L4_PASSES) * c->ubo_stride;
            memcpy(wub + 1u * c->ubo_stride, &k, sizeof k);
            memcpy(wub + 10u * c->ubo_stride, &k, sizeof k);
            l4_write_sets(c, wslot, c->scratch.buf, vcol, vdep, vmv, vout_target,
                          vcol, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, ~0u & ~1u);
            for (uint32_t p = 1u; p <= 10u; p++) l4_run_pass(c, cb, c->pipe[p], p, wslot, rw, rh, 1);
            l4_run_pass(c, cb, c->pipe_k2, 10u, wslot, rw, rh, 1);
            wrote_out = 1;
        }
        if (out_used_npu) *out_used_npu = 1;
    } else {
        // ---- FSR 4.1.2 Lite INT8 GPU (PURE ADRENO DP4a — Tier 1.1 direct-out + Tier 1.2 SPD skip + wave64/128!) ----
        c->npu_slot_meta_valid[0] = 0;
        c->npu_slot_meta_valid[1] = 0;
        c->npu_scene_valid[0] = 0;
        c->npu_scene_valid[1] = 0;
        uint32_t gpu_mask = run_spd ? ~0u : (~0u & ~1u);
        l4_write_sets(c, slot, c->scratch.buf, vcol, vdep, vmv, vout_target,
                      vcol, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, gpu_mask);
        l4_mem_bar(vk, cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                   VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        uint32_t p0 = run_spd ? 0u : 1u;
        for (uint32_t p = p0; p < L4_PASSES; p++) {
            l4_run_pass(c, cb, c->pipe[p], p, slot, rw, rh, (p == p0) ? 0 : 1);
        }
        l4_run_pass(c, cb, c->pipe_k2, 10u, slot, rw, rh, 1);
        wrote_out = 1;
    }

    // Transition game output back to o_old (or blit from L4_IMG_OUT when direct_out wasn't eligible)
    if (wrote_out && direct_out) {
        l4_img_bar_asp(vk, cb, out_img, VK_IMAGE_ASPECT_COLOR_BIT,
                       VK_IMAGE_LAYOUT_GENERAL, o_old,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                       VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    } else if (wrote_out) {
        l4_img_bar_asp(vk, cb, c->imgs[L4_IMG_OUT].img, VK_IMAGE_ASPECT_COLOR_BIT,
                       VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        l4_img_bar_asp(vk, cb, out_img, VK_IMAGE_ASPECT_COLOR_BIT,
                       o_old, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        VkImageBlit blit = {
            .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .srcOffsets = { {0, 0, 0}, {(int32_t)c->z.w, (int32_t)c->z.h, 1} },
            .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .dstOffsets = { {0, 0, 0}, {(int32_t)ow, (int32_t)oh, 1} },
        };
        VkFilter filt = (ow == c->z.w && oh == c->z.h) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
        vk->CmdBlitImage(cb, c->imgs[L4_IMG_OUT].img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                         out_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, filt);
        l4_img_bar_asp(vk, cb, c->imgs[L4_IMG_OUT].img, VK_IMAGE_ASPECT_COLOR_BIT,
                       VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
        l4_img_bar_asp(vk, cb, out_img, VK_IMAGE_ASPECT_COLOR_BIT,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, o_old,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                       VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    }

    // Restore game input layouts
    if (c_old != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        l4_img_bar_asp(vk, cb, color_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, c_old,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                       VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    }
    if (d_old != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        l4_img_bar_asp(vk, cb, depth_img, dep_asp, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, d_old,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                       VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    }
    if (m_old != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        l4_img_bar_asp(vk, cb, motion_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, m_old,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                       VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    }

    wl_gpu_timer_end(&c->timer, vk, cb, tslot);

    c->dispatches++;
    if (out_gpu_us) *out_gpu_us = c->timer.last_us;
    if (out_htp_us) *out_htp_us = active_npu ? c->last_htp_us : 0u;
    if (out_dispatches) *out_dispatches = c->dispatches;
    if (out_reason) {
        if (active_npu) *out_reason = "ok_fsr412_lite_npu_async";
        else if (use_npu) *out_reason = "ok_fsr412_lite_gpu_while_npu_init";
        else *out_reason = "ok_fsr412_lite_gpu";
    }
    return 2;
}

void wl_fsr412_lite_destroy(WlFsr412Lite *c) {
    if (!c) return;
    const WlVkDispatch *vk = &c->vk;
    wl_fsr412_lite_release_sync_events(c);
    if (c->npu_thr_started) {
        pthread_mutex_lock(&c->npu_mu);
        c->npu_stop = 1;
        pthread_cond_broadcast(&c->npu_cv);
        pthread_mutex_unlock(&c->npu_mu);
        pthread_join(c->npu_thr, NULL);
    }
    if (c->npu_init_started) {
        pthread_join(c->npu_init_thr, NULL);
    }
    if (c->npu_qnn) wl_fsr4_qnn_free(c->npu_qnn);
    for (uint32_t s = 0; s < L4_EVENTS; s++) {
        if (c->ev_done[s]) vk->DestroyEvent(vk->device, c->ev_done[s], NULL);
    }
    l4_free_npu_scratch(c);
    l4_free_buf(vk, &c->npu_retire_buf);
    l4_free_img(vk, &c->npu_color_copy[0]);
    l4_free_img(vk, &c->npu_color_copy[1]);
    l4_free_img(vk, &c->npu_late);
    l4_free_img(vk, &c->npu_scene[0]);
    l4_free_img(vk, &c->npu_scene[1]);

    wl_gpu_timer_destroy(&c->timer, vk);
    for (uint32_t i = 0; i < L4_GRAVES; i++) l4_free_img(vk, &c->graves[i].img);
    if (c->dpool) vk->DestroyDescriptorPool(vk->device, c->dpool, NULL);
    l4_free_buf(vk, &c->scratch);
    l4_free_buf(vk, &c->weights);
    l4_free_buf(vk, &c->staging);
    l4_free_buf(vk, &c->ubo);
    for (int i = 0; i < L4_IMG_COUNT; i++) l4_free_img(vk, &c->imgs[i]);
    if (c->pipe_k2) vk->DestroyPipeline(vk->device, c->pipe_k2, NULL);
    for (uint32_t i = 0; i < L4_PASSES; i++) {
        if (c->pipe[i]) vk->DestroyPipeline(vk->device, c->pipe[i], NULL);
        if (c->pl[i]) vk->DestroyPipelineLayout(vk->device, c->pl[i], NULL);
        if (c->dsl[i]) vk->DestroyDescriptorSetLayout(vk->device, c->dsl[i], NULL);
    }
    if (c->late_pipe) vk->DestroyPipeline(vk->device, c->late_pipe, NULL);
    if (c->late_pl) vk->DestroyPipelineLayout(vk->device, c->late_pl, NULL);
    if (c->late_dsl) vk->DestroyDescriptorSetLayout(vk->device, c->late_dsl, NULL);
    if (c->sampler) vk->DestroySampler(vk->device, c->sampler, NULL);
    pthread_mutex_destroy(&c->npu_mu);
    pthread_cond_destroy(&c->npu_cv);
    free(c);
}
