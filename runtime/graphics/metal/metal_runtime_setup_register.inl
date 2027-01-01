// metal_runtime.cpp, part: register_metal_framework.
// Class and selector registration and the start-up of the Metal runtime.
// Included by metal_runtime.cpp inside namespace machlator::gfx::metal, at this point of the file: one translation unit,
// so everything above in metal_runtime.cpp and its earlier parts is visible here (docs/runtime-audit.md,
// phase 5: split without changing the compiled code).

// -[CAMetalDrawable present]: UE4's FMetalViewport::Present (Mac) blits its back buffer into the drawable and calls
// [drawable present] from that command buffer's completed handler (thread mlr-mtl-done), never presentDrawable:.
// Here a present is a command buffer that waits for the drawable's swapchain image and presents it, so the drawable
// is handed to a worker thread that makes and commits one (the commit normally waits for the frame before on the
// GPU, which the completion thread must not; this worker skips that wait - skip_in_flight_wait - so one drawable
// waiting does not hold back the next ones). The GPU work that wrote the drawable is complete by then, so no
// ordering is lost.
namespace drawable_present_worker {
std::mutex g_mtx;
std::condition_variable g_cv;
std::deque<MlrCAMetalDrawable*> g_queue;  // retained drawables, guarded by g_mtx
bool g_started = false;                   // guarded by g_mtx
std::atomic<uint64_t> g_presented{0};

void run() {
    pthread_setname_np(pthread_self(), "mlr-drw-present");
    machlator::darwin::apply_runtime_thread_policy("present");  // docs/runtime-audit.md D4
    MlrMTLCommandQueue* queue = static_cast<MlrMTLCommandQueue*>(dev_new_command_queue(nullptr, nullptr));
    for (;;) {
        MlrCAMetalDrawable* d = nullptr;
        {
            std::unique_lock lock(g_mtx);
            g_cv.wait(lock, [] { return !g_queue.empty(); });
            d = g_queue.front();
            g_queue.pop_front();
        }
        {
            objc::AutoreleasePoolScope pool;
            auto* cb = static_cast<MlrMTLCommandBuffer*>(queue_command_buffer(queue, nullptr));
            if (cb) {
                cb->skip_in_flight_wait = true;
                cb_present_drawable(cb, nullptr, d);
                cb_commit(cb, nullptr);
            }
        }
        if (g_presented.fetch_add(1, std::memory_order_relaxed) == 0) {
            MLR_LOGI(kTag, "-[CAMetalDrawable present]: first drawable presented through the present worker");
        }
        objc::release_object(d);
    }
}

void enqueue(MlrCAMetalDrawable* d) {
    if (!d) return;
    objc::retain_object(d);
    std::lock_guard lock(g_mtx);
    if (!g_started) {
        g_started = true;
        std::thread(run).detach();
    }
    g_queue.push_back(d);
    g_cv.notify_one();
}
}  // namespace drawable_present_worker

void present_from_own_thread(bool on) { limit_at_present::g_on.store(on, std::memory_order_relaxed); }

void register_metal_framework(loader::SymbolResolver& resolver, vk::VkContext* vk_ctx) {
    g_vk = vk_ctx;
    // Before any render pass exists: with barriers between chunks every render pass carries a self-dependency.
    init_indexed_draw_split(g_debug_opts);
    if (g_vk) install_push_constant_reuse();
    if (g_vk && g_debug_opts.perf_diagnostics) install_vk_call_accounting();
    log_format_capabilities();
    storage_write_selftest();
    key_pipeline_cache_by_driver();
    if (g_vk && !g_debug_opts.pipeline_cache_path.empty()) {
        open_pipeline_cache();
        loops::open();
        open_function_index();
        open_known_sources();
        open_recent_functions();
        if (g_perf_diag && g_vk->supports_executable_stats()) load_hot_pipelines();
    }
    objc::ObjcClass* nsobj = objc::lookup_class("NSObject");
    // -device: every Metal object made by a device answers it with that device (MTLCommandBuffer, MTLCommandEncoder,
    // MTLFunction, MTLPipelineState, ... all declare it). Godot's Metal driver creates its argument buffers with
    // encoder.device: with nil there, everything its shaders read was zero (Slay the Spire 2, Godot 4.5.1). It does not
    // look at the object, so an encoder's needs no MLR_ENC_IMP. The classes not named below register their own.
    const auto register_device_selector = [](objc::ObjcClass* c) {
        objc::register_method(c, "device",
            ::machlator::x86::host_fn(+[](objc::ObjcObject*, objc::SEL) -> void* { return g_default_device; }));
    };

    g_cls_device = objc::register_class("MlrMTLDevice", nsobj, sizeof(MlrMTLDevice));
    objc::register_method(g_cls_device, "name", ::machlator::x86::host_fn(&dev_name));
    objc::register_method(g_cls_device, "registryID", ::machlator::x86::host_fn(&dev_registry_id));
    objc::register_method(g_cls_device, "newCommandQueue", ::machlator::x86::host_fn(&dev_new_command_queue));
    objc::register_method(g_cls_device, "newCommandQueueWithMaxCommandBufferCount:", ::machlator::x86::host_fn(&dev_new_command_queue_max));
    objc::register_method(g_cls_device, "supportsFamily:", ::machlator::x86::host_fn(&dev_supports_family));
    objc::register_method(g_cls_device, "supportsFeatureSet:", ::machlator::x86::host_fn(&dev_supports_feature_set));
    // Variable rasterization rate maps are not translated (no Vulkan fragment-shading-rate path): NO, as an Intel Mac
    // answers. Unity 6 asks at device caps (SoC 0.1.100).
    objc::register_method(g_cls_device, "supportsRasterizationRateMapWithLayerCount:",
                          ::machlator::x86::host_fn(+[](objc::ObjcObject*, objc::SEL, uint64_t) -> bool { return false; }));
    objc::register_method(g_cls_device, "setShouldMaximizeConcurrentCompilation:",
                          ::machlator::x86::host_fn(&dev_set_should_max_concurrent_compile));
    objc::register_method(g_cls_device, "shouldMaximizeConcurrentCompilation",
                          ::machlator::x86::host_fn(&dev_should_max_concurrent_compile));
    objc::register_method(g_cls_device, "maximumConcurrentCompilationTaskCount",
                          ::machlator::x86::host_fn(&dev_max_concurrent_compile_tasks));
    objc::register_method(g_cls_device, "recommendedMaxWorkingSetSize", ::machlator::x86::host_fn(&dev_max_working_set));
    objc::register_method(g_cls_device, "currentAllocatedSize", ::machlator::x86::host_fn(&dev_cur_alloc));
    objc::register_method(g_cls_device, "maxBufferLength", ::machlator::x86::host_fn(&dev_max_buf_len));
    objc::register_method(g_cls_device, "maxThreadgroupMemoryLength", ::machlator::x86::host_fn(&dev_max_tg_mem));
    objc::register_method(g_cls_device, "maxThreadsPerThreadgroup", ::machlator::x86::host_fn(&dev_max_threads_tg));
    objc::register_method(g_cls_device, "hasUnifiedMemory", ::machlator::x86::host_fn(&dev_has_unified_memory));
    objc::register_method(g_cls_device, "isUnifiedMemory", ::machlator::x86::host_fn(&dev_has_unified_memory));
    objc::register_method(g_cls_device, "isLowPower", ::machlator::x86::host_fn(&dev_ret_false));
    objc::register_method(g_cls_device, "isHeadless", ::machlator::x86::host_fn(&dev_ret_false));
    objc::register_method(g_cls_device, "isRemovable", ::machlator::x86::host_fn(&dev_ret_false));
    objc::register_method(g_cls_device, "argumentBuffersSupport", ::machlator::x86::host_fn(&dev_arg_buf_tier));
    objc::register_method(g_cls_device, "maxArgumentBufferSamplerCount", ::machlator::x86::host_fn(&dev_max_arg_samplers));
    objc::register_method(g_cls_device, "readWriteTextureSupport", ::machlator::x86::host_fn(&dev_rw_tex_tier));
    objc::register_method(g_cls_device, "areProgrammableSamplePositionsSupported", ::machlator::x86::host_fn(&dev_ret_false));
    objc::register_method(g_cls_device, "areRasterOrderGroupsSupported", ::machlator::x86::host_fn(&dev_ret_false));
    objc::register_method(g_cls_device, "isDepth24Stencil8PixelFormatSupported", ::machlator::x86::host_fn(&dev_ret_false));
    objc::register_method(g_cls_device, "areBarycentricCoordsSupported", ::machlator::x86::host_fn(&dev_ret_false));
    objc::register_method(g_cls_device, "supportsShaderBarycentricCoordinates", ::machlator::x86::host_fn(&dev_ret_false));
    objc::register_method(g_cls_device, "isBCTextureCompressionSupported", ::machlator::x86::host_fn(&dev_ret_true));
    objc::register_method(g_cls_device, "supportsBCTextureCompression", ::machlator::x86::host_fn(&dev_ret_true));
    objc::register_method(g_cls_device, "supports32BitFloatFiltering", ::machlator::x86::host_fn(&dev_ret_true));
    objc::register_method(g_cls_device, "supports32BitMSAA", ::machlator::x86::host_fn(&dev_ret_true));
    objc::register_method(g_cls_device, "supportsPullModelInterpolation", ::machlator::x86::host_fn(&dev_ret_false));
    objc::register_method(g_cls_device, "supportsQueryTextureLOD", ::machlator::x86::host_fn(&dev_ret_true));
    objc::register_method(g_cls_device, "supportsRaytracing", ::machlator::x86::host_fn(&dev_supports_raytracing));
    objc::register_method(g_cls_device, "supportsDynamicLibraries", ::machlator::x86::host_fn(&dev_ret_false));
    objc::register_method(g_cls_device, "supportsRenderDynamicLibraries", ::machlator::x86::host_fn(&dev_ret_false));
    objc::register_method(g_cls_device, "supportsFunctionPointers", ::machlator::x86::host_fn(&dev_ret_false));
    objc::register_method(g_cls_device, "supportsPrimitiveMotionBlur", ::machlator::x86::host_fn(&dev_ret_false));
    objc::register_method(g_cls_device, "supportsCounterSampling:", ::machlator::x86::host_fn(&dev_ret_false));
    objc::register_method(g_cls_device, "supportsVertexAmplificationCount:", ::machlator::x86::host_fn(&dev_ret_false));
    objc::register_method(g_cls_device, "supportsTextureSampleCount:", ::machlator::x86::host_fn(&dev_supports_sample_count));
    objc::register_method(g_cls_device, "minimumLinearTextureAlignmentForPixelFormat:", ::machlator::x86::host_fn(&dev_min_align));
    objc::register_method(g_cls_device, "minimumTextureBufferAlignmentForPixelFormat:", ::machlator::x86::host_fn(&dev_min_align));
    objc::register_method(g_cls_device, "newBufferWithLength:options:", ::machlator::x86::host_fn(&dev_new_buffer_len));
    objc::register_method(g_cls_device, "newBufferWithBytes:length:options:", ::machlator::x86::host_fn(&dev_new_buffer_bytes));
    objc::register_method(g_cls_device, "newBufferWithBytesNoCopy:length:options:deallocator:", ::machlator::x86::host_fn(&dev_new_buffer_no_copy));
    objc::register_method(g_cls_device, "heapBufferSizeAndAlignWithLength:options:", ::machlator::x86::host_fn(&dev_heap_size_and_align));
    objc::register_method(g_cls_device, "heapTextureSizeAndAlignWithDescriptor:", ::machlator::x86::host_fn(&dev_heap_tex_size_and_align));
    objc::register_method(g_cls_device, "newFence", ::machlator::x86::host_fn(&dev_new_opaque_obj));
    objc::register_method(g_cls_device, "newEvent", ::machlator::x86::host_fn(&mtl_events::new_event));
    objc::register_method(g_cls_device, "newTextureWithDescriptor:", ::machlator::x86::host_fn(&dev_new_texture));
    objc::register_method(g_cls_device, "newDefaultLibrary", ::machlator::x86::host_fn(&dev_new_default_library));
    objc::register_method(g_cls_device, "newDefaultLibraryWithBundle:error:", ::machlator::x86::host_fn(&dev_new_default_library_bundle));
    objc::register_method(g_cls_device, "newLibraryWithData:error:", ::machlator::x86::host_fn(&dev_new_library_with_data));
    objc::register_method(g_cls_device, "newLibraryWithFile:error:", ::machlator::x86::host_fn(&dev_new_library_with_file));
    objc::register_method(g_cls_device, "newLibraryWithURL:error:", ::machlator::x86::host_fn(&dev_new_library_with_url));
    objc::register_method(g_cls_device, "newLibraryWithSource:options:error:", ::machlator::x86::host_fn(&dev_new_library_with_source));
    // MTLStageInputOutputDescriptor (registered further down, with the compute pipeline descriptor).
    struct StageLayoutDesc : objc::ObjcObject {
        uint64_t stride = 0;
        uint64_t step_function = 1;  // MTLStepFunctionPerVertex
        uint64_t step_rate = 1;
    };
    struct StageAttrDesc : objc::ObjcObject {
        uint64_t format = 0;  // MTLAttributeFormatInvalid
        uint64_t offset = 0;
        uint64_t buffer_index = 0;
    };
    static constexpr size_t kStageSlots = 31;
    struct StageSlotArray : objc::ObjcObject {
        objc::ObjcObject* items[kStageSlots] = {};
    };
    struct StageIODesc : objc::ObjcObject {
        StageSlotArray* layouts = nullptr;
        StageSlotArray* attributes = nullptr;
        uint64_t index_type = 0;  // MTLIndexTypeUInt16
        uint64_t index_buffer_index = 0;
    };
    struct ExtraMetalTypes {
        struct HeapDesc : objc::ObjcObject {
            uint64_t type = 0;
            uint64_t size = 0;
            uint64_t resource_options = 0;
            uint64_t sparse_page_size = 0;
        };
        struct Heap : objc::ObjcObject {
            MlrMTLDevice* device = nullptr;
            uint64_t type = 0;
            uint64_t size = 0;
            uint64_t used_size = 0;
            uint64_t storage_mode = 0;
            uint64_t resource_options = 0;
            std::string label;
            // Bytes the heap still gives out zeroed: kZeroedTurns times its size from the start. On a Mac only memory no
            // resource has had yet is zero (the kernel's pages); once a heap has given out its whole size every resource
            // takes memory used before, and Metal does not clear it. A few turns more are allowed for, so that only a heap
            // the game plainly uses over and over (Unity's working memory of a frame) stops being cleared.
            enum : uint64_t { kZeroedTurns = 4 };
            uint64_t fresh = 0;
            bool take_fresh(uint64_t len) {
                uint64_t cur = __atomic_load_n(&fresh, __ATOMIC_RELAXED);
                while (cur != 0) {
                    const uint64_t left = cur > len ? cur - len : 0;
                    if (__atomic_compare_exchange_n(&fresh, &cur, left, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return true;
                }
                return false;
            }
        };
        struct SamplerValues {
            uint64_t min_filter = 0;
            uint64_t mag_filter = 0;
            uint64_t mip_filter = 0;
            uint64_t max_anisotropy = 1;
            uint64_t s_addr = 0;
            uint64_t t_addr = 0;
            uint64_t r_addr = 0;
            uint64_t border_color = 0;
            bool norm_coords = true;
            float lod_min = 0.0f;
            float lod_max = 1000.0f;
            float lod_bias = 0.0f;
            bool lod_avg = false;
            uint64_t compare_fn = 0;
            uint64_t reduction_mode = 0;
            bool support_arg_buf = false;
        };
        struct SamplerDesc : objc::ObjcObject, SamplerValues {
            std::string label;
        };
        struct SamplerState : objc::ObjcObject {
            MlrMTLDevice* device = nullptr;
            uint64_t gpu_id = 0x20000001ULL;
            VkSampler vk_sampler = VK_NULL_HANDLE;
            VkSampler vk_sampler_cmp = VK_NULL_HANDLE;  // compareEnable twin for sample_compare (binding 7)
            bool described = false;
            SamplerValues made_from;  // with `described`
        };
        struct SharedEvent : objc::ObjcObject {
            MlrMTLDevice* device = nullptr;
            std::atomic<uint64_t> signaled_value{0};
            std::atomic<uint64_t> encoded_max{0};  // highest value a command buffer encoded to signal (gpu_polls)
        };
        struct BlitEncoder : objc::ObjcObject {
            MlrMTLCommandBuffer* cmd_buf = nullptr;
        };
        struct StencilDesc : objc::ObjcObject {
            uint64_t stencil_cmp = 7;
            uint64_t stencil_fail = 0;
            uint64_t depth_fail = 0;
            uint64_t pass_op = 0;
            uint32_t read_mask = 0xFFFFFFFFu;
            uint32_t write_mask = 0xFFFFFFFFu;
        };
        struct DepthStencilDesc : objc::ObjcObject {
            uint64_t depth_cmp = 7;  // MTLCompareFunctionAlways
            bool depth_write = false;
            StencilDesc* front = nullptr;
            StencilDesc* back = nullptr;
            std::string label;
        };
        struct DepthStencilState : objc::ObjcObject {
            MlrMTLDevice* device = nullptr;
            std::string label;
            DepthStencilValues vals;
        };
        // frontFaceStencil / backFaceStencil: the descriptor owns its stencil descriptors (Metal copies on set;
        // metal-cpp code also mutates the object the getter returns). They go with it.
        static void ds_desc_dtor(objc::ObjcObject* o) {
            auto* d = static_cast<DepthStencilDesc*>(o);
            for (StencilDesc** f : {&d->front, &d->back}) {
                if (*f) objc::release_object(std::exchange(*f, nullptr));
            }
        }
        static StencilDesc* ds_desc_face(DepthStencilDesc* d, bool back) {
            StencilDesc*& f = back ? d->back : d->front;
            if (!f) {
                f = alloc_with_defaults<StencilDesc>(cls_stencil_desc());
                objc::set_object_dtor(d, &ds_desc_dtor);
            }
            return f;
        }
        static void ds_desc_set_face(DepthStencilDesc* d, bool back, const StencilDesc* src) {
            StencilDesc* f = ds_desc_face(d, back);
            if (f == src) return;
            const StencilDesc defaults{};
            const StencilDesc& s = src ? *src : defaults;
            f->stencil_cmp = s.stencil_cmp;
            f->stencil_fail = s.stencil_fail;
            f->depth_fail = s.depth_fail;
            f->pass_op = s.pass_op;
            f->read_mask = s.read_mask;
            f->write_mask = s.write_mask;
        }
        static StencilFace stencil_face_of(const StencilDesc* s) {
            StencilFace f;
            if (!s) return f;
            f.cmp = static_cast<uint32_t>(s->stencil_cmp & 7);
            f.fail = static_cast<uint32_t>(s->stencil_fail & 7);
            f.depth_fail = static_cast<uint32_t>(s->depth_fail & 7);
            f.pass = static_cast<uint32_t>(s->pass_op & 7);
            f.read_mask = s->read_mask;
            f.write_mask = s->write_mask;
            return f;
        }
        struct ComputePipelineDesc : objc::ObjcObject {
            MlrMTLFunction* compute_fn = nullptr;
            bool thread_group_size_is_multiple = false;
            uint64_t max_total_threads = 1024;
            std::string label;
            objc::ObjcObject* linked = nullptr;  // retained MTLLinkedFunctions (ray tracing kernels)
            objc::ObjcObject* stage_in = nullptr;  // retained MTLStageInputOutputDescriptor (stage_in_spec_of)
        };
        static void cpd_dtor(objc::ObjcObject* o) {
            auto* d = static_cast<ComputePipelineDesc*>(o);
            hold_function(d->compute_fn, nullptr);
            if (d->linked) objc::release_object(d->linked);
            d->linked = nullptr;
            if (d->stage_in) objc::release_object(d->stage_in);
            d->stage_in = nullptr;
        }

        static objc::ObjcClass*& cls_heap_desc() { static objc::ObjcClass* p = nullptr; return p; }
        static objc::ObjcClass*& cls_heap() { static objc::ObjcClass* p = nullptr; return p; }
        static objc::ObjcClass*& cls_sampler_desc() { static objc::ObjcClass* p = nullptr; return p; }
        static objc::ObjcClass*& cls_sampler() { static objc::ObjcClass* p = nullptr; return p; }
        static objc::ObjcClass*& cls_shared_event() { static objc::ObjcClass* p = nullptr; return p; }
        static objc::ObjcClass*& cls_blit_enc() { static objc::ObjcClass* p = nullptr; return p; }
        static objc::ObjcClass*& cls_stencil_desc() { static objc::ObjcClass* p = nullptr; return p; }
        static objc::ObjcClass*& cls_ds_desc() { static objc::ObjcClass* p = nullptr; return p; }
        static objc::ObjcClass*& cls_ds_state() { static objc::ObjcClass* p = nullptr; return p; }
        static objc::ObjcClass*& cls_compute_desc() { static objc::ObjcClass* p = nullptr; return p; }
        static std::atomic<uint64_t>& next_sampler_id() { static std::atomic<uint64_t> n{0x20000002ULL}; return n; }

        static void* hd_copy(HeapDesc* s, objc::SEL, void*) {
            auto* d = static_cast<HeapDesc*>(objc::alloc_object(cls_heap_desc(), sizeof(HeapDesc)));
            if (s) {
                d->type = s->type;
                d->size = s->size;
                d->resource_options = s->resource_options;
                d->sparse_page_size = s->sparse_page_size;
            }
            return d;
        }
        static void* dev_new_heap(MlrMTLDevice* dev, objc::SEL, HeapDesc* hd) {
            auto* h = static_cast<Heap*>(objc::alloc_object(cls_heap(), sizeof(Heap)));
            new (&h->label) std::string();
            h->device = dev;
            if (hd) {
                h->type = hd->type;
                h->size = hd->size;
                h->storage_mode = (hd->resource_options >> 4) & 0xFULL;
                h->resource_options = hd->resource_options;
                h->fresh = h->size * Heap::kZeroedTurns;
            }
            MLR_LOGI(kTag, "newHeapWithDescriptor(size=%llu, type=%llu) -> %p",
                     static_cast<unsigned long long>(h->size),
                     static_cast<unsigned long long>(h->type),
                     static_cast<void*>(h));
            stage0::heap_created(h, h->size);
            heapmem::heap_created(h, h->type, h->size, h->storage_mode, h->resource_options & 0xFULL);
            objc::set_object_dtor(h, +[](objc::ObjcObject* o) {
                heap_use::heap_gone(o);
                stage0::heap_gone(o);
                heapmem::listed_heap_gone(o);
                heapmem::heap_gone(o);
            });
            return h;
        }
        // The device makes the resource; heapmem::Scope makes create_buffer / create_image place it in the heap.
        static void* heap_new_buf(Heap* h, objc::SEL, uint64_t len, uint64_t opts) {
            if (!h || !h->device) return nullptr;
            heapmem::Scope in_heap(h, !h->take_fresh(len));
            void* b = reinterpret_cast<void* (*)(void*, objc::SEL, uint64_t, uint64_t)>(objc::mlr_objc_msgSend)(
                h->device, objc::register_selector("newBufferWithLength:options:"), len, opts);
            if (b) heap_use::add(h, &h->used_size, b, len);
            stage0::heap_resource(h, b, len);
            if (b) {
                auto* buf = static_cast<MlrMTLBuffer*>(b);
                buf->heap = h;
                objc::retain_object(h);
                heapmem::Desc d;
                d.kind = 'B';
                d.usage = opts;
                heapmem::note_desc(heapmem::handle_of(buf->vk_buf.buffer), d);
            }
            return b;
        }
        // A placement heap's buffer at the game's offset (heapmem::place_fixed_locked); its device address is checked
        // against the heap block's base + offset.
        static void* heap_new_buf_off(Heap* h, objc::SEL, uint64_t len, uint64_t opts, uint64_t off) {
            void* b = nullptr;
            {
                heapmem::FixedScope at(off);
                b = heap_new_buf(h, nullptr, len, opts);
            }
            if (b) {
                auto* buf = static_cast<MlrMTLBuffer*>(b);
                heapmem::note_bda(heapmem::handle_of(buf->vk_buf.buffer), buf->vk_buf.device_address);
            }
            return b;
        }
        static void* heap_new_tex(Heap* h, objc::SEL, void* td) {
            if (!h || !h->device) return nullptr;
            heapmem::Scope in_heap(h);
            auto* t = static_cast<MlrMTLTexture*>(reinterpret_cast<void* (*)(void*, objc::SEL, void*)>(
                objc::mlr_objc_msgSend)(h->device, objc::register_selector("newTextureWithDescriptor:"), td));
            if (t) {
                t->heap = h;
                tex_hold_heap(t);
                // Until 0.1.214 usedSize counted the heap's buffers only. A texture of a placement heap has memory of
                // its own next to the heap's block (heapmem::place_fixed_locked): -[MTLDevice currentAllocatedSize]
                // counts it with the heap, as on a Mac (heap_use::g_outside). A texture buffer's backing lies in the block.
                const bool outside = h->type == 1 && heapmem::g_placement_heaps.load(std::memory_order_relaxed) &&
                                     !t->tbuf_backing && !heapmem::is_fixed_tex(heapmem::handle_of(t->vk_img.image));
                heap_use::add(h, &h->used_size, t, t->vk_img.alloc_bytes, outside);
                stage0::heap_resource(h, t, t->vk_img.alloc_bytes);
                heapmem::Desc d;
                d.kind = 'T';
                d.fmt = t->mtl_pixel_format;
                d.usage = t->usage;
                d.w = static_cast<uint32_t>(t->width);
                d.h = static_cast<uint32_t>(t->height);
                d.mips = static_cast<uint32_t>(t->mipmap_level_count);
                d.layers = static_cast<uint32_t>(t->array_length);
                heapmem::note_desc(heapmem::handle_of(t->vk_img.image), d);
            }
            return t;
        }
        // The texture asked for is alive already at that place of the heap (metal_runtime_heap_twins.hpp): once more, with
        // the same image. nullptr: there is none like it.
        static MlrMTLTexture* heap_twin(Heap* h, const MlrMTLTextureDescriptor* d, uint64_t off) {
            if (!h || !d || h->type != 1) return nullptr;
            const PlacedTexture made = heapmem::placed_texture(d);
            const auto one_layout = [](uint64_t a, uint64_t b) {
                return formats_view_compatible(mtl_image_format_to_vk(a), mtl_image_format_to_vk(b));
            };
            MlrMTLTexture* live = nullptr;
            {
                std::lock_guard lk(heapmem::g_twins_mtx);
                live = heapmem::g_twins.find(h, off, [&](MlrMTLTexture* t, const PlacedTexture& what) {
                    return same_placed_texture(what, made, one_layout) && (what.format == made.format || t->mutable_srgb) &&
                           objc::try_retain_object(t);
                });
            }
            if (!live) return nullptr;
            MlrMTLTexture* const twin = heap_twin_of(live, d);
            objc::release_object(live);  // the new one holds it
            const uint64_t n = heapmem::g_twins_made.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 24 || (n & (n - 1)) == 0) {
                MLR_LOGI(kTag, "Placement heap texture #%llu made again over a live one: %s %llux%llux%llu mips %llu usage 0x%llx "
                         "at +0x%llx is the image of id=0x%llx, as on a Mac", static_cast<unsigned long long>(n),
                         mtl_pixel_format_name(d->pixel_format), static_cast<unsigned long long>(made.w),
                         static_cast<unsigned long long>(made.h), static_cast<unsigned long long>(made.d),
                         static_cast<unsigned long long>(made.mips), static_cast<unsigned long long>(d->usage),
                         static_cast<unsigned long long>(off), static_cast<unsigned long long>(live->gpu_id));
            }
            return twin;
        }
        // A texture buffer (MTLTextureTypeTextureBuffer) of a placement heap is linear memory the game may fill through
        // the buffer over the whole heap: its backing buffer goes at the game's offset like a buffer would. Other
        // textures keep memory of their own (heapmem::place_fixed_locked), each place and descriptor one.
        static void* heap_new_tex_off(Heap* h, objc::SEL, void* td, uint64_t off) {
            const auto* d = static_cast<const MlrMTLTextureDescriptor*>(td);
            const bool tbuf = d && d->texture_type == 9;
            {
                static std::mutex s_mtx;
                static std::set<std::pair<uint64_t, uint64_t>> s_seen;
                if (d) {
                    std::lock_guard lk(s_mtx);
                    if (s_seen.size() < 48 && s_seen.emplace(d->texture_type, d->pixel_format).second) {
                        MLR_LOGI(kTag, "Placement heap texture: type %llu %s %llux%llux%llu mips %llu usage 0x%llx at +0x%llx%s",
                                 static_cast<unsigned long long>(d->texture_type), mtl_pixel_format_name(d->pixel_format),
                                 static_cast<unsigned long long>(d->width), static_cast<unsigned long long>(d->height),
                                 static_cast<unsigned long long>(d->depth),
                                 static_cast<unsigned long long>(d->mipmap_level_count),
                                 static_cast<unsigned long long>(d->usage), static_cast<unsigned long long>(off),
                                 tbuf ? " (texture buffer: at the game's offset)"
                                 : g_vk && g_vk->sparse_heaps()
                                     ? " (in the sparse heap's memory: runtime switch)"
                                 : heapmem::tex_place_on()
                                     ? " (at the game's offset if it fits, uncompressed: Debug switch)"
                                     : " (memory of its own)");
                    }
                }
            }
            if (!tbuf) {
                if (MlrMTLTexture* const twin = heap_twin(h, d, off)) return twin;
                // Debug switch "Textures in the game's heap memory": the image goes at the game's offset in the
                // heap's block, uncompressed, if it fits what the game was told (heapmem::place_fixed_tex_locked).
                const bool in_heap = heapmem::tex_place_on() &&
                                     heapmem::g_placement_heaps.load(std::memory_order_relaxed) && d;
                // Sparse placement heaps (runtime switch): a sparse-binding image over the heap's chunks at the game's
                // offset (heapmem::place_sparse), uncompressed and only if it fits what the game was told, as in_heap.
                const bool sparse_heap = g_vk && g_vk->sparse_heaps() &&
                                         heapmem::g_placement_heaps.load(std::memory_order_relaxed) && d;
                void* nt = nullptr;
                if (in_heap || sparse_heap) {
                    heapmem::FixedScope at(off);
                    heapmem::t_fixed_tex_size = heap_tex_size_and_align(d, false).size;
                    vk::UncompressedImageScope uncompressed(true);
                    nt = heap_new_tex(h, nullptr, td);
                    heapmem::t_fixed_tex_size = 0;
                } else {
                    nt = heap_new_tex(h, nullptr, td);
                }
                // Overlap audit (0.4.48): its range in the game's plan, the size heapTextureSizeAndAlign told the game.
                if (nt && d) {
                    const auto* tex = static_cast<const MlrMTLTexture*>(nt);
                    heapmem::Desc hd;
                    hd.kind = 'T';
                    hd.fmt = d->pixel_format;
                    hd.usage = d->usage;
                    hd.w = static_cast<uint32_t>(d->width);
                    hd.h = static_cast<uint32_t>(d->height);
                    hd.mips = static_cast<uint32_t>(d->mipmap_level_count);
                    hd.layers = static_cast<uint32_t>(d->texture_type == 7 ? d->depth : d->array_length);
                    heapmem::note_tex_span(h, heapmem::handle_of(tex->vk_img.image), off,
                                           heap_tex_size_and_align(d, false).size, hd);
                }
                if (nt) {
                    auto* const tex = static_cast<MlrMTLTexture*>(nt);
                    tex->heap_offset = off;
                    if (d && h->type == 1 && tex->vk_img.image != VK_NULL_HANDLE) heapmem::list_texture(h, off, tex, d);
                }
                return nt;
            }
            void* t = nullptr;
            {
                heapmem::FixedScope at(off);
                t = heap_new_tex(h, nullptr, td);
            }
            if (t) {
                auto* tex = static_cast<MlrMTLTexture*>(t);
                tex->heap_offset = off;
                if (tex->tbuf_backing) {
                    heapmem::note_bda(heapmem::handle_of(tex->tbuf_backing->vk_buf.buffer),
                                      tex->tbuf_backing->vk_buf.device_address);
                }
            }
            return t;
        }
        // MTLSamplerAddressMode: ClampToEdge 0, MirrorClampToEdge 1, Repeat 2, MirrorRepeat 3, ClampToZero 4,
        // ClampToBorderColor 5.
        static VkSamplerAddressMode mtl_addr_to_vk(uint64_t m) {
            switch (m) {
                case 0: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                case 1:
                    if (g_vk && g_vk->sampler_mirror_clamp_enabled()) return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
                    {
                        static std::atomic<bool> s_warned{false};
                        if (!s_warned.exchange(true)) {
                            MLR_LOGW(kTag, "sampler MirrorClampToEdge without samplerMirrorClampToEdge: using ClampToEdge");
                        }
                    }
                    return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                case 2: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
                case 3: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
                case 4:
                case 5: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
                default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            }
        }
        static VkCompareOp mtl_cmp_to_vk(uint64_t c) {
            switch (c) {
                case 0: return VK_COMPARE_OP_NEVER;
                case 1: return VK_COMPARE_OP_LESS;
                case 2: return VK_COMPARE_OP_EQUAL;
                case 3: return VK_COMPARE_OP_LESS_OR_EQUAL;
                case 4: return VK_COMPARE_OP_GREATER;
                case 5: return VK_COMPARE_OP_NOT_EQUAL;
                case 6: return VK_COMPARE_OP_GREATER_OR_EQUAL;
                case 7: return VK_COMPARE_OP_ALWAYS;
                default: return VK_COMPARE_OP_NEVER;
            }
        }
        static uint32_t slot_of(const SamplerState* s) {
            return s && s->gpu_id >= 0x20000001ULL ? static_cast<uint32_t>(s->gpu_id - 0x20000001ULL) : 0u;
        }
        // The slot of a sampler bound with a range of mip levels of its own (setVertexSamplerState:lodMinClamp:lodMaxClamp:
        // atIndex: and its like, sent by Rise of the Tomb Raider and Deus Ex: Mankind Divided): the range takes the place of the
        // one in the sampler's descriptor. A sampler is made for each range met, with the levels told apart to a sixteenth, so
        // that a range that slides does not use the slots up; past 256 of them the sampler goes with its own range.
        static uint32_t slot_with_levels(SamplerState* s, float low, float high) {
            const uint32_t own = slot_of(s);
            if (own == 0 || !s->described || s->made_from.mip_filter == 0 || !s->made_from.norm_coords) return own;
            const auto steps = [](float v) { return v > 0.0f ? static_cast<uint32_t>(std::min(v, 1000.0f) * 16.0f + 0.5f) : 0u; };
            const uint32_t from = steps(low), to = std::max(from, steps(high));
            if (from == steps(s->made_from.lod_min) && to == steps(s->made_from.lod_max)) return own;
            static std::mutex s_mtx;
            static VkDevice s_device = VK_NULL_HANDLE;
            static std::unordered_map<uint64_t, uint32_t> s_slots;
            const VkDevice device = g_vk ? g_vk->device() : VK_NULL_HANDLE;
            const uint64_t key = uint64_t{own} << 32 | from << 16 | to;
            {
                std::lock_guard lock(s_mtx);
                if (s_device != device) s_slots.clear();
                s_device = device;
                if (const auto it = s_slots.find(key); it != s_slots.end()) return it->second;
                if (s_slots.size() >= 256) {
                    static bool s_told = false;
                    if (!s_told) MLR_LOGW(kTag, "samplers bound with a range of levels: more than 256 ranges, the rest go with their own");
                    s_told = true;
                    return own;
                }
            }
            SamplerDesc d{};
            static_cast<SamplerValues&>(d) = s->made_from;
            d.lod_min = static_cast<float>(from) / 16.0f;
            d.lod_max = static_cast<float>(to) / 16.0f;
            auto* made = static_cast<SamplerState*>(dev_new_sampler(s->device, nullptr, &d));
            const uint32_t slot = slot_of(made);
            objc::release_object(made);  // the slot and its VkSampler stay, as every sampler's
            std::lock_guard lock(s_mtx);
            return s_slots.emplace(key, slot).first->second;
        }
        static void* dev_new_sampler(MlrMTLDevice* dev, objc::SEL, SamplerDesc* sd) {
            auto* s = static_cast<SamplerState*>(objc::alloc_object(cls_sampler(), sizeof(SamplerState)));
            s->device = dev;
            s->described = sd != nullptr;
            if (sd) s->made_from = *sd;
            if (g_vk && g_vk->device() != VK_NULL_HANDLE) {
                VkDevice vk_dev = g_vk->device();
                VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
                const VkCompareOp cmp_op = sd ? mtl_cmp_to_vk(sd->compare_fn) : VK_COMPARE_OP_LESS_OR_EQUAL;
                if (sd) {
                    sci.minFilter = (sd->min_filter == 0) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
                    sci.magFilter = (sd->mag_filter == 0) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
                    sci.mipmapMode = (sd->mip_filter == 2) ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
                    sci.addressModeU = mtl_addr_to_vk(sd->s_addr);
                    sci.addressModeV = mtl_addr_to_vk(sd->t_addr);
                    sci.addressModeW = mtl_addr_to_vk(sd->r_addr);
                    sci.mipLodBias = sd->lod_bias;
                    const bool aniso = sd->norm_coords && sd->max_anisotropy > 1 && g_vk->sampler_anisotropy_enabled();
                    sci.anisotropyEnable = aniso ? VK_TRUE : VK_FALSE;
                    sci.maxAnisotropy = aniso ? std::min(static_cast<float>(sd->max_anisotropy), g_vk->max_sampler_anisotropy())
                                              : 1.0f;
                    // MTLSamplerBorderColor TransparentBlack 0 / OpaqueBlack 1 / OpaqueWhite 2 applies to
                    // ClampToBorderColor; ClampToZero always reads transparent black. Without this every border
                    // sampler (shadow/projector lookups outside their atlas tile) read transparent black.
                    sci.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
                    const bool uses_border = sd->s_addr == 5 || sd->t_addr == 5 || sd->r_addr == 5;
                    if (uses_border && sd->border_color == 1) sci.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
                    if (uses_border && sd->border_color == 2) sci.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
                    if ((sd->s_addr == 4 || sd->t_addr == 4 || sd->r_addr == 4) && uses_border && sd->border_color != 0) {
                        // One VkSampler has one border color: ClampToZero on one axis and an opaque
                        // ClampToBorderColor on another cannot both hold.
                        MLR_LOGW(kTag, "sampler mixes ClampToZero and ClampToBorderColor(%llu): border color applies to both",
                                 static_cast<unsigned long long>(sd->border_color));
                    }
                    // Plain sampling ignores compareFunction in Metal; in Vulkan a compareEnable sampler used by a
                    // non-Dref instruction is undefined. The compare variant is built separately below.
                    sci.compareEnable = VK_FALSE;
                    sci.compareOp = VK_COMPARE_OP_NEVER;
                    // MTLSamplerMipFilterNotMipmapped (0) samples level 0 only.
                    sci.minLod = (sd->mip_filter == 0) ? 0.0f : sd->lod_min;
                    // maxLod 0.25, not 0: the level stays 0 (nearest mip), and the min filter still applies when a
                    // texture is minified (with maxLod 0 Vulkan always takes the mag filter).
                    sci.maxLod = (sd->mip_filter == 0) ? 0.25f : std::max(sd->lod_min, sd->lod_max);
                    if (sd->reduction_mode != 0) {
                        static std::atomic<bool> s_warned{false};
                        if (!s_warned.exchange(true)) {
                            MLR_LOGW(kTag, "sampler reductionMode %llu (min / max) is not supported: weighted average used",
                                     static_cast<unsigned long long>(sd->reduction_mode));
                        }
                    }
                    if (!sd->norm_coords) {
                        // Vulkan unnormalizedCoordinates constraints (VUID-01072..01077).
                        sci.unnormalizedCoordinates = VK_TRUE;
                        sci.magFilter = sci.minFilter;
                        sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
                        sci.minLod = 0.0f;
                        sci.maxLod = 0.0f;
                        sci.mipLodBias = 0.0f;
                        auto clamp_uv = [](VkSamplerAddressMode m) {
                            return (m == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER)
                                       ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER
                                       : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                        };
                        sci.addressModeU = clamp_uv(sci.addressModeU);
                        sci.addressModeV = clamp_uv(sci.addressModeV);
                    }
                } else {
                    sci.minFilter = VK_FILTER_LINEAR;
                    sci.magFilter = VK_FILTER_LINEAR;
                    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
                    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                    sci.maxLod = 16.0f;
                }

                // Deduplicate canonical (gpu_id, vk_sampler, vk_sampler_cmp) across identical descriptors:
                // the game creates thousands of MTLSamplerState objects for ~53 distinct configurations, which
                // otherwise overflowed kMaxBindlessSamplers (1024) and aliased onto unrelated slots via `& 1023`.
                struct SamplerKey {
                    uint32_t min_f, mag_f, mip_m, addr_u, addr_v, addr_w, border, aniso_en, unnorm, cmp_op;
                    uint32_t max_aniso_bits, min_lod_bits, max_lod_bits, mip_bias_bits;
                    bool operator==(const SamplerKey&) const = default;
                };
                struct SamplerKeyHash {
                    size_t operator()(const SamplerKey& k) const noexcept {
                        const auto* w = reinterpret_cast<const uint32_t*>(&k);
                        uint64_t h = 0xcbf29ce484222325ULL;
                        for (size_t i = 0; i < sizeof(SamplerKey) / sizeof(uint32_t); ++i) {
                            h ^= w[i];
                            h *= 0x100000001b3ULL;
                        }
                        return static_cast<size_t>(h);
                    }
                };
                struct CachedSampler {
                    uint64_t gpu_id = 0;
                    VkSampler vk_sampler = VK_NULL_HANDLE;
                    VkSampler vk_sampler_cmp = VK_NULL_HANDLE;
                };
                auto fbits = [](float v) {
                    if (v == 0.0f) v = 0.0f;  // canonicalize -0.0f
                    uint32_t b = 0;
                    std::memcpy(&b, &v, sizeof(b));
                    return b;
                };
                SamplerKey skey{
                    static_cast<uint32_t>(sci.minFilter),       static_cast<uint32_t>(sci.magFilter),
                    static_cast<uint32_t>(sci.mipmapMode),      static_cast<uint32_t>(sci.addressModeU),
                    static_cast<uint32_t>(sci.addressModeV),    static_cast<uint32_t>(sci.addressModeW),
                    static_cast<uint32_t>(sci.borderColor),     static_cast<uint32_t>(sci.anisotropyEnable),
                    static_cast<uint32_t>(sci.unnormalizedCoordinates), static_cast<uint32_t>(cmp_op),
                    fbits(sci.maxAnisotropy),                   fbits(sci.minLod),
                    fbits(sci.maxLod),                          fbits(sci.mipLodBias),
                };

                static std::mutex s_cache_mtx;
                static VkDevice s_cached_dev = VK_NULL_HANDLE;
                static std::unordered_map<SamplerKey, CachedSampler, SamplerKeyHash> s_cache;
                {
                    std::lock_guard clk(s_cache_mtx);
                    if (s_cached_dev != vk_dev) {
                        s_cached_dev = vk_dev;
                        s_cache.clear();
                        next_sampler_id().store(0x20000002ULL, std::memory_order_relaxed);
                        g_stat_samplers_unique.store(0, std::memory_order_relaxed);
                        g_stat_samplers_reused.store(0, std::memory_order_relaxed);
                    }
                    auto it = s_cache.find(skey);
                    if (it != s_cache.end()) {
                        s->gpu_id = it->second.gpu_id;
                        s->vk_sampler = it->second.vk_sampler;
                        s->vk_sampler_cmp = it->second.vk_sampler_cmp;
                        g_stat_samplers_reused.fetch_add(1, std::memory_order_relaxed);
                        return s;
                    }
                }

                s->gpu_id = next_sampler_id().fetch_add(1, std::memory_order_relaxed);
                // An anisotropic one gets no more than the player's setting allows, and is known to it from here on.
                const bool limited = sci.anisotropyEnable == VK_TRUE;
                sampler_limit::Info as_asked{sci, sci, false};
                std::unique_lock<std::mutex> limit_lock(sampler_limit::g_mtx, std::defer_lock);
                if (limited) {
                    limit_lock.lock();
                    sampler_limit::give(sci, sampler_limit::g_samplers.given(sampler_limit::asked(sci)));
                }
                if (vkCreateSampler(vk_dev, &sci, nullptr, &s->vk_sampler) == VK_SUCCESS &&
                    s->vk_sampler != VK_NULL_HANDLE) {
                    // Metal applies the sampler's compareFunction only in sample_compare; Vulkan needs a sampler
                    // with compareEnable for Dref instructions (and forbids it for plain sampling), so every
                    // normalized MTLSamplerState gets a compare twin. compareFunction Never stays NEVER.
                    if (!sci.unnormalizedCoordinates) {
                        VkSamplerCreateInfo cmp = sci;
                        cmp.compareEnable = VK_TRUE;
                        cmp.compareOp = cmp_op;
                        // sample_compare is translated with an explicit Lod 0 (cache v46, runtime-audit S11): a bias
                        // would move it off level 0, which the zero gradient before it never did.
                        cmp.mipLodBias = 0.0f;
                        if (vkCreateSampler(vk_dev, &cmp, nullptr, &s->vk_sampler_cmp) != VK_SUCCESS) {
                            s->vk_sampler_cmp = VK_NULL_HANDLE;
                            MLR_LOGW(kTag, "compare twin of sampler id=0x%llx failed; sample_compare uses the fallback",
                                     static_cast<unsigned long long>(s->gpu_id));
                        }
                        as_asked.compare = cmp;
                        as_asked.twin = s->vk_sampler_cmp != VK_NULL_HANDLE;
                    }
                    register_bindless_sampler_id(s->gpu_id, s->vk_sampler, s->vk_sampler_cmp);
                    CachedSampler winner{};
                    bool lost = false;
                    {
                        std::lock_guard clk(s_cache_mtx);
                        if (s_cached_dev == vk_dev) {
                            auto [it, inserted] =
                                s_cache.try_emplace(skey, CachedSampler{s->gpu_id, s->vk_sampler, s->vk_sampler_cmp});
                            if (!inserted) {
                                winner = it->second;
                                lost = true;
                            }
                        }
                    }
                    if (lost) {
                        // Another thread created the same configuration meanwhile (both missed the cache): use its
                        // sampler. This slot was not handed out yet; it is pointed at the winner's samplers before
                        // ours are destroyed (until 0.1.214 ours were kept: one more VkSampler per race).
                        const uint64_t my_id = s->gpu_id;
                        const VkSampler mine = s->vk_sampler, mine_cmp = s->vk_sampler_cmp;
                        register_bindless_sampler_id(my_id, winner.vk_sampler, winner.vk_sampler_cmp);
                        s->gpu_id = winner.gpu_id;
                        s->vk_sampler = winner.vk_sampler;
                        s->vk_sampler_cmp = winner.vk_sampler_cmp;
                        vkDestroySampler(vk_dev, mine, nullptr);
                        // Binding 7 at this slot still names ours when the winner has no compare twin: kept then.
                        if (mine_cmp != VK_NULL_HANDLE && winner.vk_sampler_cmp != VK_NULL_HANDLE) {
                            vkDestroySampler(vk_dev, mine_cmp, nullptr);
                        }
                        static std::atomic<uint32_t> s_races{0};
                        const uint32_t n = s_races.fetch_add(1, std::memory_order_relaxed) + 1;
                        if (n <= 4 || (n & (n - 1)) == 0) {
                            MLR_LOGI(kTag, "Sampler cache race #%u: id=0x%llx unused (same state as id=0x%llx), its "
                                     "VkSampler destroyed", n, static_cast<unsigned long long>(my_id),
                                     static_cast<unsigned long long>(winner.gpu_id));
                        }
                        g_stat_samplers_reused.fetch_add(1, std::memory_order_relaxed);
                        return s;
                    }
                    if (limited && s->gpu_id - 0x20000001ULL < kConstexprSamplerFirstSlot) {
                        sampler_limit::g_samplers.add(static_cast<uint32_t>(s->gpu_id - 0x20000001ULL),
                                                      sampler_limit::asked(as_asked.plain), as_asked,
                                                      {s->vk_sampler, s->vk_sampler_cmp});
                    }
                    if (limited) limit_lock.unlock();
                    g_stat_samplers_unique.fetch_add(1, std::memory_order_relaxed);
                    {
                        std::lock_guard dlock(g_bindless_mtx);
                        if (SamplerDiag* d = sampler_diag_locked(s->gpu_id)) {
                            *d = SamplerDiag{};
                            d->used = 1;
                            d->cmp_twin = s->vk_sampler_cmp != VK_NULL_HANDLE;
                            if (sd) {
                                d->compare_fn = static_cast<uint8_t>(sd->compare_fn);
                                d->s_addr = static_cast<uint8_t>(sd->s_addr);
                                d->t_addr = static_cast<uint8_t>(sd->t_addr);
                                d->r_addr = static_cast<uint8_t>(sd->r_addr);
                                d->border = static_cast<uint8_t>(sd->border_color);
                                d->min_filter = static_cast<uint8_t>(sd->min_filter);
                                d->mag_filter = static_cast<uint8_t>(sd->mag_filter);
                                d->mip_filter = static_cast<uint8_t>(sd->mip_filter);
                                d->aniso = static_cast<uint8_t>(std::min<uint64_t>(sd->max_anisotropy, 255));
                            }
                        }
                    }
                    if (sd) {
                        // Every distinct sampler configuration once (filtering / anisotropy / border evidence).
                        static std::mutex s_cfg_mtx;
                        static std::unordered_set<std::string> s_cfgs;
                        char key[192];
                        std::snprintf(key, sizeof(key),
                                      "filter=%llu/%llu/%llu aniso=%llu addr=%llu/%llu/%llu border=%llu lod=[%.2f,%.2f] "
                                      "bias=%.2f cmp=%llu norm=%d",
                                      static_cast<unsigned long long>(sd->min_filter),
                                      static_cast<unsigned long long>(sd->mag_filter),
                                      static_cast<unsigned long long>(sd->mip_filter),
                                      static_cast<unsigned long long>(sd->max_anisotropy),
                                      static_cast<unsigned long long>(sd->s_addr), static_cast<unsigned long long>(sd->t_addr),
                                      static_cast<unsigned long long>(sd->r_addr),
                                      static_cast<unsigned long long>(sd->border_color), sd->lod_min,
                                      std::min(sd->lod_max, 999.0f), sd->lod_bias,
                                      static_cast<unsigned long long>(sd->compare_fn), sd->norm_coords ? 1 : 0);
                        std::lock_guard cl(s_cfg_mtx);
                        if (s_cfgs.size() < 64 && s_cfgs.insert(key).second) {
                            MLR_LOGI(kTag, "Sampler config #%zu: %s (vk aniso=%u/%.0f)", s_cfgs.size(), key,
                                     sci.anisotropyEnable, sci.maxAnisotropy);
                        }
                    }
                    static std::atomic<uint32_t> s_cmp_logs{0};
                    if (sd && sd->compare_fn != 0 && s_cmp_logs.fetch_add(1, std::memory_order_relaxed) < 8) {
                        MLR_LOGI(kTag, "Compare sampler id=0x%llx '%s': compareFunction=%llu filter=%llu/%llu",
                                 static_cast<unsigned long long>(s->gpu_id), sd->label.c_str(),
                                 static_cast<unsigned long long>(sd->compare_fn),
                                 static_cast<unsigned long long>(sd->min_filter),
                                 static_cast<unsigned long long>(sd->mag_filter));
                    }
                }
            }
            return s;
        }
        static void* dev_new_shared_event(MlrMTLDevice* dev, objc::SEL) {
            auto* ev = static_cast<SharedEvent*>(objc::alloc_object(cls_shared_event(), sizeof(SharedEvent)));
            ev->device = dev;
            ev->signaled_value.store(0, std::memory_order_relaxed);
            ev->encoded_max.store(0, std::memory_order_relaxed);
            objc::set_object_dtor(ev, &shared_event_dtor);  // its listeners and event-order entries go with it
            return ev;
        }
        static void* cb_blit_encoder(MlrMTLCommandBuffer* cb, objc::SEL) {
            auto* b = static_cast<BlitEncoder*>(objc::alloc_object(cls_blit_enc(), sizeof(BlitEncoder)));
            b->cmd_buf = cb;
            if (cb) {
                RecGuard rg(cb);
                flush_compute_writes_locked(cb);  // a compute encoder that was never ended
                ++cb->enc_since_rp;               // render pass statistics
                note_beyond_compute(cb);
            }
            return adopt_cb_transient(cb, b);
        }
        static void* dev_new_depth_stencil(MlrMTLDevice* dev, objc::SEL, DepthStencilDesc* dsd) {
            auto* s = static_cast<DepthStencilState*>(objc::alloc_object(cls_ds_state(), sizeof(DepthStencilState)));
            new (&s->label) std::string(dsd ? dsd->label : "");
            s->device = dev;
            s->vals = DepthStencilValues{};
            if (dsd) {
                s->vals.depth_cmp = static_cast<uint32_t>(dsd->depth_cmp & 7);
                s->vals.depth_write = dsd->depth_write;
                s->vals.front = stencil_face_of(dsd->front);
                s->vals.back = stencil_face_of(dsd->back);
            }
            return s;
        }
        // MTLStageInputOutputDescriptor -> the stage-in specialization words (metal_shaders.hpp kStageInSpecBase).
        // Every MTLAttributeFormat of 8-, 16- and 32-bit components (Unity's hull kernels fetch the mesh's own vertex
        // streams: Half, UChar4Normalized and the like, UnityPlayer 6000.3.19 table at 0x18fdcf0), and of the packed ones
        // 10-10-10-2 and BGRA. Until 0.3.55 only the 32-bit ones were read, up to 0.6.46 none of the packed ones, and an
        // attribute that begins inside a word was read from the word's start (Sniper Elite 4: positions in halves, 22 bytes a vertex).
        static bool stage_in_spec_of(objc::ObjcObject* o, MlrMTLFunction* fn, uint32_t* out) {
            auto* d = static_cast<StageIODesc*>(o);
            if (!d->attributes || !d->layouts) return false;
            bool indexed = false;
            for (uint32_t loc = 0; loc < kStageInLocations; ++loc) {
                auto* a = static_cast<StageAttrDesc*>(d->attributes->items[loc]);
                if (!a || a->format == 0) continue;
                // (first format of a run, its component count, encoding): metal_shaders.hpp kStageInSpecBase.
                struct Run { uint32_t first, last, n0, kind; };
                static constexpr Run kRuns[] = {
                    {1, 3, 2, 5},    {4, 6, 2, 6},    {7, 9, 2, 3},    {10, 12, 2, 4},  // UChar / Char / normalized
                    {13, 15, 2, 9},  {16, 18, 2, 10}, {19, 21, 2, 7},  {22, 24, 2, 8},  // UShort / Short / normalized
                    {25, 27, 2, 11}, {28, 31, 1, 0},  {32, 35, 1, 2},  {36, 39, 1, 1},  // Half, Float, Int, UInt
                    {45, 45, 1, 5},  {46, 46, 1, 6},  {47, 47, 1, 3},  {48, 48, 1, 4},  // one component
                    {49, 49, 1, 9},  {50, 50, 1, 10}, {51, 51, 1, 7},  {52, 52, 1, 8},  {53, 53, 1, 11},
                };
                uint32_t n = 0, kind = 0;
                for (const Run& r : kRuns) {
                    if (a->format >= r.first && a->format <= r.last) {
                        n = r.n0 + static_cast<uint32_t>(a->format - r.first);
                        kind = r.kind;
                    }
                }
                uint32_t packed = 0;  // kStageInPackedShift
                if (a->format >= 40 && a->format <= 42) {  // Int1010102Normalized, UInt1010102Normalized, UChar4Normalized_BGRA
                    n = 4;
                    kind = 3;
                    packed = a->format == 41 ? 1 : a->format == 40 ? 2 : 3;
                }
                if (n == 0) {
                    MLR_LOGW(kTag, "compute stage-in attribute %u of %s: MTLAttributeFormat %llu not translated (reads "
                             "0,0,0,1)", loc, fn_name_or(fn, "?"), static_cast<unsigned long long>(a->format));
                    continue;
                }
                const uint32_t b = static_cast<uint32_t>(std::min<uint64_t>(a->buffer_index, 30));
                auto* l = static_cast<StageLayoutDesc*>(d->layouts->items[b]);
                const uint32_t step = l ? static_cast<uint32_t>(std::min<uint64_t>(l->step_function, 0xFF)) : 5u;
                const uint32_t rate = l ? static_cast<uint32_t>(std::min<uint64_t>(l->step_rate, 0xFFFF)) : 1u;
                if (step != 0 && (step < 5 || step > 8)) {
                    MLR_LOGW(kTag, "compute stage-in attribute %u of %s: MTLStepFunction %u is not a compute one "
                             "(thread position x used)", loc, fn_name_or(fn, "?"), step);
                }
                indexed |= step == 7 || step == 8;
                const bool across = (a->offset & 3) != 0 || (l && (l->stride & 3) != 0);
                out[loc * 4 + 0] = n | kind << 4 | (across ? kStageInAcross : 0u) | packed << kStageInPackedShift;
                out[loc * 4 + 1] = static_cast<uint32_t>(a->offset);
                out[loc * 4 + 2] = b | step << 8 | rate << 16;
                out[loc * 4 + 3] = l ? static_cast<uint32_t>(l->stride) : 0u;
            }
            if (indexed) {
                out[kStageInLocations * 4] = static_cast<uint32_t>(std::min<uint64_t>(d->index_buffer_index, 30)) |
                                             static_cast<uint32_t>((d->index_type & 1) + 1) << 8;
            }
            static std::atomic<uint32_t> s_log{0};
            if (s_log.fetch_add(1, std::memory_order_relaxed) < 10) {
                MLR_LOGI(kTag, "compute stage-in of %s: translated as specialization constants (index buffer %s)",
                         fn_name_or(fn, "?"), indexed ? "used" : "unused");
            }
            return true;
        }
        static void* dev_new_compute_pso_desc(
            MlrMTLDevice* dev, objc::SEL, ComputePipelineDesc* cpd, uint64_t opts, void** refl, void** err) {
            MlrMTLFunction* fn = cpd ? cpd->compute_fn : nullptr;
            // A kernel that traces rays is translated together with the functions its descriptor links.
            uint32_t stage_in[kStageInSpecWords] = {};
            const bool has_stage_in = cpd && cpd->stage_in && stage_in_spec_of(cpd->stage_in, fn, stage_in);
            void* pso = (fn && fn->rt_kernel) ? rt::new_pipeline_state(dev, fn, cpd->linked, err)
                                              : dev_new_compute_pso_ex(dev, fn, err, has_stage_in ? stage_in : nullptr);
            if (!pso) {
                pso = objc::alloc_object(g_cls_compute_pso, sizeof(MlrMTLComputePipelineState));
            }
            reflect::set_reflection(refl, opts, true, fn, nullptr);
            return pso;
        }
        static void* dev_new_compute_pso_desc_simple(
            MlrMTLDevice* dev, objc::SEL sel, ComputePipelineDesc* cpd, void** err) {
            return dev_new_compute_pso_desc(dev, sel, cpd, 0, nullptr, err);
        }
    };

    ExtraMetalTypes::cls_heap_desc() = objc::register_class("MTLHeapDescriptor", nsobj, sizeof(ExtraMetalTypes::HeapDesc));
    objc::register_method(ExtraMetalTypes::cls_heap_desc(), "init", default_init_imp<ExtraMetalTypes::HeapDesc>());
    objc::register_method(ExtraMetalTypes::cls_heap_desc(), "setType:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::HeapDesc* h, objc::SEL, uint64_t v) { if (h) h->type = v; }));
    objc::register_method(ExtraMetalTypes::cls_heap_desc(), "type", ::machlator::x86::host_fn(+[](ExtraMetalTypes::HeapDesc* h, objc::SEL) -> uint64_t { return h ? h->type : 0; }));
    objc::register_method(ExtraMetalTypes::cls_heap_desc(), "setSize:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::HeapDesc* h, objc::SEL, uint64_t v) { if (h) h->size = v; }));
    objc::register_method(ExtraMetalTypes::cls_heap_desc(), "size", ::machlator::x86::host_fn(+[](ExtraMetalTypes::HeapDesc* h, objc::SEL) -> uint64_t { return h ? h->size : 0; }));
    objc::register_method(ExtraMetalTypes::cls_heap_desc(), "setStorageMode:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::HeapDesc* h, objc::SEL, uint64_t v) { if (h) h->resource_options = (h->resource_options & ~0xF0ULL) | ((v & 0xFULL) << 4); }));
    objc::register_method(ExtraMetalTypes::cls_heap_desc(), "storageMode", ::machlator::x86::host_fn(+[](ExtraMetalTypes::HeapDesc* h, objc::SEL) -> uint64_t { return h ? ((h->resource_options >> 4) & 0xFULL) : 0; }));
    objc::register_method(ExtraMetalTypes::cls_heap_desc(), "setCpuCacheMode:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::HeapDesc* h, objc::SEL, uint64_t v) { if (h) h->resource_options = (h->resource_options & ~0xFULL) | (v & 0xFULL); }));
    objc::register_method(ExtraMetalTypes::cls_heap_desc(), "cpuCacheMode", ::machlator::x86::host_fn(+[](ExtraMetalTypes::HeapDesc* h, objc::SEL) -> uint64_t { return h ? (h->resource_options & 0xFULL) : 0; }));
    objc::register_method(ExtraMetalTypes::cls_heap_desc(), "setHazardTrackingMode:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::HeapDesc* h, objc::SEL, uint64_t v) { if (h) h->resource_options = (h->resource_options & ~0x300ULL) | ((v & 0x3ULL) << 8); }));
    objc::register_method(ExtraMetalTypes::cls_heap_desc(), "hazardTrackingMode", ::machlator::x86::host_fn(+[](ExtraMetalTypes::HeapDesc* h, objc::SEL) -> uint64_t { return h ? ((h->resource_options >> 8) & 0x3ULL) : 0; }));
    objc::register_method(ExtraMetalTypes::cls_heap_desc(), "setResourceOptions:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::HeapDesc* h, objc::SEL, uint64_t v) { if (h) h->resource_options = v; }));
    objc::register_method(ExtraMetalTypes::cls_heap_desc(), "resourceOptions", ::machlator::x86::host_fn(+[](ExtraMetalTypes::HeapDesc* h, objc::SEL) -> uint64_t { return h ? h->resource_options : 0; }));
    objc::register_method(ExtraMetalTypes::cls_heap_desc(), "setSparsePageSize:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::HeapDesc* h, objc::SEL, uint64_t v) { if (h) h->sparse_page_size = v; }));
    objc::register_method(ExtraMetalTypes::cls_heap_desc(), "sparsePageSize", ::machlator::x86::host_fn(+[](ExtraMetalTypes::HeapDesc* h, objc::SEL) -> uint64_t { return h ? h->sparse_page_size : 0; }));
    objc::register_method(ExtraMetalTypes::cls_heap_desc(), "copyWithZone:", ::machlator::x86::host_fn(&ExtraMetalTypes::hd_copy));

    ExtraMetalTypes::cls_heap() = objc::register_class("MlrMTLHeap", nsobj, sizeof(ExtraMetalTypes::Heap));
    objc::register_method(ExtraMetalTypes::cls_heap(), "device", ::machlator::x86::host_fn(+[](ExtraMetalTypes::Heap* h, objc::SEL) -> void* { return h ? h->device : nullptr; }));
    objc::register_method(ExtraMetalTypes::cls_heap(), "setLabel:", ::machlator::x86::host_fn(&objc::unkept_arg_method));
    objc::register_method(ExtraMetalTypes::cls_heap(), "label", ::machlator::x86::host_fn(+[](ExtraMetalTypes::Heap*, objc::SEL) -> void* { return nullptr; }));
    objc::register_method(ExtraMetalTypes::cls_heap(), "size", ::machlator::x86::host_fn(+[](ExtraMetalTypes::Heap* h, objc::SEL) -> uint64_t { return h ? h->size : 0; }));
    objc::register_method(ExtraMetalTypes::cls_heap(), "usedSize", ::machlator::x86::host_fn(+[](ExtraMetalTypes::Heap* h, objc::SEL) -> uint64_t {
        stage0::g_used_calls.fetch_add(1, std::memory_order_relaxed);
        return h ? __atomic_load_n(&h->used_size, __ATOMIC_RELAXED) : 0;
    }));
    objc::register_method(ExtraMetalTypes::cls_heap(), "currentAllocatedSize", ::machlator::x86::host_fn(+[](ExtraMetalTypes::Heap* h, objc::SEL) -> uint64_t { return h ? h->size : 0; }));
    objc::register_method(ExtraMetalTypes::cls_heap(), "maxAvailableSizeWithAlignment:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::Heap* h, objc::SEL, uint64_t) -> uint64_t {
        const uint64_t used = h ? __atomic_load_n(&h->used_size, __ATOMIC_RELAXED) : 0;
        const uint64_t r = (h && h->size > used) ? (h->size - used) : 0;
        if (h) stage0::note_max_available(h, h->size, r);
        return r;
    }));
    objc::register_method(ExtraMetalTypes::cls_heap(), "type", ::machlator::x86::host_fn(+[](ExtraMetalTypes::Heap* h, objc::SEL) -> uint64_t { return h ? h->type : 0; }));
    objc::register_method(ExtraMetalTypes::cls_heap(), "storageMode", ::machlator::x86::host_fn(+[](ExtraMetalTypes::Heap* h, objc::SEL) -> uint64_t { return h ? h->storage_mode : 0; }));
    objc::register_method(ExtraMetalTypes::cls_heap(), "cpuCacheMode", ::machlator::x86::host_fn(+[](ExtraMetalTypes::Heap* h, objc::SEL) -> uint64_t { return h ? (h->resource_options & 0xFULL) : 0; }));
    objc::register_method(ExtraMetalTypes::cls_heap(), "hazardTrackingMode", ::machlator::x86::host_fn(+[](ExtraMetalTypes::Heap* h, objc::SEL) -> uint64_t { return h ? ((h->resource_options >> 8) & 0x3ULL) : 0; }));
    objc::register_method(ExtraMetalTypes::cls_heap(), "resourceOptions", ::machlator::x86::host_fn(+[](ExtraMetalTypes::Heap* h, objc::SEL) -> uint64_t { return h ? h->resource_options : 0; }));
    objc::register_method(ExtraMetalTypes::cls_heap(), "setPurgeableState:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::Heap* h, objc::SEL, uint64_t s) -> uint64_t { return note_set_purgeable(2, h, s); }));
    objc::register_method(ExtraMetalTypes::cls_heap(), "newBufferWithLength:options:", ::machlator::x86::host_fn(&ExtraMetalTypes::heap_new_buf));
    objc::register_method(ExtraMetalTypes::cls_heap(), "newBufferWithLength:options:offset:", ::machlator::x86::host_fn(&ExtraMetalTypes::heap_new_buf_off));
    objc::register_method(ExtraMetalTypes::cls_heap(), "newTextureWithDescriptor:", ::machlator::x86::host_fn(&ExtraMetalTypes::heap_new_tex));
    objc::register_method(ExtraMetalTypes::cls_heap(), "newTextureWithDescriptor:offset:", ::machlator::x86::host_fn(&ExtraMetalTypes::heap_new_tex_off));
    // MTLCaptureManager / MTLCaptureScope (Xcode GPU capture). UE4's FMetalCaptureManager makes capture scopes for the
    // device and every queue in FMetalDeviceContext's constructor through mtlpp, which dereferences the method table of
    // +sharedCaptureManager's result: a nil manager is a crash, not a no-op. Captures never start here (isCapturing
    // stays NO, startCapture* answers NO); scopes keep their label, device and queue.
    {
        struct CaptureScope : objc::ObjcObject {
            void* device;
            void* queue;
            void* label;
        };
        static objc::ObjcClass* s_cls_scope = objc::register_class("MlrMTLCaptureScope", nsobj, sizeof(CaptureScope));
        static objc::ObjcClass* s_cls_mgr = objc::register_class("MTLCaptureManager", nsobj, sizeof(objc::ObjcObject));
        // LiesofP binds __objc_classrefs 0x105ed6080 to this symbol (weakly: unbound it was nil without a log line).
        resolver.register_host_library_symbol("Metal", "_OBJC_CLASS_$_MTLCaptureManager", s_cls_mgr);
        static std::atomic<void*> s_default_scope{nullptr};
        auto new_scope = +[](void* dev, void* queue) -> void* {
            auto* s = reinterpret_cast<CaptureScope*>(objc::alloc_object(s_cls_scope, sizeof(CaptureScope)));
            s->device = dev;
            s->queue = queue;
            s->label = nullptr;
            return s;
        };
        static void* (*s_new_scope)(void*, void*) = new_scope;
        objc::register_class_method(s_cls_mgr, "sharedCaptureManager", ::machlator::x86::host_fn(+[](void*, objc::SEL) -> void* {
            static void* s_mgr = objc::alloc_object(s_cls_mgr, sizeof(objc::ObjcObject));
            return s_mgr;
        }));
        objc::register_method(s_cls_mgr, "newCaptureScopeWithDevice:", ::machlator::x86::host_fn(+[](void*, objc::SEL, void* dev) -> void* {
            return s_new_scope(dev, nullptr);
        }));
        objc::register_method(s_cls_mgr, "newCaptureScopeWithCommandQueue:", ::machlator::x86::host_fn(+[](void*, objc::SEL, void* q) -> void* {
            void* dev = q ? objc::mlr_objc_msgSend(q, objc::register_selector("device")) : nullptr;
            return s_new_scope(dev, q);
        }));
        objc::register_method(s_cls_mgr, "defaultCaptureScope", ::machlator::x86::host_fn(+[](void*, objc::SEL) -> void* {
            return s_default_scope.load(std::memory_order_acquire);
        }));
        objc::register_method(s_cls_mgr, "setDefaultCaptureScope:", ::machlator::x86::host_fn(+[](void*, objc::SEL, void* s) {
            if (s) objc::retain_object(static_cast<objc::ObjcObject*>(s));
            void* old = s_default_scope.exchange(s, std::memory_order_acq_rel);
            if (old) objc::release_object(static_cast<objc::ObjcObject*>(old));
        }));
        objc::register_method(s_cls_mgr, "isCapturing", ::machlator::x86::host_fn(+[](void*, objc::SEL) -> bool { return false; }));
        objc::register_method(s_cls_mgr, "supportsDestination:", ::machlator::x86::host_fn(+[](void*, objc::SEL, int64_t) -> bool { return false; }));
        auto start_capture = +[](void*, objc::SEL sel, void*) -> bool {
            MLR_LOGW(kTag, "-[MTLCaptureManager %s]: GPU capture is not available here (answered NO)", sel ? sel : "?");
            return false;
        };
        objc::register_method(s_cls_mgr, "startCaptureWithDevice:", ::machlator::x86::host_fn(start_capture));
        objc::register_method(s_cls_mgr, "startCaptureWithCommandQueue:", ::machlator::x86::host_fn(start_capture));
        objc::register_method(s_cls_mgr, "startCaptureWithScope:", ::machlator::x86::host_fn(start_capture));
        objc::register_method(s_cls_mgr, "startCaptureWithDescriptor:error:", ::machlator::x86::host_fn(+[](void*, objc::SEL, void*, void** err) -> bool {
            if (err) *err = nullptr;
            MLR_LOGW(kTag, "-[MTLCaptureManager startCaptureWithDescriptor:error:]: GPU capture is not available here (answered NO)");
            return false;
        }));
        objc::register_method(s_cls_mgr, "stopCapture", ::machlator::x86::host_fn(+[](void*, objc::SEL) {}));
        objc::register_method(s_cls_scope, "beginScope", ::machlator::x86::host_fn(+[](void*, objc::SEL) {}));
        objc::register_method(s_cls_scope, "endScope", ::machlator::x86::host_fn(+[](void*, objc::SEL) {}));
        objc::register_method(s_cls_scope, "device", ::machlator::x86::host_fn(+[](CaptureScope* s, objc::SEL) -> void* { return s ? s->device : nullptr; }));
        objc::register_method(s_cls_scope, "commandQueue", ::machlator::x86::host_fn(+[](CaptureScope* s, objc::SEL) -> void* { return s ? s->queue : nullptr; }));
        objc::register_method(s_cls_scope, "label", ::machlator::x86::host_fn(+[](CaptureScope* s, objc::SEL) -> void* { return s ? s->label : nullptr; }));
        objc::register_method(s_cls_scope, "setLabel:", ::machlator::x86::host_fn(+[](CaptureScope* s, objc::SEL, void* l) {
            if (!s) return;
            if (l) objc::retain_object(static_cast<objc::ObjcObject*>(l));
            if (s->label) objc::release_object(static_cast<objc::ObjcObject*>(s->label));
            s->label = l;
        }));
    }

    ExtraMetalTypes::cls_sampler_desc() = objc::register_class("MTLSamplerDescriptor", nsobj, sizeof(ExtraMetalTypes::SamplerDesc));
    objc::register_method(ExtraMetalTypes::cls_sampler_desc(), "init", default_init_imp<ExtraMetalTypes::SamplerDesc>());
    objc::register_method(ExtraMetalTypes::cls_sampler_desc(), "setMinFilter:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SamplerDesc* s, objc::SEL, uint64_t v) { if (s) s->min_filter = v; }));
    objc::register_method(ExtraMetalTypes::cls_sampler_desc(), "minFilter", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SamplerDesc* s, objc::SEL) -> uint64_t { return s ? s->min_filter : 0; }));
    objc::register_method(ExtraMetalTypes::cls_sampler_desc(), "setMagFilter:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SamplerDesc* s, objc::SEL, uint64_t v) { if (s) s->mag_filter = v; }));
    objc::register_method(ExtraMetalTypes::cls_sampler_desc(), "magFilter", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SamplerDesc* s, objc::SEL) -> uint64_t { return s ? s->mag_filter : 0; }));
    objc::register_method(ExtraMetalTypes::cls_sampler_desc(), "setMipFilter:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SamplerDesc* s, objc::SEL, uint64_t v) { if (s) s->mip_filter = v; }));
    objc::register_method(ExtraMetalTypes::cls_sampler_desc(), "mipFilter", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SamplerDesc* s, objc::SEL) -> uint64_t { return s ? s->mip_filter : 0; }));
    objc::register_method(ExtraMetalTypes::cls_sampler_desc(), "setMaxAnisotropy:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SamplerDesc* s, objc::SEL, uint64_t v) { if (s) s->max_anisotropy = v; }));
    objc::register_method(ExtraMetalTypes::cls_sampler_desc(), "maxAnisotropy", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SamplerDesc* s, objc::SEL) -> uint64_t { return s ? s->max_anisotropy : 1; }));
    objc::register_method(ExtraMetalTypes::cls_sampler_desc(), "setSAddressMode:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SamplerDesc* s, objc::SEL, uint64_t v) { if (s) s->s_addr = v; }));
    objc::register_method(ExtraMetalTypes::cls_sampler_desc(), "sAddressMode", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SamplerDesc* s, objc::SEL) -> uint64_t { return s ? s->s_addr : 0; }));
    objc::register_method(ExtraMetalTypes::cls_sampler_desc(), "setTAddressMode:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SamplerDesc* s, objc::SEL, uint64_t v) { if (s) s->t_addr = v; }));
    objc::register_method(ExtraMetalTypes::cls_sampler_desc(), "tAddressMode", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SamplerDesc* s, objc::SEL) -> uint64_t { return s ? s->t_addr : 0; }));
    objc::register_method(ExtraMetalTypes::cls_sampler_desc(), "setRAddressMode:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SamplerDesc* s, objc::SEL, uint64_t v) { if (s) s->r_addr = v; }));
    objc::register_method(ExtraMetalTypes::cls_sampler_desc(), "rAddressMode", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SamplerDesc* s, objc::SEL) -> uint64_t { return s ? s->r_addr : 0; }));
    objc::register_method(ExtraMetalTypes::cls_sampler_desc(), "setBorderColor:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SamplerDesc* s, objc::SEL, uint64_t v) { if (s) s->border_color = v; }));
    objc::register_method(ExtraMetalTypes::cls_sampler_desc(), "borderColor", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SamplerDesc* s, objc::SEL) -> uint64_t { return s ? s->border_color : 0; }));
    objc::register_method(ExtraMetalTypes::cls_sampler_desc(), "setNormalizedCoordinates:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SamplerDesc* s, objc::SEL, bool v) { if (s) s->norm_coords = v; }));
    objc::register_method(ExtraMetalTypes::cls_sampler_desc(), "normalizedCoordinates", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SamplerDesc* s, objc::SEL) -> bool { return s ? s->norm_coords : true; }));
    objc::register_method(ExtraMetalTypes::cls_sampler_desc(), "setLodMinClamp:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SamplerDesc* s, objc::SEL, float v) { if (s) s->lod_min = v; }));
    objc::register_method(ExtraMetalTypes::cls_sampler_desc(), "lodMinClamp", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SamplerDesc* s, objc::SEL) -> float { return s ? s->lod_min : 0.0f; }));
    objc::register_method(ExtraMetalTypes::cls_sampler_desc(), "setLodMaxClamp:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SamplerDesc* s, objc::SEL, float v) { if (s) s->lod_max = v; }));
    objc::register_method(ExtraMetalTypes::cls_sampler_desc(), "lodMaxClamp", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SamplerDesc* s, objc::SEL) -> float { return s ? s->lod_max : 1000.0f; }));
    objc::register_method(ExtraMetalTypes::cls_sampler_desc(), "setLodAverage:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SamplerDesc* s, objc::SEL, bool v) { if (s) s->lod_avg = v; }));
    objc::register_method(ExtraMetalTypes::cls_sampler_desc(), "lodAverage", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SamplerDesc* s, objc::SEL) -> bool { return s ? s->lod_avg : false; }));
    objc::register_method(ExtraMetalTypes::cls_sampler_desc(), "setLodBias:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SamplerDesc* s, objc::SEL, float v) { if (s) s->lod_bias = v; }));
    objc::register_method(ExtraMetalTypes::cls_sampler_desc(), "lodBias", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SamplerDesc* s, objc::SEL) -> float { return s ? s->lod_bias : 0.0f; }));
    objc::register_method(ExtraMetalTypes::cls_sampler_desc(), "setCompareFunction:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SamplerDesc* s, objc::SEL, uint64_t v) { if (s) s->compare_fn = v; }));
    objc::register_method(ExtraMetalTypes::cls_sampler_desc(), "compareFunction", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SamplerDesc* s, objc::SEL) -> uint64_t { return s ? s->compare_fn : 0; }));
    objc::register_method(ExtraMetalTypes::cls_sampler_desc(), "setReductionMode:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SamplerDesc* s, objc::SEL, uint64_t v) { if (s) s->reduction_mode = v; }));
    objc::register_method(ExtraMetalTypes::cls_sampler_desc(), "reductionMode", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SamplerDesc* s, objc::SEL) -> uint64_t { return s ? s->reduction_mode : 0; }));
    objc::register_method(ExtraMetalTypes::cls_sampler_desc(), "setSupportArgumentBuffers:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SamplerDesc* s, objc::SEL, bool v) { if (s) s->support_arg_buf = v; }));
    objc::register_method(ExtraMetalTypes::cls_sampler_desc(), "supportArgumentBuffers", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SamplerDesc* s, objc::SEL) -> bool { return s ? s->support_arg_buf : false; }));
    objc::register_method(ExtraMetalTypes::cls_sampler_desc(), "setLabel:", ::machlator::x86::host_fn(&objc::unkept_arg_method));
    objc::register_method(ExtraMetalTypes::cls_sampler_desc(), "label", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SamplerDesc*, objc::SEL) -> void* { return nullptr; }));

    ExtraMetalTypes::cls_sampler() = objc::register_class("MlrMTLSamplerState", nsobj, sizeof(ExtraMetalTypes::SamplerState));
    objc::register_method(ExtraMetalTypes::cls_sampler(), "device", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SamplerState* s, objc::SEL) -> void* { return s ? s->device : nullptr; }));
    objc::register_method(ExtraMetalTypes::cls_sampler(), "setLabel:", ::machlator::x86::host_fn(&objc::unkept_arg_method));
    objc::register_method(ExtraMetalTypes::cls_sampler(), "label", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SamplerState*, objc::SEL) -> void* { return nullptr; }));
    objc::register_method(ExtraMetalTypes::cls_sampler(), "gpuResourceID", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SamplerState* s, objc::SEL) -> uint64_t { return s ? s->gpu_id : 0; }));

    objc::register_method(g_cls_device, "newHeapWithDescriptor:", ::machlator::x86::host_fn(&ExtraMetalTypes::dev_new_heap));
    objc::register_method(g_cls_device, "newSamplerStateWithDescriptor:", ::machlator::x86::host_fn(&ExtraMetalTypes::dev_new_sampler));
    objc::register_method(g_cls_device, "newSharedEvent", ::machlator::x86::host_fn(&ExtraMetalTypes::dev_new_shared_event));

    ExtraMetalTypes::cls_shared_event() = objc::register_class("MlrMTLSharedEvent", nsobj, sizeof(ExtraMetalTypes::SharedEvent));
    objc::register_method(ExtraMetalTypes::cls_shared_event(), "device", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SharedEvent* e, objc::SEL) -> void* { return e ? e->device : nullptr; }));
    objc::register_method(ExtraMetalTypes::cls_shared_event(), "signaledValue", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SharedEvent* e, objc::SEL) -> uint64_t {
        if (!e) return 0;
        uint64_t v = e->signaled_value.load(std::memory_order_acquire);
        gpu_polls::ev_reads.fetch_add(1, std::memory_order_relaxed);
        if (v < e->encoded_max.load(std::memory_order_relaxed)) gpu_polls::ev_reads_behind.fetch_add(1, std::memory_order_relaxed);
        return v;
    }));
    objc::register_method(ExtraMetalTypes::cls_shared_event(), "setSignaledValue:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SharedEvent* e, objc::SEL, uint64_t v) {
        if (!e) return;
        mirrors::flush();
        ev_order::on_cpu_signal(e, v);
        set_shared_event_value(e, &e->signaled_value, v);
    }));
    // Listener blocks run on the dispatch queue of the MTLSharedEventListener (until 0.3.8 on the GPU completion
    // thread, where a block that waited for another command buffer stopped every completion).
    objc::register_method(ExtraMetalTypes::cls_shared_event(), "notifyListener:atValue:block:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SharedEvent* e, objc::SEL, void* listener, uint64_t v, void* block) {
        if (e) add_event_listener(e, &e->signaled_value, v, block, event_listener_queue(listener));
    }));
    objc::register_method(ExtraMetalTypes::cls_shared_event(), "waitUntilSignaledValue:timeoutMS:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SharedEvent* e, objc::SEL, uint64_t v, uint64_t ms) -> bool {
        if (!e) return false;
        gpu_polls::ev_waits.fetch_add(1, std::memory_order_relaxed);
        gpu_polls::wait_ms[ms == 0 ? 0 : ms <= 16 ? 1 : ms <= 100 ? 2 : 3].fetch_add(1, std::memory_order_relaxed);
        if (ms > 100) {
            static std::atomic<bool> s_logged{false};
            if (!s_logged.exchange(true, std::memory_order_relaxed)) {
                MLR_LOGI(kTag, "waitUntilSignaledValue: first call with a long timeout: %llu ms (value %llu, current %llu)",
                         static_cast<unsigned long long>(ms), static_cast<unsigned long long>(v),
                         static_cast<unsigned long long>(e->signaled_value.load(std::memory_order_relaxed)));
            }
        }
        const int64_t t0 = mono_now_ns();
        const bool ok = wait_shared_event(&e->signaled_value, v, ms);  // UINT64_MAX ("as long as it takes") capped there
        gpu_polls::ev_wait_ns.fetch_add(static_cast<uint64_t>(mono_now_ns() - t0), std::memory_order_relaxed);
        if (!ok) gpu_polls::ev_wait_fails.fetch_add(1, std::memory_order_relaxed);
        return ok;
    }));
    objc::register_method(ExtraMetalTypes::cls_shared_event(), "newSharedEventHandle", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SharedEvent*, objc::SEL) -> void* { return nullptr; }));
    objc::register_method(ExtraMetalTypes::cls_shared_event(), "setLabel:", ::machlator::x86::host_fn(&objc::unkept_arg_method));
    objc::register_method(ExtraMetalTypes::cls_shared_event(), "label", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SharedEvent*, objc::SEL) -> void* { return nullptr; }));

    objc::register_method(g_cls_device, "newRenderPipelineStateWithDescriptor:error:", ::machlator::x86::host_fn(&dev_new_render_pso));
    // The reflection the options ask for, from the functions' AIR (metal_runtime_reflection.inl).
    objc::register_method(g_cls_device, "newRenderPipelineStateWithDescriptor:options:reflection:error:",
        ::machlator::x86::host_fn(+[](MlrMTLDevice* dev, objc::SEL s, MlrMTLRenderPipelineDescriptor* desc,
                                        uint64_t options, void** reflection, void** err) -> void* {
            void* pso = dev_new_render_pso(dev, s, desc, err);
            reflect::set_reflection(reflection, pso ? options : 0, false, desc ? desc->vertex_fn : nullptr,
                                    desc ? desc->fragment_fn : nullptr);
            return pso;
        }));

    objc::register_method(g_cls_device, "newComputePipelineStateWithFunction:error:", ::machlator::x86::host_fn(&dev_new_compute_pso));
    objc::register_method(g_cls_device, "newComputePipelineStateWithFunction:options:reflection:error:",
        ::machlator::x86::host_fn(+[](MlrMTLDevice* dev, objc::SEL s, MlrMTLFunction* fn, uint64_t options,
                                        void** reflection, void** err) -> void* {
            void* pso = dev_new_compute_pso(dev, s, fn, err);
            reflect::set_reflection(reflection, pso ? options : 0, true, fn, nullptr);
            return pso;
        }));
    objc::register_method(g_cls_device, "newComputePipelineStateWithDescriptor:options:reflection:error:", ::machlator::x86::host_fn(&ExtraMetalTypes::dev_new_compute_pso_desc));
    objc::register_method(g_cls_device, "newComputePipelineStateWithDescriptor:error:", ::machlator::x86::host_fn(&ExtraMetalTypes::dev_new_compute_pso_desc_simple));
    objc::register_method(g_cls_device, "newDepthStencilStateWithDescriptor:", ::machlator::x86::host_fn(&ExtraMetalTypes::dev_new_depth_stencil));

    ExtraMetalTypes::cls_stencil_desc() = objc::register_class("MTLStencilDescriptor", nsobj, sizeof(ExtraMetalTypes::StencilDesc));
    objc::register_method(ExtraMetalTypes::cls_stencil_desc(), "init", default_init_imp<ExtraMetalTypes::StencilDesc>());
    objc::register_method(ExtraMetalTypes::cls_stencil_desc(), "setStencilCompareFunction:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::StencilDesc* s, objc::SEL, uint64_t v) { if (s) s->stencil_cmp = v; }));
    objc::register_method(ExtraMetalTypes::cls_stencil_desc(), "stencilCompareFunction", ::machlator::x86::host_fn(+[](ExtraMetalTypes::StencilDesc* s, objc::SEL) -> uint64_t { return s ? s->stencil_cmp : 7; }));
    objc::register_method(ExtraMetalTypes::cls_stencil_desc(), "setStencilFailureOperation:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::StencilDesc* s, objc::SEL, uint64_t v) { if (s) s->stencil_fail = v; }));
    objc::register_method(ExtraMetalTypes::cls_stencil_desc(), "setDepthFailureOperation:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::StencilDesc* s, objc::SEL, uint64_t v) { if (s) s->depth_fail = v; }));
    objc::register_method(ExtraMetalTypes::cls_stencil_desc(), "setDepthStencilPassOperation:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::StencilDesc* s, objc::SEL, uint64_t v) { if (s) s->pass_op = v; }));
    objc::register_method(ExtraMetalTypes::cls_stencil_desc(), "setReadMask:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::StencilDesc* s, objc::SEL, uint32_t v) { if (s) s->read_mask = v; }));
    objc::register_method(ExtraMetalTypes::cls_stencil_desc(), "setWriteMask:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::StencilDesc* s, objc::SEL, uint32_t v) { if (s) s->write_mask = v; }));
    objc::register_method(ExtraMetalTypes::cls_stencil_desc(), "stencilFailureOperation", ::machlator::x86::host_fn(+[](ExtraMetalTypes::StencilDesc* s, objc::SEL) -> uint64_t { return s ? s->stencil_fail : 0; }));
    objc::register_method(ExtraMetalTypes::cls_stencil_desc(), "depthFailureOperation", ::machlator::x86::host_fn(+[](ExtraMetalTypes::StencilDesc* s, objc::SEL) -> uint64_t { return s ? s->depth_fail : 0; }));
    objc::register_method(ExtraMetalTypes::cls_stencil_desc(), "depthStencilPassOperation", ::machlator::x86::host_fn(+[](ExtraMetalTypes::StencilDesc* s, objc::SEL) -> uint64_t { return s ? s->pass_op : 0; }));
    objc::register_method(ExtraMetalTypes::cls_stencil_desc(), "readMask", ::machlator::x86::host_fn(+[](ExtraMetalTypes::StencilDesc* s, objc::SEL) -> uint32_t { return s ? s->read_mask : 0xFFFFFFFFu; }));
    objc::register_method(ExtraMetalTypes::cls_stencil_desc(), "writeMask", ::machlator::x86::host_fn(+[](ExtraMetalTypes::StencilDesc* s, objc::SEL) -> uint32_t { return s ? s->write_mask : 0xFFFFFFFFu; }));

    ExtraMetalTypes::cls_ds_desc() = objc::register_class("MTLDepthStencilDescriptor", nsobj, sizeof(ExtraMetalTypes::DepthStencilDesc));
    objc::register_method(ExtraMetalTypes::cls_ds_desc(), "init", default_init_imp<ExtraMetalTypes::DepthStencilDesc>());
    objc::register_method(ExtraMetalTypes::cls_ds_desc(), "setDepthCompareFunction:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::DepthStencilDesc* d, objc::SEL, uint64_t v) { if (d) d->depth_cmp = v; }));
    objc::register_method(ExtraMetalTypes::cls_ds_desc(), "depthCompareFunction", ::machlator::x86::host_fn(+[](ExtraMetalTypes::DepthStencilDesc* d, objc::SEL) -> uint64_t { return d ? d->depth_cmp : 7; }));
    objc::register_method(ExtraMetalTypes::cls_ds_desc(), "setDepthWriteEnabled:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::DepthStencilDesc* d, objc::SEL, bool v) { if (d) d->depth_write = v; }));
    objc::register_method(ExtraMetalTypes::cls_ds_desc(), "isDepthWriteEnabled", ::machlator::x86::host_fn(+[](ExtraMetalTypes::DepthStencilDesc* d, objc::SEL) -> bool { return d ? d->depth_write : false; }));
    objc::register_method(ExtraMetalTypes::cls_ds_desc(), "setFrontFaceStencil:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::DepthStencilDesc* d, objc::SEL, ExtraMetalTypes::StencilDesc* s) { if (d) ExtraMetalTypes::ds_desc_set_face(d, false, s); }));
    objc::register_method(ExtraMetalTypes::cls_ds_desc(), "frontFaceStencil", ::machlator::x86::host_fn(+[](ExtraMetalTypes::DepthStencilDesc* d, objc::SEL) -> void* { return d ? ExtraMetalTypes::ds_desc_face(d, false) : nullptr; }));
    objc::register_method(ExtraMetalTypes::cls_ds_desc(), "setBackFaceStencil:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::DepthStencilDesc* d, objc::SEL, ExtraMetalTypes::StencilDesc* s) { if (d) ExtraMetalTypes::ds_desc_set_face(d, true, s); }));
    objc::register_method(ExtraMetalTypes::cls_ds_desc(), "backFaceStencil", ::machlator::x86::host_fn(+[](ExtraMetalTypes::DepthStencilDesc* d, objc::SEL) -> void* { return d ? ExtraMetalTypes::ds_desc_face(d, true) : nullptr; }));
    objc::register_method(ExtraMetalTypes::cls_ds_desc(), "setLabel:", ::machlator::x86::host_fn(&objc::unkept_arg_method));

    ExtraMetalTypes::cls_ds_state() = objc::register_class("MlrMTLDepthStencilState", nsobj, sizeof(ExtraMetalTypes::DepthStencilState));
    objc::register_method(ExtraMetalTypes::cls_ds_state(), "device", ::machlator::x86::host_fn(+[](ExtraMetalTypes::DepthStencilState* s, objc::SEL) -> void* { return s ? s->device : nullptr; }));
    objc::register_method(ExtraMetalTypes::cls_ds_state(), "label", ::machlator::x86::host_fn(+[](ExtraMetalTypes::DepthStencilState*, objc::SEL) -> void* { return nullptr; }));

    ExtraMetalTypes::cls_compute_desc() = objc::register_class("MTLComputePipelineDescriptor", nsobj, sizeof(ExtraMetalTypes::ComputePipelineDesc));
    objc::register_method(ExtraMetalTypes::cls_compute_desc(), "init", default_init_imp<ExtraMetalTypes::ComputePipelineDesc>());
    objc::register_method(ExtraMetalTypes::cls_compute_desc(), "setComputeFunction:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::ComputePipelineDesc* d, objc::SEL, MlrMTLFunction* fn) {
        if (!d) return;
        hold_function(d->compute_fn, fn);  // strong reference, as in Metal
        objc::set_object_dtor(d, &ExtraMetalTypes::cpd_dtor);
    }));
    objc::register_method(ExtraMetalTypes::cls_compute_desc(), "setLinkedFunctions:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::ComputePipelineDesc* d, objc::SEL, objc::ObjcObject* l) {
        if (!d || d->linked == l) return;
        if (l) objc::retain_object(l);
        if (d->linked) objc::release_object(d->linked);
        d->linked = l;
        objc::set_object_dtor(d, &ExtraMetalTypes::cpd_dtor);
    }));
    objc::register_method(ExtraMetalTypes::cls_compute_desc(), "linkedFunctions", ::machlator::x86::host_fn(+[](ExtraMetalTypes::ComputePipelineDesc* d, objc::SEL) -> void* { return d ? d->linked : nullptr; }));
    // The depth of calls through function pointers: the translator inlines them, there is no stack to size.
    objc::register_method(ExtraMetalTypes::cls_compute_desc(), "setMaxCallStackDepth:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::ComputePipelineDesc*, objc::SEL, uint64_t) {}));
    objc::register_method(ExtraMetalTypes::cls_compute_desc(), "computeFunction", ::machlator::x86::host_fn(+[](ExtraMetalTypes::ComputePipelineDesc* d, objc::SEL) -> void* { return d ? d->compute_fn : nullptr; }));
    objc::register_method(ExtraMetalTypes::cls_compute_desc(), "setThreadGroupSizeIsMultipleOfThreadExecutionWidth:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::ComputePipelineDesc* d, objc::SEL, bool v) { if (d) d->thread_group_size_is_multiple = v; }));
    objc::register_method(ExtraMetalTypes::cls_compute_desc(), "setMaxTotalThreadsPerThreadgroup:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::ComputePipelineDesc* d, objc::SEL, uint64_t v) { if (d) d->max_total_threads = v; }));
    objc::register_method(ExtraMetalTypes::cls_compute_desc(), "maxTotalThreadsPerThreadgroup", ::machlator::x86::host_fn(+[](ExtraMetalTypes::ComputePipelineDesc* d, objc::SEL) -> uint64_t { return d ? d->max_total_threads : 0; }));
    objc::register_method(ExtraMetalTypes::cls_compute_desc(), "threadGroupSizeIsMultipleOfThreadExecutionWidth", ::machlator::x86::host_fn(+[](ExtraMetalTypes::ComputePipelineDesc* d, objc::SEL) -> bool { return d && d->thread_group_size_is_multiple; }));
    objc::register_method(ExtraMetalTypes::cls_compute_desc(), "setBinaryArchives:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::ComputePipelineDesc*, objc::SEL, void*) {}));
    objc::register_method(ExtraMetalTypes::cls_compute_desc(), "setSupportAddingBinaryFunctions:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::ComputePipelineDesc*, objc::SEL, bool) {}));
    objc::register_method(ExtraMetalTypes::cls_compute_desc(), "setLabel:", ::machlator::x86::host_fn(&objc::unkept_arg_method));
    objc::register_method(ExtraMetalTypes::cls_compute_desc(), "reset", ::machlator::x86::host_fn(+[](ExtraMetalTypes::ComputePipelineDesc* d, objc::SEL) { if (d) { ExtraMetalTypes::cpd_dtor(d); d->thread_group_size_is_multiple = false; d->max_total_threads = 1024; } }));

    g_cls_buffer = objc::register_class("MlrMTLBuffer", nsobj, sizeof(MlrMTLBuffer));
    objc::register_method(g_cls_buffer, "contents", ::machlator::x86::host_fn(&buf_contents));
    objc::register_method(g_cls_buffer, "length", ::machlator::x86::host_fn(&buf_length));
    objc::register_method(g_cls_buffer, "allocatedSize", ::machlator::x86::host_fn(&buf_allocated_size));
    // makeAliasable / isAliasable: the range of a buffer placed in a heap goes back to the heap (heapmem).
    objc::register_method(g_cls_buffer, "makeAliasable", ::machlator::x86::host_fn(+[](MlrMTLBuffer* b, objc::SEL) {
        if (b) heap_use::gone(b);  // its bytes are the heap's again
        stage0::make_aliasable(b);
        if (b) heapmem::make_aliasable(heapmem::handle_of(b->vk_buf.buffer));
    }));
    objc::register_method(g_cls_buffer, "isAliasable", ::machlator::x86::host_fn(+[](MlrMTLBuffer* b, objc::SEL) -> bool {
        return b && heapmem::is_aliasable(heapmem::handle_of(b->vk_buf.buffer));
    }));
    objc::register_method(g_cls_buffer, "gpuAddress", ::machlator::x86::host_fn(&buf_gpu_address));
    objc::register_method(g_cls_buffer, "didModifyRange:", ::machlator::x86::host_fn(&buf_did_modify));
    objc::register_method(g_cls_buffer, "device", ::machlator::x86::host_fn(+[](MlrMTLBuffer* b, objc::SEL) -> void* { return b ? b->device : nullptr; }));
    objc::register_method(g_cls_buffer, "storageMode", ::machlator::x86::host_fn(+[](MlrMTLBuffer* b, objc::SEL) -> uint64_t { return b ? ((b->options >> 4) & 0xFULL) : 0; }));
    objc::register_method(g_cls_buffer, "cpuCacheMode", ::machlator::x86::host_fn(+[](MlrMTLBuffer* b, objc::SEL) -> uint64_t { return b ? (b->options & 0xFULL) : 0; }));
    objc::register_method(g_cls_buffer, "hazardTrackingMode", ::machlator::x86::host_fn(+[](MlrMTLBuffer* b, objc::SEL) -> uint64_t { return b ? ((b->options >> 8) & 0x3ULL) : 0; }));
    objc::register_method(g_cls_buffer, "resourceOptions", ::machlator::x86::host_fn(+[](MlrMTLBuffer* b, objc::SEL) -> uint64_t { return b ? b->options : 0; }));
    objc::register_method(g_cls_buffer, "heap", ::machlator::x86::host_fn(+[](MlrMTLBuffer* b, objc::SEL) -> void* { return b ? b->heap : nullptr; }));
    objc::register_method(g_cls_buffer, "heapOffset", ::machlator::x86::host_fn(+[](MlrMTLBuffer* b, objc::SEL) -> uint64_t {
        return b ? heapmem::fixed_offset(heapmem::handle_of(b->vk_buf.buffer)) : 0;
    }));
    // The label only feeds the GPU-fault report (which buffer holds a faulting address / bad pointer).
    objc::register_method(g_cls_buffer, "setLabel:", ::machlator::x86::host_fn(+[](MlrMTLBuffer* b, objc::SEL, void* ns) {
        objc::vouch_unkept(ns);  // only its text is copied below
        if (!b || !ns || !b->vk_buf.device_address) return;
        const auto* s = static_cast<const char*>(objc::mlr_objc_msgSend(ns, objc::register_selector("UTF8String")));
        if (!s || !*s) return;
        std::lock_guard lock(g_buf_range_mtx);
        auto it = g_buf_ranges.find(b->vk_buf.device_address);
        if (it != g_buf_ranges.end()) {
            it->second.label = "MTLBuffer '" + std::string(s, strnlen(s, 96)) + "' (len=" + std::to_string(it->second.size) + ")";
        }
    }));
    objc::register_method(g_cls_buffer, "label", ::machlator::x86::host_fn(+[](MlrMTLBuffer*, objc::SEL) -> void* { return nullptr; }));
    objc::register_method(g_cls_buffer, "setPurgeableState:", ::machlator::x86::host_fn(+[](MlrMTLBuffer* b, objc::SEL, uint64_t s) -> uint64_t { return note_set_purgeable(0, b, s); }));
    objc::register_method(g_cls_buffer, "newTextureWithDescriptor:offset:bytesPerRow:", ::machlator::x86::host_fn(+[](MlrMTLBuffer* b, objc::SEL, MlrMTLTextureDescriptor* td, uint64_t off, uint64_t bpr) -> void* {
        // Texture buffers alias the buffer memory; single-level 2D textures are linear images over it where the device
        // allows (dev_new_texture logs each outcome).
        t_tbuf_backing = b;
        t_tbuf_backing_off = off;
        t_tbuf_backing_bpr = bpr;
        void* t = dev_new_texture(b ? b->device : g_default_device, nullptr, td);
        t_tbuf_backing = nullptr;
        t_tbuf_backing_off = 0;
        t_tbuf_backing_bpr = 0;
        return t;
    }));

    register_metalfx_classes(nsobj);

    g_cls_tex_desc = objc::register_class("MTLTextureDescriptor", nsobj, sizeof(MlrMTLTextureDescriptor));
    objc::register_method(g_cls_tex_desc, "init", default_init_imp<MlrMTLTextureDescriptor>());
    objc::register_method(g_cls_tex_desc, "setSwizzle:", ::machlator::x86::host_fn(+[](MlrMTLTextureDescriptor* d, objc::SEL, uint32_t v) { if (d) d->swizzle = v; }));
    objc::register_method(g_cls_tex_desc, "swizzle", ::machlator::x86::host_fn(+[](MlrMTLTextureDescriptor* d, objc::SEL) -> uint32_t { return d ? d->swizzle : kTexSwizzleIdentity; }));
    // +0 convenience constructors: the caller's autorelease pool owns the descriptor.
    objc::register_class_method(g_cls_tex_desc, "texture2DDescriptorWithPixelFormat:width:height:mipmapped:",
        ::machlator::x86::host_fn(+[](objc::ObjcClass* c, objc::SEL s, uint64_t fmt, uint64_t w, uint64_t h, bool m) -> void* {
            return objc::autorelease_object(static_cast<objc::ObjcObject*>(texdesc_2d(c, s, fmt, w, h, m)));
        }));
    objc::register_class_method(g_cls_tex_desc, "textureCubeDescriptorWithPixelFormat:size:mipmapped:",
        ::machlator::x86::host_fn(+[](objc::ObjcClass* c, objc::SEL s, uint64_t fmt, uint64_t size, bool m) -> void* {
            return objc::autorelease_object(static_cast<objc::ObjcObject*>(texdesc_cube(c, s, fmt, size, m)));
        }));
    objc::register_class_method(g_cls_tex_desc, "textureBufferDescriptorWithPixelFormat:width:resourceOptions:usage:",
        ::machlator::x86::host_fn(+[](objc::ObjcClass* c, objc::SEL s, uint64_t fmt, uint64_t w, uint64_t opts, uint64_t usage) -> void* {
            return objc::autorelease_object(static_cast<objc::ObjcObject*>(texdesc_buf(c, s, fmt, w, opts, usage)));
        }));
    objc::register_method(g_cls_tex_desc, "setTextureType:", ::machlator::x86::host_fn(+[](MlrMTLTextureDescriptor* d, objc::SEL, uint64_t v) { if (d) d->texture_type = v; }));
    objc::register_method(g_cls_tex_desc, "textureType", ::machlator::x86::host_fn(+[](MlrMTLTextureDescriptor* d, objc::SEL) -> uint64_t { return d ? d->texture_type : 2; }));
    objc::register_method(g_cls_tex_desc, "setPixelFormat:", ::machlator::x86::host_fn(+[](MlrMTLTextureDescriptor* d, objc::SEL, uint64_t v) { if (d) d->pixel_format = v; }));
    objc::register_method(g_cls_tex_desc, "pixelFormat", ::machlator::x86::host_fn(+[](MlrMTLTextureDescriptor* d, objc::SEL) -> uint64_t { return d ? d->pixel_format : 0; }));
    objc::register_method(g_cls_tex_desc, "setWidth:", ::machlator::x86::host_fn(+[](MlrMTLTextureDescriptor* d, objc::SEL, uint64_t v) { if (d) d->width = v; }));
    objc::register_method(g_cls_tex_desc, "width", ::machlator::x86::host_fn(+[](MlrMTLTextureDescriptor* d, objc::SEL) -> uint64_t { return d ? d->width : 1; }));
    objc::register_method(g_cls_tex_desc, "setHeight:", ::machlator::x86::host_fn(+[](MlrMTLTextureDescriptor* d, objc::SEL, uint64_t v) { if (d) d->height = v; }));
    objc::register_method(g_cls_tex_desc, "height", ::machlator::x86::host_fn(+[](MlrMTLTextureDescriptor* d, objc::SEL) -> uint64_t { return d ? d->height : 1; }));
    objc::register_method(g_cls_tex_desc, "setDepth:", ::machlator::x86::host_fn(+[](MlrMTLTextureDescriptor* d, objc::SEL, uint64_t v) { if (d) d->depth = v; }));
    objc::register_method(g_cls_tex_desc, "depth", ::machlator::x86::host_fn(+[](MlrMTLTextureDescriptor* d, objc::SEL) -> uint64_t { return d ? d->depth : 1; }));
    objc::register_method(g_cls_tex_desc, "setMipmapLevelCount:", ::machlator::x86::host_fn(+[](MlrMTLTextureDescriptor* d, objc::SEL, uint64_t v) { if (d) d->mipmap_level_count = v; }));
    objc::register_method(g_cls_tex_desc, "mipmapLevelCount", ::machlator::x86::host_fn(+[](MlrMTLTextureDescriptor* d, objc::SEL) -> uint64_t { return d ? d->mipmap_level_count : 1; }));
    objc::register_method(g_cls_tex_desc, "setArrayLength:", ::machlator::x86::host_fn(+[](MlrMTLTextureDescriptor* d, objc::SEL, uint64_t v) { if (d) d->array_length = v; }));
    objc::register_method(g_cls_tex_desc, "arrayLength", ::machlator::x86::host_fn(+[](MlrMTLTextureDescriptor* d, objc::SEL) -> uint64_t { return d ? d->array_length : 1; }));
    objc::register_method(g_cls_tex_desc, "setSampleCount:", ::machlator::x86::host_fn(+[](MlrMTLTextureDescriptor* d, objc::SEL, uint64_t v) { if (d) d->sample_count = v; }));
    objc::register_method(g_cls_tex_desc, "sampleCount", ::machlator::x86::host_fn(+[](MlrMTLTextureDescriptor* d, objc::SEL) -> uint64_t { return d ? d->sample_count : 1; }));
    objc::register_method(g_cls_tex_desc, "setCpuCacheMode:", ::machlator::x86::host_fn(+[](MlrMTLTextureDescriptor* d, objc::SEL, uint64_t v) { if (d) d->resource_options = (d->resource_options & ~0xFULL) | (v & 0xFULL); }));
    objc::register_method(g_cls_tex_desc, "cpuCacheMode", ::machlator::x86::host_fn(+[](MlrMTLTextureDescriptor* d, objc::SEL) -> uint64_t { return d ? (d->resource_options & 0xFULL) : 0; }));
    objc::register_method(g_cls_tex_desc, "setStorageMode:", ::machlator::x86::host_fn(+[](MlrMTLTextureDescriptor* d, objc::SEL, uint64_t v) { if (d) d->resource_options = (d->resource_options & ~0xF0ULL) | ((v & 0xFULL) << 4); }));
    objc::register_method(g_cls_tex_desc, "storageMode", ::machlator::x86::host_fn(+[](MlrMTLTextureDescriptor* d, objc::SEL) -> uint64_t { return d ? ((d->resource_options >> 4) & 0xFULL) : 0; }));
    objc::register_method(g_cls_tex_desc, "setHazardTrackingMode:", ::machlator::x86::host_fn(+[](MlrMTLTextureDescriptor* d, objc::SEL, uint64_t v) { if (d) d->resource_options = (d->resource_options & ~0x300ULL) | ((v & 0x3ULL) << 8); }));
    objc::register_method(g_cls_tex_desc, "hazardTrackingMode", ::machlator::x86::host_fn(+[](MlrMTLTextureDescriptor* d, objc::SEL) -> uint64_t { return d ? ((d->resource_options >> 8) & 0x3ULL) : 0; }));
    objc::register_method(g_cls_tex_desc, "setResourceOptions:", ::machlator::x86::host_fn(+[](MlrMTLTextureDescriptor* d, objc::SEL, uint64_t v) { if (d) d->resource_options = v; }));
    objc::register_method(g_cls_tex_desc, "resourceOptions", ::machlator::x86::host_fn(+[](MlrMTLTextureDescriptor* d, objc::SEL) -> uint64_t { return d ? d->resource_options : 0; }));
    objc::register_method(g_cls_tex_desc, "setUsage:", ::machlator::x86::host_fn(&texdesc_set_usage));
    objc::register_method(g_cls_tex_desc, "usage", ::machlator::x86::host_fn(+[](MlrMTLTextureDescriptor* d, objc::SEL) -> uint64_t { return d ? d->usage : 1; }));
    objc::register_method(g_cls_tex_desc, "setAllowGPUOptimizedContents:", ::machlator::x86::host_fn(+[](MlrMTLTextureDescriptor* d, objc::SEL, bool v) { if (d) d->allow_gpu_opt = v; }));
    objc::register_method(g_cls_tex_desc, "allowGPUOptimizedContents", ::machlator::x86::host_fn(+[](MlrMTLTextureDescriptor* d, objc::SEL) -> bool { return d ? d->allow_gpu_opt : true; }));
    objc::register_method(g_cls_tex_desc, "copyWithZone:", ::machlator::x86::host_fn(+[](MlrMTLTextureDescriptor* s, objc::SEL, void*) -> void* {
        auto* d = static_cast<MlrMTLTextureDescriptor*>(objc::alloc_object(g_cls_tex_desc, sizeof(MlrMTLTextureDescriptor)));
        if (s) { objc::ObjcObject base = *static_cast<objc::ObjcObject*>(d); *d = *s; *static_cast<objc::ObjcObject*>(d) = base; }
        return d;
    }));

    g_cls_texture = objc::register_class("MlrMTLTexture", nsobj, sizeof(MlrMTLTexture));
    objc::register_method(g_cls_texture, "device", ::machlator::x86::host_fn(+[](MlrMTLTexture* t, objc::SEL) -> void* { return t ? t->device : nullptr; }));
    objc::register_method(g_cls_texture, "width", ::machlator::x86::host_fn(&tex_width));
    objc::register_method(g_cls_texture, "height", ::machlator::x86::host_fn(&tex_height));
    objc::register_method(g_cls_texture, "depth", ::machlator::x86::host_fn(&tex_depth));
    objc::register_method(g_cls_texture, "mipmapLevelCount", ::machlator::x86::host_fn(&tex_mipmap_level_count));
    objc::register_method(g_cls_texture, "arrayLength", ::machlator::x86::host_fn(&tex_array_length));
    objc::register_method(g_cls_texture, "sampleCount", ::machlator::x86::host_fn(+[](MlrMTLTexture* t, objc::SEL) -> uint64_t { return t ? t->sample_count : 1; }));
    // Palworld (0.1.58 log 150915, RHIThread): texture.buffer is the MTLBuffer a texture buffer lives in. parentTexture:
    // nil for a texture that is not a view.
    objc::register_method(g_cls_texture, "buffer", ::machlator::x86::host_fn(+[](MlrMTLTexture* t, objc::SEL) -> void* { return t ? t->tbuf_backing : nullptr; }));
    objc::register_method(g_cls_texture, "parentTexture", ::machlator::x86::host_fn(+[](MlrMTLTexture* t, objc::SEL) -> void* { return t && !t->heap_twin ? t->parent : nullptr; }));
    objc::register_method(g_cls_texture, "textureType",::machlator::x86::host_fn(+[](MlrMTLTexture* t, objc::SEL) -> uint64_t { return t ? t->texture_type : 2; }));
    // A texture created with MTLTextureUsageUnknown (0) may be used in every way, and Metal reports it as
    // ShaderRead | ShaderWrite | RenderTarget | PixelFormatView (0x17). UE4's FMetalTexturePool keys a new texture's
    // usage 0 as 0x17 and finds it on release by texture.usage, so the two agree only with Apple's 0x17 (LiesofP
    // 0x1018458e4, Stray 0x1011bceb0). UE4's RHICopyTexture copies between formats of one EPixelFormat (the BC3 virtual
    // texture staging -> its sRGB tile pool) through a PixelFormatView view when texture.usage has 0x10; without it it
    // goes through a buffer and writes 4 x 4 tiles of garbage per tile (size x block size, bytes per row x block bytes:
    // "VT tile upload ... region 544x544" for 136 x 136 tiles in 0.1.78). Up to 0.1.78 the stored 0 was returned.
    // tex->usage itself stays as created: image creation decides by what the game asked for.
    objc::register_method(g_cls_texture, "usage", ::machlator::x86::host_fn(+[](MlrMTLTexture* t, objc::SEL) -> uint64_t {
        if (!t) return 0;
        return t->usage ? t->usage : 0x17;
    }));
    objc::register_method(g_cls_texture, "storageMode", ::machlator::x86::host_fn(+[](MlrMTLTexture* t, objc::SEL) -> uint64_t { return t ? ((t->resource_options >> 4) & 0xFULL) : 0; }));
    objc::register_method(g_cls_texture, "cpuCacheMode", ::machlator::x86::host_fn(+[](MlrMTLTexture* t, objc::SEL) -> uint64_t { return t ? (t->resource_options & 0xFULL) : 0; }));
    objc::register_method(g_cls_texture, "hazardTrackingMode", ::machlator::x86::host_fn(+[](MlrMTLTexture* t, objc::SEL) -> uint64_t { return t ? ((t->resource_options >> 8) & 0x3ULL) : 0; }));
    objc::register_method(g_cls_texture, "resourceOptions", ::machlator::x86::host_fn(+[](MlrMTLTexture* t, objc::SEL) -> uint64_t { return t ? t->resource_options : 0; }));
    objc::register_method(g_cls_texture, "pixelFormat", ::machlator::x86::host_fn(&tex_pixel_format));
    objc::register_method(g_cls_texture, "gpuResourceID", ::machlator::x86::host_fn(+[](MlrMTLTexture* t, objc::SEL) -> uint64_t { return t ? t->gpu_id : 0; }));
    objc::register_method(g_cls_texture, "swizzle", ::machlator::x86::host_fn(+[](MlrMTLTexture* t, objc::SEL) -> uint32_t { return t ? t->swizzle : 0x05040302u; }));
    objc::register_method(g_cls_texture, "newTextureViewWithPixelFormat:", ::machlator::x86::host_fn(&tex_new_view_fmt));
    objc::register_method(g_cls_texture, "newTextureViewWithPixelFormat:textureType:levels:slices:", ::machlator::x86::host_fn(&tex_new_view));
    objc::register_method(g_cls_texture, "newTextureViewWithPixelFormat:textureType:levels:slices:swizzle:",
                          ::machlator::x86::host_fn(&tex_new_view_swizzle));
    static auto upload_tex_region = +[](
        MlrMTLTexture* t, MTLRegion region, uint64_t level, uint64_t slice,
        const void* bytes, uint64_t bytes_per_row, uint64_t bytes_per_image) {
        if (t && t->tbuf_host && bytes && t->tbuf_bpp) {
            // Texture buffer: plain copy into the backing memory (1D: origin.x / size.width in elements).
            const uint64_t at = region.origin.x * t->tbuf_bpp;
            const uint64_t n = region.size.width * t->tbuf_bpp;
            if (at < t->tbuf_bytes) std::memcpy(t->tbuf_host + at, bytes, static_cast<size_t>(std::min(n, t->tbuf_bytes - at)));
            return;
        }
        tex_level0_written(t, level, slice, "an upload");
        if (t && bytes) {
            log_video_sized_upload(t->vk_img.image == VK_NULL_HANDLE ? "replaceRegion (NO IMAGE)" : "replaceRegion", t,
                                   region.size.width, region.size.height, static_cast<const uint8_t*>(bytes), bytes_per_row);
            // Virtual-texture check, as in copyFromBuffer:...toTexture: (tile pools: sides a multiple of 136 / 132).
            const auto vt_side = [](uint64_t s) { return s >= 132 && (s % 136 == 0 || s % 132 == 0); };
            if (vt_side(t->vk_img.width) && vt_side(t->vk_img.height) && (region.origin.x || region.origin.y)) {
                static std::atomic<uint32_t> s_vt_logs{0};
                if (s_vt_logs.fetch_add(1, std::memory_order_relaxed) < 20) {
                    MLR_LOGI(kTag, "VT tile replaceRegion: id=0x%llx %ux%u fmt %d level %llu slice %llu, region "
                             "%llux%llu at %llu,%llu, bpr %llu bpi %llu", static_cast<unsigned long long>(t->gpu_id),
                             t->vk_img.width, t->vk_img.height, static_cast<int>(t->vk_img.format),
                             static_cast<unsigned long long>(level), static_cast<unsigned long long>(slice),
                             static_cast<unsigned long long>(region.size.width),
                             static_cast<unsigned long long>(region.size.height),
                             static_cast<unsigned long long>(region.origin.x),
                             static_cast<unsigned long long>(region.origin.y),
                             static_cast<unsigned long long>(bytes_per_row),
                             static_cast<unsigned long long>(bytes_per_image));
                }
            }
        }
        if (!t || !bytes || !g_vk || g_vk->device() == VK_NULL_HANDLE ||
            t->vk_img.image == VK_NULL_HANDLE || region.size.width == 0 || region.size.height == 0) {
            return;
        }
        if (!tex_level_there(t, level)) {  // a level the image goes without (texture_mip_skip)
            g_stat_tex_cap_uploads.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        tex_hist::note(t->vk_img.image, t->view_base_mip + static_cast<uint32_t>(level), tex_hist::kReplace);
        if (cube_trace::on(t)) {
            cube_trace::cover(reinterpret_cast<const void*>(t->vk_img.image), cube_trace::layer_of(t, slice),
                              cube_trace::level_of(t, level));
        }
        if (cube_trace::on(t) && cube_trace::take_for(reinterpret_cast<const void*>(t->vk_img.image),
                                                      cube_trace::kWrite, cube_trace::kWritesPerImage)) {
            const uint32_t layer = cube_trace::layer_of(t, slice);
            MLR_LOGI(kTag, "CubeTrace upload replaceRegion -> id=0x%llx img=%p level %u layer %u (cube %u face %u) "
                     "%llux%llu at %llu,%llu bpr %llu bpi %llu (init batch)", static_cast<unsigned long long>(t->gpu_id),
                     reinterpret_cast<void*>(t->vk_img.image), cube_trace::level_of(t, level), layer, layer / 6,
                     layer % 6, static_cast<unsigned long long>(region.size.width),
                     static_cast<unsigned long long>(region.size.height), static_cast<unsigned long long>(region.origin.x),
                     static_cast<unsigned long long>(region.origin.y), static_cast<unsigned long long>(bytes_per_row),
                     static_cast<unsigned long long>(bytes_per_image));
        }
        // Said in a late frame's line and in "Texture uploads": a game may spend a whole frame in here.
        struct Timed {
            int64_t t0 = mono_now_ns();
            uint64_t bytes = 0;
            ~Timed() {
                g_stat_upload_n.fetch_add(1, std::memory_order_relaxed);
                g_stat_upload_bytes.fetch_add(bytes, std::memory_order_relaxed);
                g_stat_upload_ns.fetch_add(static_cast<uint64_t>(mono_now_ns() - t0), std::memory_order_relaxed);
            }
        } timed;
        std::vector<vk::VkAllocatedBuffer> done;  // staging buffers of uploads this one covers
        // BC texture stored decoded (driver without BC, metal_runtime_bcn.inl): one staging buffer holds the blocks
        // and, after them, the decoded texels; the decode is recorded into the init batch now, its copy is queued
        // like every replaceRegion copy (the batch's pre-copy barrier orders the shader's writes before it).
        if (bcn::Kind bk; bcn::upload_kind(t, bk)) {
            const bool is3d = t->vk_img.depth > 1;
            const uint32_t dn = is3d ? static_cast<uint32_t>(std::max<uint64_t>(1, region.size.depth)) : 1u;
            bcn::Job job;
            uint64_t in_bytes = 0;
            // Planned with address 0 for the checks; the staging address is filled in below.
            const uint64_t out_bytes = bcn::plan(bk, 0, bytes_per_row, is3d ? bytes_per_image : 0, region.size.width,
                                                 region.size.height, dn, job, in_bytes);
            const VkPipeline pipe = out_bytes ? bcn::pipeline(bk) : VK_NULL_HANDLE;
            if (pipe == VK_NULL_HANDLE) return;  // logged
            const uint64_t out_off = (in_bytes + 255) & ~uint64_t(255);
            vk::VkAllocatedBuffer staging{};
            if (!staging_acquire(out_off + out_bytes, staging) || staging.device_address == 0) {
                if (staging.buffer != VK_NULL_HANDLE) staging_recycle(staging);
                bcn::g_stat_skipped.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            std::memcpy(staging.mapped, bytes, static_cast<size_t>(in_bytes));
            timed.bytes = in_bytes;
            job.src_addr = staging.device_address;
            job.dst_addr = staging.device_address + out_off;
            VkBufferImageCopy bic{};
            bic.bufferOffset = out_off;
            bic.bufferRowLength = job.blocks_x * 4u;
            bic.bufferImageHeight = job.blocks_y * 4u;
            bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, t->view_base_mip + static_cast<uint32_t>(level),
                                    is3d ? 0u : t->view_base_layer + static_cast<uint32_t>(slice), 1};
            g_stat_tex_copy[bic.imageSubresource.mipLevel ? kTcUploadMipN : kTcUploadMip0].fetch_add(
                1, std::memory_order_relaxed);
            bic.imageOffset = {static_cast<int32_t>(region.origin.x), static_cast<int32_t>(region.origin.y),
                               is3d ? static_cast<int32_t>(region.origin.z) : 0};
            bic.imageExtent = {static_cast<uint32_t>(region.size.width), static_cast<uint32_t>(region.size.height), dn};
            {
                SharedOrExclusive rec_lock(legacy_recording_lock(), kExReplaceRegion);
                std::lock_guard init_lock(g_init_mtx);
                const VkCommandBuffer ic = init_cmd_locked();
                if (ic == VK_NULL_HANDLE) {  // logged by init_begin_locked
                    init_staging_add_locked(staging);
                    return;
                }
                bcn::record(ic, pipe, job);
                ++g_init_note.converted;
                init_image_upload_locked(t->vk_img.image, VK_IMAGE_ASPECT_COLOR_BIT, t->vk_img.mip_levels,
                                         t->vk_img.array_layers, layout_now(t->vk_img), tex_home_layout(t),
                                         staging.buffer, bic, /*sole=*/false, done);  // the decode reads and writes it
                init_staging_add_locked(staging);
                set_layout(t->vk_img, tex_home_layout(t));
            }
            for (auto& b : done) staging_recycle(b);
            send_uploads_if_many();
            bcn::note("replaceRegion", bk, job, in_bytes, out_bytes,
                      bcn::g_stat_replace.fetch_add(1, std::memory_order_relaxed) + 1);
            return;
        }
        const auto blk = vk_format_block_info(t->vk_img.format);
        uint64_t col_blocks = blk.down(region.size.height);
        uint64_t packed_bpr = blk.row_bytes(region.size.width);
        uint64_t bpr = bytes_per_row ? bytes_per_row : packed_bpr;
        // 3D textures: region.size.depth slices, each bytes_per_image apart.
        const bool is_3d_img = t->vk_img.depth > 1;
        uint64_t depth_n = is_3d_img ? std::max<uint64_t>(1, region.size.depth) : 1;
        uint64_t img_stride = bytes_per_image ? bytes_per_image : (bpr * col_blocks);
        // The last row counts with its texels only: the caller's data may end there, not at the full row pitch.
        uint64_t copy_bytes = img_stride * (depth_n - 1) +
                              std::min(img_stride, bpr * (col_blocks - 1) + std::min(bpr, packed_bpr));
        if (copy_bytes == 0) return;

        // A small one goes into a buffer with others (init_small_upload_locked), further down under the batch's lock.
        const bool small = copy_bytes <= kInitSmallBytes && blk.bytes != 0 && kInitShareAlign % blk.bytes == 0;
        vk::VkAllocatedBuffer staging{};
        if (!small) {
            if (!staging_acquire(copy_bytes, staging)) return;
            std::memcpy(staging.mapped, bytes, static_cast<size_t>(copy_bytes));
        }
        timed.bytes = copy_bytes;

        VkBufferImageCopy bic{};
        bic.bufferOffset = 0;
        if (bpr >= packed_bpr && (bpr % blk.bytes) == 0) {
            bic.bufferRowLength = static_cast<uint32_t>((bpr / blk.bytes) * blk.width);
        }
        if (depth_n > 1 && bpr > 0 && (img_stride % bpr) == 0) {
            bic.bufferImageHeight = static_cast<uint32_t>((img_stride / bpr) * blk.height);
        }
        // Level and slice are relative to `t`, which may be a view (until 0.1.184 they addressed its parent image).
        if (t->view_base_mip || t->view_base_layer) {
            g_stat_tex_copy[kTcUploadViews].fetch_add(1, std::memory_order_relaxed);
        }
        // Depth / stencil textures (Shared ones on Apple silicon): the copy addresses the depth aspect (stencil for
        // Stencil8), the layout transitions every aspect of the format. Until 0.1.214 both used the color aspect.
        const VkImageAspectFlags bar_aspect = vk_attachment_aspect(t->vk_img.format);
        const VkImageAspectFlags copy_aspect = !vk_format_is_depth(t->vk_img.format) ? VK_IMAGE_ASPECT_COLOR_BIT
                                               : vk_format_has_depth(t->vk_img.format) ? VK_IMAGE_ASPECT_DEPTH_BIT
                                                                                       : VK_IMAGE_ASPECT_STENCIL_BIT;
        bic.imageSubresource = {copy_aspect, t->view_base_mip + static_cast<uint32_t>(level),
                                is_3d_img ? 0u : t->view_base_layer + static_cast<uint32_t>(slice), 1};
        g_stat_tex_copy[bic.imageSubresource.mipLevel ? kTcUploadMipN : kTcUploadMip0].fetch_add(
            1, std::memory_order_relaxed);
        bic.imageOffset = {
            static_cast<int32_t>(region.origin.x), static_cast<int32_t>(region.origin.y),
            is_3d_img ? static_cast<int32_t>(region.origin.z) : 0};
        bic.imageExtent = {
            static_cast<uint32_t>(region.size.width), static_cast<uint32_t>(region.size.height),
            static_cast<uint32_t>(depth_n)};

        {
            // Recorded into the init batch: no vkQueueWaitIdle; the staging buffer is freed once the
            // batch's fence signals. The init batch has g_init_mtx since 2026-11-30 (docs/runtime-audit.md step 2.3;
            // g_vk_cmd_mtx exclusively until then, and still in legacy lock mode). The recording lock is held shared
            // (no recording target): only exclusive sections move a tracked layout away from the home layout
            // (blit_needs_exclusive), so the layout read here is the one every recorder sees. It is read and set
            // atomically: recording-mode threads (render pass begin, blits) read it at the same time; until 0.1.214 it
            // was set after the lock with a plain store.
            SharedOrExclusive rec_lock(legacy_recording_lock(), kExReplaceRegion);
            std::lock_guard init_lock(g_init_mtx);
            VkBuffer src = staging.buffer;
            if (small && !init_small_upload_locked(bytes, copy_bytes, src, bic.bufferOffset)) return;
            init_image_upload_locked(t->vk_img.image, bar_aspect, t->vk_img.mip_levels,
                                     t->vk_img.array_layers, layout_now(t->vk_img), tex_home_layout(t),
                                     src, bic, /*sole=*/!small, done);
            if (!small) init_staging_add_locked(staging);
            set_layout(t->vk_img, tex_home_layout(t));
        }
        for (auto& b : done) staging_recycle(b);
        send_uploads_if_many();

        uint64_t uc = g_upload_log_count.fetch_add(1, std::memory_order_relaxed) + 1;
        if (uc <= 5) {
            MLR_LOGI(kTag, "Upload #%llu: replaceRegion %llux%llu mip=%llu slice=%llu fmt=%d (%llu bytes)",
                     static_cast<unsigned long long>(uc),
                     static_cast<unsigned long long>(region.size.width),
                     static_cast<unsigned long long>(region.size.height),
                     static_cast<unsigned long long>(level),
                     static_cast<unsigned long long>(slice),
                     static_cast<int>(t->vk_img.format),
                     static_cast<unsigned long long>(copy_bytes));
        }
    };
    objc::register_method(g_cls_texture, "replaceRegion:mipmapLevel:slice:withBytes:bytesPerRow:bytesPerImage:",
        ::machlator::x86::host_fn(+[](MlrMTLTexture* t, objc::SEL, MTLRegion r, uint64_t lvl, uint64_t sl, const void* bytes, uint64_t bpr, uint64_t bpi) {
            upload_tex_region(t, r, lvl, sl, bytes, bpr, bpi);
        }));
    objc::register_method(g_cls_texture, "replaceRegion:mipmapLevel:withBytes:bytesPerRow:",
        ::machlator::x86::host_fn(+[](MlrMTLTexture* t, objc::SEL, MTLRegion r, uint64_t lvl, const void* bytes, uint64_t bpr) {
            upload_tex_region(t, r, lvl, 0, bytes, bpr, 0);
        }));
    // Texture buffers: their memory. Images: the CPU copy blit copies keep (tex_get_bytes_image); until 0.2.14 the
    // second form was an empty stub and the first only logged.
    static auto get_bytes = +[](MlrMTLTexture* t, void* out, uint64_t bpr, uint64_t bpi, MTLRegion r, uint64_t lvl, uint64_t slice) {
        if (t && t->tbuf_host && out && t->tbuf_bpp) {
            const uint64_t at = r.origin.x * t->tbuf_bpp;
            if (at < t->tbuf_bytes) std::memcpy(out, t->tbuf_host + at, static_cast<size_t>(std::min<uint64_t>(r.size.width * t->tbuf_bpp, t->tbuf_bytes - at)));
            return;
        }
        tex_get_bytes_image(t, out, bpr, r, lvl, slice, bpi);
    };
    objc::register_method(g_cls_texture, "getBytes:bytesPerRow:fromRegion:mipmapLevel:", ::machlator::x86::host_fn(+[](MlrMTLTexture* t, objc::SEL, void* out, uint64_t bpr, MTLRegion r, uint64_t lvl) {
        get_bytes(t, out, bpr, 0, r, lvl, 0);
    }));
    objc::register_method(g_cls_texture, "getBytes:bytesPerRow:bytesPerImage:fromRegion:mipmapLevel:slice:", ::machlator::x86::host_fn(+[](MlrMTLTexture* t, objc::SEL, void* out, uint64_t bpr, uint64_t bpi, MTLRegion r, uint64_t lvl, uint64_t slice) {
        get_bytes(t, out, bpr, bpi, r, lvl, slice);
    }));
    objc::register_method(g_cls_texture, "setLabel:", ::machlator::x86::host_fn(&objc::unkept_arg_method));
    objc::register_method(g_cls_texture, "label", ::machlator::x86::host_fn(+[](MlrMTLTexture*, objc::SEL) -> void* { return nullptr; }));
    objc::register_method(g_cls_texture, "setPurgeableState:", ::machlator::x86::host_fn(+[](MlrMTLTexture* t, objc::SEL, uint64_t s) -> uint64_t { return note_set_purgeable(1, t, s); }));
    objc::register_method(g_cls_texture, "allocatedSize", ::machlator::x86::host_fn(&tex_allocated_size));
    // The range of a texture placed in a heap goes back to the heap (heapmem); counted for stage0 M4 as well.
    objc::register_method(g_cls_texture, "makeAliasable", ::machlator::x86::host_fn(+[](MlrMTLTexture* t, objc::SEL) {
        if (t) heap_use::gone(t);
        stage0::make_aliasable(t);
        if (t) heapmem::make_aliasable(heapmem::handle_of(t->vk_img.image));
    }));
    objc::register_method(g_cls_texture, "isAliasable", ::machlator::x86::host_fn(+[](MlrMTLTexture* t, objc::SEL) -> bool {
        return t && heapmem::is_aliasable(heapmem::handle_of(t->vk_img.image));
    }));
    objc::register_method(g_cls_texture, "heap", ::machlator::x86::host_fn(+[](MlrMTLTexture* t, objc::SEL) -> void* { return t ? t->heap : nullptr; }));
    // Until 0.4.53 always 0. The first call with a non-zero offset is logged: whether a game asks at all.
    objc::register_method(g_cls_texture, "heapOffset", ::machlator::x86::host_fn(+[](MlrMTLTexture* t, objc::SEL) -> uint64_t {
        const uint64_t off = t ? t->heap_offset : 0;
        static std::atomic<bool> s_logged{false};
        if (off && !s_logged.load(std::memory_order_relaxed) && !s_logged.exchange(true)) {
            MLR_LOGI(kTag, "-[MTLTexture heapOffset] asked: +0x%llx (texture of a placement heap)",
                     static_cast<unsigned long long>(off));
        }
        return off;
    }));

    // A +1 NSString (alloc / initWithUTF8String:), owned by whoever keeps it and never owed to a pool. The getters
    // below used to answer objc::kept(+stringWithUTF8String:) on every call: a string nobody would release (issue 28:
    // Haste, Unity 6, about 15 such strings a frame for the whole run).
    static const auto owned_string = +[](const char* text) -> void* {
        auto* ns_cls = objc::lookup_class("NSString");
        void* s = ns_cls ? objc::mlr_objc_msgSend(ns_cls, objc::register_selector("alloc")) : nullptr;
        return s ? objc::mlr_objc_msgSend(s, objc::register_selector("initWithUTF8String:"), text) : nullptr;
    };

    g_cls_library = objc::register_class("MlrMTLLibrary", nsobj, sizeof(MlrMTLLibrary));
    objc::register_method(g_cls_library, "newFunctionWithName:", ::machlator::x86::host_fn(&lib_new_function_with_name));
    objc::register_method(g_cls_library, "setLabel:", ::machlator::x86::host_fn(&objc::unkept_arg_method));
    objc::register_method(g_cls_library, "device", ::machlator::x86::host_fn(+[](MlrMTLLibrary*, objc::SEL) -> void* { return g_default_device; }));
    // -functionNames: the names of the library's functions (an autoreleased NSArray of NSString). The array (from
    // +[NSMutableArray array]) retains each name, so each name's own reference is given up once it is in.
    objc::register_method(g_cls_library, "functionNames", ::machlator::x86::host_fn(+[](MlrMTLLibrary* lib, objc::SEL) -> void* {
        auto* arr_cls = objc::lookup_class("NSMutableArray");
        if (!arr_cls) return nullptr;
        void* arr = objc::mlr_objc_msgSend(arr_cls, objc::register_selector("array"));
        if (!arr || !lib) return arr;
        for (const auto& fn : lib->parsed.functions) {
            void* s = owned_string(fn.name.c_str());
            if (!s) continue;
            objc::mlr_objc_msgSend(arr, objc::register_selector("addObject:"), s);
            objc::release_object(static_cast<objc::ObjcObject*>(s));
        }
        return arr;
    }));

    g_cls_function = objc::register_class("MlrMTLFunction", nsobj, sizeof(MlrMTLFunction));
    register_device_selector(g_cls_function);
    // -label and -name: the function's name, the same string object at every call (MlrMTLFunction::name_string).
    static const auto fn_name = +[](MlrMTLFunction* f, objc::SEL) -> void* {
        if (!f) return nullptr;
        if (void* s = f->name_string.load(std::memory_order_acquire)) return s;
        void* s = owned_string(f->meta.name.c_str());
        return s ? MlrMTLFunction::keep_list(f->name_string, s) : nullptr;
    };
    objc::register_method(g_cls_function, "label", ::machlator::x86::host_fn(fn_name));
    objc::register_method(g_cls_function, "setLabel:", ::machlator::x86::host_fn(&objc::unkept_arg_method));
    objc::register_method(g_cls_function, "name", ::machlator::x86::host_fn(fn_name));
    // -patchType / -patchControlPointCount of a post-tessellation vertex function ([[patch(triangle|quad, N)]]):
    // MTLPatchTypeTriangle 1 / Quad 2 and N; MTLPatchTypeNone 0 and -1 for every other function. Unity asks every vertex
    // function and takes its tessellation path only for a non-zero type (UnityPlayer 6000.3.19 + 0x11effb0: patchType,
    // patchControlPointCount, then newFunctionWithName:@"patchKernel"). Up to 0.3.55 patchType answered 0 for all:
    // Valheim with tessellation on (log 2026-12-13 100626) made its post-tessellation pipeline states and then drew the
    // terrain with them as plain indexed triangles, without its hull kernel and without drawPatches: no ground.
    objc::register_method(g_cls_function, "patchType", ::machlator::x86::host_fn(+[](MlrMTLFunction* f, objc::SEL) -> uint64_t {
        return f ? f->tess_domain : 0u;
    }));
    objc::register_method(g_cls_function, "patchControlPointCount", ::machlator::x86::host_fn(+[](MlrMTLFunction* f, objc::SEL) -> int64_t {
        return (f && f->tess_domain != 0) ? static_cast<int64_t>(f->tess_cps) : -1;
    }));
    objc::register_method(g_cls_function, "functionType", ::machlator::x86::host_fn(+[](MlrMTLFunction* f, objc::SEL) -> uint64_t {
        if (!f) return 1;
        if (f->meta.stage == ShaderStage::Vertex) return 1;
        if (f->meta.stage == ShaderStage::Fragment) return 2;
        if (f->meta.stage == ShaderStage::Compute) return 3;
        if (f->meta.stage == ShaderStage::Mesh) return 7;
        if (f->meta.stage == ShaderStage::Object) return 8;
        return 1;
    }));
    // -vertexAttributes (vertex functions; nil for the others, as Metal answers): one MTLVertexAttribute per
    // [[attribute(n)]] the function reads. Unity 2022 and later ask for it (Combat Master, Saleblazers, Soulstone
    // Survivors; UnityPlayer.dylib + 0x11f2280 in Combat Master): for a draw that comes without a vertex layout it gives
    // every listed attribute a format and one constant 16-byte layout, and binds a buffer for it. No Man's Sky's
    // createFunction (`0x1030255f4`) matches each attribute's -name against its semantic table (mkLocalPositionVec4,
    // mkTexCoordsVec4, mkTangentFrame, ...) to record attributeIndex; returning synthetic "attribute<n>" names left
    // every semantic unmapped (0xFF), so ApplyVertexLayout built 0-attribute layouts and every 3D G-buffer mesh drew
    // with kZeroVertexBinding (zeros). Decode real air.arg_name and air.arg_type_name from the function's AIR (falling
    // back to the PSO library when bitcode was dropped from memory), and fall back to "attribute<n>" only if AIR omits
    // a name. Only the attributes the function reads are listed (all active).
    struct VertexAttribute : objc::ObjcObject {
        uint32_t index = 0;
        uint32_t data_type = 0;
        bool patch_cp = false;  // a control-point field of a post-tessellation vertex function (stageInputAttributes)
        void* ns_name = nullptr;  // owned NSString from air.arg_name (nullptr -> fallback "attribute<n>")
    };
    static objc::ObjcClass* cls_vattr = objc::register_class("MlrMTLVertexAttribute", nsobj, sizeof(VertexAttribute));
    // -name: the attribute's real air.arg_name when AIR provides it, else "attribute<n>".
    objc::register_method(cls_vattr, "name", ::machlator::x86::host_fn(+[](VertexAttribute* a, objc::SEL) -> void* {
        if (!a || a->index >= 32) return nullptr;
        if (a->ns_name) return a->ns_name;
        static std::atomic<void*> names[32];
        std::atomic<void*>& slot = names[a->index];
        if (void* s = slot.load(std::memory_order_acquire)) return s;
        char name[32];
        std::snprintf(name, sizeof(name), "attribute%u", a->index);
        void* s = owned_string(name);
        return s ? MlrMTLFunction::keep_list(slot, s) : nullptr;
    }));
    objc::register_method(cls_vattr, "attributeIndex", ::machlator::x86::host_fn(+[](VertexAttribute* a, objc::SEL) -> uint64_t { return a ? a->index : 0; }));
    objc::register_method(cls_vattr, "attributeType", ::machlator::x86::host_fn(+[](VertexAttribute* a, objc::SEL) -> uint64_t { return a ? a->data_type : 0; }));
    objc::register_method(cls_vattr, "isActive", ::machlator::x86::host_fn(+[](VertexAttribute*, objc::SEL) -> bool { return true; }));
    objc::register_method(cls_vattr, "isPatchData", ::machlator::x86::host_fn(+[](VertexAttribute*, objc::SEL) -> bool { return false; }));
    objc::register_method(cls_vattr, "isPatchControlPointData", ::machlator::x86::host_fn(+[](VertexAttribute* a, objc::SEL) -> bool { return a && a->patch_cp; }));
    // -stageInputAttributes of a post-tessellation vertex function: its control-point fields in the struct's order,
    // each with its own MTLDataType and isPatchControlPointData. Unity (UnityPlayer 6000.3.19 + 0x11f2740) builds the
    // pipeline's vertex descriptor from this list alone: format from the type, offset = the running offset aligned to
    // the type's size rounded up to a power of two, step function per patch control point -- the layout of the
    // struct its hull kernel writes. The types come from the MSL source (MetallibFunction::stage_in_attrs); a function
    // from a compiled metallib has only its Location mask and reports Float4 / Int4 / UInt4 (logged). Per-patch
    // fields (isPatchData) are not listed: the MSL compiler takes no post-tessellation function that has them.
    // A plain vertex function answers as vertexAttributes does; the other stages answer nil.
    // Both lists are made once and kept by the function (MlrMTLFunction::keep_list); the array owns its attributes.
    objc::register_method(g_cls_function, "stageInputAttributes", ::machlator::x86::host_fn(+[](MlrMTLFunction* f, objc::SEL) -> void* {
        if (!f || f->meta.stage != ShaderStage::Vertex) return nullptr;
        if (void* kept = f->stage_input_attributes.load(std::memory_order_acquire)) return kept;
        auto* arr_cls = objc::lookup_class("NSMutableArray");
        if (!arr_cls) return nullptr;
        void* arr = objc::mlr_objc_msgSend(arr_cls, objc::register_selector("array"));
        if (!arr) return nullptr;
        auto add = [&](uint32_t loc, uint32_t type, bool cp) {
            auto* a = static_cast<VertexAttribute*>(objc::alloc_object(cls_vattr, sizeof(VertexAttribute)));
            a->index = loc;
            a->data_type = type;
            a->patch_cp = cp;
            objc::mlr_objc_msgSend(arr, objc::register_selector("addObject:"), a);
            objc::release_object(a);
        };
        const bool tess = f->tess_domain != 0;
        const bool typed = tess && !f->meta.stage_in_attrs.empty();
        if (typed) {
            for (const StageInAttr& s : f->meta.stage_in_attrs) add(s.location, s.data_type, s.role == 1);
        } else {
            for (uint32_t loc = 0; loc < 32; ++loc) {
                const uint32_t bit = 1u << loc;
                if (!(f->vertex_input_mask & bit)) continue;
                add(loc, !(f->vertex_input_int_mask & bit) ? 6u : (f->vertex_input_sint_mask & bit) ? 32u : 36u, tess);
            }
        }
        static std::atomic<uint32_t> s_logged{0};
        if (tess && s_logged.fetch_add(1, std::memory_order_relaxed) < 8) {
            std::string list;
            for (const StageInAttr& s : f->meta.stage_in_attrs) {
                list += " " + std::to_string(s.location) + ":" + std::to_string(s.data_type);
            }
            MLR_LOGI(kTag, "MTLFunction stageInputAttributes of %s (post-tessellation, %s): %s%s", f->meta.name.c_str(),
                     f->tess_domain == 2 ? "quad" : "triangle",
                     typed ? "control-point fields attribute:MTLDataType" : "no field types kept, 4-lane types by mask",
                     typed ? list.c_str() : "");
        }
        return MlrMTLFunction::keep_list(f->stage_input_attributes, arr);
    }));
    objc::register_method(g_cls_function, "vertexAttributes", ::machlator::x86::host_fn(+[](MlrMTLFunction* f, objc::SEL) -> void* {
        if (!f || f->meta.stage != ShaderStage::Vertex) return nullptr;
        if (void* kept = f->vertex_attributes.load(std::memory_order_acquire)) return kept;
        auto* arr_cls = objc::lookup_class("NSMutableArray");
        if (!arr_cls) return nullptr;
        void* arr = objc::mlr_objc_msgSend(arr_cls, objc::register_selector("array"));
        if (!arr) return nullptr;
        // Decode real attribute names & types from the vertex function's AIR (or PSO library if bitcode was dropped).
        std::array<air::AirVertexAttrInfo, 32> air_attrs{};
        uint32_t air_attr_mask = 0;
        if (!f->is_passthrough) {
            MetallibFunction tmp;
            const MetallibFunction* src = reflect::air_of(f, tmp);
            std::vector<air::AirVertexAttrInfo> decoded;
            if (src && !src->bitcode.empty() && air::air_vertex_attributes(*src, decoded)) {
                for (auto& info : decoded) {
                    if (info.location < 32) {
                        air_attrs[info.location] = std::move(info);
                        air_attr_mask |= 1u << info.location;
                    }
                }
            }
        }
        auto mtl_data_type = [](const std::string& tn, uint32_t fallback) -> uint32_t {
            if (tn == "float") return 3;
            if (tn == "float2") return 4;
            if (tn == "float3") return 5;
            if (tn == "float4") return 6;
            if (tn == "half") return 16;
            if (tn == "half2") return 17;
            if (tn == "half3") return 18;
            if (tn == "half4") return 19;
            if (tn == "int") return 29;
            if (tn == "int2") return 30;
            if (tn == "int3") return 31;
            if (tn == "int4") return 32;
            if (tn == "uint") return 33;
            if (tn == "uint2") return 34;
            if (tn == "uint3") return 35;
            if (tn == "uint4") return 36;
            if (tn == "short") return 37;
            if (tn == "short2") return 38;
            if (tn == "short3") return 39;
            if (tn == "short4") return 40;
            if (tn == "ushort") return 41;
            if (tn == "ushort2") return 42;
            if (tn == "ushort3") return 43;
            if (tn == "ushort4") return 44;
            if (tn == "char") return 45;
            if (tn == "char2") return 46;
            if (tn == "char3") return 47;
            if (tn == "char4") return 48;
            if (tn == "uchar") return 49;
            if (tn == "uchar2") return 50;
            if (tn == "uchar3") return 51;
            if (tn == "uchar4") return 52;
            if (tn == "bool") return 53;
            return fallback;
        };
        const uint32_t mask = f->vertex_input_mask | air_attr_mask;
        std::string names_log;
        for (uint32_t loc = 0; loc < 32; ++loc) {
            const uint32_t bit = 1u << loc;
            if (!(mask & bit)) continue;
            auto* a = static_cast<VertexAttribute*>(objc::alloc_object(cls_vattr, sizeof(VertexAttribute)));
            a->index = loc;
            const uint32_t fb_dt = !(f->vertex_input_int_mask & bit) ? 6u : (f->vertex_input_sint_mask & bit) ? 32u : 36u;
            if (air_attr_mask & bit) {
                a->data_type = mtl_data_type(air_attrs[loc].type_name, fb_dt);
                if (!air_attrs[loc].name.empty()) {
                    a->ns_name = owned_string(air_attrs[loc].name.c_str());
                    objc::set_object_dtor(a, +[](objc::ObjcObject* o) {
                        auto* va = static_cast<VertexAttribute*>(o);
                        if (va->ns_name) objc::release_object(static_cast<objc::ObjcObject*>(va->ns_name));
                    });
                    if (!names_log.empty()) names_log += ", ";
                    names_log += std::to_string(loc) + ":" + air_attrs[loc].name + "(" + air_attrs[loc].type_name + ")";
                }
            } else {
                a->data_type = fb_dt;
            }
            objc::mlr_objc_msgSend(arr, objc::register_selector("addObject:"), a);
            objc::release_object(a);
        }
        static std::atomic<uint32_t> s_logged{0};
        if (s_logged.fetch_add(1, std::memory_order_relaxed) < 8) {
            MLR_LOGI(kTag, "MTLFunction vertexAttributes of %s: mask 0x%x (air 0x%x, int 0x%x, sint 0x%x) [%s]",
                     f->meta.name.c_str(), f->vertex_input_mask, air_attr_mask, f->vertex_input_int_mask,
                     f->vertex_input_sint_mask, names_log.c_str());
        }
        return MlrMTLFunction::keep_list(f->vertex_attributes, arr);
    }));
    objc::register_method(g_cls_function, "functionConstantsDictionary", ::machlator::x86::host_fn(+[](MlrMTLFunction*, objc::SEL) -> void* {
        auto* dict_cls = objc::lookup_class("NSDictionary");
        return dict_cls ? objc::mlr_objc_msgSend(dict_cls, objc::register_selector("dictionary")) : nullptr;
    }));

    g_cls_rp_color = objc::register_class("MTLRenderPassColorAttachmentDescriptor", nsobj, sizeof(MlrMTLRenderPassColorAttachment));
    objc::register_method(g_cls_rp_color, "setTexture:", ::machlator::x86::host_fn(&rpcolor_set_tex));
    objc::register_method(g_cls_rp_color, "texture", ::machlator::x86::host_fn(+[](MlrMTLRenderPassColorAttachment* a, objc::SEL) -> void* { return a ? a->texture : nullptr; }));
    objc::register_method(g_cls_rp_color, "setResolveTexture:", ::machlator::x86::host_fn(+[](MlrMTLRenderPassColorAttachment* a, objc::SEL, MlrMTLTexture* t) { if (a) rpatt_hold(a, a->resolve_texture, t); }));
    objc::register_method(g_cls_rp_color, "resolveTexture", ::machlator::x86::host_fn(+[](MlrMTLRenderPassColorAttachment* a, objc::SEL) -> void* { return a ? a->resolve_texture : nullptr; }));
    objc::register_method(g_cls_rp_color, "setLevel:", ::machlator::x86::host_fn(+[](MlrMTLRenderPassColorAttachment* a, objc::SEL, uint64_t v) { if (a) a->level = v; }));
    objc::register_method(g_cls_rp_color, "level", ::machlator::x86::host_fn(+[](MlrMTLRenderPassColorAttachment* a, objc::SEL) -> uint64_t { return a ? a->level : 0; }));
    objc::register_method(g_cls_rp_color, "setSlice:", ::machlator::x86::host_fn(+[](MlrMTLRenderPassColorAttachment* a, objc::SEL, uint64_t v) { if (a) a->slice = v; }));
    objc::register_method(g_cls_rp_color, "slice", ::machlator::x86::host_fn(+[](MlrMTLRenderPassColorAttachment* a, objc::SEL) -> uint64_t { return a ? a->slice : 0; }));
    objc::register_method(g_cls_rp_color, "setDepthPlane:", ::machlator::x86::host_fn(+[](MlrMTLRenderPassColorAttachment* a, objc::SEL, uint64_t v) { if (a) a->depth_plane = v; }));
    objc::register_method(g_cls_rp_color, "depthPlane", ::machlator::x86::host_fn(+[](MlrMTLRenderPassColorAttachment* a, objc::SEL) -> uint64_t { return a ? a->depth_plane : 0; }));
    objc::register_method(g_cls_rp_color, "setResolveLevel:", ::machlator::x86::host_fn(+[](MlrMTLRenderPassColorAttachment* a, objc::SEL, uint64_t v) { if (a) a->resolve_level = v; }));
    objc::register_method(g_cls_rp_color, "resolveLevel", ::machlator::x86::host_fn(+[](MlrMTLRenderPassColorAttachment* a, objc::SEL) -> uint64_t { return a ? a->resolve_level : 0; }));
    objc::register_method(g_cls_rp_color, "setResolveSlice:", ::machlator::x86::host_fn(+[](MlrMTLRenderPassColorAttachment* a, objc::SEL, uint64_t v) { if (a) a->resolve_slice = v; }));
    objc::register_method(g_cls_rp_color, "resolveSlice", ::machlator::x86::host_fn(+[](MlrMTLRenderPassColorAttachment* a, objc::SEL) -> uint64_t { return a ? a->resolve_slice : 0; }));
    objc::register_method(g_cls_rp_color, "setResolveDepthPlane:", ::machlator::x86::host_fn(+[](MlrMTLRenderPassColorAttachment*, objc::SEL, uint64_t) {}));
    objc::register_method(g_cls_rp_color, "setLoadAction:", ::machlator::x86::host_fn(&rpcolor_set_load));
    objc::register_method(g_cls_rp_color, "loadAction", ::machlator::x86::host_fn(+[](MlrMTLRenderPassColorAttachment* a, objc::SEL) -> uint64_t { return a ? a->load_action : 2; }));
    objc::register_method(g_cls_rp_color, "setStoreAction:", ::machlator::x86::host_fn(&rpcolor_set_store));
    objc::register_method(g_cls_rp_color, "storeAction", ::machlator::x86::host_fn(+[](MlrMTLRenderPassColorAttachment* a, objc::SEL) -> uint64_t { return a ? a->store_action : 1; }));
    objc::register_method(g_cls_rp_color, "setClearColor:", ::machlator::x86::host_fn(&rpcolor_set_clear));
    objc::register_method(g_cls_rp_color, "clearColor", ::machlator::x86::host_fn(+[](MlrMTLRenderPassColorAttachment* a, objc::SEL) -> MTLClearColor {
        return a ? a->clear_color : MTLClearColor{0.0, 0.0, 0.0, 1.0};
    }));
    objc::register_method(g_cls_rp_color, "setClearDepth:", ::machlator::x86::host_fn(+[](MlrMTLRenderPassColorAttachment* a, objc::SEL, double d) { if (a) a->clear_depth = d; }));
    objc::register_method(g_cls_rp_color, "clearDepth", ::machlator::x86::host_fn(+[](MlrMTLRenderPassColorAttachment* a, objc::SEL) -> double { return a ? a->clear_depth : 1.0; }));
    objc::register_method(g_cls_rp_color, "setClearStencil:", ::machlator::x86::host_fn(+[](MlrMTLRenderPassColorAttachment* a, objc::SEL, uint32_t s) { if (a) a->clear_stencil = s; }));
    objc::register_method(g_cls_rp_color, "clearStencil", ::machlator::x86::host_fn(+[](MlrMTLRenderPassColorAttachment* a, objc::SEL) -> uint32_t { return a ? a->clear_stencil : 0; }));

    g_cls_rp_color_arr = objc::register_class("MTLRenderPassColorAttachmentDescriptorArray", nsobj, sizeof(MlrMTLRenderPassColorAttachmentArray));
    objc::register_method(g_cls_rp_color_arr, "objectAtIndexedSubscript:", ::machlator::x86::host_fn(&rpcolor_arr_at));
    // `colorAttachments[i] = desc`: Metal copies the descriptor into the slot (nil resets it). Unity's Metal back end
    // builds its attachment descriptors itself and assigns them this way; until 0.1.105 the selector was missing and
    // every Unity pass kept an empty slot 0 -- no color target, nothing reached the drawable (black screen).
    objc::register_method(g_cls_rp_color_arr, "setObject:atIndexedSubscript:", ::machlator::x86::host_fn(+[](MlrMTLRenderPassColorAttachmentArray* a, objc::SEL, MlrMTLRenderPassColorAttachment* src, uint64_t i) {
        if (!a || i >= a->atts.size() || !a->atts[i] || src == a->atts[i]) return;
        if (src) {
            rpatt_copy_values(a->atts[i], src);
        } else {
            MlrMTLRenderPassColorAttachment def;
            rpatt_copy_values(a->atts[i], &def);
        }
    }));

    g_cls_rp_desc = objc::register_class("MTLRenderPassDescriptor", nsobj, sizeof(MlrMTLRenderPassDescriptor));
    objc::register_class_method(g_cls_rp_desc, "renderPassDescriptor", ::machlator::x86::host_fn(+[](objc::ObjcClass* c, objc::SEL) -> void* {
        auto* d = static_cast<MlrMTLRenderPassDescriptor*>(objc::alloc_object(c, sizeof(MlrMTLRenderPassDescriptor)));
        // +0 convenience constructor: the caller's autorelease pool owns it.
        return objc::autorelease_object(static_cast<objc::ObjcObject*>(rpdesc_init(d, nullptr)));
    }));
    objc::register_method(g_cls_rp_desc, "init", ::machlator::x86::host_fn(&rpdesc_init));
    objc::register_method(g_cls_rp_desc, "colorAttachments", ::machlator::x86::host_fn(&rpdesc_color_atts));
    objc::register_method(g_cls_rp_desc, "depthAttachment", ::machlator::x86::host_fn(+[](MlrMTLRenderPassDescriptor* d, objc::SEL) -> void* {
        return d ? d->depth_attachment : nullptr;
    }));
    objc::register_method(g_cls_rp_desc, "stencilAttachment", ::machlator::x86::host_fn(+[](MlrMTLRenderPassDescriptor* d, objc::SEL) -> void* {
        return d ? d->stencil_attachment : nullptr;
    }));
    // Copy semantics of the Metal properties: the descriptor keeps its own attachment object.
    objc::register_method(g_cls_rp_desc, "setDepthAttachment:", ::machlator::x86::host_fn(+[](MlrMTLRenderPassDescriptor* d, objc::SEL, MlrMTLRenderPassColorAttachment* a) {
        if (d && d->depth_attachment && a && a != d->depth_attachment) rpatt_copy_values(d->depth_attachment, a);
    }));
    objc::register_method(g_cls_rp_desc, "setStencilAttachment:", ::machlator::x86::host_fn(+[](MlrMTLRenderPassDescriptor* d, objc::SEL, MlrMTLRenderPassColorAttachment* a) {
        if (d && d->stencil_attachment && a && a != d->stencil_attachment) rpatt_copy_values(d->stencil_attachment, a);
    }));
    objc::register_method(g_cls_rp_desc, "setRenderTargetWidth:", ::machlator::x86::host_fn(+[](MlrMTLRenderPassDescriptor* d, objc::SEL, uint64_t v) { if (d) d->rt_width = v; }));
    objc::register_method(g_cls_rp_desc, "setRenderTargetHeight:", ::machlator::x86::host_fn(+[](MlrMTLRenderPassDescriptor* d, objc::SEL, uint64_t v) { if (d) d->rt_height = v; }));
    objc::register_method(g_cls_rp_desc, "renderTargetWidth", ::machlator::x86::host_fn(+[](MlrMTLRenderPassDescriptor* d, objc::SEL) -> uint64_t { return d ? d->rt_width : 0; }));
    objc::register_method(g_cls_rp_desc, "renderTargetHeight", ::machlator::x86::host_fn(+[](MlrMTLRenderPassDescriptor* d, objc::SEL) -> uint64_t { return d ? d->rt_height : 0; }));
    objc::register_method(g_cls_rp_desc, "setTileWidth:", ::machlator::x86::host_fn(+[](MlrMTLRenderPassDescriptor* d, objc::SEL, uint64_t w) { if (d) d->tile_width = w; }));
    objc::register_method(g_cls_rp_desc, "tileWidth", ::machlator::x86::host_fn(+[](MlrMTLRenderPassDescriptor* d, objc::SEL) -> uint64_t { return d ? d->tile_width : 0; }));
    objc::register_method(g_cls_rp_desc, "setTileHeight:", ::machlator::x86::host_fn(+[](MlrMTLRenderPassDescriptor* d, objc::SEL, uint64_t h) { if (d) d->tile_height = h; }));
    objc::register_method(g_cls_rp_desc, "tileHeight", ::machlator::x86::host_fn(+[](MlrMTLRenderPassDescriptor* d, objc::SEL) -> uint64_t { return d ? d->tile_height : 0; }));
    // Memory for tile functions, and none of those run here (their pipelines are refused).
    objc::register_method(g_cls_rp_desc, "setThreadgroupMemoryLength:", ::machlator::x86::host_fn(+[](MlrMTLRenderPassDescriptor*, objc::SEL, uint64_t) {}));
    // Occlusion queries (UE4's FMetalQueryBuffer): the buffer is kept for the getter; the encoder's
    // setVisibilityResultMode:offset: is what would make the GPU write it.
    objc::register_method(g_cls_rp_desc, "setVisibilityResultBuffer:", ::machlator::x86::host_fn(+[](MlrMTLRenderPassDescriptor* d, objc::SEL, void* b) {
        if (!d || d->visibility_buffer == b) return;
        if (b) objc::retain_object(static_cast<objc::ObjcObject*>(b));
        if (d->visibility_buffer) objc::release_object(static_cast<objc::ObjcObject*>(d->visibility_buffer));
        d->visibility_buffer = b;  // released by rpdesc_dtor
    }));
    objc::register_method(g_cls_rp_desc, "visibilityResultBuffer", ::machlator::x86::host_fn(+[](MlrMTLRenderPassDescriptor* d, objc::SEL) -> void* { return d ? d->visibility_buffer : nullptr; }));
    // Variable rasterization rate: Unity 6 sets nil on every pass descriptor. MTLRasterizationRateMapDescriptor is not a
    // class here, so a real map cannot be made; one would be ignored (the pass renders at full rate), logged once.
    objc::register_method(g_cls_rp_desc, "setRasterizationRateMap:", ::machlator::x86::host_fn(+[](MlrMTLRenderPassDescriptor*, objc::SEL, void* map) {
        static std::atomic<bool> s_warned{false};
        if (map && !s_warned.exchange(true)) {
            MLR_LOGW(kTag, "-[MTLRenderPassDescriptor setRasterizationRateMap:] %p: rasterization rate maps are not "
                     "supported, the pass renders at full rate", map);
        }
    }));
    objc::register_method(g_cls_rp_desc, "rasterizationRateMap", ::machlator::x86::host_fn(+[](MlrMTLRenderPassDescriptor*, objc::SEL) -> void* { return nullptr; }));
    objc::register_method(g_cls_rp_desc, "setDefaultRasterSampleCount:",::machlator::x86::host_fn(+[](MlrMTLRenderPassDescriptor* d, objc::SEL, uint64_t n) { if (d) d->raster_samples = n; }));
    objc::register_method(g_cls_rp_desc, "defaultRasterSampleCount", ::machlator::x86::host_fn(+[](MlrMTLRenderPassDescriptor* d, objc::SEL) -> uint64_t { return d ? d->raster_samples : 0; }));
    objc::register_method(g_cls_rp_desc, "setRenderTargetArrayLength:", ::machlator::x86::host_fn(+[](MlrMTLRenderPassDescriptor* d, objc::SEL, uint64_t n) { if (d) d->rt_array_length = n; }));
    objc::register_method(g_cls_rp_desc, "renderTargetArrayLength", ::machlator::x86::host_fn(+[](MlrMTLRenderPassDescriptor* d, objc::SEL) -> uint64_t { return d ? d->rt_array_length : 0; }));

    g_cls_pso_color = objc::register_class("MTLRenderPipelineColorAttachmentDescriptor", nsobj, sizeof(MlrMTLRenderPipelineColorAttachment));
    objc::register_method(g_cls_pso_color, "setPixelFormat:", ::machlator::x86::host_fn(&psocolor_set_fmt));
    objc::register_method(g_cls_pso_color, "pixelFormat", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineColorAttachment* c, objc::SEL) -> uint64_t { return c ? c->pixel_format : 0; }));
    objc::register_method(g_cls_pso_color, "setBlendingEnabled:", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineColorAttachment* c, objc::SEL, bool v) { if (c) c->blending_enabled = v; }));
    objc::register_method(g_cls_pso_color, "isBlendingEnabled", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineColorAttachment* c, objc::SEL) -> bool { return c ? c->blending_enabled : false; }));
    objc::register_method(g_cls_pso_color, "setRgbBlendOperation:", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineColorAttachment* c, objc::SEL, uint64_t v) { if (c) c->rgb_blend_op = v; }));
    objc::register_method(g_cls_pso_color, "rgbBlendOperation", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineColorAttachment* c, objc::SEL) -> uint64_t { return c ? c->rgb_blend_op : 0; }));
    objc::register_method(g_cls_pso_color, "setAlphaBlendOperation:", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineColorAttachment* c, objc::SEL, uint64_t v) { if (c) c->alpha_blend_op = v; }));
    objc::register_method(g_cls_pso_color, "alphaBlendOperation", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineColorAttachment* c, objc::SEL) -> uint64_t { return c ? c->alpha_blend_op : 0; }));
    objc::register_method(g_cls_pso_color, "setSourceRGBBlendFactor:", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineColorAttachment* c, objc::SEL, uint64_t v) { if (c) c->src_rgb = v; }));
    objc::register_method(g_cls_pso_color, "sourceRGBBlendFactor", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineColorAttachment* c, objc::SEL) -> uint64_t { return c ? c->src_rgb : 1; }));
    objc::register_method(g_cls_pso_color, "setDestinationRGBBlendFactor:", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineColorAttachment* c, objc::SEL, uint64_t v) { if (c) c->dst_rgb = v; }));
    objc::register_method(g_cls_pso_color, "destinationRGBBlendFactor", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineColorAttachment* c, objc::SEL) -> uint64_t { return c ? c->dst_rgb : 0; }));
    objc::register_method(g_cls_pso_color, "setSourceAlphaBlendFactor:", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineColorAttachment* c, objc::SEL, uint64_t v) { if (c) c->src_alpha = v; }));
    objc::register_method(g_cls_pso_color, "sourceAlphaBlendFactor", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineColorAttachment* c, objc::SEL) -> uint64_t { return c ? c->src_alpha : 1; }));
    objc::register_method(g_cls_pso_color, "setDestinationAlphaBlendFactor:", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineColorAttachment* c, objc::SEL, uint64_t v) { if (c) c->dst_alpha = v; }));
    objc::register_method(g_cls_pso_color, "destinationAlphaBlendFactor", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineColorAttachment* c, objc::SEL) -> uint64_t { return c ? c->dst_alpha : 0; }));
    objc::register_method(g_cls_pso_color, "setWriteMask:", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineColorAttachment* c, objc::SEL, uint64_t v) { if (c) c->write_mask = v; }));
    objc::register_method(g_cls_pso_color, "writeMask", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineColorAttachment* c, objc::SEL) -> uint64_t { return c ? c->write_mask : 0xF; }));

    g_cls_pso_color_arr = objc::register_class("MTLRenderPipelineColorAttachmentDescriptorArray", nsobj, sizeof(MlrMTLRenderPipelineColorAttachmentArray));
    objc::register_method(g_cls_pso_color_arr, "objectAtIndexedSubscript:", ::machlator::x86::host_fn(&psocolor_arr_at));
    // `colorAttachments[i] = desc` on a pipeline descriptor: copied, nil resets the slot (pixel format Invalid).
    // Unity sets its pipeline color formats and blending this way (see the render pass array above).
    objc::register_method(g_cls_pso_color_arr, "setObject:atIndexedSubscript:", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineColorAttachmentArray* a, objc::SEL, MlrMTLRenderPipelineColorAttachment* src, uint64_t i) {
        if (!a || i >= a->atts.size() || !a->atts[i] || src == a->atts[i]) return;
        MlrMTLRenderPipelineColorAttachment* dst = a->atts[i];
        const MlrMTLRenderPipelineColorAttachment def;
        const MlrMTLRenderPipelineColorAttachment* s = src ? src : &def;
        dst->pixel_format = s->pixel_format;
        dst->blending_enabled = s->blending_enabled;
        dst->rgb_blend_op = s->rgb_blend_op;
        dst->alpha_blend_op = s->alpha_blend_op;
        dst->src_rgb = s->src_rgb;
        dst->dst_rgb = s->dst_rgb;
        dst->src_alpha = s->src_alpha;
        dst->dst_alpha = s->dst_alpha;
        dst->write_mask = s->write_mask;
    }));

    g_cls_pso_desc = objc::register_class("MTLRenderPipelineDescriptor", nsobj, sizeof(MlrMTLRenderPipelineDescriptor));
    objc::register_method(g_cls_pso_desc, "init", ::machlator::x86::host_fn(&psodesc_init));
    objc::register_method(g_cls_pso_desc, "reset", ::machlator::x86::host_fn(&psodesc_reset));
    objc::register_method(g_cls_pso_desc, "setVertexFunction:", ::machlator::x86::host_fn(&psodesc_set_vs));
    objc::register_method(g_cls_pso_desc, "setFragmentFunction:", ::machlator::x86::host_fn(&psodesc_set_fs));
    objc::register_method(g_cls_pso_desc, "colorAttachments", ::machlator::x86::host_fn(&psodesc_color_atts));
    objc::register_method(g_cls_pso_desc, "setDepthAttachmentPixelFormat:", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineDescriptor* d, objc::SEL, uint64_t v) { if (d) d->depth_pixel_format = v; }));
    objc::register_method(g_cls_pso_desc, "depthAttachmentPixelFormat", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineDescriptor* d, objc::SEL) -> uint64_t { return d ? d->depth_pixel_format : 0; }));
    objc::register_method(g_cls_pso_desc, "setStencilAttachmentPixelFormat:", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineDescriptor* d, objc::SEL, uint64_t v) { if (d) d->stencil_pixel_format = v; }));
    objc::register_method(g_cls_pso_desc, "stencilAttachmentPixelFormat", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineDescriptor* d, objc::SEL) -> uint64_t { return d ? d->stencil_pixel_format : 0; }));
    objc::register_method(g_cls_pso_desc, "vertexFunction", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineDescriptor* d, objc::SEL) -> void* { return d ? d->vertex_fn : nullptr; }));
    objc::register_method(g_cls_pso_desc, "fragmentFunction", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineDescriptor* d, objc::SEL) -> void* { return d ? d->fragment_fn : nullptr; }));
    objc::register_method(g_cls_pso_desc, "sampleCount", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineDescriptor* d, objc::SEL) -> uint64_t { return d ? d->sample_count : 1; }));
    objc::register_method(g_cls_pso_desc, "setSampleCount:", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineDescriptor* d, objc::SEL, uint64_t v) { if (d) d->sample_count = v; }));
    objc::register_method(g_cls_pso_desc, "setRasterSampleCount:", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineDescriptor* d, objc::SEL, uint64_t v) { if (d) d->sample_count = v; }));
    objc::register_method(g_cls_pso_desc, "rasterSampleCount", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineDescriptor* d, objc::SEL) -> uint64_t { return d ? d->sample_count : 1; }));
    objc::register_method(g_cls_pso_desc, "setRasterizationEnabled:", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineDescriptor* d, objc::SEL, bool v) { if (d) d->rasterization_enabled = v; }));
    objc::register_method(g_cls_pso_desc, "isRasterizationEnabled", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineDescriptor* d, objc::SEL) -> bool { return d ? d->rasterization_enabled : true; }));
    objc::register_method(g_cls_pso_desc, "setVertexDescriptor:", ::machlator::x86::host_fn(&psodesc_set_vertex_desc));
    objc::register_method(g_cls_pso_desc, "vertexDescriptor", ::machlator::x86::host_fn(&psodesc_vertex_desc));
    // Linked functions (MTLLinkedFunctions, retained). Metal Shader Converter's vertex functions read their attributes
    // through the stage-in function the game links here (RoboCop: Rogue City, UE5; up to 0.4.2 the setter was missing
    // and those vertex functions were stubs). dev_new_render_pso builds the vertex ones in (stage_in_variant).
    objc::register_method(g_cls_pso_desc, "setVertexLinkedFunctions:", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineDescriptor* d, objc::SEL, objc::ObjcObject* l) {
        if (!d) return;
        rt::set_retained(d->vertex_linked, l);
        objc::set_object_dtor(d, &psodesc_dtor);
    }));
    objc::register_method(g_cls_pso_desc, "vertexLinkedFunctions", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineDescriptor* d, objc::SEL) -> void* { return d ? d->vertex_linked : nullptr; }));
    objc::register_method(g_cls_pso_desc, "setFragmentLinkedFunctions:", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineDescriptor* d, objc::SEL, objc::ObjcObject* l) {
        if (!d) return;
        rt::set_retained(d->fragment_linked, l);
        objc::set_object_dtor(d, &psodesc_dtor);
        if (l && !rt::linked_functions_of(l).empty() && log_first_time("MTLRenderPipelineDescriptor.fragmentLinkedFunctions")) {
            MLR_LOGW(kTag, "setFragmentLinkedFunctions: with functions: kept, not built into fragment functions yet");
        }
    }));
    objc::register_method(g_cls_pso_desc, "fragmentLinkedFunctions", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineDescriptor* d, objc::SEL) -> void* { return d ? d->fragment_linked : nullptr; }));
    // Tessellation state (Lies of P, UE4 4.27 FMetalTessellationPipelineDesc: all eight setters on TaskGraphThread,
    // logged as unimplemented before). Used by PSOs whose vertex function is a post-tessellation one (metal_tess.hpp).
#define MLR_PSO_DESC_U64(get, set, field)                                                                          \
    objc::register_method(g_cls_pso_desc, set, ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineDescriptor* d, objc::SEL, uint64_t v) { if (d) d->field = v; })); \
    objc::register_method(g_cls_pso_desc, get, ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineDescriptor* d, objc::SEL) -> uint64_t { return d ? d->field : 0; }))
    MLR_PSO_DESC_U64("tessellationPartitionMode", "setTessellationPartitionMode:", tess_partition);
    MLR_PSO_DESC_U64("tessellationOutputWindingOrder", "setTessellationOutputWindingOrder:", tess_winding);
    MLR_PSO_DESC_U64("tessellationFactorStepFunction", "setTessellationFactorStepFunction:", tess_factor_step);
    MLR_PSO_DESC_U64("tessellationFactorFormat", "setTessellationFactorFormat:", tess_factor_format);
    MLR_PSO_DESC_U64("tessellationControlPointIndexType", "setTessellationControlPointIndexType:", tess_cp_index_type);
    MLR_PSO_DESC_U64("maxTessellationFactor", "setMaxTessellationFactor:", tess_max_factor);
#undef MLR_PSO_DESC_U64
    objc::register_method(g_cls_pso_desc, "setTessellationFactorScaleEnabled:", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineDescriptor* d, objc::SEL, bool v) { if (d) d->tess_factor_scale = v; }));
    objc::register_method(g_cls_pso_desc, "isTessellationFactorScaleEnabled", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineDescriptor* d, objc::SEL) -> bool { return d && d->tess_factor_scale; }));

    // MTLVertexDescriptor family (see MlrMTLVertexDescriptor).
    g_cls_vtx_attr = objc::register_class("MTLVertexAttributeDescriptor", nsobj, sizeof(MlrMTLVertexAttributeDesc));
    objc::register_method(g_cls_vtx_attr, "init", default_init_imp<MlrMTLVertexAttributeDesc>());
    objc::register_method(g_cls_vtx_attr, "setFormat:", ::machlator::x86::host_fn(+[](MlrMTLVertexAttributeDesc* a, objc::SEL, uint64_t v) { if (a) a->format = v; }));
    objc::register_method(g_cls_vtx_attr, "format", ::machlator::x86::host_fn(+[](MlrMTLVertexAttributeDesc* a, objc::SEL) -> uint64_t { return a ? a->format : 0; }));
    objc::register_method(g_cls_vtx_attr, "setOffset:", ::machlator::x86::host_fn(+[](MlrMTLVertexAttributeDesc* a, objc::SEL, uint64_t v) { if (a) a->offset = v; }));
    objc::register_method(g_cls_vtx_attr, "offset", ::machlator::x86::host_fn(+[](MlrMTLVertexAttributeDesc* a, objc::SEL) -> uint64_t { return a ? a->offset : 0; }));
    objc::register_method(g_cls_vtx_attr, "setBufferIndex:", ::machlator::x86::host_fn(+[](MlrMTLVertexAttributeDesc* a, objc::SEL, uint64_t v) { if (a) a->buffer_index = v; }));
    objc::register_method(g_cls_vtx_attr, "bufferIndex", ::machlator::x86::host_fn(+[](MlrMTLVertexAttributeDesc* a, objc::SEL) -> uint64_t { return a ? a->buffer_index : 0; }));

    g_cls_vtx_layout = objc::register_class("MTLVertexBufferLayoutDescriptor", nsobj, sizeof(MlrMTLVertexBufferLayoutDesc));
    objc::register_method(g_cls_vtx_layout, "init", default_init_imp<MlrMTLVertexBufferLayoutDesc>());
    objc::register_method(g_cls_vtx_layout, "setStride:", ::machlator::x86::host_fn(+[](MlrMTLVertexBufferLayoutDesc* l, objc::SEL, uint64_t v) { if (l) l->stride = v; }));
    objc::register_method(g_cls_vtx_layout, "stride", ::machlator::x86::host_fn(+[](MlrMTLVertexBufferLayoutDesc* l, objc::SEL) -> uint64_t { return l ? l->stride : 0; }));
    objc::register_method(g_cls_vtx_layout, "setStepFunction:", ::machlator::x86::host_fn(+[](MlrMTLVertexBufferLayoutDesc* l, objc::SEL, uint64_t v) { if (l) l->step_function = v; }));
    objc::register_method(g_cls_vtx_layout, "stepFunction", ::machlator::x86::host_fn(+[](MlrMTLVertexBufferLayoutDesc* l, objc::SEL) -> uint64_t { return l ? l->step_function : 1; }));
    objc::register_method(g_cls_vtx_layout, "setStepRate:", ::machlator::x86::host_fn(+[](MlrMTLVertexBufferLayoutDesc* l, objc::SEL, uint64_t v) { if (l) l->step_rate = v; }));
    objc::register_method(g_cls_vtx_layout, "stepRate", ::machlator::x86::host_fn(+[](MlrMTLVertexBufferLayoutDesc* l, objc::SEL) -> uint64_t { return l ? l->step_rate : 1; }));

    g_cls_vtx_attr_arr = objc::register_class("MTLVertexAttributeDescriptorArray", nsobj, sizeof(MlrMTLVertexAttributeArray));
    objc::register_method(g_cls_vtx_attr_arr, "objectAtIndexedSubscript:", ::machlator::x86::host_fn(+[](MlrMTLVertexAttributeArray* a, objc::SEL, uint64_t i) -> void* {
        if (a && i < kMtlMaxVertexSlots) return vtx_item(a->items[i], g_cls_vtx_attr);
        MLR_LOGW(kTag, "MTLVertexAttributeDescriptorArray[%llu]: index out of range", static_cast<unsigned long long>(i));
        return nullptr;
    }));
    objc::register_method(g_cls_vtx_attr_arr, "setObject:atIndexedSubscript:", ::machlator::x86::host_fn(+[](MlrMTLVertexAttributeArray* a, objc::SEL, MlrMTLVertexAttributeDesc* v, uint64_t i) {
        if (!a || i >= kMtlMaxVertexSlots || !vtx_item(a->items[i], g_cls_vtx_attr)) return;
        construct_defaults(a->items[i]);
        if (v && v->isa == g_cls_vtx_attr) {  // copied, like Metal
            a->items[i]->format = v->format;
            a->items[i]->offset = v->offset;
            a->items[i]->buffer_index = v->buffer_index;
        }
    }));
    g_cls_vtx_layout_arr = objc::register_class("MTLVertexBufferLayoutDescriptorArray", nsobj, sizeof(MlrMTLVertexLayoutArray));
    objc::register_method(g_cls_vtx_layout_arr, "objectAtIndexedSubscript:", ::machlator::x86::host_fn(+[](MlrMTLVertexLayoutArray* a, objc::SEL, uint64_t i) -> void* {
        if (a && i < kMtlMaxVertexSlots) return vtx_item(a->items[i], g_cls_vtx_layout);
        MLR_LOGW(kTag, "MTLVertexBufferLayoutDescriptorArray[%llu]: index out of range", static_cast<unsigned long long>(i));
        return nullptr;
    }));
    objc::register_method(g_cls_vtx_layout_arr, "setObject:atIndexedSubscript:", ::machlator::x86::host_fn(+[](MlrMTLVertexLayoutArray* a, objc::SEL, MlrMTLVertexBufferLayoutDesc* v, uint64_t i) {
        if (!a || i >= kMtlMaxVertexSlots || !vtx_item(a->items[i], g_cls_vtx_layout)) return;
        construct_defaults(a->items[i]);
        if (v && v->isa == g_cls_vtx_layout) {
            a->items[i]->stride = v->stride;
            a->items[i]->step_function = v->step_function;
            a->items[i]->step_rate = v->step_rate;
        }
    }));

    g_cls_vtx_desc = objc::register_class("MTLVertexDescriptor", nsobj, sizeof(MlrMTLVertexDescriptor));
    objc::register_method(g_cls_vtx_desc, "init", ::machlator::x86::host_fn(&vtxdesc_init));
    objc::register_class_method(g_cls_vtx_desc, "vertexDescriptor", ::machlator::x86::host_fn(+[](objc::ObjcClass*, objc::SEL) -> void* {
        return objc::autorelease_object(vtxdesc_new());  // +0 convenience constructor
    }));
    objc::register_method(g_cls_vtx_desc, "attributes", ::machlator::x86::host_fn(+[](MlrMTLVertexDescriptor* d, objc::SEL) -> void* {
        return d ? vtxdesc_reset_if_empty(d)->attrs : nullptr;
    }));
    objc::register_method(g_cls_vtx_desc, "layouts", ::machlator::x86::host_fn(+[](MlrMTLVertexDescriptor* d, objc::SEL) -> void* {
        return d ? vtxdesc_reset_if_empty(d)->layouts : nullptr;
    }));
    objc::register_method(g_cls_vtx_desc, "reset", ::machlator::x86::host_fn(+[](MlrMTLVertexDescriptor* d, objc::SEL) { vtxdesc_reset(d); }));
    auto vtxdesc_copy = +[](MlrMTLVertexDescriptor* d, objc::SEL) -> void* {
        auto* c = vtxdesc_new();
        vtxdesc_copy_values(c, d);
        return c;
    };
    objc::register_method(g_cls_vtx_desc, "copy", ::machlator::x86::host_fn(vtxdesc_copy));
    objc::register_method(g_cls_vtx_desc, "copyWithZone:", ::machlator::x86::host_fn(+[](MlrMTLVertexDescriptor* d, objc::SEL, void*) -> void* {
        auto* c = vtxdesc_new();
        vtxdesc_copy_values(c, d);
        return c;
    }));
    objc::register_method(g_cls_pso_desc, "setAlphaToCoverageEnabled:", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineDescriptor* d, objc::SEL, bool v) { if (d) d->alpha_to_coverage = v; }));
    objc::register_method(g_cls_pso_desc, "setAlphaToOneEnabled:", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineDescriptor* d, objc::SEL, bool v) {
        if (d) d->alpha_to_one = v;
        if (v && log_first_time("MTLRenderPipelineDescriptor.alphaToOneEnabled")) {
            MLR_LOGW(kTag, "setAlphaToOneEnabled:YES is kept, not applied");
        }
    }));
    objc::register_method(g_cls_pso_desc, "isAlphaToOneEnabled", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineDescriptor* d, objc::SEL) -> bool { return d && d->alpha_to_one; }));
    objc::register_method(g_cls_pso_desc, "isAlphaToCoverageEnabled", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineDescriptor* d, objc::SEL) -> bool { return d ? d->alpha_to_coverage : false; }));
    objc::register_method(g_cls_pso_desc, "setInputPrimitiveTopology:", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineDescriptor*, objc::SEL, uint64_t) {}));
    objc::register_method(g_cls_pso_desc, "setSupportIndirectCommandBuffers:", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineDescriptor*, objc::SEL, bool) {}));
    objc::register_method(g_cls_pso_desc, "setBinaryArchives:", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineDescriptor*, objc::SEL, void*) {}));
    objc::register_method(g_cls_pso_desc, "setSupportAddingVertexBinaryFunctions:", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineDescriptor*, objc::SEL, bool) {}));
    objc::register_method(g_cls_pso_desc, "setSupportAddingFragmentBinaryFunctions:", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineDescriptor*, objc::SEL, bool) {}));
    objc::register_method(g_cls_pso_desc, "setLabel:", ::machlator::x86::host_fn(&objc::unkept_arg_method));
    objc::register_method(g_cls_pso_desc, "label", ::machlator::x86::host_fn(+[](void*, objc::SEL) -> void* { return nullptr; }));

    g_cls_pso = objc::register_class("MlrMTLRenderPipelineState", nsobj, sizeof(MlrMTLRenderPipelineState));
    g_cls_compute_pso = objc::register_class("MlrMTLComputePipelineState", nsobj, sizeof(MlrMTLComputePipelineState));
    register_device_selector(g_cls_pso);
    register_device_selector(g_cls_compute_pso);
    objc::register_method(g_cls_compute_pso, "maxTotalThreadsPerThreadgroup",
        ::machlator::x86::host_fn(+[](MlrMTLComputePipelineState*, objc::SEL) -> uint64_t {
            return std::min<uint64_t>(1024, compute_limits().max_invocations);
        }));
    objc::register_method(g_cls_compute_pso, "threadExecutionWidth",
        ::machlator::x86::host_fn(+[](MlrMTLComputePipelineState*, objc::SEL) -> uint64_t {
            // The translator models Metal's 32-lane SIMD-group inside the 64/128-lane wave (air_lower_builtins.cpp,
            // var_sg_lane), so the SIMD width the shaders see is 32, as on Apple GPUs.
            return 32;
        }));
    objc::register_method(g_cls_compute_pso, "staticThreadgroupMemoryLength",
        ::machlator::x86::host_fn(+[](MlrMTLComputePipelineState*, objc::SEL) -> uint64_t { return 0; }));

    g_cls_queue = objc::register_class("MlrMTLCommandQueue", nsobj, sizeof(MlrMTLCommandQueue));
    objc::register_method(g_cls_queue, "commandBuffer", ::machlator::x86::host_fn(&queue_command_buffer));
    // Without retained references the game keeps what it recorded until the command buffer completed, so nothing it
    // releases waits for such a command buffer while it is open (open_cmdbufs.hpp).
    objc::register_method(g_cls_queue, "commandBufferWithDescriptor:", ::machlator::x86::host_fn(+[](MlrMTLCommandQueue* q, objc::SEL, CmdBufDesc* d) -> void* {
        auto* cb = static_cast<MlrMTLCommandBuffer*>(queue_command_buffer(q, nullptr));
        if (cb && d) cb->open.tracked = d->retained;
        return cb;
    }));
    objc::register_method(g_cls_queue, "insertDebugCaptureBoundary", ::machlator::x86::host_fn(+[](void*, objc::SEL) {}));
    objc::register_method(g_cls_queue, "commandBufferWithUnretainedReferences", ::machlator::x86::host_fn(+[](MlrMTLCommandQueue* q, objc::SEL) -> void* {
        auto* cb = static_cast<MlrMTLCommandBuffer*>(queue_command_buffer(q, nullptr));
        if (cb) cb->open.tracked = false;
        return cb;
    }));
    objc::register_method(g_cls_queue, "device", ::machlator::x86::host_fn(+[](MlrMTLCommandQueue*, objc::SEL) -> void* { return g_default_device; }));
    objc::register_method(g_cls_queue, "setLabel:", ::machlator::x86::host_fn(&objc::unkept_arg_method));

    g_cls_cmd_buf = objc::register_class("MlrMTLCommandBuffer", nsobj, sizeof(MlrMTLCommandBuffer));
    register_device_selector(g_cls_cmd_buf);
    // MTLParallelRenderCommandEncoder: the game encodes the sub-encoders concurrently on worker threads, and Metal
    // executes them in creation order. Each sub-encoder records into its own secondary command buffer
    // (RENDER_PASS_CONTINUE inside the root's render pass, begun with SECONDARY_COMMAND_BUFFERS contents); endEncoding
    // executes them in creation order. Recording into one shared VkCommandBuffer interleaved their draws in
    // whatever order the threads took the lock, which reordered blending / depth-equal passes from frame to frame.
    struct ParallelRenderEnc : objc::ObjcObject {
        MlrMTLCommandBuffer* cmd_buf = nullptr;
        // The root encoder's object, with a reference of this encoder's own. Its state is there until the command
        // buffer lets its encoders go; a call that comes later finds none (root() == nullptr) and does nothing, and
        // does not look at cmd_buf or at the sub-encoders either, whose states went at the same time.
        MlrEncoderObject* root_obj = nullptr;
        MlrMTLRenderCommandEncoder* root() const { return enc_state::of<MlrMTLRenderCommandEncoder>(root_obj); }
        std::vector<MlrMTLRenderCommandEncoder*>* subs = nullptr;  // creation order (objects are calloc'ed)
        // MetalDebugOptions::parallel_inline when the encoder was made: the root pass is begun with INLINE contents and
        // the sub-encoders record into cmd_buf itself (each draw under its recording lock, so sub-encoders on several
        // threads interleave draw by draw; apply_raster_state_locked sends each one's pipeline and state again when
        // the other drew in between, as for encoders that follow one another).
        bool inline_mode = false;
    };
    static objc::ObjcClass* cls_parallel_enc = objc::register_class("MlrMTLParallelRenderCommandEncoder", nsobj, sizeof(ParallelRenderEnc));
    register_device_selector(cls_parallel_enc);
    objc::register_method(cls_parallel_enc, "renderCommandEncoder", ::machlator::x86::host_fn(+[](ParallelRenderEnc* pe, objc::SEL) -> void* {
        MlrMTLRenderCommandEncoder* const root = pe ? pe->root() : nullptr;
        if (!root) return nullptr;  // nil, or its command buffer is over
        MlrMTLRenderCommandEncoder* const sub = new_render_encoder(pe->cmd_buf);
        sub->rec = nullptr;  // no recording target until its secondary command buffer exists
        sub->parallel_child = true;
        sub->parallel_root = root;
        sub->raster = EncoderRasterState{};  // each sub-encoder starts from the Metal defaults
        sub->vs_args_dirty = true;
        sub->fs_args_dirty = true;
        if (!root->in_render_pass || !pe->cmd_buf || pe->cmd_buf->cmd == VK_NULL_HANDLE || !pe->subs) {
            gbuf_log::g_subs_unrecorded.fetch_add(1, std::memory_order_relaxed);
            return adopt_cb_transient(pe->cmd_buf, sub->obj);  // the root pass was skipped: the sub-encoder records nothing
        }
        sub->is_swapchain_pass = root->is_swapchain_pass;
        sub->active_render_pass = root->active_render_pass;
        sub->active_sig = root->active_sig;
        sub->plain_sig = root->plain_sig;
        sub->vrs_rate = root->vrs_rate;
        sub->active_fb = root->active_fb;
        sub->fetch_set = root->fetch_set;
        sub->pass_redrawn = root->pass_redrawn;
        sub->draws_wait = root->draws_wait;
        sub->pass_w = root->pass_w;
        sub->pass_h = root->pass_h;
        sub->pass_depth = root->pass_depth;
        sub->pass_view = root->pass_view;
        sub->pass_depth_kept = root->pass_depth_kept;
        sub->pass_recoloured = root->pass_recoloured;
        sub->att_hash = root->att_hash;
        sub->shadow_map = root->shadow_map;
        note_pass_thread();
        sub->cur_vp = root->cur_vp;
        sub->cur_sc = root->cur_sc;
        sub->split = root->split;
        sub->split_sc = root->split_sc;
        sub->rt_shift = root->rt_shift;
        // Frame probe: the sub-encoder's draws are listed under the root's pass (PROBEBIND for its first draws, and
        // PIXELS: queries begun and ended inside the secondary, in the root's pool, reset before the pass began). Until
        // 0.4.27 they were left out, and Death Stranding's G-buffer pass, whose draws all go through sub-encoders,
        // could not be told apart as "never drawn" or "drawn and every pixel lost". Its AFTER records stay the root's.
        sub->probe_pass = root->probe_pass;
        sub->probe_tex[0] = root->probe_tex[0];  // only for PROBEBIND's size test: probe_n stays 0
        sub->dp_pass = root->dp_pass;
        sub->dp_pool = root->dp_pool;
        if (pe->inline_mode) {
            RecGuard rg(pe->cmd_buf);
            sub->rec = pe->cmd_buf;  // no secondary: enc_end_encoding / endEncoding leave the pass open and rec alone
            sub->in_render_pass = true;
            sub->vp_pending = sub->sc_pending = true;
            pe->subs->push_back(sub);
            sub->parallel_idx = static_cast<uint32_t>(pe->subs->size());
            return adopt_cb_transient(pe->cmd_buf, sub->obj);
        }
        // Shared recording mode on pe->cmd_buf: pool list has g_cmd_pool_mtx, g_cmd_handles has g_cmd_book_mtx,
        // and pe->cmd_buf->rec_mtx serializes pe->subs without stalling sibling recording threads on g_vk_cmd_mtx.
        {
            RecGuard rg(pe->cmd_buf);
            VkCommandBuffer sec = VK_NULL_HANDLE;  // R6: a reset secondary that came with the pool, if any
            const VkCommandPool sec_pool = cmd_pool_acquire_locked(VK_COMMAND_BUFFER_LEVEL_SECONDARY, &sec);
            VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            cbai.commandPool = sec_pool;
            cbai.level = VK_COMMAND_BUFFER_LEVEL_SECONDARY;
            cbai.commandBufferCount = 1;
            if (sec == VK_NULL_HANDLE && sec_pool != VK_NULL_HANDLE) {
                if (vkAllocateCommandBuffers(g_vk->device(), &cbai, &sec) != VK_SUCCESS) sec = VK_NULL_HANDLE;
                if (sec != VK_NULL_HANDLE) hot_add(kHotCmdBufAllocs);
            }
            if (sec_pool == VK_NULL_HANDLE || sec == VK_NULL_HANDLE) {
                static std::atomic<uint32_t> s_warn{0};
                if (s_warn.fetch_add(1, std::memory_order_relaxed) < 4) {
                    MLR_LOGE(kTag, "Parallel render encoder: secondary command buffer allocation failed, sub-encoder dropped");
                }
                if (sec_pool != VK_NULL_HANDLE) {
                    cmd_pool_release_locked(sec_pool, nullptr, 0, VK_COMMAND_BUFFER_LEVEL_SECONDARY);
                }
                gbuf_log::g_subs_unrecorded.fetch_add(1, std::memory_order_relaxed);
                return adopt_cb_transient(pe->cmd_buf, sub->obj);
            }
            VkCommandBufferInheritanceInfo inh{VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO};
            inh.renderPass = root->active_render_pass;
            inh.subpass = 0;
            inh.framebuffer = root->active_fb;
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT | VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT;
            bi.pInheritanceInfo = &inh;
            vkBeginCommandBuffer(sec, &bi);
            // Recording state of the secondary: nothing bound yet (raster_owner, descriptor set, topology unknown).
            auto* rec = new MlrMTLCommandBuffer();
            rec->cmd = sec;
            rec->pool = sec_pool;
            rec->raster_owner = nullptr;
            rec->graphics_desc_bound = false;
            rec->pc_known = 0;
            rec->cur_prim_topology = -1;
            rec->cur_prim_restart = -1;
            sub->rec = rec;
            sub->in_render_pass = true;
            {
                std::lock_guard hlock(g_cmd_book_mtx);
                g_cmd_handles[pe->cmd_buf].secondaries.push_back({sec_pool, sec});  // freed once the primary completed
            }
            pe->subs->push_back(sub);
            sub->parallel_idx = static_cast<uint32_t>(pe->subs->size());
        }
        // The parallel encoder reads the sub-encoder again at its own endEncoding, after the worker thread that
        // recorded it may have popped its pool: the command buffer's reference keeps it alive until completion.
        return adopt_cb_transient(pe->cmd_buf, sub->obj);
    }));
    objc::register_method(cls_parallel_enc, "endEncoding", ::machlator::x86::host_fn(+[](ParallelRenderEnc* pe, objc::SEL) {
        if (!pe) return;
        MlrMTLRenderCommandEncoder* root = pe->root();
        std::vector<MlrMTLRenderCommandEncoder*>* subs = nullptr;
        if (!root) {  // its command buffer is over: the sub-encoders' states went with the root's
            delete std::exchange(pe->subs, nullptr);
            return;
        }
        if (pe->cmd_buf) {
            RecGuard rg(pe->cmd_buf);
            subs = pe->subs;
            pe->subs = nullptr;
        } else {
            subs = pe->subs;
            pe->subs = nullptr;
        }
        if (subs) {
            std::vector<VkCommandBuffer> secs;
            secs.reserve(subs->size());
            if (root) root->par_subs += static_cast<uint32_t>(subs->size());
            for (MlrMTLRenderCommandEncoder* sub : *subs) {
                record_postponed(sub);  // nothing left unless the game did not end it
                if (root) {
                    root->prof_calls += sub->prof_calls;
                    if (sub->prof_calls) ++root->par_subs_called;
                    if (sub->prof_draws) ++root->par_subs_drew;
                    root->prof_draws += sub->prof_draws;
                    root->prof_verts += sub->prof_verts;
                    root->prof_inst += sub->prof_inst;
                    root->prof_indirect += sub->prof_indirect;
                    root->skin_verts += sub->skin_verts;
                    root->static_verts += sub->static_verts;
                    root->skin_draws += sub->skin_draws;
                    lrz_stats::merge(root, sub);
                }
                gbuf_log::fold_sub(root, sub);
                if (sub->bc_draws) {  // per-draw breadcrumbs, in the order vkCmdExecuteCommands runs the sub-encoders
                    if (root) {
                        if (!root->bc_draws) root->bc_draws = new std::vector<uint32_t>();
                        root->bc_draws->insert(root->bc_draws->end(), sub->bc_draws->begin(), sub->bc_draws->end());
                    }
                    delete sub->bc_draws;
                    sub->bc_draws = nullptr;
                }
                MlrMTLCommandBuffer* rec = sub->rec;
                if (!rec) continue;
                if (rec == pe->cmd_buf) {  // inline mode: drew into the primary, nothing to close or run
                    sub->in_render_pass = false;
                    sub->rec = nullptr;
                    continue;
                }
                {
                    RecGuard srg(rec);
                    if (!rec->committed) {
                        static std::atomic<uint32_t> s_warn{0};
                        if (s_warn.fetch_add(1, std::memory_order_relaxed) < 4) {
                            MLR_LOGW(kTag, "Parallel render encoder ended before its sub-encoder %p: closing it", static_cast<void*>(sub));
                        }
                        vis_end_active_locked(sub);  // a query must end in the secondary that began it
                        vkEndCommandBuffer(rec->cmd);
                        rec->committed = true;
                        sub->in_render_pass = false;
                    }
                    secs.push_back(rec->cmd);
                }
                sub->rec = nullptr;  // the sub-encoder is finished: later calls on it record nothing
                delete rec;
            }
            if (pe->cmd_buf) {
                RecGuard rg(pe->cmd_buf);
                if (!secs.empty() && root && root->in_render_pass && pe->cmd_buf->cmd != VK_NULL_HANDLE) {
                    vkCmdExecuteCommands(pe->cmd_buf->cmd, static_cast<uint32_t>(secs.size()), secs.data());
                }
                // Bound state of a primary command buffer is undefined after vkCmdExecuteCommands.
                pe->cmd_buf->raster_owner = nullptr;
                pe->cmd_buf->graphics_desc_bound = false;
                pe->cmd_buf->compute_desc_bound = false;
                pe->cmd_buf->pc_known = 0;
                pe->cmd_buf->cur_prim_topology = -1;
                pe->cmd_buf->cur_prim_restart = -1;
            }
            delete subs;
        }
        if (root) enc_end_encoding(root, nullptr);
    }));
    objc::register_method(cls_parallel_enc, "setColorStoreAction:atIndex:",
        ::machlator::x86::host_fn(+[](ParallelRenderEnc* pe, objc::SEL, uint64_t sa, uint64_t idx) {
            if (pe) msaa_resolve::set_action(pe->root(), idx, sa);
            note_late_store_action("color", sa, idx);
        }));
    objc::register_method(cls_parallel_enc, "setDepthStoreAction:",
        ::machlator::x86::host_fn(+[](ParallelRenderEnc* pe, objc::SEL, uint64_t sa) {
            if (pe) msaa_resolve::set_action(pe->root(), MlrMTLRenderCommandEncoder::kDepthResolve, sa);
            note_late_store_action("depth", sa, 0);
        }));
    objc::register_method(cls_parallel_enc, "setStencilStoreAction:",
        ::machlator::x86::host_fn(+[](ParallelRenderEnc* pe, objc::SEL, uint64_t sa) {
            if (pe) msaa_resolve::set_action(pe->root(), MlrMTLRenderCommandEncoder::kStencilResolve, sa);
            note_late_store_action("stencil", sa, 0);
        }));
    objc::register_method(cls_parallel_enc, "pushDebugGroup:", ::machlator::x86::host_fn(&objc::unkept_arg_method));
    objc::register_method(cls_parallel_enc, "popDebugGroup", ::machlator::x86::host_fn(+[](ParallelRenderEnc*, objc::SEL) {}));
    objc::register_method(cls_parallel_enc, "setLabel:", ::machlator::x86::host_fn(&objc::unkept_arg_method));

    objc::register_method(g_cls_cmd_buf, "renderCommandEncoderWithDescriptor:", ::machlator::x86::host_fn(&cb_render_encoder));
    objc::register_method(g_cls_cmd_buf, "parallelRenderCommandEncoderWithDescriptor:",
        ::machlator::x86::host_fn(+[](MlrMTLCommandBuffer* cb, objc::SEL, MlrMTLRenderPassDescriptor* rpd) -> void* {
            auto* pe = static_cast<ParallelRenderEnc*>(objc::alloc_object(cls_parallel_enc, sizeof(ParallelRenderEnc)));
            pe->cmd_buf = cb;
            pe->inline_mode = g_parallel_inline.load(std::memory_order_relaxed);
            pe->root_obj = cb_render_encoder_impl(cb, rpd, !pe->inline_mode)->obj;
            pe->subs = new std::vector<MlrMTLRenderCommandEncoder*>();
            // A parallel encoder that is never ended still owns its list.
            objc::set_object_dtor(pe, +[](objc::ObjcObject* o) {
                auto* p = static_cast<ParallelRenderEnc*>(o);
                delete p->subs;
                p->subs = nullptr;
                if (p->root_obj) objc::release_object(p->root_obj);
                p->root_obj = nullptr;
            });
            // The root encoder is internal (the game never sees it). Its creation reference is this encoder's (root_obj);
            // the command buffer gets one of its own, and lets the root's state go with its other encoders'. The parallel
            // encoder itself is returned at +0 like every encoder.
            objc::retain_object(pe->root_obj);
            adopt_cb_transient(cb, pe->root_obj, /*returned_to_game=*/false);
            return adopt_cb_transient(cb, pe);
        }));
    objc::register_method(g_cls_cmd_buf, "blitCommandEncoder", ::machlator::x86::host_fn(&ExtraMetalTypes::cb_blit_encoder));
    objc::register_method(g_cls_cmd_buf, "blitCommandEncoderWithDescriptor:", ::machlator::x86::host_fn(&ExtraMetalTypes::cb_blit_encoder));
    objc::register_method(g_cls_cmd_buf, "computeCommandEncoder", ::machlator::x86::host_fn(&cb_compute_encoder));
    objc::register_method(g_cls_cmd_buf, "computeCommandEncoderWithDescriptor:", ::machlator::x86::host_fn(&cb_compute_encoder_desc));
    objc::register_method(g_cls_cmd_buf, "computeCommandEncoderWithDispatchType:", ::machlator::x86::host_fn(&cb_compute_encoder_type));
    objc::register_method(g_cls_cmd_buf, "presentDrawable:",
        ::machlator::x86::host_fn(+[](MlrMTLCommandBuffer* cb, objc::SEL s, MlrCAMetalDrawable* drw) {
            g_stat_present_plain.fetch_add(1, std::memory_order_relaxed);
            cb_present_drawable(cb, s, drw);
        }));
    // The duration / time is not honoured: the drawable is shown when its command buffer is done, like a plain
    // present. The counters tell how often the game asks for a timed present and for how long.
    objc::register_method(g_cls_cmd_buf, "presentDrawable:afterMinimumDuration:",
        ::machlator::x86::host_fn(+[](MlrMTLCommandBuffer* cb, objc::SEL s, MlrCAMetalDrawable* drw, double seconds) {
            g_stat_present_min_duration.fetch_add(1, std::memory_order_relaxed);
            const uint64_t us = seconds > 0 ? static_cast<uint64_t>(seconds * 1e6) : 0;
            uint64_t seen = g_stat_present_duration_max_us.load(std::memory_order_relaxed);
            while (us > seen && !g_stat_present_duration_max_us.compare_exchange_weak(seen, us, std::memory_order_relaxed)) {}
            cb_present_drawable(cb, s, drw);
        }));
    objc::register_method(g_cls_cmd_buf, "presentDrawable:atTime:",
        ::machlator::x86::host_fn(+[](MlrMTLCommandBuffer* cb, objc::SEL s, MlrCAMetalDrawable* drw, double) {
            g_stat_present_at_time.fetch_add(1, std::memory_order_relaxed);
            cb_present_drawable(cb, s, drw);
        }));
    objc::register_method(g_cls_cmd_buf, "enqueue", ::machlator::x86::host_fn(+[](MlrMTLCommandBuffer* cb, objc::SEL) { enqueue_order::note(cb); }));
    objc::register_method(g_cls_cmd_buf, "commit", ::machlator::x86::host_fn(&cb_commit));
    // -commit submits before it returns, so a committed buffer is scheduled already.
    objc::register_method(g_cls_cmd_buf, "waitUntilScheduled", ::machlator::x86::host_fn(+[](MlrMTLCommandBuffer* cb, objc::SEL) {
        enqueue_order::release_for(cb);
        queue_ahead::wait_for(cb);  // the game may show the drawable itself after this
    }));
    objc::register_method(g_cls_cmd_buf, "waitUntilCompleted", ::machlator::x86::host_fn(&cb_wait_completed));
    objc::register_method(g_cls_cmd_buf, "addCompletedHandler:", ::machlator::x86::host_fn(&cb_add_completed_handler));
    objc::register_method(g_cls_cmd_buf, "addScheduledHandler:", ::machlator::x86::host_fn(&cb_add_scheduled_handler));
    objc::register_method(g_cls_cmd_buf, "GPUStartTime", ::machlator::x86::host_fn(&cb_gpu_start_time));
    objc::register_method(g_cls_cmd_buf, "GPUEndTime", ::machlator::x86::host_fn(&cb_gpu_end_time));
    objc::register_method(g_cls_cmd_buf, "kernelStartTime", ::machlator::x86::host_fn(&cb_kernel_start_time));
    objc::register_method(g_cls_cmd_buf, "kernelEndTime", ::machlator::x86::host_fn(&cb_gpu_end_time));
    objc::register_method(g_cls_cmd_buf, "error", ::machlator::x86::host_fn(+[](MlrMTLCommandBuffer* cb, objc::SEL) -> void* {
        if (!cb || cb->status.load(std::memory_order_acquire) != 5) return nullptr;
        return make_ns_error("MTLCommandBufferErrorDomain", 1 /* MTLCommandBufferErrorInternal */,
                             "The GPU did not finish the command buffer");
    }));
    objc::register_method(g_cls_cmd_buf, "pushDebugGroup:", ::machlator::x86::host_fn(&objc::unkept_arg_method));
    objc::register_method(g_cls_cmd_buf, "popDebugGroup", ::machlator::x86::host_fn(+[](MlrMTLCommandBuffer*, objc::SEL) {}));
    // The value is applied when the GPU finished this command buffer (completion thread), not at encode
    // time: CPU code polling signaledValue / listeners must not see it before the GPU work is done.
    objc::register_method(g_cls_cmd_buf, "encodeSignalEvent:value:", ::machlator::x86::host_fn(+[](MlrMTLCommandBuffer* cb, objc::SEL, ExtraMetalTypes::SharedEvent* ev, uint64_t val) {
        if (ev && ev->isa == ExtraMetalTypes::cls_shared_event()) {
            if (cb) cb->signals_event = true;
            gpu_polls::signals.fetch_add(1, std::memory_order_relaxed);
            uint64_t prev = ev->encoded_max.load(std::memory_order_relaxed);
            while (prev < val && !ev->encoded_max.compare_exchange_weak(prev, val, std::memory_order_relaxed)) {}
            cb_queue_event_signal(cb, ev, &ev->signaled_value, val);
        } else if (ev) {
            ev_order::g_plain_signals.fetch_add(1, std::memory_order_relaxed);  // MTLEvent (newEvent)
            mtl_events::encode_signal(cb, ev, val);
        }
    }));
    g_signal_after_submitted = +[](void* event, uint64_t val) {
        auto* ev = static_cast<ExtraMetalTypes::SharedEvent*>(event);
        if (!ev || ev->isa != ExtraMetalTypes::cls_shared_event()) return false;
        uint64_t prev = ev->encoded_max.load(std::memory_order_relaxed);
        while (prev < val && !ev->encoded_max.compare_exchange_weak(prev, val, std::memory_order_relaxed)) {}
        if (!signal_after_submitted(ev, &ev->signaled_value, val)) return false;
        gpu_polls::signals.fetch_add(1, std::memory_order_relaxed);
        return true;
    };
    // MTLSharedEvent: same-queue waits are satisfied by submission order (every command buffer starts with a full
    // memory barrier); a value only the CPU will set later cannot be waited for on the GPU here. Since 0.1.242 the
    // present of such a command buffer is held until the value is reached (PresentGate, ev_order::on_commit).
    objc::register_method(g_cls_cmd_buf, "encodeWaitForEvent:value:", ::machlator::x86::host_fn(+[](MlrMTLCommandBuffer* cb, objc::SEL, ExtraMetalTypes::SharedEvent* ev, uint64_t val) {
        if (ev && ev->isa != ExtraMetalTypes::cls_shared_event()) {
            ev_order::g_plain_waits.fetch_add(1, std::memory_order_relaxed);  // MTLEvent (newEvent)
            mtl_events::encode_wait(cb, ev, val, /*in_front=*/false);
            return;
        }
        if (ev) cb_queue_event_wait(cb, ev, &ev->signaled_value, val);
        if (ev && ev->signaled_value.load(std::memory_order_acquire) < val) {
            static std::atomic<uint32_t> s_log{0};
            if (s_log.fetch_add(1, std::memory_order_relaxed) < 5) {
                MLR_LOGI(kTag, "encodeWaitForEvent: event %p value %llu not signalled yet at encode time (current %llu); "
                         "relying on queue order (a present behind it waits for the value)", static_cast<void*>(ev),
                         static_cast<unsigned long long>(val),
                         static_cast<unsigned long long>(ev->signaled_value.load(std::memory_order_relaxed)));
            }
        }
    }));
    objc::register_method(g_cls_cmd_buf, "status", ::machlator::x86::host_fn(&cb_status));
    objc::register_method(g_cls_cmd_buf, "setLabel:", ::machlator::x86::host_fn(&objc::unkept_arg_method));
    objc::register_method(g_cls_cmd_buf, "label", ::machlator::x86::host_fn(+[](MlrMTLCommandBuffer*, objc::SEL) -> void* { return nullptr; }));  // labels are not kept

    ExtraMetalTypes::cls_blit_enc() = objc::register_class("MlrMTLBlitCommandEncoder", nsobj, sizeof(ExtraMetalTypes::BlitEncoder));
    // Metal 4's compute encoder runs these methods on its own object (metal_runtime_mtl4.inl, register_compute_encoder).
    static_assert(offsetof(MlrEncoderObject, cmd_buf) == offsetof(ExtraMetalTypes::BlitEncoder, cmd_buf));
    register_device_selector(ExtraMetalTypes::cls_blit_enc());
    // Buffer blits run on the GPU in command order (earlier builds did them with memcpy/memset at encode
    // time: before the GPU work that produces the source, and racing with in-flight readers of the
    // destination). Caller records into `cmd` under g_vk_cmd_mtx (either mode).
    static auto transfer_barrier_in = +[](VkCommandBuffer cmd) {
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0,
                             nullptr, 0, nullptr);
        count_barrier(kBarXferIn);
    };
    // Image copies / texture-buffer copies only; buffer copies and fills defer it (xfer_begin_locked).
    static auto transfer_barrier_out = +[](VkCommandBuffer cmd) {
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0,
                             nullptr);
        count_barrier(kBarComputeFinish);
    };
    // A command buffer from -commandBuffer keeps every buffer it references alive until it completed (Metal: retained
    // references). The engine relies on it: Stray (UE 4.27) fills a new MTLBuffer per texture upload
    // (FMetalSurface::AsyncLock / UpdateSurfaceAndDestroySourceBuffer), encodes the copy into its async blit command
    // buffer and releases the buffer from a completion handler of another command buffer. Until 0.1.64 nothing here
    // held it: once its RetireTicket passed (3 presents) its memory could go to a new buffer while a command buffer
    // that stayed open longer still had the copy to run (likely cause of log 162912: 246 StagingCheck changes, all
    // on one 544x544 texture; StagingCheck now logs the frames between encode and commit to confirm). So a copy's
    // buffers are retained until the GPU finished the command buffer (released on the completion thread).
    // Called with the command buffer's recording lock held.
    static auto keep_for_cb = +[](MlrMTLCommandBuffer* cb, MlrMTLBuffer* b) {
        if (!cb || !b || cb->committed) return;
        const void** const kept = cb->parts.get().blit_kept;
        if (kept[0] == b || kept[1] == b) return;
        kept[1] = kept[0];
        kept[0] = b;
        objc::retain_object(b);
        adopt_cb_transient(cb, b, /*returned_to_game=*/false);
    };
    objc::register_method(ExtraMetalTypes::cls_blit_enc(), "copyFromBuffer:sourceOffset:toBuffer:destinationOffset:size:",
        ::machlator::x86::host_fn(+[](ExtraMetalTypes::BlitEncoder* be, objc::SEL, MlrMTLBuffer* src, uint64_t soff, MlrMTLBuffer* dst, uint64_t doff, uint64_t sz) {
            if (be) note_other_work(be->cmd_buf);
            if (!src || !dst || sz == 0 || soff + sz > src->vk_buf.size || doff + sz > dst->vk_buf.size) {
                static std::atomic<uint32_t> s_warn{0};
                if (sz && s_warn.fetch_add(1, std::memory_order_relaxed) < 5) {
                    MLR_LOGW(kTag, "blit copyFromBuffer: invalid range src=%p+%llu dst=%p+%llu size=%llu (skipped)",
                             static_cast<void*>(src), static_cast<unsigned long long>(soff), static_cast<void*>(dst),
                             static_cast<unsigned long long>(doff), static_cast<unsigned long long>(sz));
                }
                return;
            }
            if (!be || !be->cmd_buf || be->cmd_buf->cmd == VK_NULL_HANDLE || src->vk_buf.buffer == VK_NULL_HANDLE ||
                dst->vk_buf.buffer == VK_NULL_HANDLE) {
                if (src->vk_buf.mapped && dst->vk_buf.mapped) {
                    std::memmove(static_cast<uint8_t*>(dst->vk_buf.mapped) + doff,
                                 static_cast<const uint8_t*>(src->vk_buf.mapped) + soff, sz);
                }
                return;
            }
            uint64_t rb, re, wb, we;
            xfer_range(src->vk_buf, soff, sz, rb, re);
            xfer_range(dst->vk_buf, doff, sz, wb, we);
            heapmem::back_blit_dst(dst->vk_buf, doff, sz);
            // Recording mode: xfer_begin_locked and the copy only touch this command buffer (130-150 buffer copies
            // per frame took the lock exclusively until 0.1.95, each one stopping all recording threads).
            RecGuard rg(be->cmd_buf);
            xfer_begin_locked(be->cmd_buf, rb, re, wb, we);
            VkBufferCopy bc{soff, doff, sz};
            vkCmdCopyBuffer(be->cmd_buf->cmd, src->vk_buf.buffer, dst->vk_buf.buffer, 1, &bc);
            mirrors::gpu_writes(be->cmd_buf, dst->vk_buf.buffer, doff, sz);
            trace_copy(be->cmd_buf, CopyKind::kBufCopy, sz, 1);
            keep_for_cb(be->cmd_buf, src);
            keep_for_cb(be->cmd_buf, dst);
        }));
    objc::register_method(ExtraMetalTypes::cls_blit_enc(), "fillBuffer:range:value:",
        ::machlator::x86::host_fn(+[](ExtraMetalTypes::BlitEncoder* be, objc::SEL, MlrMTLBuffer* buf, NSRange range, uint8_t val) {
            if (be) note_other_work(be->cmd_buf);
            if (!buf || range.length == 0 || range.location + range.length > buf->vk_buf.size) return;
            if (!be || !be->cmd_buf || be->cmd_buf->cmd == VK_NULL_HANDLE || buf->vk_buf.buffer == VK_NULL_HANDLE) {
                if (buf->vk_buf.mapped) std::memset(static_cast<uint8_t*>(buf->vk_buf.mapped) + range.location, val, range.length);
                return;
            }
            // vkCmdFillBuffer needs 4-byte aligned offset/size: the unaligned head/tail bytes are copied
            // from a pattern buffer holding every byte value 4 times.
            static vk::VkAllocatedBuffer s_pattern{};
            static std::once_flag s_once;
            std::call_once(s_once, [] {
                if (g_vk->create_buffer(1024, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, s_pattern) &&
                    s_pattern.mapped) {
                    auto* p = static_cast<uint8_t*>(s_pattern.mapped);
                    for (uint32_t i = 0; i < 1024; ++i) p[i] = static_cast<uint8_t>(i / 4);
                }
            });
            const uint64_t begin = range.location, end = range.location + range.length;
            constexpr uint64_t kAlignMask = ~static_cast<uint64_t>(3);
            const uint64_t a_begin = std::min<uint64_t>(end, (begin + 3) & kAlignMask);
            const uint64_t a_end = std::max<uint64_t>(a_begin, end & kAlignMask);
            uint64_t wb, we;
            xfer_range(buf->vk_buf, begin, end - begin, wb, we);
            heapmem::back_blit_dst(buf->vk_buf, begin, end - begin);
            RecGuard rg(be->cmd_buf);  // recording mode: only this command buffer is touched
            VkCommandBuffer cmd = be->cmd_buf->cmd;
            xfer_begin_locked(be->cmd_buf, 0, 0, wb, we);  // the edge pattern buffer is never written after setup
            mirrors::gpu_writes(be->cmd_buf, buf->vk_buf.buffer, begin, end - begin);
            if (a_end > a_begin) {
                vkCmdFillBuffer(cmd, buf->vk_buf.buffer, a_begin, a_end - a_begin, 0x01010101u * val);
                trace_copy(be->cmd_buf, CopyKind::kFill, a_end - a_begin, 1);
            }
            VkBufferCopy edges[2];
            uint32_t ne = 0;
            if (a_begin > begin) edges[ne++] = {static_cast<VkDeviceSize>(val) * 4, begin, a_begin - begin};
            if (end > a_end && a_end >= a_begin) edges[ne++] = {static_cast<VkDeviceSize>(val) * 4, a_end, end - a_end};
            if (ne && s_pattern.buffer != VK_NULL_HANDLE) {
                vkCmdCopyBuffer(cmd, s_pattern.buffer, buf->vk_buf.buffer, ne, edges);
            }
        }));
    // Texture buffers (MTLTextureTypeTextureBuffer) have no VkImage: blits to/from them are linear copies
    // of `elems` elements over the backing buffer memory (Metal: origin.x / size.width in elements).
    static auto tbuf_copy = +[](ExtraMetalTypes::BlitEncoder* be, const char* what, VkBuffer src, uint64_t soff,
                                uint64_t src_limit, VkBuffer dst, uint64_t doff, uint64_t dst_limit, uint64_t bytes) {
        if (be) note_other_work(be->cmd_buf);
        if (!be || !be->cmd_buf || be->cmd_buf->cmd == VK_NULL_HANDLE || src == VK_NULL_HANDLE ||
            dst == VK_NULL_HANDLE || bytes == 0 || soff + bytes > src_limit || doff + bytes > dst_limit) {
            static std::atomic<uint32_t> s_warn{0};
            if (s_warn.fetch_add(1, std::memory_order_relaxed) < 8) {
                MLR_LOGW(kTag, "blit %s (texture buffer): invalid copy src+%llu/%llu dst+%llu/%llu %llu bytes, skipped",
                         what, static_cast<unsigned long long>(soff), static_cast<unsigned long long>(src_limit),
                         static_cast<unsigned long long>(doff), static_cast<unsigned long long>(dst_limit),
                         static_cast<unsigned long long>(bytes));
            }
            return;
        }
        static std::atomic<uint32_t> s_log{0};
        if (s_log.fetch_add(1, std::memory_order_relaxed) < 8) {
            MLR_LOGI(kTag, "blit %s (texture buffer): %llu bytes", what, static_cast<unsigned long long>(bytes));
        }
        // Recording mode (blit_needs_exclusive): only this command buffer is touched.
        heapmem::back_range(reinterpret_cast<uint64_t>(dst), doff, bytes, /*blit=*/true);
        RecOrExclusive cmd_lock(be->cmd_buf, blit_needs_exclusive(nullptr), kExBlitTexBuf);
        flush_compute_writes_locked(be->cmd_buf);  // deferred buffer copies: ordered like before
        transfer_barrier_in(be->cmd_buf->cmd);
        VkBufferCopy bc{soff, doff, bytes};
        vkCmdCopyBuffer(be->cmd_buf->cmd, src, dst, 1, &bc);
        mirrors::gpu_writes(be->cmd_buf, dst, doff, bytes);
        trace_copy(be->cmd_buf, CopyKind::kBufCopy, bytes, 1);
        transfer_barrier_out(be->cmd_buf->cmd);
    };
    static auto blit_buf_to_tex = +[](
        ExtraMetalTypes::BlitEncoder* be, MlrMTLBuffer* src, uint64_t soff, uint64_t sbpr, uint64_t sbpi,
        MTLSize ssize, MlrMTLTexture* dst, uint64_t dslice, uint64_t dlevel, MTLOrigin dorig,
        uint64_t options) {
        if (be) note_other_work(be->cmd_buf);
        if (dst && dst->tbuf_vk != VK_NULL_HANDLE && src) {
            const uint64_t bpp = dst->tbuf_bpp ? dst->tbuf_bpp : 1;
            tbuf_copy(be, "copyFromBuffer->TexBuf", src->vk_buf.buffer, soff, src->vk_buf.size, dst->tbuf_vk,
                      dst->tbuf_vk_off + dorig.x * bpp, dst->tbuf_vk_off + dst->tbuf_bytes, ssize.width * bpp);
            return;
        }
        if (!be || !be->cmd_buf || be->cmd_buf->cmd == VK_NULL_HANDLE ||
            !src || src->vk_buf.buffer == VK_NULL_HANDLE ||
            !dst || dst->vk_img.image == VK_NULL_HANDLE ||
            ssize.width == 0 || ssize.height == 0) {
            return;
        }
        if (!tex_level_there(dst, dlevel)) {  // a level the image goes without (texture_mip_skip)
            g_stat_tex_cap_uploads.fetch_add(1, std::memory_order_relaxed);
            // (No table of spared draws in this command buffer: nothing was drawn that could be.)
            ScratchDraws* const drawn = be->cmd_buf->scratch.peek();
            if (const uint32_t n = drawn ? drawn->left_out(reinterpret_cast<uint64_t>(src->vk_buf.buffer), soff) : 0) {
                g_stat_bake_spared.fetch_add(n, std::memory_order_relaxed);
            }
            return;
        }
        if (ScratchDraws* drawn = be->cmd_buf->scratch.peek()) drawn->used(reinterpret_cast<uint64_t>(src->vk_buf.buffer), soff);
        tex_level0_written(dst, dlevel, dslice, "a copy from a buffer");
        // A region past the destination level is invalid in Metal and undefined in Vulkan (the copy may write past
        // the image into whatever shares its memory). 0.1.78 met it in UE4's buffer route of RHICopyTexture (virtual
        // texture tiles of Lies of P and Stray: 544x544 at 5576,5576 of a 5712x5712 pool). Only the part inside the
        // level is copied (the buffer layout keeps its rows: bytesPerRow is unchanged); a region wholly outside is
        // skipped. Logged with the whole call, first 12 times and then at powers of two.
        {
            const uint32_t mip = dst->view_base_mip + static_cast<uint32_t>(dlevel);
            const bool d3 = dst->vk_img.depth > 1;
            const uint64_t lw = std::max<uint64_t>(1, dst->vk_img.width >> std::min(mip, 31u));
            const uint64_t lh = std::max<uint64_t>(1, dst->vk_img.height >> std::min(mip, 31u));
            const uint64_t ld = d3 ? std::max<uint64_t>(1, dst->vk_img.depth >> std::min(mip, 31u)) : 1;
            const uint64_t sd = d3 ? std::max<uint64_t>(1, ssize.depth) : 1;
            const uint64_t oz = d3 ? dorig.z : 0;
            if (mip < dst->vk_img.mip_levels &&
                (dorig.x + ssize.width > lw || dorig.y + ssize.height > lh || oz + sd > ld)) {
                const bool outside = dorig.x >= lw || dorig.y >= lh || oz >= ld;
                static std::atomic<uint32_t> s_oob{0};
                const uint32_t n = s_oob.fetch_add(1, std::memory_order_relaxed) + 1;
                if (n <= 12 || (n & (n - 1)) == 0) {
                    MLR_LOGW(kTag, "blit copyFromBuffer->Tex #%u past the texture: id=0x%llx %ux%ux%u fmt %d (MTL %llu, "
                             "usage 0x%llx) level %u (%llux%llux%llu) slice %llu, region %llux%llux%llu at %llu,%llu,%llu "
                             "<- buffer +%llu bpr %llu bpi %llu: %s", n, static_cast<unsigned long long>(dst->gpu_id),
                             dst->vk_img.width, dst->vk_img.height, dst->vk_img.depth, static_cast<int>(dst->vk_img.format),
                             static_cast<unsigned long long>(dst->mtl_pixel_format),
                             static_cast<unsigned long long>(dst->usage), mip, static_cast<unsigned long long>(lw),
                             static_cast<unsigned long long>(lh), static_cast<unsigned long long>(ld),
                             static_cast<unsigned long long>(dslice), static_cast<unsigned long long>(ssize.width),
                             static_cast<unsigned long long>(ssize.height), static_cast<unsigned long long>(ssize.depth),
                             static_cast<unsigned long long>(dorig.x), static_cast<unsigned long long>(dorig.y),
                             static_cast<unsigned long long>(dorig.z), static_cast<unsigned long long>(soff),
                             static_cast<unsigned long long>(sbpr), static_cast<unsigned long long>(sbpi),
                             outside ? "wholly outside, skipped" : "clamped to the level");
                }
                if (outside) return;
                ssize.width = std::min<uint64_t>(ssize.width, lw - dorig.x);
                ssize.height = std::min<uint64_t>(ssize.height, lh - dorig.y);
                if (d3) ssize.depth = std::min<uint64_t>(sd, ld - oz);
            }
        }
        if (cube_trace::on(dst) && cube_trace::take_for(reinterpret_cast<const void*>(dst->vk_img.image),
                                                        cube_trace::kWrite, cube_trace::kWritesPerImage)) {
            be->cmd_buf->cube_traced.store(true, std::memory_order_relaxed);
            const uint32_t layer = cube_trace::layer_of(dst, dslice);
            MLR_LOGI(kTag, "CubeTrace upload cb=%p blit buffer %p +%llu (bpr %llu bpi %llu, storage %llu) -> id=0x%llx "
                     "img=%p level %u layer %u (cube %u face %u) %llux%llu at %llu,%llu",
                     static_cast<void*>(be->cmd_buf), static_cast<void*>(src), static_cast<unsigned long long>(soff),
                     static_cast<unsigned long long>(sbpr), static_cast<unsigned long long>(sbpi),
                     static_cast<unsigned long long>((src->options >> 4) & 0xF),
                     static_cast<unsigned long long>(dst->gpu_id), reinterpret_cast<void*>(dst->vk_img.image),
                     cube_trace::level_of(dst, dlevel), layer, layer / 6, layer % 6,
                     static_cast<unsigned long long>(ssize.width), static_cast<unsigned long long>(ssize.height),
                     static_cast<unsigned long long>(dorig.x), static_cast<unsigned long long>(dorig.y));
        }
        MlrMTLBuffer* const game_src = src;  // kept alive until the command buffer completed (keep_for_cb)
        // BC texture stored decoded (driver without BC, metal_runtime_bcn.inl): the blocks are decoded into a
        // temporary Private buffer first, which then is the source of the copy below (texels, not blocks).
        bool bc_decoded = false;  // the copy's source is the decode buffer: not the engine's bytes (staging_check)
        if (bcn::Kind bk; bcn::upload_kind(dst, bk)) {
            bc_decoded = true;
            const uint32_t dn = dst->vk_img.depth > 1 ? static_cast<uint32_t>(std::max<uint64_t>(1, ssize.depth)) : 1u;
            bcn::Job job;
            uint64_t in_bytes = 0;
            const uint64_t out_bytes = bcn::plan(bk, src->vk_buf.device_address + soff, sbpr, sbpi, ssize.width,
                                                 ssize.height, dn, job, in_bytes);
            if (out_bytes == 0) return;  // logged
            if (soff + in_bytes > src->vk_buf.size) {
                bcn::g_stat_skipped.fetch_add(1, std::memory_order_relaxed);
                static std::atomic<uint32_t> s_warn{0};
                if (s_warn.fetch_add(1, std::memory_order_relaxed) < 10) {
                    MLR_LOGW(kTag, "blit copyFromBuffer->Tex (BC decode): %llu bytes at +%llu past the buffer (%llu), "
                             "skipped", static_cast<unsigned long long>(in_bytes),
                             static_cast<unsigned long long>(soff), static_cast<unsigned long long>(src->vk_buf.size));
                }
                return;
            }
            const VkPipeline pipe = bcn::pipeline(bk);
            // Private, not zeroed (the shader writes every byte). zero_from != 0 keeps a host mapping (new_mtl_buffer);
            // on the phones this path is for (Mali) that memory type is device-local as well.
            MlrMTLBuffer* dec = pipe != VK_NULL_HANDLE ? new_mtl_buffer(dst->device, out_bytes, 0x20, out_bytes)
                                                       : nullptr;
            if (!dec || dec->vk_buf.buffer == VK_NULL_HANDLE || dec->vk_buf.device_address == 0) {
                if (dec) objc::release_object(dec);
                bcn::g_stat_skipped.fetch_add(1, std::memory_order_relaxed);
                return;  // pipeline failure logged; a failed allocation is logged by new_mtl_buffer
            }
            job.dst_addr = dec->vk_buf.device_address;
            {
                RecOrExclusive cmd_lock(be->cmd_buf, blit_needs_exclusive(dst), kExBlitUpload);
                flush_compute_writes_locked(be->cmd_buf);  // closes an open upload run, flushes deferred work
                bcn::record(be->cmd_buf->cmd, pipe, job);
                adopt_cb_transient(be->cmd_buf, dec, /*returned_to_game=*/false);  // freed once the buffer completed
            }
            bcn::note("blit", bk, job, in_bytes, out_bytes,
                      bcn::g_stat_blits.fetch_add(1, std::memory_order_relaxed) + 1);
            src = dec;
            soff = 0;
            sbpr = job.dst_row;
            sbpi = job.dst_slice;
        }
        auto blk = vk_format_block_info(dst->vk_img.format);
        const VkImageAspectFlags copy_aspect = buffer_copy_aspect(dst->vk_img.format, options);
        if (copy_aspect == VK_IMAGE_ASPECT_STENCIL_BIT) blk.bytes = 1;
        uint64_t packed_bpr = blk.row_bytes(ssize.width);

        VkBufferImageCopy bic{};
        bic.bufferOffset = soff;
        if (sbpr >= packed_bpr && (sbpr % blk.bytes) == 0) {
            bic.bufferRowLength = static_cast<uint32_t>((sbpr / blk.bytes) * blk.width);
        }
        const bool is_3d_img = dst->vk_img.depth > 1;
        const uint32_t depth_n = is_3d_img ? static_cast<uint32_t>(std::max<uint64_t>(1, ssize.depth)) : 1u;
        if (depth_n > 1 && sbpr > 0 && sbpi > 0 && (sbpi % sbpr) == 0) {
            bic.bufferImageHeight = static_cast<uint32_t>((sbpi / sbpr) * blk.height);
        }
        // A texture whose upload sources the engine rewrote while the copy was pending (staging_check::want_snapshot):
        // the copy reads the bytes as they are now, from a buffer of this command buffer's own.
        MlrMTLBuffer* snap = nullptr;
        if (!bc_decoded && src->vk_buf.mapped && staging_check::snapshot_wanted(dst->vk_img.image)) {
            const uint64_t rows = blk.down(ssize.height);
            const uint64_t row_pitch = sbpr >= packed_bpr ? sbpr : packed_bpr;
            uint64_t len = row_pitch * (rows - 1) + packed_bpr;
            if (depth_n > 1) len += (sbpi >= row_pitch * rows ? sbpi : row_pitch * rows) * (depth_n - 1);
            if (soff + len <= src->vk_buf.size && len <= staging_check::kMaxBytes) {
                snap = new_mtl_buffer(dst->device, len, 0, len, /*for_game=*/false);  // Shared, not zeroed (all of it is written)
                if (snap && snap->vk_buf.mapped && snap->vk_buf.buffer != VK_NULL_HANDLE) {
                    std::memcpy(snap->vk_buf.mapped, static_cast<const uint8_t*>(src->vk_buf.mapped) + soff,
                                static_cast<size_t>(len));
                    src = snap;
                    soff = 0;
                    bic.bufferOffset = 0;
                    staging_check::g_stat_snap.fetch_add(1, std::memory_order_relaxed);
                    staging_check::g_stat_snap_bytes.fetch_add(len, std::memory_order_relaxed);
                } else if (snap) {
                    objc::release_object(snap);
                    snap = nullptr;
                }
            }
        }
        // Level and slice are relative to `dst`, which may be a view (until 0.1.184 they addressed its parent image).
        if (dst->view_base_mip || dst->view_base_layer) {
            g_stat_tex_copy[kTcUploadViews].fetch_add(1, std::memory_order_relaxed);
        }
        // Virtual-texture check (0.1.78, texture spots in Stray / Lies of P): UE's physical tile pools have sides that
        // are a multiple of a tile with its border (128 + 2 x 4 = 136, 128 + 2 x 2 = 132). The first tile copies into
        // such a texture at a non-zero origin, with the whole region, say whether tiles land where the engine puts them.
        {
            const auto vt_side = [](uint64_t s) { return s >= 132 && (s % 136 == 0 || s % 132 == 0); };
            if (vt_side(dst->vk_img.width) && vt_side(dst->vk_img.height) && (dorig.x || dorig.y)) {
                static std::atomic<uint32_t> s_vt_logs{0};
                if (s_vt_logs.fetch_add(1, std::memory_order_relaxed) < 20) {
                    MLR_LOGI(kTag, "VT tile upload: id=0x%llx %ux%u fmt %d (MTL %llu) level %llu slice %llu <- buffer +%llu "
                             "bpr %llu bpi %llu, region %llux%llux%llu at %llu,%llu,%llu | block %ux%u %u B, rowLength %u "
                             "imageHeight %u%s",
                             static_cast<unsigned long long>(dst->gpu_id), dst->vk_img.width, dst->vk_img.height,
                             static_cast<int>(dst->vk_img.format), static_cast<unsigned long long>(dst->mtl_pixel_format),
                             static_cast<unsigned long long>(dlevel), static_cast<unsigned long long>(dslice),
                             static_cast<unsigned long long>(soff), static_cast<unsigned long long>(sbpr),
                             static_cast<unsigned long long>(sbpi), static_cast<unsigned long long>(ssize.width),
                             static_cast<unsigned long long>(ssize.height), static_cast<unsigned long long>(ssize.depth),
                             static_cast<unsigned long long>(dorig.x), static_cast<unsigned long long>(dorig.y),
                             static_cast<unsigned long long>(dorig.z), blk.width, blk.height, blk.bytes, bic.bufferRowLength,
                             bic.bufferImageHeight, bc_decoded ? " (BC decoded)" : "");
                }
            }
        }
        bic.imageSubresource = {copy_aspect, dst->view_base_mip + static_cast<uint32_t>(dlevel),
                                is_3d_img ? 0u : dst->view_base_layer + static_cast<uint32_t>(dslice), 1};
        g_stat_tex_copy[bic.imageSubresource.mipLevel ? kTcUploadMipN : kTcUploadMip0].fetch_add(
            1, std::memory_order_relaxed);
        tex_hist::note(dst->vk_img.image, bic.imageSubresource.mipLevel, tex_hist::kBuffer);
        bic.imageOffset = {static_cast<int32_t>(dorig.x), static_cast<int32_t>(dorig.y),
                           is_3d_img ? static_cast<int32_t>(dorig.z) : 0};
        bic.imageExtent = {static_cast<uint32_t>(ssize.width), static_cast<uint32_t>(ssize.height), depth_n};

        {
            // Recording mode unless dst is a swapchain image (blit_needs_exclusive).
            RecOrExclusive cmd_lock(be->cmd_buf, blit_needs_exclusive(dst), kExBlitUpload);
            MlrMTLCommandBuffer* cb = be->cmd_buf;
            if (dst->is_swapchain_image && !cb_uses_swapchain_locked(cb, dst)) return;  // its swapchain is gone
            g_stat_uploads.fetch_add(1, std::memory_order_relaxed);
            if (cb->last_upload_image == dst->vk_img.image) {
                g_stat_uploads_same_image.fetch_add(1, std::memory_order_relaxed);
            }
            cb->last_upload_image = dst->vk_img.image;
            // The engine uploads a texture as a series of copies (one per mip level / slice). The series shares one
            // transition into TRANSFER_DST and one back (upload_run_close_locked) as long as its copies write
            // disjoint regions and nothing else is waiting to be flushed (the source may come from a deferred
            // buffer copy or a dispatch).
            const MlrMTLCommandBuffer::UploadBox box{
                bic.imageSubresource.mipLevel, bic.imageSubresource.baseArrayLayer,
                bic.imageOffset.x, bic.imageOffset.y, bic.imageOffset.z,
                bic.imageOffset.x + static_cast<int32_t>(bic.imageExtent.width),
                bic.imageOffset.y + static_cast<int32_t>(bic.imageExtent.height),
                bic.imageOffset.z + static_cast<int32_t>(bic.imageExtent.depth)};
            constexpr uint8_t kBoxes = static_cast<uint8_t>(MlrMTLCommandBuffer::kUploadBoxes);
            MlrMTLCommandBuffer::UploadBox* const boxes = cb->parts.get().upload_boxes;
            bool joins = cb->upload_image == dst->vk_img.image && !cb->compute_finish_pending && !cb->xfer_pending &&
                         cb->upload_n < kBoxes;
            for (uint8_t i = 0; joins && i < cb->upload_n; ++i) {
                const auto& b = boxes[i];
                if (b.mip == box.mip && b.layer == box.layer && box.x0 < b.x1 && b.x0 < box.x1 && box.y0 < b.y1 &&
                    b.y0 < box.y1 && box.z0 < b.z1 && b.z0 < box.z1) {
                    joins = false;  // writes over an earlier copy of the run: keep them ordered
                }
            }
            if (!joins) {
                flush_compute_writes_locked(cb);  // closes the previous run; flushes deferred dispatches / buffer copies
                cb->upload_aspect = vk_attachment_aspect(dst->vk_img.format);
                cmd_transition_image(cb->cmd, dst->vk_img.image, cb->upload_aspect, dst->vk_img.mip_levels,
                                     dst->vk_img.array_layers, layout_now(dst->vk_img),
                                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                g_stat_layout_site[kLaySiteUpload].fetch_add(1, std::memory_order_relaxed);
                cb->upload_image = dst->vk_img.image;
                cb->upload_home = tex_home_layout(dst);
                cb->upload_mips = dst->vk_img.mip_levels;
                cb->upload_layers = dst->vk_img.array_layers;
                cb->upload_n = 0;
                // What the image is in once this command buffer has run (the run is always closed inside it).
                set_layout(dst->vk_img, cb->upload_home);
            }
            boxes[cb->upload_n++] = box;
            vkCmdCopyBufferToImage(cb->cmd, src->vk_buf.buffer, dst->vk_img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                   1, &bic);
            trace_copy(cb, CopyKind::kUpload, bic.imageExtent.width, bic.imageExtent.height, dst->vk_img.width,
                       dst->vk_img.height, static_cast<int>(dst->vk_img.format));
            keep_for_cb(cb, game_src);
            if (snap) adopt_cb_transient(cb, snap, /*returned_to_game=*/false);  // freed once the buffer completed
            if (cube_trace::on(dst)) {
                cube_trace::cover(reinterpret_cast<const void*>(dst->vk_img.image), bic.imageSubresource.baseArrayLayer,
                                  bic.imageSubresource.mipLevel);
            }
            if (!bc_decoded) {
                // Bytes the copy reads: the last row (and image) only up to its packed size.
                const uint64_t rows = blk.down(ssize.height);
                const uint64_t row_pitch = sbpr >= packed_bpr ? sbpr : packed_bpr;
                uint64_t len = row_pitch * (rows - 1) + packed_bpr;
                if (depth_n > 1) len += (sbpi >= row_pitch * rows ? sbpi : row_pitch * rows) * (depth_n - 1);
                staging_check::note(cb, src, soff, len, dst, bic.imageSubresource.mipLevel,
                                    bic.imageSubresource.baseArrayLayer, static_cast<uint32_t>(ssize.width),
                                    static_cast<uint32_t>(ssize.height));
            }
        }
        log_video_sized_upload("blit copyFromBuffer->Tex", dst, ssize.width, ssize.height,
                               src->vk_buf.mapped && soff < src->vk_buf.size
                                   ? static_cast<const uint8_t*>(src->vk_buf.mapped) + soff : nullptr,
                               sbpr, src->vk_buf.size > soff ? src->vk_buf.size - soff : 0);

        uint64_t uc = g_upload_log_count.fetch_add(1, std::memory_order_relaxed) + 1;
        if (uc <= 5) {
            MLR_LOGI(kTag, "Upload #%llu: blit copyFromBuffer->Tex %llux%llu mip=%llu slice=%llu",
                     static_cast<unsigned long long>(uc),
                     static_cast<unsigned long long>(ssize.width),
                     static_cast<unsigned long long>(ssize.height),
                     static_cast<unsigned long long>(dlevel),
                     static_cast<unsigned long long>(dslice));
        }
    };
    objc::register_method(ExtraMetalTypes::cls_blit_enc(), "copyFromBuffer:sourceOffset:sourceBytesPerRow:sourceBytesPerImage:sourceSize:toTexture:destinationSlice:destinationLevel:destinationOrigin:",
        ::machlator::x86::host_fn(+[](ExtraMetalTypes::BlitEncoder* be, objc::SEL, MlrMTLBuffer* s, uint64_t soff, uint64_t sbpr, uint64_t sbpi, MTLSize ssz, MlrMTLTexture* dst, uint64_t dsl, uint64_t dlvl, MTLOrigin dorig) {
            blit_buf_to_tex(be, s, soff, sbpr, sbpi, ssz, dst, dsl, dlvl, dorig, 0);
        }));
    objc::register_method(ExtraMetalTypes::cls_blit_enc(), "copyFromBuffer:sourceOffset:sourceBytesPerRow:sourceBytesPerImage:sourceSize:toTexture:destinationSlice:destinationLevel:destinationOrigin:options:",
        ::machlator::x86::host_fn(+[](ExtraMetalTypes::BlitEncoder* be, objc::SEL, MlrMTLBuffer* s, uint64_t soff, uint64_t sbpr, uint64_t sbpi, MTLSize ssz, MlrMTLTexture* dst, uint64_t dsl, uint64_t dlvl, MTLOrigin dorig, uint64_t opts) {
            blit_buf_to_tex(be, s, soff, sbpr, sbpi, ssz, dst, dsl, dlvl, dorig, opts);
        }));
    // Texture -> buffer readback (GPU copy in command order; the CPU reads the buffer after completion).
    static auto blit_tex_to_buf = +[](
        ExtraMetalTypes::BlitEncoder* be, MlrMTLTexture* src, uint64_t sslice, uint64_t slevel, MTLOrigin sorig,
        MTLSize ssize, MlrMTLBuffer* dst, uint64_t doff, uint64_t dbpr, uint64_t dbpi, uint64_t options) {
        if (be) note_other_work(be->cmd_buf);
        if (src && src->tbuf_vk != VK_NULL_HANDLE && dst) {
            const uint64_t bpp = src->tbuf_bpp ? src->tbuf_bpp : 1;
            tbuf_copy(be, "copyFromTexBuf->Buffer", src->tbuf_vk, src->tbuf_vk_off + sorig.x * bpp,
                      src->tbuf_vk_off + src->tbuf_bytes, dst->vk_buf.buffer, doff, dst->vk_buf.size,
                      ssize.width * bpp);
            return;
        }
        if (bcn::refuse_readback(src, "blit copyFromTexture:toBuffer:")) return;  // decoded BC texture (logged)
        if (!be || !be->cmd_buf || be->cmd_buf->cmd == VK_NULL_HANDLE || !src || src->vk_img.image == VK_NULL_HANDLE ||
            !dst || dst->vk_buf.buffer == VK_NULL_HANDLE || ssize.width == 0 || ssize.height == 0) {
            static std::atomic<uint32_t> s_warn{0};
            if (s_warn.fetch_add(1, std::memory_order_relaxed) < 5) {
                MLR_LOGW(kTag, "blit copyFromTexture:toBuffer: skipped (src=%p img=%d dst=%p size=%llux%llu)",
                         static_cast<void*>(src), src && src->vk_img.image != VK_NULL_HANDLE ? 1 : 0,
                         static_cast<void*>(dst), static_cast<unsigned long long>(ssize.width),
                         static_cast<unsigned long long>(ssize.height));
            }
            return;
        }
        if (!tex_level_there(src, slevel)) {  // a level the image goes without (texture_mip_skip): nothing to read
            g_stat_tex_cap_holes.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        // 1x1 readbacks too: UE4 reads each capture's average brightness back from a 1x1 2D target
        // (ComputeSingleAverageBrightnessFromCubemap), and that number scales the whole capture. Not the last level of a
        // larger texture: No Man's Sky reads each texture it bakes back level by level (747 lines in 25 s, 0.5.15).
        if ((cube_trace::on(src) || (src->vk_img.width == 1 && src->vk_img.height == 1)) &&
            cube_trace::take_for(reinterpret_cast<const void*>(src->vk_img.image), cube_trace::kReadback,
                                 cube_trace::kReadbacksPerImage)) {
            be->cmd_buf->cube_traced.store(true, std::memory_order_relaxed);
            const uint32_t layer = cube_trace::layer_of(src, sslice);
            MLR_LOGI(kTag, "CubeTrace readback cb=%p id=0x%llx img=%p level %u layer %u (cube %u face %u) %llux%llu at "
                     "%llu,%llu -> buffer %p +%llu", static_cast<void*>(be->cmd_buf),
                     static_cast<unsigned long long>(src->gpu_id), reinterpret_cast<void*>(src->vk_img.image),
                     cube_trace::level_of(src, slevel), layer, layer / 6, layer % 6,
                     static_cast<unsigned long long>(ssize.width), static_cast<unsigned long long>(ssize.height),
                     static_cast<unsigned long long>(sorig.x), static_cast<unsigned long long>(sorig.y),
                     static_cast<void*>(dst), static_cast<unsigned long long>(doff));
        }
        const VkFormat fmt = src->vk_img.format;
        auto blk = vk_format_block_info(fmt);
        const VkImageAspectFlags aspect = buffer_copy_aspect(fmt, options);
        // Each kind of readback once (format, size, level, region, pitch, options): what a game reads back to the CPU
        // every frame, such as a depth it culls with (Death Stranding: 12 readbacks a frame, terrain blinking, 0.4.28).
        dst->rb_fmt = static_cast<uint32_t>(fmt);
        dst->rb_w = static_cast<uint32_t>(ssize.width);
        dst->rb_h = static_cast<uint32_t>(ssize.height);
        dst->rb_level = static_cast<uint32_t>(slevel);
        static std::atomic<uint32_t> s_kinds{0};
        if (s_kinds.load(std::memory_order_relaxed) < 40) {
            char key[192];
            std::snprintf(key, sizeof(key), "t2b:%d:%ux%u:%llu:%llu,%llu:%llux%llu:%llu:%llu", static_cast<int>(fmt), src->vk_img.width,
                          src->vk_img.height, static_cast<unsigned long long>(slevel), static_cast<unsigned long long>(sorig.x),
                          static_cast<unsigned long long>(sorig.y), static_cast<unsigned long long>(ssize.width),
                          static_cast<unsigned long long>(ssize.height), static_cast<unsigned long long>(dbpr),
                          static_cast<unsigned long long>(options));
            if (log_first_time(key)) {
                s_kinds.fetch_add(1, std::memory_order_relaxed);
                MLR_LOGI(kTag, "Readback kind: texture id=0x%llx VkFormat %d %ux%u level %llu slice %llu region %llu,%llu %llux%llux%llu "
                         "-> buffer %p (%llu bytes, options 0x%llx) +%llu, %llu bytes/row, %llu bytes/image, options %llu, aspect 0x%x",
                         static_cast<unsigned long long>(src->gpu_id), static_cast<int>(fmt), src->vk_img.width, src->vk_img.height,
                         static_cast<unsigned long long>(slevel), static_cast<unsigned long long>(sslice),
                         static_cast<unsigned long long>(sorig.x), static_cast<unsigned long long>(sorig.y),
                         static_cast<unsigned long long>(ssize.width), static_cast<unsigned long long>(ssize.height),
                         static_cast<unsigned long long>(ssize.depth), static_cast<void*>(dst),
                         static_cast<unsigned long long>(dst->vk_buf.size), static_cast<unsigned long long>(dst->options),
                         static_cast<unsigned long long>(doff), static_cast<unsigned long long>(dbpr),
                         static_cast<unsigned long long>(dbpi), static_cast<unsigned long long>(options), static_cast<unsigned>(aspect));
            }
        }
        if (aspect == VK_IMAGE_ASPECT_STENCIL_BIT) blk.bytes = 1;
        const uint64_t packed_bpr = blk.row_bytes(ssize.width);
        const bool is_3d_img = src->vk_img.depth > 1;
        const uint32_t depth_n = is_3d_img ? static_cast<uint32_t>(std::max<uint64_t>(1, ssize.depth)) : 1u;
        const uint64_t rows = blk.down(ssize.height);
        const uint64_t bpr = dbpr ? dbpr : packed_bpr;
        const uint64_t need = doff + bpr * (rows - 1) + packed_bpr +
                              (depth_n > 1 ? (dbpi ? dbpi : bpr * rows) * (depth_n - 1) : 0);
        if (need > dst->vk_buf.size) {
            MLR_LOGW(kTag, "blit copyFromTexture:toBuffer: destination too small (%llu > %llu), skipped "
                     "(tex %ux%u VkFormat %d, region %llux%llux%u at %llu,%llu, doff=%llu bpr=%llu bpi=%llu)",
                     static_cast<unsigned long long>(need), static_cast<unsigned long long>(dst->vk_buf.size),
                     src->vk_img.width, src->vk_img.height, static_cast<int>(fmt),
                     static_cast<unsigned long long>(ssize.width), static_cast<unsigned long long>(ssize.height), depth_n,
                     static_cast<unsigned long long>(sorig.x), static_cast<unsigned long long>(sorig.y),
                     static_cast<unsigned long long>(doff), static_cast<unsigned long long>(dbpr),
                     static_cast<unsigned long long>(dbpi));
            return;
        }
        VkBufferImageCopy bic{};
        bic.bufferOffset = doff;
        if (dbpr >= packed_bpr && (dbpr % blk.bytes) == 0) {
            bic.bufferRowLength = static_cast<uint32_t>((dbpr / blk.bytes) * blk.width);
        }
        if (depth_n > 1 && dbpr > 0 && dbpi > 0 && (dbpi % dbpr) == 0) {
            bic.bufferImageHeight = static_cast<uint32_t>((dbpi / dbpr) * blk.height);
        }
        const uint32_t mip = src->view_base_mip + static_cast<uint32_t>(slevel);
        const uint32_t layer = src->view_base_layer + static_cast<uint32_t>(sslice);
        bic.imageSubresource = {aspect, mip, is_3d_img ? 0u : layer, 1};
        bic.imageOffset = {static_cast<int32_t>(sorig.x), static_cast<int32_t>(sorig.y),
                           is_3d_img ? static_cast<int32_t>(sorig.z) : 0};
        bic.imageExtent = {static_cast<uint32_t>(ssize.width), static_cast<uint32_t>(ssize.height), depth_n};
        VkImageAspectFlags bar_aspect = aspect;
        if (fmt == VK_FORMAT_D24_UNORM_S8_UINT || fmt == VK_FORMAT_D32_SFLOAT_S8_UINT) {
            bar_aspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
        }
        heapmem::back_blit_dst(dst->vk_buf, doff, need - doff);
        // Recording mode unless src is a swapchain image (blit_needs_exclusive).
        RecOrExclusive cmd_lock(be->cmd_buf, blit_needs_exclusive(src), kExBlitReadback);
        if (src->is_swapchain_image && !cb_uses_swapchain_locked(be->cmd_buf, src)) return;  // its swapchain is gone
        const VkImageLayout back = tex_home_layout(src);
        VkCommandBuffer cmd = be->cmd_buf->cmd;
        // Noted, and recorded with the ones that follow (readback_run_close_locked). By itself: a copy out of the screen's
        // image, whose layout is not that of every command buffer.
        const bool alone = src->is_swapchain_image;
        if (!alone) {
            MlrMTLCommandBuffer* cb = be->cmd_buf;
            uint64_t begin = 0, end = 0;
            xfer_range(dst->vk_buf, doff, need - doff, begin, end);
            if (cb->readback_open() && !cb->readback->takes(begin, end)) readback_run_close_locked(cb);
            if (cb->readback_open()) {
                hot_add(kHotXferBarriersSkipped);
            } else {
                flush_compute_writes_locked(cb);  // deferred dispatches and buffer copies: ordered like before
                if (!cb->readback) cb->readback = new ReadbackRun<VkBufferImageCopy>;
            }
            cb->readback->add({reinterpret_cast<uint64_t>(src->vk_img.image), bar_aspect, src->vk_img.mip_levels,
                               src->vk_img.array_layers, static_cast<int32_t>(layout_now(src->vk_img)), static_cast<int32_t>(back)},
                              reinterpret_cast<uint64_t>(dst->vk_buf.buffer), begin, end, bic);
        } else {
            g_stat_layout_site[kLaySiteReadback].fetch_add(2, std::memory_order_relaxed);
            flush_compute_writes_locked(be->cmd_buf);
            transfer_barrier_in(cmd);
            cmd_transition_image(cmd, src->vk_img.image, bar_aspect, src->vk_img.mip_levels, src->vk_img.array_layers,
                                 layout_now(src->vk_img), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            vkCmdCopyImageToBuffer(cmd, src->vk_img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst->vk_buf.buffer, 1, &bic);
        }
        if (ScratchDraws* drawn = be->cmd_buf->scratch.peek()) {
            drawn->copied_out(reinterpret_cast<uint64_t>(src->vk_img.image), mip + (layer << 8),
                              reinterpret_cast<uint64_t>(dst->vk_buf.buffer), doff);
        }
        mirrors::gpu_writes(be->cmd_buf, dst->vk_buf.buffer, doff, need - doff);
        trace_copy(be->cmd_buf, CopyKind::kReadback, bic.imageExtent.width, bic.imageExtent.height);
        keep_for_cb(be->cmd_buf, dst);  // the GPU writes it: its memory must not go to a new buffer meanwhile
        host_read_note_write(be->cmd_buf, dst);  // contents of it before this finishes is counted (0.2.15, log only)
        if (alone) {
            cmd_transition_image(cmd, src->vk_img.image, bar_aspect, src->vk_img.mip_levels, src->vk_img.array_layers,
                                 VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, back);
        }
        set_layout(src->vk_img, back);  // for a noted copy: what every other command buffer finds it in
        if (alone) transfer_barrier_out(cmd);
        static std::atomic<uint32_t> s_log{0};
        if (s_log.fetch_add(1, std::memory_order_relaxed) < 5) {
            MLR_LOGI(kTag, "Readback: copyFromTexture(id=0x%llx %llux%llu at %llu,%llu fmt=%d mip=%u layer=%u) -> buffer+%llu "
                     "bpr %llu bpi %llu", static_cast<unsigned long long>(src->gpu_id),
                     static_cast<unsigned long long>(ssize.width), static_cast<unsigned long long>(ssize.height),
                     static_cast<unsigned long long>(sorig.x), static_cast<unsigned long long>(sorig.y),
                     static_cast<int>(fmt), mip, layer, static_cast<unsigned long long>(doff),
                     static_cast<unsigned long long>(dbpr), static_cast<unsigned long long>(dbpi));
        }
    };
    objc::register_method(ExtraMetalTypes::cls_blit_enc(), "copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toBuffer:destinationOffset:destinationBytesPerRow:destinationBytesPerImage:",
        ::machlator::x86::host_fn(+[](ExtraMetalTypes::BlitEncoder* be, objc::SEL, MlrMTLTexture* s, uint64_t ssl, uint64_t slvl, MTLOrigin so, MTLSize ssz, MlrMTLBuffer* d, uint64_t doff, uint64_t dbpr, uint64_t dbpi) {
            blit_tex_to_buf(be, s, ssl, slvl, so, ssz, d, doff, dbpr, dbpi, 0);
        }));
    objc::register_method(ExtraMetalTypes::cls_blit_enc(), "copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toBuffer:destinationOffset:destinationBytesPerRow:destinationBytesPerImage:options:",
        ::machlator::x86::host_fn(+[](ExtraMetalTypes::BlitEncoder* be, objc::SEL, MlrMTLTexture* s, uint64_t ssl, uint64_t slvl, MTLOrigin so, MTLSize ssz, MlrMTLBuffer* d, uint64_t doff, uint64_t dbpr, uint64_t dbpi, uint64_t opts) {
            blit_tex_to_buf(be, s, ssl, slvl, so, ssz, d, doff, dbpr, dbpi, opts);
        }));
    // Texture -> texture copy, every Metal variant. Levels and slices are relative to each texture: a view starts at
    // view_base_mip / view_base_layer of its image (until 0.1.184 they addressed the parent image). ssz == {0,0,0}:
    // whole surfaces, `level_cnt` levels x `slice_cnt` slices, where Metal requires each source level to be the same
    // size as its destination level and the same pixel format (no scaling). Only the swapchain copy may scale (our
    // swapchain image can differ from the drawable the game describes); a format the copy cannot reinterpret goes
    // through vkCmdBlitImage. Until 0.1.184 a size mismatch made the whole copy one scaled blit of the first level,
    // leaving every other level of the destination unwritten.
    static auto blit_tex_to_tex = +[](
        ExtraMetalTypes::BlitEncoder* be, size_t kind,
        MlrMTLTexture* src, uint64_t sslice, uint64_t slevel, MTLOrigin sorig, MTLSize ssz,
        MlrMTLTexture* dst, uint64_t dslice, uint64_t dlevel, MTLOrigin dorig,
        uint64_t slice_cnt, uint64_t level_cnt) {
        static constexpr const char* kKindName[] = {"region", "surfaces", "whole"};
        g_stat_tex_copy[kind].fetch_add(1, std::memory_order_relaxed);
        if (src) {
            // The area of one level and slice of this copy: the given region, else the source level's own size.
            const uint64_t cw = ssz.width ? ssz.width : std::max<uint64_t>(1, static_cast<uint64_t>(src->width) >> slevel);
            const uint64_t ch = ssz.height ? ssz.height : std::max<uint64_t>(1, static_cast<uint64_t>(src->height) >> slevel);
            const uint64_t px = cw * ch;
            g_stat_tex_copy_px.fetch_add(px, std::memory_order_relaxed);
            g_stat_tex_copy_area[px < 16384 ? 0 : (px < 147456 ? 1 : (px < 460800 ? 2 : 3))].fetch_add(1, std::memory_order_relaxed);
        }
        if (src && dst && src->tbuf_vk != VK_NULL_HANDLE && dst->tbuf_vk != VK_NULL_HANDLE) {
            const uint64_t bpp = src->tbuf_bpp ? src->tbuf_bpp : 1;
            const uint64_t elems = ssz.width ? ssz.width : std::min(src->width, dst->width);
            tbuf_copy(be, "copyFromTexBuf->TexBuf", src->tbuf_vk, src->tbuf_vk_off + sorig.x * bpp,
                      src->tbuf_vk_off + src->tbuf_bytes, dst->tbuf_vk, dst->tbuf_vk_off + dorig.x * bpp,
                      dst->tbuf_vk_off + dst->tbuf_bytes, elems * bpp);
            return;
        }
        if (!be || !be->cmd_buf || be->cmd_buf->cmd == VK_NULL_HANDLE ||
            !src || src->vk_img.image == VK_NULL_HANDLE ||
            !dst || dst->vk_img.image == VK_NULL_HANDLE) {
            g_stat_tex_copy[kTcSkipped].fetch_add(1, std::memory_order_relaxed);
            static std::atomic<uint32_t> s_warn{0};
            if ((src || dst) && s_warn.fetch_add(1, std::memory_order_relaxed) < 5) {
                MLR_LOGW(kTag, "blit copyFromTexture (%s) skipped (src img=%d tbuf=%d, dst img=%d tbuf=%d)", kKindName[kind],
                         src && src->vk_img.image != VK_NULL_HANDLE ? 1 : 0, src && src->tbuf_vk ? 1 : 0,
                         dst && dst->vk_img.image != VK_NULL_HANDLE ? 1 : 0, dst && dst->tbuf_vk ? 1 : 0);
            }
            return;
        }
        if (dst->is_swapchain_image || dst->fg_drawable || tex_cpu_shadow_wanted(dst)) {
            note_other_work(be->cmd_buf);
        } else {
            be->cmd_buf->tex_copies.fetch_add(1, std::memory_order_relaxed);
            be->cmd_buf->chunk_work.store(true, std::memory_order_relaxed);
        }
        if (src->mip_skip || dst->mip_skip) {
            // Levels one of the two images goes without (texture_mip_skip). With the same limit for both, a level is in
            // both or in neither; one that only the destination has stays as it was (counted, the first ones logged).
            const uint64_t n = std::max<uint64_t>(1, level_cnt);
            const uint64_t sdrop = src->mip_skip > slevel ? src->mip_skip - slevel : 0;
            const uint64_t ddrop = dst->mip_skip > dlevel ? dst->mip_skip - dlevel : 0;
            const uint64_t drop = std::min(n, std::max(sdrop, ddrop));
            if (drop) g_stat_tex_cap_copies.fetch_add(drop, std::memory_order_relaxed);
            if (sdrop > ddrop && ddrop < n) {
                const uint64_t h = g_stat_tex_cap_holes.fetch_add(1, std::memory_order_relaxed) + 1;
                if (h <= 12) {
                    MLR_LOGW(kTag, "Texture size limit: copy of level %llu of %s %llux%llu (%llu levels) into level %llu of "
                             "%s %llux%llu (%llu levels): the source goes without it, the destination does not",
                             static_cast<unsigned long long>(slevel), mtl_pixel_format_name(src->mtl_pixel_format),
                             static_cast<unsigned long long>(src->width), static_cast<unsigned long long>(src->height),
                             static_cast<unsigned long long>(src->mipmap_level_count),
                             static_cast<unsigned long long>(dlevel), mtl_pixel_format_name(dst->mtl_pixel_format),
                             static_cast<unsigned long long>(dst->width), static_cast<unsigned long long>(dst->height),
                             static_cast<unsigned long long>(dst->mipmap_level_count));
                }
            }
            if (drop >= n) return;
            slevel += drop - src->mip_skip;
            dlevel += drop - dst->mip_skip;
            level_cnt = n - drop;
        }
        // Frame generation: which frame the drawable holds (also when copied into through a view of its image).
        if (dst->fg_drawable) {
            fsr_note_drawable_write(dst);
        } else {
            fsr_note_image_write(dst);
        }
        fsr_note_copy_write(dst);
        auto& si = src->vk_img;
        auto& di = dst->vk_img;
        const bool s3d = si.depth > 1, d3d = di.depth > 1;
        const bool whole = ssz.width == 0 && ssz.height == 0 && ssz.depth == 0;
        const uint32_t smip = src->view_base_mip + static_cast<uint32_t>(slevel);
        const uint32_t dmip = dst->view_base_mip + static_cast<uint32_t>(dlevel);
        const uint32_t slayer = s3d ? 0u : src->view_base_layer + static_cast<uint32_t>(sslice);
        const uint32_t dlayer = d3d ? 0u : dst->view_base_layer + static_cast<uint32_t>(dslice);
        uint32_t lcnt = whole ? std::max<uint32_t>(1u, static_cast<uint32_t>(level_cnt)) : 1u;
        uint32_t scnt = (s3d || d3d) ? 1u : std::max<uint32_t>(1u, static_cast<uint32_t>(slice_cnt));
        const bool views = src->view_base_mip || src->view_base_layer || dst->view_base_mip || dst->view_base_layer;
        if (views) g_stat_tex_copy[kTcViews].fetch_add(1, std::memory_order_relaxed);
        if (kind != kTcWhole && smip != dmip) g_stat_tex_copy[kTcLevelPairs].fetch_add(1, std::memory_order_relaxed);
        if (cube_trace::on(dst)) {
            for (uint32_t m = 0; m < lcnt; ++m) {
                cube_trace::cover(reinterpret_cast<const void*>(di.image), dlayer, dmip + m, scnt);
            }
        }
        if ((cube_trace::on(src) || cube_trace::on(dst)) &&
            cube_trace::take_for(reinterpret_cast<const void*>(cube_trace::on(dst) ? di.image : si.image),
                                 cube_trace::kWrite, cube_trace::kWritesPerImage)) {
            be->cmd_buf->cube_traced.store(true, std::memory_order_relaxed);
            MLR_LOGI(kTag, "CubeTrace copy cb=%p %s: src id=0x%llx img=%p fmt=%d level %u layer %u -> dst id=0x%llx img=%p "
                     "fmt=%d level %u layer %u (cube %u face %u) | %u levels x %u layers, %llux%llu at %llu,%llu",
                     static_cast<void*>(be->cmd_buf), kKindName[kind], static_cast<unsigned long long>(src->gpu_id),
                     reinterpret_cast<void*>(si.image), static_cast<int>(si.format), smip, slayer,
                     static_cast<unsigned long long>(dst->gpu_id), reinterpret_cast<void*>(di.image),
                     static_cast<int>(di.format), dmip, dlayer, dlayer / 6, dlayer % 6, lcnt, scnt,
                     static_cast<unsigned long long>(ssz.width), static_cast<unsigned long long>(ssz.height),
                     static_cast<unsigned long long>(dorig.x), static_cast<unsigned long long>(dorig.y));
        }

        // One line with everything about a copy (the first ones of each unusual kind, and every problem up to a cap).
        auto describe = [&](const char* what, bool warn) {
            char line[512];
            std::snprintf(line, sizeof(line),
                     "CopyTex %s (%s): src id=0x%llx fmt=%d %ux%ux%u mips=%u layers=%u view@%u/%u level %llu slice %llu "
                     "-> dst id=0x%llx fmt=%d %ux%ux%u mips=%u layers=%u view@%u/%u level %llu slice %llu | %u levels x %u "
                     "slices, size %llux%llux%llu",
                     what, kKindName[kind], static_cast<unsigned long long>(src->gpu_id), static_cast<int>(si.format),
                     si.width, si.height, si.depth, si.mip_levels, si.array_layers, src->view_base_mip, src->view_base_layer,
                     static_cast<unsigned long long>(slevel), static_cast<unsigned long long>(sslice),
                     static_cast<unsigned long long>(dst->gpu_id), static_cast<int>(di.format), di.width, di.height, di.depth,
                     di.mip_levels, di.array_layers, dst->view_base_mip, dst->view_base_layer,
                     static_cast<unsigned long long>(dlevel), static_cast<unsigned long long>(dslice), lcnt, scnt,
                     static_cast<unsigned long long>(ssz.width), static_cast<unsigned long long>(ssz.height),
                     static_cast<unsigned long long>(ssz.depth));
            if (warn) {
                MLR_LOGW(kTag, "%s", line);
            } else {
                MLR_LOGI(kTag, "%s", line);
            }
        };
        static std::atomic<uint32_t> s_problems{0}, s_notes{0};
        auto problem = [&](const char* what) {
            if (s_problems.fetch_add(1, std::memory_order_relaxed) < 40) describe(what, true);
        };
        if ((views || lcnt > 1) && s_notes.fetch_add(1, std::memory_order_relaxed) < 12) {
            describe(views ? "with a view" : "of several levels", false);
        }
        // Virtual-texture tiles (0.1.79): UE4 copies a tile from its staging texture into the tile pool (sides a
        // multiple of 136 / 132) with this call when texture.usage reports PixelFormatView, and through a buffer
        // otherwise ("VT tile upload" lines). First 12 such copies, then at powers of two, with the formats.
        {
            const auto vt_side = [](uint32_t s) { return s >= 132 && (s % 136 == 0 || s % 132 == 0); };
            if (!whole && vt_side(di.width) && vt_side(di.height) && (dorig.x || dorig.y)) {
                static std::atomic<uint32_t> s_vt{0};
                const uint32_t n = s_vt.fetch_add(1, std::memory_order_relaxed) + 1;
                if (n <= 12 || (n & (n - 1)) == 0) {
                    MLR_LOGI(kTag, "VT tile copy #%u: src id=0x%llx %ux%u image fmt %d (MTL %llu = VkFormat %d) %llux%llu "
                             "at %llu,%llu -> pool id=0x%llx %ux%u fmt %d (MTL %llu) at %llu,%llu level %llu slice %llu", n,
                             static_cast<unsigned long long>(src->gpu_id), si.width, si.height,
                             static_cast<int>(si.format), static_cast<unsigned long long>(src->mtl_pixel_format),
                             static_cast<int>(mtl_pixel_format_to_vk(src->mtl_pixel_format)),
                             static_cast<unsigned long long>(ssz.width), static_cast<unsigned long long>(ssz.height),
                             static_cast<unsigned long long>(sorig.x), static_cast<unsigned long long>(sorig.y),
                             static_cast<unsigned long long>(dst->gpu_id), di.width, di.height, static_cast<int>(di.format),
                             static_cast<unsigned long long>(dst->mtl_pixel_format),
                             static_cast<unsigned long long>(dorig.x), static_cast<unsigned long long>(dorig.y),
                             static_cast<unsigned long long>(dlevel), static_cast<unsigned long long>(dslice));
                }
            }
        }

        const uint32_t lfit = (smip < si.mip_levels && dmip < di.mip_levels)
                                  ? std::min(si.mip_levels - smip, di.mip_levels - dmip) : 0u;
        const uint32_t sfit = (s3d || d3d) ? 1u
                              : (slayer < si.array_layers && dlayer < di.array_layers)
                                  ? std::min(si.array_layers - slayer, di.array_layers - dlayer) : 0u;
        if (lfit < lcnt || sfit < scnt) {
            problem("outside the textures, clamped");
            lcnt = std::min(lcnt, lfit);
            scnt = std::min(scnt, sfit);
            if (!lcnt || !scnt) {
                g_stat_tex_copy[kTcSkipped].fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }

        if (si.samples != di.samples) {  // invalid in Metal too: that is what a resolve is for
            problem("sample counts differ, skipped");
            g_stat_tex_copy[kTcSkipped].fetch_add(1, std::memory_order_relaxed);
            return;
        }
        const auto sblk = vk_format_block_info(si.format), dblk = vk_format_block_info(di.format);
        const bool s_depth = vk_format_is_depth(si.format), d_depth = vk_format_is_depth(di.format);
        // vkCmdCopyImage reinterprets size-compatible formats (Metal copies need the same format anyway).
        const bool blit_ok = !s_depth && !d_depth && si.samples == 1 &&
                             (vk_format_features(si.format) & VK_FORMAT_FEATURE_BLIT_SRC_BIT) &&
                             (vk_format_features(di.format) & VK_FORMAT_FEATURE_BLIT_DST_BIT);
        const bool screen_convert = screen_copy_converts(src, si.format, dst, di.format, blit_ok);
        const bool copy_ok = !screen_convert &&
                             (si.format == di.format || (sblk == dblk && !s_depth && !d_depth));
        const VkImageAspectFlags saspect = vk_attachment_aspect(si.format);
        const VkImageAspectFlags daspect = vk_attachment_aspect(di.format);

        uint64_t ctc = g_copy_tex_log_count.fetch_add(1, std::memory_order_relaxed) + 1;
        if (ctc <= 5 || dst->is_swapchain_image) {
            static std::atomic<uint64_t> swap_ct{0};
            if (!dst->is_swapchain_image || swap_ct.fetch_add(1, std::memory_order_relaxed) < 5) {
                MLR_LOGI(kTag, "CopyTex #%llu: src(%ux%u fmt=%d swap=%d) -> dst(%ux%u fmt=%d swap=%d)",
                         static_cast<unsigned long long>(ctc), si.width, si.height, static_cast<int>(si.format),
                         src->is_swapchain_image ? 1 : 0, di.width, di.height, static_cast<int>(di.format),
                         dst->is_swapchain_image ? 1 : 0);
            }
        }

        // Copies between levels of one image (two views of it, or a texture and its view) keep it in GENERAL.
        const bool same_image = si.image == di.image;
        const VkImageLayout src_xfer = same_image ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        const VkImageLayout dst_xfer = same_image ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        const VkImageLayout src_after = tex_home_layout(src);
        const VkImageLayout dst_after = same_image ? src_after : tex_home_layout(dst);

        // Level 0 / layer 0 of a Shared or Managed texture: the written region also goes to its CPU copy (getBytes:).
        MlrMTLBuffer* const shadow =
            (!same_image && !d3d && dmip == 0 && dlayer == 0 && dst->view_levels == 0) ? tex_cpu_shadow_wanted(dst) : nullptr;
        if (!shadow && dmip == 0 && dlayer == 0) tex_level0_written(dst, 0, 0, "a copy through a view");
        surface_pictures::note(be->cmd_buf, dst);
        // Recording mode unless either texture is a swapchain image (blit_needs_exclusive).
        RecOrExclusive cmd_lock(be->cmd_buf, blit_needs_exclusive(src, dst), kExBlitTexCopy);
        // A drawable whose swapchain went away (while this thread waited for the lock, or earlier): the copy is left out.
        if ((src->is_swapchain_image && !cb_uses_swapchain_locked(be->cmd_buf, src)) ||
            (dst->is_swapchain_image && !cb_uses_swapchain_locked(be->cmd_buf, dst))) {
            return;
        }
        if (dst->is_swapchain_image) {
            // A command buffer field: set under the lock (up to 0.1.214 before taking it).
            be->cmd_buf->swapchain_transitioned = true;
        }
        VkCommandBuffer cmd = be->cmd_buf->cmd;
        g_stat_layout_site[kLaySiteTexCopy].fetch_add(2, std::memory_order_relaxed);
        flush_compute_writes_locked(be->cmd_buf);  // deferred buffer copies: ordered like before
        {
            // Both images to their copy layouts in one barrier, and back in one below: each call of its own makes the
            // GPU finish everything before it (Unity: 1-4 such copies a frame, four calls each until 0.3.74).
            ScopedBarrierBatch both(cmd);
            cmd_transition_image(cmd, si.image, saspect, si.mip_levels, si.array_layers, layout_now(si), src_xfer);
            if (!same_image) {
                cmd_transition_image(cmd, di.image, daspect, di.mip_levels, di.array_layers, layout_now(di), dst_xfer);
            }
        }
        auto lvl = [](uint32_t v, uint32_t m) { return std::max(1u, v >> m); };
        for (uint32_t l = 0; l < lcnt; ++l) {
            const uint32_t sm = smip + l, dm = dmip + l;
            tex_hist::note(di.image, dm, tex_hist::kTexCopy, static_cast<uint32_t>(src->gpu_id), sm, si.image);
            uint32_t sw, sh, sd, dw, dh, dd;
            if (whole) {
                sw = lvl(si.width, sm), sh = lvl(si.height, sm), sd = s3d ? lvl(si.depth, sm) : 1u;
                dw = lvl(di.width, dm), dh = lvl(di.height, dm), dd = d3d ? lvl(di.depth, dm) : 1u;
            } else {
                sw = dw = static_cast<uint32_t>(ssz.width);
                sh = dh = static_cast<uint32_t>(ssz.height);
                sd = dd = (s3d || d3d) ? std::max<uint32_t>(1u, static_cast<uint32_t>(ssz.depth)) : 1u;
            }
            const bool same_size = sw == dw && sh == dh && sd == dd;
            if (copy_ok && (same_size || !dst->is_swapchain_image)) {
                VkImageCopy ic{};
                ic.srcSubresource = {saspect, sm, slayer, scnt};
                ic.srcOffset = {static_cast<int32_t>(sorig.x), static_cast<int32_t>(sorig.y),
                                s3d ? static_cast<int32_t>(sorig.z) : 0};
                ic.dstSubresource = {daspect, dm, dlayer, scnt};
                ic.dstOffset = {static_cast<int32_t>(dorig.x), static_cast<int32_t>(dorig.y),
                                d3d ? static_cast<int32_t>(dorig.z) : 0};
                ic.extent = {std::min(sw, dw), std::min(sh, dh), std::min(sd, dd)};
                if (!same_size) {
                    // Invalid in Metal; copy the overlap, in whole blocks for compressed formats.
                    g_stat_tex_copy[kTcSizeMismatch].fetch_add(1, std::memory_order_relaxed);
                    problem("levels of different size, overlap copied");
                    ic.extent.width -= ic.extent.width % sblk.width;
                    ic.extent.height -= ic.extent.height % sblk.height;
                    if (!ic.extent.width || !ic.extent.height) continue;
                }
                vkCmdCopyImage(cmd, si.image, src_xfer, di.image, dst_xfer, 1, &ic);
                if (d_depth && gfx_no_wait() && !ic.dstOffset.x && !ic.dstOffset.y && ic.extent.width >= lvl(di.width, dm) &&
                    ic.extent.height >= lvl(di.height, dm)) {
                    for (uint32_t k = 0; k < scnt; ++k) {
                        g_pass_history.depth_started(g_present_count.load(std::memory_order_relaxed),
                                                     target_key(di.image, dm, dlayer + k));
                    }
                }
                trace_copy(be->cmd_buf, CopyKind::kTexCopy, ic.extent.width, ic.extent.height, di.width, di.height,
                           static_cast<int>(di.format));
                g_stat_tex_copy[kTcLevels].fetch_add(1, std::memory_order_relaxed);
            } else if (blit_ok) {
                VkImageBlit ib{};
                ib.srcSubresource = {saspect, sm, slayer, scnt};
                ib.srcOffsets[0] = {static_cast<int32_t>(sorig.x), static_cast<int32_t>(sorig.y),
                                    s3d ? static_cast<int32_t>(sorig.z) : 0};
                ib.srcOffsets[1] = {ib.srcOffsets[0].x + static_cast<int32_t>(sw),
                                    ib.srcOffsets[0].y + static_cast<int32_t>(sh),
                                    ib.srcOffsets[0].z + static_cast<int32_t>(sd)};
                ib.dstSubresource = {daspect, dm, dlayer, scnt};
                ib.dstOffsets[0] = {static_cast<int32_t>(dorig.x), static_cast<int32_t>(dorig.y),
                                    d3d ? static_cast<int32_t>(dorig.z) : 0};
                ib.dstOffsets[1] = {ib.dstOffsets[0].x + static_cast<int32_t>(dw),
                                    ib.dstOffsets[0].y + static_cast<int32_t>(dh),
                                    ib.dstOffsets[0].z + static_cast<int32_t>(dd)};
                vkCmdBlitImage(cmd, si.image, src_xfer, di.image, dst_xfer, 1, &ib, VK_FILTER_LINEAR);
                trace_copy(be->cmd_buf, CopyKind::kTexCopy, sw, sh, di.width, di.height, static_cast<int>(di.format));
                g_stat_tex_copy[kTcBlit].fetch_add(1, std::memory_order_relaxed);
                g_stat_tex_copy[kTcLevels].fetch_add(1, std::memory_order_relaxed);
                if (!dst->is_swapchain_image && !screen_convert) problem("formats differ, converted by a blit");
            } else {
                g_stat_tex_copy[kTcSkipped].fetch_add(1, std::memory_order_relaxed);
                problem("formats can be neither copied nor blitted, level skipped");
            }
        }
        VkImageLayout dst_now = dst_xfer;
        if (shadow) {
            const uint32_t W = di.width, H = di.height;
            const uint32_t x0 = whole ? 0u : static_cast<uint32_t>(dorig.x), y0 = whole ? 0u : static_cast<uint32_t>(dorig.y);
            const uint32_t w = whole ? W : static_cast<uint32_t>(std::min<uint64_t>(ssz.width, W > x0 ? W - x0 : 0));
            const uint32_t h = whole ? H : static_cast<uint32_t>(std::min<uint64_t>(ssz.height, H > y0 ? H - y0 : 0));
            if (w && h) {
                cmd_transition_image(cmd, di.image, daspect, di.mip_levels, di.array_layers, dst_xfer,
                                     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                dst_now = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                VkBufferImageCopy rc{};
                rc.bufferOffset = (static_cast<VkDeviceSize>(y0) * W + x0) * dst->cpu_shadow_bpp;
                rc.bufferRowLength = W;
                rc.bufferImageHeight = H;
                rc.imageSubresource = {daspect, 0, 0, 1};
                rc.imageOffset = {static_cast<int32_t>(x0), static_cast<int32_t>(y0), 0};
                rc.imageExtent = {w, h, 1};
                vkCmdCopyImageToBuffer(cmd, di.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, shadow->vk_buf.buffer, 1, &rc);
                VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
                mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
                vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0,
                                     nullptr, 0, nullptr);
                keep_for_cb(be->cmd_buf, shadow);              // alive until the GPU finished the copy
                host_read_note_write(be->cmd_buf, shadow);     // getBytes: waits for this command buffer (0.2.15)
                if (cpu_copy::whole_level(x0, y0, w, h, W, H)) tex_cpu_copy_whole(dst);
                g_stat_cpu_shadow_copies.fetch_add(1, std::memory_order_relaxed);
            }
        }
        {
            ScopedBarrierBatch both(cmd);
            cmd_transition_image(cmd, si.image, saspect, si.mip_levels, si.array_layers, src_xfer, src_after);
            if (!same_image) {
                cmd_transition_image(cmd, di.image, daspect, di.mip_levels, di.array_layers, dst_now, dst_after);
            }
        }
        set_layout(si, src_after);
        set_layout(di, dst_after);
    };
    objc::register_method(ExtraMetalTypes::cls_blit_enc(), "copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toTexture:destinationSlice:destinationLevel:destinationOrigin:",
        ::machlator::x86::host_fn(+[](ExtraMetalTypes::BlitEncoder* be, objc::SEL, MlrMTLTexture* src, uint64_t ssl, uint64_t slvl, MTLOrigin sorig, MTLSize ssz, MlrMTLTexture* dst, uint64_t dsl, uint64_t dlvl, MTLOrigin dorig) {
            if (ssz.width == 0 || ssz.height == 0) return;  // empty region (and {0,0,0} means whole surfaces below)
            blit_tex_to_tex(be, kTcRegion, src, ssl, slvl, sorig, ssz, dst, dsl, dlvl, dorig, 1, 1);
        }));
    objc::register_method(ExtraMetalTypes::cls_blit_enc(), "copyFromTexture:sourceSlice:sourceLevel:toTexture:destinationSlice:destinationLevel:sliceCount:levelCount:",
        ::machlator::x86::host_fn(+[](ExtraMetalTypes::BlitEncoder* be, objc::SEL, MlrMTLTexture* src, uint64_t ssl, uint64_t slvl, MlrMTLTexture* dst, uint64_t dsl, uint64_t dlvl, uint64_t scnt, uint64_t lcnt) {
            if (scnt == 0 || lcnt == 0) return;
            blit_tex_to_tex(be, kTcSurfaces, src, ssl, slvl, {0, 0, 0}, {0, 0, 0}, dst, dsl, dlvl, {0, 0, 0}, scnt, lcnt);
        }));
    // Metal pairs the levels of equal size: the source level as large as the destination's first level, or the
    // destination level as large as the source's first one (a texture grown by one level gets the old levels at level 1
    // and up), then copies min(remaining levels) x min(slices). Until 0.1.184 this copied level 0 to level 0.
    objc::register_method(ExtraMetalTypes::cls_blit_enc(), "copyFromTexture:toTexture:",
        ::machlator::x86::host_fn(+[](ExtraMetalTypes::BlitEncoder* be, objc::SEL, MlrMTLTexture* src, MlrMTLTexture* dst) {
            if (!src || !dst) return;
            if (src->tbuf_vk != VK_NULL_HANDLE || dst->tbuf_vk != VK_NULL_HANDLE || src->vk_img.image == VK_NULL_HANDLE ||
                dst->vk_img.image == VK_NULL_HANDLE) {
                blit_tex_to_tex(be, kTcWhole, src, 0, 0, {0, 0, 0}, {0, 0, 0}, dst, 0, 0, {0, 0, 0}, 1, 1);
                return;
            }
            auto dims = [](const MlrMTLTexture* t, uint32_t l) {
                const auto& img = t->vk_img;
                const uint32_t m = t->view_base_mip + l;
                return std::array<uint32_t, 3>{std::max(1u, img.width >> m), std::max(1u, img.height >> m),
                                               img.depth > 1 ? std::max(1u, img.depth >> m) : 1u};
            };
            const uint32_t sn = tex_level_span(src), dn = tex_level_span(dst);
            uint32_t sl = 0, dl = 0;
            bool found = dims(src, 0) == dims(dst, 0);
            for (uint32_t m = 1; !found && m < sn; ++m) {
                if (dims(src, m) == dims(dst, 0)) sl = m, found = true;
            }
            for (uint32_t m = 1; !found && m < dn; ++m) {
                if (dims(dst, m) == dims(src, 0)) dl = m, found = true;
            }
            const uint32_t sc = std::min(tex_layer_span(src), tex_layer_span(dst));
            if (!found) {
                if (dst->is_swapchain_image) {  // presentation copy into a swapchain image of another size: scaled
                    blit_tex_to_tex(be, kTcWhole, src, 0, 0, {0, 0, 0}, {0, 0, 0}, dst, 0, 0, {0, 0, 0}, sc, 1);
                    return;
                }
                g_stat_tex_copy[kTcWhole].fetch_add(1, std::memory_order_relaxed);
                g_stat_tex_copy[kTcSkipped].fetch_add(1, std::memory_order_relaxed);
                static std::atomic<uint32_t> s_warn{0};
                if (s_warn.fetch_add(1, std::memory_order_relaxed) < 20) {
                    const auto s0 = dims(src, 0), d0 = dims(dst, 0);
                    MLR_LOGW(kTag, "copyFromTexture:toTexture: no level of equal size (src id=0x%llx %ux%ux%u %u levels, "
                             "dst id=0x%llx %ux%ux%u %u levels): nothing copied",
                             static_cast<unsigned long long>(src->gpu_id), s0[0], s0[1], s0[2], sn,
                             static_cast<unsigned long long>(dst->gpu_id), d0[0], d0[1], d0[2], dn);
                }
                return;
            }
            if (sl || dl) {
                g_stat_tex_copy[kTcShifted].fetch_add(1, std::memory_order_relaxed);
                static std::atomic<uint32_t> s_note{0};
                if (s_note.fetch_add(1, std::memory_order_relaxed) < 12) {
                    const auto s0 = dims(src, 0), d0 = dims(dst, 0);
                    MLR_LOGI(kTag, "copyFromTexture:toTexture: src id=0x%llx %ux%u (%u levels) level %u -> dst id=0x%llx "
                             "%ux%u (%u levels) level %u, %u levels x %u slices (fmt %d -> %d)",
                             static_cast<unsigned long long>(src->gpu_id), s0[0], s0[1], sn, sl,
                             static_cast<unsigned long long>(dst->gpu_id), d0[0], d0[1], dn, dl,
                             std::min(sn - sl, dn - dl), sc, static_cast<int>(src->vk_img.format),
                             static_cast<int>(dst->vk_img.format));
                }
            }
            // sl / dl are levels of the images: the game's numbering has the left-out ones before them.
            blit_tex_to_tex(be, kTcWhole, src, 0, sl + src->mip_skip, {0, 0, 0}, {0, 0, 0}, dst, 0, dl + dst->mip_skip,
                            {0, 0, 0}, sc, std::min(sn - sl, dn - dl));
        }));
    // Mip chain by successive linear blits (each level from the previous one), like Metal's box filter.
    objc::register_method(ExtraMetalTypes::cls_blit_enc(), "generateMipmapsForTexture:",
        ::machlator::x86::host_fn(+[](ExtraMetalTypes::BlitEncoder* be, objc::SEL, MlrMTLTexture* t) {
            if (be) note_other_work(be->cmd_buf);
            if (!be || !be->cmd_buf || be->cmd_buf->cmd == VK_NULL_HANDLE || !t || t->vk_img.image == VK_NULL_HANDLE) return;
            const auto& img = t->vk_img;
            if (cube_trace::on(t) && cube_trace::take_for(reinterpret_cast<const void*>(img.image), cube_trace::kWrite,
                                                          cube_trace::kWritesPerImage)) {
                be->cmd_buf->cube_traced.store(true, std::memory_order_relaxed);
                MLR_LOGI(kTag, "CubeTrace mipmaps cb=%p id=0x%llx img=%p (%u mips, %u layers)",
                         static_cast<void*>(be->cmd_buf), static_cast<unsigned long long>(t->gpu_id),
                         reinterpret_cast<void*>(img.image), img.mip_levels, img.array_layers);
            }
            // The levels and layers of the texture object: a view has its own range of the image (until 0.3.8 the whole
            // image was filled from its level 0).
            const uint32_t m0 = t->view_base_mip, mip_end = std::min(m0 + tex_level_span(t), img.mip_levels);
            const uint32_t l0 = img.depth > 1 ? 0 : t->view_base_layer;
            if (m0 + 1 >= mip_end || (img.depth <= 1 && l0 >= img.array_layers)) return;
            const VkFormatFeatureFlags ff = vk_format_features(img.format);
            const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
            if (vk_format_is_depth(img.format) || (ff & need) != need) {
                static std::atomic<uint32_t> s_warn{0};
                if (s_warn.fetch_add(1, std::memory_order_relaxed) < 5) {
                    MLR_LOGW(kTag, "generateMipmapsForTexture: VkFormat %d cannot be blitted, mips left as they are",
                             static_cast<int>(img.format));
                }
                return;
            }
            const VkFilter filter = (ff & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
            const uint32_t layers =
                img.depth > 1 ? 1u : std::min(t->view_layers ? t->view_layers : img.array_layers, img.array_layers - l0);
            // Recording mode unless t is a swapchain image (blit_needs_exclusive).
            RecOrExclusive cmd_lock(be->cmd_buf, blit_needs_exclusive(t), kExMipmap);
            g_stat_layout_site[kLaySiteMipmap].fetch_add(1, std::memory_order_relaxed);
            flush_compute_writes_locked(be->cmd_buf);  // deferred buffer copies: ordered like before
            VkCommandBuffer cmd = be->cmd_buf->cmd;
            transfer_barrier_in(cmd);
            auto mip_barrier = [&](uint32_t mip, uint32_t count, VkImageLayout from, VkImageLayout to, VkAccessFlags sa,
                                   VkAccessFlags da, VkPipelineStageFlags ss, VkPipelineStageFlags ds) {
                VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
                b.oldLayout = from;
                b.newLayout = to;
                b.srcAccessMask = sa;
                b.dstAccessMask = da;
                b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                b.image = img.image;
                b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, mip, count, l0, layers};
                vkCmdPipelineBarrier(cmd, ss, ds, 0, 0, nullptr, 0, nullptr, 1, &b);
            };
            const bool is_3d = img.depth > 1;
            mip_barrier(m0, mip_end - m0, layout_now(img), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                        VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                        VK_PIPELINE_STAGE_TRANSFER_BIT);
            for (uint32_t i = m0 + 1; i < mip_end; ++i) {
                mip_barrier(i - 1, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT);
                VkImageBlit ib{};
                ib.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, i - 1, l0, layers};
                ib.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, i, l0, layers};
                ib.srcOffsets[1] = {static_cast<int32_t>(std::max(1u, img.width >> (i - 1))),
                                    static_cast<int32_t>(std::max(1u, img.height >> (i - 1))),
                                    is_3d ? static_cast<int32_t>(std::max(1u, img.depth >> (i - 1))) : 1};
                ib.dstOffsets[1] = {static_cast<int32_t>(std::max(1u, img.width >> i)),
                                    static_cast<int32_t>(std::max(1u, img.height >> i)),
                                    is_3d ? static_cast<int32_t>(std::max(1u, img.depth >> i)) : 1};
                vkCmdBlitImage(cmd, img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, img.image,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ib, filter);
                tex_hist::note(img.image, i, tex_hist::kMipGen);
            }
            const VkImageLayout home = tex_home_layout(t);
            const VkPipelineStageFlags all = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
            const VkAccessFlags rw = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            mip_barrier(m0, mip_end - m0 - 1, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, home, VK_ACCESS_TRANSFER_READ_BIT, rw,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, all);
            mip_barrier(mip_end - 1, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, home, VK_ACCESS_TRANSFER_WRITE_BIT, rw,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, all);
            set_layout(t->vk_img, home);
            trace_copy(be->cmd_buf, CopyKind::kMipmaps, img.width, img.height, img.width, img.height, static_cast<int>(img.format));
            static std::atomic<uint32_t> s_log{0};
            if (s_log.fetch_add(1, std::memory_order_relaxed) < 3) {
                MLR_LOGI(kTag, "generateMipmapsForTexture: %ux%u fmt=%d mips=%u layers=%u (%s)", img.width, img.height,
                         static_cast<int>(img.format), img.mip_levels, layers, filter == VK_FILTER_LINEAR ? "linear" : "nearest");
            }
        }));
    objc::register_method(ExtraMetalTypes::cls_blit_enc(), "synchronizeResource:",
        ::machlator::x86::host_fn(+[](ExtraMetalTypes::BlitEncoder*, objc::SEL, void*) {}));
    objc::register_method(ExtraMetalTypes::cls_blit_enc(), "synchronizeTexture:slice:level:",
        ::machlator::x86::host_fn(+[](ExtraMetalTypes::BlitEncoder*, objc::SEL, void*, uint64_t, uint64_t) {}));
    objc::register_method(ExtraMetalTypes::cls_blit_enc(), "optimizeContentsForGPUAccess:",
        ::machlator::x86::host_fn(+[](ExtraMetalTypes::BlitEncoder*, objc::SEL, void*) {}));
    objc::register_method(ExtraMetalTypes::cls_blit_enc(), "optimizeContentsForCPUAccess:",
        ::machlator::x86::host_fn(+[](ExtraMetalTypes::BlitEncoder*, objc::SEL, void*) {}));
    objc::register_method(ExtraMetalTypes::cls_blit_enc(), "pushDebugGroup:",
        ::machlator::x86::host_fn(&objc::unkept_arg_method));
    // Debug markers (no capture tool here): -insertDebugSignpost: on every encoder kind, as -pushDebugGroup:.
    objc::register_method(ExtraMetalTypes::cls_blit_enc(), "insertDebugSignpost:",
        ::machlator::x86::host_fn(&objc::unkept_arg_method));
    objc::register_method(ExtraMetalTypes::cls_blit_enc(), "popDebugGroup",
        ::machlator::x86::host_fn(+[](ExtraMetalTypes::BlitEncoder*, objc::SEL) {}));
    objc::register_method(ExtraMetalTypes::cls_blit_enc(), "setLabel:",
        ::machlator::x86::host_fn(&objc::unkept_arg_method));
    objc::register_method(ExtraMetalTypes::cls_blit_enc(), "endEncoding",
        ::machlator::x86::host_fn(+[](ExtraMetalTypes::BlitEncoder* be, objc::SEL) {
            // The encoder's last run of texture uploads ends here: the image is back in its home layout before any
            // other encoder of the command buffer can use it. (Deferred buffer copies stay deferred, as before.)
            if (!be || !be->cmd_buf) return;
            RecGuard rg(be->cmd_buf);
            upload_run_close_locked(be->cmd_buf);
        }));

    g_cls_render_enc = objc::register_class("MlrMTLRenderCommandEncoder", nsobj, sizeof(MlrEncoderObject));
    register_device_selector(g_cls_render_enc);
    objc::register_method(g_cls_render_enc, "setRenderPipelineState:", MLR_ENC_IMP(&enc_set_pso));
    objc::register_method(g_cls_render_enc, "setViewport:", MLR_ENC_IMP(&enc_set_viewport));
    objc::register_method(g_cls_render_enc, "setScissorRect:", MLR_ENC_IMP(&enc_set_scissor));
    // The array forms: the first entry is used ([[viewport_array_index]] is not translated).
    objc::register_method(g_cls_render_enc, "setViewports:count:", MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* e, objc::SEL s, const MTLViewport* v, uint64_t n) {
        static std::atomic<bool> s_warned{false};
        if (n > 1 && !s_warned.exchange(true)) MLR_LOGW(kTag, "setViewports:count: %llu: only the first viewport is used", static_cast<unsigned long long>(n));
        if (v && n) enc_set_viewport(e, s, v[0]);
    }));
    objc::register_method(g_cls_render_enc, "setScissorRects:count:", MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* e, objc::SEL s, const MTLScissorRect* r, uint64_t n) {
        static std::atomic<bool> s_warned{false};
        if (n > 1 && !s_warned.exchange(true)) MLR_LOGW(kTag, "setScissorRects:count: %llu: only the first rectangle is used", static_cast<unsigned long long>(n));
        if (r && n) enc_set_scissor(e, s, r[0]);
    }));
    // Tile functions are not run (metal_runtime_device_extra.inl): nothing is kept of what they would get.
    for (const char* sel : {"dispatchThreadsPerTile:", "setTileBytes:length:atIndex:", "setTileBuffer:offset:atIndex:",
                            "setTileBufferOffset:atIndex:", "setTileBuffers:offsets:withRange:", "setTileTexture:atIndex:",
                            "setTileTextures:withRange:", "setTileSamplerState:atIndex:", "setTileSamplerStates:withRange:",
                            "setTileSamplerState:lodMinClamp:lodMaxClamp:atIndex:", "setThreadgroupMemoryLength:offset:atIndex:"}) {
        objc::register_method(g_cls_render_enc, sel, MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder*, objc::SEL) {}));
    }
    // Reading this pass's attachments as textures: no barrier can be recorded for it inside the pass here.
    objc::register_method(g_cls_render_enc, "textureBarrier", MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder*, objc::SEL) {
        static std::atomic<bool> s_warned{false};
        if (!s_warned.exchange(true)) MLR_LOGW(kTag, "-[MTLRenderCommandEncoder textureBarrier] is accepted but records nothing");
    }));
    // Fixed-function state: recorded on the encoder and applied as Vulkan dynamic state before the next draw.
    objc::register_method(g_cls_render_enc, "setDepthStencilState:", MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* e, objc::SEL, ExtraMetalTypes::DepthStencilState* s) {
        if (!e) return;
        const DepthStencilValues nv = (s && s->isa == ExtraMetalTypes::cls_ds_state()) ? s->vals : DepthStencilValues{};
        if (!(e->raster.ds == nv)) {
            e->raster.ds = nv;
            e->raster.dirty = true;
        }
    }));
    objc::register_method(g_cls_render_enc, "setStencilReferenceValue:", MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* e, objc::SEL, uint32_t v) {
        if (!e) return;
        if (e->raster.stencil_ref_front != v || e->raster.stencil_ref_back != v) {
            e->raster.stencil_ref_front = e->raster.stencil_ref_back = v;
            e->raster.dirty = true;
        }
    }));
    objc::register_method(g_cls_render_enc, "setStencilFrontReferenceValue:backReferenceValue:", MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* e, objc::SEL, uint32_t f, uint32_t b) {
        if (!e) return;
        if (e->raster.stencil_ref_front != f || e->raster.stencil_ref_back != b) {
            e->raster.stencil_ref_front = f;
            e->raster.stencil_ref_back = b;
            e->raster.dirty = true;
        }
    }));
    objc::register_method(g_cls_render_enc, "setCullMode:", MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* e, objc::SEL, uint64_t v) {
        if (!e) return;
        const uint32_t cv = static_cast<uint32_t>(v);
        if (e->raster.cull != cv) {
            e->raster.cull = cv;
            e->raster.dirty = true;
        }
    }));
    objc::register_method(g_cls_render_enc, "setFrontFacingWinding:", MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* e, objc::SEL, uint64_t v) {
        if (!e) return;
        const uint32_t wv = static_cast<uint32_t>(v);
        if (e->raster.winding != wv) {
            e->raster.winding = wv;
            e->raster.dirty = true;
        }
    }));
    objc::register_method(g_cls_render_enc, "setTriangleFillMode:", MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder*, objc::SEL, uint64_t v) {
        static std::atomic<uint32_t> s_warn{0};
        if (v != 0 && s_warn.fetch_add(1, std::memory_order_relaxed) < 3) {
            MLR_LOGW(kTag, "setTriangleFillMode:%llu (lines) not implemented: triangles stay filled", static_cast<unsigned long long>(v));
        }
    }));
    objc::register_method(g_cls_render_enc, "setDepthClipMode:", MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* e, objc::SEL, uint64_t v) {
        if (!e) return;
        const uint32_t mode = (v != 0) ? 1u : 0u;
        if (e->raster.depth_clip_mode != mode) {
            e->raster.depth_clip_mode = mode;
            e->raster.dirty = true;
            // Static depth clamp: the clamp is part of the pipeline, so the bound PSO is resolved again.
            if (g_static_depth_clamp && e->cmd_buf && e->active_pso) enc_bind_pso_pipeline(e, e->active_pso);
        }
        if (mode != 0 && !g_dyn_ds.depth_clamp_enable && !g_static_depth_clamp) {
            static std::atomic<uint32_t> s_warn{0};
            if (s_warn.fetch_add(1, std::memory_order_relaxed) < 3) {
                MLR_LOGW(kTag, "setDepthClipMode:Clamp not supported dynamically by driver: geometry outside depth range is clipped");
            }
        }
    }));
    objc::register_method(g_cls_render_enc, "setDepthBias:slopeScale:clamp:", MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* e, objc::SEL, float bias, float slope, float clamp) {
        if (!e) return;
        if (e->raster.bias != bias || e->raster.bias_slope != slope || e->raster.bias_clamp != clamp) {
            e->raster.bias = bias;
            e->raster.bias_slope = slope;
            e->raster.bias_clamp = clamp;
            e->raster.dirty = true;
        }
    }));
    objc::register_method(g_cls_render_enc, "setBlendColorRed:green:blue:alpha:", MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* e, objc::SEL, float r, float g, float b, float a) {
        if (!e) return;
        if (e->raster.blend_color[0] != r || e->raster.blend_color[1] != g ||
            e->raster.blend_color[2] != b || e->raster.blend_color[3] != a) {
            e->raster.blend_color[0] = r;
            e->raster.blend_color[1] = g;
            e->raster.blend_color[2] = b;
            e->raster.blend_color[3] = a;
            e->raster.dirty = true;
        }
    }));
    // The forms without stages (macOS 10.13 on) are still called; residency needs nothing here in any form.
    objc::register_method(g_cls_render_enc, "useHeap:", MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder*, objc::SEL, void*) {}));
    objc::register_method(g_cls_render_enc, "useHeaps:count:", MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder*, objc::SEL, const void*, uint64_t) {}));
    objc::register_method(g_cls_render_enc, "useResource:usage:", MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder*, objc::SEL, void*, uint64_t) {}));
    objc::register_method(g_cls_render_enc, "useResources:count:usage:", MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder*, objc::SEL, const void*, uint64_t, uint64_t) {}));
    objc::register_method(g_cls_render_enc, "useHeaps:count:stages:", MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder*, objc::SEL, const void*, uint64_t, uint64_t) {}));
    objc::register_method(g_cls_render_enc, "useResource:usage:stages:", MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder*, objc::SEL, void*, uint64_t, uint64_t) {}));
    objc::register_method(g_cls_render_enc, "useResources:count:usage:stages:", MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder*, objc::SEL, const void*, uint64_t, uint64_t, uint64_t) {}));
    objc::register_method(g_cls_render_enc, "setVertexBuffer:offset:atIndex:",
        MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* enc, objc::SEL, MlrMTLBuffer* buf, uint64_t off, uint64_t idx) {
            enc_set_vertex_buffer(enc, buf, off, idx);
        }));
    objc::register_method(g_cls_render_enc, "setVertexBufferOffset:atIndex:",
        MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* enc, objc::SEL, uint64_t off, uint64_t idx) {
            if (!enc || idx >= 32 || !enc->vs_buf_base[idx]) return;
            const uint64_t bda = enc->vs_buf_base[idx] + off;
            if (enc->vs_args.buffers[idx] != bda) {
                enc->vs_args.buffers[idx] = bda;
                if (stage_args_slot_in_table(idx)) enc->vs_args_dirty = true;
            }
            enc_set_view_word(enc->vs_args, enc->vs_args_dirty, idx, enc->vs_rslot[idx], off);
            enc->vb_off[idx] = enc->vb_base_off[idx] + off;
        }));
    objc::register_method(g_cls_render_enc, "setVertexBuffer:offset:attributeStride:atIndex:",
        MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* enc, objc::SEL, MlrMTLBuffer* buf, uint64_t off, uint64_t stride, uint64_t idx) {
            enc_set_vertex_buffer(enc, buf, off, idx);
            enc_set_vertex_stride(enc, stride, idx);
        }));
    objc::register_method(g_cls_render_enc, "setVertexBufferOffset:attributeStride:atIndex:",
        MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* enc, objc::SEL, uint64_t off, uint64_t stride, uint64_t idx) {
            if (!enc || idx >= 32 || !enc->vs_buf_base[idx]) return;
            const uint64_t bda = enc->vs_buf_base[idx] + off;
            if (enc->vs_args.buffers[idx] != bda) {
                enc->vs_args.buffers[idx] = bda;
                if (stage_args_slot_in_table(idx)) enc->vs_args_dirty = true;
            }
            enc_set_view_word(enc->vs_args, enc->vs_args_dirty, idx, enc->vs_rslot[idx], off);
            enc->vb_off[idx] = enc->vb_base_off[idx] + off;
            enc_set_vertex_stride(enc, stride, idx);
        }));
    objc::register_method(g_cls_render_enc, "setVertexBuffers:offsets:attributeStrides:withRange:",
        MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* enc, objc::SEL, MlrMTLBuffer* const* bufs, const uint64_t* offs, const uint64_t* strides, NSRange r) {
            if (!enc) return;
            for (uint64_t i = 0; i < r.length && (r.location + i) < 32; ++i) {
                enc_set_vertex_buffer(enc, bufs ? bufs[i] : nullptr, offs ? offs[i] : 0, r.location + i);
                if (strides) enc_set_vertex_stride(enc, strides[i], r.location + i);
            }
        }));
    objc::register_method(g_cls_render_enc, "setVertexBytes:length:attributeStride:atIndex:",
        MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* enc, objc::SEL, const void* bytes, uint64_t len, uint64_t stride, uint64_t idx) {
            if (!enc || idx >= 32 || !bytes || len == 0) return;
            VkBuffer vb = VK_NULL_HANDLE;
            VkDeviceSize vo = 0;
            uint64_t bda = alloc_args_ring(enc->rec, enc->cmd_buf, bytes, static_cast<size_t>(len), &vb, &vo);
            enc->vs_buf_base[idx] = bda;
            enc->vs_args.buffers[idx] = bda;
            if (stage_args_slot_in_table(idx)) enc->vs_args_dirty = true;
            enc->vs_rslot[idx] = 0;  // setBytes copies: device-address reads
            enc_set_view_word(enc->vs_args, enc->vs_args_dirty, idx, 0, 0);
            ubo_slot_set_ring(enc->vs_ubo, idx, vb, bda, vo, kArgsRingBytes);
            enc->vb_buf[idx] = vb;
            enc->vb_off[idx] = vo;
            enc->vb_base_off[idx] = vo;
            enc->vb_end[idx] = vo + len;
            enc->vb_bytes_mask |= 1u << idx;
            enc_set_vertex_stride(enc, stride, idx);
        }));
    objc::register_method(g_cls_render_enc, "setVertexBuffers:offsets:withRange:",
        MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* enc, objc::SEL, MlrMTLBuffer* const* bufs, const uint64_t* offs, NSRange r) {
            if (!enc) return;
            for (uint64_t i = 0; i < r.length && (r.location + i) < 32; ++i) {
                enc_set_vertex_buffer(enc, bufs ? bufs[i] : nullptr, offs ? offs[i] : 0, r.location + i);
            }
        }));
    objc::register_method(g_cls_render_enc, "setVertexBytes:length:atIndex:",
        MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* enc, objc::SEL, const void* bytes, uint64_t len, uint64_t idx) {
            if (!enc || idx >= 32 || !bytes || len == 0) return;
            VkBuffer vb = VK_NULL_HANDLE;
            VkDeviceSize vo = 0;
            uint64_t bda = alloc_args_ring(enc->rec, enc->cmd_buf, bytes, static_cast<size_t>(len), &vb, &vo);
            enc->vs_buf_base[idx] = bda;
            enc->vs_args.buffers[idx] = bda;
            if (stage_args_slot_in_table(idx)) enc->vs_args_dirty = true;
            enc->vs_rslot[idx] = 0;  // setBytes copies: device-address reads
            enc_set_view_word(enc->vs_args, enc->vs_args_dirty, idx, 0, 0);
            ubo_slot_set_ring(enc->vs_ubo, idx, vb, bda, vo, kArgsRingBytes);
            enc->vb_buf[idx] = vb;
            enc->vb_off[idx] = vo;
            enc->vb_base_off[idx] = vo;
            enc->vb_end[idx] = vo + len;
            enc->vb_bytes_mask |= 1u << idx;
            enc->vb_stride[idx] = 0;
        }));
    objc::register_method(g_cls_render_enc, "setVertexTexture:atIndex:",
        MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* enc, objc::SEL, MlrMTLTexture* tex, uint64_t idx) {
            if (!enc || idx >= kMaxStageTextures) return;
            const uint32_t slot = (tex && tex->gpu_id >= 0x10000001ULL) ? static_cast<uint32_t>(tex->gpu_id - 0x10000001ULL) : 0u;
            note_high_texture(idx, slot);
            if (enc->vs_args.texture(idx) != slot) {
                enc->vs_args.texture(idx) = slot;
                enc->vs_args_dirty = true;
            }
        }));
    objc::register_method(g_cls_render_enc, "setVertexTextures:withRange:",
        MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* enc, objc::SEL, MlrMTLTexture* const* texs, NSRange r) {
            if (!enc) return;
            for (uint64_t i = 0; i < r.length && (r.location + i) < kMaxStageTextures; ++i) {
                MlrMTLTexture* t = texs ? texs[i] : nullptr;
                const uint32_t slot = (t && t->gpu_id >= 0x10000001ULL) ? static_cast<uint32_t>(t->gpu_id - 0x10000001ULL) : 0u;
                note_high_texture(r.location + i, slot);
                if (enc->vs_args.texture(r.location + i) != slot) {
                    enc->vs_args.texture(r.location + i) = slot;
                    enc->vs_args_dirty = true;
                }
            }
        }));
    objc::register_method(g_cls_render_enc, "setVertexSamplerState:atIndex:",
        MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* enc, objc::SEL, ExtraMetalTypes::SamplerState* smp, uint64_t idx) {
            if (!enc || idx >= 16) return;
            const uint32_t slot = (smp && smp->gpu_id >= 0x20000001ULL) ? static_cast<uint32_t>(smp->gpu_id - 0x20000001ULL) : 0u;
            if (enc->vs_args.samplers[idx] != slot) {
                enc->vs_args.samplers[idx] = slot;
                enc->vs_args_dirty = true;
            }
        }));
    objc::register_method(g_cls_render_enc, "setVertexSamplerState:lodMinClamp:lodMaxClamp:atIndex:",
        MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* enc, objc::SEL, ExtraMetalTypes::SamplerState* smp, float low, float high, uint64_t idx) {
            if (!enc || idx >= 16) return;
            const uint32_t slot = ExtraMetalTypes::slot_with_levels(smp, low, high);
            if (enc->vs_args.samplers[idx] != slot) {
                enc->vs_args.samplers[idx] = slot;
                enc->vs_args_dirty = true;
            }
        }));
    objc::register_method(g_cls_render_enc, "setVertexSamplerStates:lodMinClamps:lodMaxClamps:withRange:",
        MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* enc, objc::SEL, ExtraMetalTypes::SamplerState* const* smps, const float* low,
                        const float* high, NSRange r) {
            if (!enc) return;
            for (uint64_t i = 0; i < r.length && (r.location + i) < 16; ++i) {
                auto* s = smps ? smps[i] : nullptr;
                const uint32_t slot = low && high ? ExtraMetalTypes::slot_with_levels(s, low[i], high[i]) : ExtraMetalTypes::slot_of(s);
                if (enc->vs_args.samplers[r.location + i] != slot) {
                    enc->vs_args.samplers[r.location + i] = slot;
                    enc->vs_args_dirty = true;
                }
            }
        }));
    objc::register_method(g_cls_render_enc, "setVertexSamplerStates:withRange:",
        MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* enc, objc::SEL, ExtraMetalTypes::SamplerState* const* smps, NSRange r) {
            if (!enc) return;
            for (uint64_t i = 0; i < r.length && (r.location + i) < 16; ++i) {
                auto* s = smps ? smps[i] : nullptr;
                const uint32_t slot = (s && s->gpu_id >= 0x20000001ULL) ? static_cast<uint32_t>(s->gpu_id - 0x20000001ULL) : 0u;
                if (enc->vs_args.samplers[r.location + i] != slot) {
                    enc->vs_args.samplers[r.location + i] = slot;
                    enc->vs_args_dirty = true;
                }
            }
        }));
    objc::register_method(g_cls_render_enc, "setFragmentBuffer:offset:atIndex:",
        MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* enc, objc::SEL, MlrMTLBuffer* buf, uint64_t off, uint64_t idx) {
            if (!enc || idx >= 32) return;
            heapmem::back_bound(buf ? &buf->vk_buf : nullptr, off);
            uint64_t base = buf ? buf->vk_buf.device_address : 0;
            uint64_t bda = base ? (base + off) : 0;
            enc->fs_buf_base[idx] = base;
            ubo_slot_set_buffer(enc->fs_ubo, idx, buf);
            if (enc->fs_args.buffers[idx] != bda) {
                enc->fs_args.buffers[idx] = bda;
                if (stage_args_slot_in_table(idx)) enc->fs_args_dirty = true;
            }
            if (g_rbuf_on) {
                enc->fs_rslot[idx] = base ? rbuf_slot_of(buf) : 0u;
                enc_set_view_word(enc->fs_args, enc->fs_args_dirty, idx, enc->fs_rslot[idx], off);
            }
        }));
    objc::register_method(g_cls_render_enc, "setFragmentBufferOffset:atIndex:",
        MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* enc, objc::SEL, uint64_t off, uint64_t idx) {
            if (!enc || idx >= 32 || !enc->fs_buf_base[idx]) return;
            uint64_t bda = enc->fs_buf_base[idx] + off;
            if (enc->fs_args.buffers[idx] != bda) {
                enc->fs_args.buffers[idx] = bda;
                if (stage_args_slot_in_table(idx)) enc->fs_args_dirty = true;
            }
            enc_set_view_word(enc->fs_args, enc->fs_args_dirty, idx, enc->fs_rslot[idx], off);
        }));
    objc::register_method(g_cls_render_enc, "setFragmentBuffers:offsets:withRange:",
        MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* enc, objc::SEL, MlrMTLBuffer* const* bufs, const uint64_t* offs, NSRange r) {
            if (!enc) return;
            for (uint64_t i = 0; i < r.length && (r.location + i) < 32; ++i) {
                uint64_t idx = r.location + i;
                MlrMTLBuffer* b = bufs ? bufs[i] : nullptr;
                uint64_t off = offs ? offs[i] : 0;
                heapmem::back_bound(b ? &b->vk_buf : nullptr, off);
                uint64_t base = b ? b->vk_buf.device_address : 0;
                uint64_t bda = base ? (base + off) : 0;
                enc->fs_buf_base[idx] = base;
                ubo_slot_set_buffer(enc->fs_ubo, idx, b);
                if (enc->fs_args.buffers[idx] != bda) {
                    enc->fs_args.buffers[idx] = bda;
                    if (stage_args_slot_in_table(idx)) enc->fs_args_dirty = true;
                }
                if (g_rbuf_on) {
                    enc->fs_rslot[idx] = base ? rbuf_slot_of(b) : 0u;
                    enc_set_view_word(enc->fs_args, enc->fs_args_dirty, idx, enc->fs_rslot[idx], off);
                }
            }
        }));
    objc::register_method(g_cls_render_enc, "setFragmentBytes:length:atIndex:",
        MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* enc, objc::SEL, const void* bytes, uint64_t len, uint64_t idx) {
            if (!enc || idx >= 32 || !bytes || len == 0) return;
            VkBuffer vb = VK_NULL_HANDLE;
            VkDeviceSize vo = 0;
            uint64_t bda = alloc_args_ring(enc->rec, enc->cmd_buf, bytes, static_cast<size_t>(len), &vb, &vo);
            enc->fs_buf_base[idx] = bda;
            ubo_slot_set_ring(enc->fs_ubo, idx, vb, bda, vo, kArgsRingBytes);
            enc->fs_args.buffers[idx] = bda;
            if (stage_args_slot_in_table(idx)) enc->fs_args_dirty = true;
            enc->fs_rslot[idx] = 0;  // setBytes copies: device-address reads
            enc_set_view_word(enc->fs_args, enc->fs_args_dirty, idx, 0, 0);
        }));
    objc::register_method(g_cls_render_enc, "setFragmentTexture:atIndex:",
        MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* enc, objc::SEL, MlrMTLTexture* tex, uint64_t idx) {
            if (!enc || idx >= kMaxStageTextures) return;
            if (idx < 4) enc->fs_tex_obj[idx] = tex;
            const uint32_t slot = (tex && tex->gpu_id >= 0x10000001ULL) ? static_cast<uint32_t>(tex->gpu_id - 0x10000001ULL) : 0u;
            note_high_texture(idx, slot);
            if (enc->fs_args.texture(idx) != slot) {
                enc->fs_args.texture(idx) = slot;
                enc->fs_args_dirty = true;
                cube_trace::note_bind("fragment", enc->cmd_buf, enc, tex, idx);
            }
        }));
    objc::register_method(g_cls_render_enc, "setFragmentTextures:withRange:",
        MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* enc, objc::SEL, MlrMTLTexture* const* texs, NSRange r) {
            if (!enc) return;
            for (uint64_t i = 0; i < r.length && (r.location + i) < kMaxStageTextures; ++i) {
                MlrMTLTexture* t = texs ? texs[i] : nullptr;
                if (r.location + i < 4) enc->fs_tex_obj[r.location + i] = t;
                const uint32_t slot = (t && t->gpu_id >= 0x10000001ULL) ? static_cast<uint32_t>(t->gpu_id - 0x10000001ULL) : 0u;
                note_high_texture(r.location + i, slot);
                if (enc->fs_args.texture(r.location + i) != slot) {
                    enc->fs_args.texture(r.location + i) = slot;
                    enc->fs_args_dirty = true;
                    cube_trace::note_bind("fragment", enc->cmd_buf, enc, t, r.location + i);
                }
            }
        }));
    objc::register_method(g_cls_render_enc, "setFragmentSamplerState:atIndex:",
        MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* enc, objc::SEL, ExtraMetalTypes::SamplerState* smp, uint64_t idx) {
            if (!enc || idx >= 16) return;
            const uint32_t slot = (smp && smp->gpu_id >= 0x20000001ULL) ? static_cast<uint32_t>(smp->gpu_id - 0x20000001ULL) : 0u;
            if (enc->fs_args.samplers[idx] != slot) {
                enc->fs_args.samplers[idx] = slot;
                enc->fs_args_dirty = true;
            }
        }));
    objc::register_method(g_cls_render_enc, "setFragmentSamplerState:lodMinClamp:lodMaxClamp:atIndex:",
        MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* enc, objc::SEL, ExtraMetalTypes::SamplerState* smp, float low, float high, uint64_t idx) {
            if (!enc || idx >= 16) return;
            const uint32_t slot = ExtraMetalTypes::slot_with_levels(smp, low, high);
            if (enc->fs_args.samplers[idx] != slot) {
                enc->fs_args.samplers[idx] = slot;
                enc->fs_args_dirty = true;
            }
        }));
    objc::register_method(g_cls_render_enc, "setFragmentSamplerStates:lodMinClamps:lodMaxClamps:withRange:",
        MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* enc, objc::SEL, ExtraMetalTypes::SamplerState* const* smps, const float* low,
                        const float* high, NSRange r) {
            if (!enc) return;
            for (uint64_t i = 0; i < r.length && (r.location + i) < 16; ++i) {
                auto* s = smps ? smps[i] : nullptr;
                const uint32_t slot = low && high ? ExtraMetalTypes::slot_with_levels(s, low[i], high[i]) : ExtraMetalTypes::slot_of(s);
                if (enc->fs_args.samplers[r.location + i] != slot) {
                    enc->fs_args.samplers[r.location + i] = slot;
                    enc->fs_args_dirty = true;
                }
            }
        }));
    objc::register_method(g_cls_render_enc, "setFragmentSamplerStates:withRange:",
        MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* enc, objc::SEL, ExtraMetalTypes::SamplerState* const* smps, NSRange r) {
            if (!enc) return;
            for (uint64_t i = 0; i < r.length && (r.location + i) < 16; ++i) {
                auto* s = smps ? smps[i] : nullptr;
                const uint32_t slot = (s && s->gpu_id >= 0x20000001ULL) ? static_cast<uint32_t>(s->gpu_id - 0x20000001ULL) : 0u;
                if (enc->fs_args.samplers[r.location + i] != slot) {
                    enc->fs_args.samplers[r.location + i] = slot;
                    enc->fs_args_dirty = true;
                }
            }
        }));
    objc::register_method(g_cls_render_enc, "drawPrimitives:vertexStart:vertexCount:", MLR_ENC_IMP(&enc_draw_primitives));
    objc::register_method(g_cls_render_enc, "drawPrimitives:vertexStart:vertexCount:instanceCount:",
        MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* enc, objc::SEL, uint64_t prim, uint64_t vs, uint64_t vc, uint64_t ic) {
            enc_draw_primitives_impl(enc, prim, vs, vc, ic, 0);
        }));
    objc::register_method(g_cls_render_enc, "drawPrimitives:vertexStart:vertexCount:instanceCount:baseInstance:",
        MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* enc, objc::SEL, uint64_t prim, uint64_t vs, uint64_t vc, uint64_t ic, uint64_t bi) {
            enc_draw_primitives_impl(enc, prim, vs, vc, ic, bi);
        }));
    objc::register_method(g_cls_render_enc, "drawPrimitives:indirectBuffer:indirectBufferOffset:",
        MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* enc, objc::SEL, uint64_t prim, MlrMTLBuffer* ibuf, uint64_t ioff) {
            enc_draw_indirect(enc, prim, ibuf, ioff);
        }));
    objc::register_method(g_cls_render_enc, "setVisibilityResultMode:offset:", MLR_ENC_IMP(&enc_set_visibility_result_mode));
    // Deferred store actions (UE4 FMetalRenderPass and Unity set MTLStoreActionUnknown, then the real one at pass
    // end): Unknown already maps to STORE when the render pass begins, so the late action is only recorded, except
    // for an attachment with a resolve texture, whose resolve happens when the pass ends (msaa_resolve::).
    objc::register_method(g_cls_render_enc, "setColorStoreAction:atIndex:",
        MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* enc, objc::SEL, uint64_t sa, uint64_t idx) {
            msaa_resolve::set_action(enc, idx, sa);
            note_late_store_action("color", sa, idx);
        }));
    objc::register_method(g_cls_render_enc, "setDepthStoreAction:",
        MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* enc, objc::SEL, uint64_t sa) {
            msaa_resolve::set_action(enc, MlrMTLRenderCommandEncoder::kDepthResolve, sa);
            note_late_store_action("depth", sa, 0);
        }));
    objc::register_method(g_cls_render_enc, "setStencilStoreAction:",
        MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* enc, objc::SEL, uint64_t sa) {
            msaa_resolve::set_action(enc, MlrMTLRenderCommandEncoder::kStencilResolve, sa);
            note_late_store_action("stencil", sa, 0);
        }));
    objc::register_method(g_cls_render_enc, "drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:",
        MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* enc, objc::SEL, uint64_t prim, uint64_t icnt, uint64_t itype, MlrMTLBuffer* ibuf, uint64_t ioff) {
            enc_draw_indexed_impl(enc, prim, icnt, itype, ibuf, ioff, 1, 0, 0);
        }));
    objc::register_method(g_cls_render_enc, "drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:baseVertex:baseInstance:",
        MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* enc, objc::SEL, uint64_t prim, uint64_t icnt, uint64_t itype, MlrMTLBuffer* ibuf, uint64_t ioff, uint64_t inst, int64_t bv, uint64_t bi) {
            enc_draw_indexed_impl(enc, prim, icnt, itype, ibuf, ioff, inst, bv, bi);
        }));
    objc::register_method(g_cls_render_enc, "drawIndexedPrimitives:indexType:indexBuffer:indexBufferOffset:indirectBuffer:indirectBufferOffset:",
        MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* enc, objc::SEL, uint64_t prim, uint64_t itype, MlrMTLBuffer* ibuf, uint64_t ioff, MlrMTLBuffer* indbuf, uint64_t indoff) {
            enc_draw_indexed_indirect(enc, prim, itype, ibuf, ioff, indbuf, indoff);
        }));
    // Tessellation (metal_tess.hpp). The factor buffer goes into the vertex stage's StageArgs grid words, which the
    // generated control stage reads; patchStart too, per draw.
    objc::register_method(g_cls_render_enc, "setTessellationFactorBuffer:offset:instanceStride:",
        MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* enc, objc::SEL, MlrMTLBuffer* buf, uint64_t off, uint64_t stride) {
            if (!enc) return;
            const uint64_t base = buf ? buf->vk_buf.device_address : 0;
            const uint64_t a = base ? base + off : 0;
            const uint32_t lo = static_cast<uint32_t>(a), hi = static_cast<uint32_t>(a >> 32);
            const bool host = buf && buf->vk_buf.mapped && off < buf->vk_buf.size;
            enc->tess_factor_host = host ? static_cast<const uint8_t*>(buf->vk_buf.mapped) + off : nullptr;
            enc->tess_factor_host_bytes = host ? buf->vk_buf.size - off : 0;
            if (enc->vs_args.grid_size[0] != lo || enc->vs_args.grid_size[1] != hi ||
                enc->vs_args.grid_size[3] != static_cast<uint32_t>(stride)) {
                enc->vs_args.grid_size[0] = lo;
                enc->vs_args.grid_size[1] = hi;
                enc->vs_args.grid_size[3] = static_cast<uint32_t>(stride);
                enc->vs_args_dirty = true;
            }
        }));
    objc::register_method(g_cls_render_enc, "setTessellationFactorScale:",
        MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder*, objc::SEL, float scale) {
            static std::atomic<uint32_t> s_warn{0};
            if (scale != 1.0f && s_warn.fetch_add(1, std::memory_order_relaxed) < 5) {
                MLR_LOGW(kTag, "setTessellationFactorScale:%g ignored (factors used unscaled)", static_cast<double>(scale));
            }
        }));
    objc::register_method(g_cls_render_enc, "drawPatches:patchStart:patchCount:patchIndexBuffer:patchIndexBufferOffset:instanceCount:baseInstance:",
        MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* enc, objc::SEL, uint64_t ncp, uint64_t start, uint64_t count, MlrMTLBuffer* pib, uint64_t, uint64_t inst, uint64_t bi) {
            enc_draw_patches_impl(enc, ncp, start, count, pib, nullptr, 0, inst, bi);
        }));
    objc::register_method(g_cls_render_enc, "drawIndexedPatches:patchStart:patchCount:patchIndexBuffer:patchIndexBufferOffset:controlPointIndexBuffer:controlPointIndexBufferOffset:instanceCount:baseInstance:",
        MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* enc, objc::SEL, uint64_t ncp, uint64_t start, uint64_t count, MlrMTLBuffer* pib, uint64_t, MlrMTLBuffer* cpib, uint64_t cpoff, uint64_t inst, uint64_t bi) {
            enc_draw_patches_impl(enc, ncp, start, count, pib, cpib, cpoff, inst, bi);
        }));
    for (const char* sel : {"drawPatches:patchIndexBuffer:patchIndexBufferOffset:indirectBuffer:indirectBufferOffset:",
                            "drawIndexedPatches:patchIndexBuffer:patchIndexBufferOffset:controlPointIndexBuffer:"
                            "controlPointIndexBufferOffset:indirectBuffer:indirectBufferOffset:"}) {
        objc::register_method(g_cls_render_enc, sel, MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder* enc, objc::SEL) {
            static std::atomic<uint32_t> s_warn{0};
            if (s_warn.fetch_add(1, std::memory_order_relaxed) < 5) {
                MLR_LOGW(kTag, "indirect drawPatches / drawIndexedPatches not implemented: draw dropped (pso vs=%s)",
                         enc && enc->active_pso ? fn_name_or(enc->active_pso->vertex_fn, "none") : "none");
            }
        }));
    }
    objc::register_method(g_cls_render_enc, "pushDebugGroup:", MLR_ENC_IMP(&objc::unkept_arg_method));
    objc::register_method(g_cls_render_enc, "insertDebugSignpost:", MLR_ENC_IMP(&objc::unkept_arg_method));
    objc::register_method(g_cls_render_enc, "popDebugGroup", MLR_ENC_IMP(+[](MlrMTLRenderCommandEncoder*, objc::SEL) {}));
    objc::register_method(g_cls_render_enc, "setLabel:", MLR_ENC_IMP(&objc::unkept_arg_method));
    objc::register_method(g_cls_render_enc, "endEncoding", MLR_ENC_IMP(&enc_end_encoding));

    g_cls_compute_enc = objc::register_class("MlrMTLComputeCommandEncoder", nsobj, sizeof(MlrEncoderObject));
    register_device_selector(g_cls_compute_enc);
    objc::register_method(g_cls_compute_enc, "setComputePipelineState:", MLR_ENC_IMP(&cenc_set_pso));
    objc::register_method(g_cls_compute_enc, "useHeap:", MLR_ENC_IMP(+[](MlrMTLComputeCommandEncoder*, objc::SEL, void*) {}));
    objc::register_method(g_cls_compute_enc, "useHeaps:count:", MLR_ENC_IMP(+[](MlrMTLComputeCommandEncoder*, objc::SEL, const void*, uint64_t) {}));
    objc::register_method(g_cls_compute_enc, "useResource:usage:", MLR_ENC_IMP(+[](MlrMTLComputeCommandEncoder*, objc::SEL, void*, uint64_t) {}));
    objc::register_method(g_cls_compute_enc, "useResources:count:usage:", MLR_ENC_IMP(+[](MlrMTLComputeCommandEncoder*, objc::SEL, const void*, uint64_t, uint64_t) {}));
    objc::register_method(g_cls_compute_enc, "setBuffer:offset:atIndex:",
        MLR_ENC_IMP(+[](MlrMTLComputeCommandEncoder* enc, objc::SEL, MlrMTLBuffer* buf, uint64_t off, uint64_t idx) {
            if (!enc || idx >= 32) return;
            enc->cs_span[idx] = heapmem::back_bound(buf ? &buf->vk_buf : nullptr, off);
            uint64_t base = buf ? buf->vk_buf.device_address : 0;
            enc->cs_buf_base[idx] = base;
            ubo_slot_set_buffer(enc->cs_ubo, idx, buf);
            cenc_set_buffer_slot(enc, idx, base ? (base + off) : 0);
        }));
    objc::register_method(g_cls_compute_enc, "setBufferOffset:atIndex:",
        MLR_ENC_IMP(+[](MlrMTLComputeCommandEncoder* enc, objc::SEL, uint64_t off, uint64_t idx) {
            if (!enc || idx >= 32 || !enc->cs_buf_base[idx]) return;
            if (enc->cs_span[idx]) heapmem::back_range(enc->cs_span[idx], off, 1, /*blit=*/false);
            cenc_set_buffer_slot(enc, idx, enc->cs_buf_base[idx] + off);
        }));
    objc::register_method(g_cls_compute_enc, "setBuffers:offsets:withRange:",
        MLR_ENC_IMP(+[](MlrMTLComputeCommandEncoder* enc, objc::SEL, MlrMTLBuffer* const* bufs, const uint64_t* offs, NSRange r) {
            if (!enc) return;
            for (uint64_t i = 0; i < r.length && (r.location + i) < 32; ++i) {
                uint64_t idx = r.location + i;
                MlrMTLBuffer* b = bufs ? bufs[i] : nullptr;
                uint64_t off = offs ? offs[i] : 0;
                enc->cs_span[idx] = heapmem::back_bound(b ? &b->vk_buf : nullptr, off);
                uint64_t base = b ? b->vk_buf.device_address : 0;
                enc->cs_buf_base[idx] = base;
                ubo_slot_set_buffer(enc->cs_ubo, idx, b);
                cenc_set_buffer_slot(enc, idx, base ? (base + off) : 0);
            }
        }));
    objc::register_method(g_cls_compute_enc, "setBytes:length:atIndex:",
        MLR_ENC_IMP(+[](MlrMTLComputeCommandEncoder* enc, objc::SEL, const void* bytes, uint64_t len, uint64_t idx) {
            if (!enc || idx >= 32 || !bytes || len == 0) return;
            VkBuffer vb = VK_NULL_HANDLE;
            VkDeviceSize vo = 0;
            uint64_t bda = alloc_args_ring(enc->cmd_buf, enc->cmd_buf, bytes, static_cast<size_t>(len), &vb, &vo);
            enc->cs_buf_base[idx] = bda;
            enc->cs_span[idx] = 0;
            ubo_slot_set_ring(enc->cs_ubo, idx, vb, bda, vo, kArgsRingBytes);
            cenc_set_buffer_slot(enc, idx, bda);
        }));
    objc::register_method(g_cls_compute_enc, "setTexture:atIndex:",
        MLR_ENC_IMP(+[](MlrMTLComputeCommandEncoder* enc, objc::SEL, MlrMTLTexture* tex, uint64_t idx) {
            if (!enc || idx >= kMaxStageTextures) return;
            note_high_texture(idx, tex ? 1u : 0u);
            cenc_set_table_word(enc, enc->cs_args.texture(idx),
                                (tex && tex->gpu_id >= 0x10000001ULL) ? static_cast<uint32_t>(tex->gpu_id - 0x10000001ULL)
                                                                      : 0u);
            if (tex) note_beyond_compute(enc->cmd_buf);
            cube_trace::note_bind("compute", enc->cmd_buf, enc, tex, idx);
            if (idx < 4) enc->cs_tex_obj[idx] = tex;
        }));
    objc::register_method(g_cls_compute_enc, "setTextures:withRange:",
        MLR_ENC_IMP(+[](MlrMTLComputeCommandEncoder* enc, objc::SEL, MlrMTLTexture* const* texs, NSRange r) {
            if (!enc) return;
            for (uint64_t i = 0; i < r.length && (r.location + i) < kMaxStageTextures; ++i) {
                MlrMTLTexture* t = texs ? texs[i] : nullptr;
                note_high_texture(r.location + i, t ? 1u : 0u);
                cenc_set_table_word(enc, enc->cs_args.texture(r.location + i),
                                    (t && t->gpu_id >= 0x10000001ULL) ? static_cast<uint32_t>(t->gpu_id - 0x10000001ULL)
                                                                      : 0u);
                if (t) note_beyond_compute(enc->cmd_buf);
                cube_trace::note_bind("compute", enc->cmd_buf, enc, t, r.location + i);
                if (r.location + i < 4) enc->cs_tex_obj[r.location + i] = t;
            }
        }));
    objc::register_method(g_cls_compute_enc, "setSamplerState:atIndex:",
        MLR_ENC_IMP(+[](MlrMTLComputeCommandEncoder* enc, objc::SEL, ExtraMetalTypes::SamplerState* smp, uint64_t idx) {
            if (!enc || idx >= 16) return;
            cenc_set_table_word(enc, enc->cs_args.samplers[idx],
                                (smp && smp->gpu_id >= 0x20000001ULL) ? static_cast<uint32_t>(smp->gpu_id - 0x20000001ULL)
                                                                      : 0u);
        }));
    objc::register_method(g_cls_compute_enc, "setSamplerState:lodMinClamp:lodMaxClamp:atIndex:",
        MLR_ENC_IMP(+[](MlrMTLComputeCommandEncoder* enc, objc::SEL, ExtraMetalTypes::SamplerState* smp, float low, float high, uint64_t idx) {
            if (enc && idx < 16) cenc_set_table_word(enc, enc->cs_args.samplers[idx], ExtraMetalTypes::slot_with_levels(smp, low, high));
        }));
    objc::register_method(g_cls_compute_enc, "setSamplerStates:lodMinClamps:lodMaxClamps:withRange:",
        MLR_ENC_IMP(+[](MlrMTLComputeCommandEncoder* enc, objc::SEL, ExtraMetalTypes::SamplerState* const* smps, const float* low,
                        const float* high, NSRange r) {
            if (!enc) return;
            for (uint64_t i = 0; i < r.length && (r.location + i) < 16; ++i) {
                auto* s = smps ? smps[i] : nullptr;
                cenc_set_table_word(enc, enc->cs_args.samplers[r.location + i],
                                    low && high ? ExtraMetalTypes::slot_with_levels(s, low[i], high[i]) : ExtraMetalTypes::slot_of(s));
            }
        }));
    objc::register_method(g_cls_compute_enc, "setSamplerStates:withRange:",
        MLR_ENC_IMP(+[](MlrMTLComputeCommandEncoder* enc, objc::SEL, ExtraMetalTypes::SamplerState* const* smps, NSRange r) {
            if (!enc) return;
            for (uint64_t i = 0; i < r.length && (r.location + i) < 16; ++i) {
                auto* s = smps ? smps[i] : nullptr;
                cenc_set_table_word(enc, enc->cs_args.samplers[r.location + i],
                                    (s && s->gpu_id >= 0x20000001ULL) ? static_cast<uint32_t>(s->gpu_id - 0x20000001ULL)
                                                                      : 0u);
            }
        }));
    objc::register_method(g_cls_compute_enc, "setThreadgroupMemoryLength:atIndex:", MLR_ENC_IMP(+[](MlrMTLComputeCommandEncoder* enc, objc::SEL, uint64_t length, uint64_t index) {
        if (!enc) return;
        if (index < kThreadgroupArgs) {
            enc->threadgroup_words[index] = static_cast<uint32_t>((std::min<uint64_t>(length, kMaxThreadgroupBytes) + 3) / 4);
            return;
        }
        static std::atomic<bool> s_said{false};
        if (!s_said.exchange(true)) {
            MLR_LOGW(kTag, "setThreadgroupMemoryLength: index %llu is past the %u this runtime keeps", static_cast<unsigned long long>(index),
                     kThreadgroupArgs);
        }
    }));
    // Recorded by the next dispatch; a serial encoder's dispatches have a barrier each anyway.
    objc::register_method(g_cls_compute_enc, "memoryBarrierWithScope:", MLR_ENC_IMP(+[](MlrMTLComputeCommandEncoder* enc, objc::SEL, uint64_t) {
        if (enc) enc->barrier_due = true;
    }));
    objc::register_method(g_cls_compute_enc, "memoryBarrierWithResources:count:", MLR_ENC_IMP(+[](MlrMTLComputeCommandEncoder* enc, objc::SEL, const void*, uint64_t) {
        if (enc) enc->barrier_due = true;
    }));
    objc::register_method(g_cls_compute_enc, "dispatchThreadgroups:threadsPerThreadgroup:", MLR_ENC_IMP(&cenc_dispatch));
    // setStageInRegion: -- the vertices (x) and instances (y) a kernel with [[stage_in]] is run for. Unity sends it
    // before every hull-kernel dispatch (UnityPlayer 6000.3.19 + 0x11d706c: origin (0, base instance, 0), size
    // (patches * control points, instances, 1)). Not implemented up to 0.3.55. The size clips the dispatch
    // (cenc_dispatch); the origin is kept out: a non-zero x origin would shift every fetch and is logged.
    objc::register_method(g_cls_compute_enc, "setStageInRegion:", MLR_ENC_IMP(+[](MlrMTLComputeCommandEncoder* enc, objc::SEL, MTLRegion r) {
        if (!enc) return;
        enc->stage_in_grid[0] = static_cast<uint32_t>(std::min<uint64_t>(r.size.width, UINT32_MAX));
        enc->stage_in_grid[1] = static_cast<uint32_t>(std::min<uint64_t>(std::max<uint64_t>(r.size.height, 1), UINT32_MAX));
        enc->stage_in_grid[2] = static_cast<uint32_t>(std::min<uint64_t>(std::max<uint64_t>(r.size.depth, 1), UINT32_MAX));
        static std::atomic<uint32_t> s_log{0}, s_warn{0};
        if (s_log.fetch_add(1, std::memory_order_relaxed) < 4) {
            MLR_LOGI(kTag, "setStageInRegion: origin (%llu, %llu, %llu) size %llu x %llu x %llu (first 4 logged)",
                     static_cast<unsigned long long>(r.origin.x), static_cast<unsigned long long>(r.origin.y),
                     static_cast<unsigned long long>(r.origin.z), static_cast<unsigned long long>(r.size.width),
                     static_cast<unsigned long long>(r.size.height), static_cast<unsigned long long>(r.size.depth));
        }
        if (r.origin.x != 0 && s_warn.fetch_add(1, std::memory_order_relaxed) < 4) {
            MLR_LOGW(kTag, "setStageInRegion: x origin %llu is not applied: the kernel fetches its vertices from 0",
                     static_cast<unsigned long long>(r.origin.x));
        }
    }));
    objc::register_method(g_cls_compute_enc, "setStageInRegionWithIndirectBuffer:indirectBufferOffset:", MLR_ENC_IMP(+[](MlrMTLComputeCommandEncoder*, objc::SEL, void*, uint64_t) {
        static std::atomic<uint32_t> s_warn{0};
        if (s_warn.fetch_add(1, std::memory_order_relaxed) < 4) {
            MLR_LOGW(kTag, "setStageInRegionWithIndirectBuffer: not implemented: the stage-in region stays as it was");
        }
    }));
    objc::register_method(g_cls_compute_enc, "dispatchThreads:threadsPerThreadgroup:", MLR_ENC_IMP(&cenc_dispatch_threads));
    objc::register_method(g_cls_compute_enc, "dispatchThreadgroupsWithIndirectBuffer:indirectBufferOffset:threadsPerThreadgroup:",
        MLR_ENC_IMP(+[](MlrMTLComputeCommandEncoder* enc, objc::SEL, MlrMTLBuffer* ibuf, uint64_t ioff, MTLSize tg) {
            if (!ibuf || ibuf->vk_buf.buffer == VK_NULL_HANDLE) return;
            static const uint32_t no_grid[3] = {0, 0, 0};
            PushConstantsData pc{};
            const VkPipeline pipe = cenc_prepare_dispatch_args(enc, tg, no_grid, pc);
            if (pipe == VK_NULL_HANDLE) return;
            const bool legacy = legacy_record_paths();
            if (legacy) {  // see cenc_dispatch
                RecGuard rg(enc->cmd_buf);
                if (!cenc_dispatch_prologue_locked(enc, pipe, pc, /*indirect=*/true)) return;
            }
            RecGuard rg(enc->cmd_buf);
            if (!legacy && !cenc_dispatch_prologue_locked(enc, pipe, pc, /*indirect=*/true)) return;
            cs_tg_stats::count_indirect(tg);
            vkCmdDispatchIndirect(enc->cmd_buf->cmd, ibuf->vk_buf.buffer, ioff);
            group_parts::others_locked(enc, pipe, [=](VkCommandBuffer cmd) { vkCmdDispatchIndirect(cmd, ibuf->vk_buf.buffer, ioff); });
            if (enc->active_pso) {
                if (g_perf_diag) cull_watch::note_dispatch(gbuf_log::fn_hash8(enc->active_pso->fn), enc->cmd_buf, enc->cs_args.buffers[16],
                                          0, 0, 0);
            }
            enc->cmd_buf->compute_finish_pending = true;
            diag_watch::after_dispatch(enc, 0, 0, 0);  // a game profile's scheduled watch
            if (g_bc_forensic) flush_compute_writes_locked(enc->cmd_buf);
            if (bc_wanted(enc->cmd_buf)) {
                std::vector<BcRes> res = cenc_bc_resources(enc);
                breadcrumb(enc->cmd_buf, enc->cmd_buf->cmd,
                           "dispatchIndirect " + trace_fn_tag(enc->active_pso->fn) + " tg=" + std::to_string(tg.width) + "x" +
                               std::to_string(tg.height) + "x" + std::to_string(tg.depth),
                           ibuf->vk_buf.device_address + ioff, nullptr, &res);
            }
        }));
    objc::register_method(g_cls_compute_enc, "pushDebugGroup:", MLR_ENC_IMP(&objc::unkept_arg_method));
    objc::register_method(g_cls_compute_enc, "insertDebugSignpost:", MLR_ENC_IMP(&objc::unkept_arg_method));
    objc::register_method(g_cls_compute_enc, "popDebugGroup", MLR_ENC_IMP(+[](MlrMTLComputeCommandEncoder*, objc::SEL) {}));
    objc::register_method(g_cls_compute_enc, "setLabel:", MLR_ENC_IMP(&objc::unkept_arg_method));
    objc::register_method(g_cls_compute_enc, "endEncoding", MLR_ENC_IMP(&cenc_end_encoding));

    // Ray tracing (docs/raytracing.md): acceleration structures, linked functions, function tables. Last, because it
    // adds methods to the device, heap, library, command buffer, compute pipeline and compute encoder classes. The
    // classes exist on every device; they create nothing unless the Vulkan device has ray queries, and the game does
    // not ask while supportsRaytracing says NO.
    rt::register_classes(nsobj, ExtraMetalTypes::cls_heap());
    // MTLArgumentEncoder: -[MTLFunction newArgumentEncoderWithBufferIndex:] (Resident Evil Village, 0.2.57).
    argenc::register_classes(nsobj);
    reflect::register_classes(nsobj);

    // CALayer, the class CAMetalLayer inherits from. ANGLE's Metal back end (Astro Duel 2, SDL 3 GLES) takes a window
    // only when [window isKindOfClass:[CALayer class]]: without the class the loader made a placeholder NSObject
    // subclass, the test failed and eglCreateWindowSurface gave EGL_NO_SURFACE ("Could not create GLES window surface").
    objc::ObjcClass* ca_layer = objc::lookup_class("CALayer");
    if (!ca_layer) ca_layer = objc::register_class("CALayer", nsobj);
    g_cls_layer = objc::lookup_class("CAMetalLayer");
    if (!g_cls_layer) {
        g_cls_layer = objc::register_class("CAMetalLayer", ca_layer, sizeof(MlrCAMetalLayer));
    } else {
        g_cls_layer->instance_size = std::max(g_cls_layer->instance_size, sizeof(MlrCAMetalLayer));
    }
    objc::register_class_method(g_cls_layer, "layer", ::machlator::x86::host_fn(+[](objc::ObjcClass* c, objc::SEL) -> void* {
        auto* l = static_cast<MlrCAMetalLayer*>(objc::alloc_object(c, sizeof(MlrCAMetalLayer)));
        l->pixel_format = 80;
        // macOS: drawableSize starts as the view's backing size, i.e. the (fullscreen) screen the game sees.
        const auto dc = frameworks::get_display_config();
        l->width = static_cast<uint32_t>(dc.width * dc.scale_factor);
        l->height = static_cast<uint32_t>(dc.height * dc.scale_factor);
        l->framebuffer_only = true;
        return l;
    }));
    objc::register_method(g_cls_layer, "setDevice:", ::machlator::x86::host_fn(&layer_set_device));
    objc::register_method(g_cls_layer, "device", ::machlator::x86::host_fn(+[](MlrCAMetalLayer* l, objc::SEL) -> void* { return (l && l->device) ? l->device : g_default_device; }));
    objc::register_method(g_cls_layer, "setPixelFormat:", ::machlator::x86::host_fn(&layer_set_fmt));
    objc::register_method(g_cls_layer, "pixelFormat", ::machlator::x86::host_fn(+[](MlrCAMetalLayer* l, objc::SEL) -> uint64_t { return l ? l->pixel_format : 80; }));
    objc::register_method(g_cls_layer, "setDrawableSize:", ::machlator::x86::host_fn(&layer_set_size));
    objc::register_method(g_cls_layer, "nextDrawable", ::machlator::x86::host_fn(&layer_next_drawable));
    objc::register_method(g_cls_layer, "setOpaque:", ::machlator::x86::host_fn(+[](MlrCAMetalLayer*, objc::SEL, bool) {}));
    objc::register_method(g_cls_layer, "isOpaque", ::machlator::x86::host_fn(+[](MlrCAMetalLayer*, objc::SEL) -> bool { return true; }));
    objc::register_method(g_cls_layer, "setFramebufferOnly:", ::machlator::x86::host_fn(+[](MlrCAMetalLayer* l, objc::SEL, bool v) { if (l) l->framebuffer_only = v; }));
    objc::register_method(g_cls_layer, "framebufferOnly", ::machlator::x86::host_fn(+[](MlrCAMetalLayer* l, objc::SEL) -> bool { return l ? l->framebuffer_only : true; }));
    objc::register_method(g_cls_layer, "setMagnificationFilter:", ::machlator::x86::host_fn(+[](MlrCAMetalLayer*, objc::SEL, void*) {}));
    objc::register_method(g_cls_layer, "setMinificationFilter:", ::machlator::x86::host_fn(+[](MlrCAMetalLayer*, objc::SEL, void*) {}));
    objc::register_method(g_cls_layer, "setContentsGravity:", ::machlator::x86::host_fn(+[](MlrCAMetalLayer*, objc::SEL, void*) {}));
    objc::register_method(g_cls_layer, "setBackgroundColor:", ::machlator::x86::host_fn(+[](MlrCAMetalLayer*, objc::SEL, void*) {}));
    objc::register_method(g_cls_layer, "setMaximumDrawableCount:", ::machlator::x86::host_fn(+[](MlrCAMetalLayer*, objc::SEL, uint64_t) {}));
    objc::register_method(g_cls_layer, "maximumDrawableCount", ::machlator::x86::host_fn(+[](MlrCAMetalLayer*, objc::SEL) -> uint64_t { return 3; }));
    objc::register_method(g_cls_layer, "setAllowsNextDrawableTimeout:", ::machlator::x86::host_fn(+[](MlrCAMetalLayer*, objc::SEL, bool) {}));
    objc::register_method(g_cls_layer, "allowsNextDrawableTimeout", ::machlator::x86::host_fn(+[](MlrCAMetalLayer*, objc::SEL) -> bool { return true; }));
    objc::register_method(g_cls_layer, "setDisplaySyncEnabled:", ::machlator::x86::host_fn(+[](MlrCAMetalLayer*, objc::SEL, bool) {}));
    objc::register_method(g_cls_layer, "displaySyncEnabled", ::machlator::x86::host_fn(+[](MlrCAMetalLayer*, objc::SEL) -> bool { return true; }));
    // The colour space says how the frame is encoded (update_layer_hdr): a PQ one (Cyberpunk 2077's HDR10) is copied
    // as it is or tone-mapped to SDR; an EDR RGBA16Float layer of any other is taken as extended linear sRGB (scRGB),
    // which is what Control asks for (d3d.dylib configureLayerForHDR); everything else is presented as SDR.
    objc::register_method(g_cls_layer, "setColorspace:", ::machlator::x86::host_fn(+[](MlrCAMetalLayer* l, objc::SEL, void* cs) {
        const frameworks::CgTransfer t = frameworks::cg_colorspace_transfer(cs);
        static std::atomic<uint32_t> s_logs{0};
        if (s_logs.fetch_add(1, std::memory_order_relaxed) < 4) {
            MLR_LOGI(kTag, "CAMetalLayer setColorspace: %p = %s (MTLPixelFormat %llu, wantsEDR %d)", cs,
                     frameworks::cg_transfer_name(t), static_cast<unsigned long long>(l ? l->pixel_format : 0),
                     l && l->wants_edr ? 1 : 0);
        }
        if (!l) return;
        l->colorspace = cs;
        l->transfer = t;
        update_layer_hdr(l);
    }));
    objc::register_method(g_cls_layer, "setWantsExtendedDynamicRangeContent:", ::machlator::x86::host_fn(&layer_set_wants_edr));
    objc::register_method(g_cls_layer, "setEDRMetadata:", ::machlator::x86::host_fn(+[](MlrCAMetalLayer*, objc::SEL, void*) {}));
    // CALayer geometry: the layer always covers the Android surface; drawableSize is what sizes the swapchain.
    struct LayerRect { double x, y, w, h; };  // CGRect: four doubles, passed in d0-d3
    objc::register_method(g_cls_layer, "setFrame:", ::machlator::x86::host_fn(+[](MlrCAMetalLayer*, objc::SEL, LayerRect) {}));
    objc::register_method(g_cls_layer, "setBounds:", ::machlator::x86::host_fn(+[](MlrCAMetalLayer*, objc::SEL, LayerRect) {}));
    objc::register_method(g_cls_layer, "setContentsScale:", ::machlator::x86::host_fn(+[](MlrCAMetalLayer*, objc::SEL, double) {}));
    // Palworld (UE5, 0.1.58 log 150915): layer geometry and animation calls; the layer is the whole Android surface.
    // wantsExtendedDynamicRangeContent reads back what the game set (layer_set_wants_edr; HDR output, set_hdr_output).
    objc::register_method(g_cls_layer, "setEdgeAntialiasingMask:", ::machlator::x86::host_fn(+[](MlrCAMetalLayer*, objc::SEL, uint32_t) {}));
    objc::register_method(g_cls_layer, "setAutoresizingMask:", ::machlator::x86::host_fn(+[](MlrCAMetalLayer*, objc::SEL, uint64_t) {}));
    objc::register_method(g_cls_layer, "setMasksToBounds:", ::machlator::x86::host_fn(+[](MlrCAMetalLayer*, objc::SEL, bool) {}));
    objc::register_method(g_cls_layer, "setAnchorPoint:", ::machlator::x86::host_fn(+[](MlrCAMetalLayer*, objc::SEL, double, double) {}));
    objc::register_method(g_cls_layer, "removeAllAnimations", ::machlator::x86::host_fn(+[](MlrCAMetalLayer*, objc::SEL) {}));
    objc::register_method(g_cls_layer, "wantsExtendedDynamicRangeContent", ::machlator::x86::host_fn(+[](MlrCAMetalLayer* l, objc::SEL) -> bool { return l && l->wants_edr; }));
    objc::register_method(g_cls_layer, "setPresentsWithTransaction:", ::machlator::x86::host_fn(+[](MlrCAMetalLayer*, objc::SEL, bool) {}));
    objc::register_method(g_cls_layer, "presentsWithTransaction", ::machlator::x86::host_fn(+[](MlrCAMetalLayer*, objc::SEL) -> bool { return false; }));
    // Unity's player (UnityPlayer.dylib 2020.3.12f1, +0xd40414 ...) reads the drawable size back, and the scale.
    struct LayerSize { double w, h; };  // CGSize: two doubles, returned in d0-d1
    objc::register_method(g_cls_layer, "drawableSize", ::machlator::x86::host_fn(+[](MlrCAMetalLayer* l, objc::SEL) -> LayerSize {
        return l ? LayerSize{static_cast<double>(l->width), static_cast<double>(l->height)} : LayerSize{0.0, 0.0};
    }));
    objc::register_method(g_cls_layer, "contentsScale", ::machlator::x86::host_fn(+[](MlrCAMetalLayer*, objc::SEL) -> double {
        return static_cast<double>(frameworks::get_display_config().scale_factor);
    }));
    objc::register_method(g_cls_layer, "setDrawsAsynchronously:", ::machlator::x86::host_fn(+[](MlrCAMetalLayer*, objc::SEL, bool) {}));
    // -[MTLTexture isFramebufferOnly]: a drawable's texture is (the layer's framebufferOnly, YES unless the game turned
    // it off); a texture the game made is not, it has no such usage in Metal's API.
    objc::register_method(g_cls_texture, "isFramebufferOnly", ::machlator::x86::host_fn(+[](MlrMTLTexture* t, objc::SEL) -> bool {
        return t && t->is_swapchain_image;
    }));
    // drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount: is the long form with
    // baseVertex 0 and baseInstance 0 (Metal's definition). Unity draws with it (4 call sites).
    {
        using DrawIdx = void (*)(void*, objc::SEL, uint64_t, uint64_t, uint64_t, void*, uint64_t, uint64_t, int64_t, uint64_t);
        static DrawIdx s_long = nullptr;
        static objc::SEL s_long_sel = nullptr;
        const char* long_name = "drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:baseVertex:baseInstance:";
        if (auto it = g_cls_render_enc->methods.find(long_name); it != g_cls_render_enc->methods.end()) {
            s_long = reinterpret_cast<DrawIdx>(it->second);
            s_long_sel = objc::register_selector(long_name);
            objc::register_method(g_cls_render_enc, "drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:",
                MLR_ENC_IMP(+[](void* enc, objc::SEL, uint64_t prim, uint64_t count, uint64_t type, void* buf,
                                               uint64_t off, uint64_t instances) {
                    s_long(enc, s_long_sel, prim, count, type, buf, off, instances, 0, 0);
                }));
        } else {
            MLR_LOGE(kTag, "render encoder has no %s: the instanced indexed draw without base vertex is not registered", long_name);
        }
    }
    // MTLFence: GPU ordering between encoders of one queue. Accepted and not recorded: this runtime orders encoders
    // itself (render pass dependencies, the barriers at the end of compute / blit work and before the first dispatch
    // after other work, a full barrier at every command buffer start). MTLEvents, which order several queues: mtl_events.
    {
        static std::atomic<uint32_t> s_fence_logs{0};
        auto fence_note = [](const char* what) {
            if (s_fence_logs.fetch_add(1, std::memory_order_relaxed) < 4) {
                MLR_LOGI(kTag, "%s: MTLFence accepted; encoder order comes from this runtime's own barriers (first 4 logged)", what);
            }
        };
        static void (*s_note)(const char*) = +fence_note;
        for (objc::ObjcClass* c : {g_cls_render_enc, g_cls_compute_enc, ExtraMetalTypes::cls_blit_enc()}) {
            if (!c) continue;
            objc::register_method(c, "updateFence:", ::machlator::x86::host_fn(+[](void*, objc::SEL, void*) { s_note("updateFence:"); }));
            objc::register_method(c, "waitForFence:", ::machlator::x86::host_fn(+[](void*, objc::SEL, void*) { s_note("waitForFence:"); }));
        }
        objc::register_method(g_cls_render_enc, "updateFence:afterStages:", MLR_ENC_IMP(+[](void*, objc::SEL, void*, uint64_t) { s_note("updateFence:afterStages:"); }));
        objc::register_method(g_cls_render_enc, "waitForFence:beforeStages:", MLR_ENC_IMP(+[](void*, objc::SEL, void*, uint64_t) { s_note("waitForFence:beforeStages:"); }));
    }

    g_cls_drawable = objc::register_class("MlrCAMetalDrawable", nsobj, sizeof(MlrCAMetalDrawable));
    objc::register_method(g_cls_drawable, "texture", ::machlator::x86::host_fn(&drawable_texture));
    objc::register_method(g_cls_drawable, "layer", ::machlator::x86::host_fn(+[](MlrCAMetalDrawable* d, objc::SEL) -> void* { return d ? d->layer : nullptr; }));
    objc::register_method(g_cls_drawable, "drawableID", ::machlator::x86::host_fn(+[](MlrCAMetalDrawable* d, objc::SEL) -> uint64_t { return d ? d->drawable_id : 0; }));
    objc::register_method(g_cls_drawable, "presentedTime", ::machlator::x86::host_fn(+[](MlrCAMetalDrawable* d, objc::SEL) -> double { return d ? d->presented_time : 0.0; }));
    // Timed forms present right away, like presentDrawable:afterMinimumDuration: does.
    objc::register_method(g_cls_drawable, "present", ::machlator::x86::host_fn(+[](MlrCAMetalDrawable* d, objc::SEL) {
        drawable_present_worker::enqueue(d);
    }));
    objc::register_method(g_cls_drawable, "presentAtTime:", ::machlator::x86::host_fn(+[](MlrCAMetalDrawable* d, objc::SEL, double) {
        drawable_present_worker::enqueue(d);
    }));
    objc::register_method(g_cls_drawable, "presentAfterMinimumDuration:", ::machlator::x86::host_fn(+[](MlrCAMetalDrawable* d, objc::SEL, double) {
        drawable_present_worker::enqueue(d);
    }));
    objc::register_method(g_cls_drawable, "addPresentedHandler:", ::machlator::x86::host_fn(&drawable_add_presented_handler));

    // Register Metal C entrypoints and descriptor classes in SymbolResolver
    auto reg_mtl = [&](const char* name, auto ptr) {
        resolver.register_host_library_symbol("Metal", name, ::machlator::x86::host_fn(ptr));
    };
    reg_mtl("_MTLCreateSystemDefaultDevice", +[]() -> void* {
        void* dev = mtl_create_system_default_device();
        MLR_LOGI(kTag, "MTLCreateSystemDefaultDevice() -> %p", dev);
        return dev;
    });
    reg_mtl("_MTLCopyAllDevices", &mtl_copy_all_devices);
    // MTLSharedEventListener (until 0.3.8 no such class: a game's listener was nil).
    g_cls_event_listener = objc::register_class("MTLSharedEventListener", nsobj, sizeof(MlrMTLSharedEventListener));
    objc::register_method(g_cls_event_listener, "init", ::machlator::x86::host_fn(+[](MlrMTLSharedEventListener* l, objc::SEL) -> void* {
        if (l) l->queue = darwin_dispatch_queue_create("com.apple.Metal.SharedEventListener", nullptr);
        return l;
    }));
    objc::register_method(g_cls_event_listener, "initWithDispatchQueue:", ::machlator::x86::host_fn(+[](MlrMTLSharedEventListener* l, objc::SEL, void* q) -> void* {
        if (l) l->queue = q;
        return l;
    }));
    objc::register_method(g_cls_event_listener, "dispatchQueue", ::machlator::x86::host_fn(+[](MlrMTLSharedEventListener* l, objc::SEL) -> void* { return l ? l->queue : nullptr; }));
    objc::register_class_method(g_cls_event_listener, "sharedListener", ::machlator::x86::host_fn(+[](void*, objc::SEL) -> void* {
        static MlrMTLSharedEventListener* s = [] {
            auto* l = static_cast<MlrMTLSharedEventListener*>(objc::alloc_object(g_cls_event_listener, sizeof(MlrMTLSharedEventListener)));
            l->queue = darwin_dispatch_queue_create("com.apple.Metal.SharedEventListener.shared", nullptr);
            return l;
        }();
        return s;
    }));
    reg_mtl("_OBJC_CLASS_$_MTLSharedEventListener", g_cls_event_listener);
    // CoreGraphics' MTLDevice of a display (macOS 10.11+): the one device drives every display here. A "Copy"
    // function, so the caller owns a reference. Unity 2020.3 looks it up with dlsym (UnityPlayer.dylib +0xd3fc30) and
    // treats NULL as "no Metal" (+0xd3fc5c), whatever MTLCopyAllDevices says.
    resolver.register_host_library_symbol("CoreGraphics", "_CGDirectDisplayCopyCurrentMetalDevice",
        ::machlator::x86::host_fn(+[](uint32_t display) -> void* {
            void* dev = mtl_create_system_default_device();
            MLR_LOGI(kTag, "CGDirectDisplayCopyCurrentMetalDevice(display %u) -> %p", display, dev);
            return dev;
        }));
    reg_mtl("_MTLCopyAllDevicesWithObserver", &mtl_copy_all_devices_obs);
    reg_mtl("_MTLRemoveDeviceObserver", +[](void*) {});
    reg_mtl("_OBJC_CLASS_$_MTLTextureDescriptor", g_cls_tex_desc);
    reg_mtl("_OBJC_CLASS_$_MTLHeapDescriptor", ExtraMetalTypes::cls_heap_desc());
    reg_mtl("_OBJC_CLASS_$_MTLSamplerDescriptor", ExtraMetalTypes::cls_sampler_desc());
    reg_mtl("_OBJC_CLASS_$_MTLRenderPassDescriptor", g_cls_rp_desc);
    reg_mtl("_OBJC_CLASS_$_MTLRenderPipelineDescriptor", g_cls_pso_desc);
    reg_mtl("_OBJC_CLASS_$_MTLVertexDescriptor", g_cls_vtx_desc);
    reg_mtl("_OBJC_CLASS_$_MTLVertexAttributeDescriptor", g_cls_vtx_attr);
    reg_mtl("_OBJC_CLASS_$_MTLVertexBufferLayoutDescriptor", g_cls_vtx_layout);
    reg_mtl("_OBJC_CLASS_$_MTLComputePipelineDescriptor", ExtraMetalTypes::cls_compute_desc());
    reg_mtl("_OBJC_CLASS_$_MTLDepthStencilDescriptor", ExtraMetalTypes::cls_ds_desc());
    reg_mtl("_OBJC_CLASS_$_MTLStencilDescriptor", ExtraMetalTypes::cls_stencil_desc());
    // MTLCommandBufferDescriptor (-[MTLCommandQueue commandBufferWithDescriptor:]) and MTLComputePassDescriptor
    // (-[MTLCommandBuffer computeCommandEncoderWithDescriptor:]). Of what they carry only retainedReferences is used
    // (commandBufferWithDescriptor: above) and the dispatch type (make_compute_encoder): error options and log state add
    // detail to errors the GPU does not report. Counter sample buffers of a compute pass are not sampled (sampleBufferAttachments holds nothing).
    {
        static objc::ObjcClass* s_cbd = objc::register_class("MTLCommandBufferDescriptor", nsobj, sizeof(CmdBufDesc));
        static objc::ObjcClass* s_cpd = objc::register_class("MTLComputePassDescriptor", nsobj, sizeof(ComputePassDesc));
        objc::register_method(s_cbd, "init", ::machlator::x86::host_fn(+[](CmdBufDesc* d, objc::SEL) -> void* {
            if (d) d->retained = true;
            return d;
        }));
        objc::register_method(s_cbd, "retainedReferences", ::machlator::x86::host_fn(+[](CmdBufDesc* d, objc::SEL) -> bool { return d && d->retained; }));
        objc::register_method(s_cbd, "setRetainedReferences:", ::machlator::x86::host_fn(+[](CmdBufDesc* d, objc::SEL, bool v) { if (d) d->retained = v; }));
        objc::register_method(s_cbd, "errorOptions", ::machlator::x86::host_fn(+[](CmdBufDesc* d, objc::SEL) -> uint64_t { return d ? d->error_options : 0; }));
        objc::register_method(s_cbd, "setErrorOptions:", ::machlator::x86::host_fn(+[](CmdBufDesc* d, objc::SEL, uint64_t v) { if (d) d->error_options = v; }));
        objc::register_method(s_cbd, "logState", ::machlator::x86::host_fn(+[](CmdBufDesc* d, objc::SEL) -> void* { return d ? d->log_state : nullptr; }));
        objc::register_method(s_cbd, "setLogState:", ::machlator::x86::host_fn(+[](CmdBufDesc* d, objc::SEL, void* v) { if (d) d->log_state = v; }));
        objc::register_class_method(s_cpd, "computePassDescriptor", ::machlator::x86::host_fn(+[](objc::ObjcClass* c, objc::SEL) -> void* {
            return objc::autorelease_object(objc::alloc_object(c, sizeof(ComputePassDesc)));
        }));
        objc::register_method(s_cpd, "dispatchType", ::machlator::x86::host_fn(+[](ComputePassDesc* d, objc::SEL) -> uint64_t { return d ? d->dispatch_type : 0; }));
        objc::register_method(s_cpd, "setDispatchType:", ::machlator::x86::host_fn(+[](ComputePassDesc* d, objc::SEL, uint64_t v) { if (d) d->dispatch_type = v; }));
        objc::register_method(s_cpd, "sampleBufferAttachments", ::machlator::x86::host_fn(+[](ComputePassDesc*, objc::SEL) -> void* { return nullptr; }));
        reg_mtl("_OBJC_CLASS_$_MTLCommandBufferDescriptor", s_cbd);
        reg_mtl("_OBJC_CLASS_$_MTLComputePassDescriptor", s_cpd);
    }
    // The ray tracing descriptor classes (rt::register_classes), for games that import them by name (Control).
    for (const char* name : {"MTLAccelerationStructureTriangleGeometryDescriptor",
                             "MTLAccelerationStructureBoundingBoxGeometryDescriptor",
                             "MTLPrimitiveAccelerationStructureDescriptor", "MTLInstanceAccelerationStructureDescriptor",
                             "MTLFunctionDescriptor", "MTLLinkedFunctions", "MTLVisibleFunctionTableDescriptor",
                             "MTLIntersectionFunctionTableDescriptor"}) {
        if (objc::ObjcClass* c = objc::lookup_class(name)) {
            resolver.register_host_library_symbol("Metal", std::string("_OBJC_CLASS_$_") + name, c);
            resolver.register_host_library_symbol("Metal", std::string("_OBJC_METACLASS_$_") + name, c->isa);
        }
    }

    // MTLPipelineBufferDescriptor(Array): per-buffer mutability hints of pipeline descriptors (vertexBuffers,
    // fragmentBuffers, buffers). Vulkan has no such hint, so the slots of all descriptors share one array.
    {
        struct PipelineBufferDesc : objc::ObjcObject {
            uint64_t mutability;
        };
        struct PipelineBufferDescArray : objc::ObjcObject {
            PipelineBufferDesc* slots[31];
        };
        static objc::ObjcClass* s_cls_pbd = objc::register_class("MTLPipelineBufferDescriptor", nsobj, sizeof(PipelineBufferDesc));
        static objc::ObjcClass* s_cls_pbd_arr = objc::register_class("MTLPipelineBufferDescriptorArray", nsobj, sizeof(PipelineBufferDescArray));
        objc::register_method(s_cls_pbd, "setMutability:", ::machlator::x86::host_fn(+[](PipelineBufferDesc* d, objc::SEL, uint64_t v) { if (d) d->mutability = v; }));
        objc::register_method(s_cls_pbd, "mutability", ::machlator::x86::host_fn(+[](PipelineBufferDesc* d, objc::SEL) -> uint64_t { return d ? d->mutability : 0; }));
        objc::register_method(s_cls_pbd_arr, "objectAtIndexedSubscript:", ::machlator::x86::host_fn(+[](PipelineBufferDescArray* a, objc::SEL, uint64_t i) -> void* {
            return (a && i < 31) ? a->slots[i] : nullptr;
        }));
        auto shared_array = +[](void*, objc::SEL) -> void* {
            static PipelineBufferDescArray* const s_arr = [] {
                auto* arr = static_cast<PipelineBufferDescArray*>(objc::alloc_object(s_cls_pbd_arr, sizeof(PipelineBufferDescArray)));
                for (auto*& slot : arr->slots) {
                    slot = static_cast<PipelineBufferDesc*>(objc::alloc_object(s_cls_pbd, sizeof(PipelineBufferDesc)));
                }
                return arr;
            }();
            return s_arr;
        };
        objc::register_method(g_cls_pso_desc, "vertexBuffers", ::machlator::x86::host_fn(shared_array));
        objc::register_method(g_cls_pso_desc, "fragmentBuffers", ::machlator::x86::host_fn(shared_array));
        objc::register_method(ExtraMetalTypes::cls_compute_desc(), "buffers", ::machlator::x86::host_fn(shared_array));
    }

    // Lies of P (UE4 mtlpp) allocates these descriptor classes itself through weakly bound __objc_classrefs
    // ([[MTLRenderPipelineColorAttachmentDescriptor alloc] init] in mtlpp's constructors, then calls through a method
    // table taken from the instance): a class that is not exported is a nil classref and the first call after it a
    // crash (LiesofP 1.5.0, docs: tools/macho_inspect classrefs; W = weak bind).
    objc::register_method(g_cls_pso_color, "init", default_init_imp<MlrMTLRenderPipelineColorAttachment>());
    objc::register_method(g_cls_rp_color, "init", ::machlator::x86::host_fn(+[](MlrMTLRenderPassColorAttachment* a, objc::SEL) -> void* {
        if (!a) return nullptr;
        rpatt_dtor(a);  // a second -init: the textures of the first
        construct_defaults(a);
        a->load_action = 2;  // the convention of rpdesc_init's slots
        a->store_action = 1;
        a->clear_color = {0.0, 0.0, 0.0, 1.0};
        a->clear_depth = 1.0;
        a->clear_stencil = 0;
        return a;
    }));
    // Depth and stencil attachment descriptors are colour attachment objects here (rpdesc_init makes them so, and
    // setDepthAttachment: copies the values field by field); the named subclasses only give the game its classes.
    objc::ObjcClass* rp_depth = objc::register_class("MTLRenderPassDepthAttachmentDescriptor", g_cls_rp_color, sizeof(MlrMTLRenderPassColorAttachment));
    objc::ObjcClass* rp_stencil = objc::register_class("MTLRenderPassStencilAttachmentDescriptor", g_cls_rp_color, sizeof(MlrMTLRenderPassColorAttachment));
    for (objc::ObjcClass* c : {rp_depth, rp_stencil}) {
        objc::register_method(c, "setResolveFilter:", ::machlator::x86::host_fn(+[](void*, objc::SEL, uint64_t) {}));
        objc::register_method(c, "setDepthResolveFilter:", ::machlator::x86::host_fn(+[](MlrMTLRenderPassColorAttachment* a, objc::SEL, uint64_t f) { if (a) a->depth_resolve_filter = f; }));
        objc::register_method(c, "depthResolveFilter", ::machlator::x86::host_fn(+[](MlrMTLRenderPassColorAttachment* a, objc::SEL) -> uint64_t { return a ? a->depth_resolve_filter : 0; }));
        objc::register_method(c, "setStencilResolveFilter:", ::machlator::x86::host_fn(+[](void*, objc::SEL, uint64_t) {}));
    }
    // -copy of the descriptors (NSCopying): an object of its own. Until 0.3.8 -copy answered the same object, so changing the
    // copy changed the original (NSObject's -copy now asks -copyWithZone:).
    objc::register_method(g_cls_rp_color, "copyWithZone:", ::machlator::x86::host_fn(+[](MlrMTLRenderPassColorAttachment* s, objc::SEL, void*) -> void* {
        auto* d = alloc_with_defaults<MlrMTLRenderPassColorAttachment>(s->isa);
        rpatt_copy_values(d, s);
        return d;
    }));
    objc::register_method(g_cls_rp_desc, "copyWithZone:", ::machlator::x86::host_fn(+[](MlrMTLRenderPassDescriptor* s, objc::SEL, void*) -> void* {
        auto* d = static_cast<MlrMTLRenderPassDescriptor*>(rpdesc_init(
            static_cast<MlrMTLRenderPassDescriptor*>(objc::alloc_object(s->isa, sizeof(MlrMTLRenderPassDescriptor))), nullptr));
        if (s->color_attachments) {
            for (size_t i = 0; i < s->color_attachments->atts.size(); ++i) {
                if (s->color_attachments->atts[i]) rpatt_copy_values(d->color_attachments->atts[i], s->color_attachments->atts[i]);
            }
        }
        if (s->depth_attachment) rpatt_copy_values(d->depth_attachment, s->depth_attachment);
        if (s->stencil_attachment) rpatt_copy_values(d->stencil_attachment, s->stencil_attachment);
        d->tile_width = s->tile_width;
        d->tile_height = s->tile_height;
        d->rt_width = s->rt_width;
        d->rt_height = s->rt_height;
        d->rt_array_length = s->rt_array_length;
        d->visibility_buffer = s->visibility_buffer;
        if (d->visibility_buffer) objc::retain_object(static_cast<objc::ObjcObject*>(d->visibility_buffer));
        return d;
    }));
    static auto copy_fields = [](auto* d, const auto* s) {  // every field but the object header
        const objc::ObjcObject base = *static_cast<objc::ObjcObject*>(d);
        *d = *s;
        *static_cast<objc::ObjcObject*>(d) = base;
    };
    objc::register_method(g_cls_pso_color, "copyWithZone:", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineColorAttachment* s, objc::SEL, void*) -> void* {
        auto* d = alloc_with_defaults<MlrMTLRenderPipelineColorAttachment>(g_cls_pso_color);
        copy_fields(d, s);
        return d;
    }));
    objc::register_method(g_cls_pso_desc, "copyWithZone:", ::machlator::x86::host_fn(+[](MlrMTLRenderPipelineDescriptor* s, objc::SEL, void*) -> void* {
        auto* d = static_cast<MlrMTLRenderPipelineDescriptor*>(psodesc_init(
            static_cast<MlrMTLRenderPipelineDescriptor*>(objc::alloc_object(g_cls_pso_desc, sizeof(MlrMTLRenderPipelineDescriptor))), nullptr));
        auto* atts = d->color_attachments;
        if (s->color_attachments) {
            for (size_t i = 0; i < atts->atts.size(); ++i) {
                if (s->color_attachments->atts[i]) copy_fields(atts->atts[i], s->color_attachments->atts[i]);
            }
        }
        copy_fields(d, s);
        d->color_attachments = atts;
        d->vertex_fn = nullptr;
        d->fragment_fn = nullptr;
        hold_function(d->vertex_fn, s->vertex_fn);
        hold_function(d->fragment_fn, s->fragment_fn);
        d->vertex_linked = nullptr;  // copy_fields took the pointers: the copy holds its own references
        d->fragment_linked = nullptr;
        rt::set_retained(d->vertex_linked, s->vertex_linked);
        rt::set_retained(d->fragment_linked, s->fragment_linked);
        d->vertex_desc = nullptr;
        if (s->vertex_desc) {
            d->vertex_desc = vtxdesc_new();
            vtxdesc_copy_values(d->vertex_desc, s->vertex_desc);
        }
        return d;
    }));
    objc::register_method(ExtraMetalTypes::cls_sampler_desc(), "copyWithZone:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::SamplerDesc* s, objc::SEL, void*) -> void* {
        auto* d = alloc_with_defaults<ExtraMetalTypes::SamplerDesc>(ExtraMetalTypes::cls_sampler_desc());
        copy_fields(d, s);
        return d;
    }));
    objc::register_method(ExtraMetalTypes::cls_stencil_desc(), "copyWithZone:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::StencilDesc* s, objc::SEL, void*) -> void* {
        auto* d = alloc_with_defaults<ExtraMetalTypes::StencilDesc>(ExtraMetalTypes::cls_stencil_desc());
        copy_fields(d, s);
        return d;
    }));
    objc::register_method(ExtraMetalTypes::cls_ds_desc(), "copyWithZone:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::DepthStencilDesc* s, objc::SEL, void*) -> void* {
        auto* d = alloc_with_defaults<ExtraMetalTypes::DepthStencilDesc>(ExtraMetalTypes::cls_ds_desc());
        d->depth_cmp = s->depth_cmp;
        d->depth_write = s->depth_write;
        if (s->front) ExtraMetalTypes::ds_desc_set_face(d, false, s->front);
        if (s->back) ExtraMetalTypes::ds_desc_set_face(d, true, s->back);
        return d;
    }));
    objc::register_method(ExtraMetalTypes::cls_compute_desc(), "copyWithZone:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::ComputePipelineDesc* s, objc::SEL, void*) -> void* {
        auto* d = alloc_with_defaults<ExtraMetalTypes::ComputePipelineDesc>(ExtraMetalTypes::cls_compute_desc());
        copy_fields(d, s);
        d->compute_fn = nullptr;
        hold_function(d->compute_fn, s->compute_fn);
        if (d->linked) objc::retain_object(d->linked);
        if (d->stage_in) objc::retain_object(d->stage_in);
        objc::set_object_dtor(d, &ExtraMetalTypes::cpd_dtor);
        return d;
    }));

    // MTLCompileOptions: read by newLibraryWithSource:options:error: (the MSL compiler, msl_to_air.hpp: the
    // preprocessorMacros become its defines; fast math and the language version do not change its output).
    struct CompileOptions : objc::ObjcObject {
        bool fast_math = true;
        uint64_t language_version = 0x20004;  // MTLLanguageVersion2_4
        void* macros = nullptr;
    };
    objc::ObjcClass* compile_opts = objc::register_class("MTLCompileOptions", nsobj, sizeof(CompileOptions));
    objc::register_method(compile_opts, "init", default_init_imp<CompileOptions>());
    objc::register_method(compile_opts, "setFastMathEnabled:", ::machlator::x86::host_fn(+[](CompileOptions* o, objc::SEL, bool v) { if (o) o->fast_math = v; }));
    objc::register_method(compile_opts, "fastMathEnabled", ::machlator::x86::host_fn(+[](CompileOptions* o, objc::SEL) -> bool { return o && o->fast_math; }));
    objc::register_method(compile_opts, "setLanguageVersion:", ::machlator::x86::host_fn(+[](CompileOptions* o, objc::SEL, uint64_t v) { if (o) o->language_version = v; }));
    objc::register_method(compile_opts, "languageVersion", ::machlator::x86::host_fn(+[](CompileOptions* o, objc::SEL) -> uint64_t { return o ? o->language_version : 0; }));
    // The dictionary is kept (retained; Metal copies it): Unity sets it from an autoreleased one.
    objc::register_method(compile_opts, "setPreprocessorMacros:", ::machlator::x86::host_fn(+[](CompileOptions* o, objc::SEL, void* v) {
        if (!o || o->macros == v) return;
        if (v) objc::mlr_objc_msgSend(v, objc::register_selector("retain"));
        if (o->macros) objc::mlr_objc_msgSend(o->macros, objc::register_selector("release"));
        o->macros = v;
    }));
    objc::register_method(compile_opts, "preprocessorMacros", ::machlator::x86::host_fn(+[](CompileOptions* o, objc::SEL) -> void* { return o ? o->macros : nullptr; }));
    // MTLFunctionConstantValues: the values are kept (FnConstValues) for newFunctionWithName:constantValues:, which
    // specialises the function with them (lib_new_function_with_constants). Until 0.1.105 they were only logged.
    g_cls_fn_consts = objc::register_class("MTLFunctionConstantValues", nsobj, sizeof(FnConstValues));
    static const auto fn_consts_dtor = +[](objc::ObjcObject* o) {
        auto* c = static_cast<FnConstValues*>(o);
        delete c->vals;
        c->vals = nullptr;
    };
    // One value: replaces an earlier one of the same index / name. A type function constants cannot have is kept
    // without bytes (the constant counts as defined, its value reads as 0) and logged.
    static const auto fn_const_put = +[](FnConstValues* c, objc::SEL sel, const void* value, uint64_t type,
                                         uint32_t index, const std::string& name) {
        if (!c) return;
        if (!c->vals) {
            c->vals = new std::vector<FunctionConstantValue>();
            objc::set_object_dtor(c, fn_consts_dtor);
        }
        FunctionConstantValue v;
        v.index = index;
        v.name = name;
        v.type = static_cast<uint32_t>(type);
        const uint32_t size = function_constant_bytes(v.type);
        if (size == 0) {
            MLR_LOGW(kTag, "-[MTLFunctionConstantValues %s]: MTLDataType %llu (constant %s) is not a scalar or vector "
                     "type: kept without a value", sel ? sel : "?", static_cast<unsigned long long>(type),
                     index != UINT32_MAX ? std::to_string(index).c_str() : name.c_str());
        } else if (value) {
            const auto* p = static_cast<const uint8_t*>(value);
            v.bytes.assign(p, p + size);
            lower_to_limit(g_constant_limit, name, v.type, v.bytes);  // a game's profile (metal_runtime_constant_limit.hpp)
        }
        auto& vals = *c->vals;
        auto same = std::find_if(vals.begin(), vals.end(), [&](const FunctionConstantValue& o) {
            return index != UINT32_MAX ? o.index == index : (o.index == UINT32_MAX && o.name == name);
        });
        if (same != vals.end()) {
            *same = std::move(v);
        } else {
            vals.push_back(std::move(v));
        }
    };
    objc::register_method(g_cls_fn_consts, "setConstantValue:type:atIndex:", ::machlator::x86::host_fn(+[](FnConstValues* c, objc::SEL sel, const void* v, uint64_t type, uint64_t index) {
        fn_const_put(c, sel, v, type, static_cast<uint32_t>(index), std::string());
    }));
    objc::register_method(g_cls_fn_consts, "setConstantValue:type:withName:", ::machlator::x86::host_fn(+[](FnConstValues* c, objc::SEL sel, const void* v, uint64_t type, void* nsname) {
        const char* n = nsname ? reinterpret_cast<const char* (*)(void*, objc::SEL)>(objc::mlr_objc_msgSend)(
                                     nsname, objc::register_selector("UTF8String"))
                               : nullptr;
        if (!n) return;
        fn_const_put(c, sel, v, type, UINT32_MAX, n);
    }));
    // An array of `range.length` values of one type for the indices range.location ...
    objc::register_method(g_cls_fn_consts, "setConstantValues:type:withRange:", ::machlator::x86::host_fn(+[](FnConstValues* c, objc::SEL sel, const void* v, uint64_t type, uint64_t loc, uint64_t len) {
        const uint32_t size = function_constant_bytes(static_cast<uint32_t>(type));
        for (uint64_t k = 0; k < len && k < 65536; ++k) {
            const void* p = v && size ? static_cast<const uint8_t*>(v) + k * size : nullptr;
            fn_const_put(c, sel, p, type, static_cast<uint32_t>(loc + k), std::string());
        }
    }));
    objc::register_method(g_cls_fn_consts, "reset", ::machlator::x86::host_fn(+[](FnConstValues* c, objc::SEL) {
        if (c && c->vals) c->vals->clear();
    }));
    // Programs keep their specialised functions in dictionaries under the values they were made with.
    objc::register_method(g_cls_fn_consts, "copyWithZone:", ::machlator::x86::host_fn(+[](FnConstValues* c, objc::SEL, void*) -> void* {
        auto* r = static_cast<FnConstValues*>(objc::alloc_object(g_cls_fn_consts, sizeof(FnConstValues)));
        if (c && c->vals) {
            r->vals = new std::vector<FunctionConstantValue>(*c->vals);
            objc::set_object_dtor(r, fn_consts_dtor);
        }
        return r;
    }));
    objc::register_method(g_cls_fn_consts, "isEqual:", ::machlator::x86::host_fn(+[](FnConstValues* c, objc::SEL, void* o) -> bool {
        return c == o || (c && fn_const_values_of(o) && fn_const_values_key(c) == fn_const_values_key(o));
    }));
    objc::register_method(g_cls_fn_consts, "hash", ::machlator::x86::host_fn(+[](FnConstValues* c, objc::SEL) -> uint64_t {
        return std::hash<std::string>{}(fn_const_values_key(c));
    }));
    frameworks::set_key_contents(g_cls_fn_consts, &fn_const_values_key);
    // Classes the game only names (reflection objects come back nil from the pipeline calls here).
    objc::ObjcClass* rp_refl = objc::register_class("MTLRenderPipelineReflection", nsobj, sizeof(objc::ObjcObject));
    objc::ObjcClass* cp_refl = objc::register_class("MTLComputePipelineReflection", nsobj, sizeof(objc::ObjcObject));
    // MTLStageInputOutputDescriptor: UE4's CreateSeparateMetalTessellationPipeline fills one for the tessellation
    // vertex compute kernel ([desc layouts][i] setStride:/setStepFunction:/setStepRate:, [desc attributes][i]
    // setFormat:/setOffset:/setBufferIndex:, setIndexType:, setIndexBufferIndex:; IMPTable ctors at LiesofP 1.5.0
    // 0x1001aaf80 / 0x101874e6c / 0x101874fe0). A nil array element was the SIGSEGV in AttributeDescriptor::SetFormat.
    // The structs are declared before ExtraMetalTypes (its compute PSO creation reads them: stage_in_spec_of).
    static objc::ObjcClass* s_cls_stage_layout = objc::register_class("MTLBufferLayoutDescriptor", nsobj, sizeof(StageLayoutDesc));
    static objc::ObjcClass* s_cls_stage_attr = objc::register_class("MTLAttributeDescriptor", nsobj, sizeof(StageAttrDesc));
    static objc::ObjcClass* s_cls_stage_layouts = objc::register_class("MTLBufferLayoutDescriptorArray", nsobj, sizeof(StageSlotArray));
    static objc::ObjcClass* s_cls_stage_attrs = objc::register_class("MTLAttributeDescriptorArray", nsobj, sizeof(StageSlotArray));
    objc::ObjcClass* stage_io = objc::register_class("MTLStageInputOutputDescriptor", nsobj, sizeof(StageIODesc));
    objc::register_method(s_cls_stage_layout, "init", default_init_imp<StageLayoutDesc>());
    objc::register_method(s_cls_stage_attr, "init", default_init_imp<StageAttrDesc>());
    objc::register_method(s_cls_stage_layout, "setStride:", ::machlator::x86::host_fn(+[](StageLayoutDesc* l, objc::SEL, uint64_t v) { if (l) l->stride = v; }));
    objc::register_method(s_cls_stage_layout, "stride", ::machlator::x86::host_fn(+[](StageLayoutDesc* l, objc::SEL) -> uint64_t { return l ? l->stride : 0; }));
    objc::register_method(s_cls_stage_layout, "setStepFunction:", ::machlator::x86::host_fn(+[](StageLayoutDesc* l, objc::SEL, uint64_t v) { if (l) l->step_function = v; }));
    objc::register_method(s_cls_stage_layout, "stepFunction", ::machlator::x86::host_fn(+[](StageLayoutDesc* l, objc::SEL) -> uint64_t { return l ? l->step_function : 0; }));
    objc::register_method(s_cls_stage_layout, "setStepRate:", ::machlator::x86::host_fn(+[](StageLayoutDesc* l, objc::SEL, uint64_t v) { if (l) l->step_rate = v; }));
    objc::register_method(s_cls_stage_layout, "stepRate", ::machlator::x86::host_fn(+[](StageLayoutDesc* l, objc::SEL) -> uint64_t { return l ? l->step_rate : 0; }));
    objc::register_method(s_cls_stage_attr, "setFormat:", ::machlator::x86::host_fn(+[](StageAttrDesc* a, objc::SEL, uint64_t v) { if (a) a->format = v; }));
    objc::register_method(s_cls_stage_attr, "format", ::machlator::x86::host_fn(+[](StageAttrDesc* a, objc::SEL) -> uint64_t { return a ? a->format : 0; }));
    objc::register_method(s_cls_stage_attr, "setOffset:", ::machlator::x86::host_fn(+[](StageAttrDesc* a, objc::SEL, uint64_t v) { if (a) a->offset = v; }));
    objc::register_method(s_cls_stage_attr, "offset", ::machlator::x86::host_fn(+[](StageAttrDesc* a, objc::SEL) -> uint64_t { return a ? a->offset : 0; }));
    objc::register_method(s_cls_stage_attr, "setBufferIndex:", ::machlator::x86::host_fn(+[](StageAttrDesc* a, objc::SEL, uint64_t v) { if (a) a->buffer_index = v; }));
    objc::register_method(s_cls_stage_attr, "bufferIndex", ::machlator::x86::host_fn(+[](StageAttrDesc* a, objc::SEL) -> uint64_t { return a ? a->buffer_index : 0; }));
    auto stage_slot_at = +[](StageSlotArray* arr, objc::SEL sel, uint64_t i) -> void* {
        if (arr && i < kStageSlots) return arr->items[i];
        MLR_LOGW(kTag, "-[MTLStageInputOutputDescriptor array %s] index %llu out of range (%zu slots)", sel ? sel : "?",
                 static_cast<unsigned long long>(i), kStageSlots);
        return nullptr;
    };
    objc::register_method(s_cls_stage_layouts, "objectAtIndexedSubscript:", ::machlator::x86::host_fn(stage_slot_at));
    objc::register_method(s_cls_stage_attrs, "objectAtIndexedSubscript:", ::machlator::x86::host_fn(stage_slot_at));
    static void (*const s_stage_slot_set)(StageSlotArray*, uint64_t, objc::ObjcObject*) = +[](StageSlotArray* arr, uint64_t i, objc::ObjcObject* v) {
        if (!arr || i >= kStageSlots || !v) return;  // Metal copies the value into the slot; nil resets it (kept as is)
        objc::retain_object(v);
        if (arr->items[i]) objc::release_object(arr->items[i]);
        arr->items[i] = v;
    };
    objc::register_method(s_cls_stage_layouts, "setObject:atIndexedSubscript:", ::machlator::x86::host_fn(+[](StageSlotArray* arr, objc::SEL, objc::ObjcObject* v, uint64_t i) { s_stage_slot_set(arr, i, v); }));
    objc::register_method(s_cls_stage_attrs, "setObject:atIndexedSubscript:", ::machlator::x86::host_fn(+[](StageSlotArray* arr, objc::SEL, objc::ObjcObject* v, uint64_t i) { s_stage_slot_set(arr, i, v); }));
    static void (*const s_stage_array_dtor)(objc::ObjcObject*) = +[](objc::ObjcObject* o) {
        auto* arr = static_cast<StageSlotArray*>(o);
        for (auto*& item : arr->items) {
            if (item) objc::release_object(item);
            item = nullptr;
        }
    };
    static StageSlotArray* (*const s_stage_array_new)(objc::ObjcClass*, objc::ObjcClass*, size_t) =
        +[](objc::ObjcClass* arr_cls, objc::ObjcClass* item_cls, size_t item_size) -> StageSlotArray* {
            auto* arr = alloc_with_defaults<StageSlotArray>(arr_cls);
            if (!arr) return nullptr;
            for (auto*& item : arr->items) {
                item = static_cast<objc::ObjcObject*>(objc::mlr_objc_msgSend(objc::alloc_object(item_cls, item_size), objc::register_selector("init")));
            }
            objc::set_object_dtor(arr, s_stage_array_dtor);
            return arr;
        };
    static void (*const s_stage_io_dtor)(objc::ObjcObject*) = +[](objc::ObjcObject* o) {
        auto* d = static_cast<StageIODesc*>(o);
        if (d->layouts) objc::release_object(d->layouts);
        if (d->attributes) objc::release_object(d->attributes);
        d->layouts = nullptr;
        d->attributes = nullptr;
    };
    static void* (*const s_stage_io_init)(StageIODesc*, objc::SEL) = +[](StageIODesc* d, objc::SEL) -> void* {
        if (!construct_defaults(d)) return nullptr;
        d->layouts = s_stage_array_new(s_cls_stage_layouts, s_cls_stage_layout, sizeof(StageLayoutDesc));
        d->attributes = s_stage_array_new(s_cls_stage_attrs, s_cls_stage_attr, sizeof(StageAttrDesc));
        objc::set_object_dtor(d, s_stage_io_dtor);
        return d;
    };
    objc::register_method(stage_io, "init", ::machlator::x86::host_fn(s_stage_io_init));
    objc::register_class_method(stage_io, "stageInputOutputDescriptor", ::machlator::x86::host_fn(+[](objc::ObjcClass* cls, objc::SEL) -> void* {
        return objc::autorelease_object(static_cast<objc::ObjcObject*>(s_stage_io_init(static_cast<StageIODesc*>(objc::alloc_object(cls, sizeof(StageIODesc))), nullptr)));
    }));
    objc::register_method(stage_io, "layouts", ::machlator::x86::host_fn(+[](StageIODesc* d, objc::SEL) -> void* { return d ? d->layouts : nullptr; }));
    objc::register_method(stage_io, "attributes", ::machlator::x86::host_fn(+[](StageIODesc* d, objc::SEL) -> void* { return d ? d->attributes : nullptr; }));
    objc::register_method(stage_io, "setIndexType:", ::machlator::x86::host_fn(+[](StageIODesc* d, objc::SEL, uint64_t v) { if (d) d->index_type = v; }));
    objc::register_method(stage_io, "indexType", ::machlator::x86::host_fn(+[](StageIODesc* d, objc::SEL) -> uint64_t { return d ? d->index_type : 0; }));
    objc::register_method(stage_io, "setIndexBufferIndex:", ::machlator::x86::host_fn(+[](StageIODesc* d, objc::SEL, uint64_t v) { if (d) d->index_buffer_index = v; }));
    objc::register_method(stage_io, "indexBufferIndex", ::machlator::x86::host_fn(+[](StageIODesc* d, objc::SEL) -> uint64_t { return d ? d->index_buffer_index : 0; }));
    objc::register_method(stage_io, "reset", ::machlator::x86::host_fn(+[](StageIODesc* d, objc::SEL) {
        if (!d) return;
        s_stage_io_dtor(d);
        s_stage_io_init(d, nullptr);
    }));
    objc::register_method(ExtraMetalTypes::cls_compute_desc(), "setStageInputDescriptor:", ::machlator::x86::host_fn(+[](ExtraMetalTypes::ComputePipelineDesc* d, objc::SEL, objc::ObjcObject* s) {
        if (!d) return;
        // Read when the pipeline state is made (ExtraMetalTypes::stage_in_spec_of): specialization constants.
        if (s) objc::retain_object(s);
        if (d->stage_in) objc::release_object(d->stage_in);
        d->stage_in = s;
        objc::set_object_dtor(d, &ExtraMetalTypes::cpd_dtor);
    }));
    objc::register_method(ExtraMetalTypes::cls_compute_desc(), "stageInputDescriptor", ::machlator::x86::host_fn(+[](ExtraMetalTypes::ComputePipelineDesc* d, objc::SEL) -> void* { return d ? d->stage_in : nullptr; }));
    reg_mtl("_OBJC_CLASS_$_MTLBufferLayoutDescriptor", s_cls_stage_layout);
    reg_mtl("_OBJC_CLASS_$_MTLAttributeDescriptor", s_cls_stage_attr);
    reg_mtl("_OBJC_CLASS_$_MTLRenderPipelineColorAttachmentDescriptor", g_cls_pso_color);
    reg_mtl("_OBJC_CLASS_$_MTLRenderPassColorAttachmentDescriptor", g_cls_rp_color);
    reg_mtl("_OBJC_CLASS_$_MTLRenderPassDepthAttachmentDescriptor", rp_depth);
    reg_mtl("_OBJC_CLASS_$_MTLRenderPassStencilAttachmentDescriptor", rp_stencil);
    reg_mtl("_OBJC_CLASS_$_MTLCompileOptions", compile_opts);
    reg_mtl("_OBJC_CLASS_$_MTLFunctionConstantValues", g_cls_fn_consts);
    reg_mtl("_OBJC_CLASS_$_MTLRenderPipelineReflection", rp_refl);
    reg_mtl("_OBJC_CLASS_$_MTLComputePipelineReflection", cp_refl);
    reg_mtl("_OBJC_CLASS_$_MTLStageInputOutputDescriptor", stage_io);
    for (const char* name : {"MTLFXSpatialScalerDescriptor", "MTLFXTemporalScalerDescriptor"}) {
        if (objc::ObjcClass* c = objc::lookup_class(name)) {
            resolver.register_host_library_symbol("MetalFX", std::string("_OBJC_CLASS_$_") + name, c);
            reg_mtl((std::string("_OBJC_CLASS_$_") + name).c_str(), c);
        }
    }

    devextra::register_classes(resolver, nsobj);
    icb::register_classes(resolver, nsobj);
    meshdesc::register_classes(resolver, nsobj);
    meshdesc::g_sampler_slot = +[](const objc::ObjcObject* s) -> uint32_t {
        const uint64_t id = static_cast<const ExtraMetalTypes::SamplerState*>(s)->gpu_id;
        return id >= 0x20000001ULL ? static_cast<uint32_t>(id - 0x20000001ULL) : 0u;
    };

    // Autorelease is honoured for the Metal classes: their host code holds what it stores (functions, drawables,
    // events, encoders) and releases resources through the deferred queue, so an autoreleased instance can die
    // when its pool is popped, like an explicitly released one already does. Classes of the other shims keep the
    // old "autorelease does nothing" behaviour until their containers retain what they store (the "ObjC objects"
    // log line counts what that leaves behind). Marker file machlator_no_autorelease turns it off everywhere.
    const size_t managed = objc::set_pool_managed_by_prefix({"MlrMTL", "MTL", "MlrCAMetalDrawable"});
    MLR_LOGI(kTag, "Autorelease pools: %s; %zu Metal classes are pool-managed",
             objc::autorelease_enabled() ? "on" : "OFF (machlator_no_autorelease)", managed);
}
