// metal_runtime.cpp, part: compute work of a second MTLCommandQueue in front of a frame that is committed and not begun.
// Included by metal_runtime.cpp inside its anonymous namespace, at this point of the file: one translation unit,
// so everything above in metal_runtime.cpp and its earlier parts is visible here (docs/runtime-audit.md,
// phase 5: split without changing the compiled code).

// Which command buffer goes when: QueueAhead (metal_runtime_queue_ahead.hpp, with the reason). Here:
//   * -commit asks admit(): a command buffer goes on the direct way, or stands and is submitted by a thread of ours
//     (mlr-cb-ahead) as the completion thread reports finished ones. The game's thread waits here for the frame before
//     (frame_before), as it does in present_after_commit;
//   * present_after_commit of a held one runs on a second thread (mlr-cb-shown): with it come the statistics, the log lines
//     and the files written with them. In the run 174427 they kept the first thread for 76 ms, and the GPU had nothing to do;
//   * a held one has no number and no fence, and counts as open until it is submitted, so that nothing it uses is freed
//     (open_cmdbufs.hpp): the same as with MTLEvents (mtl_events), which hold command buffers back since 0.5.91;
//   * nothing is held while something else decides about the order or the pace of the frames (who_decides): MTLEvents, -enqueue,
//     GPU waits for shared events, frame generation, low latency; nor while textures share memory in the game's heaps, where
//     the zeroing of a new one (flush_init_locked) would come before a held command buffer that still reads the old one;
//   * whoever waits on the CPU for a held command buffer lets it go, with those before it. A wait for one that is not held
//     changes nothing: Death Stranding does that in every frame;
//   * short ones go to the driver in one vkQueueSubmit (cb_commit_joined), which is one fence: a command buffer that tells a
//     shared event or that the CPU reads something back from is the last of its submission. The completed handlers of the
//     others run a millisecond late at the most (QueueAhead::kTogetherNs).
// Only with MACHLATOR_QUEUE_AHEAD=1, which Death Stranding's profile sets (runtime/profiles/deathstranding; Debug > Runtime
// switches turns it off); else everything goes in the order of -commit. The log line tells in both cases how long the other queue's work took to come back.
namespace queue_ahead {
constexpr int64_t kStuckNs = 1'000'000'000;

bool switched_on() {
    static const bool s_on = [] {
        const char* v = std::getenv("MACHLATOR_QUEUE_AHEAD");
        const bool on = v && v[0] == '1';
        if (on) MLR_LOGI(kTag, "Second command queue: its compute work may go in front of a frame that is not begun (MACHLATOR_QUEUE_AHEAD=1)");
        return on;
    }();
    return s_on;
}

std::mutex g_mtx;
std::condition_variable g_pump_cv;  // for the thread below: something may go
std::condition_variable g_left_cv;  // a held command buffer has left, or the thread below that presents has nothing to do
std::condition_variable g_show_cv;  // for that thread
// Under g_mtx, all of these.
QueueAhead g_rule;
bool g_started = false, g_flush = false;
int64_t g_moved_ns = 0;  // when the GPU last finished something, or something was submitted
uint64_t g_gone_ticket = 0;
uint64_t g_ticket_seq[8]{};  // the submission of a held present, by its ticket
std::deque<PendingPresent> g_show;  // submitted; present_after_commit follows (show_main)
uint64_t g_show_seq = 0;            // the submission of the last of them
std::atomic<uint32_t> g_showing{0};  // of g_show, and the one the thread is at

std::atomic<bool> g_seen{false};   // the game has committed such work (alone_in_queue); up to then nobody takes g_mtx
std::atomic<uint32_t> g_held{0};   // g_rule.size()
std::atomic<const char*> g_why{"not asked yet"};  // what who_decides() said last; null: held ones stand by this rule
thread_local bool t_pump = false;
bool on_own_thread() { return t_pump; }
// For the log line, since the last one.
std::atomic<uint64_t> g_stat_apart{0}, g_stat_apart_ns{0}, g_stat_apart_max_ns{0}, g_stat_in_front{0}, g_stat_in_front_of{0};
std::atomic<uint64_t> g_stat_held{0}, g_stat_held_ns{0}, g_stat_held_max_ns{0};
std::atomic<uint64_t> g_stat_before_ns{0}, g_stat_let_go{0}, g_stat_hand_max_ns{0}, g_stat_joined{0};

void note_max(std::atomic<uint64_t>& max, uint64_t v) {
    uint64_t seen = max.load(std::memory_order_relaxed);
    while (v > seen && !max.compare_exchange_weak(seen, v, std::memory_order_relaxed)) {}
}

// Nothing but dispatches that were given no texture, and the CPU is told of its end by a shared event. What a kernel reads
// through an argument table is not looked at: between two queues of a Mac only an event orders that, too.
bool alone_in_queue(const MlrMTLCommandBuffer* cb) {
    return cb->signals_event && cb->has_compute.load(std::memory_order_relaxed) &&
           !cb->beyond_compute.load(std::memory_order_relaxed) && !cb->pending_present && cb->acquire_sem == VK_NULL_HANDLE &&
           cb->cmd != VK_NULL_HANDLE;
}

// Something else decides about the order: what, for the log. Null: this rule may hold command buffers.
const char* who_decides(int64_t now) {
    if (!switched_on()) return "switched off";
    if (mtl_events::g_used.load(std::memory_order_relaxed) != 0) return "the game uses MTLEvents";
    if (enqueue_order::g_used.load(std::memory_order_relaxed) != 0) return "the game uses -enqueue";
    if (ev_order::g_waits.load(std::memory_order_relaxed) != 0) return "the game has the GPU wait for shared events";
    if (low_latency::g_on.load(std::memory_order_relaxed)) return "low latency is on";
    if (limit_at_present::g_on.load(std::memory_order_relaxed)) return "the frame rate limit is held at the present";
    // wanted(), not armed(): a Lossless.dll that is there with frame generation off (x0) changes nothing (0.6.30 took it for
    // frame generation, and the rule never ran).
    if (fsr_present_on() || framegen::wanted() || game_fg::active(now) || external_fg::active(now)) return "frame generation is on";
    if (heapmem::tex_place_on()) return "textures lie in the game's heap memory";
    if (legacy_recording_lock()) return "the old recording lock is on";
    if (g_submit_failed.load(std::memory_order_relaxed)) return "a submission failed";
    return nullptr;
}

// The thread that presents what was held.
void show_main() {
    pthread_setname_np(pthread_self(), "mlr-cb-shown");
    machlator::darwin::apply_runtime_thread_policy("present");
    for (;;) {
        PendingPresent pp;
        {
            std::unique_lock lock(g_mtx);
            g_show_cv.wait(lock, [] { return !g_show.empty(); });
            pp = std::move(g_show.front());
            g_show.pop_front();
        }
        {
            objc::AutoreleasePoolScope pool;
            present_after_commit(pp);
        }
        {
            std::lock_guard lock(g_mtx);
            g_showing.fetch_sub(1, std::memory_order_release);
        }
        g_left_cv.notify_all();
    }
}

// Before another thread presents: the held ones come first.
void wait_shown() {
    if (g_showing.load(std::memory_order_acquire) == 0) return;
    std::unique_lock lock(g_mtx);
    g_left_cv.wait_for(lock, std::chrono::milliseconds(500), [] { return g_showing.load(std::memory_order_acquire) == 0; });
}

// The thread that submits what was held.
void pump_main() {
    pthread_setname_np(pthread_self(), "mlr-cb-ahead");
    machlator::darwin::apply_runtime_thread_policy("submission");
    t_pump = true;
    std::vector<QueueAhead::Held> go;  // one submission
    std::vector<MlrMTLCommandBuffer*> first;
    for (;;) {
        go.clear();
        first.clear();
        {
            std::unique_lock lock(g_mtx);
            for (;;) {
                const int64_t now = mono_now_ns();
                if (g_rule.empty()) {
                    g_flush = false;
                    g_pump_cv.wait(lock);
                    continue;
                }
                const bool stuck = now - g_moved_ns > kStuckNs;
                const bool all = g_flush || stuck || g_why.load(std::memory_order_relaxed) != nullptr ||
                                 g_submit_failed.load(std::memory_order_relaxed);
                if (g_rule.next(all, now)) {
                    go.push_back(g_rule.held(0));
                    for (size_t i = 1, n = all ? 1 : g_rule.together(); i < n; ++i) {
                        auto* before = static_cast<MlrMTLCommandBuffer*>(go.back().cb);
                        if (!cb_may_join(before)) break;
                        first.push_back(before);
                        go.push_back(g_rule.held(i));
                    }
                    if (stuck && !g_flush) {
                        g_flush = true;
                        static std::atomic<uint32_t> s_log{0};
                        if (s_log.fetch_add(1, std::memory_order_relaxed) < 5) {
                            MLR_LOGW(kTag, "Second command queue: the GPU finished nothing for %.0f ms: the %zu held command buffers "
                                     "go now", static_cast<double>(now - g_moved_ns) / 1e6, g_rule.size());
                        }
                    }
                    break;
                }
                g_pump_cv.wait_for(lock, std::chrono::milliseconds(20));
            }
        }
        objc::AutoreleasePoolScope pool;
        const QueueAhead::Held& h = go.back();  // the only one that may present
        auto* cb = static_cast<MlrMTLCommandBuffer*>(h.cb);
        const int32_t tid = cb->commit_tid;
        PendingPresent pp;
        const int64_t t0 = mono_now_ns();
        if (first.empty()) cb_commit_final(cb, pp);
        else cb_commit_joined(first, cb, pp);
        const int64_t t1 = mono_now_ns();
        note_max(g_stat_hand_max_ns, static_cast<uint64_t>(std::max<int64_t>(0, t1 - t0)));
        for (const QueueAhead::Held& g : go) {
            const uint64_t held_ns = static_cast<uint64_t>(std::max<int64_t>(0, t1 - g.since));
            g_stat_held.fetch_add(1, std::memory_order_relaxed);
            g_stat_held_ns.fetch_add(held_ns, std::memory_order_relaxed);
            note_max(g_stat_held_max_ns, held_ns);
        }
        g_stat_joined.fetch_add(first.size(), std::memory_order_relaxed);
        {
            std::lock_guard lock(g_mtx);
            if (pp.active) {
                pp.skip_in_flight_wait = true;  // the game's thread does it: frame_before
                pp.game_tid = tid;
                g_show_seq = pp.submit_seq;
                g_showing.fetch_add(1, std::memory_order_release);
                g_show.push_back(std::move(pp));
                g_show_cv.notify_one();
            }
            if (h.ticket) {
                g_gone_ticket = h.ticket;
                g_ticket_seq[h.ticket % std::size(g_ticket_seq)] = cb->submit_seq;
            }
            for (size_t i = 0; i < go.size(); ++i) g_rule.gone();
            g_held.store(static_cast<uint32_t>(g_rule.size()), std::memory_order_release);
        }
        g_left_cv.notify_all();
        for (const QueueAhead::Held& g : go) objc::release_object(static_cast<MlrMTLCommandBuffer*>(g.cb));
    }
}

// A present was held: its thread waits until the GPU finished the frame before, as present_after_commit has it wait (in_flight).
// That frame is `ticket`, if it was held as well and had not left yet, else submission `seq`.
void frame_before(uint64_t ticket, uint64_t seq) {
    const int64_t t0 = mono_now_ns();
    if (ticket != 0) {
        std::unique_lock lock(g_mtx);
        if (!g_left_cv.wait_for(lock, std::chrono::milliseconds(500), [ticket] { return g_gone_ticket >= ticket; })) return;
        seq = g_ticket_seq[ticket % std::size(g_ticket_seq)];
        if (const int64_t t1 = mono_now_ns(); t1 > t0) stage0::note_pace(stage0::kPaceInFlight, t0, t1);
    }
    in_flight::wait(seq);
    plain_present_stats::note_wait(mono_now_ns() - t0);
}

// -commit of a buffer whose turn it is. True: it goes now, on the direct way. False: it stands, the thread above submits it.
bool admit(MlrMTLCommandBuffer* cb) {
    const bool alone = alone_in_queue(cb);
    if (!g_seen.load(std::memory_order_acquire)) {
        if (!alone) return true;
        g_seen.store(true, std::memory_order_release);
    }
    if (t_pump) return true;
    const int64_t now = mono_now_ns();
    const char* const why = who_decides(now);
    const bool on = why == nullptr;
    staging_check::on_game_commit(cb);  // it may be held (performance diagnostics)
    g_why.store(why, std::memory_order_relaxed);
    const bool presents = cb->pending_present != nullptr;
    // Whether this thread has to wait for the frame before (not the present worker, in_flight, and nothing that finishes frames).
    const bool paced = presents && !cb->skip_in_flight_wait && !t_completion_thread && !scheduled_dispatch::t_handler_thread;
    const QueueAhead::Commit c{.cb = cb, .queue = cb->queue, .alone = alone,
                               .renders = presents || cb->has_render.load(std::memory_order_relaxed), .presents = presents,
                               .joins = !presents && !cb->signals_event && cb->host_read_writes.empty()};
    uint64_t before_ticket = 0, before_seq = 0;
    {
        std::unique_lock lock(g_mtx);
        if (!on && !g_rule.empty()) {  // frame generation was switched on, for one: what is held goes first, then this one
            g_flush = true;
            g_pump_cv.notify_one();
            g_left_cv.wait_for(lock, std::chrono::milliseconds(500), [] { return g_rule.empty(); });
        }
        bool apart = false;
        const bool stands = g_rule.stands(c, on, now, &apart);
        cb->apart = apart;
        if (apart) g_stat_before_ns.fetch_add(static_cast<uint64_t>(g_rule.flying_ns()), std::memory_order_relaxed);
        if (!stands) {
            if (apart && !g_rule.empty()) {
                g_stat_in_front.fetch_add(1, std::memory_order_relaxed);
                g_stat_in_front_of.fetch_add(g_rule.size(), std::memory_order_relaxed);
                static std::atomic<bool> s_logged{false};
                if (!s_logged.exchange(true, std::memory_order_relaxed)) {
                    MLR_LOGI(kTag, "Second command queue: the game waits on the CPU for compute work it keeps in a queue of its own "
                             "(%p). It goes in front of the part of a frame the GPU was not given yet; frames are handed over "
                             "piece by piece (MACHLATOR_QUEUE_AHEAD=1)", cb->queue);
                }
            }
            lock.unlock();
            if (presents) wait_shown();
            return true;
        }
        if (presents) {
            before_ticket = g_rule.last_present();
            if (before_ticket == 0) before_seq = std::max(in_flight::last(), g_show_seq);
        }
        objc::retain_object(cb);  // the game may drop its reference right after -commit
        cb->commit_tid = static_cast<int32_t>(gettid());
        if (g_rule.empty()) g_moved_ns = now;
        g_rule.hold(c, now);
        g_held.store(static_cast<uint32_t>(g_rule.size()), std::memory_order_release);
        if (!g_started) {
            g_started = true;
            std::thread(pump_main).detach();
            std::thread(show_main).detach();
        }
        if (g_rule.next(g_flush, now) || g_rule.size() == 1) g_pump_cv.notify_one();
    }
    machlator::darwin::placement::note_commit();
    if (paced) frame_before(before_ticket, before_seq);
    return false;
}

// Under g_submit_mtx, for every command buffer as it gets its number (cb_number_locked).
void on_number(const MlrMTLCommandBuffer* cb) {
    if (!g_seen.load(std::memory_order_acquire)) return;
    std::lock_guard lock(g_mtx);
    g_moved_ns = cb->submit_ns;
    g_rule.submitted(cb->submit_seq, cb->apart, cb->pending_present != nullptr, cb->submit_ns, cb->goes_on);
}

// Completion thread, for every command buffer as soon as the GPU is done with it.
void on_done(const MlrMTLCommandBuffer* cb, uint64_t seq, int64_t ran_ns, int64_t done_ns) {
    if (!g_seen.load(std::memory_order_acquire)) return;
    if (cb->apart) {
        const uint64_t took = static_cast<uint64_t>(std::max<int64_t>(0, done_ns - cb->commit_call_ns));
        g_stat_apart.fetch_add(1, std::memory_order_relaxed);
        g_stat_apart_ns.fetch_add(took, std::memory_order_relaxed);
        note_max(g_stat_apart_max_ns, took);
    }
    bool wake;
    {
        std::lock_guard lock(g_mtx);
        g_moved_ns = done_ns;
        g_rule.finished(seq, ran_ns, done_ns);
        wake = g_rule.next(false, done_ns) != nullptr;
    }
    if (wake) g_pump_cv.notify_one();
}

bool any_held() { return g_held.load(std::memory_order_acquire) != 0; }

// -nextDrawable gets no image, or the game waits: nothing stays held.
void let_go() {
    if (!any_held()) return;
    {
        std::lock_guard lock(g_mtx);
        if (g_rule.empty()) return;
        g_flush = true;
    }
    g_pump_cv.notify_one();
}

// The game waits on the CPU for this buffer: until it is submitted.
void wait_for(const MlrMTLCommandBuffer* cb) {
    if (!cb || t_pump || !any_held()) return;
    std::unique_lock lock(g_mtx);
    if (!g_rule.let_go(cb)) return;
    g_stat_let_go.fetch_add(1, std::memory_order_relaxed);
    g_pump_cv.notify_one();
    g_left_cv.wait(lock, [cb] { return !g_rule.holds(cb); });
}

// The game began to use MTLEvents, which have an order of their own: it starts with nothing held.
void wait_empty() {
    if (t_pump) return;
    if (any_held()) {
        let_go();
        std::unique_lock lock(g_mtx);
        g_left_cv.wait(lock, [] { return g_rule.empty(); });
    }
    wait_shown();
}

void log_window(double secs, uint64_t frames) {
    const uint64_t n = g_stat_apart.exchange(0, std::memory_order_relaxed);
    const uint64_t ns = g_stat_apart_ns.exchange(0, std::memory_order_relaxed), max = g_stat_apart_max_ns.exchange(0, std::memory_order_relaxed);
    const uint64_t front = g_stat_in_front.exchange(0, std::memory_order_relaxed), of = g_stat_in_front_of.exchange(0, std::memory_order_relaxed);
    const uint64_t held = g_stat_held.exchange(0, std::memory_order_relaxed), held_ns = g_stat_held_ns.exchange(0, std::memory_order_relaxed);
    const uint64_t held_max = g_stat_held_max_ns.exchange(0, std::memory_order_relaxed);
    const uint64_t before = g_stat_before_ns.exchange(0, std::memory_order_relaxed), let = g_stat_let_go.exchange(0, std::memory_order_relaxed);
    const uint64_t hand_max = g_stat_hand_max_ns.exchange(0, std::memory_order_relaxed), joined = g_stat_joined.exchange(0, std::memory_order_relaxed);
    if (n == 0 && held == 0) return;
    int64_t dry_ns = 0, work_ns = 0;
    uint64_t dry = 0;
    {
        std::lock_guard lock(g_mtx);
        dry = g_rule.take_dry(&dry_ns);
        work_ns = g_rule.work_ns();
    }
    const char* const why = g_why.load(std::memory_order_relaxed);
    const auto avg = [](uint64_t sum, uint64_t count) { return count ? static_cast<double>(sum) / static_cast<double>(count) : 0.0; };
    MLR_LOGI(kTag, "Second command queue %.1fs (%s%s): %llu command buffers of its compute work, done %.1f ms after -commit on average "
             "(%.1f at most) | %llu of them went in front of %.1f held ones | held %.1f command buffers a frame, %.1f ms on average "
             "(%.1f at most), %.1f of them a frame in one submission with the next, the GPU was given %.1f ms of work at a time | it "
             "ran dry meanwhile %llu times, %.1f ms | "
             "%.1f ms of work before each of the compute ones | %llu waits for a held one, the longest hand-over %.1f ms",
             secs, why ? "in the order of -commit: " : "goes in front", why ? why : "", static_cast<unsigned long long>(n), avg(ns, n) / 1e6,
             static_cast<double>(max) / 1e6, static_cast<unsigned long long>(front), avg(of, front), avg(held, frames),
             avg(held_ns, held) / 1e6, static_cast<double>(held_max) / 1e6, avg(joined, frames), static_cast<double>(work_ns) / 1e6,
             static_cast<unsigned long long>(dry), static_cast<double>(dry_ns) / 1e6, avg(before, n) / 1e6,
             static_cast<unsigned long long>(let), static_cast<double>(hand_max) / 1e6);
}
}  // namespace queue_ahead
