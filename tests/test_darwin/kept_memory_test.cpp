// KeptMemory (runtime/graphics/vulkan/kept_memory.hpp): the memory of released buffers kept for the next ones.
#include <cstdio>
#include <random>
#include <set>

#include "../../runtime/graphics/vulkan/kept_memory.hpp"

using machlator::gfx::vk::KeptMemory;
static int g_bad = 0, g_n = 0;
static void check(bool ok, const char* what) {
    ++g_n;
    if (!ok) {
        ++g_bad;
        std::printf("FAIL %s\n", what);
    }
}
constexpr uint64_t kMiB = 1ULL << 20;
static bool take(KeptMemory& k, uint32_t type, uint64_t need, KeptMemory::Piece& p) {
    return k.take(type, need, need + need / 4, p);
}

// Frames of Unity's tessellation: 20 buffers of 2.25-3.5 MiB each, released when the GPU is done with the frame, three
// frames later. `bursts`: the GPU finishes late and then several frames at once, as at 99 % load. Returns the share of
// the buffers after the first frames that had to ask the kernel.
static double tessellation(uint64_t cap, uint64_t most, bool bursts) {
    KeptMemory k;
    k.set_cap(cap, most);
    std::mt19937 rng(7);
    std::uniform_int_distribution<int> size(36, 56);  // x 64 KiB
    std::uniform_int_distribution<int> late(0, 2);
    std::vector<std::vector<KeptMemory::Piece>> frames;
    std::set<uint64_t> live, all;
    uint64_t next = 1, made = 0, asked = 0, made_late = 0, peak = 0;
    bool twice = false, small = false;
    for (int f = 0; f < 1200; ++f) {
        const int64_t now = f * 17'000'000LL;
        std::vector<KeptMemory::Piece> cur, gone;
        for (int i = 0; i < 20; ++i) {
            const uint64_t need = static_cast<uint64_t>(size(rng)) << 16;
            KeptMemory::Piece p;
            ++asked;
            if (!k.take(0, need, need + need / 2, p)) {
                p = {next++, need, 0, 0};
                all.insert(p.mem);
                ++made;
                if (f >= 60) ++made_late;
            }
            small |= p.bytes < need || p.bytes > need + need / 2;
            twice |= !live.insert(p.mem).second;
            cur.push_back(p);
        }
        frames.push_back(cur);
        size_t left = 3;
        if (bursts) left = frames.size() >= 5 ? 1 + static_cast<size_t>(late(rng)) : 5;
        while (frames.size() > left) {
            for (KeptMemory::Piece p : frames.front()) {
                live.erase(p.mem);
                p.since_ns = now;
                k.keep(p, gone);
            }
            frames.erase(frames.begin());
        }
        // As in GpuAllocator: the thread that frees calls it every half second and whenever something was given away.
        if (f % 30 == 0 || !gone.empty()) k.expire(now - 1'500'000'000LL, gone);
        for (const auto& g : gone) {
            twice |= live.count(g.mem) != 0;
            all.erase(g.mem);
        }
        peak = std::max(peak, k.bytes());
    }
    std::printf("tessellation frames, cap %3.0f MiB (up to %3.0f), %s: %llu buffers, %llu allocations, %.1f %% of the later ones; kept at "
                "most %.0f MiB\n", cap / double(kMiB), std::max(cap, most) / double(kMiB), bursts ? "frames finished in bursts" : "one frame at a time     ",
                (unsigned long long)asked, (unsigned long long)made, 100.0 * made_late / asked, peak / double(kMiB));
    check(!twice, "no piece is handed out twice");
    check(!small, "every piece holds the request and is not far larger");
    check(all.size() == k.count() + live.size(), "no piece is lost");
    check(peak <= k.cap(), "the cap holds");
    return double(made_late) / asked;
}

int main() {
    {
        KeptMemory k;
        k.set_cap(64 * kMiB);
        std::vector<KeptMemory::Piece> gone;
        KeptMemory::Piece p;
        check(!take(k, 0, kMiB, p), "nothing kept");
        k.keep({1, 3 * kMiB, 0, 100}, gone);
        k.keep({2, 4 * kMiB, 0, 200}, gone);
        k.keep({3, 3 * kMiB, 1, 300}, gone);
        check(gone.empty() && k.count() == 3 && k.bytes() == 10 * kMiB, "three kept");
        check(!take(k, 0, 5 * kMiB, p), "none large enough");
        check(!take(k, 0, 2 * kMiB, p), "a piece half as large again is too large");
        check(!take(k, 2, 3 * kMiB, p), "another memory type has none");
        check(take(k, 0, 3 * kMiB - 5, p) && p.mem == 1, "the smallest that fits");
        check(take(k, 0, 3 * kMiB + 400000, p) && p.mem == 2, "a quarter larger is fine");
        check(take(k, 1, 3 * kMiB, p) && p.mem == 3 && k.bytes() == 0 && k.count() == 0, "its own type");
    }
    {  // A largest piece of its own, whatever the cap is.
        KeptMemory k;
        k.set_cap(192 * kMiB, 448 * kMiB, 48 * kMiB);
        std::vector<KeptMemory::Piece> gone;
        k.keep({1, 48 * kMiB, 0, 1}, gone);
        check(gone.empty() && k.count() == 1, "a piece of the size given is kept");
        k.keep({2, 48 * kMiB + 1, 0, 2}, gone);
        check(gone.size() == 1 && gone[0].mem == 2, "a larger one is not");
    }
    {
        KeptMemory k;
        k.set_cap(16 * kMiB);
        std::vector<KeptMemory::Piece> gone;
        KeptMemory::Piece p;
        k.keep({9, 5 * kMiB, 0, 1}, gone);
        check(gone.size() == 1 && gone[0].mem == 9 && k.bytes() == 0, "larger than a quarter of the cap: not kept");
        gone.clear();
        for (uint64_t i = 1; i <= 4; ++i) k.keep({i, 4 * kMiB, 0, static_cast<int64_t>(i)}, gone);
        check(gone.empty() && k.bytes() == 16 * kMiB, "up to the cap");
        k.keep({5, 3 * kMiB, 0, 5}, gone);
        check(gone.size() == 1 && gone[0].mem == 1 && k.bytes() == 15 * kMiB, "over it the oldest goes");
        check(take(k, 0, 4 * kMiB, p) && p.mem == 4, "of equal ones the last released");
        gone.clear();
        k.expire(3, gone);
        check(gone.size() == 1 && gone[0].mem == 2 && k.count() == 2, "the old ones expire");
        gone.clear();
        k.clear(gone);
        check(gone.size() == 2 && k.count() == 0 && k.bytes() == 0, "clear");
    }
    {
        // The cap grows only when a piece given away for it is missed right after, never past its limit, and goes back.
        KeptMemory k;
        k.set_cap(16 * kMiB, 24 * kMiB);
        std::vector<KeptMemory::Piece> gone;
        KeptMemory::Piece p;
        check(!take(k, 0, 3 * kMiB, p) && k.cap() == 16 * kMiB, "nothing was given away: the cap stays");
        for (uint64_t i = 1; i <= 6; ++i) k.keep({i, 4 * kMiB, 0, static_cast<int64_t>(i)}, gone);
        check(gone.size() == 2 && k.cap() == 16 * kMiB, "two given away for the cap, which stays until one is missed");
        for (int i = 0; i < 4; ++i) check(take(k, 0, 4 * kMiB, p), "the four kept ones");
        check(!take(k, 0, 4 * kMiB, p) && k.cap() == 20 * kMiB, "the fifth was given away: the cap grows by it");
        check(!take(k, 0, 4 * kMiB, p) && k.cap() == 24 * kMiB, "and by the sixth");
        check(!take(k, 0, 4 * kMiB, p) && k.cap() == 24 * kMiB, "no more than was given away");
        gone.clear();
        for (uint64_t i = 1; i <= 9; ++i) k.keep({i, 4 * kMiB, 0, static_cast<int64_t>(i)}, gone);
        while (take(k, 0, 4 * kMiB, p)) {}
        check(gone.size() == 3 && k.cap() == 24 * kMiB, "not past its limit");
        for (uint64_t i = 1; i <= 9; ++i) k.keep({i, 4 * kMiB, 0, static_cast<int64_t>(i)}, gone);
        k.clear(gone);
        check(k.cap() == 16 * kMiB && k.bytes() == 0, "clear: back to what it was set to");
        k.keep({1, 5 * kMiB, 0, 1}, gone);
        check(k.count() == 0, "the largest piece does not grow with the cap");
    }
    check(tessellation(96 * kMiB, 0, false) < 0.02, "one frame at a time: fewer than 2 % ask the kernel");
    // 0.3.73 in Valheim: 16 % (1692 of 10434) with a fixed 96 MiB.
    check(tessellation(96 * kMiB, 0, true) > 0.1, "a fixed 96 MiB is too little when frames finish in bursts");
    check(tessellation(96 * kMiB, 256 * kMiB, true) < 0.02, "a cap that grows holds them");
    std::printf("%d checks, %d failed\n", g_n, g_bad);
    return g_bad ? 1 : 0;
}
