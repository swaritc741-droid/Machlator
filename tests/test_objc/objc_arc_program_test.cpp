// An ARC program (objc::set_arc_program, 0.5.69), played through on the ObjC runtime alone: the way nxnative's graphics
// give a texture's memory back. A texture has an object of the program's own associated with it, that object holds the
// heap, and its -dealloc puts the heap on a list for the next texture. Functions return such objects at +0, objects wait
// in arrays, weak tables name them.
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
static void* (*retain)(void*);
static void (*release)(void*);
static void* (*autorelease_rv)(void*);
static void* (*retain_rv)(void*);
static void* (*get_assoc)(void*, const void*);
static void (*set_assoc)(void*, const void*, void*, uintptr_t);
static objc::IMP g_root_dealloc;

// The runtime's own objects: a heap, a texture.
static std::atomic<int> g_heaps{0}, g_textures{0};
static objc::ObjcClass *g_cls_heap, *g_cls_tex, *g_cls_owner, *g_cls_wait;
static void* counted(objc::ObjcClass* cls, std::atomic<int>& n, void (*gone)(objc::ObjcObject*)) {
    auto* o = objc::alloc_object(cls, cls->instance_size);
    objc::set_object_dtor(o, gone);
    n.fetch_add(1);
    return o;
}
static void* new_heap() { return counted(g_cls_heap, g_heaps, +[](objc::ObjcObject*) { g_heaps.fetch_sub(1); }); }
static void* new_texture() { return counted(g_cls_tex, g_textures, +[](objc::ObjcObject*) { g_textures.fetch_sub(1); }); }

// The program's: NvRecycledHeap { heap } and NvDeferredRelease { object }.
struct Owner : objc::ObjcObject { void* heap; };
struct Waiting : objc::ObjcObject { void* object; uint64_t fence; };
static std::mutex g_mtx;
static std::vector<void*> g_waiting_heaps;
static std::atomic<int> g_deallocs{0};
static void owner_dealloc(Owner* self, objc::SEL s) {
    g_deallocs.fetch_add(1);
    retain(self);  // what a call with self as its argument does
    release(self);
    {
        std::lock_guard lock(g_mtx);
        g_waiting_heaps.push_back(retain(self->heap));
    }
    reinterpret_cast<void (*)(void*, objc::SEL)>(g_root_dealloc)(self, s);  // [super dealloc]
}
static void owner_destruct(Owner* self, objc::SEL) { release(self->heap); self->heap = nullptr; }
static void wait_destruct(Waiting* self, objc::SEL) { release(self->object); self->object = nullptr; }

static char g_owner_key;
static void* take_heap() {  // +1
    {
        std::lock_guard lock(g_mtx);
        if (!g_waiting_heaps.empty()) {
            void* const h = g_waiting_heaps.back();
            g_waiting_heaps.pop_back();
            return h;
        }
    }
    return new_heap();
}
static void* make_texture() {  // +1
    void* const tex = new_texture();
    auto* const o = static_cast<Owner*>(sym<void* (*)(void*)>("_objc_opt_new")(g_cls_owner));
    o->heap = take_heap();
    set_assoc(tex, &g_owner_key, o, 1);
    release(o);
    return tex;
}
// static NvImageHeap* fam_owner(id<MTLTexture>): at +0, as ARC compiles it.
[[gnu::noinline]] static void* owner_of(void* tex) {
    void* const o = retain_rv(get_assoc(tex, &g_owner_key));
    void* const r = autorelease_rv(o);
    asm volatile("" : : "r"(r));  // no tail call: the return address is this function's
    return r;
}

static void frames(int n) {
    std::vector<void*> live;
    for (int i = 0; i < n; ++i) {
        void* const pool = objc::autorelease_pool_push();
        void* const tex = make_texture();
        for (int k = 0; k < 5; ++k) {
            void* const o = retain_rv(owner_of(tex));
            check(static_cast<Owner*>(o)->heap != nullptr, "the owner has its heap");
            release(o);
        }
        live.push_back(tex);
        if (live.size() > 8) {  // retired: waits in an object of the program's
            auto* const w = static_cast<Waiting*>(sym<void* (*)(void*)>("_objc_opt_new")(g_cls_wait));
            w->object = live.front();
            live.erase(live.begin());
            release(w);
        }
        objc::autorelease_pool_pop(pool);
    }
    for (void* t : live) release(t);
}

int main(int argc, char** argv) {
    const bool arc = argc < 2 || std::strcmp(argv[1], "off") != 0;
    machlator::set_min_log_level(machlator::LogLevel::Warn);
    machlator::loader::SymbolResolver resolver;
    objc::set_arc_program(arc);
    objc::register_objc_runtime(resolver);
    retain = sym<void* (*)(void*)>("_objc_retain");
    release = sym<void (*)(void*)>("_objc_release");
    autorelease_rv = sym<void* (*)(void*)>("_objc_autoreleaseReturnValue");
    retain_rv = sym<void* (*)(void*)>("_objc_retainAutoreleasedReturnValue");
    get_assoc = sym<void* (*)(void*, const void*)>("_objc_getAssociatedObject");
    set_assoc = sym<void (*)(void*, const void*, void*, uintptr_t)>("_objc_setAssociatedObject");
    objc::ObjcClass* const root = objc::lookup_class("NSObject");
    g_root_dealloc = root->methods.at("dealloc");
    g_cls_heap = objc::register_class("TestHeap", root, 64);
    g_cls_tex = objc::register_class("TestTexture", root, 64);
    g_cls_owner = objc::register_class("TestOwner", root, sizeof(Owner));
    g_cls_wait = objc::register_class("TestWaiting", root, sizeof(Waiting));
    objc::register_method(g_cls_owner, "dealloc", reinterpret_cast<objc::IMP>(&owner_dealloc));
    g_cls_owner->own_dealloc = reinterpret_cast<objc::IMP>(&owner_dealloc);
    g_cls_owner->own_cxx_destruct = reinterpret_cast<objc::IMP>(&owner_destruct);
    g_cls_wait->own_cxx_destruct = reinterpret_cast<objc::IMP>(&wait_destruct);
    for (objc::ObjcClass* c : {g_cls_owner, g_cls_wait}) c->from_game = c->lifecycle_in_chain = true;

    constexpr int kFrames = 2000;
    frames(kFrames);
    if (!arc) {
        // What Mario Kart 8 did up to 0.5.68: nothing comes back.
        check(g_heaps == kFrames && g_deallocs == 0, "without it every texture leaves a heap behind");
        std::printf("off: %d checks, %d failed (%d heaps, %d textures alive)\n", g_checks, g_failed, g_heaps.load(), g_textures.load());
        return g_failed ? 1 : 0;
    }
    check(g_textures == 0, "every texture is gone");
    check(g_deallocs == kFrames, "every owner's -dealloc ran once");
    check(g_heaps <= 16, "the heaps went round");
    check(static_cast<int>(g_waiting_heaps.size()) == g_heaps, "and wait on the list");

    // A weak name of an object that goes, and one stored while it goes.
    void* const tex = make_texture();
    void* weak = nullptr;
    objc::weak_store(&weak, get_assoc(tex, &g_owner_key));
    void* const strong = objc::weak_load_retained(&weak);
    check(strong != nullptr, "a weak variable gives it");
    release(strong);
    release(tex);
    check(weak == nullptr, "and is nil when the texture has gone");

    // A container a factory of ours made for the program.
    const int heaps = g_heaps;
    {
        void* const pool = objc::autorelease_pool_push();
        objc::autorelease_made(static_cast<objc::ObjcObject*>(new_heap()));
        check(g_heaps == heaps + 1, "there until the pool closes");
        objc::autorelease_pool_pop(pool);
        check(g_heaps == heaps, "gone with the pool, though its class is not the pools'");
        void* const p2 = objc::autorelease_pool_push();
        void* const kept = new_heap();
        objc::autorelease_object(static_cast<objc::ObjcObject*>(kept));  // host code's own: may be pointed at
        objc::autorelease_pool_pop(p2);
        check(g_heaps == heaps + 1, "what host code autoreleases goes by the class as before");
        release(kept);
        // A reference taken for the pool (a weak table does that with each member it gives) goes back, of any class.
        void* const held = new_heap();
        void* const p3 = objc::autorelease_pool_push();
        for (int i = 0; i < 5; ++i) objc::retain_autorelease(static_cast<objc::ObjcObject*>(held), nullptr);
        objc::autorelease_pool_pop(p3);
        check(g_heaps == heaps + 1, "still the program's");
        release(held);
        check(g_heaps == heaps, "and gone with its last reference");
    }

    std::vector<std::thread> ts;
    for (int t = 0; t < 8; ++t) ts.emplace_back([] { frames(kFrames); });
    for (auto& t : ts) t.join();
    check(g_textures == 0, "eight threads: every texture is gone");
    check(g_deallocs == kFrames * 9 + 1, "every -dealloc once");
    check(static_cast<int>(g_waiting_heaps.size()) == g_heaps, "every heap on the list");
    std::printf("on: %d checks, %d failed (%d heaps for %d textures)\n", g_checks, g_failed, g_heaps.load(), g_deallocs.load());
    return g_failed ? 1 : 0;
}
