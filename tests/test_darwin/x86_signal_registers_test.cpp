// x86 registers_from_darwin must carry back fcw/fsw changed by a guest signal handler, not only gpr/rip/rflags/
// mxcsr/xmm. The production conversion is asked through runtime/darwin/signal_registers_x86.hpp.

#include "../../runtime/darwin/signal_registers_x86.hpp"

#include <cstdio>

namespace {

int g_failed = 0;

void eq(const char* what, unsigned long long got, unsigned long long want) {
    if (got != want) {
        ++g_failed;
        std::printf("FAIL %s: got 0x%llx, want 0x%llx\n", what, got, want);
    }
}

}  // namespace

int main() {
    using machlator::darwin::DarwinMcontextX86;
    using machlator::darwin::registers_from_darwin;
    using machlator::darwin::registers_to_darwin;
    using machlator::x86::Registers;

    Registers before{};
    for (int i = 0; i < 16; ++i) before.gpr[i] = 0x1000 + i;
    before.rip = 0x401234;
    before.rflags = 0x202;
    before.mxcsr = 0x1f80;
    before.fcw = 0x027f;
    before.fsw = 0x0000;
    for (int i = 0; i < 16; ++i)
        for (int j = 0; j < 16; ++j) before.xmm[i][j] = static_cast<unsigned char>(i * 16 + j);

    DarwinMcontextX86 mc{};
    registers_to_darwin(before, &mc);
    // What a handler's fnstcw/fnstsw would change in the ucontext it received.
    mc.fcw = 0x037f;
    mc.fsw = 0xabcd;

    Registers after = before;
    registers_from_darwin(mc, &after);

    eq("fcw a handler changed comes back", after.fcw, mc.fcw);
    eq("fsw a handler changed comes back", after.fsw, mc.fsw);
    eq("the integer state still comes back", after.rip, mc.rip);
    eq("mxcsr still comes back", after.mxcsr, mc.mxcsr);

    std::printf(g_failed ? "x86 signal registers: FAILED (%d)\n" : "x86 signal registers: OK\n", g_failed);
    return g_failed ? 1 : 0;
}
