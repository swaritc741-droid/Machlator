// Machlator's own pass, not AMD's (MIT, as the runtime). It finds the interface in a frame that can only be had with the
// interface in it, from the frames and the game's motion vectors alone, so it needs to know nothing about the game.
//
// A pixel belongs to the interface when it has not changed since the previous frame although the game's vectors say that
// the scene there has moved, and the picture does not move along them either. Both directions are tried (this pixel in the
// previous frame, the previous pixel in this one): near one side of an element the first says nothing, near the other the
// second. The inside of an element wider than the motion stays unmarked; there the interpolation gives the element's own
// colour anyway. Where the vectors around a pixel differ, or the one at the place compared is not what they lead to, one
// thing covers another: the pictures differ there without any interface, and no new mark is made.
//
// Once is no proof: in a moving scene many a pixel happens to look like the one that was there before it (a wall of
// bricks, gravel), and a mark there makes the interpolation take a piece of the wrong frame. A chance does not repeat, the
// interface does, so a pixel counts from the kSights-th sighting on, with no change of its colour in between. A sure one
// takes in its neighbours that have not changed. A mark is kept while the pixel does not change (when the camera stands
// still nothing can be told) and a sure one lives one more frame when it does (a counter that ticks). The interpolation
// (ffx_frameinterpolation.h) leaves marked pixels where they are and takes no colour of the scene from them.

#version 450

#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_samplerless_texture_functions : require

#define FFX_FRAMEINTERPOLATION_BIND_SRV_PREVIOUS_INTERPOLATION_SOURCE           0
#define FFX_FRAMEINTERPOLATION_BIND_SRV_CURRENT_INTERPOLATION_SOURCE            1
#define FFX_FRAMEINTERPOLATION_BIND_SRV_DILATED_MOTION_VECTORS                  2
#define FFX_FRAMEINTERPOLATION_BIND_SRV_COUNTERS                                3

#define FFX_FRAMEINTERPOLATION_BIND_UAV_MLR_HUD_MASK                            4

#define FFX_FRAMEINTERPOLATION_BIND_CB_FRAMEINTERPOLATION                       5

#include "frameinterpolation/ffx_frameinterpolation_callbacks_glsl.h"
#include "frameinterpolation/ffx_frameinterpolation_common.h"

layout (local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

const float kStill  = 0.03f;         // "has not changed": the game's dithering and film grain stay below it
const float kFollow = 0.06f;         // "does not move with the scene"
const float kLess   = 3.0f;          // and by this much more than it changed
const float kSights = 2.0f;          // sightings in a row that make a mark; one below 0.5 does not count yet
const float kSure   = 0.95f;         // a mark seen once more; its neighbours that have not changed join it at kJoined
const float kJoined = 0.75f;
const float kSame   = 0.003f;        // the same to the last bit of an 8-bit picture
const float kEdge   = 0.10f;         // a line of the picture that stands still
const float kFade   = 0.34f;         // what a mark loses in a frame that changes it: a sure one stays above one half once

float Largest(vec3 d)
{
    return max(d.r, max(d.g, d.b));
}

// The thresholds are meant for a display-encoded picture: linear light (an HDR frame in scRGB) is brought to one first.
vec3 Shown(vec3 c)
{
    if (BackBufferTransferFunction() != 2)
    {
        return c;
    }
    const vec3 v = max(c, vec3(0.0f));
    return sqrt(v / (1.0f + v));
}

// How far `c` is from everything the other frame shows around uv: the four texels a bilinear sample there would mix.
float Outside(bool inPrevious, vec2 uv, vec3 c)
{
    const ivec2 size = DisplaySize();
    const ivec2 b    = ivec2(floor(uv * vec2(size) - 0.5f));
    vec3 lo = vec3(1e9f), hi = vec3(-1e9f);
    for (int i = 0; i < 4; ++i)
    {
        const ivec2 q = clamp(b + ivec2(i & 1, i >> 1), ivec2(0), size - 1);
        const vec3  v = Shown(inPrevious ? LoadPreviousBackbuffer(q) : LoadCurrentBackbuffer(q));
        lo = min(lo, v);
        hi = max(hi, v);
    }
    return max(Largest(lo - c), Largest(c - hi));
}

// The way from a pixel of this frame to its place in the previous one, in the frame's uv.
vec2 ToPrevious(vec2 uv)
{
    const vec2 uvRect = (uv * vec2(DisplaySize()) - vec2(InterpolationRectBase())) / vec2(InterpolationRectSize());
    const ivec2 q = clamp(ivec2(uvRect * vec2(RenderSize())), ivec2(0), RenderSize() - 1);
    return LoadDilatedMotionVector(q) * vec2(InterpolationRectSize()) / vec2(DisplaySize());
}

// Whether the scene at uv moves as expected. Where it does not, something in front or behind goes its own way and covers
// one of the two places compared: the pictures differ there without any interface.
bool SameMotion(vec2 there, vec2 expected)
{
    const vec2 size = vec2(DisplaySize());
    return length((there - expected) * size) < 1.0f + 0.2f * length(expected * size);
}

// Whether something of the picture stands still here, across the way the scene goes: the rim of an element, a letter, or a place
// of the same colour that is marked already. The inside of a wide even thing that goes its own way (a street lamp's glass has no depth and no vectors,
// so it seems not to follow the scene) looks as if it stood still too, but there nothing does.
bool StandsStill(ivec2 p, vec3 cur, vec2 toPrev)
{
    const vec2 way = normalize(toPrev * vec2(DisplaySize()));
    for (int i = 0; i < 8; ++i)
    {
        const float d = (i < 2 ? 2.0f : i < 4 ? 5.0f : i < 6 ? 10.0f : 16.0f) * ((i & 1) == 0 ? 1.0f : -1.0f);
        const ivec2 q = clamp(p + ivec2(round(way * d)), ivec2(0), DisplaySize() - 1);
        const vec3  there = Shown(LoadCurrentBackbuffer(q));
        const float apart = Largest(abs(there - cur));
        if (apart < kStill ? MlrLoadHudMask(q) > 0.5f : apart > kEdge && Largest(abs(there - Shown(LoadPreviousBackbuffer(q)))) < kStill)
        {
            return true;
        }
    }
    return false;
}

void main()
{
    const ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    if (!IsOnScreen(p, DisplaySize()))
    {
        return;
    }
    if (!IsInRect(p, InterpolationRectBase(), InterpolationRectSize()) || FrameIndexSinceLastReset() == 0)
    {
        MlrStoreHudMask(p, 0.0f);
        return;
    }

    const vec3  cur   = Shown(LoadCurrentBackbuffer(p));
    const vec3  prev  = Shown(LoadPreviousBackbuffer(p));
    const float still = Largest(abs(cur - prev));
    float       mark  = MlrLoadHudMask(p);

    if (still >= kStill)
    {
        mark = mark > kSure ? mark - kFade : 0.0f;
    }
    else if (mark <= kSure)
    {
        const vec2 uv     = (vec2(p) + 0.5f) / vec2(DisplaySize());
        const vec2 toPrev = ToPrevious(uv);
        if (length(toPrev * vec2(DisplaySize())) > 0.5f)
        {
            const vec2 edge = 2.0f / vec2(RenderSize());
            const vec2 pp = ToPrevious(uv + edge), nn = ToPrevious(uv - edge);
            const vec2 pn = ToPrevious(uv + edge * vec2(1, -1)), np = ToPrevious(uv - edge * vec2(1, -1));
            if (SameMotion(pp, toPrev) && SameMotion(nn, toPrev) && SameMotion(pn, toPrev) && SameMotion(np, toPrev))
            {
                // On the ground of a turning camera the vectors grow and turn along the way: this much over its length.
                const vec2 steps = toPrev / (4.0f * edge);
                const vec2 grown = (pp + pn - nn - np) * steps.x + (pp + np - nn - pn) * steps.y;
                float follow = 0.0f;
                if (IsUvInside(uv + toPrev) && SameMotion(ToPrevious(uv + toPrev), toPrev + grown))
                {
                    follow = Outside(true, uv + toPrev, cur);
                }
                if (IsUvInside(uv - toPrev) && SameMotion(ToPrevious(uv - toPrev), toPrev - grown))
                {
                    follow = max(follow, Outside(false, uv - toPrev, prev));
                }
                if (follow > max(kFollow, kLess * still) && StandsStill(p, cur, toPrev))
                {
                    mark = mark > 0.5f ? 1.0f : mark + 0.55f / kSights;
                }
            }
        }
        if (mark < kJoined)
        {
            float around = 0.0f;
            for (int i = 0; i < 4; ++i)
            {
                const ivec2 d = ivec2(i == 0 ? 1 : i == 1 ? -1 : 0, i == 2 ? 1 : i == 3 ? -1 : 0);
                around = max(around, max(MlrLoadHudMask(p + d), MlrLoadHudMask(p + d * 2)));
            }
            // The even inside of an element is the same to the last bit, from frame to frame and from place to place.
            for (int i = 0; i < 4 && around <= kSure && still < kSame; ++i)
            {
                const ivec2 q = clamp(p + ivec2(i == 0 ? 6 : i == 1 ? -6 : 0, i == 2 ? 6 : i == 3 ? -6 : 0), ivec2(0), DisplaySize() - 1);
                if (MlrLoadHudMask(q) > 0.5f && Largest(abs(Shown(LoadCurrentBackbuffer(q)) - cur)) < kSame)
                {
                    around = 1.0f;
                }
            }
            if (around > kSure)
            {
                mark = kJoined;
            }
        }
    }
    MlrStoreHudMask(p, mark);
}
