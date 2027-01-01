// The functions of a Metal source the compiler refuses (runtime/graphics/metal/metal_runtime_msl_rescue.hpp).
#include <cstdio>
#include <string>
#include <vector>

#include "graphics/metal/metal_runtime_msl_rescue.hpp"

using machlator::gfx::metal::ShaderStage;
namespace msl = machlator::gfx::metal::msl;

static int g_failed = 0, g_checks = 0;

static void expect(const char* what, const std::string& source, const std::vector<msl::MslEntryPoint>& want,
                   const std::vector<std::pair<std::string, std::string>>& defines = {}) {
    ++g_checks;
    const std::vector<msl::MslEntryPoint> got = msl::declared_entries(source, defines);
    bool same = got.size() == want.size();
    for (size_t i = 0; same && i < got.size(); ++i) same = got[i].name == want[i].name && got[i].stage == want[i].stage;
    if (same) return;
    ++g_failed;
    std::printf("FAILED: %s; got", what);
    for (const msl::MslEntryPoint& e : got) std::printf(" %s:%d", e.name.c_str(), static_cast<int>(e.stage));
    std::printf("\n");
}

int main() {
    const std::string head = "#include <metal_stdlib>\nusing namespace metal;\n";
    expect("a kernel whose variables are named as stages are", head + R"(
struct Cluster { float4 vertex; uint object[4][8]; };
kernel void main0(texturecube<float, access::write> t [[texture(0)]], constant Cluster& object [[buffer(0)]],
                  uint3 p [[thread_position_in_grid]]) {
    float3 vertex = normalize(float3(p));
    float object2 = dot(vertex, vertex), mesh = length(vertex);
    if (mesh > 1.0) { float fragment = fract(mesh); t.write(float4(vertex, fragment), p.xy, p.z); }
}
)", {{"main0", ShaderStage::Compute}});
    expect("the forms a declaration has", head + R"(
struct Out { float4 position [[position]]; };
vertex Out vs(uint id [[vertex_id]]) { Out o; return o; }
[[ early_fragment_tests ]] fragment float4 fs(Out in [[stage_in]]) { return float4(1); }
[[vertex]] float4 newer(uint id [[vertex_id]]) { return float4(id); }
kernel [[max_total_threads_per_threadgroup(64)]] void limited(uint i [[thread_position_in_grid]]) {}
fragment vec<float, 4> with_template(Out in [[stage_in]]) { return 0; }
fragment metal::float4 with_space(Out in [[stage_in]]) { return 0; }
)", {{"vs", ShaderStage::Vertex}, {"fs", ShaderStage::Fragment}, {"newer", ShaderStage::Vertex},
     {"limited", ShaderStage::Compute}, {"with_template", ShaderStage::Fragment}, {"with_space", ShaderStage::Fragment}});
    expect("names of variables, parameters and functions", head + R"(
constant float3 vertex = normalize(float3(1));
constant float kernel[2] = {1, 2};
float object(float x) { return x; }
float blur(float3 vertex, constant float& mesh [[buffer(0)]]) { return object(vertex.x) * mesh; }
)", {});
    expect("in a namespace, declared before", head + R"(
namespace a { namespace b {
kernel void f(uint i [[thread_position_in_grid]]);
struct S { int kernel; };
kernel void f(uint i [[thread_position_in_grid]]) { S s; s.kernel = int(i); }
} }
kernel void g(uint i [[thread_position_in_grid]]) {}
)", {{"f", ShaderStage::Compute}, {"g", ShaderStage::Compute}});
    const std::string branches = head + R"(
#define ENTRY kernel
// kernel void in_a_comment(uint i) {}
/* kernel void in_another(uint i) {} */
#ifdef WIDE
ENTRY void main0(texture2d<float> a [[texture(0)]]) {
#else
ENTRY void main0(texture3d<float> a [[texture(0)]]) {
#endif
}
#if defined(WIDE) && __METAL_VERSION__ >= 200
kernel void wide(uint i [[thread_position_in_grid]]) {}
#endif
kernel void last(uint i [[thread_position_in_grid]]) {}
)";
    expect("both arms of a branch open a body", branches, {{"main0", ShaderStage::Compute}, {"last", ShaderStage::Compute}});
    expect("with a macro of the program", branches,
           {{"main0", ShaderStage::Compute}, {"wide", ShaderStage::Compute}, {"last", ShaderStage::Compute}}, {{"WIDE", "1"}});
    expect("a source that refuses itself", head + "#error not for this one\nkernel void f() {}\n", {});
    expect("cut off in the middle", head + "kernel void f(uint i [[thread_position_in_grid]]) { float4 vertex = abs(", {{"f", ShaderStage::Compute}});
    expect("brackets that do not match", "}}) ]] kernel void f() {} } kernel", {{"f", ShaderStage::Compute}});
    expect("nothing", "", {});
    std::printf("msl_rescue: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
