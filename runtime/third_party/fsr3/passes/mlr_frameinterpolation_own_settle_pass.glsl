// Machlator's own pass, not AMD's (MIT, as the runtime): the second half of mlr_frameinterpolation_own_motion_pass.glsl: what it found is taken over where the pixels around say the
// same, and grows to the thing's rim, where a patch of the picture holds both the thing and the ground.
#version 450

#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_samplerless_texture_functions : require

#define FFX_FRAMEINTERPOLATION_BIND_SRV_PREVIOUS_INTERPOLATION_SOURCE           0
#define FFX_FRAMEINTERPOLATION_BIND_SRV_CURRENT_INTERPOLATION_SOURCE            1
#define FFX_FRAMEINTERPOLATION_BIND_SRV_MLR_OWN_MOTION                          2

#define FFX_FRAMEINTERPOLATION_BIND_UAV_RECONSTRUCTED_DEPTH_PREVIOUS_FRAME      3
#define FFX_FRAMEINTERPOLATION_BIND_UAV_DILATED_MOTION_VECTORS                  4
#define FFX_FRAMEINTERPOLATION_BIND_UAV_DILATED_DEPTH                           5

#define FFX_FRAMEINTERPOLATION_BIND_CB_FRAMEINTERPOLATION                       6

#include "frameinterpolation/ffx_frameinterpolation_callbacks_glsl.h"
#include "frameinterpolation/ffx_frameinterpolation_common.h"

layout (set = 0, binding = FFX_FRAMEINTERPOLATION_BIND_SRV_MLR_OWN_MOTION) uniform texture2D r_mlr_own_motion;

layout (local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

float Largest(vec3 d)
{
    return max(d.r, max(d.g, d.b));
}

vec3 Shown(vec3 c)
{
    if (BackBufferTransferFunction() != 2)
    {
        return c;
    }
    const vec3 v = max(c, vec3(0.0f));
    return sqrt(v / (1.0f + v));
}


const float kKeep = 0.5f;   // the share of the places around that must say the same: of a pixel something was found for,
const float kJoin = 0.2f;   // and of one that nothing was found for

void main()
{
    const ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    if (!IsOnScreen(p, RenderSize()))
    {
        return;
    }
    const vec4 own = texelFetch(r_mlr_own_motion, p / 2, 0);
    vec4  around[16];
    vec2  way = own.xy;
    float depth = own.z, n = 0.0f;
    for (int i = 0; i < 16; ++i)
    {
        const float a = (float(i) + (i < 8 ? 0.0f : 0.5f)) * 0.785398f;
        const ivec2 q = clamp(p + ivec2(round(vec2(cos(a), sin(a)) * (i < 8 ? 2.0f : 5.0f))), ivec2(0), RenderSize() - 1);
        around[i] = texelFetch(r_mlr_own_motion, q / 2, 0);
        n += around[i].w;
    }
    if (n == 0.0f)
    {
        return;
    }
    const vec2 size = vec2(InterpolationRectSize());
    if (own.w == 0.0f)
    {
        // The way that most of those around agree with.
        float most = 0.0f;
        for (int i = 0; i < 16; ++i)
        {
            if (around[i].w == 0.0f) continue;
            float same = 0.0f;
            for (int k = 0; k < 16; ++k)
            {
                same += around[k].w * float(length((around[k].xy - around[i].xy) * size) < 6.0f);
            }
            if (same > most)
            {
                most = same;
                way = around[i].xy;
                depth = around[i].z;
            }
        }
        n = most / 16.0f;
        if (n < kJoin) return;
    }
    else
    {
        float same = 0.0f;
        for (int k = 0; k < 16; ++k)
        {
            same += around[k].w * float(length((around[k].xy - way) * size) < 6.0f);
        }
        n = same / 16.0f;
        if (n < kKeep) return;
    }
    const vec2 uv = (vec2(p) + 0.5f) / vec2(RenderSize());
    if (own.w == 0.0f || ((p.x | p.y) & 1) != 0)
    {
        const vec2 toScreen = size / vec2(DisplaySize());
        const vec2 place = vec2(InterpolationRectBase()) / vec2(DisplaySize()) + uv * toScreen;
        const vec3 now = Shown(SampleCurrentBackbuffer(place));
        const float fits = Largest(abs(now - Shown(SamplePreviousBackbuffer(place + way * toScreen))));
        const float ground = Largest(abs(now - Shown(SamplePreviousBackbuffer(place + RWLoadDilatedMotionVectors(p) * toScreen))));
        if (fits > 0.1f || (n < 0.7f && fits > 0.5f * ground)) return;
    }
    if (depth <= RWLoadDilatedDepth(p)) return;
    StoreDilatedMotionVectors(p, way);
    StoreDilatedDepth(p, depth);
    BilinearSamplingData b = GetBilinearSamplingData(uv + way, RenderSize());
    for (int i = 0; i < 4; ++i)
    {
        const ivec2 q = b.iBasePos + b.iOffsets[i];
        if (b.fWeights[i] > fReconstructedDepthBilinearWeightThreshold && IsOnScreen(q, RenderSize()))
        {
            UpdateReconstructedDepthPreviousFrame(q, depth);
        }
    }
}
