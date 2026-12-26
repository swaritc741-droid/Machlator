// Run by run_source_exec_test.py on a Vulkan driver of the PC: the shape SPIRV-Cross and vertex-pulling code give their
// Metal source. Every o[k] is compared with the value the runner works out itself.
#include <metal_stdlib>
using namespace metal;

template<typename T, uint Num> struct spvUnsafeArray {
    T elements[Num ? Num : 1];
    thread T& operator [] (size_t pos) thread { return elements[pos]; }
    constexpr const thread T& operator [] (size_t pos) const thread { return elements[pos]; }
};
constant spvUnsafeArray<float, 4> kWeights = spvUnsafeArray<float, 4>({ 0.5, 1.5, 2.5, 3.5 });
constant uchar kTable[8] = {1, 2, 4, 8, 16, 32, 64, 200};

struct Stream { device const uchar *base; uint stride; uint divisor; };
struct Data { uint w[1]; };
struct Set0 {
    constant Data* words [[id(0)]];
    device const uchar* bytes [[id(1)]];
    device Data* none [[id(2)]];
    constant Stream* streams [[id(3)]];
    device uint* out [[id(4)]];
};
struct Pair { uint a; float b; int c; };

static uint sum() { return 0u; }
template<typename F, typename... R> uint total(F f, R... r) { return uint(f) + sum(r...); }
template<typename F, typename... R> uint sum(F f, R... r) { return uint(f) * 10u; }
static void bump(thread uint& x, thread bool& flag) { x += 5u; flag = x > 100u; }
static device const uchar* at(constant Stream& s, uint i) { return s.base + ulong(i) * s.stride; }

// Overloads chosen as C++ does, types named by typedef and using, templates whose arguments the call names.
typedef ushort __attribute__((may_alias)) half_word;
using word = uint;
template<typename T> uint kind(T v) { return 1u; }
template<typename T, int N> uint kind(vec<T, N> v) { return 10u + uint(N); }
template<int N> uint kind(vec<bool, N> v) { return 20u + uint(N); }
template<> uint kind(bool v) { return 30u; }
template<> uint kind(ulong2 v) { return 40u; }
template<typename T, int N> T lane(const constant vec<T, N>& v, int i) { return ((const volatile constant T*)&v)[i]; }
template<typename S, typename T> S wide_mul(T l, T r) { return S{ uint(l * r), mulhi(l, r) }; }
struct Wide { uint lo; uint hi; };
struct Quad { uint4 v; };

// What stands behind a condition: a write and a read through the pointers of an argument buffer.
static bool put(constant Set0& s, uint i) { s.out[i] = 7u; return true; }
static bool ready(constant Set0& s) { uint n = 0u; n += s.none->w[0]; return n == 1u; }
static uint pointee(device const uint* from) { return from[1]; }
// The type a call sees.
static uint what(bool v) { return 1u; }
static uint what(int v) { return 2u; }
static uint what(uint v) { return 3u; }
struct Flags { bool p; bool q; ushort r; bool3 s; uchar t; };

// Packed vectors in a struct: at bytes 0, 4, 16, 24 and 30 of 36.
struct Tight { float a; packed_float3 b; packed_float2 c; packed_half3 d; packed_uchar4 e; };
static float3 lifted(packed_float3 v) { v.y += 1.0f; return v; }
static void push(thread packed_float3& v) { v.zx += float2(10.0f, 20.0f); }

kernel void k(constant Set0& set0 [[buffer(0)]], constant uint& zero [[buffer(1)]], device uint* o [[buffer(3)]],
              uint id [[thread_position_in_grid]]) {
    constant uint* w = &(*set0.words).w[0];
    device const uchar* p = set0.bytes;
    const uint two = zero + 2u;

    o[0] = (*set0.words).w[two];
    o[1] = uint(p[3]) | uint(p[two + 2u]) << 8;
    o[2] = *(device const uint*)(p + 1);
    o[3] = (*(device const packed_uint3*)(p + 4)).z;
    o[4] = uint(((device const ushort*)p)[two + 1u]);
    o[5] = uint(*(device const uchar*)at(set0.streams[1], 3u));
    o[6] = set0.none == nullptr ? 77u : set0.none->w[0];
    o[7] = set0.none != nullptr && set0.none->w[5] == 1u ? 1u : 2u;

    ulong big = (ulong(w[0]) << 32) | ulong(w[1]);
    o[8] = uint(big >> 20);
    o[9] = uint((big * 3ul + 0xFFFFFFFFul) >> 32);
    o[10] = uint(big % 1000003ul);
    o[11] = big > 0xFFFFFFFFul ? 1u : 0u;
    long neg = long(int(w[2])) - 0x100000000l;
    o[12] = uint(neg >> 33);
    o[13] = uint(neg / 7l);
    o[14] = uint(ulong(uint(neg)) >> 1);
    o[15] = as_type<uint2>(big).y;

    spvUnsafeArray<uint, 4> arr = {};
    for (uint i = 0u; i < 4u; ++i) arr[i] += w[i] & 0xFFu;
    o[16] = arr[two] + arr[3];
    o[17] = as_type<uint>(kWeights[two + 1u]);
    o[18] = uint(kTable[7u - zero]) + kTable[two];
    short slot[6];
    for (int i = 0; i < 6; ++i) slot[i] = short(-1);
    slot[two] = short(300);
    o[19] = uint(int(slot[two])) + (slot[0] >= 0 ? 1000u : 1u);
    o[20] = uint(int(char(p[5])));
    o[21] = uint(uchar(w[0] + 255u));

    Pair pair = { 9u };
    o[22] = pair.a + as_type<uint>(pair.b) + uint(pair.c);
    Pair none = Pair{};
    o[23] = none.a + uint(none.c);
    uint x = 98u;
    bool flag = false;
    bump(x, flag);
    o[24] = x + (flag ? 1000u : 0u);
    o[25] = total(two, 3u, 4u);
    uint side = 0u;
    if (zero != 0u && side++ == 0u) o[26] = 5u; else o[26] = side;
    o[27] = (zero == 0u ? side++ + 7u : side-- + 9u) + side * 100u;

    float4 half4s = float4(as_type<half4>(ushort4(ushort(0x3C00), ushort(0x4000), ushort(0xC200), ushort(zero))));
    o[28] = as_type<uint>(half4s.x + half4s.y * 10.0 + half4s.z * 100.0);
    int4 sx = as_type<int4>(uint4(w[2]) << uint4(0u, 8u, 16u, 24u)) >> 24;
    o[29] = uint(sx.x + sx.y + sx.z + sx.w);
    o[30] = uint(round(unpack_unorm10a2_to_float(w[3]).y * 1023.0));
    o[31] = uint(int(round(unpack_snorm2x16_to_float(w[3]).x * 32767.0)));
    bool4 less = uint4(0u, 1u, 2u, 3u) < uint4(two);
    o[32] = (less.x ? 1u : 0u) | (less.y ? 2u : 0u) | (less.z ? 4u : 0u) | (less.w ? 8u : 0u);

    device const uchar* q = p;
    q += 2;
    ++q;
    o[33] = uint(*q++) * 256u + uint(*q);
    ulong address = ulong(p) + 8ul;
    o[34] = *reinterpret_cast<device const uint*>(address);
    *(reinterpret_cast<device uint*>(as_type<ulong>(as_type<uint2>(ulong(o))) + (ulong(35u + zero) << 2ul))) = 1234u;
    o[36] = 4321u;

    // Pointers changed in loops and branches.
    device const uchar* walk = p;
    uint hash = 0u;
    for (uint i = 0u; i < 5u + zero; ++i) hash = hash * 31u + uint(*walk++);
    o[37] = hash;
    device const uint* pick = nullptr;
    if (zero == 0u) pick = (device const uint*)(p + 16); else pick = (device const uint*)(p + 32);
    o[38] = pick[1];
    o[39] = pick != nullptr && *(pick += two) != 0u ? *pick : 9u;
    Stream own = set0.streams[1];
    own.base += own.stride;
    while (own.divisor-- != 0u) own.base++;
    o[40] = uint(*own.base);

    o[41] = kind(zero) * 1000000u + kind(uint3(zero)) * 10000u + kind(bool2(zero == 0u)) * 100u + kind(zero == 0u);
    o[42] = kind(ulong2(zero)) * 100u + kind(1.0f);
    o[43] = lane(reinterpret_cast<constant Quad*>(ulong(w))->v, int(two) + 1);
    // Bytes and halves of threadgroup words.
    threadgroup word shared[4];
    for (uint i = 0u; i < 4u; ++i) shared[i] = w[i];
    ((threadgroup half_word*)&shared[0])[uint(6u + zero) >> 1u] = half_word(uint(0xABCDEu));
    ((threadgroup uchar*)&shared[0])[9u + zero] = uchar(0x5Au);
    ((threadgroup uchar*)&shared[1])[8u + zero] = uchar(0xFFu);
    o[44] = shared[0];
    o[45] = shared[1];
    o[46] = shared[2];
    o[47] = shared[3];
    o[48] = uint(((threadgroup uchar*)&shared[0])[9u + zero]) * 65536u + uint(((threadgroup half_word*)&shared[0])[3u + zero]);
    Wide product = wide_mul<Wide, uint>(w[0], w[1]);
    o[49] = product.lo;
    o[50] = product.hi;
    o[51] = uint(mulhi(int(w[2]), int(w[0])));
    // Compare and exchange: one that fits, one that does not.
    device atomic_uint* cell = (device atomic_uint*)&o[52];
    atomic_store_explicit(cell, 5u + zero, memory_order_relaxed);
    uint seen = 5u;
    bool first = atomic_compare_exchange_weak_explicit(cell, &seen, 8u, memory_order_relaxed, memory_order_relaxed);
    uint other = 6u;
    bool second = atomic_compare_exchange_weak_explicit(cell, &other, 9u, memory_order_relaxed, memory_order_relaxed);
    o[53] = seen * 1000u + other * 10u + (first ? 2u : 0u) + (second ? 1u : 0u);
    float nan = as_type<float>(0x7FC00000u + zero);
    o[54] = (isunordered(nan, 1.0f) ? 1u : 0u) + (isordered(1.0f, 2.0f) ? 2u : 0u) + (isordered(nan, nan) ? 4u : 0u);

    // && || ?: evaluate what they must and nothing else, whatever hides the memory.
    o[55] = 1u;
    o[56] = 2u;
    o[57] = (zero != 0u && put(set0, 55u) ? 10u : 20u) + (zero == 0u || put(set0, 56u) ? 1u : 2u);
    o[58] = zero != 0u ? (put(set0, 55u) ? 1u : 2u) : (put(set0, 59u) ? 3u : 4u);
    o[60] = (set0.none != nullptr && ready(set0) ? 1u : 0u) + (set0.none != nullptr && set0.none[two].w[0] == 1u ? 2u : 0u) + 4u;
    o[61] = (set0.none == nullptr ? 5u : set0.none[1].w[0]) + (set0.none ? pointee((device const uint*)set0.none) : 6u);
    device const uchar* chosen = set0.none != nullptr ? (device const uchar*)set0.none : set0.streams[1].base;
    device const uchar* no_one = zero != 0u ? set0.streams[1].base : nullptr;
    o[62] = uint(chosen[1]) + (no_one == nullptr ? 1000u : 0u);
    bool3 bright = zero == 0u && uint3(p[0], p[1], p[2]) >= uint3(p[1]);
    bool3 dark = zero != 0u && uint3(p[0], p[1], p[2]) >= uint3(p[1]);
    bool3 either = zero == 0u || uint3(p[0], p[1], p[2]) >= uint3(p[1]);
    o[63] = uint(bright.x) + uint(bright.y) * 2u + uint(bright.z) * 4u + (any(dark) ? 8u : 0u) + (all(either) ? 16u : 0u);
    uint run = 0u;
    while (run < 4u && w[run] != 0x81FE037Fu) ++run;
    o[64] = run;

    // Bit operations on two bools are ints, on two bool vectors a bool vector.
    const bool yes = zero == 0u, no = zero != 0u;
    int both = (yes | true) + 3;
    bool kept = yes;
    kept ^= no & yes;
    o[65] = what(yes & no) * 1000u + what(yes | no) * 100u + what(+yes) * 10u + what(yes && no);
    o[66] = uint(both) * 10u + uint(kept) + kind(bool2(yes) | bool2(no)) * 100u + kind(yes | no) * 10000u;
    o[67] = 0xFFu ^ what(yes ^ yes);

    // A bool vector in memory: a byte a lane, a bool3 takes four.
    o[68] = 0u;
    o[69] = 0u;
    o[70] = 0u;
    device Flags* flags = (device Flags*)&o[68];
    flags[zero].s = bool3(yes, no, yes);
    flags[zero].p = no;
    flags[zero].q = yes;
    flags[zero].r = ushort(0x1234u);
    flags[zero].t = uchar(0x77u);
    Flags copy = flags[zero];
    o[71] = uint(copy.t) + (copy.s.x ? 256u : 0u) + (copy.s.y ? 512u : 0u) + (copy.s.z ? 1024u : 0u) + uint(copy.q) * 2048u;

    // Sides of a ?: that ask the other lanes run on their own; a matrix and a pointer are kept in memory like a number.
    const float2x2 rows = float2x2(float2(1.0f, 2.0f), float2(3.0f, float(two)));
    const float2x2 turned = no ? float2x2(rows[1], float2(simd_sum(1.0f))) : rows;
    o[72] = uint(turned[0].y) * 10u + uint(turned[1].x);
    constant uint* later = yes ? w + simd_sum(1u) - simd_sum(1u) + 1 : nullptr;
    o[73] = later[0];

    // Packed vectors: written whole, by a swizzle and by a lane; the bytes beside them stay.
    for (uint i = 74u; i < 83u; ++i) o[i] = 0u;
    device Tight* tight = (device Tight*)&o[74];
    tight[zero].a = 1.0f;
    tight[zero].b = lifted(float3(2.0f, 3.0f, 4.0f));
    tight[zero].b.zx = tight[zero].b.xy;
    tight[zero].c = tight[zero].b.yz * 0.5f;
    tight[zero].d = half3(1.0h, 2.0h, float(two));
    tight[zero].e = uchar4(1, 2, 3, 4);
    tight[zero].e[two] = 9;
    Tight held = tight[zero];
    push(held.b);
    device const packed_float3* tri = (device const packed_float3*)&o[74];
    o[83] = uint(dot(held.b, float3(1.0f, 100.0f, 10000.0f)));
    o[84] = uint(tri[1].x * 10.0f + tri[1].y);
    o[85] = held.e.z * 16u + uint(held.d.z);
}
