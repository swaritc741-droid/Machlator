#include "gl_frame_shot.hpp"

#include <dlfcn.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <vector>

#include "../../core/logger.hpp"
#include "gl_api.hpp"
#include "gl_host.hpp"
#include "gl_surface_texture.hpp"

namespace machlator::gfx::gl {
namespace {

constexpr const char* kTag = "MLR_GL";
constexpr uint32_t kMostCalls = 3000;       // of one frame; the rest is counted only
constexpr double kMostSeconds = 25.0;       // from then on no pictures are taken: the game stands still meanwhile
constexpr uint32_t kMostTextures = 64;
constexpr uint32_t kCallPictureWidth = 480;  // a call's picture; a target's last one has its full size

constexpr GLenum GL_VIEWPORT = 0x0BA2, GL_BLEND = 0x0BE2, GL_DEPTH_TEST = 0x0B71, GL_DEPTH_FUNC = 0x0B74, GL_DEPTH_WRITEMASK = 0x0B72,
                 GL_CULL_FACE = 0x0B44, GL_CULL_FACE_MODE = 0x0B45, GL_FRONT_FACE = 0x0B46, GL_STENCIL_TEST = 0x0B90,
                 GL_ALPHA_TEST = 0x0BC0, GL_ALPHA_TEST_FUNC = 0x0BC1, GL_ALPHA_TEST_REF = 0x0BC2, GL_BLEND_SRC_RGB = 0x80C9,
                 GL_BLEND_DST_RGB = 0x80C8, GL_BLEND_SRC_ALPHA = 0x80CB, GL_BLEND_DST_ALPHA = 0x80CA, GL_BLEND_EQUATION_RGB = 0x8009,
                 GL_CURRENT_PROGRAM = 0x8B8D, GL_MODELVIEW_MATRIX = 0x0BA6, GL_PROJECTION_MATRIX = 0x0BA7, GL_CURRENT_COLOR = 0x0B00,
                 GL_VERTEX_ARRAY = 0x8074, GL_COLOR_ARRAY = 0x8076, GL_TEXTURE_COORD_ARRAY = 0x8078,
                 GL_VERTEX_PROGRAM_ARB = 0x8620, GL_FRAGMENT_PROGRAM_ARB = 0x8804, GL_PROGRAM_BINDING_ARB = 0x8677,
                 GL_PROGRAM_LENGTH_ARB = 0x8627, GL_PROGRAM_STRING_ARB = 0x8628, GL_DRAW_BUFFER0 = 0x8825, GL_SAMPLES = 0x80A9,
                 GL_ACTIVE_UNIFORMS = 0x8B86, GL_SHADER_SOURCE_LENGTH = 0x8B88, GL_SHADER_TYPE = 0x8B4F,
                 GL_VERTEX_ATTRIB_ARRAY_ENABLED = 0x8622, GL_ATTACHMENT_TYPE = 0x8CD0, GL_ATTACHMENT_NAME = 0x8CD1,
                 GL_ATTACHMENT_LEVEL = 0x8CD2, GL_ATTACHMENT_COMPONENT_TYPE = 0x8211, GL_DEPTH_ATTACHMENT = 0x8D00,
                 GL_TEXTURE = 0x1702, GL_RENDERBUFFER = 0x8D41, GL_TEXTURE_WIDTH = 0x1000, GL_TEXTURE_HEIGHT = 0x1001,
                 GL_TEXTURE_INTERNAL_FORMAT = 0x1003, GL_RENDERBUFFER_WIDTH = 0x8D42, GL_RENDERBUFFER_HEIGHT = 0x8D43,
                 GL_RENDERBUFFER_INTERNAL_FORMAT = 0x8D44, GL_RENDERBUFFER_BINDING = 0x8CA7, GL_TEXTURE_CUBE_MAP_POSITIVE_X = 0x8515,
                 GL_FLOAT = 0x1406, GL_INT = 0x1404,
                 GL_UNSIGNED_INT = 0x1405, GL_DEPTH_COMPONENT = 0x1902, GL_RGBA16F = 0x881A, GL_TEXTURE_CUBE_MAP = 0x8513,
                 GL_TEXTURE_BINDING_CUBE = 0x8514, GL_TEXTURE_BINDING_3D = 0x806A, GL_TEXTURE_BINDING_1D = 0x8068,
                 GL_TEXTURE_BINDING_2D_ARRAY = 0x8C1D, GL_TEXTURE_BINDING_RECTANGLE = 0x84F6, GL_TEXTURE_BINDING_2D_MS = 0x9104,
                 GL_TEXTURE_BINDING_BUFFER = 0x8C2C;

// The functions only this file needs; one that the host lacks stays null and its line is left out.
struct Fn {
    void (*GetFloatv)(GLenum, float*);
    void (*GetProgramiv)(GLuint, GLenum, GLint*);
    void (*GetActiveUniform)(GLuint, GLuint, GLsizei, GLsizei*, GLint*, GLenum*, char*);
    GLint (*GetUniformLocation)(GLuint, const char*);
    void (*GetUniformiv)(GLuint, GLint, GLint*);
    void (*GetUniformfv)(GLuint, GLint, float*);
    void (*GetAttachedShaders)(GLuint, GLsizei, GLsizei*, GLuint*);
    void (*GetShaderiv)(GLuint, GLenum, GLint*);
    void (*GetShaderSource)(GLuint, GLsizei, GLsizei*, char*);
    void (*GetVertexAttribiv)(GLuint, GLenum, GLint*);
    void (*GetFramebufferAttachmentParameteriv)(GLenum, GLenum, GLenum, GLint*);
    void (*GetTexLevelParameteriv)(GLenum, GLint, GLenum, GLint*);
    void (*GetTexImage)(GLenum, GLint, GLenum, GLenum, void*);
    void (*BindRenderbuffer)(GLenum, GLuint);
    void (*GetRenderbufferParameteriv)(GLenum, GLenum, GLint*);
    void (*TexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void*);
    void (*GetProgramivARB)(GLenum, GLenum, GLint*);
    void (*GetProgramStringARB)(GLenum, GLenum, void*);
    void (*GetProgramLocalParameterfvARB)(GLenum, GLuint, float*);
};
const Fn& fn() {
    static const Fn f = [] {
        Fn x{};
        const Egl* e = egl();
        auto get = [&](auto& out, const char* name) { out = reinterpret_cast<std::decay_t<decltype(out)>>(e->GetProcAddress(name)); };
        get(x.GetFloatv, "glGetFloatv");
        get(x.GetProgramiv, "glGetProgramiv");
        get(x.GetActiveUniform, "glGetActiveUniform");
        get(x.GetUniformLocation, "glGetUniformLocation");
        get(x.GetUniformiv, "glGetUniformiv");
        get(x.GetUniformfv, "glGetUniformfv");
        get(x.GetAttachedShaders, "glGetAttachedShaders");
        get(x.GetShaderiv, "glGetShaderiv");
        get(x.GetShaderSource, "glGetShaderSource");
        get(x.GetVertexAttribiv, "glGetVertexAttribiv");
        get(x.GetFramebufferAttachmentParameteriv, "glGetFramebufferAttachmentParameteriv");
        get(x.GetTexLevelParameteriv, "glGetTexLevelParameteriv");
        get(x.GetTexImage, "glGetTexImage");
        get(x.BindRenderbuffer, "glBindRenderbuffer");
        get(x.GetRenderbufferParameteriv, "glGetRenderbufferParameteriv");
        get(x.TexImage2D, "glTexImage2D");
        get(x.GetProgramivARB, "glGetProgramivARB");
        get(x.GetProgramStringARB, "glGetProgramStringARB");
        get(x.GetProgramLocalParameterfvARB, "glGetProgramLocalParameterfvARB");
        return x;
    }();
    return f;
}

double now_s() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// ---- PNG -------------------------------------------------------------------------------------------------------------

uint32_t crc_of(const uint8_t* p, size_t n, uint32_t c) {
    static const auto table = [] {
        std::vector<uint32_t> t(256);
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t v = i;
            for (int k = 0; k < 8; ++k) v = v & 1 ? 0xEDB88320u ^ (v >> 1) : v >> 1;
            t[i] = v;
        }
        return t;
    }();
    c = ~c;
    for (size_t i = 0; i < n; ++i) c = table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return ~c;
}

// Compressed by the system's zlib when it is there, else stored.
std::vector<uint8_t> zlib_stream(const std::vector<uint8_t>& raw) {
    using Compress = int (*)(uint8_t*, unsigned long*, const uint8_t*, unsigned long, int);
    static const auto compress2 = [] {
        void* z = dlopen("libz.so", RTLD_NOW);
        if (!z) z = dlopen("libz.so.1", RTLD_NOW);
        return z ? reinterpret_cast<Compress>(dlsym(z, "compress2")) : nullptr;
    }();
    if (compress2) {
        std::vector<uint8_t> out(raw.size() + raw.size() / 1000 + 64);
        unsigned long n = static_cast<unsigned long>(out.size());
        if (compress2(out.data(), &n, raw.data(), static_cast<unsigned long>(raw.size()), 1) == 0) {
            out.resize(n);
            return out;
        }
    }
    std::vector<uint8_t> out{0x78, 0x01};
    uint32_t a = 1, b = 0;
    for (size_t at = 0; at < raw.size() || at == 0;) {
        const size_t n = std::min<size_t>(raw.size() - at, 65535);
        const bool last = at + n >= raw.size();
        for (const size_t v : {size_t{last}, n & 0xFF, n >> 8, ~n & 0xFF, (~n >> 8) & 0xFF}) out.push_back(static_cast<uint8_t>(v));
        for (size_t i = at; i < at + n; ++i) a = (a + raw[i]) % 65521, b = (b + a) % 65521;
        out.insert(out.end(), raw.begin() + static_cast<ptrdiff_t>(at), raw.begin() + static_cast<ptrdiff_t>(at + n));
        at += n;
        if (last) break;
    }
    for (const uint32_t v : {b >> 8, b, a >> 8, a}) out.push_back(static_cast<uint8_t>(v));
    return out;
}

// RGBA of 8 bits with its rows from the bottom up, as GL reads them, written without alpha and at most `most_width` wide.
void write_png(const std::string& path, const std::vector<uint8_t>& rgba, uint32_t w, uint32_t h, uint32_t most_width, bool with_alpha = false) {
    const uint32_t step = most_width && w > most_width ? (w + most_width - 1) / most_width : 1;
    const uint32_t ow = w / step, oh = h / step, bpp = with_alpha ? 4 : 3;
    if (!ow || !oh) return;
    std::vector<uint8_t> raw;
    raw.reserve(size_t{oh} * (size_t{ow} * bpp + 1));
    for (uint32_t y = 0; y < oh; ++y) {
        raw.push_back(0);
        for (uint32_t x = 0; x < ow; ++x) {
            uint32_t sum[4] = {};
            for (uint32_t j = 0; j < step; ++j) {
                const uint8_t* p = &rgba[(size_t{h - 1 - (y * step + j)} * w + size_t{x} * step) * 4];
                for (uint32_t i = 0; i < step; ++i, p += 4) {
                    for (int k = 0; k < 4; ++k) sum[k] += p[k];
                }
            }
            for (uint32_t k = 0; k < bpp; ++k) raw.push_back(static_cast<uint8_t>(sum[k] / (step * step)));
        }
    }
    const std::vector<uint8_t> z = zlib_stream(raw);
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return;
    auto be = [](uint8_t* p, uint32_t v) { p[0] = uint8_t(v >> 24), p[1] = uint8_t(v >> 16), p[2] = uint8_t(v >> 8), p[3] = uint8_t(v); };
    auto chunk = [&](const char* type, const uint8_t* data, size_t n) {
        uint8_t head[8], tail[4];
        be(head, static_cast<uint32_t>(n));
        std::memcpy(head + 4, type, 4);
        uint32_t c = crc_of(head + 4, 4, 0);
        c = crc_of(data, n, c);
        be(tail, c);
        std::fwrite(head, 1, 8, f);
        std::fwrite(data, 1, n, f);
        std::fwrite(tail, 1, 4, f);
    };
    std::fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
    uint8_t ihdr[13] = {};
    be(ihdr, ow);
    be(ihdr + 4, oh);
    ihdr[8] = 8;
    ihdr[9] = with_alpha ? 6 : 2;
    chunk("IHDR", ihdr, sizeof(ihdr));
    chunk("IDAT", z.data(), z.size());
    chunk("IEND", nullptr, 0);
    std::fclose(f);
}

// ---- The frame -------------------------------------------------------------------------------------------------------

struct Uniform {
    std::string name;
    GLenum type = 0;
    GLint size = 0, location = -1;
};
struct Picture {
    uint32_t w = 0, h = 0;
    std::vector<uint8_t> rgba;
};
struct Shot {
    std::string dir;
    FILE* text = nullptr;
    double began = 0, reading = 0;
    uint32_t calls = 0, idle = 0, unread = 0, pictures = 0, width = 0, height = 0;
    bool late = false;
    uint64_t target = ~uint64_t{0};             // the one the last call drew to
    std::map<uint64_t, Picture> last;           // by target: what it held after the last call
    std::map<GLuint, std::vector<Uniform>> uniforms;
    std::set<GLuint> arb_programs[2];
    std::set<GLuint> flat_textures;  // those the calls read, of the kind GL_TEXTURE_2D
    std::set<GLuint> textures;       // all of them
};

enum State : int { kIdle, kWanted, kRecording };
std::atomic<int> g_state{kIdle};
std::atomic<bool> g_shows{false};
std::mutex g_mtx;  // everything below; leaf but for the logger
std::string g_label, g_dir, g_watched, g_watched_dir;
std::unique_ptr<Shot> g_shot;

__attribute__((format(printf, 2, 3))) void put(std::string& out, const char* format, ...) {
    char b[512];
    va_list a;
    va_start(a, format);
    const int n = std::vsnprintf(b, sizeof(b), format, a);
    va_end(a);
    if (n > 0) out.append(b, std::min<size_t>(static_cast<size_t>(n), sizeof(b) - 1));
}

GLint get_int(GLenum what) {
    GLint v[4] = {};
    egl()->GetIntegerv(what, v);
    return v[0];
}

// Size and format of a level of the texture bound to the current unit; zeros for one that is not there.
struct Level {
    GLint w = 0, h = 0, format = 0;
};
Level level_of(GLenum target, GLint level) {
    Level l;
    const Fn& f = fn();
    if (!f.GetTexLevelParameteriv) return l;
    f.GetTexLevelParameteriv(target, level, GL_TEXTURE_WIDTH, &l.w);
    f.GetTexLevelParameteriv(target, level, GL_TEXTURE_HEIGHT, &l.h);
    f.GetTexLevelParameteriv(target, level, GL_TEXTURE_INTERNAL_FORMAT, &l.format);
    return l;
}

// A texture in the place of the game's one on the current unit. One of another kind stays out (a GL error, dropped here).
class FlatTexture {
public:
    explicit FlatTexture(GLuint name) : old_(static_cast<GLuint>(get_int(GL_TEXTURE_BINDING_2D))) {
        egl()->BindTexture(GL_TEXTURE_2D, name);
        in_ = static_cast<GLuint>(get_int(GL_TEXTURE_BINDING_2D)) == name;
    }
    ~FlatTexture() {
        const Egl* e = egl();
        e->BindTexture(GL_TEXTURE_2D, old_);
        if (e->GlGetError) while (e->GlGetError() != 0) {}
    }
    FlatTexture(const FlatTexture&) = delete;
    FlatTexture& operator=(const FlatTexture&) = delete;
    explicit operator bool() const { return in_; }

private:
    GLuint old_;
    bool in_ = false;
};

// The pixels the current draw framebuffer holds in its first color buffer, as 8 bits a channel.
struct Target {
    uint64_t key = 0;  // framebuffer, and its texture: Unity puts another texture into the same framebuffer
    GLint fb = 0, buffer = 0, samples = 0;
    uint32_t w = 0, h = 0;
    GLint format = 0, type = 0, name = 0, level = 0, depth = 0;
    bool texture = false;
};
Target target_now(const Shot& s) {
    const Fn& f = fn();
    Target t;
    t.fb = get_int(GL_DRAW_FRAMEBUFFER_BINDING);
    t.buffer = get_int(GL_DRAW_BUFFER0);
    t.samples = get_int(GL_SAMPLES);
    if (t.fb == 0) {
        t.w = s.width, t.h = s.height;
        return t;
    }
    const GLenum at = t.buffer ? static_cast<GLenum>(t.buffer) : GL_DEPTH_ATTACHMENT;
    auto ask = [&](GLenum attachment, GLenum what) {
        GLint v = 0;
        if (f.GetFramebufferAttachmentParameteriv) f.GetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, attachment, what, &v);
        return v;
    };
    const auto kind = static_cast<GLenum>(ask(at, GL_ATTACHMENT_TYPE));
    if (kind == GL_TEXTURE || kind == GL_RENDERBUFFER) {
        t.name = ask(at, GL_ATTACHMENT_NAME);
        if (t.buffer) t.type = ask(at, GL_ATTACHMENT_COMPONENT_TYPE);
        GLint w = 0, h = 0;
        if (kind == GL_TEXTURE) {
            t.texture = true;
            t.level = ask(at, GL_ATTACHMENT_LEVEL);
            if (const FlatTexture bound(static_cast<GLuint>(t.name)); bound) {
                const Level l = level_of(GL_TEXTURE_2D, t.level);
                w = l.w, h = l.h, t.format = l.format;
            }
        } else if (f.BindRenderbuffer && f.GetRenderbufferParameteriv) {
            const GLint old = get_int(GL_RENDERBUFFER_BINDING);
            f.BindRenderbuffer(GL_RENDERBUFFER, static_cast<GLuint>(t.name));
            f.GetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_WIDTH, &w);
            f.GetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_HEIGHT, &h);
            f.GetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_INTERNAL_FORMAT, &t.format);
            f.BindRenderbuffer(GL_RENDERBUFFER, static_cast<GLuint>(old));
        }
        t.w = static_cast<uint32_t>(std::max(w, 0)), t.h = static_cast<uint32_t>(std::max(h, 0));
    }
    if (static_cast<GLenum>(ask(GL_DEPTH_ATTACHMENT, GL_ATTACHMENT_TYPE)) != 0) t.depth = ask(GL_DEPTH_ATTACHMENT, GL_ATTACHMENT_NAME);
    t.key = uint64_t{static_cast<uint32_t>(t.fb)} << 40 | uint64_t{static_cast<uint32_t>(t.name)} << 8 | static_cast<uint32_t>(t.level & 0xFF);
    return t;
}

// How the game wants pixels packed, set aside while they are read here.
class PlainPacking {
public:
    PlainPacking() {
        const Egl* e = egl();
        buffer_ = get_int(GL_PIXEL_PACK_BUFFER_BINDING);
        if (buffer_ && e->BindBuffer) e->BindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        for (size_t i = 0; i < std::size(kNames); ++i) {
            old_[i] = get_int(kNames[i]);
            const GLint plain = kNames[i] == GL_PACK_ALIGNMENT ? 1 : 0;
            if (old_[i] != plain) e->PixelStorei(kNames[i], plain);
        }
    }
    ~PlainPacking() {
        const Egl* e = egl();
        for (size_t i = 0; i < std::size(kNames); ++i) {
            if (old_[i] != (kNames[i] == GL_PACK_ALIGNMENT ? 1 : 0)) e->PixelStorei(kNames[i], old_[i]);
        }
        if (buffer_ && e->BindBuffer) e->BindBuffer(GL_PIXEL_PACK_BUFFER, static_cast<GLuint>(buffer_));
    }
    PlainPacking(const PlainPacking&) = delete;
    PlainPacking& operator=(const PlainPacking&) = delete;

private:
    static constexpr GLenum kNames[] = {GL_PACK_SWAP_BYTES, GL_PACK_LSB_FIRST, GL_PACK_ROW_LENGTH, GL_PACK_SKIP_ROWS, GL_PACK_SKIP_PIXELS,
                                        GL_PACK_ALIGNMENT};
    GLint old_[std::size(kNames)] = {};
    GLint buffer_ = 0;
};

// Floats to 8 bits a channel; `said` gets their range when it goes past what a picture can show.
std::vector<uint8_t> to_bytes(const std::vector<float>& v, std::string& said) {
    std::vector<uint8_t> out(v.size());
    float lo = 0, hi = 0;
    size_t nan = 0;
    for (size_t i = 0; i < v.size(); ++i) {
        const float x = v[i];
        if (!std::isfinite(x)) {
            ++nan;
            out[i] = 255;
            continue;
        }
        if (i % 4 != 3) lo = std::min(lo, x), hi = std::max(hi, x);
        out[i] = static_cast<uint8_t>(std::clamp(x, 0.0f, 1.0f) * 255.0f + 0.5f);
    }
    if (lo < 0 || hi > 1) put(said, ", colors from %.3g to %.3g", static_cast<double>(lo), static_cast<double>(hi));
    if (nan) put(said, ", %zu VALUES THAT ARE NO NUMBERS", nan);
    return out;
}

// False with the reason in `said`.
bool read_target(const Target& t, Picture& out, std::string& said) {
    const Egl* e = egl();
    if (!e->ReadPixels || !e->PixelStorei) return false;
    if (t.buffer == 0) return said += ", no color buffer", false;
    if (!t.w || !t.h || t.w > 8192 || t.h > 8192) return said += ", size unknown: not read", false;
    if (static_cast<GLenum>(t.type) == GL_INT || static_cast<GLenum>(t.type) == GL_UNSIGNED_INT) return said += ", whole numbers: not read", false;
    const PlainPacking packing;
    const GLint read_fb = get_int(GL_READ_FRAMEBUFFER_BINDING);
    const bool real = static_cast<GLenum>(t.type) == GL_FLOAT;
    GLuint texture = 0, fb = 0;
    e->BindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(t.fb));
    const GLint read_buffer = get_int(GL_READ_BUFFER);
    e->ReadBuffer(t.fb ? static_cast<GLenum>(t.buffer) : static_cast<GLenum>(GL_FRONT));
    if (t.fb && t.samples > 0 && fn().TexImage2D) {  // several samples a pixel cannot be read: put together first
        const GLint bound = get_int(GL_TEXTURE_BINDING_2D);
        e->GenTextures(1, &texture);
        e->BindTexture(GL_TEXTURE_2D, texture);
        fn().TexImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(real ? GL_RGBA16F : GL_RGBA8), static_cast<GLsizei>(t.w), static_cast<GLsizei>(t.h), 0, GL_RGBA,
                        real ? GL_FLOAT : GL_UNSIGNED_BYTE, nullptr);
        e->BindTexture(GL_TEXTURE_2D, static_cast<GLuint>(bound));
        e->GenFramebuffers(1, &fb);
        e->BindFramebuffer(GL_DRAW_FRAMEBUFFER, fb);
        e->FramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
        const bool scissor = e->IsEnabled(GL_SCISSOR_TEST);
        if (scissor) e->Disable(GL_SCISSOR_TEST);
        const GLint w = static_cast<GLint>(t.w), h = static_cast<GLint>(t.h);
        e->BlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        if (scissor) e->Enable(GL_SCISSOR_TEST);
        e->BindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(t.fb));
        e->BindFramebuffer(GL_READ_FRAMEBUFFER, fb);
    }
    out.w = t.w, out.h = t.h;
    const size_t n = size_t{t.w} * t.h * 4;
    if (e->GlGetError) while (e->GlGetError() != 0) {}
    if (real) {
        std::vector<float> v(n);
        e->ReadPixels(0, 0, static_cast<GLsizei>(t.w), static_cast<GLsizei>(t.h), GL_RGBA, GL_FLOAT, v.data());
        out.rgba = to_bytes(v, said);
    } else {
        out.rgba.resize(n);
        e->ReadPixels(0, 0, static_cast<GLsizei>(t.w), static_cast<GLsizei>(t.h), GL_RGBA, GL_UNSIGNED_BYTE, out.rgba.data());
    }
    const GLenum err = e->GlGetError ? e->GlGetError() : 0;
    if (fb) {
        e->BindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(t.fb));
        e->DeleteFramebuffers(1, &fb);
        e->DeleteTextures(1, &texture);
    }
    e->ReadBuffer(static_cast<GLenum>(read_buffer));
    e->BindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(read_fb));
    if (err) return put(said, ", not read (GL error 0x%x)", err), false;
    return true;
}

// What a call changed: how many pixels, inside which rectangle, their mean color before and after.
std::string difference(const Picture* before, const Picture& after, bool& changed) {
    const uint32_t* a = before ? reinterpret_cast<const uint32_t*>(before->rgba.data()) : nullptr;
    const uint32_t* b = reinterpret_cast<const uint32_t*>(after.rgba.data());
    uint64_t n = 0, was[4] = {}, is[4] = {};
    uint32_t x0 = after.w, y0 = after.h, x1 = 0, y1 = 0;
    for (uint32_t y = 0; y < after.h; ++y) {
        const size_t row = size_t{y} * after.w;
        if (a && std::memcmp(a + row, b + row, size_t{after.w} * 4) == 0) continue;
        for (uint32_t x = 0; x < after.w; ++x) {
            if (a && a[row + x] == b[row + x]) continue;
            ++n;
            x0 = std::min(x0, x), x1 = std::max(x1, x), y0 = std::min(y0, y), y1 = std::max(y1, y);
            for (int k = 0; k < 4; ++k) {
                is[k] += (b[row + x] >> (8 * k)) & 0xFF;
                if (a) was[k] += (a[row + x] >> (8 * k)) & 0xFF;
            }
        }
    }
    changed = n != 0;
    std::string out;
    if (!n) return "CHANGES NOTHING";
    put(out, a ? "changes %.2f %% of it, x %u..%u y %u..%u" : "first look at it: %.2f %%, x %u..%u y %u..%u",
        100.0 * static_cast<double>(n) / (static_cast<double>(after.w) * after.h), x0, x1, y0, y1);
    if (a) put(out, ", mean color %llu %llu %llu %llu ->", static_cast<unsigned long long>(was[0] / n), static_cast<unsigned long long>(was[1] / n),
               static_cast<unsigned long long>(was[2] / n), static_cast<unsigned long long>(was[3] / n));
    else out += ", mean color";
    put(out, " %llu %llu %llu %llu", static_cast<unsigned long long>(is[0] / n), static_cast<unsigned long long>(is[1] / n),
        static_cast<unsigned long long>(is[2] / n), static_cast<unsigned long long>(is[3] / n));
    return out;
}

const std::vector<Uniform>& uniforms_of(Shot& s, GLuint program) {
    auto [it, added] = s.uniforms.try_emplace(program);
    const Fn& f = fn();
    if (!added || !f.GetProgramiv || !f.GetActiveUniform || !f.GetUniformLocation) return it->second;
    GLint n = 0;
    f.GetProgramiv(program, GL_ACTIVE_UNIFORMS, &n);
    for (GLint i = 0; i < std::min(n, 512); ++i) {
        char name[256] = {};
        GLsizei len = 0;
        Uniform u;
        f.GetActiveUniform(program, static_cast<GLuint>(i), sizeof(name), &len, &u.size, &u.type, name);
        u.name = name;
        u.location = f.GetUniformLocation(program, name);
        it->second.push_back(u);
    }
    return it->second;
}

// The binding a sampler type looks at; 0 = not a sampler.
GLenum binding_of(GLenum type) {
    switch (type) {
        case 0x8B5D: return GL_TEXTURE_BINDING_1D;                                  // sampler1D
        case 0x8B5E: case 0x8B62: case 0x8DCA: case 0x8DD2: return GL_TEXTURE_BINDING_2D;  // sampler2D, its shadow, i, u
        case 0x8B5F: case 0x8DCB: case 0x8DD3: return GL_TEXTURE_BINDING_3D;
        case 0x8B60: case 0x8DC5: case 0x8DCC: case 0x8DD4: return GL_TEXTURE_BINDING_CUBE;
        case 0x8B61: return GL_TEXTURE_BINDING_1D;
        case 0x8B63: case 0x8B64: return GL_TEXTURE_BINDING_RECTANGLE;
        case 0x8DC1: case 0x8DC4: case 0x8DCF: case 0x8DD7: return GL_TEXTURE_BINDING_2D_ARRAY;
        case 0x9108: return GL_TEXTURE_BINDING_2D_MS;
        case 0x8DC2: case 0x8DD0: case 0x8DD8: return GL_TEXTURE_BINDING_BUFFER;
        default: return 0;
    }
}
int floats_of(GLenum type) {
    switch (type) {
        case GL_FLOAT: return 1;
        case 0x8B50: return 2;
        case 0x8B51: return 3;
        case 0x8B52: return 4;
        case 0x8B5A: return 4;
        case 0x8B5B: return 9;
        case 0x8B5C: return 16;
        default: return 0;
    }
}

// The target a binding belongs to, for questions about its first level; 0 = no question to ask.
GLenum target_of(GLenum binding) {
    switch (binding) {
        case GL_TEXTURE_BINDING_1D: return 0x0DE0;
        case GL_TEXTURE_BINDING_2D: return GL_TEXTURE_2D;
        case GL_TEXTURE_BINDING_3D: return 0x806F;
        case GL_TEXTURE_BINDING_CUBE: return GL_TEXTURE_CUBE_MAP_POSITIVE_X;
        case GL_TEXTURE_BINDING_2D_ARRAY: return 0x8C1A;
        case GL_TEXTURE_BINDING_RECTANGLE: return 0x84F5;
        case GL_TEXTURE_BINDING_2D_MS: return 0x9100;
        default: return 0;
    }
}

// What is bound to the current unit.
std::string bound_here(Shot& s, GLenum binding) {
    const GLint name = get_int(binding);
    if (!name) return "NONE";
    const Level l = target_of(binding) ? level_of(target_of(binding), 0) : Level{};
    std::string out;
    put(out, "texture %d (%d x %d, 0x%x)", name, l.w, l.h, static_cast<unsigned>(l.format));
    if (!l.w) out += " WITHOUT A FIRST LEVEL";
    s.textures.insert(static_cast<GLuint>(name));
    if (binding == GL_TEXTURE_BINDING_2D) s.flat_textures.insert(static_cast<GLuint>(name));
    return out;
}

std::string bound_at(Shot& s, GLint unit, GLenum binding) {
    const Egl* e = egl();
    const GLint active = get_int(GL_ACTIVE_TEXTURE);
    e->ActiveTexture(GL_TEXTURE0 + static_cast<GLenum>(unit));
    std::string out = bound_here(s, binding);
    e->ActiveTexture(static_cast<GLenum>(active));
    return out;
}

void put_floats(std::string& out, const float* v, int n) {
    for (int i = 0; i < n; ++i) put(out, "%s%.5g", i ? " " : "", static_cast<double>(v[i]));
}

void describe_program(Shot& s, std::string& out, bool core) {
    const Egl* e = egl();
    const Fn& f = fn();
    const GLint program = get_int(GL_CURRENT_PROGRAM);
    if (program) {
        put(out, "  program %d\n", program);
        for (const Uniform& u : uniforms_of(s, static_cast<GLuint>(program))) {
            if (u.location < 0) continue;  // a built-in one, or in a block
            if (const GLenum binding = binding_of(u.type)) {
                GLint unit = 0;
                if (f.GetUniformiv) f.GetUniformiv(static_cast<GLuint>(program), u.location, &unit);
                put(out, "    %s = unit %d: %s\n", u.name.c_str(), unit, bound_at(s, unit, binding).c_str());
            } else if (const int n = floats_of(u.type); n && f.GetUniformfv) {
                float v[16] = {};
                f.GetUniformfv(static_cast<GLuint>(program), u.location, v);
                put(out, "    %s%s = ", u.name.c_str(), u.size > 1 ? " (the first)" : "");
                put_floats(out, v, n);
                out += '\n';
            } else if (f.GetUniformiv) {
                GLint v[16] = {};
                f.GetUniformiv(static_cast<GLuint>(program), u.location, v);
                put(out, "    %s = %d (type 0x%x)\n", u.name.c_str(), v[0], u.type);
            }
        }
        return;
    }
    if (core) {
        out += "  NO PROGRAM\n";
        return;
    }
    bool fixed = true;
    for (int i = 0; i < 2 && f.GetProgramivARB; ++i) {
        const GLenum kind = i ? GL_FRAGMENT_PROGRAM_ARB : GL_VERTEX_PROGRAM_ARB;
        if (!e->IsEnabled(kind)) continue;
        GLint name = 0;
        f.GetProgramivARB(kind, GL_PROGRAM_BINDING_ARB, &name);
        put(out, "  %s program %d (ARB assembly)\n", i ? "fragment" : "vertex", name);
        if (i) fixed = false;
        if (s.arb_programs[i].insert(static_cast<GLuint>(name)).second && f.GetProgramStringARB) {
            GLint len = 0;
            f.GetProgramivARB(kind, GL_PROGRAM_LENGTH_ARB, &len);
            std::string text(static_cast<size_t>(std::max(len, 0)), '\0');
            if (len > 0) f.GetProgramStringARB(kind, GL_PROGRAM_STRING_ARB, text.data());
            if (FILE* p = std::fopen((s.dir + (i ? "/fragment_" : "/vertex_") + std::to_string(name) + ".arb").c_str(), "wb")) {
                std::fwrite(text.data(), 1, text.size(), p);
                std::fclose(p);
            }
        }
        for (GLuint k = 0; k < 64 && f.GetProgramLocalParameterfvARB; ++k) {
            float v[4] = {};
            f.GetProgramLocalParameterfvARB(kind, k, v);
            if (v[0] == 0 && v[1] == 0 && v[2] == 0 && v[3] == 0) continue;
            put(out, "    local[%u] = ", k);
            put_floats(out, v, 4);
            out += '\n';
        }
    }
    if (fixed) out += "  no fragment program: the fixed pipeline\n";
    const GLint active = get_int(GL_ACTIVE_TEXTURE);
    for (GLint unit = 0; unit < 8; ++unit) {
        e->ActiveTexture(GL_TEXTURE0 + static_cast<GLenum>(unit));
        const GLint flat = get_int(GL_TEXTURE_BINDING_2D), cube = get_int(GL_TEXTURE_BINDING_CUBE);
        const bool on = e->IsEnabled(GL_TEXTURE_2D);
        if (flat && (!fixed || on)) put(out, "    unit %d: %s\n", unit, bound_here(s, GL_TEXTURE_BINDING_2D).c_str());
        if (cube && (!fixed || e->IsEnabled(GL_TEXTURE_CUBE_MAP))) put(out, "    unit %d: cube %s\n", unit, bound_here(s, GL_TEXTURE_BINDING_CUBE).c_str());
    }
    e->ActiveTexture(static_cast<GLenum>(active));
}

std::string describe_state(const Target& t, bool core) {
    const Egl* e = egl();
    const Fn& f = fn();
    std::string out;
    GLint v[4] = {};
    e->GetIntegerv(GL_VIEWPORT, v);
    put(out, "  viewport %d,%d %dx%d", v[0], v[1], v[2], v[3]);
    if (e->IsEnabled(GL_SCISSOR_TEST)) {
        e->GetIntegerv(GL_SCISSOR_BOX, v);
        put(out, " | scissor %d,%d %dx%d", v[0], v[1], v[2], v[3]);
    }
    if (e->IsEnabled(GL_BLEND)) {
        put(out, " | blend 0x%x 0x%x, alpha 0x%x 0x%x, equation 0x%x", static_cast<unsigned>(get_int(GL_BLEND_SRC_RGB)),
            static_cast<unsigned>(get_int(GL_BLEND_DST_RGB)), static_cast<unsigned>(get_int(GL_BLEND_SRC_ALPHA)),
            static_cast<unsigned>(get_int(GL_BLEND_DST_ALPHA)), static_cast<unsigned>(get_int(GL_BLEND_EQUATION_RGB)));
    }
    if (e->IsEnabled(GL_DEPTH_TEST)) put(out, " | depth test 0x%x%s", static_cast<unsigned>(get_int(GL_DEPTH_FUNC)), get_int(GL_DEPTH_WRITEMASK) ? " + write" : "");
    if (e->IsEnabled(GL_CULL_FACE)) put(out, " | culls 0x%x, front 0x%x", static_cast<unsigned>(get_int(GL_CULL_FACE_MODE)), static_cast<unsigned>(get_int(GL_FRONT_FACE)));
    if (e->IsEnabled(GL_STENCIL_TEST)) out += " | stencil test";
    if (!core && e->IsEnabled(GL_ALPHA_TEST)) {
        float ref = 0;
        if (f.GetFloatv) f.GetFloatv(GL_ALPHA_TEST_REF, &ref);
        put(out, " | alpha test 0x%x %.3g", static_cast<unsigned>(get_int(GL_ALPHA_TEST_FUNC)), static_cast<double>(ref));
    }
    e->GetIntegerv(GL_COLOR_WRITEMASK, v);
    if (!v[0] || !v[1] || !v[2] || !v[3]) put(out, " | writes only %s%s%s%s", v[0] ? "r" : "", v[1] ? "g" : "", v[2] ? "b" : "", v[3] ? "a" : "");
    if (e->IsEnabled(GL_FRAMEBUFFER_SRGB)) out += " | sRGB";
    if (t.fb) {
        const GLenum whole = e->CheckFramebufferStatus(GL_DRAW_FRAMEBUFFER);
        if (whole != GL_FRAMEBUFFER_COMPLETE) put(out, " | FRAMEBUFFER INCOMPLETE 0x%x", whole);
    }
    std::string arrays;
    for (GLuint i = 0; i < 16 && f.GetVertexAttribiv; ++i) {
        GLint on = 0;
        f.GetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &on);
        if (on) put(arrays, " %u", i);
    }
    if (!core) {
        if (e->IsEnabled(GL_VERTEX_ARRAY)) arrays += " position";
        if (e->IsEnabled(GL_COLOR_ARRAY)) arrays += " color";
        if (e->IsEnabled(GL_TEXTURE_COORD_ARRAY)) arrays += " texcoord";
    }
    put(out, "\n  arrays:%s", arrays.empty() ? " none" : arrays.c_str());
    if (!core && f.GetFloatv) {
        float m[16] = {};
        f.GetFloatv(GL_CURRENT_COLOR, m);
        out += " | color ";
        put_floats(out, m, 4);
        for (const GLenum which : {GL_MODELVIEW_MATRIX, GL_PROJECTION_MATRIX}) {
            f.GetFloatv(which, m);
            out += which == GL_MODELVIEW_MATRIX ? "\n  modelview " : "\n  projection ";
            put_floats(out, m, 16);
        }
    }
    out += '\n';
    return out;
}

std::string file_of(const Shot& s, const char* what, uint64_t number) {
    char b[64];
    std::snprintf(b, sizeof(b), "/%s_%04llu.png", what, static_cast<unsigned long long>(number));
    return s.dir + b;
}

// The target the calls up to now drew to is left for another one: its picture in full size.
void leave_target(Shot& s) {
    const auto it = s.last.find(s.target);
    if (it != s.last.end() && !it->second.rgba.empty()) write_png(file_of(s, "target", s.calls), it->second.rgba, it->second.w, it->second.h, 0);
}

void note_call(const char* name, const int64_t* args, size_t count) {
    std::lock_guard lock(g_mtx);
    if (!g_shot || g_state.load(std::memory_order_relaxed) != kRecording) return;
    Shot& s = *g_shot;
    const CurrentProfile profile = current_profile();
    if (profile == CurrentProfile::kNone) return;
    if (s.calls >= kMostCalls) {
        ++s.calls;
        return;
    }
    const Egl* e = egl();
    const bool core = profile == CurrentProfile::kCore;
    std::string line;
    const GLenum err = e->GlGetError ? e->GlGetError() : 0;  // of this call, or an older one the game has not asked about
    const Target t = target_now(s);
    if (t.key != s.target) {
        leave_target(s);
        s.target = t.key;
        put(line, "==== framebuffer %d: ", t.fb);
        if (t.fb == 0) put(line, "the screen, %u x %u", t.w, t.h);
        else put(line, "%s %d, %u x %u, format 0x%x, level %d, %d samples, depth %d", t.texture ? "texture" : "renderbuffer", t.name, t.w, t.h,
                 static_cast<unsigned>(t.format), t.level, t.samples, t.depth);
        line += '\n';
    }
    ++s.calls;
    put(line, "%04u %s(", s.calls, name);
    for (size_t i = 0; i < count; ++i) put(line, args[i] >= 0 && args[i] < 65536 ? "%s%lld" : "%s0x%llx", i ? ", " : "", static_cast<long long>(args[i]));
    line += ')';
    if (err) put(line, " GL ERROR 0x%x", err);
    const bool drawn = std::strncmp(name, "glCopyTex", 9) != 0;  // else into a texture, which is not the framebuffer
    std::string look;
    if (drawn && !s.late) {
        const double from = now_s();
        Picture now;
        if (read_target(t, now, look)) {
            Picture& last = s.last[t.key];
            const bool known = last.w == now.w && last.h == now.h && !last.rgba.empty();
            bool changed = false;
            put(line, ": %s%s", difference(known ? &last : nullptr, now, changed).c_str(), look.c_str());
            if (changed) {
                write_png(file_of(s, "call", s.calls), now.rgba, now.w, now.h, kCallPictureWidth);
                ++s.pictures;
            } else {
                ++s.idle;
            }
            last = std::move(now);
        } else {
            line += look;
            ++s.unread;
        }
        s.reading += now_s() - from;
        if (now_s() - s.began > kMostSeconds) {
            s.late = true;
            line += "\n(no more pictures: this has taken long enough)";
        }
    }
    line += '\n';
    if (std::strncmp(name, "glClear", 7) != 0) {
        line += describe_state(t, core);
        if (std::strncmp(name, "glBlit", 6) != 0 && drawn) describe_program(s, line, core);
    }
    std::fwrite(line.data(), 1, line.size(), s.text);
    if (e->GlGetError) while (e->GlGetError() != 0) {}  // of the questions asked here
}

void write_programs(const Shot& s) {
    const Fn& f = fn();
    if (!f.GetAttachedShaders || !f.GetShaderiv || !f.GetShaderSource) return;
    for (const auto& [program, uniforms] : s.uniforms) {
        GLuint shaders[8] = {};
        GLsizei n = 0;
        f.GetAttachedShaders(program, 8, &n, shaders);
        FILE* p = std::fopen((s.dir + "/program_" + std::to_string(program) + ".glsl").c_str(), "wb");
        if (!p) continue;
        if (n <= 0) std::fputs("// The game has thrown its shaders away.\n", p);
        for (GLsizei i = 0; i < n; ++i) {
            GLint type = 0, len = 0;
            f.GetShaderiv(shaders[i], GL_SHADER_TYPE, &type);
            f.GetShaderiv(shaders[i], GL_SHADER_SOURCE_LENGTH, &len);
            std::string text(static_cast<size_t>(std::max(len, 1)), '\0');
            f.GetShaderSource(shaders[i], static_cast<GLsizei>(text.size()), nullptr, text.data());
            std::fprintf(p, "// ---- shader %u, %s\n%s\n", shaders[i], type == 0x8B31 ? "vertex" : type == 0x8B30 ? "fragment" : "another stage", text.c_str());
        }
        std::fclose(p);
    }
}

void write_textures(const Shot& s) {
    const Fn& f = fn();
    if (!f.GetTexImage || !f.GetTexLevelParameteriv) return;
    const Egl* e = egl();
    const PlainPacking packing;
    uint32_t done = 0;
    for (const GLuint name : s.flat_textures) {
        if (now_s() - s.began > kMostSeconds * 1.5 || done >= kMostTextures) {
            std::fprintf(s.text, "(textures from %u on are not written)\n", name);
            break;
        }
        const FlatTexture bound(name);
        if (!bound) continue;
        const auto [w, h, format] = level_of(GL_TEXTURE_2D, 0);
        if (w <= 0 || h <= 0 || w > 4096 || h > 4096) continue;
        while (e->GlGetError && e->GlGetError() != 0) {}
        std::vector<uint8_t> v(size_t(w) * size_t(h) * 4);
        f.GetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, v.data());
        if (e->GlGetError && e->GlGetError() != 0) {  // a depth texture
            std::vector<float> d(size_t(w) * size_t(h));
            f.GetTexImage(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT, GL_FLOAT, d.data());
            if (e->GlGetError() != 0) continue;
            const auto [lo, hi] = std::minmax_element(d.begin(), d.end());
            std::fprintf(s.text, "texture %u holds depth from %.6g to %.6g\n", name, static_cast<double>(*lo), static_cast<double>(*hi));
            const float from = *lo, span = std::max(*hi - *lo, 1e-9f);
            for (size_t i = 0; i < d.size(); ++i) {
                const auto g = static_cast<uint8_t>(std::clamp((d[i] - from) / span, 0.0f, 1.0f) * 255.0f);
                v[i * 4] = v[i * 4 + 1] = v[i * 4 + 2] = g;
                v[i * 4 + 3] = 255;
            }
        }
        // As a texture lies in memory, its first row on top.
        for (size_t y = 0; y < size_t(h) / 2; ++y) {
            std::swap_ranges(v.begin() + static_cast<ptrdiff_t>(y * size_t(w) * 4), v.begin() + static_cast<ptrdiff_t>((y + 1) * size_t(w) * 4),
                             v.begin() + static_cast<ptrdiff_t>((size_t(h) - 1 - y) * size_t(w) * 4));
        }
        write_png(file_of(s, "texture", name), v, static_cast<uint32_t>(w), static_cast<uint32_t>(h), 1024, true);
        ++done;
    }
    while (e->GlGetError && e->GlGetError() != 0) {}
}

// ---- The calls that are noted ----------------------------------------------------------------------------------------

template <typename T>
int64_t number(T v) {
    if constexpr (std::is_pointer_v<T>) return static_cast<int64_t>(reinterpret_cast<uintptr_t>(v));
    else return static_cast<int64_t>(v);
}
constexpr const char* kNoted[] = {
    "glClear", "glDrawArrays", "glDrawElements", "glDrawRangeElements", "glDrawRangeElementsEXT", "glDrawElementsBaseVertex",
    "glDrawRangeElementsBaseVertex", "glDrawArraysInstanced", "glDrawArraysInstancedARB", "glDrawElementsInstanced",
    "glDrawElementsInstancedARB", "glDrawElementsInstancedBaseVertex", "glDrawArraysIndirect", "glDrawElementsIndirect",
    "glMultiDrawArrays", "glMultiDrawArraysEXT", "glMultiDrawElements", "glMultiDrawElementsEXT", "glMultiDrawElementsBaseVertex",
    "glEnd", "glCallList", "glCallLists", "glBlitFramebuffer", "glBlitFramebufferEXT", "glCopyTexSubImage2D", "glCopyTexImage2D",
    "glClearBufferfv"};
void* g_noted[std::size(kNoted)] = {};

constexpr bool reads_framebuffer(std::string_view name) { return name.starts_with("glBlit") || name.starts_with("glCopy"); }

template <size_t N, typename... A>
void noted(A... a) {
    if (g_surface_textures.load(std::memory_order_relaxed) != 0) [[unlikely]] refresh_surface_textures(reads_framebuffer(kNoted[N]));
    reinterpret_cast<void (*)(A...)>(g_noted[N])(a...);
    if (g_state.load(std::memory_order_relaxed) != kRecording) [[likely]] return;
    const int64_t args[] = {number(a)..., 0};
    note_call(kNoted[N], args, sizeof...(A));
}

using P = const void*;
using U = uint32_t;
using I = int32_t;
void* const kEntries[] = {
    reinterpret_cast<void*>(&noted<0, U>),
    reinterpret_cast<void*>(&noted<1, U, I, I>),
    reinterpret_cast<void*>(&noted<2, U, I, U, P>),
    reinterpret_cast<void*>(&noted<3, U, U, U, I, U, P>),
    reinterpret_cast<void*>(&noted<4, U, U, U, I, U, P>),
    reinterpret_cast<void*>(&noted<5, U, I, U, P, I>),
    reinterpret_cast<void*>(&noted<6, U, U, U, I, U, P, I>),
    reinterpret_cast<void*>(&noted<7, U, I, I, I>),
    reinterpret_cast<void*>(&noted<8, U, I, I, I>),
    reinterpret_cast<void*>(&noted<9, U, I, U, P, I>),
    reinterpret_cast<void*>(&noted<10, U, I, U, P, I>),
    reinterpret_cast<void*>(&noted<11, U, I, U, P, I, I>),
    reinterpret_cast<void*>(&noted<12, U, P>),
    reinterpret_cast<void*>(&noted<13, U, U, P>),
    reinterpret_cast<void*>(&noted<14, U, P, P, I>),
    reinterpret_cast<void*>(&noted<15, U, P, P, I>),
    reinterpret_cast<void*>(&noted<16, U, P, U, P, I>),
    reinterpret_cast<void*>(&noted<17, U, P, U, P, I>),
    reinterpret_cast<void*>(&noted<18, U, P, U, P, I, P>),
    reinterpret_cast<void*>(&noted<19>),
    reinterpret_cast<void*>(&noted<20, U>),
    reinterpret_cast<void*>(&noted<21, I, U, P>),
    reinterpret_cast<void*>(&noted<22, I, I, I, I, I, I, I, I, U, U>),
    reinterpret_cast<void*>(&noted<23, I, I, I, I, I, I, I, I, U, U>),
    reinterpret_cast<void*>(&noted<24, U, I, I, I, I, I, I, I>),
    reinterpret_cast<void*>(&noted<25, U, I, U, I, I, I, I, I>),
    reinterpret_cast<void*>(&noted<26, U, I, P>),
};
static_assert(std::size(kEntries) == std::size(kNoted));

}  // namespace

bool shows_frames() { return g_shows.load(std::memory_order_acquire); }

bool request_frame_shot(const std::string& label, const std::string& log_dir) {
    if (log_dir.empty()) return false;
    std::string clean;
    for (const char c : label) clean += std::isalnum(static_cast<unsigned char>(c)) || c == '-' ? c : '_';
    std::lock_guard lock(g_mtx);
    if (g_state.load(std::memory_order_relaxed) != kIdle) return false;
    static uint32_t s_count = 0;
    g_label = std::to_string(++s_count) + (clean.empty() ? "" : "_" + clean.substr(0, 40));
    g_dir = log_dir;
    g_state.store(kWanted, std::memory_order_release);
    MLR_LOGI(kTag, "OpenGL frame shot asked for: the next frame goes to %s/gl_frame_%s; the picture stands still for some seconds", g_dir.c_str(),
             g_label.c_str());
    return true;
}

void watch_for_frame_shot(const std::string& log_dir) {
    std::lock_guard lock(g_mtx);
    g_watched = log_dir.empty() ? std::string() : log_dir + "/machlator_probe";
    g_watched_dir = log_dir;
}

namespace {
// Every 32nd frame.
void look_for_command_file() {
    static std::atomic<uint32_t> s_frames{0};
    if (s_frames.fetch_add(1, std::memory_order_relaxed) % 32 != 31) return;
    std::string path, dir;
    {
        std::lock_guard lock(g_mtx);
        path = g_watched;
        dir = g_watched_dir;
    }
    if (path.empty() || ::access(path.c_str(), R_OK) != 0) return;
    char label[64] = {};
    if (FILE* f = std::fopen(path.c_str(), "rb")) {
        if (!std::fgets(label, sizeof(label), f)) label[0] = 0;
        std::fclose(f);
    }
    if (::unlink(path.c_str()) != 0) return;  // else it would be asked for again and again
    label[std::strcspn(label, "\r\n")] = 0;
    request_frame_shot(label, dir);
}
}  // namespace

void frame_shot_boundary(uint32_t width, uint32_t height) {
    if (!g_shows.load(std::memory_order_relaxed)) g_shows.store(true, std::memory_order_release);
    look_for_command_file();
    const int state = g_state.load(std::memory_order_acquire);
    if (state == kIdle) [[likely]] return;
    std::lock_guard lock(g_mtx);
    if (state == kWanted) {
        auto s = std::make_unique<Shot>();
        s->dir = g_dir + "/gl_frame_" + g_label;
        ::mkdir(s->dir.c_str(), 0775);
        s->text = std::fopen((s->dir + "/frame.txt").c_str(), "wb");
        if (!s->text) {
            MLR_LOGW(kTag, "OpenGL frame shot: %s cannot be written", s->dir.c_str());
            g_state.store(kIdle, std::memory_order_release);
            return;
        }
        s->width = width, s->height = height;
        s->began = now_s();
        const auto* version = reinterpret_cast<const char*>(egl()->GetString(GL_VERSION));
        std::fprintf(s->text, "%s, %s context, the screen is %u x %u\n", version ? version : "?",
                     current_profile() == CurrentProfile::kCore ? "core" : "legacy", width, height);
        g_shot = std::move(s);
        g_state.store(kRecording, std::memory_order_release);
        return;
    }
    if (!g_shot) return;
    Shot& s = *g_shot;
    leave_target(s);
    write_programs(s);
    write_textures(s);
    std::fprintf(s.text, "---- %u calls, %u changed nothing, %u not read, %zu programs, %zu textures\n", s.calls, s.idle, s.unread, s.uniforms.size(),
                 s.textures.size());
    std::fclose(s.text);
    MLR_LOGI(kTag, "OpenGL frame shot: %u calls (%u changed nothing in the picture, %u not read), %u pictures, %zu programs, %zu textures in %.1f s: %s",
             s.calls, s.idle, s.unread, s.pictures, s.uniforms.size(), s.textures.size(), now_s() - s.began, s.dir.c_str());
    g_shot.reset();
    g_state.store(kIdle, std::memory_order_release);
}

void* frame_shot_entry(std::string_view name, void* host) {
    if (!host) return host;
    for (size_t i = 0; i < std::size(kNoted); ++i) {
        if (name != kNoted[i]) continue;
        g_noted[i] = host;
        return kEntries[i];
    }
    return host;
}

}  // namespace machlator::gfx::gl
