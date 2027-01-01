/* What the core test's host side hands to its x86-64 side (core_guest.c, core_host.c). */
#pragma once
typedef unsigned long u64;
typedef unsigned int u32;
typedef struct { double x, y; } Pt;
typedef struct { float r, g, b, a; } Col;
typedef struct { double x, y, w, h; } Rect;
typedef struct { u64 loc, len; } Range;
typedef struct { u64 a, b, c; } Big;
typedef struct { int a; short b; char c; } Small;

typedef struct Host {
    void (*check)(int ok, const char *what, u64 got, u64 want);
    u64 (*ten)(u64 a, u32 b, signed char c, unsigned short d, u64 e, u64 f, u64 g, u32 h, signed char i, u64 j);
    double (*mixed)(int a, double b, float c, u64 d, double e, float f, double g, double h, float i, double j, float k, double l);
    signed char (*small_out)(int v);
    int (*int_out)(long long v);
    float (*float_out)(float a, float b);
    Pt (*pt)(Pt p, double by);
    Col (*col)(Col c, float by);
    Rect (*rect)(Rect r, double by);
    Range (*range)(Range r, u64 by);
    Big (*big)(Big b, u64 by);
    Small (*small)(Small s, int by);
    int (*snprintf)(char *to, u64 n, const char *fmt, ...);
    int (*vsnprintf)(char *to, u64 n, const char *fmt, __builtin_va_list ap);
    int (*sscanf)(const char *from, const char *fmt, ...);
    void (*sort)(void *base, u64 n, u64 size, int (*cmp)(const void *, const void *));
    double (*fold)(double (*f)(double, int, float), int n);
    Pt (*map_pt)(Pt (*f)(Pt, int), Pt p, int n);
    Big (*map_big)(Big (*f)(Big, int), Big p, int n);
    int (*setjmp)(void *);
    void (*longjmp)(void *, int) __attribute__((noreturn));
    void *(*code_pages)(u64 bytes);
    int (*thread)(u64 *id, void *(*fn)(void *), void *arg);
    int (*join)(u64 id, void **out);
    u64 (*msgSend)(void *self, const char *sel, ...);
    void *objects[4];
    u64 (*no_signature)(u64 a, u64 b);
    double (*long_double)(long double v, int by);
    u64 (*call_raw)(u64 (*f)(u64, u64, u64, u64, u64, u64, u64, u64));
    volatile int *fault_page;
    void (*on_fault)(void *handler);
    u64 (*now)(void);
    void (*speed)(const char *what, u64 ns, u64 times);
    int (*sin_like)(int);
} Host;
