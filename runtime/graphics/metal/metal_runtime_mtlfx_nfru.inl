// Part of metal_runtime_mtlfx_fsrfg.inl (included inside namespace fsrfg, before its State): the neural frame generator.
//
// Frame generation of the kind of Arm's NFRU v1 (set_present_fg_engine 2). Its place in the frame is that of FSR 3.1's step 3:
// the prepared depth and vectors, the optical flow, the scene change detection and the mask of the interface are fsrfg's. The
// passes here (runtime/third_party/nfru, compiled by tools/build_fsr3_shaders.py) find the camera from the game's vectors, move
// the vectors and the flow to the time of the generated frame and write the network's input: four colours, two depths, two masks
// of uncovered ground, a quarter of the picture's size. The network runs on the phone's NPU (graphics/nfru/nfru_host.hpp) while
// the command buffer waits for an event, and the last pass adds up the four colours with the weights it gives.
//
// Whatever is missing (the network's file, the NPU's, a frame before this one, the network's own preparation), the frame is
// made by FSR 3.1's passes: record() decides per frame.
namespace nf {

constexpr uint32_t kCameraSpv[] = {
#include "shaders/nfru_camera.spv.inc"
};
constexpr uint32_t kWarpMotionSpv[] = {
#include "shaders/nfru_warp_motion.spv.inc"
};
constexpr uint32_t kWarpFlowSpv[] = {
#include "shaders/nfru_warp_flow.spv.inc"
};
constexpr uint32_t kFillMotionSpv[] = {
#include "shaders/nfru_fill_motion.spv.inc"
};
constexpr uint32_t kFillFlowSpv[] = {
#include "shaders/nfru_fill_flow.spv.inc"
};
constexpr uint32_t kPrepareSpv[] = {
#include "shaders/nfru_prepare.spv.inc"
};
constexpr uint32_t kBlendSpv[] = {
#include "shaders/nfru_blend.spv.inc"
};
constexpr uint32_t kBlend16Spv[] = {
#include "shaders/nfru_blend_f16.spv.inc"
};

// In the order of nfru_bindings.inc.
enum Prog : uint32_t { kCamera, kWarpMotion, kWarpFlow, kFillMotion, kFillFlow, kPrepare, kBlend, kBlend16, kProgs };
constexpr const uint32_t* kSpv[kProgs] = {kCameraSpv,   kWarpMotionSpv, kWarpFlowSpv, kFillMotionSpv,
                                          kFillFlowSpv, kPrepareSpv,    kBlendSpv,    kBlend16Spv};
constexpr size_t kSpvBytes[kProgs] = {sizeof(kCameraSpv),   sizeof(kWarpMotionSpv), sizeof(kWarpFlowSpv), sizeof(kFillMotionSpv),
                                      sizeof(kFillFlowSpv), sizeof(kPrepareSpv),    sizeof(kBlendSpv),    sizeof(kBlend16Spv)};
constexpr Binding kBindings[] = {
#include "shaders/nfru_bindings.inc"
};

enum Res : uint8_t {
    kDilatedDepth, kDilatedVectors, kPrevious, kCurrent, kInterface, kOpticalFlow, kSceneChange, kTarget,  // fsrfg's
    kDepthBefore, kDepth, kMovingBefore, kMoving, kMotionCode, kFlowCode, kMotion, kFlow, kReached, kReachedBefore, kWeights,
    kCameraData, kNetInput, kConstants, kClampSampler
};
struct NamedRes {
    const char* name;
    Res res;
};
constexpr NamedRes kNames[] = {
    {"r_dilated_depth", kDilatedDepth}, {"r_dilated_motion_vectors", kDilatedVectors},
    {"r_previous_interpolation_source", kPrevious}, {"r_current_interpolation_source", kCurrent},
    {"r_mlr_hud_mask", kInterface}, {"r_optical_flow", kOpticalFlow}, {"r_optical_flow_scd", kSceneChange}, {"rw_output", kTarget},
    {"r_nf_depth_before", kDepthBefore}, {"r_nf_depth", kDepth}, {"rw_nf_depth", kDepth},
    {"r_nf_moving_before", kMovingBefore}, {"rw_nf_moving", kMoving},
    {"r_nf_motion_code", kMotionCode}, {"rw_nf_motion_code", kMotionCode}, {"r_nf_flow_code", kFlowCode}, {"rw_nf_flow_code", kFlowCode},
    {"r_nf_motion", kMotion}, {"rw_nf_motion", kMotion}, {"r_nf_flow", kFlow}, {"rw_nf_flow", kFlow},
    {"r_nf_reached", kReached}, {"rw_nf_reached", kReached},
    {"r_nf_reached_before", kReachedBefore}, {"rw_nf_reached_before", kReachedBefore}, {"r_nf_weights", kWeights},
    {"rw_nf_camera", kCameraData}, {"rw_nf_input", kNetInput}, {"cbNF", kConstants}, {"s_LinearClamp", kClampSampler},
};

// cbNF (std140) in nfru_common.h.
struct Constants {
    int32_t output[2], render[2], grid[2], net[2], flow[2];
    uint32_t transfer, flags, seed;
    float clip_separation, clip_power, answer_step;
};
static_assert(sizeof(Constants) == 64 && sizeof(Constants) <= kBlock, "must match cbNF in nfru_common.h");
constexpr uint32_t kFlagReset = 1u, kFlagInterface = 2u;
constexpr VkDeviceSize kCameraBytes = 144;  // two matrices and four numbers

// --- pipelines --------------------------------------------------------------------------------------------------
struct Bound {
    uint32_t binding;
    Kind kind;
    Res res;
};
std::mutex g_make_mtx;
VkDevice g_of = VK_NULL_HANDLE;  // the device of all below
bool g_made = false;
VkDescriptorSetLayout g_set_layout[kProgs]{};
VkPipelineLayout g_pipe_layout[kProgs]{};
VkPipeline g_pipes[kProgs]{};
VkDescriptorPool g_set_pool = VK_NULL_HANDLE;
VkDescriptorSet g_set[kProgs][kFrames]{};
vk::VkAllocatedBuffer g_camera{};  // written and read by the GPU alone
std::vector<Bound> g_bound[kProgs];
// How long the command buffers stood still for the network.
VkQueryPool g_times = VK_NULL_HANDLE;
double g_tick_ms = 0;
uint64_t g_tick_mask = 0;

void forget_pipelines() {
    for (uint32_t p = 0; p < kProgs; ++p) {
        g_set_layout[p] = VK_NULL_HANDLE;
        g_pipe_layout[p] = VK_NULL_HANDLE;
        g_pipes[p] = VK_NULL_HANDLE;
        for (VkDescriptorSet& set : g_set[p]) set = VK_NULL_HANDLE;
    }
    g_set_pool = VK_NULL_HANDLE;
    g_camera = {};
    g_times = VK_NULL_HANDLE;
    g_tick_ms = 0;
    g_tick_mask = 0;
}

// Only for handles of the context's present device: g_vk->destroy_buffer destroys with it.
void destroy_pipelines(VkDevice dev) {
    for (uint32_t p = 0; p < kProgs; ++p) {
        if (g_pipes[p] != VK_NULL_HANDLE) vkDestroyPipeline(dev, g_pipes[p], nullptr);
        if (g_pipe_layout[p] != VK_NULL_HANDLE) vkDestroyPipelineLayout(dev, g_pipe_layout[p], nullptr);
        if (g_set_layout[p] != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(dev, g_set_layout[p], nullptr);
    }
    if (g_set_pool != VK_NULL_HANDLE) vkDestroyDescriptorPool(dev, g_set_pool, nullptr);
    if (g_camera.buffer != VK_NULL_HANDLE) g_vk->destroy_buffer(g_camera);
    if (g_times != VK_NULL_HANDLE) vkDestroyQueryPool(dev, g_times, nullptr);
    forget_pipelines();
}

// On the network's own thread (nfru::open), after fsrfg's ensure(). Null = they are there, else why not.
const char* pipelines() {
    std::lock_guard lock(g_make_mtx);
    const VkDevice dev = g_vk->device();
    if (g_made && g_of == dev) return nullptr;
    if (g_of == dev) {
        destroy_pipelines(dev);
    } else {
        forget_pipelines();  // another device: the old handles died with theirs, none is destroyed with this one
    }
    g_of = dev;
    g_made = false;
    const auto failed = [dev](const char* why) {
        destroy_pipelines(dev);
        return why;
    };
    uint32_t counts[kKinds]{};
    for (std::vector<Bound>& b : g_bound) b.clear();
    for (const Binding& b : kBindings) {
        const NamedRes* n = std::find_if(std::begin(kNames), std::end(kNames),
                                         [&](const NamedRes& x) { return std::strcmp(x.name, b.name) == 0; });
        if (n == std::end(kNames)) {
            MLR_LOGE(kTag, "NFRU: pass %u binding %u '%s' is not mapped to a resource", b.pass, b.binding, b.name);
            return failed("its passes have a binding nobody knows");
        }
        g_bound[b.pass].push_back({b.binding, b.kind, n->res});
        ++counts[b.kind];
    }
    bool ok = true;
    VkShaderModule sm[kProgs]{};
    VkComputePipelineCreateInfo cpci[kProgs]{};
    for (uint32_t p = 0; p < kProgs && ok; ++p) {
        VkDescriptorSetLayoutBinding lb[16]{};
        VkDescriptorBindingFlags bf[16]{};
        const uint32_t n = static_cast<uint32_t>(g_bound[p].size());
        if (n > 16) {
            for (VkShaderModule m : sm) {
                if (m != VK_NULL_HANDLE) vkDestroyShaderModule(dev, m, nullptr);
            }
            return failed("too many bindings in one of its passes");
        }
        for (uint32_t i = 0; i < n; ++i) {
            const Bound& u = g_bound[p][i];
            lb[i] = {u.binding, vk_type(u.kind), 1, VK_SHADER_STAGE_COMPUTE_BIT, u.kind == fsrfg::kSampler ? &g_sampler : nullptr};
            bf[i] = u.kind == kSampled || u.kind == kStorage ? VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT : 0;  // as in ensure()
        }
        VkDescriptorSetLayoutBindingFlagsCreateInfo dbf{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO};
        dbf.bindingCount = n;
        dbf.pBindingFlags = bf;
        VkDescriptorSetLayoutCreateInfo dlci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        dlci.pNext = &dbf;
        dlci.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
        dlci.bindingCount = n;
        dlci.pBindings = lb;
        VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        smci.codeSize = kSpvBytes[p];
        smci.pCode = kSpv[p];
        ok = vkCreateDescriptorSetLayout(dev, &dlci, nullptr, &g_set_layout[p]) == VK_SUCCESS;
        const VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &g_set_layout[p], 0, nullptr};
        ok = ok && vkCreatePipelineLayout(dev, &plci, nullptr, &g_pipe_layout[p]) == VK_SUCCESS &&
             vkCreateShaderModule(dev, &smci, nullptr, &sm[p]) == VK_SUCCESS;
        cpci[p].sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        cpci[p].stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm[p], "main", nullptr};
        cpci[p].layout = g_pipe_layout[p];
    }
    ok = ok && vkCreateComputePipelines(dev, g_vk->pipeline_cache(), kProgs, cpci, nullptr, g_pipes) == VK_SUCCESS;
    for (VkShaderModule m : sm) {
        if (m != VK_NULL_HANDLE) vkDestroyShaderModule(dev, m, nullptr);
    }
    if (ok) {
        VkDescriptorPoolSize ps[kKinds];
        uint32_t nps = 0;
        for (uint32_t k = 0; k < kKinds; ++k) {
            if (counts[k]) ps[nps++] = {vk_type(static_cast<Kind>(k)), counts[k] * kFrames};
        }
        VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dpci.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
        dpci.maxSets = kProgs * kFrames;
        dpci.poolSizeCount = nps;
        dpci.pPoolSizes = ps;
        ok = vkCreateDescriptorPool(dev, &dpci, nullptr, &g_set_pool) == VK_SUCCESS &&
             g_vk->create_buffer(kCameraBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, g_camera);
    }
    for (uint32_t p = 0; p < kProgs && ok; ++p) {
        VkDescriptorSetLayout layouts[kFrames];
        for (VkDescriptorSetLayout& l : layouts) l = g_set_layout[p];
        const VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, g_set_pool, kFrames, layouts};
        ok = vkAllocateDescriptorSets(dev, &dsai, g_set[p]) == VK_SUCCESS;
        // The uniform block of each ring slot and the camera, for good.
        for (uint32_t slot = 0; slot < kFrames && ok; ++slot) {
            for (const Bound& u : g_bound[p]) {
                if (u.res != kConstants && u.res != kCameraData) continue;
                VkDescriptorBufferInfo bi{g_camera.buffer, 0, kCameraBytes};
                if (u.res == kConstants) bi = {g_ubo.buffer, frame_block(slot, kBlkNeural), sizeof(Constants)};
                VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                w.dstSet = g_set[p][slot];
                w.dstBinding = u.binding;
                w.descriptorCount = 1;
                w.descriptorType = vk_type(u.kind);
                w.pBufferInfo = &bi;
                vkUpdateDescriptorSets(dev, 1, &w, 0, nullptr);
            }
        }
    }
    if (!ok) return failed("its passes could not be made for this GPU");
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(g_vk->physical_device(), &props);
    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk->physical_device(), &nq, nullptr);
    std::vector<VkQueueFamilyProperties> qf(nq);
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk->physical_device(), &nq, qf.data());
    const uint32_t fam = g_vk->graphics_queue_family();
    const uint32_t bits = fam < nq ? qf[fam].timestampValidBits : 0;
    VkQueryPoolCreateInfo qci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qci.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qci.queryCount = kFrames * 2;
    if (bits != 0 && vkCreateQueryPool(dev, &qci, nullptr, &g_times) == VK_SUCCESS) {
        g_tick_ms = props.limits.timestampPeriod * 1e-6;
        g_tick_mask = bits >= 64 ? ~uint64_t{0} : (uint64_t{1} << bits) - 1;
    }
    g_made = true;
    return nullptr;
}

// --- images -----------------------------------------------------------------------------------------------------
// Kept in fsrfg's State: they go with its colours. The two halves of depth and moving take turns with the colours' halves.
struct Images {
    uint32_t gw = 0, gh = 0, nw = 0, nh = 0;  // the grid (half the picture), the network's size
    vk::VkAllocatedImage motion_code{}, flow_code{}, motion{}, flow{}, depth[2]{}, moving[2]{}, reached{}, reached_before{}, weights{};
    bool cleared = false;  // since they were made
    bool history = false;  // depth and moving hold the previous frame's
};
template <typename F>
void for_each_image(Images& im, F&& f) {
    for (vk::VkAllocatedImage* m : {&im.motion_code, &im.flow_code, &im.motion, &im.flow, &im.depth[0], &im.depth[1], &im.moving[0],
                                    &im.moving[1], &im.reached, &im.reached_before, &im.weights}) {
        f(*m);
    }
}
void release(Images& im) {
    for_each_image(im, [](vk::VkAllocatedImage& m) {
        if (m.image != VK_NULL_HANDLE) fgen::release_image(m, VK_NULL_HANDLE);
    });
    im = {};
}
bool ensure_images(Images& im, const nfru::Net& net) {
    if (im.weights.image != VK_NULL_HANDLE && im.nw == net.w && im.nh == net.h && im.gw == (net.out_w + 1) / 2 &&
        im.gh == (net.out_h + 1) / 2) return true;
    static int64_t s_retry_ns = 0;  // present thread
    const int64_t now = mono_now_ns();
    if (now < s_retry_ns) return false;
    release(im);
    const uint32_t gw = (net.out_w + 1) / 2, gh = (net.out_h + 1) / 2;
    if (!make(im.motion_code, gw, gh, VK_FORMAT_R32_UINT, "NFRU vector code") ||
        !make(im.flow_code, net.w, net.h, VK_FORMAT_R32_UINT, "NFRU flow code") ||
        !make(im.motion, gw, gh, VK_FORMAT_R16G16_SFLOAT, "NFRU vectors") ||
        !make(im.flow, net.w, net.h, VK_FORMAT_R16G16_SFLOAT, "NFRU flow") ||
        !make(im.depth[0], gw, gh, VK_FORMAT_R32_SFLOAT, "NFRU depth") ||
        !make(im.depth[1], gw, gh, VK_FORMAT_R32_SFLOAT, "NFRU depth") ||
        !make(im.moving[0], gw, gh, VK_FORMAT_R8_UNORM, "NFRU moving things") ||
        !make(im.moving[1], gw, gh, VK_FORMAT_R8_UNORM, "NFRU moving things") ||
        !make(im.reached, gw, gh, VK_FORMAT_R8_UNORM, "NFRU covered ground") ||
        !make(im.reached_before, gw, gh, VK_FORMAT_R8_UNORM, "NFRU covered ground") ||
        !make(im.weights, net.w, net.h, VK_FORMAT_R8G8B8A8_UNORM, "NFRU weights")) {
        release(im);
        s_retry_ns = now + 5'000'000'000LL;
        return false;
    }
    im.gw = gw;
    im.gh = gh;
    im.nw = net.w;
    im.nh = net.h;
    return true;
}

// --- the network --------------------------------------------------------------------------------------------------
std::mutex g_net_mtx;             // g_net and g_no as seen by the status line; written by the present thread alone
std::shared_ptr<nfru::Net> g_net;
std::string g_no;                 // why there is none
bool g_gave_up = false;           // until the generator is chosen anew or the picture's size changes
uint32_t g_gave_up_w = 0, g_gave_up_h = 0;
uint64_t g_net_serial = 0;        // of g_net, for the descriptors
struct Leaving {
    std::shared_ptr<nfru::Net> net;
    RetireTicket ticket;
};
std::vector<Leaving> g_leaving;
std::atomic<uint64_t> g_stat_neural{0}, g_stat_instead{0};  // frames the network made / FSR 3.1 in its place
std::atomic<float> g_waited_ms{0.0f};

// Present thread, every frame: those no command buffer uses any more go.
void sweep() {
    for (size_t i = 0; i < g_leaving.size();) {
        Leaving& l = g_leaving[i];
        if (l.net->state.load(std::memory_order_acquire) == 0 || !retire_ticket_ready(l.ticket)) {
            ++i;
            continue;
        }
        nfru::close(std::move(l.net));
        g_leaving.erase(g_leaving.begin() + static_cast<std::ptrdiff_t>(i));
    }
}
void leave(const char* why) {
    if (g_net) g_leaving.push_back({g_net, make_retire_ticket()});
    std::lock_guard lock(g_net_mtx);
    g_net.reset();
    g_no = why ? why : "";
}
// Another generator is chosen, or none.
void rest() {
    if (g_net || g_gave_up) leave(nullptr);
    g_gave_up = false;
    if (!g_leaving.empty()) sweep();
}
// The network for a picture of w x h once it is ready; the first call has it made in the background.
nfru::Net* ready_net(uint32_t w, uint32_t h) {
    sweep();
    if (const char* no = nfru::missing()) {
        if (g_net || g_no.empty()) leave(no);
        return nullptr;
    }
    if (g_net && (g_net->out_w != w || g_net->out_h != h)) leave(nullptr);
    if (g_gave_up && (g_gave_up_w != w || g_gave_up_h != h)) g_gave_up = false;
    if (g_gave_up) return nullptr;
    if (!g_net) {
        std::shared_ptr<nfru::Net> net = nfru::open(g_vk, w, h, [] { return pipelines(); });
        std::lock_guard lock(g_net_mtx);
        g_net = std::move(net);
        g_no.clear();
        ++g_net_serial;
        return nullptr;
    }
    if (g_net->state.load(std::memory_order_acquire) != 1) return nullptr;
    if (g_net->queue && g_net->queue->stats().failed_in_a_row >= 3) {
        MLR_LOGW(kTag, "NFRU: three runs of the network on the NPU failed in a row: FSR 3.1 makes the frames");
        g_gave_up = true;
        g_gave_up_w = w;
        g_gave_up_h = h;
        leave("three runs of the network on the NPU failed");
        return nullptr;
    }
    return g_net.get();
}

// --- recording ----------------------------------------------------------------------------------------------------
// This frame's descriptors. whole: the network runs in it (else only the camera and the vectors' first pass, for the next
// frame). view_of: fsrfg's images by Res.
template <typename F>
void write_sets(uint32_t slot, const Images& im, uint32_t odd, bool whole, bool out16, const nfru::Net& net, uint32_t half, F&& view_of) {
    // The buffer of the network's input is written only when it changes: by then the set's last user is long done.
    static uint64_t s_input[kFrames]{};
    const uint64_t input = g_net_serial * 2 + half;
    VkDescriptorImageInfo ii[kProgs * 12];
    VkWriteDescriptorSet wr[kProgs * 12];
    const VkDescriptorBufferInfo bi{net.buffer, net.in_offs[half], net.in_bytes};
    uint32_t n = 0;
    for (uint32_t p = 0; p < kProgs; ++p) {
        if (!whole && p != kCamera && p != kWarpMotion) continue;
        if (p == (out16 ? kBlend : kBlend16)) continue;
        for (const Bound& u : g_bound[p]) {
            if (n == std::size(wr)) break;
            VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.dstSet = g_set[p][slot];
            w.dstBinding = u.binding;
            w.descriptorCount = 1;
            w.descriptorType = vk_type(u.kind);
            VkImageView v = VK_NULL_HANDLE;
            switch (u.res) {
                case kConstants: case kCameraData: case kClampSampler: continue;
                case kNetInput:
                    if (s_input[slot] == input) continue;
                    s_input[slot] = input;
                    w.pBufferInfo = &bi;
                    wr[n++] = w;
                    continue;
                case kDepthBefore: v = im.depth[odd ^ 1u].view; break;
                case kDepth: v = im.depth[odd].view; break;
                case kMovingBefore: v = im.moving[odd ^ 1u].view; break;
                case kMoving: v = im.moving[odd].view; break;
                case kMotionCode: v = im.motion_code.view; break;
                case kFlowCode: v = im.flow_code.view; break;
                case kMotion: v = im.motion.view; break;
                case kFlow: v = im.flow.view; break;
                case kReached: v = im.reached.view; break;
                case kReachedBefore: v = im.reached_before.view; break;
                case kWeights: v = im.weights.view; break;
                default: v = view_of(u.res); break;
            }
            ii[n] = {VK_NULL_HANDLE, v, VK_IMAGE_LAYOUT_GENERAL};
            w.pImageInfo = &ii[n];
            wr[n++] = w;
        }
    }
    vkUpdateDescriptorSets(g_vk->device(), n, wr, 0, nullptr);
}

void dispatch(VkCommandBuffer cmd, Prog p, uint32_t slot, uint32_t w, uint32_t h) {
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_pipes[p]);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_pipe_layout[p], 0, 1, &g_set[p][slot], 0, nullptr);
    vkCmdDispatch(cmd, (w + 7) / 8, (h + 7) / 8, 1);
}

// The last frame with this ring slot: how long it stood still.
void read_wait(uint32_t slot, uint32_t& used) {
    uint64_t t[2]{};
    if (!(used >> slot & 1u) || vkGetQueryPoolResults(g_vk->device(), g_times, slot * 2, 2, sizeof(t), t, sizeof(t[0]),
                                                      VK_QUERY_RESULT_64_BIT) != VK_SUCCESS) {
        return;
    }
    const float ms = static_cast<float>(static_cast<double>((t[1] - t[0]) & g_tick_mask) * g_tick_ms);
    if (ms > 2000.0f) return;
    const float was = g_waited_ms.load(std::memory_order_relaxed);
    g_waited_ms.store(was == 0.0f ? ms : was * 0.95f + ms * 0.05f, std::memory_order_relaxed);
}

// The network's input is written: to the NPU, wait, and its answer into the weights' image.
void ask(VkCommandBuffer cmd, uint32_t slot, const nfru::Net& net, const nfru::Turn& turn, const Images& im) {
    static uint32_t s_used = 0;  // recording lock
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0,
                         nullptr, 0, nullptr);
    if (g_times != VK_NULL_HANDLE) {
        read_wait(slot, s_used);
        s_used |= 1u << slot;
        vkCmdResetQueryPool(cmd, g_times, slot * 2, 2);
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, g_times, slot * 2);
    }
    vkCmdSetEvent(cmd, turn.reached, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    mb.srcAccessMask = VK_ACCESS_HOST_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdWaitEvents(cmd, 1, &turn.done, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 1, &mb, 0, nullptr, 0, nullptr);
    if (g_times != VK_NULL_HANDLE) vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, g_times, slot * 2 + 1);
    VkBufferImageCopy copy{};
    copy.bufferOffset = net.out_offs[turn.slot];
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {im.nw, im.nh, 1};
    vkCmdCopyBufferToImage(cmd, net.buffer, im.weights.image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
}

// For the in-game panel, any thread. *state: 1 = the network makes the frames, 0 = not yet, -1 = it cannot.
std::string status(int* state) {
    std::lock_guard lock(g_net_mtx);  // to the end: what leaves g_net is taken apart soon after
    *state = g_net ? g_net->state.load(std::memory_order_acquire) : g_no.empty() ? 0 : -1;
    if (*state == 0) return "the network is being prepared for the NPU; FSR 3.1 makes the frames meanwhile";
    if (*state < 0) return (g_net ? g_net->why : g_no) + "; FSR 3.1 makes the frames";
    const nfru::JobQueue::Stats s = g_net->queue->stats();
    char buf[200];
    std::snprintf(buf, sizeof(buf), "network %ux%u in %.2f ms, the GPU waited %.2f ms for it, FSR 3.1 made %llu of the frames%s", g_net->w,
                  g_net->h, s.run_ms, static_cast<double>(g_waited_ms.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(g_stat_instead.load(std::memory_order_relaxed)), s.failed ? " (runs failed)" : "");
    return buf;
}

}  // namespace nf
