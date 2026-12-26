// Runs AMD's luma pyramid and shading change pyramid, then Machlator's small pyramid, on the same images and compares the
// four images a frame reads of them (the farthest depth at half size, the first three mips of the shading change) to the bit.
//   fsr3_small_pyramid_exec <dir with 1.spv, 2.spv, 9.spv and bindings.txt> <texture w h> <frame w h> <previous frame w h>
// bindings.txt: "pass binding kind name" a line, from fsr3_bindings.inc. See run_fsr3_small_pyramid_test.py.
#include <vulkan/vulkan.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

#define CHECK(x)                                                                    \
    do {                                                                            \
        const VkResult r_ = (x);                                                    \
        if (r_ != VK_SUCCESS) {                                                     \
            std::printf("Vulkan error %d at line %d\n", static_cast<int>(r_), __LINE__); \
            std::exit(2);                                                           \
        }                                                                           \
    } while (0)

namespace {

VkPhysicalDevice g_pd;
VkDevice g_dev;
VkQueue g_queue;
VkCommandBuffer g_cmd;

struct Buffer {
    VkBuffer b{};
    void* p{};
};
struct Image {
    VkImage i{};
    uint32_t w{}, h{}, mips{};
    VkImageView all{}, array{};
    std::vector<VkImageView> mip;
};
// cbFSR3Upscaler (ffx_fsr3upscaler_callbacks_glsl.h) and cbSPD.
struct Constants {
    int32_t render[2], prev_render[2], upscale[2], prev_upscale[2], max_render[2], max_upscale[2];
    float device_to_view[4], jitter[2], prev_jitter[2], mv_scale[2], downscale[2], mv_jitter_cancel[2];
    float tan_half_fov, jitter_phases, delta_time, delta_pre_exposure, meters_factor, frame_index;
    float velocity_factor, reactiveness_scale, shading_change_scale, accumulation_per_frame, min_disocclusion, exposure_scale;
};
static_assert(sizeof(Constants) == 152);
struct SpdConstants {
    uint32_t mips, groups, offset[2], render[2];
};

VkDeviceMemory memory(const VkMemoryRequirements& r) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(g_pd, &mp);
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
        if (!(r.memoryTypeBits >> i & 1) || (mp.memoryTypes[i].propertyFlags & want) != want) continue;
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, r.size, i};
        VkDeviceMemory m;
        CHECK(vkAllocateMemory(g_dev, &ai, nullptr, &m));
        return m;
    }
    std::puts("no memory type");
    std::exit(2);
}

Buffer make_buffer(VkDeviceSize size) {
    Buffer o;
    VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    ci.size = size;
    ci.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    CHECK(vkCreateBuffer(g_dev, &ci, nullptr, &o.b));
    VkMemoryRequirements r;
    vkGetBufferMemoryRequirements(g_dev, o.b, &r);
    const VkDeviceMemory m = memory(r);
    CHECK(vkBindBufferMemory(g_dev, o.b, m, 0));
    CHECK(vkMapMemory(g_dev, m, 0, VK_WHOLE_SIZE, 0, &o.p));
    return o;
}

Image make_image(uint32_t w, uint32_t h, VkFormat f, uint32_t mips = 1) {
    Image o;
    o.w = w, o.h = h, o.mips = mips;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = f;
    ci.extent = {w, h, 1};
    ci.mipLevels = mips;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    CHECK(vkCreateImage(g_dev, &ci, nullptr, &o.i));
    VkMemoryRequirements r;
    vkGetImageMemoryRequirements(g_dev, o.i, &r);
    CHECK(vkBindImageMemory(g_dev, o.i, memory(r), 0));
    const auto view = [&](VkImageViewType type, uint32_t base, uint32_t count) {
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = o.i;
        vi.viewType = type;
        vi.format = f;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, base, count, 0, 1};
        VkImageView v;
        CHECK(vkCreateImageView(g_dev, &vi, nullptr, &v));
        return v;
    };
    o.all = view(VK_IMAGE_VIEW_TYPE_2D, 0, mips);
    o.array = view(VK_IMAGE_VIEW_TYPE_2D_ARRAY, 0, 1);
    for (uint32_t m = 0; m < mips; ++m) o.mip.push_back(view(VK_IMAGE_VIEW_TYPE_2D, m, 1));
    return o;
}

void barrier() {
    VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
    vkCmdPipelineBarrier(g_cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &b, 0, nullptr, 0, nullptr);
}

void first_use(const Image& m) {  // into GENERAL, all zero
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.image = m.i;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, m.mips, 0, 1};
    vkCmdPipelineBarrier(g_cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    const VkClearColorValue zero{};
    vkCmdClearColorImage(g_cmd, m.i, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &b.subresourceRange);
}

VkBufferImageCopy region(const Image& m, uint32_t mip) {
    VkBufferImageCopy c{};
    c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, mip, 0, 1};
    c.imageExtent = {std::max(1u, m.w >> mip), std::max(1u, m.h >> mip), 1};
    return c;
}

struct Slot {
    VkImageView view{};
    VkSampler sampler{};
    VkBuffer buffer{};
    VkDeviceSize offset{}, size{};
};

// Binds and records one pass; `views` gives what each name stands for.
void run(const std::string& dir, uint32_t pass, const std::map<std::string, Slot>& slots, uint32_t gx, uint32_t gy) {
    std::ifstream file(dir + "/" + std::to_string(pass) + ".spv", std::ios::binary);
    const std::string code((std::istreambuf_iterator<char>(file)), {});
    std::vector<uint32_t> words(code.size() / 4);
    std::memcpy(words.data(), code.data(), code.size());
    std::vector<VkDescriptorSetLayoutBinding> layout;
    std::vector<Slot> what;
    std::ifstream table(dir + "/bindings.txt");
    std::string kind, name;
    for (uint32_t p, b; table >> p >> b >> kind >> name;) {
        if (p != pass) continue;
        const VkDescriptorType type = kind == "kSampled"   ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE
                                      : kind == "kStorage" ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                                      : kind == "kSampler" ? VK_DESCRIPTOR_TYPE_SAMPLER
                                                           : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        const auto it = slots.find(name);
        if (it == slots.end()) {
            std::printf("pass %u binds '%s', which this test does not know\n", pass, name.c_str());
            std::exit(2);
        }
        layout.push_back({b, type, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
        what.push_back(it->second);
    }
    VkDescriptorSetLayoutCreateInfo dl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dl.bindingCount = static_cast<uint32_t>(layout.size());
    dl.pBindings = layout.data();
    VkDescriptorSetLayout dsl;
    CHECK(vkCreateDescriptorSetLayout(g_dev, &dl, nullptr, &dsl));
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &dsl, 0, nullptr};
    VkPipelineLayout pipeline_layout;
    CHECK(vkCreatePipelineLayout(g_dev, &pl, nullptr, &pipeline_layout));
    VkShaderModuleCreateInfo sm{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, words.size() * 4, words.data()};
    VkShaderModule module;
    CHECK(vkCreateShaderModule(g_dev, &sm, nullptr, &module));
    VkComputePipelineCreateInfo cp{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cp.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, module, "main", nullptr};
    cp.layout = pipeline_layout;
    VkPipeline pipeline;
    CHECK(vkCreateComputePipelines(g_dev, VK_NULL_HANDLE, 1, &cp, nullptr, &pipeline));

    const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 16}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 16},
                                          {VK_DESCRIPTOR_TYPE_SAMPLER, 4}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 4}};
    VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 1, 4, sizes};
    VkDescriptorPool pool;
    CHECK(vkCreateDescriptorPool(g_dev, &dp, nullptr, &pool));
    VkDescriptorSetAllocateInfo da{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, pool, 1, &dsl};
    VkDescriptorSet set;
    CHECK(vkAllocateDescriptorSets(g_dev, &da, &set));
    for (size_t i = 0; i < what.size(); ++i) {
        const VkDescriptorImageInfo ii{what[i].sampler, what[i].view, VK_IMAGE_LAYOUT_GENERAL};
        const VkDescriptorBufferInfo bi{what[i].buffer, what[i].offset, what[i].size};
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, layout[i].binding, 0, 1, layout[i].descriptorType, &ii, &bi, nullptr};
        vkUpdateDescriptorSets(g_dev, 1, &w, 0, nullptr);
    }
    vkCmdBindPipeline(g_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdBindDescriptorSets(g_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_layout, 0, 1, &set, 0, nullptr);
    vkCmdDispatch(g_cmd, gx, gy, 1);
    barrier();
}

float noise(uint32_t x, uint32_t y, uint32_t z) {
    uint32_t h = x * 374761393u + y * 668265263u + z * 2246822519u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return static_cast<float>((h ^ (h >> 16)) & 0xffffff) / 16777216.0f;
}

uint16_t half(float f) {  // finite, below 65504
    uint32_t x;
    std::memcpy(&x, &f, 4);
    const uint32_t s = x >> 16 & 0x8000u, a = x & 0x7fffffffu;
    if (a < 0x38800000u) return static_cast<uint16_t>(s | static_cast<uint32_t>(std::lrint(std::fabs(f) * 16777216.0f)));
    return static_cast<uint16_t>(s | (((a >> 13) - (112u << 10)) + ((a >> 12) & 1u)));
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 8) return 2;
    const std::string dir = argv[1];
    uint32_t n[6];
    for (int i = 0; i < 6; ++i) n[i] = static_cast<uint32_t>(std::atoi(argv[i + 2]));
    const uint32_t rw = n[0], rh = n[1], cw = n[2], ch = n[3], pw = n[4], ph = n[5];

    const VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, nullptr, 0, nullptr, 0, VK_API_VERSION_1_1};
    VkInstanceCreateInfo ic{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ic.pApplicationInfo = &app;
    VkInstance instance;
    CHECK(vkCreateInstance(&ic, nullptr, &instance));
    uint32_t one = 1;
    vkEnumeratePhysicalDevices(instance, &one, &g_pd);
    if (!one) return 2;
    VkPhysicalDeviceFeatures features;
    vkGetPhysicalDeviceFeatures(g_pd, &features);
    const float priority = 1.0f;
    const VkDeviceQueueCreateInfo qc{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 1, &priority};
    VkDeviceCreateInfo dc{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dc.queueCreateInfoCount = 1;
    dc.pQueueCreateInfos = &qc;
    dc.pEnabledFeatures = &features;
    CHECK(vkCreateDevice(g_pd, &dc, nullptr, &g_dev));
    vkGetDeviceQueue(g_dev, 0, 0, &g_queue);
    const VkCommandPoolCreateInfo pc{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    VkCommandPool command_pool;
    CHECK(vkCreateCommandPool(g_dev, &pc, nullptr, &command_pool));
    const VkCommandBufferAllocateInfo ca{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, command_pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    CHECK(vkAllocateCommandBuffers(g_dev, &ca, &g_cmd));

    // The inputs: two frames' luma (flat areas, edges, noise, a light that changed, a part that did not change at all),
    // vectors that also leave the frame, depth, an exposure. What lies outside the frame must have no influence.
    Image luma[2] = {make_image(rw, rh, VK_FORMAT_R16_SFLOAT), make_image(rw, rh, VK_FORMAT_R16_SFLOAT)};
    Image motion = make_image(rw, rh, VK_FORMAT_R16G16_SFLOAT), depth = make_image(rw, rh, VK_FORMAT_R16_SFLOAT);
    Image exposure = make_image(1, 1, VK_FORMAT_R32G32_SFLOAT);
    const size_t texels = size_t{rw} * rh;
    const Buffer in = make_buffer(texels * 10 + 16);
    auto* const l0 = static_cast<uint16_t*>(in.p);
    auto* const l1 = l0 + texels;
    auto* const mv = l1 + texels;
    auto* const dz = mv + 2 * texels;
    for (uint32_t y = 0; y < rh; ++y) {
        for (uint32_t x = 0; x < rw; ++x) {
            const size_t i = size_t{y} * rw + x;
            const float cell = noise(x / 5, y / 3, 1), fine = noise(x, y, 2);
            float now = 0.1f + cell, before = now;
            if (x > rw / 2) before = now * (1.0f + 0.4f * noise(x / 16, y / 16, 3));  // a light
            if (y > rh / 2) now += 0.2f * fine, before += 0.2f * noise(x, y, 4);       // noise
            if (x % 23 == 0) now = 4.0f;                                               // thin lines
            float mx = 0.0f, my = 0.0f;
            if (x < rw / 3) mx = 3.5f / static_cast<float>(cw), my = -1.25f / static_cast<float>(ch);
            if (y > rh * 3 / 4) mx = noise(x, y, 5) * 2.0f - 1.0f, my = noise(x, y, 6) * 2.0f - 1.0f;
            const bool inside = x < cw && y < ch, was_inside = x < pw && y < ph;
            l0[i] = half(inside ? now : 77.0f);
            l1[i] = half(was_inside ? before : 55.0f);
            mv[i * 2] = half(inside ? mx : 0.3f);
            mv[i * 2 + 1] = half(inside ? my : 0.3f);
            dz[i] = half(inside ? 1.0f + 200.0f * noise(x / 9, y / 7, 7) + fine : 900.0f);
        }
    }
    auto* const ev = reinterpret_cast<float*>(static_cast<char*>(in.p) + (texels * 10 + 7) / 8 * 8);
    ev[0] = 0.7f, ev[1] = 0.0f;

    Constants c{};
    c.render[0] = static_cast<int32_t>(cw), c.render[1] = static_cast<int32_t>(ch);
    c.prev_render[0] = static_cast<int32_t>(pw), c.prev_render[1] = static_cast<int32_t>(ph);
    c.max_render[0] = static_cast<int32_t>(rw), c.max_render[1] = static_cast<int32_t>(rh);
    c.jitter[0] = 0.37f, c.jitter[1] = -0.21f, c.prev_jitter[0] = -0.5f, c.prev_jitter[1] = 0.44f;
    c.device_to_view[0] = -1.1920929e-7f, c.device_to_view[1] = 0.1f, c.device_to_view[2] = c.device_to_view[3] = 0.8f;
    c.delta_pre_exposure = 1.1f, c.delta_time = 0.02f, c.frame_index = 5.0f, c.meters_factor = c.exposure_scale = 1.0f;
    const uint32_t gx = (cw - 1) / 64 + 1, gy = (ch - 1) / 64 + 1;
    const SpdConstants s{static_cast<uint32_t>(std::log2(static_cast<float>(std::max(cw, ch)))), gx * gy, {0, 0}, {cw, ch}};
    const Buffer uniforms = make_buffer(512);
    std::memcpy(uniforms.p, &c, sizeof(c));
    std::memcpy(static_cast<char*>(uniforms.p) + 256, &s, sizeof(s));
    VkSampler samplers[2];
    for (int i = 0; i < 2; ++i) {
        VkSamplerCreateInfo sc{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        sc.magFilter = sc.minFilter = i ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
        sc.addressModeU = sc.addressModeV = sc.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        CHECK(vkCreateSampler(g_dev, &sc, nullptr, &samplers[i]));
    }

    const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    CHECK(vkBeginCommandBuffer(g_cmd, &begin));
    for (const Image* m : {&luma[0], &luma[1], &motion, &depth, &exposure}) first_use(*m);
    barrier();
    const auto upload = [&](const Image& m, const void* from) {
        VkBufferImageCopy r = region(m, 0);
        r.bufferOffset = static_cast<VkDeviceSize>(static_cast<const char*>(from) - static_cast<const char*>(in.p));
        vkCmdCopyBufferToImage(g_cmd, in.b, m.i, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
    };
    upload(luma[0], l0);
    upload(luma[1], l1);
    upload(motion, mv);
    upload(depth, dz);
    upload(exposure, ev);
    barrier();

    uint32_t mips = 1;
    while (std::max(rw / 2, rh / 2) >> mips) ++mips;
    const VkDeviceSize out_bytes = texels * 4;
    Buffer got[2][4];
    for (int side = 0; side < 2; ++side) {  // 0 = AMD's two passes, 1 = the small one
        const Image far = make_image(rw / 2, rh / 2, VK_FORMAT_R16_SFLOAT), chain = make_image(rw / 2, rh / 2, VK_FORMAT_R16G16_SFLOAT, mips);
        const Image counter = make_image(1, 1, VK_FORMAT_R32_UINT), info = make_image(1, 1, VK_FORMAT_R32G32B32A32_SFLOAT);
        for (const Image* m : {&far, &chain, &counter, &info}) first_use(*m);
        barrier();
        std::map<std::string, Slot> slots;
        const auto image = [&](const char* name, VkImageView v) { slots[name].view = v; };
        image("r_current_luma", luma[0].all);
        image("r_previous_luma", luma[1].all);
        image("r_dilated_motion_vectors", motion.all);
        image("r_farthest_depth", depth.all);
        image("r_input_exposure", exposure.array);
        image("rw_farthest_depth_mip1", far.all);
        image("rw_spd_global_atomic", counter.all);
        image("rw_frame_info", info.all);
        for (uint32_t m = 0; m < 6; ++m) slots["rw_spd_mip" + std::to_string(m)].view = chain.mip[std::min(m, mips - 1)];
        slots["s_LinearClamp"].sampler = samplers[0];
        slots["s_PointClamp"].sampler = samplers[1];
        slots["cbFSR3Upscaler"] = {{}, {}, uniforms.b, 0, sizeof(c)};
        slots["cbSPD"] = {{}, {}, uniforms.b, 256, sizeof(s)};
        if (side == 0) {
            run(dir, 1, slots, gx, gy);
            run(dir, 2, slots, gx, gy);
        } else {
            run(dir, 9, slots, (std::min(rw, gx * 64) + 15) / 16, (std::min(rh, gy * 64) + 15) / 16);
        }
        for (uint32_t i = 0; i < 4; ++i) {
            got[side][i] = make_buffer(out_bytes);
            const VkBufferImageCopy r = region(i ? chain : far, i ? i - 1 : 0);
            vkCmdCopyImageToBuffer(g_cmd, i ? chain.i : far.i, VK_IMAGE_LAYOUT_GENERAL, got[side][i].b, 1, &r);
        }
        barrier();
    }
    CHECK(vkEndCommandBuffer(g_cmd));
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &g_cmd;
    CHECK(vkQueueSubmit(g_queue, 1, &submit, VK_NULL_HANDLE));
    CHECK(vkQueueWaitIdle(g_queue));

    const char* const names[4] = {"farthest depth", "mip 0", "mip 1", "mip 2"};
    int failed = 0;
    std::printf("texture %ux%u, frame %ux%u, before %ux%u:", rw, rh, cw, ch, pw, ph);
    for (uint32_t i = 0; i < 4; ++i) {
        const uint32_t w = rw / 2 >> (i ? i - 1 : 0), h = rh / 2 >> (i ? i - 1 : 0), bytes = i ? 4 : 2;
        const auto* a = static_cast<const uint8_t*>(got[0][i].p);
        const auto* b = static_cast<const uint8_t*>(got[1][i].p);
        uint32_t differ = 0, set = 0;
        for (uint32_t t = 0; t < w * h; ++t) {
            const uint8_t zero[4]{};
            differ += std::memcmp(a + t * bytes, b + t * bytes, bytes) != 0;
            set += std::memcmp(a + t * bytes, zero, bytes) != 0;
        }
        std::printf(" %s %u of %u differ (%u not zero)%s", names[i], differ, w * h, set, i < 3 ? "," : "\n");
        if (differ || !set) failed = 1;
    }
    return failed;
}
