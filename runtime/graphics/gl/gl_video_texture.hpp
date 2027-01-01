#pragma once

#include <cstddef>
#include <cstdint>

// The OpenGL side of CoreVideo's CVOpenGLTextureCache (frameworks/av_objects.cpp): a movie's picture as a texture of
// the game's context.
namespace machlator::gfx::gl {

// What a Mac's cache makes: a rectangle texture, addressed in pixels.
constexpr uint32_t kVideoTextureTarget = 0x84F5;  // GL_TEXTURE_RECTANGLE

// Puts a BGRA picture into the texture `name` of `context` (a CGLContextObj; made current for the call when the thread
// has another one), or into a new texture when `name` is 0 or the size differs from `had_w` x `had_h`. The game's own
// state is as before afterwards. The texture's name, 0 when that is not possible.
uint32_t put_video_picture(void* context, uint32_t name, int had_w, int had_h, int w, int h, const uint8_t* bgra, size_t stride);

// The texture is not needed any more: deleted with the next picture of that context, which has the context current.
void drop_video_texture(void* context, uint32_t name);

}  // namespace machlator::gfx::gl
