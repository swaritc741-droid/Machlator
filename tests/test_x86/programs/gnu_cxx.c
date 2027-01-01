/* Loads gnu_cxx_test.cpp, made into a Mac library by tools/build_gnu_cxx.py --test, and runs it: the library names
 * /usr/lib/libstdc++.6.dylib, which the runtime has a copy of. Its place is the first argument. */
#include "bench.h"

extern void* dlopen(const char*, int);
extern void* dlsym(void*, const char*);
extern char* dlerror(void);
int snprintf(char*, size_t, const char*, ...);
int getpid(void);

int main(int argc, char** argv)
{
    void* lib = dlopen(argv[1], 2);
    if (!lib) {
        printf("FAIL %s\n", dlerror());
        return 1;
    }
    int (*test)(const char*) = (int (*)(const char*))dlsym(lib, "gnu_cxx_test");
    check(test != 0, "the library and its function");
    char name[60];  // the variants of this test run side by side
    snprintf(name, sizeof name, "/tmp/mlr_gnu_cxx_test_%d.txt", getpid());
    const int bad = test ? test(name) : 1;
    check(!bad, "the C++ library");
    return finish();
}
