// Baldur's Gate 3 (runtime/profiles/bg3 turns these on, metal_bg3fx.hpp): the temporal upscaler in place of the game's
// FSR 1, and the sun shadow mask's fragment functions. How the game's passes fit together, which constants hold what and
// the shadow shader come from bg3mfx (MIT, see THIRD_PARTY_NOTICES.md).
//
// The game's passes, found by the names of their fragment functions and kernels, within one command buffer:
//   LinearizeDepth           depth buffer -> linear depth (tells which depth buffer belongs to the scene)
//   PPTAA_PS                 colour (0), velocity (2), linear depth (3) -> the scene image; jitter in constants 8
//   bloom, grading, outline, sight   scene image -> another image of its size, or in place
//   FSR_Tonemap              scene image -> FSR's input
//   FSR, FSR_RCAS            (kernels) FSR's input -> scaled -> the full-size linear scene
// Here PPTAA_PS is left out and its colour input copied through, FSR and FSR_RCAS are left out, and at the end of their
// encoder the upscaler makes the full-size scene from FSR_Tonemap's input, the depth buffer and the velocity.
// A frame where any of it does not fit runs the game's own passes.
//
// An upscaler may give each picture one frame late (FSR 4 on an NPU does). A camera cut (dialogues: the game binds a 16x16 velocity) therefore
// goes through the upscaler too, with no motion and no history: the game's FSR 1 for that frame alone showed the new shot,
// then the old shot's last frame, then the new one again. After frames the upscaler did not see (menus, loading) its first
// picture would be an old one: that frame is given to it (`prime`), its picture thrown away, and the game's FSR 1 shown.

struct Bg3Frame {
    struct Depth {
        MlrMTLTexture *linear = nullptr, *depth = nullptr;
    };
    struct Scene {
        MlrMTLTexture *image = nullptr;  // where the scene is now
        MlrMTLTexture *taa = nullptr, *motion = nullptr, *depth = nullptr;
        MlrMTLTexture *hdr = nullptr, *fsr_in = nullptr, *scaled = nullptr;
        uint64_t w = 0, h = 0;
        float jx = 0.0f, jy = 0.0f;
        bool taa_left_out = false, fsr_left_out = false;
        bool cut = false, prime = false;
    };
    std::mutex mtx;
    Depth depths[6]{};
    uint32_t n_depths = 0;
    Scene scenes[4]{};
    uint32_t n_scenes = 0;
    Scene* pending = nullptr;  // to upscale at the end of the compute encoder, into `out`
    MlrMTLTexture* out = nullptr;
};

namespace bg3fx {

constexpr const char* kShadowPrefix = "DirLight_Cascaded_";
namespace shadow_src {
#include "../../profiles/bg3/bg3_shadow_mask.inc"
}

enum Kind : uint8_t { kNone, kLinearDepth, kTaa, kScenePass, kTonemap, kFsr, kRcas };

uint8_t kind_of(const MetallibFunction& f) {
    const std::string& n = f.name;
    if (f.stage == ShaderStage::Fragment) {
        if (n == "PPTAA_PS") return kTaa;
        if (n == "LinearizeDepth") return kLinearDepth;
        if (n == "FSR_Tonemap") return kTonemap;
        if (n == "PPBloomUpsampleBlurAndCombine_PS" || n == "PPColorGradingApplyLUTPS" || n == "EoCOutlineCombinePS" ||
            n == "EoCSight") {
            return kScenePass;
        }
    } else if (f.stage == ShaderStage::Compute) {
        if (n == "FSR" || n == "FSR_SLOW") return kFsr;
        if (n == "FSR_RCAS" || n == "FSR_RCAS_SLOW") return kRcas;
    }
    return kNone;
}

// DirLight_Cascaded_{PCSS,PCF}_<cascades>x<map size> -> the same pass from bg3_shadow_mask.inc. False: not one of them.
bool replace_function(const MetallibFunction& f, MetallibFunction& out) {
    int cascades = 0, size = 0;
    bool pcss = true;
    if (std::sscanf(f.name.c_str(), "DirLight_Cascaded_PCSS_%dx%d", &cascades, &size) != 2) {
        pcss = false;
        if (std::sscanf(f.name.c_str(), "DirLight_Cascaded_PCF_%dx%d", &cascades, &size) != 2) return false;
    }
    if (cascades < 1 || cascades > 4 || (size != 1024 && size != 2048)) return false;
    MetallibFunction base;
    msl::make_msl_function(shadow_src::kShadowMaskMsl, msl::MslOptions{}, {"BG3MFXImprovedShadows", ShaderStage::Fragment}, base);
    const float map_size = static_cast<float>(size);
    const auto value = [](uint32_t index, uint32_t type, const void* p, size_t n) {
        FunctionConstantValue v;
        v.index = index;
        v.type = type;
        v.bytes.assign(static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n);
        return v;
    };
    make_specialized_function(base, {value(0, 29, &cascades, 4), value(1, 3, &map_size, 4), value(2, 53, &pcss, 1)}, out);
    MLR_LOGI(kTag, "BG3FX: %s replaced by the shadow mask with the G-buffer normal", f.name.c_str());
    return true;
}

// --- The temporal upscaler ------------------------------------------------------------------------------------------------
std::mutex g_mtx;  // the two lists below
// TAA targets whose image was seen reaching FSR_RCAS: only for these is TAA left out (the inventory's character and other
// views that are not upscaled keep theirs). An address alone could be a new texture's.
struct KnownTarget {
    const MlrMTLTexture* tex = nullptr;
    uint64_t id = 0;
};
KnownTarget g_known[8];
uint32_t g_known_next = 0;
MlrMTLFXScaler* g_scalers[4]{};
uint64_t g_scaler_used[4]{}, g_scaler_uses = 0;  // when each was asked for last
struct Extra {
    MlrMTLTexture *still = nullptr, *unseen = nullptr;  // a velocity of zero; where a picture not to be shown goes
};
Extra g_extras[4]{};  // of g_scalers
std::atomic<int64_t> g_last_ns{0};  // the last frame given to the upscaler
constexpr int64_t kGapNs = 250'000'000;
std::atomic<uint64_t> g_cuts{0};
std::atomic<bool> g_restart{true};  // the next upscaled frame starts without history
std::atomic<uint32_t> g_notes{0};
std::atomic<uint64_t> g_frames{0}, g_native{0};

bool known(const MlrMTLTexture* t) {
    std::lock_guard lock(g_mtx);
    for (const KnownTarget& k : g_known) {
        if (k.tex == t && k.id == t->gpu_id) return true;
    }
    return false;
}
void remember(const MlrMTLTexture* t) {
    if (!t || known(t)) return;
    std::lock_guard lock(g_mtx);
    g_known[g_known_next++ % 8] = {t, t->gpu_id};
}
void forget_all() {
    std::lock_guard lock(g_mtx);
    for (KnownTarget& k : g_known) k = {};
}

// A frame that keeps the game's FSR 1, and why (the first ones, then at powers of two).
void native_frame(const char* why) {
    g_restart.store(true, std::memory_order_relaxed);
    const uint64_t n = g_native.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 8 || (n & (n - 1)) == 0) {
        MLR_LOGI(kTag, "BG3FX: the game's own FSR 1 for a frame (#%llu): %s", static_cast<unsigned long long>(n), why);
    }
}

Bg3Frame* frame_of(MlrMTLCommandBuffer* cb) {
    std::lock_guard lock(g_mtx);
    if (!cb->bg3) cb->bg3 = new Bg3Frame();
    return cb->bg3;
}
void drop(MlrMTLCommandBuffer* cb) {
    delete cb->bg3;
    cb->bg3 = nullptr;
}

// True: the upscaler did not see the frames just before this one.
bool after_gap() {
    return g_restart.load(std::memory_order_relaxed) || steady_now_ns() - g_last_ns.load(std::memory_order_relaxed) > kGapNs;
}

bool can_copy(const MlrMTLTexture* src, const MlrMTLTexture* dst) {
    return src->vk_img.image != VK_NULL_HANDLE && dst->vk_img.image != VK_NULL_HANDLE && src->vk_img.format == dst->vk_img.format &&
           (src->vk_usage == 0 || (src->vk_usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) &&
           (dst->vk_usage == 0 || (dst->vk_usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT));
}

// A draw with one of the functions above, before anything of it is recorded. True: leave it out.
bool on_draw(MlrMTLRenderCommandEncoder* enc, uint8_t kind) {
    if (!bg3fx_temporal_on() || !enc->cmd_buf) return false;
    MlrMTLTexture* dst = enc->fg_color0;
    MlrMTLTexture* const* in = enc->fs_tex_obj;
    if (!dst) {
        if (g_notes.fetch_add(1, std::memory_order_relaxed) < 8) {
            MLR_LOGI(kTag, "BG3FX: pass kind %u has no single colour target; not followed", kind);
        }
        return false;
    }
    Bg3Frame* f = frame_of(enc->cmd_buf);
    std::lock_guard lock(f->mtx);
    if (kind == kLinearDepth) {
        if (in[0] && vk_format_is_depth(in[0]->vk_img.format) && in[0]->width == dst->width && in[0]->height == dst->height &&
            f->n_depths < 6) {
            f->depths[f->n_depths++] = {dst, in[0]};
        }
        return false;
    }
    if (kind == kTaa) {
        MlrMTLTexture *color = in[0], *motion = in[2], *linear = in[3];
        if (!color || !motion || !linear || f->n_scenes >= 4) return false;
        Bg3Frame::Scene s;
        s.image = s.taa = dst;
        s.motion = motion;
        s.w = color->width;
        s.h = color->height;
        for (uint32_t i = 0; i < f->n_depths; ++i) {
            if (f->depths[i].linear == linear) s.depth = f->depths[i].depth;
        }
        const char* why = nullptr;
        uint64_t jitter = 0;
        if (!s.depth) {
            why = "the scene's depth buffer was not seen in this command buffer";
        } else if (dst->width != s.w || dst->height != s.h || s.depth->width != s.w || s.depth->height != s.h) {
            why = "the scene's images differ in size";
        } else if ((motion->width != s.w || motion->height != s.h) && !known(dst)) {
            why = "no velocity (a new scene)";
        } else if (!enc->fs_args.buffers[8] || !read_gpu_qword(enc->fs_args.buffers[8] + 52 * sizeof(float), jitter)) {
            why = "the jitter could not be read";
        }
        if (why) {
            s.depth = nullptr;
            f->scenes[f->n_scenes++] = s;
            if (known(dst)) native_frame(why);
            return false;
        }
        float j[2];
        std::memcpy(j, &jitter, sizeof(j));
        s.jx = -j[0];
        s.jy = j[1];
        s.taa_left_out = known(dst) && can_copy(color, dst);
        s.cut = motion->width != s.w || motion->height != s.h;
        f->scenes[f->n_scenes++] = s;
        if (g_notes.fetch_add(1, std::memory_order_relaxed) < 8) {
            MLR_LOGI(kTag, "BG3FX: scene %llux%llu colour fmt %d motion fmt %d depth fmt %d jitter (%.3f, %.3f) -> %llx%s",
                     static_cast<unsigned long long>(s.w), static_cast<unsigned long long>(s.h),
                     static_cast<int>(color->vk_img.format), static_cast<int>(motion->vk_img.format),
                     static_cast<int>(s.depth->vk_img.format), static_cast<double>(j[0]), static_cast<double>(j[1]),
                     static_cast<unsigned long long>(dst->gpu_id), s.taa_left_out ? " (TAA left out)" : "");
        }
        if (s.taa_left_out) enc->bg3_copy_src = color;
        return s.taa_left_out;
    }
    // A pass over the scene image: follow it into the new one.
    for (uint32_t i = f->n_scenes; i-- > 0;) {
        Bg3Frame::Scene& s = f->scenes[i];
        bool reads = false;
        for (int t = 0; t < 4; ++t) reads |= in[t] && in[t] == s.image;
        if (kind == kTonemap) {
            if (!reads || in[0] != s.image) continue;
            s.hdr = in[0];
            s.fsr_in = dst;
            return false;
        }
        if (dst == s.image) return false;  // in place
        if (reads && dst->width == s.w && dst->height == s.h) {
            s.image = dst;
            return false;
        }
    }
    return false;
}

// The end of a render encoder whose TAA draw was left out: its colour input becomes the scene image.
void copy_scene(MlrMTLCommandBuffer* cb, MlrMTLTexture* src, MlrMTLTexture* dst) {
    RecGuard rg(cb);
    if (cb->cmd == VK_NULL_HANDLE) return;
    upload_run_close_locked(cb);
    VkCommandBuffer cmd = cb->cmd;
    mtlfx::interp_to_home(cmd, src);
    mtlfx::interp_to_home(cmd, dst);
    const VkImageLayout src_home = tex_home_layout(src), dst_home = tex_home_layout(dst);
    VkImageMemoryBarrier ib[2]{};
    for (int i = 0; i < 2; ++i) {
        const MlrMTLTexture* t = i ? dst : src;
        ib[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        ib[i].srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        ib[i].dstAccessMask = i ? VK_ACCESS_TRANSFER_WRITE_BIT : VK_ACCESS_TRANSFER_READ_BIT;
        ib[i].oldLayout = i ? dst_home : src_home;
        ib[i].newLayout = i ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        ib[i].srcQueueFamilyIndex = ib[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ib[i].image = t->vk_img.image;
        ib[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, t->view_base_mip, 1, t->view_base_layer, 1};
    }
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 2, ib);
    VkImageCopy c{};
    c.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, src->view_base_mip, src->view_base_layer, 1};
    c.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, dst->view_base_mip, dst->view_base_layer, 1};
    c.extent = {static_cast<uint32_t>(dst->width), static_cast<uint32_t>(dst->height), 1};
    vkCmdCopyImage(cmd, src->vk_img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst->vk_img.image,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    for (int i = 0; i < 2; ++i) {
        std::swap(ib[i].oldLayout, ib[i].newLayout);
        ib[i].srcAccessMask = i ? VK_ACCESS_TRANSFER_WRITE_BIT : 0;
        ib[i].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    }
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 2, ib);
}
void on_pass_end(MlrMTLRenderCommandEncoder* enc) {
    if (!enc || !enc->bg3_copy_src) return;
    MlrMTLTexture* src = enc->bg3_copy_src;
    enc->bg3_copy_src = nullptr;
    if (enc->cmd_buf && enc->fg_color0) copy_scene(enc->cmd_buf, src, enc->fg_color0);
}

// A dispatch of FSR or FSR_RCAS. True: leave it out.
bool on_dispatch(MlrMTLComputeCommandEncoder* enc, uint8_t kind) {
    if (!enc->cmd_buf) return false;
    MlrMTLTexture* const* t = enc->cs_tex_obj;
    Bg3Frame* f = frame_of(enc->cmd_buf);
    std::lock_guard lock(f->mtx);
    if (!bg3fx_temporal_on()) {
        // Turned off in the middle of a frame: a frame that began without FSR ends without it.
        for (uint32_t i = 0; i < f->n_scenes; ++i) {
            if (kind == kRcas && f->scenes[i].fsr_left_out && t[0] == f->scenes[i].scaled) return true;
        }
        return false;
    }
    if (kind == kFsr) {
        for (uint32_t i = f->n_scenes; i-- > 0;) {
            Bg3Frame::Scene& s = f->scenes[i];
            if (!t[0] || t[0] != s.fsr_in) continue;
            s.scaled = t[1];
            s.fsr_left_out = s.taa_left_out && s.depth && s.hdr && t[1];
            if (s.fsr_left_out && after_gap()) {
                s.prime = true;
                s.fsr_left_out = false;
            }
            return s.fsr_left_out;
        }
        // Without TAA in the game's options there is no scene to follow: nothing to say more than once.
        native_frame(f->n_scenes ? "FSR's input is not the followed scene image"
                                 : "no TAA pass in this command buffer (the game's Anti-Aliasing must be TAA)");
        forget_all();
        return false;
    }
    for (uint32_t i = f->n_scenes; i-- > 0;) {
        Bg3Frame::Scene& s = f->scenes[i];
        if (!t[0] || t[0] != s.scaled || !t[2]) continue;
        if (s.prime) {
            f->pending = &s;
            f->out = t[2];
            return false;
        }
        if (!s.fsr_left_out) {
            if (s.depth && s.hdr) remember(s.taa);  // the whole way was followed: from its next frame on
            g_restart.store(true, std::memory_order_relaxed);
            return false;
        }
        f->pending = &s;
        f->out = t[2];
        return true;
    }
    return false;
}

// The scaler for this size and these formats. With all four taken, the one not asked for the longest makes room (up to
// 0.5.82 there was none for a fifth: the player who tried five resolutions got the game's FSR 1 back until the next start).
MlrMTLFXScaler* scaler_for(const Bg3Frame::Scene& s, const MlrMTLTexture* out) {
    std::lock_guard lock(g_mtx);
    int at = 0;
    for (int i = 0; i < 4; ++i) {
        MlrMTLFXScaler* sc = g_scalers[i];
        if (sc && sc->desc.in_w == s.w && sc->desc.in_h == s.h && sc->desc.out_w == out->width && sc->desc.out_h == out->height &&
            sc->desc.color_fmt == s.hdr->mtl_pixel_format && sc->desc.depth_fmt == s.depth->mtl_pixel_format &&
            sc->desc.output_fmt == out->mtl_pixel_format) {
            g_scaler_used[i] = ++g_scaler_uses;
            return sc;
        }
        if (g_scaler_used[i] < g_scaler_used[at]) at = i;  // 0 = never used: the free ones come first
    }
    if (g_scalers[at]) {
        objc::release_object(std::exchange(g_scalers[at], nullptr));
        const Extra old = std::exchange(g_extras[at], Extra{});
        if (old.still) objc::release_object(old.still);
        if (old.unseen) objc::release_object(old.unseen);
    }
    {
        auto* n = alloc_with_defaults<MlrMTLFXScaler>(g_cls_fx_temporal);
        if (!n) return nullptr;
        n->temporal = true;
        n->desc.in_w = s.w;
        n->desc.in_h = s.h;
        n->desc.out_w = out->width;
        n->desc.out_h = out->height;
        n->desc.color_fmt = s.hdr->mtl_pixel_format;
        n->desc.depth_fmt = s.depth->mtl_pixel_format;
        n->desc.motion_fmt = s.motion ? s.motion->mtl_pixel_format : 0;
        n->desc.output_fmt = out->mtl_pixel_format;
        n->reset = true;
        MLR_LOGI(kTag, "BG3FX: the temporal upscaler replaces FSR 1: %llux%llu -> %llux%llu",
                 static_cast<unsigned long long>(s.w), static_cast<unsigned long long>(s.h),
                 static_cast<unsigned long long>(out->width), static_cast<unsigned long long>(out->height));
        objc::set_object_dtor(n, +[](objc::ObjcObject* o) { mtlfx::release_images(static_cast<MlrMTLFXScaler*>(o)); });
        g_scalers[at] = n;
        g_scaler_used[at] = ++g_scaler_uses;
        return n;
    }
}

MlrMTLTexture* new_texture(uint64_t format, uint64_t w, uint64_t h) {
    auto* d = static_cast<MlrMTLTextureDescriptor*>(texdesc_2d(nullptr, nullptr, format, w, h, false));
    if (!d) return nullptr;
    d->usage = 7;             // shader read, shader write, render target
    d->resource_options = 2u << 4;  // private
    auto* t = static_cast<MlrMTLTexture*>(dev_new_texture(g_default_device, nullptr, d));
    return t && t->vk_img.image != VK_NULL_HANDLE ? t : nullptr;
}
Extra* extra_of(const MlrMTLFXScaler* sc) {
    std::lock_guard lock(g_mtx);
    for (int i = 0; i < 4; ++i) {
        if (g_scalers[i] == sc) return &g_extras[i];
    }
    return nullptr;
}
void clear_to_zero(MlrMTLCommandBuffer* cb, MlrMTLTexture* t) {
    RecGuard rg(cb);
    if (cb->cmd == VK_NULL_HANDLE) return;
    upload_run_close_locked(cb);
    mtlfx::interp_to_home(cb->cmd, t);
    const VkImageLayout home = tex_home_layout(t);
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.oldLayout = home;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = t->vk_img.image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cb->cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    const VkClearColorValue zero{};
    vkCmdClearColorImage(cb->cmd, t->vk_img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &b.subresourceRange);
    std::swap(b.oldLayout, b.newLayout);
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
    vkCmdPipelineBarrier(cb->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
}

// The end of the compute encoder whose FSR kernels were left out.
void on_compute_end(MlrMTLComputeCommandEncoder* enc) {
    if (!enc || !enc->cmd_buf || !enc->cmd_buf->bg3) return;
    Bg3Frame* f = enc->cmd_buf->bg3;
    Bg3Frame::Scene s;
    MlrMTLTexture* out = nullptr;
    {
        std::lock_guard lock(f->mtx);
        if (!f->pending) return;
        s = *f->pending;
        out = f->out;
        f->pending = nullptr;
    }
    MlrMTLFXScaler* sc = scaler_for(s, out);
    Extra* extra = sc ? extra_of(sc) : nullptr;
    if (extra && s.cut) {
        if (!extra->still) extra->still = new_texture(65, s.w, s.h);  // RG16Float
        s.motion = extra->still;
        if (s.motion) clear_to_zero(enc->cmd_buf, s.motion);
    }
    if (extra && s.prime) {
        if (!extra->unseen) extra->unseen = new_texture(out->mtl_pixel_format, out->width, out->height);
        out = extra->unseen;
    }
    bool done = false;
    if (sc && s.motion && out) {
        sc->color = s.hdr;
        sc->depth = s.depth;
        sc->motion = s.motion;
        sc->output = out;
        sc->jitter_x = s.jx;
        sc->jitter_y = s.jy;
        sc->mv_scale_x = sc->mv_scale_y = -1.0f;  // the game: current minus previous, in pixels
        sc->depth_reversed = true;
        sc->pre_exposure = 1.0f;
        const bool restart = g_restart.exchange(false, std::memory_order_relaxed);
        if (restart || s.cut || s.prime) sc->reset = true;
        g_last_ns.store(steady_now_ns(), std::memory_order_relaxed);
        if (s.cut || s.prime) {
            const uint64_t c = g_cuts.fetch_add(1, std::memory_order_relaxed) + 1;
            if (c <= 12 || (c & (c - 1)) == 0) {
                MLR_LOGI(kTag, "BG3FX: the upscaler starts over (#%llu): %s", static_cast<unsigned long long>(c),
                         s.prime ? "frames it did not see; this one shows the game's FSR 1" : "a camera cut");
            }
        }
        const uint64_t before = sc->encodes;
        mtlfx::encode(sc, enc->cmd_buf);
        done = sc->encodes != before;
        sc->color = sc->depth = sc->motion = sc->output = nullptr;
    }
    if (!done) {
        // One frame is lost; from the next one on the game's own TAA and FSR 1 run.
        g_bg3fx_temporal.store(false, std::memory_order_relaxed);
        forget_all();
        MLR_LOGE(kTag, "BG3FX: the temporal upscaler %s: the game's TAA and FSR 1 run from now on",
                 sc ? "could not encode a frame" : "could not be made");
        return;
    }
    const uint64_t n = g_frames.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n == 1 || (n >= 1024 && (n & (n - 1)) == 0)) {
        MLR_LOGI(kTag, "BG3FX: %llu frames upscaled in place of FSR 1 (%llu kept the game's)", static_cast<unsigned long long>(n),
                 static_cast<unsigned long long>(g_native.load(std::memory_order_relaxed)));
    }
}

}  // namespace bg3fx
