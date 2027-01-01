// guest.hpp and exceptions.hpp for a processor other than arm64: there is no Intel program, so nothing is noted down,
// changed or run. Included by those two only.
#pragma once

#include <cstdlib>
#include <string>

#include "exceptions.hpp"
#include "guest.hpp"

namespace machlator::x86 {

namespace detail {
inline void note(const void*, const char*, int) {}
inline const void* guest_callable(const void* fn, const char*) { return fn; }
}  // namespace detail
inline void varargs(const void*, const char*, Varargs, int, bool) {}
inline void* program_fn(void* fn) { return fn; }
inline void* callable_method(void* imp, const char*) { return imp; }
inline void methods_changed() {}
inline void set_store_dir(const std::string&) {}
inline bool begin(Guest guest) { return guest != Guest::kIntel; }
inline void register_intel_symbols(loader::SymbolResolver&) {}
inline void set_library_dir(const std::string&) {}
inline void add_libraries(loader::DyldRuntime&) {}
inline void set_code(std::uintptr_t, std::uintptr_t, int) {}
inline void add_image(std::uintptr_t, std::uintptr_t, std::uintptr_t) {}
inline void image_gone(std::uintptr_t, std::uintptr_t) {}
inline void save_translations() {}
inline bool is_program_code(std::uintptr_t) { return false; }
inline int program_rights(std::uintptr_t, int host, std::uintptr_t*, std::uintptr_t*) { return host; }
inline bool fault(int, void*, void*) { return false; }
inline void set_fault_handler(bool (*)(int), bool (*)(int, std::uint64_t, int, std::uint32_t, Registers&)) {}
inline void call_in_signal(void*, void*, std::uint64_t, std::uint64_t, std::uint64_t, bool) {}
inline bool signal_stack(const std::uint64_t*, std::uint64_t[2]) { return false; }
inline bool to_signal_stack() { return false; }
inline void left_by_jump() {}
inline bool not_now(int, const void*) { return false; }
inline bool caller_registers(Registers&) { return false; }
inline bool program_state(void*, std::uint64_t*, std::uint64_t[16]) { return false; }
inline int program_place(void*, std::uint64_t*, std::uint64_t[16]) { return 0; }
inline void translated_code(std::uintptr_t* lo, std::uintptr_t* hi) { *lo = *hi = 0; }
inline bool program_stack(unsigned long, std::uintptr_t*, std::uintptr_t*) { return false; }
inline void keep_for_parent() {}
inline void back_to_parent() {}
inline int run_main(std::uintptr_t, bool, int, char**, char**, char**) { std::abort(); }
inline void add_unwind_image(UnwindImage) {}

}  // namespace machlator::x86
