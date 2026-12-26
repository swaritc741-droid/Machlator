// Instance variables a program adds to a class it makes at run time (class_addIvar between objc_allocateClassPair and
// objc_registerClassPair), as Rust's objc2 does for Godot's AccessKit: where they lie, that a pointer to one stays good while
// others are added, and when adding is refused.
//
// Runs on this PC (tests/test_objc/run_objc_added_ivars_test.py) against the ObjC runtime alone, through the functions as a
// program's image finds them.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

#include "runtime/loader/symbol_resolver.hpp"
#include "runtime/objc/objc_runtime.hpp"

namespace objc = machlator::objc;

static std::map<std::string, void*> g_registered;
namespace machlator::loader {
SymbolResolver::~SymbolResolver() = default;
void SymbolResolver::register_host_symbol(const std::string& name, void* addr) { g_registered[name] = addr; }
void SymbolResolver::register_host_library_symbol(const std::string&, const std::string& name, void* addr) { g_registered[name] = addr; }
}  // namespace machlator::loader

static int g_checks = 0;
static int g_failed = 0;

static void check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) {
        ++g_failed;
        std::fprintf(stderr, "FAIL: %s\n", what);
    }
}

int main() {
    machlator::loader::SymbolResolver resolver;
    objc::register_objc_runtime(resolver);
    const auto find = [&](const char* name) {
        void* const p = g_registered[name];
        if (!p) {
            std::fprintf(stderr, "no %s\n", name);
            std::exit(1);
        }
        return p;
    };
    const auto allocate = reinterpret_cast<objc::ObjcClass* (*)(objc::ObjcClass*, const char*, size_t)>(find("_objc_allocateClassPair"));
    const auto finish = reinterpret_cast<void (*)(objc::ObjcClass*)>(find("_objc_registerClassPair"));
    const auto add = reinterpret_cast<bool (*)(objc::ObjcClass*, const char*, size_t, uint8_t, const char*)>(find("_class_addIvar"));
    const auto get = reinterpret_cast<void* (*)(objc::ObjcClass*, const char*)>(find("_class_getInstanceVariable"));
    const auto list = reinterpret_cast<void** (*)(objc::ObjcClass*, unsigned*)>(find("_class_copyIvarList"));
    const auto offset = reinterpret_cast<ptrdiff_t (*)(void*)>(find("_ivar_getOffset"));
    const auto name = reinterpret_cast<const char* (*)(void*)>(find("_ivar_getName"));

    objc::ObjcClass* const base = objc::register_class("AddedIvarsBase", nullptr, 24);
    objc::ObjcClass* const cls = allocate(base, "AddedIvars", 0);
    check(cls != nullptr, "the class is made");
    check(add(cls, "flag", 1, 0, "c"), "a byte");
    void* const flag = get(cls, "flag");
    check(flag && offset(flag) == 24, "the first one follows the superclass's");
    check(add(cls, "wide", 16, 4, "{x=qq}") && offset(get(cls, "wide")) == 32, "16-byte alignment");
    check(add(cls, "owner", 8, 3, "@") && offset(get(cls, "owner")) == 48 && cls->instance_size == 56, "a pointer; the size follows");
    check(!add(cls, "flag", 1, 0, "c"), "the same name twice is refused");
    for (int i = 0; i < 200; ++i) add(cls, ("more" + std::to_string(i)).c_str(), 8, 3, "q");
    check(get(cls, "flag") == flag && offset(flag) == 24 && std::string(name(flag)) == "flag", "an Ivar stays where it is");
    unsigned n = 0;
    void** const all = list(cls, &n);
    check(all && n == 203 && all[0] == flag, "the list names all of them, in order");
    std::free(all);

    finish(cls);
    check(!add(cls, "late", 8, 3, "q"), "nothing is added to a finished class");
    check(!add(base, "other", 8, 3, "q"), "nor to one that was not made this way");
    objc::ObjcClass* const sub = allocate(cls, "AddedIvarsSub", 0);
    check(add(sub, "own", 8, 3, "q") && offset(get(sub, "own")) == static_cast<ptrdiff_t>(cls->instance_size), "a subclass's lie behind");
    check(get(sub, "flag") == flag, "and it has its superclass's too");

    std::printf("objc_added_ivars_test: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
