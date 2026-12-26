// Decodes random BC blocks with the runtime's shader (bcn_decode.comp, for GPUs without BC) and with the driver's own BC
// sampling, and compares every texel. run_bcn_exec_test.py builds and runs it in WSL on Mesa's software driver.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

static const uint32_t kSpv[] = {
#include "../../runtime/graphics/metal/shaders/bcn_decode.spv.inc"
};

enum { kBlocks = 256, kSize = kBlocks * 4 };  // blocks and texels on a side

struct Format {
    const char* name;
    uint32_t mode;  // bcn_decode.comp kMode*
    VkFormat bc, texels;
    uint32_t block_bytes, texel_bytes;
    // How far an 8-bit channel may be off. The formats up to BC5 leave the rounding of the palette to the decoder, and the
    // software driver interpolates single channels in 8-bit steps: between 4 and 241 it makes 192 of 193.6, the shader 194.
    int tolerance;
};
static const struct Format kFormats[] = {
    {"BC1", 1, VK_FORMAT_BC1_RGBA_UNORM_BLOCK, VK_FORMAT_R8G8B8A8_UNORM, 8, 4, 1},
    {"BC2", 2, VK_FORMAT_BC2_UNORM_BLOCK, VK_FORMAT_R8G8B8A8_UNORM, 16, 4, 1},
    {"BC3", 3, VK_FORMAT_BC3_UNORM_BLOCK, VK_FORMAT_R8G8B8A8_UNORM, 16, 4, 2},
    {"BC4 unorm", 4, VK_FORMAT_BC4_UNORM_BLOCK, VK_FORMAT_R8_UNORM, 8, 1, 2},
    {"BC4 snorm", 5, VK_FORMAT_BC4_SNORM_BLOCK, VK_FORMAT_R8_SNORM, 8, 1, 2},
    {"BC5 unorm", 6, VK_FORMAT_BC5_UNORM_BLOCK, VK_FORMAT_R8G8_UNORM, 16, 2, 2},
    {"BC5 snorm", 7, VK_FORMAT_BC5_SNORM_BLOCK, VK_FORMAT_R8G8_SNORM, 16, 2, 2},
    {"BC6H unsigned", 8, VK_FORMAT_BC6H_UFLOAT_BLOCK, VK_FORMAT_R16G16B16A16_SFLOAT, 16, 8, 0},
    {"BC6H signed", 9, VK_FORMAT_BC6H_SFLOAT_BLOCK, VK_FORMAT_R16G16B16A16_SFLOAT, 16, 8, 0},
    {"BC7", 10, VK_FORMAT_BC7_UNORM_BLOCK, VK_FORMAT_R8G8B8A8_UNORM, 16, 4, 0},
};

static VkPhysicalDevice g_phys;
static VkDevice g_dev;
static VkQueue g_queue;
static VkCommandBuffer g_cmd;

#define CHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { fprintf(stderr, "%s: %d\n", #x, r_); exit(2); } } while (0)

static uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(g_phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    }
    exit(2);
}

struct Buffer {
    VkBuffer buf;
    VkDeviceMemory mem;
    uint8_t* map;
    uint64_t addr;
};
static struct Buffer make_buffer(VkDeviceSize size) {
    struct Buffer b;
    VkBufferCreateInfo ci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    ci.size = size;
    ci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
               VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    CHECK(vkCreateBuffer(g_dev, &ci, NULL, &b.buf));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(g_dev, b.buf, &req);
    VkMemoryAllocateFlagsInfo fi = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
    fi.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &fi, req.size};
    ai.memoryTypeIndex = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    CHECK(vkAllocateMemory(g_dev, &ai, NULL, &b.mem));
    CHECK(vkBindBufferMemory(g_dev, b.buf, b.mem, 0));
    CHECK(vkMapMemory(g_dev, b.mem, 0, VK_WHOLE_SIZE, 0, (void**)&b.map));
    VkBufferDeviceAddressInfo da = {VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, NULL, b.buf};
    b.addr = vkGetBufferDeviceAddress(g_dev, &da);
    return b;
}
static void free_buffer(struct Buffer* b) {
    vkDestroyBuffer(g_dev, b->buf, NULL);
    vkFreeMemory(g_dev, b->mem, NULL);
}

struct Image {
    VkImage img;
    VkDeviceMemory mem;
};
static struct Image make_image(VkFormat f, VkImageUsageFlags usage) {
    struct Image im;
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = f;
    ci.extent = (VkExtent3D){kSize, kSize, 1};
    ci.mipLevels = ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = usage;
    CHECK(vkCreateImage(g_dev, &ci, NULL, &im.img));
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(g_dev, im.img, &req);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, req.size, memory_type(req.memoryTypeBits, 0)};
    CHECK(vkAllocateMemory(g_dev, &ai, NULL, &im.mem));
    CHECK(vkBindImageMemory(g_dev, im.img, im.mem, 0));
    return im;
}
static void free_image(struct Image* im) {
    vkDestroyImage(g_dev, im->img, NULL);
    vkFreeMemory(g_dev, im->mem, NULL);
}

// Everything before is done and visible to everything after; `img` (or none) becomes GENERAL.
static void barrier(VkImage img) {
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT,
                          VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
    VkImageMemoryBarrier ib = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    ib.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    ib.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ib.image = img;
    ib.subresourceRange = (VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(g_cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL,
                         img ? 1 : 0, &ib);
}

static uint32_t g_rng = 0x2A6D365Bu;
static uint32_t rnd(void) {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return g_rng;
}

// Random blocks, with the bits that choose the mode counted through so that every mode has its share.
static void fill(uint8_t* p, const struct Format* f) {
    for (uint32_t i = 0; i < kBlocks * kBlocks; ++i, p += f->block_bytes) {
        uint32_t w[4] = {rnd(), rnd(), rnd(), rnd()};
        if (f->mode == 10) {
            const uint32_t m = i % 9;  // 8: no mode bit, the reserved block
            w[0] = m == 8 ? w[0] & ~0xFFu : (w[0] & ~((2u << m) - 1u)) | (1u << m);
        } else if (f->mode == 8 || f->mode == 9) {
            w[0] = (w[0] & ~31u) | (i & 31u);
        } else if (i % 16 == 0) {
            w[0] = (w[0] & 0xFFFFu) * 0x10001u;  // equal ends of a colour block
            w[2] = (w[2] & 0xFFFFu) * 0x10001u;
        }
        memcpy(p, w, f->block_bytes);
    }
}

static int check(const struct Format* f, VkPipelineLayout layout, VkPipeline pipe) {
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(g_phys, f->bc, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT)) {
        printf("%-14s the driver here does not sample it: not compared\n", f->name);
        return 0;
    }
    const VkDeviceSize in = (VkDeviceSize)kBlocks * kBlocks * f->block_bytes, out = (VkDeviceSize)kSize * kSize * f->texel_bytes;
    struct Buffer src = make_buffer(in), ours = make_buffer(out), theirs = make_buffer(out);
    struct Image bc = make_image(f->bc, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    struct Image flat = make_image(f->texels, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    fill(src.map, f);
    memset(ours.map, 0xCD, out);

    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    CHECK(vkBeginCommandBuffer(g_cmd, &bi));
    barrier(bc.img);
    barrier(flat.img);
    const VkImageSubresourceLayers sub = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    VkBufferImageCopy copy = {0, 0, 0, sub, {0, 0, 0}, {kSize, kSize, 1}};
    vkCmdCopyBufferToImage(g_cmd, src.buf, bc.img, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
    barrier(VK_NULL_HANDLE);
    VkImageBlit blit = {sub, {{0, 0, 0}, {kSize, kSize, 1}}, sub, {{0, 0, 0}, {kSize, kSize, 1}}};
    vkCmdBlitImage(g_cmd, bc.img, VK_IMAGE_LAYOUT_GENERAL, flat.img, VK_IMAGE_LAYOUT_GENERAL, 1, &blit, VK_FILTER_NEAREST);
    barrier(VK_NULL_HANDLE);
    vkCmdCopyImageToBuffer(g_cmd, flat.img, VK_IMAGE_LAYOUT_GENERAL, theirs.buf, 1, &copy);

    const struct {
        uint64_t src, dst;
        uint32_t src_row, src_slice, dst_row, dst_slice, blocks_x, blocks_y, mode, pad;
    } push = {src.addr, ours.addr, kBlocks * f->block_bytes, 0, kSize * f->texel_bytes, 0, kBlocks, kBlocks, f->mode, 0};
    vkCmdBindPipeline(g_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    vkCmdPushConstants(g_cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    vkCmdDispatch(g_cmd, kBlocks / 8, kBlocks / 8, 1);
    barrier(VK_NULL_HANDLE);
    CHECK(vkEndCommandBuffer(g_cmd));
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &g_cmd;
    CHECK(vkQueueSubmit(g_queue, 1, &si, VK_NULL_HANDLE));
    CHECK(vkQueueWaitIdle(g_queue));

    const int is_signed = f->texels == VK_FORMAT_R8_SNORM || f->texels == VK_FORMAT_R8G8_SNORM;
    uint64_t wrong = 0, near = 0;
    const uint32_t step = f->texel_bytes == 8 ? 2 : 1;
    for (uint64_t i = 0; i < out; i += step) {
        int a, b;
        if (step == 2) {
            uint16_t x, y;
            memcpy(&x, ours.map + i, 2);
            memcpy(&y, theirs.map + i, 2);
            a = (x & 0x7FFF) == 0 ? 0 : x;  // 0 and -0 are one value
            b = (y & 0x7FFF) == 0 ? 0 : y;
        } else if (is_signed) {
            a = (int8_t)ours.map[i] < -127 ? -127 : (int8_t)ours.map[i];
            b = (int8_t)theirs.map[i] < -127 ? -127 : (int8_t)theirs.map[i];
        } else {
            a = ours.map[i];
            b = theirs.map[i];
        }
        const int d = abs(a - b);
        if (d && d <= f->tolerance) ++near;
        if (d <= f->tolerance) continue;
        if (wrong++ < 4) {
            const uint64_t texel = i / f->texel_bytes, x = texel % kSize, y = texel / kSize;
            const uint64_t block = y / 4 * kBlocks + x / 4;
            uint32_t w[4] = {0};
            memcpy(w, src.map + block * f->block_bytes, f->block_bytes);
            printf("  block %llu (%08x %08x %08x %08x) texel %u,%u channel %u: 0x%x, the driver 0x%x\n",
                   (unsigned long long)block, w[0], w[1], w[2], w[3], (unsigned)(x % 4), (unsigned)(y % 4),
                   (unsigned)(i % f->texel_bytes / step), a, b);
        }
    }
    printf("%-14s %u blocks, %llu channel values: %llu differ, %llu within %d\n", f->name, kBlocks * kBlocks,
           (unsigned long long)(out / step), (unsigned long long)wrong, (unsigned long long)near, f->tolerance);
    free_image(&bc);
    free_image(&flat);
    free_buffer(&src);
    free_buffer(&ours);
    free_buffer(&theirs);
    return wrong != 0;
}

int main(void) {
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_2;
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    VkInstance inst;
    CHECK(vkCreateInstance(&ici, NULL, &inst));
    uint32_t n = 1;
    VkResult r = vkEnumeratePhysicalDevices(inst, &n, &g_phys);
    if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || n == 0) return 2;
    VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    f12.bufferDeviceAddress = VK_TRUE;
    VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f12};
    f2.features.shaderInt64 = VK_TRUE;
    f2.features.textureCompressionBC = VK_TRUE;
    const float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f2};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    CHECK(vkCreateDevice(g_phys, &dci, NULL, &g_dev));
    vkGetDeviceQueue(g_dev, 0, 0, &g_queue);
    VkCommandPoolCreateInfo cpci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0};
    VkCommandPool pool;
    CHECK(vkCreateCommandPool(g_dev, &cpci, NULL, &pool));
    VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    CHECK(vkAllocateCommandBuffers(g_dev, &cbai, &g_cmd));

    VkPushConstantRange range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 48};
    VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 0, NULL, 1, &range};
    VkPipelineLayout layout;
    CHECK(vkCreatePipelineLayout(g_dev, &plci, NULL, &layout));
    VkShaderModuleCreateInfo smci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(kSpv), kSpv};
    VkShaderModule mod;
    CHECK(vkCreateShaderModule(g_dev, &smci, NULL, &mod));
    VkComputePipelineCreateInfo pci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    pci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    pci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pci.stage.module = mod;
    pci.stage.pName = "main";
    pci.layout = layout;
    VkPipeline pipe;
    CHECK(vkCreateComputePipelines(g_dev, VK_NULL_HANDLE, 1, &pci, NULL, &pipe));

    int bad = 0;
    for (size_t i = 0; i < sizeof(kFormats) / sizeof(kFormats[0]); ++i) bad += check(&kFormats[i], layout, pipe);
    printf(bad ? "FAILED: %d formats\n" : "PASSED\n", bad);
    return bad ? 1 : 0;
}
