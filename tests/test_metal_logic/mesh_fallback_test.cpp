// Mesh draws as compute work: which passes get a place for it, how large its buffer is (metal_runtime_mesh_fallback.hpp).
#include <cstdio>
#include <cstdlib>

#include "graphics/metal/metal_runtime_mesh_compute.hpp"
#include "graphics/metal/metal_runtime_mesh_fallback.hpp"

using namespace machlator::gfx::metal;

#define EXPECT(x)                                                       \
    do {                                                                \
        if (!(x)) {                                                     \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);    \
            std::exit(1);                                               \
        }                                                               \
    } while (0)

static void passes() {
    MeshPassHistory h;
    constexpr uint64_t kGround = 1, kShadow = 2, kUi = 3;       // attachments
    constexpr uint64_t kGbuffer = 100, kDepth = 101, kFlat = 102;  // what they look like
    EXPECT(!h.expected(kGround, kGbuffer));  // the first one is found out at its draw
    h.ended(kGround, kGbuffer, true);
    EXPECT(h.expected(kGround, kGbuffer));
    // The next frame draws into another set of targets of the same kind.
    EXPECT(h.expected(kGround + 50, kGbuffer));
    EXPECT(!h.expected(kUi, kFlat));

    // One of several passes that look alike has mesh draws: those known to have none get no place.
    h.ended(kShadow, kDepth, true);
    h.ended(kShadow + 50, kDepth, false);
    EXPECT(h.expected(kShadow, kDepth));
    EXPECT(!h.expected(kShadow + 50, kDepth));

    // Nothing for a while (the ground is behind a wall), and it is still known; much longer, and it is not.
    for (uint32_t i = 0; i < MeshPassHistory::kQuiet - 1; ++i) h.ended(kGround, kGbuffer, false);
    EXPECT(h.expected(kGround, kGbuffer));
    h.ended(kGround, kGbuffer, false);
    EXPECT(!h.expected(kGround, kGbuffer));
    EXPECT(!h.expected(kGround + 200, kGbuffer));  // the kind went before it
    h.ended(kGround, kGbuffer, true);
    EXPECT(h.expected(kGround, kGbuffer) && h.expected(kGround + 200, kGbuffer));

    // A pass that never had one does not become one by being counted.
    MeshPassHistory never;
    for (uint32_t i = 0; i < 100; ++i) never.ended(kUi, kFlat, false);
    EXPECT(!never.expected(kUi, kFlat));

    // Targets made anew in every frame: no more of them are remembered than kMost, and the kind stays known.
    for (uint64_t i = 0; i < 3 * MeshPassHistory::kMost; ++i) h.ended(1000 + i, kGbuffer, true);
    EXPECT(h.expected(77, kGbuffer));
}

static void sizes() {
    constexpr uint64_t kMiB = 1 << 20;
    MeshArenaSize s;
    EXPECT(s.next() == MeshArenaSize::kLeast && s.fits(MeshArenaSize::kLeast));
    s.came_back(s.next(), 100000, false);
    EXPECT(s.next() == MeshArenaSize::kLeast);
    // Too small: the next one has room for what was asked for, and for more.
    s.came_back(s.next(), 40 * kMiB, true);
    EXPECT(s.next() == 60 * kMiB);
    EXPECT(!s.fits(MeshArenaSize::kLeast) && s.fits(60 * kMiB) && s.fits(100 * kMiB) && !s.fits(200 * kMiB));
    // A little too small: at least twice as large, what was not started did not ask.
    MeshArenaSize t;
    t.came_back(32 * kMiB, 25 * kMiB, true);
    EXPECT(t.next() == 64 * kMiB);
    // What fitted once fits the next time too, with the quarter that is kept for indices.
    for (uint64_t asked = 1000; asked < MeshArenaSize::kMost / 3 * 2; asked += asked / 7) {
        MeshArenaSize k;
        k.came_back(k.next(), asked, asked > k.next() / 4 * 3);
        MeshArenaHead h;
        h.holds(static_cast<uint32_t>((k.next() - kMeshArenaSpare) / 16));
        EXPECT(uint64_t{h.end} * 16 >= asked && h.last - h.end >= h.last / 4);
    }
    // Never more than indices reach.
    t.came_back(t.next(), 1000 * kMiB, true);
    EXPECT(t.next() == MeshArenaSize::kMost && t.fits(MeshArenaSize::kMost));
    EXPECT(MeshArenaSize::kMost / 16 < (1u << 24) - 1);
    // Smaller again, but only after a whole window that needed less.
    for (uint32_t i = 0; i < 2 * MeshArenaSize::kWindow; ++i) t.came_back(MeshArenaSize::kMost, 20 * kMiB, false);
    EXPECT(t.next() == 32 * kMiB);
    // One large command buffer a frame among many small ones keeps the size.
    for (uint32_t i = 0; i < 4 * MeshArenaSize::kWindow; ++i) t.came_back(t.next(), i % 10 ? 1 * kMiB : 40 * kMiB, false);
    EXPECT(t.next() >= 60 * kMiB);
}

// Draws with large tables and draws with small ones do not make each other's arenas large.
static void sizes_by_draw() {
    constexpr uint64_t kMiB = 1 << 20;
    MeshArenaSizes s;
    EXPECT(MeshArenaSizes::kind_of(100) == 0 && MeshArenaSizes::kind_of(3 * kMiB) == 1 && MeshArenaSizes::kind_of(16 * kMiB) == 2);
    EXPECT(s.for_draw(100) == MeshArenaSize::kLeast && s.for_draw(16 * kMiB) == 32 * kMiB);
    s[2].came_back(32 * kMiB, 45 * kMiB, true);
    s[1].came_back(8 * kMiB, 10 * kMiB, true);
    EXPECT(s.for_draw(16 * kMiB) == 68 * kMiB && s.for_draw(3 * kMiB) == 16 * kMiB && s.for_draw(100) == MeshArenaSize::kLeast);
    EXPECT(s.fits(68 * kMiB) && s.fits(16 * kMiB) && s.fits(MeshArenaSize::kLeast) && !s.fits(200 * kMiB));
    // A draw always gets room for its own tables, up to the most there is.
    for (uint64_t b = 1000; b < MeshArenaSize::kMost; b += b / 3) EXPECT(s.for_draw(b) >= b && s.for_draw(b) <= MeshArenaSize::kMost);
}

int main() {
    passes();
    sizes();
    sizes_by_draw();
    std::puts("mesh_fallback: ok");
    return 0;
}
