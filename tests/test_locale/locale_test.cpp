// The language a cocos2d-x game reads (Astro Duel 2): [NSUserDefaults objectForKey:@"AppleLanguages"][0], then
// [NSLocale componentsFromLocaleIdentifier:] and its NSLocaleLanguageCode entry (runtime/frameworks).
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
#include <string>
#include <vector>

#include "audio/audio_shim.hpp"
#include "core/logger.hpp"
#include "darwin/darwin_libsystem_ext.hpp"
#include "frameworks/frameworks_core.hpp"
#include "loader/macho_mapper.hpp"
#include "loader/symbol_resolver.hpp"
#include "objc/objc_runtime.hpp"

namespace machlator::frameworks {
void register_extended_framework_shims(loader::SymbolResolver& resolver);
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
LogLevel min_log_level() { return LogLevel::Info; }  // release_object asks it when an object goes away
void flush_log() {}
namespace darwin {
std::string remap_darwin_path(const char* p) { return p ? p : ""; }
int* darwin_errno_ptr() { return &errno; }
// The phone's language as the launcher gives it (darwin_libsystem_ext.cpp reads MACHLATOR_LOCALE; not linked here).
const SystemLocale& system_locale() {
    static const SystemLocale l = [] {
        SystemLocale r;
        r.language = "fr";
        r.country = "FR";
        r.identifier = "fr_FR";
        r.tag = "fr-FR";
        return r;
    }();
    return l;
}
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
static char* g_argv[] = {const_cast<char*>("Astro Duel 2 EOS"), nullptr};
static char** g_argv_ptr = g_argv;
char*** darwin_NSGetArgv() { return &g_argv_ptr; }  // the game's arguments (NSUserDefaults' argument domain)
// The defaults file goes to $HOME/Library/Preferences (a temporary folder here): no folder, nothing to make.
int darwin_stat(const char*, void*) { errno = ENOENT; return -1; }
int darwin_mkdir(const char*, unsigned) { return 0; }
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

static std::string text(void* s) {
    const char* c = s ? msg<const char*>(s, "UTF8String") : nullptr;
    return c ? c : "<nil>";
}
static void* str(const char* t) { return msg(cls("NSString"), "stringWithUTF8String:", t); }
// The value of an NSString* constant the game links (nil when nobody registered it).
static void* constant(const char* lib, const char* sym) {
    auto** slot = static_cast<void**>(g_resolver.find(lib, sym));
    return slot ? *slot : nullptr;
}

static void test_language() {
    void* lang_key = constant("CoreFoundation", "_NSLocaleLanguageCode");
    void* country_key = constant("CoreFoundation", "_NSLocaleCountryCode");
    void* script_key = constant("CoreFoundation", "_NSLocaleScriptCode");
    CHECK_TEXT(text(lang_key), "kCFLocaleLanguageCodeKey");
    CHECK_TEXT(text(country_key), "kCFLocaleCountryCodeKey");
    CHECK_TEXT(text(constant("Foundation", "_NSLocaleLanguageCode")), "kCFLocaleLanguageCodeKey");

    // cocos2d-x's Application::getCurrentLanguage, step by step.
    void* langs = msg(msg(cls("NSUserDefaults"), "standardUserDefaults"), "objectForKey:", str("AppleLanguages"));
    CHECK(langs != nullptr);
    CHECK(langs && msg<unsigned long>(langs, "count") >= 1);
    void* first = langs ? msg(langs, "objectAtIndex:", 0UL) : nullptr;
    CHECK_TEXT(text(first), "fr-FR");  // MACHLATOR_LOCALE below
    void* parts = msg(cls("NSLocale"), "componentsFromLocaleIdentifier:", first);
    CHECK(parts != nullptr);
    CHECK_TEXT(text(parts && lang_key ? msg(parts, "objectForKey:", lang_key) : nullptr), "fr");
    CHECK_TEXT(text(parts && country_key ? msg(parts, "objectForKey:", country_key) : nullptr), "FR");

    void* zh = msg(cls("NSLocale"), "componentsFromLocaleIdentifier:", str("zh-Hans_CN@calendar=chinese"));
    CHECK_TEXT(text(zh && lang_key ? msg(zh, "objectForKey:", lang_key) : nullptr), "zh");
    CHECK_TEXT(text(zh && script_key ? msg(zh, "objectForKey:", script_key) : nullptr), "Hans");
    CHECK_TEXT(text(zh && country_key ? msg(zh, "objectForKey:", country_key) : nullptr), "CN");
    void* en = msg(cls("NSLocale"), "componentsFromLocaleIdentifier:", str("en"));
    CHECK(en && msg<unsigned long>(en, "count") == 1);
    CHECK_TEXT(text(msg(cls("NSLocale"), "localeIdentifierFromComponents:", zh)), "zh_Hans_CN");
    CHECK_TEXT(text(msg(msg(cls("NSUserDefaults"), "standardUserDefaults"), "stringForKey:", str("AppleLocale"))), "fr_FR");
}

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    setenv("MACHLATOR_LOCALE", "fr-FR", 1);
    setenv("HOME", "/nonexistent-machlator-test", 1);  // no stored defaults: AppleLanguages comes from the locale
    fw::set_display_config({2560, 1440, 60.0f, 1.0f});
    objc::register_objc_runtime(g_resolver);
    fw::register_framework_shims(g_resolver);
    fw::register_foundation_extras(g_resolver);  // as game_runner.cpp does for a game with no engine module
    objc::AutoreleasePoolScope pool;
    test_language();
    std::printf("%d checks, %d failed\n", g_checks, g_failed);
    std::fflush(stdout);
    _Exit(g_failed ? 1 : 0);
}
