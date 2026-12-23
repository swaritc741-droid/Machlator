// No message here returns a structure larger than two registers: the x86-64 message stub below has no form for it.
#include <csignal>
#include <ucontext.h>
#include <unistd.h>
#include <dlfcn.h>
#include <signal.h>
#include <ucontext.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "audio/audio_shim.hpp"
#include "core/logger.hpp"
#include "frameworks/frameworks_core.hpp"
#include "frameworks/index_runs.hpp"
#include "loader/macho_mapper.hpp"
#include "loader/symbol_resolver.hpp"
#include "objc/objc_runtime.hpp"

namespace machlator::frameworks {
void register_extended_framework_shims(loader::SymbolResolver& resolver);
void register_foundation_extras(loader::SymbolResolver& resolver);
}

namespace fw = machlator::frameworks;
namespace objc = machlator::objc;
using objc::IMP;
using objc::ObjcClass;
using objc::ObjcObject;
using objc::SEL;

static int g_checks = 0, g_failed = 0;
#define CHECK(x)                                                        \
    do {                                                                \
        ++g_checks;                                                     \
        if (!(x)) {                                                     \
            ++g_failed;                                                 \
            std::printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #x);  \
        }                                                               \
    } while (0)
static void check_text(int line, const std::string& got, const std::string& want) {
    ++g_checks;
    if (got == want) return;
    ++g_failed;
    std::printf("FAILED line %d: got '%s', want '%s'\n", line, got.c_str(), want.c_str());
}
#define CHECK_TEXT(got, want) check_text(__LINE__, got, want)

static std::string g_log;
namespace machlator {
void log_msg(LogLevel, const char*, const char* fmt, ...) {
    char b[4096];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    g_log += b;
    g_log += '\n';
    if (std::getenv("APP_EXTRAS_LOG")) std::printf("    [log] %s\n", b);
}
bool log_first_time(const char*) { return true; }
void flush_log() {}
LogLevel min_log_level() { return LogLevel::Info; }
namespace darwin {
std::string remap_darwin_path(const char* p) { return p ? p : ""; }
int* darwin_errno_ptr() { return &errno; }
}  // namespace darwin
namespace audio {
ChannelLayoutDesc default_channel_layout(uint32_t) { return {}; }
}  // namespace audio
namespace frameworks::av {
void register_pixel_buffer_class(void*) {}
void register_av_object_classes(objc::ObjcClass*) {}
}  // namespace frameworks::av
}  // namespace machlator
extern "C" int dladdr(const void*, Dl_info*) { return 0; }

// --- What the frameworks take from the darwin layer: a main queue, blocks -------------------------------------------
static std::mutex g_queue_mtx;
static std::deque<std::pair<void*, void (*)(void*)>> g_queue;
extern "C" {
uint8_t darwin_dispatch_main_q[256];
void* darwin_dispatch_get_global_queue(long, unsigned long) { return darwin_dispatch_main_q; }
void darwin_dispatch_async_f(void*, void* ctx, void (*fn)(void*)) {
    std::lock_guard lock(g_queue_mtx);
    g_queue.emplace_back(ctx, fn);
}
void darwin_main_run_loop_perform_f(void* ctx, void (*fn)(void*)) { darwin_dispatch_async_f(nullptr, ctx, fn); }
void darwin_dispatch_drain_main_queue() {
    for (;;) {
        std::pair<void*, void (*)(void*)> job;
        {
            std::lock_guard lock(g_queue_mtx);
            if (g_queue.empty()) return;
            job = g_queue.front();
            g_queue.pop_front();
        }
        job.second(job.first);
    }
}
void darwin_dispatch_set_main_queue_waker(void (*)()) {}
void* darwin_NSConcreteStackBlock[32];
void* darwin_NSConcreteMallocBlock[32];
void* darwin_NSConcreteGlobalBlock[32];
void* darwin_Block_copy(void* b) { return b; }
void darwin_Block_release(void*) {}

// objc_msgSend for x86-64: the arguments go on to the method as they came.
IMP mlr_objc_lookup_imp(void* self, SEL op);
__attribute__((naked)) void* mlr_objc_msgSend(void*, SEL, ...) {
    __asm__(
        "testq %rdi, %rdi\n jz 1f\n"
        "pushq %rbp\n movq %rsp, %rbp\n"
        "pushq %rdi\n pushq %rsi\n pushq %rdx\n pushq %rcx\n pushq %r8\n pushq %r9\n"
        "subq $128, %rsp\n"
        "movups %xmm0, 0(%rsp)\n movups %xmm1, 16(%rsp)\n movups %xmm2, 32(%rsp)\n movups %xmm3, 48(%rsp)\n"
        "movups %xmm4, 64(%rsp)\n movups %xmm5, 80(%rsp)\n movups %xmm6, 96(%rsp)\n movups %xmm7, 112(%rsp)\n"
        "call mlr_objc_lookup_imp\n"
        "movq %rax, %r11\n"
        "movups 0(%rsp), %xmm0\n movups 16(%rsp), %xmm1\n movups 32(%rsp), %xmm2\n movups 48(%rsp), %xmm3\n"
        "movups 64(%rsp), %xmm4\n movups 80(%rsp), %xmm5\n movups 96(%rsp), %xmm6\n movups 112(%rsp), %xmm7\n"
        "addq $128, %rsp\n"
        "popq %r9\n popq %r8\n popq %rcx\n popq %rdx\n popq %rsi\n popq %rdi\n popq %rbp\n"
        "jmp *%r11\n"
        "1:\n xorl %eax, %eax\n xorps %xmm0, %xmm0\n xorps %xmm1, %xmm1\n ret\n");
}
void* mlr_objc_msgSendSuper2(objc::ObjcSuper*, SEL, ...) { std::abort(); }
void* mlr_objc_msgSendSuper(objc::ObjcSuper*, SEL, ...) { std::abort(); }
}

template <typename R = void*, typename... A>
static R msg(const void* obj, const char* sel, A... args) {
    return reinterpret_cast<R (*)(const void*, SEL, A...)>(&objc::mlr_objc_msgSend)(obj, objc::register_selector(sel), args...);
}
static void* cls(const char* name) { return objc::lookup_class(name); }
static machlator::loader::SymbolResolver g_resolver;

// The view of SDL 3's GLES path on ANGLE (Astro Duel 2): the view wants a layer, [view layer] goes to
// eglCreateWindowSurface, and ANGLE's Metal back end takes it only when [layer isKindOfClass:[CALayer class]].
static void register_layers_as_metal_runtime() {
    // As runtime/graphics/metal/metal_runtime_setup_register.inl does it (the Metal runtime is not linked here).
    ObjcClass* nsobj = objc::lookup_class("NSObject");
    ObjcClass* ca_layer = objc::lookup_class("CALayer");
    if (!ca_layer) ca_layer = objc::register_class("CALayer", nsobj);
    ObjcClass* metal = objc::lookup_class("CAMetalLayer");
    if (!metal) metal = objc::register_class("CAMetalLayer", ca_layer, 64);
    else metal->instance_size = std::max<size_t>(metal->instance_size, 64);
    objc::register_class_method(metal, "layer", reinterpret_cast<IMP>(+[](ObjcClass* c, SEL) -> void* {
        return objc::autorelease_object(static_cast<ObjcObject*>(objc::alloc_object(c, 64)));
    }));
}

static void test_view_layer() {
    void* view = msg(msg(cls("NSView"), "alloc"), "init");
    CHECK(view != nullptr);
    msg<void>(view, "setWantsLayer:", true);
    void* layer = msg(view, "layer");
    CHECK(layer != nullptr);
    CHECK(layer == msg(view, "layer"));  // made once
    CHECK(msg<bool>(layer, "isKindOfClass:", cls("CALayer")));
    CHECK(msg<bool>(layer, "isKindOfClass:", cls("CAMetalLayer")));
    // A layer the game set itself stays.
    void* view2 = msg(msg(cls("NSView"), "alloc"), "init");
    void* own = msg(cls("CAMetalLayer"), "layer");
    msg<void>(view2, "setLayer:", own);
    msg<void>(view2, "setWantsLayer:", true);
    CHECK(msg(view2, "layer") == own);
}

// Another program takes this one's place (exec): its exports are gone, the runtime's own weak names stay.
static void exec_keeps_the_runtimes_names() {
    static char names[] = "_game __ZdlPv";  // in the first program's memory, which the second is mapped over
    static char image[64];
    static int host_new, host_delete;
    machlator::loader::SymbolResolver r;
    r.register_macho_export("libc++.1.dylib", "__Znwm", &host_new, true);
    r.register_macho_export("game", std::string_view(names, 5), image + 8, false, false, true);
    r.register_macho_export("game", std::string_view(names + 6, 7), image + 16, false, false, true);
    r.register_macho_export("libc++.1.dylib", "__ZdlPv", &host_delete, true);
    CHECK(r.find("<WEAK_LOOKUP>", "__ZdlPv") == image + 16);
    const auto start = reinterpret_cast<uintptr_t>(image);
    r.forget_macho_exports({{start, start + sizeof(image)}});
    std::memset(names, 'x', sizeof(names) - 1);
    CHECK(r.find("<WEAK_LOOKUP>", "__Znwm") == &host_new);
    CHECK(r.find("<WEAK_LOOKUP>", "__ZdlPv") == &host_delete);
    CHECK(r.find("/usr/lib/libc++.1.dylib", "__Znwm") == &host_new);
    CHECK(r.find("<FLAT_LOOKUP>", "_game") == nullptr);
}

// Runs against a plain set of numbers.
static void index_runs() {
    fw::IndexRuns runs;
    std::set<uint64_t> plain;
    uint32_t seed = 1;
    const auto next = [&](uint32_t n) { return (seed = seed * 1103515245u + 12345u, (seed >> 16) % n); };
    bool same = true;
    for (int step = 0; step < 4000 && same; ++step) {
        const uint64_t at = next(60), n = next(9);
        if (next(2)) {
            runs.add(at, n);
            for (uint64_t i = 0; i < n; ++i) plain.insert(at + i);
        } else {
            runs.remove(at, n);
            for (uint64_t i = 0; i < n; ++i) plain.erase(at + i);
        }
        same = runs.count() == plain.size() && runs.first() == (plain.empty() ? fw::IndexRuns::kNone : *plain.begin()) &&
               runs.last() == (plain.empty() ? fw::IndexRuns::kNone : *plain.rbegin());
        for (uint64_t i = 0; i < 70 && same; ++i) {
            const auto after = plain.lower_bound(i);
            auto before = plain.upper_bound(i);
            same = runs.has(i) == (plain.count(i) != 0) && runs.at_or_after(i) == (after == plain.end() ? fw::IndexRuns::kNone : *after) &&
                   runs.at_or_before(i) == (before == plain.begin() ? fw::IndexRuns::kNone : *--before);
        }
        uint64_t in = 0;
        for (uint64_t i = at; i < at + 20; ++i) in += plain.count(i);
        same = same && runs.count_in(at, 20) == in;
        uint64_t end = 0;
        for (const auto& [a, b] : runs.runs()) {  // kept apart
            same = same && a < b && (end == 0 || a > end);
            end = b;
        }
    }
    CHECK(same);
    fw::IndexRuns all;
    all.add(5, UINT64_MAX);
    CHECK(all.has(UINT64_MAX - 1) && !all.has(4));
}

static void* new_object() { return msg(msg(cls("NSObject"), "alloc"), "init"); }
static void let_go(void* o) { objc::release_object(static_cast<ObjcObject*>(o)); }

static void pointer_tables() {
    constexpr uint64_t kBare = 2 | (1 << 8);  // opaque memory, opaque personality
    void* a = new_object();
    void* b = new_object();
    // Weak: what has died is no longer there, and nothing is kept alive.
    void* weak = msg(cls("NSHashTable"), "weakObjectsHashTable");
    {
        objc::AutoreleasePoolScope pool;
        msg<void>(weak, "addObject:", a);
        msg<void>(weak, "addObject:", a);
        msg<void>(weak, "addObject:", b);
        CHECK(msg<uint64_t>(weak, "count") == 2);
        CHECK(msg<bool>(weak, "containsObject:", a));
        CHECK(msg(weak, "member:", b) == b);
    }
    CHECK(objc::retain_count(static_cast<ObjcObject*>(a)) == 1);
    let_go(a);
    CHECK(msg<uint64_t>(weak, "count") == 1);
    {
        objc::AutoreleasePoolScope pool;
        CHECK(msg<uint64_t>(msg(weak, "allObjects"), "count") == 1);
    }
    msg<void>(weak, "removeObject:", b);
    CHECK(!msg<bool>(weak, "containsObject:", b));
    // Many that die, some at an address used before: found only while they live.
    bool right = true;
    for (int i = 0; i < 1000; ++i) {
        void* o = new_object();
        right = right && !msg<bool>(weak, "containsObject:", o);
        msg<void>(weak, "addObject:", o);
        right = right && msg<bool>(weak, "containsObject:", o);
        let_go(o);
    }
    CHECK(right);
    CHECK(msg<uint64_t>(weak, "count") == 0);
    // Bare pointers are never looked into.
    void* bare = msg(cls("NSHashTable"), "hashTableWithOptions:", kBare);
    msg<void>(bare, "addObject:", reinterpret_cast<void*>(0x10));
    msg<void>(bare, "addObject:", reinterpret_cast<void*>(0x20));
    msg<void>(bare, "addObject:", reinterpret_cast<void*>(0x10));
    CHECK(msg<uint64_t>(bare, "count") == 2 && msg<bool>(bare, "containsObject:", reinterpret_cast<void*>(0x20)));
    struct { unsigned long state; void** items; unsigned long* mutations; unsigned long extra[5]; } st{};
    CHECK(msg<size_t>(bare, "countByEnumeratingWithState:objects:count:", &st, static_cast<void**>(nullptr), size_t{16}) == 2);
    CHECK((st.items[0] == reinterpret_cast<void*>(0x10)) != (st.items[1] == reinterpret_cast<void*>(0x10)));
    CHECK(msg<size_t>(bare, "countByEnumeratingWithState:objects:count:", &st, static_cast<void**>(nullptr), size_t{16}) == 0);
    // Bare keys, strong values. A new object: the array of -allObjects above may still hold the other one.
    b = new_object();
    void* map = msg(cls("NSMapTable"), "mapTableWithKeyOptions:valueOptions:", kBare, uint64_t{0});
    msg<void>(map, "setObject:forKey:", b, reinterpret_cast<void*>(0x30));
    CHECK(objc::retain_count(static_cast<ObjcObject*>(b)) == 2);
    CHECK(msg(map, "objectForKey:", reinterpret_cast<void*>(0x30)) == b);
    CHECK(msg(map, "objectForKey:", reinterpret_cast<void*>(0x31)) == nullptr);
    msg<void>(map, "setObject:forKey:", b, reinterpret_cast<void*>(0x30));  // the same again
    CHECK(objc::retain_count(static_cast<ObjcObject*>(b)) == 2);
    msg<void>(map, "removeObjectForKey:", reinterpret_cast<void*>(0x30));
    CHECK(objc::retain_count(static_cast<ObjcObject*>(b)) == 1);
    // A weak key takes its value out of sight with it.
    void* notes = msg(cls("NSMapTable"), "weakToStrongObjectsMapTable");
    void* k = new_object();
    msg<void>(notes, "setObject:forKey:", b, k);
    CHECK(msg(notes, "objectForKey:", k) == b);
    let_go(k);
    CHECK(msg<uint64_t>(notes, "count") == 0);
    // Strings are the same by what they say.
    void* names = msg(cls("NSMapTable"), "strongToStrongObjectsMapTable");
    msg<void>(names, "setObject:forKey:", b, fw::cf_make_string("one"));
    CHECK(msg(names, "objectForKey:", fw::cf_make_string("one")) == b);
    CHECK(msg(names, "objectForKey:", fw::cf_make_string("two")) == nullptr);
}

static void index_sets_and_values() {
    void* s = msg(cls("NSMutableIndexSet"), "indexSet");
    CHECK(msg<uint64_t>(s, "firstIndex") == static_cast<uint64_t>(INT64_MAX));
    msg<void>(s, "addIndex:", uint64_t{7});
    msg<void>(s, "addIndex:", uint64_t{3});
    CHECK(msg<uint64_t>(s, "count") == 2 && msg<bool>(s, "containsIndex:", uint64_t{7}) && !msg<bool>(s, "containsIndex:", uint64_t{4}));
    CHECK(msg<uint64_t>(s, "indexGreaterThanIndex:", uint64_t{3}) == 7);
    void* c = msg(s, "copy");
    msg<void>(s, "removeIndex:", uint64_t{3});
    CHECK(msg<uint64_t>(c, "count") == 2 && msg<uint64_t>(s, "firstIndex") == 7 && !msg<bool>(s, "isEqualToIndexSet:", c));
    int x = 0;
    void* v = msg(cls("NSValue"), "valueWithPointer:", static_cast<const void*>(&x));
    CHECK(msg(v, "pointerValue") == &x);
    CHECK(msg<bool>(v, "isEqual:", msg(cls("NSValue"), "valueWithPointer:", static_cast<const void*>(&x))));
    const struct { char c; double d; int i[3]; } from{'q', 2.5, {1, 2, 3}};
    auto to = from;
    std::memset(&to, 0, sizeof(to));
    void* w = msg(cls("NSValue"), "valueWithBytes:objCType:", static_cast<const void*>(&from), "{?=\"c\"c\"d\"d\"i\"[3i]}");
    CHECK(w != nullptr);
    msg<void>(w, "getValue:", static_cast<void*>(&to));
    CHECK(to.c == 'q' && to.d == 2.5 && to.i[2] == 3);
}

static std::string text(void* s) { return fw::cf_string_utf8(s); }

static void small_classes() {
    void* sc = msg(cls("NSScanner"), "scannerWithString:", fw::cf_make_string("  42 -7x 2.5 end "));
    int64_t n = 0;
    double d = 0;
    CHECK(msg<bool>(sc, "scanLongLong:", &n) && n == 42);
    CHECK(msg<bool>(sc, "scanInteger:", &n) && n == -7);
    CHECK(!msg<bool>(sc, "scanDouble:", &d) && !msg<bool>(sc, "scanString:intoString:", fw::cf_make_string("y"), static_cast<void**>(nullptr)));
    CHECK(msg<bool>(sc, "scanString:intoString:", fw::cf_make_string("x"), static_cast<void**>(nullptr)));
    CHECK(msg<bool>(sc, "scanDouble:", &d) && d == 2.5 && !msg<bool>(sc, "isAtEnd"));
    CHECK(msg<bool>(sc, "scanString:intoString:", fw::cf_make_string("end"), static_cast<void**>(nullptr)) && msg<bool>(sc, "isAtEnd"));

    const auto shown = [](int64_t v, int64_t style) {
        return text(msg(cls("NSNumberFormatter"), "localizedStringFromNumber:numberStyle:", msg(cls("NSNumber"), "numberWithLongLong:", v), style));
    };
    CHECK(shown(1234567, 1) == "1,234,567" && shown(-1000, 1) == "-1,000" && shown(999, 1) == "999" && shown(1234, 0) == "1234");
    void* f = msg(msg(cls("NSNumberFormatter"), "alloc"), "init");
    msg<void>(f, "setNumberStyle:", int64_t{1});
    msg<void>(f, "setMinimumFractionDigits:", int64_t{2});
    CHECK(text(msg(f, "stringFromNumber:", msg(cls("NSNumber"), "numberWithDouble:", 1234.5))) == "1,234.50");
    CHECK(text(msg(f, "stringFromNumber:", msg(cls("NSNumber"), "numberWithLongLong:", int64_t{3}))) == "3.00");

    void* data = msg(cls("NSMutableData"), "dataWithLength:", size_t{0});
    msg<void>(data, "appendBytes:length:", static_cast<const void*>("abcdef"), size_t{6});
    msg<void>(data, "replaceBytesInRange:withBytes:length:", uint64_t{0}, uint64_t{2}, static_cast<const void*>(nullptr), size_t{0});
    CHECK(msg<size_t>(data, "length") == 4 && std::memcmp(msg(data, "mutableBytes"), "cdef", 4) == 0);
    msg<void>(data, "replaceBytesInRange:withBytes:length:", uint64_t{1}, uint64_t{1}, static_cast<const void*>("XYZ"), size_t{3});
    CHECK(msg<size_t>(data, "length") == 6 && std::memcmp(msg(data, "mutableBytes"), "cXYZef", 6) == 0);

    void* e = msg(cls("NSError"), "errorWithDomain:code:userInfo:", fw::cf_make_string("a"), int64_t{1}, static_cast<void*>(nullptr));
    CHECK(msg(e, "underlyingErrors") && msg<uint64_t>(msg(e, "underlyingErrors"), "count") == 0);
    void* info = msg(cls("NSDictionary"), "dictionaryWithObject:forKey:", e, fw::cf_make_string("NSUnderlyingError"));
    void* over = msg(cls("NSError"), "errorWithDomain:code:userInfo:", fw::cf_make_string("b"), int64_t{2}, info);
    CHECK(msg<uint64_t>(msg(over, "underlyingErrors"), "count") == 1 && msg(msg(over, "underlyingErrors"), "firstObject") == e);
}

// Where it crashed, for llvm-addr2line: a call into what was left unlinked ends at address 0, its caller is on the stack.
static void on_crash(int, siginfo_t* info, void* raw) {
    const auto& regs = static_cast<ucontext_t*>(raw)->uc_mcontext.gregs;
    const auto* sp = reinterpret_cast<const uint64_t*>(regs[REG_RSP]);
    std::printf("CRASH: address %p, pc 0x%llx, stack: 0x%llx 0x%llx 0x%llx 0x%llx\n", info->si_addr, static_cast<unsigned long long>(regs[REG_RIP]),
                static_cast<unsigned long long>(sp[0]), static_cast<unsigned long long>(sp[1]), static_cast<unsigned long long>(sp[2]),
                static_cast<unsigned long long>(sp[3]));
    _exit(3);
}

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    struct sigaction sa{};
    sa.sa_sigaction = &on_crash;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, nullptr);
    fw::set_display_config({2560, 1440, 60.0f, 1.0f});
    exec_keeps_the_runtimes_names();
    objc::register_objc_runtime(g_resolver);
    fw::register_framework_shims(g_resolver);  // as in the app: the frameworks first, then the Metal runtime
    register_layers_as_metal_runtime();
    objc::AutoreleasePoolScope pool;
    test_view_layer();
    fw::register_extended_framework_shims(g_resolver);
    fw::register_foundation_extras(g_resolver);
    index_runs();
    pointer_tables();
    index_sets_and_values();
    small_classes();
    std::printf("%d checks, %d failed\n", g_checks, g_failed);
    std::fflush(stdout);
    _Exit(g_failed ? 1 : 0);
}
