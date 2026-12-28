// Included by metal_runtime_pso_library.inl: a shader the driver's compiler refuses.
//
// Until 2026-12-24 a refused render pipeline got stub stages, which draw nothing: the object was missing from the picture,
// and the log did not say which shader it was (Elden Ring in nxnative on Turnip: one fragment shader of 11308 words, refused
// in every run). Now the shader is named, with the driver's answer, and written to the dump folder, and the real shader is
// tried again in its other form (metal_shaders.hpp OtherShaderForm): the fragment function first, then both. What works
// stays with the function, so its next pipelines are built from it at once. Stub stages are what is left after that.

void dump_shader_words(const MlrMTLFunction* fn, const std::vector<uint32_t>& words, const char* why);  // metal_runtime_shader_library.inl

namespace refused_shader {

// The words of the function in its other form: translated again from its AIR, or from the shader cache.
bool other_words(const MlrMTLFunction* fn, std::vector<uint32_t>& words) {
    words.clear();
    if (!fn || fn->is_fallback || fn->is_passthrough || fn->rt_linked) return false;
    const OtherShaderForm form;
    std::string err;
    ShaderTranslateInfo info;
    bool ok = false;
    if (!fn->meta.bitcode.empty() && !fn->stage_in_linked) {
        ok = translate_air_to_spirv(fn->meta, words, err, &info);
    } else if (fn->lib_key && !g_debug_opts.pso_library_dir.empty()) {
        MetallibFunction meta;
        std::vector<uint64_t> parts;
        ok = psolib_translate(g_debug_opts.pso_library_dir, fn->lib_key, meta, parts, words, err, info);
    }
    ok = ok && !info.fallback && !words.empty();
    if (!ok) words.clear();
    return ok;
}

// The driver refused a pipeline of `vs` (may be null: `fs` is a kernel then) and `fs`. `build` makes it again from the
// functions as they are by then.
template <class Build>
VkPipeline build_other_form(MlrMTLFunction* vs, MlrMTLFunction* fs, VkResult said, Build&& build) {
    if (said == VK_SUCCESS || said == VK_ERROR_DEVICE_LOST) return VK_NULL_HANDLE;  // it was not asked, or answers nothing any more
    static std::mutex s_mtx;
    static std::unordered_set<std::string> s_named;
    const std::string pair = trace_fn_tag(vs) + " " + trace_fn_tag(fs);
    bool first = false;
    {
        std::lock_guard lock(s_mtx);
        first = s_named.size() < 256 && s_named.insert(pair).second;
    }
    if (!first) {  // asked before; another thread may have found the answer while this one's was refused
        const auto turned = [](const MlrMTLFunction* fn) { return fn && fn->other_form.load(std::memory_order_acquire); };
        return turned(vs) || turned(fs) ? build() : VkPipeline(VK_NULL_HANDLE);
    }
    MLR_LOGW(kTag, "The driver refused a pipeline (%d): vertex %s %s (%zu words), fragment / kernel %s %s (%zu words); its shaders are "
             "tried in another form", static_cast<int>(said), fn_name_or(vs, "none"), trace_fn_tag(vs).c_str(), fn_words(vs),
             fn_name_or(fs, "none"), trace_fn_tag(fs).c_str(), fn_words(fs));
    for (MlrMTLFunction* fn : {vs, fs}) {
        // Not by its tag: that may lead to no object, or to another one (up to 0.6.20 nothing was written).
        std::vector<uint32_t> words;
        if (fn && !fn->is_fallback && (!fn->spirv.empty() || fn_words_for_compile(fn, words))) {
            dump_shader_words(fn, words.empty() ? fn->spirv : words, "refused by the driver");
        }
    }
    MlrMTLFunction* turned[2] = {};
    size_t n = 0;
    for (MlrMTLFunction* fn : {fs, vs}) {
        std::vector<uint32_t> words;
        if (!fn || !other_words(fn, words)) continue;
        if (!fn->other_form.exchange(true, std::memory_order_acq_rel)) turned[n++] = fn;
        if (const VkPipeline p = build(); p != VK_NULL_HANDLE) {
            MLR_LOGW(kTag, "The driver takes it with %s %s in its other form (%zu words)", fn_name_or(fn, "?"),
                     trace_fn_tag(fn).c_str(), words.size());
            return p;
        }
    }
    for (size_t i = 0; i < n; ++i) turned[i]->other_form.store(false, std::memory_order_release);
    MLR_LOGE(kTag, "The driver refuses it in the other form as well: %s", pair.c_str());
    return VK_NULL_HANDLE;
}

}  // namespace refused_shader
