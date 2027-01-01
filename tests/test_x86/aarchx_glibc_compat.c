/* funopen(3) for glibc, on top of fopencookie(3); see aarchx_glibc_compat.h. */
#define _GNU_SOURCE
#include "aarchx_glibc_compat.h"
#if !defined(__BIONIC__)
#include <stdlib.h>
#include <sys/types.h>

typedef struct {
    const void *cookie;
    int (*r)(void *, char *, int);
    int (*w)(void *, const char *, int);
    int (*s)(void *, long long, int);
    int (*c)(void *);
} FcCookie;

static ssize_t fc_read(void *p, char *b, size_t n)
{
    FcCookie *f = p;
    return f->r ? (ssize_t)f->r((void *)f->cookie, b, (int)n) : -1;
}
static ssize_t fc_write(void *p, const char *b, size_t n)
{
    FcCookie *f = p;
    return f->w ? (ssize_t)f->w((void *)f->cookie, b, (int)n) : (ssize_t)n;
}
static int fc_seek(void *p, off64_t *o, int w)
{
    FcCookie *f = p;
    if (!f->s)
        return -1;
    int r = f->s((void *)f->cookie, (long long)*o, w);
    if (r >= 0)
        *o = r;
    return r >= 0 ? 0 : -1;
}
static int fc_close(void *p)
{
    FcCookie *f = p;
    int r = f->c ? f->c((void *)f->cookie) : 0;
    free(f);
    return r;
}

FILE *funopen(const void *cookie, int (*readfn)(void *, char *, int),
              int (*writefn)(void *, const char *, int),
              int (*seekfn)(void *, long long, int), int (*closefn)(void *))
{
    FcCookie *f = calloc(1, sizeof *f);
    if (!f)
        return NULL;
    f->cookie = cookie;
    f->r = readfn;
    f->w = writefn;
    f->s = seekfn;
    f->c = closefn;
    cookie_io_functions_t io = { fc_read, fc_write, fc_seek, fc_close };
    FILE *fp = fopencookie(f, readfn ? (writefn ? "r+" : "r") : "w", io);
    if (!fp)
        free(f);
    return fp;
}
#endif
