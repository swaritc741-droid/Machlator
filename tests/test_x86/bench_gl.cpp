// An OpenGL that draws nothing, for the bench: libEGL_mesa.so as runtime/graphics/gl opens it on Android. Objects, buffers
// and contexts are kept as far as a game asks about them (a buffer can be mapped, a shader has its text, a context belongs to
// one thread), every draw is only counted. The data a game hands over is read, so a wrong pointer shows here.
// BENCH_GL_DUMP=<folder> writes the GLSL texts and what each program was linked of (*.prog: "shader <file>", "output <n>
// <name>", "input <n> <name>"), for a real compiler to try; every 60th frame says what was done so far.
// Started through host_gl (host_gl.cpp) the bench gives the game the PC's real OpenGL in its place.
#include <dlfcn.h>
#include <pthread.h>
#include <sys/mman.h>
#include <zlib.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "graphics/gl/gl_host.hpp"

using namespace machlator::gfx::gl;

namespace {
std::recursive_mutex g_mtx;
std::atomic<uint32_t> g_next{1};
std::atomic<uint64_t> g_draws{0}, g_frames{0}, g_uploads{0}, g_bytes{0}, g_outside{0};
std::atomic<uint32_t> g_sum{0};

struct HostContext {
    bool core = false;
    pthread_t owner{};
    bool current = false;
    std::map<GLenum, GLuint> bound;  // buffers by target
    std::map<GLenum, GLint> state;
};
struct Surface { HostContext* in = nullptr; };
std::unordered_map<GLuint, std::vector<uint8_t>> g_buffers;
std::unordered_map<GLuint, std::string> g_shaders;
std::unordered_map<GLuint, std::string> g_dumped;    // shader -> the file its last text went to
std::unordered_map<GLuint, std::string> g_programs;  // program -> what was attached and bound, a line each
std::unordered_map<GLuint, std::map<std::string, GLint>> g_names;  // program -> uniforms and attributes asked for
thread_local HostContext* t_context = nullptr;
thread_local EGLint t_error = 0x3000;

void look_at(const void* data, size_t bytes)
{
    if (!data || !bytes) return;
    uint32_t sum = 0;
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < bytes; i += 64) sum += p[i];
    g_sum += sum + p[bytes - 1];
    g_bytes += bytes;
    ++g_uploads;
}
bool inside(const char* name)
{
    if (t_context) return true;
    if (g_outside++ < 20) std::fprintf(stderr, "[BENCH_GL] %s without a current context\n", name);
    return false;
}

// --- EGL ---
EGLint egl_error() { return std::exchange(t_error, 0x3000); }
EGLDisplay egl_display(EGLenum, void*, const intptr_t*) { return reinterpret_cast<EGLDisplay>(8); }
EGLBoolean egl_initialize(EGLDisplay, EGLint* a, EGLint* b) { return *a = 1, *b = 5, 1; }
const char* egl_string(EGLDisplay, EGLint what)
{
    return what == EGL_EXTENSIONS ? "EGL_KHR_surfaceless_context EGL_KHR_gl_colorspace EGL_KHR_create_context" : what == EGL_VENDOR ? "Bench" : "1.5";
}
EGLBoolean egl_one(...) { return 1; }
EGLBoolean egl_choose(EGLDisplay, const EGLint*, EGLConfig* list, EGLint most, EGLint* n)
{
    if (most > 0) list[0] = reinterpret_cast<EGLConfig>(16);
    return *n = 1, 1;
}
EGLBoolean egl_config(EGLDisplay, EGLConfig, EGLint what, EGLint* v)
{
    return *v = what == EGL_DEPTH_SIZE ? 24 : what == EGL_SAMPLES || what == EGL_ALPHA_SIZE ? 0 : 8, 1;
}
EGLContext egl_create(EGLDisplay, EGLConfig, EGLContext, const EGLint* attrs)
{
    auto* c = new HostContext;
    for (; attrs && *attrs != EGL_NONE; attrs += 2) c->core |= attrs[0] == EGL_CONTEXT_OPENGL_PROFILE_MASK && attrs[1] == EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT;
    return c;
}
EGLBoolean egl_destroy(EGLDisplay, EGLContext c)
{
    if (static_cast<HostContext*>(c)->current) std::fprintf(stderr, "[BENCH_GL] a current context is destroyed\n");
    return delete static_cast<HostContext*>(c), 1;
}
EGLSurface egl_pbuffer(EGLDisplay, EGLConfig, const EGLint*) { return new Surface; }
// One thread for a context, one context for a surface, as Mesa has it (_eglCheckMakeCurrent).
EGLBoolean egl_make_current(EGLDisplay, EGLSurface s, EGLSurface, EGLContext want)
{
    std::lock_guard lock(g_mtx);
    auto* c = static_cast<HostContext*>(want);
    auto* surface = static_cast<Surface*>(s);
    if (c && c->current && !pthread_equal(c->owner, pthread_self())) return t_error = EGL_BAD_ACCESS, 0;
    if (surface && surface->in && surface->in != c && surface->in->current && !pthread_equal(surface->in->owner, pthread_self())) return t_error = EGL_BAD_ACCESS, 0;
    if (t_context) t_context->current = false;
    t_context = c;
    if (c) c->current = true, c->owner = pthread_self();
    if (surface) surface->in = c;
    return 1;
}
EGLImage egl_no_image(EGLDisplay, EGLContext, EGLenum, void*, const intptr_t*) { return nullptr; }

// --- OpenGL ---
const char* const kExtensions[] = {"GL_ARB_ES2_compatibility", "GL_ARB_draw_indirect", "GL_ARB_instanced_arrays", "GL_ARB_sampler_objects",
    "GL_ARB_separate_shader_objects", "GL_ARB_tessellation_shader", "GL_ARB_texture_storage", "GL_ARB_timer_query", "GL_ARB_multi_bind",
    "GL_EXT_texture_compression_s3tc", "GL_EXT_texture_filter_anisotropic", "GL_EXT_texture_sRGB_decode", "GL_KHR_debug",
    "GL_EXT_framebuffer_object", "GL_ARB_framebuffer_object", "GL_ARB_vertex_buffer_object", "GL_ARB_texture_float"};
const uint8_t* gl_string(GLenum what)
{
    if (!inside("glGetString")) return nullptr;
    static const std::string all = [] { std::string s; for (const char* e : kExtensions) s += std::string(e) + " "; return s; }();
    const char* s = what == GL_VERSION ? "4.6 (Bench) 1" : what == GL_SHADING_LANGUAGE_VERSION ? "4.60" : what == GL_EXTENSIONS ? (t_context->core ? nullptr : all.c_str()) : "Bench";
    return reinterpret_cast<const uint8_t*>(s);
}
const uint8_t* gl_string_i(GLenum, GLuint i) { return reinterpret_cast<const uint8_t*>(i < std::size(kExtensions) ? kExtensions[i] : nullptr); }
GLint number(GLenum what)
{
    switch (what) {
    case GL_MAJOR_VERSION: return 4;
    case GL_MINOR_VERSION: return 6;
    case GL_NUM_EXTENSIONS: return std::size(kExtensions);
    case 0x0D33: case 0x851C: case 0x84E8: case 0x80E8: case 0x80E9: return 16384;                  // texture, cube, renderbuffer, elements
    case 0x8073: case 0x88FF: return 2048;                                                           // 3D size, array layers
    case 0x8869: case 0x8DFB: case 0x8872: case 0x8B4C: return 16;                                   // attributes, texture units of a stage
    case 0x8B4D: return 96;                                                                          // units together
    case 0x8871: case 0x84E2: return 8;                                                              // texture coordinates, units
    case 0x8DFC: return 31;                                                                          // varying vectors
    case 0x8B49: case 0x8B4A: return 4096;                                                           // uniform components
    case 0x8DFD: case 0x8DFA: return 1024;                                                           // uniform vectors
    case 0x8A2B: case 0x8A2D: case 0x8A2C: return 14;                                                // uniform blocks of a stage
    case 0x8A2E: case 0x8A2F: return 84;
    case 0x8A30: return 65536;                                                                       // uniform block size
    case 0x8A34: return 256;                                                                         // its offset's alignment
    case 0x8CDF: case 0x8824: return 8;                                                              // attachments, draw buffers
    case 0x8D57: case 0x910E: case 0x910F: case 0x9110: return 8;                                    // samples
    case 0x86A2: case 0x87FE: case 0x8DF9: return 0;                                                 // binary formats
    case 0x0D3A: return 16384;                                                                       // viewport
    case 0x0D50: case 0x0D51: return 8;
    default: return 0;
    }
}
void gl_integer(GLenum what, GLint* v)
{
    if (!inside("glGetIntegerv")) return;
    v[0] = number(what);
    if (what == 0x0D3A) v[1] = 16384;
    if (what == 0x0BA2 || what == 0x0C10) v[0] = v[1] = 0, v[2] = 1920, v[3] = 1080;  // viewport, scissor
    if (what == 0x8894) v[0] = static_cast<GLint>(t_context->bound[0x8892]);
    if (what == 0x8895) v[0] = static_cast<GLint>(t_context->bound[0x8893]);
}
void gl_integer_i(GLenum what, GLuint, GLint* v) { *v = number(what); }
void gl_integer64(GLenum what, int64_t* v) { *v = number(what); }
void gl_boolean(GLenum what, uint8_t* v) { *v = number(what) != 0; }
void gl_float(GLenum what, float* v)
{
    *v = what == 0x84FF ? 16.0f : static_cast<float>(number(what));  // anisotropy
    if (what == 0x846D || what == 0x846E || what == 0x0B12 || what == 0x0B22) v[0] = 1, v[1] = 64;  // ranges of points and lines
}
void gl_make(GLsizei n, GLuint* ids)
{
    inside("glGen*");
    for (GLsizei i = 0; i < n; ++i) ids[i] = g_next++;
}
GLuint gl_make_lists(GLsizei n) { return g_next.fetch_add(static_cast<uint32_t>(n)); }
std::unordered_map<GLuint, GLenum> g_kinds;  // of the shaders
GLuint gl_create(GLenum kind)
{
    if (!inside("glCreateShader")) return 0;
    std::lock_guard lock(g_mtx);
    const GLuint id = g_next++;
    g_kinds[id] = kind;
    return id;
}
void dump(const char* name, const std::string& text)
{
    const char* const to = std::getenv("BENCH_GL_DUMP");
    if (!to) return;
    if (std::FILE* f = std::fopen((std::string(to) + "/" + name).c_str(), "wb")) std::fwrite(text.data(), 1, text.size(), f), std::fclose(f);
}
GLuint gl_create_program() { return inside("glCreateProgram") ? g_next++ : 0; }
void gl_source(GLuint shader, GLsizei n, const char* const* text, const GLint* length)
{
    std::string all;
    for (GLsizei i = 0; i < n; ++i) all += length && length[i] >= 0 ? std::string(text[i], static_cast<size_t>(length[i])) : std::string(text[i]);
    static std::atomic<int> s_n{0};
    char name[64];
    std::lock_guard lock(g_mtx);
    std::snprintf(name, sizeof(name), "%04d_%x.glsl", s_n++, g_kinds[shader]);
    if (all.size() > 1) dump(name, all), g_dumped[shader] = name;  // a game may empty the text once the program is linked
    g_shaders[shader] = std::move(all);
}
void gl_attach(GLuint program, GLuint shader)
{
    std::lock_guard lock(g_mtx);
    if (inside("glAttachShader")) g_programs[program] += "shader " + g_dumped[shader] + "\n";
}
void gl_bind_output(GLuint program, GLuint n, const char* name)
{
    std::lock_guard lock(g_mtx);
    g_programs[program] += "output " + std::to_string(n) + " " + name + "\n";
}
void gl_bind_input(GLuint program, GLuint n, const char* name)
{
    std::lock_guard lock(g_mtx);
    g_programs[program] += "input " + std::to_string(n) + " " + name + "\n";
}
void gl_link(GLuint program)
{
    static int s_n = 0;
    std::lock_guard lock(g_mtx);
    if (!inside("glLinkProgram")) return;
    char name[64];
    std::snprintf(name, sizeof(name), "%04d.prog", s_n++);
    dump(name, g_programs[program]);
}
// GL_ARB_shading_language_include: the first line of the file is the name
void gl_named(GLenum, GLint name_length, const char* name, GLint length, const char* text)
{
    static std::atomic<int> s_n{0};
    char file[64];
    std::snprintf(file, sizeof(file), "%04d.named", s_n++);
    dump(file, (name_length < 0 ? std::string(name) : std::string(name, static_cast<size_t>(name_length))) + "\n" +
                   (length < 0 ? std::string(text) : std::string(text, static_cast<size_t>(length))));
}
void gl_status(GLuint id, GLenum what, GLint* v)
{
    std::lock_guard lock(g_mtx);
    switch (what) {
    case 0x8B81: case 0x8B82: case 0x8B83: *v = id != 0; break;  // compiled, linked, validated
    case 0x8B88: *v = g_shaders.count(id) ? static_cast<GLint>(g_shaders[id].size() + 1) : 0; break;
    default: *v = 0;
    }
}
void gl_log(GLuint, GLsizei most, GLsizei* n, char* text)
{
    if (n) *n = 0;
    if (text && most > 0) *text = 0;
}
GLint gl_place(GLuint program, const char* name)
{
    std::lock_guard lock(g_mtx);
    auto& names = g_names[program];
    return names.emplace(name, static_cast<GLint>(names.size())).first->second;
}
void gl_bind_buffer(GLenum target, GLuint id)
{
    if (inside("glBindBuffer")) t_context->bound[target] = id;
}
void gl_bind_base(GLenum target, GLuint, GLuint id) { gl_bind_buffer(target, id); }
std::vector<uint8_t>* bound(GLenum target)
{
    if (!t_context) return nullptr;
    const GLuint id = t_context->bound[target];
    std::lock_guard lock(g_mtx);
    return id ? &g_buffers[id] : nullptr;
}
void gl_data(GLenum target, intptr_t size, const void* data, GLenum)
{
    auto* b = bound(target);
    if (!b) return;
    b->resize(static_cast<size_t>(size));
    if (data) std::memcpy(b->data(), data, b->size()), look_at(data, b->size());
}
void gl_sub_data(GLenum target, intptr_t at, intptr_t size, const void* data)
{
    auto* b = bound(target);
    if (!b) return;
    if (at < 0 || static_cast<size_t>(at + size) > b->size()) {
        std::fprintf(stderr, "[BENCH_GL] glBufferSubData past the end: %ld + %ld of %zu\n", static_cast<long>(at), static_cast<long>(size), b->size());
        return;
    }
    std::memcpy(b->data() + at, data, static_cast<size_t>(size));
    look_at(data, static_cast<size_t>(size));
}
void* gl_map(GLenum target, GLenum)
{
    auto* b = bound(target);
    return b ? b->data() : nullptr;
}
void* gl_map_range(GLenum target, intptr_t at, intptr_t size, GLbitfield)
{
    auto* b = bound(target);
    return b && static_cast<size_t>(at + size) <= b->size() ? b->data() + at : nullptr;
}
GLboolean gl_true(...) { return 1; }
void gl_buffer_parameter(GLenum target, GLenum what, GLint* v)
{
    auto* b = bound(target);
    *v = what == 0x8764 && b ? static_cast<GLint>(b->size()) : 0;
}
GLenum gl_complete(GLenum) { return GL_FRAMEBUFFER_COMPLETE; }
void gl_draw(...) { inside("glDraw*"); ++g_draws; }
// The runtime ends a frame it cannot show with glFlush, so each one counts as a frame here.
void gl_flush()
{
    if (!inside("glFlush")) return;
    const uint64_t n = ++g_frames;
    if (n > 3 && n % 60) return;
    std::lock_guard lock(g_mtx);
    std::fprintf(stderr, "[BENCH_GL] frame %llu: %llu draws, %llu uploads of %llu KB, %zu shaders so far\n", static_cast<unsigned long long>(n),
                 static_cast<unsigned long long>(g_draws), static_cast<unsigned long long>(g_uploads), static_cast<unsigned long long>(g_bytes / 1024), g_shaders.size());
}
void* gl_sync(GLenum, GLbitfield) { return reinterpret_cast<void*>(16); }
GLenum gl_signaled(void*, GLbitfield, uint64_t) { return 0x911A; }
void gl_sync_value(void*, GLenum, GLsizei, GLsizei* n, GLint* v) { if (n) *n = 1; if (v) *v = 0x9119; }
void gl_query_value(GLuint, GLenum, GLuint* v) { *v = 1; }
void gl_query_value64(GLuint, GLenum, uint64_t* v) { *v = 1; }
size_t texel(GLenum format, GLenum type)
{
    switch (type) {
    case 0x8033: case 0x8034: case 0x8363: case 0x8364: case 0x8365: case 0x8366: return 2;
    case 0x8035: case 0x8036: case 0x8367: case 0x8368: case 0x84FA: case 0x8C3B: case 0x8C3E: return 4;
    }
    const size_t parts = format == 0x1907 || format == 0x80E0 || format == 0x8D98 ? 3 : format == 0x8227 || format == 0x190A || format == 0x8228 ? 2
                         : format == 0x1908 || format == 0x80E1 || format == 0x8D99 || format == 0x8000 ? 4 : 1;
    return parts * (type == 0x1406 || type == 0x1405 || type == 0x1404 ? 4 : type == 0x1403 || type == 0x1402 || type == 0x140B ? 2 : 1);
}
bool unpacks() { return t_context && t_context->bound[0x88EC]; }  // from a buffer: the pointer is an offset
void gl_image(GLenum, GLint, GLint, GLsizei w, GLsizei h, GLint, GLenum format, GLenum type, const void* data)
{
    if (inside("glTexImage2D") && !unpacks()) look_at(data, static_cast<size_t>(w) * static_cast<size_t>(h) * texel(format, type));
}
void gl_sub_image(GLenum, GLint, GLint, GLint, GLsizei w, GLsizei h, GLenum format, GLenum type, const void* data)
{
    if (inside("glTexSubImage2D") && !unpacks()) look_at(data, static_cast<size_t>(w) * static_cast<size_t>(h) * texel(format, type));
}
void gl_packed_image(GLenum, GLint, GLenum, GLsizei, GLsizei, GLint, GLsizei bytes, const void* data)
{
    if (inside("glCompressedTexImage2D") && !unpacks()) look_at(data, static_cast<size_t>(bytes));
}
void gl_packed_sub_image(GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLsizei bytes, const void* data)
{
    if (inside("glCompressedTexSubImage2D") && !unpacks()) look_at(data, static_cast<size_t>(bytes));
}
void gl_level(GLenum, GLint, GLenum, GLint* v) { *v = 0; }
void gl_formats(GLenum, GLenum, GLenum what, GLsizei n, GLint* v) { for (GLsizei i = 0; i < n; ++i) v[i] = what == 0x9380 ? 1 : 4; }
// Everything else: nothing, and 0 for an answer. Each name has its own: the translator knows a function by its address.
void* gl_nothing()
{
    static uint32_t* s_at = nullptr;
    static size_t s_left = 0;
    std::lock_guard lock(g_mtx);
    if (!s_left) {
        s_at = static_cast<uint32_t*>(mmap(nullptr, 65536, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        s_left = 65536 / 8;
    }
    uint32_t* const code = s_at;
    s_at += 2, --s_left;
    code[0] = 0xD2800000, code[1] = 0xD65F03C0;  // mov x0, #0; ret
    __builtin___clear_cache(reinterpret_cast<char*>(code), reinterpret_cast<char*>(code + 2));
    return code;
}
void gl_compile(GLuint id)
{
    std::lock_guard lock(g_mtx);
    if (inside("glCompileShader") && g_shaders[id].size() < 2) std::fprintf(stderr, "[BENCH_GL] an empty shader is compiled\n");
}

#include "bench_host_gl.inl"

template <typename F> void* fn(F* f) { return reinterpret_cast<void*>(f); }
void* gl_function(const char* name)
{
    if (host_gl::desk()) return host_gl::function(name);
    static const std::unordered_map<std::string, void*> kKnown = {
        {"glGetString", fn(gl_string)}, {"glGetStringi", fn(gl_string_i)}, {"glGetIntegerv", fn(gl_integer)}, {"glGetIntegeri_v", fn(gl_integer_i)},
        {"glGetInteger64v", fn(gl_integer64)}, {"glGetBooleanv", fn(gl_boolean)}, {"glGetFloatv", fn(gl_float)}, {"glCreateShader", fn(gl_create)},
        {"glCreateProgram", fn(gl_create_program)}, {"glCreateShaderObjectARB", fn(gl_create)}, {"glCreateProgramObjectARB", fn(gl_create_program)},
        {"glShaderSource", fn(gl_source)}, {"glCompileShader", fn(gl_compile)}, {"glAttachShader", fn(gl_attach)}, {"glAttachObjectARB", fn(gl_attach)},
        {"glLinkProgram", fn(gl_link)}, {"glLinkProgramARB", fn(gl_link)}, {"glBindFragDataLocation", fn(gl_bind_output)},
        {"glBindAttribLocation", fn(gl_bind_input)}, {"glBindAttribLocationARB", fn(gl_bind_input)}, {"glShaderSourceARB", fn(gl_source)}, {"glGetShaderiv", fn(gl_status)}, {"glGetProgramiv", fn(gl_status)},
        {"glGetObjectParameterivARB", fn(gl_status)}, {"glGetShaderInfoLog", fn(gl_log)}, {"glGetProgramInfoLog", fn(gl_log)}, {"glGetInfoLogARB", fn(gl_log)},
        {"glGetShaderSource", fn(gl_log)}, {"glGetUniformLocation", fn(gl_place)}, {"glGetAttribLocation", fn(gl_place)}, {"glGetFragDataLocation", fn(gl_place)},
        {"glGetUniformLocationARB", fn(gl_place)}, {"glGetAttribLocationARB", fn(gl_place)}, {"glBindBuffer", fn(gl_bind_buffer)}, {"glBindBufferARB", fn(gl_bind_buffer)},
        {"glBindBufferBase", fn(gl_bind_base)}, {"glBindBufferRange", fn(gl_bind_base)}, {"glBufferData", fn(gl_data)}, {"glBufferDataARB", fn(gl_data)},
        {"glBufferSubData", fn(gl_sub_data)}, {"glBufferSubDataARB", fn(gl_sub_data)}, {"glMapBuffer", fn(gl_map)}, {"glMapBufferARB", fn(gl_map)},
        {"glMapBufferRange", fn(gl_map_range)}, {"glUnmapBuffer", fn(gl_true)}, {"glUnmapBufferARB", fn(gl_true)}, {"glGetBufferParameteriv", fn(gl_buffer_parameter)},
        {"glCheckFramebufferStatus", fn(gl_complete)}, {"glCheckFramebufferStatusEXT", fn(gl_complete)}, {"glFlush", fn(gl_flush)}, {"glFinish", fn(gl_flush)},
        {"glFenceSync", fn(gl_sync)}, {"glClientWaitSync", fn(gl_signaled)}, {"glGetSynciv", fn(gl_sync_value)}, {"glGetQueryObjectuiv", fn(gl_query_value)},
        {"glGetQueryObjectiv", fn(gl_query_value)}, {"glGetQueryObjectui64v", fn(gl_query_value64)}, {"glGetQueryObjecti64v", fn(gl_query_value64)},
        {"glTexImage2D", fn(gl_image)}, {"glTexSubImage2D", fn(gl_sub_image)}, {"glCompressedTexImage2D", fn(gl_packed_image)}, {"glTestFenceAPPLE", fn(gl_true)},
        {"glCompressedTexSubImage2D", fn(gl_packed_sub_image)}, {"glGetTexLevelParameteriv", fn(gl_level)}, {"glGetInternalformativ", fn(gl_formats)},
        {"glGenLists", fn(gl_make_lists)}, {"glNamedStringARB", fn(gl_named)}};
    const std::string n = name;
    if (auto it = kKnown.find(n); it != kKnown.end()) return it->second;
    if (n.rfind("glGen", 0) == 0 && n.rfind("glGenerate", 0) != 0) return fn(gl_make);
    if (n.rfind("glCreate", 0) == 0) return fn(gl_make);
    if (n.rfind("glDraw", 0) == 0 && n.rfind("glDrawBuffer", 0) != 0) return fn(gl_draw);
    if (n.rfind("glMultiDraw", 0) == 0) return fn(gl_draw);
    if (n.rfind("glIs", 0) == 0) return n == "glIsEnabled" ? gl_nothing() : fn(gl_true);
    return n.rfind("gl", 0) == 0 ? gl_nothing() : nullptr;
}
}  // namespace

extern "C" {
void* __real_dlopen(const char* name, int flags);
void* __real_dlsym(void* lib, const char* name);
static int g_library, g_zlib;
void* __wrap_dlopen(const char* name, int flags)
{
    if (name && !std::strcmp(name, "libEGL_mesa.so")) return &g_library;
    if (name && !std::strcmp(name, "libz.so")) return &g_zlib;  // linked into the bench
    return __real_dlopen(name, flags);
}
void* __wrap_dlsym(void* lib, const char* name)
{
    if (lib == &g_zlib) {
#define Z(n) if (!std::strcmp(name, #n)) return fn(::n);
    Z(zlibVersion) Z(zlibCompileFlags) Z(zError) Z(get_crc_table) Z(deflateInit_) Z(deflateInit2_) Z(deflate) Z(deflateEnd) Z(deflateReset)
    Z(deflateBound) Z(deflateCopy) Z(deflateParams) Z(deflatePending) Z(deflatePrime) Z(deflateSetDictionary) Z(deflateGetDictionary)
    Z(deflateSetHeader) Z(deflateTune) Z(inflateInit_) Z(inflateInit2_) Z(inflate) Z(inflateEnd) Z(inflateReset) Z(inflateReset2) Z(inflateCopy)
    Z(inflateSync) Z(inflateMark) Z(inflatePrime) Z(inflateSetDictionary) Z(inflateGetDictionary) Z(inflateGetHeader) Z(inflateBackInit_)
    Z(inflateBack) Z(inflateBackEnd) Z(compress) Z(compress2) Z(compressBound) Z(uncompress) Z(uncompress2) Z(adler32) Z(adler32_z)
    Z(adler32_combine) Z(crc32) Z(crc32_z) Z(crc32_combine)
#undef Z
        return nullptr;
    }
    if (lib != &g_library) return __real_dlsym(lib, name);
    static const std::unordered_map<std::string, void*> kEgl = {
        {"eglGetProcAddress", fn(gl_function)}, {"eglGetError", fn(egl_error)}, {"eglInitialize", fn(egl_initialize)}, {"eglQueryString", fn(egl_string)},
        {"eglBindAPI", fn(egl_one)}, {"eglChooseConfig", fn(egl_choose)}, {"eglGetConfigAttrib", fn(egl_config)}, {"eglCreateContext", fn(egl_create)},
        {"eglDestroyContext", fn(egl_destroy)}, {"eglCreatePbufferSurface", fn(egl_pbuffer)}, {"eglDestroySurface", fn(egl_one)},
        {"eglMakeCurrent", fn(egl_make_current)}, {"eglReleaseThread", fn(egl_one)}, {"eglGetPlatformDisplay", fn(egl_display)},
        {"eglCreateImage", fn(egl_no_image)}, {"eglDestroyImage", fn(egl_one)}};
    if (host_gl::desk() && std::strcmp(name, "eglGetProcAddress") != 0) {
        if (void* p = host_gl::function(name)) return p;
    }
    const auto it = kEgl.find(name);
    return it == kEgl.end() ? nullptr : it->second;
}
}
