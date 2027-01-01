#pragma once

#include <atomic>
#include <cstdint>

// Textures that show an IOSurface (CGLTexImageIOSurface2D). On a Mac such a texture is the surface's memory: what Metal draws
// into the surface afterwards is in it. Here the surface's picture is copied into the texture before a call that may read it,
// whenever Metal has drawn a newer one (metal_runtime_surface_picture.hpp).
namespace machlator::gfx::gl {

struct SurfaceImage {  // CGLTexImageIOSurface2D's arguments
    uint32_t target = 0, internal_format = 0;
    int32_t width = 0, height = 0;
    uint32_t format = 0, type = 0;
    void* surface = nullptr;
    uint32_t plane = 0;
};
// For the texture bound to image.target in the current context. False: nothing of the kind can be done.
bool show_surface(const SurfaceImage& image, bool dma_buf);

// How many such textures there are; without one a draw pays one look at this.
inline std::atomic<uint32_t> g_surface_textures{0};
// Before a draw, or (`reads_framebuffer`) a copy out of the framebuffer bound for reading, in the current context.
void refresh_surface_textures(bool reads_framebuffer);

// glDeleteTextures for the game, `host` being the real one.
void* surface_texture_delete_entry(void* host);
// The last context of a share group (current_share_group) is going, and its textures with it.
void forget_surface_textures(const void* group);

}  // namespace machlator::gfx::gl
