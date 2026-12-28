// Which textures of a placement heap are one image (metal_runtime_heap_twins.hpp), on a PC. Built and run by
// run_metal_logic_test.py.
#include <stdint.h>
#include <stdio.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

#include "../../runtime/graphics/metal/metal_runtime_heap_twins.hpp"

using namespace machlator::gfx::metal;

static int g_bad = 0;
#define CHECK(c)                                          \
    do {                                                  \
        if (!(c)) {                                       \
            printf("FAILED line %d: %s\n", __LINE__, #c); \
            ++g_bad;                                      \
        }                                                 \
    } while (0)

// RGBA8Unorm 70 and RGBA8Unorm_sRGB 71, as the runtime's formats_view_compatible has them.
static bool pair(uint64_t a, uint64_t b) { return (a == 70 && b == 71) || (a == 71 && b == 70); }

static void rule() {
    PlacedTexture t;
    t.format = 115;
    t.usage = 5;
    t.options = 0x20;
    t.w = 960;
    t.h = 540;
    t.mips = 10;
    CHECK(same_placed_texture(t, t, pair));
    auto other = [&](auto change) {
        PlacedTexture o = t;
        change(o);
        return same_placed_texture(t, o, pair);
    };
    CHECK(!other([](PlacedTexture& o) { o.type = 3; }));
    CHECK(!other([](PlacedTexture& o) { o.w = 961; }));
    CHECK(!other([](PlacedTexture& o) { o.h = 270; }));
    CHECK(!other([](PlacedTexture& o) { o.d = 2; }));
    CHECK(!other([](PlacedTexture& o) { o.mips = 1; }));
    CHECK(!other([](PlacedTexture& o) { o.layers = 6; }));
    CHECK(!other([](PlacedTexture& o) { o.samples = 4; }));
    CHECK(!other([](PlacedTexture& o) { o.swizzle = 1; }));
    CHECK(!other([](PlacedTexture& o) { o.format = 92; }));
    CHECK(!other([](PlacedTexture& o) { o.options = 0; }));         // another storage mode
    CHECK(other([](PlacedTexture& o) { o.options = 0x120; }));      // hazard tracking lays nothing out
    CHECK(other([](PlacedTexture& o) { o.usage = 1; }));            // only read: the live one is made for that too
    CHECK(!other([](PlacedTexture& o) { o.usage = 7; }));           // written by shaders: the live one has no such view
    CHECK(!other([](PlacedTexture& o) { o.usage = 0; }));           // every use
    PlacedTexture any = t;
    any.usage = 0;
    CHECK(!same_placed_texture(any, t, pair) && same_placed_texture(any, any, pair));
    PlacedTexture a = t, b = t;
    a.format = 70;
    b.format = 71;
    CHECK(same_placed_texture(a, b, pair) && same_placed_texture(b, a, pair));
}

struct Tex {
    int id = 0;
};

static void list() {
    HeapTwins<Tex> l;
    PlacedTexture rt;
    rt.format = 115;
    rt.usage = 5;
    const auto like = [&](const PlacedTexture& w) {
        return [w](Tex*, const PlacedTexture& live) { return same_placed_texture(live, w, pair); };
    };
    int h1 = 0, h2 = 0;
    Tex a{1}, b{2}, c{3};
    CHECK(!l.find(&h1, 0, like(rt)));
    l.add(&h1, 0x1000, &a, rt);
    CHECK(l.find(&h1, 0x1000, like(rt)) == &a);
    CHECK(!l.find(&h1, 0x2000, like(rt)));  // another place
    CHECK(!l.find(&h2, 0x1000, like(rt)));  // another heap
    PlacedTexture depth = rt;
    depth.format = 252;
    l.add(&h1, 0x1000, &b, depth);  // another kind of texture over it
    CHECK(l.find(&h1, 0x1000, like(rt)) == &a && l.find(&h1, 0x1000, like(depth)) == &b);
    PlacedTexture written = rt;
    written.usage = 7;
    CHECK(!l.find(&h1, 0x1000, like(written)));
    l.add(&h1, 0x1000, &c, written);  // so it has an image of its own; whoever comes after them gets the newest
    CHECK(l.find(&h1, 0x1000, like(written)) == &c && l.find(&h1, 0x1000, like(rt)) == &c);
    // One whose last reference is gone is not taken, the one before it is.
    CHECK(l.find(&h1, 0x1000, [&](Tex* t, const PlacedTexture& w) { return t != &c && same_placed_texture(w, rt, pair); }) == &a);
    CHECK(l.size() == 3);
    l.gone(&h1, 0x1000, &c);
    l.gone(&h1, 0x1000, &c);
    l.gone(&h1, 0x9000, &a);
    CHECK(l.size() == 2 && l.find(&h1, 0x1000, like(rt)) == &a);
    l.heap_gone(&h1);
    CHECK(l.size() == 0);
    l.gone(&h1, 0x1000, &a);  // after its heap
    l.add(&h1, 0x1000, &c, rt);  // a new heap at the old one's address
    l.gone(&h1, 0x1000, &a);
    CHECK(l.find(&h1, 0x1000, like(rt)) == &c);
}

// As the runtime uses it: a texture's last release takes it off the list under the lock before its memory goes, and a
// reference is only taken of one that still has some.
struct Counted {
    std::atomic<int> refs{1};
    uint64_t off = 0;
    std::atomic<uint32_t> alive{0x600DF00D};
    bool try_retain() {
        int n = refs.load(std::memory_order_relaxed);
        while (n > 0) {
            if (refs.compare_exchange_weak(n, n + 1, std::memory_order_acq_rel, std::memory_order_relaxed)) return true;
        }
        return false;
    }
};

static void threads() {
    std::mutex mtx;
    HeapTwins<Counted> l;
    int heap = 0;
    std::atomic<uint64_t> shared{0}, bad{0};
    const auto release = [&](Counted* t) {
        if (t->refs.fetch_sub(1, std::memory_order_acq_rel) != 1) return;
        {
            std::lock_guard lock(mtx);
            l.gone(&heap, t->off, t);
        }
        t->alive.store(0, std::memory_order_relaxed);
        delete t;
    };
    std::vector<std::thread> all;
    for (int n = 0; n < 4; ++n) {
        all.emplace_back([&, n] {
            std::mt19937 rnd(static_cast<uint32_t>(n) + 1);
            std::vector<Counted*> mine;
            for (int i = 0; i < 20000; ++i) {
                const uint64_t off = (rnd() % 4) * 0x1000;
                PlacedTexture w;
                w.format = 70 + rnd() % 2;
                Counted* t = nullptr;
                {
                    std::lock_guard lock(mtx);
                    t = l.find(&heap, off, [&](Counted* c, const PlacedTexture& live) {
                        return same_placed_texture(live, w, pair) && c->try_retain();
                    });
                }
                if (t) {
                    shared.fetch_add(1, std::memory_order_relaxed);
                    if (t->alive.load(std::memory_order_relaxed) != 0x600DF00D || t->off != off) bad.fetch_add(1);
                } else {
                    t = new Counted;
                    t->off = off;
                    std::lock_guard lock(mtx);
                    l.add(&heap, off, t, w);
                }
                mine.push_back(t);
                if (mine.size() > 3) {
                    const size_t k = rnd() % mine.size();
                    release(mine[k]);
                    mine.erase(mine.begin() + static_cast<std::ptrdiff_t>(k));
                }
            }
            for (Counted* t : mine) release(t);
        });
    }
    for (auto& t : all) t.join();
    CHECK(bad.load() == 0 && shared.load() > 1000 && l.size() == 0);
}

int main() {
    rule();
    list();
    threads();
    printf(g_bad ? "heap_twins: %d FAILED\n" : "heap_twins: ok\n", g_bad);
    return g_bad ? 1 : 0;
}
