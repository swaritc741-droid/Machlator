/* glibc has no funopen(3): declaration only; aarchx_glibc_compat.c provides it.
   Force-included into mlr_host.c on glibc hosts (see run_binit_test.py). */
#pragma once
#if !defined(__BIONIC__)
#include <stdio.h>
FILE *funopen(const void *cookie, int (*readfn)(void *, char *, int),
              int (*writefn)(void *, const char *, int),
              int (*seekfn)(void *, long long, int), int (*closefn)(void *));
#endif
