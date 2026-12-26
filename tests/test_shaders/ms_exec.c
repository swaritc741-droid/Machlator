/* Multisampling as the Metal runtime does it, on a Vulkan driver of this PC.
 *   ms_exec <ms_vertex.spv> <ms_fragment.spv> <ms_read.spv> <out.bin>
 * A pass with four samples a pixel draws a triangle, resolves its colour itself and stores the samples; an empty pass then
 * resolves the depth (msaa_resolve::pass_alone), vkCmdResolveImage resolves the colour once more; a kernel reads the single
 * samples. out.bin: the kernel's 16 floats a pixel, the colour resolved by the pass, by the command, the resolved depth.
 * For tests/test_msl/multisample_exec.py. */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <vulkan/vulkan.h>

#define CHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { fprintf(stderr, "%s = %d\n", #x, r_); return 1; } } while (0)
enum { kSize = 16, kPixels = kSize * kSize, kBytes = 1 << 20, kTables = 0x80000, kNull = 0x90000, kTexturesAt = 256, kGridAt = 576 };
enum { kRead = 0, kInPass = kPixels * 64, kByCmd = kInPass + kPixels * 16, kDepth = kByCmd + kPixels * 16, kAll = kDepth + kPixels * 4 };
enum { kColorMs, kDepthMs, kColor, kColor2, kDepth1, kImages };

static VkDevice dev;
static VkPhysicalDeviceMemoryProperties mp;

static uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
        if ((bits >> i & 1) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    }
    exit(3);
}

static VkShaderModule module(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) exit(2);
    static uint32_t code[1 << 18];
    const size_t n = fread(code, 1, sizeof(code), f);
    fclose(f);
    VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, n, code};
    VkShaderModule m = VK_NULL_HANDLE;
    if (vkCreateShaderModule(dev, &ci, NULL, &m) != VK_SUCCESS) exit(4);
    return m;
}

static void layout(VkCommandBuffer cmd, VkImage img, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT,
                              VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, from, to, VK_QUEUE_FAMILY_IGNORED,
                              VK_QUEUE_FAMILY_IGNORED, img, {aspect, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}

int main(int argc, char** argv) {
    if (argc != 5) return 2;
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "ms_exec", 1, NULL, 0, VK_API_VERSION_1_3};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    VkInstance inst;
    CHECK(vkCreateInstance(&ici, NULL, &inst));
    uint32_t n = 1;
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    vkEnumeratePhysicalDevices(inst, &n, &pd);
    if (!pd) return 1;
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &f13};
    VkPhysicalDeviceVulkan11Features f11 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &f12};
    VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f11};
    vkGetPhysicalDeviceFeatures2(pd, &f2);
    f2.features.robustBufferAccess = VK_FALSE;
    const float prio = 1;
    VkDeviceQueueCreateInfo qi = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &prio};
    const char* ext[] = {"VK_EXT_external_memory_host"};
    VkDeviceCreateInfo di = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f2, 0, 1, &qi, 0, NULL, 1, ext, NULL};
    CHECK(vkCreateDevice(pd, &di, NULL, &dev));
    VkQueue queue;
    vkGetDeviceQueue(dev, 0, 0, &queue);

    /* The buffers' memory, at an address below 2^40 (spv_exec.c says why). */
    uint8_t* host = mmap((void*)0x1000000000, kBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (host == MAP_FAILED) return 1;
    const VkExternalMemoryHandleTypeFlagBits kind = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    VkExternalMemoryBufferCreateInfo emb = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, NULL, kind};
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &emb, 0, kBytes,
                             VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, 0, 0, NULL};
    VkBuffer buf;
    CHECK(vkCreateBuffer(dev, &bi, NULL, &buf));
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(dev, buf, &mr);
    VkImportMemoryHostPointerInfoEXT imp = {VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, NULL, kind, host};
    VkMemoryAllocateFlagsInfo fl = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, &imp, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0};
    VkMemoryAllocateInfo ma = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &fl, mr.size,
                               memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    VkDeviceMemory mem;
    CHECK(vkAllocateMemory(dev, &ma, NULL, &mem));
    CHECK(vkBindBufferMemory(dev, buf, mem, 0));
    const uint64_t base = vkGetBufferDeviceAddress(dev, &(VkBufferDeviceAddressInfo){VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, NULL, buf});
    if (base >> 40) return 1;

    const VkFormat fmt[kImages] = {VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_D32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT,
                                   VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_D32_SFLOAT};
    VkImage img[kImages];
    VkImageView view[kImages], array_view[kImages];
    for (int i = 0; i < kImages; ++i) {
        const int depth = fmt[i] == VK_FORMAT_D32_SFLOAT;
        const VkImageAspectFlags aspect = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = fmt[i],
                                .extent = {kSize, kSize, 1}, .mipLevels = 1, .arrayLayers = 1,
                                .samples = i <= kDepthMs ? VK_SAMPLE_COUNT_4_BIT : VK_SAMPLE_COUNT_1_BIT,
                                .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                         (depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)};
        CHECK(vkCreateImage(dev, &ii, NULL, &img[i]));
        vkGetImageMemoryRequirements(dev, img[i], &mr);
        VkMemoryAllocateInfo im = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, memory_type(mr.memoryTypeBits, 0)};
        VkDeviceMemory m;
        CHECK(vkAllocateMemory(dev, &im, NULL, &m));
        CHECK(vkBindImageMemory(dev, img[i], m, 0));
        VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img[i], .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                    .format = fmt[i], .subresourceRange = {aspect, 0, 1, 0, 1}};
        CHECK(vkCreateImageView(dev, &vi, NULL, &view[i]));
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY; /* what the table of 2D textures holds */
        CHECK(vkCreateImageView(dev, &vi, NULL, &array_view[i]));
    }

    /* The pass: samples, depth samples, the colour's resolve. */
    const VkImageLayout kColorOut = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, kDepthOut = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    VkAttachmentDescription ad[3] = {
        {0, fmt[0], VK_SAMPLE_COUNT_4_BIT, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE,
         VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL},
        {0, fmt[1], VK_SAMPLE_COUNT_4_BIT, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE,
         VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL},
        {0, fmt[2], VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE,
         VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL}};
    VkAttachmentReference cr = {0, kColorOut}, dr = {1, kDepthOut}, rr = {2, kColorOut};
    VkSubpassDescription sub = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1, .pColorAttachments = &cr,
                                .pResolveAttachments = &rr, .pDepthStencilAttachment = &dr};
    VkRenderPassCreateInfo rpi = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, NULL, 0, 3, ad, 1, &sub, 0, NULL};
    VkRenderPass rp, compat, rp_depth;
    CHECK(vkCreateRenderPass(dev, &rpi, NULL, &rp));
    /* Pipelines are made with a render pass without resolves (compat_render_pass). */
    sub.pResolveAttachments = NULL;
    rpi.attachmentCount = 2;
    CHECK(vkCreateRenderPass(dev, &rpi, NULL, &compat));
    VkAttachmentDescription2 a2[2] = {{VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2}, {VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2}};
    for (int i = 0; i < 2; ++i) {
        a2[i].format = VK_FORMAT_D32_SFLOAT;
        a2[i].samples = i ? VK_SAMPLE_COUNT_1_BIT : VK_SAMPLE_COUNT_4_BIT;
        a2[i].loadOp = a2[i].stencilLoadOp = i ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_LOAD;
        a2[i].storeOp = a2[i].stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
        a2[i].initialLayout = i ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL;
        a2[i].finalLayout = VK_IMAGE_LAYOUT_GENERAL;
    }
    VkAttachmentReference2 r2[2] = {{VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, NULL, 0, kDepthOut, 0},
                                    {VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, NULL, 1, kDepthOut, 0}};
    VkSubpassDescriptionDepthStencilResolve dsr = {VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_DEPTH_STENCIL_RESOLVE, NULL,
                                                   VK_RESOLVE_MODE_SAMPLE_ZERO_BIT, VK_RESOLVE_MODE_NONE, &r2[1]};
    VkSubpassDescription2 s2 = {.sType = VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_2, .pNext = &dsr,
                                .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .pDepthStencilAttachment = &r2[0]};
    VkRenderPassCreateInfo2 rp2 = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2, .attachmentCount = 2, .pAttachments = a2,
                                   .subpassCount = 1, .pSubpasses = &s2};
    CHECK(vkCreateRenderPass2(dev, &rp2, NULL, &rp_depth));
    VkImageView fv[3] = {view[kColorMs], view[kDepthMs], view[kColor]}, dv[2] = {view[kDepthMs], view[kDepth1]};
    VkFramebufferCreateInfo fbi = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, NULL, 0, rp, 3, fv, kSize, kSize, 1};
    VkFramebuffer fb, fb_depth;
    CHECK(vkCreateFramebuffer(dev, &fbi, NULL, &fb));
    fbi.renderPass = rp_depth;
    fbi.attachmentCount = 2;
    fbi.pAttachments = dv;
    CHECK(vkCreateFramebuffer(dev, &fbi, NULL, &fb_depth));

    /* Set 0: the tables of textures and samplers. */
    VkDescriptorSetLayoutBinding tb[2] = {{0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 16, VK_SHADER_STAGE_ALL, NULL},
                                          {1, VK_DESCRIPTOR_TYPE_SAMPLER, 16, VK_SHADER_STAGE_ALL, NULL}};
    const VkDescriptorBindingFlags part[2] = {VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT, VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT};
    VkDescriptorSetLayoutBindingFlagsCreateInfo bf = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO, NULL, 2, part};
    VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, &bf, 0, 2, tb};
    VkDescriptorSetLayout sl;
    CHECK(vkCreateDescriptorSetLayout(dev, &li, NULL, &sl));
    VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 16}, {VK_DESCRIPTOR_TYPE_SAMPLER, 16}};
    VkDescriptorPoolCreateInfo pi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 1, 2, ps};
    VkDescriptorPool pool;
    CHECK(vkCreateDescriptorPool(dev, &pi, NULL, &pool));
    VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, pool, 1, &sl};
    VkDescriptorSet set;
    CHECK(vkAllocateDescriptorSets(dev, &ai, &set));
    for (uint32_t i = 0; i < 2; ++i) { /* slot 1: the colour samples, slot 2: the depth samples */
        VkDescriptorImageInfo info = {VK_NULL_HANDLE, array_view[i], VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 0, 1 + i, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &info, NULL, NULL};
        vkUpdateDescriptorSets(dev, 1, &w, 0, NULL);
    }
    VkPushConstantRange pcr = {VK_SHADER_STAGE_ALL, 0, 256};
    VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &sl, 1, &pcr};
    VkPipelineLayout pl;
    CHECK(vkCreatePipelineLayout(dev, &pli, NULL, &pl));

    const VkPipelineShaderStageCreateInfo st[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, module(argv[1]), "main", NULL},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, module(argv[2]), "main", NULL}};
    const VkPipelineVertexInputStateCreateInfo vin = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    const VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                       .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    const VkViewport vp = {0, kSize, kSize, -kSize, 0, 1}; /* Metal's y axis */
    const VkRect2D area = {{0, 0}, {kSize, kSize}};
    const VkPipelineViewportStateCreateInfo vps = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, &vp, 1, &area};
    const VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .lineWidth = 1};
    const VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                     .rasterizationSamples = VK_SAMPLE_COUNT_4_BIT};
    const VkPipelineDepthStencilStateCreateInfo dss = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
                                                       .depthTestEnable = 1, .depthWriteEnable = 1, .depthCompareOp = VK_COMPARE_OP_ALWAYS};
    const VkPipelineColorBlendAttachmentState cb = {.colorWriteMask = 15};
    const VkPipelineColorBlendStateCreateInfo cbs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                                     .attachmentCount = 1, .pAttachments = &cb};
    const VkGraphicsPipelineCreateInfo gp = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2, .pStages = st,
                                             .pVertexInputState = &vin, .pInputAssemblyState = &ia, .pViewportState = &vps,
                                             .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &dss,
                                             .pColorBlendState = &cbs, .layout = pl, .renderPass = compat};
    VkPipeline draw, read;
    CHECK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gp, NULL, &draw));
    const uint32_t group[3] = {8, 8, 1};
    VkSpecializationMapEntry me[3] = {{0, 0, 4}, {1, 4, 4}, {2, 8, 4}};
    VkSpecializationInfo spec = {3, me, 12, group};
    VkComputePipelineCreateInfo cp = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0,
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, module(argv[3]), "main", &spec}, pl, 0, 0};
    CHECK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cp, NULL, &read));

    /* The kernel's table (StageArgs): which slots of set 0 its textures are in, and the grid's size. */
    for (uint32_t i = 0; i < 3; ++i) memcpy(host + kTables + kGridAt + i * 4, &(uint32_t){i < 2 ? kSize : 1}, 4);
    for (uint32_t i = 0; i < 2; ++i) memcpy(host + kTables + kTexturesAt + i * 4, &(uint32_t){1 + i}, 4);
    uint64_t pc[32] = {0};
    pc[2] = base + kTables;
    pc[3] = base + kNull;
    pc[5 + 3] = base + kRead;

    VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, 0};
    VkCommandPool cpool;
    CHECK(vkCreateCommandPool(dev, &cpi, NULL, &cpool));
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, cpool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cmd;
    CHECK(vkAllocateCommandBuffers(dev, &cai, &cmd));
    CHECK(vkBeginCommandBuffer(cmd, &(VkCommandBufferBeginInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}));
    vkCmdPushConstants(cmd, pl, VK_SHADER_STAGE_ALL, 0, 256, pc);
    const VkClearValue clears[3] = {{.color = {.float32 = {0, 0, 0, 0}}}, {.depthStencil = {1.0f, 0}}};
    VkRenderPassBeginInfo rb = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, NULL, rp, fb, area, 3, clears};
    vkCmdBeginRenderPass(cmd, &rb, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, draw);
    vkCmdDraw(cmd, 3, 1, 0, 0);
    vkCmdEndRenderPass(cmd);
    const VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
#define WAIT() vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL)
    WAIT();
    rb = (VkRenderPassBeginInfo){VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, NULL, rp_depth, fb_depth, area, 0, NULL};
    vkCmdBeginRenderPass(cmd, &rb, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdEndRenderPass(cmd);
    layout(cmd, img[kColor2], VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    const VkImageResolve ir = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {kSize, kSize, 1}};
    vkCmdResolveImage(cmd, img[kColorMs], VK_IMAGE_LAYOUT_GENERAL, img[kColor2], VK_IMAGE_LAYOUT_GENERAL, 1, &ir);
    WAIT();
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, read);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &set, 0, NULL);
    vkCmdDispatch(cmd, kSize / 8, kSize / 8, 1);
    WAIT();
    VkBufferImageCopy back = {kInPass, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {kSize, kSize, 1}};
    vkCmdCopyImageToBuffer(cmd, img[kColor], VK_IMAGE_LAYOUT_GENERAL, buf, 1, &back);
    back.bufferOffset = kByCmd;
    vkCmdCopyImageToBuffer(cmd, img[kColor2], VK_IMAGE_LAYOUT_GENERAL, buf, 1, &back);
    back.bufferOffset = kDepth;
    back.imageSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    vkCmdCopyImageToBuffer(cmd, img[kDepth1], VK_IMAGE_LAYOUT_GENERAL, buf, 1, &back);
    CHECK(vkEndCommandBuffer(cmd));
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd};
    CHECK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
    CHECK(vkQueueWaitIdle(queue));
    FILE* f = fopen(argv[4], "wb");
    if (!f || fwrite(host, 1, kAll, f) != kAll) return 2;
    return fclose(f);
}
