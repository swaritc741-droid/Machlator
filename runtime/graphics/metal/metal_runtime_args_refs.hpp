// The args ring chunks a command buffer has blocks in: one reference each (ArgsChunk::open), so that a chunk is not written
// again before every command buffer that wrote into it has its submission number.
//
// The references are given back by the thread that commits, after the submission. By then the GPU may have finished a
// short command buffer and the completion thread may have let go of everything only its recording needed
// (metal_runtime_cmd_parts.hpp). The list therefore lies in the command buffer's object and not in one of those blocks.
// In 0.6.13 and 0.6.14 it did lie in one: whenever the GPU was the quicker of the two, the committing thread found a new,
// empty block, the chunk kept its reference for good, and after 16 chunks no draw got its arguments any more (Lies of P
// on an Adreno 725, issue 176: a white screen after a minute).
//
// No Vulkan and no Objective-C here: tests/test_metal_logic/args_refs_test.cpp runs it on a PC.
#pragma once

#include <cstdint>

namespace machlator::gfx::metal::args_refs {

// All zero (a command buffer from calloc) is the empty list. Handle: VkBuffer (a chunk with a reference is not freed, so its
// handle names it). The caller holds the ring's lock.
template <class Handle, uint32_t N>
struct List {
    Handle at[N];
    uint32_t n;

    bool full() const { return n >= N; }
    bool holds(Handle h) const {
        for (uint32_t i = 0; i < n; ++i) {
            if (at[i] == h) return true;
        }
        return false;
    }
    // True: the chunk is new here, the caller counts the reference. Never called on a full list.
    bool add(Handle h) {
        if (holds(h)) return false;
        at[n++] = h;
        return true;
    }
    // drop(handle) for each reference, once; the list is empty afterwards.
    template <class Drop>
    void give_back(Drop&& drop) {
        const uint32_t had = n;
        n = 0;
        for (uint32_t i = 0; i < had; ++i) {
            const Handle h = at[i];
            at[i] = Handle{};
            drop(h);
        }
    }
};

}  // namespace machlator::gfx::metal::args_refs
