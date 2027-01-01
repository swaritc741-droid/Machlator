// How fast a processor runs what games are made of. One source, C and C++, compiled for the phone (speed_test.cpp), for
// Intel Macs (side_mac.c: the launcher runs that program with its translator) and for Windows on x86-64 (side_windows.c),
// so that the translator can be put beside the phone's own speed and beside the ones Windows games are run with.
// No headers and no libraries: each side gives a clock, memory and a way to tell a result.
#pragma STDC FP_CONTRACT OFF  // the sums are compared, and x86-64 before AVX has no fused multiply-add
typedef unsigned char u8;
typedef unsigned int u32;
typedef unsigned long long u64;
typedef long long i64;
typedef float v4 __attribute__((vector_size(16)));
#define NOINLINE __attribute__((noinline))

u64 side_nanoseconds(void);
void side_result(const char* name, double ns_a_step, u64 sum);
void* side_memory(u64 bytes);
// functions of the system: a sort that calls back, a copy, a sine
void side_sort(void* at, u64 count, u64 size, int (*compare)(const void*, const void*));
void side_copy(void* to, const void* from, u64 bytes);
double side_sine(double x);

static u32 g_seed;
static u32 next_random(void) { g_seed ^= g_seed << 13; g_seed ^= g_seed >> 17; g_seed ^= g_seed << 5; return g_seed; }

static u8* g_bytes;     // 1 MiB
static u8* g_out;       // 1 MiB
static u32* g_numbers;  // 64 K
static float* g_floats; // 64 K

// ---- whole numbers: a hash of the kind file and asset names go through
static u64 hashes(u32 steps)
{
    u64 h = 0xcbf29ce484222325ull;
    for (u32 i = 0; i < steps; i++) {
        h ^= i * 0x9e3779b1u;
        h *= 0xff51afd7ed558ccdull;
        h ^= h >> 33;
        h = (h << 27 | h >> 37) + (h >> 5);
    }
    return h;
}

// ---- comparisons and jumps nobody can foresee
static u64 sorting(u32 steps)
{
    u64 sum = 0;
    for (u32 done = 0; done < steps; done += 512) {
        u32 a[512];
        g_seed = done + 1;
        for (int i = 0; i < 512; i++) a[i] = next_random();
        for (int gap = 256; gap; gap /= 2)
            for (int i = gap; i < 512; i++) {
                const u32 v = a[i];
                int j = i;
                for (; j >= gap && a[j - gap] > v; j -= gap) a[j] = a[j - gap];
                a[j] = v;
            }
        sum = sum * 31 + a[7] + a[400];
    }
    return sum;
}

// ---- objects with functions of their own, scattered over memory
struct Thing {
    struct Thing* next;
    float (*move)(struct Thing*, float);
    float x, y, vx, vy;
    u32 flags, life;
};
static struct Thing* g_things;
static NOINLINE float walk_one(struct Thing* t, float dt) { t->x += t->vx * dt; t->y += t->vy * dt; return t->x; }
static NOINLINE float bounce_one(struct Thing* t, float dt)
{
    t->x += t->vx * dt;
    if (t->x > 100.0f || t->x < -100.0f) t->vx = -t->vx;
    return t->y;
}
static NOINLINE float age_one(struct Thing* t, float dt) { if (++t->life & 3) t->flags ^= 1; return dt; }
static u64 objects(u32 steps)
{
    static float (*const kinds[3])(struct Thing*, float) = {walk_one, bounce_one, age_one};
    enum { N = 4096 };
    for (u32 i = 0; i < N; i++) {
        struct Thing* t = &g_things[i * 1031 % N];
        *t = (struct Thing){&g_things[(i + 1) * 1031 % N], kinds[i * 7 % 3], (float)i, 1, 0.5f, 0.25f, i, i};
    }
    float sum = 0;
    struct Thing* t = g_things;
    for (u32 i = 0; i < steps; i++, t = t->next) sum += t->move(t, 0.0078125f) * 0.0009765625f;
    return (u64)(i64)(sum * 16.0f);
}

// ---- floating point, one number at a time
static u64 scalars(u32 steps)
{
    float px = 1, py = 2, pz = 3, vx = 0.01f, vy = 0.02f, vz = -0.01f;
    for (u32 i = 0; i < steps; i++) {
        const float d = px * px + py * py + pz * pz + 1.0f, k = 0.001f / (d * __builtin_sqrtf(d));
        vx -= px * k; vy -= py * k; vz -= pz * k;
        px += vx * 0.01f; py += vy * 0.01f; pz += vz * 0.01f;
        if (px > 1000.0f) px = 1.0f;
    }
    return (u64)(i64)((px + py + pz) * 65536.0f);
}

// ---- four at a time: matrices by vectors, as in skinning and culling
static u64 vectors(u32 steps)
{
    const v4 m0 = {0.9f, 0.1f, 0, 0}, m1 = {-0.1f, 0.9f, 0, 0}, m2 = {0, 0, 1, 0}, m3 = {0.5f, 0.25f, 0.125f, 1};
    v4 total = {0, 0, 0, 0};
    for (u32 i = 0; i < steps; i++) {
        v4 p = *(v4*)&g_floats[(i * 4) & 0xfffc];
        v4 r = m0 * __builtin_shufflevector(p, p, 0, 0, 0, 0) + m1 * __builtin_shufflevector(p, p, 1, 1, 1, 1) +
               m2 * __builtin_shufflevector(p, p, 2, 2, 2, 2) + m3;
        *(v4*)&g_floats[(i * 4) & 0xfffc] = r;
        total += r * 0.0009765625f;
    }
    return (u64)(i64)((total[0] + total[1] + total[2] + total[3]) * 16.0f);
}

// ---- double precision, as physics has it
static u64 doubles(u32 steps)
{
    double x = 0.5, y = 0.25, sum = 0;
    for (u32 i = 0; i < steps; i++) {
        const double nx = 1.0 - 1.4 * x * x + y;
        y = 0.3 * x;
        x = nx;
        sum += x < 0 ? -x : (double)(int)(x * 1000.0) * 0.001;
    }
    return (u64)(i64)(sum * 1024.0);
}

// ---- unpacking: bytes, short copies, a jump for each
static u64 unpacking(u32 steps)
{
    u32 in = 0, out = 128;
    u64 sum = 0;
    for (u32 i = 0; i < 128; i++) g_out[i] = (u8)i;
    for (u32 i = 0; i < steps; i++) {
        const u32 token = g_bytes[in & 0xfffff];
        in++;
        u32 count = (token & 15) + 1;
        if (token & 0x40) {
            const u32 back = (token >> 4) * 5 + 1;
            for (; count; count--, out++) g_out[out] = g_out[out - back];
        } else {
            for (; count; count--, out++) g_out[out] = g_bytes[in++ & 0xfffff];
        }
        if (out > 0xfff00) { sum = sum * 33 + g_out[out - 1]; out = 128; }
    }
    return sum * 33 + g_out[out - 1];
}

// ---- calls and returns
static u32 g_calls;
static NOINLINE u32 calls_of(u32 n) { g_calls++; return n < 2 ? n : calls_of(n - 1) + calls_of(n - 2) + 1; }
static u64 calling(u32 steps)
{
    u64 sum = 0;
    g_calls = 0;
    for (u32 done = 0; done < steps; done += 21891) sum += calls_of(20) + g_calls;  // that many calls to a tree of 20
    return sum;
}

// ---- memory other threads look at: locks and counters
static u64 atomics(u32 steps)
{
    static u32 lock, count;
    count = 0;
    for (u32 i = 0; i < steps; i++) {
        u32 zero = 0;
        while (!__atomic_compare_exchange_n(&lock, &zero, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) zero = 0;
        count += i;
        __atomic_store_n(&lock, 0, __ATOMIC_RELEASE);
    }
    return count;
}

// ---- a program of many small pieces of code, each seldom run: what menus, scripts and loading look like
#define PIECE(n) static NOINLINE u32 piece##n(u32 a, u32* m) { u32 b = a * (n * 2 + 1) + m[a & 63]; if (b & (n + 1)) b ^= a >> (n & 7); m[b & 63] += n; return b + (m[n & 63] >> 3); }
#define PIECES4(n) PIECE(n##0) PIECE(n##1) PIECE(n##2) PIECE(n##3)
#define NAMES4(n) piece##n##0, piece##n##1, piece##n##2, piece##n##3
PIECES4(1) PIECES4(2) PIECES4(3) PIECES4(4) PIECES4(5) PIECES4(6) PIECES4(7) PIECES4(8)
PIECES4(9) PIECES4(10) PIECES4(11) PIECES4(12) PIECES4(13) PIECES4(14) PIECES4(15) PIECES4(16)
static u32 (*const g_pieces[64])(u32, u32*) = {
    NAMES4(1), NAMES4(2), NAMES4(3), NAMES4(4), NAMES4(5), NAMES4(6), NAMES4(7), NAMES4(8),
    NAMES4(9), NAMES4(10), NAMES4(11), NAMES4(12), NAMES4(13), NAMES4(14), NAMES4(15), NAMES4(16)};
static u64 pieces(u32 steps)
{
    u32 m[64] = {0}, a = 1;
    for (u32 i = 0; i < steps; i++) a = g_pieces[(a ^ i) & 63](a, m);
    return a + m[5];
}

static volatile u64 g_sink;  // or a compiler leaves out what nobody asks for
// ---- the system's own functions, as a game calls them
static int by_value(const void* a, const void* b)
{
    const u32 x = *(const u32*)a, y = *(const u32*)b;
    return x < y ? -1 : x > y;
}
static u64 calling_back(u32 steps)
{
    u64 sum = 0;
    for (u32 done = 0; done < steps; done += 4096) {  // about as many calls of by_value
        g_seed = done + 1;
        for (u32 i = 0; i < 512; i++) g_numbers[i] = next_random();
        side_sort(g_numbers, 512, 4, by_value);
        sum = sum * 31 + g_numbers[7] + g_numbers[400];
    }
    return sum;
}
static u64 system_calls(u32 steps)
{
    double sum = 0;
    for (u32 i = 0; i < steps; i++) {
        side_copy(g_out + (i & 0xff) * 64, g_bytes + (i & 0xfff), 16 + (i & 0xff));
        sum += side_sine((double)(i & 1023) * 0.001);
    }
    return (u64)(i64)(sum * 16.0) + g_out[64 * 77 + 5];
}

static void one(const char* name, u64 (*test)(u32))
{
    const u64 sum = test(100000);  // the same on every processor, or something is translated wrongly
    u32 steps = 100000;
    u64 t = 0;
    for (;;) {
        const u64 t0 = side_nanoseconds();
        g_sink = test(steps);
        t = side_nanoseconds() - t0;
        if (t > 40000000 || steps > 400000000) break;
        steps = t < 4000000 ? steps * 8 : steps * 2;
    }
    for (int i = 0; i < 4; i++) {
        const u64 t0 = side_nanoseconds();
        g_sink = test(steps);
        const u64 again = side_nanoseconds() - t0;
        if (again < t) t = again;
    }
    side_result(name, (double)t / steps, sum);
}

void speed_tests(void)
{
    g_bytes = (u8*)side_memory(1 << 20);
    g_out = (u8*)side_memory(1 << 20);
    g_numbers = (u32*)side_memory(1 << 18);
    g_floats = (float*)side_memory(1 << 18);
    g_things = (struct Thing*)side_memory(4096 * sizeof(struct Thing));
    g_seed = 12345;
    for (u32 i = 0; i < 1 << 20; i++) g_bytes[i] = (u8)(next_random() >> 9);
    for (u32 i = 0; i < 1 << 16; i++) g_floats[i] = (float)(next_random() & 1023) * 0.125f;
    one("whole numbers", hashes);
    one("sorting", sorting);
    one("objects", objects);
    one("floating point", scalars);
    one("vectors", vectors);
    one("double precision", doubles);
    one("unpacking", unpacking);
    one("calls", calling);
    one("locks", atomics);
    one("many small functions", pieces);
    one("system functions", system_calls);
    one("calls back", calling_back);
}
