// The runtime's part of mesh draws as compute work (metal_runtime_mesh_fallback.inl) on Mesa's software driver: which
// VkCommandBuffer the work goes into, passes ended and gone on with, barriers, arenas that are too small. The file itself is
// compiled here, with the little it needs of the rest of the runtime in front of it. Built and run by mesh_exec_test.py.
//
//   mesh_runtime mesh=.. fragment=.. [object=..] msize=x,y,z [osize=x,y,z] groups=x,y,z pixels=<picture of one draw> [overflow=draws
//   of 700 threadgroups that take more than the first arena; the function's further threadgroups must not draw over the first ones]
#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <unistd.h>

#include "graphics/metal/metal_runtime_mesh_compute.hpp"
#include "graphics/metal/metal_runtime_mesh_fallback.hpp"
#include "graphics/metal/metal_runtime_mesh_stages.hpp"
#include "graphics/metal/shader_facts.hpp"
#include "graphics/metal/varying_link.hpp"

#define EXPECT(x) do { if (!(x)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); std::fflush(stdout); _exit(1); } } while (0)
#define CHECK(x) EXPECT((x) == VK_SUCCESS)

namespace machlator::gfx::metal {
// What shader_facts.hpp asks the translator for and these fragment functions do not have.
bool ubo_cbuffers() { return false; }
uint32_t spirv_ubo_binding_mask(const std::vector<uint32_t>&) { return 0; }
uint32_t spirv_fetch_attachment_mask(const std::vector<uint32_t>&) { return 0; }

// --- What the file takes from the rest of the runtime ----------------------------------------------------------------------------
std::vector<std::string> g_log;
void log_line(const char* text, ...) {
    char b[1024];
    va_list a;
    va_start(a, text);
    std::vsnprintf(b, sizeof(b), text, a);
    va_end(a);
    g_log.push_back(b);
}
#define MLR_LOGI(tag, ...) log_line(__VA_ARGS__)
#define MLR_LOGW(tag, ...) log_line(__VA_ARGS__)
#define MLR_LOGE(tag, ...) log_line(__VA_ARGS__)
#define MLR_REQUIRES_SHARED(x)
#define MLR_NO_THREAD_SAFETY_ANALYSIS
constexpr const char* kTag = "";
constexpr const char* kEventWaitUnit = "event";
namespace vk {
struct VkAllocatedBuffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize size = 0;
    VkDeviceAddress device_address = 0;
    void* mapped = nullptr;
};
struct VkContext {
    VkPhysicalDevice pd = nullptr;
    VkDevice dev = nullptr;
    int buffers = 0;
    VkDevice device() const { return dev; }
    VkPhysicalDevice physical_device() const { return pd; }
    VkPipelineCache pipeline_cache() const { return VK_NULL_HANDLE; }
    bool mesh_shaders_enabled() const { return false; }
    const char* mesh_shaders_off_reason() const { return "a test"; }
    const void* wave64_stage_pnext(VkShaderStageFlagBits) const { return nullptr; }
    bool create_buffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags want, VkAllocatedBuffer& out) {
        const VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, size, usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT};
        CHECK(vkCreateBuffer(dev, &ci, nullptr, &out.buffer));
        VkMemoryRequirements r;
        vkGetBufferMemoryRequirements(dev, out.buffer, &r);
        const VkMemoryAllocateFlagsInfo fl{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, nullptr, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0};
        const VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &fl, r.size, type_of(r.memoryTypeBits, want)};
        CHECK(vkAllocateMemory(dev, &ai, nullptr, &out.memory));
        CHECK(vkBindBufferMemory(dev, out.buffer, out.memory, 0));
        CHECK(vkMapMemory(dev, out.memory, 0, VK_WHOLE_SIZE, 0, &out.mapped));
        std::memset(out.mapped, 0xA5, size);  // nothing may count on zeros
        const VkBufferDeviceAddressInfo da{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, nullptr, out.buffer};
        out.device_address = vkGetBufferDeviceAddress(dev, &da);
        out.size = size;
        ++buffers;
        return true;
    }
    void destroy_buffer(VkAllocatedBuffer& b) {
        vkDestroyBuffer(dev, b.buffer, nullptr);
        vkFreeMemory(dev, b.memory, nullptr);
        b = {};
        --buffers;
    }
    uint32_t type_of(uint32_t bits, VkMemoryPropertyFlags want) const {
        VkPhysicalDeviceMemoryProperties mp;
        vkGetPhysicalDeviceMemoryProperties(pd, &mp);
        uint32_t t = 0;
        while (!((bits >> t) & 1) || (mp.memoryTypes[t].propertyFlags & want) != want) ++t;
        return t;
    }
};
}  // namespace vk
namespace objc {
struct ObjcClass {};
struct ObjcObject {
    void* isa = nullptr;
    void (*dtor)(ObjcObject*) = nullptr;
};
ObjcObject* alloc_object(ObjcClass*, size_t size) { return static_cast<ObjcObject*>(std::calloc(1, size)); }
void set_object_dtor(ObjcObject* o, void (*fn)(ObjcObject*)) { o->dtor = fn; }
void release_object(ObjcObject* o) {
    if (o->dtor) o->dtor(o);
    std::free(o);
}
}  // namespace objc

namespace {
vk::VkContext* g_vk = nullptr;
VkPipelineLayout g_shared_pipeline_layout = VK_NULL_HANDLE;
VkDescriptorSet g_bindless_set = VK_NULL_HANDLE;
std::atomic<uint64_t> g_present_count{1}, g_pipeline_compile_ns{0};
std::mutex g_cmd_book_mtx;
int g_retired = 0;
void retire_pipelines(std::vector<VkPipeline> pipes) { g_retired += static_cast<int>(pipes.size()); }
struct MlrMTLFunction {};
struct InflightPipeline {
    char desc[256];
};
InflightPipeline* inflight_begin() { return nullptr; }
void inflight_set_stage(InflightPipeline*, int, MlrMTLFunction*) {}
void inflight_end(InflightPipeline*) {}
struct DriverTurn {
    DriverTurn() {}
};
int64_t steady_now_ns() { return std::chrono::steady_clock::now().time_since_epoch().count(); }
VkResult make_translated_module(const std::vector<uint32_t>& words, VkShaderModule* out) {
    const VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, words.size() * 4, words.data()};
    return vkCreateShaderModule(g_vk->device(), &ci, nullptr, out);
}
struct ComputeLimits {
    uint32_t max_invocations = 1024;
};
const ComputeLimits& compute_limits() {
    static const ComputeLimits l;
    return l;
}
std::map<uint64_t, uint64_t> g_ranges;
void register_buffer_range(uint64_t base, uint64_t size, std::string, const void*) { g_ranges[base] = size; }
void unregister_buffer_range(uint64_t base, uint64_t, uint64_t = 0) { EXPECT(g_ranges.erase(base) == 1); }
struct RtSignature {
    std::array<uint32_t, 9> key() const { return {109}; }
};
struct PushConstantsData {
    uint64_t vs_args_bda = 0, fs_args_bda = 0, cs_args_bda = 0, null_bda = 0, tbuf_table_bda = 0;
    uint64_t bufs_a[8]{}, bufs_b[8]{};
    uint32_t views_a[8]{}, views_b[8]{};
};
namespace mesh_fallback {
struct State;
}
struct Chain {
    void other_work() {}
    void pass_began(bool) {}
};
struct MlrMTLCommandBuffer {
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    uint32_t chunk_n = 0;
    bool committed = false;
    Chain overlap_chain;
    mesh_fallback::State* mesh_work = nullptr;
    std::vector<objc::ObjcObject*> keep;
};
struct MlrMTLRenderCommandEncoder {
    MlrMTLCommandBuffer *cmd_buf = nullptr, *rec = nullptr;
    MlrMTLRenderCommandEncoder* parallel_root = nullptr;
    bool parallel_child = false, joined = false, overlapping = false, ib_cache_valid = false;
    uint64_t att_hash = 0, mesh_kind = 0;
    std::atomic<bool> mesh_drew{false};
    VkRenderPass mesh_again = VK_NULL_HANDLE, active_render_pass = VK_NULL_HANDLE;
    VkFramebuffer active_fb = VK_NULL_HANDLE;
    VkRect2D overlap_area{};
    uint32_t prof_draws = 0, vis_active = 0;
};
void vis_draw_left_out(MlrMTLRenderCommandEncoder*) {}
void adopt_cb_transient(MlrMTLCommandBuffer* cb, objc::ObjcObject* o, bool) { cb->keep.push_back(o); }
struct CmdOwnedHandles {
    std::vector<VkCommandBuffer> prior_cmds;
    std::vector<uint8_t> prior_alone;
};
std::unordered_map<const void*, CmdOwnedHandles> g_cmd_handles;
namespace pass_overlap {
bool on() { return true; }
}
constexpr int kHotCmdBufAllocs = 0;
void hot_add(int) {}
bool log_first_time(const char* what) {
    static std::unordered_set<std::string> s_seen;
    return s_seen.insert(what).second;
}

#include "graphics/metal/metal_runtime_mesh_fallback.inl"

void vis_end_active_locked(MlrMTLRenderCommandEncoder* enc) { enc->vis_active = 0; }
VkCommandBuffer begun(VkCommandPool pool, VkCommandBufferLevel level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, const VkCommandBufferInheritanceInfo* in = nullptr) {
    const VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool, level, 1};
    VkCommandBuffer cmd;
    CHECK(vkAllocateCommandBuffers(g_vk->device(), &ai, &cmd));
    const VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                      VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT | (in ? VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT : 0u), in};
    CHECK(vkBeginCommandBuffer(cmd, &bi));
    return cmd;
}
// As in metal_runtime_rec_draw_dispatch.inl
bool start_next_chunk_locked(MlrMTLCommandBuffer* cb, bool alone, const char*) {
    CHECK(vkEndCommandBuffer(cb->cmd));
    g_cmd_handles[cb].prior_cmds.push_back(cb->cmd);
    g_cmd_handles[cb].prior_alone.push_back(alone);
    ++cb->chunk_n;
    cb->cmd = begun(cb->pool);
    const VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
    vkCmdPipelineBarrier(cb->cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    return true;
}
}  // namespace
}  // namespace machlator::gfx::metal

using namespace machlator::gfx::metal;

static std::map<std::string, std::string> g_args;
static std::string arg(const char* k, const char* def = "") {
    const auto it = g_args.find(k);
    return it == g_args.end() ? def : it->second;
}
template <class T>
static std::vector<T> read_file(const std::string& path) {
    std::vector<T> out;
    if (FILE* f = path.empty() ? nullptr : std::fopen(path.c_str(), "rb")) {
        std::fseek(f, 0, SEEK_END);
        out.resize(static_cast<size_t>(std::ftell(f)) / sizeof(T));
        std::rewind(f);
        EXPECT(std::fread(out.data(), sizeof(T), out.size(), f) == out.size());
        std::fclose(f);
    }
    return out;
}

constexpr uint32_t kSize = 64;
static VkDevice dev;
static VkQueue queue;
static VkCommandPool pool;
static VkRenderPass clears, loads;
static VkFramebuffer fb;
static VkImage img;
static VkPipeline pipeline;
static vk::VkAllocatedBuffer tables, picture, count;
static uint64_t groups[3];
static std::shared_ptr<mesh_fallback::Made> made;

struct Frame {  // a command buffer of the game
    MlrMTLCommandBuffer cb;
    Frame() {
        cb.pool = pool;
        cb.cmd = begun(pool);
        g_cmd_handles[&cb] = {};
    }
    std::vector<VkCommandBuffer> cmds;  // submitted
    // What the commit submits, in this order.
    std::vector<float> done() {
        commit(picture.buffer);
        return completed(picture);
    }
    void commit(VkBuffer to) {
        VkImageMemoryBarrier ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT, VK_IMAGE_LAYOUT_GENERAL,
                                VK_IMAGE_LAYOUT_GENERAL, 0, 0, img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        vkCmdPipelineBarrier(cb.cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &ib);
        const VkBufferImageCopy copy{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {kSize, kSize, 1}};
        vkCmdCopyImageToBuffer(cb.cmd, img, VK_IMAGE_LAYOUT_GENERAL, to, 1, &copy);
        // cb_host_barrier_locked
        const VkMemoryBarrier host{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
        vkCmdPipelineBarrier(cb.cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &host, 0, nullptr, 0, nullptr);
        CHECK(vkEndCommandBuffer(cb.cmd));
        CmdOwnedHandles h = std::move(g_cmd_handles[&cb]);
        g_cmd_handles.erase(&cb);
        EXPECT(h.prior_cmds.size() == cb.chunk_n && h.prior_alone.size() == cb.chunk_n);  // positions of events count by it
        h.prior_cmds.push_back(cb.cmd);
        cb.committed = true;
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = static_cast<uint32_t>(h.prior_cmds.size());
        si.pCommandBuffers = h.prior_cmds.data();
        CHECK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
        cmds = std::move(h.prior_cmds);
        ++g_present_count;
    }
    std::vector<float> completed(const vk::VkAllocatedBuffer& from) {
        CHECK(vkQueueWaitIdle(queue));
        for (objc::ObjcObject* o : cb.keep) objc::release_object(o);
        EXPECT(!cb.mesh_work);
        vkFreeCommandBuffers(dev, pool, static_cast<uint32_t>(cmds.size()), cmds.data());
        const auto* const p = static_cast<const float*>(from.mapped);
        return {p, p + kSize * kSize * 4};
    }
};

struct Pass {  // as cb_render_encoder_impl and enc_end_encoding
    Frame& f;
    MlrMTLRenderCommandEncoder enc;
    bool place;
    Pass(Frame& frame, uint64_t targets, bool kept, bool parallel = false) : f(frame) {
        enc.cmd_buf = enc.rec = &f.cb;
        enc.att_hash = targets;
        place = mesh_fallback::expected(&enc, targets, {}, {kSize, static_cast<uint32_t>(kSize + targets / 100)});  // the hundreds: another kind
        if (kept && !parallel) enc.mesh_again = loads;
        enc.active_fb = fb;
        enc.active_render_pass = clears;
        enc.overlap_area = {{0, 0}, {kSize, kSize}};
        if (place) EXPECT(mesh_fallback::open_locked(&f.cb));
        const VkClearValue zero{};
        const VkRenderPassBeginInfo bi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, nullptr, clears, fb, enc.overlap_area, 1, &zero};
        vkCmdBeginRenderPass(f.cb.cmd, &bi, parallel ? VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS : VK_SUBPASS_CONTENTS_INLINE);
    }
    void rect() {  // an ordinary draw: the lower right corner
        const VkClearAttachment a{VK_IMAGE_ASPECT_COLOR_BIT, 0, {{{5, 5, 5, 5}}}};
        const VkClearRect r{{{48, 48}, {16, 16}}, 0, 1};
        vkCmdClearAttachments(f.cb.cmd, 1, &a, 1, &r);
        ++enc.prof_draws;
    }
    static std::string mesh(MlrMTLRenderCommandEncoder* e, bool indirect = false) {  // "" or why it was left out
        PushConstantsData pc{};
        pc.vs_args_bda = tables.device_address;
        pc.cs_args_bda = tables.device_address + 65536;
        std::string why;
        mesh_fallback::root_of(e)->mesh_drew = true;
        mesh_fallback::Drawn from;
        if (!mesh_fallback::place_locked(e, why) ||
            !mesh_fallback::add_draw(e, made, pc, groups, indirect ? count.device_address : 0, from, why)) return why;
        pc.vs_args_bda = from.head;
        vkCmdBindPipeline(e->rec->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        vkCmdBindDescriptorSets(e->rec->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_shared_pipeline_layout, 0, 1, &g_bindless_set, 0, nullptr);
        vkCmdPushConstants(e->rec->cmd, g_shared_pipeline_layout, VK_SHADER_STAGE_ALL, 0, sizeof(pc), &pc);
        mesh_fallback::draw_locked(e, *made, from);
        ++e->prof_draws;
        return "";
    }
    std::string mesh(bool indirect = false) { return mesh(&enc, indirect); }
    void end() {
        vkCmdEndRenderPass(f.cb.cmd);
        mesh_fallback::pass_ended_locked(&enc);
    }
};

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (const size_t eq = a.find('='); eq != std::string::npos) g_args[a.substr(0, eq)] = a.substr(eq + 1);
    }
    const auto three = [](const char* k, auto (&to)[3]) {
        unsigned v[3] = {1, 1, 1};
        std::sscanf(arg(k, "1,1,1").c_str(), "%u,%u,%u", &v[0], &v[1], &v[2]);
        for (int i = 0; i < 3; ++i) to[i] = v[i];
    };
    three("groups", groups);

    // The device
    const VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "mesh_runtime", 1, nullptr, 0, VK_API_VERSION_1_3};
    const VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app};
    VkInstance inst;
    CHECK(vkCreateInstance(&ici, nullptr, &inst));
    vk::VkContext ctx;
    uint32_t n = 1;
    vkEnumeratePhysicalDevices(inst, &n, &ctx.pd);
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(ctx.pd, &props);
    if (props.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU) return 3;
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &f13};
    VkPhysicalDeviceVulkan11Features f11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &f12};
    VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f11};
    vkGetPhysicalDeviceFeatures2(ctx.pd, &f2);
    const float prio = 1.0f;
    const VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 1, &prio};
    const VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f2, 0, 1, &qci};
    CHECK(vkCreateDevice(ctx.pd, &dci, nullptr, &dev));
    ctx.dev = dev;
    g_vk = &ctx;
    vkGetDeviceQueue(dev, 0, 0, &queue);
    const VkCommandPoolCreateInfo cpi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    CHECK(vkCreateCommandPool(dev, &cpi, nullptr, &pool));

    const VkDescriptorSetLayoutBinding tb[2] = {{0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 16, VK_SHADER_STAGE_ALL, nullptr},
                                                {1, VK_DESCRIPTOR_TYPE_SAMPLER, 16, VK_SHADER_STAGE_ALL, nullptr}};
    const VkDescriptorSetLayoutCreateInfo sli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 2, tb};
    VkDescriptorSetLayout sl;
    CHECK(vkCreateDescriptorSetLayout(dev, &sli, nullptr, &sl));
    const VkDescriptorPoolSize dps[2] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 16}, {VK_DESCRIPTOR_TYPE_SAMPLER, 16}};
    const VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 1, 2, dps};
    VkDescriptorPool dp;
    CHECK(vkCreateDescriptorPool(dev, &dpi, nullptr, &dp));
    const VkDescriptorSetAllocateInfo dsi{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, dp, 1, &sl};
    CHECK(vkAllocateDescriptorSets(dev, &dsi, &g_bindless_set));
    const VkPushConstantRange pcr{VK_SHADER_STAGE_ALL, 0, 256};
    const VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &sl, 1, &pcr};
    CHECK(vkCreatePipelineLayout(dev, &pli, nullptr, &g_shared_pipeline_layout));

    // The picture, and the pass into it with a cleared and with a loaded beginning
    const VkFormat format = VK_FORMAT_R32G32B32A32_SFLOAT;
    VkImageCreateInfo imi{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    imi.imageType = VK_IMAGE_TYPE_2D;
    imi.format = format;
    imi.extent = {kSize, kSize, 1};
    imi.mipLevels = imi.arrayLayers = 1;
    imi.samples = VK_SAMPLE_COUNT_1_BIT;
    imi.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    CHECK(vkCreateImage(dev, &imi, nullptr, &img));
    VkMemoryRequirements r;
    vkGetImageMemoryRequirements(dev, img, &r);
    const VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, r.size, ctx.type_of(r.memoryTypeBits, 1)};
    VkDeviceMemory mem;
    CHECK(vkAllocateMemory(dev, &mai, nullptr, &mem));
    CHECK(vkBindImageMemory(dev, img, mem, 0));
    const VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, img, VK_IMAGE_VIEW_TYPE_2D, format, {}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkImageView view;
    CHECK(vkCreateImageView(dev, &vci, nullptr, &view));
    for (VkRenderPass* rp : {&clears, &loads}) {
        const VkAttachmentDescription ad{0, format, VK_SAMPLE_COUNT_1_BIT, rp == &clears ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD,
                                         VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
                                         rp == &clears ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL};
        const VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_GENERAL};
        VkSubpassDescription sub{};
        sub.colorAttachmentCount = 1;
        sub.pColorAttachments = &ref;
        const VkRenderPassCreateInfo rpi{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, nullptr, 0, 1, &ad, 1, &sub};
        CHECK(vkCreateRenderPass(dev, &rpi, nullptr, rp));
    }
    const VkFramebufferCreateInfo fbi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, nullptr, 0, clears, 1, &view, kSize, kSize, 1};
    CHECK(vkCreateFramebuffer(dev, &fbi, nullptr, &fb));
    const VkBufferUsageFlags any = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    ctx.create_buffer(2 * 65536, any, 6, tables);
    ctx.create_buffer(kSize * kSize * 16, any, 6, picture);
    ctx.create_buffer(64, any, 6, count);
    std::memset(tables.mapped, 0, tables.size);
    for (int i = 0; i < 3; ++i) static_cast<uint32_t*>(count.mapped)[i] = static_cast<uint32_t>(groups[i]);
    const int own_buffers = ctx.buffers;

    // The pipelines, as meshdesc::compile makes them
    EXPECT(mesh_fallback::on() && mesh_fallback::steps_ready());
    auto object = read_file<uint32_t>(arg("object")), mesh = read_file<uint32_t>(arg("mesh")), fragment = read_file<uint32_t>(arg("fragment"));
    const MeshOutputs out = read_mesh_outputs(mesh);
    const ShaderFacts fs = read_shader_facts(fragment, ShaderStage::Fragment, true);
    const VaryingLink link = link_varyings(out.mask, out.tags, fs.frag_input_mask, fs.varying_tags);
    if (link.moved) move_varying_outputs(mesh, link);
    MeshLayout keep;
    EXPECT(!mesh_layout(mesh, fs.frag_input_mask, false, 31, keep) && !keep.pulls());
    MeshAsCompute o;
    if (!object.empty()) o = object_within(object, 4, std::strtoull(arg("room", "32768").c_str(), nullptr, 0) / 4);
    EXPECT(!o.why_not && (arg("room").empty() || o.payload_units));
    EXPECT(!mesh_as_compute(mesh, keep, !object.empty()).why_not);
    made = std::make_shared<mesh_fallback::Made>();
    made->corners = keep.corners;
    made->flags = keep.head_flags();
    made->prim_bytes = keep.prim_bytes();
    made->payload_units = o.payload_units;
    made->fetches = true;
    for (int s = 0; s < 2; ++s) {
        const auto& words = s == 0 ? object : mesh;
        if (words.empty()) continue;
        uint32_t size[3];
        three(s == 0 ? "osize" : "msize", size);
        const VkSpecializationMapEntry entries[3] = {{0, 0, 4}, {1, 4, 4}, {2, 8, 4}};
        const VkSpecializationInfo info{3, entries, 12, size};
        made->stage[s] = mesh_fallback::pipe_of(words, info, "a function", nullptr);
        EXPECT(made->stage[s] && made->stage[s] == mesh_fallback::pipe_of(words, info, "the same", nullptr));
    }
    {
        std::vector<uint32_t> vertex = mesh_vertex_function(keep);
        fill_varying_outputs(vertex, link);
        VkShaderModule vm, fm;
        CHECK(make_translated_module(vertex, &vm));
        CHECK(make_translated_module(fragment, &fm));
        const VkPipelineShaderStageCreateInfo stages[2] = {
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vm, "main"},
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fm, "main"}};
        const VkVertexInputBindingDescription vb{0, keep.vertex_units() * 16, VK_VERTEX_INPUT_RATE_VERTEX};
        std::vector<VkVertexInputAttributeDescription> va;
        for (uint32_t k = 0; k < keep.vertex_units(); ++k) va.push_back({k, 0, VK_FORMAT_R32G32B32A32_SFLOAT, k * 16});
        const VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, nullptr, 0, 1, &vb,
                                                      static_cast<uint32_t>(va.size()), va.data()};
        const VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
        const VkViewport vp{0, 0, kSize, kSize, 0, 1};
        const VkRect2D area{{0, 0}, {kSize, kSize}};
        const VkPipelineViewportStateCreateInfo vs{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0, 1, &vp, 1, &area};
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState att{};
        att.colorWriteMask = 15;
        VkPipelineColorBlendStateCreateInfo bs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        bs.attachmentCount = 1;
        bs.pAttachments = &att;
        VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        gp.stageCount = 2;
        gp.pStages = stages;
        gp.pVertexInputState = &vi;
        gp.pInputAssemblyState = &ia;
        gp.pViewportState = &vs;
        gp.pRasterizationState = &rs;
        gp.pMultisampleState = &ms;
        gp.pColorBlendState = &bs;
        gp.layout = g_shared_pipeline_layout;
        gp.renderPass = clears;
        CHECK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gp, nullptr, &pipeline));
    }

    // What one draw looks like, alone and over the corner; and the corner alone.
    const std::vector<float> alone = read_file<float>(arg("pixels"));
    EXPECT(alone.size() == kSize * kSize * 4);
    std::vector<float> both = alone, corner(alone.size());
    for (uint32_t i = 0; i < kSize * kSize; ++i) {
        if (i % kSize < 48 || i / kSize < 48) continue;
        std::fill_n(corner.begin() + i * 4, 4, 5.0f);
        if (std::all_of(alone.begin() + i * 4, alone.begin() + i * 4 + 4, [](float v) { return v == 0; })) std::fill_n(both.begin() + i * 4, 4, 5.0f);
    }
    mesh_fallback::g_active = true;
    const auto ended_for = [] { return mesh_fallback::g_ended_for.load(); };

    // Nobody expects the draw: the pass is ended and gone on with, what it drew before stays. The next time it has its place.
    for (int frame = 0; frame < 3; ++frame) {
        Frame f;
        const uint64_t ended = ended_for();
        Pass p(f, 1, true);
        EXPECT(p.place == (frame > 0));
        p.rect();
        EXPECT(p.mesh(frame == 2) == "");
        p.end();
        EXPECT(ended_for() - ended == (frame == 0 ? 1 : 0));
        EXPECT(f.cb.chunk_n == 2);  // what was before, the compute work
        EXPECT(mesh_fallback::first_chunk(&f.cb) == 1);  // a wait for an event that comes now holds that back too
        EXPECT(f.done() == both);
    }
    // A pass that has a place and no such draw: nothing goes there.
    {
        Frame f;
        Pass p(f, 1, true);
        EXPECT(p.place);
        p.rect();
        p.end();
        EXPECT(f.cb.chunk_n == 1 && mesh_fallback::first_chunk(&f.cb) == 1);
        EXPECT(f.done() == corner);
    }
    // Contents that are not stored: the draw is left out once.
    for (int frame = 0; frame < 2; ++frame) {
        Frame f;
        Pass p(f, 100, false);
        EXPECT(p.place == (frame > 0));
        p.rect();
        const std::string why = p.mesh();
        EXPECT(why.empty() == (frame > 0) && (frame > 0 || why.find("cannot be ended") != std::string::npos));
        p.end();
        EXPECT(f.done() == (frame ? both : corner));
    }
    // Barriers. Behind one for what only the functions of other draws write, the pass goes on; behind one for more, it is ended.
    // In front of the first draw of a pass there is nothing to wait for.
    {
        Frame f;
        Pass p(f, 1, true);
        const uint64_t ended = ended_for();
        EXPECT(mesh_fallback::barrier(&p.enc, 2, 16));
        EXPECT(p.mesh() == "");
        EXPECT(mesh_fallback::barrier(&p.enc, 16, 8 | 16));
        EXPECT(p.mesh() == "" && p.mesh() == "");
        EXPECT(f.cb.mesh_work->jobs.size() == 3 && !f.cb.mesh_work->jobs[0].waits && f.cb.mesh_work->jobs[1].waits && !f.cb.mesh_work->jobs[2].waits);
        EXPECT(ended_for() == ended);
        EXPECT(!mesh_fallback::barrier(&p.enc, 1 | 16, 2 | 16));  // vertex and fragment stage wait for one another too
        p.rect();
        EXPECT(ended_for() == ended);
        EXPECT(p.mesh() == "" && ended_for() == ended + 1 && f.cb.mesh_work->jobs.size() == 1);
        EXPECT(mesh_fallback::barrier(&p.enc, 2, 1) == false && p.mesh() == "" && ended_for() == ended + 1);
        p.end();
        EXPECT(f.cb.chunk_n == 4);
        EXPECT(f.done() == both);
    }
    // Two passes in one command buffer, the second into the same picture.
    {
        Frame f;
        for (int k = 0; k < 2; ++k) {
            Pass p(f, 1, true);
            p.rect();
            EXPECT(p.mesh() == "");
            p.end();
        }
        EXPECT(f.cb.chunk_n == 4 && mesh_fallback::first_chunk(&f.cb) == 3);
        EXPECT(start_next_chunk_locked(&f.cb, false) && mesh_fallback::first_chunk(&f.cb) == 5);
        EXPECT(f.done() == both);
    }
    // Command buffers recorded at the same time, in the queue at the same time: all in the one arena, each with its own picture. The
    // draws of one are more than the other's, so that what they leave there is elsewhere.
    {
        const auto arena = mesh_fallback::g_arena;
        const int there = ctx.buffers;
        constexpr int kMany = 6;
        vk::VkAllocatedBuffer to[kMany];
        std::unique_ptr<Frame> f[kMany];
        std::unique_ptr<Pass> p[kMany];
        for (int i = 0; i < kMany; ++i) {
            ctx.create_buffer(picture.size, any, 6, to[i]);
            f[i] = std::make_unique<Frame>();
            p[i] = std::make_unique<Pass>(*f[i], 1, true);
            if (i % 2) p[i]->rect();
        }
        for (int k = 0; k < 3; ++k) {
            for (int i = 0; i < kMany; ++i) {
                if (k <= i % 3) EXPECT(p[i]->mesh() == "");
            }
        }
        for (int i = 0; i < kMany; ++i) {
            EXPECT(f[i]->cb.mesh_work->arenas.size() == 1 && f[i]->cb.mesh_work->arenas[0] == arena);
            p[i]->end();
        }
        for (int i = 0; i < kMany; ++i) f[i]->commit(to[i].buffer);
        for (int i = 0; i < kMany; ++i) {
            EXPECT(f[i]->completed(to[i]) == (i % 2 ? both : alone));
            ctx.destroy_buffer(to[i]);
        }
        EXPECT(mesh_fallback::g_arena == arena && ctx.buffers - there <= kMany);  // their heads' memory, some of it new
    }
    // A parallel encoder: three threads, each with a secondary command buffer.
    // With the payloads' places in it the first arena is too small for all 24 draws: that is said, and a later one is large enough.
    bool whole = false;
    for (int frame = 0; frame < (o.payload_units ? 5 : 2); ++frame) {
        const size_t lines = g_log.size();
        Frame f;
        Pass p(f, 200, true, /*parallel=*/true);
        EXPECT(p.place == (frame > 0));
        MlrMTLCommandBuffer rec[3];
        VkCommandPool pools[3];
        std::vector<std::thread> threads;
        std::atomic<int> left{0};
        const VkCommandBufferInheritanceInfo in{VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO, nullptr, clears, 0, fb};
        for (int t = 0; t < 3; ++t) {
            CHECK(vkCreateCommandPool(dev, &cpi, nullptr, &pools[t]));
            rec[t].cmd = begun(pools[t], VK_COMMAND_BUFFER_LEVEL_SECONDARY, &in);
            threads.emplace_back([&, t] {
                MlrMTLRenderCommandEncoder e;
                e.cmd_buf = &f.cb;
                e.rec = &rec[t];
                e.parallel_child = true;
                e.parallel_root = &p.enc;
                for (int k = 0; k < 8; ++k) left += !Pass::mesh(&e).empty();
                CHECK(vkEndCommandBuffer(rec[t].cmd));
            });
        }
        for (auto& t : threads) t.join();
        EXPECT(left == (frame ? 0 : 24));
        for (auto& c : rec) vkCmdExecuteCommands(f.cb.cmd, 1, &c.cmd);
        p.end();
        const auto got = f.done();
        const bool said = std::any_of(g_log.begin() + static_cast<ptrdiff_t>(lines), g_log.end(), [](const std::string& l) { return l.find("asked for") != std::string::npos; });
        EXPECT(!said || (o.payload_units && frame && !whole));
        if (!said) EXPECT(got == (frame ? alone : std::vector<float>(alone.size())));
        whole = frame && !said;
        for (VkCommandPool q : pools) vkDestroyCommandPool(dev, q, nullptr);
    }
    EXPECT(whole);
    // More than the arena holds: said in the log, nothing breaks, and the ones after it are large enough.
    if (const uint32_t many = static_cast<uint32_t>(std::atoi(arg("overflow", "0").c_str()))) {
        const uint64_t before = std::exchange(groups[0], 700);
        for (int frame = 0; frame < 2; ++frame) {
            const size_t lines = g_log.size();
            Frame f;
            Pass p(f, 1, true);
            for (uint32_t k = 0; k < many; ++k) EXPECT(p.mesh() == "");
            p.end();
            const auto got = f.done();
            const bool said = std::any_of(g_log.begin() + static_cast<ptrdiff_t>(lines), g_log.end(), [](const std::string& l) { return l.find("asked for") != std::string::npos; });
            EXPECT(said == (frame == 0));
            for (size_t i = 0; i < alone.size(); ++i) EXPECT(alone[i] == 0 || got[i] == alone[i]);  // the first draw has its memory
        }
        groups[0] = before;
        EXPECT(mesh_fallback::g_plan.next() > MeshArenaPlan::kLeast);
        // A larger one becomes everybody's while others are on the way with the one before it, which goes with the last of them.
        mesh_fallback::g_plan = {};
        const std::weak_ptr<mesh_fallback::Arena> before_it = mesh_fallback::g_arena;
        std::deque<std::unique_ptr<Frame>> way;
        size_t arenas = 0;
        const auto count = [&] {
            size_t n = 0;
            for (const auto& [at, size] : g_ranges) n += size >= MeshArenaPlan::kLeast;
            arenas = std::max(arenas, n);
        };
        for (int frame = 0; frame < 9; ++frame) {
            Frame& f = *way.emplace_back(std::make_unique<Frame>());
            Pass p(f, 1, true);
            groups[0] = frame < 3 ? before : 700;
            for (uint32_t k = 0; k < (frame < 3 ? 1 : many); ++k) EXPECT(p.mesh() == "");
            p.end();
            f.commit(picture.buffer);
            count();
            if (way.size() > 2) {
                way.front()->completed(picture);
                way.pop_front();
                count();
            }
        }
        while (!way.empty()) {
            const auto got = way.front()->completed(picture);
            way.pop_front();
            for (size_t i = 0; i < alone.size(); ++i) EXPECT(alone[i] == 0 || got[i] == alone[i]);
        }
        groups[0] = before;
        EXPECT(before_it.expired() && arenas <= 3 && mesh_fallback::g_arena.use_count() == 1);
        count();
    }
    // One that is never committed gives its memory back, and nothing keeps any once no such draw comes for a while.
    {
        Frame f;
        Pass p(f, 1, true);
        EXPECT(p.mesh() == "");
        for (objc::ObjcObject* o : f.cb.keep) objc::release_object(o);
        g_cmd_handles.erase(&f.cb);
    }
    EXPECT(ctx.buffers > own_buffers && !g_ranges.empty());
    g_present_count += 1000;
    MlrMTLRenderCommandEncoder later;
    mesh_fallback::expected(&later, 7, {}, {1, 1});
    EXPECT(ctx.buffers == own_buffers && g_ranges.empty());
    made.reset();
    EXPECT(g_retired == (object.empty() ? 1 : 2));
    std::printf("runtime part: right, %llu passes ended for a draw\n", static_cast<unsigned long long>(ended_for()));
    std::fflush(stdout);
    _exit(0);
}
