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
namespace flash_probe {
constexpr uint32_t kGrid = 8, kPx = kGrid * kGrid, kSlots = 24;
constexpr uint32_t kSide = 240;  // the longer side of the small copies
constexpr int kMaxEvents = 60, kMaxPictures = 24;
static_assert(kPx == flash_rule::kCells);
struct Counters {
    uint64_t draws = 0, left_out = 0, dispatches = 0, pipes = 0, uploads = 0, faults = 0;
};
Counters read_counters() {
    Counters c;
    c.draws = g_total_draw_count.load(std::memory_order_relaxed);
    c.left_out = g_gfx_skipped_draws.load(std::memory_order_relaxed);
    c.dispatches = total_dispatch_count();
    c.pipes = g_pipelines_created.load(std::memory_order_relaxed);
    c.uploads = g_stat_init_ops.load(std::memory_order_relaxed);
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

// The frames from two before the flash to the one after it, side by side, as a .bmp: above what was shown, below the game's
// picture before the upscaler (grey where there was none). g_mtx held; the file is written by a thread of its own.
void write_pictures(const flash_rule::Flash& x, uint64_t after) {
    if (g_pictures >= kMaxPictures) return;
    std::vector<int> slots;
    for (uint64_t f = x.first > 2 ? x.first - 2 : 1; f <= after; ++f) {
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
    const int n = ++g_pictures;
    std::thread([n, first = x.first, file = std::move(file)] {
        std::lock_guard lock(g_dump_mtx);
        if (!ensure_dump_dir_locked()) return;
        char name[64];
        std::snprintf(name, sizeof(name), "/flash_%02d_frame%llu.bmp", n, static_cast<unsigned long long>(first));
        const std::string path = g_debug_opts.dump_dir + name;
        const bool ok = write_binary_file(path, file.data(), file.size());
        MLR_LOGI(kTag, "Flash probe: pictures %s %s", ok ? "written:" : "NOT written:", path.c_str());
    }).detach();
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
        const int i = slot_of(f);
        if (i < 0) continue;
        const Slot& s = g_slots[i];
        MLR_LOGI(kTag, "Flash probe:   %s #%llu: brightness %.0f, %.0f ms after the one before | %llu draws, %llu left out, "
                 "%llu dispatches, %llu new pipelines, %llu uploads%s%s | %s",
                 f < x.first ? "before" : f == after ? "after " : "in it ", static_cast<unsigned long long>(f), s.mean,
                 static_cast<double>(s.gap_ns) * 1e-6, static_cast<unsigned long long>(s.d.draws),
                 static_cast<unsigned long long>(s.d.left_out), static_cast<unsigned long long>(s.d.dispatches),
                 static_cast<unsigned long long>(s.d.pipes), static_cast<unsigned long long>(s.d.uploads),
                 s.d.faults ? ", GPU FAULT" : "", s.reset ? ", UPSCALER RESET" : "", s.path);
    }
    write_pictures(x, after);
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
