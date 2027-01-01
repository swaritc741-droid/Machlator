// metal_runtime.cpp, part: an encoder that goes on with the render pass of the one before it (MACHLATOR_JOIN_PASSES=1, off
// by default). Included by metal_runtime.cpp inside its anonymous namespace, before the render encoder.
//
// Games that record on several threads end an encoder and begin the next one on the same attachments, all of them loaded
// (Path of Exile 2: 9 to 10 times a frame). Drawn in tiles, each such break writes every attachment out to memory and reads
// it back; Turnip without tiles still waits for the GPU to run dry and cleans its colour cache at each. Metal's own advice
// for its tile-based GPUs is to have one encoder there, and Vulkan's drivers cannot join two passes by themselves.
//
// The end of a pass is therefore put off (CmdHandle::left_open): the next encoder goes on with it, or whatever else is
// recorded ends it first. What the break did besides ordering the attachments' own reads and writes:
//   * memory that shaders of the first encoder wrote became visible: a pass whose shaders write memory is not left open;
//   * shaders of the second encoder that write memory came after the first one's reads: at the first such draw the pass is
//     ended and the encoder's own begins (own_pass_locked);
//   * the attachments could be sampled by the second encoder, although it draws into them as well (a depth buffer it only
//     tests against, for soft particles). Metal does not promise that, but it works there, and with bindless textures it
//     cannot be seen here. That is why this is a switch and not the rule.

namespace pass_join {

std::atomic<uint64_t> g_passes{0}, g_joined{0}, g_parted{0};
// Passes on the attachments of the one before them that did not go on with it, by the first reason.
std::atomic<uint64_t> g_was_ended{0}, g_not_loaded{0}, g_asks{0}, g_other{0};

bool on() {
    static const bool s_on = [] {
        const bool v = env_flag("MACHLATOR_JOIN_PASSES");
        if (v) MLR_LOGW(kTag, "Joined passes (MACHLATOR_JOIN_PASSES=1): encoders on the same attachments share a render pass");
        return v;
    }();
    return s_on;
}

// Every aspect the attachment has is loaded, from the layout the pass before left it in / stored.
bool loads(const VkAttachmentDescription& ad) {
    const bool ds = vk_format_is_depth(ad.format);
    return ad.initialLayout == ad.finalLayout &&
           ((ds && !vk_format_has_depth(ad.format)) || ad.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD) &&
           (!ds || !vk_format_has_stencil(ad.format) || ad.stencilLoadOp == VK_ATTACHMENT_LOAD_OP_LOAD);
}
bool stores(const VkAttachmentDescription& ad) {
    const bool ds = vk_format_is_depth(ad.format);
    return ((ds && !vk_format_has_depth(ad.format)) || ad.storeOp == VK_ATTACHMENT_STORE_OP_STORE) &&
           (!ds || !vk_format_has_stencil(ad.format) || ad.stencilStoreOp == VK_ATTACHMENT_STORE_OP_STORE);
}

// Passes nothing but draws goes into or behind: no copies, secondary command buffers, diagnostics. Queries: vis_slots.hpp.
bool plain(const MlrMTLRenderCommandEncoder* enc) {
    return !enc->overlap_blind && !enc->probe_pass && !enc->split && !enc->is_swapchain_pass &&
           !enc->active_sig.fetch && enc->shadow3d_n == 0 && enc->resolve_n == 0 && enc->cpu_fill_n == 0 && !trail::g_on &&
           !bc_wanted(enc->cmd_buf);
}

bool expected_to_ask(uint64_t att_hash);  // for visibility results; metal_runtime_rec_render_encoder.inl

// vkCmdEndRenderPass, or not yet. The caller holds the recording lock, as for every use of the handle.
void end_or_leave_open_locked(MlrMTLRenderCommandEncoder* enc) {
    MlrMTLCommandBuffer* cb = enc->cmd_buf;
    if (on() && enc->join_kept && !enc->join_wrote && plain(enc) &&
        vis_may_stay_open(enc->vis_next.load(std::memory_order_relaxed), enc->vis_slots != nullptr)) {
        cb->open_area = enc->overlap_area;
        cb->open_layers = enc->join_layers;
        cb->open_sig = enc->active_sig;
        cb->open_overlap_again = enc->overlapping ? enc->overlap_again : VK_NULL_HANDLE;
        cb->cmd.left_open = true;
        return;
    }
    vkCmdEndRenderPass(cb->cmd);
}

// In front of vkCmdBeginRenderPass, all of the pass being known: true = it goes on in the one left open.
bool go_on_locked(MlrMTLRenderCommandEncoder* enc, uint64_t att_hash, bool all_loaded) {
    if (!on()) return false;
    MlrMTLCommandBuffer* cb = enc->cmd_buf;
    const VkRect2D &a = cb->open_area, &b = enc->overlap_area;
    // The hash names the views, the signature the slots they are bound to.
    const bool same = cb->last_rp_att_hash == att_hash, open = cb->cmd.left_open;
    const bool vis_ok = !same || !open || vis_may_go_on(enc->vis_buf != nullptr, enc->vis_buf && expected_to_ask(att_hash));
    enc->joined = open && all_loaded && plain(enc) && same && vis_ok && cb->open_sig == enc->active_sig &&
                  cb->open_layers == enc->join_layers && a.offset.x == b.offset.x && a.offset.y == b.offset.y && a.extent.width == b.extent.width && a.extent.height == b.extent.height;
    if (enc->joined) {
        cb->cmd.left_open = false;
        // pass_overlap: a pass of its own would begin with the wait; until then what the open pass did counts, so that a
        // vertex function that reads images still gets its wait (pass_overlap::wait_locked).
        if (enc->overlapping) enc->active_render_pass = enc->overlap_again;
        enc->overlapping = cb->open_overlap_again != VK_NULL_HANDLE;
        enc->overlap_again = cb->open_overlap_again;
        g_joined.fetch_add(1, std::memory_order_relaxed);
    } else if (same) {
        (!open ? g_was_ended : !all_loaded ? g_not_loaded : !vis_ok ? g_asks : g_other).fetch_add(1, std::memory_order_relaxed);
    }
    const uint64_t n = g_passes.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n >= 1024 && (n & (n - 1)) == 0) {
        MLR_LOGI(kTag, "Joined passes: %llu of %llu went on with the pass before them, %llu of those had to part again | on "
                 "the same attachments and not joined: %llu (the pass before had ended), %llu (not all loaded), %llu (asks for visibility), %llu (other)",
                 static_cast<unsigned long long>(g_joined.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(n), static_cast<unsigned long long>(g_parted.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_was_ended.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_not_loaded.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_asks.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_other.load(std::memory_order_relaxed)));
    }
    return enc->joined;
}

// A joined encoder begins its own pass after all.
void own_pass_locked(MlrMTLRenderCommandEncoder* enc) {
    if (!enc->joined || !enc->in_render_pass) return;
    enc->joined = false;
    enc->overlapping = false;  // active_render_pass begins with the wait
    VkCommandBuffer cmd = enc->cmd_buf->cmd;
    vkCmdEndRenderPass(cmd);
    VkRenderPassBeginInfo bi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};  // everything is loaded: no clear values
    bi.renderPass = enc->active_render_pass;
    bi.framebuffer = enc->active_fb;
    bi.renderArea = enc->overlap_area;
    vkCmdBeginRenderPass(cmd, &bi, VK_SUBPASS_CONTENTS_INLINE);
    enc->cmd_buf->overlap_chain.pass_began(false);
    g_parted.fetch_add(1, std::memory_order_relaxed);
}

// Its shaders (or the runtime's own, icb) write memory from here on.
void writes_locked(MlrMTLRenderCommandEncoder* enc) {
    if (!on()) return;
    MlrMTLRenderCommandEncoder* const root = enc->parallel_child && enc->parallel_root ? enc->parallel_root : enc;
    if (enc->rec != root->cmd_buf) return;  // a secondary command buffer: such a pass is neither joined nor left open
    root->join_wrote = true;
    own_pass_locked(root);
}

// Before a draw whose pipeline state is another than the last draw's.
void before_draw_locked(MlrMTLRenderCommandEncoder* enc) {
    const MlrMTLRenderPipelineState* pso = enc->active_pso;
    if (!pso) return;
    if (pso->mesh) return writes_locked(enc);  // object and mesh functions are not looked at
    if (((pass_overlap::fn_access(pso->vertex_fn) | pass_overlap::fn_access(pso->fragment_fn)) &
         machlator::gfx::metal::pass_overlap::kWritesMemory) != 0) {
        writes_locked(enc);
    }
}

}  // namespace pass_join