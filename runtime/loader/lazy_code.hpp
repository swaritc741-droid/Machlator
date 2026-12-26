#pragma once

// A program's code that comes into memory when it is first used (MACHLATOR_LAZY_CODE=1; off by default).
//
// The loader copies an image's __TEXT into anonymous memory, all of it, because Android lets nobody execute a mapping of
// a file on shared storage. That copy stays for the whole run: 205 MiB for Assassin's Creed Shadows, 255 MiB for
// Resident Evil Village, 124 MiB for Path of Exile 2 (logs of 2026-12-22 / 24, "files read through file mappings"),
// although a game runs through a part of its code only. What it never runs still counts as the process's memory and,
// once the phone is short, as memory the kernel has to compress and keep.
//
// With the switch on, the whole chunks inside an image's __text section are not copied. Their addresses become a
// mapping, without access, of a file the kernel keeps in memory (memfd): a chunk nothing has touched takes no memory.
// The first instruction run or byte read in a chunk faults; the crash handler calls on_fault(), which reads the chunk
// from the program's file into that memory and opens it for reading and running, and the access runs again. From then
// on the chunk is memory like before (the kernel may compress it; it is never read from storage a second time).
// The chunk is filled through a second, short-lived mapping and only then opened, so no thread ever sees half of it.
//
// Two things the kernel does not turn into a fault, and whoever does them calls make_present() first:
//  - a change of the protection (mprotect) that gives access to such a range: the chunks not read yet would show zeros;
//  - a system call that reads from such a range (process_vm_readv, write): it gets EFAULT.
// Only __text is treated so, never the strings, constants and tables of __TEXT, which programs do hand to system calls.
//
// libc and atomics only: on_fault() and make_present() run in a signal handler.
// tests/test_metal_logic/lazy_code_test.cpp runs it on a PC.

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <atomic>

namespace machlator::loader::lazy_code {

constexpr size_t kChunkLeast = 16u << 10;  // a page of an arm64 Mach-O
constexpr size_t kLeastBytes = 4u << 20;   // a shorter stretch of code is copied as ever: not worth its mappings
constexpr int kMostRegions = 64;           // images; one more is copied as ever

enum : uint8_t { kAbsent = 0, kLoading = 1, kPresent = 2, kFailed = 3 };

struct Region {
    std::atomic<uintptr_t> start{0};  // 0 = no region; set last, cleared first
    uintptr_t end = 0;
    size_t chunk = 0;
    int memory = -1;          // the file in memory behind [start, end)
    int file = -1;            // the program's file
    uint64_t file_off = 0;    // of `start` in it
    uint8_t* state = nullptr;  // one byte a chunk (__atomic)
    size_t state_bytes = 0;    // of that mapping
    size_t chunks = 0;
    std::atomic<uint64_t> present{0}, waits{0}, failed{0}, load_ns{0}, longest_ns{0};
    // A fault in a chunk that is there already: where, and how often in a row (on_fault).
    std::atomic<uintptr_t> again_at{0};
    std::atomic<uint32_t> again_n{0};
};

inline Region g_regions[kMostRegions];
inline std::atomic<int> g_count{0};  // regions made so far (a removed one keeps its place, empty)
inline pthread_mutex_t g_add_mtx = PTHREAD_MUTEX_INITIALIZER;

struct Stats {
    int images = 0;
    uint64_t bytes = 0, present_bytes = 0, loads = 0, waits = 0, failed = 0, load_ns = 0, longest_ns = 0;
};

inline bool wanted() {
    static const bool on = [] {
        const char* v = getenv("MACHLATOR_LAZY_CODE");
        return v && v[0] == '1';
    }();
    return on;
}

inline size_t chunk_size(size_t page) { return page > kChunkLeast ? page : kChunkLeast; }

inline int64_t now_ns() {
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return static_cast<int64_t>(t.tv_sec) * 1'000'000'000LL + t.tv_nsec;
}

inline Region* find(uintptr_t a) {
    const int n = g_count.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i) {
        Region& r = g_regions[i];
        const uintptr_t s = r.start.load(std::memory_order_acquire);
        if (s != 0 && a >= s && a < r.end) return &r;
    }
    return nullptr;
}

// Chunk `i` of `r` is in memory and open when this returns true. Whoever comes first reads it; the others wait for that.
// No signal is taken meanwhile: a handler that ran into the same chunk on this thread would wait for itself.
inline bool load(Region& r, size_t i) {
    uint8_t s = __atomic_load_n(&r.state[i], __ATOMIC_ACQUIRE);
    for (;;) {
        if (s == kPresent) return true;
        if (s == kFailed) return false;
        if (s == kAbsent) {
            sigset_t all, old;
            sigfillset(&all);
            pthread_sigmask(SIG_BLOCK, &all, &old);
            if (!__atomic_compare_exchange_n(&r.state[i], &s, kLoading, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                pthread_sigmask(SIG_SETMASK, &old, nullptr);
                continue;
            }
            const int64_t t0 = now_ns();
            const uintptr_t at = r.start.load(std::memory_order_relaxed) + i * r.chunk;
            const off_t off = static_cast<off_t>(i * r.chunk);
            bool ok = false;
            void* tmp = mmap(nullptr, r.chunk, PROT_READ | PROT_WRITE, MAP_SHARED, r.memory, off);
            if (tmp != MAP_FAILED) {
                size_t done = 0;
                while (done < r.chunk) {
                    const ssize_t k = pread(r.file, static_cast<char*>(tmp) + done, r.chunk - done,
                                            static_cast<off_t>(r.file_off + i * r.chunk + done));
                    if (k > 0) {
                        done += static_cast<size_t>(k);
                    } else if (k < 0 && errno == EINTR) {
                        continue;
                    } else {
                        break;
                    }
                }
                munmap(tmp, r.chunk);
                ok = done == r.chunk && mprotect(reinterpret_cast<void*>(at), r.chunk, PROT_READ | PROT_EXEC) == 0;
            }
            if (ok) {
                // The kernel brings the instruction cache in line when it maps a page for running; this costs little.
                __builtin___clear_cache(reinterpret_cast<char*>(at), reinterpret_cast<char*>(at + r.chunk));
                r.present.fetch_add(1, std::memory_order_relaxed);
            } else {
                r.failed.fetch_add(1, std::memory_order_relaxed);
            }
            __atomic_store_n(&r.state[i], ok ? kPresent : kFailed, __ATOMIC_RELEASE);
            const uint64_t took = static_cast<uint64_t>(now_ns() - t0);
            r.load_ns.fetch_add(took, std::memory_order_relaxed);
            uint64_t longest = r.longest_ns.load(std::memory_order_relaxed);
            while (took > longest && !r.longest_ns.compare_exchange_weak(longest, took, std::memory_order_relaxed)) {
            }
            pthread_sigmask(SIG_SETMASK, &old, nullptr);
            return ok;
        }
        r.waits.fetch_add(1, std::memory_order_relaxed);
        do {
            sched_yield();
            s = __atomic_load_n(&r.state[i], __ATOMIC_ACQUIRE);
        } while (s == kLoading);
    }
}

// From the crash handler, on the faulting thread, for a fault at `addr` that the protection caused; `write`: the access
// was a write. True: the chunk is there now, the access runs again. False: not such code, or the access is one the code
// does not allow (a write: after the chunk came, the fault comes a second time and is a crash, as it would be without all
// this), or the chunk could not be read.
inline bool on_fault(const void* addr, bool write) {
    if (g_count.load(std::memory_order_acquire) == 0) return false;
    const auto a = reinterpret_cast<uintptr_t>(addr);
    Region* r = find(a);
    if (!r) return false;
    const size_t i = (a - r->start.load(std::memory_order_relaxed)) / r->chunk;
    if (__atomic_load_n(&r->state[i], __ATOMIC_ACQUIRE) == kPresent) {
        // Another thread put it there between the fault and now. A fault that keeps coming at one place is not that.
        if (write) return false;
        // (As many threads as begin in one function at the same moment may come here for one address, each once: the
        // limit is far above any pool of threads, and an access that can never succeed still ends within milliseconds.)
        if (r->again_at.exchange(a, std::memory_order_relaxed) == a) {
            if (r->again_n.fetch_add(1, std::memory_order_relaxed) >= 4096) return false;
        } else {
            r->again_n.store(0, std::memory_order_relaxed);
        }
        return true;
    }
    const int e = errno;
    const bool ok = load(*r, i);
    errno = e;
    return ok;
}

// For the crash report: `addr` lies in a chunk that could not be read from the program's file.
inline bool failed_at(const void* addr) {
    if (g_count.load(std::memory_order_acquire) == 0) return false;
    const auto a = reinterpret_cast<uintptr_t>(addr);
    const Region* r = find(a);
    return r && __atomic_load_n(&r->state[(a - r->start.load(std::memory_order_relaxed)) / r->chunk], __ATOMIC_ACQUIRE) == kFailed;
}

// Before the protection of [addr, addr + len) changes, and before a system call reads it: every chunk of such code in
// the range is there. Costs one look when no image has such code.
inline void make_present(const void* addr, size_t len) {
    const int n = g_count.load(std::memory_order_acquire);
    if (n == 0 || !addr || len == 0) return;
    const auto lo = reinterpret_cast<uintptr_t>(addr);
    const uintptr_t hi = lo + len;
    const int e = errno;
    for (int k = 0; k < n; ++k) {
        Region& r = g_regions[k];
        const uintptr_t s = r.start.load(std::memory_order_acquire);
        if (s == 0 || hi <= s || lo >= r.end) continue;
        const size_t first = ((lo > s ? lo : s) - s) / r.chunk;
        const size_t last = ((hi < r.end ? hi : r.end) - 1 - s) / r.chunk;
        for (size_t i = first; i <= last; ++i) {
            if (__atomic_load_n(&r.state[i], __ATOMIC_ACQUIRE) != kPresent) load(r, i);
        }
    }
    errno = e;
}

enum class Added {
    kLazy,    // the range is such code now: nothing of it is in memory, the caller copies nothing there
    kCopy,    // the range is writable anonymous memory, as before the call: the caller copies as ever
    kBroken,  // the range is gone and could not be put back (errno): the image cannot be loaded
};

// [at, at + len): whole chunks (chunk_size) inside memory the caller has mapped; it is replaced. `file`: the program's
// open file (a copy of the descriptor is kept), `file_off`: where the bytes of `at` lie in it.
inline Added add(uintptr_t at, size_t len, int file, uint64_t file_off, size_t page) {
    const size_t chunk = chunk_size(page);
    if (!wanted() || file < 0 || len < kLeastBytes || at % chunk != 0 || len % chunk != 0) return Added::kCopy;
#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif
    // 0x10 = MFD_EXEC (Linux 6.3): asked for where the kernel knows it, so that no setting of its own can refuse the
    // mapping for running later; an older kernel answers EINVAL and knows no such refusal.
    int memory = static_cast<int>(syscall(SYS_memfd_create, "mlr-code", MFD_CLOEXEC | 0x10U));
    if (memory < 0 && errno == EINVAL) memory = static_cast<int>(syscall(SYS_memfd_create, "mlr-code", MFD_CLOEXEC));
    if (memory < 0) return Added::kCopy;
    const size_t chunks = len / chunk;
    const size_t state_bytes = (chunks + page - 1) / page * page;
    void* state = MAP_FAILED;
    int own_file = -1;
    bool ok = ftruncate(memory, static_cast<off_t>(len)) == 0;
    if (ok) {
        // May this process run code from such memory at all, and fill it the way load() does? Asked on scratch mappings,
        // so that a "no" changes nothing: a refusal found at the first use of a chunk would be a crash.
        void* probe = mmap(nullptr, chunk, PROT_NONE, MAP_SHARED, memory, 0);
        ok = probe != MAP_FAILED && mprotect(probe, chunk, PROT_READ | PROT_EXEC) == 0;
        if (probe != MAP_FAILED) munmap(probe, chunk);
        void* fill = ok ? mmap(nullptr, chunk, PROT_READ | PROT_WRITE, MAP_SHARED, memory, 0) : MAP_FAILED;
        ok = fill != MAP_FAILED;
        if (ok) {
            *static_cast<volatile char*>(fill) = 0;  // a page of zeros, which the first chunk's bytes replace later
            munmap(fill, chunk);
        }
    }
    if (ok) {
        state = mmap(nullptr, state_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);  // zeros: kAbsent
        own_file = fcntl(file, F_DUPFD_CLOEXEC, 0);
        char first = 0;  // the file is read through the kept descriptor, at its last byte too
        ok = state != MAP_FAILED && own_file >= 0 && pread(own_file, &first, 1, static_cast<off_t>(file_off)) == 1 &&
             pread(own_file, &first, 1, static_cast<off_t>(file_off + len - 1)) == 1;
    }
    Added result = Added::kCopy;
    if (ok) {
        pthread_mutex_lock(&g_add_mtx);
        const int n = g_count.load(std::memory_order_relaxed);
        if (n < kMostRegions) {
            if (mmap(reinterpret_cast<void*>(at), len, PROT_NONE, MAP_SHARED | MAP_FIXED, memory, 0) ==
                reinterpret_cast<void*>(at)) {
                Region& r = g_regions[n];
                r.end = at + len;
                r.chunk = chunk;
                r.memory = memory;
                r.file = own_file;
                r.file_off = file_off;
                r.state = static_cast<uint8_t*>(state);
                r.state_bytes = state_bytes;
                r.chunks = chunks;
                r.start.store(at, std::memory_order_release);
                g_count.store(n + 1, std::memory_order_release);
                result = Added::kLazy;
            } else {
                // A failed fixed mapping may have taken the caller's pages away already: ordinary ones go back.
                const int map_errno = errno;
                void* back = mmap(reinterpret_cast<void*>(at), len, PROT_READ | PROT_WRITE,
                                  MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
                if (back != reinterpret_cast<void*>(at)) result = Added::kBroken;
                else errno = map_errno;
            }
        }
        pthread_mutex_unlock(&g_add_mtx);
    }
    if (result != Added::kLazy) {
        const int e = errno;
        if (state != MAP_FAILED) munmap(state, state_bytes);
        if (own_file >= 0) close(own_file);
        close(memory);
        errno = e;
        return result;
    }
    // The file's pages on their way into the kernel's cache, as the copy of the whole segment brought them: a chunk
    // read later comes from there and not from storage. A hint: the kernel drops them again when it needs the memory.
    posix_fadvise(own_file, static_cast<off_t>(file_off), static_cast<off_t>(len), POSIX_FADV_WILLNEED);
    return result;
}

// The image over [lo, lo + len) is unmapped by the caller right after this (a library that failed to load): its code is
// no such code any more. Not for images a thread may still run.
inline void remove(uintptr_t lo, size_t len) {
    if (g_count.load(std::memory_order_acquire) == 0) return;
    pthread_mutex_lock(&g_add_mtx);
    const int n = g_count.load(std::memory_order_relaxed);
    for (int k = 0; k < n; ++k) {
        Region& r = g_regions[k];
        const uintptr_t s = r.start.load(std::memory_order_relaxed);
        if (s == 0 || s < lo || r.end > lo + len) continue;
        r.start.store(0, std::memory_order_release);
        close(r.memory);
        close(r.file);
        munmap(r.state, r.state_bytes);
        r.memory = r.file = -1;
        r.state = nullptr;
    }
    pthread_mutex_unlock(&g_add_mtx);
}

inline Stats stats() {
    Stats st;
    const int n = g_count.load(std::memory_order_acquire);
    for (int k = 0; k < n; ++k) {
        const Region& r = g_regions[k];
        const uintptr_t s = r.start.load(std::memory_order_acquire);
        if (s == 0) continue;
        ++st.images;
        st.bytes += r.end - s;
        const uint64_t present = r.present.load(std::memory_order_relaxed);
        st.present_bytes += present * r.chunk;
        st.loads += present;
        st.waits += r.waits.load(std::memory_order_relaxed);
        st.failed += r.failed.load(std::memory_order_relaxed);
        st.load_ns += r.load_ns.load(std::memory_order_relaxed);
        const uint64_t longest = r.longest_ns.load(std::memory_order_relaxed);
        if (longest > st.longest_ns) st.longest_ns = longest;
    }
    return st;
}

}  // namespace machlator::loader::lazy_code
