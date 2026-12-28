// metal_runtime.cpp, part: a pass that draws the scene and the interface over it is ended between the two, so that the frame
// generation gets the scene without the interface (scene_rule::between_draws; FSR 3.1, Auto-HUDLess). Included by
// metal_runtime.cpp inside its anonymous namespace, before the render encoder.
//
// Without that picture the interface has to be found in the frames themselves (the pass kFiHudMask), which is a guess: what
// it misses is dragged along with the scene, what it takes for interface by mistake leaves pieces of the wrong frame.

namespace scene_split {

std::atomic<uint64_t> g_ended{0};

// While a pass begins: whether it may be ended later on for the copy (its colours are kept: `kept`).
bool may_come(const MlrMTLRenderCommandEncoder* enc, bool kept, bool parallel, bool probe, uint32_t n_color, bool has_depth) {
    const MlrMTLTexture* t = enc->fg_color0;
    return kept && t && t->fg_drawable && !enc->fg_color0_load && !parallel && !probe && n_color == 1 && !has_depth &&
           !enc->split && !enc->vis_buf && enc->shadow3d_n == 0 && enc->resolve_n == 0 && enc->cpu_fill_n == 0 && !trail::g_on &&
           __atomic_load_n(&t->fg_hudless_seq, __ATOMIC_RELAXED) == 0 && fsr_hudless_due(t);
}

bool blends(const MlrMTLRenderPipelineState* pso) { return pso->blend[0].blendEnable && pso->blend[0].colorWriteMask != 0; }

// The first draw of such a pass is being recorded.
void first_draw_locked(MlrMTLRenderCommandEncoder* enc) {
    enc->scene_drawn = true;
    const VkViewport& v = enc->cur_vp;
    const float w = static_cast<float>(enc->pass_w), h = static_cast<float>(enc->pass_h);
    const VkRect2D& c = enc->cur_sc;
    enc->scene_fills = enc->active_pso && !blends(enc->active_pso) && v.x <= 0.0f && v.x + v.width >= w &&
                       std::min(v.y, v.y + v.height) <= 0.0f && std::max(v.y, v.y + v.height) >= h && c.offset.x <= 0 &&
                       c.offset.y <= 0 && c.offset.x + static_cast<int64_t>(c.extent.width) >= enc->pass_w &&
                       c.offset.y + static_cast<int64_t>(c.extent.height) >= enc->pass_h;
}

// setRenderPipelineState:, before the pipeline is looked at and outside the recording lock (the copy takes the lock itself).
// What is bound and set in the command buffer stays.
void before_pipeline(MlrMTLRenderCommandEncoder* enc, const MlrMTLRenderPipelineState* pso) {
    const auto at = scene_rule::between_draws(enc->prof_draws, enc->prof_verts, enc->scene_drawn && enc->scene_fills, blends(pso));
    if (at == scene_rule::Between::kNotYet) return;
    const VkRenderPass again = std::exchange(enc->scene_again, VK_NULL_HANDLE);
    MlrMTLCommandBuffer* cb = enc->cmd_buf;
    if (at == scene_rule::Between::kNever || !enc->in_render_pass || enc->rec != cb) return;
    {
        RecGuard rg(cb);
        if (cb->cmd == VK_NULL_HANDLE) return;
        vkCmdEndRenderPass(cb->cmd);
    }
    fsr_note_pass_end(enc->fg_color0, false, enc->prof_draws);
    fsr_maybe_capture_hudless(cb, enc->fg_color0);
    {
        RecGuard rg(cb);
        VkRenderPassBeginInfo bi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};  // everything is loaded: no clear values
        bi.renderPass = again;
        bi.framebuffer = enc->active_fb;
        bi.renderArea = enc->overlap_area;
        vkCmdBeginRenderPass(cb->cmd, &bi, VK_SUBPASS_CONTENTS_INLINE);
        enc->active_render_pass = again;
        enc->joined = enc->overlapping = false;
        if (pass_overlap::on()) cb->overlap_chain.pass_began(false);
    }
    if (g_ended.fetch_add(1, std::memory_order_relaxed) == 0) {
        MLR_LOGI(kTag, "FSR frame generation: Auto-HUDLess: the game draws its interface in the pass that draws the scene "
                 "(%ux%u): the pass is ended between the two for the copy", enc->pass_w, enc->pass_h);
    }
}

// A pass into the drawable is over, and this frame's scene has not been copied out of it. A row of such passes, twice in a run,
// tells how the game puts its picture together (Lies of P, log of 2026-12-26: caught in one frame of two, the other kind unknown).
void pass_ended(const MlrMTLRenderCommandEncoder* enc) {
    static std::atomic<uint32_t> s_passes{0};
    const MlrMTLTexture* t = enc->fg_color0;
    if (!t || !t->fg_drawable || !fsr_hudless_due(t)) return;
    const uint32_t n = s_passes.fetch_add(1, std::memory_order_relaxed);
    if ((n < 600 || n >= 610) && (n < 6000 || n >= 6010)) return;
    const MlrMTLRenderPipelineState* last = enc->active_pso;
    MLR_LOGI(kTag, "FSR frame generation: Auto-HUDLess: pass %u into the drawable without a copy of the scene: %ux%u, %s, %u draws of %llu "
             "vertices, last pipeline '%s' / '%s' %s; %s", n, enc->pass_w, enc->pass_h, enc->fg_color0_load ? "loads" : "does not load",
             enc->prof_draws, static_cast<unsigned long long>(enc->prof_verts), last ? fn_name_or(last->vertex_fn, "none") : "none",
             last ? fn_name_or(last->fragment_fn, "none") : "none", last && blends(last) ? "blends" : "does not blend",
             !enc->scene_could ? "could not be ended" : enc->scene_fills ? "the first draw fills it" : "the first draw does not fill it");
}

}  // namespace scene_split
