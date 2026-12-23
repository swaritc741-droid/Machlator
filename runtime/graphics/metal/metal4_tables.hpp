#pragma once
// Metal 4's argument tables and addresses, without the graphics library (metal_runtime_mtl4.inl uses it; test:
// tests/test_metal_logic/metal4_tables_test.cpp).
//
// Metal 4 has no setBuffer: on its encoders. A program writes GPU addresses and resource ids into an argument table,
// names the table on the encoder, and each draw or dispatch reads what the table holds at that moment. Index buffers
// and indirect arguments are plain addresses as well. The encoders of this runtime work with buffer objects and a table
// of their own (StageArgs), so both are translated right before a draw.

#include <cstdint>
#include <iterator>

namespace machlator::gfx::metal::mtl4 {

constexpr uint32_t kTableBuffers = 31;   // Metal: maxBufferBindCount <= 31
constexpr uint32_t kTableTextures = 128;
constexpr uint32_t kTableSamplers = 16;
constexpr uint64_t kFirstTextureId = 0x10000001ULL;  // MlrMTLTexture::gpu_id of slot 0
constexpr uint64_t kFirstSamplerId = 0x20000001ULL;

struct TableState {
    uint64_t version = 1;  // grows with every change: an encoder that has seen it has nothing to copy
    uint32_t buffers = 0, textures = 0, samplers = 0;  // one past the highest index ever set
    uint64_t addr[kTableBuffers]{};
    uint64_t stride[kTableBuffers]{};  // 0 = the pipeline's own
    uint32_t tex[kTableTextures]{};    // bindless slots, 0 = the empty texture
    uint32_t smp[kTableSamplers]{};

    void set_address(uint64_t a, uint64_t i) {
        if (i >= kTableBuffers) return;
        if (i >= buffers) buffers = static_cast<uint32_t>(i) + 1;
        if (addr[i] == a) return;
        addr[i] = a;
        ++version;
    }
    // MTLAttributeStrideStatic (all ones) = the stride of the pipeline's vertex descriptor.
    void set_address_stride(uint64_t a, uint64_t s, uint64_t i) {
        if (i >= kTableBuffers) return;
        set_address(a, i);
        if (s == ~0ULL) s = 0;
        if (stride[i] == s) return;
        stride[i] = s;
        ++version;
    }
    void set_texture(uint64_t id, uint64_t i) {
        if (i >= kTableTextures) return;
        set_slot(tex, textures, slot_of(id, kFirstTextureId), i);
    }
    void set_sampler(uint64_t id, uint64_t i) {
        if (i >= kTableSamplers) return;
        set_slot(smp, samplers, slot_of(id, kFirstSamplerId), i);
    }

private:
    static uint32_t slot_of(uint64_t id, uint64_t first) { return id >= first ? static_cast<uint32_t>(id - first) : 0u; }
    void set_slot(uint32_t* to, uint32_t& n, uint32_t slot, uint64_t i) {
        if (i >= n) n = static_cast<uint32_t>(i) + 1;
        if (to[i] == slot) return;
        to[i] = slot;
        ++version;
    }
};

// Writes the table into a stage's arguments. True: something the shaders read from the uploaded copy changed (the first
// `inline_buffers` addresses travel with every draw and need none). What the table never set stays as it is.
template <typename Args>
bool copy_table(const TableState& t, Args& a, uint32_t inline_buffers) {
    bool dirty = false;
    for (uint32_t i = 0; i < t.buffers; ++i) {
        if (a.buffers[i] == t.addr[i]) continue;
        a.buffers[i] = t.addr[i];
        if (i >= inline_buffers) dirty = true;
    }
    for (uint32_t i = 0; i < t.textures; ++i) {
        uint32_t& to = a.texture(i);
        if (to == t.tex[i]) continue;
        to = t.tex[i];
        dirty = true;
    }
    for (uint32_t i = 0; i < t.samplers; ++i) {
        if (a.samplers[i] == t.smp[i]) continue;
        a.samplers[i] = t.smp[i];
        dirty = true;
    }
    return dirty;
}

// The range of `ranges` (start -> something with a `size`) that holds [addr, addr + len). Ranges may overlap: a program
// lays several buffers over one piece of memory, and the nearest start below the address may belong to one that ends too
// early. Without a range that holds all of it, the one that reaches furthest past `addr`; end() when none holds `addr`.
template <typename Map>
typename Map::const_iterator range_holding(const Map& ranges, uint64_t addr, uint64_t len) {
    constexpr int kSteps = 64;  // how many starts below the address are looked at
    auto best = ranges.end();
    uint64_t best_end = addr;
    auto it = ranges.upper_bound(addr);
    for (int i = 0; i < kSteps && it != ranges.begin(); ++i) {
        --it;
        const uint64_t end = it->first + it->second.size;
        if (end <= best_end) continue;
        best = it;
        best_end = end;
        if (end - addr >= len) break;
    }
    return best;
}

// The buffer an address lies in, held (+1 from `find`) until the command is recorded, and where in it the address lies.
// `find(off)` runs in the body, after both members have their initial values: called from buf's initializer, its answer
// for `off` was wiped by off's own "= 0", and every indexed or indirect draw read from the start of the buffer (Mario
// Kart 8's full-screen passes got six zero indices: a black picture, 0.5.61 - 0.5.66).
template <class Buffer, void (*Release)(void*)>
struct HeldAt {
    Buffer* buf = nullptr;
    uint64_t off = 0;
    template <class Find>
    explicit HeldAt(Find&& find) {
        uint64_t at = 0;
        buf = find(at);
        off = buf ? at : 0;
    }
    ~HeldAt() {
        if (buf) Release(buf);
    }
    HeldAt(const HeldAt&) = delete;
    HeldAt& operator=(const HeldAt&) = delete;
};

}  // namespace machlator::gfx::metal::mtl4
