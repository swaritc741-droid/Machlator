// Which chunks of the args ring stay and when the next is made ahead (runtime/graphics/metal/metal_runtime_args_spare.hpp),
// on a model of the ring that takes its decisions from that header the way metal_runtime_core_bindless.inl does: memory
// held at rest, allocations a recording thread has to make itself, and the worst case, as ever and with
// MACHLATOR_ARGS_RING_LEAN=1.

#include <cstdio>
#include <vector>

#include "graphics/metal/metal_runtime_args_spare.hpp"

using namespace machlator::gfx::metal;

namespace {

int g_failed = 0;
#define CHECK(cond, ...)                                    \
    do {                                                    \
        if (!(cond)) {                                      \
            ++g_failed;                                     \
            std::printf("FAIL %s:%d: ", __FILE__, __LINE__); \
            std::printf(__VA_ARGS__);                       \
            std::printf("\n");                              \
        }                                                   \
    } while (0)

constexpr uint64_t kChunk = 16ull << 20;
constexpr size_t kMost = 16;
constexpr uint64_t kPiece = 64ull << 10;  // one block of a recording target

struct Ring {
    bool lean = false;
    uint64_t gpu_lag = 3;            // presents after which the GPU has finished what a chunk held
    uint64_t helper_bytes = kPiece;  // how much more is written before a chunk asked for ahead has joined the ring
    bool gpu_stands = false;         // loading, pipeline compiles: nothing completes

    struct Chunk {
        bool retired = false;
        bool never_used = false;  // made ahead: nothing reads it
        uint64_t left_at = 0;
        uint64_t reserve_at = 0;     // when it last was the only free chunk at a mark
        bool waits_for_gpu = false;  // retired while the GPU stood: free only `gpu_lag` presents after it goes on
    };
    std::vector<Chunk> chunks{Chunk{}};
    size_t cur = 0;
    uint64_t cursor = 0, presents = 0, gpu_went_on_at = 0;
    bool pending = false;
    uint64_t pending_left = 0;
    uint64_t made_recording = 0, made_ahead = 0, freed = 0;
    size_t most_chunks = 1;

    bool idle(size_t i) const {
        const Chunk& c = chunks[i];
        if (!c.retired) return false;
        if (c.never_used) return true;
        // One the cursor left while the GPU stood is free `gpu_lag` presents after the GPU goes on; one it left before
        // that, `gpu_lag` presents after it was left (no presents come while the GPU stands), and stays free.
        if (c.waits_for_gpu) return !gpu_stands && presents >= gpu_went_on_at + gpu_lag;
        return presents >= c.left_at + gpu_lag;
    }
    void next_chunk() {
        chunks[cur].retired = true;
        chunks[cur].left_at = presents;
        chunks[cur].never_used = false;
        chunks[cur].waits_for_gpu = gpu_stands;
        size_t pick = SIZE_MAX;
        for (size_t i = 0; i < chunks.size(); ++i) {
            if (i != cur && idle(i)) {
                pick = i;
                break;
            }
        }
        if (pick == SIZE_MAX && chunks.size() < kMost) {
            chunks.push_back(Chunk{});
            ++made_recording;
            pick = chunks.size() - 1;
        }
        if (pick == SIZE_MAX) pick = cur;  // out of chunks (the runtime warns): not what is tested here
        chunks[pick].retired = false;
        chunks[pick].never_used = false;
        cur = pick;
        cursor = 0;
        if (chunks.size() > most_chunks) most_chunks = chunks.size();
        const size_t victim = args_spare::trim_victim(lean, chunks.size(), cur, presents, [&](size_t i) {
            return args_spare::Chunk{idle(i), chunks[i].left_at > chunks[i].reserve_at ? chunks[i].left_at : chunks[i].reserve_at};
        });
        if (victim != SIZE_MAX) {
            chunks.erase(chunks.begin() + static_cast<std::ptrdiff_t>(victim));
            ++freed;
            if (cur > victim) --cur;
        }
    }
    void look_ahead() {
        const size_t reserve = args_spare::reserve_chunk(chunks.size(), cur, [&](size_t i) { return idle(i); });
        if (reserve != SIZE_MAX) {
            chunks[reserve].reserve_at = presents;
            return;
        }
        if (!args_spare::wants_ahead(false, pending, chunks.size(), kMost)) return;
        pending = true;
        pending_left = helper_bytes;
    }
    void write(uint64_t bytes) {
        if (pending) {  // the helper thread's chunk joins the ring once it is made
            if (pending_left <= bytes) {
                pending = false;
                if (chunks.size() < kMost) {
                    Chunk c;
                    c.retired = true;
                    c.never_used = true;
                    c.left_at = presents;
                    chunks.push_back(c);
                    ++made_ahead;
                    if (chunks.size() > most_chunks) most_chunks = chunks.size();
                }
            } else {
                pending_left -= bytes;
            }
        }
        if (cursor + bytes > kChunk) next_chunk();
        const uint64_t before = cursor;
        cursor += bytes;
        if (lean && args_spare::passes_mark(before, cursor, kChunk)) look_ahead();
    }
    void frame(uint64_t bytes) {
        for (uint64_t done = 0; done < bytes; done += kPiece) write(kPiece);
        ++presents;
    }
    void frames(int n, uint64_t bytes) {
        for (int i = 0; i < n; ++i) frame(bytes);
    }
    // The GPU stands (a level loads): `bytes` of arguments are written, nothing is presented, nothing completes.
    void burst(uint64_t bytes) {
        gpu_stands = true;
        for (uint64_t done = 0; done < bytes; done += kPiece) write(kPiece);
        gpu_stands = false;
        gpu_went_on_at = presents;
    }
};

Ring ring(bool lean) {
    Ring r;
    r.lean = lean;
    return r;
}

}  // namespace

int main() {
    // The marks.
    CHECK(args_spare::passes_mark(kChunk / 2 - kPiece, kChunk / 2, kChunk), "reaching the half");
    CHECK(args_spare::passes_mark(0, kChunk, kChunk), "a write over both");
    CHECK(!args_spare::passes_mark(kChunk / 2, kChunk / 2 + kPiece, kChunk), "past it already");
    CHECK(args_spare::passes_mark(kChunk / 4 * 3 - 1, kChunk / 4 * 3, kChunk), "the three quarters");
    CHECK(!args_spare::passes_mark(0, kPiece, kChunk), "the start");
    CHECK(!args_spare::wants_ahead(true, false, 2, kMost) && !args_spare::wants_ahead(false, true, 2, kMost) &&
              !args_spare::wants_ahead(false, false, kMost, kMost) && args_spare::wants_ahead(false, false, 2, kMost),
          "ahead only without a free chunk, without one on its way, and with room");

    // The trim rule by hand: chunk 0 and the current one never; as ever more than two long-idle ones; lean any beyond two.
    {
        const args_spare::Chunk idle_long{true, 0}, idle_new{true, 990}, busy{false, 0};
        const auto pick = [](bool lean, std::vector<args_spare::Chunk> c, size_t cur) {
            return args_spare::trim_victim(lean, c.size(), cur, 1000, [&](size_t i) { return c[i]; });
        };
        CHECK(pick(false, {idle_long, idle_long, idle_long}, 0) == SIZE_MAX, "as ever: two idle ones stay");
        CHECK(pick(false, {idle_long, idle_long, idle_long, idle_long}, 0) == 3, "as ever: the third goes");
        CHECK(pick(true, {idle_long, busy, idle_long}, 0) == 2, "lean: the one beyond two goes");
        CHECK(pick(true, {idle_long, idle_long}, 0) == SIZE_MAX, "lean: two always stay");
        CHECK(pick(true, {idle_long, busy, idle_new}, 0) == SIZE_MAX, "lean: not one used ten frames ago");
        CHECK(pick(true, {idle_long, busy, idle_long}, 2) == SIZE_MAX, "lean: never the current one");
        CHECK(pick(true, {busy, idle_long, busy}, 2) == 1, "lean: chunk 1 may go, chunk 0 never");
        CHECK(pick(false, {idle_long, idle_long, idle_new, idle_long}, 0) == SIZE_MAX, "as ever: 64 frames out of use first");
    }

    constexpr uint64_t kFrame = 512ull << 10;  // a frame of Assassin's Creed Shadows fills about 0.5 MiB

    // A game: it starts, loads a level (the GPU stands while 70 MiB of arguments are written), then plays.
    for (const bool lean : {false, true}) {
        Ring r = ring(lean);
        r.frames(200, kFrame);
        // (The second chunk: as ever made by the recording thread at the first chunk's end, lean made ahead at its half.)
        CHECK(r.chunks.size() == 2 && r.made_recording == (lean ? 0u : 1u) && r.made_ahead == (lean ? 1u : 0u),
              "%s: two chunks at the start (%zu; %llu made recording, %llu ahead)", lean ? "lean" : "as ever", r.chunks.size(),
              static_cast<unsigned long long>(r.made_recording), static_cast<unsigned long long>(r.made_ahead));
        const uint64_t at_start = r.made_recording;
        r.burst(70ull << 20);
        const uint64_t in_burst = r.made_recording - at_start;
        const size_t after_burst = r.chunks.size();
        r.frames(3000, kFrame);  // 50 s of play
        std::printf("args_spare: %s: loading made %llu chunk(s) on a recording thread and %llu ahead (%zu chunks then); "
                    "at rest %zu chunks = %zu MiB, %llu freed\n", lean ? "lean   " : "as ever",
                    static_cast<unsigned long long>(in_burst), static_cast<unsigned long long>(r.made_ahead), after_burst,
                    r.chunks.size(), r.chunks.size() * 16, static_cast<unsigned long long>(r.freed));
        if (lean) {
            CHECK(r.chunks.size() == 2, "lean: 32 MiB at rest, not %zu chunks", r.chunks.size());
            CHECK(in_burst == 0, "lean: the recording thread made none while loading (%llu)", static_cast<unsigned long long>(in_burst));
        } else {
            // Two long-idle chunks stay beside the two in use (the one just left is never "long idle" at 0.5 MiB a frame).
            CHECK(r.chunks.size() == 4, "as ever: 64 MiB at rest (%zu chunks)", r.chunks.size());
            CHECK(in_burst >= 3, "as ever: the recording thread made them (%llu)", static_cast<unsigned long long>(in_burst));
        }
        // A second level after the quiet time: the lean ring gave its spare back and still does not make the recording
        // thread pay for it.
        const uint64_t before = r.made_recording;
        r.burst(40ull << 20);
        const uint64_t second = r.made_recording - before;
        CHECK(!lean || second == 0, "lean: second loading, %llu made on the recording thread", static_cast<unsigned long long>(second));
        r.frames(3000, kFrame);
        CHECK(r.chunks.size() == (lean ? 2u : 4u), "%s: back at rest (%zu chunks)", lean ? "lean" : "as ever", r.chunks.size());
    }

    // The same game on both rings, step for step: the lean one never makes the recording thread allocate more.
    {
        Ring a = ring(false), b = ring(true);
        uint32_t seed = 12345;
        for (int step = 0; step < 400; ++step) {
            seed = seed * 1664525u + 1013904223u;
            const uint32_t what = (seed >> 8) % 10;
            if (what == 0) {
                const uint64_t bytes = (((seed >> 12) % 60) + 4) << 20;  // loading: 4 to 63 MiB
                a.burst(bytes);
                b.burst(bytes);
            } else {
                const int n = static_cast<int>((seed >> 12) % 900) + 20;
                const uint64_t per_frame = (((seed >> 20) % 24) + 1) * (128ull << 10);  // 0.125 to 3 MiB a frame
                a.frames(n, per_frame);
                b.frames(n, per_frame);
            }
            if (b.made_recording > a.made_recording) break;
        }
        CHECK(b.made_recording <= a.made_recording, "lean made %llu on the recording thread, as ever %llu",
              static_cast<unsigned long long>(b.made_recording), static_cast<unsigned long long>(a.made_recording));
        std::printf("args_spare: a long random run: on the recording thread %llu as ever, %llu lean (%llu ahead); freed %llu and "
                    "%llu; most chunks %zu and %zu\n", static_cast<unsigned long long>(a.made_recording),
                    static_cast<unsigned long long>(b.made_recording), static_cast<unsigned long long>(b.made_ahead),
                    static_cast<unsigned long long>(a.freed), static_cast<unsigned long long>(b.freed), a.most_chunks, b.most_chunks);
    }

    // A game that fills a chunk in five frames (3 MiB a frame): it needs three chunks all the time. The lean ring makes
    // the third ahead once and keeps it: no chunk comes and goes.
    {
        Ring r = ring(true);
        r.frames(6000, 3ull << 20);
        CHECK(r.made_recording <= 1, "at most the second chunk at the very start (%llu)", static_cast<unsigned long long>(r.made_recording));
        CHECK(r.chunks.size() == 3 && r.made_ahead + r.made_recording == 2 && r.freed == 0,
              "three chunks, none freed: %zu chunks, %llu ahead, %llu freed", r.chunks.size(),
              static_cast<unsigned long long>(r.made_ahead), static_cast<unsigned long long>(r.freed));
    }

    // The worst case: after a quiet time 40 MiB are written in one go while the helper thread needs as long as 12 MiB of
    // writing take. As ever the two spares carry it; the lean ring makes one chunk on the recording thread: one more
    // than as ever, never two.
    {
        Ring a = ring(false), b = ring(true);
        for (Ring* r : {&a, &b}) {
            r->helper_bytes = 12ull << 20;
            r->frames(200, kFrame);
            r->burst(70ull << 20);
            r->frames(3000, kFrame);
        }
        const uint64_t a0 = a.made_recording, b0 = b.made_recording;
        a.burst(40ull << 20);
        b.burst(40ull << 20);
        const uint64_t extra_a = a.made_recording - a0, extra_b = b.made_recording - b0;
        std::printf("args_spare: worst case (a helper slower than 8 MiB of writing): %llu on the recording thread as ever, "
                    "%llu lean\n", static_cast<unsigned long long>(extra_a), static_cast<unsigned long long>(extra_b));
        CHECK(extra_b <= extra_a + 1, "lean: at most one more (%llu against %llu)", static_cast<unsigned long long>(extra_b),
              static_cast<unsigned long long>(extra_a));
    }

    if (g_failed) {
        std::printf("args_spare: %d check(s) FAILED\n", g_failed);
        return 1;
    }
    std::printf("args_spare: passed\n");
    return 0;
}
