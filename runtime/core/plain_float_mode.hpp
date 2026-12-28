// The ordinary floating-point mode of the processor for one piece of work: round to nearest, tiny numbers kept.
//
// Many engines put their threads into "flush to zero": a number below 1.2e-38 becomes 0 in every operation, a mere conversion
// included. On a Mac the shaders are compiled by a process of the system's, which knows nothing of that mode. Here the thread that
// asks for a shader translates it, and the driver compiles on it too; a thread started by such a one has the mode as well (Linux
// copies the register). Apple's shader converter keeps whole numbers in floats, where 1 is the number 1.4e-45: the translator
// wrote 0 for it, and in Death Stranding a glass wall was lit by the sun as if by a lamp, white for single frames.

#pragma once

#include <cstdint>

#if defined(__x86_64__)
#include <xmmintrin.h>
#endif

namespace machlator {

class PlainFloatMode {
public:
    PlainFloatMode() : was_(read()) {
        if (other()) write(plain());
    }
    ~PlainFloatMode() {
        if (other()) write(was_);
    }
    PlainFloatMode(const PlainFloatMode&) = delete;
    PlainFloatMode& operator=(const PlainFloatMode&) = delete;

    // Whether the thread was in another mode, and the register as it was (FPCR, or MXCSR on a PC).
    bool other() const { return (was_ & kMode) != plain_mode(); }
    uint32_t was() const { return was_; }

private:
#if defined(__aarch64__)
    static constexpr uint32_t kMode = ~0u;  // all of it: the exceptions that happened are in a register of their own
    static constexpr uint32_t plain_mode() { return 0; }
    static uint32_t read() {
        uint64_t v = 0;
        __asm__ volatile("mrs %0, fpcr" : "=r"(v) : : "memory");
        return static_cast<uint32_t>(v);
    }
    static void write(uint32_t v) { __asm__ volatile("msr fpcr, %0" : : "r"(uint64_t{v}) : "memory"); }
#elif defined(__x86_64__)
    static constexpr uint32_t kMode = 0xFFC0;  // without the exceptions that happened
    static constexpr uint32_t plain_mode() { return 0x1F80; }
    static uint32_t read() { return _mm_getcsr(); }
    static void write(uint32_t v) { _mm_setcsr(v); }
#else
    static constexpr uint32_t kMode = 0;
    static constexpr uint32_t plain_mode() { return 0; }
    static uint32_t read() { return 0; }
    static void write(uint32_t) {}
#endif
    uint32_t plain() const { return (was_ & ~kMode) | plain_mode(); }

    const uint32_t was_;
};

}  // namespace machlator
