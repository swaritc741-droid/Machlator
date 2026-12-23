#pragma once

// BSD's folder walk (fts.h) for the program: FTS* and FTSENT* are opaque here, laid out as on macOS (darwin_fts.cpp).

namespace machlator::darwin {

extern "C" void* darwin_fts_open(char* const* argv, int options, void* compare);
extern "C" void* darwin_fts_read(void* walk);
extern "C" void* darwin_fts_children(void* walk, int names_only);
extern "C" int darwin_fts_set(void* walk, void* entry, int instr);
extern "C" int darwin_fts_close(void* walk);

}  // namespace machlator::darwin
