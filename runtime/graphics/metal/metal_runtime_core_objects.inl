// metal_runtime.cpp, part: Metal ABI structs and the runtime's Metal objects.
// MTLClearColor / MTLViewport / MTLRegion ..., the MlrMTL* object layouts (device, buffer, texture, function,
// library, render pass and pipeline descriptors, pipeline states, layer, drawable, command buffer), StageArgs.
// Included by metal_runtime.cpp inside its anonymous namespace, at this point of the file: one translation unit,
// so everything above in metal_runtime.cpp and its earlier parts is visible here (docs/runtime-audit.md,
// phase 5: split without changing the compiled code).

// MTLStructs matching Apple ARM64 Metal ABI
struct MTLClearColor {
    double r, g, b, a;
};
struct MTLViewport {
    double originX, originY, width, height, znear, zfar;
};
struct MTLScissorRect {
    uint64_t x, y, width, height;
};
struct MTLOrigin {
    uint64_t x, y, z;
};
struct MTLSize {
    uint64_t width, height, depth;
};
struct MTLRegion {
    MTLOrigin origin;
    MTLSize size;
};
struct NSRange {
    uint64_t location, length;
};

// Metal Object Wrappers inheriting objc::ObjcObject
struct MlrMTLDevice : objc::ObjcObject {};

struct MlrMTLBuffer : objc::ObjcObject {
    MlrMTLDevice* device = nullptr;
    void* heap = nullptr;  // retained MlrMTLHeap* when allocated from an MTLHeap
    vk::VkAllocatedBuffer vk_buf{};
    uint64_t options = 0;
    // Read-only view slot (rbuf_views(), rbuf_slot_of): 0 = not made yet, kRbufNone = the buffer has none.
    std::atomic<uint32_t> rview{0};
    // GPU copies into this buffer that the CPU reads back (the CPU copy of a Shared texture for getBytes:, and the
    // destination of copyFromTexture:toBuffer:; 0.2.15): submission number and present count of the last committed
    // command buffer with one, and how many are recorded but not committed yet (host_read_* in mem_resources).
    std::atomic<uint64_t> gpu_write_seq{0}, gpu_write_frame{0};
    std::atomic<uint32_t> gpu_writes_uncommitted{0};
    // The last copyFromTexture:toBuffer: into it: VkFormat and size of the copied region (readback value log).
    uint32_t rb_fmt = 0, rb_w = 0, rb_h = 0, rb_level = 0;
    // The game called -contents on it (cull_watch, 0.4.52).
    std::atomic<bool> host_ptr_taken{false};
};
inline constexpr uint32_t kRbufNone = UINT32_MAX;

// MTLTextureSwizzleChannelsMake(Red = 2, Green = 3, Blue = 4, Alpha = 5)
constexpr uint32_t kTexSwizzleIdentity = 0x05040302u;

struct MlrMTLTexture : objc::ObjcObject {
    MlrMTLDevice* device = nullptr;
    void* heap = nullptr;  // retained MlrMTLHeap* when allocated from an MTLHeap
    vk::VkAllocatedImage vk_img{};
    VkImageView array_view = VK_NULL_HANDLE;
    uint64_t mtl_pixel_format = 80;  // BGRA8Unorm
    uint64_t texture_type = 2;
    uint64_t width = 1;
    uint64_t height = 1;
    uint64_t depth = 1;
    uint64_t mipmap_level_count = 1;
    uint64_t array_length = 1;
    uint64_t sample_count = 1;
    uint64_t resource_options = 0;
    uint64_t usage = 0;
    uint32_t swizzle = 0x05040302u;  // MTLTextureSwizzleChannelsMake(Red=2, Green=3, Blue=4, Alpha=5)
    uint64_t gpu_id = 0x10000001ULL;
    bool is_swapchain_image = false;
    // A drawable's offscreen texture while frame generation reads the game's frame (layer_next_drawable), and the
    // depth / motion snapshot of the frame the game last wrote into it (fsr_note_drawable_write; 0 = none; atomic).
    bool fg_drawable = false;
    // The frame of a game that draws with Vulkan itself (metal_runtime_vk_direct.inl): the image is sRGB, vk_img.format
    // and array_view name its UNORM twin, so whoever reads the frame gets the encoded values. A blit, which goes by the
    // image's own format, would decode them.
    bool srgb_image = false;
    uint64_t fg_prep_seq = 0;
    uint64_t fg_base_seq = 0;
    uint64_t fg_hudless_seq = 0;
    bool rt_slices_3d = false;  // 3D image created 2D_ARRAY_COMPATIBLE: its depth slices can be attachments
    bool img_3d = false;        // VK_IMAGE_TYPE_3D (also at depth 1: vk_img.depth > 1 alone does not say it)
    bool cube_traced = false;   // cube image larger than 1x1 (cube_trace, diagnostic); views inherit it
    uint32_t swapchain_index = 0;
    // Swapchain only (views of such a texture inherit it): g_swapchain_gen of the swapchain the image belongs to. Once
    // that swapchain is gone, nothing is recorded with the image (swap_image_gone, metal_runtime_present_layer.inl).
    uint64_t swap_gen = 0;
    // Swapchain only: acquire semaphore not yet waited on by any submitted command buffer
    // (guarded by g_vk_cmd_mtx).
    VkSemaphore pending_acquire_sem = VK_NULL_HANDLE;
    // MTLTextureUsageShaderWrite textures are also bound as storage images (bindless binding 2) and
    // live in VK_IMAGE_LAYOUT_GENERAL between passes.
    bool storage = false;
    VkImageView storage_view = VK_NULL_HANDLE;  // mip 0, all layers (storage views need one level)
    // RG32Uint / RG32Sint storage textures with 64-bit texture atomics on (image_atomic64()): an R64_UINT 2D-array view
    // of mip 0 (MUTABLE_FORMAT image) in bindless binding kR64Binding, for Metal's ulong texture atomics.
    VkImageView r64_view = VK_NULL_HANDLE;
    // Cube / cube-array textures (CUBE_COMPATIBLE image): cube-array view in bindless binding 4.
    // 3D textures use vk_img.view (VK_IMAGE_VIEW_TYPE_3D) in binding 3 and have no array_view.
    VkImageView cube_view = VK_NULL_HANDLE;
    bool cube_compat = false;  // the image is CUBE_COMPATIBLE: views of it may be Cube / CubeArray
    // newTextureView...: first mip / layer of the parent image this texture starts at (0 for textures
    // owning their image). MTLRenderPass attachment level/slice are relative to these.
    uint32_t view_base_mip = 0;
    uint32_t view_base_layer = 0;
    // newTextureView...: mip levels / image layers the view spans (0 = not a view: the whole image). Until 0.1.184 a
    // view reported the width, height and mipmapLevelCount of its parent.
    uint32_t view_levels = 0;
    uint32_t view_layers = 0;
    // newTextureView...: the texture the view was made of (-parentTexture; itself a view for a view of a view), held as
    // Metal holds it, and where the view starts in it, counted in that texture's levels and slices
    // (-parentRelativeLevel / -parentRelativeSlice). nullptr / 0 for a texture that is not a view.
    MlrMTLTexture* parent = nullptr;
    uint32_t parent_level = 0;
    uint32_t parent_slice = 0;
    // Texture size limit (texture_mip_skip): how many of the game's first levels the image does not have. The image's
    // level 0 is the game's level mip_skip; width / height / mipmap_level_count stay the game's. 0 for nearly everything.
    uint32_t mip_skip = 0;
    uint64_t mip_skip_bytes = 0;  // the texels of those levels: -allocatedSize counts them (tex_allocated_size)
    // Color images of a format with an sRGB twin (both members of the pair) are created MUTABLE_FORMAT, listing the two
    // formats, so Metal's sRGB <-> UNORM texture views work; an sRGB image that is shader-writable also gets
    // EXTENDED_USAGE, and storage access then goes through the UNORM view.
    bool mutable_srgb = false;
    // MTLTextureUsagePixelFormatView: MUTABLE_FORMAT image listing vk::reinterpret_view_formats() of its format, so
    // views such as RGBA8Uint -> R32Uint reinterpret the texels instead of silently keeping the image format.
    bool mutable_any = false;
    VkImageUsageFlags vk_usage = 0;
    // MTLTextureTypeTextureBuffer: no VkImage. Shaders reach the backing buffer memory through the
    // texture-buffer table (see register_texture_buffer); tbuf_host is the CPU mapping of that memory.
    uint64_t tbuf_addr = 0;
    uint64_t tbuf_bytes = 0;
    uint32_t tbuf_bpp = 0;
    uint8_t* tbuf_host = nullptr;
    // Backing VkBuffer of the texture buffer and the byte offset of element 0 in it (blit copies).
    VkBuffer tbuf_vk = VK_NULL_HANDLE;
    uint64_t tbuf_vk_off = 0;
    // The MTLBuffer whose memory the texture buffer uses (Metal's texture.buffer, a strong reference): the one
    // -[MTLBuffer newTextureWithDescriptor:offset:bytesPerRow:] was called on, or the one newTexture created for it.
    MlrMTLBuffer* tbuf_backing = nullptr;
    // -[MTLTexture bufferOffset] / -[MTLTexture bufferBytesPerRow]: what -[MTLBuffer newTextureWithDescriptor:offset:
    // bytesPerRow:] was given, for texture buffers and 2D textures over a buffer alike. Unreal binds the buffer behind a
    // 2D texture at this offset for the atomics of its shaders. Up to 0.5.26 a 2D texture answered 0 for both: an atomic
    // counter that was not at the start of its (shared) buffer was counted in somebody else's memory. Dead Island 2's
    // sits at the start after launch and elsewhere once the graphics settings change: its average albedo, and with it
    // the exposure, went wrong, the world was white.
    uint64_t buf_off = 0;
    uint64_t buf_bpr = 0;
    // -[MTLTexture heapOffset]: the offset given to -[MTLHeap newTextureWithDescriptor:offset:] (0 otherwise). The
    // texture may have memory of its own (heapmem::place_fixed_locked), the game still gets the offset it chose.
    uint64_t heap_offset = 0;
    // The placement heap whose list names this texture as the image at heap_offset (heapmem::g_twins), or nullptr; and: this
    // is such a texture once more, the image is `parent`'s (heap_twin_of). To the game that one is not its parent.
    const void* listed_heap = nullptr;
    bool heap_twin = false;
    // newTextureWithDescriptor:iosurface:plane: only, not its views: the surface (held) and which of its planes. The image is
    // `parent`'s, the texture the surface keeps.
    objc::ObjcObject* iosurface = nullptr;
    uint64_t iosurface_plane = 0;
    // CPU copy of level 0 / layer 0 of a Shared or Managed texture (Metal: the CPU reads it with getBytes:): filled in
    // the command buffer of every blit copy into the texture, tightly packed rows of cpu_shadow_bpp-byte texels. Created
    // at the first such copy (under g_cpu_shadow_mtx: copies are recorded on several threads), released with the
    // texture. A view (tex_new_view) has none of its own.
    MlrMTLBuffer* cpu_shadow = nullptr;
    uint32_t cpu_shadow_bpp = 0;
    bool cpu_shadow_old = false;  // written past the copy since it was last whole (tex_level0_written; __atomic)
    // Resource lifetime (see "Resource lifetime"): kTexOwn* bits. 0 = nothing is released when the
    // game drops the texture (swapchain images, creation paths not audited yet).
    uint8_t own_mask = 0;
};
// A pass, an upload or a copy that does not fill the CPU copy writes level `level` / slice `slice` of `t`: until something
// fills the whole copy (tex_cpu_copy_whole) getBytes: asks the GPU, which stops the game until all it has committed is
// done. Until 0.5.83 it went on answering with the texels of its first call. `by`: for the log.
inline void tex_level0_written(MlrMTLTexture* t, uint64_t level, uint64_t slice, const char* by) {
    if (!t || t->view_base_mip + level != 0 || t->view_base_layer + slice != 0) return;
    for (; t; t = t->parent) {  // a view writes into the image of the texture it was made of
        if (!__atomic_load_n(&t->cpu_shadow, __ATOMIC_RELAXED)) continue;
        if (__atomic_exchange_n(&t->cpu_shadow_old, true, __ATOMIC_ACQ_REL)) continue;
        static std::atomic<uint32_t> s_log{0};
        if (s_log.fetch_add(1, std::memory_order_relaxed) < 12) {
            MLR_LOGI(kTag, "getBytes: the CPU copy of texture id=0x%llx (%ux%u) is old now, written past by %s: read from the GPU "
                     "until the whole of it is copied again", static_cast<unsigned long long>(t->gpu_id), t->vk_img.width,
                     t->vk_img.height, by);
        }
    }
}
// A copy recorded just now fills the whole CPU copy of `t`: getBytes: is answered from it again. (Of two command buffers
// recorded at the same time on two threads the one recorded last counts, not the one committed last.)
inline void tex_cpu_copy_whole(MlrMTLTexture* t) { __atomic_store_n(&t->cpu_shadow_old, false, __ATOMIC_RELEASE); }
constexpr uint8_t kTexOwnImageRef = 1;     // holds a reference on vk_img.image (g_image_owners)
constexpr uint8_t kTexOwnSlot = 2;         // gpu_id's bindless slot returns to the free list on release
constexpr uint8_t kTexOwnTbufBacking = 4;  // holds a reference on tbuf_backing, dropped on release

inline void tex_hold_heap(MlrMTLTexture* t) {
    if (t && t->heap) objc::retain_object(static_cast<objc::ObjcObject*>(t->heap));
}
inline void tex_drop_heap(MlrMTLTexture* t) {
    if (!t || !t->heap) return;
    void* h = t->heap;
    t->heap = nullptr;
    objc::release_object(static_cast<objc::ObjcObject*>(h));
}

// Layout a texture rests in between commands (sampling/storage access happen in this layout).
VkImageLayout tex_home_layout(const MlrMTLTexture* t) {
    if (t && t->is_swapchain_image) return VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    if (t && t->storage) return VK_IMAGE_LAYOUT_GENERAL;
    return VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
}

struct MlrMTLFunction;
void forget_fn_trace_tag(MlrMTLFunction* fn);  // metal_runtime_diag_gpu.inl: drops it from the tag -> function map

// Created with objc::make_object (game functions) or std::make_unique (PSO warm-up): the destructor runs in both
// cases. Until 0.1.95 a released function was freed without it, leaking its bitcode, SPIR-V and shader module.
struct MlrMTLFunction : objc::ObjcObject, ShaderFacts {
    uint8_t bg3_kind = 0;   // bg3fx::Kind (metal_runtime_bg3fx.inl); 0 for every other function
    MetallibFunction meta;  // meta.bitcode is dropped once the PSO library holds it (drop_fn_sources)
    std::vector<uint32_t> spirv;  // dropped once the module exists and the SPIR-V disk cache holds it
    VkShaderModule module = VK_NULL_HANDLE;
    // The driver's VkShaderModule keeps its own copy of the SPIR-V (Mesa: vk_shader_module::data), so a module per
    // live function is a second copy of every shader (~35 KiB each, ~90 MiB with 2600 functions). spv_cache_exact:
    // the SPIR-V disk cache entry holds exactly the words the module was made from. module_on_disk: the module was
    // destroyed for that reason (drop_fn_sources); pipelines are compiled from a module made for that one compile
    // (fn_module_for_compile). Both are set before the function is published and never change afterwards.
    bool spv_cache_exact = false;
    bool module_on_disk = false;
    // VK_EXT_shader_module_identifier of the destroyed module (module_on_disk), taken before it was destroyed:
    // compiles first name the stage by it with FAIL_ON_PIPELINE_COMPILE_REQUIRED, so a pipeline-cache hit reads no
    // SPIR-V (fn_stage_for_compile). module_id_size 0 = none. Set before publication, never changed.
    uint8_t module_id_size = 0;
    uint8_t module_id[VK_MAX_SHADER_MODULE_IDENTIFIER_SIZE_EXT] = {};
    // What the two vectors held before they were dropped (logs), and where to read them back for a dump:
    // spv_cache_path = entry of the SPIR-V disk cache ("" = only in `spirv`), AIR = PSO library fn_<lib_key>.bin.
    uint32_t spirv_words = 0;
    uint32_t air_bytes = 0;
    std::string spv_cache_path;
    // What -vertexAttributes and -stageInputAttributes answer: made on the first call and kept (+1) for the function's
    // life, as Metal keeps them. Up to 0.3.88 every call made a new array of new attribute objects that nobody released;
    // Unity asks while it sets up pipeline states (Haste, Unity 6: two arrays a frame, SortelOne's pull request 17).
    std::atomic<void*> vertex_attributes{nullptr}, stage_input_attributes{nullptr};
    // Its MTLArguments for pipeline reflection (metal_runtime_reflection.inl), kept the same way.
    std::atomic<void*> reflection_arguments{nullptr};
    std::atomic<bool> no_reflection{false};  // its AIR was asked for and is not there: not read from the disk again
    // What -name and -label answer: one NSString made on the first call and kept (+1) for the function's life. Up to
    // 0.4.2 each call made a new string that nobody released (issue 28).
    std::atomic<void*> name_string{nullptr};
    // `list` (+1) becomes the answer kept in `slot`, unless another thread made it first. Returns the kept one (+0).
    static void* keep_list(std::atomic<void*>& slot, void* list) {
        void* first = nullptr;
        if (slot.compare_exchange_strong(first, list, std::memory_order_acq_rel)) return list;
        objc::release_object(static_cast<objc::ObjcObject*>(list));
        return first;
    }
    ~MlrMTLFunction() {
        forget_fn_trace_tag(this);
        for (auto* slot : {&vertex_attributes, &stage_input_attributes, &reflection_arguments, &name_string}) {
            if (void* list = slot->load(std::memory_order_acquire)) objc::release_object(static_cast<objc::ObjcObject*>(list));
        }
        // Pipelines built from the module keep working without it; nothing compiles from a function that has no
        // references left (every PSO holds its functions).
        if (module != VK_NULL_HANDLE && g_vk && g_vk->device() != VK_NULL_HANDLE) {
            vkDestroyShaderModule(g_vk->device(), module, nullptr);
        }
    }
    bool is_fallback = false;     // AIR lowering failed, `spirv` is a constant-output stub
    bool is_passthrough = false;  // synthesized/raw SPIR-V (e.g. newLibraryWithSource known stubs)
    // Ray tracing (metal_runtime_raytracing.inl). rt_callable: a visible or intersection function - not a stage of
    // its own, it has no module and keeps its AIR to be built into the kernels that link it. rt_kernel: a compute
    // function that traces rays; it keeps its AIR, because its pipeline is translated again with the linked
    // functions. rt_linked: such a translation (private to one pipeline state, layout with the ray tracing set).
    bool rt_callable = false;
    bool rt_kernel = false;
    bool rt_linked = false;
    // Metal Shader Converter (metal_runtime_pso_library.inl, stage_in_variant). links_stage_in: a vertex function that
    // reads its attributes through a function its pipeline links (it calls "<name>.MTL_VISIBLE_FN_REF"); on its own it
    // is a stub, and each pipeline that links a stage-in function gets a translation of the two together.
    // stage_in_linked: such a translation (shared by the pipelines of that pair). The PSO library names what it was made of:
    // the key of the vertex function, then those of the linked ones.
    bool links_stage_in = false;
    bool stage_in_linked = false;
    std::vector<uint64_t> linked_keys;
    // Arm's Mali: what was found out about the kernel's barriers (group_parts::Rule); 0 = not looked at.
    std::atomic<uint8_t> group_rule{0};
    // The driver refused its shader (metal_runtime_refused_shader.inl): it is compiled in its other form from then on.
    std::atomic<bool> other_form{false};
    // Arm's Mali, MACHLATOR_PASS_OVERLAP: pass_overlap::Access bits; 0 = not looked at.
    std::atomic<uint8_t> memory_access{0};
    // particles::recognise: one of the kernels built before the start, and its key in their file.
    KernelKind kind = KernelKind::None;
    uint64_t pack_key = 0;
    bool dumped = false;          // already written to the shader dump dir (guarded by g_dump_mtx)
    uint64_t lib_key = 0;         // PSO library key (FNV-1a of stage/name/bitcode), 0 = not computed yet
    // FNV-1a of the SPIR-V words, 0 = not known. Half the functions of a large game are another one's shader under another
    // name (Palworld: 10000 functions of a file, 4759 shaders): what is built from the words alone is kept under this.
    uint64_t spv_hash = 0;
    char trace_tag[32];  // "<stage>:<hash12>[(stub)]", set once at creation (set_fn_trace_tag); "" = not set yet
};

// A .metallib file mapped read-only (newLibraryWithFile:). Its pages are the file's: the kernel drops and re-reads them
// as it needs, where a copy in the heap went to swap (RoboCop, 0.4.13 logs: ~2.8 GB of heap, nearly all swapped, while
// the game held its chunk libraries).
struct MappedMetallib {
    const uint8_t* data = nullptr;
    size_t size = 0;
    MappedMetallib() = default;
    MappedMetallib(const MappedMetallib&) = delete;
    MappedMetallib& operator=(const MappedMetallib&) = delete;
    ~MappedMetallib() {
        if (data) ::munmap(const_cast<uint8_t*>(data), size);
    }
};

struct MlrMTLLibrary : objc::ObjcObject {  // objc::make_object: `parsed` and `file` are destroyed with the library
    ParsedMetallib parsed;
    // Set: `parsed` holds no bitcode (parse_metallib copy_bitcode false); a function's bytes are read from here when
    // the game creates it (function_with_bitcode).
    std::shared_ptr<const MappedMetallib> file;
    // Set for a library made from Metal source: `parsed` holds no bitcode either, a function's bytes are put together from
    // the one copy of the text kept here (function_with_bitcode).
    std::unique_ptr<const msl::SourceText> source_text;
    // Made from a source with several functions: their names, and which of them the game took (msl::EntryHabit).
    std::vector<std::string> source_entries;
    uint64_t entries_taken = 0;
};

struct MlrMTLRenderPassColorAttachment : objc::ObjcObject {
    MlrMTLTexture* texture = nullptr;
    MlrMTLTexture* resolve_texture = nullptr;
    uint64_t load_action = 2;   // Clear
    uint64_t store_action = 1;  // Store
    uint64_t level = 0;
    uint64_t slice = 0;
    uint64_t depth_plane = 0;
    uint64_t resolve_level = 0;  // of resolve_texture
    uint64_t resolve_slice = 0;
    uint64_t depth_resolve_filter = 0;  // MTLMultisampleDepthResolveFilter: sample 0, min, max
    MTLClearColor clear_color{0.0, 0.0, 0.0, 1.0};
    double clear_depth = 1.0;
    uint32_t clear_stencil = 0;
};

struct MlrMTLRenderPassColorAttachmentArray : objc::ObjcObject {
    std::array<MlrMTLRenderPassColorAttachment*, 8> atts{};
};

struct MlrMTLRenderPassDescriptor : objc::ObjcObject {
    MlrMTLRenderPassColorAttachmentArray* color_attachments = nullptr;
    // MTLRenderPassDepthAttachmentDescriptor / MTLRenderPassStencilAttachmentDescriptor: same fields as a color
    // attachment (texture, level, slice, load/store, clearDepth, clearStencil), one object per descriptor.
    // Until 0.1.23 both were process-wide static objects that render passes never read: no 3D pass had depth.
    MlrMTLRenderPassColorAttachment* depth_attachment = nullptr;
    MlrMTLRenderPassColorAttachment* stencil_attachment = nullptr;
    uint64_t tile_width = 0;
    uint64_t tile_height = 0;
    uint64_t rt_width = 0;   // renderTargetWidth/Height: the render area (0 = the whole attachments)
    uint64_t rt_height = 0;
    void* visibility_buffer = nullptr;  // visibilityResultBuffer (occlusion queries: enc_set_visibility_result_mode)
    // renderTargetArrayLength: layered rendering ([[render_target_array_index]] picks the layer / 3D slice per
    // primitive). 0 / 1 = one layer.
    uint64_t rt_array_length = 0;
    uint64_t raster_samples = 0;  // defaultRasterSampleCount: of a pass without attachments
};

using darwin::placement::CompileCores;  // where a compile thread runs (darwin/thread_placement_logic.hpp)

// Attachment format signature of a render pass or PSO. A Vulkan pipeline is compatible with every render pass
// of the same signature (per-slot color formats, depth/stencil format, samples a pixel).
constexpr uint32_t kMaxColorAttachments = 8;
struct RtSignature {
    std::array<VkFormat, kMaxColorAttachments> color{};  // VK_FORMAT_UNDEFINED = slot unused
    VkFormat ds = VK_FORMAT_UNDEFINED;
    // Framebuffer fetch subpass (g_fb_fetch_on, set once a fragment function reads a color attachment): every color
    // attachment is also the input attachment of its index, in GENERAL layout, with a by-region self-dependency (and
    // the rasterization-order flag where the device has it). Part of render pass compatibility, so of the key too.
    bool fetch = false;
    uint32_t samples = 1;  // a pixel, the same for all attachments
    uint32_t color_count() const {
        uint32_t n = 0;
        for (uint32_t i = 0; i < kMaxColorAttachments; ++i) {
            if (color[i] != VK_FORMAT_UNDEFINED) n = i + 1;
        }
        return n;
    }
    std::array<uint32_t, kMaxColorAttachments + 1> key() const {
        std::array<uint32_t, kMaxColorAttachments + 1> k{};
        for (uint32_t i = 0; i < kMaxColorAttachments; ++i) k[i] = static_cast<uint32_t>(color[i]);
        // Depth / stencil formats are small numbers: the top byte is free.
        k[kMaxColorAttachments] = static_cast<uint32_t>(ds) | (fetch ? 0x80000000u : 0u) | (samples > 1 ? samples << 24 : 0u);
        return k;
    }
    bool operator==(const RtSignature& o) const {
        return color == o.color && ds == o.ds && fetch == o.fetch && samples == o.samples;
    }
};
// Color blend / write state of every slot of a PSO (graphics pipeline input besides shaders + signature), and the
// descriptor's alphaToCoverageEnabled (0.1.93: until then the setter was a silent no-op; Control's D3D layer sets it
// from D3D12 BlendState.AlphaToCoverageEnable). In a single-sampled pass it is a per-pixel cut at the driver's alpha
// threshold instead of drawing the transparent texels opaque.
struct BlendStates : std::array<VkPipelineColorBlendAttachmentState, kMaxColorAttachments> {
    bool alpha_to_coverage = false;
};

// Values of an MTLDepthStencilState (encoder state; applied as Vulkan dynamic state at draw time).
struct StencilFace {
    uint32_t cmp = 7;  // MTLCompareFunctionAlways (same numbering as VkCompareOp)
    uint32_t fail = 0, depth_fail = 0, pass = 0;  // MTLStencilOperation (same numbering as VkStencilOp)
    uint32_t read_mask = 0xFFFFFFFFu, write_mask = 0xFFFFFFFFu;
    bool active() const { return cmp != 7 || fail != 0 || depth_fail != 0 || pass != 0; }
    bool operator==(const StencilFace& o) const {
        return cmp == o.cmp && fail == o.fail && depth_fail == o.depth_fail && pass == o.pass &&
               read_mask == o.read_mask && write_mask == o.write_mask;
    }
};
struct DepthStencilValues {
    uint32_t depth_cmp = 7;  // Always
    bool depth_write = false;
    StencilFace front, back;
    bool operator==(const DepthStencilValues& o) const {
        return depth_cmp == o.depth_cmp && depth_write == o.depth_write && front == o.front && back == o.back;
    }
};

struct MlrMTLRenderPipelineColorAttachment : objc::ObjcObject {
    uint64_t pixel_format = 0;  // MTLPixelFormatInvalid
    bool blending_enabled = false;
    uint64_t rgb_blend_op = 0;
    uint64_t alpha_blend_op = 0;
    uint64_t src_rgb = 1;
    uint64_t dst_rgb = 0;
    uint64_t src_alpha = 1;
    uint64_t dst_alpha = 0;
    uint64_t write_mask = 0xF;
};

struct MlrMTLRenderPipelineColorAttachmentArray : objc::ObjcObject {
    std::array<MlrMTLRenderPipelineColorAttachment*, 8> atts{};
};

// MTLVertexDescriptor and its attribute / buffer-layout descriptors. The game (metal-cpp) gets the class with
// objc_lookUpClass("MTLVertexDescriptor"); until 0.1.15 that returned nil, every setFormat:/setStride: went to
// nil, pipelines had no vertex input and all [[attribute(n)]] stage-in vertex data (positions!) read as 0.
constexpr uint32_t kMtlMaxVertexSlots = 31;  // attributes[0..30], layouts[0..30] (= vertex buffer indices)
struct MlrMTLVertexAttributeDesc : objc::ObjcObject {
    uint64_t format = 0;  // MTLVertexFormatInvalid
    uint64_t offset = 0;
    uint64_t buffer_index = 0;
};
struct MlrMTLVertexBufferLayoutDesc : objc::ObjcObject {
    uint64_t stride = 0;
    uint64_t step_function = 1;  // MTLVertexStepFunctionPerVertex
    uint64_t step_rate = 1;
};
struct MlrMTLVertexAttributeArray : objc::ObjcObject {
    std::array<MlrMTLVertexAttributeDesc*, kMtlMaxVertexSlots> items{};
};
struct MlrMTLVertexLayoutArray : objc::ObjcObject {
    std::array<MlrMTLVertexBufferLayoutDesc*, kMtlMaxVertexSlots> items{};
};
struct MlrMTLVertexDescriptor : objc::ObjcObject {
    MlrMTLVertexAttributeArray* attrs = nullptr;
    MlrMTLVertexLayoutArray* layouts = nullptr;
};

// Vulkan vertex input state of a render PSO (built from its MTLVertexDescriptor at creation).
struct VertexInputState {
    std::vector<VkVertexInputBindingDescription> bindings;
    std::vector<VkVertexInputAttributeDescription> attrs;
    uint32_t dyn_stride_mask = 0;  // bindings with MTLBufferLayoutStrideDynamic (stride set per draw)
    std::string key;  // compact text form (PSO library token "V..."), also the interning key
};
constexpr uint32_t kZeroVertexBinding = 31;  // feeds shader inputs the descriptor leaves out (stride 0, zeros)

struct MlrMTLRenderPipelineDescriptor : objc::ObjcObject {
    MlrMTLFunction* vertex_fn = nullptr;
    MlrMTLFunction* fragment_fn = nullptr;
    MlrMTLRenderPipelineColorAttachmentArray* color_attachments = nullptr;
    uint64_t depth_pixel_format = 0;
    uint64_t stencil_pixel_format = 0;
    uint64_t sample_count = 1;
    bool rasterization_enabled = true;
    bool alpha_to_coverage = false;  // alphaToCoverageEnabled (BlendStates::alpha_to_coverage)
    bool alpha_to_one = false;       // alphaToOneEnabled: kept for the getter, not applied (logged when a game sets it)
    MlrMTLVertexDescriptor* vertex_desc = nullptr;  // owned copy (setVertexDescriptor: copies, like Metal)
    // Retained MTLLinkedFunctions of setVertexLinkedFunctions: / setFragmentLinkedFunctions: (nil = none). The vertex
    // ones hold the stage-in function of a Metal Shader Converter vertex function (links_stage_in); the fragment ones
    // are kept and answered, nothing uses them yet.
    objc::ObjcObject* vertex_linked = nullptr;
    objc::ObjcObject* fragment_linked = nullptr;
    // Tessellation state (used when vertex_fn is a post-tessellation vertex function; Metal defaults).
    uint64_t tess_partition = 0;      // MTLTessellationPartitionMode (Pow2)
    uint64_t tess_winding = 0;        // MTLWinding (Clockwise)
    uint64_t tess_factor_step = 0;    // MTLTessellationFactorStepFunction (Constant)
    uint64_t tess_factor_format = 0;  // MTLTessellationFactorFormat (Half)
    uint64_t tess_cp_index_type = 0;  // MTLTessellationControlPointIndexType (None)
    uint64_t tess_max_factor = 16;
    bool tess_factor_scale = false;
    bool mesh_part = false;  // of a mesh pipeline: dev_new_render_pso makes the state and leaves the build to meshdesc
};
namespace meshdesc {  // metal_runtime_mesh_desc.inl
struct Build;
struct Pipeline;
struct EncoderState;
}  // namespace meshdesc
namespace mesh_fallback {  // metal_runtime_mesh_fallback.inl
struct State;
}
// The object and mesh shader stages for barriers and render passes; 0 until the program makes its first mesh pipeline, and
// always without VK_EXT_mesh_shader.
std::atomic<VkPipelineStageFlags> g_mesh_stages{0};

struct FullCompileTicket;  // metal_runtime_pso_gpl.inl
struct GfxBuild;           // metal_runtime_pso_build.inl
struct PsoVariant;         // metal_runtime_rec_cmd_buffer.inl
namespace draw_merge { struct PsoState; }  // metal_runtime_rec_draw_merge.inl
struct MlrMTLRenderPipelineState : objc::ObjcObject {
    VkRenderPass render_pass = VK_NULL_HANDLE;
    VkPipelineLayout pipeline_layout = VK_NULL_HANDLE;  // g_fetch_pipeline_layout when `fetch`
    bool fetch = false;  // the fragment function reads color attachments (framebuffer fetch): set kFetchSet per draw
    bool writes_colour = false;  // its draws can change a colour attachment
    // The pipeline for the descriptor's formats. A background thread may still be building it after
    // newRenderPipelineState returned (metal_runtime_pso_compile_pool.inl): read through render_pso_main_pipeline().
    CompileSlot<VkPipeline> main;
    // Pipeline-library path (metal_runtime_pso_gpl.inl): `main` is the linked one and `optimized` the full compile that
    // a background thread publishes when it is done (it is preferred from then on). Both retired by the dtor.
    std::atomic<VkPipeline> optimized{VK_NULL_HANDLE};
    std::shared_ptr<FullCompileTicket>* full_compile = nullptr;  // that compile's way back here; null = none asked for
    // The full compile of a linked `main`, kept until the first draw with it asks for it (gpl_want_full_compile).
    std::atomic<GfxBuild*> full_wanted{nullptr};
    // How often an encoder took the linked pipeline since then: the full compiles wanted most are made first. 0 = `main` is
    // not a linked one, or nothing has drawn with it. Counted without a lock and without care for a lost one.
    std::atomic<uint32_t> linked_uses{0};
    // The pipelines for other pass formats, static depth clamp, points and lines, made at their first draw: a list that
    // only grows until the dtor (read without a lock, added to under g_pso_variant_mtx).
    std::atomic<PsoVariant*> variants{nullptr};
    RtSignature sig;  // attachment formats declared by the descriptor (render_pass / pipeline are built for it)
    MlrMTLFunction* vertex_fn = nullptr;
    MlrMTLFunction* fragment_fn = nullptr;
    bool rasterization_enabled = true;
    BlendStates blend{};  // per color slot; slots the descriptor leaves Invalid have writeMask 0
    const VertexInputState* vertex_input = nullptr;  // nullptr = no vertex buffers (vertex pulling only)
    // Post-tessellation vertex function: the pipeline is VS (generated) + TCS (generated) + TES (vertex_fn) + FS
    // with a patch list (metal_tess.hpp); built outside the pipeline libraries.
    bool tess = false;
    TessPipelineConfig tess_cfg{};
    uint32_t tess_cp_index_type = 0;  // MTLTessellationControlPointIndexType: 0 none, 1 UInt16, 2 UInt32
    // MACHLATOR_DRAW_MERGE: what its draws need to be merged; null = not looked at yet. Freed by the dtor.
    std::atomic<draw_merge::PsoState*> merge{nullptr};
    // A mesh pipeline: no vertex_fn, `main` stays empty, only drawMesh... draws with it. Freed by the dtor.
    meshdesc::Pipeline* mesh = nullptr;
};

struct GroupParts;  // metal_runtime_group_parts.inl
struct MlrMTLComputePipelineState : objc::ObjcObject {
    VkPipelineLayout pipeline_layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;  // default variant (8x8x1 workgroup); see compute_variant()
    MlrMTLFunction* fn = nullptr;          // translated SPIR-V uses SpecIds 0..2 for WorkgroupSize
    // The descriptor's MTLStageInputOutputDescriptor as specialization data (metal_shaders.hpp kStageInSpecBase):
    // UE4 hull kernels fetch their [[stage_in]] through it. Set before any variant is compiled.
    bool has_stage_in = false;
    uint32_t stage_in[kStageInSpecWords] = {};
    int64_t created_ns = 0;  // when the game created the state, for the log of a dispatch that waits (0 = not noted)
    // What its shader says of its thread group (GroupClass, metal_runtime_group_size.hpp); 0 = nothing, or not read.
    std::atomic<uint32_t> group_class{0};
    // Thread groups larger than the device allows, in parts: one entry for each size asked for.
    std::atomic<const GroupParts*> group_parts{nullptr};
    // Ray tracing pipelines only (rt::new_pipeline_state): the functions of the descriptor's MTLLinkedFunctions,
    // retained; a function's index + 1 is its id in function handles and tables.
    std::vector<MlrMTLFunction*>* rt_linked = nullptr;
    // R10 (docs/runtime-audit.md, 2026-11-30): the first kVariantSlots non-default threadgroup sizes compute_variant
    // returned, so that a dispatch finds its pipeline without g_cs_variant_mtx. Write-once: a slot is claimed by a CAS
    // of `key` from 0 to kVariantClaiming, `pipe` is written, then `key` is published (release). Only values that are in
    // g_cs_variants are cached, and compute_pso_dtor retires those, so the slots need no cleanup (a later PSO at this
    // address starts zeroed). Unused with legacy_record_paths.
    static constexpr uint32_t kVariantSlots = 4;
    static constexpr uint64_t kVariantClaiming = ~0ULL;
    struct VariantSlot {
        std::atomic<uint64_t> key{0};  // x | y << 21 | z << 42 (all >= 1), 0 = free
        uint64_t memory = 0;           // CsVariantKey::memory
        VkPipeline pipe = VK_NULL_HANDLE;
    } variant_slots[kVariantSlots];
};

struct MlrMTLTextureDescriptor : objc::ObjcObject {
    uint64_t texture_type = 2;  // 2D
    uint64_t pixel_format = 70; // RGBA8Unorm
    uint64_t width = 1;
    uint64_t height = 1;
    uint64_t depth = 1;
    uint64_t mipmap_level_count = 1;
    uint64_t array_length = 1;
    uint64_t sample_count = 1;
    uint64_t resource_options = 0;
    uint64_t usage = 1;
    bool allow_gpu_opt = true;
    uint32_t swizzle = kTexSwizzleIdentity;
};

struct MlrCAMetalLayer;
struct MlrCAMetalDrawable : objc::ObjcObject {
    MlrCAMetalLayer* layer = nullptr;
    MlrMTLTexture* texture = nullptr;
    uint32_t image_index = 0;
    uint64_t swap_gen = 0;  // g_swapchain_gen when image_index was acquired: present skips stale images
    uint64_t drawable_id = 0;
    VkSemaphore acquire_sem = VK_NULL_HANDLE;
    double presented_time = 0.0;  // set when the presenting command buffer completed
    // Composited drawable (drawableSize differs from the Android surface): `texture` is an offscreen image of
    // drawableSize that the game renders into; presenting copies it into swapchain image `image_index`,
    // scaled to fit (aspect kept) and centered, with black bars around it. See record_drawable_composite.
    bool composite = false;
    bool acquire_taken = false;  // composite: acquire_sem already waited on by a submitted command buffer
    bool shown = false;  // a committed command buffer presents it; else drawable_dtor gives its swapchain image back
    bool claimed = false;  // the first command buffer committed with it (cb_commit_now, atomic): no other presents it
    bool texture_retained = false;  // composite: holds a reference on `texture` (released by drawable_dtor)
    VkImage swap_image = VK_NULL_HANDLE;
    VkExtent2D swap_extent{};
};

struct MlrCAMetalLayer : objc::ObjcObject {
    MlrMTLDevice* device = nullptr;
    uint64_t pixel_format = 80;
    uint32_t width = 1920;
    uint32_t height = 1080;
    bool framebuffer_only = true;
    bool wants_edr = false;  // wantsExtendedDynamicRangeContent (HDR output: update_layer_hdr)
    // setColorspace: what encoding the frame holds (CGColorSpaceCreateWithName). Pq: already HDR10 code values
    // (BT.2020, ST 2084), copied as they are into an HDR10 swapchain or tone-mapped to SDR (update_layer_hdr).
    frameworks::CgTransfer transfer = frameworks::CgTransfer::Unknown;
    void* colorspace = nullptr;  // what -setColorspace: was given (colour spaces are never freed)
    void** delegate = nullptr;   // weak slot of CALayer's delegate (its address outlives the layer), made when set
};

struct MlrMTLCommandQueue : objc::ObjcObject {
    std::atomic<bool> used;  // it has given a command buffer (queue_command_buffer); objects are allocated zeroed
};

struct VisQueryPool;  // occlusion queries (metal_runtime_rec_encoder_types.inl)

// The VkCommandBuffer a Metal command buffer records into. With MACHLATOR_JOIN_PASSES (pass_join, metal_runtime_rec_pass_join.inl)
// the render pass of an ended encoder may still be open in it, for the next encoder to go on with. Whoever takes the handle
// to record anything ends that pass first, so nobody else has to know; comparing and assigning touch nothing. In the same way
// the barrier behind the dispatches of an ended compute encoder is only owed (metal_runtime_compute_run.hpp).
void cenc_finish_dispatch(VkCommandBuffer cmd);  // metal_runtime_rec_draw_dispatch.inl
struct CmdHandle {
    VkCommandBuffer raw = VK_NULL_HANDLE;
    bool left_open = false;
    bool owes = false;
    operator VkCommandBuffer() {
        if (__builtin_expect(left_open, 0)) {
            left_open = false;
            vkCmdEndRenderPass(raw);
        }
        if (__builtin_expect(owes, 0)) {
            owes = false;
            cenc_finish_dispatch(raw);
        }
        return raw;
    }
    CmdHandle& operator=(VkCommandBuffer c) {
        raw = c;
        left_open = false;
        owes = false;
        return *this;
    }
    bool operator==(VkCommandBuffer c) const { return raw == c; }
    bool operator!=(VkCommandBuffer c) const { return raw != c; }
};

struct SurfaceDraw {  // metal_runtime_surface_picture.inl
    MlrMTLTexture* tex;  // retained
    std::shared_ptr<SurfacePicture> picture;
};
struct Bg3Frame;  // metal_runtime_bg3fx.inl
struct MlrMTLCommandBuffer : objc::ObjcObject {
    Bg3Frame* bg3 = nullptr;  // the passes of Baldur's Gate 3 followed in this command buffer (bg3fx); null otherwise
    CmdHandle cmd;
    // The pass left open in cmd (CmdHandle::left_open): its render area, layers, attachment slots, and with pass_overlap the
    // pass that waits for the fragment work before it, if this one did not.
    VkRect2D open_area{};
    uint32_t open_layers = 0;
    RtSignature open_sig{};
    VkRenderPass open_overlap_again = VK_NULL_HANDLE;
    VkSemaphore acquire_sem = VK_NULL_HANDLE;
    VkSemaphore render_done_sem = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    MlrCAMetalDrawable* pending_present = nullptr;
    bool swapchain_transitioned = false;
    // Set on the present worker's command buffer for -[CAMetalDrawable present] (drawable_present_worker): the
    // commit does not wait for the frame before on the GPU (in_flight). That wait paces the game's render thread;
    // on the single present worker it would hold back this present and every drawable queued behind it.
    bool skip_in_flight_wait = false;
    // Set by commit (or when a sub-encoder's recording ended) while other threads may still be encoding into the buffer
    // (args_take_block, adopt_cb_transient read it): atomic since 2026-12-09.
    std::atomic<bool> committed{false};
    bool sync_taken = false;  // enqueue_completion took its g_cbsync entry (guarded by g_cbsync_mtx)
    // Render encoder whose fixed-function state was last sent to `cmd` (guarded by this target's RecGuard or
    // g_vk_cmd_mtx held exclusively): another encoder or an internal pass recording into `cmd` in between means the
    // state must be re-sent.
    const void* raster_owner = nullptr;
    bool graphics_desc_bound = false;
    bool compute_desc_bound = false;
    // Push constants last sent to `cmd` with the shared pipeline layout (push_shared_constants_locked,
    // metal_runtime_core_state.inl): bytes [0, pc_known) of parts' pc_sent, while pc_cmd is `cmd` and pc_epoch is the
    // current g_pc_epoch. pc_known is also cleared wherever graphics_desc_bound / compute_desc_bound are (a new recording,
    // vkCmdExecuteCommands, internal passes and engines that record with entry points of their own). Same guard as
    // raster_owner.
    VkCommandBuffer pc_cmd = VK_NULL_HANDLE;
    uint64_t pc_epoch = 0;
    uint32_t pc_known = 0;
    int32_t cur_prim_topology = -1;
    int32_t cur_prim_restart = -1;
    FetchOrder fetch_order{};  // of the fetch pass being recorded (fetch_order_locked)
    // A draw without rasterization was recorded (its vertex function writes memory) and no barrier since that a vertex
    // function's reads wait for (icb::render_memory_barrier).
    bool vertex_writes = false;
    // A dispatch was recorded into `cmd` and its writes are not yet made visible to non-compute consumers (draws,
    // copies, indirect arguments, the host): see flush_compute_writes_locked.
    bool compute_finish_pending = false;
    // Blit-encoder buffer copies / fills were recorded into `cmd` and their writes are not yet made visible to
    // non-transfer consumers (flush_compute_writes_locked records that barrier). xfer: GPU address ranges they
    // read / wrote since the last barrier in front of a transfer; a further buffer copy whose ranges overlap none of
    // them needs no barrier (see xfer_begin_locked). Same guard as compute_finish_pending. A block of its own
    // (metal_runtime_cmd_parts.hpp): none = an empty table.
    bool xfer_pending = false;
    cmd_parts::Part<XferRanges> xfer;
    VkImage last_upload_image = VK_NULL_HANDLE;  // statistics: destination of the previous buffer->texture copy
    // Open run of blit-encoder buffer -> texture uploads (upload_run_close_locked): consecutive uploads into one
    // image share one pair of layout transitions instead of a pair each. Inside this command buffer upload_image
    // stays in TRANSFER_DST_OPTIMAL until the run is closed; its tracked layout (vk_img.current_layout) already
    // says upload_home, which is what the image is in for every command buffer that runs before or after this one.
    // parts' upload_boxes: the regions the run wrote (the first upload_n of them), so that a copy overlapping an earlier
    // one starts a new run (ordered by its transitions) instead of racing it. Same guard as compute_finish_pending.
    VkImage upload_image = VK_NULL_HANDLE;
    VkImageLayout upload_home = VK_IMAGE_LAYOUT_UNDEFINED;
    uint32_t upload_mips = 1, upload_layers = 1;
    VkImageAspectFlags upload_aspect = VK_IMAGE_ASPECT_COLOR_BIT;  // every aspect of upload_image's format
    uint8_t upload_n = 0;
    struct UploadBox {
        uint32_t mip, layer;
        int32_t x0, y0, z0, x1, y1, z1;
    };
    static constexpr uint32_t kUploadBoxes = 16;
    // Copies out of textures into buffers noted and not recorded yet (metal_runtime_readback_run.hpp,
    // readback_run_close_locked). Made at the first one, freed with the command buffer. Never open together with a run of
    // uploads or with compute_finish_pending / xfer_pending: its first copy flushes those, and each of them closes it.
    // Same guard as compute_finish_pending.
    ReadbackRun<VkBufferImageCopy>* readback = nullptr;
    // IOSurfaces it draws into that OpenGL shows (metal_runtime_surface_picture.inl): made at the first one, freed like that.
    std::vector<SurfaceDraw>* surface_draws = nullptr;
    bool readback_open() const { return readback && !readback->empty(); }
    uint32_t swap_passes = 0;  // render passes targeting a swapchain image in this command buffer
    // Something was recorded into `cmd` (or an earlier chunk) with a swapchain image's own handles: a pass into it, a
    // copy, a resolve. swap_direct_gen: g_swapchain_gen then. A commit after that swapchain is gone submits nothing
    // (cb_swapchain_gone). swap_direct_open: counted in g_swap_direct_open until the commit or the dtor. Written under
    // the recording lock, like swap_passes.
    bool swap_direct = false;
    bool swap_direct_open = false;
    uint64_t swap_direct_gen = 0;
    // Render pass statistics: encoders opened since the last render pass of this command buffer ended (0 = the
    // next pass directly follows it) and that pass's attachment hash.
    uint32_t enc_since_rp = 1;
    uint64_t last_rp_att_hash = 0;
    pass_overlap::Chain overlap_chain{};  // Mali: may the next pass's vertex work go beside this one's fragments
    // Pipeline state last added to this command buffer's fault trace (trace_cb collapses repeats anyway): repeated
    // binds of one PSO skip the trace's string building and lock. Atomic: parallel sub-encoders share the buffer.
    std::atomic<const void*> last_traced_pso{nullptr};
    // GPU completion tracking (see "GPU completion tracking"): submission sequence number (0 = never
    // submitted), MTLCommandBufferStatus and CLOCK_MONOTONIC submit / completion times.
    uint64_t submit_seq = 0;
    uint32_t trail_id = 0;  // draw trail: its number there (0 = it has no render pass, or the trail is off)
    std::atomic<bool> cube_traced{false};  // cube_trace logged work of this command buffer: its commit is logged too
    // staging_check (diagnostic, metal_runtime_mem_resources.inl): buffer -> texture uploads of this command buffer
    // whose source bytes are hashed at commit and again once the GPU has finished. Appended while recording (under
    // the recording lock), read by the commit and then by the completion thread only.
    struct StagingCheck {
        const uint8_t* bytes = nullptr;
        uint64_t len = 0;
        uint64_t hash_commit = 0;
        const void* buf = nullptr;  // the MlrMTLBuffer (an address only: it may be gone by completion)
        VkBuffer vk_buf = VK_NULL_HANDLE;
        uint64_t tex_id = 0;
        VkImage img = VK_NULL_HANDLE;
        uint32_t level = 0, layer = 0, w = 0, h = 0;
        uint64_t soff = 0;            // offset of the copy in the buffer
        uint64_t present_encode = 0;  // g_present_count when the copy was encoded
        uint64_t present_commit = 0;  // ... and when its command buffer was committed
        uint64_t hash_game = 0;       // at the game's own -commit, where the command buffer may be held (at_game)
        bool at_game = false;
        uint32_t piece = 0;           // the hashes are of pieces of so many bytes, not of all of it (staging_check::digest)
    };
    std::vector<StagingCheck> staging_checks;
    // Buffers this command buffer copies into for the CPU to read back (host_read_note_write, under the recording lock;
    // each kept alive until completion). Stamped with the submission number at commit (host_read_on_commit).
    std::vector<MlrMTLBuffer*> host_read_writes;
    std::atomic<uint32_t> status{0};
    // What it holds, for copy_wait_needed: texture -> texture copies, and whether there is anything else. Anything else that
    // goes into it, and everybody who is to be told when it is done, calls note_other_work.
    std::atomic<uint32_t> tex_copies{0};
    std::atomic<bool> other_work{false};
    // For queue_ahead (metal_runtime_submit_queue_ahead.inl): it has a compute encoder; a render pass; anything but dispatches
    // without textures (a render pass, a blit, ray tracing or MetalFX encoder, a texture given to a kernel, a wait for an event).
    // apart: it is compute work of a second MTLCommandQueue and has no place in the order of the others (set by its commit).
    // goes_on: it went to the driver in one vkQueueSubmit with the next one (cb_commit_joined).
    std::atomic<bool> has_compute{false}, has_render{false}, beyond_compute{false};
    bool apart = false, goes_on = false;
    submit_note::ShowNote shown;  // what it shows a frame with (present_up::record), for the report of a stopped GPU
    std::atomic<bool> wait_left_out{false};  // a -waitUntilCompleted returned early: the game is told it is completed
    bool finished_counted = false;  // it is one of g_cb_finished_alive (cb_recording_done, cmd_buffer_dtor)
    // Compression draws that are spared if the texture goes without the level (bake_skip.hpp). A block of its own: none =
    // nothing was drawn that could be spared, which is every command buffer of most games.
    cmd_parts::Part<ScratchDraws> scratch;
    friend void note_other_work(MlrMTLCommandBuffer* cb) {
        if (!cb) return;
        cb->other_work.store(true, std::memory_order_relaxed);
        cb->chunk_work.store(true, std::memory_order_relaxed);
    }
    friend void note_beyond_compute(MlrMTLCommandBuffer* cb) {
        if (cb) cb->beyond_compute.store(true, std::memory_order_relaxed);
    }
    OpenCmdBufs::Entry open{};    // open_cmdbufs.hpp: released objects wait for it until it is committed
    uint64_t enqueue_serial = 0;  // its place in the queue's order: set by -enqueue, else by -commit (enqueue_order)
    const void* queue = nullptr;  // the MTLCommandQueue that made it (an address only: for the order above)
    std::atomic<int64_t> gpu_start_ns{0};  // when the GPU began it, as far as the CPU can tell (completion thread)
    int64_t submit_ns = 0;
    // When the last vkQueueSubmit of this command buffer returned (0 = not submitted): the earliest the GPU can have
    // started on it. submit_ns is taken when commit got its submission number (g_submit_mtx), before the init batch,
    // the queue lock and the driver; for a commit in recording mode (2026-11-30) after its vkEndCommandBuffer, so the
    // "recording lock" share of a GPU gap then includes the end of recording and the wait for g_submit_mtx.
    int64_t queued_ns = 0;
    // Compute dispatches of >= kHeavyDispatchGroups groups recorded into this command buffer (under its RecGuard):
    // the only work split_cmd_buf_after_heavy_compute_locked can move into submissions of its own.
    uint32_t heavy_dispatches = 0;
    // MTLEvents (mtl_events, metal_runtime_submit_event_order.inl). ev_uses: the signals and waits encoded so far, null = none.
    // chunk_n: VkCommandBuffers ended so far (CmdOwnedHandles::prior_cmds); chunks_sent: of those, submitted ahead of the
    // rest. acquire_waited: one of them waited for the swapchain image. chunk_work: something was encoded since the last
    // cut (note_other_work, and the texture copies that do not call it).
    std::vector<EventUse>* ev_uses = nullptr;
    uint32_t chunk_n = 0;
    uint32_t chunks_sent = 0;
    bool acquire_waited = false;
    std::atomic<bool> chunk_work{false};
    std::atomic<int64_t> complete_ns{0};
    // GPU timing: this command buffer records per-unit timestamps (sampled frames only, see "GPU timing").
    bool profiled = false;
    bool timed_for_faults = false;  // it does so only because GPU faults were seen lately (watch_for_faults)
    // Measurement M3 (docs/optimization-audit-4.md, "GPU gaps" log line): when the game created this command buffer
    // and called commit, from which thread, the recording-lock waits of all threads by then, and whether it presents.
    int64_t created_ns = 0;
    int64_t commit_call_ns = 0;      // top of cb_commit
    bool signals_event = false;      // encodeSignalEvent:value: of a shared event was encoded ("GPU polls", gpu_polls_commit)
    int64_t commit_unlocked_ns = 0;  // after the frame-generation plan, before the recording lock
    uint64_t lock_wait_at_commit_ns = 0;
    int32_t commit_tid = 0;
    bool presents = false;
    // Recording target state (this object is either a primary command buffer or the recording wrapper of a parallel
    // sub-encoder's secondary): the pool `cmd` (and the primary's earlier chunks) come from, owned by this target
    // alone, and the lock recording threads hold in shared mode of g_vk_cmd_mtx (RecGuard). The object is calloc'ed
    // by the ObjC runtime: an all-zero std::mutex is a valid unlocked mutex on bionic.
    VkCommandPool pool = VK_NULL_HANDLE;
    std::mutex rec_mtx;

    // --- Phase 2 item 4 (docs/runtime-audit.md R3, R10; 2026-11-30). Zero (calloc) = empty. ---
    // Args ring block of this recording target (alloc_args_ring): bytes [args_off, args_end) of the chunk mapped at
    // args_host (device address args_bda, buffer args_buf) are free. Filled without a lock by the one thread that records
    // into the target (as Metal requires of an encoder); a new block is taken under g_bindless_mtx. args_next: size of the
    // next block (16 KiB, doubling up to 256 KiB, so a command buffer with a few draws does not hold a large block).
    uint8_t* args_host = nullptr;
    uint64_t args_bda = 0;
    VkBuffer args_buf = VK_NULL_HANDLE;
    VkDeviceSize args_off = 0, args_end = 0;
    VkDeviceSize args_next = 0;
    // Args ring chunks (by buffer handle: a chunk is freed only with no reference left, so a handle cannot be reused
    // while listed here) that recording targets of this command buffer took blocks from (the command buffer itself and
    // its parallel sub-encoders): one reference each (ArgsChunk::open), dropped once this command buffer has its
    // submission number or dies uncommitted (args_release_refs). Guarded by g_bindless_mtx. In the object and not in
    // `parts`: the commit drops them after the submission, when the completion thread may have let go of `parts`
    // already (metal_runtime_args_refs.hpp).
    static constexpr uint32_t kArgsRefs = 8;
    args_refs::List<VkBuffer, kArgsRefs> args_chunks{};
    // GPU fault trace (trace_cb): the shaders bound, appended here instead of in a map under g_trace_mtx. trace_busy
    // serialises the parallel sub-encoders of this command buffer, which append from their own threads. Taken (and
    // freed) by trace_submit, or by cmd_buffer_dtor for a command buffer never committed.
    std::string* trace = nullptr;
    std::atomic<bool> trace_busy{false};
    // Objects kept alive until completion (adopt_cb_transient): the first kKeepInline without a lock (a slot is claimed
    // with keep_n.fetch_add) in parts' keep_inline, any further ones in g_cbsync[cb].keep. Released by the completion
    // thread, or by cmd_buffer_dtor for a command buffer never committed.
    static constexpr uint32_t kKeepInline = 24;
    std::atomic<uint32_t> keep_n{0};
    // The tables only the recording needs, in a block of their own (metal_runtime_cmd_parts.hpp): made at the first use
    // of any of them, freed when the GPU has finished the command buffer (cb_recording_done) or with the object. That can
    // be right after the submission: the committing thread uses nothing of it from there on. They
    // were 1128 of the object's 4904 bytes, the two blocks above (`xfer`, `scratch`) 3024 more, and an object that a
    // thread without an autorelease pool made stays until that thread ends.
    struct RecordingParts {
        // The push constants last sent: see pc_known.
        alignas(8) uint8_t pc_sent[256];
        // The regions of the open run of uploads: see upload_n.
        UploadBox upload_boxes[kUploadBoxes];
        // Its render passes and copies, in numbers, for the fault report. Guarded by the recording lock.
        submit_note::WorkNote work;
        // See keep_n.
        objc::ObjcObject* keep_inline[kKeepInline];
        // The last two buffers a blit kept (keep_for_cb): a buffer already kept is not kept again (a kept buffer cannot
        // be freed, so its address stays unique). Guarded by the recording lock.
        const void* blit_kept[2];
    };
    cmd_parts::Part<RecordingParts> parts;
    // Occlusion queries (vis_pool_begin_locked): this command buffer's query pool (owned by the render encoder that
    // took it, which gives it back once the command buffer completed) and its next unreserved query. Guarded by this
    // command buffer's recording lock (render passes begin under it). Zero (calloc) = none.
    VisQueryPool* vis_pool = nullptr;
    uint32_t vis_pool_next = 0;
    // Diagnostics: the visibility-result slots this command buffer writes (buffer retained, offset), read on the CPU
    // when it completed (vis_check_on_complete: how many say 0). Owned; filled under the recording lock, read by the
    // completion thread after commit.
    std::vector<std::pair<MlrMTLBuffer*, uint64_t>>* vis_check = nullptr;
    mesh_fallback::State* mesh_work = nullptr;  // its mesh draws as compute work (metal_runtime_mesh_fallback.inl); null: none
};
// A finished command buffer may stay in memory for the rest of the run (metal_runtime_cmd_parts.hpp), 768 bytes of it on
// arm64: a table that only the recording needs belongs in RecordingParts or in a block of its own, not in the object.
static_assert(sizeof(MlrMTLCommandBuffer) <= 1024, "MlrMTLCommandBuffer grew: put recording tables into its blocks");

// Layout shared with air_lower.hpp (kStageArgsGridOffset == offsetof(grid_size)).
struct StageArgs {
    uint64_t buffers[32]{};
    uint32_t textures[64]{};
    uint32_t samplers[16]{};
    uint32_t grid_size[4]{};  // compute dispatchThreads: threads outside the grid exit (0 = no clip)
    // Read-only buffer view words of buffers[] (rbuf_views(): render stages only; 0 = no view). Uploaded only when
    // the feature is on (stage_args_bytes).
    uint32_t buf_views[32]{};
    uint32_t textures_hi[64]{};  // [[texture(64..127)]]; uploaded only once the game bound one (g_high_textures)
    uint32_t& texture(uint64_t idx) { return idx < 64 ? textures[idx] : textures_hi[idx - 64]; }
};
static_assert(offsetof(StageArgs, textures_hi) == kStageArgsHighTexOffset, "StageArgs layout must match the translator");
inline std::atomic<bool> g_high_textures{false};
inline void note_high_texture(uint64_t idx, uint32_t slot) {
    if (idx >= 64 && slot != 0 && !g_high_textures.load(std::memory_order_relaxed)) {
        g_high_textures.store(true, std::memory_order_release);
    }
}
static_assert(offsetof(StageArgs, grid_size) == 576 && offsetof(StageArgs, buf_views) == kStageArgsViewOffset,
              "StageArgs layout must match the AIR->SPIR-V translator");
// Since shader cache v38 the shaders take buffers[0 .. kPcInlineBufs) from the push constants (PushConstantsData
// bufs_a / bufs_b, copied from the encoder's StageArgs at every draw / dispatch) and never read those slots from the
// table. Only a change of what they do read from it -- the other buffer slots, textures, samplers, the grid size --
// needs a new copy of the table in the args ring. The per-draw constant buffers of the game sit in the low slots, so
// before 0.1.118 a draw that only moved one of them still uploaded 592 bytes per stage to a fresh address, and every
// compute dispatch uploaded its table unconditionally. "StageArgs tables" in the log counts the uploads.
inline bool stage_args_slot_in_table(uint64_t idx) { return idx >= kPcInlineBufs; }  // uploads: kHotStageArgsUploads
