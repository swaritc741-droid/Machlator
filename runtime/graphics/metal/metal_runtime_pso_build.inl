// What a render pipeline is built from, apart from the pipeline state object that asks for it: a background thread can
// go on building after the game has released that object. Included by metal_runtime_pso_library.inl after
// compile_graphics_pipeline_for_rp, before metal_runtime_pso_gpl.inl.

// A function kept alive for a build.
struct HeldFunction {
    MlrMTLFunction* fn = nullptr;
    HeldFunction() = default;
    explicit HeldFunction(MlrMTLFunction* f) { hold_function(fn, f); }
    HeldFunction(const HeldFunction& o) { hold_function(fn, o.fn); }
    HeldFunction(HeldFunction&& o) noexcept : fn(std::exchange(o.fn, nullptr)) {}
    HeldFunction& operator=(HeldFunction o) noexcept {
        std::swap(fn, o.fn);
        return *this;
    }
    ~HeldFunction() { hold_function(fn, nullptr); }
};

// What is drawn with a pipeline: the state's own stages, or one of them replaced (metal_runtime_pso_draw_variants.inl).
enum class DrawVariant : uint8_t {
    kOwn,
    kMarkSeen,   // the fragments write 1 to an occlusion slot
    kMarkCount,  // the fragments count themselves there
    kMerged,     // a run of draws as the instances of one
};
namespace draw_merge { struct Shader; }

struct GfxBuild {
    HeldFunction vs, fs;
    bool raster = true;
    RtSignature sig;
    BlendStates blend{};
    VkPipelineLayout layout = VK_NULL_HANDLE;  // shared, like the render pass and the vertex input: they live as long
    VkRenderPass rp = VK_NULL_HANDLE;          // as the process
    const VertexInputState* vin = nullptr;
    bool clamp = false;     // static depth clamp (g_static_depth_clamp)
    bool debug_vs = false;  // the full-screen debug vertex stage
    VkPrimitiveTopology topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    bool tess = false;
    TessPipelineConfig tess_cfg{};
    bool not_cached = false;  // the driver's pipeline cache was asked: it does not have this pipeline
    bool linked = false;      // result: linked from libraries, the full compile is still to come
    DrawVariant variant = DrawVariant::kOwn;
    std::shared_ptr<draw_merge::Shader> merge;  // of kMerged
    std::shared_ptr<const meshdesc::Build> mesh;  // a mesh pipeline's object and mesh functions (metal_runtime_mesh_desc.inl)

    // The words of its shaders, for CompilePool: the time a compile takes grows with them. 0 = not known.
    uint64_t size() const {
        if (mesh || !vs.fn) return 0;
        const uint64_t v = fn_words(vs.fn), f = fs.fn ? fn_words(fs.fn) : 0;
        return v == 0 || (fs.fn && f == 0) ? 0 : v + f;
    }
};

// The pipeline state's build for a pass with the formats `sig`: its own, or those of the pass it is used in.
GfxBuild gfx_build_of(const MlrMTLRenderPipelineState* pso, const RtSignature& sig) {
    GfxBuild b;
    b.vs = HeldFunction(pso->vertex_fn);
    b.fs = HeldFunction(pso->fragment_fn);
    b.raster = pso->rasterization_enabled;
    b.sig = sig;
    b.blend = pso->blend;
    b.layout = pso->pipeline_layout;
    b.rp = sig == pso->sig ? pso->render_pass : compat_render_pass(sig);
    b.vin = pso->vertex_input;
    b.tess = pso->tess;
    b.tess_cfg = pso->tess_cfg;
    return b;
}

// The whole pipeline at once, on this thread. cache_only: only if the driver's cache has it.
VkPipeline gfx_build_full(const GfxBuild& b, bool cache_only, bool no_stub_retry) {
    t_variant_topology = b.topo;
    const VkPipeline p = compile_graphics_pipeline_for_rp(b.vs.fn, b.fs.fn, b.raster, b.sig, b.blend, b.layout, b.rp, b.vin,
                                                          b.debug_vs, b.clamp, cache_only, no_stub_retry);
    t_variant_topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    return p;
}