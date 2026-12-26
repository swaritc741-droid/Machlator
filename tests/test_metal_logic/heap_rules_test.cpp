// Which buffers of a sparse placement heap get memory of their own (metal_runtime_heap_rules.hpp), on a PC. Built and run
// by run_metal_logic_test.py.
#include <stdint.h>
#include <stdio.h>

#include <deque>
#include <initializer_list>
#include <random>
#include <vector>

#include "../../runtime/graphics/metal/metal_runtime_heap_rules.hpp"

using namespace machlator::gfx::metal;

static int g_bad = 0;
#define CHECK(c)                                          \
    do {                                                  \
        if (!(c)) {                                       \
            printf("FAILED line %d: %s\n", __LINE__, #c); \
            ++g_bad;                                      \
        }                                                 \
    } while (0)

constexpr uint64_t K = 1024, M = 1024 * K;

// A heap at one range of addresses, its chunks brought and given back as metal_runtime_mem_heaps.inl does it, with the same
// rules. What must hold: whenever memory is put under a chunk or taken out, nothing that was in use before reaches it, a read
// kHeapReadAhead - 1 bytes past its own end included.
struct FakeHeap {
    std::vector<uint8_t> chunks, used, tail;
    std::vector<uint32_t> refs;
    size_t shader_from = SIZE_MAX, within = 0;
    uint64_t chunk = 0;
    bool range = true;

    struct Use {
        uint64_t off, end;
        bool counted;
    };
    std::vector<Use> live;       // what the GPU may read now
    std::deque<size_t> idle;
    bool cpu = false;            // the CPU writes there unseen
    uint64_t changes = 0, ahead = 0, hit = 0;

    FakeHeap(uint64_t declared, uint64_t piece, bool cpu_sees) : chunk(piece), cpu(cpu_sees) {
        within = static_cast<size_t>((declared + chunk - 1) / chunk);
        const size_t n = static_cast<size_t>((declared + M + chunk - 1) / chunk);
        chunks.assign(n, 0);
        used = tail = chunks;
        refs.assign(n, 0);
    }
    void change(size_t c, bool memory) {
        const uint64_t b = c * chunk, e = b + chunk;
        for (const Use& u : live) hit += u.off < e && u.end + kHeapReadAhead - 1 > b;
        chunks[c] = memory;
        ++changes;
    }
    bool commit(size_t c) {
        if (chunks[c]) return false;
        change(c, true);
        used[c] = tail[c] = 0;
        return true;
    }
    void next(size_t c) {
        for (; chunk_wants_next(*this, c); ++c) ahead += commit(c + 1);
    }
    bool is_idle(size_t c) const {
        return !cpu && c < refs.size() && c < shader_from && !refs[c] && !used[c] && chunks[c] && !chunk_held(*this, c);
    }
    void place(uint64_t off, uint64_t size, bool buffer) {
        const size_t c0 = off / chunk, c1 = (off + size - 1) / chunk;
        for (size_t c = c0; c <= c1; ++c) commit(c);
        for (size_t c = c0; c <= c1; ++c) {
            ++refs[c];
            if (buffer) used[c] |= 1;
        }
        chunks_used(*this, c0, c1, off + size, cpu);
        next(c1);
        live.push_back({off, off + size, true});
    }
    void touch(size_t c) {  // the CPU's first write into a chunk: it may fill all of it
        commit(c);
        used[c] |= 2;
        chunks_used(*this, c, c, 0, true);
        next(c);
        live.push_back({c * chunk, (c + 1) * chunk, false});
    }
    void bound(uint64_t off, uint64_t end, bool blit) {  // through the heap's own buffer
        const size_t c0 = off / chunk, c1 = (end - 1) / chunk;
        if (!blit && c0 < shader_from) shader_from = c0;
        for (size_t c = c0; c <= c1; ++c) {
            commit(c);
            used[c] |= 4;
        }
        chunks_used(*this, c0, c1, end, !blit || cpu);
        next(c1);
        live.push_back({off, end, false});
    }
    void unplace(size_t i) {
        const Use u = live[i];
        live.erase(live.begin() + static_cast<std::ptrdiff_t>(i));
        const size_t c0 = u.off / chunk, c1 = (u.end - 1) / chunk;
        for (size_t c = c0; c <= c1; ++c) {
            --refs[c];
            if (is_idle(c)) idle.push_back(c);
            chunk_left(*this, c);
        }
        if (is_idle(c1 + 1)) idle.push_back(c1 + 1);
    }
    void give_back(size_t most) {
        for (; most && !idle.empty(); --most) {
            const size_t c = idle.front();
            idle.pop_front();
            if (is_idle(c)) change(c, false);
        }
    }
};

static void memory_ahead() {
    CHECK(heap_ends_in_tail(256 * K, 256 * K));
    CHECK(heap_ends_in_tail(512 * K - 1, 256 * K));
    CHECK(heap_ends_in_tail(256 * K - 4095, 256 * K));
    CHECK(!heap_ends_in_tail(256 * K - 4096, 256 * K));
    CHECK(!heap_ends_in_tail(256 * K + 1, 256 * K));

    std::mt19937 rng(7);
    auto upto = [&](uint64_t n) { return static_cast<uint64_t>(rng() % n); };
    uint64_t ahead = 0, unguarded = 0;
    for (int run = 0; run < 400; ++run) {
        const bool cpu = run & 1, buffers = run & 2, own = run & 4;
        const uint64_t declared = (1 + upto(16)) * M - (run & 8 ? 0 : 4 * K * upto(64)), chunk = (cpu || run & 16 ? 256 : 64) * K;
        FakeHeap h(declared, chunk, cpu), plain(declared, chunk, cpu);
        plain.range = false;  // the same without the rule, to see that the model finds what it is for
        for (int step = 0; step < 300; ++step) {
            const uint64_t what = upto(10);
            if (what < 5) {
                const uint64_t size = 4 * K * (1 + upto(upto(4) ? 40 : 300));
                if (size > declared) continue;
                uint64_t off = 4 * K * upto((declared - size) / (4 * K) + 1);
                if (!h.live.empty() && upto(2)) off = (h.live[upto(h.live.size())].end + 4 * K - 1) / (4 * K) * (4 * K);  // right behind another
                if (off + size > declared) continue;
                const bool buffer = buffers && upto(3) == 0;
                h.place(off, size, buffer);
                plain.place(off, size, buffer);
            } else if (what < 8) {
                if (h.live.empty()) continue;
                const size_t i = upto(h.live.size());
                if (!h.live[i].counted) continue;
                h.unplace(i);
                plain.unplace(i);
            } else if (what == 8) {
                const size_t c = upto(h.within);
                if (cpu) {
                    h.touch(c);
                    plain.touch(c);
                } else if (own && upto(8) == 0) {
                    const uint64_t off = c * chunk, end = off + 1 + upto(M);
                    const bool blit = upto(2);
                    if (end > declared) continue;
                    h.bound(off, end, blit);
                    plain.bound(off, end, blit);
                }
            } else {
                h.give_back(1 + upto(8));
                plain.give_back(64);
            }
            for (size_t c = 0; c < h.chunks.size(); ++c) {
                if (h.refs[c] || h.used[c]) CHECK(h.chunks[c]);
                if (chunk_wants_next(h, c)) CHECK(!"a chunk used to its end without the next one");
            }
        }
        CHECK(h.hit == 0);
        ahead += h.ahead;
        unguarded += plain.hit;
        CHECK(plain.ahead == 0);
        if (cpu || buffers || own) continue;
        // Textures alone: with the last one gone all the memory goes.
        while (!h.live.empty()) h.unplace(upto(h.live.size()));
        h.give_back(SIZE_MAX);
        for (const uint8_t c : h.chunks) CHECK(!c);
    }
    CHECK(ahead > 1000);
    CHECK(unguarded > 1000);

    // Filled from its beginning on, as games do: one chunk more than is used, none behind the heap's end.
    FakeHeap f(4 * M, 256 * K, true);
    for (size_t c = 0; c < 8; ++c) f.touch(c);
    CHECK(f.changes == 9 && f.ahead == 8 && f.hit == 0);
    for (size_t c = 8; c < 16; ++c) f.touch(c);
    CHECK(f.changes == 16 && f.hit == 0);
}

int main() {
    memory_ahead();

    // GPU-only heaps as Assassin's Creed Shadows makes them: the heap's own buffer, then the real ones.
    struct Real {
        uint64_t heap, size, off;
    };
    for (const Real& r : {Real{64 * M, 48 * M, 0}, Real{224 * M, 200 * M, 0}, Real{128 * M, 96 * M, 0}, Real{96 * M, 64 * M, 0},
                          Real{160 * M, 128 * M, 0}, Real{320 * M, 290 * M, 0}, Real{64 * M, 64 * M, 0},
                          Real{96 * M, 96 * M, 0}, Real{32 * M, 16 * M, 8 * M}, Real{32 * M, 20 * M, 12 * M}}) {
        SparseHeapView h{r.heap, /*gpu_only=*/true, /*cpu_reads=*/false, /*own_seen=*/false};
        CHECK(heap_own_buffer(h, 0, r.heap));
        CHECK(heap_buffer_spans(h, 0, r.heap));
        h.own_seen = true;
        CHECK(!heap_buffer_spans(h, r.off, r.size));
        // Its memory requirement may be rounded up past the heap's end.
        CHECK(!heap_buffer_spans(h, 0, r.heap + 64 * K));
    }
    // A real buffer before the own one: only one that covers all of the heap is taken for it.
    const SparseHeapView fresh{64 * M, true, false, false};
    CHECK(!heap_buffer_spans(fresh, 0, 48 * M));
    CHECK(!heap_buffer_spans(fresh, 64 * K, 64 * M));
    CHECK(heap_buffer_spans(fresh, 0, 64 * M + 64 * K));

    // What the CPU fills, and large heaps it reads: every buffer from half the heap on, whatever came before.
    for (const bool reads : {false, true}) {
        for (const bool seen : {false, true}) {
            const SparseHeapView h{608 * M, false, reads, seen};
            CHECK(heap_buffer_spans(h, 0, 608 * M));
            CHECK(heap_buffer_spans(h, 128 * M, 304 * M));
            CHECK(!heap_buffer_spans(h, 0, 304 * M - 1));
            CHECK(!heap_own_buffer(h, 0, 608 * M));
        }
    }
    // Filled by the CPU at any size; read by it up to 64 MiB: there the real buffers get memory for what the GPU writes.
    CHECK(heap_buffer_spans(SparseHeapView{32 * M, false, false, true}, 0, 32 * M));
    CHECK(heap_buffer_spans(SparseHeapView{32 * M, false, true, false}, 0, 32 * M));
    CHECK(!heap_buffer_spans(SparseHeapView{32 * M, false, true, true}, 0, 32 * M));
    CHECK(!heap_buffer_spans(SparseHeapView{64 * M, false, true, true}, 8 * M, 40 * M));
    CHECK(heap_buffer_spans(SparseHeapView{64 * M + 1, false, true, true}, 8 * M, 40 * M));

    // Small heaps, as the game makes them by the thousand (4 to 96 KiB, two buffers over the whole of each): memory for all.
    for (const uint64_t size : {4 * K, 8 * K, 96 * K, 256 * K}) {
        for (const bool gpu : {false, true}) {
            for (const bool seen : {false, true}) {
                const SparseHeapView h{size, gpu, !gpu, seen};
                CHECK(!heap_buffer_spans(h, 0, size));
                CHECK(!heap_own_buffer(h, 0, size));
            }
        }
        CHECK(heap_chunk_bytes(true, size) == 64 * K);
        CHECK(heap_chunk_bytes(false, size) == 64 * K);
    }
    CHECK(heap_buffer_spans(SparseHeapView{384 * K, true, false, false}, 0, 384 * K));

    CHECK(heap_chunk_bytes(true, 4 * M) == 256 * K);
    CHECK(heap_chunk_bytes(false, 32 * M) == 64 * K);
    CHECK(heap_chunk_bytes(false, 64 * M) == 256 * K);
    CHECK(heap_bound_reach(true) == M);
    CHECK(heap_bound_reach(false) == 1);

    printf(g_bad ? "%d checks FAILED\n" : "heap rules: all checks passed\n", g_bad);
    return g_bad ? 1 : 0;
}
