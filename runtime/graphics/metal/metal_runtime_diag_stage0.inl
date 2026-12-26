// metal_runtime.cpp, part: Stage-0 measurements.
// Thread scheduling (M2), GPU gaps (M3), heaps (M4), pacing spans; the stage0::log_window lines.
// Included by metal_runtime.cpp inside its anonymous namespace, at this point of the file: one translation unit,
// so everything above in metal_runtime.cpp and its earlier parts is visible here (docs/runtime-audit.md,
// phase 5: split without changing the compiled code).

// --- Stage-0 measurements (docs/optimization-audit-4.md) -----------------------------------------------------------
// M2 "Thread scheduling": how the busiest threads are scheduled -- run / user / kernel time, waiting for a core,
//    sleeps and preemptions, and (sampled: 20 times a second with performance diagnostics, 3 times without) which cores
//    they are on and at what clock.
// M3 "GPU gaps": the completion thread knows when the GPU finished each command buffer; when the next one reached
//    the driver only later, the GPU had nothing queued. Each gap is split by what that next command buffer was doing:
//    not yet created by the game, being encoded (and how much of that our own frame pacing slept or waited), or
//    inside our commit (frame-generation plan, recording lock, submit). Work waiting on a semaphore inside the driver
//    counts as busy, as in "GPU busy".
// M4 "Heaps": what the game keeps alive in heaps (Metal sizes, aliasable resources included), what it marked
//    aliasable while still alive, and what usedSize / maxAvailableSizeWithAlignment: told it (the heap's usedSize only
//    grows). Up to 0.1.176 each of those resources was a separate allocation; the memory they really take since then
//    is the "Heap memory" line (heapmem).
// Logged every ~10 s next to "Frame pacing" (stage0::log_window).
void log_cpu_threads_window(double secs, uint64_t frames);  // metal_runtime_diag_perf_log.inl
void log_memory_census();                                   // metal_runtime_mem_resources.inl

namespace stage0 {

// Waits on the recording lock so far, both modes, all threads (summed over the thread statistics slots).
uint64_t rec_lock_wait_ns() {
    return thread_stat_sum([](ThreadStatSlot& s) -> std::atomic<uint64_t>& { return s.wait_ns[kModeExclusive]; }) +
           thread_stat_sum([](ThreadStatSlot& s) -> std::atomic<uint64_t>& { return s.wait_ns[kModeShared]; });
}

std::string thread_name(int tid) {
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/self/task/%d/comm", tid);
    std::string name;
    if (FILE* f = std::fopen(path, "re")) {
        char b[64] = {};
        if (std::fgets(b, sizeof(b), f)) name = b;
        std::fclose(f);
    }
    while (!name.empty() && (name.back() == '\n' || name.back() == ' ')) name.pop_back();
    if (name.empty()) name = "tid" + std::to_string(tid);  // the thread is gone
    return name;
}

// Small text files of /proc and /sys: 0 / empty when unreadable.
size_t read_small(const char* path, char* buf, size_t cap) {
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    const ssize_t n = read(fd, buf, cap - 1);
    close(fd);
    buf[n > 0 ? n : 0] = 0;
    return n > 0 ? static_cast<size_t>(n) : 0;
}
uint64_t read_u64_file(const char* path) {
    char b[64];
    return read_small(path, b, sizeof(b)) ? std::strtoull(b, nullptr, 10) : 0;
}

// ---- M3: GPU gaps ----
enum PaceKind : uint8_t { kPaceInFlight, kPaceLowLatency, kPaceFpsLimit, kPaceAcquire, kPaceKinds };
struct PaceSpan {
    int64_t a = 0, b = 0;
    uint8_t kind = 0;
};
std::mutex g_pace_mtx;
std::array<PaceSpan, 64> g_pace_spans MLR_GUARDED_BY(g_pace_mtx) = {};
uint32_t g_pace_next MLR_GUARDED_BY(g_pace_mtx) = 0;

// A wait or sleep of the runtime's own frame pacing on a game thread, [a, b) in mono_now_ns.
void note_pace(PaceKind k, int64_t a, int64_t b) {
    vk::perf_hint::note_wait(b - a);  // ADPF (P1): the CPU part of a frame leaves out the runtime's own pacing
    if (b - a < 20'000) return;
    std::lock_guard lk(g_pace_mtx);
    g_pace_spans[g_pace_next++ % g_pace_spans.size()] = {a, b, static_cast<uint8_t>(k)};
}

struct GapStats {
    uint64_t gaps = 0, gaps_1ms = 0, gap_ns = 0;
    uint64_t between_ns = 0, inside_ns = 0;      // before the first command buffer of a frame / inside a frame
    uint64_t not_created_ns = 0, encoding_ns = 0;  // the game's part (encoding includes our pacing below)
    uint64_t pace_ns[kPaceKinds] = {};
    uint64_t fg_plan_ns = 0, commit_lock_ns = 0, submit_ns = 0;  // our commit
    uint64_t lock_waits_ns = 0;  // recording-lock waits of all threads during the game's part (summed over threads)
    std::array<std::pair<int, uint64_t>, 12> by_tid{};  // committing thread -> game's part
    struct Top {
        uint64_t gap = 0, not_created = 0, encoding = 0, pace = 0, ours = 0, encode_span = 0;
        uint32_t index = 0;
        int tid = 0;
        bool between = false;
    };
    std::array<Top, 3> top{};
};
std::mutex g_gap_mtx;
GapStats g_gap MLR_GUARDED_BY(g_gap_mtx);

// Completion thread only, for every command buffer in submission order, when it completed at `done_ns`. `ran_on_gpu`
// is false for command buffers without a fence (nothing recorded): they only move the frame position.
void note_cmdbuf_done(const MlrMTLCommandBuffer* cb, int64_t done_ns, bool ran_on_gpu) {
    static bool s_frame_start = true;  // the next command buffer is the first after a presenting one
    static uint32_t s_index = 0;       // position of the next command buffer in its frame
    static uint64_t s_lock_prev = 0;   // recording-lock waits when the command buffer before completed
    static int64_t s_prev_done = 0;    // when the GPU finished the last command buffer that ran on it
    const bool between = s_frame_start;
    const uint32_t index = s_index;
    s_frame_start = cb->presents || (s_frame_start && !ran_on_gpu);
    s_index = cb->presents ? 0 : index + 1;
    if (!ran_on_gpu) return;
    const int64_t prev_done = s_prev_done;
    s_prev_done = done_ns;
    const uint64_t lock_prev = s_lock_prev;
    s_lock_prev = rec_lock_wait_ns();
    const int64_t queued = cb->queued_ns ? cb->queued_ns : cb->submit_ns;
    if (prev_done == 0 || cb->commit_call_ns == 0 || queued <= prev_done) return;
    auto part = [&](int64_t a, int64_t b) -> int64_t {
        a = std::max(a, prev_done);
        b = std::min(b, queued);
        return b > a ? b - a : 0;
    };
    const int64_t call = cb->commit_call_ns;
    const int64_t unlocked = std::max(call, cb->commit_unlocked_ns);
    const int64_t created = cb->created_ns ? std::min(cb->created_ns, call) : call;
    const int64_t gap = queued - prev_done;
    const int64_t game = part(prev_done, call);
    const int64_t not_created = part(prev_done, created);
    const int64_t fg_plan = part(call, unlocked);
    const int64_t lock = part(unlocked, cb->submit_ns);
    const int64_t submit = part(std::max(unlocked, cb->submit_ns), queued);
    int64_t pace[kPaceKinds] = {};
    int64_t pace_sum = 0;
    if (game > 0) {
        const int64_t a = prev_done, b = prev_done + game;
        {
            std::lock_guard lk(g_pace_mtx);
            for (const PaceSpan& s : g_pace_spans) {
                const int64_t o = std::min(b, s.b) - std::max(a, s.a);
                if (o > 0 && s.kind < kPaceKinds) pace[s.kind] += o;
            }
        }
        for (int64_t p : pace) pace_sum += p;
        if (pace_sum > game) {  // spans of different threads can overlap: scale them down to the game's part
            for (int64_t& p : pace) p = p * game / pace_sum;
            pace_sum = game;
        }
    }
    if (game > pace_sum) machlator::darwin::placement::note_gpu_starved(game - pace_sum);
    const uint64_t lock_at_call = cb->lock_wait_at_commit_ns;
    std::lock_guard lk(g_gap_mtx);
    GapStats& g = g_gap;
    ++g.gaps;
    if (gap >= 1'000'000) ++g.gaps_1ms;
    g.gap_ns += static_cast<uint64_t>(gap);
    (between ? g.between_ns : g.inside_ns) += static_cast<uint64_t>(gap);
    g.not_created_ns += static_cast<uint64_t>(not_created);
    g.encoding_ns += static_cast<uint64_t>(game - not_created);
    for (int k = 0; k < kPaceKinds; ++k) g.pace_ns[k] += static_cast<uint64_t>(pace[k]);
    g.fg_plan_ns += static_cast<uint64_t>(fg_plan);
    g.commit_lock_ns += static_cast<uint64_t>(lock);
    g.submit_ns += static_cast<uint64_t>(submit);
    if (call > prev_done && lock_at_call > lock_prev) g.lock_waits_ns += lock_at_call - lock_prev;
    if (game > 0) {
        auto* slot = &g.by_tid.back();  // the last slot collects threads that found no slot of their own
        for (auto& e : g.by_tid) {
            if (e.first == cb->commit_tid || e.first == 0) {
                slot = &e;
                break;
            }
        }
        if (slot->first == 0) slot->first = (slot == &g.by_tid.back()) ? -1 : cb->commit_tid;
        slot->second += static_cast<uint64_t>(game);
    }
    auto* low = &g.top[0];
    for (auto& t : g.top) {
        if (t.gap < low->gap) low = &t;
    }
    if (static_cast<uint64_t>(gap) > low->gap) {
        *low = GapStats::Top{static_cast<uint64_t>(gap), static_cast<uint64_t>(not_created),
                             static_cast<uint64_t>(game - not_created), static_cast<uint64_t>(pace_sum),
                             static_cast<uint64_t>(fg_plan + lock + submit),
                             static_cast<uint64_t>(std::max<int64_t>(0, call - (cb->created_ns ? cb->created_ns : call))),
                             index, cb->commit_tid, between};
    }
}

void log_gaps(double secs, uint64_t frames) {
    GapStats g;
    {
        std::lock_guard lk(g_gap_mtx);
        g = g_gap;
        g_gap = GapStats{};
    }
    const double f = static_cast<double>(std::max<uint64_t>(1, frames));
    auto pf = [&](uint64_t ns) { return static_cast<double>(ns) * 1e-6 / f; };
    auto ms = [](uint64_t ns) { return static_cast<double>(ns) * 1e-6; };
    std::sort(g.by_tid.begin(), g.by_tid.end(), [](const auto& x, const auto& y) { return x.second > y.second; });
    std::string by;
    char b[320];
    for (size_t i = 0; i < g.by_tid.size() && i < 6 && g.by_tid[i].second; ++i) {
        std::snprintf(b, sizeof(b), " %s %.1f", g.by_tid[i].first > 0 ? thread_name(g.by_tid[i].first).c_str() : "other",
                      pf(g.by_tid[i].second));
        by += b;
    }
    MLR_LOGI(kTag,
             "GPU gaps %.1fs (M3): the GPU had nothing queued %.1f ms/frame (%.0f%% of the time) in %.1f gaps/frame, "
             "%.2f/frame over 1 ms | where: between frames %.1f, inside a frame %.1f | the next command buffer was: not "
             "created yet %.1f, being encoded %.1f, in our commit %.1f (frame-generation plan %.1f, recording lock "
             "%.1f, submit %.1f) ms/frame | the game's part (not created + encoding) overlapped our own pacing: waiting "
             "for the frame before %.1f, low-latency delay %.1f, fps limit %.1f, swapchain acquire %.1f ms/frame | "
             "recording-lock waits of all threads during the game's part %.1f ms/frame | game's part by committing "
             "thread (ms/frame):%s",
             secs, pf(g.gap_ns), 100.0 * static_cast<double>(g.gap_ns) / (secs * 1e9),
             static_cast<double>(g.gaps) / f, static_cast<double>(g.gaps_1ms) / f, pf(g.between_ns), pf(g.inside_ns),
             pf(g.not_created_ns), pf(g.encoding_ns), pf(g.fg_plan_ns + g.commit_lock_ns + g.submit_ns),
             pf(g.fg_plan_ns), pf(g.commit_lock_ns), pf(g.submit_ns), pf(g.pace_ns[kPaceInFlight]),
             pf(g.pace_ns[kPaceLowLatency]), pf(g.pace_ns[kPaceFpsLimit]), pf(g.pace_ns[kPaceAcquire]),
             pf(g.lock_waits_ns), by.c_str());
    std::sort(g.top.begin(), g.top.end(), [](const auto& x, const auto& y) { return x.gap > y.gap; });
    std::string top;
    for (const auto& t : g.top) {
        if (!t.gap) break;
        std::snprintf(b, sizeof(b),
                      " %.1f ms %s (command buffer #%u of its frame): not created %.1f, encoding %.1f (created %.1f ms "
                      "before its commit), overlapping our pacing %.1f, our commit %.1f, committed by %s;",
                      ms(t.gap), t.between ? "between frames" : "inside a frame", t.index, ms(t.not_created),
                      ms(t.encoding), ms(t.encode_span), ms(t.pace), ms(t.ours), thread_name(t.tid).c_str());
        top += b;
    }
    if (!top.empty()) MLR_LOGI(kTag, "GPU gaps %.1fs (M3), longest:%s", secs, top.c_str());
}

// ---- M4: heaps ----
struct HeapRec {
    uint64_t size = 0, live = 0, alias = 0;
    uint32_t n = 0;
};
struct HeapRes {
    const void* heap = nullptr;
    uint64_t bytes = 0;
    bool alias = false;
};
struct HeapTotals {
    uint64_t live = 0, alias = 0, alias_n = 0, peak = 0, created = 0, released = 0, alias_calls = 0,
             alias_calls_other = 0, heaps_created = 0;
};
std::mutex g_heap_mtx;
std::unordered_map<const void*, HeapRec> g_heaps MLR_GUARDED_BY(g_heap_mtx);
std::unordered_map<const void*, HeapRes> g_heap_res MLR_GUARDED_BY(g_heap_mtx);
HeapTotals g_heap_tot MLR_GUARDED_BY(g_heap_mtx);
std::atomic<bool> g_heap_any{false};  // a resource from a heap exists: the resource destructors look it up
std::atomic<uint64_t> g_maxavail_calls{0}, g_maxavail_short{0}, g_maxavail_zero{0}, g_maxavail_short_max{0},
    g_used_calls{0};

void heap_created(const void* h, uint64_t size) {
    std::lock_guard lk(g_heap_mtx);
    g_heaps[h] = HeapRec{size, 0, 0, 0};  // a heap at the address of a released one starts empty
    ++g_heap_tot.heaps_created;
}

// The game released the heap (its resources may live on; heapmem keeps their memory until they go).
void heap_gone(const void* h) {
    std::lock_guard lk(g_heap_mtx);
    g_heaps.erase(h);
}

void drop_res_locked(std::unordered_map<const void*, HeapRes>::iterator it) MLR_REQUIRES(g_heap_mtx) {
    auto h = g_heaps.find(it->second.heap);
    const uint64_t bytes = it->second.bytes;
    if (h != g_heaps.end()) {
        h->second.live -= std::min(h->second.live, bytes);
        if (h->second.n) --h->second.n;
        if (it->second.alias) h->second.alias -= std::min(h->second.alias, bytes);
    }
    g_heap_tot.live -= std::min(g_heap_tot.live, bytes);
    if (it->second.alias) {
        g_heap_tot.alias -= std::min(g_heap_tot.alias, bytes);
        if (g_heap_tot.alias_n) --g_heap_tot.alias_n;
    }
    ++g_heap_tot.released;
    g_heap_res.erase(it);
}

void heap_resource(const void* h, const void* res, uint64_t bytes) {
    if (!h || !res) return;
    std::lock_guard lk(g_heap_mtx);
    if (auto old = g_heap_res.find(res); old != g_heap_res.end()) drop_res_locked(old);  // address reused
    g_heap_res[res] = HeapRes{h, bytes, false};
    HeapRec& r = g_heaps[h];
    r.live += bytes;
    ++r.n;
    g_heap_tot.live += bytes;
    g_heap_tot.peak = std::max(g_heap_tot.peak, g_heap_tot.live);
    ++g_heap_tot.created;
    g_heap_any.store(true, std::memory_order_relaxed);
}

// From the MTLBuffer / MTLTexture destructors.
void resource_gone(const void* res) {
    if (!g_heap_any.load(std::memory_order_relaxed)) return;
    std::lock_guard lk(g_heap_mtx);
    if (auto it = g_heap_res.find(res); it != g_heap_res.end()) drop_res_locked(it);
}

void make_aliasable(const void* res) {
    std::lock_guard lk(g_heap_mtx);
    ++g_heap_tot.alias_calls;
    auto it = g_heap_res.find(res);
    if (it == g_heap_res.end()) {
        ++g_heap_tot.alias_calls_other;
        return;
    }
    if (it->second.alias) return;
    it->second.alias = true;
    if (auto h = g_heaps.find(it->second.heap); h != g_heaps.end()) h->second.alias += it->second.bytes;
    g_heap_tot.alias += it->second.bytes;
    ++g_heap_tot.alias_n;
}

// -[MTLHeap maxAvailableSizeWithAlignment:] answered `answered`: compare with the free space a Metal heap of this size
// would have with what the game keeps alive in it now.
void note_max_available(const void* h, uint64_t size, uint64_t answered) {
    g_maxavail_calls.fetch_add(1, std::memory_order_relaxed);
    if (answered == 0) g_maxavail_zero.fetch_add(1, std::memory_order_relaxed);
    uint64_t live = 0;
    {
        std::lock_guard lk(g_heap_mtx);
        if (auto it = g_heaps.find(h); it != g_heaps.end()) live = it->second.live;
    }
    const uint64_t real = size > live ? size - live : 0;
    if (real > answered + (1u << 20)) {
        g_maxavail_short.fetch_add(1, std::memory_order_relaxed);
        uint64_t mx = g_maxavail_short_max.load(std::memory_order_relaxed);
        const uint64_t d = real - answered;
        while (d > mx && !g_maxavail_short_max.compare_exchange_weak(mx, d, std::memory_order_relaxed)) {
        }
    }
}

void log_heaps(double secs) {
    HeapTotals t;
    size_t heaps = 0;
    uint64_t declared = 0, res_live = 0;
    {
        std::lock_guard lk(g_heap_mtx);
        t = g_heap_tot;
        heaps = g_heaps.size();
        for (const auto& [h, r] : g_heaps) declared += r.size;
        res_live = g_heap_res.size();
    }
    if (heaps == 0 && t.alias_calls == 0) return;
    auto mib = [](uint64_t b) { return static_cast<double>(b) / (1024.0 * 1024.0); };
    static uint64_t s_calls = 0, s_short = 0, s_zero = 0, s_used = 0;
    const uint64_t calls = g_maxavail_calls.load(std::memory_order_relaxed);
    const uint64_t sh = g_maxavail_short.load(std::memory_order_relaxed);
    const uint64_t zero = g_maxavail_zero.load(std::memory_order_relaxed);
    const uint64_t used = g_used_calls.load(std::memory_order_relaxed);
    MLR_LOGI(kTag,
             "Heaps %.1fs (M4): %zu heaps alive (%llu created over the run), %.0f MiB declared | from heaps now: %llu resources, "
             "%.1f MiB (peak %.1f MiB); made aliasable while still alive: %.1f MiB in %llu resources | run: %llu "
             "resources from heaps, %llu released, makeAliasable %llu calls (%llu on resources not from a heap) | "
             "usedSize asked %llu x; maxAvailableSizeWithAlignment: asked %llu x, answered below the free space a Metal "
             "heap would have %llu x (by up to %.1f MiB over the run), answered 0 %llu x",
             secs, heaps, static_cast<unsigned long long>(t.heaps_created), mib(declared),
             static_cast<unsigned long long>(res_live), mib(t.live), mib(t.peak), mib(t.alias),
             static_cast<unsigned long long>(t.alias_n), static_cast<unsigned long long>(t.created),
             static_cast<unsigned long long>(t.released), static_cast<unsigned long long>(t.alias_calls),
             static_cast<unsigned long long>(t.alias_calls_other), static_cast<unsigned long long>(used - s_used),
             static_cast<unsigned long long>(calls - s_calls), static_cast<unsigned long long>(sh - s_short),
             mib(g_maxavail_short_max.load(std::memory_order_relaxed)), static_cast<unsigned long long>(zero - s_zero));
    s_calls = calls;
    s_short = sh;
    s_zero = zero;
    s_used = used;
}

// ---- M2: thread scheduling ----
// CPU clusters by cpuinfo_max_freq (or cpu_capacity when the clock files are closed), slowest first. Built once by
// the first log window, read-only afterwards.
struct Cluster {
    std::vector<int> cpus;
    uint64_t key = 0;  // max kHz, or capacity
};
std::vector<Cluster> g_clusters;
std::vector<int> g_cpu_cluster;  // cpu -> cluster index
bool g_clusters_by_khz = false;

void build_topology() {
    std::vector<std::pair<int, uint64_t>> cpus;
    char path[128];
    bool khz = true;
    for (int c = 0; c < 32; ++c) {
        std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d", c);
        if (access(path, F_OK) != 0) break;
        std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", c);
        cpus.emplace_back(c, read_u64_file(path));
    }
    if (std::all_of(cpus.begin(), cpus.end(), [](const auto& p) { return p.second == 0; })) {
        khz = false;
        for (auto& [c, k] : cpus) {
            std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpu_capacity", c);
            k = read_u64_file(path);
        }
    }
    g_clusters_by_khz = khz;
    g_cpu_cluster.assign(cpus.size(), 0);
    std::vector<uint64_t> keys;
    for (const auto& p : cpus) keys.push_back(p.second);
    std::sort(keys.begin(), keys.end());
    keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
    g_clusters.assign(keys.size(), Cluster{});
    for (size_t i = 0; i < keys.size(); ++i) g_clusters[i].key = keys[i];
    for (const auto& [c, k] : cpus) {
        const size_t i = static_cast<size_t>(std::lower_bound(keys.begin(), keys.end(), k) - keys.begin());
        g_clusters[i].cpus.push_back(c);
        g_cpu_cluster[static_cast<size_t>(c)] = static_cast<int>(i);
    }
}

std::string cluster_label(size_t i) {
    const auto& c = g_clusters[i];
    if (c.cpus.empty()) return "?";
    std::string s = std::to_string(c.cpus.front());
    if (c.cpus.size() > 1) s += "-" + std::to_string(c.cpus.back());
    char b[32];
    if (g_clusters_by_khz) {
        std::snprintf(b, sizeof(b), " (max %.2f GHz)", static_cast<double>(c.key) * 1e-6);
    } else {
        std::snprintf(b, sizeof(b), " (capacity %llu)", static_cast<unsigned long long>(c.key));
    }
    return s + b;
}

constexpr int kMaxClusters = 8;
struct SmpAcc {
    uint32_t samples = 0, runnable = 0;
    uint32_t by_cluster[kMaxClusters] = {};
    uint64_t khz_sum = 0;  // clock of the thread's cluster, summed over its runnable samples (0 when unreadable)
};
std::mutex g_smp_mtx;
std::vector<int> g_smp_tids MLR_GUARDED_BY(g_smp_mtx);
std::unordered_map<int, SmpAcc> g_smp_acc MLR_GUARDED_BY(g_smp_mtx);
std::array<uint64_t, kMaxClusters> g_cl_khz_sum MLR_GUARDED_BY(g_smp_mtx) = {};
uint32_t g_cl_samples MLR_GUARDED_BY(g_smp_mtx) = 0;

// A small text file of /proc or /sys that is read again and again: opened once, read from its start each time. False when
// it cannot be read (the file of a thread that has ended among them).
struct KeptFile {
    int fd = -1;
    KeptFile() = default;
    explicit KeptFile(const char* path) : fd(open(path, O_RDONLY | O_CLOEXEC)) {}
    KeptFile(KeptFile&& o) noexcept : fd(std::exchange(o.fd, -1)) {}
    KeptFile& operator=(KeptFile&& o) noexcept {
        std::swap(fd, o.fd);
        return *this;
    }
    KeptFile(const KeptFile&) = delete;
    KeptFile& operator=(const KeptFile&) = delete;
    ~KeptFile() {
        if (fd >= 0) close(fd);
    }
    bool read(char* buf, size_t cap) const {
        const ssize_t n = fd >= 0 ? pread(fd, buf, cap - 1, 0) : 0;
        buf[n > 0 ? n : 0] = 0;
        return n > 0;
    }
};

// /proc/self/task/<tid>/stat: state and the CPU it last ran on.
bool read_task_state(const KeptFile& f, char& state, int& cpu) {
    char b[1024];
    if (!f.read(b, sizeof(b))) return false;
    const char* rp = std::strrchr(b, ')');
    if (!rp || !rp[1] || !rp[2]) return false;
    state = rp[2];
    // Fields after ")": state is the 1st, processor the 37th.
    const char* p = rp + 2;
    for (int i = 0; i < 36 && p; ++i) {
        p = std::strchr(p, ' ');
        if (p) ++p;
    }
    cpu = p ? std::atoi(p) : -1;
    return true;
}

// The window lines that walk /proc for every thread of the process, and the memory census: made by the sampling thread
// below (up to 0.5.82, the census up to 0.5.95, by the presenting one, inside its present). One window at a time; a window
// that comes while one is still being made is joined to the next.
// The census sorts and sums every image and buffer the game holds: 10 ms of the presenting thread once a minute, 30 ms and
// more in games with thousands of textures (phone logs of 0.5.15 - 0.5.77), which is a frame shown late.
struct Window {
    double secs = 0.0;
    uint64_t frames = 0;
    bool census = false;
    bool asked() const { return secs != 0.0 || census; }
};
std::mutex g_win_mtx;
auto& g_win_cv = *new std::condition_variable;  // never destroyed: the sampler may wait on it while the process ends
Window g_win;  // under g_win_mtx
void log_sched(double secs);

// Between two samples. The figures are shares of the samples taken, whatever their number.
std::chrono::milliseconds sample_period() { return std::chrono::milliseconds(g_perf_diag ? 50 : 333); }

void sampler_main() {
    pthread_setname_np(pthread_self(), "mlr-sched-smp");
    build_topology();
    const size_t ncl = std::min<size_t>(g_clusters.size(), kMaxClusters);
    {
        std::string topo;
        for (size_t i = 0; i < g_clusters.size(); ++i) topo += (i ? ", " : " ") + cluster_label(i);
        MLR_LOGI(kTag, "Thread scheduling (M2): CPU clusters:%s; the busiest threads are sampled %d times a second "
                 "(thread mlr-sched-smp)", topo.c_str(), g_perf_diag ? 20 : 3);
    }
    std::vector<int> tids;
    std::unordered_map<int, KeptFile> stats;  // of the sampled threads
    std::array<KeptFile, kMaxClusters> clocks;
    for (size_t i = 0; i < ncl && g_clusters_by_khz; ++i) {
        char path[128];
        std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_cur_freq",
                      g_clusters[i].cpus.front());
        clocks[i] = KeptFile(path);
    }
    auto next = std::chrono::steady_clock::now() + sample_period();
    auto last_window = next;
    for (;;) {
        Window w;
        {
            std::unique_lock lk(g_win_mtx);
            // The windows come with frames, every 10 s. None for longer (a load, the app in the background): the samples
            // stop until the next one. Not with performance diagnostics: a long load is what they are switched on for.
            const bool away = !g_perf_diag && next - last_window > std::chrono::seconds(20);
            if (away) g_win_cv.wait(lk, [] { return g_win.asked(); });
            while (!g_win.asked() && g_win_cv.wait_until(lk, next) != std::cv_status::timeout) {}
            w = std::exchange(g_win, Window{});
        }
        if (w.census) log_memory_census();
        if (w.secs > 0.0) {
            last_window = std::chrono::steady_clock::now();
            log_cpu_threads_window(w.secs, w.frames);
            log_sched(w.secs);
            std::lock_guard lk(g_smp_mtx);
            tids = g_smp_tids;
            std::erase_if(stats, [&](const auto& e) {
                return e.second.fd < 0 || std::find(tids.begin(), tids.end(), e.first) == tids.end();
            });
        }
        if (std::chrono::steady_clock::now() < next) continue;
        next = std::chrono::steady_clock::now() + sample_period();
        std::array<uint64_t, kMaxClusters> khz{};
        for (size_t i = 0; i < ncl; ++i) {
            char b[64];
            if (clocks[i].read(b, sizeof(b))) khz[i] = std::strtoull(b, nullptr, 10);
        }
        struct S {
            int tid;
            char st;
            int cpu;
        };
        std::vector<S> ss;
        ss.reserve(tids.size());
        for (int tid : tids) {
            S s{tid, 0, -1};
            auto it = stats.find(tid);
            if (it == stats.end()) {
                char path[64];
                std::snprintf(path, sizeof(path), "/proc/self/task/%d/stat", tid);
                it = stats.emplace(tid, KeptFile(path)).first;
            }
            if (read_task_state(it->second, s.st, s.cpu)) {
                ss.push_back(s);
            } else {
                it->second = KeptFile();  // the thread has ended: opened again only if the next window names its number
            }
        }
        std::lock_guard lk(g_smp_mtx);
        for (size_t i = 0; i < ncl; ++i) g_cl_khz_sum[i] += khz[i];
        ++g_cl_samples;
        for (const S& s : ss) {
            SmpAcc& a = g_smp_acc[s.tid];
            ++a.samples;
            if (s.st != 'R') continue;
            ++a.runnable;
            if (s.cpu >= 0 && static_cast<size_t>(s.cpu) < g_cpu_cluster.size()) {
                const size_t cl = static_cast<size_t>(g_cpu_cluster[static_cast<size_t>(s.cpu)]);
                if (cl < ncl) {
                    ++a.by_cluster[cl];
                    a.khz_sum += khz[cl];
                }
            }
        }
    }
}

struct TaskCounters {
    std::string name;
    uint64_t ut = 0, st = 0, run = 0, wait = 0, vol = 0, invol = 0;
};
bool read_task_counters(int tid, TaskCounters& c) {
    char path[64], b[4096];
    std::snprintf(path, sizeof(path), "/proc/self/task/%d/stat", tid);
    if (!read_small(path, b, sizeof(b))) return false;
    const char* lp = std::strchr(b, '(');
    const char* rp = std::strrchr(b, ')');
    if (!lp || !rp || rp < lp) return false;
    c.name.assign(lp + 1, rp);
    unsigned long long ut = 0, st = 0;
    if (std::sscanf(rp + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &ut, &st) != 2) return false;
    c.ut = ut;
    c.st = st;
    std::snprintf(path, sizeof(path), "/proc/self/task/%d/schedstat", tid);
    if (read_small(path, b, sizeof(b))) {
        unsigned long long run = 0, wait = 0;
        if (std::sscanf(b, "%llu %llu", &run, &wait) == 2) {
            c.run = run;
            c.wait = wait;
        }
    }
    std::snprintf(path, sizeof(path), "/proc/self/task/%d/status", tid);
    if (read_small(path, b, sizeof(b))) {
        if (const char* v = std::strstr(b, "\nvoluntary_ctxt_switches:")) c.vol = std::strtoull(v + 25, nullptr, 10);
        if (const char* v = std::strstr(b, "\nnonvoluntary_ctxt_switches:")) c.invol = std::strtoull(v + 28, nullptr, 10);
    }
    return true;
}

void log_sched(double secs) {
    static std::unordered_map<int, TaskCounters> s_prev;
    std::unordered_map<int, TaskCounters> cur;
    std::error_code ec;
    for (const auto& de : std::filesystem::directory_iterator("/proc/self/task", ec)) {
        const int tid = std::atoi(de.path().filename().c_str());
        TaskCounters c;
        if (tid > 0 && read_task_counters(tid, c)) cur.emplace(tid, std::move(c));
    }
    struct Delta {
        int tid = 0;
        std::string name;
        uint64_t ut = 0, st = 0, run = 0, wait = 0, vol = 0, invol = 0;
    };
    std::vector<Delta> ds;
    for (const auto& [tid, c] : cur) {
        auto p = s_prev.find(tid);
        if (p == s_prev.end()) continue;  // new this window
        auto d = [](uint64_t a, uint64_t b) { return a > b ? a - b : 0; };
        ds.push_back({tid, c.name, d(c.ut, p->second.ut), d(c.st, p->second.st), d(c.run, p->second.run),
                      d(c.wait, p->second.wait), d(c.vol, p->second.vol), d(c.invol, p->second.invol)});
    }
    s_prev.swap(cur);
    if (ds.empty()) return;
    std::sort(ds.begin(), ds.end(), [](const Delta& a, const Delta& b) { return a.run > b.run; });
    std::unordered_map<int, SmpAcc> acc;
    std::array<uint64_t, kMaxClusters> cl_khz{};
    uint32_t cl_n = 0;
    {
        std::lock_guard lk(g_smp_mtx);
        acc.swap(g_smp_acc);
        cl_khz = g_cl_khz_sum;
        cl_n = g_cl_samples;
        g_cl_khz_sum = {};
        g_cl_samples = 0;
    }
    const size_t ncl = std::min<size_t>(g_clusters.size(), kMaxClusters);
    static const long hz = sysconf(_SC_CLK_TCK) > 0 ? sysconf(_SC_CLK_TCK) : 100;
    auto describe = [&](const char* label, const std::vector<const Delta*>& g) {
        if (g.empty()) return std::string();
        Delta s;
        SmpAcc a;
        for (const Delta* d : g) {
            s.ut += d->ut;
            s.st += d->st;
            s.run += d->run;
            s.wait += d->wait;
            s.vol += d->vol;
            s.invol += d->invol;
            if (auto it = acc.find(d->tid); it != acc.end()) {
                a.samples += it->second.samples;
                a.runnable += it->second.runnable;
                a.khz_sum += it->second.khz_sum;
                for (size_t i = 0; i < ncl; ++i) a.by_cluster[i] += it->second.by_cluster[i];
            }
        }
        const double n = static_cast<double>(g.size());
        const double tick_pct = 100.0 / (static_cast<double>(hz) * secs);
        char b[512];
        int o = std::snprintf(b, sizeof(b),
                              "%s: running %.0f%% of a core (user %.0f, kernel %.0f), waiting for a core %.1f ms/s, "
                              "sleeps %.0f/s, preemptions %.0f/s",
                              label, static_cast<double>(s.run) / (secs * 1e7) / n,
                              static_cast<double>(s.ut) * tick_pct / n, static_cast<double>(s.st) * tick_pct / n,
                              static_cast<double>(s.wait) * 1e-6 / secs / n, static_cast<double>(s.vol) / secs / n,
                              static_cast<double>(s.invol) / secs / n);
        if (a.samples && o > 0 && o < static_cast<int>(sizeof(b))) {
            o += std::snprintf(b + o, sizeof(b) - static_cast<size_t>(o), "; runnable in %.0f%% of samples, on cores",
                               100.0 * a.runnable / a.samples);
            for (size_t i = 0; i < ncl && o > 0 && o < static_cast<int>(sizeof(b)); ++i) {
                o += std::snprintf(b + o, sizeof(b) - static_cast<size_t>(o), " %s %.0f%%",
                                   cluster_label(i).substr(0, cluster_label(i).find(' ')).c_str(),
                                   a.runnable ? 100.0 * a.by_cluster[i] / a.runnable : 0.0);
            }
            if (a.khz_sum && a.runnable && o > 0 && o < static_cast<int>(sizeof(b))) {
                std::snprintf(b + o, sizeof(b) - static_cast<size_t>(o), " at avg %.2f GHz",
                              static_cast<double>(a.khz_sum) * 1e-6 / a.runnable);
            }
        }
        return std::string(b);
    };
    std::vector<const Delta*> workers;
    std::vector<const Delta*> others;
    // The game's job workers: the largest group of threads (three or more) whose names differ only in the final number.
    auto stem = [](const std::string& n) { return n.substr(0, n.find_last_not_of("0123456789") + 1); };
    std::map<std::string, size_t> stems;
    for (const Delta& d : ds) ++stems[stem(d.name)];
    std::string pool;
    size_t pool_n = 2;
    for (const auto& [s, n] : stems) {
        if (!s.empty() && n > pool_n) {
            pool = s;
            pool_n = n;
        }
    }
    for (const Delta& d : ds) {
        if (!pool.empty() && stem(d.name) == pool) {
            workers.push_back(&d);
        } else if (others.size() < 5 && d.run > 0) {
            others.push_back(&d);
        }
    }
    std::string clk;
    for (size_t i = 0; i < ncl && cl_n; ++i) {
        char b[96];
        std::snprintf(b, sizeof(b), " %s %.2f GHz", cluster_label(i).substr(0, cluster_label(i).find(' ')).c_str(),
                      static_cast<double>(cl_khz[i]) * 1e-6 / cl_n);
        clk += b;
        // What the system allows now: lower than the cores can do while it cools the phone.
        char path[96];
        std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_max_freq", g_clusters[i].cpus.front());
        if (const uint64_t most = read_u64_file(path)) {
            std::snprintf(b, sizeof(b), " (allowed %.2f)", static_cast<double>(most) * 1e-6);
            clk += b;
        }
    }
    char wl[48];
    std::snprintf(wl, sizeof(wl), "%.24s x%zu (each)", pool.empty() ? "job workers" : pool.c_str(), workers.size());
    MLR_LOGI(kTag, "Thread scheduling %.1fs (M2): %s | cluster clocks avg:%s", secs, describe(wl, workers).c_str(),
             clk.empty() ? " n/a" : clk.c_str());
    std::string line;
    for (const Delta* d : others) {
        char lb[64];
        std::snprintf(lb, sizeof(lb), "%s(%d)", d->name.c_str(), d->tid);
        const std::string one = describe(lb, {d});
        if (!line.empty() && line.size() + one.size() > 1500) {  // the logger formats up to 2 KiB a line
            MLR_LOGI(kTag, "Thread scheduling %.1fs (M2), other busy threads%s", secs, line.c_str());
            line.clear();
        }
        line += " | " + one;
    }
    if (!line.empty()) MLR_LOGI(kTag, "Thread scheduling %.1fs (M2), other busy threads%s", secs, line.c_str());
    // Next window samples the workers and these threads.
    std::lock_guard lk(g_smp_mtx);
    g_smp_tids.clear();
    for (const Delta* d : workers) g_smp_tids.push_back(d->tid);
    for (const Delta* d : others) g_smp_tids.push_back(d->tid);
}

void log_window(double secs, uint64_t frames, bool census) {
    {
        static const bool s_started = (std::thread(sampler_main).detach(), true);
        (void)s_started;
        std::lock_guard lk(g_win_mtx);
        g_win.secs += secs;
        g_win.frames += frames;
        g_win.census |= census;
    }
    g_win_cv.notify_one();
    log_gaps(secs, frames);
    log_heaps(secs);
}

}  // namespace stage0
