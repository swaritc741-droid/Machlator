#pragma once

#include <cstddef>
#include <cstdint>

namespace machlator::game {

// Stubs for patched instructions must be within reach of a B (+-128 MiB) of every site between lo and hi. Trying fixed
// addresses at 1 MiB steps from the image misses the holes that fall between them: one Hollow Knight start in six found
// no place for its 118 TPIDRRO_EL0 stubs and stopped at the first read (SIGSEGV at 0x808 in UnityPlayer.dylib
// +0x16cad8). Every free gap of /proc/self/maps is a candidate instead, the nearest to the sites first. The pages come
// back readable and writable, not executable yet; nullptr when no gap in reach is free.
uint32_t* map_stub_pool(uintptr_t lo, uintptr_t hi, size_t bytes);

// Address space kept free for stubs beside code that is still to come: map_stub_pool takes from it before it looks for
// a gap. The kernel fills the address space from the top without holes, so next to a large mapping there may be none:
// a console game (nxnative, 81,000 reads of the thread register) found too few free pages in reach, and stopped at the
// first read (2026-12-23). The range is mapped without access and belongs to the pools from now on; what is used
// of it is taken from its low end when grows_up, else from its high end: the end nearest the code.
void add_stub_room(void* start, size_t bytes, bool grows_up);

}  // namespace machlator::game
