/*
 * Host functions for the guest, and guest functions for the host (see include/ocerz/mlr.h).
 *
 * The guest calls a host function by its address. The table below says what is at an address: the signature that turns
 * the x86-64 call into an arm64 one, or a routine that wants the guest's registers as they are (variadic functions,
 * message sends, longjmp). src/jit.c makes the call in place where the signature needs registers only and comes here
 * (ocerz_host_call) for the rest.
 */
#define _GNU_SOURCE
#include "ocerz/mlr_heap.h"
#include "ocerz/types.h"
#include "ocerz/abi.h"
#include "ocerz/cpu.h"
#include "ocerz/flags.h"
#include "ocerz/interp.h"
#include "ocerz/jit.h"
#include "ocerz/mem.h"
#include "ocerz/mlr.h"
#include "ocerz/mode.h"
#include "ocerz/tcache.h"
#include "ocerz/vm.h"
#include "ocerz/x87.h"

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <asm/hwcap.h>

/* Machlator always runs the guest beside its own native code */
int ocerz_mode = OCERZ_MODE_NATIVE;

/* ---- the log ------------------------------------------------------------------------------------------------------- */

void (*ocerz_mlr_log)(const char *line);

void ocerz_mlr_logf(const char *fmt, ...)
{
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (ocerz_mlr_log)
        ocerz_mlr_log(line);
}

/* What the translator prints to stderr, line by line into the runtime's log. */
static int log_write(void *cookie, const char *data, int n)
{
    (void)cookie;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static char line[1024];
    static size_t at;
    ocerz_lock(&lock);
    for (int i = 0; i < n; i++) {
        if (data[i] != '\n' && at < sizeof line - 1) {
            line[at++] = data[i];
            continue;
        }
        line[at] = '\0';
        if (at && ocerz_mlr_log)
            ocerz_mlr_log(line);
        at = 0;
        if (data[i] != '\n')
            line[at++] = data[i];
    }
    ocerz_unlock(&lock);
    return n;
}

/* ---- what is at an address ----------------------------------------------------------------------------------------- */

#define HF_BITS 17
#define HF_SIZE (1u << HF_BITS)

static OcerzHostFn *_Atomic g_hf[HF_SIZE];
static unsigned g_hf_n;
static pthread_mutex_t g_hf_lock = PTHREAD_MUTEX_INITIALIZER;

static unsigned hf_slot(uint64_t a)
{
    return (unsigned)((a * 0x9e3779b97f4a7c15ull) >> (64 - HF_BITS));
}

OcerzHostFn *ocerz_host_find(uint64_t fn)
{
    for (unsigned i = hf_slot(fn);; i = (i + 1) & (HF_SIZE - 1)) {
        OcerzHostFn *e = atomic_load_explicit(&g_hf[i], memory_order_acquire);
        if (!e || (uint64_t)(uintptr_t)e->fn == fn)
            return e;
    }
}

OcerzHostFn *ocerz_host_add(const void *fn, const char *notation, const char *name, OcerzHostSpecial special,
                            uint32_t flags)
{
    static OcerzHostFn *pool;
    static unsigned pool_left;
    if (!fn)
        return NULL;
    ocerz_lock(&g_hf_lock);
    unsigned i = hf_slot((uint64_t)(uintptr_t)fn);
    OcerzHostFn *e;
    while ((e = atomic_load_explicit(&g_hf[i], memory_order_relaxed)) && e->fn != fn)
        i = (i + 1) & (HF_SIZE - 1);
    if (e) {
        if (notation && !e->notation)
            e->notation = notation;
        if (name && !e->name)
            e->name = name;
        if (special)
            e->special = special;
        e->flags |= flags;
    } else if (g_hf_n < HF_SIZE / 4 * 3) {
        if (!pool_left && (pool = calloc(512, sizeof *pool)))
            pool_left = 512;
        if (pool_left) {
            pool_left--;
            e = pool++;
            e->fn = fn;
            e->notation = notation;
            e->name = name;
            e->special = special;
            e->flags = flags;
            g_hf_n++;
            atomic_store_explicit(&g_hf[i], e, memory_order_release);
        }
    }
    ocerz_unlock(&g_hf_lock);
    return e;
}

static const char *host_name(uint64_t fn, char *buf, size_t n)
{
    OcerzHostFn *e = ocerz_host_find(fn);
    if (e && e->name)
        return e->name;
    Dl_info di;
    if (dladdr((void *)(uintptr_t)fn, &di) && di.dli_fname) {
        const char *leaf = strrchr(di.dli_fname, '/');
        snprintf(buf, n, "%s+0x%llx %s", leaf ? leaf + 1 : di.dli_fname,
                 (unsigned long long)(fn - (uint64_t)(uintptr_t)di.dli_fbase), di.dli_sname ? di.dli_sname : "");
        return buf;
    }
    snprintf(buf, n, "0x%llx", (unsigned long long)fn);
    return buf;
}

/* the arm64 address of one of the program's own functions, called by the program */
static int host_back_home(OcerzCPU *cpu, const OcerzHostFn *hf)
{
    cpu->rip = ocerz_callable_guest(hf->fn);
    return OCERZ_HOST_GO;
}

OcerzHostFn *ocerz_host_get(uint64_t fn)
{
    OcerzHostFn *e = ocerz_host_find(fn);
    if (e || !ocerz_host_code(fn))
        return e;
    if (ocerz_callable_guest((const void *)(uintptr_t)fn))
        return ocerz_host_add((const void *)(uintptr_t)fn, NULL, NULL, host_back_home, 0);
    char buf[192];
    ocerz_mlr_logf("no signature for the function %s", host_name(fn, buf, sizeof buf));
    return ocerz_host_add((const void *)(uintptr_t)fn, OCERZ_ABI_ANY, NULL, NULL, 0);
}

/* ---- parsed signatures, one for each notation ----------------------------------------------------------------------- */

typedef struct SigNode {
    struct SigNode *next;
    const char *notation;
    OcerzAbiSig sig;
} SigNode;

static SigNode *_Atomic g_sigs[1024];
static pthread_mutex_t g_sigs_lock = PTHREAD_MUTEX_INITIALIZER;

const OcerzAbiSig *ocerz_sig_of(const char *notation)
{
    unsigned h = 2166136261u;
    for (const char *s = notation; *s; s++)
        h = (h ^ (unsigned char)*s) * 16777619u;
    h = (h ^ (h >> 10)) & 1023;
    for (SigNode *n = atomic_load_explicit(&g_sigs[h], memory_order_acquire); n; n = n->next)
        if (strcmp(n->notation, notation) == 0)
            return &n->sig;
    SigNode *made = calloc(1, sizeof *made);
    if (!made)
        return NULL;
    if (ocerz_abi_parse(notation, &made->sig) != OCERZ_OK) {
        free(made);
        return NULL;
    }
    /* a block goes over as it is: whoever calls one asks for a callable address of its function */
    for (int i = 0; i < made->sig.nargs; i++)
        if (made->sig.arg[i] == 'k')
            made->sig.arg[i] = 'p';
    if (made->sig.ret == 'k')
        made->sig.ret = 'p';
    made->notation = strdup(notation);
    ocerz_lock(&g_sigs_lock);
    made->next = atomic_load_explicit(&g_sigs[h], memory_order_relaxed);
    atomic_store_explicit(&g_sigs[h], made, memory_order_release);
    ocerz_unlock(&g_sigs_lock);
    return &made->sig;
}

static const OcerzAbiSig *host_sig(OcerzHostFn *hf)
{
    const OcerzAbiSig *s = (const OcerzAbiSig *)__atomic_load_n(&hf->sig, __ATOMIC_ACQUIRE);
    if (s)
        return s;
    s = hf->notation ? ocerz_sig_of(hf->notation) : NULL;
    if (!s) {
        char buf[192];
        ocerz_mlr_logf("the function %s has %s signature%s%s",
                       host_name((uint64_t)(uintptr_t)hf->fn, buf, sizeof buf), hf->notation ? "an unusable" : "no",
                       hf->notation ? " " : "", hf->notation ? hf->notation : "");
        s = ocerz_sig_of(OCERZ_ABI_ANY);
    }
    __atomic_store_n(&hf->sig, s, __ATOMIC_RELEASE);
    return s;
}

/* ---- the call itself ------------------------------------------------------------------------------------------------ */

/* The guest's registers are in cpu, rsp at the return address, which stays there: the block's own ret takes it. */
int ocerz_host_call(struct OcerzVM *vm, OcerzCPU *cpu, OcerzHostFn *hf)
{
    (void)vm;
    hf->calls++;
    if (hf->special)
        return hf->special(cpu, hf);
    const OcerzAbiSig *sig = host_sig(hf);
    if (ocerz_abi_perform(sig, hf->fn, cpu) != OCERZ_STEP_OK) {
        char buf[192];
        ocerz_mlr_logf("the call of %s (%s) could not be made", host_name((uint64_t)(uintptr_t)hf->fn, buf, sizeof buf),
                       hf->notation ? hf->notation : "?");
        abort();
    }
    return OCERZ_HOST_RETURN;
}

/* The same for the interpreter: rip is at the function, and the return is made here. */
int ocerz_host_call_framed(struct OcerzVM *vm, OcerzCPU *cpu, OcerzHostFn *hf);   /* src/mlr_vm.c */

int ocerz_host_step(struct OcerzVM *vm, OcerzCPU *cpu)
{
    OcerzHostFn *hf = ocerz_host_get(cpu->rip);
    if (!hf) {
        const uint64_t at = cpu->rip;
        if (ocerz_signal_deliver(cpu, SIGSEGV, at, 1, 0x14))
            return OCERZ_STEP_OK;
        ocerz_mlr_logf("the program went to 0x%llx, where no code is; the return address on its stack is 0x%llx",
                       (unsigned long long)at,
                       (unsigned long long)(ocerz_addr_readable(cpu->gpr[OCERZ_RSP]) ? ocerz_ld(cpu->gpr[OCERZ_RSP], 8)
                                                                                    : 0));
        return OCERZ_STEP_FATAL;
    }
    if (ocerz_host_call_framed(vm, cpu, hf) == OCERZ_HOST_RETURN) {
        cpu->rip = ocerz_ld(cpu->gpr[OCERZ_RSP], 8);
        cpu->gpr[OCERZ_RSP] += 8;
    }
    return OCERZ_STEP_OK;
}

/* ---- functions with a variable argument list ------------------------------------------------------------------------ */

/*
 * Machlator's own functions follow the arm64 Mac here: the named arguments go into registers and every other one into
 * an eight-byte slot on the stack, and a va_list is the address of such slots. The guest puts them all where ordinary
 * arguments go, and its va_list is the x86-64 structure. So the slots are built here, and what tells an integer from a
 * floating point number is the format, or the function itself.
 */
typedef struct VaSource {
    const OcerzCPU *cpu;   /* the guest's own registers and stack, or: */
    OcerzAbiVaList at;
    uint64_t list;         /* the address of its va_list */
} VaSource;

static uint64_t va_word(VaSource *s, char cls)
{
    if (!s->list) {
        uint64_t v = 0;
        ocerz_abi_va_arg(&s->at, s->cpu, cls, &v);
        return v;
    }
    /* { gp_offset, fp_offset, overflow_arg_area, reg_save_area } */
    uint32_t gp = (uint32_t)ocerz_ld(s->list, 4), fp = (uint32_t)ocerz_ld(s->list + 4, 4);
    uint64_t over = ocerz_ld(s->list + 8, 8), regs = ocerz_ld(s->list + 16, 8), at;
    if (cls == 'D') {
        at = (over + 15) & ~15ull;
        ocerz_st(s->list + 8, 8, at + 16);
        const double d = ocerz_f80_double(ocerz_ld(at, 8), (uint16_t)ocerz_ld(at + 8, 2));
        uint64_t v;
        memcpy(&v, &d, 8);
        return v;
    }
    if (cls == 'd' && fp < 176) {
        at = regs + fp;
        ocerz_st(s->list + 4, 4, fp + 16);
    } else if (cls != 'd' && gp < 48) {
        at = regs + gp;
        ocerz_st(s->list, 4, gp + 8);
    } else {
        at = over;
        ocerz_st(s->list + 8, 8, over + 8);
    }
    return ocerz_ld(at, 8);
}

#define VA_SLOTS 128

/* The classes of the arguments a format names, in the order they are taken: "%2$s" needs them all first. */
static int format_classes(const char *f, int scan, char cls[VA_SLOTS])
{
    int n = 0, most = 0;
    memset(cls, 0, VA_SLOTS);
    for (; *f; f++) {
        if (*f != '%')
            continue;
        if (*++f == '%')
            continue;
        if (!*f)
            break;
        int place = 0;
        const char *p = f;
        while (*p >= '0' && *p <= '9')
            place = place * 10 + (*p++ - '0');
        if (*p == '$' && place > 0)
            f = p + 1;
        else
            place = 0;
        int skip = 0;
        char size = 0;
        /* Flags, width, precision and length come in any order, as macOS and Android read them ("%18#llx"). */
        for (; *f && strchr("-+ #'.*0123456789hlqjztL", *f); f++) {
            if (*f == '*') {
                if (scan) {
                    skip = 1;
                } else {
                    int star = 0;
                    p = f + 1;
                    while (*p >= '0' && *p <= '9')
                        star = star * 10 + (*p++ - '0');
                    if (*p == '$' && star > 0) {
                        f = p;
                        if (star <= VA_SLOTS) cls[star - 1] = 'i', most = star > most ? star : most;
                    } else if (n < VA_SLOTS) {
                        cls[n++] = 'i';
                    }
                }
            } else if (strchr("hlqjztL", *f)) {
                size = *f == 'h' ? size : *f == 'L' ? 'L' : 'l';
            }
        }
        char c;
        switch (*f) {
        case 'a': case 'A': case 'e': case 'E': case 'f': case 'F': case 'g': case 'G':
            c = size == 'L' ? 'D' : 'd';
            break;
        case 'd': case 'i': case 'o': case 'u': case 'x': case 'X': case 'c': case 'D': case 'U': case 'O':
            c = size || *f == 'D' || *f == 'U' || *f == 'O' ? 'L' : *f == 'd' || *f == 'i' ? 'i' : 'u';
            break;
        case '[':   /* scanf's set */
            f++;
            if (*f == '^') f++;
            if (*f == ']') f++;
            while (*f && *f != ']')
                f++;
            c = 'p';
            break;
        case 'm':
            c = 0;
            break;
        default:   /* s S p n @ C */
            c = *f == 'C' ? 'u' : 'p';
            break;
        }
        if (!*f)
            break;
        if (skip || !c)
            continue;
        if (scan)
            c = 'p';
        if (place) {
            if (place <= VA_SLOTS) cls[place - 1] = c, most = place > most ? place : most;
        } else if (n < VA_SLOTS) {
            cls[n++] = c;
        }
    }
    if (n < most)
        n = most;
    for (int i = 0; i < n; i++)
        if (!cls[i])
            cls[i] = 'L';
    return n;
}

/* The same for a Java method's signature: "(ILjava/lang/String;[FD)V" takes an integer, two objects and a double. */
static int java_classes(const char *sig, char cls[VA_SLOTS])
{
    int n = 0;
    const char *p = sig ? strchr(sig, '(') : NULL;
    if (!p)
        return 0;
    for (p++; *p && *p != ')' && n < VA_SLOTS; n++) {
        cls[n] = *p == 'F' || *p == 'D' ? 'd' : 'L';
        while (*p == '[')
            p++;
        if (*p == 'L')
            while (*p && *p != ';')
                p++;
        if (*p)
            p++;
    }
    return n;
}

const char *(*ocerz_format_of_object)(uint64_t object, char *buf, size_t n);

static int fill_slots(VaSource *src, const OcerzHostFn *hf, uint64_t format, uint64_t *slots, int max)
{
    char cls[VA_SLOTS];
    int n = 0;
    switch (hf->va) {
    case OCERZ_VA_PRINTF:
    case OCERZ_VA_SCANF:
        n = format ? format_classes((const char *)(uintptr_t)format, hf->va == OCERZ_VA_SCANF, cls) : 0;
        break;
    case OCERZ_VA_WPRINTF: {
        /* only the conversions matter, and they are ASCII */
        char narrow[2048];
        const uint32_t *w = (const uint32_t *)(uintptr_t)format;
        size_t k = 0;
        for (; w && w[k] && k < sizeof narrow - 1; k++)
            narrow[k] = w[k] < 0x80 ? (char)w[k] : '?';
        narrow[k] = '\0';
        n = format_classes(narrow, 0, cls);
        break;
    }
    case OCERZ_VA_OBJECT_FORMAT: {
        char text[4096];
        const char *f = format && ocerz_format_of_object ? ocerz_format_of_object(format, text, sizeof text) : NULL;
        n = f ? format_classes(f, 0, cls) : 0;
        break;
    }
    case OCERZ_VA_JAVA_SIGNATURE:
        n = format ? java_classes((const char *)(uintptr_t)ocerz_ld(format + 8, 8), cls) : 0;
        break;
    case OCERZ_VA_NIL_ENDED:
        for (n = 0; n < max;) {
            slots[n] = va_word(src, 'L');
            if (!slots[n++])
                break;
        }
        return n;
    default:   /* a fixed number of integers that may or may not be there */
        for (n = 0; n < 16 && n < max; n++)
            slots[n] = va_word(src, 'L');
        return n;
    }
    if (n > max)
        n = max;
    for (int i = 0; i < n; i++)
        slots[i] = va_word(src, cls[i]);
    return n;
}

/* f(named..., ...): hf->notation lists the named arguments, the last of which is the format where there is one */
int ocerz_host_variadic(OcerzCPU *cpu, const OcerzHostFn *hf)
{
    const OcerzAbiSig *sig = host_sig((OcerzHostFn *)hf);
    OcerzAbiCall call;
    if (ocerz_abi_read_guest(sig, cpu, &call) != OCERZ_OK)
        abort();
    VaSource src = { .cpu = cpu };
    ocerz_abi_va_start(sig, cpu, &src.at);
    const uint64_t format = hf->va_format < call.nx ? call.x[hf->va_format] : 0;
    call.nstack += fill_slots(&src, hf, format, call.stack + call.nstack, OCERZ_ABI_MAX_STACK - call.nstack);
    ocerz_abi_call_native(hf->fn, call.x, call.v, call.stack, (uint64_t)call.nstack * 8, call.x8, call.rx, call.rv);
    ocerz_abi_write_result(sig, cpu, &call);
    return OCERZ_HOST_RETURN;
}

/* f(named..., va_list): the list is the last argument of the notation */
int ocerz_host_va_list(OcerzCPU *cpu, const OcerzHostFn *hf)
{
    const OcerzAbiSig *sig = host_sig((OcerzHostFn *)hf);
    OcerzAbiCall call;
    if (ocerz_abi_read_guest(sig, cpu, &call) != OCERZ_OK)
        abort();
    uint64_t slots[VA_SLOTS + 1];
    const int last = call.nx - 1;
    if (last >= 0 && call.x[last]) {
        VaSource src = { .cpu = cpu, .list = call.x[last] };
        const uint64_t format = hf->va_format < call.nx ? call.x[hf->va_format] : 0;
        const int n = fill_slots(&src, hf, format, slots, VA_SLOTS);
        slots[n] = 0;
        call.x[last] = (uint64_t)(uintptr_t)slots;
    }
    ocerz_abi_call_native(hf->fn, call.x, call.v, call.stack, (uint64_t)call.nstack * 8, call.x8, call.rx, call.rv);
    ocerz_abi_write_result(sig, cpu, &call);
    return OCERZ_HOST_RETURN;
}

OcerzHostFn *ocerz_host_add_va(const void *fn, const char *notation, const char *name, int va, int format, int is_list)
{
    OcerzHostFn *e = ocerz_host_add(fn, notation, name, is_list ? ocerz_host_va_list : ocerz_host_variadic, 0);
    if (e) {
        e->notation = notation;
        e->va = (uint8_t)va;
        e->va_format = (uint8_t)format;
    }
    return e;
}

/* ---- message sends -------------------------------------------------------------------------------------------------- */

const OcerzMethodHit *ocerz_method_cache[OCERZ_METHOD_CACHE];
uint64_t (*ocerz_method_lookup)(uint64_t self, uint64_t sel, uint64_t *cls);

static _Atomic unsigned g_methods_epoch;

void ocerz_method_cache_flush(void)
{
    atomic_fetch_add(&g_methods_epoch, 1);
    /* the entries themselves stay: another thread may be reading one */
    for (unsigned i = 0; i < OCERZ_METHOD_CACHE; i++)
        __atomic_store_n(&ocerz_method_cache[i], NULL, __ATOMIC_RELEASE);
}

uint64_t ocerz_method_of(uint64_t self, uint64_t sel)
{
    const unsigned epoch = atomic_load(&g_methods_epoch);
    uint64_t cls = 0;
    const uint64_t imp = ocerz_method_lookup(self, sel, &cls);
    OcerzMethodHit *hit = cls ? malloc(sizeof *hit) : NULL;
    if (hit) {
        *hit = (OcerzMethodHit){ cls, sel, imp, 0 };
        const OcerzMethodHit **at = &ocerz_method_cache[ocerz_method_slot(cls, sel)];
        __atomic_store_n(at, hit, __ATOMIC_SEQ_CST);
        if (atomic_load(&g_methods_epoch) != epoch)   /* the tables changed meanwhile */
            __atomic_store_n(at, NULL, __ATOMIC_SEQ_CST);
    }
    return imp;
}

/* Looking a method up may run the program's code: +initialize, +resolveInstanceMethod:. What it leaves in the registers of
 * arguments is not what the message was sent with. */
typedef struct { uint64_t gpr[8]; Ocerz128 xmm[8]; } SentWith;
static const uint8_t sent_in[8] = { OCERZ_RAX, OCERZ_RDI, OCERZ_RSI, OCERZ_RDX, OCERZ_RCX, OCERZ_R8, OCERZ_R9, OCERZ_R10 };
static void sent_save(const OcerzCPU *cpu, SentWith *s)
{
    for (int i = 0; i < 8; i++)
        s->gpr[i] = cpu->gpr[sent_in[i]];
    memcpy(s->xmm, cpu->xmm, sizeof s->xmm);
}
static void sent_restore(OcerzCPU *cpu, const SentWith *s)
{
    for (int i = 0; i < 8; i++)
        cpu->gpr[sent_in[i]] = s->gpr[i];
    memcpy(cpu->xmm, s->xmm, sizeof s->xmm);
}
static uint64_t method_for(OcerzCPU *cpu, uint64_t self, uint64_t sel)
{
    SentWith s;
    sent_save(cpu, &s);
    const uint64_t imp = ocerz_method_of(self, sel);
    sent_restore(cpu, &s);
    return imp;
}

/* objc_msgSend with the method not in the cache (or, from the interpreter, at all): goes on at the method */
int ocerz_host_msgsend(OcerzCPU *cpu, const OcerzHostFn *hf)
{
    (void)hf;
    const uint64_t self = cpu->gpr[OCERZ_RDI], sel = cpu->gpr[OCERZ_RSI];
    if (!self) {
        cpu->gpr[OCERZ_RAX] = cpu->gpr[OCERZ_RDX] = 0;
        memset(&cpu->xmm[0], 0, 2 * sizeof cpu->xmm[0]);
        return OCERZ_HOST_RETURN;
    }
    cpu->rip = method_for(cpu, self, sel);
    return OCERZ_HOST_GO;
}

/* The other sends, all as the first: only where the receiver and the selector are, and what a null receiver answers. */
int ocerz_host_msgsend_stret(OcerzCPU *cpu, const OcerzHostFn *hf)
{
    (void)hf;
    const uint64_t self = cpu->gpr[OCERZ_RSI];
    if (!self) {
        cpu->gpr[OCERZ_RAX] = cpu->gpr[OCERZ_RDI];
        return OCERZ_HOST_RETURN;
    }
    cpu->rip = method_for(cpu, self, cpu->gpr[OCERZ_RDX]);
    return OCERZ_HOST_GO;
}

int ocerz_host_msgsend_fpret(OcerzCPU *cpu, const OcerzHostFn *hf)
{
    if (!cpu->gpr[OCERZ_RDI])
        ocerz_x87_push(cpu, 0.0);
    return ocerz_host_msgsend(cpu, hf);
}

uint64_t (*ocerz_method_lookup_super)(uint64_t super, uint64_t sel, int from_superclass);

static int send_super(OcerzCPU *cpu, int at, int from_superclass)
{
    static const uint8_t arg[3] = { OCERZ_RDI, OCERZ_RSI, OCERZ_RDX };
    const uint64_t super = cpu->gpr[arg[at]];
    SentWith s;
    sent_save(cpu, &s);
    const uint64_t imp = ocerz_method_lookup_super(super, cpu->gpr[arg[at + 1]], from_superclass);
    sent_restore(cpu, &s);
    cpu->rip = imp;
    cpu->gpr[arg[at]] = ocerz_ld(super, 8);
    return OCERZ_HOST_GO;
}
int ocerz_host_msgsend_super2(OcerzCPU *cpu, const OcerzHostFn *hf) { (void)hf; return send_super(cpu, 0, 1); }
int ocerz_host_msgsend_super2_stret(OcerzCPU *cpu, const OcerzHostFn *hf) { (void)hf; return send_super(cpu, 1, 1); }
int ocerz_host_msgsend_super(OcerzCPU *cpu, const OcerzHostFn *hf) { (void)hf; return send_super(cpu, 0, 0); }
int ocerz_host_msgsend_super_stret(OcerzCPU *cpu, const OcerzHostFn *hf) { (void)hf; return send_super(cpu, 1, 0); }

/* objc_msgSend_fixup and its kin (compilers up to 2012): where the selector is expected comes a message reference, the
 * function to call and the selector's name. */
uint64_t (*ocerz_selector)(uint64_t name);
static void fixup(OcerzCPU *cpu, int sel) { cpu->gpr[sel] = ocerz_selector(ocerz_ld(cpu->gpr[sel] + 8, 8)); }
int ocerz_host_msgsend_fixup(OcerzCPU *cpu, const OcerzHostFn *hf)
{
    fixup(cpu, OCERZ_RSI);
    return ocerz_host_msgsend(cpu, hf);
}
int ocerz_host_msgsend_stret_fixup(OcerzCPU *cpu, const OcerzHostFn *hf)
{
    fixup(cpu, OCERZ_RDX);
    return ocerz_host_msgsend_stret(cpu, hf);
}
int ocerz_host_msgsend_super2_fixup(OcerzCPU *cpu, const OcerzHostFn *hf)
{
    fixup(cpu, OCERZ_RSI);
    return ocerz_host_msgsend_super2(cpu, hf);
}

/* ___chkstk_darwin and its kin: the guest's stack is all there; rax is the size asked for and stays */
int ocerz_host_nothing(OcerzCPU *cpu, const OcerzHostFn *hf) { (void)cpu; (void)hf; return OCERZ_HOST_RETURN; }

/* <fenv.h> of an Intel program: its fenv_t is {control word, status word, MXCSR, 8 bytes}, its rounding modes are the bits
 * of the control word (0, 0x400, 0x800, 0xc00), and what it sets has to hold for the code around the call. The exceptions
 * its arithmetic raised are where the host's processor collects them. */
static uint32_t fe_raised(const OcerzCPU *cpu)
{
    const uint64_t s = __arm_rsr64("fpsr");
    return ((cpu->mxcsr | cpu->fsw) & 0x3f) | (uint32_t)((s & 1) | (s >> 7 & 1) << 1 | (s >> 1 & 1) << 2 | (s >> 2 & 1) << 3 |
                                                         (s >> 3 & 1) << 4 | (s >> 4 & 1) << 5);
}
static void fe_clear(OcerzCPU *cpu, uint32_t which)
{
    static const uint8_t bit[6] = {0, 7, 1, 2, 3, 4};
    uint64_t s = __arm_rsr64("fpsr");
    for (int i = 0; i < 6; i++)
        if (which >> i & 1)
            s &= ~(1ull << bit[i]);
    __arm_wsr64("fpsr", s);
    cpu->mxcsr &= ~(which & 0x3f);
    cpu->fsw &= (uint16_t)~(which & 0x3f);
}
static void fe_control(OcerzCPU *cpu, uint32_t fcw, uint32_t mxcsr)
{
    cpu->fcw = (uint16_t)fcw;
    cpu->mxcsr = mxcsr;
    ocerz_apply_mxcsr_round(mxcsr);
}
static void fe_read(const OcerzCPU *cpu, uint64_t to)
{
    const uint32_t raised = fe_raised(cpu);
    ocerz_st(to, 2, cpu->fcw);
    ocerz_st(to + 2, 2, raised);
    ocerz_st(to + 4, 4, (cpu->mxcsr & ~0x3fu) | raised);
    ocerz_st(to + 8, 8, 0);
}
int ocerz_host_fenv(OcerzCPU *cpu, const OcerzHostFn *hf)
{
    const char *n = hf->name;   /* "_fegetround" and so on */
    const uint64_t a = cpu->gpr[OCERZ_RDI], b = cpu->gpr[OCERZ_RSI];
    uint64_t r = 0;
    if (strcmp(n, "_fegetround") == 0) {
        r = cpu->fcw & 0xc00;
    } else if (strcmp(n, "_fesetround") == 0) {
        if (a & ~0xc00ull & 0xffffffffull)
            r = 1;
        else
            fe_control(cpu, (cpu->fcw & ~0xc00u) | (uint32_t)a, (cpu->mxcsr & ~0x6000u) | (uint32_t)a << 3);
    } else if (strcmp(n, "_fetestexcept") == 0) {
        r = fe_raised(cpu) & a;
    } else if (strcmp(n, "_feclearexcept") == 0) {
        fe_clear(cpu, (uint32_t)a);
    } else if (strcmp(n, "_feraiseexcept") == 0) {
        cpu->mxcsr |= (uint32_t)a & 0x3f;
    } else if (strcmp(n, "_fegetexceptflag") == 0) {
        ocerz_st(a, 2, fe_raised(cpu) & b);
    } else if (strcmp(n, "_fesetexceptflag") == 0) {
        fe_clear(cpu, (uint32_t)b);
        cpu->mxcsr |= (uint32_t)(ocerz_ld(a, 2) & b & 0x3f);
    } else if (strcmp(n, "_fegetenv") == 0) {
        fe_read(cpu, a);
    } else if (strcmp(n, "_feholdexcept") == 0) {
        fe_read(cpu, a);
        fe_clear(cpu, 0x3f);
        fe_control(cpu, cpu->fcw | 0x3f, cpu->mxcsr | 0x1f80);
    } else if (strcmp(n, "_fesetenv") == 0 || strcmp(n, "_feupdateenv") == 0) {
        const uint32_t before = n[3] == 'u' ? fe_raised(cpu) : 0;
        fe_clear(cpu, 0x3f);
        fe_control(cpu, (uint32_t)ocerz_ld(a, 2), (uint32_t)ocerz_ld(a + 4, 4) | before);
        cpu->fsw = (uint16_t)((cpu->fsw & ~0x3fu) | (ocerz_ld(a + 2, 2) & 0x3f));
    }
    cpu->gpr[OCERZ_RAX] = r;
    return OCERZ_HOST_RETURN;
}

/* ---- guest functions for the host ------------------------------------------------------------------------------------ */

const void *ocerz_guest_callable(uint64_t guest_fn, const char *notation)
{
    if (!ocerz_guest_code(guest_fn))
        return (const void *)(uintptr_t)guest_fn;
    void *t = notation ? ocerz_abi_callback_intern(guest_fn, notation) : NULL;
    if (!t)
        t = (void *)(uintptr_t)ocerz_guest_any(guest_fn, (uint64_t)(uintptr_t)__builtin_return_address(0));
    return t ? t : (const void *)(uintptr_t)guest_fn;
}

/* ---- a function without a signature ---- */

#define ANY_BITS 12
static struct { uint64_t fn; uint32_t slot; } g_any[1u << ANY_BITS];   /* by function */
static uint64_t g_any_fn[OCERZ_ABI_CALLBACK_SLOTS];                    /* by slot */
static void *g_any_at[1u << ANY_BITS];
static _Atomic unsigned g_any_calls[OCERZ_ABI_CALLBACK_SLOTS];         /* by slot */
static unsigned g_any_n;
static pthread_mutex_t g_any_lock = PTHREAD_MUTEX_INITIALIZER;

static void any_call(unsigned slot, const uint64_t *x, const uint64_t *v, const uint8_t *stack, void *x8, uint64_t *out_x,
                     uint64_t *out_v)
{
    (void)stack; (void)x8;
    OcerzCPU *cpu = ocerz_this_cpu();
    if (!cpu)
        return;
    OcerzGuestCall call;
    memset(&call, 0, offsetof(OcerzGuestCall, stack));
    memcpy(call.gpr, x, sizeof call.gpr);
    memcpy(call.xmm, v, sizeof call.xmm);
    /* each of these calls came through a fault: one made often wants a signature where the host calls it */
    const unsigned n = atomic_fetch_add_explicit(&g_any_calls[slot], 1, memory_order_relaxed) + 1;
    if (n == 1000 || n == 100000)
        ocerz_mlr_logf("the program's function 0x%llx was called without a signature %u times",
                       (unsigned long long)g_any_fn[slot], n);
    /* a seventh and an eighth integer would be on the guest's stack */
    call.stack[0] = x[6];
    call.stack[1] = x[7];
    call.nstack = 2;
    ocerz_vm_call_abi(cpu->vm, g_any_fn[slot], &call, (cpu->gpr[OCERZ_RSP] - 128) & ~0xfull);
    out_x[0] = call.rax;
    out_x[1] = call.rdx;
    out_v[0] = call.xmm0;
    out_v[1] = call.xmm1;
}

uint64_t ocerz_guest_any(uint64_t guest_fn, uint64_t from)
{
    const unsigned mask = (1u << ANY_BITS) - 1;
    unsigned i = (unsigned)((guest_fn * 0x9e3779b97f4a7c15ull) >> (64 - ANY_BITS));
    void *at = NULL;
    int first = 0;
    ocerz_lock(&g_any_lock);
    while (g_any[i].fn && g_any[i].fn != guest_fn)
        i = (i + 1) & mask;
    if (g_any[i].fn) {
        at = g_any_at[i];
    } else if (g_any_n < mask / 4 * 3) {
        unsigned slot;
        at = ocerz_abi_callback_reserve(any_call, &slot);
        if (at) {
            g_any_fn[slot] = guest_fn;
            g_any[i].fn = guest_fn;
            g_any[i].slot = slot;
            g_any_at[i] = at;
            g_any_n++;
            first = 1;
        }
    }
    ocerz_unlock(&g_any_lock);
    if (first)
        ocerz_mlr_logf("the program's function 0x%llx is called without a signature, from 0x%llx",
                       (unsigned long long)guest_fn, (unsigned long long)from);
    return (uint64_t)(uintptr_t)at;
}

uint64_t ocerz_callable_guest(const void *fn)
{
    uint64_t guest = 0;
    if (ocerz_abi_callback_sig(fn, &guest))
        return guest;
    const uintptr_t at = (uintptr_t)fn - (uintptr_t)ocerz_abi_callback_bank;
    return at < (uintptr_t)OCERZ_ABI_CALLBACK_SLOTS * OCERZ_ABI_CALLBACK_STRIDE && at % OCERZ_ABI_CALLBACK_STRIDE == 0
               ? g_any_fn[at / OCERZ_ABI_CALLBACK_STRIDE]
               : 0;
}

OcerzCPU *ocerz_this_cpu(void)
{
    OcerzCPU *cpu = ocerz_vm_current_cpu();
    return cpu ? cpu : ocerz_thread_attach(ocerz_vm_process());
}

OcerzCPU *ocerz_this_cpu_or_null(void) { return ocerz_vm_current_cpu(); }

uint64_t ocerz_guest_call(uint64_t fn, const uint64_t *args, int n)
{
    OcerzCPU *cpu = ocerz_this_cpu();
    if (!cpu)
        return 0;
    OcerzGuestCall call;
    memset(&call, 0, offsetof(OcerzGuestCall, stack));
    for (int i = 0; i < n && i < 6; i++)
        call.gpr[i] = args[i];
    ocerz_vm_call_abi(cpu->vm, fn, &call, (cpu->gpr[OCERZ_RSP] - 128) & ~0xfull);
    return call.rax;
}

/* ---- signals of the guest ------------------------------------------------------------------------------------------- */

int (*ocerz_guest_handles)(int sig);
int (*ocerz_guest_fault)(OcerzCPU *cpu, int sig, uint64_t addr, int code, uint32_t err);

/* Called between two instructions, all of the guest's state in cpu: 1 when the program's own handler ran and cpu holds
 * what it left. */
int ocerz_signal_deliver(OcerzCPU *cpu, int sig, uint64_t fault_addr, int si_code, uint32_t err)
{
    if (!ocerz_guest_handles || !ocerz_guest_fault || !ocerz_guest_handles(sig))
        return 0;
    return ocerz_guest_fault(cpu, sig, fault_addr, si_code, err);
}

/* The syscall instruction itself. Programs reach the system through libSystem; one that does not is told that there is
 * no such call, and the log says which it was. */
int ocerz_handle_syscall(struct OcerzVM *vm, OcerzCPU *cpu)
{
    (void)vm;
    static _Atomic unsigned said;
    if (said++ < 32)
        ocerz_mlr_logf("the program made the system call 0x%llx itself, which is not supported",
                       (unsigned long long)cpu->gpr[OCERZ_RAX]);
    cpu->gpr[OCERZ_RAX] = 78;   /* ENOSYS */
    ocerz_flags_materialize(cpu);
    cpu->rflags |= OCERZ_CF;
    return OCERZ_STEP_OK;
}

/* ---- starting --------------------------------------------------------------------------------------------------------- */

struct OcerzVM *ocerz_mlr_start(int memory_order)
{
    static OcerzVM vm;
    static int made;
    if (made)
        return &vm;
    ocerz_stderr = funopen(NULL, NULL, log_write, NULL, NULL);
    if (ocerz_stderr)
        setvbuf(ocerz_stderr, NULL, _IOLBF, 1024);
    if (ocerz_vm_init(&vm) != OCERZ_OK)
        return NULL;
    if (memory_order == 0 && (~getauxval(AT_HWCAP) & (HWCAP_ILRCPC | HWCAP_USCAT))) {
        ocerz_mlr_logf("this processor has no ordered accesses at any address: loads and stores are not kept in order");
        memory_order = 1;
    }
    if (memory_order == 1)
        ocerz_order_not_kept();
    ocerz_tcache_order = memory_order;
    vm.tso_mode = memory_order == 2 ? OCERZ_TSO_ORDERED : OCERZ_TSO_ADAPTIVE;
    vm.jit_plain_mem = vm.tso_mode != OCERZ_TSO_ORDERED;
    vm.jit_ordered_required = vm.tso_mode == OCERZ_TSO_ORDERED;
    ocerz_vm_adopt(&vm);
    if (!vm.jit) {
        ocerz_mlr_logf("no memory for translated code");
        return NULL;
    }
    ocerz_tcache_start();
    made = 1;
    return &vm;
}

/* ---- for the runtime ------------------------------------------------------------------------------------------------------ */

unsigned ocerz_guest_page(uint64_t at) { return ocerz_page_flags(at) & OCERZ_PG_EXEC; }

unsigned ocerz_guest_run(uint64_t at, uint64_t *lo, uint64_t *hi)
{
    const unsigned kinds = OCERZ_PG_EXEC | OCERZ_PG_WRITE, f = ocerz_page_flags(at) & kinds;
    const uint64_t giga = 1ull << 30;
    uint64_t a = at & ~0xfffull, b = a + 0x1000;
    while (a > *lo) {
        const uint64_t p = a - 0x1000;
        if (!f && !ocerz_pg_top[p >> 30])   /* a gigabyte without code */
            a = p & ~(giga - 1);
        else if ((ocerz_page_flags(p) & kinds) == f)
            a = p;
        else
            break;
    }
    while (b < *hi) {
        if (!f && !ocerz_pg_top[b >> 30])
            b = (b | (giga - 1)) + 1;
        else if ((ocerz_page_flags(b) & kinds) == f)
            b += 0x1000;
        else
            break;
    }
    if (a > *lo)
        *lo = a;
    if (b < *hi)
        *hi = b;
    return f;
}

int ocerz_android_objc_notation(const char *encoding, char *out, size_t outlen, int *nargs);

int ocerz_notation_of_types(const char *types, char *to, size_t n)
{
    if (ocerz_android_objc_notation(types, to, n, NULL) != 0)
        return 0;
    /* a block is a pointer here */
    char *q = to;
    for (const char *p = to; *p; p++) {
        if (p[0] == 'k' && p[1] == '{' && p[2] == '}') {
            *q++ = 'p';
            p += 2;
        } else {
            *q++ = *p;
        }
    }
    *q = '\0';
    return 1;
}
