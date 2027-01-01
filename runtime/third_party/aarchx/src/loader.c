/*
 * Mach-O image loading for the guest: pick the x86_64 slice out of a fat
 * binary, read the load commands, and lay the segments out in guest memory.
 * Reads are done at explicit offsets rather than by mapping the file, so a fat
 * slice needs no separate mapping and a truncated or malformed image fails the
 * read instead of faulting later.
 */
#include "ocerz/loader.h"
#include "ocerz/mem.h"

#if defined(__APPLE__)
#include <mach-o/loader.h>
#else
#include "ocerz/android_compat.h"
#endif
#if defined(__APPLE__)
#include <mach-o/fat.h>
#include <mach/machine.h>
#endif

#include <fcntl.h>
#include <unistd.h>
#include <stdlib.h>
#include <sys/mman.h>

#define OCERZ_X86_THREAD_STATE64 4
#define OCERZ_X86_THREAD_STATE64_RIP_INDEX 16

static uint32_t swap32(uint32_t v)
{
    return ((v & 0x000000ffu) << 24) | ((v & 0x0000ff00u) << 8) |
           ((v & 0x00ff0000u) >> 8) | ((v & 0xff000000u) >> 24);
}

static uint64_t swap64(uint64_t v)
{
    return ((uint64_t)swap32((uint32_t)v) << 32) | swap32((uint32_t)(v >> 32));
}

static int read_exact(int fd, void *buf, size_t len, off_t off)
{
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < len) {
        ssize_t n = pread(fd, p + got, len - got, off + (off_t)got);
        if (n < 0)
            return OCERZ_EIO;
        if (n == 0)
            return OCERZ_EFORMAT;
        got += (size_t)n;
    }
    return OCERZ_OK;
}

static uint64_t uleb64(const uint8_t **pp, const uint8_t *end)
{
    uint64_t v = 0;
    unsigned shift = 0;
    while (*pp < end && shift < 64) {
        uint8_t b = *(*pp)++;
        v |= (uint64_t)(b & 0x7fu) << shift;
        if (!(b & 0x80u))
            break;
        shift += 7;
    }
    return v;
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static uint16_t rd16(const uint8_t *p) { return (uint16_t)((uint32_t)p[0] | (uint32_t)p[1] << 8); }
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | (uint64_t)rd32(p + 4) << 32; }
static void wr64(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

/* Add `slide` to the pointer (or 32-bit pc-relative value) at `vmaddr`, the way
   dyld's REBASE opcodes do.  type: 1 = pointer, 2 = text absolute 32,
   3 = text pc-relative 32. */
static void apply_rebase_at(uint64_t vmaddr, uint64_t slide, int type)
{
    if (!slide)
        return;
    uint8_t *p = (uint8_t *)ocerz_g2h(vmaddr);
    if (!p)
        return;
    if (type == 1) {
        uint64_t v;
        memcpy(&v, p, 8);
        v += slide;
        memcpy(p, &v, 8);
    } else if (type == 2) {
        uint32_t v;
        memcpy(&v, p, 4);
        v += (uint32_t)slide;
        memcpy(p, &v, 4);
    } else if (type == 3) {
        int32_t v;
        memcpy(&v, p, 4);
        v += (int32_t)slide;
        memcpy(p, &v, 4);
    }
}

/* The classic rebase opcode stream (LC_DYLD_INFO / LC_DYLD_INFO_ONLY). */
static int apply_classic_rebase(int fd, off_t slice_off, uint32_t off, uint32_t size,
                                const uint64_t *segs, int nseg, uint64_t slide)
{
    if (!off || !size)
        return OCERZ_OK;
    uint8_t *buf = (uint8_t *)malloc(size);
    if (!buf)
        return OCERZ_ENOMEM;
    if (read_exact(fd, buf, size, slice_off + (off_t)off) != OCERZ_OK) {
        free(buf);
        return OCERZ_EFORMAT;
    }
    const uint8_t *p = buf, *end = buf + size;
    int type = 1, seg = -1;
    uint64_t addr = 0;
    while (p < end) {
        uint8_t b = *p++;
        uint8_t op = b & 0xf0u, imm = b & 0x0fu;
        if (op == 0x00u) {                       /* REBASE_OPCODE_DONE */
            break;
        } else if (op == 0x10u) {                /* SET_TYPE_IMM */
            type = imm;
        } else if (op == 0x20u) {                /* SET_SEGMENT_AND_OFFSET_ULEB */
            seg = imm;
            addr = uleb64(&p, end);
        } else if (op == 0x30u) {                /* ADD_ADDR_ULEB */
            addr += uleb64(&p, end);
        } else if (op == 0x40u) {                /* ADD_ADDR_IMM_SCALED */
            addr += (uint64_t)imm * 8;
        } else if (op == 0x50u) {                /* DO_REBASE_IMM_TIMES */
            for (unsigned i = 0; i < imm; i++) {
                if (seg >= 0 && seg < nseg)
                    apply_rebase_at(segs[seg] + slide + addr, slide, type);
                addr += 8;
            }
        } else if (op == 0x60u) {                /* DO_REBASE_ULEB_TIMES */
            uint64_t count = uleb64(&p, end);
            for (uint64_t i = 0; i < count; i++) {
                if (seg >= 0 && seg < nseg)
                    apply_rebase_at(segs[seg] + slide + addr, slide, type);
                addr += 8;
            }
        } else if (op == 0x70u) {                /* DO_REBASE_ADD_ADDR_ULEB */
            if (seg >= 0 && seg < nseg)
                apply_rebase_at(segs[seg] + slide + addr, slide, type);
            addr += uleb64(&p, end) + 8;
        } else if (op == 0x80u) {                /* DO_REBASE_ULEB_TIMES_SKIPPING_ULEB */
            uint64_t count = uleb64(&p, end);
            uint64_t skip = uleb64(&p, end);
            for (uint64_t i = 0; i < count; i++) {
                if (seg >= 0 && seg < nseg)
                    apply_rebase_at(segs[seg] + slide + addr, slide, type);
                addr += 8 + skip;
            }
        } else {
            free(buf);
            return OCERZ_EFORMAT;
        }
    }
    free(buf);
    return OCERZ_OK;
}

/* Chained fixups: the starts table of one image.  Only the rebase entries are
   applied here (a dylib's own pointers); the main executable's rebase and bind
   entries are applied by android_imports.c, which can resolve the binds. */
static int apply_chained_rebase(int fd, off_t slice_off, uint32_t off, uint32_t size,
                                uint64_t image_base, uint64_t slide)
{
    if (!off || !size)
        return OCERZ_OK;
    uint8_t *buf = (uint8_t *)malloc(size);
    if (!buf)
        return OCERZ_ENOMEM;
    if (read_exact(fd, buf, size, slice_off + (off_t)off) != OCERZ_OK) {
        free(buf);
        return OCERZ_EFORMAT;
    }
    int rc = OCERZ_OK;
    if (size < 28 || rd32(buf) != 0) {          /* fixups_version must be 0 */
        rc = OCERZ_EFORMAT;
        goto out;
    }
    uint32_t starts_off = rd32(buf + 4);
    if (starts_off + 4 > size) { rc = OCERZ_EFORMAT; goto out; }
    const uint8_t *starts = buf + starts_off;
    const uint8_t *end = buf + size;
    uint32_t seg_count = rd32(starts);
    if (starts_off + 4 + (uint64_t)seg_count * 4 > size) { rc = OCERZ_EFORMAT; goto out; }
    for (uint32_t si = 0; si < seg_count; si++) {
        uint32_t seg_off = rd32(starts + 4 + si * 4);
        if (!seg_off)
            continue;
        if (starts_off + seg_off + 22 > size)
            continue;
        const uint8_t *s = starts + seg_off;
        uint16_t page_size = rd16(s + 4);
        uint16_t pointer_format = rd16(s + 6);
        uint64_t segment_offset = rd64(s + 8);
        uint16_t page_count = rd16(s + 20);
        if (page_size == 0 || s + 22 + (uint64_t)page_count * 2 > end)
            continue;
        const uint8_t *page_start = s + 22;
        for (uint16_t pi = 0; pi < page_count; pi++) {
            uint16_t ps = rd16(page_start + pi * 2);
            if (ps == 0xffffu)                  /* DYLD_CHAINED_PTR_START_NONE */
                continue;
            if (ps & 0x8000u) {
                /* DYLD_CHAINED_PTR_START_MULTI: overflow list follows page_start[].
                   (No compiler here emits it; the main image's walker handles it.) */
                continue;
            }
            uint64_t chain_off = segment_offset + (uint64_t)pi * page_size + ps;
            for (;;) {
                if (chain_off + 8 > image_base + size)
                    break;
                uint8_t *slot = (uint8_t *)ocerz_g2h(image_base + chain_off);
                if (!slot)
                    break;
                uint64_t raw = rd64(slot);
                uint64_t next = 0;
                if (pointer_format == 2 || pointer_format == 6) {   /* PTR_64 / PTR_64_OFFSET */
                    next = (raw >> 51) & 0xfffu;
                    if (!(raw >> 63)) {                              /* rebase, not bind */
                        uint64_t target = raw & 0xfffffffffull;
                        uint64_t high8 = (raw >> 36) & 0xffu;
                        uint64_t value = (pointer_format == 6 ? image_base + target : target + slide)
                                         | (high8 << 56);
                        wr64(slot, value);
                    }
                } else {
                    break;                                           /* other pointer formats: not x86_64 */
                }
                if (!next)
                    break;
                chain_off += next * 4;
            }
        }
    }
out:
    free(buf);
    return rc;
}

static int select_fat_slice(int fd, uint32_t magic, uint64_t *slice_off)
{
    int is_64 = (magic == FAT_MAGIC_64 || magic == FAT_CIGAM_64);
    struct fat_header fh;
    if (read_exact(fd, &fh, sizeof fh, 0) != OCERZ_OK) {
        OCERZ_FATAL("truncated fat header\n");
        return OCERZ_EFORMAT;
    }
    uint32_t nfat = swap32(fh.nfat_arch);
    if (nfat == 0 || nfat > 64) {
        OCERZ_FATAL("implausible fat arch count %u\n", nfat);
        return OCERZ_EFORMAT;
    }
    off_t off = (off_t)sizeof fh;
    for (uint32_t i = 0; i < nfat; i++) {
        if (is_64) {
            struct fat_arch_64 fa;
            if (read_exact(fd, &fa, sizeof fa, off) != OCERZ_OK)
                return OCERZ_EFORMAT;
            off += (off_t)sizeof fa;
            if ((int32_t)swap32((uint32_t)fa.cputype) == (int32_t)CPU_TYPE_X86_64) {
                *slice_off = swap64(fa.offset);
                return OCERZ_OK;
            }
        } else {
            struct fat_arch fa;
            if (read_exact(fd, &fa, sizeof fa, off) != OCERZ_OK)
                return OCERZ_EFORMAT;
            off += (off_t)sizeof fa;
            if ((int32_t)swap32((uint32_t)fa.cputype) == (int32_t)CPU_TYPE_X86_64) {
                *slice_off = swap32(fa.offset);
                return OCERZ_OK;
            }
        }
    }
    OCERZ_FATAL("fat binary contains no x86_64 slice\n");
    return OCERZ_EFORMAT;
}

/* The file offset of the x86_64 Mach-O slice: 0 for a thin 64-bit Mach-O,
   the fat_arch offset for a universal file.  For callers outside this file
   (android_imports.c, android_objc.c, android_dylib.c, android_bridge.c,
   android_run.c) that open the image path themselves and read its load
   commands / symbol tables: without this a universal main executable (Hue:
   i386 + x86_64) failed the thin `magic == MH_MAGIC_64` test and every one
   of them returned 0 silently. */
int ocerz_macho_slice_off(int fd, uint64_t *slice_off)
{
    if (!slice_off)
        return OCERZ_EFORMAT;
    uint32_t magic = 0;
    if (read_exact(fd, &magic, sizeof magic, 0) != OCERZ_OK)
        return OCERZ_EFORMAT;
    if (magic == FAT_MAGIC || magic == FAT_CIGAM ||
        magic == FAT_MAGIC_64 || magic == FAT_CIGAM_64) {
        uint64_t off = 0;
        int r = select_fat_slice(fd, magic, &off);
        if (r != OCERZ_OK)
            return r;
        *slice_off = off;
        return OCERZ_OK;
    }
    if (magic == MH_MAGIC_64) {
        *slice_off = 0;
        return OCERZ_OK;
    }
    return OCERZ_EFORMAT;
}

static int load_image_common(const char *path, OcerzImage *img, int dylib)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        OCERZ_FATAL("cannot open %s\n", path);
        return OCERZ_EIO;
    }

    memset(img, 0, sizeof *img);

    char real[1024];
    if (realpath(path, real) != NULL) {
        size_t n = strlen(real);
        if (n >= sizeof img->path)
            n = sizeof img->path - 1;
        memcpy(img->path, real, n);
        img->path[n] = '\0';
    } else {
        size_t n = strlen(path);
        if (n >= sizeof img->path)
            n = sizeof img->path - 1;
        memcpy(img->path, path, n);
        img->path[n] = '\0';
    }

    uint32_t magic = 0;
    if (read_exact(fd, &magic, sizeof magic, 0) != OCERZ_OK) {
        OCERZ_FATAL("cannot read magic from %s\n", path);
        close(fd);
        return OCERZ_EFORMAT;
    }

    uint64_t slice_off = 0;
    if (magic == FAT_MAGIC || magic == FAT_CIGAM ||
        magic == FAT_MAGIC_64 || magic == FAT_CIGAM_64) {
        int r = select_fat_slice(fd, magic, &slice_off);
        if (r != OCERZ_OK) {
            close(fd);
            return r;
        }
    }

    struct mach_header_64 mh;
    if (read_exact(fd, &mh, sizeof mh, (off_t)slice_off) != OCERZ_OK) {
        OCERZ_FATAL("truncated mach_header_64\n");
        close(fd);
        return OCERZ_EFORMAT;
    }
    if (mh.magic != MH_MAGIC_64) {
        OCERZ_FATAL("not a 64-bit Mach-O (magic %#x)\n", mh.magic);
        close(fd);
        return OCERZ_EFORMAT;
    }
    if (mh.cputype != (cpu_type_t)CPU_TYPE_X86_64) {
        OCERZ_FATAL("not an x86_64 image (cputype %#x)\n", (unsigned)mh.cputype);
        close(fd);
        return OCERZ_EFORMAT;
    }
    if (mh.filetype != MH_EXECUTE && mh.filetype != MH_DYLINKER &&
        !(dylib && mh.filetype == MH_DYLIB)) {
        OCERZ_FATAL("unsupported filetype %#x (need MH_EXECUTE, MH_DYLINKER or MH_DYLIB)\n",
                    mh.filetype);
        close(fd);
        return OCERZ_EFORMAT;
    }

    img->is_pie = (mh.flags & MH_PIE) != 0;
    img->filetype = (int)mh.filetype;
    img->slide = 0;

    uint32_t sizeofcmds = mh.sizeofcmds;
    if (sizeofcmds == 0 || sizeofcmds > (16u << 20)) {
        OCERZ_FATAL("implausible sizeofcmds %u\n", sizeofcmds);
        close(fd);
        return OCERZ_EFORMAT;
    }
    uint8_t *cmds = (uint8_t *)malloc(sizeofcmds);
    if (cmds == NULL) {
        OCERZ_FATAL("out of memory reading load commands\n");
        close(fd);
        return OCERZ_ENOMEM;
    }
    if (read_exact(fd, cmds, sizeofcmds, (off_t)(slice_off + sizeof mh)) != OCERZ_OK) {
        OCERZ_FATAL("truncated load commands\n");
        free(cmds);
        close(fd);
        return OCERZ_EFORMAT;
    }

    uint64_t vmaddr_lo = ~(uint64_t)0;
    uint64_t vmaddr_hi = 0;
    int have_range = 0;
    int have_mh = 0;
    int entry_found = 0;
    uint64_t entry = 0;
    int entry_is_unixthread = 0;
    uint64_t main_entryoff = 0;
    int have_main = 0;
    uint64_t seg_addrs[64];
    int nseg = 0;
    uint32_t rebase_off = 0, rebase_size = 0;
    uint32_t chained_off = 0, chained_size = 0;

    uint32_t off = 0;
    for (uint32_t i = 0; i < mh.ncmds; i++) {
        if (off + sizeof(struct load_command) > sizeofcmds) {
            OCERZ_FATAL("load command %u runs past sizeofcmds\n", i);
            free(cmds);
            close(fd);
            return OCERZ_EFORMAT;
        }
        struct load_command lc;
        memcpy(&lc, cmds + off, sizeof lc);
        if (lc.cmdsize < sizeof(struct load_command) ||
            (uint64_t)off + lc.cmdsize > sizeofcmds) {
            OCERZ_FATAL("load command %u has bad cmdsize %u\n", i, lc.cmdsize);
            free(cmds);
            close(fd);
            return OCERZ_EFORMAT;
        }

        if (lc.cmd == LC_SEGMENT_64) {
            if (lc.cmdsize < sizeof(struct segment_command_64)) {
                OCERZ_FATAL("LC_SEGMENT_64 too small\n");
                free(cmds);
                close(fd);
                return OCERZ_EFORMAT;
            }
            struct segment_command_64 sc;
            memcpy(&sc, cmds + off, sizeof sc);
            if (nseg < (int)(sizeof seg_addrs / sizeof seg_addrs[0]))
                seg_addrs[nseg++] = sc.vmaddr;   /* index = LC_SEGMENT_64 order (dyld's rebase seg index) */
            if (sc.vmaddr == 0 && sc.initprot == 0) {
                off += lc.cmdsize;
                continue;
            }
            if (sc.vmaddr < vmaddr_lo)
                vmaddr_lo = sc.vmaddr;
            if (sc.vmaddr + sc.vmsize > vmaddr_hi)
                vmaddr_hi = sc.vmaddr + sc.vmsize;
            have_range = 1;
            if (sc.fileoff == 0) {
                img->mh_gaddr = sc.vmaddr;
                have_mh = 1;
            }
        } else if (lc.cmd == LC_UNIXTHREAD) {
            uint32_t p = off + (uint32_t)sizeof(struct thread_command);
            while (p + 8 <= off + lc.cmdsize) {
                uint32_t flavor, count;
                memcpy(&flavor, cmds + p, 4);
                memcpy(&count, cmds + p + 4, 4);
                uint64_t body = (uint64_t)p + 8;
                uint64_t regbytes = (uint64_t)count * 4;
                if (body + regbytes > (uint64_t)off + lc.cmdsize) {
                    OCERZ_FATAL("LC_UNIXTHREAD flavor block runs past command\n");
                    free(cmds);
                    close(fd);
                    return OCERZ_EFORMAT;
                }
                if (flavor == OCERZ_X86_THREAD_STATE64) {
                    uint64_t rip_off = body +
                        (uint64_t)OCERZ_X86_THREAD_STATE64_RIP_INDEX * 8;
                    if (rip_off + 8 > (uint64_t)off + lc.cmdsize) {
                        OCERZ_FATAL("x86_THREAD_STATE64 too short for rip\n");
                        free(cmds);
                        close(fd);
                        return OCERZ_EFORMAT;
                    }
                    memcpy(&entry, cmds + rip_off, 8);
                    entry_found = 1;
                    entry_is_unixthread = 1;
                }
                p = (uint32_t)(body + regbytes);
            }
        } else if (lc.cmd == 0x22u /* LC_DYLD_INFO */ || lc.cmd == 0x80000022u /* LC_DYLD_INFO_ONLY */) {
            if (lc.cmdsize >= sizeof(struct dyld_info_command)) {
                struct dyld_info_command di;
                memcpy(&di, cmds + off, sizeof di);
                rebase_off = di.rebase_off;
                rebase_size = di.rebase_size;
            }
        } else if (lc.cmd == 0x80000034u /* LC_DYLD_CHAINED_FIXUPS */) {
            if (lc.cmdsize >= 16) {   /* struct linkedit_data_command: cmd, cmdsize, dataoff, datasize */
                chained_off = rd32(cmds + off + 8);
                chained_size = rd32(cmds + off + 12);
            }
        } else if (lc.cmd == LC_MAIN) {
            if (lc.cmdsize < sizeof(struct entry_point_command)) {
                OCERZ_FATAL("LC_MAIN too small\n");
                free(cmds);
                close(fd);
                return OCERZ_EFORMAT;
            }
            struct entry_point_command ec;
            memcpy(&ec, cmds + off, sizeof ec);
            main_entryoff = ec.entryoff;
            have_main = 1;
        }
        off += lc.cmdsize;
    }

    free(cmds);

    if (!have_range || !have_mh) {
        OCERZ_FATAL("image has no mappable segments or no __TEXT at fileoff 0\n");
        close(fd);
        return OCERZ_EFORMAT;
    }

    if (!entry_found) {
        if (have_main) {
            entry = img->mh_gaddr + main_entryoff;
            entry_is_unixthread = 0;
        } else if (!dylib) {
            OCERZ_FATAL("image has neither LC_UNIXTHREAD nor LC_MAIN entry\n");
            close(fd);
            return OCERZ_EFORMAT;
        }
        /* a dylib has no entry point: entry stays 0 */
    }

    if (dylib) {
        /* A dylib's segments start at vmaddr 0: pick a guest region for it and slide the image there. */
        uint64_t span = vmaddr_hi - vmaddr_lo;
        uint64_t region = ocerz_map_anywhere(span, PROT_READ | PROT_WRITE);
        if (region == 0) {
            OCERZ_FATAL("cannot pick a guest region for dylib %s\n", path);
            close(fd);
            return OCERZ_ENOMEM;
        }
        img->slide = region - vmaddr_lo;
    }
    img->load_base = vmaddr_lo + img->slide;
    img->vmaddr_lo = vmaddr_lo + img->slide;
    img->vmaddr_hi = vmaddr_hi + img->slide;
    img->mh_gaddr += img->slide;
    img->entry = entry + img->slide;
    img->entry_is_unixthread = entry_is_unixthread;

    if (ocerz_map_fixed(img->vmaddr_lo, img->vmaddr_hi - img->vmaddr_lo,
                        PROT_READ | PROT_WRITE) != OCERZ_OK) {
        OCERZ_FATAL("cannot map guest range [%#llx, %#llx)\n",
                    (unsigned long long)img->vmaddr_lo,
                    (unsigned long long)img->vmaddr_hi);
        close(fd);
        return OCERZ_ENOMEM;
    }

    uint8_t *cmds2 = (uint8_t *)malloc(sizeofcmds);
    if (cmds2 == NULL) {
        OCERZ_FATAL("out of memory rereading load commands\n");
        close(fd);
        return OCERZ_ENOMEM;
    }
    if (read_exact(fd, cmds2, sizeofcmds, (off_t)(slice_off + sizeof mh)) != OCERZ_OK) {
        free(cmds2);
        close(fd);
        return OCERZ_EFORMAT;
    }

    off = 0;
    for (uint32_t i = 0; i < mh.ncmds; i++) {
        struct load_command lc;
        memcpy(&lc, cmds2 + off, sizeof lc);
        if (lc.cmd == LC_SEGMENT_64) {
            struct segment_command_64 sc;
            memcpy(&sc, cmds2 + off, sizeof sc);
            if (!(sc.vmaddr == 0 && sc.initprot == 0)) {
                uint64_t vmaddr = sc.vmaddr + img->slide;
                if (sc.filesize > 0) {
                    if (read_exact(fd, ocerz_g2h(vmaddr), (size_t)sc.filesize,
                                   (off_t)(slice_off + sc.fileoff)) != OCERZ_OK) {
                        OCERZ_FATAL("cannot read segment data\n");
                        free(cmds2);
                        close(fd);
                        return OCERZ_EIO;
                    }
                }
                OCERZ_LOG("segment %-16.16s vmaddr=%#llx vmsize=%#llx "
                          "fileoff=%#llx filesize=%#llx prot=%c%c%c\n",
                          sc.segname,
                          (unsigned long long)vmaddr,
                          (unsigned long long)sc.vmsize,
                          (unsigned long long)sc.fileoff,
                          (unsigned long long)sc.filesize,
                          (sc.initprot & VM_PROT_READ) ? 'r' : '-',
                          (sc.initprot & VM_PROT_WRITE) ? 'w' : '-',
                          (sc.initprot & VM_PROT_EXECUTE) ? 'x' : '-');
            }
        }
        off += lc.cmdsize;
    }

    /* Rebase: classic opcode stream for every image; chained fixups' rebase
       entries here for a dylib (its own pointers).  The main executable's chained
       rebase+bind entries are applied by android_imports.c, which resolves binds. */
    if (rebase_off && rebase_size) {
        int rrc = apply_classic_rebase(fd, (off_t)slice_off, rebase_off, rebase_size, seg_addrs, nseg,
                                       img->slide);
        if (rrc != OCERZ_OK) {
            free(cmds2);
            close(fd);
            return rrc;
        }
    }
    if (dylib && chained_off && chained_size) {
        int rrc = apply_chained_rebase(fd, (off_t)slice_off, chained_off, chained_size, img->mh_gaddr,
                                       img->slide);
        if (rrc != OCERZ_OK) {
            free(cmds2);
            close(fd);
            return rrc;
        }
    }

    for (int writable = 0; writable <= 1; writable++) {
        off = 0;
        for (uint32_t i = 0; i < mh.ncmds; i++) {
            struct load_command lc;
            memcpy(&lc, cmds2 + off, sizeof lc);
            if (lc.cmd == LC_SEGMENT_64) {
                struct segment_command_64 sc;
                memcpy(&sc, cmds2 + off, sizeof sc);
                if (!(sc.vmaddr == 0 && sc.initprot == 0)) {
                    int is_w = (sc.initprot & VM_PROT_WRITE) != 0;
                    if (is_w == writable)
                        ocerz_protect(sc.vmaddr + img->slide, sc.vmsize, sc.initprot);
                }
            }
            off += lc.cmdsize;
        }
    }

    free(cmds2);
    close(fd);

#if !defined(__APPLE__)
    /* Thread-local variables: descriptors in __thread_vars get the per-thread
       accessor; the template is copied lazily on each thread's first access
       (android_imports.c).  Called after rebase so a pointer in __thread_data
       is already fixed when the template is copied. */
    ocerz_android_tlv_register(img);
#endif

    OCERZ_LOG("loaded %s entry=%#llx mh=%#llx range=[%#llx,%#llx) %s pie=%d\n",
              img->path,
              (unsigned long long)img->entry,
              (unsigned long long)img->mh_gaddr,
              (unsigned long long)img->vmaddr_lo,
              (unsigned long long)img->vmaddr_hi,
              entry_is_unixthread ? "unixthread" : "lc_main",
              img->is_pie);
    return OCERZ_OK;
}

int ocerz_load_image(const char *path, OcerzImage *img)
{
    return load_image_common(path, img, 0);
}

int ocerz_load_dylib(const char *path, OcerzImage *img)
{
    int rc = load_image_common(path, img, 1);
    if (rc == OCERZ_OK)
        img->entry = 0;   /* a dylib has no entry point */
    return rc;
}
