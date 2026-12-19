// Compiles runtime/graphics/metal/shaders/eac_encode.glsl as C++ and checks it against an EAC R11 (unsigned) decoder
// written from the Khronos Data Format Specification (EAC section: block layout, table 133, decode rule).
//   g++ -O2 -std=c++17 -o /tmp/eac_test tools/eac_encode_test.cpp && /tmp/eac_test
#include <cmath>
#include <initializer_list>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
typedef unsigned int uint;
struct uvec2 { uint x, y; uvec2() : x(0), y(0) {} uvec2(uint a, uint b) : x(a), y(b) {} };
#include "../runtime/graphics/metal/shaders/eac_encode.glsl"

// Decoded 8-bit value of each texel, row-major. Layout per the spec: byte 0 base, byte 1 multiplier<<4|table, 48 bits
// of 3-bit indices, texel a first (down the columns), most significant bits first.
static void decode(uvec2 b, int out[16]) {
    uint by[8] = {b.x & 255, (b.x >> 8) & 255, (b.x >> 16) & 255, b.x >> 24, b.y & 255, (b.y >> 8) & 255, (b.y >> 16) & 255, b.y >> 24};
    int base = by[0], mult = by[1] >> 4, tbl = by[1] & 15;
    uint64_t bits = 0;
    for (int i = 2; i < 8; ++i) bits = (bits << 8) | by[i];
    for (int j = 0; j < 16; ++j) {
        int idx = int((bits >> (45 - 3 * j)) & 7);
        int x = j / 4, y = j % 4;
        int v = base * 8 + 4 + kEacMod[tbl * 8 + idx] * (mult ? mult * 8 : 1);
        v = v < 0 ? 0 : v > 2047 ? 2047 : v;
        out[y * 4 + x] = int(std::lround(v * 255.0 / 2047.0));
    }
}

int main() {
    srand(1);
    double sse[4] = {0, 0, 0, 0}; long n[4] = {0, 0, 0, 0}; int worst = 0;
    for (int it = 0; it < 200000; ++it) {
        int kind = it % 4, lo = rand() & 255, hi = rand() & 255;
        if (lo > hi) { int t = lo; lo = hi; hi = t; }
        for (int t = 0; t < 16; ++t) {
            int v;
            if (kind == 0) v = rand() & 255;                                  // noise
            else if (kind == 1) v = lo + (hi - lo) * (rand() % 8) / 7;        // BC4-like: 8 levels between 2 endpoints
            else if (kind == 2) v = lo + (hi - lo) * ((t % 4) + (t / 4)) / 6; // gradient
            else v = lo;                                                      // flat
            e_v[t] = uint(v);
        }
        int dec[16];
        decode(eac_encode_block(), dec);
        for (int t = 0; t < 16; ++t) {
            int d = int(e_v[t]) - dec[t];
            sse[kind] += d * d; ++n[kind];
            if (kind == 3 && std::abs(d) > worst) worst = std::abs(d);
        }
    }
    const char* name[4] = {"noise", "BC4-like (8 levels)", "gradient", "flat"};
    for (int k = 0; k < 4; ++k) std::printf("  %-22s %.2f dB\n", name[k], sse[k] ? 10 * std::log10(255.0 * 255.0 / (sse[k] / n[k])) : 99.0);
    std::printf("flat blocks: worst error %d\n", worst);
    for (int v : {0, 1, 100, 128, 254, 255}) {
        for (int t = 0; t < 16; ++t) e_v[t] = uint(v);
        int dec[16];
        decode(eac_encode_block(), dec);
        std::printf("flat %3d -> %3d\n", v, dec[5]);
    }
    return worst > 1 ? 1 : 0;
}
