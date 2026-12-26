#pragma once

#include <cstddef>
#include <cstdint>

namespace machlator::game::tpidrro {

// The code a read of TPIDRRO_EL0 branches to (cpu_compat.cpp): it gives Xt the address of the thread's table, kept in
// bionic's TLS_SLOT_APP, and goes back behind the read. Pure: words and addresses in, words out.
//
// One stub is eight words, on a 32-byte boundary: what runs every time (the first four) is in one cache line. Until
// 0.5.77 it was fourteen, with the address of the slow path in each. The rewritten code of a console game reads the
// register at tens of thousands of places (nxnative: 81,000 in one game), so the size counts.
//
//   0  mrs  Xt, TPIDR_EL0
//   1  ldr  Xt, [Xt, #16]           TLS_SLOT_APP
//   2  cbz  Xt, 4                   a thread that has no table yet
//   3  b    behind the read
//   4  str  x30, [sp, #-240]!       clear of the 128 bytes below sp that belong to the code (the red zone of arm64 macOS)
//   5  bl   the pool's slow path    makes the table; every other register and the flags stay
//   6  ldr  x30, [sp], #240
//   7  b    0                       the table is there now
//
// A read into x30 itself: what x30 held is gone anyway, 4 and 6 only move sp (the slow path stores at it).
//
// The slow path stands once at the start of a pool: seven words and one of padding.
//
//   0  str  x30, [sp, #-16]!
//   1  ldr  x30, 6
//   2  blr  x30                     mlr_tsd_slow: keeps every register but x30
//   3  ldr  x30, [sp], #16
//   4  ret
//   5  udf
//   6  .quad mlr_tsd_slow

constexpr size_t kStubWords = 8;
constexpr size_t kPoolHeadWords = 8;

constexpr size_t pool_words(size_t reads) { return kPoolHeadWords + reads * kStubWords; }

inline uint32_t branch_word(uintptr_t from, uintptr_t to) {
    return 0x14000000u |
           (static_cast<uint32_t>((static_cast<intptr_t>(to) - static_cast<intptr_t>(from)) >> 2) & 0x03FFFFFFu);
}

// slow_fn: the address of mlr_tsd_slow.
inline void write_pool_head(uint32_t* w, uint64_t slow_fn) {
    w[0] = 0xF81F0FFEu;  // str x30, [sp, #-16]!
    w[1] = 0x58000000u | (5u << 5) | 30u;  // ldr x30, w[6]
    w[2] = 0xD63F03C0u;  // blr x30
    w[3] = 0xF84107FEu;  // ldr x30, [sp], #16
    w[4] = 0xD65F03C0u;  // ret
    w[5] = 0;            // udf
    w[6] = static_cast<uint32_t>(slow_fn);
    w[7] = static_cast<uint32_t>(slow_fn >> 32);
}

// w: the stub's words, which run at `at`; the pool starts at `head`. read: the address of the "mrs Xt, TPIDRRO_EL0".
inline void write_stub(uint32_t* w, uintptr_t at, uintptr_t head, uintptr_t read, uint32_t t) {
    w[0] = 0xD53BD040u | t;                                    // mrs Xt, TPIDR_EL0
    w[1] = 0xF9400800u | (t << 5) | t;                         // ldr Xt, [Xt, #16]
    w[2] = 0xB4000000u | (2u << 5) | t;                        // cbz Xt, w[4]
    w[3] = branch_word(at + 12, read + 4);
    w[4] = t == 30u ? 0xD103C3FFu : 0xF8110FFEu;               // sub sp, sp, #240 : str x30, [sp, #-240]!
    w[5] = 0x80000000u | branch_word(at + 20, head);           // bl
    w[6] = t == 30u ? 0x9103C3FFu : 0xF84F07FEu;               // add sp, sp, #240 : ldr x30, [sp], #240
    w[7] = branch_word(at + 28, at);
}

}  // namespace machlator::game::tpidrro
