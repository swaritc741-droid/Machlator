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
    // Sparse placement heap (place_sparse): `mem` stays null. The block is backed in pieces of `chunk` bytes, each
    // allocated when the game first places a buffer over it and kept until the block goes; the heap's buffers are sparse
    // buffers bound to them (`sbufs`, by handle). For a host-visible type `mapped` lies in an anonymous reservation of
    // the block's size (`view_base`, `view_size`; no memory until written) with the chunks mapped into it in place.
    bool sparse = false;
    VkDeviceSize chunk = 0, view_size = 0, committed = 0;
    uint64_t alias_base = 0;  // VkAllocatedBuffer::alias_addr of its offset 0
    void* view_base = nullptr;
    std::vector<VkDeviceMemory> chunks;
    // Host-visible: the reservation has no access; the first CPU touch of a chunk backs it (sparse_fault_commit). A
    // chunk the CPU had to get anonymous pages for instead (the backing could not be made in time) is marked here; its
    // bytes are copied into the chunk's memory when that comes. view_slot: its entry in g_views.
    std::unique_ptr<std::atomic<uint8_t>[]> anon;
    int view_slot = -1;
    // A GPU-only heap's block (MTLStorageModePrivate): its chunks are mapped at the CPU's first touch, not when they are
    // backed. Each is a kernel mapping, of which a process may have 65530, and only our own reports read there.
    // `shown`: the chunk is mapped.
    bool late = false;
    std::vector<uint8_t> shown;
    // Per chunk: how many live resources the game placed over it (the spanning buffers left out), and what
    // else used its memory since it was backed (kChunk*). What textures alone used goes back when the last one is gone
    // (chunk_idle_locked).
    std::vector<uint32_t> refs;
    std::vector<uint8_t> used;
    std::vector<std::chrono::steady_clock::time_point> idle_since;  // of the chunk's newest entry in g_idle_chunks
    // The first chunk a shader got through a spanning buffer (bound at an offset there). How far it reads or
    // writes from there is not known, so nothing from this chunk on is given back.
    size_t shader_from = SIZE_MAX;
    // Memory ahead of use (metal_runtime_heap_rules.hpp): the chunk's last page may be read; the chunks that begin inside the
    // heap. `changed`: when the chunk got its memory or lost it (describe_range_address).
    std::vector<uint8_t> tail;
    size_t within = 0;
    std::vector<std::chrono::steady_clock::time_point> changed;
    struct SparseBuf {
        VkBuffer buf = VK_NULL_HANDLE;
        VkDeviceSize off = 0, size = 0;
        VkImage img = VK_NULL_HANDLE;  // a sparse-binding texture (buf null): opaque binds
    };
    std::unordered_map<uint64_t, SparseBuf> sbufs;
    // The block at one range of GPU addresses (VkContext::heap_ranges): its resources are ordinary ones bound to `range` at
    // their offset, a chunk is put under it when it gets memory, and nothing else has to be told of it (no `sbufs`, no
    // sparse binds, alias_base unused). chunk_ids: the kernel's number of each chunk.
    vk::VkContext::HeapRange range;
    std::vector<uint32_t> chunk_ids;
};
using Pieces = HeapPieces<vk::VkContext::PlacedMemory>;
struct Heap {
    VkDeviceSize declared = 0, chunk = 0, block_bytes = 0;
    bool dead = false;  // the game released the MTLHeap; resources made from it may live on
    bool placement = false;  // MTLHeapTypePlacement: buffers at the game's offsets in one block per memory type
    bool sparse = false;     // ... backed only where the game places buffers (VkContext::sparse_heaps, place_sparse)
    bool own_buffer = false;  // ... its own buffer is alive (heap_own_buffer)
    bool in_pieces = false;   // ... with memory only around its buffers, not one block of the whole size (place_piece)
    Pieces pieces;
    std::vector<std::unique_ptr<Block>> blocks;
    // Diagnostics ("Heap memory per heap"): creation order, MTLStorageMode, resources alive, bytes of ranges they hold;
    // new blocks beyond the declared size because the heap's resources already filled it (Metal would have answered
    // nil) or although they did not (free space too fragmented, or another memory type).
    uint32_t id = 0;
    uint64_t storage = 0;
    uint64_t cache = 0;  // MTLCPUCacheMode: 1 = write combined
    uint32_t res = 0;
    VkDeviceSize held = 0, peak_held = 0;
    uint64_t over_full = 0, over_frag = 0;
};
// A placed resource. Owned by g_placed until take(), then by the release path until give_back().
struct Placed {
    std::shared_ptr<Heap> heap;
    Block* block = nullptr;
    Pieces::Piece* piece = nullptr;  // instead of `block`: Heap::in_pieces
    VkDeviceSize off = 0, size = 0;
    bool returned = false;  // makeAliasable gave the range back
    Desc desc;
    bool fixed = false;     // at the game's offset in a placement heap: no free list, overlaps are the game's plan
    bool tex = false;       // ... a texture (g_tex_place)
    bool sparse_img = false;  // ... a texture in a sparse heap's chunks
    bool counted = false;     // ... counted in its chunks' Block::refs (not a spanning buffer)
    bool heap_own = false;    // ... the heap's own buffer (Heap::own_buffer)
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
    // ... in pieces: heaps alive and their declared bytes, pieces alive and their memory; over the run: pieces made, buffers
    // put into a live one, and pieces made although a live one has some of their bytes.
    uint64_t cheaps = 0, cdeclared = 0, cpieces = 0, cpiece_bytes = 0, cmade = 0, cshared = 0, capart = 0;
    uint64_t crest_bytes = 0, cagain = 0;  // pieces without a buffer that stay a moment; taken again (run)
    // Textures at the game's offsets (g_tex_place): alive / bytes alive / run; kept their own memory instead because
    // the image is larger than what heapTextureSizeAndAlign told the game, its alignment does not allow the offset,
    // the heap has no block of a memory type the image can use yet, or compression cannot be turned off.
    uint64_t tlive = 0, tlive_bytes = 0, tplaced = 0;
    uint64_t tfb_size = 0, tfb_align = 0, tfb_noblock = 0, tfb_nocc = 0;
    // heapTextureSizeAndAlign answers made larger than the plain texel size (the image's real size, g_tex_place).
    uint64_t tsize_grown = 0, tsize_grown_bytes = 0;
    // Sparse placement heaps: blocks, their declared bytes, chunks allocated and their bytes; sparse buffers alive / run;
    // vkQueueBindSparse calls, ranges and failures; buffers that kept memory of their own instead (offset off the
    // buffer's alignment, past the heap's end, a chunk could not be allocated or mapped, anything else).
    uint64_t sblocks = 0, sdeclared = 0, schunks = 0, scommitted = 0, sbuffers = 0, splaced = 0;
    uint64_t sbind_calls = 0, sbind_ranges = 0, sbind_fail = 0;
    uint64_t sfb_align = 0, sfb_end = 0, sfb_alloc = 0, sfb_other = 0;
    // ... chunks backed at the CPU's first touch, and such touches that found no memory for the chunk.
    uint64_t sfault_chunks = 0, sfault_fail = 0;
    // ... chunks mapped for the CPU now, and chunks of GPU-only heaps it touched (run, Block::late); of those, the ones it
    // read zeros from at first, as they could not be mapped in time, and how many of these it sees now.
    uint64_t sshown = 0, slate = 0, szero = 0, szero_over = 0;
    // ... spanning buffers (heap_buffer_spans: they back nothing themselves), and chunks backed for the other buffers; real
    // buffers over half of their heap that were given memory, and their bytes (run).
    uint64_t sspan = 0, sbuf_chunks = 0, slarge = 0, slarge_bytes = 0;
    // ... chunks backed because the GPU copies / fills into a spanning buffer there, or because one is bound to a shader
    // at an offset there (back_range), and such chunks that could not be backed.
    uint64_t sblit_chunks = 0, sbound_chunks = 0, sgpu_fail = 0;
    // ... textures bound to the chunks: alive / run / bytes alive (their memory requirement), chunks backed for them.
    uint64_t stex = 0, stex_placed = 0, stex_bytes = 0, stex_chunks = 0;
    // ... chunks given back because the textures over them are gone (run), and their bytes.
    uint64_t sgiven = 0, sgiven_bytes = 0;
    // ... chunks that got their memory ahead of use (memory_ahead_locked, run), and the ones that could not.
    uint64_t sahead = 0, sahead_fail = 0;
};

std::atomic<bool> g_on{false};     // MetalDebugOptions::heap_placement (marker machlator_heap_placement)
std::atomic<bool> g_alias{false};  // MetalDebugOptions::heap_aliasing (the word "alias" in that marker)
std::atomic<bool> g_small_chunks{false};  // MetalDebugOptions::heap_small_blocks (the low-memory default)
std::atomic<bool> g_any{false};  // something was placed: the release path and makeAliasable look resources up
// Sparse heaps: held from working out a placement's sparse binds to submitting them, and while a sparse buffer leaves
// the tables (take, cancel), so a bind never names a destroyed buffer. Taken before g_mtx; the queue lock after both.
std::mutex g_bind_mtx;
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
// The buffer being made went into a sparse heap (place_sparse): not zeroed by the CPU. A Mac does not zero a placement
// heap's buffers either, its chunks come zeroed, and a write over a spanning buffer would back the whole heap.
thread_local bool t_sparse_placed = false;
std::atomic<bool> g_placement_heaps{true};  // placement heaps honoured (off: every resource its own memory, as before)
// Launcher Debug "Textures in the game's heap memory" (MetalDebugOptions::placement_heap_textures, 2026-12-18): a
// placement heap's texture is bound at the game's offset in the heap's block, uncompressed, as on a Mac, instead of
// memory of its own next to the heap (Assassin's Creed Shadows: ~0.55 GiB of such textures on a phone out of memory).
std::atomic<bool> g_tex_place{false};
// g_tex_place, except with sparse placement heaps: their textures keep memory of their own (only buffers are sparse).
bool tex_place_on() { return g_tex_place.load(std::memory_order_relaxed) && !(g_vk && g_vk->sparse_heaps()); }
// Sparse heaps' host reservations, readable without a lock (the fault handler): begin, end, chunk size, the block's
// `anon` marks. An entry is filled under g_mtx when its block is made and cleared under g_mtx before the block goes.
struct ViewEntry {
    std::atomic<uintptr_t> begin{0}, end{0};
    std::atomic<VkDeviceSize> chunk{0};
    std::atomic<std::atomic<uint8_t>*> anon{nullptr};
};
constexpr int kMaxViews = 2048;
ViewEntry g_views[kMaxViews];
std::atomic<int> g_view_count{0};
std::atomic<int> g_view_end{0};  // entries from here on were never used: the searches stop there
Block* g_view_block[kMaxViews];  // the block of each entry (g_mtx)
// Fault-side counters (the handler takes no lock): touches answered with anonymous pages because the backing did not
// come in time / could not be made, and read() ranges made accessible ahead.
std::atomic<uint64_t> g_sfault_anon{0}, g_sfault_timeout{0}, g_sprepare{0};

int view_register(Block* blk, void* base, VkDeviceSize size, VkDeviceSize chunk, std::atomic<uint8_t>* anon) {
    for (int i = 0; i < kMaxViews; ++i) {
        if (g_views[i].end.load(std::memory_order_relaxed) != 0) continue;
        g_views[i].begin.store(reinterpret_cast<uintptr_t>(base), std::memory_order_relaxed);
        g_views[i].chunk.store(chunk, std::memory_order_relaxed);
        g_views[i].anon.store(anon, std::memory_order_relaxed);
        g_view_block[i] = blk;
        if (i >= g_view_end.load(std::memory_order_relaxed)) g_view_end.store(i + 1, std::memory_order_release);
        g_views[i].end.store(reinterpret_cast<uintptr_t>(base) + size, std::memory_order_release);
        g_view_count.fetch_add(1, std::memory_order_relaxed);
        return i;
    }
    return -1;
}
void view_unregister(int slot) {
    if (slot < 0 || slot >= kMaxViews) return;
    g_views[slot].end.store(0, std::memory_order_release);
    g_views[slot].begin.store(0, std::memory_order_relaxed);
    g_views[slot].anon.store(nullptr, std::memory_order_relaxed);
    g_view_block[slot] = nullptr;
    g_view_count.fetch_sub(1, std::memory_order_relaxed);
}
// The entry holding addr, -1 if none (lock-free: the fault handler).
int view_find(uintptr_t a) {
    if (g_view_count.load(std::memory_order_relaxed) == 0) return -1;
    for (int i = 0, n = g_view_end.load(std::memory_order_acquire); i < n; ++i) {
        const uintptr_t e = g_views[i].end.load(std::memory_order_acquire);
        if (e == 0 || a >= e) continue;
        if (a >= g_views[i].begin.load(std::memory_order_relaxed)) return i;
    }
    return -1;
}

// The size heapTextureSizeAndAlign told the game for the texture being made at t_fixed_off (heap_new_tex_off).
thread_local uint64_t t_fixed_tex_size = 0;
struct FixedScope {
    explicit FixedScope(uint64_t off) {
        t_fixed = true;
        t_fixed_off = off;
    }
    ~FixedScope() {
        t_fixed = false;
        t_sparse_placed = false;
    }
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

// A sparse block's chunk into the CPU's view / out of it (g_mtx held).
bool show_chunk(Block& blk, size_t c, VkDeviceMemory m) {
    if (!g_vk->map_block_at(m, blk.chunk, static_cast<uint8_t*>(blk.mapped) + c * blk.chunk)) return false;
    blk.shown[c] = 1;
    ++g_st.sshown;
    return true;
}
void hide_chunk(Block& blk, size_t c, VkDeviceMemory m) {
    if (!blk.shown[c]) return;
    g_vk->unmap_block_at(m, blk.chunk);
    blk.shown[c] = 0;
    if (g_st.sshown) --g_st.sshown;
}

void free_block(Heap& h, Block* b) {
    VkDeviceSize free_sum = 0;
    for (const auto& [o, l] : b->free) free_sum += l;
    if (free_sum != b->size && g_st.errors++ < 8) {
        MLR_LOGE(kTag, "Heap memory: block of %llu B freed with %llu B in its free list (%zu ranges)",
                 static_cast<unsigned long long>(b->size), static_cast<unsigned long long>(free_sum), b->free.size());
    }
    g_st.free_bytes -= std::min<uint64_t>(g_st.free_bytes, free_sum);
    if (b->sparse) {
        // Its buffers are gone (nothing bound): the chunks out of the reservation, then freed, then the reservation. The
        // range goes first and lets go of them.
        g_vk->free_range(b->range);
        for (size_t c = 0; c < b->chunks.size(); ++c) {
            const VkDeviceMemory m = std::exchange(b->chunks[c], VK_NULL_HANDLE);
            if (m == VK_NULL_HANDLE) continue;
            hide_chunk(*b, c, m);
            g_vk->free_block(m, b->chunk, false);
            if (g_st.schunks) --g_st.schunks;
            g_st.scommitted -= std::min<uint64_t>(g_st.scommitted, b->chunk);
        }
        view_unregister(b->view_slot);
        b->view_slot = -1;
        if (b->view_base) munmap(b->view_base, b->view_size);
        b->view_base = b->mapped = nullptr;
        if (g_st.sblocks) --g_st.sblocks;
        g_st.sdeclared -= std::min<uint64_t>(g_st.sdeclared, b->size);
    } else {
        g_vk->free_block(b->mem, b->size, b->mapped != nullptr);
    }
    if (b->sparse) {
        // counted above
    } else if (h.placement) {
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

// What used a sparse chunk's memory besides textures (Block::used).
enum : uint8_t {
    kChunkBuf = 1,  // a buffer was placed over it: the game may go on reading its bytes through a buffer over the heap
    kChunkCpu = 2,  // the CPU touched it before anything was placed there
    kChunkGpu = 4,  // the GPU copied into it or a shader got it through a buffer over half the heap (back_range)
};
// Chunks of a sparse heap the game's textures were the only users of, with none left over them (2026-12-19, Assassin's
// Creed Shadows streams its textures through hundreds of small heaps: 2749 MiB backed, 1657 MiB under live resources).
// They are unbound and their memory freed by give_back_chunks() once they were idle for kChunkIdleMs: the next texture
// at that place usually comes at once. Only in GPU-only heaps (MTLStorageModePrivate): the CPU writes nothing there
// unseen. A texture's bytes mean nothing to anyone but the texture, so nothing is lost with them.
struct IdleChunk {
    std::shared_ptr<Heap> heap;
    Block* block = nullptr;
    size_t chunk = 0;
    std::chrono::steady_clock::time_point since;
};
constexpr int64_t kChunkIdleMs = 1000;
std::deque<IdleChunk> g_idle_chunks;         // oldest first (g_mtx)
std::atomic<size_t> g_idle_chunk_count{0};   // its size, read without the lock
bool chunk_idle_locked(const Heap& h, const Block& b, size_t c) {
    return h.storage == 2 && c < b.refs.size() && c < b.shader_from && b.refs[c] == 0 && b.used[c] == 0 &&
           b.chunks[c] != VK_NULL_HANDLE && !chunk_held(b, c);
}
// MACHLATOR_SPARSE_KEEP=1: chunks stay until their heap is gone, as up to 0.4.90 (to compare when a picture is wrong).
bool keep_chunks() {
    static const bool keep = [] {
        const char* v = std::getenv("MACHLATOR_SPARSE_KEEP");
        return v && std::strcmp(v, "1") == 0;
    }();
    return keep;
}

void queue_idle_chunk_locked(const std::shared_ptr<Heap>& h, Block* b, size_t c,
                             std::chrono::steady_clock::time_point now) {
    if (h->dead || !chunk_idle_locked(*h, *b, c) || keep_chunks()) return;
    b->idle_since[c] = now;
    g_idle_chunks.push_back(IdleChunk{h, b, c, now});
    g_idle_chunk_count.store(g_idle_chunks.size(), std::memory_order_relaxed);
}

// Pieces of placement heaps (place_piece) whose last buffer went: kept for kRestMs and kRestFrames, at most kRestBytes of them,
// for the next buffer at their place. Sniper Elite 4 makes two private buffers of 16 MiB anew every frame: without this each
// would get other memory, cleared by the GPU, and none of what was written there before.
struct RestingPiece {
    std::shared_ptr<Heap> heap;
    Pieces::Piece* piece = nullptr;
    uint64_t serial = 0;
    uint32_t rests = 0;
    std::chrono::steady_clock::time_point since;
    uint64_t frame = 0;
};
constexpr int64_t kRestMs = 2000, kRestMostMs = 10000;
constexpr uint64_t kRestFrames = 4, kRestBytes = 128ULL << 20;
std::deque<RestingPiece> g_resting;       // oldest first (g_mtx); a piece that is in use again has a dead entry here
std::atomic<size_t> g_resting_count{0};   // its size, read without the lock

void free_piece_locked(vk::VkContext::PlacedMemory& mem) {
    if (g_st.cpieces) --g_st.cpieces;
    g_st.cpiece_bytes -= std::min<uint64_t>(g_st.cpiece_bytes, mem.bytes);
    g_vk->free_placed(mem);
}
void end_rest_locked(const RestingPiece& r) {
    vk::VkContext::PlacedMemory mem;
    if (!r.heap->pieces.expire(r.piece, r.serial, r.rests, mem)) return;
    g_st.crest_bytes -= std::min<uint64_t>(g_st.crest_bytes, mem.bytes);
    free_piece_locked(mem);
}
void leave_piece_locked(const std::shared_ptr<Heap>& h, Pieces::Piece* piece) {
    if (h->dead) {
        vk::VkContext::PlacedMemory mem;
        if (h->pieces.leave(piece, mem)) free_piece_locked(mem);
        return;
    }
    if (!Pieces::rest(piece)) return;
    g_st.crest_bytes += piece->mem.bytes;
    g_resting.push_back({h, piece, piece->serial, piece->rests, std::chrono::steady_clock::now(),
                         g_present_count.load(std::memory_order_relaxed)});
    while (g_st.crest_bytes > kRestBytes && !g_resting.empty()) {
        end_rest_locked(g_resting.front());
        g_resting.pop_front();
    }
    g_resting_count.store(g_resting.size(), std::memory_order_relaxed);
}
// A buffer comes into a live piece.
void enter_piece_locked(Pieces::Piece* piece) {
    if (piece->bound == 0 && piece->rests != 0) {
        g_st.crest_bytes -= std::min<uint64_t>(g_st.crest_bytes, piece->mem.bytes);
        ++g_st.cagain;
    }
    Pieces::enter(piece);
}
// The memory of pieces that have rested long enough, or (`all`) of every one that rests: an allocation has failed.
void give_back_pieces(bool all) {
    if (g_resting_count.load(std::memory_order_relaxed) == 0) return;
    const auto now = std::chrono::steady_clock::now();
    const uint64_t frame = g_present_count.load(std::memory_order_relaxed);
    std::lock_guard lk(g_mtx);
    while (!g_resting.empty()) {
        const RestingPiece& r = g_resting.front();
        const int64_t ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - r.since).count();
        if (!all && (ms < kRestMs || (frame - r.frame < kRestFrames && ms < kRestMostMs))) break;
        end_rest_locked(r);
        g_resting.pop_front();
    }
    g_resting_count.store(g_resting.size(), std::memory_order_relaxed);
}

void unplace_locked(Placed& p) {
    if (Pieces::Piece* const piece = std::exchange(p.piece, nullptr)) {
        if (p.heap->res) --p.heap->res;
        if (g_st.plive) --g_st.plive;
        leave_piece_locked(p.heap, piece);
        p.heap.reset();
        return;
    }
    if (!p.block) return;
    Block& b = *p.block;
    if (p.heap->res) --p.heap->res;
    if (std::exchange(p.heap_own, false)) p.heap->own_buffer = false;
    if (p.counted && b.sparse && b.chunk) {
        const size_t c0 = static_cast<size_t>(p.off / b.chunk);
        const size_t c1 = std::min(static_cast<size_t>((p.off + p.size - 1) / b.chunk), b.refs.size() - 1);
        const auto now = std::chrono::steady_clock::now();
        for (size_t c = c0; c <= c1; ++c) {
            if (b.refs[c]) --b.refs[c];
            queue_idle_chunk_locked(p.heap, p.block, c, now);
            chunk_left(b, c);
        }
        queue_idle_chunk_locked(p.heap, p.block, c1 + 1, now);  // if it only had its memory ahead of use
        p.counted = false;
    }
    if (p.fixed) {
        if (p.tex) {
            if (g_st.tlive) --g_st.tlive;
            g_st.tlive_bytes -= std::min<uint64_t>(g_st.tlive_bytes, p.size);
        } else if (b.sparse && p.sparse_img) {
            if (g_st.stex) --g_st.stex;
            g_st.stex_bytes -= std::min<uint64_t>(g_st.stex_bytes, p.size);
        } else if (b.sparse) {
            if (g_st.sbuffers) --g_st.sbuffers;
        } else if (g_st.plive) {
            --g_st.plive;
        }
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
// compression metadata on Adreno. With g_tex_place (launcher Debug switch) a texture made at the game's offset is
// bound there too, made uncompressed (vk::t_image_uncompressed), when its image fits what the game was told
// (heapTextureSizeAndAlign) and the heap already has a block of a memory type it can use.
void add_span_locked(const Heap& h, uint64_t handle, VkDeviceSize off, VkDeviceSize size, char kind, const Desc& d);
bool place_fixed_tex_locked(const std::shared_ptr<Heap>& hp, const vk::MemoryPlaceRequest& r,
                            vk::MemoryPlacement& out) {
    Heap& h = *hp;
    const VkDeviceSize off = t_fixed_off;
    const VkDeviceSize align = std::max<VkDeviceSize>(1, r.req.alignment);
    auto log_fb = [&](const char* why) {
        static uint32_t s_n = 0;
        if (s_n++ < 16) {
            MLR_LOGW(kTag, "Placement heap %u (%.1f MiB): texture of %llu B (game told %llu B) at +0x%llx keeps its "
                     "own memory (%s, alignment %llu)", h.id, static_cast<double>(h.declared) / (1024.0 * 1024.0),
                     static_cast<unsigned long long>(r.req.size), static_cast<unsigned long long>(t_fixed_tex_size),
                     static_cast<unsigned long long>(off), why, static_cast<unsigned long long>(align));
        }
    };
    if (!g_vk->can_disable_image_compression()) {
        ++g_st.tfb_nocc;
        log_fb("the driver cannot turn its compression off");
        return false;
    }
    if (off % align != 0) {
        ++g_st.tfb_align;
        log_fb("offset not at the image's alignment");
        return false;
    }
    if (t_fixed_tex_size == 0 || r.req.size > t_fixed_tex_size) {
        ++g_st.tfb_size;
        log_fb("image larger than the game's reservation");
        return false;
    }
    Block* blk = nullptr;
    for (auto& b : h.blocks) {
        if (r.req.memoryTypeBits & (1u << b->type)) {
            blk = b.get();
            break;
        }
    }
    if (!blk || off + r.req.size > blk->size) {
        ++g_st.tfb_noblock;
        log_fb(!blk ? "no heap block of a memory type the image can use yet" : "past the heap's end");
        return false;
    }
    ++blk->bound;
    t_over_alias = true;  // not cleared: Metal does not clear heap memory either
    t_last_handle = 0;
    auto [it, inserted] = g_placed.try_emplace(r.handle);
    if (!inserted) unplace_locked(it->second);
    Placed p;
    p.heap = hp;
    p.block = blk;
    p.off = off;
    p.size = r.req.size;
    p.fixed = true;
    p.tex = true;
    it->second = std::move(p);
    ++h.res;
    ++g_st.tlive;
    g_st.tlive_bytes += r.req.size;
    ++g_st.tplaced;
    g_any.store(true, std::memory_order_relaxed);
    out.memory = blk->mem;
    out.offset = off;
    out.mapped = nullptr;
    return true;
}
bool place_fixed_locked(const std::shared_ptr<Heap>& hp, const vk::MemoryPlaceRequest& r, vk::MemoryPlacement& out) {
    Heap& h = *hp;
    if (!r.is_buffer && t_fixed && tex_place_on()) return place_fixed_tex_locked(hp, r, out);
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
        nb->mem = heap_reserve::take(bsize, r.mem_type);  // MACHLATOR_HEAP_RESERVE: made ahead, no wait here
        if (nb->mem == VK_NULL_HANDLE && !g_vk->allocate_block(bsize, r.mem_type, nb->mem)) {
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

// Placement heaps in pieces (MACHLATOR_HEAP_PIECES=1; the Unreal Engine module turns it on for its games, a profile for one
// game). Unreal Engine 5
// makes heaps of 1 GiB and puts thousands of small buffers and its textures into them at its own offsets. The textures have
// memory of their own here, so a block of the heap's size held almost nothing: Cronos: The New Dawn had 5125 MiB in five
// blocks for 640 MiB of buffers and asked for a sixth when the phone had 850 MiB left (issue 221). Making such a block also
// stopped the thread that asked for one second. Here a buffer gets a place in the memory of a live piece that it lies whole
// inside of, or a new piece of its own size and a little around it (metal_runtime_heap_pieces.hpp). What this cannot do is
// hand data from a buffer that has been gone for a while (RestingPiece) to the next one at its place, or through a buffer over the whole heap that comes after
// the small ones: Death Stranding and Assassin's Creed Shadows live by that, so heaps stay in one block for every game that
// does not ask.
bool pieces_on() {
    static const bool s_on = [] {
        const char* v = std::getenv("MACHLATOR_HEAP_PIECES");
        return v && v[0] == '1';
    }();
    return s_on;
}
// Clears a new piece that is larger than the buffer it is made for: the pool's memory held something else before, and the
// buffers that come into the piece later are not cleared. False: it cannot be (the piece must be the buffer's alone then).
bool clear_piece(const vk::VkContext::PlacedMemory& mem, VkDeviceSize size) {
    if (mem.mapped) {
        std::memset(mem.mapped, 0, static_cast<size_t>(size));
        return true;
    }
    VkBuffer whole = VK_NULL_HANDLE;
    VkDeviceSize off = 0, bytes = 0;
    if (!g_vk->suballoc_range(mem.suballoc, whole, off, bytes)) return false;
    LegacyExclusive legacy(kExBufferZero);
    std::lock_guard init_lock(g_init_mtx);
    init_zero_locked(whole, off, bytes, bytes);  // before every later submission (flush_init_locked)
    return true;
}
// `lk` holds g_mtx; it is let go while memory is being made.
bool place_piece(std::unique_lock<std::mutex>& lk, const std::shared_ptr<Heap>& hp, const vk::MemoryPlaceRequest& r,
                 vk::MemoryPlacement& out) {
    const VkDeviceSize off = t_fixed_off, size = r.req.size;
    const VkDeviceSize align = std::max<VkDeviceSize>(1, r.req.alignment);
    const auto usable = [&](const Pieces::Piece& p) {
        return p.mem.mem_type == r.mem_type && (!r.need_map || p.mem.mapped) && (p.mem.offset + (off - p.at)) % align == 0;
    };
    bool cleared = true;  // or it holds a live buffer's data: the caller clears nothing
    Pieces::Piece* piece = hp->pieces.find(off, size, usable);
    if (piece) {
        ++g_st.cshared;
    } else {
        // Up to the block's end as place_fixed_locked has it: the last buffer's requirement may reach over the heap's.
        Pieces::Range range = hp->pieces.room(off, size, hp->declared);
        lk.unlock();
        VkMemoryRequirements req = r.req;
        req.size = range.size;
        req.alignment = std::max<VkDeviceSize>(align, Pieces::kUnit);
        vk::VkContext::PlacedMemory mem;
        const bool made = g_vk->allocate_placed(req, r.mem_type, r.need_map, mem);
        if (made && range.size != size) {
            if (!clear_piece(mem, range.size)) range = {off, size};
        }
        cleared = range.size != size;
        lk.lock();
        // Another thread may have made room for this buffer's bytes in the meantime: both must see the same ones.
        if (Pieces::Piece* const other = made ? hp->pieces.find(off, size, usable) : nullptr) {
            g_vk->free_placed(mem);
            piece = other;
            cleared = true;
            ++g_st.cshared;
        } else if (!made) {
            ++g_st.pfb_alloc;
            return false;
        } else {
            ++g_st.cpieces;
            g_st.cpiece_bytes += mem.bytes;
            ++g_st.cmade;
            if (hp->pieces.touches(off, size)) ++g_st.capart;
            piece = hp->pieces.add(mem, range);
        }
    }
    enter_piece_locked(piece);
    t_over_alias = cleared;
    t_last_handle = 0;
    auto [it, inserted] = g_placed.try_emplace(r.handle);
    if (!inserted) unplace_locked(it->second);
    Placed p;
    p.heap = hp;
    p.piece = piece;
    p.off = off;
    p.size = size;
    p.fixed = true;
    it->second = std::move(p);
    add_span_locked(*hp, r.handle, off, size, 'B', Desc{});
    ++hp->res;
    ++g_st.plive;
    ++g_st.pplaced;
    g_any.store(true, std::memory_order_relaxed);
    out.memory = piece->mem.memory;
    out.offset = piece->mem.offset + (off - piece->at);
    out.mapped = piece->mem.mapped ? static_cast<uint8_t*>(piece->mem.mapped) + (off - piece->at) : nullptr;
    return true;
}

// Sparse placement heaps (launcher runtime switch MACHLATOR_SPARSE_HEAPS=1, VkContext::sparse_heaps; 2026-12-18,
// Assassin's Creed Shadows: 3.9 GiB of placement heaps from its start on a phone that runs out of memory, ~19 % of them
// covered by the resources it places, data in 11-13 % of the CPU-visible part). Every such heap has a buffer over all of
// it, so its memory cannot be one allocation per piece with plain binding. Here each buffer at the game's offset is a
// sparse buffer (aliased residency), and the heap is backed in chunks allocated the first time a buffer is placed over
// them:
// - a new buffer: its chunks are allocated (host-visible ones mapped in place into the heap's reservation, so `contents`
//   is one address range as on a Mac); then bound for it, and for every live buffer over them (the whole-heap ones);
// - a buffer that only spans the heap allocates nothing: it gets the chunks there are, and later ones as they come. Which
//   ones those are: metal_runtime_heap_rules.hpp (0.4.83 to 0.5.88 took real buffers for them, too);
// - the game also keeps data in its spanning buffers where it places nothing (0.4.83: 202 MiB written by the CPU
//   there, never seen by the GPU, a white screen). So a host-visible block's reservation has no access: the CPU's
//   first touch of a chunk faults, and the fault handler has the chunk backed and bound before the access runs again
//   (on_memory_fault, the fault worker); read() into it gets its chunks first (on_memory_prepare);
// - copies and fills into a spanning buffer back their range, a spanning buffer bound to a shader the chunk at its offset
//   (back_range); what a shader writes elsewhere, where nothing is placed, is still dropped (reads give zero);
// - a chunk only textures used is given back when the last of them is gone (chunk_idle_locked); any other stays until
//   the heap is gone and its last buffer with it: the game may still use those bytes through a spanning buffer;
// - textures are sparse-binding images over the same chunks (since 0.4.85).
// The binds go on the graphics queue in submission order, before the command buffers that use the buffer.
//
// Since 0.6.11 a heap lies at one range of GPU addresses where the driver allows it (VkContext::heap_ranges, kgsl_range.hpp):
// "sparse buffer", "sparse-binding image" and "bound" above are then an ordinary buffer or image bound to that range, and a
// chunk's memory is put under it by the kernel, once, whatever lies over it. Everything about chunks is the same, but the
// chunk behind one that is used up to its end gets its memory together with it (memory_ahead_locked).
using SparseBinds = std::vector<vk::VkContext::SparseBufferBind>;

// The part of a buffer at [boff, boff + bsz) of the block that lies in chunk c, if the chunk is backed.
void add_chunk_bind(const Block& blk, size_t c, VkBuffer buf, VkDeviceSize boff, VkDeviceSize bsz, SparseBinds& binds,
                    VkImage img = VK_NULL_HANDLE) {
    if (blk.chunks[c] == VK_NULL_HANDLE) return;
    const VkDeviceSize cb = static_cast<VkDeviceSize>(c) * blk.chunk, ce = cb + blk.chunk;
    const VkDeviceSize s = std::max(boff, cb), e = std::min(boff + bsz, ce);
    if (e <= s) return;
    binds.push_back(vk::VkContext::SparseBufferBind{buf, s - boff, e - s, blk.chunks[c], s - cb, img});
}

vk::VkContext::HeapPiece piece_of(const Block& blk, size_t c, VkDeviceMemory m, uint32_t id) {
    vk::VkContext::HeapPiece p;
    p.memory = m;
    p.size = blk.chunk;
    if (blk.range) {
        p.fd = blk.range.fd;
        p.range = blk.range.id;
        p.id = id;
        p.at = static_cast<VkDeviceSize>(c) * blk.chunk;
    }
    return p;
}

// What the CPU wrote on anonymous pages where chunk c gets into its view (Block::anon), if anything. False: it cannot be
// carried over.
bool keep_cpu_bytes(Block& blk, size_t c, std::unique_ptr<uint8_t[]>& saved) {
    if (!blk.mapped || !blk.anon || !blk.anon[c].load(std::memory_order_acquire)) return true;
    uint8_t* at = static_cast<uint8_t*>(blk.mapped) + c * blk.chunk;
    saved.reset(new (std::nothrow) uint8_t[blk.chunk]);
    if (!saved) {
        // Backing it now would replace the CPU's bytes with zeros: it stays as it is, as when no chunk can be had.
        static bool s_said = false;
        if (!s_said) MLR_LOGE(kTag, "Sparse heap: no memory to carry a chunk's CPU bytes over; the chunk is not backed");
        s_said = true;
        return false;
    }
    if (mprotect(at, blk.chunk, PROT_READ | PROT_WRITE) == 0) {
        std::memcpy(saved.get(), at, blk.chunk);
    } else {
        saved.reset();
    }
    return true;
}

// A chunk that has its memory already into the CPU's view. In a heap the CPU fills it got it ahead of use: what the CPU wrote
// there meanwhile goes with it. (In a GPU-only heap the memory holds what the GPU wrote, and the caller tells of it.)
bool show_backed_chunk(Block& blk, size_t c) {
    std::unique_ptr<uint8_t[]> saved;
    if (!blk.late && !keep_cpu_bytes(blk, c, saved)) return false;
    if (!show_chunk(blk, c, blk.chunks[c])) return false;
    if (saved) std::memcpy(static_cast<uint8_t*>(blk.mapped) + c * blk.chunk, saved.get(), blk.chunk);
    if (!blk.late && blk.anon) blk.anon[c].store(0, std::memory_order_release);
    return true;
}

// Backs chunk c of a sparse block (g_mtx held): allocated, mapped in place into the reservation (a host type; what the
// CPU wrote there on anonymous pages first is copied in), and bound for every live buffer over it. A GPU-only heap's chunk
// is mapped only when the CPU touches it (`cpu`), and so is one that gets its memory ahead of use (`ahead`).
bool commit_chunk_locked(Block& blk, size_t c, SparseBinds& binds, bool cpu = false, bool ahead = false) {
    if (blk.chunks[c] != VK_NULL_HANDLE) {
        return (!cpu && (blk.late || ahead)) || !blk.mapped || blk.shown[c] || show_backed_chunk(blk, c);
    }
    uint8_t* at = blk.mapped ? static_cast<uint8_t*>(blk.mapped) + c * blk.chunk : nullptr;
    const bool written = at && blk.anon && blk.anon[c].load(std::memory_order_acquire);
    std::unique_ptr<uint8_t[]> saved;
    if (written && !keep_cpu_bytes(blk, c, saved)) return false;
    VkDeviceMemory m = VK_NULL_HANDLE;
    uint32_t id = 0;
    vk::VkContext::HeapPiece piece;
    if (!(blk.range ? g_vk->allocate_piece(blk.chunk, blk.type, m, id) : g_vk->allocate_block(blk.chunk, blk.type, m))) return false;
    piece.memory = m;
    piece.size = blk.chunk;
    if (blk.range) {
        // Every resource of the heap reaches it from here on. Nothing the GPU has to do yet uses it: it had no memory.
        if (!g_vk->bind_piece(blk.range, c * blk.chunk, id, blk.chunk)) {
            g_vk->free_piece(piece);
            return false;
        }
        piece = piece_of(blk, c, m, id);
    }
    if (at && ((!blk.late && !ahead) || cpu || written) && !show_chunk(blk, c, m)) {
        g_vk->free_piece(piece);
        return false;
    }
    if (saved) std::memcpy(at, saved.get(), blk.chunk);
    if (blk.anon) blk.anon[c].store(0, std::memory_order_release);
    blk.chunks[c] = m;
    if (blk.range) blk.chunk_ids[c] = id;
    blk.used[c] = ahead && written ? kChunkCpu : 0;
    blk.tail[c] = ahead && written;
    blk.changed[c] = std::chrono::steady_clock::now();
    blk.committed += blk.chunk;
    ++g_st.schunks;
    g_st.scommitted += blk.chunk;
    for (const auto& [handle, sb] : blk.sbufs) add_chunk_bind(blk, c, sb.buf, sb.off, sb.size, binds, sb.img);
    return true;
}

// After chunk c came into use (g_mtx held): the one behind it gets its memory now, while nothing reads the end of c, if that is
// going to be read (chunk_wants_next). One the CPU had written on anonymous pages is in use at once: then the next one too.
void memory_ahead_locked(Block& blk, size_t c, SparseBinds& binds) {
    for (; chunk_wants_next(blk, c); ++c) {
        if (!commit_chunk_locked(blk, c + 1, binds, /*cpu=*/false, /*ahead=*/true)) {
            ++g_st.sahead_fail;
            return;
        }
        ++g_st.sahead;
    }
}

// --- The CPU's first touch of a sparse block's chunk ---------------------------------------------------------------
// The fault handler runs on the faulting thread's small signal stack and may interrupt anything, so it does no work
// itself: it posts the address to the fault worker (a thread of the runtime's own) and waits for it (FaultDesk). If the
// worker does not answer in kFaultWaitSec (the faulting thread holds a lock the worker needs) or cannot back the chunk, the
// chunk gets anonymous pages: the CPU goes on, the GPU does not see those bytes until the chunk is backed later (they are
// copied in then). A chunk that has the GPU's memory already reads as zeros until the worker gets it mapped (Block::late).
constexpr int kFaultWaitSec = 3, kFaultAgainMs = 1000;
FaultDesk& g_faults = *new FaultDesk;  // never destroyed: its worker and the handler run to the very end
std::atomic<bool> g_fault_ready{false};
std::atomic<pid_t> g_fault_worker_tid{0};

// The CPU reads zeros where the GPU has written (g_mtx held).
void note_zeros_locked(const Block& blk, size_t c, const char* why) {
    const uint64_t n = ++g_st.szero;
    if (n > 4 && (n & (n - 1)) != 0) return;
    MLR_LOGE(kTag, "Sparse heap: the CPU reads zeros from memory the GPU has written: %s (chunk %zu of a %.1f MiB block, case "
             "%llu of this run, %llu chunks mapped for the CPU)", why, c, static_cast<double>(blk.size) / (1024.0 * 1024.0),
             static_cast<unsigned long long>(n), static_cast<unsigned long long>(g_st.sshown));
}

FaultAnswer sparse_fault_commit(uintptr_t a, FaultAsk ask) {
    SparseBinds binds;
    bool ok = false;
    std::lock_guard bl(g_bind_mtx);
    {
        std::lock_guard lk(g_mtx);
        const int v = view_find(a);
        Block* blk = v >= 0 ? g_view_block[v] : nullptr;
        if (!blk || !blk->mapped) return FaultAnswer::kGone;
        const uintptr_t base = reinterpret_cast<uintptr_t>(blk->mapped);
        if (a < base || a >= base + blk->chunks.size() * blk->chunk) return FaultAnswer::kGone;  // the alignment slack
        const size_t c = static_cast<size_t>((a - base) / blk->chunk);
        const bool had = blk->chunks[c] != VK_NULL_HANDLE, unseen = had && !blk->shown[c];
        // Nobody waits any more: only a view that is missing is made good. A chunk without memory keeps what the CPU is
        // writing there on its anonymous pages until something is placed over it.
        if (ask != FaultAsk::kWaiting && !unseen) return FaultAnswer::kGone;
        const bool ahead = unseen && !blk->late;  // it had its memory before the CPU got there: all zeros until now
        if (ask == FaultAsk::kLeft && !ahead) note_zeros_locked(*blk, c, "no answer in time");
        ok = commit_chunk_locked(*blk, c, binds, /*cpu=*/true);
        if (ahead) {
            if (!ok) return FaultAnswer::kUnseen;  // tried again; the CPU's bytes are carried over then
            blk->used[c] |= kChunkCpu;
        } else if (unseen) {
            if (!ok) {
                if (ask == FaultAsk::kWaiting) note_zeros_locked(*blk, c, "it could not be mapped, tried again every second");
                return FaultAnswer::kUnseen;
            }
            ++g_st.slate;
            if (blk->anon && blk->anon[c].exchange(0, std::memory_order_acq_rel)) {
                if (ask == FaultAsk::kWaiting) note_zeros_locked(*blk, c, "no answer in time");  // it left meanwhile
                ++g_st.szero_over;
            }
        } else if (!ok) {
            ++g_st.sfault_fail;
        } else {
            if (!had) ++g_st.sfault_chunks;
            if (!had || !blk->late) blk->used[c] |= kChunkCpu;  // a look at what the GPU keeps there holds nothing
        }
        if (ok && blk->used[c] & kChunkCpu) {
            chunks_used(*blk, c, c, 0, /*whole=*/true);
            memory_ahead_locked(*blk, c, binds);
        }
        if (!binds.empty()) {
            ++g_st.sbind_calls;
            g_st.sbind_ranges += binds.size();
        }
    }
    if (!binds.empty() && !g_vk->bind_sparse_buffers(binds)) {
        std::lock_guard lk(g_mtx);
        ++g_st.sbind_fail;
    }
    return ok ? FaultAnswer::kReady : FaultAnswer::kFailed;
}

void fault_worker() {
    g_fault_worker_tid.store(static_cast<pid_t>(syscall(SYS_gettid)), std::memory_order_release);
    for (;;) g_faults.work(&sparse_fault_commit, kFaultAgainMs);
}

// core::g_memory_fault_hook: from the crash handler, on the faulting thread (async-signal context).
bool on_memory_fault(void* addr) {
    const uintptr_t a = reinterpret_cast<uintptr_t>(addr);
    const int v = view_find(a);
    if (v < 0) return false;
    const uintptr_t base = g_views[v].begin.load(std::memory_order_relaxed);
    const VkDeviceSize chunk = g_views[v].chunk.load(std::memory_order_relaxed);
    if (!chunk) return false;
    if (g_fault_ready.load(std::memory_order_acquire) &&
        g_fault_worker_tid.load(std::memory_order_acquire) != static_cast<pid_t>(syscall(SYS_gettid))) {
        const FaultWait w = g_faults.ask(a, kFaultWaitSec * 1000);
        if (w == FaultWait::kReady) return true;
        if (w != FaultWait::kNo) g_sfault_timeout.fetch_add(1, std::memory_order_relaxed);
    }
    // The heap may have gone during the wait, and another one may lie there now: then the access runs again.
    if (g_views[v].end.load(std::memory_order_acquire) <= a || g_views[v].begin.load(std::memory_order_relaxed) != base) {
        return view_find(a) >= 0;
    }
    // Anonymous pages for the chunk: the CPU goes on; the bytes reach the GPU when the chunk is backed.
    const uintptr_t idx = (a - base) / chunk;
    if (auto* an = g_views[v].anon.load(std::memory_order_acquire)) an[idx].store(1, std::memory_order_release);
    if (mprotect(reinterpret_cast<void*>(base + idx * chunk), chunk, PROT_READ | PROT_WRITE) != 0) return false;
    g_sfault_anon.fetch_add(1, std::memory_order_relaxed);
    return true;
}

// core::g_memory_prepare_hook: read() / pread() into a sparse block's reservation touch each chunk first (the kernel
// would answer EFAULT instead of faulting).
void on_memory_prepare(const void* p, size_t n) {
    if (g_view_count.load(std::memory_order_relaxed) == 0) return;
    const uintptr_t a = reinterpret_cast<uintptr_t>(p), e = a + n;
    for (int i = 0, views = g_view_end.load(std::memory_order_acquire); i < views; ++i) {
        const uintptr_t ve = g_views[i].end.load(std::memory_order_acquire);
        if (ve == 0) continue;
        const uintptr_t vb = g_views[i].begin.load(std::memory_order_relaxed);
        const uintptr_t s = std::max(a, vb), t = std::min(e, ve);
        const VkDeviceSize ch = g_views[i].chunk.load(std::memory_order_relaxed);
        if (s >= t || !ch) continue;
        g_sprepare.fetch_add(1, std::memory_order_relaxed);
        for (uintptr_t q = vb + (s - vb) / ch * ch; q < t; q += ch) {
            (void)*reinterpret_cast<const volatile uint8_t*>(std::max<uintptr_t>(q, s));
        }
    }
}

// Once, with the first host-visible sparse block (g_mtx held).
void start_fault_worker() {
    static bool started = false;
    if (started) return;
    started = true;
    std::thread(fault_worker).detach();
    g_fault_ready.store(true, std::memory_order_release);
    machlator::core::g_memory_prepare_hook.store(&on_memory_prepare, std::memory_order_release);
    machlator::core::g_memory_fault_hook.store(&on_memory_fault, std::memory_order_release);
}

// MemoryPlacer::sparse (ctx = the MTLHeap): a buffer at the game's offset in a sparse heap.
bool wants_sparse(void* ctx) {
    if (!t_fixed) return false;
    std::lock_guard lk(g_mtx);
    auto hit = g_heaps.find(ctx);
    return hit != g_heaps.end() && hit->second->sparse;
}

bool place_sparse(void* ctx, const vk::MemoryPlaceRequest& r, vk::MemoryPlacement& out) {
    std::vector<vk::VkContext::SparseBufferBind> binds;
    bool placed = false;
    std::lock_guard bl(g_bind_mtx);
    {
        std::lock_guard lk(g_mtx);
        t_over_alias = false;
        t_last_handle = 0;
        auto hit = g_heaps.find(ctx);
        if (hit == g_heaps.end() || !hit->second->sparse || !t_fixed) {
            ++g_st.sfb_other;
            return false;
        }
        const std::shared_ptr<Heap> hp = hit->second;
        Heap& h = *hp;
        const bool img = !r.is_buffer;
        const VkDeviceSize rsize = std::max<VkDeviceSize>(1, r.req.size);
        const VkDeviceSize align = std::max<VkDeviceSize>(1, r.req.alignment);
        const VkDeviceSize off = t_fixed_off;
        const bool host = (g_vk->memory_type_flags(r.mem_type) & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
        // Host-visible: one placed map (one kernel mapping) for each chunk the CPU gets to see (Block::late).
        const VkDeviceSize chunk = round_up(heap_chunk_bytes(host, h.declared), g_vk->placed_map_alignment());
        const VkDeviceSize bsize = round_up(h.declared + (1ULL << 20), chunk);  // slack for a rounded-up last buffer
        auto log_fb = [&](const char* why) {
            static uint32_t s_n = 0;
            if (s_n++ < 12) {
                MLR_LOGW(kTag, "Sparse placement heap %u (%.1f MiB): %s of %llu B at +0x%llx keeps its own memory "
                         "(%s, alignment %llu)", h.id, static_cast<double>(h.declared) / (1024.0 * 1024.0),
                         img ? "texture" : "buffer", static_cast<unsigned long long>(rsize),
                         static_cast<unsigned long long>(off), why, static_cast<unsigned long long>(align));
            }
        };
        // A texture must stay inside what the game reserved for it (heapTextureSizeAndAlign answers the image's real
        // size) and be uncompressed: the heap's other resources lie right next to it and, over time, under it.
        if (img && !g_vk->can_disable_image_compression()) {
            ++g_st.tfb_nocc;
            log_fb("the driver cannot turn its compression off");
            return false;
        }
        if (img && (t_fixed_tex_size == 0 || rsize > t_fixed_tex_size)) {
            ++g_st.tfb_size;
            log_fb("image larger than the game's reservation");
            return false;
        }
        if (img && (chunk % align != 0)) {
            ++g_st.sfb_align;
            log_fb("texture alignment larger than a chunk");
            return false;
        }
        if (off % align != 0) {
            ++g_st.sfb_align;
            log_fb("offset not at the sparse buffer's alignment");
            return false;
        }
        if (off + rsize > bsize) {
            ++g_st.sfb_end;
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
            nb->sparse = true;
            nb->type = r.mem_type;
            nb->size = bsize;
            nb->chunk = chunk;
            nb->chunks.assign(static_cast<size_t>(bsize / chunk), VK_NULL_HANDLE);
            nb->refs.assign(nb->chunks.size(), 0);
            nb->used.assign(nb->chunks.size(), 0);
            nb->shown.assign(nb->chunks.size(), 0);
            nb->tail.assign(nb->chunks.size(), 0);
            nb->within = static_cast<size_t>((h.declared + chunk - 1) / chunk);
            nb->changed.resize(nb->chunks.size());
            nb->late = h.storage == 2;
            nb->idle_since.resize(nb->chunks.size());
            static uint64_t s_alias = 0;  // above every device address; 2^40 bytes apart
            nb->alias_base = (1ULL << 62) + ((++s_alias & 0x1fffffULL) << 40);
            if (g_vk->heap_ranges()) {
                if (!g_vk->allocate_range(bsize, r.mem_type, nb->range)) {
                    ++g_st.sfb_alloc;
                    log_fb("no range of GPU addresses for the heap");
                    return false;
                }
                nb->chunk_ids.assign(nb->chunks.size(), 0);
            }
            if (host) {
                // Address space only, without access: the CPU's first touch of a chunk backs it (on_memory_fault).
                const VkDeviceSize a = g_vk->placed_map_alignment();
                nb->view_size = bsize + (a > kPage ? a : 0);
                void* v = mmap(nullptr, nb->view_size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
                if (v == MAP_FAILED) {
                    g_vk->free_range(nb->range);
                    ++g_st.sfb_alloc;
                    log_fb("no address space for the heap");
                    return false;
                }
                nb->view_base = v;
                nb->mapped = reinterpret_cast<void*>(round_up(reinterpret_cast<uintptr_t>(v), a));
                nb->anon.reset(new std::atomic<uint8_t>[nb->chunks.size()]);
                for (size_t i = 0; i < nb->chunks.size(); ++i) nb->anon[i].store(0, std::memory_order_relaxed);
                nb->view_slot = view_register(nb.get(), nb->mapped, bsize, chunk, nb->anon.get());
                if (nb->view_slot < 0) {
                    munmap(v, nb->view_size);
                    g_vk->free_range(nb->range);
                    ++g_st.sfb_alloc;
                    log_fb("too many sparse heaps");
                    return false;
                }
                start_fault_worker();
            }
            nb->free[0] = bsize;  // never taken from: free_block finds it whole
            g_st.free_bytes += bsize;
            ++g_st.sblocks;
            g_st.sdeclared += bsize;
            blk = nb.get();
            h.blocks.push_back(std::move(nb));
        }
        if (!blk->sparse || (r.need_map && !blk->mapped)) {
            ++g_st.sfb_other;
            log_fb(!blk->sparse ? "the heap has a plain block of this memory type" : "no host mapping for its type");
            return false;
        }
        // A handle still listed belongs to a buffer destroyed without take(): its old range must get no binds below.
        if (auto pit = g_placed.find(r.handle); pit != g_placed.end() && pit->second.block && pit->second.block->sparse) {
            pit->second.block->sbufs.erase(r.handle);
        }
        // A spanning buffer allocates nothing; any other one backs the chunks it covers (and the live buffers over those
        // get them too, whether or not this one is placed in the end).
        // A texture always backs its range: without sparse residency every byte of it must be bound.
        const SparseHeapView view{h.declared, h.storage == 2, h.storage != 2 && h.cache == 0, h.own_buffer};
        const bool spanning = !img && heap_buffer_spans(view, off, rsize);
        const bool own = !img && heap_own_buffer(view, off, rsize);
        const bool large = !img && !spanning && rsize >= h.declared / 2;  // up to 0.5.89 it got no memory
        const size_t c0 = static_cast<size_t>(off / chunk);
        const size_t c1 = std::min(static_cast<size_t>((off + rsize - 1) / chunk), blk->chunks.size() - 1);
        bool failed = false;
        size_t fresh = 0;
        std::vector<size_t> made;
        if (!spanning) {
            for (size_t c = c0; c <= c1; ++c) {
                const bool had = blk->chunks[c] != VK_NULL_HANDLE;
                const bool ok = commit_chunk_locked(*blk, c, binds);
                if (had) continue;  // not in the CPU's view: its first touch tries again
                if (!ok) {
                    failed = true;
                    break;
                }
                ++fresh;
                made.push_back(c);
            }
            (img ? g_st.stex_chunks : g_st.sbuf_chunks) += fresh;
        }
        {
            // Each kind has its own count; small heaps, of which there are thousands, are one of them.
            static uint32_t s_n[5] = {};
            const int kind = img ? 0 : heap_is_small(h.declared) ? 1 : large ? 2 : spanning ? 3 : 4;
            if (s_n[kind]++ < (kind == 1 ? 8u : 32u)) {
                MLR_LOGI(kTag, "Sparse placement heap %u (%.2f MiB, %s): %s of %.2f MiB at +0x%llx%s, %zu chunks of "
                         "%llu KiB backed for it", h.id, static_cast<double>(h.declared) / (1024.0 * 1024.0),
                         view.gpu_only ? "GPU only" : view.cpu_reads ? "the CPU reads it" : "the CPU fills it",
                         img ? "texture" : "buffer", static_cast<double>(rsize) / (1024.0 * 1024.0),
                         static_cast<unsigned long long>(off),
                         own ? " (the heap's own: backs nothing)" : spanning ? " (over half the heap: backs nothing)" : "",
                         fresh, static_cast<unsigned long long>(chunk / 1024));
            }
        }
        if (failed) {
            ++g_st.sfb_alloc;
            log_fb("a chunk could not be allocated or mapped");
            // The ones it got first hold memory for nobody: given back like a gone texture's.
            const auto now = std::chrono::steady_clock::now();
            for (const size_t c : made) queue_idle_chunk_locked(hp, blk, c, now);
        } else {
            const VkBuffer nbuf = img ? VK_NULL_HANDLE : reinterpret_cast<VkBuffer>(r.handle);
            const VkImage nimg = img ? reinterpret_cast<VkImage>(r.handle) : VK_NULL_HANDLE;
            if (spanning) ++g_st.sspan;
            if (large) {
                ++g_st.slarge;
                g_st.slarge_bytes += rsize;
            }
            for (size_t c = c0; c <= c1 && !blk->range; ++c) add_chunk_bind(*blk, c, nbuf, off, rsize, binds, nimg);
            ++blk->bound;
            auto [it, inserted] = g_placed.try_emplace(r.handle);
            if (!inserted) unplace_locked(it->second);
            Placed p;
            p.heap = hp;
            p.block = blk;
            p.off = off;
            p.size = rsize;
            p.fixed = true;
            p.sparse_img = img;
            p.counted = !spanning;
            p.heap_own = own;
            if (p.heap_own) h.own_buffer = true;
            if (!spanning) {
                for (size_t c = c0; c <= c1; ++c) {
                    ++blk->refs[c];
                    if (!img) blk->used[c] |= kChunkBuf;
                }
                chunks_used(*blk, c0, c1, off + rsize, /*whole=*/!blk->late);  // the CPU sees all of a chunk
                memory_ahead_locked(*blk, c1, binds);
            }
            it->second = std::move(p);
            if (!blk->range) blk->sbufs[r.handle] = Block::SparseBuf{nbuf, off, rsize, nimg};
            // Overlap audit (0.4.48); a texture's span comes from note_tex_span with the size the game was told.
            if (!img) add_span_locked(h, r.handle, off, rsize, 'B', Desc{});
            ++h.res;
            if (img) {
                ++g_st.stex;
                ++g_st.stex_placed;
                g_st.stex_bytes += rsize;
            } else {
                ++g_st.sbuffers;
                ++g_st.splaced;
            }
            g_any.store(true, std::memory_order_relaxed);
            out.memory = blk->range.memory;
            out.offset = blk->range ? off : 0;
            out.sparse = !blk->range;
            out.mapped = blk->mapped && !img ? static_cast<uint8_t*>(blk->mapped) + off : nullptr;
            out.alias_addr = blk->range ? 0 : blk->alias_base + off;  // 0: a byte has one device address
            out.sparse_span = spanning;
            placed = true;
            t_sparse_placed = true;
        }
        if (!binds.empty()) {
            ++g_st.sbind_calls;
            g_st.sbind_ranges += binds.size();
        }
    }
    // Outside g_mtx (the queue lock comes after it), still under g_bind_mtx: no buffer named here is destroyed meanwhile.
    if (!binds.empty() && !g_vk->bind_sparse_buffers(binds)) {
        std::lock_guard lk(g_mtx);
        ++g_st.sbind_fail;
    }
    return placed;
}

// The GPU is about to write [off, off + size) of a buffer that spans a sparse heap (a blit's destination), or a shader
// gets it bound at `off` (how much it reaches is not known: heap_bound_reach): the chunks there get memory first, or the writes
// would be dropped. The binds go on the queue now, before the command buffer being recorded. Any other handle: nothing.
// Called without the recording lock.
void back_range(uint64_t handle, VkDeviceSize off, VkDeviceSize size, bool blit) {
    if (!handle || !size || !g_any.load(std::memory_order_relaxed)) return;
    auto range = [&](Block*& blk, size_t& c0, size_t& c1) {
        auto it = g_placed.find(handle);
        if (it == g_placed.end() || !it->second.block || !it->second.block->sparse || off >= it->second.size) return false;
        blk = it->second.block;
        const VkDeviceSize want = blit ? size : std::max<VkDeviceSize>(size, heap_bound_reach(it->second.heap_own));
        const VkDeviceSize b = it->second.off + off, e = b + std::min(want, it->second.size - off);
        c0 = static_cast<size_t>(b / blk->chunk);
        c1 = std::min(static_cast<size_t>((e - 1) / blk->chunk), blk->chunks.size() - 1);
        if (!it->second.counted) {  // through a spanning buffer: the chunk holds more than textures from here on
            for (size_t c = c0; c <= c1; ++c) blk->used[c] |= kChunkGpu;
            if (!blit) blk->shader_from = std::min(blk->shader_from, c0);
            chunks_used(*blk, c0, c1, e, /*whole=*/!blit || !blk->late);
        }
        for (size_t c = c0; c <= c1; ++c) {
            if (blk->chunks[c] == VK_NULL_HANDLE) return true;
        }
        return chunk_wants_next(*blk, c1);
    };
    Block* blk = nullptr;
    size_t c0 = 0, c1 = 0;
    {
        std::lock_guard lk(g_mtx);
        if (!range(blk, c0, c1)) return;
    }
    SparseBinds binds;
    std::lock_guard bl(g_bind_mtx);
    {
        std::lock_guard lk(g_mtx);
        if (!range(blk, c0, c1)) return;
        for (size_t c = c0; c <= c1; ++c) {
            if (blk->chunks[c] != VK_NULL_HANDLE) continue;
            if (!commit_chunk_locked(*blk, c, binds)) {
                if (g_st.sgpu_fail++ < 4) {
                    MLR_LOGE(kTag, "Sparse placement heap: no memory for a chunk the GPU writes: the write is lost");
                }
                break;
            }
            blk->used[c] |= kChunkGpu;  // commit_chunk_locked cleared it
            blk->tail[c] = 1;           // ... and this: of the last one more than is known here, at worst
            ++(blit ? g_st.sblit_chunks : g_st.sbound_chunks);
        }
        memory_ahead_locked(*blk, c1, binds);
        if (!binds.empty()) {
            ++g_st.sbind_calls;
            g_st.sbind_ranges += binds.size();
        }
    }
    if (!binds.empty() && !g_vk->bind_sparse_buffers(binds)) {
        std::lock_guard lk(g_mtx);
        ++g_st.sbind_fail;
    }
}
void back_blit_dst(const vk::VkAllocatedBuffer& b, VkDeviceSize off, VkDeviceSize size) {
    if (b.sparse_span) back_range(reinterpret_cast<uint64_t>(b.buffer), off, size, /*blit=*/true);
}
// A buffer bound to a shader. Returns the handle for a later change of the offset alone, 0 when it needs no care.
uint64_t back_bound(const vk::VkAllocatedBuffer* b, VkDeviceSize off) {
    if (!b || !b->sparse_span) return 0;
    const uint64_t h = reinterpret_cast<uint64_t>(b->buffer);
    back_range(h, off, 1, /*blit=*/false);
    return h;
}

// After a buffer was placed at the game's offset: its device address must be the block's base + offset (the game adds
// offsets to the whole-heap buffer's address). Vulkan does not promise it; Turnip and Adreno's driver give it. Sparse
// heaps whose buffers have address ranges of their own over the same memory (no Block::range): the check does not apply.
void note_bda(uint64_t handle, uint64_t addr) {
    if (!handle || !addr || !g_any.load(std::memory_order_relaxed)) return;
    std::lock_guard lk(g_mtx);
    auto it = g_placed.find(handle);
    if (it == g_placed.end() || !it->second.fixed || (!it->second.block && !it->second.piece)) return;
    if (it->second.block && it->second.block->sparse && !it->second.block->range) return;
    uint64_t& known = it->second.piece ? it->second.piece->base_bda : it->second.block->base_bda;
    const uint64_t base = addr - it->second.off;
    if (known == 0) {
        known = base;
    } else if (known != base) {
        if (g_st.pbda_bad++ < 8) {
            MLR_LOGE(kTag, "Placement heap %u: buffer at +0x%llx has device address 0x%llx, not block base 0x%llx + "
                     "offset: the game's addresses miss it", it->second.heap ? it->second.heap->id : 0,
                     static_cast<unsigned long long>(it->second.off), static_cast<unsigned long long>(addr),
                     static_cast<unsigned long long>(known));
        }
    }
}

// A faulting address in a heap that lies at a range of its own: the chunk there, whether it has memory, and since when.
void describe_range_address(uint64_t addr) {
    std::lock_guard lk(g_mtx);
    const auto now = std::chrono::steady_clock::now();
    for (const auto& [ptr, hp] : g_heaps) {
        if (!hp || !hp->sparse) continue;
        for (const auto& b : hp->blocks) {
            if (!b->range || !b->base_bda || addr < b->base_bda || addr - b->base_bda >= b->size) continue;
            const uint64_t off = addr - b->base_bda;
            const size_t c = static_cast<size_t>(off / b->chunk);
            char since[64] = "never had any";
            if (b->changed[c].time_since_epoch().count() != 0) {
                std::snprintf(since, sizeof(since), "since %.1f ms", std::chrono::duration<double, std::milli>(now - b->changed[c]).count());
            }
            MLR_LOGE(kTag, "  addr 0x%llx: in heap %u (%.1f MiB, %s) at +0x%llx, +0x%llx into chunk %zu of %llu KiB: %s memory (%s), "
                     "%u resources over it, used 0x%x; the chunk in front: %s, %s", static_cast<unsigned long long>(addr), hp->id,
                     static_cast<double>(hp->declared) / (1024.0 * 1024.0), hp->storage == 2 ? "GPU only" : "seen by the CPU",
                     static_cast<unsigned long long>(off), static_cast<unsigned long long>(off % b->chunk), c,
                     static_cast<unsigned long long>(b->chunk / 1024), b->chunks[c] ? "with" : "WITHOUT", since, b->refs[c],
                     b->used[c], c && chunk_in_use(*b, c - 1) ? "in use" : "not in use", c && b->tail[c - 1] ? "to its end" : "not to its end");
            return;
        }
    }
}

// Placement heap overlaps (0.4.48, Death Stranding's distant terrain and cliffs blinking): the game's own plan of a
// placement heap, buffers at its offsets and textures at theirs (textures have memory of their own here, so a texture
// and a buffer the game put over the same bytes do not share them as on a Mac). Each new range is checked against the
// live ones of the other kind, and textures against textures. Buffer over buffer is the game's own plan and works here as
// on a Mac: not looked at (with thousands of buffers in a heap that scan took most of the time). The buffers
// that span (most of) the heap are left out (every range lies inside them). Counted, and the first ones logged.
struct Span {
    VkDeviceSize off = 0, end = 0;
    char kind = '?';
    Desc desc;
    bool whole = false;  // a buffer over half the heap or more
};
struct SpanSet {
    // (offset, handle), one ordered index per kind. The handle in the key makes removal exact at duplicate offsets;
    // keeping buffers and textures apart means a new buffer never scans the heap's other buffers in a normal run.
    SpanOffsetIndex buf_by_off;
    SpanOffsetIndex tex_by_off;
    std::unordered_map<uint64_t, Span> spans;  // handle -> range
};
std::unordered_map<uint32_t, SpanSet> g_spans;        // heap id -> its live ranges (under g_mtx)
std::unordered_map<uint64_t, uint32_t> g_span_heap;   // handle -> heap id
struct OverlapStats {
    uint64_t tb = 0, bt = 0, tt = 0;                  // new texture over buffer, buffer over texture, ...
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
            const Span& sp = it->second;
            if (!sp.whole) {
                auto& ix = sp.kind == 'T' ? ss.tex_by_off : ss.buf_by_off;
                ix.erase(sp.off, handle);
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
    // The audit of what lies over what gives counters and log lines, nothing else, and it ran for every texture and buffer a
    // game places, under the heaps' lock: Assassin's Creed Shadows makes 17 - 47 textures a frame while it streams, each over
    // about 21 others (6 - 7 us a texture on a PC, 1.3 - 1.6 without the look). Now only with performance diagnostics; the
    // order by offset is kept for it alone (remove_span_locked's erase finds nothing to take out otherwise).
    if (!s.whole && g_perf_diag) {
        auto scan = [&](const SpanOffsetIndex& ix) {
            ix.for_overlap_candidates(off, s.end, [&](uint64_t, uint64_t other) {
                auto oit = ss.spans.find(other);
                if (oit == ss.spans.end()) return;
                const Span& o = oit->second;
                if (o.end <= off) return;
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
                }
                if (g_ov.logged < 40) {
                    ++g_ov.logged;
                    MLR_LOGI(kTag, "Placement heap overlap #%llu: heap %u (%.1f MiB) new %s at +0x%llx over %s at +0x%llx "
                             "(%llu B shared)%s", static_cast<unsigned long long>(g_ov.logged), h.id,
                             static_cast<double>(h.declared) / (1024.0 * 1024.0), desc_str(s.desc, size).c_str(),
                             static_cast<unsigned long long>(off), desc_str(o.desc, o.end - o.off).c_str(),
                             static_cast<unsigned long long>(o.off), static_cast<unsigned long long>(ov),
                             kind != o.kind ? " - TEXTURE AND BUFFER: separate memory here, the same bytes on a Mac" : "");
                }
            });
        };
        if (kind == 'T') {
            scan(ss.buf_by_off);
            scan(ss.tex_by_off);
        } else {
            scan(ss.tex_by_off);
        }
        auto& ix = kind == 'T' ? ss.tex_by_off : ss.buf_by_off;
        ix.insert(off, size, handle);
    }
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

// The live textures of placement heaps by their place, for the next one like them there: it gets their image
// (metal_runtime_heap_twins.hpp). A leaf lock.
std::mutex g_twins_mtx;
HeapTwins<MlrMTLTexture> g_twins;
std::atomic<uint64_t> g_twins_made{0};

PlacedTexture placed_texture(const MlrMTLTextureDescriptor* d) {
    const auto one = [](uint64_t v) { return std::max<uint64_t>(v, 1); };
    return {d->texture_type, d->pixel_format, d->usage, d->resource_options, one(d->width), one(d->height), one(d->depth),
            one(d->mipmap_level_count), one(d->array_length), one(d->sample_count), d->swizzle};
}
void list_texture(const void* heap, uint64_t off, MlrMTLTexture* t, const MlrMTLTextureDescriptor* d) {
    std::lock_guard lk(g_twins_mtx);
    g_twins.add(heap, off, t, placed_texture(d));
    t->listed_heap = heap;
}
void listed_texture_gone(const MlrMTLTexture* t) {
    std::lock_guard lk(g_twins_mtx);
    g_twins.gone(t->listed_heap, t->heap_offset, t);
}
void listed_heap_gone(const void* heap) {
    std::lock_guard lk(g_twins_mtx);
    g_twins.heap_gone(heap);
}

// A texture bound at the game's offset in its placement heap's block (g_tex_place): counted inside the heap, not as
// memory of its own next to it.
bool is_fixed_tex(uint64_t handle) {
    if (!handle || !g_any.load(std::memory_order_relaxed)) return false;
    std::lock_guard lk(g_mtx);
    auto it = g_placed.find(handle);
    return it != g_placed.end() && it->second.fixed && it->second.tex;
}

// heapTextureSizeAndAlign answer grown to the image's real size (g_tex_place): counted for the log.
void note_tex_size_grown(uint64_t by) {
    std::lock_guard lk(g_mtx);
    ++g_st.tsize_grown;
    g_st.tsize_grown_bytes += by;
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
    if (r.sparse) return place_sparse(ctx, r, out);
    std::unique_lock lk(g_mtx);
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
    if (h.sparse) {
        // A sparse heap's blocks have no memory of their own: textures, buffers without an offset (and the plain buffer a
        // refused sparse one was made again as) keep memory of their own.
        ++g_st.pfb_tex;
        return false;
    }
    if (h.in_pieces && r.is_buffer && t_fixed) return place_piece(lk, hp, r, out);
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
    it->second = Placed{hp, blk, nullptr, off, size, false};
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
    std::unique_lock<std::mutex> bl;
    if (g_vk && g_vk->sparse_heaps()) bl = std::unique_lock<std::mutex>(g_bind_mtx);
    std::lock_guard lk(g_mtx);
    remove_span_locked(handle);  // the overlap audit goes with the cancelled placement
    auto it = g_placed.find(handle);
    if (it == g_placed.end()) return;
    Placed p = std::move(it->second);
    g_placed.erase(it);
    if (p.block && p.block->sparse) p.block->sbufs.erase(handle);
    unplace_locked(p);
}

// Before a released buffer / image is destroyed: its placement leaves the table (the handle value may be reused by
// another thread as soon as the object is gone). Empty (block == nullptr) when it was not placed.
Placed take(uint64_t handle) {
    if (!handle || !g_any.load(std::memory_order_relaxed)) return {};
    // Sparse heaps: a bind being worked out or submitted may name this buffer; it is destroyed only after that.
    std::unique_lock<std::mutex> bl;
    if (g_vk && g_vk->sparse_heaps()) bl = std::unique_lock<std::mutex>(g_bind_mtx);
    std::lock_guard lk(g_mtx);
    remove_span_locked(handle);  // overlap audit: buffers and placement heap textures
    auto it = g_placed.find(handle);
    if (it == g_placed.end()) return {};
    Placed p = std::move(it->second);
    g_placed.erase(it);
    if (p.block && p.block->sparse) p.block->sbufs.erase(handle);  // no bind names it from now on
    return p;
}

// After it was destroyed: its range (unless makeAliasable gave it back already) and its hold on the block.
void give_back(Placed& p) {
    if (!p.block && !p.piece) return;
    std::lock_guard lk(g_mtx);
    unplace_locked(p);
}

// The chunks whose last texture went kChunkIdleMs ago (IdleChunk), at most kMax of them a call: taken out of every live
// buffer over them and out of the CPU's view. `out`: their memory, which the caller frees once the GPU is past the unbinds
// (vk::VkContext::free_piece: it is taken out of a heap's address range then). Called by reap_released_resources.
void give_back_chunks(std::vector<vk::VkContext::HeapPiece>& out) {
    if (g_idle_chunk_count.load(std::memory_order_relaxed) == 0 || !g_vk || !g_vk->unmap_keeps_reservation()) return;
    constexpr size_t kMax = 64;
    const auto due = std::chrono::steady_clock::now() - std::chrono::milliseconds(kChunkIdleMs);
    {
        std::lock_guard lk(g_mtx);
        if (g_idle_chunks.empty() || g_idle_chunks.front().since > due) return;
    }
    SparseBinds binds;
    std::lock_guard bl(g_bind_mtx);
    {
        std::lock_guard lk(g_mtx);
        while (!g_idle_chunks.empty() && out.size() < kMax && g_idle_chunks.front().since <= due) {
            const IdleChunk it = std::move(g_idle_chunks.front());
            g_idle_chunks.pop_front();
            Block* blk = nullptr;
            for (const auto& b : it.heap->blocks) {
                if (b.get() == it.block) blk = b.get();
            }
            if (!blk || !chunk_idle_locked(*it.heap, *blk, it.chunk)) continue;  // gone, in use again, or given back
            if (blk->idle_since[it.chunk] != it.since) continue;  // used since and idle again: a later entry is for that
            const VkDeviceSize cb = static_cast<VkDeviceSize>(it.chunk) * blk->chunk, ce = cb + blk->chunk;
            for (const auto& [handle, sb] : blk->sbufs) {
                const VkDeviceSize s = std::max(sb.off, cb), e = std::min(sb.off + sb.size, ce);
                if (e <= s) continue;
                binds.push_back(vk::VkContext::SparseBufferBind{sb.buf, s - sb.off, e - s, VK_NULL_HANDLE, 0, sb.img});
            }
            const VkDeviceMemory m = blk->chunks[it.chunk];
            hide_chunk(*blk, it.chunk, m);
            blk->chunks[it.chunk] = VK_NULL_HANDLE;
            blk->changed[it.chunk] = std::chrono::steady_clock::now();
            blk->committed -= std::min(blk->committed, blk->chunk);
            if (g_st.schunks) --g_st.schunks;
            g_st.scommitted -= std::min<uint64_t>(g_st.scommitted, blk->chunk);
            ++g_st.sgiven;
            g_st.sgiven_bytes += blk->chunk;
            out.push_back(piece_of(*blk, it.chunk, m, blk->range ? blk->chunk_ids[it.chunk] : 0));
        }
        g_idle_chunk_count.store(g_idle_chunks.size(), std::memory_order_relaxed);
        if (!binds.empty()) {
            ++g_st.sbind_calls;
            g_st.sbind_ranges += binds.size();
        }
    }
    if (!binds.empty() && !g_vk->bind_sparse_buffers(binds)) {
        std::lock_guard lk(g_mtx);
        ++g_st.sbind_fail;
    }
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
        if (h->in_pieces) {
            if (g_st.cheaps) --g_st.cheaps;
            g_st.cdeclared -= std::min<uint64_t>(g_st.cdeclared, h->declared);
        }
    } else if (g_st.heaps) {
        --g_st.heaps;
    }
    h->dead = true;
    if (h->in_pieces) {
        for (const RestingPiece& r : g_resting) {
            if (r.heap == h) end_rest_locked(r);
        }
        std::erase_if(g_resting, [&](const RestingPiece& r) { return r.heap == h; });
        g_resting_count.store(g_resting.size(), std::memory_order_relaxed);
    }
    // Blocks nothing is bound to go now; the others when their last resource does (each Placed keeps the Heap).
    std::vector<Block*> idle;
    for (auto& b : h->blocks) {
        if (b->bound == 0) idle.push_back(b.get());
    }
    for (Block* b : idle) free_block(*h, b);
}

// -[MTLDevice newHeapWithDescriptor:] (type: MTLHeapType, 0 = automatic; storage: MTLStorageMode; cache: MTLCPUCacheMode).
void heap_created(const void* heap, uint64_t type, uint64_t size, uint64_t storage, uint64_t cache) {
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
        h->cache = cache;
        h->placement = true;
        h->sparse = g_vk && g_vk->sparse_heaps();  // place_sparse
        h->in_pieces = pieces_on() && !h->sparse && !tex_place_on();
        if (h->in_pieces) {
            ++g_st.cheaps;
            g_st.cdeclared += size;
            static bool s_said = false;
            if (!std::exchange(s_said, true)) {
                MLR_LOGI(kTag, "Placement heaps in pieces: memory only where the game has a buffer (MACHLATOR_HEAP_PIECES=0: the "
                         "whole heap at once)");
            }
        }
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

// "Placement heap use" line (2026-12-18, Assassin's Creed Shadows: its placement heaps hold 3.9 GiB from their creation,
// two of 608 MiB, and the phone runs out of memory): how much of each heap the game's own plan covers, the union of
// the live buffers and textures it placed at its offsets, the buffers over half the heap or more left out (each such
// one spans the heap). What lies outside that union is memory the heap holds and no placed resource names; with a
// whole-heap buffer the game may still reach it through that buffer, so the figure is a lower bound of what is used.
// It says how much backing only the used parts of a heap (sparse binding) could save.
void log_heap_use_locked() {
    struct Use {
        uint32_t id = 0;
        VkDeviceSize declared = 0, used = 0;
        uint32_t bufs = 0, texs = 0, whole = 0;
    };
    std::vector<Use> uses;
    for (const auto& [ptr, hp] : g_heaps) {
        if (!hp || !hp->placement) continue;
        Use u;
        u.id = hp->id;
        u.declared = hp->declared;
        auto sit = g_spans.find(hp->id);
        if (sit != g_spans.end()) {
            std::vector<std::pair<VkDeviceSize, VkDeviceSize>> r;
            r.reserve(sit->second.spans.size());
            for (const auto& [handle, s] : sit->second.spans) {
                if (s.whole) {
                    ++u.whole;
                    continue;
                }
                (s.kind == 'T' ? u.texs : u.bufs)++;
                r.emplace_back(s.off, std::min<VkDeviceSize>(s.end, hp->declared));
            }
            std::sort(r.begin(), r.end());
            VkDeviceSize cb = 0, ce = 0;
            bool open = false;
            for (const auto& [b, e] : r) {
                if (e <= b) continue;
                if (open && b <= ce) {
                    ce = std::max(ce, e);
                    continue;
                }
                if (open) u.used += ce - cb;
                cb = b;
                ce = e;
                open = true;
            }
            if (open) u.used += ce - cb;
        }
        uses.push_back(u);
    }
    if (uses.empty()) return;
    std::sort(uses.begin(), uses.end(), [](const Use& a, const Use& b) { return a.declared > b.declared; });
    auto mib = [](uint64_t b) { return static_cast<double>(b) / (1024.0 * 1024.0); };
    VkDeviceSize all_decl = 0, all_used = 0;
    for (const Use& u : uses) {
        all_decl += u.declared;
        all_used += u.used;
    }
    std::string line;
    char b[200];
    std::snprintf(b, sizeof(b), "Placement heap use: %zu heaps, %.1f MiB declared, %.1f MiB (%.0f %%) covered by "
                  "resources at the game's offsets (whole-heap buffers left out)", uses.size(), mib(all_decl),
                  mib(all_used), all_decl ? 100.0 * static_cast<double>(all_used) / static_cast<double>(all_decl) : 0.0);
    line = b;
    size_t shown = 0;
    for (const Use& u : uses) {
        if (shown++ == 16) {
            line += " | ...";
            break;
        }
        std::snprintf(b, sizeof(b), " | heap %u %.1f MiB: %.1f MiB (%.0f %%), %u buffers %u textures, %u whole-heap",
                      u.id, mib(u.declared), mib(u.used),
                      u.declared ? 100.0 * static_cast<double>(u.used) / static_cast<double>(u.declared) : 0.0, u.bufs,
                      u.texs, u.whole);
        line += b;
    }
    MLR_LOGI(kTag, "%s", line.c_str());
}

// "Placement heap touched" line (Debug switch MACHLATOR_HEAP_SCAN=1, every ~30 s; 2026-12-18, Assassin's Creed Shadows:
// 3.8 GiB of placement heaps, every one with whole-heap buffers, so the resources the game places say nothing of what
// it really uses). For each CPU-visible block: which 64 KiB pages (the sparse binding granule) hold anything but zeros,
// sampled at 16 bytes per 4 KiB. Memory comes zeroed from the driver, so a page still all zero was most likely never
// written: what backing only the written pages (sparse heaps) could save. GPU-only blocks cannot be read here and are
// counted apart. One block at a time under g_mtx (the block cannot go away while it is read).
void scan_heap_pages() {
    static const bool on = [] {
        const char* v = std::getenv("MACHLATOR_HEAP_SCAN");
        return v && std::strcmp(v, "1") == 0;
    }();
    static uint32_t s_calls = 0;
    if (!on || s_calls++ % 3 != 0) return;
    struct Item {
        const Heap* heap;
        const Block* block;
    };
    std::vector<Item> items;
    VkDeviceSize gpu_only = 0;
    uint32_t gpu_only_n = 0;
    {
        std::lock_guard lk(g_mtx);
        for (const auto& [ptr, hp] : g_heaps) {
            if (!hp || !hp->placement) continue;
            for (const auto& b : hp->blocks) {
                if (b->mapped) {
                    items.push_back({hp.get(), b.get()});
                } else {
                    gpu_only += b->size;
                    ++gpu_only_n;
                }
            }
        }
    }
    constexpr VkDeviceSize kGranule = 64 * 1024, kStep = 4096;
    VkDeviceSize scanned = 0, touched = 0, outside = 0;
    uint32_t blocks = 0, full_blocks = 0, empty_blocks = 0;
    VkDeviceSize biggest = 0, biggest_touched = 0;
    const auto t0 = std::chrono::steady_clock::now();
    for (const Item& it : items) {
        std::lock_guard lk(g_mtx);
        bool alive = false;  // the block is still one of a live heap's
        for (const auto& [ptr, hp] : g_heaps) {
            if (hp.get() != it.heap) continue;
            for (const auto& b : hp->blocks) alive = alive || b.get() == it.block;
        }
        if (!alive || !it.block->mapped) continue;
        const auto* base = static_cast<const volatile uint64_t*>(it.block->mapped);
        const VkDeviceSize size = it.block->size / kGranule * kGranule;
        VkDeviceSize t = 0;
        for (VkDeviceSize g = 0; g < size; g += kGranule) {
            // A sparse block's chunk without memory, or of a GPU-only heap, has no access (reading it would back or map
            // it): skipped, unless the CPU got anonymous pages there (bytes the GPU does not see yet).
            bool lost = false;
            if (it.block->sparse && it.block->chunk) {
                const size_t c = static_cast<size_t>(g / it.block->chunk);
                if (c >= it.block->chunks.size()) break;
                if (!it.block->shown[c]) {
                    if (!it.block->anon || !it.block->anon[c].load(std::memory_order_acquire)) continue;
                    lost = true;
                }
            }
            bool any = false;
            for (VkDeviceSize o = g; o < g + kGranule && !any; o += kStep) {
                const volatile uint64_t* p = base + o / sizeof(uint64_t);
                any = (p[0] | p[1]) != 0;
            }
            if (any) t += kGranule;
            if (any && lost) outside += kGranule;
        }
        ++blocks;
        scanned += size;
        touched += t;
        full_blocks += t == size;
        empty_blocks += t == 0;
        if (size > biggest) {
            biggest = size;
            biggest_touched = t;
        }
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    auto mib = [](uint64_t b) { return static_cast<double>(b) / (1024.0 * 1024.0); };
    MLR_LOGI(kTag, "Placement heap touched (Debug scan, %.0f ms): CPU-visible %u blocks %.1f MiB, %.1f MiB (%.0f %%) in "
             "64 KiB pages with data, %u blocks all written, %u untouched | largest block %.1f MiB: %.1f MiB written | "
             "GPU-only (not readable here) %u blocks %.1f MiB | sparse heaps: %.1f MiB written on anonymous pages (not "
             "seen by the GPU yet)",
             ms, blocks, mib(scanned), mib(touched), scanned ? 100.0 * static_cast<double>(touched) / scanned : 0.0,
             full_blocks, empty_blocks, mib(biggest), mib(biggest_touched), gpu_only_n, mib(gpu_only), mib(outside));
}

// "Sparse heap memory by use": the backed chunks of the sparse heaps by what holds them, the GPU-only heaps and the ones
// the CPU sees apart: under live resources; none live, but a buffer was placed there / the CPU wrote there / the GPU used
// it through a buffer over the heap (kept: the game may still use the bytes); left by textures (about to be given back).
void log_sparse_use_locked() {
    struct Use {
        VkDeviceSize live = 0, buf = 0, cpu = 0, gpu = 0, tex = 0, ahead = 0;
        uint32_t heaps = 0;
        std::map<VkDeviceSize, VkDeviceSize> by_heap;  // memory no live resource covers -> the heap's declared size
    } use[2];  // 0 Private, 1 the rest
    for (const auto& [ptr, hp] : g_heaps) {
        if (!hp || !hp->sparse) continue;
        Use& u = use[hp->storage == 2 ? 0 : 1];
        ++u.heaps;
        VkDeviceSize idle = 0;
        for (const auto& b : hp->blocks) {
            if (!b->sparse) continue;
            for (size_t c = 0; c < b->chunks.size(); ++c) {
                if (b->chunks[c] == VK_NULL_HANDLE) continue;
                if (b->refs[c]) {
                    u.live += b->chunk;
                    continue;
                }
                idle += b->chunk;
                (b->used[c] & kChunkCpu ? u.cpu : b->used[c] & kChunkBuf ? u.buf : b->used[c] & kChunkGpu || c >= b->shader_from
                     ? u.gpu : chunk_held(*b, c) ? u.ahead : u.tex) += b->chunk;
            }
        }
        if (idle) u.by_heap[idle] = hp->declared;
    }
    auto mib = [](uint64_t b) { return static_cast<double>(b) / (1024.0 * 1024.0); };
    for (int i = 0; i < 2; ++i) {
        const Use& u = use[i];
        if (!u.heaps) continue;
        std::string top;
        int n = 0;
        for (auto it = u.by_heap.rbegin(); it != u.by_heap.rend() && n < 8; ++it, ++n) {
            char b[64];
            std::snprintf(b, sizeof(b), "%s%.1f of %.0f", n ? ", " : "", mib(it->first), mib(it->second));
            top += b;
        }
        MLR_LOGI(kTag, "Sparse heap memory by use, MiB (%s, %u heaps): under live resources %.1f | nothing live over it: "
                 "written by the CPU %.1f, left by buffers %.1f, used through buffers over the heap %.1f, left by textures "
                 "%.1f, there ahead of use %.1f | heaps with the most of it: %s", i ? "heaps the CPU sees" : "GPU-only heaps", u.heaps, mib(u.live),
                 mib(u.cpu), mib(u.buf), mib(u.gpu), mib(u.tex), mib(u.ahead), top.empty() ? "-" : top.c_str());
    }
    if (g_st.sblocks) {
        MLR_LOGI(kTag, "Sparse heap memory given back after its textures (run): %llu chunks, %.1f MiB; waiting %zu%s",
                 static_cast<unsigned long long>(g_st.sgiven), mib(g_st.sgiven_bytes), g_idle_chunks.size(),
                 keep_chunks() ? " (switched off: MACHLATOR_SPARSE_KEEP=1)" : "");
    }
}

// "Heap memory" line, every ~10 s next to "Heaps (M4)".
void log_stats(double secs) {
    {
        std::lock_guard lk(g_mtx);
        log_heap_use_locked();
        log_sparse_use_locked();
    }
    scan_heap_pages();
    Stats s;
    OverlapStats ov;
    {
        std::lock_guard lk(g_mtx);
        s = g_st;
        ov = g_ov;
    }
    auto mib = [](uint64_t b) { return static_cast<double>(b) / (1024.0 * 1024.0); };
    if (const uint64_t twins = g_twins_made.load(std::memory_order_relaxed)) {
        MLR_LOGI(kTag, "Placement heap textures made again over a live one like them (run): %llu, each with that one's image",
                 static_cast<unsigned long long>(twins));
    }
    if (ov.textures && !g_perf_diag) {
        MLR_LOGI(kTag, "Placement heap textures at the game's offsets (run): %llu (what they lie over is counted with performance "
                 "diagnostics)", static_cast<unsigned long long>(ov.textures));
    } else if (ov.textures) {
        MLR_LOGI(kTag, "Placement heap overlaps (run): %llu textures at the game's offsets | new texture over a live buffer "
                 "%llu (%.1f MiB), new buffer over a live texture %llu (%.1f MiB) - those share bytes on a Mac, not here | "
                 "texture over texture %llu (%.1f MiB) (whole-heap buffers left out)",
                 static_cast<unsigned long long>(ov.textures), static_cast<unsigned long long>(ov.tb), mib(ov.tb_bytes),
                 static_cast<unsigned long long>(ov.bt), mib(ov.bt_bytes), static_cast<unsigned long long>(ov.tt),
                 mib(ov.tt_bytes));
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
    if (s.cheaps || s.cmade) {
        MLR_LOGI(kTag, "Placement heaps in pieces: %llu heaps, %.1f MiB declared, %.1f MiB of memory in %llu pieces (%.1f MiB without "
                 "a buffer, kept a moment for the next one) | run: %llu pieces made, %llu buffers inside a live one, %llu into one "
                 "that was kept, %llu pieces over a part of a live one (apart from it)",
                 static_cast<unsigned long long>(s.cheaps), mib(s.cdeclared), mib(s.cpiece_bytes),
                 static_cast<unsigned long long>(s.cpieces), mib(s.crest_bytes), static_cast<unsigned long long>(s.cmade),
                 static_cast<unsigned long long>(s.cshared), static_cast<unsigned long long>(s.cagain),
                 static_cast<unsigned long long>(s.capart));
    }
    if (s.sblocks || s.splaced || s.sfb_align || s.sfb_end || s.sfb_alloc || s.sfb_other) {
        MLR_LOGI(kTag, "Sparse placement heaps (runtime switch) %.1fs: %llu blocks, %.1f MiB declared, %.1f MiB backed in "
                 "%llu chunks (%.0f %%; %llu mapped for the CPU, %llu of GPU-only heaps it touched, %llu of them zeros at first, %llu "
                 "over): %llu for placed buffers, %llu for textures (alive %llu, %.1f MiB, run %llu), "
                 "%llu at the CPU's first touch (%llu could not be "
                 "made; %llu touches on anonymous pages, %llu of them after %d s without an answer; %llu reads into "
                 "them) | sparse buffers alive %llu (run %llu, %llu spanning a heap; %llu real ones over half of their "
                 "heap got memory, %.1f MiB) | binds: %llu calls, %llu ranges, "
                 "%llu failed | own memory instead: %llu offset off alignment, %llu past the end, %llu chunk "
                 "allocation / map failed, %llu other",
                 secs, static_cast<unsigned long long>(s.sblocks), mib(s.sdeclared), mib(s.scommitted),
                 static_cast<unsigned long long>(s.schunks),
                 s.sdeclared ? 100.0 * static_cast<double>(s.scommitted) / static_cast<double>(s.sdeclared) : 0.0,
                 static_cast<unsigned long long>(s.sshown), static_cast<unsigned long long>(s.slate),
                 static_cast<unsigned long long>(s.szero), static_cast<unsigned long long>(s.szero_over),
                 static_cast<unsigned long long>(s.sbuf_chunks), static_cast<unsigned long long>(s.stex_chunks),
                 static_cast<unsigned long long>(s.stex), mib(s.stex_bytes),
                 static_cast<unsigned long long>(s.stex_placed), static_cast<unsigned long long>(s.sfault_chunks),
                 static_cast<unsigned long long>(s.sfault_fail),
                 static_cast<unsigned long long>(g_sfault_anon.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_sfault_timeout.load(std::memory_order_relaxed)), kFaultWaitSec,
                 static_cast<unsigned long long>(g_sprepare.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(s.sbuffers), static_cast<unsigned long long>(s.splaced),
                 static_cast<unsigned long long>(s.sspan), static_cast<unsigned long long>(s.slarge), mib(s.slarge_bytes),
                 static_cast<unsigned long long>(s.sbind_calls), static_cast<unsigned long long>(s.sbind_ranges),
                 static_cast<unsigned long long>(s.sbind_fail), static_cast<unsigned long long>(s.sfb_align),
                 static_cast<unsigned long long>(s.sfb_end), static_cast<unsigned long long>(s.sfb_alloc),
                 static_cast<unsigned long long>(s.sfb_other));
        if (g_vk && g_vk->heap_ranges()) {
            const auto rs = g_vk->range_stats();
            MLR_LOGI(kTag, "Sparse placement heaps at GPU address ranges of their own (run): %llu ranges, memory put under them "
                     "%llu times, taken out %llu times (%llu more had gone with their heap), %.1f ms in the kernel, %llu refused; %llu "
                     "of them ahead of use (%llu could not be had)",
                     static_cast<unsigned long long>(rs.ranges), static_cast<unsigned long long>(rs.binds),
                     static_cast<unsigned long long>(rs.unbinds), static_cast<unsigned long long>(rs.late),
                     static_cast<double>(rs.ns) / 1e6,
                     static_cast<unsigned long long>(rs.failed), static_cast<unsigned long long>(s.sahead),
                     static_cast<unsigned long long>(s.sahead_fail));
        }
        MLR_LOGI(kTag, "Sparse placement heaps, the GPU's own writes through buffers that span a heap (run): %llu chunks "
                 "backed for copies and fills, %llu for buffers bound to shaders, %llu without memory",
                 static_cast<unsigned long long>(s.sblit_chunks), static_cast<unsigned long long>(s.sbound_chunks),
                 static_cast<unsigned long long>(s.sgpu_fail));
    }
    if ((tex_place_on() && (s.pheaps || s.tplaced)) || s.stex_placed || (s.sblocks && s.tfb_size)) {
        MLR_LOGI(kTag, "Placement heap textures in heap memory (Debug switch; sparse ones are in the line above, what "
                 "was left out and grown counts for both): alive %llu, %.1f MiB (run %llu) | own "
                 "memory instead: %llu larger than the game's reservation, %llu offset off alignment, %llu no block of "
                 "their memory type, %llu compression cannot be turned off | heapTextureSizeAndAlign answers grown to "
                 "the image's size: %llu (+%.1f MiB)",
                 static_cast<unsigned long long>(s.tlive), mib(s.tlive_bytes), static_cast<unsigned long long>(s.tplaced),
                 static_cast<unsigned long long>(s.tfb_size), static_cast<unsigned long long>(s.tfb_align),
                 static_cast<unsigned long long>(s.tfb_noblock), static_cast<unsigned long long>(s.tfb_nocc),
                 static_cast<unsigned long long>(s.tsize_grown), mib(s.tsize_grown_bytes));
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
    init_zero_locked(p.block->zero_buf, p.off, p.size, p.size);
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
