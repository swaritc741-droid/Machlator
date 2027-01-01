// metal_runtime.cpp, part: Vulkan call accounting and the frame pacing log.
// Thunks counting Vulkan calls and driver time, CPU thread statistics, alloc_log, log_frame_pacing.
// Included by metal_runtime.cpp inside its anonymous namespace, at this point of the file: one translation unit,
// so everything above in metal_runtime.cpp and its earlier parts is visible here (docs/runtime-audit.md,
// phase 5: split without changing the compiled code).

// --- Vulkan call accounting (performance diagnostics) ----------------------------------------------------------
// Every vk* entry point below is replaced by a thunk that counts calls (per window, per frame in the log) and, for
// the calls that can block or allocate, the CPU time spent inside the driver. State-setting commands also count
// redundant calls: the same pipeline / viewport / scissor / descriptor set / index buffer as the previous call on the
// same command buffer (tracked per recording thread), i.e. work the runtime could skip.
#define MLR_VK_COUNTED(X)                                                                                         \
    X(vkCmdBeginRenderPass, 0) X(vkCmdEndRenderPass, 0) X(vkCmdExecuteCommands, 0) X(vkCmdBindVertexBuffers, 0)  \
    X(vkCmdBlitImage, 0) X(vkCmdClearColorImage, 0) X(vkCmdClearDepthStencilImage, 0) X(vkCmdCopyBuffer, 0)      \
    X(vkCmdCopyBufferToImage, 0) X(vkCmdCopyImage, 0) X(vkCmdCopyImageToBuffer, 0) X(vkCmdDispatch, 0)           \
    X(vkCmdDispatchIndirect, 0) X(vkCmdDraw, 0) X(vkCmdDrawIndexed, 0) X(vkCmdDrawIndexedIndirect, 0)            \
    X(vkCmdDrawIndirect, 0) X(vkCmdFillBuffer, 0) X(vkCmdPipelineBarrier, 0) X(vkCmdSetBlendConstants, 0)        \
    X(vkCmdSetDepthBias, 0) X(vkCmdSetStencilCompareMask, 0) X(vkCmdSetStencilReference, 0)                      \
    X(vkCmdSetStencilWriteMask, 0) X(vkCmdWriteTimestamp, 0) X(vkCmdResetQueryPool, 0) X(vkQueueSubmit, 1)       \
    X(vkQueuePresentKHR, 1) X(vkAcquireNextImageKHR, 1) X(vkWaitForFences, 1) X(vkGetFenceStatus, 1)             \
    X(vkResetFences, 1) X(vkDeviceWaitIdle, 1) X(vkQueueWaitIdle, 1) X(vkAllocateMemory, 1) X(vkFreeMemory, 1)   \
    X(vkMapMemory, 1) X(vkCreateBuffer, 1) X(vkDestroyBuffer, 1) X(vkCreateImage, 1) X(vkDestroyImage, 1)        \
    X(vkCreateImageView, 1) X(vkDestroyImageView, 1) X(vkCreateFramebuffer, 1) X(vkCreateRenderPass, 1)          \
    X(vkCreateGraphicsPipelines, 1) X(vkCreateComputePipelines, 1) X(vkUpdateDescriptorSets, 1)                  \
    X(vkAllocateDescriptorSets, 1) X(vkAllocateCommandBuffers, 1) X(vkFreeCommandBuffers, 1)                    \
    X(vkBeginCommandBuffer, 1) X(vkEndCommandBuffer, 1) X(vkCreateFence, 1) X(vkDestroyFence, 1)                 \
    X(vkCreateSemaphore, 1) X(vkDestroySemaphore, 1) X(vkGetQueryPoolResults, 1) X(vkCreateSampler, 1)
// Hand-written thunks (redundancy checks); index after the generic ones.
#define MLR_VK_STATEFUL(X) \
    X(vkCmdBindPipeline) X(vkCmdSetViewport) X(vkCmdSetScissor) X(vkCmdBindDescriptorSets) X(vkCmdBindIndexBuffer) X(vkCmdPushConstants)

enum VkCallId : size_t {
#define MLR_VK_ENUM(name, timed) kVc_##name,
    MLR_VK_COUNTED(MLR_VK_ENUM)
#undef MLR_VK_ENUM
#define MLR_VK_ENUM2(name) kVc_##name,
    MLR_VK_STATEFUL(MLR_VK_ENUM2)
#undef MLR_VK_ENUM2
    kVcCount
};
constexpr const char* kVkCallNames[kVcCount] = {
#define MLR_VK_NAME(name, timed) #name,
    MLR_VK_COUNTED(MLR_VK_NAME)
#undef MLR_VK_NAME
#define MLR_VK_NAME2(name) #name,
    MLR_VK_STATEFUL(MLR_VK_NAME2)
#undef MLR_VK_NAME2
};
// Counters are per thread: until 0.1.95 every Vulkan call of every recording thread did an atomic add on one shared
// array (neighbouring counters on the same cache lines), so seven threads recording ~17k calls per frame kept those
// lines bouncing between cores -- the diagnostics slowed down exactly what they measured. Each thread now writes
// its own block (single writer: plain load + store); the log line sums the blocks.
struct VkCallCounters {
    std::array<std::atomic<uint64_t>, kVcCount> n{}, ns{}, redundant{}, max_ns{};
};
std::mutex g_vk_counters_mtx;
std::vector<VkCallCounters*> g_vk_counters;  // one per thread that ever recorded; never freed
bool g_vk_thunks_installed = false;

VkCallCounters& vk_counters() {
    thread_local VkCallCounters* t = nullptr;
    if (!t) {
        t = new VkCallCounters();
        std::lock_guard lock(g_vk_counters_mtx);
        g_vk_counters.push_back(t);
    }
    return *t;
}
inline void bump(std::atomic<uint64_t>& c, uint64_t d = 1) {
    c.store(c.load(std::memory_order_relaxed) + d, std::memory_order_relaxed);
}

// The freed memory malloc still keeps goes back to the system, on a thread of its own: bionic's M_PURGE at most every
// 10 s, its whole-heap M_PURGE_ALL (Android 14) at most every 60 s. Called when little memory is left (the perf log's
// check, MemAvailable under 1 GiB) and from Android's onTrimMemory. Before 0.4.14 freed memory went back only at
// malloc's own pace, and the vendor's memory manager killed the game in a level load first (RoboCop, MemAvailable
// 389 MiB). Rate-limited because purges hold the heap lock: a Baldur's Gate 3 Android port saw 1.7-4.5 s stalls when
// it purged at every onTrimMemory (about every second). How long each purge took is logged.
void purge_malloc_heap(const char* why, long avail_mib) {
    static std::atomic<bool> s_busy{false};
    static std::atomic<int64_t> s_last_ns{0}, s_last_all_ns{0};
    const int64_t now = vk::VkContext::now_ns();
    if (now - s_last_ns.load(std::memory_order_relaxed) < 10'000'000'000LL) return;
    if (s_busy.exchange(true, std::memory_order_acq_rel)) return;
    s_last_ns.store(now, std::memory_order_relaxed);
    const bool all = now - s_last_all_ns.load(std::memory_order_relaxed) >= 60'000'000'000LL;
    if (all) s_last_all_ns.store(now, std::memory_order_relaxed);
    std::thread([why, avail_mib, all] {
        constexpr int kPurge = -101;     // M_PURGE
        constexpr int kPurgeAll = -104;  // M_PURGE_ALL (Android 14; 0 before it)
        const auto anon_kb = [] {
            long kb = 0;
            if (FILE* s = std::fopen("/proc/self/status", "re")) {
                char l[128];
                while (std::fgets(l, sizeof(l), s)) {
                    if (std::sscanf(l, "RssAnon: %ld", &kb) == 1) break;
                }
                std::fclose(s);
            }
            return kb;
        };
        const long before = anon_kb();
        const int64_t t0 = vk::VkContext::now_ns();
        darwin::zone_blocks_trim();
#ifdef __ANDROID__
        int rc = all ? mallopt(kPurgeAll, 0) : 0;
        const bool did_all = rc == 1;
        if (!did_all) rc = mallopt(kPurge, 0);
        const char* how = did_all ? "M_PURGE_ALL" : "M_PURGE";
#else
        // glibc has no M_PURGE: malloc_trim gives back the free pages of every arena.
        (void)kPurge;
        (void)kPurgeAll;
        const int rc = malloc_trim(0);
        const char* how = "malloc_trim";
#endif
        const int64_t ms = (vk::VkContext::now_ns() - t0) / 1'000'000;
        const long after = anon_kb();
        static std::atomic<uint32_t> s_logged{0};
        const uint32_t n = s_logged.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 16 || (n & (n - 1)) == 0 || ms >= 200) {
            MLR_LOGI(kTag, "Memory: malloc's free memory given back (%s, #%u; %s; MemAvailable %ld MiB): %lld ms, rc %d, "
                     "anonymous resident %ld -> %ld MiB", why, n, how, avail_mib,
                     static_cast<long long>(ms), rc, before >> 10, after >> 10);
        }
        s_busy.store(false, std::memory_order_release);
    }).detach();
}

template <size_t I, bool Timed, typename R, typename... A>
struct VkThunk {
    static inline R(VKAPI_PTR* orig)(A...) = nullptr;
    struct Timer {
        int64_t t0;
        VkCallCounters* c;
        ~Timer() {
            const uint64_t d = static_cast<uint64_t>(mono_now_ns() - t0);
            bump(c->ns[I], d);
            if (d > c->max_ns[I].load(std::memory_order_relaxed)) c->max_ns[I].store(d, std::memory_order_relaxed);
        }
    };
    static R VKAPI_PTR call(A... a) {
        VkCallCounters& c = vk_counters();
        bump(c.n[I]);
        if constexpr (Timed) {
            Timer t{mono_now_ns(), &c};
            return orig(a...);
        } else {
            return orig(a...);
        }
    }
};
template <size_t I, bool Timed, typename R, typename... A>
void install_vk_thunk(R(VKAPI_PTR*& p)(A...)) {
    if (!p) return;
    VkThunk<I, Timed, R, A...>::orig = p;
    p = &VkThunk<I, Timed, R, A...>::call;
}

// Last state sent to the command buffer this thread recorded into last.
struct VkRecState {
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkPipeline pipe[2]{};  // graphics, compute
    VkViewport vp{};
    VkRect2D sc{};
    bool vp_valid = false, sc_valid = false;
    uint64_t ds_hash[2]{};
    VkBuffer ib = VK_NULL_HANDLE;
    VkDeviceSize ib_off = 0;
    VkIndexType ib_type = VK_INDEX_TYPE_MAX_ENUM;
    uint64_t pc_hash = 0;
};
VkRecState& rec_state(VkCommandBuffer cmd) {
    thread_local VkRecState s;
    if (s.cmd != cmd) s = VkRecState{cmd};
    return s;
}
PFN_vkCmdBindPipeline g_orig_bind_pipeline = nullptr;
PFN_vkCmdSetViewport g_orig_set_viewport = nullptr;
PFN_vkCmdSetScissor g_orig_set_scissor = nullptr;
PFN_vkCmdBindDescriptorSets g_orig_bind_ds = nullptr;
PFN_vkCmdBindIndexBuffer g_orig_bind_ib = nullptr;
PFN_vkCmdPushConstants g_orig_push_constants = nullptr;
void count_call(size_t i, bool redundant) {
    VkCallCounters& c = vk_counters();
    bump(c.n[i]);
    if (redundant) bump(c.redundant[i]);
}
// Eight bytes per step (the push-constant block is hashed on every draw; byte-wise FNV took 168 multiplies).
uint64_t fnv_bytes(uint64_t h, const void* p, size_t n) {
    const auto* b = static_cast<const uint8_t*>(p);
    while (n >= 8) {
        uint64_t w;
        std::memcpy(&w, b, 8);
        h = (h ^ w) * 0x9E3779B97F4A7C15ULL;
        h ^= h >> 29;
        b += 8;
        n -= 8;
    }
    for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 1099511628211ULL;
    return h;
}
void VKAPI_PTR thunk_bind_pipeline(VkCommandBuffer cmd, VkPipelineBindPoint bp, VkPipeline p) {
    VkRecState& s = rec_state(cmd);
    const int k = bp == VK_PIPELINE_BIND_POINT_COMPUTE ? 1 : 0;
    count_call(kVc_vkCmdBindPipeline, s.pipe[k] == p);
    s.pipe[k] = p;
    g_orig_bind_pipeline(cmd, bp, p);
}
void VKAPI_PTR thunk_set_viewport(VkCommandBuffer cmd, uint32_t first, uint32_t n, const VkViewport* v) {
    VkRecState& s = rec_state(cmd);
    const bool same = first == 0 && n == 1 && s.vp_valid && std::memcmp(&s.vp, v, sizeof(VkViewport)) == 0;
    count_call(kVc_vkCmdSetViewport, same);
    if (first == 0 && n >= 1) {
        s.vp = v[0];
        s.vp_valid = true;
    }
    g_orig_set_viewport(cmd, first, n, v);
}
void VKAPI_PTR thunk_set_scissor(VkCommandBuffer cmd, uint32_t first, uint32_t n, const VkRect2D* r) {
    VkRecState& s = rec_state(cmd);
    const bool same = first == 0 && n == 1 && s.sc_valid && std::memcmp(&s.sc, r, sizeof(VkRect2D)) == 0;
    count_call(kVc_vkCmdSetScissor, same);
    if (first == 0 && n >= 1) {
        s.sc = r[0];
        s.sc_valid = true;
    }
    g_orig_set_scissor(cmd, first, n, r);
}
void VKAPI_PTR thunk_bind_ds(VkCommandBuffer cmd, VkPipelineBindPoint bp, VkPipelineLayout layout, uint32_t first,
                             uint32_t n, const VkDescriptorSet* sets, uint32_t ndyn, const uint32_t* dyn) {
    VkRecState& s = rec_state(cmd);
    const int k = bp == VK_PIPELINE_BIND_POINT_COMPUTE ? 1 : 0;
    uint64_t h = 1469598103934665603ULL;
    h = fnv_bytes(h, &layout, sizeof(layout));
    h = fnv_bytes(h, &first, sizeof(first));
    h = fnv_bytes(h, sets, sizeof(VkDescriptorSet) * n);
    if (ndyn) h = fnv_bytes(h, dyn, sizeof(uint32_t) * ndyn);
    count_call(kVc_vkCmdBindDescriptorSets, s.ds_hash[k] == h);
    s.ds_hash[k] = h;
    g_orig_bind_ds(cmd, bp, layout, first, n, sets, ndyn, dyn);
}
void VKAPI_PTR thunk_bind_ib(VkCommandBuffer cmd, VkBuffer b, VkDeviceSize off, VkIndexType t) {
    VkRecState& s = rec_state(cmd);
    count_call(kVc_vkCmdBindIndexBuffer, s.ib == b && s.ib_off == off && s.ib_type == t);
    s.ib = b;
    s.ib_off = off;
    s.ib_type = t;
    g_orig_bind_ib(cmd, b, off, t);
}
void VKAPI_PTR thunk_push_constants(VkCommandBuffer cmd, VkPipelineLayout layout, VkShaderStageFlags st, uint32_t off,
                                    uint32_t size, const void* data) {
    VkRecState& s = rec_state(cmd);
    uint64_t h = fnv_bytes(1469598103934665603ULL, &layout, sizeof(layout));
    h = fnv_bytes(h, &st, sizeof(st));
    h = fnv_bytes(h, &off, sizeof(off));
    h = fnv_bytes(h, data, size);
    count_call(kVc_vkCmdPushConstants, s.pc_hash == h);
    s.pc_hash = h;
    g_orig_push_constants(cmd, layout, st, off, size, data);
}

// Once, after the device exists (performance diagnostics only). The pointers are swapped while no other thread
// records yet; a racing call would still reach the driver through either pointer.
void install_vk_call_accounting() {
    if (g_vk_thunks_installed) return;
    g_vk_thunks_installed = true;
#define MLR_VK_INSTALL(name, timed) install_vk_thunk<kVc_##name, (timed) != 0>(name);
    MLR_VK_COUNTED(MLR_VK_INSTALL)
#undef MLR_VK_INSTALL
    if (vkCmdBindPipeline) { g_orig_bind_pipeline = vkCmdBindPipeline; vkCmdBindPipeline = &thunk_bind_pipeline; }
    if (vkCmdSetViewport) { g_orig_set_viewport = vkCmdSetViewport; vkCmdSetViewport = &thunk_set_viewport; }
    if (vkCmdSetScissor) { g_orig_set_scissor = vkCmdSetScissor; vkCmdSetScissor = &thunk_set_scissor; }
    if (vkCmdBindDescriptorSets) { g_orig_bind_ds = vkCmdBindDescriptorSets; vkCmdBindDescriptorSets = &thunk_bind_ds; }
    if (vkCmdBindIndexBuffer) { g_orig_bind_ib = vkCmdBindIndexBuffer; vkCmdBindIndexBuffer = &thunk_bind_ib; }
    // With push constant reuse the draws' pushes go through g_pc_send and the others through vkCmdPushConstants (which
    // ends in g_pc_send): counting at g_pc_send sees each push that reaches the driver once.
    if (g_pc_send) {
        g_orig_push_constants = g_pc_send;
        g_pc_send = &thunk_push_constants;
    } else if (vkCmdPushConstants) {
        g_orig_push_constants = vkCmdPushConstants;
        vkCmdPushConstants = &thunk_push_constants;
    }
    MLR_LOGI(kTag, "Vulkan call accounting installed (%zu entry points): per-frame counts in the \"Vulkan calls\" lines",
             static_cast<size_t>(kVcCount));
}

// Per-frame Vulkan call counts of the window: commands sorted by count (with the redundant share), then the calls
// that cost the most CPU time inside the driver.
void log_vk_call_window(double secs, uint64_t frames) {
    if (!g_vk_thunks_installed) return;
    static std::array<uint64_t, kVcCount> s_prev_n{}, s_prev_ns{}, s_prev_red{};
    struct Row {
        size_t i;
        uint64_t n, ns, red, max_ns;
    };
    std::vector<Row> rows;
    uint64_t total = 0;
    std::vector<VkCallCounters*> blocks;
    {
        std::lock_guard lock(g_vk_counters_mtx);
        blocks = g_vk_counters;
    }
    for (size_t i = 0; i < kVcCount; ++i) {
        uint64_t n = 0, ns = 0, red = 0, mx = 0;
        for (VkCallCounters* c : blocks) {
            n += c->n[i].load(std::memory_order_relaxed);
            ns += c->ns[i].load(std::memory_order_relaxed);
            red += c->redundant[i].load(std::memory_order_relaxed);
            // The owner may store a new maximum between the read and the reset: that one sample is lost.
            mx = std::max(mx, c->max_ns[i].exchange(0, std::memory_order_relaxed));
        }
        Row r{i, n - s_prev_n[i], ns - s_prev_ns[i], red - s_prev_red[i], mx};
        s_prev_n[i] = n;
        s_prev_ns[i] = ns;
        s_prev_red[i] = red;
        total += r.n;
        if (r.n) rows.push_back(r);
    }
    const double f = static_cast<double>(std::max<uint64_t>(1, frames));
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.n > b.n; });
    std::string line;
    char buf[160];
    for (const Row& r : rows) {
        if (r.red) {
            std::snprintf(buf, sizeof(buf), " %s=%.1f(redundant %.0f%%)", kVkCallNames[r.i] + 2,
                          static_cast<double>(r.n) / f, 100.0 * static_cast<double>(r.red) / static_cast<double>(r.n));
        } else {
            std::snprintf(buf, sizeof(buf), " %s=%.1f", kVkCallNames[r.i] + 2, static_cast<double>(r.n) / f);
        }
        line += buf;
    }
    MLR_LOGI(kTag, "Vulkan calls %.1fs per frame (%.0f total):%s", secs, static_cast<double>(total) / f, line.c_str());
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.ns > b.ns; });
    line.clear();
    for (size_t k = 0; k < rows.size() && k < 12 && rows[k].ns; ++k) {
        const Row& r = rows[k];
        std::snprintf(buf, sizeof(buf), " %s=%.2f ms/frame (%.1f/frame, avg %.0f us, max %.1f ms)",
                      kVkCallNames[r.i] + 2, static_cast<double>(r.ns) * 1e-6 / f, static_cast<double>(r.n) / f,
                      static_cast<double>(r.ns) * 1e-3 / static_cast<double>(r.n), static_cast<double>(r.max_ns) * 1e-6);
        line += buf;
    }
    if (!line.empty()) MLR_LOGI(kTag, "Vulkan CPU time in driver %.1fs:%s", secs, line.c_str());
}

// Per-thread CPU use of the process over the window (/proc/self/task/*/stat utime+stime), the busiest threads with
// their names, and the global recording lock (g_vk_cmd_mtx): who holds it, who waits on it. Called by one thread only
// (stage0::sampler_main), which keeps the figures of the window before.
void log_cpu_threads_window(double secs, uint64_t frames) {
    struct ThreadCpu {
        uint64_t ticks = 0;
        std::string name;
    };
    static std::unordered_map<int, uint64_t> s_prev;
    static const long hz = sysconf(_SC_CLK_TCK) > 0 ? sysconf(_SC_CLK_TCK) : 100;
    std::vector<std::pair<int, ThreadCpu>> cur;
    std::unordered_map<int, uint64_t> next;
    std::error_code ec;
    for (const auto& de : std::filesystem::directory_iterator("/proc/self/task", ec)) {
        const std::string tid_s = de.path().filename().string();
        const int tid = std::atoi(tid_s.c_str());
        if (tid <= 0) continue;
        FILE* fp = std::fopen((de.path() / "stat").c_str(), "r");
        if (!fp) continue;
        char sb[1024];
        const size_t n = std::fread(sb, 1, sizeof(sb) - 1, fp);
        std::fclose(fp);
        sb[n] = 0;
        const char* lp = std::strchr(sb, '(');
        const char* rp = std::strrchr(sb, ')');
        if (!lp || !rp || rp < lp) continue;
        ThreadCpu tc;
        tc.name.assign(lp + 1, rp);
        // Fields after ")": state(3) ppid pgrp session tty tpgid flags minflt cminflt majflt cmajflt utime(14) stime(15)
        unsigned long long ut = 0, st = 0;
        if (std::sscanf(rp + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &ut, &st) != 2) continue;
        const uint64_t t = ut + st;
        next[tid] = t;
        auto it = s_prev.find(tid);
        tc.ticks = it != s_prev.end() ? t - std::min(t, it->second) : t;
        cur.emplace_back(tid, std::move(tc));
    }
    s_prev.swap(next);
    uint64_t total = 0;
    for (const auto& c : cur) total += c.second.ticks;
    std::sort(cur.begin(), cur.end(), [](const auto& a, const auto& b) { return a.second.ticks > b.second.ticks; });
    const double tick_pct = 100.0 / (static_cast<double>(hz) * secs);  // % of one core per tick
    std::string line;
    char buf[128];
    for (size_t i = 0; i < cur.size() && i < 10; ++i) {
        if (!cur[i].second.ticks) break;
        std::snprintf(buf, sizeof(buf), " %s(%d)=%.0f%%", cur[i].second.name.c_str(), cur[i].first,
                      static_cast<double>(cur[i].second.ticks) * tick_pct);
        line += buf;
    }
    MLR_LOGI(kTag, "CPU threads %.1fs: process %.2f cores over %zu threads | busiest (%% of one core):%s", secs,
             static_cast<double>(total) * tick_pct / 100.0, cur.size(), line.c_str());

    // Where the rest of those threads' time goes. "elsewhere": waits in the graphics driver, for a mutex, a file or a core.
    static const bool s_counts = (darwin::set_count_waits(true), true);
    (void)s_counts;
    std::unordered_map<int, darwin::ThreadWaits> waits;
    for (const darwin::ThreadWaits& t : darwin::take_thread_waits()) waits.emplace(t.tid, t);
    const double per_frame = static_cast<double>(std::max<uint64_t>(1, frames));
    const auto name_of = [&](int tid) {
        for (const auto& [id, t] : cur) {
            if (id == tid) return t.name + "(" + std::to_string(tid) + ")";
        }
        return "(" + std::to_string(tid) + ")";
    };
    for (size_t i = 0, shown = 0; i < cur.size() && shown < 5 && cur[i].second.ticks; ++i) {
        const auto it = waits.find(cur[i].first);
        if (it == waits.end()) continue;
        ++shown;
        darwin::ThreadWaits& t = it->second;
        const double works = static_cast<double>(cur[i].second.ticks) * 1000.0 / static_cast<double>(hz) / per_frame;
        double rest = secs * 1000.0 / per_frame - works;
        std::string what;
        static constexpr const char* kKind[darwin::kWaitKinds] = {"semaphores", "condition variables", "sleeps by the clock", "run loop",
                                                                  "showing the picture"};
        for (size_t k = 0; k < darwin::kWaitKinds; ++k) {
            if (!t.count[k]) continue;
            const double ms = static_cast<double>(t.ns[k]) * 1e-6 / per_frame;
            rest -= ms;
            std::snprintf(buf, sizeof(buf), " | %s %.2f in %.1f", kKind[k], ms, static_cast<double>(t.count[k]) / per_frame);
            what += buf;
        }
        std::sort(std::begin(t.by), std::end(t.by), [](const auto& a, const auto& b) { return a.ns > b.ns; });
        std::string by;
        for (size_t k = 0; k < 3 && t.by[k].tid; ++k) {
            std::snprintf(buf, sizeof(buf), " %s %.2f", name_of(t.by[k].tid).c_str(), static_cast<double>(t.by[k].ns) * 1e-6 / per_frame);
            by += buf;
        }
        MLR_LOGI(kTag, "Thread waits %.1fs, ms per frame of %.1f: %s works %.2f%s | elsewhere %.2f%s%s", secs, secs * 1000.0 / per_frame,
                 name_of(cur[i].first).c_str(), works, what.c_str(), std::max(0.0, rest), by.empty() ? "" : " | ended by", by.c_str());
    }

    // g_vk_cmd_mtx: exclusive mode -- share of wall time held (1.00 = a single-threaded bottleneck) and waits; shared
    // (recording) mode -- acquisitions, recording time summed over threads, and waits (behind an exclusive holder).
    // Counters per thread slot (ThreadStatSlot), summed here; slot kThreadStatSlots is the shared overflow slot.
    struct LRow {
        int tid;
        uint64_t acq[kLockModes], cont[kLockModes], wait[kLockModes], hold[kLockModes];
        uint64_t site[kExSiteCount];
    };
    static std::array<LRow, kThreadStatSlots + 1> s_lprev{};
    const int nslots = thread_stat_slots_used();
    LRow tot{};
    std::vector<LRow> lrows;
    for (int i = 0; i <= kThreadStatSlots; ++i) {
        if (i < kThreadStatSlots && i >= nslots) continue;
        const ThreadStatSlot& ts = i < kThreadStatSlots ? g_thread_stats[static_cast<size_t>(i)] : g_thread_stat_overflow;
        LRow& prev = s_lprev[static_cast<size_t>(i)];
        LRow d{};
        d.tid = ts.tid.load(std::memory_order_relaxed);
        for (uint32_t m = 0; m < kLockModes; ++m) {
            const uint64_t a = ts.acq[m].load(std::memory_order_relaxed), c = ts.contended[m].load(std::memory_order_relaxed);
            const uint64_t w = ts.wait_ns[m].load(std::memory_order_relaxed), h = ts.hold_ns[m].load(std::memory_order_relaxed);
            d.acq[m] = a - prev.acq[m];
            d.cont[m] = c - prev.cont[m];
            d.wait[m] = w - prev.wait[m];
            d.hold[m] = h - prev.hold[m];
            prev.acq[m] = a;
            prev.cont[m] = c;
            prev.wait[m] = w;
            prev.hold[m] = h;
            tot.acq[m] += d.acq[m];
            tot.cont[m] += d.cont[m];
            tot.wait[m] += d.wait[m];
            tot.hold[m] += d.hold[m];
        }
        for (uint32_t s = 0; s < kExSiteCount; ++s) {
            const uint64_t v = ts.ex_site[s].load(std::memory_order_relaxed);
            d.site[s] = v - prev.site[s];
            prev.site[s] = v;
            tot.site[s] += d.site[s];
        }
        if (d.acq[kModeExclusive] + d.acq[kModeShared]) lrows.push_back(d);
    }
    const double wall_ns = secs * 1e9;
    const double f = static_cast<double>(std::max<uint64_t>(1, frames));
    std::unordered_map<int, std::string> names;
    for (const auto& c : cur) names[c.first] = c.second.name;
    auto both = [](const uint64_t (&v)[kLockModes]) { return v[kModeExclusive] + v[kModeShared]; };
    std::sort(lrows.begin(), lrows.end(),
              [&](const LRow& a, const LRow& b) { return both(a.hold) + both(a.wait) > both(b.hold) + both(b.wait); });
    line.clear();
    for (size_t i = 0; i < lrows.size() && i < 8; ++i) {
        const LRow& r = lrows[i];
        auto it = names.find(r.tid);
        std::snprintf(buf, sizeof(buf), " %s(%d): held %.1f ms/frame, waited %.1f ms/frame (%llu waits)",
                      r.tid == 0 ? "other threads" : it != names.end() ? it->second.c_str() : "?", r.tid,
                      static_cast<double>(both(r.hold)) * 1e-6 / f, static_cast<double>(both(r.wait)) * 1e-6 / f,
                      static_cast<unsigned long long>(both(r.cont)));
        line += buf;
    }
    // Exclusive acquisitions by site, busiest first (ExSite).
    std::array<uint32_t, kExSiteCount> order{};
    for (uint32_t s = 0; s < kExSiteCount; ++s) order[s] = s;
    std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) { return tot.site[a] > tot.site[b]; });
    std::string sites;
    for (size_t i = 0; i < order.size() && i < 6 && tot.site[order[i]] != 0; ++i) {
        std::snprintf(buf, sizeof(buf), "%s %s %.1f", sites.empty() ? "" : ",", kExSiteNames[order[i]],
                      static_cast<double>(tot.site[order[i]]) / f);
        sites += buf;
    }
    // Commits by path and the submission-order lock (g_submit_mtx; waits counted on the contended path only).
    static uint64_t s_commit_sh = 0, s_commit_ex = 0, s_subw = 0, s_subw_ns = 0;
    const uint64_t commit_sh = hot_sum(kHotCommitShared), commit_ex = hot_sum(kHotCommitExclusive);
    const uint64_t subw = hot_sum(kHotSubmitWaits), subw_ns = hot_sum(kHotSubmitWaitNs);
    char commits[192];
    std::snprintf(commits, sizeof(commits),
                  "commits %.1f/frame in recording mode, %.1f/frame exclusive; submit-order lock waited %llu x "
                  "(%.2f ms/frame total)",
                  static_cast<double>(commit_sh - s_commit_sh) / f, static_cast<double>(commit_ex - s_commit_ex) / f,
                  static_cast<unsigned long long>(subw - s_subw), static_cast<double>(subw_ns - s_subw_ns) * 1e-6 / f);
    s_commit_sh = commit_sh;
    s_commit_ex = commit_ex;
    s_subw = subw;
    s_subw_ns = subw_ns;
    MLR_LOGI(kTag, "Recording lock %.1fs (%s mode, %s): exclusive %.0f locks/frame, held %.0f%% of wall time (%.1f "
             "ms/frame), contended %llu x (waited %.1f ms/frame total); recording (shared) %.0f locks/frame, %.1f "
             "ms/frame recorded over all threads, waited %llu x (%.1f ms/frame total); %s; %llu command pools "
             "created | exclusive by site (locks/frame):%s | per thread (both modes):%s",
             secs, legacy_recording_lock() ? "legacy" : "shared commits",
             g_vk_cmd_mtx.legacy_rwlock() ? "rwlock" : "per-thread readers",
             static_cast<double>(tot.acq[kModeExclusive]) / f,
             100.0 * static_cast<double>(tot.hold[kModeExclusive]) / wall_ns,
             static_cast<double>(tot.hold[kModeExclusive]) * 1e-6 / f,
             static_cast<unsigned long long>(tot.cont[kModeExclusive]),
             static_cast<double>(tot.wait[kModeExclusive]) * 1e-6 / f, static_cast<double>(tot.acq[kModeShared]) / f,
             static_cast<double>(tot.hold[kModeShared]) * 1e-6 / f, static_cast<unsigned long long>(tot.cont[kModeShared]),
             static_cast<double>(tot.wait[kModeShared]) * 1e-6 / f, commits,
             static_cast<unsigned long long>(g_stat_cmd_pools_created.load(std::memory_order_relaxed)),
             sites.empty() ? " none" : sites.c_str(), line.c_str());

    // Frames-in-flight waits of the game (dispatch_semaphore_wait that blocked) and render pass shape.
    static uint64_t s_sw = 0, s_sns = 0;
    uint64_t sw = 0, sns = 0;
    darwin_dispatch_semaphore_stats(&sw, &sns);
    static uint64_t s_rp[7]{};
    const uint64_t rp[7] = {g_stat_rp_begun.load(std::memory_order_relaxed), g_stat_rp_atts.load(std::memory_order_relaxed),
                            g_stat_rp_att_load.load(std::memory_order_relaxed),
                            g_stat_rp_att_clear.load(std::memory_order_relaxed),
                            g_stat_rp_att_store.load(std::memory_order_relaxed),
                            g_stat_rp_b2b_same.load(std::memory_order_relaxed),
                            g_stat_rp_b2b_mergeable.load(std::memory_order_relaxed)};
    double d[7];
    for (int i = 0; i < 7; ++i) {
        d[i] = static_cast<double>(rp[i] - s_rp[i]) / f;
        s_rp[i] = rp[i];
    }
    MLR_LOGI(kTag, "Waits/passes %.1fs: dispatch_semaphore blocked %llu x %.1f ms/frame | render passes/frame %.1f: "
             "attachments %.1f (load %.1f, clear %.1f, store %.1f), back-to-back on the same attachments %.1f "
             "(mergeable, no clear: %.1f)",
             secs, static_cast<unsigned long long>(sw - s_sw), static_cast<double>(sns - s_sns) * 1e-6 / f, d[0], d[1],
             d[2], d[3], d[4], d[5], d[6]);
    s_sw = sw;
    s_sns = sns;
    // Store actions named after the pass began: what the game asked against what was done (all stored).
    {
        static uint64_t s_ls[3][2]{};
        double ls[3][2];
        double all = 0.0;
        for (int a = 0; a < 3; ++a) {
            for (int k = 0; k < 2; ++k) {
                const uint64_t v = g_stat_late_store[a][k].load(std::memory_order_relaxed);
                ls[a][k] = static_cast<double>(v - s_ls[a][k]) / f;
                s_ls[a][k] = v;
                all += ls[a][k];
            }
        }
        if (all > 0.0) {
            MLR_LOGI(kTag, "Late store actions %.1fs per frame: colour drop %.1f / keep %.1f, depth drop %.1f / keep %.1f, "
                     "stencil drop %.1f / keep %.1f | every one is stored (the pass's store operation is fixed when it "
                     "begins): the drops are attachments written to memory for nothing",
                     secs, ls[0][0], ls[0][1], ls[1][0], ls[1][1], ls[2][0], ls[2][1]);
        }
    }
    vis_stats_line(secs);  // the game's occlusion queries (metal_runtime_rec_draw_dispatch.inl)

    // Runtime pipeline barriers by reason (the "Vulkan calls" line counts all CmdPipelineBarrier calls).
    static std::array<uint64_t, kBarSiteCount> s_bar{};
    static uint64_t s_skip = 0;
    double bar_total = 0.0;
    line.clear();
    for (size_t i = 0; i < kBarSiteCount; ++i) {
        const uint64_t v = hot_sum(kHotBarrier0 + static_cast<uint32_t>(i));
        const double per = static_cast<double>(v - s_bar[i]) / f;
        s_bar[i] = v;
        bar_total += per;
        std::snprintf(buf, sizeof(buf), "%s %s=%.1f", i ? "," : "", kBarrierSiteNames[i], per);
        line += buf;
    }
    const uint64_t skip = hot_sum(kHotXferBarriersSkipped);
    // Not vkCmdPipelineBarrier calls, but the same thing to the driver: the two external subpass dependencies of every
    // game render pass (begin_render_pass deps[0] / deps[1]). Turnip applies them as a barrier at vkCmdBeginRenderPass
    // and at vkCmdEndRenderPass (tu_subpass_barrier), and with their access masks that is a clean + invalidate of
    // every cache and a wait for idle. Barriers with no command between them share one flush (tu_emit_cache_flush).
    static uint64_t s_cc[3] = {};
    double cc[3];
    for (uint32_t i = 0; i < 3; ++i) {
        const uint64_t v = hot_sum(kHotCcBarriersSkipped + i);
        cc[i] = static_cast<double>(v - s_cc[i]) / f;
        s_cc[i] = v;
    }
    MLR_LOGI(kTag, "Barriers %.1fs per frame: %.1f counted:%s | blit copies without a barrier (disjoint ranges) %.1f | "
             "compute encoders: %.1f serial, %.1f concurrent, dispatches of those without a barrier %.1f | "
             "plus render pass begin + end dependencies %.1f (not in the count)",
             secs, bar_total, line.c_str(), static_cast<double>(skip - s_skip) / f, cc[1], cc[2], cc[0], 2.0 * d[0]);
    if (sync_test::g_sites.load(std::memory_order_relaxed) != 0 || sync_test::g_serial.load(std::memory_order_relaxed)) {
        static uint64_t s_full = 0;
        const uint64_t full = sync_test::g_full_barriers.load(std::memory_order_relaxed);
        MLR_LOGI(kTag, "SYNC TEST %.1fs per frame: %.1f extra full barriers%s", secs,
                 static_cast<double>(full - s_full) / f,
                 sync_test::g_serial.load(std::memory_order_relaxed) ? ", recording serialized" : "");
        s_full = full;
    }
    {
        static uint64_t s_clamp = 0;
        const uint64_t clamp = hot_sum(kHotDepthClampStates);
        const bool allowed = g_depth_clamp_allowed.load(std::memory_order_relaxed);
        MLR_LOGI(kTag, "Depth clamp %.1fs per frame: %.1f raster states ask for setDepthClipMode:Clamp (%s; static "
                 "clamp pipeline variants built so far: %llu)", secs, static_cast<double>(clamp - s_clamp) / f,
                 !allowed                     ? "ignored by machlator_no_depth_clamp: clipped"
                 : g_dyn_ds.depth_clamp_enable ? "applied"
                 : g_static_depth_clamp        ? "applied through pipeline variants (no dynamic depth clamp)"
                                               : "driver has no depth clamp: clipped",
                 static_cast<unsigned long long>(g_clamp_variants_built.load(std::memory_order_relaxed)));
        s_clamp = clamp;
    }
    {
        // Mesa issue 17166 workaround (init_indexed_draw_split): only while it is on.
        static uint64_t s_sd = 0, s_sc = 0, s_sb = 0, s_sk = 0, s_si = 0;
        const uint64_t sd = hot_sum(kHotSplitDraws), sc = hot_sum(kHotSplitChunks), sb = hot_sum(kHotSplitBarriers);
        const uint64_t sk = hot_sum(kHotSplitKept), si = hot_sum(kHotSplitInstanced);
        if (g_split_threshold != 0) {
            MLR_LOGI(kTag, "Indexed draw split %.1fs: %llu draws above %u indices split into %llu chunks, %llu barriers "
                     "between chunks, %llu of them instanced | left whole: %llu | total since start: %llu split, %llu "
                     "whole", secs, static_cast<unsigned long long>(sd - s_sd), g_split_threshold,
                     static_cast<unsigned long long>(sc - s_sc), static_cast<unsigned long long>(sb - s_sb),
                     static_cast<unsigned long long>(si - s_si), static_cast<unsigned long long>(sk - s_sk),
                     static_cast<unsigned long long>(sd), static_cast<unsigned long long>(sk));
        }
        s_sd = sd;
        s_sc = sc;
        s_sb = sb;
        s_sk = sk;
        s_si = si;
    }
    {
        static uint64_t s_w = 0, s_we = 0, s_pw = 0, s_ps = 0;
        const uint64_t w = ev_order::g_waits.load(std::memory_order_relaxed);
        const uint64_t we = ev_order::g_waits_early.load(std::memory_order_relaxed);
        const uint64_t pw = ev_order::g_plain_waits.load(std::memory_order_relaxed);
        const uint64_t ps = ev_order::g_plain_signals.load(std::memory_order_relaxed);
        static uint64_t s_cl = 0;
        const uint64_t cl = ev_order::g_cpu_late.load(std::memory_order_relaxed);
        MLR_LOGI(kTag, "Event order %.1fs: %llu shared-event waits committed, %llu of them before their signal, %llu "
                 "set later by the CPU | plain MTLEvent: %llu waits, %llu signals: %s", secs,
                 static_cast<unsigned long long>(w - s_w), static_cast<unsigned long long>(we - s_we),
                 static_cast<unsigned long long>(cl - s_cl), static_cast<unsigned long long>(pw - s_pw),
                 static_cast<unsigned long long>(ps - s_ps), mtl_events::take_stats().c_str());
        s_cl = cl;
        s_w = w;
        s_we = we;
        s_pw = pw;
        s_ps = ps;
    }
    // Up to 0.1.127 every binding was its own call (see bind_vertex_buffers_locked).
    static uint64_t s_vbc = 0, s_vbb = 0;
    const uint64_t vbc = hot_sum(kHotVbCalls);
    const uint64_t vbb = hot_sum(kHotVbBindings);
    MLR_LOGI(kTag, "Vertex buffers %.1fs per frame: %.1f bind calls carrying %.1f changed bindings", secs,
             static_cast<double>(vbc - s_vbc) / f, static_cast<double>(vbb - s_vbb) / f);
    s_vbc = vbc;
    s_vbb = vbb;
    // UBO cbuffers (set kUboSet as push descriptors): pushes made, bindings they carried, and pushes a render encoder
    // skipped because set kUboSet already held the same buffers in that command buffer.
    {
        static uint64_t s_up = 0, s_ub = 0, s_us = 0;
        const uint64_t up = hot_sum(kHotUboPushes), ub = hot_sum(kHotUboBindings), us = hot_sum(kHotUboSkipped);
        if (up != s_up || us != s_us) {
            MLR_LOGI(kTag, "UBO push descriptors %.1fs per frame: %.1f pushes carrying %.1f bindings, %.1f skipped (same "
                     "buffers)", secs, static_cast<double>(up - s_up) / f, static_cast<double>(ub - s_ub) / f,
                     static_cast<double>(us - s_us) / f);
        }
        s_up = up;
        s_ub = ub;
        s_us = us;
    }
    // Draw / dispatch push constants sent and left out because the command buffer held the same bytes
    // (push_shared_constants_locked).
    {
        static uint64_t s_ps = 0, s_pk = 0;
        const uint64_t ps = hot_sum(kHotPcSent), pk = hot_sum(kHotPcSkipped);
        if (ps != s_ps || pk != s_pk) {
            MLR_LOGI(kTag, "Push constants %.1fs per frame: %.1f sent, %.1f left out (the same bytes as the command "
                     "buffer holds)%s", secs, static_cast<double>(ps - s_ps) / f, static_cast<double>(pk - s_pk) / f,
                     legacy_record_paths() ? ", Record paths A/B: all sent" : "");
        }
        s_ps = ps;
        s_pk = pk;
    }
    // Draws that read the colours of their own pass, and what stands between them and the others (fetch_order_locked).
    {
        static uint64_t s_fd = 0, s_fw = 0, s_fr = 0;
        const uint64_t fd = hot_sum(kHotFetchDraws), fw = hot_sum(kHotFetchWaitWrites), fr = hot_sum(kHotFetchWaitReads);
        if (fd != s_fd) {
            MLR_LOGI(kTag, "Own frame read %.1fs per frame: %.1f draws read the colours of their pass, %.1f barriers before them, "
                     "%.1f before draws that write after them", secs, static_cast<double>(fd - s_fd) / f,
                     static_cast<double>(fw - s_fw) / f, static_cast<double>(fr - s_fr) / f);
        }
        s_fd = fd;
        s_fw = fw;
        s_fr = fr;
    }
    s_skip = skip;
    // "image layout" by source, and how many uploads continued on the image of the previous upload of their command
    // buffer (their transition pairs could be shared).
    static uint64_t s_lay[kLaySiteCount]{}, s_up = 0, s_up_same = 0;
    double lay[kLaySiteCount];
    for (size_t i = 0; i < kLaySiteCount; ++i) {
        const uint64_t v = g_stat_layout_site[i].load(std::memory_order_relaxed);
        lay[i] = static_cast<double>(v - s_lay[i]) / f;
        s_lay[i] = v;
    }
    const uint64_t up = g_stat_uploads.load(std::memory_order_relaxed);
    const uint64_t up_same = g_stat_uploads_same_image.load(std::memory_order_relaxed);
    MLR_LOGI(kTag, "Image layout barriers %.1fs per frame: buffer->texture uploads %.1f, readbacks %.1f, texture copies "
             "%.1f, mipmap runs %.1f | uploads %.1f/frame, %.1f of them onto the previous upload's image",
             secs, lay[kLaySiteUpload], lay[kLaySiteReadback], lay[kLaySiteTexCopy], lay[kLaySiteMipmap],
             static_cast<double>(up - s_up) / f, static_cast<double>(up_same - s_up_same) / f);
    s_up = up;
    s_up_same = up_same;
    // Texture -> texture copies over the period (counts, not per frame: the rare kinds are the interesting ones).
    static uint64_t s_tc[kTcCount]{};
    unsigned long long tc[kTcCount];
    for (size_t i = 0; i < kTcCount; ++i) {
        const uint64_t v = g_stat_tex_copy[i].load(std::memory_order_relaxed);
        tc[i] = static_cast<unsigned long long>(v - s_tc[i]);
        s_tc[i] = v;
    }
    MLR_LOGI(kTag, "Texture copies %.1fs: region %llu, surfaces %llu, whole %llu (%llu pairing level n with level n+k) | "
             "levels %llu (%llu region/surfaces copies between different levels) | with views %llu | size mismatch "
             "%llu, blits %llu, skipped %llu | uploads into views %llu | uploads into level 0 %llu, into levels 1+ %llu",
             secs, tc[kTcRegion], tc[kTcSurfaces], tc[kTcWhole], tc[kTcShifted], tc[kTcLevels], tc[kTcLevelPairs],
             tc[kTcViews], tc[kTcSizeMismatch], tc[kTcBlit], tc[kTcSkipped], tc[kTcUploadViews], tc[kTcUploadMip0],
             tc[kTcUploadMipN]);
    staging_check::log_period(secs);
    {
        static uint64_t s_n = 0, s_bytes = 0, s_ns = 0, s_covered = 0;
        const uint64_t n = g_stat_upload_n.load(std::memory_order_relaxed);
        const uint64_t bytes = g_stat_upload_bytes.load(std::memory_order_relaxed);
        const uint64_t ns = g_stat_upload_ns.load(std::memory_order_relaxed);
        const uint64_t covered = g_stat_upload_covered.load(std::memory_order_relaxed);
        if (n != s_n) {
            MLR_LOGI(kTag, "Texture uploads %.1fs: replaceRegion %llu x, %.1f MiB, %.1f ms on the game's threads | %llu of them written "
                     "over whole by a later one before the GPU saw them (no copy, buffer used again)",
                     secs, static_cast<unsigned long long>(n - s_n), static_cast<double>(bytes - s_bytes) / (1024.0 * 1024.0),
                     static_cast<double>(ns - s_ns) * 1e-6, static_cast<unsigned long long>(covered - s_covered));
        }
        s_n = n;
        s_bytes = bytes;
        s_ns = ns;
        s_covered = covered;
    }
    if (texture_max_side()) {
        MLR_LOGI(kTag, "Texture size limit %u (run): %llu textures without their largest levels (%.1f MiB of texels left "
                 "out), %llu uploads and %llu copies of such levels left out, %llu copies whose source level was missing",
                 texture_max_side(), static_cast<unsigned long long>(g_stat_tex_cap.load(std::memory_order_relaxed)),
                 static_cast<double>(g_stat_tex_cap_bytes.load(std::memory_order_relaxed)) / (1024.0 * 1024.0),
                 static_cast<unsigned long long>(g_stat_tex_cap_uploads.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_stat_tex_cap_copies.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_stat_tex_cap_holes.load(std::memory_order_relaxed)));
        if (g_spare_bakes.load(std::memory_order_relaxed)) {
            MLR_LOGI(kTag, "Baked textures (run): %llu canvases made smaller, %llu passes into them | %llu compression draws, "
                     "%llu of them left out (the texture goes without the level)",
                     static_cast<unsigned long long>(g_stat_bake_canvases.load(std::memory_order_relaxed)),
                     static_cast<unsigned long long>(g_stat_bake_canvas_passes.load(std::memory_order_relaxed)),
                     static_cast<unsigned long long>(g_stat_bake_draws.load(std::memory_order_relaxed)),
                     static_cast<unsigned long long>(g_stat_bake_spared.load(std::memory_order_relaxed)));
        }
    }

    // CPU read-backs of GPU copies (0.2.15, host_read_*): getBytes: of texture CPU copies, how many found the last copy
    // How large the texture copies are: a copy of a whole screen-sized target costs like a pass, a small one next to
    // nothing. Valheim's log of 2026-12-13 had 18 to 59 region copies a frame and nothing said which kind.
    {
        static uint64_t s_px = 0, s_area[4]{};
        const uint64_t px = g_stat_tex_copy_px.load(std::memory_order_relaxed);
        double a[4];
        double n = 0.0;
        for (int i = 0; i < 4; ++i) {
            const uint64_t v = g_stat_tex_copy_area[i].load(std::memory_order_relaxed);
            a[i] = static_cast<double>(v - s_area[i]) / f;
            s_area[i] = v;
            n += a[i];
        }
        if (n > 0.0) {
            MLR_LOGI(kTag, "Texture copy sizes %.1fs per frame: %.2f megapixels copied in %.1f copies | by area: under 16 K "
                     "pixels %.1f, under 147 K %.1f, under 461 K %.1f, larger (half of 1280x720 and up) %.1f",
                     secs, static_cast<double>(px - s_px) / 1e6 / f, n, a[0], a[1], a[2], a[3]);
        }
        s_px = px;
    }

    // unfinished and waited for it (how long, how many frames after its commit), timed out, or found one uncommitted;
    // contents of copyFromTexture:toBuffer: targets: found the last committed copy unfinished (and waited, since 0.4.29),
    // or with a newer copy recorded but not committed.
    {
        static uint64_t s_r = 0, s_l = 0, s_w = 0, s_fb = 0, s_to = 0, s_u = 0, s_c = 0, s_ce = 0, s_cw = 0, s_cu = 0;
        const uint64_t cw = g_stat_hr_contents_wait_ns.load(std::memory_order_relaxed);
        const uint64_t cu = g_stat_hr_contents_uncommitted.load(std::memory_order_relaxed);
        const uint64_t r = g_stat_hr_reads.load(std::memory_order_relaxed);
        const uint64_t l = g_stat_hr_late.load(std::memory_order_relaxed);
        const uint64_t w = g_stat_hr_wait_ns.load(std::memory_order_relaxed);
        const uint64_t fb = g_stat_hr_frames_behind.load(std::memory_order_relaxed);
        const uint64_t to = g_stat_hr_timeouts.load(std::memory_order_relaxed);
        const uint64_t u = g_stat_hr_uncommitted.load(std::memory_order_relaxed);
        const uint64_t c = g_stat_hr_contents.load(std::memory_order_relaxed);
        const uint64_t ce = g_stat_hr_contents_early.load(std::memory_order_relaxed);
        const uint64_t mx = g_stat_hr_wait_max_ns.exchange(0, std::memory_order_relaxed);
        const uint64_t dl = l - s_l;
        static uint64_t s_gpu = 0;
        const uint64_t gpu = g_stat_get_bytes_gpu.load(std::memory_order_relaxed);
        if (r != s_r || c != s_c || gpu != s_gpu) {
            MLR_LOGI(kTag, "CPU read-backs %.1fs: getBytes from the GPU, the game waiting for all it had committed: %llu "
                     "(%.1f/frame) | getBytes from CPU copies %llu (%.1f/frame), %llu found the GPU copy "
                     "unfinished and waited %.2f ms/frame (avg %.1f ms, max %.1f ms; copy committed %.1f frames before), "
                     "%llu timed out, %llu found a copy not committed yet | contents of readback buffers %llu, %llu "
                     "found the last committed copy unfinished and waited %.2f ms/frame, %llu with a newer copy not "
                     "committed yet", secs, static_cast<unsigned long long>(gpu - s_gpu), static_cast<double>(gpu - s_gpu) / f,
                     static_cast<unsigned long long>(r - s_r),
                     static_cast<double>(r - s_r) / f, static_cast<unsigned long long>(dl),
                     static_cast<double>(w - s_w) / 1e6 / f, dl ? static_cast<double>(w - s_w) / 1e6 / dl : 0.0,
                     static_cast<double>(mx) / 1e6, dl ? static_cast<double>(fb - s_fb) / dl : 0.0,
                     static_cast<unsigned long long>(to - s_to), static_cast<unsigned long long>(u - s_u),
                     static_cast<unsigned long long>(c - s_c), static_cast<unsigned long long>(ce - s_ce),
                     static_cast<double>(cw - s_cw) / 1e6 / f, static_cast<unsigned long long>(cu - s_cu));
        }
        s_gpu = gpu;
        s_r = r, s_l = l, s_w = w, s_fb = fb, s_to = to, s_u = u, s_c = c, s_ce = ce, s_cw = cw, s_cu = cu;
    }

    // Copies of a StageArgs table written to the args ring: one per stage of a draw, or per dispatch, whose table
    // slots changed since the last one (stage_args_slot_in_table). Compare with draws/frame of "Frame pacing".
    static uint64_t s_sa = 0, s_disp = 0;
    const uint64_t sa = hot_sum(kHotStageArgsUploads);
    const uint64_t disp = hot_sum(kHotDispatches);
    const double sa_pf = static_cast<double>(sa - s_sa) / f;
    MLR_LOGI(kTag, "StageArgs tables %.1fs per frame: %.1f uploaded (%.0f KiB of the args ring) | dispatches %.1f",
             secs, sa_pf, sa_pf * static_cast<double>((sizeof(StageArgs) + 63) & ~size_t{63}) / 1024.0,
             static_cast<double>(disp - s_disp) / f);
    s_sa = sa;
    s_disp = disp;

    // Per-draw / per-dispatch CPU cost of recording (docs/runtime-audit.md R3-R6, R10; legacy_record_paths restores
    // the old paths). Shared recording locks per frame are in the "Recording lock" line.
    {
        enum { kRpDyn, kRpPipe, kRpArgsLocks, kRpArgsBlocks, kRpPoolResets, kRpCbAllocs, kRpCbReused, kRpSemNew,
               kRpSemReused, kRpFencePolls, kRpDraws, kRpPools, kRpCount };
        static uint64_t s_rpv[kRpCount]{};
        const uint64_t v[kRpCount] = {hot_sum(kHotDynCalls),      hot_sum(kHotPipeBinds),
                                      hot_sum(kHotArgsLocks),     hot_sum(kHotArgsBlocks),
                                      hot_sum(kHotCmdPoolResets), hot_sum(kHotCmdBufAllocs),
                                      hot_sum(kHotCmdBufReused),  hot_sum(kHotSemCreated),
                                      hot_sum(kHotSemReused),     hot_sum(kHotFencePolls),
                                      g_total_draw_count.load(std::memory_order_relaxed),
                                      g_stat_cmd_pools_created.load(std::memory_order_relaxed)};
        double pf[kRpCount];
        for (int i = 0; i < kRpCount; ++i) {
            pf[i] = static_cast<double>(v[i] - s_rpv[i]) / f;
            s_rpv[i] = v[i];
        }
        MLR_LOGI(kTag, "Record paths %.1fs (%s) per frame: dynamic state %.0f (%.2f per draw), pipeline binds %.0f | "
                 "args ring locks %.1f, blocks %.1f | command pools created %.2f, reset %.1f; command buffers "
                 "allocated %.2f, reused %.1f | semaphores created %.2f, reused %.2f | fence polls %.1f",
                 secs, legacy_record_paths() ? "legacy" : "new", pf[kRpDyn],
                 pf[kRpDraws] > 0.0 ? pf[kRpDyn] / pf[kRpDraws] : 0.0, pf[kRpPipe], pf[kRpArgsLocks],
                 pf[kRpArgsBlocks], pf[kRpPools], pf[kRpPoolResets], pf[kRpCbAllocs], pf[kRpCbReused], pf[kRpSemNew],
                 pf[kRpSemReused], pf[kRpFencePolls]);
    }
}

// M9 (docs/optimization-audit-5.md): which frames the device memory allocations of the game's resources delay. The
// presenting thread (under s_present_stats_mtx) records every present with the run's vkAllocateMemory + vkFreeMemory
// time so far; the "Memory allocations" line then gives the long frames of the window with the allocation time inside
// them, and the slowest calls with the frame each one ended in.
namespace alloc_log {
constexpr size_t kRing = 2048;  // ~1 min of frames at 30 fps
struct Present {
    uint64_t frame = 0;
    int64_t ns = 0;          // CLOCK_MONOTONIC (VkContext::now_ns)
    uint64_t alloc_ns = 0;   // VkContext::alloc_busy_ns() at that present
};
Present g_ring[kRing];
uint64_t g_last_frame = 0;
// Long frames of the window: present-to-present >= 50 ms.
constexpr int64_t kLongNs = 50'000'000;
uint64_t g_long = 0, g_long_100 = 0, g_long_with_alloc = 0;  // ... with >= 2 ms of allocation time inside
int64_t g_longest_ns = 0;
uint64_t g_longest_alloc_ns = 0;
std::string g_long_list;  // "120 ms (alloc 45.1)" for the first ones of the window

void on_present(uint64_t frame, int64_t now) {
    if (!g_vk) return;
    const uint64_t busy = g_vk->alloc_busy_ns();
    const Present& prev = g_ring[(frame - 1) % kRing];
    if (frame > 1 && prev.frame == frame - 1) {
        const int64_t iv = now - prev.ns;
        const uint64_t a = busy - prev.alloc_ns;
        if (iv >= kLongNs) {
            ++g_long;
            if (iv >= 2 * kLongNs) ++g_long_100;
            if (a >= 2'000'000) ++g_long_with_alloc;
            if (iv > g_longest_ns) {
                g_longest_ns = iv;
                g_longest_alloc_ns = a;
            }
            if (g_long_list.size() < 360) {
                char b[64];
                std::snprintf(b, sizeof(b), "%s%.0f ms (alloc %.1f)", g_long_list.empty() ? "" : ", ",
                              static_cast<double>(iv) * 1e-6, static_cast<double>(a) * 1e-6);
                g_long_list += b;
            }
        }
    }
    g_ring[frame % kRing] = Present{frame, now, busy};
    g_last_frame = frame;
}

// The frame a call that returned at `t` delayed: the first present after it (0 = not in the ring).
uint64_t frame_after(int64_t t, int64_t* interval_ns) {
    *interval_ns = 0;
    for (uint64_t f = g_last_frame, n = 0; f > 0 && n < kRing; --f, ++n) {
        const Present& p = g_ring[f % kRing];
        if (p.frame != f) return 0;
        if (p.ns < t) {
            const uint64_t next = f + 1;
            const Present& q = g_ring[next % kRing];
            if (q.frame != next) return 0;
            *interval_ns = q.ns - p.ns;
            return next;
        }
    }
    return 0;
}

// "GPU allocator" line (docs/runtime-audit.md phase 3, M1/M3), with the M9 window: blocks held, ranges handed out, and
// where blocks came from (ahead on the reserve thread, or on a game thread because a pool ran dry).
void log_gpu_allocator(double secs) {
    vk::GpuAllocator* a = g_vk ? g_vk->allocator() : nullptr;
    if (!a) return;
    const vk::GpuAllocator::Stats s = a->take_window();
    const uint64_t pref = g_vk->take_dedicated_preferred();
    static uint64_t s_prev_tex = 0, s_prev_tex_bytes = 0;
    const uint64_t tex = g_stat_tex_gpu_zeroed.load(std::memory_order_relaxed);
    const uint64_t tex_bytes = g_stat_tex_gpu_zeroed_bytes.load(std::memory_order_relaxed);
    auto mib = [](uint64_t b) { return static_cast<double>(b) / (1024.0 * 1024.0); };
    MLR_LOGI(kTag,
             "GPU allocator %.1fs (M1): %u pools, %llu blocks %.0f MiB (%.0f MiB mapped) | used %.1f MiB in %llu ranges, "
             "free %.1f MiB (largest %.1f MiB) | window: %llu allocs, %llu frees, blocks made ahead %llu, on a game "
             "thread %llu (%.1f ms; %llu waited for another thread's block), freed %llu | dedicated instead: %llu too "
             "large, %llu no fit, %llu unpooled type, "
             "%llu images the driver wants alone | dedicated memory freed on the allocator's thread: %llu (%.1f MiB, "
             "%.1f ms) | large buffers in a released one's memory %llu (%.1f MiB), kept for the next ones %llu (%.1f MiB) | "
             "textures zeroed at creation %llu (%.1f MiB) | pools: %s",
             secs, s.pools, static_cast<unsigned long long>(s.blocks), mib(s.block_bytes), mib(s.mapped_block_bytes),
             mib(s.used_bytes), static_cast<unsigned long long>(s.live), mib(s.free_bytes), mib(s.largest_free),
             static_cast<unsigned long long>(s.allocs), static_cast<unsigned long long>(s.frees),
             static_cast<unsigned long long>(s.reserve_blocks), static_cast<unsigned long long>(s.game_blocks),
             static_cast<double>(s.game_block_ns) * 1e-6, static_cast<unsigned long long>(s.waited_grow),
             static_cast<unsigned long long>(s.freed_blocks),
             static_cast<unsigned long long>(s.oversize), static_cast<unsigned long long>(s.no_fit),
             static_cast<unsigned long long>(s.unpooled), static_cast<unsigned long long>(pref),
             static_cast<unsigned long long>(s.queued_frees), mib(s.queued_free_bytes),
             static_cast<double>(s.queued_free_ns) * 1e-6, static_cast<unsigned long long>(s.reused),
             mib(s.reused_bytes), static_cast<unsigned long long>(s.kept), mib(s.kept_bytes),
             static_cast<unsigned long long>(tex - s_prev_tex),
             mib(tex_bytes - s_prev_tex_bytes), s.per_pool.c_str());
    s_prev_tex = tex;
    s_prev_tex_bytes = tex_bytes;
}

void log_window(double secs, uint64_t frames) {
    if (!g_vk) return;
    vk::VkContext::AllocWindow w = g_vk->take_alloc_window();
    const double f = static_cast<double>(std::max<uint64_t>(1, frames));
    auto ms = [](uint64_t ns) { return static_cast<double>(ns) * 1e-6; };
    auto mib = [](uint64_t b) { return static_cast<double>(b) / (1024.0 * 1024.0); };
    static const char* kKind[vk::VkContext::kAllocKinds] = {"buffers", "images", "heap blocks", "allocator blocks"};
    log_gpu_allocator(secs);
    std::string kinds;
    uint64_t total_n = 0, all_ns = 0;
    for (int k = 0; k < vk::VkContext::kAllocKinds; ++k) {
        total_n += w.n[k] + w.free_n[k];
        all_ns += w.ns[k] + w.free_ns[k];
        char b[200];
        std::snprintf(b, sizeof(b), "%s %s %llu x %.1f MiB in %.1f ms, freed %llu in %.1f ms", k ? " |" : "", kKind[k],
                      static_cast<unsigned long long>(w.n[k]), mib(w.bytes[k]), ms(w.ns[k]),
                      static_cast<unsigned long long>(w.free_n[k]), ms(w.free_ns[k]));
        kinds += b;
    }
    const std::string long_list = g_long_list;
    const uint64_t n_long = g_long, n_long_100 = g_long_100, n_long_alloc = g_long_with_alloc;
    const int64_t longest = g_longest_ns;
    const uint64_t longest_alloc = g_longest_alloc_ns;
    g_long = g_long_100 = g_long_with_alloc = 0;
    g_longest_ns = 0;
    g_longest_alloc_ns = 0;
    g_long_list.clear();
    if (total_n == 0 && n_long == 0) return;
    static const char* kTime[vk::VkContext::kAllocTimeBuckets] = {"<0.1", "<0.5", "<2", "<8", "<32", ">=32"};
    static const char* kSize[vk::VkContext::kAllocSizeBuckets] = {"<64K", "<1M", "<4M", "<16M", "<64M", ">=64M"};
    std::string th, sz;
    for (int i = 0; i < vk::VkContext::kAllocTimeBuckets; ++i) {
        char b[40];
        std::snprintf(b, sizeof(b), "%s%s:%llu", i ? " " : "", kTime[i], static_cast<unsigned long long>(w.time_hist[i]));
        th += b;
    }
    for (int i = 0; i < vk::VkContext::kAllocSizeBuckets; ++i) {
        char b[64];
        std::snprintf(b, sizeof(b), "%s%s:%llu/%.1fms", i ? " " : "", kSize[i],
                      static_cast<unsigned long long>(w.size_hist[i]), ms(w.size_ns[i]));
        sz += b;
    }
    MLR_LOGI(kTag,
             "Memory allocations %.1fs (M9): %s | per frame %.2f ms on game threads (+ %.2f ms in %llu calls on the "
             "allocator's thread) | longest alloc %.1f ms, free %.1f ms | time (ms) %s "
             "| size: count/time %s | frames >= 50 ms: %llu (>= 100 ms: %llu), %llu with >= 2 ms of allocation inside, "
             "longest %.0f ms (alloc %.1f ms inside)%s%s",
             secs, kinds.c_str(), ms(all_ns > w.bg_ns ? all_ns - w.bg_ns : 0) / f, ms(w.bg_ns) / f,
             static_cast<unsigned long long>(w.bg_n), ms(w.max_ns), ms(w.free_max_ns), th.c_str(), sz.c_str(), static_cast<unsigned long long>(n_long),
             static_cast<unsigned long long>(n_long_100), static_cast<unsigned long long>(n_long_alloc),
             ms(static_cast<uint64_t>(std::max<int64_t>(0, longest))), ms(longest_alloc),
             long_list.empty() ? "" : ": ", long_list.c_str());
    if (w.slow.empty()) return;
    std::sort(w.slow.begin(), w.slow.end(), [](const auto& a, const auto& b) { return a.us > b.us; });
    std::string line;
    const int64_t now = vk::VkContext::now_ns();
    for (const auto& s : w.slow) {
        int64_t iv = 0;
        const uint64_t fr = frame_after(s.end_ns, &iv);
        char b[200];
        std::snprintf(b, sizeof(b), "%s%.1f ms %s %s %.2f MiB type %u tid %d %.1fs ago, frame %llu (%.0f ms)",
                      line.empty() ? " " : "; ", static_cast<double>(s.us) * 1e-3, s.is_free ? "free" : "alloc",
                      kKind[s.kind < vk::VkContext::kAllocKinds ? s.kind : 2], mib(s.bytes),
                      static_cast<unsigned>(s.mem_type), s.tid, static_cast<double>(now - s.end_ns) * 1e-9,
                      static_cast<unsigned long long>(fr), static_cast<double>(iv) * 1e-6);
        line += b;
    }
    MLR_LOGI(kTag, "Memory allocations %.1fs (M9) calls >= 2 ms:%s", secs, line.c_str());
}
}  // namespace alloc_log

// What the game's threads stood for since the frame before, said at a present that comes late: which of it was building
// pipelines, and which was something else. Called for every frame, under the present statistics' lock.
void note_frame_gap(int64_t now, int64_t prev_present, uint64_t frame) {
    struct Snap {
        uint64_t stood, cs_ns, cs, create_ns, translate_ns, translated, skipped, built, sims, up, up_bytes, up_ns;
    };
    static Snap prev{};
    constexpr auto r = std::memory_order_relaxed;
    g_pso_pool.hurry(false);  // a picture: the game is no longer loading (pso_create_in_background)
    const auto& s = g_pso_pool.stats;
    const Snap cur{s.stood_ns.load(r),          g_cs_dispatch_compile_ns.load(r), g_cs_dispatch_compiles.load(r),
                   g_pso_create_wait_ns.load(r), g_shader_translate_ns.load(r),    shader_translation_total(),
                   g_gfx_skipped_draws.load(r),  s.by_pool.load(r) + s.by_caller.load(r),
                   g_cs_left_out_dispatches.load(r), g_stat_upload_n.load(r), g_stat_upload_bytes.load(r),
                   g_stat_upload_ns.load(r)};
    const Snap d{cur.stood - prev.stood,               cur.cs_ns - prev.cs_ns,           cur.cs - prev.cs,
                 cur.create_ns - prev.create_ns,       cur.translate_ns - prev.translate_ns,
                 cur.translated - prev.translated,     cur.skipped - prev.skipped,       cur.built - prev.built,
                 cur.sims - prev.sims,                 cur.up - prev.up,                 cur.up_bytes - prev.up_bytes,
                 cur.up_ns - prev.up_ns};
    prev = cur;
    if (prev_present == 0 || now - prev_present < 100'000'000) return;
    static uint64_t s_n = 0;
    if (++s_n > 100 && (s_n & (s_n - 1)) != 0) return;
    auto ms = [](uint64_t ns) { return static_cast<double>(ns) * 1e-6; };
    MLR_LOGW(kTag, "Late frame #%llu: %.0f ms after the one before (frame %llu). In that time: draws stood %.0f ms for render "
             "pipelines, %llu compute pipelines built at their dispatch in %.0f ms, creating calls waited %.0f ms, %llu shaders "
             "translated in %.0f ms (several threads together), %llu textures uploaded (%.0f MiB) in %.0f ms | %llu render "
             "pipelines built, %llu draws and %llu particle simulations left out",
             static_cast<unsigned long long>(s_n), ms(static_cast<uint64_t>(now - prev_present)),
             static_cast<unsigned long long>(frame), ms(d.stood), static_cast<unsigned long long>(d.cs), ms(d.cs_ns),
             ms(d.create_ns), static_cast<unsigned long long>(d.translated), ms(d.translate_ns),
             static_cast<unsigned long long>(d.up), static_cast<double>(d.up_bytes) / (1024.0 * 1024.0), ms(d.up_ns),
             static_cast<unsigned long long>(d.built), static_cast<unsigned long long>(d.skipped),
             static_cast<unsigned long long>(d.sims));
}

// What the runtime holds on the GPU, by kind (the "GPU memory" line).
void log_gpu_memory(long mem_avail) {
    if (!g_vk) return;
    const vk::VkContext::MemoryStats ms = g_vk->memory_stats();
    size_t args_chunks = 0;
    {
        std::lock_guard block(g_bindless_mtx);
        args_chunks = g_args_chunks.empty() ? 1 : g_args_chunks.size();
    }
    // Images by what the game made them for (g_img_bytes_by_kind): render targets vs the streamed textures that
    // the launcher's "Memory for the game" mip floor shrinks. The rest of "images" is the runtime's own
    // (MetalFX / SGSR 2 / frame generation targets, the present path).
    const auto kind_mib = [](int k) {
        return static_cast<unsigned long long>(g_img_bytes_by_kind[k].load(std::memory_order_relaxed) >> 20);
    };
    const auto kind_n = [](int k) {
        return static_cast<unsigned long long>(g_img_count_by_kind[k].load(std::memory_order_relaxed));
    };
    MLR_LOGI(kTag, "GPU memory: buffers %llu MiB (%llu MiB of them mapped; args ring %zu MiB) + images %llu MiB "
             "(game render targets %llu MiB in %llu, game textures %llu MiB in %llu) + "
             "MTLHeap + texture pool blocks %llu MiB (%llu MiB mapped) + free space in GPU allocator blocks "
             "%llu MiB (blocks %llu MiB, used %llu MiB) = %llu MiB allocated by the runtime | system "
             "MemAvailable %ld MiB",
             static_cast<unsigned long long>(ms.buffers >> 20),
             static_cast<unsigned long long>(ms.buffers_mapped >> 20),
             args_chunks * static_cast<size_t>(kArgsRingBytes >> 20),
             static_cast<unsigned long long>(ms.images >> 20), kind_mib(1), kind_n(1), kind_mib(2), kind_n(2),
             static_cast<unsigned long long>(ms.heaps >> 20),
             static_cast<unsigned long long>(ms.heaps_mapped >> 20),
             static_cast<unsigned long long>((ms.device_total() - ms.buffers - ms.images - ms.heaps) >> 20),
             static_cast<unsigned long long>(ms.pool_blocks >> 20),
             static_cast<unsigned long long>(ms.pool_used >> 20),
             static_cast<unsigned long long>(ms.device_total() >> 20), mem_avail / 1024);
#if defined(__ANDROID__)
    if (vk::DriverHeapStats dh{}; vk::custom_driver_heap_stats(&dh)) {
        // Free pages that nobody took again since the line before (the compiles are over) give their memory back.
        static std::atomic<uint64_t> s_given{0};
        s_given.fetch_add(vk::custom_driver_heap_settle(), std::memory_order_relaxed);
        MLR_LOGI(kTag, "Driver heap (MACHLATOR_DRIVER_HEAP=0 turns it off): %llu MiB in use, %llu MiB at most, %llu MiB of "
                 "addresses, %llu threads; %llu MiB of free pages given back when no compile ran (run)",
                 static_cast<unsigned long long>(dh.live_bytes >> 20),
                 static_cast<unsigned long long>(dh.peak_bytes >> 20),
                 static_cast<unsigned long long>(dh.reach_bytes >> 20),
                 static_cast<unsigned long long>(dh.thread_heaps),
                 static_cast<unsigned long long>(s_given.load(std::memory_order_relaxed) >> 20));
    }
#endif
    if (args_ring_lean() || g_args_made_recording.load(std::memory_order_relaxed) != 0) {
        MLR_LOGI(kTag, "Args ring: %zu chunks now; in the run %llu made on a recording thread, %llu made ahead on a thread "
                 "of their own, %llu freed%s", args_chunks,
                 static_cast<unsigned long long>(g_args_made_recording.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_args_made_ahead.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_args_freed.load(std::memory_order_relaxed)),
                 args_ring_lean() ? " (MACHLATOR_ARGS_RING_LEAN=1: a chunk beyond two goes after 600 frames unused)" : "");
    }
    {
        // Finished command buffers that are still alive: the game holds them, or a thread without an autorelease pool
        // keeps them until it ends. Each is the object alone now; what its recording needed went when the GPU finished it.
        const int64_t alive = g_cb_alive.load(std::memory_order_relaxed);
        const int64_t finished = g_cb_finished_alive.load(std::memory_order_relaxed);
        const uint64_t made = cmd_parts::g_counters.bytes_made.load(std::memory_order_relaxed);
        const uint64_t freed = cmd_parts::g_counters.bytes_freed.load(std::memory_order_relaxed);
        MLR_LOGI(kTag, "Command buffers: %lld alive, %lld of them finished and still held (by the game, or by a thread "
                 "without an autorelease pool until it ends): %.1f MiB, %zu bytes each | recording tables outside the "
                 "objects: %.1f MiB now, %.1f MiB freed in the run (%llu blocks)",
                 static_cast<long long>(alive), static_cast<long long>(finished),
                 static_cast<double>(finished > 0 ? finished : 0) * static_cast<double>(sizeof(MlrMTLCommandBuffer) + 32) / 1048576.0,
                 sizeof(MlrMTLCommandBuffer), static_cast<double>(made - freed) / 1048576.0,
                 static_cast<double>(freed) / 1048576.0,
                 static_cast<unsigned long long>(cmd_parts::g_counters.freed.load(std::memory_order_relaxed)));
    }
    {
        // Render and compute encoder objects alive (held by the game, by a pool, or by a thread without one until it
        // ends) and their states, which are blocks apart from the objects (metal_runtime_enc_state.hpp): in use by
        // command buffers that are not done yet, and kept for the next encoders.
        const enc_state::PoolStats r = g_render_enc_states.stats();
        const enc_state::PoolStats c = g_compute_enc_states.stats();
        const int64_t objects = g_enc_objects_alive.load(std::memory_order_relaxed);
        const size_t object_bytes = sizeof(MlrEncoderObject) + 32;  // with the object's header
        const double states = static_cast<double>(r.in_use + r.pooled) * static_cast<double>(g_render_enc_states.block_bytes()) +
                              static_cast<double>(c.in_use + c.pooled) * static_cast<double>(g_compute_enc_states.block_bytes());
        MLR_LOGI(kTag, "Encoders: %lld objects alive, %zu bytes each: %.2f MiB | their states, apart from the objects: "
                 "render %u in use + %u kept for the next ones (%zu bytes each), compute %u + %u (%zu bytes each): %.1f MiB "
                 "now; in the run %llu blocks made, %llu handed out again, %llu given back to the allocator",
                 static_cast<long long>(objects), object_bytes,
                 static_cast<double>(objects > 0 ? objects : 0) * static_cast<double>(object_bytes) / 1048576.0, r.in_use,
                 r.pooled, g_render_enc_states.block_bytes(), c.in_use, c.pooled, g_compute_enc_states.block_bytes(),
                 states / 1048576.0, static_cast<unsigned long long>(r.made + c.made),
                 static_cast<unsigned long long>(r.reused + c.reused), static_cast<unsigned long long>(r.freed + c.freed));
    }
    if (const DriverCrowd::Stats dc = g_driver_crowd.stats(); dc.waited_count) {
        MLR_LOGI(kTag, "Driver's compiler: %u threads in it now, %u at most; %llu compiles of the game's queues waited for "
                 "their turn, %.1f s in all (up to %u at once now)", dc.inside, dc.most,
                 static_cast<unsigned long long>(dc.waited_count), static_cast<double>(dc.waited_ns) * 1e-9, dc.limit);
    }
}

// MemAvailable in KiB, -1 = not known.
long system_memory_left() {
    long left = -1;
    if (FILE* f = std::fopen("/proc/meminfo", "re")) {
        char line[160];
        while (std::fgets(line, sizeof(line), f)) {
            if (std::sscanf(line, "MemAvailable: %ld", &left) == 1) break;
        }
        std::fclose(f);
    }
    return left;
}

// The reports above come with frames. A game that loads for half a minute without one could fill the phone's memory and be
// ended with nothing said about it (Rust, 2026-12-23: the GPU's part grew from 0.9 to 2.5 GB after the last report): while
// no frame comes and little is left, a thread says every few seconds what the memory is made of.
void memory_watch_main() {
    ::pthread_setname_np(::pthread_self(), "mlr-memory-watch");
    uint64_t frame = 0;
    int still = 0, next = 3;
    for (int reports = 0; reports < 40;) {
        ::sleep(1);
        const uint64_t now = g_present_count.load(std::memory_order_relaxed);
        still = now == frame ? still + 1 : 0;
        frame = now;
        if (still == 0) next = 3;
        if (still < next) continue;
        const long left = system_memory_left();
        if (left < 0 || left > (1536L << 10)) continue;
        next = still + 4;
        MLR_LOGI(kTag, "No frame for %d s and %ld MiB left in the system: what the memory is made of (report %d)", still, left >> 10,
                 ++reports);
        log_gpu_memory(left);
        log_memory_census();
        darwin_log_memory_owners();
    }
}

namespace batch_counts {
void log();  // metal_runtime_rec_render_encoder.inl
}
// The parts of the 10 s report that take milliseconds and need nothing of the thread that presents: the device's state
// (files of sysfs and the thermal service), the heaps' statistics (every heap and chunk, under the heaps' lock) and the
// objects by class. They ran on the presenting thread, between a frame's present and the game's next one: Assassin's
// Creed Shadows waited 5 - 7 ms there (median, up to 117 with diagnostics), other games 5 - 13 ms without them; the
// heaps' part alone is 3 ms in that game and the device's 1 - 2 in every second window (logs of 2026-12-24). Now a
// thread of their own does them, one window after the other, so their lines come a little behind "Frame pacing" and
// not in one piece with it. Each of the three keeps its own "last time" numbers and takes its own locks; nothing else
// calls them.
namespace report_parts {
struct Window {
    double secs = 0.0;
    uint64_t frames = 0;
};
std::mutex g_mtx;
std::condition_variable g_cv;
bool g_asked = false;  // g_mtx
Window g_window;       // g_mtx
void thread_main() {
    ::pthread_setname_np(::pthread_self(), "mlr-report");
    for (;;) {
        Window w;
        {
            std::unique_lock lock(g_mtx);
            g_cv.wait(lock, [] { return g_asked; });
            g_asked = false;
            w = g_window;
        }
        log_device_thermal_state();
        heapmem::log_stats(w.secs);
        objc::log_object_stats(w.secs, w.frames);
    }
}
void ask(double secs, uint64_t frames) {
    static std::once_flag s_started;
    std::call_once(s_started, [] { std::thread(thread_main).detach(); });
    {
        std::lock_guard lock(g_mtx);
        g_window = {secs, frames};
        g_asked = true;
    }
    g_cv.notify_one();
}
}  // namespace report_parts
// Every ~10 s of presenting: where the frame time goes (called after a present, outside g_vk_cmd_mtx, serialised by
// present_after_commit).
void log_frame_pacing(uint64_t frames_now, uint64_t draws_now) {
    static std::once_flag s_watch;
    std::call_once(s_watch, [] { std::thread(memory_watch_main).detach(); });
    struct Snap {
        int64_t ns = 0;
        uint64_t frames = 0, draws = 0, busy = 0, cbs = 0, wc = 0, wc_ns = 0, h = 0, sh = 0, ph = 0, l = 0, sig = 0;
        uint64_t pipe_ns = 0, tr_ns = 0, pipes = 0;
    };
    static Snap prev;
    Snap cur;
    cur.ns = mono_now_ns();
    cur.frames = frames_now;
    cur.draws = draws_now;
    cur.busy = g_stat_gpu_busy_ns.load(std::memory_order_relaxed);
    cur.cbs = g_stat_cmdbufs_done.load(std::memory_order_relaxed);
    cur.wc = g_stat_wait_completed.load(std::memory_order_relaxed);
    cur.wc_ns = g_stat_wait_completed_ns.load(std::memory_order_relaxed);
    cur.h = g_stat_handlers.load(std::memory_order_relaxed);
    cur.sh = g_stat_sched_handlers.load(std::memory_order_relaxed);
    cur.ph = g_stat_presented_handlers.load(std::memory_order_relaxed);
    cur.l = g_stat_listeners.load(std::memory_order_relaxed);
    cur.sig = g_stat_signals.load(std::memory_order_relaxed);
    cur.pipe_ns = g_pipeline_compile_ns.load(std::memory_order_relaxed);
    cur.tr_ns = g_shader_translate_ns.load(std::memory_order_relaxed);
    cur.pipes = g_pipelines_created.load(std::memory_order_relaxed);
    if (prev.ns == 0) {
        prev = cur;
        return;
    }
    const int64_t dt = cur.ns - prev.ns;
    if (dt < 10000000000LL) return;
    const double secs = static_cast<double>(dt) * 1e-9;
    const uint64_t df = std::max<uint64_t>(1, cur.frames - prev.frames);
    auto ms = [](uint64_t ns) { return static_cast<double>(ns) * 1e-6; };
    MLR_LOGI(kTag,
             "Frame pacing %.1fs: frames=%llu (%.2f fps, %.0f ms/frame) draws/frame=%.1f | GPU busy %.0f%% (%.1f ms/frame, "
             "%llu cmdbufs, max submit->done %.1f ms) | CPU stalls: waitUntilCompleted %llu x %.1f ms (and %llu left out, texture copies), pipeline compile "
             "%.0f ms (%llu new), AIR->SPIR-V %.0f ms | handlers: completed=%llu scheduled=%llu presented=%llu "
             "listeners=%llu event signals=%llu",
             secs, static_cast<unsigned long long>(cur.frames - prev.frames), static_cast<double>(cur.frames - prev.frames) / secs,
             secs * 1000.0 / static_cast<double>(df), static_cast<double>(cur.draws - prev.draws) / static_cast<double>(df),
             100.0 * static_cast<double>(cur.busy - prev.busy) / static_cast<double>(dt), ms(cur.busy - prev.busy) / static_cast<double>(df),
             static_cast<unsigned long long>(cur.cbs - prev.cbs), ms(g_stat_max_latency_ns.exchange(0, std::memory_order_relaxed)),
             static_cast<unsigned long long>(cur.wc - prev.wc),
             (cur.wc > prev.wc) ? ms(cur.wc_ns - prev.wc_ns) / static_cast<double>(cur.wc - prev.wc) : 0.0,
             static_cast<unsigned long long>(g_stat_copy_waits_left_out.exchange(0, std::memory_order_relaxed)),
             ms(cur.pipe_ns - prev.pipe_ns), static_cast<unsigned long long>(cur.pipes - prev.pipes), ms(cur.tr_ns - prev.tr_ns),
             static_cast<unsigned long long>(cur.h - prev.h), static_cast<unsigned long long>(cur.sh - prev.sh),
             static_cast<unsigned long long>(cur.ph - prev.ph), static_cast<unsigned long long>(cur.l - prev.l),
             static_cast<unsigned long long>(cur.sig - prev.sig));
    report_parts::ask(secs, df);  // the device's state, the heaps, the objects by class: on a thread of their own
    log_swap_depth_state(secs);
    bool census = false;
    {
        // What the GPU memory is made of (log_memory_census, on stage0's thread): once a minute (every 6th window), every
        // window when the game's heaps are placed (the low-memory mode: a world load can end the run within a minute) or its
        // images have grown by half a GiB since the last one.
        static uint32_t s_census_tick = 0;
        static uint64_t s_census_bytes = 0;
        const uint64_t images = g_img_bytes_by_kind[1].load(std::memory_order_relaxed) + g_img_bytes_by_kind[2].load(std::memory_order_relaxed);
        census = s_census_tick++ % 6 == 0 || heapmem::g_on.load(std::memory_order_relaxed) || images > s_census_bytes + (512ULL << 20);
        if (census) s_census_bytes = images;
    }
    stage0::log_window(secs, df, census);
    loops::report();
    queue_ahead::log_window(secs, df);
    texmem::log_stats(secs);
    alloc_log::log_window(secs, df);
    log_vk_call_window(secs, df);
    {
        static uint64_t s_prev_t = 0, s_prev_s = 0;
        const uint64_t t = g_stat_mtlfx_temporal.load(std::memory_order_relaxed);
        const uint64_t s = g_stat_mtlfx_spatial.load(std::memory_order_relaxed);
        const uint64_t fi = g_stat_mtlfx_interp.load(std::memory_order_relaxed);
        const uint64_t fic = g_stat_mtlfx_interp_copied.load(std::memory_order_relaxed);
        const uint64_t fin = g_stat_mtlfx_interp_created.load(std::memory_order_relaxed);
        const uint64_t fiw = g_stat_mtlfx_interp_warped.load(std::memory_order_relaxed);
        static uint64_t s_prev_fi = 0, s_prev_fic = 0, s_prev_fin = 0, s_prev_fiw = 0;
        MLR_LOGI(kTag, "Upscaler %.1fs: MetalFX temporal encodes=%llu spatial encodes=%llu (0 = MetalFX not used: FSR or none) "
                 "| frame interpolation encodes=%llu (reprojected %llu, copied %llu), interpolators created %llu",
                 secs, static_cast<unsigned long long>(t - s_prev_t), static_cast<unsigned long long>(s - s_prev_s),
                 static_cast<unsigned long long>(fi - s_prev_fi), static_cast<unsigned long long>(fiw - s_prev_fiw),
                 static_cast<unsigned long long>(fic - s_prev_fic), static_cast<unsigned long long>(fin - s_prev_fin));
        if (fi != s_prev_fi) {
            // 0.1.201: what made the game's generated frames, and the depth / motion copies they were made from.
            static uint64_t s_prev_l[2] = {};
            const uint64_t l[2] = {game_fg::g_prev_own.load(std::memory_order_relaxed),
                                   game_fg::g_prev_game.load(std::memory_order_relaxed)};
            const uint64_t dl[2] = {l[0] - s_prev_l[0], l[1] - s_prev_l[1]};
            s_prev_l[0] = l[0];
            s_prev_l[1] = l[1];
            if (dl[0] + dl[1] > 0) {
                // 0.1.205: which snapshot goes with the interpolator's frame, and where its previous colour came from.
                // (The sampled check of the game's motion vectors against the camera, the extrapolation mode's, went
                // with that mode in 0.1.235.)
                MLR_LOGI(kTag, "Game frame generation %.1fs checks | pairing: interpolator encode n <-> scaler encode n+%d "
                         "| previous colour: our copy %llu, the game's texture %llu",
                         secs, game_fg::g_pair_offset.load(std::memory_order_relaxed),
                         static_cast<unsigned long long>(dl[0]), static_cast<unsigned long long>(dl[1]));
            }
            static uint64_t s_prev_g[12] = {};
            const uint64_t g[12] = {game_fg::g_made[0].load(std::memory_order_relaxed),
                                    game_fg::g_made[1].load(std::memory_order_relaxed),
                                    game_fg::g_made[2].load(std::memory_order_relaxed),
                                    game_fg::g_made[3].load(std::memory_order_relaxed),
                                    game_fg::g_snap_taken.load(std::memory_order_relaxed),
                                    game_fg::g_snap_taken_mv.load(std::memory_order_relaxed),
                                    game_fg::g_snap_hit.load(std::memory_order_relaxed),
                                    game_fg::g_snap_miss.load(std::memory_order_relaxed),
                                    game_fg::g_snap_failed.load(std::memory_order_relaxed),
                                    game_fg::g_lsfg_fallbacks.load(std::memory_order_relaxed), 0, 0};
            uint64_t dg[12];
            for (int i = 0; i < 12; ++i) dg[i] = g[i] - s_prev_g[i];
            MLR_LOGI(kTag, "Game frame generation %.1fs: generator setting %u, interpolation | made by camera %llu, "
                     "motion vectors %llu, LSFG %llu (LSFG fell back %llu), copies %llu | depth/motion copies taken %llu "
                     "(with motion %llu), of the frame itself %llu, not found (newest used) %llu, failed %llu",
                     secs, game_fg::g_engine.load(std::memory_order_relaxed), static_cast<unsigned long long>(dg[1]),
                     static_cast<unsigned long long>(dg[2]), static_cast<unsigned long long>(dg[3]),
                     static_cast<unsigned long long>(dg[9]), static_cast<unsigned long long>(dg[0]),
                     static_cast<unsigned long long>(dg[4]), static_cast<unsigned long long>(dg[5]),
                     static_cast<unsigned long long>(dg[6]), static_cast<unsigned long long>(dg[7]),
                     static_cast<unsigned long long>(dg[8]));
            for (int i = 0; i < 12; ++i) s_prev_g[i] = g[i];
        }
        s_prev_t = t;
        s_prev_s = s;
        s_prev_fi = fi;
        s_prev_fic = fic;
        s_prev_fin = fin;
        s_prev_fiw = fiw;
    }
    {
        // Two drawables per rendered frame = the game's own frame generation is presenting generated frames.
        static uint64_t s_prev[6] = {};
        const uint64_t now[6] = {g_stat_next_drawable.load(std::memory_order_relaxed),
                                 g_stat_next_drawable_failed.load(std::memory_order_relaxed),
                                 g_stat_present_plain.load(std::memory_order_relaxed),
                                 g_stat_present_min_duration.load(std::memory_order_relaxed),
                                 g_stat_present_at_time.load(std::memory_order_relaxed),
                                 g_stat_present_replaced.load(std::memory_order_relaxed)};
        MLR_LOGI(kTag, "Drawables %.1fs: nextDrawable %llu (%llu failed) | presentDrawable: %llu, "
                 "afterMinimumDuration: %llu (longest %.1f ms), atTime: %llu | replaced on the same command buffer %llu "
                 "| shown %llu",
                 secs, static_cast<unsigned long long>(now[0] - s_prev[0]), static_cast<unsigned long long>(now[1] - s_prev[1]),
                 static_cast<unsigned long long>(now[2] - s_prev[2]), static_cast<unsigned long long>(now[3] - s_prev[3]),
                 static_cast<double>(g_stat_present_duration_max_us.exchange(0, std::memory_order_relaxed)) * 1e-3,
                 static_cast<unsigned long long>(now[4] - s_prev[4]), static_cast<unsigned long long>(now[5] - s_prev[5]),
                 static_cast<unsigned long long>(cur.frames - prev.frames));
        for (int i = 0; i < 6; ++i) s_prev[i] = now[i];
    }
    {
        // objc_msgSend method cache: slow lookups are cache misses (first call of a class + selector, or after a
        // method registration invalidated the cache).
        static uint64_t s_prev_slow = 0;
        const objc::ImpCacheStats st = objc::imp_cache_stats();
        MLR_LOGI(kTag, "ObjC msgSend cache %.1fs: %llu misses (%.1f/frame), %llu entries / %llu slots, %llu invalidations",
                 secs, static_cast<unsigned long long>(st.slow_lookups - s_prev_slow),
                 static_cast<double>(st.slow_lookups - s_prev_slow) / static_cast<double>(df),
                 static_cast<unsigned long long>(st.entries), static_cast<unsigned long long>(st.capacity),
                 static_cast<unsigned long long>(st.invalidations));
        s_prev_slow = st.slow_lookups;
    }
    log_gpu_timing_window(secs, df);
    batch_counts::log();
    // Memory / object churn since the last line (live = created - freed over the whole run).
    {
        size_t pending = 0, free_ids = 0, images_live = 0, tbuf_live = 0;
        uint64_t next_id = 0;
        {
            std::lock_guard lock(g_release_mtx);
            pending = g_releases.size();
            free_ids = g_image_ids.free.size();
            next_id = g_image_ids.base + g_image_ids.next;
            tbuf_live = g_tbuf_ids.next - 1 - g_tbuf_ids.free.size();
            images_live = g_image_owners.size();
        }
        const uint64_t nb = g_stat_new_buffers.load(std::memory_order_relaxed);
        const uint64_t nbb = g_stat_new_buffer_bytes.load(std::memory_order_relaxed);
        const uint64_t fb = g_stat_freed_buffers.load(std::memory_order_relaxed);
        const uint64_t fbb = g_stat_freed_buffer_bytes.load(std::memory_order_relaxed);
        MLR_LOGI(kTag,
                 "Resources: MTLBuffers live=%llu (%.1f MiB; created %llu, freed %llu) | images live=%llu (freed %llu) | "
                 "texture ids next=0x%llx free=%zu recycled=%llu, texture buffers %zu of %u | releases pending=%zu | init batches=%llu (%llu ops) | "
                 "staging new=%llu reused=%llu freed=%llu | render passes created=%llu, framebuffers created=%llu, cache hits=%llu | "
                 "samplers unique=%llu reused=%llu",
                 static_cast<unsigned long long>(nb - fb), static_cast<double>(nbb - fbb) / (1024.0 * 1024.0),
                 static_cast<unsigned long long>(nb), static_cast<unsigned long long>(fb),
                 static_cast<unsigned long long>(images_live),
                 static_cast<unsigned long long>(g_stat_freed_images.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(next_id), free_ids,
                 static_cast<unsigned long long>(g_stat_recycled_slots.load(std::memory_order_relaxed)), tbuf_live,
                 g_tbuf_slots, pending,
                 static_cast<unsigned long long>(g_stat_init_batches.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_stat_init_ops.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_stat_staging_new.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_stat_staging_reuse.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_stat_staging_gone.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_stat_rp_created.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_stat_fb_created.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_stat_rp_cache_hits.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_stat_samplers_unique.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_stat_samplers_reused.load(std::memory_order_relaxed)));
        // Run totals of newBuffer* by storage / CPU cache mode: which buffers the CPU could read through a cached
        // mapping (Shared + DefaultCache) and how much is Private (never CPU-accessed by the game).
        auto opt = [](uint32_t s, uint32_t c, char* out, size_t n) {
            std::snprintf(out, n, "%llu (%.0f MiB)",
                          static_cast<unsigned long long>(g_stat_buf_opt_n[s][c].load(std::memory_order_relaxed)),
                          static_cast<double>(g_stat_buf_opt_bytes[s][c].load(std::memory_order_relaxed)) /
                              (1024.0 * 1024.0));
        };
        char sd[48], sw[48], md[48], pd[48], pw[48];
        opt(0, 0, sd, sizeof(sd));
        opt(0, 1, sw, sizeof(sw));
        opt(1, 0, md, sizeof(md));
        opt(2, 0, pd, sizeof(pd));
        opt(2, 1, pw, sizeof(pw));
        MLR_LOGI(kTag, "MTLBuffer options (run): Shared default-cache %s, Shared write-combined %s, Managed %s, "
                 "Private %s (+%s write-combined), Private zeroed on the GPU %llu, from MTLHeaps used over and over "
                 "(not zeroed) %llu, zero already as they came from the kernel %llu (%.0f MiB)", sd, sw, md, pd, pw,
                 static_cast<unsigned long long>(g_stat_buf_gpu_zeroed.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_stat_buf_heap_stale.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_stat_buf_came_zeroed.load(std::memory_order_relaxed)),
                 static_cast<double>(g_stat_buf_came_zeroed_bytes.load(std::memory_order_relaxed)) / (1024.0 * 1024.0));
        mirrors::log_window(secs);
        // Run totals of the game's memory queries (docs/runtime-audit.md, M2 / M5 / M8).
        auto pst = [](uint32_t k, char* out, size_t n) {
            auto q = [k](uint32_t s) {
                return static_cast<unsigned long long>(g_stat_q_purgeable[k][s].load(std::memory_order_relaxed));
            };
            std::snprintf(out, n, "%llu/%llu/%llu/%llu/%llu", q(1), q(2), q(3), q(4), q(0));
        };
        char pb[80], pt[80], ph[80];
        pst(0, pb, sizeof(pb));
        pst(1, pt, sizeof(pt));
        pst(2, ph, sizeof(ph));
        // What the game was told (0.4.44): the last currentAllocatedSize answer, the budget, and the placement-heap
        // textures counted with their heap instead of a second time.
        const uint64_t mib = 1024ull * 1024;
        MLR_LOGI(kTag, "Memory queries (run): currentAllocatedSize %llu, recommendedMaxWorkingSetSize %llu, contents of "
                 "Private buffers %llu | answered: allocated %llu MiB of %llu MiB recommended (placement heap textures "
                 "%llu MiB counted inside their heaps) | setPurgeableState KeepCurrent/NonVolatile/Volatile/Empty/other: "
                 "buffers %s, textures %s, heaps %s",
                 static_cast<unsigned long long>(g_stat_q_cur_alloc.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_stat_q_working_set.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_stat_q_private_contents.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_last_cur_alloc.load(std::memory_order_relaxed) / mib),
                 static_cast<unsigned long long>(dev_max_working_set(nullptr, nullptr) / mib),
                 static_cast<unsigned long long>(heap_use::g_outside.load(std::memory_order_relaxed) / mib), pb, pt, ph);
    }
    // Host objects by class and autorelease pool activity (audit 3, A1: a class whose live count grows by its creation
    // rate is leaking): objc::log_object_stats, in report_parts.
    {
        // Process memory from /proc/self/status (kB) next to what the runtime dropped or avoided: shader sources
        // released after module creation (A2) and the TLV thunk's slow-path entries (A3; the fast path is uncounted).
        long rss = -1, anon = -1, file = -1, swap = -1;
        if (FILE* f = std::fopen("/proc/self/status", "re")) {
            char line[160];
            while (std::fgets(line, sizeof(line), f)) {
                long v = 0;
                if (std::sscanf(line, "VmRSS: %ld", &v) == 1) rss = v;
                else if (std::sscanf(line, "RssAnon: %ld", &v) == 1) anon = v;
                else if (std::sscanf(line, "RssFile: %ld", &v) == 1) file = v;
                else if (std::sscanf(line, "VmSwap: %ld", &v) == 1) swap = v;
            }
            std::fclose(f);
        }
        // What the system has left and what the runtime holds on the GPU (not all of it is in RSS): the vendor's
        // memory manager kills by the sum.
        const long mem_avail = system_memory_left();
        // Little left: the freed memory malloc still keeps goes back to the system (purge_malloc_heap).
        if (mem_avail >= 0 && mem_avail < (1024L << 10)) purge_malloc_heap("MemAvailable under 1 GiB", mem_avail >> 10);
        log_gpu_memory(mem_avail);
        static uint64_t s_prev_tlv = 0;
        static uint64_t s_prev_big_n = 0, s_prev_big_bytes = 0;
        const loader::TlvStats tlv = loader::tlv_stats();
        uint64_t big_n = 0, big_bytes = 0;
        darwin_large_malloc_stats(&big_n, &big_bytes);
        uint64_t mapped_frees = 0, kept_ranges = 0, refused_ranges = 0;
        darwin_freed_memory_stats(&mapped_frees, &kept_ranges, &refused_ranges);
        {
            const uint64_t dv = g_stat_draws_vin.load(std::memory_order_relaxed);
            const uint64_t dp = g_stat_draws_pulled.load(std::memory_order_relaxed);
            const uint64_t vv = g_stat_verts_vin.load(std::memory_order_relaxed);
            const uint64_t vp = g_stat_verts_pulled.load(std::memory_order_relaxed);
            MLR_LOGI(kTag, "Vertex sources (whole run): vertex descriptor %llu draws / %llu M vertices, shader-read (no "
                     "descriptor) %llu draws / %llu M vertices (%.0f %% of vertices)",
                     static_cast<unsigned long long>(dv), static_cast<unsigned long long>(vv / 1000000),
                     static_cast<unsigned long long>(dp), static_cast<unsigned long long>(vp / 1000000),
                     vv + vp ? 100.0 * static_cast<double>(vp) / static_cast<double>(vv + vp) : 0.0);
        }
        MLR_LOGI(kTag, "Process memory: RSS %ld MiB (anonymous %ld, file %ld), swapped %ld MiB | shader sources "
                 "dropped: %llu SPIR-V + %llu AIR = %.1f MiB; shader modules dropped %llu = %.1f MiB of SPIR-V in the "
                 "driver, made again for a compile %llu x (%llu translated again, %llu failed), compiles by identifier %llu hit / "
                 "%llu missed, UBO pushes %llu (%llu bindings, %llu unknown) | TLV slow path "
                 "%.1f/frame (%llu blocks) | zero-filled large malloc %.2f/frame (%.2f MiB/frame; %llu in the run) | "
                 "freed mapped blocks in the run %llu (%llu kept readable, %llu taken already)",
                 rss / 1024, anon / 1024, file / 1024, swap / 1024,
                 static_cast<unsigned long long>(g_stat_fn_spv_dropped.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_stat_fn_air_dropped.load(std::memory_order_relaxed)),
                 static_cast<double>(g_stat_fn_src_bytes_dropped.load(std::memory_order_relaxed)) / (1024.0 * 1024.0),
                 static_cast<unsigned long long>(g_stat_fn_modules_dropped.load(std::memory_order_relaxed)),
                 static_cast<double>(g_stat_fn_module_bytes_dropped.load(std::memory_order_relaxed)) /
                     (1024.0 * 1024.0),
                 static_cast<unsigned long long>(g_stat_fn_module_rebuilds.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_stat_fn_module_retranslated.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_stat_fn_module_failed.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_stat_fn_id_hits.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_stat_fn_id_misses.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(hot_sum(kHotUboPushes)),
                 static_cast<unsigned long long>(hot_sum(kHotUboBindings)),
                 static_cast<unsigned long long>(g_stat_ubo_unknown.load(std::memory_order_relaxed)),
                 static_cast<double>(tlv.slow_calls - s_prev_tlv) / static_cast<double>(df),
                 static_cast<unsigned long long>(tlv.blocks),
                 static_cast<double>(big_n - s_prev_big_n) / static_cast<double>(df),
                 static_cast<double>(big_bytes - s_prev_big_bytes) / (1024.0 * 1024.0) / static_cast<double>(df),
                 static_cast<unsigned long long>(big_n), static_cast<unsigned long long>(mapped_frees),
                 static_cast<unsigned long long>(kept_ranges), static_cast<unsigned long long>(refused_ranges));
        if (g_texel_views_on) {
            MLR_LOGI(kTag, "Texture buffers in the run: %u with a native texel-buffer view, %u without (%s)",
                     g_stat_tbuf_views.load(std::memory_order_relaxed), g_stat_tbuf_no_view.load(std::memory_order_relaxed),
                     texel_views_complete() ? "read as zeros" : "read through their address");
        }
        if (g_rbuf_on) {
            uint64_t elig = 0, shaders = 0, loads = 0;
            rbuf_translation_stats(elig, shaders, loads);
            MLR_LOGI(kTag, "Read-only buffer views in the run: %llu views made (%llu released), %llu buffers without; "
                     "binds with a view word %llu, at an offset it cannot carry %llu; shaders: %llu eligible, %llu read "
                     "through views (%llu loads)",
                     static_cast<unsigned long long>(g_stat_rbuf_views.load(std::memory_order_relaxed)),
                     static_cast<unsigned long long>(g_stat_rbuf_freed.load(std::memory_order_relaxed)),
                     static_cast<unsigned long long>(g_stat_rbuf_no_view.load(std::memory_order_relaxed)),
                     static_cast<unsigned long long>(hot_sum(kHotRbufBinds)),
                     static_cast<unsigned long long>(hot_sum(kHotRbufFar)), static_cast<unsigned long long>(elig),
                     static_cast<unsigned long long>(shaders), static_cast<unsigned long long>(loads));
        }
        // Render pipelines built in the background (pso_compile_pool.inl).
        log_pso_pool_window(secs);
        // Pipeline libraries and background compiles (pso_gpl.inl), only for windows with new pipelines.
        log_gpl_window(secs);
        // Compute pipelines built at a dispatch on the game's thread vs ahead of it in the background.
        {
            static uint64_t s_disp = 0, s_disp_ns = 0, s_pre = 0, s_pre_used = 0;
            const uint64_t disp = g_cs_dispatch_compiles.load(std::memory_order_relaxed);
            const uint64_t disp_ns = g_cs_dispatch_compile_ns.load(std::memory_order_relaxed);
            const uint64_t pre = g_cs_precompiled.load(std::memory_order_relaxed);
            const uint64_t pre_used = g_cs_precompiled_used.load(std::memory_order_relaxed);
            if (disp != s_disp || pre != s_pre || pre_used != s_pre_used) {
                MLR_LOGI(kTag, "Compute pipelines %.1fs: %llu built at their first dispatch (%.0f ms on the game's "
                         "threads), %llu built ahead in the background, %llu of those found by a dispatch | since the start for "
                         "the group size their shader tells: %llu built, %llu kernels dispatched with another size",
                         secs, static_cast<unsigned long long>(disp - s_disp), static_cast<double>(disp_ns - s_disp_ns) * 1e-6,
                         static_cast<unsigned long long>(pre - s_pre), static_cast<unsigned long long>(pre_used - s_pre_used),
                         static_cast<unsigned long long>(g_group_sizes.built()),
                         static_cast<unsigned long long>(g_cs_told_wrong.load(std::memory_order_relaxed)));
            }
            s_disp = disp, s_disp_ns = disp_ns, s_pre = pre, s_pre_used = pre_used;
            static uint64_t s_out = 0, s_out_indices = 0;
            const uint64_t out = g_scene_draws_out.load(std::memory_order_relaxed);
            const uint64_t out_indices = g_scene_indices_out.load(std::memory_order_relaxed);
            if (out != s_out || out_indices != s_out_indices) {
                MLR_LOGI(kTag, "Scene detail %.1fs: %llu draws left out, %.1f million indices of them and of plants drawn in part", secs,
                         static_cast<unsigned long long>(out - s_out), static_cast<double>(out_indices - s_out_indices) * 1e-6);
            }
            s_out = out, s_out_indices = out_indices;
            static uint64_t s_pack = 0;
            if (const uint64_t pack = particles::g_used.load(std::memory_order_relaxed); pack != s_pack) {
                s_pack = pack;
                MLR_LOGI(kTag, "Particle kernels: %llu of the game's pipelines came from those built ahead, %.1f ms in all (%llu "
                         "not found again by the driver)", static_cast<unsigned long long>(pack),
                         static_cast<double>(particles::g_used_ns.load(std::memory_order_relaxed)) * 1e-6,
                         static_cast<unsigned long long>(particles::g_missed.load(std::memory_order_relaxed)));
            }
        }
        // Who holds that memory, once a minute and off this thread (the present path): reading /proc/self/smaps
        // takes tens of milliseconds here.
        static uint32_t s_owner_tick = 0;
        if (s_owner_tick++ % 6 == 0) std::thread(darwin_log_memory_owners).detach();
        s_prev_tlv = tlv.slow_calls;
        s_prev_big_n = big_n;
        s_prev_big_bytes = big_bytes;
        // Mach semaphores (the lookup is lock-free since 0.1.96) and the QoS classes the game set (B4).
        static uint64_t s_prev_ts[6]{};
        uint64_t ts[6]{};
        darwin_thread_stats(ts);
        MLR_LOGI(kTag, "Darwin threads %.1fs: Mach semaphore_signal %.1f/frame, semaphore_wait %.1f/frame (%llu "
                 "created) | QoS requests %llu (run): %llu mapped to nice, %llu refused",
                 secs, static_cast<double>(ts[0] - s_prev_ts[0]) / static_cast<double>(df),
                 static_cast<double>(ts[1] - s_prev_ts[1]) / static_cast<double>(df),
                 static_cast<unsigned long long>(ts[2]), static_cast<unsigned long long>(ts[3]),
                 static_cast<unsigned long long>(ts[4]), static_cast<unsigned long long>(ts[5]));
        std::memcpy(s_prev_ts, ts, sizeof(ts));
        // Commits that found the queue mutex taken (by another submit or by the present) (B1). An exclusive commit
        // holds every recording thread back meanwhile; a commit in recording mode (2026-11-30) only the other commits
        // (g_submit_mtx).
        static uint64_t s_prev_qn = 0, s_prev_qns = 0;
        const uint64_t qn = g_stat_qlock_waits.load(std::memory_order_relaxed);
        const uint64_t qns = g_stat_qlock_wait_ns.load(std::memory_order_relaxed);
        MLR_LOGI(kTag, "Queue lock %.1fs: commits waited for it %llu x, %.2f ms/frame in total, longest %.1f ms",
                 secs, static_cast<unsigned long long>(qn - s_prev_qn),
                 static_cast<double>(qns - s_prev_qns) * 1e-6 / static_cast<double>(df),
                 static_cast<double>(g_stat_qlock_wait_max_ns.exchange(0, std::memory_order_relaxed)) * 1e-6);
        s_prev_qn = qn;
        s_prev_qns = qns;
    }
    prev = cur;
}
