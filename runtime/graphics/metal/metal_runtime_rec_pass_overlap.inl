// metal_runtime.cpp, part: vertex work of a render pass beside the fragment work of the pass before it, on Arm's Mali
// (metal_runtime_pass_overlap.hpp says when that is allowed and why it helps; MACHLATOR_PASS_OVERLAP=1, off by default).
// Included by metal_runtime.cpp inside its anonymous namespace, before the render encoder.

namespace pass_overlap {

using namespace gfx::metal::pass_overlap;  // the decisions (this one is inside the anonymous namespace)

std::mutex g_mtx;  // g_history
History g_history;
std::atomic<uint64_t> g_passes{0}, g_overlapping{0}, g_begun_again{0};

// Asked first when a pass begins: the GPU is known by then.
bool on() {
    static const bool s_on = [] {
        if (!env_flag("MACHLATOR_PASS_OVERLAP")) return false;
        const bool mali = group_parts::on_mali();
        MLR_LOGW(kTag, "Pass overlap (MACHLATOR_PASS_OVERLAP=1): %s",
                 mali ? "vertex work does not wait for the pass before where nothing it reads can come from there"
                      : "not on this GPU, only Arm's Mali has separate queues for vertex and fragment work");
        return mali;
    }();
    return s_on;
}

// What the function reads and writes; its words are read back once if they are only on the disk.
uint8_t fn_access(MlrMTLFunction* fn) {
    if (!fn) return kLooked;
    uint8_t a = fn->memory_access.load(std::memory_order_relaxed);
    if (a != kNotLooked) return a;
    std::vector<uint32_t> words;
    a = group_parts::words_of(fn, words) ? access_of(words) : kAll;
    fn->memory_access.store(a, std::memory_order_relaxed);
    return a;
}

// setRenderPipelineState: with the switch on, outside the recording lock, because the words may have to be read.
void look_at(const MlrMTLRenderPipelineState* pso) {
    fn_access(pso->vertex_fn);
    fn_access(pso->fragment_fn);
}

// The vertex stages from here on wait for all fragment work so far. In a pass that began without that it takes an end and a
// new beginning; what is bound and set in the command buffer stays (no query is open: such passes begin with the wait).
void wait_locked(MlrMTLRenderCommandEncoder* enc) {
    if (!on()) return;
    MlrMTLRenderCommandEncoder* const root = enc->parallel_child && enc->parallel_root ? enc->parallel_root : enc;
    if (enc->rec != root->cmd_buf) return;  // a secondary command buffer: its pass began with the wait
    root->overlap_needed_wait = true;
    if (!root->overlapping || !root->in_render_pass) return;
    root->overlapping = false;
    VkCommandBuffer cmd = root->cmd_buf->cmd;
    vkCmdEndRenderPass(cmd);
    VkRenderPassBeginInfo bi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    bi.renderPass = root->overlap_again;
    bi.framebuffer = root->active_fb;
    bi.renderArea = root->overlap_area;
    vkCmdBeginRenderPass(cmd, &bi, VK_SUBPASS_CONTENTS_INLINE);
    root->active_render_pass = root->overlap_again;
    root->cmd_buf->overlap_chain.pass_began(false);
    if (root->overlap_fragments_wrote) root->cmd_buf->overlap_chain.fragments_wrote();  // its pipeline may be drawn with again
    g_begun_again.fetch_add(1, std::memory_order_relaxed);
}

// Before a draw is recorded (apply_raster_state_locked), when its pipeline state is another than the last draw's.
void before_draw_locked(MlrMTLRenderCommandEncoder* enc) {
    const MlrMTLRenderPipelineState* pso = enc->active_pso;
    if (!pso) return;
    // Object and mesh functions are not looked at: they are taken to read images.
    if (pso->mesh || vertices_wait(fn_access(pso->vertex_fn))) wait_locked(enc);
    MlrMTLRenderCommandEncoder* const root = enc->parallel_child && enc->parallel_root ? enc->parallel_root : enc;
    if (enc->rec == root->cmd_buf && fragments_write(fn_access(pso->fragment_fn))) {
        root->overlap_fragments_wrote = true;  // for the rest of the pass
        root->cmd_buf->overlap_chain.fragments_wrote();
    }
}

// After vkCmdEndRenderPass and what follows it. `left_more`: copies or query results were recorded behind the pass.
void pass_ended_locked(MlrMTLRenderCommandEncoder* enc, bool left_more) {
    if (enc->overlap_blind || left_more) enc->cmd_buf->overlap_chain.other_work();
    if (!enc->overlap_blind) {
        std::lock_guard lock(g_mtx);
        g_history.ended(enc->att_hash, enc->overlap_needed_wait);
    }
}

bool known_not_to_wait(uint64_t pass) {
    std::lock_guard lock(g_mtx);
    return g_history.may_overlap(pass);
}

void count_pass(bool overlapping) {
    if (overlapping) g_overlapping.fetch_add(1, std::memory_order_relaxed);
    const uint64_t n = g_passes.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n < 1024 || (n & (n - 1)) != 0) return;
    MLR_LOGI(kTag, "Pass overlap: %llu of %llu passes began beside the fragment work before them, %llu had to begin again",
             static_cast<unsigned long long>(g_overlapping.load(std::memory_order_relaxed)),
             static_cast<unsigned long long>(n), static_cast<unsigned long long>(g_begun_again.load(std::memory_order_relaxed)));
}

// The texture's memory is a buffer's: what a pass draws into it, a vertex shader can read as bytes.
bool in_a_buffer(const MlrMTLTexture* t) {
    for (; t; t = t->parent) {
        if (t->tbuf_backing) return true;
    }
    return false;
}

}  // namespace pass_overlap