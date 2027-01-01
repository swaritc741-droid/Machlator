/*
 * Android/Linux compatibility shims for the macOS-only APIs the AArchX JIT
 * uses.  Only included when __APPLE__ is not defined, so the macOS build is
 * unchanged.
 */
#ifndef OCERZ_ANDROID_COMPAT_H
#define OCERZ_ANDROID_COMPAT_H

#if !defined(__APPLE__)

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <pthread.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <sys/mman.h>
#include <stdlib.h>
#include <sys/vfs.h>

/* ---- JIT write protection: Apple's per-thread W^X toggle ---------------- */
static inline void pthread_jit_write_protect_np(int enabled) { (void)enabled; }
static inline int pthread_jit_is_ram(void) { return 0; }

#ifndef MAP_JIT
#define MAP_JIT 0
#endif

/* ---- instruction cache maintenance --------------------------------------- */
static inline void sys_icache_invalidate(const void *start, size_t len)
{
    __builtin___clear_cache((char *)start, (char *)start + len);
}

/* ---- time ---------------------------------------------------------------- */
#ifndef CLOCK_UPTIME_RAW
#define CLOCK_UPTIME_RAW CLOCK_MONOTONIC
#endif

static inline uint64_t clock_gettime_nsec_np(clockid_t clock_id)
{
    struct timespec ts;
    if (clock_gettime(clock_id, &ts) != 0)
        return 0;
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* ---- thread id ----------------------------------------------------------- */
static inline int pthread_threadid_np(void *thread, uint64_t *threadid)
{
    (void)thread;
    *threadid = (uint64_t)syscall(SYS_gettid);
    return 0;
}

/* ---- mach timebase ---- */
typedef struct {
    uint32_t numer;
    uint32_t denom;
} mach_timebase_info_data_t;
/* nanoseconds of one tick of cntvct_el0, as a fraction */
static inline void ocerz_counter_ratio(uint32_t *numer, uint32_t *denom)
{
    uint64_t f, a = 1000000000, b;
    __asm__("mrs %0, cntfrq_el0" : "=r"(f));
    for (b = f ? f : 1; b;) {
        const uint64_t r = a % b;
        a = b;
        b = r;
    }
    *numer = (uint32_t)(1000000000 / a);
    *denom = (uint32_t)((f ? f : 1) / a);
}
static inline int mach_timebase_info(mach_timebase_info_data_t *info)
{
    info->numer = 1;
    info->denom = 1;
    return 0;
}

/* ---- replace clock_gettime_nsec_np(CLOCK_UPTIME_RAW) -------------- */
#define CLOCK_UPTIME_RAW_NS clock_gettime_nsec_np(CLOCK_UPTIME_RAW)

/* ---- mach thread info: used only for lock diagnosis; not on Android ---- */
typedef int thread_act_t;
typedef int thread_info_t;
typedef int mach_msg_type_number_t;
struct ocerz_timeval_us { long seconds; long microseconds; };
typedef struct { int run_state; int suspend_count; int flags; int cpu_usage; int sleep_time;
                 struct ocerz_timeval_us user_time, system_time; } thread_basic_info_data_t;
#define THREAD_BASIC_INFO 0
#define THREAD_BASIC_INFO_COUNT 1
#define KERN_SUCCESS 0
#define TH_STATE_RUNNING 1
#define TH_STATE_STOPPED 2
#define TH_STATE_WAITING 3
#define TH_STATE_UNINTERRUPTIBLE 4
#define TH_STATE_HALTED 5
static inline int thread_info(thread_act_t t, int flavor, thread_info_t out, mach_msg_type_number_t *n)
{ (void)t; (void)flavor; (void)out; (void)n; return -1; }

/* ---- mach_vm_read_overwrite: read host memory into a buffer -------------- */
typedef uint64_t mach_vm_address_t;
typedef uint64_t mach_vm_size_t;
typedef int mach_port_t;
#define KERN_SUCCESS 0
static inline mach_port_t mach_task_self(void) { return 0; }
size_t ocerz_safe_read(void *to, uint64_t from, size_t n);   /* src/mlr_mem.c */
static inline int mach_vm_read_overwrite(mach_port_t target, mach_vm_address_t src,
                                          mach_vm_size_t len, mach_vm_address_t dst, mach_vm_size_t *out)
{
    (void)target;
    const size_t got = ocerz_safe_read((void *)(uintptr_t)dst, src, (size_t)len);
    if (out) *out = got;
    return got == len ? 0 : 1;   /* a bad address is an error, not a fault */
}

/* ---- pthread_setname_np: Linux takes (thread, name), macOS takes (name) --- */
/* Declare Linux's 2-arg form first, then wrap the 1-arg macOS call. */
extern int pthread_setname_np(pthread_t, const char *);
static inline int ocerz_compat_setname(const char *name)
{
    return pthread_setname_np(pthread_self(), name);
}
#define pthread_setname_np(name) ocerz_compat_setname(name)

/* ---- dladdr / Dl_info --------------------------------------------------- */
/* glibc declares these only with _GNU_SOURCE; declare them here directly so
   the include order in the .c files does not matter. */
#if !defined(__BIONIC__)
typedef struct Dl_info {
    const char *dli_fname;
    void *dli_fbase;
    const char *dli_sname;
    void *dli_saddr;
} Dl_info;
extern int dladdr(const void *addr, Dl_info *info);
#endif

/* ---- Mach thread state (only used to inspect other threads) ------------- */
typedef int thread_state_t;
typedef struct { uint64_t __x[29]; uint64_t __fp; uint64_t __lr; uint64_t __sp; uint64_t __pc; uint64_t __cpsr; } arm_thread_state64_t;
#define ARM_THREAD_STATE64 0
#define ARM_THREAD_STATE64_COUNT 1
#define __darwin_arm_thread_state64_get_pc(st) ((st).__pc)
static inline int thread_suspend(thread_act_t t) { (void)t; return -1; }
static inline int thread_resume(thread_act_t t) { (void)t; return -1; }
static inline int thread_get_state(thread_act_t t, int flavor, thread_state_t out, mach_msg_type_number_t *n)
{ (void)t; (void)flavor; (void)out; (void)n; return -1; }

/* ---- pthread_cond_timedwait_relative_np: relative timeout, Linux has only
   the absolute one (pthread_cond_timedwait).  Convert to absolute once. ---- */
static inline int pthread_cond_timedwait_relative_np(pthread_cond_t *c, pthread_mutex_t *m,
                                                     const struct timespec *rel)
{
    struct timespec abs;
    clock_gettime(CLOCK_REALTIME, &abs);
    abs.tv_sec += rel->tv_sec;
    abs.tv_nsec += rel->tv_nsec;
    if (abs.tv_nsec >= 1000000000L) { abs.tv_sec++; abs.tv_nsec -= 1000000000L; }
    return pthread_cond_timedwait(c, m, &abs);
}

/* ---- sysctl KERN_PROC: the JIT asks whether a pid is still alive --------- */
struct ocerz_kp_proc { struct timeval p_starttime; };
struct kinfo_proc { struct ocerz_kp_proc kp_proc; };
#define CTL_KERN 0
#define KERN_PROC 0
#define KERN_PROC_PID 0
static inline int sysctl(const int *name, unsigned namelen, void *oldp, size_t *oldlenp,
                         const void *newp, size_t newlen)
{
    (void)name; (void)namelen; (void)oldp; (void)oldlenp; (void)newp; (void)newlen;
    return -1;
}

/* ---- minherit: macOS VM inheritance across fork; Linux has no equivalent
   (COW is the default), so treat it as a no-op. ----------------------------- */
#define VM_INHERIT_COPY 0
#define VM_INHERIT_NONE 1
static inline int minherit(void *addr, size_t len, int inherit)
{ (void)addr; (void)len; (void)inherit; return 0; }

/* ---- sysctlbyname ------------------------------------------------------- *
 * mem.c fills the commpage's CPU count, memory size and boot time from these
 * names; a stub answering -1 left those zero, so a program that sized itself
 * from the commpage (a thread pool, a cache) saw 0 CPUs.  The four names mem.c
 * asks for are answered from Linux's own sources; anything else is -1. */
static inline int sysctlbyname(const char *name, void *oldp, size_t *oldlenp,
                               void *newp, size_t newlen)
{
    (void)newp; (void)newlen;
    if (!name || !oldlenp)
        return -1;
    if (strcmp(name, "hw.logicalcpu_max") == 0 || strcmp(name, "hw.activecpu") == 0 ||
        strcmp(name, "hw.physicalcpu_max") == 0) {
        long n = sysconf(_SC_NPROCESSORS_ONLN);
        if (n <= 0)
            return -1;
        if (!oldp) { *oldlenp = sizeof(int); return 0; }
        if (*oldlenp < sizeof(int)) { *oldlenp = sizeof(int); return -1; }
        int v = (int)n;
        memcpy(oldp, &v, sizeof v);
        *oldlenp = sizeof v;
        return 0;
    }
    if (strcmp(name, "hw.memsize") == 0) {
        long p = sysconf(_SC_PHYS_PAGES), ps = sysconf(_SC_PAGESIZE);
        if (p <= 0 || ps <= 0)
            return -1;
        uint64_t v = (uint64_t)p * (uint64_t)ps;
        if (!oldp) { *oldlenp = sizeof v; return 0; }
        if (*oldlenp < sizeof v) { *oldlenp = sizeof v; return -1; }
        memcpy(oldp, &v, sizeof v);
        *oldlenp = sizeof v;
        return 0;
    }
    if (strcmp(name, "kern.boottime") == 0) {
        struct timespec up;
        if (clock_gettime(CLOCK_BOOTTIME, &up) != 0)
            return -1;
        struct timeval now;
        if (gettimeofday(&now, NULL) != 0)
            return -1;
        struct timeval bt;
        bt.tv_sec = now.tv_sec - up.tv_sec;
        bt.tv_usec = now.tv_usec - up.tv_nsec / 1000;
        if (bt.tv_usec < 0) { bt.tv_sec--; bt.tv_usec += 1000000; }
        if (!oldp) { *oldlenp = sizeof bt; return 0; }
        if (*oldlenp < sizeof bt) { *oldlenp = sizeof bt; return -1; }
        memcpy(oldp, &bt, sizeof bt);
        *oldlenp = sizeof bt;
        return 0;
    }
    return -1;
}

/* ---- misc Mach types ---------------------------------------------------- */
typedef int kern_return_t;
#ifndef KERN_FAILURE
#define KERN_FAILURE 5
#endif
#ifndef KERN_NOT_SUPPORTED
#define KERN_NOT_SUPPORTED 46
#endif
typedef uint64_t mach_vm_size_t_dummy;
static inline kern_return_t mach_vm_deallocate(mach_port_t target, uint64_t addr, uint64_t size)
{ (void)target; (void)addr; (void)size; return 0; }
static inline kern_return_t mach_vm_protect(mach_port_t target, uint64_t addr, uint64_t size, int set_max, int prot)
{ (void)target; (void)addr; (void)size; (void)set_max; (void)prot; return 0; }
static inline uint64_t mach_absolute_time(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* ---- memset_pattern4 / memset_pattern8 (macOS) ------------------------- */
static inline void memset_pattern4(void *dst, const void *pat, size_t len)
{
    const uint32_t v = *(const uint32_t *)pat;
    for (size_t i = 0; i < len / 4; i++) ((uint32_t *)dst)[i] = v;
}
static inline void memset_pattern8(void *dst, const void *pat, size_t len)
{
    const uint64_t v = *(const uint64_t *)pat;
    for (size_t i = 0; i < len / 8; i++) ((uint64_t *)dst)[i] = v;
}

/* ---- mach_vm_allocate with VM_FLAGS_FIXED -> mmap MAP_FIXED_NOREPLACE ---- */
#ifndef VM_FLAGS_FIXED
#define VM_FLAGS_FIXED 0
#endif
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
static inline int mach_vm_allocate(mach_port_t target, mach_vm_address_t *addr, 
                                   mach_vm_size_t size, int flags)
{
    (void)target;
    void *p = mmap((void *)(uintptr_t)*addr, (size_t)size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (p == MAP_FAILED) return -1;
    *addr = (mach_vm_address_t)(uintptr_t)p;
    return 0;
}

/* ---- vm_region_recurse: not needed on Linux ---------------------------- */
typedef int natural_t;
typedef struct { int protection; } vm_region_submap_short_info_data_64_t;
typedef void *vm_region_recurse_info_t;
#define VM_REGION_SUBMAP_SHORT_INFO_COUNT_64 1
static inline int mach_vm_region_recurse(mach_port_t target, mach_vm_address_t *addr,
                                         mach_vm_size_t *size, natural_t *depth,
                                         vm_region_recurse_info_t info, mach_msg_type_number_t *cnt)
{ (void)target; (void)addr; (void)size; (void)depth; (void)info; (void)cnt; return -1; }
#define vm_region_recurse_info_t vm_region_recurse_info_t

/* ---- mach_vm_remap (pin alias): the low-address shadow that pins the guest
   at fixed low addresses; not used on Linux/Android because ocerz_low_base is
   0 there.  A no-op makes pin_alias() return 0. -------------------------- */
typedef int vm_prot_t;
#ifndef VM_FLAGS_OVERWRITE
#define VM_FLAGS_OVERWRITE 0
#endif
#ifndef VM_INHERIT_DEFAULT
#define VM_INHERIT_DEFAULT 0
#endif
#ifndef FALSE
#define FALSE 0
#endif
typedef int vm_region_recurse_info_t_dummy;
static inline kern_return_t mach_vm_remap(mach_port_t target, mach_vm_address_t *dst,
                                          mach_vm_size_t size, int align, int flags,
                                          mach_port_t src, mach_vm_address_t src_addr,
                                          int copy, vm_prot_t *cur, vm_prot_t *max,
                                          int inherit)
{ (void)target; (void)dst; (void)size; (void)align; (void)flags; (void)src; (void)src_addr;
  (void)copy; (void)cur; (void)max; (void)inherit; return -1; }

#define VM_PROT_READ 1
#define VM_PROT_WRITE 2
#define VM_PROT_EXECUTE 4
typedef int vm_region_info_t;
typedef struct { int protection; int max_protection; } vm_region_basic_info_data_64_t;
#define VM_REGION_BASIC_INFO_COUNT_64 1
#define VM_REGION_BASIC_INFO_64 0
#define MACH_PORT_NULL 0
static inline int mach_vm_region(mach_port_t target, mach_vm_address_t *addr, mach_vm_size_t *size,
                                 int flavor, vm_region_info_t info, mach_msg_type_number_t *cnt,
                                 mach_port_t *obj)
{ (void)target; (void)addr; (void)size; (void)flavor; (void)info; (void)cnt; (void)obj; return -1; }

/* ==== Mach-O format definitions (pure format constants, no OS API) ==== */
#ifndef OCERZ_MACHO_FORMAT_H
#define OCERZ_MACHO_FORMAT_H
#include <stdint.h>
#define FAT_MAGIC        0xcafebabeu
#define FAT_CIGAM        0xbebafecau
#define FAT_MAGIC_64     0xcafebabfu
#define FAT_CIGAM_64     0xbfbafecau
typedef int cpu_type_t;
typedef int cpu_subtype_t;
#define CPU_TYPE_X86_64  0x01000007
#define CPU_TYPE_ARM64   0x0100000cu
#define MH_MAGIC_64      0xfeedfacfu
#define MH_CIGAM_64      0xcffaedfeu
#define MH_EXECUTE       0x2u
#define MH_DYLIB         0x6u
#define MH_DYLINKER      0x7u
#define MH_PIE           0x200000u
#define LC_SEGMENT_64    0x19u
#define LC_MAIN          0x80000028u
#define LC_UNIXTHREAD    0x5u
#define LC_UUID          0x1bu
#define LC_LOAD_DYLIB    0xcu
#define LC_LOAD_DYLINKER 0xeu
struct fat_header { uint32_t magic; uint32_t nfat_arch; };
struct fat_arch { uint32_t cputype, cpusubtype; uint32_t offset, size, align; };
struct fat_arch_64 { uint32_t cputype, cpusubtype; uint64_t offset, size; uint32_t align, reserved; };
struct mach_header_64 { uint32_t magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, reserved; };
struct load_command { uint32_t cmd, cmdsize; };
struct segment_command_64 { uint32_t cmd, cmdsize; char segname[16]; uint64_t vmaddr, vmsize, fileoff, filesize;
                            uint32_t maxprot, initprot, nsects, flags; };
struct entry_point_command { uint32_t cmd, cmdsize; uint64_t entryoff, stacksize; };
struct thread_command { uint32_t cmd, cmdsize; };
struct uuid_command { uint32_t cmd, cmdsize; uint8_t uuid[16]; };
#endif

/* ---- pthread_mach_thread_np / macOS QoS --------------------------------- */
#define QOS_CLASS_USER_INITIATED 0
#define QOS_CLASS_USER_INTERACTIVE 1
static inline int pthread_mach_thread_np(pthread_t thread) { (void)thread; return 0; }
static inline int pthread_set_qos_class_self_np(int qos_class, int relative_priority)
{ (void)qos_class; (void)relative_priority; return 0; }
static inline uint64_t arm_thread_state64_get_pc(const arm_thread_state64_t st)
{ return st.__pc; }

/* ---- os_unfair_lock -> pthread_mutex -------------------------------------- */
typedef pthread_mutex_t os_unfair_lock;
#define OS_UNFAIR_LOCK_INIT PTHREAD_MUTEX_INITIALIZER
static inline void os_unfair_lock_lock(os_unfair_lock *l) { pthread_mutex_lock(l); }
static inline void os_unfair_lock_unlock(os_unfair_lock *l) { pthread_mutex_unlock(l); }
static inline int os_unfair_lock_trylock(os_unfair_lock *l) { return pthread_mutex_trylock(l); }

/* ---- compression.h (LZ4 raw) --------------------------------------------- */
#define COMPRESSION_LZ4 0x100
#define COMPRESSION_LZ4_RAW 0x101
static inline size_t compression_decode_scratch_buffer_size(int alg) { (void)alg; return 0; }
/* Machlator: src/mlr_store.c has them (they answered 0 here, and every record was kept unpacked) */
size_t ocerz_lz4_pack_scratch(void);
size_t ocerz_lz4_pack(uint8_t *to, size_t room, const uint8_t *from, size_t n, void *scratch);
size_t ocerz_lz4_unpack(uint8_t *to, size_t room, const uint8_t *from, size_t n);
static inline size_t compression_encode_scratch_buffer_size(int alg) { (void)alg; return ocerz_lz4_pack_scratch(); }
static inline size_t compression_encode_buffer(uint8_t *dst, size_t dstlen, const uint8_t *src,
                                               size_t srclen, void *scratch, int alg)
{ (void)alg; return ocerz_lz4_pack(dst, dstlen, src, srclen, scratch); }
static inline size_t compression_decode_buffer(uint8_t *dst, size_t dstlen, const uint8_t *src,
                                               size_t srclen, void *scratch, int alg)
{ (void)scratch; (void)alg; return ocerz_lz4_unpack(dst, dstlen, src, srclen); }

/* ---- MINCORE -------------------------------------------------------------- */
#ifndef MINCORE_INCORE
#define MINCORE_INCORE 1
#endif

/* ---- dyld / misc ---------------------------------------------------------- */
static inline const void *_dyld_get_image_header(uint32_t index) { (void)index; return 0; }
#define st_mtimespec st_mtim
static inline void *reallocf(void *ptr, size_t size)
{ void *p = realloc(ptr, size); if (!p) free(ptr); return p; }

/* ---- statfs --------------------------------------------------------------- */
static inline int ocerz_statfs_linux(const char *path, struct statfs *buf)
{ return (int)syscall(SYS_statfs, path, buf); }
#define statfs(p, b) ocerz_statfs_linux((p), (b))

/* ---- arm_thread_state64 getters (values or pointers) --------------------- */
static inline uint64_t arm_thread_state64_get_lr(const arm_thread_state64_t st) { return st.__lr; }
static inline uint64_t arm_thread_state64_get_sp(const arm_thread_state64_t st) { return st.__sp; }
static inline uint64_t arm_thread_state64_get_fp(const arm_thread_state64_t st) { return st.__fp; }

/* ---- malloc_zone_malloc: used only to find the main image base ---------- */
static inline void *malloc_zone_malloc(void *zone, size_t size)
{ (void)zone; return malloc(size); }

/* ---- mach port enumeration (diagnostics only) --------------------------- */
typedef int mach_port_name_array_t;
typedef int mach_port_type_array_t;
static inline int mach_port_names(mach_port_t task, mach_port_name_array_t *names,
                                  mach_msg_type_number_t *namecnt, mach_port_type_array_t *types,
                                  mach_msg_type_number_t *typecnt)
{ (void)task; (void)names; (void)namecnt; (void)types; (void)typecnt; return -1; }

/* ---- SIGINFO (BSD) ------------------------------------------------------ */
#ifndef SIGINFO
#define SIGINFO 29
#endif

/* ==== Apple ucontext field access mapped onto Linux aarch64 ================ *
 * vm.c reads the signal frame with Apple's names:
 *   uc->uc_mcontext->__ss.__pc/__sp/__lr/__fp/__x[]   (general registers)
 *   uc->uc_mcontext->__ns.__v[]                       (vector registers)
 *   uc->uc_mcontext->__es.__esr                       (fault syndrome)
 * On Linux/aarch64 the signal frame is a different structure.  The kernel
 * puts an esr_context and an fpsimd_context record into the mcontext_t's
 * __reserved[] area; we find them by iterating the records.  General
 * registers live in uc_mcontext.regs/sp/pc.
 *
 * Access goes through functions so the code can keep reading the Apple names.
 */
#include <ucontext.h>

#if defined(__BIONIC__) || defined(__USE_MISC)
#define OCERZ_UC(m) ((m)->regs)
#else
#define OCERZ_UC(m) ((m)->__regs)
#endif

#define OCERZ_SIGCTX_MAGIC 0x46508001u
#define OCERZ_ESR_MAGIC    0x45535201u
struct ocerz_sigctx { uint32_t magic, size; };
struct ocerz_esr_ctx { struct ocerz_sigctx head; uint64_t esr; };
struct ocerz_fpsimd_ctx { struct ocerz_sigctx head; uint32_t fpsr, fpcr; __uint128_t vregs[32]; };

/* Walk the reserved record list, return pointer to the record with `magic`. */
static inline void *ocerz_sig_find(const mcontext_t *m, uint32_t magic)
{
    const unsigned char *p = (const unsigned char *)&m->__reserved[0];
    const unsigned char *end = p + sizeof(m->__reserved);
    while (p + sizeof(struct ocerz_sigctx) <= end) {
        const struct ocerz_sigctx *h = (const struct ocerz_sigctx *)p;
        if (h->magic == 0) return 0;
        if (h->size < sizeof *h) return 0;
        if (h->magic == magic) return (void *)p;
        if (h->magic == 0xFFFFFFFFu) return 0;
        p += h->size;
    }
    return 0;
}

static inline uint64_t ocerz_uc_esr(const mcontext_t *m)
{
    const struct ocerz_esr_ctx *e = (const struct ocerz_esr_ctx *)ocerz_sig_find(m, OCERZ_ESR_MAGIC);
    return e ? e->esr : 0;
}

static inline const __uint128_t *ocerz_uc_vregs(const mcontext_t *m)
{
    const struct ocerz_fpsimd_ctx *f = (const struct ocerz_fpsimd_ctx *)ocerz_sig_find(m, OCERZ_SIGCTX_MAGIC);
    return f ? f->vregs : 0;
}

/* ---- Apple-style accessors over a Linux mcontext_t ------------------------ */
#define OCERZ_MC(u) (&(u)->uc_mcontext)
static inline uint64_t ocerz_uc_pc(const mcontext_t *m) { return (uint64_t)m->pc; }
static inline uint64_t ocerz_uc_pc_nc(mcontext_t *m) { return (uint64_t)m->pc; }
static inline uint64_t ocerz_uc_sp(const mcontext_t *m) { return (uint64_t)m->sp; }
static inline uint64_t *ocerz_uc_xs(const mcontext_t *m) { return (uint64_t *)(uintptr_t)OCERZ_UC(m); }
static inline uint64_t ocerz_uc_lr(const mcontext_t *m) { return (uint64_t)OCERZ_UC(m)[30]; }
static inline uint64_t ocerz_uc_fp(const mcontext_t *m) { return (uint64_t)OCERZ_UC(m)[29]; }
static inline void ocerz_uc_set_pc(mcontext_t *m, uint64_t v) { m->pc = v; }

/* ---- mach_port_deallocate & SIGEMT (BSD signal) ------------------------- */
static inline kern_return_t mach_port_deallocate(mach_port_t task, mach_port_t name)
{ (void)task; (void)name; return 0; }
#ifndef SIGEMT
#define SIGEMT 7
#endif

/* ---- backtrace / backtrace_symbols_fd: bionic has execinfo.h from API 33 */
#if defined(__BIONIC__) && (!defined(__ANDROID_API__) || __ANDROID_API__ < 33)
static inline int backtrace(void **buf, int size) { (void)buf; (void)size; return 0; }
static inline void backtrace_symbols_fd(void *const *buf, int size, int fd)
{ (void)buf; (void)size; (void)fd; }
#endif

/* ---- pthread cancel state: bionic declares it only in some API levels --- */
#if defined(__BIONIC__)
#ifndef PTHREAD_CANCEL_DISABLE
#define PTHREAD_CANCEL_DISABLE 1
#endif
#ifndef PTHREAD_CANCEL_ENABLE
#define PTHREAD_CANCEL_ENABLE 0
#endif
static inline int pthread_setcancelstate(int state, int *oldstate)
{ (void)state; if (oldstate) *oldstate = PTHREAD_CANCEL_ENABLE; return 0; }
#endif

/* ---- dyld shared cache range: no such thing on Linux/Android ----------- */
static inline const void *_dyld_get_shared_cache_range(size_t *length)
{ if (length) *length = 0; return 0; }

/* ---- sections and the symbol table (for binding imports) --------------- */
struct section_64 { char sectname[16], segname[16]; uint64_t addr, size; uint32_t offset, align, reloff, nreloc, flags;
                     uint32_t r1, r2, r3; };
struct symtab_command { uint32_t cmd, cmdsize, symoff, nsyms, stroff, strsize; };
struct dysymtab_command { uint32_t cmd, cmdsize, ilocalsym, nlocalsym, iextdefsym, nextdefsym, iundefsym, nundefsym;
                          uint32_t tocoff, ntoc, modtaboff, nmodtab, extrefsymoff, nextrefsyms, indirectsymoff,
                          nindirectsyms, extreloff, nextrel, locreloff, nlocrel; };
struct nlist_64 { uint32_t n_strx; uint8_t n_type, n_sect, n_desc; uint64_t n_value; };
struct dyld_info_command { uint32_t cmd, cmdsize, rebase_off, rebase_size, bind_off, bind_size,
                           weak_bind_off, weak_bind_size, lazy_bind_off, lazy_bind_size,
                           export_off, export_size; };
#define LC_LOAD_DYLIB_ 0x0cu
#define S_SYMBOL_STUBS 0x8u
#define S_LAZY_SYMBOL_POINTERS 0x7u
#define S_NON_LAZY_SYMBOL_POINTERS 0x6u
#define N_TYPE_MASK 0x0eu

#endif /* !__APPLE__ */
#endif /* OCERZ_ANDROID_COMPAT_H */
