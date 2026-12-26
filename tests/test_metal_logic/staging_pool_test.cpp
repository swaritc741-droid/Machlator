// Which staging buffers stay for the next uploads (metal_runtime_staging_pool.hpp), on a PC. Built and run by
// run_metal_logic_test.py.
#include <stdint.h>
#include <stdio.h>

#include <deque>
#include <set>
#include <vector>

#include "../../runtime/graphics/metal/metal_runtime_staging_pool.hpp"

using machlator::gfx::metal::StagingPool;

static int g_bad = 0;
#define CHECK(c)                                          \
    do {                                                  \
        if (!(c)) {                                       \
            printf("FAILED line %d: %s\n", __LINE__, #c); \
            ++g_bad;                                      \
        }                                                 \
    } while (0)

struct Buf {
    int id = 0;
    uint64_t size = 0;
};
constexpr uint64_t K = 1024, M = 1024 * K;
constexpr uint64_t kMin = 64 * K, kMaxOne = 16 * M, kMaxKept = 64 * M;

// The runtime's side: rounds up as staging_acquire does, counts what is made and destroyed.
struct Uploads {
    StagingPool<Buf> pool{kMin, kMaxOne, kMaxKept};
    std::set<int> alive;
    int next = 0, made = 0, reused = 0, destroyed = 0;
    int64_t now = 0;

    Buf get(uint64_t need) {
        Buf b;
        if (pool.take(need, b)) {
            CHECK(alive.count(b.id) == 1);
            CHECK(b.size >= need);
            ++reused;
            return b;
        }
        uint64_t size = kMin;
        while (size < need && size < kMaxOne) size <<= 1;
        if (size < need) size = need;
        b = {++next, size};
        alive.insert(b.id);
        ++made;
        return b;
    }
    void give(const Buf& b) {
        std::vector<Buf> gone;
        pool.put(b, now, gone);
        for (const Buf& g : gone) {
            CHECK(alive.erase(g.id) == 1);  // each one destroyed once
            ++destroyed;
        }
        CHECK(pool.kept_bytes() <= kMaxKept);
    }
};

int main() {
    {  // the smallest that fits, and none that is far too large
        Uploads u;
        const Buf small = u.get(100 * K), large = u.get(3 * M);
        CHECK(small.size == 128 * K && large.size == 4 * M);
        u.give(small);
        u.give(large);
        CHECK(u.get(90 * K).id == small.id);
        CHECK(u.get(90 * K).id != large.id);  // 4 MiB for 90 KiB: a new one
        CHECK(u.get(2 * M).id == large.id);
        CHECK(u.pool.kept() == 0 && u.pool.kept_bytes() == 0);
    }
    {  // larger than may be kept: destroyed at once, the kept ones stay
        Uploads u;
        const Buf a = u.get(1 * M), huge = u.get(17 * M);
        u.give(a);
        u.give(huge);
        CHECK(u.destroyed == 1 && u.alive.count(huge.id) == 0);
        CHECK(u.pool.kept() == 1);
    }
    {  // the one that waited longest goes first
        Uploads u;
        std::vector<Buf> v;
        for (int i = 0; i < 5; ++i) v.push_back(u.get(16 * M));
        for (int i = 0; i < 4; ++i) u.give(v[i]);
        CHECK(u.destroyed == 0 && u.pool.kept_bytes() == kMaxKept);
        u.give(v[4]);
        CHECK(u.destroyed == 1 && u.alive.count(v[0].id) == 0);
    }
    {  // a loading screen of small textures, then a match with one large upload in two frames, each back 3 frames later
        Uploads u;
        std::vector<Buf> load;
        for (int i = 0; i < 400; ++i) load.push_back(u.get((64 + 40 * (i % 60)) * K));
        for (const Buf& b : load) u.give(b);
        CHECK(u.pool.kept_bytes() > kMaxKept - 4 * M);  // full
        const int made_before = u.made;
        std::deque<std::pair<int, Buf>> flying;
        for (int frame = 0; frame < 2000; ++frame) {
            while (!flying.empty() && flying.front().first <= frame) {
                u.give(flying.front().second);
                flying.pop_front();
            }
            if (frame % 2 == 0) flying.push_back({frame + 3, u.get(15 * M)});
            flying.push_back({frame + 3, u.get(200 * K)});
        }
        printf("match: %d buffers made for 3000 uploads\n", u.made - made_before);
        CHECK(u.made - made_before <= 12);
    }
    {  // after a loading screen the buffers nobody wants go, the ones in use stay
        Uploads u;
        std::vector<Buf> load;
        for (int i = 0; i < 100; ++i) load.push_back(u.get(200 * K));
        for (const Buf& b : load) u.give(b);
        const int made_before = u.made;
        for (int step = 0; step < 600; ++step) {  // a tenth of a second each: one upload, back at the next step
            const Buf b = u.get(200 * K);
            u.now += 100;
            u.give(b);
            Buf idle;
            if (u.pool.take_idle(u.now, 30 * 1000, idle)) {
                CHECK(step * 100 >= 29 * 1000);
                CHECK(u.alive.erase(idle.id) == 1);
                ++u.destroyed;
            }
        }
        CHECK(u.made == made_before && u.pool.kept() == 1 && u.destroyed == 99);
    }
    {  // any mix: never above the limit, nothing destroyed twice, nothing lost
        Uploads u;
        unsigned s = 7;
        auto rnd = [&s](unsigned n) { return s = s * 1664525u + 1013904223u, (s >> 8) % n; };
        std::vector<Buf> out;
        for (int i = 0; i < 200000; ++i) {
            if (out.empty() || rnd(2)) {
                out.push_back(u.get(1 + (uint64_t(rnd(1 << 20)) << rnd(6))));
            } else {
                const size_t k = rnd(static_cast<unsigned>(out.size()));
                u.give(out[k]);
                out[k] = out.back();
                out.pop_back();
            }
            if (out.size() > 200) {
                for (const Buf& b : out) u.give(b);
                out.clear();
            }
        }
        CHECK(u.alive.size() == out.size() + u.pool.kept());
        CHECK(u.made - u.destroyed == static_cast<int>(u.alive.size()));
    }
    printf(g_bad ? "FAILED: %d\n" : "ok\n", g_bad);
    return g_bad ? 1 : 0;
}
