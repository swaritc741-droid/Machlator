/* Runs the two passes of MetalFX's spatial scaler (mtlfx_upscale.comp, mtlfx_rcas.comp) on a Vulkan driver of this PC, as
 * mtlfx::encode records them for a scaler without history.
 *   mtlfx_spatial_exec <upscale.spv> <rcas.spv> <texture w h> <content w h> <output w h> <output format: 8 or 16>
 * The content lies at the origin of a larger texture. What must hold: nothing from beyond the content gets into the
 * picture, plain colours come back as they were, every texel is written, and hardly one leaves the range of the input
 * around it: the sharpening keeps to that range in colours pressed by their brightness (for HDR), so in coloured noise a
 * channel of one texel in some hundreds goes past it. */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#define CHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { fprintf(stderr, "%s = %d\n", #x, r_); exit(1); } } while (0)

static VkPhysicalDevice pd;
static VkDevice dev;
static VkQueue queue;
static VkCommandPool cpool;
static const VkImageSubresourceRange whole = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

static VkDeviceMemory memory(VkMemoryRequirements req, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
        if (!(req.memoryTypeBits & (1u << i)) || (mp.memoryTypes[i].propertyFlags & want) != want) continue;
        const VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, req.size, i};
        VkDeviceMemory m;
        CHECK(vkAllocateMemory(dev, &mai, NULL, &m));
        return m;
    }
    exit(1);
}
static VkBuffer buffer(VkDeviceSize size, void** at) {
    const VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                    VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
    VkBuffer b;
    CHECK(vkCreateBuffer(dev, &bci, NULL, &b));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(dev, b, &req);
    VkDeviceMemory m = memory(req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    CHECK(vkBindBufferMemory(dev, b, m, 0));
    CHECK(vkMapMemory(dev, m, 0, VK_WHOLE_SIZE, 0, at));
    return b;
}
typedef struct { VkImage img; VkImageView view; } Image;
static Image image(uint32_t w, uint32_t h, VkFormat f) {
    const VkImageCreateInfo ii = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, f, {w, h, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT};
    Image i;
    CHECK(vkCreateImage(dev, &ii, NULL, &i.img));
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(dev, i.img, &req);
    CHECK(vkBindImageMemory(dev, i.img, memory(req, 0), 0));
    const VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, i.img, VK_IMAGE_VIEW_TYPE_2D_ARRAY, f, {0}, whole};
    CHECK(vkCreateImageView(dev, &vi, NULL, &i.view));
    return i;
}
typedef struct { VkDescriptorSet set; VkPipelineLayout layout; VkPipeline pipe; } Pass;
static Pass pass(const char* file, uint32_t sampled, uint32_t push, VkDescriptorImageInfo* infos) {
    static uint32_t code[1 << 16];
    FILE* f = fopen(file, "rb");
    if (!f) exit(2);
    const size_t words = fread(code, 4, sizeof(code) / 4, f);
    fclose(f);
    VkDescriptorSetLayoutBinding b[6];
    for (uint32_t i = 0; i <= sampled; ++i) b[i] = (VkDescriptorSetLayoutBinding){i, i < sampled ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
    const VkDescriptorSetLayoutCreateInfo dl = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, sampled + 1, b};
    VkDescriptorSetLayout dsl;
    CHECK(vkCreateDescriptorSetLayout(dev, &dl, NULL, &dsl));
    const VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, sampled}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1}};
    const VkDescriptorPoolCreateInfo dp = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 1, 2, ps};
    VkDescriptorPool pool;
    CHECK(vkCreateDescriptorPool(dev, &dp, NULL, &pool));
    Pass p;
    const VkDescriptorSetAllocateInfo da = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, pool, 1, &dsl};
    CHECK(vkAllocateDescriptorSets(dev, &da, &p.set));
    for (uint32_t i = 0; i <= sampled; ++i) {
        const VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, p.set, i, 0, 1, b[i].descriptorType, &infos[i], NULL, NULL};
        vkUpdateDescriptorSets(dev, 1, &w, 0, NULL);
    }
    const VkPushConstantRange range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, push};
    const VkPipelineLayoutCreateInfo pl = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &dsl, 1, &range};
    CHECK(vkCreatePipelineLayout(dev, &pl, NULL, &p.layout));
    const VkShaderModuleCreateInfo sm = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, words * 4, code};
    VkShaderModule cs;
    CHECK(vkCreateShaderModule(dev, &sm, NULL, &cs));
    const VkComputePipelineCreateInfo cp = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0,
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, cs, "main", NULL}, p.layout, VK_NULL_HANDLE, 0};
    CHECK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cp, NULL, &p.pipe));
    return p;
}
static float half(uint16_t h) {
    const int e = (h >> 10) & 31, m = h & 1023;
    const float v = e == 0 ? ldexpf((float)m, -24) : e == 31 ? (m ? NAN : INFINITY) : ldexpf((float)(m | 1024), e - 25);
    return h & 0x8000 ? -v : v;
}

int main(int argc, char** argv) {
    if (argc != 10) return 2;
    const int tw = atoi(argv[3]), th = atoi(argv[4]), cw = atoi(argv[5]), ch = atoi(argv[6]), ow = atoi(argv[7]), oh = atoi(argv[8]), bits = atoi(argv[9]);
    const VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "mtlfx_spatial", 1, NULL, 0, VK_API_VERSION_1_1};
    const VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    VkInstance inst;
    CHECK(vkCreateInstance(&ici, NULL, &inst));
    uint32_t n = 1;
    vkEnumeratePhysicalDevices(inst, &n, &pd);
    if (!pd) { fprintf(stderr, "no device\n"); return 1; }
    const float prio = 1.0f;
    const VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &prio};
    const VkPhysicalDeviceFeatures feat = {.shaderStorageImageWriteWithoutFormat = VK_TRUE};
    const VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &qci, 0, NULL, 0, NULL, &feat};
    CHECK(vkCreateDevice(pd, &dci, NULL, &dev));
    vkGetDeviceQueue(dev, 0, 0, &queue);
    const VkCommandPoolCreateInfo pi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    CHECK(vkCreateCommandPool(dev, &pi, NULL, &cpool));

    uint8_t *in, *out;
    const size_t texel = bits == 16 ? 8 : 4, bytes = (size_t)ow * oh * texel;
    VkBuffer from = buffer((VkDeviceSize)tw * th * 4, (void**)&in), to = buffer(bytes, (void**)&out);
    const Image color = image(tw, th, VK_FORMAT_R8G8B8A8_UNORM), h0 = image(ow, oh, VK_FORMAT_R16G16B16A16_SFLOAT), h1 = image(ow, oh, VK_FORMAT_R16G16B16A16_SFLOAT),
                dst = image(ow, oh, bits == 16 ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM);
    VkSamplerCreateInfo sc = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sc.addressModeU = sc.addressModeV = sc.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    VkSampler near, lin;
    CHECK(vkCreateSampler(dev, &sc, NULL, &near));
    sc.magFilter = sc.minFilter = VK_FILTER_LINEAR;
    CHECK(vkCreateSampler(dev, &sc, NULL, &lin));
    const VkImageLayout G = VK_IMAGE_LAYOUT_GENERAL;
    VkDescriptorImageInfo i1[6] = {{lin, color.view, G}, {near, color.view, G}, {near, color.view, G}, {lin, color.view, G}, {lin, h0.view, G}, {VK_NULL_HANDLE, h1.view, G}};
    VkDescriptorImageInfo i2[2] = {{near, h1.view, G}, {VK_NULL_HANDLE, dst.view, G}};
    const Pass up = pass(argv[1], 5, 80, i1), rcas = pass(argv[2], 1, 16, i2);

    const VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, cpool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    float* pic[2];
    for (int turn = 0; turn < 2; ++turn) {  // the second time with another colour beyond the content
        uint32_t noise = 1;
        for (int y = 0; y < th; ++y) {
            for (int x = 0; x < tw; ++x) {
                uint8_t* p = in + ((size_t)y * tw + x) * 4;
                static const uint8_t bars[8][3] = {{255, 255, 255}, {255, 255, 0}, {0, 255, 255}, {0, 255, 0}, {255, 0, 255}, {255, 0, 0}, {0, 0, 255}, {0, 0, 0}};
                noise = noise * 1664525u + 1013904223u;
                p[3] = 255;
                if (x >= cw || y >= ch) p[0] = turn ? 255 : 0, p[1] = turn ? 0 : 255, p[2] = turn ? 255 : 17;
                else if (y < ch / 3) memcpy(p, bars[x * 8 / cw], 3);
                else if (y < 2 * ch / 3) p[0] = (uint8_t)(x * 255 / cw), p[1] = (uint8_t)(y * 255 / ch), p[2] = (uint8_t)(255 - x * 255 / cw);
                else p[0] = (uint8_t)(noise >> 24), p[1] = (uint8_t)(noise >> 16), p[2] = (uint8_t)(noise >> 8);
            }
        }
        VkCommandBuffer cmd;
        CHECK(vkAllocateCommandBuffers(dev, &ai, &cmd));
        const VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        CHECK(vkBeginCommandBuffer(cmd, &bi));
        const VkImage all[4] = {color.img, h0.img, h1.img, dst.img};
        for (int i = 0; i < 4; ++i) {
            const VkImageMemoryBarrier mb = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0, VK_ACCESS_MEMORY_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, G, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, all[i], whole};
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &mb);
        }
        const VkClearColorValue unwritten = {.float32 = {0.3f, 0.3f, 0.3f, 0.0f}};
        vkCmdClearColorImage(cmd, dst.img, G, &unwritten, 1, &whole);
        const VkBufferImageCopy put = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {tw, th, 1}}, get = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {ow, oh, 1}};
        vkCmdCopyBufferToImage(cmd, from, color.img, G, 1, &put);
        const VkMemoryBarrier step = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
#define STEP() vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &step, 0, NULL, 0, NULL)
        STEP();
        /* UpscalePush: content, colour, motion, depth, reactive, output sizes, jitter, motion scale, then no history, no motion. */
        const float pc[20] = {(float)cw, (float)ch, (float)tw, (float)th, 1, 1, 1, 1, 1, 1, (float)ow, (float)oh, -0.0f, -0.0f, 1, 1, 0, 0, 0, 0};
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, up.pipe);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, up.layout, 0, 1, &up.set, 0, NULL);
        vkCmdPushConstants(cmd, up.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 80, pc);
        vkCmdDispatch(cmd, (ow + 7) / 8, (oh + 7) / 8, 1);
        STEP();
        const struct { int32_t w, h; float sharp, pad; } rc = {ow, oh, 0.80f, 0};
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, rcas.pipe);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, rcas.layout, 0, 1, &rcas.set, 0, NULL);
        vkCmdPushConstants(cmd, rcas.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, &rc);
        vkCmdDispatch(cmd, (ow + 7) / 8, (oh + 7) / 8, 1);
        STEP();
        vkCmdCopyImageToBuffer(cmd, dst.img, G, to, 1, &get);
        CHECK(vkEndCommandBuffer(cmd));
        const VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cmd};
        CHECK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
        CHECK(vkQueueWaitIdle(queue));
        pic[turn] = malloc((size_t)ow * oh * 16);
        for (size_t i = 0; i < (size_t)ow * oh * 4; ++i) pic[turn][i] = bits == 16 ? half(((uint16_t*)out)[i]) : out[i] / 255.0f;
    }

    size_t beyond = 0, unwritten = 0, outside = 0;
    float bar = 0, ramp = 0, over = 0;
    for (int y = 0; y < oh; ++y) {
        for (int x = 0; x < ow; ++x) {
            const float *a = pic[0] + ((size_t)y * ow + x) * 4, *b = pic[1] + ((size_t)y * ow + x) * 4;
            beyond += memcmp(a, b, 16) != 0;
            unwritten += a[3] != 1.0f;
            const double sx = (x + 0.5) * cw / ow, sy = (y + 0.5) * ch / oh;  /* where it lies in the input */
            const int ix = (int)sx, iy = (int)sy;
            for (int k = 0; k < 3; ++k) {
                int lo = 255, hi = 0, flat = 1, mid = 1;
                for (int j = -3; j <= 3; ++j) {
                    for (int i = -3; i <= 3; ++i) {
                        const int qx = ix + i < 0 ? 0 : ix + i >= cw ? cw - 1 : ix + i, qy = iy + j < 0 ? 0 : iy + j >= ch ? ch - 1 : iy + j;
                        const uint8_t* q = in + ((size_t)qy * tw + qx) * 4;
                        if (q[k] < lo) lo = q[k];
                        if (q[k] > hi) hi = q[k];
                        flat &= !memcmp(q, in + ((size_t)iy * tw + ix) * 4, 3);
                        mid &= qy >= ch / 3 && qy < 2 * ch / 3;
                    }
                }
                const float past = fmaxf(lo / 255.0f - a[k], a[k] - hi / 255.0f);
                if (past > over) over = past;
                outside += !(past <= 0.006f);  /* NaN counts */
                const float want = in[((size_t)iy * tw + ix) * 4 + k] / 255.0f;
                if (flat && fabsf(a[k] - want) > bar) bar = fabsf(a[k] - want);
                if (mid && fabsf(a[k] - want) > ramp) ramp = fabsf(a[k] - want);
            }
        }
    }
    printf("%dx%d of %dx%d -> %dx%d, %d bits: plain colours off by %.2f/255, ramps by %.2f/255; texels changed by what lies beyond the content %zu, unwritten %zu, outside the input's range %zu (by %.1f/255 at most)\n",
           cw, ch, tw, th, ow, oh, bits, bar * 255, ramp * 255, beyond, unwritten, outside, over * 255);
    const float step = 255.0f / cw > 255.0f / ch ? 255.0f / cw : 255.0f / ch;
    return bar * 255 > 1.01f || ramp * 255 > 2 + 1.5f * step || beyond || unwritten || outside * 200 > (size_t)ow * oh || over * 255 > 40;
}
