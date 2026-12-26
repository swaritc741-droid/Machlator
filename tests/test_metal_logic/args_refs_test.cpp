// The args ring's references of a command buffer (runtime/graphics/metal/metal_runtime_args_refs.hpp), on a PC: the list
// itself, and the race of issue 176: a thread that commits gives the references back after the submission, while the
// completion thread may already have let go of the command buffer's recording tables.

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#include "graphics/metal/metal_runtime_args_refs.hpp"
#include "graphics/metal/metal_runtime_cmd_parts.hpp"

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

using Handle = const int*;  // as VkBuffer: a pointer, null = none
constexpr uint32_t kRefs = 8;

struct Tables {
    uint8_t sent[256];
};

// As the runtime's command buffer: from calloc, the references in the object, the recording's tables in a block.
struct Buffer {
    args_refs::List<Handle, kRefs> chunks;
    cmd_parts::Part<Tables> parts;
    std::atomic<uint32_t> owners;  // the committing thread and the completion thread
};

void list_alone() {
    static const int ids[kRefs + 1]{};
    auto* l = static_cast<args_refs::List<Handle, kRefs>*>(std::calloc(1, sizeof(args_refs::List<Handle, kRefs>)));
    CHECK(l->n == 0 && !l->full() && !l->holds(&ids[0]), "a zeroed list is empty");
    CHECK(l->add(&ids[0]), "the first reference is new");
    CHECK(!l->add(&ids[0]) && l->n == 1, "the same chunk is counted once");
    for (uint32_t i = 1; i < kRefs; ++i) CHECK(l->add(&ids[i]), "chunk %u is new", i);
    CHECK(l->full() && l->holds(&ids[kRefs - 1]) && !l->holds(&ids[kRefs]), "eight references fill it");
    std::vector<Handle> got;
    l->give_back([&](Handle h) { got.push_back(h); });
    CHECK(got.size() == kRefs, "%zu references given back", got.size());
    for (uint32_t i = 0; i < got.size(); ++i) CHECK(got[i] == &ids[i], "reference %u is another chunk", i);
    CHECK(l->n == 0, "empty afterwards");
    l->give_back([&](Handle) { CHECK(false, "nothing is given back twice"); });
    CHECK(l->add(&ids[3]) && l->n == 1 && l->at[0] == &ids[3], "it can be used again");
    std::free(l);
}

// The completion thread is through with the buffer before the committing thread gives the references back.
void after_the_completion() {
    int open = 0;
    auto* b = static_cast<Buffer*>(std::calloc(1, sizeof(Buffer)));
    b->parts.get().sent[0] = 1;
    static const int chunk = 0;
    if (b->chunks.add(&chunk)) ++open;
    CHECK(open == 1, "one reference taken");
    CHECK(b->parts.drop(), "the tables were there");  // cb_recording_done
    b->chunks.give_back([&](Handle h) {
        CHECK(h == &chunk, "the reference survived the tables");
        --open;
    });
    CHECK(open == 0, "the chunk is free again (%d)", open);
    CHECK(b->parts.peek() == nullptr, "giving back makes no new tables");
    std::free(b);
}

// The same with two threads and a ring of chunks, for the thread checker: every reference comes back.
void two_threads() {
    constexpr int kChunks = 4, kRounds = 20000;
    static const int ids[kChunks]{};
    int open[kChunks]{};
    std::mutex ring;
    std::mutex q_mtx;
    std::deque<Buffer*> q;
    std::atomic<bool> stop{false};
    const auto let_go = [](Buffer* b) {
        if (b->owners.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            b->parts.drop();
            std::free(b);
        }
    };
    std::thread completion([&] {
        for (;;) {
            Buffer* b = nullptr;
            {
                std::lock_guard lk(q_mtx);
                if (!q.empty()) {
                    b = q.front();
                    q.pop_front();
                }
            }
            if (!b) {
                if (stop.load(std::memory_order_acquire)) return;
                std::this_thread::yield();
                continue;
            }
            b->parts.drop();
            let_go(b);
        }
    });
    for (int r = 0; r < kRounds; ++r) {
        auto* b = static_cast<Buffer*>(std::calloc(1, sizeof(Buffer)));
        b->owners.store(2, std::memory_order_relaxed);
        std::memset(b->parts.get().sent, r & 255, sizeof(Tables::sent));
        {
            std::lock_guard lk(ring);
            for (int c = 0; c <= r % kChunks; ++c) {
                if (b->chunks.add(&ids[c])) ++open[c];
            }
        }
        {
            std::lock_guard lk(q_mtx);  // the submission
            q.push_back(b);
        }
        if (r % 3 == 0) std::this_thread::yield();
        {
            std::lock_guard lk(ring);
            b->chunks.give_back([&](Handle h) { --open[h - ids]; });
        }
        let_go(b);
    }
    stop.store(true, std::memory_order_release);
    completion.join();
    for (int c = 0; c < kChunks; ++c) CHECK(open[c] == 0, "chunk %d still has %d references", c, open[c]);
}

}  // namespace

int main() {
    list_alone();
    after_the_completion();
    two_threads();
    if (g_failed) {
        std::printf("args_refs: %d checks failed\n", g_failed);
        return 1;
    }
    std::printf("args_refs: OK\n");
    return 0;
}
