// Stands in for <arm_neon.h> on a PC: the few instructions of runtime/darwin/sha256_armv8.hpp, written from the pseudocode
// of the Arm Architecture Reference Manual (SHA256hash(), SHA256SU0, SHA256SU1), lane by lane.
#pragma once

#include <cstdint>
#include <cstring>

struct uint32x4_t {
    uint32_t v[4];
};
struct uint8x16_t {
    uint8_t v[16];
};

namespace sha_model {
inline uint32_t ror(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
// Four rounds. x = {a, b, c, d}, y = {e, f, g, h}, lowest lane first.
inline uint32x4_t hash(uint32x4_t x, uint32x4_t y, uint32x4_t w, bool part1) {
    for (int e = 0; e < 4; ++e) {
        const uint32_t choose = ((y.v[1] ^ y.v[2]) & y.v[0]) ^ y.v[2];
        const uint32_t majority = (x.v[0] & x.v[1]) | ((x.v[0] | x.v[1]) & x.v[2]);
        const uint32_t t = y.v[3] + (ror(y.v[0], 6) ^ ror(y.v[0], 11) ^ ror(y.v[0], 25)) + choose + w.v[e];
        x.v[3] += t;
        y.v[3] = t + (ror(x.v[0], 2) ^ ror(x.v[0], 13) ^ ror(x.v[0], 22)) + majority;
        // Y:X, 256 bits, turned left by 32
        const uint32_t top = y.v[3], middle = x.v[3];
        for (int i = 3; i > 0; --i) {
            x.v[i] = x.v[i - 1];
            y.v[i] = y.v[i - 1];
        }
        x.v[0] = top;
        y.v[0] = middle;
    }
    return part1 ? x : y;
}
}  // namespace sha_model

inline uint32x4_t vld1q_u32(const uint32_t* p) {
    uint32x4_t r;
    std::memcpy(&r, p, 16);
    return r;
}
inline void vst1q_u32(uint32_t* p, uint32x4_t a) { std::memcpy(p, &a, 16); }
inline uint8x16_t vld1q_u8(const uint8_t* p) {
    uint8x16_t r;
    std::memcpy(&r, p, 16);
    return r;
}
inline uint8x16_t vrev32q_u8(uint8x16_t a) {
    uint8x16_t r;
    for (int i = 0; i < 16; ++i) r.v[i] = a.v[(i & ~3) + 3 - (i & 3)];
    return r;
}
inline uint32x4_t vreinterpretq_u32_u8(uint8x16_t a) {
    uint32x4_t r;
    std::memcpy(&r, &a, 16);
    return r;
}
inline uint32x4_t vaddq_u32(uint32x4_t a, uint32x4_t b) {
    for (int i = 0; i < 4; ++i) a.v[i] += b.v[i];
    return a;
}
inline uint32x4_t vsha256hq_u32(uint32x4_t abcd, uint32x4_t efgh, uint32x4_t wk) { return sha_model::hash(abcd, efgh, wk, true); }
inline uint32x4_t vsha256h2q_u32(uint32x4_t efgh, uint32x4_t abcd, uint32x4_t wk) { return sha_model::hash(abcd, efgh, wk, false); }
inline uint32x4_t vsha256su0q_u32(uint32x4_t d, uint32x4_t n) {
    const uint32_t t[4] = {d.v[1], d.v[2], d.v[3], n.v[0]};
    for (int i = 0; i < 4; ++i) d.v[i] += sha_model::ror(t[i], 7) ^ sha_model::ror(t[i], 18) ^ (t[i] >> 3);
    return d;
}
inline uint32x4_t vsha256su1q_u32(uint32x4_t d, uint32x4_t n, uint32x4_t m) {
    const uint32_t t0[4] = {n.v[1], n.v[2], n.v[3], m.v[0]};
    for (int i = 0; i < 4; ++i) {
        const uint32_t x = i < 2 ? m.v[2 + i] : d.v[i - 2];  // the upper two from the lower two just made
        d.v[i] += (sha_model::ror(x, 17) ^ sha_model::ror(x, 19) ^ (x >> 10)) + t0[i];
    }
    return d;
}
