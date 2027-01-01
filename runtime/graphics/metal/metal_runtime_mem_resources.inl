// metal_runtime.cpp, part: Resource lifetime, MTLDevice / MTLBuffer / MTLTexture.
// Deferred release of buffers, textures and views, bindless slots, framebuffer cache purges, MTLDevice and
// MTLBuffer methods (new_mtl_buffer), MTLTexture and MTLTextureDescriptor.
// Included by metal_runtime.cpp inside its anonymous namespace, at this point of the file: one translation unit,
// so everything above in metal_runtime.cpp and its earlier parts is visible here (docs/runtime-audit.md,
// phase 5: split without changing the compiled code).

// --- Resource lifetime ----------------------------------------------------------------------------
// MTLBuffer / MTLTexture wrappers used to free only their host struct when the game released them:
// every VkBuffer / VkImage / VkDeviceMemory leaked, and texture gpuResourceIDs (= bindless slots) grew
// without bound, so after 8192 textures+views new ones aliased old slots (shaders mask the slot index).
// Now the wrappers' dtors queue their Vulkan objects here; reap_released_resources() destroys them once
// their RetireTicket is ready and returns texture slots (re-pointed at the fallback descriptors) to a
// free list. Views copy each other's VkImage/VkImageView handles, so an image and EVERY view created on
// it are destroyed together, when the last texture referencing the image is released.
// For the memory census (log_memory_census): what the game asked for.
struct ImageFacts {
    uint8_t kind = 0;  // g_img_bytes_by_kind index: 1 render target, 2 texture; 0 = not counted there
    uint32_t w = 0, h = 0, layers = 0, mips = 0, samples = 0, fmt = 0, usage = 0, type = 0;
    uint64_t created_frame = 0;
    uint32_t caller = 0;  // g_image_callers index, 0 = not taken
    uint64_t object = 0;  // the MTLTexture it was made for, veiled (start_holder_search); never followed as a pointer
};
struct ImageOwner : ImageFacts {
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize alloc_bytes = 0;  // size of `memory`, returned to VkContext's statistics with it
    uint64_t suballoc = 0;         // VkAllocatedImage::suballoc: a range of the GPU allocator's blocks (phase 3 M1)
    uint32_t mem_type = UINT32_MAX;  // VkAllocatedImage::mem_type and memory_bytes: `memory` may stay for the next image
    VkDeviceSize memory_bytes = 0;
    uint32_t refs = 0;
    std::vector<VkImageView> views;
};
// Where in the game textures are made, for the census: the innermost three of its return addresses (game_addresses), by
// number. Taken for images of kImageCallerBytes and more; guarded by g_release_mtx like the owners.
constexpr uint64_t kImageCallerBytes = 128ULL << 10;
using ImageCaller = std::array<uintptr_t, 3>;
std::vector<ImageCaller> g_image_callers{ImageCaller{}};
std::map<ImageCaller, uint32_t> g_image_caller_ids;
int game_addresses(uintptr_t* out, int most);
// "GPU memory: images" split by what the game made them for (the log line's "render targets ... textures ..."):
// [1] textures with MTLTextureUsageRenderTarget (G-buffer, shadow maps, post-processing targets), [2] the rest -
// the game's streamed textures, which its texture quality and the launcher's "Memory for the game" (mip floor,
// profiles/cp2077/cp2077_memory_budget.cpp) shrink. Only images whose memory VkContext counts (dedicated or the allocator's blocks;
// MTLHeap-placed ones are in the heap figure). The dimension cannot come from the Vulkan usage: dev_new_texture gives
// attachment usage to every format that can be one.
std::atomic<uint64_t> g_img_bytes_by_kind[3]{};
std::atomic<uint64_t> g_img_count_by_kind[3]{};
struct DeferredRelease {
    RetireTicket ticket{};
    vk::VkAllocatedBuffer buf{};
    VkAccelerationStructureKHR accel = VK_NULL_HANDLE;  // lives in `buf` (metal_runtime_raytracing.inl)
    VkImage image = VK_NULL_HANDLE;
    ImageOwner owner{};
    uint32_t slot = UINT32_MAX;
    uint32_t rbuf_slot = 0;  // read-only view slot of a released buffer (rbuf_slot_of), 0 = none
    std::vector<vk::VkContext::HeapPiece> chunks;  // sparse heap memory (heapmem::give_back_chunks)
    std::vector<VkPipeline> pipelines;  // of a released render / compute PSO (its variants included)
    std::shared_ptr<BufferMirror> mirror;  // of `buf`: the reports still read the game's side of it
};
std::mutex g_release_mtx;  // guards everything below
std::unordered_map<VkImage, ImageOwner> g_image_owners;
std::deque<DeferredRelease> g_releases;  // freed at the head; tens of thousands can wait during a level load
size_t g_release_armed = 0;  // entries at the head of g_releases whose ticket has its number (reap_released_resources)
// The ids of one kind of texture: base + slot, slots 1 .. slots - 2 (metal_shaders.hpp kTexBufHandleBit says why not the
// first and the last). Guarded by g_release_mtx.
struct TextureIds {
    uint64_t base;
    const char* what;
    uint32_t next = 1;
    std::vector<uint64_t> free;
    // machlator_slot_quarantine: freed slots with the present count they were freed at, oldest first.
    std::deque<std::pair<uint64_t, uint64_t>> quarantined;
    uint64_t refused = 0;  // textures that got no slot
};
TextureIds g_image_ids{kTexIdBase, "images"}, g_tbuf_ids{kTexIdBase + kTexBufHandleBit, "texture buffers"};
std::atomic<uint32_t> g_slot_quarantine_frames{0};
std::atomic<uint64_t> g_stat_freed_buffers{0}, g_stat_freed_buffer_bytes{0}, g_stat_freed_images{0},
    g_stat_recycled_slots{0}, g_stat_pipelines_retired{0};

// The VkPipelines of a PSO the game released: destroyed once command buffers that may use them are done (until
// 0.1.187 they were leaked; docs/optimization-audit-5.md, Ch5).
void retire_pipelines(std::vector<VkPipeline> pipes) {
    std::erase(pipes, VK_NULL_HANDLE);
    std::sort(pipes.begin(), pipes.end());
    pipes.erase(std::unique(pipes.begin(), pipes.end()), pipes.end());
    if (pipes.empty()) return;
    DeferredRelease d;
    d.ticket = make_retire_ticket();
    d.pipelines = std::move(pipes);
    std::lock_guard lock(g_release_mtx);
    g_releases.push_back(std::move(d));
}

// An id for a new image (or view of one) or texture buffer. With every slot taken the answer is the base of the kind: its
// slot holds the fallback, so the texture reads as empty and the next one freed goes to the next one made. (Until
// 2026-12-20 ids simply went on past the table and those were never freed, so a full table stayed full for good.)
uint64_t alloc_texture_id(bool buffer = false) {
    if (buffer) ensure_bindless_infra();  // how many slots there are
    TextureIds& ids = buffer ? g_tbuf_ids : g_image_ids;
    const uint32_t end = (buffer ? g_tbuf_slots : kMaxBindlessTextures) - 1;
    uint64_t refused = 0;
    {
        std::lock_guard lock(g_release_mtx);
        const uint32_t frames = g_slot_quarantine_frames.load(std::memory_order_relaxed);
        if (!ids.quarantined.empty() &&
            (ids.quarantined.front().second + frames <= g_present_count.load(std::memory_order_relaxed) ||
             ids.next + 1024 >= end)) {
            // Diagnostic (machlator_slot_quarantine): only slots that waited long enough; otherwise a fresh id, until the
            // table is nearly full.
            const uint64_t id = ids.quarantined.front().first;
            ids.quarantined.pop_front();
            return id;
        }
        if (!ids.free.empty()) {
            const uint64_t id = ids.free.back();
            ids.free.pop_back();
            return id;
        }
        if (ids.next < end) return ids.base + ids.next++;
        refused = ++ids.refused;
    }
    if ((refused & (refused - 1)) == 0) {
        MLR_LOGW(kTag, "All %u slots for %s are taken: the new one reads as empty (x%llu)", end - 1, ids.what,
                 static_cast<unsigned long long>(refused));
    }
    return ids.base;
}

// A new image (refs = 1, owned by `tex`) and the views created with it.
void image_owner_create(MlrMTLTexture* tex, std::initializer_list<VkImageView> views) {
    if (!tex || tex->vk_img.image == VK_NULL_HANDLE) return;
    ImageCaller from{};
    if (tex->vk_img.alloc_bytes >= kImageCallerBytes) game_addresses(from.data(), static_cast<int>(from.size()));
    std::lock_guard lock(g_release_mtx);
    ImageOwner& o = g_image_owners[tex->vk_img.image];
    o.caller = 0;
    if (from[0] != 0) {
        const auto it = g_image_caller_ids.find(from);
        if (it != g_image_caller_ids.end()) {
            o.caller = it->second;
        } else if (g_image_callers.size() < 512) {
            o.caller = static_cast<uint32_t>(g_image_callers.size());
            g_image_callers.push_back(from);
            g_image_caller_ids.emplace(from, o.caller);
        }
    }
    o.memory = tex->vk_img.memory;
    o.alloc_bytes = tex->vk_img.alloc_bytes;
    o.suballoc = tex->vk_img.suballoc;
    o.mem_type = tex->vk_img.mem_type;
    o.memory_bytes = tex->vk_img.memory_bytes;
    o.refs = 1;
    o.kind = 0;
    o.w = static_cast<uint32_t>(tex->width);
    o.h = static_cast<uint32_t>(tex->height);
    o.layers = static_cast<uint32_t>(std::max<uint64_t>(tex->depth, 1) * std::max<uint64_t>(tex->array_length, 1));
    o.mips = static_cast<uint32_t>(tex->mipmap_level_count);
    o.samples = static_cast<uint32_t>(tex->sample_count);
    o.fmt = static_cast<uint32_t>(tex->mtl_pixel_format);
    o.usage = static_cast<uint32_t>(tex->usage);
    o.type = static_cast<uint32_t>(tex->texture_type);
    o.created_frame = g_present_count.load(std::memory_order_relaxed);
    o.object = holders::veil(reinterpret_cast<uint64_t>(tex));
    if (o.alloc_bytes != 0 && (o.memory != VK_NULL_HANDLE || o.suballoc != 0)) {
        o.kind = (tex->usage & 0x4 /* MTLTextureUsageRenderTarget */) ? 1 : 2;
        g_img_bytes_by_kind[o.kind].fetch_add(o.alloc_bytes, std::memory_order_relaxed);
        g_img_count_by_kind[o.kind].fetch_add(1, std::memory_order_relaxed);
    }
    for (VkImageView v : views) {
        if (v != VK_NULL_HANDLE) o.views.push_back(v);
    }
    tex->own_mask |= kTexOwnImageRef;
}

// A view texture `v` sharing an existing image: one more reference, plus the views created for it.
void image_owner_add_view(MlrMTLTexture* v, std::initializer_list<VkImageView> views) {
    if (!v || v->vk_img.image == VK_NULL_HANDLE) return;
    std::lock_guard lock(g_release_mtx);
    auto it = g_image_owners.find(v->vk_img.image);
    if (it == g_image_owners.end()) return;  // image not tracked (e.g. swapchain): never released
    ++it->second.refs;
    for (VkImageView view : views) {
        if (view != VK_NULL_HANDLE) it->second.views.push_back(view);
    }
    v->own_mask |= kTexOwnImageRef;
}

// -[MTLHeap usedSize]: what the live resources made from a heap hold. Until 0.3.8 the number only grew (a failed
// allocation counted too), so a game that frees and reuses a heap saw it full for good.
namespace heap_use {
struct Entry {
    const void* heap = nullptr;
    uint64_t* used = nullptr;  // the heap's counter; the entry goes before the heap does (heap_gone)
    uint64_t bytes = 0;
    bool outside = false;      // memory of its own although its heap has a block of the declared size (g_outside)
};
std::mutex g_mtx;  // a leaf
std::unordered_map<const void*, Entry> g_entries;  // resource -> its heap
std::atomic<bool> g_any{false};
// Bytes of live resources made from a heap that holds a block of its whole declared size (a placement heap) while they
// have memory of their own (textures, heapmem::place_fixed_locked): on a Mac they lie inside the heap, so the game's
// -[MTLDevice currentAllocatedSize] counts them once, with the heap. Until 0.4.44 they were counted twice (Death
// Stranding: ~4.4 GiB answered against a 3 GiB recommendedMaxWorkingSetSize, every frame over its budget).
std::atomic<uint64_t> g_outside{0};
void add(const void* heap, uint64_t* used, const void* resource, uint64_t bytes, bool outside = false) {
    std::lock_guard lock(g_mtx);
    auto [it, fresh] = g_entries.try_emplace(resource);
    if (!fresh && it->second.outside) g_outside.fetch_sub(it->second.bytes, std::memory_order_relaxed);
    it->second = {heap, used, bytes, outside};
    if (outside) g_outside.fetch_add(bytes, std::memory_order_relaxed);
    __atomic_fetch_add(used, bytes, __ATOMIC_RELAXED);
    g_any.store(true, std::memory_order_release);
}
void gone(const void* resource) {  // released, or made aliasable: its bytes are free again
    if (!g_any.load(std::memory_order_acquire)) return;
    std::lock_guard lock(g_mtx);
    auto it = g_entries.find(resource);
    if (it == g_entries.end()) return;
    __atomic_fetch_sub(it->second.used, it->second.bytes, __ATOMIC_RELAXED);
    if (it->second.outside) g_outside.fetch_sub(it->second.bytes, std::memory_order_relaxed);
    g_entries.erase(it);
}
void heap_gone(const void* heap) {
    std::lock_guard lock(g_mtx);
    std::erase_if(g_entries, [heap](const auto& kv) {
        if (kv.second.heap != heap) return false;
        if (kv.second.outside) g_outside.fetch_sub(kv.second.bytes, std::memory_order_relaxed);
        return true;
    });
}
}  // namespace heap_use

void no_copy_gone(const void* buf);  // newBufferWithBytesNoCopy: the game's deallocator
void mtl_buffer_dtor(objc::ObjcObject* obj) {
    auto* b = static_cast<MlrMTLBuffer*>(obj);
    heap_use::gone(b);
    no_copy_gone(b);
    stage0::resource_gone(b);
    if (b->heap) {
        void* h = b->heap;
        b->heap = nullptr;
        objc::release_object(static_cast<objc::ObjcObject*>(h));
    }
    if (b->vk_buf.buffer == VK_NULL_HANDLE) return;
    {
        // The range stays registered until the memory goes (reap_released_resources), but its pointer to this object's
        // VkAllocatedBuffer dies with the object now: a DEVICE_LOST report (describe_index_range) would map through it.
        // Under the range lock, and before the copy below, so a lazy mapping made up to here is carried into d.buf.
        std::lock_guard rlock(g_buf_range_mtx);
        if (g_buf_cover.remove(b->vk_buf.device_address, b)) g_buf_cover_gen.fetch_add(1, std::memory_order_acq_rel);
        auto it = g_buf_ranges.find(b->vk_buf.device_address);
        if (it != g_buf_ranges.end() && it->second.vkb == &b->vk_buf) {
            it->second.vkb = nullptr;
        }
    }
    DeferredRelease d;
    d.mirror = mirrors::detach(b->vk_buf);
    d.ticket = make_retire_ticket();
    d.buf = b->vk_buf;
    const uint32_t rv = b->rview.load(std::memory_order_acquire);
    if (rv != 0 && rv != kRbufNone) d.rbuf_slot = rv;  // the view goes before its buffer
    std::lock_guard lock(g_release_mtx);
    g_releases.push_back(std::move(d));
}

void mtl_texture_dtor(objc::ObjcObject* obj) {
    auto* t = static_cast<MlrMTLTexture*>(obj);
    if (t->listed_heap) heapmem::listed_texture_gone(t);
    heap_use::gone(t);
    stage0::resource_gone(t);
    if (t->storage) frame_probe::watch_remove(t);
    tex_drop_heap(t);
    if ((t->own_mask & kTexOwnTbufBacking) && t->tbuf_backing) {
        // A texture buffer's reference on its backing MTLBuffer. Released before g_release_mtx is taken below: the
        // buffer's own dtor (mtl_buffer_dtor) takes it, and it defers the memory behind a RetireTicket of its own, so
        // GPU work still reading this texture keeps valid memory.
        MlrMTLBuffer* b = t->tbuf_backing;
        t->tbuf_backing = nullptr;
        objc::release_object(b);
    }
    if (t->cpu_shadow) {  // CPU copy of a Shared texture (getBytes:): its buffer defers its memory like any MTLBuffer
        MlrMTLBuffer* b = t->cpu_shadow;
        t->cpu_shadow = nullptr;
        objc::release_object(b);
    }
    if (t->parent) {  // likewise before g_release_mtx: this may be the parent's last reference
        MlrMTLTexture* p = t->parent;
        t->parent = nullptr;
        objc::release_object(p);
    }
    if (t->iosurface) objc::release_object(std::exchange(t->iosurface, nullptr));  // likewise: it holds a texture itself
    if (t->own_mask == 0) return;
    DeferredRelease d;
    d.ticket = make_retire_ticket();
    if ((t->own_mask & kTexOwnSlot) && t->gpu_id > kTexIdBase && t->gpu_id != g_tbuf_ids.base) {  // the bases: no slot
        d.slot = static_cast<uint32_t>(t->gpu_id - kTexIdBase);  // with kTexBufHandleBit for a texture buffer
        std::lock_guard dlock(g_bindless_mtx);
        if (SlotDiag* sd = slot_diag_locked(t->gpu_id)) {
            sd->state = 2;
            sd->obj = nullptr;
            sd->released_frame = g_present_count.load(std::memory_order_relaxed);
        }
    }
    std::lock_guard lock(g_release_mtx);
    if (t->own_mask & kTexOwnImageRef) {
        auto it = g_image_owners.find(t->vk_img.image);
        if (it != g_image_owners.end() && --it->second.refs == 0) {
            d.image = it->first;
            d.owner = std::move(it->second);
            g_image_owners.erase(it);
        }
    }
    if (d.slot != UINT32_MAX || d.image != VK_NULL_HANDLE) g_releases.push_back(std::move(d));
}

// A released texture buffer's slot: the fallback view and an empty table entry again, its own view goes (the GPU is done
// with the slot: retire ticket).
void reset_texbuf_slot(uint32_t slot) {
    if (slot >= g_tbuf_slots) return;
    std::lock_guard lock(g_bindless_mtx);
    if (slot < g_tbuf_views.size() && g_tbuf_views[slot] != VK_NULL_HANDLE) {
        if (g_tbuf_fallback_view != VK_NULL_HANDLE) {
            VkWriteDescriptorSet w[2]{{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
            w[0].dstSet = g_bindless_set;
            w[0].dstBinding = kTexelBufferBinding;
            w[0].dstArrayElement = slot;
            w[0].descriptorCount = 1;
            w[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
            w[0].pTexelBufferView = &g_tbuf_fallback_view;
            w[1] = w[0];
            w[1].dstBinding = kStorageTexelBufferBinding;
            w[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
            vkUpdateDescriptorSets(g_vk->device(), g_texel_writes_on ? 2 : 1, w, 0, nullptr);
        }
        vkDestroyBufferView(g_vk->device(), g_tbuf_views[slot], nullptr);
        g_tbuf_views[slot] = VK_NULL_HANDLE;
    }
    if (g_tbuf_table.mapped) {
        std::memset(static_cast<uint8_t*>(g_tbuf_table.mapped) + sizeof(TexBufEntry) * slot, 0, sizeof(TexBufEntry));
    }
}

// Points every binding of `slot` back at the fallback descriptors (before its views are destroyed). With
// kTexBufHandleBit: a texture buffer's.
void reset_bindless_slot(uint32_t slot) {
    if (!g_bindless_ready.load(std::memory_order_acquire)) return;
    if (slot & kTexBufHandleBit) {
        reset_texbuf_slot(slot & (kTexBufHandleBit - 1));
        return;
    }
    struct Spec {
        uint32_t binding;
        VkDescriptorType type;
        uint32_t count;
        VkImageView view;
    };
    const Spec specs[] = {
        {0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, kMaxBindlessTextures, g_fallback_view},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, g_max_bindless_storage, g_fallback_view},
        {3, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, g_max_bindless_extra, g_fallback_view3d},
        {4, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, g_max_bindless_extra, g_fallback_view_cube},
        {5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, std::min(g_max_bindless_storage, g_max_bindless_extra), g_fallback_view3d},
        {6, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, g_max_bindless_depth, g_fallback_view_depth},
        {kR64Binding, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, g_r64_on ? kMaxBindlessTextures : 0u, g_fallback_view_r64},
    };
    VkDescriptorImageInfo infos[7]{};
    VkWriteDescriptorSet w[7]{};
    uint32_t n = 0;
    for (const Spec& s : specs) {
        if (slot >= s.count || s.view == VK_NULL_HANDLE) continue;
        infos[n].imageView = s.view;
        infos[n].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        w[n].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[n].dstSet = g_bindless_set;
        w[n].dstBinding = s.binding;
        w[n].dstArrayElement = slot;
        w[n].descriptorCount = 1;
        w[n].descriptorType = s.type;
        w[n].pImageInfo = &infos[n];
        ++n;
    }
    std::lock_guard lock(g_bindless_mtx);
    if (n) vkUpdateDescriptorSets(g_vk->device(), n, w, 0, nullptr);
    if (SlotDiag* d = slot_diag_locked(0x10000001ULL + slot)) {
        d->state = 3;
        d->obj = nullptr;
        d->depth_view = 0;
    }
}

// Render pass / framebuffer caches for non-swapchain render targets (guarded by g_rp_fb_mtx, taken inside
// g_vk_cmd_mtx in either mode: render pass begin holds it shared since 2026-11-28). Each
// Metal render pass used to create and later destroy its own VkRenderPass + VkFramebuffer. Render
// passes depend only on attachment formats, load/store ops and layouts and live for the whole run;
// framebuffers are dropped when one of their views' images is released (reap_released_resources).
// Keys: render pass = color slot map + per-attachment {format, load/store ops, layouts}; framebuffer =
// {render pass, width, height, view...}.
struct VecKeyHash {
    template <typename T>
    size_t operator()(const std::vector<T>& v) const noexcept {
        uint64_t h = 0xcbf29ce484222325ULL ^ v.size();
        for (T x : v) h = (h ^ static_cast<uint64_t>(x)) * 0x100000001b3ULL;
        return static_cast<size_t>(h ^ (h >> 29));
    }
};
// Hashed (one lookup per Metal render pass, ~100 per frame; the ordered maps compared whole vectors log n times).
std::unordered_map<std::vector<uint32_t>, VkRenderPass, VecKeyHash> g_rp_cache;
std::unordered_map<std::vector<uint64_t>, VkFramebuffer, VecKeyHash> g_fb_cache;
std::mutex g_rp_fb_mtx;
constexpr size_t kFbKeyFirstView = 3;

// Destroys cached framebuffers that reference any of `views` (sorted). Released images (reap_released_resources) need
// no recording lock since 2026-11-30: a pass being begun right now names only live textures, whose images are not
// released, and the views are destroyed only after this purge, so no new entry can reuse their handles meanwhile.
// Swapchain views (purge_swapchain_fb_cache_locked) are still purged with g_vk_cmd_mtx held exclusively: render passes
// into the old swapchain images are recorded under it.
void purge_fb_cache_views(const std::vector<VkImageView>& views) {
    if (views.empty()) return;
    std::lock_guard fb_lock(g_rp_fb_mtx);
    if (g_fb_cache.empty()) return;
    auto uses_view = [&](const std::vector<uint64_t>& key) {
        for (size_t i = kFbKeyFirstView; i < key.size(); ++i) {
            if (std::binary_search(views.begin(), views.end(), reinterpret_cast<VkImageView>(key[i]))) return true;
        }
        return false;
    };
    for (auto it = g_fb_cache.begin(); it != g_fb_cache.end();) {
        if (uses_view(it->first)) {
            release_fetch_set(it->second);  // framebuffer fetch: its input attachment set (if it had one)
            vkDestroyFramebuffer(g_vk->device(), it->second, nullptr);
            it = g_fb_cache.erase(it);
        } else {
            ++it;
        }
    }
}

void retire_swapchain_wrappers_locked();  // metal_runtime_present_drawable.inl

// In front of every swapchain change (the swapchain is destroyed, replaced or made anew), with g_vk_cmd_mtx held
// exclusively and the GPU idle: nothing made of the outgoing swapchain's images stays usable.
void purge_swapchain_fb_cache_locked() MLR_REQUIRES(g_vk_cmd_mtx) {
    retire_swapchain_wrappers_locked();
    if (!g_vk) return;
    std::vector<VkImageView> views = g_vk->swapchain_views();
    if (views.empty()) return;
    std::sort(views.begin(), views.end());
    purge_fb_cache_views(views);
}

void unregister_buffer_range(uint64_t base, uint64_t released_frame, uint64_t size) {
    std::lock_guard lock(g_buf_range_mtx);
    auto it = g_buf_ranges.find(base);
    if (it == g_buf_ranges.end()) return;
    // A buffer at offset 0 inside a larger one, or over the same memory as one that lives: not its entry.
    if (size != 0 && (it->second.size != size || it->second.vkb)) return;
    FreedRange f{base, it->second.size, std::move(it->second.label), released_frame,
                 g_present_count.load(std::memory_order_relaxed)};
    g_buf_ranges.erase(it);
    if (g_freed_ranges.size() < kFreedRangeHistory) {
        g_freed_ranges.push_back(std::move(f));
    } else {
        g_freed_ranges[g_freed_ranges_next] = std::move(f);
        g_freed_ranges_next = (g_freed_ranges_next + 1) % kFreedRangeHistory;
    }
}

// metal_runtime_rec_render_encoder.inl: the 2D-array shadow image of a 3D render target, taken out of its maps.
namespace shadow3d {
bool take(VkImage image3d, vk::VkAllocatedImage& shadow, std::vector<VkImageView>& views);
}
namespace staging_check {
void forget(VkImage img);
}

// Destroys released resources whose GPU work has completed. Called by cb_commit after its locks are dropped (M4,
// since 2026-11-30; inside the exclusive commit in legacy lock mode, as up to then). It needs no recording lock: each
// ready entry is taken out under g_release_mtx by exactly one thread, the bindless slot reset has g_bindless_mtx, the
// render-target view cache g_rt_view_mtx, the framebuffer cache g_rp_fb_mtx (purge_fb_cache_views says why that is
// enough), heap and pool memory their own locks, and the zeroing of a texture-pool range goes through the init batch
// (g_init_mtx). Several threads may run it at once.
void reap_released_resources() MLR_EXCLUDES(g_init_mtx, g_submit_mtx) {
    if (!g_vk || g_vk->device() == VK_NULL_HANDLE) return;
    heapmem::give_back_pieces(false);
    {
        // Sparse heaps: memory whose textures are gone, unbound now, freed once the GPU is past that.
        DeferredRelease d;
        heapmem::give_back_chunks(d.chunks);
        if (!d.chunks.empty()) {
            d.ticket = make_retire_ticket();
            std::lock_guard lock(g_release_mtx);
            g_releases.push_back(std::move(d));
        }
    }
    std::vector<DeferredRelease> ready;
    {
        // The list is in ticket order (entries are appended as resources are released, and a ticket's present /
        // submission numbers only grow), so both steps of a ticket walk a prefix. Until 2026-12-08 every call (one per
        // commit, ~48 a frame) checked the whole list under the lock. Two threads may append slightly out of order; such
        // an entry is then freed one call later, never earlier.
        //   1. Arming (retire_ticket_arm): every entry that is old enough takes the last submitted number NOW, from
        //      g_release_armed on to the first one that is not old enough.
        //   2. Freeing: the head entries whose number has completed.
        // 0.2.32-0.2.33 did both in one walk that stopped at the first entry not ready: an entry was armed only when it
        // reached the head, with the number of a command buffer submitted a moment ago, so it could not be ready in
        // that call - one entry was freed per call while the GPU had work. In a level load of Lies of P the game
        // released ~450 buffers a second and ~30 were freed (logs of 2026-12-08, 22:54 / 22:58: "releases pending"
        // 23347 and 34430, live MTLBuffers 1.7-2.0 GiB, the process killed by the low memory killer both times).
        std::lock_guard lock(g_release_mtx);
        g_release_armed = std::min(g_release_armed, g_releases.size());
        while (g_release_armed < g_releases.size() && retire_ticket_arm(g_releases[g_release_armed].ticket)) {
            ++g_release_armed;
        }
        const uint64_t done = g_completed_seq.load(std::memory_order_acquire);
        size_t n = 0;
        while (n < g_release_armed && done >= g_releases[n].ticket.seq_target) ++n;
        if (n != 0) {
            ready.reserve(n);
            for (size_t i = 0; i < n; ++i) ready.push_back(std::move(g_releases[i]));
            g_releases.erase(g_releases.begin(), g_releases.begin() + static_cast<std::ptrdiff_t>(n));
            g_release_armed -= n;
        }
    }
    if (ready.empty()) return;
    VkDevice dev = g_vk->device();
    std::vector<uint64_t> freed_ids;
    bool images = false;
    for (DeferredRelease& d : ready) {
        for (VkPipeline p : d.pipelines) vkDestroyPipeline(dev, p, nullptr);
        for (const auto& c : d.chunks) g_vk->free_piece(c);
        if (!d.pipelines.empty()) g_stat_pipelines_retired.fetch_add(d.pipelines.size(), std::memory_order_relaxed);
        if (d.slot != UINT32_MAX) {
            reset_bindless_slot(d.slot);
            freed_ids.push_back(kTexIdBase + d.slot);
        }
        images = images || d.image != VK_NULL_HANDLE;
    }
    // The views of all released images go together: the framebuffer cache is searched once a call, not once an image.
    std::vector<vk::VkAllocatedImage> shadows;
    if (images) {
        std::vector<VkImageView> views;
        {
            // Render-target views are cached per VkImage; the handle value may be reused.
            std::lock_guard lock(g_rt_view_mtx);
            for (const DeferredRelease& d : ready) {
                if (d.image == VK_NULL_HANDLE) continue;
                auto it = g_rt_views.lower_bound(std::make_tuple(d.image, 0u, 0u, static_cast<VkFormat>(0), 0u));
                while (it != g_rt_views.end() && std::get<0>(it->first) == d.image) {
                    views.push_back(it->second);
                    it = g_rt_views.erase(it);
                }
            }
        }
        for (const DeferredRelease& d : ready) {
            if (d.image == VK_NULL_HANDLE) continue;
            views.insert(views.end(), d.owner.views.begin(), d.owner.views.end());
            // A 3D render target's 2D-array shadow image goes with it (shadow3d::take says why).
            vk::VkAllocatedImage shadow{};
            if (shadow3d::take(d.image, shadow, views) && shadow.image != VK_NULL_HANDLE) shadows.push_back(shadow);
        }
        std::sort(views.begin(), views.end());
        views.erase(std::unique(views.begin(), views.end()), views.end());
        purge_fb_cache_views(views);  // framebuffers first: they reference the views
        for (VkImageView v : views) vkDestroyImageView(dev, v, nullptr);
        for (vk::VkAllocatedImage& shadow : shadows) g_vk->destroy_image(shadow);
    }
    for (DeferredRelease& d : ready) {
        if (d.image != VK_NULL_HANDLE) {
            staging_check::forget(d.image);  // the driver may give the next image the same handle
            // Through VkContext, so the bytes leave its memory statistics too. Up to 0.1.130 the image and its
            // memory were freed here directly and "GPU memory: images" (also -[MTLDevice currentAllocatedSize])
            // only ever grew: 7.3 GiB reported with 2.3 GiB really held (log 092729).
            vk::VkAllocatedImage gone{};
            gone.image = d.image;
            gone.memory = d.owner.memory;
            gone.alloc_bytes = d.owner.alloc_bytes;
            gone.suballoc = d.owner.suballoc;
            gone.mem_type = d.owner.mem_type;
            gone.memory_bytes = d.owner.memory_bytes;
            if (d.owner.kind != 0) {
                g_img_bytes_by_kind[d.owner.kind].fetch_sub(d.owner.alloc_bytes, std::memory_order_relaxed);
                g_img_count_by_kind[d.owner.kind].fetch_sub(1, std::memory_order_relaxed);
            }
            heapmem::Placed placed = heapmem::take(heapmem::handle_of(d.image));  // before the handle can be reused
            const texmem::Placed pooled = texmem::take(heapmem::handle_of(d.image));
            g_vk->destroy_image(gone);
            heapmem::give_back(placed);
            texmem::give_back_zeroed(pooled);  // zeroed in the init batch before anything can reuse it
            g_stat_freed_images.fetch_add(1, std::memory_order_relaxed);
        }
        if (d.accel != VK_NULL_HANDLE) vkDestroyAccelerationStructureKHR(dev, d.accel, nullptr);  // before its buffer
        if (d.rbuf_slot != 0) rbuf_release_slot(d.rbuf_slot);  // before its buffer too
        if (d.buf.buffer != VK_NULL_HANDLE) {
            unregister_buffer_range(d.buf.device_address, d.ticket.present, d.buf.size);
            g_stat_freed_buffer_bytes.fetch_add(d.buf.size, std::memory_order_relaxed);
            heapmem::Placed placed = heapmem::take(heapmem::handle_of(d.buf.buffer));
            const sharedmem::Bound shared = sharedmem::take(heapmem::handle_of(d.buf.buffer));
            g_vk->destroy_buffer(d.buf);
            heapmem::give_back(placed);
            sharedmem::give_back(shared);
            g_stat_freed_buffers.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (!freed_ids.empty()) {
        g_stat_recycled_slots.fetch_add(freed_ids.size(), std::memory_order_relaxed);
        std::lock_guard lock(g_release_mtx);
        const bool wait = g_slot_quarantine_frames.load(std::memory_order_relaxed) != 0;
        const uint64_t now = g_present_count.load(std::memory_order_relaxed);
        for (uint64_t id : freed_ids) {
            TextureIds& ids = is_tbuf_id(id) ? g_tbuf_ids : g_image_ids;
            if (wait) {
                ids.quarantined.emplace_back(id, now);
            } else {
                ids.free.push_back(id);
            }
        }
    }
}

// Does the driver keep its framebuffer compression (UBWC on Adreno) on this kind of image? Logged once per pixel format
// and usage class (storage / attachment / sampled only), from VK_EXT_image_compression_control's query. Storage usage
// is the usual reason a driver drops it; an uncompressed render target costs memory bandwidth on every pass.
// The key also holds the image's format list (list_kind: 0 none, 1 sRGB twin, 2 whole size class) and whether it is
// a screen-sized image (>= 1024 x 512): the first image of a format is often a 1x1 stand-in and said nothing about
// the render targets (0.1.56: the G-buffer targets of LoP are compressed; the NONE lines of log 120254 were 1x1s).
void log_image_compression(VkImage img, VkFormat fmt, VkImageUsageFlags usage, VkImageAspectFlags aspect,
                           uint64_t mtl_fmt, uint32_t list_kind, uint32_t w, uint32_t h) {
    const PFN_vkGetImageSubresourceLayout2EXT get = g_vk ? g_vk->get_image_layout2() : nullptr;
    if (!get || img == VK_NULL_HANDLE) return;
    const uint32_t cls = (usage & VK_IMAGE_USAGE_STORAGE_BIT) ? 2u
                         : (usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT))
                             ? 1u : 0u;
    const uint32_t big = (w >= 1024 && h >= 512) ? 1u : 0u;
    static std::mutex s_mtx;
    static std::unordered_set<uint64_t> s_seen;
    {
        std::lock_guard lock(s_mtx);
        if (!s_seen.insert((static_cast<uint64_t>(fmt) << 8) | (cls << 4) | ((list_kind & 3u) << 1) | big).second) {
            return;
        }
    }
    static const char* const kList[] = {"no format list", "sRGB twin list", "size-class list", "?"};
    VkImageCompressionPropertiesEXT cp{VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_PROPERTIES_EXT};
    VkSubresourceLayout2EXT layout{VK_STRUCTURE_TYPE_SUBRESOURCE_LAYOUT_2_EXT};
    layout.pNext = &cp;
    VkImageSubresource2EXT sub{VK_STRUCTURE_TYPE_IMAGE_SUBRESOURCE_2_EXT};
    // Depth / stencil formats: one aspect per query.
    sub.imageSubresource.aspectMask = (aspect & VK_IMAGE_ASPECT_DEPTH_BIT) ? VK_IMAGE_ASPECT_DEPTH_BIT
                                      : (aspect & VK_IMAGE_ASPECT_STENCIL_BIT) ? VK_IMAGE_ASPECT_STENCIL_BIT
                                                                                : VK_IMAGE_ASPECT_COLOR_BIT;
    get(g_vk->device(), img, &sub, &layout);
    const char* what = cp.imageCompressionFlags == VK_IMAGE_COMPRESSION_DISABLED_EXT ? "NONE"
                       : (cp.imageCompressionFlags & VK_IMAGE_COMPRESSION_FIXED_RATE_EXPLICIT_EXT) ? "fixed-rate"
                       : (cp.imageCompressionFlags & VK_IMAGE_COMPRESSION_FIXED_RATE_DEFAULT_EXT) ? "fixed-rate"
                                                                                                    : "default (lossless)";
    static const char* const kCls[] = {"sampled only", "attachment", "storage"};
    if (cp.imageCompressionFlags == VK_IMAGE_COMPRESSION_DISABLED_EXT && cls != 0) {
        MLR_LOGW(kTag, "Image compression: %s (VkFormat %d) %ux%u, %s, usage 0x%x, %s: NONE - the driver keeps it "
                 "uncompressed", mtl_pixel_format_name(mtl_fmt), static_cast<int>(fmt), w, h, kCls[cls],
                 static_cast<unsigned>(usage), kList[list_kind & 3u]);
    } else {
        MLR_LOGI(kTag, "Image compression: %s (VkFormat %d) %ux%u, %s, usage 0x%x, %s: %s (flags 0x%x)",
                 mtl_pixel_format_name(mtl_fmt), static_cast<int>(fmt), w, h, kCls[cls], static_cast<unsigned>(usage),
                 kList[list_kind & 3u], what, static_cast<unsigned>(cp.imageCompressionFlags));
    }
}

// Bytes, width and height of a block (1 x 1 for a format without blocks): vk::format_blocks::shape, and a line in the log
// for a format it does not know, which counts as 4 bytes a texel.
vk::format_blocks::Shape vk_format_block_info(VkFormat fmt) {
    vk::format_blocks::Shape s = vk::format_blocks::shape(fmt);
    if (s.bytes == 0) {
        static std::atomic<uint32_t> s_warn{0};
        if (s_warn.fetch_add(1, std::memory_order_relaxed) < 8) {
            MLR_LOGW(kTag, "vk_format_block_info: VkFormat %d not in the table, assuming 4 bytes/texel", static_cast<int>(fmt));
        }
        s.bytes = 4;
    }
    return s;
}

// --- ObjC Method IMPs ---

void* mtl_create_system_default_device() {
    if (!g_default_device && g_cls_device) {
        g_default_device = static_cast<MlrMTLDevice*>(objc::alloc_object(g_cls_device, sizeof(MlrMTLDevice)));
        if (g_default_device) objc::retain_object(g_default_device);  // keep singleton alive across guest releases
    }
    if (g_default_device) objc::retain_object(g_default_device);  // MTLCreateSystemDefaultDevice returns +1 retained
    return g_default_device;
}

void* dev_new_command_queue(MlrMTLDevice*, objc::SEL) {
    return objc::alloc_object(g_cls_queue, sizeof(MlrMTLCommandQueue));
}

// machlator_rt_family (set_rt_gpu_family): Apple8 / Apple9 are reported only together with ray queries. Control's
// d3d.dylib enables its ray tracing menu items when the device is Apple9 (renderer.dylib AAPLFillPerformancePreferences
// 0x1f4060: "unavailable" = cpu cores < 9 && !Apple9) and then compiles every shader with Apple9 as the minimum GPU
// family of Metal Shader Converter (IRCompilerSetMinimumGPUFamily, d3d.dylib NativeDevice::init 0x2e674).
std::atomic<bool> g_rt_gpu_family{false};
// MACHLATOR_APPLE8=1 (set_apple8_family): Apple8 is reported where the GPU has 64-bit atomics, in buffers and in images: of
// what Metal's feature table adds with that family, the part an engine's own rasteriser in a compute shader is built on.
// Assassin's Creed Shadows asks for it (2026-12-23) and draws its small geometry in two compute passes; that it would take one
// with this answer is a guess, hence the switch.
std::atomic<bool> g_apple8_family{false};
// MTLGPUFamilyMetal4 (5002): only for a program offer_metal4 was called for (metal_runtime_mtl4.inl).
std::atomic<bool> g_metal4_family{false};

bool dev_supports_family(MlrMTLDevice*, objc::SEL, int64_t family) {
    // Support Mac2 (2002), Common1..3 (3001..3003), Apple1..7 (1001..1007); reject Metal3 (5001) / Apple8+
    bool ok = (family >= 1001 && family <= 1007) || (family >= 2001 && family <= 2002) ||
              (family >= 3001 && family <= 3003) || (family == 5002 && g_metal4_family.load(std::memory_order_relaxed));
    bool rt_family = false;
    if (!ok && (family == 1008 || family == 1009) && g_rt_gpu_family.load(std::memory_order_relaxed) && g_vk &&
        g_vk->supports_ray_query()) {
        ok = rt_family = true;
    }
    const bool apple8 = !ok && family == 1008 && g_apple8_family.load(std::memory_order_relaxed);
    if (apple8) ok = g_vk && g_vk->buffer_atomic_int64() && g_vk->image_atomic_int64();
    // The game asks every frame (~45 calls/s): each family is logged once.
    char key[48];
    std::snprintf(key, sizeof(key), "supportsFamily:%lld", static_cast<long long>(family));
    if (log_first_time(key)) {
        MLR_LOGI(kTag, "MTLDevice supportsFamily:%lld -> %d (logged once per family)%s", static_cast<long long>(family),
                 ok ? 1 : 0, rt_family ? " [machlator_rt_family: ray query family]"
                             : !apple8 ? "" : ok ? " [MACHLATOR_APPLE8]"
                             : " [MACHLATOR_APPLE8: this driver lacks 64-bit atomics in buffers or images]");
    }
    return ok;
}

extern "C" uint64_t darwin_reported_memory_override();  // darwin_sysctl_env.cpp: launcher's "memory the game sees"
extern "C" void darwin_large_malloc_stats(uint64_t* count, uint64_t* bytes);  // darwin_crt.cpp: zero-filled mallocs
extern "C" void darwin_freed_memory_stats(uint64_t* mapped_frees, uint64_t* kept, uint64_t* refused);  // freed_memory.cpp
extern "C" void darwin_log_memory_owners();  // darwin_memory.cpp: "Memory by owner" line from /proc/self/smaps

uint64_t dev_max_working_set(MlrMTLDevice*, objc::SEL) {
    g_stat_q_working_set.fetch_add(1, std::memory_order_relaxed);  // "Memory queries" line (M5)
    if (const uint64_t told = g_working_set_answer.load(std::memory_order_relaxed)) return told;  // the game's profile
    // 3 GiB cap so heaps stay <= 850 MiB (< Adreno 1 GiB maxAlloc). A program whose own memory is GPU memory counts that
    // memory in: a console game's 2.5 GB pools left Elden Ring's host "critically" short from its first scene on, and it
    // freed textures and 128 MB of buffers every ten seconds, to make them again a frame later (28 - 42 ms each). Below
    // 6 GiB, from which such a host keeps far more.
    const uint64_t kCap = (sharedmem::g_on.load(std::memory_order_acquire) ? 5632ULL : 3072ULL) << 20;
    // With a reduced machine size the GPU share shrinks with it (3/8 of it, as 3 GiB is of an 8 GiB machine); the same
    // rule for a phone with less RAM than that (a 6 GB phone gets ~2.1 GiB; 12 GB phones keep the 3 GiB cap).
    if (const uint64_t forced = darwin_reported_memory_override()) return std::min(kCap, forced / 8 * 3);
    if (const uint64_t ram = device::info().ram_bytes) return std::min(kCap, ram / 8 * 3);
    return kCap;
}

bool dev_has_unified_memory(MlrMTLDevice*, objc::SEL) {
    return true;
}

// -[MTLDevice supportsRaytracing]: only on a Vulkan device created with ray queries (docs/raytracing.md).
bool dev_supports_raytracing(MlrMTLDevice*, objc::SEL) {
    return g_vk && g_vk->supports_ray_query();
}

// "Apple M2 (Machlator <GPU>)": an Apple chip name the game knows, with the phone's GPU from the Vulkan device
// (device_info.cpp: "Adreno 825" for "Adreno (TM) 825"). The game allows ray tracing only when the device name has
// neither "M1" nor "M2" in it (the chips without ray tracing hardware; disassembly in docs/raytracing.md, section 3):
// with ray queries on the name says M3, and an "M1" / "M2" inside the GPU name is split so it cannot match.
std::string device_name_text(bool rt) {
    std::string gpu = device::gpu_label();
    if (gpu.empty()) gpu = "GPU";
    for (const char* bad : {"M1", "M2"}) {
        for (size_t p = gpu.find(bad); p != std::string::npos; p = gpu.find(bad, p + 2)) gpu.insert(p + 1, "-");
    }
    return std::string(rt ? "Apple M3" : "Apple M2") + " (Machlator " + gpu + ")";
}

void* dev_name(MlrMTLDevice*, objc::SEL) {
    // One object per answer for the whole run, as the property of a real device. Until 0.3.64 every call made a new
    // string, and nothing releases what a getter returns.
    const bool rt = dev_supports_raytracing(nullptr, nullptr);
    static void* const s_plain = frameworks::cf_make_string(device_name_text(false));
    static void* const s_rt = frameworks::cf_make_string(device_name_text(true));
    return rt ? s_rt : s_plain;
}
// A stable id from the GPU model (0x1000825 for the Adreno 825, as before).
uint64_t dev_registry_id(MlrMTLDevice*, objc::SEL) { return 0x1000000ULL | device::gpu_model_code(); }
// -[MTLDevice currentAllocatedSize]: what the device holds for this process. Until 0.1.104 this said 0, so an engine
// that compares it with recommendedMaxWorkingSetSize always saw an empty GPU and had no reason to trim.
// Textures of placement heaps (heap_use::g_outside) are counted with their heap, as on a Mac, not a second time.
std::atomic<uint64_t> g_last_cur_alloc{0};  // the last answer, for the "Memory queries" line
uint64_t dev_cur_alloc(MlrMTLDevice*, objc::SEL) {
    g_stat_q_cur_alloc.fetch_add(1, std::memory_order_relaxed);  // "Memory queries" line (M5)
    if (!g_vk) return 0;
    const uint64_t total = g_vk->memory_stats().device_total();  // resources + the GPU allocator's free block space (M1)
    const uint64_t twice = heap_use::g_outside.load(std::memory_order_relaxed);
    const uint64_t v = total > twice ? total - twice : 0;
    g_last_cur_alloc.store(v, std::memory_order_relaxed);
    return v;
}
// MTLDevice limits from the Vulkan device instead of the Adreno 825's values: never above what Apple GPUs report
// (the game is tuned for those: 1 GiB buffers here, 32 KiB threadgroup memory, 1024 threads), lower where the GPU
// is smaller (Adreno 6xx low tier: 16 KiB shared memory; maxComputeWorkgroupSubgroups * 64 with the wave pinned).
struct MtlDeviceLimits {
    uint64_t max_buffer = 1024ULL * 1024 * 1024;
    uint64_t tg_mem = 32768;
    MTLSize threads_tg{1024, 1024, 64};
    // Textures: a Mac's limits, or this GPU's where they are higher. Only what is above both is refused (new_texture_plain).
    uint64_t tex_side = 16384, tex_side_3d = 2048, tex_layers = 2048;
};
const MtlDeviceLimits& mtl_device_limits() {
    static const MtlDeviceLimits lim = [] {
        MtlDeviceLimits l;
        if (!g_vk || g_vk->physical_device() == VK_NULL_HANDLE) return l;
        VkPhysicalDeviceMaintenance3Properties m3{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_3_PROPERTIES};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        p2.pNext = &m3;
        vkGetPhysicalDeviceProperties2(g_vk->physical_device(), &p2);
        const VkPhysicalDeviceLimits& vl = p2.properties.limits;
        if (m3.maxMemoryAllocationSize) l.max_buffer = std::min<uint64_t>(l.max_buffer, m3.maxMemoryAllocationSize);
        if (vl.maxComputeSharedMemorySize) l.tg_mem = std::min<uint64_t>(l.tg_mem, vl.maxComputeSharedMemorySize);
        uint64_t inv = std::min<uint64_t>(1024, vl.maxComputeWorkGroupInvocations ? vl.maxComputeWorkGroupInvocations
                                                                                  : 1024);
        if (const uint32_t w64 = g_vk->wave64_max_invocations()) inv = std::min<uint64_t>(inv, w64);
        l.threads_tg.width = std::min<uint64_t>(inv, vl.maxComputeWorkGroupSize[0]);
        l.threads_tg.height = std::min<uint64_t>(inv, vl.maxComputeWorkGroupSize[1]);
        l.threads_tg.depth = std::min<uint64_t>(std::min<uint64_t>(64, inv), vl.maxComputeWorkGroupSize[2]);
        l.tex_side = std::max<uint64_t>(l.tex_side, vl.maxImageDimension2D);
        l.tex_side_3d = std::max<uint64_t>(l.tex_side_3d, vl.maxImageDimension3D);
        l.tex_layers = std::max<uint64_t>(l.tex_layers, vl.maxImageArrayLayers);
        MLR_LOGI(kTag, "MTLDevice limits from the GPU: maxBufferLength %llu MiB, maxThreadgroupMemoryLength %llu, "
                 "maxThreadsPerThreadgroup %llux%llux%llu (maxMemoryAllocationSize %llu MiB, shared memory %u, "
                 "invocations %u)", static_cast<unsigned long long>(l.max_buffer >> 20),
                 static_cast<unsigned long long>(l.tg_mem), static_cast<unsigned long long>(l.threads_tg.width),
                 static_cast<unsigned long long>(l.threads_tg.height),
                 static_cast<unsigned long long>(l.threads_tg.depth),
                 static_cast<unsigned long long>(m3.maxMemoryAllocationSize >> 20), vl.maxComputeSharedMemorySize,
                 vl.maxComputeWorkGroupInvocations);
        return l;
    }();
    return lim;
}
uint64_t dev_max_buf_len(MlrMTLDevice*, objc::SEL) { return mtl_device_limits().max_buffer; }
uint64_t dev_max_tg_mem(MlrMTLDevice*, objc::SEL) { return mtl_device_limits().tg_mem; }
MTLSize dev_max_threads_tg(MlrMTLDevice*, objc::SEL) { return mtl_device_limits().threads_tg; }
bool dev_ret_false(MlrMTLDevice*, objc::SEL) { return false; }
bool dev_ret_true(MlrMTLDevice*, objc::SEL) { return true; }
uint64_t dev_arg_buf_tier(MlrMTLDevice*, objc::SEL) { return 1; }  // Tier 2 = 1
uint64_t dev_max_arg_samplers(MlrMTLDevice*, objc::SEL) { return 64; }
uint64_t dev_rw_tex_tier(MlrMTLDevice*, objc::SEL) { return 1; }
bool dev_supports_sample_count(MlrMTLDevice*, objc::SEL, uint64_t sc) {
    return sc == 1 || ((sc == 2 || sc == 4) && (!msaa_on() || (ms_counts() & sc)));
}
// MTLFeatureSet answers like a Mac's own device: every set up to the highest one that exists - macOS GPU family 2,
// version 1 (10005). MTLDevice.h numbers the macOS sets macOS_GPUFamily1_v1..v4 = 10000, 10001, 10003, 10004 with
// macOS_ReadWriteTextureTier2 = 10002 between v2 and v3; macOS_GPUFamily2_v1 = 10005 is the highest - there is no
// GPUFamily2_v2..v4. Everything above 10005 answers NO, as Apple's -supportsFeatureSet: does (it compares against
// the highest set the device supports, it is not a lookup) - and a game may walk upwards until the answer turns NO:
// The Forge's mtl_initRenderer does exactly that ("while ([device supportsFeatureSet:++i]) ;", No Man's Sky 4.70),
// and with a YES for every id that walk never ends - one core at 100% for ever and no first frame
// (mac-experiment/recon/03-boot-log.md).
constexpr uint64_t kMtLMaxFeatureSet = 10005;  // MTLFeatureSet_macOS_GPUFamily2_v1: the highest macOS set that exists
bool dev_supports_feature_set(MlrMTLDevice*, objc::SEL, uint64_t set) { return set <= kMtLMaxFeatureSet; }
// macOS 13 shader-compilation hint (Lies of P sets it right after MTLCreateSystemDefaultDevice). Pipelines are
// compiled by the Vulkan driver here, so the hint only changes what the getter reports.
std::atomic<bool> g_dev_max_concurrent_compile{false};
void dev_set_should_max_concurrent_compile(MlrMTLDevice*, objc::SEL, bool on) {
    g_dev_max_concurrent_compile.store(on, std::memory_order_relaxed);
}
bool dev_should_max_concurrent_compile(MlrMTLDevice*, objc::SEL) {
    return g_dev_max_concurrent_compile.load(std::memory_order_relaxed);
}
uint64_t dev_max_concurrent_compile_tasks(MlrMTLDevice*, objc::SEL) { return 2; }
uint64_t dev_min_align(MlrMTLDevice*, objc::SEL, uint64_t) { return 256; }
void* dev_new_command_queue_max(MlrMTLDevice* self, objc::SEL sel, uint64_t) {
    return dev_new_command_queue(self, sel);
}

void* mtl_copy_all_devices() {
    MLR_LOGI(kTag, "MTLCopyAllDevices() called");
    void* dev = mtl_create_system_default_device();
    auto* arr_cls = objc::lookup_class("NSMutableArray");
    void* arr = objc::mlr_objc_msgSend(arr_cls, objc::register_selector("array"));
    if (arr && dev) {
        objc::mlr_objc_msgSend(arr, objc::register_selector("addObject:"), dev);
        objc::release_object(static_cast<objc::ObjcObject*>(dev));
    }
    return arr;
}

void* mtl_copy_all_devices_obs(void** observer, void*) {
    if (observer) *observer = reinterpret_cast<void*>(1);
    return mtl_copy_all_devices();
}

// Private buffers at least this large are zeroed by the GPU (init batch) instead of a CPU memset through the
// uncached mapping: the game never touches Private contents from the CPU, and the creating thread (often a
// streaming thread) no longer writes megabytes of zeros.
constexpr uint64_t kGpuZeroMinBytes = 1ULL << 20;

// Buffers at least this large name their callers in the game (label + a "Large buffer" log line).
constexpr uint64_t kBigBufferCallerBytes = 8ULL << 20;
// The game's own calls on the current stack, innermost first (up to `most`), found by walking the frame-pointer
// chain (the Apple arm64 ABI keeps frame records; so does the NDK's arm64 code). The game is mapped at its link
// address (slide 0), so the numbers match the binary and work/cp2077_export_labels.tsv.
int game_addresses(uintptr_t* out, int most) {
    constexpr uintptr_t kGameLo = 0x100000000ULL, kGameHi = 0x100000000ULL + (256ULL << 20);
    auto fp = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
    int found = 0;
    for (int depth = 0; depth < 40 && fp != 0 && found < most; ++depth) {
        if (fp & 0xF) break;
        const auto* rec = reinterpret_cast<const uintptr_t*>(fp);
        const uintptr_t next = rec[0];
        const uintptr_t lr = rec[1] & 0x0000FFFFFFFFFFFFULL;  // no pointer authentication in this build, mask anyway
        if (lr >= kGameLo && lr < kGameHi) out[found++] = lr - 4;
        if (next <= fp || next - fp > (4ULL << 20)) break;  // frames go up the stack, a few MiB at most
        fp = next;
    }
    return found;
}
std::string address_chain(const uintptr_t* a, int n) {
    std::string out;
    for (int i = 0; i < n && a[i] != 0; ++i) {
        char one[24];
        std::snprintf(one, sizeof(one), "%s0x%llx", i ? "<" : "", static_cast<unsigned long long>(a[i]));
        out += one;
    }
    return out.empty() ? "?" : out;
}
std::string game_callers() {
    uintptr_t a[6] = {};
    return address_chain(a, game_addresses(a, 6));
}

// An allocation that failed is tried again once memory the runtime still holds had a chance to come back (released
// resources whose command buffers are done, empty allocator blocks). False: give up, the game gets nil.
bool retry_after_freeing(const char* what, uint64_t bytes, const std::function<bool()>& again) {
    for (int i = 0; i < 4; ++i) {
        reap_released_resources();
        heapmem::give_back_pieces(true);
        g_vk->trim_memory();  // done by the allocator's thread
        std::this_thread::sleep_for(std::chrono::milliseconds(i == 0 ? 5 : 30));
        if (again()) {
            MLR_LOGW(kTag, "Out of GPU memory for a %s of %.1f MiB; it fitted after freeing unused memory", what,
                     static_cast<double>(bytes) / (1 << 20));
            return true;
        }
    }
    static std::atomic<uint32_t> s_log{0};
    if (s_log.fetch_add(1, std::memory_order_relaxed) < 20) {
        MLR_LOGE(kTag, "Out of GPU memory: no %s of %.1f MiB; the game gets nil", what, static_cast<double>(bytes) / (1 << 20));
    }
    return false;
}

// The memory of `b` is all zero already (VkAllocatedBuffer::zeroed). Clearing it once more took 4-5 ms for the 16 MiB staging
// buffers of Path of Exile 2, 600 MiB of them while it loads, made by a thread that holds a lock its other loading threads
// wait for (log 205523). A few words are read all the same: one that is not zero ends this for the rest of the run.
bool came_zeroed(const vk::VkAllocatedBuffer& b, uint64_t len) {
    constexpr uint64_t kProbes = 64;
    static std::atomic<bool> s_trusted{true};
    if (!b.zeroed || len < kProbes * 4096 || !s_trusted.load(std::memory_order_relaxed)) return false;
    for (uint64_t i = 0; i < kProbes; ++i) {
        // Another place in every page looked at, the last word of the buffer among them.
        const uint64_t at = i + 1 == kProbes ? len - 8 : len / kProbes * i + i * 56;
        uint64_t word = 0;
        std::memcpy(&word, static_cast<const uint8_t*>(b.mapped) + (at & ~uint64_t{7}), sizeof(word));
        if (word == 0) continue;
        s_trusted.store(false, std::memory_order_relaxed);
        MLR_LOGW(kTag, "New GPU memory is not zero (%llu bytes, at %llu): every buffer is cleared from now on",
                 static_cast<unsigned long long>(len), static_cast<unsigned long long>(at));
        return false;
    }
    g_stat_buf_came_zeroed.fetch_add(1, std::memory_order_relaxed);
    g_stat_buf_came_zeroed_bytes.fetch_add(len, std::memory_order_relaxed);
    return true;
}

// `zero_from`: bytes below it are written by the caller right after creation (newBufferWithBytes:), so only the
// rest needs zeroing.
// `for_game` false: the runtime's own (a texture's CPU copy, a texture's backing), whose GPU writes it follows itself: its CPU
// address stays the memory the GPU writes to.
MlrMTLBuffer* new_mtl_buffer(MlrMTLDevice* dev, uint64_t len, uint64_t opts, uint64_t zero_from, bool for_game = true) {
    auto* buf = static_cast<MlrMTLBuffer*>(objc::alloc_object(g_cls_buffer, sizeof(MlrMTLBuffer)));
    buf->device = dev;
    buf->options = opts;
    const uint32_t storage = static_cast<uint32_t>((opts >> 4) & 0xF);  // MTLResourceStorageModeShift = 4
    const uint32_t wc = (opts & 0xF) == 1 ? 1u : 0u;                     // MTLResourceCPUCacheModeWriteCombined
    if (storage < 4) {
        g_stat_buf_opt_n[storage][wc].fetch_add(1, std::memory_order_relaxed);
        g_stat_buf_opt_bytes[storage][wc].fetch_add(len, std::memory_order_relaxed);
    }
    if (g_vk && g_vk->device() != VK_NULL_HANDLE) {
        // Shared / Managed with the default cache mode is the game's request for memory its CPU code reads at full
        // speed (ordinary cached memory on a Mac); where it only writes it asks for WriteCombined itself (5 buffers
        // against 431 default ones in log 225127). Up to 0.1.127 every buffer took the first host-visible type,
        // which on Turnip is write-combined, so each CPU read of such a buffer went to RAM past the caches. The
        // cached type asked for here is also coherent (no flush / invalidate calls); a driver without one gets the
        // old type back (create_buffer's fallback). "Memory types" in the log says which types exist. An A/B run of
        // 0.1.128 showed no measurable difference in frame time either way (docs/optimization-audit-3.md); the cached
        // type stays because it is what the game asked for. That game draws from Private buffers; Unity draws all its
        // meshes from these, and the question is open again for it (uncached_buffers, launcher Debug).
        //
        // Private (phase 3 M2): device-local memory without a host mapping. The game never reads or writes Private
        // contents from the CPU (-contents of a Private buffer: 0 calls in log 010740), Metal returns nil for it, and
        // the mapping cost a vkMapMemory per buffer plus address space. newBufferWithBytes: (zero_from != 0) keeps a
        // mapping for its copy. The memory type is usually the same one (Turnip has no device-local-only type), so
        // the rare CPU reader in the runtime maps it on demand (VkContext::map_lazily).
        const bool host_access = storage != 2 || zero_from != 0 || g_legacy_private_mapped.load(std::memory_order_relaxed);
        VkMemoryPropertyFlags mem = host_access
                                        ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
                                        : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        if (storage <= 1 && wc == 0 && !g_uncached_buffers.load(std::memory_order_relaxed)) mem |= VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
        // From -newBufferWithBytesNoCopy: for a program that shares its own memory (sharedmem): ordinary memory to its CPU.
        sharedmem::Want* const share = sharedmem::t_want;
        const vk::MemoryPlacer share_placer{&sharedmem::place, &sharedmem::cancel, share, &sharedmem::wants_pieces};
        if (share) mem |= VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
        // From -[MTLHeap newBuffer...]: placed in the heap's memory (heapmem).
        const vk::MemoryPlacer placer{&heapmem::place, &heapmem::cancel, const_cast<void*>(heapmem::t_heap),
                                      &heapmem::wants_sparse};
        heapmem::t_over_alias = false;
        const auto create = [&] {
            return g_vk->create_buffer(
            len,
            VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                // Any buffer may back a texture buffer (newTextureWithDescriptor:offset:bytesPerRow:), read through a
                // native texel-buffer view (register_texture_buffer).
                VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT,
            mem,
            buf->vk_buf,
            share ? &share_placer : heapmem::t_heap ? &placer : nullptr,
            // Zeroed below whatever it held, or an MTLHeap's working memory.
            heapmem::t_heap ? vk::VkContext::kReuseShortLived : vk::VkContext::kReuse);
        };
        if (!create()) {
            // A buffer longer than the maxBufferLength told above is tried all the same: a Mac's own limit is far higher, and
            // games do not ask. Only a size that cannot be had is not waited for.
            const bool hopeless = g_vk->never_fits(len);
            static std::atomic<uint32_t> s_log{0};
            if (hopeless && s_log.fetch_add(1, std::memory_order_relaxed) < 16) {
                MLR_LOGE(kTag, "No MTLBuffer of %llu bytes, asked for from %s; the game gets nil",
                         static_cast<unsigned long long>(len), game_callers().c_str());
            }
            if (hopeless || !retry_after_freeing("buffer", len, create)) {
                objc::release_object(buf);
                return nullptr;
            }
        }
        // Metal: "newBufferWithLength:options: ... contents initialized to zero". Games rely on it for
        // counters / light lists; a reused Vulkan allocation may hold stale data. Not over a heap resource made
        // aliasable but still alive: the clear would land before GPU work that still uses it (heapmem). And not for a
        // heap's buffer once the heap has given out all its memory before: Metal hands such memory over as it is. Unity
        // makes its tessellation buffers from heaps every frame, and zeroing them was 60 MiB of GPU writes a frame.
        // An unmapped (Private, M2) buffer is zeroed on the GPU whatever its size.
        const bool gpu_zero = zero_from == 0 && buf->vk_buf.buffer != VK_NULL_HANDLE &&
                              (!buf->vk_buf.mapped || (storage == 2 && len >= kGpuZeroMinBytes));
        const bool heap_stale = gpu_zero && heapmem::t_heap != nullptr && heapmem::t_stale_ok;
        if (heap_stale) g_stat_buf_heap_stale.fetch_add(1, std::memory_order_relaxed);
        if ((buf->vk_buf.mapped || gpu_zero) && len > zero_from && !heapmem::t_over_alias && !heap_stale &&
            !heapmem::t_sparse_placed) {
            if (gpu_zero) {
                // Ordered before every later submission by the init batch (see flush_init_locked). The buffer is not
                // published yet: the init batch's own lock is all it needs (g_vk_cmd_mtx exclusively until 2026-11-30).
                LegacyExclusive legacy(kExBufferZero);
                std::lock_guard init_lock(g_init_mtx);
                init_zero_locked(buf->vk_buf.buffer, 0, VK_WHOLE_SIZE, len);
                g_stat_buf_gpu_zeroed.fetch_add(1, std::memory_order_relaxed);
            } else if (!came_zeroed(buf->vk_buf, len)) {
                std::memset(static_cast<uint8_t*>(buf->vk_buf.mapped) + zero_from, 0,
                            static_cast<size_t>(len - zero_from));
            }
        }
        // The game's CPU works in the default cache mode's buffers; those of heaps and of its own memory stay where they are.
        if (for_game && storage <= 1 && wc == 0 && !share && !heapmem::t_heap) mirrors::attach(buf->vk_buf, zero_from);
        std::string label = "MTLBuffer(len=" + std::to_string(len) + ")";
        // One in a heap takes no memory of its own, and a game may make it anew every frame (Unity: 25 000 lines in 14 minutes of
        // Sniper Elite 4): only the first ones are told.
        static std::atomic<uint32_t> s_in_heaps{0};
        if (len >= kBigBufferCallerBytes && (!heapmem::t_heap || s_in_heaps.fetch_add(1, std::memory_order_relaxed) < 16)) {
            // Who in the game asks for this much (docs/memory-8gb.md): the game's return addresses on this stack.
            label += " from " + game_callers();
            MLR_LOGI(kTag, "Large buffer: %.1f MiB, storage mode %u%s, %s", static_cast<double>(len) / (1 << 20),
                     storage, wc ? " write-combined" : "", label.c_str());
        }
        register_buffer_range(buf->vk_buf.device_address, buf->vk_buf.size, std::move(label), buf->vk_buf.mapped,
                              &buf->vk_buf, buf);
        objc::set_object_dtor(buf, &mtl_buffer_dtor);  // freed (deferred) when the game releases it
        if (buf->vk_buf.buffer != VK_NULL_HANDLE) {
            g_stat_new_buffers.fetch_add(1, std::memory_order_relaxed);
            g_stat_new_buffer_bytes.fetch_add(buf->vk_buf.size, std::memory_order_relaxed);
        }
    }
    return buf;
}

void* dev_new_buffer_len(MlrMTLDevice* dev, objc::SEL, uint64_t len, uint64_t opts) {
    return new_mtl_buffer(dev, len, opts, 0);
}

void* dev_new_buffer_bytes(MlrMTLDevice* self, objc::SEL, const void* bytes, uint64_t len, uint64_t opts) {
    auto* buf = new_mtl_buffer(self, len, opts, bytes ? len : 0);  // the copy below covers [0, len)
    if (buf && buf->vk_buf.mapped && bytes && len > 0) {
        std::memcpy(buf->vk_buf.mapped, bytes, static_cast<size_t>(len));
    }
    return buf;
}

// -newBufferWithBytesNoCopy:length:options:deallocator:. The buffer is a copy of the game's memory, -contents is the copy,
// and what the game writes to its own pointer later does not reach the GPU (logged) - except for a program that shares
// its memory with the GPU (share_game_memory). The deallocator runs when the buffer dies, as in Metal.
struct NoCopySource {
    void* bytes;
    uint64_t len;
    void* block;  // void (^)(void*, NSUInteger), copied; may be null
};
std::mutex g_no_copy_mtx;
std::unordered_map<const void*, NoCopySource> g_no_copy;
std::atomic<bool> g_no_copy_any{false};
void* dev_new_buffer_no_copy(MlrMTLDevice* self, objc::SEL, void* bytes, uint64_t len, uint64_t opts, void* dealloc) {
    MlrMTLBuffer* buf = nullptr;
    const bool share = sharedmem::g_on.load(std::memory_order_acquire) && bytes && len > 0;
    if (share) {
        sharedmem::Want want{reinterpret_cast<uintptr_t>(bytes), len, nullptr};
        sharedmem::t_want = &want;
        buf = new_mtl_buffer(self, len, opts, len);  // nothing to zero: the contents are there
        sharedmem::t_want = nullptr;
        const bool shared = buf && buf->vk_buf.mapped == bytes;
        if (buf && !shared && buf->vk_buf.mapped) std::memcpy(buf->vk_buf.mapped, bytes, static_cast<size_t>(len));
        sharedmem::note(want, shared);
    } else {
        buf = static_cast<MlrMTLBuffer*>(dev_new_buffer_bytes(self, nullptr, bytes, len, opts));
    }
    static std::atomic<uint64_t> s_n{0};
    const uint64_t n = share ? 0 : s_n.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n != 0 && (n & (n - 1)) == 0) {
        MLR_LOGW(kTag, "newBufferWithBytesNoCopy: #%llu (%llu bytes at %p): made as a copy, later writes through the game's "
                 "pointer do not reach it", static_cast<unsigned long long>(n), static_cast<unsigned long long>(len), bytes);
    }
    if (buf && dealloc) {
        std::lock_guard lock(g_no_copy_mtx);
        g_no_copy[buf] = {bytes, len, darwin_Block_copy(dealloc)};
        g_no_copy_any.store(true, std::memory_order_release);
    }
    return buf;
}
void no_copy_gone(const void* buf) {
    if (!g_no_copy_any.load(std::memory_order_acquire)) return;
    NoCopySource s{};
    {
        std::lock_guard lock(g_no_copy_mtx);
        auto it = g_no_copy.find(buf);
        if (it == g_no_copy.end()) return;
        s = it->second;
        g_no_copy.erase(it);
    }
    struct Block { void* isa; int flags, reserved; void* invoke; };
    ::machlator::x86::callable(reinterpret_cast<void (*)(void*, void*, uint64_t)>(static_cast<Block*>(s.block)->invoke))(s.block, s.bytes, s.len);
    darwin_Block_release(s.block);
}
// --- GPU copies the CPU reads back: wait for them before reading (0.2.15) -------------------------------------------
// 0.2.14 gave getBytes: whatever its CPU copy held. Palworld (UE5) reads its HZB occlusion results with getBytes: one
// frame after the copy, without waiting for that frame's command buffer (waitUntilCompleted 0 x in every window), and
// our GPU runs about a frame behind the CPU (submit -> done up to ~120 ms): it got the results of two frames back. UE
// hands out the test slots anew each frame, so once the camera moved a primitive read another primitive's result, or
// an untested slot that reads as occluded: objects blinked out and back. On a Mac the copy has long finished by then.
// Now a CPU read of such a copy first waits (at most kHostReadWaitNs) for the last committed command buffer that writes
// it; a copy recorded but not committed yet cannot be waited for (the reader may be the thread that commits it), that
// is counted and logged. MTLBuffer.contents of a copyFromTexture:toBuffer: destination is only counted (it returns a
// pointer; the read comes later).
constexpr int64_t kHostReadWaitNs = 500'000'000;
bool host_read_wait_gpu(uint64_t seq, int64_t max_ns);  // metal_runtime_submit_completion.inl
std::atomic<uint64_t> g_stat_hr_reads{0}, g_stat_hr_late{0}, g_stat_hr_wait_ns{0}, g_stat_hr_wait_max_ns{0},
    g_stat_hr_frames_behind{0}, g_stat_hr_timeouts{0}, g_stat_hr_uncommitted{0}, g_stat_hr_contents{0},
    g_stat_hr_contents_early{0}, g_stat_hr_contents_uncommitted{0}, g_stat_hr_contents_wait_ns{0};

// A GPU copy into `b` that the CPU will read back, recorded into `cb` (its recording lock held; the caller keeps `b`
// alive until the command buffer completed).
void host_read_note_write(MlrMTLCommandBuffer* cb, MlrMTLBuffer* b) {
    if (!cb || !b || cb->committed) return;
    for (const MlrMTLBuffer* x : cb->host_read_writes) {
        if (x == b) return;
    }
    b->gpu_writes_uncommitted.fetch_add(1, std::memory_order_acq_rel);
    cb->host_read_writes.push_back(b);
}

// Commit (cb_number_locked, submission number assigned; g_submit_mtx held).
void host_read_on_commit(MlrMTLCommandBuffer* cb) {
    if (cb->host_read_writes.empty()) return;
    const uint64_t frame = g_present_count.load(std::memory_order_relaxed);
    for (MlrMTLBuffer* b : cb->host_read_writes) {
        if (b->gpu_write_seq.load(std::memory_order_relaxed) < cb->submit_seq) {
            b->gpu_write_seq.store(cb->submit_seq, std::memory_order_release);
        }
        b->gpu_write_frame.store(frame, std::memory_order_relaxed);
        b->gpu_writes_uncommitted.fetch_sub(1, std::memory_order_acq_rel);  // after the number: a reader seeing 0 sees it
    }
    cb->host_read_writes.clear();
}

// A command buffer released without a commit: its copies never happen.
void host_read_drop(MlrMTLCommandBuffer* cb) {
    for (MlrMTLBuffer* b : cb->host_read_writes) b->gpu_writes_uncommitted.fetch_sub(1, std::memory_order_acq_rel);
    cb->host_read_writes.clear();
}

// Before the CPU reads `b` (getBytes: of a texture's CPU copy): waits for the last committed GPU copy into it.
void host_read_before_cpu_read(MlrMTLBuffer* b, uint64_t tex_id) {
    g_stat_hr_reads.fetch_add(1, std::memory_order_relaxed);
    if (b->gpu_writes_uncommitted.load(std::memory_order_acquire) > 0) {
        const uint64_t n = g_stat_hr_uncommitted.fetch_add(1, std::memory_order_relaxed);
        if (n < 8) {
            MLR_LOGW(kTag, "getBytes: texture id=0x%llx: a GPU copy into its CPU copy is recorded but its command buffer "
                     "is not committed yet: nothing to wait for, read as it is (thread %d)",
                     static_cast<unsigned long long>(tex_id), static_cast<int>(gettid()));
        }
    }
    const uint64_t seq = b->gpu_write_seq.load(std::memory_order_acquire);
    const uint64_t done = g_completed_seq.load(std::memory_order_acquire);
    if (seq == 0 || done >= seq) return;
    const uint64_t now_frame = g_present_count.load(std::memory_order_relaxed);
    const uint64_t copy_frame = b->gpu_write_frame.load(std::memory_order_relaxed);
    const uint64_t behind = now_frame > copy_frame ? now_frame - copy_frame : 0;
    const uint64_t n = g_stat_hr_late.fetch_add(1, std::memory_order_relaxed);
    g_stat_hr_frames_behind.fetch_add(behind, std::memory_order_relaxed);
    const int64_t t0 = mono_now_ns();
    const bool ok = host_read_wait_gpu(seq, kHostReadWaitNs);
    const uint64_t ns = static_cast<uint64_t>(mono_now_ns() - t0);
    g_stat_hr_wait_ns.fetch_add(ns, std::memory_order_relaxed);
    uint64_t mx = g_stat_hr_wait_max_ns.load(std::memory_order_relaxed);
    while (ns > mx && !g_stat_hr_wait_max_ns.compare_exchange_weak(mx, ns, std::memory_order_relaxed)) {
    }
    if (!ok) g_stat_hr_timeouts.fetch_add(1, std::memory_order_relaxed);
    if (n < 8 || !ok) {
        static std::atomic<uint32_t> s_log{0};
        if (s_log.fetch_add(1, std::memory_order_relaxed) < 24) {
            MLR_LOGI(kTag, "getBytes: texture id=0x%llx: its GPU copy (submission #%llu, committed %llu frame(s) ago) had not "
                     "finished (completed #%llu): %s after %.1f ms", static_cast<unsigned long long>(tex_id),
                     static_cast<unsigned long long>(seq), static_cast<unsigned long long>(behind),
                     static_cast<unsigned long long>(done), ok ? "read once it finished" : "TIMED OUT, read as it is",
                     static_cast<double>(ns) / 1e6);
        }
    }
}

void* buf_contents(MlrMTLBuffer* self, objc::SEL) {
    if (!self) return nullptr;
    // Buffers the game took a CPU pointer of (cull_watch "cpu=y"): once per buffer.
    if (!self->host_ptr_taken.load(std::memory_order_relaxed) &&
        !self->host_ptr_taken.exchange(true, std::memory_order_relaxed)) {
        cull_watch::note_host_ptr(self->vk_buf.device_address);
    }
    // A copyFromTexture:toBuffer: target. Since 0.4.29 contents waits (at most kHostReadWaitNs) for the last committed
    // copy into it, as getBytes: does since 0.2.15: Death Stranding reads its readbacks through contents ~6 times a
    // frame and 20-25 % of them found that copy unfinished (logs 204616, 211017: our GPU runs up to a frame behind the
    // CPU, a Mac's has long finished), so it culled with an older frame's data and the terrain and HUD blinked in and
    // out. A copy recorded but not committed cannot be waited for (the reader may be the thread that commits it).
    if (const uint64_t s = self->gpu_write_seq.load(std::memory_order_acquire)) {
        g_stat_hr_contents.fetch_add(1, std::memory_order_relaxed);
        const bool uncommitted = self->gpu_writes_uncommitted.load(std::memory_order_relaxed) > 0;
        if (uncommitted) g_stat_hr_contents_uncommitted.fetch_add(1, std::memory_order_relaxed);
        cpu_reads::g_reads.fetch_add(1, std::memory_order_relaxed);
        if (uncommitted) cpu_reads::g_newer.fetch_add(1, std::memory_order_relaxed);
        if (g_completed_seq.load(std::memory_order_acquire) < s) {
            cpu_reads::g_early.fetch_add(1, std::memory_order_relaxed);
            g_stat_hr_contents_early.fetch_add(1, std::memory_order_relaxed);
            const int64_t t0 = mono_now_ns();
            if (!host_read_wait_gpu(s, kHostReadWaitNs)) g_stat_hr_timeouts.fetch_add(1, std::memory_order_relaxed);
            g_stat_hr_contents_wait_ns.fetch_add(static_cast<uint64_t>(mono_now_ns() - t0), std::memory_order_relaxed);
        }
        // What the CPU gets from a 32-bit float readback (a depth pyramid it culls with): at most every 2 s per buffer,
        // min / max / zeros / ones / NaN of the copied region (Death Stranding's terrain blinking, 0.4.29).
        const bool rb_f32 = self->rb_fmt == VK_FORMAT_R32_SFLOAT, rb_u16 = self->rb_fmt == VK_FORMAT_R16_UNORM;
        if ((rb_f32 || rb_u16) && self->vk_buf.mapped && self->rb_w && self->rb_h &&
            static_cast<uint64_t>(self->rb_w) * self->rb_h * (rb_f32 ? 4 : 2) <= self->vk_buf.size) {
            static std::mutex s_mtx;
            static std::unordered_map<const void*, int64_t> s_last;
            const int64_t now = mono_now_ns();
            bool go = false;
            {
                std::lock_guard l(s_mtx);
                if (s_last.size() < 256) {  // 256 buffers seen: no more of these lines
                    int64_t& t = s_last[self];
                    if (now - t > 2'000'000'000) { t = now; go = true; }
                }
            }
            if (go) {
                const float* vf = static_cast<const float*>(self->vk_buf.mapped);
                const uint16_t* vu = static_cast<const uint16_t*>(self->vk_buf.mapped);
                auto at = [&](uint32_t i) -> float { return rb_f32 ? vf[i] : static_cast<float>(vu[i]) / 65535.0f; };
                const uint32_t n = self->rb_w * self->rb_h;
                const uint32_t step = std::max<uint32_t>(1, n / 65536);  // large ones: every step-th value
                float mn = 0, mx = 0;
                uint32_t zeros = 0, ones = 0, nans = 0, seen = 0;
                for (uint32_t i = 0; i < n; i += step) {
                    const float x = at(i);
                    if (x != x) { ++nans; continue; }
                    if (x == 0.0f) ++zeros;
                    if (x == 1.0f) ++ones;
                    if (seen++ == 0) mn = mx = x;
                    else { mn = std::min(mn, x); mx = std::max(mx, x); }
                }
                char row[160];
                int k = 0;
                for (uint32_t i = 0; i < std::min<uint32_t>(self->rb_w, 8) && k < 150; ++i)
                    k += std::snprintf(row + k, sizeof(row) - k, " %.4g", at((self->rb_h / 2) * self->rb_w + i));
                MLR_LOGI(kTag, "Readback values: buffer %p level %u %ux%u %s: min %.6g max %.6g, zeros %u, ones %u, NaN %u of %u "
                         "looked at (copy #%llu, completed #%llu, newer copy uncommitted %d) | middle row:%s",
                         static_cast<void*>(self), self->rb_level, self->rb_w, self->rb_h, rb_f32 ? "R32Float" : "R16Unorm",
                         mn, mx, zeros, ones, nans, (n + step - 1) / step,
                         static_cast<unsigned long long>(s), static_cast<unsigned long long>(g_completed_seq.load()),
                         uncommitted ? 1 : 0, row);
            }
        }
    }
    if (((self->options >> 4) & 0xF) == 2) {
        // Private: Metal returns nil (M2); the legacy switch returns the mapping as up to 0.1.226.
        const bool legacy = g_legacy_private_mapped.load(std::memory_order_relaxed);
        const uint64_t n = g_stat_q_private_contents.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 8 || (n & (n - 1)) == 0) {
            MLR_LOGW(kTag, "contents of a Private MTLBuffer #%llu (len=%llu, gpu 0x%llx, thread %d, caller %p): "
                     "returns %s", static_cast<unsigned long long>(n),
                     static_cast<unsigned long long>(self->vk_buf.size),
                     static_cast<unsigned long long>(self->vk_buf.device_address), static_cast<int>(gettid()),
                     __builtin_return_address(0), legacy ? "its mapping (legacy_private_mapped)" : "nil, as Metal");
        }
        if (!legacy) return nullptr;
    }
    return self->vk_buf.mapped;
}
uint64_t buf_length(MlrMTLBuffer* self, objc::SEL) {
    return self ? self->vk_buf.size : 0;
}
// -[MTLResource allocatedSize]: the memory behind the buffer (its VkMemoryRequirements size), not its length.
uint64_t buf_allocated_size(MlrMTLBuffer* self, objc::SEL) {
    if (!self) return 0;
    return self->vk_buf.alloc_bytes ? self->vk_buf.alloc_bytes : self->vk_buf.size;
}
uint64_t buf_gpu_address(MlrMTLBuffer* self, objc::SEL) {
    return self ? self->vk_buf.device_address : 0;
}
void buf_did_modify(MlrMTLBuffer*, objc::SEL, NSRange) {}

// objc::alloc_object() returns calloc()'d memory, so C++ default member initializers of the wrapper
// structs never run (e.g. MTLRenderPipelineColorAttachmentDescriptor.writeMask stayed 0 and
// MTLRenderPipelineDescriptor.rasterizationEnabled stayed false -> nothing was ever rasterized).
// Default-construct T in place while preserving the ObjC header (isa).
template <typename T>
T* construct_defaults(T* self) {
    static_assert(std::is_base_of_v<objc::ObjcObject, T>);
    if (!self) return nullptr;
    const objc::ObjcObject hdr = *static_cast<objc::ObjcObject*>(self);
    new (self) T();
    *static_cast<objc::ObjcObject*>(self) = hdr;
    return self;
}

template <typename T>
T* alloc_with_defaults(objc::ObjcClass* cls) {
    return construct_defaults(static_cast<T*>(objc::alloc_object(cls, sizeof(T))));
}

// `init` for host-implemented descriptor classes: Metal defaults == our struct defaults.
template <typename T>
objc::IMP default_init_imp() {
    return ::machlator::x86::host_fn(+[](T* self, objc::SEL) -> void* { return construct_defaults(self); });
}

// MTLColorWriteMask (R=8, G=4, B=2, A=1) -> VkColorComponentFlags (R=1, G=2, B=4, A=8).
VkColorComponentFlags mtl_write_mask_to_vk(uint64_t m) {
    VkColorComponentFlags out = 0;
    if (m & 0x8) out |= VK_COLOR_COMPONENT_R_BIT;
    if (m & 0x4) out |= VK_COLOR_COMPONENT_G_BIT;
    if (m & 0x2) out |= VK_COLOR_COMPONENT_B_BIT;
    if (m & 0x1) out |= VK_COLOR_COMPONENT_A_BIT;
    return out;
}

// --- Cube texture trace (diagnostic, 0.1.66) ---
// Reflection captures (UE4: the scene rendered into the six faces of a scratch cube, filtered mip by mip, copied into
// the capture array) come out differently from run to run: some starts show a bright scene, others a dark one with
// coloured rectangles and noise where the captures are sampled (A/B with -ExecCmds=r.ReflectionEnvironment 0: logs
// 221911 / 223124; marker shots 213710 dark, 213944 bright, same build). Every cube texture larger than 1x1 is marked
// (MlrMTLTexture::cube_traced, inherited by its views); every write to one (render pass, copy, upload, mipmaps), every
// readback and the first binds as a shader texture are logged with their command buffer, and that command buffer's
// submission number when it commits: the order the GPU sees them in. kMaxLines bounds the log; each image also has a
// budget per kind of line, so per-frame work (point light shadow cubes rendered every frame: 1275 of the first
// 2500 lines in log 224710, which ran out before the level loaded) cannot use up what the level load needs.
namespace cube_trace {
constexpr uint32_t kMaxLines = 12000;  // writes, readbacks, commits
constexpr uint32_t kMaxBinds = 600;    // shader binds (sampled every frame once the captures exist)
// Lines per image and kind (take_for).
constexpr uint32_t kPassesPerImage = 24, kWritesPerImage = 4000, kReadbacksPerImage = 64, kBindsPerImage = 8,
                   kViewsPerImage = 32;
std::atomic<uint32_t> g_lines{0};
std::atomic<uint32_t> g_binds{0};
std::mutex g_budget_mtx;
std::unordered_map<uint64_t, uint32_t> g_budget;  // (image ^ kind salt) -> lines logged
inline bool on(const MlrMTLTexture* t) { return t != nullptr && t->cube_traced; }
inline bool take_line() { return g_lines.fetch_add(1, std::memory_order_relaxed) < kMaxLines; }
// One line of kind `kind` (any small number) for image `img`, at most `per_image` of them, within kMaxLines.
inline bool take_for(const void* img, uint32_t kind, uint32_t per_image) {
    {
        std::lock_guard lock(g_budget_mtx);
        uint32_t& n = g_budget[reinterpret_cast<uint64_t>(img) ^ (static_cast<uint64_t>(kind) << 60)];
        if (n >= per_image) return false;
        ++n;
    }
    return take_line();
}
inline bool take_bind(const void* img) {
    if (g_binds.load(std::memory_order_relaxed) >= kMaxBinds) return false;
    std::lock_guard lock(g_budget_mtx);
    uint32_t& n = g_budget[reinterpret_cast<uint64_t>(img) ^ (7ULL << 60)];
    if (n >= kBindsPerImage) return false;
    ++n;
    return g_binds.fetch_add(1, std::memory_order_relaxed) < kMaxBinds;
}
enum Kind : uint32_t { kPass = 1, kWrite = 2, kReadback = 3, kView = 4 };
// A new image may reuse the handle of a destroyed one: it starts with full budgets.
inline void reset(const void* img) {
    std::lock_guard lock(g_budget_mtx);
    for (uint64_t kind : {1ULL, 2ULL, 3ULL, 4ULL, 7ULL}) g_budget.erase(reinterpret_cast<uint64_t>(img) ^ (kind << 60));
}
// Absolute image layer / level of `slice` / `level` of texture `t` (which may be a view), and the cube and face.
inline uint32_t layer_of(const MlrMTLTexture* t, uint64_t slice) { return t->view_base_layer + static_cast<uint32_t>(slice); }
inline uint32_t level_of(const MlrMTLTexture* t, uint64_t level) { return t->view_base_mip + static_cast<uint32_t>(level); }
// Coverage (0.1.69): which levels of each layer were written by uploads / copies so far (bit per level), whatever the
// line budgets. Reported with the bind lines: a layer the shaders may read that nothing wrote holds undefined data.
std::unordered_map<uint64_t, std::vector<uint16_t>> g_cov;  // image -> per layer, levels written (under g_budget_mtx)
inline void cover_init(const void* img, uint32_t layers) {
    std::lock_guard lock(g_budget_mtx);
    g_cov[reinterpret_cast<uint64_t>(img)] = std::vector<uint16_t>(layers, 0);
}
inline void cover(const void* img, uint32_t layer, uint32_t level, uint32_t layers = 1) {
    if (level >= 16) return;
    std::lock_guard lock(g_budget_mtx);
    auto it = g_cov.find(reinterpret_cast<uint64_t>(img));
    if (it == g_cov.end()) return;
    for (uint32_t l = layer; l < layer + layers && l < it->second.size(); ++l) {
        it->second[l] = static_cast<uint16_t>(it->second[l] | (1u << level));
    }
}
// "layers complete/partial/unwritten of N, first gaps: layer:mask ..." for an image with `mips` levels.
inline std::string coverage(const void* img, uint32_t mips) {
    std::lock_guard lock(g_budget_mtx);
    auto it = g_cov.find(reinterpret_cast<uint64_t>(img));
    if (it == g_cov.end()) return "no coverage record";
    const uint16_t full = static_cast<uint16_t>(mips >= 16 ? 0xFFFFu : ((1u << mips) - 1u));
    uint32_t complete = 0, partial = 0, none = 0;
    std::string gaps;
    uint32_t shown = 0;
    for (size_t l = 0; l < it->second.size(); ++l) {
        const uint16_t m = static_cast<uint16_t>(it->second[l] & full);
        if (m == full) {
            ++complete;
            continue;
        }
        ++(m == 0 ? none : partial);
        if (shown++ < 8) {
            char b[32];
            std::snprintf(b, sizeof(b), " %zu:0x%x", l, m);
            gaps += b;
        }
    }
    char out[160];
    std::snprintf(out, sizeof(out), "written: %u complete, %u partial, %u none of %zu layers (mips %u)%s%s", complete,
                  partial, none, it->second.size(), mips, gaps.empty() ? "" : ", first gaps (layer:levels)", "");
    return std::string(out) + gaps;
}
// A cube texture bound for a shader to read (or write: compute) at texture index `idx`.
inline void note_bind(const char* stage, const void* cb, const void* enc, const MlrMTLTexture* t, uint64_t idx) {
    if (!on(t)) return;
    if (!take_bind(reinterpret_cast<const void*>(t->vk_img.image))) {
        // Later state: a coverage line every 8192 binds of traced cubes with more than one cube, at most 40.
        static std::atomic<uint32_t> s_calls{0}, s_lines{0};
        if (t->vk_img.array_layers > 6 && (s_calls.fetch_add(1, std::memory_order_relaxed) & 8191) == 0 &&
            s_lines.fetch_add(1, std::memory_order_relaxed) < 40) {
            MLR_LOGI(kTag, "CubeTrace coverage id=0x%llx img=%p frame %llu: %s",
                     static_cast<unsigned long long>(t->gpu_id), reinterpret_cast<void*>(t->vk_img.image),
                     static_cast<unsigned long long>(g_present_count.load(std::memory_order_relaxed)),
                     coverage(reinterpret_cast<const void*>(t->vk_img.image), t->vk_img.mip_levels).c_str());
        }
        return;
    }
    const std::string cov = coverage(reinterpret_cast<const void*>(t->vk_img.image), t->vk_img.mip_levels);
    MLR_LOGI(kTag, "CubeTrace bind %s cb=%p enc=%p texture(%llu) id=0x%llx img=%p type=%llu levels %u+%u layers %u+%u; %s",
             stage, cb, enc, static_cast<unsigned long long>(idx), static_cast<unsigned long long>(t->gpu_id),
             reinterpret_cast<void*>(t->vk_img.image), static_cast<unsigned long long>(t->texture_type), t->view_base_mip,
             t->view_levels, t->view_base_layer, t->view_layers, cov.c_str());
}
}  // namespace cube_trace

// Staging-buffer race check (diagnostic, 0.1.68). Log 231224: while the 194-cube capture array of the level was filled
// (9312 copyFromBuffer:...toTexture: from Shared staging buffers), one buffer address was the source of several copies
// in a row, across commits of the same frame (e.g. 0xb4000074dfdf6a20: level 0 face 5 at 128 KiB, then level 1 face 0).
// Either the engine's buffer pool handed the same MTLBuffer out again - its contents rewritten while a copy reading it
// is still pending - or a released buffer's object memory was reused (harmless: the VkBuffer outlives the GPU work,
// mtl_buffer_dtor). The source bytes of an upload are hashed at commit and again when the GPU has finished (before
// status and completed handlers tell the engine): a change in between is logged with the buffer and the texture it fed,
// and later uploads into that texture are copied when encoded (want_snapshot). Uploads from mapped buffers only, at most
// kMaxChecks of them. Up to 0.5.88 they were hashed at encoding too, for a log line that decided nothing: no log had
// ever shown a change between encoding and commit.
namespace staging_check {
// 0.1.68 (log 232405): 0 of the level's cube uploads changed; 151 per-frame uploads into two 2D textures (0x10000107
// 544x544, 0x10000112 136x136) did change while pending on the GPU - open. Smaller budgets since 0.1.70 (CPU time).
constexpr uint32_t kMaxChecks = 8000;      // uploads into other textures
constexpr uint32_t kMaxCubeChecks = 2000;  // uploads into cube textures (cube_trace::on): a budget of their own
constexpr uint64_t kMaxBytes = 4ULL << 20;  // larger uploads are not hashed
constexpr uint32_t kMaxLogs = 300;
// Death Stranding on 0.6.38 (log 235856) had used up the 8000 two seconds after its start, and the minutes in which the
// player saw textures turn white went unchecked. With performance diagnostics the checks go on after them, so many a second
// and so many bytes; a large source then gives pieces of itself (digest).
constexpr uint32_t kPlayChecks = 400;
constexpr uint64_t kPlayBytes = 48ULL << 20;
constexpr uint64_t kPieces = 64, kPiece = 512;
constexpr uint64_t kSlowPiece = 16;  // of write-combined memory: the CPU reads it past its caches, on the completion thread too
std::atomic<uint32_t> g_checks{0}, g_cube_checks{0}, g_logs{0};
std::atomic<uint64_t> g_changed_gpu{0}, g_checked_gpu{0}, g_changed_held{0}, g_left_out{0};
std::atomic<int64_t> g_play_second{0};
std::atomic<uint32_t> g_play_n{0};
std::atomic<uint64_t> g_play_bytes{0};
// Two threads that find a new second at once may let a few more through: a budget, not a count.
inline bool play_budget(uint64_t len) {
    if (!g_perf_diag) return false;
    const int64_t second = mono_now_ns() / 1'000'000'000LL;
    if (int64_t was = g_play_second.load(std::memory_order_relaxed);
        was != second && g_play_second.compare_exchange_strong(was, second, std::memory_order_relaxed)) {
        g_play_n.store(0, std::memory_order_relaxed);
        g_play_bytes.store(0, std::memory_order_relaxed);
    }
    if (g_play_n.fetch_add(1, std::memory_order_relaxed) < kPlayChecks &&
        g_play_bytes.fetch_add(std::min(len, kPieces * kPiece), std::memory_order_relaxed) < kPlayBytes) {
        return true;
    }
    g_left_out.fetch_add(1, std::memory_order_relaxed);
    return false;
}
// Compared and printed only. Four lanes that do not wait for each other's multiplication; every step is reversible, so a
// change of one word always changes the result.
inline uint64_t hash(const uint8_t* p, uint64_t n) {
    const auto mix = [](uint64_t h, uint64_t w) {
        h = (h ^ w) * 1099511628211ULL;
        return h ^ (h >> 29);
    };
    uint64_t h = 1469598103934665603ULL ^ n;
    uint64_t i = 0;
    uint64_t lane[4] = {h, h + 1, h + 2, h + 3};
    for (; i + 32 <= n; i += 32) {
        uint64_t w[4];
        std::memcpy(w, p + i, 32);
        for (int k = 0; k < 4; ++k) lane[k] = mix(lane[k], w[k]);
    }
    for (uint64_t l : lane) h = mix(h, l);
    for (; i + 8 <= n; i += 8) {
        uint64_t w;
        std::memcpy(&w, p + i, 8);
        h = mix(h, w);
    }
    for (; i < n; ++i) h = (h ^ p[i]) * 1099511628211ULL;
    return h;
}
// The source of a check: all of it, or 64 pieces spread over it from its first byte to its last (another texture written
// over it differs in nearly all of them).
inline uint64_t digest(const MlrMTLCommandBuffer::StagingCheck& c) {
    if (c.piece == 0) return hash(c.bytes, c.len);
    uint64_t h = 0;
    for (uint64_t k = 0; k < kPieces; ++k) {
        h = h * 1099511628211ULL ^ hash(c.bytes + (c.len - c.piece) * k / (kPieces - 1), c.piece);
    }
    return h;
}
// Called while recording a buffer -> texture copy (recording lock held).
inline void note(MlrMTLCommandBuffer* cb, const MlrMTLBuffer* src, uint64_t soff, uint64_t len, const MlrMTLTexture* dst,
                 uint32_t level, uint32_t layer, uint32_t w, uint32_t h) {
    if (!cb || !src || !src->vk_buf.mapped || len == 0 || soff + len > src->vk_buf.size) return;
    const bool cube = cube_trace::on(dst);
    std::atomic<uint32_t>& used = cube ? g_cube_checks : g_checks;
    const uint32_t most = cube ? kMaxCubeChecks : kMaxChecks;
    const bool first = len <= kMaxBytes && used.load(std::memory_order_relaxed) < most &&
                       used.fetch_add(1, std::memory_order_relaxed) < most;
    if (!first && !play_budget(len)) return;
    MlrMTLCommandBuffer::StagingCheck c;
    const uint64_t piece = (src->options & 0xF) != 0 ? kSlowPiece : kPiece;  // MTLCPUCacheModeWriteCombined
    if (!first && len > kPieces * piece) c.piece = static_cast<uint32_t>(piece);
    c.bytes = static_cast<const uint8_t*>(src->vk_buf.mapped) + soff;
    c.len = len;
    c.buf = src;
    c.vk_buf = src->vk_buf.buffer;
    c.tex_id = dst->gpu_id;
    c.img = dst->vk_img.image;
    c.level = level;
    c.layer = layer;
    c.w = w;
    c.h = h;
    c.soff = soff;
    c.present_encode = g_present_count.load(std::memory_order_relaxed);
    cb->staging_checks.push_back(c);
}
inline void report(const char* when, const MlrMTLCommandBuffer::StagingCheck& c, uint64_t seq, uint64_t before,
                   uint64_t now) {
    if (g_logs.fetch_add(1, std::memory_order_relaxed) >= kMaxLogs) return;
    // Frames: encode -> commit -> now. A copy that waited several frames for its commit points at a command buffer the
    // engine keeps open (its async upload buffer), not at the GPU.
    const uint64_t pnow = g_present_count.load(std::memory_order_relaxed);
    MLR_LOGW(kTag, "StagingCheck: source bytes changed %s (cb #%llu): buffer %p vk=0x%llx +%llu, %llu bytes -> id=0x%llx "
             "img=%p level %u layer %u (cube %u face %u) %ux%u, hash %016llx -> %016llx; frames encode->commit %llu, "
             "commit->now %llu", when,
             static_cast<unsigned long long>(seq), c.buf, static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(c.vk_buf)),
             static_cast<unsigned long long>(c.soff), static_cast<unsigned long long>(c.len),
             static_cast<unsigned long long>(c.tex_id),
             reinterpret_cast<void*>(c.img), c.level, c.layer, c.layer / 6, c.layer % 6, c.w, c.h,
             static_cast<unsigned long long>(before), static_cast<unsigned long long>(now),
             static_cast<unsigned long long>(c.present_commit - c.present_encode),
             static_cast<unsigned long long>(pnow - c.present_commit));
}
// Textures whose upload sources were seen changing while the GPU copy was pending (Stray 0.1.64 log 165926: the 544x544
// texture 0x1000039b, sub-ranges of one pooled MTLBuffer, rewritten in the same frame; keeping the MTLBuffer object alive
// does not protect a range the engine's own sub-allocator hands out again). From the first such change on, every
// upload into that texture copies its source bytes at encode time into a buffer of the command buffer's own (the bytes
// the engine had written when it encoded the copy; between encode and commit no change was ever seen, up to 0.5.88).
std::mutex g_snap_mtx;
std::unordered_set<VkImage> g_snap_images;  // guarded by g_snap_mtx
std::atomic<uint32_t> g_snap_n{0};
std::atomic<uint64_t> g_stat_snap{0}, g_stat_snap_bytes{0};
inline bool snapshot_wanted(VkImage img) {
    if (g_snap_n.load(std::memory_order_relaxed) == 0) return false;
    std::lock_guard lock(g_snap_mtx);
    return g_snap_images.count(img) != 0;
}
inline void want_snapshot(const MlrMTLCommandBuffer::StagingCheck& c) {
    {
        std::lock_guard lock(g_snap_mtx);
        if (!g_snap_images.insert(c.img).second) return;
    }
    const uint32_t n = g_snap_n.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 32) {
        MLR_LOGW(kTag, "StagingCheck: uploads into texture id=0x%llx img=%p (%ux%u) copy their source bytes when encoded "
                 "from now on (%u textures so)", static_cast<unsigned long long>(c.tex_id), reinterpret_cast<void*>(c.img),
                 c.w, c.h, n);
    }
}
// The image is about to be destroyed: a later one with the same handle is another texture.
void forget(VkImage img) {
    if (g_snap_n.load(std::memory_order_relaxed) == 0) return;
    std::lock_guard lock(g_snap_mtx);
    if (g_snap_images.erase(img) != 0) g_snap_n.fetch_sub(1, std::memory_order_relaxed);
}
// The game's own -commit of a command buffer that may be held before it is submitted (queue_ahead::admit), on its thread:
// from here on the bytes are the GPU's. Without this a source rewritten while the command buffer stood would pass for the
// right one, on_commit coming after it. With performance diagnostics only.
inline void on_game_commit(MlrMTLCommandBuffer* cb) {
    if (!g_perf_diag || cb->staging_checks.empty()) return;
    const uint64_t present = g_present_count.load(std::memory_order_relaxed);
    for (auto& c : cb->staging_checks) {
        c.present_commit = present;
        c.hash_game = digest(c);
        c.at_game = true;
    }
}
// At commit (cb_number_locked): bytes written between encoding and commit are legal in Metal (the GPU reads them when
// it runs), so the bytes at commit are the reference for the GPU-side check.
inline void on_commit(MlrMTLCommandBuffer* cb) {
    const uint64_t present = g_present_count.load(std::memory_order_relaxed);
    for (auto& c : cb->staging_checks) {
        c.hash_commit = digest(c);
        if (c.at_game && c.hash_game != c.hash_commit) {
            g_changed_held.fetch_add(1, std::memory_order_relaxed);
            report("while the committed command buffer was held", c, cb->submit_seq, c.hash_game, c.hash_commit);
            want_snapshot(c);
        }
        if (!c.at_game) c.present_commit = present;
    }
}
// Every 10 s with performance diagnostics (the perf log).
inline void log_period(double secs) {
    static uint64_t s_n = 0, s_held = 0, s_gpu = 0, s_out = 0;
    const uint64_t n = g_checked_gpu.load(std::memory_order_relaxed), held = g_changed_held.load(std::memory_order_relaxed);
    const uint64_t gpu = g_changed_gpu.load(std::memory_order_relaxed), out = g_left_out.load(std::memory_order_relaxed);
    if (n != s_n || out != s_out) {
        MLR_LOGI(kTag, "StagingCheck %.1fs: %llu upload sources checked, %llu left out (budget) | rewritten while the committed "
                 "command buffer was held %llu, while the GPU copy was pending %llu",
                 secs, static_cast<unsigned long long>(n - s_n), static_cast<unsigned long long>(out - s_out),
                 static_cast<unsigned long long>(held - s_held), static_cast<unsigned long long>(gpu - s_gpu));
    }
    s_n = n;
    s_held = held;
    s_gpu = gpu;
    s_out = out;
}
// Completion thread, after the fence, before status / handlers: a change means the CPU wrote the buffer while the
// GPU copy was pending. The VkBuffer (and its mapping) outlives this point (RetireTicket), whatever the object did.
inline void on_complete(MlrMTLCommandBuffer* cb) {
    if (cb->staging_checks.empty()) return;
    for (const auto& c : cb->staging_checks) {
        g_checked_gpu.fetch_add(1, std::memory_order_relaxed);
        const uint64_t now = digest(c);
        if (now != c.hash_commit) {
            g_changed_gpu.fetch_add(1, std::memory_order_relaxed);
            report("while the GPU copy was pending", c, cb->submit_seq, c.hash_commit, now);
            want_snapshot(c);
        }
    }
    cb->staging_checks.clear();
    cb->staging_checks.shrink_to_fit();
    static std::atomic<uint64_t> s_next_summary{1000};
    const uint64_t n = g_checked_gpu.load(std::memory_order_relaxed);
    uint64_t next = s_next_summary.load(std::memory_order_relaxed);
    if (n >= next && s_next_summary.compare_exchange_strong(next, next * 2)) {
        MLR_LOGI(kTag, "StagingCheck: %llu uploads checked, %llu changed while pending on the GPU | sources copied at "
                 "encode: %llu uploads, %llu KiB, into %u textures",
                 static_cast<unsigned long long>(n),
                 static_cast<unsigned long long>(g_changed_gpu.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_stat_snap.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_stat_snap_bytes.load(std::memory_order_relaxed) >> 10),
                 g_snap_n.load(std::memory_order_relaxed));
    }
}
}  // namespace staging_check

// --- Texture & TextureDescriptor ---
void* texdesc_2d(objc::ObjcClass*, objc::SEL, uint64_t fmt, uint64_t w, uint64_t h, bool mipmapped) {
    auto* d = alloc_with_defaults<MlrMTLTextureDescriptor>(g_cls_tex_desc);
    d->texture_type = 2;
    d->pixel_format = fmt;
    d->width = w;
    d->height = h;
    d->depth = 1;
    // Metal: mipmapped:YES = the full chain down to 1x1 (MetalDebugOptions::full_mip_chain; 4 levels until 2026-12-07,
    // marker machlator_mipmapped_4 keeps that).
    uint64_t chain = 1;
    for (uint64_t s = std::max<uint64_t>({w, h, 1}); s > 1; s >>= 1) ++chain;
    d->mipmap_level_count = !mipmapped ? 1 : g_debug_opts.full_mip_chain ? chain : 4;
    d->array_length = 1;
    d->sample_count = 1;
    d->usage = 1;
    d->allow_gpu_opt = true;
    return d;
}
void* texdesc_cube(objc::ObjcClass*, objc::SEL, uint64_t fmt, uint64_t size, bool mipmapped) {
    auto* d = static_cast<MlrMTLTextureDescriptor*>(texdesc_2d(nullptr, nullptr, fmt, size, size, mipmapped));
    d->texture_type = 5;  // Cube
    return d;
}
void* texdesc_buf(objc::ObjcClass*, objc::SEL, uint64_t fmt, uint64_t width, uint64_t opts, uint64_t usage) {
    auto* d = static_cast<MlrMTLTextureDescriptor*>(texdesc_2d(nullptr, nullptr, fmt, width, 1, false));
    d->texture_type = 9;  // TextureBuffer
    d->resource_options = opts;
    d->usage = usage;
    return d;
}
void texdesc_set_usage(MlrMTLTextureDescriptor* d, objc::SEL, uint64_t u) { if (d) d->usage = u; }

// [MTLBuffer newTextureWithDescriptor:offset:bytesPerRow:] sets this around dev_new_texture() so a
// texture buffer aliases the given buffer memory instead of owning its own.
thread_local MlrMTLBuffer* t_tbuf_backing = nullptr;
thread_local uint64_t t_tbuf_backing_off = 0;
thread_local uint64_t t_tbuf_backing_bpr = 0;  // bytesPerRow of a 2D texture over the buffer
// MetalDebugOptions::linear_alias (off: marker machlator_no_linear_alias): a 2D texture over a buffer is a LINEAR image
// bound to the buffer's own memory (VkContext::create_linear_alias_image), so writes through either are seen by the
// other. Up to 0.2.13 it was an image of its own (Palworld: R32Uint 128x1 ShaderWrite views of an 8 KiB buffer whose
// GPU writes never reached the buffer). Where the device cannot, the reason is logged and it keeps an image of its own.
std::atomic<bool> g_linear_alias{true};

// The texture size limit (the launcher's texture quality, MACHLATOR_TEXTURE_MAX=256 / 512 / 1024; 2026-12-19, for games whose
// textures do not fit the phone's memory): how many of its first mip levels a texture goes without, so that no side of
// the image is longer than that. Only for textures the GPU just samples (block-compressed, 2D, with levels), as streamed
// ones are: their levels are found by size on the screen, so the picture is the same with less detail close by. The limit
// is the same for every such texture, so a game that copies the levels of a texture into a larger one (streaming) finds
// each level it copies in both or in neither. A texture whose levels do not reach down to the limit keeps all of them.
uint32_t texture_max_side() {
    static const uint32_t side = [] {
        const char* v = std::getenv("MACHLATOR_TEXTURE_MAX");
        const long n = v ? std::strtol(v, nullptr, 10) : 0;
        if (n <= 0) return 0u;
        const uint32_t s = static_cast<uint32_t>(std::clamp<long>(n, 64, 16384));
        MLR_LOGI(kTag, "Texture size limit: block-compressed textures with levels are made at most %u texels a side "
                 "(MACHLATOR_TEXTURE_MAX)", s);
        return s;
    }();
    return side;
}
uint32_t texture_mip_skip(const MlrMTLTextureDescriptor* d) {
    const uint32_t side = texture_max_side();
    if (!side || !d || (d->texture_type != 2 && d->texture_type != 3) || d->sample_count > 1 || t_tbuf_backing) return 0;
    // The canvas a game bakes such a texture on (bake_skip.hpp): RGBA8, ShaderRead | RenderTarget [| PixelFormatView].
    const bool canvas = g_spare_bakes.load(std::memory_order_relaxed) && d->texture_type == 2 &&
                        (d->pixel_format == 70 || d->pixel_format == 71) && (d->usage & ~0x10ULL) == 0x5 &&
                        bake_canvas_shape(d->width, d->height, d->mipmap_level_count);
    if (!canvas && (!(d->usage & 0x1) || (d->usage & ~0x11ULL))) return 0;  // ShaderRead [| PixelFormatView]
    if (d->mipmap_level_count < 2) return 0;
    const uint64_t longest = std::max(d->width, d->height);
    uint32_t skip = 0;
    while ((longest >> skip) > side) ++skip;
    if (skip == 0 || skip >= d->mipmap_level_count || ((d->width | d->height) & ((1ULL << skip) - 1))) return 0;
    return canvas || vk_format_block_info(mtl_pixel_format_to_vk(d->pixel_format)).block() ? skip : 0;
}
// The game's level `level` of `t` as the image's, relative to the view; false: the image goes without it.
bool tex_level_there(const MlrMTLTexture* t, uint64_t& level) {
    if (level < t->mip_skip) return false;
    level -= t->mip_skip;
    return true;
}

void* new_texture_plain(MlrMTLDevice* dev, objc::SEL, MlrMTLTextureDescriptor* desc);
void* tex_new_view_swizzle(MlrMTLTexture* t, objc::SEL, uint64_t fmt, uint64_t type, NSRange levels, NSRange slices,
                           uint32_t swizzle);
// A descriptor with a swizzle (up to 0.5.60 the property did not exist and the texture was read in the plain order): the
// texture is the swizzled view of all of a plain one. Not for texture buffers, which have no image to make a view of.
void* dev_new_texture(MlrMTLDevice* dev, objc::SEL s, MlrMTLTextureDescriptor* desc) {
    auto* t = static_cast<MlrMTLTexture*>(new_texture_plain(dev, s, desc));
    if (!t || !desc || desc->swizzle == kTexSwizzleIdentity || desc->swizzle == 0 || t->vk_img.image == VK_NULL_HANDLE) return t;
    const uint64_t faces = desc->texture_type == 5 || desc->texture_type == 6 ? 6 : 1;  // Cube, CubeArray
    auto* v = static_cast<MlrMTLTexture*>(tex_new_view_swizzle(t, nullptr, desc->pixel_format, desc->texture_type,
                                                               {0, t->mipmap_level_count}, {0, t->array_length * faces},
                                                               desc->swizzle));
    if (!v) return t;
    objc::release_object(t);  // the view holds the image
    return v;
}

// The VkFormat of a new texture's image: that of its pixel format. An A8Unorm texture stays R8 (mtl_image_format_to_vk)
// where the alpha format would take something away (format_rules::alpha_format_fits).
VkFormat texture_image_format(const MlrMTLTextureDescriptor* d) {
    const VkFormat f = mtl_image_format_to_vk(d->pixel_format);
    if (f != kVkFormatA8) return d->texture_type == 7 ? bcn::volume_format(d->pixel_format, f) : f;
    const bool written = (d->usage & 0x26) != 0;  // ShaderWrite, RenderTarget, ShaderAtomic
    if (format_rules::alpha_format_fits(d->usage, t_tbuf_backing != nullptr, format_supports_storage(f))) return f;
    static std::atomic<uint32_t> s_logs{0};
    if (written && s_logs.fetch_add(1, std::memory_order_relaxed) < 8) {
        MLR_LOGW(kTag, "A8Unorm texture %llux%llu, usage 0x%llx, stays R8: passes and shaders writing it store red, not alpha",
                 static_cast<unsigned long long>(d->width), static_cast<unsigned long long>(d->height),
                 static_cast<unsigned long long>(d->usage));
    }
    return mtl_pixel_format_to_vk(d->pixel_format);
}

void* new_texture_plain(MlrMTLDevice* dev, objc::SEL, MlrMTLTextureDescriptor* desc) {
    auto* tex = static_cast<MlrMTLTexture*>(objc::alloc_object(g_cls_texture, sizeof(MlrMTLTexture)));
    tex->device = dev;
    tex->gpu_id = alloc_texture_id(desc && desc->texture_type == 9);
    tex->own_mask |= kTexOwnSlot;  // from here on: a texture that gets no image gives its slot back too
    objc::set_object_dtor(tex, &mtl_texture_dtor);  // acts only on what own_mask marks as owned
    if (!desc) return tex;
    tex->mtl_pixel_format = desc->pixel_format;
    tex->texture_type = desc->texture_type;
    tex->width = desc->width ? desc->width : 1;
    tex->height = desc->height ? desc->height : 1;
    tex->depth = desc->depth ? desc->depth : 1;
    tex->mipmap_level_count = desc->mipmap_level_count ? desc->mipmap_level_count : 1;
    tex->array_length = desc->array_length ? desc->array_length : 1;
    tex->sample_count = desc->sample_count ? desc->sample_count : 1;
    tex->resource_options = desc->resource_options;
    tex->usage = desc->usage;
    if (((desc->resource_options >> 4) & 0xF) == 3) {
        // MTLStorageModeMemoryless: on Apple's tile GPUs the texture lives only in tile memory. The Vulkan twin is a
        // TRANSIENT_ATTACHMENT image in LAZILY_ALLOCATED memory (Turnip lists such a type), which saves its memory
        // but forbids copies and clears outside a render pass. Store actions are already DONT_CARE for these, so
        // only memory is at stake. Counted first: whether the game creates them at all (docs/performance.md).
        static std::atomic<uint32_t> s_memoryless{0};
        static std::atomic<uint64_t> s_memoryless_bytes{0};
        const uint32_t n = s_memoryless.fetch_add(1, std::memory_order_relaxed) + 1;
        const uint64_t sz = static_cast<uint64_t>(tex->width) * tex->height * tex->array_length *
                            std::max<uint64_t>(1, tex->sample_count) * 4;
        const uint64_t bytes = s_memoryless_bytes.fetch_add(sz, std::memory_order_relaxed) + sz;
        if (n <= 8 || (n & (n - 1)) == 0) {
            MLR_LOGI(kTag, "Memoryless texture #%u: %s %llux%llu x%llu samples %llu usage=0x%llx (all so far ~%.1f MiB "
                     "at 4 B/px); created as an ordinary image", n, mtl_pixel_format_name(desc->pixel_format),
                     static_cast<unsigned long long>(tex->width), static_cast<unsigned long long>(tex->height),
                     static_cast<unsigned long long>(tex->array_length),
                     static_cast<unsigned long long>(tex->sample_count), static_cast<unsigned long long>(desc->usage),
                     static_cast<double>(bytes) / (1024.0 * 1024.0));
        }
    }
    // Larger than a Mac's GPU and this one take: a size nobody meant (never set, or a negative number). Cut to 32 bits below,
    // it would become a texture of some other size. Not texture buffers (type 9), whose width is a number of elements.
    if (desc->texture_type != 9) {
        const MtlDeviceLimits& lim = mtl_device_limits();
        const bool volume = desc->texture_type == 7;
        const uint64_t side = volume ? lim.tex_side_3d : lim.tex_side;
        if (tex->width > side || tex->height > side || (volume ? tex->depth > side : tex->array_length > lim.tex_layers)) {
            static std::atomic<uint32_t> s_log{0};
            if (s_log.fetch_add(1, std::memory_order_relaxed) < 16) {
                MLR_LOGE(kTag, "No texture of %llux%llux%llu, %llu layers (%s, type %llu), asked for from %s: larger than any GPU "
                         "takes; the game gets nil", static_cast<unsigned long long>(tex->width),
                         static_cast<unsigned long long>(tex->height), static_cast<unsigned long long>(tex->depth),
                         static_cast<unsigned long long>(tex->array_length), mtl_pixel_format_name(desc->pixel_format),
                         static_cast<unsigned long long>(desc->texture_type), game_callers().c_str());
            }
            objc::release_object(tex);
            return nullptr;
        }
    }
    // MTLTextureUsage: 0x1 ShaderRead, 0x2 ShaderWrite, 0x4 RenderTarget (0 = unknown -> treat as read).
    audit_format_use(desc->pixel_format,
                     ((desc->usage & 0x1) || desc->usage == 0 ? 1u : 0u) | ((desc->usage & 0x2) ? 2u : 0u) |
                         ((desc->usage & 0x4) ? 4u : 0u),
                     desc->texture_type == 9 ? "newTexture(buffer)" : "newTexture");
    if (desc->texture_type == 9 /* TextureBuffer */) {
        // 1D element array: shaders access the memory directly (texture-buffer table), no VkImage
        // (widths routinely exceed maxImageDimension2D).
        if (!g_vk || g_vk->device() == VK_NULL_HANDLE) return tex;
        const uint32_t bpp = std::max<uint32_t>(1, texture_buffer_bpp(desc->pixel_format));
        MlrMTLBuffer* backing = t_tbuf_backing;
        uint64_t off = t_tbuf_backing_off;
        if (!backing) {
            backing = new_mtl_buffer(dev, std::max<uint64_t>(16, tex->width * bpp), desc->resource_options, 0, /*for_game=*/false);
            off = 0;
        } else {
            objc::retain_object(backing);
        }
        // The slot (gpu_id) returns to the free list when the game releases the texture: reset_bindless_slot clears
        // its texture-buffer table entry once the GPU is done with it. Until 0.1.214 neither the slot nor the backing
        // buffer was ever released (slots up to 15629 in log 212611).
        note_slot_live(tex);
        if (backing && backing->vk_buf.device_address && off < backing->vk_buf.size) {
            // The texture uses the buffer's memory: it keeps the buffer alive (Metal's texture.buffer is a strong
            // reference) and drops it in mtl_texture_dtor.
            tex->tbuf_backing = backing;
            tex->own_mask |= kTexOwnTbufBacking;
            tex->tbuf_vk = backing->vk_buf.buffer;
            tex->tbuf_vk_off = off;
            tex->buf_off = off;
            tex->buf_bpr = t_tbuf_backing ? t_tbuf_backing_bpr : backing->vk_buf.size;
            register_texture_buffer(tex, backing->vk_buf.device_address + off,
                                    backing->vk_buf.mapped ? static_cast<uint8_t*>(backing->vk_buf.mapped) + off : nullptr,
                                    backing->vk_buf.size - off);
        } else {
            MLR_LOGW(kTag, "Texture buffer (%s x%llu) has no backing memory (buffer %p, offset %llu)",
                     mtl_pixel_format_name(desc->pixel_format), static_cast<unsigned long long>(tex->width),
                     static_cast<void*>(backing), static_cast<unsigned long long>(off));
            if (backing) objc::release_object(backing);
        }
        return tex;
    }
    if (g_vk && g_vk->device() != VK_NULL_HANDLE) {
        VkFormat vk_fmt = texture_image_format(desc);
        bool is_depth = vk_format_is_depth(vk_fmt);
        VkImageUsageFlags u = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        // Attachment usage wherever the format can be an attachment, whatever MTLTextureUsage says: Apple GPUs often
        // render into textures created without RenderTarget (0x4), and only Metal validation rejects it (render passes
        // log such textures once per format and usage, see cb_render_encoder_impl). Until 0.1.214 it was set for every
        // format, BC ones included, which is invalid usage.
        {
            const VkFormatFeatureFlags feat = vk_format_features(vk_fmt);
            const VkFormatFeatureFlags need =
                is_depth ? VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;
            if (feat & need) {
                // Color attachments are also input attachments: framebuffer fetch (kFetchSet) reads them in the pass,
                // and which textures a fetch shader will read is not known when they are created.
                u |= is_depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
                              : (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT);
            } else if (desc->usage & 0x4) {
                static std::mutex s_mtx;
                static std::unordered_set<uint64_t> s_warned;
                std::lock_guard lock(s_mtx);
                if (s_warned.insert(desc->pixel_format).second) {
                    MLR_LOGW(kTag, "RenderTarget texture %s(%llu) %llux%llu usage=0x%llx: VkFormat %d is not a %s "
                             "attachment format on this device; created without attachment usage, passes into it are "
                             "skipped", mtl_pixel_format_name(desc->pixel_format),
                             static_cast<unsigned long long>(desc->pixel_format), static_cast<unsigned long long>(tex->width),
                             static_cast<unsigned long long>(tex->height), static_cast<unsigned long long>(desc->usage),
                             static_cast<int>(vk_fmt), is_depth ? "depth/stencil" : "color");
                }
            }
        }
        VkImageAspectFlags view_aspect = !is_depth ? VK_IMAGE_ASPECT_COLOR_BIT
                                         : (vk_fmt == VK_FORMAT_S8_UINT ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT);
        VkImageAspectFlags bar_aspect = view_aspect;
        if (vk_fmt == VK_FORMAT_D24_UNORM_S8_UINT || vk_fmt == VK_FORMAT_D32_SFLOAT_S8_UINT) {
            bar_aspect |= VK_IMAGE_ASPECT_STENCIL_BIT;
        }
        uint32_t layers = static_cast<uint32_t>(tex->array_length);
        tex->mip_skip = texture_mip_skip(desc);
        if (tex->mip_skip) {
            const auto blk = vk_format_block_info(vk_fmt);
            uint64_t bytes = 0;
            for (uint32_t m = 0; m < tex->mip_skip; ++m) {
                bytes += blk.bytes_of(tex->width >> m, tex->height >> m) * layers;
            }
            tex->mip_skip_bytes = bytes;
            g_stat_tex_cap.fetch_add(1, std::memory_order_relaxed);
            if (desc->usage & 0x4) {
                const uint64_t n = g_stat_bake_canvases.fetch_add(1, std::memory_order_relaxed) + 1;
                if (n <= 8) {
                    MLR_LOGI(kTag, "Baked textures: canvas %llux%llu made as %llux%llu (texture size limit)",
                             static_cast<unsigned long long>(tex->width), static_cast<unsigned long long>(tex->height),
                             static_cast<unsigned long long>(tex->width >> tex->mip_skip),
                             static_cast<unsigned long long>(tex->height >> tex->mip_skip));
                }
            }
            g_stat_tex_cap_bytes.fetch_add(bytes, std::memory_order_relaxed);
        }
        // MTLTextureType: 5 = Cube (arrayLength 1), 6 = CubeArray (arrayLength = cube count), 7 = 3D.
        const bool cube_type = tex->texture_type == 5 || tex->texture_type == 6;
        const bool is_cube = cube_type && tex->width == tex->height;
        // A 3D texture of depth 1 (UE4's 1x1x1 black / white volume textures, 5 in log 090608) is a VK_IMAGE_TYPE_3D
        // image of depth 1 bound at binding 3 like any 3D texture: created as 2D until 0.1.41, 3D sampling read zeros.
        // vk_img.depth stays 1, so copies / blits address it as a single-layer image (layer 0, z 0), which is valid.
        // Render targets among them (usage 0x5, log 093000) get the 2D_ARRAY_COMPATIBLE path of 3D render targets
        // below; mipmapped ones keep the 2D path (2D views of a 3D image need one mip).
        const bool vol1 = tex->texture_type == 7 && tex->depth <= 1 && tex->mipmap_level_count <= 1 &&
                          !is_depth && tex->sample_count <= 1;
        const bool is_3d = tex->texture_type == 7 && (tex->depth > 1 || vol1);
        if (cube_type) layers = std::max(layers, 1u) * 6u;
        if (tex->texture_type == 7 && !is_3d) {
            MLR_LOGW(kTag, "3D texture with depth 1 (%llux%llu fmt=%llu mips=%llu usage=0x%llx) created as 2D; 3D sampling "
                     "will miss it", static_cast<unsigned long long>(tex->width),
                     static_cast<unsigned long long>(tex->height), static_cast<unsigned long long>(tex->mtl_pixel_format),
                     static_cast<unsigned long long>(tex->mipmap_level_count),
                     static_cast<unsigned long long>(desc->usage));
        }
        // MTLTextureUsageShaderWrite (0x2): also usable as a storage image from shaders
        // (2D/2D-array -> binding 2, 3D -> binding 5).
        // sRGB color images: MUTABLE_FORMAT so UNORM views (newTextureViewWithPixelFormat:) work, and
        // shader writes go through a UNORM storage view (sRGB formats have no STORAGE_IMAGE support), which
        // needs EXTENDED_USAGE on the image and STORAGE-less usage on every sRGB view.
        const VkFormat unorm_fmt = srgb_to_unorm(vk_fmt);
        const bool srgb = unorm_fmt != vk_fmt && !is_depth;
        const VkFormat storage_fmt = srgb ? unorm_fmt : vk_fmt;
        // 0x2 ShaderWrite, 0x20 ShaderAtomic (image atomics also go through the storage descriptor).
        bool want_storage = (desc->usage & 0x22) && !is_depth && tex->sample_count <= 1 &&
                            format_supports_storage(storage_fmt);
        // A square 2D-array texture of 6n layers can be viewed as Cube / CubeArray too (newTextureViewWithPixelFormat:
        // textureType:levels:slices:, the Direct3D way to make a cube map of an array): the same image flag.
        tex->cube_compat = is_cube || (tex->texture_type == 3 && tex->width == tex->height && layers >= 6 &&
                                       layers % 6 == 0 && tex->sample_count <= 1);
        VkImageCreateFlags img_flags = tex->cube_compat ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0u;
        // 3D render targets (MTLTextureUsageRenderTarget: UE4's translucency lighting volumes, the color grading LUT):
        // 2D / 2D-array views of the depth slices are attachments (render_target_view). Until 0.1.40 passes into them
        // were skipped ("Render pass into 3D texture ... skipped").
        if (is_3d && (desc->usage & 0x4) && (u & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) {
            img_flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
            tex->rt_slices_3d = true;
        }
        // Both members of an sRGB / UNORM pair: Metal views between them without MTLTextureUsagePixelFormatView. Until
        // 0.1.214 only sRGB images were MUTABLE_FORMAT, so an sRGB view of a UNORM image kept the image format and
        // was read without sRGB decoding ("Texture view format 43 differs from image format 37" in log 212611). The
        // two-entry format list (create_image) keeps UBWC on Turnip. A shader-writable UNORM image needs no
        // EXTENDED_USAGE: its own format supports storage, and its sRGB views drop STORAGE (view_usage_for).
        if (srgb || (!is_depth && srgb_twin(vk_fmt) != vk_fmt)) {
            img_flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
            tex->mutable_srgb = true;
        }
        // R8Unorm / RG8Unorm viewed as their sRGB formats: Unreal makes the pages of virtual textures as R8Unorm without a
        // usage and reads them through an R8Unorm_sRGB view (544x136, 544x1768 in logs of two games up to 0.5.38). The view
        // kept the image's format, so greyscale colours were read without the sRGB decode, too bright. Only for textures
        // that are not declared as render targets or written by shaders: older Adrenos compress single-format 8-bit
        // images, and a second format would end that for masks and the like.
        VkFormat narrow_srgb = VK_FORMAT_UNDEFINED;
        if ((desc->usage & 0x26) == 0 && !t_tbuf_backing) {
            narrow_srgb = desc->pixel_format == 10   ? VK_FORMAT_R8_SRGB
                          : desc->pixel_format == 30 ? VK_FORMAT_R8G8_SRGB
                                                     : VK_FORMAT_UNDEFINED;
            // The view takes over the image's usage, so the format has to allow all of it.
            const VkFormatFeatureFlags need =
                VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                ((u & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) ? VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT : 0u);
            if ((vk_format_features(narrow_srgb) & need) != need) narrow_srgb = VK_FORMAT_UNDEFINED;
        }
        if (narrow_srgb != VK_FORMAT_UNDEFINED) {
            img_flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
            tex->mutable_srgb = true;
        }
        // 0x10 PixelFormatView: views may reinterpret the texels in another format of the same size class.
        const bool reinterpret = (desc->usage & 0x10) && !is_depth && !vk::reinterpret_view_formats(vk_fmt).empty();
        if (reinterpret) {
            img_flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
            tex->mutable_any = true;
            static std::atomic<uint32_t> s_reint{0};
            const uint32_t n = s_reint.fetch_add(1, std::memory_order_relaxed);
            if (n < 8 || (n & (n - 1)) == 0) {  // first 8, then powers of two: how many such images exist
                MLR_LOGI(kTag, "PixelFormatView texture #%u: %s %llux%llu usage=0x%llx -> MUTABLE_FORMAT (size-class list)",
                         n + 1, mtl_pixel_format_name(desc->pixel_format), static_cast<unsigned long long>(tex->width),
                         static_cast<unsigned long long>(tex->height), static_cast<unsigned long long>(desc->usage));
            }
        }
        if (want_storage) {
            u |= VK_IMAGE_USAGE_STORAGE_BIT;
            if (storage_fmt != vk_fmt) img_flags |= VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
        }
        // 64-bit texture atomics (metal_shaders.hpp kR64Binding): Metal reads an RG32Uint texture as ulong for
        // atomic_max / atomic_min (UE5's Nanite visibility buffer), so every RG32Uint / RG32Sint storage texture also
        // gets an R64_UINT view (the same 8 bytes a texel); the image lists that format (MUTABLE_FORMAT).
        const bool want_r64 = want_storage && !is_3d && !t_tbuf_backing && ensure_bindless_infra() && g_r64_on &&
                              (vk_fmt == VK_FORMAT_R32G32_UINT || vk_fmt == VK_FORMAT_R32G32_SINT);
        if (want_r64) img_flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        tex->vk_usage = u;
        const uint32_t samples = ms_image_samples(vk_fmt, u, img_flags, tex->sample_count);
        if (tex->sample_count > 1) {
            static std::atomic<uint32_t> s_msaa{0};
            if (s_msaa.fetch_add(1, std::memory_order_relaxed) < 12) {
                MLR_LOGI(kTag, "Multisampled texture id=0x%llx %s %llux%llu usage=0x%llx: %llu samples asked, %u made",
                         static_cast<unsigned long long>(tex->gpu_id), mtl_pixel_format_name(desc->pixel_format),
                         static_cast<unsigned long long>(tex->width), static_cast<unsigned long long>(tex->height),
                         static_cast<unsigned long long>(desc->usage), static_cast<unsigned long long>(tex->sample_count), samples);
            }
        }
        const VkImageUsageFlags own_view_usage = view_usage_for(tex, vk_fmt);
        // From -[MTLHeap newTexture...]: placed in the heap's memory (heapmem).
        const vk::MemoryPlacer placer{&heapmem::place, &heapmem::cancel, const_cast<void*>(heapmem::t_heap),
                                      &heapmem::wants_sparse};
        // Otherwise a streamed-in texture (read-only usage, not depth, not memoryless) goes into the texture memory
        // pool (texmem, P10); create_image keeps its own allocation for what the pool does not take.
        const vk::MemoryPlacer pool{&texmem::place, &texmem::cancel, nullptr};
        // With the GPU allocator (phase 3 M1) every texture outside a heap gets a range of its blocks instead.
        const bool pooled = !heapmem::t_heap && !g_vk->suballocation_enabled() &&
                            texmem::g_on.load(std::memory_order_relaxed) && desc->usage != 0 &&
                            (desc->usage & 0x26) == 0 && !is_depth && ((desc->resource_options >> 4) & 0xF) != 3;
        // A 2D texture over a buffer: a linear image over the buffer's own memory where the device allows it.
        MlrMTLBuffer* const alias_buf = t_tbuf_backing;
        bool aliased = false;
        if (alias_buf && g_linear_alias.load(std::memory_order_relaxed) && tex->texture_type == 2 && !is_3d &&
            !cube_type && !is_depth && tex->mipmap_level_count == 1 && tex->array_length == 1 &&
            tex->sample_count <= 1 && !heapmem::t_heap) {
            const char* why = nullptr;
            // Attachment usage only where linear tiling allows it with the rest (Metal renders into such textures rarely).
            for (const VkImageUsageFlags try_u :
                 {u, static_cast<VkImageUsageFlags>(u & ~(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                                          VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT))}) {
                if (g_vk->create_linear_alias_image(alias_buf->vk_buf, t_tbuf_backing_off, t_tbuf_backing_bpr,
                                                    static_cast<uint32_t>(tex->width),
                                                    static_cast<uint32_t>(tex->height), vk_fmt, try_u, view_aspect,
                                                    img_flags, own_view_usage & try_u, reinterpret, tex->vk_img, why)) {
                    u = try_u;
                    tex->vk_usage = u;
                    aliased = true;
                    break;
                }
                if (try_u == u && !(u & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) break;
            }
            static std::atomic<uint32_t> s_alias_log{0};
            if (s_alias_log.fetch_add(1, std::memory_order_relaxed) < 40) {
                if (aliased) {
                    MLR_LOGI(kTag, "MTLBuffer(len=%llu) newTextureWithDescriptor: %s %llux%llu at +0x%llx bytesPerRow=%llu "
                             "usage=0x%llx -> linear image over the buffer's memory%s",
                             static_cast<unsigned long long>(alias_buf->vk_buf.size), mtl_pixel_format_name(desc->pixel_format),
                             static_cast<unsigned long long>(tex->width), static_cast<unsigned long long>(tex->height),
                             static_cast<unsigned long long>(t_tbuf_backing_off),
                             static_cast<unsigned long long>(t_tbuf_backing_bpr), static_cast<unsigned long long>(desc->usage),
                             (u & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) ? "" : " (no attachment usage)");
                } else {
                    MLR_LOGW(kTag, "MTLBuffer(len=%llu) newTextureWithDescriptor: %s %llux%llu at +0x%llx bytesPerRow=%llu "
                             "usage=0x%llx: NOT aliased (%s): an image of its own, later buffer writes are not seen",
                             static_cast<unsigned long long>(alias_buf->vk_buf.size), mtl_pixel_format_name(desc->pixel_format),
                             static_cast<unsigned long long>(tex->width), static_cast<unsigned long long>(tex->height),
                             static_cast<unsigned long long>(t_tbuf_backing_off),
                             static_cast<unsigned long long>(t_tbuf_backing_bpr), static_cast<unsigned long long>(desc->usage),
                             why ? why : "?");
                }
            }
        } else if (alias_buf) {
            static std::atomic<uint32_t> s_noalias_log{0};
            if (s_noalias_log.fetch_add(1, std::memory_order_relaxed) < 40) {
                MLR_LOGW(kTag, "MTLBuffer(len=%llu) newTextureWithDescriptor: type=%llu %s %llux%llu mips=%llu layers=%llu "
                         "at +0x%llx: NOT aliased (%s): an image of its own, later buffer writes are not seen",
                         static_cast<unsigned long long>(alias_buf->vk_buf.size),
                         static_cast<unsigned long long>(tex->texture_type), mtl_pixel_format_name(desc->pixel_format),
                         static_cast<unsigned long long>(tex->width), static_cast<unsigned long long>(tex->height),
                         static_cast<unsigned long long>(tex->mipmap_level_count),
                         static_cast<unsigned long long>(tex->array_length),
                         static_cast<unsigned long long>(t_tbuf_backing_off),
                         !g_linear_alias.load(std::memory_order_relaxed) ? "marker machlator_no_linear_alias"
                                                                         : "only single-level 2D colour textures are");
            }
        }
        if (aliased) {
            tex->tbuf_backing = alias_buf;  // Metal's texture.buffer: a strong reference, dropped in mtl_texture_dtor
            objc::retain_object(alias_buf);
            tex->own_mask |= kTexOwnTbufBacking;
            tex->buf_off = t_tbuf_backing_off;
            tex->buf_bpr = t_tbuf_backing_bpr;
        }
        const auto create = [&] {
            return g_vk->create_image(
                static_cast<uint32_t>(tex->width >> tex->mip_skip),
                static_cast<uint32_t>(tex->height >> tex->mip_skip),
                static_cast<uint32_t>(tex->mipmap_level_count - tex->mip_skip),
                layers,
                vk_fmt,
                u,
                view_aspect,
                tex->vk_img,
                is_3d ? static_cast<uint32_t>(tex->depth) : 1u,
                img_flags,
                own_view_usage,
                reinterpret,
                heapmem::t_heap ? &placer : pooled ? &pool : nullptr,
                vol1,
                want_r64 ? VK_FORMAT_R64_UINT : narrow_srgb,
                samples,
                /*reuse_memory=*/true);
        };
        const uint64_t about = tex->width * tex->height * std::max<uint64_t>(1, tex->depth) * layers * 4;
        // Formats the device cannot hold keep the object without an image, as before (logged by create_image).
        if (!aliased && !create() && vk_format_features(vk_fmt) != 0 && !retry_after_freeing("texture", about, create)) {
            objc::release_object(tex);
            return nullptr;
        }
        if (tex->vk_img.image != VK_NULL_HANDLE) {
            const uint32_t list_kind = reinterpret ? 2u : (img_flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) ? 1u : 0u;
            log_image_compression(tex->vk_img.image, vk_fmt, u, view_aspect, desc->pixel_format, list_kind,
                                  static_cast<uint32_t>(tex->width), static_cast<uint32_t>(tex->height));
            tex->img_3d = is_3d;
            // An A8Unorm volume stored as R8 (Unity's 4x4x16 dither mask) is read through a swizzled view, as 2D ones are:
            // up to 0.5.95 its alpha read as 1. Not one a pass draws into: attachment views have no swizzle.
            if (is_3d && desc->pixel_format == 1 && vk_fmt == VK_FORMAT_R8_UNORM && !(desc->usage & 0x4)) {
                if (VkImageView alpha = create_2d_array_view(tex->vk_img.image, vk_fmt, view_aspect, tex->vk_img.mip_levels, 1,
                                                             0, 0, VK_IMAGE_VIEW_TYPE_3D, own_view_usage, true)) {
                    vkDestroyImageView(g_vk->device(), tex->vk_img.view, nullptr);
                    tex->vk_img.view = alpha;
                }
            }
            tex->array_view = is_3d ? VK_NULL_HANDLE
                                    : create_2d_array_view(tex->vk_img.image, vk_fmt, view_aspect,
                                                           tex->vk_img.mip_levels, tex->vk_img.array_layers, 0, 0,
                                                           VK_IMAGE_VIEW_TYPE_2D_ARRAY, own_view_usage,
                                                           desc->pixel_format == 1 /* A8Unorm */);
            if (is_cube) {
                tex->cube_view = create_2d_array_view(tex->vk_img.image, vk_fmt, view_aspect, tex->vk_img.mip_levels,
                                                      tex->vk_img.array_layers, 0, 0, VK_IMAGE_VIEW_TYPE_CUBE_ARRAY,
                                                      own_view_usage, desc->pixel_format == 1);
                if (tex->cube_view == VK_NULL_HANDLE) {
                    MLR_LOGW(kTag, "Cube-array view creation failed (fmt=%d %ux%u layers=%u); cube sampling unbound",
                             static_cast<int>(vk_fmt), tex->vk_img.width, tex->vk_img.height, tex->vk_img.array_layers);
                }
            }
            if (want_storage) {
                tex->storage_view = is_3d
                    ? create_2d_array_view(tex->vk_img.image, storage_fmt, view_aspect, 1, 1, 0, 0, VK_IMAGE_VIEW_TYPE_3D)
                    : create_2d_array_view(tex->vk_img.image, storage_fmt, view_aspect, 1, tex->vk_img.array_layers);
                tex->storage = tex->storage_view != VK_NULL_HANDLE;
            }
            if (want_r64 && tex->storage) {
                tex->r64_view = create_2d_array_view(tex->vk_img.image, VK_FORMAT_R64_UINT, view_aspect, 1,
                                                     tex->vk_img.array_layers, 0, 0, VK_IMAGE_VIEW_TYPE_2D_ARRAY,
                                                     VK_IMAGE_USAGE_STORAGE_BIT);
                static std::atomic<uint32_t> s_r64_logs{0};
                if (s_r64_logs.fetch_add(1, std::memory_order_relaxed) < 16) {
                    MLR_LOGI(kTag, "64-bit atomic view: texture id=0x%llx %s %ux%u layers=%u usage 0x%llx -> R64_UINT view %s "
                             "(binding %u)", static_cast<unsigned long long>(tex->gpu_id),
                             mtl_pixel_format_name(desc->pixel_format), tex->vk_img.width, tex->vk_img.height,
                             tex->vk_img.array_layers, static_cast<unsigned long long>(desc->usage),
                             tex->r64_view ? "made" : "FAILED", kR64Binding);
                }
            }
            const VkImageLayout home = tex_home_layout(tex);
            VkBuffer zeroed_through = VK_NULL_HANDLE;
            {
                // Recorded into the init batch: submitted (without waiting) before the next commit. The texture is not
                // published yet: the init batch's own lock is all it needs (g_vk_cmd_mtx exclusively until 2026-11-30).
                LegacyExclusive legacy(kExTexCreate);
                std::lock_guard init_lock(g_init_mtx);
                // A range of the GPU allocator may hold a destroyed resource's data: zeroed first, as fresh device
                // memory is (P10 did the same on give-back; P6's garbage came from reused memory that was not).
                // The image's transition out of UNDEFINED is recorded behind the init batch's barrier.
                VkBuffer whole = VK_NULL_HANDLE;
                VkDeviceSize zoff = 0, zsize = 0;
                if (tex->vk_img.suballoc != 0 && g_vk->suballoc_range(tex->vk_img.suballoc, whole, zoff, zsize)) {
                    init_zero_locked(whole, zoff, zsize, zsize);
                    g_stat_tex_gpu_zeroed.fetch_add(1, std::memory_order_relaxed);
                    g_stat_tex_gpu_zeroed_bytes.fetch_add(zsize, std::memory_order_relaxed);
                } else if (tex->vk_img.to_zero != VK_NULL_HANDLE) {  // the memory of a released texture (MACHLATOR_KEEP_MEMORY)
                    zeroed_through = std::exchange(tex->vk_img.to_zero, VkBuffer(VK_NULL_HANDLE));
                    init_zero_locked(zeroed_through, 0, VK_WHOLE_SIZE, tex->vk_img.alloc_bytes);
                    g_stat_tex_gpu_zeroed.fetch_add(1, std::memory_order_relaxed);
                    g_stat_tex_gpu_zeroed_bytes.fetch_add(tex->vk_img.alloc_bytes, std::memory_order_relaxed);
                }
                // machlator_clear_new_cubes (A/B, 0.1.69): colour cube textures get defined (zero) contents.
                bool clear = false;
                if (!aliased && (g_clear_new_textures || (g_clear_new_cubes && is_cube)) && !is_depth &&
                    bar_aspect == VK_IMAGE_ASPECT_COLOR_BIT) {
                    clear = !vk_format_block_info(vk_fmt).block();  // no vkCmdClearColorImage for block-compressed formats
                }
                // An image over a buffer's bytes leaves PREINITIALIZED: its texels are kept.
                init_image_create_locked(tex->vk_img.image, bar_aspect, tex->vk_img.mip_levels,
                                         tex->vk_img.array_layers, home, clear,
                                         aliased ? VK_IMAGE_LAYOUT_PREINITIALIZED : VK_IMAGE_LAYOUT_UNDEFINED);
                if (clear) g_stat_cleared_cubes.fetch_add(1, std::memory_order_relaxed);
            }
            if (zeroed_through != VK_NULL_HANDLE) {  // goes once the init batch is through
                DeferredRelease d;
                d.ticket = make_retire_ticket();
                d.buf.buffer = zeroed_through;
                std::lock_guard lock(g_release_mtx);
                g_releases.push_back(std::move(d));
            }
            tex->vk_img.current_layout = home;
            image_owner_create(tex, {tex->vk_img.view, tex->array_view, tex->cube_view, tex->storage_view, tex->r64_view});
            note_slot_live(tex);
            if (tex->storage && !is_3d) frame_probe::watch_add(tex);
            if (is_3d) {
                register_bindless_texture_id(tex->gpu_id, tex->vk_img.view, home, tex->storage_view, 3);
            } else {
                register_bindless_texture_id(tex->gpu_id, tex->array_view ? tex->array_view : tex->vk_img.view,
                                             home, tex->storage_view);
                if (tex->r64_view) register_bindless_r64_view(tex->gpu_id, tex->r64_view);
                if (tex->array_view && samples == 1) {  // comparing samplers read no multisampled textures
                    register_bindless_depth_texture_id(tex->gpu_id, tex->array_view, vk_fmt, view_aspect, home);
                }
                if (tex->cube_view) register_bindless_texture_id(tex->gpu_id, tex->cube_view, home, VK_NULL_HANDLE, 4);
            }
            // 3D textures have a budget of their own (0.2.17): Frostpunk 2's colour-grading LUT (32^3, made after the
            // first dozen 3D / cube textures) never reached the log, so which usage / storage view it got was unknown.
            static std::atomic<uint32_t> s_3d_logs{0};
            if (is_3d && s_3d_logs.fetch_add(1, std::memory_order_relaxed) < 64) {
                MLR_LOGI(kTag, "3D texture id=0x%llx %ux%ux%u mips=%u %s (VkFormat %d) usage 0x%llx: storage view %s, "
                         "render-target slices %s",
                         static_cast<unsigned long long>(tex->gpu_id), tex->vk_img.width, tex->vk_img.height,
                         tex->vk_img.depth, tex->vk_img.mip_levels, mtl_pixel_format_name(desc->pixel_format),
                         static_cast<int>(vk_fmt), static_cast<unsigned long long>(desc->usage),
                         tex->storage_view ? "yes" : ((desc->usage & 0x22) ? "NO (format)" : "no"),
                         tex->rt_slices_3d ? "yes" : ((desc->usage & 0x4) ? "NO" : "no"));
            }
            static std::atomic<uint32_t> s_special_logs{0};
            if ((is_3d || cube_type) && s_special_logs.fetch_add(1, std::memory_order_relaxed) < 12) {
                MLR_LOGI(kTag, "Texture id=0x%llx type=%llu %ux%ux%u layers=%u mips=%u fmt=%d -> binding %u%s",
                         static_cast<unsigned long long>(tex->gpu_id), static_cast<unsigned long long>(tex->texture_type),
                         tex->vk_img.width, tex->vk_img.height, tex->vk_img.depth, tex->vk_img.array_layers,
                         tex->vk_img.mip_levels, static_cast<int>(vk_fmt), is_3d ? 3u : 0u,
                         tex->cube_view ? " + 4 (cube)" : "");
            }
            {
                // Virtual-texture check (0.1.78): textures whose sides fit UE's tile pools (tile + border = 136 / 132)
                // or are a power of two page table with uint texels, as created.
                const auto vt_side = [](uint32_t s) { return s >= 132 && (s % 136 == 0 || s % 132 == 0); };
                if (vt_side(tex->vk_img.width) && vt_side(tex->vk_img.height)) {
                    static std::atomic<uint32_t> s_vt_logs{0};
                    if (s_vt_logs.fetch_add(1, std::memory_order_relaxed) < 20) {
                        MLR_LOGI(kTag, "VT pool candidate: id=0x%llx %ux%u layers=%u mips=%u fmt=%d (MTL %llu) usage 0x%llx "
                                 "options 0x%llx", static_cast<unsigned long long>(tex->gpu_id), tex->vk_img.width,
                                 tex->vk_img.height, tex->vk_img.array_layers, tex->vk_img.mip_levels,
                                 static_cast<int>(vk_fmt), static_cast<unsigned long long>(tex->mtl_pixel_format),
                                 static_cast<unsigned long long>(tex->usage),
                                 static_cast<unsigned long long>(tex->resource_options));
                    }
                }
            }
            if (cube_type && tex->vk_img.width > 1) {
                tex->cube_traced = true;
                cube_trace::reset(reinterpret_cast<const void*>(tex->vk_img.image));
                cube_trace::cover_init(reinterpret_cast<const void*>(tex->vk_img.image), tex->vk_img.array_layers);
                if (cube_trace::take_line()) {
                    MLR_LOGI(kTag, "CubeTrace new id=0x%llx img=%p type=%llu %ux%u layers=%u (%u cubes) mips=%u fmt=%d "
                             "usage=0x%llx storage=%llu heap=%d home=%d",
                             static_cast<unsigned long long>(tex->gpu_id), reinterpret_cast<void*>(tex->vk_img.image),
                             static_cast<unsigned long long>(tex->texture_type), tex->vk_img.width, tex->vk_img.height,
                             tex->vk_img.array_layers, tex->vk_img.array_layers / 6, tex->vk_img.mip_levels,
                             static_cast<int>(vk_fmt), static_cast<unsigned long long>(desc->usage),
                             static_cast<unsigned long long>((desc->resource_options >> 4) & 0xF),
                             heapmem::t_heap ? 1 : 0, static_cast<int>(home));
                }
            }
        }
    }
    return tex;
}

// A view's size is that of its first mip (Metal), not of the parent image.
uint64_t tex_width(MlrMTLTexture* t, objc::SEL) {
    if (t && t->mip_skip && t->vk_img.width) return static_cast<uint64_t>(t->vk_img.width) << t->mip_skip;
    return t ? std::max<uint64_t>(1, (t->vk_img.width ? t->vk_img.width : t->width) >> t->view_base_mip) : 0;
}
uint64_t tex_height(MlrMTLTexture* t, objc::SEL) {
    if (t && t->mip_skip && t->vk_img.height) return static_cast<uint64_t>(t->vk_img.height) << t->mip_skip;
    return t ? std::max<uint64_t>(1, (t->vk_img.height ? t->vk_img.height : t->height) >> t->view_base_mip) : 0;
}
uint64_t tex_depth(MlrMTLTexture* t, objc::SEL) {
    if (!t) return 1;
    return t->vk_img.depth > 1 ? std::max<uint64_t>(1, t->vk_img.depth >> t->view_base_mip) : t->depth;
}
// Mip levels / image layers a texture spans: a view's own range, else the whole image (the image's levels, without the
// ones mip_skip leaves out).
uint32_t tex_level_span(const MlrMTLTexture* t) {
    if (t->view_levels) return t->view_levels;
    const uint32_t n = t->vk_img.image != VK_NULL_HANDLE ? t->vk_img.mip_levels : static_cast<uint32_t>(t->mipmap_level_count);
    return std::max(1u, n);
}
uint32_t tex_layer_span(const MlrMTLTexture* t) {
    if (t->vk_img.depth > 1) return 1;
    if (t->view_layers) return t->view_layers;
    return std::max(1u, t->vk_img.image != VK_NULL_HANDLE ? t->vk_img.array_layers : static_cast<uint32_t>(t->array_length));
}
uint64_t tex_mipmap_level_count(MlrMTLTexture* t, objc::SEL) {
    return t ? (t->view_levels ? t->view_levels + t->mip_skip : t->mipmap_level_count) : 1;
}
uint64_t tex_array_length(MlrMTLTexture* t, objc::SEL) {
    if (!t) return 1;
    if (!t->view_layers) return t->array_length;
    switch (t->texture_type) {
        case 1: case 3: case 8: return t->view_layers;                     // 1D / 2D / 2D multisample arrays
        case 6: return std::max(1u, t->view_layers / 6);                   // cube array: cubes
        default: return 1;                                                 // 1D, 2D, cube, 3D
    }
}
uint64_t tex_pixel_format(MlrMTLTexture* t, objc::SEL) { return t ? t->mtl_pixel_format : 0; }
// -[MTLResource allocatedSize]: the image's VkMemoryRequirements size (a view reports its image's). Until 0.1.214 it was
// width * height * depth * 4 whatever the format, mip levels and layers. Texture buffers report the bytes they span
// in their buffer; an image without an allocation of its own (swapchain) the packed size of its levels.
// A texture made without its largest levels (texture_mip_skip) answers with them, as it would be on a Mac: a game that
// streams textures keeps its budget with these sizes. With the size of the small image its budget never filled, so it
// brought every texture back to its full size again and again; No Man's Sky bakes its procedural textures anew each time
// (log 0.5.15 214745: 2.9 times the 2048x4096 passes of the run without the limit, frames of 0.5-2 s while loading).
uint64_t tex_allocated_size(MlrMTLTexture* t, objc::SEL) {
    if (!t) return 0;
    if (t->vk_img.image == VK_NULL_HANDLE) {
        return t->tbuf_bpp ? std::min<uint64_t>(t->tbuf_bytes, t->width * t->tbuf_bpp) : 0;
    }
    if (t->vk_img.alloc_bytes) return t->vk_img.alloc_bytes + t->mip_skip_bytes;
    const auto blk = vk_format_block_info(t->vk_img.format);
    uint64_t bytes = 0;
    for (uint32_t m = 0; m < std::max(1u, t->vk_img.mip_levels); ++m) {
        const uint64_t w = std::max(1u, t->vk_img.width >> m), h = std::max(1u, t->vk_img.height >> m);
        const uint64_t d = std::max(1u, t->vk_img.depth >> m);
        bytes += blk.bytes_of(w, h) * d;
    }
    return bytes * std::max(1u, t->vk_img.array_layers) + t->mip_skip_bytes;
}
// --- CPU copies of Shared textures (getBytes:, 0.2.14) ---------------------------------------------------------------
// A Shared / Managed MTLTexture is readable by the CPU (-getBytes:...); its Vulkan twin is an optimal-tiling image that
// is not. Until 0.2.13 getBytes: of an image left the caller's memory unchanged: Palworld (UE5) copies its HZB occlusion
// results (512x512 BGRA8) into a Shared texture every frame and reads them back with getBytes:, so it read zeros and
// treated nearly everything it tested as occluded (the player and distant scenery missing; with
// r.AllowOcclusionQueries=0 they were there). Now every blit copy into level 0 / layer 0 of such a texture also copies
// the written region into a host buffer of the texture's own (cpu_shadow), in the same command buffer; getBytes: reads
// that buffer, after waiting for the last committed copy into it (0.2.15, host_read_*: UE reads without waiting for
// the command buffer, which a Mac's GPU has long finished by then; ours runs a frame behind). What reaches the
// texture other ways (render passes, compute writes, uploads) is not in the copy: getBytes: then asks the GPU.
// 0.3.71: the copy is made at the texture's first getBytes: and filled then with the whole of level 0 read back from
// the GPU; until 0.3.70 it was made at the first blit copy into ANY Shared / Managed texture, read or not. Hollow
// Knight Silksong (Unity) copies its 2360x1080 frame into three Shared textures 4-7 times a frame for its full-screen
// effects and never calls getBytes:: every one of those copies was followed by 10 MB written to a host buffer nothing
// read, 45-66 MB a frame (log 0.3.69 183918: CmdCopyImageToBuffer 6.7 a frame = CmdCopyImage 6.7, 0 getBytes:).
std::mutex g_cpu_shadow_mtx;  // a leaf: creation of cpu_shadow
// 0.6.4: a copy over the whole level makes an old CPU copy current again, and passes into small textures fill it
// (metal_runtime_cpu_copy.hpp says what it cost to be old for good).
std::atomic<uint64_t> g_stat_cpu_shadow_copies{0}, g_stat_get_bytes_ok{0}, g_stat_get_bytes_miss{0}, g_stat_get_bytes_gpu{0};
MlrMTLBuffer* tex_cpu_shadow(MlrMTLTexture* t) {
    if (!t || t->is_swapchain_image || t->vk_img.image == VK_NULL_HANDLE || t->view_base_mip || t->view_base_layer ||
        t->view_levels || t->view_layers || t->img_3d || t->heap_twin) {
        return nullptr;
    }
    if (((t->resource_options >> 4) & 0xF) > 1) return nullptr;  // Private / Memoryless: no CPU access in Metal either
    const VkFormat f = t->vk_img.format;
    if (vk_format_is_depth(f)) return nullptr;
    const auto blk = vk_format_block_info(f);
    if (blk.block()) return nullptr;
    const uint32_t bb = blk.bytes;
    std::lock_guard lock(g_cpu_shadow_mtx);
    if (t->cpu_shadow) return t->cpu_shadow;
    const uint64_t bytes = static_cast<uint64_t>(t->vk_img.width) * t->vk_img.height * bb;
    if (bytes == 0 || bytes > (64ull << 20)) return nullptr;
    auto* b = new_mtl_buffer(t->device ? t->device : g_default_device, bytes, 0, 0, /*for_game=*/false);
    if (!b || !b->vk_buf.mapped || b->vk_buf.buffer == VK_NULL_HANDLE) {
        if (b) objc::release_object(b);
        return nullptr;
    }
    t->cpu_shadow_bpp = bb;
    t->cpu_shadow = b;
    static std::atomic<uint32_t> s_log{0};
    if (s_log.fetch_add(1, std::memory_order_relaxed) < 16) {
        MLR_LOGI(kTag, "CPU copy for getBytes: of %s texture id=0x%llx %s %ux%u (%llu KiB), made at its first getBytes:: "
                 "from now on blit copies into it also fill a host buffer", ((t->resource_options >> 4) & 0xF) == 0 ? "Shared" : "Managed",
                 static_cast<unsigned long long>(t->gpu_id), mtl_pixel_format_name(t->mtl_pixel_format),
                 t->vk_img.width, t->vk_img.height, static_cast<unsigned long long>(bytes >> 10));
    }
    return b;
}
// The texture's CPU copy when the game has read the texture with getBytes: before, nullptr otherwise (never makes
// one): what a blit copy into the texture fills.
MlrMTLBuffer* tex_cpu_shadow_wanted(MlrMTLTexture* t) {
    if (!t) return nullptr;
    std::lock_guard lock(g_cpu_shadow_mtx);
    return t->cpu_shadow;
}
void* adopt_cb_transient(MlrMTLCommandBuffer* cb, objc::ObjcObject* obj, bool returned_to_game);  // metal_runtime_submit_completion.inl
// The end of a pass into level 0 of `t` (cpu_copy::pass_fills): the level goes into the CPU copy as well. `cb`'s recording
// lock held, no render pass open.
void tex_cpu_copy_fill_locked(MlrMTLCommandBuffer* cb, MlrMTLTexture* t) {
    MlrMTLBuffer* const copy = tex_cpu_shadow_wanted(t);
    if (!copy || !cb || cb->committed || cb->cmd == VK_NULL_HANDLE) return;
    auto& im = t->vk_img;
    const VkImageAspectFlags aspect = vk_attachment_aspect(im.format);
    const VkImageLayout home = tex_home_layout(t);
    cmd_transition_image(cb->cmd, im.image, aspect, im.mip_levels, im.array_layers, layout_now(im), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy rc{};
    rc.imageSubresource = {aspect, 0, 0, 1};
    rc.imageExtent = {im.width, im.height, 1};
    vkCmdCopyImageToBuffer(cb->cmd, im.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, copy->vk_buf.buffer, 1, &rc);
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cb->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    cmd_transition_image(cb->cmd, im.image, aspect, im.mip_levels, im.array_layers, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, home);
    set_layout(im, home);
    g_stat_layout_site[kLaySiteReadback].fetch_add(2, std::memory_order_relaxed);
    if (std::find(cb->host_read_writes.begin(), cb->host_read_writes.end(), copy) == cb->host_read_writes.end()) {
        objc::retain_object(copy);  // alive until the GPU has written it
        adopt_cb_transient(cb, copy, /*returned_to_game=*/false);
    }
    host_read_note_write(cb, copy);
    tex_cpu_copy_whole(t);
    g_stat_cpu_shadow_copies.fetch_add(1, std::memory_order_relaxed);
}
// getBytes: where no CPU copy has the texels (0.3.8; until then the caller's memory stayed unchanged): the region is copied
// into a host buffer by a command buffer of its own, after everything committed so far, and the call waits for it. False:
// it could not be made.
bool tex_read_back(MlrMTLTexture* t, void* out, uint64_t bpr, const MTLRegion& r, uint64_t level, uint64_t slice,
                   uint64_t bpi = 0) {
    if (!t || !out || t->vk_img.image == VK_NULL_HANDLE || t->is_swapchain_image || t->sample_count > 1) return false;
    if (level < t->mip_skip) return false;  // the image goes without this level (texture_mip_skip)
    const auto blk = vk_format_block_info(t->vk_img.format);
    if (r.size.width == 0 || r.size.height == 0) return false;
    const uint64_t row = blk.row_bytes(r.size.width), rows = blk.down(r.size.height);
    const uint64_t depth = std::max<uint64_t>(1, r.size.depth), bytes = row * rows * depth;
    if (bytes > (256ull << 20)) return false;
    static std::mutex s_mtx;  // one queue for all of them
    std::lock_guard lock(s_mtx);
    static void* s_queue = dev_new_command_queue(t->device ? t->device : g_default_device, nullptr);
    auto* b = new_mtl_buffer(t->device ? t->device : g_default_device, bytes, 0, 0, /*for_game=*/false);
    if (!s_queue || !b || !b->vk_buf.mapped) {
        if (b) objc::release_object(b);
        return false;
    }
    bool ok = false;
    {
        objc::AutoreleasePoolScope pool;
        auto send = [](void* o, const char* sel) { return objc::mlr_objc_msgSend(o, objc::register_selector(sel)); };
        void* cb = send(s_queue, "commandBuffer");
        void* be = cb ? send(cb, "blitCommandEncoder") : nullptr;
        if (be) {
            reinterpret_cast<void (*)(void*, objc::SEL, MlrMTLTexture*, uint64_t, uint64_t, MTLOrigin, MTLSize, MlrMTLBuffer*,
                                      uint64_t, uint64_t, uint64_t)>(objc::mlr_objc_msgSend)(
                be, objc::register_selector("copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toBuffer:"
                                            "destinationOffset:destinationBytesPerRow:destinationBytesPerImage:"),
                t, slice, level, r.origin, MTLSize{r.size.width, r.size.height, depth}, b, 0, row, row * rows);
            send(be, "endEncoding");
            send(cb, "commit");
            send(cb, "waitUntilCompleted");
            ok = true;
        }
    }
    if (ok) {
        const uint64_t pitch = bpr ? bpr : row;
        const uint64_t image = bpi ? bpi : pitch * rows;
        const auto* src = static_cast<const uint8_t*>(b->vk_buf.mapped);
        for (uint64_t y = 0; y < rows * depth; ++y) {
            std::memcpy(static_cast<uint8_t*>(out) + y / rows * image + y % rows * pitch, src + y * row, static_cast<size_t>(row));
        }
    }
    objc::release_object(b);
    return ok;
}

// -getBytes:bytesPerRow:(bytesPerImage:)fromRegion:mipmapLevel:(slice:) of a texture with an image. `bpi`: from one slice of
// a 3D texture to the next in the caller's memory; 0: they lie next to each other.
void tex_get_bytes_image(MlrMTLTexture* t, void* out, uint64_t bpr, MTLRegion r, uint64_t level, uint64_t slice,
                         uint64_t bpi = 0) {
    MlrMTLBuffer* sh = nullptr;
    {
        std::lock_guard lock(g_cpu_shadow_mtx);
        sh = t ? t->cpu_shadow : nullptr;
    }
    // The CPU copy knows only the blit copies into this very object. A texture that shaders may write, a view (its image is
    // written through its parent and other views too) and one that something else has written since (tex_level0_written)
    // are read from the GPU each time.
    const bool past_copy = t && (t->storage || t->parent || __atomic_load_n(&t->cpu_shadow_old, __ATOMIC_ACQUIRE));
    if (!sh && !past_copy && t && out && level == 0 && slice == 0 && t->mip_skip == 0) {
        // The first getBytes: of this texture: its CPU copy is made now and filled with the whole level as the GPU
        // has it (after everything committed so far); blit copies into the texture keep it current from here on.
        if (MlrMTLBuffer* made = tex_cpu_shadow(t)) {
            const MTLRegion whole{{0, 0, 0}, {t->vk_img.width, t->vk_img.height, 1}};
            if (tex_read_back(t, made->vk_buf.mapped, static_cast<uint64_t>(t->vk_img.width) * t->cpu_shadow_bpp, whole, 0, 0)) {
                sh = made;
            }
        }
    }
    const uint32_t bpp = t ? t->cpu_shadow_bpp : 0;
    if (!sh || past_copy || !out || !bpp || level != 0 || slice != 0 || r.origin.x + r.size.width > t->vk_img.width ||
        r.origin.y + r.size.height > t->vk_img.height) {
        if (tex_read_back(t, out, bpr, r, level, slice, bpi)) {
            const uint64_t k = g_stat_get_bytes_gpu.fetch_add(1, std::memory_order_relaxed) + 1;
            if ((k & (k - 1)) == 0) {
                MLR_LOGI(kTag, "getBytes: #%llu of texture id=0x%llx %s read back from the GPU (the call waits for it)",
                         static_cast<unsigned long long>(k), static_cast<unsigned long long>(t->gpu_id),
                         mtl_pixel_format_name(t->mtl_pixel_format));
            }
            return;
        }
        const uint64_t n = g_stat_get_bytes_miss.fetch_add(1, std::memory_order_relaxed);
        if (n < 8) {
            MLR_LOGW(kTag, "getBytes: from texture id=0x%llx %s %ux%u storage %llu level %llu slice %llu region %llu,%llu "
                     "%llux%llu: %s (output left unchanged)", static_cast<unsigned long long>(t ? t->gpu_id : 0),
                     t ? mtl_pixel_format_name(t->mtl_pixel_format) : "?", t ? t->vk_img.width : 0,
                     t ? t->vk_img.height : 0, static_cast<unsigned long long>(t ? (t->resource_options >> 4) & 0xF : 0),
                     static_cast<unsigned long long>(level), static_cast<unsigned long long>(slice),
                     static_cast<unsigned long long>(r.origin.x), static_cast<unsigned long long>(r.origin.y),
                     static_cast<unsigned long long>(r.size.width), static_cast<unsigned long long>(r.size.height),
                     !sh ? "no CPU copy could be made (level 0 / layer 0 of a Shared or Managed colour texture only)"
                         : "outside the CPU copy (level 0 / layer 0 only)");
        }
        return;
    }
    host_read_before_cpu_read(sh, t->gpu_id);  // 0.2.15: the last committed copy into it first (see host_read_*)
    const uint64_t row = r.size.width * bpp;
    const uint64_t pitch = bpr ? bpr : row;
    const auto* src = static_cast<const uint8_t*>(sh->vk_buf.mapped);
    for (uint64_t y = 0; y < r.size.height; ++y) {
        std::memcpy(static_cast<uint8_t*>(out) + y * pitch,
                    src + ((r.origin.y + y) * t->vk_img.width + r.origin.x) * bpp, static_cast<size_t>(row));
    }
    const uint64_t n = g_stat_get_bytes_ok.fetch_add(1, std::memory_order_relaxed);
    if (n < 4 || (n & (n - 1)) == 0) {
        MLR_LOGI(kTag, "getBytes: #%llu from the CPU copy of texture id=0x%llx %s %llux%llu at %llu,%llu (%llu blit copies "
                 "into CPU copies so far)", static_cast<unsigned long long>(n + 1),
                 static_cast<unsigned long long>(t->gpu_id), mtl_pixel_format_name(t->mtl_pixel_format),
                 static_cast<unsigned long long>(r.size.width), static_cast<unsigned long long>(r.size.height),
                 static_cast<unsigned long long>(r.origin.x), static_cast<unsigned long long>(r.origin.y),
                 static_cast<unsigned long long>(g_stat_cpu_shadow_copies.load(std::memory_order_relaxed)));
    }
}

// MTLTextureSwizzleChannels of -newTextureViewWithPixelFormat:textureType:levels:slices:swizzle: for the sampled views
// tex_new_view creates on this thread (storage views stay identity, as Vulkan requires). nullptr = identity.
thread_local const VkComponentMapping* t_view_swizzle = nullptr;
void* tex_new_view(MlrMTLTexture* t, objc::SEL, uint64_t fmt, uint64_t type, NSRange levels, NSRange slices) {
    const VkComponentMapping* swz = t_view_swizzle;
    t_view_swizzle = nullptr;
    auto* v = static_cast<MlrMTLTexture*>(objc::alloc_object(g_cls_texture, sizeof(MlrMTLTexture)));
    if (fmt) audit_format_use(fmt, 8u | 1u, "newTextureView");
    if (t) {
        *v = *t;
        tex_hold_heap(v);
        v->mtl_pixel_format = fmt ? fmt : t->mtl_pixel_format;
        v->texture_type = type ? type : t->texture_type;
        v->pending_acquire_sem = VK_NULL_HANDLE;  // owned by the parent swapchain texture
        v->own_mask = 0;  // copied from the parent: ownership is recomputed below
        v->listed_heap = nullptr;
        v->heap_twin = false;
        v->iosurface = nullptr;  // the parent's
        v->cpu_shadow = nullptr;  // the parent's
        v->cpu_shadow_bpp = 0;
        // Up to 0.5.63 a view had no parent. A program that keeps what it knows of a texture (written, in use, its
        // storage) with the texture itself and draws through a view of it goes back from the view this way.
        objc::retain_object(t);
        v->parent = t;
        v->parent_level = levels.length ? static_cast<uint32_t>(levels.location) : 0;
        v->parent_slice = slices.length ? static_cast<uint32_t>(slices.location) : 0;
    }
    // A 2D texture over a buffer's bytes has a backing too, but its views are image views (registered below as such).
    v->gpu_id = alloc_texture_id(t && t->tbuf_backing && t->vk_img.image == VK_NULL_HANDLE);
    v->own_mask |= kTexOwnSlot;
    objc::set_object_dtor(v, &mtl_texture_dtor);
    if (t && t->mip_skip && levels.length) {
        // The game's range as the image's; a range of left-out levels alone shows the image's first one.
        const uint64_t first = levels.location, end = levels.location + levels.length, skip = t->mip_skip;
        v->mip_skip = static_cast<uint32_t>(first < skip ? skip - first : 0);
        levels.location = first > skip ? first - skip : 0;
        levels.length = end > std::max(first, skip) ? end - std::max(first, skip) : 1;
    }
    if (t && t->vk_img.image != VK_NULL_HANDLE && g_vk && g_vk->device() != VK_NULL_HANDLE) {
        VkFormat vk_fmt = mtl_image_format_to_vk(v->mtl_pixel_format);
        // An A8Unorm view of an R8 image (texture_image_format) reads through the swizzle.
        if (vk_fmt == kVkFormatA8 && t->vk_img.format != kVkFormatA8) vk_fmt = mtl_pixel_format_to_vk(v->mtl_pixel_format);
        vk_fmt = bcn::view_format(v->mtl_pixel_format, vk_fmt, t->vk_img.format);
        bool is_depth = vk_format_is_depth(vk_fmt);
        auto in_class = [&](VkFormat a, VkFormat b) {
            const std::vector<VkFormat> cls = vk::reinterpret_view_formats(a);
            return std::find(cls.begin(), cls.end(), b) != cls.end();
        };
        // Which reinterpreting views the game really makes (what any narrower format list would have to keep): once
        // per image format, view format, render-target-ness and outcome.
        if (vk_fmt != t->vk_img.format && !is_depth) {
            const bool ok = (t->mutable_srgb && formats_view_compatible(vk_fmt, t->vk_img.format)) ||
                            (t->mutable_any && in_class(t->vk_img.format, vk_fmt));
            const bool rt = (t->usage & 0x4) != 0;
            static std::mutex s_pair_mtx;
            static std::unordered_set<uint64_t> s_pairs;
            bool first = false;
            {
                std::lock_guard lock(s_pair_mtx);
                first = s_pairs.insert((static_cast<uint64_t>(t->vk_img.format) << 32) | (static_cast<uint64_t>(vk_fmt) << 2) |
                                       (rt ? 2u : 0u) | (ok ? 1u : 0u)).second;
            }
            if (first) {
                MLR_LOGI(kTag, "Texture view: VkFormat %d image viewed as %d (MTL %llu -> %llu, %s, usage 0x%llx, "
                         "%llux%llu, format list %s): %s", static_cast<int>(t->vk_img.format), static_cast<int>(vk_fmt),
                         static_cast<unsigned long long>(t->mtl_pixel_format),
                         static_cast<unsigned long long>(v->mtl_pixel_format), rt ? "render target" : "texture",
                         static_cast<unsigned long long>(t->usage), static_cast<unsigned long long>(t->width),
                         static_cast<unsigned long long>(t->height),
                         t->mutable_any ? "size class" : t->mutable_srgb ? "sRGB twin" : "none",
                         ok ? "reinterpreted" : "NOT in the list, the image format is used");
            }
        }
        if (vk_fmt != t->vk_img.format && !(t->mutable_srgb && formats_view_compatible(vk_fmt, t->vk_img.format)) &&
            !(t->mutable_any && in_class(t->vk_img.format, vk_fmt))) {
            static std::atomic<uint32_t> s_fmt_warn{0};
            if (s_fmt_warn.fetch_add(1, std::memory_order_relaxed) < 10) {
                MLR_LOGW(kTag, "Texture view format %d differs from image format %d (MTL %llu -> %llu, texture usage "
                         "0x%llx, %llux%llu); the image cannot be viewed in it, using the image format for the view",
                         static_cast<int>(vk_fmt), static_cast<int>(t->vk_img.format),
                         static_cast<unsigned long long>(t->mtl_pixel_format),
                         static_cast<unsigned long long>(v->mtl_pixel_format),
                         static_cast<unsigned long long>(t->usage), static_cast<unsigned long long>(t->width),
                         static_cast<unsigned long long>(t->height));
            }
            vk_fmt = t->vk_img.format;
            is_depth = vk_format_is_depth(vk_fmt);
        }
        VkImageAspectFlags aspect = is_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        // X32_Stencil8 / X24_Stencil8 / Stencil8 views read the stencil plane.
        if (v->mtl_pixel_format == 261 || v->mtl_pixel_format == 262 || vk_fmt == VK_FORMAT_S8_UINT) {
            aspect = VK_IMAGE_ASPECT_STENCIL_BIT;
        }
        // Ranges are relative to `t`, which may itself be a view starting at view_base_mip/layer.
        uint32_t base_mip = t->view_base_mip + (levels.length ? static_cast<uint32_t>(levels.location) : 0);
        uint32_t base_layer = t->view_base_layer + (slices.length ? static_cast<uint32_t>(slices.location) : 0);
        // The span of `t` itself: a view of a view stays inside it (until 0.3.8 one made without ranges had every
        // level and layer of the image).
        const uint32_t end_mip = std::min(t->view_base_mip + tex_level_span(t), t->vk_img.mip_levels);
        const uint32_t end_layer = std::min(t->view_base_layer + (t->view_layers ? t->view_layers : t->vk_img.array_layers),
                                            t->vk_img.array_layers);
        uint32_t mips = levels.length ? static_cast<uint32_t>(levels.length) : end_mip - t->view_base_mip;
        uint32_t layers = slices.length ? static_cast<uint32_t>(slices.length) : end_layer - t->view_base_layer;
        if (base_mip >= end_mip || base_layer >= end_layer) {
            MLR_LOGW(kTag, "newTextureViewWithPixelFormat: levels %u+%u / slices %u+%u outside texture (%u mips, %u layers)",
                     base_mip, mips, base_layer, layers, t->vk_img.mip_levels, t->vk_img.array_layers);
            base_mip = t->view_base_mip;
            base_layer = t->view_base_layer;
        }
        mips = std::min(mips, end_mip - base_mip);
        layers = std::min(layers, end_layer - base_layer);
        v->view_base_mip = base_mip;
        v->view_base_layer = (t->vk_img.depth > 1 || t->img_3d) ? 0 : base_layer;
        v->view_levels = std::max(1u, mips);
        v->view_layers = (t->vk_img.depth > 1 || t->img_3d) ? 1u : std::max(1u, layers);
        const VkImageLayout home = v->storage ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        v->storage_view = VK_NULL_HANDLE;
        v->r64_view = VK_NULL_HANDLE;
        v->cube_view = VK_NULL_HANDLE;
        // Sampled views of an EXTENDED_USAGE sRGB image must not carry STORAGE; storage goes through UNORM.
        const VkImageUsageFlags vusage = view_usage_for(t, vk_fmt);
        // sRGB <-> UNORM view of a MUTABLE image: render passes / pipelines see the view's own format.
        v->vk_img.format = vk_fmt;
        const VkFormat storage_fmt = t->mutable_srgb ? srgb_to_unorm(vk_fmt) : vk_fmt;
        note_slot_live(v);
        if (t->vk_img.depth > 1 || t->img_3d) {
            // View of a 3D texture: only a 3D view of the same image is valid (no 2D-array aliasing).
            VkImageView v3d = create_2d_array_view(t->vk_img.image, vk_fmt, aspect, mips, 1, base_mip, 0,
                                                   VK_IMAGE_VIEW_TYPE_3D, vusage, v->mtl_pixel_format == 1, swz);
            v->array_view = VK_NULL_HANDLE;
            v->vk_img.view = v3d ? v3d : t->vk_img.view;
            if (t->storage && format_supports_storage(storage_fmt)) {
                v->storage_view = create_2d_array_view(t->vk_img.image, storage_fmt, aspect, 1, 1, base_mip, 0,
                                                       VK_IMAGE_VIEW_TYPE_3D);
            }
            register_bindless_texture_id(v->gpu_id, v->vk_img.view, home, v->storage_view, 3);
        } else {
            VkImageView new_arr = create_2d_array_view(t->vk_img.image, vk_fmt, aspect, mips, layers, base_mip, base_layer,
                                                       VK_IMAGE_VIEW_TYPE_2D_ARRAY, vusage,
                                                       v->mtl_pixel_format == 1 /* A8Unorm */, swz);
            v->array_view = new_arr ? new_arr : t->array_view;
            if (t->storage && !is_depth && format_supports_storage(storage_fmt)) {
                v->storage_view = create_2d_array_view(t->vk_img.image, storage_fmt, aspect, 1, layers, base_mip, base_layer);
            }
            register_bindless_texture_id(v->gpu_id, v->array_view ? v->array_view : v->vk_img.view, home, v->storage_view);
            // A view of an image made with the R64_UINT view format (64-bit texture atomics) in an 8-byte integer format.
            if (t->r64_view != VK_NULL_HANDLE && v->storage_view != VK_NULL_HANDLE &&
                (vk_fmt == VK_FORMAT_R32G32_UINT || vk_fmt == VK_FORMAT_R32G32_SINT)) {
                v->r64_view = create_2d_array_view(t->vk_img.image, VK_FORMAT_R64_UINT, aspect, 1, layers, base_mip,
                                                   base_layer, VK_IMAGE_VIEW_TYPE_2D_ARRAY, VK_IMAGE_USAGE_STORAGE_BIT);
                if (v->r64_view) register_bindless_r64_view(v->gpu_id, v->r64_view);
            }
            if (new_arr && t->vk_img.samples == 1) register_bindless_depth_texture_id(v->gpu_id, new_arr, vk_fmt, aspect, home);
            const bool cube_type = v->texture_type == 5 || v->texture_type == 6;
            if (cube_type && t->cube_compat && layers >= 6 && (layers % 6) == 0) {
                v->cube_view = create_2d_array_view(t->vk_img.image, vk_fmt, aspect, mips, layers, base_mip, base_layer,
                                                    VK_IMAGE_VIEW_TYPE_CUBE_ARRAY, vusage, v->mtl_pixel_format == 1, swz);
                if (v->cube_view) register_bindless_texture_id(v->gpu_id, v->cube_view, home, VK_NULL_HANDLE, 4);
            }
            if (cube_type && !v->cube_view) {
                static std::atomic<uint32_t> s_cube_warn{0};
                if (s_cube_warn.fetch_add(1, std::memory_order_relaxed) < 10) {
                    MLR_LOGW(kTag, "Cube view (type %llu) of a texture of type %llu %llux%llu, %u layers from %u: not "
                             "possible, cube sampling of it reads black", static_cast<unsigned long long>(v->texture_type),
                             static_cast<unsigned long long>(t->texture_type), static_cast<unsigned long long>(t->width),
                             static_cast<unsigned long long>(t->height), layers, base_layer);
                }
            }
        }
        // Views created here belong to the shared image; duplicates of the parent's handles (fallbacks
        // above) are deduplicated when the image is destroyed.
        image_owner_add_view(v, {v->vk_img.view, v->array_view, v->storage_view, v->cube_view, v->r64_view});
        if (v->tbuf_backing) {  // a view of a 2D texture over a buffer: the same memory, so it holds the buffer too
            objc::retain_object(v->tbuf_backing);
            v->own_mask |= kTexOwnTbufBacking;
        }
        // Level views of 32-bit float textures with levels (depth pyramids, written level by level through these):
        // the first 64, with whether they can be written (Death Stranding's culling pyramid stays zero, 0.4.31).
        if (t->vk_img.format == VK_FORMAT_R32_SFLOAT && t->vk_img.mip_levels > 1) {
            static std::atomic<uint32_t> s_n{0};
            if (s_n.fetch_add(1, std::memory_order_relaxed) < 64) {
                // The sampled view's component mapping (VkComponentSwizzle: 0 identity, 1 zero, 2 one, 3 R .. 6 A).
                char sw[40] = "none";
                if (swz) std::snprintf(sw, sizeof(sw), "%d %d %d %d", static_cast<int>(swz->r), static_cast<int>(swz->g),
                                       static_cast<int>(swz->b), static_cast<int>(swz->a));
                MLR_LOGI(kTag, "Level view id=0x%llx of R32Float id=0x%llx img=%p %ux%u (%u levels, usage 0x%llx, storage %d): "
                         "view fmt=%d levels %u+%u, view usage 0x%llx, storage view %s, swizzle %s",
                         static_cast<unsigned long long>(v->gpu_id), static_cast<unsigned long long>(t->gpu_id),
                         reinterpret_cast<void*>(t->vk_img.image), t->vk_img.width, t->vk_img.height,
                         t->vk_img.mip_levels, static_cast<unsigned long long>(t->usage), t->storage ? 1 : 0,
                         static_cast<int>(v->vk_img.format), v->view_base_mip, v->view_levels,
                         static_cast<unsigned long long>(v->usage), v->storage_view ? "yes" : "NO", sw);
            }
        }
    } else if (t && t->tbuf_backing) {
        // View of a texture buffer: the same memory in the view's pixel format under the view's own slot, holding the
        // backing buffer as the parent does (the copy above took the pointer, not a reference).
        objc::retain_object(t->tbuf_backing);
        v->own_mask |= kTexOwnTbufBacking;
        note_slot_live(v);
        register_texture_buffer(v, t->tbuf_addr, t->tbuf_host, t->tbuf_bytes);
    }
    if (cube_trace::on(v) && cube_trace::take_for(reinterpret_cast<const void*>(v->vk_img.image), cube_trace::kView,
                                                  cube_trace::kViewsPerImage)) {
        MLR_LOGI(kTag, "CubeTrace view id=0x%llx of id=0x%llx img=%p type=%llu fmt=%d levels %u+%u layers %u+%u",
                 static_cast<unsigned long long>(v->gpu_id), static_cast<unsigned long long>(t->gpu_id),
                 reinterpret_cast<void*>(v->vk_img.image), static_cast<unsigned long long>(v->texture_type),
                 static_cast<int>(v->vk_img.format), v->view_base_mip, v->view_levels, v->view_base_layer,
                 v->view_layers);
    }
    return v;
}
// -[MTLHeap newTextureWithDescriptor:offset:] where a texture with the same layout is alive (heapmem::g_twins; `d` differs
// from its descriptor in the usage or the sRGB twin of the format at the most): a texture object of its own with that one's image, which it
// holds. Everything the GPU knows it by is that one's, unless its format is the other of the pair: then it is a view.
MlrMTLTexture* heap_twin_of(MlrMTLTexture* live, const MlrMTLTextureDescriptor* d) {
    MlrMTLTexture* t = nullptr;
    if (d->pixel_format != live->mtl_pixel_format) {
        t = static_cast<MlrMTLTexture*>(tex_new_view(live, nullptr, d->pixel_format, d->texture_type, {}, {}));
    } else {
        t = static_cast<MlrMTLTexture*>(objc::alloc_object(g_cls_texture, sizeof(MlrMTLTexture)));
        *t = *live;
        tex_hold_heap(t);
        t->own_mask = 0;
        t->cpu_shadow = nullptr;  // that one's
        t->cpu_shadow_bpp = 0;
        t->listed_heap = nullptr;
        objc::retain_object(live);
        t->parent = live;
        t->parent_level = t->parent_slice = 0;
        objc::set_object_dtor(t, &mtl_texture_dtor);
    }
    t->heap_twin = true;
    t->usage = d->usage;
    t->resource_options = d->resource_options;
    return t;
}
void* tex_new_view_fmt(MlrMTLTexture* t, objc::SEL, uint64_t fmt) {
    return tex_new_view(t, nullptr, fmt, t ? t->texture_type : 2, {}, {});
}
// MTLTextureSwizzleChannels: four bytes (red, green, blue, alpha) of MTLTextureSwizzle (Zero 0, One 1, Red 2, Green 3,
// Blue 4, Alpha 5); VkComponentSwizzle is the same order shifted by one (Identity 0, Zero 1, One 2, R 3 ... A 6).
void* tex_new_view_swizzle(MlrMTLTexture* t, objc::SEL, uint64_t fmt, uint64_t type, NSRange levels, NSRange slices,
                           uint32_t swizzle) {
    VkComponentMapping m{};
    VkComponentSwizzle* c[4] = {&m.r, &m.g, &m.b, &m.a};
    bool identity = true;
    for (int i = 0; i < 4; ++i) {
        const uint32_t s = (swizzle >> (8 * i)) & 0xFF;
        *c[i] = s <= 5 ? static_cast<VkComponentSwizzle>(s + 1) : VK_COMPONENT_SWIZZLE_IDENTITY;
        if (s != static_cast<uint32_t>(2 + i)) identity = false;
    }
    // All four Zero (the value 0): a view that reads (0, 0, 0, 0) whatever the texture holds. Death Stranding makes
    // such views (0.4.38 log 000741, RGBA8 2D arrays among them) and its depth pyramid's second kernel reads 0 from
    // level 0 though the level holds its values: taken as "no swizzle" (the zero-filled default of the struct).
    const bool all_zero = swizzle == 0;
    if (all_zero) identity = true;
    {
        // Each format / type / swizzle once (the first 64).
        static std::mutex s_mtx;
        static std::unordered_set<uint64_t> s_seen;
        bool first = false;
        {
            std::lock_guard lock(s_mtx);
            if (s_seen.size() < 64) first = s_seen.insert((fmt << 40) ^ (type << 32) ^ swizzle).second;
        }
        if (first) {
            MLR_LOGI(kTag, "newTextureViewWithPixelFormat:...swizzle: fmt %llu type %llu swizzle %02x %02x %02x %02x%s",
                     static_cast<unsigned long long>(fmt), static_cast<unsigned long long>(type), swizzle & 0xFF,
                     (swizzle >> 8) & 0xFF, (swizzle >> 16) & 0xFF, swizzle >> 24,
                     all_zero ? " (all Zero: taken as identity)" : identity ? " (identity)" : "");
        }
    }
    t_view_swizzle = identity ? nullptr : &m;
    void* v = tex_new_view(t, nullptr, fmt, type, levels, slices);
    if (v) static_cast<MlrMTLTexture*>(v)->swizzle = swizzle;
    t_view_swizzle = nullptr;
    return v;
}

// A game that piles up one kind of large image (Dead Island 2, 0.5.22: 37 pictures of its movies a second, 5.5 GiB in 17 s)
// still holds the objects itself, or their images would be gone. Once a run, when kPileOf images of one kind are alive, its
// memory is searched for what points at some of them (game/memory_holders.hpp), on a thread of its own.
constexpr size_t kPileOf = 150;
constexpr uint64_t kPileBytes = 4ULL << 20;  // of one image
void start_holder_search(const std::string& what, std::vector<std::pair<uint64_t, uint64_t>> pile) {
    static std::atomic<bool> s_done{false};
    if (s_done.exchange(true)) return;
    // (frame it was made in, object): some of every age. The newest are in use, so they are left out.
    std::sort(pile.begin(), pile.end());
    const size_t old = pile.size() * 9 / 10;
    std::vector<uint64_t> roots;
    std::string counts;
    {
        std::lock_guard lock(g_release_mtx);  // an object on the list is not freed while its image is there
        std::unordered_set<uint64_t> alive;
        for (const auto& [img, o] : g_image_owners) {
            if (o.refs == 1) alive.insert(o.object);
        }
        for (size_t i = 0; i < 24; ++i) {
            const uint64_t object = pile[i * old / 24].second;
            if (!alive.contains(object)) continue;
            void* isa = nullptr;
            const auto* tex = reinterpret_cast<const objc::ObjcObject*>(holders::veil(object));
            if (!holders::read_self(holders::veil(object), &isa, sizeof(isa)) || isa != static_cast<void*>(g_cls_texture)) continue;
            roots.push_back(object);
            counts += (counts.empty() ? "" : " ") + std::to_string(objc::retain_count(tex));
        }
    }
    MLR_LOGW(kTag, "Pile of images: %zu of %s. Looking for what in the game holds %zu of them (references: %s)", pile.size(),
             what.c_str(), roots.size(), counts.c_str());
    if (roots.empty()) return;
    std::thread([roots = std::move(roots)] {
        pthread_setname_np(pthread_self(), "mlr-holders");
        const auto t0 = std::chrono::steady_clock::now();
        holders::Options o;
        o.game_address = [](uint64_t a) { return objc::game_vm_address(reinterpret_cast<const void*>(a)); };
        o.line = [](const std::string& l) { MLR_LOGI(kTag, "Pile of images, held by %s", l.c_str()); };
        const uint64_t read = holders::Search(std::move(o)).run(roots);
        MLR_LOGI(kTag, "Pile of images: search done, %.0f MiB read in %.1f s", static_cast<double>(read) / (1 << 20),
                 std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
    }).detach();
}

// Memory census (once a minute from the perf log): the largest live images and buffers, and how the images split by
// size. What a phone with less RAM must lose has to be found here first (docs/memory-8gb.md).
void log_memory_census() {
    static std::mutex s_one;  // the frame reports and the memory watch
    std::lock_guard one(s_one);
    struct Img {
        uint64_t bytes;
        ImageFacts o;
    };
    std::vector<Img> imgs;
    uint64_t rt_full = 0, rt_full_n = 0, rt_bytes = 0, tex_big = 0, tex_big_n = 0;
    uint32_t max_w = 0, max_h = 0;
    std::vector<ImageCaller> callers;
    size_t about = 0;
    {
        std::lock_guard lock(g_release_mtx);
        about = g_image_owners.size();
    }
    imgs.reserve(about + 256);
    {
        // Every release of a texture takes this lock and this thread has a low priority: nothing but the copy is in it.
        std::lock_guard lock(g_release_mtx);
        callers = g_image_callers;
        for (const auto& [img, o] : g_image_owners) {
            if (o.kind == 0 || o.alloc_bytes == 0) continue;
            imgs.push_back(Img{o.alloc_bytes, o});
            if (o.kind == 1) {
                max_w = std::max(max_w, o.w);
                max_h = std::max(max_h, o.h);
            }
        }
    }
    // "Full resolution" = the largest render target size seen (the game's render resolution, or the output).
    for (const Img& e : imgs) {
        if (e.o.kind == 1) {
            rt_bytes += e.bytes;
            if (e.o.w == max_w && e.o.h == max_h) {
                rt_full += e.bytes;
                ++rt_full_n;
            }
        } else if (e.bytes >= (4ULL << 20)) {
            tex_big += e.bytes;
            ++tex_big_n;
        }
    }
    std::sort(imgs.begin(), imgs.end(), [](const Img& a, const Img& b) { return a.bytes > b.bytes; });
    std::string top;
    const uint64_t now = g_present_count.load(std::memory_order_relaxed);
    for (size_t i = 0; i < imgs.size() && i < 16; ++i) {
        const ImageFacts& o = imgs[i].o;
        char one[128];
        std::snprintf(one, sizeof(one), "%s%.1f %s %ux%ux%u fmt%u mip%u%s%s age %llu",
                      i ? "; " : "", static_cast<double>(imgs[i].bytes) / (1 << 20), o.kind == 1 ? "RT" : "tex", o.w,
                      o.h, o.layers, o.fmt, o.mips, o.samples > 1 ? " MSAA" : "", (o.usage & 0x2) ? " W" : "",
                      static_cast<unsigned long long>(now > o.created_frame ? now - o.created_frame : 0));
        top += one;
    }
    MLR_LOGI(kTag, "Memory census, images: %zu | render targets %.0f MiB, %llu of them %ux%u (the largest size) = "
             "%.0f MiB | textures of 4 MiB and more: %llu = %.0f MiB | largest (MiB, kind, WxHxlayers, Metal format, "
             "mips, W = shader write, age in frames): %s",
             imgs.size(), static_cast<double>(rt_bytes) / (1 << 20), static_cast<unsigned long long>(rt_full_n), max_w,
             max_h, static_cast<double>(rt_full) / (1 << 20), static_cast<unsigned long long>(tex_big_n),
             static_cast<double>(tex_big) / (1 << 20), top.c_str());

    // The same images summed: by what they are, and by where in the game they were made. Thousands of middling textures
    // are not seen among the largest ones (No Man's Sky, 0.5.14: 5.3 GiB, 1.4 GiB of it in images of 4 MiB and more).
    struct Sum {
        uint64_t n = 0, bytes = 0;
        uint32_t w = 0, h = 0;  // of the largest one, for the list by place
        uint64_t most = 0;
    };
    std::map<std::string, Sum> kinds;
    std::map<uint32_t, Sum> places;
    std::map<std::string, std::vector<std::pair<uint64_t, uint64_t>>> piles;  // (frame, object) of the large ones
    for (const Img& e : imgs) {
        const ImageFacts& o = e.o;
        char what[96];
        std::snprintf(what, sizeof(what), "%s %ux%ux%u fmt%u mip%u%s%s", o.kind == 1 ? "RT" : "tex", o.w, o.h, o.layers, o.fmt,
                      o.mips, o.samples > 1 ? " MSAA" : "", (o.usage & 0x2) ? " W" : "");
        Sum& k = kinds[what];
        ++k.n;
        k.bytes += e.bytes;
        if (e.bytes >= kPileBytes) piles[what].push_back({o.created_frame, o.object});
        Sum& p = places[o.caller];
        ++p.n;
        p.bytes += e.bytes;
        if (e.bytes > p.most) {
            p.most = e.bytes;
            p.w = o.w;
            p.h = o.h;
        }
    }
    const auto largest = [](const auto& m, size_t most) {
        std::vector<typename std::decay_t<decltype(m)>::const_iterator> v;
        for (auto it = m.begin(); it != m.end(); ++it) v.push_back(it);
        std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a->second.bytes > b->second.bytes; });
        if (v.size() > most) v.resize(most);
        return v;
    };
    std::string by_kind, by_place;
    for (const auto& it : largest(kinds, 24)) {
        char one[160];
        std::snprintf(one, sizeof(one), "%s%.0f = %llu of %s", by_kind.empty() ? "" : "; ", static_cast<double>(it->second.bytes) / (1 << 20),
                      static_cast<unsigned long long>(it->second.n), it->first.c_str());
        by_kind += one;
    }
    for (const auto& it : largest(places, 12)) {
        char one[96];
        std::snprintf(one, sizeof(one), "%s%.0f = %llu (up to %ux%u) ", by_place.empty() ? "" : "; ",
                      static_cast<double>(it->second.bytes) / (1 << 20), static_cast<unsigned long long>(it->second.n), it->second.w,
                      it->second.h);
        by_place += one;
        by_place += it->first == 0 ? "small or not known" : address_chain(callers[it->first].data(), 3);
    }
    MLR_LOGI(kTag, "Memory census, images by kind (%zu kinds; MiB = count of kind): %s", kinds.size(), by_kind.c_str());
    MLR_LOGI(kTag, "Memory census, images by the place in the game that made them (MiB = count, innermost call first): %s",
             by_place.c_str());
    for (auto& [what, pile] : piles) {
        if (pile.size() >= kPileOf) start_holder_search(what, std::move(pile));
    }

    struct Buf {
        uint64_t size;
        std::string label;
        bool mapped;
    };
    std::vector<Buf> bufs;
    uint64_t bucket_n[4] = {}, bucket_b[4] = {};  // < 64 KiB, < 1 MiB, < 16 MiB, >= 16 MiB
    {
        std::lock_guard lock(g_buf_range_mtx);
        for (const auto& [base, r] : g_buf_ranges) {
            const int k = r.size < (64u << 10) ? 0 : r.size < (1u << 20) ? 1 : r.size < (16u << 20) ? 2 : 3;
            ++bucket_n[k];
            bucket_b[k] += r.size;
            if (r.size >= (4u << 20)) bufs.push_back({r.size, r.label, r.mapped != nullptr});
        }
    }
    std::sort(bufs.begin(), bufs.end(), [](const Buf& a, const Buf& b) { return a.size > b.size; });
    std::string btop;
    for (size_t i = 0; i < bufs.size() && i < 16; ++i) {
        char one[224];
        std::snprintf(one, sizeof(one), "%s%.1f%s%s%s", i ? "; " : "", static_cast<double>(bufs[i].size) / (1 << 20),
                      bufs[i].mapped ? " mapped" : "", bufs[i].label.empty() ? "" : " ",
                      bufs[i].label.substr(0, 140).c_str());
        btop += one;
    }
    MLR_LOGI(kTag, "Memory census, buffers by size: <64 KiB %llu = %.0f MiB, <1 MiB %llu = %.0f MiB, <16 MiB %llu = "
             "%.0f MiB, >=16 MiB %llu = %.0f MiB | largest (MiB): %s",
             static_cast<unsigned long long>(bucket_n[0]), static_cast<double>(bucket_b[0]) / (1 << 20),
             static_cast<unsigned long long>(bucket_n[1]), static_cast<double>(bucket_b[1]) / (1 << 20),
             static_cast<unsigned long long>(bucket_n[2]), static_cast<double>(bucket_b[2]) / (1 << 20),
             static_cast<unsigned long long>(bucket_n[3]), static_cast<double>(bucket_b[3]) / (1 << 20), btop.c_str());

    // Resources placed in the game's MTLHeaps (P6 on): textures stream into them, so they are not in the image figures
    // above. By heap (declared size), by kind and texture size, and by pixel format.
    if (!heapmem::g_any.load(std::memory_order_relaxed)) return;
    struct HeapSum {
        double declared = 0;
        uint64_t n = 0, bytes = 0;
    };
    std::map<uint32_t, HeapSum> by_heap;
    std::map<uint64_t, std::pair<uint64_t, uint64_t>> by_fmt;  // Metal format -> (count, bytes); 1000 = buffers
    uint64_t sz_n[5] = {}, sz_b[5] = {};                         // textures: >=2048, 1024, 512, 256, smaller
    uint64_t rt_n = 0, rt_b = 0, buf_n = 0, buf_b = 0;
    {
        std::lock_guard lk(heapmem::g_mtx);
        for (const auto& [h, p] : heapmem::g_placed) {
            if (p.returned) continue;  // made aliasable: its range is back in the heap
            HeapSum& hs = by_heap[p.heap ? p.heap->id : 0];
            hs.declared = p.heap ? static_cast<double>(p.heap->declared) / (1 << 20) : 0;
            ++hs.n;
            hs.bytes += p.size;
            if (p.desc.kind == 'T') {
                auto& f = by_fmt[p.desc.fmt];
                ++f.first;
                f.second += p.size;
                if (p.desc.usage & 0x4) {
                    ++rt_n;
                    rt_b += p.size;
                } else {
                    const uint32_t m = std::max(p.desc.w, p.desc.h);
                    const int k = m >= 2048 ? 0 : m >= 1024 ? 1 : m >= 512 ? 2 : m >= 256 ? 3 : 4;
                    ++sz_n[k];
                    sz_b[k] += p.size;
                }
            } else {
                ++buf_n;
                buf_b += p.size;
            }
        }
    }
    std::vector<std::pair<uint32_t, HeapSum>> heaps(by_heap.begin(), by_heap.end());
    std::sort(heaps.begin(), heaps.end(), [](const auto& a, const auto& b) { return a.second.bytes > b.second.bytes; });
    std::string htop;
    for (size_t i = 0; i < heaps.size() && i < 8; ++i) {
        char one[96];
        std::snprintf(one, sizeof(one), "%sheap %u (%.0f MiB declared): %llu = %.0f MiB", i ? "; " : "", heaps[i].first,
                      heaps[i].second.declared, static_cast<unsigned long long>(heaps[i].second.n),
                      static_cast<double>(heaps[i].second.bytes) / (1 << 20));
        htop += one;
    }
    std::vector<std::pair<uint64_t, std::pair<uint64_t, uint64_t>>> fmts(by_fmt.begin(), by_fmt.end());
    std::sort(fmts.begin(), fmts.end(), [](const auto& a, const auto& b) { return a.second.second > b.second.second; });
    std::string ftop;
    for (size_t i = 0; i < fmts.size() && i < 8; ++i) {
        char one[96];
        std::snprintf(one, sizeof(one), "%s%s %llu = %.0f MiB", i ? ", " : "", mtl_pixel_format_name(fmts[i].first),
                      static_cast<unsigned long long>(fmts[i].second.first),
                      static_cast<double>(fmts[i].second.second) / (1 << 20));
        ftop += one;
    }
    const auto mib = [](uint64_t b) { return static_cast<double>(b) / (1 << 20); };
    MLR_LOGI(kTag, "Memory census, heaps: render targets %llu = %.0f MiB, buffers %llu = %.0f MiB, textures by largest "
             "side >=2048 %llu = %.0f MiB, 1024 %llu = %.0f, 512 %llu = %.0f, 256 %llu = %.0f, smaller %llu = %.0f | "
             "formats: %s | heaps: %s",
             static_cast<unsigned long long>(rt_n), mib(rt_b), static_cast<unsigned long long>(buf_n), mib(buf_b),
             static_cast<unsigned long long>(sz_n[0]), mib(sz_b[0]), static_cast<unsigned long long>(sz_n[1]),
             mib(sz_b[1]), static_cast<unsigned long long>(sz_n[2]), mib(sz_b[2]),
             static_cast<unsigned long long>(sz_n[3]), mib(sz_b[3]), static_cast<unsigned long long>(sz_n[4]),
             mib(sz_b[4]), ftop.c_str(), htop.c_str());
}