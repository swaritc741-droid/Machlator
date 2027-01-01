// What is of another size or kind on macOS than on Linux: before any header of the C++ library.
#pragma once

#define ____mbstate_t_defined 1
typedef union {
    char __mbstate8[128];
    long long _mbstateL;
} __mbstate_t;
struct _opaque_pthread_mutex_t {  // the name is in the names of functions
    long sig;
    char opaque[56];
};
#define __GTHREAD_LEGACY_MUTEX_T ::_opaque_pthread_mutex_t
#undef __INT64_TYPE__
#define __INT64_TYPE__ long long  // streamoff, as its functions are named there
