// rename(2) fault injection for the install/write tests. MLR_FAIL_RENAME_SUFFIXES is a comma-separated
// list of path endings whose rename fails with EPERM; every other rename is passed through. macOS dyld interposition
// (the runners put this dylib into DYLD_INSERT_LIBRARIES): Java's File.renameTo reaches the same libc rename on the host.
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static bool ends_with_part(const char* text, const char* suffix, size_t suffix_len) {
    const size_t n = strlen(text);
    return n >= suffix_len && memcmp(text + n - suffix_len, suffix, suffix_len) == 0;
}

static bool wanted(const char* path) {
    const char* list = getenv("MLR_FAIL_RENAME_SUFFIXES");
    if (!list) return false;
    for (const char* p = list; *p;) {
        const char* comma = strchr(p, ',');
        const size_t len = comma ? (size_t)(comma - p) : strlen(p);
        if (len && ends_with_part(path, p, len)) return true;
        if (!comma) break;
        p = comma + 1;
    }
    return false;
}

static int fail_rename(const char* old, const char* newpath) {
    if (wanted(newpath)) {
        fprintf(stderr, "test fault: rename %s -> %s fails\n", old, newpath);
        errno = EPERM;
        return -1;
    }
    return renameat(AT_FDCWD, old, AT_FDCWD, newpath);
}

typedef struct { const void* replacement; const void* replacee; } interpose_t;
extern int rename(const char*, const char*);
__attribute__((used)) static const interpose_t interposers[]
    __attribute__((section("__DATA,__interpose"))) = {
        {(const void*)fail_rename, (const void*)rename},
};
