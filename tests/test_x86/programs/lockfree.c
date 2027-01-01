// Lists several threads share without a lock, the way old game engines keep their jobs: the head and a count of its changes are
// sixteen bytes, read whole and exchanged whole (cmpxchg16b). An exchange wrongly told as done loses a job, and the game waits for ever.
#include "bench.h"

int pthread_create(void**, const void*, void* (*)(void*), void*);
int pthread_join(void*, void**);

enum { kThreads = 6, kNodes = 48, kRounds = 60000 };
typedef unsigned __int128 Whole;
typedef long Pair __attribute__((vector_size(16)));
typedef struct Node { struct Node* next; int held; long body[2]; } Node;
typedef struct { Node* first; long changes; } Head;

static volatile Pair g_free, g_ready;  // two lists
static Node g_nodes[kNodes];
static volatile int g_wrong_holder, g_wrong_body;
static long g_told[kThreads + 1];  // exchanges each thread was told to have done

static Head read_head(volatile Pair* list)
{
    Pair p = *list;  // one movdqa / movaps
    return (Head){(Node*)p[0], p[1]};
}

// What was there: the same as `was` when the exchange was done.
__attribute__((always_inline)) static inline int exchange(volatile Pair* list, Head* was, Head now)
{
    Whole a = (Whole)(unsigned long)was->first | (Whole)(unsigned long)was->changes << 64;
    Whole b = (Whole)(unsigned long)now.first | (Whole)(unsigned long)now.changes << 64;
    Whole seen = __sync_val_compare_and_swap((volatile Whole*)list, a, b);
    if (seen == a) return 1;
    was->first = (Node*)(unsigned long)seen, was->changes = (long)(unsigned long)(seen >> 64);
    return 0;
}

#if defined(__x86_64__)
// As compilers wrote it: the flag of the exchange kept with sete, a compare of the count just before it.
__attribute__((noinline)) static int put_if_unchanged(volatile Pair* list, Node* n, long changes)
{
    Head h = read_head(list);
    unsigned char done = 0;
    Node* first = h.first;
    long count = h.changes;
    __asm__ volatile("cmpq %[want], %%rdx\n\tjne 1f\n\tmovq %%rax, (%%rbx)\n\tleaq 1(%%rdx), %%rcx\n\tlock; cmpxchg16b (%[list])\n\tsete %[done]\n1:"
                     : "+a"(first), "+d"(count), [done] "+r"(done)
                     : [want] "r"(changes), [list] "r"(list), "b"(n)
                     : "rcx", "cc", "memory");
    return done;
}
#else
static int put_if_unchanged(volatile Pair* list, Node* n, long changes)
{
    Head h = read_head(list);
    if (h.changes != changes) return 0;
    n->next = h.first;
    return exchange(list, &h, (Head){n, changes + 1});
}
#endif

static void put(volatile Pair* list, Node* n, long* told)
{
    Head h = read_head(list);
    do n->next = h.first;
    while (!exchange(list, &h, (Head){n, h.changes + 1}));
    ++*told;
}

static Node* take(volatile Pair* list, long* told)
{
    Head h = read_head(list);
    do
        if (!h.first) return 0;
    while (!exchange(list, &h, (Head){h.first->next, h.changes + 1}));
    ++*told;
    return h.first;
}

static void* work(void* arg)
{
    long me = (long)arg, told = 0;
    for (int i = 0; i < kRounds; i++) {
        volatile Pair *from = (i + me) % 2 ? &g_free : &g_ready, *to = i % 3 ? &g_ready : &g_free;
        Node* n = take(from, &told);
        if (!n) continue;
        if (__sync_lock_test_and_set(&n->held, 1)) __sync_fetch_and_add(&g_wrong_holder, 1);
        n->body[0] = me, n->body[1] = i;
        if (n->body[0] != me || n->body[1] != i) __sync_fetch_and_add(&g_wrong_body, 1);
        __sync_lock_release(&n->held);
        if (i % 4) {
            put(to, n, &told);
        } else {
            while (!put_if_unchanged(to, n, read_head(to).changes)) {}
            told++;
        }
    }
    g_told[me] = told;
    return 0;
}

int main(void)
{
    for (int i = 0; i < kNodes; i++) put(i % 2 ? &g_free : &g_ready, &g_nodes[i], &g_told[kThreads]);
    // alone first
    Head h = read_head(&g_ready);
    check(h.changes == kNodes / 2 && h.first == &g_nodes[kNodes - 2], "the list as made");
    Head old = {h.first, h.changes - 1};
    check(!exchange(&g_ready, &old, (Head){0, 1}) && old.first == h.first && old.changes == h.changes, "an exchange that must fail gives what is there");
    Head other = {&g_nodes[1], h.changes};
    check(!exchange(&g_ready, &other, (Head){0, 1}) && other.first == h.first && other.changes == h.changes, "the same with only the address wrong");
    check(!put_if_unchanged(&g_ready, &g_nodes[0], h.changes - 1) && read_head(&g_ready).changes == h.changes, "a put with an old count");

    void* t[kThreads];
    for (long i = 0; i < kThreads; i++) pthread_create(&t[i], 0, work, (void*)i);
    for (int i = 0; i < kThreads; i++) pthread_join(t[i], 0);
    long told = 0, there = 0;
    for (int i = 0; i <= kThreads; i++) told += g_told[i];
    static char seen[kNodes];
    int twice = 0;
    for (int l = 0; l < 2; l++)
        for (Node* n = read_head(l ? &g_free : &g_ready).first; n && there <= kNodes; n = n->next, there++)
            twice += seen[n - g_nodes]++ != 0;
    check(there == kNodes && !twice, "every node is in a list once");
    check(!g_wrong_holder && !g_wrong_body, "no node was with two threads at a time");
    check(told == read_head(&g_free).changes + read_head(&g_ready).changes, "as many exchanges as were told to be done");
    if (g_failed) printf("nodes %ld of %d, twice %d, held twice %d, told %ld, done %ld\n", there, kNodes, twice, g_wrong_holder, told,
                         read_head(&g_free).changes + read_head(&g_ready).changes);
    return finish();
}
