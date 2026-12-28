// Decodes random BC blocks with the runtime's shader (bcn_decode.comp, for GPUs without BC) and with the driver's own BC
// sampling, and compares every texel. Then the blocks it makes instead of texels (bcn_small.glsl): EAC of BC4 and BC5, ASTC HDR of
// BC6H, read by decoders written here from the specification (the software driver samples neither) and held against the picture
// the BC blocks are of. run_bcn_exec_test.py builds and runs it in WSL on Mesa's software driver.
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

static const uint32_t kSpv[] = {
#include "../../runtime/graphics/metal/shaders/bcn_decode.spv.inc"
};

static const uint32_t kSmallSpv[] = {
#include "../../runtime/graphics/metal/shaders/bcn_small.spv.inc"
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

// --- blocks made of blocks ---

// Runs `pipe` over `src`. `out_row`: bytes between the rows it writes.
static void remake(VkPipelineLayout layout, VkPipeline pipe, uint32_t mode, uint32_t in_block, uint32_t out_row, struct Buffer* src,
                   struct Buffer* out) {
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    CHECK(vkBeginCommandBuffer(g_cmd, &bi));
    const struct {
        uint64_t src, dst;
        uint32_t src_row, src_slice, dst_row, dst_slice, blocks_x, blocks_y, mode, pad;
    } push = {src->addr, out->addr, kBlocks * in_block, 0, out_row, 0, kBlocks, kBlocks, mode, 0};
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
}

// What the test pictures show, 0..1, in bands of 256 rows: slopes, waves with fine grain, black and white shapes, noise.
enum { kBands = 4 };
static const char* const kBandNames[kBands] = {"slopes", "waves", "masks", "noise"};
static float picture(uint32_t x, uint32_t y, uint32_t channel) {
    const float u = (float)x / kSize, v = (float)(y % 256) / 256;
    switch (y / 256) {
        case 0: return 0.5f + 0.5f * sinf(3.0f * u + 2.0f * v + (float)channel * 1.3f);
        case 1: return 0.5f + 0.3f * sinf(40.0f * u + (float)channel) * cosf(25.0f * v) + 0.06f * sinf(700.0f * u) * sinf(300.0f * v);
        case 2: return ((x / 37 + y / 23 + channel) & 1) ? 1.0f : 0.0f;
        default: return (float)((x * 73856093u ^ y * 19349663u ^ channel * 83492791u) % 1021) / 1020.0f;
    }
}

struct Error {
    double sum, most;
    uint64_t n;
};
static void count(struct Error* e, double d) {
    d = fabs(d);
    e->sum += d * d;
    if (d > e->most) e->most = d;
    ++e->n;
}
static double decibels(const struct Error* e, double range) { return 10 * log10(range * range * (double)e->n / (e->sum + 1e-12)); }

// One BC4 channel of a block: the extremes as ends, the eight colours between them; `v`: the sixteen values it stands for (0..1 or
// -1..1).
static void bc4_block(const float* in, int is_signed, uint8_t* out, float* v) {
    const float top = is_signed ? 127.0f : 255.0f;
    int lo = 1000, hi = -1000, q[16];
    for (int i = 0; i < 16; ++i) {
        q[i] = (int)lrintf((is_signed ? in[i] * 2 - 1 : in[i]) * top);
        if (q[i] < lo) lo = q[i];
        if (q[i] > hi) hi = q[i];
    }
    uint64_t bits = 0;
    for (int i = 0; i < 16; ++i) {
        const int k = hi == lo ? 0 : (int)lrintf((float)(hi - q[i]) * 7 / (float)(hi - lo));  // 0 = hi, 7 = lo
        v[i] = (float)((7 - k) * hi + k * lo) / 7 / top;
        bits |= (uint64_t)(k == 0 ? 0 : k == 7 ? 1 : k + 1) << (3 * i);
    }
    out[0] = (uint8_t)hi;
    out[1] = (uint8_t)lo;
    memcpy(out + 2, &bits, 6);
}

// EAC, one channel, as in the specification: the eight bytes are one number, the first the highest; the texels go down the
// columns.
static int eac_value(const uint8_t* b, uint32_t x, uint32_t y, int is_signed) {
    static const int tables[16][8] = {
        {-3, -6, -9, -15, 2, 5, 8, 14}, {-3, -7, -10, -13, 2, 6, 9, 12}, {-2, -5, -8, -13, 1, 4, 7, 12}, {-2, -4, -6, -13, 1, 3, 5, 12},
        {-3, -6, -8, -12, 2, 5, 7, 11}, {-3, -7, -9, -11, 2, 6, 8, 10},  {-4, -7, -8, -11, 3, 6, 7, 10}, {-3, -5, -8, -11, 2, 4, 7, 10},
        {-2, -6, -8, -10, 1, 5, 7, 9},  {-2, -5, -8, -10, 1, 4, 7, 9},   {-2, -4, -8, -10, 1, 3, 7, 9},  {-2, -5, -7, -10, 1, 4, 6, 9},
        {-3, -4, -7, -10, 2, 3, 6, 9},  {-1, -2, -3, -10, 0, 1, 2, 9},   {-4, -6, -8, -9, 3, 5, 7, 8},   {-3, -5, -7, -9, 2, 4, 6, 8}};
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v = v << 8 | b[i];
    const int modifier = tables[v >> 48 & 15][v >> (45 - 3 * (x * 4 + y)) & 7], multiplier = (int)(v >> 52 & 15);
    int base = (int)(v >> 56);
    if (is_signed) {
        base = base >= 128 ? base - 256 : base;
        if (base < -127) base = -127;
    }
    const int r = base * 8 + (is_signed ? 0 : 4) + modifier * (multiplier ? multiplier * 8 : 1);
    const int top = is_signed ? 1023 : 2047, bottom = is_signed ? -1023 : 0;
    return r < bottom ? bottom : r > top ? top : r;
}

static int check_eac(VkPipelineLayout layout, VkPipeline small) {
    // The specification's two examples: base 103, table 13, index 3 at texel b, multiplier 2 and 0.
    const uint8_t example[2][8] = {{103, 0x2D, 0x0C, 0, 0, 0, 0, 0}, {103, 0x0D, 0x0C, 0, 0, 0, 0, 0}};
    int bad = 0;
    if (eac_value(example[0], 0, 1, 0) != 668 || eac_value(example[1], 0, 1, 0) != 818) {
        printf("EAC: the decoder here is wrong: %d and %d\n", eac_value(example[0], 0, 1, 0), eac_value(example[1], 0, 1, 0));
        ++bad;
    }
    static const struct {
        const char* name;
        uint32_t mode, channels;
        int is_signed;
    } kinds[] = {{"BC4 -> EAC R11", 4, 1, 0}, {"BC4 snorm -> EAC R11", 5, 1, 1}, {"BC5 -> EAC RG11", 6, 2, 0}, {"BC5 snorm -> EAC RG11", 7, 2, 1}};
    static const double least[kBands] = {54, 40, 70, 30};  // dB; black and white have to be exact
    static float want[kSize * kSize * 2];
    for (size_t k = 0; k < sizeof(kinds) / sizeof(kinds[0]); ++k) {
        const uint32_t nc = kinds[k].channels, bytes = nc * 8;
        const int is_signed = kinds[k].is_signed;
        struct Buffer src = make_buffer((VkDeviceSize)kBlocks * kBlocks * bytes), blocks = make_buffer((VkDeviceSize)kBlocks * kBlocks * bytes);
        for (uint32_t b = 0; b < kBlocks * kBlocks; ++b) {
            for (uint32_t c = 0; c < nc; ++c) {
                float in[16], v[16];
                const uint32_t x = b % kBlocks * 4, y = b / kBlocks * 4;
                for (uint32_t i = 0; i < 16; ++i) in[i] = picture(x + i % 4, y + i / 4, c);
                bc4_block(in, is_signed, src.map + (size_t)b * bytes + c * 8, v);
                for (uint32_t i = 0; i < 16; ++i) want[((y + i / 4) * kSize + x + i % 4) * nc + c] = v[i];
            }
        }
        remake(layout, small, kinds[k].mode, bytes, kBlocks * bytes, &src, &blocks);
        struct Error e[kBands] = {{0}};
        for (uint32_t y = 0; y < kSize; ++y) {
            for (uint32_t x = 0; x < kSize; ++x) {
                for (uint32_t c = 0; c < nc; ++c) {
                    const int v = eac_value(blocks.map + ((size_t)(y / 4) * kBlocks + x / 4) * bytes + c * 8, x % 4, y % 4, is_signed);
                    count(&e[y / 256], (double)v / (is_signed ? 1023 : 2047) - want[(y * kSize + x) * nc + c]);
                }
            }
        }
        printf("%-22s", kinds[k].name);
        int wrong = 0;
        for (int b = 0; b < kBands; ++b) {
            const double db = decibels(&e[b], is_signed ? 2 : 1);
            printf(" %s %.1f dB (at most %.4f off)%s", kBandNames[b], db, e[b].most, b + 1 < kBands ? "," : "\n");
            wrong |= db < least[b];
        }
        if (wrong) printf("  worse than %.0f / %.0f / %.0f / %.0f dB\n", least[0], least[1], least[2], least[3]);
        bad += wrong;
        free_buffer(&src);
        free_buffer(&blocks);
    }
    return bad;
}

// --- ASTC HDR: a decoder of what the shader writes, step by step as in the specification ---
static uint32_t block_bits(const uint8_t* b, uint32_t at, uint32_t n) {
    uint32_t v = 0;
    for (uint32_t i = 0; i < n; ++i) v |= (uint32_t)(b[(at + i) / 8] >> ((at + i) % 8) & 1) << i;
    return v;
}
static int sign_extend(int v, int bits) { return (v ^ 1 << (bits - 1)) - (1 << (bits - 1)); }
static int clamp12(int v) { return v < 0 ? 0 : v > 0xFFF ? 0xFFF : v; }

// Half floats, 3 a texel; 0 = a block of a kind the shader has no business writing.
static int astc_hdr_block(const uint8_t* b, uint16_t out[16][3]) {
    const uint32_t mode = block_bits(b, 0, 11);
    if ((mode & 0x1FF) == 0x1FC) {
        if (block_bits(b, 0, 12) != 0xFFC || block_bits(b, 12, 26) != 0x3FFFFFF || block_bits(b, 38, 26) != 0x3FFFFFF) return 0;
        for (int i = 0; i < 16; ++i) {
            for (uint32_t c = 0; c < 3; ++c) out[i][c] = (uint16_t)block_bits(b, 64 + 16 * c, 16);
        }
        return block_bits(b, 112, 16) == 0x3C00;
    }
    // Block mode with its low two bits not 0: R0 = bit 4, R1 = bit 0, R2 = bit 1, A = bits 5-6, B = bits 7-8, H = bit 9, D = bit 10.
    if (!(mode & 3) || (mode & 12)) return 0;  // of these the first layout: width B + 4, height A + 2
    const uint32_t range = (mode >> 4 & 1) | (mode & 1) << 1 | (mode >> 1 & 1) << 2;
    if ((mode >> 7 & 3) != 0 || (mode >> 5 & 3) != 2 || !(mode >> 9 & 1) || (mode >> 10 & 1) || range != 3) return 0;  // 4x4 of 0..11
    if (block_bits(b, 11, 2) != 0 || block_bits(b, 13, 4) != 11) return 0;  // one partition, HDR RGB direct
    // Colour bits: 128 - 17 - 58 = 53 for 6 values, so they have 8 bits each.
    int v[6];
    for (uint32_t i = 0; i < 6; ++i) v[i] = (int)block_bits(b, 17 + 8 * i, 8);
    int e0[3], e1[3];
    const int major = (v[4] & 0x80) >> 7 | (v[5] & 0x80) >> 6;
    if (major == 3) {
        e0[0] = v[0] << 4, e0[1] = v[2] << 4, e0[2] = (v[4] & 0x7F) << 5;
        e1[0] = v[1] << 4, e1[1] = v[3] << 4, e1[2] = (v[5] & 0x7F) << 5;
    } else {
        const int m = (v[1] & 0x80) >> 7 | (v[2] & 0x80) >> 6 | (v[3] & 0x80) >> 5;
        int va = v[0] | (v[1] & 0x40) << 2, vb0 = v[2] & 0x3F, vb1 = v[3] & 0x3F, vc = v[1] & 0x3F;
        static const int dbits[8] = {7, 6, 7, 6, 5, 6, 5, 6};
        int vd0 = sign_extend(v[4] & ((1 << dbits[m]) - 1), dbits[m]), vd1 = sign_extend(v[5] & ((1 << dbits[m]) - 1), dbits[m]);
        const int x0 = v[2] >> 6 & 1, x1 = v[3] >> 6 & 1, x2 = v[4] >> 6 & 1, x3 = v[5] >> 6 & 1, x4 = v[4] >> 5 & 1, x5 = v[5] >> 5 & 1;
        const int ohm = 1 << m;
        if (ohm & 0xA4) va |= x0 << 9;
        if (ohm & 0x08) va |= x2 << 9;
        if (ohm & 0x50) va |= x4 << 9;
        if (ohm & 0x50) va |= x5 << 10;
        if (ohm & 0xA0) va |= x1 << 10;
        if (ohm & 0xC0) va |= x2 << 11;
        if (ohm & 0x04) vc |= x1 << 6;
        if (ohm & 0xE8) vc |= x3 << 6;
        if (ohm & 0x20) vc |= x2 << 7;
        if (ohm & 0x5B) vb0 |= x0 << 6;
        if (ohm & 0x5B) vb1 |= x1 << 6;
        if (ohm & 0x12) vb0 |= x2 << 7;
        if (ohm & 0x12) vb1 |= x3 << 7;
        const int unit = 1 << ((m >> 1) ^ 3);
        va *= unit, vb0 *= unit, vb1 *= unit, vc *= unit, vd0 *= unit, vd1 *= unit;
        e1[0] = clamp12(va), e1[1] = clamp12(va - vb0), e1[2] = clamp12(va - vb1);
        e0[0] = clamp12(va - vc), e0[1] = clamp12(va - vb0 - vc - vd0), e0[2] = clamp12(va - vb1 - vc - vd1);
        if (major) {
            int s = e0[0];
            e0[0] = e0[major], e0[major] = s;
            s = e1[0], e1[0] = e1[major], e1[major] = s;
        }
    }
    // Weights: the sequence starts at bit 127 and goes down; five at a time share the 8 bits of their trits.
    uint8_t turned[16];
    for (int i = 0; i < 16; ++i) {
        turned[i] = 0;
        for (int k = 0; k < 8; ++k) turned[i] |= (uint8_t)((b[15 - i] >> k & 1) << (7 - k));
    }
    int w[20];
    for (uint32_t g = 0; g < 4; ++g) {
        const uint32_t at = g * 18, whole = g < 3;
        const uint32_t m0 = block_bits(turned, at, 2), t01 = block_bits(turned, at + 2, 2);
        uint32_t m[5] = {m0, 0, 0, 0, 0}, T = t01, t[5];
        if (whole) {
            m[1] = block_bits(turned, at + 4, 2), T |= block_bits(turned, at + 6, 2) << 2;
            m[2] = block_bits(turned, at + 8, 2), T |= block_bits(turned, at + 10, 1) << 4;
            m[3] = block_bits(turned, at + 11, 2), T |= block_bits(turned, at + 13, 2) << 5;
            m[4] = block_bits(turned, at + 15, 2), T |= block_bits(turned, at + 17, 1) << 7;
        }
        uint32_t C;
        if ((T >> 2 & 7) == 7) {
            C = (T >> 5 & 7) << 2 | (T & 3), t[4] = t[3] = 2;
        } else {
            C = T & 0x1F;
            if ((T >> 5 & 3) == 3) t[4] = 2, t[3] = T >> 7 & 1;
            else t[4] = T >> 7 & 1, t[3] = T >> 5 & 3;
        }
        if ((C & 3) == 3) t[2] = 2, t[1] = C >> 4 & 1, t[0] = (C >> 3 & 1) << 1 | ((C >> 2 & 1) & ~(C >> 3 & 1));
        else if ((C >> 2 & 3) == 3) t[2] = 2, t[1] = 2, t[0] = C & 3;
        else t[2] = C >> 4 & 1, t[1] = C >> 2 & 3, t[0] = (C >> 1 & 1) << 1 | ((C & 1) & ~(C >> 1 & 1));
        for (uint32_t i = 0; i < 5; ++i) {
            const int a = m[i] & 1 ? 0x7F : 0, hb = m[i] >> 1 & 1;
            int u = (int)t[i] * 23 + (hb ? 0x45 : 0);
            u ^= a;
            u = (a & 0x20) | u >> 2;
            w[g * 5 + i] = u > 32 ? u + 1 : u;
        }
    }
    for (int i = 0; i < 16; ++i) {
        for (int c = 0; c < 3; ++c) {
            const int C = ((e0[c] << 4) * (64 - w[i]) + (e1[c] << 4) * w[i] + 32) >> 6;
            const int E = (C & 0xF800) >> 11, M = C & 0x7FF;
            const int Mt = M < 512 ? 3 * M : M >= 1536 ? 5 * M - 2048 : 4 * M - 512;
            const int half = (E << 10) + (Mt >> 3);
            out[i][c] = (uint16_t)(half >= 0x7C00 ? 0x7BFF : half);
        }
    }
    return 1;
}

static double of_half(uint16_t h) { return h >> 10 ? ldexp(1.0 + (h & 1023) / 1024.0, (h >> 10) - 15) : ldexp(h & 1023, -24); }
static uint16_t to_half(double v) {
    if (v <= 0) return 0;
    int e;
    const double m = frexp(v, &e);  // 0.5..1
    if (e < -13) return (uint16_t)lrint(ldexp(v, 24));
    if (e > 16) return 0x7BFF;
    const long h = ((long)(e + 14) << 10) + lrint((m * 2 - 1) * 1024);
    return (uint16_t)(h > 0x7BFF ? 0x7BFF : h);
}

// Light over 16 stops, in bands: a sky with a sun, waves with grain, lamps against the dark, colours of one channel.
static const char* const kHdrNames[kBands] = {"sky", "waves", "lamps", "colours"};
static double light(uint32_t x, uint32_t y, uint32_t c) {
    const double u = (double)x / kSize, v = (double)(y % 256) / 256;
    static const double tint[3] = {0.5, 0.7, 1.0};
    switch (y / 256) {
        case 0: {
            const double d = hypot(u - 0.3, (v - 0.4) / 4);
            return tint[c] * (0.2 + v) + 3000.0 * exp(-d * 90) * (1.2 - 0.2 * c) + 2 * exp(-d * 6);
        }
        case 1: return tint[c] * pow(2.0, 3 * sin(30 * u + c * 0.2) * cos(9 * v) + 0.3 * sin(900 * u) * sin(500 * v));
        case 2: return (x / 29 + y / 31) % 5 == 0 ? 400.0 * (1 + 0.1 * c) : 0.01 * (1 + u);
        default: return (x / 256 % 3) == c ? 1 + 20 * u : 0.02 + 0.5 * v;
    }
}

static int check_hdr(VkPipelineLayout layout, VkPipeline pipe, VkPipeline small) {
    struct Buffer src = make_buffer((VkDeviceSize)kBlocks * kBlocks * 16), blocks = make_buffer((VkDeviceSize)kBlocks * kBlocks * 16);
    struct Buffer texels = make_buffer((VkDeviceSize)kSize * kSize * 8);
    // One subset, ends of 10 bits, 16 levels (the mode of bits 00011).
    for (uint32_t b = 0; b < kBlocks * kBlocks; ++b) {
        const uint32_t x = b % kBlocks * 4, y = b / kBlocks * 4;
        uint16_t h[16][3];
        uint32_t lo = 0, hi = 0;
        for (uint32_t i = 0; i < 16; ++i) {
            for (uint32_t c = 0; c < 3; ++c) h[i][c] = to_half(light(x + i % 4, y + i / 4, c));
            const uint32_t s = h[i][0] + h[i][1] + h[i][2];
            if (s < (uint32_t)(h[lo][0] + h[lo][1] + h[lo][2])) lo = i;
            if (s > (uint32_t)(h[hi][0] + h[hi][1] + h[hi][2])) hi = i;
        }
        uint32_t q[2][3], idx[16];
        for (uint32_t c = 0; c < 3; ++c) {
            q[0][c] = h[lo][c] * 64u / 31 >> 6;
            q[1][c] = h[hi][c] * 64u / 31 >> 6;
        }
        for (int again = 0; again < 2; ++again) {
            static const int weights[16] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};
            for (uint32_t i = 0; i < 16; ++i) {
                double least = 1e18;
                for (uint32_t k = 0; k < 16; ++k) {
                    double d = 0;
                    for (uint32_t c = 0; c < 3; ++c) {
                        const int u0 = q[0][c] == 0 ? 0 : q[0][c] == 1023 ? 0xFFFF : (int)((q[0][c] << 15) + 0x4000) >> 9;
                        const int u1 = q[1][c] == 0 ? 0 : q[1][c] == 1023 ? 0xFFFF : (int)((q[1][c] << 15) + 0x4000) >> 9;
                        const int f = ((u0 * (64 - weights[k]) + u1 * weights[k] + 32) >> 6) * 31 >> 6;
                        d += (double)(f - h[i][c]) * (f - h[i][c]);
                    }
                    if (d < least) least = d, idx[i] = k;
                }
            }
            if (idx[0] < 8) break;  // the first index has three bits
            for (uint32_t c = 0; c < 3; ++c) {
                const uint32_t s = q[0][c];
                q[0][c] = q[1][c], q[1][c] = s;
            }
        }
        uint8_t out[16] = {0};
        uint32_t at = 0;
#define PUT(v, n) for (uint32_t i_ = 0; i_ < (n); ++i_, ++at) out[at / 8] |= (uint8_t)(((v) >> i_ & 1u) << (at % 8))
        PUT(3u, 5);
        for (uint32_t e = 0; e < 2; ++e) for (uint32_t c = 0; c < 3; ++c) PUT(q[e][c], 10);
        for (uint32_t i = 0; i < 16; ++i) PUT(idx[i], i ? 4u : 3u);
#undef PUT
        memcpy(src.map + (size_t)b * 16, out, 16);
    }
    int bad = 0;
    for (int random = 0; random < 2; ++random) {  // the second time blocks of every mode, which are no picture
        if (random) fill(src.map, &kFormats[7]);
        remake(layout, small, 8, 16, kBlocks * 16, &src, &blocks);
        remake(layout, pipe, 8, 16, kSize * 8, &src, &texels);  // the decoder's texels of the same blocks

        struct Error e[kBands] = {{0}}, dark[kBands] = {{0}};
        uint64_t foreign = 0, flat = 0, direct = 0;
        for (uint32_t b = 0; b < kBlocks * kBlocks; ++b) {
            uint16_t got[16][3];
            const uint8_t* block = blocks.map + (size_t)b * 16;
            if (!astc_hdr_block(block, got)) {
                if (foreign++ < 4) printf("  block %u: %08x %08x %08x %08x is none the shader should write\n", b, block_bits(block, 0, 32), block_bits(block, 32, 32), block_bits(block, 64, 32), block_bits(block, 96, 32));
                continue;
            }
            if (block[0] == 0xFC) ++flat;
            else if (block_bits(block, 17 + 39, 1) && block_bits(block, 17 + 47, 1)) ++direct;
            for (uint32_t i = 0; i < 16; ++i) {
                uint16_t want[4];
                memcpy(want, texels.map + (((size_t)(b / kBlocks * 4 + i / 4)) * kSize + b % kBlocks * 4 + i % 4) * 8, 8);
                double peak = 1.0 / 1024;
                for (uint32_t c = 0; c < 3; ++c) if (of_half(want[c]) > peak) peak = of_half(want[c]);
                for (uint32_t c = 0; c < 3; ++c) {
                    // In stops where the channel matters to the eye, and against the texel's brightest channel.
                    if (of_half(want[c]) > peak / 16) count(&e[b / kBlocks / 64], log2((of_half(got[i][c]) + 1e-6) / (of_half(want[c]) + 1e-6)));
                    count(&dark[b / kBlocks / 64], (of_half(got[i][c]) - of_half(want[c])) / peak);
                }
            }
        }
        printf("%-22s", random ? "  random blocks" : "BC6H -> ASTC 4x4 HDR");
        static const double most[kBands] = {0.03, 0.12, 0.02, 0.04};
        int wrong = foreign != 0;
        for (int b = 0; b < kBands; ++b) {
            const double stops = sqrt(e[b].sum / (double)(e[b].n ? e[b].n : 1));
            printf(" %s %.3f stops (at most %.2f; of the brightest %.1f dB)%s", random ? "" : kHdrNames[b], stops, e[b].most, decibels(&dark[b], 1), b + 1 < kBands ? "," : "");
            if (!random) wrong |= stops > most[b];
        }
        printf(" | %llu blocks of one colour, %llu stored whole, %llu foreign\n", (unsigned long long)flat, (unsigned long long)direct, (unsigned long long)foreign);
        bad += wrong;
    }
    free_buffer(&src);
    free_buffer(&blocks);
    free_buffer(&texels);
    return bad;
}

static VkPipeline make_pipeline(VkPipelineLayout layout, const uint32_t* words, size_t bytes) {
    VkShaderModuleCreateInfo smci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, bytes, words};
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
    return pipe;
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
    const VkPipeline pipe = make_pipeline(layout, kSpv, sizeof(kSpv)), small = make_pipeline(layout, kSmallSpv, sizeof(kSmallSpv));

    int bad = 0;
    for (size_t i = 0; i < sizeof(kFormats) / sizeof(kFormats[0]); ++i) bad += check(&kFormats[i], layout, pipe);
    bad += check_eac(layout, small);
    bad += check_hdr(layout, pipe, small);
    printf(bad ? "FAILED: %d formats\n" : "PASSED\n", bad);
    return bad ? 1 : 0;
}
