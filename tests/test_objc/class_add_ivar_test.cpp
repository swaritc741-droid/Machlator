// class_addIvar checks the arithmetic before it changes the class. A size whose offset + size overflows must be
// refused, as on a Mac; the instance size and the ivar list stay exactly as they were.
//
// Runs on a Mac through tests/test_objc/run_class_add_ivar_test.py. The runtime's message trampolines are ELF
// aarch64 assembly, so that build hides __aarch64__ and takes the test stubs that objc_owed_pc_stubs.cpp already has;
// class_addIvar never reaches them. gettid is Linux-only and becomes getpid, which is only used in log labels here.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>

#include "runtime/core/logger.hpp"
#include "runtime/loader/symbol_resolver.hpp"
#include "runtime/objc/objc_runtime.hpp"

namespace objc = machlator::objc;

namespace machlator {
LogLevel min_log_level() { return LogLevel::Error; }
void log_msg(LogLevel, const char*, const char*, ...) {}
}  // namespace machlator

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
    const auto add = reinterpret_cast<bool (*)(objc::ObjcClass*, const char*, size_t, uint8_t, const char*)>(find("_class_addIvar"));
    const auto get = reinterpret_cast<void* (*)(objc::ObjcClass*, const char*)>(find("_class_getInstanceVariable"));
    const auto instance_size = reinterpret_cast<size_t (*)(objc::ObjcClass*)>(find("_class_getInstanceSize"));

    objc::ObjcClass* const base = objc::register_class("IvarBase", nullptr, 24);
    const size_t base_size = instance_size(base);
    objc::ObjcClass* const cls = allocate(base, "IvarOverflow", 0);
    check(cls != nullptr, "the class is made");
    check(add(cls, "first", 8, 3, "q"), "an ordinary ivar is added");
    const size_t before = instance_size(cls);
    const size_t overflowing = SIZE_MAX - before + 1;
    std::printf("before: instance size %zu, overflowing size %zu\n", before, overflowing);

    check(!add(cls, "wide", static_cast<size_t>(UINT32_MAX) + 1, 0, "?"), "an ivar beyond Darwin's 32-bit size is refused");
    check(instance_size(cls) == before, "that refusal changes no instance size");
    check(get(cls, "wide") == nullptr, "that refusal adds nothing");
    check(!add(cls, "huge", overflowing, 0, "?"), "an ivar whose end overflows is refused");
    check(instance_size(cls) == before, "the instance size is unchanged");
    check(get(cls, "huge") == nullptr, "nothing is added");

    // A small, 32-bit ivar can still reach the overflow arithmetic when the class itself already ends near SIZE_MAX.
    objc::ObjcClass* const full = allocate(base, "IvarFull", SIZE_MAX - base_size);
    check(full != nullptr, "a class ending at SIZE_MAX is made");
    check(full && instance_size(full) == SIZE_MAX, "that class really ends at SIZE_MAX");
    check(full && !add(full, "aligned", 1, 1, "?"), "an alignment that overflows the offset is refused");
    check(full && instance_size(full) == SIZE_MAX, "that refusal changes no instance size");
    check(full && get(full, "aligned") == nullptr, "that refusal adds nothing");

    objc::ObjcClass* const near_end = allocate(base, "IvarNearEnd", SIZE_MAX - base_size - 3);
    check(near_end != nullptr, "a class ending three bytes before SIZE_MAX is made");
    check(near_end && instance_size(near_end) == SIZE_MAX - 3, "that class really ends near SIZE_MAX");
    check(near_end && !add(near_end, "wide", 8, 0, "?"), "an ivar beyond the bytes left is refused");
    check(near_end && instance_size(near_end) == SIZE_MAX - 3, "the wide refusal changes no instance size");
    check(near_end && get(near_end, "wide") == nullptr, "the wide refusal adds nothing");
    check(near_end && !add(near_end, "rounded", 1, 0, "?"), "an ivar whose pointer rounding overflows is refused");
    check(near_end && instance_size(near_end) == SIZE_MAX - 3, "the rounding refusal changes no instance size");
    check(near_end && get(near_end, "rounded") == nullptr, "the rounding refusal adds nothing");

    std::printf("class_addIvar overflow test: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
