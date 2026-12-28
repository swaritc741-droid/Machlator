// Case "system" of the bench: what a program of .NET compiled ahead of time asks macOS for (Hytale's client, 2026-12-26), with the
// runtime's whole libSystem and its frameworks registered as on a phone.
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

#include "audio/audio_shim.hpp"
#include "darwin/darwin_abi.hpp"
#include "frameworks/frameworks_core.hpp"
#include "objc/objc_runtime.hpp"
#include "swift_bench.hpp"

using namespace machlator;

extern "C" void* mlr_objc_msgSend(void*, objc::SEL, ...);

namespace bench {
namespace {
namespace fw = frameworks;

template <typename F>
F* fn(const char* name) {
    return reinterpret_cast<F*>(symbol(name));
}
template <typename R = void*, typename... A>
R msg(const void* obj, const char* sel, A... args) {
    return reinterpret_cast<R (*)(const void*, objc::SEL, A...)>(&mlr_objc_msgSend)(obj, objc::register_selector(sel), args...);
}
void* str(const char* s) { return fw::cf_make_string(s); }
std::string text(const void* s) { return s ? fw::cf_string_utf8(s) : "<nil>"; }
std::string constant(const char* name) {
    void* const* const p = static_cast<void* const*>(symbol(name));
    return p ? text(*p) : "<none>";
}
int last_error() { return *fn<int*()>("___error")(); }

// Pages of stubs taken from the program's own code, each beside a page of data: a stub jumps where the data page behind it says.
void second_mapping() {
    const size_t page = static_cast<size_t>(getpagesize());
    auto* allocate = fn<int(uint32_t, uint64_t*, uint64_t, int)>("_vm_allocate");
    auto* remap = fn<int(uint32_t, uint64_t*, uint64_t, uint64_t, int, uint32_t, uint64_t, int, int*, int*, int)>("_vm_remap");
    constexpr int kFixedOver = 0x4000;
    // lea rax, [rip + two pages - 7]; mov eax, [rax]; ret. The second page comes from a file, so that the two are two mappings.
    const int fd = memfd_create("code", 0);
    std::string code(page, '\xc3');
    const int32_t away = static_cast<int32_t>(2 * page) - 7;
    std::memcpy(code.data(), "\x48\x8d\x05", 3);
    std::memcpy(code.data() + 3, &away, 4);
    std::memcpy(code.data() + 7, "\x8b\x00\xc3", 3);
    check(write(fd, code.data(), page) == static_cast<ssize_t>(page), "a page of code in a file");
    auto* const from = static_cast<char*>(mmap(nullptr, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    std::memcpy(from, code.data(), page);
    mmap(from + page, page, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_FIXED, fd, 0);
    const auto source = reinterpret_cast<uint64_t>(from);

    uint64_t at = 0;
    check(allocate(0, &at, 4 * page, 1) == 0 && at != 0, "room for stubs and their data");
    int now = 0, most = 0;
    check(remap(0, &at, 2 * page, 0, kFixedOver, 0, source, 0, &now, &most, 1) != 0, "memory that is written to is not shared by a copy");
    mprotect(from, page, PROT_READ | PROT_EXEC);
    for (int turn = 0; turn < 3; ++turn) {
        uint64_t to = 0;
        allocate(0, &to, 4 * page, 1);
        const uint64_t wanted = to;
        check(remap(0, &to, 2 * page, 0, kFixedOver, 0, source, 0, &now, &most, 1) == 0 && to == wanted, "code gets a second address");
        check(now == (PROT_READ | PROT_EXEC), "and keeps its protection");
        auto* const data = reinterpret_cast<int*>(to + 2 * page);
        *data = 100 + turn;
        data[page / 4] = 200 + turn;
        check(reinterpret_cast<int (*)()>(to)() == 100 + turn, "the copy runs, with the data behind it");
        check(reinterpret_cast<int (*)()>(to + page)() == 200 + turn, "its second page too");
    }
    uint64_t anywhere = 0;
    check(remap(0, &anywhere, page, 0, 1, 0, source, 0, &now, &most, 1) == 0 && std::memcmp(reinterpret_cast<void*>(anywhere), from, page) == 0,
          "at an address of the system's choice");
    check(remap(0, &anywhere, 64 * page, 0, 1, 0, uint64_t{16}, 0, &now, &most, 1) != 0, "what is not there cannot be mapped");
    close(fd);
}

void processes_and_files() {
    int pids[8] = {};
    auto* all = fn<int(int*, int)>("_proc_listallpids");
    check(all(nullptr, 0) > 1, "the estimate of all processes leaves room");
    check(all(pids, sizeof(pids)) == 1 && pids[0] == getpid(), "an app sees itself");
    auto* usage = fn<int(int, int, void*)>("_proc_pid_rusage");
    uint64_t v[60];
    const size_t sizes[] = {96, 144, 160, 232, 296, 304, 464};
    for (int flavor = 0; flavor < 7; ++flavor) {
        std::memset(v, 0xee, sizeof(v));
        check(usage(getpid(), flavor, v) == 0 && v[sizes[flavor] / 8] == 0xeeeeeeeeeeeeeeeeu && v[sizes[flavor] / 8 - 1] != 0xeeeeeeeeeeeeeeeeu,
              "the figures are as long as asked for");
        check(v[8] > 100000 && v[9] <= v[8], "memory");
        const uint64_t now = fn<uint64_t()>("_mach_absolute_time")();
        check(v[10] > 0 && v[10] <= now && now - v[10] < 120'000'000'000u, "started a moment ago");
    }
    check(usage(getpid() + 1, 0, v) == -1 && last_error() == 3, "nothing about others");
    check(usage(getpid(), 7, v) == -1, "nor in a form not known");

    struct {
        uint64_t total, avail, used;
        uint32_t page;
        int32_t encrypted;
    } by_name{}, by_number{};
    size_t n = sizeof(by_name), m = sizeof(by_number);
    int mib[4] = {};
    size_t parts = 4;
    check(fn<int(const char*, void*, size_t*, void*, size_t)>("_sysctlbyname")("vm.swapusage", &by_name, &n, nullptr, 0) == 0, "swap by name");
    check(fn<int(const char*, int*, size_t*)>("_sysctlnametomib")("vm.swapusage", mib, &parts) == 0 && parts == 2, "its number");
    check(fn<int(int*, unsigned, void*, size_t*, void*, size_t)>("_sysctl")(mib, 2, &by_number, &m, nullptr, 0) == 0 && m == n &&
              by_number.total == by_name.total && by_number.page == by_name.page, "swap by number");

    char path[] = "/dev/shm/mlr_attr_XXXXXX";
    const int fd = mkstemp(path);
    struct {
        uint16_t count = 5, reserved = 0;
        uint32_t common = 0, vol = 0, dir = 0, file = 0, fork = 0;
    } list;
    const int64_t times[3][2] = {{1000, 1}, {2000, 2}, {3000, 3}};
    auto* set = fn<int(const char*, const void*, const void*, size_t, uint32_t)>("_setattrlist");
    auto* set_fd = fn<int(int, const void*, const void*, size_t, uint32_t)>("_fsetattrlist");
    struct stat st{};
    list.common = 0x200 | 0x400 | 0x1000;  // created, modified, accessed
    check(set(path, &list, times, sizeof(times), 0) == 0 && stat(path, &st) == 0 && st.st_mtim.tv_sec == 2000 && st.st_mtim.tv_nsec == 2 &&
              st.st_atim.tv_sec == 3000, "a file's times by its path");
    list.common = 0x200;
    check(set_fd(fd, &list, times, 16, 0) == 0 && stat(path, &st) == 0 && st.st_mtim.tv_sec == 2000, "a creation time alone changes nothing else");
    list.common = 0x400;
    check(set_fd(fd, &list, times, 16, 0) == 0 && stat(path, &st) == 0 && st.st_mtim.tv_sec == 1000, "by its descriptor");
    check(set_fd(fd, &list, times, 8, 0) == -1, "too little given");
    list.common = 1;
    check(set(path, &list, times, 16, 0) == -1 && last_error() == 45, "a name cannot be set");
    list.common = 0x200;
    unlink(path);
    check(set(path, &list, times, 16, 0) == -1 && last_error() == 2, "a file that is not there");
    close(fd);

    void* const lib = fn<void*(const char*, int)>("_dlopen")("/usr/lib/libproc.dylib", 1);
    check(lib && fn<void*(void*, const char*)>("_dlsym")(lib, "proc_listallpids") == reinterpret_cast<void*>(all), "libproc by its path");
    const _Complex double product = fn<_Complex double(double, double, double, double)>("___muldc3")(1, 2, 3, 4);
    check(__real__ product == -5 && __imag__ product == 10, "complex numbers");
}

void run_loops() {
    auto* create = fn<void*(void*, long, const uintptr_t*)>("_CFRunLoopSourceCreate");
    auto* signal = fn<void(void*)>("_CFRunLoopSourceSignal");
    auto* invalidate = fn<void(void*)>("_CFRunLoopSourceInvalidate");
    auto* valid = fn<uint8_t(void*)>("_CFRunLoopSourceIsValid");
    auto* waiting = fn<uint8_t(void*)>("_CFRunLoopIsWaiting");
    static std::atomic<int> performed, cancelled;
    static std::atomic<void*> loop;
    uintptr_t context[10] = {};
    context[8] = reinterpret_cast<uintptr_t>(+[](void*, void*, void*) { ++cancelled; });
    context[9] = reinterpret_cast<uintptr_t>(+[](void*) { ++performed; });
    void* const source = create(nullptr, 0, context);
    void* const store = fn<void*(void*, void*, void*, void*)>("_SCDynamicStoreCreate")(nullptr, str("test"), nullptr, nullptr);
    void* const silent = fn<void*(void*, void*, long)>("_SCDynamicStoreCreateRunLoopSource")(nullptr, store, 0);
    check(source && store && silent && silent != source, "a store of the network's state and its source");
    std::thread t([&] {
        void* const mine = fn<void*()>("_CFRunLoopGetCurrent")();
        void* const mode = *static_cast<void**>(symbol("_kCFRunLoopDefaultMode"));
        auto* add = fn<void(void*, void*, void*)>("_CFRunLoopAddSource");
        add(mine, source, mode);
        add(mine, silent, mode);
        loop = mine;
        fn<void()>("_CFRunLoopRun")();
        fn<void(void*, void*, void*)>("_CFRunLoopRemoveSource")(mine, silent, mode);
    });
    const auto until = [](const auto& is) {
        for (int i = 0; i < 5000; ++i) {
            if (is()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    };
    check(until([&] { return loop.load() && waiting(loop); }), "a loop with nothing to do says so");
    signal(source);
    check(until([&] { return performed == 1; }), "its source fires");
    check(valid(source) && until([&] { return waiting(loop) != 0; }), "and it waits again");
    invalidate(source);
    invalidate(source);
    check(cancelled == 1 && !valid(source), "taken out of the loop, once");
    signal(source);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    check(performed == 1, "it does not fire any more");
    check(until([&] { return waiting(loop) != 0; }), "as .NET waits before it stops a loop");
    fn<void(void*)>("_CFRunLoopStop")(loop);
    t.join();
    check(!waiting(loop) && !waiting(nullptr), "a loop that has ended does not wait");
    check(text(fn<void*(void*, void*, void*, void*)>("_SCDynamicStoreKeyCreateNetworkServiceEntity")(nullptr, str("State:"), str("[^/]+"), str("IPv4"))) ==
              "State:/Network/Service/[^/]+/IPv4", "the name of a key");
    check(fn<uint8_t(void*, void*, void*)>("_SCDynamicStoreSetNotificationKeys")(store, nullptr, nullptr) == 1, "keys to be told of");

    static int kept, given_back;
    uintptr_t of_stream[5] = {0, 0x55, reinterpret_cast<uintptr_t>(+[](const void* p) { ++kept; return p; }),
                              reinterpret_cast<uintptr_t>(+[](const void* p) { given_back += p == reinterpret_cast<void*>(0x55); }), 0};
    void* const stream = fn<void*(void*, void*, const uintptr_t*, void*, uint64_t, double, uint32_t)>("_FSEventStreamCreate")(
        nullptr, nullptr, of_stream, nullptr, ~uint64_t{0}, 0.1, 0);
    fn<void(void*)>("_FSEventStreamRetain")(stream);
    check(stream && kept == 1 && fn<uint8_t(void*)>("_FSEventStreamStart")(stream) == 1, "a stream of folder changes");
    fn<void(void*)>("_FSEventStreamRelease")(stream);
    check(given_back == 0, "is kept while it is held");
    fn<void(void*)>("_FSEventStreamRelease")(stream);
    check(given_back == 1, "and gives back what it was given");
}

void frameworks_calls() {
    auto* url = fn<void*(void*, void*, void*)>("_CFURLCreateWithString");
    void* const base = url(nullptr, str("https://example.com/a/b"), nullptr);
    check(text(msg(base, "absoluteString")) == "https://example.com/a/b", "a URL from its text");
    check(text(msg(url(nullptr, str("c"), base), "absoluteString")) == "https://example.com/a/c" && !url(nullptr, nullptr, nullptr), "beside another one");
    void* const date = fn<void*(void*, double)>("_CFDateCreate")(nullptr, 1234.5);
    check(date && fn<double(void*)>("_CFDateGetAbsoluteTime")(date) == 1234.5, "a date");

    void* const error = msg(objc::lookup_class("NSError"), "errorWithDomain:code:userInfo:", str("test"), int64_t{-7}, nullptr);
    check(fn<long(const void*)>("_CFErrorGetCode")(error) == -7 && text(fn<void*(const void*)>("_CFErrorGetDomain")(error)) == "test", "an error's code");
    check(fn<long(const void*)>("_CFErrorGetCode")(nullptr) == 0, "of none");

    const char xml[] = "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>a</key><string>b</string></dict></plist>";
    void* const data = msg(objc::lookup_class("NSData"), "dataWithBytes:length:", xml, uint64_t{sizeof(xml) - 1});
    void* const list = fn<void*(void*, void*, uint64_t, void*, void*)>("_CFPropertyListCreateWithData")(nullptr, data, 0, nullptr, nullptr);
    check(list && text(msg(list, "objectForKey:", str("a"))) == "b", "a property list");

    void* const attributes = msg(objc::lookup_class("NSMutableDictionary"), "dictionary");
    void* const family = *static_cast<void**>(symbol("_kCTFontFamilyNameAttribute"));
    msg<void>(attributes, "setObject:forKey:", str("Mono"), family);
    void* const font = fn<void*(void*)>("_CTFontDescriptorCreateWithAttributes")(attributes);
    auto* attribute = fn<void*(void*, void*)>("_CTFontDescriptorCopyAttribute");
    check(text(attribute(font, family)) == "Mono" && !attribute(font, *static_cast<void**>(symbol("_kCTFontURLAttribute"))), "a font by its attributes");
    void* const fonts = fn<void*(void*, void*)>("_CTFontCollectionCreateWithFontDescriptors")(nullptr, nullptr);
    check(msg<uint64_t>(fn<void*(void*)>("_CTFontCollectionCreateMatchingFontDescriptors")(fonts), "count") == 0, "no fonts of macOS");

    auto* type_of = fn<unsigned long(const void*)>("_CFGetTypeID");
    void* const policy = fn<void*()>("_SecPolicyCreateBasicX509")();
    check(type_of(policy) == fn<unsigned long()>("_SecPolicyGetTypeID")(), "an object is of its own kind");
    const unsigned long kinds[] = {fn<unsigned long()>("_SecCertificateGetTypeID")(), fn<unsigned long()>("_SecKeyGetTypeID")(),
                                   fn<unsigned long()>("_SecIdentityGetTypeID")(), fn<unsigned long()>("_SecPolicyGetTypeID")(),
                                   fn<unsigned long()>("_SecTrustGetTypeID")()};
    bool apart = true;
    for (int i = 0; i < 5; ++i) {
        for (int k = 0; k < i; ++k) apart = apart && kinds[i] != kinds[k];
    }
    check(apart, "five kinds");
    void* problem = nullptr;
    check(!fn<void*(void*, void**)>("_SecSignTransformCreate")(nullptr, &problem) && problem && fn<long(const void*)>("_CFErrorGetCode")(problem) == -4,
          "a signature is refused with a reason");
    check(constant("_kSecKeyAlgorithmRSASignatureDigestPKCS1v15SHA256") == "algid:sign:RSA:digest-PKCS1v15:SHA256" &&
              constant("_kSecKeyAlgorithmRSASignatureDigestPSSSHA384") == "algid:sign:RSA:digest-PSS:SHA384:SHA384:48" &&
              constant("_kSecKeyAlgorithmECDSASignatureDigestX962") == "algid:sign:ECDSA:digest-X962" && constant("_kSecClassCertificate") == "cert",
          "names of keys and algorithms");
    check(constant("_NSStringPboardType") == "NSStringPboardType", "the pasteboard's text");
    check(msg<bool>(objc::lookup_class("NSApplication"), "instancesRespondToSelector:", objc::register_selector("setApplicationIconImage:")), "the Dock's picture");

    loader::SymbolResolver audio;
    machlator::audio::register_audio_shims(audio);
    auto* about = reinterpret_cast<int32_t (*)(void*, uint32_t, uint32_t, uint32_t, uint32_t*, uint8_t*)>(audio.find("", "_AudioUnitGetPropertyInfo"));
    uint32_t size = 0;
    uint8_t writable = 9;
    check(about && about(nullptr, 8, 0, 0, &size, &writable) == 0 && size == 40 && writable == 1, "how long a stream's format is");
    check(about(nullptr, 12, 0, 0, &size, &writable) == 0 && size == 8 && writable == 0, "a delay cannot be set");
    check(about(nullptr, 23, 0, 0, &size, nullptr) == 0 && size == 16, "a callback is two words");
    check(about(nullptr, 4242, 0, 0, &size, &writable) != 0 && size == 0 && writable == 0, "one that is not there");
}
}  // namespace

int system_calls() {
    second_mapping();
    processes_and_files();
    run_loops();
    frameworks_calls();
    std::printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
}  // namespace bench
