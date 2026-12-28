#pragma once

// A game's large buffer as ordinary memory, where the CPU sees the GPU's memory past its caches.
//
// On a Mac a Shared buffer is ordinary memory to both sides. NBA 2K's games rely on it: their objects, with locks and
// counters, live in one Shared buffer of 64 MiB. Samsung's Xclipse and most Mali chips map every piece of GPU memory
// uncached for the CPU, so each of the game's reads went to RAM: 184 - 272 ms of CPU time a frame in a match where phones
// with cached GPU memory need 58 - 69, the GPU idle for four fifths of it (logs of issue 193).
//
// So the game gets the address of ordinary memory (cpu()), and what its CPU changed there goes to the GPU's memory before
// the GPU is given work. Which bytes those are is found by looking, without write protection: a 64-bit mark for every page
// tells whether it changed, and a second copy, of what the GPU was given last, tells which words. Only those are written,
// so what the GPU itself wrote next to them stays. What the GPU writes comes back through take_back().
//
// This part knows no Vulkan (tests/test_metal_logic/buffer_mirror_test.cpp); metal_runtime_buffer_mirrors.inl connects it.

#include <sys/mman.h>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#ifdef __linux__
#include <sys/prctl.h>
#endif

namespace machlator::gfx::metal {

class BufferMirror {
public:
    static constexpr size_t kPage = 4096, kLine = 64;

    struct Sent {
        uint64_t pages = 0, bytes = 0;
    };

    // `gpu`: where the CPU reaches the buffer's own memory, `bytes` zeros at this moment. Null: no memory for the copies.
    static std::shared_ptr<BufferMirror> make(void* gpu, size_t bytes) {
        std::shared_ptr<BufferMirror> m(new BufferMirror(static_cast<uint8_t*>(gpu), bytes));
        return m->cpu_ && m->given_ ? m : nullptr;
    }
    ~BufferMirror() {
        if (cpu_) ::munmap(cpu_, room_);
        if (given_) ::munmap(given_, room_);
    }
    BufferMirror(const BufferMirror&) = delete;
    BufferMirror& operator=(const BufferMirror&) = delete;

    uint8_t* cpu() const { return cpu_; }
    uint8_t* gpu() const { return gpu_; }
    size_t bytes() const { return bytes_; }
    size_t pages() const { return marks_.size(); }

    // Gives the GPU what the CPU changed in the pages [first, last) since the last time. The CPU may go on writing: a word
    // written meanwhile goes now or with the next call. Different pages may be handed over by several threads at once.
    Sent hand_over(size_t first, size_t last) {
        Sent sent;
        for (size_t p = first; p < last && p < marks_.size(); ++p) {
            const size_t from = p * kPage, to = from + kPage < bytes_ ? from + kPage : bytes_;
            if (mark_of(cpu_ + from) == marks_[p]) continue;
            for (size_t at = from; at < to; at += kLine) sent.bytes += line(at, to - at < kLine ? to - at : kLine);
            // Of what the GPU has now, not of the CPU's page, which may have changed since: the next look finds that.
            marks_[p] = mark_of(given_ + from);
            ++sent.pages;
        }
        return sent;
    }

    // The GPU wrote somewhere in [at, at + n) and is done: the CPU sees the words that are new. The others stay as the CPU has
    // them, which may have written there since (the gaps between the rows of a picture).
    void take_back(size_t at, size_t n) {
        if (at >= bytes_ || n == 0) return;
        if (n > bytes_ - at) n = bytes_ - at;
        for (size_t from = at, len = 0; from < at + n; from += len) {
            len = at + n - from < kLine ? at + n - from : kLine;
            uint8_t now[kLine] = {};
            std::memcpy(now, gpu_ + from, len);
            each_new_word(now, given_ + from, len, [&](size_t w, size_t word) { std::memcpy(cpu_ + from + w, now + w, word); });
        }
        for (size_t p = at / kPage; p <= (at + n - 1) / kPage; ++p) marks_[p] = mark_of(given_ + p * kPage);
    }

    // 64 bits that say what a page holds. Every step can be undone, so one changed word always changes them. The multiplication
    // carries a change up, the shift brings it down again: without it the signs of two numbers in one column, both changed,
    // would cancel each other.
    static uint64_t mark_of(const uint8_t* page) {
        constexpr size_t kLanes = 8;
        constexpr uint64_t kOdd = 0xD6E8FEB86659FD93ull;
        const auto step = [](uint64_t h, uint64_t w) {
            const uint64_t x = (h ^ w) * kOdd;
            return x ^ (x >> 29);
        };
        uint64_t h[kLanes];
        for (size_t i = 0; i < kLanes; ++i) h[i] = 0x9E3779B97F4A7C15ull * (2 * i + 1);
        for (size_t at = 0; at < kPage; at += sizeof(h)) {
            uint64_t w[kLanes];
            std::memcpy(w, page + at, sizeof(w));
            for (size_t i = 0; i < kLanes; ++i) h[i] = step(h[i], w[i]);
        }
        uint64_t all = 0;
        for (size_t i = 0; i < kLanes; ++i) all = step(all, h[i]);
        return all;
    }

private:
    BufferMirror(uint8_t* gpu, size_t bytes) : gpu_(gpu), bytes_(bytes), room_((bytes + kPage - 1) & ~(kPage - 1)) {
        cpu_ = memory("machlator CPU copy of a buffer");
        given_ = memory("machlator what the GPU was given");
        if (given_) marks_.assign(room_ / kPage, mark_of(given_));
    }

    uint8_t* memory(const char* name) const {
        void* const p = ::mmap(nullptr, room_, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (p == MAP_FAILED) return nullptr;
#if defined(PR_SET_VMA) && defined(PR_SET_VMA_ANON_NAME)
        ::prctl(PR_SET_VMA, PR_SET_VMA_ANON_NAME, reinterpret_cast<uintptr_t>(p), room_, reinterpret_cast<uintptr_t>(name));
#else
        (void)name;
#endif
        return static_cast<uint8_t*>(p);
    }

    // The words of `now`, `n` bytes of a line, that are not in `given`: put there, and to(offset, size) for each.
    template <class To>
    static void each_new_word(const uint8_t* now, uint8_t* given, size_t n, To to) {
        constexpr size_t kWord = 8;
        if (std::memcmp(now, given, n) == 0) return;
        for (size_t w = 0; w < n; w += kWord) {
            const size_t len = n - w < kWord ? n - w : kWord;
            if (std::memcmp(now + w, given + w, len) == 0) continue;
            std::memcpy(given + w, now + w, len);
            to(w, len);
        }
    }

    // One line to the GPU; `n` is less than a line at the end of the buffer only. The bytes written.
    size_t line(size_t at, size_t n) {
        uint8_t now[kLine] = {};
        std::memcpy(now, cpu_ + at, n);  // read once: what the GPU gets is what is kept
        size_t sent = 0;
        each_new_word(now, given_ + at, n, [&](size_t w, size_t len) {
            std::memcpy(gpu_ + at + w, now + w, len);
            sent += len;
        });
        return sent;
    }

    uint8_t* const gpu_;
    const size_t bytes_, room_;
    uint8_t* cpu_ = nullptr;
    uint8_t* given_ = nullptr;     // what the GPU's memory holds as far as the CPU knows
    std::vector<uint64_t> marks_;  // of each page of given_
};

// Work in parts for the calling thread and two helpers, which wait between two runs. One run at a time. Its threads are
// never joined, so the object lives for the whole process.
class PartTeam {
public:
    // one(ctx, i) for every i in [0, n), on any of the threads; back when all are done.
    void run(size_t n, void (*one)(void*, size_t), void* ctx) {
        if (n <= 1) {
            if (n == 1) one(ctx, 0);
            return;
        }
        {
            const std::lock_guard lock(mtx_);
            for (; helpers_ < kHelpers; ++helpers_) std::thread([this] { help(); }).detach();
            one_ = one;
            ctx_ = ctx;
            n_ = n;
            next_.store(0, std::memory_order_relaxed);
            ++run_;
        }
        wake_.notify_all();
        for (size_t i = next_.fetch_add(1); i < n; i = next_.fetch_add(1)) one(ctx, i);
        std::unique_lock lock(mtx_);
        one_ = nullptr;  // a helper that wakes now has nothing to do
        done_.wait(lock, [this] { return inside_ == 0; });
    }

private:
    static constexpr unsigned kHelpers = 2;

    void help() {
#ifdef __linux__
        ::prctl(PR_SET_NAME, "mlr-buf-copy", 0, 0, 0);
#endif
        std::unique_lock lock(mtx_);
        for (uint64_t seen = 0;;) {
            wake_.wait(lock, [&] { return run_ != seen && one_ != nullptr; });
            seen = run_;
            auto* const one = one_;
            void* const ctx = ctx_;
            const size_t n = n_;
            ++inside_;
            lock.unlock();
            for (size_t i = next_.fetch_add(1); i < n; i = next_.fetch_add(1)) one(ctx, i);
            lock.lock();
            if (--inside_ == 0) done_.notify_all();
        }
    }

    std::mutex mtx_;
    std::condition_variable wake_, done_;
    void (*one_)(void*, size_t) = nullptr;
    void* ctx_ = nullptr;
    size_t n_ = 0;
    uint64_t run_ = 0;
    unsigned helpers_ = 0, inside_ = 0;
    std::atomic<size_t> next_{0};
};

}  // namespace machlator::gfx::metal
