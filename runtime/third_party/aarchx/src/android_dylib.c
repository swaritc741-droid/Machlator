/*
 * Loading the dylibs a Mach-O executable depends on, and looking their exports
 * up by name.
 *
 * A macOS program is almost never one image: its LC_LOAD_DYLIB commands name
 * the libraries it was linked against (and often bundled frameworks), and the
 * loader must map them and bind their symbols.  AArchX's dyld.c does this on
 * macOS; on Android we do the smallest thing that works:
 *
 *   1. read the main image's LC_LOAD_DYLIB / LC_LOAD_WEAK_DYLIB / LC_REEXPORT_DYLIB
 *      commands -> the install names;
 *   2. find each one on disk: next to the main executable (bundled dylibs are
 *      usually there), or at the install name itself; @loader_path/@executable_path
 *      and @rpath are expanded to the main image's directory;
 *   3. ocerz_load_dylib() maps it (the image's vmaddr starts at 0, so the
 *      loader picks a guest region and slides it there);
 *   4. walk its export trie and remember every name's address.
 *
 * The import binding (src/android_imports.c) asks this table before the Android
 * bridge: a symbol a bundled dylib exports is the dylib's, not the bridge's.
 */
#include "ocerz/types.h"
#include "ocerz/mem.h"
#include "ocerz/loader.h"
#include "ocerz/android_compat.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int ocerz_android_bind_imports_at(const char *path, uint64_t slide, int *unknown_out);
int ocerz_android_objc_register_classes(const char *path, uint64_t slide);
int ocerz_android_objc_fix_selrefs(const char *path, uint64_t slide);
int ocerz_android_objc_run_loads(const char *path, uint64_t slide);
int ocerz_android_run_init_funcs(const char *path, uint64_t slide);

#define ANDROID_DYLIB_MAX 32
#define ANDROID_DYLIB_SYM_MAX 65536

struct android_dylib {
    char path[1024];
    uint64_t load_base;
    uint64_t slide;
    uint64_t lo, hi;
};
static struct android_dylib g_dylibs[ANDROID_DYLIB_MAX];
static int g_dylibs_n;

struct android_dylib_sym {
    char *name;
    uint64_t addr;
};
static struct android_dylib_sym *g_syms;
static int g_syms_n, g_syms_cap;

static void sym_add(const char *name, uint64_t addr)
{
    if (!name || !*name || !addr)
        return;
    if (g_syms_n == g_syms_cap) {
        int nc = g_syms_cap ? g_syms_cap * 2 : 1024;
        struct android_dylib_sym *p = (struct android_dylib_sym *)realloc(g_syms, (size_t)nc * sizeof *p);
        if (!p)
            return;
        g_syms = p;
        g_syms_cap = nc;
    }
    g_syms[g_syms_n].name = strdup(name);
    g_syms[g_syms_n].addr = addr;
    g_syms_n++;
}

uint64_t ocerz_android_dylib_lookup(const char *name)
{
    if (!name)
        return 0;
    for (int i = 0; i < g_syms_n; i++)
        if (strcmp(g_syms[i].name, name) == 0)
            return g_syms[i].addr;
    return 0;
}

int ocerz_android_dylib_count(void) { return g_dylibs_n; }
int ocerz_android_dylib_sym_count(void) { return g_syms_n; }

/* ---- reading a file's mach header and export trie ---------------------- */

static int read_u32(const uint8_t *p) { return (int)(uint32_t)p[0] | (int)(uint32_t)p[1] << 8 |
                                                 (int)(uint32_t)p[2] << 16 | (int)(uint32_t)p[3] << 24; }

static uint64_t uleb(const uint8_t **pp, const uint8_t *end)
{
    uint64_t r = 0;
    int shift = 0;
    const uint8_t *p = *pp;
    while (p < end && shift < 64) {
        uint8_t b = *p++;
        r |= (uint64_t)(b & 0x7f) << shift;
        if (!(b & 0x80))
            break;
        shift += 7;
    }
    *pp = p;
    return r;
}

struct trie_ctx {
    const uint8_t *start, *end;
    uint64_t load_base;
    char name[4096];
};

static void trie_walk(struct trie_ctx *w, uint64_t off, size_t len, int depth)
{
    if (depth > 256 || off >= (uint64_t)(w->end - w->start))
        return;
    const uint8_t *p = w->start + off;
    uint64_t term = uleb(&p, w->end);
    if (p >= w->end || term >= (uint64_t)(w->end - p))
        return;
    const uint8_t *after = p + term;
    if (term) {
        const uint8_t *tp = p;
        uint64_t flags = uleb(&tp, after);
        uint64_t value = 0;
        if (!(flags & 0x08)) {   /* 0x08 = weak definition (no address here) */
            uint64_t raw = uleb(&tp, after);
            /* 0x02 = absolute symbol (the value is the address); else a vmaddr offset from load_base */
            value = (flags & 0x03) == 0x02 ? raw : w->load_base + raw;
        }
        w->name[len] = '\0';
        if (value)
            sym_add(w->name, value);
    }
    p = after;
    if (p >= w->end)
        return;
    uint8_t children = *p++;
    for (uint8_t i = 0; i < children && p < w->end; i++) {
        size_t elen = strnlen((const char *)p, (size_t)(w->end - p));
        if (elen == (size_t)(w->end - p) || len + elen >= sizeof w->name - 1)
            return;
        memcpy(w->name + len, p, elen);
        p += elen + 1;
        uint64_t child = uleb(&p, w->end);
        trie_walk(w, child, len + elen, depth + 1);
    }
}

/* Walk the export trie of the image at `path` and add every export to the table,
   with addresses based at `load_base`.  Returns the number of names added. */
static int add_exports(const char *path, uint64_t load_base)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return 0;
    uint64_t slice = 0;
    struct mach_header_64 mh;
    if (ocerz_macho_slice_off(fd, &slice) != OCERZ_OK ||
        pread(fd, &mh, sizeof mh, (off_t)slice) != (ssize_t)sizeof mh || mh.magic != 0xfeedfacfu) {
        close(fd);
        return 0;
    }
    uint8_t *cmds = (uint8_t *)malloc(mh.sizeofcmds);
    if (!cmds) { close(fd); return 0; }
    if (pread(fd, cmds, mh.sizeofcmds, (off_t)(slice + sizeof mh)) != (ssize_t)mh.sizeofcmds) {
        free(cmds); close(fd); return 0;
    }
    uint64_t toff = 0, tsize = 0;
    uint32_t at = 0;
    for (uint32_t i = 0; i < mh.ncmds; i++) {
        if (at + 8 > mh.sizeofcmds) break;
        int cmd = read_u32(cmds + at);
        int cs = read_u32(cmds + at + 4);
        if (cs < 8 || at + (uint32_t)cs > mh.sizeofcmds) break;
        if (cmd == (int)0x80000033u) {          /* LC_DYLD_EXPORTS_TRIE */
            toff = (uint32_t)read_u32(cmds + at + 8);
            tsize = (uint32_t)read_u32(cmds + at + 12);
        } else if (cmd == 0x22 || cmd == (int)0x80000022u) {  /* LC_DYLD_INFO / _ONLY */
            toff = (uint32_t)read_u32(cmds + at + 0x28);
            tsize = (uint32_t)read_u32(cmds + at + 0x2c);
        }
        at += (uint32_t)cs;
    }
    free(cmds);
    if (!toff || !tsize) { close(fd); return 0; }
    uint8_t *trie = (uint8_t *)malloc((size_t)tsize);
    if (!trie) { close(fd); return 0; }
    if (pread(fd, trie, (size_t)tsize, (off_t)(slice + toff)) != (ssize_t)tsize) {
        free(trie); close(fd); return 0;
    }
    close(fd);
    int before = g_syms_n;
    struct trie_ctx w;
    memset(&w, 0, sizeof w);
    w.start = trie;
    w.end = trie + tsize;
    w.load_base = load_base;
    trie_walk(&w, 0, 0, 0);
    free(trie);
    return g_syms_n - before;
}

/* ---- finding a dylib on disk ------------------------------------------- */

static int file_exists(const char *p) { return access(p, R_OK) == 0; }

/* LC_RPATH directories collected from the main image and every dylib loaded so
 * far.  A bundled game puts its frameworks under "Frameworks/Foo.framework" and
 * links them as "@rpath/Frameworks/Foo.framework/Foo"; dyld walks each image's
 * LC_RPATH list in order.  @loader_path and @executable_path in an rpath are the
 * directory of the image that declares it (the main image's for the loader). */
#define ANDROID_RPATH_MAX 16
static char g_rpaths[ANDROID_RPATH_MAX][1024];
static int g_rpaths_n;

static void rpath_add(const char *dir)
{
    if (!dir || !*dir || g_rpaths_n >= ANDROID_RPATH_MAX)
        return;
    for (int i = 0; i < g_rpaths_n; i++)
        if (strcmp(g_rpaths[i], dir) == 0)
            return;
    snprintf(g_rpaths[g_rpaths_n], sizeof g_rpaths[0], "%s", dir);
    g_rpaths_n++;
}

/* Read the LC_RPATH commands of the image at `path`; `image_dir` is the
 * directory the image lives in, substituted for @loader_path/@executable_path. */
static void scan_rpaths(const char *path, const char *image_dir)
{
    if (!path || g_rpaths_n >= ANDROID_RPATH_MAX)
        return;
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return;
    uint64_t slice = 0;
    struct mach_header_64 mh;
    if (ocerz_macho_slice_off(fd, &slice) != OCERZ_OK ||
        pread(fd, &mh, sizeof mh, (off_t)slice) != (ssize_t)sizeof mh || mh.magic != 0xfeedfacfu) {
        close(fd);
        return;
    }
    uint8_t *cmds = (uint8_t *)malloc(mh.sizeofcmds);
    if (!cmds) { close(fd); return; }
    if (pread(fd, cmds, mh.sizeofcmds, (off_t)(slice + sizeof mh)) != (ssize_t)mh.sizeofcmds) {
        free(cmds); close(fd); return;
    }
    close(fd);
    uint32_t at = 0;
    for (uint32_t i = 0; i < mh.ncmds; i++) {
        if (at + 8 > mh.sizeofcmds) break;
        uint32_t cmd = read_u32(cmds + at), cs = read_u32(cmds + at + 4);
        if (cs < 12 || at + cs > mh.sizeofcmds) break;
        if (cmd == 0x8000001cu /* LC_RPATH */) {
            uint32_t off = read_u32(cmds + at + 8);
            if (off < cs) {
                const char *rp = (const char *)(cmds + at + off);
                char buf[1024];
                if (!strncmp(rp, "@loader_path", 12) || !strncmp(rp, "@executable_path", 16)) {
                    const char *rest = strchr(rp, '/');
                    snprintf(buf, sizeof buf, "%s%s", image_dir, rest ? rest : "");
                } else if (rp[0] == '/') {
                    snprintf(buf, sizeof buf, "%s", rp);
                } else {
                    snprintf(buf, sizeof buf, "%s/%s", image_dir, rp);
                }
                rpath_add(buf);
            }
        }
        at += cs;
    }
    free(cmds);
}

/* Resolve an install name (e.g. "@rpath/libfoo.dylib", "@loader_path/x.dylib",
   "/usr/lib/libexe.dylib") to a path on disk, relative to the main image's
   directory `dir`.  Returns 0 when the library is not bundled. */
static char g_exe_dir[1024];   /* the main image's directory (for @executable_path) */

static int resolve_dylib(const char *dir, const char *install, char *out, size_t cap)
{
    if (!install || !*install)
        return 0;
    const char *base = strrchr(install, '/');
    base = base ? base + 1 : install;
    /* 1) next to the main image (bundled dylibs are usually there) */
    snprintf(out, cap, "%s/%s", dir, base);
    if (file_exists(out))
        return 1;
    /* 1b) a relative install name with subdirectories: dir/install */
    if (install[0] != '/' && install[0] != '@') {
        snprintf(out, cap, "%s/%s", dir, install);
        if (file_exists(out))
            return 1;
    }
    /* 2) @rpath: try each LC_RPATH directory in order (dyld's rule) */
    if (!strncmp(install, "@rpath/", 7)) {
        const char *rest = install + 7;
        for (int i = 0; i < g_rpaths_n; i++) {
            snprintf(out, cap, "%s/%s", g_rpaths[i], rest);
            if (file_exists(out))
                return 1;
        }
    }
    /* 2b) @loader_path/@executable_path: relative to the main image's dir */
    if (!strncmp(install, "@loader_path/", 13) || !strncmp(install, "@executable_path/", 17)) {
        const char *rest = strchr(install, '/');
        if (rest) {
            const char *base_dir = !strncmp(install, "@executable_path/", 17) ? g_exe_dir : dir;
            snprintf(out, cap, "%s%s", base_dir, rest);
            if (file_exists(out))
                return 1;
        }
    }
    /* 3) the install name itself (an absolute path) */
    if (install[0] == '/' && file_exists(install)) {
        snprintf(out, cap, "%s", install);
        return 1;
    }
    return 0;
}

static int dylib_already(const char *path)
{
    for (int k = 0; k < g_dylibs_n; k++)
        if (strcmp(g_dylibs[k].path, path) == 0)
            return 1;
    return 0;
}

static void load_dylib_deps(const char *self_path, const char *self_dir, int depth, int *loaded);

/* Load one dylib (unless already loaded): its exports index first, then its own
   dependencies (depth first, so an import of this dylib can bind to a symbol a
   dependency defines), then its imports and Objective-C content. */
static int load_one_dylib(const char *path, int depth, int *loaded)
{
    if (g_dylibs_n >= ANDROID_DYLIB_MAX || dylib_already(path))
        return 0;
    OcerzImage img;
    memset(&img, 0, sizeof img);
    if (ocerz_load_dylib(path, &img) != OCERZ_OK) {
        fprintf(stderr, "ocerz: dylib %s failed to load\n", path);
        return 0;
    }
    struct android_dylib *d = &g_dylibs[g_dylibs_n++];
    snprintf(d->path, sizeof d->path, "%s", path);
    d->load_base = img.load_base;
    d->slide = img.slide;
    d->lo = img.vmaddr_lo;
    d->hi = img.vmaddr_hi;
    add_exports(path, img.load_base);
    char ddir[1024];
    snprintf(ddir, sizeof ddir, "%s", path);
    char *ds = strrchr(ddir, '/');
    if (ds) *ds = '\0'; else snprintf(ddir, sizeof ddir, ".");
    scan_rpaths(path, ddir);
    if (depth < 16)
        load_dylib_deps(path, ddir, depth + 1, loaded);
    /* bind this dylib's imports now that every dependency's exports are indexed,
       and register its Objective-C classes / selectors with the host runtime */
    {
        int nunk = 0;
        int nb = ocerz_android_bind_imports_at(path, img.slide, &nunk);
        (void)nb; (void)nunk;
        int nc = ocerz_android_objc_register_classes(path, img.slide);
        int ns = ocerz_android_objc_fix_selrefs(path, img.slide);
        if (nc > 0 || ns > 0)
            fprintf(stderr, "ocerz: dylib %s objc: %d classes, %d selrefs\n", path, nc, ns);
    }
    (*loaded)++;
    fprintf(stderr, "ocerz: dylib %s -> base=%#llx exports=%d\n", path,
            (unsigned long long)img.load_base, g_syms_n);
    return 1;
}

/* Read the LC_LOAD_DYLIB-family commands of the image at `self_path` and load
   each dependency (recursively).  `self_dir` is the directory of that image;
   @loader_path in a dependency name is relative to it. */
static void load_dylib_deps(const char *self_path, const char *self_dir, int depth, int *loaded)
{
    int fd = open(self_path, O_RDONLY);
    if (fd < 0)
        return;
    uint64_t slice = 0;
    struct mach_header_64 mh;
    if (ocerz_macho_slice_off(fd, &slice) != OCERZ_OK ||
        pread(fd, &mh, sizeof mh, (off_t)slice) != (ssize_t)sizeof mh || mh.magic != 0xfeedfacfu) {
        close(fd);
        return;
    }
    uint8_t *cmds = (uint8_t *)malloc(mh.sizeofcmds);
    if (!cmds) { close(fd); return; }
    if (pread(fd, cmds, mh.sizeofcmds, (off_t)(slice + sizeof mh)) != (ssize_t)mh.sizeofcmds) {
        free(cmds); close(fd); return;
    }
    close(fd);
    uint32_t at = 0;
    for (uint32_t i = 0; i < mh.ncmds; i++) {
        if (at + 8 > mh.sizeofcmds) break;
        int cmd = read_u32(cmds + at);
        int cs = read_u32(cmds + at + 4);
        if (cs < 8 || at + (uint32_t)cs > mh.sizeofcmds) break;
        /* LC_LOAD_DYLIB 0x0c, LC_LOAD_WEAK_DYLIB 0x80000018, LC_REEXPORT_DYLIB 0x8000001f */
        if (cmd != 0x0c && cmd != (int)0x80000018u && cmd != (int)0x8000001fu) {
            at += (uint32_t)cs;
            continue;
        }
        uint32_t name_off = (uint32_t)read_u32(cmds + at + 8);
        const char *install = (const char *)(cmds + at + name_off);
        at += (uint32_t)cs;
        char path[1024];
        if (!resolve_dylib(self_dir, install, path, sizeof path))
            continue;
        load_one_dylib(path, depth, loaded);
    }
    free(cmds);
}

/* Load the dylibs the image at `main_path` names (and their dependencies), and
   index their exports.  Returns the number of dylibs loaded. */
int ocerz_android_load_dylibs(const char *main_path)
{
    if (!main_path || g_dylibs_n >= ANDROID_DYLIB_MAX)
        return 0;
    char dir[1024];
    snprintf(dir, sizeof dir, "%s", main_path);
    char *slash = strrchr(dir, '/');
    if (slash) *slash = '\0'; else snprintf(dir, sizeof dir, ".");
    snprintf(g_exe_dir, sizeof g_exe_dir, "%s", dir);
    int fd = open(main_path, O_RDONLY);
    if (fd < 0)
        return 0;
    uint64_t slice = 0;
    struct mach_header_64 mh;
    if (ocerz_macho_slice_off(fd, &slice) != OCERZ_OK ||
        pread(fd, &mh, sizeof mh, (off_t)slice) != (ssize_t)sizeof mh || mh.magic != 0xfeedfacfu ||
        mh.filetype != 0x2 /* MH_EXECUTE */) {
        close(fd);
        return 0;
    }
    close(fd);
    scan_rpaths(main_path, dir);
    int loaded = 0;
    load_dylib_deps(main_path, dir, 0, &loaded);
    fprintf(stderr, "ocerz: %d dylibs loaded, %d exports indexed\n", g_dylibs_n, g_syms_n);
    return loaded;
}

/* Run the loaded dylibs' Objective-C +load methods and C++ static constructors.
 * dyld runs a dependency's initializers before the image that names it; the
 * loader appended a dependency after its parent, so walk the list backwards.
 * Called from ocerz_android_run after ocerz_setup_stack (guest code runs here,
 * so the stack must exist and the ObjC msgSend bridge entries must be
 * registered already).  A dylib's +load and constructors used to be skipped
 * (only the main image's ran), so a framework that registers itself in +load
 * or a static constructor never did. */
void ocerz_android_dylib_run_inits(void)
{
    for (int i = g_dylibs_n - 1; i >= 0; i--)
        ocerz_android_objc_run_loads(g_dylibs[i].path, g_dylibs[i].slide);
    for (int i = g_dylibs_n - 1; i >= 0; i--)
        ocerz_android_run_init_funcs(g_dylibs[i].path, g_dylibs[i].slide);
}
