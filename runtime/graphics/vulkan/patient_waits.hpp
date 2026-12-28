// Waits that answer with an error they may not give. Arm's driver sleeps in ppoll(): a signal that arrives meanwhile (a
// sampler's, the game's own) ends the sleep, and the wait answers VK_ERROR_INITIALIZATION_FAILED although nothing is wrong.
// The runtime took that for a lost GPU: the command buffer was reported as failed, the game went on without its picture or
// closed. Here such an answer means "ask again". No Vulkan function is called here, so it is tested on the PC.
#pragma once

#include <vulkan/vulkan_core.h>

#include <atomic>
#include <cstdint>

namespace machlator::gfx::vk::patient_waits {

constexpr int64_t kGiveUpNs = 30'000'000'000;  // nothing but such errors for so long: it is one after all
constexpr int64_t kFirstNapNs = 500'000, kLongestNapNs = 20'000'000;

// The answers Vulkan has for vkWaitForFences, vkGetFenceStatus, vkQueueWaitIdle and vkDeviceWaitIdle.
constexpr bool may_answer(VkResult r) {
    return r == VK_SUCCESS || r == VK_TIMEOUT || r == VK_NOT_READY || r == VK_ERROR_DEVICE_LOST ||
           r == VK_ERROR_OUT_OF_HOST_MEMORY || r == VK_ERROR_OUT_OF_DEVICE_MEMORY;
}

struct State {
    std::atomic<int64_t> since{0};    // the first wrong answer since the last right one, 0 = none
    std::atomic<uint64_t> wrong{0};   // wrong answers in all
};

// `call(timeout)`: the driver's function. `timeout` in ns, UINT64_MAX = without an end. `now()`: ns; `nap(ns)`.
// A wait with an end answers VK_TIMEOUT when its time is over, whatever the driver says.
template <class Call, class Now, class Nap>
VkResult wait(State& s, uint64_t timeout, Call&& call, Now&& now, Nap&& nap) {
    const int64_t begun = now();
    int64_t nap_ns = kFirstNapNs;
    for (uint64_t left = timeout;;) {
        const VkResult r = call(left);
        const int64_t t = now();
        const bool early = r == VK_TIMEOUT && timeout == UINT64_MAX;  // it has no time to run out of
        if (may_answer(r) && !early) {
            if (s.since.load(std::memory_order_relaxed) != 0) s.since.store(0, std::memory_order_relaxed);
            return r;
        }
        s.wrong.fetch_add(1, std::memory_order_relaxed);
        int64_t first = 0;
        if (s.since.compare_exchange_strong(first, t, std::memory_order_relaxed)) first = t;
        if (!early && t - first > kGiveUpNs) return r;
        if (timeout != UINT64_MAX) {
            const uint64_t gone = static_cast<uint64_t>(t - begun);
            if (gone >= timeout) return VK_TIMEOUT;
            left = timeout - gone;
        }
        nap(timeout == UINT64_MAX || left > static_cast<uint64_t>(nap_ns) ? nap_ns : static_cast<int64_t>(left));
        if (nap_ns < kLongestNapNs) nap_ns *= 2;
    }
}

// vkGetFenceStatus: "not yet" for an answer it may not give.
template <class Call, class Now>
VkResult poll(State& s, Call&& call, Now&& now) {
    VkResult r = VK_SUCCESS;
    for (int i = 0; i < 3; ++i) {
        r = call();
        if (may_answer(r)) {
            if (s.since.load(std::memory_order_relaxed) != 0) s.since.store(0, std::memory_order_relaxed);
            return r;
        }
        s.wrong.fetch_add(1, std::memory_order_relaxed);
    }
    const int64_t t = now();
    int64_t first = 0;
    if (s.since.compare_exchange_strong(first, t, std::memory_order_relaxed)) first = t;
    return t - first > kGiveUpNs ? r : VK_NOT_READY;
}

}  // namespace machlator::gfx::vk::patient_waits
