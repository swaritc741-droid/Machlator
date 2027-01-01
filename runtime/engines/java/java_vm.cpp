// Games in Java (a bundle that brings its own HotSpot virtual machine, libjvm.dylib: Project Zomboid, 0.4.96 log).
// What the runtime does for any of them once the library is mapped:
//
//  - The VM takes a fault in its own code as an answer (SafeFetch: "can this address be read?") and rewrites the
//    interrupted context. Faults in its JIT code already reach its handler (guest_fault_dispatch); those inside
//    libjvm's code now do too.
//  - ZGC on a Mac puts the Java heap above 4 TiB without asking what the kernel can map. An Android app usually has 39
//    address bits (512 GiB), so every reservation came back elsewhere, 19000 times, and the VM ended with "Failed to
//    reserve 3G address space for Java heap". Where that address cannot be had, ZGC is turned off, and the VM takes
//    the collector it chooses by itself (G1); another one the game or the player names stays.
//  - The VM's crash report goes to its standard output, which the runtime's log keeps.
//  - Up to Java 16 the window toolkit's native half stands on a framework of the system's, JavaNativeFoundation
//    (java_native_foundation.cpp).
//
// The options travel in _JAVA_OPTIONS, which HotSpot reads after the command line, so they win over the game's. The
// player's own (the launcher's "Java options") stand behind them and win over both.

#include <sys/mman.h>
#include <unistd.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

#include "../../core/logger.hpp"
#include "../../darwin/darwin_abi.hpp"
#include "../../game/engine_module.hpp"
#include "../../game/game_runner.hpp"
#include "../../loader/dyld_compat.hpp"
#include "../../x86/guest.hpp"
#include "java_native_foundation.hpp"

namespace machlator::engines::java {
namespace {

constexpr const char* kTag = "MLR_JAVA";

// The lowest address ZGC's macOS build may choose for its heap (it takes 46 address bits for granted: bit 42 to 44).
bool zgc_heap_fits() {
    const auto page = static_cast<size_t>(getpagesize());
    void* const want = reinterpret_cast<void*>(uintptr_t{1} << 42);
    // Kernels before 4.17 take MAP_FIXED_NOREPLACE for a hint: the address tells.
    void* const got = ::mmap(want, page, PROT_NONE,
                             MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | 0x100000 /* MAP_FIXED_NOREPLACE */, -1, 0);
    if (got == MAP_FAILED) return false;
    ::munmap(got, page);
    return got == want;
}

void on_vm_mapped(loader::LoadedImage& img, const game::RunnerConfig&) {
    const std::string& path = img.parsed.path;
    const size_t slash = path.rfind('/');
    if (path.compare(slash == std::string::npos ? 0 : slash + 1, std::string::npos, "libjvm.dylib") != 0) return;
    if (loader::SymbolResolver* const resolver = game::host_symbols()) {
        uint64_t off = 0;
        bool weak = false;
        const bool found = img.parsed.find_export("_JNI_GetCreatedJavaVMs", off, weak);
        provide_native_foundation(*resolver, path, found ? reinterpret_cast<void*>(img.base + off) : nullptr);
    }
    const char* strings = nullptr;
    size_t strings_size = 0;
    for (const loader::ParsedSegment& seg : img.parsed.segments) {
        if (seg.segname != "__TEXT") continue;
        for (const loader::ParsedSection& s : seg.sections) {
            const void* host = img.vm_to_host(s.addr);
            if (!host) continue;
            if (s.sectname == "__text" && !x86::active()) {  // the faults of translated code reach it in any case
                const auto start = reinterpret_cast<uintptr_t>(host);
                darwin::add_guest_fault_range(start, start + s.size);
            } else if (s.sectname == "__cstring") {
                strings = static_cast<const char*>(host);
                strings_size = s.size;
            }
        }
    }
    // An option the VM does not know would end it: only those whose name it carries.
    auto knows = [&](const char* name) {
        return strings && ::memmem(strings, strings_size, name, std::strlen(name) + 1) != nullptr;
    };
    std::string options;
    if (knows("ErrorFileToStdout")) options = "-XX:+ErrorFileToStdout";
    if (knows("UseZGC") && !zgc_heap_fits()) {
        options += options.empty() ? "-XX:-UseZGC" : " -XX:-UseZGC";
        MLR_LOGI(kTag, "ZGC is turned off for this Java VM: its heap needs addresses from 4 TiB up, which this process "
                 "cannot map");
    }
    const char* own = std::getenv("_JAVA_OPTIONS");
    if (own && *own) options += (options.empty() ? "" : " ") + std::string(own);
    if (!options.empty()) ::setenv("_JAVA_OPTIONS", options.c_str(), 1);
    MLR_LOGI(kTag, "Java VM %s: options added to the game's: %s", path.c_str(),
             options.empty() ? "none" : options.c_str());
}

game::ImageHookRegistration g_registration(&on_vm_mapped, game::HookFor::kAnyProcessor);

}  // namespace
}  // namespace machlator::engines::java
