/* Runs one translated kernel (AIR -> SPIR-V) on this PC's graphics card (Windows): kernels that need a SIMD-group of 32
 * lanes, which the software driver behind spv_exec.c does not have.
 *   gpu_exec <module.spv> <threads of a group> <groups> <memory.bin> <out.bin> <offset of buffer 0> [... of buffer 7]
 * The memory image is one buffer, written back to out.bin after the run; the kernel's own tables lie behind it.
 * WAVE: the size of a wave (64 by itself). GROUP_WORDS: the lengths of the kernel's threadgroup memory parameters in words,
 * "n0,n1,..." (metal_shaders.hpp kThreadgroupSpecBase). Exit code 3: no Vulkan device here. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#define CHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { fprintf(stderr, "%s = %d\n", #x, r_); return 1; } } while (0)
#define F(n) PFN_##n n = (PFN_##n)gpa(inst, #n)
int main(int argc, char** argv) {
    if (argc < 7) return 2;
    static uint32_t code[1 << 22];
    FILE* f = fopen(argv[1], "rb"); if (!f) return 2;
    const size_t words = fread(code, 4, sizeof(code) / 4, f); fclose(f);
    f = fopen(argv[4], "rb"); if (!f) return 2;
    fseek(f, 0, SEEK_END); const size_t image = (size_t)ftell(f); fseek(f, 0, SEEK_SET);
    const size_t table = (image + 65535) & ~(size_t)65535, total = table + 65536 +
        (2u << 20);  // the null buffer: 1 MiB, and behind it the place for writes that go nowhere
    HMODULE lib = LoadLibraryA("vulkan-1.dll"); if (!lib) { fprintf(stderr, "no Vulkan\n"); return 3; }
    PFN_vkGetInstanceProcAddr gpa = (PFN_vkGetInstanceProcAddr)GetProcAddress(lib, "vkGetInstanceProcAddr");
    VkInstance inst = NULL; F(vkCreateInstance);
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "gpu_exec", 1, NULL, 0, VK_API_VERSION_1_3};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    const VkResult made = vkCreateInstance(&ici, NULL, &inst);
    if (made == VK_ERROR_INCOMPATIBLE_DRIVER) { fprintf(stderr, "no Vulkan driver\n"); return 3; }
    CHECK(made);
    F(vkEnumeratePhysicalDevices); F(vkGetPhysicalDeviceFeatures2); F(vkCreateDevice); F(vkGetDeviceQueue); F(vkCreateBuffer); F(vkGetBufferMemoryRequirements);
    F(vkGetPhysicalDeviceMemoryProperties); F(vkAllocateMemory); F(vkBindBufferMemory); F(vkMapMemory); F(vkGetBufferDeviceAddress); F(vkCreateDescriptorSetLayout);
    F(vkCreatePipelineLayout); F(vkCreateShaderModule); F(vkCreateComputePipelines); F(vkCreateCommandPool); F(vkAllocateCommandBuffers); F(vkBeginCommandBuffer);
    F(vkCmdBindPipeline); F(vkCmdPushConstants); F(vkCmdDispatch); F(vkEndCommandBuffer); F(vkQueueSubmit); F(vkCreateFence); F(vkWaitForFences);
    uint32_t n = 1; VkPhysicalDevice pd = NULL; vkEnumeratePhysicalDevices(inst, &n, &pd); if (!pd) { fprintf(stderr, "no device\n"); return 3; }
    VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &f13};
    VkPhysicalDeviceVulkan11Features f11 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &f12};
    VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f11};
    vkGetPhysicalDeviceFeatures2(pd, &f2);
    const float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f2, 0, 1, &qci, 0, NULL, 0, NULL, NULL};
    VkDevice dev; CHECK(vkCreateDevice(pd, &dci, NULL, &dev));
    VkQueue queue; vkGetDeviceQueue(dev, 0, 0, &queue);
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, total, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT};
    VkBuffer buf; CHECK(vkCreateBuffer(dev, &bci, NULL, &buf));
    VkMemoryRequirements req; vkGetBufferMemoryRequirements(dev, buf, &req);
    VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    uint32_t type = 0; while (type < mp.memoryTypeCount && (!((req.memoryTypeBits >> type) & 1) || (mp.memoryTypes[type].propertyFlags & 14) != 14)) ++type;
    if (type == mp.memoryTypeCount) { type = 0; while (!((req.memoryTypeBits >> type) & 1) || (mp.memoryTypes[type].propertyFlags & 6) != 6) ++type; }
    VkMemoryAllocateFlagsInfo fl = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, NULL, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0};
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &fl, req.size, type};
    VkDeviceMemory mem; CHECK(vkAllocateMemory(dev, &mai, NULL, &mem)); CHECK(vkBindBufferMemory(dev, buf, mem, 0));
    uint8_t* host; CHECK(vkMapMemory(dev, mem, 0, VK_WHOLE_SIZE, 0, (void**)&host));
    memset(host, 0, total); if (fread(host, 1, image, f) != image) return 2; fclose(f);
    VkBufferDeviceAddressInfo ai = {VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, NULL, buf};
    const uint64_t base = vkGetBufferDeviceAddress(dev, &ai);
    if (base >> 40) { fprintf(stderr, "address 0x%llx is above 2^40\n", (unsigned long long)base); return 4; }
    VkDescriptorSetLayoutBinding tb[2] = {{0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 16, VK_SHADER_STAGE_ALL, NULL}, {1, VK_DESCRIPTOR_TYPE_SAMPLER, 16, VK_SHADER_STAGE_ALL, NULL}};
    VkDescriptorSetLayoutCreateInfo tables = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 2, tb};
    VkDescriptorSetLayout sl; CHECK(vkCreateDescriptorSetLayout(dev, &tables, NULL, &sl));
    VkPushConstantRange pcr = {VK_SHADER_STAGE_ALL, 0, 256};
    VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &sl, 1, &pcr};
    VkPipelineLayout pl; CHECK(vkCreatePipelineLayout(dev, &plci, NULL, &pl));
    VkShaderModuleCreateInfo smci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, words * 4, code};
    VkShaderModule sm; CHECK(vkCreateShaderModule(dev, &smci, NULL, &sm));
    uint32_t size[3 + 16] = {(uint32_t)atoi(argv[2]), 1, 1};
    VkSpecializationMapEntry me[3 + 16] = {{0, 0, 4}, {1, 4, 4}, {2, 8, 4}}; VkSpecializationInfo si = {3, me, 12, size};
    for (const char* g = getenv("GROUP_WORDS"); g && *g && si.mapEntryCount < 19; g = strchr(g, ',') ? strchr(g, ',') + 1 : NULL) {
        const uint32_t e = si.mapEntryCount++;
        size[e] = (uint32_t)atoi(g); me[e].constantID = 40 + e - 3; me[e].offset = e * 4; me[e].size = 4; si.dataSize += 4;
    }
    VkPipelineShaderStageRequiredSubgroupSizeCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO, NULL, getenv("WAVE") ? (uint32_t)atoi(getenv("WAVE")) : 64};
    VkComputePipelineCreateInfo cp = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0,
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, &rs, size[0] % rs.requiredSubgroupSize ? 0 : VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT, VK_SHADER_STAGE_COMPUTE_BIT, sm, "main", &si}, pl, 0, 0};
    VkPipeline pipe; CHECK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cp, NULL, &pipe));
    VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO}; VkCommandPool pool; CHECK(vkCreateCommandPool(dev, &cpi, NULL, &pool));
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cmd; CHECK(vkAllocateCommandBuffers(dev, &cai, &cmd));
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}; CHECK(vkBeginCommandBuffer(cmd, &bi));
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    uint64_t pc[32] = {0};
    for (int i = 0; i < 8 && 6 + i < argc; ++i) pc[5 + i] = base + strtoull(argv[6 + i], NULL, 0);
    pc[2] = base + table; pc[3] = base + table + 65536;
    vkCmdPushConstants(cmd, pl, VK_SHADER_STAGE_ALL, 0, 256, pc);
    vkCmdDispatch(cmd, (uint32_t)atoi(argv[3]), 1, 1);
    CHECK(vkEndCommandBuffer(cmd));
    VkSubmitInfo sub = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cmd, 0, NULL};
    VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}; VkFence fence; CHECK(vkCreateFence(dev, &fci, NULL, &fence));
    CHECK(vkQueueSubmit(queue, 1, &sub, fence)); CHECK(vkWaitForFences(dev, 1, &fence, VK_TRUE, 10000000000ull));
    f = fopen(argv[5], "wb"); fwrite(host, 1, image, f); fclose(f);
    return 0;
}
