// metal_runtime.cpp, part: MTLCommandQueue -> MTLCommandBuffer, pipeline state variants.
// Command buffer creation, render pipeline state variants and their release, late store-action notes.
// Included by metal_runtime.cpp inside its anonymous namespace, at this point of the file: one translation unit,
// so everything above in metal_runtime.cpp and its earlier parts is visible here (docs/runtime-audit.md,
// phase 5: split without changing the compiled code).

// MTLCommandBufferDescriptor (registered with the other descriptors, metal_runtime_setup_register.inl).
struct CmdBufDesc : objc::ObjcObject {
    bool retained;  // retainedReferences, YES by default
    uint64_t error_options;
    void* log_state;
};

// --- CommandQueue -> CommandBuffer -> RenderCommandEncoder ---
void* queue_command_buffer(MlrMTLCommandQueue* queue, objc::SEL) {
    auto* cb = static_cast<MlrMTLCommandBuffer*>(objc::alloc_object(g_cls_cmd_buf, sizeof(MlrMTLCommandBuffer)));
    cb->created_ns = mono_now_ns();
    cb->signals_event = false;
    cb->queue = queue;
    // Whether a game works with one queue or several: on a Mac several run beside each other, here all go into one.
    if (queue && !queue->used.load(std::memory_order_relaxed) && !queue->used.exchange(true, std::memory_order_relaxed)) {
        static std::atomic<uint32_t> s_queues{0};
        if (const uint32_t n = s_queues.fetch_add(1, std::memory_order_relaxed) + 1; n <= 8) {
            MLR_LOGI(kTag, "Command queue %p gives its first command buffer: queue %u in use", static_cast<void*>(queue), n);
        }
    }
    // +0 like -[MTLCommandQueue commandBuffer]: the caller's pool owns the creation reference; from commit to
    // completion the completion queue holds one of its own (enqueue_completion).
    objc::set_object_dtor(cb, &cmd_buffer_dtor);
    g_cb_alive.fetch_add(1, std::memory_order_relaxed);
    cb->open.tracked = true;  // counts as open from the first thing recorded into it (open_cmdbufs.hpp)
    objc::autorelease_object(cb);
    if (g_cb_trace_used.load(std::memory_order_relaxed) || g_breadcrumb_buf.buffer != VK_NULL_HANDLE) {
        // The allocation may reuse a never-committed command buffer's address: drop its stale traces. Since 2026-11-30
        // (R10) only where such entries can exist: the fault trace lives in the command buffer itself
        // (MlrMTLCommandBuffer::trace, freed with it) unless legacy_record_paths was on at some point of the run,
        // breadcrumbs only with their buffer.
        std::lock_guard tlock(g_trace_mtx);
        g_cb_trace.erase(cb);
        g_cb_bc.erase(cb);
    }
    if (g_vk && g_vk->device() != VK_NULL_HANDLE) {
        // No recording lock since 2026-11-30 (R1 step 2.2; g_vk_cmd_mtx exclusively until then, and still in legacy
        // lock mode): the new command buffer is not published yet, its pool and fence come from lists with locks of
        // their own (g_cmd_pool_mtx, g_cmd_book_mtx), g_cmd_handles has g_cmd_book_mtx, and the reaping takes what it
        // needs itself.
        LegacyExclusive legacy(kExCmdBufCreate);
        VkDevice dev = g_vk->device();
        reap_completed_cmds();
        VkCommandBuffer spare = VK_NULL_HANDLE;  // R6: a reset command buffer that came with the pool
        cb->pool = cmd_pool_acquire_locked(VK_COMMAND_BUFFER_LEVEL_PRIMARY, &spare);
        CmdOwnedHandles stale;
        bool had_stale = false;
        {
            std::lock_guard lock(g_cmd_book_mtx);
            if (auto it = g_cmd_handles.find(cb); it != g_cmd_handles.end()) {
                stale = std::move(it->second);
                had_stale = true;
                g_cmd_handles.erase(it);
            }
            if (cb->pool != VK_NULL_HANDLE) g_cmd_handles[cb].pool = cb->pool;
        }
        if (had_stale) {
            for (VkFramebuffer fb : stale.fbs) {
                if (fb != VK_NULL_HANDLE) vkDestroyFramebuffer(dev, fb, nullptr);
            }
            for (VkRenderPass rp : stale.rps) {
                if (rp != VK_NULL_HANDLE) vkDestroyRenderPass(dev, rp, nullptr);
            }
            // A never-committed command buffer whose memory was reused: its primary handle is gone with the object.
            cmd_pools_release_locked(stale.pool, VK_NULL_HANDLE, stale.prior_cmds, stale.secondaries,
                                     /*abandoned=*/true);
        }
        if (cb->pool == VK_NULL_HANDLE) {
            MLR_LOGE(kTag, "commandBuffer: vkCreateCommandPool failed; the command buffer records nothing");
            return cb;
        }
        VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cbai.commandPool = cb->pool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1;
        if (spare != VK_NULL_HANDLE) {
            cb->cmd = spare;
        } else if (vkAllocateCommandBuffers(g_vk->device(), &cbai, &cb->cmd.raw) != VK_SUCCESS) {
            cb->cmd = VK_NULL_HANDLE;
            MLR_LOGE(kTag, "commandBuffer: vkAllocateCommandBuffers failed; the command buffer records nothing");
            return cb;
        } else {
            hot_add(kHotCmdBufAllocs);
        }
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cb->cmd, &bi);
        cb->raster_owner = nullptr;
        cb->graphics_desc_bound = false;
        cb->compute_desc_bound = false;
        cb->pc_known = 0;
        cb->cur_prim_topology = -1;
        cb->cur_prim_restart = -1;
        cb->compute_finish_pending = false;
        cb->xfer_pending = false;
        if (XferRanges* x = cb->xfer.peek()) x->clear();
        cb->upload_image = VK_NULL_HANDLE;
        cb->upload_n = 0;
        if (cb->readback) cb->readback->clear();
        // Metal tracks hazards across command buffers of a queue (and encodeWaitForEvent orders them);
        // Vulkan submissions on one queue may overlap. Order everything earlier before this buffer.
        {
            VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
            mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            vkCmdPipelineBarrier(cb->cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1,
                                 &mb, 0, nullptr, 0, nullptr);
            count_barrier(kBarCbStart);
        }
        const bool sampled = g_bc_forensic || (g_present_count.load(std::memory_order_relaxed) % kProfileEvery) == 0;
        cb->timed_for_faults = !sampled && g_ts_pool != VK_NULL_HANDLE &&
                               watch_for_faults(mono_now_ns(), g_fault_seen_ns.load(std::memory_order_relaxed),
                                                g_faults_named.load(std::memory_order_relaxed));
        cb->profiled = sampled || cb->timed_for_faults;
        breadcrumb(cb, cb->cmd, "command buffer start");  // GPU timing reference point

        // render_done_sem is created lazily in cb_commit only when cb->pending_present != nullptr.
        cb->fence = acquire_fence(dev);
    }
    return cb;
}

// A pipeline of a PSO for something else than its descriptor's formats: the pass it is used in has others, the encoder
// clamps depth on a driver without that dynamic state, or it draws points or lines. In the PSO's `variants` list.
struct PsoVariant {
    RtSignature sig;
    bool debug_vs = false;  // built with the fullscreen debug vertex stub
    bool clamp = false;     // static depthClampEnable (g_static_depth_clamp)
    VkPrimitiveTopology topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;  // points / lines: class_pipeline
    DrawVariant variant = DrawVariant::kOwn;  // another one: draw_variant
    PsoPool::Slot slot{};
    PsoVariant* next = nullptr;
};

namespace meshdesc { void pipeline_gone(MlrMTLRenderPipelineState* pso, std::vector<VkPipeline>& pipes); }  // metal_runtime_mesh_desc.inl
namespace draw_merge {
void pipeline_gone(MlrMTLRenderPipelineState* pso);
std::shared_ptr<Shader> shader_of(const MlrMTLRenderPipelineState* pso);
}  // metal_runtime_rec_draw_merge.inl
namespace vis_mark { VkPipeline pipeline_for(MlrMTLRenderCommandEncoder* enc); }  // metal_runtime_rec_vis_mark.inl
// Render PSO released by the game: its functions and its variants go; its VkPipelines once command buffers in flight are
// done with them. Nothing here waits for a build: what has begun ends by itself and is thrown away.
void render_pso_dtor(objc::ObjcObject* o) {
    auto* pso = static_cast<MlrMTLRenderPipelineState*>(o);
    g_pso_pool.cancel(pso->main);
    gpl_forget_pso(pso);  // its full compile (metal_runtime_pso_gpl.inl); after the cancel, which may have asked for it
    std::vector<VkPipeline> pipes{pso->main.value};
    pso->main.value = VK_NULL_HANDLE;
    if (const VkPipeline opt = pso->optimized.exchange(VK_NULL_HANDLE, std::memory_order_acq_rel)) pipes.push_back(opt);
    for (PsoVariant* v = pso->variants.exchange(nullptr, std::memory_order_acq_rel); v;) {
        g_pso_pool.cancel(v->slot);
        pipes.push_back(v->slot.value);
        delete std::exchange(v, v->next);
    }
    if (pso->mesh) meshdesc::pipeline_gone(pso, pipes);
    draw_merge::pipeline_gone(pso);
    retire_pipelines(std::move(pipes));
    hold_function(pso->vertex_fn, nullptr);
    hold_function(pso->fragment_fn, nullptr);
}

// "Do not wait for shader compiles": why a draw with `pso` cannot be left out while its pipeline is being built, or kNo
// when it can. Left out only where the missing draw mends itself: a pass that draws the same scene again in the next
// frame (PassHistory). Asked for every draw whose pipeline is missing, with the depth and stencil state it is made with.
DrawWait draw_waits_because(const MlrMTLRenderCommandEncoder* enc, const MlrMTLRenderPipelineState* pso) {
    if (!gfx_no_wait()) return DrawWait::kSwitch;
    if (pso->fetch) return DrawWait::kFetch;
    if (!pso->rasterization_enabled) return DrawWait::kBuffersOnly;
    if (enc->is_swapchain_pass) return DrawWait::kScreen;
    if (enc->active_sig.ds == VK_FORMAT_UNDEFINED) return DrawWait::kNoDepth;
    const DepthStencilValues& ds = enc->raster.ds;
    // A draw that writes the depth without looking at it, into a depth buffer the pass has not cleared, is what clears or
    // fills it (note_depth_filled): everything drawn after it would be measured by the depth of an earlier frame.
    const bool fills = enc->pass_depth_kept && ds.depth_write && ds.depth_cmp == 7;
    if (enc->pass_redrawn && !fills) return DrawWait::kNo;
    const auto marks = [](const StencilFace& f) {
        return StencilUse{f.cmp, f.fail, f.depth_fail, f.pass, f.write_mask}.writes();
    };
    const bool lasts = ds.depth_write || (vk_format_has_stencil(enc->active_sig.ds) && (marks(ds.front) || marks(ds.back)));
    if (enc->pass_recoloured && !lasts) return DrawWait::kNo;
    return DrawWait::kKept;
}

void note_draw_wait(const MlrMTLRenderCommandEncoder* enc, const MlrMTLRenderPipelineState* pso, DrawWait why, int64_t ns,
                    size_t pipelines, size_t draws) {
    const auto i = static_cast<size_t>(why);
    g_draw_waits[i].fetch_add(1, std::memory_order_relaxed);
    g_draw_wait_ns[i].fetch_add(static_cast<uint64_t>(std::max<int64_t>(ns, 0)), std::memory_order_relaxed);
    if (ns < 30'000'000) return;
    static std::atomic<uint64_t> s_n{0};
    const uint64_t n = s_n.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n > 64 && (ns < 100'000'000 || n > 1000) && (n & (n - 1)) != 0) return;
    const RtSignature& sig = enc->active_sig;
    char put_off[64] = "";
    if (draws) std::snprintf(put_off, sizeof(put_off), ", with %zu draws put off to its end", draws);
    char kept[224] = "";  // what the rule went by
    if (why == DrawWait::kKept) {
        const PassHistory::Look l =
            g_pass_history.look(g_present_count.load(std::memory_order_relaxed), enc->att_hash, enc->pass_depth);
        char age[40] = "never";
        if (l.depth_age >= 0) std::snprintf(age, sizeof(age), "%lld frame(s) ago", static_cast<long long>(l.depth_age));
        std::snprintf(kept, sizeof(kept), " | seen in %u%s frame(s), %s, depth %s, started anew: %s, colours cleared in every "
                      "frame: %s; the draw's depth test %u, writes depth: %s", l.frames, l.frames >= 3 ? " or more" : "",
                      enc->pass_view ? "the view's shape" : "another shape", enc->pass_depth_kept ? "loaded" : "cleared", age,
                      enc->pass_recoloured ? "yes" : "no", enc->raster.ds.depth_cmp, enc->raster.ds.depth_write ? "yes" : "no");
    }
    MLR_LOGW(kTag, "A %s waited %.0f ms for %zu pipeline(s) (#%llu)%s: %s | pass %ux%u, %u colours (first format %d), depth "
             "format %d, vs=%s fs=%s%s", draws ? "pass" : "draw", static_cast<double>(ns) * 1e-6, pipelines,
             static_cast<unsigned long long>(n), put_off, kDrawWaitWhy[i], enc->pass_w, enc->pass_h, sig.color_count(),
             static_cast<int>(sig.color[0]), static_cast<int>(sig.ds), pso ? fn_name_or(pso->vertex_fn, "-") : "-",
             pso ? fn_name_or(pso->fragment_fn, "-") : "-", kept);
}

// The PSO's pipeline for its own formats (gfx_slot_pipeline). Free when it is built.
VkPipeline render_pso_main_pipeline(const MlrMTLRenderCommandEncoder* enc, MlrMTLRenderPipelineState* pso, DrawWait why) {
    // The full compile that replaced a pipeline linked from libraries (metal_runtime_pso_gpl.inl).
    if (const VkPipeline opt = pso->optimized.load(std::memory_order_acquire)) return opt;
    const VkPipeline p = gfx_slot_pipeline(pso->main, enc, why);
    if (p != VK_NULL_HANDLE) gpl_full_compile_on_draw(pso);  // a linked one: its full compile is wanted now
    return p;
}

PsoVariant* find_pso_variant(const MlrMTLRenderPipelineState* pso, const RtSignature& sig, bool debug_vs, bool clamp,
                             VkPrimitiveTopology topo, DrawVariant variant) {
    for (PsoVariant* v = pso->variants.load(std::memory_order_acquire); v; v = v->next) {
        if (v->clamp == clamp && v->topo == topo && v->debug_vs == debug_vs && v->variant == variant && v->sig == sig) return v;
    }
    return nullptr;
}

// Adds the variant to the PSO and gives it a build: in the background when its draws do not wait for it where they stand.
PsoVariant* add_pso_variant(MlrMTLRenderPipelineState* pso, const RtSignature& sig, bool debug_vs, bool clamp,
                            VkPrimitiveTopology topo, bool background, DrawVariant variant = DrawVariant::kOwn) {
    GfxBuild b = gfx_build_of(pso, sig);
    for (uint32_t i = 0; i < kMaxColorAttachments; ++i) {
        if (pso->sig.color[i] == VK_FORMAT_UNDEFINED) b.blend[i] = VkPipelineColorBlendAttachmentState{};
    }
    b.debug_vs = debug_vs;
    b.clamp = clamp;
    b.topo = topo;
    b.variant = variant;
    if (variant == DrawVariant::kMerged) b.merge = draw_merge::shader_of(pso);
    static std::atomic<uint32_t> s_log{0};
    if (variant != DrawVariant::kOwn) {
        // compile_draw_variant says what it made
    } else if (topo != VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST) {
        static std::atomic<uint64_t> s_topo{0};
        const uint64_t n = s_topo.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 8 || (n & (n - 1)) == 0) {
            MLR_LOGI(kTag, "PSO variant #%llu for %s: vs=%s fs=%s", static_cast<unsigned long long>(n),
                     topo == VK_PRIMITIVE_TOPOLOGY_POINT_LIST ? "points" : "lines", fn_tag(pso->vertex_fn),
                     fn_tag(pso->fragment_fn));
        }
    } else if (clamp) {
        const uint64_t n = g_clamp_variants_built.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 8 || (n & (n - 1)) == 0) {
            MLR_LOGI(kTag, "PSO variant #%llu with static depth clamp (setDepthClipMode:Clamp, no dynamic depth clamp "
                     "on this driver): vs=%s fs=%s", static_cast<unsigned long long>(n), fn_tag(pso->vertex_fn),
                     fn_tag(pso->fragment_fn));
        }
    } else if (!debug_vs && s_log.fetch_add(1, std::memory_order_relaxed) < 16) {
        MLR_LOGI(kTag, "PSO variant for pass formats: pso c0=%d c1=%d c2=%d c3=%d ds=%d -> pass c0=%d c1=%d c2=%d c3=%d ds=%d "
                 "(fs=%s)", pso->sig.color[0], pso->sig.color[1], pso->sig.color[2], pso->sig.color[3], pso->sig.ds,
                 sig.color[0], sig.color[1], sig.color[2], sig.color[3], sig.ds, fn_name_or(pso->fragment_fn, "none"));
    }
    const VkPipeline cached = background ? gfx_build_from_cache(b) : VK_NULL_HANDLE;
    std::lock_guard lock(g_pso_variant_mtx);
    if (PsoVariant* v = find_pso_variant(pso, sig, debug_vs, clamp, topo, variant)) {  // another recording thread was first
        gfx_build_discard(cached);
        return v;
    }
    auto* v = new PsoVariant;
    v->sig = sig;
    v->debug_vs = debug_vs;
    v->clamp = clamp;
    v->topo = topo;
    v->variant = variant;
    if (cached != VK_NULL_HANDLE) {
        v->slot.value = cached;
    } else {
        g_pso_pool.submit(v->slot, std::move(b), nullptr, background);
    }
    v->next = pso->variants.load(std::memory_order_relaxed);
    pso->variants.store(v, std::memory_order_release);
    return v;
}

// Pipeline of `pso` for the open pass's attachment signature. Metal requires PSO and pass formats to match; a
// mismatch (e.g. an sRGB PSO on a UNORM drawable) gets a variant built for the pass. Pass slots the PSO leaves
// unused get no writes (writeMask 0), like Metal. `clamp`: the static depth-clamp variant (g_static_depth_clamp).
// Null as gfx_slot_pipeline.
VkPipeline resolve_pso_variant(MlrMTLRenderCommandEncoder* enc, MlrMTLRenderPipelineState* pso, bool debug_vs,
                               bool clamp, VkPrimitiveTopology topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST) {
    const RtSignature& sig = (enc->active_render_pass != VK_NULL_HANDLE) ? enc->sig_for(pso) : pso->sig;
    const DrawWait waits = debug_vs ? DrawWait::kDebugVs : draw_waits_because(enc, pso);
    PsoVariant* v = find_pso_variant(pso, sig, debug_vs, clamp, topo, DrawVariant::kOwn);
    if (!v) {
        const bool background = waits == DrawWait::kNo || (can_be_put_off(waits) && !enc->draws_wait);
        v = add_pso_variant(pso, sig, debug_vs, clamp, topo, background);
    }
    return gfx_slot_pipeline(v->slot, enc, waits);
}

// The variant with a stage of our own for triangles drawn in the open pass; null while it is being built and when it cannot
// be. The draw is right without it, so nobody waits.
VkPipeline draw_variant(MlrMTLRenderCommandEncoder* enc, MlrMTLRenderPipelineState* pso, DrawVariant variant) {
    if (enc->active_render_pass == VK_NULL_HANDLE) return VK_NULL_HANDLE;
    const bool clamp = g_static_depth_clamp && enc->raster.depth_clip_mode == 1 && g_depth_clamp_allowed.load(std::memory_order_relaxed);
    constexpr VkPrimitiveTopology topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    const RtSignature& sig = enc->sig_for(pso);
    PsoVariant* v = find_pso_variant(pso, sig, false, clamp, topo, variant);
    if (!v) v = add_pso_variant(pso, sig, false, clamp, topo, /*background=*/true, variant);
    return v->slot.pending() ? VK_NULL_HANDLE : v->slot.value;
}

VkPipeline resolve_pso_pipeline(MlrMTLRenderCommandEncoder* enc, MlrMTLRenderPipelineState* pso) {
    if (!pso || pso->mesh) return VK_NULL_HANDLE;  // a mesh pipeline is bound by its own draws
    if (pso->fetch && (!enc->active_sig.fetch || enc->fetch_set == VK_NULL_HANDLE)) {
        // A framebuffer-fetch pipeline in a pass without input attachments (begun before the first such pipeline
        // existed, or a colour texture without input attachment usage) or without its input attachment set: no valid
        // pipeline for it, its draws in this pass are dropped.
        static std::atomic<uint32_t> s_warn{0};
        if (s_warn.fetch_add(1, std::memory_order_relaxed) < 8) {
            MLR_LOGW(kTag, "Framebuffer fetch PSO fs=%s in a pass without input attachments (%s): its draws in this "
                     "pass are dropped", fn_name_or(pso->fragment_fn, "none"),
                     enc->active_sig.fetch ? "no input attachment set" : "not a fetch pass");
        }
        return VK_NULL_HANDLE;
    }
    // Static depth clamp: the encoder's setDepthClipMode: picks the pipeline (enc_bind_pso_pipeline runs again when it
    // changes). Drivers with the dynamic state never get here with clamp set.
    const bool clamp = g_static_depth_clamp && enc->raster.depth_clip_mode == 1 && pso->rasterization_enabled &&
                       g_depth_clamp_allowed.load(std::memory_order_relaxed);
    if (enc->is_swapchain_pass) {
        note_swapchain_pso(pso);
        MlrMTLFunction* fs = valid_fn(pso->fragment_fn);
        if (g_debug_opts.swap_fullscreen_debug_vs && fs && fs->is_fallback) {
            uint64_t n = g_swap_debug_vs_overrides.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 3) {
                MLR_LOGI(kTag, "DEBUG swap override #%llu: pso=%p fs=%s is FALLBACK -> fullscreen debug VS "
                         "(expect magenta screen if present path works)",
                         static_cast<unsigned long long>(n), static_cast<void*>(pso), fn_name_or(fs, "?"));
            }
            return resolve_pso_variant(enc, pso, true, clamp);
        }
    }
    if (clamp) return resolve_pso_variant(enc, pso, false, true);
    if (enc->active_render_pass == VK_NULL_HANDLE || enc->sig_for(pso) == pso->sig) {
        return render_pso_main_pipeline(enc, pso, draw_waits_because(enc, pso));
    }
    return resolve_pso_variant(enc, pso, false, false);
}

void enc_bind_pso_pipeline(MlrMTLRenderCommandEncoder* enc, MlrMTLRenderPipelineState* pso);
void vis_draw_left_out(MlrMTLRenderCommandEncoder* enc);  // metal_runtime_rec_draw_dispatch.inl

// A draw is left out because its pipeline is still being built.
void leave_out_draw(MlrMTLRenderCommandEncoder* enc, const MlrMTLRenderPipelineState* pso) {
    note_skipped_draw(pso);
    vis_draw_left_out(enc);
}

// The pipeline a draw uses when the encoder has none bound: the PSO's main pipeline, except for a framebuffer fetch
// PSO (resolve_pso_pipeline refused it for this pass: no input attachments or no set), whose draws are dropped.
// An encoder whose pipeline was still being built when it was set (pso_pending) asks again: ready now = it is bound by
// this draw; not ready = this draw is left out, or put off (pso_slot, draw_pipeline).
// What is returned is the encoder's pipeline from here on. Up to 0.5.82 the main pipeline was returned without being bound
// by anyone but an indirect command buffer: the draw ran with the pipeline of the draw before it, or with none.
VkPipeline draw_fallback_pipeline(MlrMTLRenderCommandEncoder* enc, MlrMTLRenderPipelineState* pso) {
    if (!pso) return VK_NULL_HANDLE;
    if (enc->pso_pending) {
        enc_bind_pso_pipeline(enc, pso);
        if (enc->bound_pipeline != VK_NULL_HANDLE) return enc->bound_pipeline;
        if (enc->pso_pending) {
            if (!enc->pso_slot) leave_out_draw(enc, pso);
            return VK_NULL_HANDLE;
        }
    }
    if (pso->fetch || pso->mesh) return VK_NULL_HANDLE;
    // Made for other attachment formats than this pass has: not valid in it.
    if (enc->active_render_pass != VK_NULL_HANDLE && !(enc->sig_for(pso) == pso->sig)) return VK_NULL_HANDLE;
    const VkPipeline p = render_pso_main_pipeline(enc, pso, DrawWait::kNoVariant);
    if (p != VK_NULL_HANDLE) {
        enc->bound_pipeline = p;
        enc->vb_pipe_rebound = true;
        enc->pipe_pending = true;
    }
    return p;
}

// Points and lines are drawn with a variant of the encoder's pipeline (Vulkan's dynamic topology stays inside the class a
// pipeline was made for; until 0.3.8 such draws were dropped). `out`: that variant, for apply_raster_state_locked; null =
// the draw takes the encoder's own pipeline. False = the draw is left out. Called before the recording lock is taken: a
// variant that is not there yet is waited for or built here. A vertex shader that writes no [[point_size]] leaves the size
// of its points to the driver. Triangles that can write their occlusion slot themselves have a variant too (vis_mark).
bool class_pipeline(MlrMTLRenderCommandEncoder* enc, uint64_t prim, bool no_raster, VkPipeline& out) {
    out = VK_NULL_HANDLE;
    MlrMTLRenderPipelineState* pso = enc->active_pso;
    if (pso && pso->mesh) return false;  // drawPrimitives with a mesh pipeline draws nothing
    if (enc->vis_how != 0 && !no_raster && prim > 2) out = vis_mark::pipeline_for(enc);
    if (no_raster || prim > 2 || !pso) return true;
    const bool clamp = g_static_depth_clamp && enc->raster.depth_clip_mode == 1 &&
                       g_depth_clamp_allowed.load(std::memory_order_relaxed);
    t_gfx_pending = {};
    const bool waits = std::exchange(enc->draws_wait, true);  // too late to put the draw off
    if (!pso->tess) out = resolve_pso_variant(enc, pso, false, clamp, primitive_topology(prim));
    enc->draws_wait = waits;
    if (out != VK_NULL_HANDLE) return true;
    if (t_gfx_pending.missing) {
        leave_out_draw(enc, pso);
        return false;
    }
    static std::atomic<uint64_t> s_failed{0};
    const uint64_t n = s_failed.fetch_add(1, std::memory_order_relaxed) + 1;
    if ((n & (n - 1)) == 0) {
        MLR_LOGW(kTag, "draw with MTLPrimitiveType %llu skipped: its pipeline could not be made (%llu so far, vs=%s)",
                 static_cast<unsigned long long>(prim), static_cast<unsigned long long>(n), fn_tag(pso->vertex_fn));
    }
    return false;
}

// MTLLoadAction (0 DontCare, 1 Load, 2 Clear) / MTLStoreAction (0 DontCare, else stored) for depth/stencil.
VkAttachmentLoadOp ds_load_op(uint64_t la) {
    return la == 2 ? VK_ATTACHMENT_LOAD_OP_CLEAR : (la == 0 ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_LOAD);
}
VkAttachmentStoreOp ds_store_op(uint64_t sa) {
    return sa == 0 ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE;
}
// set{Color,Depth,Stencil}StoreAction: on a render encoder or a parallel render encoder. The pass was begun with the
// store actions of its descriptor (MTLStoreActionUnknown is stored), and a VkRenderPass fixes storeOp at
// vkCmdBeginRenderPass, so the later value cannot change it. The attachment is stored, which is never wrong; the
// calls are named here instead of vanishing (they were empty methods until 0.1.120), so the log shows whether the
// game relies on them. A resolve action (2 / 3) of a colour attachment is carried out when the pass ends
// (msaa_resolve::, "MSAA resolve" lines).
void note_late_store_action(const char* aspect, uint64_t action, uint64_t index) {
    // Counted by aspect and by what the game asked (g_stat_late_store): Valheim's log of 2026-12-13 had about 62 of
    // these calls a frame (Unity begins every pass with MTLStoreActionUnknown and names the action at the end), and
    // only one in thousands is written out below, so the share that asks to drop the attachment was not known.
    const int a = aspect[0] == 'c' ? 0 : (aspect[0] == 'd' ? 1 : 2);
    g_stat_late_store[a][action == 0 ? 0 : 1].fetch_add(1, std::memory_order_relaxed);
    static std::atomic<uint64_t> s_calls{0};
    const uint64_t n = s_calls.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 8 || (n & (n - 1)) == 0) {
        MLR_LOGW(kTag, "Render encoder: %s store action %llu (attachment index %llu) set after the pass began: the "
                 "attachment is stored either way, a resolve is done at the end of the pass (call %llu, frame %llu)",
                 aspect, static_cast<unsigned long long>(action), static_cast<unsigned long long>(index),
                 static_cast<unsigned long long>(n),
                 static_cast<unsigned long long>(g_present_count.load(std::memory_order_relaxed)));
    }
}
