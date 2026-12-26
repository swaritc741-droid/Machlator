#pragma once

#include <cstdarg>
#include <cstdio>
#include <string>
#include <vector>

namespace machlator {

enum class LogLevel {
    Debug = 0,
    Info = 1,
    Warn = 2,
    Error = 3,
};

using LogSinkFn = void (*)(LogLevel level, const char* tag, const char* msg);

void set_log_sink(LogSinkFn sink);
void set_min_log_level(LogLevel level);
// The level set_min_log_level set (Info until then): lines below it are dropped before they are formatted.
LogLevel min_log_level();
bool enable_file_logging(const char* file_path, bool also_logcat = true);
void disable_file_logging();
int get_log_file_fd();
// Info / Warn / Debug lines are written by a background thread in batches (Error lines drain synchronously).
// flush_log() writes everything queued so far; call it before fsync(get_log_file_fd()) or _exit().
void flush_log();
// The phone restarted during the last game: in the first three minutes of this one every line is on the storage about 10 ms
// after it was logged, instead of a second, so the log's end shows what the phone was doing.
void keep_log_closely();
bool log_kept_closely();
// Returns once every line logged so far is on the storage.
void store_log();
// Crash-handler variant: never blocks on a lock the faulting thread may hold (lines may be lost then).
void flush_log_from_crash();
// Unbuffered write to the log file (crash handlers); call flush_log_from_crash() first to keep the order.
void write_raw_log(const char* data, size_t len);
// The translator's warnings for the shader this thread is lowering (tag "AIR2SPV"), collected so the caller can log
// one line per shader with its tag and dump the shader: a warning names the symptom but not the shader, and a run has
// thousands of shaders. air_warnings_begin() clears this thread's list; air_warnings_take() moves it out.
void air_warnings_begin();
std::vector<std::string> air_warnings_take();
// Copies up to `max_lines` most recent log lines (oldest first, '\n'-separated,
// each already truncated to a short single-line form) into `out`.
// Returns the number of bytes written (excluding the terminating NUL).
size_t get_recent_log_lines(char* out, size_t cap, int max_lines);
// True the first time `key` is passed in this run (thread-safe; keys are kept as 64-bit hashes, at most 65536). For
// Info lines of calls the game repeats with the same arguments all game long: each distinct one is logged once. Up to
// 0.1.57 supportsFamily:, sysctlbyname and pak opens wrote ~110 lines per second of gameplay (log 162639).
bool log_first_time(const char* key);
void log_msg(LogLevel level, const char* tag, const char* fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 3, 4)))
#endif
    ;

}  // namespace machlator

#define MLR_LOGD(tag, ...) ::machlator::log_msg(::machlator::LogLevel::Debug, (tag), __VA_ARGS__)
#define MLR_LOGI(tag, ...) ::machlator::log_msg(::machlator::LogLevel::Info, (tag), __VA_ARGS__)
// What is done next, in a log kept closely only: the line is on the storage before the thread goes on.
#define MLR_LOG_STEP(tag, ...) \
    do { \
        if (::machlator::log_kept_closely()) { \
            MLR_LOGI(tag, __VA_ARGS__); \
            ::machlator::store_log(); \
        } \
    } while (0)
#define MLR_LOGW(tag, ...) ::machlator::log_msg(::machlator::LogLevel::Warn, (tag), __VA_ARGS__)
#define MLR_LOGE(tag, ...) ::machlator::log_msg(::machlator::LogLevel::Error, (tag), __VA_ARGS__)
