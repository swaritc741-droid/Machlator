// --- Texture write history (diagnostic a game profile turns on, 2026-12-07, Palworld) -----------------------------------
// Which path wrote each mip level of an image and when: replaceRegion (R), copyFromBuffer:...toTexture: (B),
// copyFromTexture (T, with the source texture and level), generateMipmaps (G), a render pass attachment (P). Kept per
// VkImage (views write into their parent's levels: the level is the image's, view_base_mip included), reset when a
// texture creates the image, at most kMaxImages images. Printed as "TEXHIST" lines next to the TEXDUMP of a texture
// (tex_dump in metal_runtime_frame_probe.inl). Off unless set_diag_schedule asks for it: then every write path takes
// one mutex and a hash lookup.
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
// copy had not finished (waited for), and reads while a newer copy was recorded but not committed (the game then gets the
// older one).
namespace cpu_reads {
std::atomic<uint32_t> g_reads{0}, g_early{0}, g_newer{0};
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
    if (!g_perf_diag || !dev_addr) return;
    std::lock_guard l(g_mtx);
    if (g_host_ptrs.size() < 200000) g_host_ptrs.insert(dev_addr);
}
// After each dispatch of any kernel, with performance diagnostics (hash = first 8 bytes of its hash).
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
