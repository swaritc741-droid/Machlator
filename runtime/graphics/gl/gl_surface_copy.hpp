#pragma once

#include <cstddef>
#include <iterator>
#include <type_traits>

#include "gl_frames.hpp"

// A picture of the runtime's Vulkan device into a texture of the game's (gl_surface_texture.hpp). The picture lies in a LINEAR
// image whose memory both APIs can reach. The game's texture cannot be that memory: it is a GL_TEXTURE_RECTANGLE as a rule,
// which takes no EGL image, and the game may give it another surface at any time. So a texture of our own stands over the
// memory and is copied into the game's. Header only: tests/test_gl_frames builds it against a PC's Zink.
namespace machlator::gfx::gl {

constexpr GLenum GL_TEXTURE_RECTANGLE = 0x84F5;

struct CopyFn {
    void (*PixelStorei)(GLenum, GLint);
    void (*BindBuffer)(GLenum, GLuint);
    void (*TexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void*);
    void (*TexSubImage2D)(GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void*);
    void (*TexParameteri)(GLenum, GLenum, GLint);
    void (*GetAttachmentParameteriv)(GLenum, GLenum, GLenum, GLint*);
    void (*CopyImageSubData)(GLuint, GLenum, GLint, GLint, GLint, GLint, GLuint, GLenum, GLint, GLint, GLint, GLint, GLsizei, GLsizei,
                             GLsizei);  // the only one a host GL may lack
    bool ok;
};
inline const CopyFn& copy_functions(const Egl* e) {
    static const CopyFn s_fn = [e] {
        CopyFn f{};
        const auto load = [&](auto& fn, const char* name) {
            fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(e->GetProcAddress(name));
            return fn != nullptr;
        };
        f.ok = load(f.PixelStorei, "glPixelStorei") && load(f.BindBuffer, "glBindBuffer") && load(f.TexImage2D, "glTexImage2D") &&
               load(f.TexSubImage2D, "glTexSubImage2D") && load(f.TexParameteri, "glTexParameteri") &&
               load(f.GetAttachmentParameteriv, "glGetFramebufferAttachmentParameteriv");
        load(f.CopyImageSubData, "glCopyImageSubData");
        return f;
    }();
    return s_fn;
}

// While it lives, pixels are read from the CPU's memory in rows of `row_length` pixels with nothing skipped, whatever the game
// set; its state comes back afterwards.
class PlainUnpack {
public:
    PlainUnpack(const Egl* e, const CopyFn& f, GLint row_length) : f_(f) {
        e->GetIntegerv(kUnpackBufferBinding, &buffer_);
        for (size_t i = 0; i < std::size(kState); ++i) {
            e->GetIntegerv(kState[i].name, &had_[i]);
            f.PixelStorei(kState[i].name, i == kRowLength ? row_length : kState[i].value);
        }
        if (buffer_) f.BindBuffer(kUnpackBuffer, 0);
    }
    ~PlainUnpack() {
        if (buffer_) f_.BindBuffer(kUnpackBuffer, static_cast<GLuint>(buffer_));
        for (size_t i = 0; i < std::size(kState); ++i) f_.PixelStorei(kState[i].name, had_[i]);
    }
    PlainUnpack(const PlainUnpack&) = delete;
    PlainUnpack& operator=(const PlainUnpack&) = delete;

private:
    static constexpr GLenum kUnpackBuffer = 0x88EC, kUnpackBufferBinding = 0x88EF;
    static constexpr struct {
        GLenum name;
        GLint value;
    } kState[] = {{0x0CF0 /* SWAP_BYTES */, 0}, {0x0CF1 /* LSB_FIRST */, 0}, {0x0CF2 /* ROW_LENGTH */, 0},
                  {0x0CF3 /* SKIP_ROWS */, 0},  {0x0CF4 /* SKIP_PIXELS */, 0}, {0x0CF5 /* ALIGNMENT */, 1}};
    static constexpr size_t kRowLength = 2;  // in kState
    const CopyFn& f_;
    GLint buffer_ = 0, had_[std::size(kState)] = {};
};

// What tells the texture bound to `target`; 0: no target a surface can have.
constexpr GLenum surface_binding(GLenum target) {
    return target == GL_TEXTURE_2D ? GL_TEXTURE_BINDING_2D : target == GL_TEXTURE_RECTANGLE ? 0x84F6 : 0;
}

// The bytes of a pixel given as `format` and `type`; 0: a pair not known here.
constexpr size_t pixel_bytes(GLenum format, GLenum type) {
    const size_t parts = format == 0x1908 /* RGBA */ || format == 0x80E1 /* BGRA */ ? 4
                         : format == 0x1907 /* RGB */ || format == 0x80E0 /* BGR */ ? 3
                         : format == 0x8227 /* RG */                                ? 2
                         : format == 0x1903 /* RED */ || format == 0x1909 || format == 0x1906 ? 1 : 0;
    switch (type) {
    case 0x1401 /* UNSIGNED_BYTE */: return parts;
    case 0x1403 /* UNSIGNED_SHORT */: case 0x140B /* HALF_FLOAT */: return parts * 2;
    case 0x1406 /* FLOAT */: return parts * 4;
    case 0x8367 /* 8_8_8_8_REV */: case 0x8035 /* 8_8_8_8 */: case 0x8368 /* 2_10_10_10_REV */: return parts == 4 ? 4 : 0;
    default: return 0;
    }
}

// Whether the next draw samples texture `name`, or (`reads`) the next copy reads it from a framebuffer. Asked only before the CPU
// waits for its picture: true for a texture that is merely bound does no harm.
inline bool texture_in_use(const Egl* e, const CopyFn& f, GLenum target, GLuint name, bool reads) {
    GLint at = 0;
    if (reads) {
        e->GetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &at);
        if (at == 0) return false;
        GLint buffer = 0, kind = 0;
        e->GetIntegerv(GL_READ_BUFFER, &buffer);
        if (buffer < static_cast<GLint>(GL_COLOR_ATTACHMENT0) || buffer > static_cast<GLint>(GL_COLOR_ATTACHMENT0) + 31) return false;
        f.GetAttachmentParameteriv(GL_READ_FRAMEBUFFER, static_cast<GLenum>(buffer), 0x8CD0 /* OBJECT_TYPE */, &kind);
        if (kind != 0x1702 /* TEXTURE */) return false;
        f.GetAttachmentParameteriv(GL_READ_FRAMEBUFFER, static_cast<GLenum>(buffer), 0x8CD1 /* OBJECT_NAME */, &at);
        return static_cast<GLuint>(at) == name;
    }
    GLint unit = 0;
    bool found = false;
    e->GetIntegerv(GL_ACTIVE_TEXTURE, &unit);
    for (GLenum i = 0; i < 16 && !found; ++i) {
        e->ActiveTexture(GL_TEXTURE0 + i);
        e->GetIntegerv(surface_binding(target), &at);
        found = static_cast<GLuint>(at) == name;
    }
    e->ActiveTexture(static_cast<GLenum>(unit));
    return found;
}

struct SharedPicture {
    LinearImage memory;       // RGBA, the first row on top
    uint64_t offset = 0;      // of the first row in a dma-buf
    bool dma_buf = false;     // memory.fd is one
    uint32_t width = 0, height = 0;
};

// The way of one picture into the game's textures, found with the first copy.
class PictureCopy {
public:
    enum class Way : uint8_t { kNotTried, kGpu, kCpu, kNone };
    Way way() const { return way_; }

    // Level 0 of texture `name` of `target`, which has w x h RGBA pixels of 8 bits, becomes the picture (its corner, if the
    // picture is larger). The GPU is done with the picture. `new_name`: names a texture of our own.
    template <typename NewName>
    void take(const Egl* e, const SharedPicture& p, GLenum target, GLuint name, GLsizei w, GLsizei h, NewName&& new_name) {
        const CopyFn& f = copy_functions(e);
        if (!f.ok) way_ = Way::kNone;
        w = std::min(w, static_cast<GLsizei>(p.width));
        h = std::min(h, static_cast<GLsizei>(p.height));
        if (way_ == Way::kNotTried) {
            // The memory of a driver without dma-bufs: whether both lay it out alike is seen by drawing a pattern over the
            // picture (layout_matches), so this first one goes by the CPU.
            if (!p.dma_buf && p.memory.pixels) upload(e, f, p, target, name, w, h);
            way_ = import(e, f, p, new_name) ? Way::kGpu : p.memory.pixels ? Way::kCpu : Way::kNone;
            if (!p.dma_buf) return;
            if (way_ == Way::kGpu) {
                while (e->GlGetError() != 0) {
                }
                copy(f, target, name, w, h);
                if (e->GlGetError() == 0) return;
                way_ = p.memory.pixels ? Way::kCpu : Way::kNone;
            }
        }
        if (way_ == Way::kGpu) copy(f, target, name, w, h);
        if (way_ == Way::kCpu) upload(e, f, p, target, name, w, h);
    }
    // In a context that shares its textures with the one of the first take().
    void drop(const Egl* e) {
        if (ours_) e->DeleteTextures(1, &ours_);
        ours_ = 0;
        way_ = Way::kNotTried;
    }

private:
    void copy(const CopyFn& f, GLenum target, GLuint name, GLsizei w, GLsizei h) const {
        f.CopyImageSubData(ours_, GL_TEXTURE_2D, 0, 0, 0, 0, name, target, 0, 0, 0, 0, w, h, 1);
    }
    static void upload(const Egl* e, const CopyFn& f, const SharedPicture& p, GLenum target, GLuint name, GLsizei w, GLsizei h) {
        GLint bound = 0;
        e->GetIntegerv(surface_binding(target), &bound);
        const PlainUnpack rows(e, f, static_cast<GLint>(p.memory.pitch / 4));
        e->BindTexture(target, name);
        f.TexSubImage2D(target, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, p.memory.pixels);
        e->BindTexture(target, static_cast<GLuint>(bound));
    }
    template <typename NewName>
    bool import(const Egl* e, const CopyFn& f, const SharedPicture& p, NewName&& new_name) {
        if (!f.CopyImageSubData || p.memory.fd < 0 || (!p.dma_buf && !can_import_memory_fd(e))) return false;
        GLint bound = 0;
        e->GetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
        ours_ = new_name();
        e->BindTexture(GL_TEXTURE_2D, ours_);
        bool ok = false;
        if (p.dma_buf) {
            const EGLImage image = import_dma_buf(e, p.memory.fd, p.offset, p.memory.pitch, p.width, p.height);
            ok = image != nullptr;
            if (ok) e->DestroyImage(e->dpy, image);  // the texture keeps the memory
        } else if (p.offset == 0 && import_memory_fd(e, p.memory, p.width, p.height)) {
            GLint drawn = 0;
            GLuint frame = 0;
            e->GetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &drawn);
            e->GenFramebuffers(1, &frame);
            e->BindFramebuffer(GL_DRAW_FRAMEBUFFER, frame);
            e->FramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ours_, 0);
            ok = e->CheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE &&
                 layout_matches(e, p.memory, p.width, p.height);
            e->BindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(drawn));
            e->DeleteFramebuffers(1, &frame);
        }
        // One level: a filter that wants more of them makes a texture incomplete, and glCopyImageSubData refuses it.
        f.TexParameteri(GL_TEXTURE_2D, 0x2801 /* MIN_FILTER */, 0x2601 /* LINEAR */);
        e->BindTexture(GL_TEXTURE_2D, static_cast<GLuint>(bound));
        if (!ok) drop(e);
        return ok;
    }

    Way way_ = Way::kNotTried;
    GLuint ours_ = 0;
};

}  // namespace machlator::gfx::gl
