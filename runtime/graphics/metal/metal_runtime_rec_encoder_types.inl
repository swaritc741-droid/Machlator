// metal_runtime.cpp, part: Render and compute encoder objects, class pointers.
// EncoderRasterState, MlrMTLRenderCommandEncoder, MlrMTLComputeCommandEncoder, frame_probe declarations,
// the g_cls_* class pointers and the default device.
// Included by metal_runtime.cpp inside its anonymous namespace, at this point of the file: one translation unit,
// so everything above in metal_runtime.cpp and its earlier parts is visible here (docs/runtime-audit.md,
// phase 5: split without changing the compiled code).

// Fixed-function state of a render encoder that Vulkan pipelines take as dynamic state (Metal defaults).
struct EncoderRasterState {
    DepthStencilValues ds{};
    uint32_t stencil_ref_front = 0, stencil_ref_back = 0;
    uint32_t cull = 0;     // MTLCullModeNone
    uint32_t winding = 0;  // MTLWindingClockwise
    uint32_t depth_clip_mode = 0;  // MTLDepthClipModeClip (0 = Clip, 1 = Clamp)
    float bias = 0.0f, bias_slope = 0.0f, bias_clamp = 0.0f;
    float blend_color[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    float depth_lo = 0.0f, depth_hi = 1.0f;  // bounds of the stored depth a draw passes in; (0, 1): no such test
    bool dirty = true;     // a setter changed something: apply_raster_state_locked looks at the state before the next draw
};
// The Vulkan dynamic raster state a render encoder last sent to its recording target (R4, docs/runtime-audit.md): what
// apply_raster_state_locked compares against so that it sends only the values that differ. Valid only while the encoder
// is the target's raster owner; every event that disturbs the target's dynamic state clears the owner (see there).
struct DynRasterValues {
    uint8_t depth_test = 0, depth_write = 0, depth_cmp = 0, stencil_test = 0;
    uint8_t cull = 0, front_face = 0, bias_enable = 0, clamp = 0, depth_bounds = 0;
    uint8_t stencil_sent = 0;  // st_* below are what the command buffer holds (0: never sent while the test was off)
    uint32_t st_op[2][4]{};  // per face: fail, pass, depth fail, compare op
    uint32_t st_cmp_mask[2]{}, st_write_mask[2]{}, st_ref[2]{};
    float bias[3]{};  // constant, clamp, slope
    float blend[4]{};
    float bounds[2]{0.0f, 1.0f};  // sent with the test on
};

// EXP kExpQcomUboCbuffers: the VkBuffer behind a [[buffer(0..7)]] slot (its start address and size), for the push
// descriptor of a shader that reads that slot as a UBO. buf null = unknown (the null buffer is bound, logged).
struct UboSlot {
    VkBuffer buf = VK_NULL_HANDLE;
    uint64_t start = 0;
    uint64_t size = 0;
};
// What a render encoder last pushed to set kUboSet of its recording target (push_ubo_descriptors_locked): a draw whose
// pipeline reads the same buffers at the same offsets pushes nothing. Valid only while the encoder stays the target's
// raster owner (every event that disturbs the target's graphics bindings clears the owner, see apply_raster_state_locked)
// and the target's command buffer is the one it was pushed into.
struct UboPushCache {
    bool valid = false;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    uint32_t mask = 0;
    VkBuffer buf[2 * kPcInlineBufs]{};
    VkDeviceSize off[2 * kPcInlineBufs]{};
    VkDeviceSize range[2 * kPcInlineBufs]{};
};
// Push statistics (Process memory line) and the warning budget of push_ubo_descriptors_locked.
std::atomic<uint32_t> g_ubo_unknown_warn{0};
std::atomic<uint64_t> g_stat_ubo_unknown{0};  // pushes and bindings: kHotUboPushes / kHotUboBindings
// Draws whose pipeline has a vertex descriptor (fixed-function vertex input) against those without one, whose vertex
// shader reads its vertices itself (through buffer addresses, or none: full-screen passes); vertices of each. Like the
// constant buffers that went to UBOs, address loads may be slow on Qualcomm's driver ("Vertex sources" log line).
std::atomic<uint64_t> g_stat_draws_vin{0}, g_stat_draws_pulled{0}, g_stat_verts_vin{0}, g_stat_verts_pulled{0};
inline void ubo_slot_set_buffer(UboSlot* slots, uint64_t idx, const MlrMTLBuffer* b) {
    if (idx >= kPcInlineBufs) return;
    slots[idx] = b ? UboSlot{b->vk_buf.buffer, b->vk_buf.device_address, b->vk_buf.size} : UboSlot{};
}
// A setBytes copy in the arguments ring: `vb` is the ring, `vo` the copy's offset in it, `bda` its address.
inline void ubo_slot_set_ring(UboSlot* slots, uint64_t idx, VkBuffer vb, uint64_t bda, uint64_t vo,
                              uint64_t ring_bytes) {
    if (idx >= kPcInlineBufs) return;
    slots[idx] = (vb != VK_NULL_HANDLE && bda) ? UboSlot{vb, bda - vo, ring_bytes} : UboSlot{};
}

// Occlusion queries of render passes with a visibilityResultBuffer (enc_set_visibility_result_mode): one
// VK_QUERY_TYPE_OCCLUSION pool per command buffer, taken from a free list by its first pass that reserves queries
// and given back when the command buffer lets that pass's encoder go, which is after the GPU completed it
// (render_encoder_gone). Each pass reserves (and resets) its own range of the pool.
struct VisQueryPool {
    VkQueryPool pool = VK_NULL_HANDLE;
    vk::VkAllocatedBuffer marks{};  // MACHLATOR_VIS_MARK: eight bytes for each query, written by the draws themselves
    bool marks_failed = false;
};
inline constexpr uint32_t kVisPoolQueries = 8192;  // the slots: vis_slots.hpp

// Debug: looks at what every draw reads before it is recorded (draw_bounds_check).
std::atomic<bool> g_draw_bounds_check{false};
struct PostponedDraws;     // metal_runtime_rec_postponed.inl
namespace icb {
struct PutOffEncoding;  // metal_runtime_icb.inl
}
// The Vulkan buffer a GPU address lies in, its start and its size (icb::buffer_at).
struct BufferAt {
    VkBuffer buf = VK_NULL_HANDLE;
    uint64_t base = 0, size = 0;
    bool holds(uint64_t addr, uint64_t len) const { return buf != VK_NULL_HANDLE && addr >= base && len <= size && addr - base <= size - len; }
};
struct PushConstantsData;  // metal_runtime_core_state.inl
namespace draw_merge {
struct Runs;  // metal_runtime_rec_draw_merge.inl
}
namespace gbuf_log {
struct DrawRec;  // metal_runtime_diag_draw_stats.inl
}

// The object a program holds for a render or compute encoder (metal_runtime_enc_state.hpp). Small, so that one a thread
// without an autorelease pool keeps for the whole run holds little. What the encoder records with is its state, the
// struct below (or MlrMTLComputeCommandEncoder): a block of its own, which goes back to its pool when the command buffer
// lets the encoder go (enc_let_go). The runtime's own code works with the state; `obj` in it is this object.
struct MlrEncoderObject : objc::ObjcObject {
    MlrMTLCommandBuffer* cmd_buf;  // where the blit encoder's object has its own: Metal 4's compute encoder runs its methods
    std::atomic<void*> state;      // by `kind`; nullptr once it was given back
    uint8_t kind;                  // kEncRender / kEncCompute
};
constexpr uint8_t kEncRender = 0, kEncCompute = 1;

// A render encoder's state. Zero when the encoder is made, but for `obj` and `cmd_buf`.
struct MlrMTLRenderCommandEncoder {
    MlrEncoderObject* obj = nullptr;  // what the program gets and the command buffer keeps
    MlrMTLCommandBuffer* cmd_buf = nullptr;
    // Where draws and state are recorded (cmd, raster_owner, bound descriptor set, topology): cmd_buf itself, or
    // for a sub-encoder of a parallel encoder a private recording state whose cmd is the sub-encoder's secondary
    // command buffer. cmd_buf stays the Metal command buffer (traces, breadcrumbs, owned Vulkan objects).
    MlrMTLCommandBuffer* rec = nullptr;
    MlrMTLRenderCommandEncoder* parallel_root = nullptr;  // root encoder when parallel_child == true
    MlrMTLRenderPipelineState* active_pso = nullptr;
    VkPipeline bound_pipeline = VK_NULL_HANDLE;
    // The point / line variant of it that rec->cmd holds instead since the last draw (apply_raster_state_locked).
    VkPipeline sent_class_pipeline = VK_NULL_HANDLE;
    bool thin_prims = false;  // its last draw was of points or lines (g_state_fix.no_cull_of_lines only)
    VkFramebuffer active_fb = VK_NULL_HANDLE;
    // Framebuffer fetch (active_sig.fetch): set kFetchSet with the pass's color attachments as input attachments,
    // owned by the framebuffer cache entry (fetch_set_for_fb). Bound before each draw of a fetch pipeline.
    VkDescriptorSet fetch_set = VK_NULL_HANDLE;
    VkRenderPass active_render_pass = VK_NULL_HANDLE;
    RtSignature active_sig{};  // attachment formats of the open render pass
    RtSignature plain_sig{};   // what a pipeline that reads none of them is made for: the same without `fetch` (g_fetch_readers)
    const RtSignature& sig_for(const MlrMTLRenderPipelineState* pso) const { return pso->fetch ? active_sig : plain_sig; }
    EncoderRasterState raster{};  // objects are calloc'ed: cb_render_encoder assigns the defaults explicitly
    uint64_t att_hash = 0;  // attachment views + extent of the pass (render pass statistics)
    bool in_render_pass = false;
    // pass_overlap (metal_runtime_rec_pass_overlap.inl), all zero without it. overlapping: the pass began without its vertex
    // work waiting for the fragment work before it; overlap_again: the pass to go on with should a draw need that wait.
    // overlap_blind: what is drawn is not seen here (secondary command buffers). A sub-encoder that draws into the
    // primary uses its root's, only overlap_pso (looked at last) is its own.
    bool overlapping = false;
    bool overlap_needed_wait = false;
    bool overlap_fragments_wrote = false;
    bool overlap_blind = false;
    const MlrMTLRenderPipelineState* overlap_pso = nullptr;
    VkRenderPass overlap_again = VK_NULL_HANDLE;
    VkRect2D overlap_area{};  // the pass's render area
    // pass_join: joined = this encoder draws in the pass the one before it left open; join_kept: all attachments are
    // stored; join_wrote: a shader of the pass writes memory.
    bool joined = false;
    bool join_kept = false;
    bool join_wrote = false;
    uint32_t join_layers = 0;  // of the framebuffer
    bool parallel_child = false;
    uint32_t parallel_idx = 0;  // sub-encoder: 1-based place in its parallel encoder (frame probe lines)
    bool is_swapchain_pass = false;
    bool is_velocity_pass = false;
    VkViewport cur_vp{};
    VkRect2D cur_sc{};
    bool split = false;     // this pass draws one half of its target (set_split_pass): every scissor is cut to split_sc
    VkRect2D split_sc{};
    uint32_t rt_shift = 0;  // a pass into a smaller canvas (bake_skip.hpp): the game's coordinates >> rt_shift
    // A pass into a compression target (bake_skip.hpp): its image (0 = none) and level (| layer << 8).
    uint64_t bake_image = 0;
    uint32_t bake_level = 0;
    StageArgs vs_args{};
    StageArgs fs_args{};
    uint64_t vs_args_bda = 0;
    uint64_t fs_args_bda = 0;
    bool vs_args_dirty = true;
    bool fs_args_dirty = true;
    uint64_t vs_buf_base[32]{};
    uint64_t fs_buf_base[32]{};
    // Read-only view slot of the MTLBuffer bound at each index (rbuf_slot_of; 0 = none): the *BufferOffset: setters
    // make the view word (vs_args / fs_args .buf_views) from it.
    uint32_t vs_rslot[32]{};
    uint32_t fs_rslot[32]{};
    UboSlot vs_ubo[kPcInlineBufs]{};  // EXP kExpQcomUboCbuffers (UboSlot)
    UboSlot fs_ubo[kPcInlineBufs]{};
    UboPushCache ubo_pushed{};  // calloc'ed: invalid
    // Vertex buffers as VkBuffer + offset, for the PSO's vertex input bindings (vkCmdBindVertexBuffers).
    VkBuffer vb_buf[32]{};
    VkDeviceSize vb_off[32]{};
    VkDeviceSize vb_base_off[32]{};  // offset of the bound MTLBuffer inside vb_buf (setVertexBufferOffset: adds to it)
    // The tessellation factor buffer as the CPU sees it (null: not mapped), for the log of the first drawPatches only.
    const uint8_t* tess_factor_host = nullptr;
    uint64_t tess_factor_host_bytes = 0;
    uint64_t vb_stride[32]{};        // attributeStride of the *:attributeStride: setters (0 = not given)
    // Draw bounds check (g_draw_bounds_check): where the bytes a binding may read end inside vb_buf (the buffer's
    // size, or the end of a setVertexBytes copy in the args ring; bit set in vb_bytes_mask).
    VkDeviceSize vb_end[32]{};
    uint32_t vb_bytes_mask = 0;
    // Vertex / index buffer bindings this encoder last recorded into rec->cmd (redundant binds are skipped). Valid
    // only while the encoder stays rec's raster owner: apply_raster_state_locked clears the flags on an owner change.
    // Zero (calloc) = invalid. vb_last_stride is kVbStrideStatic for a bind without a stride (non-dynamic PSO).
    bool vb_cache_valid = false;
    bool ib_cache_valid = false;
    bool vb_pipe_rebound = false;  // setRenderPipelineState: changed the pipeline since the last vertex-buffer bind
    VkBuffer vb_last_buf[32]{};
    VkDeviceSize vb_last_off[32]{};
    VkDeviceSize vb_last_stride[32]{};
    VkBuffer ib_last_buf = VK_NULL_HANDLE;
    VkDeviceSize ib_last_off = 0;
    VkIndexType ib_last_type = VK_INDEX_TYPE_UINT16;
    // Frame probe (see frame_probe): attachments of a probed pass (absolute mip/layer), sampled after the pass,
    // and the first fragment textures (sampled after a swapchain pass: the image that ends up on screen).
    // 3D colour targets of this pass drawn into a 2D-array shadow image (shadow3d::), copied into the 3D image's depth
    // slices when the pass ends.
    struct Shadow3d {
        MlrMTLTexture* tex = nullptr;
        VkImage shadow = VK_NULL_HANDLE;
        uint32_t plane = 0, n = 0, w = 0, h = 0;
    };
    Shadow3d shadow3d[kMaxColorAttachments]{};
    uint32_t shadow3d_n = 0;
    // Attachments of this pass that have a resolveTexture (msaa_resolve::). `action` starts as the descriptor's store
    // action and follows setColorStoreAction:atIndex: / setDepthStoreAction: (Unity leaves MTLStoreActionUnknown in the
    // descriptor and names the real action before endEncoding); 2 / 3 at the end of the pass = resolve.
    static constexpr uint32_t kDepthResolve = kMaxColorAttachments;  // MsaaResolve::index of the depth attachment
    static constexpr uint32_t kStencilResolve = kDepthResolve + 1;   // names MsaaResolve::stencil_action (set_action)
    struct MsaaResolve {
        MlrMTLTexture* src = nullptr;
        MlrMTLTexture* dst = nullptr;
        uint32_t index = 0;  // colour attachment index, or kDepthResolve
        uint32_t src_mip = 0, src_layer = 0, dst_mip = 0, dst_layer = 0;  // absolute, inside the images
        uint32_t layers = 1;
        uint32_t filter = 0;  // of depth: MTLMultisampleDepthResolveFilter
        bool stencil = false;  // of depth: the stencil attachment has the same resolve texture
        uint64_t stencil_action = 0;  // its store action, like `action`
        bool inside = false;  // the render pass resolves it itself, at its end
        uint64_t action = 0;
    };
    MsaaResolve resolves[kMaxColorAttachments + 1]{};
    uint32_t resolve_n = 0;
    MlrMTLTexture* cpu_fill[kMaxColorAttachments]{};  // colour targets whose CPU copy the end of the pass fills (cpu_copy::)
    uint32_t cpu_fill_n = 0;
    MlrMTLTexture* probe_tex[kMaxColorAttachments + 1]{};
    uint32_t probe_mip[kMaxColorAttachments + 1]{};
    uint32_t probe_layer[kMaxColorAttachments + 1]{};
    uint32_t probe_n = 0;
    uint32_t probe_pass = 0;
    uint32_t probe_draws = 0;  // draws of the probed pass whose descriptor-table textures were logged
    char rd_names[120]{};      // render-target dump (frame_probe rtdump): fragment functions of the probed pass's draws
    // Per-draw sample counts of a probed pass (frame_probe::dp_*): index + 1 of its entry in frame_probe::g_dp (0 =
    // none), the entry's query pool, and the query index + 1 begun around the draw being recorded (0 = none).
    uint32_t dp_pass = 0;
    VkQueryPool dp_pool = VK_NULL_HANDLE;
    uint32_t dp_active = 0;
    // GPU profile: draws and vertex invocations (indices/vertices x instances; indirect draws count as draws only)
    // recorded in this pass, reported with its timing as "{d=<draws> v=<vertices>}".
    uint32_t prof_draws = 0;
    uint64_t prof_verts = 0;
    // Instances of the direct draws and the number of indirect draws (gbuf_log, 0.4.45).
    uint64_t prof_inst = 0;
    uint32_t prof_indirect = 0;
    // Draw calls the game made on this encoder, recorded or not (gbuf_log, 0.4.50); for a parallel encoder's root:
    // its sub-encoders made, those the game drew in at all, those with a recorded draw.
    uint32_t prof_calls = 0;
    uint32_t par_subs = 0, par_subs_called = 0, par_subs_drew = 0;
    // The draws of a G-buffer pass one by one (gbuf_log::DrawRec, 0.4.51): a sub-encoder's join its root's when the
    // parallel encoder ends, the root's (or a plain encoder's) go to the frame's list at its endEncoding. Null until
    // the first one.
    std::vector<gbuf_log::DrawRec>* gbuf_draws = nullptr;
    // Auto-HUDLess capture (FSR 3.1 present FG): single colour target of a pass without depth/stencil, noted at pass end.
    MlrMTLTexture* fg_color0 = nullptr;
    bool fg_color0_load = false;
    // scene_split: the pass to go on with after the copy between the scene and the interface (null: no such copy), whether
    // the first draw was recorded, whether it filled the target without blending, and whether there was such a pass at all.
    bool scene_drawn = false, scene_fills = false, scene_could = false;
    VkRenderPass scene_again = VK_NULL_HANDLE;
    // Per-draw breadcrumbs (forensic mode with VK_AMD_buffer_marker, draw_breadcrumb_locked): this encoder's draws in
    // recording order. A sub-encoder's list joins its root's when the parallel encoder ends; the root's (or a plain
    // encoder's) goes to its render-pass breadcrumb at endEncoding. Null until the first marked draw.
    std::vector<uint32_t>* bc_draws = nullptr;
    // Skinning statistics (skin_stats): vertex invocations of draws whose vertex shader skins (MlrMTLFunction::skinned)
    // and of the others, and the pass kind (0 other, 1 G-buffer, 2 depth only).
    uint64_t skin_verts = 0, static_verts = 0;
    uint32_t skin_draws = 0;
    uint8_t pass_kind = 0;
    bool shadow_map = false;  // a pass into a shadow map (is_shadow_map, metal_runtime_scene_detail.hpp)
    // LRZ / stencil statistics (lrz_stats): draws by stencil class into a depth-stencil target with stencil, and the
    // stencil write mask of the tagging draws (lrz_tag_mask 0 = none yet, lrz_mask_mixed = two different masks).
    uint32_t lrz_cls[5]{};
    uint8_t lrz_tag_mask = 0;
    bool lrz_mask_mixed = false;
    MlrMTLTexture* fs_tex_obj[4]{};
    // Metal 4 (metal_runtime_mtl4.inl): the argument tables of the vertex and the fragment stage (not kept: the program
    // holds them, as Metal 4 asks) and the version of each this encoder has copied.
    void* m4_table[2]{};
    uint64_t m4_version[2]{};
    mtl4::KeptBuffer<MlrMTLBuffer> m4_indices{};  // until the encoder ends
    meshdesc::EncoderState* mesh = nullptr;  // arguments of the object and mesh stages; null: none were set
    // mesh_fallback, zero without it: the pass's kind in MeshPassHistory, whether it had a mesh draw (sub-encoders set it on
    // their root), and the pass to go on with once it has been ended for compute work (null: it cannot be ended).
    uint64_t mesh_kind = 0;
    std::atomic<bool> mesh_drew{false};
    VkRenderPass mesh_again = VK_NULL_HANDLE;
    MlrMTLTexture* bg3_copy_src = nullptr;  // bg3fx: the pass's only draw was left out; copied into fg_color0 at its end
    // Phase 2 item 4 (docs/runtime-audit.md). Zero (calloc) = nothing pending / nothing known.
    // R10: g_pass_trace has an entry for this encoder (written by cb_render_encoder_impl or enc_set_pso; a sub-encoder
    // sets it on its root): only then does endEncoding take g_trace_mtx to collect it.
    std::atomic<bool> pass_traced{false};
    // R5: pipeline / viewport / scissor changed since this encoder last recorded them into rec->cmd; the next draw sends
    // them under its own recording lock (apply_raster_state_locked). Owned by the thread encoding with this encoder.
    bool pipe_pending = false, vp_pending = false, sc_pending = false;
    // R4: the dynamic raster state this encoder last sent to rec->cmd (dyn_valid false = unknown: send everything).
    bool dyn_valid = false;
    DynRasterValues dyn_sent{};
    // Variable rate shading test (g_vrs_size): the pass's fragment size (vrs_rate_for_pass; 0 = 1) and the one this
    // encoder last sent to rec->cmd (0 = not sent; sent again when rec->raster_owner changed, apply_raster_state_locked).
    uint8_t vrs_rate = 0, vrs_sent = 0;
    // Occlusion queries (MTLRenderPassDescriptor visibilityResultBuffer + setVisibilityResultMode:offset:), see
    // enc_set_visibility_result_mode. vis_slots: the result slots this pass enabled, one entry per Vulkan query (a
    // sub-encoder adds to its root's list under g_vis_mtx); after the pass resolve_visibility_results_locked copies
    // the query results into vis_buf. vis_pool / vis_base / vis_reset / vis_next: the root's (or plain encoder's)
    // query pool (its command buffer's), the range [vis_base, vis_base + vis_reset) reset for this pass before it
    // began, and how many queries the pass asked for so far. vis_pool_owner: this encoder gives the pool back when it
    // is freed. vis_active: query index + 1 active in this encoder's rec->cmd (0 = none), for slot vis_active_off in
    // mode vis_active_mode. vis_lacks_draw: a draw was left out under it (vis_draw_left_out). Zero (calloc) = none.
    MlrMTLBuffer* vis_buf = nullptr;
    std::vector<VisQuery>* vis_slots = nullptr;
    VisQueryPool* vis_pool = nullptr;
    bool vis_pool_owner = false;
    uint32_t vis_base = 0;
    uint32_t vis_reset = 0;
    std::atomic<uint32_t> vis_next{0};
    uint32_t vis_active = 0;
    uint32_t vis_active_mode = 0;
    bool vis_lacks_draw = false;
    uint64_t vis_active_off = 0;
    // MACHLATOR_VIS_MARK (metal_runtime_rec_vis_mark.inl): what answers the open slot (vis_mark::How; zero: its query, begun
    // with it), and the marking pipeline picked for the draw that is about to be recorded.
    uint8_t vis_how = 0;
    VkPipeline vis_mark_pipe = VK_NULL_HANDLE;
    // MACHLATOR_DRAW_MERGE (metal_runtime_rec_draw_merge.inl). draw_seq: goes up with every draw and barrier recorded.
    uint32_t draw_seq = 0;
    draw_merge::Runs* merge_runs = nullptr;
    // Vertex source statistics of this encoder's draws (count_vertex_source), added to the run-wide counters when the
    // encoder ends: a draw only touches its own encoder.
    uint32_t vsrc_draws_vin = 0, vsrc_draws_pulled = 0;
    uint64_t vsrc_verts_vin = 0, vsrc_verts_pulled = 0;
    // "Do not wait for shader compiles" (metal_runtime_pso_compile_pool.inl). pass_redrawn: this pass draws the same
    // scene again in the next frame (PassHistory), so a draw left out of it comes a moment later. pso_pending: the
    // active PSO's pipeline was still being built when it was set. Its draws are put off to the end of the pass when
    // pso_slot names where the pipeline will be (pso_why: a DrawWait, why they cannot be left out), else left out.
    // draws_wait: none is put off in this encoder, a draw waits for its pipeline where it stands.
    bool pass_redrawn = false;
    bool pso_pending = false;
    bool draws_wait = false;
    uint8_t pso_why = 0;
    CompileSlot<VkPipeline>* pso_slot = nullptr;
    PostponedDraws* postponed = nullptr;         // null: none, and every draw is recorded at once
    const PushConstantsData* draw_pc = nullptr;  // arguments of the put-off draw that is being recorded
    uint32_t pass_w = 0, pass_h = 0;  // the pass's size
    uint64_t pass_depth = 0;       // what PassHistory knows its depth buffer by (target_key); 0 = it has none, or is not asked
    bool pass_view = false;        // it has the view's proportions
    bool pass_depth_kept = false;  // it begins with the depth that was there
    bool pass_recoloured = false;  // its colours are cleared in every frame (PassHistory::recoloured)
    // Batches of indexed draws from the game's own tables (metal_runtime_icb_batches.hpp): the tables, the game's encoding
    // draws while no batch has needed them (null: none, or recorded), and the buffers the last batch's indices, arguments
    // and counter lay in, as of g_buf_cover_gen == icb_at_gen.
    BatchTables icb_tables{};
    bool icb_checked = false;  // shaders/icb_check.vert has run over the group's draws
    icb::PutOffEncoding* icb_work = nullptr;
    BufferAt icb_at[3]{};
    uint64_t icb_at_gen = 0;
    uint32_t trail_pass = 0;   // draw trail: the number of this pass (0 = the trail is off)
    bool trail_begun = false;  // ... and whether this encoder has drawn
    // Draw trail without the driver's markers (trail::g_apart): the pass to go on with after each draw (null: this pass stays
    // whole), the number of the draw being recorded, the number that is not written yet, the next draw's own arguments.
    VkRenderPass trail_again = VK_NULL_HANDLE;
    uint32_t trail_next = 0, trail_due = 0;
    struct TrailArgs {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceSize at = 0;
        uint32_t bytes = 0;
    } trail_args{};
};

// A compute encoder's state. Zero when the encoder is made, but for `obj` and `cmd_buf`.
struct MlrMTLComputeCommandEncoder {
    MlrEncoderObject* obj = nullptr;  // as in MlrMTLRenderCommandEncoder
    MlrMTLCommandBuffer* cmd_buf = nullptr;
    MlrMTLComputePipelineState* active_pso = nullptr;
    VkPipeline bound_pipeline = VK_NULL_HANDLE;
    StageArgs cs_args{};
    // Address of the copy of cs_args the last dispatch used (0 = none yet: the object is calloc'ed) and whether a
    // table slot the shaders read changed since (see stage_args_slot_in_table).
    uint64_t cs_args_bda = 0;
    bool cs_args_dirty = false;
    // setStageInRegion: the size of the region (0 = never set). A dispatchThreadgroups of a pipeline with a stage-in
    // descriptor runs only the threads inside it (cenc_dispatch).
    uint32_t stage_in_grid[3]{};
    uint32_t threadgroup_words[kThreadgroupArgs]{};  // setThreadgroupMemoryLength:atIndex:, in 32-bit words (0 = never set)
    uint64_t cs_buf_base[32]{};
    uint64_t cs_span[32]{};  // the handle of a buffer that spans a sparse heap (heapmem::back_bound), else 0
    UboSlot cs_ubo[kPcInlineBufs]{};  // EXP kExpQcomUboCbuffers (UboSlot)
    // Frame probe: shader tags of the dispatches recorded by this encoder in a probed frame.
    char probe_tags[240]{};
    uint32_t probe_ndisp = 0;
    uint32_t probe_cs = 0;  // probe sequence number of this encoder (assigned at its first probed dispatch)
    // Render-target dump (frame_probe rtdump): kernel names of the probed dispatches and the bindless slots of the
    // textures they bind (direct [[texture(n)]] slots and descriptor-table entries), to pick the outputs to dump.
    char rd_names[120]{};
    uint32_t rd_slots[48]{};
    uint32_t rd_nslots = 0;
    MlrMTLTexture* cs_tex_obj[4]{};  // the textures at 0..3, for bg3fx::on_dispatch
    // MTLDispatchTypeConcurrent: the dispatches may overlap, the game orders them itself with memoryBarrier...
    // (cenc_dispatch_prologue_locked). `barrier_due`: the next dispatch records a barrier whatever came before it
    // (the encoder's first one, or the game asked); `indirect_ready`: the encoder's last barrier covered indirect
    // arguments too.
    bool concurrent = false;
    bool barrier_due = true;
    bool indirect_ready = false;
    void* m4_table = nullptr;  // Metal 4: as in MlrMTLRenderCommandEncoder
    uint64_t m4_version = 0;
};

struct ComputePassDesc : objc::ObjcObject {
    uint64_t dispatch_type;  // MTLDispatchTypeSerial 0, Concurrent 1
};

// Baldur's Gate 3 (metal_runtime_bg3fx.inl). Only functions with a bg3_kind get there.
namespace bg3fx {
uint8_t kind_of(const MetallibFunction& f);
bool replace_function(const MetallibFunction& f, MetallibFunction& out);
bool on_draw(MlrMTLRenderCommandEncoder* enc, uint8_t kind);
void on_pass_end(MlrMTLRenderCommandEncoder* enc);
bool on_dispatch(MlrMTLComputeCommandEncoder* enc, uint8_t kind);
void on_compute_end(MlrMTLComputeCommandEncoder* enc);
void drop(MlrMTLCommandBuffer* cb);
struct PassEnd {  // runs when the encoder's end is recorded and its locks are released
    MlrMTLRenderCommandEncoder* enc;
    ~PassEnd() {
        if (enc && enc->bg3_copy_src) on_pass_end(enc);
    }
};
struct ComputeEnd {
    MlrMTLComputeCommandEncoder* enc;
    ~ComputeEnd() {
        if (enc && enc->cmd_buf && enc->cmd_buf->bg3) on_compute_end(enc);
    }
};
inline bool skip_draw(MlrMTLRenderCommandEncoder* enc) {
    const MlrMTLFunction* fn = enc->active_pso ? enc->active_pso->fragment_fn : nullptr;
    return fn && fn->bg3_kind && on_draw(enc, fn->bg3_kind);
}
inline bool skip_dispatch(MlrMTLComputeCommandEncoder* enc) {
    const MlrMTLFunction* fn = enc && enc->active_pso ? enc->active_pso->fn : nullptr;
    return fn && fn->bg3_kind && on_dispatch(enc, fn->bg3_kind);
}
}  // namespace bg3fx

// set_shadow_detail, set_plant_detail (metal_runtime_scene_detail.hpp), read by the recording threads. g_scene_less: one of
// them asks for less than the game draws. And what that left out: whole draws, and their indices with those of plants drawn
// in part.
std::atomic<int> g_shadow_detail{static_cast<int>(ShadowDetail::kAll)};
std::atomic<uint32_t> g_plant_quarters{kWholePlants};
std::atomic<bool> g_scene_less{false};
std::atomic<uint64_t> g_scene_draws_out{0}, g_scene_indices_out{0};
// Less of the scene than the game draws, for its profile's settings.
namespace scene_detail {
// How many quarters of its triangles the next draw keeps.
inline uint32_t quarters(const MlrMTLRenderCommandEncoder* enc) {
    if (__builtin_expect(!g_scene_less.load(std::memory_order_relaxed), 1)) return kWholePlants;
    const MlrMTLFunction* vs = enc->active_pso ? enc->active_pso->vertex_fn : nullptr;
    return quarters_drawn(vs ? vs->kind : KernelKind::None, enc->shadow_map,
                          static_cast<ShadowDetail>(g_shadow_detail.load(std::memory_order_relaxed)),
                          g_plant_quarters.load(std::memory_order_relaxed));
}
inline void count_out(uint64_t draws, uint64_t indices) {
    if (draws) g_scene_draws_out.fetch_add(draws, std::memory_order_relaxed);
    if (indices) g_scene_indices_out.fetch_add(indices, std::memory_order_relaxed);
}
// Is the next draw, of so many vertices or indices, left out?
inline bool skip_draw(const MlrMTLRenderCommandEncoder* enc, uint64_t vertices) {
    if (quarters(enc) != 0) return false;
    count_out(1, vertices);
    return true;
}
}  // namespace scene_detail

// Frame probe (defined with the render-pass code): registry of large storage textures (compute outputs).
namespace frame_probe {
void watch_add(MlrMTLTexture* t);
void watch_remove(MlrMTLTexture* t);
}  // namespace frame_probe

objc::ObjcClass* g_cls_device = nullptr;
objc::ObjcClass* g_cls_queue = nullptr;
objc::ObjcClass* g_cls_cmd_buf = nullptr;
objc::ObjcClass* g_cls_render_enc = nullptr;
objc::ObjcClass* g_cls_compute_enc = nullptr;
objc::ObjcClass* g_cls_buffer = nullptr;
objc::ObjcClass* g_cls_texture = nullptr;
objc::ObjcClass* g_cls_tex_desc = nullptr;
objc::ObjcClass* g_cls_library = nullptr;
objc::ObjcClass* g_cls_function = nullptr;
objc::ObjcClass* g_cls_rp_desc = nullptr;
objc::ObjcClass* g_cls_rp_color_arr = nullptr;
objc::ObjcClass* g_cls_rp_color = nullptr;
objc::ObjcClass* g_cls_pso_desc = nullptr;
objc::ObjcClass* g_cls_pso_color_arr = nullptr;
objc::ObjcClass* g_cls_vtx_desc = nullptr;
objc::ObjcClass* g_cls_vtx_attr = nullptr;
objc::ObjcClass* g_cls_vtx_attr_arr = nullptr;
objc::ObjcClass* g_cls_vtx_layout = nullptr;
objc::ObjcClass* g_cls_vtx_layout_arr = nullptr;
objc::ObjcClass* g_cls_pso_color = nullptr;
objc::ObjcClass* g_cls_pso = nullptr;
objc::ObjcClass* g_cls_compute_pso = nullptr;
objc::ObjcClass* g_cls_layer = nullptr;
objc::ObjcClass* g_cls_drawable = nullptr;

// --- Encoder objects and their states (metal_runtime_enc_state.hpp) ---------------------------------------------------
// Blocks for the states, zero when handed out. Up to kEncStatesKept of each kind wait for the next encoder (2 MiB of
// render states, 0.6 MiB of compute ones); what comes back beyond that goes to the allocator. Never destroyed: threads
// may still record when the process ends.
constexpr uint32_t kEncStatesKept = 256;
enc_state::Pool& g_render_enc_states = *new enc_state::Pool(sizeof(MlrMTLRenderCommandEncoder), kEncStatesKept);
enc_state::Pool& g_compute_enc_states = *new enc_state::Pool(sizeof(MlrMTLComputeCommandEncoder), kEncStatesKept);
std::atomic<int64_t> g_enc_objects_alive{0};  // for the "Encoders" line of the log

// A method of the encoder classes, for objc::register_method: MLR_ENC_IMP(function or +[] lambda). One whose first
// parameter is the encoder's state is called with the state of the object the message went to, and not at all (the
// answer is zero) once that state was given back. One that takes the object as void* or objc::ObjcObject* does not look
// into the encoder and is registered as it is. Anything else does not compile.
template <auto Fn>
struct EncMethod;
template <class R, class... A, R (*Fn)(MlrMTLRenderCommandEncoder*, objc::SEL, A...)>
struct EncMethod<Fn> {
    static constexpr auto imp = &enc_state::Call<MlrEncoderObject, MlrMTLRenderCommandEncoder, Fn>::run;
};
template <class R, class... A, R (*Fn)(MlrMTLComputeCommandEncoder*, objc::SEL, A...)>
struct EncMethod<Fn> {
    static constexpr auto imp = &enc_state::Call<MlrEncoderObject, MlrMTLComputeCommandEncoder, Fn>::run;
};
template <class R, class... A, R (*Fn)(void*, objc::SEL, A...)>
struct EncMethod<Fn> {
    static constexpr auto imp = Fn;
};
template <class R, class... A, R (*Fn)(objc::ObjcObject*, objc::SEL, A...)>
struct EncMethod<Fn> {
    static constexpr auto imp = Fn;
};
#define MLR_ENC_IMP(...) ::machlator::x86::host_fn(EncMethod<(__VA_ARGS__)>::imp)

void render_encoder_gone(MlrMTLRenderCommandEncoder* enc);  // metal_runtime_rec_render_encoder.inl

// The state of `o` goes back to its pool, with what the encoder still owned. Once per object, whoever asks first: the
// command buffer that lets the encoder go, or the object's own end.
inline void enc_state_gone(MlrEncoderObject* o) {
    void* const s = enc_state::detach(o);
    if (!s) return;
    if (o->kind == kEncRender) {
        render_encoder_gone(static_cast<MlrMTLRenderCommandEncoder*>(s));
        g_render_enc_states.give(s);
    } else {
        g_compute_enc_states.give(s);
    }
}
inline void enc_object_dtor(objc::ObjcObject* o) {
    enc_state_gone(static_cast<MlrEncoderObject*>(o));
    g_enc_objects_alive.fetch_sub(1, std::memory_order_relaxed);
}
// A command buffer lets go of `k`, an object it kept until its GPU work was done (or until it died uncommitted): if `k`
// is an encoder, its state goes now, whoever else still holds the object. Metal 4's encoder classes are subclasses.
inline void enc_let_go(objc::ObjcObject* k) {
    const objc::ObjcClass* c = k->isa;
    if (c && c != g_cls_render_enc && c != g_cls_compute_enc) c = c->superclass;
    if (c && (c == g_cls_render_enc || c == g_cls_compute_enc)) enc_state_gone(static_cast<MlrEncoderObject*>(k));
}

// A new encoder of `cb`: the object and its state, both zero but for their links.
template <class State>
inline State* enc_new(objc::ObjcClass* cls, uint8_t kind, MlrMTLCommandBuffer* cb) {
    auto* const o = static_cast<MlrEncoderObject*>(objc::alloc_object(cls, sizeof(MlrEncoderObject)));
    auto* const s = static_cast<State*>((kind == kEncRender ? g_render_enc_states : g_compute_enc_states).take());
    s->obj = o;
    s->cmd_buf = cb;
    o->cmd_buf = cb;
    o->kind = kind;
    o->state.store(s, std::memory_order_release);
    objc::set_object_dtor(o, &enc_object_dtor);
    g_enc_objects_alive.fetch_add(1, std::memory_order_relaxed);
    return s;
}
inline MlrMTLRenderCommandEncoder* new_render_encoder(MlrMTLCommandBuffer* cb) {
    return enc_new<MlrMTLRenderCommandEncoder>(g_cls_render_enc, kEncRender, cb);
}
inline MlrMTLComputeCommandEncoder* new_compute_encoder(MlrMTLCommandBuffer* cb) {
    return enc_new<MlrMTLComputeCommandEncoder>(g_cls_compute_enc, kEncCompute, cb);
}

MlrMTLDevice* g_default_device = nullptr;

int64_t mono_now_ns();
