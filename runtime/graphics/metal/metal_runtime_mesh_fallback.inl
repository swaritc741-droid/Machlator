// metal_runtime.cpp, part: mesh pipelines on a graphics driver without VK_EXT_mesh_shader, or with it switched off
// (MACHLATOR_MESH_SHADERS=0). Included by metal_runtime.cpp inside its anonymous namespace, before the render encoder;
// MACHLATOR_MESH_FALLBACK=0 (launcher's runtime switches) leaves such draws out, as up to 0.6.10.
//
// The object and the mesh function run as compute shaders and leave vertices and indices in a buffer, the arena, and the
// render pass draws from it (metal_runtime_mesh_compute.hpp: the shaders; shaders/mesh_steps.comp: what runs between them).
//
//  - Vulkan has no compute work inside a render pass. It goes in front of the pass, into a VkCommandBuffer of its own that is
//    recorded when the pass has ended: all its mesh draws are known then, and the steps of all of them share their barriers.
//    A place is kept for it (open_locked) where the same pass had mesh draws before (MeshPassHistory).
//  - In front of the pass is where Metal lets the functions read from: what draws of the same pass write is not to be read
//    without a memoryBarrier... for the object or mesh stage. Behind such a barrier (barrier), and at the first mesh draw of a
//    pass nobody expected one in, the pass is ended, a new place is kept, and it goes on with everything loaded
//    (place_locked). Where it cannot be ended (a parallel encoder, contents that are not stored) that first draw is left out
//    once; the next such pass has its place.
//  - A command buffer has its arena until the GPU is done with it. The head of a draw and its tables of threadgroups are put
//    there by the CPU as the draw is recorded, the rest by the shaders. What does not fit is not drawn and never written
//    outside; what was asked for says how large the next arena is (MeshArenaSize).

bool start_next_chunk_locked(MlrMTLCommandBuffer* cb, bool alone, const char* unit = kEventWaitUnit)
    MLR_REQUIRES_SHARED(g_vk_cmd_mtx);                        // metal_runtime_rec_draw_dispatch.inl
void vis_end_active_locked(MlrMTLRenderCommandEncoder* enc);  // same

namespace mesh_fallback {

constexpr uint32_t kStepWords[] = {
#include "shaders/mesh_steps.spv.inc"
};
constexpr const char* kUnit = "mesh functions as compute work";  // in the GPU profile

struct Way {
    bool compute = false;
    std::string why;  // the driver's mesh shaders are not used; and with `compute` false: nor this
};
const Way& way() {  // only with a device
    static const Way s_way = [] {
        Way w;
        if (g_vk->mesh_shaders_enabled()) return w;
        w.why = g_vk->mesh_shaders_off_reason() ? g_vk->mesh_shaders_off_reason() : "no mesh shaders";
        const char* v = std::getenv("MACHLATOR_MESH_FALLBACK");
        w.compute = !(v && v[0] == '0');
        if (!w.compute) w.why += ", and doing without them is switched off (MACHLATOR_MESH_FALLBACK=0)";
        return w;
    }();
    return s_way;
}
bool on() { return g_vk && way().compute; }

// What a compute shader may have here, where the mesh shaders' own limits do not count.
struct Limits {
    uint32_t threadgroup_bytes = 32768;
    uint32_t vertex_attributes = 16;
};
const Limits& limits() {
    static const Limits s_limits = [] {
        VkPhysicalDeviceProperties p{};
        vkGetPhysicalDeviceProperties(g_vk->physical_device(), &p);
        return Limits{p.limits.maxComputeSharedMemorySize, p.limits.maxVertexInputAttributes};
    }();
    return s_limits;
}

// The program has made a mesh pipeline, and this is how it is drawn with.
std::atomic<bool> g_active{false};
inline bool active() { return g_active.load(std::memory_order_relaxed); }

// --- Pipelines ---------------------------------------------------------------------------------------------------------------
// One compute pipeline. Pipeline states that differ in their attachments or their fragment function mostly share it.
struct Pipe {
    std::mutex mtx;
    bool tried = false;
    VkPipeline pipe = VK_NULL_HANDLE;
    ~Pipe() {
        if (pipe != VK_NULL_HANDLE) retire_pipelines({pipe});
    }
};
// What a pipeline variant has besides its VkPipeline. Written by its build, read once that is done.
struct Made {
    std::shared_ptr<Pipe> stage[2];  // object (null: none), mesh
    uint32_t corners = 0, flags = 0, prim_bytes = 0, payload_units = 0;  // MeshDrawHead
    bool fetches = false;  // the vertices are read by the hardware
};

VkPipeline build_compute(VkShaderModule mod, const VkSpecializationInfo& spec, const std::string& what, MlrMTLFunction* fn) {
    if (mod == VK_NULL_HANDLE) return VK_NULL_HANDLE;
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    ci.stage.pNext = g_vk->wave64_stage_pnext(VK_SHADER_STAGE_COMPUTE_BIT);
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = mod;
    ci.stage.pName = "main";
    ci.stage.pSpecializationInfo = &spec;
    ci.layout = g_shared_pipeline_layout;
    InflightPipeline* inflight = inflight_begin();
    if (inflight) {
        std::snprintf(inflight->desc, sizeof(inflight->desc), "%s", what.c_str());
        inflight_set_stage(inflight, 0, fn);
        inflight_set_stage(inflight, 1, nullptr);
    }
    VkPipeline pipe = VK_NULL_HANDLE;
    VkResult r;
    {
        const DriverTurn turn;
        const int64_t t0 = steady_now_ns();
        r = vkCreateComputePipelines(g_vk->device(), g_vk->pipeline_cache(), 1, &ci, nullptr, &pipe);
        g_pipeline_compile_ns.fetch_add(static_cast<uint64_t>(steady_now_ns() - t0), std::memory_order_relaxed);
    }
    inflight_end(inflight);
    vkDestroyShaderModule(g_vk->device(), mod, nullptr);
    if (r == VK_SUCCESS) return pipe;
    MLR_LOGE(kTag, "Mesh draws as compute work: vkCreateComputePipelines failed (%d): %s", static_cast<int>(r), what.c_str());
    return VK_NULL_HANDLE;
}

// The object or mesh function after object_as_compute / mesh_as_compute. Null: logged.
std::shared_ptr<Pipe> pipe_of(const std::vector<uint32_t>& words, const VkSpecializationInfo& spec, const std::string& what,
                              MlrMTLFunction* fn) {
    uint64_t key = 14695981039346656037ull ^ words.size();
    const auto mix = [&](uint64_t v) { key = (key ^ v) * 0x100000001B3ull; };
    for (const uint32_t w : words) mix(w);
    for (uint32_t i = 0; i < spec.mapEntryCount; ++i) {
        uint32_t v = 0;
        std::memcpy(&v, static_cast<const uint8_t*>(spec.pData) + spec.pMapEntries[i].offset, sizeof(v));
        mix(static_cast<uint64_t>(spec.pMapEntries[i].constantID) << 32 | v);
    }
    static std::mutex s_mtx;
    static std::unordered_map<uint64_t, std::weak_ptr<Pipe>> s_pipes;
    std::shared_ptr<Pipe> p;
    {
        std::lock_guard lock(s_mtx);
        std::weak_ptr<Pipe>& kept = s_pipes[key];
        p = kept.lock();
        if (!p) kept = p = std::make_shared<Pipe>();
    }
    std::lock_guard lock(p->mtx);  // another thread may be building it
    if (!p->tried) {
        p->tried = true;
        VkShaderModule mod = VK_NULL_HANDLE;
        if (make_translated_module(words, &mod) != VK_SUCCESS) mod = VK_NULL_HANDLE;
        p->pipe = build_compute(mod, spec, what, fn);
    }
    return p->pipe != VK_NULL_HANDLE ? p : nullptr;
}

VkPipeline g_steps[4] = {};
// shaders/mesh_steps.comp. False: the driver does not take it.
bool steps_ready() {
    static const bool s_ok = [] {
        for (uint32_t s = 0; s < 4; ++s) {
            // The two sums run as one threadgroup a draw, each thread adding up its part.
            const bool sums = s == static_cast<uint32_t>(MeshStep::kObjects) || s == static_cast<uint32_t>(MeshStep::kMeshes);
            const uint32_t values[2] = {std::min(sums ? 256u : 64u, compute_limits().max_invocations), s};
            const VkSpecializationMapEntry entries[2] = {{0, 0, 4}, {1, 4, 4}};
            const VkSpecializationInfo info{2, entries, sizeof(values), values};
            VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            ci.codeSize = sizeof(kStepWords);
            ci.pCode = kStepWords;
            VkShaderModule mod = VK_NULL_HANDLE;
            if (vkCreateShaderModule(g_vk->device(), &ci, nullptr, &mod) != VK_SUCCESS) return false;
            g_steps[s] = build_compute(mod, info, "mesh_steps, step " + std::to_string(s), nullptr);
            if (g_steps[s] == VK_NULL_HANDLE) return false;
        }
        return true;
    }();
    return s_ok;
}

// --- Arenas --------------------------------------------------------------------------------------------------------------------
struct Arena {
    vk::VkAllocatedBuffer buf{};
    uint32_t used = 0, end = 0;  // in units of 16 bytes; used: by the CPU; end: MeshArenaHead's
    uint64_t present = 0;        // when it came back
    int kind = 0;                // MeshArenaSizes: of the draw it was taken for
    MeshArenaHead& head() const { return *static_cast<MeshArenaHead*>(buf.mapped); }
};

std::mutex g_mtx;  // the history and the arenas
MeshPassHistory g_history;
MeshArenaSizes g_sizes;
std::vector<Arena*> g_free;
std::atomic<uint64_t> g_draws{0}, g_places{0}, g_ended_for{0};  // draws, passes with a place in use, passes ended in between

void destroy(Arena* a) {
    unregister_buffer_range(a->buf.device_address, g_present_count.load(std::memory_order_relaxed));
    g_vk->destroy_buffer(a->buf);
    delete a;
}

// One with room for `bytes` at least; null: there is no memory for it.
Arena* take_arena(uint64_t bytes) {
    std::vector<Arena*> gone;
    Arena* a = nullptr;
    MeshArenaHead head;
    uint64_t size;
    {
        std::lock_guard lock(g_mtx);
        size = g_sizes.for_draw(bytes);
        head.holds(static_cast<uint32_t>((size - kMeshArenaSpare) / 16));
        if (uint64_t{head.end} * 16 < bytes) return nullptr;
        size_t best = g_free.size();  // the smallest that is large enough; one far larger is left for the draws that need it
        for (size_t i = 0; i < g_free.size(); ++i) {
            const uint64_t has = g_free[i]->buf.size;
            if (has >= size && has <= size * 2 && (best == g_free.size() || has < g_free[best]->buf.size)) best = i;
        }
        if (best != g_free.size()) {
            a = g_free[best];
            g_free.erase(g_free.begin() + static_cast<ptrdiff_t>(best));
        }
        std::erase_if(g_free, [&](Arena* g) {
            if (g_sizes.fits(g->buf.size)) return false;
            gone.push_back(g);
            return true;
        });
    }
    for (Arena* g : gone) destroy(g);
    if (!a) {
        a = new Arena;
        if (!g_vk->create_buffer(size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                                           VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, a->buf) ||
            !a->buf.mapped || !a->buf.device_address) {
            if (a->buf.buffer != VK_NULL_HANDLE) g_vk->destroy_buffer(a->buf);
            delete a;
            return nullptr;
        }
        register_buffer_range(a->buf.device_address, a->buf.size, "mesh-arena", a->buf.mapped);
    }
    a->kind = MeshArenaSizes::kind_of(bytes);
    a->used = sizeof(MeshArenaHead) / 16;
    head.holds(static_cast<uint32_t>((a->buf.size - kMeshArenaSpare) / 16));  // one that was free may be larger
    head.used = a->used;
    a->end = head.end;
    a->head() = head;
    return a;
}

// The GPU is done with it, or never saw it.
void give_back(Arena* a) {
    const MeshArenaHead had = a->head();
    const uint64_t bytes = uint64_t{had.last} * 16, wanted = (uint64_t{had.used} + had.missed) * 16;
    static std::atomic<uint64_t> s_back{0}, s_small{0};
    const uint64_t n = s_back.fetch_add(1, std::memory_order_relaxed) + 1;
    uint64_t next;
    {
        std::lock_guard lock(g_mtx);
        g_sizes[a->kind].came_back(bytes, wanted, had.missed != 0);
        next = g_sizes[a->kind].next();
        a->present = g_present_count.load(std::memory_order_relaxed);
        if (g_sizes.fits(a->buf.size)) g_free.push_back(std::exchange(a, nullptr));
    }
    if (a) destroy(a);
    const auto mib = [](uint64_t b) { return static_cast<double>(b) / (1 << 20); };
    if (had.missed) {
        const uint64_t k = s_small.fetch_add(1, std::memory_order_relaxed) + 1;
        if (k <= 8 || (k & (k - 1)) == 0) {
            MLR_LOGW(kTag, "Mesh draws as compute work: a command buffer asked for %.1f MiB and had %.1f (#%llu): a part of what it "
                     "drew is missing; the next ones have %.0f MiB%s", mib(wanted), mib(bytes), static_cast<unsigned long long>(k),
                     mib(next), next == MeshArenaSize::kMost ? ", the most there is" : "");
        }
    }
    if (n >= 64 && (n & (n - 1)) == 0) {
        MLR_LOGI(kTag, "Mesh draws as compute work: %llu draws in front of %llu passes, %llu of them ended in between; %llu command "
                 "buffers, the last one used %.1f of %.1f MiB", static_cast<unsigned long long>(g_draws.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_places.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_ended_for.load(std::memory_order_relaxed)), static_cast<unsigned long long>(n),
                 mib(wanted), mib(bytes));
    }
}

// --- A command buffer's draws ----------------------------------------------------------------------------------------------------
struct Job {
    std::shared_ptr<Made> made;
    PushConstantsData pc;       // of the two functions
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceSize head_at = 0;   // MeshDrawHead in it
    uint32_t groups[3] = {};    // of the first function
    bool indirect = false;      // ... are in a buffer
    bool waits = false;         // its functions run after those of the jobs before it
};
struct State {  // MlrMTLCommandBuffer::mesh_work
    std::mutex mtx;  // parallel sub-encoders record at the same time
    std::vector<Arena*> arenas;  // the last one is in use
    std::vector<Job> jobs;       // of the place that is kept
    bool open = false;           // a place is kept, in front of the VkCommandBuffer being recorded
    bool barrier_due = false;    // ... and what is drawn from here on has to see what the pass has written since
    bool wait_due = false;       // ... or only what the object and mesh functions of its draws have
};
struct Keeper : objc::ObjcObject {  // the command buffer holds it until it completed (adopt_cb_transient)
    MlrMTLCommandBuffer* cb = nullptr;
    State* state = nullptr;
};
objc::ObjcClass* g_cls_keeper = nullptr;  // meshdesc::register_classes

void keeper_dtor(objc::ObjcObject* o) {
    auto* k = static_cast<Keeper*>(o);
    State* s = std::exchange(k->state, nullptr);
    if (!s) return;
    k->cb->mesh_work = nullptr;  // it lets go of its objects, so it is still there
    for (Arena* a : s->arenas) give_back(a);
    delete s;
}
State* state_of(MlrMTLCommandBuffer* cb) {  // under its recording lock
    if (cb->mesh_work || cb->committed) return cb->mesh_work;
    auto* k = static_cast<Keeper*>(objc::alloc_object(g_cls_keeper, sizeof(Keeper)));
    k->cb = cb;
    k->state = cb->mesh_work = new State;
    objc::set_object_dtor(k, &keeper_dtor);
    adopt_cb_transient(cb, k, /*returned_to_game=*/false);
    return cb->mesh_work;
}

// Keeps a place for compute work in front of what is recorded into `cb` from here on. Outside a render pass.
bool open_locked(MlrMTLCommandBuffer* cb) MLR_NO_THREAD_SAFETY_ANALYSIS {
    State* s = state_of(cb);
    if (!s || !start_next_chunk_locked(cb, /*alone=*/false, kUnit)) return false;
    if (pass_overlap::on()) cb->overlap_chain.other_work();
    std::lock_guard lock(s->mtx);
    s->open = true;
    s->barrier_due = s->wait_due = false;
    return true;
}

// Jobs whose functions may run side by side.
void record_run(VkCommandBuffer cmd, std::span<const Job> jobs) {
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    // Between two steps: what the one wrote. The number of threadgroups is among it only where the next one reads it there.
    const auto then = [&](bool indirect) {
        mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | (indirect ? VK_ACCESS_INDIRECT_COMMAND_READ_BIT : 0);
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | (indirect ? VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT : 0), 0, 1, &mb, 0,
                             nullptr, 0, nullptr);
    };
    VkPipeline bound = VK_NULL_HANDLE;
    const auto bind = [&](VkPipeline p) {
        if (p == bound) return;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p);
        bound = p;
    };
    const auto at_head = [](const Job& j, size_t field) { return j.head_at + field; };
    const auto step = [&](MeshStep s, const Job& j) {
        bind(g_steps[static_cast<uint32_t>(s)]);
        vkCmdPushConstants(cmd, g_shared_pipeline_layout, VK_SHADER_STAGE_ALL, kMeshHeadPush, sizeof(uint64_t), &j.pc.fs_args_bda);
        if (s == MeshStep::kIndices) vkCmdDispatchIndirect(cmd, j.buffer, at_head(j, offsetof(MeshDrawHead, index_args)));
        else vkCmdDispatch(cmd, 1, 1, 1);
    };
    const auto function = [&](int s, const Job& j) {
        const bool first = s == 0 || !j.made->stage[0];
        bind(j.made->stage[s]->pipe);
        vkCmdPushConstants(cmd, g_shared_pipeline_layout, VK_SHADER_STAGE_ALL, 0, offsetof(PushConstantsData, views_a), &j.pc);
        if (first && !j.indirect) {
            vkCmdDispatch(cmd, j.groups[0], j.groups[1], j.groups[2]);
        } else {
            vkCmdDispatchIndirect(cmd, j.buffer,
                                  at_head(j, s == 0 ? offsetof(MeshDrawHead, first_args) : offsetof(MeshDrawHead, mesh_args)));
        }
    };
    bool indirect = false, objects = false;
    for (const Job& j : jobs) {
        indirect |= j.indirect;
        objects |= j.made->stage[0] != nullptr;
    }
    if (indirect) {
        for (const Job& j : jobs) {
            if (j.indirect) step(MeshStep::kArguments, j);
        }
        then(true);
    }
    if (objects) {
        for (const Job& j : jobs) {
            if (j.made->stage[0]) function(0, j);
        }
        then(false);
        for (const Job& j : jobs) {
            if (j.made->stage[0]) step(MeshStep::kObjects, j);
        }
        then(true);
    }
    for (const Job& j : jobs) function(1, j);
    then(false);
    for (const Job& j : jobs) step(MeshStep::kMeshes, j);
    then(true);
    for (const Job& j : jobs) step(MeshStep::kIndices, j);
}
void record(VkCommandBuffer cmd, std::span<const Job> jobs) {
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_shared_pipeline_layout, 0, 1, &g_bindless_set, 0, nullptr);
    for (size_t from = 0; from < jobs.size();) {
        size_t to = from + 1;
        while (to < jobs.size() && !jobs[to].waits) ++to;
        record_run(cmd, jobs.subspan(from, to - from));
        from = to;
    }
    // The VkCommandBuffer behind it begins with a barrier for everything (start_next_chunk_locked).
}

// The place kept in front of the VkCommandBuffer being recorded gets its work, if there is any.
void close_locked(MlrMTLCommandBuffer* cb) {
    State* s = cb->mesh_work;
    if (!s) return;
    std::vector<Job> jobs;
    {
        std::lock_guard lock(s->mtx);
        if (!s->open) return;
        s->open = false;
        jobs.swap(s->jobs);
    }
    if (jobs.empty()) return;
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = cb->pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (vkAllocateCommandBuffers(g_vk->device(), &ai, &cmd) != VK_SUCCESS || cmd == VK_NULL_HANDLE) {
        // Their heads say "no indices": nothing is drawn.
        if (log_first_time("mesh fallback command buffer")) MLR_LOGE(kTag, "Mesh draws as compute work: no command buffer, %zu draws lost", jobs.size());
        return;
    }
    hot_add(kHotCmdBufAllocs);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &bi);
    record(cmd, jobs);
    vkEndCommandBuffer(cmd);
    {
        // Behind the one start_next_chunk_locked ended: no other has been ended since, the pass was open.
        std::lock_guard hlock(g_cmd_book_mtx);
        CmdOwnedHandles& h = g_cmd_handles[cb];
        h.prior_cmds.push_back(cmd);
        h.prior_alone.push_back(0);
    }
    ++cb->chunk_n;
    g_places.fetch_add(1, std::memory_order_relaxed);
}

// --- Render passes ---------------------------------------------------------------------------------------------------------------
MlrMTLRenderCommandEncoder* root_of(MlrMTLRenderCommandEncoder* enc) {
    return enc->parallel_child && enc->parallel_root ? enc->parallel_root : enc;
}

// cb_render_encoder_impl: will this pass have mesh draws? `attachments`: the hash of its views and size.
bool expected(MlrMTLRenderCommandEncoder* enc, uint64_t attachments, const RtSignature& sig, VkExtent2D size) {
    uint64_t kind = 1469598103934665603ull ^ (static_cast<uint64_t>(size.width) << 32 | size.height);
    for (const uint32_t k : sig.key()) kind = (kind ^ k) * 1099511628211ull;
    enc->mesh_kind = kind | 1;  // 0: not asked
    std::vector<Arena*> gone;
    bool answer;
    {
        std::lock_guard lock(g_mtx);
        answer = g_history.expected(attachments, enc->mesh_kind);
        // Nothing has been drawn this way for some 10 s: the memory goes.
        const uint64_t now = g_present_count.load(std::memory_order_relaxed);
        std::erase_if(g_free, [&](Arena* a) {
            if (a->present + 600 > now) return false;
            gone.push_back(a);
            return true;
        });
    }
    for (Arena* a : gone) destroy(a);
    return answer;
}

// enc_end_encoding, the pass being over (or left open for the next encoder).
void pass_ended_locked(MlrMTLRenderCommandEncoder* enc) {
    if (enc->mesh_kind != 0) {
        std::lock_guard lock(g_mtx);
        g_history.ended(enc->att_hash, enc->mesh_kind, enc->mesh_drew.load(std::memory_order_relaxed));
    }
    close_locked(enc->cmd_buf);
}

// A memory barrier of the game inside the pass, between stages of MTLRenderStages (object 8, mesh 16). True: that was all there
// is to it, no other stage waits or is waited for.
bool barrier(MlrMTLRenderCommandEncoder* enc, uint64_t after, uint64_t before) {
    constexpr uint64_t kFunctions = 8 | 16;
    if (!active() || !enc || !enc->cmd_buf) return false;
    const bool others_write = (after & ~kFunctions) != 0;
    // A pass in which nothing has been drawn yet has written nothing (a sub-encoder does not know that).
    if ((before & kFunctions) && enc->cmd_buf->mesh_work && (enc->parallel_child || enc->prof_draws != 0)) {
        State* s = enc->cmd_buf->mesh_work;
        std::lock_guard lock(s->mtx);
        if (s->open) (others_write ? s->barrier_due : s->wait_due) = true;
    }
    // What the functions write is there before the pass goes on.
    return !others_write || !(before & ~kFunctions);
}

// Before a mesh draw is recorded: a place for its compute work in front of the pass, ending the pass for it if need be. Then
// nothing is bound any more in the VkCommandBuffer. False: the draw is left out, `why` says for what reason.
bool place_locked(MlrMTLRenderCommandEncoder* enc, std::string& why) {
    MlrMTLCommandBuffer* cb = enc->cmd_buf;
    MlrMTLRenderCommandEncoder* root = root_of(enc);
    bool open = false, due = false;
    if (State* s = cb->mesh_work) {
        std::lock_guard lock(s->mtx);
        open = s->open;
        due = s->open && std::exchange(s->barrier_due, false);
    }
    if (open && !due) return true;
    if (enc != root || root->mesh_again == VK_NULL_HANDLE) {
        const char* const what = enc != root ? "a parallel encoder" : "its contents are not stored";
        if (open) {
            if (log_first_time("mesh fallback barrier")) {
                MLR_LOGW(kTag, "Mesh draws as compute work: a barrier in front of a mesh draw in a pass that cannot be ended (%s): "
                         "the draw's functions see memory as it was when the pass began", what);
            }
            std::lock_guard lock(cb->mesh_work->mtx);
            cb->mesh_work->wait_due = true;  // what other draws' functions wrote it does see
            return true;
        }
        why = std::string("no place for its compute work in front of the pass, which cannot be ended (") + what +
              "); the next such pass keeps one";
        return false;
    }
    if (enc->vis_active) {  // a query cannot go on in another pass: its slot says "visible"
        vis_draw_left_out(enc);
        vis_end_active_locked(enc);
    }
    vkCmdEndRenderPass(cb->cmd);
    close_locked(cb);
    const bool opened = open_locked(cb);
    VkRenderPassBeginInfo bi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    bi.renderPass = root->mesh_again;
    bi.framebuffer = root->active_fb;
    bi.renderArea = root->overlap_area;
    vkCmdBeginRenderPass(cb->cmd, &bi, VK_SUBPASS_CONTENTS_INLINE);
    root->active_render_pass = root->mesh_again;
    root->joined = root->overlapping = false;
    if (pass_overlap::on()) cb->overlap_chain.pass_began(false);
    g_ended_for.fetch_add(1, std::memory_order_relaxed);
    if (!opened) why = "no command buffer for its compute work";
    return opened;
}

struct Drawn {  // where a draw reads
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceSize head_at = 0;
    uint64_t head = 0;
};
// The compute work of a draw joins the place that is kept. `pc`: what both functions are given. `args`: address of the number of
// threadgroups, 0 = `groups`.
bool add_draw(MlrMTLRenderCommandEncoder* enc, const std::shared_ptr<Made>& made, const PushConstantsData& pc,
              const uint64_t (&groups)[3], uint64_t args, Drawn& out, std::string& why) {
    const bool object = made->stage[0] != nullptr;
    const uint32_t all = args ? 0 : static_cast<uint32_t>(groups[0] * groups[1] * groups[2]);
    constexpr uint32_t kHeadUnits = sizeof(MeshDrawHead) / 16;
    const uint64_t asked = kHeadUnits + uint64_t{all} * (object ? kMeshObjectUnits + made->payload_units : kMeshRecordUnits);
    if (asked * 16 > MeshArenaSize::kMost) {
        why = "no memory for " + std::to_string(asked / 65536) + " MiB of tables";
        return false;
    }
    const uint32_t units = static_cast<uint32_t>(asked);
    State* s = enc->cmd_buf->mesh_work;
    std::lock_guard lock(s->mtx);
    Arena* a = s->arenas.empty() ? nullptr : s->arenas.back();
    if (!a || units > a->end - a->used) {
        a = take_arena(static_cast<uint64_t>(units) * 16 + sizeof(MeshArenaHead));
        if (!a) {
            why = "no memory for " + std::to_string(units / 64) + " KiB of tables";
            return false;
        }
        s->arenas.push_back(a);
    }
    const uint32_t at = a->used;
    a->used += units;
    a->head().used = a->used;  // the GPU begins after the commit
    MeshDrawHead h;
    h.arena = a->buf.device_address;
    h.corners = made->corners;
    h.flags = made->flags | (object ? kMeshHeadObject : 0);
    h.prim_bytes = made->prim_bytes;
    h.payload_units = made->payload_units;
    h.app_args = args;
    if (!args) {
        for (int i = 0; i < 3; ++i) h.grid[i] = static_cast<uint32_t>(groups[i]);
        h.groups = all;
        (object ? h.objects_at : h.records_at) = at + kHeadUnits;
        if (!object) h.meshes = all;
    }
    out.buffer = a->buf.buffer;
    out.head_at = VkDeviceSize{at} * 16;
    out.head = a->buf.device_address + out.head_at;
    std::memcpy(static_cast<uint8_t*>(a->buf.mapped) + out.head_at, &h, sizeof(h));

    Job& j = s->jobs.emplace_back();
    j.made = made;
    j.pc = pc;
    static_assert(offsetof(PushConstantsData, fs_args_bda) == kMeshHeadMember * 8 && kMeshHeadPush == kMeshHeadMember * 8);
    j.pc.fs_args_bda = out.head;
    j.buffer = out.buffer;
    j.head_at = out.head_at;
    for (int i = 0; i < 3; ++i) j.groups[i] = static_cast<uint32_t>(groups[i]);
    j.indirect = args != 0;
    j.waits = std::exchange(s->wait_due, false);
    g_draws.fetch_add(1, std::memory_order_relaxed);
    return true;
}

// The draw itself: its pipeline and push constants are set.
void draw_locked(MlrMTLRenderCommandEncoder* enc, const Made& made, const Drawn& d) {
    VkCommandBuffer cmd = enc->rec->cmd;
    const VkDeviceSize start = 0;
    if (made.fetches) vkCmdBindVertexBuffers(cmd, 0, 1, &d.buffer, &start);
    vkCmdBindIndexBuffer(cmd, d.buffer, 0, VK_INDEX_TYPE_UINT32);
    enc->ib_cache_valid = false;
    vkCmdDrawIndexedIndirect(cmd, d.buffer, d.head_at + offsetof(MeshDrawHead, draw), 1, sizeof(VkDrawIndexedIndirectCommand));
}

}  // namespace mesh_fallback
