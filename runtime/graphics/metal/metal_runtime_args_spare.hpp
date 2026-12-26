// Which chunks of the args ring stay, and when the next one is made ahead.
//
// The ring (metal_runtime_core_bindless.inl) holds the argument tables of draws and dispatches in chunks of 16 MiB. The
// cursor fills one chunk, then goes to the lowest one the GPU no longer reads; when there is none, a chunk is added, on the
// thread that records, under the ring's lock (a 16 MiB allocation: 2-6 ms by the logs the GPU allocator was written from).
// So a game goes to and fro between chunks 0 and 1, and every chunk it once needed beyond them, while it loaded or
// compiled pipelines, stays: as ever two idle ones are kept "for the next burst" (kSpares), which in practice is one
// chunk nobody writes into, 16 MiB of GPU memory, in nearly every game ("args ring 48 MiB" in the logs of Assassin's
// Creed Shadows, Path of Exile 2, No Man's Sky, Valheim, Resident Evil Village, where a frame fills 0.5 MiB).
//
// MACHLATOR_ARGS_RING_LEAN=1 (off by default):
//  - a chunk beyond the first two that nothing was written into for kLeanIdleFrames presents is freed (one a chunk
//    change, as ever). No frames, no presents: nothing goes while a game loads;
//  - the price of that would be the allocation at the next burst. So the ring looks ahead: when the cursor passes the
//    half and the three-quarter mark of its chunk and no other chunk is free to go to, the next one is made on a thread of
//    its own and joins the ring ready for use. The recording thread makes a chunk itself only if it fills the rest of
//    its chunk (8 MiB or 4 MiB) before that thread is done, which is how it always was;
//  - a chunk that is the only free one at such a mark is in use as the reserve, written into or not: its time without a
//    use begins anew there. Otherwise a game that fills a chunk in a few frames would lose its third chunk every ten
//    seconds and have it made again at the next mark;
//  - a chunk that goes is freed on that thread too, not on the one that records.
//
// No Vulkan here: tests/test_metal_logic/args_spare_test.cpp runs the rules on a model of the ring.
#pragma once

#include <cstddef>
#include <cstdint>

namespace machlator::gfx::metal::args_spare {

constexpr size_t kSpares = 2;              // as ever: idle chunks kept before the surplus is freed
constexpr uint64_t kTrimIdleFrames = 64;   // as ever: presents a chunk must have been out of use before it may be freed
constexpr size_t kLeanLeast = 2;           // lean: the two the cursor goes to and fro between always stay
constexpr uint64_t kLeanIdleFrames = 600;  // lean: presents without a use after which a further chunk goes

struct Chunk {
    bool idle = false;     // the GPU no longer reads it and nothing is being written into it
    uint64_t left_at = 0;  // the present count when the cursor last left it (when it was made, for one made ahead)
};

// After a chunk change: the chunk to free, or SIZE_MAX for none. Never chunk 0 (the bindless set-up refers to it), never
// the current one. `chunk(i)` answers for chunk i (it is asked once for each, in order).
template <class Get>
size_t trim_victim(bool lean, size_t count, size_t cur, uint64_t presents, Get&& chunk) {
    const uint64_t frames = lean ? kLeanIdleFrames : kTrimIdleFrames;
    size_t ready = 0, victim = SIZE_MAX;
    for (size_t i = 1; i < count; ++i) {
        if (i == cur) continue;
        const Chunk c = chunk(i);
        if (c.idle && presents >= c.left_at + frames) {
            ++ready;
            victim = i;
        }
    }
    if (victim == SIZE_MAX) return SIZE_MAX;
    if (lean) return count > kLeanLeast ? victim : SIZE_MAX;
    return ready > kSpares ? victim : SIZE_MAX;
}

// The cursor went from `before` to `after` in a chunk of `size` bytes: did it pass the half or the three-quarter mark?
inline bool passes_mark(uint64_t before, uint64_t after, uint64_t size) {
    const uint64_t marks[2] = {size / 2, size / 4 * 3};
    for (const uint64_t mark : marks) {
        if (before < mark && after >= mark) return true;
    }
    return false;
}

// At such a mark: the chunk the cursor would go to if its own were full now, the lowest free one other than the current,
// or SIZE_MAX when there is none (then one is made ahead: wants_ahead). `idle(i)` answers for chunk i.
template <class Idle>
size_t reserve_chunk(size_t count, size_t cur, Idle&& idle) {
    for (size_t i = 0; i < count; ++i) {
        if (i != cur && idle(i)) return i;
    }
    return SIZE_MAX;
}

// At such a mark: is a chunk to be made ahead? `other_idle`: some chunk other than the current one is free to go to;
// `pending`: one is being made already; `count` of `most` chunks exist.
inline bool wants_ahead(bool other_idle, bool pending, size_t count, size_t most) {
    return !other_idle && !pending && count < most;
}

}  // namespace machlator::gfx::metal::args_spare
