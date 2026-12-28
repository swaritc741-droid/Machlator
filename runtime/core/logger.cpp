#include "logger.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <mutex>
#include <new>
#include <pthread.h>
#include <string>
#include <thread>
#include <unistd.h>
#include <unordered_set>
#include <utility>

#ifdef __ANDROID__
#include <android/log.h>
#endif

namespace machlator {
namespace {

// The writer thread, and every other thread that logs, goes on while the process ends and its static destructors run. So
// nothing they use here is ever destroyed: Bionic ends a program that locks a destroyed mutex ("pthread_mutex_lock called on a
// destroyed mutex"), and a program that had ended itself in good order looked like a crash (about one end in a hundred).
template <typename T>
union Kept {
    T v;
    constexpr Kept() : v() {}
    ~Kept() {}
};
constinit Kept<std::mutex> k_log_mutex, k_recent_mutex, k_q_mtx, k_write_mtx;
Kept<std::string> k_early, k_q_file, k_q_logcat;

std::mutex& g_log_mutex = k_log_mutex.v;
LogSinkFn g_custom_sink = nullptr;
std::atomic<LogLevel> g_min_level{LogLevel::Info};  // read by every log_msg call, without a lock
std::atomic<int> g_log_fd{-1};
bool g_also_logcat = true;

// Lines logged before the run's first log file is open, with the time they were logged: they go to the top of that file.
// Until 0.5.29 they reached logcat only, so how the previous game process ended was missing from the log of every game
// whose start took longer than the launcher needed to find that out (all of Dead Island 2's). Guarded by g_log_mutex.
constexpr size_t kEarlyBytes = 64 * 1024;
std::string& g_early = k_early.v;
bool g_file_was_open = false;

// Small ring of recent lines for the on-screen overlay (independent of the file sink).
constexpr int kRecentLines = 16;
constexpr size_t kRecentLineLen = 192;
std::mutex& g_recent_mutex = k_recent_mutex.v;
char g_recent[kRecentLines][kRecentLineLen];
uint64_t g_recent_count = 0;

void push_recent_line(LogLevel level, const char* tag, const char* msg) {
    char line[kRecentLineLen];
    int n = std::snprintf(line, sizeof(line), "%c/%s: %s",
                          "DIWE"[static_cast<int>(level) & 3], tag ? tag : "MLR", msg ? msg : "");
    if (n < 0) return;
    for (char* p = line; *p; ++p) {
        if (*p == '\n' || *p == '\r' || *p == '\t') *p = ' ';
    }
    std::lock_guard lock(g_recent_mutex);
    std::memcpy(g_recent[g_recent_count % kRecentLines], line, sizeof(line));
    ++g_recent_count;
}

const char* level_str(LogLevel level) {
    switch (level) {
        case LogLevel::Debug: return "D";
        case LogLevel::Info: return "I";
        case LogLevel::Warn: return "W";
        case LogLevel::Error: return "E";
    }
    return "?";
}

void write_all_fd(int fd, const char* data, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = ::write(fd, data + off, len - off);
        if (n < 0 && errno == EINTR) continue;  // the frame-stall sampler signals every thread
        if (n <= 0) break;
        off += static_cast<size_t>(n);
    }
}

// "YYYY-MM-DD HH:MM:SS" of the current second is cached per thread: localtime_r (time zone lookup) once a second
// instead of on every line.
void format_timestamp(char* out, size_t cap) {
    using namespace std::chrono;
    auto now = system_clock::now();
    auto ms = duration_cast<milliseconds>(now.time_since_epoch()) % 1000;
    std::time_t tt = system_clock::to_time_t(now);
    thread_local std::time_t t_sec = -1;
    thread_local char t_prefix[24];
    if (tt != t_sec) {
        std::tm tm_val{};
        localtime_r(&tt, &tm_val);
        std::snprintf(t_prefix, sizeof(t_prefix), "%04d-%02d-%02d %02d:%02d:%02d", tm_val.tm_year + 1900,
                      tm_val.tm_mon + 1, tm_val.tm_mday, tm_val.tm_hour, tm_val.tm_min, tm_val.tm_sec);
        t_sec = tt;
    }
    std::snprintf(out, cap, "%s.%03lld", t_prefix, static_cast<long long>(ms.count()));
}

#ifdef __ANDROID__
int logcat_prio(LogLevel level) {
    switch (level) {
        case LogLevel::Debug: return ANDROID_LOG_DEBUG;
        case LogLevel::Info: return ANDROID_LOG_INFO;
        case LogLevel::Warn: return ANDROID_LOG_WARN;
        case LogLevel::Error: return ANDROID_LOG_ERROR;
    }
    return ANDROID_LOG_INFO;
}
#endif

// --- Asynchronous output -------------------------------------------------------------------------
// log_msg used to write() every line to the file and __android_log_print it on the calling thread (render and
// encoder threads included). Lines are now appended to a queue that a writer thread empties in batches (one write()
// per batch). Error lines drain the queue on the calling thread before returning, so an error followed by a crash
// is on disk; the crash handler and exit paths call flush_log().
//
// Queue layout: g_q_file holds the finished file lines; g_q_logcat holds logcat records
// [level byte][tag]\0[message]\0. g_write_mtx serialises draining (batches reach the file in queue order).
std::mutex& g_q_mtx = k_q_mtx.v;
// Never destroyed: the writer waits on it while the process ends. Made when first asked for: another file's static
// initialiser may log before this file's own initialisers have run.
std::condition_variable& queue_cv() {
    static auto& cv = *new std::condition_variable;
    return cv;
}
std::string& g_q_file = k_q_file.v;      // guarded by g_q_mtx
std::string& g_q_logcat = k_q_logcat.v;  // guarded by g_q_mtx
bool g_writer_idle = false;  // guarded by g_q_mtx: the writer sleeps until a line comes
std::mutex& g_write_mtx = k_write_mtx.v;
std::atomic<bool> g_writing{false};  // a drained batch is being written (flush_log_from_crash waits for it)
std::once_flag g_writer_once;
constexpr size_t kQueueWakeBytes = 64 * 1024;          // wake the writer early above this
constexpr size_t kQueueSyncBytes = 4 * 1024 * 1024;    // producers drain themselves above this (writer stalled)

// When what is written also goes to the storage. A phone that restarts by itself (a fault in the GPU's kernel driver, or no
// memory left) loses what the system still held: both logs of issue 178 ended in zeros a quarter of a second after the game's
// start. So the writer asks for it once a second in the first three minutes, where such restarts were seen, and every ten
// seconds after that; not without new lines.
std::atomic<bool> g_unsynced{false};
constexpr std::chrono::seconds kSyncEvery{1}, kSyncEveryLater{10}, kSyncOftenFor{180};
std::atomic<bool> g_closely{false};  // keep_log_closely()

// No lock of the logger is held meanwhile: the storage may take long, and the crash handler does not wait for one.
void sync_file() {
    int fd = -1;
    {
        std::lock_guard wlock(g_write_mtx);  // the file is not closed meanwhile
        if (const int log = g_log_fd.load(std::memory_order_acquire); log >= 0) fd = ::fcntl(log, F_DUPFD_CLOEXEC, 0);
    }
    if (fd < 0) return;
    ::fdatasync(fd);
    ::close(fd);
}

void write_batch(const std::string& file, const std::string& logcat, int fd) {
    if (fd >= 0 && !file.empty()) {
        write_all_fd(fd, file.data(), file.size());
        g_unsynced.store(true, std::memory_order_relaxed);
    }
#ifdef __ANDROID__
    for (size_t p = 0; p < logcat.size();) {
        const int prio = logcat_prio(static_cast<LogLevel>(logcat[p]));
        const char* tag = logcat.data() + p + 1;
        const char* msg = tag + std::strlen(tag) + 1;
        __android_log_print(prio, tag, "%s", msg);
        p = static_cast<size_t>(msg - logcat.data()) + std::strlen(msg) + 1;
    }
#else
    (void)logcat;
#endif
}

// Writes everything queued so far (caller must not hold g_q_mtx).
void drain_queue() {
    std::lock_guard wlock(g_write_mtx);
    std::string file, logcat;
    {
        std::lock_guard qlock(g_q_mtx);
        if (g_q_file.empty() && g_q_logcat.empty()) return;
        file.swap(g_q_file);
        logcat.swap(g_q_logcat);
    }
    g_writing.store(true, std::memory_order_release);
    write_batch(file, logcat, g_log_fd.load(std::memory_order_acquire));
    g_writing.store(false, std::memory_order_release);
}

// While lines come, the queue is written every 100 ms. After 100 ms without one the writer sleeps until the next line, and
// writes that one 100 ms later like any other: a game that logs nothing wakes no thread (10 times a second until 0.5.89).
// It does not sleep on right after a batch, so a steady log costs the threads that write it no wake-up call. Lines not yet on
// the storage wake it once more, when their time has come.
void writer_main() {
    pthread_setname_np(pthread_self(), "mlr-log");
    using Clock = std::chrono::steady_clock;
    std::condition_variable& cv = queue_cv();
    const auto queued = []() -> size_t { return g_q_file.size() + g_q_logcat.size(); };
    const Clock::time_point start = Clock::now();
    Clock::time_point next_sync = start;
    const auto closely = [&] { return g_closely.load(std::memory_order_relaxed) && Clock::now() - start < kSyncOftenFor; };
    const auto sync_if_due = [&] {
        const Clock::time_point now = Clock::now();
        if ((now < next_sync && !closely()) || !g_unsynced.exchange(false, std::memory_order_relaxed)) return;
        sync_file();
        next_sync = Clock::now() + (now - start < kSyncOftenFor ? kSyncEvery : kSyncEveryLater);
    };
    for (;;) {
        {
            std::unique_lock lock(g_q_mtx);
            cv.wait_for(lock, std::chrono::milliseconds(closely() ? 10 : 100), [&] { return queued() >= kQueueWakeBytes; });
            if (queued() == 0) {
                g_writer_idle = true;
                const auto woken = [] { return !g_writer_idle; };
                if (!g_unsynced.load(std::memory_order_relaxed)) {
                    cv.wait(lock, woken);
                } else if (closely() || !cv.wait_until(lock, next_sync, woken)) {
                    g_writer_idle = false;
                    lock.unlock();
                    sync_if_due();
                }
                continue;
            }
        }
        drain_queue();
        sync_if_due();
    }
}

void start_writer() {
    std::call_once(g_writer_once, [] {
        std::thread(writer_main).detach();
        std::atexit([] { flush_log(); });  // std::exit (guest exit()) skips nothing queued
    });
}

}  // namespace

void flush_log() { drain_queue(); }

void keep_log_closely() { g_closely.store(true, std::memory_order_relaxed); }

bool log_kept_closely() { return g_closely.load(std::memory_order_relaxed); }

void store_log() {
    drain_queue();
    g_unsynced.store(false, std::memory_order_relaxed);
    sync_file();
}

void flush_log_from_crash() {
    // The crashed thread may hold a logger lock (fault inside the logger): never block on one. A batch the writer
    // thread already took is given a moment to reach the file.
    for (int i = 0; i < 200 && g_writing.load(std::memory_order_acquire); ++i) ::usleep(1000);
    if (!g_write_mtx.try_lock()) return;
    // The taken batch is never destroyed: free() is not async-signal-safe (the fault may be inside the allocator)
    // and the process is ending. Logcat records stay queued (the crash path writes the file only).
    alignas(std::string) static unsigned char batch_storage[sizeof(std::string)];
    auto* file = new (batch_storage) std::string();
    if (g_q_mtx.try_lock()) {
        file->swap(g_q_file);
        g_q_mtx.unlock();
    }
    if (const int fd = g_log_fd.load(std::memory_order_acquire); fd >= 0 && !file->empty()) {
        write_all_fd(fd, file->data(), file->size());
    }
    g_write_mtx.unlock();
}

void set_log_sink(LogSinkFn sink) {
    std::lock_guard lock(g_log_mutex);
    g_custom_sink = sink;
}

void set_min_log_level(LogLevel level) { g_min_level.store(level, std::memory_order_relaxed); }

LogLevel min_log_level() { return g_min_level.load(std::memory_order_relaxed); }

bool enable_file_logging(const char* file_path, bool also_logcat) {
    if (!file_path || !*file_path) return false;
    int fd = ::open(file_path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) return false;
    drain_queue();  // queued lines belong to the previous file
    std::lock_guard wlock(g_write_mtx);  // no batch is being written to the fd closed below
    std::lock_guard lock(g_log_mutex);
    int old_fd = g_log_fd.exchange(fd, std::memory_order_acq_rel);
    if (old_fd >= 0) ::close(old_fd);
    g_also_logcat = also_logcat;
    if (!g_file_was_open) {
        g_file_was_open = true;
        write_all_fd(fd, g_early.data(), g_early.size());
        std::string().swap(g_early);
    }
    return true;
}

void disable_file_logging() {
    drain_queue();
    std::lock_guard wlock(g_write_mtx);
    std::lock_guard lock(g_log_mutex);
    int old_fd = g_log_fd.exchange(-1, std::memory_order_acq_rel);
    if (old_fd >= 0) ::close(old_fd);
}

int get_log_file_fd() {
    return g_log_fd.load(std::memory_order_acquire);
}

void write_raw_log(const char* data, size_t len) {
    if (!data || len == 0) return;
    int fd = g_log_fd.load(std::memory_order_acquire);
    if (fd >= 0) {
        write_all_fd(fd, data, len);
    }
}

size_t get_recent_log_lines(char* out, size_t cap, int max_lines) {
    if (!out || cap == 0) return 0;
    out[0] = '\0';
    if (max_lines <= 0) return 0;
    if (max_lines > kRecentLines) max_lines = kRecentLines;
    std::lock_guard lock(g_recent_mutex);
    uint64_t total = g_recent_count;
    uint64_t n = total < static_cast<uint64_t>(max_lines) ? total : static_cast<uint64_t>(max_lines);
    size_t off = 0;
    for (uint64_t i = total - n; i < total; ++i) {
        const char* src = g_recent[i % kRecentLines];
        size_t len = std::strlen(src);
        if (off + len + 2 > cap) break;
        if (off > 0) out[off++] = '\n';
        std::memcpy(out + off, src, len);
        off += len;
    }
    out[off] = '\0';
    return off;
}

bool log_first_time(const char* key) {
    if (!key) return false;
    uint64_t h = 0xcbf29ce484222325ULL;
    for (const char* p = key; *p; ++p) h = (h ^ static_cast<uint8_t>(*p)) * 0x100000001b3ULL;
    static auto& s_mtx = *new std::mutex;
    static auto& s_seen = *new std::unordered_set<uint64_t>;
    std::lock_guard lock(s_mtx);
    if (s_seen.size() >= 65536) return false;
    return s_seen.insert(h).second;
}

// --- The translator's warnings of the shader this thread lowers (logger.hpp) -----------------------------------
namespace {
// Per thread: the AIR2SPV warnings logged since air_warnings_begin(). Deduped by text, capped so a pathological shader
// cannot grow it without bound.
thread_local std::vector<std::string> t_air_warnings;

void note_air_warning(const char* text) {
    if (!text || !*text) return;
    auto& v = t_air_warnings;
    if (v.size() >= 64) return;
    for (const std::string& s : v) {
        if (s == text) return;
    }
    v.emplace_back(text, std::min(std::strlen(text), static_cast<size_t>(300)));
}
}  // namespace

void air_warnings_begin() { t_air_warnings.clear(); }

std::vector<std::string> air_warnings_take() {
    std::vector<std::string> out;
    out.swap(t_air_warnings);
    return out;
}

void log_msg(LogLevel level, const char* tag, const char* fmt, ...) {
    // The translator's warnings are collected for the shader this thread lowers (air_warnings_take), even when the log
    // level would drop the line: the caller logs one line per shader with its tag.
    const bool air_warn = level == LogLevel::Warn && tag && std::strcmp(tag, "AIR2SPV") == 0;
    char air_buf[2048];
    if (air_warn) {
        va_list air_args;
        va_start(air_args, fmt);
        std::vsnprintf(air_buf, sizeof(air_buf), fmt, air_args);
        va_end(air_args);
        note_air_warning(air_buf);
    }
    if (static_cast<int>(level) < static_cast<int>(g_min_level.load(std::memory_order_relaxed))) {
        return;
    }
    char buf[2048];
    buf[0] = '\0';  // a format error (vsnprintf < 0) logs an empty line, not stack bytes
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);

    push_recent_line(level, tag, buf);

    LogSinkFn sink = nullptr;
    int fd = -1;
    bool logcat = true;
    bool early = false;
    {
        std::lock_guard lock(g_log_mutex);
        sink = g_custom_sink;
        fd = g_log_fd.load(std::memory_order_relaxed);
        logcat = g_also_logcat;
        early = !g_file_was_open;
    }

    char line[2304];
    size_t line_len = 0;
    if (fd >= 0 || early) {
        char ts[32];
        format_timestamp(ts, sizeof(ts));
        int n = std::snprintf(line, sizeof(line), "[%s] [%s/%s] %s\n",
                              ts, level_str(level), tag ? tag : "MLR", buf);
        if (n > 0) {
            line_len = static_cast<size_t>(n < static_cast<int>(sizeof(line)) ? n : static_cast<int>(sizeof(line)) - 1);
            line[line_len - 1] = '\n';  // a truncated line still ends the line
        }
    }
    if (early && line_len > 0) {
        std::lock_guard lock(g_log_mutex);
        if (!g_file_was_open) {  // else the file was opened meanwhile: queued like any other line
            if (g_early.size() + line_len <= kEarlyBytes) g_early.append(line, line_len);
            line_len = 0;
        }
    }
#ifdef __ANDROID__
    const bool to_logcat = logcat && !sink;
#else
    const bool to_logcat = false;
    if (!sink) std::fprintf(stderr, "[%s/%s] %s\n", level_str(level), tag ? tag : "MLR", buf);
#endif

    if (line_len > 0 || to_logcat) {
        start_writer();
        size_t queued = 0;
        bool wake = false;
        {
            std::lock_guard qlock(g_q_mtx);
            wake = std::exchange(g_writer_idle, false);
            g_q_file.append(line, line_len);
            if (to_logcat) {
                g_q_logcat.push_back(static_cast<char>(level));
                g_q_logcat.append(tag ? tag : "MLR");
                g_q_logcat.push_back('\0');
                g_q_logcat.append(buf);
                g_q_logcat.push_back('\0');
            }
            queued = g_q_file.size() + g_q_logcat.size();
        }
        if (wake || queued >= kQueueWakeBytes) queue_cv().notify_one();
        if (level == LogLevel::Error || queued >= kQueueSyncBytes) drain_queue();
    }

    if (sink) sink(level, tag, buf);
}

}  // namespace machlator
