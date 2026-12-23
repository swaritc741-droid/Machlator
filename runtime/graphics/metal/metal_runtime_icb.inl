// Part of metal_runtime.cpp: Metal indirect command buffers (MTLIndirectCommandBuffer) for render commands. Included
// there before the registration part: it is not a translation unit of its own.
//
// Found with Assassin's Creed Shadows (2026-12-18, 0.4.71 log 15:03): its multi-draw-indirect path keeps two ICBs
// per batch (commandTypes Draw, maxCommandCount 512; DrawIndexed, a configured count), both with inheritBuffers and
// inheritPipelineState. Inside the game's render pass a vertex shader with rasterization off (encodeEncodeICBs) writes
// one draw per batch entry into the first, executing the first runs encodeICB, which writes the entry's indexed draws
// into the second, and each of the game's multi-draws then executes its range of the second with the game's own
// pipeline and buffers (executeCommandsInBuffer:indirectBuffer:indirectBufferOffset:, the range {location, length}
// in GPU memory). Until this part existed the descriptor class was a placeholder, the device gave no ICB and the
// shaders were stubs: nothing of that geometry was drawn.
//
// Here an ICB is one Vulkan buffer (host-visible, so the CPU can reset commands and read the header):
//   header (256 bytes)  index addresses the last executions could not place (see below)
//   records             maxCommandCount x 32 bytes, at the ICB's gpuResourceID: what the game's shaders write
//                       (air_lower_builtins.cpp call_render_command): kind | MTLPrimitiveType << 8, count, instances,
//                       vertex start, base vertex, base instance, index address
//   out_draw / out_i16 / out_i32   the Vulkan indirect commands of one execution, maxCommandCount each
//   counts              the number of commands of that execution
// An execution (inside the pass) runs shaders/icb_unpack.vert as points with rasterization off: it reads the range,
// copies its commands into the out arrays and the count, then up to three vkCmdDraw*IndirectCount calls draw them
// with the encoder's pipeline, buffers and state, as the inherit flags ask. Vulkan has no index address per draw: an
// indexed command is drawn from the index buffer the CPU bound for its index size (first index = its offset there).
// The unpack shader keeps the address of a command outside that buffer in the header; the next execution reads it,
// looks up the MTLBuffer holding it (g_buf_ranges; in a placement heap the whole-heap buffer) and binds that one, so
// the first execution after a new index buffer draws nothing of the commands that use it.
//
// Ordering: the writes of the game's shaders reach the unpack through a barrier vertex -> vertex, its results reach
// the indirect draws through a barrier vertex -> draw-indirect. Both are inside the render pass. The second is
// earlier in the pipeline than its source, which Vulkan does not allow in a subpass self-dependency (VUID 00867): no
// render pass declares it, and the barrier relies on the driver doing what it asks (Turnip: wait for idle, wait for
// the command processor, cache flush). Metal guarantees the order; nothing else in Vulkan gives it without ending the
// pass.
//
// Not done: commands encoded by the CPU (indirectRenderCommandAtIndex: answers nil), compute ICBs, per-command
// pipeline / buffer state (inherit flags off: the encoder's state is used, logged), primitive types per command (the
// encoder's pipeline decides: points with rasterization off, else the type of the first command seen, else
// triangles), more than one index buffer per index size at a time.
namespace icb {

constexpr uint64_t kTypeDraw = 1, kTypeDrawIndexed = 2;
constexpr VkDeviceSize kHeaderBytes = 256, kRecordBytes = 32;

struct Desc : objc::ObjcObject {
    uint64_t command_types = 0;
    bool inherit_buffers = false;
    bool inherit_pso = false;
    uint64_t max_vertex_buffers = 0, max_fragment_buffers = 0, max_kernel_buffers = 0;
    uint64_t max_kernel_tg_memory = 0;
    bool support_rt = false, support_dynamic_attr_stride = false;
};

struct Header {
    uint32_t miss_n[2];
    uint32_t pad[2];
    uint64_t miss_addr[2];
};

struct Icb : objc::ObjcObject {
    void* device = nullptr;
    void* label = nullptr;
    uint64_t types = 0, max = 0, options = 0;
    bool inherit_buffers = false, inherit_pso = false;
    vk::VkAllocatedBuffer buf{};
    VkDeviceSize rec_off = 0, draw_off = 0, i16_off = 0, i32_off = 0, count_off = 0;
    std::mutex mtx;               // slot_addr, prim
    uint64_t slot_addr[2] = {0, 0};  // an address inside the index buffer bound for 16- / 32-bit indices (0 = none)
    uint64_t prim = UINT64_MAX;      // MTLPrimitiveType of the first command seen (UINT64_MAX = none yet)
    ~Icb();
};

std::atomic<uint64_t> g_live{0}, g_made{0}, g_execs{0}, g_draws{0}, g_slot_changes{0}, g_misses{0}, g_no_slot{0};
std::atomic<uint64_t> g_barriers{0};
objc::ObjcClass* g_cls_desc = nullptr;
objc::ObjcClass* g_cls = nullptr;

Icb::~Icb() {
    if (label) objc::release_object(static_cast<objc::ObjcObject*>(label));
    if (buf.buffer != VK_NULL_HANDLE) {
        // Command buffers still holding executions of it keep the memory until they are done.
        DeferredRelease d;
        d.ticket = make_retire_ticket();
        d.buf = buf;
        std::lock_guard lock(g_release_mtx);
        g_releases.push_back(std::move(d));
    }
    g_live.fetch_sub(1, std::memory_order_relaxed);
}

static const uint32_t kUnpackSpv[] = {
#include "shaders/icb_unpack.spv.inc"
};

// The push constants of icb_unpack.vert (std430 push constant block).
struct UnpackPush {
    uint64_t records, range, out_draw, out_i16, out_i32, counts, header, base16, size16, base32, size32;
    uint32_t max_cmds, loc, len, zero_tail;
};
static_assert(sizeof(UnpackPush) == 104, "icb_unpack.vert push constants");
static_assert(sizeof(UnpackPush) <= sizeof(PushConstantsData), "the shared layout's push range holds it");

// The unpack pipeline of each render pass signature (made with the shared pipeline layout, so the game's descriptor
// set stays bound; its push constants are pushed again after the unpack).
std::mutex g_pipe_mtx;
VkShaderModule g_module = VK_NULL_HANDLE;
std::map<std::array<uint32_t, kMaxColorAttachments + 1>, VkPipeline> g_pipes;

VkPipeline unpack_pipeline(const RtSignature& sig) {
    const auto key = sig.key();
    std::lock_guard lock(g_pipe_mtx);
    if (auto it = g_pipes.find(key); it != g_pipes.end()) return it->second;
    VkDevice dev = g_vk->device();
    if (g_module == VK_NULL_HANDLE) {
        VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        smci.codeSize = sizeof(kUnpackSpv);
        smci.pCode = kUnpackSpv;
        if (vkCreateShaderModule(dev, &smci, nullptr, &g_module) != VK_SUCCESS) {
            MLR_LOGE(kTag, "Indirect command buffers: vkCreateShaderModule (icb_unpack) failed: executions draw nothing");
            g_module = VK_NULL_HANDLE;
            g_pipes[key] = VK_NULL_HANDLE;
            return VK_NULL_HANDLE;
        }
    }
    const VkRenderPass rp = compat_render_pass(sig);
    VkPipeline pipe = VK_NULL_HANDLE;
    if (rp != VK_NULL_HANDLE) {
        VkPipelineShaderStageCreateInfo st{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        st.stage = VK_SHADER_STAGE_VERTEX_BIT;
        st.module = g_module;
        st.pName = "main";
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
        VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vp.viewportCount = 1;
        vp.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.rasterizerDiscardEnable = VK_TRUE;
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.cullMode = VK_CULL_MODE_NONE;
        rs.lineWidth = 1.0f;
        // Ignored with rasterization off; given anyway for drivers that read them.
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        VkPipelineColorBlendAttachmentState cba[kMaxColorAttachments]{};
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.attachmentCount = sig.color_count();
        cb.pAttachments = cba;
        const VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        dy.dynamicStateCount = 2;
        dy.pDynamicStates = dyn;
        VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        gp.stageCount = 1;
        gp.pStages = &st;
        gp.pVertexInputState = &vi;
        gp.pInputAssemblyState = &ia;
        gp.pViewportState = &vp;
        gp.pRasterizationState = &rs;
        gp.pMultisampleState = &ms;
        gp.pDepthStencilState = &ds;
        gp.pColorBlendState = &cb;
        gp.pDynamicState = &dy;
        gp.layout = g_shared_pipeline_layout;
        gp.renderPass = rp;
        gp.subpass = 0;
        if (vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gp, nullptr, &pipe) != VK_SUCCESS) pipe = VK_NULL_HANDLE;
    }
    MLR_LOGI(kTag, "Indirect command buffers: unpack pipeline for a pass of %u colour attachment(s)%s: %s",
             sig.color_count(), vk_format_has_depth(sig.ds) ? " + depth" : "", pipe ? "made" : "FAILED (executions in such passes draw nothing)");
    g_pipes[key] = pipe;
    return pipe;
}

// The MTLBuffer holding GPU address `addr`: its Vulkan buffer, start and size. False when no live buffer holds it.
struct Slot {
    VkBuffer buf = VK_NULL_HANDLE;
    uint64_t base = 0, size = 0;
};
bool buffer_at(uint64_t addr, Slot& s) {
    if (addr == 0) return false;
    std::lock_guard lock(g_buf_range_mtx);
    auto it = g_buf_ranges.upper_bound(addr);
    if (it == g_buf_ranges.begin()) return false;
    --it;
    if (addr >= it->first + it->second.size || !it->second.vkb || it->second.vkb->buffer == VK_NULL_HANDLE) return false;
    s = {it->second.vkb->buffer, it->first, it->second.size};
    return true;
}

// The index buffers of this execution: an address the last executions could not place replaces the slot's buffer.
void index_slots(Icb* icb, Slot (&slots)[2]) {
    auto* h = static_cast<volatile Header*>(icb->buf.mapped);
    std::lock_guard lock(icb->mtx);
    for (int t = 0; t < 2; ++t) {
        const uint32_t missed = h ? h->miss_n[t] : 0;
        const uint64_t addr = h ? h->miss_addr[t] : 0;
        if (missed != 0 && addr != 0) {
            g_misses.fetch_add(missed, std::memory_order_relaxed);
            h->miss_n[t] = 0;
            Slot cur{}, now{};
            const bool inside = buffer_at(icb->slot_addr[t], cur) && addr >= cur.base && addr - cur.base < cur.size;
            if (!inside && buffer_at(addr, now)) {
                const uint64_t n = g_slot_changes.fetch_add(1, std::memory_order_relaxed) + 1;
                if (n <= 16 || (n & (n - 1)) == 0) {
                    MLR_LOGI(kTag, "Indirect command buffer %p: %u-bit indices from the buffer at 0x%llx (+%llu MiB), %u "
                             "command(s) left out before (index buffer change #%llu)", static_cast<void*>(icb),
                             t == 0 ? 16u : 32u, static_cast<unsigned long long>(now.base),
                             static_cast<unsigned long long>(now.size >> 20), missed,
                             static_cast<unsigned long long>(n));
                }
                icb->slot_addr[t] = addr;
            } else if (!inside) {
                static std::atomic<uint32_t> s_warn{0};
                if (s_warn.fetch_add(1, std::memory_order_relaxed) < 8) {
                    MLR_LOGW(kTag, "Indirect command buffer %p: %u command(s) with %u-bit indices at 0x%llx, which no "
                             "live buffer holds: left out", static_cast<void*>(icb), missed, t == 0 ? 16u : 32u,
                             static_cast<unsigned long long>(addr));
                }
            }
        }
        if (!buffer_at(icb->slot_addr[t], slots[t])) {
            slots[t] = {};
            icb->slot_addr[t] = 0;
        }
    }
}

// The primitive type the commands are drawn with when the pipeline rasterizes: the first command's, from the records
// as the GPU left them (an earlier frame's), else triangles.
uint64_t draw_prim(Icb* icb, uint64_t loc_hint) {
    std::lock_guard lock(icb->mtx);
    if (icb->prim != UINT64_MAX) return icb->prim;
    const auto* rec = static_cast<const volatile uint32_t*>(icb->buf.mapped);
    if (rec) {
        rec += icb->rec_off / 4;
        const uint64_t start = loc_hint < icb->max ? loc_hint : 0;
        for (uint64_t i = start; i < icb->max && i < start + 64; ++i) {
            const uint32_t w = rec[i * (kRecordBytes / 4)];
            if ((w & 0xFFu) != 0) {
                icb->prim = (w >> 8) & 0xFFu;
                MLR_LOGI(kTag, "Indirect command buffer %p: its commands are drawn as MTLPrimitiveType %llu",
                         static_cast<void*>(icb), static_cast<unsigned long long>(icb->prim));
                return icb->prim;
            }
        }
    }
    return 3;  // MTLPrimitiveTypeTriangle
}

// executeCommandsInBuffer:withRange: (range_buf null: loc / len) and executeCommandsInBuffer:indirectBuffer:
// indirectBufferOffset: (the range at range_buf + range_off).
void execute(MlrMTLRenderCommandEncoder* enc, Icb* icb, MlrMTLBuffer* range_buf, uint64_t range_off, uint64_t loc,
             uint64_t len) {
    const uint64_t nth = g_execs.fetch_add(1, std::memory_order_relaxed) + 1;
    if (!enc || !enc->rec || enc->rec->cmd == VK_NULL_HANDLE || !enc->in_render_pass || !icb ||
        icb->buf.buffer == VK_NULL_HANDLE || !icb->buf.mapped) {
        return;
    }
    if (range_buf && range_buf->vk_buf.device_address == 0) return;
    if (!range_buf && (len == 0 || loc >= icb->max)) return;
    if (nth == 1 && !(icb->inherit_buffers && icb->inherit_pso)) {
        MLR_LOGW(kTag, "Indirect command buffer %p: inheritBuffers %d inheritPipelineState %d: commands that set their "
                 "own buffers or pipeline are not done, the encoder's are used", static_cast<void*>(icb),
                 icb->inherit_buffers ? 1 : 0, icb->inherit_pso ? 1 : 0);
    }
    // The encoder's pipeline must be there now: these draws are never put off (point list class: order 0).
    if (!draw_pipeline(enc, {.kind = DrawCall::kDirect, .prim = 0})) return;
    const VkPipeline unpack = unpack_pipeline(enc->active_sig);
    if (unpack == VK_NULL_HANDLE) return;
    const bool ready = ensure_bindless_infra();
    PushConstantsData pc{};
    if (ready) resolve_draw_push_constants(enc, pc);
    Slot slots[2];
    index_slots(icb, slots);
    const bool no_raster = enc->active_pso && !enc->active_pso->rasterization_enabled;
    uint64_t loc_hint = range_buf ? UINT64_MAX : loc;
    if (range_buf && range_buf->vk_buf.mapped && range_off + 8 <= range_buf->vk_buf.size) {
        loc_hint = *reinterpret_cast<const volatile uint32_t*>(static_cast<const uint8_t*>(range_buf->vk_buf.mapped) + range_off);
    }
    const uint64_t prim = no_raster ? 0 : draw_prim(icb, loc_hint);
    const bool counted = g_vk->has_draw_indirect_count();
    const uint64_t a = icb->buf.device_address;
    UnpackPush up{};
    up.records = a + icb->rec_off;
    up.range = range_buf ? range_buf->vk_buf.device_address + range_off : 0;
    up.out_draw = a + icb->draw_off;
    up.out_i16 = a + icb->i16_off;
    up.out_i32 = a + icb->i32_off;
    up.counts = a + icb->count_off;
    up.header = a;
    up.base16 = slots[0].base;
    up.size16 = slots[0].size;
    up.base32 = slots[1].base;
    up.size32 = slots[1].size;
    up.max_cmds = static_cast<uint32_t>(icb->max);
    up.loc = static_cast<uint32_t>(std::min<uint64_t>(loc, UINT32_MAX));
    up.len = static_cast<uint32_t>(std::min<uint64_t>(len, UINT32_MAX));
    up.zero_tail = counted ? 0u : 1u;

    RecGuard rg(enc->rec);
    MlrMTLCommandBuffer* rec = enc->rec;
    VkCommandBuffer cmd = rec->cmd;
    // The game's shader writes (records, ranges) and the previous execution's indirect reads -> the unpack.
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT,
                         VK_PIPELINE_STAGE_VERTEX_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, unpack);
    vkCmdPushConstants(cmd, g_shared_pipeline_layout, VK_SHADER_STAGE_ALL, 0, sizeof(up), &up);
    vkCmdDraw(cmd, static_cast<uint32_t>(icb->max), 1, 0, 0);
    // The unpack's results -> the indirect draws (see the head of this part).
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT, 0, 1, &mb, 0,
                         nullptr, 0, nullptr);
    g_barriers.fetch_add(2, std::memory_order_relaxed);
    // Everything the unpack replaced is sent again: the encoder's pipeline and dynamic state (a changed raster owner
    // resends them all, the buffer bindings included), push constants, topology. The raster state goes first, so a
    // point / line variant PrimitiveClassScope binds stays bound for the draws.
    rec->raster_owner = nullptr;
    rec->pc_known = 0;
    rec->cur_prim_topology = -1;
    rec->cur_prim_restart = -1;
    if (enc->bound_pipeline == VK_NULL_HANDLE) {
        const VkPipeline p = draw_fallback_pipeline(enc, enc->active_pso);
        if (p != VK_NULL_HANDLE) vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    }
    if (ready) bind_graphics_push_and_desc_locked(rec, pc, enc);
    apply_raster_state_locked(enc);
    PrimitiveClassScope prim_class(enc, prim, no_raster);
    if (!prim_class.ok) return;
    bind_vertex_buffers_locked(enc);
    const VkBuffer b = icb->buf.buffer;
    const uint32_t max = static_cast<uint32_t>(icb->max);
    // A device without multiDrawIndirect (Arm's own driver) takes one command per call: as many calls as the range can hold.
    const uint32_t singles = g_vk->has_multi_draw_indirect() ? 0 : range_buf ? max : std::min(max, up.len);
    uint32_t draws = 0;
    if (icb->types & kTypeDraw) {
        if (counted) {
            vkCmdDrawIndirectCount(cmd, b, icb->draw_off, b, icb->count_off, max, 16);
        } else if (!g_vk->has_multi_draw_indirect()) {
            for (uint32_t i = 0; i < singles; ++i) vkCmdDrawIndirect(cmd, b, icb->draw_off + i * VkDeviceSize{16}, 1, 16);
        } else {
            vkCmdDrawIndirect(cmd, b, icb->draw_off, max, 16);
        }
        ++draws;
    }
    if (icb->types & kTypeDrawIndexed) {
        for (int t = 0; t < 2; ++t) {
            if (slots[t].buf == VK_NULL_HANDLE) continue;
            bind_index_buffer_locked(enc, slots[t].buf, 0, t == 0 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
            const VkDeviceSize off = t == 0 ? icb->i16_off : icb->i32_off;
            if (counted) {
                vkCmdDrawIndexedIndirectCount(cmd, b, off, b, icb->count_off, max, 20);
            } else if (!g_vk->has_multi_draw_indirect()) {
                for (uint32_t i = 0; i < singles; ++i) vkCmdDrawIndexedIndirect(cmd, b, off + i * VkDeviceSize{20}, 1, 20);
            } else {
                vkCmdDrawIndexedIndirect(cmd, b, off, max, 20);
            }
            ++draws;
        }
        if (slots[0].buf == VK_NULL_HANDLE && slots[1].buf == VK_NULL_HANDLE) g_no_slot.fetch_add(1, std::memory_order_relaxed);
    }
    if (__builtin_expect(trail::g_on, 0)) {
        trail::mark_locked(enc, "indirect command buffer", max, draws, 0, 0, nullptr, 0, 0, 0);
    }
    g_draws.fetch_add(draws, std::memory_order_relaxed);
    ++enc->prof_draws;
    ++enc->prof_indirect;
    if (nth <= 4 || (nth & (nth - 1)) == 0) {
        MLR_LOGI(kTag, "Indirect command buffer execution #%llu: ICB %p (max %llu, types %llu), range %s, %u indirect draw(s), "
                 "index buffers u16 %s / u32 %s, %s, %s | so far: %llu executions, %llu draws, %llu commands left out for "
                 "an unknown index buffer, %llu index buffer changes, %llu executions without one",
                 static_cast<unsigned long long>(nth), static_cast<void*>(icb), static_cast<unsigned long long>(icb->max),
                 static_cast<unsigned long long>(icb->types), range_buf ? "in GPU memory" : "given", draws,
                 slots[0].buf ? "bound" : "none", slots[1].buf ? "bound" : "none",
                 no_raster ? "no rasterization" : "rasterized", counted ? "counted" : "whole buffer",
                 static_cast<unsigned long long>(g_execs.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_draws.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_misses.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_slot_changes.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_no_slot.load(std::memory_order_relaxed)));
    }
}

// -[MTLRenderCommandEncoder memoryBarrierWithScope:afterStages:beforeStages:] (and ...WithResources:): a barrier inside
// the pass, only in processes that made an ICB (the executions above have barriers of their own; other games ran
// without this one so far, and it stays so for them). MTLRenderStages: Vertex 1, Fragment 2, Tile 4, Object 8, Mesh
// 16; MTLBarrierScope: Buffers 1, Textures 2, RenderTargets 4.
void render_memory_barrier(MlrMTLRenderCommandEncoder* enc, uint64_t scope, uint64_t after, uint64_t before) {
    if (g_made.load(std::memory_order_relaxed) == 0) return;
    if (!enc || !enc->rec || enc->rec->cmd == VK_NULL_HANDLE || !enc->in_render_pass) return;
    VkPipelineStageFlags src = 0, dst = 0;
    VkAccessFlags sa = VK_ACCESS_SHADER_WRITE_BIT, da = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    if (after & (1 | 8 | 16)) src |= VK_PIPELINE_STAGE_VERTEX_SHADER_BIT;
    if (after & (2 | 4)) src |= VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    if (before & (1 | 8 | 16)) {
        dst |= VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT;
        da |= VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_UNIFORM_READ_BIT;
    }
    if (before & (2 | 4)) {
        dst |= VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        da |= VK_ACCESS_UNIFORM_READ_BIT;
    }
    if (scope & 4) {
        if (src & VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT) {
            src |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
            sa |= VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        }
    }
    if (src == 0) src = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT;
    if (dst == 0) dst = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT;
    const VkDependencyFlags fl =
        ((src & VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT) && (dst & VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT)) ? VK_DEPENDENCY_BY_REGION_BIT : 0;
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = sa;
    mb.dstAccessMask = da;
    RecGuard rg(enc->rec);
    vkCmdPipelineBarrier(enc->rec->cmd, src, dst, fl, 1, &mb, 0, nullptr, 0, nullptr);
    g_barriers.fetch_add(1, std::memory_order_relaxed);
}

void* new_icb(void* dev, objc::SEL, Desc* d, uint64_t max, uint64_t options) {
    if (!d || max == 0 || max > (1u << 24)) {
        MLR_LOGW(kTag, "newIndirectCommandBufferWithDescriptor: descriptor %p, maxCommandCount %llu: nil",
                 static_cast<void*>(d), static_cast<unsigned long long>(max));
        return nullptr;
    }
    if (d->command_types & ~(kTypeDraw | kTypeDrawIndexed)) {
        MLR_LOGW(kTag, "newIndirectCommandBufferWithDescriptor: commandTypes 0x%llx: only draws and indexed draws are "
                 "done here (the rest is left out)", static_cast<unsigned long long>(d->command_types));
    }
    auto* icb = objc::make_object<Icb>(g_cls);
    icb->device = dev;
    icb->types = d->command_types;
    icb->max = max;
    icb->options = options;
    icb->inherit_buffers = d->inherit_buffers;
    icb->inherit_pso = d->inherit_pso;
    icb->rec_off = kHeaderBytes;
    icb->draw_off = icb->rec_off + max * kRecordBytes;
    icb->i16_off = icb->draw_off + max * 16;
    icb->i32_off = icb->i16_off + max * 20;
    icb->count_off = (icb->i32_off + max * 20 + 15) & ~VkDeviceSize(15);
    const VkDeviceSize size = icb->count_off + 16;
    g_live.fetch_add(1, std::memory_order_relaxed);
    if (!g_vk->create_buffer(size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                                       VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                             VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, icb->buf) ||
        (!icb->buf.mapped && !(icb->buf.host_mappable && g_vk->map_lazily(icb->buf))) || icb->buf.device_address == 0) {
        MLR_LOGE(kTag, "newIndirectCommandBufferWithDescriptor: no host-visible buffer of %llu KiB: nil",
                 static_cast<unsigned long long>(size >> 10));
        if (icb->buf.buffer != VK_NULL_HANDLE) g_vk->destroy_buffer(icb->buf);
        icb->buf = {};
        objc::release_object(icb);
        return nullptr;
    }
    std::memset(icb->buf.mapped, 0, size);
    const uint64_t n = g_made.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 8 || (n & (n - 1)) == 0) {
        MLR_LOGI(kTag, "Indirect command buffer #%llu: %p, commandTypes 0x%llx, maxCommandCount %llu, inheritBuffers %d, "
                 "inheritPipelineState %d, options 0x%llx -> %llu KiB at 0x%llx (%llu alive)",
                 static_cast<unsigned long long>(n), static_cast<void*>(icb),
                 static_cast<unsigned long long>(d->command_types), static_cast<unsigned long long>(max),
                 d->inherit_buffers ? 1 : 0, d->inherit_pso ? 1 : 0, static_cast<unsigned long long>(options),
                 static_cast<unsigned long long>(size >> 10),
                 static_cast<unsigned long long>(icb->buf.device_address),
                 static_cast<unsigned long long>(g_live.load(std::memory_order_relaxed)));
    }
    return icb;
}

template <auto Field>
struct Prop;
template <typename T, typename V, V T::*Field>
struct Prop<Field> {
    static void add(objc::ObjcClass* c, const char* getter, const char* setter) {
        objc::register_method(c, getter, reinterpret_cast<objc::IMP>(+[](T* d, objc::SEL) -> V { return d ? d->*Field : V{}; }));
        objc::register_method(c, setter, reinterpret_cast<objc::IMP>(+[](T* d, objc::SEL, V v) { if (d) d->*Field = v; }));
    }
};

void register_classes(loader::SymbolResolver& resolver, objc::ObjcClass* nsobj) {
    using objc::IMP;
    using objc::SEL;
    auto reg_mtl = [&](const char* name, void* ptr) { resolver.register_host_library_symbol("Metal", name, ptr); };

    g_cls_desc = objc::register_class("MTLIndirectCommandBufferDescriptor", nsobj, sizeof(Desc));
    reg_mtl("_OBJC_CLASS_$_MTLIndirectCommandBufferDescriptor", g_cls_desc);
    reg_mtl("_OBJC_METACLASS_$_MTLIndirectCommandBufferDescriptor", g_cls_desc->isa);
    objc::register_method(g_cls_desc, "init", default_init_imp<Desc>());
    Prop<&Desc::command_types>::add(g_cls_desc, "commandTypes", "setCommandTypes:");
    Prop<&Desc::inherit_buffers>::add(g_cls_desc, "inheritBuffers", "setInheritBuffers:");
    Prop<&Desc::inherit_pso>::add(g_cls_desc, "inheritPipelineState", "setInheritPipelineState:");
    Prop<&Desc::max_vertex_buffers>::add(g_cls_desc, "maxVertexBufferBindCount", "setMaxVertexBufferBindCount:");
    Prop<&Desc::max_fragment_buffers>::add(g_cls_desc, "maxFragmentBufferBindCount", "setMaxFragmentBufferBindCount:");
    Prop<&Desc::max_kernel_buffers>::add(g_cls_desc, "maxKernelBufferBindCount", "setMaxKernelBufferBindCount:");
    Prop<&Desc::max_kernel_tg_memory>::add(g_cls_desc, "maxKernelThreadgroupMemoryBindCount",
                                           "setMaxKernelThreadgroupMemoryBindCount:");
    Prop<&Desc::support_rt>::add(g_cls_desc, "supportRayTracing", "setSupportRayTracing:");
    Prop<&Desc::support_dynamic_attr_stride>::add(g_cls_desc, "supportDynamicAttributeStride",
                                                  "setSupportDynamicAttributeStride:");
    objc::register_method(g_cls_desc, "copyWithZone:", reinterpret_cast<IMP>(+[](Desc* d, SEL, void*) -> void* {
        if (!d) return nullptr;
        auto* c = alloc_with_defaults<Desc>(g_cls_desc);
        const objc::ObjcObject hdr = *static_cast<objc::ObjcObject*>(c);
        *c = *d;
        *static_cast<objc::ObjcObject*>(c) = hdr;
        return c;
    }));

    g_cls = objc::register_class("MlrMTLIndirectCommandBuffer", nsobj, sizeof(Icb));
    objc::register_method(g_cls, "size", reinterpret_cast<IMP>(+[](Icb* i, SEL) -> uint64_t { return i ? i->max : 0; }));
    objc::register_method(g_cls, "gpuResourceID", reinterpret_cast<IMP>(+[](Icb* i, SEL) -> uint64_t {
        return i && i->buf.device_address ? i->buf.device_address + i->rec_off : 0;
    }));
    objc::register_method(g_cls, "device", reinterpret_cast<IMP>(+[](Icb* i, SEL) -> void* { return i ? i->device : nullptr; }));
    objc::register_method(g_cls, "label", reinterpret_cast<IMP>(+[](Icb* i, SEL) -> void* { return i ? i->label : nullptr; }));
    objc::register_method(g_cls, "setLabel:", reinterpret_cast<IMP>(+[](Icb* i, SEL, void* l) {
        if (!i) return;
        if (l) objc::retain_object(static_cast<objc::ObjcObject*>(l));
        if (i->label) objc::release_object(static_cast<objc::ObjcObject*>(i->label));
        i->label = l;
    }));
    objc::register_method(g_cls, "resourceOptions", reinterpret_cast<IMP>(+[](Icb* i, SEL) -> uint64_t { return i ? i->options : 0; }));
    objc::register_method(g_cls, "storageMode", reinterpret_cast<IMP>(+[](Icb* i, SEL) -> uint64_t { return i ? (i->options >> 4) & 0xF : 0; }));
    objc::register_method(g_cls, "cpuCacheMode", reinterpret_cast<IMP>(+[](Icb* i, SEL) -> uint64_t { return i ? i->options & 0xF : 0; }));
    objc::register_method(g_cls, "hazardTrackingMode", reinterpret_cast<IMP>(+[](Icb* i, SEL) -> uint64_t { return i ? (i->options >> 8) & 0x3 : 0; }));
    objc::register_method(g_cls, "allocatedSize", reinterpret_cast<IMP>(+[](Icb* i, SEL) -> uint64_t { return i ? i->buf.size : 0; }));
    objc::register_method(g_cls, "heap", reinterpret_cast<IMP>(+[](Icb*, SEL) -> void* { return nullptr; }));
    objc::register_method(g_cls, "heapOffset", reinterpret_cast<IMP>(+[](Icb*, SEL) -> uint64_t { return 0; }));
    objc::register_method(g_cls, "isAliasable", reinterpret_cast<IMP>(+[](Icb*, SEL) -> bool { return false; }));
    objc::register_method(g_cls, "makeAliasable", reinterpret_cast<IMP>(+[](Icb*, SEL) {}));
    objc::register_method(g_cls, "setPurgeableState:", reinterpret_cast<IMP>(+[](Icb*, SEL, uint64_t) -> uint64_t { return 2; }));
    // -resetWithRange: the commands become empty (kind 0): executions draw nothing for them.
    objc::register_method(g_cls, "resetWithRange:", reinterpret_cast<IMP>(+[](Icb* i, SEL, NSRange r) {
        if (!i || !i->buf.mapped || r.location >= i->max) return;
        const uint64_t n = std::min<uint64_t>(r.length, i->max - r.location);
        std::memset(static_cast<uint8_t*>(i->buf.mapped) + i->rec_off + r.location * kRecordBytes, 0, n * kRecordBytes);
    }));
    for (const char* sel : {"indirectRenderCommandAtIndex:", "indirectComputeCommandAtIndex:"}) {
        objc::register_method(g_cls, sel, reinterpret_cast<IMP>(+[](Icb* i, SEL s, uint64_t idx) -> void* {
            static std::atomic<uint32_t> n{0};
            if (n.fetch_add(1, std::memory_order_relaxed) < 8) {
                MLR_LOGW(kTag, "-[MTLIndirectCommandBuffer %s%llu] (ICB %p): commands encoded by the CPU are not done "
                         "here: nil", s ? s : "?", static_cast<unsigned long long>(idx), static_cast<void*>(i));
            }
            return nullptr;
        }));
    }

    objc::register_method(g_cls_device, "newIndirectCommandBufferWithDescriptor:maxCommandCount:options:",
                          reinterpret_cast<IMP>(&new_icb));

    objc::register_method(g_cls_render_enc, "executeCommandsInBuffer:withRange:",
        reinterpret_cast<IMP>(+[](MlrMTLRenderCommandEncoder* enc, SEL, Icb* icb, NSRange r) {
            execute(enc, icb, nullptr, 0, r.location, r.length);
        }));
    objc::register_method(g_cls_render_enc, "executeCommandsInBuffer:indirectBuffer:indirectBufferOffset:",
        reinterpret_cast<IMP>(+[](MlrMTLRenderCommandEncoder* enc, SEL, Icb* icb, MlrMTLBuffer* rb, uint64_t off) {
            execute(enc, icb, rb, off, 0, 0);
        }));
    objc::register_method(g_cls_render_enc, "memoryBarrierWithScope:afterStages:beforeStages:",
        reinterpret_cast<IMP>(+[](MlrMTLRenderCommandEncoder* enc, SEL, uint64_t scope, uint64_t after, uint64_t before) {
            render_memory_barrier(enc, scope, after, before);
        }));
    objc::register_method(g_cls_render_enc, "memoryBarrierWithResources:count:afterStages:beforeStages:",
        reinterpret_cast<IMP>(+[](MlrMTLRenderCommandEncoder* enc, SEL, const void*, uint64_t, uint64_t after, uint64_t before) {
            render_memory_barrier(enc, 1 | 2, after, before);
        }));
    for (const char* sel : {"executeCommandsInBuffer:withRange:", "executeCommandsInBuffer:indirectBuffer:indirectBufferOffset:"}) {
        objc::register_method(g_cls_compute_enc, sel, reinterpret_cast<IMP>(+[](void*, SEL s, void* icb) {
            static std::atomic<uint32_t> n{0};
            if (n.fetch_add(1, std::memory_order_relaxed) < 8) {
                MLR_LOGW(kTag, "-[MTLComputeCommandEncoder %s] (ICB %p): compute indirect command buffers are not done "
                         "here: nothing runs", s ? s : "?", icb);
            }
        }));
    }
}

}  // namespace icb
