// GoogleTest tests of the MSL source compiler (runtime/graphics/metal/msl_*.cpp) on synthetic MSL written for the
// tests (no game sources). Every SPIR-V module a test produces is also written to $MLR_MSL_TEST_OUT (when set) for
// spirv-val (run_msl_test.py).

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include "graphics/metal/metal_runtime_source_text.hpp"
#include "core/logger.hpp"
#include "engines/nxnative/nxnative_movies.hpp"
#include "graphics/metal/constexpr_sampler.hpp"
#include "graphics/metal/metal_shaders.hpp"
#include "graphics/metal/msl_lexer.hpp"
#include "graphics/metal/msl_parser.hpp"
#include "graphics/metal/msl_preprocess.hpp"
#include "graphics/metal/msl_to_air.hpp"

namespace machlator {
void log_msg(LogLevel, const char*, const char*, ...) {}
}  // namespace machlator

using namespace machlator::gfx::metal;
using namespace machlator::gfx::metal::msl;

namespace {

std::string pp(const std::string& src, std::vector<std::pair<std::string, std::string>> defs = {}) {
    std::string out, err;
    EXPECT_TRUE(preprocess(src, defs, out, err)) << err;
    return out;
}

// Compiles to SPIR-V, writes the module for spirv-val, returns the error (empty on success).
std::string spirv(const std::string& name, const std::string& src, std::vector<uint32_t>* words = nullptr,
                   MslOptions opts = {}) {
    std::vector<uint32_t> spv;
    MetallibFunction fn;
    std::string err;
    if (!compile_msl_to_spirv(src, "", opts, spv, fn, err)) return err.empty() ? "?" : err;
    if (spv.empty() || spv[0] != 0x07230203u) return "not a SPIR-V module";
    if (const char* dir = std::getenv("MLR_MSL_TEST_OUT")) {
        std::ofstream o(std::string(dir) + "/" + name + ".spv", std::ios::binary);
        o.write(reinterpret_cast<const char*>(spv.data()), static_cast<std::streamsize>(spv.size() * 4));
    }
    if (words) *words = spv;
    return "";
}

std::string compile_air(const std::string& src, air::AirModule& mod) {
    MetallibFunction fn;
    std::string err;
    compile_msl_to_air(src, "", MslOptions{}, mod, fn, err);
    return err;
}

const char* kPrelude =
    "#include <metal_stdlib>\n"
    "#include <metal_texture>\n"
    "using namespace metal;\n";

}  // namespace

// ---- preprocessor ----

TEST(MslPreprocess, ObjectAndFunctionMacros) {
    const std::string out = pp("#define N 4\n#define MUL(a,b) ((a)*(b))\nint x = MUL(N, 2);\n");
    EXPECT_NE(out.find("int x = ((4)*(2));"), std::string::npos) << out;
}

TEST(MslPreprocess, ConditionalsAndUndefinedIsZero) {
    const std::string out = pp("#if !UNDEFINED_THING\nA\n#else\nB\n#endif\n#ifdef X\nC\n#elif defined(Y) && Y > 1\nD\n#endif\n",
                               {{"Y", "2"}});
    EXPECT_NE(out.find('A'), std::string::npos);
    EXPECT_EQ(out.find('B'), std::string::npos);
    EXPECT_EQ(out.find('C'), std::string::npos);
    EXPECT_NE(out.find('D'), std::string::npos);
}

TEST(MslPreprocess, KeepsLineCount) {
    const std::string out = pp("#include <metal_stdlib>\n/* a\nb */\n#define Q 1\nline5\n");
    size_t line = 1;
    for (char c : out.substr(0, out.find("line5"))) line += c == '\n';
    EXPECT_EQ(line, 5u);
}

TEST(MslPreprocess, ArrayInitializerDefineAndOverride) {
    const char* src = "#ifndef R\n#define R {0, 1, 2}\n#endif\nconstant uint r[] = R;\n";
    EXPECT_NE(pp(src).find("{0, 1, 2}"), std::string::npos);
    EXPECT_NE(pp(src, {{"R", "{2, 1, 0}"}}).find("{2, 1, 0}"), std::string::npos);
}

TEST(MslPreprocess, ErrorHasLineAndColumn) {
    std::string out, err;
    EXPECT_FALSE(preprocess("\n#error stop here\n", {}, out, err));
    EXPECT_EQ(err.rfind("2:", 0), 0u) << err;
    EXPECT_FALSE(preprocess("#if 1\nA\n", {}, out, err));  // unterminated
}

TEST(MslPreprocess, ExpansionIsNotJoinedWithItsNeighbours) {
    const std::string out = pp("#define LOW -1\n#define SUB(a,b) a-b\n#define T float\n#define CAT(a,b) a##b\n"
                               "int a = x-LOW;\nint b = SUB(x,-2);\nCAT(T, 2) c; x <<= 1; CAT(<,<) d;\n");
    EXPECT_NE(out.find("x- -1;"), std::string::npos) << out;
    EXPECT_NE(out.find("x- -2;"), std::string::npos) << out;
    EXPECT_NE(out.find("T2 c; x <<= 1; << d;"), std::string::npos) << out;
}

TEST(MslPreprocess, ConditionsClangAccepts) {
    EXPECT_NE(pp("#if __has_include(<nothing>)\nA\n#else\nB\n#endif\n").find('B'), std::string::npos);
    EXPECT_NE(pp("#if defined(__has_feature) && __has_feature(x)\nA\n#else\nB\n#endif\n").find('B'), std::string::npos);
    EXPECT_NE(pp("#define N 0\n#if N != 0 && 10 / N > 2\nA\n#else\nB\n#endif\n").find('B'), std::string::npos);
    EXPECT_NE(pp("\xEF\xBB\xBF#define Q 7\nQ\n").find('7'), std::string::npos);
}

TEST(MslLexer, BinaryHexFloatAndSeparators) {
    std::vector<Token> t;
    std::string err;
    const std::string text = pp("0b101 0x1.8p-2f 1'000 0x1p4");  // the tokens point into it
    ASSERT_TRUE(tokenize(text, t, err)) << err;
    EXPECT_EQ(t[0].int_value, 5u);
    EXPECT_DOUBLE_EQ(t[1].float_value, 0.375);
    EXPECT_EQ(t[2].int_value, 1000u);
    EXPECT_DOUBLE_EQ(t[3].float_value, 16.0);
}

// ---- lexer / parser ----

TEST(MslLexer, Literals) {
    std::vector<Token> t;
    std::string err;
    const std::string text = "0x80000000 12u 1.5h 2.0f 3e2 a[b[c]]";
    ASSERT_TRUE(tokenize(text, t, err)) << err;
    EXPECT_TRUE(t[0].is_unsigned);
    EXPECT_EQ(t[0].int_value, 0x80000000u);
    EXPECT_TRUE(t[1].is_unsigned);
    EXPECT_EQ(t[2].float_suffix, 'h');
    EXPECT_DOUBLE_EQ(t[4].float_value, 300.0);
}

TEST(MslLexer, BadCharacterReportsPosition) {
    std::vector<Token> t;
    std::string err;
    const std::string text = "int a;\n  @";
    EXPECT_FALSE(tokenize(text, t, err));
    EXPECT_EQ(err.rfind("2:3:", 0), 0u) << err;
}

TEST(MslParser, SyntaxErrorReportsPosition) {
    std::vector<Token> t;
    std::string err;
    const std::string text = "fragment float4 f() { return float4(1; }";
    ASSERT_TRUE(tokenize(text, t, err));
    Program p;
    EXPECT_FALSE(parse_program(std::move(t), p, err));
    EXPECT_EQ(err.rfind("1:", 0), 0u) << err;
}

// ---- compiler ----

static const std::string kVertex = std::string(kPrelude) + R"(
struct VGlobals_Type
{
    float4 hlslcc_mtx4x4unity_ObjectToWorld[4];
    float3 _Pad;
    float4 _MainTex_ST;
};
struct Mtl_VertexIn
{
    float4 POSITION0 [[ attribute(0) ]] ;
    float2 TEXCOORD0 [[ attribute(1) ]] ;
};
struct Mtl_VertexOut
{
    float4 mtl_Position [[ position ]];
    float2 TEXCOORD0 [[ user(TEXCOORD0) ]];
};
vertex Mtl_VertexOut xlatMtlMain(
    constant VGlobals_Type& VGlobals [[ buffer(0) ]],
    Mtl_VertexIn input [[ stage_in ]])
{
    Mtl_VertexOut output;
    float4 u_xlat0;
    u_xlat0 = input.POSITION0.yyyy * VGlobals.hlslcc_mtx4x4unity_ObjectToWorld[1];
    u_xlat0 = fma(VGlobals.hlslcc_mtx4x4unity_ObjectToWorld[0], input.POSITION0.xxxx, u_xlat0);
    output.mtl_Position = u_xlat0 + VGlobals._Pad.xyzz;
    output.TEXCOORD0.xy = fma(input.TEXCOORD0.xy, VGlobals._MainTex_ST.xy, VGlobals._MainTex_ST.zw);
    return output;
}
)";

TEST(MslCompile, VertexMetadata) {
    air::AirModule m;
    ASSERT_EQ(compile_air(kVertex, m), "");
    EXPECT_EQ(m.stage, ShaderStage::Vertex);
    ASSERT_EQ(m.param_meta.size(), 3u);  // buffer + two stage_in members
    EXPECT_EQ(m.param_meta[0].semantic, "air.buffer");
    EXPECT_EQ(m.param_meta[0].location_idx, 0u);
    EXPECT_EQ(m.param_meta[1].semantic, "air.vertex_input");
    EXPECT_EQ(m.param_meta[2].location_idx, 1u);
    ASSERT_EQ(m.output_meta.size(), 2u);
    EXPECT_EQ(m.output_meta[0].semantic, "air.position");
    EXPECT_EQ(m.output_meta[1].semantic, "air.vertex_output");
    EXPECT_EQ(m.output_meta[1].user_name, "locn0");
    EXPECT_EQ(spirv("vertex", kVertex), "");
}

// Civilization VI 1.4.6's generated MSL: array buffer parameters, the attribute between the name and the bound
// (`T name [[buffer(n)]] [N]`), and the usual order (`T name[N] [[buffer(n)]]`). Both are pointers, as in C++.
TEST(MslCompile, ArrayBufferParameters) {
    const std::string src = std::string(kPrelude) + R"(
kernel void cs_main_test(
    const constant float4 CB0_cb0 [[ buffer(0) ]] [2],
    const device float4 cb1[64] [[ buffer(1) ]],
    device float4* out [[ buffer(2) ]],
    uint tid [[ thread_position_in_grid ]])
{
    out[tid] = CB0_cb0[1] + cb1[tid & 63u];
}
)";
    air::AirModule m;
    ASSERT_EQ(compile_air(src, m), "");
    ASSERT_GE(m.param_meta.size(), 3u);
    EXPECT_EQ(m.param_meta[0].semantic, "air.buffer");
    EXPECT_EQ(m.param_meta[1].location_idx, 1u);
    EXPECT_EQ(spirv("cs_main_test", src), "");
}

// Civilization VI 1.4.6 as well: helpers in `namespace aspyr { ... }` called as `aspyr::f(...)`, sincos with its
// cosine written to a local, and texture size queries.
TEST(MslCompile, NamespaceSincosAndTextureSize) {
    const std::string src = std::string(kPrelude) + R"(
namespace aspyr {
using metal::insert_bits;
using metal::extract_bits;
struct Pair { float a; float b; };
uint pack(uint base, uint v) { return insert_bits(base, v, 4u, 8u); }
int field(int v) { return extract_bits(v, 2u, 5u); }
float twice(float x) { return x * 2.0; }
}
kernel void cs_main_ns(
    texture2d<float, access::read> T0 [[ texture(0) ]],
    device float4* out [[ buffer(0) ]],
    uint tid [[ thread_position_in_grid ]])
{
    aspyr::Pair p;
    float cosTemp0;
    p.a = sincos(float(tid), cosTemp0);
    p.b = aspyr::twice(cosTemp0);
    uint2 wh = uint2(T0.get_width(uint(0)), T0.get_height());
    uint packed = aspyr::pack(tid, wh.x) + extract_bits(uint2(tid, 7u), 1u, tid & 31u).y;
    out[tid] = float4(p.a, p.b, float(packed), float(aspyr::field(int(tid)) + int(T0.get_num_mip_levels())));
}
)";
    air::AirModule m;
    ASSERT_EQ(compile_air(src, m), "");
    EXPECT_EQ(spirv("cs_main_ns", src), "");
}

// Civilization VI 1.4.6's text / menu vertex shaders read `device packed_float4 *`.
TEST(MslCompile, PackedVectorPointers) {
    const std::string src = std::string(kPrelude) + R"(
kernel void cs_main_packed(
    device packed_float4* in [[ buffer(0) ]],
    device float4* out [[ buffer(1) ]],
    uint tid [[ thread_position_in_grid ]])
{
    packed_float2 h = packed_float2(1.0, 2.0);
    out[tid] = float4(in[tid]) + float4(h, h);
}
)";
    air::AirModule m;
    ASSERT_EQ(compile_air(src, m), "");
    EXPECT_EQ(spirv("cs_main_packed", src), "");
    // Local pointers as Civilization VI's compute shaders use them: into a threadgroup array and into a buffer.
    const std::string ptrs = std::string(kPrelude) + R"(
kernel void cs_main_ptrs(
    const device float4 cb0 [[ buffer(0) ]] [64],
    device float4* out [[ buffer(1) ]],
    uint tid [[ thread_position_in_threadgroup ]])
{
    threadgroup float g0[320];
    threadgroup packed_float4 *f4p;
    const device packed_float4 *f4dp;
    g0[tid] = float(tid);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    float4 r1;
    for (uint i = 0; i < 4u; ++i) {
        f4p = (threadgroup packed_float4 *)(g0 + (tid * 20) + i); r1.x = float4(f4p[0]).x;
    }
    f4dp = (const device packed_float4 *)(cb0 + (tid & 15u)); r1.yzw = float4(f4dp[1]).yzw;
    out[tid] = r1;
}
)";
    air::AirModule m3;
    ASSERT_EQ(compile_air(ptrs, m3), "");
    EXPECT_EQ(spirv("cs_main_ptrs", ptrs), "");
}

// A packed vector in a struct has its scalar's alignment and no padding: { float, packed_float3, packed_float2, packed_half3,
// packed_uchar4 } lies at 0, 4, 16, 24, 30 and takes 36 bytes; as plain vectors it would be 0, 16, 32, 40, 48.
TEST(MslCompile, PackedVectorsInAStruct) {
    const std::string src = std::string(kPrelude) + R"(
struct Packed { float a; packed_float3 b; packed_float2 c; packed_half3 d; packed_uchar4 e; };
struct Outer { packed_float3 rows[3]; Packed one; packed_float3 last; };
kernel void cs_packed_layout(device Outer* o [[ buffer(0) ]], constant Packed& p [[ buffer(1) ]],
                             device packed_float3* tight [[ buffer(2) ]], uint tid [[ thread_position_in_grid ]])
{
    o[tid].last = p.b * 2.0;
    tight[tid] = float3(p.d) + p.b;
}
)";
    air::AirModule m;
    ASSERT_EQ(compile_air(src, m), "");
    std::vector<air::AirParamMeta> params;
    std::string err;
    MetallibFunction fn;
    make_msl_function(src, MslOptions{}, {"cs_packed_layout", ShaderStage::Compute}, fn);
    ASSERT_TRUE(msl_function_params(fn, params, err)) << err;
    ASSERT_EQ(params.size(), 3u);
    ASSERT_EQ(params[1].struct_members.size(), 5u);
    const uint32_t offsets[] = {0, 4, 16, 24, 30}, sizes[] = {4, 12, 8, 6, 4};
    const char* types[] = {"float", "packed_float3", "packed_float2", "packed_half3", "packed_uchar4"};
    for (size_t i = 0; i < 5; ++i) {
        EXPECT_EQ(params[1].struct_members[i].offset, offsets[i]) << i;
        EXPECT_EQ(params[1].struct_members[i].size, sizes[i]) << i;
        EXPECT_EQ(params[1].struct_members[i].type, types[i]) << i;
        EXPECT_EQ(params[1].struct_members[i].count, 0u) << i;
    }
    EXPECT_EQ(params[1].arg_size, 36u);
    ASSERT_EQ(params[0].struct_members.size(), 3u);
    EXPECT_EQ(params[0].struct_members[0].count, 3u);
    EXPECT_EQ(params[0].struct_members[1].offset, 36u);
    EXPECT_EQ(params[0].struct_members[2].offset, 72u);
    EXPECT_EQ(params[0].arg_size, 84u);
    EXPECT_EQ(params[2].arg_size, 12u);
    EXPECT_EQ(params[2].arg_align, 4u);
    EXPECT_EQ(spirv("cs_packed_layout", src), "");
}

// Everything a plain vector takes: arithmetic, comparisons, swizzles on both sides, single lanes, initializers, helpers by
// value and by reference, pointers to members, choices.
TEST(MslCompile, PackedVectorsAreValues) {
    const std::string src = std::string(kPrelude) + R"(
struct P { packed_float3 pos; packed_float2 uv; packed_int3 id; packed_float3 list[2]; };
constant P kP = { { 1.0, 2.0, 3.0 }, float2(0.5), { 1, 2, 3 }, { { 1.0, 0.0, 0.0 }, { 0.0, 1.0, 0.0 } } };
template<typename T> struct Box { T v; T twice() const { return v + v; } };
static float3 lift(packed_float3 v, float by) { return v + float3(0.0, by, 0.0); }
static void push(thread packed_float3& v) { v.y += 1.0; v += float3(1.0); }
static float sum(constant packed_float3* v, int n) { float s = 0.0; for (int i = 0; i < n; ++i) s += v[i].x + v[i].z; return s; }
static float2 first(constant packed_float2& v) { return v; }
template<typename T> static T same(T v) { return v; }
kernel void cs_packed_values(device P* out [[ buffer(0) ]], constant P& in [[ buffer(1) ]], constant packed_float3* tight [[ buffer(2) ]],
                             device Box<packed_float3>* box [[ buffer(3) ]], uint tid [[ thread_position_in_grid ]])
{
    P p = { in.pos, in.uv };
    P q = in;
    p.pos = lift(in.pos, 2.0);
    p.pos.x = in.pos.z;
    p.pos.zy = in.uv * float2(2.0, 3.0);
    p.pos[2] -= 1.0;
    push(p.pos);
    packed_float3 local = packed_float3(1.0, in.uv);
    push(local);
    local *= 2.0;
    p.list[tid & 1u] = local;
    p.id = int3(in.pos) + in.id;
    p.id.x++;
    q.pos = all(in.pos == p.pos) ? in.pos : p.pos;
    q.pos = tid > 3u ? q.pos : same(in.pos);
    constant packed_float2* uv = &in.uv;
    q.uv = *uv + first(in.uv) + kP.uv + uv[0].yx;
    device packed_float3* to = &out[tid].pos;
    *to = p.pos;
    to->z = 4.0;
    out[tid] = q;
    out[tid].list[1].yz = p.pos.xx;
    out[tid].pos += float3(sum(tight, 4), sum(in.list, 2), kP.list[tid & 1u].y);
    box[tid].v = box[tid].twice() + dot(in.pos, tight[tid]) + length(p.pos);
}
)";
    air::AirModule m;
    ASSERT_EQ(compile_air(src, m), "");
    EXPECT_EQ(spirv("cs_packed_values", src), "");
}

// In threadgroup memory: an array of packed_float3 and pointers into it.
TEST(MslCompile, PackedVectorsInThreadgroupMemory) {
    const std::string src = std::string(kPrelude) + R"(
struct T { float w; packed_float3 v; };
kernel void cs_packed_shared(device packed_float3* out [[ buffer(0) ]], uint tid [[ thread_position_in_threadgroup ]])
{
    threadgroup packed_float3 g[16];
    threadgroup T t[16];
    g[tid & 15u] = float3(float(tid));
    t[tid & 15u].v = g[tid & 15u] + 1.0;
    t[tid & 15u].v.x = 5.0;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    threadgroup packed_float3& r = g[(tid + 1u) & 15u];
    out[tid] = r + t[(tid + 2u) & 15u].v;
}
)";
    air::AirModule m;
    ASSERT_EQ(compile_air(src, m), "");
    EXPECT_EQ(spirv("cs_packed_shared", src), "");
}

// SPIRV-Cross: helpers with a constraint as a defaulted template parameter, resource arrays by reference.
TEST(MslCompile, ConstrainedTemplatesAndArrayReferences) {
    const std::string src = std::string(kPrelude) + R"(
template<typename T, typename E = typename enable_if<is_integral<T>::value>::type>
inline T bits_of(T v) { return v & T(7); }
template<typename T, typename = enable_if_t<(sizeof(T) > 2)>>
inline T grow(T v) { return v + v; }
struct L { float4 color; };
static float4 pick(constant array<L, 4>& lights, uint i) { return lights[i & 3u].color; }
kernel void cs_constrained(device float4* out [[ buffer(0) ]], constant array<L, 4>& lights [[ buffer(1) ]],
                           uint tid [[ thread_position_in_grid ]])
{
    out[tid] = pick(lights, bits_of(tid)) + grow(1.5);
}
)";
    air::AirModule m;
    ASSERT_EQ(compile_air(src, m), "");
    EXPECT_EQ(spirv("cs_constrained", src), "");
}

// Civilization VI 1.4.6's texture-buffer emulation: a struct template holding one texture, with methods.
TEST(MslCompile, TextureWrapperTemplate) {
    const std::string src = std::string(kPrelude) + R"(
namespace aspyr {
template<typename T, access a>
struct TBuffer
{
  typedef texture2d<T,a> TY;
  TY t2d;
  TBuffer(TY t) : t2d(t) {}
  METAL_FUNC vec<T,4> read(uint coord) const {
    const uint w = t2d.get_width();
    return t2d.read(uint2(coord % w, coord / w));
  }
  METAL_FUNC uint get_width() const { return t2d.get_width() * t2d.get_height(); }
};
}
kernel void cs_main_tbuf(
    texture2d<float, access::read> T0_t0 [[ texture(0) ]],
    texture2d<uint, access::read> T1_t1 [[ texture(1) ]],
    device float4* out [[ buffer(0) ]],
    uint tid [[ thread_position_in_grid ]])
{
    aspyr::TBuffer<float, access::read> tbuffer_T0_t0(T0_t0);
    #define T0_t0 tbuffer_T0_t0
    aspyr::TBuffer<uint, access::read> tb1(T1_t1);
    out[tid] = T0_t0.read(tid) + float4(tb1.read(tid + 1u)) + float(T0_t0.get_width());
}
)";
    air::AirModule m;
    ASSERT_EQ(compile_air(src, m), "");
    EXPECT_EQ(spirv("cs_main_tbuf", src), "");
    const std::string wrong = std::string(kPrelude) + R"(
template<typename T, access a>
struct TB { typedef texture2d<T,a> TY; TY t; TB(TY x) : t(x) {} };
kernel void cs_main_wrong(texture2d<float, access::read> t0 [[ texture(0) ]]) { TB<uint, access::read> b(t0); }
)";
    air::AirModule m2;
    EXPECT_NE(compile_air(wrong, m2).find("cannot construct TB"), std::string::npos);
}

TEST(MslCompile, BufferLayoutFloat3TakesSixteenBytes) {
    air::AirModule m;
    ASSERT_EQ(compile_air(kVertex, m), "");
    // The struct of the buffer: float4[4] at 0, float3 at 64, float4 at 80.
    uint32_t sid = ~0u;
    for (uint32_t i = 0; i < m.types.size(); ++i) {
        if (m.types[i].kind == air::AirType::Struct && m.types[i].name == "struct.VGlobals_Type") sid = i;
    }
    ASSERT_NE(sid, ~0u);
    EXPECT_EQ(air::air_struct_field_offset(m, sid, 1), 64u);
    EXPECT_EQ(air::air_struct_field_offset(m, sid, 2), 80u);
    EXPECT_EQ(air::air_type_byte_size(m, sid, 0), 96u);
}

static const std::string kFragment = std::string(kPrelude) + R"(
#ifndef XLT_REMAP_O
    #define XLT_REMAP_O {0, 1, 2, 3, 4, 5, 6, 7}
#endif
constexpr constant uint xlt_remap_o[] = XLT_REMAP_O;
constant float4 ImmCB_0[3] = { float4(1.0, 0.0, 0.0, 0.0), float4(0.0, 1.0, 0.0, 0.0), float4(0.0, 0.0, 1.0, 0.0) };
struct FGlobals_Type
{
    float4 _Color;
    float _Cutoff;
    int _Mode;
};
struct Mtl_FragmentIn
{
    float2 TEXCOORD0 [[ user(TEXCOORD0) ]] ;
    half4 COLOR0 [[ user(COLOR0) ]] ;
};
struct Mtl_FragmentOut
{
    float4 SV_Target0 [[ color(xlt_remap_o[0]) ]];
};
fragment Mtl_FragmentOut xlatMtlMain(
    constant FGlobals_Type& FGlobals [[ buffer(0) ]],
    sampler sampler_MainTex [[ sampler (0) ]],
    texture2d<half, access::sample > _MainTex [[ texture(0) ]] ,
    depth2d<float, access::sample > _Shadow [[ texture(1) ]] ,
    float4 mtl_FragCoord [[ position ]],
    Mtl_FragmentIn input [[ stage_in ]])
{
    constexpr sampler _mtl_xl_shadow_sampler(address::clamp_to_edge, filter::linear, compare_func::greater_equal);
    Mtl_FragmentOut output;
    half4 u_xlat16_0;
    float4 u_xlat1;
    int u_xlati2;
    bool u_xlatb3;
    u_xlat16_0 = _MainTex.sample(sampler_MainTex, input.TEXCOORD0.xy, bias(0.5));
    u_xlat1 = float4(u_xlat16_0) * FGlobals._Color;
    u_xlatb3 = u_xlat1.w < FGlobals._Cutoff;
    if(u_xlatb3){discard_fragment();}
    u_xlat1.x = u_xlat1.x * _Shadow.sample_compare(_mtl_xl_shadow_sampler, input.TEXCOORD0.xy, saturate(0.5), level(0.0));
    u_xlati2 = 0;
    while(true){
        u_xlatb3 = u_xlati2>=FGlobals._Mode;
        if(u_xlatb3){break;}
        u_xlat1.xyz = u_xlat1.xyz + ImmCB_0[u_xlati2].xyz;
        u_xlati2 = u_xlati2 + 0x1;
    }
    switch(int(FGlobals._Mode)){
        case 0x0:
            u_xlat1.x = 0.0;
        case 0x1:
            u_xlat1.y = select(1.0, 2.0, bool(u_xlat1.x > 0.0));
            break;
        default:
            u_xlat1.z = mtl_FragCoord.x;
            break;
    }
    output.SV_Target0 = u_xlat1 + float4(input.COLOR0);
    return output;
}
)";

TEST(MslCompile, FragmentWithControlFlowTexturesAndConstants) {
    air::AirModule m;
    ASSERT_EQ(compile_air(kFragment, m), "");
    EXPECT_EQ(m.stage, ShaderStage::Fragment);
    ASSERT_EQ(m.output_meta.size(), 1u);
    EXPECT_EQ(m.output_meta[0].semantic, "air.render_target");
    EXPECT_EQ(m.output_meta[0].render_target, 0u);
    bool color = false, tex = false;
    for (const auto& p : m.param_meta) {
        color = color || p.user_name == "locn14";
        tex = tex || (p.semantic == "air.texture" && p.location_idx == 1);
    }
    EXPECT_TRUE(color);
    EXPECT_TRUE(tex);
    EXPECT_GT(m.num_bbs, 5u);
    EXPECT_EQ(spirv("fragment", kFragment), "");
}

// What a Direct3D 9 to Metal translator writes: the facing bit inside [[stage_in]], loops that step two variables.
static const std::string kD3d9Pixel = std::string(kPrelude) + R"(
struct PIn {
    float4 pos [[position]];
    bool face [[front_facing]];
    float4 S5_0 [[user(S5_0)]];
};
struct POut { float4 c0 [[color(0)]]; };
fragment POut pmain(PIn pin [[stage_in]], constant float4 *cf [[buffer(0)]], constant int4 *ci [[buffer(1)]]) {
    POut pout;
    float4 r0 = pin.S5_0;
    int aL = 0; bool4 p0 = false; (void)aL; (void)p0;
    { aL = ci[0].y; for (int lp0 = 0; lp0 < ci[0].x; lp0++, aL += ci[0].z) {
        r0 = r0 + cf[aL];
    }}
    pout.c0 = r0 * (pin.face ? 1.0 : -1.0);
    return pout;
}
)";

TEST(MslCompile, FacingInStageInAndCommaOperator) {
    air::AirModule m;
    ASSERT_EQ(compile_air(kD3d9Pixel, m), "");
    bool face = false;
    for (const auto& p : m.param_meta) face = face || p.semantic == "air.front_facing";
    EXPECT_TRUE(face);
    EXPECT_EQ(spirv("d3d9_pixel", kD3d9Pixel), "");
}

// A helper that returns another helper's result: its frame must not be read after the inner call moved the list.
TEST(MslCompile, ConstantsOfTheStandardLibrary) {
    const std::string src = std::string(kPrelude) + R"(
struct V { float4 pos [[position]]; float4 c [[user(c)]]; };
struct O { float4 c [[color(0)]]; };
fragment O f(V v [[stage_in]]) {
    O o;
    float a = v.c.x == 0.0 ? -INFINITY : v.c.x * M_PI_F;
    half h = half(v.c.y) * M_1_PI_H;
    uint u = uint(v.c.z) & UINT_MAX;
    int i = min(int(v.c.w), INT_MAX);
    o.c = float4(min(a, FLT_MAX), float(h), float(u), float(i) * FLT_EPSILON);
    return o;
}
)";
    EXPECT_EQ(spirv("std_constants", src), "");
}

TEST(MslCompile, LessCommonMathFunctions) {
    const std::string src = std::string(kPrelude) + R"(
struct V { float4 pos [[position]]; float4 c [[user(c)]]; };
struct O { float4 c [[color(0)]]; };
fragment O f(V v [[stage_in]]) {
    O o;
    int e; float m = frexp(v.c.x, e);
    int3 e3; half3 m3 = frexp(half3(v.c.xyz), e3);
    float ip; float fp = modf(v.c.y, ip);
    float3 q = ldexp(v.c.xyz, e3) + refract(v.c.xyz, normalize(v.c.yzx), 0.7) + faceforward(v.c.xyz, v.c.zyx, v.c.yxz);
    if (isnan(m) || any(isinf(q)) || !all(isfinite(v.c))) q = float3(copysign(1.0, v.c.w));
    float s = length_squared(v.c.xy) + distance_squared(v.c.xy, v.c.zw) + sinpi(m) + cospi(fp) + asinh(m) + acosh(1.0 + abs(m)) + atanh(m * 0.5);
    s += fdim(m, fp) + max3(m, fp, ip) + min3(m, fp, ip) + median3(m, fp, ip) + float(max3(e, e3.x, 4)) + float(median3(e, e3.x, 4));
    o.c = float4(q + float3(m3), s + float(e));
    return o;
}
)";
    EXPECT_EQ(spirv("less_common_math", src), "");
}

// The precise and fast forms of a function by their full names, as Unity's shaders write them (Risk of Rain 2).
TEST(MslCompile, PreciseAndFastFunctionsByTheirFullNames) {
    const std::string src = std::string(kPrelude) + R"(
struct V { float4 pos [[position]]; float4 c [[user(c)]]; };
struct O { float4 c [[color(0)]]; };
fragment O f(V v [[stage_in]]) {
    O o;
    float4 a = metal::precise::min(v.c, float4(0.5));
    a = precise::max(a, v.c.wzyx);
    a.xy = fast::clamp(a.xy, 0.0, 1.0) + metal::fast::normalize(v.c.zw);
    a.z = precise::clamp(precise::min(a.z, a.w), metal::max(0.1, v.c.x), 1.0) * precise::sqrt(fast::abs(v.c.y));
    o.c = a;
    return o;
}
)";
    EXPECT_EQ(spirv("precise_and_fast", src), "");
}

TEST(MslCompile, HelperWhoseSwitchReturnsOnEveryLabel) {
    const std::string src = std::string(kPrelude) + R"(
static inline float4 cfr(constant float4 *cf, int i) {
  switch (i) {
  case 0: return float4(1.0);
  case 1: return cf[1];
  default: return (i >= 0 && i < 256) ? cf[i] : float4(0.0);
  }
}
static inline float side(float x) { if (x > 0.0) { return 1.0; } else { return -1.0; } }
struct V { float4 pos [[position]]; float4 c [[user(c)]]; };
struct O { float4 c [[color(0)]]; };
fragment O f(V v [[stage_in]], constant float4 *cf [[buffer(0)]]) { O o; o.c = cfr(cf, int(v.c.x)) * side(v.c.y); return o; }
)";
    EXPECT_EQ(spirv("helper_switch", src), "");
}

TEST(MslCompile, HelperReturnsAnotherHelpersResult) {
    const std::string src = std::string(kPrelude) + R"(
static float a1(float x) { return x * 2.0; }
static float a2(float x) { return a1(x) + a1(x + 1.0); }
static float a3(float x) { return a2(a1(x)); }
static float4 a4(float4 x) { return float4(a3(x.x), a3(x.y), a2(x.z), a1(x.w)); }
struct V { float4 pos [[position]]; float4 c [[user(c)]]; };
struct O { float4 c [[color(0)]]; };
fragment O f(V v [[stage_in]]) { O o; o.c = a4(a4(v.c)); return o; }
)";
    for (int k = 0; k < 20; ++k) EXPECT_EQ(spirv("helper_chain", src), "");
}

// A side of ?: that asks the other lanes (simd_sum) is run only where it is chosen: also for a matrix, a pointer, nullptr.
TEST(MslCompile, GuardedChoiceOfMatricesAndPointers) {
    const std::string src = std::string(kPrelude) + R"(
constant uint* moved(constant uint* p) { return p + simd_sum(1u); }
kernel void cs_main_choice(constant uint* in [[ buffer(0) ]], device float* o [[ buffer(1) ]], uint z [[ thread_position_in_grid ]]) {
    float3x3 m = float3x3(float3(1.0), float3(2.0), float3(float(z)));
    m = z == 1u ? float3x3(simd_sum(m[0]), m[1], m[2]) : m;
    half2x2 h = z == 2u ? half2x2(half2(1.0h), half2(half(simd_sum(1.0f)))) : half2x2(1.0h);
    constant uint* a = z == 3u ? moved(in) : in + 2;
    constant uint* b = z == 4u ? nullptr : moved(in);
    o[z] = m[0].x + float(h[1].y) + float(a[0]) + (b ? float(b[0]) : 0.0);
}
)";
    EXPECT_EQ(spirv("cs_choice", src), "");
}

TEST(MslCompile, RemapDefineFromOptions) {
    air::AirModule m;
    MetallibFunction fn;
    std::string err;
    MslOptions o;
    o.defines.push_back({"XLT_REMAP_O", "{3, 1, 2, 0, 4, 5, 6, 7}"});
    ASSERT_TRUE(compile_msl_to_air(kFragment, "", o, m, fn, err)) << err;
    EXPECT_EQ(m.output_meta[0].render_target, 3u);
}

TEST(MslCompile, UnsupportedConstructFailsWithPosition) {
    const std::string src = std::string(kPrelude) +
                            "struct O { float4 c [[ color(0) ]]; };\n"
                            "fragment O f(texture2d<float, access::sideways> t [[ texture(0) ]]) { O o; o.c = 0; return o; }\n";
    air::AirModule m;
    const std::string err = compile_air(src, m);
    ASSERT_FALSE(err.empty());
    EXPECT_EQ(err.rfind("5:", 0), 0u) << err;
}

TEST(MslCompile, UnknownFunctionAndIdentifier) {
    const std::string a = std::string(kPrelude) +
                          "struct O { float4 c [[ color(0) ]]; };\n"
                          "fragment O f() { O o; o.c = float4(frobnicate(1.0)); return o; }\n";
    air::AirModule m;
    EXPECT_NE(compile_air(a, m).find("unknown function 'frobnicate'"), std::string::npos);
    const std::string b = std::string(kPrelude) +
                          "struct O { float4 c [[ color(0) ]]; };\n"
                          "fragment O f() { O o; o.c = nope; return o; }\n";
    EXPECT_NE(compile_air(b, m).find("unknown identifier 'nope'"), std::string::npos);
}

TEST(MslCompile, MissingReturnIsAnError) {
    const std::string src = std::string(kPrelude) +
                            "struct O { float4 c [[ color(0) ]]; };\n"
                            "fragment O f() { O o; o.c = float4(1.0); }\n";
    air::AirModule m;
    EXPECT_NE(compile_air(src, m).find("end of a non-void function"), std::string::npos);
}

TEST(MslCompile, IntegerMathAndBitOps) {
    const std::string src = std::string(kPrelude) + R"(
struct FGlobals_Type { uint4 _Bits; int _Shift; };
struct O { float4 c [[ color(0) ]]; uint u [[ color(1) ]]; };
fragment O f(constant FGlobals_Type& G [[ buffer(0) ]], texture2d<uint, access::read> T [[ texture(0) ]],
             float4 fc [[ position ]]) {
    O o;
    uint4 v = T.read(uint2(fc.xy), 0);
    int i = int(v.x) >> G._Shift;
    uint u = (G._Bits.x & 0xFFu) | (uint(i) << 2) ^ ~G._Bits.y;
    o.u = u % 7u + uint(abs(i)) + max(u, 3u);
    o.c = float4(float(i), as_float(1u), 0.0, 1.0);
    return o;
}
)";
    // as_type / as_float is outside the subset: an explicit error, not a stub.
    air::AirModule m;
    EXPECT_FALSE(compile_air(src, m).empty());
    std::string ok = src;
    ok.replace(ok.find("as_float(1u)"), 12, "float(u)");
    EXPECT_EQ(spirv("intmath", ok), "");
}

TEST(MslCompile, CubeAndArrayTexturesAndGradients) {
    const std::string src = std::string(kPrelude) + R"(
struct I { float3 TEXCOORD1 [[ user(TEXCOORD1) ]]; };
struct O { half4 c [[ color(0) ]]; };
fragment O f(sampler s [[ sampler(0) ]], texturecube<half, access::sample> C [[ texture(0) ]],
             texture2d_array<float, access::sample> A [[ texture(1) ]],
             texture2d<float, access::sample> T [[ texture(2) ]],
             depthcube<float, access::sample> D [[ texture(3) ]],
             I input [[ stage_in ]]) {
    constexpr sampler cs(compare_func::less, filter::linear);
    O o;
    float4 a = A.sample(s, input.TEXCOORD1.xy, round(input.TEXCOORD1.z), level(0.0));
    float4 g = T.sample(s, input.TEXCOORD1.xy, gradient2d(dfdx(input.TEXCOORD1.xy), dfdy(input.TEXCOORD1.xy)));
    float4 h = T.gather(s, input.TEXCOORD1.xy, int2(0), component::y);
    float d = D.sample_compare(cs, input.TEXCOORD1, 0.5);
    o.c = C.sample(s, input.TEXCOORD1) + half4(a + g + h) * half(d);
    return o;
}
)";
    EXPECT_EQ(spirv("textures", src), "");
}

// The texture calls of Civilization VI's generated MSL (HLSL bytecode -> MSL): shadow gathers with an offset, cube map
// arrays (the reflection probes) and the size of a cube map.
TEST(MslCompile, GatherCompareCubeArraysAndCubeSizes) {
    const std::string src = std::string(kPrelude) + R"(
struct I { float4 uv [[ user(TEXCOORD0) ]]; };
struct O { float4 c [[ color(0) ]]; };
fragment O f(depth2d<float, access::sample> D [[ texture(0) ]], depth2d_array<float, access::sample> DA [[ texture(1) ]],
             texturecube<float, access::sample> C [[ texture(2) ]], texturecube_array<float, access::sample> CA [[ texture(3) ]],
             sampler s [[ sampler(0) ]], sampler sc [[ sampler(1) ]], I input [[ stage_in ]]) {
    O o;
    float4 r0 = input.uv, r1, r2;
    r1.xyzw = D.gather_compare(sc, r0.xy, r0.z, int2(-1, 1)) + D.gather_compare(sc, r0.xy, r0.z);
    r1.xyzw += DA.gather_compare(sc, r0.xy, uint(r0.w), r0.z, int2(1, -1));
    r2.xyz = CA.sample(s, r0.xyz, uint(r0.w)).xyz;
    r2.xyz += CA.sample(s, r0.xyz, uint(r0.w), level(r0.x)).xyz + CA.sample(s, r0.xyz, 1u, bias(0.5)).xyz;
    r2.xyz += C.sample(s, r0.xyz, gradientcube(dfdx(r0.xyz), dfdy(r0.xyz))).xyz;
    r2.xyz += CA.sample(s, r0.xyz, 2u, gradientcube(dfdx(r0.xyz), dfdy(r0.xyz))).xyz;
    r2.zw = as_type<float2>(uint4(C.get_width(uint(uint(0x0u))), C.get_height(uint(uint(0x0u))), 0, C.get_num_mip_levels()).xy);
    r2.w += float(CA.get_array_size() + CA.get_width() + CA.get_num_mip_levels());
    r2.w += D.sample(s, r0.xy) + D.read(uint2(r0.xy)) + D.gather(s, r0.xy).x;
    o.c = r1 + r2;
    return o;
}
)";
    std::vector<uint32_t> spv;
    ASSERT_EQ(spirv("gather_compare_cubes", src, &spv), "");
    // Three OpImageDrefGather with the reference; the two with an offset carry it as ConstOffset.
    int gathers = 0, offsets = 0;
    for (size_t i = 5; i < spv.size();) {
        const uint32_t wc = spv[i] >> 16, op = spv[i] & 0xFFFF;
        if (op == 97) {
            ++gathers;
            if (wc > 6 && (spv[i + 6] & 0x8)) ++offsets;
        }
        i += wc ? wc : 1;
    }
    EXPECT_EQ(gathers, 3);
    EXPECT_EQ(offsets, 2);
    EXPECT_NE(spirv("bad", std::string(kPrelude) +
                               "fragment float4 f(texture2d<float> T [[texture(0)]], sampler s [[sampler(0)]]) {\n"
                               "  return T.gather_compare(s, float2(0.5), 0.5); }\n")
                  .find("gather_compare() on this texture type is not supported"),
              std::string::npos);
}
TEST(MslCompile, InstanceIdAndBaseInstanceParameter) {
    const std::string src = std::string(kPrelude) + R"(
struct O { float4 p [[ position ]]; uint id [[ user(SV_InstanceID0) ]] [[ flat ]]; };
vertex O v(uint mtl_InstanceID [[ instance_id ]], uint mtl_BaseInstance [[ base_instance ]]) {
#if !UNITY_SUPPORT_INDIRECT_BUFFERS
    mtl_BaseInstance = 0;
#endif
    mtl_InstanceID = mtl_InstanceID - mtl_BaseInstance;
    O o;
    o.p = float4(0.0);
    o.id = mtl_InstanceID;
    return o;
}
)";
    air::AirModule m;
    ASSERT_EQ(compile_air(src, m), "");
    EXPECT_EQ(m.output_meta[1].user_name, "locn19");
    EXPECT_EQ(spirv("instance", src), "");
}

TEST(MslNames, VaryingLinkNames) {
    EXPECT_EQ(varying_link_name("TEXCOORD0"), "locn0");
    EXPECT_EQ(varying_link_name("TEXCOORD13"), "locn13");
    EXPECT_EQ(varying_link_name("COLOR1"), "locn15");
    EXPECT_EQ(varying_link_name("NORMAL0"), "locn18");
    EXPECT_EQ(varying_link_name("SV_InstanceID0"), "locn19");
    EXPECT_EQ(varying_link_name("TEXCOORD14"), "TEXCOORD14");
    EXPECT_EQ(varying_link_name("foo"), "foo");
}

// ---- constexpr samplers ----

TEST(ConstexprSampler, EncodesLikeAppleAir) {
    // Stray 1.5's interface shaders: clamp_to_edge, linear mag / min, no mip filter, lod [0, 65504].
    ConstexprSampler s;
    s.mag_filter = s.min_filter = 1;
    EXPECT_EQ(encode_constexpr_sampler(s), 0x807bff0000080a49ULL);
}

TEST(ConstexprSampler, RoundTrip) {
    ConstexprSampler s;
    s.s_address = 2;
    s.t_address = 3;
    s.r_address = 4;
    s.mag_filter = 1;
    s.mip_filter = 2;
    s.pixel_coord = true;
    s.max_anisotropy = 8;
    s.lod_min = 0.5f;
    s.lod_max = 4.0f;
    s.compare_func = 4;
    s.border_color = 2;
    ConstexprSampler d;
    std::string why;
    ASSERT_TRUE(decode_constexpr_sampler(encode_constexpr_sampler(s), d, why)) << why;
    EXPECT_EQ(d.s_address, 2u);
    EXPECT_EQ(d.t_address, 3u);
    EXPECT_EQ(d.r_address, 4u);
    EXPECT_EQ(d.mag_filter, 1u);
    EXPECT_EQ(d.min_filter, 0u);
    EXPECT_EQ(d.mip_filter, 2u);
    EXPECT_TRUE(d.pixel_coord);
    EXPECT_EQ(d.max_anisotropy, 8u);
    EXPECT_FLOAT_EQ(d.lod_min, 0.5f);
    EXPECT_FLOAT_EQ(d.lod_max, 4.0f);
    EXPECT_EQ(d.compare_func, 4u);
    EXPECT_EQ(d.border_color, 2u);
    EXPECT_FALSE(decode_constexpr_sampler(0x8000000000000007ULL, d, why));  // address 7
}

static const std::string kSamplerFrag = std::string(kPrelude) + R"(
constexpr sampler smp(address::repeat, t_address::mirrored_repeat, mag_filter::linear, min_filter::nearest,
                      mip_filter::linear, max_anisotropy(4), lod_clamp(1.0f, MAXFLOAT));
fragment half4 f(texture2d<half> tex [[texture(0)]], float4 pos [[position]])
{
    return tex.sample(smp, pos.xy);
}
)";

TEST(ConstexprSampler, MslStateGoesIntoTheGlobal) {
    air::AirModule m;
    ASSERT_EQ(compile_air(kSamplerFrag, m), "");
    ConstexprSampler want;
    want.s_address = 2;
    want.t_address = 3;
    want.r_address = 2;
    want.mag_filter = 1;
    want.mip_filter = 2;
    want.max_anisotropy = 4;
    want.lod_min = 1.0f;
    bool found = false;
    for (const auto& v : m.values) {
        if (v.kind != air::AirValue::Global || v.name.rfind("__air_sampler_state", 0) != 0) continue;
        ASSERT_GT(v.init_id, 0u);
        EXPECT_EQ(m.values[v.init_id - 1].u_val, encode_constexpr_sampler(want)) << v.name;
        found = true;
    }
    EXPECT_TRUE(found);
}

TEST(ConstexprSampler, TranslationReservesASlot) {
    constexpr_sampler_registry_open("");  // in memory
    std::vector<uint32_t> spv;
    ASSERT_EQ(spirv("constexpr_sampler", kSamplerFrag, &spv), "");
    ASSERT_EQ(constexpr_sampler_count(), 1u);
    uint64_t bits = 0;
    uint32_t slot = 0;
    ASSERT_TRUE(constexpr_sampler_at(0, bits, slot));
    EXPECT_EQ(slot, kConstexprSamplerFirstSlot);
    // The handle kSmpGpuIdBase + slot is a 64-bit constant of the module (OpConstant, low word first).
    const uint64_t handle = 0x20000001ULL + slot;
    bool has_handle = false;
    for (size_t i = 5; i + 4 < spv.size();) {
        const uint32_t op = spv[i] & 0xFFFF, n = spv[i] >> 16;
        if (n == 0) break;
        if (op == 43 && n == 5 && spv[i + 3] == static_cast<uint32_t>(handle) && spv[i + 4] == (handle >> 32)) {
            has_handle = true;
        }
        i += n;
    }
    EXPECT_TRUE(has_handle);
    // The same state again: the same slot.
    ASSERT_EQ(spirv("constexpr_sampler_again", kSamplerFrag), "");
    EXPECT_EQ(constexpr_sampler_count(), 1u);
}

TEST(ConstexprSampler, UnknownArgumentIsAnError) {
    air::AirModule m;
    const std::string err = compile_air(std::string(kPrelude) +
                                            "constexpr sampler s(filter::cubic);\n"
                                            "fragment half4 f(texture2d<half> t [[texture(0)]]) "
                                            "{ return t.sample(s, float2(0)); }\n",
                                        m);
    EXPECT_NE(err.find("4:21: constexpr sampler: unknown argument 'filter::cubic'"), std::string::npos) << err;
}

// ---- UnityPlayer built-in shapes (synthetic) ----

TEST(MslCompile, DesignatedInitializersCompoundLiteralsAndColorReturn) {
    const std::string src = std::string(kPrelude) + R"(
struct VIn { float4 pos [[attribute(0)]]; float4 color [[attribute(1)]]; };
struct Raster { float4 pos [[position]]; float4 color; float2 uv; };
vertex Raster v(VIn input [[stage_in]])
{
    Raster r = { input.pos, .uv = input.pos.zw, };
    r.color = input.color;
    return (Raster) { .pos = r.pos, .color = r.color, .uv = r.uv };
}
fragment half4 f(Raster input [[stage_in]], texture2d<half> tex [[texture(0)]])
{
    constexpr sampler s(address::clamp_to_edge, filter::linear);
    return half4(input.color) * tex.sample(s, input.uv);
}
)";
    std::vector<MslEntryPoint> eps;
    std::string err;
    ASSERT_TRUE(list_msl_entry_points(src, MslOptions{}, eps, err)) << err;
    ASSERT_EQ(eps.size(), 2u);
    std::vector<uint32_t> spv;
    MetallibFunction fn;
    for (const auto& e : eps) {
        ASSERT_TRUE(compile_msl_to_spirv(src, e.name, MslOptions{}, spv, fn, err)) << e.name << ": " << err;
        if (const char* dir = std::getenv("MLR_MSL_TEST_OUT")) {
            std::ofstream o(std::string(dir) + "/builtin_shape_" + e.name + ".spv", std::ios::binary);
            o.write(reinterpret_cast<const char*>(spv.data()), static_cast<std::streamsize>(spv.size() * 4));
        }
    }
    air::AirModule m;
    MetallibFunction f2;
    ASSERT_TRUE(compile_msl_to_air(src, "v", MslOptions{}, m, f2, err)) << err;
    ASSERT_EQ(m.output_meta.size(), 3u);
    EXPECT_EQ(m.output_meta[1].semantic, "air.vertex_output");
    EXPECT_EQ(m.output_meta[1].user_name, "color");
    ASSERT_TRUE(compile_msl_to_air(src, "f", MslOptions{}, m, f2, err)) << err;
    ASSERT_EQ(m.output_meta.size(), 1u);
    EXPECT_EQ(m.output_meta[0].semantic, "air.render_target");
    EXPECT_FALSE(compile_msl_to_air(std::string(kPrelude) +
                                        "struct R { float4 p [[position]]; };\n"
                                        "vertex R v() { return (R){ .q = float4(0) }; }\n",
                                    "", MslOptions{}, m, f2, err));
    EXPECT_NE(err.find("has no member 'q'"), std::string::npos) << err;
}

// HLSLcc's bit-field helpers (Unity UI shaders, Saleblazers 0.2.20): `template <int N>` over vec<T, N> next to a
// scalar function of the same name; N is deduced from the lane count and reads as a constant in the body.
TEST(MslCompile, IntegerTemplateParametersVecAndOverloads) {
    const std::string src = std::string(kPrelude) + R"(
struct Globals_Type { uint count; };
struct Vtx_Type { int value[4]; };
template <int N> vec<int, N> bitFieldExtractI(const vec<uint, N> width, const vec<uint, N> offset, const vec<int, N> src)
{
    vec<bool, N> isWidthZero = (width == 0);
    vec<bool, N> needsClamp = ((width + offset) < 32);
    vec<int, N> clampVersion = src << (32-(width+offset));
    clampVersion = clampVersion >> (32 - width);
    vec<int, N> simpleVersion = src >> offset;
    vec<int, N> res = select(simpleVersion, clampVersion, needsClamp);
    return select(res, vec<int, N>(0), isWidthZero) + vec<int, N>(N - N);
};
int bitFieldExtractI(uint width, uint offset, int src)
{
    return (width == 0) ? 0 : ((src << (32 - (width + offset))) >> (32 - width));
};
kernel void computeMain(
    constant Globals_Type& Globals [[ buffer(1) ]],
    device Vtx_Type *outV [[ buffer(0) ]],
    uint3 tid [[ thread_position_in_grid ]])
{
    int4 v = int4(tid.xyzx) * int(Globals.count);
    int4 a = bitFieldExtractI(uint4(8u), uint4(4u), v);
    int2 b = bitFieldExtractI(uint2(3u), uint2(1u), v.xy);
    int c = bitFieldExtractI(5u, 2u, v.x);
    outV[tid.x].value[0] = a.x + b.y + c;
}
)";
    std::vector<uint32_t> spv;
    ASSERT_EQ(spirv("kernel_int_template", src, &spv), "");
    air::AirModule m;
    // A lane count that the arguments do not agree on, and one outside 1..4, stay errors.
    EXPECT_NE(compile_air(std::string(kPrelude) +
                              "template <int N> vec<float, N> f(vec<float, N> a, vec<float, N> b) { return a + b; }\n"
                              "kernel void k(device float* o [[buffer(0)]]) { o[0] = f(float2(1.0), float3(1.0)).x; }\n",
                          m)
                  .find("two different values"),
              std::string::npos);
    EXPECT_NE(compile_air(std::string(kPrelude) +
                              "kernel void k(device float* o [[buffer(0)]]) { vec<float, 5> a = 0.0; o[0] = 0.0; }\n",
                          m)
                  .find("lane count"),
              std::string::npos);
}

// ---- kernels (Unity compute shaders, synthetic) ----

TEST(MslCompile, KernelWithDeviceWritesAsTypeTemplatesAndTextureWrite) {
    const std::string src = std::string(kPrelude) + R"(
struct Globals_Type { uint count; };
struct Vtx_Type { uint value[3]; };
template <typename U> U insertBits(const U width, const U offset, const U a, const U b)
{
    U mask = (((U(1) << width) - 1) << offset) & 0xffffffff;
    return ((a << offset) & mask) | (b & ~mask);
};
float scale2(float x) { if (x < 0.0) { return 0.0; } return x * 2.0; }
kernel void computeMain(
    constant Globals_Type& Globals [[ buffer(1) ]],
    const device Vtx_Type *inV [[ buffer(2) ]],
    device Vtx_Type *outV [[ buffer(0) ]],
    texture2d<float, access::write> outTex [[ texture(0) ]],
    uint3 tid [[ thread_position_in_grid ]],
    uint3 gid [[ threadgroup_position_in_grid ]],
    uint3 lid [[ thread_position_in_threadgroup ]])
{
    if (tid.x >= Globals.count) { return; }
    float3 p = float3(as_type<float>(inV[tid.x].value[0]), as_type<float>(inV[tid.x].value[1]),
                      as_type<float>(inV[tid.x].value[2]));
    p.x = scale2(p.x);
    outV[tid.x].value[0] = as_type<uint>(p.x);
    outV[tid.x].value[1] = insertBits(0x1u, 0x1u, gid.x, lid.x);
    outV[tid.x].value[2] = as_type<uint>(static_cast<float>(lid.y));
    outTex.write(float4(p, 1.0), tid.xy);
}
)";
    std::vector<uint32_t> spv;
    ASSERT_EQ(spirv("kernel_unity_like", src, &spv), "");
    air::AirModule m;
    ASSERT_EQ(compile_air(src, m), "");
    EXPECT_EQ(m.stage, ShaderStage::Compute);
    bool tid = false, write = false;
    for (const auto& pm : m.param_meta) tid |= pm.semantic == "air.thread_position_in_grid";
    for (const auto& v : m.values) write |= v.name.rfind("air.write_texture_2d", 0) == 0;
    EXPECT_TRUE(tid);
    EXPECT_TRUE(write);
    // A kernel must return void; device writes outside kernels, a helper without a final return and a half / 32-bit
    // as_type stay errors.
    EXPECT_NE(compile_air(std::string(kPrelude) + "kernel float k() { return 1.0; }\n", m).find("must return void"),
              std::string::npos);
    // Device memory writes outside kernels are allowed since 0.2.28 (vertex / fragment stores, Unity 6's shaders).
    EXPECT_EQ(compile_air(std::string(kPrelude) +
                              "struct R { float4 p [[position]]; };\n"
                              "vertex R v(device float* b [[buffer(0)]]) { b[0] = 1.0; R r; r.p = float4(0); return r; }\n",
                          m),
              "");
    EXPECT_NE(compile_air(std::string(kPrelude) + "float f(float x) { if (x > 0.0) { return x; } }\n"
                                                  "kernel void k(device float* b [[buffer(0)]]) { b[0] = f(1.0); }\n",
                          m)
                  .find("can end without returning a value"),
              std::string::npos);
    EXPECT_NE(compile_air(std::string(kPrelude) + "kernel void k(device half* b [[buffer(0)]]) { b[0] = as_type<half>(1u); }\n",
                          m)
                  .find("as_type<half> of uint is not supported"),
              std::string::npos);
}

// ---- packed library functions (newLibraryWithSource:) ----

TEST(MslPacked, RoundTripAndKey) {
    MslOptions a, b;
    b.defines = {{"XLT_REMAP_O", "{0, 1, 2, 3, 4, 5, 6, 7}"}};
    MetallibFunction fa, fb;
    make_msl_function(kVertex, a, {"xlatMtlMain", ShaderStage::Vertex}, fa);
    make_msl_function(kVertex, b, {"xlatMtlMain", ShaderStage::Vertex}, fb);
    EXPECT_TRUE(is_msl_function(fa));
    EXPECT_EQ(fa.name, "xlatMtlMain");
    EXPECT_EQ(fa.stage, ShaderStage::Vertex);
    EXPECT_NE(fa.hash, fb.hash);
    std::string src, entry;
    MslOptions back;
    ASSERT_TRUE(unpack_msl_function(fb, src, entry, back));
    EXPECT_EQ(src, kVertex);
    EXPECT_EQ(entry, "xlatMtlMain");
    ASSERT_EQ(back.defines.size(), 1u);
    EXPECT_EQ(back.defines[0].second, "{0, 1, 2, 3, 4, 5, 6, 7}");
    std::vector<uint32_t> spv;
    std::string err;
    ASSERT_TRUE(compile_msl_function_to_spirv(fa, spv, err)) << err;
    EXPECT_EQ(spv[0], 0x07230203u);
    fa.bitcode.pop_back();
    EXPECT_FALSE(compile_msl_function_to_spirv(fa, spv, err));
    MetallibFunction plain;
    plain.bitcode = {0xDE, 0xC0, 0x17, 0x0B, 0, 0, 0, 0};
    EXPECT_FALSE(is_msl_function(plain));
}

// ---- function constants (Unity 6 HLSLcc style: render pass output remap, conditional base vertex) ----

namespace {

template <typename T>
FunctionConstantValue fcv(uint32_t index, uint32_t mtl_type, T value, const std::string& name = "") {
    FunctionConstantValue v;
    v.index = index;
    v.name = name;
    v.type = mtl_type;
    v.bytes.resize(sizeof(T));
    std::memcpy(v.bytes.data(), &value, sizeof(T));
    return v;
}

const std::string kFcVertex = std::string(kPrelude) + R"(
constant uint32_t rp_output_remap_mask [[ function_constant(1) ]];
constant const uint rp_output_remap_0 = (rp_output_remap_mask >> 0) & 0xF;
constant bool has_base_vertex_instance [[ function_constant(4) ]];
struct VGlobals_Type
{
    float4 _BlitScaleBias;
};
struct Mtl_VertexOut
{
    float4 mtl_Position [[ position ]];
    float2 TEXCOORD0 [[ user(TEXCOORD0) ]];
};
vertex Mtl_VertexOut xlatMtlMain(
    constant VGlobals_Type& VGlobals [[ buffer(0) ]],
    uint mtl_VertexID [[ vertex_id ]],
    uint mtl_BaseVertex [[ base_vertex, function_constant(has_base_vertex_instance) ]])
{
    if(has_base_vertex_instance)
        mtl_VertexID = mtl_VertexID - mtl_BaseVertex;
    Mtl_VertexOut output;
    int32_t u_xlati0 = int32_t(mtl_VertexID & 1u);
    uint32_t u_xlatu1 = uint32_t(mtl_VertexID >> 1u);
    output.TEXCOORD0.xy = float2(float(u_xlati0), float(u_xlatu1)) * VGlobals._BlitScaleBias.xy + VGlobals._BlitScaleBias.zw;
    output.mtl_Position = float4(float2(float(u_xlati0), float(u_xlatu1)) * 2.0 - 1.0, 0.0, 1.0);
    return output;
}
)";

const std::string kFcFragment = std::string(kPrelude) + R"(
constant uint32_t rp_output_remap_mask [[ function_constant(1) ]];
constant const uint rp_output_remap_0 = (rp_output_remap_mask >> 0) & 0xF;
constant const uint rp_output_remap_1 = (rp_output_remap_mask >> 4) & 0xF;
constant float fc_scale [[ function_constant(2) ]];
constant int2 fc_offset [[ function_constant(3) ]];
struct Mtl_FragmentIn
{
    float2 TEXCOORD0 [[ user(TEXCOORD0) ]] ;
};
struct Mtl_FragmentOut
{
    half4 SV_Target0 [[ color(rp_output_remap_0) ]];
    half4 SV_Target1 [[ color(rp_output_remap_1) ]];
};
fragment Mtl_FragmentOut xlatMtlMain(
    texture2d<half, access::sample > _BlitTexture [[ texture(0) ]] ,
    sampler sampler_BlitTexture [[ sampler (0) ]] ,
    Mtl_FragmentIn input [[ stage_in ]])
{
    Mtl_FragmentOut output;
    float s = is_function_constant_defined(fc_scale) ? fc_scale : 1.0;
    output.SV_Target0 = _BlitTexture.sample(sampler_BlitTexture, input.TEXCOORD0.xy) * half(s);
    output.SV_Target1 = half4(float4(float2(fc_offset), 0.0, 1.0));
    return output;
}
)";

}  // namespace

TEST(MslFunctionConstants, ConditionalParameterExistsOnlyWhenTheConstantIsTrue) {
    MetallibFunction fn;
    std::string err;
    air::AirModule plain, with_bv, without_bv;
    // No values: every constant undefined, has_base_vertex_instance false, no base_vertex parameter.
    ASSERT_TRUE(compile_msl_to_air(kFcVertex, "", MslOptions{}, plain, fn, err)) << err;
    ASSERT_EQ(plain.param_meta.size(), 2u);
    EXPECT_EQ(plain.param_meta[1].semantic, "air.vertex_id");
    MslOptions on;
    on.constants = {fcv<uint8_t>(4, 53 /* MTLDataTypeBool */, 1)};
    ASSERT_TRUE(compile_msl_to_air(kFcVertex, "", on, with_bv, fn, err)) << err;
    ASSERT_EQ(with_bv.param_meta.size(), 3u);
    EXPECT_EQ(with_bv.param_meta[2].semantic, "air.base_vertex");
    MslOptions off;
    off.constants = {fcv<uint8_t>(0, 53, 1, ""), fcv<uint8_t>(UINT32_MAX, 53, 0, "has_base_vertex_instance")};
    ASSERT_TRUE(compile_msl_to_air(kFcVertex, "", off, without_bv, fn, err)) << err;  // set by name, false
    EXPECT_EQ(without_bv.param_meta.size(), 2u);
    EXPECT_EQ(spirv("fc_vertex_plain", kFcVertex), "");
    EXPECT_EQ(spirv("fc_vertex_base_vertex", kFcVertex, nullptr, on), "");
}

TEST(MslFunctionConstants, OutputRemapFollowsTheMask) {
    MetallibFunction fn;
    std::string err;
    for (uint32_t mask : {0x10u, 0x01u}) {
        MslOptions o;
        struct I2 {
            int32_t x, y;
        };
        o.constants = {fcv<uint32_t>(1, 33 /* MTLDataTypeUInt */, mask), fcv<float>(2, 3 /* Float */, 0.5f),
                       fcv<I2>(3, 30 /* Int2 */, I2{-3, 7})};
        air::AirModule m;
        ASSERT_TRUE(compile_msl_to_air(kFcFragment, "", o, m, fn, err)) << err;
        ASSERT_EQ(m.output_meta.size(), 2u);
        EXPECT_EQ(m.output_meta[0].render_target, mask & 0xF);
        EXPECT_EQ(m.output_meta[1].render_target, (mask >> 4) & 0xF);
        EXPECT_EQ(spirv("fc_fragment_" + std::to_string(mask), kFcFragment, nullptr, o), "");
    }
}

// A clear shader as UnityPlayer builds it: each color output exists only when its bit of the mask constant is set.
TEST(MslFunctionConstants, ConditionalOutputExistsOnlyWhenTheConstantIsTrue) {
    const std::string src = std::string(kPrelude) + R"(
constant uint mask [[function_constant(120)]];
constant const bool on0 = mask & 1;
constant const bool on1 = mask & 2;
constant const bool on2 = mask & 4;
struct Out
{
    float4 c0 [[color(0), function_constant(on0)]];
    float4 c1 [[color(1), function_constant(on1)]];
    float4 c2 [[color(2), function_constant(on2)]];
};
fragment Out clear_fs(float4 p [[position]])
{
    Out o;
    if (on0) o.c0 = p;
    if (on1) o.c1 = p;
    if (on2) o.c2 = p;
    return o;
}
)";
    MetallibFunction fn;
    std::string err;
    MslOptions some;
    some.constants = {fcv<uint32_t>(120, 33 /* MTLDataTypeUInt */, 5u)};
    air::AirModule m;
    ASSERT_TRUE(compile_msl_to_air(src, "", some, m, fn, err)) << err;
    ASSERT_EQ(m.output_meta.size(), 2u);
    EXPECT_EQ(m.output_meta[0].render_target, 0u);
    EXPECT_EQ(m.output_meta[1].render_target, 2u);
    EXPECT_EQ(m.output_meta[1].field_idx, 2u);
    EXPECT_EQ(spirv("fc_outputs_0_2", src, nullptr, some), "");
    // No value (how a library is checked when it is made) and mask 0: no color output at all.
    air::AirModule none;
    ASSERT_TRUE(compile_msl_to_air(src, "", MslOptions{}, none, fn, err)) << err;
    for (const auto& om : none.output_meta) EXPECT_NE(om.semantic, "air.render_target");
    EXPECT_EQ(spirv("fc_outputs_none", src), "");
}

TEST(MslFunctionConstants, IsDefinedNeedsAFunctionConstant) {
    const std::string src = std::string(kPrelude) + R"(
constant float k = 1.0;
fragment float4 f() { return is_function_constant_defined(k) ? float4(1.0) : float4(0.0); }
)";
    air::AirModule m;
    EXPECT_NE(compile_air(src, m).find("takes the name of a function constant"), std::string::npos);
    const std::string bad = std::string(kPrelude) + "constant float g [[ function_constant(0) ]] = 1.0;\n"
                                                    "fragment float4 f() { return float4(g); }\n";
    EXPECT_NE(compile_air(bad, m).find("no initializer"), std::string::npos);
}

TEST(MslFunctionConstants, FixedWidthTypedefs) {
    const std::string src = std::string(kPrelude) + R"(
constant uint32_t kMask = 0xF0u;
constant int32_t kBias = -2;
fragment float4 f(float4 p [[ position ]]) {
    uint32_t x = uint32_t(p.x) & kMask;
    int32_t y = int32_t(x) + kBias;
    return float4(float(y));
}
)";
    EXPECT_EQ(spirv("typedefs", src), "");
    const std::string wide = std::string(kPrelude) + "fragment float4 f(float4 p [[ position ]]) {\n"
                                                      "    uint64_t z = uint64_t(p.x) << 33; return float4(float(z)); }\n";
    EXPECT_EQ(spirv("typedefs_wide", wide), "");
}

TEST(MslFunctionConstants, SpecialisedPackedFunction) {
    MetallibFunction base, spec_a, spec_b, spec_none;
    make_msl_function(kFcVertex, MslOptions{}, {"xlatMtlMain", ShaderStage::Vertex}, base);
    make_specialized_function(base, {fcv<uint8_t>(4, 53, 1)}, spec_a);
    make_specialized_function(base, {fcv<uint8_t>(4, 53, 0)}, spec_b);
    make_specialized_function(base, {}, spec_none);
    EXPECT_FALSE(is_msl_function(spec_a));  // wrapped
    EXPECT_NE(spec_a.hash, base.hash);
    EXPECT_NE(spec_a.hash, spec_b.hash);
    EXPECT_NE(spec_none.hash, base.hash);
    EXPECT_EQ(spec_a.name, base.name);
    EXPECT_EQ(spec_a.stage, base.stage);
    std::vector<FunctionConstantValue> vals;
    MetallibFunction inner;
    ASSERT_TRUE(split_specialized_function(spec_a, &vals, &inner));
    ASSERT_EQ(vals.size(), 1u);
    EXPECT_EQ(vals[0].index, 4u);
    EXPECT_EQ(vals[0].type, 53u);
    EXPECT_EQ(inner.bitcode, base.bitcode);
    EXPECT_FALSE(split_specialized_function(base, &vals, &inner));
    std::vector<uint32_t> spv_a, spv_b;
    std::string err;
    ASSERT_TRUE(compile_msl_function_to_spirv(spec_a, spv_a, err)) << err;
    ASSERT_TRUE(compile_msl_function_to_spirv(spec_b, spv_b, err)) << err;
    EXPECT_NE(spv_a, spv_b);  // the base_vertex input exists only in spec_a
    bool is_f = false;
    double f = 0;
    int64_t i = 0;
    const FunctionConstantValue neg = fcv<int16_t>(0, 37 /* Short */, -5);
    ASSERT_TRUE(function_constant_component(neg, 0, is_f, f, i));
    EXPECT_FALSE(is_f);
    EXPECT_EQ(i, -5);
    const FunctionConstantValue h = fcv<uint16_t>(0, 16 /* Half */, 0x3C00);
    ASSERT_TRUE(function_constant_component(h, 0, is_f, f, i));
    EXPECT_TRUE(is_f);
    EXPECT_DOUBLE_EQ(f, 1.0);
    EXPECT_EQ(function_constant_bytes(5 /* Float3 */), 12u);
    EXPECT_EQ(function_constant_bytes(60 /* struct */), 0u);
}

// ---- Unity 6 shapes (synthetic, written for the tests): framebuffer fetch, 16-bit ints, atomics, MS arrays, VRR ----

namespace {
const std::string kFetchFragment = std::string(kPrelude) + R"(
constant uint32_t rp_input_remap_mask [[ function_constant(0) ]];
constant const uint rp_input_remap_0 = (rp_input_remap_mask >> 0) & 0xF;
constant const uint rp_input_remap_1 = (rp_input_remap_mask >> 4) & 0xF;
constant bool has_framebuffer_fetch [[ function_constant(2) ]];
constant bool has_no_framebuffer_fetch = !has_framebuffer_fetch;
struct Mtl_FragmentOut { half4 SV_Target0 [[ color(0) ]]; };
fragment Mtl_FragmentOut xlatMtlMain(
    float4 hlslcc_FragCoord [[ position ]],
    half4 inColor [[ color(rp_input_remap_0), function_constant(has_framebuffer_fetch) ]],
    uint4 inIds [[ color(rp_input_remap_1), function_constant(has_framebuffer_fetch) ]],
    texture2d<half, access::read> fallback [[ texture(0), function_constant(has_no_framebuffer_fetch) ]])
{
    Mtl_FragmentOut output;
    half4 c = has_framebuffer_fetch ? inColor : fallback.read(uint2(hlslcc_FragCoord.xy));
    if (has_framebuffer_fetch && inIds.x == 3u) c = c * half(0.5);
    output.SV_Target0 = c;
    return output;
}
)";
}  // namespace

TEST(MslUnity6, FramebufferFetchIsAnInputAttachment) {
    MetallibFunction fn;
    std::string err;
    MslOptions on;
    on.constants = {fcv<uint32_t>(0, 33, 0x10u), fcv<uint8_t>(2, 53, 1)};
    air::AirModule m;
    ASSERT_TRUE(compile_msl_to_air(kFetchFragment, "", on, m, fn, err)) << err;
    int targets = 0;
    for (const auto& p : m.param_meta) {
        if (p.semantic == "air.render_target") {
            EXPECT_EQ(p.location_idx, targets == 0 ? 0u : 1u);  // the input remap mask 0x10: color0 -> 0, color1 -> 1
            ++targets;
        }
    }
    EXPECT_EQ(targets, 2);
    std::vector<uint32_t> words;
    ASSERT_EQ(spirv("unity_fetch_on", kFetchFragment, &words, on), "");
    EXPECT_EQ(spirv_fetch_attachment_mask(words), 0x3u);
    MslOptions off;
    off.constants = {fcv<uint32_t>(0, 33, 0x10u), fcv<uint8_t>(2, 53, 0)};
    ASSERT_EQ(spirv("unity_fetch_off", kFetchFragment, &words, off), "");
    EXPECT_EQ(spirv_fetch_attachment_mask(words), 0u);  // the texture read instead, no input attachment
}

// HLSLcc's Interlocked* on a structured buffer. The buffer is a struct of uint words and the call takes the word's
// address under a pointer cast: `reinterpret_cast<device atomic_uint *>(&buf[i].value[k >> 2u])`, atomic_int for an
// int. Saleblazers 0.3.63 (log 163115): "'reinterpret_cast<...>' is not supported", and Unity could not make the two
// compute libraries of an instancing package (bounds and visibility kernels).
TEST(MslUnity6, InterlockedOnStructuredBufferWords) {
    const std::string src = std::string(kPrelude) + R"(
struct Bounds_Type
{
    uint value[2];
};
struct Count_Type
{
    uint value[1];
};
struct Scratch_Type
{
    uint value[3];
};
kernel void k(
    device Bounds_Type *bounds [[ buffer(0) ]],
    device Count_Type *counts [[ buffer(1) ]],
    device uint *out [[ buffer(2) ]],
    uint3 tid [[ thread_position_in_grid ]],
    uint3 lid [[ thread_position_in_threadgroup ]])
{
    uint2 at;
    int3 slot;
    int4 wide;
    threadgroup Scratch_Type scratch[64];
    scratch[lid.x].value[(0x0 >> 2) + 1] = tid.x;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if((lid.x)==uint(0)){
        at.x = tid.y;
        at.y = 0x4u;
        atomic_fetch_min_explicit(reinterpret_cast<device atomic_uint *>(&bounds[at.x].value[at.y >> 2u]), tid.x, memory_order::memory_order_relaxed);
        atomic_fetch_max_explicit(reinterpret_cast<device atomic_uint *>(&bounds[at.x].value[(0x0 >> 2)]), scratch[0x0].value[(0x0 >> 2) + 1], memory_order::memory_order_relaxed);
    }
    slot.x = int(tid.z);
    slot.y = 0x0;
    slot.z = atomic_fetch_add_explicit(reinterpret_cast<device atomic_int *>(&counts[slot.x].value[slot.y >> 2]), 0x1, memory_order::memory_order_relaxed);
    wide = int4(atomic_fetch_add_explicit((device atomic_int *)(&counts[slot.x].value[0]), 2, memory_order_relaxed));
    out[tid.x] = uint(slot.z + wide.x);
}
)";
    std::vector<uint32_t> words;
    ASSERT_EQ(spirv("unity_interlocked_words", src, &words), "");
    int adds = 0, umins = 0, umaxs = 0;
    for (size_t i = 5; i < words.size();) {
        const uint32_t op = words[i] & 0xFFFFu, len = words[i] >> 16;
        ASSERT_NE(len, 0u);
        adds += op == 234;   // OpAtomicIAdd
        umins += op == 237;  // OpAtomicUMin
        umaxs += op == 239;  // OpAtomicUMax
        i += len;
    }
    EXPECT_EQ(adds, 2);
    EXPECT_EQ(umins, 1);
    EXPECT_EQ(umaxs, 1);

    // What stays an error: the address of a function-local variable, a cast that is no pointer cast, an atomic on a
    // word that is not an integer.
    const std::string head = std::string(kPrelude) + "struct F_Type { float value[1]; };\n"
                             "kernel void k(device uint *b [[ buffer(0) ]], device F_Type *f [[ buffer(1) ]]) {\n";
    air::AirModule m;
    EXPECT_NE(compile_air(head + "uint x = 1u; atomic_fetch_add_explicit(reinterpret_cast<device atomic_uint *>(&x), 1u, "
                                 "memory_order_relaxed); b[0] = x; }\n", m).find("another address space"),
              std::string::npos);
    EXPECT_NE(compile_air(head + "uint x = 1u; atomic_fetch_add_explicit(&x, 1u, memory_order_relaxed); b[0] = x; }\n", m)
                  .find("device, constant or threadgroup memory"),
              std::string::npos);
    EXPECT_NE(compile_air(head + "b[0] = uint(reinterpret_cast<float>(b[1])); }\n", m).find("pointer types only"),
              std::string::npos);
    // The bits of a float in device memory under another name are the program's business.
    EXPECT_EQ(spirv("atomic_on_float_word",
                    head + "atomic_fetch_add_explicit(reinterpret_cast<device atomic_uint *>(&f[0].value[0]), 1u, "
                           "memory_order_relaxed); }\n"),
              "");
}

TEST(MslUnity6, ShortsPopcountAtomicsAndFragmentWrites) {
    const std::string src = std::string(kPrelude) + R"(
kernel void k(device atomic_uint* counter [[ buffer(0) ]], device uint* out [[ buffer(1) ]],
              texture2d_ms_array<float, access::read> ms [[ texture(0) ]],
              ushort2 tid [[ thread_position_in_grid ]], ushort2 gid [[ threadgroup_position_in_grid ]])
{
    ushort3 a = ushort3(tid, gid.x);
    short s = short(a.x) - short(a.y);
    uint bits = popcount(uint(a.z) | 0xF0u);
    uint prev = atomic_fetch_add_explicit(counter, bits, memory_order::memory_order_relaxed);
    atomic_fetch_max_explicit(counter, uint(int(s) & 0xFF), memory_order_relaxed);
    float4 v = ms.read(uint2(tid), 1u, 0u);
    out[tid.x] = prev + uint(v.x) + atomic_load_explicit(counter, memory_order_relaxed);
}
fragment float4 f(float4 p [[ position ]], device uint* hist [[ buffer(0) ]],
                  texture2d<float, access::write> o [[ texture(1) ]])
{
    hist[uint(p.x)] = 1u;
    o.write(float4(1.0), uint2(p.xy));
    return float4(0.0);
}
)";
    std::vector<MslEntryPoint> eps;
    std::string err;
    ASSERT_TRUE(list_msl_entry_points(src, MslOptions{}, eps, err)) << err;
    ASSERT_EQ(eps.size(), 2u);
    for (const auto& ep : eps) {
        MetallibFunction fn;
        std::vector<uint32_t> spv;
        ASSERT_TRUE(compile_msl_to_spirv(src, ep.name, MslOptions{}, spv, fn, err)) << ep.name << ": " << err;
        if (const char* dir = std::getenv("MLR_MSL_TEST_OUT")) {
            std::ofstream f(std::string(dir) + "/unity_misc_" + ep.name + ".spv", std::ios::binary);
            f.write(reinterpret_cast<const char*>(spv.data()), static_cast<std::streamsize>(spv.size() * 4));
        }
    }
}

// SPIRV-Cross's form of a size query of a multisampled texture (nxnative, Elden Ring).
TEST(MslTextures, SizesOfMultisampledTextures) {
    const std::string src = std::string(kPrelude) + R"(
struct Set { texture2d_ms<float> a [[ id(0) ]]; texture2d_ms_array<float> b [[ id(1) ]]; };
kernel void k(constant Set& s [[ buffer(0) ]], device int* out [[ buffer(1) ]], texture2d_ms<uint> c [[ texture(0) ]])
{
    out[0] = int2(s.a.get_width(), s.a.get_height()).x;
    out[1] = int3(s.b.get_width(), s.b.get_height(), s.b.get_array_size()).z;
    out[2] = int(s.a.get_num_samples() + c.get_height());
    out[3] = int(s.a.read(uint2(1u, 2u), 0u).x);
}
)";
    EXPECT_EQ(spirv("ms_sizes", src), "");
    air::AirModule m;
    const std::string head = std::string(kPrelude) + "kernel void k(device uint* b [[ buffer(0) ]], texture2d_ms<float> t [[ texture(0) ]]) { ";
    EXPECT_NE(compile_air(head + "b[0] = t.get_width(1u); }\n", m).find("takes no arguments"), std::string::npos);
    EXPECT_NE(compile_air(head + "b[0] = t.get_array_size(); }\n", m).find("not supported"), std::string::npos);
}

TEST(MslUnity6, VrrDecoderIsTheIdentity) {
    const std::string src = std::string(kPrelude) + R"(
constant bool has_vrr_api [[ function_constant(3) ]];
struct Mtl_VrrData { constant rasterization_rate_map_decoder* vrrData; };
fragment float4 f(float4 p [[ position ]], constant Mtl_VrrData& mtl_VrrBuffer [[ buffer(27), function_constant(has_vrr_api) ]])
{
    float2 q = p.xy;
    if (has_vrr_api) {
        rasterization_rate_map_decoder mtl_VrrMap(*(constant rasterization_rate_map_data*)(&mtl_VrrBuffer.vrrData));
        q = mtl_VrrMap.map_physical_to_screen_coordinates(p.xy, 0);
    }
    return float4(q, 0.0, 1.0);
}
)";
    MslOptions on;
    on.constants = {fcv<uint8_t>(3, 53, 1)};
    EXPECT_EQ(spirv("unity_vrr_on", src, nullptr, on), "");
    MslOptions off;
    off.constants = {fcv<uint8_t>(3, 53, 0)};
    EXPECT_EQ(spirv("unity_vrr_off", src, nullptr, off), "");
}

// Pipeline reflection of a function made from source: what a compiled library's metadata would list.
TEST(MslReflection, ParametersOfASourceFunction) {
    const std::string src = std::string(kPrelude) + R"(
constant bool has_extra [[function_constant(0)]];
struct Light { float3 position; float radius; };
struct Globals {
    float4x4 view;
    float3 eye;
    float time;
    Light lights[3];
    uint2 size;
    half4 tint;
};
struct Varyings { float4 position [[position]]; float2 uv; };
fragment float4 shade(Varyings in [[stage_in]],
                      constant Globals& globals [[buffer(2)]],
                      const device float4* table [[buffer(5)]],
                      device uint* counters [[buffer(6)]],
                      constant float4& unread [[buffer(7)]],
                      constant float4& extra [[buffer(8), function_constant(has_extra)]],
                      texture2d<float, access::sample> albedo [[texture(3)]],
                      texture2d<half, access::write> target [[texture(4)]],
                      depth2d<float> shadow [[texture(5)]],
                      sampler smp [[sampler(1)]]) {
    counters[0] = globals.size.x;
    target.write(half4(globals.tint), uint2(0, 0));
    float4 c = albedo.sample(smp, in.uv) * table[1] + shadow.sample(smp, in.uv);
    if (has_extra) { c += extra; }
    return c + float4(globals.eye * globals.time, globals.lights[1].radius) + globals.view[0];
}
)";
    MetallibFunction fn, with_extra;
    make_msl_function(src, MslOptions{}, {"shade", ShaderStage::Fragment}, fn);
    make_specialized_function(fn, {{0, "", 53 /* MTLDataTypeBool */, {1}}}, with_extra);
    std::vector<air::AirParamMeta> ps, more;
    std::string err;
    ASSERT_TRUE(msl_function_params(fn, ps, err)) << err;
    ASSERT_TRUE(msl_function_params(with_extra, more, err)) << err;
    EXPECT_EQ(more.size(), ps.size() + 1);
    std::map<std::string, air::AirParamMeta> by;
    for (const auto& p : ps) by[p.arg_name] = p;
    EXPECT_EQ(by.size(), 8u);
    EXPECT_EQ(by.count("extra"), 0u);
    const auto is = [&](const char* name, const char* semantic, uint32_t index, const char* access, const char* type) {
        const air::AirParamMeta& p = by[name];
        EXPECT_EQ(p.semantic, semantic) << name;
        EXPECT_EQ(p.location_idx, index) << name;
        EXPECT_EQ(p.access, access) << name;
        EXPECT_EQ(p.type_name, type) << name;
        EXPECT_EQ(p.unused, std::string(name) == "unread") << name;
    };
    is("globals", "air.buffer", 2, "air.read", "Globals");
    is("table", "air.buffer", 5, "air.read", "float4");
    is("counters", "air.buffer", 6, "air.read_write", "uint");
    is("unread", "air.buffer", 7, "air.read", "float4");
    is("albedo", "air.texture", 3, "air.read", "texture2d<float, sample>");
    is("target", "air.texture", 4, "air.write", "texture2d<half, write>");
    is("shadow", "air.texture", 5, "air.read", "depth2d<float, sample>");
    is("smp", "air.sampler", 1, "", "sampler");
    EXPECT_EQ(by["table"].arg_size, 16u);
    EXPECT_EQ(by["counters"].arg_align, 4u);

    const air::AirParamMeta& g = by["globals"];
    EXPECT_EQ(g.arg_align, 16u);
    ASSERT_EQ(g.struct_members.size(), 6u);
    struct Want { const char* name; uint32_t offset, size, count; const char* type; };
    const Want want[] = {{"view", 0, 64, 0, "float4x4"}, {"eye", 64, 16, 0, "float3"}, {"time", 80, 4, 0, "float"},
                         {"lights", 96, 32, 3, "Light"}, {"size", 192, 8, 0, "uint2"}, {"tint", 200, 8, 0, "half4"}};
    for (size_t i = 0; i < 6; ++i) {
        const auto& m = g.struct_members[i];
        EXPECT_EQ(m.name, want[i].name);
        EXPECT_EQ(m.offset, want[i].offset) << m.name;
        EXPECT_EQ(m.size, want[i].size) << m.name;
        EXPECT_EQ(m.count, want[i].count) << m.name;
        EXPECT_EQ(m.type, want[i].type) << m.name;
    }
    EXPECT_EQ(g.arg_size, 208u);
    ASSERT_EQ(g.struct_members[3].members.size(), 2u);
    EXPECT_EQ(g.struct_members[3].members[1].name, "radius");
    EXPECT_EQ(g.struct_members[3].members[1].offset, 16u);

    MetallibFunction broken;
    make_msl_function("fragment float4 shade(", MslOptions{}, {"shade", ShaderStage::Fragment}, broken);
    EXPECT_FALSE(msl_function_params(broken, ps, err));
    EXPECT_FALSE(err.empty());
}

TEST(MslReflection, ArgumentBufferOfASourceFunction) {
    const std::string src = std::string(kPrelude) + R"(
struct Material {
    texture2d<float> maps [[id(0)]][2];
    sampler smp [[id(2)]];
    device float4* rows [[id(3)]];
    float scale [[id(4)]];
};
kernel void k(constant Material& m [[buffer(1)]], device float4* out [[buffer(0)]], uint i [[thread_position_in_grid]]) {
    out[i] = m.maps[1].sample(m.smp, float2(0.5), level(0)) * m.rows[i] * m.scale;
}
)";
    MetallibFunction fn;
    make_msl_function(src, MslOptions{}, {"k", ShaderStage::Compute}, fn);
    std::vector<air::AirParamMeta> ps;
    std::string err;
    ASSERT_TRUE(msl_function_params(fn, ps, err)) << err;
    ASSERT_EQ(ps.size(), 2u);
    EXPECT_EQ(ps[0].semantic, "air.indirect_buffer");
    EXPECT_EQ(ps[1].semantic, "air.buffer");
    ASSERT_EQ(ps[0].struct_members.size(), 4u);
    struct Want { const char *name, *kind, *type; uint32_t id, count; };
    const Want want[] = {{"maps", "air.texture", "texture2d<float, sample>", 0, 2}, {"smp", "air.sampler", "sampler", 2, 0},
                         {"rows", "air.buffer", "float4*", 3, 0}, {"scale", "air.indirect_constant", "float", 4, 0}};
    for (size_t i = 0; i < 4; ++i) {
        const auto& m = ps[0].struct_members[i];
        EXPECT_EQ(m.name, want[i].name);
        EXPECT_EQ(m.kind, want[i].kind) << m.name;
        EXPECT_EQ(m.type, want[i].type) << m.name;
        EXPECT_EQ(m.id, want[i].id) << m.name;
        EXPECT_EQ(m.count, want[i].count) << m.name;
    }
}

TEST(MslEntryPoints, ListsAll) {
    std::vector<MslEntryPoint> eps;
    std::string err;
    ASSERT_TRUE(list_msl_entry_points(kVertex + "\nfragment void f2() { }\n", MslOptions{}, eps, err)) << err;
    ASSERT_EQ(eps.size(), 2u);
    EXPECT_EQ(eps[0].name, "xlatMtlMain");
    EXPECT_EQ(eps[1].stage, ShaderStage::Fragment);
}

// ---- tessellation (HLSLcc's hull kernel + post-tessellation vertex function) ----

namespace {

const char* kTessCommon = R"(
struct Params_Type { float4 scale; };
struct VIn { float4 pos [[ attribute(0) ]]; float2 uv [[ attribute(1) ]]; };
struct VOut { float4 P [[ user(P0) ]]; float3 N [[ user(N0) ]]; uint inst [[ user(I0) ]]; };
struct CP { float4 P [[ user(P0) ]]; float3 N [[ user(N0) ]]; uint inst [[ user(I0) ]]; };
struct CPIn { float4 P [[ attribute(2) ]]; float3 N [[ attribute(3) ]]; uint inst [[ attribute(4) ]]; };
struct PatchInfo { uint numPatches; ushort numControlPointsPerPatch; };
struct HullIn { VOut cp[3]; };
)";

}  // namespace

TEST(MslTessellation, HullKernelWithThreadgroupPatchesAndFactorBuffer) {
    const std::string src = std::string(kPrelude) + kTessCommon + R"(
static VOut vertexFunction(constant Params_Type& Params [[ buffer(0) ]], const constant float4* Offsets [[ buffer(1) ]],
                           texture2d<float, access::sample > Height [[ texture(0) ]], uint inst, VIn input)
{
    constexpr sampler s(filter::linear, address::clamp_to_edge);
    VOut o;
    o.P = input.pos * Params.scale + Offsets[inst];
    o.P.y += Height.sample(s, input.uv, level(0.0)).x;
    o.N = float3(0.0, 1.0, 0.0);
    o.inst = inst;
    return o;
}
kernel void patchKernel(
    constant Params_Type& Params [[ buffer(0) ]],
    const constant float4* Offsets [[ buffer(1) ]],
    texture2d<float, access::sample > Height [[ texture(0) ]],
    VIn vertexInput [[ stage_in ]],
    uint2 tID [[ thread_position_in_grid ]],
    ushort2 groupID [[ threadgroup_position_in_grid ]],
    device CP *controlPoints [[ buffer(5) ]],
    device MTLTriangleTessellationFactorsHalf *tessFactors [[ buffer(6) ]],
    constant PatchInfo &patchInfo [[ buffer(7) ]])
{
    CP output;
    const uint numPatchesInThreadGroup = 10;
    const uint patchID = (tID.x / patchInfo.numControlPointsPerPatch);
    const bool patchValid = (patchID < patchInfo.numPatches);
    const uint inst = groupID.y;
    const uint controlPointID = (tID.x % patchInfo.numControlPointsPerPatch);
    threadgroup HullIn inputGroup[numPatchesInThreadGroup];
    threadgroup HullIn &input = inputGroup[patchID % numPatchesInThreadGroup];
    MTLTriangleTessellationFactorsHalf tessFactor;
    if (patchValid) {
        input.cp[controlPointID] = vertexFunction(Params, Offsets, Height, inst, vertexInput);
        output.P = input.cp[controlPointID].P;
        output.N = input.cp[controlPointID].N;
        output.inst = input.cp[controlPointID].inst;
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (!patchValid) {
        return;
    }
    float4 f = min(float4(input.cp[0].P.x, input.cp[1].P.x, input.cp[2].P.x, 1.0), float4(64.0));
    tessFactor.edgeTessellationFactor[0] = f.x;
    tessFactor.edgeTessellationFactor[1] = f.y;
    tessFactor.edgeTessellationFactor[2] = f.z;
    tessFactor.insideTessellationFactor = f.w;
    controlPoints[tID.x] = output;
    tessFactors[inst * patchInfo.numPatches + patchID] = tessFactor;
}
)";
    std::vector<uint32_t> spv;
    ASSERT_EQ(spirv("tess_hull_kernel", src, &spv), "");
    air::AirModule m;
    ASSERT_EQ(compile_air(src, m), "");
    EXPECT_EQ(m.stage, ShaderStage::Compute);
    // [[stage_in]] of a kernel: one air.stage_in parameter per attribute.
    std::vector<uint32_t> stage_in;
    for (const auto& pm : m.param_meta) {
        if (pm.semantic == "air.stage_in") stage_in.push_back(pm.location_idx);
    }
    EXPECT_EQ(stage_in, (std::vector<uint32_t>{0, 1}));
    // The threadgroup array is an addrspace(3) global; the barrier is air.wg.barrier(mem_threadgroup = 2, 1).
    bool tg = false, barrier = false;
    for (const auto& v : m.values) {
        tg |= v.kind == air::AirValue::Global && v.addrspace == 3 && v.name == "inputGroup";
        barrier |= v.name == "air.wg.barrier";
    }
    EXPECT_TRUE(tg);
    EXPECT_TRUE(barrier);
    // The factor record is 8 bytes: half[3] + half.
    bool rec = false;
    for (size_t t = 0; t < m.types.size(); ++t) {
        if (m.types[t].name == "struct.MTLTriangleTessellationFactorsHalf") {
            rec = true;
            EXPECT_EQ(air::air_type_byte_size(m, static_cast<uint32_t>(t)), 8u);
        }
    }
    EXPECT_TRUE(rec);

    // A barrier outside a kernel, threadgroup memory outside a kernel and an unknown mem_flags stay errors.
    EXPECT_NE(compile_air(std::string(kPrelude) + "kernel void k() { threadgroup_barrier(mem_flags::mem_bogus); }\n", m)
                  .find("mem_flags"),
              std::string::npos);
    EXPECT_NE(compile_air(std::string(kPrelude) +
                              "fragment float4 f() { threadgroup float x[4]; return float4(0.0); }\n", m)
                  .find("threadgroup variable outside a kernel"),
              std::string::npos);
}

// [[patch(triangle, 0)]] and [[patch(quad)]]: the number of control points is not given.
TEST(MslTessellation, PatchWithoutCount) {
    const auto source = [](const char* patch, const char* tc) {
        return std::string(kPrelude) + "struct CP { float4 p [[attribute(0)]]; float4 c [[attribute(1)]]; };\n"
               "struct In { patch_control_point<CP> gl_in; };\n"
               "struct Out { float4 c [[user(locn0)]]; float4 p [[position]]; };\n"
               "[[ " + patch + " ]] vertex Out main0(In patchIn [[stage_in]], " + tc + " t [[position_in_patch]]) {\n"
               "    Out o;\n    uint n = patchIn.gl_in.size();\n    int last = int(n) - 1;\n"
               "    o.c = patchIn.gl_in[last].c;\n    o.p = mix(patchIn.gl_in[0].p, patchIn.gl_in[last].p, t.x);\n    return o;\n}\n";
    };
    air::AirModule m;
    for (const auto& [name, patch, tc, type, cps] :
         {std::tuple{"patch_zero", "patch(triangle, 0)", "float3", 1u, 32u}, std::tuple{"patch_none", "patch(quad)", "float2", 2u, 32u},
          std::tuple{"patch_four", "patch(quad, 4)", "float2", 2u, 4u}}) {
        EXPECT_EQ(spirv(name, source(patch, tc)), "") << name;
        ASSERT_EQ(compile_air(source(patch, tc), m), "") << name;
        EXPECT_EQ(m.patch_type, type) << name;
        EXPECT_EQ(m.patch_cps, cps) << name;
    }
    EXPECT_NE(compile_air(source("patch(triangle, 33)", "float3"), m).find("out of range"), std::string::npos);
    EXPECT_NE(compile_air(source("patch(triangle, -1)", "float3"), m).find("out of range"), std::string::npos);
}

TEST(MslTessellation, PostTessellationVertexFunction) {
    const std::string src = std::string(kPrelude) + kTessCommon + R"(
constant bool has_base_vertex_instance [[ function_constant(4) ]];
struct VInPostTess { patch_control_point<CPIn> cp; };
struct VOutPostTess { float4 pos [[ position, invariant ]]; float3 N [[ user(N0) ]]; uint inst [[ user(I0) ]]; };
[[patch(triangle, 3)]] vertex VOutPostTess xlatMtlMain(
    constant Params_Type& Params [[ buffer(0) ]],
    uint mtl_InstanceID [[ instance_id ]],
    uint mtl_BaseInstance [[ base_instance, function_constant(has_base_vertex_instance) ]],
    float3 tc [[ position_in_patch ]],
    uint patchID [[ patch_id ]],
    const device MTLTriangleTessellationFactorsHalf *tessFactors [[ buffer(6) ]],
    VInPostTess input [[ stage_in ]])
{
    VOutPostTess o;
    MTLTriangleTessellationFactorsHalf tessFactor;
    tessFactor = tessFactors[patchID];
    float3 p = tc.x * input.cp[0].P.xyz + tc.y * input.cp[1].P.xyz + tc.z * input.cp[2].P.xyz;
    o.pos = float4(p * Params.scale.xyz, float(tessFactor.insideTessellationFactor));
    o.N = input.cp[0].N;
    o.inst = input.cp[0].inst;
    return o;
}
)";
    std::vector<uint32_t> spv;
    ASSERT_EQ(spirv("tess_post_vertex", src, &spv), "");
    air::AirModule m;
    ASSERT_EQ(compile_air(src, m), "");
    EXPECT_EQ(m.stage, ShaderStage::Vertex);
    EXPECT_EQ(m.patch_type, 1u);
    EXPECT_EQ(m.patch_cps, 3u);
    ASSERT_EQ(m.patch_cp_inputs.size(), 3u);
    EXPECT_EQ(m.patch_cp_inputs[0].location, 2u);
    EXPECT_EQ(m.patch_cp_inputs[1].type_name, "float3");
    EXPECT_EQ(m.patch_cp_inputs[2].location, 4u);
    bool cp = false, pip = false, pid = false, iid = false;
    for (const auto& pm : m.param_meta) {
        cp |= pm.semantic == "air.patch_control_point_input";
        pip |= pm.semantic == "air.position_in_patch";
        pid |= pm.semantic == "air.patch_id";
        iid |= pm.semantic == "air.instance_id";
    }
    EXPECT_TRUE(cp && pip && pid);
    EXPECT_FALSE(iid);  // declared but unused: left out (TessellationEvaluation has no instance index)
    bool cpfn = false;
    for (const auto& v : m.values) cpfn |= v.name == "xlatMtlMain.MTL_CONTROL_POINT_FN";
    EXPECT_TRUE(cpfn);
    // The module is a TessellationEvaluation shader (OpEntryPoint execution model 2).
    bool tes = false;
    for (size_t i = 5; i < spv.size();) {
        const uint32_t wc = spv[i] >> 16, op = spv[i] & 0xFFFF;
        if (op == 15 && wc > 1) tes = spv[i + 1] == 2;
        i += wc ? wc : 1;
    }
    EXPECT_TRUE(tes);

    // Reading the instance index there is not supported, and position_in_patch outside one is an error.
    std::string bad = src;
    bad.replace(bad.find("o.inst = input.cp[0].inst;"), 26, "o.inst = mtl_InstanceID;  ");
    EXPECT_NE(compile_air(bad, m).find("post-tessellation vertex function is not supported"), std::string::npos);
    EXPECT_NE(compile_air(std::string(kPrelude) +
                              "struct R { float4 p [[position]]; };\n"
                              "vertex R v(float3 tc [[position_in_patch]]) { R r; r.p = float4(tc, 1.0); return r; }\n",
                          m)
                  .find("outside a post-tessellation vertex function"),
              std::string::npos);
}

// The argument records of indirect draws and dispatches are types the standard library gives. A kernel that copies
// the index range an indexed indirect draw names (what an engine runs in front of a tessellated indirect draw), declared
// ahead of its definition: until 2026-12-21 the record's name was an unknown type and the library was not made.
TEST(MslTessellation, IndirectArgumentRecords) {
    const std::string copy = R"(#include <metal_stdlib>
#include <metal_compute>
#include <metal_stdlib>
using namespace metal;

// Runs once for every index of the draw.
kernel void copy_indices(const device uint* source [[ buffer(0) ]], device uint* dest [[ buffer(1) ]], constant uint2& perGroup [[ buffer(2) ]], constant MTLDrawIndexedPrimitivesIndirectArguments& args [[ buffer(3) ]], uint2 threadgroup_position_in_grid [[ threadgroup_position_in_grid ]], uint2 thread_position_in_threadgroup [[ thread_position_in_threadgroup ]]);
kernel void copy_indices(const device uint* source [[ buffer(0) ]], device uint* dest [[ buffer(1) ]], constant uint2& perGroup [[ buffer(2) ]], constant MTLDrawIndexedPrimitivesIndirectArguments& args [[ buffer(3) ]], uint2 threadgroup_position_in_grid [[ threadgroup_position_in_grid ]], uint2 thread_position_in_threadgroup [[ thread_position_in_threadgroup ]])
{
    const uint i = thread_position_in_threadgroup.x + threadgroup_position_in_grid.x * perGroup.x;
    if (i < args.indexCount * max(args.instanceCount, 1u)) {
        const uint index = source[args.indexStart + (i % args.indexCount)];
        dest[i] = uint(int(index) + args.baseVertex) + args.baseInstance * perGroup.y;
    }
}
)";
    ASSERT_EQ(spirv("indirect_args_copy_indices", copy), "");
    air::AirModule m;
    ASSERT_EQ(compile_air(copy, m), "");
    EXPECT_EQ(m.stage, ShaderStage::Compute);

    // Every record, with the size Metal's own struct has (what the GPU reads from the indirect buffer).
    const std::string fill = std::string(kPrelude) + R"(
kernel void fill_args(device MTLDrawPrimitivesIndirectArguments* draws [[ buffer(0) ]],
                      device MTLDrawIndexedPrimitivesIndirectArguments* indexed [[ buffer(1) ]],
                      device MTLDrawPatchIndirectArguments* patches [[ buffer(2) ]],
                      device MTLDispatchThreadgroupsIndirectArguments* groups [[ buffer(3) ]],
                      device MTLStageInRegionIndirectArguments* regions [[ buffer(4) ]],
                      uint3 tid [[ thread_position_in_grid ]])
{
    MTLDrawPrimitivesIndirectArguments d;
    d.vertexCount = 3;
    d.instanceCount = tid.y;
    d.vertexStart = 0;
    d.baseInstance = tid.z;
    draws[tid.x] = d;
    indexed[tid.x].indexCount = 6;
    indexed[tid.x].instanceCount = 1;
    indexed[tid.x].indexStart = tid.y;
    indexed[tid.x].baseVertex = -int(tid.z);
    indexed[tid.x].baseInstance = 0;
    patches[tid.x].patchCount = draws[tid.x].vertexCount / 3;
    patches[tid.x].instanceCount = 1;
    patches[tid.x].patchStart = 0;
    patches[tid.x].baseInstance = 0;
    groups[tid.x].threadgroupsPerGrid[0] = 4;
    groups[tid.x].threadgroupsPerGrid[1] = 1;
    groups[tid.x].threadgroupsPerGrid[2] = 1;
    regions[tid.x].stageInOrigin[0] = 0;
    regions[tid.x].stageInOrigin[1] = 0;
    regions[tid.x].stageInOrigin[2] = 0;
    regions[tid.x].stageInSize[0] = tid.y;
    regions[tid.x].stageInSize[1] = 1;
    regions[tid.x].stageInSize[2] = 1;
}
)";
    ASSERT_EQ(spirv("indirect_args_fill", fill), "");
    ASSERT_EQ(compile_air(fill, m), "");
    std::map<std::string, uint64_t> sizes;
    for (size_t t = 0; t < m.types.size(); ++t) {
        if (m.types[t].name.rfind("struct.MTL", 0) == 0) {
            sizes[m.types[t].name.substr(7)] = air::air_type_byte_size(m, static_cast<uint32_t>(t));
        }
    }
    EXPECT_EQ(sizes["MTLDrawPrimitivesIndirectArguments"], 16u);
    EXPECT_EQ(sizes["MTLDrawIndexedPrimitivesIndirectArguments"], 20u);
    EXPECT_EQ(sizes["MTLDrawPatchIndirectArguments"], 16u);
    EXPECT_EQ(sizes["MTLDispatchThreadgroupsIndirectArguments"], 12u);
    EXPECT_EQ(sizes["MTLStageInRegionIndirectArguments"], 24u);

    // A source that defines one of them itself keeps its own definition; any other struct defined twice is an error.
    const std::string own = std::string(kPrelude) + R"(
struct MTLDispatchThreadgroupsIndirectArguments { uint threadgroupsPerGrid[3]; uint pad; };
kernel void k(device MTLDispatchThreadgroupsIndirectArguments* groups [[ buffer(0) ]], uint3 tid [[ thread_position_in_grid ]])
{
    groups[tid.x].pad = groups[tid.x].threadgroupsPerGrid[2];
}
)";
    ASSERT_EQ(spirv("indirect_args_own_definition", own), "");
    ASSERT_EQ(compile_air(own, m), "");
    for (size_t t = 0; t < m.types.size(); ++t) {
        if (m.types[t].name == "struct.MTLDispatchThreadgroupsIndirectArguments") {
            EXPECT_EQ(air::air_type_byte_size(m, static_cast<uint32_t>(t)), 16u);
        }
    }
    EXPECT_NE(compile_air(std::string(kPrelude) + "struct S { uint a; };\nstruct S { uint a; };\n"
                                                  "kernel void k(device S* s [[ buffer(0) ]]) { s[0].a = 1; }\n",
                          m),
              "");
}
// ---- lowering of what the Metal shader converter's bitcode holds (a module from MSL, changed where the source
// compiler cannot say it) ----

namespace {

// Lowers `mod` and writes the module for spirv-val, as spirv() does; the error, empty on success.
std::string lower_and_write(const std::string& name, const MetallibFunction& fn, const air::AirModule& mod,
                            std::vector<uint32_t>& spv) {
    std::string err;
    if (!lower_air_module_to_spirv(fn, mod, spv, err)) return err.empty() ? "?" : err;
    if (const char* dir = std::getenv("MLR_MSL_TEST_OUT")) {
        std::ofstream o(std::string(dir) + "/" + name + ".spv", std::ios::binary);
        o.write(reinterpret_cast<const char*>(spv.data()), static_cast<std::streamsize>(spv.size() * 4));
    }
    return "";
}

}  // namespace

// `select i1 %c, ptr %addr, ptr inttoptr (i64 1024)`: the record has no type of its own and the bitcode reader gives
// it the true value's, which for a pointer is its element type (i32). With a constant as the other operand the result
// was OpSelect %uint over two 64-bit values: invalid SPIR-V that crashed Turnip's compiler (MemcpyCS of a UE5 game,
// 2026-12-15). The result now takes the operands' type. The source compiler has no 64-bit integers: the same mismatch
// is made here with 32-bit operands and a record type of another kind (the compare's i1, or a float).
TEST(MslLowering, SelectTypeOfAConstantOperand) {
    const std::string src = std::string(kPrelude) + R"(
kernel void k(device uint* out [[buffer(0)]], constant uint* in [[buffer(1)]], uint id [[thread_position_in_grid]]) {
    uint a = in[0] + in[1];
    out[id] = id < 4u ? a : 1024u;
}
)";
    air::AirModule mod;
    MetallibFunction fn;
    std::string err;
    ASSERT_TRUE(compile_msl_to_air(src, "", MslOptions{}, mod, fn, err)) << err;
    uint32_t other = UINT32_MAX;
    for (uint32_t t = 0; t < mod.types.size() && other == UINT32_MAX; ++t) {
        const auto& at = mod.types[t];
        if ((at.kind == air::AirType::Int && at.bits != 32) || at.kind == air::AirType::Bool || at.kind == air::AirType::Float) {
            other = t;
        }
    }
    ASSERT_NE(other, UINT32_MAX);
    int selects = 0;
    for (auto& inst : mod.insts) {
        if (inst.rec_code != 29) continue;
        ++selects;
        // The case of the bug: the false value is a constant, which the SPIR-V builder has no result type for.
        ASSERT_EQ(mod.values[inst.args[1]].kind, air::AirValue::Const);
        inst.explicit_type = other;
    }
    ASSERT_EQ(selects, 1);
    std::vector<uint32_t> spv;
    ASSERT_EQ(lower_and_write("select_const_operand", fn, mod, spv), "");
    // The OpSelect over the constant 1024 has the constant's type (the 32-bit integer) as its result, not the record's.
    uint32_t c1024 = 0, c_type = 0, sel_type = 0;
    for (size_t i = 5; i < spv.size();) {
        const uint32_t wc = spv[i] >> 16, op = spv[i] & 0xFFFF;
        if (op == 43 /* OpConstant */ && wc == 4 && spv[i + 3] == 1024u) {
            c_type = spv[i + 1];
            c1024 = spv[i + 2];
        }
        if (op == 169 /* OpSelect */ && wc == 6 && c1024 != 0 && (spv[i + 4] == c1024 || spv[i + 5] == c1024)) sel_type = spv[i + 1];
        i += wc ? wc : 1;
    }
    ASSERT_NE(c1024, 0u);
    EXPECT_EQ(sel_type, c_type);
}

// air.get_width_texture_buffer_1d (Metal shader converter's buffer kernels ask it before every access): the element
// count of the slot's texture-buffer table entry, a 32-bit load at entry + 8 through push constant 4. The source
// compiler has no texture_buffer, so a texture2d's get_width call is renamed to it.
TEST(MslLowering, TextureBufferWidth) {
    const std::string src = std::string(kPrelude) + R"(
kernel void k(texture2d<float> t [[texture(0)]], device uint* out [[buffer(0)]], uint id [[thread_position_in_grid]]) {
    out[id] = t.get_width(0) + id;
}
)";
    air::AirModule mod;
    MetallibFunction fn;
    std::string err;
    ASSERT_TRUE(compile_msl_to_air(src, "", MslOptions{}, mod, fn, err)) << err;
    int calls = 0;
    for (auto& inst : mod.insts) {
        if (inst.callee_val_idx >= mod.values.size()) continue;
        std::string& callee = mod.values[inst.callee_val_idx].name;
        if (callee.rfind("air.get_width_texture_2d", 0) != 0) continue;
        callee = "air.get_width_texture_buffer_1d";
        inst.args.resize(1);  // (texture): no lod
        ++calls;
    }
    ASSERT_EQ(calls, 1);
    std::vector<uint32_t> spv;
    ASSERT_EQ(lower_and_write("texture_buffer_width", fn, mod, spv), "");
    // No image query is left, and the count is loaded from buffer memory.
    bool image_query = false, phys_load = false;
    std::vector<uint32_t> phys_ptr_types;
    for (size_t i = 5; i < spv.size();) {
        const uint32_t wc = spv[i] >> 16, op = spv[i] & 0xFFFF;
        image_query |= op == 103 /* OpImageQuerySizeLod */ || op == 104 /* OpImageQuerySize */;
        if (op == 32 /* OpTypePointer */ && wc == 4 && spv[i + 2] == 5349 /* PhysicalStorageBuffer */) phys_ptr_types.push_back(spv[i + 1]);
        i += wc ? wc : 1;
    }
    std::vector<uint32_t> phys_ptrs;
    for (size_t i = 5; i < spv.size();) {
        const uint32_t wc = spv[i] >> 16, op = spv[i] & 0xFFFF;
        const auto is_phys = [&](uint32_t t) { return std::find(phys_ptr_types.begin(), phys_ptr_types.end(), t) != phys_ptr_types.end(); };
        if ((op == 120 /* OpConvertUToPtr */ || op == 65 /* OpAccessChain */) && wc >= 4 && is_phys(spv[i + 1])) phys_ptrs.push_back(spv[i + 2]);
        if (op == 61 /* OpLoad */ && wc >= 4 && std::find(phys_ptrs.begin(), phys_ptrs.end(), spv[i + 3]) != phys_ptrs.end()) phys_load = true;
        i += wc ? wc : 1;
    }
    EXPECT_FALSE(image_query);
    EXPECT_TRUE(phys_load);
}

namespace {
// Opcode counts of a SPIR-V module.
std::map<uint32_t, int> spv_ops(const std::vector<uint32_t>& spv) {
    std::map<uint32_t, int> n;
    for (size_t i = 5; i < spv.size();) {
        const uint32_t wc = spv[i] >> 16;
        ++n[spv[i] & 0xFFFF];
        i += wc ? wc : 1;
    }
    return n;
}
}  // namespace

// air.atomic.global.load.i32 (ptr, order, scope, volatile) and air.atomic.global.store.i32 (ptr, value, order, scope,
// volatile), as Apple's compiler emits atomic_load_explicit / atomic_store_explicit: UE5's Nanite culling kernels
// (NodeAndClusterCull) were stubs up to 0.4.6, "Unsupported call air.atomic.global.load.i32". The source compiler
// writes a load as an OR of 0 and a store as an exchange, so those calls are renamed here.
TEST(MslLowering, AtomicLoadAndStore) {
    const std::string src = std::string(kPrelude) + R"(
kernel void k(device atomic_uint* a [[buffer(0)]], device atomic_uint* b [[buffer(1)]], device uint* out [[buffer(2)]],
              uint id [[thread_position_in_grid]]) {
    uint v = atomic_load_explicit(a, memory_order_relaxed);
    atomic_store_explicit(b, v + id, memory_order_relaxed);
    out[id] = v;
}
)";
    air::AirModule mod;
    MetallibFunction fn;
    std::string err;
    ASSERT_TRUE(compile_msl_to_air(src, "", MslOptions{}, mod, fn, err)) << err;
    int loads = 0, stores = 0;
    for (auto& inst : mod.insts) {
        if (inst.callee_val_idx >= mod.values.size()) continue;
        std::string& callee = mod.values[inst.callee_val_idx].name;
        if (callee == "air.atomic.global.or.u.i32") {
            callee = "air.atomic.global.load.i32";
            inst.args.erase(inst.args.begin() + 1);  // no value
            ++loads;
        } else if (callee == "air.atomic.global.xchg.u.i32") {
            callee = "air.atomic.global.store.i32";
            ++stores;
        }
    }
    ASSERT_EQ(loads, 1);
    ASSERT_EQ(stores, 1);
    std::vector<uint32_t> spv;
    ASSERT_EQ(lower_and_write("atomic_load_store", fn, mod, spv), "");
    auto n = spv_ops(spv);
    EXPECT_EQ(n[227 /* OpAtomicLoad */], 1);
    EXPECT_EQ(n[228 /* OpAtomicStore */], 1);
    EXPECT_EQ(n[241 /* OpAtomicOr */] + n[229 /* OpAtomicExchange */], 0);
}

// The same on threadgroup memory, by threads of a grid that need not fill its threadgroups: the store of a thread outside
// the grid is left out (guarded store), the load stays an atomic load of the workgroup variable.
TEST(MslLowering, AtomicLoadAndStoreThreadgroup) {
    const std::string src = std::string(kPrelude) + R"(
kernel void k(device uint* out [[buffer(0)]], uint id [[thread_position_in_grid]], uint lid [[thread_index_in_threadgroup]]) {
    threadgroup atomic_uint s[4];
    atomic_store_explicit(&s[lid & 3u], id, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    out[id] = atomic_load_explicit(&s[(lid + 1u) & 3u], memory_order_relaxed);
}
)";
    air::AirModule mod;
    MetallibFunction fn;
    std::string err;
    ASSERT_TRUE(compile_msl_to_air(src, "", MslOptions{}, mod, fn, err)) << err;
    int renamed = 0;
    for (auto& inst : mod.insts) {
        if (inst.callee_val_idx >= mod.values.size()) continue;
        std::string& callee = mod.values[inst.callee_val_idx].name;
        if (callee == "air.atomic.local.or.u.i32") {
            callee = "air.atomic.local.load.i32";
            inst.args.erase(inst.args.begin() + 1);
            ++renamed;
        } else if (callee == "air.atomic.local.xchg.u.i32") {
            callee = "air.atomic.local.store.i32";
            ++renamed;
        }
    }
    ASSERT_EQ(renamed, 2);
    std::vector<uint32_t> spv;
    ASSERT_EQ(lower_and_write("atomic_load_store_wg", fn, mod, spv), "");
    auto n = spv_ops(spv);
    EXPECT_EQ(n[227 /* OpAtomicLoad */], 1);
    EXPECT_EQ(n[241 /* OpAtomicOr */] + n[229 /* OpAtomicExchange */], 0);
}

// air.atomic_fetch_or_explicit_texture_3d.u.v4i32 (tex, uint3 coord, uint4 value, order, scope): an atomic on the R32ui
// alias of binding 5 (UE5's virtual shadow map CompositeObjectsIntoPagesCS, a stub up to 0.4.6). The source compiler has
// no texture atomics: a 3D write (tex, coord, color, lod, access) is renamed to it.
TEST(MslLowering, TextureAtomic3D) {
    const std::string src = std::string(kPrelude) + R"(
kernel void k(texture3d<uint, access::write> t [[texture(0)]], uint3 id [[thread_position_in_grid]]) {
    t.write(uint4(id.x | 1u), id);
}
)";
    air::AirModule mod;
    MetallibFunction fn;
    std::string err;
    ASSERT_TRUE(compile_msl_to_air(src, "", MslOptions{}, mod, fn, err)) << err;
    int calls = 0;
    for (auto& inst : mod.insts) {
        if (inst.callee_val_idx >= mod.values.size()) continue;
        std::string& callee = mod.values[inst.callee_val_idx].name;
        if (callee.rfind("air.write_texture_3d", 0) != 0) continue;
        callee = "air.atomic_fetch_or_explicit_texture_3d.u.v4i32";
        ++calls;
    }
    ASSERT_EQ(calls, 1);
    std::vector<uint32_t> spv;
    ASSERT_EQ(lower_and_write("texture_atomic_3d", fn, mod, spv), "");
    auto n = spv_ops(spv);
    EXPECT_EQ(n[241 /* OpAtomicOr */], 1);
    EXPECT_EQ(n[60 /* OpImageTexelPointer */], 1);
    EXPECT_EQ(n[99 /* OpImageWrite */], 0);
    // The image type of the texel pointer: 3D, not arrayed, R32ui.
    bool r32ui_3d = false;
    for (size_t i = 5; i < spv.size();) {
        const uint32_t wc = spv[i] >> 16, op = spv[i] & 0xFFFF;
        if (op == 25 /* OpTypeImage */ && wc >= 9 && spv[i + 3] == 2 /* 3D */ && spv[i + 5] == 0 && spv[i + 8] == 33) r32ui_3d = true;
        i += wc ? wc : 1;
    }
    EXPECT_TRUE(r32ui_3d);
}

// 64-bit texture atomics (UE5 Nanite's visibility buffer): air.atomic_max_explicit_texture_2d_array.u.v4i64 on an R64ui
// image of binding kR64Binding. The test compiler has no ulong textures: a write's name and value are replaced.
TEST(MslLowering, TextureAtomic64) {
    const std::string src = std::string(kPrelude) + R"(
kernel void k(texture2d_array<uint, access::write> t [[texture(0)]], uint2 id [[thread_position_in_grid]]) {
    t.write(uint4(id.x), id, 1u);
}
)";
    air::AirModule mod;
    MetallibFunction fn;
    std::string err;
    ASSERT_TRUE(compile_msl_to_air(src, "", MslOptions{}, mod, fn, err)) << err;
    air::AirType ti64;
    ti64.kind = air::AirType::Int;
    ti64.bits = 64;
    mod.types.push_back(ti64);
    air::AirValue cv;
    cv.kind = air::AirValue::Const;
    cv.type_id = static_cast<uint32_t>(mod.types.size() - 1);
    cv.u_val = 0x0000000500000007ull;
    cv.i_val = static_cast<int64_t>(cv.u_val);
    mod.values.push_back(cv);
    const uint32_t value_id = static_cast<uint32_t>(mod.values.size() - 1);
    int calls = 0;
    for (auto& inst : mod.insts) {
        if (inst.callee_val_idx >= mod.values.size()) continue;
        std::string& callee = mod.values[inst.callee_val_idx].name;
        if (callee.rfind("air.write_texture_2d_array", 0) != 0) continue;
        callee = "air.atomic_max_explicit_texture_2d_array.u.v4i64";
        ASSERT_GE(inst.args.size(), 4u);
        inst.args[3] = value_id;
        ++calls;
    }
    ASSERT_EQ(calls, 1);
    std::vector<uint32_t> spv;
    ASSERT_EQ(lower_and_write("texture_atomic_64", fn, mod, spv), "");
    auto n = spv_ops(spv);
    EXPECT_EQ(n[239 /* OpAtomicUMax */], 1);
    EXPECT_EQ(n[60 /* OpImageTexelPointer */], 1);
    EXPECT_EQ(n[99 /* OpImageWrite */], 0);
    bool r64ui = false, cap_img64 = false, cap_atom64 = false, binding = false;
    for (size_t i = 5; i < spv.size();) {
        const uint32_t wc = spv[i] >> 16, op = spv[i] & 0xFFFF;
        if (op == 25 /* OpTypeImage */ && wc >= 9 && spv[i + 3] == 1 /* 2D */ && spv[i + 5] == 1 && spv[i + 8] == 40) r64ui = true;
        if (op == 17 /* OpCapability */ && wc >= 2 && spv[i + 1] == 5016) cap_img64 = true;
        if (op == 17 /* OpCapability */ && wc >= 2 && spv[i + 1] == 12) cap_atom64 = true;
        if (op == 71 /* OpDecorate */ && wc >= 4 && spv[i + 2] == 33 /* Binding */ && spv[i + 3] == kR64Binding) binding = true;
        i += wc ? wc : 1;
    }
    EXPECT_TRUE(r64ui);
    EXPECT_TRUE(cap_img64);
    EXPECT_TRUE(cap_atom64);
    EXPECT_TRUE(binding);
}

// Shadow cube arrays: air.sample_compare_depth_cube_array.f32 (UE5 point-light shadows), the layer as the fourth
// coordinate. The test compiler has depthcube only: its call gets the array name and a layer after the direction.
TEST(MslLowering, SampleCompareDepthCubeArray) {
    const std::string src = std::string(kPrelude) + R"(
fragment float4 f(depthcube<float> t [[texture(0)]], sampler s [[sampler(0)]], float4 pos [[position]]) {
    float v = t.sample_compare(s, float3(pos.x, pos.y, 1.0), 0.5, level(0));
    return float4(v);
}
)";
    air::AirModule mod;
    MetallibFunction fn;
    std::string err;
    ASSERT_TRUE(compile_msl_to_air(src, "", MslOptions{}, mod, fn, err)) << err;
    air::AirType ti32;
    ti32.kind = air::AirType::Int;
    ti32.bits = 32;
    mod.types.push_back(ti32);
    air::AirValue lv;
    lv.kind = air::AirValue::Const;
    lv.type_id = static_cast<uint32_t>(mod.types.size() - 1);
    lv.u_val = 3;
    lv.i_val = 3;
    mod.values.push_back(lv);
    const uint32_t layer_id = static_cast<uint32_t>(mod.values.size() - 1);
    int calls = 0;
    for (auto& inst : mod.insts) {
        if (inst.callee_val_idx >= mod.values.size()) continue;
        std::string& callee = mod.values[inst.callee_val_idx].name;
        if (callee.rfind("air.sample_compare_depth_cube.", 0) != 0) continue;
        callee = "air.sample_compare_depth_cube_array.f32";
        ASSERT_GE(inst.args.size(), 5u);
        inst.args.insert(inst.args.begin() + 4, layer_id);  // (tex, smp, i32 1, dir, LAYER, ref, ...)
        ++calls;
    }
    ASSERT_EQ(calls, 1);
    std::vector<uint32_t> spv;
    ASSERT_EQ(lower_and_write("sample_compare_cube_array", fn, mod, spv), "");
    auto n = spv_ops(spv);
    EXPECT_EQ(n[90 /* OpImageSampleDrefExplicitLod */], 1);
    EXPECT_EQ(n[112 /* OpConvertUToF */], 1);
}

// Constant buffers read as uniform blocks (set_ubo_cbuffers): the same kernel by address, through blocks bound at an address
// rounded down to 256 (Qualcomm) and through blocks bound at the address itself (Mali); the first and the last also with the
// constant loads left where they are used (set_const_hoist, PanVK). tests/test_shaders/run_ubo_exec_test.py runs the modules on
// the PC's software Vulkan driver and compares what they write.
TEST(UniformBlocks, FiveWaysOfOneKernel) {
    const std::string src = std::string(kPrelude) + R"(
struct U {
    float4 a;
    float3 b;
    float2 c;
    float d;
    uint e;
    float4x4 m;
    float4 arr[16];
    float2 pairs[6];
    uint4 g;
};
struct Tight {  // made a packed struct below: q starts at byte 24 and ends in the next vector
    float4 a;
    float p;
    float r;
    float3 q;
    float4 z;
};
struct Small {
    float2 v;
    uint k;
};
kernel void ubo_three_ways(constant U& u [[buffer(0)]], constant Tight& t [[buffer(1)]], constant Small& s [[buffer(2)]],
                           constant float4* list [[buffer(4)]], device float4* out [[buffer(3)]],
                           uint id [[thread_index_in_threadgroup]]) {
    out[0] = u.a;
    out[1] = float4(u.b, u.d);
    out[2] = float4(u.c.y, u.c.x, float(u.e & 1023u), u.b.y);
    out[3] = u.m * u.a;
    out[4] = u.arr[s.k & 15u];
    out[5] = u.arr[7] + u.arr[u.g.y & 15u];
    out[6] = float4(u.pairs[u.g.z % 6u], u.pairs[3]);
    out[7] = float4(t.q, t.r);
    out[8] = t.z + float4(t.p);
    out[9] = t.a * 2.0f;
    out[10] = float4(s.v, float(s.k & 255u), float(u.g.w & 4095u));
    out[11] = list[2] + list[u.g.x & 7u];
    float4 sum = float4(0.0f);
    for (uint i = 0; i < 16u; ++i) sum += u.arr[i];
    out[12] = sum;
}
)";
    struct Way {
        const char* name;
        bool blocks, exact;
        int variables;
        bool hoist = true;
    };
    std::map<std::string, std::vector<uint32_t>> modules;
    // By address: none. Rounded down: every constant buffer. At the address: not Small, which needs only 8 bytes.
    for (const Way& w : {Way{"ubo_exec_base", false, false, 0}, Way{"ubo_exec_rounded", true, false, 4}, Way{"ubo_exec_exact", true, true, 3},
                         Way{"ubo_exec_base_placed", false, false, 0, false}, Way{"ubo_exec_exact_placed", true, true, 3, false}}) {
        air::AirModule mod;
        MetallibFunction fn;
        std::string err;
        ASSERT_TRUE(compile_msl_to_air(src, "", MslOptions{}, mod, fn, err)) << err;
        int packed = 0;
        for (auto& t : mod.types) {
            if (t.kind != air::AirType::Struct || t.elems.size() != 5) continue;
            t.packed = true;
            ++packed;
        }
        ASSERT_EQ(packed, 1);
        for (auto& in : mod.insts) {
            if (in.rec_code == 20 /* LOAD */) in.align = 4;  // as Apple's compiler states for a packed member
        }
        set_ubo_cbuffers(w.blocks);
        set_ubo_cbuffers_exact(w.exact);
        set_const_hoist(w.hoist);
        std::vector<uint32_t> spv;
        const std::string why = lower_and_write(w.name, fn, mod, spv);
        set_ubo_cbuffers(false);
        set_ubo_cbuffers_exact(false);
        set_const_hoist(true);
        ASSERT_EQ(why, "") << w.name;
        modules[w.name] = spv;
        int variables = 0, by_address = 0;
        std::map<uint32_t, uint32_t> pointer_class;
        for (size_t i = 5; i < spv.size(); i += std::max<uint32_t>(1, spv[i] >> 16)) {
            const uint32_t op = spv[i] & 0xFFFF;
            if (op == 32 /* OpTypePointer */) pointer_class[spv[i + 1]] = spv[i + 2];
            if (op == 59 /* OpVariable */ && spv[i + 3] == 2 /* Uniform */) ++variables;
            if (op == 65 /* OpAccessChain */ && pointer_class[spv[i + 1]] == 5349 /* PhysicalStorageBuffer */) ++by_address;
        }
        EXPECT_EQ(variables, w.variables) << w.name;
        std::printf("%s: %zu words, %d uniform blocks, %d reads by address\n", w.name, spv.size(), variables, by_address);
    }
    EXPECT_NE(modules["ubo_exec_base"], modules["ubo_exec_base_placed"]);
}

// ---- the shape SPIRV-Cross gives its Metal source ----

namespace {

int count_op(const std::vector<uint32_t>& spv, uint32_t op) {
    int n = 0;
    for (size_t i = 5; i < spv.size(); i += std::max<uint32_t>(1, spv[i] >> 16)) n += (spv[i] & 0xFFFFu) == op;
    return n;
}

}  // namespace

// Vectors at computed addresses word by word and whole (kTranslatorAbRowLoads). tests/test_shaders/run_ubo_exec_test.py runs
// both modules and compares what they write: unsigned, negative and byte indices, rows of structs, two, three and four
// components, a buffer the kernel writes itself, no buffer at all.
TEST(MslToAir, RowsReadWholeGiveTheSame) {
    const std::string src = R"(#include <metal_stdlib>
using namespace metal;
struct Bone { float4 r[3]; };
struct Inst {
    float4 pos;
    float3 n;
    float w;
    float2 uv;
    uint2 ids;
};
kernel void row_reads(constant Bone* bones [[buffer(0)]], constant Inst* inst [[buffer(1)]],
                      device const float4* list [[buffer(2)]], device float4* out [[buffer(3)]],
                      constant uint* idx [[buffer(4)]], constant float4* nothing [[buffer(5)]],
                      uint id [[thread_index_in_threadgroup]]) {
    uint a = idx[0] & 31u;
    int b = int(idx[1] & 15u) - 8;
    uint k = (idx[2] & 63u) * 3u;
    out[0] = bones[a].r[0];
    out[1] = bones[a].r[1];
    out[2] = bones[a].r[2];
    out[3] = list[k] + list[k + 1u] * 2.0f;
    out[4] = (list + 64)[b];
    out[5] = float4(inst[a].n, inst[a].w);
    out[6] = float4(inst[a & 7u].uv, float2(inst[a].ids & 1023u));
    out[7] = nothing[a] + nothing[k];
    device const uchar* bytes = (device const uchar*)list;
    out[8] = float4(*(device const packed_float4*)(bytes + (idx[3] & 0xFFCu)));
    out[9] = float4(*(device const packed_float4*)(bytes + ((idx[3] & 63u) * 16u + 16u)));
    device const float2* pairs = (device const float2*)list;
    out[10] = float4(pairs[idx[2] & 127u], pairs[(idx[2] & 63u) * 2u + 1u]);
    out[11] = out[a & 7u] + 1.0f;
    float4 sum = float4(0.0f);
    for (uint i = 0; i < 9u; ++i) sum += bones[(a + i) & 31u].r[i % 3u];
    out[12] = sum;
}
)";
    int loads[2] = {0, 0};
    for (int whole = 0; whole < 2; ++whole) {
        air::AirModule mod;
        MetallibFunction fn;
        std::string err;
        ASSERT_TRUE(compile_msl_to_air(src, "", MslOptions{}, mod, fn, err)) << err;
        set_translator_ab(whole ? kTranslatorAbRowLoads : 0);
        std::vector<uint32_t> spv;
        const std::string why = lower_and_write(whole ? "rows_exec_whole" : "rows_exec_base", fn, mod, spv);
        set_translator_ab(0);
        ASSERT_EQ(why, "");
        loads[whole] = count_op(spv, 61 /* OpLoad */);
    }
    std::printf("rows_exec: %d loads word by word, %d with rows read whole\n", loads[0], loads[1]);
    EXPECT_LT(loads[1] + 25, loads[0]);
}

// Shaders that say NaN and the infinities count: the module asks for the widths the device vouches for, and is what it was otherwise
TEST(MslToAir, HonestNanIsAskedOfTheDriver) {
    const std::string src = R"(#include <metal_stdlib>
using namespace metal;
kernel void honest_nan(device float4* v [[buffer(0)]], device half4* h [[buffer(1)]], uint i [[thread_position_in_grid]]) {
    float4 a = v[i];
    v[i] = select(a - a, a * 0.0f, isnan(a)) + min(a, v[i + 1u]);
    h[i] = h[i] * h[i + 1u] - h[i];
}
)";
    const auto widths = [](const std::vector<uint32_t>& spv) {
        uint32_t asked = 0;
        for (size_t at = 5; at < spv.size(); at += spv[at] >> 16) {
            if ((spv[at] & 0xFFFFu) == 16u /* OpExecutionMode */ && spv[at + 2] == 4461u) asked |= spv[at + 3];
        }
        return asked;
    };
    std::vector<uint32_t> plain;
    // {asked for, vouched for, expected}
    const uint32_t cases[][3] = {{0, 48, 0}, {1, 0, 0}, {1, 16, 0}, {1, 32, 32}, {1, 48, 48}};
    for (const auto& c : cases) {
        air::AirModule mod;
        MetallibFunction fn;
        std::string err;
        ASSERT_TRUE(compile_msl_to_air(src, "", MslOptions{}, mod, fn, err)) << err;
        set_translator_ab(c[0] ? kTranslatorAbHonestNan : 0);
        set_float_controls_preserve(c[1]);
        std::vector<uint32_t> spv;
        const std::string why = lower_and_write("honest_nan_" + std::to_string(c[2]), fn, mod, spv);
        set_translator_ab(0);
        set_float_controls_preserve(0);
        ASSERT_EQ(why, "");
        EXPECT_EQ(widths(spv), c[2]);
        if (plain.empty()) plain = spv;
        EXPECT_EQ(spv == plain, c[2] == 0);
    }
}

// The form a refused shader is built in: valid, and without the word that keeps its helper pixels to the end
TEST(MslToAir, OtherShaderFormIsValid) {
    std::string src = R"(#include <metal_stdlib>
using namespace metal;
struct In { float4 p [[position]]; float2 uv; };
fragment float4 other_form(In in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]],
                           constant float4* c [[buffer(0)]]) {
    float4 sum = t.sample(s, in.uv);
)";
    for (int i = 0; i < 24; ++i) src += "    sum = sum * c[" + std::to_string(i) + "] + t.read(uint2(in.p.xy) + " + std::to_string(i) + "u);\n";
    src += "    return sum;\n}\n";
    std::vector<uint32_t> forms[2];
    set_helper_texel_reads(true);
    for (int other = 0; other < 2; ++other) {
        air::AirModule mod;
        MetallibFunction fn;
        std::string err;
        ASSERT_TRUE(compile_msl_to_air(src, "", MslOptions{}, mod, fn, err)) << err;
        std::string why;
        if (other) {
            const OtherShaderForm form;
            EXPECT_TRUE(other_shader_form());
            EXPECT_FALSE(const_hoist());
            why = lower_and_write("other_form_1", fn, mod, forms[1]);
        } else {
            why = lower_and_write("other_form_0", fn, mod, forms[0]);
        }
        EXPECT_FALSE(other_shader_form());
        if (!why.empty()) set_helper_texel_reads(false);
        ASSERT_EQ(why, "");
    }
    set_helper_texel_reads(false);
    EXPECT_NE(forms[0], forms[1]);
}
// Buffers in the upper half of the address space (AMD's RADV, issues 37 and 76): the pointer guard lets exactly those
// through, and with the switch off again the words are the ones from before.
TEST(AddressGuard, HighBufferAddresses) {
    const std::string src = R"(
#include <metal_stdlib>
using namespace metal;
struct Args { device const float4* a; device float4* b; };
kernel void f(device const Args& args [[buffer(0)]], device const uint* idx [[buffer(1)]], uint i [[thread_position_in_grid]]) {
    args.b[idx[i]] = args.a[i] * 2.0f;
}
)";
    std::vector<uint32_t> low, high, again;
    std::string suffix[3];
    int k = 0;
    for (std::vector<uint32_t>* out : {&low, &high, &again}) {
        air::AirModule mod;
        MetallibFunction fn;
        std::string err;
        ASSERT_TRUE(compile_msl_to_air(src, "", MslOptions{}, mod, fn, err)) << err;
        set_high_buffer_addresses(k == 1);
        suffix[k++] = shader_variant_suffix();
        const std::string why = lower_and_write(k == 2 ? "address_guard_high" : "address_guard_low", fn, mod, *out);
        set_high_buffer_addresses(false);
        ASSERT_EQ(why, "");
    }
    EXPECT_EQ(low, again);
    EXPECT_NE(low, high);
    EXPECT_EQ(suffix[0], suffix[2]);
    EXPECT_NE(suffix[0], suffix[1]);
    const auto compares = [](const std::vector<uint32_t>& w, uint32_t value) {  // OpUGreaterThanEqual x, constant `value`
        uint32_t constant = 0;
        int n = 0;
        for (size_t at = 5; at < w.size() && (w[at] >> 16) != 0; at += w[at] >> 16) {
            const uint32_t op = w[at] & 0xFFFFu;
            if (op == 43 /* OpConstant */ && (w[at] >> 16) == 4 && w[at + 3] == value) constant = w[at + 2];
            if (op == 174 && constant != 0 && w[at + 4] == constant) ++n;
        }
        return n;
    };
    EXPECT_EQ(compares(low, kHighAddressWord), 0);
    EXPECT_GE(compares(high, kHighAddressWord), 3);  // args, args.a or idx, and the store through args.b
}
// as_type in the value of a program-scope constant: how Unity writes a Direct3D shader's table of integers (issue 120)
TEST(MslConstants, AsTypeInAConstantTable) {
    const std::string head = "#include <metal_stdlib>\nusing namespace metal;\n";
    const std::string body = R"(
constant float4 ImmCB_0[4] = {
    float4(as_type<float>(0xFFFFFFFCu), 0.0, 0.0, 0.0), float4(as_type<float>(0x00000003u), 1.0, 0.0, 0.0),
    float4(as_type<float>(0x3F800000u), 0.0, 2.0, 0.0), float4(0.0, as_type<float>(0x40490FDBu), 0.0, 0.0) };
constant uint kBits[2] = { as_type<uint>(1.0f), as_type<uint>(-2.5f) };
constant uint2 kPair = as_type<uint2>(half4(1.0h, 2.0h, -3.0h, 0.0h));
struct Out { float4 c [[color(0)]]; };
fragment Out f(float4 pos [[position]]) {
    Out o;
    int i = int(pos.x) & 3;
    o.c = float4(float(as_type<int>(ImmCB_0[i].x)), ImmCB_0[i].y, float(kBits[i & 1]), float(kPair[i & 1]));
    return o;
}
)";
    air::AirModule mod;
    MetallibFunction fn;
    std::string err;
    ASSERT_TRUE(compile_msl_to_air(head + body, "", MslOptions{}, mod, fn, err)) << err;
    std::vector<uint32_t> words;
    ASSERT_EQ(lower_and_write("const_as_type", fn, mod, words), "");
    const auto has = [&](uint32_t w) {  // OpConstant <type> <id> <value>
        for (size_t i = 5; i < words.size(); i += std::max<uint32_t>(1, words[i] >> 16)) {
            if ((words[i] & 0xFFFFu) == 43 && (words[i] >> 16) == 4 && words[i + 3] == w) return true;
        }
        return false;
    };
    for (const uint32_t w : {0xFFFFFFFCu, 0x00000003u, 0x3F800000u, 0x40490FDBu, 0xC0200000u, 0x40003C00u, 0x0000C200u}) {
        EXPECT_TRUE(has(w)) << std::hex << w;
    }
    // A signalling NaN would lose its bits on the way: refused, not drawn wrong.
    air::AirModule mod2;
    MetallibFunction fn2;
    EXPECT_FALSE(compile_msl_to_air(head + "constant float kS = as_type<float>(0x7F800001u);\nfragment float4 f() { return kS; }\n", "",
                                    MslOptions{}, mod2, fn2, err));
}
// A source as deep as they come compiles on whatever thread asks, and one past every measure is an error, not an overflow
TEST(MslNesting, DeepSourcesCompileOrAreRefused) {
    const auto times = [](const std::string& s, int n) { std::string r; for (int i = 0; i < n; ++i) r += s; return r; };
    const auto kernel = [](const std::string& body) {
        return "#include <metal_stdlib>\nusing namespace metal;\nkernel void f(device float* o [[buffer(0)]], constant float* a [[buffer(1)]], "
               "uint i [[thread_position_in_grid]]) {\n float x = a[i]; int k = int(i);\n" + body + "\n o[i] = x + float(k);\n}\n";
    };
    for (const int n : {900, 20000}) {
        const std::string sources[] = {kernel(" x = x" + times(" + a[1]", n) + ";"), kernel(" x = " + times("max(a[1], ", n / 2) + "x" + times(")", n / 2) + ";"),
                                       kernel(times(" if (k == 7) { x += a[2]; } else", n) + " x += 1.0;"), kernel(" x = " + times("-(", n / 2) + "x" + times(")", n / 2) + ";")};
        for (const std::string& src : sources) {
            machlator::gfx::metal::air::AirModule mod;
            machlator::gfx::metal::MetallibFunction fn;
            std::string err;
            const bool ok = machlator::gfx::metal::msl::compile_msl_to_air(src, "f", {}, mod, fn, err);
            EXPECT_EQ(ok, n == 900) << err;
            if (!ok) EXPECT_NE(err.find("nested too deeply"), std::string::npos) << err;
        }
    }
}

// Resources in an argument buffer, templates with parameter packs, texture options as arguments, a texture cast.
TEST(MslSpirvCross, ArgumentBufferAndPacks) {
    const std::string src = std::string(kPrelude) + R"(
template<typename T, uint Num> struct spvUnsafeArray {
    T elements[Num ? Num : 1];
    thread T& operator [] (size_t pos) thread { return elements[pos]; }
    constexpr const thread T& operator [] (size_t pos) const thread { return elements[pos]; }
};
template <typename T> static inline depth2d<T> spvDepthCast(texture2d<T> t) { return reinterpret_cast<thread const depth2d<T> &>(t); }
constant bool edge_off [[function_constant(9)]];
constant bool edge_live = !is_function_constant_defined(edge_off) || !edge_off;
struct Block { float4 _m0[4]; };
struct Bytes { uint _m0[1]; };
struct Edge { uint mask; float4 k[4]; };
struct Set0 {
    constant Block* cb [[id(0)]];
    device Bytes* data [[id(1)]];
    texture2d<float> t [[id(2)]];
    sampler tSmplr [[id(3)]];
    texturecube<float> c [[id(4)]];
    texture_buffer<float> tb [[id(5)]];
    constant Edge* edge [[id(6)]];
};
struct In { float2 uv [[user(locn0)]]; uint n [[user(locn1)]] [[flat]]; };
struct Out { float4 c0 [[color(0)]]; float4 c1 [[color(1)]]; };
float4 mix_edge(float4 a, float4 s, float4 k) { return a + s * k; }
float mix_edge(float a, float s, float4 k) { return a + s * k.x; }
template<typename V, typename T, typename... A> V edge_sample(V r, constant Edge* b, uint i, T t, sampler w, A... a) {
    if (edge_live && (b->mask >> i & 1u)) r = mix_edge(r, t.sample(w, a...), b->k[i]);
    return r;
}
fragment Out f(In in [[stage_in]], constant Set0& set0 [[buffer(0)]]) {
    Out out = {};
    spvUnsafeArray<float, 3> _x;
    for (int i = 0; i < 3; ++i) _x[i] = (*set0.cb)._m0[i][0];
    float4 r = set0.t.sample(set0.tSmplr, in.uv, level(1.0), int2(1, 0));
    r = edge_sample(r, set0.edge, 0u, set0.t, set0.tSmplr, in.uv, level(1.0));
    r = edge_sample(r, set0.edge, 1u, set0.c, set0.tSmplr, float3(in.uv, 1.0), bias(0.5));
    r.x += spvDepthCast(set0.t).sample_compare(set0.tSmplr, in.uv, _x[in.n % 3u]);
    r += set0.tb.read(in.n) + set0.t.calculate_unclamped_lod(set0.tSmplr, in.uv);
    out.c0 = r * _x[1] + float4(as_type<float>((*set0.data)._m0[in.n]));
    return out;
}
)";
    std::vector<uint32_t> live, off;
    ASSERT_EQ(spirv("spirv_cross_argument_buffer", src, &live), "");
    MslOptions opts;
    FunctionConstantValue c;
    c.index = 9;
    c.type = 53;  // MTLDataTypeBool
    c.bytes = {1};
    opts.constants = {c};
    ASSERT_EQ(spirv("spirv_cross_argument_buffer_off", src, &off, opts), "");
    // Switched off by its constant, the edge handling is not in the module at all.
    EXPECT_EQ(count_op(live, 87) - count_op(off, 87), 1);  // OpImageSampleImplicitLod: bias()
    EXPECT_EQ(count_op(live, 88) - count_op(off, 88), 1);  // OpImageSampleExplicitLod: level()
    EXPECT_EQ(count_op(live, 250) - count_op(off, 250), 2);  // OpBranchConditional: the two mask tests

    // What the argument encoder is told (MTLArgumentEncoder.encodedLength, setBuffer:atIndex:, ...).
    std::vector<MslEntryPoint> eps;
    std::string err;
    ASSERT_TRUE(list_msl_entry_points(src, MslOptions{}, eps, err)) << err;
    ASSERT_EQ(eps.size(), 1u);
    MetallibFunction fn;
    make_msl_function(src, MslOptions{}, eps[0], fn);
    air::AirParamMeta layout;
    ASSERT_TRUE(msl_argument_buffer_layout(fn, 0, layout, err)) << err;
    EXPECT_EQ(layout.arg_size, 56u);
    ASSERT_EQ(layout.arg_members.size(), 7u);
    const char* kinds[] = {"air.buffer", "air.buffer", "air.texture", "air.sampler", "air.texture", "air.texture", "air.buffer"};
    for (uint32_t i = 0; i < 7; ++i) {
        EXPECT_EQ(layout.arg_members[i].offset, 8 * i);
        EXPECT_EQ(layout.arg_members[i].size, 8u);
        EXPECT_EQ(layout.arg_members[i].id, i);
        EXPECT_EQ(layout.arg_members[i].kind, kinds[i]);
    }
    EXPECT_FALSE(msl_argument_buffer_layout(fn, 1, layout, err));
}

// Vertices read by hand from addresses: byte pointers, packed vectors, small integers, a table of bytes.
TEST(MslSpirvCross, VertexPullingThroughBytePointers) {
    const std::string src = std::string(kPrelude) + R"(
struct Stream { device const uchar *base; uint stride; uint divisor; };
struct Layout { Stream s[4]; uint attr[8]; device const uchar *ib; };
constant uchar kSizes[4] = {4, 8, 12, 16};
struct Out { float4 p [[position, invariant]]; float4 a [[user(locn0)]]; };
static float4 fetch(constant Layout& L, uint at, uint vid, thread bool& cut) {
    const uint a = L.attr[at], st = a & 3u;
    if (L.s[st].base == nullptr) { cut = true; return float4(0.0); }
    device const uchar *p = L.s[st].base + ulong(vid) * L.s[st].stride + kSizes[a >> 8 & 3u];
    switch (a >> 4 & 7u) {
        case 0u: return as_type<float4>(uint4(*(device const packed_uint4 *)p));
        case 1u: return float4(as_type<float3>(uint3(*(device const packed_uint3 *)p)), 1.0);
        case 2u: { device const ushort *q = (device const ushort *)p; return float4(as_type<half4>(ushort4(q[0], q[1], q[2], q[3]))); }
        case 3u: return unpack_unorm10a2_to_float(*(device const uint *)p);
        case 4u: return float4(unpack_snorm2x16_to_float(*(device const uint *)p), 0.0, 1.0);
        default: { short s = short(*(device const ushort *)p); return s >= 0 ? float4(float(s)) : float4(float(*p)); }
    }
}
vertex Out v(uint vid [[vertex_id]], constant Layout& L [[buffer(3)]]) {
    bool cut = false;
    uint idx = L.ib != nullptr ? uint(((device const ushort*)L.ib)[vid]) : vid;
    Out out = {};
    out.p = fetch(L, 0u, idx, cut);
    out.a = fetch(L, 1u, idx, cut);
    if (cut) return Out{};
    return out;
}
)";
    EXPECT_EQ(spirv("spirv_cross_vertex_pulling", src), "");
}

// 64-bit addresses, fences and SIMD-group votes in a kernel.
TEST(MslSpirvCross, AddressesAndVotes) {
    const std::string src = std::string(kPrelude) + R"(
struct Pages { uint2 at[4]; };
static uint4 ballot(bool value) {
    simd_vote vote = simd_ballot(value);
    return uint4(as_type<uint2>((simd_vote::vote_t)vote), 0u, 0u);
}
kernel void k(constant Pages& pages [[buffer(0)]], device uint* out [[buffer(1)]], uint3 id [[thread_position_in_grid]]) {
    threadgroup short slot[8];
    slot[id.x & 7u] = short(id.y);
    uint2 v = pages.at[id.x & 3u];
    ulong a = *(reinterpret_cast<device ulong*>(as_type<ulong>(uint2(v.xy)) + (ulong(id.x >> 10u) << ulong(3u))));
    if (a != 0ul) {
        *(reinterpret_cast<device uint*>(a + ulong(id.x & 1023u))) = ballot(id.x > 3u).x;
    }
    atomic_thread_fence(mem_flags::mem_device | mem_flags::mem_threadgroup, memory_order_seq_cst, thread_scope_simdgroup);
    out[id.x] = uint(slot[id.y & 7u]) + uint(a >> 32) + (a > 0x100000000ul ? 1u : 2u);
}
)";
    EXPECT_EQ(spirv("spirv_cross_addresses", src), "");
    air::AirModule m;
    EXPECT_NE(compile_air(std::string(kPrelude) + "kernel void k(device uint* o [[buffer(0)]]) { threadgroup uint x;\n"
                                                  "o[0] = *(reinterpret_cast<threadgroup uint*>(4ul)); }\n", m)
                  .find("threadgroup memory"),
              std::string::npos);
}

// Values the compiler folds itself: 64-bit arithmetic, conversions between widths, as_type.
TEST(MslSpirvCross, WideAndSmallIntegersFold) {
    const struct {
        const char* expr;
        uint32_t want;
    } kCases[] = {
        {"uint((0xFFFFFFFFul + 2ul) >> 32)", 1},
        {"uint(ulong(0x80000000u) >> 31)", 1},
        {"uint(long(int(-1)) >> 40)", 0xFFFFFFFFu},
        {"uint(ulong(int(-1)) >> 40)", 0xFFFFFFu},
        {"uint(uchar(511))", 255},
        {"uint(int(char(200)))", 0xFFFFFFC8u},
        {"uint(-7l / 2l)", 0xFFFFFFFDu},
        {"uint(0xFFFFFFFFFFFFFFFFul % 10ul)", 5},
        {"uint(ulong(1) - ulong(2) > ulong(3))", 1},
        {"uint(1l - 2l < 3l)", 1},
        {"uint(~0ul >> 63)", 1},
        {"uint(uchar(200) + uchar(100))", 300},
        {"uint(ulong(3.99f))", 3},
        {"uint(long(-3.99f))", 0xFFFFFFFDu},
    };
    std::string src = std::string(kPrelude) + "kernel void k(device uint* o [[buffer(0)]]) {\n";
    for (size_t i = 0; i < std::size(kCases); ++i) src += "o[" + std::to_string(i) + "] = " + kCases[i].expr + ";\n";
    air::AirModule m;
    ASSERT_EQ(compile_air(src + "}\n", m), "");
    std::vector<uint32_t> got;
    for (const auto& in : m.insts) {
        if (in.rec_code != 44 /* STORE */) continue;
        ASSERT_EQ(m.values[in.args[1]].kind, air::AirValue::Const);
        got.push_back(static_cast<uint32_t>(m.values[in.args[1]].u_val));
    }
    ASSERT_EQ(got.size(), std::size(kCases));
    for (size_t i = 0; i < got.size(); ++i) EXPECT_EQ(got[i], kCases[i].want) << kCases[i].expr;
}

// What C++ does not evaluate must not run: the read behind a null check, the write of the side not taken.
TEST(MslSpirvCross, GuardedOperands) {
    const std::string src = std::string(kPrelude) + R"(
struct P { device uint* p; };
kernel void k(constant P& a [[buffer(0)]], device uint* o [[buffer(1)]], uint id [[thread_position_in_grid]]) {
    uint n = 0u;
    if (a.p != nullptr && *a.p > 3u) o[0] = 1u;
    o[1] = a.p ? *(a.p + id) : 7u;
    o[2] = (id > 2u ? n++ : 5u) + n;
}
)";
    std::vector<uint32_t> spv;
    ASSERT_EQ(spirv("spirv_cross_guarded", src, &spv), "");
    EXPECT_EQ(count_op(spv, 250), 5);  // OpBranchConditional: the grid's size, &&, if, two ?:
}

// The kernels that take the place of nxnative's movie network: only for a library of exactly these functions, and every one
// of them compiles.
TEST(MslOwnKernels, PlainMovies) {
    std::vector<std::string> names = {"pack_input", "conv3s_16_16", "conv3s_32_32", "conv3s_64_64", "down_16_32", "down_32_64",
                                      "up_64_32",   "up_32_16",     "out_16",       "rs_luma",      "resample",   "cmp_img"};
    const char* src = machlator::engines::nxnative::plain_movie_kernels(names);
    ASSERT_NE(src, nullptr);
    std::vector<msl::MslEntryPoint> entries;
    std::string err;
    ASSERT_TRUE(msl::list_msl_entry_points(src, {}, entries, err)) << err;
    ASSERT_EQ(entries.size(), names.size());
    for (const auto& e : entries) {
        EXPECT_NE(std::find(names.begin(), names.end(), e.name), names.end()) << e.name;
        air::AirModule mod;
        MetallibFunction fn;
        EXPECT_TRUE(msl::compile_msl_to_air(src, e.name, {}, mod, fn, err)) << e.name << ": " << err;
    }
    names.pop_back();
    EXPECT_EQ(machlator::engines::nxnative::plain_movie_kernels(names), nullptr);
    EXPECT_EQ(machlator::engines::nxnative::plain_movie_kernels({}), nullptr);
}

// A library's check compiles every function; the one the game then makes takes that, unless it got values for function
// constants the code depends on (directly, through another constant, in an attribute).
TEST(MslLibrary, FunctionTakesWhatTheCheckGave) {
    const std::string src = std::string(kPrelude) + R"(
constant bool used [[function_constant(0)]];
constant uint through [[function_constant(1)]];
constant bool asked [[function_constant(2)]];
constant bool present [[function_constant(3)]];
constant uint idle [[function_constant(4)]];
constant uint twice = through * 2u;
constant uint idle_twice = idle * 2u;
kernel void k(device uint* o [[buffer(0)]], device uint* p [[buffer(1), function_constant(present)]]) {
    o[0] = used ? 1u : 2u;
    o[1] = twice;
    o[2] = is_function_constant_defined(asked) ? 3u : 4u;
}
kernel void plain(device uint* o [[buffer(0)]]) { o[0] = 5u; }
)";
    MslOptions opts;
    std::vector<MslEntryPoint> entries;
    std::string err;
    ASSERT_TRUE(list_msl_entry_points(src, opts, entries, err)) << err;
    ASSERT_EQ(entries.size(), 2u);
    const auto check = [&](size_t i, MetallibFunction& fn) {
        air::AirModule mod;
        MetallibFunction tmp;
        std::vector<FunctionConstantName> read;
        EXPECT_TRUE(compile_msl_to_air(src, entries[i].name, opts, mod, tmp, err, &read)) << err;
        make_msl_function(src, opts, entries[i], fn);
        std::string names;
        for (const auto& c : read) names += c.name + std::to_string(c.index) + " ";
        keep_checked_function(fn, std::move(mod), read);
        return names;
    };
    const auto value = [](uint32_t index, uint32_t type, uint8_t v) {
        FunctionConstantValue c;
        c.index = index;
        c.type = type;
        c.bytes = {v, 0, 0, 0};
        return c;
    };
    const auto make = [&](const MetallibFunction& fn, std::vector<FunctionConstantValue> values, bool& taken) {
        MetallibFunction f = fn;
        if (!values.empty()) make_specialized_function(fn, values, f);
        const uint64_t before = checked_functions_used();
        std::vector<uint32_t> words;
        EXPECT_TRUE(compile_msl_function_to_spirv(f, words, err)) << err;
        taken = checked_functions_used() != before;
        return words;
    };
    MetallibFunction k, plain;
    bool taken = false;
    EXPECT_EQ(check(1, plain), "");
    const auto plain_words = make(plain, {value(0, 53, 1), value(4, 33, 9)}, taken);
    EXPECT_TRUE(taken);
    EXPECT_EQ(make(plain, {value(0, 53, 1), value(4, 33, 9)}, taken), plain_words);
    EXPECT_FALSE(taken);  // each is taken once

    EXPECT_EQ(check(0, k), "used0 through1 asked2 present3 ");
    for (uint32_t c = 0; c < 4; ++c) {
        make(k, {value(c, c == 1 ? 33 : 53, 1)}, taken);
        EXPECT_FALSE(taken) << c;
    }
    const auto words = make(k, {value(4, 33, 9)}, taken);  // still there, and constant 4 changes nothing
    EXPECT_TRUE(taken);
    EXPECT_EQ(make(k, {value(4, 33, 9)}, taken), words);
    EXPECT_FALSE(taken);
    EXPECT_EQ(make(k, {}, taken), words);
    EXPECT_NE(make(k, {value(1, 33, 9)}, taken), words);
}

// ---- shapes of SPIRV-Cross output after a rewrite for argument buffers ----

TEST(MslSpirvCross, TablesOfTexturesAndTexelAtomics) {
    const std::string src = std::string(kPrelude) + R"(
struct Pool { uint n; ulong seen; array<texture2d<float>, 1> e; };
struct Samplers { uint n; ulong seen; array<sampler, 1> e; };
struct Set {
    const device Pool* tex [[id(0)]];
    const device Samplers* smp [[id(1)]];
    texture_buffer<uint, access::read_write> list [[id(2)]];
    texture2d<uint, access::read_write> image [[id(3)]];
    texture2d_array<uint, access::read_write> layers [[id(4)]];
};
[[max_total_threads_per_threadgroup(64)]] kernel void k(constant Set& s [[buffer(0)]], device float4* o [[buffer(1)]],
                                                        uint i [[thread_position_in_grid]]) {
    o[0] = (&s.tex->e[0])[min(i, s.tex->n)].sample((&s.smp->e[0])[min(i, s.smp->n)], float2(0.5), level(0.0));
    uint a = s.list.atomic_fetch_add(i, 3u).x + s.list.atomic_fetch_min(i, 7u).x;
    uint b = s.image.atomic_fetch_max(uint2(i, 1u), 5u).x + s.image.atomic_load(uint2(i, 2u)).x;
    uint c = s.layers.atomic_exchange(uint2(i, 1u), 2u, 5u).x;
    s.image.write(uint4(a), uint2(0u, i));
    o[1] = float4(a, b, c, s.image.read(uint2(0u, i)).x);
}
)";
    EXPECT_EQ(spirv("tables_and_texel_atomics", src), "");
}

TEST(MslSpirvCross, LanesOfTheGroup) {
    const std::string src = std::string(kPrelude) + R"(
template<typename T> inline T shuffle(T v, ushort lane) { return simd_shuffle(v, lane); }
template<> inline bool shuffle(bool v, ushort lane) { return !!simd_shuffle((ushort)v, lane); }
template<uint N> inline vec<bool, N> shuffle(vec<bool, N> v, ushort lane) { return (vec<bool, N>)simd_shuffle((vec<ushort, N>)v, lane); }
struct In { float4 p [[position]]; float4 v [[user(locn0)]]; };
fragment float4 f(In in [[stage_in]], uint lane [[thread_index_in_simdgroup]]) {
    float4 r = shuffle(in.v, ushort(lane ^ 1u)) + simd_shuffle_xor(in.v, ushort(2));
    if (shuffle(in.v.x > 0.5, ushort(0))) r += quad_broadcast(in.v, 3u);
    if (all(shuffle(in.v.xyz > 0.5, ushort(0)))) r.x += float(simd_sum(uint(in.v.y)) + simd_max(lane));
    if (quad_any(in.v.z > 0.0) && (ulong)simd_active_threads_mask() != 0ul) r.y += simd_broadcast_first(in.v.w);
    return r;
}
)";
    EXPECT_EQ(spirv("lanes_of_the_group", src), "");
}

// A constant lane that comes through a helper's parameter is still a constant: no shuffle, which Turnip makes a loop
// (Elden Ring's depth kernel had 128 of them). A lane that is not one, or a parameter written again, stays a shuffle.
TEST(MslSpirvCross, ConstantLaneThroughAHelper) {
    const std::string head = std::string(kPrelude) + R"(
template<typename T> inline T shuffle(T v, ushort lane) { return simd_shuffle(v, lane); }
template<> inline bool shuffle(bool v, ushort lane) { return !!simd_shuffle((ushort)v, lane); }
inline float odd(float v, ushort lane, uint i) { if (i > 3u) lane = ushort(i); return simd_shuffle(v, lane); }
kernel void k(device float4* o [[buffer(0)]], uint i [[thread_position_in_grid]], uint own [[thread_index_in_simdgroup]]) {
    float v = o[i].x;
    float r = 0.0;
)";
    const auto shuffles = [&](const char* name, const std::string& body, int& broadcasts) {
        std::vector<uint32_t> words;
        EXPECT_EQ(spirv(name, head + body + "    o[i].y = r;\n}\n", &words), "");
        broadcasts = count_op(words, 337 /* OpGroupNonUniformBroadcast */);
        return count_op(words, 345 /* OpGroupNonUniformShuffle */);
    };
    int b = 0;
    EXPECT_EQ(shuffles("lane_const", "for (uint n = 0u; n < 2u; n++) r += shuffle(v, 0u) + shuffle(v, 17u) + (shuffle(v > 1.0, ushort(31)) ? 1.0 : 0.0);\n", b), 0);
    EXPECT_EQ(b, 6);  // the lane of either half of a 64-lane wave
    EXPECT_EQ(shuffles("lane_own", "r = shuffle(v, own ^ 1u);\n", b), 1);
    EXPECT_EQ(b, 0);
    EXPECT_EQ(shuffles("lane_rewritten", "r = odd(v, 2u, i);\n", b), 1);
    EXPECT_EQ(b, 0);
}
// What Hogwarts Legacy's shaders were still refused for (nxnative, 2026-12-23): a helper over the struct a pointer points
// to, fence() of a texture, a quad lane that is a helper's parameter.
TEST(MslSpirvCross, PoolMarksFencesAndQuadLanes) {
    const std::string pool = std::string(kPrelude) + R"(
struct Pool { uint n; ulong seen; array<texturecube<float>, 1> e; };
struct Smps { uint n; ulong seen; array<sampler, 1> e; };
struct Set { constant Pool* cubes [[id(0)]]; constant Smps* smps [[id(1)]]; };
constant bool off [[function_constant(218)]];
template<typename P> static inline __attribute__((always_inline)) uint mark(constant P* p, uint i) {
    if (!is_function_constant_defined(off) || !off) {
        device uint* w = reinterpret_cast<device uint*>(p->seen) + (i >> 5);
        uint b = 1u << (i & 31u);
        if (!(*w & b)) atomic_fetch_or_explicit(reinterpret_cast<device atomic_uint*>(w), b, memory_order_relaxed);
    }
    return i;
}
template<typename T> inline T lane_of(T value, uint lane) { return quad_broadcast(value, lane); }
template<uint N> inline vec<bool, N> lane_of(vec<bool, N> value, uint lane) { return (vec<bool, N>)quad_broadcast((vec<ushort, N>)value, lane); }
struct In { float4 p [[position]]; float4 v [[user(locn0)]]; };
fragment float4 f(In in [[stage_in]], constant Set& s [[buffer(0)]]) {
    uint i = uint(in.v.w);
    float4 c = (&s.cubes->e[0])[mark(s.cubes, min(i, s.cubes->n))].sample((&s.smps->e[0])[min(i, s.smps->n)], in.v.xyz, level(0.0));
    float dx = lane_of(in.v.x, 1u) - lane_of(in.v.x, 0u);
    if (any(lane_of(in.v.xyz > 0.5, 2u))) c.x += dx;
    return c + lane_of(in.v, i);
}
)";
    std::vector<uint32_t> words;
    EXPECT_EQ(spirv("pool_marks_and_quad_lanes", pool, &words), "");
    EXPECT_GE(count_op(words, 365 /* OpGroupNonUniformQuadBroadcast */), 16);
    EXPECT_EQ(count_op(words, 241 /* OpAtomicOr */), 1);

    const std::string fence = std::string(kPrelude) + R"(
template <typename ImageT> void image_fence(ImageT img) { img.fence(); }
kernel void k(texture_buffer<uint, access::read_write> b [[texture(0)]], texture2d<float, access::read_write> t [[texture(1)]],
              texture2d_array<uint, access::read_write> a [[texture(2)]], uint3 id [[thread_position_in_grid]]) {
    b.write(uint4(id.x), id.x);
    image_fence(b);
    t.write(float4(b.read(id.y).x), id.xy);
    image_fence(t);
    a.write(uint4(t.read(id.yx)), id.xy, id.z);
    a.fence();
    b.write(a.read(id.yx, id.z), id.z);
}
)";
    EXPECT_EQ(spirv("texture_fences", fence, &words), "");
    EXPECT_EQ(count_op(words, 225 /* OpMemoryBarrier */), 3);
    EXPECT_NE(spirv("refused", std::string(kPrelude) + "kernel void k(depth2d<float> d [[texture(0)]]) { d.fence(); }\n"), "");
}

TEST(MslSpirvCross, LayerOfAVertex) {
    const std::string src = std::string(kPrelude) + R"(
struct Out { float4 p [[position]]; uint layer [[render_target_array_index]]; };
vertex Out v(uint id [[vertex_id]]) {
    Out o;
    o.p = float4(id);
    o.layer = id & 3u;
    return o;
}
)";
    std::vector<uint32_t> words;
    EXPECT_EQ(spirv("layer_of_a_vertex", src, &words), "");
    bool layer = false;  // OpDecorate %x BuiltIn Layer
    for (size_t i = 5; i < words.size() && (words[i] >> 16) != 0; i += words[i] >> 16) {
        layer |= words[i] == (4u << 16 | 71u) && words[i + 2] == 11u && words[i + 3] == 9u;
    }
    EXPECT_TRUE(layer);
}

// ---- constructs of shaders translated while a game runs ----

namespace {
std::vector<std::string> calls_of(const air::AirModule& m) {
    std::vector<std::string> out;
    for (const air::AirInst& i : m.insts) {
        if (i.rec_code == 34 /* CALL */ && i.callee_val_idx < m.values.size()) out.push_back(m.values[i.callee_val_idx].name);
    }
    return out;
}
size_t count_calls(const air::AirModule& m, const std::string& name) {
    const std::vector<std::string> all = calls_of(m);
    return static_cast<size_t>(std::count(all.begin(), all.end(), name));
}
std::string md_text(const air::AirModule& m, uint32_t id) {
    if (id == 0 || id > m.md_nodes.size()) return "null";
    const air::AirMdNode& n = m.md_nodes[id - 1];
    if (n.is_str) return n.str;
    if (n.is_val) return std::to_string(m.values[n.val_idx].u_val);
    std::string s = "{";
    for (uint32_t e : n.elems) s += (s.size() > 1 ? "," : "") + md_text(m, e);
    return s + "}";
}
}  // namespace

// The form Apple's compiler gives a mesh function: calls with the mesh parameter, and !air.mesh_type_info.
TEST(MslTranslated, MeshFunction) {
    const std::string src = std::string(kPrelude) + R"(
struct V { float4 p [[position, invariant]]; float size [[point_size]]; float3 a [[user(first)]]; uint2 b [[user(locn3), flat]]; };
struct P { uint layer [[render_target_array_index]]; bool gone [[primitive_culled]]; float4 c [[user(locn5)]]; };
using M = metal::mesh<V, P, 64, 126, metal::topology::triangle>;
[[mesh]] void m(M o, uint i [[thread_index_in_threadgroup]], device const float4* in [[buffer(1)]]) {
    o.set_primitive_count(2u);
    V v;
    v.p = in[i];
    v.size = 1.0;
    v.a = in[i].xyz;
    v.b = uint2(i);
    o.set_vertex(i, v);
    o.set_index(i, uchar(i));
    o.set_indices(i * 4u, uchar4(0, 1, 2, 3));
    P p;
    p.layer = i;
    p.gone = i > 7u;
    p.c = in[0];
    o.set_primitive(i, p);
}
)";
    air::AirModule m;
    ASSERT_EQ(compile_air(src, m), "");
    EXPECT_EQ(m.stage, ShaderStage::Mesh);
    ASSERT_EQ(m.param_meta.size(), 3u);
    EXPECT_EQ(m.param_meta[0].semantic, "air.mesh");
    for (const char* name : {"air.set_primitive_count_mesh", "air.set_position_mesh", "air.set_point_size_mesh", "air.set_index_mesh",
                             "air.set_indices_mesh.v4i8", "air.set_vertex_data_mesh.v3f32", "air.set_vertex_data_mesh.v2i32",
                             "air.set_render_target_array_index_mesh", "air.set_primitive_culled_mesh", "air.set_primitive_data_mesh.v4f32"}) {
        EXPECT_EQ(count_calls(m, name), 1u) << name;
    }
    std::string info;
    for (uint32_t i = 1; i <= m.md_nodes.size(); ++i) {
        const std::string s = md_text(m, i);
        if (s.rfind("{air.mesh_type_info,", 0) == 0) info = s;
    }
    EXPECT_EQ(info, "{air.mesh_type_info,{{air.position,air.invariant,air.arg_type_name,float4,air.arg_name,p},"
                    "{air.point_size,air.arg_type_name,float,air.arg_name,size},"
                    "{air.mesh_vertex_data,0,user(first),air.arg_type_name,float3,air.arg_name,a},"
                    "{air.mesh_vertex_data,1,user(locn3),air.arg_type_name,uint2,air.arg_name,b}},"
                    "{{air.render_target_array_index,air.arg_type_name,uint,air.arg_name,layer},"
                    "{air.primitive_culled,air.arg_type_name,bool,air.arg_name,gone},"
                    "{air.mesh_primitive_data,0,user(locn5),air.arg_type_name,float4,air.arg_name,c}},64,126,air.triangle}");
}

// drawMeshThreads with a grid that is no multiple of the threadgroup: the runtime makes a variant of the function with a
// constant of its own, and that one leaves out the writes of threads outside the grid, for functions from source too.
TEST(MslTranslated, MeshThreadsVariant) {
    const std::string src = std::string(kPrelude) + R"(
struct V { float4 p [[position]]; float4 a [[user(locn0)]]; };
using M = metal::mesh<V, void, 3, 1, metal::topology::triangle>;
struct D { uint w[4]; };
[[mesh]] void m(M o, uint i [[thread_index_in_threadgroup]], device const float4* in [[buffer(1)]]) {
    if (i == 0u) o.set_primitive_count(1u);
    V v;
    v.p = in[i];
    v.a = in[i + 3u];
    o.set_vertex(i, v);
    o.set_index(i, i);
}
[[object]] void o(object_data D& d [[payload]], mesh_grid_properties g, uint i [[thread_index_in_threadgroup]]) {
    d.w[i] = i;
    if (i == 0u) g.set_threadgroups_per_grid(uint3(1, 1, 1));
}
)";
    for (const auto& [entry, stage] : {std::pair{"m", ShaderStage::Mesh}, std::pair{"o", ShaderStage::Object}}) {
        MetallibFunction base, cut;
        make_msl_function(src, MslOptions{}, {entry, stage}, base);
        make_specialized_function(base, {{UINT32_MAX, kMeshThreadsConstant, 53 /* MTLDataTypeBool */, {1}}}, cut);
        std::vector<uint32_t> whole_words, cut_words;
        std::string err;
        ASSERT_TRUE(compile_msl_function_to_spirv(base, whole_words, err)) << entry << ": " << err;
        ASSERT_TRUE(compile_msl_function_to_spirv(cut, cut_words, err)) << entry << ": " << err;
        const auto compares = [](const std::vector<uint32_t>& w) {  // OpUGreaterThanEqual of a thread's place and the grid
            size_t n = 0;
            for (size_t i = 5; i < w.size() && (w[i] >> 16) != 0; i += w[i] >> 16) n += (w[i] & 0xFFFF) == 174;
            return n;
        };
        EXPECT_GT(compares(cut_words), compares(whole_words)) << entry;
        if (const char* dir = std::getenv("MLR_MSL_TEST_OUT")) {
            for (const auto* w : {&whole_words, &cut_words}) {
                std::ofstream out(std::string(dir) + "/mesh_threads_" + entry + (w == &cut_words ? "_cut" : "") + ".spv", std::ios::binary);
                out.write(reinterpret_cast<const char*>(w->data()), static_cast<std::streamsize>(w->size() * 4));
            }
        }
    }
}

TEST(MslTranslated, ObjectFunction) {
    const std::string src = std::string(kPrelude) + R"(
struct D { uint w[6]; float s; };
[[object]] void o(object_data D& d [[payload]], mesh_grid_properties g, uint i [[thread_index_in_threadgroup]],
                  threadgroup uint* t [[threadgroup(2)]]) {
    t[i] = i;
    d.w[i] = t[i];
    d.s = 1.0;
    g.set_threadgroups_per_grid(uint3(i, 1, 1));
}
)";
    air::AirModule m;
    ASSERT_EQ(compile_air(src, m), "");
    EXPECT_EQ(m.stage, ShaderStage::Object);
    ASSERT_EQ(m.param_meta.size(), 4u);
    EXPECT_EQ(m.param_meta[0].semantic, "air.payload");
    EXPECT_EQ(m.param_meta[0].arg_size, 28u);
    EXPECT_EQ(m.param_meta[1].semantic, "air.mesh_grid_properties");
    EXPECT_EQ(m.param_meta[3].semantic, "air.buffer");
    EXPECT_EQ(m.param_meta[3].location_idx, 2u);
    const uint32_t first = m.first_local_value;
    EXPECT_EQ(m.types[m.values[first].type_id].addrspace, 6u);
    EXPECT_EQ(m.types[m.values[first + 3].type_id].addrspace, 3u);
    EXPECT_EQ(count_calls(m, "air.set_threadgroups_per_grid_mesh_properties"), 1u);
}

// The length of [[threadgroup(n)]] memory is the specialization constant 40 + n; nothing is read from a buffer slot for it.
TEST(MslTranslated, ThreadgroupParameter) {
    const std::string src = std::string(kPrelude) + R"(
kernel void k(threadgroup float4* a [[threadgroup(0)]], threadgroup uint* b [[threadgroup(3)]], uint i [[thread_index_in_threadgroup]]) {
    a[i] = float4(i);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    b[i] = uint(a[i ^ 1u].x);
}
)";
    std::vector<uint32_t> words;
    ASSERT_EQ(spirv("threadgroup_parameter", src, &words), "");
    uint32_t ids = 0;
    for (size_t i = 5; i < words.size() && (words[i] >> 16) != 0; i += words[i] >> 16) {
        if (words[i] == (4u << 16 | 71u) && words[i + 2] == 1u && words[i + 3] >= 40u && words[i + 3] < 56u) ids |= 1u << (words[i + 3] - 40u);
    }
    EXPECT_EQ(ids, 9u);
}

// The parameter's number is also a block's number in a function with enough blocks: the branches to that block stay as
// they are. 100 conditions give the function more blocks than it has values before its body; the switch makes the
// translator check every target (without one a wrong target gave SPIR-V that is not valid).
// One copy of a library's source serves all its functions: each gets the bytes it would have been given with its own copy.
TEST(MslTranslated, OneSourceForAllFunctions) {
    // A packing of runs of equal bytes stands in for zlib: the class only needs one that gives the text back.
    msl::TextPacking runs;
    runs.pack = [](const void* from, size_t size, void* to, size_t room) -> size_t {
        const auto* in = static_cast<const uint8_t*>(from);
        auto* out = static_cast<uint8_t*>(to);
        size_t n = 0;
        for (size_t i = 0; i < size;) {
            size_t k = 1;
            while (i + k < size && k < 255 && in[i + k] == in[i]) ++k;
            if (n + 2 > room) return 0;
            out[n++] = static_cast<uint8_t>(k);
            out[n++] = in[i];
            i += k;
        }
        return n;
    };
    runs.unpack = [](const void* from, size_t size, void* to, size_t result) {
        const auto* in = static_cast<const uint8_t*>(from);
        auto* out = static_cast<uint8_t*>(to);
        size_t n = 0;
        for (size_t i = 0; i + 1 < size; i += 2) {
            if (n + in[i] > result) return false;
            std::memset(out + n, in[i + 1], in[i]);
            n += in[i];
        }
        return n == result;
    };
    msl::MslOptions opts;
    opts.defines = {{"WIDE", "1"}, {"NAME", "x"}};
    const std::string body = "kernel void first() {}\nkernel void second() {}\n";
    const std::string repeating = body + std::string(20000, ' ');  // gets smaller
    std::string uneven = body;                                     // does not
    for (int i = 0; i < 1000; ++i) uneven += "//" + std::to_string(i) + "\n";
    MetallibFunction attrs;
    attrs.name = "second";
    attrs.stage = ShaderStage::Compute;
    attrs.stage_in_attrs.push_back({3, 6, 1});
    for (const std::string& source : {repeating, uneven, body}) {
        for (const msl::TextPacking& packing : {runs, msl::TextPacking{}}) {
            const msl::SourceText text(source, opts, packing);
            EXPECT_EQ(text.text_bytes(), source.size());
            if (packing.pack && source == repeating) EXPECT_LT(text.kept_bytes(), source.size() / 10);
            else EXPECT_EQ(text.kept_bytes(), source.size());
            MetallibFunction own, shared;
            msl::make_msl_function(source, opts, {"second", ShaderStage::Compute}, own);
            ASSERT_TRUE(text.function(attrs, shared));
            EXPECT_EQ(shared.bitcode, own.bitcode);
            EXPECT_EQ(shared.hash, own.hash);
            EXPECT_EQ(shared.name, own.name);
            EXPECT_EQ(shared.stage, own.stage);
            ASSERT_EQ(shared.stage_in_attrs.size(), 1u);
            EXPECT_EQ(shared.stage_in_attrs[0].location, 3);
        }
    }
}

TEST(MslTranslated, ThreadgroupParameterAndBranches) {
    for (const bool with_switch : {true, false}) {
        std::string body = "    float4 v = a[i ^ 1u];\n";
        if (with_switch) body += "    switch (o[0]) { case 1u: v.x = 2.0; break; case 5u: v.y = 3.0; break; default: v.z = 1.0; }\n";
        for (int k = 0; k < 100; ++k) body += "    if (v.x > float(o[" + std::to_string(k) + "])) { v.y += v.x; o[" + std::to_string(k) + "] = i; }\n";
        const std::string src = std::string(kPrelude) +
                                "kernel void k(threadgroup float4* a [[threadgroup(0)]], device uint* o [[buffer(1)]], "
                                "uint i [[thread_index_in_threadgroup]]) {\n    a[i] = float4(i);\n"
                                "    threadgroup_barrier(mem_flags::mem_threadgroup);\n" + body +
                                "    o[i] = uint(v.y + (*a).x);\n}\n";
        EXPECT_EQ(spirv(with_switch ? "threadgroup_parameter_switch" : "threadgroup_parameter_ifs", src), "");
    }
}

TEST(MslTranslated, MethodsAndOptnone) {
    const std::string src = std::string(kPrelude) + R"(
template <typename T> struct S { T e[4]; uint n; T operator[](uint i) const thread { return i < n ? e[i] : T{}; } };
template <typename T> [[clang::optnone]] T high(T a, T b) { return mulhi(a, b); }
kernel void k(device float4* a [[buffer(0)]], device uint* o [[buffer(1)]]) {
    S<float4> s;
    s.n = 3u;
    for (uint i = 0u; i < 4u; i++) s.e[i] = a[i];
    a[0] = s[o[2]];
    o[0] = high(o[0], o[1]);
}
)";
    EXPECT_EQ(spirv("methods_and_optnone", src), "");
}

TEST(MslTranslated, HalfMatricesAndFloatAtomics) {
    const std::string src = std::string(kPrelude) + R"(
kernel void k(device half* a [[buffer(0)]], device atomic_float* s [[buffer(1)]]) {
    simdgroup_half8x8 m;
    simdgroup_load(m, a, 8);
    m = m * m;
    simdgroup_store(m, a, 8);
    atomic_fetch_add_explicit(s, 1.0f, memory_order_relaxed);
}
)";
    EXPECT_EQ(spirv("half_matrices", src), "");
    const std::string wide = std::string(kPrelude) + R"(
kernel void k(texture2d<ulong, access::read_write> t [[texture(0)]], uint2 p [[thread_position_in_grid]]) { t.atomic_max(p, ulong4(7ul)); }
)";
    EXPECT_EQ(spirv("wide_texture_atomics", wide), "");
}

TEST(MslTranslated, BarycentricAndSamplePosition) {
    const std::string src = std::string(kPrelude) + R"(
struct I { float4 p [[position]]; float3 b [[barycentric_coord, center_perspective]]; float3 c [[barycentric_coord, center_no_perspective]]; };
fragment float4 f(I in [[stage_in]], uint s [[sample_id]]) { return float4(in.b + in.c, get_sample_position(s).x); }
)";
    std::vector<uint32_t> words;
    ASSERT_EQ(spirv("barycentric", src, &words), "");
    uint32_t found = 0;  // OpDecorate %x BuiltIn BaryCoordKHR / BaryCoordNoPerspKHR
    for (size_t i = 5; i < words.size() && (words[i] >> 16) != 0; i += words[i] >> 16) {
        if (words[i] == (4u << 16 | 71u) && words[i + 2] == 11u && (words[i + 3] == 5286u || words[i + 3] == 5287u)) ++found;
    }
    EXPECT_EQ(found, 2u);
}

TEST(MslTranslated, RayTracingIsRefused) {
    const std::string src = std::string(kPrelude) + R"(
#include <metal_raytracing>
using namespace metal::raytracing;
kernel void k(device float* o [[buffer(0)]]) { raytracing::intersection_query<raytracing::instancing, raytracing::triangle_data> q; o[0] = 1.0; }
)";
    EXPECT_NE(spirv("refused", src).find("ray tracing is not supported in Metal source"), std::string::npos);
    // The namespace alone asks for nothing.
    EXPECT_EQ(spirv("raytracing_namespace", std::string(kPrelude) + "using namespace metal::raytracing;\nkernel void k(device float* o [[buffer(0)]]) { o[0] = 1.0; }\n"), "");
}

TEST(MslSpirvCross, WhatStaysRefused) {
    const auto k = [](const std::string& body) {
        return spirv("refused", std::string(kPrelude) + "kernel void k(device uint* o [[buffer(0)]]) {\n" + body + "\n}\n");
    };
    EXPECT_NE(k("float x = 1.0; o[0] = uint((&x.x)[1]);"), "");
    EXPECT_EQ(k("threadgroup uint t[2]; t[0] = 1u; threadgroup uchar* p = (threadgroup uchar*)&t[0]; o[0] = p[1];"), "");
    EXPECT_NE(k("o[0] = simd_sum(true);"), "");
    EXPECT_NE(spirv("refused", std::string(kPrelude) + "typedef uint pair[2];\nkernel void k(device uint* o [[buffer(0)]]) { pair p; o[0] = p[0]; }\n"), "");
}

// `template<typename T, size_t Num> struct spvUnsafeArray` with `T elements[Num ? Num : 1]` and member operator[]
// overloads: what SPIRV-Cross emits for arrays passed by reference to helper functions (Factorio's compress, shimmer
// and territory shaders). The size_t template parameter was refused before this (msl_parser.cpp).
TEST(MslCompile, SizeTTemplateParameterArrayWrapper) {
    const std::string src = std::string(kPrelude) + R"(
template<typename T, size_t Num>
struct spvUnsafeArray
{
    T elements[Num ? Num : 1];
    thread T& operator [] (size_t pos) thread { return elements[pos]; }
    constexpr const thread T& operator [] (size_t pos) const thread { return elements[pos]; }
    device T& operator [] (size_t pos) device { return elements[pos]; }
    constexpr const device T& operator [] (size_t pos) const device { return elements[pos]; }
    constexpr const constant T& operator [] (size_t pos) const constant { return elements[pos]; }
    threadgroup T& operator [] (size_t pos) threadgroup { return elements[pos]; }
    constexpr const threadgroup T& operator [] (size_t pos) const threadgroup { return elements[pos]; }
    constexpr constant T& operator [] (size_t pos) constant { return elements[pos]; }
};
struct params { int offset; };
static inline void fetchBlock(thread float4& coord, constant params& _43, constant float* tex,
                              thread spvUnsafeArray<float, 16>& blockAlpha) {
    int2 baseCoord = (int2(4) * int2(coord.xy)) + _43.offset;
    for (int by = 0; by < 4; by++) {
        for (int bx = 0; bx < 4; bx++) {
            int2 p = baseCoord + int2(bx, by);
            blockAlpha[by * 4 + bx] = tex[(p.y & 15) * 16 + (p.x & 15)];
        }
    }
}
static inline uint packAlpha(thread const float& minAlpha, thread const float& maxAlpha,
                             thread spvUnsafeArray<float, 16>& blockAlpha) {
    float mid = (maxAlpha - minAlpha) / 14.0;
    uint bits = 0u;
    for (int i = 0; i < 16; i++) bits |= (blockAlpha[i] > mid ? 1u : 0u) << uint(i);
    return bits;
}
struct main0_out { float4 fragColor [[color(0)]]; };
fragment main0_out main0(constant params& _43 [[buffer(0)]], constant float* tex [[buffer(1)]],
                         float4 gl_FragCoord [[position]]) {
    main0_out out = {};
    spvUnsafeArray<float, 16> blockAlpha;
    fetchBlock(gl_FragCoord, _43, tex, blockAlpha);
    float minAlpha = blockAlpha[0];
    float maxAlpha = blockAlpha[0];
    for (int i = 1; i < 16; i++) {
        minAlpha = fast::min(minAlpha, blockAlpha[i]);
        maxAlpha = fast::max(maxAlpha, blockAlpha[i]);
    }
    uint packed = packAlpha(minAlpha, maxAlpha, blockAlpha);
    out.fragColor = float4(minAlpha, maxAlpha, float(packed & 15u), 1.0);
    return out;
}
)";
    EXPECT_EQ(spirv("size_t_template", src), "");
}

// A helper that returns a matrix (saturationMatrix in Factorio's post-processing shaders), used straight in a
// multiplication. A matrix comes back in memory like a struct (MType::Array with mat, msl_to_air.cpp).
TEST(MslCompile, HelperReturningMatrix) {
    const std::string src = std::string(kPrelude) + R"(
static inline float3x3 saturationMatrix(thread const float& saturation) {
    float oneMinusSat = 1.0 - saturation;
    float3 red = float3(0.3086 * oneMinusSat);
    red.x += saturation;
    float3 green = float3(0.6094 * oneMinusSat);
    green.y += saturation;
    float3 blue = float3(0.0820 * oneMinusSat);
    blue.z += saturation;
    return float3x3(float3(red), float3(green), float3(blue));
}
struct main0_out { float4 fragColor [[color(0)]]; };
struct main0_in { float2 vUV [[user(locn0)]]; };
fragment main0_out main0(main0_in in [[stage_in]], constant float& amount [[buffer(0)]]) {
    main0_out out = {};
    float3 color = float3(in.vUV, 1.0);
    if (amount != 1.0) {
        float param = amount;
        float3 adjusted = saturationMatrix(param) * color;
        color.x = adjusted.x;
        color.y = adjusted.y;
        color.z = adjusted.z;
    }
    out.fragColor = float4(color, 1.0);
    return out;
}
)";
    EXPECT_EQ(spirv("matrix_helper_return", src), "");
}

// ---- arrays of arrays, cube textures written by a kernel (their values: exec/arrays_exec.metal) ----

TEST(MslArrays, OneArrayInEveryNotation) {
    const auto kernel = [](const std::string& member, const std::string& argument, const std::string& local) {
        std::vector<uint32_t> words;
        const std::string src = std::string(kPrelude) + "struct S { uint n; " + member + "; };\n" +
            "kernel void k(constant S& s [[buffer(0)]], " + argument + " [[buffer(1)]], device float* o [[buffer(2)]],\n"
            "              uint i [[thread_position_in_grid]]) {\n    " + local + ";\n    v[1][2] = b[i][1];\n"
            "    o[i] = s.a[1][i] + b[1][2] + v[i][2];\n}\n";
        EXPECT_EQ(spirv("array_notations", src, &words), "") << src;
        return words;
    };
    const auto plain = kernel("float a[2][3]", "constant float b[2][3]", "float v[2][3] = {{1, 2, 3}, {4, 5, 6}}");
    EXPECT_EQ(kernel("array<array<float, 3>, 2> a", "constant array<array<float, 3>, 2>& b", "float v[][3] = {{1, 2, 3}, {4, 5, 6}}"), plain);
    EXPECT_EQ(kernel("metal::array<float, 3> a[2]", "constant float b[][3]", "array<float, 3> v[2] = {{1, 2, 3}, {4, 5, 6}}"), plain);
    EXPECT_NE(kernel("float a[3][2]", "constant float b[2][3]", "float v[2][3] = {{1, 2, 3}, {4, 5, 6}}"), plain);
}

TEST(MslArrays, BoundsAroundAnAttribute) {
    EXPECT_EQ(spirv("array_bounds_attribute", std::string(kPrelude) +
                    "vertex float4 v(const constant float4 a[2][3] [[buffer(0)]], const constant float4 b [[buffer(1)]] [2][3],\n"
                    "                constant float4 (&c)[2][3] [[buffer(2)]], uint i [[vertex_id]]) {\n"
                    "    return a[i][1] + b[1][i] + c[i][i]; }\n"), "");
}

TEST(MslArrays, HelpersTakeTheArrayThatFits) {
    // The bounds and the type of the elements come from the argument; another array is another function.
    const std::string head = std::string(kPrelude) + R"(
template<uint A, uint B> uint count(thread uint (&g)[A][B]) { return A * 100u + B; }
template<uint A, uint B> uint count(thread float (&g)[A][B]) { return A * 1000u + B; }
template<typename T, uint A> uint rows(constant T (&g)[A]) { return A + 50u; }
static uint last(thread array<array<uint, 4>, 3>& g) { return g[2][3]; }
static uint of(threadgroup uint* row) { return row[1]; }
static uint of(threadgroup uint g[][2], uint i) { return g[i][1]; }
)";
    std::vector<uint32_t> words;
    EXPECT_EQ(spirv("array_helpers", head + R"(
kernel void k(constant uint (&c)[5][7] [[buffer(0)]], device uint* o [[buffer(1)]], uint i [[thread_position_in_grid]]) {
    uint a[3][4] = {};
    float b[2][6] = {};
    threadgroup uint t[2][2];
    t[1][1] = i;
    o[0] = count(a);
    o[1] = count(b);
    o[2] = rows(c);
    o[3] = rows(c[1]);
    o[4] = last(a) + of(t[1]) + of(t, i);
}
)", &words), "");
    std::vector<uint32_t> constants;  // of the 32-bit OpConstants
    for (size_t i = 5; i < words.size(); i += words[i] >> 16 ? words[i] >> 16 : 1) {
        if ((words[i] & 0xFFFF) == 43 && words[i] >> 16 == 4) constants.push_back(words[i + 3]);
    }
    for (const uint32_t n : {304u, 2006u, 55u, 57u}) EXPECT_EQ(std::count(constants.begin(), constants.end(), n), 1) << n;
    const auto error = [&](const std::string& body) {
        return spirv("refused", head + "kernel void k(device uint* o [[buffer(1)]]) {\n" + body + "\n}\n");
    };
    EXPECT_NE(error("uint a[3][5]; o[0] = last(a);").find("cannot bind uint[3][5] to 'g' (uint[3][4]&)"), std::string::npos);
    EXPECT_NE(error("uint a[3]; o[0] = count(a);").find("'g' of 'count' takes another array"), std::string::npos);
}

TEST(MslArrays, LayoutAsReflected) {
    MetallibFunction fn;
    make_msl_function(std::string(kPrelude) + R"(
struct Cell { uint n; uint2 v; };
struct Table {
    uint head;
    float3 dir[2][3];
    packed_float3 tight[3][2];
    ushort small[2][3];
    float4x4 m[2][2];
    Cell cells[2][3];
    uint tail;
};
struct Set { texture2d<float> maps [[id(0)]] [2][3]; sampler smp [[id(6)]]; device uint* rows [[id(7)]] [2][2]; float k [[id(11)]]; };
kernel void k(constant Table& t [[buffer(0)]], constant Set& s [[buffer(1)]], constant float (&g)[4][8] [[buffer(2)]],
              device float4* o [[buffer(3)]], uint i [[thread_position_in_grid]]) {
    o[i] = s.maps[1][2].sample(s.smp, float2(0.5), level(0)) * s.k + float(s.rows[1][0][i] + t.tail) + g[i][1];
}
)", MslOptions{}, {"k", ShaderStage::Compute}, fn);
    std::vector<air::AirParamMeta> ps;
    std::string err;
    ASSERT_TRUE(msl_function_params(fn, ps, err)) << err;
    ASSERT_EQ(ps.size(), 4u);
    struct Want { const char* name; uint32_t offset, size, count; const char* type; };
    const auto check = [](const air::AirParamMeta& p, const std::vector<Want>& want) {
        ASSERT_EQ(p.struct_members.size(), want.size());
        for (size_t i = 0; i < want.size(); ++i) {
            const auto& m = p.struct_members[i];
            EXPECT_EQ(m.name, want[i].name);
            EXPECT_EQ(m.offset, want[i].offset) << m.name;
            EXPECT_EQ(m.size, want[i].size) << m.name;
            EXPECT_EQ(m.count, want[i].count) << m.name;
            EXPECT_EQ(m.type, want[i].type) << m.name;
        }
    };
    check(ps[0], {{"head", 0, 4, 0, "uint"}, {"dir", 16, 16, 6, "float3"}, {"tight", 112, 12, 6, "packed_float3"},
                  {"small", 184, 2, 6, "ushort"}, {"m", 208, 64, 4, "float4x4"}, {"cells", 464, 16, 6, "Cell"}, {"tail", 560, 4, 0, "uint"}});
    EXPECT_EQ(ps[0].arg_size, 576u);
    check(ps[1], {{"maps", 0, 8, 6, "texture2d<float, sample>"}, {"smp", 48, 8, 0, "sampler"}, {"rows", 56, 8, 4, "uint*"}, {"k", 88, 4, 0, "float"}});
    EXPECT_EQ(ps[2].type_name, "float[4][8]");
    EXPECT_EQ(ps[2].arg_size, 128u);
    // What the argument encoder is told: one entry for all textures of the array, their numbers one after another.
    air::AirParamMeta layout;
    ASSERT_TRUE(msl_argument_buffer_layout(fn, 1, layout, err)) << err;
    ASSERT_EQ(layout.arg_members.size(), 4u);
    EXPECT_EQ(layout.arg_members[0].count, 6u);
    EXPECT_EQ(layout.arg_members[1].id, 6u);
    EXPECT_EQ(layout.arg_members[2].count, 4u);
}

TEST(MslArrays, WhatIsRefused) {
    const auto error = [](const std::string& file, const std::string& body) {
        return spirv("refused", file + "\nkernel void k(device uint* o [[buffer(0)]]) {\n" + body + "\n}\n");
    };
    const std::string head = "using namespace metal;\n";
    EXPECT_EQ(error(head, "uint a[2][]; o[0] = a[0][0];"), "4:11: only the first bound of an array may be left out");
    EXPECT_EQ(error(head + "struct S { uint a[][2]; };", "S s; o[0] = s.a[0][0];"), "2:17: struct member array without a size");
    EXPECT_NE(error(head, "uint a[2][0]; o[0] = a[0][0];").find("array size must be positive"), std::string::npos);
    EXPECT_NE(error(head, "uint a[2][2] = {{1, 2, 3}}; o[0] = a[0][0];").find("too many initializers"), std::string::npos);
    EXPECT_NE(error(head, "uint a[2][2] = {1, 2, 3, 4, 5}; o[0] = a[0][0];").find("too many initializers"), std::string::npos);
    EXPECT_NE(error(head + "constant uint t[2][2] = {1, 2, 3, 4, 5};", "o[0] = t[1][1];").find("too many initializers"), std::string::npos);
    EXPECT_NE(error(head + "constant uint t[2][2] = {{1, 2}, {3, 4}};", "o[0] = t[1][2];").find("out of"), std::string::npos);
    EXPECT_NE(error(head, "uint a[2][2] = {{1, 2}, {3, 4}}; o[0] = a[1];"), "");
    EXPECT_NE(error(head, "uint a[][2] = {}; o[0] = 1;").find("array size must be positive"), std::string::npos);
}

TEST(MslTextures, TexelSamplersFetch) {
    const std::string head = std::string(kPrelude) + "struct I { float4 p [[ user(TEXCOORD0) ]]; uint4 q [[ user(TEXCOORD1), flat ]]; };\n";
    const std::string texel = "constexpr sampler ld(coord::pixel, address::clamp_to_zero, filter::nearest);\n";
    // {fetches, implicit samples, explicit samples, floors}
    const auto ops = [&](const char* name, const std::string& smp, const std::string& body) {
        std::vector<uint32_t> spv;
        EXPECT_EQ(spirv(name, head + smp + R"(
fragment float4 f(I i [[ stage_in ]], texture2d<float> a [[ texture(0) ]], texture2d_array<int> b [[ texture(1) ]], texture3d<uint> c [[ texture(2) ]],
                  depth2d<float> d [[ texture(3) ]], sampler s [[ sampler(0) ]]) { float4 r = 0.0; )" + body + " return r; }\n", &spv), "");
        int floors = 0;
        for (size_t at = 5; at < spv.size(); at += spv[at] >> 16) floors += (spv[at] & 0xFFFF) == 12 /* OpExtInst */ && spv[at + 4] == 8 /* Floor */;
        return std::array<int, 4>{count_op(spv, 95), count_op(spv, 87), count_op(spv, 88), floors};
    };
    using N = std::array<int, 4>;
    EXPECT_EQ(ops("ld_all", texel, "r = a.sample(ld, float2(i.q.xy), level(i.q.w)) + float4(b.sample(ld, float2(i.q.xy), i.q.z, level(i.q.w)));"
                                   "r += float4(c.sample(ld, float3(i.q.xyz), level(i.q.w))) + d.sample(ld, float2(i.q.xy));"), (N{4, 0, 0, 0}));
    EXPECT_EQ(ops("ld_fractions", texel, "r = a.sample(ld, i.p.xy, level(i.p.w)) + float4(c.sample(ld, float3(i.p.xyz), int3(1, 0, -1)));"), (N{2, 0, 0, 2}));
    // Not a texel's: a filter, repeating, a sampler of the program.
    EXPECT_EQ(ops("ld_linear", "constexpr sampler ld(coord::pixel, address::clamp_to_zero, filter::linear);\n", "r = a.sample(ld, i.p.xy, level(0));"), (N{0, 0, 1, 0}));
    EXPECT_EQ(ops("ld_edge", "constexpr sampler ld(coord::pixel, address::clamp_to_edge, filter::nearest);\n", "r = a.sample(ld, i.p.xy, level(0));"), (N{0, 0, 1, 0}));
    EXPECT_EQ(ops("integers", texel, "r = float4(c.sample(s, i.p.xyz)) + float4(b.sample(s, i.p.xy, 1u, level(2)));"), (N{0, 1, 1, 0}));
}

TEST(MslCompile, AttributesAfterTheStageWord) {
    const std::string body = " float4 f(float4 p [[ position ]], device uint* o [[ buffer(0) ]]) { o[0] = 1; return p; }\n";
    for (const char* before : {"fragment [[early_fragment_tests]]", "[[early_fragment_tests]] fragment"}) {
        air::AirModule m;
        ASSERT_EQ(compile_air(std::string(kPrelude) + before + body, m), "") << before;
        EXPECT_TRUE(m.early_fragment_tests) << before;
    }
    air::AirModule plain;
    ASSERT_EQ(compile_air(std::string(kPrelude) + "fragment" + body, plain), "");
    EXPECT_FALSE(plain.early_fragment_tests);
}

TEST(MslTextures, CubesAreWrittenByFace) {
    const std::string src = std::string(kPrelude) + R"(
kernel void k(texturecube<float, access::write> a [[texture(0)]], texturecube_array<half, access::write> b [[texture(1)]],
              texturecube<uint, access::read_write> c [[texture(2)]], texturecube_array<int, access::write> d [[texture(3)]],
              texturecube<float> e [[texture(4)]], depthcube_array<float> f [[texture(5)]], uint3 id [[thread_position_in_grid]]) {
    a.write(e.read(id.xy, 1u, 3u), id.xy, 4u);
    b.write(half4(0.5h), ushort2(id.xy), id.z % 6u, id.z / 6u);
    c.write(c.read(id.yx, 2u) + 1u, id.xy, 5u, 0u);
    d.write(int4(int(f.read(id.xy, 3u, 1u) * 9.0)), id.xy, 3u, 2u, 0u);
}
)";
    std::vector<uint32_t> spv;
    ASSERT_EQ(spirv("cube_writes", src, &spv), "");
    EXPECT_EQ(count_op(spv, 99 /* OpImageWrite */), 4);
    EXPECT_EQ(count_op(spv, 98 /* OpImageRead */), 1);   // of the read_write one
    EXPECT_EQ(count_op(spv, 95 /* OpImageFetch */), 2);
    air::AirModule m;
    ASSERT_EQ(compile_air(src, m), "");
    // The face and the cube are the layer of the 2D array the texture's views are.
    std::vector<std::pair<std::string, int64_t>> calls;
    for (const auto& in : m.insts) {
        if (in.rec_code != 34) continue;
        const std::string& callee = m.values[in.callee_val_idx].name;
        if (callee.find("_texture_") == std::string::npos) continue;
        const air::AirValue& layer = m.values[in.args[2]];
        calls.push_back({callee, layer.kind == air::AirValue::Const ? static_cast<int64_t>(layer.u_val) : -1});
    }
    const std::vector<std::pair<std::string, int64_t>> want = {
        {"air.read_texture_2d_array.v4f32", 1},    {"air.write_texture_2d_array.v4f32", 4}, {"air.write_texture_2d_array.v4f16", -1},
        {"air.read_texture_2d_array.u.v4i32", 2},  {"air.write_texture_2d_array.u.v4i32", 5},
        {"air.read_texture_2d_array.v4f32", 9},    {"air.write_texture_2d_array.s.v4i32", 15}};
    EXPECT_EQ(calls, want);
    const auto error = [](const std::string& type, const std::string& call) {
        return spirv("refused", std::string(kPrelude) + "kernel void k(" + type + " t [[texture(0)]], uint3 id [[thread_position_in_grid]]) { " + call + " }\n");
    };
    EXPECT_NE(error("texturecube<float, access::write>", "t.write(float4(1.0), id.xy);").find("[face,]"), std::string::npos);
    EXPECT_NE(error("texturecube<float, access::write>", "t.write(float4(1.0), id.xy, 1u, 2u);").find("mip level"), std::string::npos);
    EXPECT_NE(error("depthcube<float>", "t.write(float4(1.0), id.xy, 1u);").find("write() on this texture type is not supported"), std::string::npos);
    EXPECT_NE(error("texture1d<float, access::write>", "t.write(float4(1.0), id.x);"), "");
}

// What they compute: exec/templates_exec.metal.
TEST(MslTemplates, StagesWithAlignedMembersAndSharedNames) {
    const std::string head = std::string(kPrelude) + R"(
struct alignas(16) Corner {
    alignas(16) float4 at [[ position ]];
    alignas(16) float2 uv [[ user(uv) ]];
    alignas(16) float3 tint [[ user(tint) ]];
};
struct alignas(16) Feed { alignas(16) float2 a [[ attribute(0) ]]; alignas(16) uint b [[ attribute(1) ]]; };
namespace {
#define HELPER inline __attribute__((__always_inline__)) __attribute__((unused))
    template <typename T> struct Wide;
    template <> struct Wide<float> { using To = float4; };
    template <> struct Wide<uint2> { using To = float4; };
    template <typename T> HELPER typename Wide<T>::To wide(T v) { return typename Wide<T>::To(float2(v), 0.0, 1.0); }
    template <typename Tex> HELPER float2 texels(const float2 uv, const thread Tex& tex) {
        const float2 size {float(tex.get_width()), float(tex.get_height())};
        const float levels (tex.get_num_mip_levels());
        return clamp(uv * size, 0.0f, levels);
    }
    HELPER float max(const half a, const float b) { return ::max(float(a), b); }
}
struct Clipped { float4 at [[ position ]]; float distance [[ clip_distance ]] [3]; float2 uv [[ user(uv) ]]; };
constexpr sampler kNear(coord::pixel, s_address::clamp_to_zero, t_address::repeat, filter::nearest, compare_func::less);
)";
    const std::string vertex = head + R"(
vertex Corner v(Feed in [[ stage_in ]], constant float4x4& m [[ buffer(0) ]]) {
    Corner out;
    out.at = m * float4(in.a, float(in.b), 1.0);
    out.uv = in.a;
    out.tint = float3(max(1.0h, in.a.x));
    return out;
}
)";
    air::AirModule m;
    ASSERT_EQ(compile_air(vertex, m), "");
    EXPECT_EQ(m.output_meta.size(), 3u);  // nothing for the bytes between the members
    EXPECT_EQ(m.param_meta.size(), 3u);
    EXPECT_EQ(spirv("aligned_vertex", vertex), "");
    EXPECT_EQ(spirv("aligned_fragment", head + R"(
fragment float4 f(Corner in [[ stage_in ]], depth2d<float> d [[ texture(0) ]], texture2d<uint> t [[ texture(1) ]]) {
    const Corner copy(in);
    return float4(texels(copy.uv, d), texels(in.uv, t)) + wide(d.sample(kNear, in.at.xy)) + wide(t.read(uint2(in.uv)).xy) + float4(copy.tint, 0.0);
}
)"), "");
    EXPECT_EQ(spirv("clip_array_vertex", head + R"(
vertex Clipped c(uint id [[ vertex_id ]]) {
    Clipped out;
    out.at = float4(id);
    for (int i = 0; i < 3; ++i) out.distance[i] = float(id) - float(i);
    out.uv = float2(sizeof(Feed), sizeof(out.uv));
    return out;
}
)"), "");
}

TEST(MslTemplates, WhatIsRefused) {
    const auto error = [](const std::string& file, const std::string& body) {
        return spirv("refused", "using namespace metal;\n" + file + "\nkernel void k(device uint* o [[buffer(0)]]) {\n" + body + "\n}\n");
    };
    const std::string traits = "template <typename T> struct Of; template <> struct Of<uint> { typedef uint2 Pair; enum { kN = 2 }; };";
    EXPECT_EQ(error(traits, "o[0] = Of<uint>::kN;"), "");
    EXPECT_EQ(error(traits, "o[0] = Of<int>::kN;"), "4:17: 'Of<int>' is not defined");
    EXPECT_EQ(error(traits, "o[0] = Of<uint>::kM;"), "4:18: 'Of<uint>::kM' is not defined");
    EXPECT_NE(error(traits, "Of<uint> v;").find("4:1: an object of 'Of'"), std::string::npos);
    EXPECT_EQ(error(traits, "Of<uint, 2>::Pair p;"), "4:14: too many template arguments");
    EXPECT_EQ(error(traits + " template <typename T> typename Of<T>::Pair two(T v) { return typename Of<T>::Pair(v, v); }", "o[0] = two(1u).x;"), "");
    EXPECT_EQ(error(traits + " template <typename T> typename Of<T>::Pear two(T v) { return typename Of<T>::Pear(v, v); }", "o[0] = two(1u).x;"),
              "2:142: 'Of<uint>::Pear' is not defined");
    EXPECT_NE(error("template <uint N> struct Up { enum { kN = Up<N + 1>::kN }; };", "o[0] = Up<0>::kN;").find("nested too deeply"), std::string::npos);

    const std::string sum = "class Sum { uint n; device uint* const at; public: Sum(device uint* p) : n(0), at(p) {} void add(uint v) { n += v; at[0] = n; } };";
    EXPECT_EQ(error(sum, "Sum s(o); s.add(3); s.add(4);"), "");
    EXPECT_EQ(error(sum, "Sum s(o, 1);"), "4:5: the constructor of Sum takes 1 argument(s)");
    EXPECT_EQ(error(sum, "Sum s(o); Sum t = s;"), "4:11: class Sum: only a local variable made with its constructor is supported");
    EXPECT_NE(error(sum, "Sum s(o); o[1] = s.m;").find("no member 'm' in Sum"), std::string::npos);
    EXPECT_NE(error("class Next { device uint* at; Next(device uint* p) : at(p) {} void put(uint v) { *at++ = v; } };", "Next n(o); n.put(1);")
                  .find("changes the pointer 'at'"), std::string::npos);
    EXPECT_NE(error("static uint first(uint v[]) { return v[0]; }", "uint a[2] = {1, 2}; o[0] = first(a);").find("array parameter without a size"), std::string::npos);
    EXPECT_NE(error("struct S { alignas(12) uint a; };", "S s; s.a = 1; o[0] = s.a;").find("alignas(12)"), std::string::npos);
    EXPECT_NE(error("", "o[0] = sizeof(nothing);").find("nothing"), std::string::npos);
    EXPECT_NE(error("", "float2 v(1.0, 2.0, 3.0); o[0] = uint(v.x);"), "");
}
