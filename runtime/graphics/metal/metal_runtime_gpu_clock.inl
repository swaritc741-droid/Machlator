// Part of metal_runtime.cpp: the graphics chip's clock, measured by ourselves.
// Included there, inside namespace machlator::gfx::metal and its anonymous namespace.

// --- Measured GPU clock -----------------------------------------------------------------------------------------------
// Many phones let no app read the clock from the kernel's files. There the time of a kernel whose number of operations is
// known says it (shaders/clock_probe.comp, metal_runtime_device_readings.hpp): about 25 us of the GPU ten times a second, at
// the end of a presenting command buffer, only while the HUD shows the clock or performance diagnostics want it for the log.
// Adreno 8xx alone: for other chips nobody has compared the result with the real clock yet.
namespace gpu_clock {
constexpr uint32_t kSlots = 8, kTimes = 3;
constexpr int64_t kGapNs = 100'000'000, kWantedNs = 3'000'000'000;
const uint32_t kProbeSpv[] = {
#include "shaders/clock_probe.spv.inc"
};
struct Push {  // as in the shader
    uint64_t to;
    uint32_t turns, a, b;
};

std::mutex g_mtx;  // a leaf; all below but the atomics
std::atomic<bool> g_ready{false};
std::atomic<int64_t> g_wanted_ns{0};  // when the HUD last asked
bool g_tried = false;
VkPipelineLayout g_layout = VK_NULL_HANDLE;
VkPipeline g_pipe = VK_NULL_HANDLE;
VkQueryPool g_times = VK_NULL_HANDLE;
vk::VkAllocatedBuffer g_out{};  // nothing is ever written there
double g_tick_ns = 0.0, g_cycles = 0.0;
uint64_t g_tick_mask = 0;
uint64_t g_seq[kSlots]{};  // the submission each slot is in, 0 = free
uint32_t g_next = 0;
int64_t g_last_ns = 0;
readings::MeasuredClock g_clock;

// On the thread of the HUD or of the log: a pipeline is compiled here once.
bool prepare() {
    if (g_ready.load(std::memory_order_acquire)) return true;
    if (!g_bindless_ready.load(std::memory_order_acquire)) return false;  // no device yet
    std::lock_guard lock(g_mtx);
    if (g_tried) return g_ready.load(std::memory_order_relaxed);
    g_tried = true;
    const auto& gpu = g_vk->gpu();
    if (!gpu.a8xx() || !(gpu.turnip() || gpu.qualcomm_driver())) return false;
    g_cycles = gpu.turnip() ? readings::kProbeCyclesTurnip : readings::kProbeCyclesQualcomm;
    const VkDevice dev = g_vk->device();
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(g_vk->physical_device(), &props);
    uint32_t n = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk->physical_device(), &n, nullptr);
    std::vector<VkQueueFamilyProperties> families(n);
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk->physical_device(), &n, families.data());
    const uint32_t family = g_vk->graphics_queue_family();
    const uint32_t bits = family < n ? families[family].timestampValidBits : 0;
    if (bits == 0) return false;
    g_tick_ns = props.limits.timestampPeriod;
    g_tick_mask = bits >= 64 ? ~uint64_t{0} : (uint64_t{1} << bits) - 1;

    VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
    VkPipelineLayoutCreateInfo li{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    li.pushConstantRangeCount = 1;
    li.pPushConstantRanges = &range;
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = sizeof(kProbeSpv);
    mi.pCode = kProbeSpv;
    VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qi.queryCount = kSlots * kTimes;
    VkShaderModule mod = VK_NULL_HANDLE;
    bool ok = g_vk->create_buffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, g_out) &&
              g_out.device_address != 0 && vkCreatePipelineLayout(dev, &li, nullptr, &g_layout) == VK_SUCCESS &&
              vkCreateQueryPool(dev, &qi, nullptr, &g_times) == VK_SUCCESS &&
              vkCreateShaderModule(dev, &mi, nullptr, &mod) == VK_SUCCESS;
    if (ok) {
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.module = mod;
        ci.stage.pName = "main";
        ci.layout = g_layout;
        ok = vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &ci, nullptr, &g_pipe) == VK_SUCCESS;
    }
    if (mod != VK_NULL_HANDLE) vkDestroyShaderModule(dev, mod, nullptr);
    MLR_LOGI(kTag, "GPU clock: the phone lets no app read it, %s", ok ? "measured with a small kernel instead" : "and it cannot be measured");
    g_ready.store(ok, std::memory_order_release);
    return ok;
}

// What the submissions that are done have measured (g_mtx held).
void read_done() {
    const uint64_t done = g_completed_seq.load(std::memory_order_acquire);
    for (uint32_t k = 0; k < kSlots; ++k) {
        const uint32_t slot = (g_next + k) % kSlots;  // oldest first
        if (g_seq[slot] == 0 || g_seq[slot] > done) continue;
        g_seq[slot] = 0;
        uint64_t t[kTimes]{};
        if (vkGetQueryPoolResults(g_vk->device(), g_times, slot * kTimes, kTimes, sizeof(t), t, sizeof(t[0]),
                                  VK_QUERY_RESULT_64_BIT) != VK_SUCCESS) {
            continue;
        }
        const double few = static_cast<double>((t[1] - t[0]) & g_tick_mask) * g_tick_ns;
        const double many = static_cast<double>((t[2] - t[1]) & g_tick_mask) * g_tick_ns;
        g_clock.note(readings::probe_mhz(few, many, g_cycles));
    }
}

// Right before vkEndCommandBuffer of a presenting command buffer, after all of the frame's own work.
void record_locked(MlrMTLCommandBuffer* cb) MLR_REQUIRES(g_vk_cmd_mtx) {
    if (!g_ready.load(std::memory_order_acquire) || cb->cmd == VK_NULL_HANDLE) return;
    const int64_t now = mono_now_ns();
    if (!g_perf_diag && now - g_wanted_ns.load(std::memory_order_relaxed) > kWantedNs) return;
    std::lock_guard lock(g_mtx);
    read_done();
    if (now - g_last_ns < kGapNs || g_seq[g_next] != 0) return;
    g_last_ns = now;
    const uint32_t first = g_next * kTimes;
    g_seq[g_next] = cb->submit_seq;
    g_next = (g_next + 1) % kSlots;
    const VkCommandBuffer cmd = cb->cmd;
    auto alone = [cmd] {  // nothing else may run beside it
        VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &b, 0, nullptr, 0,
                             nullptr);
    };
    auto run = [cmd](uint32_t turns) {
        const Push p{g_out.device_address, turns, 0x9E3779B9u, 0x7F4A7C15u};
        vkCmdPushConstants(cmd, g_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(p), &p);
        vkCmdDispatch(cmd, 1, 1, 1);
    };
    vkCmdResetQueryPool(cmd, g_times, first, kTimes);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_pipe);
    alone();
    run(1);  // its instructions into the cache: that time is not to be measured
    alone();
    vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_times, first);
    run(readings::kProbeFew);
    alone();
    vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_times, first + 1);
    run(readings::kProbeMany);
    alone();
    vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_times, first + 2);
}

uint32_t for_hud() {
    g_wanted_ns.store(mono_now_ns(), std::memory_order_relaxed);
    if (!prepare()) return 0;
    std::lock_guard lock(g_mtx);
    read_done();
    return g_clock.recent();
}

std::string for_log() {
    if (!prepare()) return {};
    std::lock_guard lock(g_mtx);
    read_done();
    return g_clock.line();
}
}  // namespace gpu_clock
