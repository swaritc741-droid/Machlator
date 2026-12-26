// A memory map taken to an address of our choosing (runtime/graphics/vulkan/placed_move.hpp), on shared memory of the kernel's.
#include "../../runtime/graphics/vulkan/placed_move.hpp"

#include <cstdio>
#include <cstdlib>

using namespace machlator::gfx::vk;

namespace {
int g_failed = 0;
void check(bool ok, const char* what) {
    if (ok) return;
    std::printf("FAILED: %s\n", what);
    ++g_failed;
}
char* reserve(size_t size) {
    void* const p = ::mmap(nullptr, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) std::abort();
    return static_cast<char*>(p);
}
}  // namespace

int main() {
    const auto page = static_cast<size_t>(::getpagesize());
    const size_t size = 16 * page;
    const int fd = ::memfd_create("placed_move", 0);  // the "driver's" memory
    if (fd < 0 || ::ftruncate(fd, static_cast<off_t>(size)) != 0) return 1;
    const auto map = [&] {
        void* const p = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) std::abort();
        return p;
    };

    void* const theirs = map();
    char* const room = reserve(size + 2 * page);
    char* const ours = room + page;
    check(!pages_hold(ours, size, 0), "memory that cannot be read is no match, and no signal");
    mark_pages(theirs, size, 100);
    check(pages_hold(theirs, size, 100), "marks are found again");
    check(!pages_hold(theirs, size, 101), "other marks are not");

    check(move_mapping(theirs, size, ours) == MoveResult::kMoved, "moved");
    check(pages_hold(ours, size, 100), "the memory is at the new address");
    check(!pages_hold(theirs, page, 100), "and no longer at the old one");
    void* const again = map();
    mark_pages(ours, size, 200);
    check(pages_hold(again, size, 200), "it is the same memory, not a copy");
    check(!pages_hold(room, page, 0) && !pages_hold(ours + size, page, 0), "nothing beside it was touched");

    // What stays behind at the old address keeps others away until the driver unmaps it.
    void* const other = ::mmap(theirs, size, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(other != theirs, "the old address is held");
    if (other != MAP_FAILED) ::munmap(other, size);
    check(::munmap(theirs, size) == 0, "the driver's own unmap");
    check(pages_hold(ours, size, 200), "takes nothing from the new address");

    // Undone: a reservation again, where the next map can go.
    check(reserve_again(ours, size) && !pages_hold(ours, page, 200), "a reservation again");
    check(move_mapping(again, size, ours) == MoveResult::kMoved && pages_hold(ours, size, 200), "and another map over it");
    ::munmap(again, size);

    void* const last = map();
    check(move_mapping(last, size, last) == MoveResult::kRefused, "to where it is");
    check(move_mapping(last, size - 1, ours) == MoveResult::kRefused, "a part of a page");
    check(move_mapping(last, size, ours + 8) == MoveResult::kRefused, "an address inside a page");
    check(move_mapping(last, 0, ours) == MoveResult::kRefused, "no bytes");
    check(move_mapping(nullptr, size, ours) == MoveResult::kRefused, "no map");
    check(pages_hold(last, size, 200), "a refusal changes nothing");

    std::printf("placed_move: %s\n", g_failed ? "FAILED" : "passed");
    return g_failed ? 1 : 0;
}
