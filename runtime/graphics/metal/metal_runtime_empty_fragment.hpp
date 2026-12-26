#pragma once

// The fragment stage of a pipeline that draws depth only and has no fragment function: `void main() {}`.
//
// Vulkan lets such a pipeline go without the stage, and up to 0.6.6 ours did. Turnip then has nothing to link the vertex
// function to and keeps all of its outputs: normals, colours and texture coordinates are worked out for every vertex of a
// shadow map and thrown away. With an empty function behind it the driver drops them, and it switches the empty stage off just
// as it does its own (tu_calc_disable_fs), so nothing is paid for it. Offline (Turnip 26.2, Adreno 830), vertex functions of
// Assassin's Creed Shadows: 3762 -> 1706, 3639 -> 1309, 779 -> 251, 492 -> 400 instructions.
//
// Two pipelines of one vertex function may then work out the position differently in the last bit, as on every driver that
// drops outputs. A game that tests for equal depth after a depth pass marks its positions [[invariant]] for that reason, and
// the translator hands the mark on.
//
// metal_runtime*: not a part of the translator, whose shaders stay as they are. No Vulkan here (empty_fragment_test.cpp).

#include <cstdint>

namespace machlator::gfx::metal {

inline constexpr uint32_t kEmptyFragment[] = {
    0x07230203, 0x00010300, 0, 6, 0,     // magic, SPIR-V 1.3, generator, bound, schema
    2u << 16 | 17, 1,                    // OpCapability Shader
    3u << 16 | 14, 0, 1,                 // OpMemoryModel Logical GLSL450
    5u << 16 | 15, 4, 4, 0x6E69616D, 0,  // OpEntryPoint Fragment %4 "main"
    3u << 16 | 16, 4, 7,                 // OpExecutionMode %4 OriginUpperLeft
    2u << 16 | 19, 1,                    // %1 = OpTypeVoid
    3u << 16 | 33, 2, 1,                 // %2 = OpTypeFunction %1
    5u << 16 | 54, 1, 4, 0, 2,           // %4 = OpFunction %1 None %2
    2u << 16 | 248, 5,                   // OpLabel
    1u << 16 | 253,                      // OpReturn
    1u << 16 | 56,                       // OpFunctionEnd
};

}  // namespace machlator::gfx::metal
