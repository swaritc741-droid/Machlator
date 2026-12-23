#pragma once

// How far the start of a game has come, for the crash report: which image was being read, which one's initializers ran
// and which of them. Written in normal code, read in the crash handler: plain atomics, and texts that stay valid (a name
// is written into the next slot of a ring before its pointer is published).

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace machlator::boot {

enum class Phase : int {
    kNone,
    kRunnerStarted,
    kLoadingImage,         // detail: the image
    kImagesLoaded,
    kRunningInitializers,  // detail: the image; initializer() names the function
    kInitializersDone,
    kGameEntered,
};

inline std::atomic<int> g_phase{0};
inline std::atomic<const char*> g_detail{nullptr};
inline std::atomic<uint32_t> g_init_index{0};
inline std::atomic<uintptr_t> g_init_fn{0};

inline void phase(Phase p, const char* detail = nullptr) {
    // Libraries the running game opens later are not its start.
    if (g_phase.load(std::memory_order_relaxed) == static_cast<int>(Phase::kGameEntered)) return;
    const char* text = nullptr;
    if (detail) {
        static char ring[16][96];
        static std::atomic<uint32_t> next{0};
        char* slot = ring[next.fetch_add(1, std::memory_order_relaxed) % 16];
        std::snprintf(slot, sizeof(ring[0]), "%s", detail);
        text = slot;
    }
    g_init_fn.store(0, std::memory_order_relaxed);
    g_detail.store(text, std::memory_order_release);
    g_phase.store(static_cast<int>(p), std::memory_order_release);
}

// The initializer about to run (kRunningInitializers): its number in the image's list and its address.
inline void initializer(size_t index, uintptr_t fn) {
    g_init_index.store(static_cast<uint32_t>(index), std::memory_order_relaxed);
    g_init_fn.store(fn, std::memory_order_release);
}

// One line for the crash report; no allocation, no lock.
inline const char* describe(char* out, size_t size) {
    const auto p = static_cast<Phase>(g_phase.load(std::memory_order_acquire));
    const char* detail = g_detail.load(std::memory_order_acquire);
    if (!detail) detail = "?";
    const uintptr_t fn = g_init_fn.load(std::memory_order_acquire);
    switch (p) {
        case Phase::kNone: std::snprintf(out, size, "before the runner"); break;
        case Phase::kRunnerStarted: std::snprintf(out, size, "the runner is preparing the start"); break;
        case Phase::kLoadingImage: std::snprintf(out, size, "loading %s", detail); break;
        case Phase::kImagesLoaded: std::snprintf(out, size, "images loaded, initializers not started"); break;
        case Phase::kRunningInitializers:
            if (fn) {
                std::snprintf(out, size, "static initializers of %s, #%u at 0x%llx", detail,
                              g_init_index.load(std::memory_order_relaxed), static_cast<unsigned long long>(fn));
            } else {
                std::snprintf(out, size, "static initializers of %s", detail);
            }
            break;
        case Phase::kInitializersDone: std::snprintf(out, size, "initializers done, main() not entered"); break;
        case Phase::kGameEntered: std::snprintf(out, size, "main() entered"); break;
    }
    return out;
}

}  // namespace machlator::boot
