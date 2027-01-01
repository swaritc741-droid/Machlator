// gl_frames.hpp against a real Vulkan driver and a real OpenGL on a PC: frames of an EGL pbuffer into LINEAR Vulkan
// images, through the image's memory (GL_EXT_memory_object_fd) and by reading the frame back, as on a phone whose driver
// has no dma-bufs. run_gl_frames_test.sh builds and runs it in Linux / WSL with Mesa's Zink over lavapipe.
#include <dlfcn.h>
#include <vulkan/vulkan.h>

#include <poll.h>

#include <cstdio>
#include <vector>

#include "../../runtime/graphics/gl/gl_frames.hpp"
#include "../../runtime/graphics/gl/gl_selftest.hpp"
#include "../../runtime/graphics/gl/gl_shader_source.hpp"
#include "../../runtime/graphics/gl/gl_surface_copy.hpp"

using namespace machlator::gfx::gl;

namespace {
int g_failed = 0;
void check(bool ok, const char* what) {
    std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_failed;
}

VkInstance g_inst;
VkPhysicalDevice g_phys;
VkDevice g_dev;
bool g_semaphores = false;  // VK_KHR_external_semaphore_fd

bool make_device() {
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    if (vkCreateInstance(&ici, nullptr, &g_inst) != VK_SUCCESS) return false;
    uint32_t n = 1;
    vkEnumeratePhysicalDevices(g_inst, &n, &g_phys);
    if (n == 0) return false;
    VkPhysicalDeviceProperties p{};
    vkGetPhysicalDeviceProperties(g_phys, &p);
    uint32_t exts = 0;
    vkEnumerateDeviceExtensionProperties(g_phys, nullptr, &exts, nullptr);
    std::vector<VkExtensionProperties> list(exts);
    vkEnumerateDeviceExtensionProperties(g_phys, nullptr, &exts, list.data());
    bool dma_buf = false;
    for (const auto& x : list) dma_buf |= std::strstr(x.extensionName, "dma_buf") != nullptr;
    std::printf("Vulkan: %s, dma-bufs %s\n", p.deviceName, dma_buf ? "shown" : "hidden");
    const float prio = 1.0f;
    VkDeviceQueueCreateInfo q{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    q.queueCount = 1;
    q.pQueuePriorities = &prio;
    const char* const ext[] = {VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME};
    for (const auto& x : list) g_semaphores |= std::strcmp(x.extensionName, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME) == 0;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &q;
    dci.enabledExtensionCount = g_semaphores ? 2 : 1;
    dci.ppEnabledExtensionNames = ext;
    return vkCreateDevice(g_phys, &dci, nullptr, &g_dev) == VK_SUCCESS;
}

// As VkContext::create_linear_shared_image does it.
LinearImage make_image(uint32_t w, uint32_t h) {
    LinearImage out;
    VkExternalMemoryImageCreateInfo ext{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    ext.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.pNext = &ext;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = VK_FORMAT_R8G8B8A8_UNORM;
    ici.extent = {w, h, 1};
    ici.mipLevels = ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_LINEAR;
    ici.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                VK_IMAGE_USAGE_SAMPLED_BIT;
    VkImage image{};
    if (vkCreateImage(g_dev, &ici, nullptr, &image) != VK_SUCCESS) return out;
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(g_dev, image, &req);
    VkPhysicalDeviceMemoryProperties mp{};
    vkGetPhysicalDeviceMemoryProperties(g_phys, &mp);
    VkExportMemoryAllocateInfo exp{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO};
    exp.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.pNext = &exp;
    mai.allocationSize = req.size;
    constexpr VkMemoryPropertyFlags kWant = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
        if ((req.memoryTypeBits >> i & 1) && (mp.memoryTypes[i].propertyFlags & kWant) == kWant) mai.memoryTypeIndex = i;
    }
    VkDeviceMemory mem{};
    if (vkAllocateMemory(g_dev, &mai, nullptr, &mem) != VK_SUCCESS) return out;
    vkBindImageMemory(g_dev, image, mem, 0);
    void* map = nullptr;
    vkMapMemory(g_dev, mem, 0, VK_WHOLE_SIZE, 0, &map);
    const VkImageSubresource sub{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
    VkSubresourceLayout layout{};
    vkGetImageSubresourceLayout(g_dev, image, &sub, &layout);
    VkMemoryGetFdInfoKHR gfi{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
    gfi.memory = mem;
    gfi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    reinterpret_cast<PFN_vkGetMemoryFdKHR>(vkGetDeviceProcAddr(g_dev, "vkGetMemoryFdKHR"))(g_dev, &gfi, &out.fd);
    out.memory_size = req.size;
    out.pixels = static_cast<uint8_t*>(map) + layout.offset;
    out.pitch = layout.rowPitch;
    return out;
}

template <typename F>
void get(const Egl& e, F& f, const char* name) {
    f = reinterpret_cast<F>(e.GetProcAddress(name));
}

// The test's own GL, besides what the runtime calls.
void (*ClearColor)(float, float, float, float);
void (*Clear)(GLbitfield);
void (*Scissor)(GLint, GLint, GLsizei, GLsizei);

bool make_gl(Egl& e) {
    void* lib = dlopen("libEGL.so.1", RTLD_NOW);
    if (!lib) return false;
    e.GetProcAddress = reinterpret_cast<decltype(e.GetProcAddress)>(dlsym(lib, "eglGetProcAddress"));
    get(e, e.GetError, "eglGetError");
    get(e, e.GetPlatformDisplay, "eglGetPlatformDisplay");
    get(e, e.Initialize, "eglInitialize");
    get(e, e.BindAPI, "eglBindAPI");
    get(e, e.ChooseConfig, "eglChooseConfig");
    get(e, e.GetConfigAttrib, "eglGetConfigAttrib");
    get(e, e.CreateContext, "eglCreateContext");
    get(e, e.DestroyContext, "eglDestroyContext");
    get(e, e.CreatePbufferSurface, "eglCreatePbufferSurface");
    get(e, e.MakeCurrent, "eglMakeCurrent");
    get(e, e.DestroySurface, "eglDestroySurface");
    get(e, e.ActiveTexture, "glActiveTexture");
    get(e, e.GetIntegerv, "glGetIntegerv");
    get(e, e.Enable, "glEnable");
    get(e, e.Disable, "glDisable");
    get(e, e.GenTextures, "glGenTextures");
    get(e, e.BindTexture, "glBindTexture");
    get(e, e.GenFramebuffers, "glGenFramebuffers");
    get(e, e.BindFramebuffer, "glBindFramebuffer");
    get(e, e.DeleteFramebuffers, "glDeleteFramebuffers");
    get(e, e.DeleteTextures, "glDeleteTextures");
    get(e, e.FramebufferTexture2D, "glFramebufferTexture2D");
    get(e, e.CheckFramebufferStatus, "glCheckFramebufferStatus");
    get(e, e.ReadBuffer, "glReadBuffer");
    get(e, e.DrawBuffer, "glDrawBuffer");
    get(e, e.BlitFramebuffer, "glBlitFramebuffer");
    get(e, e.Finish, "glFinish");
    get(e, e.GetString, "glGetString");
    get(e, e.GetStringi, "glGetStringi");
    get(e, e.GlGetError, "glGetError");
    get(e, e.TexParameteri, "glTexParameteri");
    get(e, e.CreateMemoryObjectsEXT, "glCreateMemoryObjectsEXT");
    get(e, e.DeleteMemoryObjectsEXT, "glDeleteMemoryObjectsEXT");
    get(e, e.MemoryObjectParameterivEXT, "glMemoryObjectParameterivEXT");
    get(e, e.ImportMemoryFdEXT, "glImportMemoryFdEXT");
    get(e, e.TexStorageMem2DEXT, "glTexStorageMem2DEXT");
    get(e, e.IsEnabled, "glIsEnabled");
    get(e, e.GetIntegeri_v, "glGetIntegeri_v");
    get(e, e.ColorMaski, "glColorMaski");
    get(e, e.ScissorIndexed, "glScissorIndexed");
    get(e, e.ClearBufferfv, "glClearBufferfv");
    get(e, e.BindBuffer, "glBindBuffer");
    get(e, e.PixelStorei, "glPixelStorei");
    get(e, e.ReadPixels, "glReadPixels");
    get(e, ClearColor, "glClearColor");
    get(e, Clear, "glClear");
    get(e, Scissor, "glScissor");
    e.dpy = e.GetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, nullptr, nullptr);
    if (!e.dpy || !e.Initialize(e.dpy, nullptr, nullptr)) return false;
    get(e, e.QueryString, "eglQueryString");
    if (std::strstr(e.QueryString(e.dpy, EGL_EXTENSIONS), "EGL_ANDROID_native_fence_sync")) {
        get(e, e.CreateSync, "eglCreateSyncKHR");
        get(e, e.DestroySync, "eglDestroySyncKHR");
        get(e, e.DupNativeFenceFD, "eglDupNativeFenceFDANDROID");
    }
    return true;
}

// Frames this thread does not wait for: the queue does, over a semaphore made of OpenGL's fence, as gl_context.cpp and
// VkContext::import_ready_fd do it. Behind that wait the image holds the whole frame. `into`: the framebuffer over `image`.
void check_fences(const Egl& e, GLuint into, const LinearImage& image, uint32_t w, uint32_t h) {
    if (!g_semaphores || !e.CreateSync) return std::printf("      no fences here: not checked\n"), void();
    VkQueue queue{};
    vkGetDeviceQueue(g_dev, 0, 0, &queue);
    VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkSemaphore drawn{};
    VkFence fence{};
    vkCreateSemaphore(g_dev, &sci, nullptr, &drawn);
    vkCreateFence(g_dev, &fci, nullptr, &fence);
    const auto import = reinterpret_cast<PFN_vkImportSemaphoreFdKHR>(vkGetDeviceProcAddr(g_dev, "vkImportSemaphoreFdKHR"));
    const auto gw = static_cast<GLint>(w), gh = static_cast<GLint>(h);
    int fences = 0, early = 0, whole = 0, times = 0;
    constexpr int kFrames = 40;
    for (int i = 0; i < kFrames; ++i) {
        const auto color = static_cast<uint8_t>(20 + 5 * i);
        e.BindFramebuffer(GL_DRAW_FRAMEBUFFER, into);
        ClearColor(0, 0, 0, 1);
        Clear(GL_COLOR_BUFFER_BIT);
        e.BindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        for (int k = 0; k < 30; ++k) {  // something to do, the color of this frame last
            ClearColor(static_cast<float>(k == 29 ? color : k) / 255.0f, 0, 1, 1);
            Clear(GL_COLOR_BUFFER_BIT);
            e.BindFramebuffer(GL_DRAW_FRAMEBUFFER, into);
            e.BlitFramebuffer(0, 0, gw, gh, 0, gh, gw, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
            e.BindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        }
        const int fd = gpu_done_fence(&e);
        if (fd < 0) break;
        ++fences;
        pollfd ready{fd, POLLIN, 0};
        early += ::poll(&ready, 1, 0) == 0;
        const int watched = ::dup(fd);
        VkImportSemaphoreFdInfoKHR info{VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR};
        info.semaphore = drawn;
        info.flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT;
        info.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
        info.fd = fd;
        if (import(g_dev, &info) != VK_SUCCESS) break;
        const VkPipelineStageFlags all = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &drawn;
        si.pWaitDstStageMask = &all;
        vkQueueSubmit(queue, 1, &si, fence);
        if (vkWaitForFences(g_dev, 1, &fence, VK_TRUE, 10'000'000'000) != VK_SUCCESS) break;
        vkResetFences(g_dev, 1, &fence);
        times += ready_since_ns(watched) > 0;
        ::close(watched);
        const uint8_t* const last = image.pixels + (h - 1) * image.pitch + (w - 1) * 4;
        whole += image.pixels[0] == color && last[0] == color && last[2] == 255;
    }
    std::printf("      %d fences, %d of them before the frame was done, %d frames whole behind the wait, %d times read\n", fences, early, whole, times);
    check(fences == kFrames && whole == kFrames, "the queue waits for a frame OpenGL is still drawing");
    if (times != 0) check(times == kFrames, "the fence says when that was");  // the kernel's own fences alone do
    check(e.GlGetError() == 0, "no GL error comes of it");
    vkDestroySemaphore(g_dev, drawn, nullptr);
    vkDestroyFence(g_dev, fence, nullptr);
}

// A game that asks for 24 bits of color without alpha gets 8 bits a channel, not the 10 that EGL puts first.
EGLConfig config_of(const Egl& e, bool alpha) {
    EGLConfig cfg = choose_config(&e, alpha, 0, 0, 0);
    EGLint bits[4] = {};
    if (cfg) {
        const EGLint names[4] = {EGL_RED_SIZE, EGL_GREEN_SIZE, EGL_BLUE_SIZE, EGL_ALPHA_SIZE};
        for (int i = 0; i < 4; ++i) e.GetConfigAttrib(e.dpy, cfg, names[i], &bits[i]);
    }
    std::printf("config %s alpha: %d %d %d %d\n", alpha ? "with" : "without", bits[0], bits[1], bits[2], bits[3]);
    check(bits[0] == 8 && bits[1] == 8 && bits[2] == 8 && bits[3] == (alpha ? 8 : 0), "8 bits a channel, alpha as asked");
    return cfg;
}

// Sizes no config has: a Mac gives the closest there is, so a game gets its context all the same.
void check_wishes(const Egl& e) {
    struct Wish {
        EGLint depth, stencil, samples;       // asked for
        EGLint got_depth, got_stencil, most;  // at least, at least, at most this many samples
        const char* what;
    };
    for (const Wish& w : {Wish{24, 8, 0, 24, 8, 0, "24 bits of depth, 8 of stencil"},
                          Wish{32, 0, 0, 24, 0, 0, "32 bits of depth: 24"},
                          Wish{32, 8, 4, 24, 8, 4, "32 bits of depth, stencil and 4 samples"},
                          Wish{24, 16, 0, 24, 8, 0, "16 bits of stencil: 8"},
                          Wish{24, 8, 64, 24, 8, 32, "64 samples: as many as there are"}}) {
        EGLint d = 0, s = 0, m = 0;
        const EGLConfig cfg = choose_config(&e, false, w.depth, w.stencil, w.samples);
        if (cfg) {
            e.GetConfigAttrib(e.dpy, cfg, EGL_DEPTH_SIZE, &d);
            e.GetConfigAttrib(e.dpy, cfg, EGL_STENCIL_SIZE, &s);
            e.GetConfigAttrib(e.dpy, cfg, EGL_SAMPLES, &m);
        }
        check(cfg && d >= w.got_depth && s >= w.got_stencil && m <= w.most && (m > 0) == (w.samples > 0), w.what);
    }
}

// The frame: red, with a green block in the top left corner (GL counts rows from the bottom).
void draw_frame(const Egl& e, uint32_t w, uint32_t h) {
    e.Disable(GL_SCISSOR_TEST);
    ClearColor(1, 0, 0, 1);
    Clear(GL_COLOR_BUFFER_BIT);
    e.Enable(GL_SCISSOR_TEST);
    Scissor(0, static_cast<GLint>(h - h / 4), static_cast<GLsizei>(w / 3), static_cast<GLsizei>(h / 4));
    ClearColor(0, 1, 0, 1);
    Clear(GL_COLOR_BUFFER_BIT);
    e.Disable(GL_SCISSOR_TEST);
}
bool frame_is_in(const LinearImage& l, uint32_t w, uint32_t h, bool tell = true) {
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const uint8_t* p = l.pixels + y * l.pitch + x * 4;
            const bool green = x < w / 3 && y < h / 4;
            if (p[0] != (green ? 0 : 255) || p[1] != (green ? 255 : 0) || p[2] != 0 || p[3] != 255) {
                if (tell) std::printf("      first wrong pixel: %u,%u = %u %u %u %u\n", x, y, p[0], p[1], p[2], p[3]);
                return false;
            }
        }
    }
    return true;
}

void run(const Egl& e, EGLConfig cfg, bool core, uint32_t w, uint32_t h) {
    std::printf("--- %s context, %ux%u\n", core ? "core" : "compatibility", w, h);
    e.BindAPI(EGL_OPENGL_API);
    const EGLint compat_attrs[] = {EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_COMPATIBILITY_PROFILE_BIT, EGL_NONE};
    const EGLint core_attrs[] = {EGL_CONTEXT_MAJOR_VERSION, 4, EGL_CONTEXT_MINOR_VERSION, 1, EGL_CONTEXT_OPENGL_PROFILE_MASK,
                                 EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE};
    EGLContext ctx = e.CreateContext(e.dpy, cfg, nullptr, core ? core_attrs : compat_attrs);
    const EGLint pb[] = {EGL_WIDTH, static_cast<EGLint>(w), EGL_HEIGHT, static_cast<EGLint>(h), EGL_NONE};
    EGLSurface surface = e.CreatePbufferSurface(e.dpy, cfg, pb);
    if (!ctx || !e.MakeCurrent(e.dpy, surface, surface, ctx)) return check(false, "a context on a pbuffer");
    std::printf("OpenGL: %s, %s\n", reinterpret_cast<const char*>(e.GetString(GL_RENDERER)),
                reinterpret_cast<const char*>(e.GetString(GL_VERSION)));
    check(can_import_memory_fd(&e), "the host GL imports memory fds");
    check(can_read_back(&e), "the host GL reads frames back the right way up");

    const LinearImage shared = make_image(w, h);
    if (shared.fd < 0 || !shared.pixels) return check(false, "a linear image with an fd and a mapping");
    GLuint tex = 0, fb = 0;
    e.GenTextures(1, &tex);
    e.BindTexture(GL_TEXTURE_2D, tex);
    const bool imported = import_memory_fd(&e, shared, w, h);
    check(imported, "the image's memory is a texture's storage");
    if (imported) {
        e.GenFramebuffers(1, &fb);
        e.BindFramebuffer(GL_DRAW_FRAMEBUFFER, fb);
        e.FramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
        check(e.CheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "its framebuffer is complete");
        // A game's state that must neither change the check nor be changed by it.
        e.ColorMaski(0, 1, 0, 1, 0);
        Scissor(3, 4, 5, 6);
        e.Enable(GL_RASTERIZER_DISCARD);
        check(layout_matches(&e, shared, w, h), "both sides lay it out alike");
        LinearImage wrong = shared;
        wrong.pitch -= 64;
        check(!layout_matches(&e, wrong, w, h), "another pitch is noticed");
        GLint mask[4] = {}, box[4] = {};
        e.GetIntegerv(GL_COLOR_WRITEMASK, mask);
        e.GetIntegerv(GL_SCISSOR_BOX, box);
        check(mask[0] && !mask[1] && mask[2] && !mask[3] && box[0] == 3 && box[1] == 4 && box[2] == 5 && box[3] == 6 &&
                  e.IsEnabled(GL_RASTERIZER_DISCARD) && !e.IsEnabled(GL_SCISSOR_TEST),
              "the game's state is put back");
        e.ColorMaski(0, 1, 1, 1, 1);
        e.Disable(GL_RASTERIZER_DISCARD);
        e.BindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        draw_frame(e, w, h);
        e.BindFramebuffer(GL_DRAW_FRAMEBUFFER, fb);
        const auto gw = static_cast<GLint>(w), gh = static_cast<GLint>(h);
        e.BlitFramebuffer(0, 0, gw, gh, 0, gh, gw, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        e.BindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        e.Finish();
        arrives_soon([&] { return frame_is_in(shared, w, h, false); });
        check(frame_is_in(shared, w, h), "a frame arrives through the shared memory");
        const FrameLook l = look_at(shared.pixels, shared.pitch, w, h);
        check(l.lit == 1000 && l.mean[0] > 200 && l.mean[1] > 10 && l.mean[2] == 0, "the log's look at it sees the colors");
        check_fences(e, fb, shared, w, h);
    }

    const LinearImage copy = make_image(w, h);
    draw_frame(e, w, h);
    GLuint pbo_bound = 77;  // a name of the game's own, bound while the frame is read
    if (!core) e.BindBuffer(GL_PIXEL_PACK_BUFFER, pbo_bound);
    e.PixelStorei(GL_PACK_SKIP_ROWS, 5);
    e.PixelStorei(GL_PACK_ALIGNMENT, 1);
    e.ReadBuffer(GL_BACK);
    read_back_frame(&e, copy, w, h);
    check(frame_is_in(copy, w, h), "a frame arrives by reading it back");
    GLint rows = 0, align = 0, invert = 1, bound = 0;
    e.GetIntegerv(GL_PACK_SKIP_ROWS, &rows);
    e.GetIntegerv(GL_PACK_ALIGNMENT, &align);
    e.GetIntegerv(GL_PACK_INVERT_MESA, &invert);
    e.GetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &bound);
    check(rows == 5 && align == 1 && invert == 0 && bound == (core ? 0 : 77), "the game's pixel store state is put back");
    check(e.GlGetError() == 0, "no GL error is left for the game");
    e.MakeCurrent(e.dpy, nullptr, nullptr, nullptr);
    e.DestroyContext(e.dpy, ctx);
}

// A picture of the runtime's Vulkan side in a game's rectangle texture (gl_surface_copy.hpp), shown as a game shows it: a
// framebuffer over the texture, blitted into framebuffer 0. The pictures: one color with a corner of another.
void paint(const LinearImage& l, uint32_t w, uint32_t h, const uint8_t (&ground)[4], const uint8_t (&corner)[4]) {
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) std::memcpy(l.pixels + y * l.pitch + x * 4, x < w / 3 && y < h / 4 ? corner : ground, 4);
    }
}
bool texture_holds(const Egl& e, GLuint frame, uint32_t w, uint32_t h, const uint8_t (&ground)[4], const uint8_t (&corner)[4]) {
    const auto gw = static_cast<GLint>(w), gh = static_cast<GLint>(h);
    e.BindFramebuffer(GL_READ_FRAMEBUFFER, frame);
    e.BindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    e.BlitFramebuffer(0, 0, gw, gh, 0, 0, gw, gh, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    e.BindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    std::vector<uint8_t> seen(size_t{w} * h * 4);
    e.ReadPixels(0, 0, gw, gh, GL_RGBA, GL_UNSIGNED_BYTE, seen.data());
    e.BindFramebuffer(GL_READ_FRAMEBUFFER, frame);
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const uint8_t* const p = seen.data() + (size_t{y} * w + x) * 4;
            const auto& want = x < w / 3 && y < h / 4 ? corner : ground;
            if (std::memcmp(p, want, 3) != 0) {
                std::printf("      first wrong pixel: %u,%u = %u %u %u\n", x, y, p[0], p[1], p[2]);
                return false;
            }
        }
    }
    return true;
}
void check_surface_copies(const Egl& e, EGLConfig cfg, uint32_t w, uint32_t h, GLenum storage) {
    std::printf("--- a surface's picture in a rectangle texture, %ux%u, storage 0x%x\n", w, h, storage);
    const EGLint attrs[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 2, EGL_CONTEXT_OPENGL_PROFILE_MASK,
                            EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE};
    const EGLContext ctx = e.CreateContext(e.dpy, cfg, nullptr, attrs);
    const EGLint pb[] = {EGL_WIDTH, static_cast<EGLint>(w), EGL_HEIGHT, static_cast<EGLint>(h), EGL_NONE};
    const EGLSurface surface = e.CreatePbufferSurface(e.dpy, cfg, pb);
    if (!ctx || !e.MakeCurrent(e.dpy, surface, surface, ctx)) return check(false, "a context on a pbuffer");
    const CopyFn& f = copy_functions(&e);
    check(f.ok && f.CopyImageSubData, "the host GL has what the copy needs");

    GLuint mine[2] = {}, frame = 0;  // the game's: the surface's texture, and a 2D one it has bound meanwhile
    e.GenTextures(2, mine);
    e.BindTexture(GL_TEXTURE_2D, mine[1]);
    e.BindTexture(GL_TEXTURE_RECTANGLE, mine[0]);
    f.TexImage2D(GL_TEXTURE_RECTANGLE, 0, static_cast<GLint>(storage), static_cast<GLsizei>(w), static_cast<GLsizei>(h), 0, 0x80E1,
                 0x8367, nullptr);
    e.GenFramebuffers(1, &frame);
    e.BindFramebuffer(GL_READ_FRAMEBUFFER, frame);
    e.FramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_RECTANGLE, mine[0], 0);
    e.ReadBuffer(GL_COLOR_ATTACHMENT0);
    check(e.CheckFramebufferStatus(GL_READ_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "the game's framebuffer over it is complete");
    check(texture_in_use(&e, f, GL_TEXTURE_RECTANGLE, mine[0], true) && !texture_in_use(&e, f, GL_TEXTURE_RECTANGLE, mine[1], true),
          "a blit out of that framebuffer reads it");
    check(texture_in_use(&e, f, GL_TEXTURE_RECTANGLE, mine[0], false) && !texture_in_use(&e, f, GL_TEXTURE_RECTANGLE, 999, false),
          "a draw with it bound may read it");
    f.PixelStorei(0x0CF2 /* UNPACK_ROW_LENGTH */, 17);

    static constexpr uint8_t kA[4] = {250, 10, 30, 255}, kB[4] = {1, 240, 60, 255}, kC[4] = {20, 40, 200, 255}, kD[4] = {90, 200, 7, 255};
    const auto run_way = [&](LinearImage image, PictureCopy::Way want, const char* first, const char* next) {
        SharedPicture p;
        p.memory = image;
        p.width = w + 16;  // the surface is larger than the texture
        p.height = h + 8;
        const auto name = [&] {
            GLuint n = 0;
            e.GenTextures(1, &n);
            return n;
        };
        PictureCopy copy;
        const auto gw = static_cast<GLsizei>(w), gh = static_cast<GLsizei>(h);
        paint(image, w, h, kA, kB);
        copy.take(&e, p, GL_TEXTURE_RECTANGLE, mine[0], gw, gh, name);
        check(copy.way() == want && texture_holds(e, frame, w, h, kA, kB), first);
        bool all = true;
        for (int i = 0; i < 6; ++i) {
            e.Finish();  // the GPU is past the picture before this one
            paint(image, w, h, i % 2 ? kA : kC, i % 2 ? kB : kD);
            copy.take(&e, p, GL_TEXTURE_RECTANGLE, mine[0], gw, gh, name);
            all &= i % 2 ? texture_holds(e, frame, w, h, kA, kB) : texture_holds(e, frame, w, h, kC, kD);
        }
        check(all, next);
        copy.drop(&e);
    };
    LinearImage image = make_image(w + 16, h + 8);
    run_way(image, PictureCopy::Way::kGpu, "the first picture arrives", "the pictures after it arrive through the shared memory");
    image.fd = -1;
    run_way(image, PictureCopy::Way::kCpu, "the first picture arrives without shared memory", "and so do the ones after it");
    image.pixels = nullptr;
    SharedPicture none;
    none.memory = image, none.width = w, none.height = h;
    PictureCopy nothing;
    nothing.take(&e, none, GL_TEXTURE_RECTANGLE, mine[0], static_cast<GLsizei>(w), static_cast<GLsizei>(h), [] { return GLuint{0}; });
    check(nothing.way() == PictureCopy::Way::kNone, "a driver that shares nothing at all is noticed");

    GLint flat = 0, rect = 0, length = 0, read = 0;
    e.GetIntegerv(GL_TEXTURE_BINDING_2D, &flat);
    e.GetIntegerv(0x84F6, &rect);
    e.GetIntegerv(0x0CF2, &length);
    e.GetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
    check(static_cast<GLuint>(flat) == mine[1] && static_cast<GLuint>(rect) == mine[0] && length == 17 &&
              static_cast<GLuint>(read) == frame && e.GlGetError() == 0,
          "the game's state is as it was and no error is left");
    e.MakeCurrent(e.dpy, nullptr, nullptr, nullptr);
    e.DestroyContext(e.dpy, ctx);
}

// GLSL as games that Apple's compiler has taken have it, and what Mesa says to it before and after our change.
struct SourceCase {
    const char* what;
    GLenum stage;
    const char* text;
    bool changed;   // we change it
    bool compiles;  // after that
};
constexpr GLenum kVs = 0x8B31, kFs = 0x8B30;
constexpr SourceCase kSources[] = {
    {"outputs with values, an array too", kVs,
     "#version 150\n#extension GL_ARB_shading_language_420pack : require\nin vec4 pos;\nvec4 p = pos;\n"
     "out vec4 v[3] = vec4[3](vec4(0.0),vec4(0.0),\n  vec4(1.0)); // three, out\nout float fog = 0.0;\n"
     "void main()\n{\nv[0].xy = p.xy;\nfog = fog + 1.0;\ngl_Position = p;\n}\n", true, true},
    {"several in one declaration, qualifiers", kVs,
     "#version 410\nlayout(location = 2) flat out int a = 3, b, c = (1, 2);\nsmooth out vec2 uv /* = 1 */ = vec2(0.5);\n"
     "void main(void) { b = a; gl_Position = vec4(uv, float(c), 1.0); }\n", true, true},
    {"one behind an #if that is off", kVs,
     "#version 150\n#if 0\nout vec4 x = vec4(1.0);\n#else\nout vec3 x = vec3(2.0);\n#endif\n"
     "float f(out int n) { n = 1; return 0.0; }\nvoid main() { int n; gl_Position = vec4(x, f(n)); }\n", true, true},
    {"a fragment's output", kFs, "#version 150\nout vec4 color = vec4(0.25);\nvoid main() { color.r = 1.0; }\n", true, true},
    {"a block, a macro and an out parameter", kVs,
     "#version 150\n#define out_one out vec4 q = vec4(1.0);\nout Data { vec4 a; } data[1];\nconst float kOut = 1.0;\n"
     "void g(out vec4 r);\nvoid g(out vec4 r) { r = vec4(kOut); }\nvoid main() { g(data[0].a); gl_Position = data[0].a; }\n",
     false, true},
    {"no main()", kVs, "#version 150\nout vec4 x = vec4(1.0);\nfloat f() { return x.x; }\n", false, false},
};

void check_sources(const Egl& e, EGLConfig cfg) {
    std::printf("--- GLSL only Apple's compiler takes\n");
    const EGLint attrs[] = {EGL_CONTEXT_MAJOR_VERSION, 4, EGL_CONTEXT_MINOR_VERSION, 1, EGL_CONTEXT_OPENGL_PROFILE_MASK,
                            EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE};
    const EGLint pb[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
    EGLContext ctx = e.CreateContext(e.dpy, cfg, nullptr, attrs);
    EGLSurface surface = e.CreatePbufferSurface(e.dpy, cfg, pb);
    if (!ctx || !e.MakeCurrent(e.dpy, surface, surface, ctx)) return check(false, "a context for them");
    GLuint (*create)(GLenum);
    void (*source)(GLuint, GLsizei, const char* const*, const GLint*);
    void (*compile)(GLuint);
    void (*iv)(GLuint, GLenum, GLint*);
    void (*log)(GLuint, GLsizei, GLsizei*, char*);
    get(e, create, "glCreateShader");
    get(e, source, "glShaderSource");
    get(e, compile, "glCompileShader");
    get(e, iv, "glGetShaderiv");
    get(e, log, "glGetShaderInfoLog");
    const auto compiles = [&](GLenum stage, const char* text, char (&said)[400]) {
        const GLuint s = create(stage);
        source(s, 1, &text, nullptr);
        compile(s);
        GLint ok = 0;
        iv(s, 0x8B81, &ok);
        said[0] = 0;
        log(s, sizeof(said), nullptr, said);
        return ok != 0;
    };
    for (const SourceCase& c : kSources) {
        char said[400];
        const std::string ours = outputs_set_in_main(c.text);
        check(ours.empty() != c.changed, c.what);
        if (c.changed) check(!compiles(c.stage, c.text, said), "  Mesa refuses it as it is");
        const bool ok = compiles(c.stage, ours.empty() ? c.text : ours.c_str(), said);
        check(ok == c.compiles, c.compiles ? "  it compiles" : "  it keeps Mesa's message");
        if (ok != c.compiles) std::printf("%s\n%s\n", said, ours.c_str());
    }
    e.MakeCurrent(e.dpy, nullptr, nullptr, nullptr);
    e.DestroyContext(e.dpy, ctx);
}
}  // namespace

int main() {
    if (!make_device()) {
        std::printf("no Vulkan device\n");
        return 2;
    }
    Egl e;
    if (!make_gl(e)) {
        std::printf("no EGL display\n");
        return 2;
    }
    e.BindAPI(EGL_OPENGL_API);
    const EGLConfig with_alpha = config_of(e, true), opaque = config_of(e, false);
    run(e, with_alpha, false, 1920, 1080);
    run(e, with_alpha, true, 1366, 771);  // rows that are no round number of bytes
    run(e, opaque, true, 1280, 720);
    check_surface_copies(e, opaque, 1920, 1080, GL_RGBA8);
    check_surface_copies(e, opaque, 1366, 771, 0x8C43 /* SRGB8_ALPHA8 */);
    check_wishes(e);
    std::printf("--- framebuffer 0 with 4 samples a pixel\n");
    run(e, choose_config(&e, false, 24, 8, 4), false, 1280, 720);
    run(e, choose_config(&e, true, 24, 0, 4), true, 1366, 771);
    check_sources(e, opaque);
    const SelfTest self = run_self_test(&e);
    std::printf("--- self-test: %s\n", self.text.c_str());
    check(self.ok, "the self-test a game's first frame runs");
    std::printf(g_failed ? "%d FAILED\n" : "all passed\n", g_failed);
    return g_failed ? 1 : 0;
}
