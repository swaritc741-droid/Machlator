#pragma once
// Ubisoft's Anvil engine on Metal: a batch of indexed draws whose number and arguments the GPU made, read from the engine's
// own tables. Device-free: metal_runtime_icb.inl draws them, tests/test_metal_logic/icb_batches_test.cpp.
//
// Metal has no "draw what this array holds" call, so the engine builds one (Assassin's Creed Shadows, its program read on
// 2026-12-23). In a render pass:
//   1. one indirect draw without rasterization, vertex function encodeEncodeICBs. Buffer 23: the ranges, 8 bytes a batch,
//      which it writes. Buffer 24: BatchHead a batch. It encodes a draw a batch into a first indirect command buffer;
//   2. that one runs, vertex function encodeICB, buffer 23: BatchArgs a batch. It encodes each batch's indexed draws into
//      a second indirect command buffer;
//   3. then, a call a batch: the CPU fills the batch's entry in both tables and has the second command buffer executed
//      with the batch's range, the pipeline and the buffers being the ones the draws need.
// So when batch k is executed, both of its entries are there, and they are all that Vulkan's vkCmdDrawIndexedIndirectCount
// asks for: the arguments have the same layout, and encodeICB passes them on as they are.
//
// Up to 0.5.88 the second command buffer was unpacked for every batch: a vertex for each of its 65535 commands, two
// barriers in the pass, and one index buffer for all of a batch, known from the frame before. The engine changes index
// buffers from batch to batch: 247210 commands were left out in 90 s, a part of the scene in one frame and another in the
// next.

#include <cstdint>
#include <cstring>

namespace machlator::gfx::metal {

struct BatchHead {
    uint64_t counter = 0;  // GPU address of the number of draws; 0: there are max_draws
    uint32_t max_draws = 0;
    uint32_t first_command = 0;  // its place in the second command buffer
};
static_assert(sizeof(BatchHead) == 16);

struct BatchArgs {
    uint32_t primitive = 0;   // MTLPrimitiveType
    uint32_t index_type = 0;  // 0: 16 bits
    uint64_t indices = 0;     // GPU address of index 0
    uint64_t args = 0;        // GPU address of MTLDrawIndexedPrimitivesIndirectArguments[max_draws]
};
static_assert(sizeof(BatchArgs) == 24);

inline constexpr uint32_t kBatchArgsStride = 20;  // = sizeof(VkDrawIndexedIndirectCommand)
inline constexpr uint32_t kBatchRangeBytes = 8;   // MTLIndirectCommandBufferExecutionRange

// A table as the CPU sees it.
struct BatchTable {
    const uint8_t* host = nullptr;
    uint64_t bytes = 0;
    bool read(uint64_t index, uint64_t entry, void* out) const {
        if (!host || index >= bytes / entry) return false;
        std::memcpy(out, host + index * entry, entry);
        return true;
    }
};

// What a render encoder's calls 1 and 2 were given. All zero: nothing seen (the encoders are calloc'ed).
struct BatchTables {
    uint64_t ranges;    // GPU address of batch 0's range
    uint64_t heads_at;  // ... and of its BatchHead
    BatchTable heads, args;
    bool ready() const { return ranges && heads.host && args.host; }
};

enum class BatchFound : uint8_t {
    kNo,     // not one of this encoder's batches, or its entries make no sense: draw it from the command buffer
    kEmpty,  // no draws
    kYes,
};

// The batch whose range lies at `range`, drawn from a command buffer of `commands`.
inline BatchFound find_batch(const BatchTables& t, uint64_t range, uint64_t commands, BatchHead& head, BatchArgs& args) {
    if (!t.ready() || range < t.ranges || (range - t.ranges) % kBatchRangeBytes != 0) return BatchFound::kNo;
    const uint64_t k = (range - t.ranges) / kBatchRangeBytes;
    if (!t.heads.read(k, sizeof(head), &head) || !t.args.read(k, sizeof(args), &args)) return BatchFound::kNo;
    if (head.max_draws > commands || head.first_command > commands - head.max_draws) return BatchFound::kNo;
    if (head.max_draws == 0) return BatchFound::kEmpty;
    const uint64_t index_bytes = args.index_type == 0 ? 2 : 4;
    if (args.primitive > 4 || args.index_type > 1 || args.args == 0 || args.args % 4 != 0 || args.indices == 0 ||
        args.indices % index_bytes != 0 || head.counter % 4 != 0) {
        return BatchFound::kNo;
    }
    return BatchFound::kYes;
}

}  // namespace machlator::gfx::metal
