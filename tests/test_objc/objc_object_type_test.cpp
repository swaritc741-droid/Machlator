// Room for the runtime's own objects, whoever makes them (objc::set_object_type, ObjcClass::host_alloc, register_class with
// a size for a class there is already). Up to 0.6.42 objc_alloc, which every compiler since 2018 writes for [X alloc], made
// an instance of the bare class: 8 bytes for an NSAttributedString, NSMapTable, NSIndexSet or NSValue, whose -init then
// wrote over the heap block behind it (NBA 2K26 ended in "corrupted chunk header" seconds or minutes later).
// Builds for the PC (tests/test_objc/run_objc_object_type_test.py); one of the builds is under AddressSanitizer.
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <unordered_map>

#include "../../runtime/core/logger.hpp"
#include "../../runtime/loader/macho_image.hpp"
#include "../../runtime/loader/macho_mapper.hpp"
#include "../../runtime/loader/symbol_resolver.hpp"
#include "../../runtime/objc/objc_runtime.hpp"

namespace objc = machlator::objc;

static std::map<std::string, void*> g_syms;

extern "C" {
void* mlr_objc_lookup_imp(void* self, objc::SEL op);
#if !defined(__aarch64__)
void* mlr_objc_msgSend(void* self, objc::SEL op, ...) {
    if (!self) return nullptr;
    va_list ap;
    va_start(ap, op);
    void* a = va_arg(ap, void*);
    va_end(ap);
    return reinterpret_cast<void* (*)(void*, objc::SEL, void*)>(mlr_objc_lookup_imp(self, op))(self, op, a);
}
void* mlr_objc_msgSendSuper2(objc::ObjcSuper*, objc::SEL, ...) { std::abort(); }
void* mlr_objc_msgSendSuper(objc::ObjcSuper*, objc::SEL, ...) { std::abort(); }
#endif
void* darwin_NSConcreteStackBlock[32];
void* darwin_NSConcreteMallocBlock[32];
void* darwin_NSConcreteGlobalBlock[32];
void* darwin_Block_copy(void* blk) { return blk; }
void darwin_Block_release(void*) {}
}
namespace machlator::loader {
SymbolResolver::~SymbolResolver() = default;
void SymbolResolver::register_host_symbol(const std::string& n, void* p) { g_syms[n] = p; }
void SymbolResolver::register_host_library_symbol(const std::string&, const std::string& n, void* p) { g_syms[n] = p; }
const ParsedSection* ParsedImage::find_section(const char*, const char*) const { return nullptr; }
void* LoadedImage::vm_to_host(uint64_t) const { return nullptr; }
}  // namespace machlator::loader

static int g_failed = 0, g_checks = 0;
static void check(bool ok, const std::string& what) {
    ++g_checks;
    if (!ok) {
        ++g_failed;
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    }
}
template <class F>
static F sym(const char* n) {
    void* p = g_syms[n];
    if (!p) {
        std::fprintf(stderr, "FAIL: no symbol %s\n", n);
        std::exit(1);
    }
    return reinterpret_cast<F>(p);
}
static void* send(void* to, const char* sel, void* a = nullptr) { return objc::mlr_objc_msgSend(to, objc::register_selector(sel), a); }

static int g_alive = 0;
struct TextObj : objc::ObjcObject {  // as the runtime's NSAttributedString
    std::string text = "new";
    std::unordered_map<int, int> runs;  // all zeros are not an empty one
    TextObj() { ++g_alive; }
    ~TextObj() { --g_alive; }
};

int main() {
    machlator::set_min_log_level(machlator::LogLevel::Warn);
    machlator::loader::SymbolResolver resolver;
    objc::register_objc_runtime(resolver);
    objc::ObjcClass* const root = objc::lookup_class("NSObject");

    // As in frameworks_core.cpp and frameworks_controls.inl: the names first, what is behind them later.
    objc::ObjcClass* const bare = objc::register_class("TestText", root);
    objc::ObjcClass* const mut = objc::register_class("TestMutableText", bare);
    objc::ObjcClass* const other = objc::register_class("TestOther", root);
    check(bare->instance_size == sizeof(objc::ObjcObject), "a bare class");
    check(objc::register_class("TestText", root) == bare && bare->instance_size == sizeof(objc::ObjcObject),
          "a second registration without a size changes nothing");
    objc::set_object_type<TextObj>(bare);
    objc::register_method(bare, "initWithString:", reinterpret_cast<objc::IMP>(+[](TextObj* self, objc::SEL, const char* s) -> void* {
        self->text = s;
        self->runs[1] = 2;
        return self;
    }));
    check(bare->instance_size == sizeof(TextObj), "the class has the structure's size");
    check(mut->instance_size == sizeof(TextObj), "so has a class made below it before");
    check(other->instance_size == sizeof(objc::ObjcObject) && !other->host_alloc && !root->host_alloc, "and nothing beside it");
    objc::ObjcClass* const later = objc::register_class("TestTextStorage", mut);
    check(later->instance_size == sizeof(TextObj) && later->host_alloc, "a class made below it afterwards");

    // The program's ways to an instance; a class of the program's below ours as well.
    auto* const dynamic = sym<objc::ObjcClass* (*)(void*, const char*, size_t)>("_objc_allocateClassPair")(mut, "GameText", 24);
    sym<void (*)(void*)>("_objc_registerClassPair")(dynamic);
    check(dynamic->instance_size == sizeof(TextObj) + 24, "a class of the program's has its own room behind ours");
    const auto release = sym<void (*)(void*)>("_objc_release");
    using Make = void* (*)(objc::ObjcClass*);
    static const std::pair<const char*, Make> kWays[] = {
        {"objc_alloc", +[](objc::ObjcClass* c) -> void* { return sym<Make>("_objc_alloc")(c); }},
        {"objc_allocWithZone", +[](objc::ObjcClass* c) -> void* { return sym<Make>("_objc_allocWithZone")(c); }},
        {"objc_alloc_init", +[](objc::ObjcClass* c) -> void* { return sym<Make>("_objc_alloc_init")(c); }},
        {"objc_opt_new", +[](objc::ObjcClass* c) -> void* { return sym<Make>("_objc_opt_new")(c); }},
        {"class_createInstance", +[](objc::ObjcClass* c) -> void* { return sym<void* (*)(objc::ObjcClass*, size_t)>("_class_createInstance")(c, 0); }},
        {"[X alloc]", +[](objc::ObjcClass* c) -> void* { return send(c, "alloc"); }},
        {"[X new]", +[](objc::ObjcClass* c) -> void* { return send(c, "new"); }},
        {"[X allocWithZone:]", +[](objc::ObjcClass* c) -> void* { return send(c, "allocWithZone:"); }},
    };
    const char* const kLong = "a text that is too long to lie inside of the string object itself";
    for (const auto& [name, make] : kWays) {
        for (objc::ObjcClass* c : {bare, mut, later, dynamic}) {
            const std::string what = std::string(name) + " of " + c->name;
            auto* const o = static_cast<TextObj*>(make(c));
            check(o && o->isa == c, what + ": an instance of that class");
            check(g_alive == 1 && o->text == "new" && o->runs.empty(), what + ": constructed");
            // The program's own variables behind ours are its alone.
            if (c == dynamic) std::memset(reinterpret_cast<char*>(o) + sizeof(TextObj), 0x5a, 24);
            check(send(o, "initWithString:", const_cast<char*>(kLong)) == o && o->text == kLong && o->runs.size() == 1, what + ": -init has room");
            check(objc::retain_count(o) == 1, what + ": one reference");
            release(o);
            check(g_alive == 0, what + ": destroyed with its last reference");
        }
        auto* const p = static_cast<objc::ObjcObject*>(make(other));
        check(p && p->isa == other && g_alive == 0, std::string(name) + " of a class without a structure is as ever");
        release(p);
    }

    // A size that comes with a later registration counts, a smaller one does not.
    check(objc::register_class("TestOther", root, 72) == other && other->instance_size == 72, "a size that comes later");
    objc::register_class("TestOther", root, 16);
    check(other->instance_size == 72, "never shrinks");
    // The pools keep their own way.
    void* const pool = sym<Make>("_objc_alloc_init")(objc::lookup_class("NSAutoreleasePool"));
    check(pool != nullptr && !objc::lookup_class("NSAutoreleasePool")->host_alloc, "NSAutoreleasePool is as ever");
    release(pool);

    std::printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
