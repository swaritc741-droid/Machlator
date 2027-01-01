#pragma once

#include <atomic>
#include <cstdint>
#include <memory>

#include "../vulkan/vk_context.hpp"

namespace machlator::gfx::metal {

// What Metal draws into a plane of an IOSurface, for the host's GL (graphics/gl/gl_surface_texture.cpp,
// metal_runtime_surface_picture.inl). Once a surface has one, a command buffer that draws into a texture over it ends with a
// copy into `image`: linear, RGBA with 8 bits each, the first row on top, its memory `memory` (the fd stays the picture's).
struct SurfacePicture {
    explicit SurfacePicture(bool as_dma_buf) : dma_buf(as_dma_buf) {}
    SurfacePicture(const SurfacePicture&) = delete;
    SurfacePicture& operator=(const SurfacePicture&) = delete;
    ~SurfacePicture();
    const bool dma_buf;                // VkContext::create_dmabuf_image, else create_linear_shared_image
    std::atomic<bool> failed{false};   // the driver makes no such image
    std::atomic<uint64_t> newest{0};   // the submission with the newest copy; 0: none yet, and nothing below is set
    uint32_t width = 0, height = 0;
    vk::VkAllocatedImage image{};
    vk::VkContext::SharedImage memory{};
};
// The one of `surface`'s plane, made at the first call (`dma_buf` counts then); nullptr: no such surface or plane.
std::shared_ptr<SurfacePicture> surface_picture(void* surface, uint64_t plane, bool dma_buf);
// Blocks until the GPU has done submission `seq`, for `max_ns` at most (0: only asks). False: not done yet.
bool wait_for_submission(uint64_t seq, int64_t max_ns);

}  // namespace machlator::gfx::metal
