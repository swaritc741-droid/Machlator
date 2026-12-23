// Part of metal_runtime.cpp: the part of Metal 4 a program can draw with. Included there after setup_register: it is not a
// translation unit of its own.
//
// Written for dmhost, the program inside the apps packed by nxnative (engines/nxnative): its graphics know no other way,
// and without MTLGPUFamilyMetal4 it stops at its first texture ("has no Metal 4, which the NVN layer needs", log of
// 2026-12-22 131300). Off for every other program (offer_metal4): a game that finds Metal 4 may choose it over the
// Metal it runs well with here, and this is not all of it. Not there: MTL4Compiler (the program then builds its
// pipelines through the MTLDevice), mesh draws, colour attachment maps, depth bounds, vertex amplification, sparse
// textures, tensors, timestamps (a counter heap exists and holds zeros).
//
// Every object works through the runtime's Metal 3 one:
//  - MTL4CommandBuffer: begin takes a classic command buffer, commit hands it over. It is used again after that.
//  - MTL4RenderCommandEncoder: the classic encoder under a class of its own. The argument tables it names are written into
//    its stage arguments at every draw (metal4_tables.hpp), index buffers are found by their address.
//  - MTL4ComputeCommandEncoder: the classic compute encoder, which also has the blit encoder's copies.
//  - MTL4CommandQueue: commits in order. An event gets its value when what was committed before is finished
//    (signal_after_submitted); a wait goes with the next commit or signal (one Vulkan queue runs everything in the order of
//    the commits).
//  - Residency sets and command allocators only keep count: memory is always resident here.
namespace mtl4 {

using objc::IMP;
using objc::SEL;
using devextra::send;

std::atomic<bool> g_on{false};
objc::ObjcClass* g_cls_cb = nullptr;
objc::ObjcClass* g_cls_queue4 = nullptr;
objc::ObjcClass* g_cls_alloc = nullptr;
objc::ObjcClass* g_cls_table = nullptr;
objc::ObjcClass* g_cls_set = nullptr;
objc::ObjcClass* g_cls_heap = nullptr;
objc::ObjcClass* g_cls_feedback = nullptr;
objc::ObjcClass* g_cls_renc = nullptr;
objc::ObjcClass* g_cls_cenc = nullptr;

// Once per `key`: something the program asked for and does not get.
void missing(const char* key, const char* what) {
    if (log_first_time((std::string("mtl4.") + key).c_str())) MLR_LOGW(kTag, "Metal 4: %s (logged once)", what);
}
void release(void* o) {
    if (o) objc::release_object(static_cast<objc::ObjcObject*>(o));
}

// --- Buffers by address ------------------------------------------------------------------------------------------------
// +1; null when no live buffer holds the address. `off`: where in the buffer it lies.
MlrMTLBuffer* buffer_at_address(uint64_t addr, uint64_t len, uint64_t& off) {
    if (addr == 0) return nullptr;
    std::lock_guard lock(g_buf_range_mtx);
    const auto it = range_holding(g_buf_ranges, addr, len);
    if (it == g_buf_ranges.end() || !it->second.obj) return nullptr;
    auto* b = static_cast<MlrMTLBuffer*>(it->second.obj);
    if (!objc::try_retain_object(b)) return nullptr;  // its last release has begun
    off = addr - it->first;
    return b;
}
struct HeldBuffer : HeldAt<MlrMTLBuffer, &release> {
    HeldBuffer(uint64_t addr, uint64_t len, const char* what)
        : HeldAt([&](uint64_t& at) { return buffer_at_address(addr, len, at); }) {
        if (buf) return;
        static std::atomic<uint32_t> s_warn{0};
        if (s_warn.fetch_add(1, std::memory_order_relaxed) < 8) {
            MLR_LOGW(kTag, "Metal 4: no buffer holds the %s at 0x%llx (%llu bytes): the command is left out", what,
                     static_cast<unsigned long long>(addr), static_cast<unsigned long long>(len));
        }
    }
};

// The Vulkan buffer behind an address of an argument table, looked up again only when the address left it or a buffer was
// made or freed since.
struct Place {
    VkBuffer buf = VK_NULL_HANDLE;
    uint64_t base = 0, size = 0;
    uint64_t gen = 0;
    bool find(uint64_t addr) {
        const uint64_t now = g_buf_range_gen.load(std::memory_order_acquire);
        if (gen == now && addr >= base && addr - base < size) return buf != VK_NULL_HANDLE;
        *this = {};
        if (addr == 0) return false;
        std::lock_guard lock(g_buf_range_mtx);
        const auto it = range_holding(g_buf_ranges, addr, 1);
        if (it == g_buf_ranges.end() || !it->second.vkb) return false;
        buf = it->second.vkb->buffer;
        base = it->first;
        size = it->second.size;
        gen = now;
        return buf != VK_NULL_HANDLE;
    }
};

// --- MTL4ArgumentTable -------------------------------------------------------------------------------------------------
struct ArgumentTable : objc::ObjcObject {
    TableState st;
    Place place[kTableBuffers];
};
static_assert(kTableTextures == kMaxStageTextures);

void fill_ubo_slots(ArgumentTable* t, UboSlot* slots) {
    if (!ubo_cbuffers()) return;
    for (uint32_t i = 0; i < std::min<uint32_t>(t->st.buffers, kPcInlineBufs); ++i) {
        Place& p = t->place[i];
        slots[i] = p.find(t->st.addr[i]) ? UboSlot{p.buf, p.base, p.size} : UboSlot{};
    }
}
void note_high_textures(const TableState& t) {
    for (uint32_t i = 64; i < t.textures; ++i) note_high_texture(i, t.tex[i]);
}

// --- MTL4RenderCommandEncoder ------------------------------------------------------------------------------------------
void before_draw(MlrMTLRenderCommandEncoder* enc) {
    for (int s = 0; s < 2; ++s) {
        auto* t = static_cast<ArgumentTable*>(enc->m4_table[s]);
        if (!t) continue;
        const bool vertex = s == 0;
        if (enc->m4_version[s] != t->st.version) {
            enc->m4_version[s] = t->st.version;
            if (copy_table(t->st, vertex ? enc->vs_args : enc->fs_args, kPcInlineBufs)) {
                (vertex ? enc->vs_args_dirty : enc->fs_args_dirty) = true;
            }
            note_high_textures(t->st);
        }
        fill_ubo_slots(t, vertex ? enc->vs_ubo : enc->fs_ubo);
        if (!vertex || !enc->active_pso || !enc->active_pso->vertex_input) continue;
        for (const auto& b : enc->active_pso->vertex_input->bindings) {
            if (b.binding >= t->st.buffers) continue;
            Place& p = t->place[b.binding];
            const uint64_t addr = t->st.addr[b.binding];
            const bool found = p.find(addr);
            enc->vb_buf[b.binding] = found ? p.buf : VK_NULL_HANDLE;
            enc->vb_off[b.binding] = found ? addr - p.base : 0;
            enc->vb_end[b.binding] = found ? p.size : 0;
            enc->vb_base_off[b.binding] = 0;
            enc->vb_stride[b.binding] = t->st.stride[b.binding];
        }
    }
}
uint64_t index_bytes(uint64_t count, uint64_t type) { return count * (type == 0 ? 2 : 4); }

void renc_draw(MlrMTLRenderCommandEncoder* enc, SEL, uint64_t prim, uint64_t start, uint64_t count) {
    before_draw(enc);
    enc_draw_primitives_impl(enc, prim, start, count, 1, 0);
}
void renc_draw_inst(MlrMTLRenderCommandEncoder* enc, SEL, uint64_t prim, uint64_t start, uint64_t count, uint64_t inst) {
    before_draw(enc);
    enc_draw_primitives_impl(enc, prim, start, count, inst, 0);
}
void renc_draw_base(MlrMTLRenderCommandEncoder* enc, SEL, uint64_t prim, uint64_t start, uint64_t count, uint64_t inst,
                    uint64_t base) {
    before_draw(enc);
    enc_draw_primitives_impl(enc, prim, start, count, inst, base);
}
void renc_draw_indirect(MlrMTLRenderCommandEncoder* enc, SEL, uint64_t prim, uint64_t args) {
    const HeldBuffer a(args, 16, "arguments of an indirect draw");
    if (!a.buf) return;
    before_draw(enc);
    enc_draw_indirect(enc, prim, a.buf, a.off);
}
void draw_indexed(MlrMTLRenderCommandEncoder* enc, uint64_t prim, uint64_t count, uint64_t type, uint64_t addr, uint64_t len,
                  uint64_t inst, int64_t base_vertex, uint64_t base_inst) {
    if (count == 0 || inst == 0) return;
    const HeldBuffer ib(addr, std::min(len, index_bytes(count, type)), "index buffer");
    if (!ib.buf) return;
    before_draw(enc);
    enc_draw_indexed_impl(enc, prim, count, type, ib.buf, ib.off, inst, base_vertex, base_inst);
}
void renc_indexed(MlrMTLRenderCommandEncoder* enc, SEL, uint64_t prim, uint64_t count, uint64_t type, uint64_t addr,
                  uint64_t len) {
    draw_indexed(enc, prim, count, type, addr, len, 1, 0, 0);
}
void renc_indexed_inst(MlrMTLRenderCommandEncoder* enc, SEL, uint64_t prim, uint64_t count, uint64_t type, uint64_t addr,
                       uint64_t len, uint64_t inst) {
    draw_indexed(enc, prim, count, type, addr, len, inst, 0, 0);
}
void renc_indexed_base(MlrMTLRenderCommandEncoder* enc, SEL, uint64_t prim, uint64_t count, uint64_t type, uint64_t addr,
                       uint64_t len, uint64_t inst, int64_t base_vertex, uint64_t base_inst) {
    draw_indexed(enc, prim, count, type, addr, len, inst, base_vertex, base_inst);
}
void renc_indexed_indirect(MlrMTLRenderCommandEncoder* enc, SEL, uint64_t prim, uint64_t type, uint64_t addr, uint64_t len,
                           uint64_t args) {
    const HeldBuffer ib(addr, len, "index buffer"), a(args, 20, "arguments of an indirect draw");
    if (!ib.buf || !a.buf) return;
    before_draw(enc);
    enc_draw_indexed_indirect(enc, prim, type, ib.buf, ib.off, a.buf, a.off);
}
void renc_set_table(MlrMTLRenderCommandEncoder* enc, SEL, ArgumentTable* t, uint64_t stages) {
    if (!enc) return;
    for (int s = 0; s < 2; ++s) {  // MTLRenderStageVertex 1, Fragment 2
        if (!(stages & (1ull << s)) || enc->m4_table[s] == t) continue;
        enc->m4_table[s] = t;
        enc->m4_version[s] = 0;
    }
}

// Draws whose vertex shader writes after or before other draws of the same pass. MTLStages: vertex 1, object 4, mesh 8.
void renc_order_draws(MlrMTLRenderCommandEncoder* enc, SEL, uint64_t after, uint64_t, uint64_t) {
    if (!enc || !enc->rec || !enc->in_render_pass || enc->rec->cmd == VK_NULL_HANDLE) return;  // no draw before it
    if (!(after & 1)) {
        missing("order", "a barrier inside a pass after another stage than the vertex stage: left out");
        return;
    }
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = kOrderSelfDep.srcAccessMask;
    mb.dstAccessMask = kOrderSelfDep.dstAccessMask;
    RecGuard rg(enc->rec);
    vkCmdPipelineBarrier(enc->rec->cmd, kOrderSelfDep.srcStageMask, kOrderSelfDep.dstStageMask, 0, 1, &mb, 0, nullptr, 0, nullptr);
}

void register_render_encoder() {
    g_cls_renc = objc::register_class("MlrMTL4RenderCommandEncoder", g_cls_render_enc, sizeof(MlrMTLRenderCommandEncoder));
    const auto on = [](const char* sel, auto fn) { objc::register_method(g_cls_renc, sel, reinterpret_cast<IMP>(fn)); };
    on("setArgumentTable:atStages:", &renc_set_table);
    on("drawPrimitives:vertexStart:vertexCount:", &renc_draw);
    on("drawPrimitives:vertexStart:vertexCount:instanceCount:", &renc_draw_inst);
    on("drawPrimitives:vertexStart:vertexCount:instanceCount:baseInstance:", &renc_draw_base);
    on("drawPrimitives:indirectBuffer:", &renc_draw_indirect);
    on("drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferLength:", &renc_indexed);
    on("drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferLength:instanceCount:", &renc_indexed_inst);
    on("drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferLength:instanceCount:baseVertex:baseInstance:",
       &renc_indexed_base);
    on("drawIndexedPrimitives:indexType:indexBuffer:indexBufferLength:indirectBuffer:", &renc_indexed_indirect);
    // Between passes the runtime orders everything itself; inside one, what a program asks for (kOrderSelfDep).
    for (const char* sel : {"barrierAfterQueueStages:beforeStages:visibilityOptions:",
                            "barrierAfterStages:beforeQueueStages:visibilityOptions:"}) {
        on(sel, +[](void*, SEL, uint64_t, uint64_t, uint64_t) {});
    }
    on("barrierAfterEncoderStages:beforeEncoderStages:visibilityOptions:", &renc_order_draws);
    on("updateFence:afterEncoderStages:", +[](void*, SEL, void*, uint64_t) {});
    on("waitForFence:beforeEncoderStages:", +[](void*, SEL, void*, uint64_t) {});
    on("writeTimestampWithGranularity:afterStage:intoHeap:atIndex:", +[](void*, SEL, int64_t, uint64_t, void*, uint64_t) {});
    on("setDepthTestMinBound:maxBound:", +[](void*, SEL, float lo, float hi) {
        if (lo > 0.0f || hi < 1.0f) missing("bounds", "a draw with a depth bounds test: the test is left out");
    });
    // struct { uint32_t viewport, target; } per view: one view with a layer of its own is how a program draws into another
    // layer of the pass.
    on("setVertexAmplificationCount:viewMappings:", +[](void*, SEL, uint64_t n, const uint32_t* views) {
        if (n > 1) missing("amplify", "vertex amplification: only the first view is drawn");
        else if (n == 1 && views && (views[0] || views[1])) missing("layer", "a draw into another layer by a view mapping: goes to the pass's first");
    });
    on("setColorAttachmentMap:", +[](void*, SEL, void* map) {
        if (map) missing("map", "a colour attachment map: the shader's outputs go to the attachments of their own numbers");
    });
    on("drawMeshThreadgroups:threadsPerObjectThreadgroup:threadsPerMeshThreadgroup:",
       +[](void*, SEL, MTLSize, MTLSize, MTLSize) { missing("mesh", "a draw with a mesh shader: left out"); });
    on("drawMeshThreadgroupsWithIndirectBuffer:threadsPerObjectThreadgroup:threadsPerMeshThreadgroup:",
       +[](void*, SEL, uint64_t, MTLSize, MTLSize) { missing("mesh", "a draw with a mesh shader: left out"); });
}

// --- MTL4ComputeCommandEncoder -----------------------------------------------------------------------------------------
using IndirectDispatch = void (*)(MlrMTLComputeCommandEncoder*, SEL, MlrMTLBuffer*, uint64_t, MTLSize);
IndirectDispatch g_indirect_dispatch = nullptr;

void before_dispatch(MlrMTLComputeCommandEncoder* enc) {
    MlrMTLCommandBuffer* cb = enc->cmd_buf;
    if (cb && (cb->xfer_pending || cb->readback_open())) {  // copies of this encoder; a classic compute encoder never has any
        RecGuard rg(cb);
        flush_compute_writes_locked(cb);
        enc->barrier_due = true;
    }
    auto* t = static_cast<ArgumentTable*>(enc->m4_table);
    if (!t) return;
    if (enc->m4_version != t->st.version) {
        enc->m4_version = t->st.version;
        if (copy_table(t->st, enc->cs_args, kPcInlineBufs)) enc->cs_args_dirty = true;
        note_high_textures(t->st);
    }
    fill_ubo_slots(t, enc->cs_ubo);
}

void register_compute_encoder() {
    g_cls_cenc = objc::register_class("MlrMTL4ComputeCommandEncoder", g_cls_compute_enc, sizeof(MlrMTLComputeCommandEncoder));
    const auto on = [](const char* sel, auto fn) { objc::register_method(g_cls_cenc, sel, reinterpret_cast<IMP>(fn)); };
    // The blit encoder's copies, fills and mipmaps: they use nothing of their object but the command buffer, which lies at
    // the same place in both.
    if (objc::ObjcClass* blit = objc::lookup_class("MlrMTLBlitCommandEncoder")) {
        for (const auto& [name, imp] : blit->methods) {
            if (name == "endEncoding" || name == "setLabel:" || name.find("ebug") != std::string::npos) continue;
            objc::register_method(g_cls_cenc, name.c_str(), imp);
        }
    }
    if (const auto it = g_cls_compute_enc->methods.find(
            std::string_view("dispatchThreadgroupsWithIndirectBuffer:indirectBufferOffset:threadsPerThreadgroup:"));
        it != g_cls_compute_enc->methods.end()) {
        g_indirect_dispatch = reinterpret_cast<IndirectDispatch>(it->second);
    }
    on("setArgumentTable:", +[](MlrMTLComputeCommandEncoder* enc, SEL, ArgumentTable* t) {
        if (!enc || enc->m4_table == t) return;
        enc->m4_table = t;
        enc->m4_version = 0;
    });
    on("dispatchThreadgroups:threadsPerThreadgroup:", +[](MlrMTLComputeCommandEncoder* enc, SEL s, MTLSize groups, MTLSize tg) {
        before_dispatch(enc);
        cenc_dispatch(enc, s, groups, tg);
    });
    on("dispatchThreads:threadsPerThreadgroup:", +[](MlrMTLComputeCommandEncoder* enc, SEL s, MTLSize threads, MTLSize tg) {
        before_dispatch(enc);
        cenc_dispatch_threads(enc, s, threads, tg);
    });
    on("dispatchThreadgroupsWithIndirectBuffer:threadsPerThreadgroup:",
       +[](MlrMTLComputeCommandEncoder* enc, SEL s, uint64_t args, MTLSize tg) {
           const HeldBuffer a(args, 12, "arguments of an indirect dispatch");
           if (!a.buf || !g_indirect_dispatch) return;
           before_dispatch(enc);
           g_indirect_dispatch(enc, s, a.buf, a.off, tg);
       });
    on("dispatchThreadsWithIndirectBuffer:", +[](void*, SEL, uint64_t) {
        missing("threads", "dispatchThreadsWithIndirectBuffer: the dispatch is left out");
    });
    for (const char* sel : {"barrierAfterQueueStages:beforeStages:visibilityOptions:",
                            "barrierAfterStages:beforeQueueStages:visibilityOptions:",
                            "barrierAfterEncoderStages:beforeEncoderStages:visibilityOptions:"}) {
        on(sel, +[](MlrMTLComputeCommandEncoder* enc, SEL, uint64_t, uint64_t, uint64_t) { if (enc) enc->barrier_due = true; });
    }
    on("updateFence:afterEncoderStages:", +[](void*, SEL, void*, uint64_t) {});
    on("waitForFence:beforeEncoderStages:", +[](MlrMTLComputeCommandEncoder* enc, SEL, void*, uint64_t) { if (enc) enc->barrier_due = true; });
    on("writeTimestampWithGranularity:intoHeap:atIndex:", +[](void*, SEL, int64_t, void*, uint64_t) {});
    // The classic encoder's end orders the dispatches; a run of texture uploads ends as at the end of a blit encoder.
    on("endEncoding", +[](MlrMTLComputeCommandEncoder* enc, SEL s) {
        if (!enc || !enc->cmd_buf) return;
        {
            RecGuard rg(enc->cmd_buf);
            upload_run_close_locked(enc->cmd_buf);
        }
        cenc_end_encoding(enc, s);
    });
}

// --- MTL4CommandBuffer -------------------------------------------------------------------------------------------------
struct CommandBuffer : objc::ObjcObject {
    MlrMTLCommandBuffer* cb = nullptr;  // +1 from begin to commit
    void drop() {
        release(cb);  // what was recorded and never committed goes with it
        cb = nullptr;
    }
    ~CommandBuffer() { drop(); }
};
MlrMTLCommandBuffer* new_classic(MlrMTLCommandQueue* q) {  // +1
    objc::AutoreleasePoolScope pool;
    auto* cb = static_cast<MlrMTLCommandBuffer*>(queue_command_buffer(q, nullptr));
    if (cb) objc::retain_object(cb);
    return cb;
}
MlrMTLCommandQueue* classic_queue() {
    static auto* q = static_cast<MlrMTLCommandQueue*>(objc::alloc_object(g_cls_queue, sizeof(MlrMTLCommandQueue)));
    return q;
}
void cb_begin(CommandBuffer* c, SEL, void*) {
    if (!c) return;
    c->drop();
    c->cb = new_classic(classic_queue());
}
void* cb_render(CommandBuffer* c, SEL s, MlrMTLRenderPassDescriptor* rpd) {
    if (!c || !c->cb) {
        missing("unbegun", "an encoder was asked of a command buffer that was not begun: nil");
        return nullptr;
    }
    auto* enc = static_cast<MlrMTLRenderCommandEncoder*>(cb_render_encoder(c->cb, s, rpd));
    if (enc) enc->isa = g_cls_renc;
    return enc;
}
void* cb_compute(CommandBuffer* c, SEL) {
    if (!c || !c->cb) {
        missing("unbegun", "an encoder was asked of a command buffer that was not begun: nil");
        return nullptr;
    }
    // Metal 4 orders dispatches only where the program puts a barrier.
    auto* enc = static_cast<MlrMTLComputeCommandEncoder*>(make_compute_encoder(c->cb, 1));
    if (enc) enc->isa = g_cls_cenc;
    return enc;
}
void register_command_buffer(objc::ObjcClass* nsobj) {
    g_cls_cb = objc::register_class("MlrMTL4CommandBuffer", nsobj, sizeof(CommandBuffer));
    const auto on = [](const char* sel, auto fn) { objc::register_method(g_cls_cb, sel, reinterpret_cast<IMP>(fn)); };
    on("beginCommandBufferWithAllocator:", &cb_begin);
    on("beginCommandBufferWithAllocator:options:", +[](CommandBuffer* c, SEL s, void* a, void*) { cb_begin(c, s, a); });
    on("endCommandBuffer", +[](CommandBuffer*, SEL) {});
    on("renderCommandEncoderWithDescriptor:", &cb_render);
    on("renderCommandEncoderWithDescriptor:options:",
       +[](CommandBuffer* c, SEL s, MlrMTLRenderPassDescriptor* d, uint64_t) -> void* { return cb_render(c, s, d); });
    on("computeCommandEncoder", &cb_compute);
    on("useResidencySet:", +[](void*, SEL, void*) {});
    on("useResidencySets:count:", +[](void*, SEL, const void*, uint64_t) {});
    on("writeTimestampIntoHeap:atIndex:", +[](void*, SEL, void*, uint64_t) {});
    on("device", +[](void*, SEL) -> void* { return g_default_device; });
    on("setLabel:", &objc::unkept_arg_method);
    on("label", +[](void*, SEL) -> void* { return nullptr; });
    on("pushDebugGroup:", &objc::unkept_arg_method);
    on("popDebugGroup", +[](void*, SEL) {});
}

// --- MTL4CommitOptions, MTL4CommitFeedback -----------------------------------------------------------------------------
struct CommitOptions : objc::ObjcObject {
    std::vector<void*>* blocks = nullptr;  // copies of the handlers: void (^)(id<MTL4CommitFeedback>)
};
void options_gone(objc::ObjcObject* o) {
    auto* c = static_cast<CommitOptions*>(o);
    if (!c->blocks) return;
    for (void* b : *c->blocks) darwin_Block_release(b);
    delete c->blocks;
    c->blocks = nullptr;
}
struct Feedback : objc::ObjcObject {
    double start = 0, end = 0;
    void* error = nullptr;  // +1
    ~Feedback() { release(error); }
};
// One commit's handlers, from the commit to the call.
struct FeedbackCall {
    std::vector<void*> blocks;
    MlrMTLCommandBuffer* first = nullptr;  // +1: the start of the GPU's work is its start
    Feedback* feedback = nullptr;          // +1
};
void run_feedback(void* raw) {
    auto* f = static_cast<FeedbackCall*>(raw);
    {
        objc::AutoreleasePoolScope pool;
        for (void* b : f->blocks) {
            struct Literal {
                void* isa;
                int32_t flags, reserved;
                void* invoke;
            };
            reinterpret_cast<void (*)(void*, void*)>(static_cast<Literal*>(b)->invoke)(b, f->feedback);
            darwin_Block_release(b);
        }
        release(f->feedback);
    }
    delete f;
}
// The completed handler of the commit's last command buffer, a block made here.
struct DoneDescriptor {
    uint64_t reserved, size;
};
struct DoneBlock {
    void* isa;
    int32_t flags, reserved;
    void (*invoke)(DoneBlock*, MlrMTLCommandBuffer*);
    const DoneDescriptor* descriptor;
    FeedbackCall* call;
    void* queue;  // the feedback queue, null: on this thread
};
void commit_done(DoneBlock* b, MlrMTLCommandBuffer* last) {
    FeedbackCall* c = b->call;
    auto* fb = objc::make_object<Feedback>(g_cls_feedback);
    fb->start = cb_gpu_start_time(c->first, nullptr);
    fb->end = cb_gpu_end_time(last, nullptr);
    if (last && last->status.load(std::memory_order_acquire) == 5) {
        fb->error = make_ns_error("MTL4CommandQueueErrorDomain", 6 /* MTL4CommandQueueErrorInternal */,
                                  "The GPU did not finish the command buffer");
        if (fb->error) objc::retain_object(static_cast<objc::ObjcObject*>(fb->error));
    }
    c->feedback = fb;
    release(c->first);
    c->first = nullptr;
    if (b->queue) {
        darwin_dispatch_async_f(b->queue, c, &run_feedback);
    } else {
        run_feedback(c);
    }
}

// --- MTL4CommandQueue --------------------------------------------------------------------------------------------------
using EventCall = void (*)(MlrMTLCommandBuffer*, SEL, void*, uint64_t);
EventCall g_signal = nullptr, g_wait = nullptr;  // -[MTLCommandBuffer encodeSignalEvent:value:] / encodeWaitForEvent:

struct Queue : objc::ObjcObject {
    void* feedback_queue = nullptr;
    std::mutex mtx;
    std::vector<std::pair<void*, uint64_t>> waits;  // events (+1) the next commit waits for
    ~Queue() {
        for (auto& w : waits) release(w.first);
    }
};
// What the queue was told to wait for goes in front of `cb`.
void take_waits(Queue* q, MlrMTLCommandBuffer* cb) {
    std::vector<std::pair<void*, uint64_t>> waits;
    {
        std::lock_guard lock(q->mtx);
        waits.swap(q->waits);
    }
    for (auto& [ev, value] : waits) {
        if (g_wait) g_wait(cb, nullptr, ev, value);  // keeps the event itself
        release(ev);
    }
}
void queue_commit(Queue* q, SEL, CommandBuffer* const* list, uint64_t count, CommitOptions* opts) {
    if (!q) return;
    objc::AutoreleasePoolScope pool;
    std::vector<MlrMTLCommandBuffer*> cbs;
    for (uint64_t i = 0; list && i < count; ++i) {
        CommandBuffer* c = list[i];
        if (!c || !c->cb) continue;
        cbs.push_back(c->cb);  // the reference goes along
        c->cb = nullptr;
    }
    const bool told = opts && opts->blocks && !opts->blocks->empty();
    if (cbs.empty()) {
        if (!told) return;
        if (MlrMTLCommandBuffer* cb = new_classic(classic_queue())) cbs.push_back(cb);
        if (cbs.empty()) return;
    }
    take_waits(q, cbs.front());
    if (told) {
        auto* call = new FeedbackCall;
        for (void* b : *opts->blocks) call->blocks.push_back(darwin_Block_copy(b));
        call->first = cbs.front();
        objc::retain_object(call->first);
        static const DoneDescriptor s_desc{0, sizeof(DoneBlock)};
        DoneBlock block{nullptr, 0, 0, &commit_done, &s_desc, call, q->feedback_queue};
        cb_add_completed_handler(cbs.back(), nullptr, &block);  // copies it
    }
    for (MlrMTLCommandBuffer* cb : cbs) {
        cb_commit(cb, nullptr);
        release(cb);
    }
    static std::atomic<bool> s_first{false};
    if (!s_first.exchange(true)) MLR_LOGI(kTag, "Metal 4: first commit (%zu command buffers)", cbs.size());
}
void queue_signal(Queue* q, SEL, void* event, uint64_t value) {
    if (!q || !event || !g_signal) return;
    bool waits;
    {
        std::lock_guard lock(q->mtx);
        waits = !q->waits.empty();
    }
    // Nothing to wait for first: the value follows what was committed, without an empty command buffer to carry it. Mario
    // Kart 8 signals after each part of a frame: 5 to 6 of its 13 submissions a frame were empty (log 184538).
    if (!waits && g_signal_after_submitted && g_signal_after_submitted(event, value)) return;
    objc::AutoreleasePoolScope pool;
    if (MlrMTLCommandBuffer* cb = new_classic(classic_queue())) {
        take_waits(q, cb);
        g_signal(cb, nullptr, event, value);
        cb_commit(cb, nullptr);
        release(cb);
    }
}
void queue_wait(Queue* q, SEL, void* event, uint64_t value) {
    if (!q || !event) return;
    objc::retain_object(static_cast<objc::ObjcObject*>(event));
    std::lock_guard lock(q->mtx);
    q->waits.emplace_back(event, value);
}
void register_queue(objc::ObjcClass* nsobj) {
    const auto imp = [](const char* sel) -> EventCall {
        const auto it = g_cls_cmd_buf->methods.find(std::string_view(sel));
        return it == g_cls_cmd_buf->methods.end() ? nullptr : reinterpret_cast<EventCall>(it->second);
    };
    g_signal = imp("encodeSignalEvent:value:");
    g_wait = imp("encodeWaitForEvent:value:");
    g_cls_queue4 = objc::register_class("MlrMTL4CommandQueue", nsobj, sizeof(Queue));
    const auto on = [](const char* sel, auto fn) { objc::register_method(g_cls_queue4, sel, reinterpret_cast<IMP>(fn)); };
    on("commit:count:", +[](Queue* q, SEL s, CommandBuffer* const* l, uint64_t n) { queue_commit(q, s, l, n, nullptr); });
    on("commit:count:options:", &queue_commit);
    on("signalEvent:value:", &queue_signal);
    on("waitForEvent:value:", &queue_wait);
    // The present comes after everything committed before it (drawable_present_worker).
    on("signalDrawable:", +[](void*, SEL, void*) {});
    on("waitForDrawable:", +[](void*, SEL, void*) {});
    for (const char* sel : {"addResidencySet:", "removeResidencySet:"}) on(sel, +[](void*, SEL, void*) {});
    for (const char* sel : {"addResidencySets:count:", "removeResidencySets:count:"}) on(sel, +[](void*, SEL, const void*, uint64_t) {});
    on("updateTextureMappings:heap:operations:count:", +[](void*, SEL, void*, void*, const void*, uint64_t) {
        missing("sparse", "mapping tiles of a sparse texture: left out");
    });
    on("device", +[](void*, SEL) -> void* { return g_default_device; });
    on("label", +[](void*, SEL) -> void* { return nullptr; });

    g_cls_feedback = objc::register_class("MlrMTL4CommitFeedback", nsobj, sizeof(Feedback));
    objc::register_method(g_cls_feedback, "GPUStartTime", reinterpret_cast<IMP>(+[](Feedback* f, SEL) -> double { return f ? f->start : 0; }));
    objc::register_method(g_cls_feedback, "GPUEndTime", reinterpret_cast<IMP>(+[](Feedback* f, SEL) -> double { return f ? f->end : 0; }));
    objc::register_method(g_cls_feedback, "error", reinterpret_cast<IMP>(+[](Feedback* f, SEL) -> void* { return f ? f->error : nullptr; }));
}

// --- MTLResidencySet ---------------------------------------------------------------------------------------------------
// Holds what is in it and knows its size; the program reads both for its own memory statistics.
struct ResidencySet : objc::ObjcObject {
    std::mutex mtx;
    std::unordered_map<objc::ObjcObject*, uint64_t> in;  // +1 each -> bytes
    uint64_t bytes = 0, committed = 0;
    void add(objc::ObjcObject* o) {
        if (!o) return;
        const uint64_t n = reinterpret_cast<uint64_t>(send(o, "allocatedSize"));
        std::lock_guard lock(mtx);
        if (!in.emplace(o, n).second) return;
        objc::retain_object(o);
        bytes += n;
    }
    void remove(objc::ObjcObject* o) {
        {
            std::lock_guard lock(mtx);
            const auto it = in.find(o);
            if (it == in.end()) return;
            bytes -= it->second;
            in.erase(it);
        }
        release(o);
    }
    void clear() {
        std::unordered_map<objc::ObjcObject*, uint64_t> old;
        {
            std::lock_guard lock(mtx);
            old.swap(in);
            bytes = 0;
        }
        for (auto& [o, n] : old) release(o);
    }
    ~ResidencySet() { clear(); }
};
void register_residency_set(objc::ObjcClass* nsobj) {
    g_cls_set = objc::register_class("MlrMTLResidencySet", nsobj, sizeof(ResidencySet));
    const auto on = [](const char* sel, auto fn) { objc::register_method(g_cls_set, sel, reinterpret_cast<IMP>(fn)); };
    on("addAllocation:", +[](ResidencySet* r, SEL, objc::ObjcObject* o) { if (r) r->add(o); });
    on("removeAllocation:", +[](ResidencySet* r, SEL, objc::ObjcObject* o) { if (r) r->remove(o); });
    on("addAllocations:count:", +[](ResidencySet* r, SEL, objc::ObjcObject* const* l, uint64_t n) {
        for (uint64_t i = 0; r && l && i < n; ++i) r->add(l[i]);
    });
    on("removeAllocations:count:", +[](ResidencySet* r, SEL, objc::ObjcObject* const* l, uint64_t n) {
        for (uint64_t i = 0; r && l && i < n; ++i) r->remove(l[i]);
    });
    on("removeAllAllocations", +[](ResidencySet* r, SEL) { if (r) r->clear(); });
    on("containsAllocation:", +[](ResidencySet* r, SEL, objc::ObjcObject* o) -> bool {
        if (!r) return false;
        std::lock_guard lock(r->mtx);
        return r->in.count(o) != 0;
    });
    on("allocationCount", +[](ResidencySet* r, SEL) -> uint64_t {
        if (!r) return 0;
        std::lock_guard lock(r->mtx);
        return r->in.size();
    });
    on("allocatedSize", +[](ResidencySet* r, SEL) -> uint64_t {
        if (!r) return 0;
        std::lock_guard lock(r->mtx);
        return r->committed;
    });
    on("commit", +[](ResidencySet* r, SEL) {
        if (!r) return;
        std::lock_guard lock(r->mtx);
        r->committed = r->bytes;
    });
    on("requestResidency", +[](void*, SEL) {});
    on("endResidency", +[](void*, SEL) {});
    on("device", +[](void*, SEL) -> void* { return g_default_device; });
    on("label", +[](void*, SEL) -> void* { return nullptr; });
}

// --- Descriptors -------------------------------------------------------------------------------------------------------
struct QueueDesc : objc::ObjcObject {
    void* feedback_queue = nullptr;
};
struct TableDesc : objc::ObjcObject {
    uint64_t buffers = 0, textures = 0, samplers = 0;
    bool initialize = false, strides = false;
};
struct HeapDesc : objc::ObjcObject {
    int64_t type = 0;
    uint64_t count = 0;
};
struct SetDesc : objc::ObjcObject {
    uint64_t capacity = 0;
};
struct CounterHeap : objc::ObjcObject {
    uint64_t count = 0;
};
// Descriptors of a function: the program keeps them beside the function they name and reads them back. `held` are +1.
struct FunctionDesc : objc::ObjcObject {
    void* held[3]{};
};
void function_desc_gone(objc::ObjcObject* o) {
    for (void*& h : static_cast<FunctionDesc*>(o)->held) {
        release(h);
        h = nullptr;
    }
}
void* function_desc_init(FunctionDesc* d, SEL) {
    if (d) objc::set_object_dtor(d, &function_desc_gone);
    return d;
}
struct ComputeDesc : objc::ObjcObject {
    void* function = nullptr;  // +1
    uint64_t max_threads = 0;
    bool multiple = false;
};
void* compute_desc_init(ComputeDesc* d, SEL) {
    if (d) {
        objc::set_object_dtor(d, +[](objc::ObjcObject* o) {
            release(std::exchange(static_cast<ComputeDesc*>(o)->function, nullptr));
        });
    }
    return d;
}
template <int I, bool Copy>
void function_desc_property(objc::ObjcClass* c, const char* getter, const char* setter) {
    objc::register_method(c, getter, reinterpret_cast<IMP>(+[](FunctionDesc* d, SEL) -> void* { return d ? d->held[I] : nullptr; }));
    objc::register_method(c, setter, reinterpret_cast<IMP>(+[](FunctionDesc* d, SEL, void* v) {
        if (!d || d->held[I] == v) return;
        if (v && Copy) {
            v = send(v, "copy");
        } else if (v) {
            objc::retain_object(static_cast<objc::ObjcObject*>(v));
        }
        release(d->held[I]);
        d->held[I] = v;
    }));
}

void register_descriptors(loader::SymbolResolver& resolver, objc::ObjcClass* nsobj) {
    const auto reg = [&](const char* name, objc::ObjcClass* super, size_t size) {
        objc::ObjcClass* c = objc::register_class(name, super, size);
        resolver.register_host_library_symbol("Metal", (std::string("_OBJC_CLASS_$_") + name).c_str(), c);
        resolver.register_host_library_symbol("Metal", (std::string("_OBJC_METACLASS_$_") + name).c_str(), c->isa);
        return c;
    };
    const auto labelled = [](objc::ObjcClass* c) {
        objc::register_method(c, "setLabel:", reinterpret_cast<IMP>(&objc::unkept_arg_method));
        objc::register_method(c, "label", reinterpret_cast<IMP>(+[](void*, SEL) -> void* { return nullptr; }));
    };
    using devextra::Prop;
    objc::ObjcClass* q = reg("MTL4CommandQueueDescriptor", nsobj, sizeof(QueueDesc));
    labelled(q);
    Prop<&QueueDesc::feedback_queue>::add(q, "feedbackQueue", "setFeedbackQueue:");
    labelled(reg("MTL4CommandAllocatorDescriptor", nsobj, sizeof(objc::ObjcObject)));
    objc::ObjcClass* t = reg("MTL4ArgumentTableDescriptor", nsobj, sizeof(TableDesc));
    labelled(t);
    Prop<&TableDesc::buffers>::add(t, "maxBufferBindCount", "setMaxBufferBindCount:");
    Prop<&TableDesc::textures>::add(t, "maxTextureBindCount", "setMaxTextureBindCount:");
    Prop<&TableDesc::samplers>::add(t, "maxSamplerStateBindCount", "setMaxSamplerStateBindCount:");
    Prop<&TableDesc::initialize>::add(t, "initializeBindings", "setInitializeBindings:");
    Prop<&TableDesc::strides>::add(t, "supportAttributeStrides", "setSupportAttributeStrides:");
    objc::ObjcClass* h = reg("MTL4CounterHeapDescriptor", nsobj, sizeof(HeapDesc));
    Prop<&HeapDesc::type>::add(h, "type", "setType:");
    Prop<&HeapDesc::count>::add(h, "count", "setCount:");
    objc::ObjcClass* s = reg("MTLResidencySetDescriptor", nsobj, sizeof(SetDesc));
    labelled(s);
    Prop<&SetDesc::capacity>::add(s, "initialCapacity", "setInitialCapacity:");

    objc::ObjcClass* o = reg("MTL4CommitOptions", nsobj, sizeof(CommitOptions));
    objc::register_method(o, "addFeedbackHandler:", reinterpret_cast<IMP>(+[](CommitOptions* c, SEL, void* block) {
        if (!c || !block) return;
        if (!c->blocks) {
            c->blocks = new std::vector<void*>;
            objc::set_object_dtor(c, &options_gone);
        }
        c->blocks->push_back(darwin_Block_copy(block));
    }));

    objc::ObjcClass* f = reg("MTL4FunctionDescriptor", nsobj, sizeof(FunctionDesc));
    objc::register_method(f, "init", reinterpret_cast<IMP>(&function_desc_init));
    objc::register_method(f, "copyWithZone:", reinterpret_cast<IMP>(+[](FunctionDesc* d, SEL, void*) -> void* {
        auto* c = static_cast<FunctionDesc*>(objc::alloc_object(d->isa, sizeof(FunctionDesc)));
        function_desc_init(c, nullptr);
        for (int i = 0; i < 3; ++i) {
            if (d->held[i]) objc::retain_object(static_cast<objc::ObjcObject*>(d->held[i]));
            c->held[i] = d->held[i];
        }
        return c;
    }));
    objc::ObjcClass* lf = reg("MTL4LibraryFunctionDescriptor", f, sizeof(FunctionDesc));
    function_desc_property<0, false>(lf, "library", "setLibrary:");
    function_desc_property<1, true>(lf, "name", "setName:");
    objc::ObjcClass* sf = reg("MTL4SpecializedFunctionDescriptor", f, sizeof(FunctionDesc));
    function_desc_property<0, true>(sf, "functionDescriptor", "setFunctionDescriptor:");
    function_desc_property<1, true>(sf, "specializedName", "setSpecializedName:");
    function_desc_property<2, true>(sf, "constantValues", "setConstantValues:");
    // Without a compiler of Metal 4 nothing is made from one, but the program tells its kernels apart by it: a descriptor
    // that forgot its function was the same for every kernel.
    objc::ObjcClass* cp = reg("MTL4ComputePipelineDescriptor", nsobj, sizeof(ComputeDesc));
    labelled(cp);
    objc::register_method(cp, "init", reinterpret_cast<IMP>(&compute_desc_init));
    objc::register_method(cp, "copyWithZone:", reinterpret_cast<IMP>(+[](ComputeDesc* d, SEL, void*) -> void* {
        auto* c = static_cast<ComputeDesc*>(objc::alloc_object(d->isa, sizeof(ComputeDesc)));
        compute_desc_init(c, nullptr);
        c->function = d->function ? send(d->function, "copy") : nullptr;
        c->max_threads = d->max_threads;
        c->multiple = d->multiple;
        return c;
    }));
    objc::register_method(cp, "computeFunctionDescriptor", reinterpret_cast<IMP>(+[](ComputeDesc* d, SEL) -> void* { return d ? d->function : nullptr; }));
    objc::register_method(cp, "setComputeFunctionDescriptor:", reinterpret_cast<IMP>(+[](ComputeDesc* d, SEL, void* f) {
        if (!d || d->function == f) return;
        void* const old = std::exchange(d->function, f ? send(f, "copy") : nullptr);
        release(old);
    }));
    Prop<&ComputeDesc::max_threads>::add(cp, "maxTotalThreadsPerThreadgroup", "setMaxTotalThreadsPerThreadgroup:");
    Prop<&ComputeDesc::multiple>::add(cp, "threadGroupSizeIsMultipleOfThreadExecutionWidth", "setThreadGroupSizeIsMultipleOfThreadExecutionWidth:");

    // The attachments, sizes and the visibility buffer are the Metal 3 descriptor's.
    objc::ObjcClass* rp = reg("MTL4RenderPassDescriptor", g_cls_rp_desc, sizeof(MlrMTLRenderPassDescriptor));
    objc::register_method(rp, "setSupportColorAttachmentMapping:", reinterpret_cast<IMP>(+[](void*, SEL, bool) {}));
    objc::register_method(rp, "supportColorAttachmentMapping", reinterpret_cast<IMP>(+[](void*, SEL) -> bool { return false; }));
    objc::register_method(rp, "setVisibilityResultType:", reinterpret_cast<IMP>(+[](void*, SEL, int64_t) {}));
    objc::register_method(rp, "setSamplePositions:count:", reinterpret_cast<IMP>(+[](void*, SEL, const void*, uint64_t) {}));
}

// --- MTLDevice ---------------------------------------------------------------------------------------------------------
void register_device() {
    const auto on = [](const char* sel, auto fn) { objc::register_method(g_cls_device, sel, reinterpret_cast<IMP>(fn)); };
    on("newMTL4CommandQueue", +[](void*, SEL) -> void* { return objc::make_object<Queue>(g_cls_queue4); });
    on("newMTL4CommandQueueWithDescriptor:error:", +[](void*, SEL, QueueDesc* d, void** err) -> void* {
        if (err) *err = nullptr;
        auto* q = objc::make_object<Queue>(g_cls_queue4);
        q->feedback_queue = d ? d->feedback_queue : nullptr;
        return q;
    });
    on("newCommandBuffer", +[](void*, SEL) -> void* { return objc::make_object<CommandBuffer>(g_cls_cb); });
    on("newCommandAllocator", +[](void*, SEL) -> void* { return objc::alloc_object(g_cls_alloc, sizeof(objc::ObjcObject)); });
    on("newCommandAllocatorWithDescriptor:error:", +[](void*, SEL, void*, void** err) -> void* {
        if (err) *err = nullptr;
        return objc::alloc_object(g_cls_alloc, sizeof(objc::ObjcObject));
    });
    on("newArgumentTableWithDescriptor:error:", +[](void*, SEL, void*, void** err) -> void* {
        if (err) *err = nullptr;
        return objc::make_object<ArgumentTable>(g_cls_table);
    });
    on("newResidencySetWithDescriptor:error:", +[](void*, SEL, void*, void** err) -> void* {
        if (err) *err = nullptr;
        return objc::make_object<ResidencySet>(g_cls_set);
    });
    on("newCounterHeapWithDescriptor:error:", +[](void*, SEL, HeapDesc* d, void** err) -> void* {
        if (err) *err = nullptr;
        auto* h = objc::make_object<CounterHeap>(g_cls_heap);
        h->count = d ? d->count : 0;
        return h;
    });
    on("sizeOfCounterHeapEntry:", +[](void*, SEL, int64_t) -> uint64_t { return 8; });
    on("queryTimestampFrequency", +[](void*, SEL) -> uint64_t { return 1000000000ull; });
    // No sparse textures: a tile of nothing (the program then makes the texture whole). Answered at all because the caller
    // reads the structure whatever happens.
    on("sparseTileSizeWithTextureType:pixelFormat:sampleCount:sparsePageSize:",
       +[](void*, SEL, uint64_t, uint64_t, uint64_t, int64_t) -> MTLSize { return {0, 0, 0}; });
    on("sparseTileSizeWithTextureType:pixelFormat:sampleCount:",
       +[](void*, SEL, uint64_t, uint64_t, uint64_t) -> MTLSize { return {0, 0, 0}; });
}

void register_small(objc::ObjcClass* nsobj) {
    g_cls_alloc = objc::register_class("MlrMTL4CommandAllocator", nsobj, sizeof(objc::ObjcObject));
    objc::register_method(g_cls_alloc, "reset", reinterpret_cast<IMP>(+[](void*, SEL) {}));
    objc::register_method(g_cls_alloc, "allocatedSize", reinterpret_cast<IMP>(+[](void*, SEL) -> uint64_t { return 0; }));
    objc::register_method(g_cls_alloc, "label", reinterpret_cast<IMP>(+[](void*, SEL) -> void* { return nullptr; }));
    objc::register_method(g_cls_alloc, "device", reinterpret_cast<IMP>(+[](void*, SEL) -> void* { return g_default_device; }));

    g_cls_table = objc::register_class("MlrMTL4ArgumentTable", nsobj, sizeof(ArgumentTable));
    const auto on = [](const char* sel, auto fn) { objc::register_method(g_cls_table, sel, reinterpret_cast<IMP>(fn)); };
    on("setAddress:atIndex:", +[](ArgumentTable* t, SEL, uint64_t a, uint64_t i) { if (t) t->st.set_address(a, i); });
    on("setAddress:attributeStride:atIndex:", +[](ArgumentTable* t, SEL, uint64_t a, uint64_t s, uint64_t i) {
        if (t) t->st.set_address_stride(a, s, i);
    });
    on("setTexture:atIndex:", +[](ArgumentTable* t, SEL, uint64_t id, uint64_t i) { if (t) t->st.set_texture(id, i); });
    on("setSamplerState:atIndex:", +[](ArgumentTable* t, SEL, uint64_t id, uint64_t i) { if (t) t->st.set_sampler(id, i); });
    on("setResource:atBufferIndex:", +[](ArgumentTable* t, SEL, uint64_t id, uint64_t i) { if (t) t->st.set_address(id, i); });
    on("device", +[](void*, SEL) -> void* { return g_default_device; });
    on("label", +[](void*, SEL) -> void* { return nullptr; });

    g_cls_heap = objc::register_class("MlrMTL4CounterHeap", nsobj, sizeof(CounterHeap));
    objc::register_method(g_cls_heap, "count", reinterpret_cast<IMP>(+[](CounterHeap* h, SEL) -> uint64_t { return h ? h->count : 0; }));
    objc::register_method(g_cls_heap, "type", reinterpret_cast<IMP>(+[](void*, SEL) -> int64_t { return 1; }));  // Timestamp
    objc::register_method(g_cls_heap, "setLabel:", reinterpret_cast<IMP>(&objc::unkept_arg_method));
    objc::register_method(g_cls_heap, "invalidateCounterRange:", reinterpret_cast<IMP>(+[](void*, SEL, NSRange) {}));
    // Zeros: "not written yet", for which the program has the times of its commits.
    objc::register_method(g_cls_heap, "resolveCounterRange:", reinterpret_cast<IMP>(+[](CounterHeap* h, SEL, NSRange r) -> void* {
        if (!h || r.length == 0 || r.location + r.length > h->count) return nullptr;
        const std::vector<uint64_t> zeros(r.length, 0);
        return send(objc::lookup_class("NSData"), "dataWithBytes:length:", static_cast<const void*>(zeros.data()),
                    static_cast<uint64_t>(zeros.size() * sizeof(uint64_t)));
    }));
}

void turn_on(loader::SymbolResolver& resolver) {
    if (g_on.load(std::memory_order_acquire)) return;
    objc::ObjcClass* nsobj = objc::lookup_class("NSObject");
    if (!nsobj || !g_cls_device) return;
    register_render_encoder();
    register_compute_encoder();
    register_command_buffer(nsobj);
    register_queue(nsobj);
    register_residency_set(nsobj);
    register_small(nsobj);
    register_descriptors(resolver, nsobj);
    register_device();
    objc::register_method(g_cls_layer, "residencySet", reinterpret_cast<IMP>(+[](void*, SEL) -> void* { return nullptr; }));
    // Told by the program for what is not there (vertex amplification, placed sparse textures); the values it sets are 1 and 0.
    for (const auto& [cls, sel] : {std::pair{"MTLRenderPipelineDescriptor", "setMaxVertexAmplificationCount:"},
                                   std::pair{"MTLTextureDescriptor", "setPlacementSparsePageSize:"},
                                   std::pair{"MTLHeapDescriptor", "setMaxCompatiblePlacementSparsePageSize:"}}) {
        if (objc::ObjcClass* c = objc::lookup_class(cls)) objc::register_method(c, sel, reinterpret_cast<IMP>(+[](void*, SEL, uint64_t) {}));
    }
    // No texture and no buffer is made sparse here (asked for every texture of every draw).
    objc::register_method(g_cls_texture, "isSparse", reinterpret_cast<IMP>(+[](void*, SEL) -> bool { return false; }));
    for (const auto& [cls, sel] : {std::pair{g_cls_texture, "firstMipmapInTail"}, std::pair{g_cls_texture, "tailSizeInBytes"},
                                   std::pair{g_cls_texture, "sparseTextureTier"}, std::pair{g_cls_buffer, "sparseBufferTier"}}) {
        objc::register_method(cls, sel, reinterpret_cast<IMP>(+[](void*, SEL) -> uint64_t { return 0; }));
    }
    objc::set_pool_managed_by_prefix({"MlrMTL", "MTL"});
    g_metal4_family.store(true, std::memory_order_release);
    g_on.store(true, std::memory_order_release);
    MLR_LOGI(kTag, "Metal 4: on for this program (the part it draws with, metal_runtime_mtl4.inl)");
}

}  // namespace mtl4
