// What run_swift_test.py asks of the runtime with Swift's libraries loaded. The calls are those a compiler would write
// for the Swift line above them: `swiftcall` is Swift's own convention (clang knows it), the names are mangled Swift.
#include <errno.h>
#include <malloc.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "objc/objc_runtime.hpp"
#include "swift_bench.hpp"

using namespace machlator;

extern "C" void* darwin_Block_copy(void* blk);
extern "C" void darwin_Block_release(void* blk);
extern "C" void darwin_os_unfair_lock_lock_with_flags(uint32_t* lock, uint32_t flags);
extern "C" void* mlr_objc_msgSend(void* self, objc::SEL op, ...);

void more_of_libsystem(loader::SymbolResolver& r);  // pc_libsystem.cpp

#define SWIFTCC __attribute__((swiftcall))
#define SELF __attribute__((swift_context))
#define OUT __attribute__((swift_indirect_result))

namespace bench {
// On a phone these come from runtime/frameworks (darwin_compat_shims.cpp), which the bench is built without, or have no
// use there (the x86-64 names: long double, __bzero, stat$INODE64).
void register_extra(loader::SymbolResolver& r) {
    // Only what is missing: with BENCH_FOUNDATION the runtime's own functions are there.
    auto reg = [&](const char* name, auto fn) {
        if (!std::getenv("BENCH_FOUNDATION") || !r.find("", name)) r.register_host_symbol(name, reinterpret_cast<void*>(fn));
    };
    reg("__Block_copy", &darwin_Block_copy);
    reg("__Block_release", &darwin_Block_release);
    reg("___bzero", +[](void* p, size_t n) { std::memset(p, 0, n); });
    reg("_asprintf", &asprintf);
    reg("_backtrace", +[](void**, int) { return 0; });
    reg("_environ", &environ);
    reg("_mach_port_deallocate", +[](uint32_t, uint32_t) { return 0; });
    reg("_task_threads", +[](uint32_t, void**, uint32_t* n) { return *n = 0, 5; });
    reg("_vm_deallocate", +[](uint32_t, uintptr_t, uintptr_t) { return 0; });
    reg("_malloc_default_zone", +[]() -> void* { static int zone; return &zone; });
    reg("_malloc_zone_from_ptr", +[](const void*) -> void* { return nullptr; });
    reg("_malloc_size", +[](const void* p) { return malloc_usable_size(const_cast<void*>(p)); });
    reg("_os_log_create", +[](const char*, const char*) -> void* { static int log; return &log; });
    reg("_os_unfair_lock_lock", +[](uint32_t* l) { darwin_os_unfair_lock_lock_with_flags(l, 0); });
    reg("_sigaltstack", +[](const void*, void*) { return 0; });
    reg("_waitpid", &waitpid);
    // x86-64 macOS kept its old `struct stat` under the plain names: the runtime's functions are the new ones.
    for (const char* name : {"_stat", "_fstat", "_lstat", "_fstatat", "_opendir", "_readdir", "_readdir_r", "_statfs", "_fstatfs"}) {
        if (void* p = r.find("libSystem.B.dylib", name)) r.register_host_symbol(std::string(name) + "$INODE64", p);
    }
    more_of_libsystem(r);
    using L = long double;
#define MLR_MATH1(name) reg("_" #name, static_cast<L (*)(L)>(&::name));
    MLR_MATH1(ceill) MLR_MATH1(floorl) MLR_MATH1(rintl) MLR_MATH1(nearbyintl) MLR_MATH1(roundl) MLR_MATH1(truncl)
    MLR_MATH1(cosl) MLR_MATH1(sinl) MLR_MATH1(expl) MLR_MATH1(exp2l) MLR_MATH1(logl) MLR_MATH1(log2l) MLR_MATH1(log10l)
#undef MLR_MATH1
    reg("_fmal", static_cast<L (*)(L, L, L)>(&::fmal));
    reg("_fmodl", static_cast<L (*)(L, L)>(&::fmodl));
    reg("_remainderl", static_cast<L (*)(L, L)>(&::remainderl));
}

namespace {
template <typename Fn>
Fn* fn(const char* name) {
    return reinterpret_cast<Fn*>(symbol(name));
}
template <typename R = void*, typename... A>
R msg(void* self, const char* sel, A... a) {
    return reinterpret_cast<R (*)(void*, objc::SEL, A...)>(&mlr_objc_msgSend)(self, objc::register_selector(sel), a...);
}

// --- Swift's String: two words. Up to 15 bytes of ASCII lie in the words themselves.
struct Str {
    uint64_t a, b;
};
Str small(const char* s) {
    uint8_t raw[16] = {};
    const size_t n = std::strlen(s);
    std::memcpy(raw, s, n);
    raw[15] = static_cast<uint8_t>(0xE0 | n);
    Str out;
    std::memcpy(&out, raw, 16);
    return out;
}
// The other way, through ContiguousArray(s.utf8CString): what a small string or a native one holds.
std::string text(Str s) {
    if ((s.b >> 60) == 0xE || (s.b >> 60) == 0xA) {  // small
        char raw[17] = {};
        std::memcpy(raw, &s, 16);
        return std::string(raw, (s.b >> 56) & 0xF);
    }
    // A native or an immortal one: 32 bytes before its text (StringObject.swift).
    const char* p = reinterpret_cast<const char*>((s.b & 0x0FFFFFFFFFFFFFFFull) + 32);
    return std::string(p, s.a & 0x0000FFFFFFFFFFFFull);
}
struct TypeName {
    const char* data;
    size_t length;
};
std::string type_name(const void* metadata) {
    const TypeName n = fn<SWIFTCC TypeName(const void*, bool)>("_swift_getTypeName")(metadata, true);
    return std::string(n.data, n.length);
}
// The type of a mangled name without symbolic references ("SaySiG").
const void* type_of(const char* mangled) {
    return fn<SWIFTCC const void*(const char*, size_t, const void*, const void*)>("_swift_getTypeByMangledNameInContext")(
        mangled, std::strlen(mangled), nullptr, nullptr);
}
struct Any {  // an existential container without protocols
    uint64_t buffer[3];
    const void* type;
};

void is(const std::string& got, const char* wanted, const char* what) {
    if (got != wanted) std::printf("     got '%s', wanted '%s'\n", got.c_str(), wanted);
    check(got == wanted, what);
}

// --- cases ---------------------------------------------------------------------------------------------------------------
void core() {
    const void* const int_type = symbol("_$sSiN");
    const void* const string_type = symbol("_$sSSN");
    is(type_name(int_type), "Swift.Int", "the name of Int");
    // Types by name: the library's own records, generic types built while the program runs.
    is(type_name(type_of("SaySiG")), "Swift.Array<Swift.Int>", "Array<Int>");
    is(type_name(type_of("SDySSSaySdGG")), "Swift.Dictionary<Swift.String, Swift.Array<Swift.Double>>",
       "Dictionary<String, [Double]>");
    is(type_name(type_of("SiSg")), "Swift.Optional<Swift.Int>", "Int?");
    is(type_name(type_of("Si_SSt")), "(Swift.Int, Swift.String)", "a tuple");
    // Conformances: looked for in the records of every loaded image.
    auto* conforms = fn<const void*(const void*, const void*)>("_swift_conformsToProtocol");
    check(conforms(int_type, symbol("_$sSHMp")) == symbol("_$sSiSHsWP"), "Int is Hashable");
    check(conforms(type_of("SaySiG"), symbol("_$sSHMp")) != nullptr, "Array<Int> is Hashable, for Int is");
    check(conforms(type_of("yp"), symbol("_$sSHMp")) == nullptr, "Any is not Hashable");

    // "ab" + "cd"; 15 bytes and more leave the words and are allocated.
    auto* add = fn<SWIFTCC Str(uint64_t, uint64_t, uint64_t, uint64_t)>("_$sSS1poiyS2S_SStFZ");
    const Str x = small("Swift inside "), y = small("Machlator, ");
    const Str xy = add(x.a, x.b, y.a, y.b);
    is(text(xy), "Swift inside Machlator, ", "a string of 24 bytes");
    auto* count = fn<SWIFTCC int64_t(uint64_t, uint64_t)>("_$sSS5countSivg");
    check(count(xy.a, xy.b) == 24, "its count");

    // String(describing: x)
    auto* describe = fn<SWIFTCC Str(const void*, const void*)>("_$sSS10describingSSx_tclufC");
    auto described = [&](auto v, const void* type) {
        alignas(16) uint8_t copy[64] = {};  // consumed by the call
        std::memcpy(copy, &v, sizeof(v));
        return text(describe(copy, type));
    };
    is(described(int64_t{-42}, int_type), "-42", "an Int as text");
    is(described(3.25, symbol("_$sSdN")), "3.25", "a Double as text");

    // let a = [1, 2, 3]: Array(_uninitializedCount) through the generic class _ContiguousArrayStorage<Int>
    struct ArrayAndBase {
        void* array;
        void* base;
    };
    auto* make = fn<SWIFTCC ArrayAndBase(int64_t, const void*)>("_$ss27_allocateUninitializedArrayySayxG_BptBwlF");
    const ArrayAndBase ints = make(3, int_type);
    for (int i = 0; i < 3; ++i) static_cast<int64_t*>(ints.base)[i] = i + 1;
    is(described(ints.array, type_of("SaySiG")), "[1, 2, 3]", "an array as text");

    // var d: [String: Int] = [:]; d["one"] = 1
    const void* const dict_type = type_of("SDySSSiG");
    (void)dict_type;
    void* dict = symbol("__swiftEmptyDictionarySingleton");
    auto* set = fn<SWIFTCC void(void* value, void* key, const void* metadata, SELF void* self)>("_$sSDyq_Sgxcis");
    if (dict && set) {
        for (int64_t i = 0; i < 100; ++i) {
            char k[16];
            std::snprintf(k, sizeof(k), "key %d", static_cast<int>(i));
            struct {
                int64_t v;
                uint8_t none;
            } value{i * 10, 0};
            Str key = small(k);
            set(&value, &key, dict_type, &dict);
        }
        auto* size = fn<SWIFTCC int64_t(void*, const void*, const void*, const void*)>("_$sSD5countSivg");
        check(size(dict, string_type, int_type, symbol("_$sSSSHsWP")) == 100, "a dictionary of 100 keys");
        struct {
            int64_t v = 0;
            uint8_t none = 9;
        } value;
        Str key = small("key 77");
        fn<SWIFTCC void(OUT void*, void*, void*, const void*, const void*, const void*)>("_$sSDyq_Sgxcig")(
            &value, &key, dict, string_type, int_type, symbol("_$sSSSHsWP"));
        check(value.none == 0 && value.v == 770, "a value found by its key");
    }

    // (x as Any) as? Int
    auto* cast = fn<bool(void*, void*, const void*, const void*, unsigned long)>("_swift_dynamicCast");
    Any any{{42, 0, 0}, int_type};
    int64_t out = 0;
    check(cast(&out, &any, type_of("yp"), int_type, 0) && out == 42, "Any as? Int");
    Any text_any{{0, 0, 0}, string_type};
    const Str word = small("word");
    std::memcpy(text_any.buffer, &word, 16);
    check(!cast(&out, &text_any, type_of("yp"), int_type, 0), "a String as? Int is nil");

    // print("hello", 7)
    const ArrayAndBase items = make(2, type_of("yp"));
    auto* first = static_cast<Any*>(items.base);
    const Str hello = small("hello");
    first[0].type = string_type;
    std::memcpy(first[0].buffer, &hello, 16);
    first[1] = Any{{7, 0, 0}, int_type};
    const Str space = small(" "), line = small("\n");
    std::printf("     print() says: ");
    std::fflush(stdout);
    fn<SWIFTCC void(void*, uint64_t, uint64_t, uint64_t, uint64_t)>("_$ss5print_9separator10terminatoryypd_S2StF")(
        items.array, space.a, space.b, line.a, line.b);
    std::fflush(stdout);
    check(true, "print returns");
}

char err_key;
void objects() {
    const void* const int_type = symbol("_$sSiN");
    auto* storage = fn<SWIFTCC std::pair<const void*, size_t>(size_t, const void*)>("_$ss23_ContiguousArrayStorageCMa");
    auto* const cls = static_cast<objc::ObjcClass*>(const_cast<void*>(storage(0, int_type).first));
    is(type_name(cls), "Swift._ContiguousArrayStorage<Swift.Int>", "a generic class");
    // The library brings this one ready made. Swift ends the names of generic classes with '$' for ObjC.
    is(objc::class_name(cls) ? objc::class_name(cls) : "", "_TtGCs23_ContiguousArrayStorageSi_$", "the name ObjC gives it");
    auto* const made = static_cast<objc::ObjcClass*>(const_cast<void*>(storage(0, type_of("SaySdG")).first));
    is(type_name(made), "Swift._ContiguousArrayStorage<Swift.Array<Swift.Double>>", "one that is made while the program runs");
    is(fn<const char*(void*)>("_class_getName")(made), "_TtGCs23_ContiguousArrayStorageGSaSd__$", "its name is asked for when needed");
    check(fn<void*(const char*)>("_objc_getClass")("_TtGCs23_ContiguousArrayStorageGSaSd__$") == made, "and finds it");
    check(fn<void*(void*)>("_class_getSuperclass")(made) == fn<void*(void*)>("_class_getSuperclass")(cls),
          "both have one superclass");
    check(objc::guest_class(objc::host_class(cls)) == cls, "the program keeps seeing Swift's own class object");

    auto* retain = fn<void*(void*)>("_objc_retain");
    auto* release = fn<void(void*)>("_objc_release");
    auto* count = fn<size_t(void*)>("_swift_retainCount");
    struct ArrayAndBase {
        void* array;
        void* base;
    };
    auto* make = fn<SWIFTCC ArrayAndBase(int64_t, const void*)>("_$ss27_allocateUninitializedArrayySayxG_BptBwlF");
    void* const obj = make(4, int_type).array;
    check(*static_cast<void**>(obj) == cls, "an object of it begins with the class");
    check(count(obj) == 1, "one reference");
    retain(obj);
    check(count(obj) == 2, "objc_retain counts in the object's own header");
    release(obj);
    check(count(obj) == 1, "objc_release too");
    check(msg<void*>(obj, "class") == cls, "-class answers the class object");
    check(fn<void*(void*)>("_object_getClass")(obj) == cls, "object_getClass too");
    auto* const root = fn<void*(const char*)>("_objc_getClass")("_TtCs12_SwiftObject");
    check(root != nullptr && root == symbol("_OBJC_CLASS_$__TtCs12_SwiftObject"), "objc_getClass finds Swift's root class");
    void* const ns = fn<void*(const char*)>("_objc_getClass")("NSObject");
    check(msg<bool>(obj, "isKindOfClass:", ns), "an array's storage is an NSObject (an NSArray where there is one)");
    // class ManagedBuffer<Header, Element>: nothing of ObjC's above it
    const void* const buffer_type = type_of("s13ManagedBufferCySiSiG");
    is(type_name(buffer_type), "Swift.ManagedBuffer<Swift.Int, Swift.Int>", "a class of Swift's own");
    void* const buffer = fn<void*(const void*, size_t, size_t)>("_swift_allocObject")(buffer_type, 32, 15);
    std::memset(static_cast<char*>(buffer) + 16, 0, 16);
    check(msg<void*>(buffer, "self") == buffer, "-self");
    check(msg<bool>(buffer, "isKindOfClass:", root), "isKindOfClass: its root");
    check(!msg<bool>(buffer, "isKindOfClass:", ns), "it is no NSObject");
    check(fn<void*(void*)>("_class_getSuperclass")(root) == nullptr, "Swift's root has no superclass");
    retain(buffer);
    check(msg<size_t>(buffer, "retainCount") == 2, "-retainCount");
    release(buffer);
    fn<void(void*, void*, void*, uintptr_t)>("_objc_setAssociatedObject")(buffer, &err_key, obj, 1);
    check(fn<void*(void*, void*)>("_objc_getAssociatedObject")(buffer, &err_key) == obj && count(obj) == 2, "a value hung on it");
    release(buffer);
    check(count(obj) == 1, "goes with it");

    void* pool = fn<void*()>("_objc_autoreleasePoolPush")();
    retain(obj);
    fn<void*(void*)>("_objc_autorelease")(obj);
    check(count(obj) == 2, "autoreleased: the pool's reference is still there");
    fn<void(void*)>("_objc_autoreleasePoolPop")(pool);
    check(count(obj) == 1, "the pool lets it go");

    void* weak = nullptr;
    fn<void*(void**, void*)>("_objc_initWeak")(&weak, obj);
    void* got = fn<void*(void**)>("_objc_loadWeakRetained")(&weak);
    check(got == obj && count(obj) == 2, "a __weak variable of ObjC gives the object");
    release(got);
    release(obj);
    check(fn<void*(void**)>("_objc_loadWeakRetained")(&weak) == nullptr && weak == nullptr, "and nil once it is gone");
    fn<void(void**)>("_objc_destroyWeak")(&weak);

    // Swift's own weak reference
    void* const second = make(4, int_type).array;
    uint64_t own[2] = {};
    fn<void*(void*, void*)>("_swift_weakInit")(own, second);
    got = fn<void*(void*)>("_swift_weakLoadStrong")(own);
    check(got == second, "a weak variable of Swift gives the object");
    fn<void(void*)>("_swift_release")(got);
    fn<void(void*)>("_swift_release")(second);
    check(fn<void*(void*)>("_swift_weakLoadStrong")(own) == nullptr, "and nil once it is gone");
    fn<void(void*)>("_swift_weakDestroy")(own);

    // An object of ObjC in Swift's hands: swift_unknownObjectRetain is objc_retain here
    void* const plain = msg(msg(ns, "alloc"), "init");
    const auto object_type = fn<const void*(void*)>("_swift_getObjectType")(plain);
    is(type_name(object_type), "NSObject", "the Swift type of an NSObject");
    auto* cast = fn<bool(void*, void*, const void*, const void*, unsigned long)>("_swift_dynamicCast");
    void* source = plain;
    void* target = nullptr;
    check(cast(&target, &source, type_of("yXl"), object_type, 0) && target == plain, "AnyObject as? NSObject");
    const void* conformance = fn<const void*(const void*, const void*)>("_swift_conformsToProtocol")(object_type, symbol("_$sSHMp"));
    check(conformance == nullptr, "a plain NSObject is not Hashable without the overlay");
}

// Metadata, conformances and reference counts from many threads at once.
void threads() {
    std::atomic<int> bad{0};
    std::vector<std::thread> all;
    const char* const names[] = {"SaySiG", "SaySSG", "SDySSSiG", "SDySiSSG", "ShySiG", "SaySaySiGG", "SaySdSgG", "SDySSSaySiGG"};
    auto* retain = fn<void*(void*)>("_objc_retain");
    auto* release = fn<void(void*)>("_objc_release");
    struct ArrayAndBase {
        void* array;
        void* base;
    };
    auto* make = fn<SWIFTCC ArrayAndBase(int64_t, const void*)>("_$ss27_allocateUninitializedArrayySayxG_BptBwlF");
    auto* conforms = fn<const void*(const void*, const void*)>("_swift_conformsToProtocol");
    void* const shared = make(4, symbol("_$sSiN")).array;
    for (int t = 0; t < 12; ++t) {
        all.emplace_back([&, t] {
            for (int i = 0; i < 400; ++i) {
                const void* type = type_of(names[(i + t) % 8]);
                if (!type || type_name(type).empty()) ++bad;
                if (!conforms(type, symbol("_$sSHMp"))) ++bad;
                void* mine = make(i % 5 + 1, type).array;  // a class of its own for every element type
                std::memset(static_cast<char*>(mine) + 32, 0, 8);
                retain(shared);
                retain(mine);
                release(mine);
                release(shared);
            }
        });
    }
    for (auto& t : all) t.join();
    check(bad == 0, "twelve threads ask for types and conformances");
    check(fn<size_t(void*)>("_swift_retainCount")(shared) == 1, "and count one object's references");
}
}  // namespace

int run(const char* which, int, char**) {
    if (std::strcmp(which, "system") == 0) return system_calls();
    std::string err;
    loader::LoadedImage* const lib =
        dyld().load_image(dyld().system_library_file("/usr/lib/swift/libswiftCore.dylib"), err, true);
    if (!lib) std::printf("load: %s\n", err.c_str());
    check(lib != nullptr, "libswiftCore is loaded and its initializers ran");
    if (lib) {
        const std::string name = which;
        if (name == "core") core();
        if (name == "objects") objects();
        if (name == "threads") threads();
    }
    std::printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
}  // namespace bench
