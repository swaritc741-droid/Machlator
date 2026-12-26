// metal_runtime.cpp, part: Draws, end of encoding, the compute encoder and dispatches.
// Draw calls, endEncoding, compute encoder state, dispatches, compute write flushes, heavy-compute splits.
// Included by metal_runtime.cpp inside its anonymous namespace, at this point of the file: one translation unit,
// so everything above in metal_runtime.cpp and its earlier parts is visible here (docs/runtime-audit.md,
// phase 5: split without changing the compiled code).

// Per-draw breadcrumb (g_draw_bc_on, see metal_runtime_diag_gpu.inl): right after the draw command, under the
// recording lock of enc->rec. Records what the dump needs to name the draw (pipeline, counts, the vertex / fragment
// buffer arguments and the index range) and has the GPU write the draw's number once everything before it finished.
// `ib` null for non-indexed draws.
void draw_breadcrumb_locked(MlrMTLRenderCommandEncoder* enc, const char* kind, uint64_t count, uint64_t inst,
                            int64_t base_vertex, uint64_t first, const MlrMTLBuffer* ib, uint64_t ib_off,
                            uint32_t ib_type_bytes, uint64_t indirect_addr = 0) {
    if (__builtin_expect(trail::g_on, 0)) {
        trail::mark_locked(enc, kind, count, inst, first, base_vertex, ib, ib_off, ib_type_bytes, indirect_addr);
    }
    if (!g_draw_bc_on || !enc->cmd_buf || !bc_wanted(enc->cmd_buf)) return;
    const PFN_vkCmdWriteBufferMarkerAMD mark = g_vk->write_buffer_marker();
    if (!mark && !g_draw_bc_record_only) return;  // Mali: records without the GPU marker (g_draw_bc_record_only)
    uint32_t seq = g_draw_bc_seq.fetch_add(1, std::memory_order_relaxed) + 1;
    if (seq == 0) seq = g_draw_bc_seq.fetch_add(1, std::memory_order_relaxed) + 1;  // 0 means "never written"
    DrawBcInfo info;
    {
        const MlrMTLRenderPipelineState* pso = enc->active_pso;
        char d[224];
        std::snprintf(d, sizeof(d), "%s %s+%s count=%llu inst=%llu %s=%lld%s", kind,
                      pso ? trace_fn_tag(pso->vertex_fn).c_str() : "-", pso ? trace_fn_tag(pso->fragment_fn).c_str() : "-",
                      static_cast<unsigned long long>(count), static_cast<unsigned long long>(inst),
                      ib ? "baseVertex" : "vertexStart", static_cast<long long>(ib ? base_vertex : static_cast<int64_t>(first)),
                      pso && !pso->rasterization_enabled ? " (no raster)" : "");
        info.desc = d;
    }
    info.frame = g_present_count.load(std::memory_order_relaxed);
    info.indirect = indirect_addr;
    for (uint8_t i = 0; i < 32; ++i) {
        if (enc->vs_args.buffers[i]) info.bufs.push_back({0, i, enc->vs_buf_base[i], enc->vs_args.buffers[i]});
    }
    for (uint8_t i = 0; i < 32; ++i) {
        if (enc->fs_args.buffers[i]) info.bufs.push_back({1, i, enc->fs_buf_base[i], enc->fs_args.buffers[i]});
    }
    if (ib) {
        info.ib_base = ib->vk_buf.device_address;
        info.ib_size = ib->vk_buf.size;
        info.ib_off = ib_off;
        info.ib_count = count;
        info.ib_type_bytes = ib_type_bytes;
        info.base_vertex = base_vertex;
    }
    {
        std::lock_guard lock(g_draw_bc_mtx);
        (*g_draw_bc_info)[seq % kDrawBcSlots] = std::move(info);
    }
    if (mark) {
        mark(enc->rec->cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_draw_bc_buf.buffer,
             static_cast<VkDeviceSize>(seq % kDrawBcSlots) * 4, seq);
    }
    if (!enc->bc_draws) enc->bc_draws = new std::vector<uint32_t>();
    enc->bc_draws->push_back(seq);
}

// Vertex source statistics (g_stat_draws_vin / g_stat_draws_pulled).
// Counted in the encoder and added to the run-wide counters when it ends (flush_vertex_source): two atomic adds per
// draw on counters every recording thread shares kept their cache line moving between cores.
void count_vertex_source(MlrMTLRenderCommandEncoder* enc, uint64_t verts) {
    if (!enc->active_pso) return;
    if (enc->active_pso->vertex_input) {
        ++enc->vsrc_draws_vin;
        enc->vsrc_verts_vin += verts;
    } else {
        ++enc->vsrc_draws_pulled;
        enc->vsrc_verts_pulled += verts;
    }
}
void flush_vertex_source(MlrMTLRenderCommandEncoder* enc) {
    if (enc->vsrc_draws_vin) {
        g_stat_draws_vin.fetch_add(enc->vsrc_draws_vin, std::memory_order_relaxed);
        g_stat_verts_vin.fetch_add(enc->vsrc_verts_vin, std::memory_order_relaxed);
        enc->vsrc_draws_vin = 0;
        enc->vsrc_verts_vin = 0;
    }
    if (enc->vsrc_draws_pulled) {
        g_stat_draws_pulled.fetch_add(enc->vsrc_draws_pulled, std::memory_order_relaxed);
        g_stat_verts_pulled.fetch_add(enc->vsrc_verts_pulled, std::memory_order_relaxed);
        enc->vsrc_draws_pulled = 0;
        enc->vsrc_verts_pulled = 0;
    }
}

// DIAGNOSTIC: draw bounds check (launcher Debug "Draw bounds check", EXP 0x40000000; from CyPort 0.1.297, Adreno 830
// DEVICE_LOST hunt: Qualcomm's driver reported a GPU read at address 0 in a depth pass, other Adreno GPUs seem to
// return zeros silently). Before each draw the CPU works out what fixed-function fetch will read (vertex buffers of the
// PSO's vertex input, the index buffer, the indirect arguments) and compares it with the bound buffers' sizes. Indices
// are read from the index buffer when the CPU can see it (results cached per buffer range: the check reports what was
// there when the draw was recorded). Works on any GPU. Off by default; costs CPU time while on.
std::atomic<uint64_t> g_dbc_draws{0}, g_dbc_bad{0}, g_dbc_no_indices{0};

// Bytes one vertex attribute of format `f` reads (the formats MTLVertexFormat maps to; others are 4 bytes).
uint32_t vk_vertex_format_bytes(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R8_UINT: case VK_FORMAT_R8_SINT: case VK_FORMAT_R8_UNORM: case VK_FORMAT_R8_SNORM: return 1;
        case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8_SINT: case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R8G8_SNORM:
        case VK_FORMAT_R16_UINT: case VK_FORMAT_R16_SINT: case VK_FORMAT_R16_UNORM: case VK_FORMAT_R16_SNORM:
        case VK_FORMAT_R16_SFLOAT: return 2;
        case VK_FORMAT_R8G8B8_UINT: case VK_FORMAT_R8G8B8_SINT: case VK_FORMAT_R8G8B8_UNORM:
        case VK_FORMAT_R8G8B8_SNORM: return 3;
        case VK_FORMAT_R16G16B16_UINT: case VK_FORMAT_R16G16B16_SINT: case VK_FORMAT_R16G16B16_UNORM:
        case VK_FORMAT_R16G16B16_SNORM: case VK_FORMAT_R16G16B16_SFLOAT: return 6;
        case VK_FORMAT_R16G16B16A16_UINT: case VK_FORMAT_R16G16B16A16_SINT: case VK_FORMAT_R16G16B16A16_UNORM:
        case VK_FORMAT_R16G16B16A16_SNORM: case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R32G32_SFLOAT:
        case VK_FORMAT_R32G32_SINT: case VK_FORMAT_R32G32_UINT: return 8;
        case VK_FORMAT_R32G32B32_SFLOAT: case VK_FORMAT_R32G32B32_SINT: case VK_FORMAT_R32G32B32_UINT: return 12;
        case VK_FORMAT_R32G32B32A32_SFLOAT: case VK_FORMAT_R32G32B32A32_SINT: case VK_FORMAT_R32G32B32A32_UINT: return 16;
        default: return 4;  // 4-byte formats: RGBA8, R16G16, R32, packed 32-bit, BGRA8
    }
}

// What a draw's indices hold: smallest and largest index other than the restart value, and how many restart values.
struct DbcIndexRange {
    uint32_t min = 0, max = 0;
    uint64_t restarts = 0;
    bool any = false;
};
// nullopt when the index buffer is not visible to the CPU.
std::optional<DbcIndexRange> dbc_index_range(const MlrMTLBuffer* ib, uint64_t off, uint64_t count, bool u16) {
    const uint8_t* base = static_cast<const uint8_t*>(ib->vk_buf.mapped);
    const uint64_t isz = u16 ? 2 : 4;
    if (!base || off + count * isz > ib->vk_buf.size) return std::nullopt;
    struct Key {
        VkBuffer b;
        uint64_t off, count;
        bool u16;
        bool operator==(const Key& o) const { return b == o.b && off == o.off && count == o.count && u16 == o.u16; }
    };
    struct KeyHash {
        size_t operator()(const Key& k) const {
            uint64_t h = reinterpret_cast<uint64_t>(k.b) * 0x9E3779B97F4A7C15ull;
            h ^= (k.off + 0x632BE59BD9B4E019ull) * 0xBF58476D1CE4E5B9ull;
            h ^= (k.count * 2 + (k.u16 ? 1 : 0)) * 0x94D049BB133111EBull;
            return static_cast<size_t>(h ^ (h >> 31));
        }
    };
    static std::mutex mtx;
    static std::unordered_map<Key, DbcIndexRange, KeyHash> cache;
    const Key key{ib->vk_buf.buffer, off, count, u16};
    {
        std::lock_guard lock(mtx);
        auto it = cache.find(key);
        if (it != cache.end()) return it->second;
    }
    DbcIndexRange r;
    r.min = UINT32_MAX;
    const uint32_t restart = u16 ? 0xFFFFu : 0xFFFFFFFFu;
    for (uint64_t i = 0; i < count; ++i) {
        uint32_t v;
        if (u16) {
            uint16_t s;
            std::memcpy(&s, base + off + i * 2, 2);
            v = s;
        } else {
            std::memcpy(&v, base + off + i * 4, 4);
        }
        if (v == restart) {
            ++r.restarts;
            continue;
        }
        r.any = true;
        r.min = std::min(r.min, v);
        r.max = std::max(r.max, v);
    }
    if (!r.any) r.min = 0;
    std::lock_guard lock(mtx);
    if (cache.size() > (1u << 18)) cache.clear();
    cache.emplace(key, r);
    return r;
}

// Logs one problem: the first time for each (kind, shaders, binding), and every problem's count in the summary line.
void dbc_report(const MlrMTLRenderCommandEncoder* enc, const char* kind, int binding, const char* fmt, ...)
    __attribute__((format(printf, 4, 5)));
void dbc_report(const MlrMTLRenderCommandEncoder* enc, const char* kind, int binding, const char* fmt, ...) {
    g_dbc_bad.fetch_add(1, std::memory_order_relaxed);
    const MlrMTLRenderPipelineState* pso = enc->active_pso;
    const std::string vs = pso ? trace_fn_tag(pso->vertex_fn) : std::string("-");
    const std::string fs = pso ? trace_fn_tag(pso->fragment_fn) : std::string("-");
    {
        static std::mutex mtx;
        static std::unordered_set<std::string> seen;
        std::lock_guard lock(mtx);
        if (seen.size() >= 256) return;
        if (!seen.insert(std::string(kind) + "|" + vs + "|" + fs + "|" + std::to_string(binding)).second) return;
    }
    char detail[320];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(detail, sizeof(detail), fmt, ap);
    va_end(ap);
    MLR_LOGW(kTag, "DRAW BOUNDS %s: %s+%s pass %.0fx%.0f frame %llu: %s", kind, vs.c_str(), fs.c_str(),
             static_cast<double>(enc->cur_vp.width), static_cast<double>(std::fabs(enc->cur_vp.height)),
             static_cast<unsigned long long>(g_present_count.load(std::memory_order_relaxed)), detail);
}

// `ib` null for non-indexed draws (then `first` / `count` are the vertices); `count` / `inst_count` unknown (indirect)
// = UINT64_MAX; `ind` = the indirect argument buffer (null for direct draws).
void draw_bounds_check(const MlrMTLRenderCommandEncoder* enc, uint64_t prim, uint64_t first, uint64_t count,
                       uint64_t inst_count, uint64_t base_inst, const MlrMTLBuffer* ib, uint64_t ib_off, bool ib_u16,
                       int64_t base_vertex, const MlrMTLBuffer* ind, uint64_t ind_off) {
    const uint64_t n = g_dbc_draws.fetch_add(1, std::memory_order_relaxed) + 1;
    if ((n & 0x3FFFF) == 0) {
        MLR_LOGI(kTag, "Draw bounds check: %llu draws, %llu problems, %llu indexed draws with indices the CPU cannot "
                 "see", static_cast<unsigned long long>(n),
                 static_cast<unsigned long long>(g_dbc_bad.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_dbc_no_indices.load(std::memory_order_relaxed)));
    }
    if (ind) {
        const uint64_t need = ind_off + (ib ? 20u : 16u);
        if (ind->vk_buf.buffer == VK_NULL_HANDLE || need > ind->vk_buf.size || (ind_off & 3) != 0) {
            dbc_report(enc, "indirect args", -1, "indirect buffer size %llu, args at %llu..%llu",
                       static_cast<unsigned long long>(ind->vk_buf.size), static_cast<unsigned long long>(ind_off),
                       static_cast<unsigned long long>(need));
        }
    }
    if (count == 0) return;  // a direct draw of nothing reads nothing
    const bool strip = prim == 2 || prim == 4;  // MTLPrimitiveTypeLineStrip / TriangleStrip: restart is on
    bool vertex_known = !ib && count != UINT64_MAX;
    uint64_t vmin = first, vmax = vertex_known ? first + count - 1 : first;
    if (ib && count != UINT64_MAX) {
        const uint64_t isz = ib_u16 ? 2 : 4;
        if (ib_off + count * isz > ib->vk_buf.size) {
            dbc_report(enc, "index buffer", -1, "index buffer size %llu, %llu %s indices from offset %llu end at %llu",
                       static_cast<unsigned long long>(ib->vk_buf.size), static_cast<unsigned long long>(count),
                       ib_u16 ? "u16" : "u32", static_cast<unsigned long long>(ib_off),
                       static_cast<unsigned long long>(ib_off + count * isz));
        } else if (const auto r = dbc_index_range(ib, ib_off, count, ib_u16)) {
            if (r->restarts && !strip) {
                dbc_report(enc, "restart index in a list", -1, "%llu of %llu indices are %s in a %s draw (no restart: "
                           "the GPU fetches vertex %u + baseVertex)", static_cast<unsigned long long>(r->restarts),
                           static_cast<unsigned long long>(count), ib_u16 ? "0xFFFF" : "0xFFFFFFFF",
                           prim == 0 ? "point" : prim == 1 ? "line" : "triangle", ib_u16 ? 0xFFFFu : 0xFFFFFFFFu);
            }
            const int64_t lo = static_cast<int64_t>(r->min) + base_vertex;
            const int64_t hi = static_cast<int64_t>(r->max) + base_vertex;
            if (r->any && lo < 0) {
                dbc_report(enc, "negative vertex", -1, "index %u + baseVertex %lld = %lld", r->min,
                           static_cast<long long>(base_vertex), static_cast<long long>(lo));
            }
            vertex_known = r->any;
            vmin = static_cast<uint64_t>(std::max<int64_t>(lo, 0));
            vmax = static_cast<uint64_t>(std::max<int64_t>(hi, 0));
            // A list's restart values are fetched as real vertices.
            if (r->restarts && !strip) {
                const int64_t rv = static_cast<int64_t>(ib_u16 ? 0xFFFFll : 0xFFFFFFFFll) + base_vertex;
                vertex_known = true;
                vmax = std::max<uint64_t>(vmax, static_cast<uint64_t>(std::max<int64_t>(rv, 0)));
            }
        } else {
            g_dbc_no_indices.fetch_add(1, std::memory_order_relaxed);
        }
    }
    const VertexInputState* vi = enc->active_pso ? enc->active_pso->vertex_input : nullptr;
    if (!vi) return;
    const uint64_t imax = base_inst + std::max<uint64_t>(1, inst_count) - 1;
    const bool inst_known = inst_count != UINT64_MAX;
    const bool dyn = vi->dyn_stride_mask != 0 && g_pfn_bind_vb2;
    for (const auto& b : vi->bindings) {
        if (b.binding >= 32 || b.binding == kZeroVertexBinding) continue;
        uint64_t attr_end = 0;
        for (const auto& a : vi->attrs) {
            if (a.binding == b.binding) attr_end = std::max<uint64_t>(attr_end, a.offset + vk_vertex_format_bytes(a.format));
        }
        if (attr_end == 0) continue;
        const VkBuffer vb = enc->vb_buf[b.binding];
        if (vb == VK_NULL_HANDLE) {
            // bind_vertex_buffers_locked binds the zero-filled null buffer here.
            dbc_report(enc, "no vertex buffer", static_cast<int>(b.binding),
                       "binding %u has no buffer (the null buffer is bound, %u bytes per element read)", b.binding,
                       static_cast<unsigned>(attr_end));
            continue;
        }
        uint64_t stride = b.stride;
        if (dyn && (vi->dyn_stride_mask & (1u << b.binding))) stride = enc->vb_stride[b.binding];
        const bool per_inst = b.inputRate == VK_VERTEX_INPUT_RATE_INSTANCE;
        if (per_inst ? !inst_known : !vertex_known) continue;
        const uint64_t elem = per_inst ? imax : vmax;
        const uint64_t vo = enc->vb_off[b.binding];
        const uint64_t end = enc->vb_end[b.binding];
        const uint64_t need = vo + elem * stride + attr_end;
        if (need > end) {
            const bool bytes = (enc->vb_bytes_mask & (1u << b.binding)) != 0;
            dbc_report(enc, bytes ? "vertex bytes overrun" : "vertex buffer overrun", static_cast<int>(b.binding),
                       "binding %u (%s, stride %llu): %s %llu (min %llu) reads up to byte %llu of %s ending at %llu "
                       "(offset %llu, %llu bytes past the end)", b.binding, per_inst ? "per instance" : "per vertex",
                       static_cast<unsigned long long>(stride), per_inst ? "instance" : "vertex",
                       static_cast<unsigned long long>(elem),
                       static_cast<unsigned long long>(per_inst ? base_inst : vmin),
                       static_cast<unsigned long long>(need), bytes ? "the setVertexBytes copy" : "the buffer",
                       static_cast<unsigned long long>(end), static_cast<unsigned long long>(vo),
                       static_cast<unsigned long long>(need - end));
        }
    }
}

bool skip_empty_indirect();

// A draw into a compression target (bake_skip.hpp), recorded with its vertex count in memory: blit_buf_to_tex makes it 0 if
// the texture turns out to go without the level. False: draw as always.
bool draw_spareable_locked(MlrMTLRenderCommandEncoder* enc, uint64_t vcount, uint64_t inst_count, uint64_t vstart,
                           uint64_t base_inst) {
    if (!enc->bake_image || enc->rec != enc->cmd_buf || base_inst != 0) return false;
    const VkDrawIndirectCommand args{static_cast<uint32_t>(vcount), static_cast<uint32_t>(inst_count),
                                     static_cast<uint32_t>(vstart), 0};
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceSize off = 0;
    uint8_t* host = nullptr;
    if (!alloc_args_ring(enc->rec, enc->cmd_buf, &args, sizeof(args), &buf, &off, &host) || !host) return false;
    if (skip_empty_indirect()) {
        vkCmdDrawIndirectCount(enc->rec->cmd, buf, off, buf, off, 1, sizeof(args));
    } else {
        vkCmdDrawIndirect(enc->rec->cmd, buf, off, 1, sizeof(args));
    }
    enc->cmd_buf->scratch.get().drawn(enc->bake_image, enc->bake_level, reinterpret_cast<uint32_t*>(host));
    g_stat_bake_draws.fetch_add(1, std::memory_order_relaxed);
    return true;
}

// A draw has been recorded. Has it given the depth buffer new contents from one side to the other, whatever was there? A
// rectangle (or one large triangle) over the whole pass that writes the depth and compares with nothing: how a depth buffer is
// scaled down, and how a program clears one inside a pass. From here on the pass is one that is drawn again (PassHistory).
void note_depth_filled(MlrMTLRenderCommandEncoder* enc, uint64_t vertices, uint64_t instances) {
    const DepthStencilValues& ds = enc->raster.ds;
    if (__builtin_expect(!ds.depth_write || ds.depth_cmp != 7 || vertices > 6 || instances > 1, 1)) return;
    if (!enc->pass_depth || !enc->pass_depth_kept || !enc->active_pso || !enc->active_pso->rasterization_enabled) return;
    const VkViewport& v = enc->cur_vp;  // its height is negative as a rule (enc_set_viewport)
    const VkRect2D& c = enc->cur_sc;
    const float x0 = std::max(v.x, static_cast<float>(c.offset.x));
    const float y0 = std::max(std::min(v.y, v.y + v.height), static_cast<float>(c.offset.y));
    const float x1 = std::min(v.x + v.width, static_cast<float>(c.offset.x) + static_cast<float>(c.extent.width));
    const float y1 = std::min(std::max(v.y, v.y + v.height), static_cast<float>(c.offset.y) + static_cast<float>(c.extent.height));
    const uint64_t screen = g_drawable_size.load(std::memory_order_relaxed);
    if (!stands_for_pass(x0, y0, x1, y1, enc->pass_w, enc->pass_h, static_cast<uint32_t>(screen >> 32),
                         static_cast<uint32_t>(screen))) {
        return;
    }
    enc->pass_redrawn = g_pass_history.redrawn(g_present_count.load(std::memory_order_relaxed), enc->att_hash, enc->pass_depth,
                                               true, enc->pass_view);
}

void enc_draw_primitives_impl(
    MlrMTLRenderCommandEncoder* enc,
    uint64_t prim,
    uint64_t vstart,
    uint64_t vcount,
    uint64_t inst_count,
    uint64_t base_inst) {
    gbuf_log::note_call(enc);
    if (!enc || !enc->rec || enc->rec->cmd == VK_NULL_HANDLE || !enc->in_render_pass) return;
    if (vcount == 0 || inst_count == 0) return;  // draws nothing (up to 0.3.7: one instance)
    if (bg3fx::skip_draw(enc) || scene_detail::skip_draw(enc, vcount * inst_count)) return;
    if (!draw_pipeline(enc, {.kind = DrawCall::kDirect, .prim = prim, .first = vstart, .count = vcount, .instances = inst_count,
                             .base_instance = base_inst})) return;
    bool ready = ensure_bindless_infra();
    PushConstantsData pc{};
    if (ready) {
        resolve_draw_push_constants(enc, pc);
    }
    if (probe_log_draw(enc, "draw")) return;  // machlator_skip_passes
    if (g_draw_bounds_check.load(std::memory_order_relaxed)) {
        draw_bounds_check(enc, prim, vstart, vcount, inst_count, base_inst, nullptr, 0, false, 0, nullptr, 0);
    }
    const bool no_raster = enc->active_pso && !enc->active_pso->rasterization_enabled;
    VkPipeline by_class = VK_NULL_HANDLE;
    if (!class_pipeline(enc, prim, no_raster, by_class)) return;
    {
        RecGuard rg(enc->rec);
        if (ready) {
            bind_graphics_push_and_desc_locked(enc->rec, pc, enc);
        }
        if (!cmd_set_primitive_type(enc->rec, prim, no_raster)) return;
        apply_raster_state_locked(enc, by_class);
        bind_vertex_buffers_locked(enc);
        if (enc->dp_pass) {
            frame_probe::dp_note_data(enc, VK_NULL_HANDLE, 0, false, 0, static_cast<int64_t>(vstart));
            frame_probe::dp_draw_begin(enc, "draw", vcount * std::max<uint64_t>(1, inst_count));
        }
        if (!draw_spareable_locked(enc, vcount, inst_count, vstart, base_inst)) {
            vkCmdDraw(enc->rec->cmd, static_cast<uint32_t>(vcount),
                      static_cast<uint32_t>(std::max<uint64_t>(1, inst_count)),
                      static_cast<uint32_t>(vstart), static_cast<uint32_t>(base_inst));
        }
        frame_probe::dp_draw_end(enc);
        draw_breadcrumb_locked(enc, "draw", vcount, std::max<uint64_t>(1, inst_count), 0, vstart, nullptr, 0, 0);
    }
    ++enc->prof_draws;  // added to g_total_draw_count when the pass ends (enc_end_encoding)
    enc->prof_verts += vcount * std::max<uint64_t>(1, inst_count);
    enc->prof_inst += std::max<uint64_t>(1, inst_count);
    note_depth_filled(enc, vcount, inst_count);
    gbuf_log::note_draw(enc, 0, nullptr, vstart, 0, vcount, std::max<uint64_t>(1, inst_count), 0, base_inst);
    skin_stats::count_draw(enc, vcount * std::max<uint64_t>(1, inst_count));
    count_vertex_source(enc, vcount * std::max<uint64_t>(1, inst_count));
    lrz_stats::count_draw(enc);
    if (enc->is_swapchain_pass) {
        g_swap_draw_count.fetch_add(1, std::memory_order_relaxed);
        g_swap_depth_state[((enc->raster.ds.depth_cmp & 7) << 1) | (enc->raster.ds.depth_write ? 1 : 0)].fetch_add(
            1, std::memory_order_relaxed);
        const uint64_t sdc = g_swap_draw_log_count.load(std::memory_order_relaxed) >= 5
                                 ? 6 : g_swap_draw_log_count.fetch_add(1, std::memory_order_relaxed) + 1;
        if (sdc <= 5) {
            auto* vsf = enc->active_pso ? enc->active_pso->vertex_fn : nullptr;
            auto* fsf = enc->active_pso ? enc->active_pso->fragment_fn : nullptr;
            MLR_LOGI(kTag, "SWAP Draw #%llu: drawPrimitives vcount=%llu inst=%llu vs=%s(%zu)%s fs=%s(%zu)%s",
                     static_cast<unsigned long long>(sdc), static_cast<unsigned long long>(vcount),
                     static_cast<unsigned long long>(inst_count),
                     fn_name_or(vsf, "stub"), fn_words(vsf), fn_tag(vsf),
                     fn_name_or(fsf, "stub"), fn_words(fsf), fn_tag(fsf));
            const DepthStencilValues& ds = enc->raster.ds;
            MLR_LOGI(kTag, "SWAP Draw state: depth cmp=%u write=%u cull=%u winding=%u viewport=%.0fx%.0f+%.0f+%.0f "
                     "scissor=%ux%u+%d+%d", ds.depth_cmp, ds.depth_write ? 1 : 0,
                     static_cast<unsigned>(enc->raster.cull), static_cast<unsigned>(enc->raster.winding),
                     static_cast<double>(enc->cur_vp.width), static_cast<double>(enc->cur_vp.height),
                     static_cast<double>(enc->cur_vp.x), static_cast<double>(enc->cur_vp.y),
                     enc->cur_sc.extent.width, enc->cur_sc.extent.height, enc->cur_sc.offset.x, enc->cur_sc.offset.y);
            char vb[256];
            int vn = 0, bound = 0;
            vb[0] = 0;
            for (int i = 0; i < 32; ++i) {
                if (!enc->vs_buf_base[i]) continue;
                ++bound;
                if (vn < 5) {
                    vn += std::snprintf(vb + vn, sizeof(vb) - static_cast<size_t>(vn), " [%d]=0x%llx", i,
                                        static_cast<unsigned long long>(enc->vs_buf_base[i]));
                }
            }
            MLR_LOGI(kTag, "SWAP Draw vertex buffers: %d bound, args_bda=0x%llx%s", bound,
                     static_cast<unsigned long long>(enc->vs_args_bda), vb);
        }
    }
    // Only the first five draws of the run are logged: after that the counter is only read (a write per draw from
    // every recording thread kept its cache line moving between cores).
    const uint64_t dc = g_draw_log_count.load(std::memory_order_relaxed) < 5
                            ? g_draw_log_count.fetch_add(1, std::memory_order_relaxed) + 1
                            : UINT64_MAX;
    if (dc <= 5) {
        MLR_LOGI(kTag, "Draw #%llu: drawPrimitives prim=%llu vstart=%llu vcount=%llu inst=%llu swap=%d",
                 static_cast<unsigned long long>(dc), static_cast<unsigned long long>(prim),
                 static_cast<unsigned long long>(vstart),
                 static_cast<unsigned long long>(vcount), static_cast<unsigned long long>(inst_count),
                 enc->is_swapchain_pass ? 1 : 0);
    }
}
void enc_draw_primitives(MlrMTLRenderCommandEncoder* enc, objc::SEL, uint64_t prim, uint64_t vstart, uint64_t vcount) {
    enc_draw_primitives_impl(enc, prim, vstart, vcount, 1, 0);
}

// drawPatches / drawIndexedPatches (direct): patch p's control point i is vertex (or index) p * N + i of a patch
// list (metal_tess.hpp). patchStart goes to the control stage through the vertex StageArgs; a patch index buffer
// (a list of patch ids instead of a range) is not translated.
void enc_draw_patches_impl(MlrMTLRenderCommandEncoder* enc, uint64_t ncp, uint64_t start, uint64_t count,
                           MlrMTLBuffer* patch_idx_buf, MlrMTLBuffer* cp_idx_buf, uint64_t cp_idx_off,
                           uint64_t inst_count, uint64_t base_inst) {
    gbuf_log::note_call(enc);
    if (!enc || !enc->rec || enc->rec->cmd == VK_NULL_HANDLE || !enc->in_render_pass || count == 0 || inst_count == 0) return;
    MlrMTLRenderPipelineState* pso = enc->active_pso;
    static std::atomic<uint32_t> s_warn{0};
    auto drop = [&](const char* why) {
        if (s_warn.fetch_add(1, std::memory_order_relaxed) < 10) {
            MLR_LOGW(kTag, "drawPatches dropped: %s (vs=%s ncp=%llu patches=%llu)", why,
                     pso ? fn_name_or(pso->vertex_fn, "none") : "none", static_cast<unsigned long long>(ncp),
                     static_cast<unsigned long long>(count));
        }
    };
    if (!pso || !pso->tess) return drop("the pipeline state has no post-tessellation vertex function");
    if (patch_idx_buf) return drop("patch index buffer not translated");
    if (ncp != pso->tess_cfg.cps) return drop("control-point count differs from the function's patch size");
    if (cp_idx_buf && (cp_idx_buf->vk_buf.buffer == VK_NULL_HANDLE || pso->tess_cp_index_type == 0)) {
        return drop("control-point index buffer without a buffer or an index type");
    }
    if (scene_detail::skip_draw(enc, 0)) return;
    const VkPipeline pipe = draw_pipeline(enc, {.kind = DrawCall::kPatches});
    if (pipe == VK_NULL_HANDLE && enc->pso_pending) return;  // still being built
    if (pipe == VK_NULL_HANDLE) return drop("no tessellation pipeline");
    if (enc->vs_args.grid_size[2] != static_cast<uint32_t>(start)) {
        enc->vs_args.grid_size[2] = static_cast<uint32_t>(start);
        enc->vs_args_dirty = true;
    }
    const bool ready = ensure_bindless_infra();
    PushConstantsData pc{};
    if (ready) resolve_draw_push_constants(enc, pc);
    if (probe_log_draw(enc, "drawPatches")) return;  // machlator_skip_passes
    const uint32_t first = static_cast<uint32_t>(start * ncp), n = static_cast<uint32_t>(count * ncp);
    const uint32_t inst = static_cast<uint32_t>(std::max<uint64_t>(1, inst_count));
    {
        RecGuard rg(enc->rec);
        if (ready) bind_graphics_push_and_desc_locked(enc->rec, pc, enc);
        if (g_dyn_topology) {
            MlrMTLCommandBuffer* cb = enc->rec;
            if (cb->cur_prim_topology != static_cast<int32_t>(VK_PRIMITIVE_TOPOLOGY_PATCH_LIST)) {
                g_pfn_set_topology(cb->cmd, VK_PRIMITIVE_TOPOLOGY_PATCH_LIST);
                cb->cur_prim_topology = static_cast<int32_t>(VK_PRIMITIVE_TOPOLOGY_PATCH_LIST);
            }
            if (cb->cur_prim_restart != static_cast<int32_t>(VK_FALSE)) {
                g_pfn_set_restart(cb->cmd, VK_FALSE);
                cb->cur_prim_restart = static_cast<int32_t>(VK_FALSE);
            }
        }
        apply_raster_state_locked(enc);
        bind_vertex_buffers_locked(enc);
        if (enc->dp_pass) frame_probe::dp_draw_begin(enc, "drawPatches", static_cast<uint64_t>(n) * inst);
        if (cp_idx_buf) {
            const VkIndexType it = pso->tess_cp_index_type == 1 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
            bind_index_buffer_locked(enc, cp_idx_buf->vk_buf.buffer, cp_idx_off, it);
            vkCmdDrawIndexed(enc->rec->cmd, n, inst, first, 0, static_cast<uint32_t>(base_inst));
            draw_breadcrumb_locked(enc, "drawIndexedPatches", n, inst, first, 0, cp_idx_buf, cp_idx_off,
                                   it == VK_INDEX_TYPE_UINT16 ? 2u : 4u);
        } else {
            vkCmdDraw(enc->rec->cmd, n, inst, first, static_cast<uint32_t>(base_inst));
            draw_breadcrumb_locked(enc, "drawPatches", n, inst, 0, first, nullptr, 0, 0);
        }
        frame_probe::dp_draw_end(enc);
    }
    ++enc->prof_draws;
    enc->prof_verts += static_cast<uint64_t>(n) * inst;
    gbuf_log::note_draw(enc, 1, cp_idx_buf, cp_idx_buf ? cp_idx_off : first, 0, n, inst, 0, base_inst);
    // The first draws, and a few much later ones: what the draw is given. The factors are what the CPU sees in the
    // buffer while the draw is encoded, i.e. what an earlier frame's kernel left there (this frame's kernel has not
    // run yet): zeros in the later lines mean the kernel's results never reach the buffers the draws read, sane
    // numbers that they do. Zero or NaN edge factors cull a patch.
    static std::atomic<uint64_t> s_log{0};
    const uint64_t nth = s_log.fetch_add(1, std::memory_order_relaxed) + 1;
    if (nth <= 4 || nth == 300 || nth == 301 || nth == 3000 || nth == 3001 || nth == 30000) {
        auto half = [](uint16_t h) {
            const int e = (h >> 10) & 31, m = h & 1023;
            const float v = e == 0 ? std::ldexp(static_cast<float>(m), -24)
                                   : e == 31 ? (m ? std::nanf("") : HUGE_VALF)
                                             : std::ldexp(static_cast<float>(m | 1024), e - 25);
            return static_cast<double>((h & 0x8000) ? -v : v);
        };
        const bool quad = pso->tess_cfg.domain == 2;
        const uint32_t fsize = quad ? 12u : 8u, nf = quad ? 6u : 4u;
        std::string factors = enc->tess_factor_host ? "" : " not readable by the CPU";
        uint32_t zero = 0, looked = 0;
        if (enc->tess_factor_host && (pso->tess_cfg.factor_step & 1u)) {
            const uint64_t avail = enc->tess_factor_host_bytes / fsize;
            const uint64_t end = std::min<uint64_t>(start + count, avail);
            for (uint64_t p = start; p < end && p < start + 256; ++p, ++looked) {
                uint16_t h[6]{};
                std::memcpy(h, enc->tess_factor_host + p * fsize, nf * 2);
                bool z = false;
                for (uint32_t i = 0; i < (quad ? 4u : 3u); ++i) z |= !(half(h[i]) > 0.0);
                zero += z ? 1 : 0;
                if (p < start + 2 || p + 1 == end) {
                    char b[96];
                    int n = std::snprintf(b, sizeof(b), " [patch %llu:", static_cast<unsigned long long>(p));
                    for (uint32_t i = 0; i < nf && n < static_cast<int>(sizeof(b)); ++i) {
                        n += std::snprintf(b + n, sizeof(b) - static_cast<size_t>(n), " %.2f", half(h[i]));
                    }
                    factors += b;
                    factors += "]";
                }
            }
        }
        std::string layout;
        if (const VertexInputState* vi = pso->vertex_input) {
            for (const auto& a : vi->attrs) {
                char b[48];
                std::snprintf(b, sizeof(b), " %u:b%u+%u/vk%d", a.location, a.binding, a.offset, static_cast<int>(a.format));
                layout += b;
            }
            for (const auto& bd : vi->bindings) {
                char b[40];
                std::snprintf(b, sizeof(b), " b%u stride %u", bd.binding, bd.stride);
                layout += b;
            }
        }
        MLR_LOGI(kTag, "drawPatches #%llu: vs=%s ncp=%llu start=%llu patches=%llu inst=%u indexed=%d factors=0x%08x%08x "
                 "stride=%u cull=%u frontFace=%u | factors%s, %u of the first %u patches culled (an edge factor <= 0 or "
                 "NaN) | control points (location:buffer+offset/VkFormat):%s", static_cast<unsigned long long>(nth),
                 fn_name_or(pso->vertex_fn, "none"), static_cast<unsigned long long>(ncp),
                 static_cast<unsigned long long>(start), static_cast<unsigned long long>(count), inst,
                 cp_idx_buf ? 1 : 0, enc->vs_args.grid_size[1], enc->vs_args.grid_size[0], enc->vs_args.grid_size[3],
                 enc->raster.cull, enc->raster.winding, factors.c_str(), zero, looked, layout.c_str());
    }
}
// Mesa issue 17166 (indexed_draw_split.hpp): a direct indexed draw above g_split_threshold indices, recorded as chunks
// of the same index buffer binding (firstIndex advances; vertexOffset, instanceCount and firstInstance unchanged).
// With g_split_wait an execution-only barrier VERTEX_SHADER -> VERTEX_SHADER separates the chunks (the render pass's
// self-dependency kSplitSelfDep makes it legal; Turnip emits it as CP_WAIT_FOR_IDLE before the next draw). An instanced
// draw is cut chunk-major: every instance of chunk 0, then of chunk 1, ... -- the same primitives, but their order
// across instances differs from the whole draw (counted as kHotSplitInstanced). Strips with primitive restart (every
// Metal strip) are not cut: a cut could split a primitive and the restart indices are only in GPU memory.
void draw_indexed_split_locked(MlrMTLRenderCommandEncoder* enc, uint64_t prim, bool no_raster, uint32_t count,
                               uint32_t inst, int32_t base_vertex, uint32_t base_inst) {
    VkCommandBuffer cmd = enc->rec->cmd;
    bool restart = false;
    const draw_split::Topology topo = draw_topology(prim, no_raster, &restart);
    const draw_split::Plan p = draw_split::plan(topo, restart, count, g_split_threshold);
    if (p.kind != draw_split::Kind::Split) {
        hot_add(kHotSplitKept);
        static std::atomic<uint32_t> s_kept_log{0};
        if (s_kept_log.fetch_add(1, std::memory_order_relaxed) < 5) {
            MLR_LOGW(kTag, "Indexed draw split: draw of %u indices x %u instances left WHOLE (%s, MTLPrimitiveType %llu) "
                     "-- it may still hang Adreno 830", count, inst,
                     p.kind == draw_split::Kind::KeptRestart ? "strip with primitive restart" : "topology not handled",
                     static_cast<unsigned long long>(prim));
        }
        vkCmdDrawIndexed(cmd, count, inst, 0, base_vertex, base_inst);
        return;
    }
    const bool wait = g_split_wait;
    bool first = true;
    draw_split::for_each_chunk(p, count, [&](uint32_t start, uint32_t n) {
        if (!first && wait) {
            vkCmdPipelineBarrier(cmd, kSplitWaitStages, kSplitWaitStages, 0, 0, nullptr, 0, nullptr, 0, nullptr);
        }
        first = false;
        vkCmdDrawIndexed(cmd, n, inst, start, base_vertex, base_inst);
    });
    hot_add(kHotSplitDraws);
    hot_add(kHotSplitChunks, p.chunks);
    if (wait) hot_add(kHotSplitBarriers, p.chunks - 1);
    if (inst > 1) hot_add(kHotSplitInstanced);
    static std::atomic<uint32_t> s_log{0};
    if (s_log.fetch_add(1, std::memory_order_relaxed) < 5) {
        MLR_LOGI(kTag, "Indexed draw split: %u indices x %u instances (MTLPrimitiveType %llu%s) -> %u chunks of %u%s",
                 count, inst, static_cast<unsigned long long>(prim), no_raster ? ", no rasterization" : "", p.chunks,
                 p.step, wait ? " with a vertex-stage barrier between them" : ", no barrier");
    }
}

void enc_draw_indexed_impl(
    MlrMTLRenderCommandEncoder* enc,
    uint64_t prim,
    uint64_t idx_count,
    uint64_t idx_type,
    MlrMTLBuffer* idx_buf,
    uint64_t idx_off,
    uint64_t inst_count,
    int64_t base_vertex,
    uint64_t base_inst) {
    gbuf_log::note_call(enc);
    if (!enc || !enc->rec || enc->rec->cmd == VK_NULL_HANDLE || !enc->in_render_pass ||
        !idx_buf || idx_buf->vk_buf.buffer == VK_NULL_HANDLE || idx_count == 0 || inst_count == 0) return;
    if (bg3fx::skip_draw(enc) || scene_detail::skip_draw(enc, idx_count * inst_count)) return;
    const DrawCall call{.kind = DrawCall::kIndexed, .prim = prim, .count = idx_count, .instances = inst_count,
                        .base_instance = base_inst, .base_vertex = base_vertex, .indices = idx_buf, .index_type = idx_type,
                        .indices_at = idx_off};
    if (draw_merge::on() && draw_merge::join(enc, call)) {
        ++enc->prof_draws;
        enc->prof_verts += idx_count;
        ++enc->prof_inst;
        count_vertex_source(enc, idx_count);
        return;
    }
    if (!draw_pipeline(enc, call)) return;
    bool ready = ensure_bindless_infra();
    PushConstantsData pc{};
    if (ready) {
        resolve_draw_push_constants(enc, pc);
    }
    VkIndexType vk_it = (idx_type == 0) ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
    if (probe_log_draw(enc, "drawIndexed")) return;  // machlator_skip_passes
    uint64_t thinned = 0;  // indices of this mesh that are not drawn (scene_detail)
    if (g_draw_bounds_check.load(std::memory_order_relaxed)) {
        draw_bounds_check(enc, prim, 0, idx_count, inst_count, base_inst, idx_buf, idx_off,
                          vk_it == VK_INDEX_TYPE_UINT16, base_vertex, nullptr, 0);
    }
    const bool no_raster = enc->active_pso && !enc->active_pso->rasterization_enabled;
    VkPipeline by_class = VK_NULL_HANDLE;
    if (!class_pipeline(enc, prim, no_raster, by_class)) return;
    draw_merge::First run;  // of merged draws, with this one as its first
    if (draw_merge::on() && ready) run = draw_merge::begin(enc, call, by_class);
    {
        RecGuard rg(enc->rec);
        if (ready) {
            bind_graphics_push_and_desc_locked(enc->rec, pc, enc);
        }
        if (!cmd_set_primitive_type(enc->rec, prim, no_raster)) return;
        apply_raster_state_locked(enc, by_class);
        bind_index_buffer_locked(enc, idx_buf->vk_buf.buffer, idx_off, vk_it);
        bind_vertex_buffers_locked(enc);
        if (enc->dp_pass) {
            frame_probe::dp_note_data(enc, idx_buf->vk_buf.buffer, idx_off, vk_it == VK_INDEX_TYPE_UINT16, idx_count, base_vertex);
            frame_probe::dp_draw_begin(enc, "drawIndexed", idx_count * std::max<uint64_t>(1, inst_count));
        }
        if (__builtin_expect(run.host != nullptr, 0)) {
            draw_merge::record_locked(enc, run, call);
        } else if (__builtin_expect(g_split_threshold != 0 && idx_count > g_split_threshold, 0)) {
            draw_indexed_split_locked(enc, prim, no_raster, static_cast<uint32_t>(idx_count),
                                      static_cast<uint32_t>(std::max<uint64_t>(1, inst_count)),
                                      static_cast<int32_t>(base_vertex), static_cast<uint32_t>(base_inst));
        } else if (const uint32_t quarters = prim == 3 ? scene_detail::quarters(enc) : kWholePlants; quarters < kWholePlants) {
            // A plant drawn in part. What follows counts what is drawn. (0: the setting changed since the test above.)
            const uint32_t drawn = draw_part(static_cast<uint32_t>(idx_count), std::max(1u, quarters), [&](uint32_t first, uint32_t count) {
                vkCmdDrawIndexed(enc->rec->cmd, count, static_cast<uint32_t>(inst_count), first, static_cast<int32_t>(base_vertex),
                                 static_cast<uint32_t>(base_inst));
            });
            scene_detail::count_out(0, (idx_count - drawn) * inst_count);
            thinned = idx_count - drawn;
        } else {
            vkCmdDrawIndexed(enc->rec->cmd, static_cast<uint32_t>(idx_count),
                             static_cast<uint32_t>(std::max<uint64_t>(1, inst_count)),
                             0, static_cast<int32_t>(base_vertex), static_cast<uint32_t>(base_inst));
        }
        frame_probe::dp_draw_end(enc);
        draw_breadcrumb_locked(enc, "drawIndexed", idx_count, std::max<uint64_t>(1, inst_count), base_vertex, 0, idx_buf,
                               idx_off, vk_it == VK_INDEX_TYPE_UINT16 ? 2u : 4u);
    }
    ++enc->prof_draws;  // added to g_total_draw_count when the pass ends (enc_end_encoding)
    enc->prof_verts += (idx_count - thinned) * std::max<uint64_t>(1, inst_count);
    enc->prof_inst += std::max<uint64_t>(1, inst_count);
    note_depth_filled(enc, idx_count, inst_count);
    gbuf_log::note_draw(enc, 2, idx_buf, idx_off, 0, idx_count, std::max<uint64_t>(1, inst_count), base_vertex, base_inst);
    skin_stats::count_draw(enc, idx_count * std::max<uint64_t>(1, inst_count));
    geo_stats::count_indexed(enc, idx_buf, idx_off, idx_count, inst_count);
    count_vertex_source(enc, idx_count * std::max<uint64_t>(1, inst_count));
    lrz_stats::count_draw(enc);
    if (enc->is_swapchain_pass) {
        g_swap_draw_count.fetch_add(1, std::memory_order_relaxed);
        g_swap_depth_state[((enc->raster.ds.depth_cmp & 7) << 1) | (enc->raster.ds.depth_write ? 1 : 0)].fetch_add(
            1, std::memory_order_relaxed);
        const uint64_t sdc = g_swap_draw_log_count.load(std::memory_order_relaxed) >= 5
                                 ? 6 : g_swap_draw_log_count.fetch_add(1, std::memory_order_relaxed) + 1;
        if (sdc <= 5) {
            auto* vsf = enc->active_pso ? enc->active_pso->vertex_fn : nullptr;
            auto* fsf = enc->active_pso ? enc->active_pso->fragment_fn : nullptr;
            MLR_LOGI(kTag, "SWAP Draw #%llu: drawIndexed count=%llu vs=%s(%zu)%s fs=%s(%zu)%s",
                     static_cast<unsigned long long>(sdc), static_cast<unsigned long long>(idx_count),
                     fn_name_or(vsf, "stub"), fn_words(vsf), fn_tag(vsf),
                     fn_name_or(fsf, "stub"), fn_words(fsf), fn_tag(fsf));
            const DepthStencilValues& ds = enc->raster.ds;
            MLR_LOGI(kTag, "SWAP Draw state: depth cmp=%u write=%u cull=%u winding=%u viewport=%.0fx%.0f+%.0f+%.0f "
                     "scissor=%ux%u+%d+%d", ds.depth_cmp, ds.depth_write ? 1 : 0,
                     static_cast<unsigned>(enc->raster.cull), static_cast<unsigned>(enc->raster.winding),
                     static_cast<double>(enc->cur_vp.width), static_cast<double>(enc->cur_vp.height),
                     static_cast<double>(enc->cur_vp.x), static_cast<double>(enc->cur_vp.y),
                     enc->cur_sc.extent.width, enc->cur_sc.extent.height, enc->cur_sc.offset.x, enc->cur_sc.offset.y);
            char vb[256];
            int vn = 0, bound = 0;
            vb[0] = 0;
            for (int i = 0; i < 32; ++i) {
                if (!enc->vs_buf_base[i]) continue;
                ++bound;
                if (vn < 5) {
                    vn += std::snprintf(vb + vn, sizeof(vb) - static_cast<size_t>(vn), " [%d]=0x%llx", i,
                                        static_cast<unsigned long long>(enc->vs_buf_base[i]));
                }
            }
            MLR_LOGI(kTag, "SWAP Draw vertex buffers: %d bound, args_bda=0x%llx%s", bound,
                     static_cast<unsigned long long>(enc->vs_args_bda), vb);
        }
    }
    // Only the first five draws of the run are logged: after that the counter is only read (a write per draw from
    // every recording thread kept its cache line moving between cores).
    const uint64_t dc = g_draw_log_count.load(std::memory_order_relaxed) < 5
                            ? g_draw_log_count.fetch_add(1, std::memory_order_relaxed) + 1
                            : UINT64_MAX;
    if (dc <= 5) {
        MLR_LOGI(kTag, "Draw #%llu: drawIndexedPrimitives count=%llu type=%s inst=%llu swap=%d",
                 static_cast<unsigned long long>(dc), static_cast<unsigned long long>(idx_count),
                 (idx_type == 0) ? "u16" : "u32", static_cast<unsigned long long>(inst_count),
                 enc->is_swapchain_pass ? 1 : 0);
    }
}

// Indirect arguments with no vertices but a huge instance count (a game's shader counting down from 0) draw nothing on
// Apple's GPUs. On Adreno with Turnip they are the prime suspect for a hang: log 20261219_024851 (0.4.94) ends with the
// GPU 3 s on "0 indices x 4294967295 instances" of a shader without loops. The first word of the arguments is the
// vertex / index count, so it is given as the draw count too, with at most one draw: 0 vertices = no draw at all, any
// other count = the one draw as before. Our own counts of 0 never get here (direct draws leave them out on the CPU).
// 0.4.95 to 0.5.28 did so for every game. Since 0.5.29 only where an engine module asks for it
// (leave_out_empty_indirect_draws): Resident Evil Village ran for up to 14 minutes with plain indirect draws and lost
// the GPU in an indexed indirect draw in every run with the counted ones that reached its world, with the same driver
// file; whether the counted draw is the cause is not proven, but nobody else is known to need it.
std::atomic<bool> g_leave_out_empty_indirect{false};

bool skip_empty_indirect() {
    static const bool s_on = [] {
        const bool asked = g_leave_out_empty_indirect.load(std::memory_order_acquire);
        const bool on = asked && g_vk->is_mesa_turnip() && g_vk->has_draw_indirect_count();
        MLR_LOGI(kTag, "Indirect draws without vertices: %s",
                 on ? "left out by the GPU (the vertex count is the draw count)"
                 : !asked ? "drawn as they are (the usual way)"
                          : "drawn as they are (not Turnip, or no drawIndirectCount)");
        return on;
    }();
    return s_on;
}

namespace icb {
bool put_off_ranges(MlrMTLRenderCommandEncoder* enc, uint64_t prim, MlrMTLBuffer* args, uint64_t args_at);  // metal_runtime_icb.inl
}

// drawPrimitives:indirectBuffer:indirectBufferOffset:
void enc_draw_indirect(MlrMTLRenderCommandEncoder* enc, uint64_t prim, MlrMTLBuffer* ibuf, uint64_t ioff) {
    gbuf_log::note_call(enc);
    if (!enc || !enc->rec || enc->rec->cmd == VK_NULL_HANDLE || !enc->in_render_pass ||
        !ibuf || ibuf->vk_buf.buffer == VK_NULL_HANDLE) return;
    if (scene_detail::skip_draw(enc, 0)) return;
    if (enc->active_pso && !enc->active_pso->rasterization_enabled && icb::put_off_ranges(enc, prim, ibuf, ioff)) return;
    if (!draw_pipeline(enc, {.kind = DrawCall::kIndirect, .prim = prim, .args = ibuf, .args_at = ioff})) return;
    bool ready = ensure_bindless_infra();
    PushConstantsData pc{};
    if (ready) {
        resolve_draw_push_constants(enc, pc);
    }
    if (probe_log_draw(enc, "drawIndirect")) return;  // machlator_skip_passes
    if (g_draw_bounds_check.load(std::memory_order_relaxed)) {
        draw_bounds_check(enc, prim, 0, UINT64_MAX, UINT64_MAX, 0, nullptr, 0, false, 0, ibuf, ioff);
    }
    const bool no_raster = enc->active_pso && !enc->active_pso->rasterization_enabled;
    VkPipeline by_class = VK_NULL_HANDLE;
    if (!class_pipeline(enc, prim, no_raster, by_class)) return;
    RecGuard rg(enc->rec);
    if (ready) {
        bind_graphics_push_and_desc_locked(enc->rec, pc, enc);
    }
    if (!cmd_set_primitive_type(enc->rec, prim, no_raster)) return;
    apply_raster_state_locked(enc, by_class);
    bind_vertex_buffers_locked(enc);
    if (enc->dp_pass) frame_probe::dp_draw_begin(enc, "drawIndirect", 0);
    if (skip_empty_indirect()) {
        vkCmdDrawIndirectCount(enc->rec->cmd, ibuf->vk_buf.buffer, ioff, ibuf->vk_buf.buffer, ioff, 1, 16);
    } else {
        vkCmdDrawIndirect(enc->rec->cmd, ibuf->vk_buf.buffer, ioff, 1, 16);
    }
    frame_probe::dp_draw_end(enc);
    draw_breadcrumb_locked(enc, "drawIndirect", 0, 0, 0, 0, nullptr, 0, 0, ibuf->vk_buf.device_address + ioff);
    ++enc->prof_draws;
    ++enc->prof_indirect;
    if (g_perf_diag && batch_counts::wanted()) batch_counts::note(enc->cmd_buf, ibuf->vk_buf.buffer, ioff, 0, enc->active_sig.color_count());
    gbuf_log::note_draw(enc, 3, ibuf, ioff, 0, 0, 0, 0, 0);
}

// drawIndexedPrimitives:indexType:indexBuffer:indexBufferOffset:indirectBuffer:indirectBufferOffset:
void enc_draw_indexed_indirect(MlrMTLRenderCommandEncoder* enc, uint64_t prim, uint64_t itype, MlrMTLBuffer* ibuf, uint64_t ioff,
                               MlrMTLBuffer* indbuf, uint64_t indoff) {
    gbuf_log::note_call(enc);
    if (!enc || !enc->rec || enc->rec->cmd == VK_NULL_HANDLE || !enc->in_render_pass ||
        !ibuf || ibuf->vk_buf.buffer == VK_NULL_HANDLE ||
        !indbuf || indbuf->vk_buf.buffer == VK_NULL_HANDLE) return;
    if (scene_detail::skip_draw(enc, 0)) return;
    if (!draw_pipeline(enc, {.kind = DrawCall::kIndexedIndirect, .prim = prim, .indices = ibuf, .index_type = itype,
                             .indices_at = ioff, .args = indbuf, .args_at = indoff})) return;
    bool ready = ensure_bindless_infra();
    PushConstantsData pc{};
    if (ready) {
        resolve_draw_push_constants(enc, pc);
    }
    VkIndexType vk_it = (itype == 0) ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
    if (probe_log_draw(enc, "drawIndexedIndirect")) return;  // machlator_skip_passes
    if (g_draw_bounds_check.load(std::memory_order_relaxed)) {
        draw_bounds_check(enc, prim, 0, UINT64_MAX, UINT64_MAX, 0, ibuf, ioff, vk_it == VK_INDEX_TYPE_UINT16, 0,
                          indbuf, indoff);
    }
    const bool no_raster = enc->active_pso && !enc->active_pso->rasterization_enabled;
    VkPipeline by_class = VK_NULL_HANDLE;
    if (!class_pipeline(enc, prim, no_raster, by_class)) return;
    RecGuard rg(enc->rec);
    if (ready) {
        bind_graphics_push_and_desc_locked(enc->rec, pc, enc);
    }
    if (!cmd_set_primitive_type(enc->rec, prim, no_raster)) return;
    apply_raster_state_locked(enc, by_class);
    bind_index_buffer_locked(enc, ibuf->vk_buf.buffer, ioff, vk_it);
    bind_vertex_buffers_locked(enc);
    if (enc->dp_pass) {
        // The arguments as the CPU sees them while recording (what the GPU wrote there last, usually the
        // previous frame's): "args n x i @first+vtx inst" in the PIXELS line, "args ?" when not mappable.
        char label[96] = "drawIndexedIndirect args ?";
        void* base = indbuf->vk_buf.mapped ? indbuf->vk_buf.mapped
                     : indbuf->vk_buf.host_mappable ? g_vk->map_lazily(indbuf->vk_buf) : nullptr;
        if (base && indoff + 20 <= indbuf->vk_buf.size) {
            uint32_t a[5];
            std::memcpy(a, static_cast<const uint8_t*>(base) + indoff, sizeof(a));
            std::snprintf(label, sizeof(label), "drawIndexedIndirect args %ux%u @%u%+d i%u", a[0], a[1], a[2],
                          static_cast<int32_t>(a[3]), a[4]);
        }
        frame_probe::dp_draw_begin(enc, label, 0);
    }
    if (skip_empty_indirect()) {
        vkCmdDrawIndexedIndirectCount(enc->rec->cmd, indbuf->vk_buf.buffer, indoff, indbuf->vk_buf.buffer, indoff, 1, 20);
    } else {
        vkCmdDrawIndexedIndirect(enc->rec->cmd, indbuf->vk_buf.buffer, indoff, 1, 20);
    }
    frame_probe::dp_draw_end(enc);
    // Count 0: the counts are in the indirect arguments, which the DEVICE_LOST dump reads from their buffer.
    draw_breadcrumb_locked(enc, "drawIndexedIndirect", 0, 0, 0, 0, ibuf, ioff,
                           vk_it == VK_INDEX_TYPE_UINT16 ? 2u : 4u, indbuf->vk_buf.device_address + indoff);
    ++enc->prof_draws;
    ++enc->prof_indirect;
    if (g_perf_diag && batch_counts::wanted()) batch_counts::note(enc->cmd_buf, indbuf->vk_buf.buffer, indoff, 0, enc->active_sig.color_count());
    gbuf_log::note_draw(enc, 4, ibuf, ioff, indoff, 0, 0, 0, 0);
}

// Occlusion queries. Metal: draws after setVisibilityResultMode:(Boolean 1 | Counting 2) offset: accumulate into the
// 8-byte slot at `offset` of the pass's visibilityResultBuffer; UE4 (FMetalQueryBuffer) reads it on the CPU after the
// command buffer completes and culls what it finds occluded. 0.1.38 had no setter: every slot stayed 0 (everything
// culled, missing geometry); 0.1.39..0.1.42 wrote every slot "visible", which turned UE4's occlusion culling off
// (the whole frustum drawn: ~19M vertices in the G-buffer pass of log 093817). Since 0.1.43 each enable begins a
// VK_QUERY_TYPE_OCCLUSION query in the pass's pool (vis_pool_begin_locked) and the results are copied into the
// slots after the pass. A slot that cannot get its own query -- enabled more than once in the pass (Metal sums the
// draws of all of them), the pool's reset range exhausted, no pool -- is still written "visible" (Boolean 1,
// Counting 65536 samples): it only costs culling, never a missing object. So is one a draw was left out of
// (vis_draw_left_out).
// With MACHLATOR_VIS_MARK the draws under a slot write it themselves where they can (metal_runtime_rec_vis_mark.inl).

// Ends the query active in enc->rec->cmd (inside the pass), under enc->rec's recording lock.
void vis_end_active_locked(MlrMTLRenderCommandEncoder* enc) {
    if (!enc->vis_active) return;
    MlrMTLRenderCommandEncoder* owner = vis_owner(enc);
    if (enc->rec && enc->rec->cmd != VK_NULL_HANDLE && owner->vis_pool && enc->vis_how == vis_mark::kQuery) {
        vkCmdEndQuery(enc->rec->cmd, owner->vis_pool->pool, enc->vis_active - 1);
    }
    enc->vis_active = 0;
    enc->vis_how = vis_mark::kQuery;
}

// Diagnostics (2026-12-07, Palworld: a run had no "Occlusion queries" line at all; nothing said whether the game asked
// for none or every call was dropped): every call counted by what became of it, one line per 10 s (vis_stats_line).
namespace vis_stats {
std::atomic<uint64_t> calls{0}, boolean{0}, counting{0}, disabled{0}, no_buffer{0}, outside_pass{0}, begun{0},
    no_query{0}, lacking{0}, slots_copied{0}, slots_visible{0}, read_zero{0}, read_nonzero{0}, read_unmapped{0};
std::atomic<bool> first_logged{false};
}  // namespace vis_stats

// A draw of this encoder is left out until its pipeline is built. A query that counts now would miss it: its slot is
// written "visible" (vis_answer_visible). Up to 0.5.76 such a draw waited for its pipeline: Super Mario Odyssey, which counts
// through most of its passes, stood still for 40 to 120 ms at every new effect (2026-12-22, log 205946).
void vis_draw_left_out(MlrMTLRenderCommandEncoder* enc) {
    if (!enc->vis_active || std::exchange(enc->vis_lacks_draw, true)) return;
    MlrMTLRenderCommandEncoder* owner = vis_owner(enc);
    std::lock_guard lock(g_vis_mtx);
    if (owner->vis_slots && vis_answer_visible(*owner->vis_slots, enc->vis_active - 1)) {
        vis_stats::lacking.fetch_add(1, std::memory_order_relaxed);
    }
}

void enc_set_visibility_result_mode(MlrMTLRenderCommandEncoder* enc, objc::SEL, uint64_t mode, uint64_t offset) {
    if (!enc) return;
    MlrMTLRenderCommandEncoder* owner = vis_owner(enc);
    vis_stats::calls.fetch_add(1, std::memory_order_relaxed);
    (mode == 0 ? vis_stats::disabled : mode == 1 ? vis_stats::boolean : vis_stats::counting)
        .fetch_add(1, std::memory_order_relaxed);
    if (mode != 0 && !vis_stats::first_logged.exchange(true, std::memory_order_relaxed)) {
        MLR_LOGI(kTag, "Occlusion queries: first setVisibilityResultMode:%llu offset:%llu (buffer %s, in a pass %d, "
                 "parallel sub-encoder %d)", static_cast<unsigned long long>(mode),
                 static_cast<unsigned long long>(offset), owner->vis_buf ? "set" : "none", enc->in_render_pass ? 1 : 0,
                 enc->parallel_child ? 1 : 0);
    }
    if (mode == 0 /* Disabled */) {
        if (enc->vis_active && enc->rec) {
            RecGuard rg(enc->rec);
            vis_end_active_locked(enc);
        }
        return;
    }
    if (!owner->vis_buf) {
        vis_stats::no_buffer.fetch_add(1, std::memory_order_relaxed);
        static std::atomic<uint32_t> s_warn{0};
        if (s_warn.fetch_add(1, std::memory_order_relaxed) < 4) {
            MLR_LOGW(kTag, "setVisibilityResultMode:%llu offset:%llu without a visibilityResultBuffer: ignored",
                     static_cast<unsigned long long>(mode), static_cast<unsigned long long>(offset));
        }
        return;
    }
    if (mode > 2) {
        static std::atomic<uint32_t> s_warn{0};
        if (s_warn.fetch_add(1, std::memory_order_relaxed) < 4) {
            MLR_LOGW(kTag, "setVisibilityResultMode:%llu (unknown mode) offset:%llu: treated as Counting",
                     static_cast<unsigned long long>(mode), static_cast<unsigned long long>(offset));
        }
        mode = 2;
    }
    if (enc->vis_active && enc->vis_active_off == offset && enc->vis_active_mode == mode) return;  // unchanged
    if (!enc->in_render_pass || !enc->rec || enc->rec->cmd == VK_NULL_HANDLE) {  // the pass records nothing
        const uint64_t n = vis_stats::outside_pass.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 4) {
            MLR_LOGW(kTag, "setVisibilityResultMode:%llu offset:%llu on an encoder that records nothing (in a pass %d, "
                     "recording %d): the slot is not written", static_cast<unsigned long long>(mode),
                     static_cast<unsigned long long>(offset), enc->in_render_pass ? 1 : 0,
                     enc->rec && enc->rec->cmd != VK_NULL_HANDLE ? 1 : 0);
        }
        return;
    }
    record_postponed(enc);  // what was drawn before may hide what the query looks at, and is not counted itself
    RecGuard rg(enc->rec);
    vis_end_active_locked(enc);
    uint32_t q = kVisNoQuery;
    {
        // Counted even without a reservation: the next pass with these attachments reserves this many.
        const uint32_t i = owner->vis_next.fetch_add(1, std::memory_order_relaxed);
        // A sub-encoder drawing straight into the primary (parallel_inline) begins no query: the draws of its siblings
        // on other threads land in between, and two queries of one type must never be active together. Its slot is
        // written "visible", which only costs culling.
        const bool shared_target = enc->parallel_child && enc->rec == enc->cmd_buf;
        if (owner->vis_pool && i < owner->vis_reset && !shared_target) q = owner->vis_base + i;
    }
    const bool by_draws = q != kVisNoQuery && vis_mark::on() && vis_mark::slot_address(owner->vis_pool, q) != 0;
    if (q != kVisNoQuery) {
        enc->vis_active = q + 1;
        enc->vis_active_off = offset;
        enc->vis_active_mode = static_cast<uint32_t>(mode);
        enc->vis_lacks_draw = false;
        enc->vis_how = by_draws ? vis_mark::kUndecided : vis_mark::kQuery;
        if (!by_draws) vis_mark::begin_query_locked(enc);
        vis_stats::begun.fetch_add(1, std::memory_order_relaxed);
    } else {
        vis_stats::no_query.fetch_add(1, std::memory_order_relaxed);
    }
    std::lock_guard lock(g_vis_mtx);
    if (!owner->vis_slots) owner->vis_slots = new std::vector<VisQuery>();
    owner->vis_slots->push_back({offset, static_cast<uint32_t>(mode), q, by_draws});
}

std::atomic<uint64_t> g_vis_stat_passes{0}, g_vis_stat_copied{0}, g_vis_stat_visible{0};

// After the pass of a root / plain encoder ended (its recording lock held): the query results into the slots.
void resolve_visibility_results_locked(MlrMTLRenderCommandEncoder* enc) {
    std::vector<VisQuery>* slots = nullptr;
    {
        std::lock_guard lock(g_vis_mtx);
        std::swap(slots, enc->vis_slots);
    }
    if (!slots) return;
    MlrMTLBuffer* b = enc->vis_buf;
    VisQueryPool* p = enc->vis_pool;
    const VkCommandBuffer cmd = enc->cmd_buf->cmd;
    uint32_t copied = 0, visible = 0, shared = 0, copies = 0;
    if (b && b->vk_buf.buffer != VK_NULL_HANDLE) {
        auto& s = *slots;
        std::sort(s.begin(), s.end(), [](const VisQuery& x, const VisQuery& y) {
            return x.offset != y.offset ? x.offset < y.offset : x.query < y.query;
        });
        {
            // The game may have written the buffer (cleared it) earlier in this command buffer.
            VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
            mb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            // What the pass's draws marked is copied like the queries' results.
            if (p && p->marks.buffer != VK_NULL_HANDLE) mb.dstAccessMask |= VK_ACCESS_TRANSFER_READ_BIT;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb,
                                 0, nullptr, 0, nullptr);
        }
        std::vector<VisQuery> single;
        single.reserve(s.size());
        for (size_t i = 0; i < s.size();) {
            size_t j = i + 1;
            while (j < s.size() && s[j].offset == s[i].offset) ++j;
            const uint64_t off = s[i].offset;
            if (off + 8 <= b->vk_buf.size && (off & 3) == 0) {
                // Read back at completion (diagnostics): at most 4096 slots a command buffer. Neighbours in the same
                // buffer share one reference (vis_check_on_complete).
                if (enc->cmd_buf) {
                    auto*& vc = enc->cmd_buf->vis_check;
                    if (!vc) vc = new std::vector<std::pair<MlrMTLBuffer*, uint64_t>>();
                    if (vc->size() < 4096) {
                        if (vc->empty() || vc->back().first != b) objc::retain_object(b);
                        vc->push_back({b, off});
                    }
                }
                if (!g_debug_opts.vis_all_visible && j - i == 1 && p && s[i].query != kVisNoQuery && (off & 7) == 0) {
                    single.push_back(s[i]);
                } else {
                    const uint64_t v = s[j - 1].mode == 2 /* Counting */ ? 65536ull : 1ull;
                    vkCmdUpdateBuffer(cmd, b->vk_buf.buffer, off, sizeof(v), &v);
                    ++visible;
                    shared += j - i > 1;
                }
            }
            i = j;
        }
        // Runs of consecutive queries into consecutive slots (UE4 hands out slots in order) take one copy each.
        std::sort(single.begin(), single.end(), [](const VisQuery& x, const VisQuery& y) { return x.query < y.query; });
        for (size_t i = 0; i < single.size();) {
            const size_t n = vis_run(single, i);
            if (single[i].marked) {
                const VkBufferCopy bc{VkDeviceSize{8} * single[i].query, single[i].offset, VkDeviceSize{8} * n};
                vkCmdCopyBuffer(cmd, p->marks.buffer, b->vk_buf.buffer, 1, &bc);
            } else {
                vkCmdCopyQueryPoolResults(cmd, p->pool, single[i].query, static_cast<uint32_t>(n), b->vk_buf.buffer,
                                          single[i].offset, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
            }
            copied += static_cast<uint32_t>(n);
            ++copies;
            i += n;
        }
        if (copied || visible) {
            VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, nullptr,
                                 0, nullptr);
        }
    }
    const uint32_t used = enc->vis_next.load(std::memory_order_relaxed);
    if (used) {
        std::lock_guard lock(g_vis_mtx);
        if (g_vis_pass_need.size() > 4096) g_vis_pass_need.clear();  // attachments of passes long gone
        uint32_t& need = g_vis_pass_need[enc->att_hash];
        if (used > enc->vis_reset) {
            static std::atomic<uint32_t> s_logs{0};
            const uint32_t n = s_logs.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 16 || (n & (n - 1)) == 0) {
                MLR_LOGI(kTag, "Occlusion queries: pass 0x%llx began %u queries, %u reserved: reserving more from "
                         "now on", static_cast<unsigned long long>(enc->att_hash), used, enc->vis_reset);
            }
        }
        need = std::max(used, need - need / 8);  // passes with these attachments vary: follow the peak, decay slowly
    }
    vis_stats::slots_copied.fetch_add(copied, std::memory_order_relaxed);
    vis_stats::slots_visible.fetch_add(visible, std::memory_order_relaxed);
    const uint64_t np = g_vis_stat_passes.fetch_add(1, std::memory_order_relaxed) + 1;
    const uint64_t tc = g_vis_stat_copied.fetch_add(copied, std::memory_order_relaxed) + copied;
    const uint64_t tv = g_vis_stat_visible.fetch_add(visible, std::memory_order_relaxed) + visible;
    if (np <= 6 || (np & (np - 1)) == 0) {
        MLR_LOGI(kTag, "Occlusion queries: pass #%llu: %zu enables, %u slots from GPU queries (%u copies), %u written "
                 "visible (%u shared by several enables) | total %llu queried, %llu visible",
                 static_cast<unsigned long long>(np), slots->size(), copied, copies, visible, shared,
                 static_cast<unsigned long long>(tc), static_cast<unsigned long long>(tv));
    }
    delete slots;
}

// The command buffer completed (completion thread, before its completed handlers run, i.e. before the game can have
// seen the completion): what its visibility-result slots hold now, as the game will read them. Also for a command
// buffer that died uncommitted (no reading then).
void vis_check_on_complete(MlrMTLCommandBuffer* cb, bool read) {
    auto* vc = cb ? cb->vis_check : nullptr;
    if (!vc) return;
    cb->vis_check = nullptr;
    uint64_t zero = 0, nonzero = 0, unmapped = 0;
    for (size_t i = 0; i < vc->size(); ++i) {
        const auto& [b, off] = (*vc)[i];
        if (read) {
            const auto* base = static_cast<const uint8_t*>(b->vk_buf.mapped);
            if (!base) {
                ++unmapped;
            } else {
                uint64_t v = 0;
                std::memcpy(&v, base + off, sizeof(v));
                ++(v ? nonzero : zero);
            }
        }
        if (i + 1 == vc->size() || (*vc)[i + 1].first != b) objc::release_object(b);
    }
    delete vc;
    vis_stats::read_zero.fetch_add(zero, std::memory_order_relaxed);
    vis_stats::read_nonzero.fetch_add(nonzero, std::memory_order_relaxed);
    vis_stats::read_unmapped.fetch_add(unmapped, std::memory_order_relaxed);
}

// One line per perf window (10 s): what happened to the game's occlusion queries. Printed also when there were none,
// so a log says "the game asked for no occlusion query" in words.
void vis_stats_line(double secs) {
    vis_mark::stats_line(secs);
    draw_merge::stats_line(secs);
    using namespace vis_stats;
    static uint64_t p_calls = 0, p_bool = 0, p_count = 0, p_dis = 0, p_nobuf = 0, p_out = 0, p_begun = 0, p_noq = 0,
                    p_lacking = 0, p_copied = 0, p_visible = 0, p_zero = 0, p_nonzero = 0, p_unmapped = 0, p_frames = 0;
    auto delta = [](const std::atomic<uint64_t>& a, uint64_t& prev) {
        const uint64_t v = a.load(std::memory_order_relaxed);
        const uint64_t d = v - prev;
        prev = v;
        return static_cast<unsigned long long>(d);
    };
    const uint64_t frames_now = g_present_count.load(std::memory_order_relaxed);
    const double frames = static_cast<double>(std::max<uint64_t>(1, frames_now - p_frames));
    p_frames = frames_now;
    const auto calls_d = delta(calls, p_calls);
    const auto bool_d = delta(boolean, p_bool), count_d = delta(counting, p_count), dis_d = delta(disabled, p_dis);
    const auto nobuf_d = delta(no_buffer, p_nobuf), out_d = delta(outside_pass, p_out);
    const auto begun_d = delta(begun, p_begun), noq_d = delta(no_query, p_noq), lacking_d = delta(lacking, p_lacking);
    const auto copied_d = delta(slots_copied, p_copied), visible_d = delta(slots_visible, p_visible);
    const auto zero_d = delta(read_zero, p_zero), nonzero_d = delta(read_nonzero, p_nonzero);
    const auto unmapped_d = delta(read_unmapped, p_unmapped);
    if (calls_d == 0) {
        MLR_LOGI(kTag, "Visibility results %.1fs: the game called setVisibilityResultMode:offset: 0 times (no hardware "
                 "occlusion queries)%s", secs, g_debug_opts.vis_all_visible ? " | all-visible DIAGNOSTIC marker on" : "");
        return;
    }
    MLR_LOGI(kTag, "Visibility results %.1fs: %llu calls (%.1f/frame: Boolean %llu, Counting %llu, Disabled %llu) | "
             "dropped: no visibilityResultBuffer %llu, encoder records nothing %llu | GPU queries begun %llu, enables "
             "without a query %llu | slots: from GPU queries %llu, written \"visible\" %llu (%llu because a draw was left "
             "out) | at completion, before the game's handlers: %llu say 0 (occluded), %llu > 0, %llu in a buffer without a CPU mapping%s",
             secs, calls_d, static_cast<double>(calls_d) / frames, bool_d, count_d, dis_d, nobuf_d, out_d, begun_d,
             noq_d, copied_d, visible_d, lacking_d, zero_d, nonzero_d, unmapped_d,
             g_debug_opts.vis_all_visible ? " | all-visible DIAGNOSTIC marker on: every slot written \"visible\"" : "");
}

void enc_end_encoding(MlrMTLRenderCommandEncoder* enc, objc::SEL) {
    const bg3fx::PassEnd bg3_end{enc};
    if (enc && enc->cmd_buf && enc->in_render_pass) {
        record_postponed(enc);
        icb::drop_put_off(enc);  // no batch needed them
        flush_vertex_source(enc);
        std::string pass_desc;
        // R10: only an encoder that has an entry (pass_traced) takes g_trace_mtx; all of them with legacy_record_paths.
        if (enc->pass_traced.load(std::memory_order_acquire) || legacy_record_paths()) {
            std::lock_guard lock(g_trace_mtx);
            auto it = g_pass_trace.find(enc);
            if (it != g_pass_trace.end()) {
                pass_desc = std::move(it->second);
                g_pass_trace.erase(it);
            }
        }
        if (enc->parallel_child) {
            // Close the sub-encoder's secondary command buffer in shared recording mode (its own pool); draw/vert
            // totals are folded into parallel_root when the parallel encoder ends.
            if (enc->rec && enc->rec != enc->cmd_buf) {
                RecGuard rg(enc->rec);
                if (enc->rec->cmd != VK_NULL_HANDLE && !enc->rec->committed) {
                    vis_end_active_locked(enc);  // a query must end in the secondary that began it
                    vkEndCommandBuffer(enc->rec->cmd);
                    enc->rec->committed = true;  // "recording ended"
                }
            }
        } else {
            // Run-wide draw counter (HUD, frame probe): one add per pass instead of one per draw. A parallel
            // encoder's root carries the draws of its sub-encoders (added above when each of them ended).
            g_total_draw_count.fetch_add(enc->prof_draws, std::memory_order_relaxed);
            if (rb_trace::on()) rb_trace::pass_end(enc, static_cast<uint32_t>(enc->prof_draws));
            skin_stats::add_pass(enc);
            gbuf_log::add_pass(enc);
            lrz_stats::add_pass(enc);
            ui_audit::on_pass_end(enc);  // interface audit: the pass's line (returns at once outside its frames)
            if (enc->fg_color0) {
                fsr_note_pass_end(enc->fg_color0, enc->fg_color0_load, enc->prof_draws);
            }
        }
        // A frame-probe pass records into the probe's shared readback state (exclusive mode); any other pass only
        // touches its own command buffer and ends in recording mode.
        auto end_pass = [&]() {
            vis_end_active_locked(enc);  // inside the pass that began it
            pass_join::end_or_leave_open_locked(enc);
            if (mesh_fallback::active()) mesh_fallback::pass_ended_locked(enc);
            const bool left_more = enc->shadow3d_n != 0 || enc->resolve_n != 0 || enc->cpu_fill_n != 0 || enc->vis_buf;
            shadow3d::store(enc->cmd_buf->cmd, enc->shadow3d, enc->shadow3d_n);
            enc->shadow3d_n = 0;
            for (uint32_t i = 0; i < enc->resolve_n; ++i) msaa_resolve::store(enc->cmd_buf, enc->resolves[i]);
            enc->resolve_n = 0;
            for (uint32_t i = 0; i < enc->cpu_fill_n; ++i) tex_cpu_copy_fill_locked(enc->cmd_buf, enc->cpu_fill[i]);
            enc->cpu_fill_n = 0;
            if (g_perf_diag) batch_counts::copy_locked(enc->cmd_buf);
            if (!enc->cmd_buf->cmd.left_open) sync_test::full_barrier(enc->cmd_buf->cmd, sync_test::kRpEnd);
            resolve_visibility_results_locked(enc);
            enc->cmd_buf->enc_since_rp = 0;
            enc->cmd_buf->last_rp_att_hash = enc->att_hash;
            if (pass_overlap::on()) pass_overlap::pass_ended_locked(enc, left_more);
            if (bc_wanted(enc->cmd_buf)) {
                if (g_bc_forensic) {
                    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
                    vkCmdPipelineBarrier(enc->cmd_buf->cmd, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT,
                                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
                }
                {
                    // Draw / vertex counts for the GPU profile, after the attachment signature (skipped by the key).
                    char st[64];
                    std::snprintf(st, sizeof(st), " {d=%u v=%llu}", enc->prof_draws,
                                  static_cast<unsigned long long>(enc->prof_verts));
                    const size_t rb = pass_desc.find(']');
                    pass_desc.insert(rb == std::string::npos ? pass_desc.size() : rb + 1, st);
                }
                breadcrumb(enc->cmd_buf, enc->cmd_buf->cmd,
                           "render pass: " + (pass_desc.empty() ? std::string("(no draws)") : pass_desc), 0,
                           enc->bc_draws);
            }
        };
        // Frame-probe pass, after end_pass: the probe's shared staging / readback state needs the exclusive lock.
        auto probe_after = [&]() MLR_REQUIRES(g_vk_cmd_mtx) {
            // After the pass: every attachment; for the swapchain pass also the textures it samples.
            const std::string pd = pass_desc.size() > 400 ? pass_desc.substr(0, 400) + "..." : pass_desc;
            for (uint32_t i = 0; i < enc->probe_n; ++i) {
                char d[64];
                std::snprintf(d, sizeof(d), "pass#%u att%u AFTER draws=%u ", enc->probe_pass, i, enc->prof_draws);
                frame_probe::record(enc->cmd_buf, enc->probe_tex[i], enc->probe_mip[i], enc->probe_layer[i],
                                    d + (pd.empty() ? std::string("(no draws)") : pd));
            }
            if (frame_probe::rd_on()) {
                // Render-target dump: every attachment whole (the depth one only with the word "depth").
                for (uint32_t i = 0; i < enc->probe_n; ++i) {
                    MlrMTLTexture* t = enc->probe_tex[i];
                    if (!t) continue;
                    char d[96];
                    std::snprintf(d, sizeof(d), "rp%u_att%u_%ux%u_d%u_%s", enc->probe_pass, i, t->vk_img.width,
                                  t->vk_img.height, enc->prof_draws, enc->is_swapchain_pass ? "SWAP_" : "");
                    frame_probe::rd_capture(enc->cmd_buf, t, enc->probe_mip[i], enc->probe_layer[i], enc->probe_pass,
                                            d + std::string(enc->rd_names[0] ? enc->rd_names : "no-draws"), false);
                }
                if (enc->is_swapchain_pass) {  // the swapchain image itself cannot be copied: its inputs instead
                    for (uint32_t i = 0; i < 4; ++i) {
                        MlrMTLTexture* t = enc->fs_tex_obj[i];
                        if (!t) continue;
                        char d[64];
                        std::snprintf(d, sizeof(d), "rp%u_SCREENINPUT%u_%ux%u_", enc->probe_pass, i, t->vk_img.width,
                                      t->vk_img.height);
                        frame_probe::rd_capture(enc->cmd_buf, t, t->view_base_mip, t->view_base_layer, enc->probe_pass,
                                                d + std::string(enc->rd_names), false);
                    }
                }
            }
            enc->rd_names[0] = '\0';
            frame_probe::dp_copy_data(enc, enc->cmd_buf);
            if (enc->is_swapchain_pass) {
                MLR_LOGI(kTag, "PROBE pass#%u is the swapchain pass: fs texture ids [0..3] = 0x%x 0x%x 0x%x 0x%x "
                         "(bindless slots; objects %p %p %p %p) | %s", enc->probe_pass,
                         enc->fs_args.textures[0] + 0x10000001u, enc->fs_args.textures[1] + 0x10000001u,
                         enc->fs_args.textures[2] + 0x10000001u, enc->fs_args.textures[3] + 0x10000001u,
                         static_cast<void*>(enc->fs_tex_obj[0]), static_cast<void*>(enc->fs_tex_obj[1]),
                         static_cast<void*>(enc->fs_tex_obj[2]), static_cast<void*>(enc->fs_tex_obj[3]), pd.c_str());
                for (uint32_t i = 0; i < 4; ++i) {
                    MlrMTLTexture* t = enc->fs_tex_obj[i];
                    if (!t) continue;
                    char d[64];
                    std::snprintf(d, sizeof(d), "pass#%u SCREEN INPUT fs texture %u ", enc->probe_pass, i);
                    frame_probe::record(enc->cmd_buf, t, t->view_base_mip, t->view_base_layer, d + pd);
                }
            }
            // PROBETEX: a full-screen pass (tonemapper, LUT, composite...): what its fragment stage read.
            frame_probe::sample_bound(enc->cmd_buf, enc, false, enc->probe_pass, enc->prof_draws,
                                      enc->prof_draws > 0 && enc->prof_draws <= frame_probe::kPostMaxDraws, pd);
        };
        if (!enc->parallel_child && enc->cmd_buf->cmd != VK_NULL_HANDLE) {
            // machlator_texdump: a draw of this command buffer matched; its textures are read back after the pass.
            const bool texdump = tex_dump::pending_for(enc->cmd_buf);
            if (enc->probe_pass || texdump) {
                ExclusiveRec lock(g_vk_cmd_mtx, kExRpProbe);
                end_pass();
                if (enc->probe_pass) probe_after();
                if (texdump) tex_dump::after_pass(enc->cmd_buf);
            } else if (msaa_resolve::needs_exclusive(enc)) {  // a resolve into the drawable's image
                ExclusiveRec lock(g_vk_cmd_mtx, kExBlitTexCopy);
                end_pass();
            } else {
                RecGuard rg(enc->cmd_buf);
                end_pass();
            }
        }
        // Per-draw breadcrumbs: the pass breadcrumb took the list's contents. A sub-encoder keeps its list until the
        // parallel encoder ends and appends it to the root's.
        if (!enc->parallel_child) {
            delete enc->bc_draws;
            enc->bc_draws = nullptr;
        }
        enc->in_render_pass = false;
    }
}

// MACHLATOR_SERIAL_COMPUTE=1: every compute encoder is a serial one, as up to 0.5.3, and ends with a barrier of its own, as up
// to 0.6.5 (to compare).
bool concurrent_compute() {
    static const bool s_on = [] {
        const char* v = std::getenv("MACHLATOR_SERIAL_COMPUTE");
        const bool on = !(v && v[0] == '1');
        MLR_LOGI(kTag, "Concurrent compute encoders: %s",
                 on ? "their dispatches overlap, as on a Mac" : "treated as serial ones (MACHLATOR_SERIAL_COMPUTE=1)");
        return on;
    }();
    return s_on;
}
void* make_compute_encoder(MlrMTLCommandBuffer* cb, uint64_t dispatch_type) {
    MlrMTLComputeCommandEncoder* const enc = new_compute_encoder(cb);
    enc->concurrent = dispatch_type == 1 && concurrent_compute();
    enc->barrier_due = true;  // the state is a block of zeros
    hot_add(dispatch_type == 1 ? kHotComputeEncConcurrent : kHotComputeEncSerial);
    if (cb) ++cb->enc_since_rp;  // render pass statistics
    note_other_work(cb);
    return adopt_cb_transient(cb, enc->obj);  // the object: what a program gets
}
void* cb_compute_encoder(MlrMTLCommandBuffer* cb, objc::SEL) { return make_compute_encoder(cb, 0); }
void* cb_compute_encoder_type(MlrMTLCommandBuffer* cb, objc::SEL, uint64_t type) { return make_compute_encoder(cb, type); }
void* cb_compute_encoder_desc(MlrMTLCommandBuffer* cb, objc::SEL, ComputePassDesc* d) {
    return make_compute_encoder(cb, d ? d->dispatch_type : 0);
}
void cenc_set_pso(MlrMTLComputeCommandEncoder* enc, objc::SEL, MlrMTLComputePipelineState* pso) {
    if (!enc || !enc->cmd_buf || !pso) return;
    enc->active_pso = pso;  // the pipeline variant is bound at dispatch time (depends on threadgroup size)
}
// Compute-stage bindings. The next dispatch uploads a new copy of the StageArgs table only when a slot the shaders
// read from it changed (stage_args_slot_in_table): buffers 0..7 reach them through the push constants.
inline void cenc_set_buffer_slot(MlrMTLComputeCommandEncoder* enc, uint64_t idx, uint64_t bda) {
    if (enc->cs_args.buffers[idx] == bda) return;
    enc->cs_args.buffers[idx] = bda;
    if (stage_args_slot_in_table(idx)) enc->cs_args_dirty = true;
}
inline void cenc_set_table_word(MlrMTLComputeCommandEncoder* enc, uint32_t& word, uint32_t value) {
    if (word == value) return;
    word = value;
    enc->cs_args_dirty = true;
}

// Common prologue for all dispatch forms, in two parts. cenc_prepare_dispatch_args (no lock): picks the variant for
// `tg` and uploads StageArgs (with the given dispatchThreads grid, zero = no clip); VK_NULL_HANDLE = the dispatch is
// dropped. cenc_dispatch_prologue_locked (the caller holds enc->cmd_buf's recording lock): binds the variant, pushes the
// constants and orders the dispatch against earlier work; false = dropped. Since 2026-11-30 (R5) the callers record the
// prologue and the dispatch under one RecGuard; legacy_record_paths takes one for each, as before.
bool cenc_dispatch_prologue_locked(MlrMTLComputeCommandEncoder* enc, VkPipeline pipe, const PushConstantsData& pc,
                                   bool indirect) MLR_REQUIRES_SHARED(g_vk_cmd_mtx);
VkPipeline cenc_prepare_dispatch_args(MlrMTLComputeCommandEncoder* enc, MTLSize tg, const uint32_t grid[3],
                                      PushConstantsData& pc) {
    static std::atomic<uint32_t> s_drop_warn{0};
    if (!enc || !enc->cmd_buf || enc->cmd_buf->cmd == VK_NULL_HANDLE || !enc->active_pso) {
        if (s_drop_warn.fetch_add(1, std::memory_order_relaxed) < 32) {
            MLR_LOGE(kTag, "Dispatch DROPPED at frame %llu: %s", static_cast<unsigned long long>(g_present_count.load()),
                     !enc ? "no encoder" : !enc->cmd_buf || enc->cmd_buf->cmd == VK_NULL_HANDLE ? "no command buffer"
                                                                                           : "no compute pipeline state set");
        }
        return VK_NULL_HANDLE;
    }
    if (!ensure_bindless_infra()) return VK_NULL_HANDLE;
    // Read first: the command buffer's sub-encoders on other threads share this line, and the PSO rarely changes.
    if (enc->cmd_buf->last_traced_pso.load(std::memory_order_relaxed) != enc->active_pso &&
        enc->cmd_buf->last_traced_pso.exchange(enc->active_pso, std::memory_order_relaxed) != enc->active_pso) {
        trace_cb(enc->cmd_buf, trace_fn_tag(enc->active_pso->fn));
    }
    bool left_out = false;
    // No grid (a dispatch of whole groups; the kernel's arguments say so below): with the trial on, the kernel's pipeline
    // without the question "am I outside the grid".
    const bool grid_free = grid[0] == 0 && (translator_ab() & kTranslatorAbGridConstant) != 0;
    VkPipeline pipe = compute_variant(enc->active_pso, tg, &left_out, enc->threadgroup_words, grid_free);
    if (left_out) return VK_NULL_HANDLE;
    if (pipe == VK_NULL_HANDLE) {
        if (s_drop_warn.fetch_add(1, std::memory_order_relaxed) < 32) {
            MLR_LOGE(kTag, "Dispatch DROPPED at frame %llu: no pipeline for %s tg=%llux%llux%llu",
                     static_cast<unsigned long long>(g_present_count.load()), trace_fn_tag(enc->active_pso->fn).c_str(),
                     static_cast<unsigned long long>(tg.width), static_cast<unsigned long long>(tg.height),
                     static_cast<unsigned long long>(tg.depth));
        }
        return VK_NULL_HANDLE;
    }
    if (pass_skip::skip(enc->active_pso->fn, nullptr, "dispatch", true)) return VK_NULL_HANDLE;  // machlator_skip_passes
    const uint32_t grid_size[4] = {grid[0], grid[1], grid[2], 0};
    if (std::memcmp(enc->cs_args.grid_size, grid_size, sizeof(grid_size)) != 0) {
        std::memcpy(enc->cs_args.grid_size, grid_size, sizeof(grid_size));
        enc->cs_args_dirty = true;
    }
    pc = PushConstantsData{};
    if (enc->cs_args_dirty || enc->cs_args_bda == 0) {
        enc->cs_args_bda = alloc_stage_args(enc->cmd_buf, enc->cmd_buf, &enc->cs_args);
        // A failed ring allocation hands out the null buffer: the next dispatch tries again.
        enc->cs_args_dirty = enc->cs_args_bda == g_null_bda;
    }
    pc.cs_args_bda = enc->cs_args_bda;
    if (pc.cs_args_bda == 0) return VK_NULL_HANDLE;
    std::memcpy(pc.bufs_a, enc->cs_args.buffers, sizeof(pc.bufs_a));
    hot_add(kHotDispatches);
    ui_audit::on_dispatch(enc, grid);  // interface audit (returns at once outside its frames)
    if (frame_probe::active()) {
        // Distinct shader tags of this encoder's dispatches, for its frame-probe snapshot at endEncoding.
        const std::string tag = trace_fn_tag(enc->active_pso->fn);
        char gs[48];
        std::snprintf(gs, sizeof(gs), "[%ux%u]", grid[0], grid[1]);
        if (!std::strstr(enc->probe_tags, tag.c_str())) {
            const size_t used = std::strlen(enc->probe_tags);
            std::snprintf(enc->probe_tags + used, sizeof(enc->probe_tags) - used, "%s%s%s", used ? " " : "",
                          tag.c_str(), gs);
        }
        if (enc->probe_ndisp++ == 0) enc->probe_cs = frame_probe::next_pass();
        frame_probe::note_dispatch(enc, enc->cs_args, tag);  // PROBETEX: what this encoder's kernels bind
        if (frame_probe::rd_on()) {  // machlator_rtdump: names and bound textures of this encoder's dispatches
            frame_probe::rd_add_name(enc->rd_names, sizeof(enc->rd_names), frame_probe::rd_fn_name(enc->active_pso->fn));
            frame_probe::rd_table_slots(enc->cs_args, enc->rd_slots, enc->rd_nslots, 48);
        }
        MLR_LOGI(kTag, "PROBEBIND f=%llu cs#%u dispatch %u %s grid=%ux%ux%u tg=%llux%llux%llu textures:%s",
                 static_cast<unsigned long long>(g_present_count.load(std::memory_order_relaxed)), enc->probe_cs,
                 enc->probe_ndisp, tag.c_str(), grid[0], grid[1], grid[2], static_cast<unsigned long long>(tg.width),
                 static_cast<unsigned long long>(tg.height), static_cast<unsigned long long>(tg.depth),
                 frame_probe::bound_textures(enc->cs_args).c_str());
    }
    return pipe;
}

bool cenc_dispatch_prologue_locked(MlrMTLComputeCommandEncoder* enc, VkPipeline pipe, const PushConstantsData& pc,
                                   bool indirect) MLR_REQUIRES_SHARED(g_vk_cmd_mtx) {
    // Behind another compute encoder: on as if that one had not ended (metal_runtime_compute_run.hpp).
    const bool went_on = std::exchange(enc->cmd_buf->cmd.owes, false);
    if (went_on) enc->cmd_buf->compute_finish_pending = true;
    // A blit encoder that was never ended may have left an uploaded image in TRANSFER_DST: the dispatch may sample it.
    upload_run_close_locked(enc->cmd_buf);
    VkCommandBuffer cmd = enc->cmd_buf->cmd;
    if (enc->bound_pipeline != pipe) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
        enc->bound_pipeline = pipe;
    }
    // Compute shaders never read the read-only view words (render stages only): those bytes are not pushed.
    push_shared_constants_locked(enc->cmd_buf, pc, static_cast<uint32_t>(offsetof(PushConstantsData, views_a)));
    // EXP kExpQcomUboCbuffers: the constant buffers this kernel reads as UBOs (ray tracing kernels never do).
    if (ubo_cbuffers() && !enc->active_pso->rt_linked && enc->active_pso->fn) {
        push_ubo_descriptors_locked(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, enc->active_pso->fn->ubo_mask & 0xFFu,
                                    enc->cs_ubo, pc.bufs_a, nullptr, nullptr);
    }
    if (!enc->cmd_buf->compute_desc_bound) {
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_shared_pipeline_layout, 0, 1, &g_bindless_set, 0, nullptr);
        enc->cmd_buf->compute_desc_bound = true;
    }
    // A ray tracing pipeline also reads the set of top-level structures; with none built there is nothing to trace
    // and the dispatch is dropped (reported once).
    if (enc->active_pso->rt_linked && !rt::bind_top_level_locked(cmd)) return false;
    // Metal serial compute encoders see all prior writes (transfers, render passes, earlier dispatches).
    // When the previous command of this VkCommandBuffer is a dispatch (its post-dispatch barrier is still pending,
    // see flush_compute_writes_locked), only compute -> compute ordering is needed. Indirect-argument visibility is
    // requested only by indirect dispatches: Turnip turns INDIRECT_COMMAND_READ (a CP read) after shader writes into
    // a UCHE clean to memory, which compute -> compute reads (both through UCHE) do not need.
    //
    // On Turnip the compute -> compute barrier is a wait for idle whatever its access masks say (tu_flush_for_stage:
    // source and destination are the same stage), about 150 a frame in the open world. It is required whenever this
    // dispatch reads or overwrites what the previous one wrote, and which dispatches do is not known here. Measured
    // in 0.1.128 with an experiment that dropped 94 of 148 of them per frame: GPU time moved by at most 0.5 ms of
    // 78 (docs/optimization-audit-3.md), so there is nothing to gain from tracking dispatch dependencies.
    //
    // An encoder the game made concurrent says it itself: its dispatches are independent of each other until the next
    // memoryBarrier... (Metal tracks nothing inside such an encoder). The barrier of its first dispatch holds for all of
    // them: what they were recorded after is the same. Only indirect arguments need one more when that barrier left
    // them out.
    MlrMTLCommandBuffer* const cb = enc->cmd_buf;
    sync_test::full_barrier(cmd, sync_test::kDispatch);
    const compute_run::Before before = compute_run::before({.after_dispatches = cb->compute_finish_pending,
                                                            .went_on = went_on,
                                                            .concurrent = enc->concurrent,
                                                            .barrier_due = enc->barrier_due,
                                                            .indirect = indirect,
                                                            .indirect_ready = enc->indirect_ready});
    if (before == compute_run::Before::kNothing) {
        hot_add(kHotCcBarriersSkipped);
        return true;
    }
    enc->barrier_due = false;
    enc->indirect_ready = indirect;
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    VkPipelineStageFlags src_stages = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    if (before == compute_run::Before::kAll) {
        // Vertex-shader storage writes of an earlier render pass as well (R7, docs/runtime-audit.md).
        src_stages |= VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                      VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                      g_mesh_stages.load(std::memory_order_relaxed);
        mb.srcAccessMask |= VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        // Host writes made before the submission are visible to it without this. The barrier stays for what the CPU
        // writes later: a command buffer may wait for a shared event the game signals after writing its data. On
        // Adreno it costs a clean of the shader cache; MACHLATOR_HOST_PROLOGUE=0 (Debug) leaves it out.
        static const bool host = [] {
            const char* e = std::getenv("MACHLATOR_HOST_PROLOGUE");
            return !(e && *e == '0');
        }();
        if (host) {
            src_stages |= VK_PIPELINE_STAGE_HOST_BIT;
            mb.srcAccessMask |= VK_ACCESS_HOST_WRITE_BIT;
        }
    } else if (enc->cmd_buf->xfer_pending) {
        // Deferred blit copies (xfer_begin_locked) are only ordered before the compute stage by the first dispatch's
        // barrier: a later indirect dispatch may read arguments one of them wrote.
        src_stages |= VK_PIPELINE_STAGE_TRANSFER_BIT;
        mb.srcAccessMask |= VK_ACCESS_TRANSFER_WRITE_BIT;
    }
    VkPipelineStageFlags dst_stages = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    // UNIFORM_READ: constant buffers read as UBOs (EXP kExpQcomUboCbuffers).
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_UNIFORM_READ_BIT;
    if (indirect) {
        dst_stages |= VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
        mb.dstAccessMask |= VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
    }
    vkCmdPipelineBarrier(cmd, src_stages, dst_stages, 0, 1, &mb, 0, nullptr, 0, nullptr);
    count_barrier(before == compute_run::Before::kAll ? kBarDispatchFull : kBarDispatchCc);
    return true;
}

// Makes compute writes visible to everything that may follow on the GPU (draws, copies, indirect args). The host is
// not a destination here (0.2.60): every game command buffer ends with one barrier to the host (cb_host_barrier_locked,
// at commit), which covers these writes too. Until 0.2.59 each compute encoder's barrier also made its writes
// available to the host (RE Village log 161635: 20 a frame), a cache flush to memory each time on Adreno.
void cenc_finish_dispatch(VkCommandBuffer cmd) {
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT |
                       VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_UNIFORM_READ_BIT |
                       VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0,
                         nullptr, 0, nullptr);
    count_barrier(kBarComputeFinish);
}

// The last command of every game command buffer (cb_commit_locked): all its writes (and those of the chunks it was
// split into before, which come earlier in submission order) become available to the host, which reads them once the
// submission completed (getBytes / contents after waitUntilCompleted, completion handlers, MTLSharedEvent waits).
void cb_host_barrier_locked(MlrMTLCommandBuffer* cb) MLR_REQUIRES_SHARED(g_vk_cmd_mtx) {
    if (!cb || cb->cmd == VK_NULL_HANDLE) return;
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cb->cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr,
                         0, nullptr);
    count_barrier(kBarComputeFinish);
}

// Game dispatches do not end with cenc_finish_dispatch: its broad destination (indirect arguments, the host, copies)
// costs a UCHE clean on Turnip after every dispatch, while a serial compute encoder's next dispatch only needs
// compute -> compute ordering (cenc_dispatch_prologue_locked). A dispatch marks the command buffer instead, and the full
// barrier is recorded once before the next non-compute command: the compute encoder's endEncoding owes it (CmdHandle::owes,
// metal_runtime_compute_run.hpp), and (in case an encoder was never ended) a render / blit encoder's start and the commit
// record it. Blit-encoder buffer copies are
// deferred the same way (xfer_pending, xfer_begin_locked); when both are pending one barrier covers them.
// Caller holds g_vk_cmd_mtx (or the target's RecGuard).
//
// It also closes an open run of texture uploads (upload_run_close_locked): every command that is not another upload
// into the same image comes through here first, or through the two other places that close it (the blit encoder's
// endEncoding and cenc_dispatch_prologue_locked).

// Records the copies out of textures the command buffer has noted (metal_runtime_readback_run.hpp): one barrier in front,
// after which they see all earlier work and the images are in the copies' layout; one behind, after which everything sees
// what they wrote and the images are home again. The host's part is cb_host_barrier_locked's, at the commit. Comes with
// upload_run_close_locked and xfer_begin_locked, that is before every other command. Caller holds g_vk_cmd_mtx or the
// target's RecGuard.
void readback_run_close_locked(MlrMTLCommandBuffer* cb) MLR_REQUIRES_SHARED(g_vk_cmd_mtx) {
    if (!cb || !cb->readback_open()) return;
    ReadbackRun<VkBufferImageCopy>& run = *cb->readback;
    const VkCommandBuffer cmd = cb->cmd;
    if (cmd == VK_NULL_HANDLE) {
        run.clear();
        return;
    }
    sync_test::full_barrier(cmd, sync_test::kBlit);
    static thread_local std::vector<VkImageMemoryBarrier> bars;
    const auto change = [&](bool in) {
        bars.clear();
        for (const ReadbackImage& i : run.images()) {
            const auto from = static_cast<VkImageLayout>(in ? i.from : static_cast<int32_t>(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL));
            const auto to = static_cast<VkImageLayout>(in ? static_cast<int32_t>(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) : i.home);
            if (from == to) continue;
            VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.srcAccessMask = in ? VK_ACCESS_MEMORY_WRITE_BIT : 0;  // the copies only read the images
            b.dstAccessMask = in ? VK_ACCESS_TRANSFER_READ_BIT : VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            b.oldLayout = from;
            b.newLayout = to;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = reinterpret_cast<VkImage>(i.image);
            b.subresourceRange = {i.aspect, 0, std::max(1u, i.mips), 0, std::max(1u, i.layers)};
            bars.push_back(b);
        }
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = in ? VK_ACCESS_MEMORY_WRITE_BIT : VK_ACCESS_TRANSFER_WRITE_BIT;
        mb.dstAccessMask = in ? VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT
                              : VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, in ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT,
                             in ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, nullptr,
                             static_cast<uint32_t>(bars.size()), bars.data());
        count_barrier(in ? kBarXferIn : kBarComputeFinish);
    };
    change(true);
    run.each([cmd](uint64_t image, uint64_t buffer, const VkBufferImageCopy* regions, size_t n) {
        vkCmdCopyImageToBuffer(cmd, reinterpret_cast<VkImage>(image), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               reinterpret_cast<VkBuffer>(buffer), static_cast<uint32_t>(n), regions);
    });
    change(false);
    g_stat_layout_site[kLaySiteReadback].fetch_add(2, std::memory_order_relaxed);
    run.clear();
}

// Ends the command buffer's run of buffer -> texture uploads: the image returns to its home layout. One transition
// for the whole run (0.1.102 and earlier: one after every upload; log 221611 had 40 uploads a frame, 30 of them into
// the image of the upload before). Caller holds g_vk_cmd_mtx or the target's RecGuard.
void upload_run_close_locked(MlrMTLCommandBuffer* cb) MLR_REQUIRES_SHARED(g_vk_cmd_mtx) {
    readback_run_close_locked(cb);
    if (!cb || cb->upload_image == VK_NULL_HANDLE) return;
    if (cb->cmd != VK_NULL_HANDLE) {
        cmd_transition_image(cb->cmd, cb->upload_image, cb->upload_aspect, cb->upload_mips, cb->upload_layers,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, cb->upload_home);
        g_stat_layout_site[kLaySiteUpload].fetch_add(1, std::memory_order_relaxed);
    }
    cb->upload_image = VK_NULL_HANDLE;
    cb->upload_n = 0;
}

void flush_compute_writes_locked(MlrMTLCommandBuffer* cb) MLR_REQUIRES_SHARED(g_vk_cmd_mtx) {
    if (cb && std::exchange(cb->cmd.owes, false)) cb->compute_finish_pending = true;
    upload_run_close_locked(cb);
    if (!cb || (!cb->compute_finish_pending && !cb->xfer_pending)) return;
    const bool compute = cb->compute_finish_pending, xfer = cb->xfer_pending;
    cb->compute_finish_pending = false;
    cb->xfer_pending = false;
    if (XferRanges* x = cb->xfer.peek()) x->clear();
    if (cb->cmd == VK_NULL_HANDLE) return;
    if (!xfer) {
        cenc_finish_dispatch(cb->cmd);
        return;
    }
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | (compute ? VK_ACCESS_SHADER_WRITE_BIT : 0);
    mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;  // the host: cb_host_barrier_locked
    vkCmdPipelineBarrier(cb->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT | (compute ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT : 0),
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    count_barrier(kBarComputeFinish);
}

// Before a blit-encoder buffer copy / fill that reads GPU addresses [rd_b, rd_e) and writes [wr_b, wr_e) (empty
// range: begin == end). Metal orders the commands of a blit encoder; Vulkan transfers may overlap unless a barrier
// separates them, which is only needed when this copy reads what an earlier one of the run wrote, or writes what an
// earlier one read or wrote. The first copy of a run waits for all earlier work (everything -> transfer); the
// barrier that makes the run's writes visible to later non-transfer work is recorded by flush_compute_writes_locked.
// Callers that record other transfer work (image copies, mipmaps) flush first. Caller holds g_vk_cmd_mtx.
void xfer_begin_locked(MlrMTLCommandBuffer* cb, uint64_t rd_b, uint64_t rd_e, uint64_t wr_b, uint64_t wr_e)
    MLR_REQUIRES_SHARED(g_vk_cmd_mtx) {
    const XferRanges::Range rd{rd_b, rd_e}, wr{wr_b, wr_e};
    readback_run_close_locked(cb);
    sync_test::full_barrier(cb->cmd, sync_test::kBlit);
    if (!cb->xfer_pending) {
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cb->cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0,
                             nullptr, 0, nullptr);
        count_barrier(kBarXferIn);
        cb->xfer_pending = true;
        if (XferRanges* x = cb->xfer.peek()) x->clear();
    } else if (const XferRanges* x = cb->xfer.peek(); !x || x->takes(rd, wr)) {  // no table yet: an empty one
        hot_add(kHotXferBarriersSkipped);
    } else {
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cb->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0,
                             nullptr, 0, nullptr);
        count_barrier(kBarXferBetween);
        if (XferRanges* x = cb->xfer.peek()) x->clear();
    }
    cb->xfer.get().add(rd, wr);
}

// GPU address range of `size` bytes at `off` in a buffer; unknown address -> the whole address space (conflicts with
// everything).
void xfer_range(const vk::VkAllocatedBuffer& b, uint64_t off, uint64_t size, uint64_t& begin, uint64_t& end) {
    if (b.device_address == 0 || b.alias_addr == vk::kAliasUnknown) {
        begin = 0;
        end = ~0ULL;
        return;
    }
    if (b.alias_addr != 0) {  // of a sparse heap or over the program's memory: others reach the same bytes at other addresses
        begin = b.alias_addr + off;
        end = begin + size;
        return;
    }
    begin = b.device_address + off;
    end = begin + size;
}

std::atomic<uint64_t> g_dispatch_log_count{0};

// Frame probe: descriptor-table textures of the first draws of every probed pass (fullscreen passes have one
// draw: these lines show what an upscale / post / swapchain pass reads).
// Also the render-target dump's names of the pass's fragment functions, and pass skipping (machlator_skip_passes):
// true = drop this draw.
bool probe_log_draw(MlrMTLRenderCommandEncoder* enc, const char* what) {
    if (enc && enc->active_pso &&
        pass_skip::skip(enc->active_pso->fragment_fn, enc->active_pso->vertex_fn, what, false)) {
        return true;
    }
    tex_dump::on_draw(enc, what);  // machlator_texdump (returns at once unless armed)
    diag_watch::on_draw(enc);      // a game profile's scheduled watch (returns at once outside its windows)
    ui_audit::on_draw(enc);        // interface audit (returns at once outside its frames)
    if (enc && enc->active_pso && enc->probe_pass && frame_probe::rd_on()) {
        frame_probe::rd_add_name(enc->rd_names, sizeof(enc->rd_names),
                                 frame_probe::rd_fn_name(enc->active_pso->fragment_fn
                                                             ? enc->active_pso->fragment_fn
                                                             : enc->active_pso->vertex_fn));
    }
    if (enc && enc->active_pso && enc->probe_pass && !enc->parallel_child && frame_probe::active()) {
        // PROBETEX: what the pass's fragment stage reads, noted at its first draw (sampled if the pass is full-screen).
        frame_probe::note_pass(enc, enc->fs_args, trace_fn_tag(enc->active_pso->vertex_fn) + "+" +
                                                      trace_fn_tag(enc->active_pso->fragment_fn));
    }
    if (enc && enc->active_pso && enc->probe_pass && enc->probe_draws < 2 && frame_probe::active() &&
        (enc->is_swapchain_pass || (enc->probe_tex[0] && enc->probe_tex[0]->vk_img.width >= 480))) {
        ++enc->probe_draws;
        char where[48] = "";
        if (enc->parallel_child) std::snprintf(where, sizeof(where), " (parallel sub-encoder %u)", enc->parallel_idx);
        MLR_LOGI(kTag, "PROBEBIND f=%llu pass#%u %s %u %s+%s%s%s fs textures:%s | vs textures:%s",
                 static_cast<unsigned long long>(g_present_count.load(std::memory_order_relaxed)), enc->probe_pass, what,
                 enc->probe_draws, trace_fn_tag(enc->active_pso->vertex_fn).c_str(),
                 trace_fn_tag(enc->active_pso->fragment_fn).c_str(), enc->is_swapchain_pass ? " (swapchain pass)" : "",
                 where,
                 frame_probe::bound_textures(enc->fs_args).c_str(), frame_probe::bound_textures(enc->vs_args).c_str());
    }
    return false;
}

// Movie diagnostics: uploads of Bink-plane-sized regions (1920x1080/1088 luma, 960x540/544 chroma) with a digest of
// their first rows, to tell "never uploaded" from "uploaded but black/constant" from "uploaded but not drawn".
// `src_len`: bytes readable at `src` (UINT64_MAX = the caller's own buffer of h rows). 0.1.59: a blit source mapping
// shorter than its rows (Stray first start, log 151334, 0.1.58) made the digest read past the mapping: SIGSEGV on
// RHIThread at log_video_sized_upload+... The digest now reads only bytes inside src_len.
void log_video_sized_upload(const char* how, const MlrMTLTexture* t, uint64_t w, uint64_t h, const uint8_t* src,
                            uint64_t bpr, uint64_t src_len = UINT64_MAX) {
    const bool luma = w == 1920 && (h == 1080 || h == 1088);
    const bool chroma = w == 960 && (h == 540 || h == 544);
    if (!luma && !chroma) return;
    // 0.2.13: block-compressed textures are no movie planes, and their bytesPerRow is per row of 4x4 blocks: the
    // middle "rows" (h/2)*bpr lay past the game's buffer of h/4 block rows. Disco Elysium, log 203349 (0.2.12): a
    // 960x540 BC upload by replaceRegion, SIGSEGV on 'Job.Worker 5' at log_video_sized_upload while loading.
    if (t && t->vk_img.format != VK_FORMAT_UNDEFINED) {
        uint32_t blk_bytes = 0, blk_dim = 1;
        vk_format_block_info(t->vk_img.format, blk_bytes, blk_dim);
        if (blk_dim > 1) return;
    }
    static std::atomic<uint32_t> s_n{0};
    const uint32_t n = s_n.fetch_add(1, std::memory_order_relaxed);
    if (n >= 24 && n % 300 != 0) return;
    uint32_t dig = 2166136261u;
    uint32_t nonzero = 0;
    if (src && bpr) {
        for (uint64_t r = 0; r < 4; ++r) {
            const uint64_t row = (h / 2 + r) * bpr;  // middle rows: the top of a movie frame is often black
            const uint64_t span = std::min<uint64_t>(bpr, w);
            if (row >= src_len || src_len - row < span) break;
            for (uint64_t x = 0; x < span; x += 3) {
                dig = (dig ^ src[row + x]) * 16777619u;
                nonzero += src[row + x] != 0;
            }
        }
    }
    MLR_LOGI(kTag, "VIDEO upload #%u frame=%llu %s -> tex id=0x%llx %s %llux%llu bpr=%llu mid-row digest=%08x nonzero=%u",
             n, static_cast<unsigned long long>(g_present_count.load()), how, static_cast<unsigned long long>(t->gpu_id),
             mtl_pixel_format_name(t->mtl_pixel_format), static_cast<unsigned long long>(w),
             static_cast<unsigned long long>(h), static_cast<unsigned long long>(bpr), dig, nonzero);
}

// Ends the current primary VkCommandBuffer on `cb` (must be outside a render pass, caller holds
// g_vk_cmd_mtx) and starts a fresh one. False: no new one could be had, nothing changed.
// `alone`: what follows goes into another vkQueueSubmit. Else (a wait for an MTLEvent, mtl_events) only where the wait asks
// for it, and work of other command buffers may come in between. `unit`: what the GPU profile calls that.
// Runs under RecGuard(cb) (shared mode): the fresh buffer comes from cb's own pool.
bool start_next_chunk_locked(MlrMTLCommandBuffer* cb, bool alone, const char* unit) MLR_REQUIRES_SHARED(g_vk_cmd_mtx) {
    if (!cb || cb->cmd == VK_NULL_HANDLE || !g_vk || g_vk->device() == VK_NULL_HANDLE || cb->pool == VK_NULL_HANDLE) {
        return false;
    }
    VkCommandBuffer fresh = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = cb->pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    if (vkAllocateCommandBuffers(g_vk->device(), &cbai, &fresh) != VK_SUCCESS || fresh == VK_NULL_HANDLE) {
        return false;
    }
    hot_add(kHotCmdBufAllocs);
    upload_run_close_locked(cb);  // an uploaded image returns to its home layout inside the chunk that moved it
    vkEndCommandBuffer(cb->cmd);
    {
        std::lock_guard hlock(g_cmd_book_mtx);
        CmdOwnedHandles& h = g_cmd_handles[cb];
        h.prior_cmds.push_back(cb->cmd);
        h.prior_alone.push_back(alone ? 1 : 0);
    }
    ++cb->chunk_n;
    cb->cmd = fresh;
    cb->raster_owner = nullptr;
    cb->graphics_desc_bound = false;
    cb->compute_desc_bound = false;
    cb->pc_known = 0;
    cb->cur_prim_topology = -1;
    cb->cur_prim_restart = -1;
    cb->compute_finish_pending = false;  // the full barrier below orders the ended chunk before everything
    cb->xfer_pending = false;
    if (XferRanges* x = cb->xfer.peek()) x->clear();

    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cb->cmd, &bi);
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(cb->cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb,
                         0, nullptr, 0, nullptr);
    count_barrier(kBarCbStart);
    if (!alone) breadcrumb(cb, cb->cmd, unit);  // the time up to here belongs to whatever ran in between
    return true;
}
// So that cb_commit can submit heavy compute dispatches as separate queue submissions without tripping Adreno's per-IB 2s
// hangcheck (TDR).
void split_cmd_buf_after_heavy_compute_locked(MlrMTLCommandBuffer* cb) MLR_REQUIRES_SHARED(g_vk_cmd_mtx) {
    start_next_chunk_locked(cb, /*alone=*/true);
}

// A compute shader whose dispatches a game's profile checks first (set_dispatch_guard); false = this dispatch is skipped.
bool dispatch_guard_allows(const MlrMTLComputeCommandEncoder* enc) {
    if (!g_dispatch_guard_fn || !enc || !enc->active_pso || !enc->active_pso->fn) return true;
    if (std::memcmp(enc->active_pso->fn->meta.hash.data(), g_dispatch_guard_hash, sizeof(g_dispatch_guard_hash)) != 0) {
        return true;
    }
    return g_dispatch_guard_fn(enc->cs_args.buffers[2],
                               [](uint64_t addr, uint64_t* out) { return read_gpu_qword(addr, *out); });
}

// Group counts of a direct dispatch. Two cases above the device's maxComputeWorkGroupCount (65535 on Adreno):
//  * Plausible work: the game's own large copies go above it in X (CopyBufferCompute 71455 x 1 x 1 with 32-thread
//    groups, a 2.3 MB copy, log 231713). Strictly that is outside the Vulkan limit (VUID-vkCmdDispatch-groupCountX-
//    00386), but both Adreno drivers take 32-bit group counts (Turnip's CP_EXEC_CS) and ran such copies in every build
//    before 0.1.238; dropping one loses the copy. They go to the driver as before and are logged (first 10).
//  * Impossible work: more than 2^22 groups in one dimension or 2^26 in all (a 8K x 8K image in 8x8 groups is 2^20).
//    Those come from a pass whose sizes were never set: FSR 3 frame generation without its upscaler dispatched
//    67108864 x 67108864 groups in 0.1.151 and hung the GPU. They are dropped and logged with the function, so the run
//    continues and the log names the pass (docs/workarounds.md, item 43).
bool dispatch_groups_plausible(MlrMTLComputeCommandEncoder* enc, uint64_t gx, uint64_t gy, uint64_t gz,
                               const MTLSize& tg) {
    const ComputeLimits& lim = compute_limits();
    if (gx <= lim.max_groups[0] && gy <= lim.max_groups[1] && gz <= lim.max_groups[2]) return true;
    constexpr uint64_t kMaxDim = 1ULL << 22, kMaxTotal = 1ULL << 26;
    const bool impossible = gx > kMaxDim || gy > kMaxDim || gz > kMaxDim || gx * gy > kMaxTotal ||
                            gx * gy * gz > kMaxTotal;
    static std::atomic<uint32_t> s_dropped{0}, s_over_limit{0};
    const uint32_t n = (impossible ? s_dropped : s_over_limit).fetch_add(1, std::memory_order_relaxed) + 1;
    if (impossible ? (n <= 20 || n % 1000 == 0) : n <= 10) {
        char thread_name[32] = "?";
        pthread_getname_np(pthread_self(), thread_name, sizeof(thread_name));
        const MlrMTLFunction* fn = enc->active_pso ? enc->active_pso->fn : nullptr;
        ::machlator::log_msg(impossible ? ::machlator::LogLevel::Error : ::machlator::LogLevel::Info, kTag,
                          "%s (#%u in the run): groups %llux%llux%llu, maxComputeWorkGroupCount %ux%ux%u | tg "
                          "%llux%llux%llu, fn %s (%s), frame %llu, thread %s",
                          impossible ? "Dispatch dropped, impossible group counts"
                                     : "Dispatch above maxComputeWorkGroupCount passed to the driver",
                          n, static_cast<unsigned long long>(gx), static_cast<unsigned long long>(gy),
                          static_cast<unsigned long long>(gz), lim.max_groups[0], lim.max_groups[1], lim.max_groups[2],
                          static_cast<unsigned long long>(tg.width), static_cast<unsigned long long>(tg.height),
                          static_cast<unsigned long long>(tg.depth), fn ? fn->meta.name.c_str() : "?",
                          fn ? trace_fn_tag(fn).c_str() : "?",
                          static_cast<unsigned long long>(g_present_count.load(std::memory_order_relaxed)), thread_name);
    }
    return !impossible;
}

// Forensic breadcrumbs: the buffers and texture buffers a dispatch was given (dump_breadcrumbs checks them against the
// live / freed buffer registry). Texture slots that are no texture buffer (no table entry) are left out.
std::vector<BcRes> cenc_bc_resources(const MlrMTLComputeCommandEncoder* enc) {
    std::vector<BcRes> out;
    if (!g_bc_forensic) return out;
    for (uint32_t i = 0; i < 32; ++i) {
        if (!enc->cs_buf_base[i]) continue;
        BcRes r;
        r.kind = 'b';
        r.idx = static_cast<uint8_t>(i);
        r.base = enc->cs_buf_base[i];
        r.addr = enc->cs_args.buffers[i] ? enc->cs_args.buffers[i] : r.base;
        out.push_back(r);
    }
    if (g_tbuf_table.mapped) {
        for (uint32_t i = 0; i < 64; ++i) {
            const uint32_t slot = enc->cs_args.textures[i] - kTexBufHandleBit;  // the args hold slots, not ids
            if (slot >= g_tbuf_slots) continue;
            TexBufEntry e{};
            std::memcpy(&e, static_cast<const uint8_t*>(g_tbuf_table.mapped) + sizeof(TexBufEntry) * slot, sizeof(e));
            if (!e.addr) continue;
            BcRes r;
            r.kind = 't';
            r.idx = static_cast<uint8_t>(i);
            r.tex_id = static_cast<uint32_t>(kTexIdBase) + kTexBufHandleBit + slot;
            r.elems = e.elems;
            r.bpp = e.meta & 0xFF;
            r.base = r.addr = e.addr;
            out.push_back(r);
        }
    }
    return out;
}

// dispatchThreadgroups:threadsPerThreadgroup:
// Readback trace (rb_trace): one line per dispatch of the traced frames, also those dropped.
void rbt_dispatch(const MlrMTLComputeCommandEncoder* enc, uint64_t gx, uint64_t gy, uint64_t gz, MTLSize tg,
                  const char* what) {
    char b[240];
    std::snprintf(b, sizeof(b), "C cb=%p enc=%p %s %s groups=%llux%llux%llu tg=%llux%llux%llu",
                  enc ? static_cast<const void*>(enc->cmd_buf) : nullptr, static_cast<const void*>(enc),
                  (enc && enc->active_pso) ? trace_fn_tag(enc->active_pso->fn).c_str() : "(no pipeline state)", what,
                  static_cast<unsigned long long>(gx), static_cast<unsigned long long>(gy),
                  static_cast<unsigned long long>(gz), static_cast<unsigned long long>(tg.width),
                  static_cast<unsigned long long>(tg.height), static_cast<unsigned long long>(tg.depth));
    rb_trace::add(b);
    // The kernels of the first traced frame go to the shader dump folder (.spv + .air.bc, once each): Death Stranding's
    // pyramid kernels (cs:95f58d39b2f7 level 0, cs:7b1641cd6610 levels 1-6, 0.4.31 log 221815) run and leave zeros.
    if (enc && enc->active_pso && enc->active_pso->fn && rb_trace::first_window()) {
        dump_function_later(enc->active_pso->fn, "readback trace: dispatched in the traced frame");
        // The kernel's argument table now (encode time), again at commit and at completion (rb_trace::resolve_args).
        const uint64_t ab = enc->cs_args.buffers[16];
        rb_trace::add("  args at encode: " + rb_trace::describe_args(ab));
        rb_trace::note_args(enc->cmd_buf, trace_fn_tag(enc->active_pso->fn), ab);
    }
}

// off960x (probe_skip): a dispatch whose grid covers exactly 960x540 while the 960x540 view is being skipped.
bool probe_skip_dispatch(MlrMTLComputeCommandEncoder* enc, uint64_t cover_w, uint64_t cover_h, const MTLSize& tg) {
    if (!probe_skip::on() || !enc || !enc->active_pso) return false;
    const uint64_t tw = std::max<uint64_t>(1, tg.width), th = std::max<uint64_t>(1, tg.height);
    if (cover_w < 960 || cover_w >= 960 + tw || cover_h < 540 || cover_h >= 540 + th) return false;
    if (!probe_skip::v960_recent()) return false;
    const uint64_t n = probe_skip::g_x_disp.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 48 || (n & 0xFFFu) == 0) {
        MLR_LOGI(kTag, "probe_skip(off960x): dispatch #%llu skipped: %s cover %llux%llu tg=%llux%llu",
                 static_cast<unsigned long long>(n), trace_fn_tag(enc->active_pso->fn).c_str(),
                 static_cast<unsigned long long>(cover_w), static_cast<unsigned long long>(cover_h),
                 static_cast<unsigned long long>(tw), static_cast<unsigned long long>(th));
    }
    return true;
}

// ao_tile (set_ao_tile): cs:600416aa9a98 runs 16x16 groups with 10 gathers in a loop
// and no threadgroup memory / barriers / group ids; 8x8 groups (twice the groups per axis) cover the same invocations
// with a square per-wave footprint for better texture-cache reuse.
namespace ao_tile {
std::atomic<bool> g_on{false};
bool on() { return g_on.load(std::memory_order_relaxed); }
void set_on(bool v) { g_on.store(v, std::memory_order_relaxed); }
}  // namespace ao_tile

bool ao_tile_retile(MlrMTLComputeCommandEncoder* enc, MTLSize& groups, MTLSize& tg) {
    if (!ao_tile::on() || tg.width != 16 || tg.height != 16 || tg.depth != 1 || !enc || !enc->active_pso) return false;
    static thread_local const MlrMTLFunction* last_fn = nullptr;
    static thread_local bool last_hit = false;
    const MlrMTLFunction* fn = enc->active_pso->fn;
    if (fn != last_fn) {
        last_fn = fn;
        last_hit = trace_fn_tag(fn) == "cs:600416aa9a98";
    }
    if (!last_hit) return false;
    groups.width *= 2;
    groups.height *= 2;
    tg.width = 8;
    tg.height = 8;
    static std::atomic<uint32_t> n{0};
    if (n.fetch_add(1, std::memory_order_relaxed) < 4) {
        MLR_LOGI(kTag, "ao_tile: cs:600416aa9a98 retiled to %llux%llu groups of 8x8",
                 static_cast<unsigned long long>(groups.width), static_cast<unsigned long long>(groups.height));
    }
    return true;
}

void cenc_dispatch(MlrMTLComputeCommandEncoder* enc, objc::SEL, MTLSize groups, MTLSize tg) {
    if (groups.width == 0 || groups.height == 0 || groups.depth == 0) return;  // nothing to run (up to 0.3.7: one group)
    const bool rbt = rb_trace::on();
    if (!dispatch_groups_plausible(enc, groups.width, groups.height, groups.depth, tg)) {
        if (rbt) rbt_dispatch(enc, groups.width, groups.height, groups.depth, tg, "DROPPED (implausible groups)");
        return;
    }
    uint32_t gx = static_cast<uint32_t>(std::max<uint64_t>(1, groups.width));
    uint32_t gy = static_cast<uint32_t>(std::max<uint64_t>(1, groups.height));
    uint32_t gz = static_cast<uint32_t>(std::max<uint64_t>(1, groups.depth));
    const uint64_t heavy_groups = static_cast<uint64_t>(gx) * gy * gz;  // before ao_tile: keep the heavy heuristic
    if (!dispatch_guard_allows(enc)) {
        if (rbt) rbt_dispatch(enc, gx, gy, gz, tg, "DROPPED (dispatch guard)");
        return;
    }
    if (bg3fx::skip_dispatch(enc)) return;
    if (probe_skip_dispatch(enc, groups.width * tg.width, groups.height * tg.height, tg)) return;
    if (ao_tile_retile(enc, groups, tg)) {
        gx = static_cast<uint32_t>(std::max<uint64_t>(1, groups.width));
        gy = static_cast<uint32_t>(std::max<uint64_t>(1, groups.height));
    }
    static const uint32_t no_grid[3] = {0, 0, 0};
    // A kernel with [[stage_in]] (a hull kernel) is given its vertices for the threads of the stage-in region only;
    // whole threadgroups are dispatched over it (Unity: ceil(patches / G) groups of G * N threads for patches * N
    // vertices). The threads past the region would fetch through index-buffer entries that are not this draw's, so
    // they are clipped like the threads outside a dispatchThreads grid. Unity's kernel does nothing in them anyway
    // (its patchValid test); the region's origin is not applied (Unity's is (0, base instance, 0), with per-vertex
    // step functions only), a non-zero x origin is logged by setStageInRegion:.
    const bool region = enc && enc->active_pso && enc->active_pso->has_stage_in && enc->stage_in_grid[0] != 0;
    PushConstantsData pc{};
    const VkPipeline pipe = cenc_prepare_dispatch_args(enc, tg, region ? enc->stage_in_grid : no_grid, pc);
    if (pipe == VK_NULL_HANDLE) {
        if (rbt) rbt_dispatch(enc, gx, gy, gz, tg, "DROPPED (no pipeline)");
        return;
    }
    const bool legacy = legacy_record_paths();
    if (legacy) {  // legacy_record_paths: the prologue under a recording lock of its own, as up to 0.1.224
        RecGuard rg(enc->cmd_buf);
        if (!cenc_dispatch_prologue_locked(enc, pipe, pc, false)) return;
    }
    RecGuard rg(enc->cmd_buf);
    if (!legacy && !cenc_dispatch_prologue_locked(enc, pipe, pc, false)) {
        if (rbt) rbt_dispatch(enc, gx, gy, gz, tg, "DROPPED (prologue)");
        return;
    }
    cs_tg_stats::count_direct(gx, gy, gz, tg);
    vkCmdDispatch(enc->cmd_buf->cmd, gx, gy, gz);
    group_parts::others_locked(enc, pipe, [=](VkCommandBuffer cmd) { vkCmdDispatch(cmd, gx, gy, gz); });
    if (enc->active_pso) {
        if (g_perf_diag) cull_watch::note_dispatch(gbuf_log::fn_hash8(enc->active_pso->fn), enc->cmd_buf, enc->cs_args.buffers[16], gx, gy, gz);
    }
    if (rbt) rbt_dispatch(enc, gx, gy, gz, tg, "ran");
    if (rb_trace::g_any_level_kernel.load(std::memory_order_relaxed) && enc->active_pso) {
        rb_trace::post_after_dispatch(enc->cmd_buf->cmd, enc->cmd_buf, trace_fn_tag(enc->active_pso->fn));
    }
    enc->cmd_buf->compute_finish_pending = true;
    diag_watch::after_dispatch(enc, gx, gy, gz);  // a game profile's scheduled watch (returns at once outside its windows)
    if (g_bc_forensic) flush_compute_writes_locked(enc->cmd_buf);  // forensic breadcrumbs read results right away
    if (bc_wanted(enc->cmd_buf)) {
        std::string d = "dispatch " + trace_fn_tag(enc->active_pso->fn) + " groups=" + std::to_string(gx) + "x" +
                        std::to_string(gy) + "x" + std::to_string(gz) + " tg=" + std::to_string(tg.width) + "x" +
                        std::to_string(tg.height) + "x" + std::to_string(tg.depth);
        // Single-group dispatches (a scan / count / spine pass that loops over data other dispatches wrote): the
        // buffers they were given, to match against the fault addresses (Frostpunk 2 0.1.95, cs:43fa85d13d67 1x1x1
        // ran 11 s, then read-invalid faults past a 2 MiB buffer). A handful per frame.
        if (static_cast<uint64_t>(gx) * gy * gz == 1) {
            char b[40];
            for (uint32_t i = 0; i < 32; ++i) {
                if (!enc->cs_buf_base[i]) continue;
                std::snprintf(b, sizeof(b), " b%u=0x%llx", i, static_cast<unsigned long long>(enc->cs_buf_base[i]));
                d += b;
            }
        }
        std::vector<BcRes> res = cenc_bc_resources(enc);
        breadcrumb(enc->cmd_buf, enc->cmd_buf->cmd, d, 0, nullptr, &res);
    }
    if (heavy_groups >= kHeavyDispatchGroups) {
        ++enc->cmd_buf->heavy_dispatches;  // read by split_heavy_compute_update when the command buffer completes
        if (g_split_heavy_compute.load(std::memory_order_relaxed)) {
            split_cmd_buf_after_heavy_compute_locked(enc->cmd_buf);
            enc->bound_pipeline = VK_NULL_HANDLE;
        }
    }
    // Only the first ten dispatches are logged; after that the counter is only read (as for draws).
    if (g_dispatch_log_count.load(std::memory_order_relaxed) < 10 &&
        g_dispatch_log_count.fetch_add(1, std::memory_order_relaxed) < 10) {
        MLR_LOGI(kTag, "Dispatch groups=%ux%ux%u tg=%llux%llux%llu fn=%s", gx, gy, gz,
                 static_cast<unsigned long long>(tg.width), static_cast<unsigned long long>(tg.height),
                 static_cast<unsigned long long>(tg.depth),
                 enc->active_pso->fn ? enc->active_pso->fn->meta.name.c_str() : "?");
    }
}

// dispatchThreads:threadsPerThreadgroup: (non-uniform grid; the shader clips threads >= grid).
void cenc_dispatch_threads(MlrMTLComputeCommandEncoder* enc, objc::SEL, MTLSize threads, MTLSize tg) {
    if (threads.width == 0 || threads.height == 0 || threads.depth == 0) return;
    if (bg3fx::skip_dispatch(enc)) return;
    if (probe_skip_dispatch(enc, threads.width, threads.height, tg)) return;
    {
        const auto groups_of = [](uint64_t n, uint64_t t) { return (n + std::max<uint64_t>(1, t) - 1) / std::max<uint64_t>(1, t); };
        if (!dispatch_groups_plausible(enc, groups_of(threads.width, tg.width), groups_of(threads.height, tg.height),
                                           groups_of(threads.depth, tg.depth), tg)) {
            return;
        }
    }
    const uint32_t grid[3] = {static_cast<uint32_t>(threads.width), static_cast<uint32_t>(threads.height),
                              static_cast<uint32_t>(threads.depth)};
    PushConstantsData pc{};
    const bool rbt = rb_trace::on();
    const VkPipeline pipe = cenc_prepare_dispatch_args(enc, tg, grid, pc);
    if (pipe == VK_NULL_HANDLE) {
        if (rbt) rbt_dispatch(enc, threads.width, threads.height, threads.depth, tg, "threads DROPPED (no pipeline)");
        return;
    }
    const bool legacy = legacy_record_paths();
    if (legacy) {  // see cenc_dispatch
        RecGuard rg(enc->cmd_buf);
        if (!cenc_dispatch_prologue_locked(enc, pipe, pc, false)) return;
    }
    auto groups_for = [](uint64_t n, uint64_t t) {
        t = std::max<uint64_t>(1, t);
        return static_cast<uint32_t>(std::max<uint64_t>(1, (n + t - 1) / t));
    };
    uint32_t gx = groups_for(threads.width, tg.width);
    uint32_t gy = groups_for(threads.height, tg.height);
    uint32_t gz = groups_for(threads.depth, tg.depth);
    RecGuard rg(enc->cmd_buf);
    if (!legacy && !cenc_dispatch_prologue_locked(enc, pipe, pc, false)) return;
    cs_tg_stats::count_direct(gx, gy, gz, tg);
    vkCmdDispatch(enc->cmd_buf->cmd, gx, gy, gz);
    group_parts::others_locked(enc, pipe, [=](VkCommandBuffer cmd) { vkCmdDispatch(cmd, gx, gy, gz); });
    if (enc->active_pso) {
        if (g_perf_diag) cull_watch::note_dispatch(gbuf_log::fn_hash8(enc->active_pso->fn), enc->cmd_buf, enc->cs_args.buffers[16], gx, gy, gz);
    }
    if (rbt) rbt_dispatch(enc, threads.width, threads.height, threads.depth, tg, "threads ran (groups = threads)");
    if (rb_trace::g_any_level_kernel.load(std::memory_order_relaxed) && enc->active_pso) {
        rb_trace::post_after_dispatch(enc->cmd_buf->cmd, enc->cmd_buf, trace_fn_tag(enc->active_pso->fn));
    }
    enc->cmd_buf->compute_finish_pending = true;
    diag_watch::after_dispatch(enc, gx, gy, gz);
    if (g_bc_forensic) flush_compute_writes_locked(enc->cmd_buf);
    if (bc_wanted(enc->cmd_buf)) {
        std::vector<BcRes> res = cenc_bc_resources(enc);
        breadcrumb(enc->cmd_buf, enc->cmd_buf->cmd, "dispatchThreads " + trace_fn_tag(enc->active_pso->fn) + " grid=" + std::to_string(grid[0]) +
                                          "x" + std::to_string(grid[1]) + "x" + std::to_string(grid[2]) + " groups=" +
                                          std::to_string(gx) + "x" + std::to_string(gy) + "x" + std::to_string(gz) +
                                          " tg=" + std::to_string(tg.width) + "x" + std::to_string(tg.height) + "x" +
                                          std::to_string(tg.depth), 0, nullptr, &res);
    }
    if (static_cast<uint64_t>(gx) * gy * gz >= kHeavyDispatchGroups) {
        ++enc->cmd_buf->heavy_dispatches;  // read by split_heavy_compute_update when the command buffer completes
        if (g_split_heavy_compute.load(std::memory_order_relaxed)) {
            split_cmd_buf_after_heavy_compute_locked(enc->cmd_buf);
            enc->bound_pipeline = VK_NULL_HANDLE;
        }
    }
    if (g_dispatch_log_count.load(std::memory_order_relaxed) < 10 &&
        g_dispatch_log_count.fetch_add(1, std::memory_order_relaxed) < 10) {
        MLR_LOGI(kTag, "DispatchThreads%ux%ux%u -> groups=%ux%ux%u tg=%llux%llux%llu fn=%s", grid[0], grid[1], grid[2],
                 gx, gy, gz, static_cast<unsigned long long>(tg.width), static_cast<unsigned long long>(tg.height),
                 static_cast<unsigned long long>(tg.depth),
                 enc->active_pso->fn ? enc->active_pso->fn->meta.name.c_str() : "?");
    }
}
void cenc_end_encoding(MlrMTLComputeCommandEncoder* enc, objc::SEL) {
    if (!enc || !enc->cmd_buf) return;
    const bg3fx::ComputeEnd bg3_end{enc};
    ui_audit::on_compute_end(enc);  // interface audit (returns at once outside its frames)
    if (enc->probe_ndisp == 0) {  // only this command buffer: recording mode
        MlrMTLCommandBuffer* const cb = enc->cmd_buf;
        RecGuard rg(cb);
        if (cb->cmd.owes) return;  // no dispatch in it, and nothing recorded since the encoder before
        if (concurrent_compute() && cb->compute_finish_pending && !cb->xfer_pending && cb->cmd != VK_NULL_HANDLE) {
            // Nothing is open beside it: a dispatch closes the runs of copies, and a copy ends the run of dispatches.
            cb->compute_finish_pending = false;
            cb->cmd.owes = true;
            return;
        }
        flush_compute_writes_locked(cb);
        return;
    }
    ExclusiveRec lock(g_vk_cmd_mtx, kExProbeCompute);  // frame probe snapshot: shared probe state
    flush_compute_writes_locked(enc->cmd_buf);
    frame_probe::after_compute(enc->cmd_buf, enc->probe_cs, enc->probe_tags, enc->probe_ndisp);
    frame_probe::sample_bound(enc->cmd_buf, enc, true, enc->probe_cs, enc->probe_ndisp, true, enc->probe_tags);
    frame_probe::rd_after_compute(enc->cmd_buf, enc->probe_cs, enc->rd_names, enc->rd_slots, enc->rd_nslots);
    enc->rd_names[0] = '\0';
    enc->rd_nslots = 0;
    enc->probe_ndisp = 0;
    enc->probe_cs = 0;
    enc->probe_tags[0] = '\0';
}
