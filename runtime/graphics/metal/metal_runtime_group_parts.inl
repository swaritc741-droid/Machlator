// Included by metal_runtime_pso_library.inl, before the compute pipelines are made: thread groups on Arm's Mali
// (metal_runtime_group_rules.hpp and metal_runtime_group_loops.hpp say which rules and why), and groups larger than any
// device allows.
//
//   * Mali only: a kernel of which some threads could miss a barrier is compiled from a changed copy of its SPIR-V. The
//     translated kernel on the disk stays as it is, so nothing changes for another GPU.
//   * Any GPU: a group with more threads than the device allows is dispatched in parts, one pipeline each. When its threads
//     wait for each other, there is one pipeline, in which each thread does the work of several (metal_runtime_group_join.hpp).
//   * Mali only: when the GPU is lost, the kernels with barriers of the command buffer it was in are named and written to
//     the dump folder: one of them is the cause of a fault 0x55, and no such chip is at hand to try it on.

struct GroupParts {
    uint32_t x = 0, y = 0, z = 0;
    std::vector<VkPipeline> pipes;     // empty: it cannot be done; one: its threads are joined
    const GroupParts* next = nullptr;  // another size of the same state
};

namespace group_parts {

enum Rule : uint8_t { kNotLooked = 0, kNoBarrier, kEven, kChanged, kInLoop };

bool on_mali() { return vk::vendor_of(device::gpu_vendor_id()) == vk::GpuVendor::kArm; }

bool words_of(const MlrMTLFunction* fn, std::vector<uint32_t>& words) {
    words = fn->spirv;
    if (words.empty() && !(fn->module_on_disk && fn_words_for_compile(fn, words))) return false;
    fit_simd_groups(words);
    return true;
}

// Looks at the barriers of `words` and changes them where a thread could miss one.
Rule apply_rule(MlrMTLFunction* fn, std::vector<uint32_t>& words) {
    const group_rules::Held h = group_rules::hold_loops(words, narrow_lanes());
    const group_rules::Facts f = group_rules::even_barriers(words);  // looks at nothing when a barrier is in a loop
    // The first return of every translated kernel is that of a whole group outside the dispatch (setup_grid_clip): all of
    // its threads take it, which the rule allows. It is evened out as well: one kernel that ends in the fault is known (a
    // loop, metal_runtime_group_loops.hpp), whether it is the only sort is not. Not worth a line, though.
    const bool only_whole_groups = f.returns == 1 && f.added == f.barriers;
    const Rule rule = !f.barriers ? kNoBarrier : h.changed() || f.added ? kChanged : f.looped && h.why_not ? kInLoop : kEven;
    if (fn->group_rule.exchange(rule, std::memory_order_relaxed) == kNotLooked && (rule == kInLoop || (rule == kChanged && !only_whole_groups))) {
        static std::atomic<uint32_t> s_logged{0};
        if (s_logged.fetch_add(1, std::memory_order_relaxed) < 64) {
            if (h.changed()) {
                MLR_LOGI(kTag, "Thread groups: %s (%s) has %u barriers in %u loops: in %u of them all threads stay until the last one "
                         "is done, %u questions to a SIMD-group go through group memory",
                         fn_name_or(fn, "cs"), trace_fn_tag(fn).c_str(), f.barriers, h.loops, h.held, h.ballots);
            } else if (rule == kChanged) {
                MLR_LOGI(kTag, "Thread groups: %s (%s) could end or go on without some of its %u barriers: %u added, so that "
                         "all threads of a group meet the same number (Mali loses the device otherwise)",
                         fn_name_or(fn, "cs"), trace_fn_tag(fn).c_str(), f.barriers, f.added);
            } else {
                MLR_LOGI(kTag, "Thread groups: %s (%s) has a barrier in a loop (%u in all): left as it is, %s",
                         fn_name_or(fn, "cs"), trace_fn_tag(fn).c_str(), f.barriers, h.why_not);
            }
        }
    }
    return rule;
}

VkShaderModule make_module(const std::vector<uint32_t>& words, std::vector<VkShaderModule>& temp) {
    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smci.codeSize = words.size() * sizeof(uint32_t);
    smci.pCode = words.data();
    VkShaderModule m = VK_NULL_HANDLE;
    if (vkCreateShaderModule(g_vk->device(), &smci, nullptr, &m) != VK_SUCCESS) return VK_NULL_HANDLE;
    temp.push_back(m);
    return m;
}

// The changed module of a kernel, in `temp`; null when the kernel is to be compiled as it is.
VkShaderModule changed_module(MlrMTLFunction* fn, std::vector<VkShaderModule>& temp) {
    if (!on_mali() || !fn || fn->is_fallback) return VK_NULL_HANDLE;
    const uint8_t known = fn->group_rule.load(std::memory_order_relaxed);
    if (known != kNotLooked && known != kChanged) return VK_NULL_HANDLE;
    std::vector<uint32_t> words;
    if (!words_of(fn, words) || apply_rule(fn, words) != kChanged) return VK_NULL_HANDLE;
    return make_module(words, temp);
}

std::mutex g_parts_mtx;  // while the parts of a group are made: seldom, and of one kernel or two in a game

// The first part's pipeline of a group the device does not take whole; the others are dispatched by others_locked().
VkPipeline first(MlrMTLComputePipelineState* pso, uint32_t x, uint32_t y, uint32_t z, const uint32_t max_size[3], uint32_t max_threads) {
    const auto known = [pso, x, y, z]() -> const GroupParts* {
        for (const GroupParts* p = pso->group_parts.load(std::memory_order_acquire); p; p = p->next) {
            if (p->x == x && p->y == y && p->z == z) return p;
        }
        return nullptr;
    };
    const auto answer = [](const GroupParts* p) { return p->pipes.empty() ? VkPipeline(VK_NULL_HANDLE) : p->pipes[0]; };
    if (const GroupParts* p = known()) return answer(p);
    std::lock_guard lock(g_parts_mtx);
    if (const GroupParts* p = known()) return answer(p);
    auto made = std::make_unique<GroupParts>();
    made->x = x;
    made->y = y;
    made->z = z;
    MlrMTLFunction* fn = pso->fn;
    const uint32_t parts = group_rules::parts_of_group(x, y, z, max_size, max_threads);
    std::vector<uint32_t> words;
    const char* why_not = parts < 2 ? "its size cannot be divided" : pso->has_stage_in || fn->rt_linked || fn->threadgroup_args ? "a kernel of this sort is not split"
                          : !words_of(fn, words) ? "its SPIR-V cannot be read" : nullptr;
    const int64_t t0 = steady_now_ns();
    bool joined = false;
    for (uint32_t part = 0; part < parts && !why_not && !joined; ++part) {
        std::vector<uint32_t> own = words;
        if (const auto s = group_rules::split_group(own, x, y, z, parts, part); s != group_rules::Split::kDone) {
            joined = s == group_rules::Split::kWaits || s == group_rules::Split::kSharesMemory;
            why_not = joined ? group_rules::join_threads(own, x, y, z, parts).why_not : group_rules::split_text(s);
            if (why_not) break;
            if (on_mali()) group_rules::even_barriers(own);  // as in apply_rule(): a whole group that returns at once
        }
        const uint32_t spec_data[3] = {x, y, z};
        const VkSpecializationMapEntry entries[3] = {{0, 0, 4}, {1, 4, 4}, {2, 8, 4}};
        const VkSpecializationInfo spec{3, entries, sizeof(spec_data), spec_data};
        std::vector<VkShaderModule> temp;
        VkComputePipelineCreateInfo cpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        cpci.stage.module = make_module(own, temp);
        cpci.stage.pName = "main";
        cpci.stage.pSpecializationInfo = &spec;
        cpci.stage.pNext = g_vk->wave64_stage_pnext(VK_SHADER_STAGE_COMPUTE_BIT);
        cpci.layout = g_shared_pipeline_layout;
        VkPipeline pipe = VK_NULL_HANDLE;
        if (cpci.stage.module == VK_NULL_HANDLE ||
            vkCreateComputePipelines(g_vk->device(), g_vk->pipeline_cache(), 1, &cpci, nullptr, &pipe) != VK_SUCCESS) {
            why_not = "the driver does not build it";
        } else {
            made->pipes.push_back(pipe);
        }
        for (VkShaderModule m : temp) vkDestroyShaderModule(g_vk->device(), m, nullptr);
    }
    if (why_not) {
        for (VkPipeline p : made->pipes) vkDestroyPipeline(g_vk->device(), p, nullptr);  // never recorded
        made->pipes.clear();
        MLR_LOGE(kTag, "A thread group of %ux%ux%u is more than the device allows (%ux%ux%u, %u threads) and %s (%s) cannot be made "
                 "to fit: %s. Its dispatches are left out", x, y, z, max_size[0], max_size[1], max_size[2], max_threads,
                 fn_name_or(fn, "cs"), trace_fn_tag(fn).c_str(), why_not);
        dump_shader_by_tag(trace_fn_tag(fn), "its thread group is too large for this GPU");
    } else if (joined) {
        MLR_LOGI(kTag, "A thread group of %ux%ux%u is more than the device allows (%u threads): in %s (%s) each of %ux%ux%u threads "
                 "does the work of %u (built in %.0f ms)", x, y, z, max_threads, fn_name_or(fn, "cs"), trace_fn_tag(fn).c_str(),
                 x / parts, y, z, parts, static_cast<double>(steady_now_ns() - t0) * 1e-6);
    } else {
        MLR_LOGI(kTag, "A thread group of %ux%ux%u is more than the device allows (%u threads): %s goes in %u parts of %ux%ux%u "
                 "(built in %.0f ms)", x, y, z, max_threads, fn_name_or(fn, "cs"), parts, x / parts, y, z,
                 static_cast<double>(steady_now_ns() - t0) * 1e-6);
    }
    made->next = pso->group_parts.load(std::memory_order_relaxed);
    const GroupParts* p = made.release();
    pso->group_parts.store(p, std::memory_order_release);
    return answer(p);
}

// The state goes: its pipelines to the caller, which retires them.
void forget(MlrMTLComputePipelineState* pso, std::vector<VkPipeline>& pipes) {
    const GroupParts* p = pso->group_parts.exchange(nullptr, std::memory_order_acq_rel);
    while (p) {
        pipes.insert(pipes.end(), p->pipes.begin(), p->pipes.end());
        delete std::exchange(p, p->next);
    }
}

// After the dispatch of `first`: the same groups once more for each of the other parts.
template <class Dispatch>
void others_locked(MlrMTLComputeCommandEncoder* enc, VkPipeline first, Dispatch&& dispatch) MLR_REQUIRES_SHARED(g_vk_cmd_mtx) {
    for (const GroupParts* p = enc->active_pso->group_parts.load(std::memory_order_acquire); p; p = p->next) {
        if (p->pipes.empty() || p->pipes[0] != first) continue;
        for (size_t i = 1; i < p->pipes.size(); ++i) {
            vkCmdBindPipeline(enc->cmd_buf->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p->pipes[i]);
            enc->bound_pipeline = p->pipes[i];
            dispatch(enc->cmd_buf->cmd);
        }
        return;
    }
}

}  // namespace group_parts

// The GPU is lost: which kernels of command buffer `seq` have barriers. Once a run; a second caller waits for the first,
// because the run ends right after it.
void name_barrier_kernels(uint64_t seq) {
    using namespace group_parts;
    if (!on_mali()) return;
    static std::once_flag s_once;
    std::call_once(s_once, [seq] {
        std::string text;
        {
            std::lock_guard lock(g_trace_mtx);
            for (const RecentSubmit& r : g_recent_submits) {
                if (r.seq == seq) text = r.text;
            }
        }
        std::vector<std::string> tags;
        for (size_t at = text.find("cs:"); at != std::string::npos; at = text.find("cs:", at + 3)) {
            std::string tag = text.substr(at, text.find_first_of(" ,)", at) - at);
            if (std::find(tags.begin(), tags.end(), tag) == tags.end()) tags.push_back(std::move(tag));
        }
        uint32_t with = 0;
        for (const std::string& tag : tags) {
            MlrMTLFunction* fn = nullptr;
            {
                std::lock_guard lock(g_fn_by_tag_mtx);
                if (const auto it = g_fn_by_tag.find(tag); it != g_fn_by_tag.end()) fn = it->second;
            }
            {
                std::lock_guard lock(g_dump_mtx);
                fn = valid_fn(fn);
            }
            if (!fn || tag != fn->trace_tag) continue;
            uint8_t rule = fn->group_rule.load(std::memory_order_relaxed);
            std::vector<uint32_t> words;
            if (rule == kNotLooked && words_of(fn, words)) rule = apply_rule(fn, words);
            if (rule == kNotLooked || rule == kNoBarrier) continue;
            if (++with > 24) continue;
            MLR_LOGE(kTag, "  with barriers: %s %s%s", tag.c_str(), fn_name_or(fn, "cs"),
                     rule == kChanged ? " (changed: all threads come to each)" : rule == kInLoop ? " (a barrier in a loop)" : "");
            dump_shader_by_tag(tag, "a kernel with barriers, in the command buffer the GPU stopped in");
        }
        MLR_LOGE(kTag, "Command buffer #%llu: %zu kernels, %u of them with barriers. Fault 0x55 (INSTR_BARRIER_FAULT) is in one of "
                 "those: their files are in the dump folder", static_cast<unsigned long long>(seq), tags.size(), with);
    });
}