#pragma once

#include <cstddef>
#include <cstdint>

namespace machlator::game::atomics {

// The code an atomic instruction of the game branches to where GPU memory is uncached (core/uncached_memory.hpp,
// uncached_atomics.cpp). It asks the table of regions about the address; nearly always the answer is no, and the instruction
// itself runs. Pure: words and addresses in, words out. Every register and the flags stay as the instruction leaves them.
//
//    0  sub   sp, sp, #160           clear of the 128 bytes below sp that belong to the code (the red zone of arm64 macOS)
//    1  stp   x16, x17, [sp]
//    2  ubfx  x16, Xn, #21, #27      the region of the address
//    3  ldr   x17, the table         a literal at the start of the pool
//    4  ldrb  w16, [x17, x16]
//    5  cbnz  w16, 10
//    6  ldp   x16, x17, [sp]
//    7  add   sp, sp, #160
//    8  the instruction
//    9  b     behind it in the game
//   10  str   x30, [sp, #16]
//   11  ldr   x17, the slow path     a literal at the start of the pool
//   12  blr   x17                    mlr_atomic_slow: finds the instruction at x30 - 20
//   13  ldr   x30, [sp, #16]
//   14  ldp   x16, x17, [sp]
//   15  add   sp, sp, #160
//   16  b     behind it in the game
//   17  udf
//
// The slow path writes a result for x16, x17 or x30 where 13 and 14 read them.

constexpr size_t kStubWords = 18;
constexpr size_t kPoolHeadWords = 4;  // .quad the table, .quad mlr_atomic_slow
constexpr size_t kInstructionWord = 8, kReturnWord = 13;
// The literals are in reach (1 MiB) of every stub of a pool this size.
constexpr size_t kMaxStubs = 8192;

constexpr size_t pool_words(size_t stubs) { return kPoolHeadWords + stubs * kStubWords; }

inline void write_pool_head(uint32_t* w, uint64_t table, uint64_t slow_fn) {
    w[0] = static_cast<uint32_t>(table);
    w[1] = static_cast<uint32_t>(table >> 32);
    w[2] = static_cast<uint32_t>(slow_fn);
    w[3] = static_cast<uint32_t>(slow_fn >> 32);
}

inline uint32_t branch_word(uintptr_t from, uintptr_t to) {
    return 0x14000000u |
           (static_cast<uint32_t>((static_cast<intptr_t>(to) - static_cast<intptr_t>(from)) >> 2) & 0x03FFFFFFu);
}

// w: the stub's words, which run at `at`; the pool starts at `head`. site: the address of the instruction in the game.
inline void write_stub(uint32_t* w, uintptr_t at, uintptr_t head, uintptr_t site, uint32_t instruction) {
    const auto literal = [&](size_t word, uintptr_t from) {  // ldr x17, <literal>
        const auto off = static_cast<int64_t>(from) - static_cast<int64_t>(at + word * 4);
        return 0x58000000u | ((static_cast<uint32_t>(off >> 2) & 0x7FFFFu) << 5) | 17u;
    };
    const uint32_t rn = (instruction >> 5) & 31u;
    w[0] = 0xD10283FFu;                    // sub sp, sp, #160
    w[1] = 0xA90047F0u;                    // stp x16, x17, [sp]
    w[2] = 0xD355BC10u | (rn << 5);        // ubfx x16, Xn, #21, #27
    w[3] = literal(3, head);
    w[4] = 0x38706A30u;                    // ldrb w16, [x17, x16]
    w[5] = 0x35000000u | (5u << 5) | 16u;  // cbnz w16, w[10]
    w[6] = 0xA94047F0u;                    // ldp x16, x17, [sp]
    w[7] = 0x910283FFu;                    // add sp, sp, #160
    w[8] = instruction;
    w[9] = branch_word(at + 36, site + 4);
    w[10] = 0xF9000BFEu;                   // str x30, [sp, #16]
    w[11] = literal(11, head + 8);
    w[12] = 0xD63F0220u;                   // blr x17
    w[13] = 0xF9400BFEu;                   // ldr x30, [sp, #16]
    w[14] = 0xA94047F0u;                   // ldp x16, x17, [sp]
    w[15] = 0x910283FFu;                   // add sp, sp, #160
    w[16] = branch_word(at + 64, site + 4);
    w[17] = 0;                             // udf
}

// Whether word `i` of the `n` words at `code` stands among instructions. One word of about 900 looks like an atomic, and
// hand-written code may keep its tables of constants between the functions (ciphers, codecs) without saying so: a branch
// written over a constant would spoil it. A quarter of all words are no instructions of ours (bits 28-25 below 4), so a table shows in the
// 16 words before and behind; the 160,000 atomics of six Mac programs have no such neighbour. `is_data(j)`: word j is known to
// be data, which says nothing.
template <class IsData>
bool among_code(const uint32_t* code, size_t n, size_t i, IsData is_data) {
    constexpr size_t kNear = 16;
    for (size_t j = i > kNear ? i - kNear : 0; j < n && j <= i + kNear; ++j) {
        if (((code[j] >> 25) & 15u) < 4 && !is_data(j)) return false;
    }
    return true;
}

}  // namespace machlator::game::atomics
