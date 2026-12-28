// SPDX-License-Identifier: Apache-2.0
// The passes around a neural frame generator of the kind of Arm's NFRU v1. Written for Machlator from the published Python of
// Arm's Neural Graphics Model Gym (Apache-2.0, see ../README.md), not from Arm's shaders.
//
// Every position is a share of the picture (0..1), every vector too, whatever the size of the image it lies in:
//   the output's size      the two real pictures, the mask of the interface, the generated picture
//   the grid               half of it: the game's vectors moved to the time of the generated picture, holes, depth
//   the network's size     a quarter: the optical flow moved the same way, the network's input and its answer
// Depth is reversed (1 near, 0 infinitely far). "Before" is the previous real picture, "now" the current one.

layout (set = 0, binding = 0, std140) uniform cbNF_t
{
    ivec2 iOutputSize;   // of the two pictures
    ivec2 iRenderSize;   // the used part of the depth and vector images
    ivec2 iGridSize;
    ivec2 iNetSize;
    ivec2 iFlowSize;     // of the picture the optical flow was searched in: the unit of its vectors
    uint  uTransfer;     // as the frame generation's other passes: 0 = display-encoded, 1 = PQ, 2 = linear with values over 1
    uint  uFlags;        // kFlag*
    uint  uSeed;
    float fClipSeparation, fClipPower;   // the depth test of the uncovered ground
    float fAnswerStep;   // of the network's answer: one step of its 8-bit values
} cbNF;

const uint kFlagReset = 1u;      // there is no picture before this one
const uint kFlagInterface = 2u;  // the mask of the interface counts
const float kMasked = 0.02f;     // from this value of the mask on a pixel is the interface's

const float kDepthLog = 1200.0f;
const float kDepthTop = 1.1f;

// 1 far .. 0 near, on a logarithmic scale.
float NormalDepth(float d)
{
    return 1.0f - log(kDepthLog * d + 1.0f) / log(kDepthLog + 1.0f);
}

// Where the point at `uv` with the depth `d` was (or will be) by the camera's movement alone, as a vector.
// `bad` = behind the camera.
vec2 CameraMotion(vec2 uv, float d, mat4 to, out bool bad)
{
    const vec4 c = to * vec4(2.0f * uv.x - 1.0f, 1.0f - 2.0f * uv.y, d, 1.0f);
    bad = c.w < 0.0f;
    const vec2 v = vec2(c.x / c.w * 0.5f + 0.5f, 0.5f - c.y / c.w * 0.5f) - uv;
    if (any(isnan(v)) || any(isinf(v)) || all(lessThan(abs(v), vec2(1.0e-5f))))
    {
        return vec2(0.0f);
    }
    return v;
}

// A vector and a depth in 31 bits, ordered by nearness: of several sources that move to one place an atomic maximum keeps
// the nearest. 11 bits of depth, 4 of exponent, 2 signs, 7 + 7 of the vector (pixels, in sixteenths).
const float kCodeScale = 16383.0f / 1023.0f;

uint PackVector(vec2 pixels, float nearness)
{
    const vec2  s = sign(pixels) * ceil(abs(pixels) * kCodeScale);
    const ivec2 i = ivec2(clamp(s, vec2(-16383.0f), vec2(16383.0f)));
    const uvec2 a = uvec2(abs(i));
    const uint  most = max(a.x, a.y);
    const uint  e = most == 0u ? 0u : uint(findMSB(most));
    const uint  shift = e > 6u ? e - 6u : 0u;
    const uvec2 m = min(a >> shift, uvec2(127u));
    const uint  d = uint(clamp(floor(nearness * (2047.0f / kDepthTop) + 0.5f), 0.0f, 2047.0f));
    return d << 20 | e << 16 | (i.y < 0 ? 1u << 15 : 0u) | (i.x < 0 ? 1u << 14 : 0u) | m.y << 7 | m.x;
}

vec2 UnpackVector(uint code)
{
    const uint e = code >> 16 & 15u;
    const uint shift = e > 6u ? e - 6u : 0u;
    const vec2 m = vec2(uvec2(code & 127u, code >> 7 & 127u) << shift);
    return vec2((code & 1u << 14) != 0u ? -m.x : m.x, (code & 1u << 15) != 0u ? -m.y : m.y) / kCodeScale;
}

// The nearness PackVector() takes. Points infinitely far away get different values, so that one of them wins for sure.
float Nearness(float d, ivec2 p, ivec2 size)
{
    float n = NormalDepth(d);
    if (n == 1.0f)
    {
        n += float(p.y + p.x * size.y) / float(size.x * size.y) * 0.1f;
    }
    return kDepthTop - n;
}

bool Inside(ivec2 p, ivec2 size)
{
    return all(greaterThanEqual(p, ivec2(0))) && all(lessThan(p, size));
}