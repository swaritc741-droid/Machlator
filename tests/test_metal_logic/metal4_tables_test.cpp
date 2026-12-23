// Tests of runtime/graphics/metal/metal4_tables.hpp: argument tables copied into a stage's arguments, buffers by address.

#include "graphics/metal/metal4_tables.hpp"

#include <cstdio>
#include <map>

using namespace machlator::gfx::metal::mtl4;

namespace {

int g_failed = 0, g_checks = 0;
void check(bool ok, int line) {
    ++g_checks;
    if (ok) return;
    std::printf("FAIL line %d\n", line);
    ++g_failed;
}
#define CHECK(x) check((x), __LINE__)

struct Args {  // the shape of StageArgs
    uint64_t buffers[32]{};
    uint32_t textures[64]{};
    uint32_t samplers[16]{};
    uint32_t textures_hi[64]{};
    uint32_t& texture(uint64_t i) { return i < 64 ? textures[i] : textures_hi[i - 64]; }
};
constexpr uint32_t kInline = 8;

void setters() {
    TableState t;
    const uint64_t v0 = t.version;
    t.set_address(0x1000, 3);
    CHECK(t.version != v0 && t.buffers == 4 && t.addr[3] == 0x1000);
    const uint64_t v1 = t.version;
    t.set_address(0x1000, 3);
    CHECK(t.version == v1);  // nothing new
    t.set_address_stride(0x1000, 24, 3);
    CHECK(t.version != v1 && t.stride[3] == 24);
    t.set_address_stride(0x1000, ~0ULL, 3);
    CHECK(t.stride[3] == 0);  // the pipeline's own
    t.set_address(1, 31);  // past the table
    t.set_address_stride(1, 1, 400);
    t.set_texture(kFirstTextureId, 128);
    t.set_sampler(kFirstSamplerId, 16);
    CHECK(t.buffers == 4 && t.textures == 0 && t.samplers == 0);
    t.set_texture(kFirstTextureId + 7, 127);
    CHECK(t.textures == 128 && t.tex[127] == 7);
    t.set_texture(0, 127);  // no texture
    CHECK(t.tex[127] == 0);
    t.set_sampler(kFirstSamplerId + 2, 0);
    CHECK(t.samplers == 1 && t.smp[0] == 2);
}

void copies() {
    TableState t;
    Args a;
    a.buffers[9] = 0x77;  // set some other way: the table never touched it
    t.set_address(0x1000, 0);
    CHECK(!copy_table(t, a, kInline));  // travels with the draw
    CHECK(a.buffers[0] == 0x1000 && a.buffers[9] == 0x77);
    t.set_address(0x2000, kInline);
    CHECK(copy_table(t, a, kInline));
    CHECK(a.buffers[kInline] == 0x2000);
    CHECK(!copy_table(t, a, kInline));  // the same again
    t.set_texture(kFirstTextureId + 5, 1);
    t.set_texture(kFirstTextureId + 6, 70);
    CHECK(copy_table(t, a, kInline));
    CHECK(a.textures[1] == 5 && a.textures_hi[6] == 6 && a.textures[0] == 0);
    t.set_sampler(kFirstSamplerId + 3, 2);
    CHECK(copy_table(t, a, kInline));
    CHECK(a.samplers[2] == 3);
    t.set_address(0, 0);  // taken away
    CHECK(!copy_table(t, a, kInline));
    CHECK(a.buffers[0] == 0);
    // Another table over the same arguments: only what it set.
    TableState u;
    u.set_address(0x3000, 1);
    CHECK(!copy_table(u, a, kInline));
    CHECK(a.buffers[1] == 0x3000 && a.buffers[kInline] == 0x2000);
}

struct Range {
    uint64_t size;
};
using Ranges = std::map<uint64_t, Range>;
uint64_t holding(const Ranges& r, uint64_t addr, uint64_t len) {
    const auto it = range_holding(r, addr, len);
    return it == r.end() ? 0 : it->first;
}

void ranges() {
    const Ranges r{{0x1000, {0x1000}}, {0x4000, {0x100}}};
    CHECK(holding(r, 0x1000, 1) == 0x1000);
    CHECK(holding(r, 0x1fff, 1) == 0x1000);
    CHECK(holding(r, 0x2000, 1) == 0);  // one past the end
    CHECK(holding(r, 0xfff, 1) == 0);
    CHECK(holding(r, 0x4080, 0x80) == 0x4000);
    CHECK(holding(r, 0x4080, 0x1000) == 0x4000);  // longer than the buffer: the best there is
    CHECK(holding({}, 0x1000, 1) == 0);
    // Overlapping buffers over one pool: 0x10000 .. 0x30000 in pieces, a small one inside.
    const Ranges o{{0x10000, {0x10000}}, {0x18000, {0x18000}}, {0x1a000, {0x100}}};
    CHECK(holding(o, 0x1a000, 0x80) == 0x1a000);
    CHECK(holding(o, 0x1a000, 0x200) == 0x18000);   // the small one ends too early
    CHECK(holding(o, 0x1a200, 1) == 0x18000);       // past the small one
    CHECK(holding(o, 0x17000, 0x2000) == 0x10000);
    CHECK(holding(o, 0x1f000, 0x2000) == 0x18000);
    CHECK(holding(o, 0x2ffff, 1) == 0x18000);
    CHECK(holding(o, 0x30000, 1) == 0);
}

int g_released = 0;
void release(void*) { ++g_released; }
void held_buffer() {
    struct Buffer { int id; } b{7};
    {
        const HeldAt<Buffer, &release> h([&](uint64_t& off) { off = 0x9200; return &b; });
        CHECK(h.buf == &b);
        CHECK(h.off == 0x9200);  // the offset the search found, not the member's initial 0
        CHECK(g_released == 0);
    }
    CHECK(g_released == 1);
    {
        const HeldAt<Buffer, &release> none([](uint64_t& off) { off = 5; return static_cast<Buffer*>(nullptr); });
        CHECK(!none.buf && none.off == 0);
    }
    CHECK(g_released == 1);
}

}  // namespace

int main() {
    setters();
    copies();
    ranges();
    held_buffer();
    std::printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
