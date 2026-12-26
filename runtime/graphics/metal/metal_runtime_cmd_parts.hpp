// The larger pieces of a command buffer's recording state, outside the object.
//
// -[MTLCommandQueue commandBuffer] answers an autoreleased object. A thread that has no autorelease pool keeps such an
// object until the thread ends, on a Mac as here, and a program may go on using its address all that time. Path of Exile
// and Path of Exile 2 make a command buffer and a blit encoder for each texture upload on two such threads: 14 a second
// of each, 8348 command buffers alive ten minutes into a run (log 20261222_190210), none of them ever freed.
//
// The object cannot go, but what it holds can be small. Up to 0.6.8 a command buffer was 4904 bytes (arm64), of which
// 4152 were tables only its recording needs: the address ranges of a run of buffer copies (2056), the draws of baked
// pictures that may be spared (968), the boxes of a run of uploads (512), the push constants last sent (256), the
// objects it keeps alive (192), the numbers of its work for a fault report (152), the last buffers a blit kept (16).
// They now lie in blocks of their own, each made when it is first used and
// freed when the GPU has finished the command buffer (or with the object, if it was never committed). What stays is
// 768 bytes for as long as the game or its thread holds the object.
//
// "Has finished" can be before the call that submitted it has returned: what the committing thread still reads after the
// submission belongs in the object (the args ring's references: metal_runtime_args_refs.hpp, issue 176).
//
// A block that is not there reads as the empty table it would be: a zeroed block is exactly what a new command buffer
// had in its place (the object comes from calloc). So a call that comes after the block was freed finds a new, empty
// one, never freed memory, whatever the program does with a finished command buffer.
//
// No Vulkan and no Objective-C here: tests/test_metal_logic/cmd_parts_test.cpp runs it on a PC.
#pragma once

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <type_traits>

namespace machlator::gfx::metal::cmd_parts {

// For the log: blocks made and freed in the run, and their bytes.
struct Counters {
    std::atomic<uint64_t> made{0}, freed{0}, bytes_made{0}, bytes_freed{0};
};
inline Counters g_counters;

// One such block. All zero (a command buffer from calloc) is "no block yet"; so is the state after drop().
template <class T>
class Part {
    static_assert(std::is_trivially_destructible_v<T>, "a block is freed as memory: nothing in it may own anything");

public:
    Part() = default;
    Part(const Part&) = delete;
    Part& operator=(const Part&) = delete;
    ~Part() { drop(); }  // a recording target made with `new`; an object of the ObjC runtime calls drop() itself

    // The block if there is one: for whoever only reads, or empties, what an absent block does not hold anyway.
    T* peek() const { return p_.load(std::memory_order_acquire); }

    // The block, made (zeroed) at the first call. Any thread: two that come at once get the same one.
    T& get() {
        T* p = p_.load(std::memory_order_acquire);
        if (__builtin_expect(p != nullptr, 1)) return *p;
        return make();
    }

    // Frees the block. Only when nothing records into the command buffer any more: its GPU work has completed, or the
    // object is being destroyed. True: there was one.
    bool drop() {
        T* p = p_.exchange(nullptr, std::memory_order_acq_rel);
        if (!p) return false;
        std::free(p);
        g_counters.freed.fetch_add(1, std::memory_order_relaxed);
        g_counters.bytes_freed.fetch_add(sizeof(T), std::memory_order_relaxed);
        return true;
    }

private:
    __attribute__((noinline)) T& make() {
        void* fresh = std::calloc(1, sizeof(T));
        if (!fresh) std::abort();  // as when the object itself cannot be made
        T* expected = nullptr;
        if (p_.compare_exchange_strong(expected, static_cast<T*>(fresh), std::memory_order_acq_rel, std::memory_order_acquire)) {
            g_counters.made.fetch_add(1, std::memory_order_relaxed);
            g_counters.bytes_made.fetch_add(sizeof(T), std::memory_order_relaxed);
            return *static_cast<T*>(fresh);
        }
        std::free(fresh);  // another thread made it first
        return *expected;
    }

    std::atomic<T*> p_{nullptr};
};

}  // namespace machlator::gfx::metal::cmd_parts
