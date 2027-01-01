#pragma once

// Call stacks of the runtime's and the game's allocations, each distinct one kept once under a number: what the heap check
// (heap_guard.cpp) and the heap census (heap_census.cpp) name a block after. Allocates nothing: both are inside malloc.

#include <pthread.h>
#include <sys/mman.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace machlator::core {

class CallStacks {
public:
    static constexpr int kDepth = 12;
    static constexpr size_t kMost = size_t{1} << 16;

    struct Stack {
        std::atomic<uint64_t> hash{0};
        std::atomic<uint32_t> ready{0};
        uint32_t n = 0;
        uintptr_t pc[kDepth] = {};
    };

    // Once, before the first id(). false: no memory.
    bool start() {
        if (stacks_) return true;
        // The bounds of each thread's stack. NOT thread_local: the emulated ones of the NDK's default (this library's too until
        // 0.5.82) take their memory from malloc, which the users of this class are inside of: 0.4.99 ran out of stack that way
        // in the first thread made after the start. The values lie in the keys themselves, nothing is allocated for them.
        if (pthread_key_create(&key_lo_, nullptr) != 0) return false;
        if (pthread_key_create(&key_hi_, nullptr) != 0) {
            pthread_key_delete(key_lo_);
            return false;
        }
        void* const m = ::mmap(nullptr, kMost * sizeof(Stack), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE,
                               -1, 0);
        if (m == MAP_FAILED) {
            pthread_key_delete(key_lo_);
            pthread_key_delete(key_hi_);
            return false;
        }
        stacks_ = static_cast<Stack*>(m);  // all zero: Stack's initial state
        return true;
    }

    // The call stack above `frame`, up to `most` addresses of it. Follows the frame pointers as long as they stay on this
    // thread's stack (a game's own fibre stacks give one address). 0: none, or no room for another one.
    uint32_t id(const void* frame, uint32_t most = kDepth) {
        if (!frame || !stacks_) return 0;
        uintptr_t stack_lo = reinterpret_cast<uintptr_t>(pthread_getspecific(key_lo_));
        uintptr_t stack_hi = reinterpret_cast<uintptr_t>(pthread_getspecific(key_hi_));
        if (stack_hi == 0) {
            stack_hi = 1;
            pthread_setspecific(key_hi_, reinterpret_cast<void*>(stack_hi));  // should the next call allocate
            pthread_attr_t at;
            if (pthread_getattr_np(pthread_self(), &at) == 0) {
                void* lo = nullptr;
                size_t n = 0;
                if (pthread_attr_getstack(&at, &lo, &n) == 0 && lo && n) {
                    stack_lo = reinterpret_cast<uintptr_t>(lo);
                    stack_hi = stack_lo + n;
                }
                pthread_attr_destroy(&at);
            }
            pthread_setspecific(key_lo_, reinterpret_cast<void*>(stack_lo));
            pthread_setspecific(key_hi_, reinterpret_cast<void*>(stack_hi));
        }
        uintptr_t pc[kDepth];
        uint32_t n = 0;
        uintptr_t fp = reinterpret_cast<uintptr_t>(frame);
        uint64_t h = 0xcbf29ce484222325ULL;
#if defined(__aarch64__)
        // A signed return address (libc++'s operator new, the system's libraries) differs with the stack pointer: without
        // its signature the same stack is the same entry.
        const uintptr_t code_mask = (fp < (uintptr_t{1} << 39) ? uintptr_t{1} << 39 : uintptr_t{1} << 48) - 1;
#else
        const uintptr_t code_mask = ~uintptr_t{0};
#endif
        while (n < kDepth && n < most && (fp & 7) == 0) {
            const bool on_stack = fp >= stack_lo && fp + 16 <= stack_hi;
            if (!on_stack && n > 0) break;
            const auto* rec = reinterpret_cast<const uintptr_t*>(fp);  // the first one is the caller's own live frame
            if (rec[1] == 0) break;
            pc[n] = rec[1] & code_mask;
            h = (h ^ pc[n++]) * 0x100000001b3ULL;
            if (!on_stack || rec[0] <= fp) break;
            fp = rec[0];
        }
        if (n == 0) return 0;
        h ^= h >> 29;
        if (h == 0) h = 1;
        for (size_t probe = 0; probe < 24; ++probe) {
            const size_t i = (h + probe) & (kMost - 1);
            Stack& s = stacks_[i];
            uint64_t have = s.hash.load(std::memory_order_acquire);
            if (have == 0 && s.hash.compare_exchange_strong(have, h, std::memory_order_acq_rel)) {
                s.n = n;
                std::memcpy(s.pc, pc, n * sizeof(pc[0]));
                s.ready.store(1, std::memory_order_release);
                return static_cast<uint32_t>(i) + 1;
            }
            if (have == h) return static_cast<uint32_t>(i) + 1;
        }
        return 0;
    }

    // Null: there is no such stack, or it is being written down at this moment.
    const Stack* find(uint32_t id) const {
        if (id == 0 || id > kMost || !stacks_) return nullptr;
        const Stack& s = stacks_[id - 1];
        return s.ready.load(std::memory_order_acquire) != 0 ? &s : nullptr;
    }

private:
    Stack* stacks_ = nullptr;
    pthread_key_t key_lo_{}, key_hi_{};
};

}  // namespace machlator::core
