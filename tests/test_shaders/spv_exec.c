/* Runs one translated kernel (AIR -> SPIR-V) on a Vulkan driver of this PC and prints what it wrote, one word a line.
 *   spv_exec <module.spv> <base | rounded | exact> [memory.bin]
 * The kernel is ubo_three_ways of tests/test_msl/msl_test.cpp: constant [[buffer(0, 1, 2, 4)]], results in [[buffer(3)]].
 * Its buffers lie in one Vulkan buffer, at addresses that are multiples of 16 and not of 256. Set 2 holds the uniform blocks:
 * `rounded` binds them at the address rounded down to 256, `exact` at the address, as push_ubo_descriptors_locked does.
 * The translated code takes an address of 2^40 or more for a wild one (guard_addr) and a software driver's addresses are the
 * process's own, so the memory is mapped below that and given to the driver (VK_EXT_external_memory_host).
 * memory.bin: what the buffers hold instead of the numbers made here, from address 0x1000000000 on
 * (tests/test_msl/run_source_exec_test.py).
 *   spv_exec <vertex module.spv> base <memory.bin> <vertices>
 * A vertex function is run once a vertex, as points nobody rasterises, with the same buffers
 * (tests/test_shaders/joined_reads_exec_test.py).
 * From the environment, for a kernel (tests/test_shaders/grid_constant_exec_test.py): SPV_GROUP threads a group and SPV_GROUPS
 * groups, both along x (1 and 1 without them); SPV_GRID, the width of the dispatch's grid as the runtime writes it into the
 * kernel's arguments (0 = no grid; without it 1 x 1 x 1); SPV_SPEC3, the value of the specialization constant with SpecId 3
 * (not given to the pipeline without it). */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <vulkan/vulkan.h>

#define CHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { fprintf(stderr, "%s = %d\n", #x, r_); return 1; } } while (0)
#ifndef RESULT_WORDS
#define RESULT_WORDS (13 * 4)
#endif
enum { kBytes = 1 << 21, /* behind kNull lies the whole null buffer, 1 MiB, with the place for writes that go nowhere */ kOut = 3, kResult = RESULT_WORDS, kTable = 0x80000, kNull = 0x90000, kGridAt = 576 };
static const uint32_t kAt[8] = {0x1030, 0x5050, 0x9010, 0x20000, 0xD0F0, 0, 0, 0};

int main(int argc, char** argv) {
    if (argc < 3 || argc > 5) return 2;
    FILE* f = fopen(argv[1], "rb");
    if (!f) return 2;
    static uint32_t code[1 << 20];
    const size_t words = fread(code, 4, sizeof(code) / 4, f);
    fclose(f);
    int vertex = 0;  /* the module's execution model: OpEntryPoint Vertex */
    for (size_t i = 5; i < words && code[i] >> 16; i += code[i] >> 16) {
        if ((code[i] & 0xFFFF) == 15) { vertex = code[i + 1] == 0; break; }
    }
    const uint32_t vertices = argc == 5 ? (uint32_t)atoi(argv[4]) : 1;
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
    if (argc >= 4) {
        FILE* m = fopen(argv[3], "rb");
        if (!m || !fread(host, 1, kTable, m)) return 2;
        fclose(m);
    }
    memset(host + kAt[kOut], 0xAB, kResult * 4 + 64);
    memset(host + kTable, 0, kBytes - kTable);
    const char* env;
    uint32_t grid[3] = {1, 1, 1};
    if ((env = getenv("SPV_GRID")) != NULL) {
        grid[0] = (uint32_t)atoi(env);
        if (grid[0] == 0) grid[1] = grid[2] = 0;
    }
    memcpy(host + kTable + kGridAt, grid, sizeof(grid));
    const uint32_t group = (env = getenv("SPV_GROUP")) != NULL && atoi(env) > 0 ? (uint32_t)atoi(env) : 1;
    const uint32_t groups = (env = getenv("SPV_GROUPS")) != NULL && atoi(env) > 0 ? (uint32_t)atoi(env) : 1;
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
    const uint32_t spec3 = (env = getenv("SPV_SPEC3")) != NULL;
    const uint32_t size[4] = {group, 1, 1, spec3 ? (uint32_t)atoi(env) : 0};
    VkSpecializationMapEntry me[4] = {{0, 0, 4}, {1, 4, 4}, {2, 8, 4}, {3, 12, 4}};
    VkSpecializationInfo si = {3 + spec3, me, 12 + 4 * spec3, size};
    VkComputePipelineCreateInfo cp = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0,
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm, "main", &si}, pl, 0, 0};
    VkPipeline pipe;
    if (vertex) {
        VkPipelineShaderStageCreateInfo st = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, sm, "main", NULL};
        VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0, VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_FALSE};
        VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.rasterizerDiscardEnable = VK_TRUE;
        rs.lineWidth = 1.0f;
        VkPipelineRenderingCreateInfo rc = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        VkGraphicsPipelineCreateInfo gp = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &rc};
        gp.stageCount = 1;
        gp.pStages = &st;
        gp.pVertexInputState = &vi;
        gp.pInputAssemblyState = &ia;
        gp.pRasterizationState = &rs;
        gp.layout = pl;
        CHECK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gp, NULL, &pipe));
    } else {
        CHECK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cp, NULL, &pipe));
    }
    const VkPipelineBindPoint point = vertex ? VK_PIPELINE_BIND_POINT_GRAPHICS : VK_PIPELINE_BIND_POINT_COMPUTE;

    VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    VkCommandPool pool;
    CHECK(vkCreateCommandPool(dev, &cpi, NULL, &pool));
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cmd;
    CHECK(vkAllocateCommandBuffers(dev, &cai, &cmd));
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    CHECK(vkBeginCommandBuffer(cmd, &bi));
    vkCmdBindPipeline(cmd, point, pipe);
    uint64_t pc[32] = {0}; /* PushConstantsData: five table addresses, then bufs_a[8] */
    for (uint32_t i = 0; i < 5; ++i) pc[5 + i] = base + kAt[i];
    pc[0] = base + kTable;  /* vs_args_bda: a vertex function's table */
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
        pushd(cmd, point, pl, 2, 5, w);
    }
    if (vertex) {
        VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea.extent = (VkExtent2D){1, 1};
        ri.layerCount = 1;
        vkCmdBeginRendering(cmd, &ri);
        vkCmdDraw(cmd, vertices, 1, 0, 0);
        vkCmdEndRendering(cmd);
    } else {
        vkCmdDispatch(cmd, groups, 1, 1);
    }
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
