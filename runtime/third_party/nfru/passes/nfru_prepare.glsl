// SPDX-License-Identifier: Apache-2.0
// The network's input, 16 bytes a pixel: the two pictures moved by the game's vectors and moved by the optical flow (four
// colours), the two depths, and where each picture shows ground the other one does not. After Arm's preprocess_torch(). What
// would be read from under the interface counts as outside of the picture.
#version 450

#extension GL_EXT_samplerless_texture_functions : require
#include "nfru_common.h"

layout (set = 0, binding = 1) uniform texture2D r_previous_interpolation_source;
layout (set = 0, binding = 2) uniform texture2D r_current_interpolation_source;
layout (set = 0, binding = 3, std430) readonly buffer rw_nf_camera_t
{
    mat4 mToBefore;
    mat4 mToNow;
    vec4 vInfo;
} rw_nf_camera;
layout (set = 0, binding = 4) uniform texture2D r_nf_depth_before;
layout (set = 0, binding = 5) uniform texture2D r_nf_depth;
layout (set = 0, binding = 6) uniform texture2D r_nf_motion;
layout (set = 0, binding = 7) uniform texture2D r_nf_flow;
layout (set = 0, binding = 8) uniform texture2D r_nf_reached;
layout (set = 0, binding = 9) uniform texture2D r_nf_reached_before;
layout (set = 0, binding = 10) uniform texture2D r_mlr_hud_mask;
layout (set = 0, binding = 11) uniform sampler s_LinearClamp;
layout (set = 0, binding = 12, std430) writeonly buffer rw_nf_input_t
{
    uint uData[];
} rw_nf_input;

layout (local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

// The network learnt linear colours through c / (1 + c).
vec3 Learnt(vec3 c)
{
    if (cbNF.uTransfer == 0u)
    {
        return pow(max(c, vec3(0.0f)), vec3(2.2f));
    }
    if (cbNF.uTransfer == 1u)
    {
        const vec3 p = pow(clamp(c, vec3(0.0f), vec3(1.0f)), vec3(1.0f / 78.84375f));
        c = pow(max(p - 0.8359375f, vec3(0.0f)) / (18.8515625f - 18.6875f * p), vec3(1.0f / 0.1593017578125f)) * 100.0f;
    }
    c = clamp(c, vec3(0.0f), vec3(65504.0f));
    return c / (1.0f + c);
}

// Noise in place of what is not in the picture, as in the network's training.
float Noise(uint at, uint channel)
{
    uint v = at + 0x9E3779B9u * channel + cbNF.uSeed;
    v = v ^ 61u ^ v >> 16;
    v *= 9u;
    v ^= v >> 4;
    v *= 0x27D4EB2Du;
    v ^= v >> 15;
    return uintBitsToFloat(v >> 9 | 0x3F800000u) - 1.0f;
}

bool Lost(vec2 uv)
{
    if (any(lessThanEqual(uv, vec2(0.0f))) || any(greaterThanEqual(uv, vec2(1.0f))))
    {
        return true;
    }
    return (cbNF.uFlags & kFlagInterface) != 0u && texelFetch(r_mlr_hud_mask, ivec2(uv * vec2(cbNF.iOutputSize)), 0).x > kMasked;
}

float ViewDepth(float d)
{
    return 1.0f / (d + 2.0e-7f);
}

// How surely the point at the depth `a` lies behind what is at `b`.
float Uncovered(float a, float b)
{
    const float va = ViewDepth(a), vb = ViewDepth(b);
    const float gap = va - vb;
    if (gap <= 0.0f)
    {
        return 0.0f;
    }
    return 1.0f - pow(clamp(cbNF.fClipSeparation * max(va, vb) / gap, 0.0f, 1.0f), cbNF.fClipPower);
}

float MovedDepth(vec2 uv, float d, mat4 to)
{
    const vec4 c = to * vec4(2.0f * uv.x - 1.0f, 1.0f - 2.0f * uv.y, d, 1.0f);
    return c.z / c.w;
}

void main()
{
    const ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    if (!Inside(p, cbNF.iNetSize))
    {
        return;
    }
    const vec2  uv = (vec2(p) + 0.5f) / vec2(cbNF.iNetSize);
    const ivec2 g = ivec2(uv * vec2(cbNF.iGridSize));
    const vec2  motion = texelFetch(r_nf_motion, g, 0).xy * 0.5f;
    const vec2  flow = texelFetch(r_nf_flow, p, 0).xy * 0.5f;
    const vec2  at[4] = vec2[4](uv + motion, uv - motion, uv - flow, uv + flow);
    const uint  seed = uint(p.y) * 10000u + uint(p.x);

    vec3 color[4];
    bool lost[4];
    for (int i = 0; i < 4; ++i)
    {
        lost[i] = Lost(at[i]);
        const ivec2 q = clamp(ivec2(at[i] * vec2(cbNF.iOutputSize)), ivec2(0), cbNF.iOutputSize - 1);
        if (lost[i])
        {
            color[i] = vec3(Noise(seed, uint(i) * 3u), Noise(seed, uint(i) * 3u + 1u), Noise(seed, uint(i) * 3u + 2u));
        }
        else if ((i & 1) == 0)
        {
            color[i] = Learnt(texelFetch(r_previous_interpolation_source, q, 0).rgb);
        }
        else
        {
            color[i] = Learnt(texelFetch(r_current_interpolation_source, q, 0).rgb);
        }
    }

    const ivec2 g0 = ivec2(floor(at[0] * vec2(cbNF.iGridSize))), g1 = ivec2(floor(at[1] * vec2(cbNF.iGridSize)));
    const float before = Inside(g0, cbNF.iGridSize) ? texelFetch(r_nf_depth_before, g0, 0).x : 1.0f;
    const float now = Inside(g1, cbNF.iGridSize) ? texelFetch(r_nf_depth, g1, 0).x : 1.0f;
    const float gap_before = Uncovered(now, MovedDepth(at[1], before, rw_nf_camera.mToNow));
    const float gap_now = Uncovered(before, MovedDepth(at[0], now, rw_nf_camera.mToBefore));

    // Ground the previous picture's place is reached from, though nothing of the current one moves here: seen by neither.
    const bool  reached_before = !lost[1] && textureLod(sampler2D(r_nf_reached_before, s_LinearClamp), at[0], 0.0f).x != 0.0f;
    const bool  reached = !lost[1] && texelFetch(r_nf_reached, g, 0).x != 0.0f;
    const float neither = reached_before && !reached ? 1.0f : 0.0f;

    const uint k = uint(p.y * cbNF.iNetSize.x + p.x) * 4u;
    rw_nf_input.uData[k] = packUnorm4x8(vec4(color[0], color[1].r));
    rw_nf_input.uData[k + 1u] = packUnorm4x8(vec4(color[1].gb, color[2].rg));
    rw_nf_input.uData[k + 2u] = packUnorm4x8(vec4(color[2].b, color[3]));
    rw_nf_input.uData[k + 3u] = packUnorm4x8(vec4(NormalDepth(before), NormalDepth(now), gap_before + neither, gap_now + neither));
}