// What the libraries of the Swift toolchain ask of libSystem and no game had asked before (libswiftCore,
// libswift_Concurrency of Swift 6.3). The libraries themselves are Apple's own, loaded as guest images
// (DyldRuntime::set_system_library_dir); the Objective-C side is in objc_runtime.cpp.
#include "darwin_swift_support.hpp"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>

#include "../core/logger.hpp"
#include "../loader/dyld_compat.hpp"
#include "../loader/symbol_resolver.hpp"
#include "../x86/guest.hpp"
#include "darwin_tsd.hpp"
#include "swift_ticks.hpp"

extern "C" {
void darwin_dispatch_assert_queue(void* queue);
void darwin_dispatch_main();
void darwin_dispatch_after_f(uint64_t when, void* queue, void* context, void (*fn)(void*));
void darwin_dispatch_source_set_timer(void* source, uint64_t start, uint64_t interval, uint64_t leeway);
int darwin_qos_class_self();
}

namespace machlator::darwin {
namespace {
constexpr const char* kTag = "MLR_SWIFT";
loader::DyldRuntime* g_dyld = nullptr;

// _NSGetMachExecuteHeader: the mach_header of the program itself.
const void* machexec_header() {
    const uint32_t n = g_dyld ? g_dyld->image_count() : 0;
    for (uint32_t i = 0; i < n; ++i) {
        const auto* h = static_cast<const uint32_t*>(g_dyld->image_header(i));
        if (h && h[3] == 2 /* MH_EXECUTE */) return h;
    }
    return nullptr;
}

// os_system_version_get_current_version: the version this runtime reports everywhere (kern.osproductversion).
struct SystemVersion {
    uint32_t major, minor, patch;
};
int system_version(SystemVersion* out) {
    if (out) *out = {15, 5, 0};
    return 0;
}

// csops(CS_OPS_STATUS): no code signing flags, so none of what a hardened or a system process gets.
int csops_none(int /*pid*/, unsigned /*ops*/, void* out, size_t size) {
    if (out) std::memset(out, 0, size);
    return 0;
}

#if defined(__aarch64__)
// Dispatch's calls that carry a moment, for a caller in libswift_Concurrency, whose arm64 half counts in ticks
// (swift_ticks.hpp). Everyone else gets the functions as they were.
bool counts_in_ticks(const void* caller) {
    uintptr_t base = 0;
    const char* name = nullptr;
    return g_dyld && g_dyld->find_image_for_address(reinterpret_cast<uintptr_t>(caller), base, name) && name &&
           std::strstr(name, "libswift_Concurrency") != nullptr;
}

uint64_t (*g_dispatch_time)(uint64_t, int64_t) = nullptr;

void ticks_after_f(uint64_t when, void* queue, void* context, void (*fn)(void*)) {
    darwin_dispatch_after_f(counts_in_ticks(__builtin_return_address(0)) ? deadline_from_ticks(when) : when, queue, context, fn);
}

void ticks_source_set_timer(void* source, uint64_t start, uint64_t interval, uint64_t leeway) {
    darwin_dispatch_source_set_timer(source, counts_in_ticks(__builtin_return_address(0)) ? deadline_from_ticks(start) : start,
                                     interval, leeway);
}

// Not asked for by Swift 6.3; the library an older program brings along makes some of its deadlines with it.
uint64_t ticks_dispatch_time(uint64_t when, int64_t delta) {
    if (!counts_in_ticks(__builtin_return_address(0))) return g_dispatch_time(when, delta);
    return deadline_in_ticks(g_dispatch_time(deadline_from_ticks(when), delta));
}
#endif
}  // namespace

void register_swift_support(loader::SymbolResolver& resolver, loader::DyldRuntime* dyld, const std::string& program_name) {
    g_dyld = dyld;
    static std::string s_name;
    static const char* s_progname = nullptr;
    s_name = program_name;
    s_progname = s_name.c_str();
    auto reg = [&](const char* name, auto fn) {
        resolver.register_host_library_symbol("libSystem.B.dylib", name, ::machlator::x86::host_fn(fn));
    };
    reg("__NSGetMachExecuteHeader", &machexec_header);
    reg("___progname", &s_progname);
    reg("___modti3", +[](__int128 a, __int128 b) -> __int128 { return a % b; });
    reg("___umodti3", +[](unsigned __int128 a, unsigned __int128 b) -> unsigned __int128 { return a % b; });
    // Whether the pointer is one of the ObjC constants dyld put into its shared cache: there is no such cache here.
    reg("__dyld_is_objc_constant", +[](int, const void*) -> bool { return false; });
    reg("_csops", &csops_none);
    reg("_os_system_version_get_current_version", &system_version);
    reg("_pthread_key_init_np", &tsd_key_init);
    // Signposts are for Instruments: nobody records them.
    reg("_os_signpost_enabled", +[](void*) -> bool { return false; });
    reg("_os_signpost_id_generate", +[](void*) -> uint64_t {
        static std::atomic<uint64_t> s_next{1};
        return s_next.fetch_add(1, std::memory_order_relaxed);
    });
    reg("_os_signpost_id_make_with_pointer", +[](void*, const void* p) -> uint64_t { return reinterpret_cast<uintptr_t>(p); });
    reg("__os_signpost_emit_with_name_impl",
        +[](void*, void*, uint8_t, uint64_t, const char*, const char*, uint8_t*, uint32_t) {});
    // Concurrency.
    reg("_dispatch_assert_queue$V2", &darwin_dispatch_assert_queue);
    reg("_dispatch_main", &darwin_dispatch_main);
    reg("_qos_class_self", &darwin_qos_class_self);
#if defined(__aarch64__)
    reg("_dispatch_after_f", &ticks_after_f);
    reg("_dispatch_source_set_timer", &ticks_source_set_timer);
    if (void* was = resolver.find("libSystem.B.dylib", "_dispatch_time"); was && was != reinterpret_cast<void*>(&ticks_dispatch_time)) {
        g_dispatch_time = reinterpret_cast<uint64_t (*)(uint64_t, int64_t)>(was);
        reg("_dispatch_time", &ticks_dispatch_time);
    }
#endif
    // The voucher (Mach's record of whom work is done for) travels with a task; there are none here.
    reg("_voucher_copy", +[]() -> void* { return nullptr; });
    reg("_voucher_adopt", +[](void*) -> void* { return nullptr; });
    MLR_LOGI(kTag, "Swift's own libraries: what they ask of libSystem is there (program '%s')", s_progname);
}
}  // namespace machlator::darwin