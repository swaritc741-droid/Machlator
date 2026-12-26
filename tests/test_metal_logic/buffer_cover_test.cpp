// Which live buffer holds a GPU address (metal_runtime_buffer_cover.hpp), against a plain search over all of them.

#include <cstdio>
#include <map>
#include <random>
#include <vector>

#include "../../runtime/graphics/metal/metal_runtime_buffer_cover.hpp"

using machlator::gfx::metal::BufferCover;

struct Buf {
    int id;
};
static int g_failed = 0, g_checks = 0;
#define CHECK(x)                                                              \
    do {                                                                      \
        ++g_checks;                                                           \
        if (!(x) && ++g_failed < 20) std::printf("FAIL %d: %s\n", __LINE__, #x); \
    } while (0)

int main() {
    {
        Buf pool{1}, up{2}, twin{3}, longer{4};
        BufferCover<Buf> c;
        CHECK(c.find(0x1000).buffer == nullptr && !c.remove(0x1000, &pool));
        c.add(0x10000, 0x40000, &pool);
        CHECK(c.find(0xffff).buffer == nullptr && c.find(0x10000).buffer == &pool && c.find(0x4ffff).buffer == &pool);
        CHECK(c.find(0x50000).buffer == nullptr);
        // An upload's buffer over a part of the pool: never the answer, and its end changes nothing.
        CHECK(!c.add(0x20000, 0x1000, &up));
        CHECK(c.find(0x20800).buffer == &pool && c.find(0x20800).base == 0x10000 && c.find(0x20800).size == 0x40000);
        CHECK(!c.remove(0x20000, &up));
        CHECK(c.find(0x20800).buffer == &pool);
        // One with the same start and length: the pool stays known when that one goes, and the other way round.
        c.add(0x10000, 0x40000, &twin);
        CHECK(!c.remove(0x10000, &twin) && c.find(0x11000).buffer == &pool);
        c.add(0x10000, 0x40000, &twin);
        CHECK(c.remove(0x10000, &pool) && c.find(0x11000).buffer == &twin);
        // A longer one takes over; what was named before is still told of when it goes.
        // ... and the callers are told, for they may keep the shorter one.
        CHECK(c.add(0x10000, 0x80000, &longer));
        CHECK(c.find(0x11000).buffer == &longer);
        CHECK(c.remove(0x10000, &twin));
        CHECK(c.find(0x11000).buffer == &longer);
        CHECK(c.remove(0x10000, &longer) && c.size() == 0 && c.tops() == 0 && c.find(0x11000).buffer == nullptr);
    }
    {
        // Told when it begins inside another and ends behind it, or swallows one that begins later; not when it only touches.
        Buf a{1}, b{2}, d{3}, e{4};
        BufferCover<Buf> c;
        CHECK(!c.add(0x1000, 0x1000, &a) && !c.add(0x2000, 0x1000, &b));
        CHECK(c.add(0x1800, 0x2000, &d) && c.find(0x1900).buffer == &d && c.find(0x1700).buffer == &a);
        CHECK(!c.add(0x8000, 0x1000, &e) && c.find(0x2800).buffer == &d);
    }
    // Many buffers over one another, coming and going.
    std::mt19937 rnd(77);
    for (int round = 0; round < 40; ++round) {
        BufferCover<Buf> c;
        struct Live {
            uint64_t base, size;
            Buf* b;
        };
        std::vector<Live> live;
        std::vector<Buf> store(400);
        std::map<Buf*, bool> named;
        size_t next = 0;
        for (int step = 0; step < 700; ++step) {
            if (next < store.size() && (live.empty() || rnd() % 5 < 3)) {
                const uint64_t base = 0x1000 + (rnd() % 64) * 0x100;
                const uint64_t size = rnd() % 6 == 0 ? 0x1000 + rnd() % 0x3000 : 0x40 + rnd() % 0x400;
                live.push_back({base, size, &store[next++]});
                // What was found before and is found otherwise now must have been told of.
                std::vector<Buf*> was;
                for (uint64_t at = 0xf00; at < 0x9000; at += 0x80) was.push_back(c.find(at).buffer);
                const bool told = c.add(base, size, live.back().b);
                size_t k = 0;
                for (uint64_t at = 0xf00; at < 0x9000; at += 0x80, ++k) {
                    if (was[k] && c.find(at).buffer != was[k]) CHECK(told);
                }
            } else if (!live.empty()) {
                const size_t at = rnd() % live.size();
                const bool told = c.remove(live[at].base, live[at].b);
                CHECK(told || !named[live[at].b]);
                live[at] = live.back();
                live.pop_back();
            }
            CHECK(c.size() == live.size());
            for (int q = 0; q < 12; ++q) {
                const uint64_t addr = 0xf00 + rnd() % 0x8000;
                uint64_t best = addr;
                for (const Live& l : live) {
                    if (l.base <= addr && l.base + l.size > best) best = l.base + l.size;
                }
                const auto f = c.find(addr);
                CHECK((f.buffer != nullptr) == (best > addr));
                if (!f.buffer) continue;
                CHECK(f.base <= addr && f.base + f.size == best);
                bool is_live = false;
                for (const Live& l : live) is_live |= l.b == f.buffer && l.base == f.base && l.size == f.size;
                CHECK(is_live);
                named[f.buffer] = true;
            }
        }
    }
    std::printf("buffer_cover: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
