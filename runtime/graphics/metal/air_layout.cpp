// Memory layout of AIR types (air_module.hpp).
//
// Memory layout of AIR types: LLVM DataLayout of the AIR target, "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-
// i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-
// v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32" (every module of both game caches):
//   * scalars and pointers: aligned to their size (i1 = 1 byte); a vector to its store size (bits of all lanes) rounded
//     up to a power of two (that is what every v<N> entry says; <3 x float> = 16 bytes). An i1 lane counts as a byte:
//     Metal's bool3 takes 4 bytes; Apple's compiler writes <3 x i8> for it in memory, only msl_to_air has <3 x i1> there;
//   * an array: aligned like its element, count * the element's alloc size;
//   * a struct: aligned to its most aligned field (packed: 1), fields at offsets aligned to their own alignment,
//     size rounded up to the struct's alignment.
// The alloc size (store size rounded up to the alignment) is the stride of a GEP index. Until shader cache v43 a
// field was aligned to its own SIZE capped at 16, which put arrays and nested structs at wrong offsets: every ray
// generation kernel read IRDispatchRaysArgument (hit group table, dispatch size, resource heaps) past the miss table
// from the wrong place (tests/test_shaders/gep_layout_diff.cpp; no vertex / fragment / plain compute GEP changed).
// Split out of air_to_spirv.cpp in 0.1.231 (docs/runtime-audit.md, phase 5, S16).

#include "air_module.hpp"

#include <algorithm>

namespace machlator::gfx::metal::air {

namespace {

uint64_t air_pow2_ceil(uint64_t v) {
    uint64_t p = 1;
    while (p < v) p <<= 1;
    return p;
}

// Store size in bits of a scalar / pointer type (0 for other kinds).
uint64_t air_scalar_bits(const AirModule& mod, uint32_t tid) {
    if (tid >= mod.types.size()) return 32;
    const auto& t = mod.types[tid];
    switch (t.kind) {
        case AirType::Bool: return 1;
        case AirType::Int: return t.bits;
        case AirType::Half: return 16;
        case AirType::Float: return 32;
        case AirType::Double: return 64;
        case AirType::Pointer: return 64;
        default: return 0;
    }
}

uint64_t air_vector_bits(const AirModule& mod, const AirType& t) {
    return std::max<uint64_t>(8, air_scalar_bits(mod, t.elems.empty() ? 0 : t.elems[0])) * t.count;
}

uint64_t align_of_type(const AirModule& mod, uint32_t tid, int depth);
uint64_t size_of_type(const AirModule& mod, uint32_t tid, int depth);

// The kept answer for a type, or `work_out`'s. Half of all the work of finding constant reads was the same few types walked
// again and again (2026-12-25: 3.5 million calls for 496 functions).
template <typename F>
uint64_t kept(const AirModule& mod, std::vector<uint32_t>& answers, uint32_t tid, int depth, F work_out) {
    if (!mod.layouts.on) return work_out(mod, tid, depth);
    if (answers.size() < mod.types.size()) answers.resize(mod.types.size(), 0);
    if (answers[tid] != 0) return answers[tid];
    const uint64_t v = work_out(mod, tid, depth);
    // Deep inside another type the answer may be cut short (the limit on the depth): only what was asked for itself is kept.
    if (depth == 0 && v < UINT32_MAX) answers[tid] = static_cast<uint32_t>(v);
    return v;
}

}  // namespace

// ABI alignment in bytes.
uint64_t air_type_align(const AirModule& mod, uint32_t tid, int depth) {
    if (tid >= mod.types.size() || depth > 32) return 4;
    return kept(mod, mod.layouts.align, tid, depth, align_of_type);
}

// Alloc size in bytes (GEP stride, PhysicalStorageBuffer offsets).
uint64_t air_type_byte_size(const AirModule& mod, uint32_t tid, int depth) {
    if (tid >= mod.types.size() || depth > 32) return 4;
    return kept(mod, mod.layouts.size, tid, depth, size_of_type);
}

namespace {

uint64_t align_of_type(const AirModule& mod, uint32_t tid, int depth) {
    const auto& t = mod.types[tid];
    switch (t.kind) {
        case AirType::Bool:
        case AirType::Int:
        case AirType::Half:
        case AirType::Float:
        case AirType::Double:
        case AirType::Pointer:
            return air_pow2_ceil(std::max<uint64_t>(1, (air_scalar_bits(mod, tid) + 7) / 8));
        case AirType::Vector: {
            const uint64_t bits = air_vector_bits(mod, t);
            return air_pow2_ceil(std::max<uint64_t>(1, (bits + 7) / 8));
        }
        case AirType::Array: return air_type_align(mod, t.elems.empty() ? 0 : t.elems[0], depth + 1);
        case AirType::Struct: {
            uint64_t a = 1;
            if (!t.packed) {
                for (uint32_t f : t.elems) a = std::max(a, air_type_align(mod, f, depth + 1));
            }
            return a;
        }
        default: return 8;
    }
}

uint64_t size_of_type(const AirModule& mod, uint32_t tid, int depth) {
    const auto& t = mod.types[tid];
    const auto round_up = [](uint64_t v, uint64_t a) { return (v + a - 1) / a * a; };
    switch (t.kind) {
        case AirType::Bool:
        case AirType::Int:
        case AirType::Half:
        case AirType::Float:
        case AirType::Double:
        case AirType::Pointer:
            return round_up(std::max<uint64_t>(1, (air_scalar_bits(mod, tid) + 7) / 8), air_type_align(mod, tid));
        case AirType::Vector: {
            const uint64_t bits = air_vector_bits(mod, t);
            return round_up(std::max<uint64_t>(1, (bits + 7) / 8), air_type_align(mod, tid));
        }
        case AirType::Array: return air_type_byte_size(mod, t.elems.empty() ? 0 : t.elems[0], depth + 1) * t.count;
        case AirType::Struct: {
            uint64_t off = 0;
            for (uint32_t f : t.elems) {
                off = round_up(off, t.packed ? 1 : air_type_align(mod, f, depth + 1));
                off += air_type_byte_size(mod, f, depth + 1);
            }
            return round_up(off, air_type_align(mod, tid, depth));
        }
        default: return 8;
    }
}

}  // namespace

uint64_t air_struct_field_offset(const AirModule& mod, uint32_t tid, uint32_t field_idx) {
    if (tid >= mod.types.size()) return 0;
    const auto& t = mod.types[tid];
    if (t.kind != AirType::Struct) return 0;
    uint64_t off = 0;
    for (uint32_t i = 0; i < t.elems.size() && i <= field_idx; ++i) {
        const uint64_t fa = t.packed ? 1 : air_type_align(mod, t.elems[i]);
        off = (off + fa - 1) / fa * fa;
        if (i == field_idx) return off;
        off += air_type_byte_size(mod, t.elems[i]);
    }
    return off;
}

}  // namespace machlator::gfx::metal::air
