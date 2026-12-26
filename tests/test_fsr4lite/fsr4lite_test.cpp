// FSR 4 Lite (runtime/third_party/fsr4lite) on the PC's software Vulkan: a moving scene with a known answer, at several output
// sizes, both directions of depth, with and without VK_KHR_compute_shader_derivatives, and with the network on a stand-in NPU.
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "fsr4lite_bridge.h"
extern "C" int g_fake_npu_refuse_signed, g_fake_npu_fail, g_fake_npu_runs;

static int g_bad = 0, g_checks = 0;
static void check(bool ok, const std::string& what) {
    g_checks++;
    if (!ok) g_bad++;
    std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what.c_str());
    std::fflush(stdout);
}
#define VK(x) do { const VkResult r_ = (x); if (r_ != VK_SUCCESS) { std::printf("%s = %d\n", #x, r_); std::exit(2); } } while (0)

static VkInstance inst;
static VkPhysicalDevice phys;
static VkDevice dev;
static VkQueue queue;
static VkCommandPool pool;
static Fsr4lDevice fd;

static uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags f) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) if ((bits >> i & 1) && (mp.memoryTypes[i].propertyFlags & f) == f) return i;
    std::exit(3);
}
struct Img { VkImage i{}; VkDeviceMemory m{}; VkImageView v{}; VkFormat f{}; uint32_t w{}, h{}; };
static Img make_img(uint32_t w, uint32_t h, VkFormat f, VkImageUsageFlags u) {
    Img r;
    r.f = f; r.w = w; r.h = h;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D; ci.format = f; ci.extent = {w, h, 1}; ci.mipLevels = ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT; ci.usage = u | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    VK(vkCreateImage(dev, &ci, nullptr, &r.i));
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(dev, r.i, &mr);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, mem_type(mr.memoryTypeBits, 0)};
    VK(vkAllocateMemory(dev, &ai, nullptr, &r.m));
    VK(vkBindImageMemory(dev, r.i, r.m, 0));
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = r.i; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = f;
    vi.subresourceRange = {VkImageAspectFlags(f == VK_FORMAT_D32_SFLOAT ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT), 0, 1, 0, 1};
    VK(vkCreateImageView(dev, &vi, nullptr, &r.v));
    return r;
}
static void free_img(Img& i) { vkDestroyImageView(dev, i.v, nullptr); vkDestroyImage(dev, i.i, nullptr); vkFreeMemory(dev, i.m, nullptr); }
struct Buf { VkBuffer b{}; VkDeviceMemory m{}; void* p{}; };
static Buf make_buf(VkDeviceSize n) {
    Buf r;
    VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    ci.size = n; ci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VK(vkCreateBuffer(dev, &ci, nullptr, &r.b));
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(dev, r.b, &mr);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    VK(vkAllocateMemory(dev, &ai, nullptr, &r.m));
    VK(vkBindBufferMemory(dev, r.b, r.m, 0));
    VK(vkMapMemory(dev, r.m, 0, VK_WHOLE_SIZE, 0, &r.p));
    return r;
}
static void free_buf(Buf& b) { vkDestroyBuffer(dev, b.b, nullptr); vkFreeMemory(dev, b.m, nullptr); }
static void bar(VkCommandBuffer cb, const Img& i, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT; b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = from; b.newLayout = to; b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.image = i.i;
    b.subresourceRange = {VkImageAspectFlags(i.f == VK_FORMAT_D32_SFLOAT ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT), 0, 1, 0, 1};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
}
static uint16_t half(float f) {
    uint32_t x;
    std::memcpy(&x, &f, 4);
    const uint32_t s = x >> 16 & 0x8000u;
    const int e = int(x >> 23 & 255) - 112;
    if (e <= 0) return uint16_t(s);
    if (e >= 31) return uint16_t(s | 0x7bffu);
    return uint16_t(s | uint32_t(e) << 10 | (x >> 13 & 1023u));
}
static float unhalf(uint16_t h) {
    const int e = h >> 10 & 31;
    const float m = float(h & 1023) / 1024.f;
    const float v = e == 0 ? std::ldexp(m, -14) : e == 31 ? 65504.f : std::ldexp(1.f + m, e - 15);
    return h & 0x8000 ? -v : v;
}

// ---- The scene, in output pixels of a 1280x720 picture: a background that slides, and a disc in front that goes its own way ----
struct Smp { float c[3]; float depth; float mx, my; };
static constexpr float kBg[2] = {1.37f, -0.61f}, kFg[2] = {-2.2f, 1.1f};
static Smp scene(float x, float y, float t) {
    const float fx = x - (640.f + kFg[0] * t), fy = y - (360.f + kFg[1] * t);
    Smp s;
    if (fx * fx + fy * fy < 170.f * 170.f) {
        const bool k = (int(std::floor(fx / 14.f)) + int(std::floor(fy / 14.f))) & 1;
        s.c[0] = k ? 0.85f : 0.12f; s.c[1] = k ? 0.35f : 0.10f; s.c[2] = 0.15f;
        s.depth = 0.3f; s.mx = -kFg[0]; s.my = -kFg[1];
    } else {
        const float bx = x - kBg[0] * t, by = y - kBg[1] * t;
        const float g = 0.5f + 0.25f * std::sin(bx * 0.31f) * std::sin(by * 0.27f) + 0.2f * std::sin((bx + by) * 0.045f);
        const float l = std::fabs(std::fmod(std::fabs(bx * 0.8f + by * 0.6f), 37.f) - 18.f) < 1.6f ? 0.55f : 0.f;
        s.c[0] = g * 0.5f + l * 0.4f; s.c[1] = g * 0.8f; s.c[2] = 0.2f + 0.5f * g;
        s.depth = 0.9f; s.mx = -kBg[0]; s.my = -kBg[1];
    }
    return s;
}
using Pic = std::vector<float>;  // rgb
static Pic truth(uint32_t w, uint32_t h, float t) {
    Pic p(size_t(w) * h * 3);
    const float sx = 1280.f / float(w), sy = 720.f / float(h);
#pragma omp parallel for
    for (int y = 0; y < int(h); y++) for (uint32_t x = 0; x < w; x++) {
        float a[3] = {};
        for (int j = 0; j < 4; j++) for (int i = 0; i < 4; i++) {
            const Smp s = scene((float(x) + (float(i) + .5f) / 4.f) * sx, (float(y) + (float(j) + .5f) / 4.f) * sy, t);
            for (int c = 0; c < 3; c++) a[c] += s.c[c] / 16.f;
        }
        for (int c = 0; c < 3; c++) p[(size_t(y) * w + x) * 3 + size_t(c)] = a[c];
    }
    return p;
}
static double psnr(const Pic& a, const Pic& b) {
    double e = 0;
    for (size_t i = 0; i < a.size(); i++) { const double d = std::clamp(a[i], 0.f, 1.f) - std::clamp(b[i], 0.f, 1.f); e += d * d; }
    return e == 0 ? 99. : 10. * std::log10(double(a.size()) / e);
}
// The same without the outermost `m` pixels: AMD's prepass looks at depths one pixel beyond the picture, where a driver gives 0,
// which is "nearest" one way round and "farthest" the other.
static Pic inside(const Pic& a, uint32_t w, uint32_t h, uint32_t m) {
    Pic r;
    for (uint32_t y = m; y < h - m; y++) r.insert(r.end(), a.begin() + (size_t(y) * w + m) * 3, a.begin() + (size_t(y) * w + w - m) * 3);
    return r;
}
static float halton(int i, int b) { float f = 1, r = 0; while (i > 0) { f /= float(b); r += f * float(i % b); i /= b; } return r; }

struct Opt {
    uint32_t ow = 1280, oh = 720, rw = 640, rh = 360;
    int frames = 12;
    bool reversed = false, tell_reversed = false, derivs = true, npu = false, storage = true, auto_exp = false, exposure_tex = false;
    float jitter_sign = 1, gain = 1, pre_exposure = 1;
    int late_ms = 0, drop_frame = -1;
    int cut_frame = -1;       // the game says "reset" in this frame
    float step_exposure = 1;  // from frame 6 on the game draws this many times brighter and says so in its pre-exposure
    uint32_t pad = 0;  // inputs larger than what is rendered
    bool still = false;       // nothing moves
    uint16_t bad_half = 0;    // in frame 4, some pixels have this in one channel: a half, 0x7c00 = infinite, 0x7e00 = not a number
    int bad_channel = 0;
    int bad_exposure = -1;    // in frame 4 the exposure texture holds this half (>= 0)
};
static constexpr uint32_t kBadAt[][2] = {{100, 60}, {320, 180}, {321, 180}, {500, 300}};
struct Res { Pic last, before; double ms = 0; uint32_t npu_frames = 0; std::string npu_state; bool made = false; Pic low; };

static Res run(const Opt& o) {
    Res r;
    Fsr4lDevice d = fd;
    d.compute_derivatives = o.derivs && fd.compute_derivatives;
    void* ctx = fsr4l_create(&d, o.ow, o.oh, o.tell_reversed, o.npu ? "/nowhere" : "");
    if (!fsr4l_ready(ctx)) { std::printf("not ready: %s\n", fsr4l_reason(ctx)); fsr4l_destroy(ctx); return r; }
    r.made = true;
    const uint32_t iw = o.rw + o.pad, ih = o.rh + o.pad;
    Img col = make_img(iw, ih, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT);
    Img dep = make_img(iw, ih, VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT);
    Img mot = make_img(iw, ih, VK_FORMAT_R16G16_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT);
    Img exp = make_img(1, 1, VK_FORMAT_R16_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT);
    Img out = make_img(o.ow, o.oh, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT | (o.storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0));
    Buf up = make_buf(size_t(iw) * ih * 16 + 64), down = make_buf(size_t(o.ow) * o.oh * 8);
    const VkDeviceSize o_dep = size_t(iw) * ih * 8, o_mot = o_dep + size_t(iw) * ih * 4, o_exp = o_mot + size_t(iw) * ih * 4;
    const float sx = 1280.f / float(o.rw), sy = 720.f / float(o.rh);
    const int total = o.npu ? o.frames + 2 : o.frames;
    for (int n = 0; n < total; n++) {
        const float jx = (halton(n % 32 + 1, 2) - .5f), jy = (halton(n % 32 + 1, 3) - .5f);
        auto* c16 = static_cast<uint16_t*>(up.p);
        auto* df = reinterpret_cast<float*>(static_cast<char*>(up.p) + o_dep);
        auto* m16 = reinterpret_cast<uint16_t*>(static_cast<char*>(up.p) + o_mot);
        reinterpret_cast<uint16_t*>(static_cast<char*>(up.p) + o_exp)[0] =
            o.bad_exposure >= 0 && n == 4 ? uint16_t(o.bad_exposure) : half(1.f / o.gain);
        const float step = n >= 6 ? o.step_exposure : 1.f;
        r.low.assign(size_t(o.rw) * o.rh * 3, 0.f);
#pragma omp parallel for
        for (int y = 0; y < int(ih); y++) for (uint32_t x = 0; x < iw; x++) {
            const size_t i = size_t(y) * iw + x;
            if (x >= o.rw || y >= int(o.rh)) {  // rubbish beyond the rendered part
                c16[i * 4] = half(30.f); c16[i * 4 + 1] = 0; c16[i * 4 + 2] = half(30.f); c16[i * 4 + 3] = 0;
                df[i] = 0.5f; m16[i * 2] = half(40.f); m16[i * 2 + 1] = half(-40.f);
                continue;
            }
            const Smp s = scene((float(x) + .5f - jx) * sx, (float(y) + .5f - jy) * sy, o.still ? 0.f : float(n));
            for (int c = 0; c < 3; c++) { c16[i * 4 + size_t(c)] = half(s.c[c] * o.gain * step); r.low[(size_t(y) * o.rw + x) * 3 + size_t(c)] = s.c[c]; }
            c16[i * 4 + 3] = half(1.f);
            df[i] = o.reversed ? 1.f - s.depth : s.depth;
            m16[i * 2] = o.still ? uint16_t(0) : half(s.mx / sx); m16[i * 2 + 1] = o.still ? uint16_t(0) : half(s.my / sy);
        }
        if (o.bad_half && n == 4) {
            for (const auto& b : kBadAt) c16[(size_t(b[1]) * iw + b[0]) * 4 + size_t(o.bad_channel)] = o.bad_half;
        }
        VkCommandBuffer cb;
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        VK(vkAllocateCommandBuffers(dev, &ai, &cb));
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        VK(vkBeginCommandBuffer(cb, &bi));
        const struct { Img& i; VkDeviceSize o; } ups[] = {{col, 0}, {dep, o_dep}, {mot, o_mot}, {exp, o_exp}};
        for (auto& u : ups) {
            bar(cb, u.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkBufferImageCopy c{};
            c.bufferOffset = u.o;
            c.imageSubresource = {VkImageAspectFlags(u.i.f == VK_FORMAT_D32_SFLOAT ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT), 0, 0, 1};
            c.imageExtent = {u.i.w, u.i.h, 1};
            vkCmdCopyBufferToImage(cb, up.b, u.i.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
            bar(cb, u.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
        if (n == 0) bar(cb, out, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        Fsr4lFrame f{};
        const VkImageLayout ro = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        f.color = {col.i, col.v, col.f, ro};
        f.depth = {dep.i, dep.v, dep.f, ro};
        f.motion = {mot.i, mot.v, mot.f, ro};
        f.output = {out.i, out.v, out.f, VK_IMAGE_LAYOUT_GENERAL};
        if (o.exposure_tex) f.exposure = {exp.i, exp.v, exp.f, ro};
        f.output_storage = o.storage;
        f.render_w = o.rw; f.render_h = o.rh; f.out_w = o.ow; f.out_h = o.oh;
        f.jitter_x = jx * o.jitter_sign; f.jitter_y = jy * o.jitter_sign;
        f.mv_scale_x = f.mv_scale_y = 1;
        f.pre_exposure = o.pre_exposure * step;
        f.reset = n == 0 || n == o.cut_frame; f.auto_exposure = o.auto_exp; f.npu = o.npu;
        Fsr4lResult res{};
        const auto t0 = std::chrono::steady_clock::now();
        if (!fsr4l_record(ctx, cb, &f, &res)) { std::printf("not recorded: %s\n", res.reason); r.made = false; return r; }
        r.npu_frames += res.npu;
        VkBufferImageCopy c{};
        c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        c.imageExtent = {o.ow, o.oh, 1};
        bar(cb, out, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
        vkCmdCopyImageToBuffer(cb, out.i, VK_IMAGE_LAYOUT_GENERAL, down.b, 1, &c);
        VK(vkEndCommandBuffer(cb));
        if (n != o.drop_frame) {
            if (o.late_ms && n > 3) usleep(useconds_t(o.late_ms) * 1000);
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            si.commandBufferCount = 1; si.pCommandBuffers = &cb;
            VK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
            VK(vkQueueWaitIdle(queue));
        }
        vkFreeCommandBuffers(dev, pool, 1, &cb);
        r.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        r.before = std::move(r.last);
        r.last.assign(size_t(o.ow) * o.oh * 3, 0.f);
        auto* q = static_cast<const uint16_t*>(down.p);
        for (size_t i = 0; i < size_t(o.ow) * o.oh; i++) for (size_t k = 0; k < 3; k++) r.last[i * 3 + k] = unhalf(q[i * 4 + k]) / (o.gain * step);
        if (o.npu && n == 0) {  // the rest with the network on the NPU
            for (int k = 0; k < 2000 && !std::strcmp(fsr4l_npu_state(ctx), "compiling"); k++) usleep(1000);
        }
    }
    r.npu_state = fsr4l_npu_state(ctx);
    fsr4l_destroy(ctx);
    for (Img* i : {&col, &dep, &mot, &exp, &out}) free_img(*i);
    free_buf(up);
    free_buf(down);
    return r;
}
static Pic bilinear(const Pic& s, uint32_t sw, uint32_t sh, uint32_t w, uint32_t h) {
    Pic p(size_t(w) * h * 3);
    for (uint32_t y = 0; y < h; y++) for (uint32_t x = 0; x < w; x++) {
        const float u = std::clamp((float(x) + .5f) * float(sw) / float(w) - .5f, 0.f, float(sw - 1)), v = std::clamp((float(y) + .5f) * float(sh) / float(h) - .5f, 0.f, float(sh - 1));
        const uint32_t x0 = uint32_t(u), y0 = uint32_t(v), x1 = std::min(x0 + 1, sw - 1), y1 = std::min(y0 + 1, sh - 1);
        const float a = u - float(x0), b = v - float(y0);
        for (size_t c = 0; c < 3; c++) {
            auto g = [&](uint32_t i, uint32_t j) { return s[(size_t(j) * sw + i) * 3 + c]; };
            p[(size_t(y) * w + x) * 3 + c] = (g(x0, y0) * (1 - a) + g(x1, y0) * a) * (1 - b) + (g(x0, y1) * (1 - a) + g(x1, y1) * a) * b;
        }
    }
    return p;
}
static char g_line[256];
#define F(...) (std::snprintf(g_line, sizeof g_line, __VA_ARGS__), std::string(g_line))

int main(int argc, char** argv) {
    // quick: one size; bad: that size and the unusable values; npu: that size and the network on the NPU.
    const bool quick = argc > 1, only_npu = quick && !std::strcmp(argv[1], "npu");
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ic{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ic.pApplicationInfo = &app;
    const char* layer = "VK_LAYER_KHRONOS_validation";
    uint32_t nl = 0;
    vkEnumerateInstanceLayerProperties(&nl, nullptr);
    std::vector<VkLayerProperties> ls(nl);
    vkEnumerateInstanceLayerProperties(&nl, ls.data());
    const bool val = std::any_of(ls.begin(), ls.end(), [&](auto& l) { return !std::strcmp(l.layerName, layer); });
    if (val) { ic.enabledLayerCount = 1; ic.ppEnabledLayerNames = &layer; }
    VK(vkCreateInstance(&ic, nullptr, &inst));
    uint32_t n = 1;
    vkEnumeratePhysicalDevices(inst, &n, &phys);
    if (!n) { std::printf("no Vulkan device\n"); return 2; }
    VkPhysicalDeviceProperties pp;
    vkGetPhysicalDeviceProperties(phys, &pp);
    uint32_t ne = 0;
    vkEnumerateDeviceExtensionProperties(phys, nullptr, &ne, nullptr);
    std::vector<VkExtensionProperties> es(ne);
    vkEnumerateDeviceExtensionProperties(phys, nullptr, &ne, es.data());
    const char* dext = "VK_KHR_compute_shader_derivatives";
    const bool has_d = std::any_of(es.begin(), es.end(), [&](auto& e) { return !std::strcmp(e.extensionName, dext); });
    std::printf("%s, validation layer %s, %s %s\n", pp.deviceName, val ? "on" : "not installed", dext, has_d ? "offered" : "not offered");
    VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR cd{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR};
    cd.computeDerivativeGroupLinear = VK_TRUE;
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    f13.shaderIntegerDotProduct = VK_TRUE;
    f13.pNext = has_d ? &cd : nullptr;
    VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    f12.shaderFloat16 = VK_TRUE;
    f12.pNext = &f13;
    VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f12, {}};
    f2.features.shaderStorageImageWriteWithoutFormat = f2.features.shaderStorageImageReadWithoutFormat = f2.features.shaderInt16 = VK_TRUE;
    float pr = 1;
    VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 1, &pr};
    VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f2};
    di.queueCreateInfoCount = 1; di.pQueueCreateInfos = &qi; di.enabledExtensionCount = has_d; di.ppEnabledExtensionNames = &dext;
    VK(vkCreateDevice(phys, &di, nullptr, &dev));
    vkGetDeviceQueue(dev, 0, 0, &queue);
    VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    VK(vkCreateCommandPool(dev, &pi, nullptr, &pool));
    fsr4l_set_log([](int prio, const char* tag, const char* m) { std::printf("      [%d %s] %s\n", prio, tag, m); });
    fd = {vkGetInstanceProcAddr, inst, phys, dev, VK_NULL_HANDLE, 1, 1, has_d, 0};

    // The sizes: each must beat a plain stretch of the picture by far, and the patched ones must be as good as AMD's own 1080p.
    struct S { uint32_t ow, oh, rw, rh; } sizes[] = {{1280, 720, 640, 360}, {1920, 1080, 960, 540}, {1600, 720, 800, 360}, {1366, 768, 854, 480}, {2400, 1080, 1200, 540}};
    Res base;
    for (const S& s : sizes) {
        if (quick && s.ow != 1280) continue;
        Opt o;
        o.ow = s.ow; o.oh = s.oh; o.rw = s.rw; o.rh = s.rh;
        Res r = run(o);
        if (!r.made) { check(false, F("%ux%u", s.ow, s.oh)); continue; }
        const Pic t = truth(s.ow, s.oh, float(o.frames - 1));
        const double a = psnr(r.last, t), b = psnr(bilinear(r.low, s.rw, s.rh, s.ow, s.oh), t);
        check(a > b + 3.0, F("%ux%u -> %ux%u: %.2f dB, stretched %.2f dB (%.0f ms)", s.rw, s.rh, s.ow, s.oh, a, b, r.ms));
        if (s.ow == 1280) base = std::move(r);
    }
    const Pic t720 = truth(1280, 720, 11.f);
    const double good = psnr(base.last, t720);
    auto with = [&](const char* name, auto&& set) {
        Opt o;
        set(o);
        Res r = run(o);
        const double p = r.made ? psnr(r.last, t720) : 0.;
        std::printf("      %s: %.2f dB, %.2f dB from the plain run\n", name, p, r.made ? psnr(r.last, base.last) : 0.);
        return r;
    };
    auto q = [&](const Res& r) { return r.made ? psnr(r.last, t720) : 0.; };
    if (!only_npu) {
    check(q(with("jitter of the other sign", [](Opt& o) { o.jitter_sign = -1; })) < good - 1.0, "the jitter's sign is the shift of the picture");
    Res rv = with("reversed depth", [](Opt& o) { o.reversed = o.tell_reversed = true; });
    // What differs at the edge reaches inwards by what the network sees around a pixel, and no further: 192 pixels from
    // the edge the pictures are the same. A real fault (the next check) is worst in the middle.
    auto in = [](const Pic& a) { return inside(a, 1280, 720, 192); };
    // How far from the edge of the picture a difference reaches.
    auto reach = [&](const char* name, const Res& r) {
        std::printf("      %s, without an edge of", name);
        for (uint32_t e : {0u, 48u, 96u, 144u, 192u, 240u, 288u})
            std::printf(" %u: %.1f%s", e, r.made ? psnr(inside(r.last, 1280, 720, e), inside(base.last, 1280, 720, e)) : 0., e == 288 ? " dB\n" : ",");
    };
    reach("reversed, said so", rv);
    const double rvi = rv.made ? psnr(in(rv.last), in(base.last)) : 0.;
    check(rvi > 90., F("reversed depth, said so: the same picture but for the edge (%.2f dB)", rvi));
    Res rw = with("reversed depth, not said", [](Opt& o) { o.reversed = true; });
    reach("reversed, not said", rw);
    const double rwi = rw.made ? psnr(in(rw.last), in(base.last)) : 99.;
    check(rwi < 60. && q(rw) < q(rv), F("reversed depth, not said: another, worse picture (%.2f dB)", rwi));
    Res nd = with("without compute shader derivatives", [](Opt& o) { o.derivs = false; });
    check(nd.made && psnr(nd.last, base.last) > 60., "without VK_KHR_compute_shader_derivatives: the same picture");
    Res pad = with("inputs larger than what is rendered", [](Opt& o) { o.pad = 72; });
    reach("larger inputs", pad);
    const double inner = pad.made ? psnr(in(pad.last), in(base.last)) : 0.;
    check(inner > 90. && psnr(pad.last, base.last) > 45., F("what lies beyond the rendered part changes nothing but the edge (%.2f dB)", inner));
    Res ns = with("no storage view of the output", [](Opt& o) { o.storage = false; });
    check(ns.made && psnr(ns.last, base.last) > 60., "through a picture of its own: the same");
    Res ex = with("eight times as bright, exposure 1/8 in a texture", [](Opt& o) { o.gain = 8; o.exposure_tex = true; });
    check(ex.made && psnr(ex.last, base.last) > 38., "the game's exposure brings a bright picture back to the same");
    Res pe = with("eight times as bright, pre-exposure 8", [](Opt& o) { o.gain = 8; o.pre_exposure = 8; });
    std::printf("      (pre-exposure alone: %.2f dB from the plain run)\n", psnr(pe.last, base.last));
    Res au = with("automatic exposure", [](Opt& o) { o.auto_exp = true; });
    check(q(au) > good - 2.0, "automatic exposure");

    // A pixel that is infinite, not a number or as bright as the format goes, for one frame: what the game draws may have them. The
    // software driver has infinite halves, whose history soon becomes not a number and then 0. A GPU that makes them 65504 (Adreno)
    // has them for good, and they spread (RoboCop: the bloom of a few such red pixels covered the screen). So an infinite one must
    // not even be in the picture of its own frame.
    for (const bool still : {true, false}) {
        Opt c;
        c.still = still;
        const Res clean = run(c);
        for (const uint16_t bad : {uint16_t(0x7bff), uint16_t(0x7c00), uint16_t(0xfc00), uint16_t(0x7e00)}) {
            for (int ch = 0; ch < 3; ch += 2) {
                Opt o = c;
                o.bad_half = bad;
                o.bad_channel = ch;
                const Res b = run(o);
                o.frames = 5;
                const Res at_once = run(o);
                float most = 0, first = 0;
                size_t off = 0;
                for (size_t i = 0; i < b.last.size(); i++) {
                    most = std::max(most, std::fabs(b.last[i]));
                    first = std::max(first, std::fabs(at_once.last[i]));
                    off += std::fabs(b.last[i] - clean.last[i]) > .25f;
                }
                // What is only very bright is shown so, and may shine on for some frames.
                const bool bright = bad == 0x7bff;
                check(b.made && at_once.made && (bright || first < 40.f) && most < (bright ? 40.f : 3.f) && off < 200,
                      F("%s, channel %d = 0x%04x for one frame: the brightest is %.4g in it and %.4g 7 frames later, %zu values differ",
                        still ? "still" : "moving", ch, bad, first, most, off));
            }
        }
    }
    // The game's exposure may be unusable for a frame too: an engine that makes its targets anew hands over one it has not
    // written yet, or one measured from a picture that was not there. The frames after it must be the picture again.
    for (const int bad : {0x0000, 0x0001, 0x7bff, 0x7c00, 0x7e00, 0xfc00, 0xbc00}) {
        Opt c;
        c.gain = 8;
        c.exposure_tex = true;
        const Res clean = run(c);
        Opt o = c;
        o.bad_exposure = bad;
        const Res b = run(o);
        float most = 0, least = 1e9f;
        for (const float v : b.last) { most = std::max(most, std::isfinite(v) ? std::fabs(v) : 1e9f); least = std::min(least, v); }
        const double d = b.made ? psnr(b.last, clean.last) : 0.;
        check(b.made && most < 3.f && d > 30., F("exposure 0x%04x for one frame: %.2f dB from the clean run 7 frames later, %.4g to %.4g",
                                                 unsigned(bad), d, least, most));
    }
    }
    if (argc > 1 && !std::strcmp(argv[1], "bad")) return g_bad != 0;

    // The network on the NPU: its picture comes one frame later and is moved to the frame it is shown in.
    auto npu = [&](const char* name, auto&& set) { return with(name, [&](Opt& o) { o.npu = true; set(o); }); };
    auto in = [](const Pic& p) { return inside(p, 1280, 720, 192); };
    auto gpu = [](int frames) { Opt o; o.frames = frames; return run(o); };
    const Res g13 = gpu(13), g14 = gpu(14);
    const Pic t13 = truth(1280, 720, 13.f);
    const double at_once = psnr(g14.last, t13), stood = psnr(g13.last, t13);
    std::printf("      frame 13: %.2f dB with the GPU, %.2f dB for frame 12's picture shown in its place\n", at_once, stood);
    Res a = npu("network on the NPU", [](Opt&) {});
    check(a.npu_state == "ready" && a.npu_frames == 13, F("13 of 14 frames with the NPU (%u, %s)", a.npu_frames, a.npu_state.c_str()));
    auto v = [&](const Res& r) { return r.made ? psnr(r.last, t13) : 0.; };
    check(v(a) > at_once - 1.5 && v(a) > stood + 5., F("it stands where the current frame has things: %.2f dB", v(a)));
    check(a.made && psnr(a.last, g14.last) > psnr(a.last, g13.last) + 5., F("the GPU's picture of this frame is nearer (%.2f dB) than that of the last (%.2f dB)",
                                                                           psnr(a.last, g14.last), psnr(a.last, g13.last)));
    // Nothing moves: moving the picture must change nothing. Without that pass this is 50.62 dB too (the NPU's run starts with frames
    // the GPU's has not); with a test of the depth alone, which the jitter fools at outlines, it was 48.86 dB, and they flickered.
    Res st = npu("a still picture", [](Opt& o) { o.still = true; });
    Res gs;
    { Opt o; o.frames = 13; o.still = true; gs = run(o); }
    check(st.made && psnr(st.last, gs.last) > 50., F("standing still, the picture is not touched: %.2f dB", st.made ? psnr(st.last, gs.last) : 0.));
    Res re = npu("NPU, reversed depth", [](Opt& o) { o.reversed = o.tell_reversed = true; });
    check(re.made && psnr(in(re.last), in(a.last)) > 60., F("reversed depth: the same but for the edge (%.2f dB)", re.made ? psnr(in(re.last), in(a.last)) : 0.));
    Res wr = npu("NPU, reversed depth, not said", [](Opt& o) { o.reversed = true; });
    check(wr.made && v(wr) < v(a) - .2, F("not said: worse (%.2f dB)", v(wr)));
    Res no = npu("NPU, no storage view of the output", [](Opt& o) { o.storage = false; });
    check(no.made && psnr(no.last, a.last) > 60., "through a picture of its own: the same");
    Res pn = npu("NPU, inputs larger than what is rendered", [](Opt& o) { o.pad = 72; });
    check(pn.made && psnr(in(pn.last), in(a.last)) > 60., F("larger inputs: the same but for the edge (%.2f dB)", pn.made ? psnr(in(pn.last), in(a.last)) : 0.));
    // A cut in the last frame: the picture before it is not shown again.
    Res cu = npu("a cut", [](Opt& o) { o.cut_frame = 13; });
    const double str = cu.made ? psnr(cu.last, bilinear(cu.low, 640, 360, 1280, 720)) : 0.;
    check(cu.made && str > 20. && v(cu) > stood, F("in a cut's own frame the current colour is stretched: %.2f dB, %.2f dB from a stretch without the jitter", v(cu), str));
    // The brightness of the late picture follows this frame's pre-exposure.
    Res ps = npu("pre-exposure 4 from the last frame on", [](Opt& o) { o.frames = 5; o.step_exposure = 4; });
    Res p1 = npu("the same without", [](Opt& o) { o.frames = 5; });
    check(ps.made && p1.made && psnr(ps.last, p1.last) > 30., F("a step of the pre-exposure: %.2f dB from the run without", ps.made && p1.made ? psnr(ps.last, p1.last) : 0.));
    g_fake_npu_refuse_signed = 1;
    Res u = npu("an NPU that takes only unsigned bytes", [](Opt&) {});
    check(u.npu_state == "ready" && psnr(u.last, a.last) > 40., F("the unsigned network: %.2f dB", psnr(u.last, a.last)));
    g_fake_npu_refuse_signed = 0;
    Res la = npu("frames that reach the GPU 400 ms late", [](Opt& o) { o.late_ms = 400; o.frames = 6; });
    check(la.made && la.npu_state == "ready", "late frames: no wait for ever");
    const auto t0 = std::chrono::steady_clock::now();
    Res dr = npu("a frame that never reaches the GPU", [](Opt& o) { o.drop_frame = 5; });
    check(dr.made && dr.npu_state == "ready", F("a dropped frame: the next ones go on (%.1f s in all)", std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count()));
    g_fake_npu_fail = 1;
    Res fa = npu("an NPU whose runs fail", [](Opt&) {});
    check(fa.made && fa.npu_state == "three runs failed" && q(fa) > 15., F("it goes back to the GPU (%s)", fa.npu_state.c_str()));
    g_fake_npu_fail = 0;

    std::printf("%d checks, %d failed\n", g_checks, g_bad);
    return g_bad != 0;
}
