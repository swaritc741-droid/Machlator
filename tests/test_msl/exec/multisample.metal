// For multisample_exec.py: draws into a multisampled target and reads its single samples.
#include <metal_stdlib>
using namespace metal;

struct Edge {
    float4 position [[position]];
    float across;
};

// One triangle over the lower left half of the target: the pixels on its long side are covered in part.
vertex Edge ms_vertex(uint id [[vertex_id]]) {
    const float2 at[3] = {float2(-1.0, -1.0), float2(1.0, -1.0), float2(-1.0, 1.0)};
    Edge out;
    out.position = float4(at[id], 0.25 + 0.25 * float(id), 1.0);
    out.across = at[id].x;
    return out;
}

// Every sample gets values of its own.
fragment float4 ms_fragment(Edge in [[stage_in]], uint sample [[sample_id]]) {
    const float2 where = get_sample_position(sample);
    return float4(float(sample) + 1.0, where.x, where.y, 1.0);
}

// Per pixel: the four samples' first channels, the sum of the fourth, the samples' number, the size and the depths.
kernel void ms_read(texture2d_ms<float, access::read> color [[texture(0)]],
                    depth2d_ms<float, access::read> depth [[texture(1)]],
                    device float* out [[buffer(3)]],
                    uint2 at [[thread_position_in_grid]]) {
    const uint n = color.get_num_samples();
    device float* o = out + (at.y * color.get_width() + at.x) * 16;
    for (uint s = 0; s < 4; ++s) {
        const float4 c = color.read(at, s);
        o[s] = c.x;
        o[4 + s] = c.y + c.z * 16.0;
        o[8 + s] = depth.read(at, s);
    }
    o[12] = color.read(at, 0).w + color.read(at, 1).w + color.read(at, 2).w + color.read(at, 3).w;
    o[13] = float(n);
    o[14] = float(color.get_width() * 1000 + color.get_height());
    o[15] = float(depth.get_num_samples());
}
