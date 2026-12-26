#include <metal_stdlib>
#include <simd/simd.h>
using namespace metal;

// Constructs of translated shaders that run_construct_exec_test.py checks by their results.

template <typename T>
struct Guarded {
    T e[4];
    uint n;
    T operator[](uint i) const thread { return i < n ? e[i] : T{}; }
    uint count() const thread { return n; }
};

template <typename T>
struct Pair {
    T low, high;
};

template <typename T, typename U>
[[clang::optnone]] Pair<U> wide(T a, T b) {
    Pair<U> r;
    r.low = U(a * b);
    r.high = U(mulhi(a, b));
    return r;
}

kernel void methods(const device uint* in [[buffer(0)]], device uint* o [[buffer(1)]], uint id [[thread_position_in_grid]]) {
    if (id != 0) return;
    Guarded<float4> v;
    Guarded<uint> s;
    v.n = in[0];
    s.n = in[1];
    for (uint i = 0; i < 4; ++i) {
        v.e[i] = float4(in[4 + i]) + float4(0, 1, 2, 3);
        s.e[i] = in[4 + i] * 7u;
    }
    for (uint i = 0; i < 4; ++i) {
        const float4 x = v[i];
        o[i] = uint(x.x) + uint(x.w) * 1000u;
        o[4 + i] = s[i];
    }
    o[8] = uint(v[1].y) + s[2] + v.count() * 100000u;
    const Pair<uint> u = wide<uint, uint>(in[8], in[9]);
    const Pair<int> i = wide<int, int>(int(in[8]), int(in[9]));
    o[9] = u.low;
    o[10] = u.high;
    o[11] = uint(i.low);
    o[12] = uint(i.high);
}

// Memory of the group whose length the encoder gives, and the group's own behind it.
kernel void group(const device uint* in [[buffer(0)]], device uint* o [[buffer(1)]], threadgroup float4* a [[threadgroup(0)]],
                  threadgroup uint* b [[threadgroup(1)]], uint i [[thread_index_in_threadgroup]],
                  uint n [[threads_per_threadgroup]], uint g [[threadgroup_position_in_grid]]) {
    threadgroup uint own[128];
    a[i] = float4(in[i], g, i, 1);
    a[i + n].yw = float2(i * 2, g);
    b[n - 1 - i] = in[i] ^ g;
    own[i] = i * 3u;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    const uint j = i ^ 5u;
    device uint* r = o + (g * n + i) * 4u;
    r[0] = uint(a[j].x) + uint(a[j].y) * 65536u;
    r[1] = uint(a[j].z) + uint(a[j + n].y) * 256u + uint(a[j + n].w) * 65536u;
    r[2] = b[j];
    r[3] = own[j];
}

// Halves in words of threadgroup memory: at an even and at an odd half, transposed, and written back.
kernel void matrices(const device uint* in [[buffer(0)]], device uint* o [[buffer(1)]], uint i [[thread_index_in_threadgroup]],
                     uint sg [[simdgroup_index_in_threadgroup]], uint g [[threadgroup_position_in_grid]]) {
    threadgroup uint words[1024];
    if (g != 0) return;
    for (uint k = i; k < 1024; k += 128) words[k] = k < 256 ? in[k] : 0u;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (sg == 0) {
        simdgroup_half8x8 a, b, c;
        simdgroup_load(a, (threadgroup half*)&words[2], 8);
        simdgroup_load(b, (threadgroup half*)&words[100] + 1, 10, ulong2(1, 2), true);
        simdgroup_load(c, (threadgroup half*)words + 200, 8);
        simdgroup_barrier(mem_flags::mem_threadgroup);
        const simdgroup_half8x8 p = a * b;
        simdgroup_store(p, (threadgroup half*)&words[256], 8);
        simdgroup_half8x8 q;
        simdgroup_multiply_accumulate(q, a, c, p);
        simdgroup_store(q, (threadgroup half*)&words[320] + 1, 9);
        simdgroup_store(c, (threadgroup half*)&words[400], 8, ulong2(0), true);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for (uint k = i; k < 1024; k += 128) o[k] = words[k];
}

// Bytes and 16-bit parts of words of threadgroup memory, at places only the run knows.
kernel void parts(const device uint* in [[buffer(0)]], device uint* o [[buffer(1)]], uint i [[thread_index_in_threadgroup]],
                  uint g [[threadgroup_position_in_grid]]) {
    threadgroup uint t[256];
    if (g != 0) return;
    t[i] = in[i];
    t[i + 128] = 0x01010101u;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    const threadgroup uchar* first = (const threadgroup uchar*)&t[0];
    const threadgroup uchar* bytes = (const threadgroup uchar*)&t[i & 64u] + 3;
    const threadgroup ushort* shorts = (const threadgroup ushort*)&t[3];
    const threadgroup half* halves = (const threadgroup half*)(t + (i & 7u));
    o[i] = first[1] + bytes[i] * 256u + first[i + 2] * 65536u;
    o[128 + i] = shorts[i + 1] + as_type<ushort>(halves[i + 5]) * 65536u;
    threadgroup uchar* w = (threadgroup uchar*)&t[128];
    w[i * 2 + 1] = uchar(i + 7u);
    threadgroup ushort* s = (threadgroup ushort*)&t[192] + 1;
    if (i < 127) s[i] = ushort(in[i]);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    o[256 + i] = t[128 + i];
}

kernel void words(const device uint* in [[buffer(0)]], device uint* o [[buffer(1)]], device atomic_float* sum [[buffer(2)]],
                  uint id [[thread_position_in_grid]]) {
    atomic_fetch_add_explicit(&sum[id & 1u], float(in[id & 63u]), memory_order_relaxed);
    if (id < 32) {
        ((device uint4*)o)[id] = uint4(id, in[id], ~id, 7u);
        if (id & 1u) ((device float2*)&o[128 + id * 2])[0] = float2(id, 0.5f);
        else ((device packed_uint3*)&o[200])[id] = uint3(id, id + 1u, in[id]);
    }
}
