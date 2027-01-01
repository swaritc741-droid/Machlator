// The border between the runtime and an Intel (x86-64) program.
//
// An Intel program is loaded by the same loader as an arm64 one and calls the same functions of the runtime, at their
// own addresses; its code is translated by libocerz.so (third_party/aarchx, a library of its own, opened only for such a
// program). What the translator cannot see is how a function takes its arguments, so
//  - what is given to a program (a symbol's address, a method) is written as host_fn(f): the same address, with the
//    signature of f noted down;
//  - what a program gave the runtime to call (a callback, a block's function) is written as callable(f): an arm64
//    address with the same meaning.
// Nothing here does anything for an arm64 program: both give back what they were given. On another processor than arm64
// (parts of the runtime in the tests on a PC) there is no translator, and no_guest.hpp says so without a library.
#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <tuple>
#include <type_traits>

#include "x86_sig.hpp"

namespace machlator::x86 {

enum class Guest : int { kUnknown = 0, kArm64 = 1, kIntel = 2 };
#if defined(__aarch64__)
extern std::atomic<Guest> g_guest;
#else
inline std::atomic<Guest> g_guest{Guest::kArm64};
#endif

// Whether the program is an Intel one. Known before the first image is loaded and the first symbol registered.
inline bool active() { return g_guest.load(std::memory_order_relaxed) == Guest::kIntel; }

// how the arguments past the named ones are told apart (OCERZ_VA_* of ocerz/mlr.h)
enum class Varargs : int { kWords = 0, kPrintf = 1, kScanf = 2, kWidePrintf = 3, kObjectFormat = 4, kNilEnded = 5, kJavaSignature = 6 };

// How a function that nobody described takes and answers: every integer and floating point register as it is.
inline constexpr const char* kAnyNotation = "a(LLLLLLLLLLLLLLdddddddd)";

namespace detail {
constexpr int kNotVariadic = -1;
// what a variadic function's last named argument says about the rest: Varargs in the low byte, the format's number above
template <typename... A> constexpr int variadic_kind()
{
    if constexpr (sizeof...(A) == 0) {
        return static_cast<int>(Varargs::kWords);
    } else {
        using Last = std::remove_cv_t<std::tuple_element_t<sizeof...(A) - 1, std::tuple<A...>>>;
        constexpr int at = static_cast<int>(sizeof...(A) - 1) << 8;
        if constexpr (std::is_same_v<Last, const char*>) return static_cast<int>(Varargs::kPrintf) | at;
        else if constexpr (std::is_same_v<Last, const wchar_t*>) return static_cast<int>(Varargs::kWidePrintf) | at;
        else if constexpr (std::is_same_v<Last, void*> || std::is_same_v<Last, const void*>)
            return static_cast<int>(Varargs::kObjectFormat) | at;
        else return static_cast<int>(Varargs::kWords);
    }
}
void note(const void* fn, const char* notation, int variadic);
const void* guest_callable(const void* fn, const char* notation);
inline void noted(const void* fn, const char* notation, int variadic = kNotVariadic)
{
    // tables made before main() come while the program is still unknown
    if (g_guest.load(std::memory_order_relaxed) != Guest::kArm64) [[unlikely]] note(fn, notation, variadic);
}
}  // namespace detail

// void() is how a function is declared whose address alone matters (assembly, a C++ library's method): it may take anything.
template <typename R, typename... A>
inline void* host_fn(R (*fn)(A...))
{
    if constexpr (std::is_void_v<R> && sizeof...(A) == 0) detail::noted(reinterpret_cast<const void*>(fn), kAnyNotation);
    else detail::noted(reinterpret_cast<const void*>(fn), notation<R, A...>());
    return reinterpret_cast<void*>(fn);
}
// The arguments after the named ones come as the arm64 Mac passes them: in eight-byte slots on the stack. How many there
// are and of what kind is read from the last named one when it is a format (a C string or an NSString); otherwise they are
// integers, unless varargs() below says more.
template <typename R, typename... A>
inline void* host_fn(R (*fn)(A..., ...))
{
    detail::noted(reinterpret_cast<const void*>(fn), notation<R, A...>(), detail::variadic_kind<A...>());
    return reinterpret_cast<void*>(fn);
}
// data, or a function whose type is not known
template <typename T>
    requires(!std::is_function_v<T>)
inline void* host_fn(T* p) { return const_cast<void*>(static_cast<const volatile void*>(p)); }
inline void* host_fn(std::nullptr_t) { return nullptr; }
inline void* host_fn(std::uintptr_t p) { return reinterpret_cast<void*>(p); }

// The same function by the signature given, for one written in assembly or registered as an address.
template <typename F>
inline void* host_fn_as(const void* fn)
{
    []<typename R, typename... A>(const void* f, R (*)(A...)) {
        detail::noted(f, notation<R, A...>());
    }(fn, static_cast<std::add_pointer_t<std::remove_pointer_t<F>>>(nullptr));
    return const_cast<void*>(fn);
}
// The same, with the signature as text.
inline void* host_fn_noted(const void* fn, const char* notation)
{
    detail::noted(fn, notation);
    return const_cast<void*>(fn);
}
// A function whose C++ type here is made up (declared for its address only).
inline void* host_fn_any(const void* fn)
{
    detail::noted(fn, kAnyNotation);
    return const_cast<void*>(fn);
}
// A variadic function: R(named...), the argument that holds the format, and whether it takes a va_list instead of `...`.
void varargs(const void* fn, const char* named, Varargs how, int format, bool list = false);
template <typename F>
inline void* host_varargs(const void* fn, Varargs how, int format, bool list = false)
{
    []<typename R, typename... A>(const void* f, Varargs h, int at, bool l, R (*)(A...)) {
        if (g_guest.load(std::memory_order_relaxed) != Guest::kArm64) [[unlikely]] varargs(f, notation<R, A...>(), h, at, l);
    }(fn, how, format, list, static_cast<std::add_pointer_t<std::remove_pointer_t<F>>>(nullptr));
    return const_cast<void*>(fn);
}

// One of the virtual functions of an object of the runtime's that the program calls through the object's table: needed only
// where the result is made at an address the caller gives (a string), the rest works by the signature for everything.
template <typename Object, typename R, typename C, typename... A>
inline void note_virtual(const Object* object, R (C::*method)(A...) const)
{
    struct { std::uintptr_t offset; std::ptrdiff_t adjust; } raw;  // the C++ ABI of arm64: an odd adjustment is a virtual one
    static_assert(sizeof method == sizeof raw);
    __builtin_memcpy(&raw, &method, sizeof raw);
    if (!(raw.adjust & 1)) return;
    const char* const table = *reinterpret_cast<const char* const*>(static_cast<const C*>(object));
    detail::noted(*reinterpret_cast<const void* const*>(table + raw.offset), notation<R, const C*, A...>());
}

// The program's own function behind an address callable() made, or the address itself.
void* program_fn(void* fn);
// A function of the program, as something the runtime can call.
template <typename R, typename... A>
inline auto callable(R (*fn)(A...)) -> R (*)(A...)
{
    if (!active()) [[likely]] return fn;
    return reinterpret_cast<R (*)(A...)>(
        const_cast<void*>(detail::guest_callable(reinterpret_cast<const void*>(fn), notation<R, A...>())));
}
// what set_terminate and its like answer: a handler the program gave before, as it gave it
template <typename R, typename... A>
inline auto program_handler(R (*fn)(A...)) -> R (*)(A...)
{
    return reinterpret_cast<R (*)(A...)>(program_fn(reinterpret_cast<void*>(fn)));
}
// a method of the program by its type encoding ("v24@0:8@16"); an arm64 address comes back as it is
void* callable_method(void* imp, const char* types);

// the runtime's method tables changed: what the translated sends remember is void
void methods_changed();

// ---- starting (game_runner.cpp) ------------------------------------------------------------------------------------

// The folder where translated code is kept for the game's next start (runtime/third_party/aarchx/src/mlr_store.c), before
// begin(). MACHLATOR_X86_STORE=0: nothing is kept.
void set_store_dir(const std::string& dir);
// Says what the program is. For an Intel one the translator is loaded; false when it is not in this build.
bool begin(Guest guest);

}  // namespace machlator::x86

namespace machlator::loader { class DyldRuntime; class SymbolResolver; }
namespace machlator::x86 {

// After every symbol is registered: the functions only an Intel program asks for, and the ones that need its registers.
void register_intel_symbols(loader::SymbolResolver& resolver);
// The folder with libraries of the system that only Intel programs have (GNU's C++ library, tools/build_gnu_cxx.py), and
// those of them that are there handed to the loader. The folder before the game starts; "" = none.
void set_library_dir(const std::string& dir);
void add_libraries(loader::DyldRuntime& dyld);

// code of the program: the pages [lo, hi) with the rights it asked for (PROT_*); never executable for the processor
void set_code(std::uintptr_t lo, std::uintptr_t hi, int prot);
inline void code_gone(std::uintptr_t lo, std::uintptr_t hi) { set_code(lo, hi, 0); }
// A file of the program is mapped at [lo, hi), its header at `header`: what is translated of it is kept for the next run.
void add_image(std::uintptr_t lo, std::uintptr_t hi, std::uintptr_t header);
void image_gone(std::uintptr_t lo, std::uintptr_t hi);
// Before the process ends: what is not in storage yet is written (it is by itself, two seconds after it was made).
void save_translations();
bool is_program_code(std::uintptr_t at);
// What the program may do with the page at `at` (PROT_*), where the kernel says `host`. The two differ for its code: that is
// never executable for the processor, and no longer writable once it has been translated. A program that asks what a page
// allows and sets it again (Harmony, before it changes a method) must hear its own answer. lo, hi: bounds around `at`,
// narrowed to the pages with the same rights as far as the program's code goes; may be null.
int program_rights(std::uintptr_t at, int host, std::uintptr_t* lo, std::uintptr_t* hi);

// SIGSEGV and SIGBUS: true when the thread may go on
bool fault(int sig, void* siginfo, void* ucontext);
// The program's registers, in the processor's numbering (rax, rcx, rdx, rbx, rsp, rbp, rsi, rdi, r8 .. r15).
struct Registers {
    std::uint64_t gpr[16], rip, rflags;
    std::uint32_t mxcsr;
    std::uint16_t fcw, fsw;
    unsigned char xmm[16][16];
};
// What the program does with a fault of its own code: whether it has a handler for the signal (Linux's number), and the
// call of it, which may change the registers it goes on with. It runs outside the signal handler, on the program's stack.
void set_fault_handler(bool (*has)(int sig), bool (*handle)(int sig, std::uint64_t addr, int code, std::uint32_t err, Registers& r));
// handler(a, b, c) of the program, called in a signal handler of this thread
void call_in_signal(void* ucontext, void* handler, std::uint64_t a, std::uint64_t b, std::uint64_t c, bool on_own_stack);
// its stack for them: {address, size}, zeros for none; now and old may be null. True when the thread runs on it.
bool signal_stack(const std::uint64_t* now, std::uint64_t old[2]);
// The next call into the program begins on that stack: a fault's handler with SA_ONSTACK. False: none was given, or the
// thread is on it already.
bool to_signal_stack();
// the thread left the program's code by a longjmp of the runtime's
void left_by_jump();
// In a function the program called: its registers at the call. False when this thread runs none of it.
bool caller_registers(Registers& r);
// what the program was doing in this context; false when the thread runs none of it
bool program_state(void* ucontext, std::uint64_t* rip, std::uint64_t gpr[16]);
// The same, and which of the two it is: 1 in its own code, 2 in a function it called (rip: where that one returns to), 0.
int program_place(void* ucontext, std::uint64_t* rip, std::uint64_t gpr[16]);
void translated_code(std::uintptr_t* lo, std::uintptr_t* hi);
// In a signal handler that stops the thread or runs one of the program's: true when the thread holds a lock of the
// translator, which whoever sent the signal may need. The handler returns then, and the signal comes again.
bool not_now(int sig, const void* siginfo);
// the program's stack of a thread
bool program_stack(unsigned long pthread, std::uintptr_t* lo, std::uintptr_t* hi);

// For a fork whose child's part runs first in this thread (darwin/fork_in_place.hpp puts the runtime's stack back when it
// has ended): the program's registers and the part of its stack in use are kept, and put back before the parent's part.
void keep_for_parent();
void back_to_parent();

// Runs the program: main(argc, argv, envp, apple), or the start routine of an old one, which reads them off the stack.
int run_main(std::uintptr_t entry, bool start_routine, int argc, char** argv, char** envp, char** apple);

}  // namespace machlator::x86

#if !defined(__aarch64__)
#include "no_guest.hpp"
#endif
