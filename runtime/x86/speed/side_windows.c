// The Windows side of the speed test, for Winlator, GameHub and the like. The numbers come in a window and in speed.txt
// beside the program.
#include "speed_tests.inl"
#define IMPORT __declspec(dllimport)
IMPORT int QueryPerformanceCounter(u64*);
IMPORT int QueryPerformanceFrequency(u64*);
IMPORT void* GetCurrentProcess(void);
IMPORT void* GetCurrentThread(void);
IMPORT int GetProcessAffinityMask(void*, u64*, u64*);
IMPORT u64 SetThreadAffinityMask(void*, u64);
IMPORT void* VirtualAlloc(void*, u64, u32, u32);
IMPORT u32 GetModuleFileNameA(void*, char*, u32);
IMPORT void* CreateFileA(const char*, u32, u32, void*, u32, u32, void*);
IMPORT int WriteFile(void*, const void*, u32, u32*, void*);
IMPORT int CloseHandle(void*);
IMPORT void ExitProcess(u32);
IMPORT int MessageBoxA(void*, const char*, const char*, u32);
IMPORT void qsort(void*, u64, u64, int (*)(const void*, const void*));
IMPORT double sin(double);
IMPORT void* memmove(void*, const void*, u64);

int _fltused;
void* memset(void* to, int v, u64 n) { volatile char* p = to; while (n--) *p++ = (char)v; return to; }
void* memcpy(void* to, const void* from, u64 n) { volatile char* p = to; const char* q = from; while (n--) *p++ = *q++; return to; }

static char g_text[4096];
static u32 g_length;
static void put(char c) { if (g_length < sizeof g_text - 1) g_text[g_length++] = c; }

u64 side_nanoseconds(void)
{
    static u64 frequency;
    if (!frequency) QueryPerformanceFrequency(&frequency);
    u64 now;
    QueryPerformanceCounter(&now);
    return now / frequency * 1000000000ull + now % frequency * 1000000000ull / frequency;
}
void side_sort(void* at, u64 count, u64 size, int (*compare)(const void*, const void*)) { qsort(at, count, size, compare); }
void side_copy(void* to, const void* from, u64 bytes) { memmove(to, from, bytes); }
double side_sine(double x) { return sin(x); }
void* side_memory(u64 bytes) { return VirtualAlloc(0, bytes + 64, 0x3000, 4); }
static void put_number(double ns)
{
    char digits[24];
    int k = 0;
    for (u64 v = (u64)(ns * 1000.0 + 0.5); v || k < 5; v /= 10) {
        digits[k++] = (char)('0' + v % 10);
        if (k == 3) digits[k++] = '.';
    }
    for (int i = k; i < 10; i++) put(' ');
    while (k) put(digits[--k]);
}
void side_result(const char* name, double ns, u64 sum)
{
    u32 n = 0;
    for (; name[n]; n++) put(name[n]);
    for (; n < 24; n++) put(' ');
    put_number(ns);
    put(' '); put('n'); put('s'); put(' '); put(' ');
    for (int i = 15; i >= 0; i--) put("0123456789abcdef"[sum >> 4 * i & 15]);
    put('\r'); put('\n');
}
/* The fastest core this process may use, as the launcher's own test does it. Which one that is, a Windows program does
 * not know: each runs the first task for a moment. */
static void choose_core(void)
{
    u64 may = 0, all = 0, chosen = 0;
    double best = 1e9;
    if (!GetProcessAffinityMask(GetCurrentProcess(), &may, &all)) return;
    for (u32 core = 0; core < 64; core++) {
        const u64 one = 1ull << core;
        if (!(may & one) || !SetThreadAffinityMask(GetCurrentThread(), one)) continue;
        double least = 1e9;
        const u64 began = side_nanoseconds();
        u64 sum = 0;
        while (side_nanoseconds() - began < 40000000) {
            const u64 from = side_nanoseconds();
            sum += hashes(100000);
            const double ns = (double)(side_nanoseconds() - from) / 100000;
            if (ns < least) least = ns;
        }
        for (const char* p = "core "; *p; p++) put(*p);
        if (core > 9) put((char)('0' + core / 10));
        put((char)('0' + core % 10));
        put(sum ? ':' : '.');
        put_number(least);
        put('\r'); put('\n');
        if (least < best * 0.98) best = least, chosen = one;
    }
    if (chosen) SetThreadAffinityMask(GetCurrentThread(), chosen);
}
void start(void)
{
    choose_core();
    speed_tests();
    static char path[1024];
    u32 n = GetModuleFileNameA(0, path, sizeof path - 16);
    while (n && path[n - 1] != '\\') n--;
    for (const char* p = "speed.txt"; ; p++) { path[n++] = *p; if (!*p) break; }
    void* const file = CreateFileA(path, 0x40000000, 0, 0, 2, 0x80, 0);
    if (file != (void*)-1) {
        u32 written;
        WriteFile(file, g_text, g_length, &written, 0);
        CloseHandle(file);
    }
    MessageBoxA(0, g_text, "Speed", 0);
    ExitProcess(0);
}
