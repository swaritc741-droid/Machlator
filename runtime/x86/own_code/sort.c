// qsort, qsort_r and bsearch as code of the program's own processor: they call the program's function for each
// comparison, and from the phone's side every such call would be a way over the border. tools/build_own_code.py makes
// sort_code.inc of this file (committed: a build does not make it).
// Every function stands alone and is without tables or constants in memory: the code runs wherever it is put.
typedef unsigned char u8;
typedef unsigned long size;
typedef unsigned long long word __attribute__((may_alias, aligned(1)));
typedef unsigned int half __attribute__((may_alias, aligned(1)));
typedef int (*Compare)(const void*, const void*);
typedef int (*CompareWith)(void*, const void*, const void*);
#define INSIDE static __attribute__((always_inline)) inline

INSIDE int compare(const u8* a, const u8* b, void* function, void* with, int has_with)
{
    return has_with ? ((CompareWith)function)(with, a, b) : ((Compare)function)(a, b);
}

INSIDE void exchange(u8* a, u8* b, size width)
{
    for (; width >= 8; width -= 8, a += 8, b += 8) {
        const word v = *(word*)a;
        *(word*)a = *(word*)b;
        *(word*)b = v;
    }
    if (width >= 4) {
        const half v = *(half*)a;
        *(half*)a = *(half*)b;
        *(half*)b = v;
        width -= 4, a += 4, b += 4;
    }
    for (; width; width--, a++, b++) {
        const u8 v = *a;
        *a = *b;
        *b = v;
    }
}

INSIDE void sink(u8* base, size at, size count, size width, void* function, void* with, int has_with)
{
    for (;;) {
        size child = 2 * at + 1;
        if (child >= count) return;
        if (child + 1 < count && compare(base + child * width, base + (child + 1) * width, function, with, has_with) < 0) child++;
        if (compare(base + at * width, base + child * width, function, with, has_with) >= 0) return;
        exchange(base + at * width, base + child * width, width);
        at = child;
    }
}

// Quicksort with the middle of three, short pieces by insertion, a heap where the pieces do not shrink. A comparison that
// contradicts itself cannot lead it out of the array.
INSIDE void sort(u8* base, size count, size width, void* function, void* with, int has_with)
{
    struct { u8* base; size count; int depth; } later[64];
    int waiting = 0, depth = 0;
    if (!width) return;
    for (size n = count; n; n >>= 1) depth += 2;
    for (;;) {
        while (count > 12) {
            if (depth-- == 0) {
                for (size i = count / 2; i--;) sink(base, i, count, width, function, with, has_with);
                for (size n = count; --n;) {
                    exchange(base, base + n * width, width);
                    sink(base, 0, n, width, function, with, has_with);
                }
                count = 0;
                break;
            }
            u8 *first = base, *middle = base + count / 2 * width, *last = base + (count - 1) * width;
            if (compare(middle, first, function, with, has_with) < 0) exchange(middle, first, width);
            if (compare(last, middle, function, with, has_with) < 0) {
                exchange(last, middle, width);
                if (compare(middle, first, function, with, has_with) < 0) exchange(middle, first, width);
            }
            u8* const pivot = base + width;  // the middle one waits here
            exchange(pivot, middle, width);
            u8 *low = pivot, *high = last;
            for (;;) {
                do low += width; while (low < last && compare(low, pivot, function, with, has_with) < 0);
                do high -= width; while (high > pivot && compare(high, pivot, function, with, has_with) > 0);
                if (low >= high) break;
                exchange(low, high, width);
            }
            exchange(pivot, high, width);
            const size left = (size)(high - base) / width, right = count - left - 1;
            u8* const after = high + width;
            if (left > right) {
                later[waiting].base = base, later[waiting].count = left, later[waiting++].depth = depth;
                base = after, count = right;
            } else {
                later[waiting].base = after, later[waiting].count = right, later[waiting++].depth = depth;
                count = left;
            }
        }
        for (size i = 1; i < count; i++)
            for (u8* at = base + i * width; at > base && compare(at - width, at, function, with, has_with) > 0; at -= width)
                exchange(at - width, at, width);
        if (!waiting) return;
        waiting--;
        base = later[waiting].base, count = later[waiting].count, depth = later[waiting].depth;
    }
}

void own_qsort(void* base, size count, size width, Compare function) { sort(base, count, width, (void*)function, 0, 0); }
void own_qsort_r(void* base, size count, size width, void* with, CompareWith function)
{
    sort(base, count, width, (void*)function, with, 1);
}

void* own_bsearch(const void* key, const void* base, size count, size width, Compare function)
{
    const u8* at = base;
    while (count) {
        const u8* const middle = at + count / 2 * width;
        const int way = function(key, middle);
        if (!way) return (void*)middle;
        if (way > 0) {
            at = middle + width;
            count = (count - 1) / 2;
        } else {
            count /= 2;
        }
    }
    return 0;
}
