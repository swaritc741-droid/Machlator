// Which waiting texture uploads a new one makes needless (metal_runtime_queued_uploads.hpp), on a PC. Built and run by
// run_metal_logic_test.py.
#include <stdint.h>
#include <stdio.h>

#include <map>
#include <random>
#include <set>
#include <tuple>
#include <vector>

#include "../../runtime/graphics/metal/metal_runtime_queued_uploads.hpp"
#include "../../runtime/graphics/metal/metal_runtime_staging_pool.hpp"

using machlator::gfx::metal::StagingPool;
namespace qu = machlator::gfx::metal::queued_uploads;

static int g_bad = 0;
#define CHECK(c)                                          \
    do {                                                  \
        if (!(c)) {                                       \
            printf("FAILED line %d: %s\n", __LINE__, #c); \
            ++g_bad;                                      \
        }                                                 \
    } while (0)

// The parts of VkBufferImageCopy that count.
struct Region {
    struct { uint32_t aspectMask, mipLevel, baseArrayLayer, layerCount; } imageSubresource{1, 0, 0, 1};
    struct { int32_t x, y, z; } imageOffset{0, 0, 0};
    struct { uint32_t width, height, depth; } imageExtent{1, 1, 1};
};
static Region box(int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t mip = 0, uint32_t layer = 0, uint32_t aspect = 1) {
    Region r;
    r.imageSubresource = {aspect, mip, layer, 1};
    r.imageOffset = {x, y, 0};
    r.imageExtent = {w, h, 1};
    return r;
}

struct Buf {
    int id = 0;
    uint64_t size = 0;
};
using Texel = std::tuple<int, uint32_t, uint32_t, int, int, int>;  // image, aspect bit, mip, x, y, layer
using Picture = std::map<Texel, int>;

static void write(Picture& p, int image, const Region& r, int value) {
    for (uint32_t bit = 1; bit <= 4; bit <<= 1) {
        if (!(r.imageSubresource.aspectMask & bit)) continue;
        for (uint32_t x = 0; x < r.imageExtent.width; ++x) {
            for (uint32_t y = 0; y < r.imageExtent.height; ++y) {
                p[{image, bit, r.imageSubresource.mipLevel, r.imageOffset.x + static_cast<int>(x),
                   r.imageOffset.y + static_cast<int>(y), static_cast<int>(r.imageSubresource.baseArrayLayer)}] = value;
            }
        }
    }
}

// The runtime's side: init_image_upload_locked, record_init_images_locked, flush_init_locked and the staging pool.
struct Runtime {
    static constexpr uint64_t M = 1024 * 1024;
    struct Copy {
        int src = 0;  // buffer id, 0 = dropped
        int image = 0;
        Region region;
        bool sole = false;
    };
    StagingPool<Buf> pool{64 * 1024, 16 * M, 64 * M};
    std::vector<Copy> copies;
    std::map<int, std::vector<uint32_t>> queued;
    std::vector<Buf> staging;                 // of the open batch
    std::vector<std::vector<Buf>> inflight;   // of submitted ones
    std::map<int, int> contents;              // buffer id -> what the CPU wrote into it last
    std::vector<std::vector<Copy>> runs;      // recorded, one entry between two barriers
    std::set<int> in_use;
    Picture gpu;
    int next = 0, made = 0, gpu_copies = 0;

    Buf acquire(uint64_t need) {
        Buf b;
        if (!pool.take(need, b)) {
            uint64_t size = 64 * 1024;
            while (size < need) size <<= 1;
            b = {++next, size};
            ++made;
        }
        CHECK(in_use.insert(b.id).second);  // never handed out twice
        return b;
    }
    void recycle(const Buf& b) {
        CHECK(in_use.erase(b.id) == 1);
        std::vector<Buf> gone;
        pool.put(b, 0, gone);
    }
    void record() {
        runs.emplace_back();
        for (const Copy& c : copies) {
            if (c.src) runs.back().push_back(c);
        }
        copies.clear();
        queued.clear();
    }
    void upload(int image, const Region& r, int value, uint64_t bytes, bool sole = true) {
        const Buf b = acquire(bytes);
        contents[b.id] = value;
        std::vector<Buf> done;
        std::vector<uint32_t> covered;
        if (!qu::replace(queued[image], copies, r, covered)) {
            CHECK(covered.empty());
            record();
        }
        for (uint32_t ci : covered) {
            for (size_t i = copies[ci].sole ? staging.size() : 0; i-- > 0;) {
                if (staging[i].id != copies[ci].src) continue;
                done.push_back(staging[i]);
                staging[i] = staging.back();
                staging.pop_back();
                break;
            }
            copies[ci].src = 0;
        }
        queued[image].push_back(static_cast<uint32_t>(copies.size()));
        copies.push_back({b.id, image, r, sole});
        staging.push_back(b);
        for (const Buf& d : done) recycle(d);
    }
    // A commit: the GPU runs what was recorded. Copies between two barriers may run in any order: backwards here.
    void commit() {
        record();
        for (const auto& run : runs) {
            for (size_t i = run.size(); i-- > 0;) {
                CHECK(in_use.count(run[i].src) == 1);  // its buffer was not given to anyone else
                write(gpu, run[i].image, run[i].region, contents[run[i].src]);
                ++gpu_copies;
            }
        }
        runs.clear();
        inflight.push_back(std::move(staging));
        staging.clear();
    }
    void finish_oldest() {
        if (inflight.empty()) return;
        for (const Buf& b : inflight.front()) recycle(b);
        inflight.erase(inflight.begin());
    }
};

static void regions() {
    const Region all = box(0, 0, 64, 64), part = box(8, 8, 8, 8), edge = box(60, 0, 8, 8);
    CHECK(qu::covers(all, all) && qu::covers(all, part) && !qu::covers(part, all));
    CHECK(qu::overlaps(all, edge) && !qu::covers(all, edge));
    CHECK(!qu::overlaps(part, box(16, 8, 8, 8)));  // side by side
    CHECK(!qu::overlaps(all, box(0, 0, 64, 64, 1)) && !qu::covers(all, box(0, 0, 64, 64, 1)));  // another level
    CHECK(!qu::overlaps(all, box(0, 0, 64, 64, 0, 1)) && !qu::covers(all, box(0, 0, 64, 64, 0, 1)));  // another layer
    CHECK(!qu::covers(box(0, 0, 8, 8, 0, 0, 2), box(0, 0, 8, 8, 0, 0, 4)));  // depth over stencil
    CHECK(qu::covers(box(0, 0, 8, 8, 0, 0, 6), box(0, 0, 8, 8, 0, 0, 4)));
    Region deep = all, slice = all;
    deep.imageExtent.depth = 4;
    slice.imageOffset.z = 3;
    CHECK(qu::covers(deep, slice) && !qu::covers(slice, deep));
    slice.imageOffset.z = 4;
    CHECK(!qu::overlaps(deep, slice));
    Region layers = all, last = box(0, 0, 64, 64, 0, 5);
    layers.imageSubresource.layerCount = 6;
    CHECK(qu::covers(layers, last) && !qu::covers(last, layers));
}

// The scoreboard of NBA 2K26 Arcade Edition: 18 times the whole 16 MiB picture, then a commit, every second.
static void scoreboard() {
    Runtime rt;
    Picture want;
    const Region all = box(0, 0, 4, 4);
    int value = 0;
    for (int second = 0; second < 60; ++second) {
        for (int i = 0; i < 18; ++i) rt.upload(1, all, ++value, 16 * Runtime::M);
        write(want, 1, all, value);
        rt.commit();
        CHECK(rt.gpu == want);
        if (second > 1) rt.finish_oldest();  // the GPU is two frames behind
    }
    printf("scoreboard: %d uploads, %d buffers made, %d copies on the GPU\n", value, rt.made, rt.gpu_copies);
    CHECK(rt.gpu_copies == 60);
    CHECK(rt.made <= 5);
}

// A buffer a recorded shader also uses (blocks decoded on the GPU) stays with its batch.
static void shared_buffer() {
    Runtime rt;
    const Region all = box(0, 0, 4, 4);
    rt.upload(1, all, 1, 1000, false);
    rt.upload(1, all, 2, 1000, false);
    CHECK(rt.staging.size() == 2);
    rt.commit();
    CHECK(rt.gpu_copies == 1);
    rt.finish_oldest();
    CHECK(rt.in_use.empty());
}

// Any order of uploads and commits ends with the picture that one upload after the other gives.
static void any_order() {
    std::mt19937 rng(26);
    const auto pick = [&](int n) { return static_cast<int>(rng() % static_cast<unsigned>(n)); };
    int uploads = 0, copies = 0;
    for (int round = 0; round < 400; ++round) {
        Runtime rt;
        Picture want;
        for (int step = 0; step < 120; ++step) {
            if (pick(9) == 0) {
                rt.commit();
                CHECK(rt.gpu == want);
                if (pick(2)) rt.finish_oldest();
                continue;
            }
            Region r = box(0, 0, 8, 8, static_cast<uint32_t>(pick(2)), static_cast<uint32_t>(pick(2)));
            if (pick(3)) {
                r.imageOffset = {pick(6), pick(6), 0};
                r.imageExtent = {static_cast<uint32_t>(1 + pick(8 - r.imageOffset.x)), static_cast<uint32_t>(1 + pick(8 - r.imageOffset.y)), 1};
            }
            const int image = pick(3);
            if (image == 2) r.imageSubresource.aspectMask = pick(2) ? 2 : 4;
            write(want, image, r, ++uploads);
            rt.upload(image, r, uploads, 1000u << pick(6), pick(5) != 0);
        }
        rt.commit();
        CHECK(rt.gpu == want);
        while (!rt.inflight.empty()) rt.finish_oldest();
        CHECK(rt.in_use.empty());  // every buffer came back
        copies += rt.gpu_copies;
        if (g_bad) return;
    }
    printf("any order: %d uploads, %d copies on the GPU\n", uploads, copies);
    CHECK(copies < uploads);
}

int main() {
    regions();
    scoreboard();
    shared_buffer();
    any_order();
    printf("queued uploads: %s\n", g_bad ? "FAILED" : "ok");
    return g_bad ? 1 : 0;
}
