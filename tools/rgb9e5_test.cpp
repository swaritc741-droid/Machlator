// Compiles runtime/graphics/metal/shaders/rgb9e5.glsl as C++ and checks the packing against the Vulkan decode rule
// (value = mantissa * 2^(exp - 15 - 9)).  g++ -O2 -std=c++17 -o /tmp/e5 tools/rgb9e5_test.cpp && /tmp/e5
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdlib>
typedef unsigned int uint;
struct uvec2 { uint x, y; };
struct vec2 { float x, y; };
struct vec3 { float x, y, z; vec3(float a) : x(a), y(a), z(a) {} vec3(float a, float b, float c) : x(a), y(b), z(c) {} vec3(vec2 v, float c) : x(v.x), y(v.y), z(c) {} };
struct uvec3 { uint x, y, z; };
static float half_to_float(uint h) {
    int s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
    float v = e == 0 ? std::ldexp(float(m), -24) : e == 31 ? (m ? NAN : INFINITY) : std::ldexp(float(1024 + m), e - 25);
    return s ? -v : v;
}
static vec2 unpackHalf2x16(uint w) { return {half_to_float(w & 0xFFFF), half_to_float(w >> 16)}; }
static bool any(bool b) { return b; }
static bool isnan(vec3 c) { return std::isnan(c.x) || std::isnan(c.y) || std::isnan(c.z); }
static vec3 min(vec3 a, vec3 b) { return {std::fmin(a.x, b.x), std::fmin(a.y, b.y), std::fmin(a.z, b.z)}; }
static vec3 max(vec3 a, vec3 b) { return {std::fmax(a.x, b.x), std::fmax(a.y, b.y), std::fmax(a.z, b.z)}; }
static float max(float a, float b) { return a > b ? a : b; }
static int max(int a, int b) { return a > b ? a : b; }
static uint floatBitsToUint(float f) { uint u; memcpy(&u, &f, 4); return u; }
static float uintBitsToFloat(uint u) { float f; memcpy(&f, &u, 4); return f; }
static vec3 operator/(vec3 a, float d) { return {a.x / d, a.y / d, a.z / d}; }
static vec3 operator+(vec3 a, float d) { return {a.x + d, a.y + d, a.z + d}; }
static uvec3 uvec3_(vec3 a) { return {uint(a.x), uint(a.y), uint(a.z)}; }
#define uvec3(x) uvec3_(x)
#include "../runtime/graphics/metal/shaders/rgb9e5.glsl"

static uint to_half(float f) {  // round to nearest, normal range only (the test values stay inside it)
    uint u = floatBitsToUint(f), s = u >> 31;
    int e = int((u >> 23) & 255) - 127 + 15;
    uint m = (u >> 13) & 1023;
    if (f == 0) return s << 15;
    return (s << 15) | (uint(e) << 10) | m;
}

int main() {
    srand(1);
    double worst = 0;
    for (int i = 0; i < 200000; ++i) {
        float v[3];
        for (float& x : v) x = std::ldexp(float(rand() % 512 + 512) / 1024.f, rand() % 22 - 12);  // 2^-12 .. 2^10
        if (i % 7 == 0) v[1] = 0;
        uvec2 h = {to_half(v[0]) | (to_half(v[1]) << 16), to_half(v[2]) | 0x3C000000u};
        uint p = rgb9e5(h);
        int ex = int(p >> 27);
        double sc = std::ldexp(1.0, ex - 24);
        double out[3] = {double(p & 511) * sc, double((p >> 9) & 511) * sc, double((p >> 18) & 511) * sc};
        double m = std::fmax(std::fmax(half_to_float(to_half(v[0])), half_to_float(to_half(v[1]))), half_to_float(to_half(v[2])));
        for (int c = 0; c < 3; ++c) {
            double want = half_to_float(c == 2 ? h.y & 0xFFFF : (h.x >> (16 * c)) & 0xFFFF);
            double err = std::fabs(out[c] - want);
            if (err > worst * m) worst = err / m;
            if (err > m / 256.0 * 1.01) { printf("FAIL: %g vs %g (max %g)\n", out[c], want, m); return 1; }
        }
    }
    printf("OK: worst error %.4f of the largest channel (limit 1/256 = %.4f)\n", worst, 1 / 256.0);
    return 0;
}
