// Tests of runtime/darwin/cold_memory.cpp: memory that lies unused moves to a file while threads go on reading, writing,
// unmapping and protecting it. The kernel is asked to swap the pages out (MADV_PAGEOUT), so it needs a system with swap.
#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

#include "core/logger.hpp"
#include "darwin/cold_memory.hpp"

namespace machlator {
void log_msg(LogLevel, const char* tag, const char* fmt, ...) {
    va_list a;
    va_start(a, fmt);
    std::printf("  [%s] ", tag);
    std::vprintf(fmt, a);
    std::printf("\n");
    va_end(a);
}
}  // namespace machlator

using namespace machlator::darwin;
namespace {

int g_failed = 0;
#define CHECK(x) do { if (!(x)) { std::printf("FAILED line %d: %s (errno %d)\n", __LINE__, #x, errno); ++g_failed; } } while (0)

std::mutex g_mtx;
std::map<uintptr_t, size_t> g_game;

uint8_t* map_game(size_t len, void* at = nullptr) {
    void* p = MAP_FAILED;
    if (at) {
        cold::Change c(at, len);
        p = ::mmap(at, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        c.unmapped();
    } else {
        p = ::mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    }
    if (p == MAP_FAILED) std::abort();
    std::lock_guard lock(g_mtx);
    g_game[reinterpret_cast<uintptr_t>(p)] = len;
    return static_cast<uint8_t*>(p);
}
void unmap_game(uint8_t* p, size_t len) {
    cold::Change c(p, len);
    if (::munmap(p, len) != 0) std::abort();
    c.unmapped();
    std::lock_guard lock(g_mtx);
    g_game.erase(reinterpret_cast<uintptr_t>(p));
}
cold::Ranges game() {
    std::lock_guard lock(g_mtx);
    cold::Ranges r;
    for (auto [p, len] : g_game) r.emplace_back(p, p + len);
    return r;
}
void swap_out(uint8_t* p, size_t len) { ::madvise(p, len, 21 /* MADV_PAGEOUT */); }

std::atomic<int> g_crashes{0};
void on_signal(int sig, siginfo_t* info, void*) {
    if (cold::on_fault(info->si_addr)) return;
    ++g_crashes;
    ::signal(sig, SIG_DFL);
}

uint64_t word(uint64_t i) { return i * 0x9E3779B97F4A7C15ULL ^ (i << 7); }

void contents() {
    const size_t len = 64u << 20;
    auto* p = map_game(len);
    auto* w = reinterpret_cast<uint64_t*>(p);
    const size_t n = len / 8;
    for (size_t i = 0; i < n; ++i) w[i] = word(i);
    CHECK(cold::pass() == 0);  // in use: nothing moves
    swap_out(p, len);
    const uint64_t moved = cold::pass();
    std::printf("contents: %llu MiB of 64 moved\n", static_cast<unsigned long long>(moved >> 20));
    CHECK(moved >= (60u << 20));
    size_t bad = 0;
    for (size_t i = 0; i < n; ++i) bad += w[i] != word(i);
    CHECK(bad == 0);
    // Written since: kept, and moved again once unused again.
    for (size_t i = 0; i < n; i += 3) w[i] = ~word(i);
    swap_out(p, len);
    const uint64_t again = cold::pass();
    CHECK(again >= (60u << 20));
    bad = 0;
    for (size_t i = 0; i < n; ++i) bad += w[i] != (i % 3 ? word(i) : ~word(i));
    CHECK(bad == 0);
    CHECK(cold::stats().held <= len);  // the old place was given back
    // What the game says it no longer needs reads as zeros.
    CHECK(::madvise(p + 4096, 8u << 20, MADV_DONTNEED) == 0);
    cold::forget(p + 4096, 8u << 20);
    bad = 0;
    for (size_t i = 0; i < n; ++i) {
        const bool gone = i * 8 >= 4096 && i * 8 < 4096 + (8u << 20);
        bad += w[i] != (gone ? 0 : i % 3 ? word(i) : ~word(i));
    }
    CHECK(bad == 0);
    // The kernel writes there.
    const int zero = ::open("/dev/zero", O_RDONLY);
    CHECK(::read(zero, p + (32u << 20), 1u << 20) == (1 << 20));
    CHECK(w[(32u << 20) / 8] == 0 && w[(33u << 20) / 8 + 1] == ((((33u << 20) / 8 + 1) % 3) ? word((33u << 20) / 8 + 1) : ~word((33u << 20) / 8 + 1)));
    ::close(zero);
    // Half of it unmapped, the rest stays.
    {
        cold::Change c(p, len / 2);
        CHECK(::munmap(p, len / 2) == 0);
        c.unmapped();
    }
    CHECK(cold::stats().held <= len / 2);
    const size_t later = n / 2 + (4u << 20) / 8;
    CHECK(w[later] == (later % 3 ? word(later) : ~word(later)));
    {
        std::lock_guard lock(g_mtx);
        g_game.erase(reinterpret_cast<uintptr_t>(p));
        g_game[reinterpret_cast<uintptr_t>(p) + len / 2] = len / 2;
    }
    unmap_game(p + len / 2, len / 2);
    CHECK(cold::stats().held == 0);
}

// Threads count in their own words all over a range, files are read into it, and pieces of it come and go, while it is
// swapped out and moved all the time. Not one count, byte or read may be lost.
void races(double seconds) {
    const size_t len = 48u << 20;
    auto* const p = map_game(len);
    constexpr int kThreads = 4;
    std::atomic<bool> stop{false};
    std::vector<std::thread> t;
    std::vector<uint64_t> sums(kThreads);
    std::atomic<uint64_t> reads{0}, bad_reads{0}, maps{0}, bad_maps{0};
    for (int k = 0; k < kThreads; ++k) {
        t.emplace_back([&, k] {
            std::mt19937_64 r(static_cast<uint64_t>(k) + 1);
            auto* w = reinterpret_cast<std::atomic<uint32_t>*>(p);
            const size_t n = (len / 2) / 4;
            while (!stop.load(std::memory_order_relaxed)) {
                const size_t at = r() % n;
                for (size_t i = 0; i < 64; ++i) w[(at + i * 97) % n].fetch_add(1, std::memory_order_relaxed);  // shared by all
                sums[static_cast<size_t>(k)] += 64;
                if (r() % 64 == 0) ::usleep(200);
            }
        });
    }
    char name[] = "/tmp/cold_memory_file_XXXXXX";
    const int file = ::mkstemp(name);
    ::unlink(name);
    std::vector<uint64_t> data((256u << 10) / 8);
    for (size_t i = 0; i < data.size(); ++i) data[i] = word(i + 5);
    CHECK(::pwrite(file, data.data(), 256u << 10, 0) == (256 << 10));
    for (int k = 0; k < 2; ++k) {
        t.emplace_back([&, k] {  // into the third quarter
            std::mt19937_64 r(static_cast<uint64_t>(k) + 100);
            uint8_t* const part = p + len / 2 + static_cast<size_t>(k) * (len / 8);
            while (!stop.load(std::memory_order_relaxed)) {
                uint8_t* const to = part + (r() % ((len / 8 - (256u << 10)) / 8)) * 8;
                ssize_t got;
                if (r() % 2) {
                    cold::KernelWrite kw(to, 256u << 10);
                    got = ::pread(file, to, 256u << 10, 0);
                } else {  // two buffers in one call, the second one first in memory
                    std::memset(to, 0, 256u << 10);
                    const iovec v[2] = {{to + (96u << 10), 160u << 10}, {to, 96u << 10}};
                    ssize_t a, b;
                    {
                        cold::KernelWrites kw(v, 2);
                        a = ::preadv(file, v, 1, 96 << 10);
                        b = ::preadv(file, v + 1, 1, 0);
                    }
                    got = a + b;
                }
                ++reads;
                if (got != (256 << 10) || std::memcmp(to, data.data(), 256u << 10) != 0) ++bad_reads;
                ::usleep(300);
            }
        });
    }
    t.emplace_back([&] {  // maps, fills, protects, unmaps, and maps over with a fixed address
        std::mt19937_64 r(7);
        std::vector<std::pair<uint8_t*, uint64_t>> held;
        const size_t size = 3u << 20;
        const auto fine = [&](const std::pair<uint8_t*, uint64_t>& h) {
            auto* w = reinterpret_cast<uint64_t*>(h.first);
            for (size_t i = 0; i < size / 8; i += 61) if (w[i] != word(i + h.second)) return false;
            return true;
        };
        while (!stop.load(std::memory_order_relaxed)) {
            ++maps;
            if (held.size() < 6) {
                held.emplace_back(map_game(size), r());
            } else {
                auto& h = held[r() % held.size()];
                if (!fine(h)) ++bad_maps;
                if (r() % 2) {
                    unmap_game(h.first, size);
                    h.first = map_game(size);
                } else {
                    map_game(size, h.first);
                }
                h.second = r();
                std::swap(h, held.back());
            }
            auto& h = held.back();
            auto* w = reinterpret_cast<uint64_t*>(h.first);
            for (size_t i = 0; i < size / 8; ++i) w[i] = word(i + h.second);
            swap_out(h.first, size);
            {
                cold::Change c(h.first, size);
                CHECK(::mprotect(h.first, size, PROT_NONE) == 0);
            }
            ::usleep(1000);
            {
                cold::Change c(h.first, size);
                CHECK(::mprotect(h.first, size, PROT_READ | PROT_WRITE) == 0);
            }
            ::usleep(3000);
        }
        for (auto& h : held) {
            if (!fine(h)) ++bad_maps;
            unmap_game(h.first, size);
        }
    });
    const cold::Stats before = cold::stats();
    timespec t0{}, t1{};
    ::clock_gettime(CLOCK_MONOTONIC, &t0);
    std::mt19937_64 r(99);
    do {
        for (int i = 0; i < 6; ++i) swap_out(p + (r() % 47) * (1u << 20), 1u << 20);
        cold::pass();
        ::clock_gettime(CLOCK_MONOTONIC, &t1);
    } while (static_cast<double>(t1.tv_sec - t0.tv_sec) + static_cast<double>(t1.tv_nsec - t0.tv_nsec) * 1e-9 < seconds);
    stop = true;
    for (auto& x : t) x.join();
    uint64_t want = 0, have = 0;
    for (uint64_t x : sums) want += x;
    for (size_t i = 0; i < len / 2 / 4; ++i) have += reinterpret_cast<uint32_t*>(p)[i];
    const cold::Stats s = cold::stats();
    std::printf("races: %llu moves (%llu MiB, %llu a second time), %llu writes waited, %llu passed over, longest %.1f ms; counts %llu "
                "of %llu; %llu reads, %llu wrong; %llu maps, %llu wrong\n",
                static_cast<unsigned long long>(s.moves - before.moves), static_cast<unsigned long long>((s.moved - before.moved) >> 20),
                static_cast<unsigned long long>((s.written_again - before.written_again) >> 20), static_cast<unsigned long long>(s.waits),
                static_cast<unsigned long long>(s.passed_over), s.longest_ms, static_cast<unsigned long long>(have),
                static_cast<unsigned long long>(want), static_cast<unsigned long long>(reads), static_cast<unsigned long long>(bad_reads),
                static_cast<unsigned long long>(maps), static_cast<unsigned long long>(bad_maps));
    CHECK(s.moves - before.moves > 50);
    CHECK(s.waits > 0);
    CHECK(have == want);
    CHECK(bad_reads == 0 && reads > 100);
    CHECK(bad_maps == 0 && maps > 100);
    CHECK(g_crashes == 0);
    unmap_game(p, len);
    CHECK(cold::stats().held == 0);
    ::close(file);
}

}  // namespace

int main(int argc, char** argv) {
    ::setvbuf(stdout, nullptr, _IOLBF, 0);
    struct sigaction sa {};
    sa.sa_sigaction = &on_signal;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    ::sigaction(SIGSEGV, &sa, nullptr);
    cold::Options o;
    o.dir = argc > 1 ? argv[1] : "/var/tmp";
    o.game_memory = &game;
    o.most = 2ULL << 30;
    o.spare = 1ULL << 30;
    o.own_thread = false;
    CHECK(!cold::on_fault(&o));  // off: nobody waits
    if (!cold::start(o)) return 2;
    contents();
    races(argc > 2 ? std::atof(argv[2]) : 15);
    // A real fault is still a crash, even right after a move.
    int tries = 0;
    while (cold::on_fault(reinterpret_cast<void*>(0x1000)) && tries < 100) ++tries;
    CHECK(tries < 10);
    std::printf(g_failed ? "%d checks FAILED\n" : "all checks passed\n", g_failed);
    return g_failed ? 1 : 0;
}
