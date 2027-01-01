/*
 * Calling a native (arm64) function from translated (x86_64) guest code, and
 * getting the result back in the guest's registers.
 *
 * The guest asks for it with a syscall whose class is 3 (Darwin's own classes
 * are 1 for Mach traps, 2 for BSD calls, 0 for the indirect call).  The syscall
 * number selects which entry of the table this file keeps; the arguments are
 * read from the guest's System V registers by the ABI engine in src/abi.c
 * (which has the signature of each entry) and are moved into the arm64
 * registers, the native function is called, and the result is written back
 * into the guest's rax / xmm0 the way a Darwin libSystem call would leave it.
 *
 * Why a syscall: the JIT's translated blocks already end in a syscall when the
 * guest executes one, so this works for code the JIT ran as well as for the
 * interpreter, and needs no code at the target side.
 *
 * The caller sets:
 *   rax = (3 << 24) | table index
 *   other syscall argument registers = the call's own arguments
 * The result: rax (and, for a floating-point result, xmm0) as the signature
 * of the table entry says; the arithmetic flags come back as the kernel's.
 *
 * The Android side has no ObjC, no frameworks, nothing to call yet: the table
 * starts empty.  Linux builds can put C functions in it with
 * ocerz_android_bridge_register, which is how the tests exercise the whole
 * path without any of Machlator's platform layer.
 */
#include "ocerz/types.h"
#include "ocerz/vm.h"
#include "ocerz/cpu.h"
#include "ocerz/interp.h"
#include "ocerz/abi.h"
#include "ocerz/mem.h"
#include "ocerz/flags.h"
#include "ocerz/android_compat.h"

#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

#include <errno.h>
#include <stdlib.h>
#include <string.h>

/* The function table grows by doubling up to this cap.  Machlator registers its
   whole Darwin symbol table (5567 names): with 4096 the last 1022 were refused
   (entries_reserve() returned -1) and the guest's imports of them (_pthread_*,
   _printf, ...) stayed unbound -> __stub_helper -> rip 0. */
#define ANDROID_BRIDGE_MAX 65536

struct android_bridge_entry {
    const void *fn;
    char *notation;
    char *name;          /* the symbol name a guest import binds to, or NULL */
    OcerzAbiSig sig;
    int have_sig;
    int objc_kind;       /* 0 none; 1 msgSend; 2 msgSendSuper; 3 msgSendSuper2; 4 msgSend_stret */
    int variadic;        /* 0 none, 1 one trailing int, 2 printf-style (format drives), 3 scanf-style (pointers) */
    int block_kind;      /* 0 none; 1 invoke trampoline, 2 _Block_copy/_objc_retainBlock, 3 _Block_object_assign */
    int exc_kind;        /* 0 none; 1.. the exception bridge entries (android_exc_* below) */
};

static struct android_bridge_entry *g_entries;
static int g_entries_n;
static int g_entries_cap;

/* Grow the table when it is full, so a caller can register a whole symbol table
   (Machlator registers several hundred Darwin shims) without knowing a limit. */
static int entries_reserve(void)
{
    if (g_entries_n < g_entries_cap)
        return 0;
    int cap = g_entries_cap ? g_entries_cap * 2 : 64;
    if (cap > ANDROID_BRIDGE_MAX)
        cap = ANDROID_BRIDGE_MAX;
    if (g_entries_n >= cap)
        return -1;
    struct android_bridge_entry *n = (struct android_bridge_entry *)realloc(g_entries, (size_t)cap * sizeof *n);
    if (!n)
        return -1;
    g_entries = n;
    g_entries_cap = cap;
    return 0;
}

/* Register a native function under `notation` (abi.c's signature language:
   i(i) for int f(int), p(pp) for memcpy, d(d) for sin, ...).  Returns the
   syscall number for it, or -1 when the table is full or the notation is
   malformed. */
int ocerz_android_bridge_register_named(const char *name, const void *fn, const char *notation);

int ocerz_android_bridge_register(const void *fn, const char *notation)
{
    return ocerz_android_bridge_register_named(NULL, fn, notation);
}

/* Same, under the name a Mach-O import of the guest uses: `_write` for write. */
int ocerz_android_bridge_register_named(const char *name, const void *fn, const char *notation)
{
    if (!fn || !notation || entries_reserve() != 0)
        return -1;
    struct android_bridge_entry *e = &g_entries[g_entries_n];
    if (ocerz_abi_parse(notation, &e->sig) != 0) {
        static int said;
        if (said < 64) {
            said++;
            fprintf(stderr, "ocerz: bridge register failed: %s notation '%s'\n",
                    name ? name : "?", notation);
        }
        return -1;
    }
    e->fn = fn;
    e->notation = strdup(notation);
    e->name = name ? strdup(name) : NULL;
    e->have_sig = 1;
    /* The guest's block runtime functions are answered in blocks.c.  The host function and
       its signature stay in the entry (blocks.c calls it), but a guest call is sent to the
       Android block bridge instead of calling the host function with a guest stack block
       whose x86 helpers it would run as arm64 code. */
    if (name && (!strcmp(name, "__Block_copy") || !strcmp(name, "_objc_retainBlock")))
        e->block_kind = 2;
    else if (name && !strcmp(name, "__Block_object_assign"))
        e->block_kind = 3;
    return g_entries_n++;
}

/* The Objective-C message bridge entry: the guest's objc_msgSend.  Its signature is not fixed -- it is read
   from the method the send reaches (android_objc.c) -- so the entry is flagged and ocerz_android_bridge_call
   sends it there instead of calling the ABI engine with a stored signature. */
int ocerz_android_bridge_register_objc(const char *name, int kind);

int ocerz_android_bridge_register_msgsend(const char *name)
{
    return ocerz_android_bridge_register_objc(name, 1);
}

int ocerz_android_bridge_register_objc(const char *name, int kind)
{
    if (entries_reserve() != 0)
        return -1;
    /* A generic _objc_msgSend may already be registered (the runtime registers its whole symbol
       table before this is called): turn that entry into the dynamic one instead of adding a
       second name, or the guest's import would keep binding to the generic signature. */
    if (name) {
        for (int i = 0; i < g_entries_n; i++)
            if (g_entries[i].name && strcmp(g_entries[i].name, name) == 0) {
                g_entries[i].objc_kind = kind;
                g_entries[i].have_sig = 0;
                return i;
            }
    }
    struct android_bridge_entry *e = &g_entries[g_entries_n];
    memset(e, 0, sizeof *e);
    e->name = name ? strdup(name) : NULL;
    e->objc_kind = kind;
    return g_entries_n++;
}

/* The Android block bridge's own entries (blocks.c answers them).  `kind` is
   the block_kind above: 1 the invoke trampoline a native block's guest view
   calls, 2 _Block_copy / _objc_retainBlock, 3 _Block_object_assign. */
int ocerz_block_android_invoke(OcerzCPU *cpu);
int ocerz_block_android_copy(OcerzCPU *cpu);
int ocerz_block_android_object_assign(OcerzCPU *cpu);

int ocerz_android_bridge_register_block(const char *name, int kind)
{
    if (entries_reserve() != 0)
        return -1;
    struct android_bridge_entry *e = &g_entries[g_entries_n];
    memset(e, 0, sizeof *e);
    e->name = name ? strdup(name) : NULL;
    e->block_kind = kind;
    return g_entries_n++;
}

/* A guest stub for the block-invoke entry (block_kind 1): the same 16 bytes as
   an import stub, in a page of its own.  The invoke word of a native block's
   guest view holds its guest address; the guest's call reaches
   ocerz_android_bridge_call, which runs ocerz_block_invoke_trap. */
uint64_t ocerz_android_block_trampoline(void)
{
    static int entry = -1;
    static uint64_t page;
    if (entry < 0) {
        entry = ocerz_android_bridge_register_block(NULL, 1);
        if (entry < 0)
            return 0;
    }
    if (!page) {
        page = ocerz_map_anywhere(0x1000, 7 /* RWX */);
        if (!page)
            return 0;
        uint8_t *p = (uint8_t *)ocerz_g2h(page);
        memset(p, 0x90, 16);
        p[0] = 0xb8;                              /* mov eax, imm32 */
        uint32_t v = (uint32_t)((3u << 24) | (uint32_t)entry);
        memcpy(p + 1, &v, 4);
        p[5] = 0x0f;                              /* syscall */
        p[6] = 0x05;
        p[7] = 0xc3;                              /* ret */
    }
    return page;
}

/* ---- data symbols -------------------------------------------------------
   Not every import a guest binds is a function.  A class reference such as
   _OBJC_CLASS_$_NSObject, a global block, a constant struct: the guest reads
   the address out of its __got and uses it as data.  Binding those to a call
   stub would hand it the stub's address instead of the object.  So the table
   keeps a second list of plain addresses, written straight into the slot.

   This only makes sense with identity memory (guest address == host address):
   the address of a host object is only usable by the guest there.  */
#define ANDROID_BRIDGE_DATA_MAX 4096
static struct { char *name; const void *addr; } g_data[ANDROID_BRIDGE_DATA_MAX];
static int g_data_n;

int ocerz_android_bridge_register_data(const char *name, const void *addr)
{
    if (!name || !addr || g_data_n >= ANDROID_BRIDGE_DATA_MAX)
        return -1;
    for (int i = 0; i < g_data_n; i++)
        if (strcmp(g_data[i].name, name) == 0) { g_data[i].addr = addr; return i; }
    g_data[g_data_n].name = strdup(name);
    g_data[g_data_n].addr = addr;
    return g_data_n++;
}

/* The address registered under `name`, or NULL. */
const void *ocerz_android_bridge_lookup_data(const char *name)
{
    if (!name)
        return NULL;
    for (int i = 0; i < g_data_n; i++)
        if (strcmp(g_data[i].name, name) == 0)
            return g_data[i].addr;
    return NULL;
}

int ocerz_android_bridge_data_count(void) { return g_data_n; }

/* A variadic function: the named part has a notation, the rest is read out of the
   guest's registers/stack the way the format string (or the one fixed argument the
   ellipsis stands for) says, and put on the arm64 stack in the order Apple's variadic
   convention wants (every variadic argument in its own eight-byte slot, a double
   included, where the x86_64 guest put it in registers). */
int ocerz_android_bridge_register_variadic(const char *name, const void *fn, const char *named_notation,
                                           int mode)
{
    if (!fn || !named_notation || entries_reserve() != 0)
        return -1;
    struct android_bridge_entry *e = &g_entries[g_entries_n];
    memset(e, 0, sizeof *e);
    if (ocerz_abi_parse(named_notation, &e->sig) != 0)
        return -1;
    e->fn = fn;
    e->notation = strdup(named_notation);
    e->name = name ? strdup(name) : NULL;
    e->have_sig = 1;
    e->variadic = mode;
    return g_entries_n++;
}

/* The entry number registered under `name`, or -1. */
int ocerz_android_bridge_lookup(const char *name)
{
    if (!name)
        return -1;
    for (int i = 0; i < g_entries_n; i++)
        if (g_entries[i].name && strcmp(g_entries[i].name, name) == 0)
            return i;
    return -1;
}

/* Dynamic resolution hook: a name the table has no entry for can be offered to
   the host, which resolves it with its own tables, its lazy provider (OpenGL
   entry points) and its unresolved-symbol fallback (the same pipeline the arm64
   loader uses).  The host's resolver callback registers the answer as a new
   bridge entry.  Machlator sets it from x86_bridge.cpp. */
typedef void *(*ocerz_android_bridge_resolve_fn)(const char *name, const char **notation_out, int *is_data);
static ocerz_android_bridge_resolve_fn g_host_resolve;

void ocerz_android_bridge_set_resolver(ocerz_android_bridge_resolve_fn fn)
{
    g_host_resolve = fn;
}

int ocerz_android_bridge_lookup_or_resolve(const char *name)
{
    int e = ocerz_android_bridge_lookup(name);
    if (e >= 0 || !g_host_resolve || !name)
        return e;
    const char *notation = NULL;
    int is_data = 0;
    void *fn = g_host_resolve(name, &notation, &is_data);
    if (!fn)
        return -1;
    /* -2: the name is a data symbol (an ObjC class object, a constant): it goes
       into the data table and the caller re-reads it with lookup_data.  Binding
       it as a function would hand the guest a stub address where it expects a
       pointer (Hue's _OBJC_CLASS_$_NSTableView became ScreenSelectorTableView's
       superclass -> class_addMethod crashed on it). */
    if (is_data) {
        if (ocerz_android_bridge_register_data(name, fn) >= 0)
            return -2;
        return -1;
    }
    return ocerz_android_bridge_register_named(name, fn, notation ? notation : "l(LLLLLL)");
}

int ocerz_android_bridge_count(void)
{
    return g_entries_n;
}

/* The host function behind entry `number`, or NULL.  The Objective-C bridge
   (src/android_objc.c) looks the runtime's own reflection functions up here
   instead of catching them as guest symbols. */
const void *ocerz_android_bridge_fn(int number)
{
    if (number < 0 || number >= g_entries_n || !g_entries[number].fn)
        return NULL;
    return g_entries[number].fn;
}

/* Forward declared: the ABI engine in src/abi.c does the register walk. */
int ocerz_abi_perform(const OcerzAbiSig *sig, const void *fn, OcerzCPU *cpu);

int ocerz_android_objc_msgsend(OcerzCPU *cpu);
int ocerz_android_objc_msgsend_kind(OcerzCPU *cpu, int kind);

/* ---- variadic host functions -------------------------------------------
 * The notation has nowhere to say where a function's fixed arguments stop, so a
 * variadic shim is registered with the notation of its NAMED part plus a mode:
 *
 *   1  one trailing int    open(path, flags, mode), fcntl(fd, cmd, arg)
 *   2  printf-style        the last named pointer is a format string
 *   3  scanf-style         same, every variadic argument is a pointer
 *
 * x86_64 passes variadic arguments like fixed ones (next integer/xmm register, then
 * the stack); Apple arm64 puts every variadic argument on the stack in its own
 * eight-byte slot, a double included, no floating-point register used.  The named
 * part is read with ocerz_abi_read_guest (x86 side), the variadic part with
 * ocerz_abi_va_start/va_arg (also x86 side), and the two go to the host the arm64
 * way: named in registers, variadic appended to the stack block. */

#define ANDROID_VA_ONE_INT 1
#define ANDROID_VA_PRINTF 2
#define ANDROID_VA_SCANF 3

int ocerz_objc_format_classes(const char *fmt, int dialect, char *out, size_t outlen,
                              const char **why);
#define ANDROID_FMT_C 1

static int va_int_arg_count(const OcerzAbiSig *sig, int upto)
{
    int n = 0;
    for (int i = 0; i < upto; i++)
        if (sig->arg[i] != 'f' && sig->arg[i] != 'd' && sig->arg[i] != 'D')
            n++;
    return n;
}

static int android_variadic_call(struct android_bridge_entry *e, OcerzCPU *cpu)
{
    OcerzAbiCall call;
    if (ocerz_abi_read_guest(&e->sig, cpu, &call) != OCERZ_OK)
        return OCERZ_EUNSUP;

    uint64_t stack[OCERZ_ABI_MAX_STACK + 256];
    size_t words = (size_t)call.nstack;
    if (words > OCERZ_ABI_MAX_STACK)
        return OCERZ_EUNSUP;
    memcpy(stack, call.stack, words * 8);

    uint64_t slots[256];
    int nslots = 0;

    if (e->variadic == ANDROID_VA_ONE_INT) {
        /* the ellipsis stands for one int that is only used when the flags say so */
        OcerzAbiVaList va;
        uint64_t w = 0;
        if (ocerz_abi_va_start(&e->sig, cpu, &va) == OCERZ_OK)
            ocerz_abi_va_arg(&va, cpu, 'L', &w);   /* no narrowing: the slot may be a pointer (curl setopt) */
        slots[nslots++] = w;
    } else {
        /* the format string is the last named argument (a pointer) */
        int n = e->sig.nargs;
        int fi = -1;
        for (int i = n - 1; i >= 0; i--)
            if (e->sig.arg[i] == 'p') { fi = i; break; }
        if (fi < 0)
            return OCERZ_EUNSUP;
        const char *fmt = (const char *)(uintptr_t)call.x[va_int_arg_count(&e->sig, fi)];
        if (!fmt)
            return OCERZ_EUNSUP;

        char classes[257];
        const char *why = NULL;
        int nc = ocerz_objc_format_classes(fmt, ANDROID_FMT_C, classes, sizeof classes, &why);
        if (nc < 0 || nc > 256)
            return OCERZ_EUNSUP;

        OcerzAbiVaList va;
        if (ocerz_abi_va_start(&e->sig, cpu, &va) != OCERZ_OK)
            return OCERZ_EUNSUP;
        for (int k = 0; k < nc; k++) {
            char c = classes[k];
            if (e->variadic == ANDROID_VA_SCANF)
                c = 'p';   /* every scanf variadic argument is a pointer */
            uint64_t w = 0;
            if (ocerz_abi_va_arg(&va, cpu, c, &w) != OCERZ_OK)
                return OCERZ_EUNSUP;
            slots[nslots++] = w;
        }
    }

    if (words + (size_t)nslots > sizeof stack / sizeof stack[0])
        return OCERZ_EUNSUP;
    memcpy(stack + words, slots, (size_t)nslots * 8);
    words += (size_t)nslots;

    uint64_t fpcr = ocerz_abi_round_swap(OCERZ_ABI_ROUND_NEAREST);
    ocerz_abi_call_native(e->fn, call.x, call.v, stack, (uint64_t)words * 8, call.x8, call.rx, call.rv);
    int err = errno;
    ocerz_abi_round_swap(fpcr & OCERZ_ABI_ROUND_MASK);
    ocerz_abi_write_result(&e->sig, cpu, &call);
    ocerz_abi_release_owned(&call);
    errno = err;
    return OCERZ_OK;
}

/* The generic signature `l(LLLLLL)` hands the host six 64-bit integers.  A pointer
 * argument arrived as a guest address, and the host function needs a host address:
 * the notation's 'p' class does that (ocerz_g2h) but a generic signature has no 'p'.
 * So for an entry whose signature is the generic one, every argument that lands in
 * the guest arena is converted here before the call, and a result that lands in the
 * host address space is converted back (h2g).  With identity memory the conversion
 * is a no-op (guest_base == 0) and this changes nothing. */
static int is_generic_sig(const struct android_bridge_entry *e)
{
    return e->notation && strcmp(e->notation, "l(LLLLLL)") == 0;
}

static const int g_guest_arg_regs[6] = { OCERZ_RDI, OCERZ_RSI, OCERZ_RDX, OCERZ_RCX, OCERZ_R8, OCERZ_R9 };

/* The exception bridge (defined at the end of this file): entry kinds. */
#define ANDROID_EXC_CXA_ALLOC   1
#define ANDROID_EXC_CXA_FREE    2
#define ANDROID_EXC_CXA_THROW   3
#define ANDROID_EXC_BEGIN_CATCH 4
#define ANDROID_EXC_END_CATCH   5
#define ANDROID_EXC_UNWIND_RESUME 6
#define ANDROID_EXC_CXA_RETHROW 7
#define ANDROID_EXC_OBJC_THROW  8
#define ANDROID_EXC_OBJC_BEGIN  9
#define ANDROID_EXC_OBJC_END    10
#define ANDROID_EXC_PERSONALITY 11
#define ANDROID_EXC_UNEXPECTED 12
#define ANDROID_EXC_TERMINATE  13
#define ANDROID_EXC_SET_TERM   14
#define ANDROID_EXC_RAISE      15   /* _Unwind_RaiseException: a foreign exception */
static int android_exc_dispatch(int kind, OcerzCPU *cpu);

/* Register (or upgrade) one exception entry by symbol name.  An entry that
   already exists under the name is turned into the exception one, because the
   runtime registers its own (arm64) libc++abi symbols first and the guest's
   import must not bind to those: the guest's frames are x86 frames. */
static int exc_register(const char *name, int kind)
{
    if (entries_reserve() != 0)
        return -1;
    for (int i = 0; i < g_entries_n; i++)
        if (g_entries[i].name && strcmp(g_entries[i].name, name) == 0) {
            g_entries[i].exc_kind = kind;
            g_entries[i].have_sig = 0;
            g_entries[i].fn = NULL;
            return i;
        }
    struct android_bridge_entry *e = &g_entries[g_entries_n];
    memset(e, 0, sizeof *e);
    e->name = strdup(name);
    e->exc_kind = kind;
    return g_entries_n++;
}

/* Itanium type_info objects for the fundamental types: the guest links
   against __ZTIi and friends, and a catch (int) compares the thrown type_info
   with it by name.  Layout (as libc++abi): vtable pointer, then the
   null-terminated name string, both addressed by guest pointers. */
/* The three Itanium type_info vtables this file needs to tell apart.  A
   typeinfo object's first word points at its vtable's slot 2 (the vtable
   symbol's address + 16).  __si_class_type_info carries a pointer to its base
   typeinfo right after the name (word 2); __vmi_class_type_info carries a count
   and base list there; plain __class_type_info is the leaf. */
static uint64_t g_tv_class, g_tv_si;

static void exc_register_typeinfo(const char *sym, const char *name, size_t len)
{
    static uint64_t g_tvtable[2];   /* only its address matters to the guest */
    uint64_t block = ocerz_map_anywhere(64, PROT_READ | PROT_WRITE);
    if (!block)
        return;
    uint64_t name_g = block + 16;
    for (size_t i = 0; i <= len; i++)
        ocerz_st(name_g + i, 1, (uint64_t)(uint8_t)name[i]);
    ocerz_st(block, 8, (uint64_t)(uintptr_t)&g_tvtable[2]);
    ocerz_st(block + 8, 8, name_g);
    ocerz_android_bridge_register_data(sym, (const void *)(uintptr_t)block);
}

static void exc_register_fundamentals(void)
{
    static int done;
    if (done)
        return;
    done = 1;
    struct { const char *sym, *name; } tab[] = {
        { "__ZTIv", "v" }, { "__ZTIb", "b" }, { "__ZTIc", "c" }, { "__ZTIa", "a" },
        { "__ZTIh", "h" }, { "__ZTIs", "s" }, { "__ZTIt", "t" }, { "__ZTIi", "i" },
        { "__ZTIj", "j" }, { "__ZTIl", "l" }, { "__ZTIm", "m" }, { "__ZTIx", "x" },
        { "__ZTIy", "y" }, { "__ZTIf", "f" }, { "__ZTId", "d" }, { "__ZTIw", "w" },
        { "__ZTIDn", "Dn" }, { "__ZTIPKc", "PKc" }, { "__ZTIPc", "Pc" },
        { "__ZTIPKv", "PKv" }, { "__ZTIPv", "Pv" },
    };
    for (size_t i = 0; i < sizeof tab / sizeof tab[0]; i++)
        exc_register_typeinfo(tab[i].sym, tab[i].name, strlen(tab[i].name));
    /* the type_info vtable symbols: data, never called by this path, but the
       guest's typeinfo objects hold a pointer to their first slot */
    static uint64_t g_vtable[32];
    static const char *names[] = {
        "__ZTVN10__cxxabiv117__class_type_infoE",
        "__ZTVN10__cxxabiv120__si_class_type_infoE",
        "__ZTVN10__cxxabiv121__vmi_class_type_infoE",
        "__ZTVN10__cxxabiv119__pointer_type_infoE",
        "__ZTVN10__cxxabiv120__function_type_infoE",
    };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        ocerz_android_bridge_register_data(names[i], &g_vtable[i]);
    g_tv_class = (uint64_t)(uintptr_t)&g_vtable[0];
    g_tv_si = (uint64_t)(uintptr_t)&g_vtable[1];
    /* Objective-C: @catch (id) refers to _OBJC_EHTYPE_id: {vtable, name, cls} */
    static uint64_t g_ehtype_id[3];
    g_ehtype_id[1] = (uint64_t)(uintptr_t)"id";
    ocerz_android_bridge_register_data("_OBJC_EHTYPE_id", g_ehtype_id);
}

/* Called from ocerz_android_objc_register (android_objc.c) on every run.  A
   run starts from a clean exception state: the image may be a different one
   than the last ocerz_android_run in this process. */
static void exc_reset_state(void);

int ocerz_android_exc_register(void)
{
    exc_reset_state();
    exc_register_fundamentals();
    int n = 0;
    if (exc_register("___cxa_allocate_exception", ANDROID_EXC_CXA_ALLOC) >= 0) n++;
    if (exc_register("___cxa_free_exception", ANDROID_EXC_CXA_FREE) >= 0) n++;
    if (exc_register("___cxa_throw", ANDROID_EXC_CXA_THROW) >= 0) n++;
    if (exc_register("___cxa_begin_catch", ANDROID_EXC_BEGIN_CATCH) >= 0) n++;
    if (exc_register("___cxa_end_catch", ANDROID_EXC_END_CATCH) >= 0) n++;
    if (exc_register("__Unwind_Resume", ANDROID_EXC_UNWIND_RESUME) >= 0) n++;
    if (exc_register("___cxa_rethrow", ANDROID_EXC_CXA_RETHROW) >= 0) n++;
    if (exc_register("_objc_exception_throw", ANDROID_EXC_OBJC_THROW) >= 0) n++;
    if (exc_register("_objc_begin_catch", ANDROID_EXC_OBJC_BEGIN) >= 0) n++;
    if (exc_register("_objc_end_catch", ANDROID_EXC_OBJC_END) >= 0) n++;
    /* the guest never calls these: this file reads the tables itself.  They
       are registered so a stray call answers CONTINUE_UNWIND (8) instead of
       falling into an empty stub; if a guest had linked libc++abi's own
       personality it would see the same thing this file computes. */
    if (exc_register("___gxx_personality_v0", ANDROID_EXC_PERSONALITY) >= 0) n++;
    if (exc_register("___objc_personality_v0", ANDROID_EXC_PERSONALITY) >= 0) n++;
    /* exception-spec / ill-formed-C++ corners: a real libc++abi image imports
       these, and without an entry they would fall into an empty stub and
       return, leaving the C++ runtime in a state that looks like success. */
    if (exc_register("___cxa_call_unexpected", ANDROID_EXC_UNEXPECTED) >= 0) n++;
    if (exc_register("___cxa_call_terminate", ANDROID_EXC_TERMINATE) >= 0) n++;
    if (exc_register("__ZSt9terminatev", ANDROID_EXC_TERMINATE) >= 0) n++;
    if (exc_register("__ZSt13set_terminatePFvvE", ANDROID_EXC_SET_TERM) >= 0) n++;
    if (exc_register("__Unwind_RaiseException", ANDROID_EXC_RAISE) >= 0) n++;
    if (exc_register("___cxa_pure_virtual", ANDROID_EXC_TERMINATE) >= 0) n++;
    return n;
}

int ocerz_android_bridge_call(int number, OcerzCPU *cpu)
{
    if (number < 0 || number >= g_entries_n)
        return OCERZ_EUNSUP;
    /* The x86 `syscall` instruction itself puts the return address in rcx --
     * and rcx is the 4th integer argument register.  A call that arrives
     * through our import stub has saved the guest's rcx in r10 before the
     * syscall (mov r10, rcx in android_imports.c stub_for), so put it back
     * here, before any argument is read.  A hand-written `syscall` that
     * passes its 4th argument in rcx loses it (rcx is the return address by
     * then); compiled code always goes through the stub. */
    cpu->gpr[OCERZ_RCX] = cpu->gpr[OCERZ_R10];
    struct android_bridge_entry *e = &g_entries[number];
    if (e->objc_kind)
        return ocerz_android_objc_msgsend_kind(cpu, e->objc_kind);
    if (e->block_kind) {
        switch (e->block_kind) {
        case 1: return ocerz_block_android_invoke(cpu);
        case 2: return ocerz_block_android_copy(cpu);
        case 3: return ocerz_block_android_object_assign(cpu);
        default: return OCERZ_EUNSUP;
        }
    }
    if (e->exc_kind)
        return android_exc_dispatch(e->exc_kind, cpu);
    if (!e->have_sig || !e->fn)
        return OCERZ_EUNSUP;

    if (e->variadic)
        return android_variadic_call(e, cpu);
    if (is_generic_sig(e)) {
        /* guest address -> host address for each argument that is one; undo after */
        int conv = 0;
        uint64_t saved[6];
        for (int i = 0; i < 6; i++) {
            uint64_t v = cpu->gpr[g_guest_arg_regs[i]];
            saved[i] = v;
            if (v >= ocerz_arena_lo && v < ocerz_arena_hi && ocerz_guest_base != 0) {
                cpu->gpr[g_guest_arg_regs[i]] = (uint64_t)(uintptr_t)ocerz_g2h(v);
                conv++;
            }
        }
        if (conv) {
            uint64_t saved_rip = cpu->rip;
            uint64_t saved_rsp = cpu->gpr[OCERZ_RSP];
            int rc = ocerz_abi_perform(&e->sig, e->fn, cpu);
            cpu->rip = saved_rip;
            cpu->gpr[OCERZ_RSP] = saved_rsp;
            /* the result may be a host address: give it back as a guest one */
            uint64_t r = cpu->gpr[OCERZ_RAX];
            if (ocerz_h2g((const void *)(uintptr_t)r) != r)
                cpu->gpr[OCERZ_RAX] = ocerz_h2g((const void *)(uintptr_t)r);
            return rc;
        }
    }

    /* ocerz_abi_perform is the bridge of a `call` instruction: when it returns
       it pops a return address off the guest stack into cpu->rip (that is how
       a bridged call comes back).  We are entered from a syscall, where the
       guest's rip is already the instruction after the syscall and the stack
       still belongs to the caller.  Save both and put them back. */
    uint64_t saved_rip = cpu->rip;
    uint64_t saved_rsp = cpu->gpr[OCERZ_RSP];
    int rc = ocerz_abi_perform(&e->sig, e->fn, cpu);
    cpu->rip = saved_rip;
    cpu->gpr[OCERZ_RSP] = saved_rsp;
    return rc;
}

#define EXC_URC_NO_REASON 0
#define EXC_URC_FOREIGN_EXCEPTION_CAUGHT 1
#define EXC_URC_FATAL_PHASE1_ERROR 3
#define EXC_URC_END_OF_STACK 5
#define EXC_URC_HANDLER_FOUND 6
#define EXC_URC_INSTALL_CONTEXT 7
#define EXC_URC_CONTINUE_UNWIND 8

#define EXC_CLASS_CXX 0x474e5543432b2b00ull   /* "GNUCC++\0" in little-endian bytes */

struct exc_unwind {
    uint64_t exception_class;
    void (*exception_cleanup)(struct exc_unwind *, int);
    uint64_t private_1;
    uint64_t private_2;
};

/* __cxa_exception (Itanium ABI): unwindHeader first, the rest after it, so the
 * thrown object follows the whole header. */
struct exc_header {
    struct exc_unwind unwindHeader;
    void *exceptionType;
    void (*exceptionDestructor)(void *);
    void *unexpectedHandler;
    void *terminateHandler;
    struct exc_header *nextException;
    int handlerCount;
    int handlerSwitchValue;
    const uint8_t *actionRecord;
    const uint8_t *languageSpecificData;
    void *catchTemp;
    void *adjustedPtr;
};

#define EXC_HDR_SIZE 128u
_Static_assert(sizeof(struct exc_header) <= EXC_HDR_SIZE, "header over 128 bytes");

/* The ring of exception headers we have handed out.  The header pointer is the
 * arena block base, the object pointer is base + EXC_HDR_SIZE. */
struct exc_slot {
    struct exc_header *h;   /* guest pointer to the header */
    void *obj;              /* guest pointer to the object */
    int live;
    int is_objc;
    void *objc_obj;
    int64_t selector;
};
#define EXC_MAX 256
/* guest pointer -> host view of the exception header (identity or arena mode) */
#define EXC_H(p) ((struct exc_header *)ocerz_g2h((uint64_t)(uintptr_t)(p)))
static struct exc_slot g_slots[EXC_MAX];
static int g_slots_n;
static struct exc_slot *g_current;   /* the exception being caught */
static struct exc_slot *g_last;      /* the last one thrown (for _Unwind_Resume) */
/* the guest's std::terminate handler (std::set_terminate); 0 = the default */
static uint64_t g_terminate_handler;

static struct exc_slot *slot_of_obj(void *obj)
{
    for (int i = 0; i < g_slots_n; i++)
        if (g_slots[i].live && g_slots[i].obj == obj)
            return &g_slots[i];
    return NULL;
}
static struct exc_slot *slot_of_hdr(void *h)
{
    for (int i = 0; i < g_slots_n; i++)
        if (g_slots[i].live && (void *)g_slots[i].h == h)
            return &g_slots[i];
    return NULL;
}

/* ---- reading the image's __unwind_info ---------------------------------- */

struct exc_image {
    uint64_t base;      /* the image's load address (mh_gaddr) */
    uint64_t ui, ui_size;
    int ready;
};
static struct exc_image g_img;

/* Guest reads used by the unwinder: these tables are trusted but a corrupt or
   wrong table must make the walk fail, never fault the host. */
static uint32_t r32(uint64_t g) { return ocerz_addr_readable(g) ? (uint32_t)ocerz_ld(g, 4) : 0; }
static uint16_t r16(uint64_t g) { return ocerz_addr_readable(g) ? (uint16_t)ocerz_ld(g, 2) : 0; }
static uint8_t  r8(uint64_t g) { return ocerz_addr_readable(g) ? (uint8_t)ocerz_ld(g, 1) : 0; }

static int find_section(const char *path, uint64_t slide, const char *want, uint64_t *addr,
                        uint64_t *size)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return 0;
    uint64_t slice = 0;
    struct mach_header_64 mh;
    if (ocerz_macho_slice_off(fd, &slice) != OCERZ_OK ||
        pread(fd, &mh, sizeof mh, (off_t)slice) != (ssize_t)sizeof mh || mh.magic != 0xfeedfacfu) { close(fd); return 0; }
    uint8_t *cmds = (uint8_t *)malloc(mh.sizeofcmds);
    if (!cmds || pread(fd, cmds, mh.sizeofcmds, (off_t)(slice + sizeof mh)) != (ssize_t)mh.sizeofcmds) {
        free(cmds); close(fd); return 0;
    }
    close(fd);
    int found = 0;
    uint32_t at = 0;
    for (uint32_t i = 0; i < mh.ncmds && at + 8 <= mh.sizeofcmds; i++) {
        uint32_t cmd, cs;
        memcpy(&cmd, cmds + at, 4); memcpy(&cs, cmds + at + 4, 4);
        if (cs < 8 || at + cs > mh.sizeofcmds) break;
        if (cmd == 0x19u && cs >= sizeof(struct segment_command_64)) {
            struct segment_command_64 sc;
            memcpy(&sc, cmds + at, sizeof sc);
            for (uint32_t k = 0; k < sc.nsects; k++) {
                struct section_64 s;
                uint32_t so = at + (uint32_t)sizeof(struct segment_command_64) + k * (uint32_t)sizeof s;
                if (so + sizeof s > at + cs) break;
                memcpy(&s, cmds + so, sizeof s);
                if (strncmp(s.sectname, want, sizeof s.sectname) == 0) {
                    *addr = s.addr + slide;
                    *size = s.size;
                    found = 1;
                }
            }
        }
        at += cs;
    }
    free(cmds);
    return found;
}

static int image_ready(struct OcerzVM *vm)
{
    if (g_img.ready)
        return 1;
    if (!vm || !vm->image.path[0])
        return 0;
    g_img.base = vm->image.mh_gaddr;
    if (!find_section(vm->image.path, vm->image.slide, "__unwind_info", &g_img.ui, &g_img.ui_size))
        g_img.ui = 0;
    g_img.ready = 1;
    if (getenv("OCERZ_EXCLOG"))
        fprintf(stderr, "ocerz: exc: image path=%s base=%#llx ui=%#llx size=%llu\n",
                vm->image.path, (unsigned long long)g_img.base, (unsigned long long)g_img.ui,
                (unsigned long long)g_img.ui_size);
    return g_img.ui != 0;
}

struct exc_cu {
    uint64_t start, end;
    uint32_t enc;
    uint64_t lsda;
};

static int compact_lookup(uint64_t pc, struct exc_cu *out)
{
    if (!g_img.ui)
        return 0;
    if (getenv("OCERZ_EXCLOG"))
        fprintf(stderr, "ocerz: exc: lookup pc=%#llx base=%#llx\n", (unsigned long long)pc,
                (unsigned long long)g_img.base);
    uint64_t ui = g_img.ui;
    uint32_t index_off = r32(ui + 20), index_cnt = r32(ui + 24);
    if (index_cnt < 2)
        return 0;
    uint32_t target = (uint32_t)(pc - g_img.base);
    uint32_t lo = 0, hi = index_cnt - 1;
    while (lo + 1 < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (r32(ui + index_off + (uint64_t)mid * 12) <= target) lo = mid; else hi = mid;
    }
    uint32_t page_off = r32(ui + index_off + (uint64_t)lo * 12 + 4);
    uint32_t page_base = r32(ui + index_off + (uint64_t)lo * 12);
    if (getenv("OCERZ_EXCLOG"))
        fprintf(stderr, "ocerz: exc: index_off=%#x cnt=%u lo=%u page_off=%#x page_base=%#x target=%#x\n",
                index_off, index_cnt, lo, page_off, page_base, target);
    if (page_off == 0 || page_base > target)
        return 0;
    uint64_t page = ui + (uint64_t)page_off;
    uint32_t kind = r32(page);
    if (getenv("OCERZ_EXCLOG"))
        fprintf(stderr, "ocerz: exc: page=%#llx kind=%u\n", (unsigned long long)page, kind);
    uint64_t entry_off, enc_off = 0;
    uint32_t entry_cnt, enc_cnt = 0;
    if (kind == 2) {
        entry_off = page + r16(page + 4); entry_cnt = r16(page + 6);
    } else if (kind == 3) {
        entry_off = page + r16(page + 4); entry_cnt = r16(page + 6);
        enc_off = page + r16(page + 8); enc_cnt = r16(page + 10);
    } else {
        return 0;
    }
    uint32_t common_off = r32(ui + 4), common_cnt = r32(ui + 8);
    if (getenv("OCERZ_EXCLOG"))
        fprintf(stderr, "ocerz: exc: entry_off=%#llx entry_cnt=%u enc_off=%#llx enc_cnt=%u common_off=%#x common_cnt=%u\n",
                (unsigned long long)entry_off, entry_cnt, (unsigned long long)enc_off, enc_cnt, common_off, common_cnt);
    int found = 0;
    uint32_t f_off = 0, enc = 0;
    for (uint32_t j = 0; j < entry_cnt; j++) {
        uint32_t fo, e;
        if (kind == 2) {
            fo = r32(entry_off + (uint64_t)j * 8);
            e = r32(entry_off + (uint64_t)j * 8 + 4);
        } else {
            if (getenv("OCERZ_EXCLOG"))
                fprintf(stderr, "ocerz: exc: j=%u entry_off=%#llx\n", j, (unsigned long long)entry_off);
            uint32_t w = r32(entry_off + (uint64_t)j * 4);
            fo = page_base + (w & 0xffffffu);
            uint32_t ei = w >> 24;
            if (ei < common_cnt) e = r32(ui + common_off + (uint64_t)ei * 4);
            else if (ei - common_cnt < enc_cnt) e = r32(enc_off + (uint64_t)(ei - common_cnt) * 4);
            else e = 0;
        }
        if (fo <= target) { f_off = fo; enc = e; found = 1; }
        else break;
    }
    if (!found)
        return 0;
    out->start = g_img.base + f_off;
    out->enc = enc;
    out->end = g_img.base + target + 0x1000;
    out->lsda = 0;
    uint32_t lsda_start = r32(ui + index_off + (uint64_t)lo * 12 + 8);
    uint32_t lsda_end = r32(ui + index_off + (uint64_t)(lo + 1) * 12 + 8);
    if ((enc & 0x40000000u) && lsda_end > lsda_start) {
        for (uint32_t p = lsda_start; p + 8 <= lsda_end; p += 8) {
            if (r32(ui + p) == f_off) { out->lsda = g_img.base + r32(ui + p + 4); break; }
        }
    }
    return 1;
}

/* one compact step: regs = {rip, rsp, rbp, rbx, r12, r13, r14, r15} */
static int step_frame(const struct exc_cu *cu, uint64_t regs[8])
{
    uint32_t enc = cu->enc;
    uint32_t mode = enc & 0x0f000000u;
    /* which[] maps the compact register number to our index:
       0 none, 1 rbx, 2 r12, 3 r13, 4 r14, 5 r15, 6 rbp */
    static const int which[7] = { 0, 3, 4, 5, 6, 7, 2 };
    if (mode == 0x01000000u) {
        uint32_t off = (enc & 0x00ff0000u) >> 16;
        uint32_t loc = enc & 0x00007fffu;
        uint64_t saved = regs[2] - 8 * off;
        for (int i = 0; i < 5; i++) {
            uint32_t r = loc & 7;
            if (r >= 1 && r <= 6)
                regs[which[r]] = ocerz_ld(saved + (uint64_t)i * 8, 8);
            loc >>= 3;
        }
        uint64_t rbp = regs[2];
        regs[2] = ocerz_ld(rbp, 8);
        regs[0] = ocerz_ld(rbp + 8, 8);
        regs[1] = rbp + 16;
        return 1;
    }
    if (mode == 0x02000000u || mode == 0x03000000u) {
        uint32_t stack_size = (enc & 0x00ff0000u) >> 16;
        uint32_t adjust = (enc & 0x0000e000u) >> 13;
        uint32_t regcount = (enc & 0x00001c00u) >> 10;
        uint32_t perm = enc & 0x000003ffu;
        uint32_t stackSize = stack_size * 8;
        if (mode == 0x03000000u)
            stackSize = r32(cu->start + stack_size) + 8 * adjust;
        uint32_t permunreg[6] = {0};
        uint32_t p = perm;
        switch (regcount) {
        case 6: permunreg[0]=p/120; p%=120; permunreg[1]=p/24; p%=24; permunreg[2]=p/6; p%=6;
                permunreg[3]=p/2; p%=2; permunreg[4]=p; permunreg[5]=0; break;
        case 5: permunreg[0]=p/120; p%=120; permunreg[1]=p/24; p%=24; permunreg[2]=p/6; p%=6;
                permunreg[3]=p/2; p%=2; permunreg[4]=p; break;
        case 4: permunreg[0]=p/60; p%=60; permunreg[1]=p/12; p%=12; permunreg[2]=p/3; p%=3;
                permunreg[3]=p; break;
        case 3: permunreg[0]=p/20; p%=20; permunreg[1]=p/4; p%=4; permunreg[2]=p; break;
        case 2: permunreg[0]=p/5; p%=5; permunreg[1]=p; break;
        case 1: permunreg[0]=p; break;
        default: break;
        }
        int regsave[6] = {0};
        int used[7] = {0};
        for (uint32_t i = 0; i < regcount; i++) {
            uint32_t renum = 0;
            for (int u = 1; u < 7; u++) {
                if (!used[u]) {
                    if (renum == permunreg[i]) { regsave[i] = u; used[u] = 1; break; }
                    renum++;
                }
            }
        }
        uint64_t saved = regs[1] + stackSize - 8 - 8 * regcount;
        for (uint32_t i = 0; i < regcount; i++)
            if (regsave[i] >= 1 && regsave[i] <= 6)
                regs[which[regsave[i]]] = ocerz_ld(saved + (uint64_t)i * 8, 8);
        regs[0] = ocerz_ld(saved, 8);
        regs[1] = saved + 8;
        return 1;
    }
    return 0;   /* DWARF-only entry: not supported (the linker did not produce one) */
}

/* ---- LSDA ---------------------------------------------------------------- */

static int64_t rd_sleb(uint64_t *pg, uint64_t end)
{
    uint64_t a = *pg;
    int64_t r = 0; int s = 0; uint8_t b;
    do {
        if (a >= end) break;
        b = r8(a++);
        if (s < 64) r |= (int64_t)(uint64_t)(b & 0x7f) << s;
        s += 7;
    } while (b & 0x80);
    if (s < 64 && (b & 0x40)) r |= -(int64_t)1 << s;
    *pg = a;
    return r;
}
static uint64_t rd_uleb(uint64_t *pg, uint64_t end)
{
    uint64_t a = *pg, r = 0; int s = 0; uint8_t b;
    do {
        if (a >= end) break;
        b = r8(a++);
        if (s < 64) r |= (uint64_t)(b & 0x7f) << s;
        s += 7;
    } while (b & 0x80);
    *pg = a;
    return r;
}

/* DW_EH_PE encoded pointer at *pg: `at` is the address of the field (for
 * pcrel), returns the value and advances *pg. */
static uint64_t rd_ehptr(uint64_t *pg, uint64_t end, uint8_t enc)
{
    uint64_t at = *pg, v = 0;
    switch (enc & 0x0f) {
    case 0x00: case 0x04: v = ocerz_addr_readable(*pg) ? ocerz_ld(*pg, 8) : 0; *pg += 8; break;   /* absptr / udata8 */
    case 0x0c: v = ocerz_addr_readable(*pg) ? ocerz_ld(*pg, 8) : 0; *pg += 8; break;              /* sdata8 */
    case 0x03: case 0x0b: v = ocerz_addr_readable(*pg) ? ocerz_ld(*pg, 4) : 0; *pg += 4; break;   /* udata4 / sdata4 */
    case 0x02: case 0x0a: v = ocerz_addr_readable(*pg) ? (uint64_t)ocerz_ld(*pg, 2) : 0; *pg += 2; break; /* udata2 / sdata2 */
    case 0x01: v = rd_uleb(pg, end); break;
    case 0x09: v = (uint64_t)rd_sleb(pg, end); break;
    default: return 0;
    }
    if ((enc & 0x0f) == 0x0b || (enc & 0x0f) == 0x0a || (enc & 0x0f) == 0x0c) {
        /* signed: sign-extend from its width */
        if ((enc & 0x0f) == 0x0b) v = (uint64_t)(int64_t)(int32_t)(uint32_t)v;
        else if ((enc & 0x0f) == 0x0a) v = (uint64_t)(int64_t)(int16_t)(uint16_t)v;
    }
    /* libcxxabi's readEncodedPointer: a zero raw value means "no pointer" (a
       catch-all clause's type entry is 0) and is returned before the relative
       base and the indirection are applied. */
    if (v == 0)
        return 0;
    if ((enc & 0x70) == 0x10)        /* pcrel: from the field's own address */
        v = (uint64_t)((int64_t)at + (int64_t)v);
    if (enc & 0x80) {                 /* indirect: one guest word */
        uint64_t slot = v;
        v = (slot && ocerz_addr_readable(slot)) ? ocerz_ld(slot, 8) : 0;
    }
    return v;
}

static const char *tinfo_name(uint64_t ti)
{
    if (!ti || !ocerz_addr_readable(ti))
        return NULL;
    uint64_t n = ocerz_ld(ti + 8, 8);
    if (!n || !ocerz_addr_readable(n))
        return NULL;
    return (const char *)ocerz_g2h(n);
}

/* Does a catch clause with type_info `catch_ti` catch a thrown type `thrown_ti`? */
/* The base typeinfo of a __si_class_type_info, or 0 when `ti` is not one.  A
   typeinfo object starts with a vtable pointer; the guest's own typeinfo
   objects point at our registered vtable slot (or at a slot copied from it),
   so the first word is compared against the two addresses we registered.  A
   typeinfo the guest built from a dylib's vtable (a different address) falls
   back to the name comparison below. */
static uint64_t tinfo_base(uint64_t ti)
{
    if (!ti || !ocerz_addr_readable(ti))
        return 0;
    uint64_t vt = ocerz_ld(ti, 8);
    /* an object's vptr is the vtable's slot 2: the symbol address + 16 */
    int is_si = (vt == g_tv_si + 16) || (vt == g_tv_si);
    int is_class = (vt == g_tv_class + 16) || (vt == g_tv_class);
    if (getenv("OCERZ_EXCLOG"))
        fprintf(stderr, "ocerz: exc: tinfo %#llx vt=%#llx g_tv_si=%#llx g_tv_class=%#llx is_si=%d is_class=%d\n",
                (unsigned long long)ti, (unsigned long long)vt, (unsigned long long)g_tv_si,
                (unsigned long long)g_tv_class, is_si, is_class);
    if (!is_si)
        return 0;
    uint64_t base = ocerz_ld(ti + 16, 8);
    return (base && ocerz_addr_readable(base)) ? base : 0;
}

/* Does a catch clause with type_info `catch_ti` catch a thrown type `thrown_ti`?
   The same object, or the thrown class has `catch_ti` as a base: walk the
   __si_class_type_info base chain (one level per class in the Itanium ABI).
   The name comparison keeps the old behaviour for typeinfo objects whose
   vtable is not one of ours (built in a bundled dylib). */
static int catch_matches(uint64_t catch_ti, uint64_t thrown_ti)
{
    if (!catch_ti || !thrown_ti)
        return 0;
    if (catch_ti == thrown_ti)
        return 1;
    for (uint64_t t = thrown_ti, depth = 0; t && depth < 64; depth++) {
        if (t == catch_ti)
            return 1;
        uint64_t b = tinfo_base(t);
        if (!b)
            break;
        t = b;
    }
    const char *a = tinfo_name(catch_ti), *b = tinfo_name(thrown_ti);
    if (getenv("OCERZ_EXCLOG"))
        fprintf(stderr, "ocerz: exc: match catch_ti=%#llx(%s) vs thrown=%#llx(%s)\n",
                (unsigned long long)catch_ti, a ? a : "?", (unsigned long long)thrown_ti, b ? b : "?");
    return a && b && strcmp(a, b) == 0;
}

/* Scan the LSDA of one frame.  Returns 1 when a catch matches (*landing,
 * *selector set), 2 for a cleanup landing pad (*landing set, selector 0),
 * 0 for none.  `objc` makes every catch clause match (the ObjC runtime matches
 * by class, which this minimal path does not do). */
static int scan_lsda(uint64_t lsda, uint64_t func_start, uint32_t ip_off,
                     uint64_t thrown_ti, int phase, int objc, uint64_t *landing,
                     int64_t *selector)
{
    if (!lsda || !ocerz_addr_readable(lsda))
        return 0;
    uint64_t p = lsda;
    uint8_t lp_enc = r8(p++);
    uint64_t lp_start = func_start;
    if (lp_enc != 0xff)
        lp_start = rd_ehptr(&p, p + 16, lp_enc);
    uint8_t ttype_enc = r8(p++);
    uint64_t class_info = 0;
    if (ttype_enc != 0xff) {
        uint64_t off = rd_uleb(&p, p + 16);
        class_info = p + off;
    }
    uint8_t cs_enc = r8(p++);
    uint32_t cs_len = (uint32_t)rd_uleb(&p, p + 16);
    uint64_t cs_start = p;
    uint64_t cs_end = cs_start + cs_len;
    uint64_t action_table = cs_end;
    uint64_t q = cs_start;
    while (q < cs_end) {
        uint64_t start = rd_ehptr(&q, cs_end, cs_enc);
        uint64_t length = rd_ehptr(&q, cs_end, cs_enc);
        uint64_t lpad = rd_ehptr(&q, cs_end, cs_enc);
        uint64_t act = rd_uleb(&q, cs_end);
        if (!(start <= ip_off && ip_off < start + length))
            continue;
        if (!lpad)
            return 0;
        *landing = lp_start + lpad;
        if (act == 0) {
            *selector = 0;
            return phase == 1 ? 0 : 2;
        }
        uint64_t a = action_table + (act - 1);
        int has_cleanup = 0;
        for (int guard = 0; guard < 64; guard++) {
            uint64_t rec = a;
            int64_t tt = rd_sleb(&a, cs_end + 4096);
            if (tt > 0) {
                uint64_t ti = 0;
                if (class_info) {
                    unsigned size = 1;
                    switch (ttype_enc & 0x0f) {
                    case 0x00: case 0x04: case 0x0c: size = 8; break;
                    case 0x03: case 0x0b: size = 4; break;
                    case 0x02: case 0x0a: size = 2; break;
                    default: size = 1; break;
                    }
                    uint64_t tp = class_info - (uint64_t)tt * size;
                    ti = ocerz_addr_readable(tp) ? rd_ehptr(&tp, class_info, ttype_enc) : 0;
                }
                if (phase == 1 && (objc || ti == 0 || catch_matches(ti, thrown_ti))) {
                    *selector = tt;
                    return 1;
                }
            } else if (tt == 0) {
                has_cleanup = 1;
            }
            int64_t next = rd_sleb(&a, cs_end + 4096);
            if (next == 0)
                break;
            a = rec + next;
        }
        if (phase == 2 && has_cleanup) {
            *selector = 0;
            return 2;
        }
        return 0;
    }
    return 0;
}

/* ---- frames -------------------------------------------------------------- */

struct exc_frame {
    uint64_t rip, rsp, rbp, rbx, r12, r13, r14, r15;
};
static uint64_t g_regs[8];
static int g_phase;
static struct exc_frame g_cleanup;   /* where the last landed cleanup pad was */
static uint64_t g_cleanup_lsda;
static int g_cleanup_active;

#define R_IDX_RIP 0
#define R_IDX_RSP 1
#define R_IDX_RBP 2
#define R_IDX_RBX 3
#define R_IDX_R12 4
#define R_IDX_R13 5
#define R_IDX_R14 6
#define R_IDX_R15 7

static void regs_from_frame(const struct exc_frame *f, uint64_t r[8])
{
    r[0]=f->rip; r[1]=f->rsp; r[2]=f->rbp; r[3]=f->rbx;
    r[4]=f->r12; r[5]=f->r13; r[6]=f->r14; r[7]=f->r15;
}
static void frame_from_regs(const uint64_t r[8], struct exc_frame *f)
{
    f->rip=r[0]; f->rsp=r[1]; f->rbp=r[2]; f->rbx=r[3];
    f->r12=r[4]; f->r13=r[5]; f->r14=r[6]; f->r15=r[7];
}

/* Find the catching frame above `start`.  Fills catcher / selector / pad. */
static int find_catcher(const struct exc_frame *start, uint64_t thrown_ti, int objc,
                        struct exc_frame *catcher, int64_t *sel, uint64_t *pad, uint64_t *pad_lsda)
{
    struct exc_frame f = *start;
    for (int depth = 0; depth < 512; depth++) {
        struct exc_cu cu;
        if (!compact_lookup(f.rip - 1, &cu))
            return 0;
        if (cu.lsda) {
            uint32_t ip_off = (uint32_t)((f.rip - 1) - cu.start);
            uint64_t landing = 0;
            int64_t selector = 0;
            int r = scan_lsda(cu.lsda, cu.start, ip_off, thrown_ti, 1, objc, &landing, &selector);
            if (r == 1) {
                *catcher = f; *sel = selector; *pad = landing; *pad_lsda = cu.lsda;
                return 1;
            }
        }
        uint64_t r[8];
        regs_from_frame(&f, r);
        if (!step_frame(&cu, r))
            return 0;
        frame_from_regs(r, &f);
        if (!f.rip)
            return 0;
    }
    return 0;
}

static void enter_landing(OcerzCPU *cpu, const struct exc_frame *f, uint64_t pad,
                          uint64_t exception, int64_t selector)
{
    cpu->rip = pad;
    cpu->gpr[OCERZ_RSP] = f->rsp;
    cpu->gpr[OCERZ_RBP] = f->rbp;
    cpu->gpr[OCERZ_RBX] = f->rbx;
    cpu->gpr[OCERZ_R12] = f->r12;
    cpu->gpr[OCERZ_R13] = f->r13;
    cpu->gpr[OCERZ_R14] = f->r14;
    cpu->gpr[OCERZ_R15] = f->r15;
    cpu->gpr[OCERZ_RAX] = exception;
    cpu->gpr[OCERZ_RDX] = (uint64_t)selector;
}

/* The frame that called the throwing stub: the return address is on top of the
 * guest's stack (the stub was entered by `call`, the syscall did not pop it). */
static int frame_of_caller(OcerzCPU *cpu, struct exc_frame *f)
{
    uint64_t rsp = cpu->gpr[OCERZ_RSP];
    if (!ocerz_addr_readable(rsp))
        return 0;
    f->rip = ocerz_ld(rsp, 8);
    f->rsp = rsp + 8;
    f->rbp = cpu->gpr[OCERZ_RBP];
    f->rbx = cpu->gpr[OCERZ_RBX];
    f->r12 = cpu->gpr[OCERZ_R12];
    f->r13 = cpu->gpr[OCERZ_R13];
    f->r14 = cpu->gpr[OCERZ_R14];
    f->r15 = cpu->gpr[OCERZ_R15];
    return f->rip != 0;
}

/* Look for a catching frame above `start` and enter it, or report uncaught. */
/* ---- the two-phase unwind ------------------------------------------------
 *
 * Phase 1 (search): walk the frames from the throwing call site up to the
 * first frame whose LSDA has a catch clause that matches the thrown type.
 * That frame, its landing pad and its selector are remembered.
 *
 * Phase 2 (cleanup): walk again from the same starting frame; every frame
 * between the throw and the catcher that has a cleanup landing pad (its action
 * chain has a ttype 0 entry) is entered with selector 0: the pad runs its
 * destructors and calls _Unwind_Resume, which continues the walk from the
 * frame above the pad.  When the catcher is reached its landing pad is entered
 * with the selector and the exception pointer in rax.
 *
 * With no cleanup pads in between (the common case) phase 2 goes straight to
 * the catcher. */
struct exc_where {
    struct exc_frame f;
    uint64_t pad, lsda;
    int64_t sel;
};

static struct exc_frame g_catcher;      /* the catching frame (phase 1 result) */
static uint64_t g_catcher_pad;
static int64_t g_catcher_sel;
static int g_have_catcher;
static struct exc_frame g_resume_from;  /* frame to continue from after a cleanup pad */
static struct exc_slot *g_unwinding;

static int walk_frames(const struct exc_frame *start, uint64_t thrown_ti, int objc,
                       int phase, struct exc_where *out)
{
    struct exc_frame f = *start;
    for (int depth = 0; depth < 512; depth++) {
        struct exc_cu cu;
        if (!compact_lookup(f.rip - 1, &cu))
            return 0;
        if (cu.lsda) {
            uint32_t ip_off = (uint32_t)((f.rip - 1) - cu.start);
            uint64_t landing = 0;
            int64_t selector = 0;
            int r = scan_lsda(cu.lsda, cu.start, ip_off, thrown_ti, phase, objc,
                              &landing, &selector);
            if (r == 1 || (phase == 2 && r == 2)) {
                out->f = f;
                out->pad = landing;
                out->lsda = cu.lsda;
                out->sel = selector;
                return 1;
            }
        }
        uint64_t r[8];
        regs_from_frame(&f, r);
        if (!step_frame(&cu, r))
            return 0;
        frame_from_regs(r, &f);
        if (!f.rip)
            return 0;
    }
    return 0;
}

/* run phase 2 from `start`: enter the first cleanup pad below the catcher, or
 * the catcher itself when there is none left */
static int run_phase2(OcerzCPU *cpu, struct exc_slot *s, const struct exc_frame *start,
                      uint64_t exception)
{
    struct exc_frame f = *start;
    for (int depth = 0; depth < 512; depth++) {
        if (f.rip == g_catcher.rip && f.rsp == g_catcher.rsp) {
            /* the catcher: enter its landing pad */
            EXC_H(s->h)->handlerSwitchValue = (int)g_catcher_sel;
            if (!EXC_H(s->h)->adjustedPtr)
                EXC_H(s->h)->adjustedPtr = s->objc_obj ? s->objc_obj : s->obj;
            g_current = s;
            if (getenv("OCERZ_EXCLOG"))
                fprintf(stderr, "ocerz: exc: enter catcher rip=%#llx rsp=%#llx pad=%#llx sel=%lld\n",
                        (unsigned long long)f.rip, (unsigned long long)f.rsp,
                        (unsigned long long)g_catcher_pad, (long long)g_catcher_sel);
            enter_landing(cpu, &g_catcher, g_catcher_pad, exception, g_catcher_sel);
            g_have_catcher = 0;
            g_unwinding = NULL;
            return 0;
        }
        struct exc_cu cu;
        if (!compact_lookup(f.rip - 1, &cu))
            break;
        if (cu.lsda) {
            uint32_t ip_off = (uint32_t)((f.rip - 1) - cu.start);
            uint64_t landing = 0;
            int64_t selector = 0;
            uint64_t ti = EXC_H(s->h)->exceptionType ? (uint64_t)(uintptr_t)EXC_H(s->h)->exceptionType : 0;
            int r = scan_lsda(cu.lsda, cu.start, ip_off, ti, 2, s->is_objc, &landing, &selector);
            if (r == 2) {
                /* a cleanup landing pad: it will call _Unwind_Resume afterwards */
                uint64_t rr[8];
                regs_from_frame(&f, rr);
                if (!step_frame(&cu, rr))
                    break;
                frame_from_regs(rr, &g_resume_from);
                g_unwinding = s;
                if (getenv("OCERZ_EXCLOG"))
                    fprintf(stderr, "ocerz: exc: enter cleanup rip=%#llx rsp=%#llx pad=%#llx\n",
                            (unsigned long long)f.rip, (unsigned long long)f.rsp,
                            (unsigned long long)landing);
                enter_landing(cpu, &f, landing, exception, 0);
                return 0;
            }
        }
        uint64_t r[8];
        regs_from_frame(&f, r);
        if (!step_frame(&cu, r))
            break;
        frame_from_regs(r, &f);
        if (!f.rip)
            break;
    }
    fprintf(stderr, "ocerz: exc: unwind lost the connection to its catcher\n");
    return -1;
}

static int unwind_and_enter(OcerzCPU *cpu, struct exc_slot *s, const struct exc_frame *start,
                            uint64_t exception)
{
    struct OcerzVM *vm = cpu->vm ? cpu->vm : ocerz_vm_process();
    if (!image_ready(vm)) {
        fprintf(stderr, "ocerz: exc: no __unwind_info in %s\n", vm ? vm->image.path : "?");
        return -1;
    }
    uint64_t ti = EXC_H(s->h)->exceptionType ? (uint64_t)(uintptr_t)EXC_H(s->h)->exceptionType : 0;
    struct exc_where w;
    memset(&w, 0, sizeof w);
    if (!walk_frames(start, ti, s->is_objc, 1, &w)) {
        if (s->is_objc)
            fprintf(stderr, "ocerz: exc: uncaught Objective-C exception %p at rip=%#llx\n",
                    s->objc_obj, (unsigned long long)start->rip);
        else if (!ti) {
            fprintf(stderr, "ocerz: exc: uncaught foreign exception at rip=%#llx\n",
                    (unsigned long long)start->rip);
        } else {
            const char *n = tinfo_name(ti);
            fprintf(stderr, "ocerz: exc: uncaught C++ exception %s at rip=%#llx\n",
                    n ? n : "?", (unsigned long long)start->rip);
        }
        return -1;
    }
    g_catcher = w.f;
    g_catcher_pad = w.pad;
    g_catcher_sel = w.sel;
    g_have_catcher = 1;
    g_unwinding = s;
    EXC_H(s->h)->languageSpecificData = (const uint8_t *)(uintptr_t)w.lsda;
    EXC_H(s->h)->adjustedPtr = s->objc_obj ? s->objc_obj : s->obj;
    EXC_H(s->h)->handlerSwitchValue = (int)w.sel;
    if (getenv("OCERZ_EXCLOG"))
        fprintf(stderr, "ocerz: exc: catcher found: rip=%#llx rsp=%#llx pad=%#llx sel=%lld lsda=%#llx\n",
                (unsigned long long)w.f.rip, (unsigned long long)w.f.rsp,
                (unsigned long long)w.pad, (long long)w.sel, (unsigned long long)w.lsda);
    return run_phase2(cpu, s, start, exception);
}

/* ---- bridge entry points ------------------------------------------------- */

void *ocerz_android_cxa_allocate_exception(uint64_t size)
{
    struct exc_slot *s = NULL;
    for (int i = 0; i < g_slots_n; i++)
        if (!g_slots[i].live) { s = &g_slots[i]; break; }
    if (!s && g_slots_n < EXC_MAX)
        s = &g_slots[g_slots_n++];
    if (!s)
        return NULL;
    uint64_t total = EXC_HDR_SIZE + (size < 16 ? 16 : size);
    uint64_t base = ocerz_map_anywhere(total, PROT_READ | PROT_WRITE);
    if (!base)
        return NULL;
    memset(s, 0, sizeof *s);
    s->h = (struct exc_header *)(uintptr_t)base;
    s->obj = (void *)(uintptr_t)(base + EXC_HDR_SIZE);
    s->live = 1;
    memset(EXC_H(s->h), 0, EXC_HDR_SIZE);
    return s->obj;
}

void ocerz_android_cxa_free_exception(void *obj)
{
    struct exc_slot *s = slot_of_obj(obj);
    if (!s) return;
    s->live = 0;
    if (g_current == s) g_current = NULL;
}

int ocerz_android_cxa_throw(OcerzCPU *cpu, void *thrown, void *tinfo)
{
    struct exc_slot *s = slot_of_obj(thrown);
    if (!s) {
        /* the guest threw an object not allocated by us: make a copy slot */
        void *obj = ocerz_android_cxa_allocate_exception(16);
        if (!obj) return -1;
        s = slot_of_obj(obj);
        s->obj = thrown;
        EXC_H(s->h)->adjustedPtr = thrown;
    }
    EXC_H(s->h)->exceptionType = tinfo;
    EXC_H(s->h)->unwindHeader.exception_class = EXC_CLASS_CXX;
    EXC_H(s->h)->unwindHeader.exception_cleanup = NULL;
    s->selector = -1;
    s->is_objc = 0;
    g_last = s;
    struct exc_frame start;
    if (!frame_of_caller(cpu, &start))
        return -1;
    if (getenv("OCERZ_EXCLOG"))
        fprintf(stderr, "ocerz: exc: throw obj=%p tinfo=%p caller rip=%#llx rsp=%#llx rbp=%#llx image=%#llx ui=%#llx\n",
                thrown, tinfo, (unsigned long long)start.rip, (unsigned long long)start.rsp,
                (unsigned long long)start.rbp, (unsigned long long)g_img.base, (unsigned long long)g_img.ui);
    return unwind_and_enter(cpu, s, &start, (uint64_t)(uintptr_t)thrown);
}

int ocerz_android_unwind_resume(OcerzCPU *cpu, void *exception)
{
    struct exc_slot *s = g_unwinding ? g_unwinding : (g_current ? g_current : g_last);
    if (!s || !g_have_catcher)
        return -1;
    if (getenv("OCERZ_EXCLOG"))
        fprintf(stderr, "ocerz: exc: _Unwind_Resume from rip=%#llx (resume frame rip=%#llx rsp=%#llx)\n",
                (unsigned long long)cpu->rip, (unsigned long long)g_resume_from.rip,
                (unsigned long long)g_resume_from.rsp);
    return run_phase2(cpu, s, &g_resume_from, (uint64_t)(uintptr_t)exception);
}

void *ocerz_android_cxa_begin_catch(void *exception)
{
    struct exc_slot *s = NULL;
    if (g_current && (g_current->obj == exception))
        s = g_current;
    if (s) {
        EXC_H(s->h)->handlerCount++;
        return EXC_H(s->h)->adjustedPtr ? EXC_H(s->h)->adjustedPtr : exception;
    }
    return exception;
}

void ocerz_android_cxa_end_catch(void)
{
    if (g_current) {
        if (--EXC_H(g_current->h)->handlerCount <= 0) g_current = NULL;
    }
}

int ocerz_android_cxa_rethrow(OcerzCPU *cpu)
{
    struct exc_slot *s = g_current ? g_current : g_last;
    if (!s)
        return -1;
    struct exc_frame start;
    if (!frame_of_caller(cpu, &start))
        return -1;
    /* the rethrow starts above the catch's landing pad, so the search begins at
       the caller of __cxa_rethrow (the frame that called it) */
    return unwind_and_enter(cpu, s, &start, (uint64_t)(uintptr_t)s->obj);
}

/* _Unwind_RaiseException(exception): an exception raised outside __cxa_throw --
   a foreign exception (its class is not C++'s).  Only catch(...) and cleanup
   landing pads see it: exceptionType stays NULL so no typed catch matches (the
   LSDA scan's `ti == 0` arm is the catch-all).  Returns 0 when a handler was
   entered (the landing pad is on cpu->rip), -1 when no frame catches it (the
   caller then gets _URC_END_OF_STACK, as libgcc says). */
int ocerz_android_foreign_raise(OcerzCPU *cpu, void *ex)
{
    if (!ex || !ocerz_addr_readable((uint64_t)(uintptr_t)ex + 32))
        return -1;
    uint64_t cls = ocerz_ld((uint64_t)(uintptr_t)ex, 8);
    void *obj = ocerz_android_cxa_allocate_exception(16);
    if (!obj)
        return -1;
    struct exc_slot *s = slot_of_obj(obj);
    s->obj = ex;                 /* what the landing pad gets as the exception */
    s->is_objc = 0;
    EXC_H(s->h)->exceptionType = NULL;     /* foreign: no typed catch matches */
    EXC_H(s->h)->adjustedPtr = ex;
    EXC_H(s->h)->unwindHeader.exception_class = cls;
    s->selector = -1;
    g_last = s;
    struct exc_frame start;
    if (!frame_of_caller(cpu, &start))
        return -1;
    return unwind_and_enter(cpu, s, &start, (uint64_t)(uintptr_t)ex);
}

/* ---- Objective-C --------------------------------------------------------- */

int ocerz_android_objc_exception_throw(OcerzCPU *cpu, void *obj)
{
    /* a minimal path: the thrown object is the ObjC id; the header is a C++
       exception header with is_objc set so every @catch clause matches (the
       real ObjC personality would compare classes through the runtime). */
    void *ex = ocerz_android_cxa_allocate_exception(16);
    if (!ex)
        return -1;
    struct exc_slot *s = slot_of_obj(ex);
    s->is_objc = 1;
    s->objc_obj = obj;
    EXC_H(s->h)->exceptionType = NULL;
    EXC_H(s->h)->adjustedPtr = obj;
    EXC_H(s->h)->unwindHeader.exception_class = EXC_CLASS_CXX;
    g_last = s;
    struct exc_frame start;
    if (!frame_of_caller(cpu, &start))
        return -1;
    return unwind_and_enter(cpu, s, &start, (uint64_t)(uintptr_t)obj);
}

void *ocerz_android_objc_begin_catch(void *ex)
{
    /* the landing pad gets the id we passed in rax for an Objective-C throw */
    struct exc_slot *s = NULL;
    for (int i = 0; i < g_slots_n; i++)
        if (g_slots[i].live && g_slots[i].is_objc && g_slots[i].objc_obj == ex) {
            s = &g_slots[i];
            break;
        }
    if (!s)
        s = slot_of_hdr(ex);
    if (s) {
        g_current = s;
        EXC_H(s->h)->handlerCount++;
        return s->objc_obj;
    }
    return ex;
}

void ocerz_android_objc_end_catch(void)
{
    if (g_current) {
        if (--EXC_H(g_current->h)->handlerCount <= 0) g_current = NULL;
    }
}


/* The dispatcher: reads the guest's argument registers (x86_64 SysV: rdi, rsi,
   rdx, rcx, r8) and calls the implementation.  The bridge came in through a
   syscall (class 3); cpu->rip is the instruction after the guest's `call` to
   the stub, so the return address is on top of the guest stack. */
static int android_exc_dispatch(int kind, OcerzCPU *cpu)
{
    uint64_t a = cpu->gpr[OCERZ_RDI], b = cpu->gpr[OCERZ_RSI], c = cpu->gpr[OCERZ_RDX];
    switch (kind) {
    case ANDROID_EXC_CXA_ALLOC: {
        void *o = ocerz_android_cxa_allocate_exception(a);
        cpu->gpr[OCERZ_RAX] = (uint64_t)(uintptr_t)o;
        return OCERZ_STEP_OK;
    }
    case ANDROID_EXC_CXA_FREE:
        ocerz_android_cxa_free_exception((void *)(uintptr_t)a);
        return OCERZ_STEP_OK;
    case ANDROID_EXC_CXA_THROW: {
        int rc = ocerz_android_cxa_throw(cpu, (void *)(uintptr_t)a, (void *)(uintptr_t)b);
        if (rc < 0) return OCERZ_STEP_FATAL;
        return OCERZ_STEP_REDIRECT;
    }
    case ANDROID_EXC_BEGIN_CATCH: {
        void *p = ocerz_android_cxa_begin_catch((void *)(uintptr_t)a);
        cpu->gpr[OCERZ_RAX] = (uint64_t)(uintptr_t)p;
        return OCERZ_STEP_OK;
    }
    case ANDROID_EXC_END_CATCH:
        ocerz_android_cxa_end_catch();
        return OCERZ_STEP_OK;
    case ANDROID_EXC_UNWIND_RESUME: {
        int rc = ocerz_android_unwind_resume(cpu, (void *)(uintptr_t)a);
        if (rc < 0) return OCERZ_STEP_FATAL;
        return OCERZ_STEP_REDIRECT;
    }
    case ANDROID_EXC_CXA_RETHROW: {
        int rc = ocerz_android_cxa_rethrow(cpu);
        if (rc < 0) return OCERZ_STEP_FATAL;
        return OCERZ_STEP_REDIRECT;
    }
    case ANDROID_EXC_OBJC_THROW: {
        int rc = ocerz_android_objc_exception_throw(cpu, (void *)(uintptr_t)a);
        if (rc < 0) return OCERZ_STEP_FATAL;
        return OCERZ_STEP_REDIRECT;
    }
    case ANDROID_EXC_OBJC_BEGIN: {
        void *p = ocerz_android_objc_begin_catch((void *)(uintptr_t)a);
        cpu->gpr[OCERZ_RAX] = (uint64_t)(uintptr_t)p;
        return OCERZ_STEP_OK;
    }
    case ANDROID_EXC_OBJC_END:
        ocerz_android_objc_end_catch();
        return OCERZ_STEP_OK;
    case ANDROID_EXC_PERSONALITY:
        cpu->gpr[OCERZ_RAX] = 8;   /* _URC_CONTINUE_UNWIND */
        return OCERZ_STEP_OK;
    case ANDROID_EXC_UNEXPECTED: {
        /* __cxa_call_unexpected: the exception thrown out of a function with a
           throw() spec.  C++ semantics: call the unexpected handler then
           rethrow; a libc++abi image imports it only for that path.  Rethrow
           the current exception (into handlers above) so a catch(...) still
           sees it; with no active exception it is a terminate. */
        int rc = ocerz_android_cxa_rethrow(cpu);
        if (rc < 0)
            return OCERZ_STEP_FATAL;
        return OCERZ_STEP_REDIRECT;
    }
    case ANDROID_EXC_TERMINATE:
        if (getenv("OCERZ_EXCLOG"))
            fprintf(stderr, "ocerz: exc: std::terminate called from rip=%#llx\n",
                    (unsigned long long)cpu->rip);
        if (g_terminate_handler) {
            /* the guest installed a handler with std::set_terminate: run it,
               as libc++abi does, then the process ends (a handler that returns
               is followed by abort).  If the handler exits the process itself,
               honour that exit code. */
            struct OcerzVM *vm = cpu->vm ? cpu->vm : ocerz_vm_process();
            if (vm) {
                ocerz_vm_call(vm, g_terminate_handler, NULL, 0, cpu->gpr[OCERZ_RSP]);
                if (vm->exited)
                    return OCERZ_STEP_EXIT;
            }
        }
        return OCERZ_STEP_FATAL;
    case ANDROID_EXC_SET_TERM: {
        /* std::set_terminate(handler) returns the previous handler */
        uint64_t prev = g_terminate_handler;
        g_terminate_handler = a;
        cpu->gpr[OCERZ_RAX] = prev;
        return OCERZ_STEP_OK;
    }
    case ANDROID_EXC_RAISE: {
        /* _Unwind_RaiseException: foreign exceptions only; no catcher ->
           _URC_END_OF_STACK (5) comes back to the caller */
        int rc = ocerz_android_foreign_raise(cpu, (void *)(uintptr_t)a);
        if (rc < 0) {
            cpu->gpr[OCERZ_RAX] = 5;
            return OCERZ_STEP_OK;
        }
        return OCERZ_STEP_REDIRECT;
    }
    default:
        return OCERZ_EUNSUP;
    }
}

/* Called from ocerz_android_exc_register at the start of every run: the
   exception image cache and the slot ring belong to one ocerz_android_run. */
static void exc_reset_state(void)
{
    g_img.ready = 0;
    g_img.ui = 0;
    g_img.ui_size = 0;
    g_img.base = 0;
    g_slots_n = 0;
    g_current = NULL;
    g_last = NULL;
    g_have_catcher = 0;
    g_unwinding = NULL;
    g_terminate_handler = 0;
}
