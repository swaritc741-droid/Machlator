/* glibc compatibility for the translator's sources (runtime/third_party/aarchx):
 * bionic provides funopen and TEMP_FAILURE_RETRY, glibc does not.  Force-included
 * (clang -include) into aarchx' C files by run_binit_test.py when the test is built
 * for a glibc host (the CI's ubuntu arm64 runner); a no-op for Android targets. */
#pragma once
#if !defined(__BIONIC__)
/* No _GNU_SOURCE here: glibc's dlfcn.h would then define Dl_info, which
   aarchx' android_compat.h defines itself for non-bionic targets. */
#include <dlfcn.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

/* mlr_heap.c uses mremap / MREMAP_MAYMOVE, which glibc declares only with _GNU_SOURCE;
   declare here so no file has to define it (abi.c's android_compat.h would then clash
   with glibc's Dl_info). */
#ifndef MREMAP_MAYMOVE
#define MREMAP_MAYMOVE 1
#endif
#ifndef MREMAP_FIXED
#define MREMAP_FIXED 2
#endif
extern void *mremap(void *__old_address, size_t __old_size, size_t __new_size, int __flags, ...);

#ifndef TEMP_FAILURE_RETRY
#define TEMP_FAILURE_RETRY(exp)                                            \
    ({                                                                     \
        __typeof__(exp) _rc;                                               \
        do {                                                               \
            _rc = (exp);                                                   \
        } while (_rc == -1 && errno == EINTR);                             \
        _rc;                                                               \
    })
#endif

#ifdef __cplusplus
extern "C" {
#endif
/* BSD funopen(3) built on glibc's fopencookie(3) (see aarchx_glibc_compat.c). */
FILE *funopen(const void *cookie, int (*readfn)(void *, char *, int),
              int (*writefn)(void *, const char *, int),
              int (*seekfn)(void *, long long, int), int (*closefn)(void *));
#ifdef __cplusplus
}
#endif
#endif
