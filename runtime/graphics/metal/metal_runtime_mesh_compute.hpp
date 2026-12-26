#pragma once

// Mesh pipelines on a graphics driver without VK_EXT_mesh_shader: the object and the mesh function as compute shaders, and a
// draw with indices behind them (SPIR-V in, SPIR-V out; no Vulkan here, tests/test_shaders/mesh_exec_test.py draws every case
// both ways).
//
//   object function  each threadgroup says how many mesh threadgroups it starts, and leaves its payload in the arena
//   STEP 1           which mesh threadgroups there are, in Metal's order (shaders/mesh_steps.comp)
//   mesh function    takes memory for its vertices and primitives when it announces them, writes them there
//   STEP 2, 3        the indices of all primitives in Metal's order, the arguments of the draw
//   draw             a vertex function made here hands the vertices on to the rasterizer
//
// What the functions of the game do stays as the translator wrote it for the extension (air_lower_mesh.cpp), and with it the
// shader cache. Around it:
//   - Both become a function that a new main calls. Main works out what the extension's stages are told by the driver: a mesh
//     threadgroup's number in the grid its object threadgroup started, and where that one's payload is.
//   - The payload is threadgroup memory of the object function. Its threads copy it to the arena at the end, up to the last
//     word written: Metal Shader Converter's payload has 16 KB, for as many patches as a threadgroup may have. Where the
//     driver's threadgroup memory has no room for it beside the function's own (object_within; 23 KB in the ground of Assassin's
//     Creed Shadows, of 32), it is in the arena from the start: each object threadgroup of the draw has its place there, of the
//     full size, behind the draw's MeshObjects.
//   - OpEmitMeshTasksEXT leaves the grid behind, OpSetMeshOutputsEXT becomes the taking of memory, and the store into an output
//     a store into that memory, left out for an index that was not announced.
//
// Nothing is written outside the arena, whatever a function says: a threadgroup without memory has no vertices and no
// primitives. The arena's size is the runtime's business (metal_runtime_mesh_fallback.inl).
//
// Vertices: position, then the varyings the fragment function reads (no others are kept), 16 bytes each, so that the vertex
// function is fed by the hardware's vertex fetch. Where a primitive has values of its own (or a layer, a viewport, a number),
// Vulkan 1.0 has no place for them but the vertices: each primitive gets vertices of its own then, and the vertex function reads
// both by address (MeshLayout::pulls).

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "metal_runtime_mesh_passes.hpp"
#include "metal_runtime_mesh_stages.hpp"

namespace machlator::gfx::metal {

// Where all three kinds of shaders find the head of their draw: the fragment function's argument table for the compute shaders
// (they have no use for it), the vertex function's for the draw.
inline constexpr uint32_t kMeshHeadMember = 1, kMeshHeadPush = 8;  // number of the push constant, its bytes
inline constexpr uint32_t kMeshVertexHeadMember = 0;

// `Head` in shaders/mesh_steps.comp. Places in the arena (..._at) are in units of 16 bytes.
struct MeshDrawHead {
    uint64_t arena = 0;
    uint32_t corners = 0;
    uint32_t flags = 0;
    uint32_t grid[3] = {};
    uint32_t groups = 0;
    uint32_t objects_at = 0;
    uint32_t entries_at = 0;
    uint32_t meshes = 0;
    uint32_t records_at = 0;
    uint32_t first_args[3] = {};
    uint32_t prim_bytes = 0;
    uint32_t mesh_args[3] = {};
    uint32_t payload_units = 0;  // of each object threadgroup, behind the MeshObjects; 0: it takes memory for it at its end
    uint32_t index_args[3] = {};
    uint32_t pad1 = 0;
    uint32_t draw[5] = {};
    uint32_t pad2 = 0;
    uint64_t app_args = 0;
};
static_assert(sizeof(MeshDrawHead) == 128 && offsetof(MeshDrawHead, draw) == 96 && offsetof(MeshDrawHead, app_args) == 120);
inline constexpr uint32_t kMeshHeadPerPrimitive = 1, kMeshHeadCull = 2, kMeshHeadObject = 4;

// `Arena`: the first bytes are vertex 0, outside of every picture.
struct MeshArenaHead {
    float nowhere[4] = {8.0f, 8.0f, 8.0f, 1.0f};
    uint32_t used = 0, end = 0;     // units; end: of everything but indices
    uint32_t missed = 0, last = 0;  // what was asked for in vain; the end for indices

    void holds(uint32_t units) {
        last = units;
        end = units - units / 4;
    }
};
static_assert(sizeof(MeshArenaHead) == 32 && offsetof(MeshArenaHead, last) == 28);
inline constexpr uint32_t kMeshObjectUnits = 2, kMeshRecordUnits = 1;
inline constexpr uint32_t kMeshMostGroups = 1u << 22;
// A payload is read up to its full size whatever was written: this much of the arena behind its end is never given away.
inline constexpr uint32_t kMeshArenaSpare = 32768;

enum class MeshStep : uint32_t { kArguments = 0, kObjects = 1, kMeshes = 2, kIndices = 3 };

// Which outputs of a mesh function are kept, and where.
struct MeshLayout {
    struct Out {
        uint32_t location = 0;
        bool integer = false;
    };
    std::vector<Out> vertex, primitive;  // varyings, in the order of their places
    uint32_t clip = 0;                   // gl_ClipDistance (not the emulated ones, which are a varying)
    bool point_size = false;
    bool layer = false, viewport = false, primitive_id = false, cull = false;
    uint32_t primitive_id_location = 0;  // where the fragment function gets [[primitive_id]] from
    uint32_t corners = 3, max_vertices = 0, max_primitives = 0;
    bool by_address = false;  // asked for: a vertex has more units than the device fetches attributes

    bool pulls() const { return by_address || !primitive.empty() || layer || viewport || primitive_id; }
    // Units of 16 bytes.
    uint32_t vertex_units() const { return 1 + static_cast<uint32_t>(vertex.size()) + (clip + 3) / 4 + (point_size ? 1 : 0); }
    uint32_t prim_units() const { return 2 + static_cast<uint32_t>(primitive.size()); }  // pulls(): kPrim...
    uint32_t prim_bytes() const { return pulls() ? prim_units() * 16 : cull ? 8 : 4; }
    uint32_t head_flags() const { return (pulls() ? kMeshHeadPerPrimitive : 0) | (cull ? kMeshHeadCull : 0); }
};
// Words of a primitive: its three corners in a byte each, culled or not, and with pulls() the rest.
inline constexpr uint32_t kPrimCorners = 0, kPrimCulled = 1, kPrimLayer = 2, kPrimViewport = 3, kPrimId = 4, kPrimVertexFirst = 5;

struct MeshAsCompute {
    const char* why_not = nullptr;    // the module is as it was
    uint32_t threadgroup_words = 0;   // threadgroup memory it has beyond the function's own [[threadgroup(n)]]
    uint32_t payload_units = 0;       // MeshDrawHead::payload_units
};

namespace mesh_compute_detail {

enum : uint32_t {
    kOpName = 5, kOpMemberName = 6, kOpExtension = 10, kOpEntryPoint = 15, kOpExecutionMode = 16, kOpCapability = 17, kOpTypeVoid = 19,
    kOpTypeBool = 20, kOpTypeInt = 21, kOpTypeFloat = 22, kOpTypeVector = 23, kOpTypeArray = 28, kOpTypePointer = 32, kOpTypeFunction = 33,
    kOpConstant = 43, kOpConstantComposite = 44, kOpFunction = 54, kOpFunctionParameter = 55, kOpFunctionEnd = 56, kOpFunctionCall = 57,
    kOpVariable = 59, kOpLoad = 61, kOpStore = 62, kOpAccessChain = 65, kOpInBoundsAccessChain = 66, kOpDecorate = 71,
    kOpCompositeConstruct = 80, kOpCompositeExtract = 81, kOpUConvert = 113, kOpConvertUToPtr = 120, kOpIAdd = 128, kOpISub = 130, kOpIMul = 132,
    kOpUDiv = 134, kOpUMod = 137, kOpLogicalOr = 166, kOpLogicalAnd = 167, kOpSelect = 169, kOpIEqual = 170, kOpINotEqual = 171,
    kOpUGreaterThanEqual = 174, kOpULessThan = 176, kOpULessThanEqual = 178,
    kOpShiftRightLogical = 194, kOpShiftLeftLogical = 196, kOpBitwiseOr = 197, kOpBitwiseAnd = 199, kOpControlBarrier = 224,
    kOpAtomicIAdd = 234, kOpAtomicISub = 235, kOpAtomicUMax = 239, kOpPhi = 245, kOpLoopMerge = 246, kOpSelectionMerge = 247, kOpLabel = 248,
    kOpBranch = 249, kOpBranchConditional = 250, kOpReturn = 253, kOpEmitMeshTasks = 5294, kOpSetMeshOutputs = 5295,
};
enum : uint32_t { kInput = 1, kOutput = 3, kWorkgroup = 4, kPrivate = 6, kPushConstant = 9, kPhysical = 5349, kTaskPayload = 5402 };
enum : uint32_t { kBiPosition = 0, kBiPointSize = 1, kBiClip = 3, kBiPrimitiveId = 7, kBiLayer = 9, kBiViewport = 10, kBiNumGroups = 24,
                  kBiGroupSize = 25, kBiGroupId = 26, kBiLocalId = 27, kBiGlobalId = 28, kBiLocalIndex = 29, kBiVertexIndex = 42,
                  kBiPointIndices = 5294, kBiLineIndices = 5295, kBiTriangleIndices = 5296, kBiCull = 5299 };

// A module taken apart: every line of it once, and what is added to it.
struct Module {
    using Code = std::vector<uint32_t>;

    Code words;
    struct In {
        size_t at;
        uint32_t op, wc;
    };
    std::vector<In> ins;
    size_t first_type = 0, first_fn = 0, entry_in = 0;
    uint32_t entry = 0, model = 0, bound = 0;
    std::unordered_map<uint32_t, uint32_t> builtin, builtin_of, location;  // id -> number, number -> id, id -> number
    struct Var {
        uint32_t type, storage;
    };
    std::unordered_map<uint32_t, Var> vars;
    std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> pointers;  // type -> storage, pointee
    std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> arrays;    // type -> element, length (id)
    std::unordered_map<uint32_t, uint32_t> constants;                      // id of a 32-bit integer -> its value
    std::map<std::vector<uint32_t>, uint32_t> known;                       // types and constants -> id
    Code annotations, globals, functions, iface;

    uint32_t arg(const In& in, uint32_t k) const { return in.wc > k + 1 ? words[in.at + 1 + k] : 0u; }

    bool read(std::vector<uint32_t> spv) {
        words = std::move(spv);
        if (words.size() < 5) return false;
        bound = words[3];
        for (size_t i = 5; i < words.size();) {
            const uint32_t wc = words[i] >> 16, op = words[i] & 0xFFFF;
            if (wc == 0 || i + wc > words.size()) return false;
            if (op == kOpFunction && !first_fn) first_fn = ins.size();
            if (op >= kOpTypeVoid && op <= kOpVariable && op != kOpFunction && !first_type && !first_fn) first_type = ins.size();
            ins.push_back({i, op, wc});
            i += wc;
        }
        if (!first_fn || !first_type) return false;
        for (size_t k = 0; k < first_fn; ++k) {
            const In& in = ins[k];
            switch (in.op) {
                case kOpEntryPoint:
                    if (entry) return false;
                    model = arg(in, 0);
                    entry = arg(in, 1);
                    entry_in = k;
                    break;
                case kOpDecorate:
                    if (arg(in, 1) == 11 /* BuiltIn */) {
                        builtin[arg(in, 0)] = arg(in, 2);
                        builtin_of[arg(in, 2)] = arg(in, 0);
                    } else if (arg(in, 1) == 30 /* Location */) {
                        location[arg(in, 0)] = arg(in, 2);
                    }
                    break;
                case kOpTypeVoid: case kOpTypeBool: case kOpTypeInt: case kOpTypeFloat: case kOpTypeVector: case kOpTypeFunction:
                case kOpTypePointer: case kOpTypeArray: {
                    std::vector<uint32_t> key{in.op};
                    for (uint32_t w = 1; w + 1 < in.wc; ++w) key.push_back(arg(in, w));
                    known.emplace(std::move(key), arg(in, 0));
                    if (in.op == kOpTypePointer) pointers[arg(in, 0)] = {arg(in, 1), arg(in, 2)};
                    if (in.op == kOpTypeArray) arrays[arg(in, 0)] = {arg(in, 1), arg(in, 2)};
                    break;
                }
                case kOpConstant:
                    if (in.wc == 4) {
                        known.emplace(std::vector<uint32_t>{kOpConstant, arg(in, 0), arg(in, 2)}, arg(in, 1));
                        constants[arg(in, 1)] = arg(in, 2);
                    } else if (in.wc == 5) {
                        known.emplace(std::vector<uint32_t>{kOpConstant, arg(in, 0), arg(in, 2), arg(in, 3)}, arg(in, 1));
                    }
                    break;
                case kOpVariable: vars[arg(in, 1)] = {arg(in, 0), arg(in, 2)}; break;
                default: break;
            }
        }
        return entry != 0;
    }

    static void put(Code& to, uint32_t op, const std::vector<uint32_t>& a) {
        to.push_back(static_cast<uint32_t>(a.size() + 1) << 16 | op);
        to.insert(to.end(), a.begin(), a.end());
    }
    uint32_t fresh() { return bound++; }
    uint32_t type(uint32_t op, const std::vector<uint32_t>& a) {
        std::vector<uint32_t> key{op};
        key.insert(key.end(), a.begin(), a.end());
        const auto [it, made] = known.emplace(key, 0);
        if (!made) return it->second;
        it->second = fresh();
        std::vector<uint32_t> line{it->second};
        line.insert(line.end(), a.begin(), a.end());
        put(globals, op, line);
        return it->second;
    }
    uint32_t t_void() { return type(kOpTypeVoid, {}); }
    uint32_t t_bool() { return type(kOpTypeBool, {}); }
    uint32_t t_u32() { return type(kOpTypeInt, {32, 0}); }
    uint32_t t_u64() { return type(kOpTypeInt, {64, 0}); }
    uint32_t t_f32() { return type(kOpTypeFloat, {32}); }
    uint32_t t_vec(uint32_t of, uint32_t n) { return type(kOpTypeVector, {of, n}); }
    uint32_t t_ptr(uint32_t storage, uint32_t to) { return type(kOpTypePointer, {storage, to}); }
    uint32_t word(uint32_t v) {
        const uint32_t t = t_u32();
        const auto [it, made] = known.emplace(std::vector<uint32_t>{kOpConstant, t, v}, 0);
        if (made) {
            it->second = fresh();
            put(globals, kOpConstant, {t, it->second, v});
        }
        return it->second;
    }
    uint32_t wide(uint64_t v) {
        const uint32_t t = t_u64(), lo = static_cast<uint32_t>(v), hi = static_cast<uint32_t>(v >> 32);
        const auto [it, made] = known.emplace(std::vector<uint32_t>{kOpConstant, t, lo, hi}, 0);
        if (made) {
            it->second = fresh();
            put(globals, kOpConstant, {t, it->second, lo, hi});
        }
        return it->second;
    }
    uint32_t real(uint32_t bits) {
        const uint32_t t = t_f32();
        const auto [it, made] = known.emplace(std::vector<uint32_t>{kOpConstant, t, bits}, 0);
        if (made) {
            it->second = fresh();
            put(globals, kOpConstant, {t, it->second, bits});
        }
        return it->second;
    }
    uint32_t variable(uint32_t storage, uint32_t t) {
        const uint32_t v = fresh();
        put(globals, kOpVariable, {t_ptr(storage, t), v, storage});
        iface.push_back(v);
        return v;
    }
    uint32_t array_length(uint32_t var) const {  // of a variable that is an array; 0 = it is not, or by a constant not known here
        const auto v = vars.find(var);
        if (v == vars.end()) return 0;
        const auto p = pointers.find(v->second.type);
        const auto a = p == pointers.end() ? arrays.end() : arrays.find(p->second.second);
        const auto n = a == arrays.end() ? constants.end() : constants.find(a->second.second);
        return n == constants.end() ? 0 : n->second;
    }
};

// Writes functions into Module::functions.
struct Writer {
    Module& m;
    Module::Code code;
    uint32_t block = 0;  // the block being written

    explicit Writer(Module& mod) : m(mod) {}
    void raw(uint32_t op, const std::vector<uint32_t>& a) { Module::put(code, op, a); }
    uint32_t op(uint32_t o, uint32_t t, std::initializer_list<uint32_t> a) {
        std::vector<uint32_t> line{t, m.fresh()};
        line.insert(line.end(), a.begin(), a.end());
        raw(o, line);
        return line[1];
    }
    // Numbers of 32 bits
    uint32_t add(uint32_t a, uint32_t b) { return op(kOpIAdd, m.t_u32(), {a, b}); }
    uint32_t mul(uint32_t a, uint32_t b) { return op(kOpIMul, m.t_u32(), {a, b}); }
    uint32_t less(uint32_t a, uint32_t b) { return op(kOpULessThan, m.t_bool(), {a, b}); }
    uint32_t either(uint32_t c, uint32_t a, uint32_t b) { return op(kOpSelect, m.t_u32(), {c, a, b}); }
    uint32_t least(uint32_t a, uint32_t b) { return either(less(a, b), a, b); }
    uint32_t part(uint32_t v, uint32_t k) { return op(kOpCompositeExtract, m.t_u32(), {v, k}); }
    // Addresses
    uint32_t plus(uint32_t address, uint32_t bytes) { return op(kOpIAdd, m.t_u64(), {address, op(kOpUConvert, m.t_u64(), {bytes})}); }
    uint32_t plus_units(uint32_t address, uint32_t units) {
        return op(kOpIAdd, m.t_u64(), {address, op(kOpShiftLeftLogical, m.t_u64(), {op(kOpUConvert, m.t_u64(), {units}), m.word(4)})});
    }
    uint32_t plus_bytes(uint32_t address, uint32_t constant) { return constant ? op(kOpIAdd, m.t_u64(), {address, m.wide(constant)}) : address; }
    uint32_t pointer(uint32_t t, uint32_t address) { return op(kOpConvertUToPtr, m.t_ptr(kPhysical, t), {address}); }
    uint32_t load_at(uint32_t t, uint32_t address, uint32_t align) { return op(kOpLoad, t, {pointer(t, address), 2 /* Aligned */, align}); }
    void store_at(uint32_t t, uint32_t address, uint32_t v, uint32_t align) { raw(kOpStore, {pointer(t, address), v, 2 /* Aligned */, align}); }
    // Variables
    uint32_t load(uint32_t t, uint32_t p) { return op(kOpLoad, t, {p}); }
    void store(uint32_t p, uint32_t v) { raw(kOpStore, {p, v}); }
    // Blocks
    void label(uint32_t id) {
        raw(kOpLabel, {id});
        block = id;
    }
    void branch(uint32_t to) { raw(kOpBranch, {to}); }
    template <class F>
    void when(uint32_t condition, F&& body) {
        const uint32_t yes = m.fresh(), end = m.fresh();
        raw(kOpSelectionMerge, {end, 0});
        raw(kOpBranchConditional, {condition, yes, end});
        label(yes);
        body();
        branch(end);
        label(end);
    }
    // for (i = from; i < to; i += step) body(i)
    template <class F>
    void loop(uint32_t from, uint32_t to, uint32_t step, F&& body) {
        const uint32_t before = block, head = m.fresh(), run = m.fresh(), more = m.fresh(), end = m.fresh(), i = m.fresh(), next = m.fresh();
        branch(head);
        label(head);
        raw(kOpPhi, {m.t_u32(), i, from, before, next, more});
        const uint32_t go = less(i, to);
        raw(kOpLoopMerge, {end, more, 0});
        raw(kOpBranchConditional, {go, run, end});
        label(run);
        body(i);
        branch(more);
        label(more);
        raw(kOpIAdd, {m.t_u32(), next, i, step});
        branch(head);
        label(end);
    }
    void barrier() { raw(kOpControlBarrier, {m.word(2), m.word(2), m.word(0x108 /* AcquireRelease | WorkgroupMemory */)}); }

    void begin(uint32_t id, const std::vector<uint32_t>& params, std::vector<uint32_t>* names) {
        std::vector<uint32_t> t{m.t_void()};
        t.insert(t.end(), params.begin(), params.end());
        const uint32_t fn_t = m.type(kOpTypeFunction, t);
        raw(kOpFunction, {m.t_void(), id, 0, fn_t});
        for (const uint32_t p : params) {
            names->push_back(m.fresh());
            raw(kOpFunctionParameter, {p, names->back()});
        }
        label(m.fresh());
    }
    void end() {
        raw(kOpReturn, {});
        raw(kOpFunctionEnd, {});
        m.functions.insert(m.functions.end(), code.begin(), code.end());
        code.clear();
    }
};

// What both functions need: the push constants' variable, and that inputs are only read.
struct Common {
    uint32_t pc = 0, index = 0, group = 0, groups = 0, size = 0;
};
inline const char* common(Module& m, Common& c) {
    for (const auto& [id, v] : m.vars) {
        if (v.storage == kPushConstant) c.pc = id;
    }
    const auto of = [&](uint32_t b) {
        const auto it = m.builtin_of.find(b);
        return it == m.builtin_of.end() ? 0u : it->second;
    };
    c.index = of(kBiLocalIndex);
    c.group = of(kBiGroupId);
    c.groups = of(kBiNumGroups);
    c.size = of(kBiGroupSize);
    return c.pc && c.index && c.group && c.groups && c.size ? nullptr : "a part is missing";
}
inline uint32_t head_address(Module& m, Writer& w, uint32_t pc, uint32_t member) {
    const uint32_t t = m.t_u64(), p = m.t_ptr(kPushConstant, t);
    return w.load(t, w.op(kOpAccessChain, p, {pc, m.word(member)}));
}
inline uint32_t head_word(Module& m, Writer& w, uint32_t head, size_t at) {
    return w.load_at(m.t_u32(), w.plus_bytes(head, static_cast<uint32_t>(at)), at % 16 == 0 ? 16 : at % 8 == 0 ? 8 : 4);
}
// x + X * (y + Y * z)
inline uint32_t row_of(Writer& w, uint32_t at, uint32_t size) {
    return w.add(w.part(at, 0), w.mul(w.part(size, 0), w.add(w.part(at, 1), w.mul(w.part(size, 1), w.part(at, 2)))));
}
// atomicAdd on the arena; {place, whether it is one: not for 0 units}. As take() in mesh_steps.comp.
inline std::pair<uint32_t, uint32_t> take(Module& m, Writer& w, uint32_t arena, uint32_t units) {
    const uint32_t u = m.t_u32(), used = w.pointer(u, w.plus_bytes(arena, offsetof(MeshArenaHead, used)));
    const uint32_t at = w.op(kOpAtomicIAdd, u, {used, m.word(1 /* Device */), m.word(0), units});
    const uint32_t end = w.load_at(u, w.plus_bytes(arena, offsetof(MeshArenaHead, end)), 4), past = w.add(at, units);
    const uint32_t fits = w.op(kOpULessThanEqual, m.t_bool(), {past, end}), whole = w.less(at, past);  // no more than 2^32
    w.when(w.op(kOpLogicalOr, m.t_bool(), {w.less(end, past), w.less(past, at)}), [&] {
        w.op(kOpAtomicISub, u, {used, m.word(1), m.word(0), units});
        w.op(kOpAtomicIAdd, u, {w.pointer(u, w.plus_bytes(arena, offsetof(MeshArenaHead, missed))), m.word(1), m.word(0), units});
    });
    return {at, w.op(kOpLogicalAnd, m.t_bool(), {fits, whole})};
}

// The module back together. `line`: how an instruction of the old functions is written (false = as it is); `global`: whether an
// instruction in front of the functions stays.
template <class Line, class Global>
std::vector<uint32_t> together(Module& m, uint32_t work, Line&& line, Global&& global, const std::unordered_set<uint32_t>& gone) {
    std::vector<uint32_t> to(m.words.begin(), m.words.begin() + 5), fns;
    const auto copy = [&](std::vector<uint32_t>& out, const Module::In& in) {
        out.insert(out.end(), &m.words[in.at], &m.words[in.at] + in.wc);
    };
    for (size_t k = m.first_fn; k < m.ins.size(); ++k) {
        const size_t at = fns.size();
        if (!line(m.ins[k], fns)) copy(fns, m.ins[k]);
        if (m.ins[k].op == kOpFunction && fns[at + 2] == m.entry) fns[at + 2] = work;
    }
    for (size_t k = 0; k < m.first_fn; ++k) {
        const Module::In& in = m.ins[k];
        if (k == m.first_type) to.insert(to.end(), m.annotations.begin(), m.annotations.end());
        if (!global(in)) continue;
        if (k == m.entry_in) {
            // "main" behind the model and the function; then the variables
            size_t name = in.at + 3;
            while (name < in.at + in.wc && (m.words[name] >> 24) != 0) ++name;
            std::vector<uint32_t> e(&m.words[in.at], &m.words[name] + 1);
            e[1] = 5;  // GLCompute
            for (size_t v = name + 1; v < in.at + in.wc; ++v) {
                if (!gone.count(m.words[v])) e.push_back(m.words[v]);
            }
            e.insert(e.end(), m.iface.begin(), m.iface.end());
            e[0] = static_cast<uint32_t>(e.size()) << 16 | kOpEntryPoint;
            to.insert(to.end(), e.begin(), e.end());
            continue;
        }
        copy(to, in);
    }
    to.insert(to.end(), m.globals.begin(), m.globals.end());
    to.insert(to.end(), fns.begin(), fns.end());
    to.insert(to.end(), m.functions.begin(), m.functions.end());
    to[3] = m.bound;
    return to;
}
// `result`: a pointer to word `i` of the payload whose address is in the variable `base`; no further than its last word.
inline void payload_pointer(Module& m, std::vector<uint32_t>& to, uint32_t i, uint32_t words, uint32_t base, uint32_t result) {
    const uint32_t u = m.t_u32(), wide = m.t_u64(), last = m.word(words - 1);
    const uint32_t less = m.fresh(), which = m.fresh(), at = m.fresh(), four = m.fresh(), bytes = m.fresh(), address = m.fresh();
    Module::put(to, kOpULessThan, {m.t_bool(), less, i, last});
    Module::put(to, kOpSelect, {u, which, less, i, last});
    Module::put(to, kOpLoad, {wide, at, base});
    Module::put(to, kOpShiftLeftLogical, {u, four, which, m.word(2)});
    Module::put(to, kOpUConvert, {wide, bytes, four});
    Module::put(to, kOpIAdd, {wide, address, at, bytes});
    Module::put(to, kOpConvertUToPtr, {m.t_ptr(kPhysical, u), result, address});
}
inline bool is_mesh_extension(const Module& m, const Module::In& in) {
    static constexpr char kName[] = "SPV_EXT_mesh_shader";
    return (in.op == kOpExtension && in.wc == 1 + sizeof(kName) / 4 && std::memcmp(&m.words[in.at + 1], kName, sizeof(kName)) == 0) ||
           (in.op == kOpCapability && m.arg(in, 0) == mesh_stages_detail::kCapability);
}

}  // namespace mesh_compute_detail

// The mesh function's outputs the fragment function has a use for. `reads`: the Locations of its inputs (the mesh function's
// outputs are at theirs by now); `reads_primitive_id`: it has [[primitive_id]], and `free_location` is one it does not use.
inline const char* mesh_layout(const std::vector<uint32_t>& spv, uint32_t reads, bool reads_primitive_id, uint32_t free_location, MeshLayout& out) {
    using namespace mesh_compute_detail;
    Module m;
    if (!m.read(spv) || m.model != 5365) return "not a mesh function";
    out = MeshLayout{};
    std::unordered_set<uint32_t> per_primitive;
    out.corners = 0;
    for (size_t k = 0; k < m.first_fn; ++k) {
        const auto& in = m.ins[k];
        if (in.op == kOpDecorate && m.arg(in, 1) == mesh_stages_detail::kPerPrimitive) per_primitive.insert(m.arg(in, 0));
        if (in.op != kOpExecutionMode) continue;
        const uint32_t mode = m.arg(in, 1);
        if (mode == 26 /* OutputVertices */) out.max_vertices = m.arg(in, 2);
        if (mode == 5270 /* OutputPrimitivesEXT */) out.max_primitives = m.arg(in, 2);
        if (mode == 27 /* OutputPoints */) out.corners = 1;
        if (mode == 5269 /* OutputLinesEXT */) out.corners = 2;
        if (mode == 5298 /* OutputTrianglesEXT */) out.corners = 3;
    }
    if (!out.corners || !out.max_vertices || !out.max_primitives || out.max_vertices > 256 || out.max_primitives > 0xFFFF) return "unusual limits";
    for (const auto& [id, v] : m.vars) {
        if (v.storage != kOutput) continue;
        if (const auto b = m.builtin.find(id); b != m.builtin.end()) {
            out.layer |= b->second == kBiLayer;
            out.viewport |= b->second == kBiViewport;
            out.primitive_id |= b->second == kBiPrimitiveId && reads_primitive_id;
            out.cull |= b->second == kBiCull;
            out.point_size |= b->second == kBiPointSize && out.corners == 1;
            if (b->second == kBiClip) {
                const uint32_t inner = m.arrays[m.pointers[v.type].second].first;
                const auto n = m.constants.find(m.arrays[inner].second);
                if (n == m.constants.end()) return "clip distances of an unknown number";
                out.clip = std::min(n->second, 8u);
            }
            continue;
        }
        const auto l = m.location.find(id);
        if (l == m.location.end() || l->second >= 32 || !(reads >> l->second & 1u)) continue;
        const uint32_t vec = m.arrays[m.pointers[v.type].second].first;
        (per_primitive.count(id) ? out.primitive : out.vertex).push_back({l->second, vec == m.t_vec(m.t_u32(), 4)});
    }
    const auto by_location = [](const MeshLayout::Out& a, const MeshLayout::Out& b) { return a.location < b.location; };
    std::sort(out.vertex.begin(), out.vertex.end(), by_location);
    std::sort(out.primitive.begin(), out.primitive.end(), by_location);
    out.primitive_id_location = free_location;
    return nullptr;
}

// Has a fragment function [[primitive_id]]?
inline bool reads_primitive_id(const std::vector<uint32_t>& spv) {
    using namespace mesh_compute_detail;
    Module m;
    if (!m.read(spv)) return false;
    const auto it = m.builtin_of.find(kBiPrimitiveId);
    const auto v = it == m.builtin_of.end() ? m.vars.end() : m.vars.find(it->second);
    return v != m.vars.end() && v->second.storage == kInput;
}

// An object function (TaskEXT) as a compute shader. `payload_in_arena`: no threadgroup memory for the payload.
inline MeshAsCompute object_as_compute(std::vector<uint32_t>& spv, bool payload_in_arena = false) {
    using namespace mesh_compute_detail;
    Module m;
    MeshAsCompute out;
    const auto no = [&](const char* why) {
        out.why_not = why;
        return out;
    };
    if (!m.read(spv) || m.model != 5364) return no("not an object function");
    Common c;
    if (const char* why = common(m, c)) return no(why);
    uint32_t payload = 0, payload_words = 0;
    for (const auto& [id, v] : m.vars) {
        if (v.storage != kTaskPayload) continue;
        payload = id;
        payload_words = m.array_length(id);
        if (!payload_words) return no("a payload of an unknown size");
    }
    const bool there = payload && payload_in_arena;

    // Which words of the payload it writes.
    std::unordered_map<uint32_t, uint32_t> chains;  // pointer -> index
    std::unordered_set<uint32_t> written;
    for (size_t k = m.first_fn; k < m.ins.size(); ++k) {
        const auto& in = m.ins[k];
        const bool chain = in.op == kOpAccessChain || in.op == kOpInBoundsAccessChain;
        if (chain && payload && m.arg(in, 2) == payload) {
            if (in.wc != 5) return no("an unusual pointer into the payload");
            chains[m.arg(in, 1)] = m.arg(in, 3);
            continue;
        }
        if (in.op == kOpEmitMeshTasks) continue;
        for (uint32_t w = 0; w + 1 < in.wc; ++w) {
            if (!mesh_passes_detail::names_an_id(in.op, w + 1)) continue;
            const uint32_t id = m.arg(in, w);
            if (payload && id == payload) return no("an unusual use of the payload");
            if (!chains.count(id) || in.op == kOpLoad) continue;
            // OpAtomicLoad (227) to OpAtomicXor (242): the pointer is all that names its memory.
            const bool plain = (in.op == kOpStore && w == 0) || (in.op == 228 /* OpAtomicStore */ && w == 0) || (in.op >= 227 && in.op <= 242 && w == 2);
            if (there && !plain) return no("an unusual use of a pointer into the payload");
            written.insert(id);  // a store, an atomic operation
        }
    }
    uint32_t constant_words = 0;
    bool tracks = false;
    for (const uint32_t p : written) {
        const auto v = m.constants.find(chains[p]);
        if (v == m.constants.end()) tracks = true;
        else constant_words = std::max(constant_words, std::min(v->second + 1, payload_words));
    }
    const bool keeps = payload && !there && !written.empty();
    if (there) tracks = false;

    const uint32_t u = m.t_u32(), wide = m.t_u64(), v4 = m.t_vec(u, 4);
    const uint32_t own_units = there ? (payload_words + 3) / 4 : 0;
    const uint32_t payload_base = there ? m.variable(kPrivate, wide) : 0;  // its address
    const uint32_t grid = m.variable(kPrivate, m.t_vec(u, 3));
    const uint32_t mine = tracks ? m.variable(kPrivate, u) : 0;       // words this thread wrote up to
    const uint32_t most = tracks ? m.variable(kWorkgroup, u) : 0;     // ... all threads
    const uint32_t place = keeps ? m.variable(kWorkgroup, u) : 0;     // of the payload in the arena, and its units
    const uint32_t amount = keeps ? m.variable(kWorkgroup, u) : 0;
    const uint32_t work = m.fresh(), payload_p = keeps ? m.t_ptr(kWorkgroup, u) : 0;
    const uint32_t t_bool = m.t_bool(), zero = m.word(0), one = m.word(1);

    Writer w(m);
    w.begin(m.entry, {}, nullptr);
    if (tracks) {
        w.store(mine, zero);
        w.store(most, zero);
        w.barrier();
    }
    uint32_t own_place = 0;
    if (there) {
        const uint32_t h = head_address(m, w, c.pc, kMeshHeadMember);
        const uint32_t behind = w.add(head_word(m, w, h, offsetof(MeshDrawHead, objects_at)),
                                      w.mul(head_word(m, w, h, offsetof(MeshDrawHead, groups)), m.word(kMeshObjectUnits)));
        own_place = w.add(behind, w.mul(row_of(w, w.load(m.t_vec(u, 3), c.group), w.load(m.t_vec(u, 3), c.groups)), m.word(own_units)));
        w.store(payload_base, w.plus_units(w.load_at(wide, h, 16), own_place));
    }
    w.raw(kOpFunctionCall, {m.t_void(), m.fresh(), work});
    if (tracks) w.op(kOpAtomicUMax, u, {most, m.word(2 /* Workgroup */), zero, w.load(u, mine)});
    if (keeps) w.barrier();  // the payload is whole
    const uint32_t index = w.load(u, c.index), head = head_address(m, w, c.pc, kMeshHeadMember);
    const uint32_t arena = w.load_at(wide, head, 16);
    w.when(w.op(kOpIEqual, t_bool, {index, zero}), [&] {
        const uint32_t v3 = m.t_vec(u, 3), g = w.load(v3, grid), at = w.load(v3, c.group), of = w.load(v3, c.groups);
        // Beyond what the extension promises (the product may have more than 32 bits): nothing.
        const uint32_t x = w.part(g, 0), y = w.part(g, 1), z = w.part(g, 2), limit = m.wide(kMeshMostGroups);
        const uint32_t xy = w.op(kOpIMul, wide, {w.op(kOpUConvert, wide, {x}), w.op(kOpUConvert, wide, {y})});
        const uint32_t few = w.op(kOpULessThanEqual, t_bool, {xy, limit});
        const uint32_t xyz = w.op(kOpIMul, wide, {w.op(kOpSelect, wide, {few, xy, m.wide(0)}), w.op(kOpUConvert, wide, {z})});
        const uint32_t right = w.op(kOpULessThanEqual, t_bool, {xyz, limit});
        uint32_t n = w.either(right, w.op(kOpUConvert, u, {xyz}), zero), payload_at = there ? own_place : zero;
        if (keeps) {
            uint32_t used = m.word(constant_words);
            if (tracks) {
                const uint32_t high = w.load(u, most);
                used = w.either(w.less(high, used), used, high);
            }
            const uint32_t some = w.op(kOpINotEqual, t_bool, {n, zero});
            const uint32_t units = w.either(some, w.op(kOpShiftRightLogical, u, {w.add(used, m.word(3)), m.word(2)}), zero);
            // Units of 0 (nothing started, or nothing written) ask for nothing; the place is not looked at then.
            const auto [where, fits] = take(m, w, arena, units);
            const uint32_t none = w.op(kOpIEqual, t_bool, {units, zero});
            payload_at = w.either(fits, where, zero);
            n = w.either(w.op(kOpSelect, t_bool, {none, none, fits}), n, zero);
            w.store(place, payload_at);
            w.store(amount, w.either(fits, units, zero));
        }
        const uint32_t record = w.plus_units(arena, w.add(head_word(m, w, head, offsetof(MeshDrawHead, objects_at)),
                                                           w.mul(row_of(w, at, of), m.word(kMeshObjectUnits))));
        w.store_at(v4, record, w.op(kOpCompositeConstruct, v4, {n, zero, payload_at, zero}), 16);
        w.store_at(v4, w.plus_bytes(record, 16), w.op(kOpCompositeConstruct, v4, {x, y, z, zero}), 16);
    });
    if (keeps) {
        w.barrier();
        const uint32_t to = w.plus_units(arena, w.load(u, place));
        const uint32_t threads = w.mul(w.mul(w.part(c.size, 0), w.part(c.size, 1)), w.part(c.size, 2));
        const uint32_t last = m.word(payload_words - 1);
        w.loop(index, w.load(u, amount), threads, [&](uint32_t i) {
            std::vector<uint32_t> four{v4, 0};
            const uint32_t from = w.op(kOpShiftLeftLogical, u, {i, m.word(2)});
            for (uint32_t k = 0; k < 4; ++k) {
                four.push_back(w.load(u, w.op(kOpAccessChain, payload_p, {payload, w.least(k ? w.add(from, m.word(k)) : from, last)})));
            }
            four[1] = m.fresh();
            w.raw(kOpCompositeConstruct, four);
            w.store_at(v4, w.plus_units(to, i), four[1], 16);
        });
    }
    w.end();

    // The payload among the threadgroup memory: its types change with it.
    std::unordered_map<uint32_t, uint32_t> renamed;  // pointer types into the payload that exist for threadgroup memory
    for (const auto& [t, p] : m.pointers) {
        if (p.first != kTaskPayload || there) continue;
        const auto k = m.known.find({kOpTypePointer, kWorkgroup, p.second});
        if (k != m.known.end()) renamed[t] = k->second;
    }
    // A type made here comes behind the old ones: the payload's variable follows it.
    std::vector<uint32_t> late;
    const auto type_of = [&](uint32_t t) {
        const auto r = renamed.find(t);
        return r == renamed.end() ? t : r->second;
    };
    std::vector<uint32_t> result = together(
        m, work,
        [&](const Module::In& in, std::vector<uint32_t>& to) {
            if (in.op == kOpEmitMeshTasks) {
                const uint32_t v = m.fresh();
                Module::put(to, kOpCompositeConstruct, {m.t_vec(u, 3), v, m.arg(in, 0), m.arg(in, 1), m.arg(in, 2)});
                Module::put(to, kOpStore, {grid, v});
                Module::put(to, kOpReturn, {});
                return true;
            }
            if (there) {
                // Volatile, and the function's barriers are for this memory too: other threads of the threadgroup see it behind them.
                if (in.op == kOpLoad && chains.count(m.arg(in, 2))) {
                    Module::put(to, kOpLoad, {m.arg(in, 0), m.arg(in, 1), m.arg(in, 2), 3 /* Volatile | Aligned */, 4});
                    return true;
                }
                if (in.op == kOpStore && chains.count(m.arg(in, 0))) {
                    Module::put(to, kOpStore, {m.arg(in, 0), m.arg(in, 1), 3, 4});
                    return true;
                }
                if (in.op == kOpControlBarrier && m.constants.count(m.arg(in, 2))) {
                    const uint32_t s = m.constants[m.arg(in, 2)];
                    Module::put(to, kOpControlBarrier, {m.arg(in, 0), m.arg(in, 1), m.word((s & 0xE ? s : s | 8 /* AcquireRelease */) | 0x40 /* UniformMemory */)});
                    return true;
                }
            }
            if (!payload || (in.op != kOpAccessChain && in.op != kOpInBoundsAccessChain) || m.arg(in, 2) != payload) return false;
            const uint32_t i = m.arg(in, 3);
            if (there) {
                payload_pointer(m, to, i, payload_words, payload_base, m.arg(in, 1));
                return true;
            }
            if (tracks && written.count(m.arg(in, 1)) && !m.constants.count(i)) {
                const uint32_t had = m.fresh(), upto = m.fresh(), more = m.fresh(), now = m.fresh();
                Module::put(to, kOpLoad, {u, had, mine});
                Module::put(to, kOpIAdd, {u, upto, i, one});
                Module::put(to, kOpULessThan, {t_bool, more, had, upto});
                Module::put(to, kOpSelect, {u, now, more, upto, had});
                Module::put(to, kOpStore, {mine, now});
            }
            Module::put(to, in.op, {type_of(m.arg(in, 0)), m.arg(in, 1), payload, i});
            return true;
        },
        [&](const Module::In& in) {
            if (is_mesh_extension(m, in)) return false;
            if (there) {
                const bool of_it = (in.op == kOpDecorate || in.op == kOpName) ? m.arg(in, 0) == payload : in.op == kOpVariable && m.arg(in, 1) == payload;
                return !of_it && !(in.op == kOpTypePointer && m.arg(in, 1) == kTaskPayload);
            }
            if (in.op == kOpTypePointer && renamed.count(m.arg(in, 0))) return false;
            if (in.op == kOpVariable && m.arg(in, 1) == payload) {
                Module::put(late, kOpVariable, {type_of(m.arg(in, 0)), payload, kWorkgroup});
                return false;
            }
            return true;
        },
        there ? std::unordered_set<uint32_t>{payload} : std::unordered_set<uint32_t>{});
    if (there) {
        spv = std::move(result);
        out.payload_units = own_units;
        return out;
    }
    // The payload's own pointer types, and its variable in front of the functions.
    size_t fns = 0;
    for (size_t i = 5; i < result.size() && !fns; i += result[i] >> 16) {
        const uint32_t op = result[i] & 0xFFFF;
        if (op == kOpTypePointer && result[i + 2] == kTaskPayload) result[i + 2] = kWorkgroup;
        if (op == kOpFunction) fns = i;
    }
    result.insert(result.begin() + static_cast<ptrdiff_t>(fns), late.begin(), late.end());
    spv = std::move(result);
    out.threadgroup_words = (keeps ? payload_words + 2 : payload_words) + (tracks ? 1 : 0);
    return out;
}

// The same within the threadgroup memory the driver has: `own` words of it are the function's [[threadgroup(n)]], `room` there are.
inline MeshAsCompute object_within(std::vector<uint32_t>& spv, uint64_t own, uint64_t room) {
    std::vector<uint32_t> as_it_was = spv;
    MeshAsCompute out = object_as_compute(spv);
    constexpr uint32_t kFew = 16;  // for variables of its own that nobody counts
    if (out.why_not || own + out.threadgroup_words + kFew <= room) return out;
    const MeshAsCompute other = object_as_compute(as_it_was, true);
    if (other.why_not || !other.payload_units) return out;  // whoever asked finds it too large
    spv = std::move(as_it_was);
    return other;
}

// A mesh function (MeshEXT) as a compute shader that writes what `l` keeps. `has_object`: it is started by an object function.
inline MeshAsCompute mesh_as_compute(std::vector<uint32_t>& spv, const MeshLayout& l, bool has_object) {
    using namespace mesh_compute_detail;
    Module m;
    MeshAsCompute out;
    const auto no = [&](const char* why) {
        out.why_not = why;
        return out;
    };
    if (!m.read(spv) || m.model != 5365) return no("not a mesh function");
    Common c;
    if (const char* why = common(m, c)) return no(why);
    uint32_t payload = 0, payload_words = 0;
    std::unordered_set<uint32_t> outputs, gone;
    for (const auto& [id, v] : m.vars) {
        if (v.storage == kOutput) outputs.insert(id);
        if (v.storage != kTaskPayload) continue;
        payload = id;
        payload_words = m.array_length(id);
        if (!payload_words) return no("a payload of an unknown size");
    }
    gone = outputs;
    if (payload) gone.insert(payload);

    // What it does with outputs, payload and the numbers it is given.
    struct To {
        uint32_t var;
        std::vector<uint32_t> path;
    };
    std::unordered_map<uint32_t, To> stores;                 // pointer into an output
    std::unordered_set<uint32_t> payload_pointers, given;    // ... into the payload; inputs that main works out
    if (has_object) {
        for (const uint32_t b : {kBiGroupId, kBiNumGroups, kBiGlobalId}) {
            if (const auto it = m.builtin_of.find(b); it != m.builtin_of.end()) given.insert(it->second);
        }
    }
    bool announces = false;
    for (size_t k = m.first_fn; k < m.ins.size(); ++k) {
        const auto& in = m.ins[k];
        const bool chain = in.op == kOpAccessChain || in.op == kOpInBoundsAccessChain;
        if (chain && outputs.count(m.arg(in, 2))) {
            To& t = stores[m.arg(in, 1)];
            t.var = m.arg(in, 2);
            for (uint32_t w = 3; w + 1 < in.wc; ++w) t.path.push_back(m.arg(in, w));
            if (t.path.empty() || t.path.size() > 2) return no("an unusual output");
            continue;
        }
        if (chain && payload && m.arg(in, 2) == payload) {
            if (in.wc != 5) return no("an unusual pointer into the payload");
            payload_pointers.insert(m.arg(in, 1));
            continue;
        }
        if (in.op == kOpSetMeshOutputs) {
            announces = true;
            continue;
        }
        if (in.op == kOpLoad && (given.count(m.arg(in, 2)) || payload_pointers.count(m.arg(in, 2)))) continue;
        for (uint32_t w = 0; w + 1 < in.wc; ++w) {
            if (!mesh_passes_detail::names_an_id(in.op, w + 1)) continue;
            const uint32_t id = m.arg(in, w);
            if (in.op == kOpStore && w == 0 && stores.count(id)) continue;
            if (outputs.count(id) || stores.count(id)) return no("it reads its outputs");
            if ((payload && id == payload) || payload_pointers.count(id)) return no("an unusual use of the payload");
            if (given.count(id)) return no("an unusual use of its place in the grid");
        }
    }
    if (!announces) return no("it announces no outputs");

    const uint32_t u = m.t_u32(), wide = m.t_u64(), f = m.t_f32(), t_bool = m.t_bool(), v3 = m.t_vec(u, 3), v4u = m.t_vec(u, 4), v4f = m.t_vec(f, 4);
    const uint32_t zero = m.word(0), one = m.word(1);
    const uint32_t work = m.fresh(), announce = m.fresh();
    // This thread's: where the threadgroup's vertices and primitives are and how many, its record, the payload
    const uint32_t vertex_base = m.variable(kPrivate, wide), prim_base = m.variable(kPrivate, wide), counts = m.variable(kPrivate, u);
    const uint32_t record = m.variable(kPrivate, wide), payload_base = payload ? m.variable(kPrivate, wide) : 0;
    const uint32_t vertex_first = l.pulls() ? m.variable(kPrivate, u) : 0;
    const uint32_t shared = m.variable(kWorkgroup, v3);  // units of the vertices, units of the primitives, how many of both
    std::unordered_map<uint32_t, uint32_t> instead;
    for (const uint32_t id : given) instead[id] = m.variable(kPrivate, v3);
    const uint32_t a = l.vertex_units(), prim_bytes = l.prim_bytes(), prim_units = l.pulls() ? l.prim_units() : 1;

    Writer w(m);
    // --- main: which threadgroup this is
    w.begin(m.entry, {}, nullptr);
    w.store(counts, zero);
    const uint32_t index = w.load(u, c.index), head = head_address(m, w, c.pc, kMeshHeadMember), arena = w.load_at(wide, head, 16);
    const uint32_t at = w.load(v3, c.group), of = w.load(v3, c.groups);
    const uint32_t number = has_object ? w.add(w.mul(w.part(at, 1), w.part(of, 0)), w.part(at, 0)) : row_of(w, at, of);
    const uint32_t there = w.less(number, head_word(m, w, head, offsetof(MeshDrawHead, meshes)));
    w.when(there, [&] {
        const uint32_t rec = w.plus_units(arena, w.add(head_word(m, w, head, offsetof(MeshDrawHead, records_at)), number));
        w.store(record, rec);
        w.when(w.op(kOpIEqual, t_bool, {index, zero}), [&] {  // stays so where the function announces nothing
            w.store_at(v4u, rec, w.op(kOpCompositeConstruct, v4u, {zero, zero, zero, zero}), 16);
        });
        if (has_object) {
            const uint32_t entries = w.plus_units(arena, head_word(m, w, head, offsetof(MeshDrawHead, entries_at)));
            const uint32_t which = w.load_at(u, w.plus(entries, w.mul(number, m.word(4))), 4);
            const uint32_t object = w.plus_units(arena, w.add(head_word(m, w, head, offsetof(MeshDrawHead, objects_at)),
                                                              w.mul(which, m.word(kMeshObjectUnits))));
            const uint32_t of_object = w.load_at(v4u, object, 16), grid = w.load_at(v4u, w.plus_bytes(object, 16), 16);
            if (payload) w.store(payload_base, w.plus_units(arena, w.part(of_object, 2)));
            const uint32_t local = w.op(kOpISub, u, {number, w.part(of_object, 1)});
            const uint32_t x = w.part(grid, 0), y = w.part(grid, 1), z = w.part(grid, 2), rows = w.op(kOpUDiv, u, {local, x});
            const uint32_t place = w.op(kOpCompositeConstruct, v3, {w.op(kOpUMod, u, {local, x}), w.op(kOpUMod, u, {rows, y}), w.op(kOpUDiv, u, {rows, y})});
            const auto put = [&](uint32_t b, auto&& value) {
                if (const auto it = m.builtin_of.find(b); it != m.builtin_of.end() && instead.count(it->second)) w.store(instead[it->second], value());
            };
            put(kBiGroupId, [&] { return place; });
            put(kBiNumGroups, [&] { return w.op(kOpCompositeConstruct, v3, {x, y, z}); });
            put(kBiGlobalId, [&] {
                const auto id = m.builtin_of.find(kBiLocalId);
                const uint32_t own = id == m.builtin_of.end() ? 0 : w.load(v3, id->second), first = w.op(kOpIMul, v3, {place, c.size});
                return own ? w.op(kOpIAdd, v3, {first, own}) : first;
            });
        }
        w.raw(kOpFunctionCall, {m.t_void(), m.fresh(), work});
    });
    w.end();

    // --- OpSetMeshOutputsEXT: memory for what is announced
    {
        std::vector<uint32_t> p;
        w.begin(announce, {u, u}, &p);
        const uint32_t who = w.load(u, c.index), ground = w.load_at(wide, head_address(m, w, c.pc, kMeshHeadMember), 16);
        w.when(w.op(kOpIEqual, t_bool, {who, zero}), [&] {
            const uint32_t v = w.least(p[0], m.word(l.max_vertices)), n = w.least(p[1], m.word(l.max_primitives));
            const uint32_t some = w.op(kOpLogicalAnd, t_bool, {w.op(kOpINotEqual, t_bool, {v, zero}), w.op(kOpINotEqual, t_bool, {n, zero})});
            // Both begin at a multiple of their own size, counted from the arena's: their numbers name them from there.
            const uint32_t v_units = w.mul(v, m.word(a));
            const uint32_t p_units = w.op(kOpShiftRightLogical, u, {w.add(w.mul(n, m.word(prim_bytes)), m.word(15)), m.word(4)});
            const uint32_t all = w.either(some, w.add(w.add(v_units, p_units), m.word(a - 1 + prim_units - 1)), zero);
            const auto [got, fits] = take(m, w, ground, all);
            const uint32_t v_first = w.op(kOpUDiv, u, {w.add(got, m.word(a - 1)), m.word(a)}), v_at = w.mul(v_first, m.word(a));
            uint32_t p_at = w.add(v_at, v_units), p_first = 0;
            if (l.pulls()) {
                p_first = w.op(kOpUDiv, u, {w.add(p_at, m.word(prim_units - 1)), m.word(prim_units)});
                p_at = w.mul(p_first, m.word(prim_units));
            } else {
                p_first = w.mul(p_at, m.word(16 / prim_bytes));
            }
            const uint32_t both = w.either(fits, w.op(kOpBitwiseOr, u, {v, w.op(kOpShiftLeftLogical, u, {n, m.word(16)})}), zero);
            w.store(shared, w.op(kOpCompositeConstruct, v3, {v_at, p_at, both}));
            w.store_at(v4u, w.load(wide, record), w.op(kOpCompositeConstruct, v4u, {v_first, p_first, both, zero}), 16);
        });
        w.barrier();
        const uint32_t got = w.load(v3, shared);
        w.store(vertex_base, w.plus_units(ground, w.part(got, 0)));
        w.store(prim_base, w.plus_units(ground, w.part(got, 1)));
        w.store(counts, w.part(got, 2));
        if (l.pulls()) w.store(vertex_first, w.op(kOpUDiv, u, {w.part(got, 0), m.word(a)}));
        w.end();
    }

    // --- Stores into the outputs
    struct Put {
        uint32_t fn, elem;
    };
    std::map<std::pair<uint32_t, size_t>, Put> puts;  // (output, indices)
    for (const auto& [ptr, t] : stores) puts[{t.var, t.path.size()}] = {};
    for (auto& [key, put] : puts) {
        const uint32_t var = key.first;
        const uint32_t elem = m.arrays[m.pointers[m.vars[var].type].second].first;
        const auto b = m.builtin.find(var);
        const uint32_t which = b == m.builtin.end() ? ~0u : b->second;
        bool per_primitive = false;
        uint32_t bytes = 0;  // of its place behind the start of the vertex or primitive
        put.elem = elem;
        if (which == kBiPosition) {
        } else if (which == kBiPointSize) {
            if (!l.point_size) continue;
            bytes = 16 * (a - 1);
        } else if (which == kBiClip) {
            if (key.second != 2) return no("clip distances written as a whole");
            put.elem = f;
            bytes = 16 * (1 + static_cast<uint32_t>(l.vertex.size()));
        } else if (which == kBiPointIndices || which == kBiLineIndices || which == kBiTriangleIndices) {
            per_primitive = true;
        } else if (which == kBiCull) {
            per_primitive = true;
            bytes = kPrimCulled * 4;
        } else if (which == kBiLayer || which == kBiViewport || which == kBiPrimitiveId) {
            if (which == kBiPrimitiveId && !l.primitive_id) continue;
            per_primitive = true;
            bytes = 4 * (which == kBiLayer ? kPrimLayer : which == kBiViewport ? kPrimViewport : kPrimId);
        } else if (which != ~0u) {
            return no("an output of an unknown kind");
        } else {
            const uint32_t loc = m.location.count(var) ? m.location[var] : ~0u;
            const auto find = [&](const std::vector<MeshLayout::Out>& in) {
                size_t k = 0;
                while (k < in.size() && in[k].location != loc) ++k;
                return static_cast<uint32_t>(k);
            };
            const uint32_t in_v = find(l.vertex), in_p = find(l.primitive);
            if (in_v < l.vertex.size()) bytes = 16 * (1 + in_v);
            else if (in_p < l.primitive.size()) bytes = 16 * (2 + in_p), per_primitive = true;
            else continue;  // nobody reads it
        }
        put.fn = m.fresh();
        std::vector<uint32_t> params{u}, p;
        if (key.second == 2) params.push_back(u);
        params.push_back(put.elem);
        w.begin(put.fn, params, &p);
        const uint32_t both = w.load(u, counts);
        const uint32_t n = per_primitive ? w.op(kOpShiftRightLogical, u, {both, m.word(16)}) : w.op(kOpBitwiseAnd, u, {both, m.word(0xFFFF)});
        uint32_t inside = w.less(p[0], n);
        if (key.second == 2) inside = w.op(kOpLogicalAnd, t_bool, {inside, w.less(p[1], m.word(l.clip))});
        w.when(inside, [&] {
            const uint32_t base = w.load(wide, per_primitive ? prim_base : vertex_base);
            const uint32_t item = w.plus(base, w.mul(p[0], m.word(per_primitive ? prim_bytes : a * 16)));
            const uint32_t to = w.plus_bytes(item, bytes), val = p.back();
            if (key.second == 2) {
                w.store_at(f, w.plus(to, w.mul(p[1], m.word(4))), val, 4);
            } else if (which == kBiCull) {
                w.store_at(u, to, w.either(val, one, zero), 4);
            } else if (which == kBiPointIndices || which == kBiLineIndices || which == kBiTriangleIndices) {
                // An index beyond a byte is none of the vertices (there are at most 256): it stays one.
                uint32_t packed = 0;
                for (uint32_t k = 0; k < l.corners; ++k) {
                    const uint32_t i = w.op(kOpBitwiseAnd, u, {l.corners == 1 ? val : w.part(val, k), m.word(0xFF)});
                    packed = k ? w.op(kOpBitwiseOr, u, {packed, w.op(kOpShiftLeftLogical, u, {i, m.word(8 * k)})}) : i;
                }
                w.store_at(u, to, packed, prim_bytes >= 16 ? 16 : 4);
                if (l.pulls()) w.store_at(u, w.plus_bytes(item, 4 * kPrimVertexFirst), w.load(u, vertex_first), 4);
            } else {
                w.store_at(put.elem, to, val, put.elem == v4f || put.elem == v4u ? 16 : 4);
            }
        });
        w.end();
    }

    spv = together(
        m, work,
        [&](const Module::In& in, std::vector<uint32_t>& to) {
            const auto call = [&](const std::vector<uint32_t>& rest) {
                std::vector<uint32_t> line{m.t_void(), m.fresh()};
                line.insert(line.end(), rest.begin(), rest.end());
                Module::put(to, kOpFunctionCall, line);
                return true;
            };
            if (in.op == kOpSetMeshOutputs) return call({announce, m.arg(in, 0), m.arg(in, 1)});
            if (in.op == kOpAccessChain || in.op == kOpInBoundsAccessChain) {
                if (stores.count(m.arg(in, 1))) return true;
                if (!payload_pointers.count(m.arg(in, 1))) return false;
                payload_pointer(m, to, m.arg(in, 3), payload_words, payload_base, m.arg(in, 1));
                return true;
            }
            if (in.op == kOpLoad && payload_pointers.count(m.arg(in, 2))) {
                Module::put(to, kOpLoad, {m.arg(in, 0), m.arg(in, 1), m.arg(in, 2), 2 /* Aligned */, 4});
                return true;
            }
            if (in.op == kOpLoad && instead.count(m.arg(in, 2))) {
                Module::put(to, kOpLoad, {m.arg(in, 0), m.arg(in, 1), instead[m.arg(in, 2)]});
                return true;
            }
            if (in.op != kOpStore) return false;
            const auto s = stores.find(m.arg(in, 0));
            if (s == stores.end()) return false;
            const Put& put = puts[{s->second.var, s->second.path.size()}];
            if (!put.fn) return true;  // left out
            std::vector<uint32_t> line{put.fn};
            line.insert(line.end(), s->second.path.begin(), s->second.path.end());
            line.push_back(m.arg(in, 1));
            return call(line);
        },
        [&](const Module::In& in) {
            if (is_mesh_extension(m, in)) return false;
            if (in.op == kOpCapability && m.arg(in, 0) == 32 /* ClipDistance */) return false;
            if (in.op == kOpExecutionMode) {  // OutputVertices, OutputPoints, OutputLinesEXT, OutputPrimitivesEXT, OutputTrianglesEXT
                const uint32_t mode = m.arg(in, 1);
                return mode != 26 && mode != 27 && mode != 5269 && mode != 5270 && mode != 5298;
            }
            if ((in.op == kOpDecorate || in.op == kOpName || in.op == kOpVariable) && gone.count(m.arg(in, in.op == kOpVariable ? 1 : 0))) return false;
            if (in.op == kOpTypePointer && m.arg(in, 1) == kTaskPayload) return false;
            return true;
        },
        gone);
    out.threadgroup_words = 3;
    return out;
}

// The vertex function of the draw. Without MeshLayout::pulls(): attribute k is 16 bytes at 16 * k of a vertex (mesh_attributes).
inline std::vector<uint32_t> mesh_vertex_function(const MeshLayout& l) {
    using namespace mesh_compute_detail;
    Module m;
    m.bound = 1;
    m.entry = m.fresh();
    const uint32_t u = m.t_u32(), f = m.t_f32(), v4f = m.t_vec(f, 4), v4u = m.t_vec(u, 4);
    std::vector<uint32_t> decorations;
    const auto decorated = [&](uint32_t storage, uint32_t t, uint32_t what, uint32_t number) {
        const uint32_t v = m.variable(storage, t);
        Module::put(decorations, kOpDecorate, {v, what, number});
        return v;
    };
    constexpr uint32_t kBuiltIn = 11, kLocation = 30, kFlat = 14;
    const uint32_t position = decorated(kOutput, v4f, kBuiltIn, kBiPosition);
    Module::put(decorations, kOpDecorate, {position, 18 /* Invariant */});
    Writer w(m);
    struct Lane {
        uint32_t var, t, value;
    };
    std::vector<Lane> lanes;
    uint32_t clip_var = 0, size_var = 0;
    if (l.clip) clip_var = decorated(kOutput, m.type(kOpTypeArray, {f, m.word(l.clip)}), kBuiltIn, kBiClip);
    if (l.corners == 1) size_var = decorated(kOutput, f, kBuiltIn, kBiPointSize);
    const auto varying = [&](const MeshLayout::Out& o) {
        const uint32_t v = decorated(kOutput, o.integer ? v4u : v4f, kLocation, o.location);
        if (o.integer) Module::put(decorations, kOpDecorate, {v, kFlat});
        return v;
    };
    std::vector<uint32_t> attributes, inputs;
    const uint32_t units = l.vertex_units();
    if (!l.pulls()) {
        for (uint32_t k = 0; k < units; ++k) {
            const bool integer = k >= 1 && k - 1 < l.vertex.size() && l.vertex[k - 1].integer;
            inputs.push_back(decorated(kInput, integer ? v4u : v4f, kLocation, k));
        }
    }
    uint32_t vertex_index = 0, pc = 0;
    if (l.pulls()) {
        vertex_index = decorated(kInput, u, kBuiltIn, kBiVertexIndex);
        const uint32_t wide = m.t_u64(), block = m.fresh();
        Module::put(m.globals, 30 /* OpTypeStruct */, {block, wide});
        Module::put(decorations, kOpDecorate, {block, 2 /* Block */});
        Module::put(decorations, 72 /* OpMemberDecorate */, {block, 0, 35 /* Offset */, kMeshVertexHeadMember * 8});
        pc = m.variable(kPushConstant, block);
    }
    w.begin(m.entry, {}, nullptr);
    const auto finish = [&](const auto& attribute) {  // attribute(k, integer): 16 bytes at 16 * k of the vertex
        w.store(position, attribute(0u, false));
        uint32_t k = 1;
        for (const auto& o : l.vertex) w.store(varying(o), attribute(k++, o.integer));
        for (uint32_t c = 0; c < l.clip; ++c) {
            const uint32_t four = c % 4 == 0 ? attribute(k++, false) : attributes.back();
            if (c % 4 == 0) attributes.push_back(four);
            w.store(w.op(kOpAccessChain, m.t_ptr(kOutput, f), {clip_var, m.word(c)}), w.op(kOpCompositeExtract, f, {four, c % 4}));
        }
        if (size_var) w.store(size_var, l.point_size ? w.op(kOpCompositeExtract, f, {attribute(k, false), 0}) : m.real(0x3F800000));
    };
    if (!l.pulls()) {
        finish([&](uint32_t k, bool integer) { return w.load(integer ? v4u : v4f, inputs[k]); });
    } else {
        // Number 0 is no primitive: a corner of one that is not to be seen.
        const uint32_t t_bool = m.t_bool(), wide = m.t_u64(), id = w.load(u, vertex_index), yes = m.fresh(), nothing = m.fresh(), end = m.fresh();
        std::vector<uint32_t> prim_outs;
        const uint32_t layer = l.layer ? decorated(kOutput, u, kBuiltIn, kBiLayer) : 0;
        const uint32_t viewport = l.viewport ? decorated(kOutput, u, kBuiltIn, kBiViewport) : 0;
        const uint32_t number = l.primitive_id ? decorated(kOutput, u, kLocation, l.primitive_id_location) : 0;
        if (number) Module::put(decorations, kOpDecorate, {number, kFlat});
        const uint32_t seen = w.op(kOpINotEqual, t_bool, {id, m.word(0)});
        w.raw(kOpSelectionMerge, {end, 0});
        w.raw(kOpBranchConditional, {seen, yes, nothing});
        w.label(yes);
        const uint32_t head = head_address(m, w, pc, 0), arena = w.load_at(wide, head, 16);
        const uint32_t prim = w.op(kOpShiftRightLogical, u, {id, m.word(2)}), corner = w.op(kOpBitwiseAnd, u, {id, m.word(3)});
        const uint32_t at = w.plus_units(arena, w.mul(prim, m.word(l.prim_units())));
        const uint32_t words = w.load_at(v4u, at, 16), more = w.load_at(v4u, w.plus_bytes(at, 16), 16);
        const uint32_t local = w.op(kOpBitwiseAnd, u, {w.op(kOpShiftRightLogical, u, {w.part(words, kPrimCorners), w.mul(corner, m.word(8))}), m.word(0xFF)});
        const uint32_t vertex = w.add(w.part(more, kPrimVertexFirst - 4), local);
        const uint32_t from = w.plus_units(arena, w.mul(vertex, m.word(units)));
        finish([&](uint32_t k, bool integer) { return w.load_at(integer ? v4u : v4f, w.plus_bytes(from, 16 * k), 16); });
        for (size_t k = 0; k < l.primitive.size(); ++k) {
            const auto& o = l.primitive[k];
            const uint32_t v = decorated(kOutput, o.integer ? v4u : v4f, kLocation, o.location);
            Module::put(decorations, kOpDecorate, {v, kFlat});
            prim_outs.push_back(v);
            w.store(v, w.load_at(o.integer ? v4u : v4f, w.plus_bytes(at, 32 + 16 * static_cast<uint32_t>(k)), 16));
        }
        if (layer) w.store(layer, w.part(words, kPrimLayer));
        if (viewport) w.store(viewport, w.part(words, kPrimViewport));
        if (number) w.store(number, w.part(more, kPrimId - 4));
        w.branch(end);
        w.label(nothing);
        w.store(position, [&] {
            const uint32_t out = m.real(0x41000000 /* 8 */), one = m.real(0x3F800000), v = m.fresh();
            Module::put(m.globals, kOpConstantComposite, {v4f, v, out, out, out, one});
            return v;
        }());
        w.branch(end);
        w.label(end);
    }
    w.end();

    std::vector<uint32_t> to{0x07230203, 0x00010500, 0, m.bound, 0};
    const auto line = [&](uint32_t op, const std::vector<uint32_t>& rest) { Module::put(to, op, rest); };
    line(kOpCapability, {1 /* Shader */});
    if (l.clip) line(kOpCapability, {32 /* ClipDistance */});
    if (l.pulls()) {
        line(kOpCapability, {11 /* Int64 */});
        line(kOpCapability, {5347 /* PhysicalStorageBufferAddresses */});
        if (l.layer) line(kOpCapability, {69 /* ShaderLayer */});
        if (l.viewport) line(kOpCapability, {70 /* ShaderViewportIndex */});
    }
    line(14 /* OpMemoryModel */, {l.pulls() ? 5348u : 0u, 1 /* GLSL450 */});
    std::vector<uint32_t> entry{0 /* Vertex */, m.entry, 0x6E69616D /* "main" */, 0};
    entry.insert(entry.end(), m.iface.begin(), m.iface.end());
    line(kOpEntryPoint, entry);
    to.insert(to.end(), decorations.begin(), decorations.end());
    to.insert(to.end(), m.globals.begin(), m.globals.end());
    to.insert(to.end(), m.functions.begin(), m.functions.end());
    return to;
}

// What the fragment function behind a layout that pulls() has to be told instead of PerPrimitiveEXT: its inputs with one value
// for a primitive are the same at all corners, and [[primitive_id]], which Vulkan would count itself, comes at a Location.
inline uint32_t flatten_primitive_inputs(std::vector<uint32_t>& spv, const MeshLayout& l) {
    using namespace mesh_compute_detail;
    Module m;
    if (!l.pulls() || !m.read(spv)) return 0;
    std::unordered_set<uint32_t> wanted, plain;
    for (const auto& [id, v] : m.vars) {
        if (v.storage != kInput) continue;
        const auto loc = m.location.find(id);
        for (const auto& o : l.primitive) {
            if (loc != m.location.end() && loc->second == o.location) wanted.insert(id);
        }
        const auto b = m.builtin.find(id);
        if (l.primitive_id && b != m.builtin.end() && b->second == kBiPrimitiveId) wanted.insert(id);
    }
    std::vector<uint32_t> out(m.words.begin(), m.words.begin() + 5);
    for (size_t k = 0; k < m.ins.size(); ++k) {
        const auto& in = m.ins[k];
        if (k == m.first_type) {
            for (const uint32_t v : wanted) Module::put(out, kOpDecorate, {v, 14 /* Flat */});
        }
        if (in.op == kOpDecorate && wanted.count(m.arg(in, 0))) {
            const uint32_t what = m.arg(in, 1);
            if (what == 13 || what == 14 || what == 16 || what == 17) continue;  // NoPerspective, Flat, Centroid, Sample
            if (what == 11 /* BuiltIn */) {
                Module::put(out, kOpDecorate, {m.arg(in, 0), 30 /* Location */, l.primitive_id_location});
                continue;
            }
        }
        out.insert(out.end(), &m.words[in.at], &m.words[in.at] + in.wc);
    }
    if (!wanted.empty()) spv = std::move(out);
    return static_cast<uint32_t>(wanted.size());
}

}  // namespace machlator::gfx::metal
