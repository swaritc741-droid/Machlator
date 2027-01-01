// A game's large buffer as ordinary memory (metal_runtime_buffer_mirror.hpp), on a PC. Built and run by
// run_metal_logic_test.py.
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <random>
#include <set>
#include <thread>
#include <vector>

#include "../../runtime/graphics/metal/metal_runtime_buffer_mirror.hpp"

using machlator::gfx::metal::BufferMirror;
using machlator::gfx::metal::MirrorWatch;
using machlator::gfx::metal::PartTeam;

static int g_bad = 0;
#define CHECK(c)                                          \
    do {                                                  \
        if (!(c)) {                                       \
            printf("FAILED line %d: %s\n", __LINE__, #c); \
            ++g_bad;                                      \
        }                                                 \
    } while (0)

constexpr size_t kPage = BufferMirror::kPage;

static void put(uint8_t* p, uint32_t v) { memcpy(p, &v, 4); }
static uint32_t get(const uint8_t* p) {
    uint32_t v = 0;
    memcpy(&v, p, 4);
    return v;
}

// Random writes of all sizes: the GPU's side is the CPU's after every hand-over, and nothing is sent twice.
static void random_writes() {
    std::mt19937_64 rnd(7);
    for (const size_t bytes : {size_t{64 * 1024}, size_t{100000}, size_t{4096 * 3 + 5}, size_t{17}}) {
        std::vector<uint8_t> gpu(bytes, 0);
        const auto m = BufferMirror::make(gpu.data(), bytes);
        CHECK(m && m->pages() == (bytes + kPage - 1) / kPage);
        if (!m) return;
        CHECK(m->hand_over(0, m->pages()).pages == 0);  // all zero on both sides
        for (int round = 0; round < 300; ++round) {
            for (int i = 0; i < 6; ++i) {
                const size_t at = rnd() % bytes;
                const size_t n = std::min(size_t{1} << (rnd() % 14), bytes - at);
                for (size_t k = 0; k < n; ++k) m->cpu()[at + k] = static_cast<uint8_t>(rnd());
            }
            const auto sent = m->hand_over(0, m->pages());
            CHECK(sent.pages > 0 && sent.bytes > 0 && sent.bytes <= bytes);
            CHECK(memcmp(gpu.data(), m->cpu(), bytes) == 0);
            const auto again = m->hand_over(0, m->pages());
            CHECK(again.pages == 0 && again.bytes == 0);
        }
    }
}

// Changes that a weak sum would miss: the signs of two numbers in one column, two lines that change places, one bit or one
// number anywhere.
static void sly_changes() {
    alignas(64) static uint8_t page[kPage];
    std::mt19937_64 rnd(11);
    for (size_t i = 0; i < kPage; i += 4) put(page + i, static_cast<uint32_t>(rnd()));
    const uint64_t before = BufferMirror::mark_of(page);
    for (size_t gap = 4; gap < kPage; gap += 4) {
        for (size_t a = 0; a + gap < kPage; a += 388) {
            page[a + 3] ^= 0x80;
            page[a + gap + 3] ^= 0x80;
            CHECK(BufferMirror::mark_of(page) != before);
            page[a + 3] ^= 0x80;
            page[a + gap + 3] ^= 0x80;
        }
    }
    // The same bit in two places of one column. A formula with additions and shifts alone missed one such pair in 2000.
    for (int i = 0; i < 300000; ++i) {
        const size_t column = rnd() % 64, a = rnd() % 64, b = (a + 1 + rnd() % 63) % 64;
        const auto bit = static_cast<uint8_t>(1u << (rnd() % 8));
        page[a * 64 + column] ^= bit;
        page[b * 64 + column] ^= bit;
        CHECK(BufferMirror::mark_of(page) != before);
        page[a * 64 + column] ^= bit;
        page[b * 64 + column] ^= bit;
    }
    for (size_t a = 0; a < kPage; a += 64) {
        for (size_t b = a + 64; b < kPage; b += 64) {
            std::swap_ranges(page + a, page + a + 64, page + b);
            CHECK(BufferMirror::mark_of(page) != before);
            std::swap_ranges(page + a, page + a + 64, page + b);
        }
    }
    CHECK(BufferMirror::mark_of(page) == before);
    std::set<uint64_t> marks{before};
    for (size_t bit = 0; bit < kPage * 8; ++bit) {
        page[bit / 8] ^= static_cast<uint8_t>(1u << (bit % 8));
        marks.insert(BufferMirror::mark_of(page));
        page[bit / 8] ^= static_cast<uint8_t>(1u << (bit % 8));
    }
    CHECK(marks.size() == kPage * 8 + 1);
    static uint8_t zero[kPage];
    marks = {BufferMirror::mark_of(zero)};
    for (size_t at = 0; at < kPage; at += 4) {  // 1.0f in an empty page, at every place
        put(zero + at, 0x3F800000u);
        marks.insert(BufferMirror::mark_of(zero));
        put(zero + at, 0);
    }
    CHECK(marks.size() == kPage / 4 + 1);
}

// What the GPU writes stays when the CPU writes beside it, and comes to the CPU when it is taken back.
static void both_sides() {
    std::vector<uint8_t> gpu(8 * kPage, 0);
    const auto m = BufferMirror::make(gpu.data(), gpu.size());
    CHECK(m != nullptr);
    if (!m) return;
    put(gpu.data() + 5000, 77);  // the GPU's word
    put(m->cpu() + 5008, 33);    // the CPU's, in the same line
    CHECK(m->hand_over(0, m->pages()).bytes == 8);
    CHECK(get(gpu.data() + 5000) == 77 && get(gpu.data() + 5008) == 33);
    put(m->cpu() + 5016, 44);  // written before the GPU's word came back: still goes to the GPU afterwards
    m->take_back(5000, 4);
    CHECK(get(m->cpu() + 5000) == 77);
    CHECK(m->hand_over(0, m->pages()).bytes == 8);
    CHECK(get(gpu.data() + 5016) == 44);
    CHECK(memcmp(gpu.data(), m->cpu(), gpu.size()) == 0);
    // Over the ends of pages and of the buffer.
    for (size_t i = 0; i < gpu.size(); ++i) gpu[i] = static_cast<uint8_t>(i * 7 + 1);
    const size_t at = 3 * kPage - 10, n = 2 * kPage + 20;
    m->take_back(at, n);
    CHECK(memcmp(gpu.data() + at, m->cpu() + at, n) == 0);
    m->take_back(gpu.size() - 3, 100);
    CHECK(memcmp(gpu.data() + gpu.size() - 3, m->cpu() + gpu.size() - 3, 3) == 0);
    m->take_back(gpu.size(), 4);
    CHECK(m->hand_over(0, m->pages()).pages == 0);
    // The CPU's own words inside a range the GPU wrote only parts of.
    m->take_back(0, gpu.size());
    CHECK(memcmp(gpu.data(), m->cpu(), gpu.size()) == 0);
    put(gpu.data() + 9000, 0xAAAA);
    put(m->cpu() + 9100, 0xBBBB);
    m->take_back(8900, 1000);
    CHECK(get(m->cpu() + 9000) == 0xAAAA && get(m->cpu() + 9100) == 0xBBBB);
    m->hand_over(0, m->pages());
    CHECK(memcmp(gpu.data(), m->cpu(), gpu.size()) == 0);
}

struct Job {
    BufferMirror* m;
    size_t part;
    std::atomic<uint64_t> bytes{0};
    std::atomic<uint32_t> ran{0};
};
static void one_part(void* ctx, size_t i) {
    auto* j = static_cast<Job*>(ctx);
    j->bytes.fetch_add(j->m->hand_over(i * j->part, (i + 1) * j->part).bytes);
    j->ran.fetch_add(1);
}

static void team() {
    constexpr size_t kBytes = 4 << 20, kPart = 64;
    std::vector<uint8_t> gpu(kBytes, 0);
    const auto m = BufferMirror::make(gpu.data(), kBytes);
    CHECK(m != nullptr);
    if (!m) return;
    static PartTeam& helpers = *new PartTeam;
    std::mt19937_64 rnd(3);
    for (int round = 0; round < 400; ++round) {
        for (int i = 0; i < 50; ++i) put(m->cpu() + (rnd() % (kBytes / 4)) * 4, static_cast<uint32_t>(rnd()));
        Job j{m.get(), kPart};
        const size_t parts = (m->pages() + kPart - 1) / kPart;
        helpers.run(parts, &one_part, &j);
        CHECK(j.ran.load() == parts);
        CHECK(memcmp(gpu.data(), m->cpu(), kBytes) == 0);
    }
    Job one{m.get(), m->pages()};
    helpers.run(1, &one_part, &one);
    helpers.run(0, &one_part, &one);
    CHECK(one.ran.load() == 1);
}

#ifndef __SANITIZE_THREAD__
// The game goes on writing while its pages are looked at: nothing is lost, it comes with the next hand-over.
static void busy_writer() {
    constexpr size_t kBytes = 1 << 20;
    std::vector<uint8_t> gpu(kBytes, 0);
    const auto m = BufferMirror::make(gpu.data(), kBytes);
    CHECK(m != nullptr);
    if (!m) return;
    std::atomic<bool> stop{false};
    std::thread writer([&] {
        std::mt19937 rnd(5);
        while (!stop.load(std::memory_order_relaxed)) {
            auto* const w = reinterpret_cast<uint32_t*>(m->cpu()) + rnd() % (kBytes / 4);
            __atomic_store_n(w, __atomic_load_n(w, __ATOMIC_RELAXED) ^ (1u << (rnd() % 32)), __ATOMIC_RELAXED);
        }
    });
    for (int i = 0; i < 300; ++i) m->hand_over(0, m->pages());
    stop.store(true);
    writer.join();
    m->hand_over(0, m->pages());
    CHECK(memcmp(gpu.data(), m->cpu(), kBytes) == 0);
}

// ---- chunks that sleep read-only while nobody writes to them ----
#ifndef __SANITIZE_ADDRESS__  // it has its own idea of a refused write

static MirrorWatch g_watch;
static std::atomic<uint64_t> g_faults{0};
static void on_segv(int, siginfo_t* info, void*) {
    const int saved = errno;
    if (g_watch.on_fault(info->si_addr)) {
        g_faults.fetch_add(1, std::memory_order_relaxed);
        errno = saved;
        return;
    }
    signal(SIGSEGV, SIG_DFL);  // a real crash: the write comes again
}
static void catch_faults() {
    struct sigaction sa {};
    sa.sa_sigaction = &on_segv;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, nullptr);
}
static void spin(uint32_t n) {
    for (uint32_t i = 0; i < n; ++i) __asm__ volatile("" ::: "memory");
}
// One commit: each chunk that is awake is looked at.
static uint64_t commit(BufferMirror& m, bool allow_cool = true) {
    uint64_t pages = 0;
    for (size_t c = 0; c < m.num_chunks(); ++c) {
        if (m.is_chunk_cold(c)) continue;
        const size_t last = std::min(m.pages(), (c + 1) * BufferMirror::kChunkPages);
        pages += m.hand_over_chunk(c, c * BufferMirror::kChunkPages, last, allow_cool).pages;
    }
    return pages;
}
static bool sleeps(BufferMirror& m) {
    for (size_t c = 0; c < m.num_chunks(); ++c) {
        if (!m.is_chunk_cold(c)) return false;
    }
    return true;
}
static int commits_to_sleep(BufferMirror& m) {
    for (int i = 1; i <= 1000; ++i) {
        commit(m);
        if (sleeps(m)) return i;
    }
    return -1;
}

static void sleeping() {
    constexpr size_t kBytes = (2 << 20) + 300000;
    std::vector<uint8_t> gpu(kBytes, 0);
    const auto m = BufferMirror::make(gpu.data(), kBytes);
    CHECK(m && m->num_chunks() == 3);
    if (!m) return;
    const uint32_t slot = g_watch.add(m.get());
    CHECK(slot < MirrorWatch::kMost);
    put(m->cpu() + 100, 1);
    CHECK(commit(*m) == 1);
    const int first = commits_to_sleep(*m);
    CHECK(first == 8);
    // A write wakes one chunk, with one fault, and goes to the GPU with the next commit.
    const uint64_t faults = g_faults.load();
    put(m->cpu() + (1 << 20) + 40, 7);
    put(m->cpu() + (1 << 20) + 9000, 8);
    CHECK(g_faults.load() == faults + 1);
    CHECK(m->is_chunk_cold(0) && !m->is_chunk_cold(1) && m->is_chunk_cold(2));
    CHECK(commit(*m) == 2);
    CHECK(memcmp(gpu.data(), m->cpu(), kBytes) == 0);
    // It sleeps again, only later than the first time.
    const int second = commits_to_sleep(*m);
    CHECK(second == 16);
    // What the GPU wrote comes into a sleeping chunk.
    put(gpu.data() + 5000, 99);
    m->take_back(5000, 4);
    CHECK(get(m->cpu() + 5000) == 99);
    commits_to_sleep(*m);
    // The end of the buffer, in the last page.
    m->cpu()[kBytes - 1] = 3;
    CHECK(commit(*m) == 1 && gpu[kBytes - 1] == 3);
    commits_to_sleep(*m);
    CHECK(sleeps(*m));
    // A system call: refused where nobody announced it, in order where somebody did.
    const int zero = open("/dev/zero", O_RDONLY | O_CLOEXEC);
    CHECK(read(zero, m->cpu(), 4096) == -1 && errno == EFAULT);
    g_watch.kernel_write(m->cpu() + 4000, 1 << 20, true);
    CHECK(!m->is_chunk_cold(0) && !m->is_chunk_cold(1) && m->is_chunk_cold(2));
    for (int i = 0; i < 300; ++i) commit(*m);  // none of it goes to sleep while the call lasts
    CHECK(!m->is_chunk_cold(0) && !m->is_chunk_cold(1));
    CHECK(read(zero, m->cpu() + 4000, 1 << 20) == 1 << 20);
    g_watch.kernel_write(m->cpu() + 4000, 1 << 20, false);
    commit(*m);
    CHECK(memcmp(gpu.data(), m->cpu(), kBytes) == 0);
    CHECK(get(m->cpu() + 5000) == 0 && get(m->cpu() + (1 << 20) + 40) == 0);
    // Memory beside the mirror is nobody's.
    uint32_t other = 0;
    CHECK(!g_watch.on_fault(&other));
    CHECK(!g_watch.on_fault(m->cpu() + m->room()));
    // Let go: writable again without anybody who would wake it.
    commits_to_sleep(*m);
    g_watch.remove(slot, m.get());
    CHECK(!g_watch.on_fault(m->cpu()));
    const uint64_t before = g_faults.load();
    for (size_t at = 0; at < kBytes; at += kPage) m->cpu()[at] = 1;
    CHECK(g_faults.load() == before);
    commit(*m, false);
    CHECK(memcmp(gpu.data(), m->cpu(), kBytes) == 0);
    close(zero);
}

// Two threads of a game write now and then, another one's file reads go there, buffers come and go beside them, and commits
// put to sleep whatever rests. Nothing stands still, no read is refused, and in the end the GPU has everything.
static void sleep_and_writes(double seconds) {
    constexpr size_t kBytes = 1 << 16, kHalf = kBytes / 2;
    const auto from = std::chrono::steady_clock::now();
    const auto gone = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - from).count(); };
    const int zero = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    uint64_t mirrors = 0, refused = 0, wrong = 0, asleep = 0;
    std::mt19937 rnd(17);
    while (gone() < seconds) {
        std::vector<uint8_t> gpu(kBytes, 0);
        const auto m = BufferMirror::make(gpu.data(), kBytes);
        if (!m) return;
        const uint32_t slot = g_watch.add(m.get());
        std::atomic<bool> stop{false};
        std::atomic<uint64_t> bad{0};
        const auto writer = [&](uint32_t seed) {
            std::mt19937 r(seed);
            while (!stop.load(std::memory_order_relaxed)) {
                auto* const w = reinterpret_cast<uint32_t*>(m->cpu()) + r() % (kHalf / 4);
                __atomic_fetch_add(w, 1u, __ATOMIC_RELAXED);
                spin(r() % 600000);
            }
        };
        std::thread a(writer, rnd()), b(writer, rnd());
        std::thread reads([&, seed = rnd()] {
            std::mt19937 r(seed);
            while (!stop.load(std::memory_order_relaxed)) {
                const size_t n = 1 + r() % 20000, at = kHalf + r() % (kHalf - n);
                g_watch.kernel_write(m->cpu() + at, n, true);
                if (read(zero, m->cpu() + at, n) != static_cast<ssize_t>(n)) bad.fetch_add(1);
                g_watch.kernel_write(m->cpu() + at, n, false);
                spin(r() % 600000);
            }
        });
        for (int i = 0; i < 200; ++i) {
            commit(*m);
            asleep += m->is_chunk_cold(0);
        }
        stop.store(true);
        a.join();
        b.join();
        reads.join();
        commit(*m);
        if (memcmp(gpu.data(), m->cpu(), kBytes) != 0) ++wrong;
        refused += bad.load();
        g_watch.remove(slot, m.get());
        ++mirrors;
    }
    CHECK(refused == 0);
    CHECK(wrong == 0);
    CHECK(asleep > mirrors);  // they did sleep
    printf("sleeping chunks: %llu buffers, %llu faults, %llu reads refused, %llu buffers wrong\n",
           static_cast<unsigned long long>(mirrors), static_cast<unsigned long long>(g_faults.load()),
           static_cast<unsigned long long>(refused), static_cast<unsigned long long>(wrong));
    close(zero);
}

// A chunk is put to sleep in the very moment in which one thread writes and the signal handler of another, late, wakes it:
// around the eighth clean commit, over and over with new buffers. A handler that believes the mark ("awake already") left
// such a write standing still for ever.
static void asleep_under_the_pen(double seconds) {
    constexpr size_t kBytes = 1 << 16;
    static std::vector<uint8_t> gpu;
    gpu.assign(kBytes, 0);
    const auto from = std::chrono::steady_clock::now();
    std::atomic<BufferMirror*> now{nullptr};
    std::atomic<uint32_t> round{0}, done{0};
    std::atomic<bool> stop{false};
    const auto pen = [&](size_t at, uint32_t bit) {
        for (uint32_t seen = 0; !stop.load();) {
            const uint32_t r = round.load();
            if (r == seen) continue;
            seen = r;
            BufferMirror* const m = now.load();
            spin((r * 7919u + bit) % 100000);
            __atomic_store_n(reinterpret_cast<uint32_t*>(m->cpu() + at), r, __ATOMIC_RELAXED);
            done.fetch_or(bit);
        }
    };
    const auto late = [&] {
        for (uint32_t seen = 0; !stop.load();) {
            const uint32_t r = round.load();
            if (r == seen) continue;
            seen = r;
            BufferMirror* const m = now.load();
            for (int i = 0; i < 40; ++i) {
                spin(r * 31u % 500);
                m->wake_chunk(0);
            }
            done.fetch_or(4);
        }
    };
    std::thread a(pen, 64, 1), b(pen, 8 * kPage, 2), c(late);
    uint64_t rounds = 0, lost = 0;
    bool stuck = false;
    while (!stuck && std::chrono::duration<double>(std::chrono::steady_clock::now() - from).count() < seconds) {
        std::fill(gpu.begin(), gpu.end(), uint8_t{0});
        const auto m = BufferMirror::make(gpu.data(), kBytes);
        const uint32_t slot = g_watch.add(m.get());
        for (int i = 0; i < 7; ++i) commit(*m);
        done.store(0);
        now.store(m.get());
        const uint32_t r = round.fetch_add(1) + 1;
        for (int i = 0; i < 12; ++i) commit(*m);
        const auto waits = std::chrono::steady_clock::now();
        while (done.load() != 7) {
            if (std::chrono::steady_clock::now() - waits > std::chrono::seconds(5)) {
                stuck = true;
                printf("FAILED: a write into a chunk that went to sleep stands still\n");
                fflush(stdout);
                _exit(1);
            }
        }
        commit(*m);
        if (get(gpu.data() + 64) != r || get(gpu.data() + 8 * kPage) != r) ++lost;
        g_watch.remove(slot, m.get());
        ++rounds;
    }
    stop.store(true);
    a.join();
    b.join();
    c.join();
    CHECK(lost == 0);
    printf("put to sleep under a write: %llu times, %llu writes lost\n", static_cast<unsigned long long>(rounds),
           static_cast<unsigned long long>(lost));
}

#endif

static void how_long() {
    constexpr size_t kBytes = 64 << 20, kPart = 256;
    std::vector<uint8_t> gpu(kBytes, 0);
    const auto m = BufferMirror::make(gpu.data(), kBytes);
    if (!m) return;
    for (size_t i = 0; i < kBytes; i += 4) put(m->cpu() + i, static_cast<uint32_t>(i * 2654435761u));
    m->hand_over(0, m->pages());
    static PartTeam& helpers = *new PartTeam;
    const auto ms = [](auto from) {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count();
    };
    double alone = 1e9, together = 1e9;
    for (int i = 0; i < 5; ++i) {
        auto t = std::chrono::steady_clock::now();
        CHECK(m->hand_over(0, m->pages()).pages == 0);
        alone = std::min(alone, ms(t));
        Job j{m.get(), kPart};
        t = std::chrono::steady_clock::now();
        helpers.run(m->pages() / kPart, &one_part, &j);
        together = std::min(together, ms(t));
    }
    printf("64 MiB with nothing changed: %.1f ms on one thread, %.1f ms with the helpers\n", alone, together);
}
#endif

int main() {
    random_writes();
    sly_changes();
    both_sides();
    team();
#ifndef __SANITIZE_THREAD__
    busy_writer();
#ifndef __SANITIZE_ADDRESS__
    catch_faults();
    sleeping();
    sleep_and_writes(2.0);
    asleep_under_the_pen(3.0);
#endif
    how_long();
#endif
    if (g_bad == 0) printf("buffer mirror: all passed\n");
    return g_bad ? 1 : 0;
}
