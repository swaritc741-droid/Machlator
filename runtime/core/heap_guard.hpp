#pragma once

#include <cstddef>
#include <cstdint>

// A check of the heap for a game that dies because something wrote into memory that is not its own (launcher runtime
// switch MACHLATOR_HEAP_GUARD=1). Such a crash shows only who read the damaged bytes, long after they were written.
//
// With the switch on, the small blocks (up to kMostBytes) the runtime and the game allocate come from an arena of this
// module, each with known bytes before and after it. A freed block is kept aside for a while together with a copy of
// what it held. A block whose surroundings changed, or whose bytes changed after it was freed, is reported with the
// change, the call stack that allocated it and the one that freed it. Blocks the driver and the system's libraries
// allocate are not in the arena: a crash without any report here points at them.
//
// The runtime's calls of malloc and the rest reach it through the linker (--wrap, see tools/build_apk.py), so a library
// built without those options only lacks the check.
namespace machlator::core::heap_guard {

constexpr size_t kMostBytes = 256;

using LineFn = void (*)(const char* line);                       // writes one finished line ("...\n") to the log
using AddrFn = void (*)(uintptr_t addr, const char* prefix);     // writes one line naming a code address

// Once, before the game starts. false: no address space. `thread`: checks everything about twice a second.
bool start(LineFn line, AddrFn addr, bool thread = true);
bool on();

// nullptr: not for the arena (off, too large, full, or the module's own work): the caller asks the system's malloc.
// `frame`: __builtin_frame_address(0) of the function the allocation is named after.
void* alloc(size_t size, const void* frame);
bool owns(const void* p);
void free(void* p, const void* frame);  // owns(p) only
size_t size_of(const void* p);          // owns(p) only

// Checks every block now and writes what was found; returns the number of damaged blocks found since the start.
uint64_t check();

// From the crash handler (no locks waited for, no allocation): the damage not reported yet, and for each of `values`
// (the registers) that points into the arena what block that is.
void report_from_crash(const uintptr_t* values, int count);

// What the system's own malloc puts blocks of 1 to 8 bytes at multiples of. The game and the runtime get 16 (mac_blocks.hpp).
int system_alignment();

}  // namespace machlator::core::heap_guard
