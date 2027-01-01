// /usr/lib/libexpat.1.dylib: expat's functions over the runtime's own reader (xml_reader.hpp).
#pragma once

#include "../loader/symbol_resolver.hpp"

namespace machlator::darwin {

void register_expat(loader::SymbolResolver& resolver);

}  // namespace machlator::darwin
