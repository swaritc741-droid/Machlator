// metal_runtime.cpp, part: runs of small draws recorded as one (MACHLATOR_DRAW_MERGE, off by default). Included by
// metal_runtime.cpp inside its anonymous namespace, after the draws that are put off.
//
// Unreal fills the volume of its fog slice by slice: for each fog volume or light one draw of a few triangles for each slice it
// touches, into a layered target without depth. Between two of them only the vertex function's buffers 7 and 8 and one
// attribute with a value per draw change. Each draw makes the GPU load all of its constants again. Here the first one is
// recorded as an instanced, indirect draw with a table that has those three addresses for each instance, and with a vertex
// function that takes them from there (spirv_draw_merge.hpp). The next draw of the same kind only adds its line to the table
// and one to the instance count, both in memory of the command buffer the GPU has not got yet.
//
// A draw joins a run when everything else is the same, down to the bytes of the argument tables, and when nothing was recorded
// behind the run but runs (draw_seq). Where the colours are only added up, the order of draws does not matter: then several
// runs stay open side by side, for a game that takes turns between two pipelines. Added up in another order, a sum of
// floating point numbers can differ in its last bit.
//
// Shaders that write memory are never merged (patched), nor is a draw anything looks at one by one: occlusion queries, the
// probes and checks of the Debug tab.

namespace draw_merge {

constexpr uint32_t kMostDraws = 96, kEntryBytes = 32, kTableAt = 64, kMostIndices = 64;
constexpr uint32_t kDrawsBeforeBuild = 30;  // a pipeline state gets its variant after so many draws that could be merged

std::atomic<uint64_t> g_runs{0}, g_joined{0};

bool on() { return static_cast<bool>(g_draw_merge) && pc_tail_on(); }

// What can be said when the state is looked at first. The rest is up to its vertex function and to each draw.
struct PsoState {
    std::shared_ptr<Shader> shader;  // null: never
    uint32_t attr_offset = 0;
    bool any_order = false;
    std::atomic<uint32_t> draws{0};
    bool has_attr() const { return shader->attr_location != kNoMergeAttr; }
};

// Is a colour that is drawn only added to what is there?
bool only_adds(const VkPipelineColorBlendAttachmentState& c) {
    const auto adds = [](VkBlendOp op, VkBlendFactor src, VkBlendFactor dst) {
        return op == VK_BLEND_OP_ADD && dst == VK_BLEND_FACTOR_ONE &&
               (src == VK_BLEND_FACTOR_ZERO || src == VK_BLEND_FACTOR_ONE || src == VK_BLEND_FACTOR_SRC_ALPHA || src == VK_BLEND_FACTOR_SRC_COLOR);
    };
    return c.colorWriteMask == 0 || (c.blendEnable && adds(c.colorBlendOp, c.srcColorBlendFactor, c.dstColorBlendFactor) &&
                                     adds(c.alphaBlendOp, c.srcAlphaBlendFactor, c.dstAlphaBlendFactor));
}

std::unique_ptr<PsoState> look_at(const MlrMTLRenderPipelineState* pso) {
    auto st = std::make_unique<PsoState>();
    const MlrMTLFunction *vs = pso->vertex_fn, *fs = pso->fragment_fn;
    const VertexInputState* vi = pso->vertex_input;
    if (pso->tess || pso->mesh || pso->fetch || !pso->rasterization_enabled || pso->sig.ds != VK_FORMAT_UNDEFINED || !vs || !fs || !vi ||
        vs->is_fallback || fs->is_fallback || vi->dyn_stride_mask != 0 || pso->blend.alpha_to_coverage) {
        return st;
    }
    // Buffers read as views or uniform blocks do not come from the addresses the table replaces.
    if (g_rbuf_on || vs->ubo_mask != 0 || fs->ubo_mask != 0) return st;
    auto shader = std::make_shared<Shader>();
    for (const auto& b : vi->bindings) {
        if (b.binding >= 32) return st;
        if (b.binding == kZeroVertexBinding) continue;
        // Every draw of a run reads the first element; instance k of the merged draw would read element k.
        if (b.stride != 0 && b.inputRate == VK_VERTEX_INPUT_RATE_INSTANCE) return st;
        if (b.stride != 0) continue;
        for (const auto& a : vi->attrs) {
            if (a.binding != b.binding) continue;
            if (shader->attr_location != kNoMergeAttr || (a.format != VK_FORMAT_R32_UINT && a.format != VK_FORMAT_R32_SINT)) return st;
            shader->attr_location = a.location;
            shader->attr_buffer = a.binding;
            st->attr_offset = a.offset;
        }
    }
    st->any_order = true;
    for (uint32_t i = 0; i < kMaxColorAttachments; ++i) {
        st->any_order = st->any_order && (pso->sig.color[i] == VK_FORMAT_UNDEFINED || only_adds(pso->blend[i]));
    }
    st->shader = std::move(shader);
    return st;
}

// Null: draws with this pipeline state are never merged.
PsoState* state_of(MlrMTLRenderPipelineState* pso) {
    PsoState* st = pso->merge.load(std::memory_order_acquire);
    if (!st) {
        std::unique_ptr<PsoState> made = look_at(pso);
        if (pso->merge.compare_exchange_strong(st, made.get(), std::memory_order_acq_rel)) st = made.release();
    }
    return st->shader ? st : nullptr;
}

std::shared_ptr<Shader> shader_of(const MlrMTLRenderPipelineState* pso) {
    const PsoState* st = pso->merge.load(std::memory_order_acquire);
    return st ? st->shader : nullptr;
}
void pipeline_gone(MlrMTLRenderPipelineState* pso) { delete pso->merge.exchange(nullptr, std::memory_order_acq_rel); }

// A run: the first draw's state, compared with that of each draw after it.
struct Run {
    uint32_t count = 0;
    uint8_t* host = nullptr;  // VkDrawIndexedIndirectCommand, and the table at kTableAt
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    const MlrMTLRenderPipelineState* pso = nullptr;
    VkPipeline pipeline = VK_NULL_HANDLE;  // the state's own when the run began
    bool any_order = false;
    DrawCall call{};
    VkBuffer indices = VK_NULL_HANDLE;
    StageArgs vs, fs;
    VkBuffer vb[32]{};
    VkDeviceSize vb_off[32]{};
    EncoderRasterState raster{};
    VkViewport vp{};
    VkRect2D sc{};
};
struct Runs {
    static constexpr uint32_t kMost = 16;
    uint32_t open = 0;  // runs begun since the last draw or barrier that was not one; the last kMost of them are kept
    uint32_t seq = 0;   // draw_seq when the last one began
    Run run[kMost];
};
void encoder_gone(MlrMTLRenderCommandEncoder* enc) { delete std::exchange(enc->merge_runs, nullptr); }

bool can_be_merged(const MlrMTLRenderCommandEncoder* enc, const DrawCall& c) {
    return c.prim == 3 && c.count <= kMostIndices && c.instances == 1 && c.base_instance == 0 && enc->join_layers > 1 &&
           enc->active_sig.ds == VK_FORMAT_UNDEFINED && enc->vis_active == 0 && enc->dp_pass == 0 && !enc->draw_pc && !enc->postponed &&
           !enc->pso_pending && enc->active_pso && !g_draw_bc_on && !trail::g_on && !g_draw_bounds_check.load(std::memory_order_relaxed);
}

// The draw's line of the table. False: its attribute has no address, or lies outside its buffer.
bool line_of(const MlrMTLRenderCommandEncoder* enc, const PsoState& st, uint64_t (&line)[4]) {
    line[0] = enc->vs_args.buffers[7];
    line[1] = enc->vs_args.buffers[8];
    line[2] = line[3] = 0;
    if (!st.has_attr()) return true;
    const uint32_t b = st.shader->attr_buffer;
    if (enc->vb_buf[b] == VK_NULL_HANDLE || enc->vs_args.buffers[b] == 0 || enc->vb_off[b] + st.attr_offset + 4 > enc->vb_end[b]) return false;
    line[2] = enc->vs_args.buffers[b] + st.attr_offset;
    return line[2] % 4 == 0;
}

// Was the run recorded with all this draw has, but for what its line holds? What may differ is taken over into the run's copy.
bool same(Run& r, const MlrMTLRenderCommandEncoder* enc, const PsoState& st, const DrawCall& c) {
    if (r.count >= kMostDraws || r.cmd != enc->rec->cmd || r.pso != enc->active_pso || r.pipeline != enc->bound_pipeline ||
        r.call.indices != c.indices || r.indices != c.indices->vk_buf.buffer || r.call.indices_at != c.indices_at ||
        r.call.index_type != c.index_type || r.call.count != c.count || r.call.base_vertex != c.base_vertex ||
        std::memcmp(&r.raster, &enc->raster, offsetof(EncoderRasterState, dirty)) != 0 || std::memcmp(&r.vp, &enc->cur_vp, sizeof(r.vp)) != 0 ||
        std::memcmp(&r.sc, &enc->cur_sc, sizeof(r.sc)) != 0) {
        return false;
    }
    const uint32_t attr = st.has_attr() ? st.shader->attr_buffer : kZeroVertexBinding;
    for (const auto& b : r.pso->vertex_input->bindings) {
        if (b.binding == kZeroVertexBinding || b.binding == attr) continue;
        if (enc->vb_buf[b.binding] != r.vb[b.binding] || enc->vb_off[b.binding] != r.vb_off[b.binding]) return false;
    }
    r.vs.buffers[7] = enc->vs_args.buffers[7];
    r.vs.buffers[8] = enc->vs_args.buffers[8];
    if (st.has_attr()) r.vs.buffers[attr] = enc->vs_args.buffers[attr];
    for (uint32_t s = 0; s < kPcInlineBufs; ++s) {
        if (!(st.shader->fs_live >> s & 1)) r.fs.buffers[s] = enc->fs_args.buffers[s];  // its shader does not ask for it
    }
    return std::memcmp(&r.vs, &enc->vs_args, sizeof(StageArgs)) == 0 && std::memcmp(&r.fs, &enc->fs_args, sizeof(StageArgs)) == 0;
}

// The draw as one more instance of a run. True: it is done, nothing is to be recorded.
bool join(MlrMTLRenderCommandEncoder* enc, const DrawCall& c) {
    Runs* g = enc->merge_runs;
    if (!g || g->open == 0) return false;
    if (g->seq != enc->draw_seq) g->open = 0;
    if (g->open == 0 || !can_be_merged(enc, c)) return false;
    const PsoState* st = state_of(enc->active_pso);
    uint64_t line[4];
    if (!st || !line_of(enc, *st, line)) return false;
    const uint32_t n = st->any_order ? std::min(g->open, Runs::kMost) : 1;
    for (uint32_t k = 1; k <= n; ++k) {
        if (k > 1 && !g->run[(g->open - k + 1) % Runs::kMost].any_order) break;  // the run behind it must stay behind it
        Run& r = g->run[(g->open - k) % Runs::kMost];
        if (!same(r, enc, *st, c)) continue;
        std::memcpy(r.host + kTableAt + kEntryBytes * r.count, line, sizeof(line));
        ++r.count;
        std::memcpy(r.host + offsetof(VkDrawIndexedIndirectCommand, instanceCount), &r.count, sizeof(r.count));
        g_joined.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    return false;
}

// The draw that begins a run. Before the recording lock: `variant` is what it is drawn with; not one (host null) = as always.
struct First {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceSize at = 0;
    uint8_t* host = nullptr;
    uint64_t address = 0;
};
First begin(MlrMTLRenderCommandEncoder* enc, const DrawCall& c, VkPipeline& variant) {
    First f;
    if (variant != VK_NULL_HANDLE || !can_be_merged(enc, c)) return f;
    PsoState* st = state_of(enc->active_pso);
    uint64_t line[4];
    if (!st || !line_of(enc, *st, line)) return f;
    if (st->draws.load(std::memory_order_relaxed) < kDrawsBeforeBuild) {
        st->draws.fetch_add(1, std::memory_order_relaxed);
        return f;
    }
    const VkPipeline pipe = draw_variant(enc, enc->active_pso, DrawVariant::kMerged);
    if (pipe == VK_NULL_HANDLE) return f;
    alignas(8) uint8_t init[kTableAt + kEntryBytes * kMostDraws]{};
    const VkDrawIndexedIndirectCommand draw{static_cast<uint32_t>(c.count), 1, 0, static_cast<int32_t>(c.base_vertex), 0};
    std::memcpy(init, &draw, sizeof(draw));
    std::memcpy(init + kTableAt, line, sizeof(line));
    f.address = alloc_args_ring(enc->rec, enc->cmd_buf, init, sizeof(init), &f.buffer, &f.at, &f.host);
    if (f.address == 0 || !f.host) return {};
    variant = pipe;
    return f;
}

// Its draw command, with everything else recorded.
void record_locked(MlrMTLRenderCommandEncoder* enc, const First& f, const DrawCall& c) {
    push_tail_locked(enc->rec, kPcMergeTableAt, f.address + kTableAt);
    vkCmdDrawIndexedIndirect(enc->rec->cmd, f.buffer, f.at, 1, sizeof(VkDrawIndexedIndirectCommand));
    if (!enc->merge_runs) enc->merge_runs = new Runs;  // goes with the encoder's state (render_encoder_gone)
    Runs& g = *enc->merge_runs;
    if (g.seq + 1 != enc->draw_seq) g.open = 0;  // something else was recorded since the last run began
    g.seq = enc->draw_seq;
    Run& r = g.run[g.open++ % Runs::kMost];
    r.count = 1;
    r.host = f.host;
    r.cmd = enc->rec->cmd;
    r.pso = enc->active_pso;
    r.pipeline = enc->bound_pipeline;
    r.any_order = state_of(enc->active_pso)->any_order;
    r.call = c;
    r.indices = c.indices->vk_buf.buffer;
    r.vs = enc->vs_args;
    r.fs = enc->fs_args;
    std::memcpy(r.vb, enc->vb_buf, sizeof(r.vb));
    std::memcpy(r.vb_off, enc->vb_off, sizeof(r.vb_off));
    std::memcpy(&r.raster, &enc->raster, sizeof(r.raster));
    r.vp = enc->cur_vp;
    r.sc = enc->cur_sc;
    g_runs.fetch_add(1, std::memory_order_relaxed);
}

// One line per perf window, beside the occlusion results (vis_stats_line).
void stats_line(double secs) {
    if (!on()) return;
    static uint64_t s_runs = 0, s_joined = 0, s_frames = 0;
    const uint64_t runs = g_runs.load(std::memory_order_relaxed), joined = g_joined.load(std::memory_order_relaxed),
                   frames = g_present_count.load(std::memory_order_relaxed);
    const double f = static_cast<double>(std::max<uint64_t>(1, frames - s_frames));
    MLR_LOGI(kTag, "Merged draws %.1fs: %.1f runs a frame took in %.1f draws more", secs, static_cast<double>(runs - s_runs) / f,
             static_cast<double>(joined - s_joined) / f);
    s_runs = runs;
    s_joined = joined;
    s_frames = frames;
}

}  // namespace draw_merge
