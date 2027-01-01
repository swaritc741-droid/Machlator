#pragma once

#include <cstddef>
#include <cstdint>

// Who holds the heap: the live blocks the runtime and the game have from malloc, by the call that made them. For a game whose
// heap grows until the phone ends it (NBA 2K26's MyCareer: 988 -> 6083 MiB in 65 minutes, four blocks of more than 64 KiB
// kept in every frame until the process had all the mappings Linux allows, issue 216): "Memory by owner" says that it is the
// heap, not whose.
//
// A large block is always written down, of the small ones each whose address falls into one of 64 parts: that is known again
// when the block is freed, so most calls of malloc and free cost a multiplication and a comparison. Blocks that the driver
// and the system's libraries allocate are not here: a heap much larger than the census says points at them.
//
// On with the launcher's performance diagnostics. The calls come through the linker (--wrap, heap_guard.cpp).
namespace machlator::core::heap_census {

constexpr size_t kLargeBytes = 64 * 1024;
constexpr unsigned kSmallPart = 64;  // one small block in so many is counted, for so many

bool start();  // before the game starts; false: no memory for it
bool on();

void made(const void* p, size_t size, const void* frame);  // frame: as in heap_guard::alloc
void gone(const void* p);                                   // before the memory goes back

struct Total {
    int64_t bytes = 0, blocks = 0, large_blocks = 0;
    uint64_t missed = 0;  // blocks there was no room to write down
};
Total total();

// The callers that hold most, the largest first; `out` has room for `most`. grown: since the last call of this function.
struct Holder {
    int64_t bytes = 0, blocks = 0, grown = 0;
    uint32_t calls = 0;
    uintptr_t pc[8] = {};  // innermost first
};
size_t holders(Holder* out, size_t most);

}  // namespace machlator::core::heap_census
