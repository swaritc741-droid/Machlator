// Pipeline libraries and background pipeline compiles (0.1.270). Included by metal_runtime_pso_library.inl after
// compile_graphics_pipeline_for_rp, before dev_new_render_pso.
//
// Why: the game creates every render PSO on its loader thread and waits for it, and on a cold pipeline cache that
// thread compiled without a break (log 102856: 9.5-10.7 s of compiling per 10 s window). Mesa Turnip keys a full
// pipeline's shaders by ALL its stages together (tu_pipeline.cc, tu_hash_shaders), so one vertex shader paired with
// ten fragment shaders is compiled ten times. Three ideas taken from DXVK / vkd3d-proton:
//  1. FAIL_ON_PIPELINE_COMPILE_REQUIRED: ask the pipeline cache for the full pipeline first; a hit costs ~1 ms and
//     gives the same pipeline as before (warm runs change nothing).
//  2. On a miss: link the pipeline from four VK_EXT_graphics_pipeline_library parts (vertex input, vertex shader,
//     fragment shader, colour output). Each shader is compiled once per run (and its library is a cache hit on later
//     runs); the link without link-time optimisation compiles nothing (Turnip: "goto done").
//  3. A low-priority background thread compiles the full, optimised pipeline and publishes it in pso->optimized;
//     render_pso_main_pipeline() prefers it from then on, and the pipeline cache has it for the next run. Since 0.4.7
//     that compile is queued at the PSO's first draw, not when it is made (gpl_want_full_compile): a game's pipeline
//     precache makes thousands that are never drawn with. For the same reason a linked pipeline goes into the PSO
//     library (what the warm-up of later starts builds) at its first draw too, not when it is made (gpl_record_drawn).
// Background queue jobs also precompile compute pipelines (dev_new_compute_pso).
// Rollback: marker file machlator_no_pipeline_library (MetalDebugOptions::pipeline_library).

// --- Background queue -------------------------------------------------------------------------------------------
// What nobody waits for yet, by rank. The threads run on the middle cores for the first ones (bg_quick) and on the slowest
// class for the others, of which one runs at a time (heat) and none begins while pipelines the game has asked for are being
// built (pso_pool_busy): those come first.
// Each job has an owner (a compute PSO, a render PSO's FullCompileTicket, or null); bg_cancel_owner() drops the owner's
// queued jobs and waits for its running ones, so a job never touches a released PSO.
enum class BgRank : uint8_t {
    kRecord,    // linked pipelines the game has begun to draw with, into the PSO library (a few file writes, no compile)
    kDispatch,  // compute pipelines a dispatch will soon need
    kAhead,     // compute pipelines of kernels just made, for the group size their shader tells (metal_runtime_group_size.hpp)
    kShader,    // shaders just made, for the driver's cache (metal_runtime_shaders_ahead.inl)
    kReplace,   // full compiles that replace linked pipelines, and cache fills: those drawn with most now first (UseHeat)
    kRest,      // recorded pipelines the start has left for the running game (StartupBuild::kRestInGame)
    kCount
};
// Of kReplace, what nothing has drawn with lately goes behind kRest, and waits while the phone is hot: it would only be
// ready for the next run, whose warm-up builds it anyway.

// Short jobs, or such as a frame may stand still for: on the middle cores, beside the one slow job.
constexpr bool bg_quick(BgRank r) { return r == BgRank::kRecord || r == BgRank::kDispatch || r == BgRank::kAhead || r == BgRank::kShader; }
struct BgJob {
    const void* owner = nullptr;
    BgRank rank = BgRank::kDispatch;
    std::function<void()> run;
    std::function<uint64_t()> uses = nullptr;  // kReplace: how often its linked pipeline was taken; null = not known
    UseHeat heat{};
    std::shared_ptr<const GfxBuild> build = nullptr;  // kReplace with `uses`: what it compiles (bg_remember_hot)
    int64_t made_ns = 0;                              // when it was queued: a kernel, when the game made it (AheadRule)
};
constexpr size_t kBgRanks = static_cast<size_t>(BgRank::kCount);

namespace {
std::mutex g_bg_mtx;
std::condition_variable g_bg_work_cv;
std::condition_variable g_bg_done_cv;
std::deque<BgJob> g_bg_queues[kBgRanks] MLR_GUARDED_BY(g_bg_mtx);
std::unordered_multiset<const void*> g_bg_running_owners MLR_GUARDED_BY(g_bg_mtx);
uint32_t g_bg_running MLR_GUARDED_BY(g_bg_mtx) = 0;
bool g_bg_slow_job MLR_GUARDED_BY(g_bg_mtx) = false;  // one of the ranks after kDispatch is running
bool g_bg_started MLR_GUARDED_BY(g_bg_mtx) = false;
bool g_bg_more MLR_GUARDED_BY(g_bg_mtx) = false;  // the threads beyond kBgThreads run
bool g_bg_stopped MLR_GUARDED_BY(g_bg_mtx) = false;
int64_t g_bg_heat_ns MLR_GUARDED_BY(g_bg_mtx) = 0;  // the last look at `uses`
bool g_bg_hot_ahead MLR_GUARDED_BY(g_bg_mtx) = false;    // one of kAhead is being built on a hot phone,
int64_t g_bg_ahead_rest_ns MLR_GUARDED_BY(g_bg_mtx) = 0;  // and the next one not before that time
uint32_t g_bg_shaders MLR_GUARDED_BY(g_bg_mtx) = 0;       // of kShader, those being built (AheadCrowd)
AheadCrowd g_bg_crowd MLR_GUARDED_BY(g_bg_mtx);
// Shaders ahead of their draws: few at once, off the fastest cores. MACHLATOR_SHADERS_STEADY=0: as the kernels, up to 0.5.96.
bool shaders_steady() {
    static const bool on = [] {
        const char* const v = std::getenv("MACHLATOR_SHADERS_STEADY");
        return !(v && v[0] == '0');
    }();
    return on;
}
constexpr int64_t kBgHeatLookNs = 250'000'000;
// Two threads, and two more for the quick jobs alone once several of them are queued: an effect of Path of Exile 2 brings
// 22 kernels in one frame, 4.1 s of compiling, and the frame waits for all of them.
constexpr uint32_t kBgThreads = 2, kBgMoreThreads = 2;
constexpr int kBgHotLevel = 3;  // compile_gov: one job at a time with a long rest
thread_local bool t_bg_worker = false;
std::atomic<uint64_t> g_bg_jobs[kBgRanks]{}, g_bg_done[kBgRanks]{};
std::atomic<uint64_t> g_bg_busy_ns{0}, g_bg_cancelled{0}, g_bg_max_queue{0};

// Queue length for the HUD (g_hud_q_background): copied after every change, under g_bg_mtx.
void bg_publish_sizes_locked() MLR_REQUIRES(g_bg_mtx) {
    size_t n = 0;
    for (const auto& q : g_bg_queues) n += q.size();
    g_hud_q_background.store(static_cast<uint32_t>(n), std::memory_order_relaxed);
    g_hud_q_later.store(static_cast<uint32_t>(g_bg_queues[static_cast<size_t>(BgRank::kRest)].size()), std::memory_order_relaxed);
}

// Is the pipeline of this full compile drawn with now? With MACHLATOR_ONLY_DRAWN: in every frame.
bool bg_drawn_now(const BgJob& j) { return only_drawn() ? j.heat.every_frame() : j.heat.heat != 0; }

// The full compile wanted most: its place in the queue, which is not empty. The oldest of those wanted alike.
size_t bg_hottest_locked() MLR_REQUIRES(g_bg_mtx) {
    auto& q = g_bg_queues[static_cast<size_t>(BgRank::kReplace)];
    if (const int64_t now = steady_now_ns(); now - g_bg_heat_ns >= kBgHeatLookNs) {
        g_bg_heat_ns = now;
        for (BgJob& j : q) {
            if (j.uses) j.heat.look(j.uses());
        }
    }
    size_t best = 0;
    for (size_t i = 1; i < q.size(); ++i) {
        if (q[i].heat.heat > q[best].heat.heat) best = i;
    }
    return best;
}

// Where a free thread takes its next job from; queue null = there is none for it. `held`: there are some that only wait
// for the phone to cool down. `hot`: one of kAhead on a hot phone, which nobody stands still for.
struct BgNext {
    std::deque<BgJob>* queue = nullptr;
    size_t at = 0;
    bool held = false;
    bool hot = false;
};
BgNext bg_next_locked(bool quick_only) MLR_REQUIRES(g_bg_mtx) {
    const auto of = [](BgRank r) MLR_REQUIRES(g_bg_mtx) { return &g_bg_queues[static_cast<size_t>(r)]; };
    for (BgRank r : {BgRank::kRecord, BgRank::kDispatch}) {
        if (!of(r)->empty()) return {of(r)};
    }
    // Little by little on a hot phone, unless the game stands still for one of them (AheadRule).
    bool held = false;
    if (auto* const ahead = of(BgRank::kAhead); !ahead->empty()) {
        const int64_t now = steady_now_ns();
        const bool stands = AheadRule::stands(g_cs_game_waits.load(std::memory_order_relaxed),
                                              g_cs_wait_end_ns.load(std::memory_order_relaxed), now);
        const bool hot = !stands && compile_gov::look() >= kBgHotLevel;
        held = hot && (g_bg_hot_ahead || now < g_bg_ahead_rest_ns);
        if (!held) {
            const int64_t wanted = stands ? g_cs_wait_made_ns.load(std::memory_order_relaxed) : 0;
            return {ahead, AheadRule::pick(ahead->size(), wanted, [ahead](size_t i) { return (*ahead)[i].made_ns; }), false, hot};
        }
    }
    // The same on a hot phone, and never beside pipelines the game has asked for (bg_worker).
    if (auto* const shaders = of(BgRank::kShader); !shaders->empty()) {
        const int level = compile_gov::look();
        const bool hot = level >= kBgHotLevel;
        const int64_t now = steady_now_ns();
        const bool rests = hot && (g_bg_hot_ahead || now < g_bg_ahead_rest_ns);
        const bool crowd = shaders_steady() && g_bg_shaders >= g_bg_crowd.most(level, now);
        if (!rests && !crowd) return {shaders, 0, false, hot};
        held = true;
    }
    if (quick_only) return {nullptr, 0, held};
    if (g_bg_slow_job) return {nullptr, 0, held};
    std::deque<BgJob>* const replace = of(BgRank::kReplace);
    const size_t hottest = replace->empty() ? 0 : bg_hottest_locked();
    if (!replace->empty() && bg_drawn_now((*replace)[hottest])) return {replace, hottest};
    if (!of(BgRank::kRest)->empty()) return {of(BgRank::kRest)};
    if (replace->empty()) return {nullptr, 0, held};
    if (only_drawn() || compile_gov::look() >= kBgHotLevel) return {nullptr, 0, true};
    return {replace, hottest};
}

// The full compiles still to do of the pipelines drawn with most, for the next start (hot.txt). Every 30 s, as many games end
// without an end, and at the end. At most 48: a few seconds of work for a cool phone before the game.
constexpr size_t kBgHotKept = 48;
constexpr int64_t kBgHotKeptNs = 30'000'000'000;
int64_t g_bg_hot_kept_ns MLR_GUARDED_BY(g_bg_mtx) = 0;
using HotBuilds = std::vector<std::pair<uint64_t, std::shared_ptr<const GfxBuild>>>;
HotBuilds bg_hot_locked() MLR_REQUIRES(g_bg_mtx) {
    HotBuilds hot;
    for (const BgJob& j : g_bg_queues[static_cast<size_t>(BgRank::kReplace)]) {
        if (j.uses && j.build) hot.emplace_back(j.uses(), j.build);
    }
    const size_t n = std::min(hot.size(), kBgHotKept);
    std::partial_sort(hot.begin(), hot.begin() + static_cast<std::ptrdiff_t>(n), hot.end(),
                      [](const auto& a, const auto& b) { return a.first > b.first; });
    hot.resize(n);
    return hot;
}
void bg_remember_hot(const HotBuilds& hot) {  // under no lock
    if (g_debug_opts.pso_library_dir.empty()) return;
    static std::mutex s_mtx;
    static std::vector<std::string> s_kept;
    static bool s_wrote = false;
    std::vector<std::string> lines;
    {
        std::lock_guard lock(g_psolib_mtx);
        if (!psolib_load_locked()) return;
        for (const auto& [uses, b] : hot) {
            if (uses == 0) continue;  // its pipeline state went away
            std::string l = psolib_line_of_locked(b->vs.fn, b->fs.fn, b->raster, b->sig, b->blend, b->vin,
                                                  b->clamp && g_vk->depth_clamp_enabled());
            if (!l.empty()) lines.push_back(std::move(l));
        }
    }
    std::lock_guard lock(s_mtx);
    if (s_wrote && lines == s_kept) return;
    psolib_write_hot(lines);
    s_wrote = true;
    s_kept = std::move(lines);
}

}  // namespace
bool pso_pool_busy();  // metal_runtime_pso_compile_pool.inl
namespace {
void bg_worker(uint32_t index) {
    char name[16];
    std::snprintf(name, sizeof(name), "mlr-bgpso-%u", index);
    pthread_setname_np(pthread_self(), name);
    t_bg_worker = true;
    const auto set_policy = [&name](BgRank rank) {  // all below the game's threads
        // A phone with two classes of cores has no middle one, and kMiddle is then every core, the fastest with them: right
        // for a kernel a frame may wait for, not for shaders nobody waits for.
        const CompileCores cores = !bg_quick(rank)                                ? CompileCores::kSlow
                                   : rank == BgRank::kShader && shaders_steady() ? CompileCores::kBulk
                                                                                 : CompileCores::kMiddle;
        darwin::apply_compile_thread_policy(cores, name, rank == BgRank::kRest ? 19 : 10);
    };
    BgRank policy = BgRank::kDispatch;  // the same thread policy as kRecord
    set_policy(policy);
    for (;;) {
        BgJob job;
        bool hot_one = false;
        {
            UniqueLock lock(g_bg_mtx);
            BgNext next;
            for (;;) {
                if (g_bg_stopped) return;
                next = bg_next_locked(/*quick_only=*/index >= kBgThreads);
                if (next.queue) {
                    const BgRank rank = (*next.queue)[next.at].rank;
                    if ((bg_quick(rank) && rank != BgRank::kShader) || !pso_pool_busy()) break;
                }
                if (next.queue) {
                    g_bg_work_cv.wait_for(lock.std_lock(), std::chrono::milliseconds(50));  // nobody says when it is idle
                } else if (next.held) {
                    // Nor when the phone is cool, or the rest of kAhead is over.
                    const int64_t rest = g_bg_hot_ahead ? 0 : g_bg_ahead_rest_ns - steady_now_ns();
                    g_bg_work_cv.wait_for(lock.std_lock(), rest > 0 ? std::chrono::nanoseconds(std::min<int64_t>(rest, 200'000'000))
                                                                    : std::chrono::nanoseconds(200'000'000));
                } else {
                    g_bg_work_cv.wait(lock.std_lock());
                }
            }
            job = std::move((*next.queue)[next.at]);
            next.queue->erase(next.queue->begin() + static_cast<std::ptrdiff_t>(next.at));
            if (!bg_quick(job.rank)) g_bg_slow_job = true;
            hot_one = next.hot;
            if (hot_one) g_bg_hot_ahead = true;
            if (job.rank == BgRank::kShader) ++g_bg_shaders;
            ++g_bg_running;
            g_bg_running_owners.insert(job.owner);
            bg_publish_sizes_locked();
        }
        const bool quick = bg_quick(job.rank);
        if (job.rank != policy) set_policy(policy = job.rank);
        // A slow one waits for the compile governor when the phone is hot (compile_governor.hpp). Compute jobs a dispatch
        // may wait for, and records, never do.
        std::optional<compile_gov::Slot> slot;
        if (!quick) slot.emplace(/*beside_game=*/true, /*drawn_now=*/job.heat.every_frame());
        const int64_t t0 = steady_now_ns();
        job.run();
        const int64_t worked = steady_now_ns() - t0;
        g_bg_busy_ns.fetch_add(static_cast<uint64_t>(worked), std::memory_order_relaxed);
        g_bg_done[static_cast<size_t>(job.rank)].fetch_add(1, std::memory_order_relaxed);
        job.run = nullptr;  // what it holds goes here, under no lock, and before its owner may go on
        job.build.reset();
        HotBuilds hot;
        bool remember = false;
        {
            std::lock_guard lock(g_bg_mtx);
            if (const int64_t now = steady_now_ns(); job.rank == BgRank::kReplace && !g_bg_stopped && now - g_bg_hot_kept_ns >= kBgHotKeptNs) {
                g_bg_hot_kept_ns = now;
                hot = bg_hot_locked();
                remember = true;
            }
        }
        if (remember) bg_remember_hot(hot);
        hot.clear();
        {
            std::lock_guard lock(g_bg_mtx);
            --g_bg_running;
            if (job.rank == BgRank::kShader) --g_bg_shaders;
            g_bg_running_owners.erase(g_bg_running_owners.find(job.owner));
            if (hot_one) {
                g_bg_hot_ahead = false;
                g_bg_ahead_rest_ns = steady_now_ns() + AheadRule::rest_ns(compile_gov::level(), worked);
            }
        }
        g_bg_done_cv.notify_all();
        if (!quick) {
            slot.reset();  // rests here, when nobody waits for the job any more; the other thread takes the quick ones
            std::lock_guard lock(g_bg_mtx);
            g_bg_slow_job = false;
        }
        g_bg_work_cv.notify_all();  // the next of those that run one at a time
    }
}
}  // namespace

// Queues `run`; false = the queue is stopped (the caller does without). `uses`: BgJob::uses, called under g_bg_mtx.
bool bg_submit(const void* owner, BgRank rank, std::function<void()> run, std::function<uint64_t()> uses = nullptr,
               std::shared_ptr<const GfxBuild> build = nullptr) {
    const auto r = static_cast<size_t>(rank);
    size_t depth = 0;
    bool more = false;
    {
        std::lock_guard lock(g_bg_mtx);
        if (g_bg_stopped) return false;
        if (!g_bg_started) {
            g_bg_started = true;
            for (uint32_t i = 0; i < kBgThreads; ++i) std::thread(bg_worker, i).detach();
            MLR_LOGI(kTag, "Background pipeline compiles: 2 threads (compute pipelines ahead of their first "
                     "dispatch; on the slowest cores, one at a time: full compiles that replace pipelines linked from "
                     "libraries, then what the start has left)");
        }
        g_bg_queues[r].push_back(BgJob{owner, rank, std::move(run), std::move(uses), UseHeat{}, std::move(build), steady_now_ns()});
        // Drawn with a moment ago: until 0.5.88 it counted as not drawn with, behind what the start has left, up to the next look.
        if (BgJob& job = g_bg_queues[r].back(); rank == BgRank::kReplace && job.uses) job.heat.look(job.uses());
        if (!g_bg_more && bg_quick(rank) && rank != BgRank::kRecord && (rank != BgRank::kShader || !shaders_steady()) &&
            g_bg_queues[r].size() > kBgThreads &&
            device::usable_cpu_count() >= 6) {
            g_bg_more = true;
            for (uint32_t i = 0; i < kBgMoreThreads; ++i) std::thread(bg_worker, kBgThreads + i).detach();
            MLR_LOGI(kTag, "Background pipeline compiles: %u more threads for compute pipelines ahead of their first dispatch",
                     kBgMoreThreads);
        }
        more = g_bg_more;
        bg_publish_sizes_locked();
        depth = g_hud_q_background.load(std::memory_order_relaxed);
    }
    g_bg_jobs[r].fetch_add(1, std::memory_order_relaxed);
    uint64_t m = g_bg_max_queue.load(std::memory_order_relaxed);
    while (depth > m && !g_bg_max_queue.compare_exchange_weak(m, depth, std::memory_order_relaxed)) {
    }
    if (more) g_bg_work_cv.notify_all();  // one alone may be a thread that does not take such a job
    else g_bg_work_cv.notify_one();
    return true;
}

// A dispatch of the game stands still for the pipeline of a kernel made at `made_ns`: the threads turn to those made with it.
// Takes no lock: a thread between its look and its sleep misses this, and looks again after 200 ms at the latest.
void bg_game_stands(int64_t made_ns) {
    g_cs_wait_made_ns.store(made_ns, std::memory_order_relaxed);
    g_bg_work_cv.notify_all();
}

// The owner goes away: its queued jobs are dropped, its running ones finish first (unless `wait` is off: they do not
// touch the owner). Free when it has none.
void bg_cancel_owner(const void* owner, bool wait = true) {
    if (!owner) return;
    std::vector<BgJob> dropped;  // destroyed after the lock: they release what they hold
    UniqueLock lock(g_bg_mtx);
    if (!g_bg_started) return;
    for (auto& q : g_bg_queues) {
        for (BgJob& j : q) {
            if (j.owner == owner) dropped.push_back(std::move(j));
        }
        std::erase_if(q, [owner](const BgJob& j) { return j.owner == owner; });
    }
    g_bg_cancelled.fetch_add(dropped.size(), std::memory_order_relaxed);
    bg_publish_sizes_locked();
    if (!wait) return;
    g_bg_done_cv.wait(lock.std_lock(), [owner]() MLR_NO_THREAD_SAFETY_ANALYSIS { return g_bg_running_owners.count(owner) == 0; });
}

// Of the full compiles still to do, those whose linked pipeline nothing has drawn with lately.
size_t bg_unwanted_locked() MLR_REQUIRES(g_bg_mtx) {
    const auto& q = g_bg_queues[static_cast<size_t>(BgRank::kReplace)];
    return static_cast<size_t>(std::count_if(q.begin(), q.end(), [](const BgJob& j) { return !bg_drawn_now(j); }));
}
size_t bg_unwanted_now() {
    std::lock_guard lock(g_bg_mtx);
    return bg_unwanted_locked();
}

// What the game wants now, not what the start has left, nor what only fills the cache for the next run: that can wait for
// as long as the phone is hot, and the particle kernels (metal_runtime_particles.inl) would wait with it.
size_t bg_queued() {
    std::lock_guard lock(g_bg_mtx);
    return g_bg_queues[static_cast<size_t>(BgRank::kDispatch)].size() +
           g_bg_queues[static_cast<size_t>(BgRank::kReplace)].size() - bg_unwanted_locked();
}

// shutdown_flush: no new jobs, queued ones dropped, running ones waited for (at most 5 s), so no background thread is
// inside the driver when the device goes away.
void bg_stop() {
    std::deque<BgJob> dropped;  // destroyed after the lock: they release what they hold
    std::deque<BgJob> records;  // written here, after the lock: a few lines and files, no compile
    HotBuilds hot;
    bool ran = false;
    {
        UniqueLock lock(g_bg_mtx);
        if (g_bg_stopped) return;
        g_bg_stopped = true;
        records.swap(g_bg_queues[static_cast<size_t>(BgRank::kRecord)]);
        hot = bg_hot_locked();
        ran = g_bg_done[static_cast<size_t>(BgRank::kReplace)].load() != 0 || !hot.empty();
        for (auto& q : g_bg_queues) {
            std::move(q.begin(), q.end(), std::back_inserter(dropped));
            q.clear();
        }
        bg_publish_sizes_locked();
        g_bg_work_cv.notify_all();
        g_bg_done_cv.wait_for(lock.std_lock(), std::chrono::seconds(5), []() MLR_NO_THREAD_SAFETY_ANALYSIS { return g_bg_running == 0; });
        if (g_bg_started) {
            const auto done = [](BgRank r) { return static_cast<unsigned long long>(g_bg_done[static_cast<size_t>(r)].load()); };
            MLR_LOGI(kTag, "Background pipeline compiles stopped: %llu compute + %llu kernels looked at for their group size + %llu "
                     "full compiles + %llu left by the start done, "
                     "%llu pipelines recorded at their first draw (+%zu now), %llu cancelled with their PSO, %zu queued dropped, "
                     "%.1f s busy in all", done(BgRank::kDispatch), done(BgRank::kAhead), done(BgRank::kReplace), done(BgRank::kRest),
                     done(BgRank::kRecord), records.size(), static_cast<unsigned long long>(g_bg_cancelled.load()),
                     dropped.size(), static_cast<double>(g_bg_busy_ns.load()) * 1e-9);
        }
    }
    for (BgJob& j : records) j.run();
    if (ran) bg_remember_hot(hot);
}

// --- Pipeline libraries -----------------------------------------------------------------------------------------
namespace {
std::mutex g_gpl_mtx;
std::unordered_map<std::string, VkPipeline> g_gpl_libs MLR_GUARDED_BY(g_gpl_mtx);
// Parts a thread is making right now. Another pipeline that needs the same part waits for it instead of compiling the
// shader a second time next to it (one vertex shader goes with many fragment shaders, and several threads build).
std::unordered_set<std::string> g_gpl_making MLR_GUARDED_BY(g_gpl_mtx);
std::condition_variable g_gpl_made_cv;
constexpr size_t kGplMaxLibs = 6000;  // then the map starts over (linked pipelines stay valid without their libraries)
// Library parts dropped when the map started over. Another thread inside gpl_link may still hold one of them (it took
// the raw handle from the map and links with it after building the other parts, which can take long), so they go to
// the retire queue only once no gpl_link is running (GplUse). Until 2026-12-09 they were retired at once.
std::vector<VkPipeline> g_gpl_dropped MLR_GUARDED_BY(g_gpl_mtx);
std::atomic<uint32_t> g_gpl_active{0};  // gpl_link calls past their early returns

// Held by gpl_link while it uses library handles. The last one out retires the dropped parts: a gpl_link that starts
// later finds only parts that are in the map (the dropped ones left it before they were queued here).
struct GplUse {
    GplUse() { g_gpl_active.fetch_add(1); }
    ~GplUse() {
        if (g_gpl_active.fetch_sub(1) != 1) return;
        std::vector<VkPipeline> dropped;
        {
            std::lock_guard lock(g_gpl_mtx);
            if (g_gpl_active.load() != 0) return;  // another one started meanwhile: it retires them
            dropped.swap(g_gpl_dropped);
        }
        if (!dropped.empty()) retire_pipelines(std::move(dropped));
    }
    GplUse(const GplUse&) = delete;
    GplUse& operator=(const GplUse&) = delete;
};
// "Pipeline libraries" log line (perf log, every 10 s) and the totals.
std::atomic<uint64_t> g_gpl_cache_hits{0};   // full pipeline found in the cache (FAIL_ON_PIPELINE_COMPILE_REQUIRED)
std::atomic<uint64_t> g_gpl_cache_ns{0};
std::atomic<uint64_t> g_gpl_linked{0};       // pipelines linked from libraries
std::atomic<uint64_t> g_gpl_link_ns{0};
std::atomic<uint64_t> g_gpl_libs_made{0};    // library parts created (shader parts compile, or hit the cache)
std::atomic<uint64_t> g_gpl_libs_ns{0};
std::atomic<uint64_t> g_gpl_libs_reused{0};
std::atomic<uint64_t> g_gpl_failed{0};       // library path failed; the caller compiled in full
std::atomic<uint64_t> g_gpl_optimized{0};    // full compiles published in pso->optimized
std::atomic<uint64_t> g_gpl_opt_ns{0};
std::atomic<uint64_t> g_gpl_variant_fills{0};  // pass-format / depth-clamp variants: full compile only for the cache

// A driver that ended the process inside a link (note_link_crashed, metal_runtime_core_state.inl): this game's pipelines are
// compiled in full with that driver from then on. The file goes with the game's shaders, and another version of the driver
// has another name.
//
// A driver that keeps refusing links is on its way there. HITMAN with Qualcomm's 512.891.17: 21 links refused of 272 in one
// run and 31 of 163 in the next, the first of them in the first second, and both runs ended inside a link 20 s after the
// start. The same driver refuses 1 - 3 % of the links of other games and goes on. So from the eighth refusal on, if they
// are more than one in twenty, it is as if it had crashed (links_refused_too_often, metal_runtime_link_rule.hpp).
std::atomic<bool> g_links_given_up{false};
bool links_crashed_before() {
    static const bool crashed = [] {
        if (g_debug_opts.pso_library_dir.empty()) return false;
        VkPhysicalDeviceProperties p{};
        vkGetPhysicalDeviceProperties(g_vk->physical_device(), &p);
        std::snprintf(g_link_crash_file, sizeof(g_link_crash_file), "%s/links_crashed_%x_%x", g_debug_opts.pso_library_dir.c_str(),
                      p.vendorID, p.driverVersion);
        if (::access(g_link_crash_file, F_OK) != 0) return false;
        MLR_LOGW(kTag, "Pipeline libraries: off, this driver failed at links of this game's pipelines in an earlier run (%s)", g_link_crash_file);
        return true;
    }();
    return crashed || g_links_given_up.load(std::memory_order_relaxed);
}
void note_link_refused() {
    static std::atomic<uint64_t> s_refused{0};
    const uint64_t refused = s_refused.fetch_add(1, std::memory_order_relaxed) + 1;
    const uint64_t linked = g_gpl_linked.load(std::memory_order_relaxed);
    if (!::machlator::metal::links_refused_too_often(refused, linked) || g_links_given_up.exchange(true)) return;
    MLR_LOGW(kTag, "Pipeline libraries: off, the driver refused %llu links and made %llu: this game's pipelines are compiled whole from "
             "now on", static_cast<unsigned long long>(refused), static_cast<unsigned long long>(linked));
    if (!g_link_crash_file[0]) return;
    if (const int fd = ::open(g_link_crash_file, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644); fd >= 0) {
        static constexpr char kWhy[] = "refused too many links\n";
        (void)!::write(fd, kWhy, sizeof(kWhy) - 1);
        ::close(fd);
    }
}

bool gpl_on() {
    return g_debug_opts.pipeline_library && g_vk && g_vk->supports_pipeline_library() &&
           g_vk->pipeline_library_fast_linking() && g_vk->supports_cache_control() && !t_psolib_warmup &&
           !g_gbuffer_null_fs && !g_gbuffer_null_vs && !g_gbuffer_raster_discard && !links_crashed_before();
}

// A stable name for a function's shader: the hash of its SPIR-V, so that functions with the same shader share their part
// (and two threads that ask for it at once do not both compile it); without it the PSO library key (FNV of stage, name and
// AIR). Up to 0.4.14 a vertex function with its stage-in function linked in had neither and went by its own tag and length:
// two vertex layouts whose shaders are of equal length got one part, made for the first of them.
std::string gpl_fn_key(MlrMTLFunction* fn) {
    char b[64];
    if (fn->spv_hash && !fn->is_fallback) {
        std::snprintf(b, sizeof(b), "w%016llx/%zu", static_cast<unsigned long long>(fn->spv_hash), fn_words(fn));
    } else if (fn->lib_key) {
        std::snprintf(b, sizeof(b), "%016llx%s", static_cast<unsigned long long>(fn->lib_key), fn->is_fallback ? "s" : "");
    } else {
        std::snprintf(b, sizeof(b), "%s/%zu", trace_fn_tag(fn).c_str(), fn_words(fn));
    }
    return b;
}

// Is another thread making the part right now?
bool gpl_part_being_made(const std::string& key) {
    std::lock_guard lock(g_gpl_mtx);
    return g_gpl_making.count(key) != 0;
}

// The library part `key`, made by `fill` when this run has none yet. Created outside the lock. `fn`: the shader of a
// vertex / fragment part (null for the fixed ones), named by the crash report while the driver compiles it.
template <typename Fill>
VkPipeline gpl_lib(const std::string& key, VkGraphicsPipelineLibraryFlagsEXT part, MlrMTLFunction* fn, Fill&& fill) {
    {
        UniqueLock lock(g_gpl_mtx);
        for (;;) {
            if (auto it = g_gpl_libs.find(key); it != g_gpl_libs.end()) {
                g_gpl_libs_reused.fetch_add(1, std::memory_order_relaxed);
                return it->second;
            }
            if (g_gpl_making.insert(key).second) break;  // not there, or the other thread failed: made here
            g_gpl_made_cv.wait(lock.std_lock());
        }
    }
    struct Making {  // until this returns
        const std::string& key;
        ~Making() {
            {
                std::lock_guard lock(g_gpl_mtx);
                g_gpl_making.erase(key);
            }
            g_gpl_made_cv.notify_all();
        }
    } making{key};
    VkGraphicsPipelineLibraryCreateInfoEXT li{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT};
    li.flags = part;
    VkGraphicsPipelineCreateInfo g{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    g.pNext = &li;
    const VkPipelineCreateFlags lib_flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | careful_flags(fn);
    g.flags = lib_flags;
    std::vector<VkShaderModule> temp;
    VkPipeline lib = VK_NULL_HANDLE;
    const bool frag_part = (part & VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT) != 0;
    InflightPipeline* inflight = fn ? inflight_begin() : nullptr;
    if (inflight) {
        std::snprintf(inflight->desc, sizeof(inflight->desc), "pipeline library, %s part: %s=%s(%zu w) %s",
                      frag_part ? "fragment" : "vertex", frag_part ? "fs" : "vs", fn_name_or(fn, "?"), fn_words(fn),
                      trace_fn_tag(fn).c_str());
        inflight_set_stage(inflight, frag_part ? 1 : 0, fn);
        inflight_set_stage(inflight, frag_part ? 0 : 1, nullptr);
    }
    const int64_t t0 = steady_now_ns();
    // fill(g, temp, by_id): 0 = failed, 1 = stage from its module, 2 = stage named by module identifier (asked of the
    // pipeline cache only; a miss fills again from the module, fn_stage_by_identifier).
    int filled = fill(g, temp, true);
    if (filled == 2) {
        g.flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
        g_pipeline_compile_depth.fetch_add(1, std::memory_order_relaxed);
        g_hud_building_gfx.fetch_add(1, std::memory_order_relaxed);
        const VkResult r = vkCreateGraphicsPipelines(g_vk->device(), g_vk->pipeline_cache(), 1, &g, nullptr, &lib);
        g_hud_building_gfx.fetch_sub(1, std::memory_order_relaxed);
        g_pipeline_compile_depth.fetch_sub(1, std::memory_order_relaxed);
        (r == VK_SUCCESS ? g_stat_fn_id_hits : g_stat_fn_id_misses).fetch_add(1, std::memory_order_relaxed);
        if (r != VK_SUCCESS) {
            lib = VK_NULL_HANDLE;
            g.flags = lib_flags;
            filled = fill(g, temp, false);
        } else {
            filled = 0;  // made
        }
    }
    int64_t waited = 0;
    if (filled) {
        const DriverTurn turn;
        waited = turn.waited_ns;
        g_pipeline_compile_depth.fetch_add(1, std::memory_order_relaxed);
        g_hud_building_gfx.fetch_add(1, std::memory_order_relaxed);
        if (vkCreateGraphicsPipelines(g_vk->device(), g_vk->pipeline_cache(), 1, &g, nullptr, &lib) != VK_SUCCESS) {
            lib = VK_NULL_HANDLE;
        }
        g_hud_building_gfx.fetch_sub(1, std::memory_order_relaxed);
        g_pipeline_compile_depth.fetch_sub(1, std::memory_order_relaxed);
    }
    inflight_end(inflight);
    for (VkShaderModule m : temp) vkDestroyShaderModule(g_vk->device(), m, nullptr);
    const int64_t dt = steady_now_ns() - t0 - waited;
    g_gpl_libs_ns.fetch_add(static_cast<uint64_t>(dt), std::memory_order_relaxed);
    g_pipeline_compile_ns.fetch_add(static_cast<uint64_t>(dt), std::memory_order_relaxed);
    if (dt >= kSlowPipelineNs && note_slow_pipeline()) {
        char thread[32] = "?";
        pthread_getname_np(pthread_self(), thread, sizeof(thread));
        MLR_LOGI(kTag, "Slow pipeline compile: %.0f ms, the %s part of a render pipeline, on thread '%s'", static_cast<double>(dt) * 1e-6,
                 part & VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT ? "fragment"
                 : part & VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT ? "vertex" : "fixed",
                 thread);
    }
    if (lib == VK_NULL_HANDLE) return VK_NULL_HANDLE;
    g_gpl_libs_made.fetch_add(1, std::memory_order_relaxed);
    // A part is compile work the driver's cache keeps, like a whole pipeline: it counts for the next save of the cache.
    // Until 0.4.6 only whole pipelines did, so a game that got its pipelines linked from parts (RoboCop: 12 000 of them
    // in 12 min, from about 11 000 parts) never reached a save, and the low memory killer took all that work with it.
    g_pipelines_created.fetch_add(1, std::memory_order_relaxed);
    size_t dropped = 0;
    {
        std::lock_guard lock(g_gpl_mtx);
        if (auto it = g_gpl_libs.find(key); it != g_gpl_libs.end()) {
            vkDestroyPipeline(g_vk->device(), lib, nullptr);
            return it->second;
        }
        if (g_gpl_libs.size() >= kGplMaxLibs) {
            // Pipelines already linked from them do not need them (VK_KHR_pipeline_library); a gpl_link running now
            // may, so they wait for the last one to end (GplUse) and then go through the retire queue.
            dropped = g_gpl_libs.size();
            for (auto& kv : g_gpl_libs) g_gpl_dropped.push_back(kv.second);
            g_gpl_libs.clear();
        }
        g_gpl_libs.emplace(key, lib);
    }
    if (dropped != 0) MLR_LOGI(kTag, "Pipeline libraries: %zu parts made this run, the map starts over", dropped);
    return lib;
}
}  // namespace

#include "metal_runtime_shaders_ahead.inl"

// The pipeline linked from libraries for this state; null = the caller compiles in full. Only the plain case: both game
// stages present, rasterisation on, no debug / experiment stages.
VkPipeline gpl_link(MlrMTLFunction* vs_fn, MlrMTLFunction* fs_fn, bool raster, const RtSignature& sig,
                    const BlendStates& blend, VkPipelineLayout layout, VkRenderPass rp, const VertexInputState* vin,
                    bool depth_clamp) {
    // States this path does not take compile in full. Counted by reason and logged at 1, 2, 4,
    // 8... of each: with Lies of P (UE4) nearly every new pipeline went this way and stalled the frame (log of
    // 0.1.17: 4517 new pipelines, 100 s of compile stalls in 8 minutes, 3 linked), and the log did not say why.
    auto not_taken = [&](int reason) -> VkPipeline {
        static const char* const kWhy[] = {"rasterisation off or no render pass", "no vertex function / its module is gone",
                                           "no fragment function (depth-only)", "the fragment function's module is gone",
                                           "the vertex function is a stub (its pipeline leaves the fragment function out)",
                                           "the fragment function reads varyings the vertex function does not write"};
        static std::atomic<uint64_t> s_n[std::size(kWhy)];
        const uint64_t n = s_n[reason].fetch_add(1, std::memory_order_relaxed) + 1;
        if ((n & (n - 1)) == 0) {
            MLR_LOGI(kTag, "Pipeline libraries: not used, %s: %llu so far (vs=%s fs=%s); compiled in full",
                     kWhy[reason], static_cast<unsigned long long>(n), fn_name_or(vs_fn, "none"), fn_name_or(fs_fn, "none"));
        }
        return VK_NULL_HANDLE;
    };
    if (!raster || rp == VK_NULL_HANDLE || layout == VK_NULL_HANDLE) return not_taken(0);
    // The libraries are built with the shared layout: a framebuffer fetch pipeline (g_fetch_pipeline_layout) is
    // compiled in full.
    if (layout != g_shared_pipeline_layout) return VK_NULL_HANDLE;
    if (!vs_fn || vs_fn->isa != g_cls_function || !fn_has_module(vs_fn)) return not_taken(1);
    if (!fs_fn || fs_fn->isa != g_cls_function) return not_taken(2);
    if (!fn_has_module(fs_fn)) return not_taken(3);
    if (vs_fn->is_fallback && !fs_fn->is_fallback) return not_taken(4);  // see stub_vs_alone in the full compile
    if (varying_gap(vs_fn, fs_fn) != 0) return not_taken(5);              // see note_varying_gap
    depth_clamp = depth_clamp && g_vk->depth_clamp_enabled();
    const GplUse gpl_use;  // the library handles below stay alive until this returns
    shader_ahead_used(vs_fn);
    shader_ahead_used(fs_fn);
    // Vertex input state goes into its own part only: the others are keyed without it.
    GfxFixedState fx(raster, sig, blend, nullptr, depth_clamp);
    GfxFixedState fx_vin(raster, sig, blend, vin, depth_clamp);
    char rpb[32];
    std::snprintf(rpb, sizeof(rpb), "%llx", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(rp)));

    const std::string vi_key = std::string("V|") + (vin ? vin->key : "-") + (vin && vin->dyn_stride_mask ? "|d" : "");
    const VkPipeline vi_lib = gpl_lib(vi_key, VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT, nullptr,
                                      [&](VkGraphicsPipelineCreateInfo& g, std::vector<VkShaderModule>&, bool) -> int {
                                          g.pVertexInputState = &fx_vin.vi;
                                          g.pInputAssemblyState = &fx_vin.ia;
                                          g.pDynamicState = &fx_vin.dyn;
                                          return true;
                                      });
    const VaryingLink link = fn_varying_link(vs_fn, fs_fn);
    const std::string pr_key = "P|" + gpl_fn_key(vs_fn) + "|" + rpb + (depth_clamp ? "|c" : "") + (link.changes_module() ? "|" + link.key() : "");
    const auto make_pr = [&] {
        return gpl_lib(pr_key, VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT, vs_fn,
                                      [&](VkGraphicsPipelineCreateInfo& g, std::vector<VkShaderModule>& temp,
                                          bool by_id) -> int {
                                          static thread_local VkPipelineShaderStageCreateInfo s;
                                          static thread_local VkPipelineShaderStageModuleIdentifierCreateInfoEXT idci;
                                          s = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
                                          s.stage = VK_SHADER_STAGE_VERTEX_BIT;
                                          s.pName = "main";
                                          by_id = by_id && !link.changes_module() && fn_has_identifier(vs_fn);
                                          if (by_id) {
                                              fn_stage_by_identifier(vs_fn, s, idci);
                                          } else {
                                              s.module = fn_module_linked(vs_fn, link, temp);
                                              if (s.module == VK_NULL_HANDLE) return 0;
                                          }
                                          g.stageCount = 1;
                                          g.pStages = &s;
                                          g.pViewportState = &fx.vps;
                                          g.pRasterizationState = &fx.rs;
                                          g.pDynamicState = &fx.dyn;
                                          g.layout = layout;
                                          g.renderPass = rp;
                                          return by_id ? 2 : 1;
                                      });
    };
    // The multisample state (alphaToCoverage) is part of both the fragment-shader and the fragment-output parts, and
    // the two must agree: both keys carry it.
    const char* const a2c = fx.ms.alphaToCoverageEnable ? "|a2c" : "";
    const std::string fs_key = "F|" + gpl_fn_key(fs_fn) + "|" + rpb + a2c;
    const auto make_fs = [&] {
        return gpl_lib(fs_key, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT, fs_fn,
                                      [&](VkGraphicsPipelineCreateInfo& g, std::vector<VkShaderModule>& temp,
                                          bool by_id) -> int {
                                          static thread_local VkPipelineShaderStageCreateInfo s;
                                          static thread_local VkPipelineShaderStageModuleIdentifierCreateInfoEXT idci;
                                          s = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
                                          s.stage = VK_SHADER_STAGE_FRAGMENT_BIT;
                                          s.pName = "main";
                                          s.pNext = g_vk->wave64_stage_pnext(VK_SHADER_STAGE_FRAGMENT_BIT);
                                          by_id = by_id && fn_has_identifier(fs_fn);
                                          if (by_id) {
                                              fn_stage_by_identifier(fs_fn, s, idci);
                                          } else {
                                              s.module = fn_module_for_compile(fs_fn, temp);
                                              if (s.module == VK_NULL_HANDLE) return 0;
                                          }
                                          g.stageCount = 1;
                                          g.pStages = &s;
                                          g.pDepthStencilState = &fx.dss;
                                          g.pMultisampleState = &fx.ms;
                                          g.pDynamicState = &fx.dyn;
                                          g.layout = layout;
                                          g.renderPass = rp;
                                          return by_id ? 2 : 1;
                                      });
    };
    // One vertex shader goes with many fragment shaders, and their pipelines are asked for together: while another thread
    // compiles the vertex shader this one compiles its own fragment shader instead of standing by.
    VkPipeline pr_lib = VK_NULL_HANDLE, fs_lib = VK_NULL_HANDLE;
    if (gpl_part_being_made(pr_key)) {
        fs_lib = make_fs();
        pr_lib = make_pr();
    } else {
        pr_lib = make_pr();
        fs_lib = make_fs();
    }
    std::string fo_key = std::string("O|") + rpb + a2c + "|";
    fo_key.append(reinterpret_cast<const char*>(fx.cbas.data()),
                  fx.n_color * sizeof(VkPipelineColorBlendAttachmentState));
    const VkPipeline fo_lib = gpl_lib(fo_key, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT, nullptr,
                                      [&](VkGraphicsPipelineCreateInfo& g, std::vector<VkShaderModule>&, bool) -> int {
                                          g.pColorBlendState = &fx.cb;
                                          g.pMultisampleState = &fx.ms;
                                          g.pDynamicState = &fx.dyn;
                                          g.renderPass = rp;
                                          return true;
                                      });
    if (!vi_lib || !pr_lib || !fs_lib || !fo_lib) {
        if (g_gpl_failed.fetch_add(1, std::memory_order_relaxed) < 8) {
            MLR_LOGW(kTag, "Pipeline libraries: a part failed (vi=%d vs=%d fs=%d out=%d) for vs=%s %s fs=%s %s; compiled in "
                     "full", vi_lib ? 1 : 0, pr_lib ? 1 : 0, fs_lib ? 1 : 0, fo_lib ? 1 : 0, fn_name_or(vs_fn, "?"),
                     trace_fn_tag(vs_fn).c_str(), fn_name_or(fs_fn, "?"), trace_fn_tag(fs_fn).c_str());
        }
        return VK_NULL_HANDLE;
    }
    const VkPipeline libs[4] = {vi_lib, pr_lib, fs_lib, fo_lib};
    VkPipelineLibraryCreateInfoKHR lci{VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR};
    lci.libraryCount = 4;
    lci.pLibraries = libs;
    VkGraphicsPipelineCreateInfo g{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    g.pNext = &lci;
    g.layout = layout;
    g.renderPass = rp;
    VkPipeline pipe = VK_NULL_HANDLE;
    InflightPipeline* inflight = inflight_begin();
    if (inflight) {
        std::snprintf(inflight->desc, sizeof(inflight->desc), kLinkInFlight "vs=%s(%zu w) %s "
                      "fs=%s(%zu w) %s", fn_name_or(vs_fn, "?"), fn_words(vs_fn), trace_fn_tag(vs_fn).c_str(),
                      fn_name_or(fs_fn, "?"), fn_words(fs_fn), trace_fn_tag(fs_fn).c_str());
        inflight_set_stage(inflight, 0, vs_fn);
        inflight_set_stage(inflight, 1, fs_fn);
    }
    const int64_t t0 = steady_now_ns();
    const VkResult r = vkCreateGraphicsPipelines(g_vk->device(), VK_NULL_HANDLE, 1, &g, nullptr, &pipe);
    inflight_end(inflight);
    const int64_t dt = steady_now_ns() - t0;
    g_gpl_link_ns.fetch_add(static_cast<uint64_t>(dt), std::memory_order_relaxed);
    g_pipeline_compile_ns.fetch_add(static_cast<uint64_t>(dt), std::memory_order_relaxed);
    if (r != VK_SUCCESS) {
        if (g_gpl_failed.fetch_add(1, std::memory_order_relaxed) < 8) {
            MLR_LOGW(kTag, "Pipeline libraries: link failed (%d) for vs=%s %s fs=%s %s (vertex outputs 0x%x, read "
                     "0x%x); compiled in full", static_cast<int>(r), fn_name_or(vs_fn, "?"), trace_fn_tag(vs_fn).c_str(),
                     fn_name_or(fs_fn, "?"), trace_fn_tag(fs_fn).c_str(), link.written, fs_fn->frag_input_mask);
        }
        note_link_refused();
        return VK_NULL_HANDLE;
    }
    const uint64_t n = g_gpl_linked.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 3) {
        MLR_LOGI(kTag, "Pipeline libraries: linked pipeline #%llu in %.2f ms (vs=%s fs=%s); the full compile follows "
                 "in the background", static_cast<unsigned long long>(n), static_cast<double>(dt) * 1e-6,
                 fn_name_or(vs_fn, "?"), fn_name_or(fs_fn, "?"));
    }
    return pipe;
}

// A pipeline for this build without a full compile on the calling thread: the full pipeline when the cache has it
// (*linked = false), else one linked from libraries (*linked = true; the caller queues the full compile). Null = the
// path is off or failed: the caller compiles in full.
VkPipeline gpl_fast_pipeline(const GfxBuild& b, bool* linked) {
    *linked = false;
    if (!gpl_on()) return VK_NULL_HANDLE;
    if (!b.not_cached) {
        const int64_t t0 = steady_now_ns();
        const VkPipeline p = gfx_build_full(b, /*cache_only=*/true, false);
        g_gpl_cache_ns.fetch_add(static_cast<uint64_t>(steady_now_ns() - t0), std::memory_order_relaxed);
        if (p != VK_NULL_HANDLE) {
            g_gpl_cache_hits.fetch_add(1, std::memory_order_relaxed);
            return p;
        }
    }
    const VkPipeline p = gpl_link(b.vs.fn, b.fs.fn, b.raster, b.sig, b.blend, b.layout, b.rp, b.vin, b.clamp);
    // Not recorded in the PSO library here: at its first draw (gpl_full_compile_on_draw). Until 0.4.9 every linked
    // pipeline was recorded when made, so a game's own pipeline precache (RoboCop: ~12 000 PSOs behind "Loading PSO",
    // most never drawn with) went into the library whole, and our warm-up compiled all of them in full at the next
    // starts, before and beside the game's own precache of the same list.
    if (p != VK_NULL_HANDLE) *linked = true;
    return p;
}

// Where the full compile of a PSO's linked pipeline goes. The job and the PSO share it: the PSO can go away while the
// compile runs (gpl_forget_pso), and nobody waits. Until 0.3.80 releasing a pipeline state waited for its full compile,
// up to seconds on the game's thread.
struct FullCompileTicket {
    std::mutex mtx;
    MlrMTLRenderPipelineState* pso MLR_GUARDED_BY(mtx) = nullptr;
};

// The full compile of a PSO that got a linked pipeline; published in pso->optimized.
void gpl_queue_full_compile(MlrMTLRenderPipelineState* pso, const GfxBuild& b) {
    auto ticket = std::make_shared<FullCompileTicket>();
    {
        std::lock_guard lock(ticket->mtx);
        ticket->pso = pso;
    }
    pso->full_compile = new std::shared_ptr<FullCompileTicket>(ticket);
    auto build = std::make_shared<const GfxBuild>(b);
    bg_submit(ticket.get(), BgRank::kReplace, [ticket, build] {
        const int64_t t0 = steady_now_ns();
        const VkPipeline p = gfx_build_full(*build, false, /*no_stub_retry=*/true);
        g_gpl_opt_ns.fetch_add(static_cast<uint64_t>(steady_now_ns() - t0), std::memory_order_relaxed);
        if (p == VK_NULL_HANDLE) return;  // the linked pipeline stays
        {
            std::lock_guard lock(ticket->mtx);
            if (ticket->pso) {
                ticket->pso->optimized.store(p, std::memory_order_release);
                g_gpl_optimized.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
        vkDestroyPipeline(g_vk->device(), p, nullptr);  // the PSO is gone; the cache entry stays for the next one
    }, [ticket]() -> uint64_t {
        std::lock_guard lock(ticket->mtx);
        return ticket->pso ? ticket->pso->linked_uses.load(std::memory_order_relaxed) : 0;
    }, build);
}

// Linked pipelines whose full compile waits for their first draw ("Pipeline libraries" line).
std::atomic<int64_t> g_gpl_full_unused{0};

// A linked pipeline the game has begun to draw with goes into the PSO library (states.txt, and the files of shaders it
// has not seen), for the warm-up of the next starts; on a background thread (BgRank::kRecord), not the one recording the
// draw: it writes files. Its full compile records it again, but may be dropped with its PSO.
void gpl_record_drawn(const GfxBuild& b) {
    const bool clamp = b.clamp && g_vk->depth_clamp_enabled();
    auto record = [b, clamp] {
        psolib_record_graphics(b.vs.fn, b.fs.fn, b.raster, b.sig, b.blend, b.vin, clamp, /*in_cache=*/false);
    };
    if (!bg_submit(nullptr, BgRank::kRecord, record)) record();  // the queue is stopped: the game is ending
}

// A PSO got a linked pipeline: its full compile is kept for its first draw (gpl_full_compile_on_draw). Until 0.4.6 it was
// queued at once: RoboCop's pipeline precache makes 12 000 PSOs that are mostly never drawn with, and their full compiles
// kept the background threads busy for the whole run (12 487 queued after 12 min, done at about one a second) after the
// game's own compiling had ended, each one more pipeline in memory.
void gpl_want_full_compile(MlrMTLRenderPipelineState* pso, const GfxBuild& b) {
    if (GfxBuild* old = pso->full_wanted.exchange(new GfxBuild(b), std::memory_order_acq_rel)) {
        delete old;
    } else {
        g_gpl_full_unused.fetch_add(1, std::memory_order_relaxed);
    }
}

// A draw with the PSO's linked pipeline: its full compile is queued now (once).
void gpl_full_compile_on_draw(MlrMTLRenderPipelineState* pso) {
    if (pso->full_wanted.load(std::memory_order_relaxed) == nullptr) {
        if (const uint32_t n = pso->linked_uses.load(std::memory_order_relaxed)) {
            pso->linked_uses.store(n + 1, std::memory_order_relaxed);
        }
        return;
    }
    GfxBuild* b = pso->full_wanted.exchange(nullptr, std::memory_order_acq_rel);
    if (!b) return;
    pso->linked_uses.store(1, std::memory_order_relaxed);
    g_gpl_full_unused.fetch_sub(1, std::memory_order_relaxed);
    // Into the PSO library now that it is drawn with: a linked pipeline never drawn with stays out of it, so the warm-up
    // of the next starts builds only what the game draws, not its whole pipeline precache.
    gpl_record_drawn(*b);
    if (!pso->full_compile) gpl_queue_full_compile(pso, *b);
    delete b;
}

// The PSO goes away: its full compile is dropped if it has not begun, and left to itself if it has.
void gpl_forget_pso(MlrMTLRenderPipelineState* pso) {
    if (GfxBuild* b = pso->full_wanted.exchange(nullptr, std::memory_order_acq_rel)) {
        g_gpl_full_unused.fetch_sub(1, std::memory_order_relaxed);
        delete b;
    }
    if (!pso->full_compile) return;
    {
        std::lock_guard lock((*pso->full_compile)->mtx);
        (*pso->full_compile)->pso = nullptr;
    }
    bg_cancel_owner(pso->full_compile->get(), /*wait=*/false);
    delete pso->full_compile;
    pso->full_compile = nullptr;
}

// A pass-format / depth-clamp variant that got a linked pipeline: it keeps it for this run, and the full compile only
// fills the pipeline cache for the next one. Variants are made at their first draw: recorded at once.
void gpl_queue_cache_fill(const GfxBuild& b) {
    gpl_record_drawn(b);
    if (only_drawn()) return;
    bg_submit(nullptr, BgRank::kReplace, [b] {
        const VkPipeline p = gfx_build_full(b, false, /*no_stub_retry=*/true);
        if (p != VK_NULL_HANDLE) {
            vkDestroyPipeline(g_vk->device(), p, nullptr);  // never bound: only the cache entry is wanted
            g_gpl_variant_fills.fetch_add(1, std::memory_order_relaxed);
        }
    });
}

// "Pipeline libraries" line of the perf log (10 s windows); nothing when the window had no new pipeline.
void log_gpl_window(double secs) {
    log_shaders_ahead(secs);
    struct Snap {
        uint64_t hits, hit_ns, linked, link_ns, made, made_ns, reused, failed, opt, opt_ns, fills;
        uint64_t jh, jl, dh, dl, rest, busy, rec;
    };
    static Snap prev{};
    const auto jobs = [](BgRank r) { return g_bg_jobs[static_cast<size_t>(r)].load(); };
    const auto done = [](BgRank r) { return g_bg_done[static_cast<size_t>(r)].load(); };
    const Snap cur{g_gpl_cache_hits.load(), g_gpl_cache_ns.load(), g_gpl_linked.load(), g_gpl_link_ns.load(),
                   g_gpl_libs_made.load(), g_gpl_libs_ns.load(), g_gpl_libs_reused.load(), g_gpl_failed.load(),
                   g_gpl_optimized.load(), g_gpl_opt_ns.load(), g_gpl_variant_fills.load(),
                   jobs(BgRank::kDispatch), jobs(BgRank::kReplace), done(BgRank::kDispatch), done(BgRank::kReplace),
                   done(BgRank::kRest), g_bg_busy_ns.load(), jobs(BgRank::kRecord)};
    const Snap d{cur.hits - prev.hits, cur.hit_ns - prev.hit_ns, cur.linked - prev.linked, cur.link_ns - prev.link_ns,
                 cur.made - prev.made, cur.made_ns - prev.made_ns, cur.reused - prev.reused, cur.failed - prev.failed,
                 cur.opt - prev.opt, cur.opt_ns - prev.opt_ns, cur.fills - prev.fills, cur.jh - prev.jh,
                 cur.jl - prev.jl, cur.dh - prev.dh, cur.dl - prev.dl, cur.rest - prev.rest, cur.busy - prev.busy,
                 cur.rec - prev.rec};
    prev = cur;
    if (d.hits + d.linked + d.made + d.opt + d.jh + d.jl + d.dh + d.dl + d.rest + d.rec == 0) return;
    auto ms = [](uint64_t ns) { return static_cast<double>(ns) * 1e-6; };
    MLR_LOGI(kTag,
             "Pipeline libraries %.1fs: %llu PSOs from the cache (%.0f ms), %llu linked (%.0f ms) from %llu new parts "
             "(%.0f ms; %llu parts reused), %llu failed -> full | background: %llu full compiles published (%.0f ms), "
             "%llu variant cache fills, compute queued %llu done %llu, full queued %llu done %llu, left by the start done "
             "%llu, busy %.0f ms, queued now %u (%zu of them for pipelines not drawn with lately); %lld linked ones not drawn "
             "with yet (their full compile waits, and they stay out of the PSO library); %llu linked ones drawn with for the "
             "first time, recorded for the warm-up",
             secs, static_cast<unsigned long long>(d.hits), ms(d.hit_ns), static_cast<unsigned long long>(d.linked),
             ms(d.link_ns), static_cast<unsigned long long>(d.made), ms(d.made_ns),
             static_cast<unsigned long long>(d.reused), static_cast<unsigned long long>(d.failed),
             static_cast<unsigned long long>(d.opt), ms(d.opt_ns), static_cast<unsigned long long>(d.fills),
             static_cast<unsigned long long>(d.jh), static_cast<unsigned long long>(d.dh),
             static_cast<unsigned long long>(d.jl), static_cast<unsigned long long>(d.dl),
             static_cast<unsigned long long>(d.rest), ms(d.busy), g_hud_q_background.load(std::memory_order_relaxed),
             bg_unwanted_now(),
             static_cast<long long>(g_gpl_full_unused.load(std::memory_order_relaxed)), static_cast<unsigned long long>(d.rec));
}
