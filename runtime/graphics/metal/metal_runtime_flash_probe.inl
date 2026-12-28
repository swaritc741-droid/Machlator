// Part of metal_runtime.cpp: present brightness probe (performance diagnostics).
// Included there, inside namespace machlator::gfx::metal and its anonymous namespace, at the place the code
// used to stand: it is not a translation unit of its own and relies on everything defined above the include.

// --- Present brightness probe (perf diagnostics) ------------------------------------------------------------------
// Users see short white flashes in the world and black blinks on loading screens, and nothing in the log explains
// them. The presenting command buffer makes a small copy of the swapchain image at its very end, and the upscaler's encode
// one of the game's picture before upscaling; both land in a ring of host memory. Once the command buffer completed, 8x8
// places of the picture go through metal_runtime_flash_rule.hpp. A flash (a few frames much brighter or darker, then back)
// is logged with what its frames did (draws, draws left out, dispatches, pipelines, uploads, GPU faults), and its frames,
// with two before and one after, are written into the shader dump folder as one picture: above the screen, below the
// game's own frame. If the lower row flashes too, the upscaler and the present are out of it.
// A part of the picture that turns white and comes back (metal_runtime_white_patch_rule.hpp, Death Stranding) is logged and
// drawn the same way, and asks for a frame probe at once, "white", and for another when it is over, "white_back": two dumps of
// the same view, which tools/probe_diff.py compares pass by pass.
namespace flash_probe {
constexpr uint32_t kGrid = 8, kPx = kGrid * kGrid, kSlots = 24;
constexpr uint32_t kSide = 240;  // the longer side of the small copies
constexpr int kMaxEvents = 60, kMaxPictures = 24;
constexpr int kMaxWhite = 60, kMaxWhitePictures = 24, kMaxWhiteProbes = 10;
constexpr int64_t kWhiteProbeGapNs = 15'000'000'000LL;  // a probed frame takes a good part of a second
static_assert(kPx == flash_rule::kCells);
struct Counters {
    uint64_t draws = 0, left_out = 0, dispatches = 0, pipes = 0, uploads = 0, faults = 0;
    uint64_t from_buffers = 0, from_textures = 0;  // texture levels written by the game's copies
};
Counters read_counters() {
    Counters c;
    c.draws = g_total_draw_count.load(std::memory_order_relaxed);
    c.left_out = g_gfx_skipped_draws.load(std::memory_order_relaxed);
    c.dispatches = total_dispatch_count();
    c.pipes = g_pipelines_created.load(std::memory_order_relaxed);
    c.uploads = g_stat_init_ops.load(std::memory_order_relaxed);
    for (const auto k : {kTcUploadMip0, kTcUploadMipN}) c.from_buffers += g_stat_tex_copy[k].load(std::memory_order_relaxed);
    for (const auto k : {kTcRegion, kTcSurfaces, kTcWhole, kTcLevels}) {
        c.from_textures += g_stat_tex_copy[k].load(std::memory_order_relaxed);
    }
#if defined(__ANDROID__)
    c.faults = vk::custom_driver_faults_survived();
#endif
    return c;
}
struct Slot {
    bool pending = false;
    bool input = false;  // holds the game's own picture as well
    bool reset = false;  // the game had the upscaler forget its history
    uint64_t seq = 0, frame = 0;
    int64_t gap_ns = 0;
    double mean = 0.0;
    const char* path = "";
    Counters d;  // this frame's share (difference to the previous sample)
    char grid[kPx + kGrid + 1] = {};
};
std::mutex g_mtx;  // everything below
vk::VkAllocatedBuffer g_buf;               // kSlots x two pictures of g_w x g_h, 4 bytes a pixel
vk::VkAllocatedImage g_small, g_small_in;  // the blits' targets: the screen's (its own format), the game's (RGBA8)
uint32_t g_w = 0, g_h = 0;
bool g_bgr = false;  // B8G8R8A8 swapchain
bool g_init_failed = false;
Slot g_slots[kSlots];
uint32_t g_next = 0;
int64_t g_input_slot = -1;  // the slot whose game picture is recorded and whose present is not
bool g_input_reset = false;
Counters g_prev{};
int64_t g_prev_ns = 0;
flash_rule::Watch g_watch;
int g_events = 0, g_pictures = 0;
white_patch::Watch g_white_watch;
int g_white = 0, g_white_pictures = 0, g_white_probes = 0;
bool g_white_probed = false;      // the patch being watched got its probe: another when it is over
bool g_white_back_owed = false;   // ... which could not start yet (the first one is still under way)
int64_t g_white_probe_ns = 0;
// Window statistics, logged every 10 s.
int64_t g_win_ns = 0;
uint64_t g_win_frames = 0, g_win_black = 0, g_win_white_flashes = 0, g_win_dark_flashes = 0, g_win_skipped = 0,
         g_win_never_rendered = 0;
double g_win_min = 255.0, g_win_max = 0.0, g_win_sum = 0.0;

VkDeviceSize picture_bytes() { return static_cast<VkDeviceSize>(g_w) * g_h * 4; }
VkDeviceSize picture_at(uint32_t slot, bool input) { return (slot * 2ull + (input ? 1 : 0)) * picture_bytes(); }

// g_mtx held.
bool ensure_objects(VkFormat fmt, VkExtent2D ext) {
    if (g_buf.buffer != VK_NULL_HANDLE) return true;
    if (g_init_failed || ext.width == 0 || ext.height == 0) return false;
    const uint32_t longer = std::max(ext.width, ext.height);
    g_w = std::max<uint32_t>(kGrid, ext.width * kSide / longer);
    g_h = std::max<uint32_t>(kGrid, ext.height * kSide / longer);
    const VkImageUsageFlags use = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    const VkFormatFeatureFlags f = vk_format_features(fmt);
    const VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    const VkDeviceSize size = picture_bytes() * 2 * kSlots;
    const bool ok = (f & VK_FORMAT_FEATURE_BLIT_SRC_BIT) && (f & VK_FORMAT_FEATURE_BLIT_DST_BIT) &&
                    g_vk->create_image(g_w, g_h, 1, 1, fmt, use, VK_IMAGE_ASPECT_COLOR_BIT, g_small) &&
                    g_vk->create_image(g_w, g_h, 1, 1, VK_FORMAT_R8G8B8A8_UNORM, use, VK_IMAGE_ASPECT_COLOR_BIT, g_small_in) &&
                    (g_vk->create_buffer(size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, host | VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
                                         g_buf) ||
                     g_vk->create_buffer(size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, host, g_buf)) &&
                    g_buf.mapped;
    if (!ok) {
        g_init_failed = true;
        MLR_LOGW(kTag, "Flash probe disabled: no small images or readback buffer (VkFormat %d)", static_cast<int>(fmt));
        return false;
    }
    g_bgr = fmt == VK_FORMAT_B8G8R8A8_UNORM || fmt == VK_FORMAT_B8G8R8A8_SRGB;
    MLR_LOGI(kTag, "Flash probe on: every presented image as %ux%u (VkFormat %d); short white or dark flashes are logged, "
             "with their pictures in the shader dump folder", g_w, g_h, static_cast<int>(fmt));
    return true;
}

// `img` (`layout` before and after, w x h used) shrunk into `small`, and that into the buffer at `at`.
void copy_small(VkCommandBuffer cmd, VkImage img, VkImageLayout layout, uint32_t w, uint32_t h, VkImage small,
                VkDeviceSize at) {
    const auto change = [](VkImage i, VkImageLayout from, VkImageLayout to, VkAccessFlags src, VkAccessFlags dst) {
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = i;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        b.oldLayout = from;
        b.newLayout = to;
        b.srcAccessMask = src;
        b.dstAccessMask = dst;
        return b;
    };
    const VkImageMemoryBarrier in[] = {
        change(img, layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT),
        change(small, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT)};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, 2, in);
    VkImageBlit blit{};
    blit.srcSubresource = blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[1] = {static_cast<int32_t>(w), static_cast<int32_t>(h), 1};
    blit.dstOffsets[1] = {static_cast<int32_t>(g_w), static_cast<int32_t>(g_h), 1};
    vkCmdBlitImage(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, small, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                   VK_FILTER_LINEAR);
    const VkImageMemoryBarrier mid = change(small, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                         &mid);
    VkBufferImageCopy r{};
    r.bufferOffset = at;
    r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.imageExtent = {g_w, g_h, 1};
    vkCmdCopyImageToBuffer(cmd, small, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_buf.buffer, 1, &r);
    const VkImageMemoryBarrier back = change(img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, layout, VK_ACCESS_TRANSFER_READ_BIT,
                                             layout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR
                                                 ? 0 : VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    VkMemoryBarrier host{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0,
                         1, &host, 0, nullptr, 1, &back);
}

// The upscaler's encode, with the command buffer open for recording: the picture it is about to enlarge.
void note_input(VkCommandBuffer cmd, VkImage img, VkImageLayout layout, VkFormat fmt, uint32_t w, uint32_t h, bool reset) {
    if (!g_perf_diag || img == VK_NULL_HANDLE || w == 0 || h == 0) return;
    std::lock_guard lk(g_mtx);
    if (g_buf.buffer == VK_NULL_HANDLE || g_slots[g_next].pending) return;  // the first present makes the buffer
    if (!(vk_format_features(fmt) & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) ||
        !(vk_format_features(fmt) & VK_FORMAT_FEATURE_BLIT_SRC_BIT)) {
        return;
    }
    copy_small(cmd, img, layout, w, h, g_small_in.image, picture_at(g_next, true));
    g_input_slot = g_next;
    g_input_reset = reset;
}

// Caller holds g_vk_cmd_mtx exclusively (cb_commit: the swapchain image of the present); records into cb->cmd right
// before vkEndCommandBuffer.
void record_locked(MlrMTLCommandBuffer* cb, const char* path) MLR_REQUIRES(g_vk_cmd_mtx) {
    if (!g_perf_diag || !cb || cb->cmd == VK_NULL_HANDLE || !cb->pending_present || !g_vk->swapchain_readable()) return;
    MlrCAMetalDrawable* d = cb->pending_present;
    const auto& imgs = g_vk->swapchain_images();
    if (d->swap_gen != g_swapchain_gen.load(std::memory_order_relaxed) || d->image_index >= imgs.size()) return;
    const VkFormat fmt = g_vk->swapchain_format();
    const bool bgr = fmt == VK_FORMAT_B8G8R8A8_UNORM || fmt == VK_FORMAT_B8G8R8A8_SRGB;
    if (!bgr && fmt != VK_FORMAT_R8G8B8A8_UNORM && fmt != VK_FORMAT_R8G8B8A8_SRGB) return;
    std::lock_guard lk(g_mtx);
    const VkExtent2D ext = g_vk->swapchain_image_extent();  // the images' own size (portrait when pre-rotated)
    if (!ensure_objects(fmt, ext)) return;
    if (std::strncmp(path, "undefined", 9) == 0) ++g_win_never_rendered;
    Slot& s = g_slots[g_next];
    if (s.pending) {  // the GPU is more than kSlots presents behind: skip this frame
        ++g_win_skipped;
        return;
    }
    copy_small(cb->cmd, imgs[d->image_index], VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, ext.width, ext.height, g_small.image,
               picture_at(g_next, false));
    const Counters now = read_counters();
    const int64_t ns = mono_now_ns();
    s.pending = true;
    s.input = g_input_slot == static_cast<int64_t>(g_next);
    s.reset = s.input && g_input_reset;
    g_input_slot = -1;
    s.seq = cb->submit_seq;
    s.frame = g_present_count.load(std::memory_order_relaxed) + 1;
    s.gap_ns = g_prev_ns ? ns - g_prev_ns : 0;
    s.path = path;
    s.d.draws = now.draws - g_prev.draws;
    s.d.left_out = now.left_out - g_prev.left_out;
    s.d.dispatches = now.dispatches - g_prev.dispatches;
    s.d.pipes = now.pipes - g_prev.pipes;
    s.d.uploads = now.uploads - g_prev.uploads;
    s.d.faults = now.faults - g_prev.faults;
    s.d.from_buffers = now.from_buffers - g_prev.from_buffers;
    s.d.from_textures = now.from_textures - g_prev.from_textures;
    g_prev = now;
    g_prev_ns = ns;
    g_next = (g_next + 1) % kSlots;
}

// The slot that still holds a frame, or -1 (g_mtx held).
int slot_of(uint64_t frame) {
    for (uint32_t i = 0; i < kSlots; ++i) {
        if (!g_slots[i].pending && g_slots[i].frame == frame && g_slots[i].seq != 0) return static_cast<int>(i);
    }
    return -1;
}

// The frames from `from` to `to`, side by side, as a .bmp: above what was shown, below the game's picture before the upscaler
// (grey where there was none). `kind`: its name, `count`: how many of that kind there are. g_mtx held; the file is written by
// a thread of its own.
void write_pictures(uint64_t from, uint64_t to, const char* kind, int& count, int most) {
    if (count >= most) return;
    std::vector<int> slots;
    for (uint64_t f = from; f <= to; ++f) {
        if (const int i = slot_of(f); i >= 0) slots.push_back(i);
    }
    if (slots.empty()) return;
    const uint32_t w = g_w * static_cast<uint32_t>(slots.size()), h = g_h * 2, row = (w * 3 + 3) & ~3u;
    std::vector<uint8_t> file(54 + static_cast<size_t>(row) * h, 0);
    const auto put32 = [&](size_t at, uint32_t v) { std::memcpy(&file[at], &v, 4); };
    file[0] = 'B';
    file[1] = 'M';
    put32(2, static_cast<uint32_t>(file.size()));
    put32(10, 54);
    put32(14, 40);
    put32(18, w);
    put32(22, h);
    put32(26, 1 | 24u << 16);  // planes, bits a pixel
    for (size_t k = 0; k < slots.size(); ++k) {
        for (int input = 0; input < 2; ++input) {
            const bool there = !input || g_slots[slots[k]].input;
            const uint8_t* px = static_cast<const uint8_t*>(g_buf.mapped) +
                                picture_at(static_cast<uint32_t>(slots[k]), input != 0);
            const bool bgr = !input && g_bgr;
            for (uint32_t y = 0; y < g_h; ++y) {
                // Rows run from the bottom up in a .bmp.
                uint8_t* out = &file[54 + static_cast<size_t>(row) * (h - 1 - (y + (input ? g_h : 0))) + k * g_w * 3];
                for (uint32_t i = 0; i < g_w; ++i, out += 3) {
                    const uint8_t* q = px + (static_cast<size_t>(y) * g_w + i) * 4;
                    out[0] = there ? q[bgr ? 0 : 2] : 96;
                    out[1] = there ? q[1] : 96;
                    out[2] = there ? q[bgr ? 2 : 0] : 96;
                }
            }
        }
    }
    const int n = ++count;
    std::thread([n, kind, from, file = std::move(file)] {
        std::lock_guard lock(g_dump_mtx);
        if (!ensure_dump_dir_locked()) return;
        char name[64];
        std::snprintf(name, sizeof(name), "/%s_%02d_frame%llu.bmp", kind, n, static_cast<unsigned long long>(from));
        const std::string path = g_debug_opts.dump_dir + name;
        const bool ok = write_binary_file(path, file.data(), file.size());
        MLR_LOGI(kTag, "Flash probe: pictures %s %s", ok ? "written:" : "NOT written:", path.c_str());
    }).detach();
}

// One line for what a frame did.
void log_frame(uint64_t f, const char* when) {
    const int i = slot_of(f);
    if (i < 0) return;
    const Slot& s = g_slots[i];
    MLR_LOGI(kTag, "Flash probe:   %s #%llu: brightness %.0f, %.0f ms after the one before | %llu draws, %llu left out, "
             "%llu dispatches, %llu new pipelines, %llu uploads, texture levels from buffers %llu, from textures %llu%s%s | %s",
             when, static_cast<unsigned long long>(f), s.mean, static_cast<double>(s.gap_ns) * 1e-6,
             static_cast<unsigned long long>(s.d.draws), static_cast<unsigned long long>(s.d.left_out),
             static_cast<unsigned long long>(s.d.dispatches), static_cast<unsigned long long>(s.d.pipes),
             static_cast<unsigned long long>(s.d.uploads), static_cast<unsigned long long>(s.d.from_buffers),
             static_cast<unsigned long long>(s.d.from_textures), s.d.faults ? ", GPU FAULT" : "",
             s.reset ? ", UPSCALER RESET" : "", s.path);
}

void report(const flash_rule::Flash& x, uint64_t after) {
    if (x.white) ++g_win_white_flashes;
    else ++g_win_dark_flashes;
    if (g_events++ >= kMaxEvents) return;
    const int calm = slot_of(x.first - 1), peak = slot_of(x.peak_frame);
    MLR_LOGW(kTag, "Flash probe: %s flash #%d, frames #%llu - #%llu: brightness %.0f -> %.0f, %u of %u places changed | "
             "places before %s, in it %s", x.white ? "WHITE" : "DARK", g_events, static_cast<unsigned long long>(x.first),
             static_cast<unsigned long long>(x.last), x.calm, x.peak, x.cells, kPx, calm >= 0 ? g_slots[calm].grid : "?",
             peak >= 0 ? g_slots[peak].grid : "?");
    for (uint64_t f = x.first > 2 ? x.first - 2 : 1; f <= after; ++f) {
        log_frame(f, f < x.first ? "before" : f == after ? "after " : "in it ");
    }
    write_pictures(x.first > 2 ? x.first - 2 : 1, after, "flash", g_pictures, kMaxPictures);
}

// A small picture as the cells of the white patch rule: the mean of the darkest channel and of the brightness.
white_patch::Grid cells_of(uint32_t slot, bool input) {
    white_patch::Grid g;
    g.frame = g_slots[slot].frame;
    const uint8_t* px = static_cast<const uint8_t*>(g_buf.mapped) + picture_at(slot, input);
    const bool bgr = !input && g_bgr;
    uint32_t low[white_patch::kCells] = {}, luma[white_patch::kCells] = {}, n[white_patch::kCells] = {};
    for (uint32_t y = 0; y < g_h; ++y) {
        const uint32_t row = y * white_patch::kSide / g_h * white_patch::kSide;
        for (uint32_t x = 0; x < g_w; ++x, px += 4) {
            const uint32_t c = row + x * white_patch::kSide / g_w;
            const uint32_t r = px[bgr ? 2 : 0], b = px[bgr ? 0 : 2];
            low[c] += std::min({r, static_cast<uint32_t>(px[1]), b});
            luma[c] += (54 * r + 183 * px[1] + 19 * b) >> 8;
            ++n[c];
        }
    }
    for (uint32_t c = 0; c < white_patch::kCells; ++c) {
        if (n[c] == 0) continue;
        g.low[c] = static_cast<uint8_t>(low[c] / n[c]);
        g.luma[c] = static_cast<uint8_t>(luma[c] / n[c]);
    }
    return g;
}

// A picture shown (slot `slot`): did a part of it turn white, or is that over? g_mtx held.
void watch_white(uint32_t slot) {
    // A probe the end of a patch asked for while the first one was under way.
    if (g_white_back_owed && frame_probe::request_on_demand("white_back", "", "the white patch watch")) g_white_back_owed = false;
    white_patch::Patch p;
    const white_patch::Step step = g_white_watch.take(cells_of(slot, false), p);
    if (step == white_patch::Step::kNothing) return;
    const uint64_t now = g_slots[slot].frame;
    if (step != white_patch::Step::kTurnedWhite) {
        if (g_white <= kMaxWhite) {
            MLR_LOGW(kTag, "White patch #%d: %s at frame #%llu, %llu frames after it turned white", g_white,
                     step == white_patch::Step::kBack ? "back as it was" : "the view changed or it stayed so",
                     static_cast<unsigned long long>(now), static_cast<unsigned long long>(now - p.first));
            for (uint64_t f = now > 2 ? now - 2 : 1; f <= now; ++f) log_frame(f, f < now ? "white " : "after ");
            if (step == white_patch::Step::kBack) {
                write_pictures(now > 2 ? now - 2 : 1, now, "white_back", g_white_pictures, kMaxWhitePictures);
            }
        }
        if (g_white_probed && step == white_patch::Step::kBack) {
            g_white_back_owed = !frame_probe::request_on_demand("white_back", "", "the white patch watch");
        }
        g_white_probed = false;
        tex_dump::on_white(true);
        draw_inputs::on_white(now, true);
        return;
    }
    // The game's own picture may lie another way round than the screen's: it is searched for a patch of its own.
    const uint64_t ref = now > white_patch::kBack ? now - white_patch::kBack : 1;
    const int before = slot_of(ref);
    const char* own = "not seen";
    bool world = true;
    if (before >= 0 && g_slots[before].input && g_slots[slot].input) {
        white_patch::Patch q;
        world = white_patch::find(cells_of(static_cast<uint32_t>(before), true), cells_of(slot, true), q);
        own = world ? "white as well" : "NOT white (the interface, or what comes after the upscaler)";
    }
    const bool log = ++g_white <= kMaxWhite;
    if (log) {
        MLR_LOGW(kTag, "White patch #%d: a part of the picture turned white at frame #%llu: %u of %u cells, columns %u - %u and "
                 "rows %u - %u of %u, darkest channel %d -> %d | the game's own picture before the upscaler: %s", g_white,
                 static_cast<unsigned long long>(now), p.cells, white_patch::kCells, p.x0, p.x1, p.y0, p.y1, white_patch::kSide,
                 p.before, p.now, own);
        for (uint64_t f = ref; f <= now; ++f) log_frame(f, f < now ? "before" : "white ");
        write_pictures(ref, now, "white", g_white_pictures, kMaxWhitePictures);
    }
    if (world) {
        tex_dump::on_white(false);
        draw_inputs::on_white(now, false);
    }
    const int64_t ns = mono_now_ns();
    if (!world || g_white_probes >= kMaxWhiteProbes || (g_white_probe_ns && ns - g_white_probe_ns < kWhiteProbeGapNs)) return;
    if (!frame_probe::request_on_demand("white", "", "the white patch watch")) return;
    ++g_white_probes;
    g_white_probe_ns = ns;
    g_white_probed = true;
}

// Called after every present: evaluates the samples whose command buffer completed, oldest first.
void process() {
    if (!g_perf_diag) return;
    std::lock_guard lk(g_mtx);
    if (g_buf.mapped == nullptr) return;
    const uint64_t done = g_completed_seq.load(std::memory_order_acquire);
    for (uint32_t k = 0; k < kSlots; ++k) {
        const uint32_t slot = (g_next + k) % kSlots;
        Slot& s = g_slots[slot];
        if (!s.pending) continue;
        if (s.seq > done) break;  // in the order they were shown
        s.pending = false;
        const uint8_t* px = static_cast<const uint8_t*>(g_buf.mapped) + picture_at(slot, false);
        flash_rule::Picture pic;
        pic.frame = s.frame;
        double sum = 0.0;
        size_t gi = 0;
        for (uint32_t i = 0; i < kPx; ++i) {
            const uint32_t x = (2 * (i % kGrid) + 1) * g_w / (2 * kGrid), y = (2 * (i / kGrid) + 1) * g_h / (2 * kGrid);
            const uint8_t* q = px + (static_cast<size_t>(y) * g_w + x) * 4;
            const double l = 0.2126 * q[g_bgr ? 2 : 0] + 0.7152 * q[1] + 0.0722 * q[g_bgr ? 0 : 2];
            sum += l;
            pic.cells[i] = static_cast<uint8_t>(l);
            if (i && i % kGrid == 0) s.grid[gi++] = '/';
            s.grid[gi++] = "0123456789abcdef"[pic.cells[i] >> 4];
        }
        s.grid[gi] = '\0';
        s.mean = pic.mean = sum / kPx;
        ++g_win_frames;
        g_win_sum += pic.mean;
        g_win_min = std::min(g_win_min, pic.mean);
        g_win_max = std::max(g_win_max, pic.mean);
        if (pic.mean < 6.0) ++g_win_black;
        flash_rule::Flash x;
        if (g_watch.take(pic, x)) report(x, pic.frame);
        watch_white(slot);
    }
    const int64_t ns = mono_now_ns();
    if (g_win_ns == 0) g_win_ns = ns;
    if (ns - g_win_ns >= 10'000'000'000LL) {
        MLR_LOGI(kTag, "Flash probe %.1fs: %llu frames, brightness min %.0f avg %.0f max %.0f | black %llu | flashes: white "
                 "%llu, dark %llu | presented without being rendered %llu | not sampled (GPU too far behind) %llu",
                 static_cast<double>(ns - g_win_ns) * 1e-9, static_cast<unsigned long long>(g_win_frames),
                 g_win_frames ? g_win_min : 0.0, g_win_frames ? g_win_sum / g_win_frames : 0.0, g_win_max,
                 static_cast<unsigned long long>(g_win_black), static_cast<unsigned long long>(g_win_white_flashes),
                 static_cast<unsigned long long>(g_win_dark_flashes),
                 static_cast<unsigned long long>(g_win_never_rendered),
                 static_cast<unsigned long long>(g_win_skipped));
        g_win_ns = ns;
        g_win_frames = g_win_black = g_win_white_flashes = g_win_dark_flashes = g_win_skipped = g_win_never_rendered = 0;
        g_win_min = 255.0;
        g_win_max = g_win_sum = 0.0;
    }
}
}  // namespace flash_probe
