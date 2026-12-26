#pragma once

// A piece of a device's memory object mapped a second time, at an address the caller names (metal_runtime_shared_views.inl).
//
// Vulkan maps an allocation once. The kernel driver of an Adreno (KGSL) maps an object as often as it is asked, but only
// whole: mmap of its descriptor at "object number * page size", with exactly the object's length. And it fills in a page at
// its first access by the page's distance from the start of the mapping, which is wrong in a mapping that was split or cut
// before. So: the whole object at some free place, every wanted page touched there, and the wanted piece moved from there to
// its address (mremap with an unchanged length takes the pages along). Only POSIX calls here, tested on the PC with an
// ordinary shared file (tests/test_metal_logic/second_view_test.cpp).

#include <sys/mman.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace machlator::gfx::metal {

struct MemoryObject {
    int fd = -1;
    off_t at = 0;     // the object's place in the descriptor
    size_t size = 0;  // of the whole object
};

// [from, from + len) of the object at `to`, in place of what is mapped there, or anywhere (`to` null). MAP_FAILED: errno
// says why, and nothing at `to` has changed. `page`: the size of a page; from and len are multiples of it.
inline void* map_piece(const MemoryObject& o, size_t from, size_t len, void* to, size_t page) {
    if (o.fd < 0 || len == 0 || from + len > o.size || from % page != 0 || len % page != 0) {
        errno = EINVAL;
        return MAP_FAILED;
    }
    void* const whole = ::mmap(nullptr, o.size, PROT_READ | PROT_WRITE, MAP_SHARED, o.fd, o.at);
    if (whole == MAP_FAILED) return MAP_FAILED;
    auto* const base = static_cast<uint8_t*>(whole);
    for (size_t i = 0; i < len; i += page) (void)*const_cast<volatile const uint8_t*>(base + from + i);
    // The rest goes piece by piece: after the move there is a hole in the middle, and another thread may map something there.
    const auto drop_rest = [&] {
        if (from != 0) ::munmap(base, from);
        if (from + len < o.size) ::munmap(base + from + len, o.size - from - len);
    };
    if (!to) {
        drop_rest();
        return base + from;
    }
    void* const got = ::mremap(base + from, len, len, MREMAP_MAYMOVE | MREMAP_FIXED, to);
    if (got == MAP_FAILED) {
        const int e = errno;
        ::munmap(whole, o.size);
        errno = e;
        return MAP_FAILED;
    }
    drop_rest();
    return got;
}

// The place of the object mapped at `addr` in its descriptor, from a line of /proc/self/maps; false when the line is
// another one or the memory is no object of `device`.
inline bool object_of_line(const char* line, uintptr_t addr, const char* device, off_t& at) {
    unsigned long long lo = 0, hi = 0, off = 0, inode = 0;
    unsigned int major = 0, minor = 0;
    char prot[5] = {}, path[128] = {};
    if (std::sscanf(line, "%llx-%llx %4s %llx %x:%x %llu %127s", &lo, &hi, prot, &off, &major, &minor, &inode, path) < 8) {
        return false;
    }
    if (lo != addr || prot[3] != 's' || std::strcmp(path, device) != 0) return false;
    at = static_cast<off_t>(off);
    return true;
}

}  // namespace machlator::gfx::metal
