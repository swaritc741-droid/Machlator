// sort.c by itself, as this PC's own code: every size, width and pattern against what is known to be right.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../runtime/x86/own_code/sort.c"

static long g_calls;
static int bytes_less(const void* a, const void* b) { g_calls++; return memcmp(a, b, 1) ? memcmp(a, b, 1) : 0; }
static int g_width;
static int whole(const void* a, const void* b) { g_calls++; return memcmp(a, b, g_width); }
static int with_whole(void* w, const void* a, const void* b) { g_calls++; return memcmp(a, b, *(int*)w); }
static int nonsense(const void* a, const void* b) { (void)a, (void)b; g_calls++; return rand() % 3 - 1; }
static int always_less(const void* a, const void* b) { (void)a, (void)b; return -1; }
static int always_more(const void* a, const void* b) { (void)a, (void)b; return 1; }

int main(void)
{
    static u8 room[3000 * 48 + 128], other[3000 * 48];
    long bad = 0, runs = 0;
    for (int width = 1; width <= 48; width = width < 17 ? width + 1 : width + 5)
        for (int count = 0; count < 3000; count = count < 40 ? count + 1 : count * 3 / 2)
            for (int pattern = 0; pattern < 7; pattern++) {
                u8* v = room + 64;
                memset(room, 0xA5, sizeof room);
                for (int i = 0; i < count; i++)
                    for (int k = 0; k < width; k++) {
                        const unsigned n = pattern == 1 ? i : pattern == 2 ? count - i : pattern == 3 ? 7 : pattern == 4 ? i % 5 : pattern == 5 ? (i < count / 2 ? i : count - i) : rand();
                        v[i * width + k] = pattern == 0 || pattern == 6 ? rand() >> 7 : n >> 8 * (width - 1 - k < 3 ? width - 1 - k : 3);
                    }
                memcpy(other, v, (size_t)count * width);
                g_width = width;
                g_calls = 0;
                if (pattern == 6) own_qsort_r(v, count, width, &g_width, with_whole);
                else own_qsort(v, count, width, whole);
                const long calls = g_calls;
                qsort(other, count, width, whole);
                int ok = !memcmp(other, v, (size_t)count * width);
                for (int i = 0; i < 64; i++) ok &= room[i] == 0xA5 && v[count * width + i] == 0xA5;
                long most = 200;
                for (int n = count; n; n >>= 1) most += 6 * count;
                ok &= calls <= most;
                for (int i = 0; ok && i < count; i += 1 + count / 50) {
                    const void* found = own_bsearch(v + i * width, v, count, width, whole);
                    ok &= found && !memcmp(found, v + i * width, width);
                }
                u8 none[48];
                memset(none, 0xFF, sizeof none);
                if (width > 4) ok &= own_bsearch(none, v, count, width, whole) == bsearch(none, v, count, width, whole);
                runs++;
                if (!ok && bad++ < 10) printf("bad: width %d count %d pattern %d calls %ld\n", width, count, pattern, calls);
            }
    for (int i = 0; i < 3000; i++) {  // comparisons that contradict themselves stay in the array and end
        u8* v = room + 64;
        memset(room, 0xA5, sizeof room);
        const int count = rand() % 400;
        for (int k = 0; k < count * 4; k++) v[k] = 1 + k % 90;
        own_qsort(v, count, 4, i % 3 == 0 ? nonsense : i % 3 == 1 ? always_less : always_more);
        for (int k = 0; k < 64; k++) bad += room[k] != 0xA5 || v[count * 4 + k] != 0xA5;
        long sum = 0;
        for (int k = 0; k < count * 4; k++) sum += v[k] - (1 + k % 90);
        bad += sum != 0;
        runs++;
    }
    (void)bytes_less;
    printf("own sort: %ld runs, %ld bad\n", runs, bad);
    return bad != 0;
}
