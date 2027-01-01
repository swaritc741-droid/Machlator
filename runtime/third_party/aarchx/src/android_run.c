/*
 * A small C entry point for Android callers (Machlator) to run an x86_64
 * Mach-O image through the AArchX core.
 *
 * The macOS build's main.c does the same sequence: vm_init, mem_init,
 * load_image, setup_stack, set cpu.rip = image.entry, vm_run.  Because the
 * OcerzVM struct is private to the core, this file is inside the library and
 * does the field assignment itself.
 */
#include "ocerz/types.h"
#include "ocerz/vm.h"
#include "ocerz/cpu.h"
#include "ocerz/loader.h"
#include "ocerz/mem.h"
#include "ocerz/tcache.h"
#include "ocerz/interp.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ocerz/android_compat.h"

#include "ocerz/mem.h"

/* The one OcerzVM of the process; kept here so the caller does not have to
   know its size or layout. */
static OcerzVM g_vm;
static int g_vm_ready;
static int g_mem_ready;

int ocerz_android_mem_init(void)
{
    if (g_mem_ready)
        return 0;
    if (ocerz_mem_init(0x100000000ull, 0x900000000ull) != 0)
        return -1;
    g_mem_ready = 1;
    return 0;
}

/* Memory-ordering policy for the next run: 0 adaptive, 1 relaxed, 2 ordered.
   Also read from OCERZ_TSO_MODE (adaptive|relaxed|ordered) so a test can try
   all three without recompiling. */
static int tso_mode_from_env(void)
{
    const char *s = getenv("OCERZ_TSO_MODE");
    if (!s || !*s)
        return -1;
    if (!strcmp(s, "relaxed") || !strcmp(s, "1"))
        return OCERZ_TSO_RELAXED;
    if (!strcmp(s, "ordered") || !strcmp(s, "2"))
        return OCERZ_TSO_ORDERED;
    if (!strcmp(s, "adaptive") || !strcmp(s, "0"))
        return OCERZ_TSO_ADAPTIVE;
    return -1;
}

int ocerz_android_set_tso_mode(int mode)
{
    if (mode < OCERZ_TSO_ADAPTIVE || mode > OCERZ_TSO_ORDERED)
        return -1;
    __atomic_store_n(&g_vm.tso_mode, mode, __ATOMIC_RELEASE);
    return 0;
}

int ocerz_android_get_tso_mode(void)
{
    return __atomic_load_n(&g_vm.tso_mode, __ATOMIC_RELAXED);
}

/* What the translator actually chose: bit0 plain memory in the VM, bit1 the
   VM says ordered is required, bit2 the current JIT's plain_mem flag.  Used by
   tests to check the three TSO settings took effect. */
int ocerz_android_ordering_state(void)
{
    int s = 0;
    if (g_vm.jit_plain_mem)
        s |= 1;
    if (g_vm.jit_ordered_required)
        s |= 2;
    if (g_vm.jit)
        s |= 4;   /* jit exists; the exact plain flag is internal, see below */
    return s;
}

/* Run the x86_64 Mach-O at `path` with the given argv (argv[0] is the image
   path).  Returns the guest exit code, or a negative number on a setup
   failure: -1 mem_init, -2 vm_init, -3 load_image, -4 setup_stack. */
int ocerz_android_bind_imports(const char *path, int *unknown_out);
int ocerz_android_objc_fix_selrefs(const char *path, uint64_t slide);
int ocerz_android_load_dylibs(const char *main_path);
int ocerz_android_objc_register(void);
int ocerz_android_objc_register_classes(const char *path, uint64_t slide);
int ocerz_android_objc_run_loads(const char *path, uint64_t slide);
void ocerz_android_dylib_run_inits(void);
int ocerz_android_bridge_lookup(const char *name);

/* Run the image's C++ static constructors: the function pointers in every
 * __mod_init_func section (S_MOD_INIT_FUNC_POINTERS, type 9) and the offsets
 * in __init_offsets (S_INIT_FUNC_OFFSETS, type 22, relative to the image's
 * base, as arm64e images use).  dyld runs these just before main, after the
 * +load methods; nothing in the Android port did, so every C++ global with a
 * constructor (an iostream, a std::string, a table) came up zeroed and a
 * program that used it faulted or misbehaved.  Order: the image's sections in
 * header order, entries in order.  Exported: the dylib loader calls it too
 * (ocerz_android_dylib_run_inits). */
int ocerz_android_run_init_funcs(const char *path, uint64_t slide)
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
    close(fd);

    struct { uint64_t addr, size; uint32_t type; } inits[16];
    int ninits = 0;
    uint32_t at = 0;
    for (uint32_t i = 0; i < mh.ncmds; i++) {
        if (at + 8 > mh.sizeofcmds) break;
        uint32_t cmd, cmdsize;
        memcpy(&cmd, cmds + at, 4);
        memcpy(&cmdsize, cmds + at + 4, 4);
        if (cmdsize < 8 || at + cmdsize > mh.sizeofcmds) break;
        if (cmd == 0x19u && cmdsize >= sizeof(struct segment_command_64)) {
            struct segment_command_64 sc;
            memcpy(&sc, cmds + at, sizeof sc);
            uint32_t so = at + (uint32_t)sizeof(struct segment_command_64);
            for (uint32_t k = 0; k < sc.nsects && so + sizeof(struct section_64) <= at + cmdsize;
                 k++, so += sizeof(struct section_64)) {
                struct section_64 s;
                memcpy(&s, cmds + so, sizeof s);
                uint32_t type = s.flags & 0xffu;
                if ((type == 9u || type == 22u) && ninits < (int)(sizeof inits / sizeof inits[0])) {
                    inits[ninits].addr = s.addr + slide;
                    inits[ninits].size = s.size;
                    inits[ninits].type = type;
                    ninits++;
                }
            }
        }
        at += cmdsize;
    }
    free(cmds);
    int ran = 0;
    OcerzVM *vm = &g_vm;
    for (int i = 0; i < ninits; i++) {
        uint64_t n = inits[i].size / 8;
        for (uint64_t k = 0; k < n; k++) {
            uint64_t fn;
            if (inits[i].type == 9u)
                fn = ocerz_ld(inits[i].addr + k * 8, 8);
            else {   /* S_INIT_FUNC_OFFSETS: a 32-bit offset from the image base */
                uint32_t off = (uint32_t)ocerz_ld(inits[i].addr + k * 4, 4);
                fn = off ? g_vm.image.vmaddr_lo + slide + off : 0;
            }
            if (!fn)
                continue;
            ocerz_vm_call(vm, fn, NULL, 0, vm->stack_hi);
            ran++;
        }
    }
    return ran;
}

/* Identity guest memory (guest_base == 0): the guest then sees the host's own addresses, which is
   what an Objective-C object of the host runtime needs (the guest dereferences its isa).  Chosen by
   OCERZ_IDENTITY=1 or by calling ocerz_android_set_identity(1) before the first run.  The arena must
   be mapped at the image's own vmaddr, so the image is read first. */
static int g_identity;
int ocerz_android_set_identity(int on)
{
    if (g_mem_ready)
        return -1;   /* the arena is already chosen */
    g_identity = on != 0;
    return 0;
}

/* The low vmaddr of the image at `path` (the same value main.c's image_low_vmaddr returns):
   min over the non-zero segments of the vmaddr. */
static uint64_t image_low_vmaddr(const char *path)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return 0;
    uint64_t slice = 0;
    struct mach_header_64 mh;
    uint64_t lo = 0;
    if (ocerz_macho_slice_off(fd, &slice) == OCERZ_OK &&
        pread(fd, &mh, sizeof mh, (off_t)slice) == (ssize_t)sizeof mh && mh.magic == 0xfeedfacfu) {
        uint8_t *cmds = (uint8_t *)malloc(mh.sizeofcmds);
        if (cmds && pread(fd, cmds, mh.sizeofcmds, (off_t)(slice + sizeof mh)) == (ssize_t)mh.sizeofcmds) {
            uint64_t best = UINT64_MAX;
            uint32_t at = 0;
            for (uint32_t i = 0; i < mh.ncmds; i++) {
                if (at + 8 > mh.sizeofcmds) break;
                uint32_t cmd, cs;
                memcpy(&cmd, cmds + at, 4); memcpy(&cs, cmds + at + 4, 4);
                if (cs < 8 || at + cs > mh.sizeofcmds) break;
                if (cmd == 0x19u && cs >= sizeof(struct segment_command_64)) {
                    struct segment_command_64 sc;
                    memcpy(&sc, cmds + at, sizeof sc);
                    if (!(sc.vmaddr == 0 && sc.initprot == 0) && sc.vmaddr < best)
                        best = sc.vmaddr;
                }
                at += cs;
            }
            lo = best == UINT64_MAX ? 0 : best;
            free(cmds);
        }
    }
    close(fd);
    return lo;
}

int ocerz_android_run(const char *path, int argc, char **argv, char **envp)
{
    const char *id = getenv("OCERZ_IDENTITY");
    if (id && *id && *id != '0')
        g_identity = 1;
    if (g_identity) {
        if (!g_mem_ready) {
            uint64_t lo = image_low_vmaddr(path);
            if (!lo)
                lo = 0x100000000ull;
            if (ocerz_mem_init_identity_at(lo, 32ull << 30) != 0)
                return -1;
            g_mem_ready = 1;
        }
    } else if (ocerz_android_mem_init() != 0)
        return -1;
    int tso = tso_mode_from_env();
    memset(&g_vm, 0, sizeof g_vm);
    if (ocerz_vm_init(&g_vm) != 0)
        return -2;
    if (tso >= 0)
        __atomic_store_n(&g_vm.tso_mode, tso, __ATOMIC_RELEASE);
    {
        int mode = __atomic_load_n(&g_vm.tso_mode, __ATOMIC_RELAXED);
        /* main.c does the same: plain first (adaptive / relaxed), unless the
           caller asked for ordered from the start. */
        g_vm.jit_plain_mem = 1;
        g_vm.jit_ordered_required = 0;
        if (mode == OCERZ_TSO_ORDERED) {
            g_vm.jit_plain_mem = 0;
            g_vm.jit_ordered_required = 1;
        }
    }
    g_vm.jit_enabled = 1;
    g_vm_ready = 1;
    /* the x86 commpage at 0x7fffffe00000: the macOS build initialises it in
       dyld.c, which Android does not compile; a program that reads it
       (mach_absolute_time, gettimeofday's fast path, the CPU and memory words)
       would fault on an unmapped address without this. */
    ocerz_commpage_init();

    if (ocerz_load_image(path, &g_vm.image) != OCERZ_OK)
        return -3;
    /* The disk translation cache keeps records by guest address; the macOS
       build recognises its shared cache through cache.c.  On Android the
       executable's own host range is what may be kept (jit.c: tc_fixed ->
       ocerz_cache_region).  Records are only written with identity memory
       (guest_base == 0), which Machlator sets (OCERZ_IDENTITY=1). */
    ocerz_android_tcache_add_image((uint64_t)(uintptr_t)ocerz_g2h(g_vm.image.vmaddr_lo),
                                   (uint64_t)(uintptr_t)ocerz_g2h(g_vm.image.vmaddr_hi));
    /* The dylibs the image names: load them and index their exports before the
       image's imports are bound (src/android_dylib.c). */
    {
        int nd = ocerz_android_load_dylibs(path);
        if (nd > 0)
            fprintf(stderr, "ocerz: %d dylibs loaded from %s\n", nd, path);
    }
    {
        int on = ocerz_android_objc_register();
        if (on >= 0)
            fprintf(stderr, "ocerz: objc msgSend bridge entry %d\n", on);
    }
    /* Bind imports before the ObjC class registrar: a guest class's superclass
       and metaclass slots in __objc_data are filled by the bind pass and must
       already point at host class objects.  The dynamic ObjC bridge entries
       (msgSend / super / super2 / stret) are registered just above, so the
       guest's imports of them bind to the dynamic entries. */
    {
        int unknown = 0;
        int n = ocerz_android_bind_imports(path, &unknown);
        if (n > 0 || unknown > 0)
            fprintf(stderr, "ocerz: bound %d imports, %d unknown\n", n, unknown);
    }
    {
        int nc = ocerz_android_objc_register_classes(path, g_vm.image.slide);
        if (nc > 0)
            fprintf(stderr, "ocerz: objc classes registered: %d\n", nc);
        int n = ocerz_android_objc_fix_selrefs(path, g_vm.image.slide);
        if (n > 0)
            fprintf(stderr, "ocerz: objc selrefs rewritten: %d\n", n);
    }
    if (ocerz_setup_stack(&g_vm, &g_vm.image, argc, argv, envp) != OCERZ_OK)
        return -4;
    {
        /* each dylib's +load methods and static constructors first (dependency
           before dependent), then the main image's +load and constructors,
           before main -- as dyld does */
        ocerz_android_dylib_run_inits();
        int nl = ocerz_android_objc_run_loads(path, g_vm.image.slide);
        if (nl > 0)
            fprintf(stderr, "ocerz: objc +load methods run: %d\n", nl);
        int ni = ocerz_android_run_init_funcs(path, g_vm.image.slide);
        if (ni > 0)
            fprintf(stderr, "ocerz: C++ static initializers run: %d\n", ni);
    }
    if (!g_vm.image.entry_is_unixthread) {
        /* LC_MAIN: the entry is main(argc, argv, envp, apple, progvars), which
           dyld calls with those in rdi/rsi/rdx/rcx/r8 and a return address that
           exits with main's result.  ocerz_setup_stack built the kernel/dyld
           frame on the stack:
             [mh_gaddr, argc, argv[0..argc-1], NULL, envp[0..envc-1], NULL,
              apple_gaddr, NULL]
           Read argc/argv/envp/apple from it, put an exit stub as the return
           address, set the registers and run.  Without this a real macOS
           executable entered at main saw garbage in rdi/rsi and its return went
           nowhere; only a test _start that ignores registers worked before.
           This is what macOS's dyld.c does (build_frame's margs[4] + exit_stub). */
        uint64_t base = g_vm.cpu.gpr[OCERZ_RSP];
        uint64_t g_argc = ocerz_ld(base + 8, 8);
        uint64_t argv_arr = base + 16;
        uint64_t envp_arr = argv_arr + (g_argc + 1) * 8;
        uint64_t envc = 0;
        while (ocerz_ld(envp_arr + envc * 8, 8))
            envc++;
        uint64_t apple_arr = envp_arr + (envc + 1) * 8;
        /* exit stub: mov edi,eax; mov eax,0x2000001; syscall; hlt */
        /* exit stub: mov edi, eax ; mov eax, <call> ; syscall ; hlt.  When the
           host bridge has an `_exit` entry (Machlator registers one: the C
           library's exit(), which runs the __cxa_atexit handlers), main's
           return calls it -- on macOS main returns into libSystem's start,
           which calls exit(main's result).  Without it, the raw exit syscall,
           as before. */
        uint8_t exit_stub[10] = { 0x89, 0xc7, 0xb8, 0x01, 0x00, 0x00, 0x02, 0x0f, 0x05, 0xf4 };
        int exit_entry = ocerz_android_bridge_lookup("_exit");
        if (exit_entry >= 0) {
            uint32_t v = (3u << 24) | (uint32_t)exit_entry;
            memcpy(exit_stub + 3, &v, 4);
        }
        uint64_t stub = ocerz_map_anywhere(0x1000, PROT_READ | PROT_WRITE);
        if (stub) {
            memcpy(ocerz_g2h(stub), exit_stub, sizeof exit_stub);
            /* program_vars { mh, &argc, &argv, &envp, &apple } and the words
               those pointers address, just below the frame setup_stack built */
            uint64_t cells = base - 128;
            uint64_t pv = base - 64;
            ocerz_st(cells + 0, 4, g_argc);
            ocerz_st(cells + 8, 8, argv_arr);
            ocerz_st(cells + 16, 8, envp_arr);
            ocerz_st(cells + 24, 8, apple_arr);
            ocerz_st(pv + 0, 8, g_vm.image.mh_gaddr);
            ocerz_st(pv + 8, 8, cells + 0);
            ocerz_st(pv + 16, 8, cells + 8);
            ocerz_st(pv + 24, 8, cells + 16);
            ocerz_st(pv + 32, 8, cells + 24);
            ocerz_st(base - 8, 8, stub);
            g_vm.cpu.gpr[OCERZ_RDI] = g_argc;
            g_vm.cpu.gpr[OCERZ_RSI] = argv_arr;
            g_vm.cpu.gpr[OCERZ_RDX] = envp_arr;
            g_vm.cpu.gpr[OCERZ_RCX] = apple_arr;
            g_vm.cpu.gpr[OCERZ_R8] = pv;
            g_vm.cpu.gpr[OCERZ_RSP] = base - 8;
        }
    }
    g_vm.cpu.rip = g_vm.image.entry;
    return ocerz_vm_run(&g_vm);
}

/* Pointer to the process VM, for callers that need ocerz_vm_call afterwards. */
void *ocerz_android_vm(void)
{
    return g_vm_ready ? (void *)&g_vm : NULL;
}

/* Points the caller at the image currently loaded (entry address). */
uint64_t ocerz_android_entry(void)
{
    return g_vm.image.entry;
}
