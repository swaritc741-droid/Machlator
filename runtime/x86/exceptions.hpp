// C++ and Objective-C exceptions through the frames of an Intel program (exceptions.cpp).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace machlator::x86 {

// The unwind tables of one of the program's images (loader/macho_unwind.cpp).
struct UnwindImage {
    struct Function {
        uint32_t off;   // from `base`
        uint32_t enc;   // compact_unwind_encoding.h, x86-64
        uint32_t lsda;  // from `base`; 0: none
    };
    std::string name;
    uint64_t base = 0, lo = 0, hi = 0;  // the Mach-O header; the addresses the image has
    std::vector<Function> functions;    // by address
    uint32_t end = 0;                   // where the last of them ends
    std::vector<uint64_t> personalities;  // where the addresses of the routines are
    uint64_t eh_frame = 0, eh_frame_size = 0;
};
void add_unwind_image(UnwindImage image);

// What the translator's library has for this (ocerz/mlr.h, "exceptions").
struct FrameLibrary {
    uint64_t lo, hi;  // translated code
    uint32_t frame;
    uint64_t top;     // the return address of the outermost frame of a call into the program
    int (*frame_of)(uint64_t host_sp, void** level, uint64_t regs[8]);
    void (*leave)(void* level);
    void (*land)(void* level, const uint64_t regs[8], uint64_t rax, uint64_t rdx);
    int (**personality)(int, int, uint64_t, void*, void*);
    int (**rbp_frame)(uint64_t);
};
void start_exceptions(const FrameLibrary& library);

// _Unwind_* as the program calls them
enum class UnwindAsk { kIp, kCfa, kRegister, kLsda, kRegion };
int unwind_backtrace(int (*step)(void*, void*), void* arg);
uint64_t unwind_get(void* context, UnwindAsk what, int reg = 0);
void unwind_set(void* context, int reg, uint64_t v);
void unwind_register_frame(const void* fde);
void unwind_forget_frame(const void* fde);
// the return addresses of the program's frames on this thread, the innermost first
int program_backtrace(void** to, int max);

}  // namespace machlator::x86

#if !defined(__aarch64__)
#include "no_guest.hpp"
#endif
