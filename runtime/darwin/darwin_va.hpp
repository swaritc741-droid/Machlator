#pragma once

// Darwin's variadic arguments as a va_list of this platform. On macOS arm64 every variadic argument is on the stack in
// 8-byte slots and va_list is a pointer to the next one; the AAPCS64 va_list with both register areas empty reads
// exactly that.

#if defined(__aarch64__)
#include <cstdarg>
#include <cstring>

namespace machlator::darwin {

struct Aarch64VaList {
    void* stack;
    void* gr_top;
    void* vr_top;
    int gr_offs;
    int vr_offs;
};

inline va_list make_stack_va(void* darwin_sp) {
    Aarch64VaList v{darwin_sp, nullptr, nullptr, 0, 0};
    va_list ap;
    static_assert(sizeof(ap) == sizeof(v));
    std::memcpy(&ap, &v, sizeof(ap));
    return ap;
}

}  // namespace machlator::darwin
#endif
