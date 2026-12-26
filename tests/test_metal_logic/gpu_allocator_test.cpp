// GpuAllocator (runtime/graphics/vulkan/gpu_allocator.cpp) without a GPU: run_gpu_allocator_test.py puts the file beside a
// VkContext and a logger that do nothing. First the book-keeping (no two ranges overlap, alignment, holes are found and
// joined, empty blocks go), then how much free space the blocks keep under the ways games use textures and buffers.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

static int64_t g_now = 1'000'000'000;
static int fake_clock(timespec* ts) {
    ts->tv_sec = g_now / 1'000'000'000;
    ts->tv_nsec = g_now % 1'000'000'000;
    return 0;
}
#define clock_gettime(id, ts) fake_clock(ts)
#define private public
#include "runtime/graphics/vulkan/gpu_allocator.cpp"
#undef private

using namespace machlator::gfx::vk;
using R = std::mt19937_64;

static int g_bad = 0;
#define CHECK(c) \
    do { \
        if (!(c)) { \
            if (++g_bad < 20) std::printf("FAILED line %d: %s\n", __LINE__, #c); \
        } \
    } while (0)

struct Sim {
    VkContext ctx;
    GpuAllocator a{ctx};
    GpuAllocator::Kind kind = GpuAllocator::kOptimal;
    std::map<uint64_t, GpuAllocator::Allocation> live;
    uint64_t next = 1;
    double free_sum = 0, used_sum = 0;
    Sim() { a.running_ = true; }
    ~Sim() { a.running_ = true; }  // the destructor's shutdown() frees the blocks
    uint64_t get(uint64_t size, uint64_t align = 4096) {
        GpuAllocator::Allocation o;
        const uint64_t id = next++;
        if (a.allocate(kind, 0, false, {size, align, ~0u}, o)) live[id] = o;
        return id;
    }
    void put(uint64_t id) {
        if (auto it = live.find(id); it != live.end()) {
            a.release(it->second.handle);
            live.erase(it);
        }
    }
    void step(int64_t ns) {
        g_now += ns;
        a.tick(false);
    }
    void sample() {
        const auto s = a.take_window();
        free_sum += static_cast<double>(s.free_bytes);
        used_sum += static_cast<double>(s.used_bytes);
    }
    // The share of the blocks that is free, over the run; at most `most` per cent.
    void report(const char* name, double most) {
        const double pc = 100 * free_sum / (used_sum + free_sum);
        std::printf("%-20s %.1f %% of the blocks free (at most %.0f)\n", name, pc, most);
        CHECK(pc <= most);
    }
    void check() {
        std::map<std::pair<uint64_t, uint64_t>, uint64_t> at;
        for (auto& [id, o] : live) at[{reinterpret_cast<uint64_t>(o.memory), o.offset}] = o.size;
        uint64_t mem = 0, end = 0, used = 0;
        for (auto& [k, size] : at) {
            CHECK(k.first != mem || k.second >= end);
            mem = k.first;
            end = k.second + size;
            used += size;
        }
        const auto s = a.take_window();
        CHECK(s.used_bytes == used && s.live == live.size());
    }
};

template <class T> T pick(R& r, std::initializer_list<T> l) { return *(l.begin() + r() % l.size()); }
static uint64_t up(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }
// About what a driver asks for `lv` levels of a block-compressed texture from w x h down.
static uint64_t bytes(int w, int h, int block, int lv) {
    uint64_t s = 0;
    for (int i = 0; i < lv; ++i) {
        const int x = (std::max(1, w >> i) + 3) / 4, y = (std::max(1, h >> i) + 3) / 4;
        s += x >= 16 ? up(up(uint64_t(x) * block, 256) * up(y, 16), 4096) : up(uint64_t(x) * block, 64) * y;
    }
    return up(s, 256);
}

static void book_keeping() {
    R r(7);
    {
        Sim s;  // a hole is taken again by what left it, however its offset lies
        std::vector<uint64_t> ids;
        for (int i = 0; i < 100; ++i) ids.push_back(s.get(65536));
        const auto hole = s.live[ids[40]];
        s.put(ids[40]);
        const uint64_t id = s.get(65536);
        CHECK(s.live[id].memory == hole.memory && s.live[id].offset == hole.offset);
        CHECK(s.ctx.made == 1);
    }
    Sim s;
    std::vector<uint64_t> ids;
    for (int i = 0; i < 60000; ++i) {
        if (ids.empty() || (ids.size() < 900 ? r() % 5 != 0 : r() % 2)) {
            const uint64_t align = 256ull << (r() % 9), size = 1 + r() % (r() % 8 ? 200000 : 8 << 20);
            const uint64_t id = s.get(size, align);
            ids.push_back(id);
            const auto& o = s.live[id];
            CHECK(o.handle && o.offset % align == 0 && o.size >= size && o.offset + o.size <= (32u << 20));
        } else {
            const size_t k = r() % ids.size();
            s.put(ids[k]);
            ids[k] = ids.back();
            ids.pop_back();
        }
        if (i % 500 == 0) s.check();
        if (i % 50 == 0) s.step(500'000'000);
    }
    while (!ids.empty()) {
        s.put(ids.back());
        ids.pop_back();
    }
    s.check();
    const auto st = s.a.take_window();
    CHECK(st.largest_free >= (32u << 20) - 256);  // every range joined with its neighbours again
    for (int i = 0; i < 60; ++i) s.step(500'000'000);
    CHECK(s.ctx.now == 0);  // empty blocks go once the pool is out of use
}

// Unreal: textures change their number of levels by a new image in place of the old one; areas change what is wanted.
static void streaming(uint64_t seed) {
    R r(seed);
    Sim s;
    struct Tex {
        int w, h, block, full, skip = -1, want = 0;
        uint64_t id = 0;
        bool in = false;
    };
    std::vector<Tex> all;
    for (int i = 0; i < 7000; ++i) {
        const int w = pick(r, {64, 128, 128, 256, 256, 256, 512, 512, 512, 512, 1024, 1024, 1024, 2048, 2048});
        const int h = r() % 4 ? w : std::max(64, w / 2);
        all.push_back({w, h, r() % 3 ? 16 : 8, 32 - __builtin_clz(static_cast<unsigned>(w))});
    }
    for (int i = 0; i < 90; ++i) s.get(pick(r, {1u << 20, 4u << 20, 5898240u, 1u << 18, 8290304u, 2u << 20}));
    std::vector<std::pair<int64_t, uint64_t>> dead;
    for (int area = 0; area < 14; ++area) {
        for (auto& t : all) t.in = false;
        for (size_t i = 0, n = pick(r, {900, 1800, 2600, 1300}); i < n; ++i) all[r() % all.size()].in = true;
        for (size_t i = 0; i < 300; ++i) all[i].in = true;
        for (auto& t : all) t.want = static_cast<int>(r() % 3);
        for (int tick = 0; tick < 240; ++tick) {
            for (int k = 0; k < 400; ++k) {
                Tex& t = all[r() % all.size()];
                if (!t.in) {
                    if (t.id && r() % 6 == 0) {
                        dead.push_back({g_now + 100'000'000, t.id});
                        t.id = 0;
                        t.skip = -1;
                    }
                    continue;
                }
                const int lo = std::max(0, t.full - 7), want = std::min(t.want, lo);
                if (r() % 200 == 0) t.want = static_cast<int>(r() % 4);
                const int skip = !t.id ? lo : t.skip > want ? t.skip - 1 : t.skip < want ? t.skip + 1 : t.skip;
                if (skip == t.skip) continue;
                if (t.id) dead.push_back({g_now + 100'000'000, t.id});
                t.id = s.get(bytes(std::max(4, t.w >> skip), std::max(4, t.h >> skip), t.block, t.full - skip));
                t.skip = skip;
            }
            std::erase_if(dead, [&](auto& d) { return d.first <= g_now && (s.put(d.second), true); });
            s.step(250'000'000);
            if (tick % 4 == 0) s.sample();
        }
    }
    s.report("streamed textures", 24);  // 28-32 with the order and the search of 0.5.86
}

// No Man's Sky: a long load with nearly half as many textures dropped as made, then next to nothing.
static void long_load(uint64_t seed) {
    R r(seed);
    Sim s;
    std::vector<uint64_t> l;
    const auto one = [&]() -> uint64_t {
        const int x = r() % 100;
        if (x < 27) return bytes(256, 256, 16, 1);
        if (x < 32) return bytes(512, 360, 16, 3);
        if (x < 60) return bytes(128, 128, pick(r, {8, 16}), 8);
        if (x < 72) return bytes(128, x < 66 ? 256 : 512, 16, 8);
        if (x < 82) return bytes(512, 512, 16, 1);
        if (x < 85) return bytes(2048, 1024, 16, 1);
        if (x < 90) return bytes(512, 512, 8, 10);
        if (x < 95) return bytes(1024, 1024, pick(r, {8, 16}), 11);
        return bytes(64, 64, 16, 7);
    };
    for (int sec = 0; sec < 240; ++sec) {
        const int made = sec < 80 ? 420 : sec % 40 == 0 ? 700 : 25, dropped = sec < 80 ? 220 : made;
        for (int i = 0; i < made; ++i) {
            l.push_back(s.get(one()));
            if (i >= dropped) continue;
            const size_t k = r() % 2 ? l.size() - 1 - r() % std::min<size_t>(l.size(), 400) : r() % l.size();
            s.put(l[k]);
            l[k] = l.back();
            l.pop_back();
        }
        s.step(500'000'000);
        s.step(500'000'000);
        s.sample();
    }
    s.report("long load", 7);  // 9-10 with those of 0.5.86
}

static void buffers(uint64_t seed) {
    R r(seed);
    Sim s;
    s.kind = GpuAllocator::kLinear;
    std::vector<std::pair<int, uint64_t>> l;
    for (int f = 0; f < 9000; ++f) {
        for (int i = 0; i < 24; ++i) {
            const int x = r() % 100;
            int life = x < 80 ? 3 : x < 96 ? 300 + r() % 600 : 2000 + r() % 9000;
            if (f / 1500 % 3 == 1) life *= 2;
            const uint64_t b = 256ull << (r() % 12);
            l.push_back({f + life, s.get(std::min<uint64_t>(b + r() % b, 2 << 20), 256)});
        }
        std::erase_if(l, [&](auto& e) { return e.first <= f && (s.put(e.second), true); });
        s.step(16'666'667);
        if (f % 60 == 0) s.sample();
    }
    s.report("buffers", 20);  // 26 with those of 0.5.86
}

// MACHLATOR_KEEP_MEMORY=1 (keep_more_): what is kept, what a trim leaves (nothing), and that without it nothing changes.
static void keep_more() {
    constexpr uint64_t kMiB = 1ull << 20;
    const auto mem = [](uint64_t n) { return reinterpret_cast<VkDeviceMemory>(0x100000 + n); };
    const auto image = [&](Sim& s, uint64_t n, uint64_t mib) { s.a.release_image_memory(mem(n), mib * kMiB, 0, VkContext::kAllocImage); };
    VkDeviceMemory m = nullptr;
    VkDeviceSize b = 0;
    {
        Sim s;
        s.a.kept_.set_cap(kKeptCap, kKeptMost);
        image(s, 1, 20);
        CHECK(!s.a.reuse_image_memory(0, 20 * kMiB, 25 * kMiB, m, b) && s.a.queued_.size() == 1 && s.a.kept_images_.count() == 0);
        s.put(s.get(4 * kMiB));
        for (int i = 0; i < 40; ++i) s.step(500'000'000);
        CHECK(s.ctx.made == 1 && s.ctx.now == 0 && s.a.kept_.count() == 0);  // the empty block went back to the driver
        CHECK(s.a.low_water(*s.a.pools_[GpuAllocator::kOptimal][0][0]) == kLimits[GpuAllocator::kOptimal].low_water);
    }
    Sim s;
    s.a.keep_more_ = true;
    s.a.kept_.set_cap(kMoreCap, kMoreMost);
    s.a.kept_images_.set_cap(kMoreImagesCap, kMoreImagesMost, kMoreImagePiece);
    image(s, 1, 20);
    image(s, 2, 43);
    image(s, 3, 64);  // too large for it
    CHECK(s.a.kept_images_.count() == 2 && s.a.queued_.size() == 1 && s.a.kept_.count() == 0);
    CHECK(!s.a.reuse_image_memory(0, 10 * kMiB, 12 * kMiB, m, b) && !s.a.reuse_image_memory(1, 20 * kMiB, 25 * kMiB, m, b));
    CHECK(s.a.reuse_image_memory(0, 18 * kMiB, 22 * kMiB, m, b) && m == mem(1) && b == 20 * kMiB);
    for (uint64_t i = 0; i < 60; ++i) image(s, 10 + i, 30);
    CHECK(s.a.kept_images_.bytes() <= kMoreImagesMost);
    // An empty block of a pool nobody asks any more stays for the next one, and is counted as given back and made.
    s.put(s.get(4 * kMiB));
    for (int i = 0; i < 40; ++i) s.step(500'000'000);
    const uint64_t made = s.ctx.made;
    CHECK(made != 0 && s.ctx.now == 0 && s.a.kept_.count() == made);
    s.get(4 * kMiB);
    CHECK(s.ctx.made == made && s.ctx.now == kLimits[GpuAllocator::kOptimal].block && s.a.kept_.count() == made - 1);
    // A trim as reserve_main does it: the two stores first, then the empty blocks, whose memory must not go back into them.
    for (auto& [id, r] : s.live) s.a.release(r.handle);
    s.live.clear();
    std::vector<KeptMemory::Piece> gone;
    s.a.kept_.clear(gone);
    s.a.kept_images_.clear(gone);
    s.a.tick(true);
    CHECK(s.ctx.now == 0 && s.a.kept_.count() == 0 && s.a.kept_images_.count() == 0);
}

int main() {
    book_keeping();
    keep_more();
    for (uint64_t seed : {1, 2, 3}) {
        streaming(seed);
        long_load(seed);
        buffers(seed);
    }
    std::printf(g_bad ? "%d checks FAILED\n" : "all passed\n", g_bad);
    return g_bad != 0;
}
