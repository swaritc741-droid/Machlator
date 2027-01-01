/*
 * Binding a loaded x86_64 Mach-O image's imports to what the Android bridge has
 * registered: functions (a call through a stub) and data symbols (a class
 * object, a global block, a constant -- the slot holds its address).
 *
 * A Darwin x86_64 image reaches an external symbol through its own tables:
 *
 *     __stubs:  ff 25 <disp32>   jmp qword ptr [rip+disp32]
 *     __la_symbol_ptr / __got:   the pointer slot the stub reads
 *
 * and dyld would fill those slots in.  We have no dyld, so this file walks the
 * image the way dyld does: it reads LC_SYMTAB and LC_DYSYMTAB, takes each
 * section's *indirect symbol table* index (section_64.reserved1) and resolves
 * the symbol that index names.  Looking the symbol up by "the nth undefined
 * symbol" would be wrong: the order of undefined symbols in LC_SYMTAB is not
 * the order of the slots, and a section may point at a symbol the symbol table
 * does not even list as undefined.
 *
 * For a function the slot is pointed at an x86 stub of our own -- eight bytes in
 * a page mapped for the image:
 *
 *     mov eax, (3 << 24) | entry   ; the ABI bridge's syscall, class 3
 *     syscall
 *     ret
 *
 * For a data symbol the slot gets the host address itself (only meaningful with
 * identity memory, where a host address is a guest address).
 *
 * A name the bridge does not know is left alone and counted.
 */
#include "ocerz/types.h"
#include "ocerz/mem.h"
#include "ocerz/android_compat.h"
#include "ocerz/loader.h"
#include "ocerz/vm.h"
#include "ocerz/jit.h"

#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* An import the bridge cannot resolve is left on its __stub_helper thunk: a
   call goes through dyld_stub_binder's GOT slot (0) to rip 0.  Print the first
   names so the log says what is missing. */
static int g_unbound_logged;
static void log_unbound(const char *name)
{
    if (g_unbound_logged >= 64)
        return;
    g_unbound_logged++;
    fprintf(stderr, "ocerz: unbound import: %s\n", name ? name : "?");
}

#define ANDROID_STUB_BYTES 16
/* One stub per bound import.  A 256-entry page was enough for the small test
   images but not for a real game: Hue's __la_symbol_ptr alone has 878 slots and
   its total indirect-symbol table 1887 entries.  Past the cap stub_for returned
   0 and the binding loop stopped, leaving the rest of the lazy pointers on
   their __stub_helper thunks -> jmp [dyld_stub_binder] (0) -> rip=0.  The table
   is a contiguous mapping; 8192 stubs = 128 KiB. */
#define ANDROID_STUB_MAX 8192
#define ANDROID_STUB_MAP (ANDROID_STUB_MAX * ANDROID_STUB_BYTES)

const void *ocerz_android_bridge_lookup_data(const char *name);
int ocerz_android_bridge_lookup(const char *name);
int ocerz_android_bridge_lookup_or_resolve(const char *name);
int ocerz_android_bridge_register_named(const char *name, const void *fn, const char *notation);
uint64_t ocerz_android_dylib_lookup(const char *name);

/* One page of stubs: 16 bytes each, up to 256 of them. */
static uint64_t g_stub_page;
static int g_stub_next;

/* A second ocerz_android_run in the same process loads a new image into the
   same arena and binds its imports through these stubs again.  After the first
   run the JIT has translated code out of the stub page, and the core armed it
   (W^X: a page translations were made from is read-only while the guest may
   still be writing self-modifying code).  A host-side store into an armed page
   faults; while a guest is running the fault handler unarms it, but during
   bind_imports there is no guest frame to recover to.  Unarm the page first,
   and after rewriting it drop any translation that was made from the old
   bytes. */
static void stub_page_writable(uint64_t page)
{
    uint64_t pages[64];
    ocerz_mem_disarm_range(page, page + ANDROID_STUB_MAP, pages, 64);
}

static uint64_t stub_for(int entry_no)
{
    if (!g_stub_page) {
        g_stub_page = ocerz_map_anywhere(ANDROID_STUB_MAP, 7 /* RWX */);
        if (!g_stub_page)
            return 0;
        g_stub_next = 0;
    }
    if (g_stub_next >= ANDROID_STUB_MAX)
        return 0;
    int slot = g_stub_next++;
    stub_page_writable(g_stub_page);
    uint8_t *p = (uint8_t *)ocerz_g2h(g_stub_page) + (size_t)slot * ANDROID_STUB_BYTES;
    memset(p, 0x90, ANDROID_STUB_BYTES);
    /* The stub is entered by `call` from the guest: the GCC/SysV argument
       registers are live.  `syscall` itself clobbers rcx (it receives the
       return address) and r11 (rflags) -- rcx is the 4th integer argument, so
       without saving it a host function's 4th argument would arrive as a code
       address.  Keep rcx in r10 across the syscall (r10 is the 4th argument of
       a Linux syscall; this stub's "syscall" is our own class-3 ABI call, which
       reads no r10), then put it back before `ret`.  Bytes:
         49 89 ca           mov r10, rcx
         b8 imm32           mov eax, (3<<24)|entry
         0f 05              syscall
         4c 89 d1           mov rcx, r10
         c3                 ret                */
    p[0] = 0x49; p[1] = 0x89; p[2] = 0xca;     /* mov r10, rcx */
    p[3] = 0xb8;                                   /* mov eax, imm32 */
    uint32_t v = (uint32_t)((3u << 24) | (uint32_t)entry_no);
    memcpy(p + 4, &v, 4);
    p[8] = 0x0f;                                   /* syscall */
    p[9] = 0x05;
    p[10] = 0x4c; p[11] = 0x89; p[12] = 0xd1;  /* mov rcx, r10 */
    p[13] = 0xc3;                                  /* ret */
    return g_stub_page + (uint64_t)slot * ANDROID_STUB_BYTES;
}

/* One section that holds pointers to imported symbols: __stubs (entries are
   "jmp [rip+disp]" and are left as they are), __la_symbol_ptr (lazy) and __got
   (non lazy).  reserved1 is the index into the indirect symbol table, reserved2
   the stub size for __stubs. */
struct bind_section {
    uint64_t addr, size;
    uint32_t indirect_index;   /* reserved1 */
    uint32_t entry_size;       /* reserved2 for stubs, else 8 */
    int is_stub;               /* pointers in __stubs are code, the slots elsewhere are data */
};

/* A section whose pointer slots are filled from the classic dyld bind opcode
   stream.  __objc_data is the one this port needs: a guest class's superclass
   and metaclass are bound there to host class objects (e.g. _OBJC_CLASS_$_NSObject). */
struct bind_range { uint64_t start, end; };

static uint64_t bind_uleb(const uint8_t **pp, const uint8_t *end)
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

static int64_t bind_sleb(const uint8_t **pp, const uint8_t *end)
{
    int64_t v = 0;
    unsigned shift = 0;
    uint8_t b = 0;
    while (*pp < end && shift < 64) {
        b = *(*pp)++;
        v |= (int64_t)(b & 0x7fu) << shift;
        shift += 7;
        if (!(b & 0x80u))
            break;
    }
    if (shift < 64 && (b & 0x40u))
        v |= -(int64_t)1 << shift;
    return v;
}

static uint32_t ld32le(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static uint16_t ld16le(const uint8_t *p) { return (uint16_t)((uint32_t)p[0] | (uint32_t)p[1] << 8); }
static uint64_t ld64le(const uint8_t *p) { return (uint64_t)ld32le(p) | (uint64_t)ld32le(p + 4) << 32; }

/* ---- chained fixups (LC_DYLD_CHAINED_FIXUPS) -----------------------------
   dyld's modern fixup table: each pointer slot holds a chained word whose
   `next` field (bits 51..62, 4-byte units) reaches the next slot on the page.
   A bind entry names an import record (ordinal in bits 0..23, an 8-bit signed
   addend in bits 24..31); a rebase entry holds the target's vmaddr (PTR_64) or
   its offset from the image base (PTR_64_OFFSET) plus a high8 byte.  The main
   executable's table is applied here because binds need the bridge's symbol
   table; a dylib's rebase entries are applied by loader.c. */
struct chained_import {
    const char *name;
    int64_t addend;
};

static int chained_import_at(const uint8_t *data, size_t size, uint32_t imports_off, uint32_t symbols_off,
                             uint32_t count, uint32_t format, uint32_t ordinal, struct chained_import *out)
{
    out->name = NULL;
    out->addend = 0;
    if (ordinal >= count || symbols_off >= size)
        return 0;
    const uint8_t *sym = data + symbols_off;
    size_t symcap = size - symbols_off;
    uint64_t name_off = 0;
    if (format == 1) {                       /* DYLD_CHAINED_IMPORT */
        if ((uint64_t)imports_off + (uint64_t)(ordinal + 1) * 4 > size)
            return 0;
        uint32_t v = ld32le(data + imports_off + ordinal * 4);
        name_off = (v >> 9) & 0x7fffffu;   /* lib_ordinal:8, weak:1, name_offset:23 */
    } else if (format == 2) {                /* DYLD_CHAINED_IMPORT_ADDEND */
        if ((uint64_t)imports_off + (uint64_t)(ordinal + 1) * 8 > size)
            return 0;
        const uint8_t *r = data + imports_off + ordinal * 8;
        uint32_t v = ld32le(r);
        int32_t add = (int32_t)ld32le(r + 4);
        name_off = (v >> 9) & 0x7fffffu;
        out->addend = add;
    } else if (format == 3) {                /* DYLD_CHAINED_IMPORT_ADDEND64 */
        if ((uint64_t)imports_off + (uint64_t)(ordinal + 1) * 16 > size)
            return 0;
        const uint8_t *r = data + imports_off + ordinal * 16;
        uint64_t v = (uint64_t)ld32le(r) | (uint64_t)ld32le(r + 4) << 32;
        int64_t add;
        memcpy(&add, r + 8, 8);
        name_off = v >> 32;
        out->addend = add;
    } else {
        return 0;
    }
    if (name_off >= symcap)
        return 0;
    out->name = (const char *)(sym + name_off);
    return out->name[0] != 0;
}

static void chained_walk_chain(const uint8_t *data, size_t size, uint32_t imports_off, uint32_t symbols_off,
                               uint32_t imports_count, uint32_t imports_format, uint64_t image_base,
                               uint16_t pointer_format, uint64_t segment_offset, uint16_t page_size,
                               uint16_t page, uint16_t start, int *bound, int *unknown)
{
    if (pointer_format != 2 && pointer_format != 6) { /* DYLD_CHAINED_PTR_64 / _64_OFFSET */
        /* x86_64 userland images only ever use 2 / 6 (Apple's fixup-chains.h:
           1,7,9,10,12,13,14 are arm64e; 3,4,5 are 32-bit; 8,11 kernel caches).
           An image with another format cannot be fixed up here: say so once. */
        static int warned;
        if (!warned) {
            warned = 1;
            fprintf(stderr, "ocerz: chained fixups: pointer_format %u is not an x86_64 user format (2/6); skipped\n",
                    (unsigned)pointer_format);
        }
        return;
    }
    uint64_t off = segment_offset + (uint64_t)page * page_size + start;
    for (;;) {
        uint8_t *slot = (uint8_t *)ocerz_g2h(image_base + off);
        if (!slot)
            break;
        uint64_t raw;
        memcpy(&raw, slot, 8);
        uint64_t next = (raw >> 51) & 0xfffu;
        if (raw >> 63) {                              /* bind */
            uint32_t ordinal = (uint32_t)(raw & 0xffffffu);
            int64_t addend = (int8_t)((raw >> 24) & 0xffu);
            struct chained_import imp;
            if (!chained_import_at(data, size, imports_off, symbols_off, imports_count, imports_format,
                                   ordinal, &imp)) {
                (*unknown)++;
                log_unbound("?chained ordinal");
            } else {
                uint64_t val = 0;
                uint64_t dylib = ocerz_android_dylib_lookup(imp.name);
                if (dylib) {
                    val = dylib;
                } else {
                    const void *ds = ocerz_android_bridge_lookup_data(imp.name);
                    if (!ds) {
                        int entry_no = ocerz_android_bridge_lookup_or_resolve(imp.name);
                        if (entry_no == -2)
                            ds = ocerz_android_bridge_lookup_data(imp.name);
                        else if (entry_no >= 0)
                            val = stub_for(entry_no);
                    }
                    if (ds)
                        val = (uint64_t)(uintptr_t)ds;
                }
                if (val) {
                    val = (uint64_t)((int64_t)val + addend + imp.addend);
                    memcpy(slot, &val, 8);
                    (*bound)++;
                } else {
                    (*unknown)++;
                    log_unbound(imp.name);
                }
            }
        } else {                                      /* rebase */
            uint64_t target = raw & 0xfffffffffull;
            uint64_t high8 = (raw >> 36) & 0xffu;
            uint64_t val = (pointer_format == 6 ? image_base + target : target) | (high8 << 56);
            memcpy(slot, &val, 8);
        }
        if (!next)
            break;
        off += (uint64_t)next * 4;
    }
}

static int apply_chained_fixups(const char *path, uint64_t image_base, uint32_t coff, uint32_t csize,
                                int *bound, int *unknown)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    uint8_t *data = (uint8_t *)malloc(csize);
    if (!data) { close(fd); return -1; }
    if (pread(fd, data, csize, (off_t)coff) != (ssize_t)csize) {
        free(data); close(fd); return -1;
    }
    close(fd);
    if (csize < 28 || ld32le(data) != 0) {           /* fixups_version */
        free(data);
        return 0;
    }
    uint32_t starts_off = ld32le(data + 4), imports_off = ld32le(data + 8), symbols_off = ld32le(data + 12);
    uint32_t imports_count = ld32le(data + 16), imports_format = ld32le(data + 20);
    uint32_t symbols_format = ld32le(data + 24);
    if (symbols_format != 0 || (uint64_t)starts_off + 4 > csize) {
        free(data);
        return 0;
    }
    const uint8_t *starts = data + starts_off;
    uint32_t seg_count = ld32le(starts);
    if ((uint64_t)starts_off + 4 + (uint64_t)seg_count * 4 > csize) {
        free(data);
        return 0;
    }
    for (uint32_t si = 0; si < seg_count; si++) {
        uint32_t seg_off = ld32le(starts + 4 + si * 4);
        if (!seg_off)
            continue;
        if ((uint64_t)starts_off + seg_off + 22 > csize)
            continue;
        const uint8_t *s = starts + seg_off;
        uint16_t page_size = ld16le(s + 4);
        uint16_t pointer_format = ld16le(s + 6);
        uint64_t segment_offset = ld64le(s + 8);
        uint16_t page_count = ld16le(s + 20);
        if (!page_size || (uint64_t)starts_off + seg_off + 22 + (uint64_t)page_count * 2 > csize)
            continue;
        const uint8_t *page_start = s + 22;
        for (uint16_t pi = 0; pi < page_count; pi++) {
            uint16_t ps = ld16le(page_start + pi * 2);
            if (ps == 0xffffu)                       /* DYLD_CHAINED_PTR_START_NONE */
                continue;
            if (ps & 0x8000u) {
                /* DYLD_CHAINED_PTR_START_MULTI: the overflow list follows
                   page_start[page_count]; the last entry has bit 15 set. */
                const uint8_t *ov = page_start + (size_t)page_count * 2;
                size_t ov_left = (csize - ((size_t)starts_off + seg_off + 22 + (size_t)page_count * 2)) / 2;
                for (size_t k = 0; k < ov_left; k++) {
                    uint16_t e = ld16le(ov + k * 2);
                    chained_walk_chain(data, csize, imports_off, symbols_off, imports_count, imports_format,
                                       image_base, pointer_format, segment_offset, page_size, pi,
                                       (uint16_t)(e & 0x7fffu), bound, unknown);
                    if (e & 0x8000u)
                        break;
                }
                continue;
            }
            chained_walk_chain(data, csize, imports_off, symbols_off, imports_count, imports_format,
                               image_base, pointer_format, segment_offset, page_size, pi, ps, bound, unknown);
        }
    }
    free(data);
    return 0;
}

/* ---- thread-local variables (__thread_vars TLV descriptors) --------------
   clang's x86_64 Darwin code reads a __thread variable through its 24-byte
   descriptor: lea desc, %rdi; call *(%rdi) — the descriptor's thunk returns
   this thread's address of the variable, which lives at `offset` in the
   image's per-thread TLS block.  The static linker fills the block template
   from __thread_data and puts zero-filled variables in __thread_bss.
   ocerz_android_tlv_register gives every descriptor a guest stub that calls
   tlv_get(); tlv_get() allocates the block lazily for the calling host thread
   (guest threads are host pthreads), copies the template, and returns
   block + offset as a guest address. */
#define TLV_MAX_IMAGES 32
#define TLV_MAX_THREADS 64
struct tlv_image {
    int used;
    uint64_t data;       /* guest address of the __thread_data template */
    uint32_t data_size;
    uint32_t block_size;
};
struct tlv_thread {
    int used;
    pthread_t tid;
    uint8_t *blocks[TLV_MAX_IMAGES];   /* host pointers, allocated in guest memory */
};
static struct tlv_image g_tlv_images[TLV_MAX_IMAGES];
static struct tlv_thread g_tlv_threads[TLV_MAX_THREADS];
static pthread_mutex_t g_tlv_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_tlv_stub;

/* Bridge entry called by the descriptor's thunk stub with rdi = descriptor
   (the 'p' argument class hands us its host address). */
static uint64_t tlv_get(void *desc_host)
{
    const uint8_t *d = (const uint8_t *)desc_host;
    uint32_t img = 0;
    uint64_t off = 0;
    memcpy(&img, d + 8, 4);
    memcpy(&off, d + 16, 8);
    if (img >= TLV_MAX_IMAGES || !g_tlv_images[img].used)
        return 0;
    pthread_t self = pthread_self();
    pthread_mutex_lock(&g_tlv_lock);
    struct tlv_thread *t = NULL, *free_slot = NULL;
    for (int i = 0; i < TLV_MAX_THREADS; i++) {
        if (g_tlv_threads[i].used && pthread_equal(g_tlv_threads[i].tid, self)) {
            t = &g_tlv_threads[i];
            break;
        }
        if (!g_tlv_threads[i].used && !free_slot)
            free_slot = &g_tlv_threads[i];
    }
    if (!t) {
        if (!free_slot) {
            pthread_mutex_unlock(&g_tlv_lock);
            return 0;
        }
        t = free_slot;
        memset(t, 0, sizeof *t);
        t->tid = self;
        t->used = 1;
    }
    uint8_t *blk = t->blocks[img];
    if (!blk) {
        struct tlv_image *im = &g_tlv_images[img];
        uint64_t gaddr = ocerz_map_anywhere(im->block_size, PROT_READ | PROT_WRITE);
        if (gaddr) {
            blk = (uint8_t *)ocerz_g2h(gaddr);
            memset(blk, 0, im->block_size);
            if (im->data && im->data_size)
                memcpy(blk, ocerz_g2h(im->data), im->data_size);
            t->blocks[img] = blk;
        }
    }
    pthread_mutex_unlock(&g_tlv_lock);
    if (!blk)
        return 0;
    /* A host address: the bridge's 'p' result class converts it with h2g. */
    return (uint64_t)(uintptr_t)blk + off;
}

int ocerz_android_tlv_register(const OcerzImage *img)
{
    if (!img || !img->path[0])
        return 0;
    int fd = open(img->path, O_RDONLY);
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
    if (!cmds) { close(fd); return -1; }
    if (pread(fd, cmds, mh.sizeofcmds, (off_t)(slice + sizeof mh)) != (ssize_t)mh.sizeofcmds) {
        free(cmds); close(fd); return -1;
    }
    close(fd);
    uint64_t vars = 0, vars_size = 0;
    uint64_t data = 0, data_size = 0;
    uint64_t bss_lo = ~(uint64_t)0;
    uint64_t end = 0;
    uint32_t at = 0;
    for (uint32_t i = 0; i < mh.ncmds; i++) {
        if (at + 8 > mh.sizeofcmds)
            break;
        uint32_t cmd = ld32le(cmds + at), cs = ld32le(cmds + at + 4);
        if (cs < 8 || at + cs > mh.sizeofcmds)
            break;
        if (cmd == 0x19u && cs >= sizeof(struct segment_command_64)) {
            struct segment_command_64 sc;
            memcpy(&sc, cmds + at, sizeof sc);
            uint32_t so = at + (uint32_t)sizeof(struct segment_command_64);
            for (uint32_t k = 0; k < sc.nsects && so + sizeof(struct section_64) <= at + cs;
                 k++, so += sizeof(struct section_64)) {
                struct section_64 s;
                memcpy(&s, cmds + so, sizeof s);
                uint32_t type = s.flags & 0xffu;
                if (type == 0x13u) {                 /* S_THREAD_LOCAL_VARIABLES */
                    vars = s.addr;
                    vars_size = s.size;
                } else if (type == 0x11u) {          /* S_THREAD_LOCAL_REGULAR (template) */
                    data = s.addr;
                    data_size = s.size;
                    if (s.addr + s.size > end)
                        end = s.addr + s.size;
                } else if (type == 0x12u || type == 0x15u) {  /* bss / common: zero-filled */
                    if (s.addr < bss_lo)
                        bss_lo = s.addr;
                    if (s.addr + s.size > end)
                        end = s.addr + s.size;
                }
            }
        }
        at += cs;
    }
    free(cmds);
    if (!vars || vars_size < 24)
        return 0;
    if (!g_tlv_stub) {
        int e = ocerz_android_bridge_register_named("__tlv_bootstrap", (const void *)tlv_get, "p(p)");
        if (e < 0)
            return -1;
        g_tlv_stub = stub_for(e);
        if (!g_tlv_stub)
            return -1;
    }
    /* The TLS block starts at the image's lowest thread-local section (the
       __thread_data template when there is one). */
    uint64_t base = data ? data : (bss_lo != ~(uint64_t)0 ? bss_lo : end);
    uint64_t block = end > base ? end - base : 0;
    uint32_t block_size = (uint32_t)block + 64;   /* slack for alignment */
    pthread_mutex_lock(&g_tlv_lock);
    int slot = -1;
    for (int i = 0; i < TLV_MAX_IMAGES; i++)
        if (!g_tlv_images[i].used) { slot = i; break; }
    if (slot < 0) {
        pthread_mutex_unlock(&g_tlv_lock);
        return -1;
    }
    g_tlv_images[slot].used = 1;
    g_tlv_images[slot].data = data ? data + img->slide : 0;
    g_tlv_images[slot].data_size = (uint32_t)data_size;
    g_tlv_images[slot].block_size = block_size;
    pthread_mutex_unlock(&g_tlv_lock);
    int n = 0;
    for (uint64_t o = 0; o + 24 <= vars_size; o += 24) {
        uint64_t desc = vars + img->slide + o;
        ocerz_st(desc, 8, g_tlv_stub);            /* thunk */
        ocerz_st(desc + 8, 8, (uint64_t)slot);    /* key: our image slot; offset at +16 stays */
        n++;
    }
    return n;
}

int ocerz_android_bind_imports_at(const char *path, uint64_t add_slide, int *unknown_out)
{
    /* A new image rebinds from the first stub slot: the page is rewritten (the
       entry numbers differ per image), so old translations of it are dropped. */
    if (g_stub_page) {
        g_stub_next = 0;
        stub_page_writable(g_stub_page);
        ocerz_jit_invalidate_range(ocerz_vm_process(), g_stub_page, ANDROID_STUB_MAP);
    }
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    uint64_t slice = 0;
    struct mach_header_64 mh;
    if (ocerz_macho_slice_off(fd, &slice) != OCERZ_OK ||
        pread(fd, &mh, sizeof mh, (off_t)slice) != (ssize_t)sizeof mh || mh.magic != 0xfeedfacfu ||
        mh.cputype != 0x01000007u) {
        close(fd);
        return 0;
    }
    uint8_t *cmds = (uint8_t *)malloc(mh.sizeofcmds);
    if (!cmds) { close(fd); return -1; }
    if (pread(fd, cmds, mh.sizeofcmds, (off_t)(slice + sizeof mh)) != (ssize_t)mh.sizeofcmds) {
        free(cmds); close(fd); return -1;
    }

    struct symtab_command symt = {0};
    struct dysymtab_command dsymt = {0};
    int have_sym = 0, have_dsym = 0;
    struct bind_section secs[64];
    int nsecs = 0;
    struct bind_range objc_data[16];
    int nobjc_data = 0;
    uint64_t seg_vmaddr[64];
    int nseg = 0;
    uint32_t bind_off = 0, bind_size = 0;
    uint32_t chained_off = 0, chained_size = 0;
    uint64_t slide = 0;
    int have_slide = 0;

    uint32_t at = 0;
    for (uint32_t i = 0; i < mh.ncmds; i++) {
        if (at + 8 > mh.sizeofcmds) break;
        uint32_t cmd, cmdsize;
        memcpy(&cmd, cmds + at, 4);
        memcpy(&cmdsize, cmds + at + 4, 4);
        if (cmdsize < 8 || at + cmdsize > mh.sizeofcmds) break;
        if (cmd == 0x19u /* LC_SEGMENT_64 */ && cmdsize >= sizeof(struct segment_command_64)) {
            struct segment_command_64 sc;
            memcpy(&sc, cmds + at, sizeof sc);
            if (nseg < (int)(sizeof seg_vmaddr / sizeof seg_vmaddr[0]))
                seg_vmaddr[nseg++] = sc.vmaddr;
            /* the __TEXT segment is at the file's start: it gives the image's load address */
            if (sc.fileoff == 0 && sc.filesize > 0 && !have_slide) {
                slide = sc.vmaddr;   /* the image is loaded with slide 0; vmaddr already includes it */
                have_slide = 1;
            }
            uint32_t so = at + (uint32_t)sizeof(struct segment_command_64);
            for (uint32_t k = 0; k < sc.nsects && so + sizeof(struct section_64) <= at + cmdsize;
                 k++, so += sizeof(struct section_64)) {
                struct section_64 s;
                memcpy(&s, cmds + so, sizeof s);
                /* The classic bind stream is applied to the ranges the guest's
                   own code reads as pointers without going through __got: the
                   ObjC class data, and __const (C++ typeinfo objects begin with
                   a vtable pointer that the bind stream fills with the vtable
                   symbol's address + 16, i.e. slot 2; without it every C++
                   catch fell back to comparing type names). */
                if ((strncmp(s.sectname, "__objc_data", sizeof s.sectname) == 0 ||
                     strncmp(s.sectname, "__const", sizeof s.sectname) == 0 ||
                     /* _OBJC_CLASS_$_X references made by an image live here
                        (classrefs is not an indirect-symbol section): the
                        classic bind stream must fill it or a guest message to
                        such a class dereferences a stale word */
                     strncmp(s.sectname, "__objc_classrefs", sizeof s.sectname) == 0) &&
                    nobjc_data < (int)(sizeof objc_data / sizeof objc_data[0])) {
                    objc_data[nobjc_data].start = s.addr + add_slide;
                    objc_data[nobjc_data].end = s.addr + s.size + add_slide;
                    nobjc_data++;
                }
                uint32_t type = s.flags & 0xffu;
                if (type == 8u /* S_SYMBOL_STUBS */ || type == 7u /* S_LAZY_SYMBOL_POINTERS */ ||
                    type == 6u /* S_NON_LAZY_SYMBOL_POINTERS */) {
                    if (nsecs < (int)(sizeof secs / sizeof secs[0])) {
                        secs[nsecs].addr = s.addr;
                        secs[nsecs].size = s.size;
                        secs[nsecs].indirect_index = s.r1;   /* reserved1 */
                        secs[nsecs].entry_size = type == 8u ? (s.r2 ? s.r2 : 6) : 8;
                        secs[nsecs].is_stub = type == 8u;
                        nsecs++;
                    }
                }
            }
        } else if (cmd == 0x02u /* LC_SYMTAB */ && cmdsize >= sizeof(struct symtab_command)) {
            memcpy(&symt, cmds + at, sizeof symt);
            have_sym = 1;
        } else if (cmd == 0x0bu /* LC_DYSYMTAB */ && cmdsize >= sizeof(struct dysymtab_command)) {
            memcpy(&dsymt, cmds + at, sizeof dsymt);
            have_dsym = 1;
        } else if ((cmd == 0x22u /* LC_DYLD_INFO */ || cmd == 0x80000022u /* LC_DYLD_INFO_ONLY */) &&
                   cmdsize >= sizeof(struct dyld_info_command)) {
            struct dyld_info_command di;
            memcpy(&di, cmds + at, sizeof di);
            if (di.bind_off && di.bind_size) {
                bind_off = di.bind_off;
                bind_size = di.bind_size;
            }
        } else if (cmd == 0x80000034u /* LC_DYLD_CHAINED_FIXUPS */ && cmdsize >= 16) {
            chained_off = (uint32_t)ld32le(cmds + at + 8);
            chained_size = (uint32_t)ld32le(cmds + at + 12);
        }
        at += cmdsize;
    }
    free(cmds);
    int bound = 0, unknown = 0;
    /* Chained fixups first: their slots still hold the chained words; the
       indirect-symbol binding below would overwrite a __got slot before the
       chain walk could read its `next` field. */
    if (chained_off && chained_size)
        apply_chained_fixups(path, slide + add_slide, chained_off + (uint32_t)slice, chained_size, &bound, &unknown);
    if (!have_sym || !have_dsym || symt.nsyms == 0 || dsymt.nindirectsyms == 0 || nsecs == 0) {
        if (unknown_out)
            *unknown_out = unknown;
        close(fd);
        return bound;
    }

    struct nlist_64 *syms = (struct nlist_64 *)malloc((size_t)symt.nsyms * sizeof *syms);
    char *strs = (char *)malloc(symt.strsize);
    uint32_t *indirect = (uint32_t *)malloc((size_t)dsymt.nindirectsyms * sizeof *indirect);
    if (!syms || !strs || !indirect ||
        pread(fd, syms, (size_t)symt.nsyms * sizeof *syms, (off_t)(slice + symt.symoff)) !=
            (ssize_t)((size_t)symt.nsyms * sizeof *syms) ||
        pread(fd, strs, symt.strsize, (off_t)(slice + symt.stroff)) != (ssize_t)symt.strsize ||
        pread(fd, indirect, (size_t)dsymt.nindirectsyms * sizeof *indirect, (off_t)(slice + dsymt.indirectsymoff)) !=
            (ssize_t)((size_t)dsymt.nindirectsyms * sizeof *indirect)) {
        free(syms); free(strs); free(indirect);
        close(fd);
        return -1;
    }
    close(fd);
    (void)slide;

    for (int si = 0; si < nsecs; si++) {
        struct bind_section *s = &secs[si];
        if (!s->addr || !s->size)
            continue;
        uint64_t nentries = s->size / s->entry_size;
        for (uint64_t e = 0; e < nentries; e++) {
            uint32_t idx = s->indirect_index + (uint32_t)e;
            if (idx >= dsymt.nindirectsyms)
                break;
            uint32_t symidx = indirect[idx];
            /* INDIRECT_SYMBOL_LOCAL (0x80000000) / ABS (0x40000000): no symbol */
            if (symidx & 0xc0000000u)
                continue;
            if (symidx >= symt.nsyms)
                continue;
            struct nlist_64 n = syms[symidx];
            if (n.n_strx == 0 || n.n_strx >= symt.strsize)
                continue;
            const char *name = strs + n.n_strx;
            if (!name[0])
                continue;
            uint64_t slot = s->addr + (uint64_t)e * s->entry_size + add_slide;

            /* A bundled dylib's export wins over the Android bridge: the image was linked
           against that library, not against the runtime's shims. */
        uint64_t dylib_sym = ocerz_android_dylib_lookup(name);
        if (dylib_sym) {
            if (!s->is_stub) {
                ocerz_st(slot, 8, dylib_sym);
                bound++;
            }
            continue;
        }
        const void *data = ocerz_android_bridge_lookup_data(name);
            if (data) {
                if (!s->is_stub)
                    ocerz_st(slot, 8, (uint64_t)(uintptr_t)data);
                bound++;
                continue;
            }
            int entry_no = ocerz_android_bridge_lookup_or_resolve(name);
            if (entry_no == -2) {
                /* resolved as data: the slot holds the address */
                const void *d2 = ocerz_android_bridge_lookup_data(name);
                if (d2 && !s->is_stub) { ocerz_st(slot, 8, (uint64_t)(uintptr_t)d2); bound++; }
                if (s->is_stub || !d2) continue;
                continue;
            }
            if (entry_no < 0) {
                unknown++;
                log_unbound(name);
                continue;
            }
            if (s->is_stub)
                continue;   /* the stub's own jmp goes through the pointer slot below */
            uint64_t stub = stub_for(entry_no);
            if (!stub)
                break;
            ocerz_st(slot, 8, stub);
            bound++;
        }
    }
    free(syms); free(strs); free(indirect);

    /* The classic bind opcode stream is separate from the indirect symbol table.
       Apply only binds whose target lies in __objc_data: those are the class
       superclass / metaclass / cache pointers the ObjC class registrar reads.
       The other sections are already handled above (or, for lazy stubs, by the
       stub itself). */
    if (bind_off && bind_size && nobjc_data > 0) {
        uint8_t *bb = (uint8_t *)malloc(bind_size);
        if (bb) {
            int fd2 = open(path, O_RDONLY);
            if (fd2 >= 0) {
                if (pread(fd2, bb, bind_size, (off_t)(slice + bind_off)) == (ssize_t)bind_size) {
                    const uint8_t *p = bb, *end = bb + bind_size;
                    int seg = -1, ordinal = 0, type = 0;
                    uint64_t off = 0;
                    const char *name = NULL;
                    while (p < end) {
                        uint8_t b = *p++;
                        uint8_t op = b & 0xf0u, imm = b & 0x0fu;
                        if (op == 0x00u) {
                            continue;
                        } else if (op == 0x10u) {
                            ordinal = imm;
                        } else if (op == 0x20u) {
                            ordinal = (int)bind_uleb(&p, end);
                        } else if (op == 0x30u) {
                            ordinal = 0;
                        } else if (op == 0x40u) {
                            name = (const char *)p;
                            p += strlen(name) + 1;
                        } else if (op == 0x50u) {
                            type = imm;
                        } else if (op == 0x60u) {
                            (void)bind_sleb(&p, end);
                        } else if (op == 0x70u) {
                            seg = imm;
                            off = bind_uleb(&p, end);
                        } else if (op == 0x80u) {
                            off += bind_uleb(&p, end);
                        } else if (op == 0x90u || op == 0xa0u || op == 0xb0u) {
                            if (seg >= 0 && seg < nseg && name) {
                                uint64_t slot = seg_vmaddr[seg] + off + add_slide;
                                int in_objc_data = 0;
                                for (int r = 0; r < nobjc_data; r++)
                                    if (slot >= objc_data[r].start && slot + 8 <= objc_data[r].end) {
                                        in_objc_data = 1;
                                        break;
                                    }
                                if (in_objc_data) {
                                    uint64_t val = 0;
                                    uint64_t dylib_sym = ocerz_android_dylib_lookup(name);
                                    if (dylib_sym)
                                        val = dylib_sym;
                                    else {
                                        const void *data = ocerz_android_bridge_lookup_data(name);
                                        if (!data) {
                                            int entry_no = ocerz_android_bridge_lookup_or_resolve(name);
                                            if (entry_no == -2)
                                                data = ocerz_android_bridge_lookup_data(name);
                                            else if (entry_no >= 0)
                                                val = stub_for(entry_no);
                                        }
                                        if (data)
                                            val = (uint64_t)(uintptr_t)data;
                                    }
                                    if (val) {
                                        ocerz_st(slot, 8, val);
                                        bound++;
                                    }
                                }
                            }
                            if (op == 0x90u)
                                off += 8;
                            else if (op == 0xa0u)
                                off += 8 + bind_uleb(&p, end);
                            else
                                off += 8 + (uint64_t)imm * 8;
                        } else if (op == 0xc0u) {
                            uint64_t count = bind_uleb(&p, end);
                            uint64_t skip = bind_uleb(&p, end);
                            for (uint64_t k = 0; k < count && p <= end; k++) {
                                if (seg >= 0 && seg < nseg && name) {
                                    uint64_t slot = seg_vmaddr[seg] + off + add_slide;
                                    int in_objc_data = 0;
                                    for (int r = 0; r < nobjc_data; r++)
                                        if (slot >= objc_data[r].start && slot + 8 <= objc_data[r].end) {
                                            in_objc_data = 1;
                                            break;
                                        }
                                    if (in_objc_data) {
                                        uint64_t val = 0;
                                        uint64_t dylib_sym = ocerz_android_dylib_lookup(name);
                                        if (dylib_sym)
                                            val = dylib_sym;
                                        else {
                                            const void *data = ocerz_android_bridge_lookup_data(name);
                                            if (data)
                                                val = (uint64_t)(uintptr_t)data;
                                            else {
                                                int entry_no = ocerz_android_bridge_lookup_or_resolve(name);
                                                if (entry_no >= 0)
                                                    val = stub_for(entry_no);
                                            }
                                        }
                                        if (val) {
                                            ocerz_st(slot, 8, val);
                                            bound++;
                                        }
                                    }
                                }
                                off += 8 + skip;
                            }
                        } else {
                            break;   /* threaded or unknown opcode */
                        }
                    }
                }
                close(fd2);
            }
            free(bb);
        }
    }
    if (unknown_out)
        *unknown_out = unknown;
    return bound;
}

/* The main image is loaded at its own vmaddr (add_slide 0); a dylib loaded at a
   picked region passes that region as its slide through the _at form. */
int ocerz_android_bind_imports(const char *path, int *unknown_out)
{
    return ocerz_android_bind_imports_at(path, 0, unknown_out);
}
