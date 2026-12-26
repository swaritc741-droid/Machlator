// For the PC build of objc_owed_test only: what objc_runtime.cpp links against from other modules and that test
// never reaches (the loader's registration calls, blocks, and the message stubs, which are arm64 assembly).
#include <cstdlib>

#include "../../runtime/loader/macho_image.hpp"
#include "../../runtime/loader/macho_mapper.hpp"
#include "../../runtime/loader/symbol_resolver.hpp"
#include "../../runtime/objc/objc_runtime.hpp"

extern "C" {
void* darwin_NSConcreteStackBlock[32];
void* darwin_NSConcreteMallocBlock[32];
void* darwin_NSConcreteGlobalBlock[32];
void* darwin_Block_copy(void* blk) { return blk; }
void darwin_Block_release(void*) {}
#if !defined(__aarch64__)
void* mlr_objc_msgSend(void*, machlator::objc::SEL, ...) { std::abort(); }
void* mlr_objc_msgSendSuper2(machlator::objc::ObjcSuper*, machlator::objc::SEL, ...) { std::abort(); }
void* mlr_objc_msgSendSuper(machlator::objc::ObjcSuper*, machlator::objc::SEL, ...) { std::abort(); }
#endif
}

namespace machlator::loader {
// Weak: objc_added_ivars_test keeps what is registered.
__attribute__((weak)) void SymbolResolver::register_host_symbol(const std::string&, void*) {}
__attribute__((weak)) void SymbolResolver::register_host_library_symbol(const std::string&, const std::string&, void*) {}
const ParsedSection* ParsedImage::find_section(const char*, const char*) const { return nullptr; }
void* LoadedImage::vm_to_host(uint64_t) const { return nullptr; }
}  // namespace machlator::loader
