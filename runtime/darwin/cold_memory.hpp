#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "../core/memory_fault_hook.hpp"

// The game's memory that lies unused goes to a file on the phone's storage (MACHLATOR_COLD_MEMORY=1).
//
// A Mac writes such memory to its disk. Android has no swap on storage: what the kernel takes out of memory it compresses
// and keeps in memory (zram), so a game that fills 7 GB still needs most of them, and the phone's memory manager ends it
// (Rust, 2026-12-23: 3.0 GB in memory + 4.1 GB in zram + 2.5 GB of the GPU's on a phone with 12 GB).
//
// What the kernel has already put into zram has not been used for a while. A thread here finds stretches of the game's
// anonymous memory that are mostly there, writes each to a file and maps the file in its place, privately: a page read
// again comes from the file, a page written again becomes ordinary memory, and nothing is written to storage twice unless
// it lay unused twice. While a stretch moves (a few milliseconds) it can be read but not written: a thread that writes
// waits in the crash handler (on_fault), and a system call that would write there is announced first (KernelWrite), as the
// kernel gives it EFAULT instead of a fault.
namespace machlator::darwin {
// Starts it for this process's game, with the file in `dir` (darwin_memory.cpp, which knows the game's own mappings).
void start_cold_memory(const std::string& dir);
}  // namespace machlator::darwin

namespace machlator::darwin::cold {

using Ranges = std::vector<std::pair<uintptr_t, uintptr_t>>;  // [first, second), by address

struct Options {
    std::string dir;                      // where the file goes: the app's own storage (it has no name once it is open)
    std::function<Ranges()> game_memory;  // the anonymous memory the game has mapped itself
    uint64_t swapped = 256ULL << 20;      // nothing moves before this much of the process is swapped out
    uint64_t available = 3ULL << 30;      // nor while the system has more than this left
    uint64_t most = 12ULL << 30;          // the largest the file gets
    uint64_t spare = 4ULL << 30;          // storage that stays free
    bool own_thread = true;               // false: only pass() moves anything (tests)
};

// False (and why, in the log) when the file or the kernel's page list is not to be had: everything stays as it was.
bool start(Options o);
inline std::atomic<bool> g_on{false};
inline bool on() { return g_on.load(std::memory_order_acquire); }  // off, the calls below cost this look and no more

// One look through the game's memory: the bytes moved.
uint64_t pass();

// Around every call that changes the mapping, the protection or the contents of the game's pages as a whole (munmap,
// mprotect, a fixed mmap, madvise that drops pages): no move of that range runs or starts until the next look.
class Change {
public:
    Change(const void* addr, size_t len) {
        if (on() && len) begin(addr, len);
    }
    ~Change() {
        if (hi_) end();
    }
    Change(const Change&) = delete;
    Change& operator=(const Change&) = delete;
    // The range is gone (or something else is mapped there): its place in the file is given back.
    void unmapped() {
        if (hi_) give_back();
    }

private:
    void begin(const void* addr, size_t len);
    void end();
    void give_back();
    uintptr_t lo_ = 0, hi_ = 0;
};

// The pages of [addr, addr + len) that came back from the file after MADV_DONTNEED read as zeros from now on.
void forget_range(const void* addr, size_t len);
inline void forget(const void* addr, size_t len) {
    if (on()) forget_range(addr, len);
}

// Around a system call that writes into [buf, buf + len). The CPU copies of GPU buffers are told as well
// (core::g_mirror_kernel_write_hook): their pages sleep read-only while the game does not write there.
class KernelWrite {
public:
    KernelWrite() = default;
    KernelWrite(const void* buf, size_t len) { announce(buf, len); }
    void announce(const void* buf, size_t len) {  // once
        if (!buf || !len) return;
        if (on()) begin(buf, len);
        if (const auto told = core::g_mirror_kernel_write_hook.load(std::memory_order_acquire)) {
            told(buf, len, true);
            told_ = told;
            buf_ = buf;
            len_ = len;
        }
    }
    ~KernelWrite() {
        if (told_) told_(buf_, len_, false);
        if (slot_ >= 0) end();
    }
    KernelWrite(const KernelWrite&) = delete;
    KernelWrite& operator=(const KernelWrite&) = delete;

private:
    void begin(const void* buf, size_t len);
    void end();
    int slot_ = -1;
    core::MemoryKernelWriteHook told_ = nullptr;
    const void* buf_ = nullptr;
    size_t len_ = 0;
};

// Around a system call that fills several buffers (iovec: recvmsg). Those past the eighth are not announced.
class KernelWrites {
public:
    template <class Iovec>
    KernelWrites(const Iovec* v, size_t count) {
        if (!v || (!on() && !core::g_mirror_kernel_write_hook.load(std::memory_order_acquire))) return;
        for (size_t i = 0; i < count && i < kMost; ++i) parts_[i].announce(v[i].iov_base, v[i].iov_len);
    }

private:
    static constexpr size_t kMost = 8;
    KernelWrite parts_[kMost];
};

// From the crash handler, on the faulting thread: true = the write waited for a move, run it again.
bool on_fault(const void* addr);

struct Stats {
    uint64_t held = 0, moved = 0, written_again = 0;  // bytes: in the file now; moved in the run; moved a second time
    uint64_t moves = 0, passed_over = 0, waits = 0, refused = 0;
    double longest_ms = 0, busy_ms = 0;
};
Stats stats();

inline constexpr char kFileName[] = "machlator_cold.tmp";  // as /proc/self/maps shows it

}  // namespace machlator::darwin::cold
