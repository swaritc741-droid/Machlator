// Variants of a render pipeline with one stage of the runtime's own, for the draws of two switches. Included by
// metal_runtime_pso_library.inl after metal_runtime_pso_build.inl.
//
// They are extras: the draw is right without them. So they are only built in the background, never waited for, never taken
// from pipeline libraries, not written into the PSO library, and one that cannot be made is a null pipeline, not one with a
// stand-in stage.

namespace draw_merge {
// What the merged variant of a pipeline state is made from (metal_runtime_rec_draw_merge.inl). Shared with its builds, which
// may outlive the state.
struct Shader {
    uint32_t attr_location = kNoMergeAttr;  // the vertex attribute that has one value for a whole draw, and its buffer
    uint32_t attr_buffer = 0;
    // By the first build, under the lock; a draw reads fs_live once a variant is there.
    std::mutex mtx;
    bool looked = false;
    std::vector<uint32_t> words;  // empty: this function cannot be merged
    uint32_t fs_live = 0xFF;      // [[buffer(0..7)]] whose address the fragment function needs
};

// The vertex function's words for merged draws. False: it has another shape than the rewriting knows, for good.
bool patched(Shader& s, const MlrMTLFunction* vs, const MlrMTLFunction* fs, std::vector<uint32_t>& words) {
    std::lock_guard lock(s.mtx);
    if (!s.looked) {
        s.looked = true;
        std::string why;
        std::vector<uint32_t> v = vs->spirv, f = fs->spirv;
        constexpr uint32_t kVsBuffers = offsetof(PushConstantsData, bufs_a) / 8, kFsBuffers = offsetof(PushConstantsData, bufs_b) / 8;
        const auto writes = [](const std::vector<uint32_t>& w) {
            return (machlator::gfx::metal::pass_overlap::access_of(w) & machlator::gfx::metal::pass_overlap::kWritesMemory) != 0;
        };
        if ((v.empty() && !fn_words_for_compile(vs, v)) || (f.empty() && !fn_words_for_compile(fs, f))) {
            why = "its SPIR-V cannot be read back";
        } else if (writes(v) || writes(f)) {
            why = "a shader that writes memory";  // the draws of open runs change places
        } else if (s.attr_location != kNoMergeAttr && s.attr_buffer < 7 && (spirv_live_push_buffers(v, kVsBuffers) >> s.attr_buffer & 1)) {
            why = "the attribute's buffer is read by its address too";
        } else if (spirv_make_draw_merge(v, kPcMergeTableAt, s.attr_location, s.words, why)) {
            s.fs_live = spirv_live_push_buffers(f, kFsBuffers);
        } else {
            s.words.clear();
        }
        MLR_LOGI(kTag, "Merged draws: vs=%s fs=%s %s%s", fn_tag(const_cast<MlrMTLFunction*>(vs)), fn_tag(const_cast<MlrMTLFunction*>(fs)),
                 s.words.empty() ? "cannot be merged: " : "can be merged", s.words.empty() ? why.c_str() : "");
    }
    words = s.words;
    return !words.empty();
}
}  // namespace draw_merge

// Fragment shaders that write the draw's slot (sources beside them: shaders/vis_mark_*.frag).
const uint32_t kVisMarkSeenSpv[] = {
#include "shaders/vis_mark_store.frag.spv.inc"
};
const uint32_t kVisMarkCountSpv[] = {
#include "shaders/vis_mark_count.frag.spv.inc"
};

VkPipeline compile_draw_variant(const GfxBuild& b) {
    if (!g_vk || g_vk->device() == VK_NULL_HANDLE || b.rp == VK_NULL_HANDLE || !b.vs.fn || b.vs.fn->is_fallback) return VK_NULL_HANDLE;
    const VkDevice dev = g_vk->device();
    const bool merged = b.variant == DrawVariant::kMerged;
    std::vector<VkShaderModule> temp;
    VkPipelineShaderStageCreateInfo stages[2]{};
    uint32_t n_stages = 0;
    bool modules = true;
    const auto add = [&](VkShaderStageFlagBits stage, VkShaderModule m) {
        modules = modules && m != VK_NULL_HANDLE;
        VkPipelineShaderStageCreateInfo& s = stages[n_stages++];
        s.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        s.stage = stage;
        s.module = m;
        s.pName = "main";
        if (stage == VK_SHADER_STAGE_FRAGMENT_BIT) s.pNext = g_vk->wave64_stage_pnext(stage);
    };
    if (merged) {
        std::vector<uint32_t> words;
        if (b.fs.fn && !b.fs.fn->is_fallback && b.merge && draw_merge::patched(*b.merge, b.vs.fn, b.fs.fn, words)) {
            const VaryingLink link = fn_varying_link(b.vs.fn, b.fs.fn);
            if (link.changes_module()) {
                move_varying_outputs(words, link);
                fill_varying_outputs(words, link);
            }
            VkShaderModule m = VK_NULL_HANDLE;
            if (make_translated_module(words, &m) != VK_SUCCESS) m = VK_NULL_HANDLE;
            if (m != VK_NULL_HANDLE) temp.push_back(m);
            add(VK_SHADER_STAGE_VERTEX_BIT, m);
            if (modules) add(VK_SHADER_STAGE_FRAGMENT_BIT, fn_module_for_compile(b.fs.fn, temp));
        } else {
            modules = false;
        }
    } else {
        add(VK_SHADER_STAGE_VERTEX_BIT, fn_module_for_compile(b.vs.fn, temp));
        const bool count = b.variant == DrawVariant::kMarkCount;
        VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        smci.codeSize = count ? sizeof(kVisMarkCountSpv) : sizeof(kVisMarkSeenSpv);
        smci.pCode = count ? kVisMarkCountSpv : kVisMarkSeenSpv;
        VkShaderModule m = VK_NULL_HANDLE;
        if (modules && vkCreateShaderModule(dev, &smci, nullptr, &m) != VK_SUCCESS) m = VK_NULL_HANDLE;
        if (m != VK_NULL_HANDLE) temp.push_back(m);
        add(VK_SHADER_STAGE_FRAGMENT_BIT, m);
    }
    VkPipeline out = VK_NULL_HANDLE;
    VkResult res = VK_ERROR_INITIALIZATION_FAILED;
    if (modules) {
        BlendStates blend = b.blend;
        for (uint32_t i = 0; !merged && i < kMaxColorAttachments; ++i) blend[i].colorWriteMask = 0;  // nothing gives them a value
        const GfxFixedState fx(b.raster, b.sig, blend, b.vin, b.clamp && b.raster && g_vk->depth_clamp_enabled());
        VkGraphicsPipelineCreateInfo gpci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        fx.apply_all(gpci);
        gpci.stageCount = n_stages;
        gpci.pStages = stages;
        gpci.layout = b.layout;
        gpci.renderPass = b.rp;
        gpci.flags |= careful_flags(b.vs.fn, merged ? b.fs.fn : nullptr);
        InflightPipeline* inflight = inflight_begin();
        if (inflight) {
            std::snprintf(inflight->desc, sizeof(inflight->desc), "%s variant vertex=%s fragment=%s", merged ? "merged draws" : "occlusion mark",
                          fn_name_or(b.vs.fn, "?"), fn_name_or(b.fs.fn, "none"));
            inflight_set_stage(inflight, 0, b.vs.fn);
            inflight_set_stage(inflight, 1, merged ? b.fs.fn : nullptr);
        }
        {
            const DriverTurn turn;
            const int64_t t0 = steady_now_ns();
            res = vkCreateGraphicsPipelines(dev, g_vk->pipeline_cache(), 1, &gpci, nullptr, &out);
            g_pipeline_compile_ns.fetch_add(static_cast<uint64_t>(steady_now_ns() - t0), std::memory_order_relaxed);
        }
        inflight_end(inflight);
    }
    for (VkShaderModule m : temp) vkDestroyShaderModule(dev, m, nullptr);
    if (res != VK_SUCCESS) out = VK_NULL_HANDLE;
    if (out != VK_NULL_HANDLE) g_pipelines_created.fetch_add(1, std::memory_order_relaxed);
    static std::atomic<uint64_t> s_n{0};
    const uint64_t n = s_n.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 8 || (n & (n - 1)) == 0) {
        MLR_LOGI(kTag, "Pipeline variant for %s #%llu: vs=%s fs=%s %s", merged ? "merged draws" : "occlusion marks",
                 static_cast<unsigned long long>(n), fn_tag(b.vs.fn), fn_tag(b.fs.fn), out != VK_NULL_HANDLE ? "built" : "not made");
    }
    return out;
}
