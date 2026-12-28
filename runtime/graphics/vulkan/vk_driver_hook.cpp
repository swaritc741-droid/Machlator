// libmlr_vkhook.so — loaded RTLD_GLOBAL (and linked -z global) into the private namespace that also
// holds a private copy of the system libvulkan.so (see vk_driver_loader.cpp). libvulkan resolves its
// imports android_load_sphal_library / android_dlopen_ext against this library first, so when the
// Vulkan loader asks for the vendor HAL ("vulkan.<ro.hardware.vulkan>.so") we load the user-chosen
// driver instead. Everything else is forwarded unchanged.
//
// Depends only on libc, libdl (through function pointers handed over by the runtime) and liblog;
// no libc++ (the hook must not drag a second C++ runtime into the namespace).
//
// The approach mirrors libadrenotools' hook (BSD-2-Clause, bylaws); independent implementation.

#include <android/dlext.h>
#include <android/log.h>
#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <malloc.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "driver_heap.hpp"
#include "vk_driver_hook_abi.hpp"
#include "vk_unique_dlopen.hpp"

using namespace machlator::gfx::vk;

namespace {

constexpr const char* kTag = "MLR_VKHOOK";

char g_driver_dir[512];
char g_driver_lib[256];
char g_hook_lib_dir[512];
VkHookParams g_params{};
bool g_inited = false;
int g_hal_loaded = 0;
char g_status[2048];
size_t g_status_len = 0;

__attribute__((format(printf, 2, 3))) void note(int prio, const char* fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    __android_log_print(prio, kTag, "%s", line);
    if (g_status_len + 3 < sizeof(g_status)) {
        int n = snprintf(g_status + g_status_len, sizeof(g_status) - g_status_len, "%s%s",
                         g_status_len ? " | " : "", line);
        if (n > 0) g_status_len = strlen(g_status);
    }
}

void copy_str(char* dst, size_t cap, const char* src) {
    snprintf(dst, cap, "%s", src ? src : "");
}

bool is_vulkan_hal_name(const char* filename) {
    if (!filename) return false;
    const char* base = strrchr(filename, '/');
    base = base ? base + 1 : filename;
    return strncmp(base, "vulkan.", 7) == 0;
}

// ---- KGSL fault report for drivers without VK_EXT_device_fault (Turnip) ----------------------------------------------
// The kernel keeps the page faults of a context (address, read / write) and returns them once the context is lost
// (IOCTL_KGSL_GET_FAULT_REPORT), but only when the context was created with KGSL_CONTEXT_FAULT_INFO. Turnip does not set
// it, so a DEVICE_LOST named the draw and never the address (Resident Evil Village, 2026-12-10: twice the same draw).
// The driver's own `ioctl` import is redirected here: the flag is added at context creation and the context id is kept
// for mlr_vkhook_kgsl_contexts. Every other ioctl passes through. UAPI: msm_kgsl.h.

struct KgslDrawctxtCreate {
    unsigned int flags;
    unsigned int drawctxt_id;
};
constexpr unsigned int kIoctlDrawctxtCreate = _IOWR(0x09, 0x13, KgslDrawctxtCreate);
struct KgslDrawctxtDestroy {
    unsigned int drawctxt_id;
};
constexpr unsigned int kIoctlDrawctxtDestroy = _IOW(0x09, 0x14, KgslDrawctxtDestroy);
constexpr unsigned int kKgslContextFaultInfo = 0x40000000u;
constexpr unsigned int kKgslContextInvalidateOnFault = 0x10000000u;

using IoctlFn = int (*)(int, int, ...);
IoctlFn g_real_ioctl = nullptr;
VkHookKgslContext g_kgsl_ctx[kVkHookMaxKgslContexts];
int g_kgsl_ctx_count = 0;
// Refused kernel calls (kgsl_state.hpp), for the report of a lost device.
kgsl::Refusals g_refused_submits{}, g_refused_memory{};
int g_ioctl_seen = 0;

// ---- Chip id seen by a Turnip build (MACHLATOR_TURNIP_CHIP_ID=0x...) -------------------------------------------------
// A Turnip without an entry for the phone's GPU refuses it ("device (chip_id = 44030000, ...) is unsupported": BioSensor
// MK-V on the Adreno 825). Turnip takes the chip id from KGSL_PROP_DEVICE_INFO only (tu_knl_kgsl.cc), so the answer of
// that one property is changed to the id asked for; every other ioctl and every other driver (Qualcomm's) is untouched.
// A test aid: the driver then sets the GPU up as the other model.
struct KgslDeviceGetProperty {
    unsigned int type;
    void* value;
    size_t sizebytes;
};
constexpr unsigned int kIoctlDeviceGetProperty = _IOWR(0x09, 0x2, KgslDeviceGetProperty);
constexpr unsigned int kKgslPropDeviceInfo = 0x1;
constexpr size_t kDevinfoChipIdOffset = 4;  // struct kgsl_devinfo { device_id; chip_id; ... }
unsigned int g_chip_id_override = 0;
unsigned int g_chip_id_seen = 0;

void read_chip_id_override() {
    if (!strstr(g_driver_lib, "freedreno")) return;  // Turnip only
    const char* v = getenv("MACHLATOR_TURNIP_CHIP_ID");
    if (!v || !*v) return;
    char* end = nullptr;
    const unsigned long id = strtoul(v, &end, 0);
    if (!end || *end || id == 0 || id > 0xFFFFFFFFul) {
        note(ANDROID_LOG_WARN, "MACHLATOR_TURNIP_CHIP_ID=%s ignored (not a 32-bit number)", v);
        return;
    }
    g_chip_id_override = static_cast<unsigned int>(id);
}

// ---- A GPU fault the kernel got over (kgsl_state.hpp) -------------------------------------------------------------------
// MACHLATOR_GPU_FAULT_GO_ON=0: every fault ends the run as before, and the context is made to end with its first one, so
// that the kernel hands out its fault report with the address.
bool g_fault_go_on = true;
kgsl::Survived g_survived{};

void read_fault_go_on() {
    const char* v = getenv("MACHLATOR_GPU_FAULT_GO_ON");
    g_fault_go_on = !(v && strcmp(v, "0") == 0);
}

int64_t now_ns() {
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec * 1'000'000'000LL + now.tv_nsec;
}
int kernel(int fd, unsigned long request, void* arg) { return g_real_ioctl(fd, static_cast<int>(request), arg); }

// Made by the driver through this hook, so with fault info.
bool context_is_ours(unsigned int id) {
    int n = __atomic_load_n(&g_kgsl_ctx_count, __ATOMIC_ACQUIRE);
    if (n > kVkHookMaxKgslContexts) n = kVkHookMaxKgslContexts;
    for (int i = 0; i < n; ++i) {
        if (__atomic_load_n(&g_kgsl_ctx[i].id, __ATOMIC_ACQUIRE) == id) return true;
    }
    return false;
}

int reset_status(int fd, int request, KgslDeviceGetProperty* p) {
    auto* stat = static_cast<uint32_t*>(p->value);
    const uint32_t id = *stat;
    const int r = g_real_ioctl(fd, request, p);
    if (r == 0 && context_is_ours(id) && kgsl::survive_reset(kernel, g_survived, now_ns(), fd, id, *stat)) {
        *stat = kgsl::kResetNone;
    }
    return r;
}

// The runtime's look at what the calling thread allocates (mlr_vkhook_watch_alloc).
kgsl::AllocWatches g_alloc_watches{};

int driver_ioctl_inner(int fd, int request, void* arg) {
    const bool by_id = static_cast<unsigned int>(request) == static_cast<unsigned int>(kgsl::kGpumemAllocId);
    if ((by_id || static_cast<unsigned int>(request) == static_cast<unsigned int>(kgsl::kGpuobjAlloc)) && arg) {
        if (kgsl::AllocWatch* w = kgsl::find_watch(g_alloc_watches, gettid())) {
            return by_id ? kgsl::watched_alloc(kernel, *w, fd, kgsl::kGpumemAllocId, *static_cast<kgsl::GpumemAllocId*>(arg))
                         : kgsl::watched_alloc(kernel, *w, fd, kgsl::kGpuobjAlloc, *static_cast<kgsl::GpuobjAlloc*>(arg));
        }
    }
    if (g_fault_go_on && static_cast<unsigned int>(request) == kIoctlDeviceGetProperty && arg) {
        auto* p = static_cast<KgslDeviceGetProperty*>(arg);
        if (p->type == kgsl::kPropGpuResetStat && p->value && p->sizebytes == sizeof(uint32_t)) {
            return reset_status(fd, request, p);
        }
    }
    if (g_chip_id_override && static_cast<unsigned int>(request) == kIoctlDeviceGetProperty && arg) {
        auto* p = static_cast<KgslDeviceGetProperty*>(arg);
        const int r = g_real_ioctl(fd, request, arg);
        if (r == 0 && p->type == kKgslPropDeviceInfo && p->value && p->sizebytes >= kDevinfoChipIdOffset + 4) {
            unsigned int* chip = reinterpret_cast<unsigned int*>(static_cast<char*>(p->value) + kDevinfoChipIdOffset);
            if (*chip != g_chip_id_override) {
                if (__atomic_exchange_n(&g_chip_id_seen, *chip, __ATOMIC_ACQ_REL) == 0) {
                    note(ANDROID_LOG_INFO, "Turnip chip id: the GPU's 0x%08x shown to the driver as 0x%08x "
                         "(MACHLATOR_TURNIP_CHIP_ID)", *chip, g_chip_id_override);
                }
                *chip = g_chip_id_override;
            }
        }
        return r;
    }
    if (static_cast<unsigned int>(request) == kIoctlDrawctxtDestroy && arg) {
        // The kernel gives its number to the next one (VkContext tries things out on a device of its own first).
        const unsigned int gone = static_cast<KgslDrawctxtDestroy*>(arg)->drawctxt_id;
        for (VkHookKgslContext& k : g_kgsl_ctx) {
            unsigned int id = gone;
            if (gone != 0 && k.fd == fd) __atomic_compare_exchange_n(&k.id, &id, 0u, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
        }
        return g_real_ioctl(fd, request, arg);
    }
    if (static_cast<unsigned int>(request) != kIoctlDrawctxtCreate || !arg) return g_real_ioctl(fd, request, arg);
    auto* c = static_cast<KgslDrawctxtCreate*>(arg);
    const unsigned int want = c->flags;
    c->flags = want | kKgslContextFaultInfo | (g_fault_go_on ? 0u : kKgslContextInvalidateOnFault);
    int r = g_real_ioctl(fd, request, arg);
    const bool with_info = r == 0;
    if (r != 0 && errno != EINTR && errno != EAGAIN) {  // an older kernel without the flag: the driver's own request
        c->flags = want;
        r = g_real_ioctl(fd, request, arg);
    } else if (r != 0) {
        c->flags = want;  // the driver repeats the call itself
    }
    if (with_info) {
        const int i = __atomic_fetch_add(&g_kgsl_ctx_count, 1, __ATOMIC_ACQ_REL);
        if (i < kVkHookMaxKgslContexts) {
            g_kgsl_ctx[i].fd = fd;
            __atomic_store_n(&g_kgsl_ctx[i].id, c->drawctxt_id, __ATOMIC_RELEASE);
        }
    }
    return r;
}

bool g_answer_polls = false;  // kgsl::poll_of; Turnip only

int driver_ioctl(int fd, int request, void* arg) {
    if (g_answer_polls) {
        const auto req = static_cast<unsigned long>(static_cast<unsigned int>(request));
        const kgsl::Poll p = kgsl::poll_of(kernel, fd, req, arg);
        if (p == kgsl::Poll::kDone) return 0;
        if (p == kgsl::Poll::kPending) {
            errno = ETIMEDOUT;
            return -1;
        }
    }
    const int r = driver_ioctl_inner(fd, request, arg);
    if (r >= 0) return r;
    const int err = errno;  // the driver reads it after us
    if (err == EPROTO && g_fault_go_on) {
        const auto req = static_cast<unsigned long>(static_cast<unsigned int>(request));
        if (context_is_ours(kgsl::call_context(req, arg).id) &&
            kgsl::survive_call(kernel, g_survived, now_ns(), fd, req, arg)) {
            return 0;
        }
    }
    const kgsl::Call call = kgsl::call_of(static_cast<unsigned int>(request));
    if (call != kgsl::Call::kOther && !kgsl::repeated(err)) {
        kgsl::note_refusal(call == kgsl::Call::kSubmit ? g_refused_submits : g_refused_memory,
                           static_cast<unsigned int>(request), err);
    }
    errno = err;
    return r;
}

// The driver's loaded image, as far as its imports are concerned.
struct DriverImage {
    uintptr_t bias = 0;
    const Elf64_Phdr* relro = nullptr;
    const Elf64_Sym* symtab = nullptr;
    const char* strtab = nullptr;
    const Elf64_Rela* rel[2] = {};  // JMPREL, RELA
    size_t rel_count[2] = {};
    bool packed = false;            // relocations in Android's packed form, which is not read here
    const Elf64_Dyn* dynamic = nullptr;
};

// `anchor`: any address inside the driver.
bool find_driver_image(const void* anchor, DriverImage* out) {
    Dl_info info{};
    if (!anchor || !dladdr(anchor, &info) || !info.dli_fbase) return false;
    const auto base = reinterpret_cast<uintptr_t>(info.dli_fbase);
    const auto* eh = reinterpret_cast<const Elf64_Ehdr*>(base);
    if (memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0 || eh->e_ident[EI_CLASS] != ELFCLASS64) return false;
    const auto* ph = reinterpret_cast<const Elf64_Phdr*>(base + eh->e_phoff);
    DriverImage im;
    im.bias = base;
    const Elf64_Phdr* dynamic = nullptr;
    bool first_load = true;
    for (int i = 0; i < eh->e_phnum; ++i) {
        if (ph[i].p_type == PT_LOAD && first_load) {
            im.bias = base - (ph[i].p_vaddr & ~uintptr_t{0xFFF});
            first_load = false;
        }
        if (ph[i].p_type == PT_DYNAMIC) dynamic = &ph[i];
        if (ph[i].p_type == PT_GNU_RELRO) im.relro = &ph[i];
    }
    if (!dynamic) return false;
    im.dynamic = reinterpret_cast<const Elf64_Dyn*>(im.bias + dynamic->p_vaddr);
    for (const auto* d = im.dynamic; d->d_tag != DT_NULL; ++d) {
        if (d->d_tag == DT_SYMTAB) im.symtab = reinterpret_cast<const Elf64_Sym*>(im.bias + d->d_un.d_ptr);
        if (d->d_tag == DT_STRTAB) im.strtab = reinterpret_cast<const char*>(im.bias + d->d_un.d_ptr);
        if (d->d_tag == DT_JMPREL) im.rel[0] = reinterpret_cast<const Elf64_Rela*>(im.bias + d->d_un.d_ptr);
        if (d->d_tag == DT_PLTRELSZ) im.rel_count[0] = d->d_un.d_val / sizeof(Elf64_Rela);
        if (d->d_tag == DT_RELA) im.rel[1] = reinterpret_cast<const Elf64_Rela*>(im.bias + d->d_un.d_ptr);
        if (d->d_tag == DT_RELASZ) im.rel_count[1] = d->d_un.d_val / sizeof(Elf64_Rela);
        if (d->d_tag == 0x60000011 /* DT_ANDROID_RELA */ || d->d_tag == 0x6000000F /* DT_ANDROID_REL */) im.packed = true;
    }
    if (!im.symtab || !im.strtab) return false;
    *out = im;
    return true;
}

// Calls fn(slot, type, addend) for every relocated word of the driver that holds the address of the import `name`.
template <typename F>
void each_import_slot(const DriverImage& im, const char* name, F fn) {
    for (int t = 0; t < 2; ++t) {
        if (!im.rel[t]) continue;
        for (size_t i = 0; i < im.rel_count[t]; ++i) {
            const Elf64_Rela& r = im.rel[t][i];
            const uint32_t type = static_cast<uint32_t>(ELF64_R_TYPE(r.r_info));
            if (type != R_AARCH64_JUMP_SLOT && type != R_AARCH64_GLOB_DAT && type != R_AARCH64_ABS64) continue;
            const Elf64_Sym& s = im.symtab[ELF64_R_SYM(r.r_info)];
            if (s.st_shndx != SHN_UNDEF || strcmp(im.strtab + s.st_name, name) != 0) continue;
            fn(reinterpret_cast<void**>(im.bias + r.r_offset), type, r.r_addend);
        }
    }
}

bool write_slot(const DriverImage& im, void** slot, void* value) {
    const uintptr_t page = static_cast<uintptr_t>(getpagesize());
    const uintptr_t at = reinterpret_cast<uintptr_t>(slot);
    const uintptr_t pg = at & ~(page - 1);
    if (mprotect(reinterpret_cast<void*>(pg), page, PROT_READ | PROT_WRITE) != 0) return false;
    __atomic_store_n(slot, value, __ATOMIC_RELEASE);
    // Back to read-only where the linker had made it so (the RELRO segment).
    if (im.relro && at >= im.bias + im.relro->p_vaddr && at < im.bias + im.relro->p_vaddr + im.relro->p_memsz) {
        mprotect(reinterpret_cast<void*>(pg), page, PROT_READ);
    }
    return true;
}

// Points the driver's GOT slot of `ioctl` at driver_ioctl.
void redirect_driver_ioctl(const DriverImage& im) {
    int patched = 0;
    each_import_slot(im, "ioctl", [&](void** slot, uint32_t type, int64_t) {
        void* cur = *slot;
        if (type == R_AARCH64_ABS64 || !cur || cur == reinterpret_cast<void*>(&driver_ioctl)) return;
        g_real_ioctl = reinterpret_cast<IoctlFn>(cur);
        if (write_slot(im, slot, reinterpret_cast<void*>(&driver_ioctl))) ++patched;
    });
    g_ioctl_seen = patched;
    note(patched ? ANDROID_LOG_INFO : ANDROID_LOG_WARN, "KGSL fault report: %s",
         patched ? "on (contexts are created with fault info)" : "off (the driver's ioctl import was not found)");
}

// ---- The driver's own heap (driver_heap.hpp; off with MACHLATOR_DRIVER_HEAP=0) -----------------------------------
// Only for a driver that is one library over the system's C and platform libraries (Turnip): Qualcomm's consists of
// several that free each other's blocks, and only this one's imports are redirected.

ssize_t driver_getdelim(char** line, size_t* cap, int delim, FILE* f) {
    if (line && driver_heap::ours(*line)) {  // libc would give it to its own realloc
        driver_heap::heap_free(*line);
        *line = nullptr;
        if (cap) *cap = 0;
    }
    return getdelim(line, cap, delim, f);
}
ssize_t driver_getline(char** line, size_t* cap, FILE* f) { return driver_getdelim(line, cap, '\n', f); }

bool system_library(const char* name) {
    static const char* const kKnown[] = {"libc.so", "libm.so", "libdl.so", "liblog.so", "libz.so", "libc++.so",
                                         "libandroid.so", "libnativewindow.so", "libcutils.so", "libhardware.so",
                                         "libsync.so", "libutils.so", "libbase.so", "libvndksupport.so",
                                         "ld-android.so", "libstdc++.so"};
    for (const char* k : kKnown) {
        if (strcmp(name, k) == 0) return true;
    }
    return false;
}

// Turnip is one library over the system's; Qualcomm's driver brings others, the first of which is returned.
const char* foreign_library(const DriverImage& im) {
    for (const auto* d = im.dynamic; d->d_tag != DT_NULL; ++d) {
        if (d->d_tag == DT_NEEDED && !system_library(im.strtab + d->d_un.d_val)) return im.strtab + d->d_un.d_val;
    }
    return nullptr;
}

// Mesa's drivers for other chips are one library over the system's as well (PanVK for Mali, RADV for Xclipse), but no kernel
// they talk to is KGSL: up to 0.6.43 both got Turnip's heap and the ioctl wrapper (logs of issues 192 and 193).
bool is_non_kgsl_driver_name(const char* lib_name) {
    static const char* const kNonKgsl[] = {"panfrost", "panvk", "mali", "radv", "radeon", "powervr", "lavapipe", "swiftshader"};
    for (const char* k : kNonKgsl) {
        if (strcasestr(lib_name, k)) return true;
    }
    return false;
}

void redirect_driver_heap(const DriverImage& im) {
    if (im.packed) {
        note(ANDROID_LOG_WARN, "driver heap: off, the driver's relocations are packed");
        return;
    }
    if (const char* other = foreign_library(im)) {
        note(ANDROID_LOG_INFO, "driver heap: off, only for Turnip (this driver needs %s)", other);
        return;
    }
    // Both ends of a block's life must come here, so every import is either known below or has no block to pass on.
    struct Import {
        const char* name;
        void* to;
    };
    const Import kImports[] = {
        {"malloc", reinterpret_cast<void*>(&driver_heap::heap_malloc)},
        {"calloc", reinterpret_cast<void*>(&driver_heap::heap_calloc)},
        {"realloc", reinterpret_cast<void*>(&driver_heap::heap_realloc)},
        {"free", reinterpret_cast<void*>(&driver_heap::heap_free)},
        {"malloc_usable_size", reinterpret_cast<void*>(&driver_heap::heap_usable_size)},
        {"getline", reinterpret_cast<void*>(&driver_getline)},
        {"getdelim", reinterpret_cast<void*>(&driver_getdelim)},
    };
    int slots = 0, freeing = 0;
    bool odd = false;
    const char* const kNotExpected[] = {"reallocarray", "__getdelim"};
    for (const char* other : kNotExpected) {
        each_import_slot(im, other, [&](void**, uint32_t, int64_t) { odd = true; });
    }
    for (const Import& i : kImports) {
        each_import_slot(im, i.name, [&](void** slot, uint32_t, int64_t addend) {
            ++slots;
            if (strcmp(i.name, "free") == 0) ++freeing;
            if (addend != 0 || !*slot) odd = true;
        });
    }
    if (odd || freeing == 0) {
        note(ANDROID_LOG_WARN, "driver heap: off, the driver's imports are not the expected ones (%d slots, %d of free)", slots, freeing);
        return;
    }
    driver_heap::RealHeap real;
    real.malloc_fn = &malloc;
    real.free_fn = &free;
    real.realloc_fn = &realloc;
    real.usable_fn = &malloc_usable_size;
    if (!driver_heap::start(real)) {
        note(ANDROID_LOG_WARN, "driver heap: off, no address space for it");
        return;
    }
    // The freeing side first: should a later slot fail, a block still finds its way back. realloc stands between the two: it
    // takes blocks, and makes one when it is given none.
    const auto pass_of = [](const char* name) {
        return strcmp(name, "malloc") == 0 || strcmp(name, "calloc") == 0 ? 2 : strcmp(name, "realloc") == 0 ? 1 : 0;
    };
    int done = 0;
    for (int pass = 0; pass < 3; ++pass) {
        for (const Import& i : kImports) {
            if (pass_of(i.name) != pass) continue;
            if (freeing < 0) continue;  // a slot that takes blocks was not written: none may come from the new heap
            each_import_slot(im, i.name, [&](void** slot, uint32_t, int64_t) {
                if (write_slot(im, slot, i.to)) ++done;
                else if (pass < 2) freeing = -1;
            });
        }
    }
    note(freeing < 0 ? ANDROID_LOG_WARN : ANDROID_LOG_INFO, "driver heap: %s (%d of %d import slots)",
         freeing < 0 ? "off, an import could not be redirected" : "on", done, slots);
}

void* load_custom_driver(const char* requested, int flags, android_namespace_t* parent) {
    android_namespace_t* driver_ns =
        g_params.create_namespace("mlr-vk-driver", g_driver_dir, g_hook_lib_dir, kNamespaceTypeShared,
                                  nullptr, parent, g_params.caller_addr);
    if (!driver_ns) {
        const char* e = dlerror();
        note(ANDROID_LOG_ERROR, "create_namespace(driver dir %s, parent %p) failed: %s", g_driver_dir,
             static_cast<void*>(parent), e ? e : "?");
        return nullptr;
    }
    if (g_params.link_namespaces) {
        if (!g_params.link_namespaces(driver_ns, nullptr, "libandroid.so")) {
            const char* e = dlerror();
            note(ANDROID_LOG_WARN, "link_namespaces(driver -> default, libandroid.so) failed (non-fatal): %s",
                 e ? e : "?");
        }
    }
    char path[800];
    snprintf(path, sizeof(path), "%s/%s", g_driver_dir, g_driver_lib);
    char err[512];
    void* h = unique_dlopen::load_private_copy(path, nullptr, "drv", driver_ns, flags, g_params.real_dlopen_ext,
                                               err, sizeof(err));
    if (!h) {
        note(ANDROID_LOG_ERROR, "custom HAL for '%s' failed: %s", requested, err);
        return nullptr;
    }
    note(ANDROID_LOG_INFO, "custom HAL for '%s': %s", requested, err);
    g_hal_loaded = 1;
    DriverImage im;
    if (!find_driver_image(dlsym(h, "HMI"), &im)) {  // HMI: the HAL module record every Android Vulkan driver exports
        note(ANDROID_LOG_WARN, "driver image not found: no KGSL fault report, no heap of its own");
        return h;
    }
    read_chip_id_override();
    read_fault_go_on();
    const bool non_kgsl = is_non_kgsl_driver_name(g_driver_lib);
    g_answer_polls = !non_kgsl && !foreign_library(im);
    if (non_kgsl) {
        note(ANDROID_LOG_INFO, "KGSL fault report: off (non-KGSL driver: %s)", g_driver_lib);
    } else {
        redirect_driver_ioctl(im);
    }
    if (g_params.driver_heap) {
        if (non_kgsl) {
            note(ANDROID_LOG_INFO, "driver heap: off, only for Turnip (non-KGSL driver: %s)", g_driver_lib);
        } else {
            redirect_driver_heap(im);
        }
    }
    return h;
}

void* hook_dlopen_ext(const char* filename, int flags, const android_dlextinfo* extinfo) {
    if (!g_inited) {
        __android_log_print(ANDROID_LOG_ERROR, kTag, "android_dlopen_ext(%s) before mlr_vkhook_init",
                            filename ? filename : "(null)");
        return nullptr;
    }
    if (is_vulkan_hal_name(filename)) {
        android_namespace_t* parent = nullptr;
        if (extinfo && (extinfo->flags & ANDROID_DLEXT_USE_NAMESPACE)) parent = extinfo->library_namespace;
        if (!parent) parent = g_params.get_exported_namespace("sphal");
        note(ANDROID_LOG_INFO, "Vulkan loader requested HAL '%s' (flags 0x%x, parent ns %p)", filename, flags,
             static_cast<void*>(parent));
        if (!parent) {
            note(ANDROID_LOG_ERROR, "no parent namespace (sphal not exported)");
            return nullptr;
        }
        // No silent fallback to the vendor HAL here: the runtime sees hal_loaded == 0 and switches to the
        // system loader explicitly.
        return load_custom_driver(filename, flags, parent);
    }
    return g_params.real_dlopen_ext(filename, flags, extinfo);
}

}  // namespace

extern "C" {

__attribute__((visibility("default"))) int mlr_vkhook_init(const VkHookParams* p) {
    if (!p || p->abi_version != kVkHookAbiVersion || !p->real_dlopen_ext || !p->create_namespace ||
        !p->get_exported_namespace || !p->driver_lib || !p->driver_dir) {
        __android_log_print(ANDROID_LOG_ERROR, kTag, "mlr_vkhook_init: bad params (abi %u)",
                            p ? p->abi_version : 0u);
        return -1;
    }
    g_params = *p;
    copy_str(g_driver_dir, sizeof(g_driver_dir), p->driver_dir);
    copy_str(g_driver_lib, sizeof(g_driver_lib), p->driver_lib);
    copy_str(g_hook_lib_dir, sizeof(g_hook_lib_dir), p->hook_lib_dir);
    g_params.driver_dir = g_driver_dir;
    g_params.driver_lib = g_driver_lib;
    g_params.hook_lib_dir = g_hook_lib_dir;
    g_hal_loaded = 0;
    g_status_len = 0;
    g_status[0] = 0;
    g_inited = true;
    note(ANDROID_LOG_INFO, "hook ready: driver %s/%s", g_driver_dir, g_driver_lib);
    return 0;
}

__attribute__((visibility("default"))) const char* mlr_vkhook_status(int* hal_loaded) {
    if (hal_loaded) *hal_loaded = g_hal_loaded;
    return g_status;
}

__attribute__((visibility("default"))) int mlr_vkhook_kgsl_contexts(VkHookKgslContext* out, int max) {
    int n = __atomic_load_n(&g_kgsl_ctx_count, __ATOMIC_ACQUIRE);
    if (n > kVkHookMaxKgslContexts) n = kVkHookMaxKgslContexts;
    int got = 0;
    for (int i = 0; i < n && got < max; ++i) {
        const unsigned int id = __atomic_load_n(&g_kgsl_ctx[i].id, __ATOMIC_ACQUIRE);
        if (id == 0) continue;  // counted, its thread has not filled it in yet
        out[got].id = id;
        out[got++].fd = g_kgsl_ctx[i].fd;
    }
    return got;
}

__attribute__((visibility("default"))) int mlr_vkhook_kgsl_refusals(kgsl::Refusals* submits, kgsl::Refusals* memory) {
    if (!g_ioctl_seen) return 0;
    if (submits) *submits = kgsl::read_refusals(g_refused_submits);
    if (memory) *memory = kgsl::read_refusals(g_refused_memory);
    return 1;
}

__attribute__((visibility("default"))) int mlr_vkhook_watch_alloc(kgsl::AllocWatch* watch) {
    if (!g_ioctl_seen) return 0;
    kgsl::clear_watch(g_alloc_watches, gettid());
    return !watch || kgsl::set_watch(g_alloc_watches, gettid(), watch) ? 1 : 0;
}

__attribute__((visibility("default"))) uint64_t mlr_vkhook_faults_survived(void) {
    return __atomic_load_n(&g_survived.count, __ATOMIC_ACQUIRE);
}

__attribute__((visibility("default"))) int mlr_vkhook_heap_stats(VkHookHeapStats* out) {
    if (!driver_heap::g_base || !out) return 0;
    const driver_heap::Stats s = driver_heap::stats();
    *out = {s.pages_live * driver_heap::kUnit, s.pages_peak * driver_heap::kUnit, s.units_cut * driver_heap::kUnit, s.heaps};
    return 1;
}

__attribute__((visibility("default"))) uint64_t mlr_vkhook_heap_trim(void) { return driver_heap::trim(); }

// Every ten seconds or so: free pages nobody took since the last call give their memory back (driver_heap::settle).
__attribute__((visibility("default"))) uint64_t mlr_vkhook_heap_settle(void) { return driver_heap::settle(); }

// libvndksupport: void* android_load_sphal_library(const char* name, int flag)
__attribute__((visibility("default"))) void* android_load_sphal_library(const char* filename, int flags) {
    android_dlextinfo ext{};
    ext.flags = ANDROID_DLEXT_USE_NAMESPACE;
    ext.library_namespace = g_inited ? g_params.get_exported_namespace("sphal") : nullptr;
    if (g_inited && !is_vulkan_hal_name(filename)) {
        note(ANDROID_LOG_WARN, "android_load_sphal_library(%s): not a Vulkan HAL, forwarding to sphal",
             filename ? filename : "(null)");
    }
    return hook_dlopen_ext(filename, flags, &ext);
}

__attribute__((visibility("default"))) void* android_dlopen_ext(const char* filename, int flags,
                                                                const android_dlextinfo* extinfo) {
    return hook_dlopen_ext(filename, flags, extinfo);
}

}  // extern "C"
