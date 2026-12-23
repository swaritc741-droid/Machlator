// For the PC build of objc_owed_test only: what objc_runtime.cpp links against from other modules and that test
// never reaches (the loader's registration calls, blocks, and the message stubs, which are arm64 assembly).
#include <pthread.h>
#include <time.h>

#include <cstdint>
#include <cstdlib>

#include "../../runtime/loader/macho_image.hpp"
#include "../../runtime/loader/macho_mapper.hpp"
#include "../../runtime/loader/symbol_resolver.hpp"
#include "../../runtime/objc/objc_runtime.hpp"

extern "C" {
#if !defined(__aarch64__)
void* mlr_objc_msgSend(void*, machlator::objc::SEL, ...) { std::abort(); }
void* mlr_objc_msgSendSuper2(machlator::objc::ObjcSuper*, machlator::objc::SEL, ...) { std::abort(); }
void* mlr_objc_msgSendSuper(machlator::objc::ObjcSuper*, machlator::objc::SEL, ...) { std::abort(); }
#endif
}

namespace machlator::loader {
void SymbolResolver::register_host_symbol(const std::string&, void*) {}
void SymbolResolver::register_host_library_symbol(const std::string&, const std::string&, void*) {}
const ParsedSection* ParsedImage::find_section(const char*, const char*) const { return nullptr; }
void* LoadedImage::vm_to_host(uint64_t) const { return nullptr; }
}  // namespace machlator::loader

// The clock and the thread calls of darwin_threads.cpp / darwin_libsystem_ext.cpp, as far as the queues use them.
extern "C" uint64_t darwin_mach_absolute_time() {
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return static_cast<uint64_t>(t.tv_sec) * 1000000000ull + static_cast<uint64_t>(t.tv_nsec);
}
namespace machlator::darwin {
static const pthread_t g_main = pthread_self();
bool on_game_main_thread() { return pthread_equal(pthread_self(), g_main) != 0; }
void reset_inherited_affinity() {}
}  // namespace machlator::darwin
