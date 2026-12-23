/* Runs one translated kernel (AIR -> SPIR-V) on a Vulkan driver of this PC and prints what it wrote, one word a line.
 *   spv_exec <module.spv> <base | rounded | exact>
 * The kernel is ubo_three_ways of tests/test_msl/msl_test.cpp: constant [[buffer(0, 1, 2, 4)]], results in [[buffer(3)]].
 * Its buffers lie in one Vulkan buffer, at addresses that are multiples of 16 and not of 256. Set 2 holds the uniform blocks:
 * `rounded` binds them at the address rounded down to 256, `exact` at the address, as push_ubo_descriptors_locked does.
 * The translated code takes an address of 2^40 or more for a wild one (guard_addr) and a software driver's addresses are the
 * process's own, so the memory is mapped below that and given to the driver (VK_EXT_external_memory_host). */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <vulkan/vulkan.h>

#define CHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { fprintf(stderr, "%s = %d\n", #x, r_); return 1; } } while (0)
enum { kBytes = 1 << 20, kOut = 3, kResult = 13 * 4, kTable = 0x80000, kNull = 0x90000, kGridAt = 576 };
static const uint32_t kAt[8] = {0x1030, 0x5050, 0x9010, 0x20000, 0xD0F0, 0, 0, 0};

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    FILE* f = fopen(argv[1], "rb");
    if (!f) return 2;
    static uint32_t code[1 << 20];
    const size_t words = fread(code, 4, sizeof(code) / 4, f);
    fclose(f);
    const int blocks = strcmp(argv[2], "base") != 0, exact = strcmp(argv[2], "exact") == 0;

    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "spv_exec", 1, NULL, 0, VK_API_VERSION_1_3};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    VkInstance inst;
    CHECK(vkCreateInstance(&ici, NULL, &inst));
    uint32_t n = 1;
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    vkEnumeratePhysicalDevices(inst, &n, &pd);
    if (!pd) { fprintf(stderr, "no device\n"); return 1; }
    VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &f13};
    VkPhysicalDeviceVulkan11Features f11 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &f12};
    VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f11};
    vkGetPhysicalDeviceFeatures2(pd, &f2);
    f2.features.robustBufferAccess = VK_FALSE;
    const float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &prio};
    const char* ext[] = {"VK_KHR_push_descriptor", "VK_EXT_external_memory_host"};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f2, 0, 1, &qci, 0, NULL, 2, ext, NULL};
    VkDevice dev;
    CHECK(vkCreateDevice(pd, &dci, NULL, &dev));
    VkQueue queue;
    vkGetDeviceQueue(dev, 0, 0, &queue);

    uint8_t* host = mmap((void*)0x1000000000, kBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (host == MAP_FAILED) { fprintf(stderr, "no memory at a low address\n"); return 1; }
    const VkExternalMemoryHandleTypeFlagBits kind = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    VkExternalMemoryBufferCreateInfo emb = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, NULL, kind};
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &emb, 0, kBytes,
        VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT};
    VkBuffer buf;
    CHECK(vkCreateBuffer(dev, &bci, NULL, &buf));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(dev, buf, &req);
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    uint32_t type = 0;
    while (!((req.memoryTypeBits >> type) & 1) || (mp.memoryTypes[type].propertyFlags & 6) != 6) ++type;
    VkImportMemoryHostPointerInfoEXT imp = {VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, NULL, kind, host};
    VkMemoryAllocateFlagsInfo fl = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, &imp, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0};
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &fl, req.size, type};
    VkDeviceMemory mem;
    CHECK(vkAllocateMemory(dev, &mai, NULL, &mem));
    CHECK(vkBindBufferMemory(dev, buf, mem, 0));
    /* Every word a different number: a small float whose lowest bits are different too (they serve as indices). */
    uint32_t seed = 12345;
    for (uint32_t i = 0; i < kBytes / 4; ++i) {
        seed = seed * 1664525u + 1013904223u;
        const float v = (float)(seed >> 12) / 4096.0f - 100.0f;
        memcpy(host + i * 4, &v, 4);
    }
    memset(host + kAt[kOut], 0xAB, kResult * 4 + 64);
    memset(host + kTable, 0, kBytes - kTable);
    for (uint32_t i = 0; i < 3; ++i) memcpy(host + kTable + kGridAt + i * 4, &(uint32_t){1}, 4);
    VkBufferDeviceAddressInfo ai = {VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, NULL, buf};
    const uint64_t base = vkGetBufferDeviceAddress(dev, &ai);
    if ((base & 255) || base >> 40) { fprintf(stderr, "the buffer's address 0x%llx does not serve\n", (unsigned long long)base); return 1; }

    VkDescriptorSetLayoutBinding lb[16];
    for (uint32_t i = 0; i < 16; ++i) lb[i] = (VkDescriptorSetLayoutBinding){i, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_ALL, NULL};
    VkDescriptorSetLayoutCreateInfo none = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    /* Set 0: the tables of textures and samplers every module declares (this kernel reads none). */
    VkDescriptorSetLayoutBinding tb[2] = {{0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 16, VK_SHADER_STAGE_ALL, NULL},
                                          {1, VK_DESCRIPTOR_TYPE_SAMPLER, 16, VK_SHADER_STAGE_ALL, NULL}};
    VkDescriptorSetLayoutCreateInfo tables = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 2, tb};
    VkDescriptorSetLayoutCreateInfo push = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL,
        VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR, 16, lb};
    VkDescriptorSetLayout sl[3];
    CHECK(vkCreateDescriptorSetLayout(dev, &tables, NULL, &sl[0]));
    CHECK(vkCreateDescriptorSetLayout(dev, &none, NULL, &sl[1]));
    CHECK(vkCreateDescriptorSetLayout(dev, &push, NULL, &sl[2]));
    VkPushConstantRange pcr = {VK_SHADER_STAGE_ALL, 0, 256};
    VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 3, sl, 1, &pcr};
    VkPipelineLayout pl;
    CHECK(vkCreatePipelineLayout(dev, &plci, NULL, &pl));
    VkShaderModuleCreateInfo smci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, words * 4, code};
    VkShaderModule sm;
    CHECK(vkCreateShaderModule(dev, &smci, NULL, &sm));
    const uint32_t size[3] = {1, 1, 1};
    VkSpecializationMapEntry me[3] = {{0, 0, 4}, {1, 4, 4}, {2, 8, 4}};
    VkSpecializationInfo si = {3, me, 12, size};
    VkComputePipelineCreateInfo cp = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0,
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm, "main", &si}, pl, 0, 0};
    VkPipeline pipe;
    CHECK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cp, NULL, &pipe));

    VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    VkCommandPool pool;
    CHECK(vkCreateCommandPool(dev, &cpi, NULL, &pool));
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cmd;
    CHECK(vkAllocateCommandBuffers(dev, &cai, &cmd));
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    CHECK(vkBeginCommandBuffer(cmd, &bi));
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    uint64_t pc[32] = {0}; /* PushConstantsData: five table addresses, then bufs_a[8] */
    for (uint32_t i = 0; i < 5; ++i) pc[5 + i] = base + kAt[i];
    pc[2] = base + kTable;  /* cs_args_bda: the stage's table, here only the grid's size, which the kernel compares its id with */
    pc[3] = base + kNull;   /* null_bda: what a bad address reads */
    vkCmdPushConstants(cmd, pl, VK_SHADER_STAGE_ALL, 0, 256, pc);
    if (blocks) {
        PFN_vkCmdPushDescriptorSetKHR pushd = (PFN_vkCmdPushDescriptorSetKHR)vkGetDeviceProcAddr(dev, "vkCmdPushDescriptorSetKHR");
        VkDescriptorBufferInfo info[5];
        VkWriteDescriptorSet w[5];
        for (uint32_t i = 0; i < 5; ++i) {
            info[i] = (VkDescriptorBufferInfo){buf, exact ? kAt[i] : kAt[i] & ~255u, 65536};
            w[i] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, VK_NULL_HANDLE, i, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, NULL, &info[i], NULL};
        }
        pushd(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 2, 5, w);
    }
    vkCmdDispatch(cmd, 1, 1, 1);
    CHECK(vkEndCommandBuffer(cmd));
    VkSubmitInfo sub = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cmd, 0, NULL};
    CHECK(vkQueueSubmit(queue, 1, &sub, VK_NULL_HANDLE));
    CHECK(vkQueueWaitIdle(queue));
    for (uint32_t i = 0; i < kResult + 4; ++i) {
        uint32_t v;
        memcpy(&v, host + kAt[kOut] + i * 4, 4);
        float q;
        memcpy(&q, &v, 4);
        printf("out[%u].%c %08x %g\n", i / 4, "xyzw"[i % 4], v, q);
    }
    return 0;
}
