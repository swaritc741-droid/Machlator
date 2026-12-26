#pragma once
// The buffer an encoder's last indexed draw read its indices from (metal_runtime_mtl4.inl; test:
// tests/test_metal_logic/mtl4_buffers_test.cpp). Metal 4 names an index buffer by its address alone, and a console's game
// has the meshes of a frame in a few large pools: draw after draw lies in the same buffer, so it is looked up once.

#include <cstdint>

namespace machlator::gfx::metal::mtl4 {

// Plain data: it lives in an encoder object, which comes zeroed and runs no destructor. drop() gives the buffer back.
template <class Buffer>
struct KeptBuffer {
    Buffer* buf = nullptr;  // +1
    uint64_t base = 0, size = 0;
    uint64_t gen = 0;  // the state of the table of buffers it was found in

    // Whether [addr, addr + len) lies in it as the table stands now (`now`): a buffer made since may hold the range better.
    bool holds(uint64_t addr, uint64_t len, uint64_t now) const {
        return buf && gen == now && addr >= base && addr - base < size && len <= size - (addr - base);
    }
    template <class Release>
    void drop(Release&& release) {
        if (Buffer* b = buf) {
            *this = {};
            release(b);
        }
    }
    // `found` (+1) lies at found_base; taken over.
    template <class Release>
    void keep(Buffer* found, uint64_t found_base, uint64_t found_size, uint64_t now, Release&& release) {
        Buffer* const old = buf;
        *this = {found, found_base, found_size, now};
        if (old) release(old);
    }
};

}  // namespace machlator::gfx::metal::mtl4
