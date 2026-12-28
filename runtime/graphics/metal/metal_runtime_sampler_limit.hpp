// The most anisotropic filtering a game's samplers get: for a game's profile whose own settings have no such choice
// (Death Stranding, runtime/profiles/deathstranding). Off by default: every sampler gets what the game asked for.
//
// An anisotropic lookup reads the texture up to that many times along the slope of the surface: that keeps the ground sharp
// into the distance and is paid for in the pass that draws the scene. Metal has it in the sampler, so a limit is another
// VkSampler in the same place of the table (binding 1, and its compare twin in binding 7). The place stays: the game keeps
// its number in its argument buffers.
//
// It can change while the game runs. A place the GPU may be reading must not be written, so the change waits until the queue is
// empty (set_anisotropy_limit, metal_runtime_mtlfx.inl): one longer frame, when the player moves the setting.
//
// No Vulkan here: tests/test_metal_logic/sampler_limit_test.cpp runs it on a PC. The samplers are made in
// metal_runtime_setup_register.inl (the game's) and metal_runtime_core_bindless.inl (those written in a shader).
#pragma once

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

namespace machlator::gfx::metal {

constexpr uint32_t kAnisotropyAsAsked = 0;

// --- For a game's profile, at any time: 1 = no anisotropic filtering, 2 .. 16 = at most so much, kAnisotropyAsAsked. False:
// the GPU did not finish what it had within a second, and everything stayed as it was ---
bool set_anisotropy_limit(uint32_t most);

// The anisotropic samplers in the table, and which of their VkSamplers stands there. `Info`: what one is made from; `Handle`:
// a VkSampler. The caller holds one lock around every call, and around the making of a sampler with given() and its add().
template <class Info, class Handle>
class LimitedSamplers {
public:
    struct Pair {
        Handle plain{}, compare{};
    };

    uint32_t most() const { return most_; }
    size_t size() const { return kept_.size(); }

    // What a sampler that asks for `asked` gets now.
    uint32_t given(uint32_t asked) const { return given(asked, most_); }

    // A new one, made with given(asked) and written into `slot`.
    void add(uint32_t slot, uint32_t asked, const Info& info, Pair made) {
        Kept k{slot, asked, given(asked), info, {}};
        k.made.push_back({k.now, made});
        kept_.push_back(std::move(k));
    }

    // Would a place of the table have to be written for this limit?
    bool differs(uint32_t most) const {
        return std::any_of(kept_.begin(), kept_.end(), [&](const Kept& k) { return given(k.asked, most) != k.now; });
    }

    // From now on at most `most`. make(info, anisotropy) gives a Pair, with an empty `plain` when the driver refused, and the
    // place keeps what it has; write(slot, pair). Samplers are made once for each value and kept: the driver may still know
    // them from a command buffer that was recorded and not submitted. Returns how many places were written.
    template <class Make, class Write>
    size_t change(uint32_t most, Make&& make, Write&& write) {
        most_ = most;
        size_t written = 0;
        for (Kept& k : kept_) {
            const uint32_t wanted = given(k.asked, most);
            if (wanted == k.now) continue;
            auto it = std::find_if(k.made.begin(), k.made.end(), [&](const Made& m) { return m.anisotropy == wanted; });
            if (it == k.made.end()) {
                const Pair pair = make(k.info, wanted);
                if (pair.plain == Handle{}) continue;
                it = k.made.insert(k.made.end(), {wanted, pair});
            }
            write(k.slot, it->pair);
            k.now = wanted;
            ++written;
        }
        return written;
    }

private:
    struct Made {
        uint32_t anisotropy;
        Pair pair;
    };
    struct Kept {
        uint32_t slot, asked, now;
        Info info;
        std::vector<Made> made;
    };

    static uint32_t given(uint32_t asked, uint32_t most) { return most == kAnisotropyAsAsked ? asked : std::min(asked, most); }

    uint32_t most_ = kAnisotropyAsAsked;
    std::vector<Kept> kept_;
};

}  // namespace machlator::gfx::metal
