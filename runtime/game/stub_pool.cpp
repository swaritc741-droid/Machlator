#include "stub_pool.hpp"

#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

namespace machlator::game {
namespace {

struct Room {
    uintptr_t begin, end;  // what is left of it
    bool grows_up;
};
std::mutex g_rooms_mtx;
auto& g_rooms = *new std::vector<Room>;  // never destroyed: code may still be made while the process ends

}  // namespace

void add_stub_room(void* start, size_t bytes, bool grows_up) {
    const auto at = reinterpret_cast<uintptr_t>(start);
    std::lock_guard lock(g_rooms_mtx);
    g_rooms.push_back({at, at + bytes, grows_up});
}

uint32_t* map_stub_pool(uintptr_t lo, uintptr_t hi, size_t bytes) {
    constexpr intptr_t kRange = (128ll << 20) - (1 << 20);  // B reach, with a margin
    const uintptr_t page_sz = static_cast<uintptr_t>(getpagesize());
    auto in_range = [&](uintptr_t p) {
        return static_cast<intptr_t>(hi - p) < kRange && static_cast<intptr_t>(p + bytes - lo) < kRange;
    };
    {
        std::lock_guard lock(g_rooms_mtx);
        const size_t whole = (bytes + page_sz - 1) & ~(page_sz - 1);
        for (Room& r : g_rooms) {
            if (r.end - r.begin < whole) continue;
            const uintptr_t at = r.grows_up ? r.begin : r.end - whole;
            if (!in_range(at)) continue;
            void* p = mmap(reinterpret_cast<void*>(at), whole, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
            if (p == MAP_FAILED) continue;
            (r.grows_up ? r.begin : r.end) = r.grows_up ? at + whole : at;
            return static_cast<uint32_t*>(p);
        }
    }
    std::vector<uintptr_t> want;
    if (FILE* maps = std::fopen("/proc/self/maps", "re")) {
        char line[4096];
        bool line_start = true;
        uintptr_t prev_end = page_sz;
        while (std::fgets(line, sizeof(line), maps)) {
            const bool starts = line_start;
            line_start = std::strchr(line, '\n') != nullptr;  // a longer line goes on in the next read
            unsigned long s = 0, e = 0;
            if (!starts || std::sscanf(line, "%lx-%lx", &s, &e) != 2) continue;
            const uintptr_t gs = (prev_end + page_sz - 1) & ~(page_sz - 1), ge = s & ~(page_sz - 1);
            prev_end = std::max<uintptr_t>(prev_end, e);
            if (ge <= gs || ge - gs < bytes) continue;
            const uintptr_t at = gs >= hi ? gs : ge - bytes;  // the end of the gap nearest the sites
            if (in_range(at)) want.push_back(at);
        }
        std::fclose(maps);
    }
    auto distance = [&](uintptr_t p) { return p >= hi ? p - hi : lo - std::min(lo, p); };
    std::sort(want.begin(), want.end(), [&](uintptr_t a, uintptr_t b) { return distance(a) < distance(b); });
    for (uintptr_t at : want) {
        void* p = mmap(reinterpret_cast<void*>(at), bytes, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        if (p == MAP_FAILED) continue;  // taken since the maps were read
        if (reinterpret_cast<uintptr_t>(p) == at || in_range(reinterpret_cast<uintptr_t>(p))) {
            return static_cast<uint32_t*>(p);
        }
        munmap(p, bytes);  // an old kernel took the address as a hint and put it elsewhere
    }
    return nullptr;
}

}  // namespace machlator::game
