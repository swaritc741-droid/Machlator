// The recording tables of a command buffer outside its object (runtime/graphics/metal/metal_runtime_cmd_parts.hpp), on a
// PC: when a block is made and freed, what a call finds that comes after the block went, threads that ask for one at the
// same moment, and the rule the runtime's code rests on: a table that is not there behaves as the empty table it stands
// for (the copy ranges and the spared draws are the real ones).

#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#include "graphics/metal/bake_skip.hpp"
#include "graphics/metal/metal_runtime_cmd_parts.hpp"
#include "graphics/metal/metal_runtime_xfer_ranges.hpp"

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

struct Tables {
    uint8_t sent[256];
    void* kept[24];
    uint32_t boxes[16 * 8];
};

// As the runtime's command buffer: a few fields of its own and the tables in blocks. It comes from calloc and is freed
// as memory, without a constructor or destructor (the Objective-C runtime's objects).
struct Buffer {
    uint64_t status;
    uint32_t known;  // bytes of `sent` that count
    cmd_parts::Part<Tables> parts;
    cmd_parts::Part<XferRanges> xfer;
    cmd_parts::Part<ScratchDraws> scratch;
};

uint64_t held() {
    return cmd_parts::g_counters.bytes_made.load() - cmd_parts::g_counters.bytes_freed.load();
}
uint64_t blocks() { return cmd_parts::g_counters.made.load() - cmd_parts::g_counters.freed.load(); }

// What the completion of a command buffer does (cb_recording_done).
void finish(Buffer* b) {
    b->known = 0;
    b->parts.drop();
    b->xfer.drop();
    b->scratch.drop();
    b->status = 4;
}

}  // namespace

int main() {
    // Zeroed memory is "no block": nothing is made by looking, and dropping nothing is nothing.
    auto* b = static_cast<Buffer*>(std::calloc(1, sizeof(Buffer)));
    CHECK(b->parts.peek() == nullptr && b->xfer.peek() == nullptr && b->scratch.peek() == nullptr, "no blocks in a new one");
    CHECK(!b->parts.drop() && held() == 0 && blocks() == 0, "nothing to drop");

    // The first use makes the block, zeroed; the next uses find the same one.
    Tables& t = b->parts.get();
    bool zero = true;
    for (const uint8_t c : t.sent) zero = zero && c == 0;
    for (void* const k : t.kept) zero = zero && k == nullptr;
    CHECK(zero, "a new block is zeroed");
    CHECK(&b->parts.get() == &t && b->parts.peek() == &t, "one block");
    CHECK(held() == sizeof(Tables) && blocks() == 1, "counted: %llu bytes", static_cast<unsigned long long>(held()));
    std::memset(t.sent, 0xAB, sizeof(t.sent));
    b->known = 64;
    t.kept[3] = b;
    CHECK(b->xfer.peek() == nullptr, "the other blocks are not made with it");

    // Finished: the tables go, the object stays and answers.
    finish(b);
    CHECK(b->parts.peek() == nullptr && held() == 0 && blocks() == 0, "freed at completion");
    CHECK(b->status == 4, "the object's own fields are there");
    // A call the program still makes on it: a new, empty table, never the freed one.
    Tables& late = b->parts.get();
    zero = true;
    for (const uint8_t c : late.sent) zero = zero && c == 0;
    CHECK(zero && late.kept[3] == nullptr && b->known == 0, "a late call finds an empty table");
    CHECK(held() == sizeof(Tables), "which is a block again");
    CHECK(b->parts.drop() && held() == 0, "and goes with the object");
    std::free(b);

    // A recording target made with `new` (a parallel encoder's): its blocks go with it.
    {
        auto* target = new Buffer();
        target->parts.get().sent[0] = 1;
        target->xfer.get().add({16, 32}, {64, 128});
        CHECK(blocks() == 2, "two blocks");
        delete target;
        CHECK(blocks() == 0 && held() == 0, "gone with the target");
    }

    // Threads that want the block at the same moment (sub-encoders made on several threads keep themselves in one
    // table): all get the same one, and one is counted.
    for (int round = 0; round < 200; ++round) {
        auto* shared = static_cast<Buffer*>(std::calloc(1, sizeof(Buffer)));
        std::atomic<int> go{0};
        Tables* seen[8] = {};
        std::vector<std::thread> threads;
        for (int i = 0; i < 8; ++i) {
            threads.emplace_back([&, i] {
                while (!go.load(std::memory_order_acquire)) {
                }
                Tables& mine = shared->parts.get();
                mine.kept[i] = &mine;  // each its own slot, as the runtime's slots are claimed
                seen[i] = &mine;
            });
        }
        go.store(1, std::memory_order_release);
        for (auto& th : threads) th.join();
        bool same = true;
        for (int i = 0; i < 8; ++i) same = same && seen[i] == seen[0] && seen[0]->kept[i] == seen[0];
        CHECK(same && blocks() == 1, "round %d: one block for eight threads (%llu counted)", round,
              static_cast<unsigned long long>(blocks()));
        finish(shared);
        std::free(shared);
        if (g_failed) break;
    }
    CHECK(held() == 0, "nothing left");

    // The rule the runtime's code uses where it only looks (peek): no table = the empty table.
    {
        const XferRanges::Range rd{100, 200}, wr{300, 400};
        const XferRanges* none = nullptr;
        XferRanges empty{};
        CHECK((!none || none->takes(rd, wr)) == empty.takes(rd, wr), "no ranges noted: any copy may run beside them");
        // ... and a full table refuses, which only a table that is there can say.
        XferRanges full{};
        for (uint32_t i = 0; i < XferRanges::kMost; ++i) full.add({i * 1000ull, i * 1000ull + 1}, {});
        CHECK(!full.takes({1u << 30, (1u << 30) + 8}, {}), "a full table takes no more");

        ScratchDraws nothing{};
        uint32_t count = 7;
        CHECK(nothing.left_out(1, 2) == 0 && nothing.waiting() == 0, "nothing drawn: nothing to spare");
        nothing.used(1, 2);
        nothing.copied_out(5, 0, 1, 2);
        nothing.pass_begins(5, 0);
        CHECK(nothing.waiting() == 0 && count == 7, "and the other calls change nothing");
        // With a draw noted they do: that is when the runtime makes the table (get).
        ScratchDraws some{};
        some.drawn(5, 0, &count);
        some.copied_out(5, 0, 1, 2);
        CHECK(some.left_out(1, 2) == 1 && count == 0, "the draw behind a level left out draws nothing");
    }

    // What a thread without an autorelease pool leaves behind: the objects of all the command buffers it ever made.
    // Up to 0.6.8 each had its tables inside (4904 bytes); now a finished one holds none.
    {
        constexpr int kMany = 5000;
        std::vector<Buffer*> kept_by_thread;
        for (int i = 0; i < kMany; ++i) {
            auto* cb = static_cast<Buffer*>(std::calloc(1, sizeof(Buffer)));
            cb->parts.get().sent[i % 256] = 1;  // an upload: boxes, kept objects, the work note
            if (i % 50 == 0) cb->xfer.get().add({0, 8}, {16, 24});
            finish(cb);
            kept_by_thread.push_back(cb);
        }
        CHECK(held() == 0 && blocks() == 0, "%d finished command buffers hold no tables (%llu bytes)", kMany,
              static_cast<unsigned long long>(held()));
        std::printf("cmd_parts: %d finished command buffers kept: %zu bytes each here; their tables, %llu KiB, were freed "
                    "as each finished\n", kMany, sizeof(Buffer),
                    static_cast<unsigned long long>(cmd_parts::g_counters.bytes_freed.load() >> 10));
        for (Buffer* cb : kept_by_thread) std::free(cb);  // the thread ends
    }

    if (g_failed) {
        std::printf("cmd_parts: %d check(s) FAILED\n", g_failed);
        return 1;
    }
    std::printf("cmd_parts: passed\n");
    return 0;
}
