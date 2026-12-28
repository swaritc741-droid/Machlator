// Decoded AIR of one Metal function (LLVM 15+ bitcode inside a metallib) and the passes that work on the module
// before the lowering to SPIR-V (air_lower.hpp):
//   air_decode.cpp       bitcode -> AirModule (types, values, metadata, the entry function's instructions);
//   air_layout.cpp       memory layout of AIR types (LLVM DataLayout of the AIR target);
//   air_const_hoist.cpp  uniform constant-load chains moved to the top of the entry block;
//   air_rt_link.cpp      ray tracing: linked functions merged and inlined into a ray generation kernel.
// Split out of air_to_spirv.cpp in 0.1.231 (docs/runtime-audit.md, phase 5, S16).

#pragma once

#include <bit>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "metal_shaders.hpp"
#include "small_vec.hpp"

namespace machlator::gfx::metal::air {

// LLVM IR Type model decoded from TYPE_BLOCK_ID (17)
struct AirType {
    enum Kind {
        Void,
        Bool,
        Int,
        Half,
        Float,
        Double,
        Pointer,
        Array,
        Vector,
        Struct,
        Function,
        Metadata,
        Opaque,
    };
    Kind kind = Void;
    uint32_t bits = 0;
    uint32_t count = 0;
    uint32_t pointee = 0;
    uint32_t addrspace = 0;
    bool is_opaque_ptr = false;
    bool packed = false;
    std::string name;
    std::vector<uint32_t> elems;  // struct fields, or function [ret, params...]
};

// A float constant is held as a double (AirValue::f_val). Its bits must come back as they were: Apple's shader converter keeps
// whole numbers in floats, and the processor's own conversions change some. A tiny one (1 is 1.4e-45) becomes 0 on a thread that
// flushes them (core/plain_float_mode.hpp), a signalling NaN another NaN on every thread. So both ways are gone by hand.
inline double widen_float(uint32_t bits) {
    const uint64_t sign = uint64_t{bits >> 31} << 63;
    int e = static_cast<int>(bits >> 23 & 255);
    uint32_t m = bits & 0x7FFFFF;
    if (e == 255) return std::bit_cast<double>(sign | uint64_t{0x7FF} << 52 | uint64_t{m} << 29);
    if (e == 0) {
        if (m == 0) return std::bit_cast<double>(sign);
        const int up = std::countl_zero(m) - 8;  // 2^-126 * 0.m: a double has room for the exponent
        m = m << up & 0x7FFFFF;
        e = 1 - up;
    }
    return std::bit_cast<double>(sign | static_cast<uint64_t>(e - 127 + 1023) << 52 | uint64_t{m} << 29);
}
inline uint32_t narrow_double(double d) {
    const uint64_t b = std::bit_cast<uint64_t>(d), m = b & ((uint64_t{1} << 52) - 1);
    const uint32_t sign = static_cast<uint32_t>(b >> 63) << 31;
    const int e = static_cast<int>(b >> 52 & 0x7FF) - 1023;
    if (e == 1024 && m) return sign | 0x7F800000u | (m >> 29 ? static_cast<uint32_t>(m >> 29) : 0x400000u);
    if (e < -150) return sign;
    if (e >= -126) return std::bit_cast<uint32_t>(static_cast<float>(d));
    const uint64_t whole = m | uint64_t{1} << 52, half = uint64_t{1} << (-98 - e);  // half of 2^-149
    const uint64_t rest = whole & (2 * half - 1), n = whole >> (-97 - e);
    return sign | static_cast<uint32_t>(n + (rest > half || (rest == half && (n & 1)) ? 1 : 0));
}

struct AirValue {
    enum Kind { Const, Global, Param, Inst };
    Kind kind = Const;
    uint32_t type_id = 0;
    bool is_null = false;
    bool is_undef = false;
    int64_t i_val = 0;
    uint64_t u_val = 0;
    double f_val = 0.0;
    std::vector<uint64_t> data_words;
    std::vector<uint32_t> elems;
    std::string name;
    uint64_t strtab_off = 0;
    uint64_t strtab_len = 0;
    uint32_t addrspace = 0;
    uint32_t init_id = 0;   // 1-based into value list for globals
    uint32_t param_idx = 0;
    uint32_t spv_id = 0;
    uint32_t spv_type = 0;  // actual SPIR-V type (e.g. u64 for PhysicalStorageBuffer ptrs)
    uint32_t guarded_spv_id = 0;  // guard_addr()-validated BDA base pointer SSA id (0 = not pre-guarded)
    uint32_t guarded_off = 0;     // accumulated non-negative byte offset from guarded root (<= kMaxGuardedOffset)
    uint32_t guarded_root = 0;    // the guard_addr() result guarded_spv_id derives from (guarded_spv_id = root + guarded_off)
    // Dynamic part of a guarded pointer: u32 word index (already masked by guard_mask), 0 = none. Then
    // guarded_spv_id = guarded_root + 4 * guarded_dyn + guarded_off.
    uint32_t guarded_dyn = 0;
    // guarded_dyn may hold a negative (two's complement) word index: some GEP index was not provably non-negative.
    // Then guarded_dyn_base = guarded_root + sext64(4 * guarded_dyn) (u64 id) and loads use it as their base
    // (Turnip zero-extends the 32-bit offset of a root-relative access).
    bool guarded_dyn_signed = false;
    // Selective loop UBOs (PR #118): guarded_dyn is a multiple of 4 words (16-byte strides only) and, in bytes, at most
    // this for any index inside its array (each array index < its count, no index on the pointer itself).
    // UINT32_MAX = not known: such a load is never read from a uniform block, whose window ends at 64 KiB.
    uint32_t guarded_dyn_vec4_reach = UINT32_MAX;
    uint32_t guarded_dyn_base = 0;
    uint32_t guarded_dyn_zeros = 0;  // how many low bits of guarded_dyn are surely zero (kTranslatorAbRowLoads)
    // u32 mask of the root's dynamic word offsets: ~0 when the root is a real address, kDynNullWordMask when it was
    // redirected into the null buffer (keeps root + offset inside its zero region). 0 = unknown (no dynamic path).
    uint32_t guard_mask = 0;
    // != 0: a bool; where it is false the pointer is out of its buffer's range, points at the buffer's word 0 instead, and what is
    // read through it counts as 0 (air_field_checks.hpp, FieldCheck::reads). Only loads use such a pointer.
    uint32_t zero_unless = 0;
    bool is_physical_ptr = false;
    uint32_t local_alloca_elem_air_type = UINT32_MAX;  // an alloca's element type; UINT32_MAX for other values
    uint32_t ce_rec_code = 0;            // Non-zero for CONSTANTS_BLOCK_ID ConstantExprs (CE_BINOP/CE_CAST/CE_GEP)
    uint32_t ce_opcode = 0;              // CE_BINOP / CE_CAST sub-opcode
    uint32_t ce_src_elem_ty = UINT32_MAX;  // CE_GEP source element type or CE_CAST source type
};

struct AirInst {
    uint32_t bb_idx = 0;
    uint32_t val_idx = 0;  // ~0u if void
    uint32_t rec_code = 0;
    uint32_t op_kind = 0;  // binop/cast/cmp sub-opcode
    uint32_t explicit_type = 0;
    uint32_t callee_val_idx = ~0u;
    uint32_t align = 0;  // LOAD / STORE: alignment in bytes the record states (0 = none given: the type's ABI alignment)
    // GEP: clamp its runtime array indices to [0, count - 1] although its base is a buffer pointer. Set on the GEPs
    // promote_const_buffer_allocas moves from a local copy onto the constant buffer: a local array's index was clamped
    // (clamped_index; DXIL->AIR reads element -1 ahead of a select), and an unclamped one would read before the buffer.
    bool clamp_array_indices = false;
    // BINOP: LLVM's optional flags operand, low byte (add / sub / mul / shl: 1 = nuw, 2 = nsw; div / shr: 1 = exact;
    // float ops: fast-math bits). 0 when the record has none. lower_binop's (x * C) / C fold needs nsw / nuw here.
    uint8_t binop_flags = 0;
    // CMP2, unsigned < or >= on i32, a loop's test (bound_loop_exits): the most the right side can be, the test is made against
    // it too (0: none), and whether the driver's compiler must not see that it could write the test as "equal" again.
    uint32_t exit_bound = 0;
    bool exit_opaque = false;
    SmallVec<uint32_t, 4> args;
    SmallVec<uint32_t, 2> indices;  // extractval/insertval
    std::vector<std::pair<int64_t, uint32_t>> phi_incoming;  // (signed val/rel, bb)
    std::vector<std::pair<uint64_t, uint32_t>> switch_cases;
    // Not every argument is a value: a branch and a switch name blocks by number, and a block may have the number of the
    // value a pass is looking for.
    bool names_block(size_t arg) const {
        return (rec_code == 11 /* BR */ && arg < 2) || (rec_code == 12 /* SWITCH */ && arg == 1);
    }
};

struct AirParamMeta {
    uint32_t arg_idx = 0;
    std::string semantic;     // "air.position", "air.vertex_id", "air.buffer", "air.indirect_buffer", etc.
    // [[sample_id]]: a kind the metallib decoder does not know, a semantic from the source compiler.
    bool is_sample_id() const { return unknown == "air.sample_id" || semantic == "air.sample_id"; }
    std::string unknown;      // first "air.*" attribute when it is not a semantic we materialize (logged)
    uint32_t location_idx = UINT32_MAX;
    uint32_t location_count = 1;  // array<texture2d<...>, N>: N slots from location_idx on
    bool unused = false;
    std::string arg_name;     // air.arg_name (e.g. vertex attribute name for -[MTLFunction vertexAttributes])
    std::string type_name;    // air.arg_type_name ("float4", "uint2", "int", ...): signedness of vertex inputs
    // [[stage_in]] fragment inputs: the [[user(name)]] they link by and their interpolation qualifiers.
    std::string user_name;
    bool interp_flat = false;
    bool interp_no_perspective = false;
    bool interp_centroid = false;
    bool interp_sample = false;
    // [[buffer(n)]] argument buffer (air.indirect_buffer): its members as air.struct_type_info lists them, for
    // MTLArgumentEncoder (metal_runtime_arg_encoder.inl). size / align: air.arg_type_size / air.arg_type_align_size.
    struct ArgBufMember {
        uint32_t offset = 0;    // byte offset in the argument buffer
        uint32_t size = 0;      // bytes of one element
        uint32_t id = UINT32_MAX;  // [[id(n)]] (air.location_index of its air.indirect_argument); UINT32_MAX = plain data
        uint32_t count = 1;     // array length: element i has id + i, at offset + i * size
        std::string kind;       // "air.buffer", "air.texture", "air.sampler", ... ("" = plain data)
        std::string name;
    };
    std::vector<ArgBufMember> arg_members;
    uint32_t arg_size = 0;
    uint32_t arg_align = 0;
    // For pipeline reflection (MTLArgument): its access ("air.read", "air.read_write", "air.write"; "" = none given)
    // and the members of the struct a buffer points to (air.struct_type_info, nested structs included).
    struct StructMember {
        uint32_t offset = 0;
        uint32_t size = 0;            // bytes of one element
        uint32_t count = 0;           // array length; 0 = not an array
        std::string type;             // "float4", "float4x4", a struct's name, "texture2d<float, sample>", ...
        std::string name;
        std::string kind;             // argument buffer resource: "air.buffer", "air.texture", ... ("" = data)
        uint32_t id = UINT32_MAX;     // its [[id(n)]]
        std::vector<StructMember> members;  // a struct's own members
    };
    std::string access;
    std::vector<StructMember> struct_members;
};

// Every parameter of `fn` as its metadata describes it (pipeline reflection); false when the bitcode cannot be
// decoded (`err`).
bool air_function_params(const MetallibFunction& fn, std::vector<AirParamMeta>& out, std::string& err);

// The layout of the argument buffer a function reads at [[buffer(index)]]: false when the function has no argument
// buffer there (a plain buffer, or nothing) or its bitcode cannot be decoded (`err`).
bool air_argument_buffer_layout(const MetallibFunction& fn, uint32_t buffer_index, AirParamMeta& out, std::string& err);

// One vertex attribute ([[attribute(n)]]) declared in a vertex function's AIR metadata, for -[MTLFunction vertexAttributes].
struct AirVertexAttrInfo {
    uint32_t location = 0;
    std::string name;       // air.arg_name (e.g. "mkLocalPositionVec4"); empty when AIR omits it
    std::string type_name;  // air.arg_type_name (e.g. "float4", "uint", "uchar4")
};
bool air_vertex_attributes(const MetallibFunction& fn, std::vector<AirVertexAttrInfo>& out);

struct AirOutputMeta {
    uint32_t field_idx = 0;
    std::string semantic;     // "air.position", "air.render_target"
    uint32_t render_target = 0;
    uint32_t rt_index = 0;    // [[color(n), index(i)]]: 1 = second source of dual-source blending
    std::string arg_name;
    std::string type_name;        // air.arg_type_name ("float4", "uint", "int2", ...)
    std::string depth_qualifier;  // air.depth: "air.depth_any" / "air.depth_greater" / "air.depth_less"
    std::string user_name;        // air.vertex_output: the [[user(name)]] the fragment stage links by
    uint32_t clip_array_size = 0; // air.clip_distance: air.clip_distance_array_size
    bool invariant = false;       // [[position, invariant]] (air.invariant)
    std::string unknown;          // first air.* attribute of the output the translator does not handle (logged)
};

struct AirMdNode {
    bool is_str = false;
    bool is_val = false;
    std::string str;
    uint32_t val_type = 0;
    uint32_t val_idx = 0;
    std::vector<uint32_t> elems;  // 1-based indices into md_nodes
};

struct AirModule {
    // Alignment and size of the types asked about so far (air_layout.cpp), by type, 0 = not worked out. Only of a module that
    // one translation has to itself, once it is read: keep_layouts. No pass changes a type that is there; new ones are added.
    struct Layouts {
        bool on = false;
        std::vector<uint32_t> align, size;
    };
    mutable Layouts layouts;
    void keep_layouts() const {
        layouts.on = true;
        layouts.align.clear();
        layouts.size.clear();
    }
    uint32_t version = 2;
    std::string strtab;
    std::vector<AirType> types;
    std::vector<AirValue> values;
    std::vector<AirMdNode> md_nodes;
    std::unordered_map<std::string, std::vector<uint32_t>> named_md;

    uint32_t entry_fn_val_idx = ~0u;
    uint32_t first_local_value = 0;  // values below it are module-level; the entry function's parameters start here
    ShaderStage stage = ShaderStage::Unknown;
    std::vector<AirParamMeta> param_meta;
    std::vector<AirOutputMeta> output_meta;
    // [[early_fragment_tests]] on the fragment function (a string after the inputs node of !air.fragment).
    bool early_fragment_tests = false;
    // Post-tessellation vertex function: !{!"air.patch", !"triangle"|"quad", !"air.patch_control_point", i32 N}
    // after the inputs node of !air.vertex (patch_type 1 = triangle, 2 = quad; 0 = a plain vertex function), and
    // the fields of its patch_control_point_input in list order -- the order of the struct MTL_CONTROL_POINT_FN
    // returns (Lies of P: 211 functions in LiesofP_Chunk0 SM5.3).
    uint32_t patch_type = 0;
    uint32_t patch_cps = 0;
    struct PatchCpInput {
        uint32_t location = 0;
        std::string type_name;
    };
    std::vector<PatchCpInput> patch_cp_inputs;

    uint32_t num_bbs = 0;
    std::vector<AirInst> insts;
    std::vector<AirInst> spare_insts;  // empty memory for a pass that puts the instructions in another order
    // insts[0 .. entry_uniform_prefix) are the uniform constant-load chain members hoist_uniform_constant_loads put at
    // the top of the entry block (pure, read-only, the same value in every invocation).
    uint32_t entry_uniform_prefix = 0;
    // Forward references (an operand defined later in bitcode order; legal when its block dominates the use
    // but is laid out after it): the record carries the operand's type, kept here until the value exists.
    std::unordered_map<uint32_t, uint32_t> fwd_ref_types;
    bool has_fwd_ref = false;  // a non-phi operand references a later value: emit in dominator order

    // Function constants. !air.function_constants lists them as {global, !"type", !"name", i32 index, i1}; the global
    // (`<name>.MTL_FC_INIT_<index>_<type>`, addrspace(2), externally_initialized, undef) is what the code loads and
    // what air.is_function_constant_defined(ptr) asks about. fc_values: the values of a specialised function
    // (make_specialized_function, metal_shaders.hpp); fc_defined: the globals that got one.
    std::vector<FunctionConstantValue> fc_values;
    std::unordered_set<uint32_t> fc_globals;
    std::unordered_set<uint32_t> fc_defined;
    // Globals whose initializer is replaced, as bit patterns of their scalar / vector components: the function
    // constants (their value, or 0 when undefined) and the globals the module's static initializer (a function in
    // section "air.static_init", run by Metal when the function is created) stores to, evaluated here.
    std::unordered_map<uint32_t, std::vector<uint64_t>> global_init_words;
    // Element-level stores into an aggregate global emitted by `air.static_init` (e.g. Metal's static matrix/array
    // constructors: `store <3 x float> <...>, getelementptr inbounds (%struct, %struct* @g, i64 0, i32 0, i64 i)`).
    // `indices` is the GEP index path after the leading 0 pointer dereference; `words` holds the stored scalar or
    // vector component bit patterns of the target leaf type.
    struct GlobalInitPatch {
        std::vector<uint32_t> indices;
        std::vector<uint64_t> words;
    };
    std::unordered_map<uint32_t, std::vector<GlobalInitPatch>> global_init_patches;
    // A global whose static initializer is a whole-global copy of another (`store @table, @table2`: an aggregate
    // table copied into another global): its initializer is the source global's. No Man's Sky's stageMain does this.
    std::unordered_map<uint32_t, uint32_t> global_init_alias;
};

// Decodes the function's bitcode (fn.air_bitcode) into `mod`; false with the reason in out_error.
// body_fn: the function value (a definition of this module) whose body is read instead of the entry function's;
// the module-level types and values get the same ids either way.
bool decode_air_module(const MetallibFunction& fn, AirModule& mod, std::string& out_error, uint32_t body_fn = ~0u);

// The same without the function's code: types, module-level values, metadata, parameters and outputs. Most of a module is
// its code, and what a game asks about a function (its arguments, attributes, group size) is not in it.
bool decode_air_declarations(const MetallibFunction& fn, AirModule& mod, std::string& out_error);

// Alignment, alloc size (the stride of a GEP index) and struct field offset of an AIR type, in bytes.
uint64_t air_type_align(const AirModule& mod, uint32_t tid, int depth = 0);
uint64_t air_type_byte_size(const AirModule& mod, uint32_t tid, int depth = 0);
uint64_t air_struct_field_offset(const AirModule& mod, uint32_t tid, uint32_t field_idx);

// Promotes read-only local allocas that are field-for-field copies of a `constant` (addrspace 2) buffer parameter
// to direct accesses on that parameter, eliminating giant private register arrays and inner-loop stp/ldp spills.
void promote_const_buffer_allocas(AirModule& mod, const std::string& fn_name);

// Gives a type-punned scratch alloca the type its accesses use.
void retype_scratch_allocas(AirModule& mod);

// A constant array LLVM keeps in pieces, `<{ [155 x i8], [101 x i8] }>` with a tail of zeros, becomes the one array the
// code indexes.
void join_split_arrays(AirModule& mod);

// Moves the entry block's uniform constant-load chains to its top (sets mod.entry_uniform_prefix). `kernel`: a compute
// function, whose checked reads get the larger budget.
void hoist_uniform_constant_loads(AirModule& mod, const std::string& fn_name, bool kernel);

// Replaces every call of a function defined in the module itself by a copy of its body (Apple's compiler leaves large
// static functions as calls: 113 of the 499 functions of Baldur's Gate 3's Core.metallib). `k` is fn's decoded module.
bool inline_module_functions(AirModule& k, const MetallibFunction& fn, std::string& err);

// A parameter array<texture2d<...>, N> (or of samplers; AIR: a byval pointer to [N x ptr]) becomes N parameters, one
// per slot, stored in a local array at the start of the function.
void split_resource_array_params(AirModule& m);

// air.sample_depth_2d / air.gather_depth_2d / air.read_depth_2d (and _array) become the calls of the colour texture functions: the same
// arguments but the i32 before the coordinate, the depth in the red channel.
// air.simd_broadcast.* is air.simd_shuffle.* (every thread names the same lane).
// The texel reads of Metal 4's compiler (air.get_read_sampler and an offset among their arguments) become those from before it.
void canonical_calls(AirModule& m);

// Ray generation kernels: merges the linked functions into the kernel's module and inlines them; air.intersect
// becomes mlr.rq.* ray query calls. linked_uses (optional) counts the uses of each linked function.
bool rt_link(AirModule& k, const std::vector<const MetallibFunction*>& linked, std::string& err,
             std::vector<uint32_t>* linked_uses);

// Vertex functions of Metal Shader Converter that read their attributes through a linked stage-in function (a call of
// the declaration "<name>.MTL_VISIBLE_FN_REF"): merges the pipeline's linked functions into the module and puts a copy
// of the body of the one named <name> in place of every such call. A module without such calls is left as it is.
bool stage_in_link(AirModule& k, const std::vector<const MetallibFunction*>& linked, std::string& err,
                   std::vector<uint32_t>* linked_uses);

}  // namespace machlator::gfx::metal::air

namespace machlator::gfx::metal {

// Lowers a module that was built, not decoded (the MSL source compiler, msl_to_air.hpp) to SPIR-V: the same passes as
// lower_air_bitcode_to_spirv (metal_shaders.hpp) after the decode step. fn gives the function's name and stage
// (its bitcode is not read).
bool lower_air_module_to_spirv(const MetallibFunction& fn, const air::AirModule& mod, std::vector<uint32_t>& out_spirv,
                               std::string& out_error);

}  // namespace machlator::gfx::metal
