// The two rewritings behind MACHLATOR_DRAW_MERGE and MACHLATOR_VIS_MARK, for run_draw_merge_test.py:
//   patch <in.spv> <out.spv> <attribute location | none>     spirv_draw_merge.hpp; prints "ok" or why not, then the live mask
//   merge <own.spv> <merged.spv> <fragment.spv>              six draws, and the same as instances of one: the same picture?
//   marks <vertex.spv> <seen.spv> <count.spv>                boxes behind and in front of a wall: do the marks say what the
//                                                            GPU's occlusion queries say?
// The last two need a Vulkan driver (Mesa's software one will do).

#include <sys/mman.h>
#include <vulkan/vulkan.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "graphics/metal/spirv_draw_merge.hpp"

namespace {

using Words = std::vector<uint32_t>;

Words load(const char* path) {
    std::ifstream in(path, std::ios::binary);
    const std::vector<char> b((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    Words w(b.size() / 4);
    if (!w.empty()) std::memcpy(w.data(), b.data(), w.size() * 4);
    return w;
}

void need(VkResult r, const char* what) {
    if (r == VK_SUCCESS) return;
    std::fprintf(stderr, "%s = %d\n", what, r);
    std::exit(1);
}
#define NEED(x) need((x), #x)

constexpr uint32_t kSize = 64, kLayers = 8, kPush = 256, kTableAt = 232, kSlotAt = 248;
constexpr VkFormat kColour = VK_FORMAT_R32G32B32A32_SFLOAT, kDepth = VK_FORMAT_D32_SFLOAT;

struct Gpu {
    VkInstance inst{};
    VkPhysicalDevice pd{};
    VkDevice dev{};
    VkQueue queue{};
    VkCommandPool pool{};
    VkPipelineLayout layout{};
    VkPhysicalDeviceMemoryProperties mp{};

    Gpu() {
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.apiVersion = VK_API_VERSION_1_3;
        VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        ici.pApplicationInfo = &app;
        NEED(vkCreateInstance(&ici, nullptr, &inst));
        uint32_t n = 1;
        vkEnumeratePhysicalDevices(inst, &n, &pd);
        if (!pd) need(VK_ERROR_INITIALIZATION_FAILED, "a Vulkan device");
        vkGetPhysicalDeviceMemoryProperties(pd, &mp);
        const float prio = 1;
        VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        qi.queueCount = 1;
        qi.pQueuePriorities = &prio;
        VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        f13.dynamicRendering = f13.synchronization2 = VK_TRUE;
        VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &f13};
        f12.bufferDeviceAddress = f12.shaderOutputLayer = VK_TRUE;
        VkPhysicalDeviceVulkan11Features f11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &f12};
        f11.shaderDrawParameters = VK_TRUE;
        VkPhysicalDeviceFeatures2 ft{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f11};
        ft.features.shaderInt64 = ft.features.fragmentStoresAndAtomics = ft.features.occlusionQueryPrecise = VK_TRUE;
        const char* const host_memory = VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME;
        VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &ft};
        di.enabledExtensionCount = 1;
        di.ppEnabledExtensionNames = &host_memory;
        di.queueCreateInfoCount = 1;
        di.pQueueCreateInfos = &qi;
        NEED(vkCreateDevice(pd, &di, nullptr, &dev));
        vkGetDeviceQueue(dev, 0, 0, &queue);
        VkCommandPoolCreateInfo ci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        NEED(vkCreateCommandPool(dev, &ci, nullptr, &pool));
        const VkPushConstantRange range{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, kPush};
        VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pl.pushConstantRangeCount = 1;
        pl.pPushConstantRanges = &range;
        NEED(vkCreatePipelineLayout(dev, &pl, nullptr, &layout));
    }

    // `host`: this memory of the program's own, which shaders reach by address.
    VkDeviceMemory memory(const VkMemoryRequirements& mr, VkMemoryPropertyFlags want, void* host) {
        uint32_t type = 0;
        while (type < mp.memoryTypeCount && !((mr.memoryTypeBits >> type & 1) && (mp.memoryTypes[type].propertyFlags & want) == want)) ++type;
        const VkImportMemoryHostPointerInfoEXT imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, nullptr,
                                                   VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, host};
        VkMemoryAllocateFlagsInfo fl{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, &imp};
        fl.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
        VkMemoryAllocateInfo ma{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, host ? &fl : nullptr, mr.size, type};
        VkDeviceMemory m{};
        NEED(vkAllocateMemory(dev, &ma, nullptr, &m));
        return m;
    }
};

// Translated shaders take an address above 2^40 for a null pointer (no GPU of a phone has such), and this driver's addresses
// are the program's: so its memory is placed low.
struct Buffer {
    VkBuffer buf{};
    VkDeviceAddress at = 0;
    uint8_t* host = nullptr;

    Buffer(Gpu& g, VkDeviceSize bytes) {
        static uintptr_t s_next = 0x1000000000;
        bytes = (bytes + 0xFFFF) & ~VkDeviceSize{0xFFFF};
        host = static_cast<uint8_t*>(mmap(reinterpret_cast<void*>(s_next), bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0));
        if (host == MAP_FAILED) need(VK_ERROR_OUT_OF_HOST_MEMORY, "memory at a low address");
        s_next += bytes + 0x100000;
        const VkExternalMemoryBufferCreateInfo ext{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, nullptr, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &ext};
        bi.size = bytes;
        bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                   VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        NEED(vkCreateBuffer(g.dev, &bi, nullptr, &buf));
        VkMemoryRequirements mr;
        vkGetBufferMemoryRequirements(g.dev, buf, &mr);
        NEED(vkBindBufferMemory(g.dev, buf, g.memory(mr, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, host), 0));
        const VkBufferDeviceAddressInfo ai{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, nullptr, buf};
        at = vkGetBufferDeviceAddress(g.dev, &ai);
    }
};

struct Target {
    VkImage img{};
    VkImageView view{};
    Target(Gpu& g, VkFormat format, uint32_t layers) {
        const bool depth = format == kDepth;
        VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = format;
        ii.extent = {kSize, kSize, 1};
        ii.mipLevels = 1;
        ii.arrayLayers = layers;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.usage = depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        NEED(vkCreateImage(g.dev, &ii, nullptr, &img));
        VkMemoryRequirements mr;
        vkGetImageMemoryRequirements(g.dev, img, &mr);
        NEED(vkBindImageMemory(g.dev, img, g.memory(mr, 0, nullptr), 0));
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = img;
        vi.viewType = layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
        vi.format = format;
        vi.subresourceRange = {static_cast<VkImageAspectFlags>(depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT), 0, 1, 0, layers};
        NEED(vkCreateImageView(g.dev, &vi, nullptr, &view));
    }
};

VkPipeline pipeline(Gpu& g, const Words& vs, const Words& fs, bool colour, bool depth, bool attribute) {
    VkPipelineShaderStageCreateInfo st[2]{};
    const Words* code[2] = {&vs, &fs};
    for (int i = 0; i < 2; ++i) {
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = code[i]->size() * 4;
        mi.pCode = code[i]->data();
        st[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        st[i].stage = i ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
        st[i].pName = "main";
        NEED(vkCreateShaderModule(g.dev, &mi, nullptr, &st[i].module));
    }
    // One value for every vertex, as Metal's constant step function.
    const VkVertexInputBindingDescription bind{0, 0, VK_VERTEX_INPUT_RATE_VERTEX};
    const VkVertexInputAttributeDescription attr{3, 0, VK_FORMAT_R32_UINT, 0};
    VkPipelineVertexInputStateCreateInfo vin{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    if (attribute) {
        vin.vertexBindingDescriptionCount = vin.vertexAttributeDescriptionCount = 1;
        vin.pVertexBindingDescriptions = &bind;
        vin.pVertexAttributeDescriptions = &attr;
    }
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    const VkViewport vp{0, 0, kSize, kSize, 0, 1};
    const VkRect2D area{{0, 0}, {kSize, kSize}};
    VkPipelineViewportStateCreateInfo vps{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vps.viewportCount = vps.scissorCount = 1;
    vps.pViewports = &vp;
    vps.pScissors = &area;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    ds.depthTestEnable = depth;
    ds.depthCompareOp = VK_COMPARE_OP_LESS;
    VkPipelineColorBlendAttachmentState add{};  // the fog's: every slice adds to what is there
    add.blendEnable = VK_TRUE;
    add.srcColorBlendFactor = add.dstColorBlendFactor = add.srcAlphaBlendFactor = add.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    add.colorWriteMask = 15;
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = colour;
    cb.pAttachments = &add;
    VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    ri.colorAttachmentCount = colour;
    ri.pColorAttachmentFormats = &kColour;
    if (depth) ri.depthAttachmentFormat = kDepth;
    VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &ri};
    gp.stageCount = 2;
    gp.pStages = st;
    gp.pVertexInputState = &vin;
    gp.pInputAssemblyState = &ia;
    gp.pViewportState = &vps;
    gp.pRasterizationState = &rs;
    gp.pMultisampleState = &ms;
    gp.pDepthStencilState = &ds;
    gp.pColorBlendState = &cb;
    gp.layout = g.layout;
    VkPipeline p{};
    NEED(vkCreateGraphicsPipelines(g.dev, VK_NULL_HANDLE, 1, &gp, nullptr, &p));
    return p;
}

struct Recording {
    Gpu& g;
    VkCommandBuffer cmd{};
    explicit Recording(Gpu& gpu) : g(gpu) {
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, g.pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        NEED(vkAllocateCommandBuffers(g.dev, &ai, &cmd));
        const VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        NEED(vkBeginCommandBuffer(cmd, &bi));
    }
    void everything_waits() {
        const VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    }
    void usable(VkImage img, VkImageAspectFlags aspect) {
        const VkImageMemoryBarrier ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                                      VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img,
                                      {aspect, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS}};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &ib);
    }
    void begin(const Target* colour, const Target* depth, uint32_t layers) {
        VkRenderingAttachmentInfo att[2]{};
        const Target* t[2] = {colour, depth};
        for (int i = 0; i < 2; ++i) {
            att[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
            att[i].imageView = t[i] ? t[i]->view : VK_NULL_HANDLE;
            att[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            att[i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            att[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        }
        att[1].clearValue.depthStencil.depth = 0.5f;  // the wall
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, {kSize, kSize}};
        ri.layerCount = layers;
        ri.colorAttachmentCount = colour != nullptr;
        ri.pColorAttachments = &att[0];
        ri.pDepthAttachment = depth ? &att[1] : nullptr;
        vkCmdBeginRendering(cmd, &ri);
    }
    void push(uint32_t at, const void* data, uint32_t bytes) {
        vkCmdPushConstants(cmd, g.layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, at, bytes, data);
    }
    void run() {
        NEED(vkEndCommandBuffer(cmd));
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        NEED(vkQueueSubmit(g.queue, 1, &si, VK_NULL_HANDLE));
        NEED(vkQueueWaitIdle(g.queue));
    }
};

int merge(char** a) {
    Gpu g;
    const Words own = load(a[0]), merged = load(a[1]), fs = load(a[2]);
    constexpr uint32_t kDraws = 6, kBase = 5, kPicture = kSize * kSize * 16 * kLayers;
    Buffer in(g, 1 << 16), out(g, 2 * kPicture);
    // Buffer 7: place and size. Buffer 8: colour. The attribute: the layer. The argument tables, 256 bytes apart.
    constexpr uint32_t kB7 = 0, kB8 = 0x1000, kAttr = 0x2000, kArgs = 0x3000, kTable = 0x5000;
    for (uint32_t i = 0; i < kDraws; ++i) {
        const float place[4] = {-0.9f + 0.13f * static_cast<float>(i), -0.8f, 0.9f, 0.4f + 0.2f * static_cast<float>(i)};
        const float colour[4] = {0.5f + static_cast<float>(i), 1.0f / static_cast<float>(i + 1), 0.25f, 1.0f};
        const uint32_t layer = (i * 3 + 1) % 4;  // two draws in some layers, none in others
        const uint64_t b7 = in.at + kB7 + 64 * i, b8 = in.at + kB8 + 64 * i, attr = in.at + kAttr + 16 * i;
        std::memcpy(in.host + kB7 + 64 * i, place, 16);
        std::memcpy(in.host + kB8 + 64 * i, colour, 16);
        std::memcpy(in.host + kAttr + 16 * i, &layer, 4);
        std::memcpy(in.host + kArgs + 256 * i + 64, &b8, 8);
        const uint64_t entry[4] = {b7, b8, attr, 0};
        std::memcpy(in.host + kTable + 32 * i, entry, 32);
    }
    const Target target[2] = {{g, kColour, kLayers}, {g, kColour, kLayers}};
    Recording r(g);
    for (int k = 0; k < 2; ++k) {
        r.usable(target[k].img, VK_IMAGE_ASPECT_COLOR_BIT);
        r.begin(&target[k], nullptr, kLayers);
        vkCmdBindPipeline(r.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline(g, k ? merged : own, fs, true, false, true));
        uint64_t pc[21]{};
        for (uint32_t i = 0; i < (k ? 1 : kDraws); ++i) {
            const VkDeviceSize attr = kAttr + 16 * i;
            vkCmdBindVertexBuffers(r.cmd, 0, 1, &in.buf, &attr);
            pc[0] = in.at + kArgs + 256 * i;
            pc[12] = in.at + kB7 + 64 * i;
            r.push(0, pc, sizeof(pc));
            const uint64_t table = in.at + kTable;
            r.push(kTableAt, &table, 8);
            vkCmdDraw(r.cmd, 4, k ? kDraws : 1, 0, kBase);
        }
        vkCmdEndRendering(r.cmd);
        r.everything_waits();
        const VkBufferImageCopy c{VkDeviceSize{kPicture} * static_cast<uint32_t>(k), 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, kLayers}, {0, 0, 0}, {kSize, kSize, 1}};
        vkCmdCopyImageToBuffer(r.cmd, target[k].img, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    }
    r.everything_waits();
    r.run();
    uint32_t drawn = 0, wrong = 0;
    static const uint8_t none[16]{};
    for (uint32_t i = 0; i < kPicture; i += 16) {
        drawn += std::memcmp(out.host + i, none, 16) != 0;
        wrong += std::memcmp(out.host + i, out.host + kPicture + i, 16) != 0;
    }
    std::printf("%u pixels drawn, %u differ\n", drawn, wrong);
    return drawn > 1000 && wrong == 0 ? 0 : 1;
}

int marks(char** a) {
    Gpu g;
    const Words vs = load(a[0]), fs[2] = {load(a[1]), load(a[2])};
    constexpr uint32_t kBoxes = 6;
    Buffer in(g, 4096), out(g, 4096);
    for (uint32_t i = 0; i < kBoxes; ++i) {  // depth 0.2, 0.7, 0.2, ...: every second one is behind the wall; two overlap, the last is outside
        const float place[4] = {i == 5 ? 3.0f : -0.9f + 0.25f * static_cast<float>(i), -0.7f, 0.37f, 0.61f};
        const float depth[4] = {i % 2 ? 0.7f : 0.2f, 0, 0, 0};
        std::memcpy(in.host + 64 * i, place, 16);
        std::memcpy(in.host + 64 * i + 16, depth, 16);
    }
    const Target wall(g, kDepth, 1);
    VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qi.queryType = VK_QUERY_TYPE_OCCLUSION;
    qi.queryCount = kBoxes;
    VkQueryPool pool{};
    NEED(vkCreateQueryPool(g.dev, &qi, nullptr, &pool));
    Recording r(g);
    vkCmdResetQueryPool(r.cmd, pool, 0, kBoxes);
    r.usable(wall.img, VK_IMAGE_ASPECT_DEPTH_BIT);
    r.begin(nullptr, &wall, 1);
    for (uint32_t k = 0; k < 2; ++k) {
        vkCmdBindPipeline(r.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline(g, vs, fs[k], false, true, false));
        for (uint32_t i = 0; i < kBoxes; ++i) {
            uint64_t pc[21]{};
            pc[12] = in.at + 64 * i;
            r.push(0, pc, sizeof(pc));
            const uint64_t slot = out.at + 8 * (k * kBoxes + i);
            r.push(kSlotAt, &slot, 8);
            if (k) vkCmdBeginQuery(r.cmd, pool, i, VK_QUERY_CONTROL_PRECISE_BIT);
            vkCmdDraw(r.cmd, 4, 1, 0, 0);
            if (k) vkCmdEndQuery(r.cmd, pool, i);
        }
    }
    vkCmdEndRendering(r.cmd);
    r.everything_waits();
    r.run();
    uint64_t count[kBoxes]{}, mark[2 * kBoxes];
    NEED(vkGetQueryPoolResults(g.dev, pool, 0, kBoxes, sizeof(count), count, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
    std::memcpy(mark, out.host, sizeof(mark));
    bool ok = count[0] > 0 && count[1] == 0;
    for (uint32_t i = 0; i < kBoxes; ++i) {
        const bool same = mark[i] == (count[i] != 0) && mark[kBoxes + i] == count[i];
        std::printf("box %u: the query %llu, seen %llu, counted %llu%s\n", i, static_cast<unsigned long long>(count[i]),
                    static_cast<unsigned long long>(mark[i]), static_cast<unsigned long long>(mark[kBoxes + i]), same ? "" : ": FAILED");
        ok = ok && same;
    }
    return ok ? 0 : 1;
}

int patch(char** a) {
    using namespace machlator::gfx::metal;
    const Words in = load(a[0]);
    Words out;
    std::string why = "ok";
    const uint32_t attr = std::strcmp(a[2], "none") == 0 ? kNoMergeAttr : static_cast<uint32_t>(std::atoi(a[2]));
    const bool ok = spirv_make_draw_merge(in, kTableAt, attr, out, why);
    if (ok) std::ofstream(a[1], std::ios::binary).write(reinterpret_cast<const char*>(out.data()), static_cast<std::streamsize>(out.size() * 4));
    std::printf("%s|%02x\n", ok ? "ok" : why.c_str(), spirv_live_push_buffers(in, 5));
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 5 && std::strcmp(argv[1], "patch") == 0) return patch(argv + 2);
    if (argc == 5 && std::strcmp(argv[1], "merge") == 0) return merge(argv + 2);
    if (argc == 5 && std::strcmp(argv[1], "marks") == 0) return marks(argv + 2);
    return 2;
}
