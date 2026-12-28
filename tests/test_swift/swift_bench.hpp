#pragma once

#include "loader/dyld_compat.hpp"
#include "loader/symbol_resolver.hpp"

namespace bench {
extern int g_checks, g_failed;
void check(bool ok, const char* what);
// The address of a symbol (Mach-O spelling); a missing one is a failure.
void* symbol(const char* mangled);
machlator::loader::DyldRuntime& dyld();

// swift_cases.cpp
void register_extra(machlator::loader::SymbolResolver& resolver);  // what lives in parts of the runtime the bench has not
int run(const char* which, int argc, char** argv);

// system_cases.cpp
int system_calls();
}  // namespace bench
