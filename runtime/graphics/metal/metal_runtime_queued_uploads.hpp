#pragma once
// Uploads into one picture that wait for the next commit (replaceRegion, metal_runtime_submit_cmd_pools.inl): which of
// them a new one makes needless. Device-free, the caller holds the lock. Tested by
// tests/test_metal_logic/queued_uploads_test.cpp.
//
// NBA 2K26 Arcade Edition keeps a 2048x2048 picture (16 MiB) and hands over all of it after every change, about 18 times in
// a row each time the scoreboard's clock moves. Up to 0.5.95 each of these got a buffer of its own and a copy on the GPU,
// though only the last could ever be seen: 100 - 170 ms without a frame, once or twice a second.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace machlator::gfx::metal::queued_uploads {

// `Region` is a VkBufferImageCopy, or has its imageSubresource / imageOffset / imageExtent.
template <typename Region>
bool overlaps(const Region& a, const Region& b) {
    if (a.imageSubresource.mipLevel != b.imageSubresource.mipLevel) return false;
    const uint32_t a0 = a.imageSubresource.baseArrayLayer, a1 = a0 + std::max(1u, a.imageSubresource.layerCount);
    const uint32_t b0 = b.imageSubresource.baseArrayLayer, b1 = b0 + std::max(1u, b.imageSubresource.layerCount);
    if (a1 <= b0 || b1 <= a0) return false;
    const auto axis = [](int64_t ao, int64_t ae, int64_t bo, int64_t be) { return ao < bo + be && bo < ao + ae; };
    return axis(a.imageOffset.x, a.imageExtent.width, b.imageOffset.x, b.imageExtent.width) &&
           axis(a.imageOffset.y, a.imageExtent.height, b.imageOffset.y, b.imageExtent.height) &&
           axis(a.imageOffset.z, a.imageExtent.depth, b.imageOffset.z, b.imageExtent.depth);
}

// Whether `over` writes every texel `under` writes.
template <typename Region>
bool covers(const Region& over, const Region& under) {
    if (over.imageSubresource.mipLevel != under.imageSubresource.mipLevel) return false;
    if (under.imageSubresource.aspectMask & ~over.imageSubresource.aspectMask) return false;  // depth does not replace stencil
    const auto axis = [](int64_t oo, int64_t oe, int64_t uo, int64_t ue) { return oo <= uo && uo + ue <= oo + oe; };
    return axis(over.imageSubresource.baseArrayLayer, std::max(1u, over.imageSubresource.layerCount),
                under.imageSubresource.baseArrayLayer, std::max(1u, under.imageSubresource.layerCount)) &&
           axis(over.imageOffset.x, over.imageExtent.width, under.imageOffset.x, under.imageExtent.width) &&
           axis(over.imageOffset.y, over.imageExtent.height, under.imageOffset.y, under.imageExtent.height) &&
           axis(over.imageOffset.z, over.imageExtent.depth, under.imageOffset.z, under.imageExtent.depth);
}

// A new upload of `region` into a picture whose waiting uploads are `queued` (indices into `copies`; a Copy has a `region`).
// Those it covers go from `queued` to the end of `covered`: nothing can read them, the GPU gets them all at once at the next
// commit. False: it writes over a part of one only. Then nothing was changed, and what waits has to be recorded first,
// because the copies of one batch run in no order.
template <typename Copy, typename Region>
bool replace(std::vector<uint32_t>& queued, const std::vector<Copy>& copies, const Region& region,
             std::vector<uint32_t>& covered) {
    bool any = false;
    for (uint32_t i : queued) {
        if (!overlaps(copies[i].region, region)) continue;
        if (!covers(region, copies[i].region)) return false;
        any = true;
    }
    if (!any) return true;
    size_t kept = 0;
    for (size_t k = 0; k < queued.size(); ++k) {
        const uint32_t i = queued[k];
        if (overlaps(copies[i].region, region)) {
            covered.push_back(i);
        } else {
            queued[kept++] = i;
        }
    }
    queued.resize(kept);
    return true;
}

}  // namespace machlator::gfx::metal::queued_uploads
