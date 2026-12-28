// SPDX-License-Identifier: Apache-2.0
// The optical flow (of FSR's search: at a block of the current picture, the way to the previous one), moved to the time of the
// generated picture, at the network's size. After Arm's warp_flow_torch().
#version 450

#extension GL_EXT_samplerless_texture_functions : require
#include "nfru_common.h"

layout (set = 0, binding = 1) uniform texture2D r_dilated_depth;
layout (set = 0, binding = 2) uniform itexture2D r_optical_flow;
layout (set = 0, binding = 3, r32ui) uniform uimage2D rw_nf_flow_code;

layout (local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

void main()
{
    const ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    if (!Inside(p, cbNF.iNetSize))
    {
        return;
    }
    const vec2  uv = (vec2(p) + 0.5f) / vec2(cbNF.iNetSize);
    const vec2  g = (floor(uv * vec2(cbNF.iGridSize)) + 0.5f) / vec2(cbNF.iGridSize);
    const float d = texelFetch(r_dilated_depth, min(ivec2(g * vec2(cbNF.iRenderSize)), cbNF.iRenderSize - 1), 0).x;
    const vec2  v = vec2(texelFetch(r_optical_flow, ivec2(uv * vec2(cbNF.iFlowSize)) / 8, 0).xy) / vec2(cbNF.iFlowSize) *
                   vec2(cbNF.iNetSize);
    const ivec2 to = p + ivec2(floor(v * 0.5f));
    if (Inside(to, cbNF.iNetSize))
    {
        imageAtomicMax(rw_nf_flow_code, to, PackVector(-v, Nearness(d, p, cbNF.iNetSize)));
    }
}