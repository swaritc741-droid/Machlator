// The game's unused memory in a file on storage: see cold_memory.hpp.

#include "cold_memory.hpp"

#include <fcntl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <map>
#include <mutex>
#include <thread>

#include "../core/logger.hpp"

#ifndef FALLOC_FL_KEEP_SIZE
#define FALLOC_FL_KEEP_SIZE 0x01
#endif
#ifndef FALLOC_FL_PUNCH_HOLE
#define FALLOC_FL_PUNCH_HOLE 0x02
#endif

namespace machlator::darwin::cold {
namespace {

constexpr const char* kTag = "MLR_COLD";
constexpr size_t kUnit = 256u << 10;    // looked at as a whole
constexpr size_t kLargest = 2u << 20;   // moved at once: a writer waits for one move at most
constexpr size_t kManyMappings = 20000, kTooManyMappings = 40000;  // the kernel's limit for a process is 65530

struct Piece {
    size_t len = 0;
    uint64_t off = 0;
};

Options g_options;
int g_file = -1, g_pagemap = -1;
uint64_t g_inode = 0;
size_t g_page = 4096;
bool g_direct = false;

std::mutex g_mtx;                      // one move, or the start or end of a change; a leaf but for the logger
bool g_looking = false;
std::vector<std::pair<uintptr_t, uintptr_t>> g_changed;  // since the look began (nothing is written down between looks)
int g_changing = 0;                    // changes under way
std::map<uintptr_t, Piece> g_pieces;   // start -> where it lies in the file
uint64_t g_end = 0;                    // of the file; offsets are not used again, their space is
uint64_t g_most = 0;
Stats g_stats;

// The stretch being moved, for the fault handler and the system calls: first page << 16 | pages, 0 = none.
std::atomic<uint64_t> g_moving{0};
std::atomic<int64_t> g_moved_at{0};    // when the last one ended (ns), 0 = never
std::atomic<uint64_t> g_waits{0};

struct alignas(64) Slot {
    std::atomic<bool> used{false};
    std::atomic<uintptr_t> lo{0}, hi{0};  // hi 0 = nothing announced
};
constexpr int kSlots = 128;
Slot g_slots[kSlots];

int64_t now_ns() {
    timespec t{};
    ::clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000LL + t.tv_nsec;
}
void nap(long ns) {
    timespec t{0, ns};
    ::nanosleep(&t, nullptr);
}

bool moving_touches(uintptr_t lo, uintptr_t hi) {
    const uint64_t m = g_moving.load(std::memory_order_seq_cst);
    if (!m) return false;
    const uintptr_t a = (m >> 16) * g_page, b = a + (m & 0xFFFF) * g_page;
    return lo < b && a < hi;
}

// The space of [lo, hi) of the file's pieces goes back to storage; the pieces go too if `gone`. g_mtx held.
void give_back(uintptr_t lo, uintptr_t hi, bool gone) {
    auto it = g_pieces.lower_bound(lo);
    if (it != g_pieces.begin()) {
        auto prev = std::prev(it);
        if (prev->first + prev->second.len > lo) it = prev;
    }
    while (it != g_pieces.end() && it->first < hi) {
        const uintptr_t start = it->first, end = start + it->second.len;
        const uint64_t off = it->second.off;
        const uintptr_t a = std::max(start, lo), b = std::min(end, hi);
        const uint64_t hole = off + (a - start);
        // Mapped still: the pages there read as zeros once the hole is made.
        if (::fallocate(g_file, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, static_cast<off_t>(hole), static_cast<off_t>(b - a)) != 0 &&
            !gone) {
            std::memset(reinterpret_cast<void*>(a), 0, b - a);
        }
        if (!gone) {
            ++it;
            continue;
        }
        g_stats.held -= b - a;
        it = g_pieces.erase(it);
        if (start < a) g_pieces[start] = Piece{a - start, off};
        if (b < end) it = g_pieces.emplace(b, Piece{end - b, off + (b - start)}).first;
    }
}

bool write_out(const uint8_t* p, size_t len, uint64_t off) {
    size_t done = 0;
    while (done < len) {
        const ssize_t n = ::pwrite(g_file, p + done, len - done, static_cast<off_t>(off + done));
        if (n > 0) {
            done += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EINVAL && g_direct) {  // this storage does not take it straight from memory
            g_direct = false;
            ::fcntl(g_file, F_SETFL, 0);
            MLR_LOGI(kTag, "Direct writes refused: through the page cache");
            continue;
        }
        MLR_LOGW(kTag, "Writing %zu KiB failed: errno %d", len >> 10, n < 0 ? errno : 0);
        return false;
    }
    if (!g_direct) ::sync_file_range(g_file, static_cast<off_t>(off), static_cast<off_t>(len), SYNC_FILE_RANGE_WRITE);
    return true;
}

enum class Moved { kYes, kPassedOver, kFailed };

Moved move(uintptr_t lo, size_t len, bool again) {
    std::lock_guard lock(g_mtx);
    const uintptr_t hi = lo + len;
    for (const auto& [a, b] : g_changed) {
        if (lo < b && a < hi) return Moved::kPassedOver;
    }
    const int64_t t0 = now_ns();
    auto* const p = reinterpret_cast<uint8_t*>(lo);
    void* const at = p;
    struct Announced {
        explicit Announced(uint64_t m) { g_moving.store(m, std::memory_order_seq_cst); }
        ~Announced() {
            g_moved_at.store(now_ns(), std::memory_order_seq_cst);
            g_moving.store(0, std::memory_order_seq_cst);
        }
    } announced((lo / g_page) << 16 | (len / g_page));
    for (const Slot& s : g_slots) {
        const uintptr_t b = s.hi.load(std::memory_order_seq_cst), a = s.lo.load(std::memory_order_seq_cst);
        if (b && lo < b && a < hi) return Moved::kPassedOver;  // a system call is about to write there: it is not unused
    }
    for (size_t i = 0; i < len; i += g_page) (void)*static_cast<volatile uint8_t*>(p + i);  // out of zram while it is open
    if (::mprotect(at, len, PROT_READ) != 0) return Moved::kFailed;
    const uint64_t off = g_end;
    if (!write_out(p, len, off) ||
        ::mmap(at, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED | MAP_NORESERVE, g_file, static_cast<off_t>(off)) == MAP_FAILED) {
        ::mprotect(at, len, PROT_READ | PROT_WRITE);
        return Moved::kFailed;
    }
    if (again) {
        give_back(lo, hi, true);
        g_stats.written_again += len;
    }
    g_end = off + len;
    // Neighbours in memory that are neighbours in the file are one mapping for the kernel, and one piece here.
    auto it = g_pieces.upper_bound(lo);
    auto prev = it == g_pieces.begin() ? g_pieces.end() : std::prev(it);
    if (prev != g_pieces.end() && prev->first + prev->second.len == lo && prev->second.off + prev->second.len == off) prev->second.len += len;
    else g_pieces[lo] = Piece{len, off};
    g_stats.held += len;
    g_stats.moved += len;
    ++g_stats.moves;
    const double ms = static_cast<double>(now_ns() - t0) * 1e-6;
    g_stats.longest_ms = std::max(g_stats.longest_ms, ms);
    g_stats.busy_ms += ms;
    return Moved::kYes;
}

struct Mapping {
    uintptr_t lo, hi;
    bool ours;  // of the file: what the game wrote there since is ordinary memory again
};

// The game's memory that can be written, anonymous or from the file; false when /proc/self/maps cannot be read.
bool read_mappings(const Ranges& game, std::vector<Mapping>& out, size_t& all) {
    FILE* f = std::fopen("/proc/self/maps", "re");
    if (!f) return false;
    char line[640];
    size_t g = 0;
    all = 0;
    while (std::fgets(line, sizeof(line), f)) {
        unsigned long lo = 0, hi = 0, off = 0, inode = 0;
        unsigned major = 0, minor = 0;
        char perms[8] = {};
        int name_at = 0;
        if (std::sscanf(line, "%lx-%lx %7s %lx %x:%x %lu %n", &lo, &hi, perms, &off, &major, &minor, &inode, &name_at) < 7) continue;
        ++all;
        if (std::strcmp(perms, "rw-p") != 0) continue;
        const bool ours = inode != 0 && inode == g_inode && name_at > 0 && std::strstr(line + name_at, kFileName);
        if (!ours && (inode != 0 || (name_at > 0 && line[name_at] == '['  && !std::strstr(line + name_at, "[anon:mlr_guest]")))) continue;
        while (g < game.size() && game[g].second <= lo) ++g;
        for (size_t i = g; i < game.size() && game[i].first < hi; ++i) {
            const uintptr_t a = std::max<uintptr_t>(lo, game[i].first), b = std::min<uintptr_t>(hi, game[i].second);
            if (a >= b) continue;
            if (!out.empty() && out.back().hi == a && out.back().ours == ours) out.back().hi = b;
            else out.push_back({a, b, ours});
        }
    }
    std::fclose(f);
    return true;
}

long read_kib(const char* path, const char* field) {
    FILE* f = std::fopen(path, "re");
    if (!f) return -1;
    char line[160];
    long v = -1;
    const size_t n = std::strlen(field);
    while (std::fgets(line, sizeof(line), f)) {
        if (std::strncmp(line, field, n) == 0 && std::sscanf(line + n, ": %ld", &v) == 1) break;
    }
    std::fclose(f);
    return v;
}

bool room_left(size_t len) {
    {
        std::lock_guard lock(g_mtx);
        if (g_stats.held + len > g_most) return false;
    }
    struct statvfs v {};
    return ::fstatvfs(g_file, &v) != 0 || static_cast<uint64_t>(v.f_bavail) * v.f_frsize > g_options.spare + len;
}

void run() {
    ::pthread_setname_np(::pthread_self(), "mlr-cold-memory");
    int64_t next_line = 0;
    uint64_t said = 0;
    long idle_ms = 250, swapped_then = 0;
    for (;;) {
        const long swapped = read_kib("/proc/self/status", "VmSwap"), available = read_kib("/proc/meminfo", "MemAvailable");
        const bool wanted = swapped >= static_cast<long>(g_options.swapped >> 10) && available >= 0 &&
                            available <= static_cast<long>(g_options.available >> 10);
        if (swapped > swapped_then + (128 << 10)) idle_ms = 250;  // more went out since: look again soon
        swapped_then = swapped;
        const uint64_t moved = wanted ? pass() : 0;
        const int64_t now = now_ns();
        const Stats s = stats();
        if (s.moved != said && now >= next_line) {
            next_line = now + 3000000000LL;
            said = s.moved;
            MLR_LOGI(kTag, "Unused memory on storage: %llu MiB now (%llu MiB moved in %llu goes, %.0f ms in all, the longest %.1f ms; "
                     "%llu MiB of it a second time; passed over %llu; writes that waited %llu) | swapped before this look %ld MiB, "
                     "now %ld MiB, MemAvailable %ld -> %ld MiB",
                     static_cast<unsigned long long>(s.held >> 20), static_cast<unsigned long long>(s.moved >> 20),
                     static_cast<unsigned long long>(s.moves), s.busy_ms, s.longest_ms, static_cast<unsigned long long>(s.written_again >> 20),
                     static_cast<unsigned long long>(s.passed_over), static_cast<unsigned long long>(s.waits), swapped >> 10,
                     read_kib("/proc/self/status", "VmSwap") >> 10, available >> 10, read_kib("/proc/meminfo", "MemAvailable") >> 10);
        }
        if (moved >= (64u << 20)) {
            idle_ms = 250;
            continue;
        }
        nap(idle_ms * 1000000L % 1000000000L);
        for (long s_left = idle_ms / 1000; s_left > 0; --s_left) ::sleep(1);
        if (wanted) idle_ms = std::min(idle_ms * 2, 8000L);
    }
}

}  // namespace

Stats stats() {
    std::lock_guard lock(g_mtx);
    Stats s = g_stats;
    s.waits = g_waits.load(std::memory_order_relaxed);
    return s;
}

bool start(Options o) {
    if (on()) return true;
    g_options = std::move(o);
    g_page = static_cast<size_t>(::getpagesize());
    g_pagemap = ::open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
    if (g_pagemap < 0) {
        // The files of a process that may not be dumped belong to root: an app's own process may change that for itself.
        const int first = errno;
        ::prctl(PR_SET_DUMPABLE, 1, 0, 0, 0);
        g_pagemap = ::open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
        MLR_LOGI(kTag, "/proc/self/pagemap: errno %d, after PR_SET_DUMPABLE %s", first, g_pagemap >= 0 ? "open" : "still closed");
    }
    if (g_pagemap < 0) {
        MLR_LOGW(kTag, "Unused memory stays in memory: nothing tells which pages are swapped out (errno %d)", errno);
        return false;
    }
    const std::string path = g_options.dir + "/" + kFileName;
    g_file = ::open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    struct stat st {};
    struct statvfs v {};
    if (g_file < 0 || ::fstat(g_file, &st) != 0 || ::fstatvfs(g_file, &v) != 0) {
        MLR_LOGW(kTag, "Unused memory stays in memory: no file in %s (errno %d)", g_options.dir.c_str(), errno);
        if (g_file >= 0) ::close(g_file);
        g_file = -1;
        return false;
    }
    ::unlink(path.c_str());  // its space is free again when the process ends, however it ends
    g_inode = st.st_ino;
    const uint64_t free_bytes = static_cast<uint64_t>(v.f_bavail) * v.f_frsize;
    g_most = free_bytes > g_options.spare ? std::min(g_options.most, free_bytes - g_options.spare) : 0;
    if (g_most < (256ULL << 20)) {
        MLR_LOGW(kTag, "Unused memory stays in memory: %llu MiB free on storage, %llu MiB of them are left alone",
                 static_cast<unsigned long long>(free_bytes >> 20), static_cast<unsigned long long>(g_options.spare >> 20));
        ::close(g_file);
        g_file = -1;
        return false;
    }
    g_direct = ::fcntl(g_file, F_SETFL, O_DIRECT) == 0;
    g_on.store(true, std::memory_order_release);
    MLR_LOGI(kTag, "Memory the game does not use goes to storage: at most %llu MiB (%llu MiB free), once %llu MiB of the game are "
             "swapped out and less than %llu MiB are left in the system; %s writes",
             static_cast<unsigned long long>(g_most >> 20), static_cast<unsigned long long>(free_bytes >> 20),
             static_cast<unsigned long long>(g_options.swapped >> 20), static_cast<unsigned long long>(g_options.available >> 20),
             g_direct ? "direct" : "buffered");
    if (g_options.own_thread) std::thread(run).detach();
    return true;
}

uint64_t pass() {
    if (!on()) return 0;
    // From here on every change is written down; one that is under way could still be missing from what is read below.
    for (int i = 0;; ++i) {
        {
            std::lock_guard lock(g_mtx);
            if (g_changing == 0) {
                g_looking = true;
                break;
            }
        }
        if (i == 200) return 0;
        nap(500000);
    }
    struct Looked {
        ~Looked() {
            std::lock_guard lock(g_mtx);
            g_looking = false;
            g_changed.clear();
        }
    } looked;
    std::vector<Mapping> maps;
    size_t all = 0;
    if (!read_mappings(g_options.game_memory(), maps, all) || all > kTooManyMappings) return 0;
    const size_t smallest = all > kManyMappings ? 4 * kUnit : kUnit;

    uint64_t moved = 0;
    std::vector<uint64_t> entries;
    const size_t pages = kUnit / g_page;
    for (const Mapping& m : maps) {
        uintptr_t lo = 0, hi = 0;  // the stretch found so far
        bool stop = false;
        const auto flush = [&] {
            const size_t len = hi - lo;
            if (len < smallest || stop) {
                lo = hi = 0;
                return;
            }
            if (!room_left(len)) {
                stop = true;
                return;
            }
            const Moved r = move(lo, len, m.ours);
            if (r == Moved::kYes) moved += len;
            else {
                std::lock_guard lock(g_mtx);
                if (r == Moved::kPassedOver) ++g_stats.passed_over;
                else if (++g_stats.refused >= 16) stop = true;
            }
            lo = hi = 0;
        };
        const uintptr_t first = (m.lo + kUnit - 1) & ~(kUnit - 1);
        for (uintptr_t at = first; at + kUnit <= m.hi && !stop;) {
            const size_t units = std::min<size_t>((m.hi - at) / kUnit, 64);
            entries.resize(units * pages);
            const auto bytes = static_cast<ssize_t>(entries.size() * 8);
            if (::pread(g_pagemap, entries.data(), static_cast<size_t>(bytes), static_cast<off_t>(at / g_page * 8)) != bytes) break;
            for (size_t u = 0; u < units && !stop; ++u, at += kUnit) {
                size_t swapped = 0, present = 0;
                for (size_t i = 0; i < pages; ++i) {
                    const uint64_t e = entries[u * pages + i];
                    if (e >> 62 & 1) ++swapped;
                    else if ((e >> 63 & 1) && !(e >> 61 & 1)) ++present;  // bit 61: a page of the file, no memory of the game's
                }
                const bool unused = swapped * 2 >= pages && swapped >= present * 3;
                if (unused && hi == at && hi - lo < kLargest) hi += kUnit;
                else {
                    if (hi > lo) flush();
                    if (unused && !stop) {
                        lo = at;
                        hi = at + kUnit;
                    }
                }
            }
        }
        if (hi > lo) flush();
        if (stop) break;
    }
    return moved;
}

void Change::begin(const void* addr, size_t len) {
    lo_ = reinterpret_cast<uintptr_t>(addr) & ~(g_page - 1);
    hi_ = (reinterpret_cast<uintptr_t>(addr) + len + g_page - 1) & ~(g_page - 1);
    std::lock_guard lock(g_mtx);
    if (g_looking) g_changed.emplace_back(lo_, hi_);
    ++g_changing;
}
void Change::end() {
    std::lock_guard lock(g_mtx);
    --g_changing;
}
void Change::give_back() {
    std::lock_guard lock(g_mtx);
    cold::give_back(lo_, hi_, true);
}

void forget_range(const void* addr, size_t len) {
    const uintptr_t lo = (reinterpret_cast<uintptr_t>(addr) + g_page - 1) & ~(g_page - 1);
    const uintptr_t hi = (reinterpret_cast<uintptr_t>(addr) + len) & ~(g_page - 1);
    if (lo >= hi) return;
    std::lock_guard lock(g_mtx);
    give_back(lo, hi, false);
}

void KernelWrite::begin(const void* buf, size_t len) {
    const auto lo = reinterpret_cast<uintptr_t>(buf);
    for (int i = 0; i < kSlots; ++i) {
        if (g_slots[i].used.load(std::memory_order_relaxed) || g_slots[i].used.exchange(true, std::memory_order_acquire)) continue;
        slot_ = i;
        break;
    }
    if (slot_ >= 0) {
        g_slots[slot_].lo.store(lo, std::memory_order_seq_cst);
        g_slots[slot_].hi.store(lo + len, std::memory_order_seq_cst);
    }
    // Either the move sees the slot, or this sees the move.
    while (moving_touches(lo, lo + len)) nap(100000);
}
void KernelWrite::end() {
    g_slots[slot_].hi.store(0, std::memory_order_seq_cst);
    g_slots[slot_].used.store(false, std::memory_order_release);
}

bool on_fault(const void* addr) {
    if (!on()) return false;
    const auto a = reinterpret_cast<uintptr_t>(addr);
    bool waited = false;
    while (moving_touches(a, a + 1)) {
        waited = true;
        nap(100000);
    }
    if (waited) {
        g_waits.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    // The move may have ended between the fault and here. Run again, but not for ever: the same thread with the same
    // address for the ninth time is a crash.
    const int64_t ended = g_moved_at.load(std::memory_order_seq_cst);
    if (ended == 0 || now_ns() - ended > 1000000000LL) return false;
    struct Last {
        std::atomic<uint64_t> who{0};
        std::atomic<uint32_t> times{0};
    };
    static Last s_last[256];
    const auto tid = static_cast<uint64_t>(::syscall(SYS_gettid));
    Last& l = s_last[tid & 255];
    const uint64_t who = tid << 48 ^ a;
    if (l.who.exchange(who, std::memory_order_relaxed) != who) l.times.store(0, std::memory_order_relaxed);
    return l.times.fetch_add(1, std::memory_order_relaxed) < 8;
}

}  // namespace machlator::darwin::cold
