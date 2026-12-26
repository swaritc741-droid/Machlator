// The registers a guest's signal handler sees and changes (runtime/darwin/signal_registers.hpp), on a made-up Linux frame.
#include <cstdio>

#include "darwin/signal_registers.hpp"

using namespace machlator::darwin;

namespace {
struct Frame {  // struct sigcontext of arm64 Linux
    uint64_t fault_address, regs[31], sp, pc, pstate;
    alignas(16) uint8_t __reserved[4096];
};
int g_bad = 0;
#define CHECK(c) do { if (!(c)) { std::printf("%d: %s\n", __LINE__, #c); ++g_bad; } } while (0)

void put32(uint8_t* p, uint32_t v) { std::memcpy(p, &v, 4); }

Frame made_up(bool simd) {
    Frame f{};
    for (int i = 0; i < 31; ++i) f.regs[i] = 0x1000 + i;
    f.sp = 0x7000; f.pc = 0x8000; f.pstate = 0x60001000;
    uint8_t* r = f.__reserved;
    put32(r, kFrameEsr); put32(r + 4, 16); r += 16;
    if (simd) {
        put32(r, kFrameFpsimd); put32(r + 4, 528); put32(r + 8, 0x11); put32(r + 12, 0x22);
        for (int i = 0; i < 512; ++i) r[16 + i] = static_cast<uint8_t>(i * 7);
    }
    return f;
}
}  // namespace

int main() {
    {   // read
        Frame f = made_up(true);
        DarwinMcontext64 mc{};
        registers_to_darwin(f, &mc);
        CHECK(mc.x[0] == 0x1000 && mc.x[28] == 0x101c && mc.fp == 0x101d && mc.lr == 0x101e);
        CHECK(mc.sp == 0x7000 && mc.pc == 0x8000 && mc.cpsr == 0x60001000 && mc.fpsr == 0x11 && mc.fpcr == 0x22);
        CHECK(std::memcmp(mc.v, f.__reserved + 32, 512) == 0);
    }
    {   // untouched: the frame stays as it is
        Frame f = made_up(true);
        const Frame was = f;
        DarwinMcontext64 mc{};
        registers_to_darwin(f, &mc);
        CHECK(!registers_from_darwin(mc, mc, &f));
        CHECK(std::memcmp(&f, &was, sizeof f) == 0);
    }
    {   // a collector moved the object x19 points at: that register alone changes
        Frame f = made_up(true), want = f;
        DarwinMcontext64 mc{};
        registers_to_darwin(f, &mc);
        const DarwinMcontext64 before = mc;
        mc.x[19] = want.regs[19] = 0xabcdef0;
        CHECK(registers_from_darwin(before, mc, &f));
        CHECK(std::memcmp(&f, &want, sizeof f) == 0);
    }
    {   // pc, lr, flags: the condition flags alone come back from cpsr
        Frame f = made_up(true);
        DarwinMcontext64 mc{};
        registers_to_darwin(f, &mc);
        const DarwinMcontext64 before = mc;
        mc.pc = 0x9000; mc.lr = 0x9100; mc.cpsr = 0x9000000f;
        CHECK(registers_from_darwin(before, mc, &f));
        CHECK(f.pc == 0x9000 && f.regs[30] == 0x9100 && f.pstate == 0x90001000);
    }
    {   // a vector register alone; and a frame without that record is left alone
        Frame f = made_up(true);
        DarwinMcontext64 mc{};
        registers_to_darwin(f, &mc);
        const DarwinMcontext64 before = mc;
        mc.v[31] = 5;
        CHECK(registers_from_darwin(before, mc, &f));
        CHECK(f.__reserved[32 + 31 * 16] == 5 && f.regs[5] == 0x1005);
        Frame g = made_up(false);
        const Frame was = g;
        CHECK(registers_from_darwin(before, mc, &g));
        CHECK(std::memcmp(&g, &was, sizeof g) == 0);
    }
    std::printf("Signal registers test: %s\n", g_bad ? "FAIL" : "PASS");
    return g_bad ? 1 : 0;
}
