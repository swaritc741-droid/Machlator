// Test of runtime/core/heap_census.cpp behind the linker's --wrap options (run_heap_guard_test.py): the program's own malloc
// calls go through it, as those of the runtime and the game do.

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <thread>
#include <vector>

#include "core/heap_census.hpp"

namespace hc = machlator::core::heap_census;

static int g_failed = 0, g_checks = 0;
#define CHECK(x) \
    do { \
        ++g_checks; \
        if (!(x)) ++g_failed, std::printf("FAILED line %d: %s\n", __LINE__, #x); \
    } while (0)

__attribute__((noinline)) void* leaks_large(size_t n) {
    void* p = std::malloc(n);
    __asm__ volatile("" : : "r"(p) : "memory");
    return p;
}
__attribute__((noinline)) void* leaks_small(size_t n) {
    void* p = std::malloc(n);
    __asm__ volatile("" : : "r"(p) : "memory");
    return p;
}
__attribute__((noinline)) void* leaks_zeroed(size_t n) {
    void* p = std::calloc(1, n);
    __asm__ volatile("" : : "r"(p) : "memory");
    return p;
}

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);  // the first line written would make a buffer, one time in 64 a block of the sample
    void* const early = std::malloc(200000);  // made before the start: its free finds nothing
    CHECK(!hc::on() && hc::total().blocks == 0);
    CHECK(hc::start() && hc::on() && hc::start());
    std::free(early);
    const hc::Total t0 = hc::total();
    CHECK(t0.large_blocks == 0);

    // Large ones to the block.
    std::vector<void*> keep;
    keep.reserve(300000);
    const hc::Total t1 = hc::total();
    for (int i = 0; i < 1000; ++i) keep.push_back(leaks_large(100000));
    hc::Total t = hc::total();
    CHECK(t.large_blocks - t1.large_blocks == 1000 && t.bytes - t1.bytes == 100000000);
    hc::Holder top[4];
    size_t n = hc::holders(top, 4);
    CHECK(n >= 1 && top[0].bytes == 100000000 && top[0].blocks == 1000 && top[0].grown == 100000000 && top[0].calls >= 1);
    for (int i = 0; i < 500; ++i) std::free(keep[static_cast<size_t>(i)]);
    n = hc::holders(top, 4);
    CHECK(n >= 1 && top[0].bytes == 50000000 && top[0].blocks == 500 && top[0].grown == -50000000);
    for (size_t i = 500; i < 1000; ++i) std::free(keep[i]);
    keep.clear();
    CHECK(hc::total().large_blocks == t1.large_blocks);

    // Small ones as a sample: 200 000 blocks within a few per cent.
    for (int i = 0; i < 200000; ++i) keep.push_back(leaks_small(120));
    t = hc::total();
    const double seen = static_cast<double>(t.bytes - t1.bytes) / (200000.0 * 120);
    std::printf("small blocks: %.3f of what there is\n", seen);
    CHECK(seen > 0.85 && seen < 1.15);
    n = hc::holders(top, 1);
    CHECK(n == 1 && top[0].bytes > 20000000);
    for (void* p : keep) std::free(p);
    keep.clear();
    CHECK(hc::total().bytes == t1.bytes && hc::total().blocks == t1.blocks);

    // Moved and grown by realloc, zeroed, aligned.
    void* p = std::malloc(70000);
    p = std::realloc(p, 300000);
    CHECK(hc::total().large_blocks == t1.large_blocks + 1 && hc::total().bytes == t1.bytes + 300000);
    p = std::realloc(p, 0);
    std::free(p);
    CHECK(hc::total().large_blocks == t1.large_blocks);
    p = leaks_zeroed(80000);
    CHECK(static_cast<char*>(p)[79999] == 0 && hc::total().large_blocks == t1.large_blocks + 1);
    std::free(p);
    if (posix_memalign(&p, 4096, 90000) == 0) {
        CHECK(hc::total().large_blocks == t1.large_blocks + 1);
        std::free(p);
    }
    CHECK(hc::total().bytes == t1.bytes);

    // Four threads that pass blocks to each other: nothing is left over.
    std::atomic<void*> box[256] = {};
    std::vector<std::thread> threads;
    for (unsigned k = 0; k < 4; ++k) {
        threads.emplace_back([&box, k] {
            std::mt19937 dice(k);
            for (int i = 0; i < 300000; ++i) {
                void* const mine = std::malloc(dice() % 50 == 0 ? 65536 + dice() % 100000 : 1 + dice() % 400);
                std::free(box[dice() % 256].exchange(mine));
            }
        });
    }
    for (std::thread& th : threads) th.join();
    threads.clear();
    threads.shrink_to_fit();
    for (auto& b : box) std::free(b.load());
    t = hc::total();
    CHECK(t.large_blocks == t1.large_blocks && t.missed == 0);
    std::printf("left after the threads: %lld bytes in %lld blocks\n", static_cast<long long>(t.bytes - t1.bytes),
                static_cast<long long>(t.blocks - t1.blocks));
    CHECK(t.bytes - t1.bytes < 200000 && t.bytes >= t1.bytes);

    // More than there is room for: counted as missed, and the rest stays right.
    for (int i = 0; i < 600000; ++i) hc::made(reinterpret_cast<void*>(0x7000000000ull + 0x20000ull * static_cast<unsigned>(i)), 70000, nullptr);
    t = hc::total();
    CHECK(t.missed > 0 && t.large_blocks - t1.large_blocks + static_cast<int64_t>(t.missed) == 600000);
    for (int i = 0; i < 600000; ++i) hc::gone(reinterpret_cast<void*>(0x7000000000ull + 0x20000ull * static_cast<unsigned>(i)));
    CHECK(hc::total().large_blocks == t1.large_blocks);

    std::printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
