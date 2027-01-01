// metal_runtime.cpp, part: Draw trail (MACHLATOR_DRAW_TRAIL=1, launcher's runtime switches, off by default).
// Included by metal_runtime.cpp inside its anonymous namespace, at this point of the file: one translation unit,
// so everything above in metal_runtime.cpp and its earlier parts is visible here.
//
// Names the draw a GPU hangs in when the forensic breadcrumbs (metal_runtime_diag_gpu.inl) make the hang go away. Those
// put barriers after passes and dispatches, flush compute writes and have every draw wait for its pipeline. Dead Island 2
// on an Adreno 825 with Turnip (2026-12-20) hung in five of five runs at higher settings without them and in none of three
// with them, and still hung with "syncdraw" (the GPU finishes a draw before it begins the next). The one run on
// Qualcomm's driver at the same settings did not hang.
//
// So the trail only adds one memory write of the command processor after each draw (top of pipe, no barrier, nothing
// between the passes), and the game runner adds syncdraw on Turnip, which then waits for the GPU to be idle before that
// write too (tu_CmdWriteBufferMarker2AMD -> tu6_emit_flushes): a number that arrived means that its draw is finished.
// Without syncdraw the command processor runs ahead of the shaders, and the draw named is too late.
//
// Qualcomm's driver has no such marker. There (g_apart) a pass with two colours or more is ended before each of its draws and
// gone on with after it: in between the GPU finishes, writes the number of the draw before and copies the arguments the next
// one is given, if they are its own (Assassin's Creed Shadows on driver 891.17, 2026-12-26: a pass of 32 indirect draws hangs,
// "GPU breadcrumbs" name the pass, and its arguments lie in memory the CPU does not see).

std::string describe_draw_buffer(uint64_t base, uint64_t addr);

namespace trail {
constexpr uint32_t kSlots = 32768;   // marks kept, about ten frames
constexpr uint32_t kSubmits = 4096;  // command buffers kept

struct Rec {
    uint32_t seq = 0, cb = 0, pass = 0, sub = 0;
    uint32_t w = 0, h = 0;
    uint64_t frame = 0;
    char text[152] = "";
    uint64_t ib_base = 0, ib_off = 0, ib_count = 0, indirect = 0;
    uint32_t ib_bytes = 0;
    int64_t base_vertex = 0;
    uint32_t n_bufs = 0;
    struct Buf {
        uint8_t slot;
        bool fragment;
        uint64_t base, addr;
    } bufs[20]{};
};

bool g_on = false;     // set once, before the first draw
bool g_apart = false;  // with g_on: no markers, draws get render passes of their own
vk::VkAllocatedBuffer g_buf{};
vk::VkAllocatedBuffer g_args{};  // g_apart: kArgWords words per mark, the arguments of an indirect draw as the GPU read them
std::atomic<uint32_t> g_seq{0}, g_pass{0}, g_cb{0};
std::mutex g_mtx;
std::vector<Rec>* g_recs = nullptr;  // guarded by g_mtx
struct Submit {
    uint32_t cb = 0;
    uint64_t seq = 0;
};
std::array<Submit, kSubmits> g_submits;  // guarded by g_mtx
struct Span {
    uint32_t cb = 0, first = 0, last = 0;
};
std::array<Span, kSubmits> g_spans;  // guarded by g_mtx; the first and the last number given out in a command buffer

void init() {
    const char* v = std::getenv("MACHLATOR_DRAW_TRAIL");
    if (!v || std::strcmp(v, "1") != 0) return;
    const bool apart = !g_vk->write_buffer_marker();
    constexpr VkMemoryPropertyFlags kHost = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    constexpr VkDeviceSize kArgsSize = VkDeviceSize{kSlots} * draw_trail::kArgWords * 4;
    if (!g_vk->create_buffer(kSlots * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, kHost, g_buf) || !g_buf.mapped ||
        (apart && (!g_vk->create_buffer(kArgsSize, VK_BUFFER_USAGE_TRANSFER_DST_BIT, kHost, g_args) || !g_args.mapped))) {
        MLR_LOGW(kTag, "Draw trail: no buffer for it");
        if (g_buf.buffer != VK_NULL_HANDLE) g_vk->destroy_buffer(g_buf);
        if (g_args.buffer != VK_NULL_HANDLE) g_vk->destroy_buffer(g_args);
        g_buf = {};
        g_args = {};
        return;
    }
    std::memset(g_buf.mapped, 0, kSlots * 4);
    g_recs = new std::vector<Rec>(kSlots);
    if (apart) {
        g_apart = g_on = true;
        MLR_LOGW(kTag, "Draw trail: on (MACHLATOR_DRAW_TRAIL), %u draws kept, without the driver's markers: every draw of a pass with "
                 "two colours or more gets a render pass of its own, and the GPU copies the arguments of the indirect ones: a lost "
                 "GPU names its draw", kSlots);
        return;
    }
    const char* tu = std::getenv("TU_DEBUG");
    const bool sync = tu && std::strstr(tu, "syncdraw");
    g_on = true;
    MLR_LOGW(kTag, "Draw trail: on (MACHLATOR_DRAW_TRAIL), %u draws kept, %s", kSlots,
             sync ? "the GPU finishes each draw before the next (syncdraw): a lost GPU names its draw"
                  : "WITHOUT syncdraw: the draw a lost GPU names is only near the real one");
}

// A render pass begins in `cb` (its recording lock held).
void on_pass(MlrMTLRenderCommandEncoder* enc, MlrMTLCommandBuffer* cb) {
    if (!g_on) return;
    if (cb->trail_id == 0) cb->trail_id = g_cb.fetch_add(1, std::memory_order_relaxed) + 1;
    enc->trail_pass = g_pass.fetch_add(1, std::memory_order_relaxed) + 1;
}

// The command buffer has its submission number.
void on_commit(const MlrMTLCommandBuffer* cb) {
    if (!g_on || cb->trail_id == 0) return;
    std::lock_guard lock(g_mtx);
    g_submits[cb->trail_id % kSubmits] = {cb->trail_id, cb->submit_seq};
}

uint32_t take_number() {
    uint32_t seq = 0;
    do {
        seq = g_seq.fetch_add(1, std::memory_order_relaxed) + 1;
    } while (seq == 0);  // 0 = never written
    return seq;
}

// g_apart, while a pass begins: is each of its draws to get a render pass of its own?
bool takes_apart(const MlrMTLRenderCommandEncoder* enc, uint32_t colours, bool kept, bool parallel, bool probe) {
    if (!g_apart) return false;
    const bool special = parallel || probe || enc->split || enc->vis_buf || enc->shadow3d_n != 0 || enc->resolve_n != 0 ||
                         enc->cpu_fill_n != 0;
    const draw_trail::Apart how = draw_trail::take_apart({.colours = colours, .kept = kept, .special = special});
    if (how == draw_trail::Apart::kNotKept && log_first_time("draw trail: not kept")) {
        MLR_LOGW(kTag, "Draw trail: a pass of %u colours stays whole, something it draws is not stored", colours);
    }
    return how == draw_trail::Apart::kYes;
}

// The arguments the next draw of `enc` takes from a buffer.
void next_arguments(MlrMTLRenderCommandEncoder* enc, VkBuffer buffer, VkDeviceSize at, uint32_t bytes) {
    if (g_apart) enc->trail_args = {buffer, at, bytes};
}

// Between two render passes: everything before is finished and seen by the copies that follow, or the other way round.
void wait_locked(VkCommandBuffer cmd, bool before_copies) {
    VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    b.srcAccessMask = before_copies ? VK_ACCESS_MEMORY_WRITE_BIT : VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = before_copies ? VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT
                                    : VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cmd, before_copies ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT,
                         before_copies ? VK_PIPELINE_STAGE_TRANSFER_BIT
                                       : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
                         0, 1, &b, 0, nullptr, 0, nullptr);
}

// The number of the last draw, which has none yet: outside a render pass, everything before it finished.
void write_due_locked(MlrMTLRenderCommandEncoder* enc) {
    const uint32_t seq = std::exchange(enc->trail_due, 0);
    if (seq != 0) vkCmdFillBuffer(enc->cmd_buf->cmd, g_buf.buffer, static_cast<VkDeviceSize>(seq % kSlots) * 4, 4, seq);
}

// The GPU writes the mark's number when it comes by. Under the recording lock of enc->rec, inside the pass. With g_apart the
// number was given out in front of the draw (apart_locked), and is written once the pass is ended again.
void mark_locked(MlrMTLRenderCommandEncoder* enc, const char* kind, uint64_t count, uint64_t inst, uint64_t first,
                 int64_t base_vertex, const MlrMTLBuffer* ib, uint64_t ib_off, uint32_t ib_bytes, uint64_t indirect) {
    const MlrMTLRenderCommandEncoder* root = enc->parallel_child && enc->parallel_root ? enc->parallel_root : enc;
    if (!enc->rec || !enc->cmd_buf || enc->cmd_buf->trail_id == 0 || root->trail_pass == 0) return;
    Rec r;
    r.cb = enc->cmd_buf->trail_id;
    r.pass = root->trail_pass;
    r.sub = enc->rec == enc->cmd_buf ? 0 : enc->parallel_idx;  // drawn straight into the primary: in recording order
    r.w = root->pass_w;
    r.h = root->pass_h;
    r.frame = g_present_count.load(std::memory_order_relaxed);
    const MlrMTLRenderPipelineState* pso = enc->active_pso;
    std::snprintf(r.text, sizeof(r.text), "%s %s+%s count=%llu inst=%llu first=%llu baseVertex=%lld query=%s", kind,
                  pso ? trace_fn_tag(pso->vertex_fn).c_str() : "-", pso ? trace_fn_tag(pso->fragment_fn).c_str() : "-",
                  static_cast<unsigned long long>(count), static_cast<unsigned long long>(inst),
                  static_cast<unsigned long long>(first), static_cast<long long>(base_vertex),
                  enc->vis_active ? "counting" : "no");
    if (ib) {
        r.ib_base = ib->vk_buf.device_address;
        r.ib_off = ib_off;
        r.ib_count = count;
        r.ib_bytes = ib_bytes;
        r.base_vertex = base_vertex;
    }
    r.indirect = indirect;
    for (uint8_t i = 0; i < 32 && r.n_bufs < 12; ++i) {
        if (enc->vs_args.buffers[i]) r.bufs[r.n_bufs++] = {i, false, enc->vs_buf_base[i], enc->vs_args.buffers[i]};
    }
    for (uint8_t i = 0; i < 32 && r.n_bufs < std::size(r.bufs); ++i) {
        if (enc->fs_args.buffers[i]) r.bufs[r.n_bufs++] = {i, true, enc->fs_buf_base[i], enc->fs_args.buffers[i]};
    }
    const uint32_t seq = g_apart ? std::exchange(enc->trail_next, 0) : take_number();
    if (seq == 0) return;  // g_apart: a pass that stays whole
    r.seq = seq;
    {
        std::lock_guard lock(g_mtx);
        (*g_recs)[seq % kSlots] = r;
        Span& s = g_spans[r.cb % kSubmits];
        if (s.cb != r.cb) s = {r.cb, seq, seq};
        s.last = seq;
    }
    if (g_apart) {
        enc->trail_due = seq;
        return;
    }
    g_vk->write_buffer_marker()(enc->rec->cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g_buf.buffer,
                                static_cast<VkDeviceSize>(seq % kSlots) * 4, seq);
}

// Before a draw: the first one of an encoder gets a mark in front of it, which tells "the pass did not begin" from "its
// first draw did not end".
void before_first_draw_locked(MlrMTLRenderCommandEncoder* enc) {
    if (enc->trail_begun) return;
    enc->trail_begun = true;
    if (g_apart) enc->trail_next = take_number();
    mark_locked(enc, "(before the first draw of the encoder)", 0, 0, 0, 0, nullptr, 0, 0, 0);
}

// g_apart: the pass is ended in front of a draw and gone on with. What is bound and set in the command buffer stays.
void apart_locked(MlrMTLRenderCommandEncoder* enc) {
    const auto args = std::exchange(enc->trail_args, {});
    MlrMTLCommandBuffer* cb = enc->cmd_buf;
    enc->trail_next = 0;
    if (enc->trail_again == VK_NULL_HANDLE || enc->rec != cb || enc->vis_active) return;
    before_first_draw_locked(enc);
    const uint32_t next = take_number();
    vkCmdEndRenderPass(cb->cmd);
    wait_locked(cb->cmd, true);
    write_due_locked(enc);
    const VkDeviceSize at = VkDeviceSize{next % kSlots} * draw_trail::kArgWords * 4;
    auto* const words = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(g_args.mapped) + at);
    std::fill_n(words, draw_trail::kArgWords, draw_trail::kNotCopied);  // the slot's last user is ten frames back
    if (args.buffer != VK_NULL_HANDLE) {
        const VkBufferCopy c{args.at, at, args.bytes};
        vkCmdCopyBuffer(cb->cmd, args.buffer, g_args.buffer, 1, &c);
    }
    wait_locked(cb->cmd, false);
    VkRenderPassBeginInfo bi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};  // everything is loaded: no clear values
    bi.renderPass = enc->trail_again;
    bi.framebuffer = enc->active_fb;
    bi.renderArea = enc->overlap_area;
    vkCmdBeginRenderPass(cb->cmd, &bi, VK_SUBPASS_CONTENTS_INLINE);
    enc->active_render_pass = enc->trail_again;
    enc->joined = enc->overlapping = false;
    enc->trail_next = next;
}

// Every draw comes by here, its pipeline and arguments chosen, nothing drawn yet.
void before_draw_locked(MlrMTLRenderCommandEncoder* enc) { g_apart ? apart_locked(enc) : before_first_draw_locked(enc); }

// enc_end_encoding, the pass being over.
void pass_ended_locked(MlrMTLRenderCommandEncoder* enc) {
    if (!g_apart || enc->trail_due == 0) return;
    wait_locked(enc->cmd_buf->cmd, true);
    write_due_locked(enc);
    wait_locked(enc->cmd_buf->cmd, false);
}

// The arguments of an indirect draw: as the GPU copied them in front of it, else as they are in memory now.
std::string arguments(const Rec& r) {
    if (r.indirect == 0) return {};
    uint32_t a[draw_trail::kArgWords] = {};
    std::string label;
    const char* when = "now";
    bool ok = false;
    if (g_apart) {
        std::memcpy(a, static_cast<const uint8_t*>(g_args.mapped) + size_t{r.seq % kSlots} * sizeof(a), sizeof(a));
        ok = draw_trail::copied(a);
        when = "as the GPU read them";
    } else {
        ok = read_indirect_draw_args(r.indirect, r.ib_bytes ? 5 : 4, a, &label);
    }
    char s[220];
    if (ok) {
        std::snprintf(s, sizeof(s), "indirect arguments at 0x%llx %s: %s%u %s x %u instances, first %u, %u, %u%s",
                      static_cast<unsigned long long>(r.indirect), when, label.c_str(), a[0], r.ib_bytes ? "indices" : "vertices",
                      a[1], a[2], a[3], r.ib_bytes ? a[4] : 0u, endless_draw(a[0], a[1]) ? " <-- ENDLESS" : "");
    } else {
        std::snprintf(s, sizeof(s), "indirect arguments at 0x%llx: %s", static_cast<unsigned long long>(r.indirect),
                      g_apart ? "the GPU did not come to copy them" : "not readable");
    }
    return s;
}

// g_apart: the GPU is done with a command buffer (its trail_id). A draw whose number did not arrive was not finished: the kernel
// threw the submission away.
struct Stopped {
    bool yes = false;
    uint64_t frame = 0;
    std::string draw;                 // the first such draw
    std::vector<std::string> beside;  // the draws of its pass
};
Stopped where_it_stopped(uint32_t cb) {
    Stopped out;
    if (!g_apart) return out;
    std::lock_guard lock(g_mtx);
    const Span s = g_spans[cb % kSubmits];
    if (s.cb != cb || s.last - s.first >= kSlots) return out;
    const auto* slots = static_cast<const uint32_t*>(g_buf.mapped);
    uint32_t pass = 0;
    for (uint32_t seq = s.first; seq != s.last + 1; ++seq) {
        const Rec& r = (*g_recs)[seq % kSlots];
        if (r.seq != seq || r.cb != cb || __atomic_load_n(&slots[seq % kSlots], __ATOMIC_ACQUIRE) == seq) continue;
        out.yes = true;
        out.frame = r.frame;
        out.draw = r.text;
        pass = r.pass;
        break;
    }
    for (uint32_t seq = s.first; out.yes && seq != s.last + 1; ++seq) {
        const Rec& r = (*g_recs)[seq % kSlots];
        if (r.seq == seq && r.cb == cb && r.pass == pass) out.beside.push_back(r.text);
    }
    return out;
}

// The GPU is lost: where it stopped. Once a run, on the thread that found out.
void dump() {
    if (!g_on) return;
    static std::atomic<bool> s_done{false};
    if (s_done.exchange(true)) return;
    std::string suspect;
    {
        std::lock_guard lock(g_mtx);
        const auto* slots = static_cast<const uint32_t*>(g_buf.mapped);
        std::vector<draw_trail::Mark> all;
        all.reserve(kSlots);
        for (const Rec& r : *g_recs) {
            if (r.seq == 0) continue;
            const Submit& s = g_submits[r.cb % kSubmits];
            all.push_back({s.cb == r.cb ? s.seq : 0, r.pass, r.sub, r.seq,
                           __atomic_load_n(&slots[r.seq % kSlots], __ATOMIC_ACQUIRE) == r.seq});
        }
        const std::vector<draw_trail::Stop> stops = draw_trail::find_stops(all, 5);
        if (stops.empty()) {
            MLR_LOGE(kTag, "Draw trail: every draw submitted is finished (%zu marks): the GPU stopped outside %s", all.size(),
                     g_apart ? "the passes that were taken apart (two colours or more)" : "render passes");
            return;
        }
        const draw_trail::Stop& stop = stops.front();
        MLR_LOGE(kTag, "Draw trail: the GPU stopped in command buffer #%llu: %zu of its %zu marks arrived%s",
                 static_cast<unsigned long long>(stop.marks.front().submit), stop.landed, stop.marks.size(),
                 stop.in_order() ? "" : " (NOT in order: the place below is uncertain)");
        const size_t from = stop.first_open > 6 ? stop.first_open - 6 : 0;
        const size_t to = std::min(stop.marks.size(), stop.first_open + 5);
        for (size_t i = from; i < to; ++i) {
            const Rec& r = (*g_recs)[stop.marks[i].seq % kSlots];
            MLR_LOGE(kTag, "  %s %zu: pass %u (%ux%u) sub %u frame %llu: %s",
                     i == stop.first_open ? "STOPPED IN " : stop.marks[i].landed ? "finished   " : "not reached", i + 1, r.pass,
                     r.w, r.h, r.sub, static_cast<unsigned long long>(r.frame), r.text);
            if (r.indirect) MLR_LOGE(kTag, "      %s", arguments(r).c_str());
            if (i + 1 != stop.first_open && i != stop.first_open) continue;  // the last finished one and the one it stopped in
            if (r.ib_bytes && !r.indirect) {
                MLR_LOGE(kTag, "      index buffer: %s",
                         describe_index_range(r.ib_base, r.ib_off, r.ib_count, r.ib_bytes, r.base_vertex).c_str());
            }
            for (uint32_t b = 0; b < r.n_bufs; ++b) {
                MLR_LOGE(kTag, "      %s buffer(%u): %s", r.bufs[b].fragment ? "fragment" : "vertex", r.bufs[b].slot,
                         describe_draw_buffer(r.bufs[b].base, r.bufs[b].addr).c_str());
            }
        }
        // The kernel's driver may have gone on with the next submissions after it: do they stop in the same draw?
        for (size_t k = 1; k < stops.size(); ++k) {
            const draw_trail::Stop& next = stops[k];
            const Rec& r = (*g_recs)[next.marks[next.first_open].seq % kSlots];
            MLR_LOGE(kTag, "  later command buffer #%llu: %s, %zu of %zu marks: pass %u (%ux%u) frame %llu: %s%s%s",
                     static_cast<unsigned long long>(next.marks.front().submit),
                     next.landed ? "stopped too" : "stopped before its first mark, or never begun", next.landed, next.marks.size(),
                     r.pass, r.w, r.h, static_cast<unsigned long long>(r.frame), r.text, r.indirect ? "; " : "",
                     arguments(r).c_str());
        }
        suspect = (*g_recs)[stop.marks[stop.first_open].seq % kSlots].text;
    }
    // Its shaders into the dump folder; its pipeline first in the list the next start logs the driver's code of.
    for (const std::string& tok : breadcrumb_shader_tokens(suspect)) {
        for (const char* stage : {"vs:", "fs:"}) {
            const std::string tag = breadcrumb_stage_tag(tok, stage);
            if (!tag.empty()) dump_shader_by_tag(tag, "the draw the GPU stopped in (draw trail)");
        }
    }
    std::lock_guard tlock(g_trace_mtx);
    g_lost_suspect_trace = suspect + "\n" + g_lost_suspect_trace;
}
}  // namespace trail
