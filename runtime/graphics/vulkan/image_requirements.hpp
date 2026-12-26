// What the driver says an image needs, kept by how the image is made.
//
// A texture a program puts into a heap is measured before it is made: VkContext::uncompressed_image_requirements makes an
// image, asks vkGetImageMemoryRequirements and destroys it again. The runtime did that twice for every such texture, and a
// third time when the program asks -heapTextureSizeAndAlignWithDescriptor: itself: Assassin's Creed Shadows had three
// vkCreateImage for every texture it placed, 17 - 47 textures a frame while it streams (logs of 2026-12-24). The answer
// depends on nothing but the device and the parameters the image is made with, and a program's textures come in few
// shapes, so it is kept here and the driver is asked once a shape.
//
// Device-free (tests/test_metal_logic/image_requirements_test.cpp).
#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <unordered_map>

namespace machlator::gfx::vk {

// Every parameter the image is made with (the numbers are Vulkan's own enumerations and flags).
struct ImageShape {
    uint64_t device = 0;
    uint32_t type = 0, format = 0, width = 0, height = 0, depth = 0, mips = 0, layers = 0, samples = 0, usage = 0, flags = 0;
    uint32_t uncompressed = 0;  // 1: made with the driver's compression turned off
    bool operator==(const ImageShape&) const = default;
};

struct ImageNeeds {
    uint64_t size = 0, alignment = 0;
    uint32_t memory_types = 0;
};

class ImageRequirements {
public:
    // Shapes kept. A program with more of them starts anew: the next question of each asks the driver once more.
    static constexpr size_t kMost = 4096;

    bool find(const ImageShape& shape, ImageNeeds& out) {
        std::lock_guard lock(mtx_);
        const auto it = known_.find(shape);
        if (it == known_.end()) {
            ++asked_;
            return false;
        }
        ++answered_;
        out = it->second;
        return true;
    }
    void keep(const ImageShape& shape, const ImageNeeds& needs) {
        std::lock_guard lock(mtx_);
        if (known_.size() >= kMost && known_.find(shape) == known_.end()) known_.clear();
        known_[shape] = needs;
    }
    size_t shapes() const {
        std::lock_guard lock(mtx_);
        return known_.size();
    }
    // Questions answered from here, and those the driver had to be asked.
    uint64_t answered() const {
        std::lock_guard lock(mtx_);
        return answered_;
    }
    uint64_t asked() const {
        std::lock_guard lock(mtx_);
        return asked_;
    }

private:
    struct Hash {
        size_t operator()(const ImageShape& s) const noexcept {
            uint64_t h = s.device * 0x9E3779B97F4A7C15ULL;
            for (const uint32_t v : {s.type, s.format, s.width, s.height, s.depth, s.mips, s.layers, s.samples, s.usage, s.flags,
                                     s.uncompressed}) {
                h = (h ^ v) * 0x100000001B3ULL;
                h ^= h >> 29;
            }
            return static_cast<size_t>(h);
        }
    };
    mutable std::mutex mtx_;
    std::unordered_map<ImageShape, ImageNeeds, Hash> known_;
    uint64_t answered_ = 0, asked_ = 0;
};

}  // namespace machlator::gfx::vk
