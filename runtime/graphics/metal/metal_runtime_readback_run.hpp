// Copies out of textures into buffers, put together: recorded when something else comes, all of them between two barriers.
//
// A blit copy out of a texture needs the image in another layout and has to see all earlier writes, and what follows has to
// see the copy: four barriers, each of which has the GPU finish everything and clean its caches. Mario Kart 8 (nxnative,
// 0.5.69, log 184538) copies 108 targets of a frame into the game's memory, one after the other: 430 of its 472 barriers a
// frame, while the GPU stood idle a third of the time. In a row of copies none reads what another wrote, as long as their
// places in the buffers do not touch; so the row is only noted, and recorded when the first other command comes
// (readback_run_close_locked): all images to the new layout at once, the copies, all images back at once.
//
// No Vulkan here: tests/test_metal_logic/readback_run_test.cpp runs it on a PC. `Region` is VkBufferImageCopy.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace machlator::gfx::metal {

struct ReadbackImage {
    uint64_t image = 0;
    uint32_t aspect = 0, mips = 1, layers = 1;
    int32_t from = 0, home = 0;  // VkImageLayout before the run and after it
};

template <class Region>
class ReadbackRun {
public:
    static constexpr size_t kMost = 256;  // copies in one run

    bool empty() const { return copies_.empty(); }
    size_t copies() const { return copies_.size(); }
    const std::vector<ReadbackImage>& images() const { return images_; }

    // Whether a copy into the GPU addresses [begin, end) can go with the others: it writes nothing they write.
    bool takes(uint64_t begin, uint64_t end) const {
        if (copies_.size() >= kMost) return false;
        if (begin >= last_end_) return true;  // the usual row: each behind the ones before
        return std::none_of(copies_.begin(), copies_.end(), [&](const Copy& c) { return begin < c.end && c.begin < end; });
    }

    // After takes(). An image that is in the run already keeps the layout it was found in.
    void add(const ReadbackImage& img, uint64_t buffer, uint64_t begin, uint64_t end, const Region& region) {
        size_t i = 0;
        // The last ones first: levels and layers of one texture follow each other.
        for (i = images_.size(); i > 0 && images_[i - 1].image != img.image;) --i;
        if (i == 0) {
            images_.push_back(img);
            i = images_.size();
        } else {
            ReadbackImage& have = images_[i - 1];
            have.aspect |= img.aspect;
            have.mips = std::max(have.mips, img.mips);
            have.layers = std::max(have.layers, img.layers);
        }
        copies_.push_back({static_cast<uint32_t>(i - 1), buffer, begin, end});
        regions_.push_back(region);
        last_end_ = std::max(last_end_, end);
    }

    // The copies in their order, those from one image into one buffer together: record(image, buffer, regions, count).
    template <class Record>
    void each(Record&& record) const {
        for (size_t i = 0; i < copies_.size();) {
            size_t n = 1;
            while (i + n < copies_.size() && copies_[i + n].image == copies_[i].image && copies_[i + n].buffer == copies_[i].buffer) ++n;
            record(images_[copies_[i].image].image, copies_[i].buffer, &regions_[i], n);
            i += n;
        }
    }

    void clear() {  // keeps its memory for the next run
        images_.clear();
        copies_.clear();
        regions_.clear();
        last_end_ = 0;
    }

private:
    struct Copy {
        uint32_t image = 0;  // of images_
        uint64_t buffer = 0;
        uint64_t begin = 0, end = 0;
    };
    std::vector<ReadbackImage> images_;
    std::vector<Copy> copies_;
    std::vector<Region> regions_;
    uint64_t last_end_ = 0;  // the highest end of all
};

}  // namespace machlator::gfx::metal