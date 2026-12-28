// The part of libSystem only the libraries of the Swift toolchain use (darwin_swift_support.cpp).
#pragma once

#include <string>

namespace machlator::loader {
class DyldRuntime;
class SymbolResolver;
}  // namespace machlator::loader

namespace machlator::darwin {
// `program_name`: the program's file name (___progname).
void register_swift_support(loader::SymbolResolver& resolver, loader::DyldRuntime* dyld, const std::string& program_name);
}  // namespace machlator::darwin