#include "freed_memory.hpp"

#include <malloc.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <mutex>
#include <vector>

#include "large_blocks.hpp"

namespace {
std::atomic<uint64_t> g_mapped_frees{0};
std::atomic<uint64_t> g_kept_ranges{0};
std::atomic<uint64_t> g_refused_ranges{0};
}  // namespace

extern "C" void darwin_freed_memory_stats(uint64_t* mapped_frees, uint64_t* kept, uint64_t* refused) {
    if (mapped_frees) *mapped_frees = g_mapped_frees.load(std::memory_order_relaxed);
    if (kept) *kept = g_kept_ranges.load(std::memory_order_relaxed);
    if (refused) *refused = g_refused_ranges.load(std::memory_order_relaxed);
}

namespace machlator::darwin {

namespace {

LargeBlocks g_zone_blocks;
std::atomic<bool> g_zone_blocks_off{false};

// The stretch is opened with the first large block of a zone.
bool zone_blocks_open() {
    static const bool s_open = [] {
        const char* const v = std::getenv("MACHLATOR_ZONE_BLOCKS");
        if ((v && v[0] == '0') || g_zone_blocks_off.load(std::memory_order_relaxed)) return false;
        if (!g_zone_blocks.open(size_t{16} << 30)) return false;
#ifdef PR_SET_VMA
        ::prctl(PR_SET_VMA, PR_SET_VMA_ANON_NAME, g_zone_blocks.address(), g_zone_blocks.address_bytes(), "mlr_zone");
#endif
        return true;
    }();
    return s_open;
}
void* large(size_t size, bool* clean = nullptr) {
    return LargeBlocks::fits(size) && zone_blocks_open() ? g_zone_blocks.take(size, clean) : nullptr;
}

// Zeros in a new block. In a large one only the pages that are there are written: fresh from the system it is blank, and memset would
// have all of it take memory (measured with Android's allocator: 256 MB for a block of 256 MB nobody had used yet). The other pages
// are dropped, which costs nothing for one that was never touched, and one of them may lie in swap with old contents.
constexpr size_t kByPages = size_t{128} << 10;
void clear_new(void* p, size_t size) {
    if (size < kByPages) {
        std::memset(p, 0, size);
        return;
    }
    static const size_t s_page = static_cast<size_t>(::getpagesize());
    char* const end = static_cast<char*>(p) + size;
    char* at = reinterpret_cast<char*>((reinterpret_cast<uintptr_t>(p) + s_page - 1) & ~(s_page - 1));
    char* const last = reinterpret_cast<char*>(reinterpret_cast<uintptr_t>(end) & ~(s_page - 1));
    std::memset(p, 0, static_cast<size_t>(at - static_cast<char*>(p)));
    std::memset(last, 0, static_cast<size_t>(end - last));
    unsigned char there[1024];
    while (at < last) {
        const size_t pages = std::min(static_cast<size_t>(last - at) / s_page, sizeof(there));
        const bool known = ::mincore(at, pages * s_page, there) == 0;
        for (size_t i = 0, n; i < pages; i = n) {
            for (n = i + 1; known && n < pages && ((there[n] ^ there[i]) & 1) == 0;) ++n;
            char* const from = at + i * s_page;
            if (!known || (there[i] & 1) || ::madvise(from, (n - i) * s_page, MADV_DONTNEED) != 0) {
                std::memset(from, 0, (n - i) * s_page);
            }
        }
        at += pages * s_page;
    }
}
void* moved(void* p, size_t had, size_t size, void* to) {
    if (!to) return nullptr;  // the block stays as it was
    std::memcpy(to, p, std::min(had, size));
    free_keeping_readable(p);
    return to;
}

}  // namespace

int memalign_cleared(void** out, size_t align, size_t size) {
    if (align == sizeof(void*) || align == alignof(std::max_align_t)) {  // any block of malloc's lies so, and calloc knows the blank ones
        void* const p = std::calloc(1, size);
        if (!p) return ENOMEM;
        *out = p;
        return 0;
    }
    void* p = nullptr;
    if (const int r = posix_memalign(&p, align, size)) return r;
    if (p) clear_new(p, size);
    *out = p;
    return 0;
}

void zone_blocks_off() { g_zone_blocks_off.store(true, std::memory_order_relaxed); }
void* zone_block_malloc(size_t size) {
    void* const p = large(size);
    return p ? p : std::malloc(size);
}
void* zone_block_calloc(size_t count, size_t size) {
    size_t n = 0;
    bool clean = false;
    if (!__builtin_mul_overflow(count, size, &n)) {
        if (void* const p = large(n, &clean)) {
            if (!clean) std::memset(p, 0, n);
            return p;
        }
    }
    return std::calloc(count, size);
}
void* zone_block_memalign(size_t align, size_t size) {
    if (align <= LargeBlocks::kUnit) {
        if (void* const p = large(size)) return p;
    }
    void* p = nullptr;
    return memalign_cleared(&p, std::max(align, sizeof(void*)), size) == 0 ? p : nullptr;
}
void* zone_block_realloc(void* p, size_t size) {
    if (!p) return zone_block_malloc(size);
    if (g_zone_blocks.ours(p)) {
        if (size == 0) {
            g_zone_blocks.give(p);
            return nullptr;
        }
        if (g_zone_blocks.resize(p, size)) return p;
        return moved(p, g_zone_blocks.size_of(p), size, zone_block_malloc(size));
    }
    if (void* const to = large(size)) return moved(p, malloc_usable_size(p), size, to);
    return realloc_keeping_readable(p, size);
}
size_t block_size(const void* p) {
    if (!p) return 0;
    return g_zone_blocks.ours(p) ? g_zone_blocks.size_of(p) : malloc_usable_size(const_cast<void*>(p));
}
size_t zone_blocks_trim() { return g_zone_blocks.address() ? g_zone_blocks.trim() : 0; }
ZoneBlocks zone_blocks_stats() {
    const LargeBlocks::Stats s = g_zone_blocks.stats();
    return {s.blocks, s.bytes, s.peak_blocks, s.peak_bytes, s.refused};
}

#if defined(__GLIBC__)
namespace {

struct Range {
    char* start;
    size_t bytes;
    int64_t freed_ns;
};

constexpr int64_t kKeepNs = 60'000'000'000;  // longer than an incremental GC cycle takes, even during a load
constexpr size_t kMostRanges = 4096;
constexpr size_t kIsMmapped = 2;  // glibc's IS_MMAPPED bit of a chunk's size

std::mutex g_mtx;
std::deque<Range>& kept() {
    static auto& q = *new std::deque<Range>;
    return q;
}

int64_t now_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec;
}

// glibc's chunk header is the two words before the pointer: prev_size, then the size with IS_MMAPPED set for a chunk
// that has a mapping of its own. That mapping starts prev_size bytes before the header and is prev_size + size long
// (malloc.c, munmap_chunk).
bool mapping_of(void* p, char** start, size_t* bytes) {
    const auto* header = static_cast<const size_t*>(p) - 2;
    if ((header[1] & kIsMmapped) == 0) return false;
    *start = reinterpret_cast<char*>(const_cast<size_t*>(header)) - header[0];
    *bytes = header[0] + (header[1] & ~size_t{7});
    return true;
}

void keep_readable(char* start, size_t bytes) {
    g_mapped_frees.fetch_add(1, std::memory_order_relaxed);
    void* r = mmap(start, bytes, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (r == MAP_FAILED) {  // mapped again already, by someone else
        g_refused_ranges.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (r != start) {  // a kernel before 4.17 takes the address as a hint only
        munmap(r, bytes);
        g_refused_ranges.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    g_kept_ranges.fetch_add(1, std::memory_order_relaxed);
    const int64_t now = now_ns();
    std::vector<Range> expired;
    {
        std::lock_guard lock(g_mtx);
        auto& q = kept();
        q.push_back({start, bytes, now});
        while (!q.empty() && (q.size() > kMostRanges || now - q.front().freed_ns > kKeepNs)) {
            expired.push_back(q.front());
            q.pop_front();
        }
    }
    for (const Range& e : expired) munmap(e.start, e.bytes);
}

}  // namespace

void free_keeping_readable(void* p) {
    if (g_zone_blocks.ours(p)) return g_zone_blocks.give(p);
    char* start = nullptr;
    size_t bytes = 0;
    if (!p || !mapping_of(p, &start, &bytes)) {
        std::free(p);
        return;
    }
    std::free(p);
    keep_readable(start, bytes);
}

void* realloc_keeping_readable(void* p, size_t size) {
    if (g_zone_blocks.ours(p)) return zone_block_realloc(p, size);
    char* start = nullptr;
    size_t bytes = 0;
    const bool mapped = p && mapping_of(p, &start, &bytes);
    void* r = std::realloc(p, size);
    if (!mapped || (!r && size)) return r;  // a failed realloc leaves the block as it was
    char* now_start = nullptr;
    size_t now_bytes = 0;
    if (r != p || !mapping_of(r, &now_start, &now_bytes)) {
        keep_readable(start, bytes);  // moved (mremap) or freed (size 0): the old range is gone
    } else if (now_start == start && now_bytes < bytes) {
        keep_readable(start + now_bytes, bytes - now_bytes);  // shrunk in place: its end is gone
    }
    return r;
}

size_t freed_ranges_kept() {
    std::lock_guard lock(g_mtx);
    return kept().size();
}

#else

void free_keeping_readable(void* p) {
    if (g_zone_blocks.ours(p)) return g_zone_blocks.give(p);
    std::free(p);
}
void* realloc_keeping_readable(void* p, size_t size) {
    return g_zone_blocks.ours(p) ? zone_block_realloc(p, size) : std::realloc(p, size);
}
size_t freed_ranges_kept() { return 0; }

#endif

}  // namespace machlator::darwin
