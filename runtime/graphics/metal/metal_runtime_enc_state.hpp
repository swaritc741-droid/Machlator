// The state of a render or compute encoder, apart from the object a program holds.
//
// An encoder object used to be its whole state: 7992 bytes for a render encoder, 2424 for a compute one (arm64). A
// program gets its encoders autoreleased, and a thread without an autorelease pool keeps what it autoreleased until it
// ends, as on a Mac: a game that records passes on such a thread kept every encoder of the run in memory whole. Path of
// Exile 1 and 2 record on such threads (log 20261222_190210: 14 command buffers a second, ten minutes, none freed); in
// the logs so far they make only blit encoders there, which are 16 bytes, so this is a cost a game can have and not
// one that was measured in a game.
//
// Now the object is small (its class, the command buffer, a pointer to the state: 64 bytes with its header) and the
// state is a block of its own.
// The block goes back to a pool when the command buffer that kept the encoder lets it go: the GPU has completed the
// command buffer by then, or it died uncommitted. That is the earliest moment the whole object could be freed before,
// on a thread with a pool, so nothing in the runtime reads an encoder's state later. Metal lets no call reach an
// encoder after its command buffer's commit; one that comes all the same finds no state and does nothing (Call::run
// answers zero), never a block that was given back.
//
// The pool hands out blocks that are zero, as calloc did for the object. A block is cleared when it comes back, which
// is on the completion thread and not on a recording one, and kept for the next encoder up to a limit.
//
// Device-free (tests/test_metal_logic/enc_state_test.cpp).
#pragma once

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace machlator::gfx::metal::enc_state {

struct PoolStats {
    uint64_t made = 0;    // blocks asked of the allocator
    uint64_t reused = 0;  // blocks handed out again
    uint64_t freed = 0;   // blocks given to the allocator (the pool was full)
    uint32_t in_use = 0;  // handed out and not back yet
    uint32_t pooled = 0;  // waiting for the next encoder
};

// Blocks of one size. Any thread.
class Pool {
public:
    // `bytes`: a block's size, at least a pointer's. `most`: how many blocks wait for the next encoder at most.
    constexpr Pool(size_t bytes, uint32_t most) : bytes_(bytes < sizeof(Node) ? sizeof(Node) : bytes), most_(most) {}
    Pool(const Pool&) = delete;
    Pool& operator=(const Pool&) = delete;
    ~Pool() {
        while (Node* n = free_) {
            free_ = n->next;
            std::free(n);
        }
    }

    size_t block_bytes() const { return bytes_; }

    // A block of zeros.
    void* take() {
        {
            std::lock_guard lock(mtx_);
            ++st_.in_use;
            if (Node* n = free_) {
                free_ = n->next;
                --st_.pooled;
                ++st_.reused;
                n->next = nullptr;  // the one word of it that was not zero
                return n;
            }
            ++st_.made;
        }
        void* p = std::calloc(1, bytes_);
        if (!p) std::abort();
        return p;
    }

    // `p` came from take() and nothing uses it any more.
    void give(void* p) {
        if (!p) return;
        std::memset(p, 0, bytes_);
        {
            std::lock_guard lock(mtx_);
            --st_.in_use;
            if (st_.pooled < most_) {
                auto* n = static_cast<Node*>(p);
                n->next = free_;
                free_ = n;
                ++st_.pooled;
                return;
            }
            ++st_.freed;
        }
        std::free(p);
    }

    PoolStats stats() const {
        std::lock_guard lock(mtx_);
        return st_;
    }

private:
    struct Node {
        Node* next;
    };
    const size_t bytes_;
    const uint32_t most_;
    mutable std::mutex mtx_;
    Node* free_ = nullptr;
    PoolStats st_;
};

// The state `o` has now: nullptr once it was given back. `Obj` has a member `std::atomic<void*> state`.
template <class State, class Obj>
inline State* of(Obj* o) {
    return o ? static_cast<State*>(o->state.load(std::memory_order_acquire)) : nullptr;
}

// Takes the state away from `o`: the one caller that gets it gives it back to its pool; the others get nullptr.
template <class Obj>
inline void* detach(Obj* o) {
    return o ? o->state.exchange(nullptr, std::memory_order_acq_rel) : nullptr;
}

// A method of an encoder class, made of a function that takes the encoder's state: run(object, selector, arguments...)
// calls Fn(state, selector, arguments...), and answers zero without calling it for nil and for an object whose state was
// given back.
template <class Obj, class State, auto Fn>
struct Call;
template <class Obj, class State, class R, class Sel, class... A, R (*Fn)(State*, Sel, A...)>
struct Call<Obj, State, Fn> {
    static R run(Obj* self, Sel sel, A... args) {
        State* const s = of<State>(self);
        if (!s) return R();
        return Fn(s, sel, args...);
    }
};

}  // namespace machlator::gfx::metal::enc_state
