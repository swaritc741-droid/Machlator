// SPDX-License-Identifier: GPL-3.0-or-later
// Machlator's own: two passes over the frame LSFG generated (settle/settle_ways.comp says what they do and why). They read
// what the chain has at hand (the two real frames, its motion) and draw only the tiles in which the frames do not agree
// along that motion.

#pragma once

#include <array>
#include <vector>

#include "lsfg_common.hpp"

namespace lsfg {

class LsfgSettle {
public:
    // The descriptor sets it takes out of the chain's pool.
    static constexpr uint32_t SETS_PER_SLOT = static_cast<uint32_t>(2 + LSFG_MAX_TARGETS * 2);

    LsfgSettle(const Device& device, LsfgResources& resources, VkDescriptorPool pool, LsfgImagePair& frames,
               LsfgImage& motion, LsfgImage& detail);

    LsfgSettle(const LsfgSettle&) = delete;
    LsfgSettle& operator=(const LsfgSettle&) = delete;

    void SetTarget(const Device& device, size_t slot, uint32_t target, VkImageView view);
    void ForgetTargets();

    // After the generate pass wrote `image` (GENERAL) from the same frames; leaves a compute write to wait for.
    void Dispatch(VkCommandBuffer cmdbuf, uint64_t frame_count, size_t slot, uint32_t target, VkImage image,
                  VkExtent2D extent);

    [[nodiscard]] bool Valid() const { return allocated; }

private:
    struct Target {
        std::array<VkDescriptorSet, 2> sets{};
        VkImageView view{VK_NULL_HANDLE};
    };

    LsfgImagePair* frames{};
    LsfgImage tiles;
    LsfgPass ways, draw;
    std::array<std::array<VkDescriptorSet, 2>, LSFG_GENERATION_SLOTS> ways_sets{};
    std::array<std::array<Target, LSFG_MAX_TARGETS>, LSFG_GENERATION_SLOTS> targets{};
    std::array<VkBuffer, LSFG_GENERATION_SLOTS> buffers{};
    VkSampler sampler{VK_NULL_HANDLE};
    bool allocated{};
};

}
