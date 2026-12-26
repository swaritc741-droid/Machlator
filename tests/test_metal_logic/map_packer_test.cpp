// Small mappings side by side (runtime/darwin/map_packer.hpp), on a PC: a game's way to 64 KiB aligned blocks, from one
// thread and from several, and how many mappings it leaves.
#include <sys/mman.h>
#include <sys/prctl.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "darwin/map_packer.hpp"

using machlator::darwin::MapPacker;
namespace {

int g_failed = 0;
#define CHECK(x) do { if (!(x)) { std::printf("FAILED line %d: %s (errno %d)\n", __LINE__, #x, errno); ++g_failed; } } while (0)

constexpr size_t kPage = 4096, kGame = 65536;
constexpr int kRw = PROT_READ | PROT_WRITE, kAnon = MAP_PRIVATE | MAP_ANONYMOUS;

uintptr_t addr(const void* p) { return reinterpret_cast<uintptr_t>(p); }

struct Range {
    uintptr_t lo, hi;
};
std::vector<Range> mapped() {
    std::vector<Range> v;
    FILE* f = std::fopen("/proc/self/maps", "r");
    char line[600];
    while (f && std::fgets(line, sizeof(line), f)) {
        unsigned long lo = 0, hi = 0;
        if (std::sscanf(line, "%lx-%lx", &lo, &hi) == 2) v.push_back({lo, hi});
    }
    if (f) std::fclose(f);
    return v;
}

// The calls as darwin_mmap and darwin_munmap make them. No packer: the kernel places every block.
struct Memory {
    MapPacker* packer = nullptr;
    uint8_t* map(size_t len) {
        void* p = packer ? packer->map(len, kRw, kAnon) : MAP_FAILED;
        if (p == MAP_FAILED) p = ::mmap(nullptr, len, kRw, kAnon, -1, 0);
        if (p == MAP_FAILED) return nullptr;
        ::prctl(0x53564d41 /* PR_SET_VMA */, 0, p, len, "mlr_guest");  // neighbours are one mapping only with one name
        return static_cast<uint8_t*>(p);
    }
    void unmap(void* p, size_t len) {
        if (::munmap(p, len) != 0) std::abort();
        if (packer) packer->unmapped(addr(p), len);
    }
    // 64 KiB more than needed, the aligned part of it kept.
    uint8_t* map_aligned(size_t len) {
        uint8_t* const raw = map(len + kGame);
        if (!raw) return nullptr;
        auto* const p = reinterpret_cast<uint8_t*>((addr(raw) + kGame - 1) & ~(kGame - 1));
        if (p > raw) unmap(raw, static_cast<size_t>(p - raw));
        uint8_t* const end = raw + len + kGame;
        if (end > p + len) unmap(p + len, static_cast<size_t>(end - (p + len)));
        return p;
    }
};

struct Block {
    uint8_t* p;
    size_t len;
    uint32_t mark;
};
void write_marks(const Block& b) {
    for (size_t o = 0; o < b.len; o += kPage) std::memcpy(b.p + o, &b.mark, 4);
}
bool marks_right(const Block& b) {
    for (size_t o = 0; o < b.len; o += kPage) {
        uint32_t m = 0;
        std::memcpy(&m, b.p + o, 4);
        if (m != b.mark) return false;
    }
    return true;
}
bool all_zero(const Block& b) {
    for (size_t o = 0; o < b.len; o += kPage) {
        if (b.p[o] != 0) return false;
    }
    return true;
}

// `count` blocks mapped, a third of them unmapped on the way; the mappings the live ones are.
size_t churn(MapPacker* packer, int count, size_t gran, size_t* live) {
    Memory mem{packer};
    std::mt19937 rnd(7);
    std::vector<Block> v;
    for (int i = 0; i < count; ++i) {
        const size_t len = rnd() % 3 == 0 ? kGame : gran == kGame ? kGame * (1 + rnd() % 2) : gran * (4 + rnd() % 7);
        const Block b{mem.map_aligned(len), len, static_cast<uint32_t>(rnd())};
        if (!b.p) {
            CHECK(b.p != nullptr);
            break;
        }
        CHECK((addr(b.p) & (kGame - 1)) == 0);
        CHECK(all_zero(b));
        write_marks(b);
        v.push_back(b);
        if (rnd() % 3 == 0 && v.size() > 10) {
            std::swap(v[rnd() % v.size()], v.back());
            CHECK(marks_right(v.back()));
            mem.unmap(v.back().p, v.back().len);
            v.pop_back();
        }
    }
    std::sort(v.begin(), v.end(), [](const Block& a, const Block& b) { return a.p < b.p; });
    for (size_t i = 1; i < v.size(); ++i) CHECK(v[i - 1].p + v[i - 1].len <= v[i].p);
    size_t n = 0, at = 0;
    for (const Range& r : mapped()) {
        while (at < v.size() && addr(v[at].p) + v[at].len <= r.lo) ++at;
        if (at < v.size() && addr(v[at].p) < r.hi) ++n;
    }
    for (const Block& b : v) CHECK(marks_right(b));
    *live = v.size();
    for (const Block& b : v) mem.unmap(b.p, b.len);
    return n;
}

void test_fewer_mappings(bool strict) {
    for (const size_t gran : {kGame, size_t{16384}}) {
        size_t live = 0, packed_live = 0;
        const size_t before = churn(nullptr, 6000, gran, &live);
        MapPacker packer;
        const size_t after = churn(&packer, 6000, gran, &packed_live);
        const MapPacker::Stats s = packer.stats();
        std::printf("  sizes by %zu KiB: %zu blocks are %zu mappings as the kernel places them, %zu side by side (%llu into a "
                    "hole)\n", gran >> 10, live, before, after, static_cast<unsigned long long>(s.refilled));
        CHECK(live == packed_live);
        CHECK(s.placed == 6000 && s.arenas == 1);
        CHECK(s.holes == 0 && s.hole_bytes == 0);  // everything unmapped: the growing end is back at the start
        // The sanitizers place and count mappings of their own.
        if (strict) CHECK(after * (gran == kGame ? 2 : 1) < before);
    }
}

void test_sizes() {
    MapPacker packer;
    CHECK(packer.map(0, kRw, kAnon) == MAP_FAILED);
    CHECK(packer.map(MapPacker::kLargest + 1, kRw, kAnon) == MAP_FAILED);
    CHECK(packer.stats().arenas == 0);
    Memory mem{&packer};
    uint8_t* const a = mem.map(1);
    uint8_t* const b = mem.map(kPage * 5);
    uint8_t* const c = mem.map(kPage * 4);
    CHECK((addr(a) | addr(b) | addr(c)) % MapPacker::kAlign == 0);
    CHECK(b == a + 16384 && c == b + 32768);
    CHECK(packer.stats().hole_bytes == 3 * kPage + 3 * kPage);
    mem.unmap(b, kPage * 5);
    CHECK(packer.stats().holes == 1);
    uint8_t* const d = mem.map(kPage * 8);  // the hole holds it exactly
    CHECK(d == b);
    CHECK(packer.stats().refilled == 1);
    mem.unmap(a, 1);  // a length that is not whole pages
    mem.unmap(c, kPage * 4);
    mem.unmap(d, kPage * 8);
    CHECK(packer.stats().holes == 0);
    CHECK(mem.map(kPage) == a);
    mem.unmap(a, kPage);
}

// Somebody else's memory in a hole and at the growing end stays as it is.
void test_taken_places() {
    MapPacker packer;
    Memory mem{&packer};
    std::vector<uint8_t*> v;
    for (int i = 0; i < 6; ++i) v.push_back(mem.map(kGame));
    mem.unmap(v[2], kGame);
    void* const in_hole = ::mmap(v[2], kGame, kRw, kAnon | MAP_FIXED_NOREPLACE, -1, 0);
    CHECK(in_hole == v[2]);
    void* const at_end = ::mmap(v[5] + kGame, kPage, kRw, kAnon | MAP_FIXED_NOREPLACE, -1, 0);
    CHECK(at_end == v[5] + kGame);
    std::memset(in_hole, 0x55, kGame);
    std::memset(at_end, 0x66, kPage);
    uint8_t* const p = mem.map(kGame);
    CHECK(p && p != in_hole && p != at_end);
    const MapPacker::Stats s = packer.stats();
    CHECK(s.taken == 2 && s.arenas == 2);
    std::memset(p, 0x77, kGame);
    CHECK(v[2][0] == 0x55 && v[2][kGame - 1] == 0x55 && *static_cast<uint8_t*>(at_end) == 0x66);
    // The game unmaps it after all: room again.
    mem.unmap(in_hole, kGame);
    uint8_t* const q = mem.map(kGame);
    CHECK(q == v[2] && q[0] == 0);
    ::munmap(at_end, kPage);
    for (uint8_t* b : v) mem.unmap(b, kGame);
    mem.unmap(p, kGame);
}

void test_threads() {
    MapPacker packer;
    std::vector<std::thread> threads;
    std::vector<int> bad(6);
    for (int t = 0; t < 6; ++t) {
        threads.emplace_back([&packer, &bad, t] {
            Memory mem{&packer};
            std::mt19937 rnd(static_cast<uint32_t>(t + 1));
            std::vector<Block> v;
            for (int i = 0; i < 1500; ++i) {
                const size_t len = 16384 * (1 + rnd() % 12);
                const Block b{rnd() % 4 ? mem.map_aligned(len) : mem.map(len), len, static_cast<uint32_t>(rnd())};
                if (!b.p || (addr(b.p) & 16383) != 0 || !all_zero(b)) ++bad[t];
                if (!b.p) continue;
                write_marks(b);
                v.push_back(b);
                while (v.size() > 150 || (!v.empty() && rnd() % 3 == 0)) {
                    std::swap(v[rnd() % v.size()], v.back());
                    if (!marks_right(v.back())) ++bad[t];
                    mem.unmap(v.back().p, v.back().len);
                    v.pop_back();
                }
                if (rnd() % 16 == 0) {  // memory that is not the packer's
                    void* const other = ::mmap(nullptr, kGame, kRw, kAnon, -1, 0);
                    std::memset(other, 1, kGame);
                    ::munmap(other, kGame);
                }
            }
            for (const Block& b : v) {
                if (!marks_right(b)) ++bad[t];
                mem.unmap(b.p, b.len);
            }
        });
    }
    for (std::thread& t : threads) t.join();
    for (int n : bad) CHECK(n == 0);
    const MapPacker::Stats s = packer.stats();
    std::printf("  threads: %llu placed, %llu into a hole, %llu places taken by others\n",
                static_cast<unsigned long long>(s.placed), static_cast<unsigned long long>(s.refilled),
                static_cast<unsigned long long>(s.taken));
    CHECK(s.placed >= 6 * 1500 * 9 / 10);
}

}  // namespace

int main() {
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    constexpr bool kStrict = false;
#else
    constexpr bool kStrict = true;
#endif
    test_sizes();
    test_taken_places();
    test_fewer_mappings(kStrict);
    test_threads();
    std::printf("map packer: %s\n", g_failed ? "FAILED" : "ok");
    return g_failed ? 1 : 0;
}
