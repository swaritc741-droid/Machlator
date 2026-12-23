// runtime/frameworks/frameworks_app_extra.inl through the names and messages a game uses: array literals, JSON, sizes,
// NSTask, NSPasteboard, colour space names, IOSurface, a storyboard start-up and MTKView's frames. Run by
// run_app_extras_test.py on the PC (x86-64 Android in WSL); argv[1] is the app folder that script makes.
//
// No message here returns a structure larger than two registers: the x86-64 message stub below has no form for it.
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
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "audio/audio_shim.hpp"
#include "core/logger.hpp"
#include "darwin/darwin_abi.hpp"
#include "frameworks/frameworks_core.hpp"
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
namespace darwin {
std::string remap_darwin_path(const char* p) { return p ? p : ""; }
int* darwin_errno_ptr() { return &errno; }
const char* system_version_plist() {
    return "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>ProductVersion</key><string>15.5</string></dict></plist>";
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
extern "C" int darwin_stat(const char* path, machlator::darwin::DarwinStat* out) {
    struct stat st{};
    if (::stat(path, &st) != 0) return -1;
    out->st_mode = static_cast<decltype(out->st_mode)>(st.st_mode);
    return 0;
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
    objc::register_method(app, "applicationDidFinishLaunching:", reinterpret_cast<IMP>(+[](void*, SEL, void*) { ++g_launched; g_events += "launched "; }));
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
    fw::set_run_loop_max_ms(60);
    g_log.clear();
    const auto app_main = sym<int (*)(int, const char**)>("AppKit", "_NSApplicationMain");
    const char* argv[] = {"game"};
    fw::push_key(0, true);
    fw::push_key(0, false);
    app_main(1, argv);
    CHECK(std::string(objc::object_class(ns_app())->name) == "GameApplication" && g_app_made == 1);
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
    test_protocols();
    test_dictionary_keys();
    test_set_bridge();
    test_json();
    test_property_lists(std::string(argv[1]) + "/..");
    test_lists_in_files(std::string(argv[1]) + "/..");
    test_sizes();
    test_tasks_and_pasteboard();
    test_open_panel();
    test_core_functions();
    test_storyboard();
    test_code_storyboard();
    test_view_frames();
    test_window_queries();
    test_wait_for_events();
    g_log.clear();
    test_forms();
    std::printf("%d checks, %d failed\n", g_checks, g_failed);
    std::fflush(stdout);
    _Exit(g_failed ? 1 : 0);
}
