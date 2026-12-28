// How pipelines are built without stopping the game's frame: the queue of builds and the two decisions around it. No
// Vulkan here, so tests/test_metal_logic runs it on a PC; metal_runtime_pso_compile_pool.inl uses it.
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <iterator>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace machlator::gfx::metal {

struct CompileJobBase {};

// How much a build is needed. The threads take the highest rank first.
enum class BuildRank : uint8_t {
    kAside,    // made by the game, but most likely never drawn with: built when a draw asks for it, and the newest few of
               // them while the threads have nothing else to do (set_ahead_of_need)
    kCreated,  // the game made the state, nothing has drawn with it yet
    kWanted,   // a draw was left out of a picture that is drawn again in the next frame
    kNeeded,   // a render pass cannot be finished without it
    kCount
};

// Where one pipeline is read from. All zero = built, with no value, so it can live in a calloc'ed object.
template <typename Result>
struct CompileSlot {
    std::atomic<CompileJobBase*> job;  // not null until `value` is there
    std::atomic<BuildRank> rank;       // what its draws have asked for meanwhile
    std::atomic<uint32_t> asks;        // draws left out for want of it, the late ones counting most (next_job)
    Result value;

    bool pending() const { return job.load(std::memory_order_acquire) != nullptr; }
};

// Builds (one per slot) done by a few threads, or by a thread that needs one before they got to it. While a pass waits
// the frame stands still and leaves its cores free, so more of the threads work then (set_limits).
//
// A Build may have three functions more, all called under the pool's lock:
//   uint64_t urgency() const   which of the builds of rank kWanted goes first: the largest, of those alike the oldest.
//                              Without it the one most draws are left out for now;
//   void begun(BuildRank)      a thread takes it now, at this rank;
//   uint64_t size() const      how much there is to compile, in any measure (0 = not known), asked once. With it the small
//                              ones do not wait behind the largest: when as many builds as there may usually be have gone on
//                              for long (set_long_build), one thread more does those less than half as large as any of them.
//                              RE Village's scene stayed empty on a Mali: the driver (PanVK) took 16 s and more for one of
//                              its fragment shaders, both threads were inside such ones, and 1800 others waited behind them,
//                              most of them a matter of milliseconds (log 003451, 2026-12-28).
template <typename Build, typename Result>
class CompilePool {
public:
    using Slot = CompileSlot<Result>;
    struct Hooks {
        Result (*compile)(Build& build);               // any thread, no lock held
        void (*published)(Build& build, void* owner);  // the slot has its value, the owner is alive; under the pool's lock
        void (*discard)(Result value);                 // the owner went away while it was being built
        void (*start_threads)(CompilePool& pool);      // at the first background build: threads that call work()
        bool (*spare_time)() = nullptr;                // may a build nobody asked for run now? null = yes; under the pool's lock
    };
    struct Stats {
        std::atomic<uint64_t> submitted{0}, by_pool{0}, by_caller{0}, orphaned{0};
        std::atomic<uint64_t> waits{0}, wait_ns{0};  // threads that waited for a build another thread was doing
        std::atomic<uint64_t> stood_ns{0};  // all the time inside wait() and wait_all(): such waits and builds done there
        std::atomic<uint32_t> queued{0}, wanted{0}, running{0};  // now; wanted = those with a rank above kCreated
        std::atomic<uint32_t> waiting{0};                        // threads inside wait() now
        std::atomic<uint32_t> max_queued{0};
        // Of those a draw was left out for: how many are there now, and the time from the first such draw until then.
        std::atomic<uint64_t> wanted_done{0}, wanted_ns{0}, wanted_max_ns{0};
        // Those set aside (kAside), in none of the numbers above until a draw asks for them: how many ever, how many of them
        // were asked for, built in spare time, went away unbuilt; and how many there are now.
        std::atomic<uint64_t> aside{0}, aside_wanted{0}, aside_built{0}, aside_gone{0};
        std::atomic<uint32_t> aside_now{0};
        std::atomic<uint64_t> beside{0};  // begun beside builds that took long, because they are much smaller
    };
    Stats stats;

    explicit CompilePool(const Hooks& hooks) : hooks_(hooks) {}

    // How many of the threads build at once: `usual`, and `most` while somebody is inside wait(), a kNeeded build is
    // queued, or the game loads (hurry). `ahead`: while nothing has drawn with any of those queued yet.
    void set_limits(uint32_t usual, uint32_t most, uint32_t ahead = UINT32_MAX) {
        std::lock_guard lock(mtx_);
        usual_ = usual;
        most_ = most;
        ahead_ = std::min(ahead, usual);
        work_cv_.notify_all();
    }
    void hurry(bool on) {
        if (hurry_.load(std::memory_order_relaxed) == on || hurry_.exchange(on, std::memory_order_relaxed) == on) return;
        std::lock_guard lock(mtx_);
        if (on || !queue(BuildRank::kAside).empty()) work_cv_.notify_all();
    }
    // How many builds set aside are done in spare time at most, after the last one was set aside: the newest ones. A few
    // are what a game makes for the place it is in; thousands are a list of all it might ever draw.
    void set_ahead_of_need(uint32_t most) {
        std::lock_guard lock(mtx_);
        spare_most_ = most;
    }

    // After how long a build counts as one that takes long.
    void set_long_build(std::chrono::nanoseconds ns) {
        std::lock_guard lock(mtx_);
        long_ = ns;
        work_cv_.notify_all();
    }
    // Those of the threads' builds that have taken that long already: how many, the time of the oldest and its size.
    struct LongBuilds {
        uint32_t n = 0;
        std::chrono::nanoseconds oldest{0};
        uint64_t size = 0;
    };
    LongBuilds long_builds() {
        std::lock_guard lock(mtx_);
        LongBuilds l;
        const auto now = std::chrono::steady_clock::now();
        for (const Job* job : lanes_) {
            if (now - job->begun_at < long_) continue;
            if (l.n++ == 0) l.oldest = now - job->begun_at, l.size = job->size;  // lanes_ is in the order they were begun
        }
        return l;
    }

    // Builds queued or begun.
    uint32_t unfinished() const {
        return stats.queued.load(std::memory_order_relaxed) + stats.running.load(std::memory_order_relaxed);
    }
    bool busy() const { return unfinished() != 0; }

    // Gives `slot` a build. background = the threads do it; otherwise the caller goes on to wait(), which does it there.
    // `owner` is only handed to published(). False = no thread will do it (not background, or after stop()).
    // `rank`: kCreated, or kAside.
    bool submit(Slot& slot, Build&& build, void* owner, bool background, BuildRank rank = BuildRank::kCreated) {
        Job* job = new Job(std::move(build));
        job->slot = &slot;
        job->owner = owner;
        bool start = false;
        {
            std::lock_guard lock(mtx_);
            background = background && !stopped_;
            slot.rank.store(rank, std::memory_order_relaxed);
            slot.asks.store(0, std::memory_order_relaxed);
            slot.job.store(job, std::memory_order_release);
            queue(rank).push_back(job);
            if (rank == BuildRank::kAside) {
                spare_left_ = std::min(spare_left_ + 1, spare_most_);
                stats.aside.fetch_add(1, std::memory_order_relaxed);
            }
            note_sizes();
            if (background && !started_) started_ = start = true;
        }
        if (rank != BuildRank::kAside) stats.submitted.fetch_add(1, std::memory_order_relaxed);
        if (start) hooks_.start_threads(*this);
        if (background) work_cv_.notify_all();  // a thread that may not work now must not be the only one told
        return background;
    }

    // Is the slot's value still missing? Its build then goes behind the last one of that rank, unless it is ahead already.
    bool missing(Slot& slot, BuildRank rank) {
        if (!slot.pending()) return false;
        if (rank == BuildRank::kWanted) slot.asks.fetch_add(1, std::memory_order_relaxed);
        if (slot.rank.load(std::memory_order_relaxed) >= rank) return true;
        std::lock_guard lock(mtx_);
        Job* job = job_of(slot);
        if (!job) return false;
        const BuildRank was = slot.rank.load(std::memory_order_relaxed);
        if (was >= rank) return true;
        if (rank == BuildRank::kWanted) job->wanted_at = std::chrono::steady_clock::now();
        if (!job->running) {
            remove(queue(was), job);
            queue(rank).push_back(job);
            note_sizes();
            if (was == BuildRank::kAside) from_aside();
            // More threads may work now, and none was told of one set aside.
            if (rank == BuildRank::kNeeded || ahead_ < usual_ || was == BuildRank::kAside) work_cv_.notify_all();
        }
        slot.rank.store(rank, std::memory_order_relaxed);
        return true;
    }

    // Waits until all of the `n` slots have their values: builds here what no thread has begun, in the order given, then
    // waits for the threads that have the others.
    void wait_all(Slot* const* slots, size_t n) {
        const auto t0 = std::chrono::steady_clock::now();
        std::unique_lock lock(mtx_);
        stats.waiting.store(++waiting_, std::memory_order_relaxed);
        if (any_job()) work_cv_.notify_all();  // more threads may work now
        for (size_t i = 0; i < n; ++i) {
            Job* job = job_of(*slots[i]);
            if (!job || job->running) continue;
            run_here(job, lock);
            lock.lock();
        }
        const auto t1 = std::chrono::steady_clock::now();
        bool waited = false;
        for (size_t i = 0; i < n; ++i) {
            if (!slots[i]->pending()) continue;
            waited = true;
            done_cv_.wait(lock, [slot = slots[i]] { return !slot->pending(); });
        }
        stats.waiting.store(--waiting_, std::memory_order_relaxed);
        // The thread that does those set aside does none while somebody waits here, and nobody else tells it of the end.
        if (!waiting_ && !queue(BuildRank::kAside).empty()) work_cv_.notify_all();
        // One end for both: a thread put aside between two readings of the clock had waited longer than it stood.
        const auto end = std::chrono::steady_clock::now();
        const auto until_end = [end](auto t) { return static_cast<uint64_t>(std::chrono::nanoseconds(end - t).count()); };
        stats.stood_ns.fetch_add(until_end(t0), std::memory_order_relaxed);
        if (waited) {
            stats.waits.fetch_add(1, std::memory_order_relaxed);
            stats.wait_ns.fetch_add(until_end(t1), std::memory_order_relaxed);
        }
    }

    // The slot's value, waited for in the same way.
    Result wait(Slot& slot) {
        if (slot.pending()) {
            Slot* const s = &slot;
            wait_all(&s, 1);
        }
        return slot.value;
    }

    // Waits for at most `ns` and never builds. True = the value is there.
    bool wait_for(Slot& slot, int64_t ns) {
        if (!slot.pending()) return true;
        std::unique_lock lock(mtx_);
        return done_cv_.wait_for(lock, std::chrono::nanoseconds(ns), [&slot] { return !slot.pending(); });
    }

    // Builds the slot's value here if no thread has begun. True = the value is there (or never will be, after stop()).
    bool take_over(Slot& slot) {
        if (!slot.pending()) return true;
        std::unique_lock lock(mtx_);
        Job* job = job_of(slot);
        if (!job) return true;
        if (job->running) return false;
        run_here(job, lock);
        return true;
    }

    // The slot's owner goes away (nobody else may be using the slot any more). Returns at once: a build that has begun
    // ends by itself and its value is discarded.
    void cancel(Slot& slot) {
        if (!slot.pending()) return;
        Job* dropped = nullptr;
        {
            std::lock_guard lock(mtx_);
            Job* job = job_of(slot);
            if (!job) return;
            slot.job.store(nullptr, std::memory_order_release);
            if (job->running) {
                job->slot = nullptr;
            } else {
                if (slot.rank.load(std::memory_order_relaxed) == BuildRank::kAside) {
                    stats.aside_gone.fetch_add(1, std::memory_order_relaxed);
                }
                take_out(job);
                dropped = job;
            }
        }
        delete dropped;
    }

    // The pool's thread number `index`: builds until stop(), the ones from `usual` on only while more may work, or beside
    // builds that take long.
    void work(uint32_t index) {
        for (;;) {
            Job* job = nullptr;
            {
                std::unique_lock lock(mtx_);
                while (!stopped_ && !(job = choose(index))) {
                    // Nobody tells when a build has taken long: this thread looks for itself while something is queued.
                    if (kSized && any_job()) work_cv_.wait_for(lock, std::max<std::chrono::nanoseconds>(long_ / 4, std::chrono::milliseconds(1)));
                    else work_cv_.wait(lock);
                }
                if (stopped_) return;
                begin(job);
                lanes_.push_back(job);
            }
            if (!job->spare) stats.by_pool.fetch_add(1, std::memory_order_relaxed);
            run(job);
        }
    }

    // No more background builds: those not begun are dropped (their slots keep no value), running ones get `limit` to
    // end. Returns how many were dropped.
    size_t stop(std::chrono::milliseconds limit) {
        std::deque<Job*> dropped;
        {
            std::unique_lock lock(mtx_);
            if (stopped_) return 0;
            stopped_ = true;
            for (auto& q : queues_) {
                dropped.insert(dropped.end(), q.begin(), q.end());
                q.clear();
            }
            note_sizes();
            for (Job* job : dropped) job->slot->job.store(nullptr, std::memory_order_release);
            work_cv_.notify_all();
            done_cv_.notify_all();
            done_cv_.wait_for(lock, limit, [this] { return running_ == 0; });
        }
        for (Job* job : dropped) delete job;
        return dropped.size();
    }

private:
    static constexpr bool kSized = requires(const Build& b) { b.size(); };
    struct Job : CompileJobBase {
        explicit Job(Build&& b) : build(std::move(b)) {
            if constexpr (kSized) size = build.size();
        }
        Build build;
        uint64_t size = 0;
        Slot* slot = nullptr;  // null = its owner went away
        void* owner = nullptr;
        bool running = false;
        bool spare = false;  // begun in spare time: nobody has asked for it
        std::chrono::steady_clock::time_point wanted_at{};  // the first draw left out for want of it; zero = none
        std::chrono::steady_clock::time_point begun_at{};
    };

    // All of these under mtx_.
    Job* job_of(const Slot& slot) const { return static_cast<Job*>(slot.job.load(std::memory_order_acquire)); }
    std::deque<Job*>& queue(BuildRank rank) { return queues_[static_cast<size_t>(rank)]; }
    bool any_job() const {  // but for those set aside
        return std::any_of(std::begin(queues_) + 1, std::end(queues_), [](const auto& q) { return !q.empty(); });
    }
    // May thread `index` build one of those set aside? One at a time, and only while there is nothing else.
    bool spare_job(uint32_t index) {
        return index == 0 && spare_left_ != 0 && !queue(BuildRank::kAside).empty() && !any_job() && running_ == 0 && !waiting_ &&
               !hurry_.load(std::memory_order_relaxed) && (!hooks_.spare_time || hooks_.spare_time());
    }
    void from_aside() { stats.aside_wanted.fetch_add(1, std::memory_order_relaxed), stats.submitted.fetch_add(1, std::memory_order_relaxed); }
    // What thread `index` does now; null = nothing.
    Job* choose(uint32_t index) {
        if (!any_job()) {
            if (!spare_job(index)) return nullptr;
            Job* job = queue(BuildRank::kAside).back();
            job->spare = true;
            --spare_left_;
            return job;
        }
        const bool may = index < limit();
        if (const LongOnes l = long_ones(); l.under && (may || l.all)) {
            if (Job* job = next_job(l.under)) {
                if (job->size && job->size < l.under) stats.beside.fetch_add(1, std::memory_order_relaxed);
                return job;
            }
        }
        return may ? next_job() : nullptr;
    }
    // Have as many builds as there may usually be taken long already? Then `under`: what is smaller goes ahead of the others
    // now; `all`: none of the threads does such a one yet.
    struct LongOnes {
        uint64_t under = 0;
        bool all = false;
    };
    LongOnes long_ones() const {
        if (!kSized || lanes_.size() < usual_) return {};
        const auto now = std::chrono::steady_clock::now();
        size_t n = 0;
        uint64_t least = UINT64_MAX;
        for (const Job* job : lanes_) {
            if (now - job->begun_at < long_) continue;
            ++n;
            if (job->size) least = std::min(least, job->size);
        }
        if (n < usual_ || least == UINT64_MAX) return {};
        return {least / 2, n == lanes_.size()};
    }
    // `under`: only one of a known size below that, but for what a pass needs; 0 = any.
    Job* next_job(uint64_t under = 0) {
        const auto fits = [under](const Job* job) { return under == 0 || (job->size != 0 && job->size < under); };
        if (auto& needed = queue(BuildRank::kNeeded); !needed.empty()) return needed.front();
        if (auto& wanted = queue(BuildRank::kWanted); !wanted.empty()) {
            Job* best = nullptr;
            uint64_t most = 0;
            for (Job* job : wanted) {
                uint64_t u = 0;
                if constexpr (requires(const Build& b) { b.urgency(); }) {
                    u = job->build.urgency();
                } else {
                    // Half as much with every look: what is in the picture now goes ahead of what was in it a moment ago.
                    u = job->slot->asks.load(std::memory_order_relaxed);
                    job->slot->asks.store(static_cast<uint32_t>(u / 2), std::memory_order_relaxed);
                }
                if (!fits(job) || (best && u <= most)) continue;
                best = job;
                most = u;
            }
            if (best || !under) return best;
        }
        auto& created = queue(BuildRank::kCreated);
        const auto it = std::find_if(created.begin(), created.end(), fits);
        return it == created.end() ? nullptr : *it;
    }
    uint32_t limit() {
        if (waiting_ || !queue(BuildRank::kNeeded).empty() || hurry_.load(std::memory_order_relaxed)) return most_;
        return queue(BuildRank::kWanted).empty() ? ahead_ : usual_;
    }
    void note_sizes() {
        size_t n = 0;
        for (size_t r = 1; r < kRanks; ++r) n += queues_[r].size();
        stats.aside_now.store(static_cast<uint32_t>(queue(BuildRank::kAside).size()), std::memory_order_relaxed);
        stats.queued.store(static_cast<uint32_t>(n), std::memory_order_relaxed);
        stats.wanted.store(static_cast<uint32_t>(n - queue(BuildRank::kCreated).size()), std::memory_order_relaxed);
        if (n > stats.max_queued.load(std::memory_order_relaxed)) {
            stats.max_queued.store(static_cast<uint32_t>(n), std::memory_order_relaxed);
        }
    }
    // Mostly the first (the next one built) or the last (the newest): thousands may be queued.
    static void remove(std::deque<Job*>& q, Job* job) {
        if (!q.empty() && q.front() == job) {
            q.pop_front();
        } else if (!q.empty() && q.back() == job) {
            q.pop_back();
        } else if (const auto it = std::find(q.begin(), q.end(), job); it != q.end()) {
            q.erase(it);
        }
    }
    void take_out(Job* job) {
        remove(queue(job->slot->rank.load(std::memory_order_relaxed)), job);
        note_sizes();
    }
    void begin(Job* job) {
        if constexpr (requires(Build& b) { b.begun(BuildRank::kCreated); }) {
            job->build.begun(job->slot->rank.load(std::memory_order_relaxed));
        }
        if (!job->spare && job->slot->rank.load(std::memory_order_relaxed) == BuildRank::kAside) from_aside();
        take_out(job);
        job->running = true;
        job->begun_at = std::chrono::steady_clock::now();
        ++running_;
        if (job->spare) ++spare_running_;
        stats.running.store(running_ - spare_running_, std::memory_order_relaxed);
    }

    void run_here(Job* job, std::unique_lock<std::mutex>& lock) {
        begin(job);
        lock.unlock();
        stats.by_caller.fetch_add(1, std::memory_order_relaxed);
        run(job);
    }

    void run(Job* job) {
        Result value = hooks_.compile(job->build);
        bool orphaned = false;
        const bool spare = job->spare;
        {
            std::lock_guard lock(mtx_);
            --running_;
            std::erase(lanes_, job);
            if (spare) {
                --spare_running_;
                stats.aside_built.fetch_add(1, std::memory_order_relaxed);
            }
            stats.running.store(running_ - spare_running_, std::memory_order_relaxed);
            // The thread that does those set aside may be asleep, and nobody else says that there is time for them now.
            if (!spare && running_ == 0 && !any_job() && !queue(BuildRank::kAside).empty()) work_cv_.notify_all();
            orphaned = job->slot == nullptr;
            if (!orphaned) {
                if (job->wanted_at != std::chrono::steady_clock::time_point{}) {
                    const auto ns = static_cast<uint64_t>(
                        std::chrono::nanoseconds(std::chrono::steady_clock::now() - job->wanted_at).count());
                    stats.wanted_done.fetch_add(1, std::memory_order_relaxed);
                    stats.wanted_ns.fetch_add(ns, std::memory_order_relaxed);
                    if (ns > stats.wanted_max_ns.load(std::memory_order_relaxed)) {
                        stats.wanted_max_ns.store(ns, std::memory_order_relaxed);
                    }
                }
                job->slot->value = value;
                hooks_.published(job->build, job->owner);
                job->slot->job.store(nullptr, std::memory_order_release);  // the slot is not touched after this
            }
        }
        done_cv_.notify_all();
        if (orphaned) {
            stats.orphaned.fetch_add(1, std::memory_order_relaxed);
            hooks_.discard(value);
        }
        delete job;  // and what the build holds, under no lock
    }

    const Hooks hooks_;
    std::mutex mtx_;
    std::condition_variable work_cv_, done_cv_;
    static constexpr size_t kRanks = static_cast<size_t>(BuildRank::kCount);
    static_assert(static_cast<size_t>(BuildRank::kAside) == 0);  // any_job, note_sizes
    std::deque<Job*> queues_[kRanks];  // not begun, by rank
    uint32_t running_ = 0, spare_running_ = 0;  // begun; of them in spare time
    std::vector<Job*> lanes_;                   // begun by the pool's own threads, the oldest first
    std::chrono::nanoseconds long_ = std::chrono::seconds(1);
    uint32_t spare_left_ = 0, spare_most_ = 0;  // builds of those set aside that may still be done in spare time
    uint32_t waiting_ = 0;  // threads inside wait()
    uint32_t usual_ = UINT32_MAX, most_ = UINT32_MAX, ahead_ = UINT32_MAX;
    std::atomic<bool> hurry_{false};
    bool started_ = false, stopped_ = false;
};

// How long the call that creates a pipeline state stays in it while its pipeline is built in the background.
//
// A game that creates pipelines ahead of their use does it on loading threads and takes a returned state for a finished
// one, so the call waits as Metal's does, as long as frames keep coming. It returns early when a frame is waiting:
//   * the calling thread draws the game's frames itself (the state was met at its first draw);
//   * no frame was presented for longer than usual: the thread that draws waits for this call (Oceanhorn 3, Unreal
//     Engine 5.4: one vertex shader took 3.1 s on a background thread, and the game stood still for 3.5 s).
// While the game is loading (nothing presented yet, or not for seconds) the call returns at once when a thread of ours is
// free to do the build: a game that creates its pipelines one after the other then has several of them built at the same
// time (Oceanhorn 3 stood for 10.2 s in 42 such calls before its first picture), and no more are left when the first frame
// comes than there are threads. With all of them busy it waits, and builds the pipeline itself if none has begun: a game
// loads on more threads than we have.
// A program that makes no pipeline before a draw needs it (for_draw) has a frame waiting for every such call, on whichever
// thread it is made, once there are frames: it returns at once. By the rule above a frame that was 1.5 s late counted as
// loading, and the calls that held it up stayed longer still: Hogwarts Legacy, packed by nxnative, had frames of 4.5, 6.8 and
// 7.9 s in which such calls waited 8, 31 and 13 s on all threads together (log 033442, 2026-12-23).
struct PsoCreateWait {
    static constexpr int64_t kMs = 1'000'000;
    static constexpr int64_t kLoadingGap = 1500 * kMs;
    static constexpr int64_t kSlice = 20 * kMs;    // at most this long between two looks at the presents
    static constexpr int64_t kGrace = 3 * kMs;     // a pipeline the driver has in its cache takes about this long

    bool draws = false;       // the calling thread records the game's render passes
    bool for_draw = false;    // the program makes pipelines only for draws it is about to make
    bool not_cached = false;  // the driver's cache was asked: this is a real compile
    int64_t start = 0;

    bool frame_waits(int64_t last_present) const { return draws || (for_draw && last_present != 0); }
    bool loading(int64_t last_present) const {
        return !frame_waits(last_present) && (last_present == 0 || start - last_present > kLoadingGap);
    }

    // Nanoseconds to wait before asking again; 0 = return from the call now. `free_thread`: one of ours has the build, or
    // gets to it at once.
    int64_t more(int64_t now, int64_t last_present, int64_t frame, bool free_thread) const {
        if (frame_waits(last_present)) return not_cached ? 0 : std::max<int64_t>(0, kGrace - (now - start));
        if (loading(last_present)) return free_thread ? 0 : kSlice;
        const int64_t usual = std::clamp<int64_t>(frame + frame / 2, 25 * kMs, 150 * kMs);
        return std::clamp<int64_t>(usual - (now - last_present), 0, kSlice);
    }
};

// Is a pipeline the game makes likely never to be drawn with? An engine that precaches pipelines makes every one its
// materials might need (RoboCop, Unreal Engine 5: 12 850 behind its loading screen, 226 of them drawn with in that run), and
// building them all is most of that loading screen and hundreds of MiB. What the game did draw with in its earlier runs is
// recorded. So a state that is not among those is set aside (BuildRank::kAside), once the record says enough and this run
// has shown that the game makes many more than it draws.
struct AsideRule {
    static constexpr size_t kRecorded = 100;  // states drawn with in earlier runs: fewer tell little about a new one
    static constexpr int64_t kUndrawn = 256;  // unknown ones made in this run and not drawn with
    static constexpr uint64_t kGone = 64;     // set aside and released unbuilt

    // `recorded`: graphics states of earlier runs. `unknown`, `unknown_drawn`: of this run, those not among them, and how
    // many of these have been drawn with. `gone`: a game that releases what it makes ahead only wants the driver's cache
    // filled, and makes the pipeline again at its first draw: then it must be there.
    static bool set_aside(size_t recorded, int64_t unknown, int64_t unknown_drawn, uint64_t gone) {
        return recorded >= kRecorded && gone < kGone && unknown - unknown_drawn >= kUndrawn && unknown_drawn * 4 < unknown;
    }
};

// Compute pipelines built ahead of their first dispatch (BgRank::kAhead): which one next, and how much of it on a hot phone. Up
// to 0.5.72 a hot phone built none until a dispatch stood waiting, and then the oldest first. Path of Exile 2 stood still for
// 22, 22 and 13 s in three runs (logs 185125, 190210, 205523), all of it on a hot phone, and three quarters of it for
// kernels made more than a second before; those it dispatches together it has made within a second of each other.
struct AheadRule {
    static constexpr int64_t kAfterWaitNs = 1'000'000'000;  // the next dispatch of the frame waits as well, most likely
    static constexpr int64_t kLongWaitNs = 30'000'000;      // shorter ones were in the driver's cache

    // Does the game stand still for such pipelines? `waits`: threads of it that wait now; `ended`: when the last long wait did.
    static bool stands(int waits, int64_t ended, int64_t now) { return waits > 0 || (ended != 0 && now - ended < kAfterWaitNs); }

    // Of `n` kernels, made at made(i): the one made nearest to `wanted`, what the game waits for; without one (0) the newest,
    // of the place the player is in.
    template <class Made>
    static size_t pick(size_t n, int64_t wanted, const Made& made) {
        size_t best = 0;
        for (size_t i = 1; i < n; ++i) {
            const auto off = [&](size_t k) { return made(k) > wanted ? made(k) - wanted : wanted - made(k); };
            if (wanted ? off(i) < off(best) : made(i) > made(best)) best = i;
        }
        return best;
    }

    // On a hot phone they are built one at a time, with a rest after each: half of one core, a third at the hottest level.
    static int64_t rest_ns(int level, int64_t work) { return level >= 4 ? 2 * work : level == 3 ? work : 0; }
};

// How much a pipeline is drawn with now, of those that wait for their full compile. Told by a counter that only grows:
// what was added since the last look counts whole, what came before half as much with every look. So the pipelines of the
// place the player is in go ahead of those of the place before, however long they were drawn with there.
struct UseHeat {
    uint64_t seen = 0, heat = 0;
    void look(uint64_t uses) {
        heat = heat / 2 + (uses > seen ? uses - seen : 0);
        seen = uses;
    }
    // Drawn with in every frame? With four looks a second, one draw a frame at 20 fps comes to 10.
    static constexpr uint64_t kEveryFrame = 8;
    bool every_frame() const { return heat >= kEveryFrame; }
};

// Does a pass of this size draw the player's view? Its sides are in the proportion of the picture the game presents, at
// any render scale down to a quarter. Shadow maps, captures and atlases are square or 2:1.
inline bool view_shaped(uint32_t w, uint32_t h, uint32_t screen_w, uint32_t screen_h) {
    if (!w || !h || !screen_w || !screen_h) return false;
    if (uint64_t{w} * 4 < screen_w || uint64_t{h} * 4 < screen_h) return false;
    const int64_t a = static_cast<int64_t>(uint64_t{w} * screen_h), b = static_cast<int64_t>(uint64_t{h} * screen_w);
    return (a > b ? a - b : b - a) * 25 <= b;  // 4 %: render scales are rounded to whole blocks of pixels
}

// Does a part of a pass, from (x0, y0) to (x1, y1), stand for all of it? The whole of it does, and so does the view's part of
// a target that is larger than the view: an engine whose resolution changes from frame to frame keeps its targets at the
// largest size and draws into their first corner. One tile of an atlas does not.
inline bool stands_for_pass(float x0, float y0, float x1, float y1, uint32_t w, uint32_t h, uint32_t screen_w, uint32_t screen_h) {
    if (!w || !h || x0 > 0.5f || y0 > 0.5f || !(x1 > 0.0f) || !(y1 > 0.0f)) return false;
    if (x1 >= static_cast<float>(w) - 0.5f && y1 >= static_cast<float>(h) - 0.5f) return true;
    const float fw = static_cast<float>(w), fh = static_cast<float>(h);
    return view_shaped(w, h, screen_w, screen_h) &&
           view_shaped(static_cast<uint32_t>(x1 < fw ? x1 : fw), static_cast<uint32_t>(y1 < fh ? y1 : fh), screen_w, screen_h);
}

// What a draw does to the stencil buffer, for one face (Metal's and Vulkan's numbers).
struct StencilUse {
    uint32_t cmp = 7;  // always
    uint32_t fail = 0, depth_fail = 0, pass = 0;  // keep
    uint32_t write_mask = 0;
    bool writes() const { return (write_mask & 0xFF) != 0 && (pass || depth_fail || (fail && cmp != 7)); }
};

// Draws of the same class leave the same picture in whatever order they are recorded; 0 = the order of this one counts.
// That is so where the depth test alone decides which surface stays: it writes the depth and keeps the nearest, or it
// takes only the surface whose depth is there already. What else the draws write (colours, stencil) must be the same parts,
// and replaced, not mixed with what was there: the caller gives 0 for blended draws. Two surfaces at the very same depth
// are the exception: the later one wins, and which one that is may change.
// `colours`: the write masks, four bits per attachment.
inline uint64_t draw_order_class(uint32_t depth_cmp, bool depth_write, const StencilUse (&stencil)[2], uint32_t colours) {
    uint64_t depth = 0;
    if (depth_write && (depth_cmp == 1 || depth_cmp == 3)) depth = 1;  // less, less or equal
    if (depth_write && (depth_cmp == 4 || depth_cmp == 6)) depth = 2;  // greater, greater or equal
    if (!depth_write && depth_cmp == 2) depth = 3;                     // equal
    if (!depth) return 0;
    uint64_t marks = 0;  // the stencil bits that take the value of the surface that stays
    if (stencil[0].writes() || stencil[1].writes()) {
        for (const StencilUse& s : stencil) {
            if (s.cmp != 7 || s.pass != 2 || s.depth_fail != 0) return 0;  // always, replace, keep
        }
        marks = stencil[0].write_mask & 0xFF;
        if (marks != (stencil[1].write_mask & 0xFF)) return 0;
    }
    return depth | marks << 2 | uint64_t{colours} << 10;
}

// Which render passes can do without a draw for a moment: those that draw the same scene again in the next frame.
// Such a pass was begun with the same attachments in at least three different frames, each at most three after the one
// before (one seen for the first time may be rendered once and kept: a lookup table, a cached shadow map, a capture),
// and it has a depth buffer that was started anew in this frame or the last one (one that is kept for longer would keep
// the hole as well). Full-screen passes have no depth buffer and are never among them.
//
// A depth buffer is started anew by the pass that clears it, and just as well by a draw over the whole of it that asks for no
// comparison, or by a copy (depth_started). Hogwarts Legacy draws its effects at half the size over a depth buffer of that
// size; nothing in the program that brings it to a Mac clears that one, for a console has no load actions to say that what
// was there is not wanted. Up to 0.5.82 the pass counted as one that is kept, and its draws stood for their pipelines 33
// times in six minutes, 15.3 s in all (log 033442, 2026-12-23).
// Where the depth buffer is kept but the pass's colours are cleared in every frame, a draw that writes neither depth nor
// stencil leaves nothing behind that lasts, and can be left out too (recoloured).
//
// New attachments do not make the player's view a new pass: a game makes its render targets again when a level loads or
// the resolution changes, and that is when most new pipelines come (Oceanhorn 3, Unreal Engine 5.4, 2026-12-14: 59 draws
// of one frame waited 6 s in turn). Nor does a pass that has not been there before: the view's first moving object brings
// one of its own, with formats no pass had until then (the same game: 0.9 s at the first velocity pass, which starts the
// depth buffer itself). So a pass with the view's proportions (view_shaped) counts from its first frame, once any such pass
// has been redrawn in this run. The price: a picture of the view that is taken once (a saved game's, a photo) lacks the
// objects whose pipelines were not there at that moment.
class PassHistory {
public:
    // A pass begins. `attachments`, `depth`: what they are told apart by; `depth_starts`: cleared by this pass, or its
    // old contents are not wanted. `view`: it has the view's proportions. Asked again within the pass, it answers for what
    // has become of the depth buffer since.
    bool redrawn(uint64_t frame, uint64_t attachments, uint64_t depth, bool depth_starts, bool view = false) {
        std::lock_guard lock(mtx_);
        if (passes_.size() > 8192) passes_.clear();  // attachments of passes long gone
        if (targets_.size() > 8192) targets_.clear();
        uint64_t& started = targets_[depth];
        if (depth_starts) started = frame + 1;
        Seen& s = passes_[attachments];
        if (s.frames == 0 || frame - s.last > 3) {  // new, or back after a pause: counted anew
            s = {frame, 1, 0};
        } else if (frame != s.last) {
            s.last = frame;
            if (s.frames < 3) ++s.frames;
        }
        if (!fresh(started, frame)) return false;
        if (s.frames >= 3 && view) view_seen_ = true;
        return s.frames >= 3 || (view && view_seen_);
    }

    // A depth buffer has got new contents from one side to the other without a pass that clears it.
    void depth_started(uint64_t frame, uint64_t depth) {
        std::lock_guard lock(mtx_);
        targets_[depth] = frame + 1;
    }

    // Of a pass redrawn() has just been asked about: does it, or a pass of this frame or the last one, clear every one of its
    // `n` colours, and is it drawn in frame after frame?
    struct Colour {
        uint64_t id = 0;
        bool cleared = false;  // by this pass
    };
    bool recoloured(uint64_t frame, uint64_t attachments, const Colour* colours, size_t n, bool view) {
        std::lock_guard lock(mtx_);
        bool all = n != 0;
        for (size_t i = 0; i < n; ++i) {
            uint64_t& started = targets_[colours[i].id];
            if (colours[i].cleared) started = frame + 1;
            all = all && fresh(started, frame);
        }
        const auto it = passes_.find(attachments);
        return all && it != passes_.end() && (it->second.frames >= 3 || (view && view_seen_));
    }

    // A pipeline such a pass can do without for a moment was not there in this frame, when it was set or drawn with.
    void lacks(uint64_t frame, uint64_t attachments) {
        std::lock_guard lock(mtx_);
        if (const auto it = passes_.find(attachments); it != passes_.end()) it->second.lacked = frame + 1;
    }
    // How many passes lacked a draw when they were drawn for the last time, as far as kAgain frames tell: each is told once. A
    // picture that is kept has a hole then. Too many, for the targets of a place the player has left count as well.
    static constexpr uint64_t kAgain = 300;
    size_t not_again(uint64_t frame) {
        std::lock_guard lock(mtx_);
        size_t n = 0;
        for (auto& [id, s] : passes_) {
            if (s.lacked == 0) continue;
            const bool again = s.last >= s.lacked;
            if (!again && frame < s.last + kAgain) continue;
            n += again ? 0 : 1;
            s.lacked = 0;
        }
        return n;
    }

    // For the log: how many frames the pass was seen in (3 = at least that), and how many ago its depth buffer was started
    // anew (-1: never, as far as is known).
    struct Look {
        uint32_t frames = 0;
        int64_t depth_age = -1;
    };
    Look look(uint64_t frame, uint64_t attachments, uint64_t depth) {
        std::lock_guard lock(mtx_);
        Look l;
        if (const auto p = passes_.find(attachments); p != passes_.end()) l.frames = p->second.frames;
        if (const auto t = targets_.find(depth); t != targets_.end() && t->second != 0) {
            l.depth_age = t->second > frame ? 0 : static_cast<int64_t>(frame + 1 - t->second);
        }
        return l;
    }

private:
    // In this frame or the last one. (A thread that is a frame behind the others may ask after the start.)
    static bool fresh(uint64_t started, uint64_t frame) { return started != 0 && (started > frame || frame + 1 - started <= 1); }

    struct Seen {
        uint64_t last = 0;
        uint32_t frames = 0;
        uint64_t lacked = 0;  // the frame + 1 a draw was last left out in; 0 = none, or told
    };
    std::mutex mtx_;
    std::unordered_map<uint64_t, Seen> passes_;
    std::unordered_map<uint64_t, uint64_t> targets_;  // the frame + 1 a depth buffer, or a colour, was started anew in
    bool view_seen_ = false;                         // a pass with the view's proportions was drawn in frame after frame
};

}  // namespace machlator::gfx::metal