#include <metal_stdlib>
#include <simd/simd.h>
using namespace metal;

// Pairs of vertex and fragment functions that run_draw_exec_test.py draws one triangle with. It covers the target; its
// corners are (-1, 1), (3, 1), (-1, -3), so the weights of a pixel follow from its place.

struct Lacking {
    float4 p [[position]];
    float4 given [[user(locn0)]];
};
struct Reads {
    float4 p [[position]];
    float4 given [[user(locn0)]];
    float4 lacking [[user(locn3)]];
    uint4 numbers [[user(locn4), flat]];
    float2 named [[user(made_up)]];
};
struct Weights {
    float4 p [[position]];
    float3 w [[barycentric_coord, center_perspective]];
};
struct Sampled {
    float4 p [[position]];
};

vertex Lacking corners_v(uint i [[vertex_id]]) {
    Lacking o;
    o.p = float4(i == 1 ? 3 : -1, i == 2 ? -3 : 1, 0.5, 1);
    o.given = float4(1, 2, 3, 4);
    return o;
}
fragment float4 lacking_f(Reads in [[stage_in]]) {
    return float4(dot(in.lacking, float4(1, 2, 4, 8)), float(in.numbers.x + in.numbers.z * 2u + in.numbers.w * 4u), in.named.x + in.named.y, in.given.w);
}
fragment float4 weights_f(Weights in [[stage_in]]) { return float4(in.w, in.w.x + in.w.y + in.w.z); }
fragment float4 sample_f(Sampled in [[stage_in]], uint s [[sample_id]]) {
    const float2 at = get_sample_position(s);
    return float4(at, at * at);
}
