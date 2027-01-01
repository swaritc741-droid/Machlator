// Run by run_source_exec_test.py like source_exec.metal: templates that answer with types, numbers and functions, classes,
// alignas and sizeof, functions named like Metal's own (msl_templates.inl).
#include <metal_stdlib>
using namespace metal;

struct alignas(16) Corner {
    alignas(16) float2 at;
    alignas(16) uint tag;
    float weight;
};
struct Loose { float3 a; alignas(32) ushort b; };

namespace {
    template <typename T> struct Lanes;
    template <> struct Lanes<uint> { typedef uint Of; enum { kCount = 1 }; };
    template <> struct Lanes<uint2> { typedef uint Of; enum { kCount = 2 }; };
    template <> struct Lanes<vec<uint, 3>> { typedef uint Of; enum { kOne = 1, kTwo, kCount, kNext = kCount + 7 }; };
    template <> struct Lanes<float2> { using Of = float; static constexpr constant uint kCount = 2; };

    template <typename T, unsigned N> struct RowOf;
    template <> struct RowOf<uint, 4> { using Type = uint4; };
    template <> struct RowOf<uint, 2> { using Type = uint2; };
    template <> struct RowOf<float, 4> { using Type = float4; };
    template <typename T, unsigned N> using Row = typename RowOf<T, N>::Type;

    template <typename T, uint N> struct Fill {
        static Row<T, 4> four(vec<T, N> v) { return Row<T, 4>(v, 90, 91); }
    };
    template <typename T> struct Fill<T, 1> {
        static Row<T, 4> four(T v) { return Row<T, 4>(twice(v), 80, 81, 82); }
        static T twice(T v) { return v * 2; }
    };
    template <typename T> struct Fill<T, 3> {
        static inline Row<T, 4> four(vec<T, 3> v) { return Row<T, 4>(v, 70); }
    };
    template <typename T> Row<typename Lanes<T>::Of, 4> filled(T v) {
        return Fill<typename Lanes<T>::Of, Lanes<T>::kCount>::four(v);
    }

    template <typename T> struct Kind { enum { kValue = 1 }; };
    template <typename T> struct Kind<vec<T, 2>> { enum { kValue = 2 }; };
    template <typename T> struct Kind<device T*> { enum { kValue = 3 }; };
    template <> struct Kind<float2> { enum { kValue = 4 }; };
    template <typename T, uint N> struct Kind<vec<T, N>> { enum { kValue = 5 }; };
    template <typename T, uint N> struct Kind<array<T, N>> { enum { kValue = 6 }; };
    template <typename T> struct Kind<array<T*, 3>> { enum { kValue = 7 }; };
    template <typename T, typename U = Row<uint, 2>> struct Same { enum { kValue = 0 }; };
    template <typename T> struct Same<T, T> { enum { kValue = 1 }; };

    // Metal's own answers for a width of 0 too; this one says 5000 then.
    inline uint extract_bits(uint v, uint from, uint width) { return width == 0 ? 5000 : (v >> from) & ((1u << width) - 1u); }
    inline float fmin(const float a, const half b) { return ::fmin(a, float(b)) + 100.0f; }
    template <typename T> T insert_bits(T into, T bits, uint from, uint width) {
        const T mask = ((1 << width) - 1) << from;
        return (into & ~mask) | ((bits << from) & mask);
    }
    inline uint2 both(uint v, uint from, uint width) { return uint2(extract_bits(v, from, width), metal::extract_bits(v, from, width)); }
    inline uint put_in(uint into, uint bits) { return insert_bits(into, bits, 8u, 8u); }
}

// Every third corner closes a triangle with the first and the one before it.
template <typename V>
class Fan {
private:
    uint count;
    V first, last;
    device V* const out;
    device atomic_uint* const used;
    uint sizes[2];

public:
    Fan(device V* o, device atomic_uint* u, uint start) : count(0), out(o), used(u) {
        sizes[0] = start;
        this->sizes[1] = start * 2;
    }
    void add(const thread V& v) {
        if (count >= 2) {
            const uint n = atomic_fetch_add_explicit(used, 3, memory_order_relaxed);
            out[n] = first;
            out[n + 1] = last;
            out[n + 2] = v;
        }
        if (count == 0) first = v;
        this->last = v;
        grow(1);
    }
    void restart() { count = 0; }
    uint pending() const { return count; }
    uint total() const { return sizes[0] + sizes[1]; }

private:
    void grow(uint by) { count += by; sizes[0] += by; }
};

struct Checked {
    constant uint* const data;
    const uint size;
    Checked(constant uint* d, uint n) : data(d), size(n) {}
    uint operator[](uint i) const { return i < size ? data[i] : 777; }
};

class Pair {
public:
    uint a;
    uint b;
};

static uint weigh(uint w[3], uint by) { w[0] = 9; return (w[0] + w[1] * 10 + w[2] * 100) * by; }
static uint sum2(thread uint2 v[2]) { return v[0].x + v[1].y; }

constant uint2 kSteps[3] = {{1, 2}, {3, 4}, uint2(5, 6)};
constant float2 kHalf = {0.5, 0.25};

kernel void templates(constant uint* in [[buffer(0)]], device uint* o [[buffer(3)]], device Corner* corners [[buffer(2)]],
                      device atomic_uint* used [[buffer(1)]]) {
    uint n = 0;
    const uint4 one = filled(in[0]), two = filled(uint2(in[0], in[1])), three = filled(uint3(in[0], in[1], in[2]));
    const float4 real = filled(float2(1.5, 2.5));
    o[n++] = one.x; o[n++] = one.y; o[n++] = one.w;
    o[n++] = two.x; o[n++] = two.y; o[n++] = two.z; o[n++] = two.w;
    o[n++] = three.z; o[n++] = three.w;
    o[n++] = as_type<uint>(real.x); o[n++] = as_type<uint>(real.w);
    o[n++] = Lanes<uint3>::kTwo * 100 + Lanes<uint3>::kNext;
    o[n++] = Kind<uint>::kValue * 10000 + Kind<int2>::kValue * 1000 + Kind<device uint*>::kValue * 100 + Kind<float2>::kValue * 10 + Kind<int>::kValue;
    o[n++] = Kind<vec<float, 3>>::kValue * 1000 + Kind<array<float3, 3>>::kValue * 100 + Kind<array<device uint*, 3>>::kValue * 10 + Kind<vec<bool, 2>>::kValue;
    o[n++] = Same<uint2>::kValue * 10 + Same<uint2, uint>::kValue + Same<half, half>::kValue * 100;

    o[n++] = both(in[3], 4u, 8u).x; o[n++] = both(in[3], 4u, 0u).x; o[n++] = both(in[3], 4u, 0u).y;
    o[n++] = as_type<uint>(fmin(3.0f, 2.0h)); o[n++] = as_type<uint>(fmin(3.0f, 2.0f));
    o[n++] = put_in(in[3], in[1]);

    o[n++] = sizeof(Corner); o[n++] = sizeof(float3); o[n++] = sizeof(corners[0]); o[n++] = sizeof(Loose); o[n++] = 40 / sizeof(in[0]);
    uint w[3] = {1, 2, 3};
    o[n++] = weigh(w, 2);
    o[n++] = w[0];
    uint2 v[2] = {{1, 2}, {3, 4}};
    o[n++] = sum2(v) * 100 + kSteps[2].y * 10 + kSteps[0].x;
    const float2 half_size(kHalf);
    const uint3 made(in[0], in[1], 4);
    const float2 braces{half_size.y, 8.0f};
    o[n++] = as_type<uint>(half_size.x + braces.x * braces.y); o[n++] = made.x + made.y * made.z;

    const Checked checked(in + 1, sizeof(uint4) / sizeof(uint) - 1);
    o[n++] = checked[0]; o[n++] = checked[checked[4] - 775]; o[n++] = checked[3]; o[n++] = checked.size;
    Pair pair;
    pair.a = 6; pair.b = 7;
    o[n++] = pair.a * pair.b;

    Fan<Corner> fan(corners, used, in[0] + 1);
    for (uint i = 0; i < 7; ++i) {
        Corner c;
        c.at = float2(i, i * 2);
        c.tag = 100 + i;
        c.weight = float(i) * 0.5f;
        fan.add(c);
        if (i == 3) fan.restart();
    }
    {
        const Corner c = corners[0];
        Fan<Corner> other(corners, used, 1000);
        other.add(c);
        o[n++] = other.total(); o[n++] = other.pending();
    }
    o[n++] = fan.total(); o[n++] = fan.pending();
    o[n++] = atomic_load_explicit(used, memory_order_relaxed);
    const uint done = n;
    o[n++] = done;
    const device uint* words = reinterpret_cast<const device uint*>(corners);  // where Corner's members lie
    for (uint i = 0; i < 10; ++i) {
        for (uint k = 0; k < 4; ++k) o[56 + i * 4 + k] = words[i * 8 + (k < 2 ? k : k + 2)];
    }
}
