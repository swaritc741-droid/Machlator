// The registers of a thread a signal interrupted, between Linux's signal frame and Darwin's arm64 mcontext: what a guest's
// handler (SA_SIGINFO) reads and what it changes. A template over Linux's context, so the PC's test can run it.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace machlator::darwin {

struct DarwinMcontext64 {
    uint64_t far;  // __es
    uint32_t esr;
    uint32_t exception;
    uint64_t x[29];  // __ss
    uint64_t fp, lr, sp, pc;
    uint32_t cpsr, ss_pad;
    __uint128_t v[32];  // __ns
    uint32_t fpsr, fpcr;
};
static_assert(offsetof(DarwinMcontext64, x) == 16);
static_assert(offsetof(DarwinMcontext64, v) == 288);
static_assert(sizeof(DarwinMcontext64) == 816);

constexpr uint32_t kFrameFpsimd = 0x46508001;  // struct fpsimd_context: head 8, fpsr 4, fpcr 4, v[32]
constexpr uint32_t kFrameEsr = 0x45535201;     // struct esr_context: head 8, esr 8

// A record of the Linux signal frame (uc_mcontext.__reserved) by its magic number; null when there is none.
template <class LinuxMcontext>
uint8_t* find_frame_record(LinuxMcontext& lm, uint32_t want_magic, uint32_t min_size) {
    auto* rec = reinterpret_cast<uint8_t*>(lm.__reserved);
    for (size_t off = 0; off + 8 <= sizeof(lm.__reserved);) {
        uint32_t magic, size;
        std::memcpy(&magic, rec + off, 4);
        std::memcpy(&size, rec + off + 4, 4);
        if (magic == 0 || size == 0) return nullptr;
        if (magic == want_magic && size >= min_size) return rec + off;
        off += size;
    }
    return nullptr;
}

template <class LinuxMcontext>
void registers_to_darwin(LinuxMcontext& lm, DarwinMcontext64* mc) {
    for (int i = 0; i < 29; ++i) mc->x[i] = lm.regs[i];
    mc->fp = lm.regs[29];
    mc->lr = lm.regs[30];
    mc->sp = lm.sp;
    mc->pc = lm.pc;
    mc->cpsr = static_cast<uint32_t>(lm.pstate);
    if (const uint8_t* fpsimd = find_frame_record(lm, kFrameFpsimd, 16 + 512)) {
        std::memcpy(&mc->fpsr, fpsimd + 8, 4);
        std::memcpy(&mc->fpcr, fpsimd + 12, 4);
        std::memcpy(mc->v, fpsimd + 16, 512);
    }
}

// What the handler changed goes into the frame the kernel resumes the thread from. false: it changed nothing.
template <class LinuxMcontext>
bool registers_from_darwin(const DarwinMcontext64& before, const DarwinMcontext64& mc, LinuxMcontext* lm) {
    const bool gp = std::memcmp(&before.x, &mc.x, offsetof(DarwinMcontext64, v) - offsetof(DarwinMcontext64, x)) != 0;
    const bool fp = std::memcmp(&before.v, &mc.v, sizeof(mc.v) + 8) != 0;
    if (gp) {
        for (int i = 0; i < 29; ++i) lm->regs[i] = mc.x[i];
        lm->regs[29] = mc.fp;
        lm->regs[30] = mc.lr;
        lm->sp = mc.sp;
        lm->pc = mc.pc;
        // Only the condition flags come back; the other PSTATE bits stay the kernel's.
        lm->pstate = (lm->pstate & ~0xf0000000ull) | (mc.cpsr & 0xf0000000u);
    }
    if (fp) {
        if (uint8_t* fpsimd = find_frame_record(*lm, kFrameFpsimd, 16 + 512)) {
            std::memcpy(fpsimd + 8, &mc.fpsr, 4);
            std::memcpy(fpsimd + 12, &mc.fpcr, 4);
            std::memcpy(fpsimd + 16, mc.v, 512);
        }
    }
    return gp || fp;
}

}  // namespace machlator::darwin
