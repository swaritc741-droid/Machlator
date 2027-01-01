#include "gl_surface_texture.hpp"

#include <algorithm>
#include <memory>
#include <mutex>
#include <vector>

#include "../../core/logger.hpp"
#include "../../frameworks/frameworks_core.hpp"
#include "../metal/metal_runtime_surface_picture.hpp"
#include "gl_api.hpp"
#include "gl_surface_copy.hpp"

namespace machlator::gfx::gl {
namespace {

constexpr const char* kTag = "MLR_GL";
constexpr int64_t kMostWaitNs = 500'000'000;

struct Shown {
    const void* group;  // current_share_group()
    GLenum target;
    GLuint name;
    GLsizei width, height;
    std::shared_ptr<metal::SurfacePicture> picture;
    uint64_t taken = 0;  // SurfacePicture::newest when it was copied last
    PictureCopy copy;
};
std::mutex g_mtx;  // held over the GL calls and the wait below; nothing else is locked under it but Metal's completion lock
std::vector<Shown> g_shown;

// Of the current context's group; `names` null: all of a group whose last context is going, with everything in it.
void forget_locked(const void* group, const GLuint* names, GLsizei n) {
    std::erase_if(g_shown, [&](Shown& s) {
        if (s.group != group || (names && std::find(names, names + n, s.name) == names + n)) return false;
        if (names) s.copy.drop(egl());
        return true;
    });
    g_surface_textures.store(static_cast<uint32_t>(g_shown.size()), std::memory_order_relaxed);
}

void take(const Egl* e, Shown& s) {
    const metal::SurfacePicture& from = *s.picture;
    SharedPicture p;
    p.dma_buf = from.dma_buf;
    p.width = from.width, p.height = from.height;
    p.offset = from.memory.offset;
    p.memory = {from.memory.fd, from.memory.memory_size, from.memory.dedicated,
                from.memory.mapped ? static_cast<uint8_t*>(from.memory.mapped) + from.memory.offset : nullptr, from.memory.pitch};
    const bool first = s.copy.way() == PictureCopy::Way::kNotTried;
    s.copy.take(e, p, s.target, s.name, s.width, s.height, [] { return new_texture_name(); });
    if (!first) return;
    const char* const how = s.copy.way() == PictureCopy::Way::kGpu   ? "copied by the GPU"
                            : s.copy.way() == PictureCopy::Way::kCpu ? "copied by the CPU (slower: the driver shares no memory with OpenGL)"
                                                                     : "NOT shown: OpenGL takes its memory in no way";
    MLR_LOGI(kTag, "Texture %u: the first picture Metal drew into its IOSurface (%ux%u, for %dx%d) is here, %s", s.name, p.width, p.height,
             s.width, s.height, how);
}

void (*g_delete_textures)(GLsizei, const GLuint*) = nullptr;
void mac_glDeleteTextures(GLsizei n, const GLuint* names) {
    if (g_surface_textures.load(std::memory_order_relaxed) != 0 && n > 0 && names) {
        std::lock_guard lock(g_mtx);
        forget_locked(current_share_group(), names, n);
    }
    g_delete_textures(n, names);
}

}  // namespace

bool show_surface(const SurfaceImage& image, bool dma_buf) {
    const Egl* const e = egl();
    const GLenum binding = surface_binding(image.target);
    frameworks::SurfaceBytes bytes;
    GLint name = 0;
    if (e && binding) e->GetIntegerv(binding, &name);
    const char* const problem = !e || !copy_functions(e).ok                                        ? "the host GL lacks a function"
                                : !binding                                                         ? "not a 2D or rectangle target"
                                : name == 0                                                        ? "no texture is bound"
                                : !frameworks::io_surface_bytes(image.surface, image.plane, bytes) ? "no such surface or plane"
                                : image.width <= 0 || image.height <= 0 || static_cast<size_t>(image.width) > bytes.width ||
                                          static_cast<size_t>(image.height) > bytes.height
                                    ? "larger than the surface"
                                    : nullptr;
    static std::atomic<uint32_t> s_logs{0};
    if (problem || s_logs.fetch_add(1, std::memory_order_relaxed) < 8) {
        log_msg(problem ? LogLevel::Warn : LogLevel::Info, kTag,
                "CGLTexImageIOSurface2D: %dx%d of plane %u into texture %d (target 0x%x, internal 0x%x, format 0x%x, type 0x%x)%s%s", image.width,
                image.height, image.plane, name, image.target, image.internal_format, image.format, image.type, problem ? ": refused, " : "",
                problem ? problem : "");
    }
    if (problem) return false;

    // Its storage, holding what the CPU has put into the surface; four channels as 8 bits each, the picture's format.
    const CopyFn& f = copy_functions(e);
    const bool colors = pixel_bytes(image.format, GL_UNSIGNED_BYTE) == 4;
    const GLenum in = image.internal_format;
    const bool srgb = in == 0x8C40 /* SRGB */ || in == 0x8C41 /* SRGB8 */ || in == 0x8C42 /* SRGB_ALPHA */ || in == 0x8C43 /* SRGB8_ALPHA8 */;
    const GLenum storage = !colors ? in : srgb ? 0x8C43 : GL_RGBA8;
    const bool same = pixel_bytes(image.format, image.type) == bytes.element_bytes && bytes.row_bytes % bytes.element_bytes == 0;
    {
        const PlainUnpack rows(e, f, same ? static_cast<GLint>(bytes.row_bytes / bytes.element_bytes) : 0);
        f.TexImage2D(image.target, 0, static_cast<GLint>(storage), image.width, image.height, 0, image.format, image.type,
                     same ? bytes.at : nullptr);
    }
    if (image.target == GL_TEXTURE_2D) f.TexParameteri(GL_TEXTURE_2D, 0x813D /* MAX_LEVEL */, 0);  // whole with its one level

    const void* const group = current_share_group();
    const auto texture = static_cast<GLuint>(name);
    std::shared_ptr<metal::SurfacePicture> picture = colors ? metal::surface_picture(image.surface, image.plane, dma_buf) : nullptr;
    std::lock_guard lock(g_mtx);
    forget_locked(group, &texture, 1);
    if (picture) {
        g_shown.push_back({group, image.target, texture, image.width, image.height, std::move(picture), 0, {}});
        g_surface_textures.store(static_cast<uint32_t>(g_shown.size()), std::memory_order_relaxed);
    }
    return true;
}

void refresh_surface_textures(bool reads_framebuffer) {
    const void* const group = current_share_group();
    if (!group) return;
    const Egl* const e = egl();
    std::lock_guard lock(g_mtx);
    for (Shown& s : g_shown) {
        if (s.group != group || s.copy.way() == PictureCopy::Way::kNone) continue;
        const uint64_t newest = s.picture->newest.load(std::memory_order_acquire);
        if (newest == s.taken) continue;
        if (!metal::wait_for_submission(newest, 0)) {
            // The GPU still draws it. As on a Mac the reader gets the finished one; nobody else has to wait.
            if (!texture_in_use(e, copy_functions(e), s.target, s.name, reads_framebuffer)) continue;
            if (!metal::wait_for_submission(newest, kMostWaitNs)) {
                static std::atomic<uint32_t> s_late{0};
                if (s_late.fetch_add(1, std::memory_order_relaxed) < 4) {
                    MLR_LOGW(kTag, "Texture %u: the picture of its IOSurface was not drawn within %lld ms, the one before it is shown", s.name,
                             static_cast<long long>(kMostWaitNs / 1'000'000));
                }
                continue;
            }
        }
        take(e, s);
        s.taken = newest;
    }
}

void* surface_texture_delete_entry(void* host) {
    g_delete_textures = reinterpret_cast<void (*)(GLsizei, const GLuint*)>(host);
    return reinterpret_cast<void*>(&mac_glDeleteTextures);
}

void forget_surface_textures(const void* group) {
    if (g_surface_textures.load(std::memory_order_relaxed) == 0) return;
    std::lock_guard lock(g_mtx);
    forget_locked(group, nullptr, 0);
}

}  // namespace machlator::gfx::gl
