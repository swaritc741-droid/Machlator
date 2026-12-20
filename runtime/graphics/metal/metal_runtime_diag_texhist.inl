// --- Texture write history (diagnostic a game profile turns on, 2026-12-07, Palworld) -----------------------------------
// Which path wrote each mip level of an image and when: replaceRegion (R), copyFromBuffer:...toTexture: (B),
// copyFromTexture (T, with the source texture and level), generateMipmaps (G), a render pass attachment (P). Kept per
// VkImage (views write into their parent's levels: the level is the image's, view_base_mip included), reset when a
// texture creates the image, at most kMaxImages images. Printed as "TEXHIST" lines next to the TEXDUMP of a texture
// (tex_dump in metal_runtime_frame_probe.inl). Off unless set_diag_schedule asks for it: then every write path takes
// one mutex and a hash lookup.
// --- Readback trace (diagnostic, 2026-12-16, Death Stranding's terrain blinking) ---------------------------------------
// The first R32Float texture a game reads back to the CPU (a depth pyramid it culls with) is watched: three times, 10 s,
// 40 s and 70 s after the first readback, every render pass (attachments, level, load / store, pipelines, draws),
// compute dispatch (kernel, groups), blit and write into the watched image of the frame before the readback is logged
// as "RBT" lines. Death Stranding read back only zeros from it (0.4.30 log 214303) and no pass of the frame probe wrote it.
// Off until the first such readback, and between the windows: then each hook costs one relaxed atomic load.
namespace rb_trace {
std::atomic<uint64_t> g_img{0};             // the watched VkImage
uint32_t g_img_w = 0, g_img_h = 0, g_img_levels = 0;  // its size (under g_mtx)
std::atomic<uint64_t> g_rec_from{~0ull};    // recording from this present number on
std::mutex g_mtx;                           // a leaf
uint64_t g_dump_frame = 0;
int g_dumps_left = 3;
std::vector<std::pair<uint64_t, std::string>> g_ring;
std::unordered_map<const void*, std::string> g_pass;  // render encoder -> its line so far

inline uint64_t frame() { return g_present_count.load(std::memory_order_relaxed); }
inline bool on() { return frame() >= g_rec_from.load(std::memory_order_relaxed); }
std::atomic<bool> g_first_window{true};
inline bool first_window() { return on() && g_first_window.load(std::memory_order_relaxed); }
inline bool watched(VkImage img) {
    const uint64_t w = g_img.load(std::memory_order_relaxed);
    return w != 0 && w == reinterpret_cast<uint64_t>(img);
}
void add_locked(std::string s) {
    if (g_ring.size() >= 1500) g_ring.erase(g_ring.begin(), g_ring.begin() + 300);
    g_ring.emplace_back(frame(), std::move(s));
}
void add(std::string s) {
    std::lock_guard l(g_mtx);
    add_locked(std::move(s));
}
// What a kernel reads through the shader converter's top-level argument buffer (buffer 16): the resource table it
// points to (entries of {gpu address, resource id, metadata}) and the first 32 words of the constant buffer in entry 0,
// as the CPU sees them at the moment of the call. Texture ids match the "Level view" lines.
std::string describe_args(uint64_t ab) {
    char h[64];
    std::snprintf(h, sizeof(h), "ab16=0x%llx", static_cast<unsigned long long>(ab));
    std::string s = h;
    uint64_t table = 0;
    if (!ab || !read_gpu_qword(ab, table)) return s + " (not readable)";
    std::snprintf(h, sizeof(h), " table=0x%llx:", static_cast<unsigned long long>(table));
    s += h;
    uint64_t q[12] = {};
    for (int i = 0; i < 12; ++i) {
        if (!read_gpu_qword(table + 8ull * i, q[i])) { s += " (unreadable)"; break; }
        std::snprintf(h, sizeof(h), "%s%llx", (i % 3) == 0 ? " | " : " ", static_cast<unsigned long long>(q[i]));
        s += h;
    }
    // Which buffer each entry's address lies in (base, size, offset): an address inside a buffer as large as a whole
    // placement heap (64 / 128 MiB) would be heap base + offset, i.e. the game relies on placed resources sharing
    // the heap's memory, which the runtime does not give them (one allocation per placed resource).
    s += " || in:";
    for (int e = 0; e < 4; ++e) {
        const uint64_t a = q[e * 3];
        if (!a) continue;
        std::lock_guard bl(g_buf_range_mtx);
        auto it = g_buf_ranges.upper_bound(a);
        if (it == g_buf_ranges.begin()) { s += " e" + std::to_string(e) + ":none"; continue; }
        --it;
        if (a >= it->first + it->second.size) { s += " e" + std::to_string(e) + ":none"; continue; }
        std::snprintf(h, sizeof(h), " e%d:0x%llx(%llu KiB)+0x%llx", e, static_cast<unsigned long long>(it->first),
                      static_cast<unsigned long long>(it->second.size >> 10), static_cast<unsigned long long>(a - it->first));
        s += h;
    }
    // The bindless slot of each texture id in the table (SlotDiag): state (1 live, 2 released, 3 reset), registrations
    // of the slot, the bindings it was last written to (+1), frames it went live / was released, size and levels. A
    // slot of a live view that reads 3 (reset) or whose size is not the view's would explain reads of 0 and lost writes.
    s += " || slots:";
    for (int e = 0; e < 4; ++e) {
        const uint64_t id = q[e * 3 + 1];
        if (id < 0x10000001ULL || id >= 0x20000001ULL) continue;
        std::lock_guard dl(g_bindless_mtx);
        const SlotDiag* d = slot_diag_locked(id);
        if (!d) continue;
        std::snprintf(h, sizeof(h), " e%d:st%u g%u b%u/%u live f%llu rel f%llu %ux%u m%u", e, d->state, d->generation,
                      d->sampled_binding, d->storage_binding, static_cast<unsigned long long>(d->live_frame),
                      static_cast<unsigned long long>(d->released_frame), d->w, d->h, d->mips);
        s += h;
    }
    uint32_t cb[32] = {};
    if (!q[0] || !read_indirect_draw_args(q[0], 32, cb, nullptr)) return s + " || cb0 unreadable";
    s += " || cb0:";
    for (int i = 0; i < 32; ++i) {
        float f;
        std::memcpy(&f, &cb[i], 4);
        std::snprintf(h, sizeof(h), " [%d]%x/%g", i * 4, cb[i], static_cast<double>(f));
        s += h;
    }
    return s;
}
// The same read again when the command buffer is committed and when it has completed (the game may write the argument
// buffers after encoding: 0.4.33 log 225619 showed unrelated tables at encode time). First traced frame only, 48 at most.
struct PendingArgs {
    const void* cb;
    std::string tag;
    uint64_t ab;
    uint64_t frame;
};
std::vector<PendingArgs> g_pending;
uint32_t g_pending_taken = 0;
// Kernels whose table (read at commit) holds a view of the watched image: after their dispatches the post-dispatch
// snapshot copies the image (post_after_dispatch). Filled in the first traced window, under g_mtx.
std::unordered_set<std::string> g_level_kernels;
std::atomic<bool> g_any_level_kernel{false};
// Other mip chains (0.4.41 log 010348, the owner: "maybe one more level is skipped"): besides the watched pyramid the
// frame builds an R16Float 416x256 chain (6 levels), 208x117 chains (5 levels) and a 640x360 one (7 levels) with
// compute kernels, level by level. Every multi-level image in GENERAL (storage) that a traced kernel's table names is
// copied whole after that kernel's dispatches (chain_after_dispatch); per level the texels with any non-zero byte are
// logged ("MIPCHAIN" lines). A level that stays empty while the one before it is filled is a skipped level.
struct Chain {
    uint64_t img = 0, id = 0;
    uint32_t w = 0, h = 0, levels = 0, bpp = 0;
    int fmt = 0;
};
constexpr size_t kMaxChains = 8;
std::vector<Chain> g_chains;                                            // under g_mtx
std::unordered_map<std::string, std::vector<size_t>> g_chain_kernels;   // kernel tag -> indices into g_chains
uint32_t chain_bpp(int fmt) {
    switch (fmt) {
        case VK_FORMAT_R8_UNORM: case VK_FORMAT_R8_UINT: return 1;
        case VK_FORMAT_R16_SFLOAT: case VK_FORMAT_R16_UNORM: case VK_FORMAT_R16_UINT: case VK_FORMAT_R8G8_UNORM: return 2;
        case VK_FORMAT_R32_SFLOAT: case VK_FORMAT_R32_UINT: case VK_FORMAT_R16G16_SFLOAT: case VK_FORMAT_R16G16_UNORM:
        case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return 4;
        case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R32G32_SFLOAT: case VK_FORMAT_R32G32_UINT: return 8;
        case VK_FORMAT_R32G32B32A32_SFLOAT: case VK_FORMAT_R32G32B32A32_UINT: return 16;
        default: return 0;
    }
}
// g_mtx is a leaf: the table's textures are looked up first, then g_mtx is taken.
void note_chains(const std::string& tag, uint64_t table) {
    Chain found[4];
    int nfound = 0;
    for (int e = 0; e < 4; ++e) {
        uint64_t id = 0;
        if (!read_gpu_qword(table + 24ull * e + 8, id) || id < 0x10000001ULL || id >= 0x20000001ULL) continue;
        Chain c;
        {
            std::lock_guard dl(g_bindless_mtx);
            const SlotDiag* d = slot_diag_locked(id);
            if (!d || d->state != 1 || !d->obj || d->obj->vk_img.image == VK_NULL_HANDLE) continue;
            const MlrMTLTexture* t = d->obj;
            if (t->vk_img.mip_levels < 2 || tex_home_layout(t) != VK_IMAGE_LAYOUT_GENERAL || t->vk_img.array_layers != 1 ||
                t->vk_img.depth != 1)
                continue;
            c.img = reinterpret_cast<uint64_t>(t->vk_img.image);
            c.id = t->gpu_id;
            c.w = t->vk_img.width;
            c.h = t->vk_img.height;
            c.levels = std::min(t->vk_img.mip_levels, 8u);
            c.fmt = static_cast<int>(t->vk_img.format);
            c.bpp = chain_bpp(c.fmt);
        }
        if (c.img == g_img.load(std::memory_order_relaxed) || c.bpp == 0 || c.w * c.h * c.bpp > (2u << 20)) continue;
        found[nfound++] = c;
    }
    if (nfound == 0) return;
    std::lock_guard l(g_mtx);
    for (int f = 0; f < nfound; ++f) {
        const Chain& c = found[f];
        size_t idx = g_chains.size();
        for (size_t i = 0; i < g_chains.size(); ++i) {
            if (g_chains[i].img == c.img) idx = i;
        }
        if (idx == g_chains.size()) {
            if (g_chains.size() >= kMaxChains) continue;
            g_chains.push_back(c);
            MLR_LOGI(kTag, "Mip chain %zu: texture id=0x%llx %ux%u, %u levels, VkFormat %d (%u bytes a texel), first "
                     "named by %s", idx, static_cast<unsigned long long>(c.id), c.w, c.h, c.levels, c.fmt, c.bpp,
                     tag.c_str());
        }
        auto& v = g_chain_kernels[tag];
        if (std::find(v.begin(), v.end(), idx) == v.end()) v.push_back(idx);
        g_any_level_kernel.store(true, std::memory_order_relaxed);
    }
}
void note_level_kernel(const std::string& tag, uint64_t ab) {
    const uint64_t img = g_img.load(std::memory_order_relaxed);
    uint64_t table = 0;
    if (!img || !ab || !read_gpu_qword(ab, table)) return;
    note_chains(tag, table);
    bool uses = false;
    for (int e = 0; e < 4 && !uses; ++e) {
        uint64_t id = 0;
        if (!read_gpu_qword(table + 24ull * e + 8, id) || id < 0x10000001ULL || id >= 0x20000001ULL) continue;
        std::lock_guard dl(g_bindless_mtx);
        const SlotDiag* d = slot_diag_locked(id);
        uses = d && d->state == 1 && d->obj && reinterpret_cast<uint64_t>(d->obj->vk_img.image) == img;
    }
    if (!uses) return;
    std::lock_guard l(g_mtx);
    if (g_level_kernels.insert(tag).second) {
        MLR_LOGI(kTag, "Readback trace: %s writes or reads the watched image (post-dispatch snapshots follow it)",
                 tag.c_str());
        g_any_level_kernel.store(true, std::memory_order_relaxed);
    }
}
std::atomic<bool> g_any_pending{false};
void note_args(const void* cb, std::string tag, uint64_t ab) {
    std::lock_guard l(g_mtx);
    if (g_pending_taken >= 48) return;
    ++g_pending_taken;
    g_pending.push_back({cb, std::move(tag), ab, frame()});
    g_any_pending.store(true, std::memory_order_relaxed);
}
// `done`: completion (the entries go); otherwise commit.
void resolve_args(const void* cb, bool done) {
    if (!g_any_pending.load(std::memory_order_relaxed)) return;
    std::vector<PendingArgs> mine;
    {
        std::lock_guard l(g_mtx);
        for (auto it = g_pending.begin(); it != g_pending.end();) {
            if (it->cb == cb) {
                mine.push_back(*it);
                if (done) { it = g_pending.erase(it); continue; }
            }
            ++it;
        }
        if (g_pending.empty() && g_pending_taken >= 48) g_any_pending.store(false, std::memory_order_relaxed);
    }
    for (const auto& p : mine) {
        MLR_LOGI(kTag, "RBT args at %s (encoded f%llu, now f%llu) cb=%p %s %s", done ? "completion" : "commit",
                 static_cast<unsigned long long>(p.frame), static_cast<unsigned long long>(frame()), cb, p.tag.c_str(),
                 describe_args(p.ab).c_str());
        if (!done) note_level_kernel(p.tag, p.ab);
    }
}
void pass_begin(const void* enc, std::string desc) {
    std::lock_guard l(g_mtx);
    if (g_pass.size() < 1024) g_pass[enc] = std::move(desc);
}
void pass_pso(const void* enc, std::string_view tag) {
    std::lock_guard l(g_mtx);
    auto it = g_pass.find(enc);
    if (it == g_pass.end() || it->second.size() > 900 || it->second.find(tag) != std::string::npos) return;
    it->second.push_back(' ');
    it->second.append(tag);
}
void pass_end(const void* enc, uint32_t draws) {
    std::lock_guard l(g_mtx);
    auto it = g_pass.find(enc);
    if (it == g_pass.end()) return;
    std::string s = std::move(it->second);
    g_pass.erase(it);
    s += " | draws " + std::to_string(draws);
    add_locked(std::move(s));
}
const char* path_name(uint8_t path) {
    switch (path) {
        case 1: return "replaceRegion";
        case 2: return "copy from a buffer";
        case 4: return "copy from a texture";
        case 8: return "generateMipmaps";
        case 16: return "render pass attachment";
        default: return "?";
    }
}
// A write into `img` (tex_hist::note's paths).
void on_write(VkImage img, uint32_t mip, uint8_t path, uint32_t src_id, uint32_t src_mip) {
    if (!on() || !watched(img)) return;
    char b[200];
    std::snprintf(b, sizeof(b), "W watched image level %u written by %s (source id=0x%x level %u)", mip, path_name(path),
                  src_id, src_mip);
    add(b);
}
// GPU snapshot of every level of the watched image, recorded next to one of the game's readbacks (the image is in
// TRANSFER_SRC there) about every 300 frames, 40 times at most, also while the game is paused; logged at completion.
// The game reads back levels 2-6 only: this shows whether level 0 (written by the first kernel) holds anything.
// 0.4.34 log 230820: the pyramid kernels' tables and constants are right at commit, yet every readback is zero.
vk::VkAllocatedBuffer g_snap_buf{};
bool g_snap_failed = false;
const void* g_snap_cb = nullptr;  // command buffer the snapshot is in, until it completes
uint64_t g_snap_frame = 0, g_snap_next = 0;
uint32_t g_snap_count = 0, g_snap_w = 0, g_snap_h = 0, g_snap_levels = 0;
std::atomic<bool> g_snap_pending{false};
// Caller holds the command buffer's recording lock; the image is in TRANSFER_SRC_OPTIMAL.
void snap_record(VkCommandBuffer cmd, const MlrMTLTexture* src, const void* cb) {
    if (!src || g_img.load(std::memory_order_relaxed) != reinterpret_cast<uint64_t>(src->vk_img.image)) return;
    const uint64_t f = frame();
    std::lock_guard l(g_mtx);
    if (g_snap_failed || g_snap_cb || g_snap_count >= 40 || f < g_snap_next) return;
    const uint32_t w = src->vk_img.width, h = src->vk_img.height, levels = std::min(src->vk_img.mip_levels, 8u);
    VkDeviceSize need = 0;
    for (uint32_t k = 0; k < levels; ++k) need += 4ull * std::max(1u, w >> k) * std::max(1u, h >> k);
    if (need > (1u << 20)) return;
    if (g_snap_buf.buffer == VK_NULL_HANDLE) {
        if (!g_vk->create_buffer(1u << 20, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, g_snap_buf) ||
            !g_snap_buf.mapped) {
            g_snap_failed = true;
            MLR_LOGW(kTag, "Readback trace: snapshot buffer allocation failed");
            return;
        }
    }
    VkBufferImageCopy bic[8]{};
    VkDeviceSize off = 0;
    for (uint32_t k = 0; k < levels; ++k) {
        bic[k].bufferOffset = off;
        bic[k].imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, k, 0, 1};
        bic[k].imageExtent = {std::max(1u, w >> k), std::max(1u, h >> k), 1};
        off += 4ull * bic[k].imageExtent.width * bic[k].imageExtent.height;
    }
    vkCmdCopyImageToBuffer(cmd, src->vk_img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_snap_buf.buffer, levels, bic);
    g_snap_cb = cb;
    g_snap_frame = f;
    g_snap_next = f + 300;
    g_snap_w = w;
    g_snap_h = h;
    g_snap_levels = levels;
    ++g_snap_count;
    g_snap_pending.store(true, std::memory_order_relaxed);
}
// A command buffer dropped uncommitted: its snapshot never happens.
void snap_forget(const void* cb) {
    if (!g_snap_pending.load(std::memory_order_relaxed)) return;
    std::lock_guard l(g_mtx);
    if (g_snap_cb != cb) return;
    g_snap_cb = nullptr;
    g_snap_pending.store(false, std::memory_order_relaxed);
}
// Completion of command buffer `cb`: logs the snapshot it carried.
void snap_complete(const void* cb) {
    if (!g_snap_pending.load(std::memory_order_relaxed)) return;
    std::lock_guard l(g_mtx);
    if (g_snap_cb != cb) return;
    g_snap_cb = nullptr;
    g_snap_pending.store(false, std::memory_order_relaxed);
    const auto* p = static_cast<const float*>(g_snap_buf.mapped);
    size_t off = 0;
    for (uint32_t k = 0; k < g_snap_levels; ++k) {
        const uint32_t lw = std::max(1u, g_snap_w >> k), lh = std::max(1u, g_snap_h >> k);
        const size_t n = static_cast<size_t>(lw) * lh;
        float mn = 0, mx = 0;
        size_t zeros = 0, nans = 0, negs = 0, infs = 0;
        bool first = true;
        for (size_t i = 0; i < n; ++i) {
            const float v = p[off + i];
            if (std::isnan(v)) { ++nans; continue; }
            if (std::isinf(v)) ++infs;
            if (v == 0.0f) ++zeros;
            if (std::signbit(v) && v != 0.0f) ++negs;
            if (first) { mn = mx = v; first = false; }
            mn = std::min(mn, v);
            mx = std::max(mx, v);
        }
        char row[160] = "";
        size_t used = 0;
        for (uint32_t j = 0; j < 8 && used < sizeof(row); ++j) {
            const uint32_t x = (lw * (2 * j + 1)) / 16;
            used += std::snprintf(row + used, sizeof(row) - used, " %g", static_cast<double>(p[off + (lh / 2) * lw + x]));
        }
        MLR_LOGI(kTag, "RBT snapshot f%llu (logged at f%llu) level %u %ux%u: min %g max %g, zeros %zu, negative %zu, NaN %zu, "
                 "inf %zu of %zu | middle row:%s", static_cast<unsigned long long>(g_snap_frame),
                 static_cast<unsigned long long>(frame()), k, lw, lh, static_cast<double>(mn), static_cast<double>(mx),
                 zeros, negs, nans, infs, n, row);
        off += n;
    }
}
// Post-dispatch snapshots (0.4.36 log 234025: level 0 of the pyramid is right, levels 1-6 stay zero with compression
// off too, and the second kernel's tables, constants, grid and translation are right): every level of the watched
// image copied right after each dispatch of a kernel that uses it (g_level_kernels), up to kPostMax dispatches of one
// command buffer, about every 300 frames, 20 times. Shows whether the second kernel's writes land at all, or land and
// are gone by the game's readback. The image is in GENERAL while kernels use it (storage home layout).
constexpr uint32_t kPostMax = 12;
vk::VkAllocatedBuffer g_post_buf{};
bool g_post_failed = false;
const void* g_post_cb = nullptr;
uint64_t g_post_frame = 0, g_post_next = 0;
uint32_t g_post_count = 0, g_post_n = 0;
VkDeviceSize g_post_stride = 0;
std::string g_post_tags[kPostMax];
std::atomic<bool> g_post_pending{false};
// Mip chain snapshots (see Chain): every level of each chain a kernel names, copied right after its dispatches, up to
// kChainMax copies in one command buffer, about every 300 frames, 12 times.
constexpr uint32_t kChainMax = 24;
constexpr VkDeviceSize kChainBuf = 16u << 20;
vk::VkAllocatedBuffer g_chain_buf{};
bool g_chain_failed = false;
const void* g_chain_cb = nullptr;
uint64_t g_chain_frame = 0, g_chain_next = 0;
uint32_t g_chain_count = 0, g_chain_n = 0;
VkDeviceSize g_chain_used = 0;
struct ChainCopy {
    std::string tag;
    size_t chain = 0;
    VkDeviceSize off = 0;
};
ChainCopy g_chain_copies[kChainMax];
std::atomic<bool> g_chain_pending{false};
void chain_after_dispatch(VkCommandBuffer cmd, const void* cb, const std::string& tag) {
    const uint64_t f = frame();
    std::lock_guard l(g_mtx);
    auto kit = g_chain_kernels.find(tag);
    if (kit == g_chain_kernels.end() || g_chain_failed || g_chain_count >= 12) return;
    if (g_chain_cb == nullptr) {
        if (f < g_chain_next || g_chain_pending.load(std::memory_order_relaxed)) return;
        g_chain_cb = cb;
        g_chain_frame = f;
        g_chain_n = 0;
        g_chain_used = 0;
    } else if (g_chain_cb != cb) {
        return;
    }
    if (g_chain_buf.buffer == VK_NULL_HANDLE) {
        if (!g_vk->create_buffer(kChainBuf, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, g_chain_buf) ||
            !g_chain_buf.mapped) {
            g_chain_failed = true;
            g_chain_cb = nullptr;
            MLR_LOGW(kTag, "Mip chain snapshot buffer allocation failed");
            return;
        }
    }
    bool any = false;
    for (const size_t ci : kit->second) {
        if (g_chain_n >= kChainMax) break;
        const Chain& c = g_chains[ci];
        VkDeviceSize need = 0;
        for (uint32_t k = 0; k < c.levels; ++k) need += VkDeviceSize(c.bpp) * std::max(1u, c.w >> k) * std::max(1u, c.h >> k);
        need = (need + 255) & ~VkDeviceSize(255);
        if (g_chain_used + need > kChainBuf) break;
        if (!any) {
            VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0,
                                 nullptr, 0, nullptr);
            any = true;
        }
        VkBufferImageCopy bic[8]{};
        VkDeviceSize off = g_chain_used;
        for (uint32_t k = 0; k < c.levels; ++k) {
            bic[k].bufferOffset = off;
            bic[k].imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, k, 0, 1};
            bic[k].imageExtent = {std::max(1u, c.w >> k), std::max(1u, c.h >> k), 1};
            off += VkDeviceSize(c.bpp) * bic[k].imageExtent.width * bic[k].imageExtent.height;
        }
        vkCmdCopyImageToBuffer(cmd, reinterpret_cast<VkImage>(c.img), VK_IMAGE_LAYOUT_GENERAL, g_chain_buf.buffer, c.levels,
                               bic);
        g_chain_copies[g_chain_n] = {tag, ci, g_chain_used};
        ++g_chain_n;
        g_chain_used += need;
    }
    if (!any) return;
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, nullptr, 0,
                         nullptr);
    g_chain_pending.store(true, std::memory_order_relaxed);
}
void chain_forget(const void* cb) {
    if (!g_chain_pending.load(std::memory_order_relaxed)) return;
    std::lock_guard l(g_mtx);
    if (g_chain_cb != cb) return;
    g_chain_cb = nullptr;
    g_chain_pending.store(false, std::memory_order_relaxed);
}
float chain_half(uint16_t h) {
    const uint32_t s = (h >> 15) & 1, e = (h >> 10) & 0x1F, m = h & 0x3FF;
    float v = e == 0 ? std::ldexp(static_cast<float>(m), -24) : e == 31 ? INFINITY : std::ldexp(static_cast<float>(m | 0x400), static_cast<int>(e) - 25);
    return s ? -v : v;
}
// Completion: one line per copy, per level the texels with any non-zero byte; for R16Float / R32Float the largest value.
void chain_complete(const void* cb) {
    if (!g_chain_pending.load(std::memory_order_relaxed)) return;
    std::lock_guard l(g_mtx);
    if (g_chain_cb != cb) return;
    g_chain_cb = nullptr;
    g_chain_pending.store(false, std::memory_order_relaxed);
    g_chain_next = g_chain_frame + 300;
    ++g_chain_count;
    for (uint32_t i = 0; i < g_chain_n; ++i) {
        const ChainCopy& cc = g_chain_copies[i];
        const Chain& c = g_chains[cc.chain];
        const uint8_t* p = static_cast<const uint8_t*>(g_chain_buf.mapped) + cc.off;
        std::string s;
        for (uint32_t k = 0; k < c.levels; ++k) {
            const size_t n = static_cast<size_t>(std::max(1u, c.w >> k)) * std::max(1u, c.h >> k);
            size_t nz = 0;
            float mx = 0;
            for (size_t j = 0; j < n; ++j) {
                const uint8_t* t = p + j * c.bpp;
                bool z = true;
                for (uint32_t b = 0; b < c.bpp; ++b) z = z && t[b] == 0;
                if (!z) ++nz;
                if (c.fmt == VK_FORMAT_R32_SFLOAT) {
                    float v;
                    std::memcpy(&v, t, 4);
                    if (v > mx) mx = v;
                } else if (c.fmt == VK_FORMAT_R16_SFLOAT || c.fmt == VK_FORMAT_R16G16_SFLOAT ||
                           c.fmt == VK_FORMAT_R16G16B16A16_SFLOAT) {
                    uint16_t h;
                    std::memcpy(&h, t, 2);
                    const float v = chain_half(h);
                    if (v > mx) mx = v;
                }
            }
            char b[80];
            std::snprintf(b, sizeof(b), " L%u %zu/%zu max %g", k, nz, n, static_cast<double>(mx));
            s += b;
            p += n * c.bpp;
        }
        MLR_LOGI(kTag, "MIPCHAIN after dispatch %u of f%llu (%s): chain %zu (id=0x%llx %ux%u fmt %d) non-zero texels per "
                 "level:%s", i, static_cast<unsigned long long>(g_chain_frame), cc.tag.c_str(), cc.chain,
                 static_cast<unsigned long long>(c.id), c.w, c.h, c.fmt, s.c_str());
    }
}
// Caller holds the command buffer's recording lock, outside a render pass (compute encoder), right after the dispatch.
void post_after_dispatch(VkCommandBuffer cmd, const void* cb, const std::string& tag) {
    if (!g_any_level_kernel.load(std::memory_order_relaxed)) return;
    chain_after_dispatch(cmd, cb, tag);
    const uint64_t img = g_img.load(std::memory_order_relaxed);
    const uint64_t f = frame();
    std::lock_guard l(g_mtx);
    if (!img || g_post_failed || g_post_count >= 20 || !g_level_kernels.count(tag)) return;
    if (g_post_cb == nullptr) {
        if (f < g_post_next || g_post_pending.load(std::memory_order_relaxed)) return;
        g_post_cb = cb;
        g_post_frame = f;
        g_post_n = 0;
    } else if (g_post_cb != cb || g_post_n >= kPostMax) {
        return;
    }
    const uint32_t w = g_img_w, h = g_img_h, levels = g_img_levels;
    VkDeviceSize need = 0;
    for (uint32_t k = 0; k < levels; ++k) need += 4ull * std::max(1u, w >> k) * std::max(1u, h >> k);
    need = (need + 255) & ~VkDeviceSize(255);
    if (need == 0 || need * kPostMax > (4u << 20)) { g_post_failed = true; return; }
    if (g_post_buf.buffer == VK_NULL_HANDLE) {
        if (!g_vk->create_buffer(4u << 20, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, g_post_buf) ||
            !g_post_buf.mapped) {
            g_post_failed = true;
            MLR_LOGW(kTag, "Readback trace: post-dispatch snapshot buffer allocation failed");
            return;
        }
    }
    g_post_stride = need;
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr,
                         0, nullptr);
    VkBufferImageCopy bic[8]{};
    VkDeviceSize off = need * g_post_n;
    for (uint32_t k = 0; k < levels; ++k) {
        bic[k].bufferOffset = off;
        bic[k].imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, k, 0, 1};
        bic[k].imageExtent = {std::max(1u, w >> k), std::max(1u, h >> k), 1};
        off += 4ull * bic[k].imageExtent.width * bic[k].imageExtent.height;
    }
    vkCmdCopyImageToBuffer(cmd, reinterpret_cast<VkImage>(img), VK_IMAGE_LAYOUT_GENERAL, g_post_buf.buffer, levels, bic);
    // 0.4.37 log 235510: levels 1-6 are zero right after every dispatch of the second kernel. Zero is both "nothing
    // written" and "wrote 0 because its reads of the level before gave 0". After the first copied dispatch, levels
    // 1.. are filled with 12345: what the next kernel leaves there tells the two apart (12345 = writes lost, 0 = writes
    // land but carry what the reads gave). Only in the snapshot frames (one frame in 300).
    if (g_post_n == 0 && levels > 1) {
        mb.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        mb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr,
                             0, nullptr);
        VkClearColorValue cv{};
        cv.float32[0] = cv.float32[1] = cv.float32[2] = cv.float32[3] = 12345.0f;
        const VkImageSubresourceRange rr{VK_IMAGE_ASPECT_COLOR_BIT, 1, levels - 1, 0, 1};
        vkCmdClearColorImage(cmd, reinterpret_cast<VkImage>(img), VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &rr);
        mb.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    } else {
        mb.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    }
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, nullptr,
                         0, nullptr);
    g_post_tags[g_post_n] = tag;
    ++g_post_n;
    g_post_pending.store(true, std::memory_order_relaxed);
}
void post_forget(const void* cb) {
    chain_forget(cb);
    if (!g_post_pending.load(std::memory_order_relaxed)) return;
    std::lock_guard l(g_mtx);
    if (g_post_cb != cb) return;
    g_post_cb = nullptr;
    g_post_pending.store(false, std::memory_order_relaxed);
}
// Completion: one line per copied dispatch, per level the non-zero texel count and the largest value.
void post_complete(const void* cb) {
    chain_complete(cb);
    if (!g_post_pending.load(std::memory_order_relaxed)) return;
    std::lock_guard l(g_mtx);
    if (g_post_cb != cb) return;
    g_post_cb = nullptr;
    g_post_pending.store(false, std::memory_order_relaxed);
    g_post_next = g_post_frame + 300;
    ++g_post_count;
    for (uint32_t i = 0; i < g_post_n; ++i) {
        const auto* p = reinterpret_cast<const float*>(static_cast<const uint8_t*>(g_post_buf.mapped) + g_post_stride * i);
        std::string s;
        size_t off = 0;
        for (uint32_t k = 0; k < g_img_levels; ++k) {
            const size_t n = static_cast<size_t>(std::max(1u, g_img_w >> k)) * std::max(1u, g_img_h >> k);
            size_t nz = 0, mark = 0;
            float mx = 0;
            for (size_t j = 0; j < n; ++j) {
                const float v = p[off + j];
                if (v == 12345.0f) { ++mark; continue; }
                if (v != 0.0f) ++nz;
                if (v > mx) mx = v;
            }
            char b[80];
            std::snprintf(b, sizeof(b), " L%u %zu/%zu max %g mark %zu", k, nz, n, static_cast<double>(mx), mark);
            s += b;
            off += n;
        }
        MLR_LOGI(kTag, "RBT after dispatch %u of f%llu (%s): non-zero texels per level:%s", i,
                 static_cast<unsigned long long>(g_post_frame), g_post_tags[i].c_str(), s.c_str());
    }
}
// Every readback (copyFromTexture:...toBuffer:): `fmt` the source's VkFormat, `level` the image's level.
void on_readback(const MlrMTLTexture* src, int fmt, uint32_t level, const void* cb) {
    if (!src || src->vk_img.image == VK_NULL_HANDLE) return;
    const uint64_t img = reinterpret_cast<uint64_t>(src->vk_img.image);
    const uint64_t f = frame();
    if (g_img.load(std::memory_order_relaxed) == 0) {
        if (fmt != VK_FORMAT_R32_SFLOAT) return;
        uint64_t expect = 0;
        if (!g_img.compare_exchange_strong(expect, img)) return;
        std::lock_guard l(g_mtx);
        g_img_w = src->vk_img.width;
        g_img_h = src->vk_img.height;
        g_img_levels = std::min(src->vk_img.mip_levels, 8u);
        g_dump_frame = f + 600;
        g_rec_from.store(g_dump_frame - 1, std::memory_order_relaxed);
        MLR_LOGI(kTag, "Readback trace: watching image %p (texture id=0x%llx %ux%u, %u levels, R32Float read back to the "
                 "CPU; usage 0x%llx, storage %d, view of levels %u+%u, home layout %d); every pass of a frame is logged "
                 "(RBT lines) from frame %llu on, three times 30 s apart",
                 reinterpret_cast<void*>(img), static_cast<unsigned long long>(src->gpu_id), src->vk_img.width,
                 src->vk_img.height, src->vk_img.mip_levels, static_cast<unsigned long long>(src->usage),
                 src->storage ? 1 : 0, src->view_base_mip, src->view_levels, static_cast<int>(tex_home_layout(src)),
                 static_cast<unsigned long long>(g_dump_frame));
        return;
    }
    if (img != g_img.load(std::memory_order_relaxed) || !on()) return;
    std::lock_guard l(g_mtx);
    char b[160];
    std::snprintf(b, sizeof(b), "B readback of the watched image level %u (command buffer %p)", level, cb);
    add_locked(b);
    if (f < g_dump_frame || level != 2) return;
    MLR_LOGI(kTag, "Readback trace at frame %llu: %zu entries (R render pass: attachments id fmt WxH level load/store, "
             "pipelines, draws | C compute dispatch | B blit | W write into the watched image, *W* = an attachment is it)",
             static_cast<unsigned long long>(f), g_ring.size());
    for (const auto& e : g_ring) MLR_LOGI(kTag, "RBT f%llu %s", static_cast<unsigned long long>(e.first), e.second.c_str());
    g_ring.clear();
    g_first_window.store(false, std::memory_order_relaxed);
    if (--g_dumps_left > 0) {
        g_dump_frame = f + 1800;
        g_rec_from.store(g_dump_frame - 1, std::memory_order_relaxed);
    } else {
        g_rec_from.store(~0ull, std::memory_order_relaxed);
        g_pass.clear();
    }
}
}  // namespace rb_trace

namespace tex_hist {
constexpr uint8_t kReplace = 1, kBuffer = 2, kTexCopy = 4, kMipGen = 8, kRender = 16;
constexpr uint32_t kLevels = 16;
constexpr size_t kMaxImages = 16384;  // ~6 MiB of history

struct Level {
    uint8_t paths = 0, last = 0, src_mip = 0xFF;
    uint32_t n = 0, first = 0, last_frame = 0, src_id = 0;
    // The source level's own history when the last copy read it: 0 no history of the source image, 1 its image was
    // created while the history was on, 2 it existed before. src_n 0 with src_state 1: never written.
    uint8_t src_state = 0, src_paths = 0;
    uint32_t src_n = 0, src_born = 0;
};
struct Image {
    uint32_t id = 0, born = 0, mips = 0, w = 0, h = 0, views = 0;
    bool seen_create = false;  // false: the image existed before the history was turned on
    Level lv[kLevels];
};

std::atomic<bool> g_on{false};
std::mutex g_mtx;  // a leaf
std::unordered_map<uint64_t, Image> g_imgs;
uint64_t g_untracked = 0;  // writes into images past kMaxImages

inline bool on() { return g_on.load(std::memory_order_relaxed); }
inline uint64_t key_of(VkImage img) { return reinterpret_cast<uint64_t>(img); }
inline uint32_t frame_now() { return static_cast<uint32_t>(g_present_count.load(std::memory_order_relaxed)); }

// Caller holds g_mtx. Null when the table is full.
Image* find_or_add_locked(VkImage img) {
    auto it = g_imgs.find(key_of(img));
    if (it != g_imgs.end()) return &it->second;
    if (g_imgs.size() >= kMaxImages) {
        ++g_untracked;
        return nullptr;
    }
    return &g_imgs[key_of(img)];
}

// note_slot_live: a texture or a view got its slot. A texture that owns its image starts the image's history afresh
// (a VkImage handle can be reused after the old image was destroyed); a view is counted on its image.
void on_live(const MlrMTLTexture* t) {
    if (!on() || !t || t->vk_img.image == VK_NULL_HANDLE || t->is_swapchain_image) return;
    std::lock_guard lock(g_mtx);
    if (t->view_levels == 0) {
        Image* im = find_or_add_locked(t->vk_img.image);
        if (!im) return;
        *im = Image{};
        im->id = static_cast<uint32_t>(t->gpu_id);
        im->born = frame_now();
        im->mips = t->vk_img.mip_levels;
        im->w = t->vk_img.width;
        im->h = t->vk_img.height;
        im->seen_create = true;
    } else if (Image* im = find_or_add_locked(t->vk_img.image)) {
        ++im->views;
    }
}

// A write of image level `mip` by `path`; copies name their source texture id and level.
void note(VkImage img, uint32_t mip, uint8_t path, uint32_t src_id = 0, uint32_t src_mip = 0xFF,
          VkImage src_img = VK_NULL_HANDLE) {
    rb_trace::on_write(img, mip, path, src_id, src_mip);
    if (!on() || img == VK_NULL_HANDLE) return;
    const uint32_t f = frame_now();
    std::lock_guard lock(g_mtx);
    // The source level's history first (a copy within one image may add the destination's entry below).
    uint8_t s_state = 0, s_paths = 0;
    uint32_t s_n = 0, s_born = 0;
    if (path == kTexCopy && src_img != VK_NULL_HANDLE) {
        auto it = g_imgs.find(key_of(src_img));
        if (it != g_imgs.end()) {
            const Image& si = it->second;
            const Level& sl = si.lv[std::min(src_mip, kLevels - 1)];
            s_state = si.seen_create ? 1 : 2;
            s_paths = sl.paths;
            s_n = sl.n;
            s_born = si.born;
        }
    }
    Image* im = find_or_add_locked(img);
    if (!im) return;
    Level& l = im->lv[std::min(mip, kLevels - 1)];
    if (l.n == 0) l.first = f;
    ++l.n;
    l.last_frame = f;
    l.paths |= path;
    l.last = path;
    if (path == kTexCopy) {
        l.src_id = src_id;
        l.src_mip = static_cast<uint8_t>(std::min<uint32_t>(src_mip, 0xFF));
        l.src_state = s_state;
        l.src_paths = s_paths;
        l.src_n = s_n;
        l.src_born = s_born;
    }
}

std::string path_letters(uint8_t p) {
    std::string s;
    if (p & kReplace) s += 'R';
    if (p & kBuffer) s += 'B';
    if (p & kTexCopy) s += 'T';
    if (p & kMipGen) s += 'G';
    if (p & kRender) s += 'P';
    return s.empty() ? "-" : s;
}

// The history of `img` as log lines (at most two levels lines of up to 8 levels each).
std::vector<std::string> describe(VkImage img) {
    std::vector<std::string> out;
    if (!on()) return out;
    std::lock_guard lock(g_mtx);
    auto it = g_imgs.find(key_of(img));
    char b[160];
    if (it == g_imgs.end()) {
        std::snprintf(b, sizeof(b), "no history (no write seen since the history was turned on; %zu images tracked, "
                      "%llu writes untracked)", g_imgs.size(), static_cast<unsigned long long>(g_untracked));
        out.emplace_back(b);
        return out;
    }
    const Image& im = it->second;
    if (im.seen_create) {
        std::snprintf(b, sizeof(b), "created f=%u as id=0x%x %ux%u, %u mips, %u views since", im.born, im.id, im.w, im.h,
                      im.mips, im.views);
    } else {
        std::snprintf(b, sizeof(b), "created before the history was on, %u views since", im.views);
    }
    out.emplace_back(b);
    const uint32_t n = std::min<uint32_t>(std::max<uint32_t>(im.mips, 1), kLevels);
    std::string line;
    for (uint32_t m = 0; m < n; ++m) {
        const Level& l = im.lv[m];
        if (l.n == 0) {
            std::snprintf(b, sizeof(b), " m%u:never", m);
        } else if (l.paths & kTexCopy) {
            // How the source level had been written when it was copied: "src B x1 born f12", "src never" (its image
            // was created with the history on and that level was never written), "src ?" (no history of it).
            char sb[64];
            if (l.src_state == 0) {
                std::snprintf(sb, sizeof(sb), "src ?");
            } else if (l.src_n == 0) {
                std::snprintf(sb, sizeof(sb), "src never%s", l.src_state == 2 ? " (made before the history)" : "");
            } else {
                std::snprintf(sb, sizeof(sb), "src %s x%u%s", path_letters(l.src_paths).c_str(), l.src_n,
                              l.src_state == 2 ? " (made before the history)" : "");
            }
            if (l.src_state == 1) {
                const size_t k = std::strlen(sb);
                std::snprintf(sb + k, sizeof(sb) - k, " born f%u", l.src_born);
            }
            std::snprintf(b, sizeof(b), " m%u:%s x%u f%u-%u last %s T<-0x%x m%u (%s)", m, path_letters(l.paths).c_str(),
                          l.n, l.first, l.last_frame, path_letters(l.last).c_str(), l.src_id, l.src_mip, sb);
        } else {
            std::snprintf(b, sizeof(b), " m%u:%s x%u f%u-%u", m, path_letters(l.paths).c_str(), l.n, l.first,
                          l.last_frame);
        }
        line += b;
        if ((m + 1) % 8 == 0 || m + 1 == n) {
            out.push_back("levels" + line);
            line.clear();
        }
    }
    return out;
}
}  // namespace tex_hist

// What the CPU reads back, frame by frame (0.4.46, Death Stranding: the game submits ~160 objects only in rare single
// frames, a CPU-side decision; GBUF lines). Counted in buf_contents for buffers a texture -> buffer copy writes, read
// once per game frame by gbuf_log::on_frame and shown next to that frame's G-buffer draws: reads whose last committed
// copy had not finished (waited for), reads while a newer copy was recorded but not committed (the game then gets the
// older one), and the texels that are not zero in a 16-bit unorm readback (the game's 512x512 R16Unorm one).
namespace cpu_reads {
std::atomic<uint32_t> g_reads{0}, g_early{0}, g_newer{0};
std::atomic<uint32_t> g_r16_nz{0xFFFFFFFFu};  // last R16Unorm readback read this frame (~0u = none)
}  // namespace cpu_reads

// What the game's culling kernel leaves in its buffers, frame by frame (0.4.52, Death Stranding: a fixed group of
// ~100 big static meshes is submitted in about half of the frames, at random, while the player stands still, and the
// instance counts of other meshes change from frame to frame; CPU occlusion data, the kernel's occlusion test, the
// memory budget, GPU time and the game's worker threads ruled out). The kernel (cs:378c743a960f, its resources are
// named OcclusionTexture, CountersAndVisibleInstances, FadeStates, Streaming) is watched in windows of kWinFrames game
// frames every kPeriod frames: at the completion of each of its command buffers every buffer its top-level argument
// buffer names (directly, or through the table the first entries point to) is summed up: base, offset, size, whether
// the game took a CPU pointer of it (-contents), non-zero words, a sum of the first 64 KiB and its first words. Output
// that flips with the 170 / 280-draw frames = the CPU builds its draw list from what this kernel computed.
namespace cull_watch {
constexpr uint64_t kKernelHash = 0x378c743a960f745dull;  // first 8 bytes of the kernel's hash
constexpr uint64_t kPeriod = 600, kWinFrames = 45, kMaxWindows = 10;
std::mutex g_mtx;                          // a leaf
std::unordered_set<uint64_t> g_host_ptrs;  // device addresses of buffers whose -contents the game called (g_mtx)
struct Pending {
    const void* cb;
    uint64_t ab, frame;
    uint32_t gx, gy, gz, seq;
};
std::vector<Pending> g_pending;  // g_mtx
std::atomic<bool> g_any{false};
std::atomic<uint64_t> g_first{0};  // present count of the first dispatch seen + 1 (0 = none yet)
inline bool window_at(uint64_t f) {
    const uint64_t first = g_first.load(std::memory_order_relaxed);
    if (!first || f + 1 < first) return false;
    const uint64_t d = f + 1 - first;
    return d / kPeriod >= 1 && d / kPeriod <= kMaxWindows && d % kPeriod < kWinFrames;
}
inline bool window_now() { return window_at(g_present_count.load(std::memory_order_relaxed)); }
inline void note_host_ptr(uint64_t dev_addr) {
    if (!dev_addr) return;
    std::lock_guard l(g_mtx);
    if (g_host_ptrs.size() < 200000) g_host_ptrs.insert(dev_addr);
}
// After each dispatch of any kernel (hash = first 8 bytes of its hash).
inline void note_dispatch(uint64_t hash, const void* cb, uint64_t ab, uint64_t gx, uint64_t gy, uint64_t gz) {
    if (hash != kKernelHash || !cb) return;
    const uint64_t f = g_present_count.load(std::memory_order_relaxed);
    uint64_t expect = 0;
    g_first.compare_exchange_strong(expect, f + 1, std::memory_order_relaxed);
    if (!window_at(f)) return;
    std::lock_guard l(g_mtx);
    if (g_pending.size() >= 64) return;
    static uint64_t s_frame = ~0ull;
    static uint32_t s_seq = 0;
    if (s_frame != f) {
        s_frame = f;
        s_seq = 0;
    }
    if (s_seq >= 8) return;
    g_pending.push_back({cb, ab, f, static_cast<uint32_t>(gx), static_cast<uint32_t>(gy), static_cast<uint32_t>(gz),
                         s_seq++});
    g_any.store(true, std::memory_order_relaxed);
}
// One buffer region: "<path> 0x<base>(<KiB>)+0x<off> cpu=<y/n> nz=<words> sum=<..> w=<first words>"; empty when the
// address lies in no known buffer.
inline std::string sum_region(const char* path, uint64_t addr, uint64_t* base_out) {
    uint64_t base = 0, size = 0;
    const uint8_t* p = nullptr;
    {
        std::lock_guard bl(g_buf_range_mtx);
        auto it = g_buf_ranges.upper_bound(addr);
        if (it == g_buf_ranges.begin()) return {};
        --it;
        BufRange& r = it->second;
        if (addr >= it->first + r.size) return {};
        if (!r.mapped && r.vkb && g_vk) r.mapped = g_vk->map_lazily(*r.vkb);
        base = it->first;
        size = r.size;
        p = static_cast<const uint8_t*>(r.mapped);
    }
    if (base_out) *base_out = base;
    bool cpu = false;
    {
        std::lock_guard l(g_mtx);
        cpu = g_host_ptrs.count(base) != 0;
    }
    char h[256];
    const uint64_t off = addr - base;
    int n = std::snprintf(h, sizeof(h), " | %s 0x%llx(%llu KiB)+0x%llx cpu=%c", path, static_cast<unsigned long long>(base),
                          static_cast<unsigned long long>(size >> 10), static_cast<unsigned long long>(off),
                          cpu ? 'y' : 'n');
    if (!p) return std::string(h) + " unmapped";
    // The buffer stays registered (and mapped) while it lives; it is read here without the registry lock.
    const uint64_t len = std::min<uint64_t>(size - off, 64ull << 10) & ~3ull;
    const uint32_t* w = reinterpret_cast<const uint32_t*>(p + off);
    uint64_t sum = 0;
    uint32_t nz = 0;
    for (uint64_t i = 0; i < len / 4; ++i) {
        nz += w[i] != 0;
        sum = (sum ^ w[i]) * 0x100000001B3ull + i;
    }
    n += std::snprintf(h + n, sizeof(h) - n, " nz=%u/%llu sum=%016llx w=", nz, static_cast<unsigned long long>(len / 4),
                       static_cast<unsigned long long>(sum));
    for (uint64_t i = 0; i < 6 && i < len / 4 && n < static_cast<int>(sizeof(h)) - 12; ++i) {
        n += std::snprintf(h + n, sizeof(h) - n, "%s%x", i ? "," : "", w[i]);
    }
    return h;
}
// Completion of a command buffer (completion thread, after the GPU finished it).
void on_complete(const void* cb) {
    if (!g_any.load(std::memory_order_relaxed)) return;
    std::vector<Pending> mine;
    {
        std::lock_guard l(g_mtx);
        for (auto it = g_pending.begin(); it != g_pending.end();) {
            if (it->cb == cb) {
                mine.push_back(*it);
                it = g_pending.erase(it);
            } else {
                ++it;
            }
        }
        if (g_pending.empty()) g_any.store(false, std::memory_order_relaxed);
    }
    for (const Pending& p : mine) {
        std::string s;
        std::unordered_set<uint64_t> done;  // region addresses already summed
        uint32_t regions = 0;
        uint64_t q1[8] = {};
        for (int i = 0; i < 8; ++i) {
            if (!read_gpu_qword(p.ab + 8ull * i, q1[i])) break;
        }
        for (int i = 0; i < 8 && regions < 14; ++i) {
            if (!q1[i] || !done.insert(q1[i]).second) continue;
            char path[16];
            std::snprintf(path, sizeof(path), "a%d", i);
            uint64_t base = 0;
            std::string r = sum_region(path, q1[i], &base);
            if (r.empty()) continue;
            s += r;
            ++regions;
            // A table: entries of {gpu address, resource id, metadata}; the addresses in known buffers are summed.
            for (int e = 0; e < 16 && regions < 14; ++e) {
                uint64_t a = 0;
                if (!read_gpu_qword(q1[i] + 24ull * e, a) || !a || !done.insert(a).second) continue;
                std::snprintf(path, sizeof(path), "a%d.%d", i, e);
                std::string r2 = sum_region(path, a, nullptr);
                if (r2.empty()) continue;
                s += r2;
                ++regions;
            }
        }
        MLR_LOGI(kTag, "CULL kernel f%llu #%u groups %ux%ux%u done at f%llu ab=0x%llx%s",
                 static_cast<unsigned long long>(p.frame), p.seq, p.gx, p.gy, p.gz,
                 static_cast<unsigned long long>(g_present_count.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(p.ab), s.c_str());
    }
}
}  // namespace cull_watch
