#pragma once

// Darwin's x86-64 mcontext and the conversion of the guest registers around a signal handler
// (tests/test_darwin/x86_signal_registers_test.cpp).

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "../x86/guest.hpp"

namespace machlator::darwin {

// Darwin's x86-64 mcontext (i386/_mcontext.h): exception, thread and floating point state.
struct DarwinMcontextX86 {
    uint16_t trapno, cpu;
    uint32_t err;
    uint64_t faultvaddr;
    uint64_t rax, rbx, rcx, rdx, rdi, rsi, rbp, rsp, r8, r9, r10, r11, r12, r13, r14, r15, rip, rflags, cs, fs, gs;
    int32_t fpu_reserved[2];
    uint16_t fcw, fsw;
    uint8_t ftw, rsrv1;
    uint16_t fop;
    uint32_t ip;
    uint16_t fpu_cs, rsrv2;
    uint32_t dp;
    uint16_t fpu_ds, rsrv3;
    uint32_t mxcsr, mxcsrmask;
    uint8_t stmm[8][16];
    uint8_t xmm[16][16];
    uint8_t rsrv4[96];
    int32_t reserved1;
    uint32_t pad;
};
static_assert(offsetof(DarwinMcontextX86, rax) == 16 && offsetof(DarwinMcontextX86, fpu_reserved) == 184);
static_assert(offsetof(DarwinMcontextX86, xmm) == 352 && sizeof(DarwinMcontextX86) == 712);

// rax, rbx, rcx, rdx, rdi, rsi, rbp, rsp in the processor's numbering, then r8 .. r15
inline constexpr int kX86Order[16] = {0, 3, 1, 2, 7, 6, 5, 4, 8, 9, 10, 11, 12, 13, 14, 15};
inline void registers_to_darwin(const x86::Registers& r, DarwinMcontextX86* mc) {
    for (int i = 0; i < 16; ++i) (&mc->rax)[i] = r.gpr[kX86Order[i]];
    mc->rip = r.rip;
    mc->rflags = r.rflags;
    mc->cs = 0x2b;
    mc->fcw = r.fcw;
    mc->fsw = r.fsw;
    mc->mxcsr = r.mxcsr;
    mc->mxcsrmask = 0xffff;
    std::memcpy(mc->xmm, r.xmm, sizeof r.xmm);
}
inline void registers_from_darwin(const DarwinMcontextX86& mc, x86::Registers* r) {
    for (int i = 0; i < 16; ++i) r->gpr[kX86Order[i]] = (&mc.rax)[i];
    r->rip = mc.rip;
    r->rflags = mc.rflags;
    r->fcw = mc.fcw;
    r->fsw = mc.fsw;
    r->mxcsr = mc.mxcsr;
    std::memcpy(r->xmm, mc.xmm, sizeof r->xmm);
}

}  // namespace machlator::darwin
