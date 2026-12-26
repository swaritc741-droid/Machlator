// Arithmetic, comparisons, casts, vector and aggregate operations.
//
// BINOP, UNOP, FREEZE, CAST, CMP2, SELECT, SHUFFLEVEC, EXTRACT / INSERT ELT / VAL.
// Part of the AIR -> SPIR-V lowering (class air::AirLowering, air_lower.hpp), split out of the former
// lower_air_bitcode_to_spirv function in 0.1.231 (docs/runtime-audit.md, phase 5, S16).

#include "air_lower.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>

#include "../../core/logger.hpp"

namespace machlator::gfx::metal::air {

// LLVM makes integers of widths no machine has: i33 for the sum a loop adds up to, i2 and i7 for bits of a word. Such a value
// lies in the next larger SPIR-V integer with zeros above it: whatever may leave something there clears it, and an
// operation that looks at the sign first repeats it through the bits above.
//
// The width of the integer or vector of integers `air_type`, 0 for the usual ones and other types.
uint32_t AirLowering::odd_width(uint32_t air_type) const {
    if (air_type >= mod.types.size()) return 0;
    const AirType* t = &mod.types[air_type];
    if (t->kind == AirType::Vector && !t->elems.empty() && t->elems[0] < mod.types.size()) t = &mod.types[t->elems[0]];
    if (t->kind != AirType::Int || t->bits < 2 || t->bits >= 64 || t->bits == 8 || t->bits == 16 || t->bits == 32) return 0;
    return t->bits;
}

// `v` as a constant of an integer type (every lane of a vector), without the bits past its width.
uint32_t AirLowering::int_const(uint32_t air_type, uint64_t v) {
    const AirType& t = mod.types[air_type];
    const bool vec = t.kind == AirType::Vector && !t.elems.empty() && t.elems[0] < mod.types.size();
    const uint32_t bits = vec ? mod.types[t.elems[0]].bits : t.bits;
    if (bits < 64) v &= (uint64_t{1} << bits) - 1;
    const uint32_t c = bits <= 8    ? spv.const_u8(static_cast<uint8_t>(v))
                       : bits <= 16 ? spv.const_u16(static_cast<uint16_t>(v))
                       : bits <= 32 ? spv.const_u32(static_cast<uint32_t>(v))
                                    : spv.const_u64(v);
    return vec ? spv.const_composite(map_type(air_type), std::vector<uint32_t>(std::max(2u, t.count), c)) : c;
}

uint32_t AirLowering::clear_above(uint32_t v, uint32_t air_type) {
    if (odd_width(air_type) == 0) return v;
    const uint32_t rt = map_type(air_type), mask = int_const(air_type, ~uint64_t{0}), r = spv.alloc_id();
    spv.emit_op(199 /* OpBitwiseAnd */, {rt, r, v, mask});
    return r;
}

uint32_t AirLowering::extend_sign(uint32_t v, uint32_t air_type) {
    const uint32_t bits = odd_width(air_type);
    if (bits == 0) return v;
    const uint32_t rt = map_type(air_type);
    // As numbers of the whole type: int_const would cut a shift of 24 down to the width of an i4.
    const uint32_t whole = bits <= 8 ? 8 : bits <= 16 ? 16 : bits <= 32 ? 32 : 64, by = whole - bits;
    const uint32_t c = whole == 8 ? spv.const_u8(static_cast<uint8_t>(by)) : whole == 16 ? spv.const_u16(static_cast<uint16_t>(by))
                       : whole == 32 ? spv.const_u32(by) : spv.const_u64(by);
    const AirType& t = mod.types[air_type];
    const uint32_t n = t.kind == AirType::Vector
                           ? spv.const_composite(rt, std::vector<uint32_t>(std::max(2u, t.count), c)) : c;
    const uint32_t up = spv.alloc_id(), r = spv.alloc_id();
    spv.emit_op(196 /* OpShiftLeftLogical */, {rt, up, v, n});
    spv.emit_op(195 /* OpShiftRightArithmetic */, {rt, r, up, n});
    return r;
}

void AirLowering::lower_binop(const AirInst& inst) {
    if (inst.args.size() < 2) return;
    uint32_t a = get_val(inst.args[0]);
    uint32_t b = get_val(inst.args[1]);
    uint32_t a_spv = mod.values[inst.args[0]].spv_type ? mod.values[inst.args[0]].spv_type : map_type(mod.values[inst.args[0]].type_id);
    uint32_t b_spv = mod.values[inst.args[1]].spv_type ? mod.values[inst.args[1]].spv_type : map_type(mod.values[inst.args[1]].type_id);
    auto is_bool_spv = [&](uint32_t sid) {
        return sid == t_bool || sid == spv.type_vector(t_bool, 2) ||
               sid == spv.type_vector(t_bool, 3) || sid == spv.type_vector(t_bool, 4);
    };
    if (is_bool_spv(a_spv) || is_bool_spv(b_spv)) {
        // i1 arithmetic is modulo 2: add / sub / xor = !=, mul / and = &&, or = ||. A nonzero i1 divisor
        // and an in-range i1 shift amount can only be 1 / 0, so udiv / sdiv / shl / lshr / ashr give the
        // first operand and urem / srem give false (anything else is poison in LLVM). Until cache v43
        // every operator except and / or became !=.
        uint32_t bool_rt = is_bool_spv(a_spv) ? a_spv : b_spv;
        uint16_t lop = 0;
        uint32_t res = 0;
        switch (inst.op_kind) {
            case 0: case 1: case 12: lop = 165 /* OpLogicalNotEqual */; break;  // ADD, SUB, XOR
            case 2: case 10: lop = 167 /* OpLogicalAnd */; break;               // MUL, AND
            case 11: lop = 166 /* OpLogicalOr */; break;                        // OR
            case 3: case 4: case 7: case 8: case 9:                             // UDIV SDIV SHL LSHR ASHR
                if (a_spv == bool_rt) res = a;
                break;
            case 5: case 6: res = spv.const_null(bool_rt); break;               // UREM, SREM
            default: break;
        }
        if (lop != 0) {
            res = spv.alloc_id();
            spv.emit_op(lop, {bool_rt, res, a, b});
        }
        if (res == 0) {
            fail_reason = "Unsupported binary operator " + std::to_string(inst.op_kind) + " on i1 operands";
            return;
        }
        mod.values[inst.val_idx].spv_id = res;
        mod.values[inst.val_idx].spv_type = bool_rt;
        return;
    }
    uint32_t rt = map_type(inst.explicit_type);
    bool is_fp = inst.explicit_type < mod.types.size() &&
                 (mod.types[inst.explicit_type].kind == AirType::Float ||
                  mod.types[inst.explicit_type].kind == AirType::Half ||
                  (mod.types[inst.explicit_type].kind == AirType::Vector &&
                   !mod.types[inst.explicit_type].elems.empty() &&
                   (mod.types[mod.types[inst.explicit_type].elems[0]].kind == AirType::Float ||
                    mod.types[mod.types[inst.explicit_type].elems[0]].kind == AirType::Half)));
    if (is_fp == false && (inst.op_kind == 3 || inst.op_kind == 4) && inst.args.size() >= 2 &&
        inst.args[1] < mod.values.size() && mod.values[inst.args[1]].kind == AirValue::Const &&
        mod.values[inst.args[1]].ce_rec_code == 0 && mod.values[inst.args[1]].elems.empty() &&
        !mod.values[inst.args[1]].is_undef) {
        // Algebraic fold: `(x * C) / C -> x` for a non-zero integer constant C (Unity HLSLcc instanced shaders emit
        // `u_xlati0 = u_xlati0 * 6; ... arr[u_xlati0 / 6]`, which otherwise compiles to a ~20-instruction software
        // integer divide per pixel on Adreno). Trace through direct single-block scalar alloca store->load pairs.
        const int64_t c_div = mod.values[inst.args[1]].i_val;
        if (c_div != 0 && c_div != -1) {
            auto trace_mul_c = [&](uint32_t vid) -> uint32_t {
                const AirInst* d = def_of(vid);
                if (d && d->rec_code == 20 /* LOAD */ && !d->args.empty()) {
                    const uint32_t ptr = d->args[0];
                    const uint32_t et = ptr < mod.values.size() ? mod.values[ptr].local_alloca_elem_air_type : UINT32_MAX;
                    if (alloca_vars.count(ptr) && et < mod.types.size() && mod.types[et].kind == AirType::Int) {
                        // The value of the last store to the scalar `ptr` in the load's own block before it. Any other
                        // use of `ptr` there (a call given it, a GEP or cast of it, the pointer stored somewhere) may
                        // write it unseen: then nothing is known.
                        uint32_t found = ~0u;
                        for (const AirInst& prev : mod.insts) {
                            if (&prev == d) break;
                            if (prev.bb_idx != d->bb_idx) {
                                found = ~0u;
                                continue;
                            }
                            const bool store = (prev.rec_code == 44 || prev.rec_code == 24) && prev.args.size() >= 2;
                            if (store && prev.args[0] == ptr && prev.args[1] != ptr) {
                                found = prev.args[1];
                            } else if (prev.rec_code != 20 /* LOAD */) {
                                for (uint32_t a : prev.args) {
                                    if (a == ptr) found = ~0u;
                                }
                            }
                        }
                        if (found != ~0u) d = def_of(found);
                    }
                }
                if (!d || d->rec_code != 2 /* BINOP */ || d->op_kind != 2 /* MUL */ || d->args.size() < 2) return ~0u;
                // Exact only when the product cannot wrap: nsw for sdiv, nuw for udiv (LLVM's own rule). Wrapped,
                // (x * 6) / 6 is not x (udiv of a negative x, or any x past 2^32 / 6).
                if ((d->binop_flags & (inst.op_kind == 4 /* SDIV */ ? 2u : 1u)) == 0) return ~0u;
                for (int side = 0; side < 2; ++side) {
                    const uint32_t cv = d->args[side];
                    const uint32_t xv = d->args[1 - side];
                    if (cv < mod.values.size() && mod.values[cv].kind == AirValue::Const &&
                        mod.values[cv].ce_rec_code == 0 && mod.values[cv].elems.empty() &&
                        !mod.values[cv].is_undef && mod.values[cv].i_val == c_div &&
                        xv < mod.values.size() && mod.values[xv].type_id == inst.explicit_type) {
                        return xv;
                    }
                }
                return ~0u;
            };
            const uint32_t x_vid = trace_mul_c(inst.args[0]);
            if (x_vid != ~0u && mod.values[x_vid].spv_id != 0 &&
                !(struct_spill && x_vid < spill_escapes.size() && spill_escapes[x_vid] &&
                  spill_def_bb[x_vid] != spill_cur_bb)) {
                uint32_t x = mod.values[x_vid].spv_id;
                const uint32_t x_spv = mod.values[x_vid].spv_type ? mod.values[x_vid].spv_type
                                                                  : map_type(mod.values[x_vid].type_id);
                if (x_spv == rt) {
                    mod.values[inst.val_idx].spv_id = x;
                    mod.values[inst.val_idx].spv_type = rt;
                    return;
                }
            }
        }
    }
    if (!is_fp) {
        // Same width, other signedness: a bitcast (OpUConvert between two equal widths is invalid SPIR-V). A narrower
        // operand of a signed operation (SDIV, SREM, ASHR) widens by its sign. Until 2026-12-09 every case was
        // OpUConvert.
        const bool signed_op = inst.op_kind == 4 || inst.op_kind == 6 || inst.op_kind == 9;
        const uint32_t rt_bits = spv.numeric_type_bits(rt);
        auto fit = [&](uint32_t v, uint32_t v_spv) {
            const uint32_t vb = spv.numeric_type_bits(v_spv);
            const uint16_t op = (vb != 0 && vb == rt_bits) ? 124 /* OpBitcast */
                                : signed_op               ? 114 /* OpSConvert */
                                                          : 113 /* OpUConvert */;
            uint32_t conv = spv.alloc_id();
            spv.emit_op(op, {rt, conv, v});
            return conv;
        };
        if (a_spv != rt) a = fit(a, a_spv);
        if (b_spv != rt) b = fit(b, b_spv);
        if (signed_op && odd_width(inst.explicit_type) != 0) {
            a = extend_sign(a, inst.explicit_type);
            if (inst.op_kind != 9) b = extend_sign(b, inst.explicit_type);
        }
    }
    uint16_t spv_op = 0;
    // LLVM BINOP codes: 0=ADD, 1=SUB, 2=MUL, 3=UDIV, 4=SDIV, 5=UREM, 6=SREM, 7=SHL, 8=LSHR, 9=ASHR, 10=AND, 11=OR, 12=XOR
    switch (inst.op_kind) {
        case 0: spv_op = is_fp ? 129 /* OpFAdd */ : 128 /* OpIAdd */; break;
        case 1: spv_op = is_fp ? 131 /* OpFSub */ : 130 /* OpISub */; break;
        case 2: spv_op = is_fp ? 133 /* OpFMul */ : 132 /* OpIMul */; break;
        case 3: spv_op = is_fp ? 136 /* OpFDiv */ : 134 /* OpUDiv */; break;
        case 4: spv_op = is_fp ? 136 /* OpFDiv */ : 135 /* OpSDiv */; break;
        case 5: spv_op = is_fp ? 140 /* OpFRem */ : 137 /* OpUMod */; break;
        case 6: spv_op = is_fp ? 140 /* OpFRem */ : 138 /* OpSRem */; break;
        case 7: spv_op = 196 /* OpShiftLeftLogical */; break;
        case 8: spv_op = 194 /* OpShiftRightLogical */; break;
        case 9: spv_op = 195 /* OpShiftRightArithmetic */; break;
        case 10: spv_op = 199 /* OpBitwiseAnd */; break;
        case 11: spv_op = 197 /* OpBitwiseOr */; break;
        case 12: spv_op = 198 /* OpBitwiseXor */; break;
        default: fail_reason = "Unsupported BINOP " + std::to_string(inst.op_kind); break;
    }
    if (spv_op) {
        if (inst.op_kind >= 7 && inst.op_kind <= 12 && is_fp) {
            // LLVM can apply bitwise ops (or/and/xor) to float bit patterns; bitcast via matching int type.
            uint32_t int_rt = t_u32;
            if (inst.explicit_type < mod.types.size()) {
                const auto& at = mod.types[inst.explicit_type];
                if (at.kind == AirType::Half) int_rt = spv.type_int(16, 0);
                else if (at.kind == AirType::Vector) {
                    uint32_t eb = (!at.elems.empty() && at.elems[0] < mod.types.size() &&
                                   mod.types[at.elems[0]].kind == AirType::Half) ? 16u : 32u;
                    int_rt = spv.type_vector(spv.type_int(eb, 0), std::max(2u, at.count));
                }
            }
            uint32_t ia = spv.alloc_id(), ib = spv.alloc_id(), ires = spv.alloc_id(), res = spv.alloc_id();
            spv.emit_op(124 /* OpBitcast */, {int_rt, ia, a});
            spv.emit_op(124 /* OpBitcast */, {int_rt, ib, b});
            spv.emit_op(spv_op, {int_rt, ires, ia, ib});
            spv.emit_op(124 /* OpBitcast */, {rt, res, ires});
            mod.values[inst.val_idx].spv_id = res;
            mod.values[inst.val_idx].spv_type = rt;
        } else {
            uint32_t res = spv.alloc_id();
            spv.emit_op(spv_op, {rt, res, a, b});
            // What two clean operands may leave above an odd width.
            const uint32_t k = inst.op_kind;
            if (k <= 2 || k == 4 || k == 6 || k == 7 || k == 9) res = clear_above(res, inst.explicit_type);
            mod.values[inst.val_idx].spv_id = res;
            mod.values[inst.val_idx].spv_type = rt;
        }
    }
}

void AirLowering::lower_unop(const AirInst& inst) {
    if (inst.args.empty()) return;
    if (inst.op_kind != 0 /* fneg */) {
        fail_reason = "Unsupported unary opcode " + std::to_string(inst.op_kind);
        return;
    }
    uint32_t a = get_val(inst.args[0]);
    uint32_t rt = map_type(inst.explicit_type);
    uint32_t res = spv.alloc_id();
    spv.emit_op(127 /* OpFNegate */, {rt, res, a});
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
}

void AirLowering::lower_freeze(const AirInst& inst) {
    if (inst.args.empty()) return;
    uint32_t fsrc = inst.args[0];
    mod.values[inst.val_idx].spv_id = get_val(fsrc);
    mod.values[inst.val_idx].spv_type = mod.values[fsrc].spv_type
                                            ? mod.values[fsrc].spv_type
                                            : map_type(inst.explicit_type);
    mod.values[inst.val_idx].is_physical_ptr = mod.values[fsrc].is_physical_ptr;
    if (mod.values[fsrc].guarded_spv_id != 0 &&
        !(struct_spill && fsrc < spill_escapes.size() && spill_escapes[fsrc] &&
          spill_def_bb[fsrc] != spill_cur_bb)) {
        copy_guard(mod.values[inst.val_idx], mod.values[fsrc]);
    }
}

void AirLowering::lower_shufflevector(const AirInst& inst) {
    if (inst.args.size() < 3) return;
    const auto& mask = mod.values[inst.args[2]];
    std::vector<uint32_t> comps;
    uint32_t n = (mask.type_id < mod.types.size()) ? mod.types[mask.type_id].count : 0;
    for (uint32_t k = 0; k < n; ++k) {
        uint32_t c = 0xFFFFFFFFu;  // undef lane
        if (mask.is_null) {
            c = 0;
        } else if (!mask.data_words.empty() && k < mask.data_words.size()) {
            c = static_cast<uint32_t>(mask.data_words[k]);
        } else if (!mask.elems.empty() && k < mask.elems.size() && mask.elems[k] < mod.values.size()) {
            const auto& ev = mod.values[mask.elems[k]];
            if (!ev.is_undef) c = static_cast<uint32_t>(ev.u_val);
        }
        comps.push_back(c);
    }
    if (comps.empty() || mask.kind != AirValue::Const) {
        fail_reason = "Unsupported shufflevector mask";
        return;
    }
    // A <1 x T> result is a 2-component vector in SPIR-V (map_type: vectors have at least 2 lanes), so the shuffle needs
    // as many components: the extra one is undefined (0xFFFFFFFF) and never read.
    while (comps.size() < 2) comps.push_back(0xFFFFFFFFu);
    {
        // The same for <1 x T> inputs: LLVM numbers the second input's lanes from 1, SPIR-V from 2.
        const uint32_t in_t = mod.values[inst.args[0]].type_id;
        if (in_t < mod.types.size() && mod.types[in_t].kind == AirType::Vector && mod.types[in_t].count == 1) {
            for (uint32_t& c : comps) {
                if (c != 0xFFFFFFFFu && c >= 1) c += 1;
            }
        }
    }
    uint32_t rt = map_type(inst.explicit_type);
    uint32_t res = spv.alloc_id();
    Words ops_sh{rt, res, get_val(inst.args[0]), get_val(inst.args[1])};
    ops_sh.insert(ops_sh.end(), comps.begin(), comps.end());
    spv.emit_op(79 /* OpVectorShuffle */, ops_sh);
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
}

void AirLowering::lower_cast(const AirInst& inst) {
    if (inst.args.empty()) return;
    uint32_t src_vi = inst.args[0];
    uint32_t a = get_val(src_vi);
    uint32_t rt = map_type(inst.explicit_type);
    uint32_t src_spv = mod.values[src_vi].spv_type ? mod.values[src_vi].spv_type : map_type(mod.values[src_vi].type_id);
    uint32_t res = a;
    // Lane count and lane width of an AIR scalar / vector type (bits 0 when unknown).
    auto lanes_bits = [&](uint32_t air_t, uint32_t& lanes, uint32_t& bits) {
        lanes = 1;
        bits = 0;
        if (air_t >= mod.types.size()) return;
        const AirType& t = mod.types[air_t];
        if (t.kind == AirType::Vector && !t.elems.empty() && t.elems[0] < mod.types.size()) {
            lanes = t.count;
            bits = mod.types[t.elems[0]].bits;
        } else {
            bits = t.bits;
        }
    };
    // Integer constant `v` of SPIR-V type `ty` (lanes x bits), splat for vectors.
    auto int_splat = [&](uint32_t ty, uint32_t lanes, uint32_t bits, uint64_t v) -> uint32_t {
        if (bits > 1 && bits < 64) v &= (uint64_t{1} << bits) - 1;
        const uint32_t s = bits > 32 ? spv.const_u64(v)
                           : bits > 16 || bits < 2 ? spv.const_u32(static_cast<uint32_t>(v))
                           : bits > 8 ? spv.const_u16(static_cast<uint16_t>(v))
                                      : spv.const_u8(static_cast<uint8_t>(v));
        return lanes > 1 ? spv.const_composite(ty, std::vector<uint32_t>(lanes, s)) : s;
    };
    uint32_t dst_lanes = 1, dst_bits = 0;
    lanes_bits(inst.explicit_type, dst_lanes, dst_bits);
    if (inst.op_kind <= 6) {
        uint32_t sl = 1, sb = 0;
        lanes_bits(mod.values[src_vi].type_id, sl, sb);
        if (dst_bits > 64 || sb > 64) {  // both ends would be cut to 64 bits
            fail_reason = "An integer of " + std::to_string(std::max(dst_bits, sb)) + " bits";
            return;
        }
        if (inst.op_kind == 2 /* SEXT */ || inst.op_kind == 6 /* SITOFP */) a = res = extend_sign(a, mod.values[src_vi].type_id);
    }
    // LLVM CAST codes: 0=TRUNC, 1=ZEXT, 2=SEXT, 3=FPTOUI, 4=FPTOSI, 5=UITOFP, 6=SITOFP, 7=FPTRUNC, 8=FPEXT, 9=PTRTOINT, 10=INTTOPTR, 11=BITCAST
    switch (inst.op_kind) {
        case 0: /* TRUNC */ {
            if (dst_bits == 1) {
                // trunc to i1 / <N x i1> keeps bit 0: (x & 1) != 0. Until cache v43 it was x != 0, and a
                // vector truncation was an (invalid) OpUConvert to bool.
                if (src_spv != rt) {
                    uint32_t src_lanes = 1, src_bits = 0;
                    lanes_bits(mod.values[src_vi].type_id, src_lanes, src_bits);
                    if (src_bits < 2 || src_bits > 64 || src_lanes != dst_lanes) {
                        fail_reason = "Unsupported truncation to i1 (source " + std::to_string(src_lanes) +
                                      " x " + std::to_string(src_bits) + " bits)";
                        break;
                    }
                    const uint32_t low = spv.alloc_id();
                    spv.emit_op(199 /* OpBitwiseAnd */,
                                {src_spv, low, a, int_splat(src_spv, src_lanes, src_bits, 1)});
                    res = spv.alloc_id();
                    spv.emit_op(171 /* OpINotEqual */, {rt, res, low, spv.const_null(src_spv)});
                }
            } else if (src_spv != rt) {
                res = spv.alloc_id();
                spv.emit_op(113 /* OpUConvert */, {rt, res, a});
            }
            break;
        }
        case 1: /* ZEXT */ {
            uint32_t src_t = mod.values[src_vi].type_id;
            bool is_bool_src = (src_spv == t_bool) ||
                               (src_t < mod.types.size() && (mod.types[src_t].kind == AirType::Bool || mod.types[src_t].bits == 1)) || air_is_bool(src_t);
            if (is_bool_src) {
                if (rt != src_spv) {
                    // Lane-wise for <N x i1> (until cache v43 the constants were scalars there).
                    res = spv.alloc_id();
                    uint32_t c1 = int_splat(rt, dst_lanes, dst_bits, 1);
                    uint32_t c0 = spv.const_null(rt);
                    spv.emit_op(169 /* OpSelect */, {rt, res, a, c1, c0});
                }
            } else if (src_spv != rt) {
                res = spv.alloc_id();
                spv.emit_op(113 /* OpUConvert */, {rt, res, a});
            }
            break;
        }
        case 2: /* SEXT */ {
            uint32_t src_t = mod.values[src_vi].type_id;
            bool is_bool_src = (src_spv == t_bool) ||
                               (src_t < mod.types.size() && (mod.types[src_t].kind == AirType::Bool || mod.types[src_t].bits == 1)) || air_is_bool(src_t);
            if (is_bool_src) {
                if (rt != src_spv) {
                    res = spv.alloc_id();
                    uint32_t cm1 = int_splat(rt, dst_lanes, dst_bits, ~0ULL);
                    uint32_t c0 = spv.const_null(rt);
                    spv.emit_op(169 /* OpSelect */, {rt, res, a, cm1, c0});
                }
            } else if (src_spv != rt) {
                res = spv.alloc_id();
                spv.emit_op(114 /* OpSConvert */, {rt, res, a});
            }
            break;
        }
        case 3: /* FPTOUI */
        case 4: /* FPTOSI */
            if (dst_bits == 1) {
                // To i1 / <N x i1>: the integer part is 0 or 1 (-1 signed), anything else is undefined in LLVM. Until cache
                // v68 an OpConvertFToU to OpTypeBool, which is not valid: Turnip has no f2u1 and crashed compiling it
                // (Baldur's Gate 3, material switches kept as floats).
                const uint32_t src_t = mod.values[src_vi].type_id;
                const auto splat = [&](float v) -> uint32_t {
                    if (dst_lanes > 1) return float_splat(src_t, v);
                    if (src_spv == t_f32) return spv.const_f32(v);
                    const uint32_t c = spv.alloc_id();
                    spv.emit_op(115 /* OpFConvert */, {src_spv, c, spv.const_f32(v)});
                    return c;
                };
                const uint32_t one = splat(1.0f), minus = inst.op_kind == 4 ? splat(-1.0f) : 1;
                if (one == 0 || minus == 0) {
                    fail_reason = "Unsupported float vector to bool conversion";
                    break;
                }
                res = spv.alloc_id();
                spv.emit_op(190 /* OpFOrdGreaterThanEqual */, {rt, res, a, one});
                if (inst.op_kind == 4) {
                    const uint32_t neg = spv.alloc_id(), both = spv.alloc_id();
                    spv.emit_op(188 /* OpFOrdLessThanEqual */, {rt, neg, a, minus});
                    spv.emit_op(166 /* OpLogicalOr */, {rt, both, res, neg});
                    res = both;
                }
                break;
            }
            res = spv.alloc_id();
            spv.emit_op(inst.op_kind == 3 ? 109 /* OpConvertFToU */ : 110 /* OpConvertFToS */, {rt, res, a});
            break;
        case 5: /* UITOFP */
        case 6: /* SITOFP */ {
            uint32_t src_t = mod.values[src_vi].type_id;
            bool is_bool_src = (src_spv == t_bool) ||
                               (src_t < mod.types.size() && (mod.types[src_t].kind == AirType::Bool || mod.types[src_t].bits == 1)) || air_is_bool(src_t);
            if (is_bool_src) {
                res = spv.alloc_id();
                uint32_t c_true = (inst.op_kind == 6) ? spv.const_f32(-1.0f) : spv.const_f32(1.0f);
                uint32_t c_false = spv.const_f32(0.0f);
                if (dst_lanes > 1) {
                    // <N x i1> -> <N x float/half>: lane-wise constants (natively compiled MSL, Lies of P).
                    c_true = float_splat(inst.explicit_type, inst.op_kind == 6 ? -1.0f : 1.0f);
                    c_false = float_splat(inst.explicit_type, 0.0f);
                    if (c_true == 0 || c_false == 0) {
                        fail_reason = "Unsupported bool vector to float conversion";
                        break;
                    }
                } else if (rt != t_f32 && inst.explicit_type < mod.types.size() && mod.types[inst.explicit_type].kind == AirType::Half) {
                    uint32_t ht = spv.alloc_id(), hf = spv.alloc_id();
                    spv.emit_op(115 /* OpFConvert */, {rt, ht, c_true});
                    spv.emit_op(115 /* OpFConvert */, {rt, hf, c_false});
                    c_true = ht;
                    c_false = hf;
                }
                spv.emit_op(169 /* OpSelect */, {rt, res, a, c_true, c_false});
            } else {
                res = spv.alloc_id();
                spv.emit_op(inst.op_kind == 5 ? 112 /* OpConvertUToF */ : 111 /* OpConvertSToF */, {rt, res, a});
            }
            break;
        }
        case 7:
        case 8:
            if (src_spv != rt) {
                res = spv.alloc_id();
                spv.emit_op(115 /* OpFConvert */, {rt, res, a});
            }
            break;
        case 9: /* PTRTOINT */
            if (local_ptrs.count(src_vi)) {
                fail_reason = "The address of a local or threadgroup variable as a number";  // it has none in SPIR-V
                break;
            }
            if (src_spv != rt) {
                res = spv.alloc_id();
                spv.emit_op(113 /* OpUConvert */, {rt, res, a});
            }
            break;
        case 10: /* INTTOPTR */
            mod.values[inst.val_idx].is_physical_ptr = true;
            res = ensure_u64(a, mod.values[src_vi].type_id);
            rt = t_u64;
            break;
        case 11: /* BITCAST */ {
            if (multi_ptrs.count(src_vi)) {
                multi_ptrs[inst.val_idx] = multi_ptrs[src_vi];
                res = a;
                rt = t_u32;
            } else if (local_ptrs.count(src_vi)) {
                local_ptrs[inst.val_idx] = local_ptrs[src_vi];
                if (local_paths.count(src_vi)) local_paths[inst.val_idx] = local_paths[src_vi];
                res = local_ptrs[src_vi].spv_ptr;
            } else if (mod.values[src_vi].is_physical_ptr ||
                       (inst.explicit_type < mod.types.size() && mod.types[inst.explicit_type].kind == AirType::Pointer)) {
                mod.values[inst.val_idx].is_physical_ptr = true;
                if (mod.values[src_vi].guarded_spv_id != 0 &&
                    !(struct_spill && src_vi < spill_escapes.size() && spill_escapes[src_vi] &&
                      spill_def_bb[src_vi] != spill_cur_bb)) {
                    copy_guard(mod.values[inst.val_idx], mod.values[src_vi]);
                }
                res = a;
            } else if (uint32_t sl = 1, sb = 0;
                       rt != src_spv && !split_by_bitcast && src_spv == t_u64 && dst_lanes == 2 && dst_bits == 32 &&
                       (lanes_bits(mod.values[src_vi].type_id, sl, sb), sl == 1 && sb == 64)) {
                // i64 -> <2 x i32> / <2 x float> where the driver self-test found OpBitcast u64 -> uvec2 wrong
                // (Qualcomm: the low word keeps 16 bits): the two words by split_u64's convert + shift.
                uint32_t lo = 0, hi = 0;
                split_u64(a, lo, hi);
                const uint32_t v2 = spv.alloc_id();
                spv.emit_op(80 /* OpCompositeConstruct */, {t_v2u32, v2, lo, hi});
                res = v2;
                if (rt != t_v2u32) {
                    res = spv.alloc_id();
                    spv.emit_op(124 /* OpBitcast */, {rt, res, v2});
                }
            } else if (rt != src_spv) {
                res = spv.alloc_id();
                spv.emit_op(124 /* OpBitcast */, {rt, res, a});
            }
            break;
        }
        default: break;
    }
    // Truncated to, widened by the sign to or converted from a float to an odd width.
    if (inst.op_kind == 0 || (inst.op_kind >= 2 && inst.op_kind <= 4)) res = clear_above(res, inst.explicit_type);
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
}

void AirLowering::lower_cmp(const AirInst& inst) {
    if (inst.args.size() < 2) return;
    if (local_ptrs.count(inst.args[0]) || local_ptrs.count(inst.args[1])) {
        // SPIR-V compares no such pointers here. Against null the answer is known, where the pointer is a variable or a place
        // in one; a selected one may stand for null (lower_select), and this does not know which.
        const uint32_t p = local_ptrs.count(inst.args[0]) ? inst.args[0] : inst.args[1];
        const AirValue& other = mod.values[p == inst.args[0] ? inst.args[1] : inst.args[0]];
        uint32_t root = p;
        bool variable = mod.values[root].kind == AirValue::Global;
        for (int depth = 0; depth < 32 && !variable; ++depth) {
            const AirInst* d = nullptr;
            for (const AirInst& i : mod.insts) {
                if (i.val_idx == root) d = &i;
            }
            if (d && d->rec_code == 19 /* ALLOCA */) {
                variable = true;
            } else if (d && !d->args.empty() && (d->rec_code == 43 /* GEP */ || (d->rec_code == 3 /* CAST */ && d->op_kind == 11))) {
                root = d->args[0];
                variable = mod.values[root].kind == AirValue::Global;
            } else {
                break;
            }
        }
        if (!variable || other.kind != AirValue::Const || !other.is_null || (inst.op_kind != 32 && inst.op_kind != 33)) {
            fail_reason = "A comparison of pointers to local or threadgroup variables";
            return;
        }
        mod.values[inst.val_idx].spv_id = spv.const_bool(inst.op_kind == 33 /* ICMP_NE */);
        mod.values[inst.val_idx].spv_type = t_bool;
        return;
    }
    uint32_t a = get_val(inst.args[0]);
    uint32_t b = get_val(inst.args[1]);
    uint32_t op_t = inst.explicit_type;
    uint32_t rt = t_bool;
    if (op_t < mod.types.size() && mod.types[op_t].kind == AirType::Vector) {
        rt = spv.type_vector(t_bool, std::max(2u, mod.types[op_t].count));
    }
    auto cmp_op = [&](uint16_t opcode, std::initializer_list<uint32_t> operands) {
        const uint32_t r = spv.alloc_id();
        Words w{rt, r};
        w.insert(w.end(), operands.begin(), operands.end());
        spv.emit_op(opcode, w);
        return r;
    };
    const uint32_t a_spv = mod.values[inst.args[0]].spv_type
                               ? mod.values[inst.args[0]].spv_type
                               : map_type(mod.values[inst.args[0]].type_id);
    uint32_t res = 0;
    // LLVM CmpInst::Predicate: 0..15 FCMP, 32..41 ICMP
    const uint32_t pred = inst.op_kind;
    if (a_spv == rt) {
        // icmp on i1 / <N x i1> (SPIR-V bool): OpIEqual / OpINotEqual take integers only. LLVM turns the
        // ordered predicates on i1 into logic, so only eq / ne are expected here.
        if (pred == 32 /* ICMP_EQ */) {
            res = cmp_op(164 /* OpLogicalEqual */, {a, b});
        } else if (pred == 33 /* ICMP_NE */) {
            res = cmp_op(165 /* OpLogicalNotEqual */, {a, b});
        } else {
            fail_reason = "Unsupported compare predicate " + std::to_string(pred) + " on i1 operands";
            return;
        }
    } else {
        uint16_t spv_op = 0;
        switch (pred) {
            case 1: spv_op = 180; break;  // FCMP_OEQ
            case 2: spv_op = 186; break;  // FCMP_OGT
            case 3: spv_op = 190; break;  // FCMP_OGE
            case 4: spv_op = 184; break;  // FCMP_OLT
            case 5: spv_op = 188; break;  // FCMP_OLE
            case 6: spv_op = 182; break;  // FCMP_ONE
            case 9: spv_op = 181; break;  // FCMP_UEQ
            case 10: spv_op = 187; break; // FCMP_UGT
            case 11: spv_op = 191; break; // FCMP_UGE
            case 12: spv_op = 185; break; // FCMP_ULT
            case 13: spv_op = 189; break; // FCMP_ULE
            case 14: spv_op = 183; break; // FCMP_UNE
            case 32: spv_op = 170; break; // ICMP_EQ
            case 33: spv_op = 171; break; // ICMP_NE
            case 34: spv_op = 172; break; // ICMP_UGT
            case 35: spv_op = 174; break; // ICMP_UGE
            case 36: spv_op = 176; break; // ICMP_ULT
            case 37: spv_op = 178; break; // ICMP_ULE
            case 38: spv_op = 173; break; // ICMP_SGT
            case 39: spv_op = 175; break; // ICMP_SGE
            case 40: spv_op = 177; break; // ICMP_SLT
            case 41: spv_op = 179; break; // ICMP_SLE
            default: break;
        }
        if (pred >= 38 && pred <= 41 && odd_width(mod.values[inst.args[0]].type_id) != 0) {
            a = extend_sign(a, mod.values[inst.args[0]].type_id);
            b = extend_sign(b, mod.values[inst.args[0]].type_id);
        }
        if (spv_op != 0) {
            const bool opaque = inst.exit_opaque && loop_zero != 0;  // air_loop_exits.hpp: a loop's counter against its count
            const auto word_op = [&](uint16_t opcode, uint32_t x, uint32_t y) {
                const uint32_t r = spv.alloc_id();
                spv.emit_op(opcode, {t_u32, r, x, y});
                return r;
            };
            res = cmp_op(spv_op, {opaque ? word_op(198 /* OpBitwiseXor */, a, loop_zero) : a, b});
            if (uint32_t most = inst.exit_bound; opaque && most != 0) {  // b is never more than this
                for (uint32_t s = 1; s < 32; s <<= 1) most |= most >> s;  // ... nor has it a bit above these
                if (most != ~0u) {
                    const uint32_t above = word_op(199 /* OpBitwiseAnd */, a, word_op(198, spv.const_u32(~most), loop_zero));
                    const bool below = pred == 36 /* ICMP_ULT */;
                    const uint32_t bound = cmp_op(below ? 170 /* OpIEqual */ : 171 /* OpINotEqual */, {above, spv.const_u32(0)});
                    res = cmp_op(below ? 167 /* OpLogicalAnd */ : 166 /* OpLogicalOr */, {res, bound});
                }
            }
        } else if (pred == 0 /* FCMP_FALSE */ || pred == 15 /* FCMP_TRUE */) {
            const uint32_t c = spv.const_bool(pred == 15);
            res = rt == t_bool ? c
                               : spv.const_composite(rt, std::vector<uint32_t>(
                                                             std::max(2u, mod.types[op_t].count), c));
        } else if (pred == 7 /* FCMP_ORD */ || pred == 8 /* FCMP_UNO */) {
            // OpOrdered / OpUnordered need the Kernel capability: spelled out with OpIsNan.
            const uint32_t any_nan =
                cmp_op(166 /* OpLogicalOr */, {cmp_op(156 /* OpIsNan */, {a}), cmp_op(156, {b})});
            res = pred == 8 ? any_nan : cmp_op(168 /* OpLogicalNot */, {any_nan});
        } else {
            // Until cache v43 any other predicate became OpIEqual (invalid on floats).
            fail_reason = "Unsupported compare predicate " + std::to_string(pred);
            return;
        }
    }
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
}

void AirLowering::lower_select(const AirInst& inst) {
    if (inst.args.size() < 3) return;
    // `select i1 %c, ptr %local, ptr null` (either way round, or undef for null): a bounds-checked read of a constant
    // table, `%in_range ? &table[i] : null` ahead of the load (found in Ubisoft's Anvil shaders, Assassin's Creed
    // Shadows 2026-12-18: 1158 of its 1240 fallback lines, e.g. ExpandWaterClassification_cs over
    // @air_offsets.0.hca). A load or store through null is undefined, so the result is the local pointer itself; each
    // run-time index of its path becomes 0 when null is picked, so even that path stays inside the local.
    auto null_ptr_const = [&](uint32_t vid) {
        if (vid >= mod.values.size()) return false;
        const AirValue& v = mod.values[vid];
        return v.kind == AirValue::Const && (v.is_null || v.is_undef);
    };
    for (int k = 0; k < 2; ++k) {
        const uint32_t lv = inst.args[k];
        if (!null_ptr_const(inst.args[1 - k]) || !local_ptrs.count(lv) || !local_paths.count(lv)) continue;
        const uint32_t cond = get_val(inst.args[2]);
        if (spv.result_type_of(cond) != t_bool) break;  // a vector condition: the general path below reports it
        LocalPtrRef lp = local_ptrs[lv];
        LocalPtrPath p = local_paths[lv];
        bool changed = false;
        for (size_t j = 0; j < p.idxs.size() && j < p.idx_types.size(); ++j) {
            // Constant indices (struct fields among them, which must stay constants) are in range already.
            if (spv.result_type_of(p.idxs[j]) == 0 || p.idx_types[j] == 0) continue;
            const uint32_t zero = spv.const_null(p.idx_types[j]);
            const uint32_t s = spv.alloc_id();
            spv.emit_op(169 /* OpSelect */, {p.idx_types[j], s, cond, k == 0 ? p.idxs[j] : zero, k == 0 ? zero : p.idxs[j]});
            p.idxs[j] = s;
            changed = true;
        }
        if (changed) {
            const uint32_t ac = spv.alloc_id();
            Words ops{spv.type_pointer(lp.storage, lp.elem_spv_type), ac, p.root};
            ops.insert(ops.end(), p.idxs.begin(), p.idxs.end());
            spv.emit_op(65 /* OpAccessChain */, ops);
            lp.spv_ptr = ac;
        }
        local_ptrs[inst.val_idx] = lp;
        local_paths[inst.val_idx] = std::move(p);
        mod.values[inst.val_idx].spv_id = lp.spv_ptr;
        mod.values[inst.val_idx].spv_type = mod.values[lv].spv_type;
        return;
    }
    if (local_ptrs.count(inst.args[0]) || local_ptrs.count(inst.args[1])) {
        // select of two local pointers -> selected root + selected indices.
        MultiLocalPtr m;
        std::vector<uint32_t> cand;
        const std::string why = multi_shape({inst.args[0], inst.args[1]}, m, cand);
        const uint32_t cond = get_val(inst.args[2]);
        if (!why.empty() || spv.result_type_of(cond) != t_bool) {
            fail_reason = "Select of local pointers: " + (why.empty() ? std::string("non-scalar condition") : why);
            return;
        }
        if (m.cands.empty()) {
            if (m.roots.size() > 1) {
                m.sel = spv.alloc_id();
                spv.emit_op(169 /* OpSelect */,
                            {t_u32, m.sel, cond, spv.const_u32(cand[0]), spv.const_u32(cand[1])});
            }
            const auto& pa = local_paths[inst.args[0]].idxs;
            const auto& pb = local_paths[inst.args[1]].idxs;
            for (size_t j = 0; j < m.idx_types.size(); ++j) {
                if (pa[j] == pb[j]) {
                    m.idxs.push_back(pa[j]);
                    continue;
                }
                const uint32_t s = spv.alloc_id();
                spv.emit_op(169 /* OpSelect */, {m.idx_types[j], s, cond, pa[j], pb[j]});
                m.idxs.push_back(s);
            }
            if (m.roots.size() == 1) {
                // One root shared by both arms: the merged value is also just a plain local pointer with dynamic
                // indices. Register it as one alongside the multi — the structured-CFG phi machinery reads only
                // local_ptrs/local_paths for its incomings (Cronos UE5 compute: if-else-if chains picking rows
                // of one local lookup table, the SM5 corpus's 256 "Phi of local pointers" failures).
                LocalPtrRef lp;
                lp.storage = m.storage;
                lp.elem_spv_type = m.elem_spv_type;
                lp.elem_air_type = m.elem_air_type;
                const uint32_t ac = spv.alloc_id();
                Words ops{spv.type_pointer(lp.storage, lp.elem_spv_type), ac, m.roots[0]};
                ops.insert(ops.end(), m.idxs.begin(), m.idxs.end());
                spv.emit_op(65 /* OpAccessChain */, ops);
                lp.spv_ptr = ac;
                LocalPtrPath p;
                p.root = m.roots[0];
                p.root_type = m.root_type;
                p.idxs = m.idxs;
                p.idx_types = m.idx_types;
                p.last_count = m.last_count;
                local_ptrs[inst.val_idx] = lp;
                local_paths[inst.val_idx] = std::move(p);
            }
        } else {
            m.sel = spv.alloc_id();
            spv.emit_op(169 /* OpSelect */,
                        {t_u32, m.sel, cond, spv.const_u32(cand[0]), spv.const_u32(cand[1])});
        }
        mod.values[inst.val_idx].spv_id = m.sel ? m.sel : spv.const_u32(0);
        mod.values[inst.val_idx].spv_type = t_u32;
        multi_ptrs[inst.val_idx] = std::move(m);
        return;
    }
    uint32_t tv = get_val(inst.args[0]);
    uint32_t fv = get_val(inst.args[1]);
    uint32_t cond = get_val(inst.args[2]);
    uint32_t rt = map_type(inst.explicit_type);
    // The record has no type of its own: it is the true value's, and a getelementptr's value carries its source
    // element type, not the pointer. `select i1 %c, ptr %gep_a, ptr %gep_b` then asked for a struct result over two
    // u64 addresses, invalid SPIR-V that Turnip's spirv_to_nir rejects and then crashes on (Palworld 0.1.69, global
    // cs Main_00002259_2b38a763, log 184638). Both operands already lowered to one type: that is the result's.
    // A constant has no result type in the builder (it lives outside the function), so its lowered type is taken from
    // the value: `select i1 %in_range, ptr %gep, ptr inttoptr (i64 1024)` (Metal shader converter's bounds-checked
    // address) gave OpSelect %uint over two u64 operands, and Turnip crashed compiling it (MemcpyCS, RoboCop 0.3.99).
    auto lowered_type = [&](uint32_t vid, uint32_t id) {
        uint32_t t = spv.result_type_of(id);
        if (t == 0 && vid < mod.values.size()) t = mod.values[vid].spv_type;
        return t;
    };
    const uint32_t tt = lowered_type(inst.args[0], tv);
    const uint32_t ft = lowered_type(inst.args[1], fv);
    if (tt != 0 && tt == ft) {
        rt = tt;
    } else if (tt != ft && (tt == 0 || ft == 0)) {
        rt = tt != 0 ? tt : ft;  // the other operand's type is unknown: the known one is the best guess
    }
    uint32_t res = spv.alloc_id();
    spv.emit_op(169 /* OpSelect */, {rt, res, cond, tv, fv});
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
    if (rt == t_u64 && (mod.values[inst.args[0]].is_physical_ptr || mod.values[inst.args[1]].is_physical_ptr)) {
        select_guard(inst, cond);
    }
}

void AirLowering::lower_extractelement(const AirInst& inst) {
    if (inst.args.size() < 2) return;
    if (mat_used && is_matrix_type(mod.values[inst.args[0]].type_id)) return matrix_extract(inst);
    uint32_t rt = map_type(inst.explicit_type);
    if (auto it = lane_loads.find(inst.args[0]); it != lane_loads.end()) {  // one word of the vector (try_lane_load)
        const LaneLoad l = it->second;
        uint32_t lane = get_val(inst.args[1]);
        const uint32_t it_id = mod.values[inst.args[1]].type_id;
        if (it_id < mod.types.size() && mod.types[it_id].bits != 32) {
            const uint32_t w = spv.alloc_id();
            spv.emit_op(113 /* OpUConvert */, {t_u32, w, lane});
            lane = w;
        }
        const uint32_t in_vec = spv.alloc_id();
        spv.emit_op(199 /* OpBitwiseAnd */, {t_u32, in_vec, lane, spv.const_u32(l.lanes - 1)});
        uint32_t dyn = in_vec;
        if (l.dyn != 0) {
            dyn = spv.alloc_id();
            spv.emit_op(128 /* OpIAdd */, {t_u32, dyn, l.dyn, in_vec});
        }
        mod.values[inst.val_idx].spv_id = emit_root_load(l.elem_air_t, rt, l.root, l.off, dyn, true, 4);
        mod.values[inst.val_idx].spv_type = rt;
        return;
    }
    uint32_t vec = get_val(inst.args[0]);
    uint32_t res = spv.alloc_id();
    const auto& iv = mod.values[inst.args[1]];
    if (iv.kind == AirValue::Const) {
        spv.emit_op(81 /* OpCompositeExtract */, {rt, res, vec, static_cast<uint32_t>(iv.u_val)});
    } else {
        spv.emit_op(77 /* OpVectorExtractDynamic */, {rt, res, vec, get_val(inst.args[1])});
    }
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
}

void AirLowering::lower_insertelement(const AirInst& inst) {
    if (inst.args.size() < 3) return;
    if (mat_used && is_matrix_type(inst.explicit_type)) return matrix_insert(inst);
    uint32_t vec = get_val(inst.args[0]);
    uint32_t elt = get_val(inst.args[1]);
    uint32_t rt = map_type(inst.explicit_type);
    uint32_t res = spv.alloc_id();
    const auto& iv = mod.values[inst.args[2]];
    if (iv.kind == AirValue::Const) {
        spv.emit_op(82 /* OpCompositeInsert */, {rt, res, elt, vec, static_cast<uint32_t>(iv.u_val)});
    } else {
        spv.emit_op(78 /* OpVectorInsertDynamic */, {rt, res, vec, elt, get_val(inst.args[2])});
    }
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
}

void AirLowering::lower_extractvalue(const AirInst& inst) {
    if (inst.args.empty()) return;
    uint32_t agg = get_val(inst.args[0]);
    uint32_t rt = map_type(inst.explicit_type);
    uint32_t res = spv.alloc_id();
    Words w{rt, res, agg};
    w.insert(w.end(), inst.indices.begin(), inst.indices.end());
    spv.emit_op(81 /* OpCompositeExtract */, w);
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
}

void AirLowering::lower_insertvalue(const AirInst& inst) {
    if (inst.args.size() < 2) return;
    uint32_t agg_vi = inst.args[0];
    uint32_t val_vi = inst.args[1];
    auto is_comp = [&](uint32_t tid) {
        return tid < mod.types.size() &&
               (mod.types[tid].kind == AirType::Struct ||
                mod.types[tid].kind == AirType::Array ||
                mod.types[tid].kind == AirType::Vector);
    };
    if (!is_comp(mod.values[agg_vi].type_id) && is_comp(mod.values[val_vi].type_id)) {
        std::swap(agg_vi, val_vi);
    }
    if (!is_comp(mod.values[agg_vi].type_id)) {
        fail_reason = "Invalid INSERTVAL aggregate";
        return;
    }
    uint32_t agg = get_val(agg_vi);
    uint32_t val = get_val(val_vi);
    uint32_t rt = map_type(mod.values[agg_vi].type_id);
    uint32_t res = spv.alloc_id();
    Words w{rt, res, val, agg};
    w.insert(w.end(), inst.indices.begin(), inst.indices.end());
    spv.emit_op(82 /* OpCompositeInsert */, w);
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
    mod.values[inst.val_idx].type_id = mod.values[agg_vi].type_id;
}

}  // namespace machlator::gfx::metal::air
