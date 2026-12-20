// metal_runtime.cpp, part: MTLHeap placement and the texture memory pool.
// heapmem (placement and aliasing, P6) and texmem (texture memory pool, P10).
// Included by metal_runtime.cpp inside its anonymous namespace, at this point of the file: one translation unit,
// so everything above in metal_runtime.cpp and its earlier parts is visible here (docs/runtime-audit.md,
// phase 5: split without changing the compiled code).

// --- Metal heaps: placement and aliasing (docs/optimization-audit-4.md, P6) -------------------------
// Up to 0.1.176 every resource made from an MTLHeap had its own VkDeviceMemory and makeAliasable did nothing, so the
// game's aliasing plan cost its full size: in log 204159 (M4) heap resources held 977 MiB against 772 MiB of heaps,
// 220.7 MiB of them in 146 resources the game had made aliasable and kept using (it builds the plan once: all 271
// makeAliasable calls came in the first seconds). Now a resource from an automatic heap (MTLHeapTypeAutomatic) is bound
// into memory blocks that heap owns:
// - blocks of up to kChunk (a smaller heap: its declared size; a larger resource: its own size), allocated when the
//   resource fits none of the heap's blocks of its memory type (the type it would get on its own);
// - first fit in the block's free list, at the resource's alignment and bufferImageGranularity;
// - makeAliasable gives the range back at once (Metal: later allocations from the heap may alias the resource). The
//   game orders GPU work on aliased resources itself, and the runtime's barriers are global memory barriers, not per
//   resource, so nothing in the runtime depends on two resources having different memory;
// - a released resource gives its range back when it is destroyed (after its RetireTicket: the GPU is done with it). A
//   block with nothing bound is freed once its heap is gone, or at once when it lies beyond the heap's declared size.
// A new buffer whose range overlaps a resource made aliasable but still alive is not zeroed: the memset / GPU fill
// would land before GPU work still using the old resource (Metal does not clear heap memory either).
// Placement heaps (explicit offsets) and sparse heaps keep one allocation per resource (the game makes neither).
// EXPERIMENTAL, off by default: 0.1.177 / 0.1.178 had it on and a run showed garbage on world textures (log 212245,
// docs/optimization-audit-4.md P6). Marker machlator_heap_placement turns placement on, the word "alias" in it also
// makeAliasable; the "Heap makeAliasable" / "Heap alias use" lines say what the game aliases with what.
namespace heapmem {

constexpr VkDeviceSize kChunk = 32ULL << 20;
constexpr VkDeviceSize kPage = 4096;

VkDeviceSize round_up(VkDeviceSize v, VkDeviceSize a) { return a > 1 ? (v + a - 1) / a * a : v; }

// What a placed resource is (the aliasing log): 'B' buffer (usage = MTLResourceOptions) or 'T' texture
// (usage = MTLTextureUsage).
struct Desc {
    char kind = '?';
    uint64_t fmt = 0, usage = 0;
    uint32_t w = 0, h = 0, mips = 0, layers = 0;
};
std::string desc_str(const Desc& d, VkDeviceSize size) {
    char b[160];
    if (d.kind == 'T') {
        std::snprintf(b, sizeof(b), "texture %s %ux%u mips %u layers %u usage 0x%llx (%.2f MiB)",
                      mtl_pixel_format_name(d.fmt), d.w, d.h, d.mips, d.layers,
                      static_cast<unsigned long long>(d.usage), static_cast<double>(size) / (1024.0 * 1024.0));
    } else if (d.kind == 'B') {
        std::snprintf(b, sizeof(b), "buffer options 0x%llx (%.2f MiB)", static_cast<unsigned long long>(d.usage),
                      static_cast<double>(size) / (1024.0 * 1024.0));
    } else {
        std::snprintf(b, sizeof(b), "resource (%.2f MiB)", static_cast<double>(size) / (1024.0 * 1024.0));
    }
    return b;
}
// The range of a resource made aliasable while it is still alive.
struct AliasRange {
    VkDeviceSize begin = 0, end = 0;
    Desc desc;
};

struct Block {
    VkDeviceMemory mem = VK_NULL_HANDLE;
    uint32_t type = 0;
    VkDeviceSize size = 0;
    void* mapped = nullptr;
    bool overflow = false;  // beyond the heap's declared size: freed as soon as nothing is bound to it
    uint32_t bound = 0;     // Vulkan objects bound to it, aliasable ones included
    uint64_t base_bda = 0;  // placement heap: device address of offset 0 (from its first buffer), 0 = not known yet
    std::map<VkDeviceSize, VkDeviceSize> free;  // offset -> length, coalesced
    std::vector<AliasRange> alias_live;         // aliasable resources still alive
};
struct Heap {
    VkDeviceSize declared = 0, chunk = 0, block_bytes = 0;
    bool dead = false;  // the game released the MTLHeap; resources made from it may live on
    bool placement = false;  // MTLHeapTypePlacement: buffers at the game's offsets in one block per memory type
    std::vector<std::unique_ptr<Block>> blocks;
    // Diagnostics ("Heap memory per heap"): creation order, MTLStorageMode, resources alive, bytes of ranges they hold;
    // new blocks beyond the declared size because the heap's resources already filled it (Metal would have answered
    // nil) or although they did not (free space too fragmented, or another memory type).
    uint32_t id = 0;
    uint64_t storage = 0;
    uint32_t res = 0;
    VkDeviceSize held = 0, peak_held = 0;
    uint64_t over_full = 0, over_frag = 0;
};
// A placed resource. Owned by g_placed until take(), then by the release path until give_back().
struct Placed {
    std::shared_ptr<Heap> heap;
    Block* block = nullptr;
    VkDeviceSize off = 0, size = 0;
    bool returned = false;  // makeAliasable gave the range back
    Desc desc;
    bool fixed = false;     // at the game's offset in a placement heap: no free list, overlaps are the game's plan
};
struct Stats {
    uint64_t heaps = 0;                                         // automatic heaps alive
    uint64_t live = 0, held_bytes = 0;                          // placed resources alive / bytes of ranges they hold
    uint64_t placed = 0, placed_bytes = 0;                      // over the run
    uint64_t blocks = 0, block_bytes = 0, free_bytes = 0, overflow_bytes = 0, blocks_freed = 0;
    uint64_t alias_ranges = 0, alias_bytes = 0;                 // ranges makeAliasable gave back (run)
    uint64_t over_alias = 0, over_alias_bytes = 0;              // placements over a live aliasable resource (run)
    uint64_t fb_heap = 0, fb_dedicated = 0, fb_alloc = 0, fb_map = 0, prefers_dedicated = 0, errors = 0;
    // Placement heaps (MTLHeapTypePlacement): heaps alive, their blocks, buffers at the game's offsets (alive / run),
    // and what kept its own memory: textures, an offset the buffer's alignment does not allow, past the heap's end,
    // block allocation / mapping failed; device addresses not at block base + offset.
    uint64_t pheaps = 0, pblocks = 0, pblock_bytes = 0, plive = 0, pplaced = 0;
    uint64_t pfb_tex = 0, pfb_align = 0, pfb_end = 0, pfb_alloc = 0, pbda_bad = 0;
};

std::atomic<bool> g_on{false};     // MetalDebugOptions::heap_placement (marker machlator_heap_placement)
std::atomic<bool> g_alias{false};  // MetalDebugOptions::heap_aliasing (the word "alias" in that marker)
std::atomic<bool> g_small_chunks{false};  // MetalDebugOptions::heap_small_blocks (the low-memory default)
std::atomic<bool> g_any{false};  // something was placed: the release path and makeAliasable look resources up
std::mutex g_mtx;                // guards everything below; taken after g_vk_cmd_mtx, never before it
std::unordered_map<const void*, std::shared_ptr<Heap>> g_heaps;  // automatic MTLHeaps the game holds
std::unordered_map<uint64_t, Placed> g_placed;                    // VkBuffer / VkImage handle -> its range
Stats g_st;
thread_local const void* t_heap = nullptr;  // the MTLHeap a resource is being made from (heap_new_buf / heap_new_tex)
// The resource being made from t_heap takes memory the heap has handed out many times before (Heap::take_fresh): on a Mac
// it holds what the resource before it left there, so it is not zeroed here either.
thread_local bool t_stale_ok = false;
// -[MTLHeap newBufferWithLength:options:offset:] / newTextureWithDescriptor:offset: (FixedScope): the game's offset.
thread_local bool t_fixed = false;
thread_local uint64_t t_fixed_off = 0;
std::atomic<bool> g_placement_heaps{true};  // placement heaps honoured (off: every resource its own memory, as before)
struct FixedScope {
    explicit FixedScope(uint64_t off) {
        t_fixed = true;
        t_fixed_off = off;
    }
    ~FixedScope() { t_fixed = false; }
    FixedScope(const FixedScope&) = delete;
    FixedScope& operator=(const FixedScope&) = delete;
};
thread_local bool t_over_alias = false;     // this thread's last placement overlaps a live aliasable resource
thread_local uint64_t t_last_handle = 0;    // ... its handle, and the aliasable resources it overlaps (log)
thread_local std::string t_over_what;

// Sets t_heap for the duration of a heap's newBuffer / newTexture call.
struct Scope {
    const void* prev;
    explicit Scope(const void* heap, bool stale_ok = false) : prev(t_heap) {
        t_heap = heap;
        t_stale_ok = stale_ok;
    }
    ~Scope() {
        t_heap = prev;
        t_stale_ok = false;
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
};

uint64_t handle_of(VkBuffer b) { return reinterpret_cast<uint64_t>(b); }
uint64_t handle_of(VkImage i) { return reinterpret_cast<uint64_t>(i); }

bool take_range(Block& b, VkDeviceSize size, VkDeviceSize align, VkDeviceSize& off) {
    for (auto it = b.free.begin(); it != b.free.end(); ++it) {
        const VkDeviceSize s = it->first, end = it->first + it->second;
        const VkDeviceSize a = round_up(s, align);
        if (a >= end || end - a < size) continue;
        b.free.erase(it);
        if (a > s) b.free[s] = a - s;
        if (a + size < end) b.free[a + size] = end - (a + size);
        off = a;
        g_st.free_bytes -= size;
        return true;
    }
    return false;
}

void give_range(Block& b, VkDeviceSize off, VkDeviceSize size) {
    VkDeviceSize begin = off, end = off + size;
    auto next = b.free.lower_bound(off);
    const bool overlaps_next = next != b.free.end() && next->first < end;
    const bool overlaps_prev = next != b.free.begin() && std::prev(next)->first + std::prev(next)->second > begin;
    if (overlaps_next || overlaps_prev || end > b.size) {
        if (g_st.errors++ < 8) {
            MLR_LOGE(kTag, "Heap memory: range +0x%llx (%llu B) of a %llu B block is already free; left as it is",
                     static_cast<unsigned long long>(off), static_cast<unsigned long long>(size),
                     static_cast<unsigned long long>(b.size));
        }
        return;
    }
    if (next != b.free.begin()) {
        auto prev = std::prev(next);
        if (prev->first + prev->second == begin) {
            begin = prev->first;
            b.free.erase(prev);
        }
    }
    if (next != b.free.end() && next->first == end) {
        end = next->first + next->second;
        b.free.erase(next);
    }
    b.free[begin] = end - begin;
    g_st.free_bytes += size;
}

void free_block(Heap& h, Block* b) {
    VkDeviceSize free_sum = 0;
    for (const auto& [o, l] : b->free) free_sum += l;
    if (free_sum != b->size && g_st.errors++ < 8) {
        MLR_LOGE(kTag, "Heap memory: block of %llu B freed with %llu B in its free list (%zu ranges)",
                 static_cast<unsigned long long>(b->size), static_cast<unsigned long long>(free_sum), b->free.size());
    }
    g_st.free_bytes -= std::min<uint64_t>(g_st.free_bytes, free_sum);
    g_vk->free_block(b->mem, b->size, b->mapped != nullptr);
    if (h.placement) {
        if (g_st.pblocks) --g_st.pblocks;
        g_st.pblock_bytes -= std::min<uint64_t>(g_st.pblock_bytes, b->size);
    } else {
        if (g_st.blocks) --g_st.blocks;
        g_st.block_bytes -= std::min<uint64_t>(g_st.block_bytes, b->size);
    }
    if (b->overflow) g_st.overflow_bytes -= std::min<uint64_t>(g_st.overflow_bytes, b->size);
    ++g_st.blocks_freed;
    h.block_bytes -= std::min<VkDeviceSize>(h.block_bytes, b->size);
    for (size_t i = 0; i < h.blocks.size(); ++i) {
        if (h.blocks[i].get() == b) {
            h.blocks.erase(h.blocks.begin() + static_cast<std::ptrdiff_t>(i));
            break;
        }
    }
}

// Frees `b` when nothing is bound to it and it no longer counts as the heap's reserved memory.
void drop_block_if_idle(Heap& h, Block* b) {
    if (b->bound == 0 && (h.dead || b->overflow)) free_block(h, b);
}

void unplace_locked(Placed& p) {
    if (!p.block) return;
    Block& b = *p.block;
    if (p.heap->res) --p.heap->res;
    if (p.fixed) {
        if (g_st.plive) --g_st.plive;
        if (b.bound) --b.bound;
        drop_block_if_idle(*p.heap, p.block);
        p.block = nullptr;
        p.heap.reset();
        return;
    }
    if (!p.returned) {
        give_range(b, p.off, p.size);
        g_st.held_bytes -= std::min<uint64_t>(g_st.held_bytes, p.size);
        p.heap->held -= std::min<VkDeviceSize>(p.heap->held, p.size);
    } else {
        auto& al = b.alias_live;
        for (size_t i = 0; i < al.size(); ++i) {
            if (al[i].begin == p.off && al[i].end == p.off + p.size) {
                al[i] = al.back();
                al.pop_back();
                break;
            }
        }
    }
    if (g_st.live) --g_st.live;
    if (b.bound) --b.bound;
    drop_block_if_idle(*p.heap, p.block);
    p.block = nullptr;
    p.heap.reset();
}

// Placement heaps (MTLHeapTypePlacement). Death Stranding's D3D12-style renderer makes 64 / 128 MiB placement heaps,
// one buffer over each whole heap (made aliasable at once) and thousands of buffers inside them at its own offsets,
// and addresses data as whole-heap buffer + offset (its kernels' constants lie at such addresses: 0.4.36 log 234025).
// Up to 0.4.39 every buffer had memory of its own, so what reached a placed buffer (a copy into it, its contents)
// never appeared at heap + offset, and the other way round. Now a buffer made with -newBufferWithLength:options:offset:
// is bound at that offset of one block per memory type that spans the heap: the buffers of a heap share memory as on a
// Mac. Not zeroed (Metal does not clear heap memory, and zeroing would wipe what the overlapping buffers hold).
// Textures keep memory of their own: an image over memory other data was written to would read through stale
// compression metadata on Adreno.
void add_span_locked(const Heap& h, uint64_t handle, VkDeviceSize off, VkDeviceSize size, char kind, const Desc& d);
bool place_fixed_locked(const std::shared_ptr<Heap>& hp, const vk::MemoryPlaceRequest& r, vk::MemoryPlacement& out) {
    Heap& h = *hp;
    if (!r.is_buffer || !t_fixed) {
        ++g_st.pfb_tex;
        return false;
    }
    const VkDeviceSize off = t_fixed_off;
    const VkDeviceSize align = std::max<VkDeviceSize>(1, r.req.alignment);
    const VkDeviceSize bsize = round_up(h.declared + (1ULL << 20), kPage);  // slack for a rounded-up last buffer
    auto log_fb = [&](const char* why) {
        static uint32_t s_n = 0;
        if (s_n++ < 12) {
            MLR_LOGW(kTag, "Placement heap %u (%.1f MiB): buffer of %llu B at +0x%llx keeps its own memory (%s, "
                     "alignment %llu)", h.id, static_cast<double>(h.declared) / (1024.0 * 1024.0),
                     static_cast<unsigned long long>(r.req.size), static_cast<unsigned long long>(off), why,
                     static_cast<unsigned long long>(align));
        }
    };
    if (off % align != 0) {
        ++g_st.pfb_align;
        log_fb("offset not at the buffer's alignment");
        return false;
    }
    if (off + r.req.size > bsize) {
        ++g_st.pfb_end;
        log_fb("past the heap's end");
        return false;
    }
    Block* blk = nullptr;
    for (auto& b : h.blocks) {
        if (b->type == r.mem_type) {
            blk = b.get();
            break;
        }
    }
    if (!blk) {
        auto nb = std::make_unique<Block>();
        if (!g_vk->allocate_block(bsize, r.mem_type, nb->mem)) {
            ++g_st.pfb_alloc;
            log_fb("block allocation failed");
            return false;
        }
        nb->type = r.mem_type;
        nb->size = bsize;
        nb->free[0] = bsize;  // never taken from: free_block finds it whole
        g_st.free_bytes += bsize;
        h.block_bytes += bsize;
        ++g_st.pblocks;
        g_st.pblock_bytes += bsize;
        blk = nb.get();
        h.blocks.push_back(std::move(nb));
        if (h.blocks.size() > 1) {
            static uint32_t s_n = 0;
            if (s_n++ < 8) {
                MLR_LOGW(kTag, "Placement heap %u: a second memory type (%u) - its buffers do not share memory with "
                         "the first type's", h.id, r.mem_type);
            }
        }
    }
    if (r.need_map && !blk->mapped) {
        blk->mapped = g_vk->map_block(blk->mem, blk->size);
        if (!blk->mapped) {
            ++g_st.pfb_alloc;
            log_fb("mapping failed");
            drop_block_if_idle(h, blk);
            return false;
        }
    }
    ++blk->bound;
    t_over_alias = true;  // not zeroed
    t_last_handle = 0;    // no "Heap alias use" line
    auto [it, inserted] = g_placed.try_emplace(r.handle);
    if (!inserted) unplace_locked(it->second);
    Placed p;
    p.heap = hp;
    p.block = blk;
    p.off = off;
    p.size = r.req.size;
    p.fixed = true;
    it->second = std::move(p);
    add_span_locked(h, r.handle, off, r.req.size, 'B', Desc{});  // overlap audit (0.4.48)
    ++h.res;
    ++g_st.plive;
    ++g_st.pplaced;
    g_any.store(true, std::memory_order_relaxed);
    out.memory = blk->mem;
    out.offset = off;
    out.mapped = blk->mapped ? static_cast<uint8_t*>(blk->mapped) + off : nullptr;
    return true;
}

// After a buffer was placed at the game's offset: its device address must be the block's base + offset (the game adds
// offsets to the whole-heap buffer's address). Vulkan does not promise it; Turnip and Adreno's driver give it.
void note_bda(uint64_t handle, uint64_t addr) {
    if (!handle || !addr || !g_any.load(std::memory_order_relaxed)) return;
    std::lock_guard lk(g_mtx);
    auto it = g_placed.find(handle);
    if (it == g_placed.end() || !it->second.fixed || !it->second.block) return;
    Block& b = *it->second.block;
    const uint64_t base = addr - it->second.off;
    if (b.base_bda == 0) {
        b.base_bda = base;
    } else if (b.base_bda != base) {
        if (g_st.pbda_bad++ < 8) {
            MLR_LOGE(kTag, "Placement heap %u: buffer at +0x%llx has device address 0x%llx, not block base 0x%llx + "
                     "offset: the game's addresses miss it", it->second.heap ? it->second.heap->id : 0,
                     static_cast<unsigned long long>(it->second.off), static_cast<unsigned long long>(addr),
                     static_cast<unsigned long long>(b.base_bda));
        }
    }
}

// Placement heap overlaps (0.4.48, Death Stranding's distant terrain and cliffs blinking): the game's own plan of a
// placement heap, buffers at its offsets and textures at theirs (textures have memory of their own here, so a texture
// and a buffer the game put over the same bytes do not share them as on a Mac). Each new range is checked against the
// live ones of its heap: texture over buffer, buffer over texture, texture over texture, buffer over buffer; the buffers
// that span (most of) the heap are left out (every range lies inside them). Counted, and the first ones logged.
struct Span {
    VkDeviceSize off = 0, end = 0;
    char kind = '?';
    Desc desc;
    bool whole = false;  // a buffer over half the heap or more
};
struct SpanSet {
    std::multimap<VkDeviceSize, uint64_t> by_off;  // offset -> handle
    std::unordered_map<uint64_t, Span> spans;     // handle -> range
    VkDeviceSize max_len = 0;                     // longest non-whole range (how far back an overlap can start)
};
std::unordered_map<uint32_t, SpanSet> g_spans;        // heap id -> its live ranges (under g_mtx)
std::unordered_map<uint64_t, uint32_t> g_span_heap;   // handle -> heap id
struct OverlapStats {
    uint64_t tb = 0, bt = 0, tt = 0, bb = 0;          // new texture over buffer, buffer over texture, ...
    uint64_t tb_bytes = 0, bt_bytes = 0, tt_bytes = 0;
    uint64_t textures = 0, logged = 0;
};
OverlapStats g_ov;

void remove_span_locked(uint64_t handle) {
    auto hit = g_span_heap.find(handle);
    if (hit == g_span_heap.end()) return;
    auto sit = g_spans.find(hit->second);
    if (sit != g_spans.end()) {
        SpanSet& ss = sit->second;
        auto it = ss.spans.find(handle);
        if (it != ss.spans.end()) {
            auto [b, e] = ss.by_off.equal_range(it->second.off);
            for (auto i = b; i != e; ++i) {
                if (i->second == handle) {
                    ss.by_off.erase(i);
                    break;
                }
            }
            ss.spans.erase(it);
        }
        if (ss.spans.empty()) g_spans.erase(sit);
    }
    g_span_heap.erase(hit);
}

void add_span_locked(const Heap& h, uint64_t handle, VkDeviceSize off, VkDeviceSize size, char kind, const Desc& d) {
    if (!handle || size == 0) return;
    remove_span_locked(handle);
    SpanSet& ss = g_spans[h.id];
    Span s;
    s.off = off;
    s.end = off + size;
    s.kind = kind;
    s.desc = d;
    s.desc.kind = kind;
    s.whole = kind == 'B' && size >= h.declared / 2;
    if (!s.whole) {
        auto it = ss.by_off.lower_bound(off > ss.max_len ? off - ss.max_len : 0);
        for (; it != ss.by_off.end() && it->first < s.end; ++it) {
            auto oit = ss.spans.find(it->second);
            if (oit == ss.spans.end()) continue;
            const Span& o = oit->second;
            if (o.whole || o.end <= off) continue;
            const VkDeviceSize ov = std::min(o.end, s.end) - std::max(o.off, off);
            if (kind == 'T' && o.kind == 'B') {
                ++g_ov.tb;
                g_ov.tb_bytes += ov;
            } else if (kind == 'B' && o.kind == 'T') {
                ++g_ov.bt;
                g_ov.bt_bytes += ov;
            } else if (kind == 'T' && o.kind == 'T') {
                ++g_ov.tt;
                g_ov.tt_bytes += ov;
            } else {
                ++g_ov.bb;
            }
            if (kind != o.kind || kind == 'T') {
                if (g_ov.logged < 40) {
                    ++g_ov.logged;
                    MLR_LOGI(kTag, "Placement heap overlap #%llu: heap %u (%.1f MiB) new %s at +0x%llx over %s at +0x%llx "
                             "(%llu B shared)%s", static_cast<unsigned long long>(g_ov.logged), h.id,
                             static_cast<double>(h.declared) / (1024.0 * 1024.0), desc_str(s.desc, size).c_str(),
                             static_cast<unsigned long long>(off), desc_str(o.desc, o.end - o.off).c_str(),
                             static_cast<unsigned long long>(o.off), static_cast<unsigned long long>(ov),
                             kind != o.kind ? " - TEXTURE AND BUFFER: separate memory here, the same bytes on a Mac" : "");
                }
            }
        }
        ss.max_len = std::max(ss.max_len, size);
    }
    ss.by_off.emplace(off, handle);
    ss.spans.emplace(handle, s);
    g_span_heap[handle] = h.id;
}

// -[MTLHeap newTextureWithDescriptor:offset:] of a placement heap made a texture with memory of its own: its range in
// the game's plan (`size` = what heapTextureSizeAndAlignWithDescriptor: told the game).
void note_tex_span(const void* heap, uint64_t handle, uint64_t off, uint64_t size, const Desc& d) {
    if (!heap || !handle) return;
    std::lock_guard lk(g_mtx);
    auto hit = g_heaps.find(heap);
    if (hit == g_heaps.end() || !hit->second->placement) return;
    ++g_ov.textures;
    add_span_locked(*hit->second, handle, off, size, 'T', d);
}

// -[MTLBuffer heapOffset] of a buffer placed at the game's offset (0 otherwise).
uint64_t fixed_offset(uint64_t handle) {
    if (!handle || !g_any.load(std::memory_order_relaxed)) return 0;
    std::lock_guard lk(g_mtx);
    auto it = g_placed.find(handle);
    return it != g_placed.end() && it->second.fixed ? it->second.off : 0;
}

// MemoryPlacer::place (ctx = the MTLHeap).
bool place(void* ctx, const vk::MemoryPlaceRequest& r, vk::MemoryPlacement& out) {
    std::lock_guard lk(g_mtx);
    t_over_alias = false;
    auto hit = g_heaps.find(ctx);
    if (hit == g_heaps.end()) {
        ++g_st.fb_heap;  // not an automatic heap, or placement is off
        return false;
    }
    if (r.requires_dedicated) {
        ++g_st.fb_dedicated;
        return false;
    }
    if (r.prefers_dedicated) ++g_st.prefers_dedicated;
    const std::shared_ptr<Heap> hp = hit->second;
    Heap& h = *hp;
    if (h.placement) return place_fixed_locked(hp, r, out);
    const VkDeviceSize gran = g_vk->buffer_image_granularity();
    const VkDeviceSize align = std::max<VkDeviceSize>(std::max<VkDeviceSize>(1, r.req.alignment), gran);
    const VkDeviceSize size = round_up(std::max<VkDeviceSize>(1, r.req.size), gran);
    Block* blk = nullptr;
    VkDeviceSize off = 0;
    for (auto& b : h.blocks) {
        if (b->type == r.mem_type && take_range(*b, size, align, off)) {
            blk = b.get();
            break;
        }
    }
    if (!blk) {
        // The rest of the declared size in chunks; a resource larger than that gets a block of its own size.
        const VkDeviceSize remain = h.declared > h.block_bytes ? h.declared - h.block_bytes : 0;
        const VkDeviceSize bsize = std::max(std::min(h.chunk, remain), round_up(size, kPage));
        auto nb = std::make_unique<Block>();
        if (!g_vk->allocate_block(bsize, r.mem_type, nb->mem)) {
            ++g_st.fb_alloc;
            return false;
        }
        nb->type = r.mem_type;
        nb->size = bsize;
        nb->overflow = h.block_bytes + bsize > h.declared;
        if (nb->overflow) ++(h.held + size > h.declared ? h.over_full : h.over_frag);
        nb->free[0] = bsize;
        h.block_bytes += bsize;
        ++g_st.blocks;
        g_st.block_bytes += bsize;
        g_st.free_bytes += bsize;
        if (nb->overflow) g_st.overflow_bytes += bsize;
        blk = nb.get();
        h.blocks.push_back(std::move(nb));
        take_range(*blk, size, align, off);  // offset 0 of an empty block: always fits
    }
    if (r.need_map && !blk->mapped) {
        blk->mapped = g_vk->map_block(blk->mem, blk->size);
        if (!blk->mapped) {
            give_range(*blk, off, size);
            ++g_st.fb_map;
            drop_block_if_idle(h, blk);
            return false;
        }
    }
    ++blk->bound;
    bool over_alias = false;
    t_over_what.clear();
    for (const AliasRange& a : blk->alias_live) {
        if (off < a.end && a.begin < off + size) {
            if (over_alias) t_over_what += "; ";
            over_alias = true;
            if (t_over_what.size() < 600) {
                t_over_what += desc_str(a.desc, a.end - a.begin);
                char o[48];
                std::snprintf(o, sizeof(o), " at +0x%llx", static_cast<unsigned long long>(a.begin));
                t_over_what += o;
            }
        }
    }
    if (over_alias) {
        ++g_st.over_alias;
        g_st.over_alias_bytes += size;
    }
    t_over_alias = over_alias;
    t_last_handle = r.handle;
    auto [it, inserted] = g_placed.try_emplace(r.handle);
    if (!inserted) {
        // A handle still in the table belongs to an object destroyed without take(): give its range back first.
        if (g_st.errors++ < 8) {
            MLR_LOGE(kTag, "Heap memory: handle 0x%llx placed again while still listed (destroyed without release)",
                     static_cast<unsigned long long>(r.handle));
        }
        unplace_locked(it->second);
    }
    it->second = Placed{hp, blk, off, size, false};
    ++h.res;
    h.held += size;
    h.peak_held = std::max(h.peak_held, h.held);
    ++g_st.live;
    g_st.held_bytes += size;
    ++g_st.placed;
    g_st.placed_bytes += size;
    g_any.store(true, std::memory_order_relaxed);
    out.memory = blk->mem;
    out.offset = off;
    out.mapped = blk->mapped ? static_cast<uint8_t*>(blk->mapped) + off : nullptr;
    return true;
}

// MemoryPlacer::cancel: the object could not be completed after place().
void cancel(void*, uint64_t handle) {
    std::lock_guard lk(g_mtx);
    auto it = g_placed.find(handle);
    if (it == g_placed.end()) return;
    Placed p = std::move(it->second);
    g_placed.erase(it);
    unplace_locked(p);
}

// Before a released buffer / image is destroyed: its placement leaves the table (the handle value may be reused by
// another thread as soon as the object is gone). Empty (block == nullptr) when it was not placed.
Placed take(uint64_t handle) {
    if (!handle || !g_any.load(std::memory_order_relaxed)) return {};
    std::lock_guard lk(g_mtx);
    remove_span_locked(handle);  // overlap audit: buffers and placement heap textures
    auto it = g_placed.find(handle);
    if (it == g_placed.end()) return {};
    Placed p = std::move(it->second);
    g_placed.erase(it);
    return p;
}

// After it was destroyed: its range (unless makeAliasable gave it back already) and its hold on the block.
void give_back(Placed& p) {
    if (!p.block) return;
    std::lock_guard lk(g_mtx);
    unplace_locked(p);
}

// After a heap resource was created: what it is (the aliasing log). Logs a placement over live aliasable resources.
void note_desc(uint64_t handle, const Desc& d) {
    if (!handle || !g_any.load(std::memory_order_relaxed)) return;
    std::lock_guard lk(g_mtx);
    auto it = g_placed.find(handle);
    if (it == g_placed.end()) return;
    it->second.desc = d;
    if (handle != t_last_handle || !t_over_alias) return;
    static uint32_t s_logged = 0;
    if (s_logged >= 400) return;
    ++s_logged;
    const Placed& p = it->second;
    MLR_LOGI(kTag, "Heap alias use #%u: heap %u (%.2f MiB) +0x%llx: new %s over %s", s_logged, p.heap->id,
             static_cast<double>(p.heap->declared) / (1024.0 * 1024.0), static_cast<unsigned long long>(p.off),
             desc_str(d, p.size).c_str(), t_over_what.c_str());
}

// -[MTLResource makeAliasable]: false = the resource was not placed or aliasing is off (nothing to give back).
bool make_aliasable(uint64_t handle) {
    if (!handle || !g_any.load(std::memory_order_relaxed)) return false;
    std::lock_guard lk(g_mtx);
    auto it = g_placed.find(handle);
    if (it == g_placed.end()) return false;
    Placed& p = it->second;
    if (p.returned) return true;
    if (p.fixed) {  // placement heap: the memory stays where the game put it (overlaps are its plan)
        p.returned = true;
        return true;
    }
    {
        static uint32_t s_logged = 0;
        if (s_logged < 400) {
            ++s_logged;
            MLR_LOGI(kTag, "Heap makeAliasable #%u: heap %u (%.2f MiB, %u resources, %.2f MiB held) +0x%llx: %s%s",
                     s_logged, p.heap->id, static_cast<double>(p.heap->declared) / (1024.0 * 1024.0), p.heap->res,
                     static_cast<double>(p.heap->held) / (1024.0 * 1024.0), static_cast<unsigned long long>(p.off),
                     desc_str(p.desc, p.size).c_str(),
                     g_alias.load(std::memory_order_relaxed) ? "" : " (aliasing off: memory kept)");
        }
    }
    if (!g_alias.load(std::memory_order_relaxed)) return false;
    p.returned = true;
    give_range(*p.block, p.off, p.size);
    p.block->alias_live.push_back(AliasRange{p.off, p.off + p.size, p.desc});
    g_st.held_bytes -= std::min<uint64_t>(g_st.held_bytes, p.size);
    p.heap->held -= std::min<VkDeviceSize>(p.heap->held, p.size);
    ++g_st.alias_ranges;
    g_st.alias_bytes += p.size;
    return true;
}

bool is_aliasable(uint64_t handle) {
    if (!handle || !g_any.load(std::memory_order_relaxed)) return false;
    std::lock_guard lk(g_mtx);
    auto it = g_placed.find(handle);
    return it != g_placed.end() && it->second.returned;
}

void heap_gone_locked(std::unordered_map<const void*, std::shared_ptr<Heap>>::iterator it) {
    std::shared_ptr<Heap> h = std::move(it->second);
    g_heaps.erase(it);
    if (h->placement) {
        if (g_st.pheaps) --g_st.pheaps;
    } else if (g_st.heaps) {
        --g_st.heaps;
    }
    h->dead = true;
    // Blocks nothing is bound to go now; the others when their last resource does (each Placed keeps the Heap).
    std::vector<Block*> idle;
    for (auto& b : h->blocks) {
        if (b->bound == 0) idle.push_back(b.get());
    }
    for (Block* b : idle) free_block(*h, b);
}

// -[MTLDevice newHeapWithDescriptor:] (type: MTLHeapType, 0 = automatic; storage: MTLStorageMode).
void heap_created(const void* heap, uint64_t type, uint64_t size, uint64_t storage) {
    static uint32_t s_next_id = 0;
    std::lock_guard lk(g_mtx);
    if (auto it = g_heaps.find(heap); it != g_heaps.end()) heap_gone_locked(it);  // address of a released heap
    ++s_next_id;
    if (type == 1 && size != 0 && g_placement_heaps.load(std::memory_order_relaxed)) {
        auto h = std::make_shared<Heap>();
        h->declared = size;
        h->chunk = round_up(size, kPage);
        h->id = s_next_id;
        h->storage = storage;
        h->placement = true;
        g_heaps.emplace(heap, std::move(h));
        ++g_st.pheaps;
        return;
    }
    if (!g_on.load(std::memory_order_relaxed) || type != 0 || size == 0) return;
    auto h = std::make_shared<Heap>();
    h->declared = size;
    // 16 MiB blocks when placement is the low-memory default (docs/memory-8gb.md): 42 heaps each leave up to a block of
    // tail free (110-147 MiB "free inside" in log 174552); a larger resource still gets a block of its own size.
    const VkDeviceSize chunk = g_small_chunks.load(std::memory_order_relaxed) ? (16ULL << 20) : kChunk;
    h->chunk = std::max<VkDeviceSize>(kPage, std::min<VkDeviceSize>(chunk, round_up(size, kPage)));
    h->id = s_next_id;
    h->storage = storage;
    g_heaps.emplace(heap, std::move(h));
    ++g_st.heaps;
}

// The heap object's destructor (the game released it).
void heap_gone(const void* heap) {
    std::lock_guard lk(g_mtx);
    if (auto it = g_heaps.find(heap); it != g_heaps.end()) heap_gone_locked(it);
}

// "Heap memory per heap", every 6th window (~1 min): the live automatic heaps grouped by declared size, so it shows
// where block memory goes beyond what the resources hold (fragmentation, memory types) and which heaps the game
// fills past their declared size (a Metal heap would answer nil there; this one never refuses).
void log_per_heap() {
    static uint32_t s_calls = 0;
    if (s_calls++ % 6 != 0) return;
    struct Cls {
        uint32_t heaps = 0, res = 0, blocks = 0, over_blocks = 0;
        uint64_t storages = 0;  // bit per MTLStorageMode
        uint32_t types = 0;     // bit per memory type of the blocks
        VkDeviceSize held = 0, peak = 0, block_bytes = 0, over_bytes = 0, free = 0, max_free = 0;
        uint64_t over_full = 0, over_frag = 0;
    };
    std::map<VkDeviceSize, Cls> by_size;  // declared size -> class
    {
        std::lock_guard lk(g_mtx);
        for (const auto& [ptr, hp] : g_heaps) {
            const Heap& h = *hp;
            Cls& c = by_size[h.declared];
            ++c.heaps;
            c.res += h.res;
            c.storages |= 1ULL << std::min<uint64_t>(h.storage, 63);
            c.held += h.held;
            c.peak += h.peak_held;
            c.over_full += h.over_full;
            c.over_frag += h.over_frag;
            for (const auto& b : h.blocks) {
                ++c.blocks;
                c.types |= 1u << std::min<uint32_t>(b->type, 31);
                c.block_bytes += b->size;
                if (b->overflow) {
                    ++c.over_blocks;
                    c.over_bytes += b->size;
                }
                for (const auto& [o, l] : b->free) {
                    c.free += l;
                    c.max_free = std::max(c.max_free, l);
                }
            }
        }
    }
    if (by_size.empty()) return;
    auto mib = [](uint64_t b) { return static_cast<double>(b) / (1024.0 * 1024.0); };
    std::string line;
    size_t part = 0;
    auto flush = [&](bool last) {
        if (line.empty() || (!last && line.size() < 1500)) return;
        MLR_LOGI(kTag, "Heap memory per heap (%zu)%s", ++part, line.c_str());
        line.clear();
    };
    for (auto it = by_size.rbegin(); it != by_size.rend(); ++it) {
        const Cls& c = it->second;
        char b[400];
        std::snprintf(b, sizeof(b),
                      " | %.2f MiB x%u st 0x%llx: res %u, held %.1f (peak sum %.1f), blocks %u %.1f MiB types 0x%x (beyond "
                      "declared %u %.1f MiB: %llu full / %llu fragmented), free %.1f (largest %.2f)",
                      mib(it->first), c.heaps, static_cast<unsigned long long>(c.storages), c.res, mib(c.held),
                      mib(c.peak), c.blocks, mib(c.block_bytes), c.types, c.over_blocks, mib(c.over_bytes),
                      static_cast<unsigned long long>(c.over_full), static_cast<unsigned long long>(c.over_frag),
                      mib(c.free), mib(c.max_free));
        line += b;
        flush(false);
    }
    flush(true);
}

// "Heap memory" line, every ~10 s next to "Heaps (M4)".
void log_stats(double secs) {
    Stats s;
    OverlapStats ov;
    {
        std::lock_guard lk(g_mtx);
        s = g_st;
        ov = g_ov;
    }
    auto mib = [](uint64_t b) { return static_cast<double>(b) / (1024.0 * 1024.0); };
    if (ov.textures) {
        MLR_LOGI(kTag, "Placement heap overlaps (run): %llu textures at the game's offsets | new texture over a live buffer "
                 "%llu (%.1f MiB), new buffer over a live texture %llu (%.1f MiB) - those share bytes on a Mac, not here | "
                 "texture over texture %llu (%.1f MiB), buffer over buffer %llu (whole-heap buffers left out)",
                 static_cast<unsigned long long>(ov.textures), static_cast<unsigned long long>(ov.tb), mib(ov.tb_bytes),
                 static_cast<unsigned long long>(ov.bt), mib(ov.bt_bytes), static_cast<unsigned long long>(ov.tt),
                 mib(ov.tt_bytes), static_cast<unsigned long long>(ov.bb));
    }
    if (s.pheaps || s.pplaced) {
        MLR_LOGI(kTag, "Placement heaps %.1fs: %llu alive, %llu blocks %.1f MiB | buffers at the game's offsets alive "
                 "%llu (run %llu) | own memory instead: %llu textures, %llu offset off alignment, %llu past the end, "
                 "%llu allocation / map failed | device address not base + offset: %llu",
                 secs, static_cast<unsigned long long>(s.pheaps), static_cast<unsigned long long>(s.pblocks),
                 mib(s.pblock_bytes), static_cast<unsigned long long>(s.plive), static_cast<unsigned long long>(s.pplaced),
                 static_cast<unsigned long long>(s.pfb_tex), static_cast<unsigned long long>(s.pfb_align),
                 static_cast<unsigned long long>(s.pfb_end), static_cast<unsigned long long>(s.pfb_alloc),
                 static_cast<unsigned long long>(s.pbda_bad));
    }
    if (s.placed == 0 && s.fb_heap == 0 && s.blocks == 0) return;
    const std::string errors = s.errors ? " | ERRORS " + std::to_string(s.errors) + " (see the first ones above)" : "";
    MLR_LOGI(kTag,
             "Heap memory %.1fs: placement %s, %llu automatic heaps | %llu blocks %.1f MiB (%.1f MiB beyond the heaps' "
             "declared sizes), free inside them %.1f MiB | placed resources alive %llu holding %.1f MiB | run: %llu "
             "placed (%.1f MiB), makeAliasable gave back %llu ranges (%.1f MiB), %llu placed over a still-alive "
             "aliasable resource (%.1f MiB), %llu blocks freed | own allocation instead: %llu not from an automatic "
             "heap or placement off, %llu dedicated required, %llu block allocation failed, %llu map failed (driver "
             "prefers dedicated %llu x)%s",
             secs,
             !g_on.load(std::memory_order_relaxed) ? "off"
             : g_alias.load(std::memory_order_relaxed) ? "on, aliasing on" : "on, aliasing off",
             static_cast<unsigned long long>(s.heaps),
             static_cast<unsigned long long>(s.blocks), mib(s.block_bytes), mib(s.overflow_bytes), mib(s.free_bytes),
             static_cast<unsigned long long>(s.live), mib(s.held_bytes), static_cast<unsigned long long>(s.placed),
             mib(s.placed_bytes), static_cast<unsigned long long>(s.alias_ranges), mib(s.alias_bytes),
             static_cast<unsigned long long>(s.over_alias), mib(s.over_alias_bytes),
             static_cast<unsigned long long>(s.blocks_freed), static_cast<unsigned long long>(s.fb_heap),
             static_cast<unsigned long long>(s.fb_dedicated), static_cast<unsigned long long>(s.fb_alloc),
             static_cast<unsigned long long>(s.fb_map), static_cast<unsigned long long>(s.prefers_dedicated),
             errors.c_str());
    log_per_heap();
}

}  // namespace heapmem

// --- Texture memory pool (docs/optimization-audit-5.md P10) ---------------------------------------
// Log 224602 (M9 lines): while the world streams in, the game creates bursts of 1-2 MiB textures on 4-5 worker
// threads at once, and each one's own vkAllocateMemory took 4-27 ms instead of < 0.5 ms (frames of 150 ms with
// 120-181 ms of allocation inside). Now such textures share memory blocks:
// - which: not from an MTLHeap (heapmem has those), no RenderTarget / ShaderWrite / ShaderAtomic usage (render
//   targets and storage images keep their own allocation: rare, large, and where compression state matters), memory
//   requirement up to kMaxSize, the driver does not require a dedicated allocation;
// - blocks of kBlock per memory type, first fit at the image's alignment (only optimal-tiling images live in them, so
//   bufferImageGranularity does not apply);
// - each block has a VkBuffer over all of it, used only to zero ranges. New device memory is zero, and textures the
//   game reads before writing all of them (mip levels not streamed in yet) showed black, not stale data. A range
//   given back by a destroyed texture (after its RetireTicket: GPU done) is filled with zeros in the init batch at
//   once, which runs before any later work that could use a new texture placed there (its transition out of
//   UNDEFINED is recorded behind that batch's barrier), so a placed texture also starts on zeros (P6's garbage came
//   from reused memory that was not zeroed);
// - an empty block is freed after it stayed empty for kIdlePresents presents (its zeroing work is done by then), one
//   spare empty block per memory type is kept for the next burst.
// "Texture memory (P10)" line every ~10 s; the marker machlator_no_texture_pool turns the pool off.
namespace texmem {

constexpr VkDeviceSize kBlock = 32ULL << 20;
constexpr VkDeviceSize kMaxSize = 4ULL << 20;
constexpr uint64_t kIdlePresents = 300;

VkDeviceSize round_up(VkDeviceSize v, VkDeviceSize a) { return a > 1 ? (v + a - 1) / a * a : v; }

struct Block {
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkBuffer zero_buf = VK_NULL_HANDLE;  // whole block, TRANSFER_DST: vkCmdFillBuffer of freed ranges
    uint32_t type = 0;
    uint32_t bound = 0;           // textures placed in it
    uint64_t empty_since = 0;     // g_present_count when `bound` last fell to 0
    std::map<VkDeviceSize, VkDeviceSize> free;  // offset -> length, coalesced
};
struct Placed {
    Block* block = nullptr;
    VkDeviceSize off = 0, size = 0;
};
struct Stats {
    uint64_t blocks = 0, block_bytes = 0, held_bytes = 0, live = 0;
    uint64_t placed = 0, placed_bytes = 0, zeroed = 0, zeroed_bytes = 0, blocks_made = 0, blocks_freed = 0;
    uint64_t fb_size = 0, fb_dedicated = 0, fb_alloc = 0, fb_zero_buf = 0, prefers_dedicated = 0, errors = 0;
};

std::atomic<bool> g_on{true};    // MetalDebugOptions::texture_pool (off: marker machlator_no_texture_pool)
std::atomic<bool> g_any{false};  // something was placed: the release path looks textures up
std::atomic<uint32_t> g_no_zero_types{0};  // memory types a zeroing buffer cannot be bound to (not pooled)
// Guards everything below. Taken after g_vk_cmd_mtx (never before it) and before g_init_mtx (give_back holds it while
// recording the zero fill into the init batch, so no placement can take the range before the fill is queued).
std::mutex g_mtx;
std::vector<std::unique_ptr<Block>> g_blocks;
std::unordered_map<uint64_t, Placed> g_placed;  // VkImage handle -> its range
Stats g_st;

bool take_range(Block& b, VkDeviceSize size, VkDeviceSize align, VkDeviceSize& off) {
    for (auto it = b.free.begin(); it != b.free.end(); ++it) {
        const VkDeviceSize s = it->first, end = it->first + it->second;
        const VkDeviceSize a = round_up(s, align);
        if (a >= end || end - a < size) continue;
        b.free.erase(it);
        if (a > s) b.free[s] = a - s;
        if (a + size < end) b.free[a + size] = end - (a + size);
        off = a;
        return true;
    }
    return false;
}

void give_range(Block& b, VkDeviceSize off, VkDeviceSize size) {
    VkDeviceSize begin = off, end = off + size;
    auto next = b.free.lower_bound(off);
    const bool overlaps_next = next != b.free.end() && next->first < end;
    const bool overlaps_prev = next != b.free.begin() && std::prev(next)->first + std::prev(next)->second > begin;
    if (overlaps_next || overlaps_prev || end > kBlock) {
        if (g_st.errors++ < 8) {
            MLR_LOGE(kTag, "Texture memory: range +0x%llx (%llu B) is already free; left as it is",
                     static_cast<unsigned long long>(off), static_cast<unsigned long long>(size));
        }
        return;
    }
    if (next != b.free.begin()) {
        auto prev = std::prev(next);
        if (prev->first + prev->second == begin) {
            begin = prev->first;
            b.free.erase(prev);
        }
    }
    if (next != b.free.end() && next->first == end) {
        end = next->first + next->second;
        b.free.erase(next);
    }
    b.free[begin] = end - begin;
}

// Caller holds g_mtx.
bool place_locked(const vk::MemoryPlaceRequest& r, VkDeviceSize size, VkDeviceSize align, vk::MemoryPlacement& out) {
    for (auto& b : g_blocks) {
        VkDeviceSize off = 0;
        if (b->type != r.mem_type || !take_range(*b, size, align, off)) continue;
        ++b->bound;
        g_placed[r.handle] = Placed{b.get(), off, size};
        ++g_st.live;
        g_st.held_bytes += size;
        ++g_st.placed;
        g_st.placed_bytes += size;
        g_any.store(true, std::memory_order_relaxed);
        out.memory = b->mem;
        out.offset = off;
        out.mapped = nullptr;
        return true;
    }
    return false;
}

// A new block of memory type `type` with its zeroing buffer (outside g_mtx: the allocation can take tens of ms).
std::unique_ptr<Block> make_block(uint32_t type) {
    auto b = std::make_unique<Block>();
    b->type = type;
    if (!g_vk->allocate_block(kBlock, type, b->mem)) return nullptr;
    VkDevice dev = g_vk->device();
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = kBlock;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkMemoryRequirements req{};
    bool ok = vkCreateBuffer(dev, &bci, nullptr, &b->zero_buf) == VK_SUCCESS;
    if (ok) {
        vkGetBufferMemoryRequirements(dev, b->zero_buf, &req);
        ok = (req.memoryTypeBits & (1u << type)) && req.size <= kBlock &&
             vkBindBufferMemory(dev, b->zero_buf, b->mem, 0) == VK_SUCCESS;
    }
    if (!ok) {
        MLR_LOGW(kTag, "Texture memory: no zeroing buffer on memory type %u (bits 0x%x, size %llu): textures of that "
                 "type keep their own allocation", type, req.memoryTypeBits, static_cast<unsigned long long>(req.size));
        g_no_zero_types.fetch_or(1u << std::min<uint32_t>(type, 31), std::memory_order_relaxed);
        if (b->zero_buf != VK_NULL_HANDLE) vkDestroyBuffer(dev, b->zero_buf, nullptr);
        g_vk->free_block(b->mem, kBlock, false);
        return nullptr;
    }
    b->free[0] = kBlock;
    return b;
}

// MemoryPlacer::place for a texture create_image makes (ctx unused).
bool place(void*, const vk::MemoryPlaceRequest& r, vk::MemoryPlacement& out) {
    if (r.is_buffer || r.mem_type >= 32) return false;
    const VkDeviceSize size = round_up(std::max<VkDeviceSize>(4, r.req.size), 4);
    const VkDeviceSize align = std::max<VkDeviceSize>(4, r.req.alignment);
    if (r.requires_dedicated || size > kMaxSize || (g_no_zero_types.load(std::memory_order_relaxed) >> r.mem_type) & 1u) {
        std::lock_guard lk(g_mtx);
        ++(r.requires_dedicated ? g_st.fb_dedicated : size > kMaxSize ? g_st.fb_size : g_st.fb_zero_buf);
        return false;
    }
    {
        std::lock_guard lk(g_mtx);
        if (r.prefers_dedicated) ++g_st.prefers_dedicated;
        if (place_locked(r, size, align, out)) return true;
    }
    std::unique_ptr<Block> nb = make_block(r.mem_type);
    std::lock_guard lk(g_mtx);
    if (!nb) {
        ++g_st.fb_alloc;
        return false;
    }
    ++g_st.blocks;
    ++g_st.blocks_made;
    g_st.block_bytes += kBlock;
    g_blocks.push_back(std::move(nb));
    // Another thread's texture may have taken part of it meanwhile; a fresh block always fits one texture.
    if (place_locked(r, size, align, out)) return true;
    ++g_st.fb_alloc;
    return false;
}

void unplace_locked(const Placed& p) {
    Block& b = *p.block;
    give_range(b, p.off, p.size);
    g_st.held_bytes -= std::min<uint64_t>(g_st.held_bytes, p.size);
    if (g_st.live) --g_st.live;
    if (b.bound && --b.bound == 0) b.empty_since = g_present_count.load(std::memory_order_relaxed);
}

// MemoryPlacer::cancel: the image could not be completed after place() (the GPU never saw its range).
void cancel(void*, uint64_t handle) {
    std::lock_guard lk(g_mtx);
    auto it = g_placed.find(handle);
    if (it == g_placed.end()) return;
    const Placed p = it->second;
    g_placed.erase(it);
    unplace_locked(p);
}

// Before a released image is destroyed: its placement leaves the table (the handle may be reused right after).
Placed take(uint64_t handle) {
    if (!handle || !g_any.load(std::memory_order_relaxed)) return {};
    std::lock_guard lk(g_mtx);
    auto it = g_placed.find(handle);
    if (it == g_placed.end()) return {};
    const Placed p = it->second;
    g_placed.erase(it);
    return p;
}

// After it was destroyed (its GPU work is done): zero the range in the init batch, then hand it out again
// (reap_released_resources; no recording lock needed since 2026-11-30, the init batch has g_init_mtx).
void give_back_zeroed(const Placed& p) MLR_EXCLUDES(g_init_mtx) {
    if (!p.block) return;
    std::lock_guard lk(g_mtx);
    std::lock_guard init_lock(g_init_mtx);
    vkCmdFillBuffer(init_cmd_locked(), p.block->zero_buf, p.off, p.size, 0);
    ++g_st.zeroed;
    g_st.zeroed_bytes += p.size;
    unplace_locked(p);
}

// Frees blocks that stayed empty for kIdlePresents presents, keeping one spare empty block per memory type. Called
// with the "Texture memory" line (presenting thread).
void free_idle_blocks() {
    const uint64_t now = g_present_count.load(std::memory_order_relaxed);
    std::vector<std::unique_ptr<Block>> gone;
    {
        std::lock_guard lk(g_mtx);
        uint32_t spare_kept = 0;  // bit per memory type
        for (auto& b : g_blocks) {
            if (b->bound != 0) continue;
            const uint32_t bit = 1u << std::min<uint32_t>(b->type, 31);
            if (!(spare_kept & bit) || now < b->empty_since + kIdlePresents) {
                spare_kept |= bit;  // the first empty block of a type stays; so do recently emptied ones
                continue;
            }
            gone.push_back(std::move(b));
        }
        std::erase(g_blocks, nullptr);
        g_st.blocks -= std::min<uint64_t>(g_st.blocks, gone.size());
        g_st.block_bytes -= std::min<uint64_t>(g_st.block_bytes, gone.size() * kBlock);
        g_st.blocks_freed += gone.size();
    }
    for (auto& b : gone) {
        vkDestroyBuffer(g_vk->device(), b->zero_buf, nullptr);
        g_vk->free_block(b->mem, kBlock, false);
    }
}

// "Texture memory (P10)" line, every ~10 s next to "Frame pacing".
void log_stats(double secs) {
    if (!g_vk) return;
    free_idle_blocks();
    Stats s;
    VkDeviceSize free_bytes = 0, largest = 0;
    size_t empty = 0;
    {
        std::lock_guard lk(g_mtx);
        s = g_st;
        for (const auto& b : g_blocks) {
            if (b->bound == 0) ++empty;
            for (const auto& [o, l] : b->free) {
                free_bytes += l;
                largest = std::max(largest, l);
            }
        }
    }
    if (s.placed == 0 && s.fb_size == 0 && s.fb_dedicated == 0 && s.fb_alloc == 0) return;
    static Stats prev;
    auto mib = [](uint64_t b) { return static_cast<double>(b) / (1024.0 * 1024.0); };
    const std::string errors = s.errors ? " | ERRORS " + std::to_string(s.errors) + " (see the first ones above)" : "";
    MLR_LOGI(kTag,
             "Texture memory (P10) %.1fs: pool %s | %llu blocks %.0f MiB (%zu empty), free inside %.1f MiB (largest "
             "%.2f MiB) | placed textures alive %llu holding %.1f MiB | window: placed %llu (%.1f MiB), ranges zeroed "
             "%llu (%.1f MiB), blocks made %llu, freed %llu | own allocation instead (run): %llu over %llu MiB, %llu "
             "dedicated required, %llu block allocation failed, %llu no zeroing buffer (driver prefers dedicated "
             "%llu x)%s",
             secs, g_on.load(std::memory_order_relaxed) ? "on" : "off", static_cast<unsigned long long>(s.blocks),
             mib(s.block_bytes), empty, mib(free_bytes), mib(largest), static_cast<unsigned long long>(s.live),
             mib(s.held_bytes), static_cast<unsigned long long>(s.placed - prev.placed),
             mib(s.placed_bytes - prev.placed_bytes), static_cast<unsigned long long>(s.zeroed - prev.zeroed),
             mib(s.zeroed_bytes - prev.zeroed_bytes), static_cast<unsigned long long>(s.blocks_made - prev.blocks_made),
             static_cast<unsigned long long>(s.blocks_freed - prev.blocks_freed),
             static_cast<unsigned long long>(s.fb_size), static_cast<unsigned long long>(kMaxSize >> 20),
             static_cast<unsigned long long>(s.fb_dedicated), static_cast<unsigned long long>(s.fb_alloc),
             static_cast<unsigned long long>(s.fb_zero_buf), static_cast<unsigned long long>(s.prefers_dedicated),
             errors.c_str());
    prev = s;
}

}  // namespace texmem
