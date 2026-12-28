// SPDX-License-Identifier: GPL-3.0-or-later
// Machlator: shared by the two passes that check LSFG's generated frame (settle_ways.comp, settle_draw.comp).

// LsfgConstants (lsfg_common.cpp), the same buffer as the generate pass.
layout(std140, set = 0, binding = 0) uniform Constants {
    ivec2 input_offset;
    uint first_iter;
    uint first_iter_s;
    uint color_kind;
    uint hdr;
    float inv_scale;    // 1 / flow scale: LSFG's motion times this = pixels
    float moment;       // of the generated frame: 0 = the frame before, 1 = the frame after
};
layout(set = 0, binding = 1) uniform sampler edge;
layout(set = 0, binding = 2) uniform texture2D frame_before;
layout(set = 0, binding = 3) uniform texture2D frame_after;

// A tile is kTile x kTile pixels and takes kTexels texels in a row of the tile image (RGBA16F):
//   0, 1   the ways 1..4, two a texel: how far the picture moves from the frame before to the frame after, in pixels
//   2, 3   what each frame is worth for ways 0..3 where only one of them shows the point: before, after, before, after
//   4      the same for way 4
// Way 0 is standing still. A first number of kFine or more: LSFG's own frame stays in this tile.
const int kTile = 8;
const int kTexels = 5;
const int kWays = 5;
const float kNoWay = 20000.0;
const float kFine = 40000.0;

mediump float apart(mediump vec3 a, mediump vec3 b) { return dot(abs(a - b), vec3(0.25, 0.5, 0.25)); }
mediump vec3 before_at(vec2 p, vec2 px) { return textureLod(sampler2D(frame_before, edge), p * px, 0.0).rgb; }
mediump vec3 after_at(vec2 p, vec2 px) { return textureLod(sampler2D(frame_after, edge), p * px, 0.0).rgb; }
bool inside(vec2 p, vec2 size) { return all(greaterThanEqual(p, vec2(0.0))) && all(lessThan(p, size)); }