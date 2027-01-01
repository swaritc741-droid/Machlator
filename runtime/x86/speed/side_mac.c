// The Macs' side of the speed test, for either processor. A runtime that wants the numbers has _speed_result.
#include "speed_tests.inl"
typedef unsigned long size_t;
extern int printf(const char*, ...);
extern void* calloc(size_t, size_t);
extern void qsort(void*, size_t, size_t, int (*)(const void*, const void*));
extern void* memcpy(void*, const void*, size_t);
extern double sin(double);
extern u64 mach_absolute_time(void);
extern int mach_timebase_info(unsigned*);
extern void speed_result(const char*, double, u64) __attribute__((weak_import));

static unsigned g_base[2];
u64 side_nanoseconds(void) { return mach_absolute_time() * g_base[0] / g_base[1]; }
void* side_memory(u64 bytes) { return calloc(bytes + 64, 1); }
void side_sort(void* at, u64 count, u64 size, int (*compare)(const void*, const void*)) { qsort(at, count, size, compare); }
void side_copy(void* to, const void* from, u64 bytes) { memcpy(to, from, bytes); }
double side_sine(double x) { return sin(x); }
void side_result(const char* name, double ns, u64 sum)
{
    if (speed_result) speed_result(name, ns, sum);
    else printf("%-22s %8.3f ns  %016llx\n", name, ns, sum);
}
int main(void)
{
    mach_timebase_info(g_base);
    speed_tests();
    return 0;
}
