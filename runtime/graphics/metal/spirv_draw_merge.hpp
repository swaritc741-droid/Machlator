#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace machlator::gfx::metal {

// Rewrites a translated vertex shader so that a run of consecutive draws, each with its own [[buffer(7)]] and
// [[buffer(8)]] and otherwise the same state, can be the instances of one draw. The addresses of those two buffers come
// from a table of 32-byte entries {buffer 7, buffer 8, address of the per-draw attribute, 0}, one per instance, whose
// address is the ulong at byte `table_offset` of the push constants. The per-draw attribute is the 32-bit integer input
// at `attr_location` (kNoMergeAttr: none). The shader keeps seeing InstanceIndex == BaseInstance, as in the draws it
// replaces. False (with the reason) = a shader of another shape: nothing is changed.
constexpr uint32_t kNoMergeAttr = ~0u;
bool spirv_make_draw_merge(const std::vector<uint32_t>& in, uint32_t table_offset, uint32_t attr_location,
                           std::vector<uint32_t>& out, std::string& why);

// Bit s: the shader needs the address of [[buffer(s)]] (s = 0..7), which it reads from member `first_member` + s of its
// push constants. A shader the analysis does not understand gets 0xFF.
uint32_t spirv_live_push_buffers(const std::vector<uint32_t>& in, uint32_t first_member);

}  // namespace machlator::gfx::metal
