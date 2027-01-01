// Run by run_source_exec_test.py like source_exec.metal: arrays of arrays in every kind of memory, their initializers, their
// rows as arguments and as references.
#include <metal_stdlib>
using namespace metal;

template<typename T, size_t Num> struct Box {
    T elements[Num ? Num : 1];
    thread T& operator [] (size_t pos) thread { return elements[pos]; }
    constexpr const thread T& operator [] (size_t pos) const thread { return elements[pos]; }
    constexpr const constant T& operator [] (size_t pos) const constant { return elements[pos]; }
};

struct Cell { uint n; uint2 v; };

constant int kRows = 3;
constant uint kGrid[kRows][4] = {{1, 2, 3, 4}, {5, 6}, {9, 10, 11, 12}};
constant uint kFlat[2][3] = {21, 22, 23, 24, 25};  // the inner braces left out
constant uint2 kDeep[][2][2] = {{{uint2(1, 2), uint2(3, 4)}, {uint2(5, 6), uint2(7, 8)}},
                                {{uint2(11, 12), uint2(13, 14)}, {uint2(15, 16), uint2(17, 18)}},
                                {{uint2(21, 22), uint2(23, 24)}, {uint2(25, 26), uint2(27, 28)}}};
constant Cell kCells[2][2] = {{{1, uint2(2, 3)}, {4, uint2(5, 6)}}, {{7, uint2(8, 9)}, {10, uint2(11, 12)}}};
constant Box<Box<uint, 3>, 2> kBoxes = Box<Box<uint, 3>, 2>({Box<uint, 3>({31, 32, 33}), Box<uint, 3>({34, 35, 36})});

// At bytes 0, 16 (rows of 48), 112 (rows of 24), 184 (rows of 6), 208 (rows of 128), 464 (rows of 48) and 560 of 576.
struct Table {
    uint head;
    float3 dir[2][3];
    packed_float3 tight[3][2];
    ushort small[2][3];
    float4x4 m[2][2];
    Cell cells[2][3];
    uint tail;
};
struct Results {
    uint o[64];
    uint grid[4][3];
    packed_float3 tight[2][2];
    Cell cells[2][2];
};
struct Pair { uint a[2][3]; uint w; };

static uint row_sum(constant uint* row) { return row[0] + row[1] * 10u + row[2] * 100u; }
static uint cell_of(constant uint rows[2][3], uint i, uint k) { return rows[i][k]; }
static uint of_all(thread const uint (&g)[3][4]) {
    uint n = 0;
    for (uint i = 0; i < 3; ++i) {
        for (uint k = 0; k < 4; ++k) n = n * 3u + g[i][k];
    }
    return n;
}
static void turn(thread uint (&g)[3][4]) { g[2][3] = g[0][1] + 100u; }
template<typename T, uint A> inline void copy1(thread T (&to)[A], constant T (&from)[A]) {
    for (uint i = 0; i < A; ++i) to[i] = from[i];
}
template<typename T, uint A, uint B> inline void copy2(thread T (&to)[A][B], constant T (&from)[A][B]) {
    for (uint i = 0; i < A; ++i) copy1(to[i], from[i]);
}
template<typename T, uint A, uint B> inline uint size2(thread T (&g)[A][B]) { return A * 10u + B; }
// Lists without inner braces that hold less than a row, and a first bound counted from one.
constant int kZero[2][3] = {0};
constant uint kOpen[][2] = {1, 2, 3, 4, 5};

kernel void arrays(constant Table& t [[buffer(0)]], constant uint (&grid)[2][3] [[buffer(1)]],
                   const device uint words[4][3] [[buffer(2)]], device Results& r [[buffer(3)]],
                   constant array<array<uint, 3>, 2>& nested [[buffer(4)]], uint id [[thread_position_in_grid]]) {
    const uint zero = id;
    uint n = 0;
    // Constants: a fixed place, a place found out as it runs, the first of the two and the second.
    r.o[n++] = kGrid[2][3];
    r.o[n++] = kGrid[1][1 + zero] + kGrid[1][2 + zero];
    r.o[n++] = kGrid[2 + zero][1];
    uint all = 0;
    for (uint i = 0; i < 3; ++i) {
        for (uint k = 0; k < 4; ++k) all = all * 3u + kGrid[i][k];
    }
    r.o[n++] = all;
    r.o[n++] = kFlat[1][1] * 100u + kFlat[1][2 + zero] + kFlat[zero][2];
    r.o[n++] = kDeep[2][0][1].y * 100u + kDeep[1 + zero][1][zero].x;
    r.o[n++] = kCells[1][0].v.y * 100u + kCells[zero][1].n;
    r.o[n++] = kBoxes[1][2] * 100u + kBoxes[zero][1];
    // Constant memory.
    r.o[n++] = t.head;
    r.o[n++] = as_type<uint>(t.dir[1][2].z);
    r.o[n++] = as_type<uint>(t.tight[2 + zero][1].y);
    r.o[n++] = t.small[1][zero] + t.small[zero][2] * 65536u;
    r.o[n++] = as_type<uint>(t.m[1][0][2][3]);
    r.o[n++] = as_type<uint>(t.m[zero][1][3 - zero].x);
    r.o[n++] = t.cells[1][2].v.y;
    r.o[n++] = t.tail;
    // Arguments: a reference to all of them, a pointer to the first row, a row of its own.
    r.o[n++] = grid[1][2];
    r.o[n++] = row_sum(grid[1]);
    r.o[n++] = row_sum(&grid[zero][0]);
    r.o[n++] = cell_of(grid, 1u, 1u + zero);
    r.o[n++] = words[3][2] + words[1 + zero][0];
    r.o[n++] = nested[1][zero] * 1000u + nested[zero][2];
    // Variables of the function.
    uint a[3][4] = {{1, 2, 3, 4}, {5}, {9, 10, 11, 12}}, b = 7u, c[2] = {8u, 9u};
    turn(a);
    r.o[n++] = of_all(a);
    r.o[n++] = a[1][1] + a[2][3 - zero] + b * 1000u + c[1] * 10000u;
    a[1][zero] += 40u;
    a[1][3]++;
    r.o[n++] = a[1][0] * 10u + a[1][3];
    uint d[2][3];
    copy2(d, grid);
    r.o[n++] = d[0][1] + d[1][2] * 3u;
    r.o[n++] = size2(d) * 100u + size2(a);
    float f[2][2] = {1.0, 2.0, 3.0, 4.0};
    r.o[n++] = as_type<uint>(f[1][zero] * 10.0 + f[0][1]);
    Pair p = {{{1, 2, 3}, {4, 5, 6}}, 7};
    Pair q = p;
    q.a[1][zero + 1] = 50u;
    r.o[n++] = p.a[1][1] * 1000u + q.a[1][1] * 10u + q.a[0][2] + q.w;
    Box<Box<uint, 3>, 2> x;
    x[0] = kBoxes[1];
    x[1] = x[0];
    x[1][zero] = 5u;
    r.o[n++] = x[0][0] * 10000u + x[1][0] * 100u + x[1][2];
    array<array<uint, 2>, 3> y = {1, 2, 3, 4, 5, 6};
    y[2][zero] += 10u;
    r.o[n++] = y[2][0] * 100u + y[1][1] * 10u + y[zero][1];
    bool2 flags[2][2] = {{bool2(true, false), bool2(false)}, {bool2(false), bool2(false, true)}};
    r.o[n++] = select(0u, 1u, flags[0][0].x) + select(0u, 2u, flags[1][1 - zero].y) + select(0u, 4u, flags[zero][1].y);
    // Threadgroup memory.
    threadgroup uint shared[3][5];
    threadgroup Cell parts[2][2];
    for (uint i = 0; i < 3; ++i) {
        for (uint k = 0; k < 5; ++k) shared[i][k] = i * 100u + k;
    }
    parts[1][0].v = uint2(6, 7);
    parts[1][0].n = shared[2][4];
    threadgroup_barrier(mem_flags::mem_threadgroup);
    r.o[n++] = shared[1][3 + zero] * 1000u + shared[2 - zero][0];
    r.o[n++] = parts[1][zero].n * 10u + parts[1][0].v.y;
    // Lists shorter than what they fill.
    int z[2][3] = {0};
    uint u[][2] = {id + 1, 2, 3, 4, 5};
    Cell s[2] = {7};
    float4 w[2] = {2.0};
    r.o[n++] = uint(kZero[1][zero + 2] + z[1][zero] + z[zero][0]) + size2(u) * 1000u;
    r.o[n++] = kOpen[2][zero] * 100u + kOpen[zero + 2][1] * 10u + kOpen[1][1];
    r.o[n++] = u[2][zero] * 100u + u[zero + 2][1] * 10u + u[0][zero];
    r.o[n++] = s[0].n * 100u + s[zero + 1].n * 10u + s[0].v.y + uint(w[0].w) * 1000u + uint(w[1 - zero].x);
    // Device memory, written.
    for (uint i = 0; i < 4; ++i) {
        for (uint k = 0; k < 3; ++k) r.grid[i][k] = i * 10u + k;
    }
    r.tight[1][zero] = float3(1.0, 2.0, 3.0);
    r.cells[1][1].v.y = 77u;
    r.cells[1][0] = t.cells[1][2];
}
