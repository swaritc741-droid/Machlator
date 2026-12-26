// KeptBuffer (metal_runtime_mtl4_buffers.hpp): which draws may use the buffer of the draw before, and that every
// reference taken is given back.
#include "graphics/metal/metal_runtime_mtl4_buffers.hpp"

#include <cstdio>

using machlator::gfx::metal::mtl4::KeptBuffer;

static int g_checks = 0, g_failed = 0;
#define CHECK(c) (++g_checks, (c) ? (void)0 : (void)(++g_failed, std::printf("FAILED line %d: %s\n", __LINE__, #c)))

struct Buffer {
    int refs = 0;
};
static void release(Buffer* b) { --b->refs; }

int main() {
    Buffer a{1}, b{1};
    KeptBuffer<Buffer> k{};
    CHECK(!k.holds(0, 0, 0));  // a new encoder is all zeros
    k.drop(&release);
    k.keep(&a, 0x1000, 0x100, 7, &release);
    CHECK(k.holds(0x1000, 0x100, 7) && k.holds(0x10ff, 1, 7) && k.holds(0x1040, 0, 7));
    CHECK(!k.holds(0x1000, 0x101, 7) && !k.holds(0x10ff, 2, 7) && !k.holds(0x1100, 0, 7) && !k.holds(0xfff, 1, 7));
    CHECK(!k.holds(0x1010, ~0ull, 7));  // no overflow
    CHECK(!k.holds(0x1000, 1, 8));      // a buffer came or went since
    k.keep(&b, 0x2000, 0x10, 8, &release);
    CHECK(a.refs == 0 && b.refs == 1 && k.holds(0x2000, 0x10, 8) && !k.holds(0x1000, 1, 8));
    b.refs = 2;  // found again after a change: the same buffer, one more reference
    k.keep(&b, 0x2000, 0x10, 9, &release);
    CHECK(b.refs == 1 && k.holds(0x2008, 8, 9));
    k.drop(&release);
    k.drop(&release);
    CHECK(b.refs == 0 && !k.holds(0x2008, 8, 9));
    std::printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
