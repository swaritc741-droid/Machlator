// A kernel that fetches its vertices through the pipeline's MTLStageInputOutputDescriptor, as a hull kernel does.
// run_stage_in_exec_test.py gives it several descriptors (specialization constants) and compares what it read.
#include <metal_stdlib>
using namespace metal;

struct Vertex {
    float3 a [[attribute(0)]];
    float4 b [[attribute(1)]];
    float4 c [[attribute(2)]];
    float2 d [[attribute(3)]];
    uint4 e [[attribute(4)]];
    int3 f [[attribute(5)]];
};

kernel void k(Vertex v [[stage_in]], uint id [[thread_position_in_grid]], device uint4* o [[buffer(3)]]) {
    device uint4* p = o + id * 6u;
    p[0] = as_type<uint4>(float4(v.a, 0.0f));
    p[1] = as_type<uint4>(v.b);
    p[2] = as_type<uint4>(v.c);
    p[3] = as_type<uint4>(float4(v.d, 0.0f, 0.0f));
    p[4] = v.e;
    p[5] = uint4(as_type<uint3>(v.f), 0u);
}
