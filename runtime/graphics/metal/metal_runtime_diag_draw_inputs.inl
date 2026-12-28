// Part of metal_runtime.cpp: what chosen draws are fed, frame by frame (performance diagnostics).
// Included there, inside namespace machlator::gfx::metal and its anonymous namespace: it is not a translation unit of its
// own and relies on everything defined above the include.
//
// Death Stranding, 2026-12-27: a pane of glass is white in single frames, always with the same value, while its geometry and its
// pixels stay the same. A frame probe asked for when it is seen comes some frames too late, so this keeps the inputs of the draw
// for the last frames and writes them out when a part of the picture turns white (flash_probe), when that is over, and at every
// frame probe taken by hand (it holds the finished pictures of the seven frames before it: which of them was white).
//
// <log dir>/machlator_draw_inputs: up to 8 shader tags ("fs:39d9de811c0a", or a part from its beginning); the file stays where it
// is and counts for every run with performance diagnostics. The word "now" writes one file without a white patch, 5 s after the
// file was read. For every matching draw: the top-level argument buffer (desc_tables::kPlaces), the tables its addresses name with
// their entries (textures, samplers, buffers: the first entry of a table whole, it holds the constants, others with their first
// bytes) and the direct bindings, both stages, as the CPU sees them when the draw is recorded. An address both stages have, or two
// places, is written once. Once the GPU has finished the command buffer the same bytes are read again: "changed" in the file means
// the game wrote there before the GPU was known to be done.
// What the GPU itself reads there: behind the render pass it copies the whole blocks, with no barrier in front (nothing on the GPU
// writes them, and a barrier would drop the very cache lines in question). The copy could hide what is looked for, so 64 frames
// have it and the next 64 do not: whether as many white frames come with it as without says so.
// Written as machlator_draw_inputs_f<frame>_<white|over|probe|now>.txt; tools/draw_inputs_diff.py says what is different in the white frame.
namespace draw_inputs {
constexpr const char* kFile = "machlator_draw_inputs";
constexpr size_t kTags = 8, kDraws = 200, kDrawsAFrame = 8, kDirect = 16, kOthers = 16;
constexpr uint64_t kFrames = 24;
constexpr uint32_t kTopBytes = 160, kTableBytes = 1024, kEntryBytes = 256, kWholeBytes = 8192;
constexpr uint64_t kCopyFrames = 64;           // this many frames with the GPU's copy, as many without
constexpr VkDeviceSize kCopyBytes = 4 << 20;  // some 100 frames of them
constexpr int kMaxFiles = 24;

struct Block {
    std::string where;  // "f16": the buffer at index 16; "f16+40": what the address at byte 40 of it names; "f16+40[3]": of a table
    uint64_t addr = 0;
    std::vector<uint8_t> bytes;  // empty: a buffer the CPU cannot see
    bool whole = false;          // the GPU copies it too
    uint32_t copy_at = UINT32_MAX;  // where in g_copy
    enum : uint8_t { kNotCompared, kSame, kOther } gpu = kNotCompared;
    std::vector<uint8_t> gpu_bytes;  // kOther only
};
struct Bound {
    std::string where;
    uint64_t id = 0;
    SlotDiag slot;                    // textures only; `obj` is never followed
    VkImage image = VK_NULL_HANDLE;   // the key of its write history
    uint32_t view_mip = 0, view_levels = 0;
};
struct Draw {
    uint64_t frame = 0, seq = 0;      // the frame being made; the submission (0: not committed yet)
    const void* cb = nullptr;         // compared at the commit, never followed
    uint32_t nth = 0;                 // of the matching draws of its frame
    std::string what;
    bool checked = false;
    std::string changed;
    std::vector<Block> blocks;
    std::vector<Bound> bound;
};

std::atomic<bool> g_on{false};
std::atomic<uint32_t> g_version{0};  // of g_tags: every recording thread keeps a copy
std::mutex g_mtx;  // a leaf; never held together with g_bindless_mtx or g_buf_range_mtx, except for reading again (check)
std::vector<std::string> g_tags;
std::deque<Draw> g_ring;
uint64_t g_frame = 0;
uint32_t g_in_frame = 0;
int g_files = 0;
uint64_t g_written = 0;  // the frame of the last file
std::string g_dir;
int64_t g_now_at = 0;  // when "now" is due, 0 = not asked for
vk::VkAllocatedBuffer g_copy;  // a ring of what the GPU read
bool g_copy_failed = false;
VkDeviceSize g_copy_next = 0;
uint64_t g_compared = 0, g_other = 0;

bool copy_frame(uint64_t frame) { return frame / kCopyFrames % 2 == 0; }

// A copy taken under the registry's lock: the buffer cannot go away meanwhile. As many bytes as there are, at most `most`.
// `known`: the address lies in a live buffer, whether the CPU can see it or not.
std::vector<uint8_t> read_bytes(uint64_t addr, uint32_t most, bool* known = nullptr) {
    std::vector<uint8_t> out;
    std::lock_guard lock(g_buf_range_mtx);
    auto it = g_buf_ranges.upper_bound(addr);
    if (addr == 0 || it == g_buf_ranges.begin()) return out;
    --it;
    const uint64_t at = addr - it->first;
    if (at >= it->second.size) return out;
    if (known) *known = true;
    if (!it->second.mapped) return out;
    const uint64_t n = std::min<uint64_t>(most, it->second.size - at) & ~3ull;
    const uint8_t* p = static_cast<const uint8_t*>(it->second.mapped) + at;
    out.assign(p, p + n);
    return out;
}

// Poll thread, twice a second.
void poll(const std::string& dir) {
    static std::string s_text;
    std::string text;
    if (std::ifstream f(dir + "/" + kFile); f) {
        char c = 0;
        while (text.size() < 512 && f.get(c)) text += c;
    }
    if (text != s_text) {
        s_text = text;
        std::vector<std::string> tags;
        bool now = false;
        std::istringstream words(text);
        for (std::string w; words >> w;) {
            if (w == "now") now = true;
            else if (tags.size() < kTags) tags.push_back(w);
        }
        std::lock_guard lock(g_mtx);
        g_tags = tags;
        g_version.fetch_add(1, std::memory_order_release);
        g_dir = dir;
        g_ring.clear();
        g_now_at = now && !tags.empty() ? mono_now_ns() + 5'000'000'000LL : 0;
        g_on.store(!tags.empty(), std::memory_order_relaxed);
        if (!tags.empty()) tex_hist::g_on.store(true, std::memory_order_relaxed);
        MLR_LOGI(kTag, "Draw inputs: %zu shader(s) from %s are watched, the last %llu frames of them kept%s", tags.size(), kFile,
                 static_cast<unsigned long long>(kFrames), now ? "; one file in 5 s" : "");
    }
}

// Everything `a` (stage letter `s`) reaches; `seen`: the addresses the draw has already. Caller holds none of the locks below.
void take_stage(const StageArgs& a, char s, Draw& d, std::vector<uint64_t>& seen) {
    const auto block = [&](std::string where, uint64_t addr, uint32_t most, bool whole = false) {
        if (std::find(seen.begin(), seen.end(), addr) != seen.end()) return false;
        bool known = false;
        std::vector<uint8_t> b = read_bytes(addr, most, &known);
        if (!known) return false;
        seen.push_back(addr);
        const bool any = !b.empty();
        Block n;
        n.where = std::move(where);
        n.addr = addr;
        n.bytes = std::move(b);
        n.whole = whole && any;
        d.blocks.push_back(std::move(n));
        return any;
    };
    const auto id = [&](std::string where, uint64_t v) {
        Bound b;
        b.where = std::move(where);
        b.id = v;
        d.bound.push_back(std::move(b));
    };
    for (uint32_t i = 0; i < 64; ++i) {
        if (a.textures[i]) id(std::string(1, s) + "t" + std::to_string(i), 0x10000001ULL + a.textures[i]);
    }
    struct Table {
        std::string path;
        uint64_t at = 0;
        uint32_t entries = desc_tables::kEntries;
    };
    size_t direct = 0;
    for (uint32_t i = 0; i < 32; ++i) {
        const uint64_t at = a.buffers[i];
        if ((at >> 32) == 0) continue;
        const bool top = std::find(std::begin(desc_tables::kPlaces), std::end(desc_tables::kPlaces), i) != std::end(desc_tables::kPlaces);
        const std::string name = std::string(1, s) + std::to_string(i);
        if (!top) {
            if (direct < kDirect && block(name, at, kEntryBytes)) ++direct;
            continue;
        }
        if (!block(name, at, kTopBytes)) continue;
        const std::vector<uint8_t> words = d.blocks.back().bytes;  // the list grows below
        std::vector<Table> tables;
        for (uint32_t k = 0; k + 8 <= words.size(); k += 8) {
            uint64_t to = 0, first = 0;
            std::memcpy(&to, words.data() + k, 8);
            if ((to >> 32) == 0 || !read_gpu_qword(to, first)) continue;
            if (std::any_of(tables.begin(), tables.end(), [to](const Table& t) { return t.at == to; })) continue;
            tables.push_back({name + "+" + std::to_string(k), to});
        }
        // Tables of a draw lie one behind the other: where the next one begins this one is over. What stands behind the last one is
        // of older draws.
        for (Table& t : tables) {
            for (const Table& u : tables) {
                if (u.at > t.at) t.entries = static_cast<uint32_t>(std::min<uint64_t>(t.entries, (u.at - t.at + 23) / 24));
            }
        }
        // An entry is {address, resource id, metadata}; a buffer's metadata is its length.
        const auto entry = [](const Table& t, uint32_t e, uint64_t (&w)[3]) {
            const uint64_t from = t.at + 24ull * e;
            return read_gpu_qword(from, w[0]) && read_gpu_qword(from + 8, w[1]) && read_gpu_qword(from + 16, w[2]);
        };
        const auto a_buffer = [](const uint64_t (&w)[3]) {
            return (w[0] >> 32) != 0 && w[2] != 0 && w[2] < (1ull << 28) && !desc_tables::is_texture(w[1]) && !desc_tables::is_sampler(w[1]);
        };
        uint64_t w[3] = {};
        for (const Table& t : tables) {
            if (entry(t, 0, w) && a_buffer(w)) {
                block(t.path + "[0]", w[0], w[2] <= kWholeBytes ? static_cast<uint32_t>(w[2]) : kEntryBytes, w[2] <= kWholeBytes);
            }
        }
        size_t others = 0;
        for (const Table& t : tables) {
            block(t.path, t.at, std::min(kTableBytes, t.entries * 24));
            for (uint32_t e = 0; e < t.entries && entry(t, e, w); ++e) {
                const std::string where = t.path + "[" + std::to_string(e) + "]";
                if (desc_tables::is_texture(w[1]) || desc_tables::is_sampler(w[1])) id(where, w[1]);
                else if (e && others < kOthers && a_buffer(w) && block(where, w[0], static_cast<uint32_t>(std::min<uint64_t>(w[2], kEntryBytes)))) ++others;
            }
        }
    }
}

// Every draw (probe_log_draw), while a file asks for it.
void on_draw(MlrMTLRenderCommandEncoder* enc, const char* what) {
    if (!g_on.load(std::memory_order_relaxed) || !enc || !enc->active_pso || !enc->cmd_buf) return;
    thread_local std::vector<std::string> tags;
    thread_local uint32_t version = 0;
    if (const uint32_t v = g_version.load(std::memory_order_acquire); v != version) {
        std::lock_guard lock(g_mtx);
        tags = g_tags;
        version = v;
    }
    const MlrMTLFunction* vs = enc->active_pso->vertex_fn;
    const MlrMTLFunction* fs = enc->active_pso->fragment_fn;
    const auto wanted = [](const MlrMTLFunction* fn, const std::string& tag) { return tex_dump::matches(fn, tag); };
    if (std::none_of(tags.begin(), tags.end(), [&](const std::string& t) { return wanted(fs, t) || wanted(vs, t); })) return;
    const uint64_t frame = g_present_count.load(std::memory_order_relaxed) + 1;  // as flash_probe counts them
    Draw d;
    {
        std::lock_guard lock(g_mtx);
        if (g_frame != frame) {
            g_frame = frame;
            g_in_frame = 0;
        }
        if (g_in_frame >= kDrawsAFrame) return;
        d.nth = g_in_frame++;
    }
    d.frame = frame;
    d.cb = enc->cmd_buf;
    d.what = std::string(what) + " " + trace_fn_tag(vs) + "+" + trace_fn_tag(fs);
    std::vector<uint64_t> seen;
    take_stage(enc->vs_args, 'v', d, seen);
    take_stage(enc->fs_args, 'f', d, seen);
    {
        std::lock_guard lock(g_bindless_mtx);
        for (Bound& b : d.bound) {
            const SlotDiag* p = slot_diag_locked(b.id);
            if (!p) continue;
            b.slot = *p;
            if (p->state == 1 && p->obj) {
                b.image = p->obj->vk_img.image;
                b.view_mip = p->obj->view_base_mip;
                b.view_levels = p->obj->view_levels;
            }
        }
    }
    std::lock_guard lock(g_mtx);
    g_ring.push_back(std::move(d));
    while (g_ring.size() > kDraws || (!g_ring.empty() && g_ring.front().frame + kFrames < frame)) g_ring.pop_front();
}

// Behind a render pass: the GPU copies the whole blocks of the draws in it. The caller holds the command buffer in recording mode
// (or the exclusive lock).
void copy_locked(MlrMTLCommandBuffer* cb) {
    if (!g_on.load(std::memory_order_relaxed) || cb->cmd == VK_NULL_HANDLE || cb->cmd.left_open) return;
    if (!copy_frame(g_present_count.load(std::memory_order_relaxed) + 1)) return;
    std::lock_guard lock(g_mtx);
    struct Copied {
        uint64_t addr;
        size_t bytes;
        uint32_t at;
    };
    std::vector<Copied> there;  // most draws share a block
    for (Draw& d : g_ring) {
        if (d.cb != cb || d.seq != 0) continue;
        for (Block& b : d.blocks) {
            if (!b.whole || b.copy_at != UINT32_MAX) continue;
            const auto it = std::find_if(there.begin(), there.end(),
                                         [&](const Copied& c) { return c.addr == b.addr && c.bytes >= b.bytes.size(); });
            if (it != there.end()) {
                b.copy_at = it->at;
                continue;
            }
            if (g_copy.buffer == VK_NULL_HANDLE) {
                const VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
                if (g_copy_failed) return;
                if ((!g_vk->create_buffer(kCopyBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, host | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, g_copy) &&
                     !g_vk->create_buffer(kCopyBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, host, g_copy)) || !g_copy.mapped) {
                    g_copy_failed = true;
                    MLR_LOGW(kTag, "Draw inputs: no memory for what the GPU reads; only the CPU's side is written");
                    return;
                }
            }
            GpuBytes g;
            if (!find_gpu_bytes(b.addr, b.bytes.size(), g)) continue;
            if (g_copy_next + b.bytes.size() > kCopyBytes) g_copy_next = 0;
            const VkBufferCopy c{g.offset, g_copy_next, b.bytes.size()};
            vkCmdCopyBuffer(cb->cmd, g.buffer, g_copy.buffer, 1, &c);
            b.copy_at = static_cast<uint32_t>(g_copy_next);
            there.push_back({b.addr, b.bytes.size(), b.copy_at});
            g_copy_next = (g_copy_next + b.bytes.size() + 63) & ~VkDeviceSize{63};
        }
    }
    if (there.empty()) return;
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cb->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
}

// Commit of a command buffer, after its number was given. Caller holds g_submit_mtx.
void on_commit(const MlrMTLCommandBuffer* cb) MLR_REQUIRES(g_submit_mtx) {
    if (!g_on.load(std::memory_order_relaxed)) return;
    std::lock_guard lock(g_mtx);
    for (Draw& d : g_ring) {
        if (d.cb == cb && d.seq == 0) d.seq = cb->submit_seq;
    }
}

// Reads the bytes of the draws the GPU has finished once more. g_mtx held.
void check() {
    const uint64_t done = g_completed_seq.load(std::memory_order_acquire);
    for (Draw& d : g_ring) {
        if (d.checked || d.seq == 0 || d.seq > done) continue;
        d.checked = true;
        const auto first_other = [](const std::vector<uint8_t>& x, const std::vector<uint8_t>& y) {
            return static_cast<size_t>(std::mismatch(x.begin(), x.begin() + std::min(x.size(), y.size()), y.begin()).first - x.begin());
        };
        for (Block& b : d.blocks) {
            if (b.copy_at != UINT32_MAX) {
                const uint8_t* p = static_cast<const uint8_t*>(g_copy.mapped) + b.copy_at;
                std::vector<uint8_t> gpu(p, p + b.bytes.size());
                ++g_compared;
                b.gpu = gpu == b.bytes ? Block::kSame : Block::kOther;
                if (b.gpu == Block::kOther) {
                    if (++g_other <= 20) {
                        MLR_LOGW(kTag, "Draw inputs: frame %llu, draw %u: the GPU read other bytes of %s (0x%llx, %zu bytes) than the CPU "
                                 "saw at the draw, from byte %zu on", static_cast<unsigned long long>(d.frame), d.nth, b.where.c_str(),
                                 static_cast<unsigned long long>(b.addr), b.bytes.size(), first_other(gpu, b.bytes));
                    }
                    b.gpu_bytes = std::move(gpu);
                }
            }
            const std::vector<uint8_t> now = read_bytes(b.addr, static_cast<uint32_t>(b.bytes.size()));
            if (now == b.bytes) continue;
            d.changed += (d.changed.empty() ? "" : ",") + b.where + ":" +
                         (now.size() < b.bytes.size() ? "gone" : std::to_string(first_other(now, b.bytes)));
        }
    }
}

// Its own thread: some MiB of text on /sdcard.
void write_file(std::string path, uint64_t frame, std::string why, std::vector<Draw> draws) {
    FILE* f = std::fopen(path.c_str(), "w");
    if (!f) {
        MLR_LOGW(kTag, "Draw inputs: cannot write %s (errno %d)", path.c_str(), errno);
        return;
    }
    std::fprintf(f, "# machlator draw inputs: %s, frame %llu; %zu draws\n# D <frame> <submission> <n> <changed before the GPU was "
                 "done: block:first byte> | <draw>\n# B <where> <address> <bytes> <the GPU's copy: - none, same, other> #<n> : <words> "
                 "(without words: those of the #n above)\n# G <where> : <words the GPU read, for \"other\">\n# T <where> <id> <registrations> <state> "
                 "<VkFormat> <w>x<h>x<layers> <levels> <view level>+<levels> <image> <live since frame>\n# S <where> <sampler>\n"
                 "# H <image> <history>\n", why.c_str(), static_cast<unsigned long long>(frame), draws.size());
    std::vector<VkImage> images;
    std::map<std::vector<uint8_t>, size_t> known;  // most blocks are the same in every frame
    const auto words = [f](const std::vector<uint8_t>& bytes) {
        for (size_t i = 0; i + 4 <= bytes.size(); i += 4) {
            uint32_t w = 0;
            std::memcpy(&w, bytes.data() + i, 4);
            std::fprintf(f, " %x", w);
        }
        std::fputc('\n', f);
    };
    for (const Draw& d : draws) {
        std::fprintf(f, "D %llu %llu %u %s | %s\n", static_cast<unsigned long long>(d.frame), static_cast<unsigned long long>(d.seq),
                     d.nth, !d.checked ? "?" : d.changed.empty() ? "-" : d.changed.c_str(), d.what.c_str());
        for (const Block& b : d.blocks) {
            const auto [it, fresh] = known.try_emplace(b.bytes, known.size() + 1);
            std::fprintf(f, "B %s %llx %zu %s #%zu", b.where.c_str(), static_cast<unsigned long long>(b.addr), b.bytes.size(),
                         b.gpu == Block::kSame ? "same" : b.gpu == Block::kOther ? "other" : "-", it->second);
            if (fresh) {
                std::fputs(" :", f);
                words(b.bytes);
            } else {
                std::fputc('\n', f);
            }
            if (b.gpu == Block::kOther) {
                std::fprintf(f, "G %s :", b.where.c_str());
                words(b.gpu_bytes);
            }
        }
        for (const Bound& b : d.bound) {
            if (desc_tables::is_sampler(b.id)) {
                std::fprintf(f, "S %s %llx\n", b.where.c_str(), static_cast<unsigned long long>(b.id));
                continue;
            }
            const SlotDiag& s = b.slot;
            std::fprintf(f, "T %s %llx %u %u %u %ux%ux%u %u %u+%u %llx %llu\n", b.where.c_str(), static_cast<unsigned long long>(b.id),
                         s.generation, s.state, s.vk_fmt, s.w, s.h, s.layers, s.mips, b.view_mip, b.view_levels,
                         static_cast<unsigned long long>(tex_hist::key_of(b.image)), static_cast<unsigned long long>(s.live_frame));
            if (b.image != VK_NULL_HANDLE && std::find(images.begin(), images.end(), b.image) == images.end()) images.push_back(b.image);
        }
    }
    for (const VkImage i : images) {
        for (const std::string& l : tex_hist::describe(i)) {
            std::fprintf(f, "H %llx %s\n", static_cast<unsigned long long>(tex_hist::key_of(i)), l.c_str());
        }
    }
    std::fclose(f);
    MLR_LOGI(kTag, "Draw inputs: %zu draws of the last frames written to %s (%s)", draws.size(), path.c_str(), why.c_str());
}

// g_mtx held.
void write(uint64_t frame, const char* why) {
    if (g_files >= kMaxFiles || g_dir.empty() || g_ring.empty()) return;
    ++g_files;
    g_written = frame;
    check();
    MLR_LOGI(kTag, "Draw inputs: %llu block(s) compared with what the GPU read, %llu different; frame %llu is one %s the copies",
             static_cast<unsigned long long>(g_compared), static_cast<unsigned long long>(g_other), static_cast<unsigned long long>(frame),
             copy_frame(frame) ? "with" : "without");
    std::thread(write_file, g_dir + "/" + kFile + "_f" + std::to_string(frame) + "_" + why + ".txt", frame, std::string(why),
                std::vector<Draw>(g_ring.begin(), g_ring.end())).detach();
}

// flash_probe: a part of the shown picture `frame` is white, or no longer (`over`).
void on_white(uint64_t frame, bool over) {
    if (!g_on.load(std::memory_order_relaxed)) return;
    std::lock_guard lock(g_mtx);
    if (g_written && frame < g_written + kFrames / 2) return;  // the file before holds most of the same frames
    write(frame, over ? "over" : "white");
}

// frame_probe, some frames after the probed one. Its lock is held.
void on_probe(uint64_t frame) {
    if (!g_on.load(std::memory_order_relaxed)) return;
    std::lock_guard lock(g_mtx);
    write(frame, "probe");
}

// After every present.
void on_present(uint64_t frame) {
    if (!g_on.load(std::memory_order_relaxed)) return;
    std::lock_guard lock(g_mtx);
    check();
    if (g_now_at == 0 || mono_now_ns() < g_now_at) return;
    g_now_at = 0;
    write(frame, "now");
}
}  // namespace draw_inputs
