// Part of metal_runtime.cpp: mesh pipelines. MTLMeshRenderPipelineDescriptor, the state made from it, the object and mesh
// stages' arguments on the render encoder and drawMesh..., through VK_EXT_mesh_shader (Metal's object function is Vulkan's
// task shader), or as compute work without it. Included there after the indirect command buffers: it is not a translation unit
// of its own. Metal 4's encoder uses the same draw (metal_runtime_mtl4.inl); the functions are translated by air_lower_mesh.cpp.
//
//  - Metal names the size of a threadgroup at the draw, Vulkan in the pipeline. So a pipeline state has a list of variants:
//    by the pass's formats, as every pipeline has, and by the sizes (Shape). The sizes the descriptor promises are built
//    when the state is made, others at their first draw, by the same background threads as all pipelines.
//  - The mesh function takes the vertex function's place in the push constants, the object function the compute function's.
//  - Without the extension (or with MACHLATOR_MESH_SHADERS=0) both functions run as compute shaders in front of the render
//    pass, and the draw takes what they left in a buffer: metal_runtime_mesh_fallback.inl. With MACHLATOR_MESH_FALLBACK=0
//    besides, the state is nil with an error. One line in the log says which of the three it is.
//  - With "Shader debugging" on, the AIR of a pipeline that could not be made goes to the shader folder.
//
// First users: the games packed by nxnative (Metal 4; Ocarina of Time draws grass and leaves this way).
namespace {
namespace meshdesc {

constexpr int kObject = 0, kMesh = 1;

// --- MTLMeshRenderPipelineDescriptor -------------------------------------------------------------------------------------
// Attachments, blending, the fragment function and the rest are the render pipeline descriptor's.
struct Desc : MlrMTLRenderPipelineDescriptor {
    MlrMTLFunction* fn[2] = {};       // object, mesh
    objc::ObjcObject* linked[2] = {};  // MTLLinkedFunctions of each
    uint64_t payload_bytes = 0;
    uint64_t max_threads[2] = {};  // maxTotalThreadsPer...Threadgroup, 0 = not said
    uint64_t max_mesh_groups = 0;
    bool whole_simd[2] = {};
    MTLSize required[2] = {};  // requiredThreadsPer...Threadgroup
};

void desc_drop(Desc* d) {
    for (auto*& f : d->fn) hold_function(f, nullptr);
    for (auto*& l : d->linked) rt::set_retained(l, nullptr);
}
void desc_dtor(objc::ObjcObject* o) {
    desc_drop(static_cast<Desc*>(o));
    psodesc_dtor(o);
}
void desc_defaults(Desc* d) {  // of what this class adds
    for (int s = 0; s < 2; ++s) {
        d->fn[s] = nullptr;
        d->linked[s] = nullptr;
        d->max_threads[s] = 0;
        d->whole_simd[s] = false;
        d->required[s] = {};
    }
    d->payload_bytes = d->max_mesh_groups = 0;
}
void* desc_init(Desc* d, objc::SEL sel) {
    if (!d || !psodesc_init(d, sel)) return nullptr;
    desc_defaults(d);
    objc::set_object_dtor(d, &desc_dtor);
    return d;
}
void desc_reset(Desc* d, objc::SEL sel) {
    if (!d) return;
    desc_drop(d);
    psodesc_reset(d, sel);
    desc_defaults(d);
}
void* desc_copy(Desc* s, objc::SEL sel, void*) {
    auto* d = static_cast<Desc*>(desc_init(static_cast<Desc*>(objc::alloc_object(s->isa, sizeof(Desc))), sel));
    auto* const atts = d->color_attachments;
    const auto copy = [](auto* to, const auto* from) {  // every field but the object header
        const objc::ObjcObject head = *static_cast<objc::ObjcObject*>(to);
        *to = *from;
        *static_cast<objc::ObjcObject*>(to) = head;
    };
    for (size_t i = 0; s->color_attachments && i < atts->atts.size(); ++i) {
        if (s->color_attachments->atts[i]) copy(atts->atts[i], s->color_attachments->atts[i]);
    }
    copy(d, s);
    d->color_attachments = atts;
    d->vertex_fn = d->fragment_fn = nullptr;  // the copy holds its own references
    d->vertex_linked = d->fragment_linked = nullptr;
    d->vertex_desc = nullptr;
    hold_function(d->fragment_fn, s->fragment_fn);
    rt::set_retained(d->fragment_linked, s->fragment_linked);
    for (int i = 0; i < 2; ++i) {
        d->fn[i] = nullptr;
        d->linked[i] = nullptr;
        hold_function(d->fn[i], s->fn[i]);
        rt::set_retained(d->linked[i], s->linked[i]);
    }
    return d;
}

// The sizes a draw names: threads of an object and a mesh threadgroup, the object function's [[threadgroup(n)]] memory in
// words (0 where it has no such parameter), and whether the grid is cut to a number of threads.
struct Shape {
    uint32_t object[3] = {1, 1, 1}, mesh[3] = {1, 1, 1};
    uint32_t memory_words[kMeshThreadgroupSlots] = {};
    bool threads = false;
    bool operator==(const Shape&) const = default;
};

// --- The functions of the two stages ---------------------------------------------------------------------------------------
// One function with those linked to it, translated once for all the pipelines of a run that use it.
class Stage {
public:
    struct Code {
        bool tried = false, ok = false;
        MeshOutputs facts;
        std::vector<uint32_t> words;  // empty: in the disk cache entry `path`
        std::string path;
        std::string why;  // it does not translate
    };
    Stage(MlrMTLFunction* f, const std::vector<MlrMTLFunction*>& linked_fns) : fn(f) {
        for (MlrMTLFunction* l : linked_fns) linked.emplace_back(l);
    }

    // `threads`: the variant for drawMeshThreads with a grid that is no multiple of the threadgroup.
    const Code& get(bool threads) {
        std::lock_guard lock(mtx_);
        Code& c = code_[threads ? 1 : 0];
        if (!c.tried) {
            c.tried = true;
            translate(c, threads);
        }
        return c;
    }
    bool words_of(bool threads, std::vector<uint32_t>& out, MeshOutputs& facts, std::string& why) {
        const Code& c = get(threads);  // written once
        if (!c.ok) {
            why = c.why;
            return false;
        }
        facts = c.facts;
        out = c.words;
        if (!out.empty() || read_cached_spirv(c.path, out)) return true;
        Code again;  // the entry was deleted or damaged while the game runs
        translate(again, threads);
        out = again.words;
        if (again.ok && (!out.empty() || read_cached_spirv(again.path, out))) return true;
        why = "its SPIR-V cache entry cannot be read";
        return false;
    }

    const HeldFunction fn;
    std::vector<HeldFunction> linked;
    // The sizes its last variant was built for: a guess for the next pipeline with it (guarded by g_pso_variant_mtx).
    std::optional<Shape> last;

private:
    void translate(Code& c, bool threads) const {
        MetallibFunction with_threads;
        const MetallibFunction* air = &fn.fn->meta;
        if (threads) {
            std::vector<FunctionConstantValue> values;
            MetallibFunction inner;
            if (!split_specialized_function(*air, &values, &inner)) inner = *air;
            FunctionConstantValue on;
            on.name = kMeshThreadsConstant;
            on.type = 53;  // MTLDataTypeBool
            on.bytes = {1};
            values.push_back(std::move(on));
            make_specialized_function(inner, values, with_threads);
            air = &with_threads;
        }
        std::vector<const MetallibFunction*> metas;
        for (const HeldFunction& l : linked) {
            if (!l.fn->meta.bitcode.empty()) metas.push_back(&l.fn->meta);
        }
        ShaderTranslateInfo info;
        const int64_t t0 = steady_now_ns();
        const bool ok = metas.empty() ? translate_air_to_spirv(*air, c.words, c.why, &info)
                                      : translate_linked_vertex_to_spirv(*air, metas, c.words, c.why, &info);
        g_shader_translate_ns.fetch_add(static_cast<uint64_t>(steady_now_ns() - t0), std::memory_order_relaxed);
        if (!ok || info.fallback || c.words.empty()) {
            c.words.clear();
            if (!info.reason.empty()) c.why = info.reason;
            if (c.why.empty()) c.why = "no SPIR-V";
            return;
        }
        realize_constexpr_samplers();
        c.facts = read_mesh_outputs(c.words);
        c.path = info.cache_path;
        if (!c.path.empty() && !info.post_processed) std::vector<uint32_t>().swap(c.words);
        c.ok = true;
    }

    std::mutex mtx_;
    Code code_[2];
};

std::shared_ptr<Stage> stage_of(MlrMTLFunction* fn, objc::ObjcObject* linked) {
    std::vector<MlrMTLFunction*> fns;
    for (MlrMTLFunction* f : rt::linked_functions_of(linked)) {
        if (valid_fn(f)) fns.push_back(f);
    }
    uint64_t key = shader_function_key(fn->meta);
    for (const MlrMTLFunction* f : fns) key = (key ^ shader_function_key(f->meta)) * 0x100000001B3ULL;
    static std::mutex s_mtx;
    static std::unordered_map<uint64_t, std::weak_ptr<Stage>> s_stages;
    std::lock_guard lock(s_mtx);
    std::weak_ptr<Stage>& kept = s_stages[key];
    if (auto s = kept.lock()) return s;
    auto s = std::make_shared<Stage>(fn, fns);
    kept = s;
    return s;
}

// --- Pipelines ---------------------------------------------------------------------------------------------------------------
struct Build {  // what a GfxBuild has more for a mesh pipeline
    std::shared_ptr<Stage> stage[2];  // object (null: none), mesh
    Shape shape;
    std::shared_ptr<mesh_fallback::Made> made;  // null: the driver's mesh shaders
};
struct Variant {
    RtSignature sig;
    bool clamp = false;
    Shape shape;
    std::shared_ptr<mesh_fallback::Made> made;  // the build's; to be read once the slot has its pipeline
    PsoPool::Slot slot{};
    Variant* next = nullptr;
};
struct Pipeline {
    std::shared_ptr<Stage> stage[2];
    uint64_t max_threads[2] = {};
    std::string tag;  // for the GPU fault trace
    // Only grows until the state goes: read without a lock, added to under g_pso_variant_mtx.
    std::atomic<Variant*> variants{nullptr};
};

std::string fn_text(const MlrMTLFunction* f) {
    return f->meta.name + " " + shader_stage_tag(f->meta.stage) + ":" + shader_hash_hex(f->meta, 6);
}
void dump_stages(const std::vector<MlrMTLFunction*>& fns) {
    if (!g_debug_opts.dump_all_fallback_air) return;
    std::lock_guard lock(g_dump_mtx);
    for (MlrMTLFunction* f : fns) dump_function_locked(f, "mesh pipeline");
}

// What the device takes of the two stages: mesh shaders' limits, or those of the compute shaders in their place.
struct StageLimits {
    uint32_t size[3] = {};
    uint32_t threads = 0;  // of a threadgroup
    uint32_t memory = 0;   // of an object threadgroup, bytes
    uint32_t groups[3] = {};
    uint64_t groups_all = 0;
};
StageLimits limits_of(int stage) {
    StageLimits l;
    const auto three = [](uint32_t (&to)[3], const uint32_t (&from)[3]) { std::copy(std::begin(from), std::end(from), to); };
    if (!g_vk->mesh_shaders_enabled()) {
        const ComputeLimits& c = compute_limits();
        three(l.size, c.max_size);
        l.threads = c.max_invocations;
        l.memory = mesh_fallback::limits().threadgroup_bytes;
        three(l.groups, c.max_groups);
        l.groups_all = kMeshMostGroups;
        return l;
    }
    const VkPhysicalDeviceMeshShaderPropertiesEXT& p = g_vk->mesh_shader_props();
    three(l.size, stage == kObject ? p.maxTaskWorkGroupSize : p.maxMeshWorkGroupSize);
    l.threads = stage == kObject ? p.maxTaskWorkGroupInvocations : p.maxMeshWorkGroupInvocations;
    l.memory = p.maxTaskSharedMemorySize;
    three(l.groups, stage == kObject ? p.maxTaskWorkGroupCount : p.maxMeshWorkGroupCount);
    l.groups_all = stage == kObject ? p.maxTaskWorkGroupTotalCount : p.maxMeshWorkGroupTotalCount;
    return l;
}

// Does the device take threadgroups of these sizes? "" = yes.
std::string beyond_size(const char* what, const uint32_t (&s)[3], const uint32_t (&most)[3], uint32_t all) {
    if (s[0] <= most[0] && s[1] <= most[1] && s[2] <= most[2] && uint64_t{s[0]} * s[1] * s[2] <= all) return {};
    char b[160];
    std::snprintf(b, sizeof(b), "%s threadgroups of %ux%ux%u, the graphics driver has %ux%ux%u, %u in all", what, s[0], s[1], s[2],
                  most[0], most[1], most[2], all);
    return b;
}
// `more`: words of threadgroup memory it needs besides what the draw gave it.
std::string object_beyond_limits(const Build& m, uint32_t more = 0) {
    if (!m.stage[kObject]) return {};
    const StageLimits l = limits_of(kObject);
    if (auto t = beyond_size("object", m.shape.object, l.size, l.threads); !t.empty()) return t;
    uint64_t words = more;
    for (uint32_t w : m.shape.memory_words) words += w;
    if (words * 4 <= l.memory) return {};
    char b[160];
    std::snprintf(b, sizeof(b), "%llu bytes of object threadgroup memory, the graphics driver has %u",
                  static_cast<unsigned long long>(words * 4), l.memory);
    return b;
}

void note_failed(const GfxBuild& b, const std::string& why) {
    static std::atomic<uint64_t> s_n{0};
    const uint64_t n = s_n.fetch_add(1, std::memory_order_relaxed) + 1;
    const Build& m = *b.mesh;
    if (n <= 32 || (n & (n - 1)) == 0) {
        MLR_LOGW(kTag, "Mesh pipeline variant failed (#%llu), its draws are left out: %s | object %s, mesh %s, fragment %s",
                 static_cast<unsigned long long>(n), why.c_str(),
                 m.stage[kObject] ? fn_text(m.stage[kObject]->fn.fn).c_str() : "none", fn_text(m.stage[kMesh]->fn.fn).c_str(),
                 b.fs.fn ? fn_text(b.fs.fn).c_str() : "none");
    }
    std::vector<MlrMTLFunction*> fns{b.fs.fn};
    for (const auto& s : m.stage) {
        if (!s) continue;
        fns.push_back(s->fn.fn);
        for (const HeldFunction& l : s->linked) fns.push_back(l.fn);
    }
    dump_stages(fns);
}

// gfx_build_compile of a build with `mesh`. No pipeline library and no record for the next start (metal_runtime_pso_gpl.inl):
// the driver's pipeline cache keeps the work.
VkPipeline compile(const GfxBuild& b) {
    const Build& m = *b.mesh;
    VkDevice dev = g_vk->device();
    const auto fail = [&](const std::string& why) {
        note_failed(b, why);
        return VkPipeline(VK_NULL_HANDLE);
    };
    const bool as_compute = m.made != nullptr;
    if (as_compute == g_vk->mesh_shaders_enabled() || b.rp == VK_NULL_HANDLE || b.layout == VK_NULL_HANDLE) return fail("no device for it");
    if (const std::string why = object_beyond_limits(m); !why.empty()) return fail(why);

    std::vector<uint32_t> words[2];
    MeshOutputs facts[2];
    std::string why;
    for (int s = 0; s < 2; ++s) {
        const bool threads = m.shape.threads && s == (m.stage[kObject] ? kObject : kMesh);
        if (m.stage[s] && !m.stage[s]->words_of(threads, words[s], facts[s], why)) return fail(why);
    }
    // The fragment function: its inputs meet the mesh function's outputs by name (varying_link.hpp), and those with one value
    // for a primitive are marked so.
    MlrMTLFunction* fs = valid_fn(b.fs.fn);
    if (!b.raster || leaves_out_fragment_stage(fs, b.raster, b.sig, b.blend)) fs = nullptr;
    VaryingLink link;
    if (fs && !fs->is_fallback && fs->varyings_scanned) {
        const MeshOutputs& out = facts[kMesh];
        link = link_varyings(out.mask, out.tags, fs->frag_input_mask, fs->varying_tags);
        if (link.moved) move_varying_outputs(words[kMesh], link);
        if (const uint32_t gap = fs->frag_input_mask & ~link.written) {
            static std::atomic<uint64_t> s_n{0};
            const uint64_t n = s_n.fetch_add(1, std::memory_order_relaxed) + 1;
            if ((n & (n - 1)) == 0) {
                MLR_LOGW(kTag, "Mesh pipeline: fragment function %s reads Locations 0x%08x that mesh function %s does not write",
                         fn_text(fs).c_str(), gap, fn_text(m.stage[kMesh]->fn.fn).c_str());
            }
        }
    }

    // Which outputs a vertex keeps on the way through memory, and what the fragment function has to know of them.
    MeshLayout keep;
    std::vector<uint32_t> fs_words;
    if (as_compute) {
        const bool own = fs && !fs->is_fallback;
        if (own) {
            fs_words = fs->spirv;
            if (fs_words.empty() && !fn_words_for_compile(fs, fs_words)) return fail("the fragment function's code is gone");
        }
        const uint32_t reads = !own ? 0u : fs->varyings_scanned ? fs->frag_input_mask : ~0u;
        uint32_t id_location = 0;
        while (id_location < 31 && ((reads | link.written) >> id_location & 1u)) ++id_location;
        const char* why_not = mesh_layout(words[kMesh], reads, own && reads_primitive_id(fs_words), id_location, keep);
        if (!why_not && (keep.layer || keep.viewport) && !g_vk->vertex_layer_enabled()) {
            why_not = "a layer or a viewport for each primitive, which the graphics driver does not take from a vertex shader";
        }
        if (why_not) return fail(std::string("not as compute work: ") + why_not);
        keep.by_address = keep.vertex_units() > mesh_fallback::limits().vertex_attributes;
    }

    // A mesh threadgroup larger than the driver's: the same work by fewer threads, several times each (metal_runtime_mesh_passes.hpp).
    uint32_t mesh_size[3] = {m.shape.mesh[0], m.shape.mesh[1], m.shape.mesh[2]};
    MeshPasses passes;
    const StageLimits limits = limits_of(kMesh);
    if (const std::string large = beyond_size("mesh", mesh_size, limits.size, limits.threads); !large.empty()) {
        passes = fold_mesh_threads(words[kMesh], mesh_size, std::min(limits.threads, limits.size[0]));
        if (!passes.passes) return fail(large + "; not in passes: " + passes.why_not);
        mesh_size[0] = passes.threads;
        mesh_size[1] = mesh_size[2] = 1;
    }
    if (as_compute) {
        MeshAsCompute object;
        if (m.stage[kObject]) {
            uint64_t own = 0;
            for (const uint32_t w : m.shape.memory_words) own += w;
            object = object_within(words[kObject], own, mesh_fallback::limits().threadgroup_bytes / 4);
        }
        const MeshAsCompute mesh = mesh_as_compute(words[kMesh], keep, m.stage[kObject] != nullptr);
        if (object.why_not) return fail(std::string("the object function not as compute work: ") + object.why_not);
        if (mesh.why_not) return fail(std::string("the mesh function not as compute work: ") + mesh.why_not);
        if (const std::string large = object_beyond_limits(m, object.threadgroup_words); !large.empty()) return fail(large);
        m.made->payload_units = object.payload_units;
    }

    std::vector<VkShaderModule> temp;
    const auto module_of = [&](const std::vector<uint32_t>& w) {
        VkShaderModule made = VK_NULL_HANDLE;
        if (make_translated_module(w, &made) != VK_SUCCESS) return VkShaderModule(VK_NULL_HANDLE);
        temp.push_back(made);
        return made;
    };
    struct Constants {
        uint32_t value[3 + kMeshThreadgroupSlots];
        VkSpecializationMapEntry entry[3 + kMeshThreadgroupSlots];
        VkSpecializationInfo info;
    } constants[2];
    VkPipelineShaderStageCreateInfo stages[3];
    uint32_t n_stages = 0;
    bool modules = true;
    const auto add = [&](VkShaderStageFlagBits stage, VkShaderModule mod, const VkSpecializationInfo* info) {
        modules = modules && mod != VK_NULL_HANDLE;
        VkPipelineShaderStageCreateInfo& s = stages[n_stages++];
        s = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        s.pNext = g_vk->wave64_stage_pnext(stage);
        s.stage = stage;
        s.module = mod;
        s.pName = "main";
        s.pSpecializationInfo = info;
    };
    for (int s = 0; s < 2; ++s) {
        if (!m.stage[s]) continue;
        Constants& c = constants[s];
        uint32_t n = 0;
        const auto put = [&](uint32_t id, uint32_t v) {
            c.value[n] = v;
            c.entry[n] = {id, n * 4, 4};
            ++n;
        };
        for (uint32_t i = 0; i < 3; ++i) put(i, s == kObject ? m.shape.object[i] : mesh_size[i]);
        for (uint32_t i = 0; s == kObject && i < kMeshThreadgroupSlots; ++i) {
            // A parameter the draw gave no memory keeps the few bytes the translator left it.
            if ((facts[s].threadgroup_params >> i & 1u) && m.shape.memory_words[i]) put(kMeshThreadgroupSpecBase + i, m.shape.memory_words[i]);
        }
        c.info = {n, c.entry, n * 4, c.value};
        if (as_compute) {
            m.made->stage[s] = mesh_fallback::pipe_of(words[s], c.info, std::string(s == kObject ? "object" : "mesh") + " function as compute work: " +
                                                      fn_text(m.stage[s]->fn.fn), m.stage[s]->fn.fn);
            if (!m.made->stage[s]) {
                m.made->stage[kObject] = m.made->stage[kMesh] = nullptr;
                return fail(s == kObject ? "no compute pipeline of the object function" : "no compute pipeline of the mesh function");
            }
            continue;
        }
        add(s == kObject ? VK_SHADER_STAGE_TASK_BIT_EXT : VK_SHADER_STAGE_MESH_BIT_EXT, module_of(words[s]), &c.info);
    }
    if (as_compute) {
        std::vector<uint32_t> vertex = mesh_vertex_function(keep);
        fill_varying_outputs(vertex, link);
        add(VK_SHADER_STAGE_VERTEX_BIT, module_of(vertex), nullptr);
        m.made->corners = keep.corners;
        m.made->flags = keep.head_flags();
        m.made->prim_bytes = keep.prim_bytes();
        m.made->fetches = !keep.pulls();
    }
    if (fs) {
        VkShaderModule mod = VK_NULL_HANDLE;
        if (as_compute) {
            if (!fs_words.empty() && flatten_primitive_inputs(fs_words, keep) != 0) mod = module_of(fs_words);
        } else if (facts[kMesh].any_per_primitive() && !fs->is_fallback) {
            std::vector<uint32_t> w = fs->spirv;
            if ((!w.empty() || fn_words_for_compile(fs, w)) &&
                mark_per_primitive_inputs(w, moved_mask(facts[kMesh].per_primitive, link), facts[kMesh]) != 0) {
                mod = module_of(w);
            }
        }
        if (mod == VK_NULL_HANDLE) mod = fn_module_for_compile(fs, temp);
        add(VK_SHADER_STAGE_FRAGMENT_BIT, mod, nullptr);
    } else if (b.raster && b.sig.color_count() == 0 && !b.blend.alpha_to_coverage && empty_fragment_stage(stages[n_stages])) {
        ++n_stages;
    }

    VkPipeline out = VK_NULL_HANDLE;
    VkResult res = VK_ERROR_INITIALIZATION_FAILED;
    int64_t ns = 0;
    if (modules) {
        BlendStates blend = b.blend;
        if (!fs) {  // nothing gives the colours a value
            for (uint32_t i = 0; i < kMaxColorAttachments; ++i) blend[i].colorWriteMask = 0;
        }
        GfxFixedState fx(b.raster, b.sig, blend, nullptr, b.clamp && b.raster && g_vk->depth_clamp_enabled());
        VkGraphicsPipelineCreateInfo gpci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        fx.apply_all(gpci);
        // The mesh function says what it puts out: no vertex input, no topology, neither of them as dynamic state.
        gpci.pVertexInputState = nullptr;
        gpci.pInputAssemblyState = nullptr;
        // As compute work it says so once and for all: vertices of 16-byte units, points, lines or triangles by their indices.
        std::vector<VkVertexInputAttributeDescription> units;
        const VkVertexInputBindingDescription fetched{0, keep.vertex_units() * 16, VK_VERTEX_INPUT_RATE_VERTEX};
        VkPipelineVertexInputStateCreateInfo input{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        if (as_compute) {
            for (uint32_t k = 0; !keep.pulls() && k < keep.vertex_units(); ++k) {
                const bool integer = k >= 1 && k - 1 < keep.vertex.size() && keep.vertex[k - 1].integer;
                units.push_back({k, 0, integer ? VK_FORMAT_R32G32B32A32_UINT : VK_FORMAT_R32G32B32A32_SFLOAT, k * 16});
            }
            if (!units.empty()) {
                input.vertexBindingDescriptionCount = 1;
                input.pVertexBindingDescriptions = &fetched;
                input.vertexAttributeDescriptionCount = static_cast<uint32_t>(units.size());
                input.pVertexAttributeDescriptions = units.data();
            }
            assembly.topology = keep.corners == 1   ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST
                                : keep.corners == 2 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST
                                                    : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
            gpci.pVertexInputState = &input;
            gpci.pInputAssemblyState = &assembly;
        }
        VkDynamicState states[std::size(fx.dyn_states)];
        VkPipelineDynamicStateCreateInfo dyn = fx.dyn;
        dyn.dynamicStateCount = 0;
        for (uint32_t i = 0; i < fx.dyn.dynamicStateCount; ++i) {
            const VkDynamicState d = fx.dyn_states[i];
            if (d == VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY || d == VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE ||
                d == VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE) {
                continue;
            }
            states[dyn.dynamicStateCount++] = d;
        }
        dyn.pDynamicStates = states;
        gpci.pDynamicState = &dyn;
        gpci.stageCount = n_stages;
        gpci.pStages = stages;
        gpci.layout = b.layout;
        gpci.renderPass = b.rp;
        gpci.flags |= careful_flags(m.stage[kMesh]->fn.fn, fs);
        InflightPipeline* inflight = inflight_begin();
        if (inflight) {
            std::snprintf(inflight->desc, sizeof(inflight->desc), "mesh pipeline object=%s mesh=%s fragment=%s (%ux%ux%u, %ux%ux%u)",
                          m.stage[kObject] ? fn_text(m.stage[kObject]->fn.fn).c_str() : "none",
                          fn_text(m.stage[kMesh]->fn.fn).c_str(), fs ? fn_text(fs).c_str() : "none", m.shape.object[0],
                          m.shape.object[1], m.shape.object[2], m.shape.mesh[0], m.shape.mesh[1], m.shape.mesh[2]);
            inflight_set_stage(inflight, 0, m.stage[kMesh]->fn.fn);
            inflight_set_stage(inflight, 1, fs);
        }
        {
            const DriverTurn turn;
            const int64_t t0 = steady_now_ns();
            res = vkCreateGraphicsPipelines(dev, g_vk->pipeline_cache(), 1, &gpci, nullptr, &out);
            ns = steady_now_ns() - t0;
        }
        inflight_end(inflight);
        g_pipeline_compile_ns.fetch_add(static_cast<uint64_t>(ns), std::memory_order_relaxed);
    }
    for (VkShaderModule mod : temp) vkDestroyShaderModule(dev, mod, nullptr);
    if (!modules) return fail("a shader module could not be made");
    if (res != VK_SUCCESS || out == VK_NULL_HANDLE) return fail("vkCreateGraphicsPipelines: " + std::to_string(static_cast<int>(res)));
    g_pipelines_created.fetch_add(1, std::memory_order_relaxed);
    static std::atomic<uint64_t> s_made{0};
    const uint64_t n = s_made.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 16 || (n & (n - 1)) == 0) {
        const MeshOutputs& f = facts[kMesh];
        char in_passes[64] = "", kept[160] = "";
        if (passes.passes) std::snprintf(in_passes, sizeof(in_passes), " in %u passes of %u threads", passes.passes, passes.threads);
        if (as_compute) {
            char payload[64] = "";
            if (m.made->payload_units) std::snprintf(payload, sizeof(payload), ", %u bytes for each object threadgroup's payload", m.made->payload_units * 16);
            std::snprintf(kept, sizeof(kept), ", as compute work: %u bytes a vertex, %u a primitive%s%s", keep.vertex_units() * 16,
                          keep.prim_bytes(), keep.pulls() ? ", read by address" : "", payload);
        }
        MLR_LOGI(kTag, "Mesh pipeline variant #%llu: object %s %ux%ux%u, mesh %s %ux%ux%u%s (at most %u vertices, %u primitives, "
                 "Locations 0x%x), fragment %s%s%s, %.1f ms", static_cast<unsigned long long>(n),
                 m.stage[kObject] ? fn_text(m.stage[kObject]->fn.fn).c_str() : "none", m.shape.object[0], m.shape.object[1],
                 m.shape.object[2], fn_text(m.stage[kMesh]->fn.fn).c_str(), m.shape.mesh[0], m.shape.mesh[1], m.shape.mesh[2],
                 in_passes, f.max_vertices, f.max_primitives, f.mask, fs ? fn_text(fs).c_str() : "none",
                 m.shape.threads ? ", cut to a grid of threads" : "", kept, static_cast<double>(ns) * 1e-6);
    }
    return out;
}

Variant* find_variant(const Pipeline* p, const RtSignature& sig, bool clamp, const Shape& shape) {
    for (Variant* v = p->variants.load(std::memory_order_acquire); v; v = v->next) {
        if (v->clamp == clamp && v->sig == sig && v->shape == shape) return v;
    }
    return nullptr;
}
Variant* add_variant(MlrMTLRenderPipelineState* pso, const RtSignature& sig, bool clamp, const Shape& shape, bool background,
                     BuildRank rank = BuildRank::kCreated) {
    Pipeline* p = pso->mesh;
    GfxBuild b = gfx_build_of(pso, sig);
    for (uint32_t i = 0; i < kMaxColorAttachments; ++i) {
        if (pso->sig.color[i] == VK_FORMAT_UNDEFINED) b.blend[i] = VkPipelineColorBlendAttachmentState{};
    }
    b.clamp = clamp;
    const auto made = g_vk->mesh_shaders_enabled() ? nullptr : std::make_shared<mesh_fallback::Made>();
    b.mesh = std::make_shared<Build>(Build{{p->stage[kObject], p->stage[kMesh]}, shape, made});
    std::lock_guard lock(g_pso_variant_mtx);
    if (Variant* v = find_variant(p, sig, clamp, shape)) return v;  // another thread was first
    p->stage[kMesh]->last = shape;
    auto* v = new Variant;
    v->sig = sig;
    v->clamp = clamp;
    v->shape = shape;
    v->made = made;
    g_pso_pool.submit(v->slot, std::move(b), nullptr, background, rank);
    v->next = p->variants.load(std::memory_order_relaxed);
    p->variants.store(v, std::memory_order_release);
    return v;
}

// render_pso_dtor: the state's variants go with it.
void pipeline_gone(MlrMTLRenderPipelineState* pso, std::vector<VkPipeline>& pipes) {
    Pipeline* p = std::exchange(pso->mesh, nullptr);
    if (!p) return;
    for (Variant* v = p->variants.exchange(nullptr, std::memory_order_acq_rel); v;) {
        g_pso_pool.cancel(v->slot);
        pipes.push_back(v->slot.value);
        delete std::exchange(v, v->next);
    }
    delete p;
}

uint64_t most_threads(int stage) {  // Metal's own limit is 1024
    if (!g_vk || (!g_vk->mesh_shaders_enabled() && !mesh_fallback::on())) return 0;
    return std::min<uint64_t>(limits_of(stage).threads, 1024);
}

// The sizes the state will most likely be drawn with; false = nothing to go by.
bool likely_shape(const Desc* d, const Pipeline* p, Shape& s) {
    if (p->stage[kObject] && p->stage[kObject]->get(false).facts.threadgroup_params) return false;  // memory: known at the draw
    bool known = true;
    for (int i = 0; i < 2; ++i) {
        uint32_t(&to)[3] = i == kObject ? s.object : s.mesh;
        if (!p->stage[i]) continue;
        const MTLSize& r = d->required[i];
        if (r.width && r.height && r.depth) {
            to[0] = static_cast<uint32_t>(r.width);
            to[1] = static_cast<uint32_t>(r.height);
            to[2] = static_cast<uint32_t>(r.depth);
        } else if (d->max_threads[i]) {
            to[0] = static_cast<uint32_t>(d->max_threads[i]);
        } else {
            known = false;
        }
    }
    if (known) return true;
    std::lock_guard lock(g_pso_variant_mtx);
    if (!p->stage[kMesh]->last) return false;
    s = *p->stage[kMesh]->last;
    if (!p->stage[kObject]) std::fill(std::begin(s.object), std::end(s.object), 1u);
    s.threads = false;
    std::fill(std::begin(s.memory_words), std::end(s.memory_words), 0u);
    return true;
}

void* new_pipeline_state(MlrMTLDevice* dev, objc::SEL sel, Desc* d, uint64_t options, void** reflection, void** error) {
    if (reflection) *reflection = nullptr;
    static std::atomic<uint32_t> s_asked{0};
    const uint32_t n = s_asked.fetch_add(1, std::memory_order_relaxed) + 1;
    MlrMTLFunction* const object = d ? valid_fn(d->fn[kObject]) : nullptr;
    MlrMTLFunction* const mesh = d ? valid_fn(d->fn[kMesh]) : nullptr;
    const bool often = n <= 64 || (n & (n - 1)) == 0;
    const auto refuse = [&](const std::string& why, bool log) -> void* {
        std::string text;
        std::vector<MlrMTLFunction*> all;
        const auto part = [&](const char* name, MlrMTLFunction* f, objc::ObjcObject* linked) {
            text += std::string(text.empty() ? "" : "; ") + name + " " + (f ? fn_text(f) : "none");
            all.push_back(f);
            const char* sep = " with ";
            for (MlrMTLFunction* l : rt::linked_functions_of(linked)) {
                if (!valid_fn(l)) continue;
                text += sep + fn_text(l);
                sep = ", ";
                all.push_back(l);
            }
        };
        if (d) {
            part("object", object, d->linked[kObject]);
            part("mesh", mesh, d->linked[kMesh]);
            part("fragment", valid_fn(d->fragment_fn), d->fragment_linked);
            dump_stages(all);
        }
        if (log) MLR_LOGW(kTag, "Mesh pipeline #%u cannot be made, nothing is drawn with it: %s | %s", n, why.c_str(), text.c_str());
        if (error) *error = make_ns_error("MTLLibraryErrorDomain", 3 /* MTLLibraryErrorCompileFailure */, "Mesh pipeline: " + why);
        return nullptr;
    };
    const bool driver = g_vk && g_vk->mesh_shaders_enabled();
    if (!driver && !(mesh_fallback::on() && mesh_fallback::steps_ready())) {
        const std::string why = !g_vk                 ? "no graphics device"
                                : mesh_fallback::on() ? mesh_fallback::way().why + ", and the compute shaders in their place cannot be made"
                                                      : mesh_fallback::way().why;
        if (log_first_time("mesh pipelines refused")) {
            MLR_LOGW(kTag, "Mesh pipelines: refused, what the game draws with them is missing from the picture: %s%s", why.c_str(),
                     g_debug_opts.dump_all_fallback_air ? "" : " (their functions are saved with \"Shader debugging\" on)");
        }
        return refuse(why, g_debug_opts.dump_all_fallback_air && often);
    }
    if (log_first_time("mesh pipelines drawn")) {
        if (driver) {
            MLR_LOGI(kTag, "Mesh pipelines: drawn by the graphics driver's mesh shaders (VK_EXT_mesh_shader)");
        } else {
            MLR_LOGI(kTag, "Mesh pipelines: drawn as compute work in front of the render pass, because of: %s "
                     "(MACHLATOR_MESH_FALLBACK=0 leaves such draws out)", mesh_fallback::way().why.c_str());
        }
    }
    if (!d) return refuse("no descriptor", often);
    if (!mesh) return refuse("no mesh function", often);
    if (mesh->meta.stage != ShaderStage::Mesh) return refuse("the mesh function is a function of another stage", often);
    if (object && object->meta.stage != ShaderStage::Object) return refuse("the object function is a function of another stage", often);

    auto p = std::make_unique<Pipeline>();
    p->stage[kMesh] = stage_of(mesh, d->linked[kMesh]);
    if (object) p->stage[kObject] = stage_of(object, d->linked[kObject]);
    for (const auto& s : p->stage) {
        if (!s) continue;
        if (const Stage::Code& c = s->get(false); !c.ok) return refuse(fn_text(s->fn.fn) + " does not translate: " + c.why, often);
    }
    const auto& limits = g_vk->mesh_shader_props();
    const MeshOutputs& facts = p->stage[kMesh]->get(false).facts;
    if (driver && (facts.max_vertices > limits.maxMeshOutputVertices || facts.max_primitives > limits.maxMeshOutputPrimitives)) {
        return refuse("up to " + std::to_string(facts.max_vertices) + " vertices and " + std::to_string(facts.max_primitives) +
                          " primitives a threadgroup, the graphics driver has " + std::to_string(limits.maxMeshOutputVertices) +
                          " and " + std::to_string(limits.maxMeshOutputPrimitives), often);
    }
    for (int i = 0; i < 2; ++i) p->max_threads[i] = d->max_threads[i] ? d->max_threads[i] : p->stage[i] ? most_threads(i) : 0;
    p->tag = (object ? trace_fn_tag(object) + "+" : std::string()) + trace_fn_tag(mesh);

    // Barriers and render passes from here on know the two stages (g_mesh_stages), or render passes keep places for them.
    if (driver) {
        g_mesh_stages.store(VK_PIPELINE_STAGE_TASK_SHADER_BIT_EXT | VK_PIPELINE_STAGE_MESH_SHADER_BIT_EXT, std::memory_order_relaxed);
    } else {
        mesh_fallback::g_active.store(true, std::memory_order_relaxed);
    }
    d->mesh_part = true;  // formats, blending, the fragment function: as for every render pipeline, but no build
    auto* pso = static_cast<MlrMTLRenderPipelineState*>(dev_new_render_pso(dev, sel, d, nullptr));
    if (!pso) return refuse("no pipeline state", often);
    pso->mesh = p.release();
    reflect::set_reflection(reflection, options, false, nullptr, d->fragment_fn);
    Shape shape;
    if (likely_shape(d, pso->mesh, shape)) {
        const bool background = gfx_no_wait();
        const bool aside = background && only_drawn() && !g_pso_for_draws.load(std::memory_order_relaxed) && !pso_build_all();
        Variant* v = add_variant(pso, pso->sig, false, shape, background, aside ? BuildRank::kAside : BuildRank::kCreated);
        if (!background) g_pso_pool.wait(v->slot);
    }
    return pso;
}

// --- The encoder's arguments of the two stages -------------------------------------------------------------------------------
struct EncoderState {
    StageArgs args[2];  // object, mesh
    uint64_t bda[2] = {};
    bool dirty[2] = {true, true};
    uint64_t base[2][32] = {};  // of the buffer bound to each slot, for the ...BufferOffset: calls
    uint32_t memory_words[kMeshThreadgroupSlots] = {};
    // Metal 4: the argument tables of the two stages, as MlrMTLRenderCommandEncoder::m4_table.
    void* m4_table[2] = {};
    uint64_t m4_version[2] = {};
    const MlrMTLRenderPipelineState* traced = nullptr;
};
EncoderState* state_of(MlrMTLRenderCommandEncoder* enc) {
    if (!enc->mesh) enc->mesh = new EncoderState;  // goes with the encoder's state (render_encoder_gone)
    return enc->mesh;
}
void encoder_gone(MlrMTLRenderCommandEncoder* enc) {
    delete enc->mesh;
    enc->mesh = nullptr;
}

// The mesh function has buffers 0..7 in the push constants, the object function reads all of its own from the table.
void put_address(EncoderState* st, int s, uint64_t idx, uint64_t bda) {
    if (st->args[s].buffers[idx] == bda) return;
    st->args[s].buffers[idx] = bda;
    if (s == kObject || stage_args_slot_in_table(idx)) st->dirty[s] = true;
}
void put_buffer(MlrMTLRenderCommandEncoder* enc, int s, MlrMTLBuffer* buf, uint64_t off, uint64_t idx) {
    if (!enc || idx >= 32) return;
    EncoderState* st = state_of(enc);
    heapmem::back_bound(buf ? &buf->vk_buf : nullptr, off);
    const uint64_t base = buf ? buf->vk_buf.device_address : 0;
    st->base[s][idx] = base;
    put_address(st, s, idx, base ? base + off : 0);
}
void put_texture(MlrMTLRenderCommandEncoder* enc, int s, const MlrMTLTexture* tex, uint64_t idx) {
    if (!enc || idx >= kMaxStageTextures) return;
    EncoderState* st = state_of(enc);
    const uint32_t slot = tex && tex->gpu_id >= 0x10000001ULL ? static_cast<uint32_t>(tex->gpu_id - 0x10000001ULL) : 0u;
    note_high_texture(idx, slot);
    if (st->args[s].texture(idx) == slot) return;
    st->args[s].texture(idx) = slot;
    st->dirty[s] = true;
}
// The bindless slot of a sampler state, whose type is known only where all of Metal is registered: set there.
uint32_t (*g_sampler_slot)(const objc::ObjcObject* smp) = nullptr;
void put_sampler(MlrMTLRenderCommandEncoder* enc, int s, const objc::ObjcObject* smp, uint64_t idx) {
    if (!enc || idx >= 16) return;
    EncoderState* st = state_of(enc);
    const uint32_t slot = smp ? g_sampler_slot(smp) : 0u;
    if (st->args[s].samplers[idx] == slot) return;
    st->args[s].samplers[idx] = slot;
    st->dirty[s] = true;
}

// A setter of the object or the mesh stage (S of offer_setters): a method of the render encoder (MLR_ENC_IMP).
#define MLR_MESH_SET(rest, ...) \
    objc::register_method(g_cls_render_enc, (std::string(S == kObject ? "setObject" : "setMesh") + rest).c_str(), \
                          MLR_ENC_IMP(__VA_ARGS__))
template <int S>
void offer_setters() {
    using objc::IMP;
    using objc::SEL;
    using Enc = MlrMTLRenderCommandEncoder;
    using Sampler = objc::ObjcObject;
    MLR_MESH_SET("Buffer:offset:atIndex:", +[](Enc* e, SEL, MlrMTLBuffer* b, uint64_t off, uint64_t i) { put_buffer(e, S, b, off, i); });
    MLR_MESH_SET("BufferOffset:atIndex:", +[](Enc* e, SEL, uint64_t off, uint64_t i) {
        if (!e || i >= 32) return;
        EncoderState* st = state_of(e);
        if (st->base[S][i]) put_address(st, S, i, st->base[S][i] + off);
    });
    MLR_MESH_SET("Buffers:offsets:withRange:", +[](Enc* e, SEL, MlrMTLBuffer* const* b, const uint64_t* off, NSRange r) {
        for (uint64_t i = 0; i < r.length && r.location + i < 32; ++i) {
            put_buffer(e, S, b ? b[i] : nullptr, off ? off[i] : 0, r.location + i);
        }
    });
    MLR_MESH_SET("Bytes:length:atIndex:", +[](Enc* e, SEL, const void* bytes, uint64_t len, uint64_t i) {
        if (!e || i >= 32 || !bytes || len == 0) return;
        EncoderState* st = state_of(e);
        const uint64_t bda = alloc_args_ring(e->rec, e->cmd_buf, bytes, static_cast<size_t>(len));
        st->base[S][i] = bda;
        put_address(st, S, i, bda);
    });
    MLR_MESH_SET("Texture:atIndex:", +[](Enc* e, SEL, MlrMTLTexture* t, uint64_t i) { put_texture(e, S, t, i); });
    MLR_MESH_SET("Textures:withRange:", +[](Enc* e, SEL, MlrMTLTexture* const* t, NSRange r) {
        for (uint64_t i = 0; i < r.length && r.location + i < kMaxStageTextures; ++i) put_texture(e, S, t ? t[i] : nullptr, r.location + i);
    });
    MLR_MESH_SET("SamplerState:atIndex:", +[](Enc* e, SEL, Sampler* p, uint64_t i) { put_sampler(e, S, p, i); });
    MLR_MESH_SET("SamplerState:lodMinClamp:lodMaxClamp:atIndex:", +[](Enc* e, SEL, Sampler* p, float, float, uint64_t i) { put_sampler(e, S, p, i); });
    MLR_MESH_SET("SamplerStates:withRange:", +[](Enc* e, SEL, Sampler* const* p, NSRange r) {
        for (uint64_t i = 0; i < r.length && r.location + i < 16; ++i) put_sampler(e, S, p ? p[i] : nullptr, r.location + i);
    });
    MLR_MESH_SET("SamplerStates:lodMinClamps:lodMaxClamps:withRange:", +[](Enc* e, SEL, Sampler* const* p, const float*, const float*, NSRange r) {
        for (uint64_t i = 0; i < r.length && r.location + i < 16; ++i) put_sampler(e, S, p ? p[i] : nullptr, r.location + i);
    });
}
#undef MLR_MESH_SET

void set_object_memory(MlrMTLRenderCommandEncoder* enc, objc::SEL, uint64_t bytes, uint64_t idx) {
    if (enc && idx < kMeshThreadgroupSlots) state_of(enc)->memory_words[idx] = static_cast<uint32_t>((std::min<uint64_t>(bytes, 1u << 20) + 3) / 4);
}

// --- Draws -------------------------------------------------------------------------------------------------------------------
struct Grid {
    MTLSize size{};         // threadgroups, or threads
    bool threads = false;   // drawMeshThreads
    MlrMTLBuffer* args = nullptr;  // the number of threadgroups is there
    uint64_t args_at = 0;
};

// Null: the draw is left out, because its pipeline is still being built (counted) or could not be made (logged by compile).
// `made`: what else there is to it as compute work.
VkPipeline pipeline_for(MlrMTLRenderCommandEncoder* enc, MlrMTLRenderPipelineState* pso, const Shape& shape,
                        std::shared_ptr<mesh_fallback::Made>& made) {
    if (pso->fetch && (!enc->active_sig.fetch || enc->fetch_set == VK_NULL_HANDLE)) return VK_NULL_HANDLE;  // resolve_pso_pipeline
    const bool clamp = g_static_depth_clamp && enc->raster.depth_clip_mode == 1 && pso->rasterization_enabled &&
                       g_depth_clamp_allowed.load(std::memory_order_relaxed);
    const RtSignature& sig = enc->active_render_pass != VK_NULL_HANDLE ? enc->sig_for(pso) : pso->sig;
    const DrawWait why = draw_waits_because(enc, pso);
    Variant* v = find_variant(pso->mesh, sig, clamp, shape);
    if (!v) v = add_variant(pso, sig, clamp, shape, why == DrawWait::kNo);
    // Not put off to the end of the pass (metal_runtime_rec_postponed.inl knows no mesh draws): left out or waited for.
    const bool waits = std::exchange(enc->draws_wait, true);
    const VkPipeline p = gfx_slot_pipeline(v->slot, enc, why);
    enc->draws_wait = waits;
    if (p == VK_NULL_HANDLE && t_gfx_pending.missing) leave_out_draw(enc, pso);
    if (p != VK_NULL_HANDLE) made = v->made;
    return p;
}

void draw(MlrMTLRenderCommandEncoder* enc, const char* what, const Grid& grid, const MTLSize& per_object, const MTLSize& per_mesh) {
    gbuf_log::note_call(enc);
    if (!enc || !enc->rec || enc->rec->cmd == VK_NULL_HANDLE || !enc->in_render_pass) return;
    if (!grid.args && (grid.size.width == 0 || grid.size.height == 0 || grid.size.depth == 0)) return;
    MlrMTLRenderPipelineState* pso = enc->active_pso;
    const auto drop = [&](const std::string& why) {
        static std::atomic<uint64_t> s_n{0};
        const uint64_t n = s_n.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 16 || (n & (n - 1)) == 0) {
            MLR_LOGW(kTag, "%s #%llu left out: %s", what, static_cast<unsigned long long>(n), why.c_str());
        }
    };
    if (!pso || !pso->mesh) return drop("the pipeline state has no mesh function");
    if (grid.args && grid.args->vk_buf.buffer == VK_NULL_HANDLE) return drop("no buffer for its arguments");
    if (scene_detail::skip_draw(enc, 0)) return;
    Pipeline* const p = pso->mesh;
    EncoderState* const st = state_of(enc);
    const bool has_object = p->stage[kObject] != nullptr;
    const int first = has_object ? kObject : kMesh;

    Shape shape;
    const auto take = [](uint32_t (&to)[3], const MTLSize& s) {
        const uint64_t from[3] = {s.width, s.height, s.depth};
        for (int i = 0; i < 3; ++i) to[i] = static_cast<uint32_t>(std::clamp<uint64_t>(from[i], 1, UINT32_MAX));
    };
    take(shape.mesh, per_mesh);
    if (has_object) {
        take(shape.object, per_object);
        const uint32_t used = p->stage[kObject]->get(false).facts.threadgroup_params;
        for (uint32_t i = 0; i < kMeshThreadgroupSlots; ++i) shape.memory_words[i] = used >> i & 1u ? st->memory_words[i] : 0;
    }
    uint64_t groups[3] = {grid.size.width, grid.size.height, grid.size.depth};
    if (grid.threads) {
        const uint32_t(&per)[3] = has_object ? shape.object : shape.mesh;
        uint32_t to[3];
        for (int i = 0; i < 3; ++i) {
            to[i] = static_cast<uint32_t>(groups[i]);
            shape.threads |= groups[i] % per[i] != 0;
            groups[i] = (groups[i] + per[i] - 1) / per[i];
        }
        if (shape.threads && std::memcmp(st->args[first].grid_size, to, sizeof(to)) != 0) {
            std::memcpy(st->args[first].grid_size, to, sizeof(to));
            st->dirty[first] = true;
        }
    }
    if (!grid.args) {
        const StageLimits l = limits_of(first);
        const auto& most = l.groups;
        const uint64_t all = l.groups_all;
        if (groups[0] > most[0] || groups[1] > most[1] || groups[2] > most[2] || groups[0] * groups[1] > all ||
            groups[0] * groups[1] * groups[2] > all) {
            return drop("more threadgroups than the graphics driver takes: " + std::to_string(groups[0]) + "x" +
                        std::to_string(groups[1]) + "x" + std::to_string(groups[2]));
        }
    }
    record_postponed(enc);  // the draws put off so far come first
    if (mesh_fallback::active()) mesh_fallback::root_of(enc)->mesh_drew.store(true, std::memory_order_relaxed);
    std::shared_ptr<mesh_fallback::Made> made;
    const VkPipeline pipe = pipeline_for(enc, pso, shape, made);
    if (pipe == VK_NULL_HANDLE) return;

    const bool ready = ensure_bindless_infra();
    PushConstantsData pc{};
    if (ready) {
        resolve_draw_push_constants(enc, pc);
        for (int s = first; s < 2; ++s) {
            if (!st->dirty[s] && st->bda[s] != 0) continue;
            st->bda[s] = alloc_stage_args(enc->rec, enc->cmd_buf, &st->args[s]);
            st->dirty[s] = st->bda[s] == g_null_bda;  // the ring was full: the next draw tries again
        }
        pc.vs_args_bda = st->bda[kMesh];
        pc.cs_args_bda = has_object ? st->bda[kObject] : 0;
        std::memcpy(pc.bufs_a, st->args[kMesh].buffers, sizeof(pc.bufs_a));
        std::memset(pc.views_a, 0, sizeof(pc.views_a));  // these stages read buffers by address only
    }
    if (probe_log_draw(enc, what)) return;  // machlator_skip_passes
    if (st->traced != pso) {
        st->traced = pso;
        trace_cb(enc->cmd_buf, p->tag);
    }
    const uint64_t count = grid.args ? 0 : groups[0] * groups[1] * groups[2];
    {
        RecGuard rg(enc->rec);
        mesh_fallback::Drawn from;
        if (made) {
            std::string why = "no memory for descriptors";
            if (!ready || !mesh_fallback::place_locked(enc, why) ||
                !mesh_fallback::add_draw(enc, made, pc, groups, grid.args ? grid.args->vk_buf.device_address + grid.args_at : 0, from, why)) {
                vis_draw_left_out(enc);
                return drop(why);
            }
            static_assert(offsetof(PushConstantsData, vs_args_bda) == kMeshVertexHeadMember * 8);
            pc.vs_args_bda = from.head;
        }
        if (ready) bind_graphics_push_and_desc_locked(enc->rec, pc, enc);
        apply_raster_state_locked(enc, pipe);
        if (enc->dp_pass) frame_probe::dp_draw_begin(enc, what, count);
        if (made) {
            mesh_fallback::draw_locked(enc, *made, from);
        } else if (grid.args) {
            g_vk->draw_mesh_tasks_indirect()(enc->rec->cmd, grid.args->vk_buf.buffer, grid.args_at, 1, 12);
        } else {
            g_vk->draw_mesh_tasks()(enc->rec->cmd, static_cast<uint32_t>(groups[0]), static_cast<uint32_t>(groups[1]),
                                    static_cast<uint32_t>(groups[2]));
        }
        frame_probe::dp_draw_end(enc);
        draw_breadcrumb_locked(enc, what, count, 1, 0, 0, nullptr, 0, 0,
                               grid.args ? grid.args->vk_buf.device_address + grid.args_at : 0);
        // Such a pipeline leaves the topology of the draws after it undefined, and their vertex buffers.
        enc->rec->cur_prim_topology = -1;
        enc->rec->cur_prim_restart = -1;
        enc->vb_cache_valid = false;
    }
    ++enc->prof_draws;
    if (grid.args) ++enc->prof_indirect;
    lrz_stats::count_draw(enc);
    if (enc->is_swapchain_pass) g_swap_draw_count.fetch_add(1, std::memory_order_relaxed);
    static std::atomic<uint64_t> s_draws{0};
    if (s_draws.load(std::memory_order_relaxed) < 8 && s_draws.fetch_add(1, std::memory_order_relaxed) < 8) {
        MLR_LOGI(kTag, "%s: %llu x %llu x %llu threadgroups%s, object %ux%ux%u, mesh %ux%ux%u (%s)", what,
                 static_cast<unsigned long long>(groups[0]), static_cast<unsigned long long>(groups[1]),
                 static_cast<unsigned long long>(groups[2]), grid.args ? " (0 = from a buffer)" : "", shape.object[0], shape.object[1],
                 shape.object[2], shape.mesh[0], shape.mesh[1], shape.mesh[2], p->tag.c_str());
    }
}

void enc_draw_groups(MlrMTLRenderCommandEncoder* enc, objc::SEL, MTLSize groups, MTLSize per_object, MTLSize per_mesh) {
    draw(enc, "drawMeshThreadgroups", {.size = groups}, per_object, per_mesh);
}
void enc_draw_threads(MlrMTLRenderCommandEncoder* enc, objc::SEL, MTLSize threads, MTLSize per_object, MTLSize per_mesh) {
    draw(enc, "drawMeshThreads", {.size = threads, .threads = true}, per_object, per_mesh);
}
void enc_draw_groups_indirect(MlrMTLRenderCommandEncoder* enc, objc::SEL, MlrMTLBuffer* args, uint64_t at, MTLSize per_object,
                              MTLSize per_mesh) {
    if (args) draw(enc, "drawMeshThreadgroupsIndirect", {.args = args, .args_at = at}, per_object, per_mesh);
}

// --- Registration ---------------------------------------------------------------------------------------------------------------
// Before the first mesh pipeline of the run, not at the start: a program that asks whether the device knows the method, or
// looks the class up by its name, gets the answer it always got.
void offer_methods() {
    static std::once_flag s_once;
    std::call_once(s_once, [] {
        using objc::IMP;
        using objc::SEL;
        objc::register_method(g_cls_device, "newRenderPipelineStateWithMeshDescriptor:options:reflection:error:",
                              ::machlator::x86::host_fn(&new_pipeline_state));
        objc::register_method(g_cls_device, "newRenderPipelineStateWithMeshDescriptor:options:completionHandler:",
            ::machlator::x86::host_fn(+[](MlrMTLDevice* dev, SEL sel, Desc* d, uint64_t options, void* block) {
                void* err = nullptr;
                void* pso = new_pipeline_state(dev, sel, d, options, nullptr, &err);
                devextra::call_handler(block, pso, err, true, "newRenderPipelineState");
            }));
        offer_setters<kObject>();
        offer_setters<kMesh>();
        objc::register_method(g_cls_render_enc, "setObjectThreadgroupMemoryLength:atIndex:", MLR_ENC_IMP(&set_object_memory));
        objc::register_method(g_cls_render_enc, "drawMeshThreadgroups:threadsPerObjectThreadgroup:threadsPerMeshThreadgroup:", MLR_ENC_IMP(&enc_draw_groups));
        objc::register_method(g_cls_render_enc, "drawMeshThreads:threadsPerObjectThreadgroup:threadsPerMeshThreadgroup:", MLR_ENC_IMP(&enc_draw_threads));
        objc::register_method(g_cls_render_enc, "drawMeshThreadgroupsWithIndirectBuffer:indirectBufferOffset:threadsPerObjectThreadgroup:threadsPerMeshThreadgroup:", MLR_ENC_IMP(&enc_draw_groups_indirect));
        const auto ask = [](const char* sel, uint64_t (*fn)(MlrMTLRenderPipelineState*, SEL)) {
            objc::register_method(g_cls_pso, sel, ::machlator::x86::host_fn(fn));
        };
        ask("maxTotalThreadsPerObjectThreadgroup", +[](MlrMTLRenderPipelineState* s, SEL) -> uint64_t { return s && s->mesh ? s->mesh->max_threads[kObject] : 0; });
        ask("maxTotalThreadsPerMeshThreadgroup", +[](MlrMTLRenderPipelineState* s, SEL) -> uint64_t { return s && s->mesh ? s->mesh->max_threads[kMesh] : 0; });
        ask("objectThreadExecutionWidth", +[](MlrMTLRenderPipelineState* s, SEL) -> uint64_t { return s && s->mesh && s->mesh->stage[kObject] ? 32 : 0; });
        ask("meshThreadExecutionWidth", +[](MlrMTLRenderPipelineState* s, SEL) -> uint64_t { return s && s->mesh ? 32 : 0; });
        ask("maxTotalThreadgroupsPerMeshGrid", +[](MlrMTLRenderPipelineState* s, SEL) -> uint64_t {
            return s && s->mesh ? std::min<uint64_t>(limits_of(kMesh).groups_all, 1u << 20) : 0;
        });
    });
}

template <int S>
void set_function(Desc* d, objc::SEL, MlrMTLFunction* f) {
    if (!d) return;
    offer_methods();
    hold_function(d->fn[S], f);
}
template <int S>
void set_linked(Desc* d, objc::SEL, objc::ObjcObject* l) {
    if (!d) return;
    offer_methods();
    rt::set_retained(d->linked[S], l);
}
template <int S, class V, V (Desc::*Field)[2]>
void pair_property(objc::ObjcClass* c, const char* getter, const char* setter) {
    objc::register_method(c, getter, ::machlator::x86::host_fn(+[](Desc* d, objc::SEL) -> V { return d ? (d->*Field)[S] : V{}; }));
    objc::register_method(c, setter, ::machlator::x86::host_fn(+[](Desc* d, objc::SEL, V v) { if (d) (d->*Field)[S] = v; }));
}

void register_classes(loader::SymbolResolver& resolver, objc::ObjcClass* nsobj) {
    using objc::IMP;
    using objc::SEL;
    mesh_fallback::g_cls_keeper = objc::register_class("MlrMeshWork", nsobj, sizeof(mesh_fallback::Keeper));
    static objc::ObjcClass* const s_cls = objc::register_class("MlrMTLMeshRenderPipelineDescriptor", g_cls_pso_desc, sizeof(Desc));
    const auto on = [](const char* sel, auto fn) { objc::register_method(s_cls, sel, ::machlator::x86::host_fn(fn)); };
    on("init", &desc_init);
    on("reset", &desc_reset);
    on("copyWithZone:", &desc_copy);
    on("setObjectFunction:", &set_function<kObject>);
    on("setMeshFunction:", &set_function<kMesh>);
    on("objectFunction", +[](Desc* d, SEL) -> void* { return d ? d->fn[kObject] : nullptr; });
    on("meshFunction", +[](Desc* d, SEL) -> void* { return d ? d->fn[kMesh] : nullptr; });
    on("setObjectLinkedFunctions:", &set_linked<kObject>);
    on("setMeshLinkedFunctions:", &set_linked<kMesh>);
    on("objectLinkedFunctions", +[](Desc* d, SEL) -> void* { return d ? d->linked[kObject] : nullptr; });
    on("meshLinkedFunctions", +[](Desc* d, SEL) -> void* { return d ? d->linked[kMesh] : nullptr; });
    // Those of the base class, which put its own destructor on the object.
    on("setFragmentFunction:", +[](Desc* d, SEL, MlrMTLFunction* f) { if (d) hold_function(d->fragment_fn, f); });
    on("setFragmentLinkedFunctions:", +[](Desc* d, SEL, objc::ObjcObject* l) {
        if (!d) return;
        rt::set_retained(d->fragment_linked, l);
        if (l && !rt::linked_functions_of(l).empty() && log_first_time("MTLMeshRenderPipelineDescriptor.fragmentLinkedFunctions")) {
            MLR_LOGW(kTag, "Mesh pipelines: setFragmentLinkedFunctions: with functions: kept, not built into fragment functions yet");
        }
    });
    using devextra::Prop;
    Prop<&Desc::payload_bytes>::add(s_cls, "payloadMemoryLength", "setPayloadMemoryLength:");
    Prop<&Desc::max_mesh_groups>::add(s_cls, "maxTotalThreadgroupsPerMeshGrid", "setMaxTotalThreadgroupsPerMeshGrid:");
    pair_property<kObject, uint64_t, &Desc::max_threads>(s_cls, "maxTotalThreadsPerObjectThreadgroup", "setMaxTotalThreadsPerObjectThreadgroup:");
    pair_property<kMesh, uint64_t, &Desc::max_threads>(s_cls, "maxTotalThreadsPerMeshThreadgroup", "setMaxTotalThreadsPerMeshThreadgroup:");
    pair_property<kObject, bool, &Desc::whole_simd>(s_cls, "objectThreadgroupSizeIsMultipleOfThreadExecutionWidth",
                                                    "setObjectThreadgroupSizeIsMultipleOfThreadExecutionWidth:");
    pair_property<kMesh, bool, &Desc::whole_simd>(s_cls, "meshThreadgroupSizeIsMultipleOfThreadExecutionWidth",
                                                  "setMeshThreadgroupSizeIsMultipleOfThreadExecutionWidth:");
    pair_property<kObject, MTLSize, &Desc::required>(s_cls, "requiredThreadsPerObjectThreadgroup", "setRequiredThreadsPerObjectThreadgroup:");
    pair_property<kMesh, MTLSize, &Desc::required>(s_cls, "requiredThreadsPerMeshThreadgroup", "setRequiredThreadsPerMeshThreadgroup:");
    if (const auto it = g_cls_pso_desc->methods.find(std::string_view("vertexBuffers")); it != g_cls_pso_desc->methods.end()) {
        objc::register_method(s_cls, "objectBuffers", it->second);
        objc::register_method(s_cls, "meshBuffers", it->second);
    }
    resolver.register_host_library_symbol("Metal", "_OBJC_CLASS_$_MTLMeshRenderPipelineDescriptor", s_cls);
    resolver.register_host_library_symbol("Metal", "_OBJC_METACLASS_$_MTLMeshRenderPipelineDescriptor", s_cls->isa);
}

}  // namespace meshdesc
}  // namespace
