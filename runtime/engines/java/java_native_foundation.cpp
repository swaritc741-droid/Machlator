// JavaNativeFoundation: the framework of macOS that the native half of Java's window toolkit (AWT, libosxapp, libosx) is
// written against. A Java runtime up to version 16 expects it from the system; without it AWT starts, but every question it
// asks Java comes back empty, and the first list of displays ends the virtual machine (Slay the Spire asks for the
// desktop's display mode before it opens its window, issue 275).
//
// Written from the framework's public interface: C functions that call Java through JNI by a description of the member
// (class, name, signature; what they look up is kept in it), text, numbers and paths from one side to the other, and a few
// classes around a reference to a Java object and around the main thread. The variadic calls take their arguments as the
// arm64 Mac passes them, a slot of eight bytes each; those of an Intel program are laid out like that by the signature
// (Varargs::kJavaSignature).
//
// Where the framework raises an Objective-C exception for a Java one (and turns it back into a Java exception where the
// native method ends), there is nothing to raise it with here: the Java exception stays pending until the native method
// returns, and the calls in between answer nothing, which comes to the same for Java.

#include "java_native_foundation.hpp"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>

#include "../../core/logger.hpp"
#include "../../frameworks/frameworks_core.hpp"
#include "../../loader/symbol_resolver.hpp"
#include "../../objc/objc_runtime.hpp"
#include "../../x86/guest.hpp"

extern "C" void* darwin_Block_copy(void* blk);
extern "C" void darwin_Block_release(void* blk);

namespace machlator::engines::java {
namespace {

constexpr const char* kTag = "MLR_JAVA";

// ---- JNI ---------------------------------------------------------------------------------------------------------------

using Env = void;  // JNIEnv*: a pointer to the table of functions
using Ref = void*;

// Places in the table of functions (the JNI specification's "Interface Function Table").
enum Jni : int {
    kFindClass = 6,
    kThrowNew = 14,
    kExceptionDescribe = 16,
    kExceptionClear = 17,
    kNewGlobalRef = 21,
    kDeleteGlobalRef = 22,
    kNewLocalRef = 25,
    kNewObjectA = 30,
    kIsInstanceOf = 32,
    kGetMethodID = 33,
    kGetFieldID = 94,
    kGetStaticMethodID = 113,
    kGetStaticFieldID = 144,
    kNewString = 163,
    kGetStringLength = 164,
    kGetStringChars = 165,
    kReleaseStringChars = 166,
    kNewObjectArray = 172,
    kNewBooleanArray = 175,
    kGetJavaVM = 219,
    kNewWeakGlobalRef = 226,
    kDeleteWeakGlobalRef = 227,
    kExceptionCheck = 228,
};
// and in the virtual machine's own
constexpr int kAttachCurrentThread = 4, kDetachCurrentThread = 5, kGetEnv = 6, kAttachCurrentThreadAsDaemon = 7;
constexpr int32_t kJniVersion = 0x00010004;

template <typename R, typename... A>
R jni(Env* env, int function, A... args) {
    auto* const table = *static_cast<void***>(env);
    return x86::callable(reinterpret_cast<R (*)(Env*, A...)>(table[function]))(env, args...);
}

std::atomic<void*> g_vm{nullptr};  // JavaVM*
std::atomic<void*> g_created_vms{nullptr};  // JNI_GetCreatedJavaVMs of the game's libjvm
thread_local int t_inside = 0;  // native methods of Java's this thread is in (JNFNativeMethodEnter)

bool pending(Env* env) { return !env || jni<uint8_t>(env, kExceptionCheck) != 0; }

// After a call into Java: an exception it left waits for the native method to end; where there is none around (the main
// thread's own events), nobody would ever take it.
void settle(Env* env) {
    if (t_inside > 0 || !pending(env)) return;
    MLR_LOGW(kTag, "a Java exception outside of any native method, dropped:");
    jni<void>(env, kExceptionDescribe);
    jni<void>(env, kExceptionClear);
}

void* java_vm() {
    if (void* vm = g_vm.load(std::memory_order_acquire)) return vm;
    void* vm = nullptr;
    int32_t n = 0;
    if (auto* find = reinterpret_cast<int32_t (*)(void**, int32_t, int32_t*)>(g_created_vms.load(std::memory_order_acquire))) {
        x86::callable(find)(&vm, 1, &n);
    }
    if (n < 1 || !vm) return nullptr;
    g_vm.store(vm, std::memory_order_release);
    return vm;
}

template <typename R>
R from_vm(void* vm, int function, Env** env) {
    auto* const table = *static_cast<void***>(vm);
    if (function == kGetEnv) {
        return x86::callable(reinterpret_cast<R (*)(void*, Env**, int32_t)>(table[function]))(vm, env, kJniVersion);
    }
    return x86::callable(reinterpret_cast<R (*)(void*, Env**, void*)>(table[function]))(vm, env, nullptr);
}

template <typename R, typename... A>
R send(void* target, const char* sel, A... args) {
    return reinterpret_cast<R (*)(void*, objc::SEL, A...)>(&objc::mlr_objc_msgSend)(target, objc::register_selector(sel), args...);
}
bool on_main() { return send<bool>(objc::lookup_class("NSThread"), "isMainThread"); }

// JNFThreadContext: what to do with a thread Java does not know. Its low bits are the caller's wishes; the runtime notes in
// a bit of its own that it was this call that made the thread known.
constexpr uint32_t kDetachAtOnce = 1u << 1, kDetachWithThread = 1u << 2, kAsDaemon = 1u << 4, kAttachedHere = 1u << 16;

Env* obtain_env(uint32_t* context) {
    void* const vm = java_vm();
    if (!vm) return nullptr;
    Env* env = nullptr;
    uint32_t wishes = context ? *context : kAsDaemon;
    if (from_vm<int32_t>(vm, kGetEnv, &env) == 0 && env) {
        if (context) *context = wishes & ~kAttachedHere;
        return env;
    }
    if (from_vm<int32_t>(vm, wishes & kAsDaemon ? kAttachCurrentThreadAsDaemon : kAttachCurrentThread, &env) != 0) return nullptr;
    if (context) *context = wishes | kAttachedHere;
    return env;
}

void release_env(Env*, uint32_t* context) {
    if (!context || !(*context & kAttachedHere)) return;
    // "When the thread ends" is now for every thread but the main one, which does not end before the program.
    if (!(*context & kDetachAtOnce) && (!(*context & kDetachWithThread) || on_main())) return;
    if (void* const vm = java_vm()) {
        auto* const table = *static_cast<void***>(vm);
        x86::callable(reinterpret_cast<int32_t (*)(void*)>(table[kDetachCurrentThread]))(vm);
    }
    *context &= ~kAttachedHere;
}

// ---- members ----------------------------------------------------------------------------------------------------------

struct ClassInfo {  // JNFClassInfo
    const char* name;
    Ref cls;  // a global reference, made at the first use
};
struct MemberInfo {  // JNFMemberInfo
    const char* name;
    const char* sig;  // the second word: what Varargs::kJavaSignature reads
    int8_t is_static;
    ClassInfo* of;
    void* id;  // jmethodID or jfieldID, at the first use
};
static_assert(offsetof(MemberInfo, sig) == 8 && offsetof(MemberInfo, of) == 24 && sizeof(MemberInfo) == 40);

Ref class_of(Env* env, ClassInfo* c) {
    if (!c) return nullptr;
    auto* const kept = reinterpret_cast<std::atomic<Ref>*>(&c->cls);
    if (Ref cls = kept->load(std::memory_order_acquire)) return cls;
    const Ref local = jni<Ref>(env, kFindClass, c->name);
    if (!local || pending(env)) return nullptr;
    const Ref global = jni<Ref>(env, kNewGlobalRef, local);
    kept->store(global, std::memory_order_release);
    return global;
}

void* id_of(Env* env, MemberInfo* m, bool field) {
    auto* const kept = reinterpret_cast<std::atomic<void*>*>(&m->id);
    if (void* id = kept->load(std::memory_order_acquire)) return id;
    const Ref cls = class_of(env, m->of);
    if (!cls) return nullptr;
    const int how = field ? (m->is_static ? kGetStaticFieldID : kGetFieldID) : (m->is_static ? kGetStaticMethodID : kGetMethodID);
    void* const id = jni<void*>(env, how, cls, m->name, m->sig);
    if (!id || pending(env)) {
        MLR_LOGW(kTag, "JavaNativeFoundation: %s has no %s %s", m->of->name, m->name, m->sig);
        return nullptr;
    }
    kept->store(id, std::memory_order_release);
    return id;
}

constexpr size_t kMaxArguments = 64;

// The slots of a variadic call as JNI's array of jvalue: a float went through `...` as a double.
void read_arguments(const char* sig, const uint64_t* slots, uint64_t (&out)[kMaxArguments]) {
    size_t n = 0;
    const char* p = sig ? std::strchr(sig, '(') : nullptr;
    if (!p) return;
    for (++p; *p && *p != ')' && n < kMaxArguments; ++n) {
        const char kind = *p;
        while (*p == '[') ++p;
        if (*p == 'L') {
            while (*p && *p != ';') ++p;
        }
        if (*p) ++p;
        uint64_t v = slots[n];
        if (kind == 'F') {
            double d;
            std::memcpy(&d, &v, sizeof d);
            const auto f = static_cast<float>(d);
            v = 0;
            std::memcpy(&v, &f, sizeof f);
        }
        out[n] = v;
    }
}

template <typename R>
R nothing() {
    if constexpr (!std::is_void_v<R>) return R{};
}

template <typename R>
R call(Env* env, int function, Ref target, MemberInfo* m, const uint64_t* slots) {
    if (!m || pending(env)) return nothing<R>();
    void* const id = id_of(env, m, false);
    if (m->is_static || function == kNewObjectA) target = class_of(env, m->of);
    if (!id || !target) {
        settle(env);
        return nothing<R>();
    }
    uint64_t arguments[kMaxArguments];
    read_arguments(m->sig, slots, arguments);
    if constexpr (std::is_void_v<R>) {
        jni<void>(env, function, target, id, static_cast<const uint64_t*>(arguments));
        settle(env);
    } else {
        const R r = jni<R>(env, function, target, id, static_cast<const uint64_t*>(arguments));
        settle(env);
        return r;
    }
}

}  // namespace

// ---- the variadic functions --------------------------------------------------------------------------------------------

#define JNF_CALLS(X)                                                                                                   \
    X(Object, void*, 36, 116) X(Boolean, uint8_t, 39, 119) X(Byte, int8_t, 42, 122) X(Char, uint16_t, 45, 125)         \
    X(Short, int16_t, 48, 128) X(Int, int32_t, 51, 131) X(Long, int64_t, 54, 134) X(Float, float, 57, 137)             \
    X(Double, double, 60, 140) X(Void, void, 63, 143)

#define JNF_VA_STUB(name, reg)               \
    ".globl " #name "\n"                     \
    ".type " #name ", %function\n"           \
    ".p2align 2\n" #name ":\n"               \
    "    mov " #reg ", sp\n"                 \
    "    b " #name "_impl\n"                 \
    ".size " #name ", .-" #name "\n"
#define X(kind, type, instance_at, static_at)                                                                          \
    extern "C" type mlr_jnf_call_##kind(void*, void*, void*, ...);                                                     \
    extern "C" type mlr_jnf_call_static_##kind(void*, void*, ...);                                                     \
    extern "C" type mlr_jnf_call_##kind##_impl(void* env, void* obj, void* m, const uint64_t* slots) {                 \
        return obj ? call<type>(env, instance_at, obj, static_cast<MemberInfo*>(m), slots) : nothing<type>();          \
    }                                                                                                                  \
    extern "C" type mlr_jnf_call_static_##kind##_impl(void* env, void* m, const uint64_t* slots) {                     \
        return call<type>(env, static_at, nullptr, static_cast<MemberInfo*>(m), slots);                                \
    }                                                                                                                  \
    __asm__(".text\n" JNF_VA_STUB(mlr_jnf_call_##kind, x3) JNF_VA_STUB(mlr_jnf_call_static_##kind, x2));
JNF_CALLS(X)
#undef X
extern "C" void* mlr_jnf_new_object(void*, void*, ...);
extern "C" void* mlr_jnf_new_object_impl(void* env, void* m, const uint64_t* slots) {
    return call<void*>(env, kNewObjectA, nullptr, static_cast<MemberInfo*>(m), slots);
}
__asm__(".text\n" JNF_VA_STUB(mlr_jnf_new_object, x2));

namespace {

// ---- fields -----------------------------------------------------------------------------------------------------------

template <typename T, int kGet, int kGetStatic>
T get_field(Env* env, Ref obj, MemberInfo* m) {
    if (!m || pending(env)) return T{};
    void* const id = id_of(env, m, true);
    const Ref target = m->is_static ? class_of(env, m->of) : obj;
    const T v = id && target ? jni<T>(env, m->is_static ? kGetStatic : kGet, target, id) : T{};
    settle(env);
    return v;
}
template <typename T, int kSet, int kSetStatic>
void set_field(Env* env, Ref obj, MemberInfo* m, T value) {
    if (!m || pending(env)) return;
    void* const id = id_of(env, m, true);
    const Ref target = m->is_static ? class_of(env, m->of) : obj;
    if (id && target) jni<void>(env, m->is_static ? kSetStatic : kSet, target, id, value);
    settle(env);
}

// ---- text, numbers, paths ---------------------------------------------------------------------------------------------

void* to_program(void* made) { return made ? objc::autorelease_made(static_cast<objc::ObjcObject*>(made)) : nullptr; }

void* java_to_text(Env* env, Ref string) {
    if (!string || pending(env)) return nullptr;
    const int32_t n = jni<int32_t>(env, kGetStringLength, string);
    const auto* const units = jni<const char16_t*>(env, kGetStringChars, string, static_cast<uint8_t*>(nullptr));
    if (!units) return nullptr;
    void* const text = frameworks::cf_make_string(frameworks::utf16_to_utf8(units, static_cast<size_t>(n)));
    jni<void>(env, kReleaseStringChars, string, units);
    return to_program(text);
}
Ref text_to_java(Env* env, const void* text) {
    if (!text || pending(env)) return nullptr;
    const std::u16string units = frameworks::cf_string_utf16(text);
    return jni<Ref>(env, kNewString, units.data(), static_cast<int32_t>(units.size()));
}

ClassInfo g_object{"java/lang/Object", nullptr}, g_number{"java/lang/Number", nullptr}, g_double{"java/lang/Double", nullptr},
    g_float{"java/lang/Float", nullptr}, g_thread{"java/lang/Thread", nullptr};
MemberInfo g_to_string{"toString", "()Ljava/lang/String;", 0, &g_object, nullptr};
MemberInfo g_long_value{"longValue", "()J", 0, &g_number, nullptr}, g_double_value{"doubleValue", "()D", 0, &g_number, nullptr};
MemberInfo g_dump_stack{"dumpStack", "()V", 1, &g_thread, nullptr};
constexpr uint64_t kNoArguments[1] = {0};

bool is_a(Env* env, Ref obj, ClassInfo* c) {
    if (!obj || pending(env)) return false;
    const Ref cls = class_of(env, c);
    return cls && jni<uint8_t>(env, kIsInstanceOf, obj, cls) != 0;
}

void* java_to_number(Env* env, Ref number) {
    if (!is_a(env, number, &g_number)) return nullptr;
    void* const cls = objc::lookup_class("NSNumber");
    if (is_a(env, number, &g_double) || is_a(env, number, &g_float)) {
        return send<void*>(cls, "numberWithDouble:", call<double>(env, 60, number, &g_double_value, kNoArguments));
    }
    return send<void*>(cls, "numberWithLongLong:", static_cast<int64_t>(call<int64_t>(env, 54, number, &g_long_value, kNoArguments)));
}

// ---- classes ----------------------------------------------------------------------------------------------------------

// JNFJObjectWrapper and JNFWeakJObjectWrapper: an Objective-C object that holds a Java one.
struct Wrapper : objc::ObjcObject {
    Ref ref = nullptr;
    bool weak = false;
    ~Wrapper() { drop(nullptr); }
    void drop(Env* env) {
        if (!ref) return;
        if (!env) env = obtain_env(nullptr);
        if (env) jni<void>(env, weak ? kDeleteWeakGlobalRef : kDeleteGlobalRef, ref);
        ref = nullptr;
    }
    void set(Env* env, Ref obj) {
        drop(env);
        if (obj && env) ref = jni<Ref>(env, weak ? kNewWeakGlobalRef : kNewGlobalRef, obj);
    }
};
struct WeakWrapper : Wrapper {
    WeakWrapper() { weak = true; }
};

template <typename T>
void wrapper_class(const char* name, objc::ObjcClass* below) {
    objc::ObjcClass* const c = objc::register_class(name, below, sizeof(T));
    objc::set_object_type<T>(c);
    objc::register_class_method(c, "wrapperWithJObject:withEnv:", x86::host_fn(+[](objc::ObjcClass* cls, objc::SEL, Ref obj, Env* env) -> void* {
        T* const w = objc::make_object<T>(cls);
        w->set(env, obj);
        return to_program(w);
    }));
    objc::register_method(c, "initWithJObject:withEnv:", x86::host_fn(+[](T* w, objc::SEL, Ref obj, Env* env) -> void* {
        if (w) w->set(env, obj);
        return w;
    }));
    objc::register_method(c, "setJObject:withEnv:", x86::host_fn(+[](T* w, objc::SEL, Ref obj, Env* env) { if (w) w->set(env, obj); }));
    objc::register_method(c, "jObject", x86::host_fn(+[](T* w, objc::SEL) -> Ref { return w ? w->ref : nullptr; }));
    objc::register_method(c, "jObjectWithEnv:", x86::host_fn(+[](T* w, objc::SEL, Env* env) -> Ref {
        return w && w->ref && env ? jni<Ref>(env, kNewLocalRef, w->ref) : nullptr;
    }));
}

std::string text_of(void* object, const char* sel) {
    void* const text = object ? send<void*>(object, sel) : nullptr;
    return text ? frameworks::cf_string_utf8(text) : std::string();
}
void throw_to_java(Env* env, void* exception) {
    if (!env || pending(env)) return;
    const std::string what = text_of(exception, "name") + ": " + text_of(exception, "reason");
    MLR_LOGW(kTag, "an Objective-C exception becomes a Java one: %s", what.c_str());
    if (const Ref cls = jni<Ref>(env, kFindClass, "java/lang/RuntimeException")) jni<int32_t>(env, kThrowNew, cls, what.c_str());
}

void call_env_block(void* block, Env* env) {
    auto* const invoke = *reinterpret_cast<void (**)(void*, Env*)>(static_cast<uint8_t*>(block) + 0x10);
    x86::callable(invoke)(block, env);
}
void call_block(void* block) {
    auto* const invoke = *reinterpret_cast<void (**)(void*)>(static_cast<uint8_t*>(block) + 0x10);
    x86::callable(invoke)(block);
}

void make_classes() {
    objc::ObjcClass* const object = objc::lookup_class("NSObject");
    wrapper_class<Wrapper>("JNFJObjectWrapper", object);
    wrapper_class<WeakWrapper>("JNFWeakJObjectWrapper", objc::lookup_class("JNFJObjectWrapper"));

    objc::ObjcClass* const exception = objc::register_class("JNFException", objc::lookup_class("NSException"));
    objc::register_class_method(exception, "throwToJava:exception:", x86::host_fn(+[](void*, objc::SEL, Env* env, void* e) { throw_to_java(env, e); }));
    objc::register_class_method(exception, "throwToJava:exception:as:",
                                x86::host_fn(+[](void*, objc::SEL, Env* env, void* e, const char*) { throw_to_java(env, e); }));

    // On a Mac it is an Objective-C exception until the native method ends, and a Java one from there on. Here it is Java's
    // at once: the method goes on to its end with it pending, as after any call that failed.
    objc::register_class_method(exception, "raise:as:reason:", x86::host_fn(+[](void*, objc::SEL, Env* env, const char* type, const char* reason) {
        if (!env || !type || pending(env)) return;
        MLR_LOGW(kTag, "%s for Java: %s", type, reason ? reason : "");
        if (const Ref cls = jni<Ref>(env, kFindClass, type)) jni<int32_t>(env, kThrowNew, cls, reason ? reason : "");
    }));

    objc::ObjcClass* const loop = objc::register_class("JNFRunLoop", object);
    objc::register_class_method(loop, "javaRunLoopMode", x86::host_fn(+[](void*, objc::SEL) -> void* {
        static void* const s_mode = frameworks::cf_make_string("AWTRunLoopMode");
        return s_mode;
    }));
    objc::register_class_method(loop, "performOnMainThread:on:withObject:waitUntilDone:",
        x86::host_fn(+[](void*, objc::SEL, objc::SEL what, void* target, void* object, bool wait) {
            if (target) send<void>(target, "performSelectorOnMainThread:withObject:waitUntilDone:", what, object, wait);
        }));
    // Blocks go the same way as selectors: AWT counts on both running in the order it asked for them.
    objc::register_class_method(loop, "mlrCallBlock:", x86::host_fn(+[](void*, objc::SEL, void* block) {
        call_block(block);
        darwin_Block_release(block);
    }));
    objc::register_class_method(loop, "performOnMainThreadWaiting:withBlock:", x86::host_fn(+[](void* self, objc::SEL, bool wait, void* block) {
        if (!block) return;
        if (wait && on_main()) return call_block(block);
        send<void>(self, "performSelectorOnMainThread:withObject:waitUntilDone:", objc::register_selector("mlrCallBlock:"),
                   darwin_Block_copy(block), wait);
    }));
}

// Whether the Java runtime brings the framework itself (arm64 builds of Java 8 and 11 do): then its own is used.
bool brought_along(const std::string& libjvm) {
    namespace fs = std::filesystem;
    fs::path home = fs::path(libjvm).parent_path();
    for (int up = 0; up < 3 && home.has_parent_path() && home.filename() != "Home"; ++up) home = home.parent_path();
    std::error_code ec;
    for (const char* folder : {"lib", "jre/lib", "Frameworks", "../Frameworks"}) {
        if (fs::exists(home / folder / "JavaNativeFoundation.framework", ec)) return true;
    }
    return false;
}

}  // namespace

void provide_native_foundation(loader::SymbolResolver& resolver, const std::string& libjvm, void* created_vms) {
    if (created_vms) g_created_vms.store(created_vms, std::memory_order_release);
    static std::atomic<bool> s_done{false};
    if (brought_along(libjvm) || s_done.exchange(true)) return;
    make_classes();
    auto add = [&](const char* name, void* address) { resolver.register_host_library_symbol("JavaNativeFoundation", name, address); };
    auto reg = [&](const char* name, auto* fn) { add(name, x86::host_fn(fn)); };

#define X(kind, type, instance_at, static_at)                                                                          \
    add("_JNFCall" #kind "Method", x86::host_varargs<type (*)(void*, void*, void*)>(                                   \
        reinterpret_cast<const void*>(&mlr_jnf_call_##kind), x86::Varargs::kJavaSignature, 2));                        \
    add("_JNFCallStatic" #kind "Method", x86::host_varargs<type (*)(void*, void*)>(                                    \
        reinterpret_cast<const void*>(&mlr_jnf_call_static_##kind), x86::Varargs::kJavaSignature, 1));
    JNF_CALLS(X)
#undef X
    add("_JNFNewObject", x86::host_varargs<void* (*)(void*, void*)>(reinterpret_cast<const void*>(&mlr_jnf_new_object),
                                                                     x86::Varargs::kJavaSignature, 1));

#define FIELD(kind, type, get, set, get_static, set_static)                                                            \
    reg("_JNFGet" #kind "Field", &get_field<type, get, get_static>);                                                   \
    reg("_JNFSet" #kind "Field", &set_field<type, set, set_static>);                                                   \
    reg("_JNFGetStatic" #kind "Field", +[](Env* env, MemberInfo* m) -> type { return get_field<type, get, get_static>(env, nullptr, m); }); \
    reg("_JNFSetStatic" #kind "Field", +[](Env* env, MemberInfo* m, type v) { set_field<type, set, set_static>(env, nullptr, m, v); });
    FIELD(Object, Ref, 95, 104, 145, 154)
    FIELD(Boolean, uint8_t, 96, 105, 146, 155)
    FIELD(Byte, int8_t, 97, 106, 147, 156)
    FIELD(Char, uint16_t, 98, 107, 148, 157)
    FIELD(Short, int16_t, 99, 108, 149, 158)
    FIELD(Int, int32_t, 100, 109, 150, 159)
    FIELD(Long, int64_t, 101, 110, 151, 160)
    FIELD(Float, float, 102, 111, 152, 161)
    FIELD(Double, double, 103, 112, 153, 162)
#undef FIELD

#define ARRAY(kind, at) \
    reg("_JNFNew" #kind "Array", +[](Env* env, int32_t n) -> Ref { return pending(env) ? nullptr : jni<Ref>(env, at, n); });
    ARRAY(Boolean, kNewBooleanArray)
    ARRAY(Byte, kNewBooleanArray + 1)
    ARRAY(Char, kNewBooleanArray + 2)
    ARRAY(Short, kNewBooleanArray + 3)
    ARRAY(Int, kNewBooleanArray + 4)
    ARRAY(Long, kNewBooleanArray + 5)
    ARRAY(Float, kNewBooleanArray + 6)
    ARRAY(Double, kNewBooleanArray + 7)
#undef ARRAY
    // the names of Java's exceptions, each a variable that holds a C string
    static const struct {
        const char* symbol;
        const char* type;
    } s_exceptions[] = {
        {"_kNullPointerException", "java/lang/NullPointerException"},   {"_kIllegalArgumentException", "java/lang/IllegalArgumentException"},
        {"_kRuntimeException", "java/lang/RuntimeException"},           {"_kNoSuchMethodException", "java/lang/NoSuchMethodException"},
        {"_kClassNotFoundException", "java/lang/ClassNotFoundException"}, {"_kIOException", "java/io/IOException"},
        {"_kOutOfMemoryError", "java/lang/OutOfMemoryError"},           {"_kIndexOutOfBoundsException", "java/lang/IndexOutOfBoundsException"},
        {"_kIllegalStateException", "java/lang/IllegalStateException"}, {"_kInternalError", "java/lang/InternalError"},
        {"_kUnsupportedOperationException", "java/lang/UnsupportedOperationException"},
    };
    for (const auto& e : s_exceptions) add(e.symbol, const_cast<const char**>(&e.type));

    reg("_JNFNewObjectArray", +[](Env* env, ClassInfo* c, int32_t n) -> Ref {
        if (pending(env)) return nullptr;
        const Ref cls = class_of(env, c);
        return cls ? jni<Ref>(env, kNewObjectArray, n, cls, static_cast<Ref>(nullptr)) : nullptr;
    });
    reg("_JNFIsInstanceOf", +[](Env* env, Ref obj, ClassInfo* c) -> uint8_t { return is_a(env, obj, c); });

    reg("_JNFNewGlobalRef", +[](Env* env, Ref obj) -> Ref { return obj && env ? jni<Ref>(env, kNewGlobalRef, obj) : nullptr; });
    reg("_JNFDeleteGlobalRef", +[](Env* env, Ref obj) { if (obj && env) jni<void>(env, kDeleteGlobalRef, obj); });
    reg("_JNFNewWeakGlobalRef", +[](Env* env, Ref obj) -> Ref { return obj && env ? jni<Ref>(env, kNewWeakGlobalRef, obj) : nullptr; });
    reg("_JNFDeleteWeakGlobalRef", +[](Env* env, Ref obj) { if (obj && env) jni<void>(env, kDeleteWeakGlobalRef, obj); });

    reg("_JNFNativeMethodEnter", +[](Env* env) -> void* {
        if (env && !g_vm.load(std::memory_order_relaxed)) {
            void* vm = nullptr;
            if (jni<int32_t>(env, kGetJavaVM, &vm) == 0 && vm) g_vm.store(vm, std::memory_order_release);
        }
        ++t_inside;
        return objc::autorelease_pool_push();
    });
    reg("_JNFNativeMethodExit", +[](void* token) {
        if (t_inside > 0) --t_inside;
        objc::autorelease_pool_pop(token);
    });
    reg("_JNFObtainEnv", +[](uint32_t* context) -> Env* { return obtain_env(context); });
    reg("_JNFReleaseEnv", +[](Env* env, uint32_t* context) { release_env(env, context); });
    reg("_JNFPerformEnvBlock", +[](uint32_t wishes, void* block) {
        uint32_t context = wishes;
        Env* const env = block ? obtain_env(&context) : nullptr;
        if (!env) return;
        {
            const objc::AutoreleasePoolScope pool;
            call_env_block(block, env);
        }
        settle(env);
        release_env(env, &context);
    });

    reg("_JNFJavaToNSString", &java_to_text);
    reg("_JNFNSToJavaString", &text_to_java);
    // On a Mac these change between composed and decomposed letters; Android's file names are what they are.
    reg("_JNFNormalizedNSStringForPath", &java_to_text);
    reg("_JNFNormalizedJavaStringForPath", &text_to_java);
    reg("_JNFGetStringUTF16UniChars", +[](Env* env, Ref string) -> const char16_t* {
        return string && !pending(env) ? jni<const char16_t*>(env, kGetStringChars, string, static_cast<uint8_t*>(nullptr)) : nullptr;
    });
    reg("_JNFReleaseStringUTF16UniChars", +[](Env* env, Ref string, const char16_t* units) {
        if (env && string && units) jni<void>(env, kReleaseStringChars, string, units);
    });
    reg("_JNFJavaToNSNumber", &java_to_number);
    reg("_JNFObjectToString", +[](Env* env, Ref obj) -> void* {
        return obj ? java_to_text(env, call<Ref>(env, 36, obj, &g_to_string, kNoArguments)) : nullptr;
    });
    reg("_JNFNSTimeIntervalToJavaMillis", +[](double since_2001) -> int64_t {
        return static_cast<int64_t>((since_2001 + frameworks::kReferenceDateUnix) * 1000.0);
    });
    reg("_JNFJavaMillisToNSTimeInterval", +[](int64_t millis) -> double {
        return static_cast<double>(millis) / 1000.0 - frameworks::kReferenceDateUnix;
    });
    reg("_JNFDumpJavaStack", +[](Env* env) { call<void>(env, 143, nullptr, &g_dump_stack, kNoArguments); });

    static void* s_started = frameworks::framework_string_constant("JNFRunLoopDidStartNotification");
    add("_JNFRunLoopDidStartNotification", &s_started);
    MLR_LOGI(kTag, "JavaNativeFoundation: the runtime's own (this Java runtime expects the system's)");
}

}  // namespace machlator::engines::java
