#pragma once

// SHA-256 with the processor's own instructions (Armv8 FEAT_SHA256), several blocks of 64 bytes at a time. The portable code
// stays in darwin_commoncrypto.cpp for a processor without them; tests/test_darwin/sha256_armv8_test.cpp runs both on the PC,
// where a model of the instructions stands in for <arm_neon.h>.

#include <arm_neon.h>

#include <cstddef>
#include <cstdint>

#if defined(__aarch64__)
#define MLR_TARGET_SHA2 __attribute__((target("sha2")))
#else
#define MLR_TARGET_SHA2
#endif

namespace machlator::darwin::cc {

// `k`: the 64 constants of FIPS 180-4. `p` need not be aligned.
MLR_TARGET_SHA2 inline void sha256_blocks_armv8(uint32_t* h, const uint8_t* p, size_t blocks, const uint32_t* k) {
    uint32x4_t abcd = vld1q_u32(h), efgh = vld1q_u32(h + 4);
    for (; blocks != 0; --blocks, p += 64) {
        const uint32x4_t abcd_before = abcd, efgh_before = efgh;
        uint32x4_t w0 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p)));
        uint32x4_t w1 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p + 16)));
        uint32x4_t w2 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p + 32)));
        uint32x4_t w3 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p + 48)));
        // Four rounds each. Unrolled in full, or clang 17 keeps the words in memory and copies them about.
#pragma clang loop unroll(full)
        for (int i = 0; i < 64; i += 4) {
            const uint32x4_t wk = vaddq_u32(w0, vld1q_u32(k + i));
            const uint32x4_t later = vsha256su1q_u32(vsha256su0q_u32(w0, w1), w2, w3);  // the words 16 rounds further on
            w0 = w1;
            w1 = w2;
            w2 = w3;
            w3 = later;
            const uint32x4_t abcd_now = abcd;
            abcd = vsha256hq_u32(abcd, efgh, wk);
            efgh = vsha256h2q_u32(efgh, abcd_now, wk);
        }
        abcd = vaddq_u32(abcd, abcd_before);
        efgh = vaddq_u32(efgh, efgh_before);
    }
    vst1q_u32(h, abcd);
    vst1q_u32(h + 4, efgh);
}

}  // namespace machlator::darwin::cc
