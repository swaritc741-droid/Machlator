/*
 * The translator's own heap (Machlator). A program's garbage collector stops the other threads wherever they are, also
 * inside the C library's allocator, and from then on takes no memory itself. The translator may have to: the collector's
 * code is translated when it first runs. Everything it allocates therefore comes from here, under a lock no thread is
 * stopped with (ocerz_critical_enter).
 *
 * To be included before the other headers of a .c file: what they define inline allocates here too.
 */
#ifndef OCERZ_MLR_HEAP_H
#define OCERZ_MLR_HEAP_H

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

void *ocerz_malloc(size_t n);
void *ocerz_calloc(size_t n, size_t size);
void *ocerz_realloc(void *p, size_t n);
void ocerz_free(void *p);
char *ocerz_strdup(const char *s);

#undef malloc
#undef calloc
#undef realloc
#undef free
#undef strdup
#define malloc ocerz_malloc
#define calloc ocerz_calloc
#define realloc ocerz_realloc
#define free ocerz_free
#define strdup ocerz_strdup

#endif
