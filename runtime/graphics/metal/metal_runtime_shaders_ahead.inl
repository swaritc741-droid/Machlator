// The driver compiles a shader as soon as the game has made its function, not at the first draw that needs it. Included by
// metal_runtime_pso_gpl.inl. Which one next: metal_runtime_shaders_ahead.hpp, which says why.
//
// Only for a program that makes its functions long before it draws with them, and its pipelines at the draw
// (compile_shaders_ahead): one that makes its pipelines ahead gets them compiled then. And only with Turnip, whose cache finds
// the part again whatever the pass is; what another driver's key holds is not known. The part made here is thrown away: it
// is there for the cache, and gpl_link makes the one for the pass from it.

ShadersAhead g_shaders_ahead;
std::atomic<bool> g_shaders_ahead_on{false};
std::atomic<uint64_t> g_shaders_ahead_made{0}, g_shaders_ahead_ns{0}, g_shaders_ahead_failed{0};

bool shaders_ahead_on() {
    return g_shaders_ahead_on.load(std::memory_order_relaxed) && !only_drawn() && gpl_on() && g_vk->is_mesa_turnip();
}

bool compile_part_ahead(MlrMTLFunction* fn) {
    if (g_shared_pipeline_layout == VK_NULL_HANDLE && !ensure_bindless_infra()) return false;
    const bool fragment = fn->meta.stage == ShaderStage::Fragment;
    RtSignature sig;  // any pass will do
    sig.color[0] = VK_FORMAT_R8G8B8A8_UNORM;
    const VkRenderPass rp = compat_render_pass(sig);
    if (rp == VK_NULL_HANDLE) return false;
    std::vector<VkShaderModule> temp;
    VkPipelineShaderStageCreateInfo stage{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stage.stage = fragment ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
    stage.pName = "main";
    if (fragment) stage.pNext = g_vk->wave64_stage_pnext(VK_SHADER_STAGE_FRAGMENT_BIT);
    stage.module = fn_module_for_compile(fn, temp);
    if (stage.module == VK_NULL_HANDLE) return false;
    GfxFixedState fx(true, sig, BlendStates{}, nullptr, false);
    VkGraphicsPipelineLibraryCreateInfoEXT part{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT};
    part.flags = fragment ? VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT
                          : VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT;
    VkGraphicsPipelineCreateInfo g{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    g.pNext = &part;
    g.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | careful_flags(fn);
    g.stageCount = 1;
    g.pStages = &stage;
    g.pDynamicState = &fx.dyn;
    if (fragment) {
        g.pDepthStencilState = &fx.dss;
        g.pMultisampleState = &fx.ms;
    } else {
        g.pViewportState = &fx.vps;
        g.pRasterizationState = &fx.rs;
    }
    g.layout = g_shared_pipeline_layout;
    g.renderPass = rp;
    InflightPipeline* inflight = inflight_begin();
    if (inflight) {
        std::snprintf(inflight->desc, sizeof(inflight->desc), "pipeline library ahead of its use, %s part: %s(%zu w) %s",
                      fragment ? "fragment" : "vertex", fn_name_or(fn, "?"), fn_words(fn), trace_fn_tag(fn).c_str());
        inflight_set_stage(inflight, fragment ? 1 : 0, fn);
        inflight_set_stage(inflight, fragment ? 0 : 1, nullptr);
    }
    VkPipeline made = VK_NULL_HANDLE;
    VkResult r;
    {
        const DriverTurn turn;
        r = vkCreateGraphicsPipelines(g_vk->device(), g_vk->pipeline_cache(), 1, &g, nullptr, &made);
    }
    inflight_end(inflight);
    for (VkShaderModule m : temp) vkDestroyShaderModule(g_vk->device(), m, nullptr);
    if (r != VK_SUCCESS) return false;
    vkDestroyPipeline(g_vk->device(), made, nullptr);
    g_pipelines_created.fetch_add(1, std::memory_order_relaxed);  // work the driver's cache keeps
    return true;
}

// With little memory left the game needs it more than its next place does.
bool memory_for_shaders_ahead() {
    const long left = system_memory_left();
    return left < 0 || left >= 1024 * 1024;
}
// A job of the background threads: the one wanted most now, which need not be the one it was queued for.
void run_shader_ahead() {
    if (!memory_for_shaders_ahead()) {  // the shader keeps its place
        g_shaders_ahead.put_off();
        return;
    }
    ShadersAhead::Next next;
    if (!g_shaders_ahead.next(next)) return;
    auto* const fn = static_cast<MlrMTLFunction*>(next.fn);
    if (!next.needless) {
        const int64_t t0 = steady_now_ns();
        if (compile_part_ahead(fn)) {
            g_shaders_ahead.done(next.key);
            g_shaders_ahead_made.fetch_add(1, std::memory_order_relaxed);
        } else {
            g_shaders_ahead_failed.fetch_add(1, std::memory_order_relaxed);
        }
        g_shaders_ahead_ns.fetch_add(static_cast<uint64_t>(steady_now_ns() - t0), std::memory_order_relaxed);
    }
    objc::release_object(fn);
}
void queue_shaders_ahead(size_t n) {
    for (size_t i = 0; i < n; ++i) bg_submit(nullptr, BgRank::kShader, &run_shader_ahead);
}
// The jobs put off, once there is memory again.
void take_up_shaders_put_off() { queue_shaders_ahead(g_shaders_ahead.take_up(steady_now_ns(), &memory_for_shaders_ahead)); }

// The game has made this function (msl or air, with or without constants).
void shader_made(MlrMTLFunction* fn) {
    if (!fn || !shaders_ahead_on() || fn->is_fallback || fn->is_passthrough || fn->links_stage_in || fn->rt_callable || !fn_has_module(fn) ||
        (fn->meta.stage != ShaderStage::Vertex && fn->meta.stage != ShaderStage::Fragment)) {
        return;
    }
    objc::retain_object(fn);
    if (g_shaders_ahead.offer(gpl_fn_key(fn), fn->meta.name, fn)) queue_shaders_ahead(1);
    else objc::release_object(fn);
}

// gpl_link needs this shader's part.
void shader_ahead_used(MlrMTLFunction* fn) {
    if (!shaders_ahead_on()) return;
    queue_shaders_ahead(g_shaders_ahead.used(gpl_fn_key(fn), fn->meta.name).to_do);
    take_up_shaders_put_off();
}

void log_shaders_ahead(double secs) {
    take_up_shaders_put_off();
    static uint64_t s_made = 0, s_ns = 0;
    const uint64_t made = g_shaders_ahead_made.load(std::memory_order_relaxed), ns = g_shaders_ahead_ns.load(std::memory_order_relaxed);
    const ShadersAhead::Counts c = g_shaders_ahead.counts();
    if (made == s_made && c.waiting == c.left) return;
    MLR_LOGI(kTag, "Shaders ahead of their draws %.1fs: %llu compiled in %.0f ms, %zu to do, %zu left alone (no pipeline has such a "
             "function), %zu put off for want of memory | in all %llu compiled, %llu failed; of the shaders drawn with, %llu were ready and %llu were not", secs,
             static_cast<unsigned long long>(made - s_made), static_cast<double>(ns - s_ns) * 1e-6, c.waiting - c.left, c.left,
             c.put_off,
             static_cast<unsigned long long>(made), static_cast<unsigned long long>(g_shaders_ahead_failed.load(std::memory_order_relaxed)),
             static_cast<unsigned long long>(c.used_ahead), static_cast<unsigned long long>(c.used_first));
    s_made = made;
    s_ns = ns;
}
