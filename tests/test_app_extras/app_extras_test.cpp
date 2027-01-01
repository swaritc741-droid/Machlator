// runtime/frameworks/frameworks_app_extra.inl through the names and messages a game uses: array literals, JSON, sizes,
// NSTask, NSPasteboard, colour space names, IOSurface, a storyboard start-up and MTKView's frames. Run by
// run_app_extras_test.py on the PC (x86-64 Android in WSL); argv[1] is the app folder that script makes.
//
// No message here returns a structure larger than two registers: the x86-64 message stub below has no form for it.
#include <dirent.h>
#include <dlfcn.h>
#include <signal.h>
#include <sys/stat.h>
#include <ucontext.h>
#include <unistd.h>

#include <cerrno>
#include <cstdarg>
#include <chrono>
#include <thread>
#include <cstdio>
#include <malloc.h>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <functional>
#include <mutex>
#include <string>
#include <tuple>
#include <vector>

#include "audio/audio_abi.hpp"
#include "audio/audio_shim.hpp"
#include "audio/av_graph.hpp"
#include "core/logger.hpp"
#include "darwin/darwin_abi.hpp"
#include "darwin/darwin_libsystem_ext.hpp"
#include "frameworks/frameworks_core.hpp"
#include "frameworks/host_net.hpp"
#include "frameworks/image_decode.hpp"
#include "game/engine_module.hpp"
#include "game/game_runner.hpp"
#include "loader/dyld_compat.hpp"
#include "loader/macho_mapper.hpp"
#include "loader/symbol_resolver.hpp"
#include "objc/objc_runtime.hpp"
#include "vfs/net_vfs.hpp"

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
void flush_log() {}
LogLevel min_log_level() { return LogLevel::Info; }
namespace vfs {
bool ensure_file(const std::string&) { return true; }
std::string map_path(const std::string& p) { return p; }
OpenPlan plan_open(const std::string& p, int, bool) { return {.path = p}; }
}  // namespace vfs
static std::vector<std::pair<std::string, darwin::DlsymHookFn>> g_dlsym_hooks;
static std::vector<game::LaunchArgsHook>& launch_hooks() {
    static std::vector<game::LaunchArgsHook> v;
    return v;
}
static std::vector<game::ImageHook>& image_hooks() {
    static std::vector<game::ImageHook> v;
    return v;
}
static std::vector<std::pair<uintptr_t, uintptr_t>> g_fault_ranges;
namespace game {
void register_launch_args_hook(LaunchArgsHook hook) { launch_hooks().push_back(hook); }
void register_image_hook(ImageHook hook, HookFor) { image_hooks().push_back(hook); }
}  // namespace game
namespace darwin {
namespace detail {
std::atomic<void (*)() noexcept> g_before_sleep{nullptr};
std::atomic<bool> g_count_waits{false};
}
void add_guest_fault_range(uintptr_t start, uintptr_t end) { g_fault_ranges.emplace_back(start, end); }
void set_dlsym_hook(const std::string& image, DlsymHookFn fn) { g_dlsym_hooks.emplace_back(image, fn); }
std::string remap_darwin_path(const char* p) { return p ? p : ""; }
int* darwin_errno_ptr() { return &errno; }
void apply_runtime_thread_policy(const char*) {}
const SystemLocale& system_locale() {
    static const SystemLocale l{"zh", "TW", "zh_TW", "zh-Hant-TW", "TWD", "$", ".", ",", true};
    return l;
}
const char* system_version_plist() {
    return "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>ProductVersion</key><string>15.5</string></dict></plist>";
}
}  // namespace darwin
namespace audio {
// The channels in the order of the tags the test uses: mono, stereo, L R C LFE Ls Rs.
ChannelLayoutDesc default_channel_layout(uint32_t n) {
    ChannelLayoutDesc d;
    d.channels = n;
    for (uint32_t i = 0; i < n; ++i) d.labels.push_back(n == 1 ? 42 : i + 1);
    d.known = true;
    return d;
}
ChannelLayoutDesc describe_channel_layout_tag(uint32_t tag) {
    ChannelLayoutDesc d = default_channel_layout(tag & 0xFFFF);
    d.tag = tag;
    return d;
}
// The engine without a sound device: only what the nodes are told.
static void* g_running_engine = nullptr;
void av_source_forget(void*) {}
void av_engine_attach(void*, void*) {}
void av_engine_detach(void*, void*) {}
void av_engine_set_connected(void*, void*, bool) {}
void av_engine_start(void* engine) {
    g_running_engine = engine;
    node_graph().set_running(engine, true);
}
void av_engine_stop(void* engine) {
    if (g_running_engine == engine) g_running_engine = nullptr;
    node_graph().set_running(engine, false);
}
void av_engine_forget(void* engine) { node_graph().forget_engine(engine); }
bool av_engine_is_running(void* engine) { return engine && engine == g_running_engine; }
}  // namespace audio
namespace frameworks {
void hid_gamepad_feed(const VirtualGamepadState&) {}
objc::ObjcClass* app_delegate_class_for_test(const std::vector<std::string>& files, const void* caller);
}  // namespace frameworks
namespace frameworks::av {
void register_pixel_buffer_class(void*) {}
void register_av_object_classes(objc::ObjcClass*) {}
}  // namespace frameworks::av
}  // namespace machlator
extern "C" int dladdr(const void*, Dl_info*) { return 0; }
// Which image of the game an address lies in: said by the test.
static std::map<const void*, void*> g_image_of;
extern "C" int darwin_dladdr(const void* address, void* info) {
    const auto it = g_image_of.find(address);
    if (it == g_image_of.end()) return 0;
    static_cast<Dl_info*>(info)->dli_fname = "image";
    static_cast<Dl_info*>(info)->dli_fbase = it->second;
    return 1;
}
extern "C" void* dlopen(const char*, int) { return nullptr; }  // a static program has none
extern "C" int darwin_stat(const char* path, machlator::darwin::DarwinStat* out) {
    struct stat st{};
    if (::stat(path, &st) != 0) return -1;
    out->st_mode = static_cast<decltype(out->st_mode)>(st.st_mode);
    return 0;
}

extern "C" {
void* darwin_opendir(const char* path) { return ::opendir(path); }
machlator::darwin::DarwinDirent* darwin_readdir(void* dir) {
    static machlator::darwin::DarwinDirent out;
    const dirent* const e = ::readdir(static_cast<DIR*>(dir));
    if (!e) return nullptr;
    std::snprintf(out.d_name, sizeof(out.d_name), "%s", e->d_name);
    return &out;
}
int darwin_closedir(void* dir) { return ::closedir(static_cast<DIR*>(dir)); }
}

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
static void* str(const std::string& s) { return fw::cf_make_string(s); }
static std::string text(const void* s) { return s ? fw::cf_string_utf8(s) : "<nil>"; }
static machlator::loader::SymbolResolver g_resolver;
template <typename F>
static F sym(const char* lib, const char* name) {
    void* p = g_resolver.resolve(lib, name, true);
    if (!p) std::printf("not registered: %s\n", name);
    return reinterpret_cast<F>(p);
}
static void* constant(const char* lib, const char* name) {
    void** p = sym<void**>(lib, name);
    return p ? *p : nullptr;
}
struct Size {
    double w, h;
};
// A block of one function, as the compiler lays it out.
struct Block {
    void* isa = nullptr;
    int32_t flags = 0, reserved = 0;
    void* invoke;
    void* descriptor = nullptr;
};

// ---------------------------------------------------------------------------------------------------------------------
// StoreKit without a store: an answer to every request, in StoreKit's order and on the main queue, and nothing sold.
static std::vector<std::string> g_store_said;
static void* g_store_response = nullptr;  // the game keeps it
static void* store_delegate() {
    static objc::ObjcClass* c = [] {
        auto* k = objc::register_class("TestStoreDelegate", static_cast<objc::ObjcClass*>(cls("NSObject")), sizeof(objc::ObjcObject));
        objc::register_method(k, "productsRequest:didReceiveResponse:", reinterpret_cast<objc::IMP>(+[](void*, SEL, void*, void* r) {
            g_store_said.push_back("response " + std::to_string(msg<uint64_t>(msg(r, "products"), "count")) + "/" +
                                   std::to_string(msg<uint64_t>(msg(r, "invalidProductIdentifiers"), "count")));
            g_store_response = msg(r, "retain");
        }));
        objc::register_method(k, "requestDidFinish:", reinterpret_cast<objc::IMP>(+[](void*, SEL, void*) { g_store_said.push_back("finish"); }));
        objc::register_method(k, "request:didFailWithError:", reinterpret_cast<objc::IMP>(+[](void*, SEL, void*, void* e) {
            g_store_said.push_back("fail " + text(msg(e, "domain")) + " " + std::to_string(msg<int64_t>(e, "code")));
        }));
        return k;
    }();
    return objc::alloc_object(c, sizeof(objc::ObjcObject));
}
static std::string store_said() {
    std::string o;
    for (auto& x : g_store_said) o += (o.empty() ? "" : ", ") + x;
    g_store_said.clear();
    return o;
}
static void* products_request(void* ids, void* delegate) {
    void* r = msg(msg(cls("SKProductsRequest"), "alloc"), "initWithProductIdentifiers:", ids);
    msg<void>(r, "setDelegate:", delegate);
    return r;
}
static void test_storekit() {
    const void* two[2] = {str("a.one"), str("a.two")};
    void* ids = msg(cls("NSSet"), "setWithArray:", msg(cls("NSArray"), "arrayWithObjects:count:", static_cast<const void*>(two), uint64_t{2}));
    msg(ids, "retain");
    const int64_t ids_held = objc::retain_count(static_cast<objc::ObjcObject*>(ids));
    void* d = store_delegate();

    void* r = products_request(ids, d);
    CHECK(msg(r, "delegate") == d);
    msg<void>(r, "start");
    CHECK_TEXT(store_said(), "");  // not inside -start
    msg<void>(r, "release");       // a game that keeps no request of its own still gets the answer
    darwin_dispatch_drain_main_queue();
    CHECK_TEXT(store_said(), "response 0/2, finish");
    CHECK(objc::retain_count(static_cast<objc::ObjcObject*>(ids)) == ids_held);  // the request and its set are gone
    CHECK(objc::retain_count(static_cast<objc::ObjcObject*>(g_store_response)) == 1);  // the game's reference alone
    msg<void>(g_store_response, "release");

    r = products_request(ids, d);
    msg<void>(r, "start");
    msg<void>(r, "cancel");
    darwin_dispatch_drain_main_queue();
    CHECK_TEXT(store_said(), "");
    msg<void>(r, "release");

    // A receipt refresh says that it failed: a game told "done" would read the same receipt and ask again.
    r = msg(msg(cls("SKReceiptRefreshRequest"), "alloc"), "initWithReceiptProperties:", static_cast<void*>(nullptr));
    msg<void>(r, "setDelegate:", d);
    msg<void>(r, "start");
    darwin_dispatch_drain_main_queue();
    CHECK_TEXT(store_said(), "fail SKErrorDomain 0");
    msg<void>(r, "release");

    CHECK(!msg<bool>(cls("SKPaymentQueue"), "canMakePayments"));
    CHECK(msg<uint64_t>(msg(msg(cls("SKPaymentQueue"), "defaultQueue"), "transactions"), "count") == 0);
    void* pay = msg(msg(cls("SKMutablePayment"), "alloc"), "init");
    msg<void>(pay, "setProductIdentifier:", const_cast<void*>(two[0]));
    CHECK_TEXT(text(msg(pay, "productIdentifier")), "a.one");
    CHECK(msg<int64_t>(pay, "quantity") == 1);
    msg<void>(pay, "release");

    // An ARC program keeps the response past the pool of the answer: its lists are still there.
    objc::set_arc_program(true);
    {
        objc::AutoreleasePoolScope inner;
        r = products_request(ids, d);
        msg<void>(r, "start");
        darwin_dispatch_drain_main_queue();
        msg<void>(r, "release");
    }
    std::vector<void*> fill;
    for (int i = 0; i < 64; ++i) fill.push_back(msg(msg(cls("NSMutableArray"), "alloc"), "init"));
    void* kept = msg(g_store_response, "invalidProductIdentifiers");
    CHECK(std::find(fill.begin(), fill.end(), kept) == fill.end());
    CHECK(msg<uint64_t>(kept, "count") == 2);
    for (void* a : fill) msg<void>(a, "release");
    msg<void>(g_store_response, "release");
    objc::set_arc_program(false);
    CHECK_TEXT(store_said(), "response 0/2, finish");

    // The delegate goes while the answer is on its way.
    void* gone = store_delegate();
    r = products_request(ids, gone);
    msg<void>(r, "start");
    msg<void>(gone, "release");
    CHECK(msg(r, "delegate") == nullptr);
    darwin_dispatch_drain_main_queue();
    CHECK_TEXT(store_said(), "");
    msg<void>(r, "release");
    msg<void>(d, "release");
}

static void test_literals() {
    // __objc_arrayobj of an image, with the class pointer already bound.
    static void* objects[] = {str("one"), str("two"), str("three")};
    struct Literal {
        void* isa;
        uint64_t count;
        void** objects;
    };
    static Literal arrays[3] = {{cls("NSConstantArray"), 3, objects}, {cls("NSConstantArray"), 1, objects + 1}, {cls("NSConstantArray"), 0, objects}};
    machlator::loader::LoadedImage img;
    img.min_vm = 0x1000;
    img.slide = reinterpret_cast<intptr_t>(arrays) - 0x1000;
    img.span_start = reinterpret_cast<uintptr_t>(arrays);
    img.span_size = sizeof(arrays);
    img.parsed.segments.resize(1);
    img.parsed.segments[0].segname = "__DATA_CONST";
    img.parsed.segments[0].sections.resize(1);
    auto& sec = img.parsed.segments[0].sections[0];
    sec.segname = "__DATA_CONST";
    sec.sectname = "__objc_arrayobj";
    sec.addr = 0x1000;
    sec.size = sizeof(arrays);
    CHECK(img.vm_to_host(0x1000) == arrays);
    objc::register_macho_objc_metadata(img);
    img.span_start = img.span_size = 0;  // not a mapping of its own
    CHECK(msg<uint64_t>(&arrays[0], "count") == 3);
    CHECK_TEXT(text(msg(&arrays[0], "objectAtIndex:", uint64_t{2})), "three");
    CHECK_TEXT(text(msg(&arrays[0], "firstObject")), "one");
    CHECK(msg<uint64_t>(&arrays[1], "count") == 1);
    CHECK_TEXT(text(msg(&arrays[1], "lastObject")), "two");
    CHECK(msg<uint64_t>(&arrays[2], "count") == 0);
    CHECK(fw::cf_kind_of(&arrays[0]) == fw::CfKind::kArray);
    msg(&arrays[0], "retain");
    msg<void>(&arrays[0], "release");
    msg<void>(&arrays[0], "release");
    CHECK(msg<uint64_t>(&arrays[0], "count") == 3);
    void* joined = msg(&arrays[0], "componentsJoinedByString:", str("-"));
    CHECK_TEXT(text(joined), "one-two-three");
    void* yes = sym<void*>("CoreFoundation", "___kCFBooleanTrue");
    CHECK(fw::cf_kind_of(yes) == fw::CfKind::kBoolean && msg<bool>(yes, "boolValue"));
    CHECK(yes == constant("CoreFoundation", "_kCFBooleanTrue"));
}

static void* data_of(const std::string& s) { return msg(cls("NSData"), "dataWithBytes:length:", s.data(), s.size()); }
static void* parse(const std::string& s, uint64_t options, void** error) {
    return msg(cls("NSJSONSerialization"), "JSONObjectWithData:options:error:", data_of(s), options, error);
}
static std::string write(const void* obj, uint64_t options) {
    void* error = nullptr;
    void* d = msg(cls("NSJSONSerialization"), "dataWithJSONObject:options:error:", obj, options, &error);
    if (!d) return error ? "<error>" : "<nil>";
    return std::string(msg<const char*>(d, "bytes"), msg<size_t>(d, "length"));
}
static void test_json() {
    void* error = reinterpret_cast<void*>(1);
    void* d = parse(R"( {"name":"Wraeclast \u00e9\ud83d\ude00\n","list":[1,-2.5,true,false,null,1e3],"o":{"a":{}},"big":9007199254740993} )", 0, &error);
    CHECK(d && !error);
    CHECK_TEXT(text(msg(d, "objectForKey:", str("name"))), "Wraeclast \xC3\xA9\xF0\x9F\x98\x80\n");
    void* list = msg(d, "objectForKey:", str("list"));
    CHECK(msg<uint64_t>(list, "count") == 6);
    CHECK(msg<int>(msg(list, "objectAtIndex:", uint64_t{0}), "intValue") == 1);
    CHECK(msg<double>(msg(list, "objectAtIndex:", uint64_t{1}), "doubleValue") == -2.5);
    CHECK(msg(list, "objectAtIndex:", uint64_t{2}) == constant("CoreFoundation", "_kCFBooleanTrue"));
    CHECK(msg(list, "objectAtIndex:", uint64_t{4}) == msg(cls("NSNull"), "null"));
    CHECK(msg<double>(msg(list, "objectAtIndex:", uint64_t{5}), "doubleValue") == 1000.0);
    CHECK(msg<int64_t>(msg(d, "objectForKey:", str("big")), "longLongValue") == 9007199254740993LL);
    CHECK_TEXT(write(d, 8), "{\"big\":9007199254740993,\"list\":[1,-2.5,true,false,null,1000],\"name\":\"Wraeclast \xC3\xA9\xF0\x9F\x98\x80\\n\",\"o\":{\"a\":{}}}");
    CHECK_TEXT(write(parse(R"({"u":"a/b","n":[0.1,2]})", 0, nullptr), 0), R"({"n":[0.1,2],"u":"a\/b"})");
    CHECK_TEXT(write(parse(R"({"u":[1,{}]})", 0, nullptr), 1), "{\n  \"u\" : [\n    1,\n    {}\n  ]\n}");
    for (const char* bad : {"", "{", "[1,]", "{\"a\" 1}", "{a:1}", "[01]", "[1.]", "[\"\\x\"]", "[\"\\ud800\"]", "[1] x", "[tru]", "5", "\"a\"", "[\"a\nb\"]"}) {
        error = nullptr;
        ++g_checks;
        if (parse(bad, 0, &error) || !error) {
            ++g_failed;
            std::printf("FAILED: taken as JSON: %s\n", bad);
        }
    }
    CHECK(msg<int64_t>(error, "code") == 3840);
    CHECK(msg<int>(parse("5", 4, nullptr), "intValue") == 5);
    CHECK_TEXT(write(str("x"), 0), "<error>");
    CHECK_TEXT(write(str("x"), 4), "\"x\"");
    void* changeable = parse("{\"a\":[1]}", 1, nullptr);
    msg<void>(changeable, "setObject:forKey:", str("v"), str("b"));
    msg<void>(msg(changeable, "objectForKey:", str("a")), "addObject:", str("w"));
    CHECK_TEXT(write(changeable, 0), "{\"a\":[1,\"w\"],\"b\":\"v\"}");
    CHECK(msg<bool>(cls("NSJSONSerialization"), "isValidJSONObject:", changeable));
    CHECK(!msg<bool>(cls("NSJSONSerialization"), "isValidJSONObject:", str("x")));
    std::string deep(600, '[');
    CHECK(!parse(deep + std::string(600, ']'), 0, &error));
}

static void* read_list(const std::string& s, uint64_t options = 0, uint64_t* format = nullptr, void** error = nullptr) {
    return msg(cls("NSPropertyListSerialization"), "propertyListWithData:options:format:error:", data_of(s), options, format, error);
}
static std::string write_list(const void* obj, uint64_t format) {
    void* error = nullptr;
    void* d = msg(cls("NSPropertyListSerialization"), "dataWithPropertyList:format:options:error:", obj, format, uint64_t{0}, &error);
    if (!d) return error ? "<error>" : "<nil>";
    return std::string(msg<const char*>(d, "bytes"), msg<size_t>(d, "length"));
}
static std::string file_text(const std::string& path) {
    std::string s;
    if (FILE* f = std::fopen(path.c_str(), "rb")) {
        char b[4096];
        for (size_t n; (n = std::fread(b, 1, sizeof(b), f)) > 0;) s.append(b, n);
        std::fclose(f);
    }
    return s;
}
// The values of lists.plist (LIST in run_app_extras_test.py), each of its own type.
static void check_list(int line, void* d) {
    const int failed = g_failed;
    const auto at = [&](const char* k) { return msg(d, "objectForKey:", str(k)); };
    CHECK(msg<uint64_t>(d, "count") == 10);
    CHECK_TEXT(text(at("text")), "a <b> & \"c\" \xC3\xA9\xF0\x9F\x98\x80");
    CHECK(msg<int64_t>(at("minus"), "longLongValue") == -5);
    CHECK(msg<int64_t>(at("big"), "longLongValue") == 9007199254740993LL);
    CHECK(msg<double>(at("real"), "doubleValue") == 0.1);
    CHECK(at("yes") == constant("CoreFoundation", "_kCFBooleanTrue") && msg<bool>(at("yes"), "boolValue"));
    CHECK(at("no") == constant("CoreFoundation", "_kCFBooleanFalse") && !msg<bool>(at("no"), "boolValue"));
    CHECK(msg<size_t>(at("bytes"), "length") == 256 && msg<const uint8_t*>(at("bytes"), "bytes")[200] == 200);
    CHECK(msg<double>(at("date"), "timeIntervalSince1970") == 1750000000.0);
    CHECK(fw::cf_kind_of(at("list")) == fw::CfKind::kArray && msg<uint64_t>(at("list"), "count") == 20);
    CHECK_TEXT(text(msg(at("list"), "lastObject")), "last");
    CHECK(fw::cf_kind_of(at("nested")) == fw::CfKind::kDictionary);
    CHECK(msg<int>(msg(at("nested"), "objectForKey:", str("wide")), "intValue") == 70000);
    CHECK(msg<uint64_t>(msg(at("nested"), "objectForKey:", str("empty")), "count") == 0);
    if (g_failed != failed) std::printf("  (the list of line %d)\n", line);
}
// Dictionaries and arrays made from a file or a URL, and the Info.plist of a bundle.
static void test_lists_in_files(const std::string& dir) {
    const auto url = [](const std::string& path) { return msg(cls("NSURL"), "fileURLWithPath:", str(path)); };
    void* const none = nullptr;
    void* error = nullptr;
    for (const char* ext : {".plist", ".bin"}) {
        const std::string dict = dir + "/lists" + ext, array = dir + "/array" + ext;
        objc::AutoreleasePoolScope pool;
        check_list(__LINE__, msg(cls("NSDictionary"), "dictionaryWithContentsOfFile:", str(dict)));
        check_list(__LINE__, msg(cls("NSDictionary"), "dictionaryWithContentsOfURL:", url(dict)));
        check_list(__LINE__, msg(cls("NSDictionary"), "dictionaryWithContentsOfURL:error:", url(dict), &error));
        CHECK(!error);
        for (const char* c : {"NSDictionary", "NSMutableDictionary"}) {
            void* made = msg(msg(cls(c), "alloc"), "initWithContentsOfFile:", str(dict));
            CHECK_TEXT(objc::object_class(made)->name, c);
            check_list(__LINE__, made);
            msg<void>(made, "release");
            check_list(__LINE__, msg(msg(cls(c), "alloc"), "initWithContentsOfURL:", url(dict)));
            check_list(__LINE__, msg(msg(cls(c), "alloc"), "initWithContentsOfURL:error:", url(dict), &error));
        }
        void* changed = msg(cls("NSMutableDictionary"), "dictionaryWithContentsOfFile:", str(dict));
        check_list(__LINE__, changed);
        msg<void>(changed, "setObject:forKey:", str("v"), str("new"));
        msg<void>(changed, "removeObjectForKey:", str("list"));
        CHECK(msg<uint64_t>(changed, "count") == 10);
        for (void* a : {msg(cls("NSArray"), "arrayWithContentsOfFile:", str(array)), msg(cls("NSArray"), "arrayWithContentsOfURL:", url(array)),
                        msg(cls("NSArray"), "arrayWithContentsOfURL:error:", url(array), &error),
                        msg(msg(cls("NSArray"), "alloc"), "initWithContentsOfFile:", str(array)),
                        msg(msg(cls("NSMutableArray"), "alloc"), "initWithContentsOfURL:", url(array)),
                        msg(msg(cls("NSMutableArray"), "alloc"), "initWithContentsOfURL:error:", url(array), &error)}) {
            CHECK(a && msg<uint64_t>(a, "count") == 3);
            CHECK(msg(a, "objectAtIndex:", uint64_t{0}) == constant("CoreFoundation", "_kCFBooleanTrue"));
            check_list(__LINE__, msg(a, "objectAtIndex:", uint64_t{1}));
            CHECK_TEXT(text(msg(a, "lastObject")), "end");
        }
        // The other kind at the top.
        CHECK(msg(cls("NSDictionary"), "dictionaryWithContentsOfFile:", str(array)) == nullptr);
        CHECK(msg(msg(cls("NSArray"), "alloc"), "initWithContentsOfFile:", str(dict)) == nullptr);
        // A bundle that is not the game's own.
        void* b = msg(cls("NSBundle"), "bundleWithPath:", str(dir + "/Other" + ext + ".app"));
        CHECK(b != nullptr);
        for (const char* sel : {"infoDictionary", "localizedInfoDictionary"}) {
            void* info = msg(b, sel);
            CHECK(msg<bool>(msg(info, "objectForKey:", str("NXOnDevice")), "boolValue"));
            check_list(__LINE__, msg(info, "objectForKey:", str("More")));
        }
        CHECK(msg(b, "objectForInfoDictionaryKey:", str("NXOnDevice")) == constant("CoreFoundation", "_kCFBooleanTrue"));
        CHECK(msg(b, "objectForInfoDictionaryKey:", str("Nothing")) == nullptr);
        CHECK_TEXT(text(msg(b, "bundleIdentifier")), "test.other");
        CHECK(text(msg(b, "executablePath")).find("/Contents/MacOS/other") != std::string::npos);
    }
    // Nothing to read, and what is no property list.
    for (const std::string& path : {dir + "/nothing.plist", dir + "/Game.app", dir + "/bad.plist", dir + "/empty.plist"}) {
        error = nullptr;
        CHECK(msg(cls("NSDictionary"), "dictionaryWithContentsOfFile:", str(path)) == nullptr);
        CHECK(msg(cls("NSDictionary"), "dictionaryWithContentsOfURL:error:", url(path), &error) == nullptr && error);
        CHECK(msg(msg(cls("NSMutableDictionary"), "alloc"), "initWithContentsOfFile:", str(path)) == nullptr);
        CHECK(msg(cls("NSArray"), "arrayWithContentsOfFile:", str(path)) == nullptr);
    }
    CHECK(msg(cls("NSDictionary"), "dictionaryWithContentsOfFile:", none) == nullptr);
    void* version = msg(cls("NSDictionary"), "dictionaryWithContentsOfFile:", str("/System/Library/CoreServices/SystemVersion.plist"));
    CHECK_TEXT(text(msg(version, "objectForKey:", str("ProductVersion"))), "15.5");
    // The game's own bundle, and an Info.plist that is damaged past its strings.
    void* info = fw::cf_info_dictionary(file_text(dir + "/lists.bin"));
    check_list(__LINE__, info);
    CHECK_TEXT(fw::cf_info_string(info, "text"), "a <b> & \"c\" \xC3\xA9\xF0\x9F\x98\x80");
    CHECK_TEXT(fw::cf_info_string(info, "yes") + fw::cf_info_string(info, "nothing"), "");
    info = fw::cf_info_dictionary("<plist><dict><key>CFBundleExecutable</key><string>game</string><key>x</key><what/></dict></plist>");
    CHECK_TEXT(fw::cf_info_string(info, "CFBundleExecutable"), "game");
    CHECK(msg<uint64_t>(fw::cf_info_dictionary(""), "count") == 0);
    for (const char* ext : {".plist", ".bin"}) {
        const std::string bytes = file_text(dir + "/Other" + ext + ".app/Contents/Info.plist");
        CHECK_TEXT(fw::info_plist_string(bytes, "CFBundleExecutable"), "other");
        CHECK_TEXT(fw::info_plist_string(bytes, "CFBundleIdentifier"), "test.other");
        CHECK_TEXT(fw::info_plist_string(bytes, "NXOnDevice") + fw::info_plist_string(bytes, "text") + fw::info_plist_string(bytes, "nothing"), "");
        CHECK_TEXT(fw::info_plist_string(file_text(dir + "/lists" + ext), "text"), "a <b> & \"c\" \xC3\xA9\xF0\x9F\x98\x80");
    }
    CHECK_TEXT(fw::info_plist_string("", "a") + fw::info_plist_string("bplist00", "a") + fw::info_plist_string("not a list", "a"), "");
    // The values belong to the dictionary: they outlive the pool of the call and go with the last reference.
    void* kept = nullptr;
    {
        objc::AutoreleasePoolScope pool;
        kept = msg(msg(cls("NSDictionary"), "dictionaryWithContentsOfFile:", str(dir + "/lists.plist")), "retain");
    }
    check_list(__LINE__, kept);
    msg<void>(kept, "release");
}
// lists.plist and lists.bin are one list, written by Python's plistlib; what is written here goes to out.* for it to read.
static void test_property_lists(const std::string& dir) {
    uint64_t format = 0;
    const std::string xml = file_text(dir + "/lists.plist"), bin = file_text(dir + "/lists.bin");
    CHECK(!xml.empty() && !bin.empty());
    void* from_xml = read_list(xml, 0, &format);
    CHECK(from_xml && format == 100);
    void* from_bin = read_list(bin, 0, &format);
    CHECK(from_bin && format == 200);
    CHECK_TEXT(write_list(from_bin, 100), write_list(from_xml, 100));
    for (void* d : {from_xml, from_bin}) {
        if (!d) continue;
        check_list(__LINE__, d);
    }
    for (const auto& [fmt, name] : {std::pair{uint64_t{100}, "/out.plist"}, std::pair{uint64_t{200}, "/out.bin"}}) {
        const std::string out = write_list(from_bin, fmt);
        CHECK_TEXT(write_list(read_list(out), 100), write_list(from_xml, 100));
        if (FILE* f = std::fopen((dir + name).c_str(), "wb")) {
            std::fwrite(out.data(), 1, out.size(), f);
            std::fclose(f);
        }
    }
    // What eON does with its registry: changeable containers, written back.
    void* reg = read_list(R"(<?xml version="1.0"?><!-- x --><plist version="1.0"><dict><key>a</key><dict/><key>n</key><integer>0x10</integer></dict></plist>)", 2);
    msg<void>(msg(reg, "objectForKey:", str("a")), "setObject:forKey:", str("v"), str("k"));
    msg<void>(reg, "removeObjectForKey:", str("n"));
    CHECK_TEXT(write_list(reg, 100),
               "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
               "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n<plist version=\"1.0\">\n<dict>\n\t<key>a</key>\n\t<dict>\n"
               "\t\t<key>k</key>\n\t\t<string>v</string>\n\t</dict>\n</dict>\n</plist>\n");
    CHECK(msg<bool>(cls("NSPropertyListSerialization"), "propertyList:isValidForFormat:", reg, uint64_t{200}));
    CHECK_TEXT(write_list(msg(cls("NSNull"), "null"), 100), "<error>");
    CHECK_TEXT(write_list(reg, 1), "<error>");
    for (const std::string& bad : {std::string(), std::string("hello"), std::string("<plist><dict><key>a</key></dict></plist>"), std::string("<plist><dict><string>a</string></dict></plist>"),
                                   std::string("<plist><array><string>a</array></plist>"), std::string("<plist><integer>x</integer></plist>"), std::string("<plist><what/></plist>"),
                                   std::string("<plist><string>&nope;</string></plist>"), std::string("<plist><array><true/>"), xml.substr(0, xml.size() / 2), bin.substr(0, bin.size() / 2)}) {
        void* error = nullptr;
        ++g_checks;
        if (read_list(bad, 0, nullptr, &error) || !error) {
            ++g_failed;
            std::printf("FAILED: taken as a property list: %s\n", bad.c_str());
        }
    }
    for (size_t i = 8; i < bin.size(); ++i) {  // any damaged byte: read or refused, never a crash
        std::string b = bin;
        b[i] = static_cast<char>(b[i] ^ 0x5F);
        read_list(b);
    }
    for (size_t i = 0; i < xml.size(); i += 3) {
        std::string b = xml;
        b[i] = static_cast<char>(b[i] ^ 0x1F);
        read_list(b);
    }
}

static void test_window_queries() {
    struct Rect {
        double x, y, w, h;
    };
    void* view = msg(msg(cls("NSView"), "alloc"), "init");
    const SEL convert = objc::register_selector("convertRect:toView:");  // called straight: see the top of this file
    const Rect r = reinterpret_cast<Rect (*)(void*, SEL, Rect, void*)>(mlr_objc_lookup_imp(view, convert))(view, convert, Rect{1, 2, 30, 40}, nullptr);
    CHECK(r.x == 1 && r.y == 2 && r.w == 30 && r.h == 40);
    void* window = msg(msg(cls("NSWindow"), "alloc"), "init");
    CHECK(msg<Size>(window, "minSize").w == 0 && msg<Size>(window, "maxSize").h > 1e30);
    void* app = msg(cls("NSApplication"), "sharedApplication");
    const uint64_t before = msg<uint64_t>(msg(app, "orderedWindows"), "count");
    msg<void>(window, "orderFront:", static_cast<void*>(nullptr));
    msg<void>(window, "makeKeyWindow");
    CHECK(msg<uint64_t>(msg(app, "orderedWindows"), "count") == before + 1);
    CHECK(msg(msg(app, "orderedWindows"), "firstObject") == window);
    msg<void>(window, "close");
    CHECK(msg<uint64_t>(msg(app, "orderedWindows"), "count") == before);
}

static void test_ordered_set() {
    void* const pool = msg(cls("NSMutableOrderedSet"), "orderedSet");
    void* set = msg(pool, "retain");
    void *a = msg(msg(cls("NSObject"), "alloc"), "init"), *b = str("b"), *c = msg(msg(cls("NSObject"), "alloc"), "init");
    for (void* o : {a, b, a, c, str("b")}) msg<void>(set, "addObject:", o);
    CHECK(msg<uint64_t>(set, "count") == 3);
    CHECK(msg(set, "objectAtIndexedSubscript:", uint64_t{0}) == a && msg(set, "objectAtIndex:", uint64_t{2}) == c);
    CHECK(msg(set, "objectAtIndex:", uint64_t{3}) == nullptr);
    CHECK(msg<uint64_t>(set, "indexOfObject:", c) == 2 && msg<bool>(set, "containsObject:", str("b")));
    void* all = msg(msg(set, "array"), "arrayByAddingObjectsFromArray:", msg(msg(cls("NSMutableOrderedSet"), "orderedSet"), "array"));
    CHECK(msg<uint64_t>(all, "count") == 3 && msg(all, "objectAtIndex:", uint64_t{2}) == c);
    void* copy = msg(set, "copy");
    msg<void>(set, "removeObject:", a);
    CHECK(msg<uint64_t>(set, "count") == 2 && msg(set, "firstObject") == b);
    CHECK(msg<uint64_t>(copy, "count") == 3 && !msg<bool>(copy, "isEqual:", set));
    struct {
        unsigned long state;
        void** items;
        unsigned long* mutations;
        unsigned long extra[5];
    } st{};
    void* room[2];
    CHECK(msg<uint64_t>(copy, "countByEnumeratingWithState:objects:count:", &st, room, uint64_t{2}) == 2 && st.items[0] == a);
    CHECK(msg<uint64_t>(copy, "countByEnumeratingWithState:objects:count:", &st, room, uint64_t{2}) == 1 && st.items[0] == c);
    CHECK(msg<uint64_t>(copy, "countByEnumeratingWithState:objects:count:", &st, room, uint64_t{2}) == 0);
    msg<void>(set, "removeAllObjects");
    CHECK(msg<uint64_t>(set, "count") == 0);
    msg<void>(set, "release");
    msg<void>(copy, "release");
    // Every reference it took is given back.
    CHECK(msg<uint64_t>(a, "retainCount") <= 2);
}

// [X alloc] as every compiler since 2018 writes it: a call of objc_alloc, no message. Up to 0.6.42 that gave an instance of
// the bare class, 8 bytes for most of these, and -init wrote over the heap block behind it: NBA 2K26 ended in "corrupted
// chunk header" when that block was freed (issues 169, 173, 191, 207, 211). The heap of this program looks at nothing (the
// NDK's static libc has jemalloc), so each object is made in a hole between blocks that are in use and full of a pattern.
static void test_objects_have_room() {
    using Make = void* (*)(void*);
    const auto alloc = sym<Make>("libobjc.A.dylib", "_objc_alloc");
    const auto release = sym<void (*)(void*)>("libobjc.A.dylib", "_objc_release");
    std::vector<void*> blocks, objects;
    const auto crowd = [&] {
        for (size_t size : {40, 56, 72, 88, 104}) {
            void* three[3];
            for (void*& block : three) {
                block = std::malloc(size);
                std::memset(block, 0x5a, malloc_usable_size(block));
            }
            blocks.insert(blocks.end(), {three[0], three[2]});
            std::free(three[1]);  // the next object of that size gets it
        }
    };
    void* const none = nullptr;
    int made = 0;
    for (int round = 0; round < 40; ++round) {
        for (const char* name : {"NSAttributedString", "NSMutableAttributedString", "NSTextStorage"}) {
            crowd();
            void* const s = msg(alloc(cls(name)), "initWithString:attributes:", str("a text longer than what a string keeps inside itself"), none);
            CHECK(msg<uint64_t>(s, "length") == 52);
            objects.push_back(s);
        }
        for (const char* name : {"NSMutableIndexSet", "NSMutableOrderedSet", "NSNumberFormatter", "NSByteCountFormatter", "NSUUID",
                                 "NSMutableSet", "NSMutableDictionary", "NSMutableArray", "NSMutableData", "NSMutableString", "NSDate"}) {
            crowd();
            void* const o = msg(alloc(cls(name)), "init");
            CHECK(o != nullptr);
            objects.push_back(o);
            ++made;
        }
        void* const set = objects[objects.size() - 11];
        msg<void>(set, "addIndex:", uint64_t{7});
        CHECK(msg<uint64_t>(set, "count") == 1 && msg<bool>(set, "containsIndex:", uint64_t{7}));
        crowd();
        void* const scanner = msg(alloc(cls("NSScanner")), "initWithString:", str("42 rest"));
        int number = 0;
        CHECK(msg<bool>(scanner, "scanInt:", &number) && number == 42);
        objects.push_back(scanner);
        crowd();
        void* const table = msg(alloc(cls("NSMapTable")), "initWithKeyOptions:valueOptions:capacity:", uint64_t{0}, uint64_t{0}, uint64_t{0});
        msg<void>(table, "setObject:forKey:", str("v"), str("k"));
        CHECK_TEXT(text(msg(table, "objectForKey:", str("k"))), "v");
        objects.push_back(table);
        crowd();
        void* const error = msg(alloc(cls("NSException")), "initWithName:reason:userInfo:", str("Name"), str("Reason"), none);
        CHECK_TEXT(text(msg(error, "reason")), "Reason");
        objects.push_back(error);
    }
    CHECK(made == 440);
    for (void* o : objects) release(o);
    int written_over = 0;
    for (void* block : blocks) {
        const auto* const at = static_cast<const unsigned char*>(block);
        written_over += std::any_of(at, at + malloc_usable_size(block), [](unsigned char c) { return c != 0x5a; }) ? 1 : 0;
        std::free(block);
    }
    if (written_over != 0) std::printf("%d of %zu blocks beside the objects were written over\n", written_over, blocks.size());
    CHECK(written_over == 0);
}

static void test_sizes() {
    const auto file = [](int64_t n) { return text(msg(cls("NSByteCountFormatter"), "stringFromByteCount:countStyle:", n, int64_t{0})); };
    CHECK_TEXT(file(0), "Zero KB");
    CHECK_TEXT(file(1), "1 byte");
    CHECK_TEXT(file(512), "512 bytes");
    CHECK_TEXT(file(4321), "4 KB");
    CHECK_TEXT(file(5250000), "5.2 MB");
    CHECK_TEXT(file(5000000), "5 MB");
    CHECK_TEXT(file(31234567890), "31.23 GB");
    void* f = msg(msg(cls("NSByteCountFormatter"), "alloc"), "init");
    msg<void>(f, "setCountStyle:", int64_t{3});
    CHECK_TEXT(text(msg(f, "stringFromByteCount:", int64_t{3} << 30)), "3 GB");
    msg<void>(f, "setAllowedUnits:", uint64_t{4});  // MB only
    CHECK_TEXT(text(msg(f, "stringFromByteCount:", int64_t{3} << 30)), "3072 MB");
    msg<void>(f, "setIncludesUnit:", false);
    CHECK_TEXT(text(msg(f, "stringFromByteCount:", int64_t{1} << 19)), "0.5");
    msg<void>(f, "release");
}

static int g_ended = 0;
static void test_tasks_and_pasteboard() {
    void* t = msg(msg(cls("NSTask"), "alloc"), "init");
    msg<void>(t, "setLaunchPath:", str("/usr/bin/open"));
    void* args = msg(cls("NSArray"), "arrayWithObject:", str("-a"));
    msg<void>(t, "setArguments:", args);
    CHECK(msg(t, "arguments") == args);
    static Block ended{.invoke = reinterpret_cast<void*>(+[](Block*, void* task) { g_ended = msg<int>(task, "terminationStatus"); })};
    msg<void>(t, "setTerminationHandler:", static_cast<void*>(&ended));
    g_log.clear();
    msg<void>(t, "launch");
    CHECK(g_ended == 0);  // never inside the call
    CHECK(g_log.find("/usr/bin/open") != std::string::npos);
    darwin_dispatch_drain_main_queue();
    CHECK(g_ended == 127);
    CHECK(!msg<bool>(t, "isRunning"));
    void* error = nullptr;
    void* t2 = msg(msg(cls("NSTask"), "alloc"), "init");
    CHECK(!msg<bool>(t2, "launchAndReturnError:", &error) && msg<int64_t>(error, "code") == 4);
    msg<void>(t, "release");
    msg<void>(t2, "release");

    void* pb = msg(cls("NSPasteboard"), "generalPasteboard");
    void* kind = str("public.utf8-plain-text");
    CHECK(!msg(pb, "stringForType:", kind));
    const int64_t before = msg<int64_t>(pb, "changeCount");
    msg<int64_t>(pb, "clearContents");
    CHECK(msg<int64_t>(pb, "changeCount") == before + 1);
    CHECK(msg<bool>(pb, "setString:forType:", str("exalted"), kind));
    CHECK_TEXT(text(msg(pb, "stringForType:", kind)), "exalted");
    CHECK_TEXT(text(msg(pb, "stringForType:", str("NSStringPboardType"))), "exalted");
    CHECK(msg<uint64_t>(msg(pb, "types"), "count") == 1);
    CHECK(msg<size_t>(msg(pb, "dataForType:", kind), "length") == 7);
    void* classes = msg(cls("NSArray"), "arrayWithObject:", cls("NSString"));
    CHECK(msg<bool>(pb, "canReadObjectForClasses:options:", classes, static_cast<void*>(nullptr)));
    CHECK_TEXT(text(msg(msg(pb, "readObjectsForClasses:options:", classes, static_cast<void*>(nullptr)), "firstObject")), "exalted");

    CHECK(msg<uint64_t>(msg(msg(cls("NSFontManager"), "sharedFontManager"), "availableFonts"), "count") == 0);
}

// NSOpenPanel: without a picker on the other side "cancelled" at once, with one what the player chose there.
static fw::FilePanelRequest g_asked;
static int g_asks = 0;
static int64_t g_panel_said = -1;
static std::string g_panel_urls;
static void* g_panel = nullptr;
static std::string panel_urls(void* panel) {
    void* urls = msg(panel, "URLs");
    std::string out;
    for (uint64_t i = 0; i < msg<uint64_t>(urls, "count"); ++i) {
        void* u = msg(urls, "objectAtIndex:", i);
        CHECK(msg<bool>(u, "isFileURL"));
        out += (i ? "|" : "") + text(msg(u, "path"));
    }
    return out;
}
static void test_open_panel() {
    static Block done{.invoke = reinterpret_cast<void*>(+[](Block*, int64_t response) {
        g_panel_said = response;
        g_panel_urls = panel_urls(g_panel);
    })};
    void* const handler = &done;
    void* panel = g_panel = msg(cls("NSOpenPanel"), "openPanel");
    CHECK(msg<bool>(panel, "canChooseFiles") && !msg<bool>(panel, "canChooseDirectories") && !msg<bool>(panel, "allowsMultipleSelection"));

    // No picker (the warm-up run, the Linux tool): the handler hears so on the main run loop, never inside the call.
    msg<void>(panel, "beginWithCompletionHandler:", handler);
    CHECK(g_panel_said == -1);
    darwin_dispatch_drain_main_queue();
    CHECK(g_panel_said == 0);
    CHECK(msg<int64_t>(panel, "runModal") == 0);
    CHECK(!msg(panel, "URL"));

    static bool s_shows = true;
    fw::set_file_panel_sink(+[](const fw::FilePanelRequest& r) {
        g_asked = r;
        ++g_asks;
        return s_shows;
    });
    // Two files, one with a name beyond U+FFFF.
    msg<void>(panel, "setAllowsMultipleSelection:", true);
    msg<void>(panel, "setTitle:", str("Open"));
    msg<void>(panel, "setMessage:", str("Choose prod.keys"));
    msg<void>(panel, "setPrompt:", str("Take"));
    msg<void>(panel, "setDirectoryURL:", msg(cls("NSURL"), "fileURLWithPath:", str("/storage/emulated/0/Games")));
    CHECK_TEXT(text(msg(panel, "message")), "Choose prod.keys");
    CHECK_TEXT(text(msg(panel, "prompt")), "Take");
    CHECK_TEXT(text(msg(msg(panel, "directoryURL"), "path")), "/storage/emulated/0/Games");
    g_panel_said = -1;
    msg<void>(panel, "beginWithCompletionHandler:", handler);
    CHECK(g_asks == 1 && g_asked.files && !g_asked.folders && g_asked.multiple);
    CHECK_TEXT(g_asked.text, "Choose prod.keys");
    CHECK_TEXT(g_asked.start, "/storage/emulated/0/Games");
    darwin_dispatch_drain_main_queue();
    CHECK(g_panel_said == -1);  // the picker is still open
    // Another panel meanwhile, and an answer to a panel that is not shown.
    static int64_t s_second = -1;
    static Block second{.invoke = reinterpret_cast<void*>(+[](Block*, int64_t response) { s_second = response; })};
    msg<void>(msg(cls("NSOpenPanel"), "openPanel"), "beginSheetModalForWindow:completionHandler:", static_cast<void*>(nullptr), static_cast<void*>(&second));
    fw::file_panel_answer(g_asked.id + 7, {"/wrong"}, "");
    darwin_dispatch_drain_main_queue();
    CHECK(g_asks == 1 && s_second == 0 && g_panel_said == -1);
    fw::file_panel_answer(g_asked.id, {"/storage/1A2B-3C4D/a b.nsp", "/storage/emulated/0/\U0001f3ae/prod.keys"}, "two");
    CHECK(g_panel_said == -1);  // on the main run loop, not on the thread that answers
    fw::file_panel_answer(g_asked.id, {"/late"}, "");  // once only
    darwin_dispatch_drain_main_queue();
    CHECK(g_panel_said == 1);
    CHECK_TEXT(g_panel_urls, "/storage/1A2B-3C4D/a b.nsp|/storage/emulated/0/\U0001f3ae/prod.keys");
    CHECK_TEXT(text(msg(msg(panel, "URL"), "path")), "/storage/1A2B-3C4D/a b.nsp");

    // The same panel for a folder, closed without a choice: nothing of the last choice is left.
    msg<void>(panel, "setCanChooseFiles:", false);
    msg<void>(panel, "setCanChooseDirectories:", true);
    msg<void>(panel, "setAllowsMultipleSelection:", false);
    msg<void>(panel, "setMessage:", static_cast<void*>(nullptr));
    msg<void>(panel, "beginSheetModalForWindow:completionHandler:", static_cast<void*>(nullptr), handler);
    CHECK(g_asks == 2 && !g_asked.files && g_asked.folders && !g_asked.multiple);
    CHECK_TEXT(g_asked.text, "Open");
    fw::file_panel_answer(g_asked.id, {}, "cancelled");
    darwin_dispatch_drain_main_queue();
    CHECK(g_panel_said == 0);
    CHECK_TEXT(g_panel_urls, "");
    CHECK(!msg(panel, "URL"));

    // -runModal, answered from another thread; what waits on the main run loop goes on meanwhile.
    static bool s_turned = false;
    objc::register_class_method(static_cast<ObjcClass*>(cls("NSThread")), "isMainThread", reinterpret_cast<IMP>(+[](ObjcClass*, SEL) { return true; }));
    darwin_main_run_loop_perform_f(nullptr, +[](void*) { s_turned = true; });
    std::thread player([] {
        while (g_asks < 3 || !s_turned) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        fw::file_panel_answer(g_asked.id, {"/storage/emulated/0/Switch"}, "");
    });
    CHECK(msg<int64_t>(panel, "runModal") == 1);
    player.join();
    CHECK(s_turned);
    CHECK_TEXT(panel_urls(panel), "/storage/emulated/0/Switch");

    // A picker that does not come up, and a panel that takes nothing.
    s_shows = false;
    g_panel_said = -1;
    msg<void>(panel, "beginWithCompletionHandler:", handler);
    CHECK(g_asks == 4);
    darwin_dispatch_drain_main_queue();
    CHECK(g_panel_said == 0);
    s_shows = true;
    msg<void>(panel, "setCanChooseDirectories:", false);
    CHECK(msg<int64_t>(panel, "runModal") == 0 && g_asks == 4);

    // A new panel has the defaults; saving is still "cancelled" and asks nobody.
    CHECK(msg<bool>(msg(cls("NSOpenPanel"), "openPanel"), "canChooseFiles"));
    CHECK(msg<int64_t>(msg(cls("NSSavePanel"), "savePanel"), "runModal") == 0 && g_asks == 4);
    fw::set_file_panel_sink(nullptr);
}

// NSAlert: one with a text field asks on the other side, any other answers its first button.
static fw::TextPromptRequest g_prompt;
static std::atomic<int> g_prompts{0};
static void test_text_alert() {
    const auto make = [](const char* initial) {
        void* a = msg(cls("NSAlert"), "new");
        msg<void>(a, "setMessageText:", str("Input"));
        msg<void>(a, "setInformativeText:", str("First name"));
        msg(a, "addButtonWithTitle:", str("OK"));
        msg(a, "addButtonWithTitle:", str("Cancel"));
        if (initial) {
            void* f = msg(msg(cls("NSTextField"), "alloc"), "init");
            msg<void>(f, "setStringValue:", str(initial));
            msg<void>(f, "setPlaceholderString:", str("a name"));
            msg<void>(a, "setAccessoryView:", f);
        }
        return a;
    };
    CHECK(msg<int64_t>(make("before"), "runModal") == 1000);  // nobody to ask
    static bool s_shows = true;
    fw::set_text_prompt_sink(+[](const fw::TextPromptRequest& r) {
        g_prompt = r;
        ++g_prompts;
        return s_shows;
    });
    CHECK(msg<int64_t>(make(nullptr), "runModal") == 1000 && g_prompts == 0);  // no field in it
    const auto run = [&](void* alert, int button, const char* typed) {
        const int before = g_prompts;
        std::thread player([=] {
            while (g_prompts == before) std::this_thread::sleep_for(std::chrono::milliseconds(2));
            fw::text_prompt_answer(g_prompt.id + 5, 0, "wrong");
            fw::text_prompt_answer(g_prompt.id, button, typed);
            fw::text_prompt_answer(g_prompt.id, 0, "late");
        });
        const int64_t said = msg<int64_t>(alert, "runModal");
        player.join();
        return said;
    };
    void* alert = make("before");
    CHECK(run(alert, 0, "\u041a\u0456\u0440\u0430 \U0001f3ae") == 1000);
    CHECK_TEXT(g_prompt.title + "|" + g_prompt.message + "|" + g_prompt.text + "|" + g_prompt.hint, "Input|First name|before|a name");
    CHECK(g_prompt.buttons.size() == 2 && g_prompt.buttons[1] == "Cancel" && !g_prompt.secure);
    CHECK_TEXT(text(msg(msg(alert, "accessoryView"), "stringValue")), "\u041a\u0456\u0440\u0430 \U0001f3ae");
    CHECK(run(alert, 1, "") == 1001);  // the same alert again: Cancel
    s_shows = false;
    CHECK(msg<int64_t>(alert, "runModal") == 1000 && g_prompts == 3);
    fw::set_text_prompt_sink(nullptr);
}

// MacRoman (encoding 0) against Python's table, both ways and through every function that takes an encoding; an absolute
// path stays UTF-8. A path as a C string.
static void test_core_strings(const std::string& dir) {
    const char* cf = "CoreFoundation";
    const auto with_bytes = sym<void* (*)(void*, const void*, long, uint32_t, bool)>(cf, "_CFStringCreateWithBytes");
    const auto with_cstring = sym<void* (*)(void*, const char*, uint32_t)>(cf, "_CFStringCreateWithCString");
    const auto append = sym<void (*)(void*, const char*, uint32_t)>(cf, "_CFStringAppendCString");
    const auto get_cstring = sym<bool (*)(void*, char*, long, uint32_t)>(cf, "_CFStringGetCString");
    const auto get_pointer = sym<const char* (*)(void*, uint32_t)>(cf, "_CFStringGetCStringPtr");
    const auto get_bytes = sym<long (*)(void*, long, long, uint32_t, uint8_t, bool, uint8_t*, long, long*)>(cf, "_CFStringGetBytes");
    const std::string table = file_text(dir + "/macroman.txt");
    std::string upper;
    for (int b = 128; b < 256; ++b) upper.push_back(static_cast<char>(b));
    CHECK(!table.empty());
    void* all = with_bytes(nullptr, upper.data(), 128, 0, false);
    CHECK_TEXT(text(all), table);
    CHECK_TEXT(text(with_cstring(nullptr, upper.c_str(), 0)), table);
    void* grown = sym<void* (*)(void*, long)>(cf, "_CFStringCreateMutable")(nullptr, 0);
    append(grown, "a", 0);
    append(grown, upper.c_str(), 0);
    CHECK_TEXT(text(grown), "a" + table);
    char buf[512];
    CHECK(get_cstring(all, buf, 129, 0) && upper == buf);
    CHECK(!get_cstring(all, buf, 128, 0));  // no room for the zero
    CHECK(!get_pointer(all, 0));
    long used = 0;
    CHECK(get_bytes(all, 0, 128, 0, 0, false, reinterpret_cast<uint8_t*>(buf), sizeof(buf), &used) == 128 && used == 128);
    CHECK(std::string(buf, 128) == upper);
    // A character MacRoman does not have: refused, replaced, or the end of the conversion.
    void* russian = str("a\xD0\xBC" "b");
    CHECK(!get_cstring(russian, buf, sizeof(buf), 0));
    CHECK(get_bytes(russian, 0, 3, 0, '?', false, reinterpret_cast<uint8_t*>(buf), sizeof(buf), &used) == 3 && std::string(buf, 3) == "a?b");
    CHECK(get_bytes(russian, 0, 3, 0, 0, false, nullptr, 0, &used) == 1 && used == 1);
    // ASCII is itself, a path is UTF-8.
    CHECK(get_cstring(str("plain"), buf, sizeof(buf), 0) && std::string(buf) == "plain" && std::string(get_pointer(str("plain"), 0)) == "plain");
    const std::string path = "/games/\xD0\xBC\xC3\xA9/data";
    CHECK(get_cstring(str(path), buf, sizeof(buf), 0) && path == buf);
    CHECK(get_pointer(str(path), 0) && path == get_pointer(str(path), 0));
    CHECK(get_bytes(str(path), 0, 14, 0, 0, false, reinterpret_cast<uint8_t*>(buf), sizeof(buf), &used) == 14 && std::string(buf, static_cast<size_t>(used)) == path);
    CHECK_TEXT(text(with_cstring(nullptr, path.c_str(), 0)), path);
    CHECK_TEXT(text(with_bytes(nullptr, "/caf\x8E", 5, 0, false)), "/caf\xC3\xA9");  // no UTF-8: MacRoman after all
    CHECK_TEXT(text(with_cstring(nullptr, "\xD0\xBC", 0x08000100)), "\xD0\xBC");

    const auto file_name = sym<bool (*)(void*, char*, long)>(cf, "_CFStringGetFileSystemRepresentation");
    const auto room = sym<long (*)(void*)>(cf, "_CFStringGetMaximumSizeOfFileSystemRepresentation");
    const long n = static_cast<long>(path.size());
    std::memset(buf, 'x', sizeof(buf));
    CHECK(file_name(str(path), buf, n + 1) && path == buf && buf[n + 1] == 'x');
    CHECK(!file_name(str(path), buf, n) && !file_name(str(path), nullptr, 100) && !file_name(str(path), buf, 0) && !file_name(nullptr, buf, 100));
    CHECK(file_name(str(""), buf, 1) && buf[0] == '\0');
    CHECK(room(str("/games")) == 19 && room(str(path)) == 14 * 9 + 1 && room(str("")) == 1 && room(nullptr) == 1);

    // CFPropertyListCreateFromXMLData: +1 list or +1 reason, by its mutability option.
    const auto from_xml = sym<void* (*)(void*, void*, uint64_t, void**)>(cf, "_CFPropertyListCreateFromXMLData");
    const auto references = sym<long (*)(const void*)>(cf, "_CFGetRetainCount");
    void* error = reinterpret_cast<void*>(1);
    void* data = data_of(file_text(dir + "/lists.plist"));
    void* list = from_xml(nullptr, data, 0, &error);
    CHECK(list && !error && references(list) == 1);
    if (list) check_list(__LINE__, list);
    CHECK_TEXT(write_list(from_xml(nullptr, data_of(file_text(dir + "/lists.bin")), 0, nullptr), 100), write_list(list, 100));
    void* changeable = from_xml(nullptr, data_of("<plist><dict><key>a</key><string>b</string></dict></plist>"), 1, nullptr);
    sym<void (*)(void*, const void*, const void*)>(cf, "_CFDictionarySetValue")(changeable, str("c"), str("d"));
    CHECK_TEXT(text(msg(changeable, "objectForKey:", str("c"))), "d");
    for (void* bad : {data_of("not a list"), data_of(""), static_cast<void*>(nullptr), str("no data")}) {
        error = nullptr;
        CHECK(!from_xml(nullptr, bad, 0, &error) && error && references(error) == 1 && !text(error).empty());
        CHECK(!from_xml(nullptr, bad, 0, nullptr));
    }
}

static int64_t live_objects();
// An address made from a string: its path is a string of its own, for a file as for a web page (issue 165).
static void test_url_paths(const std::string& dir) {
    const auto made = [](const char* s, void* base) { return msg(msg(cls("NSURL"), "alloc"), "initWithString:relativeToURL:", str(s), base); };
    const auto path = [](void* url) {
        const char* s = msg<const char*>(msg(url, "path"), "UTF8String");
        return std::string(s ? s : "<nil>");
    };
    void* folder = msg(cls("NSURL"), "fileURLWithPath:", str(dir));
    void* save = made("My%20Save/a.txt", folder);
    CHECK(objc::object_class(save) == static_cast<ObjcClass*>(cls("NSURL")));
    CHECK_TEXT(path(save), dir + "/My Save/a.txt");
    CHECK_TEXT(msg<const char*>(save, "fileSystemRepresentation"), dir + "/My Save/a.txt");
    CHECK_TEXT(path(folder), dir);
    CHECK_TEXT(path(msg(cls("NSURL"), "URLWithString:", str("file:///data/My%20Save"))), "/data/My Save");
    CHECK_TEXT(path(msg(cls("NSURL"), "URLWithString:", str("https://example.com/a%20b/c?d=/e#f"))), "/a b/c");
    CHECK_TEXT(path(msg(cls("NSURL"), "URLWithString:", str("https://example.com?d=/e"))), "");
    CHECK_TEXT(text(msg(save, "absoluteString")), "file://" + dir + "/My Save/a.txt");
    CHECK_TEXT(path(msg(msg(save, "URLByDeletingLastPathComponent"), "URLByAppendingPathComponent:", str("b.txt"))), dir + "/My Save/b.txt");
    CHECK_TEXT(text(msg(save, "lastPathComponent")), "a.txt");
    void* page = msg(cls("NSURL"), "URLWithString:", str("https://example.com:81/a?d=e"));
    CHECK_TEXT(text(msg(page, "host")), "example.com");
    CHECK_TEXT(text(msg(page, "query")), "d=e");
    CHECK(!msg<bool>(page, "isEqual:", save));
    CHECK(msg<bool>(page, "isEqual:", msg(cls("NSURL"), "URLWithString:", str("https://example.com:81/a?d=e"))));
    CHECK(msg<uint64_t>(page, "hash") == msg<uint64_t>(msg(cls("NSURL"), "URLWithString:", str("https://example.com:81/a?d=e")), "hash"));
    CHECK_TEXT(text(msg(page, "description")), "https://example.com:81/a?d=e");
    CHECK(!fw::cf_is_string(page));
}

// No proxy, said the way CFNetwork says it, and the two-step message box.
static void test_no_proxies() {
    const char* net = "CFNetwork";
    const auto references = sym<long (*)(const void*)>("CoreFoundation", "_CFGetRetainCount");
    const auto release = sym<void (*)(void*)>("CoreFoundation", "_CFRelease");
    void* settings = sym<void* (*)()>(net, "_CFNetworkCopySystemProxySettings")();
    CHECK(fw::cf_kind_of(settings) == fw::CfKind::kDictionary && msg<uint64_t>(settings, "count") == 0 && references(settings) == 1);
    const auto for_url = sym<void* (*)(void*, void*)>(net, "_CFNetworkCopyProxiesForURL");
    void* url = msg(cls("NSURL"), "URLWithString:", str("https://example.com/"));
    const int64_t before = live_objects();
    void* list = for_url(url, settings);
    CHECK(fw::cf_kind_of(list) == fw::CfKind::kArray && references(list) == 1);
    CHECK(sym<long (*)(void*)>("CoreFoundation", "_CFArrayGetCount")(list) == 1);
    void* first = const_cast<void*>(sym<const void* (*)(void*, long)>("CoreFoundation", "_CFArrayGetValueAtIndex")(list, 0));
    const auto value = sym<const void* (*)(void*, const void*)>("CoreFoundation", "_CFDictionaryGetValue");
    CHECK(references(first) == 1);
    CHECK(value(first, constant(net, "_kCFProxyTypeKey")) == constant(net, "_kCFProxyTypeNone"));  // the constant itself
    CHECK(value(first, constant(net, "_kCFProxyHostNameKey")) == nullptr);
    CHECK(constant(net, "_kCFProxyTypeNone") != constant(net, "_kCFProxyTypeHTTP"));
    release(list);
    CHECK(live_objects() == before);
    void* error = nullptr;
    const auto by_script = sym<void* (*)(void*, void*, void**)>(net, "_CFNetworkCopyProxiesForAutoConfigurationScript");
    CHECK(!by_script(str("function FindProxyForURL() {}"), url, &error) && msg<int64_t>(error, "code") == 308);
    CHECK_TEXT(text(msg(error, "domain")), "kCFErrorDomainCFNetwork");
    CHECK(!by_script(nullptr, nullptr, nullptr));
    release(settings);

    const auto box = sym<void* (*)(void*, double, uint64_t, int32_t*, void*)>("CoreFoundation", "_CFUserNotificationCreate");
    void* texts = msg(cls("NSMutableDictionary"), "dictionary");
    msg<void>(texts, "setObject:forKey:", str("Fatal error"), constant("CoreFoundation", "_kCFUserNotificationAlertHeaderKey"));
    msg<void>(texts, "setObject:forKey:", str("No plugin"), constant("CoreFoundation", "_kCFUserNotificationAlertMessageKey"));
    msg<void>(texts, "setObject:forKey:", str("Quit"), constant("CoreFoundation", "_kCFUserNotificationDefaultButtonTitleKey"));
    int32_t failed = 7;
    g_log.clear();
    void* shown = box(nullptr, 0.0, 0, &failed, texts);
    CHECK(shown && failed == 0 && references(shown) == 1);
    CHECK(g_log.find("'Fatal error' | 'No plugin' | buttons: 'Quit' '' ''") != std::string::npos);
    uint64_t response = 9;
    CHECK(sym<int32_t (*)(void*, double, uint64_t*)>("CoreFoundation", "_CFUserNotificationReceiveResponse")(shown, 0.0, &response) == 0 && response == 0);
    release(shown);
    CHECK(box(nullptr, 0.0, 0, nullptr, nullptr) != nullptr);
}

// What programs built with .NET's NativeAOT ask for (Hytale's client): the $NOCANCEL names, and answers where a function that
// is not there would have left the caller's result as it was.
static void test_native_aot() {
    int (*const plain)(int) = +[](int v) { return v + 1; };
    g_resolver.register_host_library_symbol("libSystem", "_test_wait", reinterpret_cast<void*>(plain));
    for (const char* lib : {"libSystem", "/usr/lib/libSystem.B.dylib", ""}) {
        CHECK(g_resolver.find(lib, "_test_wait$NOCANCEL") == g_resolver.find(lib, "_test_wait"));
        CHECK(g_resolver.resolve(lib, "_test_wait$NOCANCEL", true) == g_resolver.find(lib, "_test_wait"));
    }
    CHECK(g_resolver.find("libSystem", "_test_wait$NOCANCEL") == reinterpret_cast<void*>(plain));
    CHECK(g_resolver.find("libSystem", "_test_nothing$NOCANCEL") == nullptr && g_resolver.find("libSystem", "$NOCANCEL") == nullptr);
    int (*const own)(int) = +[](int v) { return v + 2; };
    g_resolver.register_host_library_symbol("libSystem", "_test_wait$NOCANCEL", reinterpret_cast<void*>(own));
    CHECK(g_resolver.find("libSystem", "_test_wait$NOCANCEL") == reinterpret_cast<void*>(own));

    const auto bytes = sym<void* (*)(void*, void*, uint32_t, uint8_t)>("CoreFoundation", "_CFStringCreateExternalRepresentation");
    const auto hex = [](void* data) {
        std::string out;
        if (!data) return std::string("none");
        const auto* p = static_cast<const uint8_t*>(msg(data, "bytes"));
        for (uint64_t i = 0, n = msg<uint64_t>(data, "length"); i < n; ++i) {
            char b[4];
            std::snprintf(b, sizeof(b), "%02x", p[i]);
            out += b;
        }
        return out;
    };
    CHECK_TEXT(hex(bytes(nullptr, str("a\xc3\xa9"), 0x08000100, 0)), "61c3a9");
    CHECK_TEXT(hex(bytes(nullptr, str("a\xc3\xa9"), 0x0201, 0)), "61e9");
    CHECK_TEXT(hex(bytes(nullptr, str("a\xc3\xa9"), 0x0600, 0)), "none");
    CHECK_TEXT(hex(bytes(nullptr, str("a\xc3\xa9"), 0x0600, '?')), "613f");
    CHECK_TEXT(hex(bytes(nullptr, str("ab"), 0x14000100, 0)), "61006200");
    CHECK_TEXT(hex(bytes(nullptr, str(""), 0x08000100, 0)), "");
    CHECK(bytes(nullptr, nullptr, 0x08000100, 0) == nullptr);

    void* info = msg(cls("NSMutableDictionary"), "dictionary");
    msg<void>(info, "setObject:forKey:", str("It did not work."), constant("Foundation", "_NSLocalizedDescriptionKey"));
    void* error = msg(cls("NSError"), "errorWithDomain:code:userInfo:", str("test"), int64_t{7}, info);
    const auto description = sym<void* (*)(const void*)>("CoreFoundation", "_CFErrorCopyDescription");
    CHECK_TEXT(text(description(error)), "It did not work.");
    CHECK(description(nullptr) == nullptr);

    CHECK_TEXT(text(sym<void* (*)(int32_t, void*)>("Security", "_SecCopyErrorMessageString")(-25300, nullptr)),
               "The specified item could not be found in the keychain.");
    CHECK_TEXT(text(sym<void* (*)(int32_t, void*)>("Security", "_SecCopyErrorMessageString")(12345, nullptr)), "OSStatus 12345");
    void* out = &out;
    CHECK(sym<int32_t (*)(void**)>("Security", "_SecKeychainCopyDefault")(&out) != 0 && out == nullptr);
    out = &out;
    CHECK(sym<void* (*)(const void*, void**)>("Security", "_SecKeyCreateRandomKey")(info, &out) == nullptr && out != nullptr && out != &out);
    CHECK(msg<int64_t>(out, "code") == -4);
    CHECK(sym<void* (*)(uint64_t)>("Security", "_SecPolicyCreateRevocation")(1) != nullptr);

    // Faults in managed code go to .NET's own handler: from the first to the last of its three sections, in no other program.
    static uint8_t memory[4096];
    const auto image = [&](std::initializer_list<std::tuple<const char*, uint64_t, uint64_t>> sections) {
        machlator::g_fault_ranges.clear();
        machlator::loader::LoadedImage img;
        img.min_vm = 0x1000;
        img.slide = reinterpret_cast<intptr_t>(memory) - 0x1000;
        img.span_start = reinterpret_cast<uintptr_t>(memory);
        img.span_size = sizeof(memory);
        img.parsed.segments.resize(2);
        img.parsed.segments[0].segname = "__PAGEZERO";
        img.parsed.segments[1].segname = "__TEXT";
        for (const auto& [section, at, size] : sections) {
            auto& s = img.parsed.segments[1].sections.emplace_back();
            s.sectname = section;
            s.addr = at;
            s.size = size;
        }
        for (const machlator::game::ImageHook hook : machlator::image_hooks()) hook(img, machlator::game::RunnerConfig{});
        return machlator::g_fault_ranges;
    };
    const auto base = reinterpret_cast<uintptr_t>(memory);
    CHECK(image({{"__text", 0x1100, 0x100}, {"__managedcode", 0x1200, 0x300}, {"__unbox", 0x1500, 0x10}, {"__stubs", 0x1600, 0x40}}) ==
          (std::vector<std::pair<uintptr_t, uintptr_t>>{{base + 0x100, base + 0x510}}));
    CHECK(image({{"__text", 0x1100, 0x100}, {"__stubs", 0x1600, 0x40}}).empty());
    CHECK(image({}).empty());
}

// SecTrustCopyResult: as .NET's X509Chain reads it, a dictionary of complaints for every certificate of the chain.
static void check_trust_result(void* trust, uint64_t certificates) {
    void* result = sym<void* (*)(void*)>("Security", "_SecTrustCopyResult")(trust);
    CHECK(result != nullptr);
    void* details = msg(result, "objectForKey:", str("TrustResultDetails"));
    CHECK(msg<uint64_t>(details, "count") == certificates);
    for (uint64_t i = 0; i < certificates; ++i) {
        void* of = msg(details, "objectAtIndex:", i);
        CHECK(msg<bool>(of, "isKindOfClass:", cls("NSDictionary")));
        void* trusted = msg(of, "objectForKey:", str("AnchorTrusted"));
        CHECK(trusted == nullptr || (i + 1 == certificates && !msg<bool>(trusted, "boolValue")));
    }
    objc::release_object(static_cast<objc::ObjcObject*>(result));
}

static void test_core_functions() {
    const auto create = sym<void* (*)(void*)>("CoreGraphics", "_CGColorSpaceCreateWithName");
    const auto name = sym<void* (*)(void*)>("CoreGraphics", "_CGColorSpaceGetName");
    for (const char* n : {"_kCGColorSpaceITUR_2100_PQ", "_kCGColorSpaceITUR_2100_HLG", "_kCGColorSpaceDCIP3", "_kCGColorSpaceAdobeRGB1998",
                          "_kCGColorSpaceExtendedLinearDisplayP3", "_kCGColorSpaceExtendedLinearITUR_2020"}) {
        CHECK_TEXT(text(name(create(constant("CoreGraphics", n)))), n + 1);
    }
    CHECK(fw::cg_colorspace_transfer(create(constant("CoreGraphics", "_kCGColorSpaceITUR_2100_PQ"))) == fw::CgTransfer::Pq);
    CHECK(fw::cg_colorspace_transfer(create(constant("CoreGraphics", "_kCGColorSpaceExtendedLinearITUR_2020"))) == fw::CgTransfer::ExtendedLinear);
    void* dci = create(constant("CoreGraphics", "_kCGColorSpaceDCIP3"));
    CHECK(fw::cg_colorspace_transfer(dci) == fw::CgTransfer::Other);
    CHECK(create(constant("CoreGraphics", "_kCGColorSpaceDCIP3")) == dci && create(constant("CoreGraphics", "_kCGColorSpaceAdobeRGB1998")) != dci);
    CHECK(fw::cg_colorspace_transfer(reinterpret_cast<void*>(0x1234)) == fw::CgTransfer::Unknown);
    CHECK(name(reinterpret_cast<void*>(0x1234)) == nullptr);
    CHECK_TEXT(text(constant("QuartzCore", "_kCAGravityBottomRight")), "bottomRight");

    const double now = sym<double (*)()>("CoreFoundation", "_CFAbsoluteTimeGetCurrent")();
    CHECK(now > 8e8 && now < 4e9);
    void* source = msg(cls("NSMutableDictionary"), "dictionary");
    msg<void>(source, "setObject:forKey:", str("v"), str("k"));
    void* copy = sym<void* (*)(void*, long, void*)>("CoreFoundation", "_CFDictionaryCreateMutableCopy")(nullptr, 0, source);
    msg<void>(source, "removeAllObjects");
    CHECK_TEXT(text(msg(copy, "objectForKey:", str("k"))), "v");

    // CFArrayApplyFunction: the range goes by in two registers; the applier may empty the array it is called over.
    using Applier = void (*)(const void*, void*);
    const auto apply = sym<void (*)(void*, long, long, Applier, void*)>("CoreFoundation", "_CFArrayApplyFunction");
    void* list = msg(cls("NSMutableArray"), "array");
    for (const char* s : {"a", "b", "c"}) msg<void>(list, "addObject:", str(s));
    const auto walk = [&](void* array, long location, long length) {
        std::string got;
        apply(array, location, length, +[](const void* v, void* ctx) { *static_cast<std::string*>(ctx) += text(v); }, &got);
        return got;
    };
    CHECK_TEXT(walk(list, 0, 3), "abc");
    CHECK_TEXT(walk(list, 1, 1), "b");
    CHECK_TEXT(walk(list, 1, 100), "bc");
    CHECK_TEXT(walk(list, 1, INT64_MAX), "bc");
    CHECK_TEXT(walk(list, 3, 1) + walk(list, -1, 2) + walk(list, 0, 0) + walk(nullptr, 0, 1) + walk(str("text"), 0, 1), "");
    static int calls;
    calls = 0;
    apply(list, 0, 3, +[](const void*, void* array) { ++calls; msg<void>(array, "removeAllObjects"); }, list);
    CHECK(calls == 3 && msg<uint64_t>(list, "count") == 0);
    apply(list, 0, 3, nullptr, nullptr);
    const auto alert = sym<int32_t (*)(double, uint64_t, void*, void*, void*, void*, void*, void*, void*, void*, uint64_t*)>("CoreFoundation", "_CFUserNotificationDisplayAlert");
    uint64_t response = 9;
    g_log.clear();
    CHECK(alert(0.0, 0, nullptr, nullptr, nullptr, str("Header"), str("Broken"), str("OK"), nullptr, nullptr, &response) == 0);
    CHECK(response == 0 && g_log.find("'Header' | 'Broken'") != std::string::npos);

    // Two planes of a video frame.
    const auto number = [](int v) { return msg(cls("NSNumber"), "numberWithInt:", v); };
    const auto dict = [&](std::initializer_list<std::pair<const char*, void*>> kv) {
        void* d = msg(cls("NSMutableDictionary"), "dictionary");
        for (const auto& [k, v] : kv) msg<void>(d, "setObject:forKey:", v, constant("IOSurface", k));
        return d;
    };
    void* planes = msg(cls("NSMutableArray"), "array");
    msg<void>(planes, "addObject:", dict({{"_kIOSurfacePlaneWidth", number(1920)}, {"_kIOSurfacePlaneHeight", number(1080)}, {"_kIOSurfacePlaneBytesPerElement", number(1)}}));
    msg<void>(planes, "addObject:", dict({{"_kIOSurfacePlaneWidth", number(960)}, {"_kIOSurfacePlaneHeight", number(540)}, {"_kIOSurfacePlaneBytesPerElement", number(2)}}));
    const auto make = sym<void* (*)(void*)>("IOSurface", "_IOSurfaceCreate");
    void* s = make(dict({{"_kIOSurfaceWidth", number(1920)}, {"_kIOSurfaceHeight", number(1080)}, {"_kIOSurfacePlaneInfo", planes}}));
    using Get = size_t (*)(void*);
    using GetPlane = size_t (*)(void*, size_t);
    CHECK(s && sym<Get>("IOSurface", "_IOSurfaceGetWidth")(s) == 1920 && sym<Get>("IOSurface", "_IOSurfaceGetPlaneCount")(s) == 2);
    CHECK(sym<GetPlane>("IOSurface", "_IOSurfaceGetHeightOfPlane")(s, 1) == 540);
    CHECK(sym<GetPlane>("IOSurface", "_IOSurfaceGetBytesPerElementOfPlane")(s, 1) == 2);
    CHECK(sym<GetPlane>("IOSurface", "_IOSurfaceGetElementWidthOfPlane")(s, 1) == 1);
    CHECK(sym<Get>("IOSurface", "_IOSurfaceGetAllocSize")(s) == 1920 * 1080 + 1920 * 540);
    const auto base = sym<uint8_t* (*)(void*, size_t)>("IOSurface", "_IOSurfaceGetBaseAddressOfPlane");
    CHECK(base(s, 1) - base(s, 0) == 1920 * 1080);
    std::memset(base(s, 0), 7, 1920 * 1080 + 1920 * 540);
    void* plain = make(dict({{"_kIOSurfaceWidth", number(10)}, {"_kIOSurfaceHeight", number(3)}, {"_kIOSurfaceBytesPerElement", number(4)}}));
    CHECK(plain && sym<Get>("IOSurface", "_IOSurfaceGetPlaneCount")(plain) == 0 && sym<GetPlane>("IOSurface", "_IOSurfaceGetWidthOfPlane")(plain, 0) == 10);
    CHECK(make(dict({{"_kIOSurfaceWidth", number(0)}, {"_kIOSurfaceHeight", number(0)}})) == nullptr);
    msg<void>(s, "release");
    msg<void>(plain, "release");
    for (const char* n : {"_IOSurfaceGetBytesPerElement", "_IOSurfaceGetElementHeight", "_IOSurfaceGetElementHeightOfPlane", "_IOSurfaceGetElementWidth",
                          "_IOSurfaceGetHeight", "_kIOSurfaceIsGlobal", "_kIOSurfacePlaneElementHeight", "_kIOSurfacePlaneElementWidth"}) {
        CHECK(g_resolver.resolve("IOSurface", n, true) != nullptr);
    }
    CHECK_TEXT(text(constant("AppKit", "_NSWindowDidBecomeMainNotification")), "NSWindowDidBecomeMainNotification");
}

// --- A start-up from a storyboard, and the frames of the MTKView in it ----------------------------------------------
using LinkCallback = int32_t (*)(void*, const void*, const void*, uint64_t, uint64_t*, void*);
static LinkCallback g_link_callback = nullptr;
static void* g_link_context = nullptr;
static bool g_link_runs = false;
static int g_loaded = 0, g_frames = 0, g_launched = 0, g_drawables = 0, g_awake = 0, g_appeared = 0;
static std::string g_events;
static Size g_told{};
static void* g_view = nullptr;
static void* g_drawable = nullptr;
static void* g_delegate_of_view = nullptr;

static ObjcClass* game_class(const char* name, const char* super) {
    ObjcClass* c = objc::register_class(name, objc::lookup_class(super));
    c->from_game = true;
    return c;
}
// The application class of the game's own, which Info.plist names (eON's takes the keyboard in -sendEvent:).
static int g_app_made = 0, g_app_events = 0;
static IMP g_plain_send_event = nullptr;
static void* ns_app() { return *static_cast<void**>(g_resolver.resolve("AppKit", "_NSApp", true)); }
// What the program hears of its own launch and activation, in this order.
static std::string g_life;
static void observe_application(const char* note, void (*fn)(void*, void*)) {
    void* const name = constant("AppKit", note);
    CHECK(name != nullptr);
    msg(msg(cls("NSNotificationCenter"), "defaultCenter"), "addObserverForName:object:queue:usingBlock:", name, static_cast<void*>(nullptr),
        static_cast<void*>(nullptr), static_cast<void*>(new Block{.invoke = reinterpret_cast<void*>(fn)}));
}
// The program's classes load before its main: Path of Exile 2 begins to observe there.
static void observe_application_events() {
    observe_application("_NSApplicationWillFinishLaunchingNotification", +[](void*, void*) { g_life += "will-launch "; });
    observe_application("_NSApplicationDidFinishLaunchingNotification", +[](void*, void* n) {
        g_life += msg(n, "object") == ns_app() ? "launched " : "launched-by-nobody ";
    });
    observe_application("_NSApplicationWillBecomeActiveNotification", +[](void*, void*) { g_life += "will-be-active "; });
    observe_application("_NSApplicationDidBecomeActiveNotification", +[](void*, void*) { g_life += "active "; });
    observe_application("_NSWindowDidBecomeKeyNotification", +[](void*, void*) { g_life += "key "; });
    observe_application("_NSApplicationWillResignActiveNotification", +[](void*, void*) { g_life += "will-resign "; });
    observe_application("_NSApplicationDidResignActiveNotification", +[](void*, void*) { g_life += "resigned "; });
    observe_application("_NSWindowDidResignKeyNotification", +[](void*, void*) { g_life += "not-key "; });
}
static void make_game_classes() {
    void* plain = ns_app();
    CHECK(plain && std::string(objc::object_class(plain)->name) == "NSApplication");  // there before anybody asks
    g_plain_send_event = mlr_objc_lookup_imp(plain, objc::register_selector("sendEvent:"));
    ObjcClass* own = game_class("GameApplication", "NSApplication");
    objc::register_method(own, "init", reinterpret_cast<IMP>(+[](void* self, SEL) -> void* { ++g_app_made; return self; }));
    objc::register_method(own, "sendEvent:", reinterpret_cast<IMP>(+[](void* self, SEL s, void* e) {
        ++g_app_events;
        reinterpret_cast<void (*)(void*, SEL, void*)>(g_plain_send_event)(self, s, e);
    }));
    ObjcClass* app = game_class("AppDelegate", "NSObject");
    objc::register_method(app, "applicationDidFinishLaunching:", reinterpret_cast<IMP>(+[](void*, SEL, void*) {
        ++g_launched;
        g_events += "launched ";
        g_life += "delegate-launched ";
        observe_application("_NSApplicationDidFinishLaunchingNotification", +[](void*, void*) { g_life += "too-late "; });
    }));
    objc::register_method(app, "applicationWillBecomeActive:", reinterpret_cast<IMP>(+[](void*, SEL, void* n) {
        g_life += text(msg(n, "name")) == "NSApplicationWillBecomeActiveNotification" ? "delegate-will-be-active " : "delegate-what ";
    }));
    objc::register_method(app, "applicationDidBecomeActive:", reinterpret_cast<IMP>(+[](void*, SEL, void*) { g_life += "delegate-active "; }));
    game_class("GameWindow", "NSWindow");
    game_class("LoginPanel", "NSView");
    ObjcClass* vc = game_class("ClientViewController", "NSViewController");
    objc::register_method(vc, "viewDidLoad", reinterpret_cast<IMP>(+[](void* self, SEL) {
        ++g_loaded;
        g_events += "loaded ";
        g_view = msg(self, "view");
        msg<void>(g_view, "setDelegate:", self);
        g_delegate_of_view = self;
    }));
    objc::register_method(vc, "awakeFromNib", reinterpret_cast<IMP>(+[](void*, SEL) { ++g_awake; }));
    objc::register_method(vc, "viewDidAppear", reinterpret_cast<IMP>(+[](void*, SEL) { ++g_appeared; }));
    objc::register_method(vc, "drawInMTKView:", reinterpret_cast<IMP>(+[](void*, SEL, void* view) {
        ++g_frames;
        g_drawable = msg(view, "currentDrawable");
        if (msg(view, "currentDrawable") != g_drawable) g_events += "another-drawable ";
    }));
    objc::register_method(vc, "mtkView:drawableSizeWillChange:", reinterpret_cast<IMP>(+[](void*, SEL, void*, Size s) { g_told = s; g_events += "size "; }));
    // The layer of the Metal part, as far as the view uses it.
    ObjcClass* layer = objc::lookup_class("CAMetalLayer");
    objc::register_class_method(layer, "layer", reinterpret_cast<IMP>(+[](ObjcClass* c, SEL) -> void* { return objc::alloc_object(c, sizeof(ObjcObject)); }));
    objc::register_method(layer, "nextDrawable", reinterpret_cast<IMP>(+[](void*, SEL) -> void* {
        ++g_drawables;
        return objc::alloc_object(objc::lookup_class("NSObject"), sizeof(ObjcObject));
    }));
    const auto reg = [](const char* name, auto fn) { g_resolver.register_host_library_symbol("CoreVideo", name, reinterpret_cast<void*>(fn)); };
    reg("_CVDisplayLinkCreateWithActiveCGDisplays", +[](void** out) -> int32_t { *out = &g_link_runs; return 0; });
    reg("_CVDisplayLinkSetOutputCallback", +[](void*, LinkCallback cb, void* ctx) -> int32_t { g_link_callback = cb; g_link_context = ctx; return 0; });
    reg("_CVDisplayLinkStart", +[](void*) -> int32_t { g_link_runs = true; return 0; });
    reg("_CVDisplayLinkStop", +[](void*) -> int32_t { g_link_runs = false; return 0; });
}
static void tick(int n) {
    for (int i = 0; i < n; ++i) {
        uint64_t out = 0;
        if (g_link_runs) g_link_callback(nullptr, nullptr, nullptr, 0, &out, g_link_context);
    }
}
static void test_storyboard() {
    make_game_classes();
    observe_application_events();
    fw::set_run_loop_max_ms(60);
    g_log.clear();
    const auto app_main = sym<int (*)(int, const char**)>("AppKit", "_NSApplicationMain");
    const char* argv[] = {"game"};
    fw::push_key(0, true);
    fw::push_key(0, false);
    app_main(1, argv);
    CHECK(std::string(objc::object_class(ns_app())->name) == "GameApplication" && g_app_made == 1);
    CHECK_TEXT(g_life, "will-launch delegate-launched launched delegate-will-be-active will-be-active key delegate-active active ");
    // The player leaves and comes back: the windows lose the key state, the application stays active.
    g_life.clear();
    fw::set_app_focused(false);
    fw::main_run_loop_tick();
    fw::set_app_focused(true);
    fw::main_run_loop_tick();
    CHECK_TEXT(g_life, "not-key key ");
    CHECK(msg<bool>(ns_app(), "isActive"));
    CHECK(msg(cls("NSApplication"), "sharedApplication") == ns_app() && msg(cls("GameApplication"), "sharedApplication") == ns_app());
    CHECK(g_app_events >= 2);  // -run sends them as messages
    CHECK(g_launched == 1 && g_loaded == 1 && g_appeared == 1);
    CHECK(g_events.rfind("loaded launched", 0) == 0 || g_events.rfind("loaded size launched", 0) == 0);
    void* window = msg(msg(cls("NSApplication"), "sharedApplication"), "keyWindow");
    CHECK(window && std::string(objc::object_class(window)->name) == "GameWindow");
    CHECK(g_view && std::string(objc::object_class(g_view)->name) == "MTKView");
    CHECK(msg(window, "contentView") == g_view);
    CHECK(msg(g_view, "layer") && std::string(objc::object_class(msg(g_view, "layer"))->name) == "CAMetalLayer");
    CHECK(msg(g_view, "layer") == msg(g_view, "layer"));
    CHECK(g_told.w == 2560.0 && g_told.h == 1440.0);

    // By identifier, from the code.
    void* sb = msg(cls("NSStoryboard"), "storyboardWithName:bundle:", str("Main"), static_cast<void*>(nullptr));
    void* client = msg(sb, "instantiateControllerWithIdentifier:", str("Client"));
    CHECK(client && std::string(objc::object_class(client)->name) == "ClientViewController");
    void* login = msg(sb, "instantiateControllerWithIdentifier:", str("Login"));
    CHECK(login && std::string(objc::object_class(login)->name) == "NSViewController");
    CHECK(std::string(objc::object_class(msg(login, "view"))->name) == "LoginPanel");
    void* first = msg(sb, "instantiateInitialController");
    CHECK(first && std::string(objc::object_class(first)->name) == "NSWindowController");
    void* none = msg(cls("NSStoryboard"), "storyboardWithName:bundle:", str("Nothing"), static_cast<void*>(nullptr));
    CHECK(none && !msg(none, "instantiateInitialController"));
    CHECK(std::string(objc::object_class(msg(none, "instantiateControllerWithIdentifier:", str("ClientViewController")))->name) == "ClientViewController");
    darwin_dispatch_drain_main_queue();
}
// Which class NSApplicationMain makes the application's delegate (Gear.Club Stradale: a keyed-archive nib of Unity's player and
// a plug-in with an application delegate of its own).
static void test_app_delegate(const std::string& dir) {
    const auto method = [](ObjcClass* c, const char* sel, void (*fn)(void*, SEL)) { objc::register_method(c, sel, reinterpret_cast<IMP>(fn)); };
    void (*const of_player)(void*, SEL) = +[](void*, SEL) { g_events += "player "; };
    void (*const of_plugin)(void*, SEL) = +[](void*, SEL) { g_events += "plugin "; };
    ObjcClass* const player = game_class("PlayerDelegateOfTest", "NSObject");
    ObjcClass* const helper = game_class("HelperOfTest", "NSObject");
    game_class("WindowWatcherOfTest", "NSObject");
    // The plug-in has exchanged the player's launch callback for its own.
    method(player, "applicationDidFinishLaunching:", of_plugin);
    method(player, "applicationWillTerminate:", of_player);
    method(player, "startPlayer", of_player);
    method(helper, "applicationDidFinishLaunching:", of_player);
    method(helper, "openURLs:", of_plugin);
    method(helper, "swizzle", of_plugin);
    char player_image = 0, plugin_image = 0, call = 0, call_of_plugin = 0;
    g_image_of = {{reinterpret_cast<const void*>(of_player), &player_image}, {&call, &player_image},
                  {reinterpret_cast<const void*>(of_plugin), &plugin_image}, {&call_of_plugin, &plugin_image}};
    const auto of = [&](const char* nib, const void* caller) {
        const ObjcClass* c = fw::app_delegate_class_for_test({dir + "/nibs/" + nib}, caller);
        return std::string(c ? c->name : "none");
    };
    CHECK_TEXT(of("Connected.nib", nullptr), "PlayerDelegateOfTest");  // the application's outlet, not the window's
    CHECK_TEXT(of("Named.nib", nullptr), "PlayerDelegateOfTest");
    CHECK_TEXT(of("Archive.nib", nullptr), "PlayerDelegateOfTest");
    // Nothing in the nib: of the classes with a launch callback the one that belongs to the caller's image.
    CHECK_TEXT(of("Silent.nib", &call), "PlayerDelegateOfTest");
    CHECK_TEXT(of("Silent.nib", &call_of_plugin), "HelperOfTest");
    CHECK_TEXT(of("Silent.nib", nullptr), "none");
    CHECK_TEXT(of("missing.nib", &call), "PlayerDelegateOfTest");
    CHECK(fw::app_delegate_class_for_test({}, nullptr) == nullptr);
    g_image_of.clear();
}
// A program that looks for a camera or a microphone: there is none, and the permission is refused at the next turn of the main queue.
static void test_no_capture() {
    void* device = cls("AVCaptureDevice");
    CHECK(msg<uint64_t>(msg(device, "devicesWithMediaType:", str("vide")), "count") == 0 && msg(device, "devices"));
    CHECK(!msg(device, "defaultDeviceWithMediaType:", str("vide")) && msg<int64_t>(device, "authorizationStatusForMediaType:", str("soun")) == 2);
    static int s_answers = 0, s_granted = 0;
    static Block done{.invoke = reinterpret_cast<void*>(+[](Block*, bool granted) { ++s_answers; s_granted += granted; })};
    msg<void>(device, "requestAccessForMediaType:completionHandler:", str("soun"), &done);
    CHECK(s_answers == 0);
    darwin_dispatch_drain_main_queue();
    CHECK(s_answers == 1 && s_granted == 0);
    CHECK_TEXT(text(constant("AVFoundation", "_AVVideoCodecHEVC")), "hvc1");
}
// The mouse and the typed text of a game that takes them in its view controller (Path of Exile).
static std::string g_input;
static void test_input_of_a_controller(void* window, void* vc) {
    ObjcClass* c = objc::lookup_class("ClientViewController");
    for (const char* sel : {"mouseDown:", "mouseUp:", "mouseMoved:", "scrollWheel:"}) {
        objc::register_method(c, sel, reinterpret_cast<IMP>(+[](void*, SEL s, void*) { g_input += std::string(s) + " "; }));
    }
    objc::register_method(c, "keyDown:", reinterpret_cast<IMP>(+[](void* self, SEL, void* e) {
        msg<void>(self, "interpretKeyEvents:", msg(cls("NSArray"), "arrayWithObject:", e));
    }));
    objc::register_method(c, "insertText:", reinterpret_cast<IMP>(+[](void*, SEL, void* s) { g_input += "text=" + text(s) + " "; }));
    objc::register_method(c, "insertText:replacementRange:", reinterpret_cast<IMP>(+[](void*, SEL, void*, uint64_t, uint64_t) { g_input += "wrong "; }));
    void* app = msg(cls("NSApplication"), "sharedApplication");
    const auto pump = [&] {
        g_input.clear();
        while (void* e = msg(app, "nextEventMatchingMask:untilDate:inMode:dequeue:", ~uint64_t{0}, static_cast<void*>(nullptr),
                             static_cast<void*>(nullptr), true)) {
            msg<void>(app, "sendEvent:", e);
        }
        return g_input;
    };
    void* view = msg(vc, "view");
    CHECK(msg(view, "nextResponder") == vc && msg(vc, "nextResponder") == window);
    pump();
    fw::push_mouse_move_absolute(0.25f, 0.25f);
    CHECK_TEXT(pump(), "mouseMoved: ");
    fw::push_mouse_button(fw::kMouseLeft, true);
    fw::push_mouse_button(fw::kMouseLeft, false);
    CHECK_TEXT(pump(), "mouseDown: mouseUp: ");
    fw::push_mouse_scroll(0.0f, 1.0f);
    CHECK_TEXT(pump(), "scrollWheel: ");
    msg<bool>(window, "makeFirstResponder:", vc);
    fw::push_key(0, true);  // kVK_ANSI_A
    fw::push_key(0, false);
    CHECK_TEXT(pump(), "text=a ");
}
// An event loop of the program's own that rests until a date (eON's), and what becomes of those dates.
static int g_dates_freed = 0;
static void test_wait_for_events() {
    void* app = msg(cls("NSApplication"), "sharedApplication");
    const auto next = [&](void* until) {
        return msg(app, "nextEventMatchingMask:untilDate:inMode:dequeue:", ~uint64_t{0}, until, static_cast<void*>(nullptr), true);
    };
    const auto ms_since = [](std::chrono::steady_clock::time_point t) {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
    };
    while (next(nullptr)) {}
    next(msg(cls("NSDate"), "dateWithTimeIntervalSinceNow:", 0.001));  // takes the wake-up the events above left
    auto t0 = std::chrono::steady_clock::now();
    CHECK(next(nullptr) == nullptr && next(msg(cls("NSDate"), "distantPast")) == nullptr && ms_since(t0) < 20.0);
    t0 = std::chrono::steady_clock::now();
    CHECK(next(msg(cls("NSDate"), "dateWithTimeIntervalSinceNow:", 0.12)) == nullptr);  // longer than one turn of the loop
    CHECK(ms_since(t0) >= 119.0);
    t0 = std::chrono::steady_clock::now();
    std::thread hand([] {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        fw::push_mouse_button(fw::kMouseLeft, true);
        fw::push_mouse_button(fw::kMouseLeft, false);
    });
    CHECK(next(msg(cls("NSDate"), "distantFuture")) != nullptr && ms_since(t0) >= 29.0 && ms_since(t0) < 2000.0);
    hand.join();
    while (next(nullptr)) {}
    void* kept = nullptr;
    {
        objc::AutoreleasePoolScope pool;
        const auto date = [] {
            void* d = msg(cls("NSDate"), "dateWithTimeIntervalSinceNow:", 0.001);
            objc::set_object_dtor(static_cast<ObjcObject*>(d), +[](ObjcObject*) { ++g_dates_freed; });
            return d;
        };
        for (int i = 0; i < 10; ++i) next(date());
        next(kept = msg(date(), "retain"));
        date();  // never waited for: somebody may hold it by plain pointer
        CHECK(g_dates_freed == 0);
    }
    CHECK(g_dates_freed == 10);
    msg<void>(kept, "release");
    CHECK(g_dates_freed == 11);
}
// Clicks and events the game looks at later than they came: a press and its release between two turns of the run loop are
// both shown, in order, and an event of a kind the game does not ask for now waits for the call that does.
static std::string g_clicks;
static void test_quick_clicks() {
    void* left = msg(msg(msg(msg(cls("GCMouse"), "mice"), "firstObject"), "mouseInput"), "leftButton");
    CHECK(left != nullptr);
    static Block changed{.invoke = reinterpret_cast<void*>(+[](void*, void*, float, bool down) { g_clicks += down ? "L+" : "L-"; })};
    msg<void>(left, "setPressedChangedHandler:", &changed);
    const auto turns = [](int ms) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (std::chrono::steady_clock::now() < end) {
            fw::main_run_loop_tick();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return std::exchange(g_clicks, std::string());
    };
    const auto click = [] {
        fw::push_mouse_button(fw::kMouseLeft, true);
        fw::push_mouse_button(fw::kMouseLeft, false);
    };
    turns(400);  // what the tests before this one left
    click();
    CHECK_TEXT(turns(150), "L+L-");
    click();
    click();
    CHECK_TEXT(turns(400), "L+L-L+L-");
    msg<void>(left, "setPressedChangedHandler:", static_cast<void*>(nullptr));

    void* app = msg(cls("NSApplication"), "sharedApplication");
    const auto next = [&](uint64_t types) -> uint64_t {
        void* e = msg(app, "nextEventMatchingMask:untilDate:inMode:dequeue:", types, static_cast<void*>(nullptr),
                      static_cast<void*>(nullptr), true);
        return e ? msg<uint64_t>(e, "type") : 0;
    };
    constexpr uint64_t kAny = ~uint64_t{0}, kKeyDown = 10, kKeyUp = 11, kLeftDown = 1, kLeftUp = 2;
    while (next(kAny)) {}
    fw::push_key(0, true);
    click();
    fw::push_key(0, false);
    CHECK(next(1u << kLeftDown) == kLeftDown);
    CHECK(next((1u << kKeyDown) | (1u << kKeyUp)) == kKeyDown);
    CHECK(next(1u << kLeftDown) == 0);
    CHECK(next(kAny) == kLeftUp && next(kAny) == kKeyUp && next(kAny) == 0);
}
// Opened by the program, as Path of Exile does in -applicationDidFinishLaunching:.
static void test_code_storyboard() {
    const auto name_of = [](void* o) { return std::string(o ? objc::object_class(o)->name : "nil"); };
    g_loaded = g_awake = g_appeared = 0;
    g_log.clear();
    void* sb = msg(cls("NSStoryboard"), "storyboardWithName:bundle:", str("Client"), static_cast<void*>(nullptr));
    void* wc = msg(sb, "instantiateInitialController");
    CHECK_TEXT(name_of(wc), "NSWindowController");
    msg<void>(wc, "loadWindow");
    CHECK(msg<bool>(wc, "isWindowLoaded"));
    void* w = msg(wc, "window");
    CHECK_TEXT(name_of(w), "NSWindow");
    CHECK(msg(w, "windowController") == wc && msg(wc, "storyboard") == sb);
    void* vc = msg(w, "contentViewController");
    CHECK_TEXT(name_of(vc), "ClientViewController");
    CHECK(msg(wc, "contentViewController") == vc && msg(vc, "storyboard") == sb);
    CHECK_TEXT(name_of(msg(vc, "view")), "MTKView");
    CHECK(msg(w, "contentView") == msg(vc, "view"));
    CHECK(g_loaded == 1 && g_awake == 1);
    CHECK(g_appeared == 0 && !msg<bool>(w, "isVisible"));  // not on screen yet
    msg<void>(wc, "showWindow:", static_cast<void*>(nullptr));
    CHECK(g_appeared == 1 && msg<bool>(w, "isVisible"));
    msg<void>(w, "orderFront:", static_cast<void*>(nullptr));
    CHECK(g_appeared == 1);
    CHECK(g_log.find("ClientViewController.loginPanel = LoginPanel") != std::string::npos);
    CHECK(g_log.find("NSButton.login: = LoginPanel") != std::string::npos);
    CHECK(g_log.find("Unimplemented") == std::string::npos);
    darwin_dispatch_drain_main_queue();
    test_input_of_a_controller(w, vc);
}
static void test_view_frames() {
    // The view of the start-up draws through its delegate at every tick of the display link, on the main queue.
    CHECK(g_link_runs && g_link_callback);
    g_frames = g_drawables = 0;
    tick(1);
    CHECK(g_frames == 0);  // not on the link's thread
    darwin_dispatch_drain_main_queue();
    CHECK(g_frames == 1 && g_drawables == 1);
    tick(3);  // the main thread was busy: one frame, not three
    darwin_dispatch_drain_main_queue();
    CHECK(g_frames == 2 && g_drawables == 2);
    CHECK(g_events.find("another-drawable") == std::string::npos);

    void* v = msg(msg(cls("MTKView"), "alloc"), "initWithFrame:device:", 0.0, 0.0, 10.0, 10.0, static_cast<void*>(nullptr));
    CHECK(v && msg<int64_t>(v, "preferredFramesPerSecond") == 60 && msg<uint64_t>(v, "colorPixelFormat") == 80 && !msg<bool>(v, "isPaused"));
    msg<void>(v, "setDrawableSize:", Size{640.0, 360.0});
    CHECK(msg<Size>(v, "drawableSize").w == 640.0);
    g_link_runs = false;
    darwin_dispatch_drain_main_queue();
    CHECK(!g_link_runs);  // nothing draws into it: no display link
    msg<void>(v, "setDelegate:", g_delegate_of_view);
    g_told = {};
    darwin_dispatch_drain_main_queue();
    CHECK(g_told.w == 640.0 && g_link_runs);
    CHECK(msg(v, "delegate") == g_delegate_of_view);
    g_frames = 0;
    msg<void>(v, "setPreferredFramesPerSecond:", int64_t{30});
    darwin_dispatch_drain_main_queue();
    for (int i = 0; i < 6; ++i) {
        tick(1);
        darwin_dispatch_drain_main_queue();
    }
    CHECK(g_frames == 3);
    msg<void>(v, "setPaused:", true);
    darwin_dispatch_drain_main_queue();
    CHECK(!g_link_runs);
    msg<void>(v, "draw");
    CHECK(g_frames == 4);
    msg<void>(v, "setPaused:", false);
    darwin_dispatch_drain_main_queue();
    CHECK(g_link_runs);
    tick(2);
    msg<void>(v, "release");  // with a frame on its way
    CHECK(!g_link_runs);
    darwin_dispatch_drain_main_queue();
    CHECK(g_frames == 4);
}

// --- A window of controls made in code, drawn by the launcher as a form (frameworks_controls.inl) --------------------
struct Rect {
    double x, y, w, h;
};
static std::string g_form, g_clicked;
static int g_forms = 0;
// The id of the item whose text is `t` in the form's JSON.
static int form_id(const std::string& t) {
    const size_t at = g_form.find("\"t\":\"" + t + "\"");
    const size_t id = at == std::string::npos ? at : g_form.rfind("{\"id\":", at);
    return id == std::string::npos ? -1 : std::atoi(g_form.c_str() + id + 6);
}
static int form_id_of_kind(const char* kind) {
    const size_t at = g_form.find(std::string("\"k\":\"") + kind + "\"");
    const size_t id = at == std::string::npos ? at : g_form.rfind("{\"id\":", at);
    return id == std::string::npos ? -1 : std::atoi(g_form.c_str() + id + 6);
}
// SDL's window, asked for at another size than the screen's: SDL hears inside -setFrame:display: that it is the screen all
// the same. Another program's window hears nothing, nor does one that asks for the screen's size, and one that never stops
// asking is answered eight times.
static int g_sdl_resizes = 0;
static Rect g_sdl_size{};
static void test_sdl_window() {
    ObjcClass* listener = game_class("Test_WindowListener", "NSObject");
    objc::register_method(listener, "windowDidResize:", reinterpret_cast<IMP>(+[](void*, SEL, void* note) {
        ++g_sdl_resizes;
        void* const w = msg(note, "object");  // the method called straight: see the top of this file
        const SEL frame = objc::register_selector("frame");
        g_sdl_size = reinterpret_cast<Rect (*)(void*, SEL)>(mlr_objc_lookup_imp(w, frame))(w, frame);
    }));
    game_class("SDLTestWindow", "NSWindow");
    game_class("OtherTestWindow", "NSWindow");
    const Rect screen{0.0, 0.0, 2560.0, 1440.0};
    void* delegate = msg(msg(cls("Test_WindowListener"), "alloc"), "init");
    void* sdl = msg(msg(cls("SDLTestWindow"), "alloc"), "initWithContentRect:styleMask:backing:defer:", screen, uint64_t{3}, uint64_t{2}, false);
    void* other = msg(msg(cls("OtherTestWindow"), "alloc"), "initWithContentRect:styleMask:backing:defer:", screen, uint64_t{3}, uint64_t{2}, false);
    msg<void>(sdl, "setDelegate:", delegate);
    msg<void>(other, "setDelegate:", delegate);
    msg<void>(other, "setFrame:display:", Rect{100.0, 100.0, 800.0, 600.0}, true);
    msg<void>(sdl, "setFrame:display:", screen, true);
    CHECK(g_sdl_resizes == 0);
    msg<void>(sdl, "setFrame:display:", Rect{100.0, 100.0, 800.0, 600.0}, true);
    CHECK(g_sdl_resizes == 1);
    CHECK(g_sdl_size.w == 2560.0 && g_sdl_size.h == 1440.0);
    for (int i = 0; i < 40; ++i) msg<void>(sdl, "setFrame:display:", Rect{100.0, 100.0, 800.0, 600.0}, true);
    CHECK(g_sdl_resizes >= 8 && g_sdl_resizes <= 16);  // 16: the ten seconds ended in between
    msg<void>(sdl, "setMouseConfinementRect:", Rect{0.0, 0.0, 10.0, 10.0});
}

static void test_forms() {
    fw::set_ui_form_sink(+[](const char* json) {
        g_form = json;
        ++g_forms;
    });
    darwin_dispatch_drain_main_queue();
    g_forms = 0;
    ObjcClass* opts = game_class("OptionsController", "NSObject");
    objc::register_method(opts, "playClicked:", reinterpret_cast<IMP>(+[](void*, SEL, void*) { g_clicked += "play "; }));
    objc::register_method(opts, "qualityChanged:", reinterpret_cast<IMP>(+[](void*, SEL, void* sender) {
        g_clicked += "quality=" + std::to_string(msg<int64_t>(sender, "indexOfSelectedItem")) + " ";
    }));
    void* target = msg(msg(cls("OptionsController"), "alloc"), "init");
    void* w = msg(msg(cls("NSWindow"), "alloc"), "initWithContentRect:styleMask:backing:defer:", Rect{0.0, 0.0, 480.0, 300.0},
                  uint64_t{3}, uint64_t{2}, false);
    msg<void>(w, "setTitle:", str("Options"));
    void* content = msg(w, "contentView");
    CHECK(content != nullptr);
    void* label = msg(cls("NSTextField"), "labelWithString:", str("Quality"));
    msg<void>(label, "setFrame:", Rect{20.0, 250.0, 100.0, 20.0});
    msg<void>(content, "addSubview:", label);
    void* pop = msg(msg(cls("NSPopUpButton"), "alloc"), "initWithFrame:pullsDown:", Rect{130.0, 248.0, 200.0, 24.0}, false);
    void* names = msg(cls("NSMutableArray"), "array");
    msg<void>(names, "addObject:", str("Low"));
    msg<void>(names, "addObject:", str("High"));
    msg<void>(pop, "addItemsWithTitles:", names);
    msg<void>(pop, "selectItemAtIndex:", int64_t{1});
    msg<void>(pop, "setTarget:", target);
    msg<void>(pop, "setAction:", objc::register_selector("qualityChanged:"));
    msg<void>(content, "addSubview:", pop);
    void* pass = msg(msg(cls("NSSecureTextField"), "alloc"), "initWithFrame:", Rect{20.0, 200.0, 200.0, 22.0});
    msg<void>(pass, "setStringValue:", str("hunter2"));
    msg<void>(content, "addSubview:", pass);
    void* play = msg(cls("NSButton"), "buttonWithTitle:target:action:", str("Play"), target, objc::register_selector("playClicked:"));
    msg<void>(play, "setKeyEquivalent:", str("\r"));
    msg<void>(play, "setFrame:", Rect{380.0, 20.0, 80.0, 30.0});
    msg<void>(content, "addSubview:", play);
    darwin_dispatch_drain_main_queue();
    CHECK(g_forms == 0);  // not on screen yet
    msg<void>(w, "makeKeyAndOrderFront:", static_cast<void*>(nullptr));
    darwin_dispatch_drain_main_queue();
    CHECK(g_forms == 1);
    CHECK(g_form.find("\"title\":\"Options\"") != std::string::npos);
    CHECK(g_form.find("\"w\":480.000,\"h\":300.000") != std::string::npos);
    CHECK(g_form.find("\"items\":[\"Low\",\"High\"],\"sel\":1") != std::string::npos);
    CHECK(g_form.find("\"k\":\"secure\"") != std::string::npos);
    CHECK(g_form.find("hunter2") == std::string::npos);  // a password never leaves the game
    CHECK(g_form.find("\"def\":1") != std::string::npos);
    const int label_id = form_id("Quality");
    CHECK(label_id > 0 && g_form.find("{\"id\":" + std::to_string(label_id) + ",\"k\":\"label\",\"x\":20.000,\"y\":30.000") != std::string::npos);
    g_clicked.clear();
    fw::ui_form_event(form_id("Play"), 1, "", 0.0);
    darwin_dispatch_drain_main_queue();
    CHECK_TEXT(g_clicked, "play ");
    fw::ui_form_event(form_id_of_kind("popup"), 4, "", 0.0);
    darwin_dispatch_drain_main_queue();
    CHECK_TEXT(g_clicked, "play quality=0 ");
    CHECK(g_form.find("\"sel\":0") != std::string::npos);
    const int forms = g_forms;
    fw::ui_form_event(form_id_of_kind("secure"), 2, "s3cret", 0.0);
    darwin_dispatch_drain_main_queue();
    CHECK_TEXT(text(msg(pass, "stringValue")), "s3cret");
    CHECK(g_forms == forms && g_form.find("s3cret") == std::string::npos);
    // The game's own picture takes the window: no form any more.
    ObjcClass* mv = game_class("GameMetalView", "NSView");
    objc::register_method(mv, "makeBackingLayer", reinterpret_cast<IMP>(+[](void*, SEL) -> void* { return nullptr; }));
    void* metal = msg(msg(cls("GameMetalView"), "alloc"), "initWithFrame:", Rect{0.0, 0.0, 480.0, 300.0});
    msg<void>(w, "setContentView:", metal);
    darwin_dispatch_drain_main_queue();
    CHECK(g_form.empty() && g_forms == forms + 1);
    msg<void>(w, "close");
    darwin_dispatch_drain_main_queue();
    CHECK(g_log.find("Unimplemented") == std::string::npos);
    fw::set_ui_form_sink(nullptr);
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

// ---------------------------------------------------------------------------------------------------------------------
// @protocol(X) of an image: protocol_t and the list of what it adopts.
struct Proto;
struct ProtoList {
    uint64_t count;
    const Proto* list[2];
};
struct Proto {
    uint64_t isa;
    const char* name;
    const ProtoList* adopts;
    uint64_t rest[8];
};
static void test_protocols() {
    static const Proto resource{0, "MTLResource", nullptr, {}}, heap{0, "MTLHeap", nullptr, {}}, buffer{0, "MTLBuffer", nullptr, {}};
    static const ProtoList of_resource{1, {&resource, nullptr}};
    static const Proto texture{0, "MTLTexture", &of_resource, {}}, texture2{0, "MTLTexture", &of_resource, {}};
    static const Proto enc{0, "MTLCommandEncoder", nullptr, {}}, enc4{0, "MTL4CommandEncoder", nullptr, {}};
    static const Proto nsobject{0, "NSObject", nullptr, {}}, copying{0, "NSCopying", nullptr, {}};
    auto* nsobj = static_cast<ObjcClass*>(cls("NSObject"));
    // The runtime's own Metal classes, told by their names.
    ObjcClass* tex = objc::register_class("MlrMTLTexture", nsobj, sizeof(ObjcObject));
    ObjcClass* renc = objc::register_class("MlrMTLRenderCommandEncoder", nsobj, sizeof(ObjcObject));
    ObjcClass* renc4 = objc::register_class("MlrMTL4RenderCommandEncoder", renc, sizeof(ObjcObject));
    void* t = objc::alloc_object(tex, sizeof(ObjcObject));
    void* e = objc::alloc_object(renc, sizeof(ObjcObject));
    void* e4 = objc::alloc_object(renc4, sizeof(ObjcObject));
    const auto conforms = [](const void* o, const Proto& p) { return msg<bool>(o, "conformsToProtocol:", static_cast<const void*>(&p)); };
    CHECK(conforms(t, texture) && conforms(t, texture2) && conforms(t, resource) && conforms(t, nsobject));
    CHECK(!conforms(t, buffer) && !conforms(t, heap) && !conforms(t, copying));
    CHECK(conforms(tex, texture) && !conforms(tex, heap));  // +conformsToProtocol:
    CHECK(conforms(e, enc) && !conforms(e, enc4));
    CHECK(conforms(e4, enc4) && !conforms(e4, enc));
    CHECK(!msg<bool>(t, "conformsToProtocol:", static_cast<const void*>(nullptr)));
    CHECK(conforms(str("a"), copying) && conforms(msg(cls("NSMutableDictionary"), "dictionary"), copying));
    // A class of the program: what it adds, what that adopts, and its subclasses.
    const auto pair = sym<ObjcClass* (*)(ObjcClass*, const char*, size_t)>("libobjc", "_objc_allocateClassPair");
    const auto done = sym<void (*)(ObjcClass*)>("libobjc", "_objc_registerClassPair");
    const auto add = sym<bool (*)(ObjcClass*, const void*)>("libobjc", "_class_addProtocol");
    const auto direct = sym<bool (*)(ObjcClass*, const void*)>("libobjc", "_class_conformsToProtocol");
    ObjcClass* wrap = pair(nsobj, "TestTextureWrapper", 0);
    done(wrap);
    ObjcClass* below = pair(wrap, "TestTextureWrapperBelow", 0);
    done(below);
    void* w = objc::alloc_object(below, sizeof(ObjcObject));
    CHECK(!conforms(w, texture));  // asked before it is added: the answer is not kept past the change
    CHECK(add(wrap, &texture) && !add(wrap, &texture2));
    CHECK(conforms(w, texture) && conforms(w, resource) && !conforms(w, heap));
    CHECK(direct(wrap, &texture));
    CHECK_TEXT(sym<const char* (*)(const void*)>("libobjc", "_protocol_getName")(&texture), "MTLTexture");
    const auto same = sym<bool (*)(const void*, const void*)>("libobjc", "_protocol_isEqual");
    CHECK(same(&texture, &texture2) && !same(&texture, &resource));
    const auto adopts = sym<bool (*)(const void*, const void*)>("libobjc", "_protocol_conformsToProtocol");
    CHECK(adopts(&texture, &resource) && !adopts(&resource, &texture));
}

// Sniper Elite 4 reads the pad each frame and names no player; its handler is on the keyboard. Up to 0.6.47 that one held the
// pad back.
static void test_polled_pad() {
    static Block key{.invoke = reinterpret_cast<void*>(+[](void*, void*, void*, int64_t, bool) {})};
    void* const keys = msg(msg(cls("GCKeyboard"), "coalescedKeyboard"), "keyboardInput");
    CHECK(keys != nullptr);
    msg<void>(keys, "setKeyChangedHandler:", &key);
    const auto turns = [](const fw::VirtualGamepadState& st) {
        fw::set_virtual_gamepad_state(st);
        for (int i = 0; i < 60; ++i) {
            objc::AutoreleasePoolScope pool;
            fw::main_run_loop_tick();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    };
    const auto pad = [] { return msg(msg(cls("GCController"), "current"), "extendedGamepad"); };
    fw::VirtualGamepadState st{};
    st.buttons = 1u << fw::kVgpA;
    st.lx = 0.5f;
    turns(st);
    CHECK(pad() != nullptr && msg<int64_t>(msg(cls("GCController"), "current"), "playerIndex") == -1);
    CHECK(msg<bool>(msg(pad(), "buttonA"), "isPressed") && !msg<bool>(msg(pad(), "buttonB"), "isPressed"));
    CHECK(msg<float>(msg(msg(pad(), "leftThumbstick"), "xAxis"), "value") == 0.5f);
    turns({});
    CHECK(!msg<bool>(msg(pad(), "buttonA"), "isPressed"));
    msg<void>(keys, "setKeyChangedHandler:", static_cast<void*>(nullptr));
}

// The pad as UE4 of Oceanhorn 2 reads it (issue 251): one -capture taken when the pad appears, the live elements compared with
// it at every frame, then the capture told what they were. A stick let go has to be a change as well.
static void test_kept_pad_state() {
    const auto turns = [](const fw::VirtualGamepadState& st) {
        fw::set_virtual_gamepad_state(st);
        for (int i = 0; i < 40; ++i) {
            objc::AutoreleasePoolScope pool;
            fw::main_run_loop_tick();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    };
    const auto x_of = [](void* gamepad) { return msg<float>(msg(msg(gamepad, "leftThumbstick"), "xAxis"), "value"); };
    const auto a_of = [](void* gamepad) { return msg<bool>(msg(gamepad, "buttonA"), "isPressed"); };
    void* const pad = msg(msg(cls("GCController"), "controllers"), "firstObject");
    void* const live = msg(pad, "extendedGamepad");
    turns({});
    void* const taken = msg(msg(pad, "capture"), "retain");
    void* const kept = msg(taken, "extendedGamepad");
    CHECK(kept && kept != live && x_of(kept) == 0.0f && !a_of(kept));

    fw::VirtualGamepadState st{};
    st.lx = 0.5f;
    st.buttons = 1u << fw::kVgpA;
    turns(st);
    CHECK(x_of(live) == 0.5f && a_of(live) && x_of(kept) == 0.0f && !a_of(kept));
    st.lx = 1.0f;
    turns(st);  // came in after the game had read the stick: the next frame's change, not a part of this state
    msg<void>(kept, "setStateFromExtendedGamepad:", live);
    CHECK(x_of(kept) == 0.5f && a_of(kept));
    CHECK(x_of(live) == 1.0f);
    msg<void>(kept, "setStateFromExtendedGamepad:", live);
    CHECK(x_of(kept) == 1.0f);
    turns({});
    CHECK(x_of(live) == 0.0f && !a_of(live) && x_of(kept) == 1.0f && a_of(kept));
    // Its values are the game's, however many captures come after it.
    for (int i = 0; i < 100; ++i) {
        objc::AutoreleasePoolScope pool;
        CHECK(msg(pad, "capture") != taken);
    }
    CHECK(x_of(kept) == 1.0f && a_of(kept));
    msg<void>(live, "setStateFromExtendedGamepad:", kept);  // a real pad is not told
    CHECK(x_of(live) == 0.0f && !a_of(live));
    void* const own = msg(msg(cls("GCController"), "controllerWithExtendedGamepad"), "extendedGamepad");
    CHECK(own && own != live && own != kept && x_of(own) == 0.0f);
    msg<void>(own, "setStateFromExtendedGamepad:", kept);
    CHECK(x_of(own) == 1.0f && a_of(own));
    msg<void>(kept, "setStateFromExtendedGamepad:", live);
    CHECK(x_of(kept) == 0.0f && !a_of(kept) && x_of(own) == 1.0f);
    msg<void>(taken, "release");
}

// The parts of a date, a date made of parts, a date written out (all three in the phone's time zone), and a notification the
// game makes itself.
static void test_dates_and_own_notifications() {
    void* const calendar = msg(cls("NSCalendar"), "currentCalendar");
    const std::time_t at = 1700000000;
    std::tm tm{};
    localtime_r(&at, &tm);
    void* const date = msg(cls("NSDate"), "dateWithTimeIntervalSince1970:", static_cast<double>(at) + 0.25);
    const uint64_t day = 1u << 2 | 1u << 3 | 1u << 4, clock = 1u << 5 | 1u << 6 | 1u << 7;
    void* const parts = msg(calendar, "components:fromDate:", day | clock, date);
    CHECK(msg<int64_t>(parts, "year") == tm.tm_year + 1900 && msg<int64_t>(parts, "month") == tm.tm_mon + 1 &&
          msg<int64_t>(parts, "day") == tm.tm_mday && msg<int64_t>(parts, "hour") == tm.tm_hour &&
          msg<int64_t>(parts, "minute") == tm.tm_min && msg<int64_t>(parts, "second") == tm.tm_sec);
    CHECK(msg<int64_t>(parts, "weekday") == INT64_MAX);  // not asked for
    CHECK(msg<int64_t>(calendar, "component:fromDate:", uint64_t{1u << 9}, date) == tm.tm_wday + 1);
    CHECK(msg<double>(msg(calendar, "dateFromComponents:", parts), "timeIntervalSince1970") == static_cast<double>(at));
    void* const own = msg(msg(cls("NSDateComponents"), "alloc"), "init");
    CHECK(msg<int64_t>(own, "year") == INT64_MAX);
    msg<void>(own, "setYear:", int64_t{2001});
    msg<void>(own, "setMonth:", int64_t{2});
    msg<void>(own, "setDay:", int64_t{3});
    void* const made = msg(calendar, "dateFromComponents:", own);
    CHECK(msg<int64_t>(calendar, "component:fromDate:", uint64_t{1u << 4}, made) == 3 &&
          msg<int64_t>(calendar, "component:fromDate:", uint64_t{1u << 5}, made) == 0);
    msg<void>(own, "release");
    CHECK(msg(calendar, "components:fromDate:", day, static_cast<void*>(nullptr)) == nullptr);

    void* const format = msg(msg(cls("NSDateFormatter"), "alloc"), "init");
    msg<void>(format, "setDateFormat:", str("yyyy-MM-dd HH:mm:ss"));
    char want[32];
    std::strftime(want, sizeof(want), "%Y-%m-%d %H:%M:%S", &tm);
    CHECK_TEXT(text(msg(format, "stringFromDate:", date)), want);
    msg<void>(format, "release");

    void* kept = nullptr;
    void* const object = msg(msg(cls("NSObject"), "alloc"), "init");
    {
        objc::AutoreleasePoolScope pool;
        kept = msg(msg(cls("NSNotification"), "notificationWithName:object:", str("MachlatorTest"), object), "retain");
    }
    CHECK_TEXT(text(msg(kept, "name")), "MachlatorTest");
    CHECK(msg(kept, "object") == object && msg(kept, "userInfo") == nullptr);
    CHECK(objc::retain_count(static_cast<objc::ObjcObject*>(object)) == 2);
    msg<void>(kept, "release");
    CHECK(objc::retain_count(static_cast<objc::ObjcObject*>(object)) == 1);
    msg<void>(object, "release");
}

// The pad through -[GCController input] (macOS 14), as NX2Apple's front end takes it: no player index until a press has come,
// a handler of the older interface on the home button only, and in the live handler a -capture whose time must be later
// than the one taken when the pad was found.
static std::string g_live;
static void* g_live_input = nullptr;
static double g_not_before = 0.0;
static void test_live_pad_input() {
    static const Proto linear{0, "GCLinearInput", nullptr, {}}, live{0, "GCDevicePhysicalInput", nullptr, {}},
        state_proto{0, "GCDevicePhysicalInputState", nullptr, {}}, axis2d{0, "GCDirectionPadElement", nullptr, {}};
    const auto conforms = [](const void* o, const Proto& p) { return msg<bool>(o, "conformsToProtocol:", static_cast<const void*>(&p)); };
    const auto name = [](const char* sym) { return constant("GameController", sym); };
    void* pad = msg(msg(cls("GCController"), "controllers"), "firstObject");
    CHECK(msg<int64_t>(pad, "playerIndex") == -1);
    static Block home{.invoke = reinterpret_cast<void*>(+[](void*, void*, float, bool down) { g_live += down ? "H+ " : "H- "; })};
    msg<void>(msg(msg(pad, "extendedGamepad"), "buttonHome"), "setPressedChangedHandler:", &home);
    void* in = g_live_input = msg(pad, "input");
    CHECK(in != nullptr && in == msg(pad, "input") && in == msg(in, "unmappedInput"));
    CHECK(conforms(in, live) && conforms(in, state_proto));
    msg<void>(in, "setQueue:", static_cast<void*>(darwin_dispatch_main_q));
    CHECK(msg(in, "elementValueDidChangeHandler") == nullptr);
    void* first = msg(in, "capture");
    CHECK(first != nullptr && first != in && conforms(first, state_proto) && !conforms(first, live));
    g_not_before = msg<double>(first, "lastEventTimestamp") + msg<double>(first, "lastEventLatency");
    static Block changed{.invoke = reinterpret_cast<void*>(+[](void*, void* input, void* element) {
        CHECK(input == g_live_input);
        void* s = msg(input, "capture");
        const double at = msg<double>(s, "lastEventTimestamp");
        if (!(at > g_not_before)) g_live += "old ";
        const auto down = [&](const char* sym) {
            return msg<bool>(msg(msg(msg(s, "buttons"), "objectForKeyedSubscript:", constant("GameController", sym)), "pressedInput"), "isPressed");
        };
        if (down("_GCInputButtonA")) g_live += "A";
        if (down("_GCInputLeftTrigger")) g_live += "LT";
        if (down("_GCInputLeftPaddle") || down("_GCInputXboxPaddleOne") || down("_GCInputButtonShare")) g_live += "?";
        void* cross = msg(msg(s, "dpads"), "objectForKeyedSubscript:", constant("GameController", "_GCInputDirectionPad"));
        if (msg<bool>(msg(cross, "left"), "isPressed")) g_live += "<";
        void* stick = msg(msg(s, "dpads"), "objectForKeyedSubscript:", constant("GameController", "_GCInputLeftThumbstick"));
        const float x = msg<float>(msg(stick, "xAxis"), "value");
        if (x != 0.0f) g_live += "x" + std::to_string(static_cast<int>(x * 100.0f + 0.5f));
        g_live += ":" + text(msg(msg(element, "aliases"), "anyObject")) + " ";
    })};
    msg<void>(in, "setElementValueDidChangeHandler:", &changed);
    CHECK(msg(in, "elementValueDidChangeHandler") == static_cast<void*>(&changed));

    fw::VirtualGamepadState st{};
    const auto turns = [&](int ms) {
        fw::set_virtual_gamepad_state(st);
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (std::chrono::steady_clock::now() < end) {
            objc::AutoreleasePoolScope pool;
            fw::main_run_loop_tick();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return std::exchange(g_live, std::string());
    };
    st.buttons = 1u << fw::kVgpA;
    CHECK_TEXT(turns(120), "A:Button A ");  // shown though the program has named no player
    st.lx = 0.5f;
    CHECK_TEXT(turns(120), "Ax50:Left Thumbstick ");
    void* held = msg(msg(in, "capture"), "retain");
    void* held_a = msg(msg(held, "buttons"), "objectForKeyedSubscript:", name("_GCInputButtonA"));
    CHECK(msg<float>(held_a, "value") == 1.0f && conforms(held_a, linear));
    const double when = msg<double>(held_a, "lastPressedStateTimestamp"), newest = msg<double>(held, "lastEventTimestamp");
    CHECK(when > 0.0 && newest > when);
    st.buttons = 1u << fw::kVgpDpadLeft;
    st.lx = 0.0f;
    st.lt = 0.75f;
    CHECK_TEXT(turns(120), "LT<:Button A LT<:Left Trigger LT<:Direction Pad LT<:Left Thumbstick ");
    st = {};
    CHECK_TEXT(turns(120), ":Left Trigger :Direction Pad ");
    // A state that is held keeps its values, whatever came since and however many others were taken.
    for (int i = 0; i < 200; ++i) {
        objc::AutoreleasePoolScope pool;
        CHECK(msg(in, "capture") != held);
    }
    CHECK(msg<bool>(held_a, "isPressed") && msg<double>(held, "lastEventTimestamp") == newest);
    CHECK(msg<uint64_t>(msg(held, "elements"), "count") == 16 && msg<uint64_t>(msg(held, "axes"), "count") == 0);
    CHECK(conforms(msg(held, "objectForKeyedSubscript:", name("_GCInputRightThumbstick")), axis2d));
    CHECK(msg(held, "device") == pad && msg(msg(held, "buttons"), "objectForKeyedSubscript:", static_cast<void*>(nullptr)) == nullptr);
    msg<void>(held, "release");
    CHECK(sym<void* (*)(int64_t)>("GameController", "_GCInputBackLeftButton")(1) != nullptr);
    st.buttons = 1u << fw::kVgpHome;
    CHECK_TEXT(turns(120), "H+ :Button Home ");
    st = {};
    turns(120);

    // The states as a queue: a short press is two of them, in order; without room only the newest is left.
    msg<void>(in, "setElementValueDidChangeHandler:", static_cast<void*>(nullptr));
    while (msg(in, "nextInputState")) {}
    msg<void>(in, "setInputStateQueueDepth:", int64_t{8});
    st.buttons = 1u << fw::kVgpB;
    fw::set_virtual_gamepad_state(st);
    st = {};
    turns(150);
    void* one = msg(in, "nextInputState");
    void* two = msg(in, "nextInputState");
    CHECK(one && two && msg(in, "nextInputState") == nullptr);
    void* b = msg(one, "objectForKeyedSubscript:", name("_GCInputButtonB"));
    CHECK(msg<bool>(b, "isPressed") && !msg<bool>(msg(two, "objectForKeyedSubscript:", name("_GCInputButtonB")), "isPressed"));
    CHECK(msg<double>(two, "lastEventTimestamp") > msg<double>(one, "lastEventTimestamp"));
    CHECK(msg<int64_t>(two, "changeForElement:", b) == 1);
    CHECK(msg<int64_t>(two, "changeForElement:", msg(one, "objectForKeyedSubscript:", name("_GCInputButtonA"))) == 0);
    void* changes = msg(one, "changedElements");
    CHECK(msg(changes, "nextObject") == b && msg(changes, "nextObject") == nullptr);
    msg<void>(in, "setInputStateQueueDepth:", int64_t{1});
    fw::set_virtual_gamepad_state({.buttons = 1u << fw::kVgpB});
    turns(150);
    one = msg(in, "nextInputState");
    CHECK(one && msg(in, "nextInputState") == nullptr);
    CHECK(!msg<bool>(msg(one, "objectForKeyedSubscript:", name("_GCInputButtonB")), "isPressed"));
    msg<void>(msg(msg(pad, "extendedGamepad"), "buttonHome"), "setPressedChangedHandler:", static_cast<void*>(nullptr));
}
// Unity's Game Controller plug-in from Apple (Swift), answered by the runtime (engines/unity/apple_gamecontroller_plugin.cpp):
// the structures as the managed side declares them.
static std::string g_pad_told;
static void test_controller_plugin(const std::string& dir) {
    struct Handle {
        const char *id, *product, *vendor;
        bool attached, haptics, light, battery;
    };
    struct List {
        const Handle* first;
        int32_t count;
    };
    struct State {
        float v[25];
        int32_t battery;
    };
    const std::string app = "/WithPlugin" + std::to_string(::getpid()) + ".app", contents = dir + app + "/Contents";
    const auto ask = [&] {
        machlator::g_dlsym_hooks.clear();
        machlator::game::LaunchArgs la{contents, "", nullptr};
        for (auto hook : machlator::launch_hooks()) hook(la);
        return machlator::g_dlsym_hooks.size();
    };
    CHECK(ask() == 0);
    for (const char* sub : {"", "/Contents", "/Contents/PlugIns", "/Contents/PlugIns/GameControllerWrapper.bundle"}) {
        ::mkdir((dir + app + sub).c_str(), 0755);
    }
    CHECK(ask() == 1);
    if (machlator::g_dlsym_hooks.empty()) return;
    CHECK_TEXT(machlator::g_dlsym_hooks[0].first, "GameControllerWrapper");
    const auto fn = [](const char* name) { return machlator::g_dlsym_hooks[0].second(name, reinterpret_cast<void*>(1)); };
    CHECK(machlator::g_dlsym_hooks[0].second("GameControllerWrapper_PollController", nullptr) == nullptr);
    CHECK(fn("UnityPluginLoad") == reinterpret_cast<void*>(1));

    const List list = reinterpret_cast<List (*)()>(fn("GameControllerWrapper_GetConnectedControllers"))();
    CHECK(list.count == 1 && list.first && list.first->id && !list.first->haptics && !list.first->battery);
    reinterpret_cast<void (*)(void (*)(Handle), void (*)(Handle))>(fn("GameControllerWrapper_SetConnectionHandlers"))(
        +[](Handle h) {
            g_pad_told += std::string(h.id) + "/" + h.product;
            for (const char* t : {h.id, h.product, h.vendor}) std::free(const_cast<char*>(t));
        },
        +[](Handle) { g_pad_told += "gone"; });
    CHECK_TEXT(g_pad_told, "");  // later, on the main thread
    darwin_dispatch_drain_main_queue();
    CHECK_TEXT(g_pad_told, "machlator-gamepad/Xbox One");

    const auto poll = reinterpret_cast<State (*)(const char*)>(fn("GameControllerWrapper_PollController"));
    const auto turns = [](const fw::VirtualGamepadState& st) {
        fw::set_virtual_gamepad_state(st);
        for (int i = 0; i < 60; ++i) {
            objc::AutoreleasePoolScope pool;
            fw::main_run_loop_tick();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    };
    const auto held = [&](const State& s) {
        static const char* kNames[25] = {"home", "menu", "options", "A", "B", "Y", "X", "R1", "R2", "L1", "L2", "dx", "dy", "lx", "ly", "L3",
                                         "rx", "ry", "R3", "t", "tx", "ty", "ux", "uy", "level"};
        std::string out;
        for (int i = 0; i < 25; ++i) {
            if (s.v[i] != 0.0f) out += std::string(kNames[i]) + "=" + std::to_string(static_cast<int>(s.v[i] * 100.0f)) + " ";
        }
        return out;
    };
    turns({});
    CHECK_TEXT(held(poll("machlator-gamepad")), "");
    CHECK(poll("machlator-gamepad").battery == -1);
    fw::VirtualGamepadState st{};
    st.buttons = 1u << fw::kVgpA | 1u << fw::kVgpY | 1u << fw::kVgpRightShoulder | 1u << fw::kVgpLeftThumbstickButton | 1u << fw::kVgpDpadUp | 1u << fw::kVgpMenu;
    st.lx = 0.5f;
    st.ry = -0.25f;
    st.lt = 0.75f;
    turns(st);
    CHECK_TEXT(held(poll("machlator-gamepad")), "menu=100 A=100 Y=100 R1=100 L2=75 dy=100 lx=50 L3=100 ry=-25 ");
    turns({});
    CHECK_TEXT(held(poll("machlator-gamepad")), "");
    struct Picture {
        int32_t w, h;
        void* data;
        int32_t length;
    };
    const Picture none = reinterpret_cast<Picture (*)(const char*, const char*)>(fn("GameControllerWrapper_GetSymbolForInputName"))("", "");
    CHECK(none.w == 0 && none.h == 0 && !none.data && none.length == 0);
    CHECK(reinterpret_cast<void* (*)(const char*, void*)>(fn("GameControllerWrapper_CreateHapticsEngine"))("", nullptr) == nullptr);
    std::fclose(std::fopen((contents + "/PlugIns/libCloudKitRecordFetcher.dylib").c_str(), "w"));
    CHECK(ask() == 2 && machlator::g_dlsym_hooks[1].second("CKRFFetch", reinterpret_cast<void*>(1)) != reinterpret_cast<void*>(1));
}

// CloudKit without an account: every question is answered, later, and nothing is kept past its answer.
static std::string g_cloud;
static void test_cloudkit() {
    const auto drain = [] {
        darwin_dispatch_drain_main_queue();
        return std::exchange(g_cloud, std::string());
    };
    static Block status{.invoke = reinterpret_cast<void*>(+[](void*, int64_t s, void* error) { g_cloud += "status " + std::to_string(s) + (error ? " error " : " "); })};
    static Block result{.invoke = reinterpret_cast<void*>(+[](void*, void* r, void* error) {
        g_cloud += (r ? "something " : "nothing ") + text(msg(error, "domain")) + " " + std::to_string(msg<int64_t>(error, "code")) + " ";
    })};
    static Block two{.invoke = reinterpret_cast<void*>(+[](void*, void* a, void* b, void* error) {
        g_cloud += (a || b ? "something " : "nothing2 ") + std::to_string(msg<int64_t>(error, "code")) + " ";
    })};
    static Block one{.invoke = reinterpret_cast<void*>(+[](void*, void* error) { g_cloud += "ended " + std::to_string(msg<int64_t>(error, "code")) + " "; })};
    static Block done{.invoke = reinterpret_cast<void*>(+[](void*) { g_cloud += "done "; })};

    void* container = msg(cls("CKContainer"), "defaultContainer");
    CHECK(container && container == msg(cls("CKContainer"), "defaultContainer"));
    void* named = msg(cls("CKContainer"), "containerWithIdentifier:", str("iCloud.test"));
    CHECK(named != container && named == msg(cls("CKContainer"), "containerWithIdentifier:", str("iCloud.test")));
    CHECK_TEXT(text(msg(named, "containerIdentifier")), "iCloud.test");
    msg<void>(container, "accountStatusWithCompletionHandler:", static_cast<void*>(&status));
    CHECK_TEXT(g_cloud, "");
    CHECK_TEXT(drain(), "status 3 ");
    msg<void>(container, "fetchUserRecordIDWithCompletionHandler:", static_cast<void*>(&result));
    CHECK_TEXT(drain(), "nothing CKErrorDomain 9 ");
    void* db = msg(container, "privateCloudDatabase");
    CHECK(db && db != msg(container, "publicCloudDatabase") && msg<int64_t>(db, "databaseScope") == 2);

    const auto make = [](const char* c) { return msg(cls(c), "alloc"); };
    void* id = msg(make("CKRecordID"), "initWithRecordName:", str("save"));
    CHECK_TEXT(text(msg(id, "recordName")), "save");
    CHECK_TEXT(text(msg(msg(id, "zoneID"), "zoneName")), "_defaultZone");
    void* record = msg(make("CKRecord"), "initWithRecordType:recordID:", str("Progress"), id);
    msg<void>(record, "setObject:forKey:", str("7"), str("level"));
    CHECK_TEXT(text(msg(record, "objectForKeyedSubscript:", str("level"))), "7");
    msg<void>(record, "setObject:forKeyedSubscript:", static_cast<void*>(nullptr), str("level"));
    CHECK(msg(record, "objectForKey:", str("level")) == nullptr && msg(record, "recordID") == id);
    void* plain = msg(make("CKRecord"), "initWithRecordType:", str("Progress"));
    CHECK(msg<size_t>(msg(msg(plain, "recordID"), "recordName"), "length") == 36);
    msg<void>(db, "saveRecord:completionHandler:", record, static_cast<void*>(&result));
    void* zone = msg(make("CKRecordZone"), "initWithZoneName:", str("Zone"));
    CHECK_TEXT(text(msg(msg(zone, "zoneID"), "zoneName")), "Zone");
    CHECK_TEXT(drain(), "nothing CKErrorDomain 9 ");

    // Operations: through the database, and through a queue of the game's own.
    void* list = msg(cls("NSArray"), "arrayWithObject:", record);
    void* save = msg(make("CKModifyRecordsOperation"), "initWithRecordsToSave:recordIDsToDelete:", list, static_cast<void*>(nullptr));
    CHECK(save != nullptr && msg<bool>(save, "isKindOfClass:", cls("NSOperation")));
    msg<void>(save, "setSavePolicy:", int64_t{1});
    msg<void>(save, "setModifyRecordsCompletionBlock:", static_cast<void*>(&two));
    msg<void>(save, "setCompletionBlock:", static_cast<void*>(&done));
    msg<void>(db, "addOperation:", save);
    CHECK_TEXT(drain(), "nothing2 9 done ");
    CHECK(msg<bool>(save, "isFinished"));
    void* query = msg(make("CKQuery"), "initWithRecordType:predicate:", str("Progress"), static_cast<void*>(nullptr));
    void* find = msg(make("CKQueryOperation"), "initWithQuery:", query);
    msg<void>(find, "setRecordFetchedBlock:", static_cast<void*>(&one));
    msg<void>(find, "setQueryCompletionBlock:", static_cast<void*>(&result));
    msg<void>(find, "start");
    CHECK_TEXT(g_cloud, "nothing CKErrorDomain 9 ");
    g_cloud.clear();
    void* zones = msg(cls("CKFetchRecordZonesOperation"), "fetchAllRecordZonesOperation");
    msg<void>(zones, "setFetchRecordZonesCompletionBlock:", static_cast<void*>(&result));
    msg<void>(db, "addOperation:", zones);
    void* changes = msg(make("CKFetchRecordZoneChangesOperation"), "init");
    msg<void>(changes, "setFetchRecordZoneChangesCompletionBlock:", static_cast<void*>(&one));
    msg<void>(db, "addOperation:", changes);
    CHECK_TEXT(drain(), "nothing CKErrorDomain 9 ended 9 ");
    for (void* o : {id, record, plain, zone, save, query, find, changes}) msg<void>(o, "release");
    CHECK_TEXT(text(constant("CloudKit", "_CKCurrentUserDefaultName")), "__defaultOwner__");
}

// Text from the phone's keyboard comes as key presses of a US keyboard.
static void test_typed_text() {
    void* app = msg(cls("NSApplication"), "sharedApplication");
    const auto next = [&] {
        return msg(app, "nextEventMatchingMask:untilDate:inMode:dequeue:", ~uint64_t{0}, static_cast<void*>(nullptr), static_cast<void*>(nullptr), true);
    };
    while (next()) {}
    fw::push_text("aB 1!\xC3\xA9\n~");
    std::string got;
    while (void* e = next()) {
        const uint64_t type = msg<uint64_t>(e, "type");
        got += (type == 10 ? "+" : type == 11 ? "-" : "?") + std::to_string(msg<uint16_t>(e, "keyCode"));
        got += "'" + text(msg(e, "characters")) + "'" + text(msg(e, "charactersIgnoringModifiers"));
        got += (msg<uint64_t>(e, "modifierFlags") & (1u << 17)) ? "S " : " ";
    }
    CHECK_TEXT(got, "+0'a'a -0'a'a +11'B'bS -11'B'bS +49' '  -49' '  +18'1'1 -18'1'1 +18'!'1S -18'!'1S "
                    "+52'\xC3\xA9'\xC3\xA9 -52'\xC3\xA9'\xC3\xA9 +50'~'`S -50'~'`S ");
}

// dlsym's argument is a C name: the library's own symbol has one '_' more, also when the name begins with one.
static void test_lookup_of_names() {
    static const char kNames[] = "\0_Plain\0__Hidden\0_Both\0__Both\0Bare";
    struct {
        machlator::macho::Nlist64 syms[5];
        char names[sizeof(kNames)];
    } table{};
    std::memcpy(table.names, kNames, sizeof(kNames));
    const uint32_t at[5] = {1, 8, 17, 23, 30};
    for (uint32_t i = 0; i < 5; ++i) {
        table.syms[i].n_strx = at[i];
        table.syms[i].n_type = machlator::macho::kNSect | machlator::macho::kNExt;
        table.syms[i].n_value = 0x10 * (i + 1);
    }
    machlator::loader::LoadedImage img;
    img.base = 0;
    img.parsed.linkedit_bias = reinterpret_cast<const uint8_t*>(&table);
    img.parsed.slice_size = sizeof(table);
    img.parsed.has_symtab = true;
    img.parsed.symtab.nsyms = 5;
    img.parsed.symtab.stroff = offsetof(decltype(table), names);
    img.parsed.symtab.strsize = sizeof(kNames);
    alignas(machlator::loader::DyldRuntime) static uint8_t room[sizeof(machlator::loader::DyldRuntime)];
    auto* dyld = reinterpret_cast<machlator::loader::DyldRuntime*>(room);  // the look-up reads nothing of its own
    const auto find = [&](const char* name) { return reinterpret_cast<uintptr_t>(dyld->lookup_symbol(&img, name)); };
    CHECK(find("Plain") == 0x10 && find("_Plain") == 0x10);
    CHECK(find("_Hidden") == 0x20 && find("__Hidden") == 0x20 && find("Hidden") == 0);
    CHECK(find("Both") == 0x30 && find("_Both") == 0x40);
    CHECK(find("Bare") == 0x50 && find("_Bare") == 0);
}

// Keys that are objects: held while they are in, found by their contents when they compare so.
static int g_keys_gone = 0;
struct ContentsObj : ObjcObject {
    int value;
};
static ObjcClass* g_contents_cls = nullptr;
static void* contents_obj(int v) {
    auto* o = static_cast<ContentsObj*>(objc::alloc_object(g_contents_cls, sizeof(ContentsObj)));
    o->value = v;
    objc::set_object_dtor(o, +[](ObjcObject*) { ++g_keys_gone; });
    return o;
}
static void test_dictionary_keys() {
    auto* nsobj = static_cast<ObjcClass*>(cls("NSObject"));
    ObjcClass* plain = objc::register_class("TestPlainKey", nsobj, sizeof(ObjcObject));
    const auto new_plain = [&] {
        auto* o = static_cast<ObjcObject*>(objc::alloc_object(plain, sizeof(ObjcObject)));
        objc::set_object_dtor(o, +[](ObjcObject*) { ++g_keys_gone; });
        return static_cast<void*>(o);
    };
    void* d = msg(msg(cls("NSMutableDictionary"), "alloc"), "init");
    g_keys_gone = 0;
    {
        objc::AutoreleasePoolScope pool;
        void* key = new_plain();
        msg<void>(d, "setObject:forKey:", str("one"), key);
        msg<void>(key, "release");
        CHECK(g_keys_gone == 0);
        CHECK_TEXT(text(msg(d, "objectForKey:", key)), "one");
        msg<void>(d, "setObject:forKey:", str("two"), key);  // the same key again: still one reference
        void* copy = msg(d, "mutableCopy");
        msg<void>(d, "removeObjectForKey:", key);
        CHECK(msg<uint64_t>(d, "count") == 0);
        CHECK_TEXT(text(msg(copy, "objectForKey:", key)), "two");
        msg<void>(d, "addEntriesFromDictionary:", copy);
        msg<void>(copy, "release");
        CHECK_TEXT(text(msg(d, "objectForKey:", key)), "two");
        msg<void>(d, "removeAllObjects");
    }
    CHECK(g_keys_gone == 1);
    {   // What convenience constructors and -allKeys hand out stays alive here, and so does a key in it.
        objc::AutoreleasePoolScope pool;
        void* key = new_plain();
        void* literal = msg(cls("NSDictionary"), "dictionaryWithObjects:forKeys:", msg(cls("NSArray"), "arrayWithObject:", str("v")),
                            msg(cls("NSArray"), "arrayWithObject:", key));
        CHECK_TEXT(text(msg(literal, "objectForKey:", key)), "v");
        CHECK(msg(msg(literal, "allKeys"), "firstObject") == key);
        CHECK(msg(msg(msg(literal, "keyEnumerator"), "allObjects"), "firstObject") == key);
        CHECK(g_keys_gone == 1);
    }
    {
        objc::AutoreleasePoolScope pool;
        const auto data = [](const std::string& b) { return msg(cls("NSData"), "dataWithBytes:length:", b.data(), uint64_t{b.size()}); };
        msg<void>(d, "setObject:forKey:", str("bytes"), data(std::string("a\0b", 3)));
        CHECK_TEXT(text(msg(d, "objectForKey:", data(std::string("a\0b", 3)))), "bytes");
        CHECK(msg(d, "objectForKey:", data(std::string("a\0c", 3))) == nullptr);
        CHECK(msg(d, "objectForKey:", data("a")) == nullptr);
        CHECK(msg<bool>(msg(msg(d, "allKeys"), "firstObject"), "isEqualToData:", data(std::string("a\0b", 3))));
        CHECK(msg<uint64_t>(data("xy"), "hash") == msg<uint64_t>(data("xy"), "hash"));
        msg<void>(d, "removeObjectForKey:", data(std::string("a\0b", 3)));
        CHECK(msg<uint64_t>(d, "count") == 0);
    }
    // MTLFunctionConstantValues and the like: equal by contents, the dictionary keeps a copy.
    g_contents_cls = objc::register_class("TestContentsKey", nsobj, sizeof(ContentsObj));
    objc::register_method(g_contents_cls, "copyWithZone:", reinterpret_cast<IMP>(+[](ContentsObj* o, SEL, void*) { return contents_obj(o->value); }));
    fw::set_key_contents(g_contents_cls, +[](const void* o) { return std::to_string(static_cast<const ContentsObj*>(o)->value); });
    g_keys_gone = 0;
    {
        objc::AutoreleasePoolScope pool;
        void *a = contents_obj(7), *same = contents_obj(7), *other = contents_obj(8);
        msg<void>(d, "setObject:forKey:", str("seven"), a);
        static_cast<ContentsObj*>(a)->value = 9;  // the program goes on to use its object for something else
        CHECK_TEXT(text(msg(d, "objectForKey:", same)), "seven");
        CHECK(msg(d, "objectForKey:", other) == nullptr && msg(d, "objectForKey:", a) == nullptr);
        for (void* o : {a, same, other}) msg<void>(o, "release");
    }
    CHECK(g_keys_gone == 3);
    void* again = msg(d, "mutableCopy");
    msg<void>(d, "release");
    CHECK(g_keys_gone == 3);  // the copy holds the same key
    CHECK(static_cast<ContentsObj*>(msg(msg(again, "allKeys"), "firstObject"))->value == 7);
}

// What the CFSet functions use for an NSSet.
static void test_set_bridge() {
    objc::AutoreleasePoolScope pool;
    void* s = msg(cls("NSMutableSet"), "set");
    void *a = str("a"), *b = str("b");
    CHECK(fw::cf_is_ns_set(s) && !fw::cf_is_ns_set(a) && !fw::cf_is_ns_set(nullptr));
    fw::cf_ns_set_change(s, a, fw::CfSetChange::kAdd);
    fw::cf_ns_set_change(s, b, fw::CfSetChange::kAdd);
    fw::cf_ns_set_change(s, str("a"), fw::CfSetChange::kAdd);
    CHECK(msg<uint64_t>(s, "count") == 2 && fw::cf_ns_set_objects(s).size() == 2);
    CHECK(fw::cf_ns_set_member(s, str("a")) == a && fw::cf_ns_set_member(s, str("c")) == nullptr);
    fw::cf_ns_set_change(s, str("a"), fw::CfSetChange::kRemove);
    CHECK(fw::cf_ns_set_objects(s).size() == 1 && fw::cf_ns_set_member(s, a) == nullptr);
    fw::cf_ns_set_change(s, nullptr, fw::CfSetChange::kClear);
    CHECK(msg<uint64_t>(s, "count") == 0);
}

// A program's own classes below NSMutableArray, NSString and NSDictionary that keep nothing of ours and answer the
// primitive methods (frameworks_foreign.inl), in a program without Swift.
static std::vector<void*> g_own_items;
static void test_own_containers() {
    objc::AutoreleasePoolScope pool;
    const auto pair = sym<ObjcClass* (*)(ObjcClass*, const char*, size_t)>("libobjc", "_objc_allocateClassPair");
    const auto done = sym<void (*)(ObjcClass*)>("libobjc", "_objc_registerClassPair");
    const auto add = sym<bool (*)(ObjcClass*, SEL, IMP, const char*)>("libobjc", "_class_addMethod");
    const auto own = [&](const char* name, const char* super, std::initializer_list<std::pair<const char*, IMP>> methods) {
        ObjcClass* c = pair(objc::lookup_class(super), name, 0);
        for (const auto& [sel, imp] : methods) CHECK(add(c, objc::register_selector(sel), imp, "@@:"));
        done(c);
        return c;
    };
    const auto make = [](ObjcClass* c) { return msg(static_cast<void*>(objc::alloc_object(c, c->instance_size)), "init"); };

    // One that keeps its items with us and only looks on is no such class: nothing changes for it.
    static int s_added = 0;
    static ObjcClass* s_watching = nullptr;
    s_watching = own("TestWatchingArray", "NSMutableArray", {{"addObject:", reinterpret_cast<IMP>(+[](void* self, SEL op, void* o) {
        ++s_added;
        reinterpret_cast<void (*)(void*, SEL, void*)>(objc::storage_method(self, op))(self, op, o);
    })}});
    void* watching = make(s_watching);
    msg<void>(watching, "addObject:", str("a"));
    CHECK(!objc::foreign_seen() && s_added == 1 && msg<uint64_t>(watching, "count") == 1);
    CHECK_TEXT(text(msg(watching, "componentsJoinedByString:", str(""))), "a");

    // One that answers the primitives, but with what [super ...] says: told apart by that alone it looks like a foreign one,
    // and its items are with us all the same.
    static int s_asked = 0;
    void* answering = make(own("TestAnsweringArray", "NSMutableArray", {
        {"count", reinterpret_cast<IMP>(+[](void* self, SEL op) -> uint64_t {
             ++s_asked;
             return reinterpret_cast<uint64_t (*)(void*, SEL)>(objc::storage_method(self, op))(self, op);
         })},
        {"objectAtIndex:", reinterpret_cast<IMP>(+[](void* self, SEL op, uint64_t i) -> void* {
             return reinterpret_cast<void* (*)(void*, SEL, uint64_t)>(objc::storage_method(self, op))(self, op, i);
         })}}));
    msg<void>(answering, "addObject:", str("b"));
    msg<void>(answering, "insertObject:atIndex:", str("a"), uint64_t(0));
    msg<void>(answering, "addObjectsFromArray:", watching);
    CHECK(msg<uint64_t>(answering, "count") == 3 && s_asked > 0);
    CHECK_TEXT(text(msg(answering, "lastObject")), "a");
    msg<void>(answering, "sortUsingSelector:", objc::register_selector("compare:"));
    CHECK_TEXT(text(msg(answering, "componentsJoinedByString:", str(""))), "aab");
    msg<void>(answering, "removeLastObject");
    CHECK_TEXT(text(msg(answering, "componentsJoinedByString:", str(""))), "aa");
    msg<void>(watching, "addObjectsFromArray:", answering);
    CHECK(msg<uint64_t>(watching, "count") == 3);
    msg<void>(answering, "removeAllObjects");
    CHECK(msg<uint64_t>(answering, "count") == 0 && msg(answering, "firstObject") == nullptr);

    void* array = make(own("TestOwnArray", "NSMutableArray", {
        {"count", reinterpret_cast<IMP>(+[](void*, SEL) -> uint64_t { return g_own_items.size(); })},
        {"objectAtIndex:", reinterpret_cast<IMP>(+[](void*, SEL, uint64_t i) -> void* { return g_own_items.at(i); })},
        {"insertObject:atIndex:", reinterpret_cast<IMP>(+[](void*, SEL, void* o, uint64_t i) {
             objc::retain_object(static_cast<ObjcObject*>(o));
             g_own_items.insert(g_own_items.begin() + long(i), o);
         })},
        {"removeObjectAtIndex:", reinterpret_cast<IMP>(+[](void*, SEL, uint64_t i) { g_own_items.erase(g_own_items.begin() + long(i)); })}}));
    CHECK(objc::foreign_seen() && objc::is_foreign(array) && !objc::is_foreign(watching) && !objc::is_foreign(str("a")));
    for (const char* t : {"c", "a", "b"}) msg<void>(array, "addObject:", str(t));  // it has no -addObject:
    CHECK(g_own_items.size() == 3);
    void* list = msg(cls("NSMutableArray"), "array");
    msg<void>(list, "addObjectsFromArray:", array);
    CHECK(msg<uint64_t>(list, "count") == 3 && msg<bool>(list, "isEqualToArray:", array) && msg<bool>(array, "isEqualToArray:", list));
    CHECK(msg(array, "firstObject") == g_own_items[0] && msg(array, "lastObject") == g_own_items[2]);
    msg<void>(array, "sortUsingSelector:", objc::register_selector("compare:"));
    CHECK_TEXT(text(msg(array, "componentsJoinedByString:", str("-"))), "a-b-c");
    CHECK_TEXT(text(msg(list, "componentsJoinedByString:", str("-"))), "c-a-b");
    CHECK(sym<long (*)(void*)>("CoreFoundation", "_CFArrayGetCount")(array) == 3);
    CHECK(sym<void* (*)(void*, long)>("CoreFoundation", "_CFArrayGetValueAtIndex")(array, 1) == g_own_items[1]);
    CHECK(sym<void* (*)(void*, long)>("CoreFoundation", "_CFArrayGetValueAtIndex")(array, 3) == nullptr);
    sym<void (*)(void*, void*)>("CoreFoundation", "_CFArrayAppendValue")(array, str("d"));
    CHECK(g_own_items.size() == 4);
    uint64_t state[8] = {}, seen = 0;
    void* room[2];
    while (const uint64_t n = msg<uint64_t>(array, "countByEnumeratingWithState:objects:count:", static_cast<void*>(state), room, uint64_t(2))) {
        for (uint64_t i = 0; i < n; ++i) CHECK(reinterpret_cast<void**>(state[1])[i] == g_own_items.at(seen++));
    }
    CHECK(seen == 4);
    void* copy = msg(array, "copy");
    msg<void>(array, "removeAllObjects");
    CHECK(g_own_items.empty() && msg<uint64_t>(copy, "count") == 4 && !objc::is_foreign(copy));

    void* string = make(own("TestOwnString", "NSString", {
        {"length", reinterpret_cast<IMP>(+[](void*, SEL) -> uint64_t { return 3; })},
        {"characterAtIndex:", reinterpret_cast<IMP>(+[](void*, SEL, uint64_t i) -> uint16_t { return u"aя€"[i]; })}}));
    CHECK_TEXT(text(string), "aя€");
    CHECK_TEXT(msg<const char*>(string, "UTF8String"), "aя€");
    CHECK_TEXT(text(msg(str("<"), "stringByAppendingString:", string)), "<aя€");
    CHECK(msg<bool>(string, "isEqualToString:", str("aя€")) && msg<uint64_t>(string, "hash") == msg<uint64_t>(str("aя€"), "hash"));

    void* map = make(own("TestOwnMap", "NSDictionary", {
        {"count", reinterpret_cast<IMP>(+[](void*, SEL) -> uint64_t { return 1; })},
        {"objectForKey:", reinterpret_cast<IMP>(+[](void*, SEL, void* k) -> void* { return text(k) == "key" ? str("value") : nullptr; })},
        {"keyEnumerator", reinterpret_cast<IMP>(+[](void*, SEL) -> void* {
             void* keys = msg(cls("NSMutableArray"), "array");
             msg<void>(keys, "addObject:", str("key"));
             return msg(keys, "objectEnumerator");
         })}}));
    void* entries = msg(cls("NSMutableDictionary"), "dictionary");
    msg<void>(entries, "setObject:forKey:", string, string);
    msg<void>(entries, "addEntriesFromDictionary:", map);
    CHECK(msg<uint64_t>(entries, "count") == 2 && msg(entries, "objectForKey:", str("aя€")) == string);
    CHECK_TEXT(text(msg(entries, "objectForKey:", str("key"))), "value");
    CHECK(sym<long (*)(void*)>("CoreFoundation", "_CFDictionaryGetCount")(map) == 1);
    CHECK_TEXT(text(sym<void* (*)(void*, void*)>("CoreFoundation", "_CFDictionaryGetValue")(map, str("key"))), "value");
    CHECK(msg<uint64_t>(msg(map, "allValues"), "count") == 1);
}

// ---------------------------------------------------------------------------------------------------------------------
// Security's SSL functions in the order libcurl calls them, over a made-up TLS that is connected at once. The records
// and codes are tested in tests/test_tls.
static std::string g_tls_sent, g_tls_got;
static int g_tls_open = 0;
static void test_secure_transport() {
    fw::register_host_net_shims(g_resolver);
    static const fw::HostTlsFns host{
        +[](const fw::HostTlsOptions& o, std::string&) -> uint64_t {
            CHECK_TEXT(o.host, "api.example.com");
            CHECK(o.alpn == std::vector<std::string>{"http/1.1"});
            CHECK(o.min_version == 0x0301 && o.max_version == 0x0303 && o.check_trust);
            ++g_tls_open;
            return 1;
        },
        +[](uint64_t, fw::HostTlsOp op, const uint8_t* data, size_t n, fw::HostTlsStep& r) {
            r.status = fw::HostTlsStatus::kOk;
            r.connected = true;
            if (op == fw::HostTlsOp::kReceived) r.plain.assign(data + 5, data + n);
            if (op == fw::HostTlsOp::kSend) r.to_net.assign(data, data + n);
        },
        +[](uint64_t, fw::HostTlsPeer& p) { p = {0x0303, 0xC02F, "http/1.1", {{0x30, 0x00}, {0x30, 0x01, 0x00}}}; },
        +[](uint64_t) { --g_tls_open; }};
    fw::set_host_tls(&host);

    void* ctx = sym<void* (*)(void*, int, int)>("Security", "_SSLCreateContext")(nullptr, 1, 0);
    CHECK(ctx != nullptr);
    CHECK(sym<int32_t (*)(void*, int)>("Security", "_SSLSetProtocolVersionMax")(ctx, 8) == 0);
    CHECK(sym<int32_t (*)(void*, int)>("Security", "_SSLSetProtocolVersionMin")(ctx, 4) == 0);
    void* names = msg(cls("NSArray"), "arrayWithObject:", str("http/1.1"));
    CHECK(sym<int32_t (*)(void*, void*)>("Security", "_SSLSetALPNProtocols")(ctx, names) == 0);
    CHECK(sym<int32_t (*)(void*, int, uint8_t)>("Security", "_SSLSetSessionOption")(ctx, 0, 0) == 0);
    CHECK(sym<int32_t (*)(void*, const char*, size_t)>("Security", "_SSLSetPeerDomainName")(ctx, "api.example.com", 15) == 0);
    size_t n = 0;
    CHECK(sym<int32_t (*)(void*, size_t*)>("Security", "_SSLGetNumberSupportedCiphers")(ctx, &n) == 0 && n > 4);
    std::vector<uint16_t> ciphers(n);
    CHECK(sym<int32_t (*)(void*, uint16_t*, size_t*)>("Security", "_SSLGetSupportedCiphers")(ctx, ciphers.data(), &n) == 0);
    CHECK(sym<int32_t (*)(void*, const uint16_t*, size_t)>("Security", "_SSLSetEnabledCiphers")(ctx, ciphers.data(), n) == 0);
    CHECK(sym<int32_t (*)(void*, const void*, size_t)>("Security", "_SSLSetPeerID")(ctx, "id", 2) == 0);
    using Read = int32_t (*)(const void*, void*, size_t*);
    using Write = int32_t (*)(const void*, const void*, size_t*);
    CHECK(sym<int32_t (*)(void*, Read, Write)>("Security", "_SSLSetIOFuncs")(
              ctx,
              +[](const void* c, void* data, size_t* k) -> int32_t {
                  CHECK(c == &g_tls_got);
                  const size_t have = std::min(*k, g_tls_got.size());
                  const bool all = have == *k;
                  std::memcpy(data, g_tls_got.data(), have);
                  g_tls_got.erase(0, have);
                  *k = have;
                  return all ? 0 : -9803;
              },
              +[](const void*, const void* data, size_t* k) -> int32_t {
                  g_tls_sent.append(static_cast<const char*>(data), *k);
                  return 0;
              }) == 0);
    CHECK(sym<int32_t (*)(void*, const void*)>("Security", "_SSLSetConnection")(ctx, &g_tls_got) == 0);
    auto* handshake = sym<int32_t (*)(void*)>("Security", "_SSLHandshake");
    CHECK(handshake(ctx) == 0);
    int state = -1, protocol = 0;
    uint16_t cipher = 0;
    CHECK(sym<int32_t (*)(void*, int*)>("Security", "_SSLGetSessionState")(ctx, &state) == 0 && state == 2);
    CHECK(sym<int32_t (*)(void*, int*)>("Security", "_SSLGetNegotiatedProtocolVersion")(ctx, &protocol) == 0 && protocol == 8);
    CHECK(sym<int32_t (*)(void*, uint16_t*)>("Security", "_SSLGetNegotiatedCipher")(ctx, &cipher) == 0 && cipher == 0xC02F);
    void* chosen = nullptr;
    CHECK(sym<int32_t (*)(void*, void**)>("Security", "_SSLCopyALPNProtocols")(ctx, &chosen) == 0);
    CHECK(msg<uint64_t>(chosen, "count") == 1);
    CHECK_TEXT(text(msg(chosen, "firstObject")), "http/1.1");
    msg<void>(chosen, "release");
    void* trust = nullptr;
    CHECK(sym<int32_t (*)(void*, void**)>("Security", "_SSLCopyPeerTrust")(ctx, &trust) == 0 && trust);
    CHECK(sym<long (*)(void*)>("Security", "_SecTrustGetCertificateCount")(trust) == 2);
    check_trust_result(trust, 2);
    void* cert = sym<void* (*)(void*, long)>("Security", "_SecTrustGetCertificateAtIndex")(trust, 1);
    void* der = sym<void* (*)(void*)>("Security", "_SecCertificateCopyData")(cert);
    CHECK(msg<size_t>(der, "length") == 3);
    msg<void>(der, "release");
    msg<void>(trust, "release");
    void* certs = nullptr;
    CHECK(sym<int32_t (*)(void*, void**)>("Security", "_SSLCopyPeerCertificates")(ctx, &certs) == 0);
    CHECK(msg<uint64_t>(certs, "count") == 2);
    msg<void>(certs, "release");

    CHECK(sym<int32_t (*)(void*, const void*, size_t, size_t*)>("Security", "_SSLWrite")(ctx, "GET /", 5, &n) == 0 && n == 5);
    CHECK_TEXT(g_tls_sent, "GET /");
    g_tls_got = std::string("\x17\x03\x03\x00\x06", 5) + "answer";
    char b[16] = {};
    auto* read = sym<int32_t (*)(void*, void*, size_t, size_t*)>("Security", "_SSLRead");
    CHECK(read(ctx, b, 4, &n) == 0 && n == 4);
    size_t left = 0;
    CHECK(sym<int32_t (*)(void*, size_t*)>("Security", "_SSLGetBufferedReadSize")(ctx, &left) == 0 && left == 2);
    CHECK(read(ctx, b + 4, 12, &n) == 0 && n == 2);
    CHECK_TEXT(b, "answer");
    CHECK(read(ctx, b, 4, &n) == -9803 && n == 0);
    CHECK(g_tls_open == 1);
    CHECK(sym<int32_t (*)(void*)>("Security", "_SSLClose")(ctx) == 0);
    CHECK(g_tls_open == 0);
    sym<void (*)(const void*)>("CoreFoundation", "_CFRelease")(ctx);
    // What is no SSL context: refused, not used. (1 was the answer of the stub until 0.5.77.)
    CHECK(handshake(nullptr) == -50);
    CHECK(handshake(names) == -50);
    fw::set_host_tls(nullptr);
    void* bare = sym<void* (*)(void*, int, int)>("Security", "_SSLCreateContext")(nullptr, 1, 0);
    CHECK(handshake(bare) == -50);  // no callbacks yet
    CHECK(sym<int32_t (*)(void*)>("Security", "_SSLDisposeContext")(bare) == 0);
}

// What an ARC program (objc::set_arc_program) is handed at +0: gone with its pool, there as long as it holds it, and what
// it took out of a container or put into one stays. Elsewhere every such object stays, as it always has.
static int64_t live_objects() {
    g_log.clear();
    objc::log_object_stats(1.0, 1);
    const size_t at = g_log.find(" live |");
    CHECK(at != std::string::npos);
    const size_t from = at == std::string::npos ? 0 : g_log.rfind(' ', at - 1);
    return std::strtoll(g_log.c_str() + from, nullptr, 10);
}
// One string for each key, whatever the number of rounds.
static void* str_key(const std::string& s) {
    static std::vector<std::pair<std::string, void*>> kept;
    for (const auto& [t, o] : kept) if (t == s) return o;
    return kept.emplace_back(s, str(s)).second;
}
static void test_arc_program(const std::string& dir) {
    const std::string file = dir + "/arc.json";
    const std::string json = R"({"bufs":[{"name":"vb_info","index":0,"rows":[1,2,3.5,true,null]},{"name":"cb0","index":3}],"o":{"k":"v"}})";
    if (std::FILE* f = std::fopen(file.c_str(), "wb")) {
        std::fwrite(json.data(), 1, json.size(), f);
        std::fclose(f);
    }
    void* const path = str(file);
    void* const folder = str(dir);
    void* const comma = str(",");
    void* const zero = str("0");
    const auto retain = [](void* o) { return msg(o, "retain"); };
    const auto release = [](void* o) { msg<void>(o, "release"); };
    // One round of what nxnative does with a shader's description, its text and a frame's data.
    const auto round = [&] {
        void* const pool = objc::autorelease_pool_push();
        void* const d = msg(cls("NSData"), "dataWithContentsOfFile:", path);
        void* const j = msg(cls("NSJSONSerialization"), "JSONObjectWithData:options:error:", d, uint64_t{0}, nullptr);
        void* const bufs = msg(j, "objectForKey:", str_key("bufs"));
        CHECK(msg<uint64_t>(bufs, "count") == 2);
        CHECK_TEXT(text(msg(msg(bufs, "objectAtIndex:", uint64_t{1}), "objectForKey:", str_key("name"))), "cb0");
        void* const out = msg(cls("NSJSONSerialization"), "dataWithJSONObject:options:error:", j, uint64_t{0}, nullptr);
        CHECK(msg<uint64_t>(out, "length") > 40);
        void* const t = msg(cls("NSString"), "stringWithContentsOfFile:encoding:error:", path, uint64_t{4}, nullptr);
        void* const parts = msg(t, "componentsSeparatedByString:", comma);
        CHECK(msg<uint64_t>(parts, "count") > 5);
        void* const changed = msg(t, "stringByReplacingOccurrencesOfString:withString:", zero, comma);
        CHECK(msg<uint64_t>(changed, "length") == json.size());
        CHECK_TEXT(text(msg(msg(path, "stringByDeletingLastPathComponent"), "stringByAppendingPathComponent:", msg(path, "lastPathComponent"))), file);
        msg(msg(msg(t, "substringToIndex:", uint64_t{9}), "substringFromIndex:", uint64_t{2}), "lowercaseString");
        msg(parts, "componentsJoinedByString:", comma);
        void* const room = msg(cls("NSMutableData"), "dataWithLength:", uint64_t{4096});
        CHECK(msg(room, "mutableBytes") != nullptr);
        msg(cls("NSMutableData"), "dataWithCapacity:", uint64_t{64});
        msg(cls("NSData"), "data");
        msg(cls("NSData"), "dataWithData:", room);
        msg(cls("NSData"), "dataWithBytes:length:", json.data(), uint64_t{16});
        void* const table = msg(cls("NSHashTable"), "hashTableWithOptions:", uint64_t{0});
        msg<void>(table, "addObject:", room);
        CHECK(msg<uint64_t>(table, "count") == 1);
        msg(cls("NSMapTable"), "weakToStrongObjectsMapTable");
        // A weak table walked and asked for its members gives each a reference of the pool's.
        void* const weak = msg(cls("NSHashTable"), "weakObjectsHashTable");
        msg<void>(weak, "addObject:", room);
        for (int i = 0; i < 3; ++i) CHECK(msg(weak, "member:", room) == room);
        // Keys made again for the asking, in a list and in a block.
        void* const dict = msg(msg(cls("NSMutableDictionary"), "alloc"), "init");
        msg<void>(dict, "setObject:forKey:", room, msg(path, "lastPathComponent"));
        msg<void>(dict, "setObject:forKey:", room, msg(cls("NSData"), "dataWithBytes:length:", json.data(), uint64_t{7}));
        void* const keys = msg(dict, "allKeys");
        CHECK(msg<uint64_t>(keys, "count") == 2);
        for (uint64_t i = 0; i < 2; ++i) CHECK(msg(dict, "objectForKey:", msg(keys, "objectAtIndex:", i)) == room);
        static int s_seen;
        s_seen = 0;
        Block each;
        each.invoke = reinterpret_cast<void*>(+[](Block*, void* k, void* v, bool*) { s_seen += k && msg<uint64_t>(v, "length") == 4096; });
        msg<void>(dict, "enumerateKeysAndObjectsUsingBlock:", &each);
        CHECK(s_seen == 2);
        CHECK(msg<uint64_t>(msg(msg(cls("NSFileManager"), "defaultManager"), "contentsOfDirectoryAtPath:error:", folder, nullptr), "count") > 3);
        release(dict);
        objc::autorelease_pool_pop(pool);
    };
    round();  // names, tables and constants made at the first use
    round();
    const int64_t before = live_objects();
    for (int i = 0; i < 50; ++i) round();
    const int64_t elsewhere = live_objects() - before;
    CHECK(elsewhere > 50 * 20);

    objc::set_arc_program(true);
    objc::set_fresh_objects_freed(false);  // the switch in the launcher: as it was up to 0.5.82
    round();
    const int64_t off = live_objects();
    for (int i = 0; i < 50; ++i) round();
    CHECK(live_objects() - off > 50 * 20);
    CHECK(g_log.find("MACHLATOR_FACTORY_OBJECTS=0") != std::string::npos);
    objc::set_fresh_objects_freed(true);
    round();
    str_key("rows");
    const int64_t arc = live_objects();
    for (int i = 0; i < 500; ++i) round();
    const int64_t left = live_objects() - arc;
    CHECK(left == 0);
    std::printf("an ARC program: %lld objects left after 500 rounds, %lld after 50 elsewhere\n", static_cast<long long>(left),
                static_cast<long long>(elsewhere));

    // A thread that never opens a pool: its objects go when it ends, but not what it handed on with a reference.
    void* handed = nullptr;
    std::thread([&] {
        for (int i = 0; i < 20; ++i) round();
        for (int i = 0; i < 20; ++i) {
            void* const j = msg(cls("NSJSONSerialization"), "JSONObjectWithData:options:error:",
                                msg(cls("NSData"), "dataWithContentsOfFile:", path), uint64_t{0}, nullptr);
            CHECK(msg<uint64_t>(msg(j, "objectForKey:", str_key("bufs")), "count") == 2);
            if (i == 7) handed = retain(msg(j, "objectForKey:", str_key("bufs")));
        }
        CHECK(live_objects() > arc);
    }).join();
    CHECK_TEXT(text(msg(msg(handed, "objectAtIndex:", uint64_t{0}), "objectForKey:", str_key("name"))), "vb_info");
    release(handed);
    CHECK(live_objects() == arc);
    // What the program holds outlives the pool: the tree itself, a part of it, a member of a dictionary, a set, an array.
    void* const pool = objc::autorelease_pool_push();
    void* const tree = retain(msg(cls("NSJSONSerialization"), "JSONObjectWithData:options:error:",
                                  msg(cls("NSData"), "dataWithContentsOfFile:", path), uint64_t{0}, nullptr));
    void* const other = msg(cls("NSJSONSerialization"), "JSONObjectWithData:options:error:",
                            msg(cls("NSData"), "dataWithContentsOfFile:", path), uint64_t{0}, nullptr);
    void* const part = retain(msg(msg(other, "objectForKey:", str_key("bufs")), "objectAtIndex:", uint64_t{0}));
    void* const dict = msg(msg(cls("NSMutableDictionary"), "alloc"), "init");
    void* const list = msg(msg(cls("NSMutableArray"), "alloc"), "init");
    void* const set = msg(msg(cls("NSMutableSet"), "alloc"), "init");
    void* const key = msg(cls("NSData"), "dataWithBytes:length:", "\x00\x01key", uint64_t{5});
    msg<void>(dict, "setObject:forKey:", msg(path, "lastPathComponent"), key);
    msg<void>(dict, "setObject:forKey:", msg(cls("NSMutableData"), "dataWithLength:", uint64_t{3}), msg(path, "stringByAppendingString:", comma));
    msg<void>(list, "addObject:", msg(cls("NSString"), "stringWithContentsOfFile:encoding:error:", path, uint64_t{4}, nullptr));
    msg<void>(set, "addObject:", key);
    objc::autorelease_pool_pop(pool);
    {
        objc::AutoreleasePoolScope scope;
        CHECK(msg<uint64_t>(msg(tree, "objectForKey:", str_key("bufs")), "count") == 2);
        CHECK_TEXT(text(msg(part, "objectForKey:", str_key("name"))), "vb_info");
        CHECK(msg<uint64_t>(msg(part, "objectForKey:", str_key("rows")), "count") == 5);
        void* const again = msg(cls("NSData"), "dataWithBytes:length:", "\x00\x01key", uint64_t{5});
        CHECK_TEXT(text(msg(dict, "objectForKey:", again)), "arc.json");
        CHECK(msg<uint64_t>(msg(dict, "objectForKey:", msg(path, "stringByAppendingString:", comma)), "length") == 3);
        CHECK(msg<uint64_t>(msg(dict, "allKeys"), "count") == 2);
        CHECK(msg<uint64_t>(msg(list, "objectAtIndex:", uint64_t{0}), "length") == json.size());
        CHECK(msg<bool>(set, "containsObject:", again));
    }
    for (void* o : {tree, part, dict, list, set}) release(o);
    CHECK(live_objects() == arc);
    objc::set_arc_program(false);
    release(path), release(folder), release(comma), release(zero);
}

// A rumble steered while it plays, the way nxnative does it under ARC: the program holds the list and drops its parameters
// once they are in it. Nothing of a list may stay behind once the player has read it.
static void test_steered_rumble() {
    fw::register_core_haptics(g_resolver);
    static bool s_sent;
    fw::set_haptics_sink(+[](int, int, int) { s_sent = true; });
    const auto retain = [](void* o) { return msg(o, "retain"); };
    const auto release = [](void* o) { msg<void>(o, "release"); };
    void* const intensity = str("CHHapticDynamicParameterIDHapticIntensityControl");
    void* const sharpness = str("CHHapticDynamicParameterIDHapticSharpnessControl");
    void* const strength = str("CHHapticEventParameterIDHapticIntensity");
    void* const lasting = str("CHHapticEventTypeHapticContinuous");
    void* const left = str("GCHapticsLocalityLeftHandle");
    objc::set_arc_program(true);
    const auto dynamic = [&](void* id, float v) {
        return msg(msg(cls("CHHapticDynamicParameter"), "alloc"), "initWithParameterID:value:relativeTime:", id, v, 0.0);
    };
    // @[a, b] of two new objects: the list is held, the program's references to the two are given back.
    const auto literal = [&](std::vector<void*> made) {
        void* const list = retain(msg(cls("NSArray"), "arrayWithObjects:count:", static_cast<void* const*>(made.data()), uint64_t{made.size()}));
        for (void* o : made) release(o);
        return list;
    };
    void* const gc = msg(cls("GCDeviceHaptics"), "new");
    const auto round = [&](int sends) {
        void* const pool = objc::autorelease_pool_push();
        void* error = nullptr;
        void* const engine = msg(gc, "createEngineWithLocality:", left);
        CHECK(msg<bool>(engine, "startAndReturnError:", &error));
        void* const eps = literal({msg(msg(cls("CHHapticEventParameter"), "alloc"), "initWithParameterID:value:", strength, 1.0f)});
        void* const event = msg(msg(cls("CHHapticEvent"), "alloc"), "initWithEventType:parameters:relativeTime:duration:", lasting, eps, 0.0, 100.0);
        void* const events = literal({event});
        void* const first = literal({dynamic(intensity, 0.5f), dynamic(sharpness, 0.0f)});
        void* const pattern = msg(msg(cls("CHHapticPattern"), "alloc"), "initWithEvents:parameters:error:", events, first, &error);
        CHECK(pattern != nullptr);
        for (void* o : {eps, events, first}) release(o);
        void* const player = msg(engine, "createAdvancedPlayerWithPattern:error:", pattern, &error);
        release(pattern);
        CHECK(player != nullptr && msg<bool>(player, "startAtTime:error:", 0.0, &error));
        for (int i = 0; i < sends; ++i) {
            void* const list = literal({dynamic(intensity, 0.25f), dynamic(sharpness, 0.1f)});
            CHECK(msg<bool>(player, "sendParameters:atTime:error:", list, 0.0, &error));
            // Still the program's: a second player may be given the same list.
            CHECK(msg<uint64_t>(list, "count") == 2);
            CHECK(msg<float>(msg(list, "objectAtIndex:", uint64_t{0}), "value") == 0.25f);
            CHECK(msg<bool>(player, "sendParameters:atTime:error:", list, 0.0, &error));
            release(list);
        }
        msg<bool>(player, "stopAtTime:error:", 0.0, &error);
        objc::autorelease_pool_pop(pool);
    };
    round(1);
    round(1);
    const int64_t few = live_objects();
    round(1);
    const int64_t each = live_objects() - few;  // what a player and its engine leave, whatever is sent to them
    round(1000);
    const int64_t left_over = live_objects() - few - 2 * each;
    CHECK(left_over == 0);
    std::printf("a steered rumble: %lld objects left after 1000 lists\n", static_cast<long long>(left_over));
    objc::set_arc_program(false);
    fw::set_haptics_sink(nullptr);
}

// -[NSData initWithBytesNoCopy:length:freeWhenDone:]: how Factorio's picture loader starts.
static void test_nsdata_no_copy() {
    uint8_t bytes[] = {0x89, 'P', 'N', 'G', 1, 2, 3};
    void* d = msg(msg(cls("NSData"), "alloc"), "initWithBytesNoCopy:length:freeWhenDone:", bytes, size_t{sizeof(bytes)}, false);
    CHECK(d != nullptr);
    if (d) {
        CHECK(msg<uint64_t>(d, "length") == sizeof(bytes));
        const void* b = msg<const void*>(d, "bytes");
        CHECK(b != nullptr && std::memcmp(b, bytes, sizeof(bytes)) == 0);
    }
    void* d2 = msg(msg(cls("NSData"), "alloc"), "initWithBytesNoCopy:length:", bytes, size_t{sizeof(bytes)});
    CHECK(d2 != nullptr && msg<uint64_t>(d2, "length") == sizeof(bytes));
    void* empty = msg(msg(cls("NSData"), "alloc"), "initWithBytesNoCopy:length:freeWhenDone:", nullptr, size_t{0}, false);
    CHECK(empty != nullptr && msg<uint64_t>(empty, "length") == 0);
}

// +[NSBitmapImageRep imageRepWithData:] and -bitmapData. This program is linked without a loader, so the system's decoders
// (image_decode.cpp) are not there: the pixels are zeros in the size the rep told before, and the rep tells the same after.
static void test_bitmap_data() {
    // 2x2 RGBA: red, green (50% alpha) / blue, white (transparent).
    static const uint8_t kPng[] = {
        0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00,
        0x02, 0x00, 0x00, 0x00, 0x02, 0x08, 0x06, 0x00, 0x00, 0x00, 0x72, 0xb6, 0x0d, 0x24, 0x00, 0x00, 0x00, 0x15, 0x49,
        0x44, 0x41, 0x54, 0x78, 0x9c, 0x63, 0xf8, 0xcf, 0xc0, 0xf0, 0x1f, 0x08, 0x1b, 0x18, 0x80, 0x34, 0x08, 0x30, 0x00,
        0x00, 0x43, 0xd3, 0x08, 0x79, 0xc9, 0x15, 0x1c, 0x0f, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42,
        0x60, 0x82};
    objc::AutoreleasePoolScope pool;
    void* d = msg(cls("NSData"), "dataWithBytes:length:", kPng, size_t{sizeof(kPng)});
    void* rep = msg(cls("NSBitmapImageRep"), "imageRepWithData:", d);
    CHECK(rep != nullptr);
    if (!rep) return;
    const auto layout_told = [&] {
        CHECK(msg<int64_t>(rep, "pixelsWide") == 2 && msg<int64_t>(rep, "pixelsHigh") == 2);
        CHECK(msg<int64_t>(rep, "samplesPerPixel") == 4 && msg<int64_t>(rep, "bitsPerSample") == 8);
        CHECK(msg<int64_t>(rep, "bitsPerPixel") == 32 && msg<int64_t>(rep, "bytesPerRow") == 8);
    };
    layout_told();
    const uint8_t* px = static_cast<const uint8_t*>(msg<void*>(rep, "bitmapData"));
    static const uint8_t kDecoded[16] = {255, 0, 0, 255, 0, 255, 0, 128, 0, 0, 255, 255, 255, 255, 255, 0}, kNone[16] = {};
    CHECK(px && std::memcmp(px, fw::img::can_decode_png() ? kDecoded : kNone, 16) == 0);
    layout_told();
    CHECK(msg<void*>(rep, "bitmapData") == px);
    CHECK(msg(rep, "bitmapImageRepByRetaggingWithColorSpace:", nullptr) == rep);
}

// A rep goes with the pool it was made in, unless somebody holds it: an NSImage does.
static void test_bitmap_pool() {
    // PNG signature and IHDR of a 2x2 RGBA image: enough for +imageRepWithData: to make a rep.
    static const uint8_t kHeader[] = {
        0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x48, 0x44, 0x52, 0x00,
        0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x02, 0x08, 0x06, 0x00, 0x00, 0x00, 0x72, 0xb6, 0x0d, 0x24};
    void* d = msg(cls("NSData"), "dataWithBytes:length:", kHeader, size_t{sizeof(kHeader)});
    const int64_t before = live_objects();
    {
        objc::AutoreleasePoolScope pool;
        void* rep = msg(cls("NSBitmapImageRep"), "imageRepWithData:", d);
        CHECK(rep != nullptr);
        if (rep) CHECK(msg<int64_t>(rep, "pixelsWide") == 2 && msg<int64_t>(rep, "pixelsHigh") == 2);
    }
    CHECK(live_objects() == before);  // the rep went with the pool
    void* image = nullptr;
    void* held = nullptr;
    {
        objc::AutoreleasePoolScope pool;
        image = msg(msg(cls("NSImage"), "alloc"), "initWithData:", d);
        held = msg(msg(image, "representations"), "objectAtIndex:", uint64_t{0});
    }
    CHECK(held && msg<int64_t>(held, "pixelsWide") == 2);
    msg<void>(image, "release");
}

// NSFileHandle as Swift and newer programs use it: the methods with an error.
static void test_file_handles(const std::string& dir) {
    const std::string path = dir + "/handle.bin";
    std::string want;
    for (int i = 0; i < 200000; ++i) want += static_cast<char>(i * 7 + i / 256);
    FILE* f = std::fopen(path.c_str(), "wb");
    std::fwrite(want.data(), 1, want.size(), f);
    std::fclose(f);
    const auto bytes = [](void* d) { return std::string(msg<const char*>(d, "bytes") ? msg<const char*>(d, "bytes") : "", msg<size_t>(d, "length")); };
    void* error = reinterpret_cast<void*>(1);
    void* url = msg(cls("NSURL"), "fileURLWithPath:", str(path));
    void* h = msg(cls("NSFileHandle"), "fileHandleForReadingFromURL:error:", url, &error);
    CHECK(h && !error);
    uint64_t at = 0;
    error = reinterpret_cast<void*>(1);
    CHECK(msg<bool>(h, "seekToEndReturningOffset:error:", &at, &error) && at == want.size() && !error);
    CHECK(msg<bool>(h, "seekToEndReturningOffset:error:", static_cast<uint64_t*>(nullptr), static_cast<void**>(nullptr)));
    void* rest = msg(h, "readDataUpToLength:error:", uint64_t{16}, &error);
    CHECK(rest && msg<size_t>(rest, "length") == 0 && !error);  // the end is not an error
    CHECK(msg<bool>(h, "seekToOffset:error:", uint64_t{100}, &error) && !error);
    CHECK(bytes(msg(h, "readDataUpToLength:error:", uint64_t{33}, &error)) == want.substr(100, 33));
    CHECK(msg<bool>(h, "getOffset:error:", &at, &error) && at == 133);
    CHECK(bytes(msg(h, "readDataUpToLength:error:", uint64_t{150000}, &error)) == want.substr(133, 150000));
    CHECK(bytes(msg(h, "readDataToEndOfFileAndReturnError:", &error)) == want.substr(150133));
    msg<void>(h, "seekToFileOffset:", uint64_t{199990});
    CHECK(bytes(msg(h, "readDataOfLength:", uint64_t{1000})) == want.substr(199990));
    CHECK(!msg<bool>(h, "writeData:error:", data_of("x"), &error) && error && msg<int64_t>(error, "code") != 0);
    CHECK(text(msg(error, "localizedDescription")).find("couldn\u2019t be saved") != std::string::npos);
    CHECK(msg<bool>(h, "closeAndReturnError:", &error) && !error);
    CHECK(!msg(h, "readDataUpToLength:error:", uint64_t{4}, &error) && error);
    CHECK(!msg<bool>(h, "seekToOffset:error:", uint64_t{0}, &error) && error);

    h = msg(cls("NSFileHandle"), "fileHandleForUpdatingURL:error:", url, &error);
    CHECK(h && msg<bool>(h, "truncateAtOffset:error:", uint64_t{4}, &error) && msg<bool>(h, "writeData:error:", data_of("tail"), &error));
    CHECK(msg<bool>(h, "synchronizeAndReturnError:", &error) && !error);
    CHECK(file_text(path) == want.substr(0, 4) + "tail");
    msg<void>(h, "truncateFileAtOffset:", uint64_t{2});
    CHECK(file_text(path) == want.substr(0, 2));
    error = nullptr;
    CHECK(!msg(cls("NSFileHandle"), "fileHandleForReadingFromURL:error:", msg(cls("NSURL"), "fileURLWithPath:", str(dir + "/none")), &error) && error);
    ::unlink(path.c_str());

    void* locale = msg(msg(cls("NSLocale"), "alloc"), "initWithLocaleIdentifier:", str("zh-Hant_TW"));
    CHECK(locale && msg<bool>(msg(locale, "scriptCode"), "isEqualToString:", str("Hant")));
}

// What a game reads from a file inside a pool goes with the pool, and the file is closed, as on a Mac (Sniper Elite 4 read 2 GB
// of files this way, and all of it stayed). What it holds itself stays.
static int open_files() {
    int n = 0;
    if (DIR* d = ::opendir("/proc/self/fd")) {
        while (::readdir(d)) ++n;
        ::closedir(d);
    }
    return n;
}
static void test_data_goes_with_its_pool(const std::string& dir) {
    const std::string path = dir + "/pieces.bin";
    std::string want;
    for (int i = 0; i < 65536; ++i) want += static_cast<char>(i * 5 + i / 256);
    FILE* f = std::fopen(path.c_str(), "wb");
    std::fwrite(want.data(), 1, want.size(), f);
    std::fclose(f);
    void* const name = str(path);
    void* const words = str("caf\u00e9");
    const auto round = [&](int way) {
        objc::AutoreleasePoolScope pool;
        char copy[4096] = {};
        void* const h = msg(cls("NSFileHandle"), way % 2 ? "fileHandleForReadingAtPath:" : "fileHandleForUpdatingAtPath:", name);
        void** const no_error = nullptr;
        CHECK(h && msg<bool>(h, "seekToOffset:error:", uint64_t{4096}, no_error));
        void* d = nullptr;
        switch (way) {
            case 0: d = msg(h, "readDataUpToLength:error:", uint64_t{4096}, no_error); break;
            case 1: d = msg(h, "readDataOfLength:", uint64_t{4096}); break;
            case 2: d = msg(h, "readDataToEndOfFile"); break;
            case 3: d = msg(h, "readDataToEndOfFileAndReturnError:", no_error); break;
            case 4: d = msg(h, "availableData"); break;
            // Made by the game and given to the pool by it.
            case 5: d = msg(msg(msg(cls("NSData"), "alloc"), "initWithBytes:length:", want.data() + 4096, uint64_t{4096}), "autorelease"); break;
            case 6: d = msg(msg(cls("NSData"), "dataWithContentsOfFile:", name), "subdataWithRange:", uint64_t{4096}, uint64_t{4096}); break;
            default: d = msg(msg(msg(cls("NSMutableData"), "alloc"), "initWithBytes:length:", want.data() + 4096, uint64_t{4096}), "autorelease"); break;
        }
        CHECK(d && msg<size_t>(d, "length") >= 4096);
        switch (way % 4) {
            case 0: msg<void>(d, "getBytes:length:", copy, uint64_t{4096}); break;
            case 1: std::memcpy(copy, msg<const void*>(d, "bytes"), 4096); break;
            case 2: msg<void>(d, "getBytes:range:", copy, uint64_t{0}, uint64_t{4096}); break;
            default:
                std::memcpy(copy, sym<const void* (*)(void*)>("CoreFoundation", "_CFDataGetBytePtr")(d), 4096);
                if (way == 7) CHECK(msg<const void*>(d, "mutableBytes") == msg<const void*>(d, "bytes"));
        }
        CHECK(std::memcmp(copy, want.data() + 4096, 4096) == 0);
        // The bytes of a text, and a C string that needs a place of its own.
        CHECK(std::memcmp(msg<const void*>(msg(words, "dataUsingEncoding:", uint64_t{4}), "bytes"), "caf\xc3\xa9", 5) == 0);
        const auto* wide = msg<const uint16_t*>(words, "cStringUsingEncoding:", uint64_t{10});
        CHECK(wide && wide[0] == 'c' && wide[3] == 0xe9 && wide[4] == 0);
        // A read that fails leaves nothing.
        msg<void>(h, "closeFile");
        if (way % 2 == 0) CHECK(!msg(h, "readDataUpToLength:error:", uint64_t{4}, no_error));
    };
    for (int way = 0; way < 8; ++way) round(way);
    for (int way = 0; way < 8; ++way) {
        const int64_t before = live_objects();
        for (int i = 0; i < 20; ++i) round(way);
        const int64_t left = live_objects() - before;
        if (left != 0) std::printf("way %d: %lld objects left after 20 rounds\n", way, static_cast<long long>(left));
        CHECK(left == 0);
    }
    // A handle nobody closed.
    const int files = open_files();
    void* held = nullptr;
    void* kept = nullptr;
    void* const list = msg(msg(cls("NSMutableArray"), "alloc"), "init");
    void* const table = msg(msg(cls("NSMutableDictionary"), "alloc"), "init");
    {
        objc::AutoreleasePoolScope pool;
        for (int i = 0; i < 10; ++i) CHECK(msg(cls("NSFileHandle"), "fileHandleForReadingAtPath:", name));
        void* const h = msg(cls("NSFileHandle"), "fileHandleForReadingAtPath:", name);
        kept = msg(h, "retain");
        CHECK(open_files() == files + 11);
        const auto read = [&] {
            void* const d = msg(h, "readDataOfLength:", uint64_t{16});
            CHECK(msg<const void*>(d, "bytes") != nullptr);
            return d;
        };
        held = msg(read(), "retain");
        msg<void>(list, "addObject:", read());
        msg<void>(table, "setObject:forKey:", read(), words);
    }
    CHECK(open_files() == files + 1);
    CHECK(std::memcmp(msg<const void*>(held, "bytes"), want.data(), 16) == 0);
    CHECK(std::memcmp(msg<const void*>(msg(list, "objectAtIndex:", uint64_t{0}), "bytes"), want.data() + 16, 16) == 0);
    CHECK(std::memcmp(msg<const void*>(msg(table, "objectForKey:", words), "bytes"), want.data() + 32, 16) == 0);
    {
        objc::AutoreleasePoolScope pool;
        CHECK(std::memcmp(msg<const void*>(msg(kept, "readDataOfLength:", uint64_t{16}), "bytes"), want.data() + 48, 16) == 0);
    }
    for (void* o : {held, kept, list, table, name, words}) msg<void>(o, "release");
    CHECK(open_files() == files);
    ::unlink(path.c_str());
}

// A game's own audio unit behind a mixer, player nodes that are fed by their completion handlers: how the Asura engine plays.
struct UnitDescription {
    uint32_t type, sub_type, manufacturer, flags, mask;
};
using UnitCallback = void (*)(float** channels, uint32_t frames, uint32_t count);
static struct {
    std::atomic<int> renders{0}, handled{0};
    std::atomic<bool> feed{true};
    void *unit = nullptr, *busses_in = nullptr, *busses_out = nullptr;
    UnitCallback callback = nullptr;
    int allocated = 0;
} g_unit;
static int32_t unit_render(void*, uint32_t* flags, const machlator::audio::AudioTimeStamp* ts, uint32_t frames, int64_t bus,
                           machlator::audio::AudioBufferList* out, const void*, void* pull) {
    using Pull = int32_t (*)(void*, uint32_t*, const machlator::audio::AudioTimeStamp*, uint32_t, int64_t, machlator::audio::AudioBufferList*);
    if (bus != 0) return -1;
    const int32_t rc = reinterpret_cast<Pull>(static_cast<Block*>(pull)->invoke)(pull, flags, ts, frames, 0, out);
    if (rc) return rc;
    float* channels[8];
    for (uint32_t i = 0; i < out->mNumberBuffers; ++i) channels[i] = static_cast<float*>(out->mBuffers[i].mData);
    if (g_unit.callback) g_unit.callback(channels, frames, out->mNumberBuffers);
    ++g_unit.renders;
    return 0;
}
static Block g_unit_block{nullptr, 0, 0, reinterpret_cast<void*>(&unit_render), nullptr};

static void test_sound_nodes() {
    namespace audio = machlator::audio;
    objc::AutoreleasePoolScope pool;
    const auto format = [](uint64_t kind, double rate, uint32_t channels, bool interleaved) {
        return msg(msg(cls("AVAudioFormat"), "alloc"), "initWithCommonFormat:sampleRate:channels:interleaved:", kind, rate, channels, interleaved);
    };
    // Buffers: the two lists of one buffer, the channels' addresses.
    void* planar = msg(msg(cls("AVAudioPCMBuffer"), "alloc"), "initWithPCMFormat:frameCapacity:", format(1, 48000, 2, false), 1024u);
    CHECK(planar && msg<uint32_t>(planar, "frameCapacity") == 1024 && msg<uint32_t>(planar, "frameLength") == 0);
    auto** lr = msg<float**>(planar, "floatChannelData");
    CHECK(lr && lr[0] != lr[1] && !msg(planar, "int16ChannelData") && msg<uint64_t>(planar, "stride") == 1);
    msg<void>(planar, "setFrameLength:", 100u);
    const auto* now = msg<const audio::AudioBufferList*>(planar, "audioBufferList");
    const auto* all = msg<const audio::AudioBufferList*>(planar, "mutableAudioBufferList");
    CHECK(now->mNumberBuffers == 2 && now->mBuffers[1].mDataByteSize == 400 && now->mBuffers[1].mData == lr[1]);
    CHECK(all->mBuffers[0].mDataByteSize == 4096 && all->mBuffers[0].mData == lr[0]);
    msg<void>(planar, "setFrameLength:", 5000u);
    CHECK(msg<uint32_t>(planar, "frameLength") == 1024);

    // 16-bit samples side by side into planes of floats, at once and through a block.
    void* side = msg(msg(cls("AVAudioPCMBuffer"), "alloc"), "initWithPCMFormat:frameCapacity:", format(3, 48000, 2, true), 1024u);
    auto** s = msg<int16_t**>(side, "int16ChannelData");
    CHECK(s && s[1] == s[0] + 1 && msg<uint64_t>(side, "stride") == 2 && msg<const audio::AudioBufferList*>(side, "audioBufferList")->mNumberBuffers == 1);
    for (int i = 0; i < 1024; ++i) {
        s[0][2 * i] = static_cast<int16_t>(16 * i);
        s[0][2 * i + 1] = static_cast<int16_t>(-16384);
    }
    msg<void>(side, "setFrameLength:", 1024u);
    void* conv = msg(msg(cls("AVAudioConverter"), "alloc"), "initFromFormat:toFormat:", msg(side, "format"), msg(planar, "format"));
    void* error = reinterpret_cast<void*>(1);
    CHECK(conv && msg<bool>(conv, "convertToBuffer:fromBuffer:error:", planar, side, &error) && !error);
    CHECK(msg<uint32_t>(planar, "frameLength") == 1024 && lr[0][512] == 0.25f && lr[1][1023] == -0.5f);
    void* small = msg(msg(cls("AVAudioPCMBuffer"), "alloc"), "initWithPCMFormat:frameCapacity:", msg(planar, "format"), 10u);
    CHECK(!msg<bool>(conv, "convertToBuffer:fromBuffer:error:", small, side, &error) && error);
    static void* s_side;
    static int s_asked;
    s_side = side;
    s_asked = 0;
    static Block input{nullptr, 0, 0, reinterpret_cast<void*>(+[](void*, uint32_t, int64_t* status) -> void* {
                           *status = s_asked++ ? 2 : 0;
                           return *status ? nullptr : s_side;
                       }), nullptr};
    msg<void>(conv, "reset");
    std::memset(lr[0], 0, 4096);
    CHECK(msg<int64_t>(conv, "convertToBuffer:error:withInputFromBlock:", planar, &error, &input) == 0);
    CHECK(msg<uint32_t>(planar, "frameLength") == 1024 && lr[0][512] == 0.25f);

    // The unit: a subclass that brings its busses and its render block.
    auto* own = objc::register_class("TestAudioUnit", static_cast<ObjcClass*>(cls("AUAudioUnit")));
    objc::register_method(own, "allocateRenderResourcesAndReturnError:", reinterpret_cast<IMP>(+[](void*, SEL, void**) -> bool { return ++g_unit.allocated; }));
    objc::register_method(own, "internalRenderBlock", reinterpret_cast<IMP>(+[](void*, SEL) -> void* { return &g_unit_block; }));
    objc::register_method(own, "inputBusses", reinterpret_cast<IMP>(+[](void*, SEL) { return g_unit.busses_in; }));
    objc::register_method(own, "outputBusses", reinterpret_cast<IMP>(+[](void*, SEL) { return g_unit.busses_out; }));
    const UnitDescription d{0x61756678, 0x706d6678, 0x52626c6e, 2, 0};
    msg<void>(cls("AUAudioUnit"), "registerSubclass:asComponentDescription:name:version:", static_cast<void*>(own), d, str("Mastering"), 1u);
    void* effect = msg(msg(cls("AVAudioUnitEffect"), "alloc"), "initWithAudioComponentDescription:", d);
    g_unit.unit = msg(effect, "AUAudioUnit");
    CHECK(g_unit.unit && msg<bool>(g_unit.unit, "isKindOfClass:", static_cast<void*>(own)));
    void* layout = msg(cls("AVAudioChannelLayout"), "layoutWithLayoutTag:", 0x790006u);
    void* six = msg(msg(cls("AVAudioFormat"), "alloc"), "initWithCommonFormat:sampleRate:interleaved:channelLayout:", uint64_t{1}, 48000.0, false, layout);
    CHECK(msg<uint32_t>(six, "channelCount") == 6);
    for (void** at : {&g_unit.busses_in, &g_unit.busses_out}) {
        void* bus = msg(msg(cls("AUAudioUnitBus"), "alloc"), "initWithFormat:error:", msg(planar, "format"), &error);
        void* list = msg(cls("NSArray"), "arrayWithObject:", bus);
        *at = msg(msg(cls("AUAudioUnitBusArray"), "alloc"), "initWithAudioUnit:busType:busses:", g_unit.unit, int64_t{1}, list);
        CHECK(msg<uint64_t>(*at, "count") == 1 && msg(*at, "objectAtIndexedSubscript:", uint64_t{0}) == bus);
    }
    g_unit.callback = +[](float** channels, uint32_t frames, uint32_t count) {
        for (uint32_t c = 0; c < count; ++c) {
            for (uint32_t i = 0; i < frames; ++i) channels[c][i] *= 0.5f;
        }
    };

    void* engine = msg(msg(cls("AVAudioEngine"), "alloc"), "init");
    void* mixer = msg(msg(cls("AVAudioMixerNode"), "alloc"), "init");
    void* player = msg(msg(cls("AVAudioPlayerNode"), "alloc"), "init");
    for (void* n : {effect, mixer, player}) msg<void>(engine, "attachNode:", n);
    CHECK(msg(player, "engine") == engine);
    msg<void>(engine, "connect:to:format:", effect, msg(engine, "outputNode"), six);
    msg<void>(engine, "connect:to:format:", mixer, effect, six);
    msg<void>(engine, "connect:to:format:", player, mixer, msg(planar, "format"));
    CHECK(msg(msg(g_unit.busses_in, "objectAtIndexedSubscript:", uint64_t{0}), "format") == six);
    CHECK(msg(player, "outputFormatForBus:", uint64_t{0}) == msg(planar, "format"));
    error = reinterpret_cast<void*>(1);
    CHECK(msg<bool>(engine, "startAndReturnError:", &error) && !error && g_unit.allocated == 1 && msg<bool>(engine, "isRunning"));
    for (int i = 0; i < 1024; ++i) lr[0][i] = 0.5f, lr[1][i] = 0.25f;

    static void *s_player, *s_buffer;
    s_player = player;
    s_buffer = planar;
    static Block again{nullptr, 0, 0, reinterpret_cast<void*>(+[](void* self, int64_t type) {
                           if (type != 1) return;
                           // Counted last: whoever sees the count knows the next buffer is in.
                           if (g_unit.feed) msg<void>(s_player, "scheduleBuffer:completionCallbackType:completionHandler:", s_buffer, int64_t{1}, self);
                           ++g_unit.handled;
                       }), nullptr};
    for (int i = 0; i < 2; ++i) msg<void>(player, "scheduleBuffer:completionCallbackType:completionHandler:", planar, int64_t{1}, &again);
    CHECK(!msg<bool>(player, "isPlaying"));
    msg<void>(player, "play");
    CHECK(msg<bool>(player, "isPlaying"));
    auto& graph = audio::node_graph();
    std::vector<float> out(2 * 480);
    int wrong = 0;
    for (int i = 0; i < 40; ++i) {
        std::fill(out.begin(), out.end(), 0.0f);
        graph.render(out.data(), 480, 48000);
        wrong += out[0] != 0.25f || out[1] != 0.125f || out[958] != 0.25f;
        // Two buffers are 42 ms of sound: the handler has that long to bring the next one.
        for (int w = 0; w < 200 && g_unit.handled < (i + 1) * 480 / 1024; ++w) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(wrong == 0 && g_unit.renders == 40 && g_unit.handled == 40 * 480 / 1024);
    msg<void>(player, "setVolume:", 0.5f);
    std::fill(out.begin(), out.end(), 0.0f);
    graph.render(out.data(), 480, 48000);
    CHECK(out[0] == 0.125f && msg<float>(player, "volume") == 0.5f);
    msg<void>(effect, "setBypass:", true);
    std::fill(out.begin(), out.end(), 0.0f);
    graph.render(out.data(), 480, 48000);
    CHECK(out[0] == 0.25f && g_unit.renders == 41);
    // A stop hands both buffers back, and the handler that is running may schedule more: those wait for the next play.
    for (int w = 0; w < 500 && g_unit.handled < 42 * 480 / 1024; ++w) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    g_unit.feed = false;
    const int handled = g_unit.handled;
    msg<void>(player, "stop");
    for (int w = 0; w < 500 && g_unit.handled < handled + 2; ++w) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    CHECK_TEXT(std::to_string(handled) + " + " + std::to_string(g_unit.handled - handled), "19 + 2");
    msg<void>(engine, "stop");
    CHECK(!graph.active() && !msg<bool>(engine, "isRunning"));
    msg<void>(engine, "detachNode:", player);
    msg<void>(player, "release");
    msg<void>(engine, "release");
    CHECK(graph.count(engine).players == 0 && !graph.has(player) && graph.has(effect));
    msg<void>(effect, "release");
    msg<void>(mixer, "release");
    CHECK(!graph.has(effect) && !graph.has(mixer));
}

// The functions of CoreFoundation and Foundation that programs of older Macs call.
static void test_older_core_functions() {
    const char* cf = "CoreFoundation";
    struct Range {
        long at, length;
    };
    // Data that changes.
    void* d = sym<void* (*)(void*, long)>(cf, "_CFDataCreateMutable")(nullptr, 0);
    const auto length = sym<long (*)(const void*)>(cf, "_CFDataGetLength");
    const auto bytes = sym<const uint8_t* (*)(const void*)>(cf, "_CFDataGetBytePtr");
    const auto now = [&] { return std::string(reinterpret_cast<const char*>(bytes(d)), static_cast<size_t>(length(d))); };
    sym<void (*)(void*, const uint8_t*, long)>(cf, "_CFDataAppendBytes")(d, reinterpret_cast<const uint8_t*>("abcdef"), 6);
    sym<void (*)(void*, Range, const uint8_t*, long)>(cf, "_CFDataReplaceBytes")(d, Range{1, 2}, reinterpret_cast<const uint8_t*>("XYZ"), 3);
    CHECK_TEXT(now(), "aXYZdef");
    sym<void (*)(void*, Range)>(cf, "_CFDataDeleteBytes")(d, Range{0, 1});
    CHECK_TEXT(now(), "XYZdef");
    sym<void (*)(void*, long)>(cf, "_CFDataSetLength")(d, 2);
    CHECK_TEXT(now(), "XY");
    sym<void (*)(void*, long)>(cf, "_CFDataIncreaseLength")(d, 2);
    CHECK(length(d) == 4 && now() == std::string("XY\0\0", 4));

    // A file on this machine, named the long way.
    void* url = msg(cls("NSURL"), "URLWithString:", str("file://localhost/Library/A%20B"));
    CHECK_TEXT(text(msg(url, "path")), "/Library/A B");
    CHECK_TEXT(text(msg(msg(cls("NSURL"), "URLWithString:", str("file:///Library")), "path")), "/Library");
    CHECK_TEXT(text(msg(msg(cls("NSURL"), "URLWithString:", str("http://localhost/x")), "host")), "localhost");

    // The only program that runs is this one.
    void* self = msg(cls("NSRunningApplication"), "currentApplication");
    void* id = msg(self, "bundleIdentifier");
    CHECK_TEXT(text(id), text(msg(msg(cls("NSBundle"), "mainBundle"), "bundleIdentifier")));
    CHECK(msg<uint64_t>(msg(cls("NSRunningApplication"), "runningApplicationsWithBundleIdentifier:", id), "count") == 1);
    CHECK(msg<uint64_t>(msg(cls("NSRunningApplication"), "runningApplicationsWithBundleIdentifier:", str("some.other")), "count") == 0);

    // No main nib, no menu; what the program sets is kept.
    void* app = msg(cls("NSApplication"), "sharedApplication");
    CHECK(msg(app, "mainMenu") == nullptr);
    void* help = msg(cls("NSMenu"), "new");
    msg<void>(app, "setHelpMenu:", help);
    CHECK(msg(app, "helpMenu") == help);
}

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    struct sigaction sa{};
    sa.sa_sigaction = &on_crash;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, nullptr);
    fw::set_display_config({2560, 1440, 60.0f, 1.0f});
    fw::set_app_paths(argv[1], "/tmp");
    fw::set_app_identity("test.game", "game");
    objc::register_objc_runtime(g_resolver);
    fw::register_framework_shims(g_resolver);
    fw::register_extended_framework_shims(g_resolver);
    fw::register_foundation_extras(g_resolver);
    objc::AutoreleasePoolScope pool;
    test_literals();
    test_storekit();
    test_nsdata_no_copy();
    test_protocols();
    test_dictionary_keys();
    test_set_bridge();
    test_json();
    test_property_lists(std::string(argv[1]) + "/..");
    test_lists_in_files(std::string(argv[1]) + "/..");
    test_sizes();
    test_tasks_and_pasteboard();
    test_open_panel();
    test_text_alert();
    test_core_functions();
    test_core_strings(std::string(argv[1]) + "/..");
    test_url_paths(std::string(argv[1]) + "/..");
    test_no_proxies();
    test_storyboard();
    test_code_storyboard();
    test_app_delegate(std::string(argv[1]) + "/..");
    test_no_capture();
    test_quick_clicks();
    test_polled_pad();
    test_live_pad_input();
    test_kept_pad_state();
    test_dates_and_own_notifications();
    test_controller_plugin(std::string(argv[1]) + "/..");
    test_cloudkit();
    test_typed_text();
    test_lookup_of_names();
    test_view_frames();
    test_window_queries();
    test_ordered_set();
    test_objects_have_room();
    test_wait_for_events();
    test_secure_transport();
    test_native_aot();
    test_own_containers();
    test_arc_program(std::string(argv[1]) + "/..");
    test_steered_rumble();
    test_sdl_window();
    test_older_core_functions();
    g_log.clear();
    test_forms();
    test_file_handles(std::string(argv[1]) + "/..");
    test_data_goes_with_its_pool(std::string(argv[1]) + "/..");
    test_sound_nodes();
    test_bitmap_data();
    test_bitmap_pool();
    std::printf("%d checks, %d failed\n", g_checks, g_failed);
    std::fflush(stdout);
    _Exit(g_failed ? 1 : 0);
}
