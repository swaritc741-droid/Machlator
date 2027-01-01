#pragma once

#include <fcntl.h>
#include <linux/sync_file.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

#include "gl_host.hpp"

// A finished OpenGL frame into a swapchain image of the runtime's Vulkan device where the driver has no dma-bufs
// (Qualcomm's own driver; Turnip and the desktop drivers have them, gl_context.cpp). The image is in LINEAR tiling, so
// its rows are where vkGetImageSubresourceLayout says, and there are two ways to it:
//  - its memory, exported as an opaque file descriptor, is the storage of a GL texture (GL_EXT_memory_object_fd). Vulkan
//    promises the same layout on both sides only for images created alike, which another API's are not quite: so the
//    layout is checked once, with a pattern the CPU reads through its own mapping of the image;
//  - glReadPixels straight into that mapping. Slower (the GPU's copy is waited for, then the CPU's), needs nothing.
// All of it on the thread that has the context current. Header only: tests/test_gl_frames builds it against a PC's Zink.
namespace machlator::gfx::gl {

// VkContext::SharedImage without Vulkan.
struct LinearImage {
    int fd = -1;               // its memory as an opaque fd, or -1
    uint64_t memory_size = 0;  // of the whole allocation the fd stands for
    bool dedicated = false;
    uint8_t* pixels = nullptr;  // the first row, mapped; nullptr: not visible to the CPU
    uint64_t pitch = 0;         // bytes between rows
};

// The extension, asked of the current context of the host itself (not what the game is told).
inline bool host_has_extension(const Egl* e, const char* name) {
    GLint n = 0;
    e->GetIntegerv(GL_NUM_EXTENSIONS, &n);
    for (GLint i = 0; e->GetStringi && i < n; ++i) {
        const auto* s = reinterpret_cast<const char*>(e->GetStringi(GL_EXTENSIONS, static_cast<GLuint>(i)));
        if (s && std::strcmp(s, name) == 0) return true;
    }
    return false;
}

inline bool can_import_memory_fd(const Egl* e) {
    return e->CreateMemoryObjectsEXT && e->DeleteMemoryObjectsEXT && e->MemoryObjectParameterivEXT &&
           e->ImportMemoryFdEXT && e->TexStorageMem2DEXT && e->TexParameteri && e->GetIntegeri_v && e->ColorMaski &&
           e->ScissorIndexed && e->ClearBufferfv && e->GlGetError && host_has_extension(e, "GL_EXT_memory_object_fd");
}
inline bool can_read_back(const Egl* e) {
    return e->ReadPixels && e->PixelStorei && e->BindBuffer && host_has_extension(e, "GL_MESA_pack_invert");
}

// The image's memory as the storage of the texture bound to GL_TEXTURE_2D. False: refused (GL's errors of it are taken).
inline bool import_memory_fd(const Egl* e, const LinearImage& image, uint32_t w, uint32_t h) {
    const int fd = image.fd >= 0 ? ::dup(image.fd) : -1;  // a successful import takes it
    if (fd < 0) return false;
    while (e->GlGetError() != 0) {  // the game's own, so that the ones below are ours
    }
    GLuint memory = 0;
    e->CreateMemoryObjectsEXT(1, &memory);
    const GLint dedicated = image.dedicated ? 1 : 0;
    e->MemoryObjectParameterivEXT(memory, GL_DEDICATED_MEMORY_OBJECT_EXT, &dedicated);
    e->ImportMemoryFdEXT(memory, image.memory_size, GL_HANDLE_TYPE_OPAQUE_FD_EXT, fd);
    bool ok = e->GlGetError() == 0;
    if (!ok) ::close(fd);
    if (ok) {
        e->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_TILING_EXT, GL_LINEAR_TILING_EXT);
        e->TexStorageMem2DEXT(GL_TEXTURE_2D, 1, GL_RGBA8, static_cast<GLsizei>(w), static_cast<GLsizei>(h), memory, 0);
        ok = e->GlGetError() == 0;
    }
    e->DeleteMemoryObjectsEXT(1, &memory);  // the texture keeps the memory
    while (e->GlGetError() != 0) {
    }
    return ok;
}

// A dma-buf with rows of RGBA, `pitch` bytes apart, as the storage of the texture bound to GL_TEXTURE_2D. nullptr: refused
// (eglGetError says why); else the EGL image, the caller's to destroy.
inline EGLImage import_dma_buf(const Egl* e, int fd, uint64_t offset, uint64_t pitch, uint32_t w, uint32_t h) {
    const intptr_t attrs[] = {EGL_WIDTH, static_cast<intptr_t>(w), EGL_HEIGHT, static_cast<intptr_t>(h),
                              EGL_LINUX_DRM_FOURCC_EXT, kDrmFormatAbgr8888, EGL_DMA_BUF_PLANE0_FD_EXT, fd,
                              EGL_DMA_BUF_PLANE0_OFFSET_EXT, static_cast<intptr_t>(offset),
                              EGL_DMA_BUF_PLANE0_PITCH_EXT, static_cast<intptr_t>(pitch),
                              EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, 0, EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, 0,
                              EGL_NONE};
    const EGLImage image = e->CreateImage(e->dpy, nullptr, EGL_LINUX_DMA_BUF_EXT, nullptr, attrs);
    if (image) e->EGLImageTargetTexture2DOES(GL_TEXTURE_2D, image);
    return image;
}

// Zink's glFinish now and then returns about half a millisecond before the GPU is done (1 frame in 100 on a PC, Mesa
// 26.0.8 with its driver thread): what is looked for in the mapped memory may still be on its way.
template <typename Arrived>
bool arrives_soon(Arrived&& arrived) {
    for (int i = 0; i < 200; ++i) {
        if (arrived()) return true;
        ::usleep(100);
    }
    return arrived();
}

// Whether what GL writes into the image arrives at the rows and columns Vulkan sees. The framebuffer over the texture is
// bound to GL_DRAW_FRAMEBUFFER; the game's state that a clear obeys is put back.
inline bool layout_matches(const Egl* e, const LinearImage& image, uint32_t w, uint32_t h) {
    if (!image.pixels || w < 8 || h < 8) return false;
    static constexpr uint8_t kGround[4] = {0x21, 0x43, 0x65, 0xff}, kCorner[4] = {0xfe, 0x01, 0x80, 0xff},
                             kMiddle[4] = {0x10, 0xe0, 0x35, 0xff};
    const uint32_t bw = w / 8, bh = h / 8, mx = w / 4, my = h / 2;
    GLint box[4] = {}, mask[4] = {1, 1, 1, 1};
    const bool scissor = e->IsEnabled(GL_SCISSOR_TEST);
    const bool discard = e->IsEnabled(GL_RASTERIZER_DISCARD);
    e->GetIntegeri_v(GL_SCISSOR_BOX, 0, box);
    e->GetIntegeri_v(GL_COLOR_WRITEMASK, 0, mask);
    e->Enable(GL_SCISSOR_TEST);
    if (discard) e->Disable(GL_RASTERIZER_DISCARD);
    e->ColorMaski(0, 1, 1, 1, 1);
    auto fill = [&](uint32_t x, uint32_t y, uint32_t fw, uint32_t fh, const uint8_t (&c)[4]) {
        const float value[4] = {c[0] / 255.0f, c[1] / 255.0f, c[2] / 255.0f, c[3] / 255.0f};
        e->ScissorIndexed(0, static_cast<GLint>(x), static_cast<GLint>(y), static_cast<GLsizei>(fw), static_cast<GLsizei>(fh));
        e->ClearBufferfv(GL_COLOR, 0, value);
    };
    fill(0, 0, w, h, kGround);
    fill(w - bw, h - bh, bw, bh, kCorner);
    fill(mx, my, bw, bh, kMiddle);
    e->ScissorIndexed(0, box[0], box[1], box[2], box[3]);
    e->ColorMaski(0, mask[0] != 0, mask[1] != 0, mask[2] != 0, mask[3] != 0);
    if (discard) e->Enable(GL_RASTERIZER_DISCARD);
    if (!scissor) e->Disable(GL_SCISSOR_TEST);
    e->Finish();
    if (e->GlGetError() != 0) {
        while (e->GlGetError() != 0) {
        }
        return false;
    }
    auto is = [&](uint32_t x, uint32_t y, const uint8_t (&want)[4]) {
        const volatile uint8_t* p = image.pixels + uint64_t{y} * image.pitch + uint64_t{x} * 4;
        for (int i = 0; i < 4; ++i) {
            if (std::abs(int{p[i]} - int{want[i]}) > 1) return false;
        }
        return true;
    };
    return arrives_soon([&] {
        return is(0, 0, kGround) && is(w - 1, 0, kGround) && is(0, h - 1, kGround) && is(w - 1, h - 1, kCorner) &&
               is(w - bw, h - bh, kCorner) && is(w - bw - 1, h - 1, kGround) && is(w - 1, h - bh - 1, kGround) &&
               is(mx, my, kMiddle) && is(mx + bw - 1, my + bh - 1, kMiddle) && is(mx - 1, my, kGround) &&
               is(mx + bw, my + bh - 1, kGround) && is(mx, my - 1, kGround);
    });
}

// A file of the kernel's (sync_file) that is ready when the GPU has done all the current context asked for so far; the
// work is on its way to the GPU when this returns. The caller closes it. -1: refused, or done already.
inline int gpu_done_fence(const Egl* e) {
    if (!e->CreateSync) return -1;
    void* const sync = e->CreateSync(e->dpy, EGL_SYNC_NATIVE_FENCE_ANDROID, nullptr);
    if (!sync) return -1;
    const int fd = e->DupNativeFenceFD(e->dpy, sync);
    e->DestroySync(e->dpy, sync);
    return fd;
}

// When such a file became ready, on CLOCK_MONOTONIC; 0: not yet, or not to be learned.
inline int64_t ready_since_ns(int fd) {
    sync_fence_info part[4] = {};
    sync_file_info info = {};
    info.num_fences = 4;
    info.sync_fence_info = reinterpret_cast<uintptr_t>(part);
    if (::ioctl(fd, SYNC_IOC_FILE_INFO, &info) != 0 || info.status != 1) return 0;
    uint64_t at = 0;
    for (uint32_t i = 0; i < info.num_fences && i < 4; ++i) at = std::max<uint64_t>(at, part[i].timestamp_ns);
    return static_cast<int64_t>(at);
}

// The back buffer of framebuffer 0 into the mapped image, its top row first. The game's pixel store state is put back; its
// framebuffer binding and read buffer are the caller's.
inline void read_back_frame(const Egl* e, const LinearImage& image, uint32_t w, uint32_t h) {
    struct State {
        GLenum name;
        GLint value, old;
    } state[] = {{GL_PACK_SWAP_BYTES, 0, 0}, {GL_PACK_LSB_FIRST, 0, 0}, {GL_PACK_SKIP_ROWS, 0, 0},
                 {GL_PACK_SKIP_PIXELS, 0, 0}, {GL_PACK_ALIGNMENT, 4, 0}, {GL_PACK_INVERT_MESA, 1, 0},
                 {GL_PACK_ROW_LENGTH, static_cast<GLint>(image.pitch / 4), 0}};
    GLint buffer = 0;
    e->GetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &buffer);
    if (buffer) e->BindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    for (State& s : state) {
        e->GetIntegerv(s.name, &s.old);
        if (s.old != s.value) e->PixelStorei(s.name, s.value);
    }
    e->ReadPixels(0, 0, static_cast<GLsizei>(w), static_cast<GLsizei>(h), GL_RGBA, GL_UNSIGNED_BYTE, image.pixels);
    for (const State& s : state) {
        if (s.old != s.value) e->PixelStorei(s.name, s.old);
    }
    if (buffer) e->BindBuffer(GL_PIXEL_PACK_BUFFER, static_cast<GLuint>(buffer));
}

// What a frame shows, for the log.
struct FrameLook {
    uint32_t lit = 0;    // pixels that are not black, in 1/1000 of the frame
    uint32_t mean[4] = {};
};
inline FrameLook look_at(const uint8_t* pixels, uint64_t pitch, uint32_t w, uint32_t h) {
    FrameLook out;
    uint64_t lit = 0, sum[4] = {}, count = 0;
    for (uint32_t y = 0; y < h; y += 2) {
        const uint8_t* p = pixels + uint64_t{y} * pitch;
        for (uint32_t x = 0; x < w; x += 2, p += 8) {
            lit += p[0] > 4 || p[1] > 4 || p[2] > 4;
            for (int i = 0; i < 4; ++i) sum[i] += p[i];
            ++count;
        }
    }
    if (count == 0) return out;
    out.lit = static_cast<uint32_t>(lit * 1000 / count);
    for (int i = 0; i < 4; ++i) out.mean[i] = static_cast<uint32_t>(sum[i] / count);
    return out;
}

}  // namespace machlator::gfx::gl
