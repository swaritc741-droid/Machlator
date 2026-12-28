#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "../vulkan/vk_context.hpp"
#include "nfru_queue.hpp"

// A neural frame generator of the kind of Arm's NFRU v1: its network on the phone's NPU, within the frame. The network says for
// every quarter-size pixel how much each of four colours counts (the previous and the current picture, moved by the game's
// vectors and by the optical flow); the passes around it are metal_runtime_mtlfx_nfru.inl's. The network's file is Arm's and
// comes from the player (nfru_net.hpp); it runs through Qualcomm's QNN, whose files the player downloads for FSR 4 Lite too
// (libmlr_fsr4lite.so, fsr4lite_host.hpp). Android only: elsewhere it is never available.
namespace machlator::gfx::nfru {

// The network's file, "" = none. Before the game starts or while it runs.
void set_file(const std::string& path);
// Null: the generator may be tried. Else what is missing.
const char* missing();

// The network for one size of the picture. Its buffer is the GPU's and the NPU's at the same time.
struct Net {
    uint32_t out_w = 0, out_h = 0, w = 0, h = 0;  // the picture's size, the network's
    float answer_step = 0;
    std::atomic<int> state{0};  // 0 = being made, 1 = ready, -1 = cannot run (`why`)
    std::string why;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceSize in_offs[2]{}, out_offs[2]{}, in_bytes = 0, out_bytes = 0;

    vk::VkContext* vk = nullptr;
    void* npu = nullptr;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkEvent reached[JobQueue::kPairs]{}, done[JobQueue::kPairs]{};
    std::unique_ptr<JobQueue> queue;
};

// Made on a thread of its own: about half a second, some seconds the first time (the NPU's compiler). also: the last step
// there, null = it went well. Never null; a failure is its state.
std::shared_ptr<Net> open(vk::VkContext* vk, uint32_t out_w, uint32_t out_h, std::function<const char*()> also);

// The recording thread. The command buffer writes the input at in_offs[slot], sets `reached` after a barrier to the host, and
// waits for `done` (from the host) before it reads the answer at out_offs[slot]. False: this frame has to do without.
struct Turn {
    VkEvent reached = VK_NULL_HANDLE, done = VK_NULL_HANDLE;
    uint32_t slot = 0;
};
bool begin(Net& n, Turn* t);

// Once the GPU is done with everything recorded with it; on a thread of its own.
void close(std::shared_ptr<Net> n);

}  // namespace machlator::gfx::nfru
