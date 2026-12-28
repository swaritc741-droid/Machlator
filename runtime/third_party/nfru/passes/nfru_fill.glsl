// SPDX-License-Identifier: Apache-2.0
// The moved vectors, each place taking the nearest of the 3 x 3 around it: small gaps are closed. Once for the game's vectors
// (NF_FILL_FLOW=0, on the grid) and once for the optical flow (1, at the network's size).
#version 450

#extension GL_EXT_samplerless_texture_functions : require
#include "nfru_common.h"

#if NF_FILL_FLOW
layout (set = 0, binding = 1) uniform utexture2D r_nf_flow_code;
layout (set = 0, binding = 2, rg16f) uniform writeonly image2D rw_nf_flow;
#define r_code  r_nf_flow_code
#define rw_way  rw_nf_flow
#define iSize   cbNF.iNetSize
#else
layout (set = 0, binding = 1) uniform utexture2D r_nf_motion_code;
layout (set = 0, binding = 2, rg16f) uniform writeonly image2D rw_nf_motion;
#define r_code  r_nf_motion_code
#define rw_way  rw_nf_motion
#define iSize   cbNF.iGridSize
#endif

layout (local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

void main()
{
    const ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    if (!Inside(p, iSize))
    {
        return;
    }
    uint code = 0u;
    for (int y = -1; y <= 1; ++y)
    {
        for (int x = -1; x <= 1; ++x)
        {
            code = max(code, texelFetch(r_code, clamp(p + ivec2(x, y), ivec2(0), iSize - 1), 0).x);
        }
    }
    imageStore(rw_way, p, vec4(UnpackVector(code) / vec2(iSize), 0.0f, 0.0f));
}