// Mesh draws as compute work: which passes get a place for it, how large its buffer is (metal_runtime_mesh_fallback.hpp).
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <utility>
#include <vector>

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

constexpr uint64_t kMiB = MeshArenaPlan::kMiB;

static void sizes() {
    uint64_t present = 1;
    MeshArenaPlan p;
    EXPECT(p.make(100, present) == MeshArenaPlan::kLeast && p.good(MeshArenaPlan::kLeast, 100));
    p.came_back(MeshArenaPlan::kLeast, 100000, false, present);
    EXPECT(p.good(MeshArenaPlan::kLeast, 100));
    // Too small: the next one has room for what was asked for, and for more.
    p.came_back(MeshArenaPlan::kLeast, 40 * kMiB, true, present);
    EXPECT(!p.good(MeshArenaPlan::kLeast, 100) && p.make(100, present) == 64 * kMiB && p.good(64 * kMiB, 100));
    // A little too small: the next size at least, what was not started did not ask.
    p.came_back(64 * kMiB, 49 * kMiB, true, present);
    EXPECT(p.make(100, present) == 96 * kMiB);
    // An old one that comes back late changes nothing.
    p.came_back(8 * kMiB, 9 * kMiB, true, present);
    EXPECT(p.good(96 * kMiB, 100));
    // What fitted once fits the next time too, with the quarter that is kept for indices.
    for (uint64_t asked = 1000; asked < MeshArenaPlan::kMost / 3 * 2; asked += asked / 7) {
        MeshArenaHead h;
        h.holds(static_cast<uint32_t>((MeshArenaPlan::room_for(asked) - kMeshArenaSpare) / 16));
        EXPECT(uint64_t{h.end} * 16 >= asked && h.last - h.end >= h.last / 4);
    }
    // Never more than indices reach.
    p.came_back(96 * kMiB, 1000 * kMiB, true, present);
    EXPECT(p.make(100, present) == MeshArenaPlan::kMost && MeshArenaPlan::kMost / 16 < (1u << 24) - 1);
    p.came_back(MeshArenaPlan::kMost, 1000 * kMiB, true, present);
    EXPECT(p.good(MeshArenaPlan::kMost, 200 * kMiB));  // there is none larger: this one has to do
    // Smaller again, but only after a whole window that needed less: by pictures, not by passes.
    for (uint32_t i = 0; i < 5000; ++i) p.came_back(MeshArenaPlan::kMost, 20 * kMiB, false, present);
    EXPECT(p.good(MeshArenaPlan::kMost, 100));
    for (uint32_t i = 0; i < 2 * MeshArenaPlan::kWindow; ++i) p.came_back(MeshArenaPlan::kMost, 20 * kMiB, false, ++present);
    EXPECT(p.make(100, present) == 32 * kMiB);
    // One large pass among many small ones keeps the size.
    for (uint32_t i = 0; i < 4 * MeshArenaPlan::kWindow; ++i) p.came_back(p.next(), i % 10 ? 1 * kMiB : 40 * kMiB, false, ++present);
    EXPECT(p.next() == 64 * kMiB);
}

// The CPU's part: the tables of the draws.
static void tables() {
    MeshArenaPlan p;
    // Draws with large tables come for the first time: much more is on the way.
    EXPECT(!p.good(MeshArenaPlan::kLeast, 16 * kMiB) && p.make(16 * kMiB, 1) == 96 * kMiB && p.good(96 * kMiB, 16 * kMiB) && p.good(96 * kMiB, 100));
    // They always get room for themselves, up to the most there is.
    for (uint64_t b = 1000; b < MeshArenaPlan::kMost / 2; b += b / 3) {
        MeshArenaPlan q;
        const uint64_t size = q.make(b, 1);
        EXPECT(size >= b + b / 2 && q.good(size, b));
    }
    // A pass that turned out to need little: smaller, and then it stays so.
    uint64_t present = 1;
    uint32_t made = 0;
    uint64_t has = 96 * kMiB;
    for (uint32_t i = 0; i < 8 * MeshArenaPlan::kWindow; ++i) {
        if (!p.good(has, 16 * kMiB)) has = p.make(16 * kMiB, present), ++made;
        p.came_back(has, 17 * kMiB, false, ++present);
    }
    EXPECT(made == 1 && has == 32 * kMiB);
    // No memory for it: what there is has to do, and nobody asks again in every pass.
    MeshArenaPlan r;
    EXPECT(r.make(16 * kMiB, 10) == 96 * kMiB);
    r.refused(96 * kMiB, 10);
    EXPECT(r.make(16 * kMiB, 11) == 64 * kMiB && r.good(64 * kMiB, 16 * kMiB));
    r.came_back(64 * kMiB, 80 * kMiB, true, 12);
    EXPECT(r.good(64 * kMiB, 16 * kMiB) && r.make(60 * kMiB, 13) == 64 * kMiB);
    r.refused(8 * kMiB, 13);
    EXPECT(r.make(100, 14) == 0 && !r.good(8 * kMiB, 100));
    EXPECT(r.make(100, 13 + MeshArenaPlan::kWindow) == MeshArenaPlan::kLeast);
}

// Assassin's Creed Shadows on an Adreno 830 without mesh shaders, as in a player's log of 2026-12-27: two command buffers a picture
// with such draws, four on the way; the ground's need grows slowly. With arenas of their own they had 2.1 GiB after 50 s.
static void creeping() {
    MeshArenaPlan p;
    struct Out {
        size_t arena;
        uint64_t asked;
    };
    std::vector<uint64_t> size;    // of every arena made
    std::vector<uint32_t> users;   // command buffers on the way with it
    std::deque<Out> out;
    uint64_t most = 0;
    uint32_t missing = 0;
    for (uint64_t f = 1; f < 3000; ++f) {
        const uint64_t ground = (64 + std::min<uint64_t>(f, 1100) * 21 / 1100) * kMiB;
        for (const auto& [tables, asked] : {std::pair{16 * kMiB, ground}, std::pair{kMiB / 2, 53 * kMiB}}) {
            if (size.empty() || !p.good(size.back(), tables)) {
                size.push_back(p.make(tables, f));
                users.push_back(0);
            }
            ++users.back();
            out.push_back({size.size() - 1, asked});
            missing += asked > size.back() / 4 * 3;
        }
        uint64_t there = 0;
        for (size_t i = 0; i < size.size(); ++i) there += users[i] || i + 1 == size.size() ? size[i] : 0;
        most = std::max(most, there);
        while (out.size() > 4) {
            const Out o = out.front();
            out.pop_front();
            --users[o.arena];
            p.came_back(size[o.arena], o.asked, o.asked > size[o.arena] / 4 * 3, f);
        }
    }
    std::printf("creeping: %zu arenas made, the last %llu MiB, at most %llu MiB at a time, %u passes with something missing\n", size.size(),
                static_cast<unsigned long long>(size.back() / kMiB), static_cast<unsigned long long>(most / kMiB), missing);
    EXPECT(size.size() <= 3 && size.back() == 128 * kMiB && most <= 224 * kMiB && missing == 0);
}

int main() {
    passes();
    sizes();
    tables();
    creeping();
    std::puts("mesh_fallback: ok");
    return 0;
}
