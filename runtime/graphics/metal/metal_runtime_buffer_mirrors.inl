// Part of metal_runtime.cpp (included there, inside its namespaces).
//
// Large buffers of a game that lie in ordinary memory for its CPU (metal_runtime_buffer_mirror.hpp says why and how): which
// ones, and when the two sides are brought together. -contents answers the ordinary memory, and so does every place of the
// runtime that reads or writes a buffer through VkAllocatedBuffer::mapped.
//
//   * To the GPU: at each -commit and before the CPU sets the value of an MTLSharedEvent, that is before the GPU may read
//     what the CPU has written.
//   * To the CPU: what a blit or a visibility result writes into such a buffer, once its command buffer is done and before
//     anything tells the game so. What a shader writes there the CPU does not see: nobody can tell from here where that is.
//
// MACHLATOR_CPU_COPY: "auto" where the CPU sees GPU memory uncached, which a profile sets for a game known to keep its
// objects in such a buffer and not to write there from shaders (profiles/nba2k); 1 for every game on every chip; else off.
// MACHLATOR_CPU_COPY_SMALL=1: with it, every Shared buffer from a page on, not only the largest. A test: with a Mali-G720 the
// game's own threads needed 1353 ms of CPU time a frame on the court though the large buffer was ordinary memory (issue 235),
// and 100 MiB in 3300 small buffers were not.

namespace mirrors {

constexpr uint64_t kLargeBytes = 32ull << 20;
constexpr size_t kPartPages = BufferMirror::kChunkPages;  // of one step of a helper thread: 1 MiB

struct Entry {
    uint64_t buffer;  // VkBuffer handle
    std::shared_ptr<BufferMirror> mirror;
    uint32_t watch_slot = MirrorWatch::kMost;
};
struct GpuWrite {
    const MlrMTLCommandBuffer* cb;  // until it is committed
    uint64_t seq;                   // from then on: its submission number
    uint64_t buffer, at, bytes;
};
// Leaf locks: g_mtx for the list and for both sides of every mirror, g_writes_mtx for g_writes. The two are never held together.
std::mutex g_mtx, g_writes_mtx;
std::vector<Entry>& g_list = *new std::vector<Entry>;  // never destroyed: the game's threads outlive main
MirrorWatch g_watch;  // changed under g_mtx
// g_list as work for the helper threads: pages of one mirror, and the pieces of each step (about kPartPages together). Made
// anew after the list has changed.
struct Piece {
    BufferMirror* mirror;
    size_t first, last;
    bool watchable = false;
};
struct Steps {
    std::vector<Piece> pieces;
    std::vector<size_t> begin;  // of each step in `pieces`, and the end
    bool stale = true;
};
Steps& g_steps = *new Steps;
std::vector<GpuWrite>& g_writes = *new std::vector<GpuWrite>;
std::atomic<uint32_t> g_count{0}, g_writes_count{0};
PartTeam& g_team = *new PartTeam;
std::atomic<uint64_t> g_all_pages{0};  // of all the buffers there are
// Since the last line of the log.
std::atomic<uint64_t> g_runs{0}, g_run_ns{0}, g_run_max_ns{0}, g_pages{0}, g_bytes{0}, g_back{0}, g_back_bytes{0},
    g_scanned_pages{0}, g_wakes{0};

bool cold_enabled() {
    static const bool s_on = [] {
        const char* v = std::getenv("MACHLATOR_CPU_COPY_COLD");  // Debug, Runtime switches
        return (!v || v[0] != '0') && ::sysconf(_SC_PAGESIZE) == static_cast<long>(BufferMirror::kPage);
    }();
    return s_on;
}

// core::g_mirror_fault_hook, in the crash handler of the thread that wrote.
bool on_fault(void* addr) {
    if (!g_watch.on_fault(addr)) return false;
    g_wakes.fetch_add(1, std::memory_order_relaxed);
    return true;
}
// core::g_mirror_kernel_write_hook.
void on_kernel_write(const void* addr, size_t len, bool begins) { g_watch.kernel_write(addr, len, begins); }

// g_mtx held.
uint32_t register_watch(BufferMirror* m) {
    if (!cold_enabled()) return MirrorWatch::kMost;
    const uint32_t slot = g_watch.add(m);
    if (!core::g_mirror_fault_hook.load(std::memory_order_relaxed)) {
        core::g_mirror_kernel_write_hook.store(&on_kernel_write, std::memory_order_release);
        core::g_mirror_fault_hook.store(&on_fault, std::memory_order_release);
    }
    return slot;
}

bool wanted() {
    static const int s_mode = [] {
        const char* v = std::getenv("MACHLATOR_CPU_COPY");
        return !v ? 0 : std::strcmp(v, "auto") == 0 ? 1 : std::strcmp(v, "1") == 0 ? 2 : 0;
    }();
    return s_mode == 2 || (s_mode == 1 && core::uncached::on());
}

uint64_t least_bytes() {
    static const uint64_t s_least = [] {
        const char* v = std::getenv("MACHLATOR_CPU_COPY_SMALL");
        return v && v[0] == '1' ? uint64_t{BufferMirror::kPage} : kLargeBytes;
    }();
    return s_least;
}

// A new Shared buffer nobody has seen yet, zeroed from `unset` on.
void attach(vk::VkAllocatedBuffer& b, uint64_t unset) {
    if (b.size < least_bytes() || !b.mapped || b.buffer == VK_NULL_HANDLE || !wanted()) return;
    if (unset != 0) std::memset(b.mapped, 0, static_cast<size_t>(std::min<uint64_t>(unset, b.size)));
    auto m = BufferMirror::make(b.mapped, static_cast<size_t>(b.size));
    const double mib = static_cast<double>(b.size) / (1 << 20);
    if (!m) {
        MLR_LOGW(kTag, "CPU copies: no memory for one of a buffer of %.1f MiB: the game works in the GPU's memory", mib);
        return;
    }
    b.mapped = m->cpu();
    static std::atomic<uint32_t> s_told{0};
    if (b.size >= kLargeBytes) {
        MLR_LOGI(kTag, "CPU copies: a Shared buffer of %.1f MiB is ordinary memory for the game's CPU; what it changes there goes to "
                 "the GPU at every commit", mib);
    } else if (s_told.fetch_add(1, std::memory_order_relaxed) == 0) {
        MLR_LOGI(kTag, "CPU copies: the small Shared buffers too (MACHLATOR_CPU_COPY_SMALL), the first one of %.3f MiB", mib);
    }
    const std::lock_guard lock(g_mtx);
    const uint32_t slot = register_watch(m.get());
    g_list.push_back({heapmem::handle_of(b.buffer), std::move(m), slot});
    g_steps.stale = true;
    g_all_pages.fetch_add(g_list.back().mirror->pages(), std::memory_order_relaxed);
    g_count.fetch_add(1, std::memory_order_release);
}

// What the CPU wrote is in the GPU's memory, not in this core's or a helper's write buffer.
void drain() {
#if defined(__aarch64__)
    __asm__ volatile("dsb st" ::: "memory");
#else
    std::atomic_thread_fence(std::memory_order_seq_cst);
#endif
}

void lay_out(const std::vector<Entry>& list, Steps& to) {
    to.pieces.clear();
    to.begin.assign(1, 0);
    size_t in_step = 0;
    for (const Entry& e : list) {
        const bool watchable = e.watch_slot < MirrorWatch::kMost;
        const size_t all = e.mirror->pages();
        if (all <= BufferMirror::kChunkPages) {
            if (in_step != 0 && in_step + all > kPartPages) {
                to.begin.push_back(to.pieces.size());
                in_step = 0;
            }
            to.pieces.push_back({e.mirror.get(), 0, all, watchable});
            in_step += all;
            if (in_step >= kPartPages) {
                to.begin.push_back(to.pieces.size());
                in_step = 0;
            }
            continue;
        }
        if (in_step != 0) {
            to.begin.push_back(to.pieces.size());
            in_step = 0;
        }
        for (size_t at = 0; at < all; at += BufferMirror::kChunkPages) {
            const size_t end = std::min(all, at + BufferMirror::kChunkPages);
            to.pieces.push_back({e.mirror.get(), at, end, watchable});
            to.begin.push_back(to.pieces.size());
        }
    }
    if (in_step != 0) to.begin.push_back(to.pieces.size());
    to.stale = false;
}

struct Job {
    const Steps* steps;
    bool allow_cool = false;
    std::atomic<uint64_t> pages{0}, bytes{0}, scanned{0};
};
void hand_over_part(void* ctx, size_t i) {
    auto* const j = static_cast<Job*>(ctx);
    BufferMirror::Sent all;
    uint64_t scanned = 0;
    for (size_t k = j->steps->begin[i]; k < j->steps->begin[i + 1]; ++k) {
        const Piece& p = j->steps->pieces[k];
        const size_t c = p.first / BufferMirror::kChunkPages;
        if (p.mirror->is_chunk_cold(c)) continue;
        scanned += p.last - p.first;
        const BufferMirror::Sent s = p.mirror->hand_over_chunk(c, p.first, p.last, j->allow_cool && p.watchable);
        all.pages += s.pages;
        all.bytes += s.bytes;
    }
    if (scanned != 0) j->scanned.fetch_add(scanned, std::memory_order_relaxed);
    if (all.pages == 0) return;
    drain();
    j->pages.fetch_add(all.pages, std::memory_order_relaxed);
    j->bytes.fetch_add(all.bytes, std::memory_order_relaxed);
}
// g_mtx held.
void hand_over(const Steps& steps, bool allow_cool = true) {
    Job j{&steps, allow_cool && cold_enabled()};
    g_team.run(steps.begin.size() - 1, &hand_over_part, &j);
    g_pages.fetch_add(j.pages.load(std::memory_order_relaxed), std::memory_order_relaxed);
    g_bytes.fetch_add(j.bytes.load(std::memory_order_relaxed), std::memory_order_relaxed);
    g_scanned_pages.fetch_add(j.scanned.load(std::memory_order_relaxed), std::memory_order_relaxed);
}

// The GPU is about to be given work, or a sign it waits for.
void flush() {
    if (g_count.load(std::memory_order_acquire) == 0) return;
    const int64_t t0 = mono_now_ns();
    {
        const std::lock_guard lock(g_mtx);
        if (g_steps.stale) lay_out(g_list, g_steps);
        hand_over(g_steps);
    }
    const auto ns = static_cast<uint64_t>(mono_now_ns() - t0);
    g_runs.fetch_add(1, std::memory_order_relaxed);
    g_run_ns.fetch_add(ns, std::memory_order_relaxed);
    uint64_t mx = g_run_max_ns.load(std::memory_order_relaxed);
    while (ns > mx && !g_run_max_ns.compare_exchange_weak(mx, ns, std::memory_order_relaxed)) {
    }
}

// The game has let the buffer go: `b` is the driver's again, with everything the CPU wrote. The caller keeps what comes back
// (null: it had no copy) for as long as the memory of the buffer.
std::shared_ptr<BufferMirror> detach(vk::VkAllocatedBuffer& b) {
    if (g_count.load(std::memory_order_acquire) == 0) return nullptr;
    const std::lock_guard lock(g_mtx);
    const auto it = std::find_if(g_list.begin(), g_list.end(),
                                 [&](const Entry& e) { return e.buffer == heapmem::handle_of(b.buffer); });
    if (it == g_list.end()) return nullptr;
    std::vector<Entry> gone;
    gone.push_back(std::move(*it));
    *it = std::move(g_list.back());
    g_list.pop_back();
    g_steps.stale = true;
    g_count.fetch_sub(1, std::memory_order_release);
    g_watch.remove(gone.front().watch_slot, gone.front().mirror.get());
    gone.front().watch_slot = MirrorWatch::kMost;
    Steps last;
    lay_out(gone, last);
    hand_over(last, /*allow_cool=*/false);
    std::shared_ptr<BufferMirror> m = std::move(gone.front().mirror);
    g_all_pages.fetch_sub(m->pages(), std::memory_order_relaxed);
    b.mapped = m->gpu();
    return m;
}

// `cb` has a GPU write of [at, at + bytes) into the buffer. Its recording lock is held.
void gpu_writes(const MlrMTLCommandBuffer* cb, VkBuffer buffer, uint64_t at, uint64_t bytes) {
    if (g_count.load(std::memory_order_acquire) == 0) return;
    const uint64_t handle = heapmem::handle_of(buffer);
    {
        const std::lock_guard lock(g_mtx);
        if (std::none_of(g_list.begin(), g_list.end(), [&](const Entry& e) { return e.buffer == handle; })) return;
    }
    const std::lock_guard lock(g_writes_mtx);
    g_writes.push_back({cb, 0, handle, at, bytes});
    g_writes_count.fetch_add(1, std::memory_order_release);
}
// `cb` has its submission number.
void on_commit(const MlrMTLCommandBuffer* cb, uint64_t seq) {
    if (g_writes_count.load(std::memory_order_acquire) == 0) return;
    const std::lock_guard lock(g_writes_mtx);
    for (GpuWrite& w : g_writes) {
        if (w.cb != cb) continue;
        w.cb = nullptr;
        w.seq = seq;
    }
}
// `cb` goes without a commit.
void dropped(const MlrMTLCommandBuffer* cb) {
    if (g_writes_count.load(std::memory_order_acquire) == 0) return;
    const std::lock_guard lock(g_writes_mtx);
    g_writes_count.fetch_sub(static_cast<uint32_t>(std::erase_if(g_writes, [cb](const GpuWrite& w) { return w.cb == cb; })),
                             std::memory_order_release);
}
// The GPU is done with everything up to submission `seq`; the game does not know yet.
void on_done(uint64_t seq) {
    if (g_writes_count.load(std::memory_order_acquire) == 0) return;
    std::vector<GpuWrite> done;
    {
        const std::lock_guard lock(g_writes_mtx);
        std::erase_if(g_writes, [&](const GpuWrite& w) {
            if (w.cb != nullptr || w.seq > seq) return false;
            done.push_back(w);
            return true;
        });
        g_writes_count.fetch_sub(static_cast<uint32_t>(done.size()), std::memory_order_release);
    }
    const std::lock_guard lock(g_mtx);
    for (const GpuWrite& w : done) {
        for (const Entry& e : g_list) {
            if (e.buffer != w.buffer) continue;
            e.mirror->take_back(static_cast<size_t>(w.at), static_cast<size_t>(w.bytes));
            g_back.fetch_add(1, std::memory_order_relaxed);
            g_back_bytes.fetch_add(w.bytes, std::memory_order_relaxed);
        }
    }
}

void log_window(double seconds) {
    if (g_count.load(std::memory_order_acquire) == 0) return;
    const uint64_t n = g_runs.exchange(0, std::memory_order_relaxed), ns = g_run_ns.exchange(0, std::memory_order_relaxed),
                   mx = g_run_max_ns.exchange(0, std::memory_order_relaxed), pages = g_pages.exchange(0, std::memory_order_relaxed),
                   bytes = g_bytes.exchange(0, std::memory_order_relaxed), back = g_back.exchange(0, std::memory_order_relaxed),
                   back_bytes = g_back_bytes.exchange(0, std::memory_order_relaxed),
                   scanned = g_scanned_pages.exchange(0, std::memory_order_relaxed),
                   wakes = g_wakes.exchange(0, std::memory_order_relaxed);
    const double each = n ? 1.0 / static_cast<double>(n) : 0.0;
    MLR_LOGI(kTag, "CPU copies %.1fs: %u buffers of %.1f MiB (%.1f MiB hot, %llu wakes), handed over %llu times, %.2f ms each (%.2f at most), %.0f pages changed each time, "
             "%.0f KiB of them written | from the GPU: %llu times, %.1f KiB", seconds, g_count.load(std::memory_order_relaxed),
             static_cast<double>(g_all_pages.load(std::memory_order_relaxed) * BufferMirror::kPage) / (1 << 20),
             static_cast<double>(scanned * BufferMirror::kPage) / (1 << 20) * each,
             static_cast<unsigned long long>(wakes),
             static_cast<unsigned long long>(n), static_cast<double>(ns) / 1e6 * each, static_cast<double>(mx) / 1e6,
             static_cast<double>(pages) * each, static_cast<double>(bytes) / 1024.0 * each, static_cast<unsigned long long>(back),
             static_cast<double>(back_bytes) / 1024.0);
}

}  // namespace mirrors
