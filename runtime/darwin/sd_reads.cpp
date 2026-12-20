#include "sd_reads.hpp"

#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include "../core/logger.hpp"

namespace machlator::darwin {
namespace {

constexpr const char* kTag = "MLR_FS";
[[maybe_unused]] constexpr long long kMinFile = 32ll << 20;   // smaller files: the kernel's own read-ahead does well
constexpr long long kBlock = 64 << 10;       // least amount read at once
constexpr long long kSmall = 256 << 10;      // up to here a read goes before the large ones
constexpr long long kPart = 256 << 10;       // large reads go in parts of this size
constexpr int kSmallInARow = 8;              // then one part of a large read, so those always go on
[[maybe_unused]] constexpr unsigned kMmcMajor = 179;          // /dev/mmcblk*

struct Job {
    int fd;
    long long off, left;
    bool small, done = false;
};

struct Queue {
    std::mutex mtx;
    std::condition_variable work, finished;
    std::deque<Job*> small, large;
};

std::shared_mutex g_files_mtx;
std::unordered_map<FILE*, long long> g_files;  // ours -> size
std::atomic<size_t> g_file_count{0};
std::atomic<uint64_t> g_n_small{0}, g_n_large{0}, g_us_small{0}, g_us_large{0}, g_bytes{0}, g_cached{0};

// Never destroyed: the thread runs until the process ends.
Queue& queue() {
    static Queue* q = new Queue;
    return *q;
}

void read_loop() {
    pthread_setname_np(pthread_self(), "mlr-sd-reads");
    ::syscall(SYS_ioprio_set, 1 /* IOPRIO_WHO_PROCESS: this thread */, 0, 2 << 13 /* best effort, level 0 */);
    std::vector<char> scratch(static_cast<size_t>(kPart));
    Queue& q = queue();
    int in_a_row = 0;
    std::unique_lock lock(q.mtx);
    while (true) {
        q.work.wait(lock, [&] { return !q.small.empty() || !q.large.empty(); });
        const bool take_small = !q.small.empty() && (in_a_row < kSmallInARow || q.large.empty());
        std::deque<Job*>& from = take_small ? q.small : q.large;
        in_a_row = take_small ? in_a_row + 1 : 0;
        Job* j = from.front();
        from.pop_front();
        lock.unlock();
        const ssize_t r = ::pread(j->fd, scratch.data(), static_cast<size_t>(std::min(j->left, kPart)), j->off);
        lock.lock();
        if (r > 0) {
            j->off += r;
            j->left -= r;
            g_bytes.fetch_add(static_cast<uint64_t>(r), std::memory_order_relaxed);
        }
        if (r <= 0 || j->left <= 0) {  // an error or the end of the file: the game's own read reports it
            j->done = true;
            q.finished.notify_all();
        } else {
            from.push_back(j);
        }
    }
}

// True when the whole range is in the page cache. cachestat: Linux 6.5; where it is missing every range is read.
bool cached(int fd, long long off, long long len) {
    struct Range { uint64_t off, len; } range{static_cast<uint64_t>(off), static_cast<uint64_t>(len)};
    struct Stat { uint64_t cache, dirty, writeback, evicted, recently_evicted; } st{};
    if (::syscall(451 /* cachestat */, fd, &range, &st, 0) != 0) return false;
    static const long long page = ::sysconf(_SC_PAGESIZE);
    return st.cache >= static_cast<uint64_t>((off + len - 1) / page - off / page + 1);
}

void report(std::chrono::steady_clock::time_point now) {
    static std::atomic<int64_t> s_next{0};
    const int64_t t = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();
    int64_t next = s_next.load(std::memory_order_relaxed);
    if (t < next || !s_next.compare_exchange_strong(next, t + 20)) return;
    if (next == 0) return;
    const uint64_t ns = g_n_small.exchange(0), nl = g_n_large.exchange(0), us = g_us_small.exchange(0),
                   ul = g_us_large.exchange(0), b = g_bytes.exchange(0), c = g_cached.exchange(0);
    MLR_LOGI(kTag, "SD card reads: %llu small (wait %.1f ms each), %llu large (%.1f ms each), %.1f MiB read, %llu already in memory",
             static_cast<unsigned long long>(ns), ns ? us / 1000.0 / ns : 0.0, static_cast<unsigned long long>(nl),
             nl ? ul / 1000.0 / nl : 0.0, b / 1048576.0, static_cast<unsigned long long>(c));
}

long long size_of(FILE* f) {
    if (g_file_count.load(std::memory_order_acquire) == 0) return 0;
    std::shared_lock lock(g_files_mtx);
    const auto it = g_files.find(f);
    return it == g_files.end() ? 0 : it->second;
}

void fetch(FILE* f, long long size, long long off, long long len) {
    if (off < 0 || off >= size || len <= 0) return;
    static const long long page = ::sysconf(_SC_PAGESIZE);
    const long long from = off & ~(page - 1);
    const long long to = std::min(size, std::max(off + std::min(len, size - off), from + kBlock));
    const int fd = ::fileno(f);
    if (fd < 0) return;
    // What the game asked for decides: the rest of a block is only worth reading along with it.
    if (cached(fd, off, std::min(len, size - off))) {
        g_cached.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    static std::once_flag once;
    std::call_once(once, [] {
        std::thread(read_loop).detach();
        MLR_LOGI(kTag, "SD card reads: large files of the game on the card go through one queue, small reads first "
                       "(MLR_NO_SD_READS=1 turns this off)");
    });
    Job j{fd, from, to - from, to - from <= kSmall};
    const auto t0 = std::chrono::steady_clock::now();
    Queue& q = queue();
    {
        std::unique_lock lock(q.mtx);
        (j.small ? q.small : q.large).push_back(&j);
        q.work.notify_one();
        q.finished.wait(lock, [&] { return j.done; });
    }
    const auto t1 = std::chrono::steady_clock::now();
    const uint64_t us = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count());
    (j.small ? g_n_small : g_n_large).fetch_add(1, std::memory_order_relaxed);
    (j.small ? g_us_small : g_us_large).fetch_add(us, std::memory_order_relaxed);
    report(t1);
}

}  // namespace

void sd_reads_opened(FILE* f, const char* mode) {
#if defined(__ANDROID__)
    // Not on Android: an app sees its files through FUSE or dm-crypt, never on the card itself, and its seccomp filter
    // may kill the process on cachestat.
    (void)f;
    (void)mode;
    return;
#else
    static const bool s_off = [] { const char* e = std::getenv("MLR_NO_SD_READS"); return e && *e == '1'; }();
    if (s_off || !f || !mode || mode[0] != 'r' || std::strchr(mode, '+')) return;
    const int keep = errno;
    struct stat st {};
    const int fd = ::fileno(f);
    if (fd >= 0 && ::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= kMinFile && major(st.st_dev) == kMmcMajor) {
        // The kernel's read-ahead brought in twice what the game used; fetch() reads what is asked for instead.
        ::posix_fadvise(fd, 0, 0, POSIX_FADV_RANDOM);
        std::unique_lock lock(g_files_mtx);
        g_files[f] = st.st_size;
        g_file_count.store(g_files.size(), std::memory_order_release);
    }
    errno = keep;
#endif
}

void sd_reads_closed(FILE* f) {
    if (g_file_count.load(std::memory_order_acquire) == 0) return;
    std::unique_lock lock(g_files_mtx);
    if (g_files.erase(f)) g_file_count.store(g_files.size(), std::memory_order_release);
}

void sd_reads_before_fread(FILE* f, size_t bytes) {
    const long long size = size_of(f);
    if (size == 0 || bytes == 0) return;
    const int keep = errno;
    const long long at = ::ftello(f);
    if (at >= 0) fetch(f, size, at, static_cast<long long>(std::min<uint64_t>(bytes, static_cast<uint64_t>(size))));
    errno = keep;
}

void sd_reads_before_fseek(FILE* f, long long off, int whence) {
    const long long size = size_of(f);
    if (size == 0) return;
    const int keep = errno;
    if (whence == SEEK_CUR) {
        const long long at = ::ftello(f);
        off = at < 0 ? -1 : at + off;
    } else if (whence == SEEK_END) {
        off += size;
    }
    static const long long page = ::sysconf(_SC_PAGESIZE);
    if (off >= 0 && (off & (page - 1)) != 0) fetch(f, size, off & ~(page - 1), page);
    errno = keep;
}

}  // namespace machlator::darwin
