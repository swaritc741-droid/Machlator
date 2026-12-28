#pragma once

#include <cstddef>
#include <cstdint>

namespace machlator::darwin {

// free and realloc for the game. macOS keeps the pages of a freed large block mapped for a while (its large-allocation
// cache), so code that still reads the block reads memory. glibc unmaps a block it mapped (128 KiB and up) as soon as
// it is freed. Unity's Mono keeps its GC roots in malloc'd blocks, and Boehm pushes their ranges lazily onto its
// incremental mark stack: when Mono frees one in the middle of a cycle, the next mark step reads the unmapped range.
// DREDGE did, on its first Continue (a 256 KiB root; SIGSEGV in GC_mark_from of libmonobdwgc, 7 KiB into the range).
// With glibc, the range of such a block is mapped again, read-only and blank (nothing resident), and given back a
// minute later; other C libraries free as they do.
void free_keeping_readable(void* p);
void* realloc_keeping_readable(void* p, size_t size);

// Blocks of a malloc zone the program made itself (malloc_create_zone). The large ones come from one stretch of memory
// (large_blocks.hpp) and not from malloc, where each costs two or three of the process's 65530 mappings. free and realloc
// above know them, so does block_size (malloc_size). MACHLATOR_ZONE_BLOCKS=0: all of them are malloc's, as before.
void zone_blocks_off();  // before the program runs: the heap checker wants every block for itself
void* zone_block_malloc(size_t size);
void* zone_block_calloc(size_t count, size_t size);
void* zone_block_memalign(size_t align, size_t size);
void* zone_block_realloc(void* p, size_t size);
size_t block_size(const void* p);
size_t zone_blocks_trim();  // freed blocks' memory that was kept goes back to the system: bytes
struct ZoneBlocks {
    uint64_t blocks = 0, bytes = 0, peak_blocks = 0, peak_bytes = 0, refused = 0;
};
ZoneBlocks zone_blocks_stats();

// posix_memalign for the game, its errors too, with a blank block. macOS clears a block when it is freed, so a program finds zeros in
// a new one until it writes there; glibc and Android's allocator (Android turns its own clearing off for apps) hand out what the
// last owner left. Path of Exile 2 makes every C++ object this way and leaves a pointer of its inventory unset: with old text in it
// the game crashed when the inventory was opened with a controller. A large block takes no memory for pages nobody has touched.
int memalign_cleared(void** out, size_t align, size_t size);

// For tests: the ranges kept now.
size_t freed_ranges_kept();

}  // namespace machlator::darwin

// In the run: frees (and moves or shrinks by realloc) of a block glibc had mapped, the ranges mapped again, and those
// that could not be (taken by someone else already).
extern "C" void darwin_freed_memory_stats(uint64_t* mapped_frees, uint64_t* kept, uint64_t* refused);
