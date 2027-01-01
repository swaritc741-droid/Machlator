#include "guest.hpp"

#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "../core/logger.hpp"
#include "../loader/dyld_compat.hpp"
#include "../loader/symbol_resolver.hpp"
#include "../loader/tls_manager.hpp"
#include "../objc/objc_runtime.hpp"
#include "../third_party/aarchx/include/ocerz/mlr.h"
#include "exceptions.hpp"

extern "C" machlator::objc::IMP mlr_objc_lookup_imp(machlator::objc::ObjcObject* self, machlator::objc::SEL op);
extern "C" machlator::objc::IMP mlr_objc_lookup_super_imp(machlator::objc::ObjcSuper* sup, machlator::objc::SEL op);
extern "C" machlator::objc::IMP mlr_objc_lookup_super1_imp(machlator::objc::ObjcSuper* sup, machlator::objc::SEL op);

namespace machlator::darwin_x86 {
void register_libcxx_symbols(loader::SymbolResolver& resolver);  // darwin/libcxx_bridge_x86.cpp
}

namespace machlator::x86 {

std::atomic<Guest> g_guest{Guest::kUnknown};

namespace {

constexpr const char* kTag = "MLR_X86";

// What is used of libocerz.so. A test program has it linked in.
#define MLR_X86_LIBRARY(X)                                                                                            \
    X(ocerz_mlr_start) X(ocerz_mem_set_guest) X(ocerz_host_add) X(ocerz_host_add_va) X(ocerz_host_find)               \
    X(ocerz_guest_callable) X(ocerz_callable_guest) X(ocerz_guest_call) X(ocerz_guest_start) X(ocerz_guest_stack)     \
    X(ocerz_method_cache_flush) X(ocerz_vm_fault) X(ocerz_guest_state) X(ocerz_guest_not_now) X(ocerz_guest_page) X(ocerz_guest_resume)      \
    X(ocerz_this_cpu) X(ocerz_notation_of_types) X(ocerz_jit_arena) X(ocerz_guest_frame) X(ocerz_guest_leave)         \
    X(ocerz_guest_in_signal) X(ocerz_guest_alt_stack) X(ocerz_guest_to_alt_stack) X(ocerz_guest_reset) X(ocerz_registers_read) X(ocerz_registers_write)                    \
    X(ocerz_guest_land) X(ocerz_vm_call_sentinel) X(ocerz_host_setjmp) X(ocerz_host_longjmp) X(ocerz_host_nothing)    \
    X(ocerz_host_fenv) X(ocerz_mlr_store) X(ocerz_mlr_image) X(ocerz_mlr_store_flush) X(ocerz_mlr_store_report) X(ocerz_guest_run) \
    X(ocerz_host_msgsend) X(ocerz_host_msgsend_stret) X(ocerz_host_msgsend_fpret) X(ocerz_host_msgsend_super2)        \
    X(ocerz_host_msgsend_super2_stret) X(ocerz_host_msgsend_super) X(ocerz_host_msgsend_super_stret)                  \
    X(ocerz_host_msgsend_fixup) X(ocerz_host_msgsend_stret_fixup) X(ocerz_host_msgsend_super2_fixup)
struct Library {
#define X(name) decltype(&::name) name = nullptr;
    MLR_X86_LIBRARY(X)
#undef X
};
Library g_lib;

struct Pending {
    const void* fn;
    const char* notation;
    int variadic;
};
std::mutex g_pending_mtx;
std::vector<Pending>& pending()
{
    static std::vector<Pending> v;
    return v;
}

void add(const void* fn, const char* notation, int variadic)
{
    if (variadic == detail::kNotVariadic) g_lib.ocerz_host_add(fn, notation, nullptr, nullptr, 0);
    else g_lib.ocerz_host_add_va(fn, notation, nullptr, variadic & 0xff, variadic >> 8, 0);
}

void log_line(const char* line) { MLR_LOGI(kTag, "%s", line); }

bool open_library()
{
#if defined(MLR_X86_LINKED)
#define X(name) g_lib.name = &::name;
    MLR_X86_LIBRARY(X)
#undef X
#else
    void* const lib = dlopen("libocerz.so", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        const char* err = dlerror();
        MLR_LOGE(kTag, "the translator of Intel programs cannot be opened: %s", err ? err : "?");
        return false;
    }
    bool all = true;
#define X(name)                                                                      \
    g_lib.name = reinterpret_cast<decltype(g_lib.name)>(dlsym(lib, #name));          \
    if (!g_lib.name) {                                                               \
        MLR_LOGE(kTag, "libocerz.so has no %s", #name);                              \
        all = false;                                                                 \
    }
    MLR_X86_LIBRARY(X)
#undef X
    if (!all) return false;
#endif
    return true;
}

// a variable of the library
template <typename T> T* library_variable([[maybe_unused]] T* linked, [[maybe_unused]] const char* name)
{
#if defined(MLR_X86_LINKED)
    return linked;
#else
    Dl_info info{};
    dladdr(reinterpret_cast<void*>(g_lib.ocerz_mlr_start), &info);
    void* const lib = dlopen(info.dli_fname ? info.dli_fname : "libocerz.so", RTLD_NOW | RTLD_NOLOAD);
    return lib ? static_cast<T*>(dlsym(lib, name)) : nullptr;
#endif
}
#if defined(MLR_X86_LINKED)
#define MLR_X86_VARIABLE(name) library_variable(&::name, #name)
#else
#define MLR_X86_VARIABLE(name) library_variable(static_cast<decltype(::name)*>(nullptr), #name)
#endif

// The method of a receiver for the guest's sends. `cls` is what the send compares the object's isa with, 0 when the
// answer holds for this once only (a class still in its +initialize).
uint64_t method_lookup(uint64_t self, uint64_t sel, uint64_t* cls)
{
    auto* const object = reinterpret_cast<objc::ObjcObject*>(self);
    const objc::IMP imp = mlr_objc_lookup_imp(object, reinterpret_cast<objc::SEL>(sel));
    *cls = objc::lookup_is_cached(object, reinterpret_cast<objc::SEL>(sel)) ? reinterpret_cast<uint64_t>(object->isa) : 0;
    return reinterpret_cast<uint64_t>(program_fn(reinterpret_cast<void*>(imp)));
}
uint64_t method_lookup_super(uint64_t super, uint64_t sel, int from_superclass)
{
    auto* const sup = reinterpret_cast<objc::ObjcSuper*>(super);
    const auto op = reinterpret_cast<objc::SEL>(sel);
    const objc::IMP imp = from_superclass ? mlr_objc_lookup_super_imp(sup, op) : mlr_objc_lookup_super1_imp(sup, op);
    return reinterpret_cast<uint64_t>(program_fn(reinterpret_cast<void*>(imp)));
}
uint64_t selector(uint64_t name)
{
    return reinterpret_cast<uint64_t>(objc::register_selector(reinterpret_cast<const char*>(name)));
}
// the text of an NSString that is a format
const char* format_of_object(uint64_t object, char* buf, size_t n)
{
    static const objc::SEL utf8 = objc::register_selector("UTF8String");
    auto* const string = reinterpret_cast<objc::ObjcObject*>(object);
    const objc::IMP imp = mlr_objc_lookup_imp(string, utf8);
    const char* const text = imp ? reinterpret_cast<const char* (*)(void*, objc::SEL)>(imp)(string, utf8) : nullptr;
    if (!text) return nullptr;
    strlcpy(buf, text, n);
    return buf;
}

// ---- signals ----------------------------------------------------------------------------------------------------------

static_assert(sizeof(Registers) == sizeof(OcerzRegisters));
bool (*g_fault_has)(int) = nullptr;
bool (*g_fault_handle)(int, uint64_t, int, uint32_t, Registers&) = nullptr;

int guest_fault(OcerzCPU* cpu, int sig, uint64_t addr, int code, uint32_t err)
{
    if (!g_fault_handle) return 0;
    Registers r{};
    auto* const raw = reinterpret_cast<OcerzRegisters*>(&r);
    g_lib.ocerz_registers_read(cpu, raw);
    // The handler's frames begin below the stack pointer and the 128 bytes under it that belong to the function.
    OcerzRegisters call = *raw;
    call.gpr[4] = (r.gpr[4] - 256) & ~15ull;
    g_lib.ocerz_registers_write(cpu, &call);
    const bool ran = g_fault_handle(sig, addr, code, err, r);
    g_lib.ocerz_registers_write(cpu, raw);
    return ran ? 1 : 0;
}

// ---- functions only an Intel program asks for ----------------------------------------------------------------------

// Eight bytes of the program's long double (the x87 format) from ours, which the translator hands over as a double.
void put_long_double(void* to, double v)
{
    uint64_t bits;
    std::memcpy(&bits, &v, 8);
    const uint16_t sign = static_cast<uint16_t>(bits >> 63 << 15);
    const int exponent = static_cast<int>(bits >> 52 & 0x7ff);
    uint64_t mantissa = bits << 11;
    uint16_t top = 0;
    if (exponent == 0x7ff) {
        top = 0x7fff;
        mantissa |= 1ull << 63;
    } else if (exponent != 0) {
        top = static_cast<uint16_t>(exponent - 1023 + 16383);
        mantissa |= 1ull << 63;
    } else if (mantissa != 0) {
        const int shift = __builtin_clzll(mantissa);
        mantissa <<= shift;
        top = static_cast<uint16_t>(1 - 1023 + 16383 - shift);
    }
    top |= sign;
    std::memcpy(to, &mantissa, 8);
    std::memcpy(static_cast<char*>(to) + 8, &top, 2);
}

struct Named {
    const char* name;
    const void* fn;
    const char* notation;
};
#define MLR_LD1(fn) {"_" #fn "l", reinterpret_cast<const void*>(+[](double x) -> double { return ::fn(x); }), "D(D)"}
#define MLR_LD2(fn) \
    {"_" #fn "l", reinterpret_cast<const void*>(+[](double x, double y) -> double { return ::fn(x, y); }), "D(DD)"}
#define MLR_LDL(fn) {"_" #fn "l", reinterpret_cast<const void*>(+[](double x) -> long { return ::fn(x); }), "l(D)"}
// Long double is a type of its own on x86-64 only; on arm64 it is double, and the runtime has no such names.
const Named kLongDouble[] = {
    MLR_LD1(sin), MLR_LD1(cos), MLR_LD1(tan), MLR_LD1(asin), MLR_LD1(acos), MLR_LD1(atan), MLR_LD1(sinh), MLR_LD1(cosh),
    MLR_LD1(tanh), MLR_LD1(asinh), MLR_LD1(acosh), MLR_LD1(atanh), MLR_LD1(exp), MLR_LD1(exp2), MLR_LD1(expm1),
    MLR_LD1(log), MLR_LD1(log2), MLR_LD1(log10), MLR_LD1(log1p), MLR_LD1(logb), MLR_LD1(sqrt), MLR_LD1(cbrt),
    MLR_LD1(fabs), MLR_LD1(floor), MLR_LD1(ceil), MLR_LD1(round), MLR_LD1(trunc), MLR_LD1(rint), MLR_LD1(nearbyint),
    MLR_LD1(erf), MLR_LD1(erfc), MLR_LD1(lgamma), MLR_LD1(tgamma),
    MLR_LD2(atan2), MLR_LD2(pow), MLR_LD2(fmod), MLR_LD2(remainder), MLR_LD2(copysign), MLR_LD2(nextafter), MLR_LD2(fdim),
    MLR_LD2(fmax), MLR_LD2(fmin), MLR_LD2(hypot),
    {"_nexttowardl", reinterpret_cast<const void*>(+[](double x, double y) -> double { return std::nextafter(x, y); }), "D(DD)"},
    {"_remquol", reinterpret_cast<const void*>(+[](double x, double y, int* q) -> double { return std::remquo(x, y, q); }), "D(DDp)"},
    MLR_LDL(lrint), MLR_LDL(llrint), MLR_LDL(lround), MLR_LDL(llround), MLR_LDL(ilogb),
    {"_fmal", reinterpret_cast<const void*>(+[](double x, double y, double z) -> double { return std::fma(x, y, z); }), "D(DDD)"},
    {"_ldexpl", reinterpret_cast<const void*>(+[](double x, int e) -> double { return std::ldexp(x, e); }), "D(Di)"},
    {"_scalbnl", reinterpret_cast<const void*>(+[](double x, int e) -> double { return std::scalbn(x, e); }), "D(Di)"},
    {"_scalblnl", reinterpret_cast<const void*>(+[](double x, long e) -> double { return std::scalbln(x, e); }), "D(Dl)"},
    {"_frexpl", reinterpret_cast<const void*>(+[](double x, int* e) -> double { return std::frexp(x, e); }), "D(Dp)"},
    {"_modfl", reinterpret_cast<const void*>(+[](double x, void* whole) -> double {
         double w = 0;
         const double part = std::modf(x, &w);
         put_long_double(whole, w);
         return part;
     }), "D(Dp)"},
    {"_nanl", reinterpret_cast<const void*>(+[](const char* tag) -> double { return std::nan(tag); }), "D(p)"},
    {"_strtold", reinterpret_cast<const void*>(+[](const char* s, char** end) -> double { return std::strtod(s, end); }), "D(pp)"},
    {"_strtold_l", reinterpret_cast<const void*>(+[](const char* s, char** end, void*) -> double { return std::strtod(s, end); }),
     "D(ppp)"},
    {"_wcstold", reinterpret_cast<const void*>(+[](const wchar_t* s, wchar_t** end) -> double { return std::wcstod(s, end); }), "D(pp)"},
    // FP_NAN 1, FP_INFINITE 2, FP_ZERO 3, FP_NORMAL 4, FP_SUBNORMAL 5 (Darwin's numbers)
    {"___fpclassifyl", reinterpret_cast<const void*>(+[](double x) -> int { return __builtin_fpclassify(1, 2, 4, 5, 3, x); }), "i(D)"},
    {"___isnanl", reinterpret_cast<const void*>(+[](double x) -> int { return std::isnan(x); }), "i(D)"},
    {"___isinfl", reinterpret_cast<const void*>(+[](double x) -> int { return std::isinf(x); }), "i(D)"},
    {"___isfinitel", reinterpret_cast<const void*>(+[](double x) -> int { return std::isfinite(x); }), "i(D)"},
    {"___isnormall", reinterpret_cast<const void*>(+[](double x) -> int { return std::isnormal(x); }), "i(D)"},
    {"___signbitl", reinterpret_cast<const void*>(+[](double x) -> int { return std::signbit(x); }), "i(D)"},
};
#undef MLR_LD1
#undef MLR_LD2
#undef MLR_LDL

// Functions registered without a C++ type, or with one that does not say what the rest of their arguments are.
const Named kByName[] = {
    {"_sqlite3_bind_double", nullptr, "i(pid)"},
    {"_sqlite3_column_double", nullptr, "d(pi)"},
    {"_sqlite3_result_double", nullptr, "v(pd)"},
    {"_sqlite3_value_double", nullptr, "d(p)"},
};
struct Variadic {
    const char* name;
    const char* named;
    Varargs how;
    int format;
    bool list = false;
};
const Variadic kVariadic[] = {
    {"_sscanf", "i(pp)", Varargs::kScanf, 1},
    {"_fscanf", "i(pp)", Varargs::kScanf, 1},
    {"_swscanf", "i(pp)", Varargs::kWords, 0},
    {"_execl", "i(pp)", Varargs::kNilEnded, 0},
    {"_execlp", "i(pp)", Varargs::kNilEnded, 0},
    {"_execle", "i(pp)", Varargs::kNilEnded, 0},
    {"_sqlite3_mprintf", "p(p)", Varargs::kPrintf, 0},
    {"_sqlite3_snprintf", "p(ipp)", Varargs::kPrintf, 2},
    {"_sqlite3_config", "i(i)", Varargs::kWords, 0},
    {"_sqlite3_db_config", "i(pi)", Varargs::kWords, 0},
    {"_vprintf", "i(pp)", Varargs::kPrintf, 0, true},
    {"_vwprintf", "i(pp)", Varargs::kWidePrintf, 0, true},
    {"_vfprintf", "i(ppp)", Varargs::kPrintf, 1, true},
    {"_vdprintf", "i(ipp)", Varargs::kPrintf, 1, true},
    {"_vsprintf", "i(ppp)", Varargs::kPrintf, 1, true},
    {"_vasprintf", "i(ppp)", Varargs::kPrintf, 1, true},
    {"_vsnprintf", "i(pLpp)", Varargs::kPrintf, 2, true},
    {"_vsnprintf_l", "i(pLppp)", Varargs::kPrintf, 3, true},
    {"_vswprintf", "i(pLpp)", Varargs::kWidePrintf, 2, true},
    {"_vfscanf", "i(ppp)", Varargs::kScanf, 1, true},
    {"_vsscanf", "i(ppp)", Varargs::kScanf, 1, true},
    {"_vswscanf", "i(ppp)", Varargs::kWords, 0, true},
    {"_vsyslog", "v(ipp)", Varargs::kPrintf, 1, true},
    {"___vsprintf_chk", "i(piLpp)", Varargs::kPrintf, 3, true},
    {"___vsnprintf_chk", "i(pLiLpp)", Varargs::kPrintf, 4, true},
    {"_sqlite3_vsnprintf", "p(ippp)", Varargs::kPrintf, 2, true},
    {"_sqlite3_vmprintf", "p(pp)", Varargs::kPrintf, 0, true},
    {"_sqlite3_str_vappendf", "v(ppp)", Varargs::kPrintf, 1, true},
};

// Functions the program has as code of its own processor: the counters of std::shared_ptr. The last one gone calls a virtual
// function of the program's object, which from the C++ library's side would be a way over the border for every object.
// Count { vptr; long owners, weak; }, both one less than there are; vptr[2] is __on_zero_shared, vptr[4] __on_zero_shared_weak.
// void: if (c->weak == 0 || c->weak-- == 0) c->vptr[4](c)
const uint8_t kReleaseWeak[] = {
    0x48, 0x8b, 0x47, 0x10, 0x48, 0x85, 0xc0, 0x74, 0x13, 0x48, 0xc7, 0xc0, 0xff, 0xff, 0xff, 0xff, 0xf0, 0x48,
    0x0f, 0xc1, 0x47, 0x10, 0x48, 0x85, 0xc0, 0x74, 0x01, 0xc3, 0x48, 0x8b, 0x07, 0xff, 0x60, 0x20};
// c->owners++
const uint8_t kAddShared[] = {
    0xf0, 0x48, 0xff, 0x47, 0x08, 0xc3};
// c->weak++
const uint8_t kAddWeak[] = {
    0xf0, 0x48, 0xff, 0x47, 0x10, 0xc3};
// bool: if (c->owners-- != 0) return false; c->vptr[2](c); return true
const uint8_t kCountReleaseShared[] = {
    0x53, 0x48, 0xc7, 0xc3, 0xff, 0xff, 0xff, 0xff, 0xf0, 0x48, 0x0f, 0xc1, 0x5f, 0x08, 0x48, 0x85, 0xdb, 0x75,
    0x06, 0x48, 0x8b, 0x07, 0xff, 0x50, 0x10, 0x48, 0x85, 0xdb, 0x0f, 0x94, 0xc0, 0x5b, 0xc3};
// if (c->owners-- != 0) return; c->vptr[2](c); then as kReleaseWeak
const uint8_t kReleaseShared[] = {
    0x53, 0x48, 0xc7, 0xc0, 0xff, 0xff, 0xff, 0xff, 0xf0, 0x48, 0x0f, 0xc1, 0x47, 0x08, 0x48, 0x85, 0xc0, 0x74,
    0x02, 0x5b, 0xc3, 0x48, 0x89, 0xfb, 0x48, 0x8b, 0x07, 0xff, 0x50, 0x10, 0x48, 0x8b, 0x43, 0x10, 0x48, 0x85,
    0xc0, 0x74, 0x12, 0x48, 0xc7, 0xc0, 0xff, 0xff, 0xff, 0xff, 0xf0, 0x48, 0x0f, 0xc1, 0x43, 0x10, 0x48, 0x85,
    0xc0, 0x75, 0xda, 0x48, 0x8b, 0x03, 0x48, 0x89, 0xdf, 0x5b, 0xff, 0x60, 0x20};
// Count*: one owner more unless there is none
const uint8_t kLock[] = {
    0x48, 0x8b, 0x47, 0x08, 0x48, 0x83, 0xf8, 0xff, 0x74, 0x0e, 0x48, 0x8d, 0x48, 0x01, 0xf0, 0x48, 0x0f, 0xb1,
    0x4f, 0x08, 0x75, 0xee, 0xeb, 0x02, 0x31, 0xff, 0x48, 0x89, 0xf8, 0xc3};

// The C library's functions that call one of the program's for every comparison (own_code/sort.c).
#include "own_code/sort_code.inc"

// Their frames as compact_unwind_encoding.h says it: an exception may come through them out of the program's function.
constexpr uint32_t kPlainFrame = 0x02010000;  // nothing but the return address
constexpr uint32_t kRbxFrame = 0x02020400;    // and rbx
constexpr uint32_t kFullFrame = 0x01050000 | 1 | 2 << 3 | 3 << 6 | 4 << 9 | 5 << 12;  // rbp, r15 to r12, rbx (build_own_code.py)

struct OwnCode {
    const char* name;
    const uint8_t* code;
    size_t size;
    uint32_t frame;
};
#define MLR_CODE(name, array, frame) {name, array, sizeof(array), frame}
const OwnCode kOwnCode[] = {
    MLR_CODE("__ZNSt3__119__shared_weak_count14__release_weakEv", kReleaseWeak, kPlainFrame),
    MLR_CODE("__ZNSt3__119__shared_weak_count16__release_sharedEv", kReleaseShared, kRbxFrame),
    MLR_CODE("__ZNSt3__119__shared_weak_count12__add_sharedEv", kAddShared, kPlainFrame),
    MLR_CODE("__ZNSt3__119__shared_weak_count10__add_weakEv", kAddWeak, kPlainFrame),
    MLR_CODE("__ZNSt3__119__shared_weak_count4lockEv", kLock, kPlainFrame),
    MLR_CODE("__ZNSt3__114__shared_count12__add_sharedEv", kAddShared, kPlainFrame),
    MLR_CODE("__ZNSt3__114__shared_count16__release_sharedEv", kCountReleaseShared, kRbxFrame),
    MLR_CODE("_qsort", kOwnQsort, kFullFrame),
    MLR_CODE("_qsort_r", kOwnQsortR, kFullFrame),
    MLR_CODE("_bsearch", kOwnBsearch, kFullFrame),
};
#undef MLR_CODE

void register_own_code(loader::SymbolResolver& resolver)
{
    static uint8_t* s_page = nullptr;
    constexpr size_t kSize = 0x4000;
    static_assert(sizeof(kOwnQsort) + sizeof(kOwnQsortR) + sizeof(kOwnBsearch) < kSize - 1024);
    if (!s_page) {
        void* const p = mmap(nullptr, kSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) return;
        std::memset(p, 0xcc, kSize);
        s_page = static_cast<uint8_t*>(p);
        size_t at = 0;
        UnwindImage frames;
        frames.name = "our own code";
        frames.base = frames.lo = reinterpret_cast<uintptr_t>(p);
        frames.hi = frames.lo + kSize;
        for (const OwnCode& c : kOwnCode) {
            std::memcpy(s_page + at, c.code, c.size);
            frames.functions.push_back({static_cast<uint32_t>(at), c.frame, 0});
            at += (c.size + 31) & ~size_t{31};
        }
        frames.end = static_cast<uint32_t>(at);
        add_unwind_image(std::move(frames));
        mprotect(p, kSize, PROT_READ);
        set_code(reinterpret_cast<uintptr_t>(p), reinterpret_cast<uintptr_t>(p) + kSize, PROT_READ | PROT_EXEC);
    }
    size_t at = 0;
    for (const OwnCode& c : kOwnCode) {
        resolver.replace_host_symbol(c.name, s_page + at);
        at += (c.size + 31) & ~size_t{31};
    }
}

// addresses of their own for functions that exist for the program only
template <int N> [[gnu::noinline, gnu::used]] int own_address() { return N; }

struct Special {
    const char* name;
    decltype(Library::ocerz_host_setjmp) Library::*special;
    const void* address;
    uint32_t flags = 0;
};
const Special kSpecial[] = {
    {"_setjmp", &Library::ocerz_host_setjmp, nullptr},
    {"__setjmp", &Library::ocerz_host_setjmp, nullptr},
    {"___setjmp", &Library::ocerz_host_setjmp, nullptr},
    {"_sigsetjmp", &Library::ocerz_host_setjmp, nullptr},
    {"_longjmp", &Library::ocerz_host_longjmp, nullptr},
    {"__longjmp", &Library::ocerz_host_longjmp, nullptr},
    {"___longjmp", &Library::ocerz_host_longjmp, nullptr},
    {"_siglongjmp", &Library::ocerz_host_longjmp, nullptr},
    {"_fegetround", &Library::ocerz_host_fenv, reinterpret_cast<const void*>(&own_address<20>)},
    {"_fesetround", &Library::ocerz_host_fenv, reinterpret_cast<const void*>(&own_address<21>)},
    {"_fetestexcept", &Library::ocerz_host_fenv, reinterpret_cast<const void*>(&own_address<22>)},
    {"_feclearexcept", &Library::ocerz_host_fenv, reinterpret_cast<const void*>(&own_address<23>)},
    {"_feraiseexcept", &Library::ocerz_host_fenv, reinterpret_cast<const void*>(&own_address<24>)},
    {"_fegetexceptflag", &Library::ocerz_host_fenv, reinterpret_cast<const void*>(&own_address<25>)},
    {"_fesetexceptflag", &Library::ocerz_host_fenv, reinterpret_cast<const void*>(&own_address<26>)},
    {"_fegetenv", &Library::ocerz_host_fenv, reinterpret_cast<const void*>(&own_address<27>)},
    {"_fesetenv", &Library::ocerz_host_fenv, reinterpret_cast<const void*>(&own_address<28>)},
    {"_feholdexcept", &Library::ocerz_host_fenv, reinterpret_cast<const void*>(&own_address<29>)},
    {"_feupdateenv", &Library::ocerz_host_fenv, reinterpret_cast<const void*>(&own_address<30>)},
    {"___chkstk_darwin", &Library::ocerz_host_nothing, reinterpret_cast<const void*>(&own_address<1>)},
    {"____chkstk_darwin", &Library::ocerz_host_nothing, reinterpret_cast<const void*>(&own_address<1>)},
    {"_objc_msgSend", &Library::ocerz_host_msgsend, nullptr, OCERZ_HF_MSGSEND},
    {"_objc_msgSend_stret", &Library::ocerz_host_msgsend_stret, reinterpret_cast<const void*>(&own_address<2>)},
    {"_objc_msgSend_fpret", &Library::ocerz_host_msgsend_fpret, reinterpret_cast<const void*>(&own_address<3>)},
    {"_objc_msgSendSuper2", &Library::ocerz_host_msgsend_super2, nullptr},
    {"_objc_msgSendSuper2_stret", &Library::ocerz_host_msgsend_super2_stret, reinterpret_cast<const void*>(&own_address<4>)},
    {"_objc_msgSendSuper", &Library::ocerz_host_msgsend_super, nullptr},
    {"_objc_msgSendSuper_stret", &Library::ocerz_host_msgsend_super_stret, reinterpret_cast<const void*>(&own_address<5>)},
    {"_objc_msgSend_fixup", &Library::ocerz_host_msgsend_fixup, reinterpret_cast<const void*>(&own_address<6>)},
    {"_objc_msgSend_stret_fixup", &Library::ocerz_host_msgsend_stret_fixup, reinterpret_cast<const void*>(&own_address<7>)},
    {"_objc_msgSendSuper2_fixup", &Library::ocerz_host_msgsend_super2_fixup, reinterpret_cast<const void*>(&own_address<8>)},
};

}  // namespace

namespace detail {

void note(const void* fn, const char* notation, int variadic)
{
    if (!fn) return;
    const Guest guest = g_guest.load(std::memory_order_acquire);
    if (guest == Guest::kArm64) return;
    if (guest == Guest::kUnknown) {
        std::lock_guard lock(g_pending_mtx);
        if (g_guest.load(std::memory_order_acquire) == Guest::kUnknown) {
            pending().push_back({fn, notation, variadic});
            return;
        }
    }
    if (g_guest.load(std::memory_order_acquire) != Guest::kIntel || !g_lib.ocerz_host_add) return;
    if (std::strchr(notation, '?')) MLR_LOGW(kTag, "a function with an argument of a type without a description: %s", notation);
    add(fn, notation, variadic);
}

const void* guest_callable(const void* fn, const char* notation)
{
    if (!fn) return nullptr;
    return g_lib.ocerz_guest_callable(reinterpret_cast<uint64_t>(fn), notation);
}

}  // namespace detail

void varargs(const void* fn, const char* named, Varargs how, int format, bool list)
{
    if (!active() || !fn) return;
    g_lib.ocerz_host_add_va(fn, named, nullptr, static_cast<int>(how), format, list ? 1 : 0);
}

void* callable_method(void* imp, const char* types)
{
    if (!active() || !imp || !is_program_code(reinterpret_cast<uintptr_t>(imp))) return imp;
    char text[256];
    const char* notation = types && g_lib.ocerz_notation_of_types(types, text, sizeof text) ? text : kAnyNotation;
    return const_cast<void*>(g_lib.ocerz_guest_callable(reinterpret_cast<uint64_t>(imp), notation));
}

void* program_fn(void* fn)
{
    if (!active() || !fn) return fn;
    const uint64_t own = g_lib.ocerz_callable_guest(fn);
    return own ? reinterpret_cast<void*>(own) : fn;
}

void methods_changed()
{
    if (active()) g_lib.ocerz_method_cache_flush();
}

namespace {
std::string g_store_dir;
// Of the phone's storage: a large game's code came to some hundred MiB, and it is only there to save time.
constexpr unsigned kStoreMaxMiB = 512, kStoreLeaveFreeMiB = 1024;
}  // namespace
void set_store_dir(const std::string& dir) { g_store_dir = dir; }

bool begin(Guest guest)
{
    std::lock_guard lock(g_pending_mtx);
    if (guest != Guest::kIntel) {
        g_guest.store(Guest::kArm64, std::memory_order_release);
        std::vector<Pending>().swap(pending());
        return true;
    }
    if (!open_library()) return false;
    *MLR_X86_VARIABLE(ocerz_mlr_log) = log_line;
    *MLR_X86_VARIABLE(ocerz_method_lookup) = method_lookup;
    *MLR_X86_VARIABLE(ocerz_method_lookup_super) = method_lookup_super;
    *MLR_X86_VARIABLE(ocerz_selector) = selector;
    *MLR_X86_VARIABLE(ocerz_format_of_object) = format_of_object;
    *MLR_X86_VARIABLE(ocerz_guest_handles) = +[](int sig) { return g_fault_has && g_fault_has(sig) ? 1 : 0; };
    *MLR_X86_VARIABLE(ocerz_guest_fault) = guest_fault;
    // 0: loads and stores are ordered from the program's second thread on; 1: not at all, locked instructions stay
    // atomic; 2: from the start
    const char* const order = std::getenv("MACHLATOR_X86_ORDER");
    const char* const store = std::getenv("MACHLATOR_X86_STORE");
    const bool keep = !g_store_dir.empty() && !(store && std::strcmp(store, "0") == 0);
    if (keep) g_lib.ocerz_mlr_store(g_store_dir.c_str(), kStoreMaxMiB, kStoreLeaveFreeMiB);
    if (const char* const tier = std::getenv("MACHLATOR_X86_TIER"); tier && std::strcmp(tier, "0") == 0) {
        setenv("OCERZ_TIER_SAMPLES", "0", 0);  // mlr_vm.c, tier_start
        setenv("OCERZ_NO_HUGE", "1", 0);
    }
    if (!g_lib.ocerz_mlr_start(order ? std::atoi(order) : 0)) {
        MLR_LOGE(kTag, "the translator of Intel programs did not start");
        return false;
    }
    g_guest.store(Guest::kIntel, std::memory_order_release);
    for (const Pending& p : pending()) add(p.fn, p.notation, p.variadic);
    std::vector<Pending>().swap(pending());

    FrameLibrary frames{};
    g_lib.ocerz_jit_arena(&frames.lo, &frames.hi, &frames.frame);
    frames.top = g_lib.ocerz_vm_call_sentinel();
    frames.frame_of = g_lib.ocerz_guest_frame;
    frames.leave = g_lib.ocerz_guest_leave;
    frames.land = g_lib.ocerz_guest_land;
    frames.personality = MLR_X86_VARIABLE(ocerz_personality);
    frames.rbp_frame = MLR_X86_VARIABLE(ocerz_rbp_frame);
    start_exceptions(frames);
    // .NET writes the code it makes through a second mapping of the same pages, which nothing here can watch.
    setenv("DOTNET_EnableWriteXorExecute", "0", 0);
    MLR_LOGI(kTag, "an Intel program: its code is translated (memory order %s, %llu MiB for the translations, %s)",
             order ? order : "0", static_cast<unsigned long long>((frames.hi - frames.lo) >> 20),
             keep ? "kept for the next start" : "not kept");
    return true;
}

namespace {
std::string g_library_dir;
}
void set_library_dir(const std::string& dir) { g_library_dir = dir; }

void add_libraries(loader::DyldRuntime& dyld)
{
    if (!active()) return;
    const std::string file = g_library_dir + "/libstdc++.6.dylib";
    if (g_library_dir.empty() || ::access(file.c_str(), R_OK) != 0) {
        MLR_LOGW(kTag, "No libstdc++.6.dylib at '%s': a program built before 2013 will miss it", g_library_dir.c_str());
        return;
    }
    dyld.add_system_library("/usr/lib/libstdc++.6.dylib", file);
}

void register_intel_symbols(loader::SymbolResolver& resolver)
{
    if (!active()) return;
    // The C++ library once more, with the strings of this program. What it leaves out stays as registered before.
    static bool s_cxx = false;
    if (!s_cxx) {
        s_cxx = true;
        darwin_x86::register_libcxx_symbols(resolver);
    }

    for (const Named& n : kLongDouble) {
        g_lib.ocerz_host_add(n.fn, n.notation, n.name, nullptr, 0);
        resolver.replace_host_symbol(n.name, const_cast<void*>(n.fn));
    }
    for (const Named& n : kByName) {
        if (const void* fn = resolver.find("", n.name)) g_lib.ocerz_host_add(fn, n.notation, n.name, nullptr, 0);
    }
    for (const Variadic& v : kVariadic) {
        if (const void* fn = resolver.find("", v.name)) varargs(fn, v.named, v.how, v.format, v.list);
    }
    for (const Special& s : kSpecial) {
        const void* fn = resolver.find("", s.name);
        if (!fn) {
            if (!s.address) continue;
            fn = s.address;
            resolver.replace_host_symbol(s.name, const_cast<void*>(fn));
        }
        g_lib.ocerz_host_add(fn, nullptr, s.name, g_lib.*s.special, s.flags);
    }
    register_own_code(resolver);
    // What libSystem has for Intel programs only.
    static const struct {
        uint16_t control, status;
        uint32_t mxcsr;
        uint8_t reserved[8];
    } kFloatDefault{0x037f, 0, 0x1f80, {}}, kFloatNoDenormals{0x037f, 0, 0x9fc0, {}};
    resolver.replace_host_symbol("__FE_DFL_ENV", const_cast<void*>(static_cast<const void*>(&kFloatDefault)));
    resolver.replace_host_symbol("__FE_DFL_DISABLE_SSE_DENORMS_ENV", const_cast<void*>(static_cast<const void*>(&kFloatNoDenormals)));
    if (void* zero = resolver.find("", "_bzero")) resolver.replace_host_symbol("___bzero", zero);
    // Only a mark in the unwind tables: exceptions.cpp reads the frames that name it.
    resolver.replace_host_symbol("___gcc_personality_v0", reinterpret_cast<void*>(&own_address<9>));
    // Every thread-local variable's descriptor holds this address, and the program counts on all registers but rax.
    g_lib.ocerz_host_add(reinterpret_cast<const void*>(&loader::machlator_tlv_bootstrap), "p(p)", "__tlv_bootstrap", nullptr,
                         OCERZ_HF_KEEPS_ALL);

    // The program's own frames: exceptions.cpp.
    const auto put = [&](const char* name, auto fn) { resolver.replace_host_symbol(name, host_fn(fn)); };
    using Step = int (*)(void*, void*);
    put("__Unwind_Backtrace", +[](void* step, void* arg) { return unwind_backtrace(callable(reinterpret_cast<Step>(step)), arg); });
    put("__Unwind_GetIP", +[](void* c) { return unwind_get(c, UnwindAsk::kIp); });
    put("__Unwind_GetIPInfo", +[](void* c, int* before) {
        if (before) *before = 0;
        return unwind_get(c, UnwindAsk::kIp);
    });
    put("__Unwind_GetCFA", +[](void* c) { return unwind_get(c, UnwindAsk::kCfa); });
    put("__Unwind_GetGR", +[](void* c, int reg) { return unwind_get(c, UnwindAsk::kRegister, reg); });
    put("__Unwind_GetLanguageSpecificData", +[](void* c) { return unwind_get(c, UnwindAsk::kLsda); });
    put("__Unwind_GetRegionStart", +[](void* c) { return unwind_get(c, UnwindAsk::kRegion); });
    put("__Unwind_SetGR", +[](void* c, int reg, uint64_t v) { unwind_set(c, reg, v); });
    put("__Unwind_SetIP", +[](void* c, uint64_t v) { unwind_set(c, 16, v); });
    put("___register_frame", +[](const void* fde) { unwind_register_frame(fde); });
    put("___deregister_frame", +[](const void* fde) { unwind_forget_frame(fde); });
}

void set_code(uintptr_t lo, uintptr_t hi, int prot)
{
    if (active()) g_lib.ocerz_mem_set_guest(lo, hi, prot);
}
void add_image(uintptr_t lo, uintptr_t hi, uintptr_t header)
{
    if (!active() || header < lo || header + 32 > hi) return;
    // The header with its load commands names the file: its UUID, its segments, the libraries it asks for. Two files that
    // still have it in common only share a place in the store; the code itself is compared byte by byte.
    uint32_t commands = 0;
    std::memcpy(&commands, reinterpret_cast<const void*>(header + 20), sizeof commands);
    const size_t size = std::min<size_t>(32 + size_t{commands}, hi - header);
    uint64_t id = 0xcbf29ce484222325ull ^ (hi - lo) ^ ((header - lo) << 32);
    for (size_t i = 0; i < size; ++i) id = (id ^ reinterpret_cast<const uint8_t*>(header)[i]) * 0x100000001b3ull;
    g_lib.ocerz_mlr_image(lo, hi, id ? id : 1);
}
void image_gone(uintptr_t lo, uintptr_t hi)
{
    if (active()) g_lib.ocerz_mlr_image(lo, hi, 0);
}
void save_translations()
{
    if (!active()) return;
    g_lib.ocerz_mlr_store_flush();
    g_lib.ocerz_mlr_store_report();
}

bool is_program_code(uintptr_t at) { return active() && g_lib.ocerz_guest_page(at) != 0; }

int program_rights(uintptr_t at, int host, uintptr_t* lo, uintptr_t* hi)
{
    if (!active()) return host;
    uint64_t from = lo ? *lo : at, to = hi ? *hi : at + 1;
    const unsigned page = g_lib.ocerz_guest_run(at, &from, &to);
    if (lo) *lo = from;
    if (hi) *hi = to;
    if (!(page & 1 /* OCERZ_PG_EXEC */)) return host;
    return PROT_READ | PROT_EXEC | (page & 2 /* OCERZ_PG_WRITE */ ? PROT_WRITE : 0);
}

bool fault(int sig, void* siginfo, void* ucontext)
{
    return active() && g_lib.ocerz_vm_fault(sig, static_cast<siginfo_t*>(siginfo), ucontext) == 1;
}
bool caller_registers(Registers& r)
{
    OcerzCPU* const cpu = active() ? g_lib.ocerz_this_cpu() : nullptr;
    if (!cpu) return false;
    OcerzRegisters now;
    g_lib.ocerz_registers_read(cpu, &now);
    static_assert(sizeof(now) == sizeof(r));
    std::memcpy(&r, &now, sizeof(r));
    return true;
}
bool program_state(void* ucontext, uint64_t* rip, uint64_t gpr[16])
{
    return program_place(ucontext, rip, gpr) != 0;
}
int program_place(void* ucontext, uint64_t* rip, uint64_t gpr[16])
{
    return active() ? g_lib.ocerz_guest_state(ucontext, rip, gpr) : 0;
}
void translated_code(uintptr_t* lo, uintptr_t* hi)
{
    uint64_t from = 0, to = 0;
    uint32_t frame = 0;
    if (active()) g_lib.ocerz_jit_arena(&from, &to, &frame);
    *lo = from;
    *hi = to;
}
bool not_now(int sig, const void* siginfo)
{
    return active() && siginfo && g_lib.ocerz_guest_not_now(sig, static_cast<const siginfo_t*>(siginfo)) != 0;
}
void set_fault_handler(bool (*has)(int), bool (*handle)(int, uint64_t, int, uint32_t, Registers&))
{
    g_fault_has = has;
    g_fault_handle = handle;
}
void call_in_signal(void* ucontext, void* handler, uint64_t a, uint64_t b, uint64_t c, bool on_own_stack)
{
    g_lib.ocerz_guest_in_signal(ucontext, reinterpret_cast<uint64_t>(program_fn(handler)), a, b, c, on_own_stack);
}
bool signal_stack(const uint64_t* now, uint64_t old[2]) { return g_lib.ocerz_guest_alt_stack(now, old) != 0; }
bool to_signal_stack() { return g_lib.ocerz_guest_to_alt_stack() != 0; }
void left_by_jump()
{
    if (active()) g_lib.ocerz_guest_reset();
}
bool program_stack(unsigned long pthread, uintptr_t* lo, uintptr_t* hi)
{
    uint64_t l = 0, h = 0;
    if (!active() || !g_lib.ocerz_guest_stack(pthread, &l, &h)) return false;
    *lo = l;
    *hi = h;
    return true;
}

// One fork at a time (fork_in_place).
struct ForParent {
    OcerzRegisters registers{};
    std::vector<unsigned char> stack;
    bool kept = false;
};
ForParent& for_parent()
{
    static ForParent k;
    return k;
}
void keep_for_parent()
{
    ForParent& k = for_parent();
    k.kept = false;
    OcerzCPU* const cpu = active() ? g_lib.ocerz_this_cpu() : nullptr;
    uintptr_t lo = 0, hi = 0;
    if (!cpu || !program_stack(static_cast<unsigned long>(pthread_self()), &lo, &hi)) return;
    g_lib.ocerz_registers_read(cpu, &k.registers);
    const uint64_t sp = k.registers.gpr[4];
    if (sp < lo || sp >= hi) return;  // on a stack of the program's own: only the registers could be put back
    const auto* const from = reinterpret_cast<const unsigned char*>(sp);
    k.stack.assign(from, from + std::min<uint64_t>(hi - sp, 65536));
    k.kept = true;
}
void back_to_parent()
{
    ForParent& k = for_parent();
    OcerzCPU* const cpu = k.kept ? g_lib.ocerz_this_cpu() : nullptr;
    k.kept = false;
    if (!cpu) return;
    std::memcpy(reinterpret_cast<void*>(k.registers.gpr[4]), k.stack.data(), k.stack.size());
    g_lib.ocerz_registers_write(cpu, &k.registers);
}

int run_main(uintptr_t entry, bool start_routine, int argc, char** argv, char** envp, char** apple)
{
    if (!start_routine) {
        using Main = int (*)(int, char**, char**, char**);
        return callable(reinterpret_cast<Main>(entry))(argc, argv, envp, apple);
    }
    // The start routine of a program for macOS 10.7 and older finds everything on the stack: argc, argv, envp and
    // apple, each list with a null pointer behind it.
    std::vector<uint64_t> words;
    words.push_back(static_cast<uint64_t>(argc));
    for (char** list : {argv, envp, apple}) {
        for (; list && *list; ++list) words.push_back(reinterpret_cast<uint64_t>(*list));
        words.push_back(0);
    }
    return static_cast<int>(g_lib.ocerz_guest_start(entry, words.data(), words.size()));
}

}  // namespace machlator::x86
