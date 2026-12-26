// The Metal runtime's resolves outside the pass that drew (metal_runtime_format_rules.hpp) on a Vulkan driver of this PC:
//   resolve_exec <vertex.spv> <fragment.spv>
// Every sample of a pixel gets a value of its own (a draw for each, with a sample mask). Then make_resolve_pass resolves them:
// colours through an sRGB view of a UNORM image, depth with and without the stencil. And a picture of another format goes into
// an image as the screen's is. For run_resolve_exec_test.py.
#include "graphics/metal/metal_runtime_format_rules.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using namespace machlator::gfx::metal::format_rules;

namespace {

constexpr uint32_t kSize = 4;
constexpr VkImageLayout kGeneral = VK_IMAGE_LAYOUT_GENERAL;
VkDevice dev;
VkPhysicalDeviceMemoryProperties mp;
VkCommandBuffer cmd;
VkQueue queue;
VkBuffer back;
uint8_t* mapped;
VkPipelineLayout layout;
VkShaderModule shaders[2];
int failed = 0;

#define CHECK(x) do { const VkResult r_ = (x); if (r_ != VK_SUCCESS) { std::fprintf(stderr, "%s = %d\n", #x, r_); std::exit(1); } } while (0)

VkDeviceMemory memory(const VkMemoryRequirements& mr, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
        if (!(mr.memoryTypeBits >> i & 1) || (mp.memoryTypes[i].propertyFlags & want) != want) continue;
        const VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, i};
        VkDeviceMemory m;
        CHECK(vkAllocateMemory(dev, &ai, nullptr, &m));
        return m;
    }
    std::exit(3);
}

VkImageAspectFlags aspects(VkFormat f) {
    if (depth_part(f) == VK_FORMAT_UNDEFINED) return VK_IMAGE_ASPECT_COLOR_BIT;
    VkImageAspectFlags a = VK_IMAGE_ASPECT_DEPTH_BIT;
    if (has_stencil(f)) a |= VK_IMAGE_ASPECT_STENCIL_BIT;
    return a;
}

struct Image {
    VkImage image;
    VkImageView view;
    VkFormat view_format;
};
void barrier(VkImage image, VkImageAspectFlags aspect, VkImageLayout from) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = from;
    b.newLayout = kGeneral;
    b.image = image;
    b.subresourceRange = {aspect, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
}
Image image(VkFormat fmt, VkFormat view_format, VkSampleCountFlagBits samples) {
    const bool depth = depth_part(fmt) != VK_FORMAT_UNDEFINED;
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    if (view_format != fmt) ii.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = fmt;
    ii.extent = {kSize, kSize, 1};
    ii.mipLevels = ii.arrayLayers = 1;
    ii.samples = samples;
    ii.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
               (depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    Image i{VK_NULL_HANDLE, VK_NULL_HANDLE, view_format};
    CHECK(vkCreateImage(dev, &ii, nullptr, &i.image));
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(dev, i.image, &mr);
    CHECK(vkBindImageMemory(dev, i.image, memory(mr, 0), 0));
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = i.image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = view_format;
    vi.subresourceRange = {aspects(fmt), 0, 1, 0, 1};
    CHECK(vkCreateImageView(dev, &vi, nullptr, &i.view));
    barrier(i.image, aspects(fmt), VK_IMAGE_LAYOUT_UNDEFINED);
    return i;
}

void begin() {
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    CHECK(vkBeginCommandBuffer(cmd, &bi));
}
void run() {
    CHECK(vkEndCommandBuffer(cmd));
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    CHECK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
    CHECK(vkQueueWaitIdle(queue));
    begin();
}
void wait() {
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
}
// The bytes of one aspect; the last pixel is looked at, all are checked to be the same.
std::vector<uint8_t> read(const Image& i, VkImageAspectFlags aspect, uint32_t texel) {
    wait();
    const VkBufferImageCopy c{0, 0, 0, {aspect, 0, 0, 1}, {0, 0, 0}, {kSize, kSize, 1}};
    vkCmdCopyImageToBuffer(cmd, i.image, kGeneral, back, 1, &c);
    run();
    for (uint32_t p = 1; p < kSize * kSize; ++p) {
        if (std::memcmp(mapped, mapped + p * texel, texel) != 0) {
            std::printf("pixel %u differs from the first: FAILED\n", p);
            ++failed;
            break;
        }
    }
    return {mapped, mapped + texel};
}

struct Push {
    float color[4];
    float depth;
};
// One sample of every pixel gets `value`. in_pass: a resolve by the pass that draws.
void draw_sample(const Image* color, const Image* depth, uint32_t sample, const Push& value, const Image* in_pass) {
    const VkPipelineShaderStageCreateInfo st[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, shaders[0], "main", nullptr},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, shaders[1], "main", nullptr}};
    const VkPipelineVertexInputStateCreateInfo vin{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    const VkViewport vp{0, 0, kSize, kSize, 0, 1};
    const VkRect2D area{{0, 0}, {kSize, kSize}};
    const VkPipelineViewportStateCreateInfo vps{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0, 1, &vp, 1, &area};
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.lineWidth = 1;
    const VkSampleMask mask = 1u << sample;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_4_BIT;
    ms.pSampleMask = &mask;
    VkPipelineDepthStencilStateCreateInfo dss{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    dss.depthTestEnable = dss.depthWriteEnable = depth != nullptr;
    dss.depthCompareOp = VK_COMPARE_OP_ALWAYS;
    dss.stencilTestEnable = depth != nullptr;
    dss.front = {VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE, VK_COMPARE_OP_ALWAYS, 0xFF, 0xFF, 5};
    dss.back = dss.front;
    VkPipelineColorBlendAttachmentState cb{};
    cb.colorWriteMask = 15;
    VkPipelineColorBlendStateCreateInfo cbs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cbs.attachmentCount = color ? 1 : 0;
    cbs.pAttachments = &cb;
    VkPipelineRenderingCreateInfo pr{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    pr.colorAttachmentCount = color ? 1 : 0;
    pr.pColorAttachmentFormats = color ? &color->view_format : nullptr;
    pr.depthAttachmentFormat = pr.stencilAttachmentFormat = depth ? depth->view_format : VK_FORMAT_UNDEFINED;
    VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &pr};
    gp.stageCount = 2;
    gp.pStages = st;
    gp.pVertexInputState = &vin;
    gp.pInputAssemblyState = &ia;
    gp.pViewportState = &vps;
    gp.pRasterizationState = &rs;
    gp.pMultisampleState = &ms;
    gp.pDepthStencilState = &dss;
    gp.pColorBlendState = &cbs;
    gp.layout = layout;
    VkPipeline p;
    CHECK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gp, nullptr, &p));
    VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}, da{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    ca.imageLayout = da.imageLayout = ca.resolveImageLayout = kGeneral;
    ca.loadOp = da.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    ca.storeOp = da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    if (color) ca.imageView = color->view;
    if (depth) da.imageView = depth->view;
    if (in_pass) {
        ca.resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
        ca.resolveImageView = in_pass->view;
    }
    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = area;
    ri.layerCount = 1;
    ri.colorAttachmentCount = color ? 1 : 0;
    ri.pColorAttachments = &ca;
    ri.pDepthAttachment = ri.pStencilAttachment = depth ? &da : nullptr;
    wait();
    vkCmdBeginRendering(cmd, &ri);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_ALL, 0, sizeof(value), &value);
    vkCmdDraw(cmd, 3, 1, 0, 0);
    vkCmdEndRendering(cmd);
    run();
    vkDestroyPipeline(dev, p, nullptr);
}

void resolve_by_pass(const Image& src, const Image& dst, const DepthModes& modes) {
    ResolvePass want;
    want.src = src.view_format;
    want.dst = dst.view_format;
    want.modes = modes;
    VkRenderPass rp;
    CHECK(make_resolve_pass(vkCreateRenderPass2, dev, want, &rp));
    const VkImageView views[2] = {src.view, dst.view};
    const VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, nullptr, 0, rp, 2, views, kSize, kSize, 1};
    VkFramebuffer fb;
    CHECK(vkCreateFramebuffer(dev, &fi, nullptr, &fb));
    const VkRenderPassBeginInfo bi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, nullptr, rp, fb, {{0, 0}, {kSize, kSize}}, 0, nullptr};
    vkCmdBeginRenderPass(cmd, &bi, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdEndRenderPass(cmd);
    run();
    vkDestroyFramebuffer(dev, fb, nullptr);
    vkDestroyRenderPass(dev, rp, nullptr);
}
void resolve_by_command(const Image& src, const Image& dst) {
    const VkImageResolve ir{{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {kSize, kSize, 1}};
    wait();
    vkCmdResolveImage(cmd, src.image, kGeneral, dst.image, kGeneral, 1, &ir);
}

void check(bool ok, const char* what, const char* got) {
    std::printf("%s: %s%s\n", what, got, ok ? "" : ": FAILED");
    failed += !ok;
}
bool near(int a, int b) { return std::abs(a - b) <= 1; }

// Two samples white, two black, through an sRGB view of a UNORM image: the mean of the colours is 188 of 255, that of the
// encoded values 128.
void srgb_view() {
    constexpr VkFormat kImage = VK_FORMAT_R8G8B8A8_UNORM, kView = VK_FORMAT_R8G8B8A8_SRGB;
    const Image ms = image(kImage, kView, VK_SAMPLE_COUNT_4_BIT);
    const Image in_pass = image(kImage, kView, VK_SAMPLE_COUNT_1_BIT), alone = image(kImage, kView, VK_SAMPLE_COUNT_1_BIT);
    const Image command = image(kImage, kImage, VK_SAMPLE_COUNT_1_BIT);
    for (uint32_t s = 0; s < 4; ++s) {
        const float v = s < 2 ? 1.0f : 0.0f;
        draw_sample(&ms, nullptr, s, {{v, v, v, v}, 0}, s == 3 ? &in_pass : nullptr);
    }
    resolve_by_pass(ms, alone, {});
    resolve_by_command(ms, command);
    const auto a = read(in_pass, VK_IMAGE_ASPECT_COLOR_BIT, 4), b = read(alone, VK_IMAGE_ASPECT_COLOR_BIT, 4),
               c = read(command, VK_IMAGE_ASPECT_COLOR_BIT, 4);
    char got[160];
    std::snprintf(got, sizeof(got), "%d by the pass that drew, %d by a pass of its own, %d by the command", a[0], b[0], c[0]);
    check(near(a[0], 188) && a == b && near(a[3], 128) && near(c[0], 128), "sRGB view of a UNORM image", got);
}

// BGRA8 samples into an image as the screen's is.
void screen() {
    constexpr VkFormat kLayer = VK_FORMAT_B8G8R8A8_UNORM, kScreen = VK_FORMAT_R8G8B8A8_UNORM;
    const Image ms = image(kLayer, kLayer, VK_SAMPLE_COUNT_4_BIT), flat = image(kLayer, kLayer, VK_SAMPLE_COUNT_1_BIT);
    const Image dst = image(kScreen, kScreen, VK_SAMPLE_COUNT_1_BIT);
    for (uint32_t s = 0; s < 4; ++s) draw_sample(&ms, nullptr, s, {{1.0f, 0.5f, 0.0f, 1.0f}, 0}, nullptr);
    resolve_by_command(ms, flat);
    wait();
    const VkImageSubresourceLayers all{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    if (screen_copy(true, kLayer, kScreen, false, true) == ScreenCopy::kConverted) {
        const VkImageBlit ib{all, {{0, 0, 0}, {kSize, kSize, 1}}, all, {{0, 0, 0}, {kSize, kSize, 1}}};
        vkCmdBlitImage(cmd, flat.image, kGeneral, dst.image, kGeneral, 1, &ib, VK_FILTER_LINEAR);
    } else {
        const VkImageCopy ic{all, {}, all, {}, {kSize, kSize, 1}};
        vkCmdCopyImage(cmd, flat.image, kGeneral, dst.image, kGeneral, 1, &ic);
    }
    const auto v = read(dst, VK_IMAGE_ASPECT_COLOR_BIT, 4);
    char got[80];
    std::snprintf(got, sizeof(got), "red %d, green %d, blue %d", v[0], v[1], v[2]);
    check(v[0] == 255 && near(v[1], 128) && v[2] == 0, "BGRA8 samples on an RGBA8 screen", got);
}

void clear_depth(const Image& i, VkFormat fmt, float value, uint32_t stencil) {
    const VkClearDepthStencilValue v{value, stencil};
    const VkImageSubresourceRange all{aspects(fmt), 0, 1, 0, 1};
    wait();
    vkCmdClearDepthStencilImage(cmd, i.image, kGeneral, &v, 1, &all);
}
void copy_depth(const Image& from, const Image& to) {
    const VkImageSubresourceLayers one{VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
    const VkImageCopy ic{one, {}, one, {}, {kSize, kSize, 1}};
    wait();
    vkCmdCopyImage(cmd, from.image, kGeneral, to.image, kGeneral, 1, &ic);
}

// Vulkan has a copy of the depth alone leave the stencil; Mesa's software driver (26.0) copies both.
bool g_copies_depth_alone = true;
void depth_copy() {
    constexpr VkFormat kBoth = VK_FORMAT_D32_SFLOAT_S8_UINT;
    const Image a = image(kBoth, kBoth, VK_SAMPLE_COUNT_1_BIT), b = image(kBoth, kBoth, VK_SAMPLE_COUNT_1_BIT);
    clear_depth(a, kBoth, 0.5f, 5);
    clear_depth(b, kBoth, 1.0f, 77);
    copy_depth(a, b);
    g_copies_depth_alone = read(b, VK_IMAGE_ASPECT_STENCIL_BIT, 1)[0] == 77;
    if (!g_copies_depth_alone) std::printf("this driver copies the stencil with the depth: whether a kept stencil stays is NOT CHECKED\n");
}

void depth(const VkPhysicalDeviceDepthStencilResolveProperties& props, const char* driver) {
    constexpr VkFormat kBoth = VK_FORMAT_D32_SFLOAT_S8_UINT;
    constexpr float kDepths[4] = {0.5f, 0.25f, 0.75f, 0.625f};
    const Image ms = image(kBoth, kBoth, VK_SAMPLE_COUNT_4_BIT);
    for (uint32_t s = 0; s < 4; ++s) draw_sample(nullptr, &ms, s, {{}, kDepths[s]}, nullptr);
    for (const VkFormat fmt : {kBoth, VK_FORMAT_D32_SFLOAT}) {
        const Image dst = image(fmt, fmt, VK_SAMPLE_COUNT_1_BIT), aside = image(fmt, fmt, VK_SAMPLE_COUNT_1_BIT);
        for (uint32_t i = 0; i < 6; ++i) {
            const uint32_t filter = i % 3;
            const bool with_stencil = i >= 3;
            clear_depth(dst, fmt, 1.0f, 77);
            wait();
            const DepthModes m = depth_modes(props, fmt, filter, with_stencil);
            if (depth_goes_aside(fmt, with_stencil)) {
                resolve_by_pass(ms, aside, m);
                if (has_stencil(fmt) && read(dst, VK_IMAGE_ASPECT_STENCIL_BIT, 1)[0] != 77) {
                    std::printf("the pass aside wrote the texture's stencil: FAILED\n");
                    ++failed;
                }
                copy_depth(aside, dst);
            } else {
                resolve_by_pass(ms, dst, m);
            }
            float d;
            std::memcpy(&d, read(dst, VK_IMAGE_ASPECT_DEPTH_BIT, 4).data(), 4);
            const float want = m.depth == VK_RESOLVE_MODE_MIN_BIT ? 0.25f : m.depth == VK_RESOLVE_MODE_MAX_BIT ? 0.75f : 0.5f;
            const int stencil = has_stencil(fmt) ? read(dst, VK_IMAGE_ASPECT_STENCIL_BIT, 1)[0] : -1;
            const int want_stencil = !has_stencil(fmt) ? -1 : with_stencil ? 5 : 77;
            char what[120], got[80];
            std::snprintf(what, sizeof(what), "%s, D32S8 -> %s, filter %u%s", driver, has_stencil(fmt) ? "D32S8" : "D32", filter,
                          with_stencil ? " and the stencil" : "");
            std::snprintf(got, sizeof(got), "depth %.3f, stencil %d", d, stencil);
            const bool unchecked = !g_copies_depth_alone && depth_goes_aside(fmt, with_stencil);
            check(d == want && (unchecked || stencil == want_stencil), what, got);
        }
    }
}

VkShaderModule module(const char* path) {
    std::FILE* f = std::fopen(path, "rb");
    if (!f) std::exit(2);
    std::vector<uint32_t> code(1 << 14);
    const size_t n = std::fread(code.data(), 1, code.size() * 4, f);
    std::fclose(f);
    const VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, n, code.data()};
    VkShaderModule m;
    CHECK(vkCreateShaderModule(dev, &ci, nullptr, &m));
    return m;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    VkInstance inst;
    CHECK(vkCreateInstance(&ici, nullptr, &inst));
    uint32_t n = 1;
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    vkEnumeratePhysicalDevices(inst, &n, &pd);
    if (!pd) return 1;
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    VkPhysicalDeviceDepthStencilResolveProperties props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_STENCIL_RESOLVE_PROPERTIES};
    VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &props, {}};
    vkGetPhysicalDeviceProperties2(pd, &p2);

    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    f13.dynamicRendering = VK_TRUE;
    const float prio = 1;
    const VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 1, &prio};
    VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f13};
    di.queueCreateInfoCount = 1;
    di.pQueueCreateInfos = &qi;
    CHECK(vkCreateDevice(pd, &di, nullptr, &dev));
    vkGetDeviceQueue(dev, 0, 0, &queue);
    const VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, 4096, VK_BUFFER_USAGE_TRANSFER_DST_BIT, {}, 0, nullptr};
    CHECK(vkCreateBuffer(dev, &bi, nullptr, &back));
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(dev, back, &mr);
    const VkDeviceMemory mem = memory(mr, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    CHECK(vkBindBufferMemory(dev, back, mem, 0));
    CHECK(vkMapMemory(dev, mem, 0, VK_WHOLE_SIZE, 0, reinterpret_cast<void**>(&mapped)));
    const VkPushConstantRange pcr{VK_SHADER_STAGE_ALL, 0, sizeof(Push)};
    const VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 0, nullptr, 1, &pcr};
    CHECK(vkCreatePipelineLayout(dev, &pli, nullptr, &layout));
    shaders[0] = module(argv[1]);
    shaders[1] = module(argv[2]);
    const VkCommandPoolCreateInfo cpi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0};
    VkCommandPool pool;
    CHECK(vkCreateCommandPool(dev, &cpi, nullptr, &pool));
    const VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    CHECK(vkAllocateCommandBuffers(dev, &cai, &cmd));
    begin();

    srgb_view();
    screen();
    std::printf("%s: depth modes 0x%x, stencil modes 0x%x, one of the two alone %u, two modes %u\n", p2.properties.deviceName,
                props.supportedDepthResolveModes, props.supportedStencilResolveModes, props.independentResolveNone, props.independentResolve);
    depth_copy();
    depth(props, "as it is");
    props.independentResolve = props.independentResolveNone = VK_FALSE;  // a driver may be like that
    depth(props, "both or none");
    std::printf(failed ? "%d FAILED\n" : "PASSED\n", failed);
    return failed ? 1 : 0;
}
