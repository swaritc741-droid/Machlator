/* Draws with a pixel shader on a Vulkan driver of this PC and writes what it gave.
 *   spv_draw <vertex.spv> <fragment.spv> <out.bin>
 * 36 vertices without buffers, two RGBA32F targets of 64 x 64. Set 0: a float texture with its mip levels, an integer
 * texture, a storage image. out.bin: both targets and the storage image. For run_helper_reads_exec_test.py. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#define CHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { fprintf(stderr, "%s = %d\n", #x, r_); return 1; } } while (0)
enum { kSize = 64, kLevels = 4, kImages = 5, kBytes = 1 << 20, kLayer = kSize * kSize * 16 };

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

int main(int argc, char** argv) {
    if (argc != 4) return 2;
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "spv_draw", 1, NULL, 0, VK_API_VERSION_1_3};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    VkInstance inst;
    CHECK(vkCreateInstance(&ici, NULL, &inst));
    uint32_t n = 1;
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    vkEnumeratePhysicalDevices(inst, &n, &pd);
    if (!pd) return 1;
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    float prio = 1;
    VkDeviceQueueCreateInfo qi = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &prio};
    VkPhysicalDeviceVulkan13Features f13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
                                            .dynamicRendering = 1, .shaderDemoteToHelperInvocation = 1};
    VkPhysicalDeviceFeatures2 ft = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f13,
                                    .features = {.fragmentStoresAndAtomics = 1}};
    VkDeviceCreateInfo di = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &ft, 0, 1, &qi, 0, NULL, 0, NULL, NULL};
    CHECK(vkCreateDevice(pd, &di, NULL, &dev));
    VkQueue queue;
    vkGetDeviceQueue(dev, 0, 0, &queue);

    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, kBytes,
                             VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, 0, 0, NULL};
    VkBuffer buf;
    CHECK(vkCreateBuffer(dev, &bi, NULL, &buf));
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(dev, buf, &mr);
    VkMemoryAllocateInfo ma = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size,
                               memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    VkDeviceMemory mem;
    CHECK(vkAllocateMemory(dev, &ma, NULL, &mem));
    CHECK(vkBindBufferMemory(dev, buf, mem, 0));
    uint32_t* host;
    CHECK(vkMapMemory(dev, mem, 0, VK_WHOLE_SIZE, 0, (void**)&host));

    /* 0, 1: targets; 2: float texture; 3: integer texture; 4: storage image */
    const VkFormat fmt[kImages] = {VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT,
                                   VK_FORMAT_R32G32B32A32_UINT, VK_FORMAT_R32G32B32A32_SFLOAT};
    VkImage img[kImages];
    VkImageView view[kImages];
    for (int i = 0; i < kImages; ++i) {
        const uint32_t levels = i == 2 ? kLevels : 1;
        VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = fmt[i],
                                .extent = {kSize, kSize, 1}, .mipLevels = levels, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                         (i < 2 ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : i < 4 ? VK_IMAGE_USAGE_SAMPLED_BIT : VK_IMAGE_USAGE_STORAGE_BIT)};
        CHECK(vkCreateImage(dev, &ii, NULL, &img[i]));
        vkGetImageMemoryRequirements(dev, img[i], &mr);
        ma.allocationSize = mr.size;
        ma.memoryTypeIndex = memory_type(mr.memoryTypeBits, 0);
        VkDeviceMemory m;
        CHECK(vkAllocateMemory(dev, &ma, NULL, &m));
        CHECK(vkBindImageMemory(dev, img[i], m, 0));
        VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img[i], .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                    .format = fmt[i], .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, 1}};
        CHECK(vkCreateImageView(dev, &vi, NULL, &view[i]));
    }
    VkSamplerCreateInfo sci = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .maxLod = kLevels};
    VkSampler smp;
    CHECK(vkCreateSampler(dev, &sci, NULL, &smp));

    const VkDescriptorType type[3] = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                      VK_DESCRIPTOR_TYPE_STORAGE_IMAGE};
    VkDescriptorSetLayoutBinding b[3];
    VkDescriptorPoolSize ps[3];
    for (uint32_t i = 0; i < 3; ++i) {
        b[i] = (VkDescriptorSetLayoutBinding){i, type[i], 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
        ps[i] = (VkDescriptorPoolSize){type[i], 1};
    }
    VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 3, b};
    VkDescriptorSetLayout layout;
    CHECK(vkCreateDescriptorSetLayout(dev, &li, NULL, &layout));
    VkDescriptorPoolCreateInfo pi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 1, 3, ps};
    VkDescriptorPool pool;
    CHECK(vkCreateDescriptorPool(dev, &pi, NULL, &pool));
    VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, pool, 1, &layout};
    VkDescriptorSet set;
    CHECK(vkAllocateDescriptorSets(dev, &ai, &set));
    for (uint32_t i = 0; i < 3; ++i) {
        VkDescriptorImageInfo info = {smp, view[2 + i], VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, i, 0, 1, type[i], &info, NULL, NULL};
        vkUpdateDescriptorSets(dev, 1, &w, 0, NULL);
    }
    VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &layout, 0, NULL};
    VkPipelineLayout pl;
    CHECK(vkCreatePipelineLayout(dev, &pli, NULL, &pl));

    const VkPipelineShaderStageCreateInfo st[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, module(argv[1]), "main", NULL},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, module(argv[2]), "main", NULL}};
    const VkPipelineVertexInputStateCreateInfo vin = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    const VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                       .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    const VkViewport vp = {0, 0, kSize, kSize, 0, 1};
    const VkRect2D area = {{0, 0}, {kSize, kSize}};
    const VkPipelineViewportStateCreateInfo vps = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, &vp, 1, &area};
    const VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .lineWidth = 1};
    const VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                     .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    const VkPipelineColorBlendAttachmentState cb[2] = {{.colorWriteMask = 15}, {.colorWriteMask = 15}};
    const VkPipelineColorBlendStateCreateInfo cbs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                                     .attachmentCount = 2, .pAttachments = cb};
    const VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 2,
                                              .pColorAttachmentFormats = fmt};
    const VkGraphicsPipelineCreateInfo gp = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                             .pStages = st, .pVertexInputState = &vin, .pInputAssemblyState = &ia, .pViewportState = &vps,
                                             .pRasterizationState = &rs, .pMultisampleState = &ms, .pColorBlendState = &cbs, .layout = pl};
    VkPipeline pipe;
    CHECK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gp, NULL, &pipe));

    float* texels = (float*)host; /* the float texture's levels one after the other, then the integer texture */
    uint32_t seed = 1, at = 0, level_at[kLevels];
    for (uint32_t l = 0; l < kLevels; ++l) {
        level_at[l] = at * 4;
        for (uint32_t i = 0; i < (kSize >> l) * (kSize >> l) * 4; ++i, ++at) {
            seed = seed * 1664525 + 1013904223;
            texels[at] = (float)(seed >> 12) / 65536.0f - 4.0f;
        }
    }
    const uint32_t ints_at = at * 4;
    for (uint32_t i = 0; i < kSize * kSize * 4; ++i, ++at) host[at] = seed = seed * 1664525 + 1013904223;

    VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, 0};
    VkCommandPool cp;
    CHECK(vkCreateCommandPool(dev, &cpi, NULL, &cp));
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, cp, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cmd;
    CHECK(vkAllocateCommandBuffers(dev, &cai, &cmd));
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    CHECK(vkBeginCommandBuffer(cmd, &begin));
    for (int i = 0; i < kImages; ++i) {
        VkImageMemoryBarrier ib = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                                   VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img[i],
                                   {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, 1}};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &ib);
    }
    for (uint32_t l = 0; l < kLevels; ++l) {
        VkBufferImageCopy c = {level_at[l], 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, 1}, {0, 0, 0}, {kSize >> l, kSize >> l, 1}};
        vkCmdCopyBufferToImage(cmd, buf, img[2], VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    }
    VkBufferImageCopy whole = {ints_at, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {kSize, kSize, 1}};
    vkCmdCopyBufferToImage(cmd, buf, img[3], VK_IMAGE_LAYOUT_GENERAL, 1, &whole);
    const VkClearColorValue black = {{0}};
    const VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cmd, img[4], VK_IMAGE_LAYOUT_GENERAL, &black, 1, &all);
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    VkRenderingAttachmentInfo att[2];
    for (int i = 0; i < 2; ++i) {
        att[i] = (VkRenderingAttachmentInfo){.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = view[i],
                                             .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
                                             .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    }
    const VkRenderingInfo rend = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = area, .layerCount = 1,
                                  .colorAttachmentCount = 2, .pColorAttachments = att};
    vkCmdBeginRendering(cmd, &rend);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 0, 1, &set, 0, NULL);
    vkCmdDraw(cmd, 36, 1, 0, 0);
    vkCmdEndRendering(cmd);
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    const int back[3] = {0, 1, 4};
    for (int i = 0; i < 3; ++i) {
        whole.bufferOffset = 3 * kLayer + i * kLayer;
        vkCmdCopyImageToBuffer(cmd, img[back[i]], VK_IMAGE_LAYOUT_GENERAL, buf, 1, &whole);
    }
    CHECK(vkEndCommandBuffer(cmd));
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd};
    CHECK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
    CHECK(vkQueueWaitIdle(queue));
    FILE* f = fopen(argv[3], "wb");
    if (!f || fwrite((char*)host + 3 * kLayer, 1, 3 * kLayer, f) != 3 * kLayer) return 2;
    return fclose(f);
}