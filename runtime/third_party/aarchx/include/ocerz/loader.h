/*
 * Mach-O image loading and process-image bootstrap.
 */
#ifndef OCERZ_LOADER_H
#define OCERZ_LOADER_H

#include "ocerz/types.h"

struct OcerzVM;

typedef struct OcerzImage {
    uint64_t entry;
    int entry_is_unixthread;
    uint64_t mh_gaddr;
    uint64_t vmaddr_lo;
    uint64_t vmaddr_hi;
    uint64_t slide;
    int is_pie;
    int filetype;          /* MH_EXECUTE, MH_DYLIB, ... as the header says */
    uint64_t load_base;    /* the address the image's __TEXT vmaddr is mapped at (after slide) */
    char path[1024];
} OcerzImage;

int ocerz_load_image(const char *path, OcerzImage *img);

/* File offset of the x86_64 slice (0 for a thin Mach-O; fat_arch.offset for a universal one). */
int ocerz_macho_slice_off(int fd, uint64_t *slice_off);

/* Load a dylib the same way but the image's own vmaddr base is chosen for it
   (ocerz_map_anywhere): a dylib's segments start at vmaddr 0, which cannot be
   mapped where they say.  Returns OCERZ_OK and fills img; entry is 0 (a dylib
   has no entry point). */
int ocerz_load_dylib(const char *path, OcerzImage *img);
int ocerz_setup_stack(struct OcerzVM *vm, const OcerzImage *img, int argc, char **argv, char **envp);

#if !defined(__APPLE__)
/* Android: register an image's thread-local variables (the __thread_vars TLV
   descriptors) and give each descriptor the per-thread accessor.  Called by the
   loader after the image is mapped and rebased; returns the number of
   descriptors (0 when the image has none). */
int ocerz_android_tlv_register(const OcerzImage *img);
#endif

#endif
