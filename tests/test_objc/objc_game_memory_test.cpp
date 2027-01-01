// Objects in memory of the game's own allocator (objc::add_game_memory_root / mark_game_memory_class, 0.5.28): the
// scheme of Unreal's FApplePlatformObject, played through on the ObjC runtime alone. Builds for the PC as well
// (tests/test_objc/run_objc_game_memory_test.py), so the message stubs (arm64 assembly) are small C++ ones here.
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <sys/mman.h>
#include <unistd.h>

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
static void check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) {
        ++g_failed;
        std::fprintf(stderr, "FAIL: %s\n", what);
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

// The engine's side: a queue of blocks, objects of `isa, allocator, size, flag`, as FMetalDeferredStats has them.
struct Stats : objc::ObjcObject {
    void* allocator;
    uint64_t size;
};
static std::mutex g_queue_mtx;
static std::vector<void*> g_queue;
static std::atomic<int64_t> g_texture_memory{0};
static std::atomic<int> g_chunks{0}, g_dealloc{0}, g_destructed{0}, g_constructed{0};
static size_t g_size_asked = 0;
static const long kPage = sysconf(_SC_PAGESIZE);

static void* engine_alloc(objc::ObjcClass* self, objc::SEL, void*) {
    const size_t size = (sym<size_t (*)(void*)>("_class_getInstanceSize")(self) + 15) & ~size_t{15};
    g_size_asked = size;
    void* mem = nullptr;
    {
        std::lock_guard lock(g_queue_mtx);
        if (g_queue.empty()) {
            // Blocks from the start of a page with nothing mapped in front of it: a read there ends the test.
            auto* p = static_cast<uint8_t*>(mmap(nullptr, kPage * 2, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
            mprotect(p + kPage, kPage, PROT_READ | PROT_WRITE);
            for (size_t i = 0; i < 32; ++i) g_queue.push_back(p + kPage + (31 - i) * size);
            g_chunks.fetch_add(1);
        }
        mem = g_queue.back();
        g_queue.pop_back();
    }
    std::memset(mem, 0, size);
    void* obj = sym<void* (*)(void*, void*)>("_objc_constructInstance")(self, mem);
    sym<void* (*)(void*, void*)>("_object_setClass")(obj, self);
    static_cast<Stats*>(obj)->allocator = &g_queue;
    return obj;
}
static void engine_dealloc(Stats* self, objc::SEL) {
    g_dealloc.fetch_add(1);
    g_texture_memory.fetch_sub(static_cast<int64_t>(self->size));
    objc::retain_object(self);  // allowed inside -dealloc; must not start it again
    objc::release_object(self);
    sym<void* (*)(void*)>("_objc_destructInstance")(self);
    std::lock_guard lock(g_queue_mtx);
    *reinterpret_cast<void**>(self) = nullptr;  // OSAtomicEnqueue's link, over the isa
    g_queue.push_back(self);
}

int main() {
    machlator::set_min_log_level(machlator::LogLevel::Warn);
    machlator::loader::SymbolResolver resolver;
    objc::register_objc_runtime(resolver);
    objc::ObjcClass* stats = objc::register_class("TestDeferredStats", objc::lookup_class("NSObject"), sizeof(Stats) - 4);
    objc::ObjcClass* plain = objc::register_class("TestPlain", objc::lookup_class("NSObject"), sizeof(Stats));
    objc::register_method(stats->isa, "allocWithZone:", reinterpret_cast<objc::IMP>(&engine_alloc));
    objc::register_method(stats, "dealloc", reinterpret_cast<objc::IMP>(&engine_dealloc));
    stats->custom_alloc_with_zone = true;
    stats->own_cxx_destruct = reinterpret_cast<objc::IMP>(+[](void*, objc::SEL) { g_destructed.fetch_add(1); });
    stats->own_cxx_construct = reinterpret_cast<objc::IMP>(+[](void* s, objc::SEL) -> void* { g_constructed.fetch_add(1); return s; });
    stats->cxx_construct_in_chain = true;
    const size_t before = sym<size_t (*)(void*)>("_class_getInstanceSize")(stats);
    objc::mark_game_memory_class(stats);
    check(sym<size_t (*)(void*)>("_class_getInstanceSize")(stats) == ((before + 15) & ~size_t{15}) + 16,
          "class_getInstanceSize leaves room for the runtime's record");
    check(sym<size_t (*)(void*)>("_class_getInstanceSize")(plain) == sizeof(Stats), "other classes keep their size");

    const auto opt_new = sym<void* (*)(void*)>("_objc_opt_new");
    const auto alloc_init = sym<void* (*)(void*)>("_objc_alloc_init");
    const auto release = sym<void (*)(void*)>("_objc_release");
    const auto retain = sym<void* (*)(void*)>("_objc_retain");
    const auto autorelease = sym<void* (*)(void*)>("_objc_autorelease");
    const auto autorelease_rv = sym<void* (*)(void*)>("_objc_autoreleaseReturnValue");
    const auto set_assoc = sym<void (*)(void*, const void*, void*, uintptr_t)>("_objc_setAssociatedObject");

    // 1. +new goes to the game's allocator, the last release to its -dealloc.
    auto* a = static_cast<Stats*>(opt_new(stats));
    check(a && a->allocator == &g_queue && a->isa == stats, "+new sends the game's +allocWithZone:");
    check(g_constructed == 1, "the constructor ran once");
    a->size = 100;
    g_texture_memory += 100;
    check(objc::retain_count(a) == 1, "one reference after +new");
    retain(a);
    check(objc::retain_count(a) == 2, "retain counts");
    release(a);
    check(g_dealloc == 0, "a held object stays");
    release(a);
    check(g_dealloc == 1 && g_destructed == 1, "the last release sends -dealloc once, the destructor runs once");
    check(g_texture_memory == 0, "the engine's count goes down");
    check(g_queue.size() == 32, "the memory is back in the engine's queue");

    // 2. The memory is taken again; an associated object goes with its owner, in both directions.
    auto* tex = static_cast<objc::ObjcObject*>(opt_new(plain));  // an ordinary object of the runtime
    auto* b = static_cast<Stats*>(alloc_init(stats));
    check(static_cast<void*>(b) == static_cast<void*>(a), "the engine's memory is used again");
    static char key;
    set_assoc(tex, &key, b, 1);
    check(objc::retain_count(b) == 2, "the association holds it");
    release(b);
    auto* held = static_cast<Stats*>(opt_new(stats));
    set_assoc(b, &key, held, 1);
    release(held);
    check(g_dealloc == 1, "both are alive");
    release(tex);
    check(g_dealloc == 3, "freeing the owner frees what is associated with it");

    // 3. Autorelease: with the pool.
    void* pool = objc::autorelease_pool_push();
    auto* c = static_cast<Stats*>(opt_new(stats));
    autorelease(c);
    auto* d = static_cast<Stats*>(opt_new(stats));
    autorelease_rv(d);
    check(g_dealloc == 3, "nothing before the pool closes");
    objc::autorelease_pool_pop(pool);
    check(g_dealloc == 5, "the pool releases them");

    // 4. Weak variables become nil.
    auto* w = static_cast<Stats*>(opt_new(stats));
    void* weak = nullptr;
    objc::weak_store(&weak, w);
    void* strong = objc::weak_load_retained(&weak);
    check(strong == w && objc::retain_count(w) == 2, "a weak variable gives a reference");
    release(strong);
    release(w);
    check(weak == nullptr && objc::weak_load_retained(&weak) == nullptr, "and is nil after the object has gone");

    // 5. An instance NSObject's +alloc made is an ordinary one.
    auto* o = objc::alloc_object(stats, stats->instance_size);
    check(objc::retain_count(o) == 1, "an object of the runtime's memory counts as before");
    const int n = g_dealloc;
    release(o);
    check(g_dealloc == n, "and is freed by the runtime");

    // 6. A class whose -dealloc is sent with the life cycle off (add_dealloc_root), and one with an allocator of its own, which
    // is left out: its -dealloc would give the runtime's memory to that allocator.
    check(!objc::object_lifecycle(), "the life cycle is off");
    static int s_dealloc = 0, s_destructed = 0;
    objc::ObjcClass* library = objc::register_class("TestLibrary", objc::lookup_class("NSObject"), 32);
    objc::register_method(library, "dealloc", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL) {
        ++s_dealloc;
        static const objc::SEL s_sel = objc::register_selector("dealloc");
        const auto imp = sym<objc::IMP (*)(void*, objc::SEL)>("_class_getMethodImplementation")(objc::lookup_class("NSObject"), s_sel);
        reinterpret_cast<void (*)(void*, objc::SEL)>(imp)(self, s_sel);  // [super dealloc]
    }));
    library->own_dealloc = reinterpret_cast<objc::IMP>(1);
    library->own_cxx_destruct = reinterpret_cast<objc::IMP>(+[](void*, objc::SEL) { ++s_destructed; });
    library->from_game = library->lifecycle_in_chain = true;
    release(objc::alloc_object(library, library->instance_size));
    check(s_dealloc == 0 && s_destructed == 0, "with the life cycle off no -dealloc is sent");
    check(objc::mark_dealloc_class(library), "a class of the runtime's memory is taken");
    auto* lib = objc::alloc_object(library, library->instance_size);
    retain(lib);
    release(lib);
    check(s_dealloc == 0, "a held one stays");
    release(lib);
    check(s_dealloc == 1 && s_destructed == 1, "its last release sends -dealloc, and the destructor runs once");
    check(!objc::mark_dealloc_class(stats) && !stats->dealloc_always, "a class with an +allocWithZone: of its own is not");

    // 7. Threads: every object made is freed once, the count ends at zero.
    g_dealloc = 0;
    std::vector<std::thread> ts;
    for (int t = 0; t < 8; ++t) {
        ts.emplace_back([&] {
            std::vector<Stats*> live;
            for (int i = 0; i < 20000; ++i) {
                auto* s = static_cast<Stats*>(opt_new(stats));
                s->size = static_cast<uint64_t>(i % 77);
                g_texture_memory += i % 77;
                retain(s);
                live.push_back(s);
                release(s);
                if (live.size() > 50) {
                    release(live.front());
                    live.erase(live.begin());
                }
            }
            for (Stats* s : live) release(s);
        });
    }
    for (auto& t : ts) t.join();
    check(g_dealloc == 160000, "every object was freed once");
    check(g_texture_memory == 0, "the count of texture memory is zero at the end");
    check(g_chunks < 40, "the memory went round");
    std::printf("%d checks, %d failed (%zu bytes an object, %d blocks of 32)\n", g_checks, g_failed, g_size_asked,
                g_chunks.load());
    return g_failed ? 1 : 0;
}
