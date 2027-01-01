// Part of metal_runtime.cpp: pipeline reflection, made from the functions' AIR metadata.
// Included there, inside namespace machlator::gfx::metal and its anonymous namespace, after the shader library and
// PSO library parts: it is not a translation unit of its own and relies on everything defined above the include.
//
// -newRenderPipelineStateWithDescriptor:options:reflection:error: (and the compute one) answer an
// MTLRenderPipelineReflection / MTLComputePipelineReflection when the options ask for argument or buffer type
// information: an MTLArgument for every buffer, texture and sampler of each function, with the struct a buffer points
// to (MTLStructType, its members' names, offsets and types). The Forge builds every binding of a shader from it, by
// the names of its resources and of the members of its constant buffers (Hades II). Before, the reflection was
// nil: the game bound no texture and set no constant, and drew a black screen.
//
// The AIR names each parameter (air.arg_name), its binding (air.location_index: index, count), its access and type
// (air.arg_type_name), and the struct a buffer points to (air.struct_type_info). The arguments are made on the first
// question and kept by the function, as the attribute lists are.
namespace reflect {

// The AIR of `fn`: its own bitcode, or the PSO library's copy once that was dropped (drop_fn_sources). nullptr when
// neither is there; `tmp` holds the copy.
const MetallibFunction* air_of(MlrMTLFunction* fn, MetallibFunction& tmp) {
    if (!fn || fn->is_passthrough) return nullptr;
    if (!fn->meta.bitcode.empty()) return &fn->meta;
    std::string dir;
    {
        std::lock_guard dl(g_dump_mtx);
        dir = g_debug_opts.pso_library_dir;
    }
    if (!fn->lib_key || !psolib_load_fn(dir, fn->lib_key, tmp)) return nullptr;
    tmp.name = fn->meta.name;
    tmp.stage = fn->meta.stage;
    return &tmp;
}

// Made from source (newLibraryWithSource:), specialised with function constants or not: its "bitcode" is a packed text.
bool from_source(const MetallibFunction& fn) {
    MetallibFunction inner;
    return msl::is_msl_function(fn) || (split_specialized_function(fn, nullptr, &inner) && msl::is_msl_function(inner));
}

// MTLDataType values.
enum : uint64_t {
    kDtNone = 0, kDtStruct = 1, kDtArray = 2, kDtFloat = 3, kDtHalf = 16, kDtInt = 29, kDtUInt = 33, kDtShort = 37,
    kDtUShort = 41, kDtChar = 45, kDtUChar = 49, kDtBool = 53, kDtTexture = 58, kDtSampler = 59, kDtPointer = 60,
    kDtLong = 81, kDtULong = 85,
};

// The MTLDataType of an AIR type name: "float", "half3", "uint2", "float4x4", "packed_float3", "texture2d<...>", ...
uint64_t data_type_of(std::string t) {
    if (t.rfind("packed_", 0) == 0) t.erase(0, 7);
    if (t.find('*') != std::string::npos) return kDtPointer;
    if (t.rfind("texture", 0) == 0 || t.rfind("depth", 0) == 0) return kDtTexture;
    if (t == "sampler") return kDtSampler;
    size_t n = 0;
    while (n < t.size() && std::isalpha(static_cast<unsigned char>(t[n]))) ++n;
    const std::string base = t.substr(0, n), dims = t.substr(n);
    struct Base {
        const char* name;
        uint64_t scalar;
        uint64_t matrix;  // MTLDataType of base2x2 (0 = no matrices)
    };
    static constexpr Base kBases[] = {{"float", kDtFloat, 7},   {"half", kDtHalf, 20},     {"int", kDtInt, 0},
                                      {"uint", kDtUInt, 0},     {"short", kDtShort, 0},    {"ushort", kDtUShort, 0},
                                      {"char", kDtChar, 0},     {"uchar", kDtUChar, 0},    {"bool", kDtBool, 0},
                                      {"long", kDtLong, 0},     {"ulong", kDtULong, 0}};
    for (const Base& b : kBases) {
        if (base != b.name) continue;
        if (dims.empty()) return b.scalar;
        if (dims.size() == 1 && dims[0] >= '2' && dims[0] <= '4') return b.scalar + (dims[0] - '1');
        if (b.matrix && dims.size() == 3 && dims[1] == 'x' && dims[0] >= '2' && dims[0] <= '4' && dims[2] >= '2' &&
            dims[2] <= '4') {
            return b.matrix + (dims[0] - '2') * 3 + (dims[2] - '2');  // floatCxR: Float2x2 7 ... Float4x4 15
        }
        return kDtNone;
    }
    return kDtNone;
}

// The texture type of an array of textures ("array<texture2d<float, sample>, 4>"), else `t` itself.
std::string texture_of(const std::string& t) {
    if (t.rfind("array<", 0) != 0) return t;
    const size_t comma = t.rfind(',');
    return t.substr(6, comma == std::string::npos || comma < 6 ? std::string::npos : comma - 6);
}
// MTLTextureType of "texture2d<float, sample>", "depth2d_array<float>", ...
uint64_t texture_type_of(const std::string& type) {
    const std::string t = texture_of(type);
    static constexpr std::pair<const char*, uint64_t> kTypes[] = {
        {"texture1d", 0},   {"texture1d_array", 1}, {"texture2d", 2},         {"texture2d_array", 3},
        {"texture2d_ms", 4}, {"texturecube", 5},     {"texturecube_array", 6}, {"texture3d", 7},
        {"texture2d_ms_array", 8}, {"texture_buffer", 9}, {"depth2d", 2}, {"depth2d_array", 3}, {"depth2d_ms", 4},
        {"depthcube", 5},   {"depthcube_array", 6}, {"depth2d_ms_array", 8}};
    const std::string kind = t.substr(0, t.find('<'));
    for (const auto& [name, type] : kTypes) {
        if (kind == name) return type;
    }
    return 2;
}
// MTLDataType of a texture's elements: the first template argument.
uint64_t texture_data_type_of(const std::string& type) {
    const std::string t = texture_of(type);
    const size_t lt = t.find('<');
    if (lt == std::string::npos) return kDtFloat;
    const size_t end = t.find_first_of(",>", lt);
    const uint64_t dt = data_type_of(t.substr(lt + 1, end == std::string::npos ? std::string::npos : end - lt - 1));
    return dt == kDtNone ? kDtFloat : dt;
}
// MTLArgumentAccess / MTLBindingAccess: ReadOnly 0, ReadWrite 1, WriteOnly 2.
uint64_t access_of(const std::string& a, uint64_t none) {
    if (a == "air.read") return 0;
    if (a == "air.read_write") return 1;
    if (a == "air.write") return 2;
    return none;
}

objc::ObjcClass* g_cls_type = nullptr;
objc::ObjcClass* g_cls_member = nullptr;
objc::ObjcClass* g_cls_arg = nullptr;
objc::ObjcClass* g_cls_render_refl = nullptr;
objc::ObjcClass* g_cls_compute_refl = nullptr;

void* new_string(const std::string& s) {
    auto* ns_cls = objc::lookup_class("NSString");
    void* str = ns_cls ? objc::mlr_objc_msgSend(ns_cls, objc::register_selector("alloc")) : nullptr;
    return str ? objc::mlr_objc_msgSend(str, objc::register_selector("initWithUTF8String:"), s.c_str()) : nullptr;
}
// A +1 NSArray that takes over the +1 references in `items`.
void* new_array(const std::vector<objc::ObjcObject*>& items) {
    auto* arr_cls = objc::lookup_class("NSMutableArray");
    void* arr = arr_cls ? objc::mlr_objc_msgSend(objc::mlr_objc_msgSend(arr_cls, objc::register_selector("alloc")),
                                                 objc::register_selector("init"))
                        : nullptr;
    for (objc::ObjcObject* o : items) {
        if (arr) objc::mlr_objc_msgSend(arr, objc::register_selector("addObject:"), o);
        objc::release_object(o);
    }
    return arr;
}
void release(void* o) {
    if (o) objc::release_object(static_cast<objc::ObjcObject*>(o));
}

// MTLStructType, MTLArrayType, MTLPointerType and MTLTextureReferenceType, told apart by data_type.
struct TypeObj : objc::ObjcObject {
    uint64_t data_type = kDtNone;  // Struct, Array, Pointer or Texture
    void* members = nullptr;       // struct: NSArray of MTLStructMember (+1)
    TypeObj* element = nullptr;    // array: its elements' struct / array type; pointer: the struct it points to (+1)
    uint64_t element_type = kDtNone;  // array / pointer: the elements' MTLDataType
    uint64_t length = 0, stride = 0;  // array
    uint64_t access = 0, alignment = 0, data_size = 0;  // pointer
    bool arg_buffer = false;                            // pointer: to an argument buffer
    uint64_t texture_type = 2, texture_data_type = kDtFloat;  // texture reference; pointer: access above
    bool depth = false;
    ~TypeObj() {
        release(members);
        release(element);
    }
};
struct MemberObj : objc::ObjcObject {
    void* name = nullptr;  // +1
    uint64_t offset = 0, data_type = kDtNone, argument_index = 0;
    TypeObj* type = nullptr;  // +1: the struct / array / pointer / texture reference type its data_type names
    ~MemberObj() {
        release(name);
        release(type);
    }
};
// MTLArgument, and the MTLBinding objects of vertexBindings / fragmentBindings / bindings (same values).
struct ArgObj : objc::ObjcObject {
    void* name = nullptr;  // +1
    uint64_t type = 0;     // MTLArgumentType: Buffer 0, Texture 2, Sampler 3
    uint64_t access = 0, index = 0, array_length = 1;
    bool active = true;
    uint64_t buffer_alignment = 0, buffer_size = 0, buffer_data_type = kDtNone;
    TypeObj* buffer_struct = nullptr;   // +1
    TypeObj* buffer_pointer = nullptr;  // +1
    uint64_t texture_type = 2, texture_data_type = kDtFloat;
    bool depth = false;
    ~ArgObj() {
        release(name);
        release(buffer_struct);
        release(buffer_pointer);
    }
};
// MTLRenderPipelineReflection (vertex, fragment) and MTLComputePipelineReflection (vertex = the kernel).
struct ReflObj : objc::ObjcObject {
    MlrMTLFunction* fns[2] = {};  // +1
    ~ReflObj() {
        for (MlrMTLFunction* f : fns) release(f);
    }
};

TypeObj* new_type(uint64_t data_type) {
    TypeObj* t = objc::make_object<TypeObj>(g_cls_type);
    t->data_type = data_type;
    return t;
}
TypeObj* struct_type(const std::vector<air::AirParamMeta::StructMember>& members);

// One member: its data type and, for a struct, an array, a pointer or a texture, the type object that describes it.
MemberObj* new_member(const air::AirParamMeta::StructMember& sm) {
    MemberObj* m = objc::make_object<MemberObj>(g_cls_member);
    m->name = new_string(sm.name);
    m->offset = sm.offset;
    m->argument_index = sm.id == UINT32_MAX ? 0 : sm.id;
    const uint64_t elem = !sm.members.empty() ? kDtStruct
                        : sm.kind == "air.texture" ? kDtTexture
                        : sm.kind == "air.sampler" ? kDtSampler
                        : sm.kind == "air.buffer" ? kDtPointer
                                                  : data_type_of(sm.type);
    TypeObj* elem_type = elem == kDtStruct ? struct_type(sm.members) : nullptr;
    if (elem == kDtTexture) {
        elem_type = new_type(kDtTexture);
        elem_type->texture_type = texture_type_of(sm.type);
        elem_type->texture_data_type = texture_data_type_of(sm.type);
        elem_type->depth = texture_of(sm.type).rfind("depth", 0) == 0;
    }
    if (sm.count > 0) {
        TypeObj* arr = new_type(kDtArray);
        arr->element_type = elem;
        arr->length = sm.count;
        arr->stride = sm.size;
        arr->element = elem_type;
        m->data_type = kDtArray;
        m->type = arr;
    } else {
        m->data_type = elem;
        m->type = elem_type;
    }
    return m;
}
TypeObj* struct_type(const std::vector<air::AirParamMeta::StructMember>& members) {
    std::vector<objc::ObjcObject*> items;
    for (const auto& sm : members) items.push_back(new_member(sm));
    TypeObj* t = new_type(kDtStruct);
    t->members = new_array(items);
    return t;
}

// A buffer, texture or sampler parameter as an MTLArgument (+1); nullptr for any other parameter.
ArgObj* new_argument(const air::AirParamMeta& pm) {
    const bool buffer = pm.semantic == "air.buffer" || pm.semantic == "air.indirect_buffer";
    const bool texture = pm.semantic == "air.texture";
    if (!buffer && !texture && pm.semantic != "air.sampler") return nullptr;
    ArgObj* a = objc::make_object<ArgObj>(g_cls_arg);
    a->name = new_string(pm.arg_name);
    a->type = buffer ? 0 : texture ? 2 : 3;
    a->index = pm.location_idx;
    a->array_length = pm.location_count;
    a->active = !pm.unused;
    a->access = access_of(pm.access, buffer ? 1 : 0);
    if (buffer) {
        a->buffer_size = pm.arg_size;
        a->buffer_alignment = pm.arg_align;
        if (!pm.struct_members.empty()) {
            a->buffer_data_type = kDtStruct;
            a->buffer_struct = struct_type(pm.struct_members);
        } else {
            a->buffer_data_type = data_type_of(pm.type_name);
        }
        TypeObj* p = new_type(kDtPointer);
        p->element_type = a->buffer_data_type;
        p->access = a->access;
        p->alignment = pm.arg_align;
        p->data_size = pm.arg_size;
        p->arg_buffer = pm.semantic == "air.indirect_buffer";
        if (a->buffer_struct) {
            objc::retain_object(a->buffer_struct);
            p->element = a->buffer_struct;
        }
        a->buffer_pointer = p;
    } else if (texture) {
        a->texture_type = texture_type_of(pm.type_name);
        a->texture_data_type = texture_data_type_of(pm.type_name);
        a->depth = texture_of(pm.type_name).rfind("depth", 0) == 0;
    }
    return a;
}

// The function's buffers, textures and samplers as MTLArguments: a +1 NSArray kept by the function (nil when its AIR
// is not there any more).
void* arguments_of(MlrMTLFunction* fn) {
    if (!fn) return nullptr;
    if (void* kept = fn->reflection_arguments.load(std::memory_order_acquire)) return kept;
    if (fn->no_reflection.load(std::memory_order_relaxed)) return nullptr;
    MetallibFunction tmp;
    const MetallibFunction* src = air_of(fn, tmp);
    std::vector<air::AirParamMeta> params;
    std::string err;
    if (!src || !(from_source(*src) ? msl::msl_function_params(*src, params, err) : air::air_function_params(*src, params, err))) {
        MLR_LOGW(kTag, "Pipeline reflection of '%s': %s (no arguments listed)", fn->meta.name.c_str(),
                 src ? err.c_str() : "its AIR is no longer held and not in the PSO library");
        fn->no_reflection.store(true, std::memory_order_relaxed);
        return nullptr;
    }
    std::vector<objc::ObjcObject*> items;
    for (const air::AirParamMeta& pm : params) {
        if (ArgObj* a = new_argument(pm)) items.push_back(a);
    }
    static std::atomic<uint32_t> s_logged{0};
    if (s_logged.fetch_add(1, std::memory_order_relaxed) < 8) {
        MLR_LOGI(kTag, "Pipeline reflection of '%s': %zu arguments", fn->meta.name.c_str(), items.size());
    }
    return MlrMTLFunction::keep_list(fn->reflection_arguments, new_array(items));
}

// *reflection of a pipeline made with `options`: an autoreleased reflection object when they ask for argument or
// buffer type information (MTLPipelineOptionArgumentInfo 1, BufferTypeInfo 2), nil otherwise, as in Metal.
void set_reflection(void** reflection, uint64_t options, bool compute, MlrMTLFunction* a, MlrMTLFunction* b) {
    if (!reflection) return;
    *reflection = nullptr;
    if (!(options & 3)) return;
    ReflObj* r = objc::make_object<ReflObj>(compute ? g_cls_compute_refl : g_cls_render_refl);
    r->fns[0] = a;
    r->fns[1] = b;
    for (MlrMTLFunction* f : r->fns) {
        if (f) objc::retain_object(f);
    }
    *reflection = objc::autorelease_object(r);
}

void register_classes(objc::ObjcClass* nsobj) {
    using objc::IMP;
    using objc::SEL;
    g_cls_type = objc::register_class("MlrMTLReflectionType", nsobj, sizeof(TypeObj));
    g_cls_member = objc::register_class("MlrMTLStructMember", nsobj, sizeof(MemberObj));
    g_cls_arg = objc::register_class("MlrMTLArgument", nsobj, sizeof(ArgObj));
    g_cls_render_refl = objc::register_class("MlrMTLRenderPipelineReflection", nsobj, sizeof(ReflObj));
    g_cls_compute_refl = objc::register_class("MlrMTLComputePipelineReflection", nsobj, sizeof(ReflObj));

    // MTLType and its kinds.
    objc::register_method(g_cls_type, "dataType", ::machlator::x86::host_fn(+[](TypeObj* t, SEL) -> uint64_t { return t ? t->data_type : 0; }));
    objc::register_method(g_cls_type, "members", ::machlator::x86::host_fn(+[](TypeObj* t, SEL) -> void* { return t ? t->members : nullptr; }));
    objc::register_method(g_cls_type, "memberByName:", ::machlator::x86::host_fn(+[](TypeObj* t, SEL, void* name) -> void* {
        if (!t || !t->members || !name) return nullptr;
        const std::string want = frameworks::cf_string_utf8(name);
        const auto n = reinterpret_cast<uint64_t>(objc::mlr_objc_msgSend(t->members, objc::register_selector("count")));
        for (uint64_t i = 0; i < n; ++i) {
            auto* m = static_cast<MemberObj*>(objc::mlr_objc_msgSend(t->members, objc::register_selector("objectAtIndex:"), i));
            if (m && frameworks::cf_string_utf8(m->name) == want) return m;
        }
        return nullptr;
    }));
    objc::register_method(g_cls_type, "elementType", ::machlator::x86::host_fn(+[](TypeObj* t, SEL) -> uint64_t { return t ? t->element_type : 0; }));
    objc::register_method(g_cls_type, "arrayLength", ::machlator::x86::host_fn(+[](TypeObj* t, SEL) -> uint64_t { return t ? t->length : 0; }));
    objc::register_method(g_cls_type, "stride", ::machlator::x86::host_fn(+[](TypeObj* t, SEL) -> uint64_t { return t ? t->stride : 0; }));
    objc::register_method(g_cls_type, "argumentIndexStride", ::machlator::x86::host_fn(+[](TypeObj* t, SEL) -> uint64_t {
        return t && (t->element_type == kDtTexture || t->element_type == kDtSampler || t->element_type == kDtPointer) ? 1 : 0;
    }));
    objc::register_method(g_cls_type, "elementStructType", ::machlator::x86::host_fn(+[](TypeObj* t, SEL) -> void* {
        return t && t->element && t->element->data_type == kDtStruct ? t->element : nullptr;
    }));
    objc::register_method(g_cls_type, "elementArrayType", ::machlator::x86::host_fn(+[](TypeObj* t, SEL) -> void* {
        return t && t->element && t->element->data_type == kDtArray ? t->element : nullptr;
    }));
    objc::register_method(g_cls_type, "elementTextureReferenceType", ::machlator::x86::host_fn(+[](TypeObj* t, SEL) -> void* {
        return t && t->element && t->element->data_type == kDtTexture ? t->element : nullptr;
    }));
    objc::register_method(g_cls_type, "elementPointerType", ::machlator::x86::host_fn(+[](TypeObj* t, SEL) -> void* {
        return t && t->element && t->element->data_type == kDtPointer ? t->element : nullptr;
    }));
    objc::register_method(g_cls_type, "access", ::machlator::x86::host_fn(+[](TypeObj* t, SEL) -> uint64_t { return t ? t->access : 0; }));
    objc::register_method(g_cls_type, "alignment", ::machlator::x86::host_fn(+[](TypeObj* t, SEL) -> uint64_t { return t ? t->alignment : 0; }));
    objc::register_method(g_cls_type, "dataSize", ::machlator::x86::host_fn(+[](TypeObj* t, SEL) -> uint64_t { return t ? t->data_size : 0; }));
    objc::register_method(g_cls_type, "elementIsArgumentBuffer", ::machlator::x86::host_fn(+[](TypeObj* t, SEL) -> bool { return t && t->arg_buffer; }));
    objc::register_method(g_cls_type, "textureType", ::machlator::x86::host_fn(+[](TypeObj* t, SEL) -> uint64_t { return t ? t->texture_type : 2; }));
    objc::register_method(g_cls_type, "textureDataType", ::machlator::x86::host_fn(+[](TypeObj* t, SEL) -> uint64_t { return t ? t->texture_data_type : kDtFloat; }));
    objc::register_method(g_cls_type, "isDepthTexture", ::machlator::x86::host_fn(+[](TypeObj* t, SEL) -> bool { return t && t->depth; }));

    // MTLStructMember.
    objc::register_method(g_cls_member, "name", ::machlator::x86::host_fn(+[](MemberObj* m, SEL) -> void* { return m ? m->name : nullptr; }));
    objc::register_method(g_cls_member, "offset", ::machlator::x86::host_fn(+[](MemberObj* m, SEL) -> uint64_t { return m ? m->offset : 0; }));
    objc::register_method(g_cls_member, "dataType", ::machlator::x86::host_fn(+[](MemberObj* m, SEL) -> uint64_t { return m ? m->data_type : 0; }));
    objc::register_method(g_cls_member, "argumentIndex", ::machlator::x86::host_fn(+[](MemberObj* m, SEL) -> uint64_t { return m ? m->argument_index : 0; }));
    objc::register_method(g_cls_member, "structType", ::machlator::x86::host_fn(+[](MemberObj* m, SEL) -> void* {
        return m && m->data_type == kDtStruct ? m->type : nullptr;
    }));
    objc::register_method(g_cls_member, "arrayType", ::machlator::x86::host_fn(+[](MemberObj* m, SEL) -> void* {
        return m && m->data_type == kDtArray ? m->type : nullptr;
    }));
    objc::register_method(g_cls_member, "pointerType", ::machlator::x86::host_fn(+[](MemberObj* m, SEL) -> void* {
        return m && m->data_type == kDtPointer ? m->type : nullptr;
    }));
    objc::register_method(g_cls_member, "textureReferenceType", ::machlator::x86::host_fn(+[](MemberObj* m, SEL) -> void* {
        return m && m->data_type == kDtTexture ? m->type : nullptr;
    }));

    // MTLArgument and MTLBinding (MTLBufferBinding, MTLTextureBinding: the same values).
    objc::register_method(g_cls_arg, "name", ::machlator::x86::host_fn(+[](ArgObj* a, SEL) -> void* { return a ? a->name : nullptr; }));
    objc::register_method(g_cls_arg, "type", ::machlator::x86::host_fn(+[](ArgObj* a, SEL) -> uint64_t { return a ? a->type : 0; }));
    objc::register_method(g_cls_arg, "access", ::machlator::x86::host_fn(+[](ArgObj* a, SEL) -> uint64_t { return a ? a->access : 0; }));
    objc::register_method(g_cls_arg, "index", ::machlator::x86::host_fn(+[](ArgObj* a, SEL) -> uint64_t { return a ? a->index : 0; }));
    objc::register_method(g_cls_arg, "arrayLength", ::machlator::x86::host_fn(+[](ArgObj* a, SEL) -> uint64_t { return a ? a->array_length : 1; }));
    for (const char* sel : {"isActive", "isUsed"}) {
        objc::register_method(g_cls_arg, sel, ::machlator::x86::host_fn(+[](ArgObj* a, SEL) -> bool { return a && a->active; }));
    }
    objc::register_method(g_cls_arg, "isArgument", ::machlator::x86::host_fn(+[](ArgObj*, SEL) -> bool { return false; }));
    objc::register_method(g_cls_arg, "bufferAlignment", ::machlator::x86::host_fn(+[](ArgObj* a, SEL) -> uint64_t { return a ? a->buffer_alignment : 0; }));
    objc::register_method(g_cls_arg, "bufferDataSize", ::machlator::x86::host_fn(+[](ArgObj* a, SEL) -> uint64_t { return a ? a->buffer_size : 0; }));
    objc::register_method(g_cls_arg, "bufferDataType", ::machlator::x86::host_fn(+[](ArgObj* a, SEL) -> uint64_t { return a ? a->buffer_data_type : 0; }));
    objc::register_method(g_cls_arg, "bufferStructType", ::machlator::x86::host_fn(+[](ArgObj* a, SEL) -> void* { return a ? a->buffer_struct : nullptr; }));
    objc::register_method(g_cls_arg, "bufferPointerType", ::machlator::x86::host_fn(+[](ArgObj* a, SEL) -> void* { return a ? a->buffer_pointer : nullptr; }));
    objc::register_method(g_cls_arg, "textureType", ::machlator::x86::host_fn(+[](ArgObj* a, SEL) -> uint64_t { return a ? a->texture_type : 2; }));
    objc::register_method(g_cls_arg, "textureDataType", ::machlator::x86::host_fn(+[](ArgObj* a, SEL) -> uint64_t { return a ? a->texture_data_type : kDtFloat; }));
    for (const char* sel : {"isDepthTexture", "depth"}) {
        objc::register_method(g_cls_arg, sel, ::machlator::x86::host_fn(+[](ArgObj* a, SEL) -> bool { return a && a->depth; }));
    }
    for (const char* sel : {"threadgroupMemoryAlignment", "threadgroupMemoryDataSize"}) {
        objc::register_method(g_cls_arg, sel, ::machlator::x86::host_fn(+[](ArgObj*, SEL) -> uint64_t { return 0; }));
    }

    // The reflection objects.
    for (const char* sel : {"vertexArguments", "vertexBindings"}) {
        objc::register_method(g_cls_render_refl, sel, ::machlator::x86::host_fn(+[](ReflObj* r, SEL) -> void* { return r ? arguments_of(r->fns[0]) : nullptr; }));
    }
    for (const char* sel : {"fragmentArguments", "fragmentBindings"}) {
        objc::register_method(g_cls_render_refl, sel, ::machlator::x86::host_fn(+[](ReflObj* r, SEL) -> void* { return r ? arguments_of(r->fns[1]) : nullptr; }));
    }
    for (const char* sel : {"tileArguments", "tileBindings", "objectBindings", "meshBindings"}) {
        objc::register_method(g_cls_render_refl, sel, ::machlator::x86::host_fn(+[](ReflObj*, SEL) -> void* { return nullptr; }));
    }
    for (const char* sel : {"arguments", "bindings"}) {
        objc::register_method(g_cls_compute_refl, sel, ::machlator::x86::host_fn(+[](ReflObj* r, SEL) -> void* { return r ? arguments_of(r->fns[0]) : nullptr; }));
    }
}

}  // namespace reflect
