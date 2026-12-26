// Android arm64 integration test. Link to the runtime built by tools/build_apk.py --native-only.
// Example from the repo root, after a native-only build with NDK clang++ on PATH:
//   clang++ --target=aarch64-linux-android34 -std=c++20 -static-libstdc++ -I runtime tests/test_darwin/guest_compat.cpp
//       -Lwork/apk_build/lib/arm64-v8a -lmachlator -o guest_compat
// Push guest_compat and libmachlator.so to a writable test directory on the device, then run
//   LD_LIBRARY_PATH=. ./guest_compat
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <unistd.h>

#include "darwin/darwin_abi.hpp"
#include "darwin/darwin_crt.hpp"
#include "darwin/darwin_libsystem_ext.hpp"
#include "frameworks/frameworks_core.hpp"
#include "frameworks/frameworks_ext.hpp"
#include "loader/dyld_compat.hpp"
#include "objc/objc_runtime.hpp"

using namespace machlator;
namespace fs = std::filesystem;
extern "C" int darwin_fcntl_arg(int fd, int cmd, intptr_t arg);

namespace {
int failures = 0;
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) ++failures;
}

void check_paths(loader::DyldRuntime& dyld) {
    char dir[] = "machlator-test-XXXXXX";
    if (!mkdtemp(dir)) std::abort();
    const auto root = fs::absolute(dir);
    const auto contents = root / "Inner.app/Contents";
    const auto dylib = contents / "Frameworks/libExample.dylib";
    fs::create_directories(dylib.parent_path());
    fs::create_directories(contents / "MacOS");
    std::ofstream(dylib).put('x');
    dyld.set_executable_dir((contents / "MacOS").string());
    check(dyld.find_in_library_path("libExample.dylib") == dylib, "leaf library in the active app");
    check(dyld.find_in_library_path("../Frameworks/libExample.dylib") == dylib, "relative Frameworks library");
    check(dyld.find_in_library_path("other/libExample.dylib").empty() &&
          dyld.find_in_library_path("/missing/libExample.dylib").empty(), "unrelated paths stay unresolved");
    std::ofstream(root / "libExample.dylib").put('x');
    dyld.set_library_path({root.string()});
    check(dyld.find_in_library_path("libExample.dylib") == root / "libExample.dylib", "explicit path wins");
    dyld.set_library_path({});
    dyld.set_executable_dir(root.string());
    check(dyld.find_in_library_path("libExample.dylib").empty(), "outside Contents/MacOS");
    fs::remove_all(root);
}

void check_proxies(loader::SymbolResolver& resolver) {
    auto sc = [&](const char* key) { return resolver.find("SystemConfiguration", key); };
    auto cf = [&](const char* key) { return resolver.find("CoreFoundation", key); };
    auto create = reinterpret_cast<void* (*)(void*, void*, void*, void*, void*)>(sc("_SCDynamicStoreCreateWithOptions"));
    auto copy = reinterpret_cast<void* (*)(void*)>(sc("_SCDynamicStoreCopyProxies"));
    auto count = reinterpret_cast<long (*)(void*)>(cf("_CFDictionaryGetCount"));
    auto release = reinterpret_cast<void (*)(void*)>(cf("_CFRelease"));
    auto length = reinterpret_cast<long (*)(void*)>(cf("_CFStringGetLength"));
    check(create && copy && count && release && length, "proxy query imports");
    if (!create || !copy || !count || !release || !length) return;
    for (const char* key : {"_kSCDynamicStoreUseSessionKeys", "_kSCPropNetProxiesHTTPEnable",
                            "_kSCPropNetProxiesHTTPSEnable", "_kSCPropNetProxiesHTTPProxy",
                            "_kSCPropNetProxiesHTTPSProxy", "_kSCPropNetProxiesHTTPPort",
                            "_kSCPropNetProxiesHTTPSPort"}) {
        auto slot = static_cast<void**>(sc(key));
        check(slot && *slot && length(*slot) > 0, key);
    }
    void* store = create(nullptr, nullptr, nullptr, nullptr, nullptr);
    void* proxies = copy(store);
    check(store && proxies && count(proxies) == 0, "empty guest proxy dictionary");
    if (proxies) release(proxies);
    if (store) release(store);
}

// macOS arm64 kevent and the subset of flags used by a poller's waker.
struct Event {
    uintptr_t ident;
    int16_t filter;
    uint16_t flags;
    uint32_t fflags;
    intptr_t data;
    void* udata;
};
static_assert(sizeof(Event) == 32);

void check_queues(loader::SymbolResolver& resolver) {
    auto sys = [&](const char* key) { return resolver.find("libSystem.B.dylib", key); };
    auto create = reinterpret_cast<int (*)()>(sys("_kqueue"));
    auto dup = reinterpret_cast<int (*)(int)>(sys("_dup"));
    auto dup2 = reinterpret_cast<int (*)(int, int)>(sys("_dup2"));
    auto close = reinterpret_cast<int (*)(int)>(sys("_close"));
    using Kevent = int (*)(int, const void*, int, void*, int, const darwin::DarwinTimespec*);
    auto call = reinterpret_cast<Kevent>(sys("_kevent"));
    check(create && dup && dup2 && close && call, "kqueue and descriptor imports");
    if (!create || !dup || !dup2 || !close || !call) return;
    const darwin::DarwinTimespec now{};
    const Event add{17, -10, 0x21, 0, 0, nullptr}; // EVFILT_USER, EV_ADD | EV_CLEAR
    const Event trigger{17, -10, 0, 0x01000000, 0, nullptr}; // NOTE_TRIGGER
    Event event{};
    auto change = [&](int fd, const Event& ev) { return call(fd, &ev, 1, nullptr, 0, &now); };
    auto read = [&](int fd) { return call(fd, nullptr, 0, &event, 1, &now); };
    const int original = create(), alias = dup(original);
    check(original >= 0 && alias >= 0 && original != alias, "dup before the first kevent");
    check(change(alias, add) == 0 && change(alias, trigger) == 0, "arm and signal the duplicate");
    check(read(original) == 1 && event.ident == 17 && read(alias) == 0, "wake on the original, drain once");
    const int second = darwin_fcntl_arg(alias, 0, 0); // F_DUPFD
    const int third = darwin_fcntl_arg(second, 67, 0); // F_DUPFD_CLOEXEC
    check(close(original) == 0 && close(alias) == 0 && change(second, trigger) == 0 && read(third) == 1,
          "fcntl duplicates preserve registration after close");
    const int replacement = create();
    check(read(replacement) == 0, "a new kqueue starts empty");
    check(dup2(third, replacement) == replacement && dup2(replacement, replacement) == replacement &&
          change(replacement, trigger) == 0 && read(third) == 1, "dup2 replaces a queue, self-dup2 preserves it");
    check(close(third) == 0 && close(second) == 0 && close(replacement) == 0, "close all aliases");
    check(read(replacement) == -1 && *darwin::darwin_errno_ptr() == darwin::kDarwinEBADF,
          "kevent cannot recreate a closed queue");
    const int overwritten = create();
    int pipefd[2];
    if (::pipe(pipefd) != 0) std::abort();
    check(dup2(pipefd[0], overwritten) == overwritten && read(overwritten) == -1,
          "dup2 from a non-queue drops the target's old state");
    close(overwritten);
    ::close(pipefd[0]);
    ::close(pipefd[1]);
}

void check_small_calls(loader::SymbolResolver& resolver) {
    auto sys = [&](const char* key) { return resolver.find("libSystem.B.dylib", key); };
    auto lgamma = reinterpret_cast<double (*)(double, int*)>(sys("_lgamma_r"));
    auto lgammaf = reinterpret_cast<float (*)(float, int*)>(sys("_lgammaf_r"));
    auto bulk = reinterpret_cast<int (*)(int, void*, void*, size_t, uint64_t)>(sys("_getattrlistbulk"));
    check(lgamma && lgammaf && bulk, "lgamma_r, lgammaf_r and getattrlistbulk imports");
    if (!lgamma || !lgammaf || !bulk) return;
    int sign = 0;
    check(std::abs(lgamma(5.0, &sign) - std::log(24.0)) < 1e-12 && sign == 1, "lgamma_r(5) = log 24, positive");
    check(std::abs(lgamma(-0.5, &sign) - std::log(2.0 * std::sqrt(M_PI))) < 1e-12 && sign == -1, "lgamma_r(-0.5), negative");
    check(std::abs(lgammaf(5.0f, &sign) - std::log(24.0f)) < 1e-5f && sign == 1, "lgammaf_r(5)");
    char buffer[64];
    check(bulk(0, buffer, buffer, sizeof(buffer), 0) == -1 && *darwin::darwin_errno_ptr() == darwin::kDarwinENOTSUP,
          "getattrlistbulk is refused, not an empty folder");
}
}  // namespace

int main(int, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    loader::SymbolResolver resolver;
    loader::DyldRuntime dyld(resolver);
    darwin::register_darwin_symbols(resolver, &dyld, argv[0]);
    darwin::register_libsystem_ext(resolver);
    objc::register_objc_runtime(resolver);
    frameworks::register_framework_shims(resolver);
    frameworks::register_extended_framework_shims(resolver);
    check_paths(dyld);
    check_proxies(resolver);
    check_queues(resolver);
    check_small_calls(resolver);
    return failures != 0;
}
