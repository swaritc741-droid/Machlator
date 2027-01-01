// A program with some hundred pieces of code, for the store of translated code (run_store_test.py): it says a number that the
// test changes in its file, and with an argument it waits to be killed.
#include "bench.h"
extern int fflush(void*);
extern unsigned sleep(unsigned);

static volatile unsigned g_seed = 7;

// The test looks for this constant in the file and puts another in its place.
static unsigned __attribute__((noinline)) number_in_the_file(void)
{
    unsigned v;
#if defined(__x86_64__)
    __asm__ volatile("movl $0x5a17c0de, %0" : "=r"(v));
#else
    v = 0x5a17c0de;
#endif
    return v;
}

// Different code each, with loops, branches and calls.
#define PIECE(n)                                                                  \
    static unsigned __attribute__((noinline)) piece_##n(unsigned a, unsigned b)   \
    {                                                                             \
        unsigned h = a * (2u * n + 1) ^ b;                                        \
        for (unsigned i = 0; i < 3 + n % 5; i++) {                                \
            if (h & (1u << (n % 13))) h = (h >> 3) + n * 77u;                     \
            else h = h * 33u + i;                                                 \
        }                                                                         \
        return h;                                                                 \
    }
#define TEN(X, d) X(d##0) X(d##1) X(d##2) X(d##3) X(d##4) X(d##5) X(d##6) X(d##7) X(d##8) X(d##9)
#define ALL(X) TEN(X, 1) TEN(X, 2) TEN(X, 3) TEN(X, 4) TEN(X, 5) TEN(X, 6) TEN(X, 7) TEN(X, 8) TEN(X, 9)
ALL(PIECE)
#define ADDRESS(n) piece_##n,
static unsigned (*const g_pieces[])(unsigned, unsigned) = { ALL(ADDRESS) };

int main(int argc, char** argv)
{
    (void)argv;
    unsigned h = g_seed;
    for (int round = 0; round < 3; round++)
        for (size_t i = 0; i < sizeof g_pieces / sizeof g_pieces[0]; i++) h = g_pieces[i](h, (unsigned)i);
    printf("number %08x sum %08x at %d\n", number_in_the_file(), h, (int)((uintptr_t)&main >> 32));
    fflush(NULL);
    check(h == 0x597e53ceu, "the pieces add up");
    if (argc > 1) sleep(60);
    return finish();
}
