// SPDX-License-Identifier: Apache-2.0
// The game's vectors, moved to where their pixels are in the generated picture: those of the current picture, and those of
// what the camera's movement alone explains of the previous one (ground that is covered now). After Arm's warp_mv_torch().
#version 450

#extension GL_EXT_samplerless_texture_functions : require
#include "nfru_common.h"

layout (set = 0, binding = 1) uniform texture2D r_dilated_depth;
layout (set = 0, binding = 2) uniform texture2D r_dilated_motion_vectors;
layout (set = 0, binding = 3, std430) readonly buffer rw_nf_camera_t
{
    mat4 mToBefore;
    mat4 mToNow;
    vec4 vInfo;
} rw_nf_camera;
layout (set = 0, binding = 4) uniform texture2D r_nf_depth_before;
layout (set = 0, binding = 5) uniform texture2D r_nf_moving_before;
layout (set = 0, binding = 6, r32ui) uniform uimage2D rw_nf_motion_code;
layout (set = 0, binding = 7, r32f) uniform writeonly image2D rw_nf_depth;
layout (set = 0, binding = 8, r8) uniform writeonly image2D rw_nf_moving;
layout (set = 0, binding = 9, r8) uniform writeonly image2D rw_nf_reached;         // places of the generated picture the current one moves to
layout (set = 0, binding = 10, r8) uniform writeonly image2D rw_nf_reached_before;  // and of the previous one

layout (local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

const float kSame = 0.01f, kSmall = 0.001f;  // the camera's vector and the game's agree within 1 %

void Scatter(ivec2 p, vec2 v, vec2 kept, float d)
{
    const ivec2 to = p + ivec2(floor(v * 0.5f));
    if (Inside(to, cbNF.iGridSize))
    {
        imageAtomicMax(rw_nf_motion_code, to, PackVector(kept, Nearness(d, p, cbNF.iGridSize)));
    }
}

void main()
{
    const ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    if (!Inside(p, cbNF.iGridSize))
    {
        return;
    }
    const vec2  size = vec2(cbNF.iGridSize);
    const vec2  uv = (vec2(p) + 0.5f) / size;
    const ivec2 q = min(ivec2(uv * vec2(cbNF.iRenderSize)), cbNF.iRenderSize - 1);

    const float now = texelFetch(r_dilated_depth, q, 0).x;
    const vec2  v = texelFetch(r_dilated_motion_vectors, q, 0).xy;
    Scatter(p, v * size, v * size, now);
    imageStore(rw_nf_depth, p, vec4(now));

    const ivec2 half_way = p + ivec2(floor(v * size * 0.5f)), whole_way = p + ivec2(floor(v * size));
    if (Inside(half_way, cbNF.iGridSize))
    {
        imageStore(rw_nf_reached, half_way, vec4(1.0f));
    }
    if (Inside(whole_way, cbNF.iGridSize))
    {
        imageStore(rw_nf_reached_before, whole_way, vec4(1.0f));
    }

    bool behind;
    const vec2  camera = CameraMotion(uv, now, rw_nf_camera.mToBefore, behind);
    const float most = max(max(length(camera), length(v)), kSmall);
    const bool  moving = length(camera - v) / most >= kSame;
    imageStore(rw_nf_moving, p, vec4(moving || behind ? 1.0f : 0.0f));

    if ((cbNF.uFlags & kFlagReset) == 0u && texelFetch(r_nf_moving_before, p, 0).x == 0.0f)
    {
        const float before = texelFetch(r_nf_depth_before, p, 0).x;
        const vec2  way = CameraMotion(uv, before, rw_nf_camera.mToNow, behind) * size;
        if (!behind)
        {
            Scatter(p, way, -way, before);
        }
    }
}