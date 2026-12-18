// Compiles runtime/graphics/metal/shaders/etc2_encode.glsl as C++ and checks it against an ETC2 RGB8A1 decoder written
// from the spec (Khronos Data Format Specification; same tables as Mesa / ANGLE / SwiftShader).
//   g++ -O2 -std=c++17 -o /tmp/etc2_test tools/etc2_encode_test.cpp && /tmp/etc2_test
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cmath>
#include <cstdlib>
typedef unsigned int uint;
struct uvec2 { uint x, y; uvec2() : x(0), y(0) {} uvec2(uint a, uint b) : x(a), y(b) {} };
static uvec2 g_tex[16];
static int min(int a, int b) { return std::min(a, b); }
static int max(int a, int b) { return std::max(a, b); }
static int clamp(int v, int lo, int hi) { return std::min(std::max(v, lo), hi); }
#include "../runtime/graphics/metal/shaders/etc2_encode.glsl"

static const int kA[8] = {2, 5, 9, 13, 18, 24, 33, 47}, kB[8] = {8, 17, 29, 42, 60, 80, 106, 183};
static int ext5(int q) { return (q << 3) | (q >> 2); }
static int cl(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }
// out[t] = RGBA, t row-major. Returns false for an encoding that is not the differential mode (would be T/H/planar).
static bool decode(uvec2 b, uint out[16]) {
    uint by[8] = {b.x & 255, (b.x >> 8) & 255, (b.x >> 16) & 255, b.x >> 24, b.y & 255, (b.y >> 8) & 255, (b.y >> 16) & 255, b.y >> 24};
    int R = by[0] >> 3, G = by[1] >> 3, B = by[2] >> 3;
    auto sx = [](int v) { return v >= 4 ? v - 8 : v; };
    int r2 = R + sx(by[0] & 7), g2 = G + sx(by[1] & 7), b2 = B + sx(by[2] & 7);
    if (r2 < 0 || r2 > 31 || g2 < 0 || g2 > 31 || b2 < 0 || b2 > 31) return false;
    int cw1 = by[3] >> 5, cw2 = (by[3] >> 2) & 7, opaque = (by[3] >> 1) & 1, flip = by[3] & 1;
    uint msb16 = (by[4] << 8) | by[5], lsb16 = (by[6] << 8) | by[7];
    for (int y = 0; y < 4; ++y) for (int x = 0; x < 4; ++x) {
        int sub = flip ? (y >= 2) : (x >= 2);
        int k = x * 4 + y;
        int msb = (msb16 >> k) & 1, lsb = (lsb16 >> k) & 1, idx = msb * 2 + lsb;
        if (!opaque && msb && !lsb) { out[y * 4 + x] = 0; continue; }
        int tb = sub ? cw2 : cw1, a = kA[tb], bb = kB[tb];
        int m = opaque ? (idx == 0 ? a : idx == 1 ? bb : idx == 2 ? -a : -bb) : (idx == 1 ? bb : idx == 3 ? -bb : 0);
        int br = ext5(sub ? r2 : R), bg = ext5(sub ? g2 : G), bl = ext5(sub ? b2 : B);
        out[y * 4 + x] = cl(br + m) | (cl(bg + m) << 8) | (cl(bl + m) << 16) | (255u << 24);
    }
    return true;
}

int main() {
    srand(1);
    double sse = 0, ks[4] = {0, 0, 0, 0}; long n = 0, kn[4] = {0, 0, 0, 0}; int bad = 0, trans_bad = 0;
    for (int it = 0; it < 200000; ++it) {
        uint src[16];
        int kind = it % 4;
        int br = rand() & 255, bg = rand() & 255, bb = rand() & 255;
        int c1r = cl(br + rand() % 81 - 40), c1g = cl(bg + rand() % 81 - 40), c1b = cl(bb + rand() % 81 - 40);  // endpoints of one texture are alike
        bool alpha = (it % 7) == 0;
        for (int t = 0; t < 16; ++t) {
            int r, g, b;
            if (kind == 0) { r = rand() & 255; g = rand() & 255; b = rand() & 255; }  // noise: worst case
            else if (kind == 1) { int f = rand() % 4; r = (br * (3 - f) + c1r * f) / 3; g = (bg * (3 - f) + c1g * f) / 3; b = (bb * (3 - f) + c1b * f) / 3; }  // a BC1 palette
            else if (kind == 2) { int v = (t % 4) * 20 + (t / 4) * 10; r = cl(br / 2 + v); g = cl(bg / 2 + v); b = cl(bb / 2 + v); }  // gradient
            else { r = br; g = bg; b = bb; }  // flat
            bool clear = alpha && (rand() % 4 == 0);
            src[t] = clear ? 0u : (uint(r) | (uint(g) << 8) | (uint(b) << 16) | (255u << 24));
            g_tex[t] = uvec2(src[t], 0);
        }
        uvec2 blk = etc2_encode_block();
        uint dec[16];
        if (!decode(blk, dec)) { ++bad; continue; }
        for (int t = 0; t < 16; ++t) {
            if ((src[t] >> 24) != (dec[t] >> 24)) { ++trans_bad; continue; }
            if ((src[t] >> 24) == 0) continue;
            for (int c = 0; c < 24; c += 8) { int d = int((src[t] >> c) & 255) - int((dec[t] >> c) & 255); sse += d * d; ++n; ks[kind] += d * d; ++kn[kind]; }
        }
    }
    double mse = sse / n;
    std::printf("blocks not in differential mode: %d, alpha mismatches: %d, PSNR over all blocks (incl. noise): %.2f dB\n", bad, trans_bad, 10 * std::log10(255.0 * 255.0 / mse));
    const char* kname[4] = {"noise", "BC1 palette, endpoints within +-40", "gradient", "flat"};
    for (int k = 0; k < 4; ++k) std::printf("  %-34s %.2f dB\n", kname[k], ks[k] ? 10 * std::log10(255.0 * 255.0 / (ks[k] / kn[k])) : 99.0);
    // flat colour must come back within the 5-bit grid
    for (int v : {0, 1, 100, 128, 255}) {
        for (int t = 0; t < 16; ++t) g_tex[t] = uvec2(uint(v) | (uint(v) << 8) | (uint(v) << 16) | (255u << 24), 0);
        uint dec[16];
        decode(etc2_encode_block(), dec);
        std::printf("flat %3d -> %3u\n", v, dec[5] & 255);
    }
    return (bad || trans_bad) ? 1 : 0;
}
