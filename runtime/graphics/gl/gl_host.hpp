#pragma once

#include <algorithm>
#include <cstdint>

// The host's EGL and the GL functions the runtime itself calls, loaded at run time (libEGL.so.1): no EGL or GL
// headers at build time. Only what graphics/gl uses is declared.
namespace machlator::gfx::gl {

using EGLDisplay = void*;
using EGLConfig = void*;
using EGLContext = void*;
using EGLSurface = void*;
using EGLImage = void*;
using EGLint = int32_t;
using EGLBoolean = uint32_t;
using EGLenum = uint32_t;
using GLenum = uint32_t;
using GLuint = uint32_t;
using GLint = int32_t;
using GLsizei = int32_t;
using GLbitfield = uint32_t;
using GLboolean = uint8_t;

constexpr EGLint EGL_BAD_ACCESS = 0x3002;
constexpr EGLint EGL_NONE = 0x3038;
constexpr EGLint EGL_ALPHA_SIZE = 0x3021;
constexpr EGLint EGL_BLUE_SIZE = 0x3022;
constexpr EGLint EGL_GREEN_SIZE = 0x3023;
constexpr EGLint EGL_RED_SIZE = 0x3024;
constexpr EGLint EGL_DEPTH_SIZE = 0x3025;
constexpr EGLint EGL_STENCIL_SIZE = 0x3026;
constexpr EGLint EGL_SAMPLES = 0x3031;
constexpr EGLint EGL_SAMPLE_BUFFERS = 0x3032;
constexpr EGLint EGL_SURFACE_TYPE = 0x3033;
constexpr EGLint EGL_PBUFFER_BIT = 0x0001;
constexpr EGLint EGL_RENDERABLE_TYPE = 0x3040;
constexpr EGLint EGL_OPENGL_BIT = 0x0008;
constexpr EGLint EGL_HEIGHT = 0x3056;
constexpr EGLint EGL_WIDTH = 0x3057;
constexpr EGLint EGL_EXTENSIONS = 0x3055;
constexpr EGLint EGL_VERSION = 0x3054;
constexpr EGLint EGL_VENDOR = 0x3053;
constexpr EGLint EGL_CLIENT_APIS = 0x308D;
constexpr EGLenum EGL_OPENGL_API = 0x30A2;
constexpr EGLint EGL_CONTEXT_MAJOR_VERSION = 0x3098;
constexpr EGLint EGL_CONTEXT_MINOR_VERSION = 0x30FB;
constexpr EGLint EGL_CONTEXT_OPENGL_PROFILE_MASK = 0x30FD;
constexpr EGLint EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT = 0x0001;
constexpr EGLint EGL_CONTEXT_OPENGL_COMPATIBILITY_PROFILE_BIT = 0x0002;
constexpr EGLint EGL_CONTEXT_FLAGS_KHR = 0x30FC;
constexpr EGLint EGL_CONTEXT_OPENGL_FORWARD_COMPATIBLE_BIT_KHR = 0x0002;
constexpr EGLint EGL_GL_COLORSPACE = 0x309D;
constexpr EGLint EGL_GL_COLORSPACE_SRGB = 0x3089;
constexpr EGLenum EGL_PLATFORM_SURFACELESS_MESA = 0x31DD;
constexpr EGLenum EGL_LINUX_DMA_BUF_EXT = 0x3270;
constexpr EGLint EGL_LINUX_DRM_FOURCC_EXT = 0x3271;
constexpr EGLint EGL_DMA_BUF_PLANE0_FD_EXT = 0x3272;
constexpr EGLint EGL_DMA_BUF_PLANE0_OFFSET_EXT = 0x3273;
constexpr EGLint EGL_DMA_BUF_PLANE0_PITCH_EXT = 0x3274;
constexpr EGLint EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT = 0x3443;
constexpr EGLint EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT = 0x3444;
constexpr EGLint kDrmFormatAbgr8888 = 0x34324241;  // 'AB24': R8G8B8A8 in memory order

constexpr GLenum GL_DONT_CARE = 0x1100;
constexpr GLenum GL_DEBUG_OUTPUT = 0x92E0;
constexpr GLenum GL_DEBUG_OUTPUT_SYNCHRONOUS = 0x8242;
constexpr GLenum GL_DEBUG_TYPE_ERROR = 0x824C;
constexpr GLenum GL_DEBUG_SOURCE_SHADER_COMPILER = 0x8248;
constexpr GLenum GL_TEXTURE_2D = 0x0DE1;
constexpr GLenum GL_TEXTURE_BINDING_2D = 0x8069;
constexpr GLenum GL_ACTIVE_TEXTURE = 0x84E0;
constexpr GLenum GL_TEXTURE0 = 0x84C0;
constexpr GLenum GL_FRAMEBUFFER = 0x8D40;
constexpr GLenum GL_READ_FRAMEBUFFER = 0x8CA8;
constexpr GLenum GL_DRAW_FRAMEBUFFER = 0x8CA9;
constexpr GLenum GL_READ_FRAMEBUFFER_BINDING = 0x8CAA;
constexpr GLenum GL_DRAW_FRAMEBUFFER_BINDING = 0x8CA6;
constexpr GLenum GL_COLOR_ATTACHMENT0 = 0x8CE0;
constexpr GLenum GL_FRAMEBUFFER_COMPLETE = 0x8CD5;
constexpr GLenum GL_READ_BUFFER = 0x0C02;
constexpr GLenum GL_BACK = 0x0405;
constexpr GLenum GL_FRONT = 0x0404;
constexpr GLenum GL_DRAW_BUFFER = 0x0C01;
constexpr GLenum GL_SCISSOR_TEST = 0x0C11;
constexpr GLenum GL_FRAMEBUFFER_SRGB = 0x8DB9;
constexpr GLenum GL_RASTERIZER_DISCARD = 0x8C89;
constexpr GLbitfield GL_COLOR_BUFFER_BIT = 0x4000;
constexpr GLenum GL_NEAREST = 0x2600;
constexpr GLenum GL_VENDOR = 0x1F00;
constexpr GLenum GL_RENDERER = 0x1F01;
constexpr GLenum GL_VERSION = 0x1F02;
constexpr GLenum GL_EXTENSIONS = 0x1F03;
constexpr GLenum GL_SHADING_LANGUAGE_VERSION = 0x8B8C;
constexpr GLenum GL_MAJOR_VERSION = 0x821B;
constexpr GLenum GL_MINOR_VERSION = 0x821C;
constexpr GLenum GL_NUM_EXTENSIONS = 0x821D;
constexpr GLenum GL_RGBA = 0x1908;
constexpr GLenum GL_COLOR = 0x1800;
constexpr GLenum GL_SCISSOR_BOX = 0x0C10;
constexpr GLenum GL_COLOR_WRITEMASK = 0x0C23;
constexpr GLenum GL_RGBA8 = 0x8058;
constexpr GLenum GL_UNSIGNED_BYTE = 0x1401;
constexpr GLenum GL_PIXEL_PACK_BUFFER = 0x88EB;
constexpr GLenum GL_PIXEL_PACK_BUFFER_BINDING = 0x88ED;
constexpr GLenum GL_PACK_SWAP_BYTES = 0x0D00;
constexpr GLenum GL_PACK_LSB_FIRST = 0x0D01;
constexpr GLenum GL_PACK_ROW_LENGTH = 0x0D02;
constexpr GLenum GL_PACK_SKIP_ROWS = 0x0D03;
constexpr GLenum GL_PACK_SKIP_PIXELS = 0x0D04;
constexpr GLenum GL_PACK_ALIGNMENT = 0x0D05;
constexpr GLenum GL_PACK_INVERT_MESA = 0x8758;             // GL_MESA_pack_invert
constexpr GLenum GL_TEXTURE_TILING_EXT = 0x9580;           // GL_EXT_memory_object, down to the last line
constexpr GLenum GL_DEDICATED_MEMORY_OBJECT_EXT = 0x9581;
constexpr GLint GL_LINEAR_TILING_EXT = 0x9585;
constexpr GLenum GL_HANDLE_TYPE_OPAQUE_FD_EXT = 0x9586;

constexpr EGLenum EGL_SYNC_NATIVE_FENCE_ANDROID = 0x3144;

struct Egl {
    EGLDisplay dpy = nullptr;
    bool surfaceless = false;   // EGL_KHR_surfaceless_context: a context current without a drawable
    bool colorspace = false;    // EGL_KHR_gl_colorspace: sRGB pbuffers
    bool dma_buf = false;       // EGL_EXT_image_dma_buf_import(_modifiers)

    void* (*GetProcAddress)(const char*) = nullptr;
    EGLint (*GetError)() = nullptr;
    EGLDisplay (*GetPlatformDisplay)(EGLenum, void*, const intptr_t*) = nullptr;
    EGLBoolean (*Initialize)(EGLDisplay, EGLint*, EGLint*) = nullptr;
    const char* (*QueryString)(EGLDisplay, EGLint) = nullptr;
    EGLBoolean (*BindAPI)(EGLenum) = nullptr;
    EGLBoolean (*ChooseConfig)(EGLDisplay, const EGLint*, EGLConfig*, EGLint, EGLint*) = nullptr;
    EGLBoolean (*GetConfigAttrib)(EGLDisplay, EGLConfig, EGLint, EGLint*) = nullptr;
    EGLContext (*CreateContext)(EGLDisplay, EGLConfig, EGLContext, const EGLint*) = nullptr;
    EGLBoolean (*DestroyContext)(EGLDisplay, EGLContext) = nullptr;
    EGLSurface (*CreatePbufferSurface)(EGLDisplay, EGLConfig, const EGLint*) = nullptr;
    EGLBoolean (*DestroySurface)(EGLDisplay, EGLSurface) = nullptr;
    EGLBoolean (*MakeCurrent)(EGLDisplay, EGLSurface, EGLSurface, EGLContext) = nullptr;
    EGLBoolean (*ReleaseThread)() = nullptr;
    EGLImage (*CreateImage)(EGLDisplay, EGLContext, EGLenum, void*, const intptr_t*) = nullptr;
    EGLBoolean (*DestroyImage)(EGLDisplay, EGLImage) = nullptr;
    // EGL_KHR_fence_sync and EGL_ANDROID_native_fence_sync; nullptr, all three, without them.
    void* (*CreateSync)(EGLDisplay, EGLenum, const EGLint*) = nullptr;
    EGLBoolean (*DestroySync)(EGLDisplay, void*) = nullptr;
    EGLint (*DupNativeFenceFD)(EGLDisplay, void*) = nullptr;

    // GL, through GetProcAddress (the dispatch's entry points, valid in any context).
    void (*GetIntegerv)(GLenum, GLint*) = nullptr;
    GLboolean (*IsEnabled)(GLenum) = nullptr;
    void (*Enable)(GLenum) = nullptr;
    void (*Disable)(GLenum) = nullptr;
    void (*GenTextures)(GLsizei, GLuint*) = nullptr;
    void (*DeleteTextures)(GLsizei, const GLuint*) = nullptr;
    void (*BindTexture)(GLenum, GLuint) = nullptr;
    void (*ActiveTexture)(GLenum) = nullptr;
    void (*GenFramebuffers)(GLsizei, GLuint*) = nullptr;
    void (*DeleteFramebuffers)(GLsizei, const GLuint*) = nullptr;
    void (*BindFramebuffer)(GLenum, GLuint) = nullptr;
    void (*FramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint) = nullptr;
    GLenum (*CheckFramebufferStatus)(GLenum) = nullptr;
    void (*ReadBuffer)(GLenum) = nullptr;
    void (*DrawBuffer)(GLenum) = nullptr;
    void (*BlitFramebuffer)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum) = nullptr;
    void (*EGLImageTargetTexture2DOES)(GLenum, void*) = nullptr;
    void (*Finish)() = nullptr;
    void (*Flush)() = nullptr;
    const uint8_t* (*GetString)(GLenum) = nullptr;
    const uint8_t* (*GetStringi)(GLenum, GLuint) = nullptr;  // nullptr: a host GL before 3.0
    // Frames without dma-bufs (gl_frames.hpp): nullptr where the host GL has none.
    GLenum (*GlGetError)() = nullptr;
    void (*TexParameteri)(GLenum, GLenum, GLint) = nullptr;
    void (*CreateMemoryObjectsEXT)(GLsizei, GLuint*) = nullptr;
    void (*DeleteMemoryObjectsEXT)(GLsizei, const GLuint*) = nullptr;
    void (*MemoryObjectParameterivEXT)(GLuint, GLenum, const GLint*) = nullptr;
    void (*ImportMemoryFdEXT)(GLuint, uint64_t, GLenum, GLint) = nullptr;
    void (*TexStorageMem2DEXT)(GLenum, GLsizei, GLenum, GLsizei, GLsizei, GLuint, uint64_t) = nullptr;
    void (*GetIntegeri_v)(GLenum, GLuint, GLint*) = nullptr;
    void (*ColorMaski)(GLuint, GLboolean, GLboolean, GLboolean, GLboolean) = nullptr;
    void (*ScissorIndexed)(GLuint, GLint, GLint, GLsizei, GLsizei) = nullptr;
    void (*ClearBufferfv)(GLenum, GLint, const float*) = nullptr;
    void (*BindBuffer)(GLenum, GLuint) = nullptr;
    void (*PixelStorei)(GLenum, GLint) = nullptr;
    void (*ReadPixels)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void*) = nullptr;
    // GL_KHR_debug of the host, for the log only (the game is not told of it); nullptr where it has none.
    void (*DebugMessageCallback)(void (*)(GLenum, GLenum, GLuint, GLenum, GLsizei, const char*, const void*),
                                 const void*) = nullptr;
    void (*DebugMessageControl)(GLenum, GLenum, GLenum, GLsizei, const GLuint*, GLboolean) = nullptr;
};

// The config of a pixel format: color channels of 8 bits, as a Mac gives them for any color size a game asks for, with an
// alpha channel only if it asks for one. eglChooseConfig sorts deeper channels first, and a request for 8 bits without
// alpha gets 10 bits a channel as its first answer; no 8-bit config: that first answer.
inline EGLConfig config_with(const Egl* e, bool alpha, EGLint depth, EGLint stencil, EGLint samples) {
    const EGLint attrs[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
                            EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, alpha ? 8 : 0,
                            EGL_DEPTH_SIZE, depth, EGL_STENCIL_SIZE, stencil,
                            EGL_SAMPLE_BUFFERS, samples > 0 ? 1 : 0, EGL_SAMPLES, samples, EGL_NONE};
    EGLConfig list[256] = {};
    EGLint n = 0;
    if (!e->ChooseConfig(e->dpy, attrs, list, 256, &n) || n < 1) return nullptr;
    EGLConfig other_alpha = nullptr;
    for (EGLint i = 0; i < n; ++i) {
        EGLint r = 0, g = 0, b = 0, a = 0;
        e->GetConfigAttrib(e->dpy, list[i], EGL_RED_SIZE, &r);
        e->GetConfigAttrib(e->dpy, list[i], EGL_GREEN_SIZE, &g);
        e->GetConfigAttrib(e->dpy, list[i], EGL_BLUE_SIZE, &b);
        e->GetConfigAttrib(e->dpy, list[i], EGL_ALPHA_SIZE, &a);
        if (r != 8 || g != 8 || b != 8) continue;
        if (a == (alpha ? 8 : 0)) return list[i];
        if (!other_alpha) other_alpha = list[i];
    }
    return other_alpha ? other_alpha : list[0];
}

// The sizes are wishes on a Mac (the depth buffer that comes closest to the size asked for is preferred) and the least a
// config may have in EGL. Mesa's end at 24 bits of depth, 8 of stencil and the samples the GPU has: a game that asked for
// 32 bits of depth, as Mac programs do, or for 16 samples got no context at all. So what there is no config for is asked for
// again with 24 and 8 bits, then with half the samples, down to none.
inline EGLConfig choose_config(const Egl* e, bool alpha, EGLint depth, EGLint stencil, EGLint samples) {
    for (EGLint s = std::max(samples, 0);; s /= 2) {
        if (EGLConfig c = config_with(e, alpha, depth, stencil, s)) return c;
        if (depth > 24 || stencil > 8) {
            if (EGLConfig c = config_with(e, alpha, std::min(depth, 24), std::min(stencil, 8), s)) return c;
        }
        if (s == 0) return nullptr;
    }
}

// Framebuffer 0 is a pbuffer, which has a front buffer only. Mesa draws into that one when a game asks for GL_BACK (the
// default), but glClearBuffer* takes the name literally and clears nothing (make_color_buffer_mask, main/clear.c). So
// GL_FRONT is asked for in its place. The context is current with its drawable.
inline void name_only_buffer(const Egl* e) {
    if (!e->DrawBuffer) return;
    GLint fb = 0, buffer = 0;
    e->GetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &fb);
    if (fb) e->BindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    e->GetIntegerv(GL_DRAW_BUFFER, &buffer);
    if (static_cast<GLenum>(buffer) == GL_BACK) e->DrawBuffer(GL_FRONT);
    if (fb) e->BindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(fb));
}

// The host's EGL on its surfaceless platform, loaded and initialized at the first call (any thread); nullptr when it
// cannot be (logged once).
const Egl* egl();

// The profile of the calling thread's current context.
enum class CurrentProfile { kNone, kLegacy, kCore };
CurrentProfile current_profile();

}  // namespace machlator::gfx::gl
