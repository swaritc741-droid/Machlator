// MSL -> AirModule (msl_to_air.hpp).
//
// The module has the shape decode_air_module gives a function compiled by Apple's compiler at -O0, so the lowering
// (air_lower*.cpp) runs unchanged:
//   * values: the entry function (a defined Global of Function type), its parameters (Param, one per scalar /
//     vector / buffer / texture / sampler argument, [[stage_in]] structs flattened into one parameter per member),
//     constants (Const), declarations of the air.* functions called (Global, Function type, prototypes), constexpr
//     samplers (Global "__air_sampler_state.*", addrspace 2), instruction results (Inst);
//   * instructions in basic blocks: every local variable is an ALLOCA in the entry block, reads and writes are LOAD /
//     STORE, buffer accesses GEP + LOAD from the pointer parameter (Metal layout: air_layout.cpp, a float3 takes 16
//     bytes), swizzles are SHUFFLEVEC / EXTRACTELT / INSERTELT, operators BINOP / CMP2 / CAST / VSELECT / UNOP,
//     standard library and texture functions CALLs of the air.* intrinsics with the argument lists the lowering
//     reads (air_lower_builtins.cpp, air_lower_textures.cpp);
//   * parameter / output metadata as air_decode.cpp derives it from !air.vertex / !air.fragment.
// The control flow is structured (if / while / do / for / switch with break / continue / return); code after a
// break / continue / return is compiled into a block nothing branches to, and unreachable blocks are dropped at the end.

#include "msl_to_air.hpp"

#include <pthread.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "../../core/logger.hpp"
#include "../../core/plain_float_mode.hpp"
#include "constexpr_sampler.hpp"
#include "msl_lexer.hpp"
#include "msl_parser.hpp"
#include "msl_preprocess.hpp"
#include "small_vec.hpp"

namespace machlator::gfx::metal::msl {

std::string varying_link_name(const std::string& user_name) {
    // [[user(generated_X)]]: the name Apple's compiler gives a varying without [[user()]], "generated(X)" with X the mangled
    // member, so that a fragment function from source meets a metallib's vertex function.
    if (user_name.rfind("generated_", 0) == 0) return "generated(" + user_name.substr(10) + ")";
    size_t d = user_name.size();
    while (d > 0 && user_name[d - 1] >= '0' && user_name[d - 1] <= '9') --d;
    if (d == user_name.size() || user_name.size() - d > 3) return user_name;
    const std::string base = user_name.substr(0, d);
    const uint32_t n = static_cast<uint32_t>(std::stoul(user_name.substr(d)));
    // Locations 0..30 (air_lower.hpp varying_location knows locn0..locn30); both stages are compiled here, so the
    // vertex output and the fragment input of one semantic meet at one Location.
    // Shader graph shaders (URP / HDRP "PackedVaryings") name every varying INTERPn and the instance index
    // CUSTOM_INSTANCE_ID0, HDRP's motion vector pass adds the two unjittered clip positions (two spellings, by
    // version). Names from the 0.2.32 logs of Combat Master, Death Must Die, Dredge and Saleblazers: INTERP0..12 there.
    // INTERPn shares 0..19 with TEXCOORDn / COLORn (a shader has one naming scheme; a clash is caught and logged by
    // the lowering). Any other name (TEXCOORD14 and up, a shader author's own semantic) keeps its name: the lowering
    // derives its Location from the name alone (assign_varying_locations).
    uint32_t loc = UINT32_MAX;
    if (base == "TEXCOORD" && n < 14) loc = n;
    if (base == "INTERP" && n < 20) loc = n;
    if (base == "COLOR" && n < 4) loc = 14 + n;
    if (base == "NORMAL" && n == 0) loc = 18;
    if ((base == "SV_InstanceID" || base == "CUSTOM_INSTANCE_ID") && n == 0) loc = 19;
    if (base == "TANGENT" && n == 0) loc = 20;
    if ((base == "CLIP_POSITION_NO_JITTER" || base == "POSITION_CS_NO_JITTER") && n == 0) loc = 21;
    if ((base == "PREVIOUS_CLIP_POSITION_NO_JITTER" || base == "PREV_POSITION_CS_NO_JITTER") && n == 0) loc = 22;
    return loc == UINT32_MAX ? user_name : "locn" + std::to_string(loc);
}

namespace {

using air::AirInst;
using air::AirModule;
using air::AirOutputMeta;
using air::AirParamMeta;
using air::AirType;
using air::AirValue;

struct CompileError {
    SrcLoc loc;
    std::string msg;
};

[[noreturn]] void fail(SrcLoc l, const std::string& m) { throw CompileError{l, m}; }

std::string loc_str(SrcLoc l) { return std::to_string(l.line) + ":" + std::to_string(l.col); }

// Runs f on a thread with a stack of its own and waits for it. The parser and the compiler call themselves once or twice for every
// level of a source, 2 to 5 KiB each: a sum of 450 terms filled the 1 MiB stack of a game's thread. Only the pages used take memory.
constexpr size_t kDeepStack = 64u << 20;
constexpr unsigned kMaxCompileNesting = 3 * kMaxNesting;  // a chain within a chain; about half of that stack
thread_local bool t_deep_stack = false;  // this thread is such a one
void on_deep_stack(const std::function<void()>& f) {
    if (t_deep_stack) return f();
    pthread_attr_t attr;
    pthread_t thread;
    bool own = pthread_attr_init(&attr) == 0;
    if (own) {
        own = pthread_attr_setstacksize(&attr, kDeepStack) == 0 &&
              pthread_create(&thread, &attr, [](void* p) -> void* {
                  t_deep_stack = true;
                  (*static_cast<const std::function<void()>*>(p))();
                  return nullptr;
              }, const_cast<std::function<void()>*>(&f)) == 0;
        pthread_attr_destroy(&attr);
    }
    if (own) pthread_join(thread, nullptr);
    else f();  // no memory for a thread: as deep as this one goes
}

// Whether the identifier `name` appears in an expression / statement (a parameter the body never names).
bool expr_names(const Expr& e, const std::string& name) {
    if (e.kind == Expr::Ident && e.name == name) return true;
    for (const auto& k : e.kids) {
        if (k && expr_names(*k, name)) return true;
    }
    return false;
}
bool stmt_names(const Stmt& s, const std::string& name) {
    if (s.cond && expr_names(*s.cond, name)) return true;
    if (s.expr && expr_names(*s.expr, name)) return true;
    if (s.init && stmt_names(*s.init, name)) return true;
    for (const auto& b : s.body) {
        if (b && stmt_names(*b, name)) return true;
    }
    for (const auto& d : s.decls) {
        if (d.init && expr_names(*d.init, name)) return true;
        for (const auto& b : d.bounds) {
            if (b && expr_names(*b, name)) return true;
        }
        for (const auto& a : d.ctor_args) {
            if (a && expr_names(*a, name)) return true;
        }
    }
    return false;
}

// Whether `name` or a part of it is assigned, stepped or handed whole to a function (which may take a reference).
bool expr_may_write(const Expr& e, const std::string& name) {
    const auto names = [&](const Expr* x) {
        while (x->kind == Expr::Member || x->kind == Expr::Index) x = x->kids[0].get();
        return x->kind == Expr::Ident && x->name == name;
    };
    if ((e.kind == Expr::Assign || e.kind == Expr::Postfix || (e.kind == Expr::Unary && (e.name == "++" || e.name == "--"))) && names(e.kids[0].get())) return true;
    if (e.kind == Expr::Call) {
        for (size_t k = 1; k < e.kids.size(); ++k) {
            if (names(e.kids[k].get())) return true;
        }
    }
    return std::any_of(e.kids.begin(), e.kids.end(), [&](const ExprP& k) { return k && expr_may_write(*k, name); });
}
bool stmt_may_write(const Stmt& s, const std::string& name) {
    if ((s.cond && expr_may_write(*s.cond, name)) || (s.expr && expr_may_write(*s.expr, name)) || (s.init && stmt_may_write(*s.init, name))) return true;
    for (const auto& d : s.decls) {
        if (d.init && expr_may_write(*d.init, name)) return true;
    }
    return std::any_of(s.body.begin(), s.body.end(), [&](const StmtP& b) { return b && stmt_may_write(*b, name); });
}

// IEEE half from float, round to nearest even.
uint16_t float_to_half_bits(float f) {
    uint32_t x = 0;
    std::memcpy(&x, &f, 4);
    const uint32_t sign = (x >> 16) & 0x8000u;
    const int32_t exp = static_cast<int32_t>((x >> 23) & 0xFF) - 127 + 15;
    uint32_t mant = x & 0x7FFFFFu;
    if (((x >> 23) & 0xFF) == 0xFF) return static_cast<uint16_t>(sign | 0x7C00u | (mant ? 0x200u : 0u));
    if (exp >= 31) return static_cast<uint16_t>(sign | 0x7C00u);
    if (exp <= 0) {
        if (exp < -10) return static_cast<uint16_t>(sign);
        mant |= 0x800000u;
        const uint32_t shift = static_cast<uint32_t>(14 - exp);
        uint32_t h = mant >> shift;
        const uint32_t rem = mant & ((1u << shift) - 1u), half = 1u << (shift - 1);
        if (rem > half || (rem == half && (h & 1u))) ++h;
        return static_cast<uint16_t>(sign | h);
    }
    uint32_t h = (static_cast<uint32_t>(exp) << 10) | (mant >> 13);
    const uint32_t rem = mant & 0x1FFFu;
    if (rem > 0x1000u || (rem == 0x1000u && (h & 1u))) ++h;
    return static_cast<uint16_t>(sign | h);
}

float half_bits_to_float(uint16_t h) {
    const int e = (h >> 10) & 31, m = h & 1023;
    const float v = e == 31 ? (m ? std::numeric_limits<float>::quiet_NaN() : std::numeric_limits<float>::infinity())
                            : std::ldexp(static_cast<float>(e ? m | 1024 : m), (e ? e : 1) - 25);
    return h & 0x8000 ? -v : v;
}

// The numeric constants of metal_stdlib (<metal_math>, <metal_limits>): macros there, names without a declaration here
// (a source's own #define of the same name was expanded before). False for any other name.
enum class StdConst : uint8_t { F32, F16, I32, U32 };
bool std_constant(const std::string& name, StdConst& kind, double& v) {
    struct Entry {
        const char* name;
        double v;
    };
    static constexpr double kInf = std::numeric_limits<double>::infinity();
    static const Entry kMath[] = {  // M_x_F and M_x_H
        {"M_E", 2.71828182845904523536}, {"M_LOG2E", 1.44269504088896340736}, {"M_LOG10E", 0.43429448190325182765},
        {"M_LN2", 0.69314718055994530942}, {"M_LN10", 2.30258509299404568402}, {"M_PI", 3.14159265358979323846},
        {"M_PI_2", 1.57079632679489661923}, {"M_PI_4", 0.78539816339744830962}, {"M_1_PI", 0.31830988618379067154},
        {"M_2_PI", 0.63661977236758134308}, {"M_2_SQRTPI", 1.12837916709551257390},
        {"M_SQRT2", 1.41421356237309504880}, {"M_SQRT1_2", 0.70710678118654752440}};
    static const Entry kFloat[] = {{"INFINITY", kInf}, {"HUGE_VALF", kInf}, {"MAXFLOAT", 3.4028234663852886e38},
                                   {"FLT_MAX", 3.4028234663852886e38}, {"FLT_MIN", 1.1754943508222875e-38},
                                   {"FLT_EPSILON", 1.1920928955078125e-07},
                                   {"NAN", std::numeric_limits<double>::quiet_NaN()}};
    static const Entry kHalf[] = {{"HUGE_VALH", kInf}, {"MAXHALF", 65504.0}, {"HALF_MAX", 65504.0},
                                  {"HALF_MIN", 6.103515625e-05}, {"HALF_EPSILON", 9.765625e-04}};
    static const Entry kInt[] = {{"INT_MAX", 2147483647.0}, {"INT_MIN", -2147483648.0}, {"SHRT_MAX", 32767.0},
                                 {"SHRT_MIN", -32768.0}, {"USHRT_MAX", 65535.0}, {"CHAR_MAX", 127.0},
                                 {"SCHAR_MAX", 127.0}, {"UCHAR_MAX", 255.0}, {"CHAR_BIT", 8.0}};
    const auto find = [&](const auto& table, const std::string& n, StdConst k) {
        for (const Entry& e : table) {
            if (n == e.name) {
                kind = k;
                v = e.v;
                return true;
            }
        }
        return false;
    };
    if (name.size() > 4 && name.compare(0, 2, "M_") == 0 && name[name.size() - 2] == '_') {
        const std::string base = name.substr(0, name.size() - 2);
        if (name.back() == 'F') return find(kMath, base, StdConst::F32);
        if (name.back() == 'H') return find(kMath, base, StdConst::F16);
    }
    if (name == "UINT_MAX") {
        kind = StdConst::U32;
        v = 4294967295.0;
        return true;
    }
    return find(kFloat, name, StdConst::F32) || find(kHalf, name, StdConst::F16) || find(kInt, name, StdConst::I32);
}

// A numeric literal argument of a sampler constructor (max_anisotropy(8), lod_clamp(0.0f, MAXFLOAT)).
double sampler_number(const Expr& e) {
    if (e.kind == Expr::IntLit || e.kind == Expr::BoolLit) return static_cast<double>(e.int_value);
    if (e.kind == Expr::FloatLit) return e.float_value;
    if (e.kind == Expr::Unary && (e.name == "-" || e.name == "+") && !e.kids.empty()) {
        const double v = sampler_number(*e.kids[0]);
        return e.name == "-" ? -v : v;
    }
    if (e.kind == Expr::Ident && (e.name == "MAXFLOAT" || e.name == "FLT_MAX" || e.name == "HUGE_VALF" ||
                                  e.name == "INFINITY")) {
        return 65504.0;
    }
    if (e.kind == Expr::Cast && !e.kids.empty()) return sampler_number(*e.kids[0]);
    fail(e.loc, "constexpr sampler: expected a numeric literal");
}

// `constexpr sampler s(filter::linear, address::repeat, ...)` -> the state (constexpr_sampler.hpp). An argument the
// subset does not know is a compile error, not a default.
ConstexprSampler parse_sampler_args(const Declarator& d) {
    ConstexprSampler s;
    auto pick = [](const std::string& v, std::initializer_list<const char*> names, uint32_t& out) {
        uint32_t i = 0;
        for (const char* n : names) {
            if (v == n) {
                out = i;
                return true;
            }
            ++i;
        }
        return false;
    };
    for (const auto& ap : d.ctor_args) {
        const Expr& a = *ap;
        if (a.kind == Expr::Call && !a.kids.empty() && a.kids[0]->kind == Expr::Ident) {
            const std::string& fn = a.kids[0]->name;
            if (fn == "max_anisotropy" && a.kids.size() == 2) {
                const double n = sampler_number(*a.kids[1]);
                if (n < 1 || n > 16) fail(a.loc, "constexpr sampler: max_anisotropy must be 1..16");
                s.max_anisotropy = static_cast<uint32_t>(n);
                continue;
            }
            if (fn == "lod_clamp" && a.kids.size() == 3) {
                s.lod_min = static_cast<float>(std::min(65504.0, sampler_number(*a.kids[1])));
                s.lod_max = static_cast<float>(std::min(65504.0, sampler_number(*a.kids[2])));
                if (!(s.lod_min >= 0.0f) || s.lod_max < s.lod_min) fail(a.loc, "constexpr sampler: bad lod_clamp range");
                continue;
            }
            fail(a.loc, "constexpr sampler: unknown argument '" + fn + "(...)'");
        }
        if (a.kind != Expr::Scoped) fail(a.loc, "constexpr sampler: unsupported argument");
        const size_t p = a.name.rfind("::");
        const std::string grp = p == std::string::npos ? std::string() : a.name.substr(0, p);
        const std::string val = p == std::string::npos ? a.name.str() : a.name.substr(p + 2);
        const std::string g = grp.rfind("metal::", 0) == 0 ? grp.substr(7) : grp;
        uint32_t x = 0;
        bool ok = false;
        if (g == "address" || g == "s_address" || g == "t_address" || g == "r_address") {
            ok = pick(val, {"clamp_to_zero", "clamp_to_edge", "repeat", "mirrored_repeat", "clamp_to_border"}, x);
            if (ok && (g == "address" || g == "s_address")) s.s_address = x;
            if (ok && (g == "address" || g == "t_address")) s.t_address = x;
            if (ok && (g == "address" || g == "r_address")) s.r_address = x;
        } else if (g == "filter" || g == "mag_filter" || g == "min_filter") {
            ok = pick(val, {"nearest", "linear"}, x);
            if (ok && (g == "filter" || g == "mag_filter")) s.mag_filter = x;
            if (ok && (g == "filter" || g == "min_filter")) s.min_filter = x;
        } else if (g == "mip_filter") {
            ok = pick(val, {"none", "nearest", "linear"}, x);
            if (ok) s.mip_filter = x;
        } else if (g == "coord") {
            ok = pick(val, {"normalized", "pixel"}, x);
            if (ok) s.pixel_coord = x == 1;
        } else if (g == "compare_func") {
            ok = pick(val, {"none", "less", "less_equal", "greater", "greater_equal", "equal", "not_equal", "always",
                            "never"}, x);
            if (ok) s.compare_func = x;
        } else if (g == "border_color") {
            ok = pick(val, {"transparent_black", "opaque_black", "opaque_white"}, x);
            if (ok) s.border_color = x;
        }
        if (!ok) fail(a.loc, "constexpr sampler: unknown argument '" + a.name + "'");
    }
    return s;
}

// Short / UShort / Char / UChar: 16- and 8-bit integers (AIR i16, i8). In expressions they promote to int like in C++
// (common_type). Long / ULong: 64 bits (AIR i64), also what an address is computed in.
enum class SK : uint8_t { Bool, Int, UInt, Half, Float, Short, UShort, Char, UChar, Long, ULong };
enum class TexKind : uint8_t { T1D, T2D, T2DArray, T3D, Cube, CubeArray, Depth2D, Depth2DArray, DepthCube, T2DMS, T2DMSArray,
                               Depth2DMS, DepthCubeArray, TexBuffer };

struct MType {
    // PatchCP: patch_control_point<T> (elem = T, a struct), the control points of a post-tessellation vertex
    // function's [[stage_in]]; only `cp[i]` reads it.
    // Mesh: mesh<V, P, NV, NP, topology>, the output of a mesh function; MeshGrid: mesh_grid_properties, an object
    // function's. SimdMat: simdgroup_matrix<s, 8, 8>, of which a thread holds two elements (air_lower_matrix.cpp).
    enum K : uint8_t { Void, Scalar, Vector, Array, Struct, Texture, Sampler, BufRef, BufPtr, PatchCP, Mesh, MeshGrid, SimdMat };
    K k = Void;
    SK s = SK::Float;  // Scalar / Vector element, Texture sample type
    uint32_t n = 1;    // Vector width, Array count; TexBuffer: the access operand of its reads (1 read, 3 read_write);
                       // other textures: 3 when declared read_write
    int elem = -1;     // Array element, BufRef / BufPtr pointee
    int sid = -1;      // Struct; Mesh: index into Compiler::meshes_
    TexKind tex = TexKind::T2D;
    uint32_t as = 0;   // BufRef / BufPtr: 1 device, 2 constant, 3 threadgroup, 6 object_data
    bool mat = false;  // Array: a matrix floatCxR, n columns of type elem (floatR), column-major as in Metal
    bool packed = false;  // Array: a packed_<T>N in memory, n scalars with their alignment (packed_float3: 12 bytes)
};

struct TemplateArgs {
    std::map<std::string, int> types, values;
};

struct MeshInfo {
    int vertex = -1;     // struct types
    int primitive = -1;  // -1: void
    uint32_t vertices = 0, primitives = 0;
    std::string topology;  // "triangle", "line", "point"
};

struct StructInfo {
    std::string name;
    struct Member {
        std::string name;
        int type = -1;
        const StructMember* decl = nullptr;
        bool gap() const { return name.empty(); }  // bytes `alignas` leaves free (members_of): never read, written or matched
    };
    std::vector<Member> members;
    uint32_t align = 0;  // in bytes, with `alignas`; 0 without: what its members ask for
    uint32_t air = ~0u;
    bool open = false;  // its members are being read
    bool redefined = false;  // a built-in record whose definition the source gave itself (collect_structs)
    std::string index_member;  // StructDecl::index_member: s[i] is s.index_member[i]
    const std::vector<FunctionDecl>* methods = nullptr;  // StructDecl::methods
    std::shared_ptr<const TemplateArgs> targs;           // of a struct template with methods: what they were made with
};

struct RVal {
    uint32_t v = ~0u;
    int t = -1;
};

// Memory reached from a [[buffer(n)]] `constant T&` parameter by member names and constant indices only: the
// parameter and the indices. A pointer, texture or sampler found there is loaded once, at the start of the function.
struct Root {
    uint32_t v = ~0u;  // the parameter (~0u: not such memory)
    int t = -1;        // T
    std::vector<uint32_t> path;
};

// What an expression denotes: a value, memory (a local, a buffer element), or a resource.
struct LV {
    // Opt: an option of a texture function (`level(x)`, `bias(x)`, ...) handed to a helper's parameter pack.
    // Part: 8 or 16 bits (type t) of the 32-bit threadgroup word (type base_t) at `v`, from the bit optv[0].
    // Handle: a Mesh or MeshGrid, by its parameter `v`. MatThread: thread_elements() of the SimdMat (type base_t) in the
    // variable `v`; MatLane: element optv[0] of them.
    enum K : uint8_t { RV, Mem, BufPtr, StageIn, Tex, Smp, ConstArr, VrrMap, PatchCP, Opt, Part, Handle, MatThread, MatLane };
    K k = RV;
    int t = -1;           // type of the denoted value (after the swizzle)
    uint32_t v = ~0u;     // RV: value; Mem / BufPtr: pointer; Tex / Smp: handle; PatchCP: the parameter
    uint32_t as = 0;      // Mem: 0 function memory, 1 device, 2 constant, 3 threadgroup, 6 object_data
    std::vector<uint8_t> swz;  // Mem: lanes of the vector at `v` (type base_t)
    int base_t = -1;
    int idx = -1;         // StageIn: symbol; ConstArr: global constant
    int view_t = -1;      // BufPtr: a vector type the scalar memory at `v` (type t) is read as (a pointer cast)
    // BufPtr: an 8- or 16-bit type the threadgroup words at `v` (type t) are taken as; optv[0], if there, is how many of
    // it the pointer is past `v`.
    int part_t = -1;
    uint32_t lanes = ~0u;  // RV: an element of a vector view: the pointer the view is of (to base_t); optv[0]: its first scalar
    int wrap = -1;        // Tex: the texture-wrapper struct template it was declared as (Program::wrappers)
    Root root;            // Mem
    std::string opt;      // Opt: the option's name and its arguments
    std::vector<RVal> optv;
};

struct Sym {
    // VrrMap: a rasterization_rate_map_decoder (the identity map: no rasterization rate map can exist here).
    // Pack: a function parameter pack of v arguments, each a symbol of its own named `<pack>#<k>`.
    // Field: in a member function, member `global` of the object (memory `v` of the struct type t), -1: the object itself.
    enum K : uint8_t { Var, Value, Buffer, BufPtr, StageIn, Tex, Smp, GlobalConst, VrrMap, Opt, Pack, Handle, Field };
    K k = Var;
    int t = -1;
    uint32_t v = ~0u;
    uint32_t as = 0;
    std::vector<uint32_t> members;  // StageIn: one parameter value per struct member
    int global = -1;
    bool ptr_var = false;  // BufPtr: a local pointer variable (rebound by assignments; v ~0u until the first)
    int view_t = -1;       // BufPtr: as LV::view_t
    int part_t = -1;       // BufPtr: as LV::part_t
    int decl_t = -1;       // BufPtr local pointer: the declared element type (t / view_t follow the bound memory)
    int wrap = -1;         // Tex: as LV::wrap
    Root root;             // Buffer: as LV::root
    std::string opt;       // Opt: as LV::opt, LV::optv; optv: BufPtr with part_t too
    std::vector<RVal> optv;
};

struct GlobalConst {
    std::string name;
    SrcLoc loc;
    int t = -1;
    uint32_t value = ~0u;      // Const value (scalar / vector / aggregate array)
    uint32_t alloca = ~0u;     // materialized copy (runtime-indexed arrays)
    // `constant T x [[function_constant(i)]]`: value from MslOptions::constants; without one, undefined (value 0).
    bool fc = false;
    bool fc_defined = false;
    int fc_index = -1;
    std::vector<int> fc_from;  // the function constants its initializer read (globals_ indices)
};

struct Block {
    std::vector<AirInst> insts;
    bool term = false;
    int order = -1;
    bool falls_off = false;  // end of a non-void function reached here
    SrcLoc falls_loc;
    std::string falls_name;  // the inlined helper's name; empty for the entry function
};

class Compiler {
public:
    Compiler(const Program& p, AirModule& m, const std::vector<FunctionConstantValue>& fc) : prog_(p), m_(m), fc_(fc) {}

    void compile(const FunctionDecl& f, ShaderStage stage);
    // The function constants the compiled code depends on, with or without a value.
    std::vector<FunctionConstantName> function_constants_read() const {
        std::vector<FunctionConstantName> out;
        for (int i : fc_read_) out.push_back({static_cast<uint32_t>(globals_[static_cast<size_t>(i)].fc_index), globals_[static_cast<size_t>(i)].name});
        return out;
    }
    // The argument buffer at [[buffer(index)]] of the entry point `f` (argument_buffer_meta); nothing is compiled.
    bool argument_buffer(const FunctionDecl& f, uint32_t index, AirParamMeta& out);

private:
    const Program& prog_;
    AirModule& m_;
    const std::vector<FunctionConstantValue>& fc_;  // function constant values (MslOptions::constants)

public:
    void reflect(const FunctionDecl& f, std::vector<AirParamMeta>& out);  // msl_reflection.inl

private:
    std::vector<AirParamMeta::StructMember> reflected_members(int st);
    static std::string reflected_texture(const TypeRef& r);

    Arena nodes_;  // of the calls the compiler makes itself
    Names names_;

    // ---- compiler types ----
    std::vector<MType> types_;
    Ids type_keys_;
    std::vector<StructInfo> structs_;
    std::vector<MeshInfo> meshes_;
    std::map<std::string, int> struct_ids_;
    std::deque<StructMember> builtin_members_;  // members of the built-in structs (MTL*TessellationFactorsHalf, MTL*IndirectArguments)
    std::map<std::string, int> type_alias_;  // template type parameters while a template function is inlined
    std::map<std::string, const StructDecl*> struct_templates_;  // `template <...> struct`, made where it is named
    std::map<std::string, int> value_alias_;  // template integer parameters (`template <int N>`) likewise

    int intern(const MType& t) {
        const uint32_t key[] = {static_cast<uint32_t>(t.k), static_cast<uint32_t>(t.s), t.n, static_cast<uint32_t>(t.elem),
                                static_cast<uint32_t>(t.sid), static_cast<uint32_t>(t.tex), t.as, t.mat ? 1u : 0u,
                                t.packed ? 1u : 0u};
        if (const uint32_t* id = type_keys_.find(key, std::size(key))) return static_cast<int>(*id);
        types_.push_back(t);
        const int id = static_cast<int>(types_.size() - 1);
        type_keys_.add(key, std::size(key), static_cast<uint32_t>(id));
        return id;
    }
    int t_void() { return intern(MType{}); }
    int t_scalar(SK s) {
        MType t;
        t.k = MType::Scalar;
        t.s = s;
        return intern(t);
    }
    int t_vec(SK s, uint32_t n) {
        if (n == 1) return t_scalar(s);
        MType t;
        t.k = MType::Vector;
        t.s = s;
        t.n = n;
        return intern(t);
    }
    // A packed vector as it lies in a struct or a buffer: an array of scalars, so that offsets, strides and the loads and
    // stores of its lanes are those of an array. As a value it is the plain vector (read, convert).
    int t_packed(int vec) {
        MType t;
        t.k = MType::Array;
        t.s = sk(vec);
        t.elem = t_scalar(sk(vec));
        t.n = width(vec);
        t.packed = true;
        return intern(t);
    }
    bool is_packed(int t) const { return t >= 0 && ty(t).packed; }
    int plain_of(int t) { return is_packed(t) ? t_vec(sk(t), ty(t).n) : t; }
    int t_array(int elem, uint32_t n) {
        MType t;
        t.k = MType::Array;
        t.elem = elem;
        t.n = n;
        return intern(t);
    }
    // `T x[N][M]`: N arrays of M.
    int t_array(int elem, const std::vector<ExprP>& bounds, SrcLoc l) {
        for (size_t k = bounds.size(); k-- > 0;) {
            const int64_t n = const_int(*bounds[k], "array size");
            if (n <= 0) fail(l, "array size must be positive");
            elem = t_array(elem, static_cast<uint32_t>(n));
        }
        return elem;
    }
    // An array or a struct: a matrix and a packed vector are values of one piece.
    bool is_aggregate(int t) const { return ty(t).k == MType::Struct || (ty(t).k == MType::Array && !ty(t).mat && !ty(t).packed); }
    // What an array, or one of arrays, is made of and how many it has of it; {t, 0} for anything else.
    std::pair<int, uint32_t> array_items(int t) const {
        uint32_t n = 0;
        for (; ty(t).k == MType::Array && is_aggregate(t); t = ty(t).elem) n = std::max(n, 1u) * ty(t).n;
        return {t, n};
    }
    // The types of an array's elements or of a struct's members.
    std::vector<int> element_types(int t) const {
        if (ty(t).k == MType::Array) return std::vector<int>(ty(t).n, ty(t).elem);
        std::vector<int> out;
        for (const auto& m : structs_[static_cast<size_t>(ty(t).sid)].members) out.push_back(m.type);
        return out;
    }
    bool has_gaps(int t) const {
        if (ty(t).k != MType::Struct) return false;
        const auto& ms = structs_[static_cast<size_t>(ty(t).sid)].members;
        return std::any_of(ms.begin(), ms.end(), [](const StructInfo::Member& m) { return m.gap(); });
    }
    // floatCxR / halfCxR: C columns of R lanes (an array of column vectors: same layout as Metal's matrices).
    int t_mat(SK s, uint32_t cols, uint32_t rows) {
        MType t;
        t.k = MType::Array;
        t.elem = t_vec(s, rows);
        t.n = cols;
        t.mat = true;
        return intern(t);
    }
    bool is_mat(int t) const { return t >= 0 && ty(t).k == MType::Array && ty(t).mat; }
    bool matrix_type_from_name(const std::string& n, int& out) {
        for (const auto& [b, s] : {std::pair<const char*, SK>{"float", SK::Float}, {"half", SK::Half}}) {
            const size_t bl = std::strlen(b);
            if (n.size() != bl + 3 || n.compare(0, bl, b) != 0 || n[bl + 1] != 'x') continue;
            const char c = n[bl], r = n[bl + 2];
            if (c < '2' || c > '4' || r < '2' || r > '4') return false;
            out = t_mat(s, static_cast<uint32_t>(c - '0'), static_cast<uint32_t>(r - '0'));
            return true;
        }
        return false;
    }
    int t_struct(int sid) {
        MType t;
        t.k = MType::Struct;
        t.sid = sid;
        return intern(t);
    }
    const MType& ty(int t) const { return types_[static_cast<size_t>(t)]; }
    bool is_num(int t) const { return ty(t).k == MType::Scalar || ty(t).k == MType::Vector; }
    uint32_t width(int t) const { return ty(t).k == MType::Vector ? ty(t).n : 1u; }
    SK sk(int t) const { return ty(t).s; }
    bool is_float_sk(SK s) const { return s == SK::Float || s == SK::Half; }
    bool is_int_sk(SK s) const { return s != SK::Bool && !is_float_sk(s); }
    static bool is_small_sk(SK s) { return s == SK::Short || s == SK::UShort || s == SK::Char || s == SK::UChar; }
    static bool is_wide_sk(SK s) { return s == SK::Long || s == SK::ULong; }
    static bool is_signed_sk(SK s) { return s == SK::Int || s == SK::Short || s == SK::Char || s == SK::Long; }
    static uint32_t sk_bits(SK s) {
        switch (s) {
            case SK::Bool: return 1;
            case SK::Char:
            case SK::UChar: return 8;
            case SK::Short:
            case SK::UShort:
            case SK::Half: return 16;
            case SK::Long:
            case SK::ULong: return 64;
            default: return 32;
        }
    }
    // A pointer, texture or sampler: 8 bytes in memory, a resource (not a value) in an expression.
    bool is_handle(int t) const {
        return t >= 0 && (ty(t).k == MType::BufPtr || ty(t).k == MType::Texture || ty(t).k == MType::Sampler);
    }
    bool is_ptr_t(int t) const { return t >= 0 && ty(t).k == MType::BufPtr; }
    int t_ptr(int elem, uint32_t as) {
        MType t;
        t.k = MType::BufPtr;
        t.elem = elem;
        t.as = as;
        return intern(t);
    }

    static const char* sk_name(SK s) {
        switch (s) {
            case SK::Bool: return "bool";
            case SK::Int: return "int";
            case SK::UInt: return "uint";
            case SK::Short: return "short";
            case SK::UShort: return "ushort";
            case SK::Char: return "char";
            case SK::UChar: return "uchar";
            case SK::Long: return "long";
            case SK::ULong: return "ulong";
            case SK::Half: return "half";
            default: return "float";
        }
    }
    std::string type_str(int t) const {
        const MType& x = ty(t);
        switch (x.k) {
            case MType::Void: return "void";
            case MType::Scalar: return sk_name(x.s);
            case MType::Vector: return std::string(sk_name(x.s)) + std::to_string(x.n);
            case MType::Array:
                if (x.mat) return std::string(sk_name(ty(x.elem).s)) + std::to_string(x.n) + "x" + std::to_string(ty(x.elem).n);
                if (x.packed) return std::string("packed_") + sk_name(x.s) + std::to_string(x.n);
                {
                    std::string bounds;  // float[4][8]: four arrays of eight
                    for (; ty(t).k == MType::Array && is_aggregate(t); t = ty(t).elem) bounds += "[" + std::to_string(ty(t).n) + "]";
                    return type_str(t) + bounds;
                }
            case MType::Struct: return structs_[static_cast<size_t>(x.sid)].name;
            case MType::Texture: return "texture";
            case MType::Sampler: return "sampler";
            case MType::BufRef: return type_str(x.elem) + "&";
            case MType::BufPtr: return type_str(x.elem) + "*";
            case MType::PatchCP: return "patch_control_point<" + type_str(x.elem) + ">";
            case MType::Mesh: {
                const MeshInfo& m = meshes_[static_cast<size_t>(x.sid)];
                return "mesh<" + type_str(m.vertex) + ", " + (m.primitive < 0 ? "void" : type_str(m.primitive)) + ", " +
                       std::to_string(m.vertices) + ", " + std::to_string(m.primitives) + ", " + m.topology + ">";
            }
            case MType::MeshGrid: return "mesh_grid_properties";
            case MType::SimdMat: return std::string("simdgroup_") + sk_name(x.s) + "8x8";
        }
        return "?";
    }

    // Scalar / vector type from a name ("float4", "uint", "bool3").
    bool numeric_type_from_name(const std::string& n, int& out) {
        static const std::pair<const char*, SK> kBases[] = {
            {"bool", SK::Bool},   {"int", SK::Int},      {"uint", SK::UInt},     {"half", SK::Half},
            {"float", SK::Float}, {"short", SK::Short},  {"ushort", SK::UShort},
            {"char", SK::Char},   {"uchar", SK::UChar},  {"long", SK::Long},     {"ulong", SK::ULong}};
        for (const auto& [b, s] : kBases) {
            const size_t bl = std::strlen(b);
            if (n.compare(0, bl, b) != 0) continue;
            if (n.size() == bl) {
                out = t_scalar(s);
                return true;
            }
            if (n.size() == bl + 1 && n[bl] >= '2' && n[bl] <= '4') {
                out = t_vec(s, static_cast<uint32_t>(n[bl] - '0'));
                return true;
            }
        }
        return false;
    }

    static bool tex_kind_from_name(const std::string& n, TexKind& out) {
        static const std::pair<const char*, TexKind> kTex[] = {
            {"texture1d", TexKind::T1D},            {"texture2d", TexKind::T2D},
            {"texture2d_array", TexKind::T2DArray}, {"texture3d", TexKind::T3D},
            {"texturecube", TexKind::Cube},         {"texturecube_array", TexKind::CubeArray},
            {"depth2d", TexKind::Depth2D},          {"depth2d_array", TexKind::Depth2DArray},
            {"depthcube", TexKind::DepthCube},      {"depthcube_array", TexKind::DepthCubeArray},
            {"texture2d_ms", TexKind::T2DMS},       {"texture2d_ms_array", TexKind::T2DMSArray},
            {"depth2d_ms", TexKind::Depth2DMS},
            {"texture_buffer", TexKind::TexBuffer}};
        for (const auto& [nm, k] : kTex) {
            if (n == nm) {
                out = k;
                return true;
            }
        }
        return false;
    }

    // Where the type stands decides what a packed vector is. A value of its own: the plain vector. In a struct: packed. What
    // a pointer or reference points to, or an element of threadgroup memory: packed when it is 3 wide; the others have the
    // plain vector's size there, and Civilization VI 1.4.6 reads whole buffers of packed_float4.
    enum class Place { Value, Pointee, Member };
    int resolve_type(const TypeRef& r, Place place = Place::Value) {
        if (r.is_ref || r.is_ptr) place = Place::Pointee;
        int base = -1;
        if (auto ta = type_alias_.find(r.name); ta != type_alias_.end() && r.targs.empty()) {
            base = ta->second;  // template type parameter of the function being inlined
        } else if (r.name == "void") {
            base = t_void();
        } else if (r.name == "vec") {  // vec<T, N>: T a scalar type (or a template type parameter), N 1..4
            if (r.targs.size() != 2) fail(r.loc, "vec<T, N> takes two template arguments");
            int el = -1;
            if (auto ta = type_alias_.find(r.targs[0]); ta != type_alias_.end()) {
                el = ta->second;
            } else if (!numeric_type_from_name(r.targs[0], el)) {
                fail(r.loc, "vec<" + r.targs[0] + ", ...>: not a scalar type");
            }
            if (!is_num(el) || width(el) != 1) fail(r.loc, "vec<" + r.targs[0] + ", ...>: not a scalar type");
            long n = -1;
            if (auto va = value_alias_.find(r.targs[1]); va != value_alias_.end()) {
                n = va->second;
            } else {
                char* end = nullptr;
                n = std::strtol(r.targs[1].c_str(), &end, 10);
                if (end == r.targs[1].c_str() || *end != '\0') n = -1;
            }
            if (n < 1 || n > 4) fail(r.loc, "vec<..., " + r.targs[1] + ">: the lane count must be 1..4");
            base = n == 1 ? el : t_vec(sk(el), static_cast<uint32_t>(n));
        } else if (numeric_type_from_name(r.name, base)) {
        } else if (r.name.rfind("packed_", 0) == 0 && numeric_type_from_name(r.name.substr(7), base) && width(base) > 1) {
            base = t_packed(base);
        } else if (r.name == "atomic_uint" || r.name == "atomic_int") {
            // Same storage as uint / int; Metal allows only the atomic_*_explicit functions on them (call_builtin).
            base = t_scalar(r.name == "atomic_uint" ? SK::UInt : SK::Int);
        } else if (r.name == "atomic_float") {
            base = t_scalar(SK::Float);
        } else if (auto it = struct_ids_.find(r.name); it != struct_ids_.end()) {
            base = t_struct(it->second);
        } else if (auto ts = struct_templates_.find(r.name); ts != struct_templates_.end()) {
            base = instantiate_struct(*ts->second, r);
        } else if (r.name == "mesh") {
            base = mesh_type(r);
        } else if (r.name == "mesh_grid_properties") {
            MType t;
            t.k = MType::MeshGrid;
            base = intern(t);
        } else if (r.name == "simdgroup_half8x8" || r.name == "simdgroup_float8x8") {
            base = t_simd_mat(r.name == "simdgroup_half8x8" ? SK::Half : SK::Float);
        } else if (r.name == "patch_control_point") {
            if (r.targs.size() != 1) fail(r.loc, "patch_control_point<T> takes one template argument");
            auto st = struct_ids_.find(r.targs[0]);
            if (st == struct_ids_.end()) fail(r.loc, "patch_control_point<" + r.targs[0] + ">: not a struct");
            MType t;
            t.k = MType::PatchCP;
            t.elem = t_struct(st->second);
            base = intern(t);
        } else if (r.name == "sampler") {
            MType t;
            t.k = MType::Sampler;
            base = intern(t);
        } else if (r.name.rfind("texture", 0) == 0 || r.name.rfind("depth", 0) == 0) {
            MType t;
            t.k = MType::Texture;
            if (!tex_kind_from_name(r.name, t.tex)) fail(r.loc, "texture type '" + r.name + "' is not supported");
            t.s = SK::Float;
            if (!r.targs.empty()) {
                const std::string& a = r.targs[0];
                if (auto al = type_alias_.find(a); al != type_alias_.end() && is_num(al->second) &&
                                                   width(al->second) == 1) {
                    t.s = sk(al->second);  // texture2d<T, a> inside a template, T bound
                } else if (a == "float") {
                    t.s = SK::Float;
                } else if (a == "half") {
                    t.s = SK::Half;
                } else if (a == "int") {
                    t.s = SK::Int;
                } else if (a == "uint") {
                    t.s = SK::UInt;
                } else if (a == "ulong" || a == "long") {
                    t.s = a == "ulong" ? SK::ULong : SK::Long;  // an RG32Uint / RG32Sint texture as one number a texel
                } else {
                    fail(r.loc, "texture sample type '" + a + "' is not supported");
                }
            }
            if (r.targs.size() > 1 && r.targs[1] != "access::sample" && r.targs[1] != "access::read" &&
                r.targs[1] != "access::write" && r.targs[1] != "access::read_write") {
                fail(r.loc, "texture access '" + r.targs[1] + "' is not supported");
            }
            t.n = r.targs.size() > 1 && r.targs[1] == "access::read_write" ? 3 : 1;
            base = intern(t);
        } else if (matrix_type_from_name(r.name, base)) {
        } else {
            fail(r.loc, "type '" + r.name + "' is not supported");
        }
        if (is_packed(base) && (place == Place::Value || (place == Place::Pointee && ty(base).n != 3))) base = plain_of(base);
        if (r.is_ref || r.is_ptr) {
            if (r.addrspace != "constant" && r.addrspace != "device" && r.addrspace != "threadgroup" && r.addrspace != "object_data") {
                fail(r.loc, "references / pointers are supported in the constant, device, threadgroup and object_data "
                            "address spaces only");
            }
            MType t;
            t.k = r.is_ref ? MType::BufRef : MType::BufPtr;
            t.elem = base;
            t.as = r.addrspace == "constant" ? 2u : r.addrspace == "threadgroup" ? 3u : r.addrspace == "object_data" ? 6u : 1u;
            return intern(t);
        }
        return base;
    }
    int t_simd_mat(SK s) {
        MType t;
        t.k = MType::SimdMat;
        t.s = s;
        return intern(t);
    }
    bool is_simd_mat(int t) const { return t >= 0 && ty(t).k == MType::SimdMat; }
    int mesh_type(const TypeRef& r);

    // ---- AIR types ----
    using Key = SmallVec<uint32_t, 12>;  // the first word: what it is of (AirType::Kind, ConstOf)
    Ids air_keys_;
    // The type of that key; make(type) fills in a new one, all but its kind.
    template <typename F>
    uint32_t air_intern(const Key& key, F make) {
        if (const uint32_t* id = air_keys_.find(key.data(), key.size())) return *id;
        AirType& t = m_.types.emplace_back();
        t.kind = static_cast<AirType::Kind>(key[0]);
        make(t);
        const uint32_t id = static_cast<uint32_t>(m_.types.size() - 1);
        air_keys_.add(key.data(), key.size(), id);
        return id;
    }
    uint32_t a_void() {
        return air_intern({AirType::Void}, [](AirType&) {});
    }
    uint32_t a_int(uint32_t bits) {
        return air_intern({AirType::Int, bits}, [&](AirType& t) { t.bits = bits; });
    }
    uint32_t a_float() {
        return air_intern({AirType::Float}, [](AirType& t) { t.bits = 32; });
    }
    uint32_t a_half() {
        return air_intern({AirType::Half}, [](AirType& t) { t.bits = 16; });
    }
    uint32_t a_vec(uint32_t elem, uint32_t n) {
        return air_intern({AirType::Vector, n, elem}, [&](AirType& t) {
            t.count = n;
            t.elems = {elem};
        });
    }
    uint32_t a_arr(uint32_t elem, uint32_t n) {
        return air_intern({AirType::Array, n, elem}, [&](AirType& t) {
            t.count = n;
            t.elems = {elem};
        });
    }
    uint32_t a_ptr(uint32_t as) {
        return air_intern({AirType::Pointer, as}, [&](AirType& t) {
            t.addrspace = as;
            t.is_opaque_ptr = true;
        });
    }
    uint32_t a_fn(uint32_t ret, const std::vector<uint32_t>& params) {
        Key key{AirType::Function, ret};
        key.insert(key.end(), params.begin(), params.end());
        return air_intern(key, [&](AirType& t) { t.elems.assign(key.begin() + 1, key.end()); });
    }
    std::map<std::string, uint32_t> air_structs_;  // by name
    uint32_t a_scalar(SK s) {
        switch (s) {
            case SK::Bool: return a_int(1);
            case SK::Int:
            case SK::UInt: return a_int(32);
            case SK::Short:
            case SK::UShort: return a_int(16);
            case SK::Char:
            case SK::UChar: return a_int(8);
            case SK::Long:
            case SK::ULong: return a_int(64);
            case SK::Half: return a_half();
            default: return a_float();
        }
    }
    uint32_t air_t(int t) {
        const MType x = ty(t);
        switch (x.k) {
            case MType::Void: return a_void();
            case MType::Scalar: return a_scalar(x.s);
            case MType::Vector: return a_vec(a_scalar(x.s), x.n);
            case MType::Array: return a_arr(air_t(x.elem), x.n);
            case MType::Struct: {
                StructInfo& si = structs_[static_cast<size_t>(x.sid)];
                if (si.air == ~0u) {
                    AirType st;
                    st.kind = AirType::Struct;
                    st.name = "struct." + si.name;
                    for (const auto& mb : si.members) st.elems.push_back(air_t(mb.type));
                    const auto [it, fresh] = air_structs_.try_emplace(si.name, static_cast<uint32_t>(m_.types.size()));
                    if (fresh) m_.types.push_back(std::move(st));
                    si.air = it->second;
                }
                return si.air;
            }
            case MType::Texture: return a_ptr(1);
            case MType::Sampler: return a_ptr(2);
            case MType::BufRef:
            case MType::BufPtr: return a_ptr(x.as);
            case MType::PatchCP: return a_ptr(1);  // the opaque patch_control_point_input parameter
            case MType::Mesh: return a_ptr(7);
            case MType::MeshGrid: return a_ptr(3);
            case MType::SimdMat: return a_vec(a_scalar(x.s), 64);
        }
        return a_void();
    }
    // air.* name suffix of a scalar / vector type: f32, v4f32, f16, i32, v2i1.
    std::string suffix(int t) {
        const char* s = "f32";
        switch (sk(t)) {
            case SK::Bool: s = "i1"; break;
            case SK::Int:
            case SK::UInt: s = "i32"; break;
            case SK::Short:
            case SK::UShort: s = "i16"; break;
            case SK::Char:
            case SK::UChar: s = "i8"; break;
            case SK::Long:
            case SK::ULong: s = "i64"; break;
            case SK::Half: s = "f16"; break;
            default: break;
        }
        return width(t) > 1 ? "v" + std::to_string(width(t)) + s : std::string(s);
    }

    // ---- values ----
    enum ConstOf : uint32_t { kI32, kI16, kI8, kI1, kF32, kF16, kI64, kUndef, kNull, kMask, kVec };
    Ids const_keys_;
    uint32_t add_value(AirValue&& v) {
        m_.values.push_back(std::move(v));
        return static_cast<uint32_t>(m_.values.size() - 1);
    }
    uint32_t add_value(const AirValue& v) { return add_value(AirValue(v)); }
    // The constant of that key and AIR type; make(value) fills in a new one.
    template <typename F>
    uint32_t keyed_const(const Key& key, uint32_t type, F make) {
        if (const uint32_t* id = const_keys_.find(key.data(), key.size())) return *id;
        AirValue v;
        v.kind = AirValue::Const;
        v.type_id = type;
        make(v);
        const uint32_t id = add_value(std::move(v));
        const_keys_.add(key.data(), key.size(), id);
        return id;
    }
    uint32_t c_int(ConstOf of, uint32_t type, uint64_t u, int64_t i) {
        return keyed_const({of, static_cast<uint32_t>(u), static_cast<uint32_t>(u >> 32)}, type, [&](AirValue& v) {
            v.u_val = u;
            v.i_val = i;
        });
    }
    uint32_t c_i32(uint32_t bits) { return c_int(kI32, a_int(32), bits, static_cast<int32_t>(bits)); }
    uint32_t c_i16(uint32_t bits) { return c_int(kI16, a_int(16), bits & 0xFFFFu, static_cast<int16_t>(bits)); }
    uint32_t c_i8(uint32_t bits) { return c_int(kI8, a_int(8), bits & 0xFFu, static_cast<int8_t>(bits)); }
    uint32_t c_bool(bool b) { return c_int(kI1, a_int(1), b ? 1 : 0, b ? 1 : 0); }
    uint32_t c_f32(double d) {
        const float f = static_cast<float>(d);
        uint32_t bits = 0;
        std::memcpy(&bits, &f, 4);
        return keyed_const({kF32, bits}, a_float(), [&](AirValue& v) { v.f_val = f; });
    }
    uint32_t c_f16(double d) {
        const uint16_t bits = float_to_half_bits(static_cast<float>(d));
        return keyed_const({kF16, bits}, a_half(), [&](AirValue& v) {
            v.u_val = bits;
            v.f_val = half_bits_to_float(bits);
        });
    }
    uint32_t c_i64(uint64_t x) { return c_int(kI64, a_int(64), x, static_cast<int64_t>(x)); }
    uint32_t c_undef(uint32_t air) {
        return keyed_const({kUndef, air}, air, [](AirValue& v) { v.is_undef = true; });
    }
    uint32_t c_null(uint32_t air) {
        return keyed_const({kNull, air}, air, [](AirValue& v) { v.is_null = true; });
    }
    uint32_t c_mask(const std::vector<uint32_t>& lanes) {
        Key key{kMask};
        key.insert(key.end(), lanes.begin(), lanes.end());
        return keyed_const(key, a_vec(a_int(32), static_cast<uint32_t>(lanes.size())),
                           [&](AirValue& v) { v.data_words.assign(lanes.begin(), lanes.end()); });
    }

    bool is_const(uint32_t v) const {
        return v < m_.values.size() && m_.values[v].kind == AirValue::Const && !m_.values[v].is_undef &&
               m_.values[v].ce_rec_code == 0;
    }

    struct CNum {
        double f = 0;
        int64_t i = 0;
    };
    // Numeric value of a scalar constant of kind s.
    CNum cnum(uint32_t v, SK s) const {
        const AirValue& x = m_.values[v];
        CNum r;
        if (x.is_null) return r;
        if (is_float_sk(s)) {
            r.f = x.f_val;
            // INFINITY, NaN and values past int64's range have no integer (the cast would be undefined).
            r.i = std::isfinite(r.f) && std::fabs(r.f) < 9.2e18 ? static_cast<int64_t>(r.f) : 0;
        } else if (s == SK::Int) {
            r.i = static_cast<int32_t>(static_cast<uint32_t>(x.u_val));
            r.f = static_cast<double>(r.i);
        } else if (s == SK::UInt) {
            r.i = static_cast<uint32_t>(x.u_val);
            r.f = static_cast<double>(r.i);
        } else if (s == SK::Short) {
            r.i = static_cast<int16_t>(static_cast<uint16_t>(x.u_val));
            r.f = static_cast<double>(r.i);
        } else if (s == SK::UShort) {
            r.i = static_cast<uint16_t>(x.u_val);
            r.f = static_cast<double>(r.i);
        } else if (s == SK::Char) {
            r.i = static_cast<int8_t>(static_cast<uint8_t>(x.u_val));
            r.f = static_cast<double>(r.i);
        } else if (s == SK::UChar) {
            r.i = static_cast<uint8_t>(x.u_val);
            r.f = static_cast<double>(r.i);
        } else if (is_wide_sk(s)) {  // i: the 64 bits, for a ulong too
            r.i = static_cast<int64_t>(x.u_val);
            r.f = s == SK::Long ? static_cast<double>(r.i) : static_cast<double>(x.u_val);
        } else {
            r.i = x.u_val != 0;
            r.f = static_cast<double>(r.i);
        }
        return r;
    }
    uint32_t make_scalar_const(SK s, CNum x) {
        switch (s) {
            case SK::Float: return c_f32(x.f);
            case SK::Half: return c_f16(x.f);
            case SK::Bool: return c_bool(x.i != 0);
            case SK::Short:
            case SK::UShort: return c_i16(static_cast<uint32_t>(x.i));
            case SK::Char:
            case SK::UChar: return c_i8(static_cast<uint32_t>(x.i));
            case SK::Long:
            case SK::ULong: return c_i64(static_cast<uint64_t>(x.i));
            default: return c_i32(static_cast<uint32_t>(x.i));
        }
    }
    // Scalar constant components of a scalar / vector constant.
    std::vector<uint32_t> const_comps(uint32_t v, int t) {
        const uint32_t n = width(t);
        const AirValue& x = m_.values[v];
        if (n == 1) return {v};
        if (x.is_null) return std::vector<uint32_t>(n, make_scalar_const(sk(t), CNum{}));
        return x.elems;
    }
    uint32_t make_vec_const(int t, const std::vector<uint32_t>& comps) {
        if (width(t) == 1) return comps[0];
        bool zero = true;
        for (uint32_t c : comps) {
            const AirValue& x = m_.values[c];
            zero = zero && (x.is_null || (x.u_val == 0 && x.f_val == 0.0 && !std::signbit(x.f_val)));
        }
        const uint32_t at = air_t(t);
        if (zero) return c_null(at);
        Key key{kVec, at};
        key.insert(key.end(), comps.begin(), comps.end());
        return keyed_const(key, at, [&](AirValue& v) { v.elems = comps; });
    }

    // as_type of a constant, worked out here: the bits of v's lanes, the low word first, as lanes of t (as many bits in
    // all). Unity writes the integers of a Direct3D shader's constant table so: float4(as_type<float>(0xFFFFFFFCu), ...).
    // False: a lane would be a signalling NaN, which does not keep its bits on the way through a double.
    bool bitcast_const(uint32_t v, int from, int t, uint32_t& out) {
        uint8_t bits[32] = {};
        const uint32_t from_bytes = sk_bits(sk(from)) / 8, to_bytes = sk_bits(sk(t)) / 8;
        size_t at = 0;
        for (uint32_t c : const_comps(v, from)) {
            uint64_t lane = 0;
            if (sk(from) == SK::Float) {
                const float x = static_cast<float>(cnum(c, SK::Float).f);
                uint32_t w = 0;
                std::memcpy(&w, &x, 4);
                lane = w;
            } else if (sk(from) == SK::Half) {
                lane = m_.values[c].is_null ? 0 : m_.values[c].u_val;
            } else {
                lane = static_cast<uint64_t>(cnum(c, sk(from)).i);
            }
            if (at + from_bytes > sizeof(bits)) return false;
            std::memcpy(bits + at, &lane, from_bytes);
            at += from_bytes;
        }
        std::vector<uint32_t> lanes;
        for (uint32_t k = 0; k < width(t); ++k) {
            uint64_t lane = 0;
            std::memcpy(&lane, bits + k * to_bytes, to_bytes);
            CNum x;
            x.i = static_cast<int64_t>(lane);
            if (sk(t) == SK::Float) {
                if ((lane & 0x7F800000u) == 0x7F800000u && (lane & 0x7FFFFFu) != 0 && !(lane & 0x400000u)) return false;
                const uint32_t w = static_cast<uint32_t>(lane);
                float y = 0;
                std::memcpy(&y, &w, 4);
                x.f = y;
            } else if (sk(t) == SK::Half) {
                if ((lane & 0x7C00u) == 0x7C00u && (lane & 0x3FFu) != 0) return false;  // any NaN: a half goes through a float
                x.f = half_bits_to_float(static_cast<uint16_t>(lane));
            }
            lanes.push_back(make_scalar_const(sk(t), x));
        }
        out = make_vec_const(t, lanes);
        return true;
    }

    // ---- function declarations of the air.* intrinsics ----
    std::map<std::string, uint32_t> fn_decls_;
    uint32_t declare_fn(const std::string& name, uint32_t ret, const std::vector<uint32_t>& params) {
        auto it = fn_decls_.find(name);
        if (it != fn_decls_.end()) return it->second;
        AirValue v;
        v.kind = AirValue::Global;
        v.type_id = a_fn(ret, params);
        v.name = name;
        v.init_id = 1;  // a prototype (the entry function is the one definition, init_id 0)
        const uint32_t id = add_value(std::move(v));
        fn_decls_[name] = id;
        return id;
    }

    // ---- blocks and instructions ----
    std::vector<Block> blocks_;
    uint32_t cur_ = 0;
    int next_order_ = 0;
    std::vector<AirInst> prologue_;  // allocas and their initial stores (entry block, before everything else)
    std::vector<uint32_t> prologue_vals_;
    bool const_only_ = false;
    SrcLoc cur_loc_;

    uint32_t new_block() {
        blocks_.emplace_back();
        return static_cast<uint32_t>(blocks_.size() - 1);
    }
    void place(uint32_t b) {
        if (blocks_[b].order < 0) blocks_[b].order = next_order_++;
    }
    void ensure_live_block() {
        if (blocks_[cur_].term) {  // code after break / continue / return: a block nothing branches to
            cur_ = new_block();
            place(cur_);
        }
    }
    uint32_t emit(AirInst in, uint32_t result_air, uint32_t value_air = ~0u) {
        if (const_only_) fail(cur_loc_, "not a constant expression");
        ensure_live_block();
        uint32_t vid = ~0u;
        if (result_air != ~0u) {
            AirValue v;
            v.kind = AirValue::Inst;
            v.type_id = value_air != ~0u ? value_air : result_air;
            vid = add_value(std::move(v));
        }
        in.val_idx = vid;
        blocks_[cur_].insts.push_back(std::move(in));
        return vid;
    }
    void terminate(AirInst in) {
        ensure_live_block();
        in.val_idx = ~0u;
        blocks_[cur_].insts.push_back(std::move(in));
        blocks_[cur_].term = true;
    }
    void br(uint32_t target) {
        AirInst i;
        i.rec_code = 11;
        i.args = {target};
        terminate(std::move(i));
    }
    void cond_br(uint32_t cond, uint32_t t, uint32_t f) {
        AirInst i;
        i.rec_code = 11;
        i.args = {t, f, cond};
        terminate(std::move(i));
    }
    // Continues in block b (falling through from the current one when it is still open).
    void enter(uint32_t b) {
        if (!blocks_[cur_].term) br(b);
        cur_ = b;
        place(b);
    }

    uint32_t alloca_of(int t) {
        AirInst i;
        i.rec_code = 19;
        i.explicit_type = a_ptr(0);
        AirValue v;
        v.kind = AirValue::Inst;
        v.type_id = a_ptr(0);
        v.local_alloca_elem_air_type = air_t(t);
        const uint32_t vid = add_value(std::move(v));
        i.val_idx = vid;
        prologue_.push_back(std::move(i));
        return vid;
    }
    void prologue_store(uint32_t ptr, uint32_t val) {
        AirInst i;
        i.rec_code = 44;
        i.args = {ptr, val};
        i.val_idx = ~0u;
        prologue_.push_back(std::move(i));
    }

    // The pointer, texture or sampler at `r` (Root), loaded once per function in the entry block. An argument buffer
    // (`constant spvDescriptorSetBuffer0&`) is read-only and bound for the whole call, so the load may come early.
    std::vector<AirInst> prologue_loads_;  // after prologue_
    Ids root_loads_;
    uint32_t root_load(const Root& r, int t) {
        if (const_only_) fail(cur_loc_, "not a constant expression");
        Key key{r.v};
        for (uint32_t i : r.path) key.push_back(i);
        if (const uint32_t* id = root_loads_.find(key.data(), key.size())) return *id;
        auto put = [&](AirInst i, uint32_t air) {
            AirValue v;
            v.kind = AirValue::Inst;
            v.type_id = air;
            i.val_idx = add_value(std::move(v));
            prologue_loads_.push_back(std::move(i));
            return prologue_loads_.back().val_idx;
        };
        uint32_t p = r.v;
        if (!r.path.empty()) {
            AirInst g;
            g.rec_code = 43;
            g.op_kind = 1;  // inbounds
            g.explicit_type = air_t(r.t);
            g.args.push_back(r.v);
            g.args.push_back(c_i32(0));
            for (uint32_t i : r.path) g.args.push_back(c_i32(i));
            p = put(std::move(g), air_t(r.t));
        }
        AirInst i;
        i.rec_code = 20;
        i.explicit_type = air_t(t);
        i.args = {p};
        const uint32_t id = put(std::move(i), air_t(t));
        root_loads_.add(key.data(), key.size(), id);
        return id;
    }

    uint32_t i_load(uint32_t ptr, int t) {
        AirInst i;
        i.rec_code = 20;
        i.explicit_type = air_t(t);
        i.args = {ptr};
        return emit(std::move(i), air_t(t));
    }
    void i_store(uint32_t ptr, uint32_t val) {
        AirInst i;
        i.rec_code = 44;
        i.args = {ptr, val};
        emit(std::move(i), ~0u);
    }
    uint32_t i_gep(uint32_t base, uint32_t src_air, const std::vector<uint32_t>& idx) {
        AirInst i;
        i.rec_code = 43;
        i.op_kind = 1;  // inbounds
        i.explicit_type = src_air;
        i.args.push_back(base);
        i.args.insert(i.args.end(), idx.begin(), idx.end());
        return emit(std::move(i), src_air);  // a GEP value carries its source element type (air_decode.cpp)
    }
    uint32_t i_binop(uint32_t op, uint32_t a, uint32_t b, uint32_t air, uint8_t flags = 0) {
        AirInst i;
        i.rec_code = 2;
        i.op_kind = op;
        i.binop_flags = flags;
        i.explicit_type = air;
        i.args = {a, b};
        return emit(std::move(i), air);
    }
    uint32_t i_cast(uint32_t op, uint32_t v, uint32_t to_air) {
        AirInst i;
        i.rec_code = 3;
        i.op_kind = op;
        i.explicit_type = to_air;
        i.args = {v};
        return emit(std::move(i), to_air);
    }
    uint32_t i_cmp(uint32_t pred, uint32_t a, uint32_t b, uint32_t operand_air, uint32_t result_air) {
        AirInst i;
        i.rec_code = 28;
        i.op_kind = pred;
        i.explicit_type = operand_air;
        i.args = {a, b};
        return emit(std::move(i), operand_air, result_air);
    }
    uint32_t i_select(uint32_t c, uint32_t t, uint32_t f, uint32_t air) {
        AirInst i;
        i.rec_code = 29;
        i.explicit_type = air;
        i.args = {t, f, c};
        return emit(std::move(i), air);
    }
    uint32_t i_extract(uint32_t vec, uint32_t idx_val, uint32_t elem_air) {
        AirInst i;
        i.rec_code = 6;
        i.explicit_type = elem_air;
        i.args = {vec, idx_val};
        return emit(std::move(i), elem_air);
    }
    uint32_t i_insert_at(uint32_t vec, uint32_t elt, uint32_t idx_val, uint32_t vec_air) {
        AirInst i;
        i.rec_code = 7;
        i.explicit_type = vec_air;
        i.args = {vec, elt, idx_val};
        return emit(std::move(i), vec_air);
    }
    uint32_t i_insert(uint32_t vec, uint32_t elt, uint32_t lane, uint32_t vec_air) { return i_insert_at(vec, elt, c_i32(lane), vec_air); }
    uint32_t i_shuffle(uint32_t a, uint32_t b, const std::vector<uint32_t>& lanes, uint32_t res_air) {
        AirInst i;
        i.rec_code = 8;
        i.explicit_type = res_air;
        i.args = {a, b, c_mask(lanes)};
        return emit(std::move(i), res_air);
    }
    uint32_t i_extractval(uint32_t agg, uint32_t index, uint32_t elem_air) {
        AirInst i;
        i.rec_code = 26;
        i.explicit_type = elem_air;
        i.args = {agg};
        i.indices = {index};
        return emit(std::move(i), elem_air);
    }
    // Element k of an aggregate value: of a constant one, the constant.
    uint32_t agg_elem(uint32_t agg, uint32_t k, uint32_t elem_air) {
        if (is_const(agg)) {
            if (m_.values[agg].is_null) return c_null(elem_air);
            if (k < m_.values[agg].elems.size()) return m_.values[agg].elems[k];
        }
        return i_extractval(agg, k, elem_air);
    }
    uint32_t i_insertval(uint32_t agg, uint32_t val, uint32_t index, uint32_t agg_air) {
        AirInst i;
        i.rec_code = 27;
        i.explicit_type = agg_air;
        i.args = {agg, val};
        i.indices = {index};
        return emit(std::move(i), agg_air);
    }
    // A struct / array in device or threadgroup memory is read and written member by member (scalars and vectors),
    // never as one aggregate load / store: the lowering addresses those memories by byte offsets of the Metal layout.
    uint32_t load_agg(uint32_t ptr, int t, bool bytes) {
        const MType mt = ty(t);
        if (is_num(t) && sk(t) == SK::Bool && bytes) return convert({i_load(ptr, t_vec(SK::UChar, width(t))), t_vec(SK::UChar, width(t))}, t, cur_loc_).v;
        if (mt.k != MType::Struct && mt.k != MType::Array) return i_load(ptr, t);
        const uint32_t at = air_t(t);
        const uint32_t n = mt.k == MType::Struct ? static_cast<uint32_t>(structs_[static_cast<size_t>(mt.sid)].members.size()) : mt.n;
        uint32_t agg = c_null(at);
        for (uint32_t k = 0; k < n; ++k) {
            if (mt.k == MType::Struct && structs_[static_cast<size_t>(mt.sid)].members[k].gap()) continue;
            const int et = mt.k == MType::Struct ? structs_[static_cast<size_t>(mt.sid)].members[k].type : mt.elem;
            const uint32_t p = i_gep(ptr, at, {c_i32(0), c_i32(k)});
            agg = i_insertval(agg, load_agg(p, et, bytes), k, at);
        }
        return agg;
    }
    void store_agg(uint32_t ptr, int t, uint32_t val, bool bytes) {
        const MType mt = ty(t);
        if (mt.k != MType::Struct && mt.k != MType::Array) {
            i_store(ptr, is_num(t) && sk(t) == SK::Bool && bytes ? convert({val, t}, t_vec(SK::UChar, width(t)), cur_loc_).v : val);
            return;
        }
        const uint32_t at = air_t(t);
        const uint32_t n = mt.k == MType::Struct ? static_cast<uint32_t>(structs_[static_cast<size_t>(mt.sid)].members.size()) : mt.n;
        for (uint32_t k = 0; k < n; ++k) {
            if (mt.k == MType::Struct && structs_[static_cast<size_t>(mt.sid)].members[k].gap()) continue;
            const int et = mt.k == MType::Struct ? structs_[static_cast<size_t>(mt.sid)].members[k].type : mt.elem;
            const uint32_t p = i_gep(ptr, at, {c_i32(0), c_i32(k)});
            store_agg(p, et, i_extractval(val, k, air_t(et)), bytes);
        }
    }
    uint32_t i_call(const std::string& name, uint32_t ret_air, const std::vector<uint32_t>& args) {
        std::vector<uint32_t> pt;
        for (uint32_t a : args) pt.push_back(m_.values[a].type_id);
        AirInst i;
        i.rec_code = 34;
        i.callee_val_idx = declare_fn(name, ret_air, pt);
        i.explicit_type = ret_air;
        i.args = args;
        const bool is_void = m_.types[ret_air].kind == AirType::Void;
        return emit(std::move(i), is_void ? ~0u : ret_air);
    }

    // ---- symbols ----
    std::vector<std::map<std::string, Sym>> scopes_;
    std::vector<GlobalConst> globals_;
    std::map<std::string, Sym> global_syms_;
    std::set<int> fc_read_;                    // function constants the code depends on (globals_ indices)
    std::set<std::string> fc_undefined_read_;  // undefined function constants already logged as read
    struct LoopTargets {
        uint32_t brk = 0;
        uint32_t cont = ~0u;  // ~0u: a switch (continue goes to the enclosing loop)
    };
    std::vector<LoopTargets> loops_;
    struct InlineFrame {
        uint32_t result = ~0u;  // variable of the helper's return value (~0u: void)
        uint32_t exit = 0;      // block after the inlined body
        bool auto_ret = false;  // `auto f(...)`: the first return statement gives the type (and makes `result`)
        LV res;                 // a returned pointer, texture or sampler (k RV: none yet)
    };
    std::vector<InlineFrame> inline_;  // helper functions being inlined (innermost last)
    int ret_t_ = -1;
    ShaderStage stage_ = ShaderStage::Unknown;
    bool warned_compare_level_ = false;
    bool logged_vrr_ = false;
    std::string fn_name_;

    const Sym* lookup(const std::string& n) const {
        for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
            auto f = it->find(n);
            if (f != it->end()) return &f->second;
        }
        auto g = global_syms_.find(n);
        return g != global_syms_.end() ? &g->second : nullptr;
    }
    Sym* lookup_mut(const std::string& n) {
        for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
            auto f = it->find(n);
            if (f != it->end()) return &f->second;
        }
        return nullptr;
    }
    LV pointer_value(const Expr& x, int want_elem, uint32_t want_as, SrcLoc l);
    LV pointer_operand(const Expr& x, uint32_t as, SrcLoc l);
    // p + n for a pointer LV: n elements of what p points to (of view_t when p views scalar memory as vectors).
    LV ptr_offset(LV p, const RVal& n0, bool minus, SrcLoc l) {
        if (!is_num(n0.t) || width(n0.t) != 1 || is_float_sk(sk(n0.t))) fail(l, "pointer offset of type " + type_str(n0.t));
        const SK is = is_wide_sk(sk(n0.t)) && p.as != 3 ? SK::Long : SK::Int;
        RVal n = convert(n0, t_scalar(is), l);
        if (p.view_t >= 0) n = arith("*", n, {c_i32(static_cast<int32_t>(width(p.view_t))), t_scalar(SK::Int)}, l);
        if (p.part_t >= 0) {
            n = convert(n, t_scalar(SK::UInt), l);
            const RVal at = p.optv.empty() ? RVal{c_i32(0), n.t} : p.optv[0];
            p.optv = {arith(minus ? "-" : "+", at, n, l)};
            return p;
        }
        if (minus) n = arith("-", {c_i32(0), t_scalar(SK::Int)}, n, l);
        p.v = i_gep(p.v, air_t(p.t), {n.v});
        return p;
    }
    // Pointer variables and parameters keep what LV says about the pointer.
    static void bind_pointer(Sym& s, const LV& p) {
        s.t = p.t;
        s.v = p.v;
        s.view_t = p.view_t;
        s.part_t = p.part_t;
        s.optv = p.optv;
    }
    void declare(SrcLoc l, const std::string& n, Sym s) {
        auto& sc = scopes_.back();
        if (sc.count(n)) fail(l, "redeclaration of '" + n + "'");
        sc[n] = std::move(s);
    }

    // ---- conversions ----
    // A packed vector in memory form (an array of scalars) as the plain vector, and back.
    RVal unpacked(const RVal& x) {
        if (!is_packed(x.t)) return x;
        const int vt = plain_of(x.t);
        const uint32_t n = width(vt);
        if (is_const(x.v)) {
            const AirValue& c = m_.values[x.v];
            if (c.is_null) return {c_null(air_t(vt)), vt};
            const std::vector<uint32_t> lanes = c.elems;
            if (lanes.size() == n) return {make_vec_const(vt, lanes), vt};
        }
        const uint32_t va = air_t(vt), ea = a_scalar(sk(vt));
        uint32_t v = c_undef(va);
        for (uint32_t k = 0; k < n; ++k) v = i_insert(v, i_extractval(x.v, k, ea), k, va);
        return {v, vt};
    }
    RVal as_packed(const RVal& x, int to) {
        const uint32_t at = air_t(to);
        const uint32_t n = ty(to).n;
        if (is_const(x.v)) {
            if (m_.values[x.v].is_null) return {c_null(at), to};
            const std::vector<uint32_t> lanes = const_comps(x.v, x.t);
            if (lanes.size() == n) {
                Key key{kVec, at};
                key.insert(key.end(), lanes.begin(), lanes.end());
                return {keyed_const(key, at, [&](AirValue& v) { v.elems = lanes; }), to};
            }
        }
        const uint32_t ea = a_scalar(sk(x.t));
        uint32_t agg = c_undef(at);
        for (uint32_t k = 0; k < n; ++k) agg = i_insertval(agg, i_extract(x.v, c_i32(k), ea), k, at);
        return {agg, to};
    }
    // The lanes of the packed vector at `ptr`, each loaded by itself, as a plain vector (a scalar for one lane).
    RVal load_lanes(uint32_t ptr, int t, const std::vector<uint8_t>& lanes, bool bytes) {
        const int st = t_scalar(sk(t));
        const uint32_t at = air_t(t);
        std::map<uint8_t, uint32_t> loaded;  // `.xxy` loads two
        for (uint8_t k : lanes) {
            if (!loaded.count(k)) loaded[k] = load_agg(i_gep(ptr, at, {c_i32(0), c_i32(k)}), st, bytes);
        }
        if (lanes.size() == 1) return {loaded[lanes[0]], st};
        const int vt = t_vec(sk(t), static_cast<uint32_t>(lanes.size()));
        const uint32_t va = air_t(vt);
        uint32_t v = c_undef(va);
        for (size_t i = 0; i < lanes.size(); ++i) v = i_insert(v, loaded[lanes[i]], static_cast<uint32_t>(i), va);
        return {v, vt};
    }
    // Whether the pointer `p` may stand where one to `want` is asked for. One to a 2- or 4-wide packed vector in a struct
    // becomes a view of its scalars; a cast to packed_<T>3* is such a view already.
    bool points_to(LV& p, int want) {
        if (p.part_t < 0 && p.view_t < 0 && is_packed(p.t) && plain_of(p.t) == want) {
            p.view_t = want;
            p.t = t_scalar(sk(want));
        }
        const int elem = p.part_t >= 0 ? p.part_t : p.view_t >= 0 ? p.view_t : p.t;
        return elem == want || (p.part_t < 0 && p.view_t >= 0 && is_packed(want) && plain_of(want) == p.view_t);
    }
    RVal splat(RVal s, uint32_t n) {
        const int vt = t_vec(sk(s.t), n);
        if (is_const(s.v)) return {make_vec_const(vt, std::vector<uint32_t>(n, s.v)), vt};
        const uint32_t va = air_t(vt);
        const uint32_t ins = i_insert(c_undef(va), s.v, 0, va);
        return {i_shuffle(ins, c_undef(va), std::vector<uint32_t>(n, 0), va), vt};
    }

    RVal convert(RVal x, int to, SrcLoc l) {
        if (x.t == to) return x;
        if (is_packed(x.t)) return convert(unpacked(x), to, l);
        if (is_packed(to)) return as_packed(convert(x, plain_of(to), l), to);
        if (is_ptr_t(to) && is_num(x.t) && width(x.t) == 1 && is_int_sk(sk(x.t)) && is_const(x.v) && cnum(x.v, sk(x.t)).i == 0) {
            return {c_null(air_t(to)), to};  // nullptr
        }
        if (!is_num(x.t) || !is_num(to)) {
            fail(l, "cannot convert " + type_str(x.t) + " to " + type_str(to));
        }
        const uint32_t wf = width(x.t), wt = width(to);
        if (wf == 1 && wt > 1) return splat(convert(x, t_scalar(sk(to)), l), wt);
        if (wf != wt) fail(l, "cannot convert " + type_str(x.t) + " to " + type_str(to));
        const SK a = sk(x.t), b = sk(to);
        if (a == b) return {x.v, to};
        if (is_int_sk(a) && is_int_sk(b) && sk_bits(a) == sk_bits(b)) {
            return {x.v, to};  // int <-> uint, short <-> ushort: the same bits
        }
        if (is_const(x.v)) {
            std::vector<uint32_t> out;
            for (uint32_t c : const_comps(x.v, x.t)) {
                CNum n = cnum(c, a);
                if (is_float_sk(a) && is_int_sk(b)) {
                    // Saturating, NaN gives 0.
                    const double t = std::trunc(n.f);
                    const uint32_t bits = sk_bits(b);
                    if (std::isnan(t)) {
                        n.i = 0;
                    } else if (is_signed_sk(b)) {
                        const double lim = std::ldexp(1.0, static_cast<int>(bits) - 1);
                        const int64_t top = static_cast<int64_t>((1ull << (bits - 1)) - 1);
                        n.i = t >= lim ? top : t < -lim ? -top - 1 : static_cast<int64_t>(t);
                    } else {
                        const uint64_t top = bits == 64 ? ~0ull : (1ull << bits) - 1;
                        n.i = static_cast<int64_t>(t >= std::ldexp(1.0, static_cast<int>(bits)) ? top
                                                   : t <= 0.0                                   ? 0ull
                                                                                                : static_cast<uint64_t>(t));
                    }
                } else if (b == SK::Bool) {
                    n.i = is_float_sk(a) ? (n.f != 0.0) : (n.i != 0);
                }  // to a float: cnum gives an integer's value as n.f too
                out.push_back(make_scalar_const(b, n));
            }
            return {make_vec_const(to, out), to};
        }
        const uint32_t ta = air_t(to);
        if (b == SK::Bool) {
            if (auto was = int_of_bool_.find(x.v); was != int_of_bool_.end()) return {was->second, to};
            const RVal zero = {make_vec_const(x.t, std::vector<uint32_t>(wf, make_scalar_const(a, CNum{}))), x.t};
            const uint32_t pred = is_float_sk(a) ? 14u /* UNE */ : 33u /* ICMP_NE */;
            return {i_cmp(pred, x.v, zero.v, air_t(x.t), ta), to};
        }
        uint32_t op = 0;
        if (is_float_sk(a) && is_float_sk(b)) {
            op = b == SK::Float ? 8u /* fpext */ : 7u /* fptrunc */;
        } else if (is_float_sk(a)) {
            op = is_signed_sk(b) ? 4u /* fptosi */ : 3u /* fptoui */;
        } else if (a == SK::Bool) {
            op = is_float_sk(b) ? 5u /* uitofp: true -> 1.0 */ : 1u /* zext */;
        } else if (is_int_sk(b)) {
            // Another width: truncate, or extend by the source's signedness.
            op = sk_bits(b) < sk_bits(a) ? 0u /* trunc */ : is_signed_sk(a) ? 2u /* sext */ : 1u /* zext */;
        } else {
            op = is_signed_sk(a) ? 6u /* sitofp */ : 5u /* uitofp */;
        }
        return {i_cast(op, x.v, ta), to};
    }

    // `a & b`, `a | b`, `a ^ b` and `+a` of scalar bools are ints in C++ (what an overload, a template or `auto` sees);
    // of bool vectors they are bool vectors. Used as a bool again it is the bool it was.
    std::map<uint32_t, uint32_t> int_of_bool_;
    RVal scalar_int(RVal x, SrcLoc l) {
        if (sk(x.t) != SK::Bool || width(x.t) != 1) return x;
        const RVal i = convert(x, t_scalar(SK::Int), l);
        if (!is_const(x.v)) int_of_bool_[i.v] = x.v;
        return i;
    }

    // Usual arithmetic conversions of two numeric operands: the common scalar kind and width.
    int common_type(int a, int b, SrcLoc l, bool keep_bool) {
        if (!is_num(a) || !is_num(b)) fail(l, "operands of type " + type_str(a) + " and " + type_str(b));
        // Integer promotion: short / ushort operands compute in int (C++; Metal's ushort vectors keep 16 bits, the
        // difference shows only where a 16-bit result would wrap, and these values are stored back as 16 bits).
        // Not vectors: uchar4 + uchar4 is a uchar4, and a scalar beside a vector takes the vector's element type.
        const bool va = width(a) > 1, vb = width(b) > 1;
        auto promote = [&](int t) { return is_small_sk(sk(t)) && width(t) == 1 ? SK::Int : sk(t); };
        const SK x = promote(a), y = promote(b);
        SK r;
        if (va != vb && is_int_sk(x) && is_int_sk(y)) {
            r = va ? x : y;
        } else if (va && vb && x == y) {
            r = x;
        } else if (x == SK::Float || y == SK::Float) {
            r = SK::Float;
        } else if (x == SK::Half || y == SK::Half) {
            r = SK::Half;
        } else if (keep_bool && x == SK::Bool && y == SK::Bool) {
            r = SK::Bool;
        } else if (x == SK::ULong || y == SK::ULong) {
            r = SK::ULong;
        } else if (x == SK::Long || y == SK::Long) {
            r = SK::Long;
        } else if (x == SK::UInt || y == SK::UInt) {
            r = SK::UInt;
        } else {
            r = SK::Int;
        }
        if (r == SK::Bool && !keep_bool) r = SK::Int;
        const uint32_t wa = width(a), wb = width(b);
        if (wa != wb && wa != 1 && wb != 1) {
            fail(l, "operands of type " + type_str(a) + " and " + type_str(b) + " have different widths");
        }
        return t_vec(r, std::max(wa, wb));
    }

    // An address as a ulong.
    RVal address_of(RVal p) { return {i_cast(9 /* ptrtoint */, p.v, a_int(64)), t_scalar(SK::ULong)}; }
    RVal to_bool(RVal x, SrcLoc l) {
        if (is_ptr_t(x.t)) x = address_of(x);
        if (!is_num(x.t)) fail(l, type_str(x.t) + " used as a condition");
        return convert(x, t_vec(SK::Bool, width(x.t)), l);
    }
    RVal to_scalar_bool(RVal x, SrcLoc l) {
        if (is_ptr_t(x.t)) x = address_of(x);
        if (!is_num(x.t) || width(x.t) != 1) fail(l, "condition of type " + type_str(x.t) + " (a scalar is needed)");
        return convert(x, t_scalar(SK::Bool), l);
    }

    // ---- reading and writing what an expression denotes ----
    RVal swizzle_rv(RVal v, const std::vector<uint8_t>& lanes) {
        const uint32_t n = width(v.t);
        const int rt = t_vec(sk(v.t), static_cast<uint32_t>(lanes.size()));
        if (n == 1) {  // scalar.x / scalar.xx
            return lanes.size() == 1 ? RVal{v.v, rt} : splat(v, static_cast<uint32_t>(lanes.size()));
        }
        bool identity = lanes.size() == n;
        for (size_t k = 0; k < lanes.size() && identity; ++k) identity = lanes[k] == k;
        if (identity) return {v.v, rt};
        if (is_const(v.v)) {
            const std::vector<uint32_t> cs = const_comps(v.v, v.t);
            std::vector<uint32_t> out;
            for (uint8_t k : lanes) out.push_back(cs[k]);
            return {make_vec_const(rt, out), rt};
        }
        if (lanes.size() == 1) return {i_extract(v.v, c_i32(lanes[0]), a_scalar(sk(v.t))), rt};
        std::vector<uint32_t> ls(lanes.begin(), lanes.end());
        return {i_shuffle(v.v, v.v, ls, air_t(rt)), rt};
    }

    RVal read(const LV& x, SrcLoc l) {
        switch (x.k) {
            case LV::RV: return unpacked({x.v, x.t});
            case LV::Mem: {
                if (x.swz.empty() && is_packed(x.t)) {
                    std::vector<uint8_t> all;
                    for (uint8_t k = 0; k < ty(x.t).n; ++k) all.push_back(k);
                    return load_lanes(x.v, x.t, all, x.as != 0 && x.as != 3);
                }
                if (!x.swz.empty() && is_packed(x.base_t)) return load_lanes(x.v, x.base_t, x.swz, x.as != 0 && x.as != 3);
                if (x.swz.empty() && x.as != 0) return {load_agg(x.v, x.t, x.as != 3), x.t};
                if (x.swz.empty()) return {i_load(x.v, x.t), x.t};
                const RVal base = {x.as != 0 ? load_agg(x.v, x.base_t, x.as != 3) : i_load(x.v, x.base_t), x.base_t};
                return swizzle_rv(base, x.swz);
            }
            case LV::ConstArr: {
                const GlobalConst& g = globals_[static_cast<size_t>(x.idx)];
                return {g.value, g.t};
            }
            case LV::StageIn: {
                // The whole [[stage_in]] struct as a value (HLSLcc's hull kernel hands it to the vertex function it
                // runs per control point): built from its members.
                const Sym* s = stage_in_sym(x.idx);
                const StructInfo& si = structs_[static_cast<size_t>(ty(x.t).sid)];
                const uint32_t at = air_t(x.t);
                uint32_t agg = c_null(at);
                for (size_t i = 0; i < si.members.size() && s != nullptr; ++i) {
                    if (si.members[i].gap()) continue;
                    if (!is_num(si.members[i].type)) fail(l, "stage_in member '" + si.members[i].name + "' is not a value");
                    agg = i_insertval(agg, s->members[i], static_cast<uint32_t>(i), at);
                }
                return {agg, x.t};
            }
            case LV::BufPtr:
                if (x.view_t < 0 && x.part_t < 0) return {x.v, t_ptr(x.t, x.as)};
                break;
            case LV::Part: {
                const RVal word{i_load(x.v, x.base_t), x.base_t};
                const RVal bits = arith(">>", convert(word, t_scalar(SK::UInt), l), x.optv[0], l);
                if (sk(x.t) != SK::Half) return convert(bits, x.t, l);
                return {i_cast(11 /* bitcast */, convert(bits, t_scalar(SK::UShort), l).v, air_t(x.t)), x.t};
            }
            case LV::MatLane: return {i_extract(i_load(x.v, x.base_t), x.optv[0].v, a_scalar(sk(x.t))), x.t};
            case LV::Handle: fail(l, "a " + type_str(x.t) + " is not a value");
            case LV::MatThread: fail(l, "thread_elements() takes an index: [0] or [1]");
            case LV::Opt: fail(l, x.opt + "() outside a texture function call");
            default: break;
        }
        fail(l, "a " + std::string(x.k == LV::Tex ? "texture" : x.k == LV::Smp ? "sampler" : "buffer / stage_in") +
                    " is not a value here");
    }

    void write(const LV& x, RVal val, SrcLoc l) {
        if (x.k == LV::Part) {
            // The other bytes of the word may be written by other threads at the same time: clear these, then set them.
            const int u = t_scalar(SK::UInt);
            const RVal mask{c_i32((1u << sk_bits(sk(x.t))) - 1u), u};
            val = convert(val, x.t, l);
            if (sk(x.t) == SK::Half) val = {i_cast(11 /* bitcast */, val.v, a_scalar(SK::UShort)), t_scalar(SK::UShort)};
            const RVal bits = arith("<<", arith("&", convert(val, u, l), mask, l), x.optv[0], l);
            const RVal keep = arith("^", arith("<<", mask, x.optv[0], l), {c_i32(0xFFFFFFFFu), u}, l);
            i_call("air.atomic.local.and.u.i32", air_t(u), {x.v, keep.v, c_i32(0), c_i32(2), c_bool(true)});
            i_call("air.atomic.local.or.u.i32", air_t(u), {x.v, bits.v, c_i32(0), c_i32(2), c_bool(true)});
            return;
        }
        if (x.k == LV::MatLane) {
            const uint32_t mt = air_t(x.base_t);
            i_store(x.v, i_insert_at(i_load(x.v, x.base_t), convert(val, x.t, l).v, x.optv[0].v, mt));
            return;
        }
        if (x.k == LV::RV && x.lanes != ~0u && x.as != 2) {  // `((device uint4*)words)[i] = v`
            val = convert(val, x.t, l);
            const int s = t_scalar(sk(x.t));
            for (uint8_t c = 0; c < width(x.t); ++c) {
                LV one;
                one.k = LV::Mem;
                one.t = x.base_t;
                one.as = x.as;
                one.v = i_gep(x.lanes, air_t(x.base_t), {arith("+", x.optv[0], {c_i32(c), t_scalar(SK::Int)}, l).v});
                write(one, {i_extract(val.v, c_i32(c), a_scalar(sk(x.t))), s}, l);
            }
            return;
        }
        if (x.k != LV::Mem) fail(l, "expression is not assignable");
        // Device memory is writable in every stage (Unity's compute shaders write their output buffers, some of its
        // fragment shaders append to RWStructuredBuffers: fragmentStoresAndAtomics); the `const device` pointers
        // Metal's front end rejects writes through are not tracked here.
        if (x.as == 2) fail(l, "assignment to constant memory");
        val = convert(val, x.t, l);
        const bool bytes = x.as == 1 || x.as == 6;
        if (x.swz.empty()) {
            if (bytes || (is_packed(x.t) && x.as != 0)) store_agg(x.v, x.t, val.v, bytes);
            else i_store(x.v, val.v);
            return;
        }
        std::set<uint8_t> seen;
        for (uint8_t k : x.swz) {
            if (!seen.insert(k).second) fail(l, "swizzle with a repeated component is not assignable");
        }
        if (is_packed(x.base_t)) {  // only the lanes named: nothing else is written
            const int st = t_scalar(sk(x.base_t));
            const uint32_t at = air_t(x.base_t);
            for (size_t k = 0; k < x.swz.size(); ++k) {
                const uint32_t one = x.swz.size() == 1 ? val.v
                                     : is_const(val.v) ? const_comps(val.v, val.t)[k]
                                                       : i_extract(val.v, c_i32(static_cast<uint32_t>(k)), a_scalar(sk(st)));
                store_agg(i_gep(x.v, at, {c_i32(0), c_i32(x.swz[k])}), st, one, bytes);
            }
            return;
        }
        const uint32_t n = width(x.base_t);
        bool full = x.swz.size() == n;
        for (size_t k = 0; k < x.swz.size() && full; ++k) full = x.swz[k] == k;
        if (full) {
            if (bytes) store_agg(x.v, x.base_t, val.v, true);
            else i_store(x.v, val.v);
            return;
        }
        uint32_t base = bytes ? load_agg(x.v, x.base_t, true) : i_load(x.v, x.base_t);
        const uint32_t va = air_t(x.base_t);
        const uint32_t ea = a_scalar(sk(x.base_t));
        for (size_t k = 0; k < x.swz.size(); ++k) {
            uint32_t comp = val.v;
            if (x.swz.size() > 1) {
                comp = is_const(val.v) ? const_comps(val.v, val.t)[k] : i_extract(val.v, c_i32(static_cast<uint32_t>(k)), ea);
            }
            base = i_insert(base, comp, x.swz[k], va);
        }
        if (bytes) store_agg(x.v, x.base_t, base, true);
        else i_store(x.v, base);
    }

    // Function-memory copy of a global constant array (indexed at run time).
    uint32_t materialize(int gi) {
        GlobalConst& g = globals_[static_cast<size_t>(gi)];
        if (g.alloca == ~0u) {
            g.alloca = alloca_of(g.t);
            prologue_store(g.alloca, g.value);
        }
        return g.alloca;
    }

    const Sym* stage_in_sym(int idx) const {
        const Sym* s = nullptr;
        for (const auto& sc : scopes_) {
            for (const auto& [n, sym] : sc) {
                if (sym.k == Sym::StageIn && static_cast<int>(sym.v) == idx) s = &sym;
            }
        }
        return s;
    }

    LV member(const LV& b, const std::string& name, SrcLoc l) {
        if (b.k == LV::StageIn) {
            const Sym* s = stage_in_sym(b.idx);
            const StructInfo& si = structs_[static_cast<size_t>(ty(b.t).sid)];
            for (size_t i = 0; i < si.members.size(); ++i) {
                if (si.members[i].name == name && s != nullptr) {
                    LV r;
                    r.k = ty(si.members[i].type).k == MType::PatchCP ? LV::PatchCP : LV::RV;
                    r.t = si.members[i].type;
                    r.v = s->members[i];
                    return r;
                }
            }
            fail(l, "no member '" + name + "' in " + si.name);
        }
        if ((b.k == LV::Mem || b.k == LV::RV) && b.swz.empty() && ty(b.t).k == MType::Struct) {
            const StructInfo& si = structs_[static_cast<size_t>(ty(b.t).sid)];
            for (size_t i = 0; i < si.members.size(); ++i) {
                if (si.members[i].name != name) continue;
                LV r;
                r.t = si.members[i].type;
                if (b.k == LV::Mem) {
                    r.k = LV::Mem;
                    r.as = b.as;
                    r.root = b.root;
                    r.root.path.push_back(static_cast<uint32_t>(i));
                    if (b.root.v != ~0u && is_handle(r.t)) return r;  // settle loads it from the root
                    r.v = i_gep(b.v, air_t(b.t), {c_i32(0), c_i32(static_cast<uint32_t>(i))});
                } else {
                    r.k = LV::RV;
                    r.v = agg_elem(b.v, static_cast<uint32_t>(i), air_t(r.t));
                }
                return r;
            }
            fail(l, "no member '" + name + "' in " + si.name);
        }
        if ((b.k == LV::Mem || b.k == LV::RV) && (is_num(b.t) || is_packed(b.t))) {
            std::vector<uint8_t> lanes;
            const uint32_t n = width(plain_of(b.t));
            for (char c : name) {
                int k = -1;
                switch (c) {
                    case 'x': case 'r': k = 0; break;
                    case 'y': case 'g': k = 1; break;
                    case 'z': case 'b': k = 2; break;
                    case 'w': case 'a': k = 3; break;
                    default: break;
                }
                if (k < 0 || static_cast<uint32_t>(k) >= n) {
                    fail(l, "invalid swizzle '." + name + "' on " + type_str(b.t));
                }
                lanes.push_back(static_cast<uint8_t>(k));
            }
            if (lanes.empty() || lanes.size() > 4) fail(l, "invalid swizzle '." + name + "'");
            const int rt = t_vec(sk(b.t), static_cast<uint32_t>(lanes.size()));
            if (b.k == LV::Mem && n > 1) {
                LV r = b;
                if (b.swz.empty()) {
                    r.base_t = b.t;
                    r.swz = lanes;
                } else {
                    r.swz.clear();
                    for (uint8_t k : lanes) r.swz.push_back(b.swz[k]);
                }
                r.t = rt;
                return r;
            }
            LV r;
            r.k = LV::RV;
            const RVal v = swizzle_rv(read(b, l), lanes);
            r.v = v.v;
            r.t = v.t;
            return r;
        }
        fail(l, "member access '." + name + "' on " + type_str(b.t));
    }

    LV index(const LV& b, RVal i, SrcLoc l) {
        if (b.t >= 0 && b.k != LV::StageIn && ty(b.t).k == MType::Struct && b.swz.empty()) {
            const std::string im = structs_[static_cast<size_t>(ty(b.t).sid)].index_member;
            if (!im.empty()) return index(member(b, im, l), i, l);
            if (const FunctionDecl* f = find_method(b.t, "operator[]", 1)) return method_call(b, *f, {i}, {lv_of(i)}, l);
        }
        if (!is_num(i.t) || width(i.t) != 1 || !is_int_sk(sk(i.t))) {
            if (is_num(i.t) && width(i.t) == 1 && sk(i.t) == SK::Bool) {
                i = convert(i, t_scalar(SK::Int), l);
            } else {
                fail(l, "array index of type " + type_str(i.t));
            }
        }
        // 8- and 16-bit indices are promoted; only a pointer takes a 64-bit one.
        if (is_small_sk(sk(i.t)) || (is_wide_sk(sk(i.t)) && !(b.k == LV::BufPtr && b.as != 3 && b.view_t < 0))) {
            i = convert(i, t_scalar(SK::Int), l);
        }
        LV r;
        if (b.k == LV::MatThread) {
            if (is_const(i.v) && static_cast<uint64_t>(cnum(i.v, sk(i.t)).i) > 1) fail(l, "a thread holds two elements of a SIMD-group matrix");
            r.k = LV::MatLane;
            r.t = t_scalar(ty(b.base_t).s);
            r.base_t = b.base_t;
            r.v = b.v;
            r.optv.push_back(convert(i, t_scalar(SK::Int), l));
            return r;
        }
        if (b.k == LV::PatchCP) {
            // cp[i]: control point i of the patch, a struct of its fields (MTL_CONTROL_POINT_FN, as Apple's compiler
            // emits it; air_lower_interface.cpp reads each field from its TessellationEvaluation Input array).
            const int st = ty(b.t).elem;
            const RVal i32 = convert(i, t_scalar(SK::UInt), l);
            r.k = LV::RV;
            r.t = st;
            r.v = i_call(fn_name_ + ".MTL_CONTROL_POINT_FN", air_t(st), {i32.v, b.v});
            return r;
        }
        if (b.k == LV::ConstArr) {
            const GlobalConst& g = globals_[static_cast<size_t>(b.idx)];
            const MType& at = ty(g.t);
            if (is_const(i.v)) {
                const int64_t k = cnum(i.v, sk(i.t)).i;
                if (k < 0 || static_cast<uint64_t>(k) >= at.n) fail(l, "index out of the bounds of " + g.name);
                r.k = LV::RV;
                r.t = at.elem;
                const AirValue& agg = m_.values[g.value];
                r.v = agg.is_null ? c_null(air_t(at.elem)) : agg.elems[static_cast<size_t>(k)];
                return r;
            }
            if (const_only_) fail(l, "not a constant expression");
            LV mem;
            mem.k = LV::Mem;
            mem.t = g.t;
            mem.v = materialize(b.idx);
            return index(mem, i, l);
        }
        if (b.k == LV::BufPtr && b.part_t >= 0) {
            const int u = t_scalar(SK::UInt);
            const uint32_t bits = static_cast<uint32_t>(sk_bits(sk(b.part_t)));
            RVal k = convert(i, u, l);
            if (!b.optv.empty()) k = arith("+", b.optv[0], k, l);
            r.k = LV::Part;
            r.t = b.part_t;
            r.base_t = b.t;
            r.as = b.as;
            r.v = i_gep(b.v, air_t(b.t), {arith(">>", k, {c_i32(bits == 8 ? 2 : 1), u}, l).v});
            r.optv.push_back(arith("*", arith("&", k, {c_i32(32 / bits - 1), u}, l), {c_i32(bits), u}, l));
            return r;
        }
        if (b.k == LV::BufPtr && b.view_t >= 0) {
            // A vector view of scalar memory (pointer_value): load the lanes one by one; write() stores them so.
            const uint32_t w = width(b.view_t);
            const RVal k = convert(i, t_scalar(SK::Int), l);
            const RVal at = arith("*", k, {c_i32(static_cast<int32_t>(w)), t_scalar(SK::Int)}, l);
            std::vector<RVal> lanes;
            for (uint32_t c = 0; c < w; ++c) {
                const RVal off = arith("+", at, {c_i32(static_cast<int32_t>(c)), t_scalar(SK::Int)}, l);
                lanes.push_back({i_load(i_gep(b.v, air_t(b.t), {off.v}), b.t), b.t});
            }
            r.k = LV::RV;
            r.t = b.view_t;
            r.v = construct(b.view_t, lanes, l).v;
            r.base_t = b.t;
            r.as = b.as;
            r.optv = {at};
            r.lanes = b.v;
            return r;
        }
        if (b.k == LV::BufPtr) {
            r.k = LV::Mem;
            r.t = b.t;
            r.as = b.as;
            r.v = i_gep(b.v, air_t(b.t), {i.v});
            return r;
        }
        if (b.k == LV::Mem && b.swz.empty() && (ty(b.t).k == MType::Array || ty(b.t).k == MType::Vector)) {
            r.k = LV::Mem;
            r.as = b.as;
            r.t = ty(b.t).k == MType::Array ? ty(b.t).elem : t_scalar(sk(b.t));
            if (b.root.v != ~0u && ty(b.t).k == MType::Array && is_const(i.v)) {
                const int64_t k = cnum(i.v, sk(i.t)).i;
                if (k >= 0 && static_cast<uint64_t>(k) < ty(b.t).n) {
                    r.root = b.root;
                    r.root.path.push_back(static_cast<uint32_t>(k));
                    if (is_handle(r.t)) return r;
                }
            }
            r.v = i_gep(b.v, air_t(b.t), {c_i32(0), i.v});
            return r;
        }
        if ((b.k == LV::RV || b.k == LV::Mem) && is_num(b.t) && width(b.t) > 1) {
            const RVal v = read(b, l);
            r.k = LV::RV;
            r.t = t_scalar(sk(v.t));
            if (is_const(v.v) && is_const(i.v)) {
                const int64_t k = cnum(i.v, sk(i.t)).i;
                if (k < 0 || static_cast<uint64_t>(k) >= width(v.t)) fail(l, "vector index out of range");
                r.v = const_comps(v.v, v.t)[static_cast<size_t>(k)];
                return r;
            }
            r.v = i_extract(v.v, i.v, a_scalar(sk(v.t)));
            return r;
        }
        if (b.k == LV::RV && ty(b.t).k == MType::Array && !is_const(i.v)) {  // from memory: a constant one is put there once
            LV mem;
            mem.k = LV::Mem;
            mem.t = b.t;
            if (is_const(b.v)) {
                auto [it, fresh] = const_mem_.emplace(b.v, ~0u);
                if (fresh) {
                    it->second = alloca_of(b.t);
                    prologue_store(it->second, b.v);
                }
                mem.v = it->second;
            } else {
                mem.v = alloca_of(b.t);
                i_store(mem.v, b.v);
            }
            return index(mem, i, l);
        }
        if (b.k == LV::RV && ty(b.t).k == MType::Array && is_const(i.v)) {
            const int64_t k = cnum(i.v, sk(i.t)).i;
            if (k < 0 || static_cast<uint64_t>(k) >= ty(b.t).n) fail(l, "index out of range");
            r.k = LV::RV;
            r.t = ty(b.t).elem;
            r.v = agg_elem(b.v, static_cast<uint32_t>(k), air_t(r.t));
            return r;
        }
        fail(l, "indexing " + type_str(b.t) + " is not supported");
    }

    const Stmt* fn_body_ = nullptr;  // of the function being compiled, a helper's while it is inlined
    // p op n for the pointer variable or member at `x` (is_ptr_t memory): its new value.
    LV step_pointer(const LV& x, RVal n, bool minus, SrcLoc l) {
        if (x.as == 2) fail(l, "assignment to constant memory");
        LV p = settle(x);
        p = ptr_offset(p, n, minus, l);
        i_store(x.v, p.v);
        return p;
    }
    static bool is_ptr_place(const LV& x, bool ptr) { return ptr && x.k == LV::Mem && x.swz.empty(); }
    std::map<uint32_t, uint32_t> const_mem_;  // constant array value -> its function-memory copy (index)

    // ---- expressions ----
    // eval_place: what the expression names, a pointer / texture / sampler variable or member included (the left side of
    // an assignment). eval: with such a place read, so that it denotes the resource.
    LV eval_place(const Expr& e);
    unsigned nesting_ = 0;
    struct Nested {  // one level of eval_place() or stmt()
        Compiler& c;
        Nested(Compiler& compiler, SrcLoc loc) : c(compiler) {
            if (++c.nesting_ > kMaxCompileNesting) { --c.nesting_; fail(loc, "nested too deeply"); }
        }
        ~Nested() { --c.nesting_; }
    };
    LV eval(const Expr& e) { return settle(eval_place(e)); }
    LV settle(LV x) {
        if ((x.k != LV::Mem && x.k != LV::RV) || !x.swz.empty() || !is_handle(x.t)) return x;
        const MType mt = ty(x.t);
        LV r;
        r.v = x.k == LV::RV ? x.v : x.root.v != ~0u ? root_load(x.root, x.t) : i_load(x.v, x.t);
        r.k = mt.k == MType::BufPtr ? LV::BufPtr : mt.k == MType::Texture ? LV::Tex : LV::Smp;
        r.t = mt.k == MType::BufPtr ? mt.elem : x.t;
        r.as = mt.k == MType::BufPtr ? mt.as : 0;
        return r;
    }

    bool must_be_guarded(const Expr& e, const std::set<std::string>* names = nullptr);
    bool helper_must_be_guarded(const FunctionDecl& f, const StructDecl* object = nullptr);  // object: f is its member function
    bool pointer_member(const Expr& e) const;
    std::map<const FunctionDecl*, bool> guarded_helpers_;

    RVal rv(const Expr& e) { return read(eval(e), e.loc); }

    LV lv_of(RVal v) {
        LV r;
        r.k = LV::RV;
        r.v = v.v;
        r.t = v.t;
        return r;
    }

    RVal arith(const std::string& op, RVal a, RVal b, SrcLoc l);
    RVal compare(const std::string& op, RVal a, RVal b, SrcLoc l);
    RVal construct(int to, const std::vector<RVal>& args, SrcLoc l);
    RVal construct_matrix(int to, const std::vector<RVal>& args, SrcLoc l);
    RVal matrix_arith(const std::string& op, RVal a, RVal b, SrcLoc l);
    RVal mat_col(RVal m, uint32_t c) { return {agg_elem(m.v, c, air_t(ty(m.t).elem)), ty(m.t).elem}; }
    RVal mat_build(int t, const std::vector<RVal>& cols) {
        if (std::all_of(cols.begin(), cols.end(), [&](const RVal& c) { return is_const(c.v); })) {
            AirValue agg;
            agg.kind = AirValue::Const;
            agg.type_id = air_t(t);
            for (const RVal& c : cols) agg.elems.push_back(c.v);
            return {add_value(std::move(agg)), t};
        }
        uint32_t v = c_undef(air_t(t));
        for (uint32_t c = 0; c < cols.size(); ++c) v = i_insertval(v, cols[c].v, c, air_t(t));
        return {v, t};
    }
    RVal call_builtin(const std::string& name, const Expr& call, SrcLoc l, bool& handled);
    RVal texture_call(const LV& tex, const std::string& method, const Expr& call, SrcLoc l);
    bool is_texel_sampler(uint32_t smp);
    RVal texel_of(const Expr& e, int n);
    // args: the argument values; lvs: what each argument denotes (references, pointers, textures and samplers bind
    // to it; an args entry with v == ~0u is read from it when the parameter is a value).
    // self: the object of a member function, a struct in memory.
    LV inline_call(const FunctionDecl& f, const Expr& call, const std::vector<RVal>& args, const std::vector<LV>& lvs, const LV* self = nullptr);
    // An argument inline_call binds, or reads itself when the parameter is a value.
    bool lazy_arg(const LV& a) const {
        return a.k == LV::Tex || a.k == LV::Smp || a.k == LV::BufPtr || a.k == LV::StageIn || a.k == LV::PatchCP ||
               a.k == LV::VrrMap || a.k == LV::Opt || a.k == LV::Handle ||
               (a.k == LV::Mem && a.swz.empty() && !is_num(a.t) && !is_packed(a.t) && (a.as != 0 || (ty(a.t).k == MType::Array && !is_mat(a.t))));
    }
    // The type of a helper's parameter; of a `thread T&` one, T.
    int param_type(const Param& p);
    int param_element(const Param& p);
    const FunctionDecl* find_method(int t, const std::string& name, size_t argc) const {
        const std::vector<FunctionDecl>* ms = structs_[static_cast<size_t>(ty(t).sid)].methods;
        if (!ms) return nullptr;
        const auto it = std::find_if(ms->begin(), ms->end(), [&](const FunctionDecl& f) { return f.name == name && f.params.size() == argc; });
        return it != ms->end() ? &*it : nullptr;
    }
    LV method_call(LV self, const FunctionDecl& f, const std::vector<RVal>& args, const std::vector<LV>& lvs, SrcLoc l);
    LV method_call(const LV& self, const FunctionDecl& f, const Expr& call);
    struct MeshField {  // a member of a mesh's vertex or primitive struct
        uint32_t member = 0;
        std::string semantic;  // "air.position", ..., "data"
        uint32_t index = 0;    // data: its number
    };
    std::vector<MeshField> mesh_fields(int st, bool primitive, std::vector<uint32_t>* md);
    RVal mesh_call(const LV& obj, const std::string& method, const Expr& call);
    uint32_t mesh_type_info(int t);
    uint32_t md_node(air::AirMdNode n) {
        m_.md_nodes.push_back(std::move(n));
        return static_cast<uint32_t>(m_.md_nodes.size());  // counted from 1
    }
    uint32_t md_str(const std::string& s) {
        air::AirMdNode n;
        n.is_str = true;
        n.str = s;
        return md_node(std::move(n));
    }
    uint32_t md_u32(uint32_t v) {
        air::AirMdNode n;
        n.is_val = true;
        n.val_type = a_int(32);
        n.val_idx = c_i32(v);
        return md_node(std::move(n));
    }
    uint32_t md_list(std::vector<uint32_t> elems) {
        air::AirMdNode n;
        n.elems = std::move(elems);
        return md_node(std::move(n));
    }
    // Compute, mesh and object functions: threads in threadgroups.
    bool in_threadgroup() const { return stage_ == ShaderStage::Compute || stage_ == ShaderStage::Mesh || stage_ == ShaderStage::Object; }
    RVal simd_matrix_call(const std::string& name, const Expr& call, SrcLoc l);
    RVal simd_matrix_multiply(int to, const std::vector<RVal>& args, SrcLoc l);
    static bool has_pack(const FunctionDecl& f) { return !f.params.empty() && f.params.back().is_pack; }
    ExprP expand_packs(const Expr& call);
    uint32_t mem_flags(const Expr& e, const std::string& fn);
    LV wrapper_call(const LV& self, const std::string& method, const Expr& call);
    int conversion_cost(int to, int at);
    int unevaluated(const Expr& e);
    const FunctionDecl* own_overload(const std::string& n, const Expr& call);
    const FunctionDecl* pick_helper(const std::string& n, const std::vector<RVal>& args, const TypeRef& named = {});
    bool deduce_template(const FunctionDecl& f, const std::vector<RVal>& args, std::map<std::string, int>& types,
                         std::map<std::string, int>& values, std::string& why, const TypeRef* named = nullptr);
    RVal math(const std::string& base, const std::vector<RVal>& args, int t);

    // ---- statements ----
    void stmt(const Stmt& s);
    void decl(const Stmt& s, bool global);
    void init_memory(uint32_t ptr, int t, const Expr& init);
    void init_flat(uint32_t ptr, int t, const Expr& list, size_t& next);

    // ---- entry ----
    void collect_structs();
    int member_type(const StructMember& mb);
    std::vector<StructInfo::Member> members_of(const StructDecl& d, uint32_t& align);
    int instantiate_struct(const StructDecl& d, const TypeRef& r);
    int template_int(const std::string& s, SrcLoc l);
    uint32_t const_aggregate(int t, const Expr& e);
    uint32_t const_flat(int t, const Expr& list, size_t& next);
    bool flat_list(int t, const Expr& list) const;
    size_t listed(int t, const Expr& list);
    void argument_buffer_meta(AirParamMeta& meta, const Param& p, int st);
    void collect_globals(const SrcLoc* before = nullptr);
    size_t next_global_ = 0;
    int const_int(const Expr& e, const char* what);
    void function_constant_decl(const Stmt& s, const Declarator& d, int base);
    void note_read(int global);
    bool function_constant_defined(const Expr& arg);
    bool function_constant_present(const Attr& a, const char* of);
    void finish_blocks(SrcLoc end);
};

int Compiler::const_int(const Expr& e, const char* what) {
    const bool saved = const_only_;
    const_only_ = true;
    const SrcLoc sl = cur_loc_;
    cur_loc_ = e.loc;
    const RVal v = rv(e);
    const_only_ = saved;
    cur_loc_ = sl;
    if (!is_num(v.t) || width(v.t) != 1 || !is_int_sk(sk(v.t)) || !is_const(v.v)) {
        fail(e.loc, std::string(what) + " must be an integer constant");
    }
    return static_cast<int>(cnum(v.v, sk(v.t)).i);
}

void Compiler::collect_structs() {
    // Records of the tessellation factor buffer a hull kernel writes and a post-tessellation vertex function reads
    // (metal_tessellation): MTLTriangleTessellationFactorsHalf { half edgeTessellationFactor[3];
    // half insideTessellationFactor; } (8 bytes) and MTLQuadTessellationFactorsHalf { half edge..[4]; half
    // inside..[2]; } (12 bytes) -- the layout the runtime's control stage reads (metal_tess.hpp).
    for (const auto& [name, edges, inside] : {std::tuple<const char*, uint32_t, uint32_t>{"MTLTriangleTessellationFactorsHalf", 3, 1},
                                              {"MTLQuadTessellationFactorsHalf", 4, 2}}) {
        StructInfo si;
        si.name = name;
        const int h = t_scalar(SK::Half);
        for (int k = 0; k < 2; ++k) {
            StructMember& mb = builtin_members_.emplace_back();
            mb.name = k == 0 ? "edgeTessellationFactor" : "insideTessellationFactor";
            const uint32_t n = k == 0 ? edges : inside;
            si.members.push_back({mb.name, n == 1 ? h : t_array(h, n), &mb});
        }
        structs_.push_back(std::move(si));
        struct_ids_[name] = static_cast<int>(structs_.size() - 1);
    }
    // The argument records of indirect draws and dispatches, with the layouts of Metal's own C structs (what the GPU
    // reads from the indirect buffer; 32-bit fields, baseVertex signed). A shader names them when it reads or writes
    // such a buffer: Unreal Engine 4's Metal RHI builds the index copy kernels of its tessellated indirect draws from
    // source at run time (Main_CopyIndex32, with a `constant MTLDrawIndexedPrimitivesIndirectArguments&` parameter).
    // Until 2026-12-21 the type was unknown, newLibraryWithSource: answered nil and the engine went on to use the
    // library (Lies of P: SIGSEGV on RHIThread, log 20261221_064923).
    struct Field {
        const char* name;
        SK scalar;
        uint32_t count;  // 1: a scalar, more: an array of that many
    };
    const std::pair<const char*, std::vector<Field>> kIndirectRecords[] = {
        {"MTLDrawPrimitivesIndirectArguments",
         {{"vertexCount", SK::UInt, 1}, {"instanceCount", SK::UInt, 1}, {"vertexStart", SK::UInt, 1}, {"baseInstance", SK::UInt, 1}}},
        {"MTLDrawIndexedPrimitivesIndirectArguments",
         {{"indexCount", SK::UInt, 1}, {"instanceCount", SK::UInt, 1}, {"indexStart", SK::UInt, 1},
          {"baseVertex", SK::Int, 1}, {"baseInstance", SK::UInt, 1}}},
        {"MTLDrawPatchIndirectArguments",
         {{"patchCount", SK::UInt, 1}, {"instanceCount", SK::UInt, 1}, {"patchStart", SK::UInt, 1}, {"baseInstance", SK::UInt, 1}}},
        {"MTLDispatchThreadgroupsIndirectArguments", {{"threadgroupsPerGrid", SK::UInt, 3}}},
        {"MTLStageInRegionIndirectArguments", {{"stageInOrigin", SK::UInt, 3}, {"stageInSize", SK::UInt, 3}}},
    };
    for (const auto& [name, fields] : kIndirectRecords) {
        StructInfo si;
        si.name = name;
        for (const Field& f : fields) {
            StructMember& mb = builtin_members_.emplace_back();
            mb.name = f.name;
            const int scalar = t_scalar(f.scalar);
            si.members.push_back({mb.name, f.count == 1 ? scalar : t_array(scalar, f.count), &mb});
        }
        structs_.push_back(std::move(si));
        struct_ids_[name] = static_cast<int>(structs_.size() - 1);
    }
    const size_t n_builtin = structs_.size();
    for (const auto& s : prog_.structs) {
        collect_globals(&s.loc);  // the constants its array sizes may name
        if (!s.tmpl.empty()) {
            if (!struct_templates_.emplace(s.name, &s).second) fail(s.loc, "redefinition of struct " + s.name);
            continue;
        }
        const auto known = struct_ids_.find(s.name);
        // A source that brings its own definition of a built-in record keeps it (its members replace ours): whether the
        // standard library of the Metal compiler a shader was written for has every one of these names is not known here.
        const bool own_builtin = known != struct_ids_.end() && static_cast<size_t>(known->second) < n_builtin &&
                                 !structs_[static_cast<size_t>(known->second)].redefined;
        if (known != struct_ids_.end() && !own_builtin) fail(s.loc, "redefinition of struct " + s.name);
        if (own_builtin) {
            StructInfo& b = structs_[static_cast<size_t>(known->second)];
            b.members.clear();
            b.redefined = true;
        } else {
            StructInfo si;
            si.name = s.name;
            structs_.push_back(si);
        }
        const int sid = own_builtin ? known->second : static_cast<int>(structs_.size() - 1);
        struct_ids_[s.name] = sid;
        structs_[static_cast<size_t>(sid)].open = true;
        uint32_t align = 0;
        std::vector<StructInfo::Member> members = members_of(s, align);
        structs_[static_cast<size_t>(sid)].members = std::move(members);
        structs_[static_cast<size_t>(sid)].align = align;
        structs_[static_cast<size_t>(sid)].index_member = s.index_member;
        if (!s.methods.empty()) structs_[static_cast<size_t>(sid)].methods = &s.methods;
        structs_[static_cast<size_t>(sid)].open = false;
    }
}

// The members of a struct. Where `alignas`, on the struct, one of its members or the type of one, puts a member or the end
// further on than the types alone do, the bytes between are a member without a name (Member::gap); `align` is then the
// struct's own. Until 2026-12-30 such a source was refused (the vertices Feral's geometry kernels write: `struct
// alignas(16) GOutput { alignas(16) float4 o0 [[position]]; alignas(16) float2 o1 [[user(...)]]; }`).
std::vector<StructInfo::Member> Compiler::members_of(const StructDecl& d, uint32_t& align) {
    std::vector<StructInfo::Member> out;
    for (const StructMember& mb : d.members) out.push_back({mb.name, member_type(mb), &mb});
    const auto asked = [&](int t) -> uint64_t {  // by the struct that `t` is or has elements of
        const MType mt = ty(array_items(t).first);
        return mt.k == MType::Struct ? structs_[static_cast<size_t>(mt.sid)].align : 0;
    };
    const auto number = [&](const ExprP& e) -> uint64_t {
        if (!e) return 0;
        const int n = const_int(*e, "alignas");
        if (n < 0 || n > 256 || (n & (n - 1)) != 0) fail(e->loc, "alignas(" + std::to_string(n) + ") is not supported");
        return static_cast<uint64_t>(n);
    };
    uint64_t most = number(d.align);
    bool any = most != 0;
    for (const auto& m : out) any = any || m.decl->align || asked(m.type) != 0;
    if (!any) return out;

    std::vector<StructInfo::Member> laid;
    uint64_t end = 0;
    const auto up_to = [&](uint64_t to) {
        const uint64_t at = (end + to - 1) / to * to, n = at - end;
        if (n == 0) return;
        const bool words = n % 4 == 0 && end % 4 == 0;
        laid.push_back({"", t_array(t_scalar(words ? SK::UInt : SK::UChar), static_cast<uint32_t>(words ? n / 4 : n)), &builtin_members_.emplace_back()});
        end = at;
    };
    for (const auto& m : out) {
        const uint64_t own = std::max<uint64_t>(air_type_align(m_, air_t(m.type)), 1), want = std::max({own, number(m.decl->align), asked(m.type)});
        const uint64_t at = (end + own - 1) / own * own;  // where the types alone put it
        if (at % want != 0) up_to(want);
        end = (end + own - 1) / own * own + air_type_byte_size(m_, air_t(m.type));
        most = std::max(most, want);
        laid.push_back(m);
    }
    up_to(most);
    align = static_cast<uint32_t>(most);
    return laid;
}

// The type of a struct member. Pointers, textures and samplers are the 8-byte handles of an argument buffer
// (`constant T* p [[id(0)]]; texture2d<float> t [[id(1)]]; sampler s [[id(2)]];`, SPIRV-Cross's spvDescriptorSetBuffer0):
// an address, a gpuResourceID; in memory in the order they are written, whatever their ids.
int Compiler::member_type(const StructMember& mb) {
    int t = -1;
    const std::string& n = mb.type.name;
    const bool ptr = mb.type.is_ptr && !mb.type.is_ref && (mb.type.addrspace == "constant" || mb.type.addrspace == "device");
    if (ptr && n.rfind("rasterization_rate_map", 0) == 0) {
        // A pointer to a type that is not known here (HLSLcc's Mtl_VrrData::vrrData: `constant
        // rasterization_rate_map_decoder*`): its 8 bytes keep the layout of the struct; it reads as a uint2 (the pointer
        // is never dereferenced).
        t = t_vec(SK::UInt, 2);
    } else {
        t = resolve_type(mb.type, Place::Member);
    }
    const MType mt = ty(t);
    if (mt.k == MType::Void || mt.k == MType::BufRef || (mt.k == MType::BufPtr && mt.as == 3)) {
        fail(mb.loc, "struct member of type " + type_str(t) + " is not supported");
    }
    if (mt.k == MType::Struct && structs_[static_cast<size_t>(mt.sid)].open) fail(mb.loc, "struct member of the incomplete type " + type_str(t));
    if (!mb.bounds.empty() && !mb.bounds[0]) fail(mb.loc, "struct member array without a size");
    return t_array(t, mb.bounds, mb.loc);
}

// An integer template argument as written: a literal, a template parameter in scope or an integer constant.
int Compiler::template_int(const std::string& s, SrcLoc l) {
    if (auto va = value_alias_.find(s); va != value_alias_.end()) return va->second;
    char* end = nullptr;
    const long long n = std::strtoll(s.c_str(), &end, 0);
    if (end != s.c_str()) {
        while (*end == 'u' || *end == 'U' || *end == 'l' || *end == 'L') ++end;
        if (*end == '\0' && n >= INT32_MIN && n <= INT32_MAX) return static_cast<int>(n);
    } else if (const Sym* sym = lookup(s); sym && sym->k == Sym::GlobalConst) {
        note_read(sym->global);
        const GlobalConst& g = globals_[static_cast<size_t>(sym->global)];
        if (is_num(g.t) && width(g.t) == 1 && is_int_sk(sk(g.t))) return static_cast<int>(cnum(g.value, sk(g.t)).i);
    }
    fail(l, "template argument '" + s + "' is not an integer constant");
}

// A type among template arguments, which are text: `float4`, or again `S<float, 4>`.
static TypeRef template_type(const std::string& text, SrcLoc l) {
    TypeRef a;
    a.loc = l;
    a.name = text;
    if (const size_t lt = a.name.find('<'); lt != std::string::npos && a.name.back() == '>') {
        const std::string inner = a.name.substr(lt + 1, a.name.size() - lt - 2);
        a.name.resize(lt);
        int depth = 0;
        std::string cur;
        auto flush = [&] {
            const size_t b = cur.find_first_not_of(' '), e = cur.find_last_not_of(' ');
            a.targs.push_back(b == std::string::npos ? std::string() : cur.substr(b, e - b + 1));
            cur.clear();
        };
        for (char c : inner) {
            if (c == ',' && depth == 0) {
                flush();
                continue;
            }
            depth += c == '<' ? 1 : c == '>' ? -1 : 0;
            cur += c;
        }
        flush();
    }
    while (!a.name.empty() && a.name.back() == ' ') a.name.pop_back();
    return a;
}

// S<args> of a struct template, made at its first use.
int Compiler::instantiate_struct(const StructDecl& d, const TypeRef& r) {
    if (r.targs.size() != d.tmpl.size()) {
        fail(r.loc, d.name + " takes " + std::to_string(d.tmpl.size()) + " template arguments");
    }
    std::map<std::string, int> types, values;
    std::string name = d.name + "<";
    for (size_t i = 0; i < d.tmpl.size(); ++i) {
        if (i) name += ", ";
        if (!d.tmpl[i].second) {
            const int v = template_int(r.targs[i], r.loc);
            values[d.tmpl[i].first] = v;
            name += std::to_string(v);
            continue;
        }
        const int t = resolve_type(template_type(r.targs[i], r.loc), Place::Member);
        types[d.tmpl[i].first] = t;
        name += type_str(t) + (is_num(t) || ty(t).k == MType::Struct ? "" : "#" + std::to_string(t));
    }
    name += ">";
    if (auto it = struct_ids_.find(name); it != struct_ids_.end()) return t_struct(it->second);
    // Known from here on: a member may point to the struct itself.
    const int sid = static_cast<int>(structs_.size());
    struct_ids_[name] = sid;
    structs_.emplace_back().name = name;
    structs_.back().open = true;
    const auto saved_types = std::exchange(type_alias_, types);
    const auto saved_values = std::exchange(value_alias_, values);
    scopes_.emplace_back();  // the integer parameters, for array sizes
    for (const auto& [n, v] : values) {
        Sym s;
        s.k = Sym::Value;
        s.t = t_scalar(SK::Int);
        s.v = c_i32(static_cast<uint32_t>(v));
        scopes_.back()[n] = s;
    }
    StructInfo si;
    si.name = name;
    si.index_member = d.index_member;
    if (!d.methods.empty()) {
        si.methods = &d.methods;
        si.targs = std::make_shared<TemplateArgs>(TemplateArgs{types, values});
    }
    si.members = members_of(d, si.align);
    scopes_.pop_back();
    type_alias_ = saved_types;
    value_alias_ = saved_values;
    structs_[static_cast<size_t>(sid)] = std::move(si);
    return t_struct(sid);
}

// mesh<V, P, NV, NP, topology::t>: what a vertex and a primitive carry, and the most there can be of each.
int Compiler::mesh_type(const TypeRef& r) {
    if (r.targs.size() != 5) fail(r.loc, "mesh<V, P, NV, NP, topology> takes five template arguments");
    MeshInfo m;
    const auto record = [&](size_t k) {
        const int t = resolve_type(template_type(r.targs[k], r.loc));
        if (ty(t).k == MType::Void && k == 1) return -1;
        if (ty(t).k != MType::Struct) fail(r.loc, "mesh<" + r.targs[k] + ", ...>: not a struct");
        return t;
    };
    m.vertex = record(0);
    m.primitive = record(1);
    const int nv = template_int(r.targs[2], r.loc), np = template_int(r.targs[3], r.loc);
    if (nv < 1 || nv > 256 || np < 1 || np > 512) fail(r.loc, "a mesh has up to 256 vertices and 512 primitives");
    m.vertices = static_cast<uint32_t>(nv);
    m.primitives = static_cast<uint32_t>(np);
    const size_t colon = r.targs[4].rfind(':');
    m.topology = colon == std::string::npos ? r.targs[4] : r.targs[4].substr(colon + 1);
    if (m.topology != "triangle" && m.topology != "line" && m.topology != "point") fail(r.loc, "mesh topology '" + r.targs[4] + "'");
    size_t id = 0;
    while (id < meshes_.size() && (meshes_[id].vertex != m.vertex || meshes_[id].primitive != m.primitive || meshes_[id].vertices != m.vertices ||
                                   meshes_[id].primitives != m.primitives || meshes_[id].topology != m.topology)) {
        ++id;
    }
    if (id == meshes_.size()) meshes_.push_back(std::move(m));
    MType t;
    t.k = MType::Mesh;
    t.sid = static_cast<int>(id);
    return intern(t);
}

// Whether `{ kids }` for the struct `si` leaves out the braces of its only member, an array (C++ brace elision:
// `spvUnsafeArray<float, 3>({ 1.0, 2.0, 3.0 })`).
static bool elided_braces(const Expr& list, bool one_array_member) {
    return one_array_member && !list.kids.empty() &&
           !(list.kids.size() == 1 && (list.kids[0]->kind == Expr::InitList || !list.kids[0]->designator.empty()));
}

// Whether `{ kids }` for the array or struct `t` leaves out the braces of the arrays and structs in it: `uint a[2][3] =
// {1, 2, 3, 4, 5, 6}`, `uint a[2][3] = {0}`. Its values then go to the numbers in the order these lie in.
bool Compiler::flat_list(int t, const Expr& list) const {
    const std::vector<int> elems = element_types(t);
    if (elems.empty() || list.kids.empty() || has_gaps(t)) return false;
    const Expr::Kind first = list.kids[0]->kind;
    const bool number = first == Expr::IntLit || first == Expr::FloatLit || first == Expr::BoolLit;
    return (list.kids.size() > elems.size() || (number && is_aggregate(elems[0]))) &&
           std::all_of(list.kids.begin(), list.kids.end(), [](const auto& k) { return k->kind != Expr::InitList && k->designator.empty(); });
}

// The first bound of `T x[] = { ... }`, `t` being T.
size_t Compiler::listed(int t, const Expr& list) {
    const auto [of, count] = array_items(t);
    const bool flat = count && ty(of).k != MType::Struct && flat_list(t_array(t, 1), list);
    return flat ? (list.kids.size() + count - 1) / count : list.kids.size();
}

uint32_t Compiler::const_flat(int t, const Expr& list, size_t& next) {
    if (next >= list.kids.size()) return c_null(air_t(t));
    if (!is_aggregate(t)) return const_aggregate(t, *list.kids[next++]);
    AirValue agg;
    agg.kind = AirValue::Const;
    agg.type_id = air_t(t);
    for (const int et : element_types(t)) agg.elems.push_back(const_flat(et, list, next));
    return add_value(std::move(agg));
}

// The value of a constant initializer of any type.
uint32_t Compiler::const_aggregate(int t, const Expr& e) {
    if (is_packed(t)) return convert({const_aggregate(plain_of(t), e), plain_of(t)}, t, e.loc).v;
    if (e.kind == Expr::Cast && e.kids[0]->kind == Expr::InitList && !e.cast_type().is_ptr && resolve_type(e.cast_type()) == t) {
        return const_aggregate(t, *e.kids[0]);
    }
    if (e.kind != Expr::InitList) {
        const RVal v = rv(e);
        return convert(v, t, e.loc).v;
    }
    const MType mt = ty(t);
    if (is_num(t)) {
        std::vector<RVal> args;
        for (const auto& k : e.kids) args.push_back(rv(*k));
        return construct(t, args, e.loc).v;
    }
    if (mt.k != MType::Array && mt.k != MType::Struct) fail(e.loc, "{ ... } initializer of " + type_str(t));
    const std::vector<int> elems = element_types(t);
    if (has_gaps(t)) fail(e.loc, "a constant of " + type_str(t) + ", a struct with alignas, is not supported");
    AirValue agg;
    agg.kind = AirValue::Const;
    agg.type_id = air_t(t);
    if (mt.k == MType::Struct && elided_braces(e, elems.size() == 1 && ty(elems[0]).k == MType::Array)) {
        agg.elems.push_back(const_aggregate(elems[0], e));
        return add_value(std::move(agg));
    }
    if (is_aggregate(t) && flat_list(t, e)) {
        size_t next = 0;
        const uint32_t v = const_flat(t, e, next);
        if (next < e.kids.size()) fail(e.loc, "too many initializers");
        return v;
    }
    if (e.kids.size() > elems.size()) fail(e.loc, "too many initializers");
    for (size_t k = 0; k < elems.size(); ++k) {
        if (k < e.kids.size() && !e.kids[k]->designator.empty()) fail(e.kids[k]->loc, "designators in a constant");
        agg.elems.push_back(k < e.kids.size() ? const_aggregate(elems[k], *e.kids[k]) : c_null(air_t(elems[k])));
    }
    return add_value(std::move(agg));
}

void Compiler::collect_globals(const SrcLoc* before) {
    scopes_.emplace_back();  // file scope while evaluating initializers
    for (; next_global_ < prog_.globals.size(); ++next_global_) {
        const Stmt& g = *prog_.globals[next_global_];
        if (before && std::tie(g.loc.line, g.loc.col) > std::tie(before->line, before->col)) break;
        decl(g, true);
    }
    scopes_.pop_back();
}

// Declaration statement (file scope: constants and constexpr samplers only).
// A pointer expression for a local pointer variable: another pointer, `(as T *)(p)`, `p + n` / `p - n` (n elements
// of p's type), an array that decays to its first element (`g0 + i` with `threadgroup float g0[320]`) or `&x`.
// want_elem < 0: any element type (the operand of a cast). The address space must be want_as.
// The result's t is the type of the memory it points into; a cast to a pointer to a vector of that scalar
// (`(threadgroup packed_float4 *)(g0 + i)` over a float array) sets view_t: element k of the pointer is then the
// width(view_t) scalars from k * width. AIR lowering keeps the memory's own type, so the scalars are loaded one by one.
//
// In device and constant memory, which is addressed by bytes, any pointer cast is a view of the bytes there, and a 64-bit
// integer cast to a pointer is an address (`reinterpret_cast<device uint*>(base + offset)`). A pointer to a packed
// vector always reads its scalars one by one: 3-lane ones have no type here, the others only their scalar's alignment.
LV Compiler::pointer_value(const Expr& x, int want_elem, uint32_t want_as, SrcLoc l) {
    LV r;
    r.k = LV::BufPtr;
    if (x.kind == Expr::Cast && x.cast_type().is_ptr && (x.name.empty() || x.name == "reinterpret_cast")) {
        const bool packed = x.cast_type().name.rfind("packed_", 0) == 0;
        TypeRef ct = x.cast_type();
        if (packed) ct.name = ct.name.substr(7);
        const MType pt = ty(resolve_type(ct));
        const int to = pt.elem;
        const LV p = pointer_operand(*x.kids[0], pt.as, l);
        if (p.k != LV::BufPtr) {
            if (!is_num(p.t) || width(p.t) != 1 || !is_wide_sk(sk(p.t))) fail(l, "not a pointer: " + type_str(p.t));
            if (pt.as == 3) fail(l, "an address in threadgroup memory is not supported");
            r.v = i_cast(10 /* inttoptr */, p.v, a_ptr(pt.as));
            r.as = pt.as;
            r.t = packed ? t_scalar(sk(to)) : to;
            r.view_t = packed ? to : -1;
        } else {
            r = p;
            if (r.as != pt.as) fail(l, "pointer to another address space");
            const int from = r.part_t >= 0 ? r.part_t : r.view_t >= 0 ? r.view_t : r.t;
            const auto word = [&](int t) { return is_num(t) && width(t) == 1 && (sk(t) == SK::Int || sk(t) == SK::UInt); };
            if (r.part_t >= 0) {
                if (to != from) fail(l, "pointer cast from " + type_str(from) + "* to " + type_str(to) + "* is not supported");
            } else if (to == r.t) {
                r.view_t = -1;
            } else if (r.view_t < 0 && word(to) && word(r.t)) {
                // int <-> uint: the same 32 bits under the other name. HLSLcc keeps every structured buffer as uint
                // words and writes `reinterpret_cast<device atomic_int *>(&buf[i].value[k])` for InterlockedAdd on an int.
                r.t = to;
            } else if (to != from) {
                if (is_num(to) && is_num(r.t) && width(r.t) == 1 && width(to) > 1 && sk(to) == sk(r.t) && (packed || width(to) != 3)) {
                    r.view_t = to;
                } else if (pt.as != 3 && (is_num(to) ? sk(to) != SK::Bool : ty(to).k == MType::Struct || is_mat(to))) {
                    r.t = packed ? t_scalar(sk(to)) : to;
                    r.view_t = packed ? to : -1;
                } else if (pt.as == 3 && word(r.t) && r.view_t < 0 && is_num(to) && width(to) == 1 && (is_small_sk(sk(to)) || sk(to) == SK::Half)) {
                    r.part_t = to;  // `((threadgroup uchar*)&words[0])[offset] = x`
                } else {
                    fail(l, "pointer cast from " + type_str(from) + "* to " + type_str(to) + "* is not supported");
                }
            }
        }
    } else if (x.kind == Expr::Unary && x.name == "&") {
        const LV m = eval_place(*x.kids[0]);
        if (m.k != LV::Mem || !m.swz.empty() || m.v == ~0u) fail(l, "& of something that is not a variable in memory");
        r.t = m.t;
        r.v = m.v;
        r.as = m.as;
    } else {
        r = pointer_operand(x, want_as, l);
        if (r.k != LV::BufPtr) {
            if (want_elem < 0 || !is_num(r.t) || !is_wide_sk(sk(r.t)) || !is_const(r.v) || cnum(r.v, sk(r.t)).i != 0) {
                fail(l, "not a pointer: " + type_str(r.t));
            }
            LV null;  // nullptr
            null.k = LV::BufPtr;
            null.t = want_elem;
            null.as = want_as;
            null.v = c_null(a_ptr(want_as));
            return null;
        }
    }
    if (r.as != want_as) fail(l, "pointer to another address space");
    if (want_elem >= 0 && !points_to(r, want_elem)) {
        const int elem = r.part_t >= 0 ? r.part_t : r.view_t >= 0 ? r.view_t : r.t;
        fail(l, "pointer to " + type_str(elem) + " assigned to a pointer to " + type_str(want_elem) + " (cast it)");
    }
    return r;
}

// The operand of a pointer cast, or a pointer without one: a pointer (an array decays to its first element), or a
// number that is an address.
LV Compiler::pointer_operand(const Expr& x, uint32_t as, SrcLoc l) {
    if ((x.kind == Expr::Cast && x.cast_type().is_ptr && (x.name.empty() || x.name == "reinterpret_cast")) ||
        (x.kind == Expr::Unary && x.name == "&")) {
        return pointer_value(x, -1, as, l);
    }
    if (x.kind == Expr::Binary && (x.name == "+" || x.name == "-")) {
        LV p = pointer_operand(*x.kids[0], as, l);
        if (p.k == LV::BufPtr) return ptr_offset(p, rv(*x.kids[1]), x.name == "-", l);
        LV q = eval(*x.kids[1]);
        if (q.k == LV::BufPtr && x.name == "+") return ptr_offset(q, {p.v, p.t}, false, l);
        return lv_of(arith(x.name, {p.v, p.t}, read(q, l), l));
    }
    const LV p = eval(x);
    if (p.k == LV::BufPtr) return p;
    if (p.k == LV::Mem && p.swz.empty() && ty(p.t).k == MType::Array) {
        LV r;
        r.k = LV::BufPtr;
        r.t = ty(p.t).elem;
        r.v = i_gep(p.v, air_t(p.t), {c_i32(0), c_i32(0)});
        r.as = p.as;
        return r;
    }
    if ((p.k == LV::Mem || p.k == LV::RV) && is_num(p.t)) return lv_of(read(p, l));
    fail(l, "not a pointer: " + type_str(p.t));
}

static bool changed_in_branch(const Stmt& s, const std::string& name, bool inside, bool steps = false);

void Compiler::decl(const Stmt& s, bool global) {
    if (s.type.name == "rasterization_rate_map_decoder" && !global && !s.type.is_ptr && !s.type.is_ref) {
        // HLSLcc's VRR decoder: `rasterization_rate_map_decoder m(*(constant rasterization_rate_map_data*)(&B.vrrData));`
        // where B.vrrData is the `constant rasterization_rate_map_decoder*` member of the bound Mtl_VrrData buffer.
        // Machlator answers NO to supportsRasterizationRateMapWithLayerCount: and has no newRasterizationRateMap:,
        // so no map exists: every pass renders at one rate and the decoder is the identity (VrrMap). The map data the
        // pointer names is never read.
        for (const auto& d : s.decls) {
            const Expr* a = d.has_ctor && d.ctor_args.size() == 1 ? d.ctor_args[0].get() : nullptr;
            const bool shape = a != nullptr && a->kind == Expr::Unary && a->name == "*" && a->kids[0]->kind == Expr::Cast &&
                               a->kids[0]->cast_type().name == "rasterization_rate_map_data" && a->kids[0]->cast_type().is_ptr;
            if (!shape) {
                fail(d.loc, "rasterization_rate_map_decoder '" + d.name +
                                "' must be constructed from *(constant rasterization_rate_map_data*)(pointer)");
            }
            if (!logged_vrr_) {
                logged_vrr_ = true;
                MLR_LOGI("MSL", "%s: rasterization_rate_map_decoder '%s' compiled as the identity map (no rate maps "
                         "exist: supportsRasterizationRateMapWithLayerCount answers NO)", fn_name_.c_str(), d.name.c_str());
            }
            Sym sym;
            sym.k = Sym::VrrMap;
            sym.t = t_void();
            declare(d.loc, d.name, sym);
        }
        return;
    }
    const bool wrapper_decl = std::any_of(prog_.wrappers.begin(), prog_.wrappers.end(),
                                          [&](const TextureWrapperDecl& w) { return w.name == s.type.name; });
    int base = wrapper_decl ? -1 : resolve_type(s.type, s.type.addrspace == "threadgroup" ? Place::Pointee : Place::Value);
    if (wrapper_decl && global) fail(s.loc, "file-scope variables of type " + s.type.name + " are not supported");
    if (!global && s.type.is_ref && !wrapper_decl) {
        // A local reference (HLSLcc's hull kernel: `threadgroup Mtl_HullIn &input = inputGroup[i];`): a name for
        // the memory its initializer denotes.
        const MType rt = ty(base);
        for (const auto& d : s.decls) {
            cur_loc_ = d.loc;
            if (!d.init || !d.bounds.empty() || d.has_ctor || d.init->kind == Expr::InitList) {
                fail(d.loc, "reference '" + d.name + "' needs an initializer");
            }
            const LV x = eval(*d.init);
            if (x.k != LV::Mem || !x.swz.empty() || (x.t != rt.elem && plain_of(x.t) != rt.elem) || x.as != rt.as) {
                fail(d.loc, "reference '" + d.name + "' must be bound to a " + type_str(rt.elem) +
                                " in its address space");
            }
            Sym sym;
            sym.k = Sym::Buffer;
            sym.t = x.t;
            sym.v = x.v;
            sym.as = x.as;
            sym.root = x.root;
            declare(d.loc, d.name, sym);
        }
        return;
    }
    for (size_t wi = 0; wi < prog_.wrappers.size() && !global; ++wi) {
        const TextureWrapperDecl& w = prog_.wrappers[wi];
        if (s.type.name != w.name) continue;
        // `TBuffer<float, access::read> x(tex);`: x is tex, its methods those of the template.
        if (s.type.is_ptr || s.type.is_ref) fail(s.loc, "pointers / references to " + w.name + " are not supported");
        for (const auto& d : s.decls) {
            cur_loc_ = d.loc;
            if (!d.has_ctor || d.ctor_args.size() != 1 || !d.bounds.empty()) {
                fail(d.loc, w.name + " '" + d.name + "' must be constructed from one texture");
            }
            const LV tex = eval(*d.ctor_args[0]);
            if (tex.k != LV::Tex) fail(d.loc, w.name + " '" + d.name + "' must be constructed from a texture");
            // The written template arguments must give the texture's own type.
            const auto saved = type_alias_;
            for (size_t k = 0; k < w.tparams.size(); ++k) {
                if (k >= s.type.targs.size()) fail(s.loc, w.name + " needs " + std::to_string(w.tparams.size()) + " type argument(s)");
                TypeRef a;
                a.loc = s.loc;
                a.name = s.type.targs[k];
                type_alias_[w.tparams[k]] = resolve_type(a);
            }
            const int want = resolve_type(w.member_type);
            type_alias_ = saved;
            if (want != tex.t) fail(d.loc, "cannot construct " + w.name + " '" + d.name + "' from " + type_str(tex.t));
            Sym sym;
            sym.k = Sym::Tex;
            sym.t = tex.t;
            sym.v = tex.v;
            sym.wrap = static_cast<int>(wi);
            declare(d.loc, d.name, sym);
        }
        return;
    }
    if (!global && s.type.is_ptr) {
        // A local pointer (Civilization VI 1.4.6's generated MSL: `threadgroup packed_float4 *f4p;` then
        // `f4p = (threadgroup packed_float4 *)(g0 + i); r = float4(f4p[0]).x;`): a name bound to a pointer value
        // at each assignment, in program order. The pointer is not kept in memory: an assignment inside a branch
        // or a loop rebinds it for what follows in the source, which is what the generated code relies on (each
        // use comes right after its assignment). A device or constant pointer that is changed inside a branch or a
        // loop is an ordinary variable instead (an address in function memory).
        const MType pt = ty(base);
        if (pt.k != MType::BufPtr) fail(s.loc, "pointer of type " + type_str(base) + " is not supported");
        for (const auto& d : s.decls) {
            cur_loc_ = d.loc;
            if (!d.bounds.empty() || d.has_ctor || !d.attrs.empty()) fail(d.loc, "pointer '" + d.name + "': only `T *p [= q];`");
            Sym sym;
            if (pt.as != 3 && s.type.name.rfind("packed_", 0) != 0 && fn_body_ && changed_in_branch(*fn_body_, d.name, false)) {
                sym.k = Sym::Var;
                sym.t = base;
                sym.v = alloca_of(base);
                LV p;
                if (d.init) p = pointer_value(*d.init, pt.elem, pt.as, d.loc);
                i_store(sym.v, d.init ? p.v : c_null(air_t(base)));
                declare(d.loc, d.name, sym);
                continue;
            }
            if (fn_body_ && changed_in_branch(*fn_body_, d.name, false, true)) {
                fail(d.loc, "pointer '" + d.name + "' is stepped in a branch or a loop: not supported in this address space");
            }
            sym.k = Sym::BufPtr;
            sym.t = pt.elem;
            sym.decl_t = pt.elem;
            sym.as = pt.as;
            sym.ptr_var = true;
            if (d.init) bind_pointer(sym, pointer_value(*d.init, pt.elem, pt.as, d.loc));
            declare(d.loc, d.name, sym);
        }
        return;
    }
    for (const auto& d : s.decls) {
        cur_loc_ = d.loc;
        if (ty(base).k == MType::Sampler) {
            if (!s.type.is_constexpr || !d.has_ctor) fail(d.loc, "a sampler variable must be a constexpr sampler(...)");
            // The state is packed like Apple's AIR (constexpr_sampler.hpp); the arguments also go into the
            // global's name for the log.
            std::string desc;
            for (const auto& a : d.ctor_args) {
                desc += (desc.empty() ? "" : ",") +
                        (a->kind == Expr::Scoped || a->kind == Expr::Ident ? a->name
                         : a->kind == Expr::Call && !a->kids.empty()     ? a->kids[0]->name + "(..)"
                                                                         : std::string("?"));
            }
            AirValue init;
            init.kind = AirValue::Const;
            init.type_id = a_int(64);
            init.u_val = encode_constexpr_sampler(parse_sampler_args(d));
            const uint32_t init_id = add_value(init);
            AirValue gv;
            gv.kind = AirValue::Global;
            gv.type_id = a_int(64);
            gv.addrspace = 2;
            gv.name = "__air_sampler_state." + d.name + "(" + desc + ")";
            gv.init_id = init_id + 1;
            const uint32_t g = add_value(gv);
            Sym sym;
            sym.k = Sym::Smp;
            sym.t = base;
            sym.v = g;
            if (global) {
                global_syms_[d.name] = sym;
            } else {
                declare(d.loc, d.name, sym);
            }
            continue;
        }
        ExprP init = d.init;
        if (d.has_ctor && d.ctor_args.size() == 1) {  // `float x(expr);`
            init = d.ctor_args[0];
        } else if (d.has_ctor) {  // `float2 x(a, b);`
            if (d.ctor_args.empty() || !d.bounds.empty() || !(is_num(base) || is_packed(base) || is_mat(base))) {
                fail(d.loc, "constructor-style initialization of '" + d.name + "' is not supported");
            }
            init = ExprP(nodes_.make<Expr>(nodes_));
            init->kind = Expr::InitList;
            init->loc = d.loc;
            for (const ExprP& a : d.ctor_args) init->kids.push_back(a);
        }
        if (global && d.attrs.size() == 1 && d.attrs[0].name == "function_constant") {
            function_constant_decl(s, d, base);
            continue;
        }
        if (!d.attrs.empty()) fail(d.attrs[0].loc, "attributes on a variable declaration are not supported");
        if (!is_num(base) && !is_packed(base) && ty(base).k != MType::Struct && !is_mat(base) && !(is_simd_mat(base) && !global)) {
            fail(d.loc, "variables of type " + type_str(base) + " are not supported");
        }
        const bool sized = d.bounds.empty() || d.bounds[0];
        if (!sized && (!init || init->kind != Expr::InitList)) fail(d.loc, "array without a size");
        const std::vector<ExprP> inner(d.bounds.begin() + (sized ? 0 : 1), d.bounds.end());
        int t = t_array(base, inner, d.loc);
        if (!sized) {
            const size_t n = listed(t, *init);
            if (n == 0) fail(d.loc, "array size must be positive");
            t = t_array(t, static_cast<uint32_t>(n));
        }
        if (global) {
            if (s.type.addrspace != "constant" && !s.type.is_constexpr) {
                fail(d.loc, "file-scope variables must be constant (" + d.name + ")");
            }
            if (!init) fail(d.loc, "constant '" + d.name + "' without an initializer");
            // What the initializer reads counts for the function only when it reads this constant.
            std::set<int> read_before;
            read_before.swap(fc_read_);
            GlobalConst gc;
            gc.name = d.name;
            gc.loc = d.loc;
            gc.t = t;
            const bool saved = const_only_;
            const_only_ = true;
            if (is_mat(t) || ty(t).k == MType::Struct || (ty(t).k == MType::Array && !is_num(ty(t).elem))) {
                gc.value = const_aggregate(t, *init);
            } else if (ty(t).k == MType::Array) {
                if (init->kind != Expr::InitList) fail(init->loc, "array constant needs { ... }");
                if (init->kids.size() != ty(t).n) {
                    fail(init->loc, "initializer has " + std::to_string(init->kids.size()) + " elements, " +
                                          std::to_string(ty(t).n) + " declared");
                }
                const int et = ty(t).elem;
                AirValue agg;
                agg.type_id = air_t(t);
                for (const auto& k : init->kids) agg.elems.push_back(const_aggregate(et, *k));
                agg.kind = AirValue::Const;
                gc.value = add_value(agg);
            } else {
                gc.value = const_aggregate(t, *init);
            }
            const_only_ = saved;
            gc.fc_from.assign(fc_read_.begin(), fc_read_.end());
            fc_read_.swap(read_before);
            // A struct laid out here first is kept for the function, with what its members took from constants.
            if (!is_num(t)) fc_read_.insert(gc.fc_from.begin(), gc.fc_from.end());
            globals_.push_back(gc);
            Sym sym;
            sym.k = Sym::GlobalConst;
            sym.t = t;
            sym.global = static_cast<int>(globals_.size() - 1);
            global_syms_[d.name] = sym;
            continue;
        }
        if (s.type.addrspace == "threadgroup") {
            // Threadgroup memory of a kernel (HLSLcc's hull kernel keeps its patches there): a module-level
            // addrspace(3) global with an undef initializer, as Apple's compiler emits it (Workgroup storage).
            if (!in_threadgroup()) fail(d.loc, "threadgroup variable outside a kernel, mesh or object function");
            if (init) fail(d.loc, "a threadgroup variable cannot be initialized");
            AirValue gv;
            gv.kind = AirValue::Global;
            gv.type_id = air_t(t);
            gv.addrspace = 3;
            gv.name = d.name;
            gv.init_id = c_undef(air_t(t)) + 1;
            Sym sym;
            sym.k = Sym::Var;
            sym.t = t;
            sym.v = add_value(gv);
            sym.as = 3;
            declare(d.loc, d.name, sym);
            continue;
        }
        if (s.type.addrspace == "device") fail(d.loc, "device variables are not supported");
        Sym sym;
        sym.k = Sym::Var;
        sym.t = t;
        if (s.type.is_const && is_num(t) && init && init->kind != Expr::InitList) {
            // A const local with a constant value is that constant (HLSLcc's hull kernel sizes its threadgroup array
            // with `const uint numPatchesInThreadGroup = 10;`).
            const RVal v = convert(rv(*init), t, init->loc);
            if (is_const(v.v)) {
                sym.k = Sym::Value;
                sym.v = v.v;
                declare(d.loc, d.name, sym);
                continue;
            }
            sym.v = alloca_of(t);
            LV dst;
            dst.k = LV::Mem;
            dst.t = t;
            dst.v = sym.v;
            write(dst, v, init->loc);
            declare(d.loc, d.name, sym);
            continue;
        }
        sym.v = alloca_of(t);
        if (init) init_memory(sym.v, t, *init);
        declare(d.loc, d.name, sym);
    }
}

// `constant T name [[function_constant(index)]];` at file scope (Unity 6's HLSLcc: rp_output_remap_mask,
// has_base_vertex_instance). The value the function was specialised with becomes the constant, so everything derived
// from it (`constant const uint x = (mask >> 0) & 0xF;`, [[color(x)]], branches) folds like a literal; without a value
// the constant is undefined: is_function_constant_defined() is false and its value reads as 0.
void Compiler::function_constant_decl(const Stmt& s, const Declarator& d, int base) {
    const Attr& a = d.attrs[0];
    if (s.type.addrspace != "constant") fail(d.loc, "a function constant must be in the constant address space");
    if (d.init || !d.bounds.empty()) fail(d.loc, "a function constant has no initializer and is not an array");
    if (!is_num(base)) fail(d.loc, "function constants of type " + type_str(base) + " are not supported");
    if (a.args.size() != 1) fail(a.loc, "function_constant() takes one index");
    const int index = const_int(*a.args[0], "function constant index");
    if (index < 0 || index > 65535) fail(a.loc, "function constant index out of range");
    GlobalConst gc;
    gc.name = d.name;
    gc.loc = d.loc;
    gc.t = base;
    gc.fc = true;
    gc.fc_index = index;
    const SK k = sk(base);
    const uint32_t n = width(base);
    std::vector<uint32_t> comps(n, make_scalar_const(k, CNum{}));
    if (const FunctionConstantValue* v = find_function_constant(fc_, static_cast<uint32_t>(index), d.name)) {
        const uint32_t have = function_constant_components(v->type);
        if (have != n) {
            MLR_LOGW("MSL", "%s: function constant %s (index %d) is %s, the value given has MTLDataType %u (%u "
                     "components): %s", fn_name_.c_str(), d.name.c_str(), index, type_str(base).c_str(), v->type, have,
                     have == 0 ? "ignored" : "the components there are taken");
        }
        for (uint32_t c = 0; c < n; ++c) {
            bool is_f = false;
            double f = 0;
            int64_t i = 0;
            if (!function_constant_component(*v, c, is_f, f, i)) continue;
            CNum x;
            x.f = f;
            x.i = i;
            if (k == SK::Bool) x.i = is_f ? (f != 0.0) : (i != 0);
            comps[c] = make_scalar_const(k, x);
        }
        gc.fc_defined = true;
    }
    gc.value = make_vec_const(base, comps);
    globals_.push_back(gc);
    Sym sym;
    sym.k = Sym::GlobalConst;
    sym.t = base;
    sym.global = static_cast<int>(globals_.size() - 1);
    global_syms_[d.name] = sym;
}

// The code depends on a file-scope constant: on the function constants it is made of.
void Compiler::note_read(int global) {
    const GlobalConst& g = globals_[static_cast<size_t>(global)];
    if (g.fc) fc_read_.insert(global);
    fc_read_.insert(g.fc_from.begin(), g.fc_from.end());
}

// is_function_constant_defined(name): whether the function was specialised with a value for that function constant.
bool Compiler::function_constant_defined(const Expr& arg) {
    const Sym* s = arg.kind == Expr::Ident ? lookup(arg.name) : nullptr;
    if (!s || s->k != Sym::GlobalConst || !globals_[static_cast<size_t>(s->global)].fc) {
        fail(arg.loc, "is_function_constant_defined() takes the name of a function constant");
    }
    note_read(s->global);
    return globals_[static_cast<size_t>(s->global)].fc_defined;
}

// [[function_constant(c)]] on a parameter or an output member (`of`): it exists only when c, a constant bool, is true.
bool Compiler::function_constant_present(const Attr& a, const char* of) {
    if (a.args.size() != 1) fail(a.loc, "function_constant() takes one function constant");
    const bool saved = const_only_;
    const_only_ = true;
    const RVal c = rv(*a.args[0]);
    const_only_ = saved;
    if (!is_num(c.t) || width(c.t) != 1 || !is_const(c.v)) {
        fail(a.loc, std::string("function_constant() of ") + of + " takes a constant bool");
    }
    const CNum x = cnum(c.v, sk(c.t));
    return is_float_sk(sk(c.t)) ? x.f != 0.0 : x.i != 0;
}

// The values of `list` from `next` on into `t`; what is left out of it is zero already.
void Compiler::init_flat(uint32_t ptr, int t, const Expr& list, size_t& next) {
    if (!is_aggregate(t)) return init_memory(ptr, t, *list.kids[next++]);
    const std::vector<int> elems = element_types(t);
    for (size_t k = 0; k < elems.size() && next < list.kids.size(); ++k) {
        init_flat(i_gep(ptr, air_t(t), {c_i32(0), c_i32(static_cast<uint32_t>(k))}), elems[k], list, next);
    }
}

void Compiler::init_memory(uint32_t ptr, int t, const Expr& init) {
    if (is_packed(t)) {
        std::vector<RVal> args;
        if (init.kind == Expr::InitList) {
            for (const auto& k : init.kids) args.push_back(rv(*k));
        }
        LV dst;
        dst.k = LV::Mem;
        dst.t = t;
        dst.v = ptr;
        write(dst, init.kind == Expr::InitList ? construct(plain_of(t), args, init.loc) : rv(init), init.loc);
        return;
    }
    if (init.kind != Expr::InitList) {
        LV dst;
        dst.k = LV::Mem;
        dst.t = t;
        dst.v = ptr;
        const RVal v = rv(init);
        if (ty(t).k == MType::Array || ty(t).k == MType::Struct) {
            if (v.t != t) fail(init.loc, "cannot initialize " + type_str(t) + " from " + type_str(v.t));
            i_store(ptr, v.v);
            return;
        }
        write(dst, v, init.loc);
        return;
    }
    const MType mt = ty(t);
    const auto wraps_array = [&] {
        const auto& members = structs_[static_cast<size_t>(mt.sid)].members;
        return members.size() == 1 && ty(members[0].type).k == MType::Array;
    };
    if (is_aggregate(t) && flat_list(t, init) && !(mt.k == MType::Struct && wraps_array())) {
        i_store(ptr, c_null(air_t(t)));
        size_t next = 0;
        init_flat(ptr, t, init, next);
        if (next < init.kids.size()) fail(init.loc, "too many initializers");
        return;
    }
    if (mt.k == MType::Array) {
        if (init.kids.size() > mt.n) fail(init.loc, "too many initializers");
        if (init.kids.size() < mt.n) i_store(ptr, c_null(air_t(t)));  // the elements left out are zero
        for (size_t k = 0; k < init.kids.size(); ++k) {
            const uint32_t p = i_gep(ptr, air_t(t), {c_i32(0), c_i32(static_cast<uint32_t>(k))});
            init_memory(p, mt.elem, *init.kids[k]);
        }
        return;
    }
    if (mt.k == MType::Struct) {
        const StructInfo si = structs_[static_cast<size_t>(mt.sid)];
        if (elided_braces(init, si.members.size() == 1 && ty(si.members[0].type).k == MType::Array)) {
            init_memory(i_gep(ptr, air_t(t), {c_i32(0), c_i32(0)}), si.members[0].type, init);
            return;
        }
        if (init.kids.size() < si.members.size()) i_store(ptr, c_null(air_t(t)));  // the members left out are zero
        size_t m = 0;  // member the next element initializes (`.name =` moves it, as in C)
        for (size_t k = 0; k < init.kids.size(); ++k, ++m) {
            const Expr& kid = *init.kids[k];
            if (!kid.designator.empty()) {
                m = si.members.size();
                for (size_t j = 0; j < si.members.size(); ++j) {
                    if (si.members[j].name == kid.designator) m = j;
                }
                if (m == si.members.size()) fail(kid.loc, "'" + si.name + "' has no member '" + kid.designator + "'");
            }
            while (m < si.members.size() && si.members[m].gap()) ++m;
            if (m >= si.members.size()) fail(kid.loc, "too many initializers");
            const uint32_t p = i_gep(ptr, air_t(t), {c_i32(0), c_i32(static_cast<uint32_t>(m))});
            init_memory(p, si.members[m].type, kid);
        }
        return;
    }
    if (is_ptr_t(t) && init.kids.empty()) {
        i_store(ptr, c_null(air_t(t)));
        return;
    }
    if (is_num(t)) {
        std::vector<RVal> args;
        for (const auto& k : init.kids) args.push_back(rv(*k));
        LV dst;
        dst.k = LV::Mem;
        dst.t = t;
        dst.v = ptr;
        write(dst, construct(t, args, init.loc), init.loc);
        return;
    }
    fail(init.loc, "{ ... } initializer of " + type_str(t));
}

RVal Compiler::arith(const std::string& op, RVal a, RVal b, SrcLoc l) {
    if (is_mat(a.t) || is_mat(b.t)) return matrix_arith(op, a, b, l);
    if (is_simd_mat(a.t) && is_simd_mat(b.t) && op == "*") return simd_matrix_multiply(a.t, {a, b}, l);
    const bool bitwise = op == "&" || op == "|" || op == "^";
    const bool shift = op == "<<" || op == ">>";
    if (shift) {
        if (!is_num(a.t) || !is_num(b.t) || (!is_int_sk(sk(a.t)) && sk(a.t) != SK::Bool)) {
            fail(l, "operator " + op + " on " + type_str(a.t));
        }
        if (sk(a.t) == SK::Bool || (is_small_sk(sk(a.t)) && width(a.t) == 1)) a = convert(a, t_vec(SK::Int, width(a.t)), l);
        const int t = t_vec(sk(a.t), std::max(width(a.t), width(b.t)));
        a = convert(a, t, l);
        b = convert(b, t, l);
        const uint32_t opk = op == "<<" ? 7u : (is_signed_sk(sk(t)) ? 9u /* ashr */ : 8u /* lshr */);
        if (is_const(a.v) && is_const(b.v)) {  // derived function constants: `(mask >> 4) & 0xF`
            const std::vector<uint32_t> ca = const_comps(a.v, t), cb = const_comps(b.v, t);
            std::vector<uint32_t> out;
            for (size_t k = 0; k < ca.size(); ++k) {
                if (is_wide_sk(sk(t))) {
                    const uint64_t x = static_cast<uint64_t>(cnum(ca[k], sk(t)).i);
                    const uint32_t y = static_cast<uint32_t>(cnum(cb[k], sk(t)).i) & 63u;
                    CNum c;
                    c.i = opk == 9 ? static_cast<int64_t>(x) >> y : static_cast<int64_t>(opk == 7 ? x << y : x >> y);
                    out.push_back(make_scalar_const(sk(t), c));
                    continue;
                }
                const uint32_t x = static_cast<uint32_t>(cnum(ca[k], sk(t)).i);
                const uint32_t y = static_cast<uint32_t>(cnum(cb[k], sk(t)).i) & 31u;
                const uint32_t r = opk == 7 ? x << y : opk == 9 ? static_cast<uint32_t>(static_cast<int32_t>(x) >> y) : x >> y;
                CNum c;
                c.i = sk(t) == SK::Int ? static_cast<int32_t>(r) : static_cast<int64_t>(r);
                out.push_back(make_scalar_const(sk(t), c));
            }
            return {make_vec_const(t, out), t};
        }
        return {i_binop(opk, a.v, b.v, air_t(t)), t};
    }
    const int t = common_type(a.t, b.t, l, bitwise);
    a = convert(a, t, l);
    b = convert(b, t, l);
    const SK s = sk(t);
    uint32_t opk = 0;
    if (op == "+") {
        opk = 0;
    } else if (op == "-") {
        opk = 1;
    } else if (op == "*") {
        opk = 2;
    } else if (op == "/") {
        opk = is_int_sk(s) && !is_signed_sk(s) ? 3u : 4u;  // udiv / sdiv (fdiv for floats)
    } else if (op == "%") {
        opk = is_int_sk(s) && !is_signed_sk(s) ? 5u : 6u;  // urem / srem (frem for floats)
    } else if (bitwise) {
        if (is_float_sk(s)) fail(l, "operator " + op + " on " + type_str(t));
        opk = op == "&" ? 10u : op == "|" ? 11u : 12u;
    } else {
        fail(l, "unknown operator " + op);
    }
    if (s == SK::Bool && !bitwise) fail(l, "arithmetic on bool");
    // Constant folding (literals, and constants derived from function constants: `(mask >> 0) & 0xF`): float + - * /,
    // integer and bool arithmetic and bit operations. An integer division by zero is left to the GPU.
    if (is_const(a.v) && is_const(b.v) && (is_float_sk(s) ? opk <= 4 && opk != 3 : true)) {
        const std::vector<uint32_t> ca = const_comps(a.v, t), cb = const_comps(b.v, t);
        std::vector<uint32_t> out;
        bool folded = true;
        for (size_t k = 0; k < ca.size() && folded; ++k) {
            const CNum x = cnum(ca[k], s), y = cnum(cb[k], s);
            CNum r;
            if (is_float_sk(s)) {
                const float xf = static_cast<float>(x.f), yf = static_cast<float>(y.f);
                r.f = opk == 0 ? xf + yf : opk == 1 ? xf - yf : opk == 2 ? xf * yf : xf / yf;
            } else if (is_wide_sk(s)) {
                const uint64_t xu = static_cast<uint64_t>(x.i), yu = static_cast<uint64_t>(y.i);
                uint64_t ru = 0;
                switch (opk) {
                    case 0: ru = xu + yu; break;
                    case 1: ru = xu - yu; break;
                    case 2: ru = xu * yu; break;
                    case 3: folded = yu != 0; ru = folded ? xu / yu : 0; break;
                    case 4: folded = y.i != 0 && !(x.i == INT64_MIN && y.i == -1); ru = folded ? static_cast<uint64_t>(x.i / y.i) : 0; break;
                    case 5: folded = yu != 0; ru = folded ? xu % yu : 0; break;
                    case 6: folded = y.i != 0 && !(x.i == INT64_MIN && y.i == -1); ru = folded ? static_cast<uint64_t>(x.i % y.i) : 0; break;
                    case 10: ru = xu & yu; break;
                    case 11: ru = xu | yu; break;
                    default: ru = xu ^ yu; break;
                }
                r.i = static_cast<int64_t>(ru);
            } else {
                const uint32_t xu = static_cast<uint32_t>(x.i), yu = static_cast<uint32_t>(y.i);
                const int32_t xs = static_cast<int32_t>(xu), ys = static_cast<int32_t>(yu);
                uint32_t ru = 0;
                switch (opk) {
                    case 0: ru = xu + yu; break;
                    case 1: ru = xu - yu; break;
                    case 2: ru = xu * yu; break;
                    case 3: folded = yu != 0; ru = folded ? xu / yu : 0; break;
                    case 4: folded = ys != 0 && !(xs == INT32_MIN && ys == -1); ru = folded ? static_cast<uint32_t>(xs / ys) : 0; break;
                    case 5: folded = yu != 0; ru = folded ? xu % yu : 0; break;
                    case 6: folded = ys != 0 && !(xs == INT32_MIN && ys == -1); ru = folded ? static_cast<uint32_t>(xs % ys) : 0; break;
                    case 10: ru = xu & yu; break;
                    case 11: ru = xu | yu; break;
                    default: ru = xu ^ yu; break;
                }
                r.i = s == SK::Int ? static_cast<int32_t>(ru) : s == SK::Bool ? (ru & 1u) : static_cast<int64_t>(ru);
            }
            out.push_back(make_scalar_const(s, r));
        }
        if (folded) return scalar_int({make_vec_const(t, out), t}, l);
    }
    // A signed int product may not overflow in MSL (C++), so it carries nsw as Apple's compiler writes it: lower_binop
    // folds (x * C) / C only for such a product (Unity's HLSLcc instancing index, u_xlati0 * 6 ... / 6).
    const uint8_t flags = opk == 2 && s == SK::Int ? 2 : 0;
    return scalar_int({i_binop(opk, a.v, b.v, air_t(t), flags), t}, l);
}

RVal Compiler::compare(const std::string& op, RVal a, RVal b, SrcLoc l) {
    if (is_ptr_t(a.t)) a = address_of(a);
    if (is_ptr_t(b.t)) b = address_of(b);
    const int t = common_type(a.t, b.t, l, true);
    a = convert(a, t, l);
    b = convert(b, t, l);
    const SK s = sk(t);
    uint32_t pred = 0;
    if (is_float_sk(s)) {
        pred = op == "==" ? 1u : op == "!=" ? 14u : op == "<" ? 4u : op == "<=" ? 5u : op == ">" ? 2u : 3u;
    } else if (s == SK::Bool) {
        if (op != "==" && op != "!=") {
            a = convert(a, t_vec(SK::Int, width(t)), l);
            b = convert(b, t_vec(SK::Int, width(t)), l);
            return compare(op, a, b, l);
        }
        pred = op == "==" ? 32u : 33u;
    } else if (is_signed_sk(s)) {
        pred = op == "==" ? 32u : op == "!=" ? 33u : op == "<" ? 40u : op == "<=" ? 41u : op == ">" ? 38u : 39u;
    } else {
        pred = op == "==" ? 32u : op == "!=" ? 33u : op == "<" ? 36u : op == "<=" ? 37u : op == ">" ? 34u : 35u;
    }
    const int rt = t_vec(SK::Bool, width(t));
    if (is_const(a.v) && is_const(b.v)) {  // constants derived from function constants
        const std::vector<uint32_t> ca = const_comps(a.v, t), cb = const_comps(b.v, t);
        std::vector<uint32_t> out;
        for (size_t k = 0; k < ca.size(); ++k) {
            const CNum x = cnum(ca[k], s), y = cnum(cb[k], s);
            bool r = false;
            if (is_float_sk(s)) {
                const bool uno = std::isnan(x.f) || std::isnan(y.f);
                r = pred == 1 ? !uno && x.f == y.f : pred == 14 ? uno || x.f != y.f : pred == 4 ? !uno && x.f < y.f
                  : pred == 5 ? !uno && x.f <= y.f : pred == 2 ? !uno && x.f > y.f : !uno && x.f >= y.f;
            } else {
                // cnum: an int's value sign-extended, a uint's zero-extended, a ulong's 64 bits.
                const uint64_t xu = static_cast<uint64_t>(x.i), yu = static_cast<uint64_t>(y.i);
                const int64_t xs = x.i, ys = y.i;
                switch (pred) {
                    case 32: r = xu == yu; break;
                    case 33: r = xu != yu; break;
                    case 34: r = xu > yu; break;
                    case 35: r = xu >= yu; break;
                    case 36: r = xu < yu; break;
                    case 37: r = xu <= yu; break;
                    case 38: r = xs > ys; break;
                    case 39: r = xs >= ys; break;
                    case 40: r = xs < ys; break;
                    default: r = xs <= ys; break;
                }
            }
            out.push_back(c_bool(r));
        }
        return {make_vec_const(rt, out), rt};
    }
    return {i_cmp(pred, a.v, b.v, air_t(t), air_t(rt)), rt};
}

// Matrix operators (GLSL shaders translated by ANGLE: `uMVP * a_position`): m * v, v * m, m * m, the scalar ones and
// + / - between matrices, column by column.
RVal Compiler::matrix_arith(const std::string& op, RVal a, RVal b, SrcLoc l) {
    const bool ma = is_mat(a.t), mb = is_mat(b.t);
    const int mt = ma ? a.t : b.t;
    const uint32_t cols = ty(mt).n, rows = width(ty(mt).elem);
    const SK s = sk(ty(mt).elem);
    auto lane = [&](RVal v, uint32_t k) { return width(v.t) == 1 ? v : swizzle_rv(v, {static_cast<uint8_t>(k)}); };
    if (op == "*" && ma && !mb && is_num(b.t) && width(b.t) == cols && cols > 1) {  // m * v: sum of v[i] * col i
        const RVal v = convert(b, t_vec(s, cols), l);
        RVal acc = arith("*", mat_col(a, 0), lane(v, 0), l);
        for (uint32_t c = 1; c < cols; ++c) acc = arith("+", acc, arith("*", mat_col(a, c), lane(v, c), l), l);
        return acc;
    }
    if (op == "*" && mb && !ma && is_num(a.t) && width(a.t) == rows && rows > 1) {  // v * m: dot(v, col j)
        const RVal v = convert(a, t_vec(s, rows), l);
        std::vector<RVal> comps;
        for (uint32_t c = 0; c < cols; ++c) {
            const RVal p = arith("*", v, mat_col(b, c), l);
            RVal sum = lane(p, 0);
            for (uint32_t k = 1; k < rows; ++k) sum = arith("+", sum, lane(p, k), l);
            comps.push_back(sum);
        }
        return construct(t_vec(s, cols), comps, l);
    }
    if (op == "*" && ma && mb) {  // m * n: column j is m * (col j of n)
        if (ty(b.t).n == 0 || width(ty(b.t).elem) != cols) fail(l, type_str(a.t) + " * " + type_str(b.t));
        std::vector<RVal> out;
        for (uint32_t c = 0; c < ty(b.t).n; ++c) out.push_back(matrix_arith("*", a, mat_col(b, c), l));
        return mat_build(t_mat(s, ty(b.t).n, rows), out);
    }
    const bool scalar_other = (ma && !mb && is_num(b.t) && width(b.t) == 1) || (mb && !ma && is_num(a.t) && width(a.t) == 1);
    if (scalar_other && (op == "*" || (op == "/" && ma) || op == "+" || op == "-")) {
        std::vector<RVal> out;
        for (uint32_t c = 0; c < cols; ++c) {
            out.push_back(ma ? arith(op, mat_col(a, c), convert(b, t_scalar(s), l), l)
                             : arith(op, convert(a, t_scalar(s), l), mat_col(b, c), l));
        }
        return mat_build(mt, out);
    }
    if (ma && mb && a.t == b.t && (op == "+" || op == "-")) {
        std::vector<RVal> out;
        for (uint32_t c = 0; c < cols; ++c) out.push_back(arith(op, mat_col(a, c), mat_col(b, c), l));
        return mat_build(mt, out);
    }
    fail(l, "operator " + op + " on " + type_str(a.t) + " and " + type_str(b.t));
}

// floatCxR(s): s on the diagonal; floatCxR(col0, ..., colC-1); floatCxR(C*R scalars, column by column);
// floatCxR(m): a copy (or the other precision).
RVal Compiler::construct_matrix(int to, const std::vector<RVal>& args, SrcLoc l) {
    const uint32_t cols = ty(to).n, rows = width(ty(to).elem);
    const SK s = sk(ty(to).elem);
    const int colt = ty(to).elem;
    std::vector<RVal> out;
    if (args.size() == 1 && is_mat(args[0].t) && ty(args[0].t).n == cols && width(ty(args[0].t).elem) == rows) {
        for (uint32_t c = 0; c < cols; ++c) out.push_back(convert(mat_col(args[0], c), colt, l));
        return mat_build(to, out);
    }
    if (args.size() == 1 && is_num(args[0].t) && width(args[0].t) == 1) {
        const RVal d = convert(args[0], t_scalar(s), l);
        const RVal zero{make_scalar_const(s, CNum{}), t_scalar(s)};
        for (uint32_t c = 0; c < cols; ++c) {
            std::vector<RVal> lanes;
            for (uint32_t r = 0; r < rows; ++r) lanes.push_back(r == c ? d : zero);
            out.push_back(construct(colt, lanes, l));
        }
        return mat_build(to, out);
    }
    std::vector<RVal> comps;  // every argument split into scalars, column-major
    for (const RVal& a : args) {
        if (!is_num(a.t)) fail(l, type_str(to) + " constructor argument of type " + type_str(a.t));
        for (uint32_t k = 0; k < width(a.t); ++k) {
            comps.push_back(convert(width(a.t) == 1 ? a : swizzle_rv(a, {static_cast<uint8_t>(k)}), t_scalar(s), l));
        }
    }
    if (comps.size() != cols * rows) {
        fail(l, type_str(to) + " constructor with " + std::to_string(comps.size()) + " components");
    }
    for (uint32_t c = 0; c < cols; ++c) {
        out.push_back(construct(colt, std::vector<RVal>(comps.begin() + c * rows, comps.begin() + (c + 1) * rows), l));
    }
    return mat_build(to, out);
}

RVal Compiler::construct(int to, const std::vector<RVal>& args, SrcLoc l) {
    if (is_mat(to)) return construct_matrix(to, args, l);
    if (!is_num(to)) fail(l, "constructor of " + type_str(to) + " is not supported");
    const uint32_t n = width(to);
    const SK s = sk(to);
    if (args.empty()) return {make_vec_const(to, std::vector<uint32_t>(n, make_scalar_const(s, CNum{}))), to};
    if (args.size() == 1 && is_num(args[0].t) && (width(args[0].t) == 1 || width(args[0].t) == n)) {
        return convert(args[0], to, l);
    }
    if (args.size() == 1 && is_ptr_t(args[0].t) && is_wide_sk(s) && n == 1) return convert(address_of(args[0]), to, l);
    if (n == 1) fail(l, "scalar constructor with " + std::to_string(args.size()) + " arguments");
    std::vector<RVal> comps;  // scalar components of the target kind
    for (const RVal& a : args) {
        if (!is_num(a.t)) fail(l, "constructor argument of type " + type_str(a.t));
        const RVal c = convert(a, t_vec(s, width(a.t)), l);
        if (width(c.t) == 1) {
            comps.push_back(c);
            continue;
        }
        for (uint32_t k = 0; k < width(c.t); ++k) {
            comps.push_back(swizzle_rv(c, {static_cast<uint8_t>(k)}));
        }
    }
    if (comps.size() != n) {
        fail(l, type_str(to) + " constructor with " + std::to_string(comps.size()) + " components");
    }
    bool all_const = true;
    for (const RVal& c : comps) all_const = all_const && is_const(c.v);
    if (all_const) {
        std::vector<uint32_t> cs;
        for (const RVal& c : comps) cs.push_back(c.v);
        return {make_vec_const(to, cs), to};
    }
    const uint32_t va = air_t(to);
    uint32_t v = c_undef(va);
    for (uint32_t k = 0; k < n; ++k) v = i_insert(v, comps[k].v, k, va);
    return {v, to};
}

RVal Compiler::math(const std::string& base, const std::vector<RVal>& args, int t) {
    std::vector<uint32_t> vs;
    for (const RVal& a : args) vs.push_back(a.v);
    return {i_call("air." + base + "." + suffix(t), air_t(t), vs), t};
}

uint32_t Compiler::mem_flags(const Expr& e, const std::string& fn) {
    if (e.kind == Expr::Binary && e.name == "|") return mem_flags(*e.kids[0], fn) | mem_flags(*e.kids[1], fn);
    if (e.kind == Expr::Scoped) {
        static const std::pair<const char*, uint32_t> kFlags[] = {
            {"mem_flags::mem_none", 0}, {"mem_flags::mem_device", 1}, {"mem_flags::mem_threadgroup", 2},
            {"mem_flags::mem_texture", 4}, {"mem_flags::mem_object_data", 16}};
        for (const auto& [n, v] : kFlags) {
            if (e.name == n) return v;
        }
    }
    fail(e.loc, fn + " takes mem_flags::mem_none / mem_device / mem_threadgroup / mem_texture / mem_object_data");
}

// Standard library functions. `handled` false: not a built-in name.
RVal Compiler::call_builtin(const std::string& name, const Expr& call, SrcLoc l, bool& handled) {
    handled = true;
    const size_t argc = call.kids.size() - 1;
    auto arg = [&](size_t k) { return rv(*call.kids[k + 1]); };
    auto need = [&](size_t n) {
        if (argc != n) fail(l, name + " takes " + std::to_string(n) + " arguments, " + std::to_string(argc) + " given");
    };
    // Float types of the arguments' common width (ints convert to float).
    auto float_args = [&](size_t n, std::vector<RVal>& out) -> int {
        need(n);
        int t = -1;
        for (size_t k = 0; k < n; ++k) {
            RVal a = arg(k);
            if (!is_num(a.t)) fail(l, name + " argument of type " + type_str(a.t));
            out.push_back(a);
            const int ft = t_vec(sk(a.t) == SK::Half ? SK::Half : SK::Float, width(a.t));
            t = t < 0 ? ft : common_type(t, ft, l, false);
        }
        for (auto& a : out) a = convert(a, t, l);
        return t;
    };
    static const std::set<std::string> kUnaryFloat = {
        "exp2", "log2", "rsqrt", "sqrt", "fract", "floor", "ceil", "sin", "cos", "tan", "trunc", "round", "rint",
        "saturate", "exp", "log", "asin", "acos", "atan", "sinh", "cosh", "tanh", "sign", "exp10", "log10"};
    if (kUnaryFloat.count(name)) {
        std::vector<RVal> a;
        const int t = float_args(1, a);
        return math(name, a, t);
    }
    // sincos(x, thread T& c): returns sin(x), writes cos(x) to c (Civilization VI 1.4.6's generated MSL:
    // `float cosTemp21; r0.x = sincos(r0.x, cosTemp21);`).
    if (name == "sincos") {
        need(2);
        const RVal x = arg(0);
        if (!is_num(x.t)) fail(l, "sincos argument of type " + type_str(x.t));
        const int t = t_vec(sk(x.t) == SK::Half ? SK::Half : SK::Float, width(x.t));
        const RVal xv = convert(x, t, l);
        const LV c = eval(*call.kids[2]);
        write(c, math("cos", {xv}, t), l);
        return math("sin", {xv}, t);
    }
    if (name == "dfdx" || name == "dfdy" || name == "fwidth") {
        if (stage_ != ShaderStage::Fragment) fail(l, name + " outside a fragment function");
        std::vector<RVal> a;
        const int t = float_args(1, a);
        return math(name, a, t);
    }
    if (name == "pow" || name == "powr" || name == "atan2" || name == "step" || name == "fmod" || name == "fmin" ||
        name == "fmax") {
        std::vector<RVal> a;
        const int t = float_args(2, a);
        return math(name == "powr" ? "pow" : name, a, t);
    }
    if (name == "fma" || name == "mix" || name == "smoothstep" || name == "fclamp") {
        std::vector<RVal> a;
        const int t = float_args(3, a);
        return math(name == "fclamp" ? "clamp" : name, a, t);
    }
    if (name == "abs") {
        need(1);
        RVal a = arg(0);
        if (!is_num(a.t)) fail(l, "abs of " + type_str(a.t));
        if (is_float_sk(sk(a.t))) return math("fabs", {a}, a.t);
        if (is_int_sk(sk(a.t)) && !is_signed_sk(sk(a.t))) return a;  // ushort: until 2026-12-09 a signed abs (65535 -> 1)
        if (sk(a.t) == SK::Bool) fail(l, "abs of bool");
        if (sk(a.t) == SK::Char || sk(a.t) == SK::Long) fail(l, "abs of " + type_str(a.t) + " is not supported");
        return {i_call("air.abs.s." + suffix(a.t), air_t(a.t), {a.v}), a.t};
    }
    // get_num_samples(): the render target's sample count, which a shader cannot ask for in Vulkan: 1 (ANGLE's
    // alpha-to-coverage emulation).
    if (name == "get_num_samples") {
        need(0);
        return {c_i32(1), t_scalar(SK::UInt)};
    }
    // get_sample_position(i): where sample i of the render target lies in the pixel, 0 .. 1 (call_get_sample_position).
    if (name == "get_sample_position") {
        need(1);
        if (stage_ != ShaderStage::Fragment) fail(l, name + " outside a fragment function");
        const RVal i = convert(arg(0), t_scalar(SK::UInt), l);
        const int rt = t_vec(SK::Float, 2);
        return {i_call("air.get_sample_position.v2f32", air_t(rt), {i.v, c_i32(0)}), rt};
    }
    if (name.rfind("simdgroup_", 0) == 0 && name != "simdgroup_barrier") {
        const RVal r = simd_matrix_call(name, call, l);
        if (r.t >= 0) return r;
    }
    if (name == "make_filled_simdgroup_matrix") {
        need(1);
        const std::vector<std::string>& ta = call.kids[0]->cast_type().targs;
        if (ta.size() != 3 || (ta[0] != "half" && ta[0] != "float") || ta[1] != "8" || ta[2] != "8") {
            fail(l, name + " takes <half, 8, 8> or <float, 8, 8>");
        }
        const SK s = ta[0] == "half" ? SK::Half : SK::Float;
        const int mt = t_simd_mat(s);
        const char* sfx = s == SK::Half ? "f16" : "f32";
        return {i_call(std::string("air.simdgroup_matrix_8x8_init_filled.v64") + sfx + "." + sfx, air_t(mt), {convert(arg(0), t_scalar(s), l).v}), mt};
    }
    // unpack_snorm4x8_to_float / unpack_unorm4x8_to_float (ANGLE reads its flipXY uniform with the first): the four
    // bytes of a uint, lowest first, as normalized floats.
    if (name == "unpack_snorm4x8_to_float" || name == "unpack_unorm4x8_to_float") {
        need(1);
        const bool snorm = name[7] == 's';
        const RVal x = convert(arg(0), t_scalar(snorm ? SK::Int : SK::UInt), l);
        auto ic = [&](uint32_t v) { return RVal{c_i32(v), t_scalar(SK::Int)}; };
        auto fc = [&](double v) { return RVal{make_scalar_const(SK::Float, CNum{v, 0}), t_scalar(SK::Float)}; };
        std::vector<RVal> comps;
        for (uint32_t k = 0; k < 4; ++k) {
            RVal b;
            if (snorm) {  // sign-extended byte k: (x << (24 - 8k)) >> 24, arithmetic
                b = arith(">>", arith("<<", x, ic(24 - 8 * k), l), ic(24), l);
            } else {
                b = arith("&", arith(">>", x, ic(8 * k), l), RVal{c_i32(0xFFu), t_scalar(SK::UInt)}, l);
            }
            RVal f = arith("/", convert(b, t_scalar(SK::Float), l), fc(snorm ? 127.0 : 255.0), l);
            if (snorm) f = math("clamp", {f, fc(-1.0), fc(1.0)}, t_scalar(SK::Float));  // -128 reads as -1
            comps.push_back(f);
        }
        return construct(t_vec(SK::Float, 4), comps, l);
    }
    // The other packed formats, as Apple's compiler calls them (air_lower_builtins.cpp, call_pack_unpack).
    {
        struct Pack {
            const char* name;
            const char* air;
            uint32_t n;
        };
        static const Pack kPacks[] = {
            {"unpack_unorm2x16_to_float", "air.unpack.unorm2x16.v2f32", 2},
            {"unpack_snorm2x16_to_float", "air.unpack.snorm2x16.v2f32", 2},
            {"unpack_unorm10a2_to_float", "air.unpack.unorm.rgb10a2.v4f32", 4},
            {"pack_float_to_unorm4x8", "air.pack.unorm4x8.v4f32", 4},
            {"pack_float_to_snorm4x8", "air.pack.snorm4x8.v4f32", 4},
            {"pack_float_to_unorm2x16", "air.pack.unorm2x16.v2f32", 2},
            {"pack_float_to_snorm2x16", "air.pack.snorm2x16.v2f32", 2},
            {"pack_float_to_unorm10a2", "air.pack.unorm.rgb10a2.v4f32", 4}};
        for (const Pack& p : kPacks) {
            if (name != p.name) continue;
            need(1);
            const int u1 = t_scalar(SK::UInt), ft = t_vec(SK::Float, p.n);
            const bool unpack = name[0] == 'u';
            const RVal x = convert(arg(0), unpack ? u1 : ft, l);
            const int rt = unpack ? ft : u1;
            return {i_call(p.air, air_t(rt), {x.v}), rt};
        }
    }
    // SIMD-group functions. simd_ballot() gives a simd_vote, spelt ulong by the parser: bit i is lane i's.
    if (name == "simd_ballot") {
        need(1);
        const RVal x = to_scalar_bool(arg(0), l);
        const int rt = t_scalar(SK::ULong);
        return {i_call("air.simd_ballot.i64", air_t(rt), {x.v}), rt};
    }
    if (name == "simd_any" || name == "simd_all") {
        need(1);
        const RVal x = to_scalar_bool(arg(0), l);
        return {i_call("air." + name, air_t(x.t), {x.v}), x.t};
    }
    static const std::map<std::string, const char*> kLaneOps = {
        {"simd_shuffle", "simd_shuffle"}, {"simd_broadcast", "simd_shuffle"}, {"simd_shuffle_xor", "simd_shuffle_xor"},
        {"simd_shuffle_up", "simd_shuffle_up"}, {"simd_shuffle_down", "simd_shuffle_down"},
        {"quad_shuffle_xor", "quad_shuffle_xor"}, {"quad_broadcast", "quad_broadcast"}};
    if (const auto it = kLaneOps.find(name); it != kLaneOps.end()) {
        need(2);
        const RVal x = arg(0), lane = convert(arg(1), t_scalar(SK::UShort), l);
        if (!is_num(x.t) || sk(x.t) == SK::Bool || sk_bits(sk(x.t)) > 32) fail(l, name + " of " + type_str(x.t));
        return {i_call(std::string("air.") + it->second + "." + suffix(x.t), air_t(x.t), {x.v, lane.v}), x.t};
    }
    if (name == "simd_broadcast_first") {
        need(1);
        const RVal x = arg(0);
        if (!is_num(x.t) || sk(x.t) == SK::Bool || sk_bits(sk(x.t)) > 32) fail(l, name + " of " + type_str(x.t));
        return {i_call("air.simd_broadcast_first." + suffix(x.t), air_t(x.t), {x.v}), x.t};
    }
    static const std::set<std::string> kReduce = {"simd_sum", "simd_min", "simd_max", "simd_and", "simd_or", "simd_xor", "simd_prefix_exclusive_sum", "simd_prefix_inclusive_sum"};
    if (kReduce.count(name)) {
        need(1);
        const RVal x = arg(0);
        const bool bits = name == "simd_and" || name == "simd_or" || name == "simd_xor";
        if (!is_num(x.t) || sk_bits(sk(x.t)) != 32 || sk(x.t) == SK::Bool || (bits && is_float_sk(sk(x.t)))) fail(l, name + " of " + type_str(x.t));
        const std::string sg = is_float_sk(sk(x.t)) ? "." : sk(x.t) == SK::UInt ? ".u." : ".s.";
        const bool incl = name == "simd_prefix_inclusive_sum";
        const RVal r{i_call("air." + (incl ? "simd_prefix_exclusive_sum" : name) + sg + suffix(x.t), air_t(x.t), {x.v}), x.t};
        return incl ? arith("+", r, x, l) : r;
    }
    if (name == "divide") {
        std::vector<RVal> a;
        (void)float_args(2, a);
        return arith("/", a[0], a[1], l);
    }
    if (name == "mulhi") {
        need(2);
        RVal a = arg(0), b = arg(1);
        const int t = common_type(a.t, b.t, l, false);
        if (!is_num(t) || (sk(t) != SK::Int && sk(t) != SK::UInt)) fail(l, name + " of " + type_str(t));
        const int wide = t_scalar(sk(t) == SK::UInt ? SK::ULong : SK::Long), one = t_scalar(sk(t));
        a = convert(a, t, l);
        b = convert(b, t, l);
        std::vector<RVal> hi;
        for (uint8_t k = 0; k < width(t); ++k) {
            const RVal p = arith("*", convert(swizzle_rv(a, {k}), wide, l), convert(swizzle_rv(b, {k}), wide, l), l);
            hi.push_back(convert(arith(">>", p, {c_i32(32), t_scalar(SK::Int)}, l), one, l));
        }
        return hi.size() == 1 ? hi[0] : construct(t, hi, l);
    }
    if (name == "simd_active_threads_mask") {
        need(0);
        const int rt = t_scalar(SK::ULong);
        return {i_call("air.simd_active_threads_mask.i64", air_t(rt), {}), rt};
    }
    if (name == "simd_is_helper_thread") {
        need(0);
        const int rt = t_scalar(SK::Bool);
        return {i_call("air.simd_is_helper_thread", air_t(rt), {}), rt};
    }
    if (name == "quad_any" || name == "quad_all") {
        need(1);
        const RVal x = convert(to_scalar_bool(arg(0), l), t_scalar(SK::UInt), l);
        RVal r = x;
        for (int k = 0; k < 4; ++k) {
            const RVal q{i_call("air.quad_broadcast.i32", air_t(x.t), {x.v, convert({c_i32(k), t_scalar(SK::Int)}, t_scalar(SK::UShort), l).v}), x.t};
            r = k == 0 ? q : arith(name == "quad_any" ? "|" : "&", r, q, l);
        }
        return to_scalar_bool(r, l);
    }
    if (name == "simd_is_first") {
        need(0);
        const int rt = t_scalar(SK::Bool);
        return {i_call("air.simd_is_first", air_t(rt), {}), rt};
    }
    if (name == "min" || name == "max" || name == "clamp") {
        const size_t n = name == "clamp" ? 3 : 2;
        need(n);
        std::vector<RVal> a;
        int t = -1;
        for (size_t k = 0; k < n; ++k) {
            a.push_back(arg(k));
            t = t < 0 ? a.back().t : common_type(t, a.back().t, l, false);
        }
        for (auto& x : a) x = convert(x, t, l);
        if (is_float_sk(sk(t))) return math(name == "clamp" ? "clamp" : (name == "min" ? "fmin" : "fmax"), a, t);
        if (sk_bits(sk(t)) != 32) fail(l, name + " of " + type_str(t) + " is not supported");
        const std::string sg = sk(t) == SK::UInt ? ".u." : ".s.";
        std::vector<uint32_t> vs;
        for (auto& x : a) vs.push_back(x.v);
        return {i_call("air." + name + sg + suffix(t), air_t(t), vs), t};
    }
    if (name == "dot") {
        std::vector<RVal> a;
        const int t = float_args(2, a);
        if (width(t) < 2) return arith("*", a[0], a[1], l);  // GLSL dot(float, float), as ANGLE_dot passes it
        const int rt = t_scalar(sk(t));
        return {i_call("air.dot." + suffix(t), air_t(rt), {a[0].v, a[1].v}), rt};
    }
    if (name == "length" || name == "normalize" || name == "distance") {
        std::vector<RVal> a;
        const int t = float_args(name == "distance" ? 2 : 1, a);
        const RVal v = name == "distance" ? arith("-", a[0], a[1], l) : a[0];
        const int st = t_scalar(sk(t));
        RVal d = width(t) > 1 ? RVal{i_call("air.dot." + suffix(t), air_t(st), {v.v, v.v}), st} : arith("*", v, v, l);
        if (name == "normalize") {
            const RVal r = math("rsqrt", {d}, st);
            return arith("*", v, r, l);
        }
        return math("sqrt", {d}, st);
    }
    if (name == "cross") {
        std::vector<RVal> a;
        const int t = float_args(2, a);
        if (width(t) != 3) fail(l, "cross needs 3-component vectors");
        const RVal ayzx = swizzle_rv(a[0], {1, 2, 0}), azxy = swizzle_rv(a[0], {2, 0, 1});
        const RVal byzx = swizzle_rv(a[1], {1, 2, 0}), bzxy = swizzle_rv(a[1], {2, 0, 1});
        return arith("-", arith("*", ayzx, bzxy, l), arith("*", azxy, byzx, l), l);
    }
    if (name == "transpose") {
        need(1);
        const RVal m = arg(0);
        if (!is_mat(m.t)) fail(l, "transpose of " + type_str(m.t));
        const uint32_t cols = ty(m.t).n, rows = width(ty(m.t).elem);
        const SK s = sk(ty(m.t).elem);
        std::vector<RVal> from, to;
        for (uint32_t c = 0; c < cols; ++c) from.push_back(mat_col(m, c));
        for (uint32_t r = 0; r < rows; ++r) {
            std::vector<RVal> lanes;
            for (const RVal& c : from) lanes.push_back(swizzle_rv(c, {static_cast<uint8_t>(r)}));
            to.push_back(construct(t_vec(s, cols), lanes, l));
        }
        return mat_build(t_mat(s, rows, cols), to);
    }
    if (name == "determinant") {
        need(1);
        const RVal m = arg(0);
        if (!is_mat(m.t) || ty(m.t).n != width(ty(m.t).elem)) fail(l, "determinant of " + type_str(m.t));
        const uint32_t n = ty(m.t).n;
        std::vector<RVal> cols;
        for (uint32_t c = 0; c < n; ++c) cols.push_back(mat_col(m, c));
        const auto at = [&](uint32_t c, uint32_t r) { return swizzle_rv(cols[c], {static_cast<uint8_t>(r)}); };
        // Of columns a and b in rows r and q.
        const auto two = [&](uint32_t a, uint32_t b, uint32_t r, uint32_t q) {
            return arith("-", arith("*", at(a, r), at(b, q), l), arith("*", at(b, r), at(a, q), l), l);
        };
        if (n == 2) return two(0, 1, 0, 1);
        // Of three columns from c0 on, without the row `skip`.
        const auto three = [&](uint32_t c0, uint32_t skip) {
            uint32_t r[4] = {}, k = 0;
            for (uint32_t i = 0; i < n; ++i) {
                if (i != skip) r[k++] = i;
            }
            const RVal x = arith("*", at(c0, r[0]), two(c0 + 1, c0 + 2, r[1], r[2]), l);
            const RVal y = arith("*", at(c0, r[1]), two(c0 + 1, c0 + 2, r[0], r[2]), l);
            const RVal z = arith("*", at(c0, r[2]), two(c0 + 1, c0 + 2, r[0], r[1]), l);
            return arith("+", arith("-", x, y, l), z, l);
        };
        if (n == 3) return three(0, 3);
        RVal d = arith("*", at(0, 0), three(1, 0), l);
        for (uint32_t r = 1; r < 4; ++r) d = arith(r & 1 ? "-" : "+", d, arith("*", at(0, r), three(1, r), l), l);
        return d;
    }
    if (name == "reflect") {
        std::vector<RVal> a;
        const int t = float_args(2, a);
        const int st = t_scalar(sk(t));
        const RVal d = width(t) > 1 ? RVal{i_call("air.dot." + suffix(t), air_t(st), {a[1].v, a[0].v}), st}
                                    : arith("*", a[1], a[0], l);
        const RVal two_d = arith("*", d, {make_scalar_const(sk(t), CNum{2.0, 2}), st}, l);
        return arith("-", a[0], arith("*", a[1], two_d, l), l);
    }
    if (name == "select") {
        need(3);
        RVal a = arg(0), b = arg(1), c = arg(2);
        const int t = common_type(a.t, b.t, l, true);
        a = convert(a, t, l);
        b = convert(b, t, l);
        c = to_bool(c, l);
        if (width(c.t) == 1 && width(t) > 1) c = splat(c, width(t));
        if (width(c.t) != width(t)) fail(l, "select condition width does not match its operands");
        return {i_select(c.v, b.v, a.v, air_t(t)), t};
    }
    if (name == "any" || name == "all") {
        need(1);
        const RVal a = to_bool(arg(0), l);
        if (width(a.t) == 1) return a;
        const int rt = t_scalar(SK::Bool);
        return {i_call("air." + name + "." + suffix(a.t), air_t(rt), {a.v}), rt};
    }
    if (name == "discard_fragment") {
        need(0);
        if (stage_ != ShaderStage::Fragment) fail(l, "discard_fragment outside a fragment function");
        i_call("air.discard_fragment", a_void(), {});
        return {~0u, t_void()};
    }
    if (name.rfind("atomic_", 0) == 0 && name.size() > 9 && name.compare(name.size() - 9, 9, "_explicit") == 0) {
        // atomic_fetch_<op>_explicit(device atomic_uint* p, v, order) / atomic_exchange / atomic_load / atomic_store:
        // air.atomic.global.<op>.<u|s>.i32(ptr, value, order, scope, volatile). Loads are an atomic OR of 0, stores an
        // exchange whose result is dropped. Every order is executed as relaxed with device scope (Unity uses relaxed).
        const std::string op = name.substr(7, name.size() - 16);
        if (op == "compare_exchange_weak") {
            // (p, thread T* expected, desired, order, order): whether *p was *expected; *expected gets what was there.
            need(5);
            const LV p = eval(*call.kids[1]);
            if (p.k != LV::BufPtr || (p.as != 1 && p.as != 3) || p.view_t >= 0 || p.part_t >= 0 || !is_num(p.t) || width(p.t) != 1 ||
                (sk(p.t) != SK::Int && sk(p.t) != SK::UInt)) {
                fail(l, name + " needs a device / threadgroup pointer to an atomic_int / atomic_uint");
            }
            const Expr& ee = *call.kids[2];
            const LV want = ee.kind == Expr::Unary && ee.name == "&" ? eval_place(*ee.kids[0]) : LV{};
            if (want.k != LV::Mem || want.as != 0 || !want.swz.empty() || !is_num(want.t) || width(want.t) != 1 ||
                (sk(want.t) != SK::Int && sk(want.t) != SK::UInt)) {
                fail(l, name + " needs the address of a local int / uint");
            }
            const RVal expected{i_load(want.v, want.t), want.t};
            const uint32_t desired = convert(arg(2), p.t, l).v;
            const RVal was{i_call(std::string("air.atomic.") + (p.as == 3 ? "local" : "global") + ".cmpxchg.weak.i32", air_t(p.t),
                                  {p.v, want.v, desired, c_i32(0), c_i32(0), c_i32(2 /* device */), c_bool(true)}), p.t};
            return compare("==", convert(was, want.t, l), expected, l);
        }
        std::string air_op;
        if (op == "fetch_add" || op == "fetch_sub" || op == "fetch_and" || op == "fetch_or" || op == "fetch_xor" ||
            op == "fetch_min" || op == "fetch_max") {
            air_op = op.substr(6);
        } else if (op == "exchange" || op == "store") {
            air_op = "xchg";
        } else if (op == "load") {
            air_op = "or";
        } else {
            fail(l, "built-in function '" + name + "' is not supported");
        }
        need(op == "load" ? 2 : 3);
        const LV p = eval(*call.kids[1]);
        if (p.k != LV::BufPtr || (p.as != 1 && p.as != 3) || p.part_t >= 0) fail(l, name + " needs a device / threadgroup atomic pointer");
        if (is_num(p.t) && width(p.t) == 1 && sk(p.t) == SK::Float && p.view_t < 0) {
            // atomic_float: a sum in device memory; its other operations move 32 bits about.
            const std::string space = p.as == 3 ? "air.atomic.local." : "air.atomic.global.";
            const std::vector<uint32_t> tail = {c_i32(0 /* relaxed */), c_i32(2 /* device */), c_bool(true)};
            const auto atomic = [&](const std::string& fn, int t, uint32_t v) {
                return RVal{i_call(space + fn, air_t(t), {p.v, v, tail[0], tail[1], tail[2]}), t};
            };
            if (op == "fetch_add" || op == "fetch_sub") {
                if (p.as != 1) fail(l, name + " on an atomic_float outside device memory");
                return atomic(air_op + ".f32", p.t, convert(arg(1), p.t, l).v);
            }
            if (op != "load" && op != "store" && op != "exchange") fail(l, name + " on an atomic_float");
            if (p.as == 3) {
                if (op == "load") fail(l, name + " on an atomic_float in threadgroup memory is not supported");
                const RVal was = atomic("xchg.f32", p.t, convert(arg(1), p.t, l).v);
                return op == "store" ? RVal{~0u, t_void()} : was;
            }
            const int u = t_scalar(SK::UInt);
            const RVal was = op == "load" ? atomic("or.u.i32", u, c_i32(0))
                                          : atomic("xchg.u.i32", u, i_cast(11 /* bitcast */, convert(arg(1), p.t, l).v, air_t(u)));
            if (op == "store") return {~0u, t_void()};
            return {i_cast(11 /* bitcast */, was.v, air_t(p.t)), p.t};
        }
        if (!is_num(p.t) || width(p.t) != 1 || (sk(p.t) != SK::Int && sk(p.t) != SK::UInt)) {
            fail(l, name + " on " + type_str(p.t) + " (atomic_int / atomic_uint / atomic_float only)");
        }
        const int vt = p.t;
        const uint32_t val = op == "load" ? c_i32(0) : convert(arg(1), vt, l).v;
        const std::string fn = std::string("air.atomic.") + (p.as == 3 ? "local." : "global.") + air_op +
                               (sk(vt) == SK::Int ? ".s.i32" : ".u.i32");
        const uint32_t r = i_call(fn, air_t(vt), {p.v, val, c_i32(0 /* relaxed */), c_i32(2 /* device */), c_bool(true)});
        if (op == "store") return {~0u, t_void()};
        return {r, vt};
    }
    if (name == "popcount" || name == "clz" || name == "ctz" || name == "reverse_bits") {
        // Integer bit counts, lane-wise, of the argument's type (air.popcount.i32 / air.clz.v2i32 ...).
        need(1);
        const RVal a = arg(0);
        if (!is_num(a.t) || (sk(a.t) != SK::Int && sk(a.t) != SK::UInt)) fail(l, name + " of " + type_str(a.t));
        return {i_call("air." + name + "." + suffix(a.t), air_t(a.t), {a.v}), a.t};
    }
    if (name == "threadgroup_barrier" || name == "simdgroup_barrier") {
        // threadgroup_barrier(mem_flags::mem_threadgroup [| ...]) -> air.wg.barrier(i32 flags, i32 1) as Apple's compiler
        // emits it (mem_device 1, mem_threadgroup 2, mem_texture 4; air_lower_builtins.cpp call_barrier).
        if (!in_threadgroup()) fail(l, name + " outside a kernel, mesh or object function");
        need(1);
        const uint32_t fl = mem_flags(*call.kids[1], name);
        i_call(name == "threadgroup_barrier" ? "air.wg.barrier" : "air.simdgroup.barrier", a_void(),
               {c_i32(fl), c_i32(1)});
        return {~0u, t_void()};
    }
    // atomic_thread_fence(mem_flags, memory_order [, thread_scope]): every order and scope is one full fence.
    if (name == "atomic_thread_fence") {
        if (argc < 1 || argc > 3) fail(l, name + " takes the memory flags, an order and a scope");
        i_call("air.atomic.fence", a_void(), {c_i32(mem_flags(*call.kids[1], name)), c_i32(5 /* seq_cst */), c_i32(2 /* device */)});
        return {~0u, t_void()};
    }
    // extract_bits(x, uint offset, uint bits) / insert_bits(base, insert, uint offset, uint bits) on 32-bit integer
    // scalars / vectors (Civilization VI 1.4.6's BC compression kernels), with shifts and masks: bits 0 extracts 0 and
    // inserts nothing, bits 32 the whole value. A signed extract sign-extends the field.
    if (name == "extract_bits" || name == "insert_bits") {
        const bool ins = name == "insert_bits";
        need(ins ? 4 : 3);
        RVal x = arg(0);
        if (!is_num(x.t) || (sk(x.t) != SK::Int && sk(x.t) != SK::UInt)) fail(l, name + " of " + type_str(x.t));
        const int t = x.t;
        const uint32_t n = width(t);
        const int u1 = t_scalar(SK::UInt), b1 = t_scalar(SK::Bool);
        const RVal off = convert(arg(ins ? 2 : 1), u1, l);
        const RVal cnt = convert(arg(ins ? 3 : 2), u1, l);
        auto uconst = [&](int64_t v) { return RVal{make_scalar_const(SK::UInt, CNum{static_cast<double>(v), v}), u1}; };
        auto vec = [&](RVal s) { return n > 1 ? splat(convert(s, t_scalar(sk(t)), l), n) : convert(s, t, l); };
        const RVal full = compare(">=", cnt, uconst(32), l);  // bits 32: (1 << 32) is not defined
        const RVal low = arith("-", arith("<<", uconst(1), cnt, l), uconst(1), l);
        const RVal mask = {i_select(full.v, uconst(0xFFFFFFFF).v, low.v, air_t(u1)), u1};
        if (ins) {
            const RVal y = convert(arg(1), t, l);
            const RVal field = arith("<<", mask, off, l);
            const RVal keep = arith("^", field, uconst(0xFFFFFFFF), l);
            const RVal shifted = arith("&", arith("<<", y, vec(off), l), vec(field), l);
            return arith("|", arith("&", x, vec(keep), l), shifted, l);
        }
        if (sk(t) == SK::UInt) return arith("&", arith(">>", x, vec(off), l), vec(mask), l);
        // Signed: the field shifted to the top, then arithmetically back down; bits 0 gives 0.
        const RVal up = arith("-", arith("-", uconst(32), off, l), cnt, l);
        const RVal down = arith("-", uconst(32), cnt, l);
        const RVal r = arith(">>", arith("<<", x, vec(up), l), vec(down), l);
        const RVal none = compare("==", cnt, uconst(0), l);
        RVal c = none;
        if (n > 1) c = splat(none, n);
        (void)b1;
        return {i_select(c.v, c_null(air_t(t)), r.v, air_t(t)), t};
    }
    // Functions written with the bits of a 32-bit float (a half goes through float): the classifications, frexp, ldexp
    // and copysign. Denormals count as zero, as the GPU treats them.
    const auto lanes = [&](SK s, uint32_t n) { return t_vec(s, n); };
    const auto uconst_n = [&](uint32_t v, uint32_t n) {
        const RVal c{c_i32(v), t_scalar(SK::UInt)};
        return n > 1 ? splat(c, n) : c;
    };
    const auto fconst_n = [&](double v, int t) {
        const RVal c{make_scalar_const(sk(t), CNum{v, static_cast<int64_t>(v)}), t_scalar(sk(t))};
        return width(t) > 1 ? splat(c, width(t)) : c;
    };
    const auto bits_of = [&](const RVal& f) {  // f: float or floatN
        const int ut = lanes(SK::UInt, width(f.t));
        return RVal{i_cast(11 /* bitcast */, f.v, air_t(ut)), ut};
    };
    const auto float_of = [&](const RVal& u) {
        const int ft = lanes(SK::Float, width(u.t));
        return RVal{i_cast(11 /* bitcast */, u.v, air_t(ft)), ft};
    };
    const auto pick = [&](const RVal& c, const RVal& a, const RVal& b) { return RVal{i_select(c.v, a.v, b.v, air_t(a.t)), a.t}; };
    if (name == "isnan" || name == "isinf" || name == "isfinite") {
        std::vector<RVal> a;
        const int t = float_args(1, a);
        const uint32_t n = width(t);
        const RVal mag = arith("&", bits_of(convert(a[0], lanes(SK::Float, n), l)), uconst_n(0x7FFFFFFFu, n), l);
        return compare(name == "isnan" ? ">" : name == "isinf" ? "==" : "<", mag, uconst_n(0x7F800000u, n), l);
    }
    if (name == "isordered" || name == "isunordered") {  // neither is NaN / one of them is
        std::vector<RVal> a;
        const uint32_t n = width(float_args(2, a));
        RVal r[2];
        for (size_t k = 0; k < 2; ++k) {
            const RVal mag = arith("&", bits_of(convert(a[k], lanes(SK::Float, n), l)), uconst_n(0x7FFFFFFFu, n), l);
            r[k] = compare(name == "isordered" ? "<=" : ">", mag, uconst_n(0x7F800000u, n), l);
        }
        const int bt = lanes(SK::Bool, n);
        return {i_binop(name == "isordered" ? 10u : 11u, r[0].v, r[1].v, air_t(bt)), bt};
    }
    if (name == "frexp") {  // x = m * 2^e with 0.5 <= |m| < 1; 0, infinity and NaN come back as they are, with e = 0
        need(2);
        const RVal x = arg(0);
        if (!is_num(x.t) || !is_float_sk(sk(x.t))) fail(l, "frexp of " + type_str(x.t));
        const uint32_t n = width(x.t);
        const RVal f = convert(x, lanes(SK::Float, n), l);
        const RVal b = bits_of(f);
        const RVal ex = arith("&", arith(">>", b, uconst_n(23, n), l), uconst_n(0xFF, n), l);
        const RVal normal = compare("<", arith("-", ex, uconst_n(1, n), l), uconst_n(0xFE, n), l);  // 1..254
        const RVal m = float_of(arith("|", arith("&", b, uconst_n(0x807FFFFFu, n), l), uconst_n(0x3F000000u, n), l));
        const RVal e = pick(normal, arith("-", ex, uconst_n(126, n), l), uconst_n(0, n));
        const LV out = eval(*call.kids[2]);
        if (!is_num(out.t) || width(out.t) != n) fail(l, "frexp: the exponent must be an int of the same width");
        write(out, convert(convert(e, lanes(SK::Int, n), l), out.t, l), l);
        return convert(pick(normal, m, f), x.t, l);
    }
    if (name == "ldexp") {  // in two steps, so that a scale past 2^127 does not overflow on the way
        need(2);
        const RVal x = arg(0), k0 = arg(1);
        if (!is_num(x.t) || !is_float_sk(sk(x.t)) || !is_num(k0.t)) fail(l, "ldexp of " + type_str(x.t));
        const uint32_t n = width(x.t);
        const int it = lanes(SK::Int, n);
        const auto ic = [&](int32_t v) { return convert(uconst_n(static_cast<uint32_t>(v), n), it, l); };
        const auto clampi = [&](const RVal& v, int32_t lo, int32_t hi) {
            const RVal low = pick(compare("<", v, ic(lo), l), ic(lo), v);
            return pick(compare(">", low, ic(hi), l), ic(hi), low);
        };
        const auto scale = [&](const RVal& e) {
            return float_of(convert(arith("<<", arith("+", clampi(e, -126, 127), ic(127), l), ic(23), l), lanes(SK::UInt, n), l));
        };
        const RVal k = clampi(convert(k0, it, l), -278, 278);
        const RVal half = arith(">>", k, ic(1), l);
        const RVal r = arith("*", arith("*", convert(x, lanes(SK::Float, n), l), scale(half), l), scale(arith("-", k, half, l)), l);
        return convert(r, x.t, l);
    }
    if (name == "copysign") {
        std::vector<RVal> a;
        const int t = float_args(2, a);
        const uint32_t n = width(t);
        const int ft = lanes(SK::Float, n);
        const RVal mag = arith("&", bits_of(convert(a[0], ft, l)), uconst_n(0x7FFFFFFFu, n), l);
        const RVal sgn = arith("&", bits_of(convert(a[1], ft, l)), uconst_n(0x80000000u, n), l);
        return convert(float_of(arith("|", mag, sgn, l)), t, l);
    }
    if (name == "modf") {
        need(2);
        const RVal x = arg(0);
        if (!is_num(x.t) || !is_float_sk(sk(x.t))) fail(l, "modf of " + type_str(x.t));
        const RVal whole = math("trunc", {x}, x.t);
        write(eval(*call.kids[2]), whole, l);
        return arith("-", x, whole, l);
    }
    if (name == "length_squared" || name == "distance_squared") {
        std::vector<RVal> a;
        const int t = float_args(name == "distance_squared" ? 2 : 1, a);
        const RVal v = a.size() == 2 ? arith("-", a[0], a[1], l) : a[0];
        const int st = t_scalar(sk(t));
        return width(t) > 1 ? RVal{i_call("air.dot." + suffix(t), air_t(st), {v.v, v.v}), st} : arith("*", v, v, l);
    }
    if (name == "faceforward") {  // faceforward(n, i, nref): n, turned to the side i comes from
        std::vector<RVal> a;
        const int t = float_args(3, a);
        const int st = t_scalar(sk(t));
        const RVal d = width(t) > 1 ? RVal{i_call("air.dot." + suffix(t), air_t(st), {a[1].v, a[2].v}), st} : arith("*", a[1], a[2], l);
        RVal c = compare("<", d, fconst_n(0.0, st), l);
        if (width(t) > 1) c = splat(c, width(t));
        return pick(c, a[0], arith("-", fconst_n(0.0, t), a[0], l));
    }
    if (name == "refract") {  // refract(i, n, eta), eta a scalar
        need(3);
        RVal i = arg(0), nn = arg(1), eta = arg(2);
        if (!is_num(i.t) || !is_float_sk(sk(i.t)) || width(i.t) < 2) fail(l, "refract of " + type_str(i.t));
        const int t = i.t, st = t_scalar(sk(t));
        nn = convert(nn, t, l);
        eta = convert(eta, st, l);
        const RVal d{i_call("air.dot." + suffix(t), air_t(st), {nn.v, i.v}), st};
        const RVal one = fconst_n(1.0, st);
        const RVal k = arith("-", one, arith("*", arith("*", eta, eta, l), arith("-", one, arith("*", d, d, l), l), l), l);
        const RVal root = math("sqrt", {math("fmax", {k, fconst_n(0.0, st)}, st)}, st);
        const RVal r = arith("-", arith("*", i, eta, l), arith("*", nn, arith("+", arith("*", eta, d, l), root, l), l), l);
        return pick(splat(compare("<", k, fconst_n(0.0, st), l), width(t)), fconst_n(0.0, t), r);
    }
    if (name == "sinpi" || name == "cospi" || name == "tanpi") {
        std::vector<RVal> a;
        const int t = float_args(1, a);
        return math(name.substr(0, 3), {arith("*", a[0], fconst_n(3.14159265358979323846, t), l)}, t);
    }
    if (name == "asinh" || name == "acosh" || name == "atanh") {
        std::vector<RVal> a;
        const int t = float_args(1, a);
        const RVal x = a[0], one = fconst_n(1.0, t);
        if (name == "atanh") {
            return arith("*", fconst_n(0.5, t), math("log", {arith("/", arith("+", one, x, l), arith("-", one, x, l), l)}, t), l);
        }
        const RVal sq = arith("*", x, x, l);
        if (name == "acosh") {
            return math("log", {arith("+", x, math("sqrt", {arith("-", sq, one, l)}, t), l)}, t);
        }
        const RVal ax = math("fabs", {x}, t);
        return arith("*", math("sign", {x}, t),
                     math("log", {arith("+", ax, math("sqrt", {arith("+", sq, one, l)}, t), l)}, t), l);
    }
    if (name == "fdim") {
        std::vector<RVal> a;
        const int t = float_args(2, a);
        return math("fmax", {arith("-", a[0], a[1], l), fconst_n(0.0, t)}, t);
    }
    if (name == "fmin3" || name == "fmax3" || name == "fmedian3" || name == "min3" || name == "max3" || name == "median3") {
        need(3);
        std::vector<RVal> a;
        int t = -1;
        for (size_t k = 0; k < 3; ++k) {
            a.push_back(arg(k));
            t = t < 0 ? a.back().t : common_type(t, a.back().t, l, false);
        }
        for (auto& x : a) x = convert(x, t, l);
        const auto two = [&](bool mn, const RVal& x, const RVal& y) -> RVal {
            if (is_float_sk(sk(t))) return math(mn ? "fmin" : "fmax", {x, y}, t);
            return pick(compare(mn ? "<" : ">", x, y, l), x, y);
        };
        if (name.find("min3") != std::string::npos) return two(true, two(true, a[0], a[1]), a[2]);
        if (name.find("max3") != std::string::npos) return two(false, two(false, a[0], a[1]), a[2]);
        return two(false, two(true, a[0], a[1]), two(true, two(false, a[0], a[1]), a[2]));
    }
    if (name == "as_type" || name == "mad" || name == "fast" || name == "precise") {
        fail(l, "built-in function '" + name + "' is not supported");
    }
    handled = false;
    return {};
}

static bool is_texture_option(const std::string& n) {
    return n == "level" || n == "bias" || n == "gradient2d" || n == "gradient3d" || n == "gradientcube" || n == "min_lod_clamp";
}

// Texture member functions: sample / sample_compare / gather / gather_compare / read / write and the size queries.
// A constexpr sampler that picks the texel its pixel coordinates lie in, and zero outside of the texture.
bool Compiler::is_texel_sampler(uint32_t smp) {
    const AirValue& g = m_.values[smp];
    if (g.kind != AirValue::Global || g.init_id == 0) return false;  // an MTLSamplerState of the game
    ConstexprSampler s;
    std::string why;
    return decode_constexpr_sampler(m_.values[g.init_id - 1].u_val, s, why) && s.pixel_coord && s.mag_filter == 0 && s.min_filter == 0 &&
           s.s_address == 0 && s.t_address == 0 && s.compare_func == 0;
}

// The texel of a pixel coordinate, as uint2 / uint3: `float3(i)` of integers is i; any other coordinate is rounded down, what lies
// before the first texel to a number no texture has.
RVal Compiler::texel_of(const Expr& e, int n) {
    const int ft = t_vec(SK::Float, n), ut = t_vec(SK::UInt, n);
    RVal c{};
    if (e.kind == Expr::Call && e.kids.size() == 2 && e.kids[0]->kind == Expr::Ident && e.kids[0]->name == "float" + std::to_string(n)) {
        const RVal in = rv(*e.kids[1]);
        if (is_num(in.t) && is_int_sk(sk(in.t)) && !is_wide_sk(sk(in.t)) && width(in.t) == static_cast<uint32_t>(n)) return convert(in, ut, e.loc);
        c = construct(ft, {in}, e.loc);
    } else {
        c = convert(rv(e), ft, e.loc);
    }
    auto all = [&](double x) { return convert({c_f32(x), t_scalar(SK::Float)}, ft, e.loc).v; };
    const std::string sfx = "v" + std::to_string(n) + "f32";
    const uint32_t down = i_call("air.floor." + sfx, air_t(ft), {c.v});
    const uint32_t low = i_call("air.fmax." + sfx, air_t(ft), {down, all(-1.0)});
    const uint32_t in_range = i_call("air.fmin." + sfx, air_t(ft), {low, all(65536.0)});
    return convert(convert({in_range, ft}, t_vec(SK::Int, n), e.loc), ut, e.loc);
}

RVal Compiler::texture_call(const LV& tex, const std::string& method, const Expr& call, SrcLoc l) {
    const MType tt = ty(tex.t);
    std::vector<const Expr*> args;
    for (size_t k = 1; k < call.kids.size(); ++k) args.push_back(call.kids[k].get());
    // Options: level(x), bias(x), gradient2d(dx, dy), gradient3d(dx, dy), min_lod_clamp(x); an int2 / int3 offset.
    enum class Lod { Implicit, Level, Bias, Grad } lod = Lod::Implicit;
    RVal lod_v{}, lod_raw{}, grad_x{}, grad_y{}, offset{};
    bool has_offset = false;
    const Expr* component = nullptr;
    std::vector<const Expr*> plain;
    for (const Expr* e : args) {
        // An option: `level(x)`, or a parameter of a helper that names one (Sym::Opt).
        std::string on;
        std::vector<RVal> ov;
        if (e->kind == Expr::Call && e->kids[0]->kind == Expr::Ident && is_texture_option(e->kids[0]->name)) {
            on = e->kids[0]->name;
            for (size_t k = 1; k < e->kids.size(); ++k) ov.push_back(rv(*e->kids[k]));
        } else if (const Sym* os = e->kind == Expr::Ident ? lookup(e->name) : nullptr; os && os->k == Sym::Opt) {
            on = os->opt;
            ov = os->optv;
        }
        if (!on.empty()) {
            if (on == "min_lod_clamp") fail(e->loc, "min_lod_clamp is not supported");
            if (lod != Lod::Implicit) fail(e->loc, "two level-of-detail options");
            if (on == "level" || on == "bias") {
                if (ov.size() != 1) fail(e->loc, on + "() takes one argument");
                lod = on == "level" ? Lod::Level : Lod::Bias;
                lod_v = convert(ov[0], t_scalar(SK::Float), e->loc);
                lod_raw = ov[0];
                continue;
            }
            if (ov.size() != 2) fail(e->loc, on + "() takes two arguments");
            lod = Lod::Grad;
            const int gt = t_vec(SK::Float, on == "gradient2d" ? 2 : 3);
            grad_x = convert(ov[0], gt, e->loc);
            grad_y = convert(ov[1], gt, e->loc);
            continue;
        }
        if (e->kind == Expr::Scoped && e->name.rfind("component::", 0) == 0) {
            component = e;
            continue;
        }
        plain.push_back(e);
    }
    const bool depth_cube = tt.tex == TexKind::DepthCube || tt.tex == TexKind::DepthCubeArray;
    const bool depth = tt.tex == TexKind::Depth2D || tt.tex == TexKind::Depth2DArray || depth_cube;
    const bool multisampled = tt.tex == TexKind::T2DMS || tt.tex == TexKind::T2DMSArray || tt.tex == TexKind::Depth2DMS;
    const bool cube = tt.tex == TexKind::Cube || tt.tex == TexKind::CubeArray || depth_cube;
    const bool arrayed = tt.tex == TexKind::T2DArray || tt.tex == TexKind::Depth2DArray || tt.tex == TexKind::CubeArray ||
                         tt.tex == TexKind::DepthCubeArray;
    // The 2D forms of a depth texture's sample / gather / read: the same call on the colour view of the texture (every
    // depth texture has one, with the depth in the red channel).
    const bool flat = tt.tex == TexKind::T2D || tt.tex == TexKind::T2DArray || tt.tex == TexKind::Depth2D ||
                      tt.tex == TexKind::Depth2DArray;
    const int f1 = t_scalar(SK::Float), u1 = t_scalar(SK::UInt);
    // read() and write() take the texel (uint3 of a 3D texture, else uint2), of a cube the face, of an array the layer. A cube
    // is read and written as the 2D array of its faces (which its texture and storage views in those tables are): six layers a cube.
    const size_t places = 1u + (cube ? 1u : 0u) + (arrayed ? 1u : 0u);
    auto texel = [&](size_t at) {
        std::vector<uint32_t> out{tex.v, convert(rv(*plain[at]), t_vec(SK::UInt, tt.tex == TexKind::T3D ? 3 : 2), plain[at]->loc).v};
        if (places == 1) return out;
        RVal layer = convert(rv(*plain[at + 1]), u1, plain[at + 1]->loc);
        if (cube && arrayed) {
            const RVal first = arith("*", convert(rv(*plain[at + 2]), u1, plain[at + 2]->loc), {c_i32(6), u1}, l);
            layer = arith("+", first, layer, l);
        }
        out.push_back(layer.v);
        return out;
    };
    auto coord_t = [&]() -> int {
        switch (tt.tex) {
            case TexKind::T3D:
            case TexKind::Cube:
            case TexKind::CubeArray:
            case TexKind::DepthCubeArray:
            case TexKind::DepthCube: return t_vec(SK::Float, 3);
            default: return t_vec(SK::Float, 2);
        }
    };
    const int off_t = t_vec(SK::Int, tt.tex == TexKind::T3D ? 3 : 2);
    // A trailing integer vector of the offset's width is the offset. read() and write() take no offset: their
    // trailing argument is the lod (until 2026-12-09 write(color, coord, lod) took it for an offset and failed).
    const bool atomic = method.rfind("atomic_", 0) == 0;
    if (!plain.empty() && method != "read" && method != "write" && !atomic) {
        const Expr* last = plain.back();
        const size_t first_opt = method == "sample_compare" || method == "gather_compare" ? 3u + (arrayed ? 1u : 0u) : 2u + (arrayed ? 1u : 0u);
        if (plain.size() > first_opt) {
            offset = convert(rv(*last), off_t, last->loc);
            has_offset = true;
            plain.pop_back();
        }
    }
    const bool wide = is_wide_sk(tt.s);
    if (wide && (!(tt.tex == TexKind::T2D || tt.tex == TexKind::T2DArray) || method.rfind("sample", 0) == 0 || method.rfind("gather", 0) == 0)) {
        fail(l, method + "() on a texture of 64-bit integers is not supported");
    }
    const std::string elem_sfx = wide ? (tt.s == SK::Long ? "s.v4i64" : "u.v4i64") : tt.s == SK::Half ? "v4f16" : tt.s == SK::Int ? "s.v4i32" : tt.s == SK::UInt ? "u.v4i32" : "v4f32";
    const int ret4 = t_vec(tt.s, 4);
    const uint32_t zero_off = c_null(air_t(off_t));
    auto sampler_arg = [&](const Expr* e) -> uint32_t {
        const LV s = eval(*e);
        if (s.k != LV::Smp) fail(e->loc, "expected a sampler");
        return s.v;
    };
    if (atomic) {
        // atomic_fetch_<op>(coord, [layer,] value), atomic_exchange, atomic_load(coord [, layer]),
        // atomic_store(value, coord [, layer]) of a 32-bit integer texture: the old texel, its value in the first lane.
        const bool buf = tt.tex == TexKind::TexBuffer, t3d = tt.tex == TexKind::T3D;
        if (wide) {
            // atomic_min(coord, [layer,] value) / atomic_max: the 64-bit ones give nothing back.
            const size_t nc = arrayed ? 2 : 1;
            if (method != "atomic_min" && method != "atomic_max") fail(l, method + "() on a texture of 64-bit integers");
            if (lod != Lod::Implicit || component != nullptr || plain.size() != nc + 1) fail(l, method + "() takes the coordinate, [layer,] the value");
            std::vector<uint32_t> av{tex.v, convert(rv(*plain[0]), t_vec(SK::UInt, 2), plain[0]->loc).v};
            if (arrayed) av.push_back(convert(rv(*plain[1]), u1, l).v);
            av.push_back(convert(rv(*plain[nc]), ret4, plain[nc]->loc).v);
            av.insert(av.end(), {c_i32(0 /* relaxed */), c_i32(2 /* device */)});
            i_call("air." + method + "_explicit_texture_" + (arrayed ? "2d_array." : "2d.") + elem_sfx, a_void(), av);
            return {~0u, t_void()};
        }
        if ((tt.s != SK::Int && tt.s != SK::UInt) || (!buf && !t3d && tt.tex != TexKind::T2D && tt.tex != TexKind::T2DArray)) {
            fail(l, method + "() on this texture type is not supported");
        }
        const bool load = method == "atomic_load", store = method == "atomic_store";
        static const std::set<std::string> kOps = {"fetch_add", "fetch_sub", "fetch_and", "fetch_or", "fetch_xor", "fetch_min", "fetch_max", "exchange"};
        const std::string op = load ? "fetch_or" : store ? "exchange" : method.substr(7);
        if (!kOps.count(op)) fail(l, method + "() of a texture is not supported");
        const size_t nc = arrayed ? 2 : 1;
        if (lod != Lod::Implicit || component != nullptr || plain.size() != nc + (load ? 0 : 1)) fail(l, method + "() takes the coordinate, [layer,] the value");
        const Expr& ce = *plain[store ? 1 : 0];
        std::vector<uint32_t> av{tex.v, convert(rv(ce), buf ? u1 : t_vec(SK::UInt, t3d ? 3 : 2), ce.loc).v};
        if (arrayed) av.push_back(convert(rv(*plain[store ? 2 : 1]), u1, l).v);
        const Expr* ve = load ? nullptr : plain[store ? 0 : nc];
        av.push_back(ve ? convert(rv(*ve), ret4, ve->loc).v : c_null(air_t(ret4)));
        av.insert(av.end(), {c_i32(0 /* relaxed */), c_i32(2 /* device */)});
        const uint32_t was = i_call("air.atomic_" + op + "_explicit_texture_" + (buf ? "buffer_1d." : t3d ? "3d." : arrayed ? "2d_array." : "2d.") + elem_sfx,
                                    air_t(ret4), av);
        if (store) return {~0u, t_void()};
        return {was, ret4};
    }
    if (method == "fence") {  // the shader's own writes to the texture are seen by its later reads
        const bool buf = tt.tex == TexKind::TexBuffer, t3d = tt.tex == TexKind::T3D;
        if (depth || (!buf && !t3d && !flat && !cube)) fail(l, "fence() on this texture type is not supported");
        if (!args.empty()) fail(l, "fence() takes no arguments");
        i_call(std::string("air.fence_texture_") + (buf ? "buffer_1d" : t3d ? "3d" : cube ? "cube" : "2d") + (arrayed ? "_array" : ""), a_void(), {tex.v});
        return {~0u, t_void()};
    }
    if (tt.tex == TexKind::TexBuffer) {
        // texture_buffer<T, a>: read(uint), write(value, uint), get_width(). (tex, coord, [value,] i32 access)
        if (lod != Lod::Implicit || component != nullptr || has_offset) fail(l, method + "() takes no options");
        const size_t want = method == "read" ? 1 : method == "write" ? 2 : 0;
        if (method != "read" && method != "write" && method != "get_width") {
            fail(l, method + "() on this texture type is not supported");
        }
        if (plain.size() != want) fail(l, method + "() of a texture buffer takes " + std::to_string(want) + " argument(s)");
        if (method == "get_width") return {i_call("air.get_width_texture_buffer_1d", air_t(u1), {tex.v}), u1};
        const RVal color = want == 2 ? convert(rv(*plain[0]), ret4, plain[0]->loc) : RVal{};
        const RVal coord = convert(rv(*plain[want - 1]), u1, plain[want - 1]->loc);
        if (want == 1) {
            return {i_call("air.read_texture_buffer_1d." + elem_sfx, air_t(ret4), {tex.v, coord.v, c_i32(tt.n)}), ret4};
        }
        i_call("air.write_texture_buffer_1d." + elem_sfx, a_void(), {tex.v, coord.v, color.v, c_i32(tt.n)});
        return {~0u, t_void()};
    }
    // The level of detail a sample would use (0 outside a fragment function).
    if (method == "calculate_clamped_lod" || method == "calculate_unclamped_lod") {
        if (plain.size() != 2 || lod != Lod::Implicit || component != nullptr || has_offset) {
            fail(l, method + "() takes a sampler and the coordinate");
        }
        if (tt.tex == TexKind::T1D || (!flat && !cube && tt.tex != TexKind::T3D)) fail(l, method + "() on this texture type is not supported");
        const uint32_t smp = sampler_arg(plain[0]);
        const RVal coord = convert(rv(*plain[1]), coord_t(), plain[1]->loc);
        const char* kind = tt.tex == TexKind::T3D ? "_texture_3d" : cube ? "_texture_cube" : "_texture_2d";
        return {i_call("air." + method + kind + (arrayed ? "_array" : "") + ".f32", air_t(f1), {tex.v, smp, coord.v}), f1};
    }
    if (method == "sample") {
        // sample() of a depth texture returns the depth alone: the red channel of the colour sample.
        auto result = [&](uint32_t v) -> RVal {
            if (!depth) return {v, ret4};
            return {i_extract(v, c_i32(0), a_scalar(tt.s)), t_scalar(tt.s)};
        };
        if (tt.s != SK::Float && tt.s != SK::Half && tt.s != SK::Int && tt.s != SK::UInt) {
            fail(l, "sample() on a texture of " + type_str(t_scalar(tt.s)) + " is not supported");
        }
        const size_t want = arrayed ? 3u : 2u;
        if (plain.size() != want) fail(l, "sample() takes a sampler, the coordinate" + std::string(arrayed ? ", the array index" : "") + " and options");
        const uint32_t smp = sampler_arg(plain[0]);
        // `constexpr sampler(coord::pixel, address::clamp_to_zero, filter::nearest)` names a texel: Direct3D's ld as Feral's
        // games write it (Rise of the Tomb Raider, Deus Ex: Mankind Divided), of 3D and layered textures and of any level too.
        // Vulkan has such a sampler for the first level of a plain 1D or 2D image only. A fetch takes them all, and outside
        // of the texture it gives zero as well (robustImageAccess).
        if ((flat || tt.tex == TexKind::T3D) && (lod == Lod::Implicit || lod == Lod::Level) && is_texel_sampler(smp)) {
            const int n = tt.tex == TexKind::T3D ? 3 : 2;
            RVal at = texel_of(*plain[1], n);
            if (has_offset) at = arith("+", at, convert(offset, at.t, l), l);
            std::vector<uint32_t> av{tex.v, at.v};
            if (arrayed) av.push_back(convert(rv(*plain[2]), u1, plain[2]->loc).v);
            uint32_t level = c_i32(0);
            if (lod == Lod::Level) {
                level = is_int_sk(sk(lod_raw.t)) ? convert(lod_raw, u1, l).v
                                                 : convert(arith("+", lod_v, {c_f32(0.5), f1}, l), u1, l).v;
            }
            av.insert(av.end(), {level, c_i32(0)});
            const char* fetch = n == 3 ? "air.read_texture_3d." : arrayed ? "air.read_texture_2d_array." : "air.read_texture_2d.";
            return result(i_call(fetch + elem_sfx, air_t(ret4), av));
        }
        const RVal coord = convert(rv(*plain[1]), coord_t(), plain[1]->loc);
        std::vector<uint32_t> av{tex.v, smp, coord.v};
        if (arrayed) av.push_back(convert(rv(*plain[2]), u1, plain[2]->loc).v);
        if (cube && has_offset) fail(l, "an offset on a cube texture");
        const uint32_t off = has_offset ? offset.v : zero_off;
        std::string fn;
        switch (tt.tex) {
            case TexKind::T2D:
            case TexKind::Depth2D: fn = "air.sample_texture_2d"; break;
            case TexKind::T2DArray:
            case TexKind::Depth2DArray: fn = "air.sample_texture_2d_array"; break;
            case TexKind::T3D: fn = "air.sample_texture_3d"; break;
            case TexKind::Cube:
            case TexKind::DepthCube: fn = "air.sample_texture_cube"; break;
            case TexKind::DepthCubeArray:
            case TexKind::CubeArray: fn = "air.sample_texture_cube_array"; break;
            default: fail(l, "sample() on this texture type is not supported");
        }
        if (lod == Lod::Grad) {
            if (width(grad_x.t) != width(coord.t)) fail(l, "gradient width does not match the coordinate");
            if (cube) {
                // (tex, smp, float3, [layer,] dPdx, dPdy, float min_lod, i32)
                av.insert(av.end(), {grad_x.v, grad_y.v, c_f32(0.0), c_i32(0)});
                return result(i_call(fn + "_grad." + elem_sfx, air_t(ret4), av));
            }
            // (.., dPdx, dPdy, float min_lod, i1, offset, i32)
            av.insert(av.end(), {grad_x.v, grad_y.v, c_f32(0.0), c_bool(has_offset), off, c_i32(0)});
            return result(i_call(fn + "_grad." + elem_sfx, air_t(ret4), av));
        }
        const bool is_level = lod == Lod::Level || (lod == Lod::Implicit && stage_ != ShaderStage::Fragment);  // no derivatives: level 0
        const uint32_t val = lod == Lod::Implicit ? c_f32(0.0) : lod_v.v;
        if (cube) {
            // (tex, smp, float3, [uint layer,] i1 is_level, float, float min_lod, i32)
            av.insert(av.end(), {c_bool(is_level), val, c_f32(0.0), c_i32(0)});
        } else {
            // (tex, smp, coord, [layer,] i1, offset, i1 is_level, float, float min_lod, i32)
            av.insert(av.end(), {c_bool(has_offset), off, c_bool(is_level), val, c_f32(0.0), c_i32(0)});
        }
        return result(i_call(fn + "." + elem_sfx, air_t(ret4), av));
    }
    if (method == "sample_compare") {
        if (!depth) fail(l, "sample_compare() on a non-depth texture");
        const size_t want = arrayed ? 4u : 3u;
        if (plain.size() != want) fail(l, "sample_compare() takes a sampler, the coordinate, the reference and options");
        if (lod == Lod::Bias || lod == Lod::Grad) fail(l, "sample_compare() with bias / gradient is not supported");
        if (has_offset && cube) fail(l, "an offset on a cube texture");
        const uint32_t smp = sampler_arg(plain[0]);
        const RVal coord = convert(rv(*plain[1]), coord_t(), plain[1]->loc);
        const uint32_t layer = arrayed ? convert(rv(*plain[2]), u1, plain[2]->loc).v : ~0u;
        const RVal ref = convert(rv(*plain[arrayed ? 3 : 2]), f1, plain[arrayed ? 3 : 2]->loc);
        const uint32_t lvl = lod == Lod::Level ? lod_v.v : c_f32(0.0);
        if (lod == Lod::Implicit && !warned_compare_level_) {
            // The lowering samples depth comparisons at an explicit level (shadow maps have one level).
            warned_compare_level_ = true;
            MLR_LOGI("MSL", "%s: sample_compare without level() compiled as level(0)", fn_name_.c_str());
        }
        const int rt = f1;
        if (tt.tex == TexKind::DepthCube) {
            // (tex, smp, i32 1, float3 dir, float ref, i1 is_level, float level, i32)
            return {i_call("air.sample_compare_depth_cube.f32", air_t(rt),
                           {tex.v, smp, c_i32(1), coord.v, ref.v, c_bool(true), lvl, c_i32(0)}),
                    rt};
        }
        if (tt.tex == TexKind::DepthCubeArray) {  // the same with the layer after the direction
            return {i_call("air.sample_compare_depth_cube_array.f32", air_t(rt),
                           {tex.v, smp, c_i32(1), coord.v, layer, ref.v, c_bool(true), lvl, c_i32(0)}),
                    rt};
        }
        // (tex, smp, float2, [uint layer,] float ref, i1, int2 offset, i1 is_level, float level, float min_lod, i32)
        std::vector<uint32_t> av{tex.v, smp, coord.v};
        if (arrayed) av.push_back(layer);
        av.insert(av.end(), {ref.v, c_bool(has_offset), has_offset ? offset.v : zero_off, c_bool(true), lvl,
                             c_f32(0.0), c_i32(0)});
        return {i_call(std::string(arrayed ? "air.sample_compare_depth_2d_array" : "air.sample_compare_depth_2d") +
                           ".f32",
                       air_t(rt), av),
                rt};
    }
    if (method == "gather") {
        if (!flat) fail(l, "gather() on this texture type is not supported");
        if (depth && component != nullptr) fail(l, "gather() of a depth texture takes no component");
        if (lod != Lod::Implicit) fail(l, "gather() takes no level-of-detail option");
        const size_t want = arrayed ? 3u : 2u;
        if (plain.size() != want) fail(l, "gather() takes a sampler, the coordinate, [an offset, a component]");
        const uint32_t smp = sampler_arg(plain[0]);
        const RVal coord = convert(rv(*plain[1]), coord_t(), plain[1]->loc);
        uint32_t comp = 0;
        if (component != nullptr) {
            const std::string c = component->name.substr(11);
            comp = c == "x" ? 0u : c == "y" ? 1u : c == "z" ? 2u : c == "w" ? 3u : 4u;
            if (comp > 3) fail(component->loc, "unknown component '" + component->name + "'");
        }
        std::vector<uint32_t> av{tex.v, smp, coord.v};
        if (arrayed) av.push_back(convert(rv(*plain[2]), u1, plain[2]->loc).v);
        // (tex, smp, float2, [layer,] i1, int2 offset, i32 component, i32)
        av.insert(av.end(), {c_bool(has_offset), has_offset ? offset.v : zero_off, c_i32(comp), c_i32(0)});
        return {i_call(std::string(arrayed ? "air.gather_texture_2d_array." : "air.gather_texture_2d.") + elem_sfx,
                       air_t(ret4), av),
                ret4};
    }
    // gather_compare(sampler, coord, [layer,] reference, int2 offset = 0): the four texels' comparison results
    // (Civilization VI 1.4.6: HLSL's gather4_c / gather4_po_c, the shadow filter of its model and effect shaders).
    if (method == "gather_compare") {
        if (tt.tex != TexKind::Depth2D && tt.tex != TexKind::Depth2DArray) {
            fail(l, "gather_compare() on this texture type is not supported");
        }
        if (lod != Lod::Implicit || component != nullptr) fail(l, "gather_compare() takes no options but an offset");
        const size_t want = arrayed ? 4u : 3u;
        if (plain.size() != want) fail(l, "gather_compare() takes a sampler, the coordinate, the reference, [an offset]");
        const uint32_t smp = sampler_arg(plain[0]);
        const RVal coord = convert(rv(*plain[1]), coord_t(), plain[1]->loc);
        // (tex, smp, float2, [uint layer,] float ref, i1, int2 offset, i32)
        std::vector<uint32_t> av{tex.v, smp, coord.v};
        if (arrayed) av.push_back(convert(rv(*plain[2]), u1, plain[2]->loc).v);
        av.push_back(convert(rv(*plain[want - 1]), f1, plain[want - 1]->loc).v);
        av.insert(av.end(), {c_bool(has_offset), has_offset ? offset.v : zero_off, c_i32(0)});
        return {i_call(arrayed ? "air.gather_compare_depth_2d_array.f32" : "air.gather_compare_depth_2d.f32", air_t(ret4), av),
                ret4};
    }
    if (method == "read") {
        if (lod != Lod::Implicit || component != nullptr) fail(l, "read() takes no options");
        if (multisampled) {
            // (tex, uint2, [uint layer,] uint sample, i32 access)
            const bool ms_arr = tt.tex == TexKind::T2DMSArray;
            if (plain.size() != (ms_arr ? 3u : 2u)) fail(l, "read() of a multisampled texture takes the coordinate, [layer,] the sample");
            const RVal coord = convert(rv(*plain[0]), t_vec(SK::UInt, 2), plain[0]->loc);
            std::vector<uint32_t> av{tex.v, coord.v};
            if (ms_arr) av.push_back(convert(rv(*plain[1]), u1, plain[1]->loc).v);
            av.push_back(convert(rv(*plain[ms_arr ? 2 : 1]), u1, plain[ms_arr ? 2 : 1]->loc).v);
            av.push_back(c_i32(0));
            const uint32_t texel = i_call(std::string(ms_arr ? "air.read_texture_2d_ms_array." : "air.read_texture_2d_ms.") + elem_sfx,
                                          air_t(ret4), av);
            if (tt.tex == TexKind::Depth2DMS) return {i_extract(texel, c_i32(0), a_scalar(tt.s)), t_scalar(tt.s)};
            return {texel, ret4};
        }
        if (!flat && !cube && tt.tex != TexKind::T3D) {
            fail(l, "read() on this texture type is not supported");
        }
        if (plain.size() != places && plain.size() != places + 1) fail(l, "read() takes the coordinate, [face,] [layer,] [lod]");
        std::vector<uint32_t> av = texel(0);
        const uint32_t lodv = plain.size() > places ? convert(rv(*plain[places]), u1, plain[places]->loc).v : c_i32(0);
        // (tex, uint2, [layer,] uint lod, i32 access) -- access 0: a sampled texture, 3: read_write
        av.insert(av.end(), {lodv, c_i32(tt.n == 3 ? 3 : 0)});
        const char* fn = tt.tex == TexKind::T3D ? "air.read_texture_3d." : places > 1 ? "air.read_texture_2d_array." : "air.read_texture_2d.";
        if (wide) {  // the texel's two words
            const int u4 = t_vec(SK::UInt, 4), w1 = t_scalar(SK::ULong);
            const RVal two{i_call(std::string(fn) + "u.v4i32", air_t(u4), av), u4};
            const RVal hi = arith("<<", convert(swizzle_rv(two, {1}), w1, l), {c_i32(32), t_scalar(SK::Int)}, l);
            const RVal zero{make_scalar_const(tt.s, CNum{}), t_scalar(tt.s)};
            return construct(ret4, {convert(arith("|", hi, convert(swizzle_rv(two, {0}), w1, l), l), t_scalar(tt.s), l), zero, zero, zero}, l);
        }
        const uint32_t texel = i_call(fn + elem_sfx, air_t(ret4), av);
        if (depth) return {i_extract(texel, c_i32(0), a_scalar(tt.s)), t_scalar(tt.s)};
        return {texel, ret4};
    }
    if (method == "write") {
        if (lod != Lod::Implicit || component != nullptr || has_offset) fail(l, "write() takes no options");
        if (tt.tex != TexKind::T2D && tt.tex != TexKind::T2DArray && tt.tex != TexKind::T3D && (!cube || depth)) {
            fail(l, "write() on this texture type is not supported");
        }
        // Fragment / vertex functions may write textures too (Vulkan: fragmentStoresAndAtomics /
        // vertexPipelineStoresAndAtomics, enabled where the device has them).
        const size_t base_n = 1 + places;
        if (plain.size() != base_n && plain.size() != base_n + 1) fail(l, "write() takes the value, the coordinate, [face,] [layer,] [lod]");
        const RVal color = convert(rv(*plain[0]), ret4, plain[0]->loc);
        std::vector<uint32_t> av = texel(1);
        const uint32_t lodv = plain.size() > base_n ? convert(rv(*plain[base_n]), u1, plain[base_n]->loc).v : c_i32(0);
        if (wide) {
            const RVal x = convert(swizzle_rv(color, {0}), t_scalar(SK::ULong), l), zero{c_i32(0), u1};
            const RVal lo = convert(x, u1, l), hi = convert(arith(">>", x, {c_i32(32), t_scalar(SK::Int)}, l), u1, l);
            av.insert(av.end(), {construct(t_vec(SK::UInt, 4), {lo, hi, zero, zero}, l).v, lodv, c_i32(1)});
            i_call(std::string(arrayed ? "air.write_texture_2d_array." : "air.write_texture_2d.") + "u.v4i32", a_void(), av);
            return {~0u, t_void()};
        }
        // (tex, uint2 / uint3, [layer,] color, uint lod, i32 access) -- access 1: write
        av.insert(av.end(), {color.v, lodv, c_i32(1)});
        const char* fn = tt.tex == TexKind::T3D ? "air.write_texture_3d." : places > 1 ? "air.write_texture_2d_array." : "air.write_texture_2d.";
        i_call(fn + elem_sfx, a_void(), av);
        return {~0u, t_void()};
    }
    // Multisampled textures have one level. Where they are made single-sampled the translator answers with the 2D texture's
    // size and one sample (kTranslatorAbSingleSample).
    const bool ms_layers = tt.tex == TexKind::T2DMSArray && method == "get_array_size";
    if (multisampled && (method == "get_num_samples" || method == "get_width" || method == "get_height" || ms_layers)) {
        if (!plain.empty() || lod != Lod::Implicit || component != nullptr || has_offset) fail(l, method + "() takes no arguments");
        return {i_call("air." + method + "_texture_2d_ms" + (tt.tex == TexKind::T2DMSArray ? "_array" : ""), air_t(u1), {tex.v}), u1};
    }
    // Size queries (Civilization VI 1.4.6's mip generation: `U0_u0.get_width(0)`, `get_num_mip_levels()`):
    // get_width / get_height [/ get_depth] (uint lod = 0), get_array_size(), get_num_mip_levels() -> uint.
    if (method == "get_width" || method == "get_height" || method == "get_depth" || method == "get_array_size" ||
        method == "get_num_mip_levels") {
        if (lod != Lod::Implicit || component != nullptr || has_offset) fail(l, method + "() takes no options");
        const bool t3d = tt.tex == TexKind::T3D;
        if (!t3d && !flat && !cube) fail(l, method + "() on this texture type is not supported");
        if (method == "get_depth" && !t3d) fail(l, "get_depth() of a texture that is not 3D");
        if (method == "get_array_size" && !arrayed) fail(l, "get_array_size() of a texture that is not an array");
        const bool takes_lod = method == "get_width" || method == "get_height" || method == "get_depth";
        if (plain.size() > (takes_lod ? 1u : 0u)) fail(l, method + "() takes " + (takes_lod ? "at most a lod" : "no arguments"));
        const std::string fn = "air." + method + (t3d ? "_texture_3d" : cube ? "_texture_cube" : "_texture_2d") +
                               (method == "get_array_size" ? "_array" : "");
        std::vector<uint32_t> av{tex.v};
        if (takes_lod) av.push_back(plain.empty() ? c_i32(0) : convert(rv(*plain[0]), u1, plain[0]->loc).v);
        return {i_call(fn, air_t(u1), av), u1};
    }
    fail(l, "texture member function '" + method + "' is not supported");
}

// A call of a helper function (no vertex / fragment / kernel qualifier): its body is inlined. Parameters are copies
// (references and pointers are not supported); template type parameters are deduced from the arguments.
// Template parameters of `f` deduced from the argument types: a parameter written `T` takes the argument's type, one
// written `vec<T, N>` takes the argument's scalar type for T and its lane count for N (a scalar argument: N = 1).
// False (with `why`) when a parameter cannot be deduced or two arguments disagree.
// `thread T& x` (ANGLE: `thread ANGLE_VertexOut & out`, `thread Texture &texture`): helpers are inlined, so the
// parameter names the caller's own variable; its type is T.
static bool is_thread_ref(const TypeRef& t) { return t.is_ref && (t.addrspace.empty() || t.addrspace == "thread"); }
static TypeRef referenced_type(const TypeRef& t) {
    if (!is_thread_ref(t)) return t;
    TypeRef r = t;
    r.is_ref = false;
    r.addrspace.clear();
    return r;
}

// The type of the elements of an array parameter.
int Compiler::param_element(const Param& p) {
    TypeRef one = p.type;
    one.is_ref = one.is_ptr = false;
    return resolve_type(one, is_thread_ref(p.type) ? Place::Value : Place::Pointee);
}

int Compiler::param_type(const Param& p) {
    if (p.bounds.empty()) return resolve_type(referenced_type(p.type));
    if (!p.bounds[0]) fail(p.loc, "reference to an array without a size");
    const int arr = t_array(param_element(p), p.bounds, p.loc);
    if (is_thread_ref(p.type)) return arr;
    MType r = ty(resolve_type(p.type));
    r.elem = arr;
    return intern(r);
}

bool Compiler::deduce_template(const FunctionDecl& f, const std::vector<RVal>& args, std::map<std::string, int>& types,
                               std::map<std::string, int>& values, std::string& why, const TypeRef* named) {
    auto is_tp = [&](const std::string& n) { return std::find(f.tparams.begin(), f.tparams.end(), n) != f.tparams.end(); };
    auto is_vp = [&](const std::string& n) { return std::find(f.vparams.begin(), f.vparams.end(), n) != f.vparams.end(); };
    auto bind = [&](std::map<std::string, int>& m, const std::string& n, int v) {
        auto [it, fresh] = m.emplace(n, v);
        if (!fresh && it->second != v) {
            why = "the arguments give template parameter '" + n + "' two different values";
            return false;
        }
        return true;
    };
    if (named) {  // f<S, uint>(...): the first parameters as the call gives them
        if (named->targs.size() > f.torder.size()) {
            why = "too many template arguments for '" + f.name + "'";
            return false;
        }
        for (size_t i = 0; i < named->targs.size(); ++i) {
            if (f.torder[i].second) types[f.torder[i].first] = resolve_type(template_type(named->targs[i], named->loc));
            else values[f.torder[i].first] = template_int(named->targs[i], named->loc);
        }
    }
    for (size_t i = 0; i < f.params.size() && i < args.size(); ++i) {
        if (f.params[i].is_pack) break;
        const TypeRef pt = referenced_type(f.params[i].type);
        int at = args[i].t;
        if (pt.is_ptr && at >= 0 && (is_ptr_t(at) || (ty(at).k == MType::Array && !is_packed(at)))) at = ty(at).elem;
        for (const ExprP& b : f.params[i].bounds) {  // `thread T (&x)[A][B]`: A, B and T of the array
            const bool fits = at >= 0 && ty(at).k == MType::Array && is_aggregate(at) &&
                              (!b || b->kind != Expr::IntLit || b->int_value == ty(at).n);
            if (!fits) {
                why = "'" + f.params[i].name + "' of '" + f.name + "' takes another array";
                return false;
            }
            if (b && b->kind == Expr::Ident && is_vp(b->name) && !bind(values, b->name, static_cast<int>(ty(at).n))) return false;
            at = ty(at).elem;
        }
        if (!f.params[i].bounds.empty() && pt.targs.empty() && !is_tp(pt.name)) {
            const int want = param_element(f.params[i]);
            if (at != want && plain_of(at) != want) {
                why = "'" + f.params[i].name + "' of '" + f.name + "' takes another array";
                return false;
            }
            continue;
        }
        if (pt.is_ptr) {  // `constant P* p` takes what the pointer points to (nxnative's dm_pool_mark)
            if (pt.targs.empty() && is_tp(pt.name) && at >= 0 && !bind(types, pt.name, at)) return false;
            continue;
        }
        if (i < f.torder.size() && named && !named->targs.empty() && types.count(pt.name)) continue;  // named: converted to
        if (pt.targs.empty() && is_tp(pt.name)) {
            if (!bind(types, pt.name, at)) return false;
        } else if (!pt.targs.empty() && is_tp(pt.targs[0]) && at >= 0 && ty(at).k == MType::Texture) {
            // texture2d<T, a> (a texture-wrapper method's object): T is the texture's sample type.
            TexKind want{};
            if (tex_kind_from_name(pt.name, want) && want != ty(at).tex) {
                why = "a texture of another kind is passed as " + pt.name;
                return false;
            }
            if (!bind(types, pt.targs[0], t_scalar(ty(at).s))) return false;
        } else if (pt.name == "vec" && pt.targs.size() == 2 && is_num(at)) {
            if (is_tp(pt.targs[0]) && !bind(types, pt.targs[0], t_scalar(sk(at)))) return false;
            if (is_vp(pt.targs[1]) && !bind(values, pt.targs[1], static_cast<int>(width(at)))) return false;
        }
    }
    for (const std::string& tp : f.tparams) {
        if (!types.count(tp)) {
            why = "cannot deduce template parameter '" + tp + "' of '" + f.name + "'";
            return false;
        }
    }
    for (const std::string& vp : f.vparams) {
        if (!values.count(vp)) {
            why = "cannot deduce template parameter '" + vp + "' of '" + f.name + "'";
            return false;
        }
    }
    return true;
}

// The helper a call names. Several helpers may share the name (HLSLcc writes a scalar function next to a template
// over vec<T, N>): the one whose parameters take the argument types exactly wins, else the first template that
// deduces, else the first with that many parameters (its conversions apply, as before overloads were looked at).
// 0: the argument as it is, more: a worse conversion, -1: none. Of a buffer argument `at` is what it points to.
int Compiler::conversion_cost(int to, int at) {
    if (ty(to).k == MType::BufRef || ty(to).k == MType::BufPtr) to = ty(to).elem;
    if (to == at) return 0;
    if (at < 0 || !is_num(to) || !is_num(at) || (width(to) != width(at) && width(at) != 1)) return -1;
    const SK a = sk(at), b = sk(to);
    const bool promoted = ((is_small_sk(a) || a == SK::Bool) && b == SK::Int) || (a == SK::Half && b == SK::Float);
    return (a == b ? 0 : promoted ? 1 : is_float_sk(a) == is_float_sk(b) ? 2 : 3) + (width(to) != width(at) ? 100 : 0);
}

const FunctionDecl* Compiler::pick_helper(const std::string& n, const std::vector<RVal>& args, const TypeRef& named) {
    const FunctionDecl* first = nullptr;
    const FunctionDecl* templ = nullptr;
    const FunctionDecl* close = nullptr;  // the cheapest conversions
    int close_cost = INT32_MAX;
    const FunctionDecl* best = nullptr;  // the most specialized template that takes the types exactly
    int best_rank = -1;
    for (const auto& f : prog_.functions) {
        if (f.name != n || !f.qualifier.empty() || !f.body) continue;
        const size_t fixed = f.params.size() - (has_pack(f) ? 1 : 0);
        if (has_pack(f) ? args.size() < fixed : args.size() != fixed) continue;
        if (!first) first = &f;
        if (!f.tparams.empty() || !f.vparams.empty()) {
            std::map<std::string, int> ty, va;
            std::string why;
            if (!deduce_template(f, args, ty, va, why, &named)) continue;
            // Among templates, one whose other parameters take the argument types exactly wins (ANGLE's
            // ANGLE_texture2D_impl overloads differ only by `float2 coord` / `float3 coord`).
            bool exact = true;
            int rank = 0;
            for (size_t i = 0; i < fixed && exact; ++i) {
                const TypeRef pt = referenced_type(f.params[i].type);
                const bool templated = std::find(f.tparams.begin(), f.tparams.end(), pt.name) != f.tparams.end() ||
                                       !pt.targs.empty() || pt.is_ref || pt.is_ptr || !f.params[i].bounds.empty();
                if (!templated) {
                    exact = param_type(f.params[i]) == args[i].t;
                    rank += 3;
                } else if (pt.name == "vec" && pt.targs.size() == 2 && !pt.is_ref && !pt.is_ptr && is_num(args[i].t)) {
                    // vec<bool, N> takes a bool3, not a float3 or a bool.
                    int lane = -1;
                    const bool given = numeric_type_from_name(pt.targs[0], lane);  // vec<bool, N>, before vec<T, N>
                    exact = width(args[i].t) > 1 && (!given || sk(lane) == sk(args[i].t));
                    rank += given ? 2 : 1;
                }
            }
            if (exact && rank > best_rank) {
                best = &f;
                best_rank = rank;
            }
            if (!templ) templ = &f;
            continue;
        }
        int cost = 0;
        for (size_t i = 0; i < args.size() && cost >= 0; ++i) {
            const int c = conversion_cost(param_type(f.params[i]), args[i].t);
            cost = c < 0 ? -1 : cost + c;
        }
        if (cost == 0) return &f;
        if (cost > 0 && cost < close_cost) {
            close = &f;
            close_cost = cost;
        }
    }
    return best ? best : templ ? templ : close ? close : first;
}

// The type of an expression. Its code goes into a block nothing branches to, which is dropped at the end.
int Compiler::unevaluated(const Expr& e) {
    if (const_only_ || blocks_.empty()) return eval(e).t;
    const uint32_t here = cur_;
    cur_ = new_block();
    place(cur_);
    const int t = eval(e).t;
    cur_ = here;
    return t;
}

// Names of Metal's functions on numbers.
static bool is_metal_function(const std::string& n) {
    static const std::set<std::string, std::less<>> kNames = {
        "abs", "absdiff", "acos", "acosh", "addsat", "all", "any", "asin", "asinh", "atan", "atan2", "atanh", "ceil", "clamp", "clz",
        "copysign", "cos", "cosh", "cospi", "cross", "ctz", "determinant", "dfdx", "dfdy", "distance", "distance_squared", "divide",
        "dot", "exp", "exp10", "exp2", "extract_bits", "fabs", "faceforward", "fclamp", "fdim", "floor", "fma", "fmax", "fmax3",
        "fmedian3", "fmin", "fmin3", "fmod", "fract", "frexp", "fwidth", "hadd", "ilogb", "insert_bits", "isfinite", "isinf", "isnan",
        "isnormal", "isordered", "isunordered", "ldexp", "length", "length_squared", "log", "log10", "log2", "mad24", "madhi",
        "madsat", "max", "max3", "median3", "min", "min3", "mix", "modf", "mul24", "mulhi", "nextafter", "normalize", "popcount",
        "pow", "powr", "reflect", "refract", "reverse_bits", "rhadd", "rint", "rotate", "round", "rsqrt", "saturate", "select",
        "sign", "signbit", "sin", "sincos", "sinh", "sinpi", "smoothstep", "sqrt", "step", "subsat", "tan", "tanh", "tanpi",
        "transpose", "trunc"};
    return kNames.count(n) != 0;
}

// A helper of the source with the name `n` that takes the arguments of `call` without a conversion.
const FunctionDecl* Compiler::own_overload(const std::string& n, const Expr& call) {
    std::vector<int> types;
    for (size_t k = 1; k < call.kids.size(); ++k) {
        if (call.kids[k]->kind == Expr::InitList) return nullptr;
        types.push_back(unevaluated(*call.kids[k]));
    }
    for (const FunctionDecl& f : prog_.functions) {
        if (f.name != n || !f.qualifier.empty() || !f.body || !f.tparams.empty() || !f.vparams.empty() || f.params.size() != types.size()) continue;
        bool same = true;
        for (size_t i = 0; i < types.size() && same; ++i) same = conversion_cost(param_type(f.params[i]), types[i]) == 0;
        if (same) return &f;
    }
    return nullptr;
}

LV Compiler::inline_call(const FunctionDecl& f, const Expr& call, const std::vector<RVal>& args,
                         const std::vector<LV>& lvs, const LV* self) {
    const SrcLoc l = call.loc;
    if (inline_.size() >= 16) fail(l, "helper calls nested too deeply ('" + f.name + "': recursion?)");
    const size_t fixed = f.params.size() - (has_pack(f) ? 1 : 0);
    if (has_pack(f) ? args.size() < fixed : args.size() != fixed) {
        fail(l, "'" + f.name + "' takes " + std::to_string(f.params.size()) + " argument(s)");
    }
    const auto saved_alias = type_alias_;
    const auto saved_values = value_alias_;
    if (!f.tparams.empty() || !f.vparams.empty()) {
        std::map<std::string, int> types, values;
        std::string why;
        if (!deduce_template(f, args, types, values, why, &call.kids[0]->cast_type())) fail(l, why);
        for (const auto& [n, t] : types) type_alias_[n] = t;
        for (const auto& [n, v] : values) value_alias_[n] = v;
    }
    // Arguments of value parameters that were not read yet (a struct in a buffer, a [[stage_in]] struct): read
    // here, while the caller's names are still in scope.
    std::vector<RVal> vals = args;
    for (size_t i = 0; i < vals.size() && i < lvs.size(); ++i) {
        if (vals[i].v != ~0u) continue;
        if (i >= fixed) {  // of the pack
            if (lvs[i].k == LV::Mem || lvs[i].k == LV::StageIn) vals[i] = read(lvs[i], call.kids[i + 1]->loc);
            continue;
        }
        if (!f.params[i].bounds.empty()) continue;  // bound below
        const MType::K k = ty(param_type(f.params[i])).k;
        if (lvs[i].k == LV::Handle) continue;  // bound below
        if (is_thread_ref(f.params[i].type) && lvs[i].k == LV::Mem && lvs[i].swz.empty()) continue;  // bound below
        if (k != MType::BufRef && k != MType::BufPtr && k != MType::Texture && k != MType::Sampler) {
            vals[i] = read(lvs[i], call.kids[i + 1]->loc);
        }
    }
    auto saved_scopes = std::move(scopes_);
    auto saved_loops = std::move(loops_);
    scopes_.clear();
    loops_.clear();
    scopes_.emplace_back();
    if (self) {
        Sym s;
        s.k = Sym::Field;
        s.t = self->t;
        s.v = self->v;
        s.as = self->as;
        s.root = self->root;
        const std::vector<StructInfo::Member>& ms = structs_[static_cast<size_t>(ty(self->t).sid)].members;
        for (size_t i = 0; i < ms.size(); ++i) {
            s.global = static_cast<int>(i);
            scopes_.back()[ms[i].name] = s;
        }
        s.global = -1;
        scopes_.back()["this"] = s;
        scopes_.emplace_back();
    }
    for (const std::string& vp : f.vparams) {  // N reads as an int constant in the body
        Sym s;
        s.k = Sym::Value;
        s.t = t_scalar(SK::Int);
        s.v = c_i32(static_cast<uint32_t>(value_alias_[vp]));
        declare(f.loc, vp, s);
    }
    const int saved_ret = ret_t_;
    const bool auto_ret = f.ret.name == "auto" && f.ret.targs.empty();
    TypeRef ret = f.ret;
    if (self) ret.is_ref = false;  // `const thread T& at(uint i) const`: what it refers to is read
    ret_t_ = auto_ret ? t_void() : resolve_type(ret);
    const bool ret_handle = is_handle(ret_t_);  // not kept in memory: the one resource its return statements give
    // A matrix comes back in memory like a struct (MType::Array with mat, stored by a copy; e.g. float3x3
    // saturationMatrix() in Factorio's post-processing shaders).
    const bool ret_matrix = ty(ret_t_).k == MType::Array && ty(ret_t_).mat;
    if (ty(ret_t_).k != MType::Void && !is_num(ret_t_) && ty(ret_t_).k != MType::Struct && !ret_handle && !ret_matrix) {
        fail(f.ret.loc, "helper functions returning " + type_str(ret_t_) + " are not supported");
    }
    for (size_t i = 0; i < fixed; ++i) {
        const Param& p = f.params[i];
        // Attributes on a helper's parameters (HLSLcc copies the entry point's `[[buffer(0)]]` etc. onto the vertex
        // function its hull kernel calls) bind nothing: the argument is what the parameter names.
        const SrcLoc al = call.kids[i + 1]->loc;
        const int pt = param_type(p);
        const MType pm = ty(pt);
        if (pm.k == MType::Mesh || pm.k == MType::MeshGrid) {
            if (lvs[i].k != LV::Handle || lvs[i].t != pt) fail(al, "cannot pass this argument as " + type_str(pt));
            Sym s;
            s.k = Sym::Handle;
            s.t = pt;
            s.v = lvs[i].v;
            declare(p.loc, p.name, s);
            continue;
        }
        if (is_thread_ref(p.type) && pm.k != MType::Texture && pm.k != MType::Sampler && lvs[i].k == LV::Mem &&
            lvs[i].swz.empty()) {
            // A reference to the caller's variable (or buffer element): reads and writes go to its memory.
            const LV& a = lvs[i];
            if (a.t != pt && plain_of(a.t) != pt) {
                fail(al, "cannot bind " + type_str(a.t) + " to '" + p.name + "' (" + type_str(pt) + "&)");
            }
            Sym s;
            s.k = a.as == 0 ? Sym::Var : Sym::Buffer;
            s.t = a.t;
            s.v = a.v;
            s.as = a.as;
            s.root = a.root;
            declare(p.loc, p.name, s);
            continue;
        }
        if (pm.k == MType::BufRef || pm.k == MType::BufPtr || pm.k == MType::Texture || pm.k == MType::Sampler) {
            // Bound to what the argument denotes: a buffer / threadgroup reference or pointer, a texture, a sampler.
            LV a = lvs[i];
            if (pm.k == MType::BufPtr && a.k == LV::Mem && a.swz.empty() && a.as == pm.as && ty(a.t).k == MType::Array) {
                a.k = LV::BufPtr;  // an array decays to its first element
                a.v = i_gep(a.v, air_t(a.t), {c_i32(0), c_i32(0)});
                a.t = ty(a.t).elem;
            }
            Sym s;
            bool ok = false;
            if (pm.k == MType::BufRef) {
                ok = a.k == LV::Mem && a.swz.empty() && (a.t == pm.elem || plain_of(a.t) == pm.elem) && a.as == pm.as;
                s.k = Sym::Buffer;
            } else if (pm.k == MType::BufPtr) {
                ok = a.k == LV::BufPtr && points_to(a, pm.elem) && a.as == pm.as;
                s.k = Sym::BufPtr;
            } else if (pm.k == MType::Texture) {
                ok = a.k == LV::Tex && a.t == pt;
                s.k = Sym::Tex;
            } else {
                ok = a.k == LV::Smp;
                s.k = Sym::Smp;
            }
            if (!ok) fail(al, "cannot pass this argument as " + type_str(pt) + " ('" + p.name + "' of '" + f.name + "')");
            bind_pointer(s, a);
            s.as = a.as;
            s.root = a.root;
            declare(p.loc, p.name, s);
            continue;
        }
        const RVal av = vals[i];
        if (av.v == ~0u) fail(al, "cannot pass this argument as " + type_str(pt));
        Sym s;
        s.k = Sym::Var;
        s.t = pt;
        s.v = alloca_of(pt);
        if (is_num(pt)) {
            i_store(s.v, convert(av, pt, al).v);
        } else if ((ty(pt).k == MType::Struct || is_mat(pt) || is_simd_mat(pt)) && av.t == pt) {
            i_store(s.v, av.v);
        } else {
            fail(call.kids[i + 1]->loc, "cannot pass " + type_str(args[i].t) + " as " + type_str(pt));
        }
        declare(p.loc, p.name, s);
    }
    if (has_pack(f)) {  // `A... a`: a#0, a#1, ... (expand_packs)
        const Param& p = f.params.back();
        Sym count;
        count.k = Sym::Pack;
        count.t = t_void();
        count.v = static_cast<uint32_t>(args.size() - fixed);
        declare(p.loc, p.name, count);
        for (size_t i = fixed; i < args.size(); ++i) {
            const LV& a = lvs[i];
            const SrcLoc al = call.kids[i + 1]->loc;
            Sym s;
            bind_pointer(s, a);
            s.as = a.as;
            if (a.k == LV::Opt) {
                s.k = Sym::Opt;
                s.opt = a.opt;
            } else if (a.k == LV::Tex || a.k == LV::Smp || a.k == LV::BufPtr) {
                s.k = a.k == LV::Tex ? Sym::Tex : a.k == LV::Smp ? Sym::Smp : Sym::BufPtr;
            } else {
                if (vals[i].v == ~0u) fail(al, "cannot pass this argument in a parameter pack");
                s.k = Sym::Value;
                s.t = vals[i].t;
                s.v = vals[i].v;
                s.as = 0;
            }
            declare(p.loc, p.name + "#" + std::to_string(i - fixed), s);
        }
    }
    InlineFrame fr;
    fr.exit = new_block();
    if (ty(ret_t_).k != MType::Void && !ret_handle) fr.result = alloca_of(ret_t_);
    fr.auto_ret = auto_ret;
    inline_.push_back(fr);
    const Stmt* const outer_body = std::exchange(fn_body_, f.body.get());
    stmt(*f.body);
    fn_body_ = outer_body;
    fr = inline_.back();
    inline_.pop_back();
    if (!blocks_[cur_].term) {
        if (ty(ret_t_).k != MType::Void) {
            // An error only when control can get here (finish_blocks): after a switch whose every label returns, or
            // an if / else that returns on both sides, the block that follows is one nothing branches to.
            blocks_[cur_].falls_off = true;
            blocks_[cur_].falls_loc = f.body->loc;
            blocks_[cur_].falls_name = f.name;
        }
        br(fr.exit);
    }
    enter(fr.exit);
    LV r = lv_of({~0u, t_void()});
    if (ret_handle) {
        r = fr.res;
    } else if (fr.result != ~0u) {
        LV res;
        res.k = LV::Mem;
        res.t = ret_t_;
        res.v = fr.result;
        r = lv_of(read(res, l));
    }
    ret_t_ = saved_ret;
    scopes_ = std::move(saved_scopes);
    loops_ = std::move(saved_loops);
    type_alias_ = saved_alias;
    value_alias_ = saved_values;
    return r;
}

// `x.m(args)` on a variable declared as a texture-wrapper struct template (Program::wrappers): the method inlined
// with the texture as its first parameter.
LV Compiler::wrapper_call(const LV& self, const std::string& method, const Expr& call) {
    const TextureWrapperDecl& w = prog_.wrappers[static_cast<size_t>(self.wrap)];
    std::vector<RVal> args;
    std::vector<LV> lvs;
    LV tex = self;
    tex.wrap = -1;
    args.push_back({~0u, tex.t});
    lvs.push_back(tex);
    // inline_call reads the location of argument i from call.kids[i + 1]: a stand-in call with the object first.
    Expr shape(nodes_);
    shape.kind = Expr::Call;
    shape.loc = call.loc;
    for (size_t k = 0; k < 2; ++k) {
        const ExprP p(nodes_.make<Expr>(nodes_));
        p->kind = Expr::Ident;
        p->loc = call.kids[0]->loc;
        shape.kids.push_back(std::move(p));
    }
    for (size_t k = 1; k < call.kids.size(); ++k) {
        if (call.kids[k]->kind == Expr::InitList) fail(call.kids[k]->loc, "{ ... } as a function argument");
        LV a = eval(*call.kids[k]);
        const bool lazy = lazy_arg(a);
        args.push_back(lazy ? RVal{~0u, a.t} : read(a, call.kids[k]->loc));
        lvs.push_back(std::move(a));
        const ExprP p(nodes_.make<Expr>(nodes_));
        p->kind = Expr::Ident;
        p->loc = call.kids[k]->loc;
        shape.kids.push_back(std::move(p));
    }
    for (const auto& f : w.methods) {
        if (f.name == method && f.params.size() == args.size()) return inline_call(f, shape, args, lvs);
    }
    fail(call.loc, w.name + " has no method '" + method + "' taking " + std::to_string(args.size() - 1) + " argument(s)");
}

// A member function of a struct, inlined with the object's members in scope. A value is put into a variable first.
LV Compiler::method_call(LV self, const FunctionDecl& f, const std::vector<RVal>& args, const std::vector<LV>& lvs, SrcLoc l) {
    if (const_only_) fail(l, "not a constant expression");
    if (self.k != LV::Mem) {
        const RVal v = read(self, l);
        LV m;
        m.k = LV::Mem;
        m.t = v.t;
        m.v = alloca_of(v.t);
        i_store(m.v, v.v);
        self = m;
    }
    Expr shape(nodes_);  // inline_call reads the locations from it
    shape.kind = Expr::Call;
    shape.loc = l;
    for (size_t k = 0; k <= args.size(); ++k) {
        const ExprP p(nodes_.make<Expr>(nodes_));
        p->kind = Expr::Ident;
        p->loc = l;
        shape.kids.push_back(std::move(p));
    }
    const auto types = type_alias_;
    const auto values = value_alias_;
    if (const auto ta = structs_[static_cast<size_t>(ty(self.t).sid)].targs) {
        type_alias_ = ta->types;
        value_alias_ = ta->values;
    } else {
        type_alias_.clear();
        value_alias_.clear();
    }
    LV r = inline_call(f, shape, args, lvs, &self);
    type_alias_ = types;
    value_alias_ = values;
    return r;
}

LV Compiler::method_call(const LV& self, const FunctionDecl& f, const Expr& call) {
    std::vector<RVal> args;
    std::vector<LV> lvs;
    for (size_t k = 1; k < call.kids.size(); ++k) {
        if (call.kids[k]->kind == Expr::InitList) fail(call.kids[k]->loc, "{ ... } as a function argument");
        LV a = eval(*call.kids[k]);
        args.push_back(lazy_arg(a) ? RVal{~0u, a.t} : read(a, call.kids[k]->loc));
        lvs.push_back(std::move(a));
    }
    return method_call(self, f, args, lvs, call.loc);
}

#include "msl_mesh.inl"
#include "msl_matrix.inl"

static ExprP clone_expr(Arena& to, const Expr& e) {
    const ExprP r(to.make<Expr>(e));
    r->kids = Refs<Expr>(to);
    for (const auto& k : e.kids) r->kids.push_back(clone_expr(to, *k));
    return r;
}

// `f(x, a...)` inside a helper with the parameter pack `a`: the call with a#0, a#1, ... in its place (inline_call
// declares them); null when the call expands none.
ExprP Compiler::expand_packs(const Expr& call) {
    if (std::none_of(call.kids.begin(), call.kids.end(), [](const ExprP& k) { return k->kind == Expr::Pack; })) return nullptr;
    const ExprP r(nodes_.make<Expr>(nodes_));
    r->kind = call.kind;
    r->loc = call.loc;
    r->name = call.name;
    r->type = call.type;
    for (const auto& k : call.kids) {
        if (k->kind != Expr::Pack) {
            r->kids.push_back(clone_expr(nodes_, *k));
            continue;
        }
        const std::string& n = k->kids[0]->name;
        const Sym* s = lookup(n);
        if (!s || s->k != Sym::Pack) fail(k->loc, "'" + n + "' is not a parameter pack");
        for (uint32_t i = 0; i < s->v; ++i) {
            const ExprP id(nodes_.make<Expr>(nodes_));
            id->kind = Expr::Ident;
            id->loc = k->loc;
            id->name = names_(n + "#" + std::to_string(i));
            r->kids.push_back(std::move(id));
        }
    }
    return r;
}

// `name` is assigned, ++ or -- where it does not run every time or runs more than once: in a branch, a loop, the right
// side of && || and in ?:.
static bool changed_in_branch(const Expr& e, const std::string& name, bool inside, bool steps) {
    if (inside && ((e.kind == Expr::Assign && !(steps && e.name == "=")) || e.kind == Expr::Postfix || (e.kind == Expr::Unary && (e.name == "++" || e.name == "--"))) &&
        e.kids[0]->kind == Expr::Ident && e.kids[0]->name == name) {
        return true;
    }
    const bool branches = e.kind == Expr::Ternary || (e.kind == Expr::Binary && (e.name == "&&" || e.name == "||"));
    for (size_t i = 0; i < e.kids.size(); ++i) {
        if (changed_in_branch(*e.kids[i], name, inside || (branches && i > 0), steps)) return true;
    }
    return false;
}
static bool changed_in_branch(const Stmt& s, const std::string& name, bool inside, bool steps) {
    const bool loop = s.kind == Stmt::While || s.kind == Stmt::DoWhile || s.kind == Stmt::For;
    const bool nested = inside || loop || s.kind == Stmt::If || s.kind == Stmt::Switch;
    if (s.cond && changed_in_branch(*s.cond, name, inside || loop, steps)) return true;
    if (s.expr && changed_in_branch(*s.expr, name, inside || loop, steps)) return true;
    if (s.init && changed_in_branch(*s.init, name, inside, steps)) return true;
    for (const auto& d : s.decls) {
        if (d.init && changed_in_branch(*d.init, name, inside, steps)) return true;
    }
    return std::any_of(s.body.begin(), s.body.end(), [&](const StmtP& b) { return changed_in_branch(*b, name, nested, steps); });
}

// The expression writes something, asks what the other lanes of the SIMD-group do, or reads through a pointer, which may be
// null or no address at all when the condition it stands behind is false: && || ?: evaluate it only when C++ does.
// names: null for the expression itself; in the body of a helper it calls, the helper's references and pointers. There
// only what reaches outside counts: not a helper's own variables, nor what it reads (a null address reads as nothing).
bool Compiler::must_be_guarded(const Expr& e, const std::set<std::string>* names) {
    static const std::string kIndexOperator = "operator[]";
    const Expr* const first = e.kids.empty() ? nullptr : e.kids[0].get();
    if (e.kind == Expr::Assign || e.kind == Expr::Postfix || (e.kind == Expr::Unary && (e.name == "++" || e.name == "--"))) {
        const Expr* place = first;
        while (place->kind == Expr::Member || (place->kind == Expr::Index && !pointer_member(*place->kids[0]))) place = place->kids[0].get();
        if (!names || place->kind != Expr::Ident || names->count(place->name)) return true;
    }
    if (!names && e.kind == Expr::Unary && e.name == "*") return true;
    if (!names && e.kind == Expr::Index && first->kind == Expr::Cast && first->cast_type().is_ptr) return true;
    if (e.kind == Expr::Call && first->kind == Expr::Member && (first->name == "write" || first->name.rfind("set_", 0) == 0)) return true;
    if ((e.kind == Expr::Call && first->kind == Expr::Member) || e.kind == Expr::Index) {
        const std::string& n = e.kind == Expr::Index ? kIndexOperator : first->name;
        for (const StructDecl& d : prog_.structs) {
            for (const FunctionDecl& f : d.methods) {
                if (f.name == n && helper_must_be_guarded(f, &d)) return true;
            }
        }
    }
    if (e.kind == Expr::Call && (first->kind == Expr::Ident || first->kind == Expr::Member) && first->name.rfind("atomic_", 0) == 0) return true;
    if (e.kind == Expr::Call && first->kind == Expr::Ident) {
        const std::string& n = first->name;
        if (n == "discard_fragment" || n.rfind("simdgroup_", 0) == 0 || n.rfind("simd_", 0) == 0 || n.rfind("quad_", 0) == 0) return true;
        if (!names && (n == "modf" || n == "frexp" || n == "sincos")) return true;
        for (const FunctionDecl& f : prog_.functions) {
            if (f.name == n && f.qualifier.empty() && helper_must_be_guarded(f)) return true;
        }
    }
    return std::any_of(e.kids.begin(), e.kids.end(), [&](const ExprP& k) { return must_be_guarded(*k, names); });
}

// A helper that is given something it may write through a reference or a pointer, or whose body writes: through a struct
// of pointers, whatever address space that lies in, or into a texture.
bool Compiler::helper_must_be_guarded(const FunctionDecl& f, const StructDecl* object) {
    const auto [it, fresh] = guarded_helpers_.emplace(&f, true);  // true: a recursion, refused where it is called
    if (!fresh) return it->second;
    std::set<std::string> names;
    if (object) {
        for (const StructMember& m : object->members) names.insert(m.name);
    }
    for (const Param& p : f.params) {
        const bool resource = p.type.name == "sampler" || p.type.name.rfind("texture", 0) == 0 || p.type.name.rfind("depth", 0) == 0;
        if ((p.type.is_ref || p.type.is_ptr) && !p.type.is_const && p.type.addrspace != "constant" && !resource) return true;
        if (p.type.is_ref || p.type.is_ptr) names.insert(p.name);
    }
    const std::function<bool(const Stmt&)> guarded = [&](const Stmt& s) {
        auto of = [&](const ExprP& e) { return e && must_be_guarded(*e, &names); };
        if (s.init && guarded(*s.init)) return true;
        for (const Declarator& d : s.decls) {
            if (s.type.is_ref || s.type.is_ptr) names.insert(d.name);
            if (of(d.init) || std::any_of(d.ctor_args.begin(), d.ctor_args.end(), of)) return true;
        }
        return of(s.cond) || of(s.expr) || std::any_of(s.body.begin(), s.body.end(), [&](const StmtP& b) { return guarded(*b); });
    };
    return guarded_helpers_[&f] = f.body && guarded(*f.body);
}

// `s.p` or `s.p[i]` where the struct declares a pointer, an array of pointers: indexing it leaves the struct.
bool Compiler::pointer_member(const Expr& e) const {
    const Expr* m = &e;
    size_t depth = 0;
    for (; m->kind == Expr::Index; m = m->kids[0].get()) ++depth;
    return m->kind == Expr::Member && std::any_of(prog_.structs.begin(), prog_.structs.end(), [&](const StructDecl& d) {
        return std::any_of(d.members.begin(), d.members.end(), [&](const StructMember& mb) {
            return mb.name == m->name && mb.type.is_ptr && mb.bounds.size() == depth;
        });
    });
}

LV Compiler::eval_place(const Expr& e) {
    const Nested level(*this, e.loc);
    cur_loc_ = e.loc;
    LV r;
    switch (e.kind) {
        case Expr::IntLit: {
            const SK s = e.is_long ? (e.is_unsigned ? SK::ULong : SK::Long) : e.is_unsigned ? SK::UInt : SK::Int;
            r.t = t_scalar(s);
            r.v = e.is_long ? c_i64(e.int_value) : c_i32(static_cast<uint32_t>(e.int_value));
            return r;
        }
        case Expr::FloatLit: {
            const SK s = e.float_suffix == 'h' ? SK::Half : SK::Float;
            r.t = t_scalar(s);
            r.v = s == SK::Half ? c_f16(e.float_value) : c_f32(e.float_value);
            return r;
        }
        case Expr::BoolLit:
            r.t = t_scalar(SK::Bool);
            r.v = c_bool(e.int_value != 0);
            return r;
        case Expr::Ident: {
            const Sym* s = lookup(e.name);
            if (s == nullptr && e.name == "nullptr") return lv_of({c_i64(0), t_scalar(SK::ULong)});
            if (s == nullptr) {
                StdConst kind{};
                double v = 0;
                if (!std_constant(e.name, kind, v)) fail(e.loc, "unknown identifier '" + e.name + "'");
                const SK k = kind == StdConst::F32 ? SK::Float : kind == StdConst::F16 ? SK::Half
                             : kind == StdConst::U32 ? SK::UInt : SK::Int;
                r.t = t_scalar(k);
                r.v = k == SK::Float  ? c_f32(v)
                      : k == SK::Half ? c_f16(v)
                                      : c_i32(static_cast<uint32_t>(static_cast<int64_t>(v)));
                return r;
            }
            switch (s->k) {
                case Sym::Var:
                    if (const_only_) fail(e.loc, "not a constant expression");
                    r.k = LV::Mem;
                    r.t = s->t;
                    r.v = s->v;
                    r.as = s->as;  // 0, or 3 for a threadgroup variable
                    return r;
                case Sym::Value:
                    r.t = s->t;
                    r.v = s->v;
                    return r;
                case Sym::Buffer:
                    r.k = LV::Mem;
                    r.t = s->t;
                    r.v = s->v;
                    r.as = s->as;
                    r.root = s->root;
                    return r;
                case Sym::Opt:
                    r.k = LV::Opt;
                    r.t = t_void();
                    r.opt = s->opt;
                    r.optv = s->optv;
                    return r;
                case Sym::Handle:
                    r.k = LV::Handle;
                    r.t = s->t;
                    r.v = s->v;
                    return r;
                case Sym::Field: {
                    LV self;
                    self.k = LV::Mem;
                    self.t = s->t;
                    self.v = s->v;
                    self.as = s->as;
                    self.root = s->root;
                    return s->global < 0 ? self : member(self, e.name, e.loc);
                }
                case Sym::Pack: fail(e.loc, "parameter pack '" + e.name + "' must be expanded with '...'");
                case Sym::BufPtr:
                    if (s->v == ~0u) fail(e.loc, "pointer '" + e.name + "' is used before it is assigned");
                    r.view_t = s->view_t;
                    r.part_t = s->part_t;
                    r.optv = s->optv;
                    r.k = LV::BufPtr;
                    r.t = s->t;
                    r.v = s->v;
                    r.as = s->as;
                    return r;
                case Sym::StageIn:
                    r.k = LV::StageIn;
                    r.t = s->t;
                    r.idx = static_cast<int>(s->v);
                    return r;
                case Sym::VrrMap:
                    r.k = LV::VrrMap;
                    r.t = t_void();
                    return r;
                case Sym::Tex:
                    r.k = LV::Tex;
                    r.t = s->t;
                    r.v = s->v;
                    r.wrap = s->wrap;
                    return r;
                case Sym::Smp:
                    r.k = LV::Smp;
                    r.t = s->t;
                    r.v = s->v;
                    return r;
                case Sym::GlobalConst: {
                    const GlobalConst& g = globals_[static_cast<size_t>(s->global)];
                    note_read(s->global);
                    if (g.fc && !g.fc_defined && fc_undefined_read_.insert(g.name).second) {
                        // Metal rejects a function whose undefined constant is read; here it reads as 0.
                        static std::atomic<uint32_t> s_logged{0};
                        if (s_logged.fetch_add(1, std::memory_order_relaxed) < 32) {
                            MLR_LOGW("MSL", "%s: function constant %s (index %d) has no value and is read at %u:%u: "
                                     "0 is used", fn_name_.c_str(), g.name.c_str(), g.fc_index, e.loc.line, e.loc.col);
                        }
                    }
                    if (ty(g.t).k == MType::Array) {
                        r.k = LV::ConstArr;
                        r.t = g.t;
                        r.idx = s->global;
                        return r;
                    }
                    r.t = g.t;
                    r.v = g.value;
                    return r;
                }
            }
            break;
        }
        case Expr::Scoped:
            fail(e.loc, "'" + e.name + "' is not a value here");
        case Expr::Member: {
            const LV b = eval(*e.kids[0]);
            return member(b, e.name, e.loc);
        }
        case Expr::Index: {
            const LV b = eval(*e.kids[0]);
            const RVal i = rv(*e.kids[1]);
            return index(b, i, e.loc);
        }
        case Expr::Call: {
            if (const ExprP x = expand_packs(e)) return eval(*x);
            const Expr& callee = *e.kids[0];
            if (callee.kind == Expr::Member) {
                const LV b = eval(*callee.kids[0]);
                if (b.k == LV::Tex && b.wrap >= 0) return wrapper_call(b, callee.name, e);
                if (b.k == LV::Tex) return lv_of(texture_call(b, callee.name, e, e.loc));
                if (b.k == LV::VrrMap) {
                    // map_screen_to_physical_coordinates(float2 p, uint layer) and its inverse. Machlator answers NO
                    // to supportsRasterizationRateMapWithLayerCount: and creates no rasterization rate maps, so every
                    // pass renders at one rate and both directions are the identity: exactly p.
                    if (callee.name != "map_screen_to_physical_coordinates" &&
                        callee.name != "map_physical_to_screen_coordinates") {
                        fail(e.loc, "rasterization_rate_map_decoder::" + callee.name + " is not supported");
                    }
                    if (e.kids.size() != 2 && e.kids.size() != 3) fail(e.loc, callee.name + " takes a point and a layer");
                    if (e.kids.size() == 3) (void)rv(*e.kids[2]);  // the layer: evaluated, unused
                    return lv_of(convert(rv(*e.kids[1]), t_vec(SK::Float, 2), e.loc));
                }
                if (b.k == LV::Handle) return lv_of(mesh_call(b, callee.name, e));
                if (b.k == LV::PatchCP && callee.name == "size" && e.kids.size() == 1) {  // patch_control_point<T>::size()
                    return lv_of({c_i32(m_.patch_cps), t_scalar(SK::UInt)});
                }
                if ((b.k == LV::Mem || b.k == LV::RV) && b.swz.empty() && ty(b.t).k == MType::Struct) {
                    if (const FunctionDecl* f = find_method(b.t, callee.name, e.kids.size() - 1)) return method_call(b, *f, e);
                }
                if (is_simd_mat(b.t) && callee.name == "thread_elements" && e.kids.size() == 1) {
                    if (b.k != LV::Mem || b.as != 0) fail(e.loc, "thread_elements() of a SIMD-group matrix that is not a variable");
                    r.k = LV::MatThread;
                    r.t = t_void();
                    r.base_t = b.t;
                    r.v = b.v;
                    return r;
                }
                fail(e.loc, "member function '" + callee.name + "' on " + type_str(b.t) + " is not supported");
            }
            if (callee.kind != Expr::Ident) fail(e.loc, "call of an expression that is not a function name");
            const std::string& n = callee.name;
            int ct = -1;
            if (auto ta = type_alias_.find(n); ta != type_alias_.end() && is_num(plain_of(ta->second))) ct = plain_of(ta->second);
            if (n == "vec" && !callee.cast_type().name.empty()) ct = resolve_type(callee.cast_type());  // vec<T, N>(...)
            if (ct < 0 && n.rfind("packed_", 0) == 0 && numeric_type_from_name(n.substr(7), ct) && width(ct) == 1) {
                ct = -1;  // packed_float3(...) gives the plain vector; there is no packed scalar
            }
            if (ct >= 0 || numeric_type_from_name(n, ct) || matrix_type_from_name(n, ct)) {
                std::vector<RVal> args;
                for (size_t k = 1; k < e.kids.size(); ++k) {
                    if (e.kids[k]->kind == Expr::InitList) fail(e.kids[k]->loc, "{ ... } as a constructor argument");
                    args.push_back(rv(*e.kids[k]));
                }
                return lv_of(construct(ct, args, e.loc));
            }
            if (is_builtin_type_name(n) || struct_ids_.count(n)) fail(e.loc, "constructor of '" + n + "' is not supported");
            if (is_texture_option(n)) {  // an argument of a helper that hands it on (read() refuses any other use)
                r.k = LV::Opt;
                r.t = t_void();
                r.opt = n;
                for (size_t k = 1; k < e.kids.size(); ++k) r.optv.push_back(rv(*e.kids[k]));
                return r;
            }
            if (n == "is_function_constant_defined") {
                if (e.kids.size() != 2) fail(e.loc, "is_function_constant_defined() takes one function constant");
                return lv_of(RVal{c_bool(function_constant_defined(*e.kids[1])), t_scalar(SK::Bool)});
            }
            if (const Sym* self = lookup("this")) {  // in a member function, another one of the object
                if (const FunctionDecl* f = find_method(self->t, n, e.kids.size() - 1)) {
                    LV o;
                    o.k = LV::Mem;
                    o.t = self->t;
                    o.v = self->v;
                    o.as = self->as;
                    o.root = self->root;
                    return method_call(o, *f, e);
                }
            }
            bool helper = false, overload = false;
            for (const auto& f : prog_.functions) {
                const bool one = f.name == n && f.qualifier.empty() && f.body;
                helper = helper || one;
                overload = overload || (one && f.tparams.empty() && f.vparams.empty() && f.params.size() + 1 == e.kids.size());
            }
            if (overload && !callee.metal && is_metal_function(n)) {
                // A function of the source named like one of Metal's (Feral's `uint extract_bits(uint, uint, uint)`, which
                // also answers for bits past the end) comes first when it takes the arguments as they are.
                if (const FunctionDecl* f = own_overload(n, e)) {
                    std::vector<RVal> args;
                    std::vector<LV> lvs;
                    for (size_t k = 1; k < e.kids.size(); ++k) {
                        LV a = eval(*e.kids[k]);
                        args.push_back(lazy_arg(a) ? RVal{~0u, a.t} : read(a, e.kids[k]->loc));
                        lvs.push_back(std::move(a));
                    }
                    return inline_call(*f, e, args, lvs);
                }
            }
            bool handled = false;
            const RVal v = call_builtin(n, e, e.loc, handled);
            if (handled) return lv_of(v);
            if (helper) {
                // Each argument is evaluated once: what it denotes (lvs), and its value unless it is a resource, a
                // pointer, or an aggregate in a buffer / the [[stage_in]] struct (v = ~0u: inline_call binds a
                // reference to it or reads it for a value parameter).
                std::vector<RVal> args;
                std::vector<LV> lvs;
                for (size_t k = 1; k < e.kids.size(); ++k) {
                    if (e.kids[k]->kind == Expr::InitList) fail(e.kids[k]->loc, "{ ... } as a function argument");
                    LV a = eval(*e.kids[k]);
                    const bool lazy = lazy_arg(a);
                    args.push_back(lazy ? RVal{~0u, a.t} : read(a, e.kids[k]->loc));
                    lvs.push_back(std::move(a));
                }
                const FunctionDecl* f = pick_helper(n, args, callee.cast_type());
                if (!f) {
                    fail(e.loc, "no helper '" + n + "' takes " + std::to_string(args.size()) + " argument(s)");
                }
                return inline_call(*f, e, args, lvs);
            }
            for (const auto& f : prog_.functions) {
                if (f.name == n) fail(e.loc, "call of '" + n + "', which is not a helper function with a body");
            }
            fail(e.loc, "unknown function '" + n + "'");
        }
        case Expr::Unary: {
            const std::string& op = e.name;
            if (op == "++" || op == "--") {
                if (Sym* ps = e.kids[0]->kind == Expr::Ident ? lookup_mut(e.kids[0]->name) : nullptr;
                    ps && ps->k == Sym::BufPtr && ps->ptr_var) {
                    bind_pointer(*ps, ptr_offset(eval(*e.kids[0]), {c_i32(1), t_scalar(SK::Int)}, op == "--", e.loc));
                    return eval(*e.kids[0]);
                }
                const LV place = eval_place(*e.kids[0]);
                if (is_ptr_place(place, is_ptr_t(place.t))) {
                    return step_pointer(place, {c_i32(1), t_scalar(SK::Int)}, op == "--", e.loc);
                }
                const LV x = settle(place);
                const RVal old = read(x, e.loc);
                const RVal one = {c_i32(1), t_scalar(SK::Int)};
                const RVal nv = convert(arith(op == "++" ? "+" : "-", old, one, e.loc), old.t, e.loc);
                write(x, nv, e.loc);
                return lv_of(nv);
            }
            if (op == "*") {
                const LV p = eval(*e.kids[0]);
                if ((p.k == LV::BufPtr && (p.view_t >= 0 || p.part_t >= 0)) || (p.k == LV::Mem && p.swz.empty() && ty(p.t).k == MType::Array)) {
                    return index(p, {c_i32(0), t_scalar(SK::Int)}, e.loc);
                }
                if (p.k != LV::BufPtr) fail(e.loc, "operator * on " + type_str(p.t));
                if (ty(p.t).k == MType::Void) fail(e.loc, "operator * on void*");
                r.k = LV::Mem;
                r.t = p.t;
                r.v = p.v;
                r.as = p.as;
                return r;
            }
            if (op == "&") {
                // The address of a variable in device or threadgroup memory, as a pointer value: the argument of an
                // atomic_*_explicit call (`&buf[i].value[k]`, by itself or under a pointer cast), or the start of a table
                // of textures or samplers (`(&table->e[0])[i].sample(...)`).
                const LV m = eval_place(*e.kids[0]);
                if (m.k != LV::Mem || !m.swz.empty() || m.as == 0 || m.v == ~0u) {
                    fail(e.loc, "& of something that is not a variable in device, constant or threadgroup memory");
                }
                LV r;
                r.k = LV::BufPtr;
                r.t = m.t;
                r.v = m.v;
                r.as = m.as;
                return r;
            }
            RVal a = rv(*e.kids[0]);
            if (!is_num(a.t)) fail(e.loc, "operator " + op + " on " + type_str(a.t));
            if (is_small_sk(sk(a.t)) && width(a.t) == 1 && (op == "-" || op == "~" || op == "+")) {
                a = convert(a, t_vec(SK::Int, width(a.t)), e.loc);  // integer promotion
            }
            if (op == "+") a = scalar_int(a, e.loc);
            if (op == "+") return lv_of(a);
            if (op == "-") {
                const SK s = sk(a.t);
                if (s == SK::Bool) a = convert(a, t_vec(SK::Int, width(a.t)), e.loc);
                if (is_const(a.v)) {
                    std::vector<uint32_t> out;
                    for (uint32_t c : const_comps(a.v, a.t)) {
                        CNum n = cnum(c, sk(a.t));
                        n.f = -n.f;
                        n.i = static_cast<int64_t>(0 - static_cast<uint64_t>(n.i));  // wraps as the GPU's does
                        out.push_back(make_scalar_const(sk(a.t), n));
                    }
                    return lv_of({make_vec_const(a.t, out), a.t});
                }
                if (is_float_sk(sk(a.t))) {
                    AirInst i;
                    i.rec_code = 56;
                    i.op_kind = 0;  // fneg
                    i.explicit_type = air_t(a.t);
                    i.args = {a.v};
                    return lv_of({emit(std::move(i), air_t(a.t)), a.t});
                }
                const RVal zero = {make_vec_const(a.t, std::vector<uint32_t>(width(a.t), make_scalar_const(sk(a.t), CNum{}))), a.t};
                return lv_of({i_binop(1, zero.v, a.v, air_t(a.t)), a.t});
            }
            if (op == "!") {
                const RVal b = to_bool(a, e.loc);
                if (is_const(b.v)) {
                    std::vector<uint32_t> out;
                    for (uint32_t c : const_comps(b.v, b.t)) out.push_back(c_bool(cnum(c, SK::Bool).i == 0));
                    return lv_of({make_vec_const(b.t, out), b.t});
                }
                const RVal t = {make_vec_const(b.t, std::vector<uint32_t>(width(b.t), c_bool(true))), b.t};
                return lv_of({i_binop(12, b.v, t.v, air_t(b.t)), b.t});
            }
            if (op == "~") {
                if (sk(a.t) == SK::Bool) a = convert(a, t_vec(SK::Int, width(a.t)), e.loc);
                if (!is_int_sk(sk(a.t))) fail(e.loc, "operator ~ on " + type_str(a.t));
                const RVal ones = {make_vec_const(a.t, std::vector<uint32_t>(width(a.t), make_scalar_const(sk(a.t), CNum{0, -1}))), a.t};
                if (is_const(a.v)) {
                    std::vector<uint32_t> out;
                    for (uint32_t c : const_comps(a.v, a.t)) out.push_back(make_scalar_const(sk(a.t), CNum{0, ~cnum(c, sk(a.t)).i}));
                    return lv_of({make_vec_const(a.t, out), a.t});
                }
                return lv_of({i_binop(12, a.v, ones.v, air_t(a.t)), a.t});
            }
            fail(e.loc, "unknown unary operator " + op);
        }
        case Expr::Postfix: {
            if (Sym* ps = e.kids[0]->kind == Expr::Ident ? lookup_mut(e.kids[0]->name) : nullptr;
                ps && ps->k == Sym::BufPtr && ps->ptr_var) {
                const LV p = eval(*e.kids[0]);
                bind_pointer(*ps, ptr_offset(p, {c_i32(1), t_scalar(SK::Int)}, e.name == "--", e.loc));
                return p;
            }
            const LV place = eval_place(*e.kids[0]);
            if (is_ptr_place(place, is_ptr_t(place.t))) {
                const LV before = settle(place);
                step_pointer(place, {c_i32(1), t_scalar(SK::Int)}, e.name == "--", e.loc);
                return before;
            }
            const LV x = settle(place);
            const RVal old = read(x, e.loc);
            const RVal one = {c_i32(1), t_scalar(SK::Int)};
            const RVal nv = convert(arith(e.name == "++" ? "+" : "-", old, one, e.loc), old.t, e.loc);
            write(x, nv, e.loc);
            return lv_of(old);
        }
        case Expr::Binary: {
            const std::string& op = e.name;
            const LV la = eval(*e.kids[0]);
            if (la.k == LV::BufPtr && (op == "+" || op == "-")) {
                return ptr_offset(la, rv(*e.kids[1]), op == "-", e.loc);
            }
            const RVal a = read(la, e.loc);
            if ((op == "&&" || op == "||") && (is_ptr_t(a.t) || (is_num(a.t) && width(a.t) == 1))) {
                const RVal x = to_scalar_bool(a, e.loc);
                // `a && b` with a constant a that settles it: b is not evaluated.
                if (is_const(x.v)) {
                    if ((cnum(x.v, SK::Bool).i != 0) == (op == "||")) return lv_of(x);
                    const RVal y = rv(*e.kids[1]);  // the other side alone decides
                    if (is_ptr_t(y.t) || (is_num(y.t) && width(y.t) == 1)) return lv_of(to_scalar_bool(y, e.loc));
                    return lv_of(to_bool(y, e.loc));
                }
                if (!const_only_ && must_be_guarded(*e.kids[1])) {
                    const uint32_t slot = alloca_of(x.t);
                    i_store(slot, x.v);
                    const uint32_t rhs = new_block(), merge = new_block();
                    cond_br(x.v, op == "&&" ? rhs : merge, op == "&&" ? merge : rhs);
                    enter(rhs);
                    i_store(slot, to_scalar_bool(rv(*e.kids[1]), e.loc).v);
                    enter(merge);
                    return lv_of({i_load(slot, x.t), x.t});
                }
            }
            const LV lb = eval(*e.kids[1]);
            if (lb.k == LV::BufPtr && op == "+") {
                return ptr_offset(lb, a, false, e.loc);
            }
            const RVal b = read(lb, e.loc);
            if (op == "&&" || op == "||") {
                // Both sides are evaluated: texture reads and loads are pure (must_be_guarded: the other operands).
                RVal x = to_bool(a, e.loc), y = to_bool(b, e.loc);
                const int t = t_vec(SK::Bool, std::max(width(x.t), width(y.t)));
                x = convert(x, t, e.loc);
                y = convert(y, t, e.loc);
                if (is_const(x.v) && is_const(y.v)) {
                    const std::vector<uint32_t> cx = const_comps(x.v, t), cy = const_comps(y.v, t);
                    std::vector<uint32_t> out;
                    for (size_t k = 0; k < cx.size(); ++k) {
                        const bool p = cnum(cx[k], SK::Bool).i != 0, q = cnum(cy[k], SK::Bool).i != 0;
                        out.push_back(c_bool(op == "&&" ? p && q : p || q));
                    }
                    return lv_of({make_vec_const(t, out), t});
                }
                return lv_of({i_binop(op == "&&" ? 10u : 11u, x.v, y.v, air_t(t)), t});
            }
            if (op == "==" || op == "!=" || op == "<" || op == "<=" || op == ">" || op == ">=") {
                return lv_of(compare(op, a, b, e.loc));
            }
            return lv_of(arith(op, a, b, e.loc));
        }
        case Expr::Assign: {
            if (e.kids[0]->kind == Expr::Ident) {
                if (Sym* ps = lookup_mut(e.kids[0]->name); ps && ps->k == Sym::BufPtr && ps->ptr_var) {
                    if (e.name != "=" && e.name != "+=" && e.name != "-=") fail(e.loc, "operator " + e.name + " on a pointer");
                    LV r;
                    if (e.name == "=") {
                        r = pointer_value(*e.kids[1], ps->decl_t, ps->as, e.loc);
                    } else {  // p += n / p -= n
                        if (ps->v == ~0u) fail(e.loc, "pointer '" + e.kids[0]->name + "' is used before it is assigned");
                        r = ptr_offset(eval(*e.kids[0]), rv(*e.kids[1]), e.name == "-=", e.loc);
                    }
                    bind_pointer(*ps, r);
                    return r;
                }
            }
            const LV x = eval_place(*e.kids[0]);
            if (is_ptr_place(x, is_ptr_t(x.t))) {
                if (e.name == "+=" || e.name == "-=") return step_pointer(x, rv(*e.kids[1]), e.name == "-=", e.loc);
                if (e.name != "=") fail(e.loc, "operator " + e.name + " on a pointer");
                if (x.as == 2) fail(e.loc, "assignment to constant memory");
                const MType pt = ty(x.t);
                const LV p = pointer_value(*e.kids[1], pt.elem, pt.as, e.loc);
                i_store(x.v, p.v);
                return settle(x);
            }
            if (e.kids[1]->kind == Expr::InitList) fail(e.kids[1]->loc, "{ ... } in an assignment");
            RVal v = rv(*e.kids[1]);
            if (e.name != "=") {
                const RVal old = read(x, e.loc);
                const std::string op = e.name.substr(0, e.name.size() - 1);
                v = arith(op, old, v, e.loc);
            }
            if (x.k == LV::Mem && !x.swz.empty()) {
                write(x, v, e.loc);
                return lv_of(convert(v, x.t, e.loc));
            }
            if (x.k == LV::Mem && !is_packed(x.t) && (ty(x.t).k == MType::Struct || ty(x.t).k == MType::Array)) {
                if (v.t != x.t) fail(e.loc, "cannot assign " + type_str(v.t) + " to " + type_str(x.t));
                if (x.as == 2) fail(e.loc, "assignment to constant memory");
                if (x.as != 0) {
                    // Device / threadgroup memory (a hull kernel's control-point and factor buffers, its patch in
                    // threadgroup memory): member by member.
                    store_agg(x.v, x.t, v.v, x.as != 3);
                } else {
                    i_store(x.v, v.v);
                }
                return lv_of(v);
            }
            write(x, v, e.loc);
            return lv_of(convert(v, plain_of(x.t), e.loc));
        }
        case Expr::Comma:
            (void)eval(*e.kids[0]);
            return eval(*e.kids[1]);
        case Expr::Ternary: {
            RVal c0 = rv(*e.kids[0]);
            RVal a, b;
            if (!const_only_ && (is_ptr_t(c0.t) || (is_num(c0.t) && width(c0.t) == 1)) &&
                (must_be_guarded(*e.kids[1]) || must_be_guarded(*e.kids[2]))) {
                // Each side in a block of its own, its value kept in memory; the one that did not run is not chosen.
                c0 = to_scalar_bool(c0, e.loc);
                const uint32_t blocks[2] = {new_block(), new_block()};
                const uint32_t merge = new_block();
                uint32_t slot[2];
                cond_br(c0.v, blocks[0], blocks[1]);
                for (int k = 0; k < 2; ++k) {
                    cur_ = blocks[k];
                    place(cur_);
                    RVal& side = k == 0 ? a : b;
                    side = rv(*e.kids[static_cast<size_t>(k) + 1]);
                    const MType& st = ty(side.t);
                    if (!is_num(side.t) && !is_mat(side.t) && !is_simd_mat(side.t) && st.k != MType::Struct && !(is_ptr_t(side.t) && st.as != 3)) {
                        fail(e.loc, "?: on " + type_str(side.t) + " is not supported");
                    }
                    slot[k] = alloca_of(side.t);
                    i_store(slot[k], side.v);
                    br(merge);
                }
                cur_ = merge;
                place(merge);
                const bool ptr = is_ptr_t(a.t) || is_ptr_t(b.t);  // beside one, nullptr or 0 has to stay a constant
                if (!ptr || !is_const(a.v)) a.v = i_load(slot[0], a.t);
                if (!ptr || !is_const(b.v)) b.v = i_load(slot[1], b.t);
            } else {
                a = rv(*e.kids[1]);
                b = rv(*e.kids[2]);
            }
            int t = a.t;
            if (is_ptr_t(a.t) || is_ptr_t(b.t)) {
                t = is_ptr_t(a.t) ? a.t : b.t;
                a = convert(a, t, e.loc);
                b = convert(b, t, e.loc);
            } else if (a.t != b.t) {
                t = common_type(a.t, b.t, e.loc, true);
            }
            if (is_num(t)) {
                a = convert(a, t, e.loc);
                b = convert(b, t, e.loc);
            }
            RVal c = to_bool(c0, e.loc);
            if (is_num(t) && width(c.t) == 1 && width(t) > 1) c = splat(c, width(t));
            if (is_num(t) && width(c.t) != width(t)) fail(e.loc, "?: condition width does not match its operands");
            if (!is_num(t) && width(c.t) != 1) fail(e.loc, "?: with a vector condition on " + type_str(t));
            if (is_const(c.v) && width(c.t) == 1) return lv_of(cnum(c.v, SK::Bool).i ? a : b);
            return lv_of({i_select(c.v, a.v, b.v, air_t(t)), t});
        }
        case Expr::InitList:
            fail(e.loc, "{ ... } is only allowed in an initializer");
        case Expr::Pack: fail(e.loc, "a parameter pack is only expanded in the arguments of a call");
        case Expr::SizeOf: {
            // A size_t in Metal. A uint here, which every size fits: the GPU need not have 64-bit integers for it.
            const int t = e.kids.empty() ? resolve_type(e.cast_type(), Place::Pointee) : unevaluated(*e.kids[0]);
            if (!is_num(t) && !is_packed(t) && ty(t).k != MType::Struct && ty(t).k != MType::Array) fail(e.loc, "sizeof(" + type_str(t) + ") is not supported");
            const uint64_t align = std::max<uint64_t>(air_type_align(m_, air_t(t)), 1);
            return lv_of({c_i32(static_cast<uint32_t>((air_type_byte_size(m_, air_t(t)) + align - 1) / align * align)), t_scalar(SK::UInt)});
        }
        case Expr::Cast: {
            if (e.cast_type().is_ptr && (e.name.empty() || e.name == "reinterpret_cast") && e.kids[0]->kind != Expr::InitList) {
                // A pointer cast used as a value (the pointer argument of atomic_*_explicit): pointer_value.
                const std::string& as = e.cast_type().addrspace;
                return pointer_value(e, -1, as == "constant" ? 2u : as == "threadgroup" ? 3u : as == "object_data" ? 6u : 1u, e.loc);
            }
            if (is_thread_ref(e.cast_type())) {
                // `reinterpret_cast<thread const depth2d<T>&>(t)` of a texture2d<T> (SPIRV-Cross's spvDepthCast): the same
                // texture, sampled with the member functions of the other type.
                const int rt = resolve_type(referenced_type(e.cast_type()));
                LV v = eval(*e.kids[0]);
                if (v.k == LV::Tex && ty(rt).k == MType::Texture) {
                    v.t = rt;
                    v.wrap = -1;
                    return v;
                }
                if (v.k == LV::Mem && v.swz.empty() && v.t == rt) return v;
                fail(e.loc, "cast of " + type_str(v.t) + " to " + type_str(rt) + "& is not supported");
            }
            const int t = resolve_type(e.cast_type());
            if (e.kids[0]->kind == Expr::InitList) {
                // Compound literal `(T){ ... }`: a temporary initialized like `T tmp = { ... };`.
                if (!is_num(t) && ty(t).k != MType::Struct && ty(t).k != MType::Array) {
                    fail(e.loc, "compound literal of type " + type_str(t) + " is not supported");
                }
                LV tmp;
                tmp.k = LV::Mem;
                tmp.t = t;
                tmp.v = alloca_of(t);
                init_memory(tmp.v, t, *e.kids[0]);
                return tmp;
            }
            if (e.name == "reinterpret_cast" && !(is_num(t) && width(t) == 1 && is_wide_sk(sk(t)))) {
                fail(e.loc, "reinterpret_cast to " + type_str(t) + " is not supported (pointer types only)");
            }
            if (ty(t).k == MType::Void) {  // `(void)x;` says "not used"
                (void)eval(*e.kids[0]);
                return lv_of({~0u, t_void()});
            }
            RVal v = rv(*e.kids[0]);
            if (v.t == t && !is_num(t)) return lv_of(v);
            if (!is_num(t)) fail(e.loc, "cast to " + type_str(t) + " is not supported");
            if (is_ptr_t(v.t)) v = address_of(v);
            if (e.name == "as_type") {
                // The same bits as another type of the same size, in as many lanes or not: as_type<half4>(ushort4),
                // as_type<ulong>(uint2), the low word first.
                if (!is_num(v.t) || sk(v.t) == SK::Bool || sk(t) == SK::Bool ||
                    (width(v.t) == 3) != (width(t) == 3) || width(v.t) * sk_bits(sk(v.t)) != width(t) * sk_bits(sk(t))) {
                    fail(e.loc, "as_type<" + type_str(t) + "> of " + type_str(v.t) + " is not supported");
                }
                if (width(v.t) == width(t) && (sk(v.t) == sk(t) || (is_int_sk(sk(v.t)) && is_int_sk(sk(t))))) {
                    return lv_of({v.v, t});
                }
                // In the value of a program-scope constant: no instruction can stand there.
                if (uint32_t c = 0; const_only_ && is_const(v.v) && bitcast_const(v.v, v.t, t, c)) return lv_of({c, t});
                return lv_of({i_cast(11 /* bitcast */, v.v, air_t(t)), t});
            }
            return lv_of(construct(t, {v}, e.loc));
        }
    }
    fail(e.loc, "unsupported expression");
}

void Compiler::stmt(const Stmt& s) {
    const Nested level(*this, s.loc);
    cur_loc_ = s.loc;
    switch (s.kind) {
        case Stmt::Empty: return;
        case Stmt::Block:
            scopes_.emplace_back();
            for (const auto& k : s.body) stmt(*k);
            scopes_.pop_back();
            return;
        case Stmt::Decl: decl(s, false); return;
        case Stmt::ExprS: (void)eval(*s.expr); return;
        case Stmt::If: {
            const RVal c = to_scalar_bool(rv(*s.cond), s.cond->loc);
            if (is_const(c.v)) {
                // Decided when the function is compiled (function constants): only the branch taken is.
                const size_t k = cnum(c.v, SK::Bool).i != 0 ? 0 : 1;
                if (k < s.body.size()) {
                    scopes_.emplace_back();
                    stmt(*s.body[k]);
                    scopes_.pop_back();
                }
                return;
            }
            const uint32_t then_b = new_block();
            const uint32_t else_b = s.body.size() > 1 ? new_block() : ~0u;
            const uint32_t merge = new_block();
            cond_br(c.v, then_b, else_b != ~0u ? else_b : merge);
            enter(then_b);
            scopes_.emplace_back();
            stmt(*s.body[0]);
            scopes_.pop_back();
            if (else_b != ~0u) {
                if (!blocks_[cur_].term) br(merge);
                cur_ = else_b;
                place(else_b);
                scopes_.emplace_back();
                stmt(*s.body[1]);
                scopes_.pop_back();
            }
            enter(merge);
            return;
        }
        case Stmt::While: {
            const uint32_t header = new_block();
            const uint32_t exit = new_block();
            enter(header);
            const bool always = s.cond->kind == Expr::BoolLit && s.cond->int_value != 0;
            if (!always) {
                const RVal c = to_scalar_bool(rv(*s.cond), s.cond->loc);
                const uint32_t body = new_block();
                cond_br(c.v, body, exit);
                cur_ = body;
                place(body);
            }
            loops_.push_back({exit, header});
            scopes_.emplace_back();
            stmt(*s.body[0]);
            scopes_.pop_back();
            loops_.pop_back();
            if (!blocks_[cur_].term) br(header);
            cur_ = exit;
            place(exit);
            return;
        }
        case Stmt::DoWhile: {
            const uint32_t body = new_block();
            const uint32_t latch = new_block();
            const uint32_t exit = new_block();
            enter(body);
            loops_.push_back({exit, latch});
            scopes_.emplace_back();
            stmt(*s.body[0]);
            scopes_.pop_back();
            loops_.pop_back();
            enter(latch);
            const RVal c = to_scalar_bool(rv(*s.cond), s.cond->loc);
            cond_br(c.v, body, exit);
            cur_ = exit;
            place(exit);
            return;
        }
        case Stmt::For: {
            scopes_.emplace_back();
            if (s.init) stmt(*s.init);
            const uint32_t header = new_block();
            const uint32_t step = new_block();
            const uint32_t exit = new_block();
            enter(header);
            if (s.cond) {
                const RVal c = to_scalar_bool(rv(*s.cond), s.cond->loc);
                const uint32_t body = new_block();
                cond_br(c.v, body, exit);
                cur_ = body;
                place(body);
            }
            loops_.push_back({exit, step});
            scopes_.emplace_back();
            stmt(*s.body[0]);
            scopes_.pop_back();
            loops_.pop_back();
            enter(step);
            if (s.expr) (void)eval(*s.expr);
            br(header);
            cur_ = exit;
            place(exit);
            scopes_.pop_back();
            return;
        }
        case Stmt::Switch: {
            RVal c = rv(*s.cond);
            if (!is_num(c.t) || width(c.t) != 1 || is_float_sk(sk(c.t))) fail(s.cond->loc, "switch on " + type_str(c.t));
            // The switch is emitted on a 32-bit selector: bool, 8- and 16-bit ones are promoted (C's integer promotion;
            // until 2026-12-09 a 16-bit selector went in as it was, a type mismatch).
            if (is_wide_sk(sk(c.t))) fail(s.cond->loc, "switch on " + type_str(c.t));
            if (sk(c.t) == SK::Bool || is_small_sk(sk(c.t))) {
                c = convert(c, t_scalar(sk(c.t) == SK::UShort ? SK::UInt : SK::Int), s.cond->loc);
            }
            const Stmt& body = *s.body[0];
            if (body.kind != Stmt::Block) fail(body.loc, "switch body must be a block");
            const uint32_t exit = new_block();
            std::vector<uint32_t> label_block(body.body.size(), ~0u);
            AirInst sw;
            sw.rec_code = 12;
            sw.explicit_type = a_int(32);
            uint32_t default_b = exit;
            std::set<uint64_t> seen;
            for (size_t k = 0; k < body.body.size(); ++k) {
                const Stmt& st = *body.body[k];
                if (st.kind == Stmt::Case) {
                    const int v = const_int(*st.expr, "case label");
                    const uint64_t key = static_cast<uint32_t>(v);
                    if (!seen.insert(key).second) fail(st.loc, "duplicate case value");
                    label_block[k] = new_block();
                    sw.switch_cases.emplace_back(key, label_block[k]);
                } else if (st.kind == Stmt::Default) {
                    if (default_b != exit) fail(st.loc, "two default labels");
                    label_block[k] = new_block();
                    default_b = label_block[k];
                }
            }
            sw.args = {c.v, default_b};
            terminate(std::move(sw));
            loops_.push_back({exit, ~0u});
            scopes_.emplace_back();
            for (size_t k = 0; k < body.body.size(); ++k) {
                const Stmt& st = *body.body[k];
                if (label_block[k] != ~0u) {
                    enter(label_block[k]);
                    continue;
                }
                stmt(st);
            }
            scopes_.pop_back();
            loops_.pop_back();
            enter(exit);
            return;
        }
        case Stmt::Case:
        case Stmt::Default: fail(s.loc, "case label outside the top level of a switch block");
        case Stmt::Break:
            if (loops_.empty()) fail(s.loc, "break outside a loop or switch");
            br(loops_.back().brk);
            return;
        case Stmt::Continue: {
            for (auto it = loops_.rbegin(); it != loops_.rend(); ++it) {
                if (it->cont != ~0u) {
                    br(it->cont);
                    return;
                }
            }
            fail(s.loc, "continue outside a loop");
        }
        case Stmt::Return: {
            if (!inline_.empty() && inline_.back().auto_ret) {
                // `auto` helper: the first return value fixes the type; later ones convert to it.
                const size_t fi = inline_.size() - 1;
                if (!s.expr) fail(s.loc, "return without a value in an auto function");
                const RVal v = rv(*s.expr);
                if (inline_[fi].result == ~0u) {
                    const bool matrix = ty(v.t).k == MType::Array && ty(v.t).mat;
                    if (!is_num(v.t) && ty(v.t).k != MType::Struct && !matrix) {
                        fail(s.loc, "helper functions returning " + type_str(v.t) + " are not supported");
                    }
                    ret_t_ = v.t;
                    inline_[fi].result = alloca_of(v.t);
                }
                if (v.t != ret_t_ && !(is_num(v.t) && is_num(ret_t_))) {
                    fail(s.loc, "return of " + type_str(v.t) + " from a function returning " + type_str(ret_t_));
                }
                i_store(inline_[fi].result, is_num(ret_t_) ? convert(v, ret_t_, s.loc).v : v.v);
                br(inline_[fi].exit);
                return;
            }
            if (!inline_.empty()) {
                // Return from an inlined helper: the value goes to its result variable, control to its exit.
                // A copy: the value may itself be a call, and inlining that call moves the frames in memory.
                const InlineFrame fr = inline_.back();
                if (ty(ret_t_).k == MType::Void) {
                    if (s.expr) fail(s.loc, "return with a value in a void function");
                } else {
                    if (!s.expr) fail(s.loc, "return without a value");
                    if (is_handle(ret_t_)) {
                        const MType rt = ty(ret_t_);
                        const size_t fi = inline_.size() - 1;
                        const LV v = rt.k == MType::BufPtr ? pointer_value(*s.expr, rt.elem, rt.as, s.loc) : eval(*s.expr);
                        if (rt.k == MType::Texture ? v.k != LV::Tex || v.t != ret_t_ : rt.k == MType::Sampler && v.k != LV::Smp) {
                            fail(s.loc, "return of " + type_str(v.t) + " from a function returning " + type_str(ret_t_));
                        }
                        if (inline_[fi].res.k != LV::RV && inline_[fi].res.v != v.v) {
                            fail(s.loc, "a helper function returning one of several pointers or textures is not supported");
                        }
                        inline_[fi].res = v;
                        br(inline_[fi].exit);
                        return;
                    }
                    LV dst;
                    dst.k = LV::Mem;
                    dst.t = ret_t_;
                    dst.v = fr.result;
                    const RVal v = rv(*s.expr);
                    if (is_num(ret_t_)) {
                        write(dst, convert(v, ret_t_, s.loc), s.loc);
                    } else {
                        if (v.t != ret_t_) fail(s.loc, "return of " + type_str(v.t) + " from a function returning " + type_str(ret_t_));
                        i_store(fr.result, v.v);
                    }
                }
                br(fr.exit);
                return;
            }
            AirInst i;
            i.rec_code = 10;
            if (ty(ret_t_).k == MType::Void) {
                if (s.expr) fail(s.loc, "return with a value in a void function");
            } else {
                if (!s.expr) fail(s.loc, "return without a value");
                const RVal v = rv(*s.expr);
                if (is_num(ret_t_)) {
                    i.args = {convert(v, ret_t_, s.loc).v};
                } else {
                    if (v.t != ret_t_) fail(s.loc, "return of " + type_str(v.t) + " from a function returning " + type_str(ret_t_));
                    i.args = {v.v};
                }
            }
            terminate(std::move(i));
            return;
        }
    }
    fail(s.loc, "unsupported statement");
}

// Drops unreachable blocks, numbers the rest in placement order, puts the allocas first.
void Compiler::finish_blocks(SrcLoc end) {
    (void)end;
    const size_t nb = blocks_.size();
    auto succs = [&](const Block& b) {
        std::vector<uint32_t> s;
        if (b.insts.empty()) return s;
        const AirInst& t = b.insts.back();
        if (t.rec_code == 11) {
            s.push_back(t.args[0]);
            if (t.args.size() >= 3) s.push_back(t.args[1]);
        } else if (t.rec_code == 12) {
            s.push_back(t.args[1]);
            for (const auto& c : t.switch_cases) s.push_back(c.second);
        }
        return s;
    };
    std::vector<uint8_t> reach(nb, 0);
    std::vector<uint32_t> q{0};
    reach[0] = 1;
    for (size_t k = 0; k < q.size(); ++k) {
        for (uint32_t s : succs(blocks_[q[k]])) {
            if (!reach[s]) {
                reach[s] = 1;
                q.push_back(s);
            }
        }
    }
    std::vector<uint32_t> live;
    for (uint32_t b = 0; b < nb; ++b) {
        if (!reach[b]) continue;
        if (blocks_[b].falls_off) {
            fail(blocks_[b].falls_loc, blocks_[b].falls_name.empty()
                                           ? std::string("control reaches the end of a non-void function")
                                           : "'" + blocks_[b].falls_name + "' can end without returning a value");
        }
        if (!blocks_[b].term) fail(end, "internal: open block");
        live.push_back(b);
    }
    std::sort(live.begin(), live.end(), [&](uint32_t a, uint32_t b) { return blocks_[a].order < blocks_[b].order; });
    if (live.empty() || live[0] != 0) fail(end, "internal: entry block is not first");
    std::vector<uint32_t> renum(nb, ~0u);
    for (size_t k = 0; k < live.size(); ++k) renum[live[k]] = static_cast<uint32_t>(k);
    m_.insts.clear();
    size_t total = prologue_.size() + prologue_loads_.size();
    for (uint32_t b : live) total += blocks_[b].insts.size();
    m_.insts.reserve(total);
    for (AirInst& p : prologue_) {
        p.bb_idx = 0;
        m_.insts.push_back(std::move(p));
    }
    for (AirInst& p : prologue_loads_) {
        p.bb_idx = 0;
        m_.insts.push_back(std::move(p));
    }
    for (uint32_t b : live) {
        for (AirInst& in : blocks_[b].insts) {
            in.bb_idx = renum[b];
            if (in.rec_code == 11) {
                in.args[0] = renum[in.args[0]];
                if (in.args.size() >= 3) in.args[1] = renum[in.args[1]];
            } else if (in.rec_code == 12) {
                in.args[1] = renum[in.args[1]];
                for (auto& c : in.switch_cases) c.second = renum[c.second];
            }
            m_.insts.push_back(std::move(in));
        }
    }
    m_.num_bbs = static_cast<uint32_t>(live.size());
}

// A [[buffer(n)]] parameter whose struct has [[id(n)]] members is an argument buffer: its members as the metadata of a
// compiled library lists them, for MTLArgumentEncoder (msl_argument_buffer_layout).
void Compiler::argument_buffer_meta(AirParamMeta& meta, const Param& p, int st) {
    if (ty(st).k != MType::Struct) return;
    const std::vector<StructInfo::Member> members = structs_[static_cast<size_t>(ty(st).sid)].members;
    const auto id_of = [&](const StructInfo::Member& m) -> const Attr* {
        for (const Attr& a : m.decl->attrs) {
            if (a.name == "id") return &a;
        }
        return nullptr;
    };
    if (std::none_of(members.begin(), members.end(), [&](const auto& m) { return id_of(m) != nullptr; })) return;
    const uint32_t sa = air_t(st);
    meta.semantic = "air.indirect_buffer";
    meta.arg_name = p.name;
    meta.arg_size = static_cast<uint32_t>(air_type_byte_size(m_, sa));
    for (size_t i = 0; i < members.size(); ++i) {
        if (members[i].gap()) continue;
        const auto [et, count] = array_items(members[i].type);
        AirParamMeta::StructMember sm;
        sm.offset = static_cast<uint32_t>(air_struct_field_offset(m_, sa, static_cast<uint32_t>(i)));
        sm.size = static_cast<uint32_t>(air_type_byte_size(m_, air_t(et)));
        sm.count = count;
        const TypeRef& tr = members[i].decl->type;
        sm.type = tr.name;
        if (ty(et).k == MType::Texture && !tr.targs.empty()) sm.type += "<" + tr.targs[0] + ", " + (tr.targs.size() > 1 ? tr.targs[1].substr(8) : "sample") + ">";
        sm.name = members[i].name;
        if (const Attr* a = id_of(members[i])) {
            if (a->args.size() != 1) fail(a->loc, "id() takes one index");
            const int id = const_int(*a->args[0], "argument index");
            if (id < 0) fail(a->loc, "argument index out of range");
            sm.id = static_cast<uint32_t>(id);
            sm.kind = ty(et).k == MType::BufPtr    ? "air.buffer"
                      : ty(et).k == MType::Texture ? "air.texture"
                      : ty(et).k == MType::Sampler ? "air.sampler"
                                                   : "air.indirect_constant";
        }
        meta.arg_members.push_back({sm.offset, sm.size, sm.id, std::max(1u, sm.count), sm.kind, sm.name});
        meta.struct_members.push_back(std::move(sm));
    }
}

bool Compiler::argument_buffer(const FunctionDecl& f, uint32_t index, AirParamMeta& out) {
    collect_structs();
    collect_globals();
    for (const Param& p : f.params) {
        for (const Attr& a : p.attrs) {
            if (a.name != "buffer" || a.args.size() != 1 || const_int(*a.args[0], "buffer index") != static_cast<int>(index)) continue;
            const MType mt = ty(resolve_type(p.type));
            if (mt.k != MType::BufRef && mt.k != MType::BufPtr) return false;
            out = AirParamMeta{};
            out.location_idx = index;
            out.location_count = 1;
            argument_buffer_meta(out, p, mt.elem);
            return out.semantic == "air.indirect_buffer";
        }
    }
    return false;
}

void Compiler::compile(const FunctionDecl& f, ShaderStage stage) {
    stage_ = stage;
    fn_name_ = f.name;
    collect_structs();
    collect_globals();
    for (const auto& a : f.attrs) {
        if (a.name == "early_fragment_tests" && stage == ShaderStage::Fragment) {
            m_.early_fragment_tests = true;
        } else if (a.name == "max_total_threads_per_threadgroup" && in_threadgroup()) {
            // The most threads a dispatch will ask for: Vulkan's pipelines take any size the device has.
        } else if (a.name == "max_total_threadgroups_per_mesh_grid" && stage == ShaderStage::Object) {
        } else if (a.name == "patch" && stage == ShaderStage::Vertex) {
            // [[patch(triangle|quad, N)]]: a post-tessellation vertex function (lowered as TessellationEvaluation).
            // N may be left out; SPIRV-Cross writes 0 when it does not know it (two domain shaders of Elden Ring). The
            // inputs are then arrays of the most a patch has, and only draws with patches of that size are made.
            const std::string kind = (a.args.size() == 1 || a.args.size() == 2) && a.args[0]->kind == Expr::Ident ? a.args[0]->name.str() : "";
            if (kind != "triangle" && kind != "quad") fail(a.loc, "patch() takes triangle or quad and a control-point count");
            const int n = a.args.size() == 2 ? const_int(*a.args[1], "control-point count") : 0;
            if (n < 0 || n > 32) fail(a.loc, "control-point count out of range");
            m_.patch_type = kind == "triangle" ? 1u : 2u;
            m_.patch_cps = n != 0 ? static_cast<uint32_t>(n) : 32u;
        } else {
            fail(a.loc, "function attribute [[" + a.name + "]] is not supported");
        }
    }
    ret_t_ = resolve_type(f.ret);
    m_.stage = stage;

    // Return type -> output metadata.
    if (in_threadgroup() && ty(ret_t_).k != MType::Void) fail(f.ret.loc, "a " + f.qualifier + " function must return void");
    if (ty(ret_t_).k == MType::Struct) {
        const StructInfo& si = structs_[static_cast<size_t>(ty(ret_t_).sid)];
        for (size_t i = 0; i < si.members.size(); ++i) {
            if (si.members[i].gap()) continue;
            const StructMember& mb = *si.members[i].decl;
            AirOutputMeta om;
            om.field_idx = static_cast<uint32_t>(i);
            om.type_name = type_str(si.members[i].type);
            om.arg_name = mb.name;
            bool present = true;
            for (const Attr& a : mb.attrs) {
                if (a.name == "function_constant") {
                    // UnityPlayer's clear shader: `float4 col1 [[color(1), function_constant(clearTarget1)]];`. Without
                    // the constant the member is an ordinary variable and the shader has no such output.
                    present = function_constant_present(a, "an output member");
                } else if (a.name == "position" && stage == ShaderStage::Vertex) {
                    om.semantic = "air.position";
                } else if (a.name == "invariant") {
                    om.invariant = true;
                } else if (a.name == "user" && stage == ShaderStage::Vertex) {
                    if (a.args.size() != 1 || a.args[0]->kind != Expr::Ident) fail(a.loc, "user() takes one name");
                    om.semantic = "air.vertex_output";
                    om.user_name = varying_link_name(a.args[0]->name);
                } else if ((a.name == "flat" || a.name == "center_perspective" || a.name == "center_no_perspective" ||
                            a.name == "centroid_perspective" || a.name == "sample_perspective" ||
                            a.name == "centroid_no_perspective" || a.name == "sample_no_perspective") &&
                           stage == ShaderStage::Vertex) {
                    // Interpolation is the fragment input's (the lowering reads it there).
                } else if (a.name == "point_size" && stage == ShaderStage::Vertex) {
                    om.semantic = "air.point_size";
                } else if ((a.name == "render_target_array_index" || a.name == "viewport_array_index") && stage == ShaderStage::Vertex) {
                    if (!is_num(si.members[i].type) || width(si.members[i].type) != 1 || !is_int_sk(sk(si.members[i].type))) {
                        fail(a.loc, "[[" + a.name + "]] must be an integer");
                    }
                    om.semantic = "air." + a.name;
                } else if (a.name == "clip_distance" && stage == ShaderStage::Vertex) {
                    om.semantic = "air.clip_distance";
                    om.clip_array_size = ty(si.members[i].type).k == MType::Array ? ty(si.members[i].type).n : 1;
                } else if (a.name == "color" && stage == ShaderStage::Fragment) {
                    if (a.args.empty() || a.args.size() > 1) fail(a.loc, "color() takes one index");
                    const int n = const_int(*a.args[0], "color index");
                    if (n < 0 || n > 7) fail(a.loc, "color index out of range");
                    om.semantic = "air.render_target";
                    om.render_target = static_cast<uint32_t>(n);
                } else if (a.name == "index" && stage == ShaderStage::Fragment) {
                    if (a.args.size() != 1) fail(a.loc, "index() takes one value");
                    om.rt_index = static_cast<uint32_t>(const_int(*a.args[0], "index"));
                } else if (a.name == "depth" && stage == ShaderStage::Fragment) {
                    om.semantic = "air.depth";
                    std::string q = a.args.size() == 1 && a.args[0]->kind == Expr::Ident ? a.args[0]->name.str() : "";
                    if (q != "any" && q != "greater" && q != "less") fail(a.loc, "depth() takes any / greater / less");
                    om.depth_qualifier = "air.depth_" + q;
                } else if (a.name == "sample_mask" && stage == ShaderStage::Fragment) {
                    om.semantic = "air.sample_mask";
                } else {
                    fail(a.loc, "output attribute [[" + a.name + "]] is not supported here");
                }
            }
            if (om.semantic.empty() && stage == ShaderStage::Vertex && is_num(si.members[i].type)) {
                // A vertex output without an attribute is a varying named by the member (Metal matches it to the
                // fragment input member of the same name; UnityPlayer's built-in blit shader).
                om.semantic = "air.vertex_output";
                om.user_name = varying_link_name(mb.name);
            }
            if (om.semantic.empty()) fail(mb.loc, "output member '" + mb.name + "' has no [[position]] / [[user]] / [[color]] attribute");
            if (present) m_.output_meta.push_back(om);
        }
        if (m_.output_meta.empty() && stage == ShaderStage::Fragment && !si.members.empty()) {
            // Every output is switched off: named, because an empty list means "one color output" to the lowering.
            AirOutputMeta none;
            none.semantic = "air.no_output";
            m_.output_meta.push_back(none);
        }
    } else if (stage == ShaderStage::Vertex && is_num(ret_t_) && width(ret_t_) == 4 && sk(ret_t_) == SK::Float) {
        AirOutputMeta om;  // `vertex float4 f(...)`: the position
        om.type_name = type_str(ret_t_);
        om.semantic = "air.position";
        m_.output_meta.push_back(om);
    } else if (stage == ShaderStage::Fragment && is_num(ret_t_)) {
        // `fragment half4 f(...)`: the value is color(0).
        AirOutputMeta om;
        om.field_idx = 0;
        om.type_name = type_str(ret_t_);
        om.semantic = "air.render_target";
        om.render_target = 0;
        m_.output_meta.push_back(om);
    } else if (ty(ret_t_).k != MType::Void) {
        fail(f.ret.loc, "the return type of an entry function must be a struct or void (or a color for a fragment)");
    }

    // Parameters.
    struct PendingParam {
        uint32_t air = 0;
        AirParamMeta meta;
    };
    std::vector<PendingParam> pp;
    struct ParamSym {
        std::string name;
        Sym sym;
        SrcLoc loc;
        std::vector<size_t> param_idx;  // into pp
        bool spill = false;             // a plain value: copied into a variable (it may be assigned)
        bool absent = false;            // [[function_constant(c)]] with c false: a variable holding 0, no parameter
    };
    std::vector<ParamSym> psyms;
    std::set<std::string> used_slots;
    for (const Param& p : f.params) {
        const int t = param_type(p);
        const MType mt = ty(t);
        ParamSym ps;
        ps.name = p.name;
        ps.loc = p.loc;
        std::string role;
        int slot = -1;
        const Attr* role_attr = nullptr;
        const Attr* fc_attr = nullptr;
        for (const Attr& a : p.attrs) {
            if (a.name == "function_constant") {
                // Conditional parameter (Unity 6: `uint mtl_BaseVertex [[base_vertex, function_constant(
                // has_base_vertex_instance)]]`): it exists only when the bool function constant is true.
                fc_attr = &a;
                continue;
            }
            if (a.name == "buffer" || a.name == "texture" || a.name == "sampler" || a.name == "attribute" || a.name == "threadgroup") {
                if (a.args.size() != 1) fail(a.loc, a.name + "() takes one index");
                slot = const_int(*a.args[0], "binding index");
                role = a.name;
            } else if (a.name == "color") {
                // Framebuffer fetch: the pixel's current value of color attachment n (Unity 6 HLSLcc:
                // `float4 hlslcc_fbinput_0 [[color(rp_input_remap_0), function_constant(has_framebuffer_fetch)]]`).
                if (a.args.size() != 1) fail(a.loc, "color() takes one index");
                if (stage != ShaderStage::Fragment) fail(a.loc, "[[color]] parameter outside a fragment function");
                slot = const_int(*a.args[0], "color index");
                role = a.name;
            } else if (a.name == "stage_in" || a.name == "position" || a.name == "instance_id" ||
                       a.name == "vertex_id" || a.name == "base_instance" || a.name == "base_vertex" ||
                       a.name == "front_facing" || a.name == "sample_id" || a.name == "render_target_array_index" ||
                       a.name == "viewport_array_index" || a.name == "primitive_id" ||
                       a.name == "thread_position_in_grid" || a.name == "thread_position_in_threadgroup" ||
                       a.name == "threadgroup_position_in_grid" || a.name == "thread_index_in_threadgroup" ||
                       a.name == "threads_per_threadgroup" || a.name == "threadgroups_per_grid" ||
                       a.name == "threads_per_grid" || a.name == "patch_id" || a.name == "position_in_patch" ||
                       a.name == "thread_index_in_simdgroup" || a.name == "threads_per_simdgroup" ||
                       a.name == "simdgroup_index_in_threadgroup" || a.name == "payload" || a.name == "barycentric_coord") {
                role = a.name;
            } else if ((a.name == "center_perspective" || a.name == "center_no_perspective") && stage == ShaderStage::Fragment) {
                continue;  // of a [[barycentric_coord]]
            } else {
                fail(a.loc, "parameter attribute [[" + a.name + "]] is not supported");
            }
            role_attr = &a;
        }
        const bool handle = mt.k == MType::Mesh || mt.k == MType::MeshGrid;
        if (role.empty() && !handle) fail(p.loc, "parameter '" + p.name + "' has no binding attribute");
        bool fc_present = !fc_attr || function_constant_present(*fc_attr, "a parameter");
        if (fc_present &&
            !used_slots.insert(role + ":" + std::to_string(slot) + (slot < 0 ? p.name : "")).second && slot >= 0) {
            fail(role_attr->loc, "two parameters bound to " + role + "(" + std::to_string(slot) + ")");
        }
        PendingParam q;
        q.meta.type_name = type_str(t);
        if (handle) {
            const bool mesh = mt.k == MType::Mesh;
            if (stage != (mesh ? ShaderStage::Mesh : ShaderStage::Object) || !role.empty()) {
                fail(p.loc, std::string("a ") + (mesh ? "mesh belongs to a mesh" : "mesh_grid_properties belongs to an object") + " function");
            }
            q.air = air_t(t);
            q.meta.semantic = mesh ? "air.mesh" : "air.mesh_grid_properties";
            q.meta.arg_name = p.name;
            if (mesh) mesh_type_info(t);
            ps.sym.k = Sym::Handle;
            ps.sym.t = t;
        } else if (role == "threadgroup" || role == "payload") {
            // Threadgroup memory whose length the encoder gives (-setThreadgroupMemoryLength:atIndex:); the record an
            // object function hands to its mesh functions.
            const bool shared = role == "threadgroup";
            if ((mt.k != MType::BufRef && mt.k != MType::BufPtr) || mt.as != (shared ? 3u : 6u)) {
                fail(p.loc, "[[" + role + "]] parameter must be a reference or pointer to " + (shared ? "threadgroup" : "object_data") + " memory");
            }
            if (!in_threadgroup() || (!shared && stage == ShaderStage::Compute)) fail(p.loc, "[[" + role + "]] in a " + f.qualifier + " function");
            if (shared && (slot < 0 || slot > 30)) fail(p.loc, "threadgroup memory index out of range");
            q.air = a_ptr(mt.as);
            q.meta.semantic = shared ? "air.buffer" : "air.payload";
            if (shared) q.meta.location_idx = static_cast<uint32_t>(slot);
            q.meta.type_name = type_str(mt.elem);
            q.meta.arg_name = p.name;
            q.meta.arg_size = static_cast<uint32_t>(air_type_byte_size(m_, air_t(mt.elem)));
            q.meta.arg_align = static_cast<uint32_t>(air_type_align(m_, air_t(mt.elem)));
            ps.sym.k = mt.k == MType::BufRef ? Sym::Buffer : Sym::BufPtr;
            ps.sym.t = mt.elem;
            ps.sym.as = mt.as;
        } else if (role == "buffer") {
            if (mt.k != MType::BufRef && mt.k != MType::BufPtr) fail(p.loc, "[[buffer]] parameter must be a reference or pointer");
            if (slot < 0 || slot > 30) fail(p.loc, "buffer index out of range");
            q.air = a_ptr(mt.as);
            q.meta.semantic = "air.buffer";
            q.meta.location_idx = static_cast<uint32_t>(slot);
            q.meta.type_name = type_str(mt.elem);
            // As air.arg_type_align_size of Apple's compiler: what the buffer's address is a multiple of (ubo_cbuffers_exact).
            q.meta.arg_align = p.type.name.rfind("packed_", 0) == 0 ? 4u : static_cast<uint32_t>(air_type_align(m_, air_t(mt.elem)));
            ps.sym.k = mt.k == MType::BufRef ? Sym::Buffer : Sym::BufPtr;
            ps.sym.t = mt.elem;
            ps.sym.as = mt.as;
            argument_buffer_meta(q.meta, p, mt.elem);
        } else if (role == "texture") {
            if (mt.k != MType::Texture) fail(p.loc, "[[texture]] parameter must be a texture");
            q.air = a_ptr(1);
            q.meta.semantic = "air.texture";
            q.meta.location_idx = static_cast<uint32_t>(slot);
            ps.sym.k = Sym::Tex;
            ps.sym.t = t;
        } else if (role == "sampler") {
            if (mt.k != MType::Sampler) fail(p.loc, "[[sampler]] parameter must be a sampler");
            q.air = a_ptr(2);
            q.meta.semantic = "air.sampler";
            q.meta.location_idx = static_cast<uint32_t>(slot);
            ps.sym.k = Sym::Smp;
            ps.sym.t = t;
        } else if (role == "stage_in") {
            if (mt.k != MType::Struct) fail(p.loc, "[[stage_in]] parameter must be a struct");
            const StructInfo& si = structs_[static_cast<size_t>(mt.sid)];
            ps.sym.k = Sym::StageIn;
            ps.sym.t = t;
            for (size_t i = 0; i < si.members.size(); ++i) {
                if (si.members[i].gap()) {
                    ps.param_idx.push_back(SIZE_MAX);
                    continue;
                }
                const StructMember& mb = *si.members[i].decl;
                const int mtid = si.members[i].type;
                if (m_.patch_type != 0) {
                    // Post-tessellation vertex function: the stage_in holds the patch's control points,
                    // `patch_control_point<T> cp;` -- one opaque parameter; T's [[attribute(n)]] members are the
                    // control-point fields, read per control point at Location n (air_lower_interface.cpp).
                    if (ty(mtid).k != MType::PatchCP) {
                        fail(mb.loc, "stage_in member '" + mb.name + "' of a post-tessellation vertex function: only "
                                     "patch_control_point<T> is supported (no per-patch attributes)");
                    }
                    if (!m_.patch_cp_inputs.empty()) fail(mb.loc, "two patch_control_point members");
                    const int cpt = ty(mtid).elem;
                    const StructInfo& cs = structs_[static_cast<size_t>(ty(cpt).sid)];
                    for (const auto& cm : cs.members) {
                        if (cm.gap()) continue;
                        const StructMember& cd = *cm.decl;
                        int loc = -1;
                        for (const Attr& a : cd.attrs) {
                            if (a.name == "attribute" && a.args.size() == 1) loc = const_int(*a.args[0], "attribute index");
                        }
                        if (loc < 0 || !is_num(cm.type)) {
                            fail(cd.loc, "control-point field '" + cd.name + "' needs [[attribute(n)]] and a scalar / vector type");
                        }
                        AirModule::PatchCpInput ci;
                        ci.location = static_cast<uint32_t>(loc);
                        ci.type_name = type_str(cm.type);
                        m_.patch_cp_inputs.push_back(ci);
                    }
                    PendingParam mq;
                    mq.air = air_t(mtid);
                    mq.meta.semantic = "air.patch_control_point_input";
                    mq.meta.type_name = type_str(mtid);
                    ps.param_idx.push_back(pp.size());
                    pp.push_back(mq);
                    continue;
                }
                if (!is_num(mtid)) fail(mb.loc, "stage_in member of type " + type_str(mtid) + " is not supported");
                PendingParam mq;
                bool unread = false;
                mq.air = air_t(mtid);
                mq.meta.type_name = type_str(mtid);
                for (const Attr& a : mb.attrs) {
                    if (a.name == "attribute" && stage == ShaderStage::Compute) {
                        // Kernel [[stage_in]] (a hull kernel fetching its vertices through the
                        // MTLStageInputOutputDescriptor): fetched by the thread position (fetch_stage_in).
                        if (a.args.size() != 1) fail(a.loc, "attribute() takes one index");
                        mq.meta.semantic = "air.stage_in";
                        mq.meta.location_idx = static_cast<uint32_t>(const_int(*a.args[0], "attribute index"));
                    } else if (a.name == "attribute" && stage == ShaderStage::Vertex) {
                        if (a.args.size() != 1) fail(a.loc, "attribute() takes one index");
                        mq.meta.semantic = "air.vertex_input";
                        mq.meta.location_idx = static_cast<uint32_t>(const_int(*a.args[0], "attribute index"));
                    } else if (a.name == "user" && stage == ShaderStage::Fragment) {
                        if (a.args.size() != 1 || a.args[0]->kind != Expr::Ident) fail(a.loc, "user() takes one name");
                        mq.meta.semantic = "air.fragment_input";
                        mq.meta.user_name = varying_link_name(a.args[0]->name);
                    } else if (a.name == "position" && stage == ShaderStage::Fragment) {
                        mq.meta.semantic = "air.position";
                    } else if (stage == ShaderStage::Fragment &&
                               (a.name == "front_facing" || a.name == "sample_id" || a.name == "primitive_id" ||
                                a.name == "render_target_array_index" || a.name == "viewport_array_index" ||
                                a.name == "barycentric_coord")) {
                        // The same built-ins as parameters of their own (`bool face [[front_facing]]` in the struct).
                        mq.meta.semantic = "air." + a.name;
                    } else if (a.name == "flat") {
                        mq.meta.interp_flat = true;
                    } else if (a.name == "center_no_perspective") {
                        mq.meta.interp_no_perspective = true;
                    } else if (a.name == "centroid_perspective") {
                        mq.meta.interp_centroid = true;
                    } else if (a.name == "centroid_no_perspective") {
                        mq.meta.interp_centroid = true;
                        mq.meta.interp_no_perspective = true;
                    } else if (a.name == "sample_perspective") {
                        mq.meta.interp_sample = true;
                    } else if (a.name == "sample_no_perspective") {
                        mq.meta.interp_sample = true;
                        mq.meta.interp_no_perspective = true;
                    } else if (a.name == "center_perspective" || a.name == "invariant") {
                    } else if (a.name == "point_size" && stage == ShaderStage::Fragment) {
                        unread = true;  // of the struct the vertex function returns
                    } else {
                        fail(a.loc, "stage_in attribute [[" + a.name + "]] is not supported here");
                    }
                }
                if (!unread && mq.meta.semantic.empty() && stage == ShaderStage::Fragment) {
                    // Unattributed fragment input: the varying of the vertex output member of the same name.
                    mq.meta.semantic = "air.fragment_input";
                    mq.meta.user_name = varying_link_name(mb.name);
                }
                if (!unread && mq.meta.semantic.empty()) fail(mb.loc, "stage_in member '" + mb.name + "' has no [[attribute]] / [[user]]");
                ps.param_idx.push_back(unread ? SIZE_MAX : pp.size());
                if (!unread) pp.push_back(mq);
            }
            psyms.push_back(std::move(ps));
            continue;
        } else {
            if (!is_num(t) || width(t) > 4) fail(p.loc, "[[" + role + "]] parameter of type " + type_str(t));
            q.air = air_t(t);
            static const std::pair<const char*, const char*> kSem[] = {
                {"position", "air.position"},           {"instance_id", "air.instance_id"},
                {"vertex_id", "air.vertex_id"},         {"base_instance", "air.base_instance"},
                {"base_vertex", "air.base_vertex"},     {"front_facing", "air.front_facing"},
                {"sample_id", "air.sample_id"},         {"primitive_id", "air.primitive_id"},
                {"barycentric_coord", "air.barycentric_coord"},
                {"render_target_array_index", "air.render_target_array_index"},
                {"viewport_array_index", "air.viewport_array_index"}};
            for (const auto& [a, s] : kSem) {
                if (role == a) q.meta.semantic = s;
            }
            if (role == "barycentric_coord") {
                q.meta.interp_no_perspective = std::any_of(p.attrs.begin(), p.attrs.end(), [](const Attr& a) { return a.name == "center_no_perspective"; });
            }
            if (role == "color") {
                if (fc_present && (slot < 0 || slot > 7)) fail(p.loc, "color index out of range");
                q.meta.semantic = "air.render_target";
                q.meta.location_idx = static_cast<uint32_t>(slot);
            }
            const bool cs_only = role.find("thread") != std::string::npos;
            if (cs_only) {
                // Kernel thread ids: uint / uint2 / uint3 (thread_index_in_threadgroup: uint).
                q.meta.semantic = "air." + role;
                const bool in_simd = role == "thread_index_in_simdgroup" || role == "threads_per_simdgroup";
                if (in_simd && width(t) != 1) fail(p.loc, "[[" + role + "]] must be a uint");
                if (!in_threadgroup() && !(in_simd && stage == ShaderStage::Fragment)) {
                    fail(p.loc, "[[" + role + "]] outside a kernel, mesh or object function");
                }
                if (!is_int_sk(sk(t))) fail(p.loc, "[[" + role + "]] must be an unsigned integer");
                if (role == "thread_index_in_threadgroup" && width(t) != 1) fail(p.loc, "[[" + role + "]] must be a uint");
            }
            const bool tes_only = role == "patch_id" || role == "position_in_patch";
            if (tes_only) {
                if (stage != ShaderStage::Vertex || m_.patch_type == 0) {
                    fail(p.loc, "[[" + role + "]] outside a post-tessellation vertex function");
                }
                q.meta.semantic = "air." + role;
                if (role == "patch_id" && (width(t) != 1 || !is_int_sk(sk(t)))) fail(p.loc, "[[patch_id]] must be a uint");
                if (role == "position_in_patch" &&
                    (sk(t) != SK::Float || width(t) != (m_.patch_type == 1 ? 3u : 2u))) {
                    fail(p.loc, std::string("[[position_in_patch]] must be a ") + (m_.patch_type == 1 ? "float3" : "float2"));
                }
            }
            const bool vs_only = role == "instance_id" || role == "vertex_id" || role == "base_instance" || role == "base_vertex";
            if (vs_only && stage != ShaderStage::Vertex) fail(p.loc, "[[" + role + "]] outside a vertex function");
            if (!vs_only && !cs_only && !tes_only && stage != ShaderStage::Fragment) {
                fail(p.loc, "[[" + role + "]] outside a fragment function");
            }
            if (vs_only && m_.patch_type != 0 && fc_present) {
                // A post-tessellation vertex function has no vertex / instance index (TessellationEvaluation has no
                // such built-ins; the instance reaches the control stage only). HLSLcc declares [[instance_id]] and
                // [[base_instance]] there without using them: such a parameter is left out (a variable holding 0).
                if (f.body && stmt_names(*f.body, p.name)) {
                    fail(p.loc, "[[" + role + "]] read in a post-tessellation vertex function is not supported");
                }
                fc_present = false;
            }
            ps.sym.k = Sym::Var;
            ps.sym.t = t;
            ps.spill = true;
            if (!fc_present) {
                ps.absent = true;
                psyms.push_back(std::move(ps));
                continue;
            }
        }
        // A resource parameter whose function constant is false stays bound (an unused slot): the code that would
        // use it is behind the same constant.
        ps.param_idx.push_back(pp.size());
        pp.push_back(q);
        psyms.push_back(std::move(ps));
    }

    // Entry function value, then its parameters (air_decode order).
    std::vector<uint32_t> pt;
    for (const auto& q : pp) pt.push_back(q.air);
    AirValue fv;
    fv.kind = AirValue::Global;
    fv.type_id = a_fn(air_t(ret_t_), pt);
    fv.name = f.name;
    fv.init_id = 0;  // a definition
    m_.entry_fn_val_idx = add_value(fv);
    m_.first_local_value = static_cast<uint32_t>(m_.values.size());
    std::vector<uint32_t> param_vals;
    for (size_t k = 0; k < pp.size(); ++k) {
        AirValue v;
        v.kind = AirValue::Param;
        v.type_id = pp[k].air;
        v.param_idx = static_cast<uint32_t>(k);
        param_vals.push_back(add_value(v));
        AirParamMeta meta = pp[k].meta;
        meta.arg_idx = static_cast<uint32_t>(k);
        m_.param_meta.push_back(meta);
    }

    // Body.
    cur_ = new_block();
    place(cur_);
    scopes_.emplace_back();
    if (!f.body) fail(f.loc, "entry function without a body");
    for (auto& ps : psyms) {
        Sym s = ps.sym;
        if (s.k == Sym::StageIn) {
            for (size_t i : ps.param_idx) {
                s.members.push_back(i != SIZE_MAX ? param_vals[i] : c_null(air_t(structs_[static_cast<size_t>(ty(s.t).sid)].members[s.members.size()].type)));
            }
            s.v = static_cast<uint32_t>(&ps - psyms.data());  // StageIn id
            if (m_.patch_type == 0 && stmt_may_write(*f.body, ps.name)) {  // a by-value parameter: a variable of its own
                uint32_t agg = c_null(air_t(s.t));
                for (size_t i = 0; i < s.members.size(); ++i) agg = i_insertval(agg, s.members[i], static_cast<uint32_t>(i), air_t(s.t));
                Sym var;
                var.k = Sym::Var;
                var.t = s.t;
                var.v = alloca_of(s.t);
                i_store(var.v, agg);
                s = std::move(var);
            }
        } else if (ps.absent) {
            s.v = alloca_of(s.t);
            prologue_store(s.v, make_vec_const(s.t, std::vector<uint32_t>(width(s.t), make_scalar_const(sk(s.t), CNum{}))));
        } else if (ps.spill) {
            s.v = alloca_of(s.t);
            prologue_store(s.v, param_vals[ps.param_idx[0]]);
        } else {
            s.v = param_vals[ps.param_idx[0]];
            if (s.k == Sym::Buffer && s.as == 2) s.root = {s.v, s.t, {}};
        }
        declare(ps.loc, ps.name, s);
    }
    if (!f.body) fail(f.loc, "entry function without a body");
    const Stmt* const outer_body = std::exchange(fn_body_, f.body.get());
    stmt(*f.body);
    fn_body_ = outer_body;
    if (!blocks_[cur_].term) {
        if (ty(ret_t_).k == MType::Void) {
            AirInst r;
            r.rec_code = 10;
            terminate(std::move(r));
        } else {
            blocks_[cur_].term = true;
            blocks_[cur_].falls_off = true;
            blocks_[cur_].falls_loc = f.body->loc;
        }
    }
    scopes_.pop_back();
    finish_blocks(f.loc);
}

bool parse_source(const std::string& source, const MslOptions& opts, Program& prog, std::string& err) {
    std::vector<std::pair<std::string, std::string>> defs = {
        {"__METAL_VERSION__", "230"}, {"__HAVE_FMA__", "1"}, {"__METAL_MACOS__", "1"}};
    defs.insert(defs.end(), opts.defines.begin(), opts.defines.end());
    std::string pre;
    if (!preprocess(source, defs, pre, err)) return false;
    std::vector<Token> toks;
    if (!tokenize(pre, toks, err)) return false;
    return parse_program(std::move(toks), prog, err);
}

// The parsed source, null with `err` when it does not parse. A library is compiled one entry point at a time, and then
// asked for the argument buffer of each: the last few sources stay parsed (parsing is over half of the work for the
// 70 KB sources SPIRV-Cross makes, with six entry points each). A Program is only read from then on.
struct Kept {
    std::string source;
    std::vector<std::pair<std::string, std::string>> defines;
    std::shared_ptr<const Program> prog;
    std::chrono::steady_clock::time_point used;
};
std::mutex g_kept_mtx;
Kept g_kept[8];  // guarded by g_kept_mtx; before a start every compile core has one of its own in work
constexpr std::chrono::seconds kKeptFor{20};  // then forget_old_checked_functions frees it

std::shared_ptr<const Program> front_end(const std::string& source, const MslOptions& opts, std::string& err) {
    {
        std::lock_guard lock(g_kept_mtx);
        for (Kept& k : g_kept) {
            if (k.prog && k.source == source && k.defines == opts.defines) {
                k.used = std::chrono::steady_clock::now();
                return k.prog;
            }
        }
    }
    auto prog = std::make_shared<Program>();
    bool parsed = false;
    on_deep_stack([&] { parsed = parse_source(source, opts, *prog, err); });
    if (!parsed) return nullptr;
    if (source.size() > 1024 * 1024) return prog;  // not worth the memory
    Kept fresh{source, opts.defines, prog, std::chrono::steady_clock::now()};
    std::lock_guard lock(g_kept_mtx);
    Kept& oldest = *std::min_element(std::begin(g_kept), std::end(g_kept), [](const Kept& x, const Kept& y) { return x.used < y.used; });
    std::swap(oldest, fresh);  // the one it replaces is freed after the lock
    return prog;
}

ShaderStage stage_of(const std::string& q) {
    if (q == "vertex") return ShaderStage::Vertex;
    if (q == "fragment") return ShaderStage::Fragment;
    if (q == "kernel") return ShaderStage::Compute;
    if (q == "mesh") return ShaderStage::Mesh;
    if (q == "object") return ShaderStage::Object;
    return ShaderStage::Unknown;
}

}  // namespace

void on_compile_stack(const std::function<void()>& f) { on_deep_stack(f); }

bool list_msl_entry_points(const std::string& source, const MslOptions& opts, std::vector<MslEntryPoint>& out,
                           std::string& err) {
    out.clear();
    const std::shared_ptr<const Program> prog = front_end(source, opts, err);
    if (!prog) return false;
    for (const auto& f : prog->functions) {
        if (!f.qualifier.empty() && f.body) out.push_back({f.name, stage_of(f.qualifier)});
    }
    return true;
}

bool compile_msl_to_air(const std::string& source, const std::string& entry, const MslOptions& opts,
                        air::AirModule& out, MetallibFunction& out_fn, std::string& err,
                        std::vector<FunctionConstantName>* constants_read) {
    const PlainFloatMode plain;  // on_deep_stack's thread takes it over
    err.clear();
    out = air::AirModule{};
    const std::shared_ptr<const Program> prog = front_end(source, opts, err);
    if (!prog) return false;
    const FunctionDecl* fn = nullptr;
    for (const auto& f : prog->functions) {
        if (f.qualifier.empty() || !f.body) continue;
        if (entry.empty() ? fn != nullptr : f.name != entry) {
            if (entry.empty()) {
                err = loc_str(f.loc) + ": more than one entry point: name the one to compile";
                return false;
            }
            continue;
        }
        fn = &f;
    }
    if (fn == nullptr) {
        err = "1:1: entry point '" + entry + "' not found";
        return false;
    }
    const ShaderStage stage = stage_of(fn->qualifier);
    bool compiled = false;
    on_deep_stack([&] {
        try {
            Compiler c(*prog, out, opts.constants);
            c.compile(*fn, stage);
            if (constants_read) *constants_read = c.function_constants_read();
            compiled = true;
        } catch (const CompileError& e) {
            err = loc_str(e.loc) + ": " + e.msg;
        }
    });
    if (!compiled) {
        out = air::AirModule{};
        return false;
    }
    out_fn = MetallibFunction{};
    out_fn.name = fn->name;
    out_fn.stage = stage;
    return true;
}

bool compile_msl_to_spirv(const std::string& source, const std::string& entry, const MslOptions& opts,
                          std::vector<uint32_t>& out_spirv, MetallibFunction& out_fn, std::string& err) {
    air::AirModule mod;
    if (!compile_msl_to_air(source, entry, opts, mod, out_fn, err)) return false;
    if (!lower_air_module_to_spirv(out_fn, mod, out_spirv, err)) {
        err = "AIR lowering: " + err;
        return false;
    }
    return true;
}

// Packed MSL function: kMslMagic, then u32-length-prefixed strings: entry, define count (u32) and name / value pairs,
// source.
namespace {

constexpr char kMslMagic[8] = {'M', 'L', 'R', 'M', 'S', 'L', '0', '1'};

void put_u32(std::vector<uint8_t>& b, uint32_t v) {
    for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>(v >> (8 * i)));
}
void put_str(std::vector<uint8_t>& b, const std::string& s) {
    put_u32(b, static_cast<uint32_t>(s.size()));
    b.insert(b.end(), s.begin(), s.end());
}
bool get_u32(const std::vector<uint8_t>& b, size_t& p, uint32_t& v) {
    if (b.size() - p < 4) return false;
    v = static_cast<uint32_t>(b[p]) | (static_cast<uint32_t>(b[p + 1]) << 8) | (static_cast<uint32_t>(b[p + 2]) << 16) |
        (static_cast<uint32_t>(b[p + 3]) << 24);
    p += 4;
    return true;
}
bool get_str(const std::vector<uint8_t>& b, size_t& p, std::string& s) {
    uint32_t n = 0;
    if (!get_u32(b, p, n) || b.size() - p < n) return false;
    s.assign(reinterpret_cast<const char*>(b.data() + p), n);
    p += n;
    return true;
}

}  // namespace

bool is_msl_function(const MetallibFunction& fn) {
    return fn.bitcode.size() >= sizeof(kMslMagic) && std::memcmp(fn.bitcode.data(), kMslMagic, sizeof(kMslMagic)) == 0;
}

void make_msl_function(const std::string& source, const MslOptions& opts, const MslEntryPoint& entry,
                       MetallibFunction& out) {
    out = MetallibFunction{};
    out.name = entry.name;
    out.stage = entry.stage;
    out.bitcode.assign(kMslMagic, kMslMagic + sizeof(kMslMagic));
    put_str(out.bitcode, entry.name);
    put_u32(out.bitcode, static_cast<uint32_t>(opts.defines.size()));
    for (const auto& d : opts.defines) {
        put_str(out.bitcode, d.first);
        put_str(out.bitcode, d.second);
    }
    put_str(out.bitcode, source);
    // 32-byte id for the logs and dumps: four FNV-1a 64 lanes over the packed bytes, each with its own seed. In one pass:
    // the processor works on the four at once.
    uint64_t h[4];
    for (uint64_t lane = 0; lane < 4; ++lane) h[lane] = 0xcbf29ce484222325ULL ^ (0x9e3779b97f4a7c15ULL * (lane + 1));
    for (uint8_t c : out.bitcode) {
        h[0] = (h[0] ^ c) * 0x100000001b3ULL;
        h[1] = (h[1] ^ c) * 0x100000001b3ULL;
        h[2] = (h[2] ^ c) * 0x100000001b3ULL;
        h[3] = (h[3] ^ c) * 0x100000001b3ULL;
    }
    for (int i = 0; i < 32; ++i) out.hash[static_cast<size_t>(i)] = static_cast<uint8_t>(h[i / 8] >> (8 * (i % 8)));
}

// --- Functions compiled for a library's check, until they are made ----------------------------------------------------
namespace {

struct Checked {
    ContentKey key;
    std::vector<FunctionConstantName> constants_read;
    size_t bytes = 0;
    std::chrono::steady_clock::time_point at;
    air::AirModule mod;
};
// One source of SPIRV-Cross with eleven vertex functions of 4 to 15 MiB each fits. They are gone a while after the last library
// (forget_old_checked_functions).
constexpr size_t kCheckedBytes = 64u << 20;
constexpr std::chrono::seconds kCheckedFor{20};
std::mutex g_checked_mtx;
std::deque<Checked> g_checked;  // guarded by g_checked_mtx, oldest first
size_t g_checked_bytes = 0;     // guarded by g_checked_mtx
std::atomic<uint64_t> g_checked_used{0};

size_t module_bytes(const air::AirModule& m) {
    size_t n = sizeof(m) + m.strtab.capacity() + m.types.capacity() * sizeof(air::AirType) +
               m.values.capacity() * sizeof(air::AirValue) + m.insts.capacity() * sizeof(AirInst) +
               m.md_nodes.capacity() * sizeof(air::AirMdNode);
    for (const auto& v : m.values) n += v.data_words.capacity() * 8 + v.elems.capacity() * 4;
    for (const auto& i : m.insts) n += i.phi_incoming.capacity() * 16 + i.switch_cases.capacity() * 16;
    return n;
}

// The kept module of the function, when none of the constants it depends on has got a value since.
bool take_checked(const ContentKey& key, const std::vector<FunctionConstantValue>& constants, air::AirModule& out) {
    std::lock_guard lock(g_checked_mtx);
    for (auto it = g_checked.begin(); it != g_checked.end(); ++it) {
        if (it->key != key) continue;
        for (const FunctionConstantName& c : it->constants_read) {
            if (find_function_constant(constants, c.index, c.name)) return false;
        }
        out = std::move(it->mod);
        g_checked_bytes -= it->bytes;
        g_checked.erase(it);
        g_checked_used.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    return false;
}

}  // namespace

void keep_checked_function(const MetallibFunction& fn, air::AirModule&& mod, std::vector<FunctionConstantName> constants_read) {
    Checked c;
    c.key = content_key(fn.bitcode.data(), fn.bitcode.size());
    c.constants_read = std::move(constants_read);
    c.bytes = module_bytes(mod);
    c.at = std::chrono::steady_clock::now();
    c.mod = std::move(mod);
    if (c.bytes > kCheckedBytes) return;
    std::deque<Checked> gone;  // freed after the lock
    std::lock_guard lock(g_checked_mtx);
    g_checked_bytes += c.bytes;
    g_checked.push_back(std::move(c));
    while (g_checked_bytes > kCheckedBytes || g_checked.back().at - g_checked.front().at > kCheckedFor) {
        g_checked_bytes -= g_checked.front().bytes;
        gone.push_back(std::move(g_checked.front()));
        g_checked.pop_front();
    }
}

void forget_old_checked_functions() {
    std::deque<Checked> gone;  // freed after the lock
    const auto now = std::chrono::steady_clock::now();
    Kept source;  // one parsed source a time
    {
        std::lock_guard lock(g_kept_mtx);
        for (Kept& k : g_kept) {
            if (!k.prog || now - k.used <= kKeptFor) continue;
            source = std::exchange(k, Kept{});
            break;
        }
    }
    std::lock_guard lock(g_checked_mtx);
    while (!g_checked.empty() && gone.size() < 2 && now - g_checked.front().at > kCheckedFor) {
        g_checked_bytes -= g_checked.front().bytes;
        gone.push_back(std::move(g_checked.front()));
        g_checked.pop_front();
    }
}

uint64_t checked_functions_used() { return g_checked_used.load(std::memory_order_relaxed); }

bool unpack_msl_function(const MetallibFunction& fn, std::string& source, std::string& entry, MslOptions& opts) {
    if (!is_msl_function(fn)) return false;
    size_t p = sizeof(kMslMagic);
    uint32_t n = 0;
    if (!get_str(fn.bitcode, p, entry) || !get_u32(fn.bitcode, p, n)) return false;
    opts.defines.clear();
    for (uint32_t i = 0; i < n; ++i) {
        std::pair<std::string, std::string> d;
        if (!get_str(fn.bitcode, p, d.first) || !get_str(fn.bitcode, p, d.second)) return false;
        opts.defines.push_back(std::move(d));
    }
    return get_str(fn.bitcode, p, source) && p == fn.bitcode.size();
}

bool msl_argument_buffer_layout(const MetallibFunction& fn, uint32_t buffer_index, air::AirParamMeta& out, std::string& err) {
    std::string source, entry;
    MslOptions opts;
    MetallibFunction inner;
    std::vector<FunctionConstantValue> constants;
    const bool specialized = split_specialized_function(fn, &constants, &inner);
    if (!unpack_msl_function(specialized ? inner : fn, source, entry, opts)) {
        err = "packed MSL function is damaged";
        return false;
    }
    opts.constants = std::move(constants);
    const std::shared_ptr<const Program> prog = front_end(source, opts, err);
    if (!prog) return false;
    try {
        for (const auto& f : prog->functions) {
            if (f.qualifier.empty() || !f.body || f.name != entry) continue;
            air::AirModule mod;
            Compiler c(*prog, mod, opts.constants);
            if (c.argument_buffer(f, buffer_index, out)) return true;
        }
    } catch (const CompileError& e) {
        err = loc_str(e.loc) + ": " + e.msg;
        return false;
    }
    err = "no argument buffer at this buffer index";
    return false;
}

bool compile_msl_function_to_spirv(const MetallibFunction& fn, std::vector<uint32_t>& out_spirv, std::string& err) {
    std::string source, entry;
    MslOptions opts;
    MetallibFunction inner;
    std::vector<FunctionConstantValue> constants;
    const bool specialized = split_specialized_function(fn, &constants, &inner);
    const MetallibFunction& packed = specialized ? inner : fn;
    air::AirModule mod;
    MetallibFunction compiled;
    if (take_checked(content_key(packed.bitcode.data(), packed.bitcode.size()), constants, mod)) {
        compiled.name = fn.name;
        compiled.stage = fn.stage;
    } else {
        if (!unpack_msl_function(packed, source, entry, opts)) {
            err = "packed MSL function is damaged";
            return false;
        }
        opts.constants = std::move(constants);
        if (!compile_msl_to_air(source, entry, opts, mod, compiled, err)) return false;
    }
    compiled.hash = fn.hash;
    // MLR_MESH_BEGIN
    // The lowering looks for the runtime's own constant (kMeshThreadsConstant) among the function's values.
    if (specialized && (fn.stage == ShaderStage::Mesh || fn.stage == ShaderStage::Object)) compiled.bitcode = fn.bitcode;
    // MLR_MESH_END
    if (!lower_air_module_to_spirv(compiled, mod, out_spirv, err)) {
        err = "AIR lowering: " + err;
        return false;
    }
    return true;
}

#include "msl_reflection.inl"

}  // namespace machlator::gfx::metal::msl
