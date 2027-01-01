// What the test programs need of macOS: there is no SDK here, so the declarations are written out.
#pragma once
typedef unsigned long size_t;
typedef long ssize_t;
typedef unsigned char uint8_t;
typedef unsigned int uint32_t;
typedef int int32_t;
typedef unsigned long long uint64_t;
typedef long long int64_t;
typedef unsigned long uintptr_t;
#define NULL ((void*)0)
#ifdef __cplusplus
#undef NULL
#define NULL nullptr
extern "C" {
#endif
int printf(const char*, ...);
int snprintf(char*, size_t, const char*, ...);
int sscanf(const char*, const char*, ...);
int strcmp(const char*, const char*);
int strncmp(const char*, const char*, size_t);
size_t strlen(const char*);
void* memcpy(void*, const void*, size_t);
void* memset(void*, int, size_t);
int memcmp(const void*, const void*, size_t);
void* malloc(size_t);
void* calloc(size_t, size_t);
void* realloc(void*, size_t);
void free(void*);
void exit(int);
void abort(void);
#ifdef __cplusplus
}
#endif

static int g_failed;
static void check(int ok, const char* what)
{
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) g_failed++;
}
static int finish(void)
{
    printf("%s\n", g_failed ? "failed" : "all passed");
    return g_failed != 0;
}
