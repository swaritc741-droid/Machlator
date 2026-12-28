// free_keeping_readable / realloc_keeping_readable (runtime/darwin/freed_memory.hpp): a freed block that glibc had mapped stays readable, as
// on macOS. memalign_cleared: a new block is blank, and a large one takes no memory before it is used. Built and run with glibc and
// with Android's C library by run_locale_and_blocks_test.py.
//
// Each case runs in a child process, so a read of an unmapped page fails that case instead of the test.
#include <malloc.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../../runtime/darwin/freed_memory.hpp"

using machlator::darwin::freed_ranges_kept;
using machlator::darwin::free_keeping_readable;
using machlator::darwin::memalign_cleared;
using machlator::darwin::realloc_keeping_readable;

static int g_bad = 0, g_n = 0;
static void check(bool ok, const char* what) {
    ++g_n;
    if (!ok) ++g_bad;
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
}

constexpr size_t kBlock = 256 << 10;  // DREDGE's Mono root

// Fills a fresh block, lets `release` take it, then reads every page of it. 0: all read as zero; 1: read, not blank.
static int child(void (*release)(void*)) {
    const pid_t pid = fork();
    if (pid == 0) {
        auto* p = static_cast<volatile unsigned char*>(std::malloc(kBlock));
        for (size_t i = 0; i < kBlock; i += 4096) p[i] = 1;
        release(const_cast<unsigned char*>(p));
        unsigned sum = 0;
        for (size_t i = 0; i < kBlock; i += 4096) sum += p[i];
        _exit(sum == 0 ? 0 : 1);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status);
}

static void moved_by_realloc(void* p) {
    // A page held right after the block's mapping (glibc's chunk header gives its end): mremap cannot grow it in place,
    // so the block moves and its old range goes.
    const auto* header = static_cast<const size_t*>(p) - 2;
    char* end = reinterpret_cast<char*>(const_cast<size_t*>(header)) + (header[1] & ~size_t{7});
    mmap(end, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    void* q = realloc_keeping_readable(p, 4u << 20);
    if (!q || q == p) _exit(3);
}

static long resident_kb() {
    long all = 0, resident = 0;
    if (std::FILE* f = std::fopen("/proc/self/statm", "r")) {
        if (std::fscanf(f, "%ld %ld", &all, &resident) != 2) resident = 0;
        std::fclose(f);
    }
    return resident * (::getpagesize() / 1024);
}

int main() {
#if !defined(__GLIBC__)
    mallopt(M_BIONIC_ZERO_INIT, 0);  // as Android's zygote does for every app
#else
    check(child(&std::free) < 0, "glibc's free unmaps a freed 256 KiB block (what the game's free must not do)");
#endif
    check(child(&free_keeping_readable) == 0, "free_keeping_readable: the freed block reads as blank memory");
    check(child(&moved_by_realloc) == 0, "realloc_keeping_readable: the old range of a moved block reads as blank memory");

    void* small = std::malloc(64);
    const size_t before = freed_ranges_kept();
    free_keeping_readable(small);
    check(freed_ranges_kept() == before, "free_keeping_readable of a small block keeps nothing");

    uint64_t frees_before = 0, kept_before = 0, refused_before = 0;
    darwin_freed_memory_stats(&frees_before, &kept_before, &refused_before);
    void* big = std::malloc(kBlock);
    free_keeping_readable(big);
#if defined(__GLIBC__)
    check(freed_ranges_kept() == before + 1, "free_keeping_readable of a mapped block keeps its range");
    uint64_t frees = 0, kept = 0, refused = 0;
    darwin_freed_memory_stats(&frees, &kept, &refused);
    check(frees == frees_before + 1 && kept == kept_before + 1 && refused == refused_before,
          "the run's counts: one mapped free, one range kept");
#endif

    void* grown = realloc_keeping_readable(nullptr, 100);
    grown = realloc_keeping_readable(grown, 200);
    check(grown != nullptr, "realloc_keeping_readable of a heap block");
    free_keeping_readable(grown);

    const auto blank = [](size_t align, size_t size) {
        bool all = true;
        for (int round = 0; round < 8; ++round) {
            void* p = nullptr;
            if (memalign_cleared(&p, align, size) != 0 || !p) return false;
            all &= reinterpret_cast<uintptr_t>(p) % align == 0;
            const auto* bytes = static_cast<const unsigned char*>(p);
            for (size_t i = 0; i < size; ++i) all &= bytes[i] == 0;
            // Every other time only a part of it is used: pages with old contents beside pages that never had any.
            std::memset(p, 0x20, round % 2 ? size : std::min(size, size / 3 + 100));
            free_keeping_readable(p);
        }
        return all;
    };
    void* used[2] = {};
    bool recycled = false;
    for (void*& p : used) {
        if (posix_memalign(&p, 16, 0x690) != 0) return 1;
        recycled = static_cast<const unsigned char*>(p)[0x628] == 0x20;
        std::memset(p, 0x20, 0x690);
        std::free(p);
    }
    check(recycled, "the system's posix_memalign returns a block with what its last owner wrote");
    check(blank(16, 0x690), "memalign_cleared: a small block is blank each time");
    check(blank(4096, 100000), "memalign_cleared: a page-aligned block is blank each time");
    check(blank(16, 4u << 20), "memalign_cleared: a block with its own mapping is blank each time");
    check(blank(64, 300001) && blank(4096, 5000003), "memalign_cleared: so is a large aligned one that ends inside a page");
    check(blank(8, 1) && blank(16, 0) && blank(256, 40), "memalign_cleared: and a very small one");
    for (const size_t align : {size_t{16}, size_t{64}, size_t{16384}}) {
        constexpr size_t kLarge = 128u << 20;
        void* p = nullptr;
        const long at_first = resident_kb();
        const bool made = memalign_cleared(&p, align, kLarge) == 0;
        const long grown_kb = resident_kb() - at_first;
        check(made && grown_kb < 4096, "memalign_cleared: 128 MiB nobody has used take less than 4 MiB");
        if (!made) continue;
        auto* bytes = static_cast<volatile unsigned char*>(p);
        for (const size_t at : {size_t{0}, kLarge / 2, kLarge - 1}) bytes[at] = 1;  // and the block is the program's to write, to its end
        free_keeping_readable(p);
    }
    void* untouched = &g_bad;
    check(memalign_cleared(&untouched, 3, 64) == 22 && memalign_cleared(&untouched, 4, 64) == 22 &&
              memalign_cleared(&untouched, 16, SIZE_MAX / 2) == 12 && untouched == &g_bad,
          "memalign_cleared: a bad alignment or size is refused and leaves the pointer alone");

    std::printf("%d/%d\n", g_n - g_bad, g_n);
    return g_bad ? 1 : 0;
}
