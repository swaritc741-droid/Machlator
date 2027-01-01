/*
 * The Objective-C message bridge: a translated x86_64 guest sending a message to
 * an object of the host runtime (Machlator's own Objective-C runtime).
 *
 * ---- the shape of the problem ----
 * On Darwin x86_64, `objc_msgSend(receiver, selector, ...)` is not a normal
 * function: it is a trampoline that looks the selector up and jumps to the
 * method's implementation with every argument register untouched.  The method's
 * signature is therefore not known until the send arrives.  A guest that calls
 * `objc_msgSend` crosses into the host runtime, which answers the method and its
 * type encoding, and that encoding (through android_objc_enc.c) becomes the ABI
 * notation the ABI engine (src/abi.c) needs.
 *
 * ---- how a send crosses ----
 *   1. the guest's rax = (3<<24)|entry with rdi=receiver, rsi=selector,
 *      and the method's own arguments after them (rdx, rcx, r8, r9, xmm..., stack)
 *   2. this file reads the host reflection functions from the bridge table
 *      (object_getClass, class_getInstanceMethod, method_getTypeEncoding)
 *   3. it gets the method's type encoding, turns it into a notation, parses it
 *      into an OcerzAbiSig, and calls the host objc_msgSend through
 *      ocerz_abi_perform with that signature
 *   4. the ABI engine moves rdi/rsi/... into x0/x1/... per the notation and
 *      writes the result back to rax / xmm0
 *
 * ---- selectors ----
 * A selector is compared by address in the runtime.  The guest's @selector(...)
 * is a word in its __objc_selrefs that points at the string inside the guest
 * image; the host runtime's SEL for the same name is a different address.  So
 * every guest selref must be rewritten to the host runtime's sel_registerName()
 * pointer before the guest runs -- that is done here too (fix_selrefs), from
 * the image's sections, in the same way AArchX's objcbridge.c does it.
 *
 * ---- addresses ----
 * Objects returned by the host runtime live on the host heap.  For the guest to
 * dereference them (read isa) the guest address space has to be the host's:
 * identity mapping (guest_base == 0, see mem.c).  On Android this is what
 * ocerz_mem_init_identity_at(image==vmaddr, 32GB) sets up.
 */
#include "ocerz/types.h"
#include "ocerz/vm.h"
#include "ocerz/cpu.h"
#include "ocerz/interp.h"
#include "ocerz/mem.h"
#include "ocerz/abi.h"
#include "ocerz/objcbridge.h"

#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ocerz/android_compat.h"

/* src/android_bridge.c */
const void *ocerz_android_bridge_fn(int number);
int ocerz_android_bridge_lookup(const char *name);
const void *ocerz_android_bridge_lookup_data(const char *name);
int ocerz_android_bridge_register_data(const char *name, const void *addr);

/* src/android_objc_enc.c */
int ocerz_android_objc_notation(const char *encoding, char *out, size_t outlen, int *nargs);

/* The host reflection functions, looked up once by name from the bridge table. */
struct android_objc_host {
    void *(*object_getClass)(void *);
    void *(*class_getInstanceMethod)(void *, void *);
    const char *(*method_getTypeEncoding)(void *);
    void *(*sel_registerName)(const char *);
    void *(*objc_allocateClassPair)(void *, const char *, size_t);
    void (*objc_registerClassPair)(void *);
    int (*class_addMethod)(void *, void *, void *, const char *);
    int (*class_addIvar)(void *, const char *, size_t, uint8_t, const char *);
    void *(*class_getSuperclass)(void *);
    void *(*class_replaceMethod)(void *, void *, void *, const char *);
    int (*class_addProtocol)(void *, void *);
    void *(*objc_getProtocol)(const char *);
    void *(*objc_getClass)(const char *);
};
static struct android_objc_host g_host;
static int g_host_ready;
void *ocerz_android_vm(void);   /* src/android_run.c */

static void *find_host(const char *name)
{
    int n = ocerz_android_bridge_lookup(name);
    return n >= 0 ? (void *)ocerz_android_bridge_fn(n) : NULL;
}

static int host_ready(void)
{
    if (g_host_ready)
        return 1;
    g_host.object_getClass = find_host("_object_getClass");
    g_host.class_getInstanceMethod = find_host("_class_getInstanceMethod");
    g_host.method_getTypeEncoding = find_host("_method_getTypeEncoding");
    g_host.sel_registerName = find_host("_sel_registerName");
    g_host.objc_allocateClassPair = find_host("_objc_allocateClassPair");
    g_host.objc_registerClassPair = find_host("_objc_registerClassPair");
    g_host.class_addMethod = find_host("_class_addMethod");
    g_host.class_addIvar = find_host("_class_addIvar");
    g_host.class_getSuperclass = find_host("_class_getSuperclass");
    g_host.class_replaceMethod = find_host("_class_replaceMethod");
    g_host.class_addProtocol = find_host("_class_addProtocol");
    g_host.objc_getProtocol = find_host("_objc_getProtocol");
    g_host.objc_getClass = find_host("_objc_getClass");
    g_host_ready = g_host.object_getClass && g_host.class_getInstanceMethod &&
                   g_host.method_getTypeEncoding;
    return g_host_ready;
}

static int class_registration_ready(void)
{
    if (!host_ready())
        return 0;
    return g_host.objc_allocateClassPair && g_host.objc_registerClassPair &&
           g_host.class_addMethod && g_host.sel_registerName;
}

/* ---- guest method type encodings ------------------------------------------
 * Machlator's runtime does not keep a method's type encoding:
 * method_getTypeEncoding answers the fixed "v@:" for every method.  A guest
 * class's own methods would then be sent through the bridge with the wrong ABI
 * signature (only the receiver and selector), and arguments would arrive as
 * zero.  The class registrar sees each guest method's real encoding when it
 * recreates the class; keep them here, keyed by host class and selector, and
 * let signature_for_class use them before the host's answer.  Class methods are
 * registered on the metaclass, which is what object_getClass(class object)
 * returns, so the same table covers them. */
struct oc_type_ent {
    void *cls;
    void *sel;
    char *types;
};
static struct oc_type_ent *g_type_ents;
static int g_type_n, g_type_cap;

static void oc_type_remember(void *cls, void *sel, const char *types)
{
    if (!cls || !sel || !types || !*types)
        return;
    for (int i = 0; i < g_type_n; i++) {
        if (g_type_ents[i].cls == cls && g_type_ents[i].sel == sel) {
            free(g_type_ents[i].types);
            g_type_ents[i].types = strdup(types);
            return;
        }
    }
    if (g_type_n == g_type_cap) {
        int nc = g_type_cap ? g_type_cap * 2 : 64;
        struct oc_type_ent *ne = (struct oc_type_ent *)realloc(g_type_ents, (size_t)nc * sizeof *ne);
        if (!ne)
            return;
        g_type_ents = ne;
        g_type_cap = nc;
    }
    g_type_ents[g_type_n].cls = cls;
    g_type_ents[g_type_n].sel = sel;
    g_type_ents[g_type_n].types = strdup(types);
    g_type_n++;
}

static const char *oc_type_lookup(void *cls, void *sel)
{
    for (int i = 0; i < g_type_n; i++)
        if (g_type_ents[i].cls == cls && g_type_ents[i].sel == sel)
            return g_type_ents[i].types;
    return NULL;
}

/* The host runtime (Machlator) keeps no type encoding for the methods it
   registers itself: method_getTypeEncoding answers the placeholder "v@:" for
   every class method not registered by the guest (the guest's own methods are
   covered by the registrar cache above).  A "v@:" that way describes no
   arguments at all: the bridge would call objc_msgSend as v(pp) and drop
   them.  Fall back to the selector: every colon is one argument, and the
   arguments / result are integers (or pointers, which the identity guest map
   passes through unchanged).  A method with a floating-point or structure
   argument or result is still mis-called; nothing here can tell. */
static int signature_from_placeholder(void *sel, char *notation, int cap)
{
    const char *name = (const char *)sel;
    int n = 0;
    for (const char *p = name; p && *p; p++)
        if (*p == ':')
            n++;
    if (n > 16 || cap < 4 + n + 2)
        return -1;
    char *o = notation;
    *o++ = 'l';
    *o++ = '(';
    *o++ = 'p';
    *o++ = 'p';
    for (int i = 0; i < n; i++)
        *o++ = 'l';
    *o++ = ')';
    *o = 0;
    return 0;
}

/* The ABI signature of the method `sel` of the object `recv`, as a notation in
   `notation`.  Returns 0 on success, -1 when the method or its encoding is not
   available (the caller then falls back to a generic signature). */
static int signature_for_class(void *cls, void *sel, char *notation, int cap)
{
    if (!host_ready() || !cls || !sel)
        return -1;
    const char *types = NULL;
    for (void *c = cls; c && !types; c = g_host.class_getSuperclass ? g_host.class_getSuperclass(c) : NULL)
        types = oc_type_lookup(c, sel);
    if (!types) {
        void *m = g_host.class_getInstanceMethod(cls, sel);
        if (!m)
            return -1;
        types = g_host.method_getTypeEncoding(m);
    }
    if (!types || !*types)
        return -1;
    if (strcmp(types, "v@:") == 0)
        return signature_from_placeholder(sel, notation, cap);
    return ocerz_android_objc_notation(types, notation, (size_t)cap, NULL) == 0 ? 0 : -1;
}

static int message_signature(void *recv, void *sel, char *notation, int cap)
{
    if (!host_ready() || !recv || !sel)
        return -1;
    return signature_for_class(g_host.object_getClass(recv), sel, notation, cap);
}

/* The ABI engine (src/abi.c): run a native function under a signature, reading
   the arguments from the guest's registers. */
int ocerz_abi_perform(const OcerzAbiSig *sig, const void *fn, OcerzCPU *cpu);

/* Send a message: `cpu` has rdi = receiver, rsi = selector, the rest are the
   method's own arguments.  Returns OCERZ_STEP_OK, or EUNSUP when the host
   runtime's reflection functions were not registered (no ObjC in this build). */
/* Fast forwarding: ask the receiver for another object to handle `sel`.  The
   host runtime may answer nil (or not implement the selector); then the caller
   falls back to its generic signature. */
static uint64_t send_forwarding_target(void *recv, void *sel, OcerzCPU *cpu)
{
    if (!g_host.sel_registerName)
        return 0;
    void *fsel = g_host.sel_registerName("forwardingTargetForSelector:");
    if (!fsel)
        return 0;
    void *cls = g_host.object_getClass(recv);
    if (!cls || !g_host.class_getInstanceMethod(cls, fsel))
        return 0;
    void *fn = find_host("_objc_msgSend");
    OcerzAbiSig sig;
    if (!fn || ocerz_abi_parse("p(ppp)", &sig) != 0)
        return 0;
    OcerzCPU tmp = *cpu;
    tmp.gpr[OCERZ_RDI] = (uint64_t)(uintptr_t)recv;
    tmp.gpr[OCERZ_RSI] = (uint64_t)(uintptr_t)fsel;
    tmp.gpr[OCERZ_RDX] = (uint64_t)(uintptr_t)sel;
    uint64_t saved_rip = tmp.rip, saved_rsp = tmp.gpr[OCERZ_RSP];
    if (ocerz_abi_perform(&sig, fn, &tmp) != OCERZ_STEP_OK)
        return 0;
    tmp.rip = saved_rip;
    tmp.gpr[OCERZ_RSP] = saved_rsp;
    return tmp.gpr[OCERZ_RAX];
}

/* ---- slow forwarding: NSMethodSignature and NSInvocation -----------------
 * When -forwardingTargetForSelector: answers nil, the Objective-C runtime asks
 * the receiver's -methodSignatureForSelector: for a signature, builds an
 * NSInvocation around the original message, and sends it -forwardInvocation:.
 * Machlator's runtime has neither class, so the two are created here on the
 * host runtime (objc_allocateClassPair + class_addMethod) with methods
 * implemented as host C functions.  An invocation carries a snapshot of the
 * guest registers at the original send: the arguments live there, and
 * -invokeWithTarget: replays the send through the host objc_msgSend with the
 * snapshot's argument registers. */
#define FF_MAX_ARGS 32
#define FF_TOK 48

struct ff_msig {
    void *isa;
    char *types;
    int nargs;
    int ret_size;
    char ret[FF_TOK];
    char arg[FF_MAX_ARGS][FF_TOK];
    int size[FF_MAX_ARGS];
    int fp[FF_MAX_ARGS];
};

struct ff_inv {
    void *isa;
    struct ff_msig sig;      /* embedded: -methodSignature returns this */
    uint64_t sel;
    void *target;
    OcerzCPU snap;           /* guest registers at the original send */
    uint8_t ret[64];
    int has_ret;
};

static const char *ff_skip_quals(const char *p)
{
    while (*p == 'r' || *p == 'n' || *p == 'N' || *p == 'o' || *p == 'O' || *p == 'R' || *p == 'V' || *p == 'A')
        p++;
    return p;
}

static const char *ff_group_end(const char *p, char open, char close)
{
    int depth = 0;
    while (*p) {
        if (*p == '"') {
            p++;
            while (*p && *p != '"') p++;
            if (!*p) break;
        } else if (*p == open) {
            depth++;
        } else if (*p == close) {
            depth--;
            if (depth == 0) { p++; break; }
        }
        p++;
    }
    return p;
}

/* end of one type token (qualifiers included) */
static const char *ff_type_end(const char *p)
{
    p = ff_skip_quals(p);
    switch (*p) {
    case '\0': return p;
    case '@':
        p++;
        if (*p == '?') p++;
        else if (*p == '"') {
            p++;
            while (*p && *p != '"') p++;
            if (*p) p++;
        }
        return p;
    case '^': return ff_type_end(p + 1);
    case '{': return ff_group_end(p, '{', '}');
    case '(': return ff_group_end(p, '(', ')');
    case '[': return ff_group_end(p, '[', ']');
    case 'b':
        p++;
        while (*p >= '0' && *p <= '9') p++;
        return p;
    case 'j':
        return ff_type_end(p + 1);
    default:
        return p + 1;
    }
}

static int ff_type_size(const char *t, const char *end)
{
    const char *p = ff_skip_quals(t);
    if (p >= end) return 0;
    switch (*p) {
    case 'v': return 0;
    case 'c': case 'C': case 'B': return 1;
    case 's': case 'S': return 2;
    case 'i': case 'I': case 'f': return 4;
    case 'l': case 'L': case 'q': case 'Q': case 'd': return 8;
    case 'D': return 16;
    case '@': case '#': case ':': case '*': case '?': case '^': case 'b': return 8;
    case '{': {
        const char *q = p + 1;
        while (q < end && *q != '=' && *q != '}') q++;
        if (q >= end || *q == '}') return 0;
        q++;
        int off = 0;
        while (q < end && *q != '}') {
            const char *e = ff_type_end(q);
            int sz = ff_type_size(q, e);
            if (sz == 0) { q = e; continue; }
            int al = sz > 8 ? 8 : sz;
            off = (off + al - 1) & ~(al - 1);
            off += sz;
            q = e;
            if (q < end && *q == '"') {
                q++;
                while (q < end && *q != '"') q++;
                if (q < end) q++;
            }
        }
        return off;
    }
    case '(': {
        const char *q = p + 1;
        int max = 0;
        while (q < end && *q != '=' && *q != ')') q++;
        if (q >= end || *q == ')') return 0;
        q++;
        while (q < end && *q != ')') {
            const char *e = ff_type_end(q);
            int sz = ff_type_size(q, e);
            if (sz > max) max = sz;
            q = e;
        }
        return max;
    }
    case '[': {
        const char *q = p + 1;
        int n = 0;
        while (q < end && *q >= '0' && *q <= '9') { n = n * 10 + (*q - '0'); q++; }
        const char *e = ff_type_end(q);
        return n * ff_type_size(q, e);
    }
    default: return 8;
    }
}

static int ff_is_fp(const char *t)
{
    const char *p = ff_skip_quals(t);
    return *p == 'f' || *p == 'd' || *p == 'D';
}

static void ff_parse_msig(struct ff_msig *s, const char *types)
{
    memset(s, 0, sizeof *s);
    if (!types) return;
    s->types = strdup(types);
    const char *p = types;
    const char *e = ff_type_end(p);
    size_t len = (size_t)(e - p);
    if (len >= FF_TOK) len = FF_TOK - 1;
    memcpy(s->ret, p, len);
    s->ret[len] = 0;
    s->ret_size = ff_type_size(s->ret, s->ret + len);
    p = e;
    while (*p >= '0' && *p <= '9') p++;
    while (*p && s->nargs < FF_MAX_ARGS) {
        e = ff_type_end(p);
        len = (size_t)(e - p);
        if (len >= FF_TOK) len = FF_TOK - 1;
        memcpy(s->arg[s->nargs], p, len);
        s->arg[s->nargs][len] = 0;
        s->size[s->nargs] = ff_type_size(s->arg[s->nargs], s->arg[s->nargs] + len);
        s->fp[s->nargs] = ff_is_fp(s->arg[s->nargs]);
        s->nargs++;
        p = e;
        while (*p >= '0' && *p <= '9') p++;
    }
}

static void *g_ff_msig_cls;
static void *g_ff_inv_cls;
static int g_ff_state;

static struct ff_msig *ff_msig_new(const char *types)
{
    struct ff_msig *s = (struct ff_msig *)calloc(1, sizeof *s);
    if (!s) return NULL;
    ff_parse_msig(s, types);
    s->isa = g_ff_msig_cls;
    return s;
}

/* the host C methods of the two classes */
static void *ff_msig_sigWithTypes(void *cls, void *cmd, const char *types)
{ (void)cls; (void)cmd; return ff_msig_new(types); }
static uint64_t ff_msig_numberOfArguments(struct ff_msig *s, void *cmd)
{ (void)cmd; return (uint64_t)s->nargs; }
static const char *ff_msig_getArgType(struct ff_msig *s, void *cmd, uint64_t idx)
{ (void)cmd; return idx < (uint64_t)s->nargs ? s->arg[idx] : NULL; }
static const char *ff_msig_returnType(struct ff_msig *s, void *cmd)
{ (void)cmd; return s->ret; }
static uint64_t ff_msig_returnLength(struct ff_msig *s, void *cmd)
{ (void)cmd; return (uint64_t)s->ret_size; }
static uint64_t ff_msig_zero(struct ff_msig *s, void *cmd)
{ (void)s; (void)cmd; return 0; }

static int ff_arg_value(struct ff_inv *inv, int idx, void *out);
static void ff_arg_store(struct ff_inv *inv, int idx, const void *buf);
static void ff_inv_run(struct ff_inv *inv, void *target);

static struct ff_inv *ff_inv_new(struct ff_msig *sig)
{
    struct ff_inv *inv = (struct ff_inv *)calloc(1, sizeof *inv);
    if (!inv) return NULL;
    ff_parse_msig(&inv->sig, sig ? sig->types : NULL);
    inv->sig.isa = g_ff_msig_cls;
    inv->isa = g_ff_inv_cls;
    return inv;
}

static void *ff_inv_with_sig(void *cls, void *cmd, void *sigobj)
{
    (void)cls; (void)cmd;
    if (!sigobj)
        return NULL;
    if (*(void **)(uintptr_t)sigobj != g_ff_msig_cls)
        return NULL;
    return ff_inv_new((struct ff_msig *)(uintptr_t)sigobj);
}
static void *ff_inv_methodSig(struct ff_inv *inv, void *cmd)
{ (void)cmd; return &inv->sig; }
static uint64_t ff_inv_selector(struct ff_inv *inv, void *cmd)
{ (void)cmd; return inv->sel; }
static void ff_inv_setSelector(struct ff_inv *inv, void *cmd, uint64_t sel)
{ (void)cmd; inv->sel = sel; }
static void *ff_inv_target(struct ff_inv *inv, void *cmd)
{ (void)cmd; return inv->target; }
static void ff_inv_setTarget(struct ff_inv *inv, void *cmd, void *t)
{ (void)cmd; inv->target = t; }
static void ff_inv_getArg(struct ff_inv *inv, void *cmd, void *buf, uint64_t idx)
{ (void)cmd; if (buf) ff_arg_value(inv, (int)idx, buf); }
static void ff_inv_setArg(struct ff_inv *inv, void *cmd, void *buf, uint64_t idx)
{ (void)cmd; if (buf) ff_arg_store(inv, (int)idx, buf); }
static void ff_inv_invoke(struct ff_inv *inv, void *cmd)
{ (void)cmd; ff_inv_run(inv, inv->target); }
static void ff_inv_invokeWithTarget(struct ff_inv *inv, void *cmd, void *target)
{ (void)cmd; ff_inv_run(inv, target ? target : inv->target); }
static void *ff_inv_returnValue(struct ff_inv *inv, void *cmd)
{ (void)cmd; return inv->ret; }
static void ff_inv_setReturnValue(struct ff_inv *inv, void *cmd, const void *buf)
{
    (void)cmd;
    if (!buf) return;
    int sz = inv->sig.ret_size;
    if (sz <= 0) sz = 8;
    if (sz > (int)sizeof inv->ret) sz = (int)sizeof inv->ret;
    memset(inv->ret, 0, sizeof inv->ret);
    memcpy(inv->ret, buf, (size_t)sz);
    inv->has_ret = 1;
}
static void ff_inv_retain(struct ff_inv *inv, void *cmd)
{ (void)inv; (void)cmd; }

static void ff_addm(void *cls, const char *name, const void *imp, const char *types)
{
    if (!cls || !imp || !g_host.sel_registerName || !g_host.class_addMethod)
        return;
    void *sel = g_host.sel_registerName(name);
    if (!sel)
        return;
    g_host.class_addMethod(cls, sel, (void *)imp, types);
    oc_type_remember(cls, sel, types);
}

/* Create NSMethodSignature and NSInvocation on the host runtime and register
 * their class symbols for the guest's imports. */
static void ensure_forwarding_classes(void)
{
    if (g_ff_state)
        return;
    if (!g_host.objc_allocateClassPair || !g_host.objc_registerClassPair || !g_host.class_addMethod ||
        !g_host.sel_registerName || !g_host.objc_getClass) {
        return;
    }
    void *root = g_host.objc_getClass("NSObject");
    if (!root)
        return;
    void *ms = g_host.objc_allocateClassPair(root, "NSMethodSignature", 0);
    void *iv = g_host.objc_allocateClassPair(root, "NSInvocation", 0);
    if (!ms || !iv)
        return;
    ff_addm(g_host.object_getClass(ms), "signatureWithObjCTypes:", (const void *)ff_msig_sigWithTypes, "@24@0:8r*16");
    ff_addm(ms, "numberOfArguments", (const void *)ff_msig_numberOfArguments, "Q16@0:8");
    ff_addm(ms, "getArgumentTypeAtIndex:", (const void *)ff_msig_getArgType, "r*24@0:8Q16");
    ff_addm(ms, "methodReturnType", (const void *)ff_msig_returnType, "r*16@0:8");
    ff_addm(ms, "methodReturnLength", (const void *)ff_msig_returnLength, "Q16@0:8");
    ff_addm(ms, "frameLength", (const void *)ff_msig_zero, "Q16@0:8");
    ff_addm(ms, "isOneway", (const void *)ff_msig_zero, "B16@0:8");
    g_host.objc_registerClassPair(ms);

    ff_addm(g_host.object_getClass(iv), "invocationWithMethodSignature:", (const void *)ff_inv_with_sig, "@24@0:8@16");
    ff_addm(iv, "methodSignature", (const void *)ff_inv_methodSig, "@16@0:8");
    ff_addm(iv, "selector", (const void *)ff_inv_selector, ":16@0:8");
    ff_addm(iv, "setSelector:", (const void *)ff_inv_setSelector, "v24@0:8:16");
    ff_addm(iv, "target", (const void *)ff_inv_target, "@16@0:8");
    ff_addm(iv, "setTarget:", (const void *)ff_inv_setTarget, "v24@0:8@16");
    ff_addm(iv, "getArgument:atIndex:", (const void *)ff_inv_getArg, "v32@0:8^v16q24");
    ff_addm(iv, "setArgument:atIndex:", (const void *)ff_inv_setArg, "v32@0:8^v16q24");
    ff_addm(iv, "invoke", (const void *)ff_inv_invoke, "v16@0:8");
    ff_addm(iv, "invokeWithTarget:", (const void *)ff_inv_invokeWithTarget, "v24@0:8@16");
    ff_addm(iv, "returnValue", (const void *)ff_inv_returnValue, "^v16@0:8");
    ff_addm(iv, "setReturnValue:", (const void *)ff_inv_setReturnValue, "v24@0:8^v16");
    ff_addm(iv, "retainArguments", (const void *)ff_inv_retain, "v16@0:8");
    g_host.objc_registerClassPair(iv);

    g_ff_msig_cls = ms;
    g_ff_inv_cls = iv;
    ocerz_android_bridge_register_data("_OBJC_CLASS_$_NSMethodSignature", ms);
    ocerz_android_bridge_register_data("_OBJC_CLASS_$_NSInvocation", iv);
    g_ff_state = 1;
}

/* Argument `idx` of the original message (0 = self, 1 = _cmd) into `out`:
 * x86_64 SysV — integer args fill rdi,rsi,rdx,rcx,r8,r9; fp args fill xmm0-7;
 * the rest on the stack at [rsp+8] (rsp holds the return address the call
 * pushed). */
static int ff_arg_value(struct ff_inv *inv, int idx, void *out)
{
    struct ff_msig *s = &inv->sig;
    if (idx < 0 || idx >= s->nargs)
        return 0;
    int sz = s->size[idx] <= 0 ? 8 : s->size[idx];
    if (sz > 64) sz = 64;
    memset(out, 0, (size_t)sz);
    static const int ireg[6] = { OCERZ_RDI, OCERZ_RSI, OCERZ_RDX, OCERZ_RCX, OCERZ_R8, OCERZ_R9 };
    int gp = 0, fp = 0, stk = 0;
    for (int i = 0; i <= idx; i++) {
        int sz_i = s->size[i] <= 0 ? 8 : s->size[i];
        if (s->fp[i]) {
            if (i == idx) {
                if (fp < 8) {
                    uint64_t v = inv->snap.xmm[fp].lo;
                    memcpy(out, &v, (size_t)(sz < 8 ? sz : 8));
                    return 1;
                }
                return 0;
            }
            fp++;
            continue;
        }
        int nr = (sz_i + 7) / 8;
        if (nr < 1) nr = 1;
        if (gp + nr <= 6) {
            if (i == idx) {
                for (int k = 0; k < nr; k++) {
                    int rem = sz - k * 8;
                    uint64_t v = inv->snap.gpr[ireg[gp + k]];
                    memcpy((uint8_t *)out + k * 8, &v, (size_t)(rem < 8 ? rem : 8));
                }
                return 1;
            }
            gp += nr;
        } else {
            if (i == idx) {
                uint64_t addr = inv->snap.gpr[OCERZ_RSP] + 8 + (uint64_t)stk;
                for (int k = 0; k < sz; k++)
                    ((uint8_t *)out)[k] = (uint8_t)ocerz_ld(addr + (uint64_t)k, 1);
                return 1;
            }
            stk += (sz_i + 7) & ~7;
        }
    }
    return 0;
}

static void ff_arg_store(struct ff_inv *inv, int idx, const void *buf)
{
    struct ff_msig *s = &inv->sig;
    if (idx < 0 || idx >= s->nargs)
        return;
    static const int ireg[6] = { OCERZ_RDI, OCERZ_RSI, OCERZ_RDX, OCERZ_RCX, OCERZ_R8, OCERZ_R9 };
    int sz = s->size[idx] <= 0 ? 8 : s->size[idx];
    if (sz > 64) sz = 64;
    int gp = 0, fp = 0;
    for (int i = 0; i < idx; i++) {
        int sz_i = s->size[i] <= 0 ? 8 : s->size[i];
        if (s->fp[i]) { fp++; continue; }
        int nr = (sz_i + 7) / 8;
        if (nr < 1) nr = 1;
        if (gp + nr <= 6) gp += nr;
    }
    if (s->fp[idx]) {
        if (fp < 8) {
            uint64_t v = 0;
            memcpy(&v, buf, (size_t)(sz < 8 ? sz : 8));
            inv->snap.xmm[fp].lo = v;
        }
        return;
    }
    int nr = (sz + 7) / 8;
    if (nr < 1) nr = 1;
    if (gp + nr <= 6) {
        for (int k = 0; k < nr; k++) {
            int rem = sz - k * 8;
            uint64_t v = 0;
            memcpy(&v, (const uint8_t *)buf + k * 8, (size_t)(rem < 8 ? rem : 8));
            inv->snap.gpr[ireg[gp + k]] = v;
        }
    }
}

/* -invoke / -invokeWithTarget: send the recorded message to `target` through
 * the host objc_msgSend with the snapshot's argument registers, then keep the
 * result in the invocation's return buffer (what -returnValue answers). */
static void ff_inv_run(struct ff_inv *inv, void *target)
{
    char notation[OCERZ_OBJC_NOTATION_MAX];
    OcerzAbiSig sig;
    if (ocerz_android_objc_notation(inv->sig.types, notation, sizeof notation, NULL) != 0)
        return;
    if (ocerz_abi_parse(notation, &sig) != 0)
        return;
    void *fn = find_host("_objc_msgSend");
    if (!fn)
        return;
    OcerzCPU tmp = inv->snap;
    tmp.gpr[OCERZ_RDI] = (uint64_t)(uintptr_t)target;
    tmp.gpr[OCERZ_RSI] = inv->sel;
    uint64_t sr = tmp.rip, ss = tmp.gpr[OCERZ_RSP];
    if (ocerz_abi_perform(&sig, fn, &tmp) != OCERZ_STEP_OK)
        return;
    tmp.rip = sr; tmp.gpr[OCERZ_RSP] = ss;
    memset(inv->ret, 0, sizeof inv->ret);
    inv->has_ret = 0;
    switch (sig.ret) {
    case 'v':
        break;
    case 'f': { uint32_t v = (uint32_t)tmp.xmm[0].lo; memcpy(inv->ret, &v, 4); inv->has_ret = 1; break; }
    case 'd': { uint64_t v = tmp.xmm[0].lo; memcpy(inv->ret, &v, 8); inv->has_ret = 1; break; }
    case '{':
        if (sig.ret_struct.size <= 16) {
            memcpy(inv->ret, &tmp.gpr[OCERZ_RAX], 8);
            if (sig.ret_struct.size > 8)
                memcpy(inv->ret + 8, &tmp.gpr[OCERZ_RDX], 8);
            inv->has_ret = 1;
        }
        break;
    default: {
        uint64_t v = tmp.gpr[OCERZ_RAX];
        memcpy(inv->ret, &v, 8);
        inv->has_ret = 1;
        break;
    }
    }
}

/* The slow forwarding path of objc_msgSend: no method found for `sel`, so ask
 * -methodSignatureForSelector:, build an NSInvocation, send it
 * -forwardInvocation:, and hand the invocation's return value back as the
 * message's own result.  Returns 1 when handled. */
static int slow_forward_send(OcerzCPU *cpu, uint64_t recv, uint64_t sel)
{
    if (!class_registration_ready())
        return 0;
    void *r = (void *)(uintptr_t)recv;
    void *cls = g_host.object_getClass(r);
    if (!cls)
        return 0;
    void *fsel = g_host.sel_registerName("forwardInvocation:");
    void *msel = g_host.sel_registerName("methodSignatureForSelector:");
    if (!fsel || !msel)
        return 0;
    if (!g_host.class_getInstanceMethod(cls, fsel))
        return 0;
    ensure_forwarding_classes();
    if (!g_ff_msig_cls)
        return 0;
    void *fn = find_host("_objc_msgSend");
    OcerzAbiSig sig;
    if (!fn || ocerz_abi_parse("p(ppp)", &sig) != 0)
        return 0;

    OcerzCPU tmp = *cpu;
    tmp.gpr[OCERZ_RDI] = recv;
    tmp.gpr[OCERZ_RSI] = (uint64_t)(uintptr_t)msel;
    tmp.gpr[OCERZ_RDX] = sel;
    uint64_t sr = tmp.rip, ss = tmp.gpr[OCERZ_RSP];
    if (ocerz_abi_perform(&sig, fn, &tmp) != OCERZ_STEP_OK)
        return 0;
    tmp.rip = sr; tmp.gpr[OCERZ_RSP] = ss;
    uint64_t sigobj = tmp.gpr[OCERZ_RAX];
    if (!sigobj || *(void **)(uintptr_t)sigobj != g_ff_msig_cls)
        return 0;
    struct ff_msig *ms = (struct ff_msig *)(uintptr_t)sigobj;
    if (!ms->types || ms->nargs < 2)
        return 0;

    struct ff_inv *inv = ff_inv_new(ms);
    if (!inv)
        return 0;
    inv->sel = sel;
    inv->target = r;
    inv->snap = *cpu;

    OcerzAbiSig vsig;
    if (ocerz_abi_parse("v(ppp)", &vsig) != 0) {
        free(inv->sig.types);
        free(inv);
        return 0;
    }
    tmp = *cpu;
    tmp.gpr[OCERZ_RDI] = recv;
    tmp.gpr[OCERZ_RSI] = (uint64_t)(uintptr_t)fsel;
    tmp.gpr[OCERZ_RDX] = (uint64_t)(uintptr_t)inv;
    sr = tmp.rip; ss = tmp.gpr[OCERZ_RSP];
    int rc = ocerz_abi_perform(&vsig, fn, &tmp);
    tmp.rip = sr; tmp.gpr[OCERZ_RSP] = ss;
    if (rc != OCERZ_STEP_OK) {
        free(inv->sig.types);
        free(inv);
        return 0;
    }

    /* copy the invocation's return value back as the original message's */
    if (inv->has_ret) {
        char r0 = inv->sig.ret[0];
        if (r0 == 'f') {
            uint32_t v = 0;
            memcpy(&v, inv->ret, 4);
            cpu->xmm[0].lo = v;
            cpu->xmm[0].hi = 0;
        } else if (r0 == 'd') {
            uint64_t v = 0;
            memcpy(&v, inv->ret, 8);
            cpu->xmm[0].lo = v;
            cpu->xmm[0].hi = 0;
        } else {
            uint64_t v = 0;
            memcpy(&v, inv->ret, 8);
            cpu->gpr[OCERZ_RAX] = v;
        }
    } else {
        cpu->gpr[OCERZ_RAX] = 0;
    }
    free(inv->sig.types);
    free(inv);
    return 1;
}

int ocerz_android_objc_msgsend_kind(OcerzCPU *cpu, int kind)
{
    if (!host_ready())
        return OCERZ_EUNSUP;

    int is_super = kind == 2 || kind == 3 || kind == 6 || kind == 7;
    int is_stret = kind == 4 || kind == 6 || kind == 7;
    int is_fpret = kind == 5;
    uint64_t recv = is_stret ? cpu->gpr[OCERZ_RSI] : cpu->gpr[OCERZ_RDI];
    uint64_t sel = is_stret ? cpu->gpr[OCERZ_RDX] : cpu->gpr[OCERZ_RSI];
    if (!recv)
        return OCERZ_STEP_OK;      /* nil receiver: objc_msgSend returns 0 */
    char notation[OCERZ_OBJC_NOTATION_MAX];
    OcerzAbiSig sig;
    int have = 0;
    if (is_super) {
        /* x86_64 objc_msgSendSuper_stret / Super2_stret put the hidden result
           pointer in rdi first, so the struct objc_super* is in rsi and the
           selector in rdx (the plain super sends have super in rdi, sel in rsi) */
        uint64_t sup = is_stret ? cpu->gpr[OCERZ_RSI] : cpu->gpr[OCERZ_RDI];
        if (!sup || !ocerz_addr_readable(sup + 16))
            return OCERZ_EUNSUP;
        uint64_t receiver = ocerz_ld(sup, 8);
        uint64_t start_cls = ocerz_ld(sup + 8, 8);
        if (!receiver || !start_cls)
            return OCERZ_STEP_OK;
        void *cls = (void *)(uintptr_t)start_cls;
        if (kind == 3 || kind == 7) {
            if (!g_host.class_getSuperclass)
                return OCERZ_EUNSUP;
            cls = g_host.class_getSuperclass(cls);
        }
        if (cls && sel && signature_for_class(cls, (void *)(uintptr_t)sel, notation,
                                              (int)sizeof notation) == 0)
            have = ocerz_abi_parse(notation, &sig) == 0;
    } else if (recv && sel &&
               message_signature((void *)(uintptr_t)recv, (void *)(uintptr_t)sel,
                                 notation, (int)sizeof notation) == 0) {
        have = ocerz_abi_parse(notation, &sig) == 0;
    }

    if (!have && kind == 1 && recv && sel) {
        uint64_t target = send_forwarding_target((void *)(uintptr_t)recv,
                                                 (void *)(uintptr_t)sel, cpu);
        if (target) {
            recv = target;
            cpu->gpr[OCERZ_RDI] = target;
            if (message_signature((void *)(uintptr_t)recv, (void *)(uintptr_t)sel,
                                  notation, (int)sizeof notation) == 0)
                have = ocerz_abi_parse(notation, &sig) == 0;
        }
    }

    if (!have && kind == 1 && recv && sel) {
        if (slow_forward_send(cpu, recv, sel) == 1)
            return OCERZ_STEP_OK;
    }

    if (!have) {
        /* No signature: call the host objc_msgSend under the generic signature
           (6 integer arguments, the result in rax).  Correct for the integer
           methods; a floating-point or structure-returning method needs its
           real encoding, which is what the path above is for. */
        if (is_stret)
            return OCERZ_EUNSUP;
        const char *gen = "l(LLLLLL)";
        if (ocerz_abi_parse(gen, &sig) != 0)
            return OCERZ_EUNSUP;
    }

    if (is_fpret && (!have || sig.ret != 'D')) {
        /* a fpret send whose method encoding is not readable: answer with a
           generic integer result (the caller will read ST0 garbage rather than
           nothing); x87 stack is left as it was. */
        const char *gen = "l(LLLLLL)";
        if (ocerz_abi_parse(gen, &sig) == 0)
            have = 1;
    }
    void *fn = find_host(kind == 2 || kind == 6 ? "_objc_msgSendSuper" :
                         kind == 3 || kind == 7 ? "_objc_msgSendSuper2" : "_objc_msgSend");
    if (!fn)
        return OCERZ_EUNSUP;

    uint64_t saved_rip = cpu->rip;
    uint64_t saved_rsp = cpu->gpr[OCERZ_RSP];
    int rc = ocerz_abi_perform(&sig, fn, cpu);
    cpu->rip = saved_rip;
    cpu->gpr[OCERZ_RSP] = saved_rsp;
    return rc;
}

int ocerz_android_objc_msgsend(OcerzCPU *cpu)
{
    return ocerz_android_objc_msgsend_kind(cpu, 1);
}

/* Register the Objective-C message bridge entry (the guest's objc_msgSend) in the bridge table, so an
   import of _objc_msgSend binds to it.  Called by ocerz_android_run when the host runtime has its
   reflection functions (the caller registered them on the bridge).  Returns the entry number or -1. */
int ocerz_android_bridge_register_msgsend(const char *name);
int ocerz_android_bridge_register_objc(const char *name, int kind);

int ocerz_android_exc_register(void);

int ocerz_android_objc_register(void)
{
    /* C++ / Objective-C exceptions need no ObjC runtime: register them first,
       so an image that throws still unwinds when no host runtime is present. */
    ocerz_android_exc_register();
    if (!host_ready())
        return -1;
    ensure_forwarding_classes();
    /* Always call: when the runtime has already registered _objc_msgSend as a plain function
       (its symbol table is registered in full before a run), this upgrades that entry into the
       dynamic one.  Returning early on the lookup was a bug: the guest kept the generic
       signature and ObjC messages with arguments or a float result came out wrong. */
    int n = ocerz_android_bridge_register_objc("_objc_msgSend", 1);
    ocerz_android_bridge_register_objc("_objc_msgSendSuper", 2);
    ocerz_android_bridge_register_objc("_objc_msgSendSuper2", 3);
    ocerz_android_bridge_register_objc("_objc_msgSend_stret", 4);
    /* the super forms of a large-structure return: x86_64 has a _stret entry
       for each of msgSendSuper and msgSendSuper2, and a program that calls a
       superclass method returning a big struct imports them (CGRect, NSRange,
       a struct from a superclass method).  Same registers as the stret send:
       rdi = hidden result pointer, rsi = struct objc_super*, rdx = sel. */
    ocerz_android_bridge_register_objc("_objc_msgSendSuper_stret", 6);
    ocerz_android_bridge_register_objc("_objc_msgSendSuper2_stret", 7);
    /* _objc_msgSend_fpret: an Objective-C method returning long double.  On
       x86_64 the result comes back on the x87 stack, and the ABI engine's D
       class writes it there (ocerz_abi_write_result).  The send's arguments
       are the ordinary ones (recv, sel, ...), so it is an ordinary send whose
       method encoding says D; kind 5. */
    ocerz_android_bridge_register_objc("_objc_msgSend_fpret", 5);
    return n;
}

/* Rewrite the __objc_selrefs of the image at `path` to the host runtime's
   interned selector pointers (sel_registerName of each name), so a selector the
   guest computed and one the host runtime holds compare equal by address.
   Returns the number of rewrites, or 0 when the image has no selrefs. */
/* Rewrite the __objc_selrefs of the image at `path` to the host runtime's interned selector
   pointers (sel_registerName of each name), so a selector the guest computed and one the host
   runtime holds compare equal by address (a selector is compared by address by the runtime).

   The image has been loaded already (ocerz_load_image): its sections are at img and the file's
   section headers are read here again.  Only the pointer slots change; the names stay where the
   image put them.

   Returns the number of pointers rewritten; 0 when the image has no __objc_selrefs or the host
   runtime's sel_registerName was not registered. */
int ocerz_android_objc_fix_selrefs(const char *path, uint64_t slide)
{
    if (!path || !host_ready() || !g_host.sel_registerName)
        return 0;

    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return 0;
    uint64_t slice = 0;
    struct mach_header_64 mh;
    if (ocerz_macho_slice_off(fd, &slice) != OCERZ_OK ||
        pread(fd, &mh, sizeof mh, (off_t)slice) != (ssize_t)sizeof mh || mh.magic != 0xfeedfacfu)
        { close(fd); return 0; }

    int rewritten = 0;
    uint8_t *cmds = (uint8_t *)malloc(mh.sizeofcmds);
    if (!cmds) { close(fd); return 0; }
    if (pread(fd, cmds, mh.sizeofcmds, (off_t)(slice + sizeof mh)) != (ssize_t)mh.sizeofcmds) {
        free(cmds); close(fd); return 0;
    }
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
            uint32_t so = at + (uint32_t)sizeof(struct segment_command_64);
            for (uint32_t k = 0; k < sc.nsects && so + sizeof(struct section_64) <= at + cmdsize;
                 k++, so += sizeof(struct section_64)) {
                struct section_64 s;
                memcpy(&s, cmds + so, sizeof s);
                if (s.sectname[0] == '\0' || strncmp(s.sectname, "__objc_selrefs", 15) != 0)
                    continue;
                uint64_t base = s.addr + slide;
                for (uint64_t off = 0; off + 8 <= s.size; off += 8) {
                    uint64_t slot = base + off;
                    if (!ocerz_addr_readable(slot))
                        break;
                    uint64_t name = ocerz_ld(slot, 8);
                    if (!name || !ocerz_addr_readable(name))
                        continue;
                    const char *sname = (const char *)ocerz_g2h(name);
                    void *sel = g_host.sel_registerName(sname);
                    if (sel) {
                        ocerz_st(slot, 8, (uint64_t)(uintptr_t)sel);
                        rewritten++;
                    }
                }
            }
        }
        at += cmdsize;
    }
    free(cmds);
    close(fd);
    return rewritten;
}

/* The address+size of one section of the image at `path`, or -1 when absent. */
static int objc_find_section(const char *path, const char *want, uint64_t *addr, uint64_t *size)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    uint64_t slice = 0;
    struct mach_header_64 mh;
    if (ocerz_macho_slice_off(fd, &slice) != OCERZ_OK ||
        pread(fd, &mh, sizeof mh, (off_t)slice) != (ssize_t)sizeof mh || mh.magic != 0xfeedfacfu) {
        close(fd);
        return -1;
    }
    uint8_t *cmds = (uint8_t *)malloc(mh.sizeofcmds);
    if (!cmds) { close(fd); return -1; }
    if (pread(fd, cmds, mh.sizeofcmds, (off_t)(slice + sizeof mh)) != (ssize_t)mh.sizeofcmds) {
        free(cmds); close(fd); return -1;
    }
    int found = -1;
    uint32_t at = 0;
    for (uint32_t i = 0; i < mh.ncmds && found < 0; i++) {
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
                if (strncmp(s.sectname, want, sizeof s.sectname) == 0) {
                    *addr = s.addr;
                    *size = s.size;
                    found = 0;
                    break;
                }
            }
        }
        at += cmdsize;
    }
    free(cmds);
    close(fd);
    return found;
}

/* Add the protocols named in a guest protocol_list_t to `host_cls`.  A guest
 * protocol_t starts with isa (word 0) then the name pointer (word 1), which is
 * the layout the host runtime's RawObjcProtocol expects too; in identity mode
 * the guest's own protocol_t is a pointer the host can read, so it goes to
 * class_addProtocol as it is (the host copies nothing and only reads the
 * name word and any adopted list).  In non-identity mode the name string is
 * copied into host memory first. */
static int g_proto_added;
static const char *objc_guest_string(uint64_t gaddr);

static void objc_add_protocols(void *host_cls, uint64_t list_addr)
{
    if (!host_cls || !list_addr || !g_host.class_addProtocol)
        return;
    if (!ocerz_addr_readable(list_addr))
        return;
    uint64_t count = ocerz_ld(list_addr, 8);
    if (count > 4096)
        count = 4096;
    for (uint64_t i = 0; i < count; i++) {
        uint64_t p = ocerz_ld(list_addr + 8 + i * 8, 8);
        if (!p)
            continue;
        /* the protocol object itself: identity mode passes it straight through;
         * otherwise (guest arena != host addresses) the host sees its copy */
        if (ocerz_g2h(p) == (void *)(uintptr_t)p) {
            if (g_host.class_addProtocol(host_cls, (void *)(uintptr_t)p))
                g_proto_added++;
        } else {
            const char *name = objc_guest_string(ocerz_ld(p + 8, 8));
            if (!name || !*name)
                continue;
            void *proto = g_host.objc_getProtocol ? g_host.objc_getProtocol(name) : NULL;
            if (!proto) {
                static char *(*keep)[256];
                (void)keep;
                continue;
            }
            if (g_host.class_addProtocol(host_cls, proto))
                g_proto_added++;
        }
    }
}

/* ---- guest classes -------------------------------------------------------
   An x86_64 image's own Objective-C classes live in its __objc_classlist:
   class_t -> class_ro_t -> name / instance methods / ivars.  The host runtime
   does not know them until they are recreated with objc_allocateClassPair and
   class_addMethod.  A method IMP is x86 code, so it is handed to the host as an
   ABI callback trampoline (ocerz_abi_callback_intern) rather than as a raw
   pointer.  The host class pointer is kept in a raw-class map so a guest
   subclass can find its host superclass. */

struct objc_class_entry {
    uint64_t raw;
    int state;       /* 0 unvisited, 1 visiting, 2 done */
    void *host;
};

static const char *objc_guest_string(uint64_t gaddr)
{
    if (!gaddr || !ocerz_addr_readable(gaddr))
        return NULL;
    return (const char *)ocerz_g2h(gaddr);
}

/* Recreate one guest method list on a host class or metaclass.  `replace`
 * uses class_replaceMethod: a category's method overrides the class's own of
 * the same name and is added when the class has none, as natively. */
static void objc_register_method_list_ex(void *host_cls, uint64_t list_addr, int replace)
{
    if (!host_cls || !list_addr || !ocerz_addr_readable(list_addr))
        return;
    uint32_t entsize_flags = (uint32_t)ocerz_ld(list_addr, 4);
    uint32_t count = (uint32_t)ocerz_ld(list_addr + 4, 4);
    uint32_t entsize = entsize_flags & ~3u;
    if (entsize < 24u)
        entsize = 24u;
    if (count > 4096u)
        count = 4096u;
    for (uint32_t i = 0; i < count; i++) {
        uint64_t entry = list_addr + 8 + (uint64_t)i * entsize;
        if (!ocerz_addr_readable(entry + 24))
            break;
        const char *name = objc_guest_string(ocerz_ld(entry, 8));
        const char *types = objc_guest_string(ocerz_ld(entry + 8, 8));
        uint64_t imp = ocerz_ld(entry + 16, 8);
        if (!name || !*name || !types || !*types || !imp)
            continue;
        void *sel = g_host.sel_registerName(name);
        if (!sel)
            continue;
        char notation[OCERZ_OBJC_NOTATION_MAX];
        if (ocerz_android_objc_notation(types, notation, sizeof notation, NULL) != 0)
            continue;
        void *callback = ocerz_abi_callback_intern(imp, notation);
        if (!callback)
            continue;
        if (replace && g_host.class_replaceMethod)
            g_host.class_replaceMethod(host_cls, sel, callback, types);
        else
            g_host.class_addMethod(host_cls, sel, callback, types);
        oc_type_remember(host_cls, sel, types);
    }
}

static void objc_register_method_list(void *host_cls, uint64_t list_addr)
{
    objc_register_method_list_ex(host_cls, list_addr, 0);
}

/* Recreate the guest's ivars, skipping isa (the host class already has one). */
static void objc_register_ivars(void *host_cls, uint64_t list_addr)
{
    if (!host_cls || !g_host.class_addIvar || !list_addr || !ocerz_addr_readable(list_addr))
        return;
    uint32_t entsize_flags = (uint32_t)ocerz_ld(list_addr, 4);
    uint32_t count = (uint32_t)ocerz_ld(list_addr + 4, 4);
    uint32_t entsize = entsize_flags & ~3u;
    if (entsize < 32u)
        entsize = 32u;
    if (count > 4096u)
        count = 4096u;
    for (uint32_t i = 0; i < count; i++) {
        uint64_t entry = list_addr + 8 + (uint64_t)i * entsize;
        if (!ocerz_addr_readable(entry + 32))
            break;
        const char *name = objc_guest_string(ocerz_ld(entry + 8, 8));
        const char *type = objc_guest_string(ocerz_ld(entry + 16, 8));
        uint32_t align = (uint32_t)ocerz_ld(entry + 24, 4);
        uint32_t size = (uint32_t)ocerz_ld(entry + 28, 4);
        if (!name || !*name || strcmp(name, "isa") == 0)
            continue;
        g_host.class_addIvar(host_cls, name, size, (uint8_t)align, type);
    }
}

static int objc_class_index(const struct objc_class_entry *entries, int n, uint64_t raw)
{
    for (int i = 0; i < n; i++)
        if (entries[i].raw == raw)
            return i;
    return -1;
}

static int objc_register_categories(const char *path, uint64_t slide,
                                    struct objc_class_entry *entries, int n);

static void *objc_register_one_class(struct objc_class_entry *entries, int n, int idx)
{
    struct objc_class_entry *e = &entries[idx];
    if (e->state == 2)
        return e->host;
    if (e->state == 1)
        return NULL;
    e->state = 1;

    uint64_t raw = e->raw;
    if (!raw || !ocerz_addr_readable(raw + 40))
        return NULL;
    uint64_t data = ocerz_ld(raw + 32, 8) & ~7ULL;
    if (!data || !ocerz_addr_readable(data + 72))
        return NULL;
    uint32_t flags = (uint32_t)ocerz_ld(data, 4);
    uint64_t name_ptr = ocerz_ld(data + 24, 8);
    uint64_t methods = ocerz_ld(data + 32, 8);
    uint64_t ivars = ocerz_ld(data + 48, 8);
    const char *name = objc_guest_string(name_ptr);
    if (!name || !*name)
        return NULL;

    uint64_t raw_super = ocerz_ld(raw + 8, 8);
    void *host_super = NULL;
    if (raw_super) {
        int super_idx = objc_class_index(entries, n, raw_super);
        if (super_idx >= 0)
            host_super = objc_register_one_class(entries, n, super_idx);
        else
            host_super = (void *)(uintptr_t)raw_super;   /* bound host class */
    } else if (!(flags & 2u)) {
        /* Non-root with an unbound superclass: fall back to the host NSObject. */
        const void *ns = ocerz_android_bridge_lookup_data("_OBJC_CLASS_$_NSObject");
        if (ns)
            host_super = (void *)(uintptr_t)ns;
    }

    void *host = g_host.objc_allocateClassPair(host_super, name, 0);
    if (!host)
        return NULL;
    objc_register_ivars(host, ivars);
    objc_register_method_list(host, methods);

    uint64_t meta_raw = ocerz_ld(raw, 8);
    if (meta_raw && ocerz_addr_readable(meta_raw + 40)) {
        uint64_t meta_data = ocerz_ld(meta_raw + 32, 8) & ~7ULL;
        if (meta_data && ocerz_addr_readable(meta_data + 72)) {
            void *meta = g_host.object_getClass(host);
            if (meta && meta != host)
                objc_register_method_list(meta, ocerz_ld(meta_data + 32, 8));
        }
    }
    g_host.objc_registerClassPair(host);
    {
        uint64_t protos = ocerz_ld(data + 40, 8);
        if (protos)
            objc_add_protocols(host, protos);
    }
    e->host = host;
    e->state = 2;
    return host;
}

/* Apply the image's categories (__objc_catlist, then __objc_catlist2) to the
 * host classes they name: each instance method is class_replaceMethod on the
 * class (adds when missing, overrides the class's own when present, as
 * natively), class methods on the metaclass, and protocols through
 * class_addProtocol.  The category's class word is either a guest class that
 * the classlist pass just registered (matching a raw address in `entries`) or a
 * bound host class object, passed straight to the runtime.  `entries` is the
 * classlist table from the caller, still alive. */
/* Run the guest's +load methods: what the image's __objc_nlclslist names (the
 * classes with a +load, since the compiler leaves classes that have none out
 * of that list), then the categories __objc_nlcatlist names.  The runtime
 * calls +load only for images dyld loaded, and the guest's x86 IMPs can be run
 * through ocerz_vm_call now that the stack exists.  Nothing in the guest has
 * run yet, so each method is entered the way the runtime enters it: receiver
 * in rdi, selector in rsi, and the method's own IMP found in its method list
 * (the class's, never a category's; a category's +load is on the category). */
static int g_loads_ran;
static void objc_run_one_load(OcerzVM *vm, uint64_t imp, void *recv, void *sel)
{
    if (!vm || !imp)
        return;
    uint64_t args[2] = { (uint64_t)(uintptr_t)recv, (uint64_t)(uintptr_t)sel };
    ocerz_vm_call(vm, imp, args, 2, vm->stack_hi);
}

static uint64_t objc_find_method_imp(uint64_t list_addr, const char *want, uint64_t *types_out)
{
    if (!list_addr || !ocerz_addr_readable(list_addr))
        return 0;
    uint32_t entsize_flags = (uint32_t)ocerz_ld(list_addr, 4);
    uint32_t count = (uint32_t)ocerz_ld(list_addr + 4, 4);
    uint32_t entsize = entsize_flags & ~3u;
    if (entsize < 24u)
        entsize = 24u;
    if (count > 4096u)
        count = 4096u;
    for (uint32_t i = 0; i < count; i++) {
        uint64_t e = list_addr + 8 + (uint64_t)i * entsize;
        if (!ocerz_addr_readable(e + 24))
            break;
        const char *name = objc_guest_string(ocerz_ld(e, 8));
        if (name && strcmp(name, want) == 0) {
            if (types_out)
                *types_out = ocerz_ld(e + 8, 8);
            return ocerz_ld(e + 16, 8);
        }
    }
    return 0;
}

/* Run the +load methods of the classes in __objc_nlclslist and the categories
 * in __objc_nlcatlist.  `entries` maps the classlist raw addresses to host
 * classes.  Returns the number run, or 0 when the image has no such section. */
int ocerz_android_objc_run_loads(const char *path, uint64_t slide)
{
    if (g_loads_ran || !path)
        return 0;
    OcerzVM *vm = (OcerzVM *)ocerz_android_vm();
    if (!vm || !host_ready())
        return 0;
    g_loads_ran = 1;
    int ran = 0;
    void *sel = g_host.sel_registerName ? g_host.sel_registerName("load") : NULL;
    if (!sel)
        return 0;
    /* classes: __objc_nlclslist holds pointers to the class objects; the +load
       IMP is in class_ro_t -> base_methods (offset 32), the same layout as the
       class registrar reads. */
    uint64_t addr = 0, size = 0;
    if (objc_find_section(path, "__objc_nlclslist", &addr, &size) == 0 && size >= 8) {
        addr += slide;
        for (uint64_t off = 0; off + 8 <= size; off += 8) {
            uint64_t raw = ocerz_ld(addr + off, 8);
            if (!raw || !ocerz_addr_readable(raw + 40))
                continue;
            uint64_t data = ocerz_ld(raw + 32, 8) & ~7ULL;
            if (!data || !ocerz_addr_readable(data + 80))
                continue;
            uint64_t imp = objc_find_method_imp(ocerz_ld(data + 32, 8), "load", NULL);
            if (!imp) {
                uint64_t meta = ocerz_ld(raw, 8);
                if (meta && ocerz_addr_readable(meta + 40)) {
                    uint64_t md = ocerz_ld(meta + 32, 8) & ~7ULL;
                    if (md && ocerz_addr_readable(md + 80))
                        imp = objc_find_method_imp(ocerz_ld(md + 32, 8), "load", NULL);
                }
            }
            if (imp) {
                objc_run_one_load(vm, imp, (void *)(uintptr_t)raw, sel);
                ran++;
            }
        }
    }
    /* categories: __objc_nlcatlist holds pointers to category_t; a category's
       +load is in its class_methods (offset 24) list. */
    addr = 0; size = 0;
    if (objc_find_section(path, "__objc_nlcatlist", &addr, &size) == 0 && size >= 8) {
        addr += slide;
        for (uint64_t off = 0; off + 8 <= size; off += 8) {
            uint64_t cat = ocerz_ld(addr + off, 8);
            if (!cat || !ocerz_addr_readable(cat + 56))
                continue;
            uint64_t classm = ocerz_ld(cat + 24, 8);
            uint64_t imp = objc_find_method_imp(classm, "load", NULL);
            if (imp) {
                objc_run_one_load(vm, imp, (void *)(uintptr_t)ocerz_ld(cat + 8, 8), sel);
                ran++;
            }
        }
    }
    return ran;
}

static int objc_register_categories(const char *path, uint64_t slide,
                                    struct objc_class_entry *entries, int n)
{
    static const char *names[2] = { "__objc_catlist", "__objc_catlist2" };
    int applied = 0;
    for (int ni = 0; ni < 2; ni++) {
        uint64_t addr = 0, size = 0;
        if (objc_find_section(path, names[ni], &addr, &size) != 0 || size < 8)
            continue;
        addr += slide;
        for (uint64_t off = 0; off + 8 <= size; off += 8) {
            uint64_t cat = ocerz_ld(addr + off, 8);
            if (!cat || !ocerz_addr_readable(cat + 48))
                continue;
            uint64_t cls_raw = ocerz_ld(cat + 8, 8);
            if (!cls_raw)
                continue;
            void *cls = NULL;
            int idx = objc_class_index(entries, n, cls_raw);
            if (idx >= 0)
                cls = entries[idx].host;
            else
                cls = (void *)(uintptr_t)cls_raw;   /* bound host class */
            if (!cls)
                continue;
            uint64_t inst = ocerz_ld(cat + 16, 8);
            uint64_t clasp = ocerz_ld(cat + 24, 8);
            uint64_t protos = ocerz_ld(cat + 32, 8);
            uint64_t props = ocerz_ld(cat + 40, 8);
            (void)props;
            if (inst)
                objc_register_method_list_ex(cls, inst, 1);
            if (clasp) {
                void *meta = g_host.object_getClass(cls);
                if (meta && meta != cls)
                    objc_register_method_list_ex(meta, clasp, 1);
            }
            if (protos)
                objc_add_protocols(cls, protos);
            applied++;
        }
    }
    return applied;
}

/* Recreate every guest class in the image's __objc_classlist in the host
   runtime.  Returns the number of classes registered, or 0 when there is no
   classlist / the host class APIs were not registered. */

/* Rewrite the image's __objc_protorefs words (what @protocol(...) compiles to)
 * to the host protocol of the same name when the host runtime has one; the
 * guest's own protocol_t is left in place otherwise (in identity mode the
 * runtime has been handed that pointer through class_addProtocol). */
static int objc_fix_protorefs(const char *path, uint64_t slide)
{
    uint64_t addr = 0, size = 0;
    if (!g_host.objc_getProtocol || objc_find_section(path, "__objc_protorefs", &addr, &size) != 0 || size < 8)
        return 0;
    addr += slide;
    int fixed = 0;
    for (uint64_t off = 0; off + 8 <= size; off += 8) {
        uint64_t slot = addr + off;
        if (!ocerz_addr_readable(slot + 8))
            continue;
        uint64_t g = ocerz_ld(slot, 8);
        if (!g)
            continue;
        const char *name = objc_guest_string(ocerz_ld(g + 8, 8));
        if (!name || !*name)
            continue;
        void *host = g_host.objc_getProtocol(name);
        if (!host)
            continue;
        uint64_t w = (uint64_t)(uintptr_t)host;
        if (w != g) {
            uint64_t *p = (uint64_t *)ocerz_g2h(slot);
            *p = w;
            fixed++;
        }
    }
    return fixed;
}

int ocerz_android_objc_register_classes(const char *path, uint64_t slide)
{
    if (!path || !class_registration_ready())
        return 0;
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

    struct { uint64_t addr, size; } lists[8];
    int nlists = 0;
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
            uint32_t so = at + (uint32_t)sizeof(struct segment_command_64);
            for (uint32_t k = 0; k < sc.nsects && so + sizeof(struct section_64) <= at + cmdsize;
                 k++, so += sizeof(struct section_64)) {
                struct section_64 s;
                memcpy(&s, cmds + so, sizeof s);
                if (strncmp(s.sectname, "__objc_classlist", sizeof s.sectname) == 0 &&
                    nlists < (int)(sizeof lists / sizeof lists[0])) {
                    lists[nlists].addr = s.addr + slide;
                    lists[nlists].size = s.size;
                    nlists++;
                }
            }
        }
        at += cmdsize;
    }
    free(cmds);
    close(fd);
    if (nlists == 0)
        return 0;

    int cap = 0;
    for (int i = 0; i < nlists; i++)
        cap += (int)(lists[i].size / 8);
    if (cap <= 0)
        return 0;
    struct objc_class_entry *entries = (struct objc_class_entry *)calloc((size_t)cap, sizeof *entries);
    if (!entries)
        return 0;
    int n = 0;
    for (int li = 0; li < nlists; li++) {
        uint64_t nptr = lists[li].size / 8;
        for (uint64_t j = 0; j < nptr && n < cap; j++) {
            uint64_t raw = ocerz_ld(lists[li].addr + j * 8, 8);
            if (raw)
                entries[n++].raw = raw;
        }
    }
    int registered = 0;
    for (int i = 0; i < n; i++)
        if (objc_register_one_class(entries, n, i))
            registered++;
    objc_register_categories(path, slide, entries, n);
    objc_fix_protorefs(path, slide);
    free(entries);
    return registered;
}

