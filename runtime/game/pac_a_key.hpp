// Pointer signing with the instruction key A, for code written for a system where that key is the same in every thread or
// not in use at all.
//
// Bionic gives each new thread its own key IA (__pthread_start: prctl(PR_PAC_RESET_KEYS, PR_PAC_APIAKEY), Android 12 and
// newer); the keys IB and GA stay the process's. An address signed with IA in one thread therefore does not pass the
// check in another. Fibers do just that: The Legend of Zelda: Ocarina of Time (nxnative, 2026-12-23) signs a new fiber's
// entry with PACIA where the fiber is made and checks it with AUTIASP where it first runs, in another thread, and stopped
// there with SIGILL (FEAT_FPAC) at each start. In a Mac program (arm64, not arm64e) the key is switched off: PACIA and
// AUTIA leave the address as it is, and an instruction that checks and branches only branches. The words below do the same.
#pragma once

#include <cstdint>

namespace machlator::game::pac {

inline constexpr uint32_t kNop = 0xD503201Fu;

// The word that does what `w` does with the key IA switched off, or 0 when `w` does not use that key.
constexpr uint32_t without_key_ia(uint32_t w) {
    switch (w) {
        case 0xD503211Fu:  // PACIA1716
        case 0xD503219Fu:  // AUTIA1716
        case 0xD503231Fu:  // PACIAZ
        case 0xD503233Fu:  // PACIASP
        case 0xD503239Fu:  // AUTIAZ
        case 0xD50323BFu:  // AUTIASP
            return kNop;
        case 0xD65F0BFFu:  // RETAA
            return 0xD65F03C0u;  // RET
        default: break;
    }
    if ((w & 0xFFFFEC00u) == 0xDAC10000u) return kNop;  // PACIA / AUTIA Xd, Xn|SP
    if ((w & 0xFFFFEFE0u) == 0xDAC123E0u) return kNop;  // PACIZA / AUTIZA Xd
    // These would refuse an address that PACIA no longer signs.
    if ((w & 0xFFDFFC00u) == 0xD71F0800u) return 0xD61F0000u | (w & 0x002003E0u);  // BRAA / BLRAA Xn, Xm: BR / BLR Xn
    if ((w & 0xFFDFFC1Fu) == 0xD61F081Fu) return 0xD61F0000u | (w & 0x002003E0u);  // BRAAZ / BLRAAZ Xn: BR / BLR Xn
    return 0;
}

}  // namespace machlator::game::pac
