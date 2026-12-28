// Machlator's own pass, not AMD's (MIT, as the runtime). It gives things that leave no depth and no motion vectors (the glass of a
// street lamp, smoke, a glow, a light's flare) the way they really go.
//
// The generator believes the game's vectors. At such a thing they are those of the ground behind it, so in the generated frame
// the thing came out twice, half a step of the background to the one side and half a step to the other. Here each pixel of the
// current frame is looked up in the previous one at the place its vector leads to. Where the picture there is another one, and no
// depth says that something stood in front, other ways are tried: none at all, the optical flow's, and those of the things around
// it (a lamp's glass goes with its post). The one that leads to the same picture becomes the pixel's vector, and its depth becomes
// a nearer one, so that the passes after this one take it for what it is: something in front of the ground, with its own way
// (written by mlr_frameinterpolation_own_settle_pass.glsl, which first asks the pixels around).

#version 450

#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_samplerless_texture_functions : require

#define FFX_FRAMEINTERPOLATION_BIND_SRV_PREVIOUS_INTERPOLATION_SOURCE           0
#define FFX_FRAMEINTERPOLATION_BIND_SRV_CURRENT_INTERPOLATION_SOURCE            1
#define FFX_FRAMEINTERPOLATION_BIND_SRV_DILATED_MOTION_VECTORS                  2
#define FFX_FRAMEINTERPOLATION_BIND_SRV_DILATED_DEPTH                           3
#define FFX_FRAMEINTERPOLATION_BIND_SRV_OPTICAL_FLOW                            4
#define FFX_FRAMEINTERPOLATION_BIND_SRV_COUNTERS                                5

#define FFX_FRAMEINTERPOLATION_BIND_SRV_RECONSTRUCTED_DEPTH_PREVIOUS_FRAME      6
#define FFX_FRAMEINTERPOLATION_BIND_SRV_MLR_HUD_MASK                            7

#define FFX_FRAMEINTERPOLATION_BIND_UAV_MLR_OWN_MOTION                          8

#define FFX_FRAMEINTERPOLATION_BIND_CB_FRAMEINTERPOLATION                       9

#include "frameinterpolation/ffx_frameinterpolation_callbacks_glsl.h"
#include "frameinterpolation/ffx_frameinterpolation_common.h"

// The way (uv), the depth, 1 = found.
layout (set = 0, binding = FFX_FRAMEINTERPOLATION_BIND_UAV_MLR_OWN_MOTION, rgba16f) uniform writeonly image2D rw_mlr_own_motion;

layout (local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

const float kSpread  = 3.0f;    // pixels between the nine places of the picture that are compared
const float kApart   = 8.0f;    // pixels between two ways that are not the same one
const int   kRim     = 2;       // texels of the scene
const float kGround  = 0.12f;   // the picture does not go with the ground ...
const float kFits    = 0.06f;   // it goes along another one ...
const float kBetter  = 0.4f;    // ... and that much better
const float kNearer  = 1.6f;    // the depth of a thing without one: the ground's behind it, divided by this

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

const int kTaps = 9;
vec3 patchNow[kTaps];
vec2 Tap(int i)
{
    return vec2(i % 3 - 1, i / 3 - 1) * kSpread;
}
vec2 place;       // of the pixel, in the frame's uv
vec2 toScreen;    // the vectors' uv (the scene's rectangle) in the frame's

// The same surface: neither something in front of it nor what lies behind its edge.
bool SameDepth(float there, float depth)
{
    return there < depth * 1.05f + 1.0e-6f && there > depth * 0.9f - 1.0e-6f;
}

// The ground lay open at that place of the previous frame, and right around it: beside the rim of a thing the picture differs
// because the thing went over it, which the passes after this one see by themselves.
bool GroundThen(ivec2 then, float depth)
{
    bool open = SameDepth(LoadReconstructedDepthPreviousFrame(then), depth);
    for (int i = 0; i < 4 && open; ++i)
    {
        const ivec2 q = clamp(then + ivec2((i & 1) == 0 ? -kRim : kRim, (i & 2) == 0 ? -kRim : kRim), ivec2(0), RenderSize() - 1);
        open = LoadReconstructedDepthPreviousFrame(q) <= depth * 1.25f + 1.0e-6f;
    }
    return open;
}

// The interface stands still over the ground: the mask pass has found it, and it is kept as it is.
bool NearHud(vec2 at)
{
    if ((GetDispatchFlags() & FFX_FRAMEINTERPOLATION_DISPATCH_MLR_HUD_MASK) == 0u)
    {
        return false;
    }
    const vec2 r = (kSpread + 2.0f) / vec2(DisplaySize());
    return MlrTouchesHud(at) || MlrTouchesHud(at + r) || MlrTouchesHud(at - r) || MlrTouchesHud(at + vec2(r.x, -r.y)) || MlrTouchesHud(at + vec2(-r.x, r.y));
}

float Miss(vec2 way)
{
    const vec2 at = place + way * toScreen, px = 1.0f / vec2(DisplaySize());
    float sum = 0.0f;
    for (int i = 0; i < kTaps; ++i)
    {
        sum += Largest(abs(patchNow[i] - Shown(SamplePreviousBackbuffer(at + Tap(i) * px))));
    }
    return sum / float(kTaps);
}

// Near the far side of a wide thing its vector leads to a place still on the thing, and the picture seems to follow it. Then the
// other end tells: the ground that lay under the thing in the previous frame would be there, uncovered, in this one.
float MissAhead(vec2 way, vec2 ground, float depth)
{
    const vec2 lr = (place - vec2(InterpolationRectBase()) / vec2(DisplaySize())) / toScreen + way - ground;
    if (!IsUvInside(lr) || !SameDepth(LoadDilatedDepth(clamp(ivec2(lr * vec2(RenderSize())), ivec2(0), RenderSize() - 1)), depth))
    {
        return 0.0f;
    }
    const vec2 at = place + (way - ground) * toScreen, px = 1.0f / vec2(DisplaySize());
    float sum = 0.0f;
    for (int i = 0; i < kTaps; ++i)
    {
        sum += Largest(abs(patchNow[i] - Shown(SampleCurrentBackbuffer(at + Tap(i) * px))));
    }
    return sum / float(kTaps);
}

vec2 best, ground;
float bestMiss, bestDepth, groundMiss, groundDepth;
void Try(vec2 way, float depth)
{
    if (length((way - ground) * vec2(InterpolationRectSize())) < kApart ||
        Largest(abs(patchNow[kTaps / 2] - Shown(SamplePreviousBackbuffer(place + way * toScreen)))) > 2.0f * kFits)
    {
        return;
    }
    const float miss = Miss(way);
    if (miss < min(bestMiss, kFits) && max(groundMiss, MissAhead(way, ground, groundDepth)) > max(kGround, miss / kBetter))
    {
        bestMiss = miss;
        best = way;
        bestDepth = depth;
    }
}

void main()
{
    const ivec2 cell = ivec2(gl_GlobalInvocationID.xy), p = cell * 2;  // one pixel of four is looked at
    if (!IsOnScreen(p, RenderSize()))
    {
        return;
    }
    const vec2  way   = LoadDilatedMotionVector(p);
    const float depth = LoadDilatedDepth(p);
    vec4 found = vec4(0.0f);

    const vec2 uv = (vec2(p) + 0.5f) / vec2(RenderSize());
    if (FrameIndexSinceLastReset() != 0 && IsUvInside(uv + way) && length(way * vec2(InterpolationRectSize())) > 2.0f)
    {
        toScreen = vec2(InterpolationRectSize()) / vec2(DisplaySize());
        place    = vec2(InterpolationRectBase()) / vec2(DisplaySize()) + uv * toScreen;
        const vec2 px = 1.0f / vec2(DisplaySize());
        for (int i = 0; i < kTaps; ++i)
        {
            patchNow[i] = Shown(SampleCurrentBackbuffer(place + Tap(i) * px));
        }
        const float miss = Miss(way);
        const ivec2 then = clamp(ivec2((uv + way) * vec2(RenderSize())), ivec2(0), RenderSize() - 1);
        if (GroundThen(then, depth) && !NearHud(place) && !NearHud(place + way * toScreen))
        {
            groundMiss = miss;
            groundDepth = depth;
            ground = way;
            bestMiss = 1.0e9f;
            const float ahead = depth * kNearer + 1.0e-6f;
            Try(vec2(0.0f), ahead);
            Try(LoadOpticalFlow(clamp(ivec2(uv * vec2(GetOpticalFlowSize2())), ivec2(0), GetOpticalFlowSize2() - 1)) / toScreen, ahead);
            for (int i = 0; i < 8; ++i)
            {
                const vec2  dir = vec2(i == 0 || i == 4 || i == 5 ? 1.0f : i == 1 || i == 6 || i == 7 ? -1.0f : 0.0f,
                                       i == 2 || i == 4 || i == 6 ? 1.0f : i == 3 || i == 5 || i == 7 ? -1.0f : 0.0f);
                const ivec2 q = p + ivec2(dir * (float(RenderSize().y) * ((i & 1) == 0 ? 0.04f : 0.09f)));
                if (IsOnScreen(q, RenderSize()))
                {
                    const vec2 other = LoadDilatedMotionVector(q);
                    Try(other, max(LoadDilatedDepth(q), ahead));
                }
            }
            if (bestMiss < kFits)
            {
                found = vec4(best, bestDepth, 1.0f);
            }
        }
    }
    imageStore(rw_mlr_own_motion, cell, found);
}
