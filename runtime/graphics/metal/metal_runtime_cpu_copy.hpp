#pragma once

// When the CPU copy of a texture (metal_runtime_mem_resources.inl, "CPU copies of Shared textures") answers -getBytes:.
//
// The copy is filled by the blit copies into the texture. Whatever else writes the texture makes it old, and an old copy
// means that getBytes: asks the GPU and stands still until everything committed so far is done. From 0.5.85 to 0.6.3 a copy
// that was old once stayed old for good: Lies of P (UE4) copies its exposure, one texel, into a texture every frame and reads
// it a few frames later, and one other write made each of those reads a wait for the whole GPU, 26 ms a frame. So:
//   * a copy over the whole level makes it current again;
//   * a pass that draws into a small texture fills the copy itself when it ends.
//
// This part decides; it knows no Vulkan (tests/test_metal_logic/cpu_copy_test.cpp).

#include <cstdint>

namespace machlator::gfx::metal::cpu_copy {

// Passes fill the copies of textures up to this size. A larger one that the game read once (a screenshot) and goes on
// drawing into would be written out to memory with every pass.
constexpr uint64_t kPassFillMax = 64 << 10;

// A write of [x, x + w) x [y, y + h) into a level of W x H leaves nothing of what was there.
constexpr bool whole_level(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t W, uint32_t H) {
    return x == 0 && y == 0 && w >= W && h >= H;
}

// The end of a pass into this level and slice fills the copy (`has_copy`: the game has read the texture before). Not
// through a view: the copy belongs to the texture the view was made of. Not from sub-encoders, which end somewhere else.
constexpr bool pass_fills(bool has_copy, bool view, bool parallel, uint64_t level, uint64_t slice, uint64_t bytes) {
    return has_copy && !view && !parallel && level == 0 && slice == 0 && bytes != 0 && bytes <= kPassFillMax;
}

}  // namespace machlator::gfx::metal::cpu_copy
