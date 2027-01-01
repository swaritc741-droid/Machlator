// Part of metal_runtime.cpp: MTLArgumentEncoder (argument buffers written by the CPU).
// Included there, inside namespace machlator::gfx::metal and its anonymous namespace, after the shader library and
// PSO library parts: it is not a translation unit of its own and relies on everything defined above the include.
//
// Resident Evil Village (0.2.57): every shader reads its resources through one argument buffer (SPIRV-Cross's
// spvDescriptorSetBuffer0 at [[buffer(0)]]) that the game fills with -[MTLFunction newArgumentEncoderWithBufferIndex:]
// and setTexture: / setBuffer: / setSamplerState:. Without the encoder those buffers stayed zero and every pass of
// every frame wrote zeros: a black screen (frame probe 583, 0.2.56).
//
// The translator reads an argument buffer as plain memory: a texture or sampler member is its gpuResourceID (the
// bindless slot, air_lower_textures.cpp), a buffer member its gpuAddress - the Tier 2 layout games that write
// those ids themselves already use. The encoder writes the same values at the offsets the function's AIR names
// (air.struct_type_info of its air.indirect_buffer, air_argument_buffer_layout); [[id(n)]] is the member's
// air.location_index, and element i of an array member has id + i, one element size after element i - 1.
namespace argenc {

struct Layout {
    std::string fn_name;
    uint32_t buffer_index = 0;
    uint32_t size = 0, align = 8;
    std::vector<air::AirParamMeta::ArgBufMember> members;
    // What -newArgumentEncoderWithBufferIndex:reflection: answers: the buffer's MTLArgument, as pipeline reflection
    // makes it (+1; nullptr for a layout made from MTLArgumentDescriptors). Made when a game first asks for it: made for
    // every layout it was 370,000 objects in Resident Evil Village, which never asks (log of 0.6.19, issue 144).
    mutable std::atomic<objc::ObjcObject*> refl{nullptr};
    Layout() = default;
    Layout(const Layout&) = delete;
    Layout& operator=(const Layout&) = delete;
    ~Layout() {
        if (auto* r = refl.load(std::memory_order_acquire)) objc::release_object(r);
    }
};

std::atomic<uint64_t> g_created{0}, g_writes{0}, g_misses{0};
void note_writes(uint32_t n) {
    if (n) g_writes.fetch_add(n, std::memory_order_relaxed);
}

struct Encoder : objc::ObjcObject {
    std::shared_ptr<const Layout> layout;
    MlrMTLBuffer* buffer = nullptr;  // retained
    uint64_t offset = 0;
    uint32_t last = 0;    // the member written last: games write them in order, or one again and again
    uint32_t writes = 0;  // not in g_writes yet
    ~Encoder() {
        note_writes(writes);
        if (buffer) objc::release_object(buffer);
    }
};

objc::ObjcClass* g_cls = nullptr;
std::mutex g_mtx;
std::unordered_map<uint64_t, std::shared_ptr<const Layout>> g_layouts;  // guarded by g_mtx
// The same layouts by (MlrMTLFunction::lib_key, index), for functions whose bitcode was dropped: its copy lies in a file.
std::unordered_map<uint64_t, std::shared_ptr<const Layout>> g_by_lib_key;  // guarded by g_mtx

uint64_t fnv1a(const uint8_t* p, size_t n, uint64_t h = 1469598103934665603ULL) {
    for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 1099511628211ULL;
    return h;
}

// The argument buffer at `index` as the AIR `src` describes it.
bool read_argument_buffer(const MetallibFunction& src, uint32_t index, air::AirParamMeta& pm, std::string& err) {
    // A function of a library made from source (possibly specialised) has no bitcode to decode: its compiler answers.
    MetallibFunction plain;
    const bool from_source = msl::is_msl_function(split_specialized_function(src, nullptr, &plain) ? plain : src);
    return from_source ? source_argument_buffer(src, index, pm, err) : air::air_argument_buffer_layout(src, index, pm, err);
}

// The MTLArgument of `l`, made from `pm` unless it is there already.
void give_reflection(const Layout& l, const air::AirParamMeta& pm) {
    if (l.refl.load(std::memory_order_acquire)) return;
    reflect::ArgObj* refl = reflect::new_argument(pm);
    if (!refl) return;
    refl->buffer_size = l.size;
    refl->buffer_alignment = l.align;
    if (refl->buffer_pointer) {
        refl->buffer_pointer->data_size = l.size;
        refl->buffer_pointer->alignment = l.align;
    }
    objc::ObjcObject* none = nullptr;
    if (!l.refl.compare_exchange_strong(none, refl, std::memory_order_acq_rel)) objc::release_object(refl);
}

// What -newArgumentEncoderWithBufferIndex:reflection: answers for the layout of `fn`'s argument buffer.
objc::ObjcObject* reflection_of(MlrMTLFunction* fn, const Layout& l) {
    if (auto* r = l.refl.load(std::memory_order_acquire)) return r;
    MetallibFunction tmp;
    const MetallibFunction* src = reflect::air_of(fn, tmp);
    air::AirParamMeta pm;
    std::string err;
    if (src && read_argument_buffer(*src, l.buffer_index, pm, err)) {
        give_reflection(l, pm);
    } else {
        MLR_LOGW(kTag, "MTLArgumentEncoder for '%s' buffer %u: no reflection (%s)", fn->meta.name.c_str(), l.buffer_index,
                 src ? err.c_str() : "its AIR is no longer held and not in the PSO library");
    }
    return l.refl.load(std::memory_order_acquire);
}

// The layout of `fn`'s argument buffer at `index`, decoded once per function bitcode and index. `reflected`: a new one gets
// its reflection from the same reading.
std::shared_ptr<const Layout> layout_of(MlrMTLFunction* fn, uint32_t index, bool reflected) {
    if (!fn || fn->is_passthrough) return nullptr;
    const uint64_t lib_key =
        fn->meta.bitcode.empty() && fn->lib_key ? fnv1a(reinterpret_cast<const uint8_t*>(&index), sizeof(index), fn->lib_key) : 0;
    if (lib_key) {
        std::lock_guard lock(g_mtx);
        if (auto it = g_by_lib_key.find(lib_key); it != g_by_lib_key.end()) return it->second;
    }
    MetallibFunction tmp;
    const MetallibFunction* src = reflect::air_of(fn, tmp);
    if (!src) {
        MLR_LOGW(kTag, "MTLArgumentEncoder: the AIR of '%s' is no longer held and not in the PSO library: no encoder "
                 "for buffer %u", fn->meta.name.c_str(), index);
        return nullptr;
    }
    const uint64_t key = fnv1a(src->bitcode.data(), src->bitcode.size(), fnv1a(reinterpret_cast<const uint8_t*>(&index),
                                                                                sizeof(index)));
    {
        std::lock_guard lock(g_mtx);
        if (auto it = g_layouts.find(key); it != g_layouts.end()) {
            if (lib_key) g_by_lib_key.emplace(lib_key, it->second);
            return it->second;
        }
    }
    air::AirParamMeta pm;
    std::string err;
    if (!read_argument_buffer(*src, index, pm, err)) {
        MLR_LOGW(kTag, "MTLArgumentEncoder for '%s' buffer %u: %s (nil returned)", fn->meta.name.c_str(), index,
                 err.c_str());
        return nullptr;
    }
    auto l = std::make_shared<Layout>();
    l->fn_name = fn->meta.name;
    l->buffer_index = index;
    l->size = pm.arg_size;
    l->align = pm.arg_align ? pm.arg_align : 8;
    l->members = std::move(pm.arg_members);
    for (const auto& m : l->members) l->size = std::max(l->size, m.offset + m.size * m.count);
    // No Man's Sky's createFunction looks up each member's -argumentIndex by its -name in this reflection.
    if (reflected) give_reflection(*l, pm);
    static std::atomic<uint32_t> s_logs{0};
    if (s_logs.fetch_add(1, std::memory_order_relaxed) < 6) {
        std::string s;
        for (const auto& m : l->members) {
            char b[96];
            if (m.id == UINT32_MAX) {
                std::snprintf(b, sizeof(b), " %s@%u(%u)", m.name.c_str(), m.offset, m.size);
            } else {
                std::snprintf(b, sizeof(b), " [%u%s%u]%s:%s@%u(%u)", m.id, m.count > 1 ? "+" : "", m.count > 1 ? m.count : 0,
                              m.kind.size() > 4 ? m.kind.c_str() + 4 : m.kind.c_str(), m.name.c_str(), m.offset, m.size);
            }
            if (s.size() < 900) s += b;
        }
        MLR_LOGI(kTag, "MTLArgumentEncoder layout of '%s' buffer %u: %u bytes, align %u, %zu members:%s",
                 l->fn_name.c_str(), index, l->size, l->align, l->members.size(), s.c_str());
    }
    std::lock_guard lock(g_mtx);
    const auto& kept = g_layouts.emplace(key, std::move(l)).first->second;
    if (lib_key) g_by_lib_key.emplace(lib_key, kept);
    return kept;
}

// Address of [[id(id)]] in the bound argument buffer, nullptr (logged) when the layout has no such id.
uint8_t* slot_of(Encoder* e, uint64_t id, const char* what) {
    if (!e || !e->layout || !e->buffer) return nullptr;
    const auto& members = e->layout->members;
    const auto has = [id](const air::AirParamMeta::ArgBufMember& m) {
        return m.id != UINT32_MAX && id >= m.id && id < static_cast<uint64_t>(m.id) + m.count;
    };
    size_t at = e->last;  // this one or the next, else the first that has the id
    if (at >= members.size() || !has(members[at])) {
        if (++at >= members.size() || !has(members[at])) {
            for (at = 0; at < members.size() && !has(members[at]);) ++at;
        }
    }
    if (at < members.size()) {
        const auto& m = members[at];
        e->last = static_cast<uint32_t>(at);
        const uint64_t elem = m.size;
        const uint64_t off = e->offset + m.offset + (id - m.id) * elem;
        auto* base = static_cast<uint8_t*>(e->buffer->vk_buf.mapped);
        if (!base || off + std::min<uint64_t>(elem, 8) > e->buffer->vk_buf.size) {
            g_misses.fetch_add(1, std::memory_order_relaxed);
            if (log_first_time("argenc.unmapped")) {
                MLR_LOGW(kTag, "MTLArgumentEncoder (%s buffer %u): %s at id %llu lands outside the CPU mapping of the "
                         "argument buffer (offset %llu, length %llu, mapped %d): dropped",
                         e->layout->fn_name.c_str(), e->layout->buffer_index, what, static_cast<unsigned long long>(id),
                         static_cast<unsigned long long>(off), static_cast<unsigned long long>(e->buffer->vk_buf.size),
                         base ? 1 : 0);
            }
            return nullptr;
        }
        ++e->writes;
        return base + off;
    }
    g_misses.fetch_add(1, std::memory_order_relaxed);
    static std::atomic<uint32_t> s_logs{0};
    if (s_logs.fetch_add(1, std::memory_order_relaxed) < 16) {
        MLR_LOGW(kTag, "MTLArgumentEncoder (%s buffer %u): %s at id %llu, which its argument buffer does not have: "
                 "dropped", e->layout->fn_name.c_str(), e->layout->buffer_index, what,
                 static_cast<unsigned long long>(id));
    }
    return nullptr;
}

void put64(Encoder* e, uint64_t id, uint64_t v, const char* what) {
    if (uint8_t* p = slot_of(e, id, what)) std::memcpy(p, &v, sizeof(v));
}

// The resource's gpuResourceID (textures and sampler states answer it with their bindless slot id).
uint64_t resource_id(void* o) {
    static const objc::SEL sel = objc::register_selector("gpuResourceID");
    if (!o) return 0;
    return reinterpret_cast<uint64_t (*)(void*, objc::SEL)>(&objc::mlr_objc_msgSend)(o, sel);
}
uint64_t tex_id(void* t) {
    if (t && static_cast<objc::ObjcObject*>(t)->isa == g_cls_texture) return static_cast<MlrMTLTexture*>(t)->gpu_id;
    return resource_id(t);
}
uint64_t smp_id(void* s) { return resource_id(s); }
uint64_t buf_addr(void* b, uint64_t off) {
    return b ? static_cast<MlrMTLBuffer*>(b)->vk_buf.device_address + off : 0;
}

void* new_encoder(MlrMTLFunction* fn, uint64_t index, bool reflected) {
    auto l = layout_of(fn, static_cast<uint32_t>(index), reflected);
    if (!l) return nullptr;
    auto* e = objc::make_object<Encoder>(g_cls);
    e->layout = std::move(l);
    const uint64_t n = g_created.fetch_add(1, std::memory_order_relaxed) + 1;
    if ((n & (n - 1)) == 0 && n >= 64) {
        size_t layouts = 0;
        {
            std::lock_guard lock(g_mtx);
            layouts = g_layouts.size();
        }
        MLR_LOGI(kTag, "MTLArgumentEncoder: %llu encoders made, %zu layouts, %llu members written, %llu dropped",
                 static_cast<unsigned long long>(n), layouts,
                 static_cast<unsigned long long>(g_writes.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_misses.load(std::memory_order_relaxed)));
    }
    return e;
}

void register_classes(objc::ObjcClass* nsobj) {
    g_cls = objc::register_class("MlrMTLArgumentEncoder", nsobj, sizeof(Encoder));
    using objc::IMP;
    objc::register_method(g_cls_function, "newArgumentEncoderWithBufferIndex:",
        ::machlator::x86::host_fn(+[](MlrMTLFunction* fn, objc::SEL, uint64_t index) -> void* { return new_encoder(fn, index, false); }));
    objc::register_method(g_cls_function, "newArgumentEncoderWithBufferIndex:reflection:",
        ::machlator::x86::host_fn(+[](MlrMTLFunction* fn, objc::SEL, uint64_t index, void** refl) -> void* {
            auto* e = static_cast<Encoder*>(new_encoder(fn, index, refl != nullptr));
            if (refl) *refl = e && e->layout ? reflection_of(fn, *e->layout) : nullptr;
            return e;
        }));
    objc::register_method(g_cls, "encodedLength", ::machlator::x86::host_fn(+[](Encoder* e, objc::SEL) -> uint64_t {
        return e && e->layout ? e->layout->size : 0;
    }));
    objc::register_method(g_cls, "alignment", ::machlator::x86::host_fn(+[](Encoder* e, objc::SEL) -> uint64_t {
        return e && e->layout ? e->layout->align : 8;
    }));
    objc::register_method(g_cls, "device", ::machlator::x86::host_fn(+[](Encoder*, objc::SEL) -> void* { return g_default_device; }));
    objc::register_method(g_cls, "label", ::machlator::x86::host_fn(+[](Encoder*, objc::SEL) -> void* { return nullptr; }));
    objc::register_method(g_cls, "setLabel:", ::machlator::x86::host_fn(&objc::unkept_arg_method));
    objc::register_method(g_cls, "setArgumentBuffer:offset:",
        ::machlator::x86::host_fn(+[](Encoder* e, objc::SEL, MlrMTLBuffer* b, uint64_t off) {
            if (!e) return;
            if (b) objc::retain_object(b);
            if (e->buffer) objc::release_object(e->buffer);
            e->buffer = b;
            e->offset = off;
        }));
    objc::register_method(g_cls, "setArgumentBuffer:startOffset:arrayElement:",
        ::machlator::x86::host_fn(+[](Encoder* e, objc::SEL, MlrMTLBuffer* b, uint64_t start, uint64_t elem) {
            if (!e || !e->layout) return;
            if (b) objc::retain_object(b);
            if (e->buffer) objc::release_object(e->buffer);
            e->buffer = b;
            const uint64_t a = std::max<uint64_t>(1, e->layout->align);
            e->offset = start + elem * ((e->layout->size + a - 1) / a * a);
        }));
    objc::register_method(g_cls, "setTexture:atIndex:",
        ::machlator::x86::host_fn(+[](Encoder* e, objc::SEL, void* t, uint64_t i) { put64(e, i, tex_id(t), "texture"); }));
    objc::register_method(g_cls, "setTextures:withRange:",
        ::machlator::x86::host_fn(+[](Encoder* e, objc::SEL, void* const* ts, NSRange r) {
            for (uint64_t k = 0; k < r.length; ++k) put64(e, r.location + k, tex_id(ts ? ts[k] : nullptr), "texture");
        }));
    objc::register_method(g_cls, "setSamplerState:atIndex:",
        ::machlator::x86::host_fn(+[](Encoder* e, objc::SEL, void* s, uint64_t i) { put64(e, i, smp_id(s), "sampler"); }));
    objc::register_method(g_cls, "setSamplerStates:withRange:",
        ::machlator::x86::host_fn(+[](Encoder* e, objc::SEL, void* const* ss, NSRange r) {
            for (uint64_t k = 0; k < r.length; ++k) put64(e, r.location + k, smp_id(ss ? ss[k] : nullptr), "sampler");
        }));
    objc::register_method(g_cls, "setBuffer:offset:atIndex:",
        ::machlator::x86::host_fn(+[](Encoder* e, objc::SEL, void* b, uint64_t off, uint64_t i) {
            put64(e, i, buf_addr(b, off), "buffer");
        }));
    objc::register_method(g_cls, "setBuffers:offsets:withRange:",
        ::machlator::x86::host_fn(+[](Encoder* e, objc::SEL, void* const* bs, const uint64_t* offs, NSRange r) {
            for (uint64_t k = 0; k < r.length; ++k) {
                put64(e, r.location + k, buf_addr(bs ? bs[k] : nullptr, offs ? offs[k] : 0), "buffer");
            }
        }));
    // Inline constants ([[id(n)]] data members): the game writes them through the returned pointer.
    objc::register_method(g_cls, "constantDataAtIndex:",
        ::machlator::x86::host_fn(+[](Encoder* e, objc::SEL, uint64_t i) -> void* { return slot_of(e, i, "constant data"); }));
    // An indirect command buffer member (command_buffer, 8 bytes): its gpuResourceID, the address shaders write its
    // commands at (metal_runtime_icb.inl).
    objc::register_method(g_cls, "setIndirectCommandBuffer:atIndex:",
        ::machlator::x86::host_fn(+[](Encoder* e, objc::SEL, void* icb, uint64_t i) {
            put64(e, i, resource_id(icb), "indirect command buffer");
        }));
    objc::register_method(g_cls, "setIndirectCommandBuffers:withRange:",
        ::machlator::x86::host_fn(+[](Encoder* e, objc::SEL, void* const* icbs, NSRange r) {
            for (uint64_t k = 0; k < r.length; ++k) {
                put64(e, r.location + k, resource_id(icbs ? icbs[k] : nullptr), "indirect command buffer");
            }
        }));
    // Nested argument buffers: not met yet (Resident Evil Village encodes flat descriptor sets); logged with the
    // game's call site when a game uses them.
    objc::register_method(g_cls, "newArgumentEncoderForBufferAtIndex:",
        ::machlator::x86::host_fn(+[](Encoder* e, objc::SEL, uint64_t i) -> void* {
            MLR_LOGW(kTag, "MTLArgumentEncoder (%s): newArgumentEncoderForBufferAtIndex:%llu (nested argument buffer) "
                     "not implemented: nil (caller %p)", e && e->layout ? e->layout->fn_name.c_str() : "?",
                     static_cast<unsigned long long>(i), __builtin_return_address(0));
            return nullptr;
        }));
    for (const char* sel : {"setRenderPipelineState:atIndex:",
                            "setComputePipelineState:atIndex:", "setAccelerationStructure:atIndex:",
                            "setVisibleFunctionTable:atIndex:", "setIntersectionFunctionTable:atIndex:"}) {
        objc::register_method(g_cls, sel, ::machlator::x86::host_fn(+[](Encoder* e, objc::SEL s, void* v, uint64_t i) {
            if (!v) return;
            static std::atomic<uint32_t> n{0};
            if (n.fetch_add(1, std::memory_order_relaxed) < 8) {
                MLR_LOGW(kTag, "MTLArgumentEncoder (%s): %s id %llu not implemented: dropped (caller %p)",
                         e && e->layout ? e->layout->fn_name.c_str() : "?", s ? s : "?",
                         static_cast<unsigned long long>(i), __builtin_return_address(0));
            }
        }));
    }
}

}  // namespace argenc
