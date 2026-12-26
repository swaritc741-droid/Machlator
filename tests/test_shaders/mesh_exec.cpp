// Draws with one translated mesh pipeline (AIR -> SPIR-V) on Mesa's software driver (Linux, WSL), offscreen, 64 x 64 pixels of
// four floats, for mesh_exec_test.py. On a software driver only: a wrong mesh shader can hang a graphics card, and this PC's was
// found disabled after a series of hangs during these tests (2026-12-23). As in spv_exec.c the memory lies below 2^40. The functions
// are fitted together as the runtime does it when it makes a pipeline (metal_runtime_mesh_stages.hpp, varying_link.hpp).
//   mesh_exec key=value ...
//     object= mesh= fragment=     modules (object may be missing)
//     osize= msize= groups=       x,y,z: threads of a threadgroup of each stage, threadgroups of the draw
//     tgmem=words                 length of the object function's [[threadgroup(0)]]
//     grid=x,y,z                  threads of the draw, for the variant with kMeshThreadsConstant
//     mem= outmem= obuf= mbuf=    memory image, the same after the draw, offsets in it of buffer 0 of each stage
//     pixels=                     the picture
//     fitted=                     folder for the modules as the driver got them (spirv-val)
//     indirect=1                  the number of threadgroups from a buffer
//     most=threads                as if the driver took no more in a mesh threadgroup (metal_runtime_mesh_passes.hpp); exit code 5:
//                                 the function cannot be done in passes
//     compute=1                   without VK_EXT_mesh_shader (metal_runtime_mesh_compute.hpp); exit code 6: it cannot be done so,
//                                 7: something was written outside the arena
//     arena=bytes                 its size
//     room=bytes                  as if the driver had no more threadgroup memory: the payload is in the arena then
// Exit code 3: no software driver here (with VK_EXT_mesh_shader, unless compute=1).
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>
#include <dlfcn.h>
#include <sys/mman.h>
#include <unistd.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include "graphics/metal/metal_runtime_mesh_compute.hpp"
#include "graphics/metal/metal_runtime_mesh_passes.hpp"
#include "graphics/metal/metal_runtime_mesh_stages.hpp"
#include "graphics/metal/shader_facts.hpp"
using namespace machlator::gfx::metal;

// What shader_facts.hpp asks the translator for and these fragment functions do not have.
namespace machlator::gfx::metal {
bool ubo_cbuffers() { return false; }
uint32_t spirv_ubo_binding_mask(const std::vector<uint32_t>&) { return 0; }
uint32_t spirv_fetch_attachment_mask(const std::vector<uint32_t>&) { return 0; }
}  // namespace machlator::gfx::metal

#define CHECK(x) do { const VkResult r_ = (x); if (r_ != VK_SUCCESS) { std::fprintf(stderr, "%s = %d\n", #x, r_); return 1; } } while (0)
#define F(n) const auto n = reinterpret_cast<PFN_##n>(gpa(inst, #n))

static std::map<std::string, std::string> g_args;
static std::string arg(const char* k, const char* def = "") { return g_args.count(k) ? g_args[k] : def; }
static void three(const char* k, uint32_t* v) {
    v[0] = v[1] = v[2] = 1;
    std::sscanf(arg(k).c_str(), "%u,%u,%u", &v[0], &v[1], &v[2]);
}
template <class T>
static std::vector<T> read_file(const std::string& path) {
    std::vector<T> v;
    if (FILE* f = std::fopen(path.c_str(), "rb")) {
        std::fseek(f, 0, SEEK_END);
        v.resize(static_cast<size_t>(std::ftell(f)) / sizeof(T));
        std::fseek(f, 0, SEEK_SET);
        if (std::fread(v.data(), sizeof(T), v.size(), f) != v.size()) v.clear();
        std::fclose(f);
    }
    return v;
}
static void write_file(const std::string& path, const void* data, size_t bytes) {
    if (FILE* f = std::fopen(path.c_str(), "wb")) {
        std::fwrite(data, 1, bytes, f);
        std::fclose(f);
    }
}

static const uint32_t kSteps[] = {
#include "graphics/metal/shaders/mesh_steps.spv.inc"
};

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const size_t eq = a.find('=');
        if (eq != std::string::npos) g_args[a.substr(0, eq)] = a.substr(eq + 1);
    }
    auto object = read_file<uint32_t>(arg("object")), mesh = read_file<uint32_t>(arg("mesh")), fragment = read_file<uint32_t>(arg("fragment"));
    const auto image = read_file<uint8_t>(arg("mem"));
    if (mesh.empty() || fragment.empty()) return 2;
    // As meshdesc::compile
    const MeshOutputs out = read_mesh_outputs(mesh);
    const ShaderFacts fs = read_shader_facts(fragment, ShaderStage::Fragment, true);
    const VaryingLink link = link_varyings(out.mask, out.tags, fs.frag_input_mask, fs.varying_tags);
    if (link.moved) move_varying_outputs(mesh, link);
    const bool compute = arg("compute") == "1";
    MeshLayout keep;
    if (compute) {
        uint32_t id_location = 0;
        while (id_location < 31 && ((fs.frag_input_mask | link.written) >> id_location & 1u)) ++id_location;
        if (const char* why = mesh_layout(mesh, fs.frag_input_mask, reads_primitive_id(fragment), id_location, keep)) {
            std::printf("not as compute: %s\n", why);
            return 6;
        }
        keep.by_address = keep.vertex_units() > static_cast<uint32_t>(std::atoi(arg("attributes", "16").c_str()));  // the device's limit
    }
    const uint32_t marked = compute ? flatten_primitive_inputs(fragment, keep)
                                    : mark_per_primitive_inputs(fragment, moved_mask(out.per_primitive, link), out);
    std::printf("%u vertices, %u primitives, Locations 0x%x (moved %d, per primitive 0x%x), %u inputs marked, threadgroup parameters 0x%x\n",
                out.max_vertices, out.max_primitives, out.mask, link.moved, out.per_primitive, marked,
                object.empty() ? 0u : read_mesh_outputs(object).threadgroup_params);
    uint32_t msize[3];
    three("msize", msize);
    if (const uint32_t most = static_cast<uint32_t>(std::atoi(arg("most", "0").c_str()))) {
        const MeshPasses p = fold_mesh_threads(mesh, msize, most);
        if (!p.passes) {
            std::printf("not in passes: %s\n", p.why_not);
            return 5;
        }
        std::printf("%u passes of %u threads\n", p.passes, p.threads);
        msize[0] = p.threads;
        msize[1] = msize[2] = 1;
    }
    std::vector<uint32_t> vertex;
    uint32_t payload_units = 0;
    if (compute) {
        MeshAsCompute o, m;
        if (!object.empty()) o = object_within(object, std::strtoull(arg("tgmem", "4").c_str(), nullptr, 0), std::strtoull(arg("room", "32768").c_str(), nullptr, 0) / 4);
        m = mesh_as_compute(mesh, keep, !object.empty());
        if (o.why_not || m.why_not) {
            std::printf("not as compute: %s\n", o.why_not ? o.why_not : m.why_not);
            return 6;
        }
        vertex = mesh_vertex_function(keep);
        fill_varying_outputs(vertex, link);
        payload_units = o.payload_units;
        std::printf("as compute: %u bytes a vertex, %u a primitive%s%s\n", keep.vertex_units() * 16, keep.prim_bytes(), keep.pulls() ? ", read by address" : "",
                    payload_units ? ", payload in the arena" : "");
    }
    if (const std::string dir = arg("fitted"); !dir.empty()) {
        write_file(dir + "/mesh.spv", mesh.data(), mesh.size() * 4);
        write_file(dir + "/fragment.spv", fragment.data(), fragment.size() * 4);
        if (compute) {
            write_file(dir + "/vertex.spv", vertex.data(), vertex.size() * 4);
            if (!object.empty()) write_file(dir + "/object.spv", object.data(), object.size() * 4);
        }
    }

    void* const lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) return 3;
    const auto gpa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vkGetInstanceProcAddr"));
    VkInstance inst = nullptr;
    F(vkCreateInstance);
    const VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "mesh_exec", 1, nullptr, 0, VK_API_VERSION_1_3};
    const VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app};
    CHECK(vkCreateInstance(&ici, nullptr, &inst));
    F(vkEnumeratePhysicalDevices); F(vkGetPhysicalDeviceProperties); F(vkGetPhysicalDeviceProperties2); F(vkEnumerateDeviceExtensionProperties); F(vkGetPhysicalDeviceFeatures2); F(vkGetPhysicalDeviceMemoryProperties);
    F(vkCreateDevice); F(vkGetDeviceQueue); F(vkCreateBuffer); F(vkGetBufferMemoryRequirements); F(vkAllocateMemory); F(vkBindBufferMemory);
    F(vkGetBufferDeviceAddress); F(vkCreateImage); F(vkGetImageMemoryRequirements); F(vkBindImageMemory); F(vkCreateImageView);
    F(vkCreateDescriptorSetLayout); F(vkCreatePipelineLayout); F(vkCreateShaderModule); F(vkCreateGraphicsPipelines); F(vkCreateCommandPool);
    F(vkAllocateCommandBuffers); F(vkBeginCommandBuffer); F(vkCmdPipelineBarrier); F(vkCmdBeginRendering); F(vkCmdEndRendering); F(vkCmdBindPipeline);
    F(vkCmdPushConstants); F(vkCmdDrawMeshTasksEXT); F(vkCmdDrawMeshTasksIndirectEXT); F(vkCmdCopyImageToBuffer); F(vkEndCommandBuffer);
    F(vkQueueSubmit); F(vkCreateFence); F(vkWaitForFences);
    F(vkCreateComputePipelines); F(vkCmdDispatch); F(vkCmdDispatchIndirect); F(vkCmdBindIndexBuffer); F(vkCmdBindVertexBuffers); F(vkCmdDrawIndexedIndirect);
    uint32_t n = 1;
    VkPhysicalDevice pd = nullptr;
    vkEnumeratePhysicalDevices(inst, &n, &pd);
    if (!pd) return 3;
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(pd, &props);
    if (props.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU) return 3;
    VkPhysicalDeviceSubgroupProperties waves{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
    VkPhysicalDeviceProperties2 props2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &waves};
    vkGetPhysicalDeviceProperties2(pd, &props2);
    std::printf("waves of %u\n", waves.subgroupSize);
    vkEnumerateDeviceExtensionProperties(pd, nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> exts(n);
    vkEnumerateDeviceExtensionProperties(pd, nullptr, &n, exts.data());
    bool has = false;
    for (const auto& e : exts) has = has || !std::strcmp(e.extensionName, VK_EXT_MESH_SHADER_EXTENSION_NAME);
    if (!has && !compute) return 3;
    VkPhysicalDeviceMeshShaderFeaturesEXT fm{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT};
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, compute ? nullptr : &fm};
    VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &f13};
    VkPhysicalDeviceVulkan11Features f11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &f12};
    VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f11};
    vkGetPhysicalDeviceFeatures2(pd, &f2);
    if (!compute && (!fm.meshShader || !fm.taskShader)) return 3;
    fm.multiviewMeshShader = fm.primitiveFragmentShadingRateMeshShader = fm.meshShaderQueries = VK_FALSE;
    const float prio = 1.0f;
    const VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 1, &prio};
    const char* const names[] = {VK_EXT_MESH_SHADER_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME};
    const VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f2, 0, 1, &qci, 0, nullptr, compute ? 1u : 2u, compute ? names + 1 : names, nullptr};
    VkDevice dev;
    CHECK(vkCreateDevice(pd, &dci, nullptr, &dev));
    VkQueue queue;
    vkGetDeviceQueue(dev, 0, 0, &queue);
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    const auto type_of = [&](uint32_t bits, VkMemoryPropertyFlags want) {
        uint32_t t = 0;
        while (t < mp.memoryTypeCount && (!((bits >> t) & 1) || (mp.memoryTypes[t].propertyFlags & want) != want)) ++t;
        return t;
    };

    // One buffer: the memory image, the two argument tables, the draw's arguments, the runtime's null buffer (1 MiB at a multiple
    // of it: zeros for null pointers, and from 0xC0000 on where threads outside a cut grid store), the picture.
    constexpr uint32_t kSize = 64;
    const uint32_t layers = static_cast<uint32_t>(std::atoi(arg("layers", "1").c_str())), viewports = static_cast<uint32_t>(std::atoi(arg("viewports", "1").c_str()));
    const uint32_t kPixels = kSize * kSize * 16 * layers;
    const size_t table = (image.size() + 65535) & ~size_t{65535}, null_at = (table + 3 * 65536 + 0xFFFFF) & ~size_t{0xFFFFF},
                 picture = null_at + 0x100000, arena_at = (picture + kPixels + 65535) & ~size_t{65535};
    // The arena, what is behind its end (nothing may be written there; as much as a payload has may be read), the head of the draw.
    const size_t arena_bytes = compute ? std::strtoull(arg("arena", "4194304").c_str(), nullptr, 0) : 0, head_at = arena_at + arena_bytes + kMeshArenaSpare,
                 total = (head_at + 4096 + 65536 + 65535) & ~size_t{65535};
    auto* const host = static_cast<uint8_t*>(mmap(reinterpret_cast<void*>(0x1000000000), total, PROT_READ | PROT_WRITE,
                                                  MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0));
    if (host == MAP_FAILED) return 4;
    const auto kind = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    const VkExternalMemoryBufferCreateInfo emb{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, nullptr, kind};
    const VkImportMemoryHostPointerInfoEXT imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, nullptr, kind, host};
    const VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &emb, 0, total,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
        VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT};
    VkBuffer buf;
    CHECK(vkCreateBuffer(dev, &bci, nullptr, &buf));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(dev, buf, &req);
    const VkMemoryAllocateFlagsInfo fl{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, &imp, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0};
    const VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &fl, total, type_of(req.memoryTypeBits, 6)};
    VkDeviceMemory mem;
    CHECK(vkAllocateMemory(dev, &mai, nullptr, &mem));
    CHECK(vkBindBufferMemory(dev, buf, mem, 0));
    std::memset(host, 0, total);
    if (!image.empty()) std::memcpy(host, image.data(), image.size());
    const VkBufferDeviceAddressInfo ai{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, nullptr, buf};
    const uint64_t base = vkGetBufferDeviceAddress(dev, &ai);
    if (base >> 40) {
        std::fprintf(stderr, "address 0x%llx is above 2^40\n", static_cast<unsigned long long>(base));
        return 4;
    }

    const VkFormat format = VK_FORMAT_R32G32B32A32_SFLOAT;
    VkImageCreateInfo imci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    imci.imageType = VK_IMAGE_TYPE_2D;
    imci.format = format;
    imci.extent = {kSize, kSize, 1};
    imci.mipLevels = 1;
    imci.arrayLayers = layers;
    imci.samples = VK_SAMPLE_COUNT_1_BIT;
    imci.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    VkImage img;
    CHECK(vkCreateImage(dev, &imci, nullptr, &img));
    vkGetImageMemoryRequirements(dev, img, &req);
    const VkMemoryAllocateInfo mi{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, req.size, type_of(req.memoryTypeBits, 1)};
    VkDeviceMemory imem;
    CHECK(vkAllocateMemory(dev, &mi, nullptr, &imem));
    CHECK(vkBindImageMemory(dev, img, imem, 0));
    const VkImageSubresourceRange whole{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers};
    VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, img, VK_IMAGE_VIEW_TYPE_2D_ARRAY, format, {}, whole};
    VkImageView view;
    CHECK(vkCreateImageView(dev, &vci, nullptr, &view));

    const VkDescriptorSetLayoutBinding tb[2] = {{0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 16, VK_SHADER_STAGE_ALL, nullptr},
                                                {1, VK_DESCRIPTOR_TYPE_SAMPLER, 16, VK_SHADER_STAGE_ALL, nullptr}};
    const VkDescriptorSetLayoutCreateInfo tables{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 2, tb};
    VkDescriptorSetLayout sl;
    CHECK(vkCreateDescriptorSetLayout(dev, &tables, nullptr, &sl));
    const VkPushConstantRange pcr{VK_SHADER_STAGE_ALL, 0, 256};
    const VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &sl, 1, &pcr};
    VkPipelineLayout pl;
    CHECK(vkCreatePipelineLayout(dev, &plci, nullptr, &pl));

    uint32_t size[2][4], groups[3], threads[3];
    three("osize", size[0]);
    std::memcpy(size[1], msize, sizeof(msize));
    three("groups", groups);
    three("grid", threads);
    size[0][3] = static_cast<uint32_t>(std::atoi(arg("tgmem", "4").c_str()));
    const VkSpecializationMapEntry entries[4] = {{0, 0, 4}, {1, 4, 4}, {2, 8, 4}, {kMeshThreadgroupSpecBase, 12, 4}};
    const VkSpecializationInfo spec[2] = {{4, entries, 16, size[0]}, {3, entries, 12, size[1]}};
    VkPipelineShaderStageCreateInfo stages[3];
    uint32_t n_stages = 0;
    const std::vector<uint32_t>* code[3] = {&object, &mesh, &fragment};
    const VkShaderStageFlagBits bits[3] = {VK_SHADER_STAGE_TASK_BIT_EXT, VK_SHADER_STAGE_MESH_BIT_EXT, VK_SHADER_STAGE_FRAGMENT_BIT};
    // The two functions, then the steps.
    VkPipeline as_compute[2] = {}, steps[4] = {};
    const auto compute_pipeline = [&](const uint32_t* words, size_t bytes, const VkSpecializationInfo* info, VkPipeline* to) {
        const VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, bytes, words};
        VkShaderModule sm;
        if (const VkResult r = vkCreateShaderModule(dev, &smci, nullptr, &sm)) return r;
        VkComputePipelineCreateInfo cp{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        cp.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm, "main", info};
        cp.layout = pl;
        return vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cp, nullptr, to);
    };
    if (compute) {
        for (int s = 0; s < 2; ++s) {
            if (!code[s]->empty()) CHECK(compute_pipeline(code[s]->data(), code[s]->size() * 4, &spec[s], &as_compute[s]));
        }
        for (uint32_t s = 0; s < 4; ++s) {
            const uint32_t v[2] = {s == 1 || s == 2 ? 256u : 64u, s};
            const VkSpecializationInfo info{2, entries, 8, v};
            CHECK(compute_pipeline(kSteps, sizeof(kSteps), &info, &steps[s]));
        }
        const VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, vertex.size() * 4, vertex.data()};
        VkShaderModule sm;
        CHECK(vkCreateShaderModule(dev, &smci, nullptr, &sm));
        stages[n_stages++] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, sm, "main"};
    }
    for (int s = compute ? 2 : 0; s < 3; ++s) {
        if (code[s]->empty()) continue;
        const VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, code[s]->size() * 4, code[s]->data()};
        VkShaderModule sm;
        CHECK(vkCreateShaderModule(dev, &smci, nullptr, &sm));
        stages[n_stages++] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, bits[s], sm, "main", s < 2 ? &spec[s] : nullptr};
    }
    const VkViewport vp[2] = {{0, 0, kSize, kSize, 0, 1}, {0, 0, kSize / 2, kSize / 2, 0, 1}};
    const VkRect2D area{{0, 0}, {kSize, kSize}}, areas[2] = {area, area};
    const VkPipelineViewportStateCreateInfo vs{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0, viewports, vp, viewports, areas};
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ss{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ss.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState att{};
    att.colorWriteMask = 15;
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1;
    cb.pAttachments = &att;
    VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    ri.colorAttachmentCount = 1;
    ri.pColorAttachmentFormats = &format;
    VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &ri};
    gp.stageCount = n_stages;
    gp.pStages = stages;
    gp.pViewportState = &vs;
    gp.pRasterizationState = &rs;
    gp.pMultisampleState = &ss;
    gp.pColorBlendState = &cb;
    gp.layout = pl;
    const VkVertexInputBindingDescription vb{0, keep.vertex_units() * 16, VK_VERTEX_INPUT_RATE_VERTEX};
    std::vector<VkVertexInputAttributeDescription> va;
    for (uint32_t k = 0; !keep.pulls() && k < keep.vertex_units(); ++k) {
        const bool integer = k >= 1 && k - 1 < keep.vertex.size() && keep.vertex[k - 1].integer;
        va.push_back({k, 0, integer ? VK_FORMAT_R32G32B32A32_UINT : VK_FORMAT_R32G32B32A32_SFLOAT, k * 16});
    }
    const VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, nullptr, 0, va.empty() ? 0u : 1u, &vb,
                                                  static_cast<uint32_t>(va.size()), va.data()};
    const VkPipelineInputAssemblyStateCreateInfo as{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0,
                                                    keep.corners == 1 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST : keep.corners == 2 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST
                                                                                                                             : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    if (compute) {
        gp.pVertexInputState = &vi;
        gp.pInputAssemblyState = &as;
    }
    VkPipeline pipe;
    CHECK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gp, nullptr, &pipe));

    // Buffers 0: the mesh function's in the push constants, the object function's in its table, as in the runtime.
    uint64_t pc[32] = {};
    for (int s = 0; s < 2; ++s) {
        const std::string at = arg(s == 0 ? "obuf" : "mbuf");
        const uint64_t addr = at.empty() ? 0 : base + std::strtoull(at.c_str(), nullptr, 0);
        std::memcpy(host + table + s * 65536, &addr, 8);
        std::memcpy(host + table + s * 65536 + 576, threads, 12);  // StageArgs::grid_size
        if (s == 1) pc[5] = addr;
    }
    pc[2] = base + table;          // object table: cs_args_bda
    pc[0] = base + table + 65536;  // mesh table: vs_args_bda
    pc[3] = base + null_at;
    std::memcpy(host + table + 2 * 65536, groups, 12);
    const bool indirect = arg("indirect") == "1";
    auto& head = *reinterpret_cast<MeshDrawHead*>(host + head_at);
    auto& arena = *reinterpret_cast<MeshArenaHead*>(host + arena_at);
    if (compute) {  // as the runtime fills them (metal_runtime_mesh_fallback.inl)
        std::memset(host + arena_at, 0xA5, total - arena_at);  // nothing may count on zeros
        arena = MeshArenaHead{};
        arena.used = 2;
        arena.end = arena.last = static_cast<uint32_t>(arena_bytes / 16);  // and not holds(): to be filled to the end
        head = MeshDrawHead{};
        head.arena = base + arena_at;
        head.corners = keep.corners;
        head.flags = keep.head_flags() | (object.empty() ? 0 : kMeshHeadObject);
        head.prim_bytes = keep.prim_bytes();
        head.payload_units = payload_units;
        const uint32_t all = groups[0] * groups[1] * groups[2];
        if (indirect) {
            head.app_args = base + table + 2 * 65536;
        } else {
            std::memcpy(head.grid, groups, 12);
            head.groups = all;
            const uint32_t at = arena.used;
            arena.used += all * (object.empty() ? kMeshRecordUnits : kMeshObjectUnits + payload_units);
            if (arena.used > arena.end) return 4;
            if (object.empty()) {
                head.meshes = all;
                head.records_at = at;
            } else {
                head.objects_at = at;
            }
        }
    }

    const VkCommandPoolCreateInfo cpi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    VkCommandPool pool;
    CHECK(vkCreateCommandPool(dev, &cpi, nullptr, &pool));
    const VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cmd;
    CHECK(vkAllocateCommandBuffers(dev, &cai, &cmd));
    const VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    CHECK(vkBeginCommandBuffer(cmd, &bi));
    if (compute) {
        uint64_t at_compute[32];
        std::memcpy(at_compute, pc, sizeof(pc));
        at_compute[kMeshHeadMember] = base + head_at;
        vkCmdPushConstants(cmd, pl, VK_SHADER_STAGE_ALL, 0, 256, at_compute);
        const auto run = [&](VkPipeline p, const uint32_t* from) {  // the number of threadgroups: here, or in the head
            const VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_SHADER_WRITE_BIT,
                                    VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT};
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT, 0,
                                 1, &b, 0, nullptr, 0, nullptr);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p);
            const auto* const h = reinterpret_cast<const uint8_t*>(&head);
            const auto* const w = reinterpret_cast<const uint8_t*>(from);
            if (w >= h && w < h + sizeof(head)) vkCmdDispatchIndirect(cmd, buf, head_at + static_cast<size_t>(w - h));
            else vkCmdDispatch(cmd, from[0], from[1], from[2]);
        };
        const uint32_t once[3] = {1, 1, 1};
        if (indirect) run(steps[0], once);
        if (!object.empty()) {
            run(as_compute[0], indirect ? head.first_args : groups);
            run(steps[1], once);
        }
        run(as_compute[1], object.empty() && !indirect ? groups : head.mesh_args);
        run(steps[2], once);
        run(steps[3], head.index_args);
        const VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, 0, 1, &b, 0, nullptr, 0, nullptr);
        pc[kMeshVertexHeadMember] = base + head_at;
    }
    VkImageMemoryBarrier ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, 0, 0, img, whole};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0, nullptr, 1, &ib);
    VkRenderingAttachmentInfo ra{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    ra.imageView = view;
    ra.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ra.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    ra.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo rinfo{VK_STRUCTURE_TYPE_RENDERING_INFO};
    rinfo.renderArea = area;
    rinfo.layerCount = layers;
    rinfo.colorAttachmentCount = 1;
    rinfo.pColorAttachments = &ra;
    vkCmdBeginRendering(cmd, &rinfo);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdPushConstants(cmd, pl, VK_SHADER_STAGE_ALL, 0, 256, pc);
    if (compute) {
        const VkDeviceSize from = arena_at;
        if (!va.empty()) vkCmdBindVertexBuffers(cmd, 0, 1, &buf, &from);
        vkCmdBindIndexBuffer(cmd, buf, arena_at, VK_INDEX_TYPE_UINT32);
        vkCmdDrawIndexedIndirect(cmd, buf, head_at + offsetof(MeshDrawHead, draw), 1, 20);
    } else if (indirect) vkCmdDrawMeshTasksIndirectEXT(cmd, buf, table + 2 * 65536, 1, 12);
    else vkCmdDrawMeshTasksEXT(cmd, groups[0], groups[1], groups[2]);
    vkCmdEndRendering(cmd);
    ib.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    ib.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    ib.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ib.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &ib);
    const VkBufferImageCopy copy{picture, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, layers}, {0, 0, 0}, {kSize, kSize, 1}};
    vkCmdCopyImageToBuffer(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &copy);
    const VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    CHECK(vkEndCommandBuffer(cmd));
    VkSubmitInfo sub{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    sub.commandBufferCount = 1;
    sub.pCommandBuffers = &cmd;
    const VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    CHECK(vkCreateFence(dev, &fci, nullptr, &fence));
    CHECK(vkQueueSubmit(queue, 1, &sub, fence));
    CHECK(vkWaitForFences(dev, 1, &fence, VK_TRUE, 10000000000ull));
    write_file(arg("pixels"), host + picture, kPixels);
    if (compute) {
        std::printf("arena: %u of %u bytes, %u mesh threadgroups, %u indices\n", arena.used * 16, arena.end * 16, head.meshes, head.draw[0]);
        for (size_t i = arena_at + arena_bytes; i < total; ++i) {
            if (host[i] == 0xA5 || (i >= head_at && i < head_at + sizeof(head))) continue;
            std::printf("byte %zu behind the arena's end was written\n", i - arena_at - arena_bytes);
            std::fflush(stdout);
            _exit(7);
        }
    }
    if (!arg("outmem").empty()) write_file(arg("outmem"), host, image.size());
    std::fflush(stdout);
    _exit(0);
}
