#include "gl_video_texture.hpp"

#include <mutex>
#include <vector>

#include "../../core/logger.hpp"
#include "gl_api.hpp"
#include "gl_surface_copy.hpp"

namespace machlator::gfx::gl {
namespace {

constexpr const char* kTag = "MLR_GL";
constexpr GLenum kBgra = 0x80E1, kWholeWordsReversed = 0x8367;  // GL_UNSIGNED_INT_8_8_8_8_REV: with BGRA, the bytes B G R A

struct Dropped {
    void* context;
    GLuint name;
};
std::mutex g_mtx;  // leaf
std::vector<Dropped> g_dropped;

}  // namespace

void drop_video_texture(void* context, uint32_t name) {
    if (!name) return;
    std::lock_guard lock(g_mtx);
    g_dropped.push_back({context, name});
}

uint32_t put_video_picture(void* context, uint32_t name, int had_w, int had_h, int w, int h, const uint8_t* bgra, size_t stride) {
    if (!context || !bgra || w <= 0 || h <= 0 || stride < static_cast<size_t>(w) * 4 || stride % 4 != 0) return 0;
    void* const before = current_context();
    if (before != context && !make_context_current(context)) return 0;
    const Egl* const e = egl();
    const CopyFn& f = copy_functions(e);
    if (f.ok) {
        std::vector<GLuint> gone;
        {
            std::lock_guard lock(g_mtx);
            std::erase_if(g_dropped, [&](const Dropped& d) {
                if (d.context == context) gone.push_back(d.name);
                return d.context == context;
            });
        }
        if (!gone.empty()) e->DeleteTextures(static_cast<GLsizei>(gone.size()), gone.data());

        GLint bound = 0;
        e->GetIntegerv(surface_binding(kVideoTextureTarget), &bound);
        const PlainUnpack rows(e, f, static_cast<GLint>(stride / 4));
        const bool fresh = !name || had_w != w || had_h != h;
        if (!name) e->GenTextures(1, &name);
        e->BindTexture(kVideoTextureTarget, name);
        if (fresh) {
            f.TexImage2D(kVideoTextureTarget, 0, GL_RGBA8, w, h, 0, kBgra, kWholeWordsReversed, bgra);
            f.TexParameteri(kVideoTextureTarget, 0x2801 /* MIN_FILTER */, 0x2601 /* LINEAR */);
            f.TexParameteri(kVideoTextureTarget, 0x2800 /* MAG_FILTER */, 0x2601);
            f.TexParameteri(kVideoTextureTarget, 0x2802 /* WRAP_S */, 0x812F /* CLAMP_TO_EDGE */);
            f.TexParameteri(kVideoTextureTarget, 0x2803 /* WRAP_T */, 0x812F);
        } else {
            f.TexSubImage2D(kVideoTextureTarget, 0, 0, 0, w, h, kBgra, kWholeWordsReversed, bgra);
        }
        e->BindTexture(kVideoTextureTarget, static_cast<GLuint>(bound));
    } else {
        MLR_LOGW(kTag, "A movie's picture: the host GL lacks a function for it");
        name = 0;
    }
    if (before != context) make_context_current(before);
    return name;
}

}  // namespace machlator::gfx::gl
