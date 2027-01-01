// Part of metal_runtime.cpp: the rest of MTLDevice that MoltenVK and engines of their own ask for. Included there after
// the argument encoder part: it is not a translation unit of its own.
//
// Found with Path of Exile (0.3.81 log 075751: Vulkan through a MoltenVK linked into the game), from the imports the
// runtime did not have and from what MoltenVK sends to a device:
//  - the asynchronous compile calls (...completionHandler:). Without them the handler never ran, and MoltenVK waits for
//    it without a limit;
//  - argument encoders made from a list of MTLArgumentDescriptor instead of a function;
//  - the clock pair of -sampleTimestamps:gpuTimestamp:, "no counters here" for the counter API, the plain descriptor
//    classes and the CALayer properties MoltenVK reads off its surface.
namespace devextra {

extern "C" void* darwin_dispatch_get_global_queue(long identifier, unsigned long flags);

// --- Completion handlers ---------------------------------------------------------------------------------------------
// The work is done on the calling thread; the handler runs on a global queue, never inside the call: the caller may hold
// a lock that the handler takes (MoltenVK's MVKMetalCompiler does), and with Metal it runs on another thread as well.
struct Handler {
    void* block;    // a copy
    void* object;   // +1, released after the handler
    void* error;    // retained
    bool reflection;  // ^(object, reflection, error) instead of ^(object, error)
};
void run_handler(void* raw) {
    auto* h = static_cast<Handler*>(raw);
    struct Block {
        void* isa;
        int32_t flags, reserved;
        void* invoke;
    };
    {
        objc::AutoreleasePoolScope pool;
        void* fn = static_cast<Block*>(h->block)->invoke;
        if (h->reflection) {
            ::machlator::x86::callable(reinterpret_cast<void (*)(void*, void*, void*, void*)>(fn))(h->block, h->object, nullptr, h->error);
        } else {
            ::machlator::x86::callable(reinterpret_cast<void (*)(void*, void*, void*)>(fn))(h->block, h->object, h->error);
        }
    }
    darwin_Block_release(h->block);
    if (h->object) objc::release_object(static_cast<objc::ObjcObject*>(h->object));
    if (h->error) objc::release_object(static_cast<objc::ObjcObject*>(h->error));
    delete h;
}
void call_handler(void* block, void* object, void* error, bool reflection, const char* what) {
    if (!object && !error) error = make_ns_error("MTLLibraryErrorDomain", 3 /* compile failure */, std::string(what) + " failed");
    if (!block) {
        if (object) objc::release_object(static_cast<objc::ObjcObject*>(object));
        return;
    }
    if (error) objc::retain_object(static_cast<objc::ObjcObject*>(error));
    darwin_dispatch_async_f(darwin_dispatch_get_global_queue(0, 0),
                            new Handler{darwin_Block_copy(block), object, error, reflection}, &run_handler);
}
// The synchronous method of the same name, through the method table: what it does is the same work.
template <typename... A>
void* send(void* self, const char* sel, A... args) {
    return reinterpret_cast<void* (*)(void*, objc::SEL, A...)>(&objc::mlr_objc_msgSend)(self, objc::register_selector(sel), args...);
}

void register_completion_handlers() {
    using objc::IMP;
    using objc::SEL;
    objc::register_method(g_cls_device, "newLibraryWithSource:options:completionHandler:",
        ::machlator::x86::host_fn(+[](void* dev, SEL, void* src, void* opts, void* block) {
            void* err = nullptr;
            void* lib = send(dev, "newLibraryWithSource:options:error:", src, opts, &err);
            call_handler(block, lib, err, false, "newLibraryWithSource");
        }));
    objc::register_method(g_cls_device, "newRenderPipelineStateWithDescriptor:completionHandler:",
        ::machlator::x86::host_fn(+[](void* dev, SEL, void* desc, void* block) {
            void* err = nullptr;
            void* pso = send(dev, "newRenderPipelineStateWithDescriptor:error:", desc, &err);
            call_handler(block, pso, err, false, "newRenderPipelineState");
        }));
    objc::register_method(g_cls_device, "newRenderPipelineStateWithDescriptor:options:completionHandler:",
        ::machlator::x86::host_fn(+[](void* dev, SEL, void* desc, uint64_t, void* block) {
            void* err = nullptr;
            void* pso = send(dev, "newRenderPipelineStateWithDescriptor:error:", desc, &err);
            call_handler(block, pso, err, true, "newRenderPipelineState");
        }));
    objc::register_method(g_cls_device, "newComputePipelineStateWithFunction:completionHandler:",
        ::machlator::x86::host_fn(+[](void* dev, SEL, void* fn, void* block) {
            void* err = nullptr;
            void* pso = send(dev, "newComputePipelineStateWithFunction:error:", fn, &err);
            call_handler(block, pso, err, false, "newComputePipelineState");
        }));
    objc::register_method(g_cls_device, "newComputePipelineStateWithDescriptor:options:completionHandler:",
        ::machlator::x86::host_fn(+[](void* dev, SEL, void* desc, uint64_t opts, void* block) {
            void* err = nullptr;
            void* pso = send(dev, "newComputePipelineStateWithDescriptor:options:reflection:error:", desc, opts,
                             static_cast<void**>(nullptr), &err);
            call_handler(block, pso, err, true, "newComputePipelineState");
        }));
    // Over the one of rt::register_classes, which runs the handler inside the call (see above).
    objc::register_method(g_cls_library, "newFunctionWithName:constantValues:completionHandler:",
        ::machlator::x86::host_fn(+[](void* lib, SEL, void* name, void* values, void* block) {
            void* err = nullptr;
            void* fn = send(lib, "newFunctionWithName:constantValues:error:", name, values, &err);
            call_handler(block, fn, err, false, "newFunctionWithName");
        }));
}

// --- MTLArgumentDescriptor / newArgumentEncoderWithArguments: ----------------------------------------------------------
struct ArgumentDesc : objc::ObjcObject {
    uint64_t data_type = 0;  // MTLDataType
    uint64_t index = 0;
    uint64_t array_length = 0;
    uint64_t access = 0;
    uint64_t texture_type = 2;
    uint64_t constant_block_alignment = 0;
};
// Size and alignment of one MTLDataType in an argument buffer; false for a type that is no member of one.
bool member_layout(uint64_t t, uint32_t& size, uint32_t& align) {
    const auto vec = [&](uint32_t scalar, uint64_t n) { size = align = scalar * (n == 1 ? 1 : n == 2 ? 2 : 4); };
    const auto mat = [&](uint32_t scalar, uint64_t cols, uint64_t rows) {
        vec(scalar, rows);
        size *= static_cast<uint32_t>(cols);
    };
    if (t >= 3 && t <= 6) vec(4, t - 2);                                        // Float .. Float4
    else if (t >= 7 && t <= 15) mat(4, (t - 7) / 3 + 2, (t - 7) % 3 + 2);       // Float2x2 .. Float4x4
    else if (t >= 16 && t <= 19) vec(2, t - 15);                                // Half .. Half4
    else if (t >= 20 && t <= 28) mat(2, (t - 20) / 3 + 2, (t - 20) % 3 + 2);    // Half2x2 .. Half4x4
    else if (t >= 29 && t <= 36) vec(4, (t - 29) % 4 + 1);                      // Int, UInt and their vectors
    else if (t >= 37 && t <= 44) vec(2, (t - 37) % 4 + 1);                      // Short, UShort
    else if (t >= 45 && t <= 56) vec(1, (t - 45) % 4 + 1);                      // Char, UChar, Bool
    else if (t >= 58 && t <= 60) size = align = 8;                              // Texture, Sampler, Pointer
    else if (t >= 78 && t <= 80) size = align = 8;                              // pipeline states, indirect command buffer
    else if (t >= 81 && t <= 88) vec(8, (t - 81) % 4 + 1);                      // Long, ULong
    else return false;
    return true;
}
// The members in the order of their ids, each at its own alignment: how Metal lays out a Tier 2 argument buffer, and what
// a shader that declares the same ids reads (metal_runtime_arg_encoder.inl).
void* new_encoder_with_arguments(void*, objc::SEL, void* array) {
    std::vector<const ArgumentDesc*> args;
    const uint64_t n = array ? reinterpret_cast<uint64_t>(send(array, "count")) : 0;
    for (uint64_t i = 0; i < n; ++i) args.push_back(static_cast<ArgumentDesc*>(send(array, "objectAtIndex:", i)));
    std::stable_sort(args.begin(), args.end(), [](auto* a, auto* b) { return a->index < b->index; });
    auto l = std::make_shared<argenc::Layout>();
    l->fn_name = "MTLArgumentDescriptor list";
    for (const ArgumentDesc* a : args) {
        uint32_t size = 0, align = 1;
        if (!member_layout(a->data_type, size, align)) {
            MLR_LOGE(kTag, "newArgumentEncoderWithArguments: MTLDataType %llu at index %llu is not handled: nil",
                     static_cast<unsigned long long>(a->data_type), static_cast<unsigned long long>(a->index));
            return nullptr;
        }
        align = std::max(align, static_cast<uint32_t>(a->constant_block_alignment));
        air::AirParamMeta::ArgBufMember m;
        m.id = static_cast<uint32_t>(a->index);
        m.size = size;
        m.count = static_cast<uint32_t>(std::max<uint64_t>(1, a->array_length));
        m.offset = (l->size + align - 1) / align * align;
        m.kind = a->data_type == 58 ? "air.texture" : a->data_type == 59 ? "air.sampler" : a->data_type == 60 ? "air.buffer" : "";
        l->size = m.offset + m.size * m.count;
        l->align = std::max(l->align, align);
        l->members.push_back(std::move(m));
    }
    l->size = (l->size + l->align - 1) / l->align * l->align;
    auto* e = objc::make_object<argenc::Encoder>(argenc::g_cls);
    e->layout = std::move(l);
    if (log_first_time("argenc.with_arguments")) {
        MLR_LOGI(kTag, "newArgumentEncoderWithArguments: first one: %zu argument(s), %u bytes", args.size(), e->layout->size);
    }
    return e;
}

// --- Plain descriptor classes ------------------------------------------------------------------------------------------
struct CounterBufferDesc : objc::ObjcObject {
    void* counter_set = nullptr;
    uint64_t storage_mode = 0;
    uint64_t sample_count = 0;
};
struct CaptureDesc : objc::ObjcObject {
    void* object = nullptr;
    int64_t destination = 1;  // MTLCaptureDestinationDeveloperTools
    void* url = nullptr;
};
// A property of a number or of an object the descriptor does not own.
template <auto Field>
struct Prop;
template <typename T, typename V, V T::*Field>
struct Prop<Field> {
    static void add(objc::ObjcClass* c, const char* getter, const char* setter) {
        objc::register_method(c, getter, ::machlator::x86::host_fn(+[](T* d, objc::SEL) -> V { return d ? d->*Field : V{}; }));
        objc::register_method(c, setter, ::machlator::x86::host_fn(+[](T* d, objc::SEL, V v) { if (d) d->*Field = v; }));
    }
};

void register_classes(loader::SymbolResolver& resolver, objc::ObjcClass* nsobj) {
    using objc::IMP;
    using objc::SEL;
    auto reg_mtl = [&](const char* name, void* ptr) { resolver.register_host_library_symbol("Metal", name, ptr); };
    auto new_class = [&](const char* name, size_t size) {
        objc::ObjcClass* c = objc::register_class(name, nsobj, size);
        reg_mtl((std::string("_OBJC_CLASS_$_") + name).c_str(), c);
        reg_mtl((std::string("_OBJC_METACLASS_$_") + name).c_str(), c->isa);
        return c;
    };
    register_completion_handlers();

    objc::ObjcClass* arg = new_class("MTLArgumentDescriptor", sizeof(ArgumentDesc));
    objc::register_method(arg, "init", default_init_imp<ArgumentDesc>());
    objc::register_class_method(arg, "argumentDescriptor", ::machlator::x86::host_fn(+[](objc::ObjcClass* c, SEL) -> void* {
        return objc::autorelease_object(alloc_with_defaults<ArgumentDesc>(c));
    }));
    Prop<&ArgumentDesc::data_type>::add(arg, "dataType", "setDataType:");
    Prop<&ArgumentDesc::index>::add(arg, "index", "setIndex:");
    Prop<&ArgumentDesc::array_length>::add(arg, "arrayLength", "setArrayLength:");
    Prop<&ArgumentDesc::access>::add(arg, "access", "setAccess:");
    Prop<&ArgumentDesc::texture_type>::add(arg, "textureType", "setTextureType:");
    Prop<&ArgumentDesc::constant_block_alignment>::add(arg, "constantBlockAlignment", "setConstantBlockAlignment:");
    objc::register_method(g_cls_device, "newArgumentEncoderWithArguments:", ::machlator::x86::host_fn(&new_encoder_with_arguments));

    // Counter samples: no counter set (-counterSets nil, -supportsCounterSampling: NO), so nothing to sample. The classes
    // exist for a game that names them; a sample buffer is refused with an error.
    objc::ObjcClass* csb = new_class("MTLCounterSampleBufferDescriptor", sizeof(CounterBufferDesc));
    Prop<&CounterBufferDesc::counter_set>::add(csb, "counterSet", "setCounterSet:");
    Prop<&CounterBufferDesc::storage_mode>::add(csb, "storageMode", "setStorageMode:");
    Prop<&CounterBufferDesc::sample_count>::add(csb, "sampleCount", "setSampleCount:");
    objc::register_method(csb, "setLabel:", ::machlator::x86::host_fn(&objc::unkept_arg_method));
    objc::register_method(g_cls_device, "counterSets", ::machlator::x86::host_fn(+[](void*, SEL) -> void* { return nullptr; }));
    objc::register_method(g_cls_device, "newCounterSampleBufferWithDescriptor:error:",
        ::machlator::x86::host_fn(+[](void*, SEL, void*, void** err) -> void* {
            MLR_LOGW(kTag, "newCounterSampleBufferWithDescriptor: no GPU counters here (nil and an error)");
            if (err) *err = make_ns_error("MTLCounterErrorDomain", 2, "GPU counters are not available");
            return nullptr;
        }));
    // Tile functions: kernels that run in the middle of a render pass over the tiles of a tile-based GPU, with the
    // attachments and memory of the tile at hand. Vulkan has nothing like them; nil and an error, and the encoder's methods
    // for them do nothing. What reads such memory later in the pass finds zeros (air_lower_interface.cpp).
    static const auto s_no_tiles = [] {
        if (log_first_time("tile functions refused")) {
            MLR_LOGW(kTag, "Tile functions: not supported, what the game makes with them is missing from the picture");
        }
        return make_ns_error("MTLLibraryErrorDomain", 3 /* MTLLibraryErrorCompileFailure */, "tile functions are not supported");
    };
    objc::register_method(g_cls_device, "newRenderPipelineStateWithTileDescriptor:options:reflection:error:",
        ::machlator::x86::host_fn(+[](void*, SEL, void*, uint64_t, void**, void** err) -> void* {
            void* e = s_no_tiles();
            if (err) *err = e;
            return nullptr;
        }));
    objc::register_method(g_cls_device, "newRenderPipelineStateWithTileDescriptor:options:completionHandler:",
        ::machlator::x86::host_fn(+[](void*, SEL, void*, uint64_t, void* block) { call_handler(block, nullptr, s_no_tiles(), true, "Tile pipeline"); }));
    // The names a game compares a counter set's with, in Apple's texts: weak imports, read without asking for null.
    static const std::pair<const char*, const char*> kCounterNames[] = {
        {"_MTLCommonCounterSetTimestamp", "timestamp"}, {"_MTLCommonCounterSetStageUtilization", "stageutilization"},
        {"_MTLCommonCounterSetStatistic", "statistic"}, {"_MTLCommonCounterTimestamp", "GPUTimestamp"},
        {"_MTLCommonCounterTessellationInputPatches", "TessellationInputPatches"},
        {"_MTLCommonCounterVertexInvocations", "VertexInvocations"},
        {"_MTLCommonCounterPostTessellationVertexInvocations", "PostTessellationVertexInvocations"},
        {"_MTLCommonCounterClipperInvocations", "ClipperInvocations"},
        {"_MTLCommonCounterClipperPrimitivesOut", "ClipperPrimitivesOut"},
        {"_MTLCommonCounterFragmentInvocations", "FragmentInvocations"},
        {"_MTLCommonCounterFragmentsPassed", "FragmentsPassed"},
        {"_MTLCommonCounterComputeKernelInvocations", "KernelInvocations"},
        {"_MTLCommonCounterTotalCycles", "TotalCycles"}, {"_MTLCommonCounterVertexCycles", "VertexCycles"},
        {"_MTLCommonCounterTessellationCycles", "TessellationCycles"},
        {"_MTLCommonCounterPostTessellationVertexCycles", "PostTessellationVertexCycles"},
        {"_MTLCommonCounterFragmentCycles", "FragmentCycles"},
        {"_MTLCommonCounterRenderTargetWriteCycles", "RenderTargetWriteCycles"},
    };
    static void* s_counters[std::size(kCounterNames)];
    for (size_t i = 0; i < std::size(kCounterNames); ++i) {
        s_counters[i] = frameworks::cf_make_string(kCounterNames[i].second);
        reg_mtl(kCounterNames[i].first, &s_counters[i]);
    }
    // -[MTLDevice getDefaultSamplePositions:count:]: the standard places, the same as Vulkan's.
    objc::register_method(g_cls_device, "getDefaultSamplePositions:count:",
        ::machlator::x86::host_fn(+[](void*, SEL, float (*out)[2], uint64_t count) {
            static const uint8_t k1[][2] = {{8, 8}}, k2[][2] = {{12, 12}, {4, 4}}, k4[][2] = {{6, 2}, {14, 6}, {2, 10}, {10, 14}},
                k8[][2] = {{9, 5}, {7, 11}, {13, 9}, {5, 3}, {3, 13}, {1, 7}, {11, 15}, {15, 1}};
            const auto* const at = count == 1 ? k1 : count == 2 ? k2 : count == 4 ? k4 : count == 8 ? k8 : nullptr;
            for (uint64_t i = 0; out && at && i < count; ++i) {
                out[i][0] = static_cast<float>(at[i][0]) / 16.0f;
                out[i][1] = static_cast<float>(at[i][1]) / 16.0f;
            }
        }));
    // Both clocks of the pair are the one the runtime gives everywhere (mach_absolute_time, GPUStartTime).
    objc::register_method(g_cls_device, "sampleTimestamps:gpuTimestamp:",
        ::machlator::x86::host_fn(+[](void*, SEL, uint64_t* cpu, uint64_t* gpu) {
            timespec ts{};
            clock_gettime(CLOCK_MONOTONIC, &ts);
            const uint64_t ns = static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
            if (cpu) *cpu = ns;
            if (gpu) *gpu = ns;
        }));

    // A blit pass descriptor carries counter sample attachments only.
    objc::ObjcClass* bpd = new_class("MTLBlitPassDescriptor", sizeof(objc::ObjcObject));
    objc::register_class_method(bpd, "blitPassDescriptor", ::machlator::x86::host_fn(+[](objc::ObjcClass* c, SEL) -> void* {
        return objc::autorelease_object(objc::alloc_object(c, sizeof(objc::ObjcObject)));
    }));
    objc::register_method(bpd, "sampleBufferAttachments", ::machlator::x86::host_fn(+[](void*, SEL) -> void* { return nullptr; }));

    // Read by -[MTLCaptureManager startCaptureWithDescriptor:error:], which answers NO.
    objc::ObjcClass* cap = new_class("MTLCaptureDescriptor", sizeof(CaptureDesc));
    objc::register_method(cap, "init", default_init_imp<CaptureDesc>());
    Prop<&CaptureDesc::object>::add(cap, "captureObject", "setCaptureObject:");
    Prop<&CaptureDesc::destination>::add(cap, "destination", "setDestination:");
    Prop<&CaptureDesc::url>::add(cap, "outputURL", "setOutputURL:");

    // Residency sets: every resource is resident for its whole life here (useResource: / useHeap: have nothing to do
    // either), so there is no set to make. The error is written: a caller may read it without having cleared it.
    objc::register_method(g_cls_device, "newResidencySetWithDescriptor:error:",
        ::machlator::x86::host_fn(+[](void*, SEL, void*, void** err) -> void* {
            if (err) *err = nullptr;
            MLR_LOGI(kTag, "newResidencySetWithDescriptor: nil (every resource is always resident here)");
            return nullptr;
        }));
    for (const char* s : {"addResidencySet:", "removeResidencySet:"}) {
        objc::register_method(objc::lookup_class("MlrMTLCommandQueue"), s, ::machlator::x86::host_fn(+[](void*, SEL, void*) {}));
    }
    objc::register_method(g_cls_cmd_buf, "useResidencySet:", ::machlator::x86::host_fn(+[](void*, SEL, void*) {}));
    objc::register_method(g_cls_render_enc, "useHeap:stages:", MLR_ENC_IMP(+[](void*, SEL, void*, uint64_t) {}));

    // Where the GPU sits among several: one, built in.
    for (const char* s : {"peerGroupID", "location", "locationNumber", "maxTransferRate"}) {
        objc::register_method(g_cls_device, s, ::machlator::x86::host_fn(+[](void*, SEL) -> uint64_t { return 0; }));
    }
    for (const char* s : {"peerIndex", "peerCount"}) {
        objc::register_method(g_cls_device, s, ::machlator::x86::host_fn(+[](void*, SEL) -> uint32_t { return 0; }));
    }
    objc::register_method(g_cls_device, "supportsFunctionPointersFromRender", ::machlator::x86::host_fn(&dev_ret_false));

    // Textures: where a view starts in its parent (parentTexture, itself perhaps a view: not where it starts in the image),
    // where a buffer's texture starts in the buffer.
    objc::register_method(g_cls_texture, "parentRelativeLevel", ::machlator::x86::host_fn(+[](MlrMTLTexture* t, SEL) -> uint64_t { return t ? t->parent_level : 0; }));
    objc::register_method(g_cls_texture, "parentRelativeSlice", ::machlator::x86::host_fn(+[](MlrMTLTexture* t, SEL) -> uint64_t { return t ? t->parent_slice : 0; }));
    objc::register_method(g_cls_texture, "bufferOffset", ::machlator::x86::host_fn(+[](MlrMTLTexture* t, SEL) -> uint64_t { return t ? t->buf_off : 0; }));
    objc::register_method(g_cls_texture, "bufferBytesPerRow", ::machlator::x86::host_fn(+[](MlrMTLTexture* t, SEL) -> uint64_t { return t ? t->buf_bpr : 0; }));
    objc::register_method(g_cls_texture, "remoteStorageTexture", ::machlator::x86::host_fn(+[](void*, SEL) -> void* { return nullptr; }));
    static const auto of_surface = [](const MlrMTLTexture* t) {
        while (t && !t->iosurface) t = t->parent;
        return t;
    };
    objc::register_method(g_cls_texture, "iosurface", ::machlator::x86::host_fn(+[](MlrMTLTexture* t, SEL) -> void* {
        const MlrMTLTexture* const s = of_surface(t);
        return s ? s->iosurface : nullptr;
    }));
    objc::register_method(g_cls_texture, "iosurfacePlane", ::machlator::x86::host_fn(+[](MlrMTLTexture* t, SEL) -> uint64_t {
        const MlrMTLTexture* const s = of_surface(t);
        return s ? s->iosurface_plane : 0;
    }));
    // A texture over a plane of an IOSurface: one image for each plane, kept by the surface, so all textures made over it show
    // the same picture, as they do on a Mac. The surface's memory for the CPU is not that picture. Deus Ex: Mankind Divided
    // draws into such textures and puts them on the screen itself; it never looks at the memory.
    objc::register_method(g_cls_device, "newTextureWithDescriptor:iosurface:plane:",
        ::machlator::x86::host_fn(+[](MlrMTLDevice* dev, SEL, MlrMTLTextureDescriptor* desc, objc::ObjcObject* surface, uint64_t plane) -> void* {
            objc::ObjcObject** const place = desc ? frameworks::io_surface_texture(surface, plane) : nullptr;
            if (!place) {
                MLR_LOGW(kTag, "newTextureWithDescriptor:iosurface:plane: %llu: nil (no such surface or plane)", static_cast<unsigned long long>(plane));
                return nullptr;
            }
            static std::mutex s_mtx;
            std::lock_guard lock(s_mtx);
            auto* image = static_cast<MlrMTLTexture*>(*place);
            if (image && (image->width != desc->width || image->height != desc->height || image->texture_type != desc->texture_type)) {
                objc::release_object(std::exchange(image, nullptr));  // the bytes in another shape: not kept here
            }
            if (!image) image = static_cast<MlrMTLTexture*>(dev_new_texture(dev, nullptr, desc));
            *place = image;
            if (!image) return nullptr;
            static std::atomic<uint32_t> s_logs{0};
            if (s_logs.fetch_add(1, std::memory_order_relaxed) < 4) {
                MLR_LOGI(kTag, "Texture %llux%llu %s over an IOSurface: an image of its own, the surface's bytes for the CPU are not it (first 4 logged)",
                         static_cast<unsigned long long>(desc->width), static_cast<unsigned long long>(desc->height),
                         mtl_pixel_format_name(desc->pixel_format));
            }
            MlrMTLTexture* const t = heap_twin_of(image, desc);
            objc::retain_object(surface);
            t->iosurface = surface;
            t->iosurface_plane = plane;
            return t;
        }));

    // Compile options newer than fast math: like it, they do not change what the MSL compiler makes. What Relaxed and Safe
    // promise about not-a-number and the infinities is a mode of the whole run (kTranslatorAbHonestNan).
    if (objc::ObjcClass* co = objc::lookup_class("MTLCompileOptions")) {
        objc::register_method(co, "setPreserveInvariance:", ::machlator::x86::host_fn(+[](void*, SEL, bool) {}));
        objc::register_method(co, "setMathMode:", ::machlator::x86::host_fn(+[](void*, SEL, int64_t) {}));
        objc::register_method(co, "setMathFloatingPointFunctions:", ::machlator::x86::host_fn(+[](void*, SEL, int64_t) {}));
    }

    // CALayer: geometry (the layer covers the screen, in points), its delegate (the view it belongs to; not kept alive)
    // and the colour space it was given.
    struct Rect { double x, y, w, h; };
    for (const char* s : {"bounds", "frame"}) {
        objc::register_method(g_cls_layer, s, ::machlator::x86::host_fn(+[](void*, SEL) -> Rect {
            const auto dc = frameworks::get_display_config();
            return Rect{0.0, 0.0, static_cast<double>(dc.width), static_cast<double>(dc.height)};
        }));
    }
    objc::register_method(g_cls_layer, "delegate", ::machlator::x86::host_fn(+[](MlrCAMetalLayer* l, SEL) -> void* {
        void* d = l && l->delegate ? objc::weak_load_retained(l->delegate) : nullptr;
        return d ? objc::autorelease_object(static_cast<objc::ObjcObject*>(d)) : nullptr;
    }));
    objc::register_method(g_cls_layer, "setDelegate:", ::machlator::x86::host_fn(+[](MlrCAMetalLayer* l, SEL, void* d) {
        if (!l) return;
        if (!l->delegate) l->delegate = new void*(nullptr);
        objc::weak_store(l->delegate, d);
    }));
    // Layer tree: every layer covers the Android surface, so a sublayer needs no parent to be seen. ANGLE's Metal
    // back end (Astro Duel 2, SDL 3 on ANGLE) puts a CAMetalLayer of its own into the view's backing layer.
    objc::register_method(g_cls_layer, "addSublayer:", ::machlator::x86::host_fn(&objc::unkept_arg_method));
    objc::register_method(g_cls_layer, "removeFromSuperlayer", ::machlator::x86::host_fn(+[](void*, SEL) {}));
    objc::register_method(g_cls_layer, "superlayer", ::machlator::x86::host_fn(+[](void*, SEL) -> void* { return nullptr; }));
    objc::register_method(g_cls_layer, "setNeedsDisplayOnBoundsChange:", ::machlator::x86::host_fn(+[](void*, SEL, bool) {}));
    objc::register_method(g_cls_layer, "name", ::machlator::x86::host_fn(+[](void*, SEL) -> void* { return nullptr; }));
    objc::register_method(g_cls_layer, "setName:", ::machlator::x86::host_fn(&objc::unkept_arg_method));
    objc::register_method(g_cls_layer, "colorspace", ::machlator::x86::host_fn(+[](MlrCAMetalLayer* l, SEL) -> void* { return l ? l->colorspace : nullptr; }));
}

}  // namespace devextra
