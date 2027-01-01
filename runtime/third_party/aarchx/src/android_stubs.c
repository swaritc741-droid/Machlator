/*
 * Weak stubs for the modules the Android build leaves out: the macOS-only
 * dyld / Objective-C bridge / native-mode bridge / syscall layer and the
 * translation cache.  They exist so the core (decode / a64emit / jit / vm / mem)
 * links into a shared library; every one is weak so a real implementation can
 * be linked in later without touching this file.
 *
 * Android has no Mach / dyld / Apple ObjC runtime: reachable calls return a
 * "nothing available" answer instead of pretending to work.
 */
#include "ocerz/types.h"
#include "ocerz/vm.h"
#include "ocerz/cpu.h"
#include "ocerz/cache.h"
#include "ocerz/dyld.h"
#include "ocerz/syscall.h"

#define WEAK __attribute__((weak))

/* ---- mode / globals that live in the left-out modules -------------------- */
WEAK int    ocerz_mode = 0;
WEAK uint64_t ocerz_main_mh = 0;

/* ---- dyld ---------------------------------------------------------------- */
WEAK unsigned ocerz_dyld_generation(void) { return 1; }
WEAK uint64_t ocerz_dyld_resolve_guest_sym(const char *name) { (void)name; return 0; }
WEAK const char *ocerz_dyld_name_for_addr(uint64_t addr, uint64_t *base_out) { (void)addr; (void)base_out; return 0; }
WEAK uint32_t ocerz_dyldapi_dispatch(struct OcerzVM *vm, OcerzCPU *cpu) { (void)vm; (void)cpu; return 0; }
WEAK int ocerz_dyldapi_memfn(uint64_t rip) { (void)rip; return 0; }
WEAK const void *ocerz_dyldapi_leaf_entry(uint64_t rip, int *writes) { (void)rip; (void)writes; return 0; }
WEAK void ocerz_dyldapi_dump_method(uint64_t cls, const char *sel) { (void)cls; (void)sel; }
WEAK int ocerz_dyld_image_ident(uint64_t addr, uint64_t *lo, uint64_t *hi, uint64_t *ident) { (void)addr; (void)lo; (void)hi; (void)ident; return 0; }
WEAK int ocerz_dyld_image_of_ident(uint64_t ident, uint64_t *lo, uint64_t *hi) { (void)ident; (void)lo; (void)hi; return 0; }

/* ---- ObjC bridge --------------------------------------------------------- */
WEAK int ocerz_objc_fastcall(struct OcerzVM *vm, OcerzCPU *cpu) { (void)vm; (void)cpu; return 0; }
WEAK int ocerz_objcbridge_swift_destroy_fault(uint64_t pc, uint64_t context) { (void)pc; (void)context; return 0; }
WEAK void ocerz_objcbridge_swift_destroy(void *object, uint64_t destroy) { (void)object; (void)destroy; }

/* ---- native-mode vdylib bridge ------------------------------------------- */
WEAK int ocerz_vdylib_export_name(uint64_t id, const char **lib_out, const char **sym_out) { (void)id; (void)lib_out; (void)sym_out; return 0; }
WEAK int ocerz_vdylib_fastcall(struct OcerzVM *vm, OcerzCPU *cpu) { (void)vm; (void)cpu; return 0; }
WEAK int ocerz_vdylib_is_handler(uint64_t id, const char *handler) { (void)id; (void)handler; return 0; }
WEAK const void *ocerz_vdylib_leaf(uint64_t id, uint64_t *rdx_limit) { (void)id; (void)rdx_limit; return 0; }
WEAK int ocerz_vdylib_trap_only(uint64_t id) { (void)id; return 0; }
WEAK int ocerz_vdylib_xmm_contract(uint64_t id, uint16_t *in, uint16_t *out) { (void)id; (void)in; (void)out; return 0; }
WEAK int ocerz_abi_bounce_from_fault(uint64_t guest_fn, uint64_t *pc_out) { (void)guest_fn; (void)pc_out; return 0; }
WEAK const struct OcerzBridgeFrame *ocerz_bridge_in_flight(void) { return 0; }
WEAK const int *ocerz_bridge_depth_ptr(void) { return 0; }

/* ---- syscall layer ------------------------------------------------------- */
/* ocerz_handle_syscall is implemented in src/android_syscall.c */
WEAK int ocerz_signal_deliver(OcerzCPU *cpu, int sig, uint64_t fault_addr, int si_code, uint32_t err)
{ (void)cpu; (void)sig; (void)fault_addr; (void)si_code; (void)err; return 0; }
WEAK int ocerz_signal_before_syscall(OcerzCPU *cpu, uint64_t insn_rip) { (void)cpu; (void)insn_rip; return 0; }
WEAK int ocerz_guest_deliver_pending(struct OcerzVM *vm, OcerzCPU *cpu) { (void)vm; (void)cpu; return 0; }
WEAK uint64_t ocerz_ldt_base(uint32_t sel) { (void)sel; return 0; }
WEAK int ocerz_ldt_is_big(uint32_t sel) { (void)sel; return 0; }
WEAK int ocerz_ldt_is_long(uint32_t sel) { (void)sel; return 0; }
WEAK int ocerz_is_wqthread_exit(uint64_t rip) { (void)rip; return 0; }
WEAK void ocerz_pe_stack_dump(void) {}
WEAK int ocerz_host_region_is_device(uint64_t addr, int *out) { (void)addr; (void)out; return 0; }
WEAK int ocerz_alias_raw_region(struct OcerzVM *vm, uint64_t gaddr) { (void)vm; (void)gaddr; return 0; }
WEAK void ocerz_tlv_release_thread(uint64_t gs_base) { (void)gs_base; }

/* ---- translation cache --------------------------------------------------- */
WEAK int ocerz_cache_region(uintptr_t addr) { (void)addr; return 0; }
WEAK int ocerz_cache_text(uint64_t lo, uint64_t hi, int inside) { (void)lo; (void)hi; (void)inside; return 0; }
WEAK int ocerz_cache_write_fault(uintptr_t addr) { (void)addr; return 0; }
WEAK int ocerz_cache_lazy_region(uintptr_t addr) { (void)addr; return 0; }
WEAK int ocerz_cache_lazy_fault(uintptr_t addr) { (void)addr; return 0; }
WEAK size_t ocerz_cache_lazy_pages(const uint64_t **out) { if (out) *out = 0; return 0; }
WEAK const uint8_t *ocerz_cache_uuid(void) { return 0; }
WEAK void ocerz_cache_arm_exec(uint64_t lo, uint64_t hi) { (void)lo; (void)hi; }

/* ---- misc ---------------------------------------------------------------- */
WEAK void ocerz_bigring_dump(void) {}

/* ---- 32-bit (i386) support: not built for Android ------------------------ */
int m32_active = 0;
int m32_fastcall(struct OcerzVM *vm, OcerzCPU *cpu, uint32_t trap) { (void)vm; (void)cpu; (void)trap; return 0; }
const void *m32_leaf_for(uint32_t trap) { (void)trap; return 0; }
uint64_t m32_leaf_tramp(const void *leaf, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                        uint64_t a5, uint64_t a6)
{ (void)leaf; (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6; return 0; }
int m32_raw_syscall(struct OcerzVM *vm, OcerzCPU *cpu, int sysenter) { (void)vm; (void)cpu; (void)sysenter; return 0; }
uint32_t m32_trap_slot(uint64_t trap) { (void)trap; return 0; }

/* ---- Objective-C blocks (blocks.c needs Block.h; not on Android) -------- */
WEAK int ocerz_block_to_native(uint64_t gblock, const char *declared, uint64_t *out, uint64_t *owned)
{ (void)gblock; (void)declared; (void)out; (void)owned; return 0; }
WEAK int ocerz_block_to_guest(uint64_t nblock, const char *declared, uint64_t *out, uint64_t *owned)
{ (void)nblock; (void)declared; (void)out; (void)owned; return 0; }
WEAK int ocerz_block_result_to_guest(uint64_t nblock, const char *declared, int borrowed, uint64_t *out)
{ (void)nblock; (void)declared; (void)borrowed; (void)out; return 0; }
WEAK int ocerz_block_result_to_native(uint64_t gblock, const char *declared, uint64_t *out)
{ (void)gblock; (void)declared; (void)out; return 0; }
WEAK void ocerz_block_release(uint64_t block) { (void)block; }

/* ---- the bridge frame (bridge.c is macOS-only) -------------------------- */
WEAK void ocerz_bridge_guest_enter(void *saved) { (void)saved; }
WEAK void ocerz_bridge_guest_leave(const void *saved) { (void)saved; }
WEAK uint64_t ocerz_bridge_native_thunk(const void *fn, const char *name, const char *notation)
{ (void)fn; (void)name; (void)notation; return 0; }
