/* Draws one triangle with translated shaders (AIR -> SPIR-V) on this PC's graphics card (Windows) and writes the colours:
 * what gpu_exec.c does for kernels.
 *   draw_exec <vertex or mesh.spv> <fragment.spv> <out.bin> [object.spv]
 * The target is 16 x 16 of four floats. A module whose execution model is MeshEXT is drawn with one mesh or object group of
 * GROUP threads (1 by itself). Exit code 3: no Vulkan
 * device here, or one without what the pair needs. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif
#define CHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { fprintf(stderr, "%s = %d\n", #x, r_); return 1; } } while (0)
#define F(n) PFN_##n n = (PFN_##n)gpa(inst, #n)
enum { SIDE = 16, IMAGE = SIDE * SIDE * 16, TOTAL = IMAGE + 4 * 65536 };
static uint32_t* load(const char* path, size_t* words) {
    FILE* f = fopen(path, "rb"); if (!f) { fprintf(stderr, "no %s\n", path); exit(2); }
    uint32_t* code = malloc(1 << 22); *words = fread(code, 4, 1 << 20, f); fclose(f); return code;
}
static uint32_t model(const uint32_t* c, size_t n) {
    for (size_t i = 5; i < n && c[i] >> 16; i += c[i] >> 16) if ((c[i] & 0xFFFF) == 15) return c[i + 1];
    return ~0u;
}
int main(int argc, char** argv) {
    if (argc < 4) return 2;
    size_t words[3] = {0}; uint32_t* code[3] = {load(argv[1], &words[0]), load(argv[2], &words[1]), argc > 4 ? load(argv[4], &words[2]) : NULL};
    const int mesh = model(code[0], words[0]) == 5365u, object = code[2] != NULL;
#ifdef _WIN32
    HMODULE lib = LoadLibraryA("vulkan-1.dll"); if (!lib) { fprintf(stderr, "no Vulkan\n"); return 3; }
    PFN_vkGetInstanceProcAddr gpa = (PFN_vkGetInstanceProcAddr)GetProcAddress(lib, "vkGetInstanceProcAddr");
#else
    void* lib = dlopen("libvulkan.so.1", RTLD_NOW); if (!lib) { fprintf(stderr, "no Vulkan\n"); return 3; }
    PFN_vkGetInstanceProcAddr gpa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
#endif
    VkInstance inst = NULL; F(vkCreateInstance);
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "draw_exec", 1, NULL, 0, VK_API_VERSION_1_3};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    const VkResult made = vkCreateInstance(&ici, NULL, &inst);
    if (made == VK_ERROR_INCOMPATIBLE_DRIVER) { fprintf(stderr, "no Vulkan driver\n"); return 3; }
    CHECK(made);
    F(vkEnumeratePhysicalDevices); F(vkGetPhysicalDeviceFeatures2); F(vkEnumerateDeviceExtensionProperties); F(vkCreateDevice); F(vkGetDeviceQueue);
    F(vkCreateBuffer); F(vkGetBufferMemoryRequirements); F(vkGetPhysicalDeviceMemoryProperties); F(vkAllocateMemory); F(vkBindBufferMemory);
    F(vkMapMemory); F(vkGetBufferDeviceAddress); F(vkCreateDescriptorSetLayout); F(vkCreatePipelineLayout); F(vkCreateShaderModule);
    F(vkCreateGraphicsPipelines); F(vkCreateCommandPool); F(vkAllocateCommandBuffers); F(vkBeginCommandBuffer); F(vkCmdBindPipeline);
    F(vkCmdPushConstants); F(vkCmdDraw); F(vkEndCommandBuffer); F(vkQueueSubmit); F(vkCreateFence); F(vkWaitForFences); F(vkCreateImage);
    F(vkGetImageMemoryRequirements); F(vkBindImageMemory); F(vkCreateImageView); F(vkCmdBeginRendering); F(vkCmdEndRendering);
    F(vkCmdPipelineBarrier); F(vkCmdCopyImageToBuffer); F(vkCmdDrawMeshTasksEXT);
    uint32_t n = 1; VkPhysicalDevice pd = NULL; vkEnumeratePhysicalDevices(inst, &n, &pd); if (!pd) { fprintf(stderr, "no device\n"); return 3; }
    static VkExtensionProperties ext[1024]; uint32_t ne = 1024; vkEnumerateDeviceExtensionProperties(pd, NULL, &ne, ext);
    int has_mesh = 0, has_bary = 0;
    for (uint32_t i = 0; i < ne; ++i) {
        has_mesh |= !strcmp(ext[i].extensionName, "VK_EXT_mesh_shader");
        has_bary |= !strcmp(ext[i].extensionName, "VK_KHR_fragment_shader_barycentric");
    }
    if (mesh && !has_mesh) { fprintf(stderr, "no mesh shaders\n"); return 3; }
    VkPhysicalDeviceMeshShaderFeaturesEXT fm = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT};
    VkPhysicalDeviceFragmentShaderBarycentricFeaturesKHR fb = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_BARYCENTRIC_FEATURES_KHR};
    void* chain = NULL; const char* names[2]; uint32_t nn = 0;
    if (has_mesh) { fm.pNext = chain; chain = &fm; names[nn++] = "VK_EXT_mesh_shader"; }
    if (has_bary) { fb.pNext = chain; chain = &fb; names[nn++] = "VK_KHR_fragment_shader_barycentric"; }
    VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, chain};
    VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &f13};
    VkPhysicalDeviceVulkan11Features f11 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &f12};
    VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f11};
    vkGetPhysicalDeviceFeatures2(pd, &f2);
    fm.multiviewMeshShader = fm.primitiveFragmentShadingRateMeshShader = 0;  /* they want features this does not turn on */
    const float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f2, 0, 1, &qci, 0, NULL, nn, names, NULL};
    VkDevice dev; CHECK(vkCreateDevice(pd, &dci, NULL, &dev));
    VkQueue queue; vkGetDeviceQueue(dev, 0, 0, &queue);
    VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, TOTAL, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VkBuffer buf; CHECK(vkCreateBuffer(dev, &bci, NULL, &buf));
    VkMemoryRequirements req; vkGetBufferMemoryRequirements(dev, buf, &req);
    uint32_t type = 0; while (!((req.memoryTypeBits >> type) & 1) || (mp.memoryTypes[type].propertyFlags & 6) != 6) ++type;
    VkMemoryAllocateFlagsInfo fl = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, NULL, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0};
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &fl, req.size, type};
    VkDeviceMemory mem; CHECK(vkAllocateMemory(dev, &mai, NULL, &mem)); CHECK(vkBindBufferMemory(dev, buf, mem, 0));
    uint8_t* host; CHECK(vkMapMemory(dev, mem, 0, VK_WHOLE_SIZE, 0, (void**)&host)); memset(host, 0, TOTAL);
    VkBufferDeviceAddressInfo ai = {VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, NULL, buf};
    const uint64_t tables_at = vkGetBufferDeviceAddress(dev, &ai) + ((IMAGE + 65535) & ~65535);
    VkImage img; VkImageView view;
    {
        VkImageCreateInfo ic = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, VK_FORMAT_R32G32B32A32_SFLOAT, {SIDE, SIDE, 1}, 1, 1,
            VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
        CHECK(vkCreateImage(dev, &ic, NULL, &img)); vkGetImageMemoryRequirements(dev, img, &req);
        type = 0; while (!((req.memoryTypeBits >> type) & 1) || !(mp.memoryTypes[type].propertyFlags & 1)) ++type;
        VkMemoryAllocateInfo ia = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, req.size, type}; VkDeviceMemory im;
        CHECK(vkAllocateMemory(dev, &ia, NULL, &im)); CHECK(vkBindImageMemory(dev, img, im, 0));
        VkImageViewCreateInfo vc = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, img, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R32G32B32A32_SFLOAT, {0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        CHECK(vkCreateImageView(dev, &vc, NULL, &view));
    }
    VkDescriptorSetLayoutBinding tb[2] = {{0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 16, VK_SHADER_STAGE_ALL, NULL}, {1, VK_DESCRIPTOR_TYPE_SAMPLER, 16, VK_SHADER_STAGE_ALL, NULL}};
    VkDescriptorSetLayoutCreateInfo tables = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 2, tb};
    VkDescriptorSetLayout sl; CHECK(vkCreateDescriptorSetLayout(dev, &tables, NULL, &sl));
    VkPushConstantRange pcr = {VK_SHADER_STAGE_ALL, 0, 256};
    VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &sl, 1, &pcr};
    VkPipelineLayout pl; CHECK(vkCreatePipelineLayout(dev, &plci, NULL, &pl));
    const uint32_t size[3] = {getenv("GROUP") ? (uint32_t)atoi(getenv("GROUP")) : 1, 1, 1};
    VkSpecializationMapEntry me[3] = {{0, 0, 4}, {1, 4, 4}, {2, 8, 4}}; VkSpecializationInfo si = {3, me, 12, size};
    const VkShaderStageFlagBits kind[3] = {mesh ? VK_SHADER_STAGE_MESH_BIT_EXT : VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT, VK_SHADER_STAGE_TASK_BIT_EXT};
    VkPipelineShaderStageCreateInfo st[3]; memset(st, 0, sizeof(st));
    for (int i = 0; i < 2 + object; ++i) {
        VkShaderModuleCreateInfo smci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, words[i] * 4, code[i]};
        st[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO; st[i].stage = kind[i]; st[i].pName = "main";
        st[i].pSpecializationInfo = i != 1 && mesh ? &si : NULL; CHECK(vkCreateShaderModule(dev, &smci, NULL, &st[i].module));
    }
    if (object) { const VkPipelineShaderStageCreateInfo t = st[2]; st[2] = st[1]; st[1] = st[0]; st[0] = t; }  /* in the order they run */
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo as = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkViewport vp = {0, SIDE, SIDE, -SIDE, 0, 1};  /* upside down, as the runtime has it for Metal */ VkRect2D sc = {{0, 0}, {SIDE, SIDE}};
    VkPipelineViewportStateCreateInfo vs = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, &vp, 1, &sc};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO}; rs.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0, VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState ba = {0}; ba.colorWriteMask = 15;
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0, 0, 0, 1, &ba};
    const VkFormat fmt = VK_FORMAT_R32G32B32A32_SFLOAT;
    VkPipelineRenderingCreateInfo pr = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, NULL, 0, 1, &fmt};
    VkGraphicsPipelineCreateInfo gp = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &pr, 0, 2 + object, st, &vi, &as, NULL, &vs, &rs, &ms, NULL, &cb, NULL, pl};
    VkPipeline pipe; CHECK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gp, NULL, &pipe));
    VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO}; VkCommandPool pool; CHECK(vkCreateCommandPool(dev, &cpi, NULL, &pool));
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cmd; CHECK(vkAllocateCommandBuffers(dev, &cai, &cmd));
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}; CHECK(vkBeginCommandBuffer(cmd, &bi));
    VkImageMemoryBarrier ib = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1, &ib);
    VkRenderingAttachmentInfo at = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, NULL, view, VK_IMAGE_LAYOUT_GENERAL};
    at.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; at.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    for (int i = 0; i < 4; ++i) at.clearValue.color.float32[i] = -9.0f;
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO, NULL, 0, sc, 1, 0, 1, &at};
    vkCmdBeginRendering(cmd, &ri);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    uint64_t pc[32] = {0}; for (int i = 0; i < 4; ++i) pc[i] = tables_at + (uint64_t)i % 3 * 65536;
    vkCmdPushConstants(cmd, pl, VK_SHADER_STAGE_ALL, 0, 256, pc);
    if (mesh) vkCmdDrawMeshTasksEXT(cmd, 1, 1, 1); else vkCmdDraw(cmd, 3, 1, 0, 0);
    vkCmdEndRendering(cmd);
    ib.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT; ib.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT; ib.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &ib);
    VkBufferImageCopy cp = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0}, {SIDE, SIDE, 1}};
    vkCmdCopyImageToBuffer(cmd, img, VK_IMAGE_LAYOUT_GENERAL, buf, 1, &cp);
    CHECK(vkEndCommandBuffer(cmd));
    VkSubmitInfo sub = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cmd, 0, NULL};
    VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}; VkFence fence; CHECK(vkCreateFence(dev, &fci, NULL, &fence));
    CHECK(vkQueueSubmit(queue, 1, &sub, fence)); CHECK(vkWaitForFences(dev, 1, &fence, VK_TRUE, 10000000000ull));
    FILE* f = fopen(argv[3], "wb"); fwrite(host, 1, IMAGE, f); fclose(f);
    return 0;
}
