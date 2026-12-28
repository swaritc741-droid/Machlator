#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

#include "../vulkan/vk_context.hpp"

// FSR 4 Lite (AMD's FSR 4.1.2 INT8 network) as an implementation of MetalFX's temporal scaler: the runtime's side of
// libmlr_fsr4lite.so (runtime/third_party/fsr4lite/, GPL-3.0), which is opened with dlopen when it is first asked for.
// The network runs on the GPU; with the files of Qualcomm's QNN the player downloads in the launcher (Components) it runs on
// the phone's NPU instead: ready one frame later, moved to the current frame. Android only: elsewhere nothing here is available.
namespace machlator::gfx::fsr4lite {

struct Image {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkImageLayout layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;  // before and after
};
struct Frame {
    Image color, depth, motion, output, exposure;  // exposure.image may be null
    bool output_storage = false;                   // the output may be written as a storage image
    uint32_t render_w = 0, render_h = 0, out_w = 0, out_h = 0;
    float jitter_x = 0, jitter_y = 0;      // the shift of the picture, in pixels
    float mv_scale_x = 1, mv_scale_y = 1;  // motion vector -> input pixels
    float pre_exposure = 1;
    bool reset = false, auto_exposure = false, npu = false;
};
struct Result {
    bool npu = false;  // this frame's network went to the NPU
    uint32_t gpu_us = 0, npu_us = 0;
};

// One output size and one direction of depth: pipelines, history, buffers.
struct Context {
    uint32_t w = 0, h = 0;
    bool reversed = false;
    std::atomic<int> state{0};  // 0 = being built, 1 = ready, -1 = cannot run (`why`)
    std::string why;
    void* engine = nullptr;
};

// The folder with the NPU's files and the Hexagon version they are for ("73"), before the game starts; empty = none.
void set_npu_files(const std::string& dir, const std::string& arch);
bool npu_files();

// The same library runs another network on the NPU (fsr4lite_bridge.h, npunet_*; graphics/nfru). Null with the reason; *dir:
// the folder with the NPU's files.
struct NpuNet {
    void* (*open)(const char* dir, const void* wpack, uint64_t wpack_bytes, const char* name, uint64_t bytes, const uint64_t in_offs[2],
                  const uint64_t out_offs[2]) = nullptr;
    const char* (*error)() = nullptr;
    void* (*buffer)(const void* net) = nullptr;
    int (*run)(void* net, int slot, double* ms) = nullptr;
    void (*awake)(int on) = nullptr;
    void (*close)(void* net) = nullptr;
};
const NpuNet* npu_net(std::string* dir, std::string* why);

// Builds one on a thread of its own (some seconds the first time). Never null; a failure is its state.
std::shared_ptr<Context> build(vk::VkContext* vk, uint32_t out_w, uint32_t out_h, bool depth_reversed);
bool record(Context& c, VkCommandBuffer cmd, const Frame& f, Result* r, std::string* why);
// What the NPU does: "ready", "compiling", "standby" or what is wrong with it.
const char* npu_state(const Context& c);
// Once the GPU is done with everything recorded with it; on a thread of its own, for the NPU may have to finish.
void destroy(std::shared_ptr<Context> c);

}  // namespace machlator::gfx::fsr4lite
