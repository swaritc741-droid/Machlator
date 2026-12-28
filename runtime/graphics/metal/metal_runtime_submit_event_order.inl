// metal_runtime.cpp, part: MTLEvent (-newEvent) and the submission order it asks for.
// Included by metal_runtime.cpp inside its anonymous namespace, at this point of the file: one translation unit,
// so everything above in metal_runtime.cpp and its earlier parts is visible here (docs/runtime-audit.md,
// phase 5: split without changing the compiled code).

// Which chunk of which command buffer goes when: EventOrder (metal_runtime_event_order.hpp, with the reason). Here:
//   * -encodeWaitForEvent: ends the VkCommandBuffer when something is recorded in it and the value is not signalled by
//     submitted work yet (start_next_chunk_locked). Not when that work gives no signal itself (EventOrder::cut_needed): it
//     waits as well, unless buffers had to stand for long lately; -encodeSignalEvent: is only noted;
//   * -commit hands the buffer over (admit) once the game used an event; a buffer without events in a queue where nothing
//     stands goes the direct way as before;
//   * one thread at a time submits what may go (pump), in the end the one whose commit gave the awaited value. The chunks in
//     front of the last one are submitted ahead of the buffer: no number, no fence. The buffer gets both with its last chunk
//     (cb_commit_final), and counts as open until then, so that nothing it uses is freed (open_cmdbufs.hpp);
//   * such first parts do not get a vkQueueSubmit of their own when something goes right behind them: they are taken
//     (g_taken_parts) and submitted in front of it, with it. MACHLATOR_JOIN_SUBMITS=0: each on its own, as up to 0.6.5;
//   * a wait nobody meets would hang a Mac. Here the buffer goes after kHoldLimitNs, with a line in the log, and when that
//     happens again and again the events are ignored for the rest of the run, as up to 0.5.90.
// MTLSharedEvent is not handled here: the CPU may set its value, and its waits stay what they were (ev_order).
// MACHLATOR_EVENT_ORDER=0: MTLEvents are ignored (to compare).
namespace mtl_events {
constexpr int64_t kHoldLimitNs = 1'000'000'000;
constexpr int64_t kLongHoldNs = 1'000'000, kLongHoldFor = 5'000'000'000;  // a buffer that stood this long: cut everywhere, so long
constexpr uint32_t kForcedMany = 8, kForcedWindow = 64;  // so many of so many held buffers went without their event: given up

struct Event : objc::ObjcObject {
    EventValue value;  // under g_mtx
};
objc::ObjcClass* event_class() {
    static objc::ObjcClass* const s_cls = [] {
        objc::ObjcClass* c = objc::register_class("MLRMTLEvent", objc::lookup_class("NSObject"), sizeof(Event));
        objc::register_method(c, "setLabel:", reinterpret_cast<objc::IMP>(&objc::unkept_arg_method));
        objc::register_method(c, "label", reinterpret_cast<objc::IMP>(+[](void*, objc::SEL) -> void* { return nullptr; }));
        objc::register_method(c, "device", reinterpret_cast<objc::IMP>(+[](void*, objc::SEL) -> void* { return g_default_device; }));
        return c;
    }();
    return s_cls;
}
void* new_event(MlrMTLDevice*, objc::SEL) { return objc::alloc_object(event_class(), sizeof(Event)); }

bool on() {
    static const bool s_on = [] {
        const char* v = std::getenv("MACHLATOR_EVENT_ORDER");
        const bool on = !(v && v[0] == '0');
        if (!on) MLR_LOGI(kTag, "MTLEvent: ignored (MACHLATOR_EVENT_ORDER=0), command buffers run in the order of -commit");
        return on;
    }();
    return s_on;
}

std::mutex g_mtx;
std::condition_variable g_cv;     // a buffer has left g_order
std::condition_variable g_wd_cv;  // the watchdog has something to look after
// Under g_mtx, all of these.
EventOrder g_order;
bool g_draining = false;  // a thread is submitting
bool g_watchdog = false, g_wd_idle = false;
uint32_t g_window_stood = 0, g_window_forced = 0;

std::atomic<uint32_t> g_used{0};  // the game has used an MTLEvent
std::atomic<uint32_t> g_held{0};  // g_order.size()
std::atomic<bool> g_given_up{false};
thread_local bool t_draining = false;
std::atomic<int64_t> g_long_hold{INT64_MIN / 2};  // when one last did
// For the "Event order" line, since its last one.
std::atomic<uint64_t> g_stat_uncut{0}, g_stat_needless{0}, g_stat_cuts{0}, g_stat_stood{0}, g_stat_ahead{0}, g_stat_joined{0}, g_stat_forced{0}, g_stat_hold_max_ns{0};

void release_events(const std::vector<EventUse>& uses) {
    for (const EventUse& u : uses) objc::release_object(static_cast<objc::ObjcObject*>(u.owner));
}
// A command buffer that dies without a commit.
void drop(MlrMTLCommandBuffer* cb) {
    if (std::unique_ptr<std::vector<EventUse>> uses{std::exchange(cb->ev_uses, nullptr)}) release_events(*uses);
}

bool usable(MlrMTLCommandBuffer* cb, void* event) {
    if (!cb || !event || !on() || static_cast<objc::ObjcObject*>(event)->isa != event_class()) return false;
    if (g_given_up.load(std::memory_order_relaxed) || cb->committed.load(std::memory_order_acquire)) return false;
    if (g_used.exchange(1, std::memory_order_acq_rel) == 0) {
        MLR_LOGI(kTag, "MTLEvent: the game orders its command buffers with it. They are submitted in that order "
                 "(MACHLATOR_EVENT_ORDER=0: in the order of -commit, as up to 0.5.90)");
    }
    return true;
}
std::vector<EventUse>& uses_of(MlrMTLCommandBuffer* cb) {
    if (!cb->ev_uses) cb->ev_uses = new std::vector<EventUse>;
    cb->other_work.store(true, std::memory_order_relaxed);  // not a buffer of copies nobody waits for (copy_wait.hpp)
    return *cb->ev_uses;
}

bool join_submits() {
    static const bool s_on = [] {
        const char* v = std::getenv("MACHLATOR_JOIN_SUBMITS");
        const bool on = !(v && v[0] == '0');
        if (!on) MLR_LOGI(kTag, "MTLEvent: command buffers cut at every wait, a vkQueueSubmit for each part (MACHLATOR_JOIN_SUBMITS=0)");
        return on;
    }();
    return s_on;
}

void encode_signal(MlrMTLCommandBuffer* cb, void* event, uint64_t value) {
    if (!usable(cb, event)) return;
    auto* ev = static_cast<Event*>(event);
    objc::retain_object(ev);
    uses_of(cb).push_back({&ev->value, value, cb->chunk_n, false, ev});
}

// `in_front`: the wait stands before everything the buffer holds already (Metal 4: -[MTL4CommandQueue waitForEvent:value:]).
void encode_wait(MlrMTLCommandBuffer* cb, void* event, uint64_t value, bool in_front) {
    if (!usable(cb, event)) return;
    auto* ev = static_cast<Event*>(event);
    std::vector<EventUse>& uses = uses_of(cb);
    {
        static const std::vector<EventUse> s_none;
        std::lock_guard lock(g_mtx);
        if (!EventOrder::wait_needed(in_front ? s_none : uses, &ev->value, value)) return;
    }
    const bool cut = !in_front && cb->chunk_work.load(std::memory_order_relaxed) &&
                     (!join_submits() || EventOrder::cut_needed(uses, cb->chunk_n) ||
                      mono_now_ns() - g_long_hold.load(std::memory_order_relaxed) < kLongHoldFor);
    if (!in_front && !cut && cb->chunk_work.load(std::memory_order_relaxed)) g_stat_uncut.fetch_add(1, std::memory_order_relaxed);
    if (cut) {
        cb->chunk_work.store(false, std::memory_order_relaxed);
        RecGuard rg(cb);
        flush_compute_writes_locked(cb);
        if (start_next_chunk_locked(cb, /*alone=*/false)) {
            g_stat_cuts.fetch_add(1, std::memory_order_relaxed);
        } else {
            cb->chunk_work.store(true, std::memory_order_relaxed);  // not cut: what is before the wait waits as well
        }
    }
    objc::retain_object(ev);
    // Not cut: the chunk waits as a whole, and with it the compute work it draws the results of. Their memory is everybody's, and
    // what goes in between may write there (mesh_fallback). No event was encoded between the two, the pass was open.
    const EventUse use{&ev->value, value, in_front ? 0 : mesh_fallback::first_chunk(cb), true, ev};
    uses.insert(in_front ? uses.begin() : uses.end(), use);
}

// Submits the chunks [from, to) of a committed buffer whose later ones still wait, or takes them (g_taken_parts). True: taken.
bool submit_ahead(MlrMTLCommandBuffer* cb, uint32_t from, uint32_t to) {
    RecOrExclusive lock(cb, legacy_recording_lock(), kExCommit);  // no swapchain changes meanwhile
    if (cb->cmd == VK_NULL_HANDLE || !g_vk || cb_swapchain_gone(cb)) return false;  // the last part's commit deals with it
    SubmitRow row;
    {
        std::lock_guard book(g_cmd_book_mtx);
        const auto it = g_cmd_handles.find(cb);
        if (it == g_cmd_handles.end()) return false;
        row.add(it->second, from, to);
    }
    SubmitLock order;
    {
        std::lock_guard init_lock(g_init_mtx);
        flush_init_locked(g_next_submit_seq + 1);  // done by the time the next numbered submission is
    }
    const bool acquire = cb->acquire_sem != VK_NULL_HANDLE && !cb->acquire_waited && cb_draws_to_swapchain(cb);
    g_stat_ahead.fetch_add(to - from, std::memory_order_relaxed);
    // Not what draws into swapchain images: those may be replaced once this lock is given up.
    if (join_submits() && !cb_draws_to_swapchain(cb)) {
        if (!g_taken_parts.cmds.empty()) g_stat_joined.fetch_add(1, std::memory_order_relaxed);
        g_taken_parts.cmds.insert(g_taken_parts.cmds.end(), row.cmds.begin(), row.cmds.end());
        g_taken_parts.alone.insert(g_taken_parts.alone.end(), row.alone.begin(), row.alone.end());
        cb->chunks_sent = to;
        return true;
    }
    submit_taken_parts_locked();  // none of them waits for the swapchain image
    VkSemaphore first_wait = acquire ? cb->acquire_sem : VK_NULL_HANDLE;
    size_t taken = 0;
    VkResult r;
    {
        std::lock_guard qlock(g_vk->queue_mutex());
        r = submit_chunks_locked(row, row.cmds.size(), first_wait, taken);
    }
    if (acquire && first_wait == VK_NULL_HANDLE) cb->acquire_waited = true;
    cb->chunks_sent = to;
    if (r != VK_SUCCESS) ahead_failed(r, taken, row.cmds.size());
    return false;
}
// What was taken goes now, alone.
void submit_taken() {
    SubmitLock order;
    submit_taken_parts_locked();
}

// A buffer that stood has left (under g_mtx): are too many of them let go without their event?
void judge(bool forced) {
    if (forced && ++g_window_forced >= kForcedMany && !g_order.gave_up()) {
        g_order.give_up();
        g_given_up.store(true, std::memory_order_relaxed);
        MLR_LOGW(kTag, "MTLEvent: %u of the last %u command buffers that waited for an event got none in time: events are ignored "
                 "from now on, command buffers run in the order of -commit", g_window_forced, g_window_stood + 1);
    }
    if (++g_window_stood >= kForcedWindow) g_window_stood = g_window_forced = 0;
}

// Submits everything that may go. One thread at a time; another caller leaves at once, and the one at work looks again
// after every step.
void pump() {
    {
        std::lock_guard lock(g_mtx);
        if (g_draining || g_order.empty()) return;
        g_draining = true;
    }
    t_draining = true;
    bool taken = false;  // parts stand in g_taken_parts
    for (;;) {
        EventOrder::Step s;
        {
            std::lock_guard lock(g_mtx);
            s = g_order.next();
            if (!s.b && !taken) {
                g_draining = false;
                break;
            }
        }
        // Nothing goes right behind them: neither a present, whose commit may wait for a refresh of the screen first.
        if (taken && (!s.b || (s.last && s.b->presents))) {
            submit_taken();
            taken = false;
            std::lock_guard lock(g_mtx);
            g_order.settle();
            if (!s.b) continue;  // one may have been committed meanwhile
        }
        auto* cb = static_cast<MlrMTLCommandBuffer*>(s.b->cb);  // the entry stays: only this thread takes one out
        PendingPresent pp;
        bool in_queue = true;
        if (s.last) {
            cb_commit_final(cb, pp);
            if (taken) {
                submit_taken();  // it was not submitted, or another thread's commit took them along: nothing is left
                g_stat_joined.fetch_add(1, std::memory_order_relaxed);
            }
            taken = false;
        } else if (submit_ahead(cb, s.from, s.to)) {
            taken = true;
            in_queue = false;
        } else if (taken) {
            submit_taken();  // they went with it; or it was not submitted, and they go alone
            taken = false;
        }
        std::vector<EventUse> uses;
        {
            std::lock_guard lock(g_mtx);
            const int64_t now = mono_now_ns();
            if (s.last && s.b->stood) {
                judge(s.b->forced);
                g_stat_stood.fetch_add(1, std::memory_order_relaxed);
                const uint64_t held = static_cast<uint64_t>(std::max<int64_t>(0, now - s.b->added));
                if (held > static_cast<uint64_t>(kLongHoldNs)) g_long_hold.store(now, std::memory_order_relaxed);
                if (held > g_stat_hold_max_ns.load(std::memory_order_relaxed)) {
                    g_stat_hold_max_ns.store(held, std::memory_order_relaxed);
                }
            }
            g_stat_needless.fetch_add(s.to - s.from - 1, std::memory_order_relaxed);  // or cut for heavy compute
            g_order.done(s, now, s.last ? &uses : nullptr, in_queue);
            g_held.store(static_cast<uint32_t>(g_order.size()), std::memory_order_release);
        }
        if (!s.last) continue;
        g_cv.notify_all();
        release_events(uses);
        enqueue_order::release_ready();  // a buffer -enqueue put behind this one
        if (pp.active) present_after_commit(pp);  // waits for the frame before; what is committed meanwhile goes right after
        objc::release_object(cb);
    }
    t_draining = false;
}

// Buffers whose event does not come are let go from here.
void watchdog_main() {
    pthread_setname_np(pthread_self(), "mlr-cb-events");
    for (;;) {
        {
            std::unique_lock lock(g_mtx);
            g_wd_idle = true;
            g_wd_cv.wait(lock, [] { return !g_order.empty(); });
            g_wd_idle = false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        {
            std::lock_guard lock(g_mtx);
            if (g_draining) continue;
            EventOrder::Buffer* b = g_order.culprit();
            const int64_t held = b ? mono_now_ns() - b->since : 0;
            if (!b || held < kHoldLimitNs) continue;
            const uint64_t n = g_stat_forced.fetch_add(1, std::memory_order_relaxed) + 1;
            static std::atomic<uint32_t> s_log{0};
            if (const EventUse* u = g_order.unmet(*b); u && s_log.fetch_add(1, std::memory_order_relaxed) < 20) {
                MLR_LOGW(kTag, "MTLEvent: command buffer %p waited %.0f ms for value %llu of event %p, signalled so far: %llu; "
                         "%zu command buffers stand. It goes without (#%llu)", b->cb, static_cast<double>(held) / 1e6,
                         static_cast<unsigned long long>(u->value), u->owner,
                         static_cast<unsigned long long>(u->event->submitted), g_order.size(),
                         static_cast<unsigned long long>(n));
            }
            g_order.force(b);
        }
        objc::AutoreleasePoolScope pool;
        pump();
    }
}

// With performance diagnostics: a frame's worth of command buffers a minute, as the game orders them. `|`: a cut.
void log_uses(const MlrMTLCommandBuffer* cb, const std::vector<EventUse>* uses) {
    static int64_t s_next = 0;
    static uint32_t s_left = 0;
    static std::mutex s_mtx;
    std::lock_guard lock(s_mtx);
    if (s_left == 0) {
        const int64_t now = mono_now_ns();
        if (now < s_next) return;
        s_next = now + 60'000'000'000;
        s_left = 30;
    }
    --s_left;
    std::string text;
    uint32_t chunk = 0;
    for (size_t i = 0; uses && i < uses->size(); ++i) {
        const EventUse& u = (*uses)[i];
        for (; chunk < u.chunk; ++chunk) text += " |";
        char one[64];
        std::snprintf(one, sizeof(one), " %s %04llx:%llu", u.wait ? "wait" : "signal",
                      static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(u.event) >> 4 & 0xFFFF),
                      static_cast<unsigned long long>(u.value));
        text += one;
    }
    for (; chunk < cb->chunk_n; ++chunk) text += " |";
    MLR_LOGI(kTag, "MTLEvent order: command buffer %p of queue %p%s:%s%s", static_cast<const void*>(cb),
             static_cast<const void*>(cb->queue), cb->pending_present ? ", presents" : "", text.c_str(),
             cb->chunk_work.load(std::memory_order_relaxed) ? " work" : "");
}

// -commit of a buffer whose turn it is (enqueue_order). True: it goes now, on the direct way. False: it is submitted here,
// now or once what it waits for is.
bool admit(MlrMTLCommandBuffer* cb) {
    if (g_used.load(std::memory_order_acquire) == 0) return true;
    queue_ahead::wait_empty();  // it holds nothing once events are used
    std::unique_ptr<std::vector<EventUse>> uses{std::exchange(cb->ev_uses, nullptr)};
    if (g_perf_diag) log_uses(cb, uses.get());
    // The present worker shows what was committed before, whichever queue that came from.
    const bool after_all = cb->skip_in_flight_wait;
    bool wake = false;
    {
        std::lock_guard lock(g_mtx);
        // A present stays behind the one another thread is at (pump: it is presented after its entry is gone).
        const bool stays = g_order.blocks(cb->queue, after_all) || (g_draining && cb->pending_present);
        if ((!uses || uses->empty()) && !stays) return true;
        objc::retain_object(cb);  // the game may drop its reference right after -commit
        EventOrder::Buffer b;
        b.cb = cb;
        b.queue = cb->queue;
        b.chunks = cb->chunk_n + 1;
        if (uses) b.uses = std::move(*uses);
        b.after_all = after_all;
        b.presents = cb->pending_present != nullptr;
        b.since = b.added = mono_now_ns();
        g_order.add(std::move(b));
        g_held.store(static_cast<uint32_t>(g_order.size()), std::memory_order_release);
    }
    pump();
    {
        std::lock_guard lock(g_mtx);
        if (!g_order.empty()) {
            if (!g_watchdog) {
                g_watchdog = true;
                std::thread(watchdog_main).detach();
            }
            wake = g_wd_idle;
        }
    }
    if (wake) g_wd_cv.notify_one();
    return false;
}

// The game waits on the CPU for this buffer: until it is submitted. A thread that has to go on for that to happen (the one
// that submits, the one that runs the completion handlers) does not wait: the buffer goes without its events.
void wait_for(MlrMTLCommandBuffer* cb) {
    if (!cb || g_held.load(std::memory_order_acquire) == 0) return;
    if (t_draining || t_completion_thread) {
        {
            std::lock_guard lock(g_mtx);
            EventOrder::Buffer* b = g_order.find(cb);
            if (!b) return;
            g_order.force(b);
        }
        pump();
        return;
    }
    std::unique_lock lock(g_mtx);
    g_cv.wait(lock, [cb] { return g_order.find(cb) == nullptr; });  // at the latest when the watchdog has let it go
}

bool any_held() { return g_held.load(std::memory_order_acquire) != 0; }

// -nextDrawable gets no image: a held buffer may be the one that has to show its own first.
void let_present_go() {
    if (g_held.load(std::memory_order_acquire) == 0) return;
    {
        std::lock_guard lock(g_mtx);
        EventOrder::Buffer* b = g_order.first_present();
        if (!b || b->forced) return;
        g_order.force(b);
        const uint64_t n = g_stat_forced.fetch_add(1, std::memory_order_relaxed) + 1;
        static std::atomic<uint32_t> s_log{0};
        if (s_log.fetch_add(1, std::memory_order_relaxed) < 8) {
            MLR_LOGW(kTag, "MTLEvent: command buffer %p with a present stood %.0f ms while -nextDrawable found no free image: it "
                     "goes without its event (#%llu)", b->cb, static_cast<double>(mono_now_ns() - b->added) / 1e6,
                     static_cast<unsigned long long>(n));
        }
    }
    pump();
}

// For the "Event order" line.
std::string take_stats() {
    if (!on()) return "ignored";
    if (g_given_up.load(std::memory_order_relaxed)) return "ignored: their signals did not come";
    char buf[384];
    std::snprintf(buf, sizeof(buf), "%llu command buffers stood for one (%.1f ms at most), %llu cuts (%llu with nothing in between "
                  "after all; %llu left out: no signal before the wait), %llu parts went ahead "
                  "(%llu submissions joined), %llu went without their event", static_cast<unsigned long long>(g_stat_stood.exchange(0, std::memory_order_relaxed)),
                  static_cast<double>(g_stat_hold_max_ns.exchange(0, std::memory_order_relaxed)) / 1e6,
                  static_cast<unsigned long long>(g_stat_cuts.exchange(0, std::memory_order_relaxed)),
                  static_cast<unsigned long long>(g_stat_needless.exchange(0, std::memory_order_relaxed)),
                  static_cast<unsigned long long>(g_stat_uncut.exchange(0, std::memory_order_relaxed)),
                  static_cast<unsigned long long>(g_stat_ahead.exchange(0, std::memory_order_relaxed)),
                  static_cast<unsigned long long>(g_stat_joined.exchange(0, std::memory_order_relaxed)),
                  static_cast<unsigned long long>(g_stat_forced.load(std::memory_order_relaxed)));
    return buf;
}
}  // namespace mtl_events
