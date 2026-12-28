// SPDX-License-Identifier: Apache-2.0
// The generated picture: the four moved colours of every pixel, weighed by the network's answer. After Arm's
// postprocess_torch(). A colour that comes from under the interface does not count, and the interface itself stays where it is.
// Alpha 0: AMD's inpainting pass, which lays the interface over a scene without it, takes it for the share of a hole.
#version 450

#extension GL_EXT_samplerless_texture_functions : require
#include "nfru_common.h"

layout (set = 0, binding = 1) uniform texture2D r_previous_interpolation_source;
layout (set = 0, binding = 2) uniform texture2D r_current_interpolation_source;
layout (set = 0, binding = 3) uniform texture2D r_nf_motion;
layout (set = 0, binding = 4) uniform texture2D r_nf_flow;
layout (set = 0, binding = 5) uniform texture2D r_nf_weights;
layout (set = 0, binding = 6) uniform texture2D r_mlr_hud_mask;
layout (set = 0, binding = 7) uniform utexture2D r_optical_flow_scd;
layout (set = 0, binding = 8) uniform sampler s_LinearClamp;
layout (set = 0, binding = 9, NF_OUTPUT_FORMAT) uniform writeonly image2D rw_output;

layout (local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

void main()
{
    const ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    if (!Inside(p, cbNF.iOutputSize))
    {
        return;
    }
    const vec3 now = texelFetch(r_current_interpolation_source, p, 0).rgb;
    const bool masked = (cbNF.uFlags & kFlagInterface) != 0u;
    const float own = masked ? texelFetch(r_mlr_hud_mask, p, 0).x : 0.0f;
    // Slot 1 holds a bit for every one of the last pictures, the newest lowest: another scene began with it.
    if ((cbNF.uFlags & kFlagReset) != 0u || own >= 1.0f || (texelFetch(r_optical_flow_scd, ivec2(1, 0), 0).x & 1u) != 0u)
    {
        imageStore(rw_output, p, vec4(now, 0.0f));
        return;
    }
    const vec2 uv = (vec2(p) + 0.5f) / vec2(cbNF.iOutputSize);
    const vec2 motion = texelFetch(r_nf_motion, ivec2(uv * vec2(cbNF.iGridSize)), 0).xy * 0.5f;
    const vec2 flow = texelFetch(r_nf_flow, ivec2(uv * vec2(cbNF.iNetSize)), 0).xy * 0.5f;
    const vec2 a0 = uv + motion, a1 = uv - motion, a2 = uv - flow, a3 = uv + flow;

    vec4 w = textureLod(sampler2D(r_nf_weights, s_LinearClamp), uv, 0.0f) * (cbNF.fAnswerStep * 255.0f);
    w = exp(w - max(max(w.x, w.y), max(w.z, w.w)));
    w /= dot(w, vec4(1.0f));
    float alone = own;
    if (masked)
    {
        const vec4 under = vec4(textureLod(sampler2D(r_mlr_hud_mask, s_LinearClamp), a0, 0.0f).x,
                                textureLod(sampler2D(r_mlr_hud_mask, s_LinearClamp), a1, 0.0f).x,
                                textureLod(sampler2D(r_mlr_hud_mask, s_LinearClamp), a2, 0.0f).x,
                                textureLod(sampler2D(r_mlr_hud_mask, s_LinearClamp), a3, 0.0f).x);
        w *= vec4(lessThan(under, vec4(kMasked)));
        const float s = dot(w, vec4(1.0f));
        w /= s + 1.0e-6f;
        alone = max(alone, clamp(1.0f - 4.0f * s, 0.0f, 1.0f));
    }
    vec3 c = textureLod(sampler2D(r_previous_interpolation_source, s_LinearClamp), a0, 0.0f).rgb * w.x +
             textureLod(sampler2D(r_current_interpolation_source, s_LinearClamp), a1, 0.0f).rgb * w.y +
             textureLod(sampler2D(r_previous_interpolation_source, s_LinearClamp), a2, 0.0f).rgb * w.z +
             textureLod(sampler2D(r_current_interpolation_source, s_LinearClamp), a3, 0.0f).rgb * w.w;
    imageStore(rw_output, p, vec4(mix(c, now, alone), 0.0f));
}