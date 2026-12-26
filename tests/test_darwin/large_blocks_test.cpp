// The large blocks of a program's malloc zone (runtime/darwin/large_blocks.hpp): one mapping for all of them, nothing
// overlaps, contents survive a change of size, freed memory goes back. run_large_blocks_test.py builds and runs it.

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "darwin/large_blocks.hpp"

using machlator::darwin::LargeBlocks;

static int g_failed = 0, g_checks = 0;
#define CHECK(x)                                                     \
    do {                                                             \
        ++g_checks;                                                  \
        if (!(x)) {                                                  \
            if (++g_failed < 20) std::printf("FAIL %d: %s\n", __LINE__, #x); \
        }                                                            \
    } while (0)

static size_t mappings() {
    std::ifstream f("/proc/self/maps");
    size_t n = 0;
    for (std::string s; std::getline(f, s);) ++n;
    return n;
}
static size_t resident_kib() {
    std::ifstream f("/proc/self/statm");
    size_t all = 0, res = 0;
    f >> all >> res;
    return res * static_cast<size_t>(getpagesize()) / 1024;
}

struct Block {
    char* p;
    size_t n;
    unsigned char mark;
};
static void fill(const Block& b) {
    // Every page, and both ends: enough to see a block another one lies over.
    for (size_t i = 0; i < b.n; i += 4096) b.p[i] = static_cast<char>(b.mark);
    b.p[b.n - 1] = static_cast<char>(b.mark);
}
static bool whole(const Block& b, size_t upto) {
    for (size_t i = 0; i < upto; i += 4096) {
        if (static_cast<unsigned char>(b.p[i]) != b.mark) return false;
    }
    return true;
}

static void simple() {
    static LargeBlocks z;
    CHECK(z.take(LargeBlocks::kLeast) == nullptr);  // not open yet
    CHECK(!z.ours(&z));
    CHECK(z.open(size_t{4} << 30));
    CHECK(z.take(LargeBlocks::kLeast - 1) == nullptr);
    CHECK(z.take(LargeBlocks::kMost + 1) == nullptr);
    bool clean = false;
    char* a = static_cast<char*>(z.take(100000, &clean));
    CHECK(a && clean && z.ours(a) && (reinterpret_cast<uintptr_t>(a) & 0xffff) == 0);
    CHECK(z.size_of(a) >= 100000 && z.size_of(a) < 100000 + 4096);
    CHECK(z.size_of(a + 4096) == 0 && z.size_of(a + 0x10000) == 0);  // inside a block: no block
    char* b = static_cast<char*>(z.take(70000));
    CHECK(b == a + 0x20000);
    std::memset(a, 7, 100000);
    CHECK(z.resize(a, 131072) && !z.resize(a, 131073));  // b lies behind it
    CHECK(z.resize(b, 1 << 20));                         // nothing behind that one
    CHECK(!z.resize(a, 65535));                          // too small for here
    CHECK(z.resize(a, 65536) && z.size_of(a) == 65536 && a[65535] == 7);
    char* c = static_cast<char*>(z.take(65536, &clean));  // the unit the shrink left, given back by then
    CHECK(c == a + 0x10000 && clean && c[0] == 0 && c[65535] == 0);
    c[5] = 1;
    z.give(c);
    CHECK(z.size_of(c) == 0);
    z.give(c);  // freed twice: nothing happens
    CHECK(z.resize(a, 131072));  // over the free unit behind it
    CHECK(z.stats().blocks == 2);
    z.give(a);
    clean = true;
    a = static_cast<char*>(z.take(131072, &clean));
    CHECK(a && !clean);  // small freed blocks keep their memory for a while, and say so
    z.give(a);
    z.give(b);
    CHECK(z.stats().blocks == 0 && z.stats().bytes == 0);
    CHECK(z.stats().kept_bytes > 0 && z.trim() > 0 && z.stats().kept_bytes == 0);
    a = static_cast<char*>(z.take(131072, &clean));
    CHECK(a && clean && a[0] == 0 && a[131071] == 0);
    z.give(a);
}

// A block that became GPU memory keeps its pages: it is never handed out as zeroed, nor counted as given back.
static uintptr_t g_gpu_lo = 0, g_gpu_hi = 0;
static void gpu_memory() {
    static LargeBlocks z;
    CHECK(z.open(size_t{1} << 30));
    machlator::core::g_memory_keep_hook.store(+[](const void* p, size_t n) {
        const auto at = reinterpret_cast<uintptr_t>(p);
        return at < g_gpu_hi && at + n > g_gpu_lo;
    });
    constexpr size_t kBig = size_t{4} << 20;  // above what is kept anyway
    bool clean = false;
    char* a = static_cast<char*>(z.take(kBig, &clean));
    void* const wall = z.take(65536);
    CHECK(a && clean && wall);
    std::memset(a, 9, kBig);
    g_gpu_lo = reinterpret_cast<uintptr_t>(a) + (2u << 20);
    g_gpu_hi = g_gpu_lo + 65536;
    z.give(a);
    CHECK(a[2u << 20] == 9 && z.stats().kept_bytes >= kBig && z.trim() == 0);
    CHECK(z.take(kBig, &clean) == a && !clean);
    CHECK(z.resize(a, 1u << 20) && a[2u << 20] == 9);  // the end that a shrink leaves
    char* const rest = static_cast<char*>(z.take(3u << 20, &clean));
    CHECK(rest == a + (1u << 20) && !clean);
    z.give(rest);
    g_gpu_lo = g_gpu_hi = 0;  // the Metal buffer is gone: ordinary memory again
    CHECK(z.trim() > 0 && z.stats().kept_bytes == 0);
    CHECK(z.take(3u << 20, &clean) == rest && clean && rest[1u << 20] == 0);
    machlator::core::g_memory_keep_hook.store(nullptr);
}

// What the game did: many blocks. malloc needs two or three mappings for each on a phone; here they need none.
static void many() {
    static LargeBlocks z;
    CHECK(z.open(size_t{8} << 30));
    const size_t before = mappings();
    std::vector<Block> v;
    for (int i = 0; i < 14000; ++i) {
        const size_t n = 65536 + static_cast<size_t>(i % 97) * 1000;
        Block b{static_cast<char*>(z.take(n)), n, static_cast<unsigned char>(i % 251 + 1)};
        if (!b.p) break;
        b.p[0] = static_cast<char>(b.mark);
        v.push_back(b);
    }
    CHECK(v.size() == 14000);
    CHECK(mappings() <= before + 2);
    for (size_t i = 0; i < v.size(); i += 2) z.give(v[i].p);
    CHECK(mappings() <= before + 2);
    bool ok = true;
    for (size_t i = 1; i < v.size(); i += 2) ok &= static_cast<unsigned char>(v[i].p[0]) == v[i].mark;
    CHECK(ok);
    for (size_t i = 1; i < v.size(); i += 2) z.give(v[i].p);
    z.trim();
    // All free and joined: the whole stretch is there again for the largest block.
    void* top = z.take(LargeBlocks::kMost);
    CHECK(top == z.address() || z.stats().blocks == 1);
    CHECK(z.stats().end_bytes <= z.stats().room_bytes);
    z.give(top);
}

static void memory_goes_back() {
    static LargeBlocks z;
    CHECK(z.open(size_t{4} << 30));
    const size_t before = resident_kib();
    std::vector<Block> v;
    for (int i = 0; i < 200; ++i) {
        Block b{static_cast<char*>(z.take(size_t{1} << 20)), size_t{1} << 20, 9};
        fill(b);
        v.push_back(b);
    }
    CHECK(resident_kib() > before + 190 * 1024);
    for (const Block& b : v) z.give(b.p);
    CHECK(resident_kib() < before + (LargeBlocks::kKeep >> 10) + 4096);
    CHECK(z.stats().kept_bytes <= LargeBlocks::kKeep);
    z.trim();
    CHECK(resident_kib() < before + 4096);
}

static LargeBlocks g_z;
static std::atomic<uint64_t> g_ops{0};
static void worker(unsigned seed, int rounds) {
    std::mt19937 rnd(seed);
    std::vector<Block> v;
    const auto size = [&] {
        const unsigned kind = rnd() % 10;
        if (kind < 7) return size_t{65536} + rnd() % 200000;
        return kind < 9 ? size_t{300000} + rnd() % 1500000 : size_t{2} << 20;
    };
    bool ok = true;
    for (int i = 0; i < rounds; ++i) {
        const unsigned what = rnd() % 100;
        if (v.size() < 40 || (what < 40 && v.size() < 160)) {
            bool clean = false;
            const size_t n = size();
            Block b{static_cast<char*>(g_z.take(n, &clean)), n, static_cast<unsigned char>(rnd() % 255 + 1)};
            if (!b.p) continue;
            if (clean) {
                for (size_t k = 0; k < n; k += 4096) ok &= b.p[k] == 0;
                ok &= b.p[n - 1] == 0;
            }
            fill(b);
            v.push_back(b);
        } else {
            const size_t at = rnd() % v.size();
            Block& b = v[at];
            ok &= whole(b, b.n) && g_z.size_of(b.p) >= b.n;
            if (what < 70) {
                const size_t n = size();
                if (g_z.resize(b.p, n)) {
                    ok &= whole(b, std::min(n, b.n));
                    b.n = n;
                    fill(b);
                }
            } else {
                g_z.give(b.p);
                b = v.back();
                v.pop_back();
            }
        }
        if (what == 99 && rnd() % 20 == 0) g_z.trim();
        g_ops.fetch_add(1, std::memory_order_relaxed);
    }
    for (const Block& b : v) {
        ok &= whole(b, b.n);
        g_z.give(b.p);
    }
    CHECK(ok);
}

int main() {
    simple();
    gpu_memory();
    many();
    memory_goes_back();
    CHECK(g_z.open(size_t{8} << 30));
    std::vector<std::thread> t;
    for (unsigned i = 0; i < 6; ++i) t.emplace_back(worker, 1234 + i, 12000);
    for (auto& x : t) x.join();
    CHECK(g_z.stats().blocks == 0 && g_z.stats().bytes == 0);
    g_z.trim();
    CHECK(g_z.stats().kept_bytes == 0);
    std::printf("%s: %d checks, %d failed, %llu steps on six threads\n", g_failed ? "FAIL" : "PASS", g_checks, g_failed,
                static_cast<unsigned long long>(g_ops.load()));
    return g_failed ? 1 : 0;
}
