// metal_runtime.cpp, part: occlusion results written by the draws themselves (MACHLATOR_VIS_MARK, off by default). Included by
// metal_runtime.cpp inside its anonymous namespace, after the render encoder.
//
// Unreal asks about hundreds of boxes a frame, each with a result slot of its own, so each took a query of the GPU: on Adreno
// a query's begin and end wait for the samples counted so far. With the switch no query is begun when the game opens a slot.
// The first draw under it decides:
//   * it cannot do anything but be tested against the depth (vis_draw_can_mark): it is drawn with a variant of its pipeline
//     whose fragment shader writes the slot's eight bytes in the pool's `marks`, by an address in the push constants. What is
//     run after the tests (early_fragment_tests) was seen;
//   * anything else, and a draw whose variant is not built yet: the query is begun now, in front of it.
// A slot that was marked and then gets a draw that cannot mark answers "visible", which only costs culling. A slot without
// draws keeps the zero its place was cleared to. Every draw comes by before_draw_locked, so one that knows nothing of marks
// (tessellation, mesh functions, whatever comes later) begins the query and is counted.
//
// 1: Counting is answered with the number of samples, as Metal says. 2: with 1; no atomic is needed for that, and it is
// enough for a game that asks whether there were any.

namespace vis_mark {

enum How : uint8_t {
    kQuery = 0,     // by its query, which is open
    kUndecided,     // no draw has come yet
    kByDraws,       // by the marks
    kVisible,       // some draws marked and one could not
};

std::atomic<uint64_t> g_by_draws{0}, g_by_query{0}, g_mixed{0};

bool on() { return static_cast<bool>(g_vis_mark) && pc_tail_on(); }

VkDeviceAddress slot_address(const VisQueryPool* p, uint32_t query) {
    return p && p->marks.device_address ? p->marks.device_address + VkDeviceSize{8} * query : 0;
}

// Outside the pass, where the pass's queries are reset: their marks are cleared too.
void clear_locked(VkCommandBuffer cmd, VisQueryPool* p, uint32_t first, uint32_t count) {
    if (!on() || p->marks_failed) return;
    if (p->marks.buffer == VK_NULL_HANDLE) {
        const VkBufferUsageFlags use = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (!g_vk->create_buffer(VkDeviceSize{8} * kVisPoolQueries, use, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, p->marks) ||
            p->marks.device_address == 0) {
            if (p->marks.buffer != VK_NULL_HANDLE) g_vk->destroy_buffer(p->marks);
            p->marks = {};
            p->marks_failed = true;
            MLR_LOGW(kTag, "Occlusion marks: no buffer for them, the GPU's queries answer");
            return;
        }
    }
    vkCmdFillBuffer(cmd, p->marks.buffer, VkDeviceSize{8} * first, VkDeviceSize{8} * count, 0);
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
}

bool can_mark(const MlrMTLRenderCommandEncoder* enc) {
    const MlrMTLRenderPipelineState* pso = enc->active_pso;
    if (!pso || !g_dyn_ds.ok || g_no_depth || enc->is_swapchain_pass || enc->dp_pass != 0) return false;
    const MlrMTLFunction* fs = pso->fragment_fn;
    const DepthStencilValues& ds = enc->raster.ds;
    VisDraw d;
    d.plain_pipeline = !pso->tess && !pso->mesh && !pso->fetch && pso->rasterization_enabled && pso->vertex_fn && !pso->vertex_fn->is_fallback;
    d.only_colours = !fs || (fs->frag_no_effects && !fs->is_fallback);
    for (uint32_t i = 0; fs && i < kMaxColorAttachments; ++i) {
        d.colours_written |= pso->sig.color[i] != VK_FORMAT_UNDEFINED && pso->blend[i].colorWriteMask != 0;
    }
    d.alpha_to_coverage = pso->blend.alpha_to_coverage;
    d.depth_tested = vk_format_has_depth(enc->active_sig.ds) && ds.depth_cmp != 7;
    d.depth_written = ds.depth_write;
    d.samples = enc->active_sig.samples;
    d.pixels_a_fragment = g_vrs_size && enc->vrs_rate > 1 ? enc->vrs_rate : 1;
    return vis_draw_can_mark(d);
}

// Before a draw of triangles takes the recording lock (class_pipeline): the marking variant of its pipeline, or null when it
// is to be counted by the query. Never waits for the variant.
VkPipeline pipeline_for(MlrMTLRenderCommandEncoder* enc) {
    enc->vis_mark_pipe = VK_NULL_HANDLE;
    if (enc->vis_active == 0 || (enc->vis_how != kUndecided && enc->vis_how != kByDraws)) return VK_NULL_HANDLE;
    if (slot_address(vis_owner(enc)->vis_pool, enc->vis_active - 1) == 0 || !can_mark(enc)) return VK_NULL_HANDLE;
    const bool count = enc->vis_active_mode == 2 /* Counting */ && g_vis_mark.value() == 1;
    enc->vis_mark_pipe = draw_variant(enc, enc->active_pso, count ? DrawVariant::kMarkCount : DrawVariant::kMarkSeen);
    return enc->vis_mark_pipe;
}

// The query of the open slot begins in rec->cmd.
void begin_query_locked(MlrMTLRenderCommandEncoder* enc) {
    const VkQueryControlFlags fl =
        enc->vis_active_mode == 2 /* Counting */ && g_vk->occlusion_precise_enabled() ? VK_QUERY_CONTROL_PRECISE_BIT : 0;
    vkCmdBeginQuery(enc->rec->cmd, vis_owner(enc)->vis_pool->pool, enc->vis_active - 1, fl);
}

// Every draw, before its state is recorded, with the pipeline it is drawn with (apply_raster_state_locked); a slot is open
// and its query is not.
void before_draw_locked(MlrMTLRenderCommandEncoder* enc, VkPipeline by_class) {
    if (enc->vis_active == 0 || enc->vis_how == kVisible) return;
    MlrMTLRenderCommandEncoder* owner = vis_owner(enc);
    const uint32_t query = enc->vis_active - 1;
    if (by_class != VK_NULL_HANDLE && by_class == std::exchange(enc->vis_mark_pipe, VK_NULL_HANDLE)) {
        if (enc->vis_how == kUndecided) g_by_draws.fetch_add(1, std::memory_order_relaxed);
        enc->vis_how = kByDraws;
        push_tail_locked(enc->rec, kPcVisSlotAt, slot_address(owner->vis_pool, query));
        return;
    }
    std::lock_guard lock(g_vis_mtx);
    if (enc->vis_how == kUndecided) {
        begin_query_locked(enc);
        enc->vis_how = kQuery;
        if (owner->vis_slots) vis_answer_by_query(*owner->vis_slots, query);
        g_by_query.fetch_add(1, std::memory_order_relaxed);
    } else {
        enc->vis_how = kVisible;
        if (owner->vis_slots) vis_answer_visible(*owner->vis_slots, query);
        g_mixed.fetch_add(1, std::memory_order_relaxed);
    }
}

// One line per perf window, below the one of the queries (vis_stats_line).
void stats_line(double secs) {
    if (!on()) return;
    static uint64_t s_draws = 0, s_query = 0, s_mixed = 0;
    const uint64_t draws = g_by_draws.load(std::memory_order_relaxed), query = g_by_query.load(std::memory_order_relaxed),
                   mixed = g_mixed.load(std::memory_order_relaxed);
    MLR_LOGI(kTag, "Occlusion marks %.1fs: %llu slots marked by their draws, %llu counted by a query after all, %llu of the marked "
             "answer \"visible\" because a later draw could not mark", secs, static_cast<unsigned long long>(draws - s_draws),
             static_cast<unsigned long long>(query - s_query), static_cast<unsigned long long>(mixed - s_mixed));
    s_draws = draws;
    s_query = query;
    s_mixed = mixed;
}

}  // namespace vis_mark
