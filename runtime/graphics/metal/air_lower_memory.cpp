// Memory: pointer guard and pointers.
//
// The null / wild pointer guard on PhysicalStorageBuffer addresses, read-only and StageArgs loads, local
// (Function / Private / Workgroup) pointers as access chains, constant expressions, GEP / LOAD / STORE /
// ATOMICRMW.
// Part of the AIR -> SPIR-V lowering (class air::AirLowering, air_lower.hpp), split out of the former
// lower_air_bitcode_to_spirv function in 0.1.231 (docs/runtime-audit.md, phase 5, S16).

#include "air_lower.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>

#include "../../core/logger.hpp"

namespace machlator::gfx::metal::air {

void AirLowering::split_u64(uint32_t v64, uint32_t& lo, uint32_t& hi) {
    lo = spv.alloc_id();
    hi = spv.alloc_id();
    if (split_by_bitcast) {
        const uint32_t v2 = spv.alloc_id();
        spv.emit_op(124 /* OpBitcast */, {t_v2u32, v2, v64});
        spv.emit_op(81 /* OpCompositeExtract */, {t_u32, lo, v2, 0});
        spv.emit_op(81 /* OpCompositeExtract */, {t_u32, hi, v2, 1});
    } else {
        const uint32_t sh = spv.alloc_id();
        spv.emit_op(113 /* OpUConvert */, {t_u32, lo, v64});
        spv.emit_op(194 /* OpShiftRightLogical */, {t_u64, sh, v64, spv.const_u32(32)});
        spv.emit_op(113 /* OpUConvert */, {t_u32, hi, sh});
    }
}

// u32 -> u64 zero extension (see zext_by_join in air_lower.hpp): {v32, 0} joined by OpBitcast uvec2 -> u64, the form
// the driver self-test checks (packUint2x32), or OpUConvert where the driver handles 64-bit values correctly.
uint32_t AirLowering::zext_u64(uint32_t v32) {
    const uint32_t r = spv.alloc_id();
    if (!zext_by_join) {
        spv.emit_op(113 /* OpUConvert */, {t_u64, r, v32});
        return r;
    }
    const uint32_t v2 = spv.alloc_id();
    spv.emit_op(80 /* OpCompositeConstruct */, {t_v2u32, v2, v32, spv.const_u32(0)});
    spv.emit_op(124 /* OpBitcast */, {t_u64, r, v2});
    return r;
}

// bool: kMinValidAddr <= {lo, hi} < kWildAddrLimit. With t = hi | (lo >> 24): an address at or above 2^40 has hi >= 256, so
// t >= 256; below it t < 256, and t is 0 only under 2^24. One compare of t - 1 then tests both ends. Three comparisons
// and two logical operations did this before (and nil ended at kNullGuardLimit): 4-9 % more instructions in the
// pointer-chasing vertex shaders of Assassin's Creed Shadows (offline Turnip, Adreno 830).
uint32_t AirLowering::addr_valid(uint32_t lo, uint32_t hi) {
    auto op = [&](uint32_t opcode, uint32_t type, std::initializer_list<uint32_t> args) {
        uint32_t id = spv.alloc_id();
        Words w{type, id};
        w.insert(w.end(), args.begin(), args.end());
        spv.emit_op(opcode, w);
        return id;
    };
    // MLR_ADDR_BEGIN
    // Every buffer of this driver lies at 0xffff8000'00000000 or above (high_buffer_addresses).
    if (high_buffer_addresses()) return op(174 /* OpUGreaterThanEqual */, t_bool, {hi, spv.const_u32(kHighAddressWord)});
    // MLR_ADDR_END
    if (addr_floor()) {  // valid: 0x40 <= hi < 0x100 (the upper limit stays 2^40)
        const uint32_t h1 = op(130 /* OpISub */, t_u32, {hi, spv.const_u32(0x40)});
        return op(176 /* OpULessThan */, t_bool, {h1, spv.const_u32(0xC0)});
    }
    static_assert(kMinValidAddr == (1ULL << 24) && kWildAddrLimit == (1ULL << (32 + 8)), "one compare covers both limits");
    const uint32_t top = op(194 /* OpShiftRightLogical */, t_u32, {lo, spv.const_u32(24)});
    const uint32_t t = op(197 /* OpBitwiseOr */, t_u32, {hi, top});
    const uint32_t t1 = op(130 /* OpISub */, t_u32, {t, spv.const_u32(1)});
    return op(176 /* OpULessThan */, t_bool, {t1, spv.const_u32(255)});
}

uint32_t AirLowering::guard_addr(uint32_t addr_u64, uint32_t* mask_out) {
    auto op = [&](uint32_t opcode, uint32_t type, std::initializer_list<uint32_t> args) {
        uint32_t id = spv.alloc_id();
        Words w{type, id};
        w.insert(w.end(), args.begin(), args.end());
        spv.emit_op(opcode, w);
        return id;
    };
    uint32_t lo = 0, hi = 0;
    split_u64(addr_u64, lo, hi);
    const uint32_t valid = addr_valid(lo, hi);
    const uint32_t low = op(199 /* OpBitwiseAnd */, t_u32, {lo, spv.const_u32(static_cast<uint32_t>(kNullGuardLimit - 1))});
    const uint32_t red_lo = op(128 /* OpIAdd */, t_u32, {null_lo, low});
    const uint32_t g_lo = op(169 /* OpSelect */, t_u32, {valid, lo, red_lo});
    const uint32_t g_hi = op(169 /* OpSelect */, t_u32, {valid, hi, null_hi});
    if (mask_out) {
        *mask_out = op(169 /* OpSelect */, t_u32, {valid, spv.const_u32(0xFFFFFFFFu), spv.const_u32(kDynNullWordMask)});
    }
    const uint32_t gv = op(80 /* OpCompositeConstruct */, t_v2u32, {g_lo, g_hi});
    return op(124 /* OpBitcast */, t_u64, {gv});
}

// Address for a device-memory WRITE (store / atomic). Goes to the write sink (null_bda + kWriteSinkOffset)
// instead of memory when the address is one the read guard would redirect (nil, wild), when it already points
// into the null buffer's zero region [null_bda, null_bda + kWriteSinkOffset) (a pointer derived from a redirected
// root: its guard ran at the root, not here), and for inactive threads. A write through nil must never make
// later nil reads return non-zero data.
bool AirLowering::local_lanes32(uint32_t air_t, uint32_t n,
                                std::vector<std::pair<std::vector<uint32_t>, uint32_t>>& lanes) {
    lanes.assign(n, {{}, ~0u});
    bool ok = true;
    std::vector<uint32_t> path;
    std::function<void(uint32_t, uint64_t, int)> walk = [&](uint32_t t, uint64_t off, int depth) {
        if (!ok || off >= 4ull * n) return;
        if (t >= mod.types.size() || depth > 8) {
            ok = false;
            return;
        }
        const AirType& at = mod.types[t];
        if (at.kind == AirType::Struct) {
            for (uint32_t f = 0; f < at.elems.size(); ++f) {
                path.push_back(f);
                walk(at.elems[f], off + air_struct_field_offset(mod, t, f), depth + 1);
                path.pop_back();
            }
        } else if ((at.kind == AirType::Array || at.kind == AirType::Vector) && !at.elems.empty()) {
            const uint64_t es = air_type_byte_size(mod, at.elems[0]);
            if (es == 0) {
                ok = false;
                return;
            }
            for (uint32_t i = 0; i < at.count && off + i * es < 4ull * n; ++i) {
                path.push_back(i);
                walk(at.elems[0], off + i * es, depth + 1);
                path.pop_back();
            }
        } else if ((at.kind == AirType::Float || (at.kind == AirType::Int && at.bits == 32)) && off % 4 == 0) {
            lanes[off / 4] = {path, t};
        } else {
            ok = false;
        }
    };
    walk(air_t, 0, 0);
    uint32_t present = 0;
    for (uint32_t k = 0; k < n && lanes[k].second != ~0u; ++k) present = k + 1;
    for (uint32_t k = present; k < n; ++k) ok = ok && lanes[k].second == ~0u;
    return ok && present > 0;
}

uint32_t AirLowering::store_addr(uint32_t addr_u64) {
    auto op = [&](uint32_t opcode, uint32_t type, std::initializer_list<uint32_t> args) {
        uint32_t id = spv.alloc_id();
        Words w{type, id};
        w.insert(w.end(), args.begin(), args.end());
        spv.emit_op(opcode, w);
        return id;
    };
    uint32_t lo = 0, hi = 0;
    split_u64(addr_u64, lo, hi);
    const uint32_t valid = addr_valid(lo, hi);
    // null_bda is 1 MiB-aligned: addr in [null_bda, null_bda + kWriteSinkOffset) <=> same high word and
    // lo - null_lo < kWriteSinkOffset (unsigned).
    const uint32_t same_hi = op(170 /* OpIEqual */, t_bool, {hi, null_hi});
    const uint32_t rel = op(130 /* OpISub */, t_u32, {lo, null_lo});
    const uint32_t rel_low = op(176 /* OpULessThan */, t_bool,
                                {rel, spv.const_u32(static_cast<uint32_t>(kWriteSinkOffset))});
    const uint32_t in_null = op(167 /* OpLogicalAnd */, t_bool, {same_hi, rel_low});
    uint32_t sink = op(166 /* OpLogicalOr */, t_bool, {op(168 /* OpLogicalNot */, t_bool, {valid}), in_null});
    if (thread_inactive != 0) sink = op(166 /* OpLogicalOr */, t_bool, {sink, thread_inactive});
    const uint32_t sink_lo = op(128 /* OpIAdd */, t_u32, {null_lo, spv.const_u32(static_cast<uint32_t>(kWriteSinkOffset))});
    const uint32_t g_lo = op(169 /* OpSelect */, t_u32, {sink, sink_lo, lo});
    const uint32_t g_hi = op(169 /* OpSelect */, t_u32, {sink, null_hi, hi});
    const uint32_t gv = op(80 /* OpCompositeConstruct */, t_v2u32, {g_lo, g_hi});
    return op(124 /* OpBitcast */, t_u64, {gv});
}

// Address for a device-memory write through the AIR pointer value `pvi`. A pointer derived from a guarded root (GEP,
// freeze or pointer cast of one, under the same condition as lower_load's ptr_preguarded) needs no second validity
// test: its root either passed guard_addr (guard_mask 0xFFFFFFFF) or was redirected into the null buffer's zero
// region, where root + constant offset + masked dynamic offset stays below kWriteSinkOffset (kMaxGuardedOffset,
// kDynNullWordMask). The root's mask alone then picks memory or the write sink, as loads through such a pointer
// trust the root's guard (docs/runtime-audit.md S12, cache v46: before, every store and atomic ran the full test of
// store_addr, ~17 operations, on the guarded address again). Other pointers keep store_addr.
uint32_t AirLowering::store_addr_of(uint32_t pvi) {
    const bool preguarded = pvi < mod.values.size() && mod.values[pvi].guarded_spv_id != 0 &&
                            mod.values[pvi].guard_mask != 0 &&
                            !(struct_spill && pvi < spill_escapes.size() && spill_escapes[pvi] &&
                              spill_def_bb[pvi] != spill_cur_bb);
    if (!preguarded) return store_addr(get_val(pvi));
    const uint32_t addr = mod.values[pvi].guarded_spv_id;
    const uint32_t mask = mod.values[pvi].guard_mask;
    auto op = [&](uint32_t opcode, uint32_t type, std::initializer_list<uint32_t> args) {
        uint32_t id = spv.alloc_id();
        Words w{type, id};
        w.insert(w.end(), args.begin(), args.end());
        spv.emit_op(opcode, w);
        return id;
    };
    uint32_t sink = op(171 /* OpINotEqual */, t_bool, {mask, spv.const_u32(0xFFFFFFFFu)});
    if (thread_inactive != 0) sink = op(166 /* OpLogicalOr */, t_bool, {sink, thread_inactive});
    uint32_t lo = 0, hi = 0;
    split_u64(addr, lo, hi);
    const uint32_t sink_lo = op(128 /* OpIAdd */, t_u32, {null_lo, spv.const_u32(static_cast<uint32_t>(kWriteSinkOffset))});
    const uint32_t g_lo = op(169 /* OpSelect */, t_u32, {sink, sink_lo, lo});
    const uint32_t g_hi = op(169 /* OpSelect */, t_u32, {sink, null_hi, hi});
    const uint32_t gv = op(80 /* OpCompositeConstruct */, t_v2u32, {g_lo, g_hi});
    return op(124 /* OpBitcast */, t_u64, {gv});
}

// uint3 image coordinate for a write / image atomic: out of range for inactive threads.
uint32_t AirLowering::write_coord(uint32_t xyz_v3u32) {
    if (thread_inactive == 0) return xyz_v3u32;
    uint32_t t_v3b = spv.type_vector(t_bool, 3);
    uint32_t cond = spv.alloc_id();
    spv.emit_op(80 /* OpCompositeConstruct */, {t_v3b, cond, thread_inactive, thread_inactive, thread_inactive});
    const uint32_t oob = spv.const_u32(0xFFFFFFFFu);
    uint32_t r = spv.alloc_id();
    spv.emit_op(169 /* OpSelect */, {t_v3u32, r, cond, spv.const_composite(t_v3u32, {oob, oob, oob}), xyz_v3u32});
    return r;
}

uint32_t AirLowering::ro_block_ptr_type(uint32_t member_t) {
    if (auto it = t_ro_block_ptr.find(member_t); it != t_ro_block_ptr.end()) return it->second;
    const uint32_t blk = spv.type_struct_unique({member_t});
    spv.add_decorate(blk, 2 /* Block */);
    spv.add_member_decorate(blk, 0, 35 /* Offset */, {0});
    spv.add_member_decorate(blk, 0, 24 /* NonWritable */);
    const uint32_t p = spv.type_pointer(kSpvStoragePhysicalStorageBuffer, blk);
    t_ro_block_ptr[member_t] = p;
    return p;
}

// Read-only Block { member_t } pointer at `addr_u64` (index it with OpAccessChain 0, ...).
uint32_t AirLowering::ro_member_ptr(uint32_t member_t, uint32_t addr_u64) {
    return psb_ptr_of(ro_block_ptr_type(member_t), addr_u64);
}

// The address as a pointer, converted once per block: a material shader of RoboCop converted 275 times for 38 addresses.
uint32_t AirLowering::psb_ptr_of(uint32_t ptr_t, uint32_t addr_u64) {
    if (block_ptrs_of != spv.blocks_begun()) {
        block_ptrs.clear();
        block_ptrs_of = spv.blocks_begun();
    }
    uint32_t& p = block_ptrs[(static_cast<uint64_t>(ptr_t) << 32) | addr_u64];
    if (p == 0) {
        p = spv.alloc_id();
        spv.emit_op(120 /* OpConvertUToPtr */, {ptr_t, p, addr_u64});
    }
    return p;
}

uint32_t AirLowering::emit_phys_load(uint32_t spv_val_type, uint64_t align, uint32_t addr_u64, bool already_guarded, bool read_only) {
    uint32_t eff_addr = already_guarded ? addr_u64 : guard_addr(addr_u64);
    uint32_t ptr_ty = spv.type_pointer(kSpvStoragePhysicalStorageBuffer, spv_val_type);
    uint32_t ptr_id = spv.alloc_id();
    if (read_only && spv.numeric_type_bits(spv_val_type) != 0) {
        const uint32_t blk_ptr = ro_member_ptr(spv_val_type, eff_addr);
        spv.emit_op(65 /* OpAccessChain */, {ptr_ty, ptr_id, blk_ptr, spv.const_u32(0)});
    } else {
        spv.emit_op(120 /* OpConvertUToPtr */, {ptr_ty, ptr_id, eff_addr});
    }
    uint32_t out_id = spv.alloc_id();
    spv.emit_op(61 /* OpLoad */, {spv_val_type, out_id, ptr_id, 0x2 /* Aligned */, static_cast<uint32_t>(std::max<uint64_t>(1, align))});
    return out_id;
}

// Is a value of this type read and written part by part in buffer memory? A struct or an array would need its layout
// declared (Offset, ArrayStride); map_type's have none, they are made for values and variables. A driver then takes the
// members for lying wherever it likes: Mesa read the first one for the second.
bool AirLowering::in_parts(uint32_t air_t) const {
    if (air_t >= mod.types.size()) return false;
    const AirType& t = mod.types[air_t];
    return (t.kind == AirType::Struct || t.kind == AirType::Array) && !t.elems.empty() && t.count <= 1024;
}

// Calls part(k, type, bytes from the start) for the members of a struct or the elements of an array.
template <class F>
void AirLowering::for_parts(uint32_t air_t, F&& part) {
    const AirType& t = mod.types[air_t];
    if (t.kind == AirType::Struct) {
        for (uint32_t k = 0; k < t.elems.size(); ++k) part(k, t.elems[k], air_struct_field_offset(mod, air_t, k));
        return;
    }
    const uint64_t stride = air_type_byte_size(mod, t.elems[0]);
    for (uint32_t k = 0; k < std::max(1u, t.count); ++k) part(k, t.elems[0], k * stride);
}

// `addr_u64` is guarded already.
uint32_t AirLowering::emit_load_of(uint32_t air_t, uint64_t align, uint32_t addr_u64, bool read_only) {
    const uint32_t rt = map_type(air_t);
    if (!in_parts(air_t)) return emit_phys_load(rt, align, addr_u64, true, read_only);
    Words made{rt, 0};
    for_parts(air_t, [&](uint32_t, uint32_t member, uint64_t off) {
        const uint32_t a = off ? spv.alloc_id() : addr_u64;
        if (off) spv.emit_op(128 /* OpIAdd */, {t_u64, a, addr_u64, spv.const_u64(off)});
        made.push_back(emit_load_of(member, off ? std::min(align, off & (0 - off)) : align, a, read_only));
    });
    made[1] = spv.alloc_id();
    spv.emit_op(80 /* OpCompositeConstruct */, made);
    return made[1];
}

void AirLowering::emit_store_of(uint32_t air_t, uint64_t align, uint32_t addr_u64, uint32_t value) {
    if (in_parts(air_t)) {
        for_parts(air_t, [&](uint32_t k, uint32_t member, uint64_t off) {
            const uint32_t a = off ? spv.alloc_id() : addr_u64;
            if (off) spv.emit_op(128 /* OpIAdd */, {t_u64, a, addr_u64, spv.const_u64(off)});
            const uint32_t v = spv.alloc_id();
            spv.emit_op(81 /* OpCompositeExtract */, {map_type(member), v, value, k});
            emit_store_of(member, off ? std::min(align, off & (0 - off)) : align, a, v);
        });
        return;
    }
    const uint32_t ptr_ty = spv.type_pointer(kSpvStoragePhysicalStorageBuffer, map_type(air_t));
    const uint32_t ptr_id = spv.alloc_id();
    spv.emit_op(120 /* OpConvertUToPtr */, {ptr_ty, ptr_id, addr_u64});
    spv.emit_op(62 /* OpStore */, {ptr_id, value, 0x2, static_cast<uint32_t>(std::max<uint64_t>(1, align))});
}

// Reads of our own StageArgs table: the runtime guarantees stage_args_bda is a live ring address (it falls
// back to the zero-filled null buffer, never 0), so the per-load null guard (64-bit compare + add +
// select) is skipped. Game-supplied pointers loaded from it still go through emit_phys_load.
// Shaders never write the table (the CPU fills it before the draw / dispatch), so it is read through a read-only
// Block like constant memory: the buffer-argument roots of the hoisted constant loads come from here, and the
// preamble can only take those loads together with their root.
uint32_t AirLowering::emit_stage_args_load(uint32_t spv_val_type, uint64_t align, uint32_t addr_u64) {
    uint32_t ptr_ty = spv.type_pointer(kSpvStoragePhysicalStorageBuffer, spv_val_type);
    uint32_t ptr_id = spv.alloc_id();
    if (spv.numeric_type_bits(spv_val_type) != 0) {
        const uint32_t blk_ptr = ro_member_ptr(spv_val_type, addr_u64);
        spv.emit_op(65 /* OpAccessChain */, {ptr_ty, ptr_id, blk_ptr, spv.const_u32(0)});
    } else {
        spv.emit_op(120 /* OpConvertUToPtr */, {ptr_ty, ptr_id, addr_u64});
    }
    uint32_t out_id = spv.alloc_id();
    spv.emit_op(61 /* OpLoad */, {spv_val_type, out_id, ptr_id, 0x2 /* Aligned */, static_cast<uint32_t>(std::max<uint64_t>(1, align))});
    return out_id;
}

// `words` words at byte `off` of a block that is an array of uvec4 and starts at the buffer's address; `dyn`: a word index that
// is a multiple of 4 and stays inside the block. Whole vectors, so that the loads of a member read in parts are one.
uint32_t AirLowering::emit_exact_ubo_load(uint32_t var, uint32_t words, uint32_t off, uint32_t dyn) {
    uint32_t dyn_v4 = 0;
    if (dyn != 0) {
        dyn_v4 = spv.alloc_id();
        spv.emit_op(194 /* OpShiftRightLogical */, {t_u32, dyn_v4, dyn, spv.const_u32(2)});
    }
    const auto vec4_at = [&](uint32_t index) {
        uint32_t idx = spv.const_u32(index);
        if (dyn != 0) {
            const uint32_t sum = spv.alloc_id();
            spv.emit_op(128 /* OpIAdd */, {t_u32, sum, dyn_v4, idx});
            idx = spv.alloc_id();
            spv.emit_op(12 /* OpExtInst */, {t_u32, idx, glsl_ext, 38 /* UMin */, sum, spv.const_u32(kUboWords / 4 - 1)});
        }
        const uint32_t ptr = spv.alloc_id();
        spv.emit_op(65 /* OpAccessChain */, {t_ptr_ubo_v4u32, ptr, var, spv.const_u32(0), idx});
        const uint32_t v = spv.alloc_id();
        spv.emit_op(61 /* OpLoad */, {t_v4u32, v, ptr});
        return v;
    };
    const uint32_t first = off / 4 % 4;
    const uint32_t a = vec4_at(off / 16);
    if (words == 4 && first == 0) return a;
    const uint32_t b = first + words > 4 ? vec4_at(off / 16 + 1) : a;
    const uint32_t out = spv.alloc_id();
    if (words == 1) {
        spv.emit_op(81 /* OpCompositeExtract */, {t_u32, out, a, first});
        return out;
    }
    Words ops{spv.type_vector(t_u32, words), out, a, b};
    for (uint32_t k = 0; k < words; ++k) ops.push_back(first + k);  // from 4 on: of `b`
    spv.emit_op(79 /* OpVectorShuffle */, ops);
    return out;
}

// `dyn` >> `shift`, for a `dyn` whose low `shift` bits are zero: out of the indices it was made of where that divides evenly,
// so that no shift is left (the driver scales the number by the element's size, as it did with the word index).
uint32_t AirLowering::row_number(uint32_t dyn, uint32_t shift) {
    const auto op = [&](uint16_t code, uint32_t a, uint32_t b) {
        const uint32_t r = spv.alloc_id();
        spv.emit_op(code, {t_u32, r, a, b});
        return r;
    };
    const auto it = dyn_terms_of.find(dyn);
    const uint32_t part = (1u << shift) - 1;
    if (it == dyn_terms_of.end() ||
        std::any_of(it->second.terms.begin(), it->second.terms.end(), [&](const auto& t) { return (t.second & part) != 0; })) {
        return op(194 /* OpShiftRightLogical */, dyn, spv.const_u32(shift));
    }
    uint32_t sum = 0;
    for (const auto& [index, words] : it->second.terms) {
        uint32_t t = index;
        if (words == 0) t = op(194, index, spv.const_u32(2 + shift));
        else if (words >> shift != 1) t = op(132 /* OpIMul */, index, spv.const_u32(words >> shift));
        sum = sum == 0 ? t : op(128 /* OpIAdd */, sum, t);
    }
    // (sum << shift) & mask == (sum & (mask >> shift)) << shift: a redirected root keeps its bound.
    return op(199 /* OpBitwiseAnd */, sum, op(194, it->second.mask, spv.const_u32(shift)));
}

// `words` (2 - 4) words at root + `off` + 4 * `dyn` as one load of a vector: an element of an array of vectors 8 (two words)
// or 16 bytes apart. `off` is a multiple of that and `dyn` (0 = none) of its words. See kTranslatorAbRowLoads.
uint32_t AirLowering::emit_row_load(uint32_t words, uint32_t root, uint32_t off, uint32_t dyn, bool read_only, uint64_t align) {
    const uint32_t shift = words == 2 ? 1 : 2, stride = 4u << shift;
    const uint32_t vec_t = spv.type_vector(t_u32, words);
    uint32_t& ptr_t = t_ptr_row[words];
    if (ptr_t == 0) {
        ptr_t = spv.type_pointer(kSpvStoragePhysicalStorageBuffer, vec_t);
        spv.add_decorate(ptr_t, 6 /* ArrayStride */, {stride});
    }
    uint32_t idx = spv.const_u32(off / stride);
    if (dyn != 0) {
        const uint32_t row = row_number(dyn, shift);
        if (off != 0) {
            const uint32_t sum = spv.alloc_id();
            spv.emit_op(128 /* OpIAdd */, {t_u32, sum, row, idx});
            idx = sum;
        } else {
            idx = row;
        }
    }
    const uint32_t ptr = spv.alloc_id();
    if (read_only) {
        uint32_t& arr_t = t_rarr_row[words];
        if (arr_t == 0) {
            arr_t = spv.type_runtime_array(vec_t);
            spv.add_decorate(arr_t, 6 /* ArrayStride */, {stride});
        }
        const uint32_t base = ro_member_ptr(arr_t, root);
        spv.emit_op(65 /* OpAccessChain */, {ptr_t, ptr, base, spv.const_u32(0), idx});
    } else {
        const uint32_t base = psb_ptr_of(ptr_t, root);
        spv.emit_op(67 /* OpPtrAccessChain */, {ptr_t, ptr, base, idx});
    }
    const uint32_t v = spv.alloc_id();
    const uint32_t aligned = static_cast<uint32_t>(std::clamp<uint64_t>(align & (~align + 1), 4, 16));
    spv.emit_op(61 /* OpLoad */, {vec_t, v, ptr, 0x2 /* Aligned */, aligned});
    return v;
}

// `dyn` (u32 word index, 0 = none) is added to every word index: Turnip keeps the 64-bit root as the base and
// the 32-bit dynamic offset as the offset of load_global_offset (ldg base + register offset, no 64-bit add).
// `read_only` (constant memory): the words are addressed as OpAccessChain(Block { NonWritable uint[] }, 0, i)
// instead (see ro_block_ptr_type); the deref chain is the same cast + array offset for Turnip.
// `align`: what the AIR load promises for the address of word 0; used only with aligned_word_loads() (Mali), where word
// k states the largest power of two dividing both it and 4k (at most 16), so the driver may join the words.
// `row_zeros`: != 0 at a computed address, how many low bits of `dyn` are surely zero (32: the index is part of `root`).
uint32_t AirLowering::emit_root_load(uint32_t air_t, uint32_t res_t, uint32_t root, uint32_t off, uint32_t dyn, bool read_only,
                                     uint64_t align, uint32_t dyn_vec4_reach, uint32_t row_zeros) {
    if (root == 0 || (off & 3u) != 0 || air_t >= mod.types.size()) return 0;
    const uint64_t a0 = aligned_word_loads() ? std::clamp<uint64_t>(align & (~align + 1), 4, 16) : 4;
    auto word_align = [a0](uint32_t k) -> uint32_t {
        if (k == 0) return static_cast<uint32_t>(a0);
        const uint32_t b = 4u * k;
        return static_cast<uint32_t>(std::min<uint64_t>(a0, b & (~b + 1)));
    };
    const AirType& at = mod.types[air_t];
    uint32_t words = 0;
    if ((at.kind == AirType::Float || at.kind == AirType::Int) && at.bits == 32) {
        words = 1;
    } else if ((at.kind == AirType::Int && at.bits == 64) || at.kind == AirType::Pointer) {
        words = 2;
    } else if (at.kind == AirType::Vector && at.count >= 2 && at.count <= 4 && !at.elems.empty() &&
               at.elems[0] < mod.types.size()) {
        const AirType& et = mod.types[at.elems[0]];
        if ((et.kind == AirType::Float || et.kind == AirType::Int) && et.bits == 32) words = at.count;
    }
    if (words == 0 || spv.numeric_type_bits(res_t) != words * 32) return 0;
    // EXP kExpQcomUboCbuffers: a `constant` [[buffer(0..7)]] root whose loads stay inside the bound 64 KiB
    // (less the up to 63 words of delta) is read from its uniform block (ldc.u32 on Adreno/Turnip).
    // In ubo_vec4_layout (selective loop-UBO mode on Turnip), the block is uvec4[kUboWords/4] (16-byte stride):
    // 16-byte-aligned vec4 dynamic/constant loads emit a single OpLoad<uvec4> -> one 128-bit `ldc.u.4` in IR3,
    // while sub-vec4/unaligned loads fall back cleanly to PSB `ldg`.
    if (read_only && !ubo_roots.empty() && off / 4 + words <= kUboWords - kUboAlign / 4 &&
        (dyn == 0 || ubo_vec4_layout || ubo_exact)) {
        if (auto it = ubo_roots.find(root); it != ubo_roots.end()) {
            if (ubo_exact) {
                // An index only where it is a multiple of 4 words that stays inside the block (dyn_vec4_reach).
                const bool in_window = dyn_vec4_reach != UINT32_MAX && uint64_t{off} + dyn_vec4_reach + 16 <= uint64_t{kUboWords} * 4;
                if (dyn == 0 || in_window) {
                    const uint32_t raw = emit_exact_ubo_load(it->second.var, words, off, dyn);
                    const uint32_t raw_t = words == 1 ? t_u32 : spv.type_vector(t_u32, words);
                    ++ubo_loads;
                    if (raw_t == res_t) return raw;
                    const uint32_t out = spv.alloc_id();
                    spv.emit_op(124 /* OpBitcast */, {res_t, out, raw});
                    return out;
                }
            } else if (ubo_vec4_layout) {
                // In selective-UBO mode (uvec4[kUboWords / 4], 16-byte stride):
                // - Dynamic loads (`dyn != 0`): only when `dyn` is a provable multiple of 4 words whose largest value
                //   is known (`dyn_vec4_reach`: indices into arrays of known length, none on the pointer itself) and
                //   the whole reach stays inside the bound window, `off` is 16-byte aligned, and `words == 4`,
                //   emitting one 128-bit `OpLoad<uvec4>` -> `ldc.u.4`. Anything that may reach past 64 KiB (a
                //   `constant float4*` indexed as a pointer, a bigger buffer) keeps its PSB load: the block cannot
                //   see past its window, and the clamp below would silently read the wrong element.
                //   The block index is delta / 4 (whole vec4s), so the root itself must be 16-byte aligned: the load
                //   promises it (`align` >= 16, a float4's own alignment): with `off` and `dyn` multiples of 16, its
                //   address can only be aligned if the root is. A load at align 4 (a packed or raw buffer) keeps PSB.
                //   push_ubo_descriptors_locked still warns if a bound address breaks that promise.
                // - Constant-offset loads (`dyn == 0`): stay on the preamble PSB path (already hoisted once per wave).
                const bool in_window = dyn_vec4_reach != UINT32_MAX &&
                                       uint64_t{off} + dyn_vec4_reach + 16 <= uint64_t{kUboWords} * 4 - kUboAlign;
                if (dyn != 0 && in_window && align >= 16 && words == 4 && (off & 15u) == 0) {
                    const uint32_t delta_v4 = spv.alloc_id();
                    spv.emit_op(194 /* OpShiftRightLogical */, {t_u32, delta_v4, it->second.delta, spv.const_u32(2)});
                    const uint32_t dyn_v4 = spv.alloc_id();
                    spv.emit_op(194 /* OpShiftRightLogical */, {t_u32, dyn_v4, dyn, spv.const_u32(2)});
                    const uint32_t sum0 = spv.alloc_id();
                    spv.emit_op(128 /* OpIAdd */, {t_u32, sum0, delta_v4, dyn_v4});
                    const uint32_t sum = off != 0 ? spv.alloc_id() : sum0;
                    if (off != 0) {
                        spv.emit_op(128 /* OpIAdd */, {t_u32, sum, sum0, spv.const_u32(off / 16)});
                    }
                    const uint32_t clamped = spv.alloc_id();
                    spv.emit_op(12 /* OpExtInst */,
                                {t_u32, clamped, glsl_ext, 38 /* UMin */, sum, spv.const_u32(kUboWords / 4 - 1)});
                    const uint32_t elem_ptr = spv.alloc_id();
                    spv.emit_op(65 /* OpAccessChain */,
                                {t_ptr_ubo_v4u32, elem_ptr, it->second.var, spv.const_u32(0), clamped});
                    const uint32_t raw = spv.alloc_id();
                    spv.emit_op(61 /* OpLoad */, {t_v4u32, raw, elem_ptr});
                    ++ubo_loads;
                    if (t_v4u32 == res_t) return raw;
                    const uint32_t out = spv.alloc_id();
                    spv.emit_op(124 /* OpBitcast */, {res_t, out, raw});
                    return out;
                }
            } else {
                std::vector<uint32_t> w;
                for (uint32_t k = 0; k < words; ++k) {
                    const uint32_t idx = spv.alloc_id();
                    spv.emit_op(128 /* OpIAdd */, {t_u32, idx, it->second.delta, spv.const_u32(off / 4 + k)});
                    const uint32_t elem_ptr = spv.alloc_id();
                    spv.emit_op(65 /* OpAccessChain */, {t_ptr_ubo_u32, elem_ptr, it->second.var, spv.const_u32(0), idx});
                    const uint32_t v = spv.alloc_id();
                    spv.emit_op(61 /* OpLoad */, {t_u32, v, elem_ptr});
                    w.push_back(v);
                }
                ++ubo_loads;
                uint32_t raw = w[0];
                uint32_t raw_t = t_u32;
                if (words > 1) {
                    raw_t = spv.type_vector(t_u32, words);
                    raw = spv.alloc_id();
                    Words ops{raw_t, raw};
                    ops.insert(ops.end(), w.begin(), w.end());
                    spv.emit_op(80 /* OpCompositeConstruct */, ops);
                }
                if (raw_t == res_t) return raw;
                const uint32_t out = spv.alloc_id();
                spv.emit_op(124 /* OpBitcast */, {res_t, out, raw});
                return out;
            }
        }
    }
    if (t_ptr_psb_u32_s4 == 0) {
        t_ptr_psb_u32_s4 = spv.type_pointer(kSpvStoragePhysicalStorageBuffer, t_u32);
        spv.add_decorate(t_ptr_psb_u32_s4, 6 /* ArrayStride */, {4});
    }
    // rbuf_views(): a dynamically indexed load off a [[buffer(n)]] root of a shader that writes no device memory goes
    // through rbuf_fn (texel view of the bound MTLBuffer, or the device address when it has none).
    if (dyn != 0 && !rbuf_roots.empty()) {
        if (auto it = rbuf_roots.find(root); it != rbuf_roots.end()) {
            uint32_t widx = dyn;
            if (off != 0) {
                widx = spv.alloc_id();
                spv.emit_op(128 /* OpIAdd */, {t_u32, widx, dyn, spv.const_u32(off / 4)});
            }
            if (rbuf_fn[words] == 0) {
                rbuf_fn[words] = spv.alloc_id();
                const uint32_t rt = words == 1 ? t_u32 : spv.type_vector(t_u32, words);
                rbuf_fn_t[words] = spv.type_function(rt, {t_u32, t_u32, t_u64});
            }
            const uint32_t raw_t = words == 1 ? t_u32 : spv.type_vector(t_u32, words);
            const uint32_t raw = spv.alloc_id();
            spv.emit_op(57 /* OpFunctionCall */, {raw_t, raw, rbuf_fn[words], it->second, widx, root});
            ++rbuf_loads;
            if (raw_t == res_t) return raw;
            const uint32_t out = spv.alloc_id();
            spv.emit_op(124 /* OpBitcast */, {res_t, out, raw});
            return out;
        }
    }
    if (words > 1 && row_zeros >= (words == 2 ? 1u : 2u) && off % (words == 2 ? 8u : 16u) == 0 &&
        (translator_ab() & kTranslatorAbRowLoads)) {
        const uint32_t raw = emit_row_load(words, root, off, dyn, read_only, align);
        if (spv.type_vector(t_u32, words) == res_t) return raw;
        const uint32_t out = spv.alloc_id();
        spv.emit_op(124 /* OpBitcast */, {res_t, out, raw});
        return out;
    }
    uint32_t base_ptr = 0;
    if (read_only) {
        if (t_rarr_u32_s4 == 0) {
            t_rarr_u32_s4 = spv.type_runtime_array(t_u32);
            spv.add_decorate(t_rarr_u32_s4, 6 /* ArrayStride */, {4});
        }
        base_ptr = ro_member_ptr(t_rarr_u32_s4, root);
    } else {
        base_ptr = psb_ptr_of(t_ptr_psb_u32_s4, root);
    }
    std::vector<uint32_t> w;
    uint32_t w_ptr0 = 0;
    // A dynamic index: words 1..N-1 at constant offsets of word 0's pointer (kTranslatorAbLegacyRootLoad restores one
    // signed root + (dyn + k) index per word, which Turnip neither vectorizes nor shares the 64-bit add of).
    const bool chain = dyn != 0 && words > 1 && !(translator_ab() & kTranslatorAbLegacyRootLoad);
    for (uint32_t k = 0; k < words; ++k) {
        if (chain && k > 0) {
            const uint32_t elem_ptr = spv.alloc_id();
            spv.emit_op(67 /* OpPtrAccessChain */, {t_ptr_psb_u32_s4, elem_ptr, w_ptr0, spv.const_u32(k)});
            const uint32_t v = spv.alloc_id();
            spv.emit_op(61 /* OpLoad */, {t_u32, v, elem_ptr, 0x2 /* Aligned */, word_align(k)});
            w.push_back(v);
            continue;
        }
        uint32_t idx = spv.const_u32(off / 4 + k);
        if (dyn != 0) {
            const uint32_t sum = spv.alloc_id();
            spv.emit_op(128 /* OpIAdd */, {t_u32, sum, dyn, idx});
            idx = sum;
        }
        const uint32_t elem_ptr = spv.alloc_id();
        if (read_only) {
            spv.emit_op(65 /* OpAccessChain */, {t_ptr_psb_u32_s4, elem_ptr, base_ptr, spv.const_u32(0), idx});
        } else {
            spv.emit_op(67 /* OpPtrAccessChain */, {t_ptr_psb_u32_s4, elem_ptr, base_ptr, idx});
        }
        if (k == 0) w_ptr0 = elem_ptr;
        const uint32_t v = spv.alloc_id();
        spv.emit_op(61 /* OpLoad */, {t_u32, v, elem_ptr, 0x2 /* Aligned */, word_align(k)});
        w.push_back(v);
    }
    uint32_t raw = w[0];
    uint32_t raw_t = t_u32;
    if (words > 1) {
        raw_t = spv.type_vector(t_u32, words);
        raw = spv.alloc_id();
        Words ops{raw_t, raw};
        ops.insert(ops.end(), w.begin(), w.end());
        spv.emit_op(80 /* OpCompositeConstruct */, ops);
    }
    if (raw_t == res_t) return raw;
    const uint32_t out = spv.alloc_id();
    spv.emit_op(124 /* OpBitcast */, {res_t, out, raw});
    return out;
}

// uintN rbuf_load_N(u32 vw, u32 widx, u64 root): words widx .. widx + N - 1 of the buffer at `root`. With a view word
// (slot = vw & 0xFFFF != 0) whose element e = (vw >> 16) * 4 + widx keeps the N words inside one 16-byte texel, one
// OpImageFetch of the RGBA32_UINT view in bindless binding kRbufBinding (the slot is dynamically uniform: one per draw
// and buffer index, no NonUniform). Otherwise the device-address words, as emit_root_load reads them (one deref
// chain off the root, so Turnip still vectorizes them).
void AirLowering::emit_rbuf_fn(uint32_t words) {
    const uint32_t rt = words == 1 ? t_u32 : spv.type_vector(t_u32, words);
    spv.begin_function(rt, rbuf_fn[words], rbuf_fn_t[words]);
    const uint32_t vw = spv.alloc_id(), widx = spv.alloc_id(), root = spv.alloc_id();
    spv.emit_op(55 /* OpFunctionParameter */, {t_u32, vw});
    spv.emit_op(55, {t_u32, widx});
    spv.emit_op(55, {t_u64, root});
    spv.add_label_id(spv.alloc_id());
    auto op2 = [&](uint16_t opc, uint32_t ty, uint32_t a, uint32_t b) {
        const uint32_t r = spv.alloc_id();
        spv.emit_op(opc, {ty, r, a, b});
        return r;
    };
    const uint32_t slot = op2(199 /* OpBitwiseAnd */, t_u32, vw, spv.const_u32(0xFFFFu));
    const uint32_t base_e = op2(196 /* OpShiftLeftLogical */, t_u32, op2(194 /* OpShiftRightLogical */, t_u32, vw,
                                                                          spv.const_u32(16)),
                                spv.const_u32(2));
    const uint32_t e = op2(128 /* OpIAdd */, t_u32, base_e, widx);
    const uint32_t sub = op2(199, t_u32, e, spv.const_u32(3));
    const uint32_t has_view = op2(171 /* OpINotEqual */, t_bool, slot, spv.const_u32(0));
    const uint32_t fits = op2(178 /* OpULessThanEqual */, t_bool, sub, spv.const_u32(4 - words));
    const uint32_t use_view = op2(167 /* OpLogicalAnd */, t_bool, has_view, fits);
    const uint32_t l_view = spv.alloc_id(), l_mem = spv.alloc_id(), l_merge = spv.alloc_id();
    spv.emit_op(247 /* OpSelectionMerge */, {l_merge, 0});
    spv.emit_op(250 /* OpBranchConditional */, {use_view, l_view, l_mem});
    // Texel view.
    spv.add_label_id(l_view);
    const uint32_t ptr = spv.alloc_id();
    spv.emit_op(65 /* OpAccessChain */, {spv.type_pointer(kSpvStorageUniformConstant, t_rbuf_img), ptr, var_rbuf, slot});
    const uint32_t img = spv.alloc_id();
    spv.emit_op(61 /* OpLoad */, {t_rbuf_img, img, ptr});
    const uint32_t texel = spv.alloc_id();
    spv.emit_op(95 /* OpImageFetch */, {t_v4u32, texel, img, op2(194, t_u32, e, spv.const_u32(2))});
    uint32_t v_view = texel;
    if (words < 4) {
        std::vector<uint32_t> comps;
        for (uint32_t k = 0; k < words; ++k) {
            const uint32_t ci = k == 0 ? sub : op2(128, t_u32, sub, spv.const_u32(k));
            const uint32_t c = spv.alloc_id();
            spv.emit_op(77 /* OpVectorExtractDynamic */, {t_u32, c, texel, ci});
            comps.push_back(c);
        }
        if (words == 1) {
            v_view = comps[0];
        } else {
            v_view = spv.alloc_id();
            Words ops{rt, v_view};
            ops.insert(ops.end(), comps.begin(), comps.end());
            spv.emit_op(80 /* OpCompositeConstruct */, ops);
        }
    }
    spv.emit_op(249 /* OpBranch */, {l_merge});
    // Device address.
    spv.add_label_id(l_mem);
    const uint32_t base_ptr = spv.alloc_id();
    spv.emit_op(120 /* OpConvertUToPtr */, {t_ptr_psb_u32_s4, base_ptr, root});
    std::vector<uint32_t> w;
    const bool chain = !(translator_ab() & kTranslatorAbLegacyRootLoad);  // as in emit_root_load
    uint32_t ep0 = 0;
    for (uint32_t k = 0; k < words; ++k) {
        const uint32_t ep = spv.alloc_id();
        if (chain && k > 0) {
            spv.emit_op(67 /* OpPtrAccessChain */, {t_ptr_psb_u32_s4, ep, ep0, spv.const_u32(k)});
        } else {
            const uint32_t idx = k == 0 ? widx : op2(128, t_u32, widx, spv.const_u32(k));
            spv.emit_op(67 /* OpPtrAccessChain */, {t_ptr_psb_u32_s4, ep, base_ptr, idx});
        }
        if (k == 0) ep0 = ep;
        const uint32_t v = spv.alloc_id();
        spv.emit_op(61 /* OpLoad */, {t_u32, v, ep, 0x2 /* Aligned */, 4});
        w.push_back(v);
    }
    uint32_t v_mem = w[0];
    if (words > 1) {
        v_mem = spv.alloc_id();
        Words ops{rt, v_mem};
        ops.insert(ops.end(), w.begin(), w.end());
        spv.emit_op(80 /* OpCompositeConstruct */, ops);
    }
    spv.emit_op(249 /* OpBranch */, {l_merge});
    spv.add_label_id(l_merge);
    const uint32_t out = spv.alloc_id();
    spv.emit_op(245 /* OpPhi */, {rt, out, v_view, l_view, v_mem, l_mem});
    spv.emit_op(254 /* OpReturnValue */, {out});
    spv.end_function();
}

// Pointer to the first scalar/vector inside an aggregate local (LLVM stores to an array/struct base
// address mean element 0): descends with index-0 access chains. Returns {ptr, elem spv type}.
// With want_bits, also descends into vector component 0 when the vector is wider than the access
// (a scalar store to the address of a float4 writes its .x).
std::pair<uint32_t, uint32_t> AirLowering::first_leaf_ptr(const LocalPtrRef& lp, uint32_t want_bits, uint32_t* steps) {
    uint32_t ptr = lp.spv_ptr, ty = lp.elem_spv_type, at = lp.elem_air_type;
    for (int depth = 0; depth < 8 && at < mod.types.size(); ++depth) {
        const auto& t = mod.types[at];
        const bool wg_u32_arr = t.kind == AirType::Array && wg_u32_spv_arr_types.count(ty);
        const bool into_vec = t.kind == AirType::Vector && want_bits != 0 && spv.numeric_type_bits(ty) != want_bits;
        if ((t.kind != AirType::Array && t.kind != AirType::Struct && !into_vec) || t.elems.empty()) break;
        at = t.elems[0];
        ty = wg_u32_arr ? t_u32 : map_type(at);
        uint32_t ac = spv.alloc_id();
        spv.emit_op(65 /* OpAccessChain */, {spv.type_pointer(lp.storage, ty), ac, ptr, spv.const_u32(0)});
        ptr = ac;
        if (steps) ++*steps;
    }
    return {ptr, ty};
}

// MultiLocalPtr helpers. Pointee type of the access, one access chain per root (emitted at the use),
// and "candidate c is selected".
uint32_t AirLowering::multi_elem(const MultiLocalPtr& m) {
    return (m.cands.empty() && m.idxs.empty()) ? m.root_type : m.elem_spv_type;
}

std::vector<uint32_t> AirLowering::multi_chains(const MultiLocalPtr& m) {
    std::vector<uint32_t> out;
    if (!m.cands.empty()) {
        for (const auto& c : m.cands) {
            const uint32_t cet = c.elem_spv_type ? c.elem_spv_type : multi_elem(m);
            const uint32_t pt = spv.type_pointer(c.storage, cet);
            if (c.idxs.empty()) {
                out.push_back(c.root);
                continue;
            }
            const uint32_t ac = spv.alloc_id();
            Words ops{pt, ac, c.root};
            ops.insert(ops.end(), c.idxs.begin(), c.idxs.end());
            spv.emit_op(65 /* OpAccessChain */, ops);
            out.push_back(ac);
        }
        return out;
    }
    const uint32_t pt = spv.type_pointer(m.storage, m.elem_spv_type);
    for (uint32_t root : m.roots) {
        if (m.idxs.empty()) {
            out.push_back(root);
            continue;
        }
        const uint32_t ac = spv.alloc_id();
        Words ops{pt, ac, root};
        ops.insert(ops.end(), m.idxs.begin(), m.idxs.end());
        spv.emit_op(65 /* OpAccessChain */, ops);
        out.push_back(ac);
    }
    return out;
}

uint32_t AirLowering::multi_is(const MultiLocalPtr& m, size_t c) {
    const uint32_t eq = spv.alloc_id();
    spv.emit_op(170 /* OpIEqual */, {t_bool, eq, m.sel, spv.const_u32(static_cast<uint32_t>(c))});
    return eq;
}

// Shape shared by the local pointers `vals` (phi/select operands): same storage, pointee and index
// types when uniform; falls back to per-candidate paths in m.cands when roots/paths differ in outer type
// or index depth while pointing at compatible elements.
std::string AirLowering::multi_shape(const std::vector<uint32_t>& vals, MultiLocalPtr& m, std::vector<uint32_t>& cand_of) {
    bool uniform = true;
    for (size_t i = 0; i < vals.size(); ++i) {
        auto pit = local_paths.find(vals[i]);
        if (pit == local_paths.end() || !local_ptrs.count(vals[i])) {
            return multi_ptrs.count(vals[i]) ? "operand is itself a phi/select of local pointers"
                                             : "operand is not a local pointer defined before its use";
        }
        const LocalPtrPath& p = pit->second;
        const LocalPtrRef& lp = local_ptrs[vals[i]];
        for (uint32_t t : p.idx_types) {
            if (t == 0) return "index of unknown type";
        }
        if (i == 0) {
            m.storage = lp.storage;
            m.elem_spv_type = lp.elem_spv_type;
            m.elem_air_type = lp.elem_air_type;
            m.root_type = p.root_type;
            m.idx_types = p.idx_types;
            m.last_count = p.last_count;
        } else if (lp.storage != m.storage || lp.elem_spv_type != m.elem_spv_type ||
                   p.root_type != m.root_type || p.idx_types != m.idx_types) {
            const bool both_wg = (lp.storage == kSpvStorageWorkgroup) && (m.storage == kSpvStorageWorkgroup);
            const bool both_priv = (lp.storage != kSpvStorageWorkgroup) && (m.storage != kSpvStorageWorkgroup);
            const uint32_t b0 = spv.numeric_type_bits(m.elem_spv_type);
            const uint32_t bi = spv.numeric_type_bits(lp.elem_spv_type);
            const bool compat_elem = lp.elem_spv_type == m.elem_spv_type || (b0 != 0 && b0 == bi);
            if (!((both_wg || both_priv) && compat_elem)) {
                return "operands point into differently typed locals";
            }
            uniform = false;
        } else if (p.last_count != m.last_count) {
            m.last_count = 0;  // no pointer arithmetic on the result (emit_local_gep fails it loudly)
        }
    }
    if (uniform) {
        std::vector<std::vector<uint8_t>> struct_step(vals.size());
        for (size_t i = 0; i < vals.size(); ++i) {
            const LocalPtrPath& p = local_paths[vals[i]];
            struct_step[i].assign(p.idxs.size(), 0);
            uint32_t cur_t = p.root_type;
            for (size_t j = 0; j < p.idxs.size(); ++j) {
                uint32_t op = 0;
                std::vector<uint32_t> ops;
                if (cur_t == 0 || !spv.find_decl(cur_t, op, ops)) break;
                if (op == 30 /* OpTypeStruct */) {
                    struct_step[i][j] = 1;
                    uint32_t cop = 0;
                    std::vector<uint32_t> cv;
                    if (!spv.find_decl(p.idxs[j], cop, cv) || cop != 43 /* OpConstant */ || cv.empty() ||
                        cv[0] >= ops.size()) {
                        return "struct member index is not a constant";
                    }
                    cur_t = ops[cv[0]];
                } else if ((op == 28 || op == 29 || op == 23 || op == 24) && !ops.empty()) {
                    cur_t = ops[0];
                } else {
                    cur_t = 0;
                }
            }
        }
        for (size_t j = 0; j < struct_step[0].size(); ++j) {
            bool at_struct = false;
            for (size_t i = 0; i < vals.size(); ++i) {
                if (j >= struct_step[i].size() || struct_step[i][j] != struct_step[0][j]) {
                    uniform = false;
                    break;
                }
                at_struct = at_struct || struct_step[i][j] != 0;
            }
            if (!uniform) break;
            if (!at_struct) continue;
            const uint32_t first = local_paths[vals[0]].idxs[j];
            for (size_t i = 1; i < vals.size(); ++i) {
                if (local_paths[vals[i]].idxs[j] != first) {
                    uniform = false;
                    break;
                }
            }
            if (!uniform) break;
        }
    }
    if (uniform) {
        for (size_t i = 0; i < vals.size(); ++i) {
            const uint32_t root = local_paths[vals[i]].root;
            auto it = std::find(m.roots.begin(), m.roots.end(), root);
            if (it == m.roots.end()) {
                m.roots.push_back(root);
                it = m.roots.end() - 1;
            }
            cand_of.push_back(static_cast<uint32_t>(it - m.roots.begin()));
        }
        return "";
    }
    for (size_t i = 0; i < vals.size(); ++i) {
        const LocalPtrPath& p = local_paths[vals[i]];
        const LocalPtrRef& lp = local_ptrs[vals[i]];
        MultiLocalCand c;
        c.root = p.root;
        c.storage = lp.storage;
        c.idxs = p.idxs;
        c.idx_types = p.idx_types;
        c.elem_spv_type = lp.elem_spv_type;
        c.elem_air_type = lp.elem_air_type;
        c.last_count = p.last_count;
        c.last_struct = p.last_struct;
        c.last_field = p.last_field;
        m.cands.push_back(std::move(c));
        cand_of.push_back(static_cast<uint32_t>(i));
    }
    return "";
}

// Underlying alloca/global value of a local pointer value; ~0u when it is not one, ~1u for a phi/select
// of local pointers.
uint32_t AirLowering::static_local_root(uint32_t vid, int depth) {
    if (vid >= mod.values.size() || depth > 64) return ~0u;
    if (auto sp = same_ptr_phis.find(vid); sp != same_ptr_phis.end()) return static_local_root(sp->second, depth + 1);
    if (lp_root_memo.empty()) lp_root_memo.assign(mod.values.size(), ~2u);
    if (lp_root_memo[vid] != ~2u) return lp_root_memo[vid];
    lp_root_memo[vid] = ~0u;  // cycle guard (loop phis): provisionally "not local"
    uint32_t r = ~0u;
    auto finish = [&](uint32_t x) { return lp_root_memo[vid] = x; };
    if (alloca_vars.count(vid) || global_priv_vars.count(vid)) return finish(vid);
    const AirValue& v = mod.values[vid];
    if ((v.ce_rec_code == 12 || v.ce_rec_code == 20 || (v.ce_rec_code == 11 && v.ce_opcode == 11)) &&
        !v.elems.empty()) {
        return finish(static_local_root(v.elems[0], depth + 1));
    }
    if (lp_inst_of_val.empty()) {
        lp_inst_of_val.assign(mod.values.size(), -1);
        for (size_t ii = 0; ii < mod.insts.size(); ++ii) {
            const uint32_t d = mod.insts[ii].val_idx;
            if (d != ~0u && d < lp_inst_of_val.size()) lp_inst_of_val[d] = static_cast<int32_t>(ii);
        }
    }
    if (lp_inst_of_val[vid] < 0) return finish(~0u);
    const AirInst& di = mod.insts[static_cast<size_t>(lp_inst_of_val[vid])];
    if (di.rec_code == 43 /* GEP */ || (di.rec_code == 3 /* CAST */ && di.op_kind == 11 /* BITCAST */)) {
        return finish(di.args.empty() ? ~0u : static_local_root(di.args[0], depth + 1));
    }
    if (di.rec_code == 16 /* PHI */) {
        for (const auto& in : di.phi_incoming) {
            if (in.first >= 0 && static_local_root(static_cast<uint32_t>(in.first), depth + 1) != ~0u) r = ~1u;
        }
    } else if ((di.rec_code == 29 || di.rec_code == 5 /* SELECT */) && di.args.size() >= 2) {
        // A local pointer or null (a bounds-checked read, lower_select): the local's own root.
        for (int k = 0; k < 2; ++k) {
            const uint32_t o = di.args[1 - k];
            if (o < mod.values.size() && mod.values[o].kind == AirValue::Const &&
                (mod.values[o].is_null || mod.values[o].is_undef)) {
                const uint32_t lr = static_local_root(di.args[k], depth + 1);
                if (lr != ~0u) return finish(lr);
            }
        }
        // Both arms local pointers into the SAME root: transparent for root resolution — a phi incoming that
        // selects one of several indices into one alloca (Cronos UE5 compute, 256 modules of the SM5 corpus:
        // if-else-if chains picking lookup-table rows of one local array). Different roots stay unsupported:
        // the phi machinery would need a run-time root selection on the edge, which it does not implement.
        const uint32_t ra = static_local_root(di.args[0], depth + 1);
        const uint32_t rb = static_local_root(di.args[1], depth + 1);
        if (ra != ~0u && ra != ~1u && ra == rb) return finish(ra);
        if (ra != ~0u || rb != ~0u) r = ~1u;
    }
    return finish(r);
}

uint32_t AirLowering::root_var_of(uint32_t root_vid) {
    if (auto it = alloca_vars.find(root_vid); it != alloca_vars.end()) return it->second;
    if (auto it = global_priv_vars.find(root_vid); it != global_priv_vars.end()) return it->second;
    return 0;
}

bool AirLowering::is_nonneg(uint32_t vid) {
    if (nonneg_val.empty()) {
        const size_t n = mod.values.size();
        nonneg_val.assign(n, 0);
        std::vector<int32_t> def(n, -1);
        for (size_t ii = 0; ii < mod.insts.size(); ++ii) {
            const uint32_t d = mod.insts[ii].val_idx;
            if (d != ~0u && d < n) def[d] = static_cast<int32_t>(ii);
        }
        static const char* const kIdBuiltins[] = {
            "air.thread_position_in_grid", "air.thread_position_in_threadgroup", "air.threadgroup_position_in_grid",
            "air.thread_index_in_threadgroup", "air.threads_per_threadgroup", "air.threadgroups_per_grid",
            "air.threads_per_grid", "air.thread_index_in_simdgroup", "air.simdgroup_index_in_threadgroup",
            "air.thread_index_in_quadgroup", "air.threads_per_simdgroup", "air.simdgroups_per_threadgroup", "air.vertex_id", "air.instance_id",
            "air.base_vertex", "air.base_instance", "air.render_target_array_index", "air.viewport_array_index",
            "air.sample_id", "air.primitive_id"};
        for (size_t v = 0; v < n; ++v) {
            const AirValue& av = mod.values[v];
            if (def[v] >= 0) {
                nonneg_val[v] = 1;  // optimistic
            } else if (av.kind == AirValue::Const) {
                nonneg_val[v] = av.ce_rec_code == 0 && (av.is_undef || av.is_null || (av.elems.empty() && av.i_val >= 0));
            } else if (av.kind == AirValue::Param) {
                for (const auto& pm : mod.param_meta) {
                    if (pm.arg_idx != av.param_idx) continue;
                    for (const char* b : kIdBuiltins) nonneg_val[v] |= pm.semantic == b;
                }
            }
        }
        auto nn = [&](uint32_t a) { return a < n && nonneg_val[a] != 0; };
        auto const_at_least = [&](uint32_t a, int64_t lo) {
            return a < n && mod.values[a].kind == AirValue::Const && mod.values[a].ce_rec_code == 0 &&
                   mod.values[a].elems.empty() && !mod.values[a].is_undef && mod.values[a].i_val >= lo;
        };
        // Scalar local allocas (MSL `int u_xlati9 = 0; while (...) { ... u_xlati9 += 1; }`): a single-word alloca
        // that never escapes (only direct LOAD / STORE) is non-negative if every stored value is non-negative.
        std::vector<std::vector<uint32_t>> alloca_stores;
        std::vector<uint8_t> alloca_scalar_ok;
        if (!alloca_vars.empty()) {
            alloca_stores.resize(n);
            alloca_scalar_ok.assign(n, 0);
            for (const auto& [av, _] : alloca_vars) {
                if (av < n) {
                    const uint32_t et = mod.values[av].local_alloca_elem_air_type;
                    if (et < mod.types.size() && mod.types[et].kind == AirType::Int && mod.types[et].bits <= 32) {
                        alloca_scalar_ok[av] = 1;
                    }
                }
            }
            for (const AirInst& in : mod.insts) {
                if (in.rec_code == 20 /* LOAD */ && !in.args.empty() && in.args[0] < n && alloca_scalar_ok[in.args[0]]) {
                    continue;
                }
                if ((in.rec_code == 44 || in.rec_code == 24) /* STORE */ && in.args.size() >= 2) {
                    // [ptr, val] in every producer (decoder, msl_to_air, rt link). An alloca's own address stored
                    // somewhere escapes: it falls to the loop below like any other use.
                    const uint32_t p = in.args[0], val = in.args[1];
                    if (p < n && alloca_scalar_ok[p] && val < n && !alloca_scalar_ok[val]) {
                        alloca_stores[p].push_back(val);
                        continue;
                    }
                }
                for (uint32_t arg : in.args) {
                    if (arg < n && alloca_scalar_ok[arg]) alloca_scalar_ok[arg] = 0;
                }
                for (const auto& inc : in.phi_incoming) {
                    if (inc.first >= 0 && static_cast<size_t>(inc.first) < n && alloca_scalar_ok[inc.first]) {
                        alloca_scalar_ok[inc.first] = 0;
                    }
                }
            }
        }
        for (bool changed = true; changed;) {
            changed = false;
            for (const AirInst& in : mod.insts) {
                const uint32_t v = in.val_idx;
                if (v == ~0u || v >= n || nonneg_val[v] == 0) continue;
                const auto& a = in.args;
                bool ok = false;
                switch (in.rec_code) {
                    case 20: /* LOAD */
                        if (!a.empty() && a[0] < n && !alloca_scalar_ok.empty() && alloca_scalar_ok[a[0]] &&
                            !alloca_stores[a[0]].empty()) {
                            ok = true;
                            for (uint32_t sv : alloca_stores[a[0]]) ok = ok && nn(sv);
                        }
                        break;
                    case 3: /* CAST */
                        // 0 trunc, 1 zext, 2 sext, 3 fptoui
                        ok = in.op_kind == 1 || in.op_kind == 3 ||
                             ((in.op_kind == 0 || in.op_kind == 2) && !a.empty() && nn(a[0]));
                        break;
                    case 2: /* BINOP */
                        if (a.size() < 2) break;
                        switch (in.op_kind) {
                            case 0: case 2: case 4: case 7: case 11: case 12:  // add mul sdiv shl or xor
                                ok = nn(a[0]) && nn(a[1]);
                                break;
                            case 10: ok = nn(a[0]) || nn(a[1]); break;                    // and
                            case 8: ok = const_at_least(a[1], 1) || nn(a[0]); break;      // lshr
                            case 3: ok = const_at_least(a[1], 2) || nn(a[0]); break;      // udiv
                            case 5: ok = nn(a[1]) || nn(a[0]); break;                     // urem
                            case 6: case 9: ok = nn(a[0]); break;                         // srem ashr
                            default: break;                                               // sub
                        }
                        break;
                    case 29: case 5: /* SELECT */
                        ok = a.size() >= 2 && nn(a[0]) && nn(a[1]);
                        break;
                    case 16: /* PHI */
                        ok = !in.phi_incoming.empty();
                        for (const auto& inc : in.phi_incoming) ok = ok && inc.first >= 0 && nn(static_cast<uint32_t>(inc.first));
                        break;
                    case 6: /* EXTRACTELT */
                        ok = !a.empty() && nn(a[0]);
                        break;
                    case 34: /* CALL */ {
                        if (in.callee_val_idx >= n) break;
                        const std::string& cn = mod.values[in.callee_val_idx].name;
                        if (cn.rfind("air.get_", 0) == 0) {
                            ok = true;  // texture width/height/depth/array size/mip count
                        } else if (cn.rfind("llvm.umin", 0) == 0 || cn.rfind("air.min.u", 0) == 0 ||
                                   cn.rfind("llvm.smax", 0) == 0 || cn.rfind("air.max.s", 0) == 0) {
                            ok = a.size() >= 2 && (nn(a[0]) || nn(a[1]));
                        } else if (cn.rfind("llvm.smin", 0) == 0 || cn.rfind("air.min.s", 0) == 0 ||
                                   cn.rfind("llvm.umax", 0) == 0 || cn.rfind("air.max.u", 0) == 0) {
                            ok = a.size() >= 2 && nn(a[0]) && nn(a[1]);
                        }
                        break;
                    }
                    default:
                        break;
                }
                if (!ok) {
                    nonneg_val[v] = 0;
                    changed = true;
                }
            }
        }
    }
    return vid < nonneg_val.size() && nonneg_val[vid] != 0;
}

// Defining instruction of an instruction value (nullptr for constants, params, globals).
const AirInst* AirLowering::def_of(uint32_t vid) {
    if (lp_inst_of_val.empty()) {
        lp_inst_of_val.assign(mod.values.size(), -1);
        for (size_t ii = 0; ii < mod.insts.size(); ++ii) {
            const uint32_t d = mod.insts[ii].val_idx;
            if (d != ~0u && d < lp_inst_of_val.size()) lp_inst_of_val[d] = static_cast<int32_t>(ii);
        }
    }
    if (vid >= lp_inst_of_val.size() || lp_inst_of_val[vid] < 0) return nullptr;
    return &mod.insts[static_cast<size_t>(lp_inst_of_val[vid])];
}

// Pointer value into Metal `constant` memory (addrspace 2). GEP values carry their source element type, so the
// address space comes from the GEP's base.
bool AirLowering::is_constant_ptr(uint32_t vid) {
    for (int depth = 0; depth < 32 && vid < mod.values.size(); ++depth) {
        const AirInst* d = def_of(vid);
        if (d != nullptr && d->rec_code == 43 /* GEP */ && !d->args.empty()) {
            vid = d->args[0];
            continue;
        }
        const uint32_t t = mod.values[vid].type_id;
        return t < mod.types.size() && mod.types[t].kind == AirType::Pointer && mod.types[t].addrspace == 2;
    }
    return false;
}

// Whether memory may be read or written through the pointer value `vid`. False when only texture and sampler calls take
// it: Metal's handles are pointers in AIR, the shader reads them from an argument buffer and hands them on, and their
// "address" is a slot number, which needs no guard (half of the guards in RoboCop's material shaders, 2026-12-19). Every
// other consumer guards an address without one by itself, so a wrong "false" costs instructions, not safety.
bool AirLowering::ptr_read_through(uint32_t vid) {
    if (ptr_read_val.empty()) {
        const size_t n = mod.values.size();
        ptr_read_val.assign(n, 0);
        auto mark = [&](uint32_t a) {
            if (a < n) ptr_read_val[a] = 1;
        };
        // Backwards, so that a bitcast's result is known before its source (a phi marks its sources either way).
        for (size_t ii = mod.insts.size(); ii-- > 0;) {
            const AirInst& in = mod.insts[ii];
            if (in.rec_code == 34 /* CALL */ && in.callee_val_idx < n) {
                const std::string& cn = mod.values[in.callee_val_idx].name;
                if (cn.rfind("air.", 0) == 0 && (cn.find("texture") != std::string::npos ||
                                                  cn.find("_depth_") != std::string::npos ||
                                                  cn.find("sampler") != std::string::npos)) {
                    continue;
                }
            }
            if (in.rec_code == 3 /* CAST */ && in.op_kind == 11 /* bitcast */ && in.val_idx < n &&
                ptr_read_val[in.val_idx] == 0) {
                continue;
            }
            for (uint32_t a : in.args) mark(a);
            for (const auto& inc : in.phi_incoming) {
                if (inc.first >= 0) mark(static_cast<uint32_t>(inc.first));
            }
        }
    }
    return vid >= ptr_read_val.size() || ptr_read_val[vid] != 0;
}

// A <2 / 4 x 32-bit> load whose every use is extractelement with a run-time index, in the load's own block (so no spill or
// phi asks for the vector). "data[i >> 2][i & 3]" on a float4 array, the usual way to keep scalars in a constant buffer.
bool AirLowering::lane_load_wanted(uint32_t vid) {
    const size_t n = mod.values.size();
    if (lane_load_val.empty()) {
        lane_load_val.assign(n + 1, 0);
        std::vector<uint32_t> load_bb(n, UINT32_MAX);
        std::vector<uint8_t> takes(n, 0), other(n, 0);
        for (const AirInst& in : mod.insts) {
            if (in.rec_code != 20 /* LOAD */ || in.val_idx >= n || in.explicit_type >= mod.types.size()) continue;
            const AirType& t = mod.types[in.explicit_type];
            if (t.kind != AirType::Vector || (t.count != 2 && t.count != 4) || t.elems.empty() ||
                t.elems[0] >= mod.types.size()) {
                continue;
            }
            const AirType& e = mod.types[t.elems[0]];
            if ((e.kind == AirType::Float || e.kind == AirType::Int) && e.bits == 32) load_bb[in.val_idx] = in.bb_idx;
        }
        for (const AirInst& in : mod.insts) {
            const bool take = in.rec_code == 6 /* EXTRACTELT */ && in.args.size() >= 2 && in.args[0] < n && in.args[1] < n &&
                              in.args[0] != in.args[1] && load_bb[in.args[0]] == in.bb_idx &&
                              mod.values[in.args[1]].kind != AirValue::Const;
            for (size_t k = 0; k < in.args.size(); ++k) {
                const uint32_t a = in.args[k];
                if (a >= n) continue;
                if (take && k == 0) {
                    if (takes[a] < 255) ++takes[a];
                } else {
                    other[a] = 1;
                }
            }
            for (const auto& inc : in.phi_incoming) {
                if (inc.first >= 0 && static_cast<size_t>(inc.first) < n) other[static_cast<size_t>(inc.first)] = 1;
            }
        }
        for (size_t v = 0; v < n; ++v) {
            // As many single words as the vector has, or more, would read no less than the vector.
            lane_load_val[v] = load_bb[v] != UINT32_MAX && takes[v] != 0 && takes[v] < 3 && other[v] == 0;
        }
    }
    return vid < n && lane_load_val[vid] != 0;
}

// Leaves the load out and remembers where its words are, when its address already has a run-time part: the driver cannot
// keep such a load in its preamble, reads all four words in every pixel and picks one with three selects. No Man's Sky's
// terrain reflection shader does that 54 times a pixel (2026-12-19). At a constant offset the words become shader constants,
// and the selects are cheaper than a read: left as it is.
bool AirLowering::try_lane_load(const AirInst& inst, uint64_t align) {
    const AirValue& pv = mod.values[inst.args[0]];
    const uint32_t root = pv.guarded_dyn_signed ? pv.guarded_dyn_base : pv.guarded_root;
    const uint32_t dyn = pv.guarded_dyn_signed ? 0 : pv.guarded_dyn;
    if (root == 0 || (!pv.guarded_dyn_signed && dyn == 0) || (pv.guarded_off & 3u) != 0 || !lane_load_wanted(inst.val_idx)) {
        return false;
    }
    const AirType& t = mod.types[inst.explicit_type];
    LaneLoad l;
    l.elem_air_t = t.elems[0];
    l.root = root;
    l.off = pv.guarded_off;
    l.dyn = dyn;
    l.lanes = static_cast<uint32_t>(t.count);
    l.align = align;
    lane_loads[inst.val_idx] = l;
    return true;
}

// How many low bits of an integer value are surely zero (0 = not known).
uint32_t AirLowering::low_zero_bits(uint32_t vid, int depth) {
    if (depth > 8 || vid >= mod.values.size()) return 0;
    const AirValue& v = mod.values[vid];
    if (v.kind == AirValue::Const) {
        if (v.ce_rec_code != 0 || !v.elems.empty() || v.is_undef) return 0;
        const uint64_t u = static_cast<uint64_t>(v.i_val);
        return v.is_null || u == 0 ? 32u : std::min<uint32_t>(32u, static_cast<uint32_t>(std::countr_zero(u)));
    }
    const AirInst* d = def_of(vid);
    if (d == nullptr || d->args.empty()) return 0;
    if (d->rec_code == 3 /* CAST */) return d->op_kind <= 2 /* trunc zext sext */ ? low_zero_bits(d->args[0], depth + 1) : 0;
    if (d->rec_code != 2 /* BINOP */ || d->args.size() < 2) return 0;
    const uint32_t a = low_zero_bits(d->args[0], depth + 1);
    switch (d->op_kind) {
        case 0: case 1: case 11: case 12:  // add sub or xor
            return a == 0 ? 0 : std::min(a, low_zero_bits(d->args[1], depth + 1));
        case 2: return std::min(32u, a + low_zero_bits(d->args[1], depth + 1));  // mul
        case 10: return std::max(a, low_zero_bits(d->args[1], depth + 1));       // and
        case 7: {                                                                // shl
            const AirValue& s = mod.values[d->args[1]];
            if (s.kind != AirValue::Const || s.ce_rec_code != 0 || s.is_undef || s.i_val < 0 || s.i_val > 31) return a;
            return std::min<uint32_t>(32u, a + static_cast<uint32_t>(s.i_val));
        }
        default: return 0;
    }
}

// The value has a guarded address that may be used in the block being written.
bool AirLowering::has_guard_here(uint32_t vid) const {
    return vid < mod.values.size() && mod.values[vid].guarded_spv_id != 0 &&
           !(struct_spill && vid < spill_escapes.size() && spill_escapes[vid] && spill_def_bb[vid] != spill_cur_bb);
}

// An instruction's value may be used in the block being written although nothing there used it before (a structured CFG
// moves blocks: spill_escapes knows only the uses the shader has).
bool AirLowering::usable_here(uint32_t vid) const {
    if (!struct_spill || vid >= spill_def_bb.size()) return true;
    const uint32_t d = spill_def_bb[vid];
    if (d == UINT32_MAX || d == 0 || d == spill_cur_bb || spill_escapes[vid]) return true;
    for (uint32_t x = spill_cur_bb, steps = 0; x < struct_place_parent.size() && steps <= mod.num_bbs; ++steps) {
        if (x == d) return true;
        x = struct_place_parent[x];
    }
    return false;
}

// The guard of `select %in_range, ptr %p, ptr null` where the shader checks other fields of the same element too: one check for
// all of them, whose results the selects of one block share. false = the select's own check it is.
bool AirLowering::field_guard(const AirInst& inst) {
    if (!field_checks_known) {
        field_checks_known = true;
        if (!(translator_ab() & kTranslatorAbOwnChecks)) {
            // A vertex the game decodes itself lies in its buffer as a whole; a kernel's neighbours are a plain list.
            const bool runs = (translator_ab() & kTranslatorAbJoinedRuns) != 0 && fn.stage == ShaderStage::Vertex;
            field_checks = FieldChecks(mod).find(runs ? kJoinedRunWords : 0u, (translator_ab() & kTranslatorAbCastEndsReads) == 0);
        }
    }
    const auto it = field_checks.find(inst.val_idx);
    if (it == field_checks.end()) return false;
    const FieldCheck& f = it->second;
    if (f.buffer >= mod.values.size() || !has_guard_here(f.buffer) || !usable_here(f.base) || !usable_here(f.words)) return false;
    const AirValue& p = mod.values[f.buffer];
    if (p.guard_mask == 0 || p.guarded_root == 0 || p.guarded_dyn != 0) return false;
    const uint32_t off = p.guarded_off;
    if (uint64_t{off} + 4u * (f.span + 1) > kMaxGuardedOffsetDyn) return false;
    FieldGroup& g = field_groups[f.group];
    if (g.block != spv.blocks_begun() || g.of_root != p.guarded_root || g.of_mask != p.guard_mask) {
        g.block = spv.blocks_begun();
        g.of_root = p.guarded_root;
        g.of_mask = p.guard_mask;
        auto op = [&](uint32_t code, uint32_t t, uint32_t a, uint32_t b) {
            const uint32_t r = spv.alloc_id();
            spv.emit_op(code, {t, r, a, b});
            return r;
        };
        auto u32_of = [&](uint32_t vid) {
            const uint32_t id = get_val(vid);
            return index_u32(id, mod.values[vid].spv_type != 0 ? mod.values[vid].spv_type : t_u32);
        };
        uint32_t at = u32_of(f.base);
        if (f.first != 0) at = op(128 /* OpIAdd */, t_u32, at, spv.const_u32(f.base_bytes ? 4 * f.first : f.first));
        uint32_t end = u32_of(f.words);
        if (f.span != 0) {
            const uint32_t most = spv.alloc_id();
            spv.emit_op(12 /* OpExtInst */, {t_u32, most, glsl_ext, 41 /* UMax */, end, spv.const_u32(f.span)});
            end = op(130 /* OpISub */, t_u32, most, spv.const_u32(f.span));
        }
        // Nothing of the null buffer is in range: then the number needs no mask of its own. The length is the same for a whole
        // draw or dispatch as a rule, and so is this.
        const uint32_t all = spv.const_u32(0xFFFFFFFFu);
        if (p.guard_mask != all) {
            const uint32_t real = op(170 /* OpIEqual */, t_bool, p.guard_mask, all);
            const uint32_t e = spv.alloc_id();
            spv.emit_op(169 /* OpSelect */, {t_u32, e, real, end, spv.const_u32(0)});
            end = e;
        }
        // A number that comes in bytes is compared in bytes ((at >> 2) < end is at < 4 * end): the address wants bytes again, and
        // what is divided behind the select is a mask at most.
        if (f.base_bytes) end = op(196 /* OpShiftLeftLogical */, t_u32, end, spv.const_u32(2));
        g.in_range = op(176 /* OpULessThan */, t_bool, at, end);
        g.words = spv.alloc_id();
        spv.emit_op(169 /* OpSelect */, {t_u32, g.words, g.in_range, at, spv.const_u32(0)});
        if (f.base_bytes) g.words = op(194 /* OpShiftRightLogical */, t_u32, g.words, spv.const_u32(2));
        g.root = p.guarded_root;
        g.mask = p.guard_mask;
        if (!f.reads) {
            g.root = spv.alloc_id();
            spv.emit_op(169 /* OpSelect */, {t_u64, g.root, g.in_range, p.guarded_root, null_bda});
            g.mask = spv.alloc_id();
            spv.emit_op(169 /* OpSelect */, {t_u32, g.mask, g.in_range, all, spv.const_u32(kDynNullWordMask)});
        }
    }
    uint32_t addr = g.root;
    if (off != 0) {
        addr = spv.alloc_id();
        spv.emit_op(128 /* OpIAdd */, {t_u64, addr, g.root, spv.const_u64(off)});
    }
    AirValue& d = mod.values[inst.val_idx];
    d.is_physical_ptr = true;
    d.guarded_spv_id = addr;
    d.guarded_off = off;
    d.guarded_root = g.root;
    d.guarded_dyn = 0;
    d.guarded_dyn_zeros = 0;
    d.guarded_dyn_signed = false;
    d.guarded_dyn_base = 0;
    d.guard_mask = g.mask;
    d.zero_unless = f.reads ? g.in_range : 0;
    field_words[inst.val_idx] = g.words;
    return true;
}

// `select %in_range, ptr %p, ptr null`, the bounds check of Metal's shader converter (and a select of two guarded
// pointers): the result takes the guard of what was picked, nil being the null buffer with its mask. Before, the sum of
// the unguarded select and its index was tested again at every access; a large index added to nil even passed that
// test. Fills the result's guard (its value itself is the caller's); false = no guard, every use tests by itself.
// `select %in_range, ptr %address, ptr inttoptr (i64 1024)`, the checked WRITE of Metal's shader converter:
//     %a = getelementptr i32, ptr %buffer, i64 (sext %i)
//     %q = select (icmp ult i32 (shl %i, 2), %bytes), ptr %a, ptr inttoptr (i64 1024)
//     store i32 %v, ptr %q
// select_guard below knows no address with a run-time index, so such a select had no guard and every store through it ran
// the whole test of store_addr on the selected address (is it valid, is it inside the null buffer: 9 operations) although
// %a had its buffer's guard already. Here the select keeps %a's address and guard, and its mask says "write sink" where the
// check fails; store_addr_of looks at the mask alone. The writes are the same: where the check fails the store went to the
// sink before too (1024 is no valid address), and so it did where the buffer is nil; where it passes the address is %a's,
// which a store through %a itself trusts in the same way. Only for a select that nothing but stores take as their address:
// nothing else reads the guard given here. 180 kernels of Assassin's Creed Shadows have such writes (0.9 % of the kernels'
// instructions, offline Turnip, 2026-12-24). false = not this form.
bool AirLowering::checked_store_guard(const AirInst& inst, uint32_t cond) {
    if (translator_ab() & kTranslatorAbFullStoreTest) return false;
    if (store_only.empty()) {
        store_only.assign(mod.values.size(), 0);
        std::vector<uint8_t> other(mod.values.size(), 0);
        for (const AirInst& in : mod.insts) {
            const bool store = in.rec_code == 44 || in.rec_code == 24;
            for (size_t a = 0; a < in.args.size(); ++a) {
                const uint32_t v = in.args[a];
                if (v >= mod.values.size() || in.names_block(a)) continue;
                (store && a == 0 ? store_only : other)[v] = 1;
            }
            for (const auto& from : in.phi_incoming) {
                if (from.first >= 0 && static_cast<uint64_t>(from.first) < other.size()) other[static_cast<size_t>(from.first)] = 1;
            }
        }
        for (size_t v = 0; v < other.size(); ++v) {
            if (other[v]) store_only[v] = 0;
        }
    }
    if (!store_only[inst.val_idx]) return false;
    const auto no_address = [&](uint32_t vid) {  // nil, or a constant below every address a buffer can have
        const AirValue& v = mod.values[vid];
        if (v.kind != AirValue::Const) return false;
        if (v.is_null || v.is_undef) return true;
        if (v.ce_rec_code != 11 /* CE_CAST */ || v.ce_opcode != 10 /* inttoptr */ || v.elems.empty() || v.elems[0] >= mod.values.size()) {
            return false;
        }
        const AirValue& c = mod.values[v.elems[0]];
        return c.kind == AirValue::Const && c.ce_rec_code == 0 && !c.is_undef && c.elems.empty() &&
               (c.is_null || (c.i_val >= 0 && static_cast<uint64_t>(c.i_val) < kMinValidAddr));
    };
    for (int k = 0; k < 2; ++k) {
        const uint32_t pv = inst.args[k], cv = inst.args[1 - k];
        if (pv >= mod.values.size() || cv >= mod.values.size() || !no_address(cv)) continue;
        if (local_ptrs.count(pv) || multi_ptrs.count(pv) || !has_guard_here(pv)) continue;
        const AirValue s = mod.values[pv];
        if (s.guard_mask == 0 || s.guarded_root == 0) continue;
        const uint32_t nil_mask = spv.const_u32(kDynNullWordMask);
        const uint32_t mask = spv.alloc_id();
        spv.emit_op(169 /* OpSelect */, {t_u32, mask, cond, k == 0 ? s.guard_mask : nil_mask, k == 0 ? nil_mask : s.guard_mask});
        AirValue& d = mod.values[inst.val_idx];
        copy_guard(d, s);
        d.guard_mask = mask;
        d.zero_unless = 0;
        d.is_physical_ptr = true;
        return true;
    }
    return false;
}

bool AirLowering::select_guard(const AirInst& inst, uint32_t cond) {
    if (inst.val_idx >= mod.values.size() || null_bda == 0 || spv.result_type_of(cond) != t_bool) return false;
    if (field_guard(inst)) return true;
    if (checked_store_guard(inst, cond)) return true;
    struct Side {
        uint32_t root = 0, mask = 0, off = 0;
        bool nil = false;
    } s[2];
    for (int k = 0; k < 2; ++k) {
        const uint32_t vid = inst.args[k];
        if (vid >= mod.values.size() || local_ptrs.count(vid) || multi_ptrs.count(vid)) return false;
        const AirValue& v = mod.values[vid];
        if (v.kind == AirValue::Const && (v.is_null || v.is_undef)) {
            s[k] = {null_bda, spv.const_u32(kDynNullWordMask), 0, true};
        } else if (has_guard_here(vid) && v.guard_mask != 0 && v.guarded_root != 0 && v.guarded_dyn == 0) {
            s[k] = {v.guarded_root, v.guard_mask, v.guarded_off, false};
        } else {
            return false;
        }
    }
    if (s[0].nil && s[1].nil) return false;
    if (!s[0].nil && !s[1].nil && s[0].off != s[1].off) return false;
    const uint32_t off = s[0].nil ? s[1].off : s[0].off;
    const uint32_t root = spv.alloc_id();
    spv.emit_op(169 /* OpSelect */, {t_u64, root, cond, s[0].root, s[1].root});
    const uint32_t mask = spv.alloc_id();
    spv.emit_op(169 /* OpSelect */, {t_u32, mask, cond, s[0].mask, s[1].mask});
    uint32_t addr = root;
    if (off != 0) {
        addr = spv.alloc_id();
        spv.emit_op(128 /* OpIAdd */, {t_u64, addr, root, spv.const_u64(off)});
    }
    AirValue& d = mod.values[inst.val_idx];
    d.is_physical_ptr = true;
    d.guarded_spv_id = addr;
    d.guarded_off = off;
    d.guarded_root = root;
    d.guarded_dyn = 0;
    d.guarded_dyn_zeros = 0;
    d.guarded_dyn_signed = false;
    d.guarded_dyn_base = 0;
    d.guard_mask = mask;
    return true;
}

// u32 form of an index value id of spv type `t` (GEP indices are i32 / i64; arithmetic on them is modulo 2^32 here).
uint32_t AirLowering::index_u32(uint32_t id, uint32_t t) {
    if (t == t_u32) return id;
    const uint32_t r = spv.alloc_id();
    spv.emit_op(t == t_i32 ? 124 /* OpBitcast */ : 113 /* OpUConvert */, {t_u32, r, id});
    return r;
}

// Array / vector index clamped to [0, cnt - 1]. DXIL->AIR speculatively indexes Function/Private arrays at -1
// before an OpSelect (e.g. cs:53f4e96f7f11 CalcSurfelShadow `%41[sext(-1)]`, cs:aa95 `CASCADE[-1]`), which is
// SPIR-V UB and faults/hangs Adreno PVTMEM when spilled.
uint32_t AirLowering::clamped_index(uint32_t arg_vi, uint32_t cnt) {
    const auto& idx_av = mod.values[arg_vi];
    if (idx_av.kind == AirValue::Const && idx_av.ce_rec_code == 0) {
        return spv.const_u32(static_cast<uint32_t>(std::min<uint64_t>(idx_av.u_val, cnt - 1)));
    }
    const uint32_t idx_spv_t = idx_av.spv_type ? idx_av.spv_type : map_type(idx_av.type_id);
    const uint32_t idx_u32 = index_u32(get_val(arg_vi), idx_spv_t);
    const uint32_t clamped = spv.alloc_id();
    spv.emit_op(12 /* OpExtInst */, {t_u32, clamped, glsl_ext, 38 /* UMin */, idx_u32, spv.const_u32(cnt - 1)});
    return clamped;
}

// A descriptor-table index from game data (ADDR_FLOOR): one past what a table can hold (or negative) reads entry 0 instead
// of an address gigabytes past the table. shortcut: entry 0 is some texture, not "nothing"; upgrade with the table length.
uint32_t AirLowering::desc_index_or_zero(uint32_t arg_vi, uint32_t cnt) {
    const auto& idx_av = mod.values[arg_vi];
    const uint32_t idx_spv_t = idx_av.spv_type ? idx_av.spv_type : map_type(idx_av.type_id);
    const uint32_t idx_u32 = index_u32(get_val(arg_vi), idx_spv_t);
    const uint32_t ok = spv.alloc_id(), r = spv.alloc_id();
    spv.emit_op(176 /* OpULessThan */, {t_bool, ok, idx_u32, spv.const_u32(cnt)});
    spv.emit_op(169 /* OpSelect */, {t_u32, r, ok, idx_u32, spv.const_u32(0)});
    return r;
}

uint32_t AirLowering::scaled_wg_u32_index(uint32_t arg_vi, uint32_t word_cnt) {
    const auto& idx_av = mod.values[arg_vi];
    if (idx_av.kind == AirValue::Const && idx_av.ce_rec_code == 0) {
        return spv.const_u32(static_cast<uint32_t>(std::min<uint64_t>(idx_av.u_val / 4, word_cnt - 1)));
    }
    const uint32_t idx_spv_t = idx_av.spv_type ? idx_av.spv_type : map_type(idx_av.type_id);
    const uint32_t idx_u32 = index_u32(get_val(arg_vi), idx_spv_t);
    const uint32_t word = spv.alloc_id();
    spv.emit_op(194 /* OpShiftRightLogical */, {t_u32, word, idx_u32, spv.const_u32(2)});
    const uint32_t clamped = spv.alloc_id();
    spv.emit_op(12 /* OpExtInst */, {t_u32, clamped, glsl_ext, 38 /* UMin */, word, spv.const_u32(word_cnt - 1)});
    return clamped;
}

uint32_t AirLowering::scaled_wg_u32_fold(uint32_t arg_vi) {
    const auto& idx_av = mod.values[arg_vi];
    if (idx_av.kind == AirValue::Const && idx_av.ce_rec_code == 0) {
        return spv.const_u32(static_cast<uint32_t>(idx_av.u_val / 4));
    }
    const uint32_t idx_spv_t = idx_av.spv_type ? idx_av.spv_type : map_type(idx_av.type_id);
    const uint32_t idx_u32 = index_u32(get_val(arg_vi), idx_spv_t);
    const uint32_t word = spv.alloc_id();
    spv.emit_op(194 /* OpShiftRightLogical */, {t_u32, word, idx_u32, spv.const_u32(2)});
    return word;
}

void AirLowering::emit_local_gep(const AirInst& gi) {
    uint32_t base_vi = gi.args[0];
    std::vector<uint32_t> idxs;
    std::vector<uint32_t> idx_types;
    uint32_t cur_air_t = gi.explicit_type;
    uint32_t last_count = 0;  // container size of the last index in idxs (0: struct field / none)
    auto mit = multi_ptrs.find(base_vi);
    // What the base points at in SPIR-V (a bitcast of a local pointer keeps the chain and its pointee).
    const uint32_t base_air = mit != multi_ptrs.end() ? mit->second.elem_air_type : local_ptrs[base_vi].elem_air_type;
    const uint32_t base_spv_t = mit != multi_ptrs.end() ? multi_elem(mit->second) : local_ptrs[base_vi].elem_spv_type;
    const bool base_wg_u32_arr = wg_u32_spv_arr_types.count(base_spv_t) != 0;
    const bool base_wg_u32_elem = base_spv_t == t_u32 && base_air < mod.types.size() &&
                                   mod.types[base_air].kind == AirType::Int && mod.types[base_air].bits == 8;
    bool wg_u32_stepped = false;
    // The first index steps over whole objects of the GEP's source type. The base is either
    //   * an object of that type (same type): index 0 is a no-op; another index is pointer arithmetic, which
    //     a logical pointer can only do inside the array the base is an element of, so it is added to the
    //     base's last array index (`fold`);
    //   * an array / vector of that type viewed as a pointer to its first element (bitcast [N x T]* -> T*):
    //     the first index selects the element and is an ordinary (clamped) array index.
    // Until cache v43 a nonzero first index was always appended as a further access-chain index: right for
    // the array view, wrong element or an invalid chain for real pointer arithmetic, and never clamped.
    const bool same_type = base_air == gi.explicit_type ||
                           (base_air < mod.types.size() && gi.explicit_type < mod.types.size() &&
                            map_type(base_air) == map_type(gi.explicit_type));
    const bool array_view =
        !same_type && base_air < mod.types.size() &&
        (mod.types[base_air].kind == AirType::Array || mod.types[base_air].kind == AirType::Vector) &&
        mod.types[base_air].count > 0 && !mod.types[base_air].elems.empty() &&
        (mod.types[base_air].elems[0] == gi.explicit_type ||
         map_type(mod.types[base_air].elems[0]) == map_type(gi.explicit_type));
    // A pointer to a scalar element of an array seen as a pointer to vectors of that scalar (`half` elements of a
    // threadgroup array written four at a time through a `threadgroup half4*`): the first index steps over that many
    // elements, a second one picks a component. The result is still a pointer to a scalar element.
    uint32_t vec_step = 0;
    if (!same_type && !array_view && gi.explicit_type < mod.types.size() &&
        mod.types[gi.explicit_type].kind == AirType::Vector && !mod.types[gi.explicit_type].elems.empty() &&
        gi.args.size() <= 3 && !base_wg_u32_elem && base_air < mod.types.size() &&
        map_type(mod.types[gi.explicit_type].elems[0]) == base_spv_t) {
        const uint32_t n = mod.types[gi.explicit_type].count;
        vec_step = n == 3 ? 4 : n;  // a 3-component vector takes the room of four
    }
    uint32_t fold = 0;  // u32 id added to the base's last array index (0 = none)
    bool fold_const = false;  // ... and its value, when the index is a constant
    uint64_t fold_n = 0;
    // The struct and field of the last index this GEP adds (UINT32_MAX: the last one is not a struct field).
    uint32_t gep_last_struct = UINT32_MAX, gep_last_field = 0;
    for (size_t k = 1; k < gi.args.size(); ++k) {
        uint32_t iv = get_val(gi.args[k]);
        uint32_t iv_t = 0;
        {
            const auto& raw_av = mod.values[gi.args[k]];
            iv_t = raw_av.spv_type ? raw_av.spv_type : map_type(raw_av.type_id);
        }
        if (k == 1) {
            const auto& idx_av = mod.values[gi.args[k]];
            const bool zero = idx_av.kind == AirValue::Const && idx_av.ce_rec_code == 0 && idx_av.u_val == 0;
            if (array_view && (!zero || gi.args.size() > 2)) {
                const uint32_t cnt = mod.types[base_air].count;
                if (base_wg_u32_arr && cnt >= 4 && (cnt % 4) == 0) {
                    const uint32_t wc = cnt / 4;
                    idxs.push_back(scaled_wg_u32_index(gi.args[k], wc));
                    last_count = wc;
                    wg_u32_stepped = true;
                } else {
                    idxs.push_back(clamped_index(gi.args[k], cnt));
                    last_count = cnt;
                }
                idx_types.push_back(t_u32);
                gep_last_struct = UINT32_MAX;
                continue;
            }
            if (vec_step != 0) {
                const bool c1 = idx_av.kind == AirValue::Const && idx_av.ce_rec_code == 0;
                uint32_t sum = 0;
                if (c1) {
                    fold_n = idx_av.u_val * vec_step;
                } else {
                    sum = spv.alloc_id();
                    spv.emit_op(132 /* OpIMul */, {t_u32, sum, index_u32(iv, iv_t), spv.const_u32(vec_step)});
                }
                fold_const = c1;
                if (gi.args.size() > 2) {
                    const auto& cv = mod.values[gi.args[2]];
                    if (cv.kind == AirValue::Const && cv.ce_rec_code == 0 && c1) {
                        fold_n += cv.u_val;
                    } else {
                        const uint32_t ct = cv.spv_type ? cv.spv_type : map_type(cv.type_id);
                        const uint32_t comp = index_u32(get_val(gi.args[2]), ct);
                        const uint32_t with = spv.alloc_id();
                        spv.emit_op(128 /* OpIAdd */, {t_u32, with, c1 ? spv.const_u32(static_cast<uint32_t>(fold_n)) : sum, comp});
                        sum = with;
                        fold_const = false;
                    }
                }
                if (fold_const && fold_n == 0) fold_const = false;  // the element the base points at
                else fold = fold_const ? spv.const_u32(static_cast<uint32_t>(fold_n)) : sum;
                cur_air_t = base_air;
                break;
            }
            if (zero) continue;  // same object (or a view the access chain already points at)
            if (!same_type) {
                fail_reason = "Pointer arithmetic on a local pointer whose pointee type differs from the GEP's";
                return;
            }
            if (base_wg_u32_elem) {
                fold = scaled_wg_u32_fold(gi.args[k]);
                fold_const = idx_av.kind == AirValue::Const && idx_av.ce_rec_code == 0;
                fold_n = idx_av.u_val / 4;
            } else {
                fold = index_u32(iv, iv_t);
                fold_const = idx_av.kind == AirValue::Const && idx_av.ce_rec_code == 0;
                fold_n = idx_av.u_val;
            }
            continue;
        }
        if (cur_air_t < mod.types.size()) {
            if (mod.types[cur_air_t].kind == AirType::Struct) {
                uint32_t fi = static_cast<uint32_t>(mod.values[gi.args[k]].u_val);
                iv = spv.const_u32(fi);
                iv_t = t_u32;
                last_count = 0;
                gep_last_struct = cur_air_t;
                gep_last_field = fi;
                cur_air_t = (fi < mod.types[cur_air_t].elems.size()) ? mod.types[cur_air_t].elems[fi] : 0;
            } else if (mod.types[cur_air_t].kind == AirType::Array ||
                       mod.types[cur_air_t].kind == AirType::Vector) {
                const uint32_t cnt = mod.types[cur_air_t].count;
                if (cnt >= 4 && (cnt % 4) == 0 && base_wg_u32_arr && cur_air_t == base_air && idxs.empty()) {
                    const uint32_t wc = cnt / 4;
                    iv_t = t_u32;
                    iv = scaled_wg_u32_index(gi.args[k], wc);
                    last_count = wc;
                    wg_u32_stepped = true;
                } else {
                    if (cnt > 0 && gi.args[k] < mod.values.size()) {
                        iv_t = t_u32;
                        iv = clamped_index(gi.args[k], cnt);
                    }
                    last_count = cnt;
                }
                gep_last_struct = UINT32_MAX;
                cur_air_t = mod.types[cur_air_t].elems.empty() ? 0 : mod.types[cur_air_t].elems[0];
            }
        }
        idxs.push_back(iv);
        idx_types.push_back(iv_t);
    }
    // Base's last array index + fold, clamped to that array. False when the base is not an array element.
    auto fold_last = [&](std::vector<uint32_t>& path_idxs, std::vector<uint32_t>& path_types,
                         uint32_t path_last_count) -> bool {
        if (path_idxs.empty() || path_last_count == 0 || path_types.size() != path_idxs.size()) return false;
        const uint32_t sum = spv.alloc_id();
        spv.emit_op(128 /* OpIAdd */, {t_u32, sum, index_u32(path_idxs.back(), path_types.back()), fold});
        const uint32_t clamped = spv.alloc_id();
        spv.emit_op(12 /* OpExtInst */,
                    {t_u32, clamped, glsl_ext, 38 /* UMin */, sum, spv.const_u32(path_last_count - 1)});
        path_idxs.back() = clamped;
        path_types.back() = t_u32;
        return true;
    };
    // A base that is a struct field, moved by a constant number of objects of its own type: the field that many places
    // on, when every field up to it has that type (no padding between them in a non-packed struct, so the byte offset
    // is the same). Metal Shader Converter's vertex functions write consecutive output fields so (RoboCop, UE5:
    // `getelementptr <4 x float>, ptr %retTexcoord0, i64 1` is TEXCOORD1). False otherwise.
    auto step_field = [&](LocalPtrPath& path) -> bool {
        if (!fold_const || fold_n == 0 || path.idxs.empty() || path.last_struct >= mod.types.size()) return false;
        const AirType& st = mod.types[path.last_struct];
        if (st.kind != AirType::Struct || st.packed || path.last_field >= st.elems.size()) return false;
        const uint64_t to = static_cast<uint64_t>(path.last_field) + fold_n;
        if (to >= st.elems.size()) return false;
        for (uint64_t f = path.last_field + 1; f <= to; ++f) {
            if (st.elems[f] != st.elems[path.last_field]) return false;
        }
        path.idxs.back() = spv.const_u32(static_cast<uint32_t>(to));
        path.idx_types.back() = t_u32;
        path.last_field = static_cast<uint32_t>(to);
        return true;
    };
    uint32_t elem_spv_t = (wg_u32_stepped || base_wg_u32_elem) ? t_u32 : map_type(cur_air_t);
    if (mit != multi_ptrs.end()) {
        // GEP of a pointer that selects between locals: same selector, longer index list(s).
        MultiLocalPtr m = mit->second;
        if (!m.cands.empty()) {
            for (auto& c : m.cands) {
                if (fold != 0) {
                    LocalPtrPath tmp{c.root, c.elem_spv_type, c.idxs, c.idx_types, c.last_count, c.last_struct,
                                     c.last_field};
                    if (!fold_last(c.idxs, c.idx_types, c.last_count)) {
                        if (!step_field(tmp)) {
                            fail_reason = "Pointer arithmetic on a phi/select of local pointers that are not array elements";
                            return;
                        }
                        c.idxs = std::move(tmp.idxs);
                        c.idx_types = std::move(tmp.idx_types);
                        c.last_field = tmp.last_field;
                    }
                }
                c.idxs.insert(c.idxs.end(), idxs.begin(), idxs.end());
                c.idx_types.insert(c.idx_types.end(), idx_types.begin(), idx_types.end());
                if (!idxs.empty()) {
                    c.elem_spv_type = elem_spv_t;
                    c.elem_air_type = cur_air_t;
                    c.last_count = last_count;
                    c.last_struct = gep_last_struct;
                    c.last_field = gep_last_field;
                }
            }
            if (!idxs.empty()) {
                m.elem_spv_type = elem_spv_t;
                m.elem_air_type = cur_air_t;
                m.last_count = last_count;
            }
            mod.values[gi.val_idx].spv_id = m.sel ? m.sel : spv.const_u32(0);
            mod.values[gi.val_idx].spv_type = t_u32;
            multi_ptrs[gi.val_idx] = std::move(m);
            return;
        }
        if (fold != 0 && !fold_last(m.idxs, m.idx_types, m.last_count)) {
            fail_reason = "Pointer arithmetic on a phi/select of local pointers that are not array elements";
            return;
        }
        m.idxs.insert(m.idxs.end(), idxs.begin(), idxs.end());
        m.idx_types.insert(m.idx_types.end(), idx_types.begin(), idx_types.end());
        if (!idxs.empty()) {
            m.elem_spv_type = elem_spv_t;
            m.elem_air_type = cur_air_t;
            m.last_count = last_count;
        }
        mod.values[gi.val_idx].spv_id = m.sel ? m.sel : spv.const_u32(0);
        mod.values[gi.val_idx].spv_type = t_u32;
        multi_ptrs[gi.val_idx] = std::move(m);
        return;
    }
    const LocalPtrRef lp = local_ptrs[base_vi];
    uint32_t sc = lp.storage;
    uint32_t ptr_ty = spv.type_pointer(sc, elem_spv_t);
    if (fold != 0) {
        // Rebuilt from the root: the base's own chain cannot be indexed backwards.
        auto pit = local_paths.find(base_vi);
        LocalPtrPath p;
        if (pit != local_paths.end()) p = pit->second;
        if (pit == local_paths.end() || (!fold_last(p.idxs, p.idx_types, p.last_count) && !step_field(p))) {
            fail_reason = "Pointer arithmetic on a local pointer that is not an array element";
            return;
        }
        p.idxs.insert(p.idxs.end(), idxs.begin(), idxs.end());
        p.idx_types.insert(p.idx_types.end(), idx_types.begin(), idx_types.end());
        if (!idxs.empty()) {
            p.last_count = last_count;
            p.last_struct = gep_last_struct;
            p.last_field = gep_last_field;
        }
        uint32_t ac = spv.alloc_id();
        Words ops_ac{ptr_ty, ac, p.root};
        ops_ac.insert(ops_ac.end(), p.idxs.begin(), p.idxs.end());
        spv.emit_op(65 /* OpAccessChain */, ops_ac);
        local_ptrs[gi.val_idx] = {ac, elem_spv_t, sc, cur_air_t};
        mod.values[gi.val_idx].spv_id = ac;
        local_paths[gi.val_idx] = std::move(p);
        mod.values[gi.val_idx].spv_type = ptr_ty;
        local_ptr_bb[gi.val_idx] = spill_cur_bb;
        return;
    }
    if (auto pit = local_paths.find(base_vi); pit != local_paths.end()) {
        LocalPtrPath p = pit->second;
        p.idxs.insert(p.idxs.end(), idxs.begin(), idxs.end());
        p.idx_types.insert(p.idx_types.end(), idx_types.begin(), idx_types.end());
        if (!idxs.empty()) {
            p.last_count = last_count;
            p.last_struct = gep_last_struct;
            p.last_field = gep_last_field;
        }
        local_paths[gi.val_idx] = std::move(p);
    } else {
        local_paths.erase(gi.val_idx);
    }
    if (idxs.empty()) {
        local_ptrs[gi.val_idx] = lp;
        mod.values[gi.val_idx].spv_id = lp.spv_ptr;
    } else {
        uint32_t ac = spv.alloc_id();
        Words ops_ac{ptr_ty, ac, lp.spv_ptr};
        ops_ac.insert(ops_ac.end(), idxs.begin(), idxs.end());
        spv.emit_op(65 /* OpAccessChain */, ops_ac);
        local_ptrs[gi.val_idx] = {ac, elem_spv_t, sc, cur_air_t};
        mod.values[gi.val_idx].spv_id = ac;
    }
    mod.values[gi.val_idx].spv_type = ptr_ty;
    local_ptr_bb[gi.val_idx] = spill_cur_bb;
}

// Spilled structured CFG: make sure a local pointer used in the current block has a chain emitted here.
void AirLowering::refresh_local_ptr(uint32_t vid, int depth) {
    if (!struct_spill || depth > 16) return;
    if (vid >= spill_escapes.size() || !spill_escapes[vid]) return;
    auto it = local_ptr_bb.find(vid);
    if (it == local_ptr_bb.end() || it->second == spill_cur_bb) return;
    if (vid >= spill_inst_of_val.size() || spill_inst_of_val[vid] < 0) return;
    const AirInst& gi = mod.insts[static_cast<size_t>(spill_inst_of_val[vid])];
    if (gi.rec_code != 43 || gi.args.empty()) return;
    refresh_local_ptr(gi.args[0], depth + 1);
    emit_local_gep(gi);
}

uint32_t AirLowering::ensure_u64(uint32_t spv_id, uint32_t air_tid) {
    if (air_tid < mod.types.size() && mod.types[air_tid].kind == AirType::Int && mod.types[air_tid].bits < 64) {
        uint32_t r = spv.alloc_id();
        spv.emit_op(113 /* OpUConvert */, {t_u64, r, spv_id});
        return r;
    }
    return spv_id;
}

// A GEP index as a 64-bit offset factor. LLVM indices are signed: a[i - 1] with i = 0 is -1, not 4294967295 (until cache
// v66 every narrow index was zero-extended here).
uint32_t AirLowering::gep_index_u64(uint32_t idx_vid) {
    const uint32_t t = mod.values[idx_vid].type_id;
    const uint32_t v = get_val(idx_vid);
    if (t >= mod.types.size() || mod.types[t].kind != AirType::Int || mod.types[t].bits >= 64 || is_nonneg(idx_vid)) {
        return ensure_u64(v, t);
    }
    const uint32_t r = spv.alloc_id();
    if (zext_by_join && mod.types[t].bits == 32) {  // the driver's 64-bit converts are not trusted (zext_u64)
        const uint32_t hi = spv.alloc_id(), v2 = spv.alloc_id();
        spv.emit_op(195 /* OpShiftRightArithmetic */, {t_u32, hi, v, spv.const_u32(31)});
        spv.emit_op(80 /* OpCompositeConstruct */, {t_v2u32, v2, v, hi});
        spv.emit_op(124 /* OpBitcast */, {t_u64, r, v2});
        return r;
    }
    spv.emit_op(114 /* OpSConvert */, {t_u64, r, v});
    return r;
}

bool AirLowering::guarded_wg_store(uint32_t pvi, const std::vector<uint32_t>& sub_path, uint32_t elem_t, uint32_t val) {
    if (thread_inactive == 0 || elem_t == 0) return false;
    auto pit = local_paths.find(pvi);
    if (pit == local_paths.end()) return false;
    return guarded_wg_store_path(pvi, pit->second.root, pit->second.idxs, pit->second.idx_types, sub_path, elem_t, val);
}

// The same with an explicit access path from `root` (the bytes after the first of a value split into a byte array,
// whose last index is base + k: until 2026-12-16 they were stored unguarded, so threads outside a dispatchThreads grid
// wrote bytes 1-3 of their element).
bool AirLowering::guarded_wg_store_path(uint32_t pvi, uint32_t root, const std::vector<uint32_t>& idxs,
                                        const std::vector<uint32_t>& idx_types, const std::vector<uint32_t>& sub_path,
                                        uint32_t elem_t, uint32_t val) {
    if (thread_inactive == 0 || elem_t == 0) return false;
    auto lp = local_ptrs.find(pvi);
    if (lp == local_ptrs.end() || lp->second.storage != kSpvStorageWorkgroup || root == 0 ||
        idxs.size() != idx_types.size()) {
        return false;
    }
    std::vector<uint32_t> args, path, ptypes;
    std::string key = std::to_string(root) + ":" + std::to_string(elem_t);
    for (size_t i = 0; i < idxs.size(); ++i) {
        const uint32_t id = idxs[i], t = idx_types[i];
        const bool is_const = spv.result_type_of(id) == 0;  // module-level: usable inside the function
        path.push_back(is_const ? id : 0);
        key += is_const ? ",c" + std::to_string(id) : ",p" + std::to_string(t);
        if (!is_const) {
            args.push_back(id);
            ptypes.push_back(t);
        }
    }
    for (uint32_t i : sub_path) {
        path.push_back(spv.const_u32(i));
        key += ",c" + std::to_string(path.back());
    }
    WgStoreFn& f = wg_store_fns[key];
    if (f.id == 0) {
        f.id = spv.alloc_id();
        f.root = root;
        f.elem_t = elem_t;
        f.path = std::move(path);
        f.param_types = std::move(ptypes);
        std::vector<uint32_t> params = f.param_types;
        params.push_back(elem_t);
        params.push_back(t_bool);
        f.fn_t = spv.type_function(t_void, params);
    }
    Words ops{t_void, spv.alloc_id(), f.id};
    ops.insert(ops.end(), args.begin(), args.end());
    ops.push_back(val);
    ops.push_back(thread_inactive);
    spv.emit_op(57 /* OpFunctionCall */, ops);
    return true;
}

void AirLowering::emit_wg_store_fns() {
    for (const auto& [key, f] : wg_store_fns) {
        spv.begin_function(t_void, f.id, f.fn_t);
        std::vector<uint32_t> params;
        for (uint32_t t : f.param_types) {
            params.push_back(spv.alloc_id());
            spv.emit_op(55 /* OpFunctionParameter */, {t, params.back()});
        }
        const uint32_t val = spv.alloc_id(), inactive = spv.alloc_id();
        spv.emit_op(55, {f.elem_t, val});
        spv.emit_op(55, {t_bool, inactive});
        const uint32_t l_store = spv.alloc_id(), l_merge = spv.alloc_id();
        spv.add_label_id(spv.alloc_id());
        uint32_t ptr = f.root;
        if (!f.path.empty()) {
            ptr = spv.alloc_id();
            Words ops{spv.type_pointer(kSpvStorageWorkgroup, f.elem_t), ptr, f.root};
            size_t next = 0;
            for (uint32_t id : f.path) ops.push_back(id != 0 ? id : params[next++]);
            spv.emit_op(65 /* OpAccessChain */, ops);
        }
        spv.emit_op(247 /* OpSelectionMerge */, {l_merge, 0});
        spv.emit_op(250 /* OpBranchConditional */, {inactive, l_merge, l_store});
        spv.add_label_id(l_store);
        spv.emit_op(62 /* OpStore */, {ptr, val});
        spv.emit_op(249 /* OpBranch */, {l_merge});
        spv.add_label_id(l_merge);
        spv.emit_op(253 /* OpReturn */, {});
        spv.end_function();
    }
}

// Operand of an atomic on threadgroup memory: neutral for a thread outside the grid. An exchange has no neutral operand
// and keeps its value.
uint32_t AirLowering::wg_atomic_operand(uint16_t spv_op, uint32_t rt, uint32_t val) {
    if (thread_inactive == 0 || (rt != t_u32 && rt != t_u64)) return val;
    const bool w = rt == t_u64;
    uint32_t neutral = 0;
    switch (spv_op) {
        case 234: case 235: case 239: case 241: case 242:  // add, sub, umax, or, xor
            neutral = w ? spv.const_u64(0) : spv.const_u32(0);
            break;
        case 237: case 240:  // umin, and
            neutral = w ? spv.const_u64(~0ull) : spv.const_u32(~0u);
            break;
        case 236: neutral = w ? spv.const_u64(0x7FFFFFFFFFFFFFFFull) : spv.const_u32(0x7FFFFFFFu); break;  // smin
        case 238: neutral = w ? spv.const_u64(0x8000000000000000ull) : spv.const_u32(0x80000000u); break;  // smax
        default: return val;
    }
    const uint32_t r = spv.alloc_id();
    spv.emit_op(169 /* OpSelect */, {rt, r, thread_inactive, neutral, val});
    return r;
}

void AirLowering::resolve_ce(uint32_t vid) {
    if (vid >= mod.values.size() || ce_state[vid] != 0) return;
    AirValue& v = mod.values[vid];
    if (v.ce_rec_code == 0) {
        ce_state[vid] = 2;
        return;
    }
    ce_state[vid] = 1;
    for (uint32_t op : v.elems) resolve_ce(op);

    if (v.ce_rec_code == 11 /* CE_CAST */ && !v.elems.empty()) {
        uint32_t src_vi = v.elems[0];
        if (src_vi < mod.values.size()) {
            const uint32_t op = v.ce_opcode;
            if (op == 11 /* BITCAST */ && local_ptrs.count(src_vi)) {
                local_ptrs[vid] = local_ptrs[src_vi];
                if (local_paths.count(src_vi)) local_paths[vid] = local_paths[src_vi];
                v.spv_id = local_ptrs[src_vi].spv_ptr;
                v.spv_type = spv.type_pointer(local_ptrs[src_vi].storage, local_ptrs[src_vi].elem_spv_type);
            } else {
                const uint32_t src_t = mod.values[src_vi].type_id;
                const uint32_t a = get_val(src_vi);
                const uint32_t rt = map_type(v.type_id);
                const bool dst_ptr = v.type_id < mod.types.size() && mod.types[v.type_id].kind == AirType::Pointer;
                if (dst_ptr && (op == 10 /* INTTOPTR */ || op == 11 /* BITCAST */)) {
                    v.is_physical_ptr = true;
                    v.spv_id = ensure_u64(a, src_t);
                    v.spv_type = t_u64;
                } else if (op == 9 /* PTRTOINT */) {
                    const uint32_t src_u = (local_ptrs.count(src_vi) || mod.values[src_vi].spv_type != t_u64)
                                               ? spv.const_u64(0)
                                               : a;
                    if (rt == t_u64) {
                        v.spv_id = src_u;
                    } else {
                        v.spv_id = spv.alloc_id();
                        spv.emit_op(113 /* OpUConvert */, {rt, v.spv_id, src_u});
                    }
                    v.spv_type = rt;
                } else if (op == 11 /* BITCAST */ || op == 0 /* TRUNC */ || op == 1 /* ZEXT */ || op == 2 /* SEXT */) {
                    const uint32_t src_spv =
                        mod.values[src_vi].spv_type ? mod.values[src_vi].spv_type : map_type(src_t);
                    if (src_spv == rt) {
                        v.spv_id = a;
                    } else {
                        const uint16_t spv_op = (op == 11) ? 124 /* OpBitcast */
                                                           : (op == 2 ? 114 /* OpSConvert */ : 113 /* OpUConvert */);
                        v.spv_id = spv.alloc_id();
                        spv.emit_op(spv_op, {rt, v.spv_id, a});
                    }
                    v.spv_type = rt;
                } else {  // fptoui .. fpext: as the instruction
                    AirInst ci;
                    ci.val_idx = vid;
                    ci.rec_code = 3 /* CAST */;
                    ci.explicit_type = v.type_id;
                    ci.op_kind = op;
                    ci.args = {src_vi};
                    lower_cast(ci);
                }
            }
        }
    } else if ((v.ce_rec_code == 12 /* CE_GEP */ || v.ce_rec_code == 20 /* CE_INBOUNDS_GEP */) && !v.elems.empty()) {
        AirInst gi;
        gi.val_idx = vid;
        gi.rec_code = 43 /* GEP */;
        gi.explicit_type = v.ce_src_elem_ty != UINT32_MAX ? v.ce_src_elem_ty : 0;
        gi.args = v.elems;
        const uint32_t base_vi = gi.args[0];
        if (local_ptrs.count(base_vi)) {
            emit_local_gep(gi);
            local_ptr_bb.erase(vid);  // emitted in entry block: dominates all blocks
        } else {
            uint32_t addr = ensure_u64(get_val(base_vi),
                                       base_vi < mod.values.size() ? mod.values[base_vi].type_id : 0);
            uint32_t cur_air_t = gi.explicit_type;
            for (size_t k = 1; k < gi.args.size(); ++k) {
                const uint32_t idx_vid = gi.args[k];
                if (idx_vid >= mod.values.size()) break;
                const auto& idx_av = mod.values[idx_vid];
                if (k == 1) {
                    const uint64_t stride = air_type_byte_size(mod, cur_air_t);
                    const uint64_t delta = static_cast<uint64_t>(idx_av.i_val) * stride;
                    if (delta != 0) {
                        const uint32_t nxt = spv.alloc_id();
                        spv.emit_op(128 /* OpIAdd */, {t_u64, nxt, addr, spv.const_u64(delta)});
                        addr = nxt;
                    }
                } else if (cur_air_t < mod.types.size()) {
                    const auto& ct = mod.types[cur_air_t];
                    if (ct.kind == AirType::Struct) {
                        const uint32_t fidx = static_cast<uint32_t>(idx_av.u_val);
                        const uint64_t foff = air_struct_field_offset(mod, cur_air_t, fidx);
                        if (foff != 0) {
                            const uint32_t nxt = spv.alloc_id();
                            spv.emit_op(128 /* OpIAdd */, {t_u64, nxt, addr, spv.const_u64(foff)});
                            addr = nxt;
                        }
                        cur_air_t = (fidx < ct.elems.size()) ? ct.elems[fidx] : 0;
                    } else if (ct.kind == AirType::Array || ct.kind == AirType::Vector) {
                        const uint32_t et = ct.elems.empty() ? 0 : ct.elems[0];
                        const uint64_t stride = air_type_byte_size(mod, et);
                        const uint64_t delta = static_cast<uint64_t>(idx_av.i_val) * stride;
                        if (delta != 0) {
                            const uint32_t nxt = spv.alloc_id();
                            spv.emit_op(128 /* OpIAdd */, {t_u64, nxt, addr, spv.const_u64(delta)});
                            addr = nxt;
                        }
                        cur_air_t = et;
                    }
                }
            }
            v.spv_id = addr;
            v.spv_type = t_u64;
            v.is_physical_ptr = true;
        }
    } else if (v.ce_rec_code == 10 /* CE_BINOP */ && v.elems.size() >= 2) {
        // The operator codes of the instruction (bitc::BinaryOpcodes). Until cache v66 a table of its own here read
        // sub as fadd, shl as nothing at all, and / or / xor as nothing or a shift.
        AirInst bi;
        bi.val_idx = vid;
        bi.rec_code = 2 /* BINOP */;
        bi.explicit_type = v.type_id;
        bi.op_kind = v.ce_opcode;
        bi.args = {v.elems[0], v.elems[1]};
        lower_binop(bi);
    } else if (fail_reason.empty()) {
        fail_reason = "Unsupported constant expression (record " + std::to_string(v.ce_rec_code) + ")";
    }
    ce_state[vid] = 2;
}

// The address of a field whose check it shares with others (field_guard): the word number that was checked, off the pointer the
// check gave. It is that number as the shader computes it whenever the check has passed; the null buffer has 0 everywhere.
bool AirLowering::field_gep(const AirInst& inst) {
    const uint32_t base = inst.args[0];
    const auto words = field_words.find(base);
    if (words == field_words.end() || inst.args.size() != 2 || air_type_byte_size(mod, inst.explicit_type) != 4) return false;
    const FieldCheck& f = field_checks.at(base);
    uint32_t idx = inst.args[1];
    if (const AirInst* d = def_of(idx); d != nullptr && d->rec_code == 3 /* CAST */ && (d->op_kind == 1 || d->op_kind == 2) && !d->args.empty()) {
        idx = d->args[0];  // zext, sext
    }
    if (idx != f.index) return false;
    const uint32_t root = mod.values[base].guarded_root, mask = mod.values[base].guard_mask;
    const uint32_t off = mod.values[base].guarded_off + 4 * f.field;
    uint32_t at = spv.alloc_id();
    spv.emit_op(196 /* OpShiftLeftLogical */, {t_u32, at, words->second, spv.const_u32(2)});
    if (off != 0) {
        const uint32_t sum = spv.alloc_id();
        spv.emit_op(128 /* OpIAdd */, {t_u32, sum, at, spv.const_u32(off)});
        at = sum;
    }
    const uint32_t at64 = zext_u64(at);
    const uint32_t addr = spv.alloc_id();
    spv.emit_op(128 /* OpIAdd */, {t_u64, addr, root, at64});
    AirValue& d = mod.values[inst.val_idx];
    d.spv_id = addr;
    d.spv_type = t_u64;
    d.is_physical_ptr = true;
    d.guarded_spv_id = addr;
    d.guarded_off = off;
    d.guarded_root = root;
    d.guarded_dyn = words->second;
    d.guarded_dyn_zeros = 0;
    d.guarded_dyn_signed = false;
    d.guarded_dyn_vec4_reach = UINT32_MAX;
    d.guarded_dyn_base = 0;
    d.guard_mask = mask;
    d.zero_unless = mod.values[base].zero_unless;
    return true;
}

void AirLowering::lower_gep(const AirInst& inst) {
    if (inst.args.empty()) return;
    uint32_t base_vi = inst.args[0];
    if (local_ptrs.count(base_vi) || multi_ptrs.count(base_vi)) {
        emit_local_gep(inst);
    } else {
        // PhysicalStorageBuffer u64 pointer arithmetic!
        auto has_guarded_ptr = [&](uint32_t vid) -> bool {
            if (vid >= mod.values.size()) return false;
            const auto& bv = mod.values[vid];
            if (bv.guarded_spv_id == 0) return false;
            if (struct_spill && vid < spill_escapes.size() && spill_escapes[vid] &&
                spill_def_bb[vid] != spill_cur_bb) {
                return false;
            }
            return true;
        };
        const bool base_has_guard = has_guarded_ptr(base_vi);
        if (base_has_guard && field_gep(inst)) return;
        uint32_t addr = base_has_guard ? mod.values[base_vi].guarded_spv_id : get_val(base_vi);
        uint32_t cur_air_t = inst.explicit_type;
        int64_t const_delta = 0;
        // The largest byte offset the runtime indices can add while each stays inside its array (selective loop
        // UBOs, guarded_dyn_vec4_reach); unknown for an index on the pointer itself or into an array without length.
        uint64_t dyn_reach = 0;
        bool reach_known = true;
        // Runtime indices with their element strides, emitted after the walk (u64 sum + full guard, or
        // a masked u32 word index off the guarded root).
        std::vector<std::pair<uint32_t, uint64_t>> dyn_terms;
        // inst.clamp_array_indices: runtime array indices already clamped to their array, as SPIR-V u32 ids.
        std::vector<std::pair<uint32_t, uint64_t>> clamped_terms;
        for (size_t k = 1; k < inst.args.size(); ++k) {
            uint32_t idx_vid = inst.args[k];
            const auto& idx_av = mod.values[idx_vid];
            const bool is_const_idx =
                (idx_av.kind == AirValue::Const && idx_av.ce_rec_code == 0 && !idx_av.is_undef);
            if (k == 1) {
                uint64_t stride = air_type_byte_size(mod, cur_air_t);
                if (is_const_idx) {
                    const_delta += idx_av.i_val * static_cast<int64_t>(stride);
                } else if (addr_floor() && cur_air_t < mod.types.size() && mod.types[cur_air_t].kind == AirType::Struct &&
                           mod.types[cur_air_t].name.rfind("struct__desc", 0) == 0) {
                    clamped_terms.emplace_back(desc_index_or_zero(idx_vid, 1u << 20), stride);
                    reach_known = false;
                } else {
                    dyn_terms.emplace_back(idx_vid, stride);
                    reach_known = false;  // ptr[i]: no bound
                }
            } else if (cur_air_t < mod.types.size()) {
                const auto& ct = mod.types[cur_air_t];
                if (ct.kind == AirType::Struct) {
                    uint32_t fidx = static_cast<uint32_t>(idx_av.u_val);
                    uint64_t foff = air_struct_field_offset(mod, cur_air_t, fidx);
                    const_delta += static_cast<int64_t>(foff);
                    cur_air_t = (fidx < ct.elems.size()) ? ct.elems[fidx] : 0;
                } else if (ct.kind == AirType::Array || ct.kind == AirType::Vector) {
                    uint32_t et = ct.elems.empty() ? 0 : ct.elems[0];
                    uint64_t stride = air_type_byte_size(mod, et);
                    if (!is_const_idx) {
                        if (ct.count > 0) dyn_reach += (ct.count - 1) * stride;
                        else reach_known = false;
                    }
                    if (is_const_idx) {
                        const_delta += idx_av.i_val * static_cast<int64_t>(stride);
                    } else if (inst.clamp_array_indices && ct.count > 0) {
                        clamped_terms.emplace_back(clamped_index(idx_vid, ct.count), stride);
                    } else {
                        dyn_terms.emplace_back(idx_vid, stride);
                    }
                    cur_air_t = et;
                }
            }
        }
        const bool has_dynamic = !dyn_terms.empty() || !clamped_terms.empty();
        struct {
            uint32_t guarded_off, guarded_root, guarded_dyn, guard_mask;
            bool dyn_signed;
            uint32_t vec4_reach;
            uint32_t dyn_base;
            uint32_t dyn_zeros;
        } const bv{mod.values[base_vi].guarded_off,        mod.values[base_vi].guarded_root,
                   mod.values[base_vi].guarded_dyn,        mod.values[base_vi].guard_mask,
                   mod.values[base_vi].guarded_dyn_signed, mod.values[base_vi].guarded_dyn_vec4_reach,
                   mod.values[base_vi].guarded_dyn_base,   mod.values[base_vi].guarded_dyn_zeros};
        // Root-relative dynamic path: guarded base with a known root mask, every runtime index a 32/64-bit
        // integer times a stride that is a whole number of words, and a non-negative constant part.
        // Constant addends of an index (i + 1, (i << 2) | 3) move into the constant part, so arr[i] and
        // arr[i + 1] share one masked word index and their loads can be merged (ldg.4).
        // The 32-bit word sum equals the true offset mod 2^32 either way, so the split is exact for
        // a zext'ed (uint) index too; through a sext the remaining value decides signedness.
        int64_t const_total_delta = const_delta;
        struct PeeledTerm {
            uint32_t vid;
            uint64_t stride;
            bool nonneg;  // known non-negative regardless of is_nonneg(vid) (peeled through a zext)
            uint32_t spv_u32;  // != 0: a clamped index (clamped_terms), this u32 id instead of vid's value
            bool bytes4 = false;  // a 32-bit byte offset that is a multiple of 4: words = value >> 2
        };
        std::vector<PeeledTerm> peeled_terms;
        for (const auto& [idx_vid0, stride0] : dyn_terms) peeled_terms.push_back({idx_vid0, stride0, false, 0});
        for (const auto& [c32, stride0] : clamped_terms) peeled_terms.push_back({~0u, stride0, true, c32});
        auto const_val = [&](uint32_t c, int64_t& out) {
            const AirValue& cv = mod.values[c];
            if (cv.kind != AirValue::Const || cv.ce_rec_code != 0 || !cv.elems.empty() || cv.is_undef)
                return false;
            out = cv.i_val;
            return true;
        };
        for (auto& pt : peeled_terms) {
            if (pt.spv_u32 != 0) continue;  // a clamped index is used as it is
            uint32_t& idx_vid = pt.vid;
            const uint64_t stride = pt.stride;
            for (int peel = 0; peel < 6; ++peel) {
                const AirInst* di = def_of(idx_vid);
                if (di != nullptr && di->rec_code == 3 /* CAST */ && (di->op_kind == 1 || di->op_kind == 2) &&
                    !di->args.empty()) {
                    // zext / sext of an i32 add/or: step into it.
                    const uint32_t src = di->args[0];
                    const uint32_t st = mod.values[src].type_id;
                    const AirInst* si = def_of(src);
                    if (st >= mod.types.size() || mod.types[st].kind != AirType::Int || mod.types[st].bits != 32 ||
                        si == nullptr || si->rec_code != 2 || (si->op_kind != 0 && si->op_kind != 11)) {
                        break;
                    }
                    if (di->op_kind == 1) pt.nonneg = true;
                    idx_vid = src;
                    continue;
                }
                if (di == nullptr || di->rec_code != 2 /* BINOP */ || di->args.size() < 2) break;
                int64_t c = 0;
                uint32_t rest = ~0u;
                if (di->op_kind == 0 /* add */) {
                    if (const_val(di->args[1], c)) rest = di->args[0];
                    else if (const_val(di->args[0], c)) rest = di->args[1];
                } else if (di->op_kind == 11 /* or */ && const_val(di->args[1], c) && c >= 0) {
                    // (x << k) | c with c < 2^k: the or is an add.
                    const AirInst* si = def_of(di->args[0]);
                    int64_t k = 0;
                    if (si != nullptr && si->rec_code == 2 && si->op_kind == 7 /* shl */ &&
                        si->args.size() >= 2 && const_val(si->args[1], k) && k > 0 && k < 31 &&
                        c < (int64_t{1} << k)) {
                        rest = di->args[0];
                    }
                }
                if (rest == ~0u || c <= 0) break;
                const int64_t add = c * static_cast<int64_t>(stride);
                if (const_total_delta + add > static_cast<int64_t>(kMaxGuardedOffsetDyn)) break;
                const_total_delta += add;
                idx_vid = rest;
            }
        }
        // `gep i8, %heap, sext(i32 %slot * 24)`, how Metal's shader converter addresses a descriptor: whole words too.
        // Only an index that is a 32-bit value (value >> 2, then << 2, gives it back exactly, sign-extended or not).
        for (auto& pt : peeled_terms) {
            if (pt.spv_u32 != 0 || pt.stride == 0 || (pt.stride % 4) == 0 || pt.vid >= mod.values.size()) continue;
            if (pt.stride != 1) continue;
            const AirInst* di = def_of(pt.vid);
            if (di != nullptr && di->rec_code == 3 /* CAST */ && (di->op_kind == 1 || di->op_kind == 2) && !di->args.empty()) {
                const uint32_t st = mod.values[di->args[0]].type_id;
                if (st >= mod.types.size() || mod.types[st].kind != AirType::Int || mod.types[st].bits != 32) continue;
            } else {
                const uint32_t it = mod.values[pt.vid].type_id;
                if (it >= mod.types.size() || mod.types[it].kind != AirType::Int || mod.types[it].bits != 32) continue;
            }
            pt.bytes4 = low_zero_bits(pt.vid) >= 2;
        }
        const int64_t total_const = static_cast<int64_t>(bv.guarded_off) + const_total_delta;
        bool dyn_ok = has_dynamic && base_has_guard && bv.guard_mask != 0 && bv.guarded_root != 0 &&
                      const_delta >= 0 && total_const <= static_cast<int64_t>(kMaxGuardedOffsetDyn);
        // The word offset is unsigned (root-relative loads: Turnip zero-extends their 32-bit offset) when
        // every index is provably non-negative; otherwise it is sign-extended into a 64-bit base.
        bool dyn_signed = bv.dyn_signed;
        bool dyn_align16 = bv.guarded_dyn == 0 ? true : bv.vec4_reach != UINT32_MAX;
        for (const auto& [idx_vid, stride, known_nonneg, spv_u32, bytes4] : peeled_terms) {
            if (!dyn_ok) break;
            if (spv_u32 != 0) {  // u32, non-negative
                dyn_ok = stride != 0 && (stride % 4) == 0 && stride / 4 <= 0x7FFFFFFFull;
                if ((stride % 16) != 0) dyn_align16 = false;
                continue;
            }
            const uint32_t itid = mod.values[idx_vid].type_id;
            const bool int_ok = itid < mod.types.size() && mod.types[itid].kind == AirType::Int &&
                                (mod.types[itid].bits == 32 || mod.types[itid].bits == 64);
            dyn_ok = int_ok && (bytes4 || (stride != 0 && (stride % 4) == 0 && stride / 4 <= 0x7FFFFFFFull));
            if (bytes4 || (stride % 16) != 0) dyn_align16 = false;
            if (dyn_ok && !known_nonneg && !is_nonneg(idx_vid)) dyn_signed = true;
        }
        if (dyn_ok) {
            uint32_t words = bv.guarded_dyn;  // 0 = none yet
            const bool rows = (translator_ab() & kTranslatorAbRowLoads) != 0;
            // Low zero bits of the sum: those every term has (the mask keeps the low bits of a word index). 0 without `rows`.
            uint32_t zeros = !rows ? 0 : words != 0 ? bv.dyn_zeros : 32;
            DynTerms made_of;
            if (rows && words != 0) {
                if (const auto it = dyn_terms_of.find(words); it != dyn_terms_of.end()) made_of = it->second;
                else made_of.terms.emplace_back(words, 1);
            }
            for (const auto& [idx_vid, stride, known_nonneg, spv_u32, bytes4] : peeled_terms) {
                if (zeros == 0) break;
                const uint32_t of_index = spv_u32 != 0 ? 0 : low_zero_bits(idx_vid);
                zeros = std::min(zeros, bytes4 ? of_index - 2
                                               : of_index + static_cast<uint32_t>(std::countr_zero(stride / 4)));
            }
            for (const auto& [idx_vid, stride, known_nonneg, spv_u32, bytes4] : peeled_terms) {
                const uint32_t itid = spv_u32 != 0 ? 0 : mod.values[idx_vid].type_id;
                const uint32_t iv = spv_u32 != 0 ? spv_u32 : get_val(idx_vid);
                uint32_t iv32 = iv;  // AIR i32 maps to t_u32
                if (spv_u32 == 0 && mod.types[itid].bits == 64) {
                    iv32 = spv.alloc_id();
                    spv.emit_op(113 /* OpUConvert */, {t_u32, iv32, iv});  // low word
                }
                if (rows) made_of.terms.emplace_back(iv32, bytes4 ? 0 : static_cast<uint32_t>(stride / 4));
                uint32_t term = iv32;
                if (bytes4) {
                    term = spv.alloc_id();
                    spv.emit_op(194 /* OpShiftRightLogical */, {t_u32, term, iv32, spv.const_u32(2)});
                } else if (stride != 4) {
                    term = spv.alloc_id();
                    spv.emit_op(132 /* OpIMul */,
                                {t_u32, term, iv32, spv.const_u32(static_cast<uint32_t>(stride / 4))});
                }
                if (words == 0) {
                    words = term;
                } else {
                    const uint32_t s = spv.alloc_id();
                    spv.emit_op(128 /* OpIAdd */, {t_u32, s, words, term});
                    words = s;
                }
            }
            // Redirected root (mask kDynNullWordMask): masked is a small non-negative index either way.
            const uint32_t masked = spv.alloc_id();
            spv.emit_op(199 /* OpBitwiseAnd */, {t_u32, masked, words, bv.guard_mask});
            if (rows) {
                made_of.mask = bv.guard_mask;
                dyn_terms_of[masked] = std::move(made_of);
            }
            // Generic consumers (stores, atomics, pointer casts) get root + 4 * masked + const as a u64.
            const uint32_t sh = spv.alloc_id();
            spv.emit_op(196 /* OpShiftLeftLogical */, {t_u32, sh, masked, spv.const_u32(2)});
            uint32_t a64 = 0;
            uint32_t dyn_base = 0;
            if (!dyn_signed) {
                uint32_t off32 = sh;
                if (total_const != 0) {
                    off32 = spv.alloc_id();
                    spv.emit_op(128 /* OpIAdd */,
                                {t_u32, off32, sh, spv.const_u32(static_cast<uint32_t>(total_const))});
                }
                const uint32_t off64 = zext_u64(off32);
                a64 = spv.alloc_id();
                spv.emit_op(128 /* OpIAdd */, {t_u64, a64, bv.guarded_root, off64});
            } else {
                // root + sext64(4 * words): the base loads index with constant word offsets.
                const uint32_t off64 = spv.alloc_id();
                spv.emit_op(114 /* OpSConvert */, {t_u64, off64, sh});
                dyn_base = spv.alloc_id();
                spv.emit_op(128 /* OpIAdd */, {t_u64, dyn_base, bv.guarded_root, off64});
                a64 = dyn_base;
                if (total_const != 0) {
                    a64 = spv.alloc_id();
                    spv.emit_op(128 /* OpIAdd */,
                                {t_u64, a64, dyn_base, spv.const_u64(static_cast<uint64_t>(total_const))});
                }
            }
            const uint32_t root = bv.guarded_root;
            const uint32_t mask = bv.guard_mask;
            auto& dst_v = mod.values[inst.val_idx];
            dst_v.spv_id = a64;
            dst_v.guarded_spv_id = a64;
            dst_v.guarded_off = static_cast<uint32_t>(total_const);
            dst_v.guarded_root = root;
            dst_v.guarded_dyn = masked;
            dst_v.guarded_dyn_zeros = zeros;
            dst_v.guarded_dyn_signed = dyn_signed;
            {
                const uint64_t base_reach = bv.guarded_dyn == 0 ? 0 : bv.vec4_reach;  // UINT32_MAX: unknown
                const uint64_t reach = base_reach + dyn_reach;
                dst_v.guarded_dyn_vec4_reach = dyn_align16 && reach_known && reach < UINT32_MAX
                                                   ? static_cast<uint32_t>(reach) : UINT32_MAX;
            }
            dst_v.guarded_dyn_base = dyn_base;
            dst_v.guard_mask = mask;
            dst_v.spv_type = t_u64;
            dst_v.is_physical_ptr = true;
            return;
        }
        const uint32_t const_limit = bv.guarded_dyn != 0 ? kMaxGuardedOffsetDyn : kMaxGuardedOffset;
        const bool near_root = !has_dynamic && base_has_guard && const_delta >= 0 &&
                               static_cast<uint64_t>(bv.guarded_off) + static_cast<uint64_t>(const_delta) <= const_limit;
        // The base may stand for nil: then it is an address in the null buffer, and an offset of any size would leave the zeros
        // there for the bytes behind them, or for memory that is not there at all. Such a base keeps its place, the offset
        // counts for a real one only.
        const bool may_be_nil = !near_root && base_has_guard && bv.guard_mask != 0;
        uint32_t offset = 0;
        const auto add = [&](uint32_t term) {
            uint32_t& sum = may_be_nil ? offset : addr;
            if (sum == 0) {
                sum = term;
                return;
            }
            const uint32_t nxt = spv.alloc_id();
            spv.emit_op(128 /* OpIAdd */, {t_u64, nxt, sum, term});
            sum = nxt;
        };
        // Generic path: the index values as written (peeled constant addends are not used here).
        for (const auto& [idx_vid, stride] : dyn_terms) {
            uint32_t iv64 = gep_index_u64(idx_vid);
            uint32_t mul_id = spv.alloc_id();
            spv.emit_op(132 /* OpIMul */, {t_u64, mul_id, iv64, spv.const_u64(stride)});
            add(mul_id);
        }
        for (const auto& [c32, stride] : clamped_terms) {
            const uint32_t mul_id = spv.alloc_id();
            spv.emit_op(132 /* OpIMul */, {t_u64, mul_id, zext_u64(c32), spv.const_u64(stride)});
            add(mul_id);
        }
        if (const_delta != 0 && !may_be_nil) {
            uint32_t nxt = spv.alloc_id();
            spv.emit_op(128 /* OpIAdd */, {t_u64, nxt, addr, spv.const_u64(static_cast<uint64_t>(const_delta))});
            addr = nxt;
        } else if (const_delta != 0) {
            add(spv.const_u64(static_cast<uint64_t>(const_delta)));
        }
        if (offset != 0) {
            const uint32_t is_real = spv.alloc_id(), kept = spv.alloc_id(), nxt = spv.alloc_id();
            spv.emit_op(170 /* OpIEqual */, {t_bool, is_real, bv.guard_mask, spv.const_u32(0xFFFFFFFFu)});
            spv.emit_op(169 /* OpSelect */, {t_u64, kept, is_real, offset, spv.const_u64(0)});
            spv.emit_op(128 /* OpIAdd */, {t_u64, nxt, addr, kept});
            addr = nxt;
        }
        auto& dst_v = mod.values[inst.val_idx];
        if (near_root) {
            dst_v.spv_id = addr;
            dst_v.guarded_spv_id = addr;
            dst_v.guarded_off = bv.guarded_off + static_cast<uint32_t>(const_delta);
            dst_v.guarded_root = bv.guarded_root;
            dst_v.guarded_dyn = bv.guarded_dyn;
            dst_v.guarded_dyn_zeros = bv.dyn_zeros;
            dst_v.guarded_dyn_signed = bv.dyn_signed;
            dst_v.guarded_dyn_vec4_reach = bv.vec4_reach;
            dst_v.guarded_dyn_base = bv.dyn_base;
            dst_v.guard_mask = bv.guard_mask;
        } else {
            dst_v.guarded_dyn_signed = false;
            dst_v.guarded_dyn_vec4_reach = UINT32_MAX;
            dst_v.guarded_dyn_base = 0;
            uint32_t mask = 0;
            const uint32_t gaddr = guard_addr(addr, &mask);
            if (may_be_nil) {  // a place in the null buffer passes for a real address: what the base was still counts, for writes
                const uint32_t both = spv.alloc_id();
                spv.emit_op(199 /* OpBitwiseAnd */, {t_u32, both, mask, bv.guard_mask});
                mask = both;
            }
            dst_v.guard_mask = mask;
            dst_v.spv_id = gaddr;
            dst_v.guarded_spv_id = gaddr;
            dst_v.guarded_off = 0;
            dst_v.guarded_root = gaddr;
            dst_v.guarded_dyn = 0;
            dst_v.guarded_dyn_zeros = 0;
        }
        dst_v.spv_type = t_u64;
        dst_v.is_physical_ptr = true;
    }
}

// A <2 | 3 | 4 x T> access through a local pointer whose first scalar is an element of an array of T that holds at least
// as many: `p` = the path of the first element, its last index clamped so that all of them are inside.
bool AirLowering::local_vector_path(uint32_t pvi, uint32_t vec_air, LocalPtrPath& p) {
    if (vec_air >= mod.types.size()) return false;
    const AirType& v = mod.types[vec_air];
    if (v.kind != AirType::Vector || v.count < 2 || v.count > 4 || v.elems.empty()) return false;
    const uint32_t at = local_ptrs[pvi].elem_air_type;
    if (at >= mod.types.size() || mod.types[at].kind != mod.types[v.elems[0]].kind) return false;  // the element itself
    if (mod.types[at].kind == AirType::Int && mod.types[at].bits < 16) return false;  // bytes: split where they are used
    uint32_t scalar_air = 0;
    if (!local_scalar_path(pvi, p, scalar_air) || p.last_count < v.count ||
        map_type(scalar_air) != map_type(v.elems[0]) || p.idxs.size() != local_paths[pvi].idxs.size()) {
        return false;
    }
    const uint32_t first = spv.alloc_id();
    spv.emit_op(12 /* OpExtInst */, {t_u32, first, glsl_ext, 38 /* UMin */,
                                     index_u32(p.idxs.back(), p.idx_types.back()), spv.const_u32(p.last_count - v.count)});
    p.idxs.back() = first;
    p.idx_types.back() = t_u32;
    return true;
}

void AirLowering::lower_load(const AirInst& inst) {
    if (inst.args.empty()) return;
    uint32_t pvi = inst.args[0];
    uint32_t res_t = map_type(inst.explicit_type);
    uint32_t out_id = spv.alloc_id();
    if (auto mit = multi_ptrs.find(pvi); mit != multi_ptrs.end()) {
        // Load every candidate and keep the selected one.
        const MultiLocalPtr& m = mit->second;
        const uint32_t et = multi_elem(m);
        const uint32_t eb = spv.numeric_type_bits(et);
        if ((et != res_t && (eb == 0 || eb != spv.numeric_type_bits(res_t))) ||
            (m.cand_count() > 1 && eb == 0)) {
            fail_reason = "Load type through a phi/select of local pointers";
            return;
        }
        const std::vector<uint32_t> chains = multi_chains(m);
        auto cand_elem_t = [&](size_t c) -> uint32_t {
            if (!m.cands.empty() && m.cands[c].elem_spv_type != 0) return m.cands[c].elem_spv_type;
            return et;
        };
        uint32_t v = spv.alloc_id();
        {
            const uint32_t c0_et = cand_elem_t(0);
            spv.emit_op(61 /* OpLoad */, {c0_et, v, chains[0]});
            if (c0_et != et) {
                const uint32_t bc = spv.alloc_id();
                spv.emit_op(124 /* OpBitcast */, {et, bc, v});
                v = bc;
            }
        }
        for (size_t c = 1; c < chains.size(); ++c) {
            const uint32_t c_et = cand_elem_t(c);
            uint32_t lc = spv.alloc_id();
            spv.emit_op(61 /* OpLoad */, {c_et, lc, chains[c]});
            if (c_et != et) {
                const uint32_t bc = spv.alloc_id();
                spv.emit_op(124 /* OpBitcast */, {et, bc, lc});
                lc = bc;
            }
            const uint32_t eq = multi_is(m, c);
            const uint32_t nv = spv.alloc_id();
            spv.emit_op(169 /* OpSelect */, {et, nv, eq, lc, v});
            v = nv;
        }
        if (et == res_t) {
            out_id = v;
        } else {
            spv.emit_op(124 /* OpBitcast */, {res_t, out_id, v});
        }
        mod.values[inst.val_idx].spv_id = out_id;
        mod.values[inst.val_idx].spv_type = res_t;
        return;
    }
    if (local_ptrs.count(pvi)) {
        uint32_t et = local_ptrs[pvi].elem_spv_type;
        uint32_t leaf_ptr = local_ptrs[pvi].spv_ptr;
        uint32_t leaf_t = et;
        uint32_t leaf_depth = 0;
        if (et != 0 && et != res_t && spv.numeric_type_bits(res_t) != 0 &&
            spv.numeric_type_bits(et) != spv.numeric_type_bits(res_t)) {
            // Scalar load from an aggregate / wider-vector base address = its first element.
            auto lp_leaf = first_leaf_ptr(local_ptrs[pvi], spv.numeric_type_bits(res_t), &leaf_depth);
            leaf_ptr = lp_leaf.first;
            leaf_t = lp_leaf.second;
            if (leaf_t == res_t || spv.numeric_type_bits(leaf_t) == spv.numeric_type_bits(res_t)) {
                uint32_t raw = spv.alloc_id();
                spv.emit_op(61 /* OpLoad */, {leaf_t, raw, leaf_ptr});
                if (leaf_t == res_t) {
                    out_id = raw;
                } else {
                    spv.emit_op(124 /* OpBitcast */, {res_t, out_id, raw});
                }
                mod.values[inst.val_idx].spv_id = out_id;
                mod.values[inst.val_idx].spv_type = res_t;
                return;
            }
        }
        if (LocalPtrPath vp; et != 0 && et != res_t && local_vector_path(pvi, inst.explicit_type, vp)) {
            // Neighbouring array elements read as one vector.
            const uint32_t n = mod.types[inst.explicit_type].count;
            Words w{res_t, out_id};
            for (uint32_t k = 0; k < n; ++k) {
                const uint32_t i = spv.alloc_id(), p = spv.alloc_id(), e = spv.alloc_id();
                spv.emit_op(128 /* OpIAdd */, {t_u32, i, vp.idxs.back(), spv.const_u32(k)});
                Words ops{spv.type_pointer(local_ptrs[pvi].storage, leaf_t), p, vp.root};
                ops.insert(ops.end(), vp.idxs.begin(), vp.idxs.end());
                ops.back() = i;
                spv.emit_op(65 /* OpAccessChain */, ops);
                spv.emit_op(61 /* OpLoad */, {leaf_t, e, p});
                w.push_back(e);
            }
            spv.emit_op(80 /* OpCompositeConstruct */, w);
            mod.values[inst.val_idx].spv_id = out_id;
            mod.values[inst.val_idx].spv_type = res_t;
            return;
        }
        if (et != 0 && et != res_t) {
            // Type-punned load (e.g. i32 from a float array element): load + bitcast.
            auto same_width = [&](uint32_t x, uint32_t y) {
                auto norm = [&](uint32_t t) -> uint32_t {
                    if (t == t_f32 || t == t_i32) return t_u32;
                    for (uint32_t n = 2; n <= 4; ++n) {
                        if (t == spv.type_vector(t_f32, n)) return spv.type_vector(t_u32, n);
                    }
                    return t;
                };
                if (norm(x) == norm(y)) return true;
                // Same total width, other shape (an int local read as half2 / uchar4 / short2): OpBitcast handles it.
                const uint32_t bx = spv.numeric_type_bits(x), by = spv.numeric_type_bits(y);
                return bx != 0 && bx == by;
            };
            // A 4-lane load from a 3-lane vector local (float3 / int3 occupy 16 bytes in AIR, and natively compiled
            // MSL loads them as <4 x T>; 154 Lies of P vertex shaders): load the 3 lanes, the 4th is undefined.
            const uint32_t l_air = local_ptrs[pvi].elem_air_type;
            const uint32_t r_air = inst.explicit_type;
            if (!same_width(et, res_t) && l_air < mod.types.size() && r_air < mod.types.size() &&
                mod.types[l_air].kind == AirType::Vector && mod.types[r_air].kind == AirType::Vector &&
                mod.types[l_air].count == 3 && mod.types[r_air].count == 4 && !mod.types[l_air].elems.empty() &&
                !mod.types[r_air].elems.empty() && mod.types[l_air].elems[0] < mod.types.size() &&
                mod.types[r_air].elems[0] < mod.types.size() &&
                mod.types[mod.types[l_air].elems[0]].bits == mod.types[mod.types[r_air].elems[0]].bits) {
                uint32_t raw = spv.alloc_id();
                spv.emit_op(61 /* OpLoad */, {et, raw, local_ptrs[pvi].spv_ptr});
                const uint32_t v4_t = spv.type_vector(map_type(mod.types[l_air].elems[0]), 4);
                const uint32_t wide = (v4_t == res_t) ? out_id : spv.alloc_id();
                spv.emit_op(79 /* OpVectorShuffle */, {v4_t, wide, raw, raw, 0, 1, 2, 0xFFFFFFFFu});
                if (wide != out_id) spv.emit_op(124 /* OpBitcast */, {res_t, out_id, wide});
                mod.values[inst.val_idx].spv_id = out_id;
                mod.values[inst.val_idx].spv_type = res_t;
                return;
            }
            if (!same_width(et, res_t) && r_air < mod.types.size() && mod.types[r_air].kind == AirType::Vector &&
                !mod.types[r_air].elems.empty() && l_air < mod.types.size() &&
                (mod.types[l_air].kind == AirType::Struct || mod.types[l_air].kind == AirType::Array)) {
                // A <N x 32-bit> load from the start of a local struct / array (Lies of P cs Main_00002b67, 8 global
                // compute shaders): lane k is the 32-bit scalar at byte offset 4k of the variable.
                const uint32_t lane_air = mod.types[r_air].elems[0];
                const uint32_t n = mod.types[r_air].count;
                const bool lane32 = lane_air < mod.types.size() &&
                                    (mod.types[lane_air].kind == AirType::Float ||
                                     (mod.types[lane_air].kind == AirType::Int && mod.types[lane_air].bits == 32));
                std::vector<std::pair<std::vector<uint32_t>, uint32_t>> lanes;  // access path, AIR type
                // Trailing lanes without a scalar are padding (the 4th lane of a float3 element, as in
                // { [8 x float3] }): undefined in Metal too, read as 0 here.
                if (lane32 && n >= 2 && n <= 4 && local_lanes32(l_air, n, lanes)) {
                    const uint32_t lt = map_type(lane_air);
                    Words cc{res_t, out_id};
                    for (const auto& [lp, lair] : lanes) {
                        if (lair == ~0u) {
                            cc.push_back(spv.const_null(lt));
                            continue;
                        }
                        const uint32_t st = map_type(lair);
                        uint32_t sp = local_ptrs[pvi].spv_ptr;
                        if (!lp.empty()) {
                            sp = spv.alloc_id();
                            Words ops{spv.type_pointer(local_ptrs[pvi].storage, st), sp, local_ptrs[pvi].spv_ptr};
                            for (uint32_t i : lp) ops.push_back(spv.const_u32(i));
                            spv.emit_op(65 /* OpAccessChain */, ops);
                        }
                        uint32_t v = spv.alloc_id();
                        spv.emit_op(61 /* OpLoad */, {st, v, sp});
                        if (st != lt) {
                            uint32_t b = spv.alloc_id();
                            spv.emit_op(124 /* OpBitcast */, {lt, b, v});
                            v = b;
                        }
                        cc.push_back(v);
                    }
                    if (spv.type_vector(lt, n) == res_t) {
                        spv.emit_op(80 /* OpCompositeConstruct */, cc);
                    } else {
                        const uint32_t vt = spv.type_vector(lt, n);
                        cc[0] = vt;
                        cc[1] = spv.alloc_id();
                        spv.emit_op(80 /* OpCompositeConstruct */, cc);
                        spv.emit_op(124 /* OpBitcast */, {res_t, out_id, cc[1]});
                    }
                    mod.values[inst.val_idx].spv_id = out_id;
                    mod.values[inst.val_idx].spv_type = res_t;
                    return;
                }
            }
            if (std::vector<std::pair<std::vector<uint32_t>, uint32_t>> lanes;
                !same_width(et, res_t) && r_air < mod.types.size() && mod.types[r_air].kind == AirType::Int &&
                mod.types[r_air].bits == 64 && l_air < mod.types.size() &&
                (mod.types[l_air].kind == AirType::Struct || mod.types[l_air].kind == AirType::Array) &&
                local_lanes32(l_air, 2, lanes)) {
                // An i64 load from the start of a local struct / array (0.2.61, Resident Evil Village's
                // BitonicSort256CS / MergeCS swap a threadgroup { float key, uint value } as one i64): the two 32-bit
                // scalars at byte offsets 0 and 4, packed low word first. A missing second scalar (padding) reads 0.
                const uint32_t v2t = spv.type_vector(t_u32, 2);
                Words cc{v2t, spv.alloc_id()};
                for (const auto& [lp, lair] : lanes) {
                    if (lair == ~0u) {
                        cc.push_back(spv.const_u32(0));
                        continue;
                    }
                    const uint32_t st = map_type(lair);
                    uint32_t sp = local_ptrs[pvi].spv_ptr;
                    if (!lp.empty()) {
                        sp = spv.alloc_id();
                        Words ops{spv.type_pointer(local_ptrs[pvi].storage, st), sp, local_ptrs[pvi].spv_ptr};
                        for (uint32_t i : lp) ops.push_back(spv.const_u32(i));
                        spv.emit_op(65 /* OpAccessChain */, ops);
                    }
                    uint32_t v = spv.alloc_id();
                    spv.emit_op(61 /* OpLoad */, {st, v, sp});
                    if (st != t_u32) {
                        const uint32_t b = spv.alloc_id();
                        spv.emit_op(124 /* OpBitcast */, {t_u32, b, v});
                        v = b;
                    }
                    cc.push_back(v);
                }
                spv.emit_op(80 /* OpCompositeConstruct */, cc);
                spv.emit_op(124 /* OpBitcast */, {res_t, out_id, cc[1]});
                mod.values[inst.val_idx].spv_id = out_id;
                mod.values[inst.val_idx].spv_type = res_t;
                return;
            }
            auto byte_path_step = [&](LocalPtrPath& bp, uint32_t leaf_depth) {
                uint32_t cur_air = local_ptrs[pvi].elem_air_type;
                for (uint32_t d = 0; d < leaf_depth && cur_air < mod.types.size(); ++d) {
                    const auto& t = mod.types[cur_air];
                    if (t.elems.empty()) break;
                    bp.idxs.push_back(spv.const_u32(0));
                    bp.idx_types.push_back(t_u32);
                    bp.last_count = (t.kind == AirType::Array || t.kind == AirType::Vector) ? t.count : 0;
                    bp.last_struct = t.kind == AirType::Struct ? cur_air : UINT32_MAX;
                    bp.last_field = 0;
                    cur_air = t.elems[0];
                }
            };
            if (!same_width(et, res_t) && et != 0 && spv.numeric_type_bits(leaf_t) == 8 &&
                (spv.numeric_type_bits(res_t) == 16 || spv.numeric_type_bits(res_t) == 32 ||
                 spv.numeric_type_bits(res_t) == 64 || spv.numeric_type_bits(res_t) == 128)) {
                const uint32_t lb = spv.numeric_type_bits(res_t);
                const uint32_t byte_cnt = lb / 8;
                auto load_byte = [&](uint32_t ptr_id) -> uint32_t {
                    const uint32_t b = spv.alloc_id();
                    spv.emit_op(61 /* OpLoad */, {leaf_t, b, ptr_id});
                    const uint32_t b32 = spv.alloc_id();
                    spv.emit_op(113 /* OpUConvert */, {t_u32, b32, b});
                    return b32;
                };
                std::vector<uint32_t> bytes32(byte_cnt, 0);
                if (auto pit = local_paths.find(pvi); pit != local_paths.end()) {
                    LocalPtrPath bp = pit->second;
                    byte_path_step(bp, leaf_depth);
                    if (bp.last_count > 1 && !bp.idxs.empty()) {
                        const uint32_t base_i = index_u32(bp.idxs.back(), bp.idx_types.back());
                        const uint32_t pt = spv.type_pointer(local_ptrs[pvi].storage, leaf_t);
                        for (uint32_t k = 0; k < byte_cnt; ++k) {
                            uint32_t ptr_k = leaf_ptr;
                            if (k > 0) {
                                const uint32_t sum = spv.alloc_id();
                                spv.emit_op(128 /* OpIAdd */, {t_u32, sum, base_i, spv.const_u32(k)});
                                const uint32_t idx_k = spv.alloc_id();
                                spv.emit_op(12 /* OpExtInst */,
                                            {t_u32, idx_k, glsl_ext, 38 /* UMin */, sum,
                                             spv.const_u32(bp.last_count - 1)});
                                ptr_k = spv.alloc_id();
                                Words ops{pt, ptr_k, bp.root};
                                ops.insert(ops.end(), bp.idxs.begin(), bp.idxs.end());
                                ops.back() = idx_k;
                                spv.emit_op(65 /* OpAccessChain */, ops);
                            }
                            bytes32[k] = load_byte(ptr_k);
                        }
                    } else {
                        bytes32[0] = load_byte(leaf_ptr);
                    }
                } else {
                    bytes32[0] = load_byte(leaf_ptr);
                }
                for (uint32_t k = 1; k < byte_cnt; ++k) {
                    if (bytes32[k] == 0) bytes32[k] = spv.const_u32(0);
                }
                const uint32_t nwords = (byte_cnt + 3) / 4;
                std::vector<uint32_t> words(nwords, spv.const_u32(0));
                for (uint32_t k = 0; k < byte_cnt; ++k) {
                    const uint32_t nw = spv.alloc_id();
                    spv.emit_op(201 /* OpBitFieldInsert */,
                                {t_u32, nw, words[k / 4], bytes32[k], spv.const_u32((k % 4) * 8), spv.const_u32(8)});
                    words[k / 4] = nw;
                }
                if (lb == 16) {
                    const uint32_t i16v = spv.alloc_id();
                    spv.emit_op(113 /* OpUConvert */, {t_i16, i16v, words[0]});
                    if (res_t == t_i16) out_id = i16v;
                    else spv.emit_op(124 /* OpBitcast */, {res_t, out_id, i16v});
                } else if (lb == 32) {
                    if (res_t == t_u32) out_id = words[0];
                    else spv.emit_op(124 /* OpBitcast */, {res_t, out_id, words[0]});
                } else if (lb == 64) {
                    const uint32_t v2u = spv.alloc_id();
                    spv.emit_op(80 /* OpCompositeConstruct */, {t_v2u32, v2u, words[0], words[1]});
                    spv.emit_op(124 /* OpBitcast */, {res_t, out_id, v2u});
                } else {
                    const uint32_t v4u = spv.alloc_id();
                    spv.emit_op(80 /* OpCompositeConstruct */,
                                {t_v4u32, v4u, words[0], words[1], words[2], words[3]});
                    if (res_t == t_v4u32) out_id = v4u;
                    else spv.emit_op(124 /* OpBitcast */, {res_t, out_id, v4u});
                }
                mod.values[inst.val_idx].spv_id = out_id;
                mod.values[inst.val_idx].spv_type = res_t;
                return;
            }
            if (!same_width(et, res_t)) {
                fail_reason = "Mismatched local load type (local " + std::to_string(spv.numeric_type_bits(et)) +
                              " bits, load " + std::to_string(spv.numeric_type_bits(res_t)) + " bits, local AIR kind " +
                              std::to_string(local_ptrs[pvi].elem_air_type < mod.types.size()
                                                 ? static_cast<int>(mod.types[local_ptrs[pvi].elem_air_type].kind)
                                                 : -1) +
                              ")";
                return;
            }
            uint32_t raw = spv.alloc_id();
            spv.emit_op(61 /* OpLoad */, {et, raw, local_ptrs[pvi].spv_ptr});
            spv.emit_op(124 /* OpBitcast */, {res_t, out_id, raw});
        } else {
            spv.emit_op(61 /* OpLoad */, {res_t, out_id, local_ptrs[pvi].spv_ptr});
        }
    } else {
        // The alignment the load states (none: the type's ABI alignment). Until cache v43 it was
        // min(16, size), stronger than AIR promises for e.g. a <4 x i32> raw-buffer load at align 4.
        const uint64_t align = inst.align ? inst.align : air_type_align(mod, inst.explicit_type);
        const bool ptr_preguarded =
            pvi < mod.values.size() && mod.values[pvi].guarded_spv_id != 0 &&
            !(struct_spill && pvi < spill_escapes.size() && spill_escapes[pvi] &&
              spill_def_bb[pvi] != spill_cur_bb);
        // A signed dynamic offset is already folded into guarded_dyn_base (64-bit), the load indexes
        // it with constant words only.
        uint32_t root_id = 0;
        const bool ro = is_constant_ptr(pvi);  // read-only Block access (see ro_block_ptr_type)
        const uint32_t zero_unless = ptr_preguarded ? mod.values[pvi].zero_unless : 0;
        if (ro && ptr_preguarded && align >= 4 && zero_unless == 0 && try_lane_load(inst, align)) return;
        if (ptr_preguarded && align >= 4) {  // emit_root_load reads whole words (Aligned 4)
            const AirValue& pv = mod.values[pvi];  // emit_root_load does not touch mod.values
            root_id = pv.guarded_dyn_signed
                          ? emit_root_load(inst.explicit_type, res_t, pv.guarded_dyn_base, pv.guarded_off, 0,
                                           ro, align, UINT32_MAX, 32 /* the index is in the base */)
                          : emit_root_load(inst.explicit_type, res_t, pv.guarded_root, pv.guarded_off,
                                           pv.guarded_dyn, ro, align, pv.guarded_dyn_vec4_reach,
                                           pv.guarded_dyn != 0 ? pv.guarded_dyn_zeros : 0);
        }
        if (root_id != 0) {
            out_id = root_id;
        } else if (in_parts(inst.explicit_type)) {
            out_id = emit_load_of(inst.explicit_type, align, ptr_preguarded ? mod.values[pvi].guarded_spv_id : guard_addr(get_val(pvi)), ro);
        } else if (ptr_preguarded) {
            out_id = emit_phys_load(res_t, align, mod.values[pvi].guarded_spv_id, true, ro);
        } else {
            out_id = emit_phys_load(res_t, align, get_val(pvi), false, ro);
        }
        if (zero_unless != 0) {
            const uint32_t v = spv.alloc_id();
            spv.emit_op(169 /* OpSelect */, {res_t, v, zero_unless, out_id, spv.const_null(res_t)});
            out_id = v;
        }
        if (inst.explicit_type < mod.types.size() && mod.types[inst.explicit_type].kind == AirType::Pointer &&
            !ptr_read_through(inst.val_idx)) {
            mod.values[inst.val_idx].is_physical_ptr = true;  // a texture or sampler handle
        } else if (inst.explicit_type < mod.types.size() && mod.types[inst.explicit_type].kind == AirType::Pointer) {
            mod.values[inst.val_idx].is_physical_ptr = true;
            mod.values[inst.val_idx].guarded_spv_id =
                guard_addr(out_id, &mod.values[inst.val_idx].guard_mask);
            mod.values[inst.val_idx].guarded_off = 0;
            mod.values[inst.val_idx].guarded_dyn = 0;
            mod.values[inst.val_idx].guarded_dyn_zeros = 0;
            mod.values[inst.val_idx].guarded_dyn_signed = false;
            mod.values[inst.val_idx].guarded_dyn_base = 0;
            mod.values[inst.val_idx].guarded_root = mod.values[inst.val_idx].guarded_spv_id;
        }
    }
    mod.values[inst.val_idx].spv_id = out_id;
    mod.values[inst.val_idx].spv_type = res_t;
}

void AirLowering::lower_store(const AirInst& inst) {
    if (inst.args.size() < 2) return;
    // The decoder puts the address first, whatever the record's form. (Until 0.5.83 the two were exchanged when only the
    // stored value was known to be a pointer: a pointer stored through a phi of two addresses went to the wrong place.)
    const uint32_t pvi = inst.args[0];
    const uint32_t vvi = inst.args[1];
    if (multi_ptrs.count(vvi)) {
        fail_reason = "Store of a phi/select of local pointers";
        return;
    }
    uint32_t val_id = get_val(vvi);
    if (auto mit = multi_ptrs.find(pvi); mit != multi_ptrs.end()) {
        // Store to the selected candidate; the others get their own value back (Function/Private
        // memory is per invocation, so the rewrite is invisible).
        const MultiLocalPtr& m = mit->second;
        const uint32_t et = multi_elem(m);
        const uint32_t val_spv_t = mod.values[vvi].spv_type ? mod.values[vvi].spv_type
                                                             : map_type(mod.values[vvi].type_id);
        const uint32_t eb = spv.numeric_type_bits(et);
        if ((et != val_spv_t && (eb == 0 || eb != spv.numeric_type_bits(val_spv_t))) ||
            (m.cand_count() > 1 && (eb == 0 || m.storage == kSpvStorageWorkgroup))) {
            fail_reason = "Store type/storage through a phi/select of local pointers";
            return;
        }
        if (et != val_spv_t) {
            const uint32_t bc = spv.alloc_id();
            spv.emit_op(124 /* OpBitcast */, {et, bc, val_id});
            val_id = bc;
        }
        const std::vector<uint32_t> chains = multi_chains(m);
        auto cand_elem_t = [&](size_t c) -> uint32_t {
            if (!m.cands.empty() && m.cands[c].elem_spv_type != 0) return m.cands[c].elem_spv_type;
            return et;
        };
        auto val_for_cand = [&](size_t c) -> uint32_t {
            const uint32_t c_et = cand_elem_t(c);
            if (c_et == et) return val_id;
            const uint32_t bc = spv.alloc_id();
            spv.emit_op(124 /* OpBitcast */, {c_et, bc, val_id});
            return bc;
        };
        if (chains.size() == 1) {
            spv.emit_op(62 /* OpStore */, {chains[0], val_for_cand(0)});
            return;
        }
        for (size_t c = 0; c < chains.size(); ++c) {
            const uint32_t c_et = cand_elem_t(c);
            const uint32_t old = spv.alloc_id();
            spv.emit_op(61 /* OpLoad */, {c_et, old, chains[c]});
            const uint32_t eq = multi_is(m, c);
            const uint32_t nv = spv.alloc_id();
            spv.emit_op(169 /* OpSelect */, {c_et, nv, eq, val_for_cand(c), old});
            spv.emit_op(62 /* OpStore */, {chains[c], nv});
        }
        return;
    }
    if (local_ptrs.count(pvi)) {
        uint32_t dst_et = local_ptrs[pvi].elem_spv_type;
        uint32_t val_spv_t = mod.values[vvi].spv_type ? mod.values[vvi].spv_type : map_type(mod.values[vvi].type_id);
        if (LocalPtrPath vp; dst_et != 0 && val_spv_t != dst_et && local_ptrs[pvi].storage == kSpvStorageWorkgroup &&
                             local_vector_path(pvi, mod.values[vvi].type_id, vp)) {
            // A vector written over neighbouring array elements.
            const AirType& vt = mod.types[mod.values[vvi].type_id];
            const uint32_t et = map_type(vt.elems[0]), n = vt.count;
            for (uint32_t k = 0; k < n; ++k) {
                const uint32_t e = spv.alloc_id(), i = spv.alloc_id();
                spv.emit_op(81 /* OpCompositeExtract */, {et, e, val_id, k});
                spv.emit_op(128 /* OpIAdd */, {t_u32, i, vp.idxs.back(), spv.const_u32(k)});
                std::vector<uint32_t> idxs = vp.idxs;
                idxs.back() = i;
                if (guarded_wg_store_path(pvi, vp.root, idxs, vp.idx_types, {}, et, e)) continue;
                const uint32_t p = spv.alloc_id();
                Words ops{spv.type_pointer(kSpvStorageWorkgroup, et), p, vp.root};
                ops.insert(ops.end(), idxs.begin(), idxs.end());
                spv.emit_op(65 /* OpAccessChain */, ops);
                spv.emit_op(62 /* OpStore */, {p, e});
            }
            return;
        }
        if (dst_et != 0 && val_spv_t != dst_et) {
            // Type-punned store into a local (e.g. uint4 into a float4 array element, half2 into
            // a uint): bitcast between scalar/vector types of the same total width.
            uint32_t dst_ptr = local_ptrs[pvi].spv_ptr;
            uint32_t leaf_depth = 0;  // index-0 steps from the pointer to dst_ptr
            const uint32_t val_bits = spv.numeric_type_bits(val_spv_t);
            const bool vec3_from_vec4 = spv.numeric_type_bits(dst_et) == 96 && val_bits == 128;
            if (spv.numeric_type_bits(dst_et) != val_bits && val_bits != 0 && !vec3_from_vec4) {
                auto [leaf_ptr, leaf_t] = first_leaf_ptr(local_ptrs[pvi], val_bits, &leaf_depth);
                dst_ptr = leaf_ptr;
                dst_et = leaf_t;
            }
            const uint32_t db = spv.numeric_type_bits(dst_et), vb = spv.numeric_type_bits(val_spv_t);
            // <4 x T> stored into a 3-lane vector local (16-byte float3 / int3 in AIR): store lanes 0..2.
            const uint32_t d_air = local_ptrs[pvi].elem_air_type, v_air = mod.values[vvi].type_id;
            if (db == 96 && vb == 128 && dst_ptr == local_ptrs[pvi].spv_ptr && d_air < mod.types.size() &&
                v_air < mod.types.size() && mod.types[d_air].kind == AirType::Vector && mod.types[d_air].count == 3 &&
                mod.types[v_air].kind == AirType::Vector && mod.types[v_air].count == 4 &&
                !mod.types[v_air].elems.empty()) {
                const uint32_t v3_t = spv.type_vector(map_type(mod.types[v_air].elems[0]), 3);
                uint32_t narrow = spv.alloc_id();
                spv.emit_op(79 /* OpVectorShuffle */, {v3_t, narrow, val_id, val_id, 0, 1, 2});
                if (v3_t != dst_et) {
                    const uint32_t bc = spv.alloc_id();
                    spv.emit_op(124 /* OpBitcast */, {dst_et, bc, narrow});
                    narrow = bc;
                }
                if (!guarded_wg_store(pvi, {}, dst_et, narrow)) spv.emit_op(62 /* OpStore */, {dst_ptr, narrow});
                return;
            }
            std::vector<std::pair<std::vector<uint32_t>, uint32_t>> lanes64;
            const bool i64_into_lanes = dst_et != val_spv_t && !(db != 0 && db == vb) && v_air < mod.types.size() &&
                                        mod.types[v_air].kind == AirType::Int && mod.types[v_air].bits == 64 &&
                                        d_air < mod.types.size() &&
                                        (mod.types[d_air].kind == AirType::Struct ||
                                         mod.types[d_air].kind == AirType::Array) &&
                                        local_lanes32(d_air, 2, lanes64);
            if (i64_into_lanes) {
                // An i64 stored at the start of a local struct / array (the store half of the swap in
                // BitonicSort256CS / MergeCS, see the load): low word -> offset 0, high word -> offset 4.
                // The words by split_u64: OpBitcast u64 -> uvec2 loses 16 bits of the low word on Qualcomm's
                // compiler (driver self-test), where split_u64 converts and shifts instead.
                uint32_t words[2] = {};
                split_u64(val_id, words[0], words[1]);
                for (uint32_t k = 0; k < 2; ++k) {
                    const auto& [lp, lair] = lanes64[k];
                    if (lair == ~0u) continue;
                    const uint32_t st = map_type(lair);
                    uint32_t lane = words[k];
                    if (st != t_u32) {
                        const uint32_t bc = spv.alloc_id();
                        spv.emit_op(124 /* OpBitcast */, {st, bc, lane});
                        lane = bc;
                    }
                    if (guarded_wg_store(pvi, lp, st, lane)) continue;
                    uint32_t sp = local_ptrs[pvi].spv_ptr;
                    if (!lp.empty()) {
                        sp = spv.alloc_id();
                        Words ops{spv.type_pointer(local_ptrs[pvi].storage, st), sp, local_ptrs[pvi].spv_ptr};
                        for (uint32_t i : lp) ops.push_back(spv.const_u32(i));
                        spv.emit_op(65 /* OpAccessChain */, ops);
                    }
                    spv.emit_op(62 /* OpStore */, {sp, lane});
                }
            } else if (dst_et == val_spv_t) {
                if (!guarded_wg_store(pvi, std::vector<uint32_t>(leaf_depth, 0u), dst_et, val_id)) {
                    spv.emit_op(62 /* OpStore */, {dst_ptr, val_id});
                }
            } else if (db != 0 && db == vb) {
                uint32_t bc = spv.alloc_id();
                spv.emit_op(124 /* OpBitcast */, {dst_et, bc, val_id});
                if (!guarded_wg_store(pvi, std::vector<uint32_t>(leaf_depth, 0u), dst_et, bc)) {
                    spv.emit_op(62 /* OpStore */, {dst_ptr, bc});
                }
            } else if (std::vector<std::pair<std::vector<uint32_t>, uint32_t>> lanes;
                       v_air < mod.types.size() && mod.types[v_air].kind == AirType::Vector &&
                       !mod.types[v_air].elems.empty() && mod.types[v_air].count >= 2 && mod.types[v_air].count <= 4 &&
                       mod.types[v_air].elems[0] < mod.types.size() &&
                       (mod.types[mod.types[v_air].elems[0]].kind == AirType::Float ||
                        (mod.types[mod.types[v_air].elems[0]].kind == AirType::Int &&
                         mod.types[mod.types[v_air].elems[0]].bits == 32)) &&
                       d_air < mod.types.size() &&
                       (mod.types[d_air].kind == AirType::Struct || mod.types[d_air].kind == AirType::Array) &&
                       local_lanes32(d_air, mod.types[v_air].count, lanes)) {
                // <N x 32-bit> stored at the start of a local struct / array (float4 into { [16 x float3] }, 8 global
                // shaders): lane k -> the 32-bit scalar at byte offset 4k; lanes over padding are dropped.
                const uint32_t lt = map_type(mod.types[v_air].elems[0]);
                for (uint32_t k = 0; k < lanes.size(); ++k) {
                    const auto& [lp, lair] = lanes[k];
                    if (lair == ~0u) continue;
                    const uint32_t st = map_type(lair);
                    uint32_t lane = spv.alloc_id();
                    spv.emit_op(81 /* OpCompositeExtract */, {lt, lane, val_id, k});
                    if (st != lt) {
                        const uint32_t bc = spv.alloc_id();
                        spv.emit_op(124 /* OpBitcast */, {st, bc, lane});
                        lane = bc;
                    }
                    if (guarded_wg_store(pvi, lp, st, lane)) continue;
                    uint32_t sp = local_ptrs[pvi].spv_ptr;
                    if (!lp.empty()) {
                        sp = spv.alloc_id();
                        Words ops{spv.type_pointer(local_ptrs[pvi].storage, st), sp, local_ptrs[pvi].spv_ptr};
                        for (uint32_t i : lp) ops.push_back(spv.const_u32(i));
                        spv.emit_op(65 /* OpAccessChain */, ops);
                    }
                    spv.emit_op(62 /* OpStore */, {sp, lane});
                }
            } else if (db == 8 && (vb == 16 || vb == 32 || vb == 64 || vb == 128)) {
                const uint32_t byte_cnt = vb / 8;
                std::vector<uint32_t> words32;
                if (vb == 16) {
                    uint32_t i16v = val_id;
                    if (val_spv_t != t_i16) {
                        i16v = spv.alloc_id();
                        spv.emit_op(124 /* OpBitcast */, {t_i16, i16v, val_id});
                    }
                    const uint32_t u32v = spv.alloc_id();
                    spv.emit_op(113 /* OpUConvert */, {t_u32, u32v, i16v});
                    words32.push_back(u32v);
                } else if (vb == 32) {
                    uint32_t u32v = val_id;
                    if (val_spv_t != t_u32) {
                        u32v = spv.alloc_id();
                        spv.emit_op(124 /* OpBitcast */, {t_u32, u32v, val_id});
                    }
                    words32.push_back(u32v);
                } else if (vb == 64) {
                    uint32_t u64v = val_id;
                    if (val_spv_t != t_u64) {
                        u64v = spv.alloc_id();
                        spv.emit_op(124 /* OpBitcast */, {t_u64, u64v, val_id});
                    }
                    uint32_t lo = 0, hi = 0;
                    split_u64(u64v, lo, hi);
                    words32.push_back(lo);
                    words32.push_back(hi);
                } else {
                    uint32_t v4u = val_id;
                    if (val_spv_t != t_v4u32) {
                        v4u = spv.alloc_id();
                        spv.emit_op(124 /* OpBitcast */, {t_v4u32, v4u, val_id});
                    }
                    for (uint32_t wi = 0; wi < 4; ++wi) {
                        const uint32_t w = spv.alloc_id();
                        spv.emit_op(81 /* OpCompositeExtract */, {t_u32, w, v4u, wi});
                        words32.push_back(w);
                    }
                }
                std::vector<uint32_t> bytes(byte_cnt);
                for (uint32_t k = 0; k < byte_cnt; ++k) {
                    const uint32_t ex = spv.alloc_id();
                    spv.emit_op(203 /* OpBitFieldUExtract */,
                                {t_u32, ex, words32[k / 4], spv.const_u32((k % 4) * 8), spv.const_u32(8)});
                    const uint32_t b8 = spv.alloc_id();
                    spv.emit_op(113 /* OpUConvert */, {dst_et, b8, ex});
                    bytes[k] = b8;
                }
                bool wrote_multi = false;
                if (auto pit = local_paths.find(pvi); pit != local_paths.end()) {
                    LocalPtrPath bp = pit->second;
                    uint32_t cur_air = local_ptrs[pvi].elem_air_type;
                    for (uint32_t d = 0; d < leaf_depth && cur_air < mod.types.size(); ++d) {
                        const auto& t = mod.types[cur_air];
                        if (t.elems.empty()) break;
                        bp.idxs.push_back(spv.const_u32(0));
                        bp.idx_types.push_back(t_u32);
                        bp.last_count = (t.kind == AirType::Array || t.kind == AirType::Vector) ? t.count : 0;
                        bp.last_struct = t.kind == AirType::Struct ? cur_air : UINT32_MAX;
                        bp.last_field = 0;
                        cur_air = t.elems[0];
                    }
                    if (bp.last_count > 1 && !bp.idxs.empty()) {
                        wrote_multi = true;
                        const uint32_t base_i = index_u32(bp.idxs.back(), bp.idx_types.back());
                        const uint32_t pt = spv.type_pointer(local_ptrs[pvi].storage, dst_et);
                        for (uint32_t k = 0; k < byte_cnt; ++k) {
                            if (k == 0) {
                                if (!guarded_wg_store(pvi, std::vector<uint32_t>(leaf_depth, 0u), dst_et, bytes[0])) {
                                    spv.emit_op(62 /* OpStore */, {dst_ptr, bytes[0]});
                                }
                                continue;
                            }
                            const uint32_t sum = spv.alloc_id();
                            spv.emit_op(128 /* OpIAdd */, {t_u32, sum, base_i, spv.const_u32(k)});
                            const uint32_t idx_k = spv.alloc_id();
                            spv.emit_op(12 /* OpExtInst */,
                                        {t_u32, idx_k, glsl_ext, 38 /* UMin */, sum,
                                         spv.const_u32(bp.last_count - 1)});
                            std::vector<uint32_t> path_k = bp.idxs;
                            path_k.back() = idx_k;
                            std::vector<uint32_t> types_k = bp.idx_types;
                            types_k.back() = t_u32;
                            if (guarded_wg_store_path(pvi, bp.root, path_k, types_k, {}, dst_et, bytes[k])) continue;
                            const uint32_t sp_k = spv.alloc_id();
                            Words ops{pt, sp_k, bp.root};
                            ops.insert(ops.end(), path_k.begin(), path_k.end());
                            spv.emit_op(65 /* OpAccessChain */, ops);
                            spv.emit_op(62 /* OpStore */, {sp_k, bytes[k]});
                        }
                    }
                }
                if (!wrote_multi &&
                    !guarded_wg_store(pvi, std::vector<uint32_t>(leaf_depth, 0u), dst_et, bytes[0])) {
                    spv.emit_op(62 /* OpStore */, {dst_ptr, bytes[0]});
                }
            } else if (db == 16 && (vb == 32 || vb == 64)) {
                // A wider value (e.g. <4 x half> = 64 bits or <2 x half> / u32 = 32 bits) stored into a 16-bit local
                // element or vector/array of 16-bit elements (e.g. `store <4 x half> %v, ptr %alloca_v3f16`, where
                // Metal's 3-component half3 occupies 8 bytes in memory and LLVM stores it as a 4-lane vector). Split
                // into 16-bit lanes and write every lane that fits the local array/vector, matching the byte-split
                // path above — writing only lane 0 left y/z uninitialized in No Man's Sky's terrain/PBR shaders.
                std::vector<uint32_t> words32;
                if (vb == 64) {
                    uint32_t u64v = val_id;
                    if (val_spv_t != t_u64) {
                        u64v = spv.alloc_id();
                        spv.emit_op(124 /* OpBitcast */, {t_u64, u64v, val_id});
                    }
                    uint32_t lo = 0, hi = 0;
                    split_u64(u64v, lo, hi);
                    words32.push_back(lo);
                    words32.push_back(hi);
                } else {
                    uint32_t u32v = val_id;
                    if (val_spv_t != t_u32) {
                        u32v = spv.alloc_id();
                        spv.emit_op(124 /* OpBitcast */, {t_u32, u32v, val_id});
                    }
                    words32.push_back(u32v);
                }
                const uint32_t u16_t = spv.type_int(16, 0);
                const uint32_t half_cnt = vb / 16;
                std::vector<uint32_t> lanes(half_cnt);
                for (uint32_t k = 0; k < half_cnt; ++k) {
                    const uint32_t ex = spv.alloc_id();
                    spv.emit_op(203 /* OpBitFieldUExtract */,
                                {t_u32, ex, words32[k / 2], spv.const_u32((k % 2) * 16), spv.const_u32(16)});
                    const uint32_t h16 = spv.alloc_id();
                    spv.emit_op(113 /* OpUConvert */, {u16_t, h16, ex});
                    uint32_t lane = h16;
                    if (dst_et != u16_t) {
                        lane = spv.alloc_id();
                        spv.emit_op(124 /* OpBitcast */, {dst_et, lane, h16});
                    }
                    lanes[k] = lane;
                }
                bool wrote_multi = false;
                if (auto pit = local_paths.find(pvi); pit != local_paths.end()) {
                    LocalPtrPath bp = pit->second;
                    uint32_t cur_air = local_ptrs[pvi].elem_air_type;
                    for (uint32_t d = 0; d < leaf_depth && cur_air < mod.types.size(); ++d) {
                        const auto& t = mod.types[cur_air];
                        if (t.elems.empty()) break;
                        bp.idxs.push_back(spv.const_u32(0));
                        bp.idx_types.push_back(t_u32);
                        bp.last_count = (t.kind == AirType::Array || t.kind == AirType::Vector) ? t.count : 0;
                        bp.last_struct = t.kind == AirType::Struct ? cur_air : UINT32_MAX;
                        bp.last_field = 0;
                        cur_air = t.elems[0];
                    }
                    if (bp.last_count > 1 && !bp.idxs.empty()) {
                        wrote_multi = true;
                        const uint32_t base_i = index_u32(bp.idxs.back(), bp.idx_types.back());
                        const uint32_t pt = spv.type_pointer(local_ptrs[pvi].storage, dst_et);
                        const uint32_t write_cnt = std::min(half_cnt, bp.last_count);
                        for (uint32_t k = 0; k < write_cnt; ++k) {
                            if (k == 0) {
                                if (!guarded_wg_store(pvi, std::vector<uint32_t>(leaf_depth, 0u), dst_et, lanes[0])) {
                                    spv.emit_op(62 /* OpStore */, {dst_ptr, lanes[0]});
                                }
                                continue;
                            }
                            const uint32_t sum = spv.alloc_id();
                            spv.emit_op(128 /* OpIAdd */, {t_u32, sum, base_i, spv.const_u32(k)});
                            const uint32_t idx_k = spv.alloc_id();
                            spv.emit_op(12 /* OpExtInst */,
                                        {t_u32, idx_k, glsl_ext, 38 /* UMin */, sum,
                                         spv.const_u32(bp.last_count - 1)});
                            std::vector<uint32_t> path_k = bp.idxs;
                            path_k.back() = idx_k;
                            std::vector<uint32_t> types_k = bp.idx_types;
                            types_k.back() = t_u32;
                            if (guarded_wg_store_path(pvi, bp.root, path_k, types_k, {}, dst_et, lanes[k])) continue;
                            const uint32_t sp_k = spv.alloc_id();
                            Words ops{pt, sp_k, bp.root};
                            ops.insert(ops.end(), path_k.begin(), path_k.end());
                            spv.emit_op(65 /* OpAccessChain */, ops);
                            spv.emit_op(62 /* OpStore */, {sp_k, lanes[k]});
                        }
                    }
                }
                if (!wrote_multi &&
                    !guarded_wg_store(pvi, std::vector<uint32_t>(leaf_depth, 0u), dst_et, lanes[0])) {
                    spv.emit_op(62 /* OpStore */, {dst_ptr, lanes[0]});
                }
            } else {
                fail_reason = "Mismatched local alloca OpStore type (dst " + std::to_string(db) + " bits, value " +
                              std::to_string(vb) + " bits)";
            }
        } else if (!guarded_wg_store(pvi, {}, dst_et, val_id)) {
            spv.emit_op(62 /* OpStore */, {local_ptrs[pvi].spv_ptr, val_id});
        }
    } else {
        // The alignment the store states (none: the type's ABI alignment), as for LOAD.
        const uint64_t align = inst.align ? inst.align : air_type_align(mod, mod.values[vvi].type_id);
        if (in_parts(mod.values[vvi].type_id)) return emit_store_of(mod.values[vvi].type_id, align, store_addr_of(pvi), val_id);
        const uint32_t ptr_ty = spv.type_pointer(kSpvStoragePhysicalStorageBuffer, map_type(mod.values[vvi].type_id));
        const uint32_t ptr_id = spv.alloc_id();
        spv.emit_op(120 /* OpConvertUToPtr */, {ptr_ty, ptr_id, store_addr_of(pvi)});
        spv.emit_op(62 /* OpStore */, {ptr_id, val_id, 0x2, static_cast<uint32_t>(std::max<uint64_t>(1, align))});
    }
}

void AirLowering::lower_atomicrmw(const AirInst& inst) {
    if (inst.args.size() < 2) return;
    uint32_t pvi = inst.args[0];
    uint32_t rt = map_type(inst.explicit_type);
    uint32_t val = get_val(inst.args[1]);
    bool is_float = inst.explicit_type < mod.types.size() &&
                    (mod.types[inst.explicit_type].kind == AirType::Float ||
                     mod.types[inst.explicit_type].kind == AirType::Half);
    uint32_t res = spv.alloc_id();
    bool wg_ptr = local_ptrs.count(pvi) && local_ptrs[pvi].storage == kSpvStorageWorkgroup;
    if (local_ptrs.count(pvi) && !wg_ptr) {
        // Private/Function memory is per-invocation: a plain read-modify-write is exact.
        uint32_t ptr = local_ptrs[pvi].spv_ptr;
        if (local_ptrs[pvi].elem_spv_type != rt) {
            const auto [lp_ptr, lp_ty] = first_leaf_ptr(local_ptrs[pvi], spv.numeric_type_bits(rt));
            if (lp_ty != rt) {
                fail_reason = "Mismatched local atomicrmw pointer element type";
                return;
            }
            ptr = lp_ptr;
        }
        spv.emit_op(61 /* OpLoad */, {rt, res, ptr});
        uint32_t nv = 0;
        uint16_t op = 0;
        switch (inst.op_kind) {
            case 0: nv = val; break;
            case 1: op = is_float ? 129 : 128; break;  // add
            case 2: op = is_float ? 131 : 130; break;  // sub
            case 3: op = 199; break;                   // and
            case 5: op = 197; break;                   // or
            case 6: op = 198; break;                   // xor
            case 11: op = 129; break;                  // fadd
            case 12: op = 131; break;                  // fsub
            default: break;
        }
        if (op != 0) {
            nv = spv.alloc_id();
            spv.emit_op(op, {rt, nv, res, val});
        } else if (nv == 0) {
            // GLSL.std.450: UMin=38, SMin=39, UMax=41, SMax=42
            uint32_t ext = 0;
            switch (inst.op_kind) {
                case 7: ext = 42; break;   // max
                case 8: ext = 39; break;   // min
                case 9: ext = 41; break;   // umax
                case 10: ext = 38; break;  // umin
                default: break;
            }
            if (ext == 0) {
                fail_reason = "Unsupported local atomicrmw op " + std::to_string(inst.op_kind);
                return;
            }
            nv = spv.alloc_id();
            spv.emit_op(12 /* OpExtInst */, {rt, nv, glsl_ext, ext, res, val});
        }
        spv.emit_op(62 /* OpStore */, {ptr, nv});
    } else {
        uint16_t op = 0;
        switch (inst.op_kind) {
            case 0: op = 229; break;   // OpAtomicExchange
            case 1: op = 234; break;   // OpAtomicIAdd
            case 2: op = 235; break;   // OpAtomicISub
            case 3: op = 240; break;   // OpAtomicAnd
            case 5: op = 241; break;   // OpAtomicOr
            case 6: op = 242; break;   // OpAtomicXor
            case 7: op = 238; break;   // OpAtomicSMax
            case 8: op = 236; break;   // OpAtomicSMin
            case 9: op = 239; break;   // OpAtomicUMax
            case 10: op = 237; break;  // OpAtomicUMin
            default: break;
        }
        if (op == 0 || is_float) {
            fail_reason = "Unsupported atomicrmw op " + std::to_string(inst.op_kind);
            return;
        }
        if (const uint32_t bits = atomic_int_bits(inst.explicit_type); bits == 8 || bits == 16) {
            fail_reason = "Unsupported atomicrmw on a " + std::to_string(bits) + "-bit integer";
            return;
        } else if (bits == 64 && !use_int64_atomics(wg_ptr, "atomicrmw on a 64-bit integer")) {
            return;
        }
        if (wg_ptr) {
            uint32_t ptr = local_ptrs[pvi].spv_ptr;
            if (local_ptrs[pvi].elem_spv_type != rt) {
                auto [lp_ptr, lp_ty] = first_leaf_ptr(local_ptrs[pvi], spv.numeric_type_bits(rt));
                if (lp_ty != rt) {
                    fail_reason = "Mismatched workgroup atomic pointer element type";
                    return;
                }
                ptr = lp_ptr;
            }
            spv.emit_op(op, {rt, res, ptr, spv.const_u32(2 /* Workgroup */),
                             spv.const_u32(0 /* Relaxed */), wg_atomic_operand(op, rt, val)});
        } else {
            uint32_t ptr_ty = spv.type_pointer(kSpvStoragePhysicalStorageBuffer, rt);
            uint32_t ptr_id = spv.alloc_id();
            spv.emit_op(120 /* OpConvertUToPtr */, {ptr_ty, ptr_id, store_addr_of(pvi)});
            spv.emit_op(op, {rt, res, ptr_id, spv.const_u32(1 /* Device */), spv.const_u32(0 /* Relaxed */), val});
        }
    }
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
}

// OpAtomicCompareExchange on a 32-bit integer (relaxed, as the other atomics): the value that was there, 0 with
// fail_reason set. `pvi` is a device pointer or a threadgroup variable; per-invocation memory is a plain
// read-modify-write. A thread outside the grid exchanges the compared value for itself, which changes nothing.
uint32_t AirLowering::emit_compare_exchange(uint32_t pvi, uint32_t cmp, uint32_t val) {
    if (multi_ptrs.count(pvi)) {
        fail_reason = "Compare-exchange through a phi/select of local pointers";
        return 0;
    }
    const bool local = local_ptrs.count(pvi) != 0;
    const bool wg_ptr = local && local_ptrs[pvi].storage == kSpvStorageWorkgroup;
    uint32_t ptr = 0;
    if (local) {
        ptr = local_ptrs[pvi].spv_ptr;
        if (local_ptrs[pvi].elem_spv_type != t_u32) {
            auto [lp_ptr, lp_ty] = first_leaf_ptr(local_ptrs[pvi], 32);
            if (lp_ty != t_u32) {
                fail_reason = "Mismatched local compare-exchange pointer element type";
                return 0;
            }
            ptr = lp_ptr;
        }
    } else {
        ptr = spv.alloc_id();
        spv.emit_op(120 /* OpConvertUToPtr */, {spv.type_pointer(kSpvStoragePhysicalStorageBuffer, t_u32), ptr,
                                                store_addr_of(pvi)});
    }
    const uint32_t old = spv.alloc_id();
    if (local && !wg_ptr) {
        spv.emit_op(61 /* OpLoad */, {t_u32, old, ptr});
        const uint32_t eq = spv.alloc_id();
        spv.emit_op(170 /* OpIEqual */, {spv.type_bool(), eq, old, cmp});
        const uint32_t nv = spv.alloc_id();
        spv.emit_op(169 /* OpSelect */, {t_u32, nv, eq, val, old});
        spv.emit_op(62 /* OpStore */, {ptr, nv});
        return old;
    }
    if (wg_ptr && thread_inactive != 0) {
        const uint32_t nv = spv.alloc_id();
        spv.emit_op(169 /* OpSelect */, {t_u32, nv, thread_inactive, cmp, val});
        val = nv;
    }
    spv.emit_op(230 /* OpAtomicCompareExchange */,
                {t_u32, old, ptr, spv.const_u32(wg_ptr ? 2 /* Workgroup */ : 1 /* Device */),
                 spv.const_u32(0 /* Relaxed */), spv.const_u32(0 /* Relaxed */), val, cmp});
    return old;
}

// cmpxchg [ptr, compared, new] -> { value that was there, i1: they were equal }. First seen: CalcMeshMinDistance_cs of
// Assassin's Creed Shadows (a threadgroup hash map).
void AirLowering::lower_cmpxchg(const AirInst& inst) {
    if (inst.args.size() < 3 || inst.explicit_type >= mod.types.size()) return;
    const AirType& agg = mod.types[inst.explicit_type];
    if (agg.elems.size() != 2 || map_type(agg.elems[0]) != t_u32) {
        fail_reason = "Unsupported cmpxchg type";
        return;
    }
    const uint32_t bool_t = map_type(agg.elems[1]);
    const uint32_t cmp = get_val(inst.args[1]);
    const uint32_t old = emit_compare_exchange(inst.args[0], cmp, get_val(inst.args[2]));
    if (old == 0) return;
    const uint32_t eq = spv.alloc_id();
    spv.emit_op(170 /* OpIEqual */, {bool_t, eq, old, cmp});
    const uint32_t rt = map_type(inst.explicit_type);
    const uint32_t res = spv.alloc_id();
    spv.emit_op(80 /* OpCompositeConstruct */, {rt, res, old, eq});
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
}

// Push-constant loads (StageArgs table, null buffer) and the pointer guard's constants.
void AirLowering::setup_memory_guard() {
    // Late Function variables (structured CFG phis and spills) are inserted here, right after the alloca variables.
    entry_var_pos = spv.function_words();
    // Load StageArgs base BDA from Push Constants
    pc_member = (fn.stage == ShaderStage::Vertex) ? 0u : (fn.stage == ShaderStage::Fragment ? 1u : 2u);
    // MLR_MESH_BEGIN
    if (mesh_kind == MeshKind::Mesh) pc_member = 0;  // a mesh pipeline has no vertex function; the object function has 2
    // MLR_MESH_END
    pc_ptr = spv.alloc_id();
    spv.emit_op(65 /* OpAccessChain */, {spv.type_pointer(kSpvStoragePushConstant, t_u64), pc_ptr, var_pc, spv.const_u32(pc_member)});
    stage_args_bda = spv.alloc_id();
    spv.emit_op(61 /* OpLoad */, {t_u64, stage_args_bda, pc_ptr});
    null_pc_ptr = spv.alloc_id();
    spv.emit_op(65 /* OpAccessChain */, {spv.type_pointer(kSpvStoragePushConstant, t_u64), null_pc_ptr, var_pc, spv.const_u32(3)});
    null_bda = spv.alloc_id();
    spv.emit_op(61 /* OpLoad */, {t_u64, null_bda, null_pc_ptr});
    // The guard works on the two 32-bit halves of the address: Adreno has no 64-bit integer ALU, so 64-bit
    // sub / compare / add / select each lower to several instructions (~17 per guard); this form is ~8.
    //   valid      = (hi | (lo >> 24)) - 1 < 255   <=>  kMinValidAddr <= addr < 2^40 (addr_valid)
    //   redirected = {null_lo + (lo & (kNullGuardLimit - 1)), null_hi}
    // The runtime aligns null_bda to 1 MiB (metal_runtime kNullBufAlign), so the low-word add never carries and
    // the redirected address equals null_bda + (addr & (kNullGuardLimit - 1)) exactly.
    static_assert(kWildAddrLimit == (1ULL << 40) && kNullGuardLimit <= (1u << 20), "32-bit guard form assumptions");
    t_v2u32 = spv.type_vector(t_u32, 2);
    // The two 32-bit words of a u64. One OpBitcast to uvec2 where the driver gets that right; Qualcomm's compiler
    // returns only 16 bits of the low word for a value loaded from a push constant or from memory (metal_runtime's
    // driver self-test sets u64_split_by_bitcast_ok), so there it is a truncating convert and a shift.
    split_by_bitcast = u64_split_by_bitcast_ok();
    zext_by_join = !split_by_bitcast && !(translator_ab() & kTranslatorAbLegacyAddr64);
    split_u64(null_bda, null_lo, null_hi);
    if (loop_zero_wanted) {  // the low bits of an address on a 1 MiB boundary, or of 0
        loop_zero = spv.alloc_id();
        spv.emit_op(199 /* OpBitwiseAnd */, {t_u32, loop_zero, null_lo, spv.const_u32((1u << 20) - 1)});
    }
    static_assert(0x7FFFFu + 4u * kDynNullWordMask + kMaxGuardedOffsetDyn < kWriteSinkOffset,
                  "dynamic guarded offsets must stay in the null buffer's zero region");
}

// Local pointer roots (Private globals, allocas) and value analyses for the guard.
void AirLowering::setup_local_pointers() {
    for (auto [gidx, pvar] : global_priv_vars) {
        uint32_t et = map_type(mod.values[gidx].type_id);
        if (auto it = wg_u32_words.find(gidx); it != wg_u32_words.end()) {
            et = spv.type_array(t_u32, spv.const_u32(it->second));
        }
        local_ptrs[gidx] = {pvar, et, global_wg_vars.count(gidx) ? kSpvStorageWorkgroup : kSpvStoragePrivate,
                            mod.values[gidx].type_id};
        local_paths[gidx] = {pvar, et, {}, {}, 0};
    }
    for (auto [aidx, avar] : alloca_vars) {
        uint32_t air_et = mod.values[aidx].local_alloca_elem_air_type;
        local_ptrs[aidx] = {avar, map_type(air_et), kSpvStorageFunction, air_et};
        local_paths[aidx] = {avar, local_ptrs[aidx].elem_spv_type, {}, {}, 0};
    }
}

// Constant expressions, materialised in the entry block.
void AirLowering::resolve_constant_exprs() {
    // Materialize ConstantExprs (CE_BINOP/CE_CAST/CE_GEP/CE_INBOUNDS_GEP) in the function entry
    // block so they dominate all blocks (struct_cfg) and register Workgroup/Private
    // global base pointers/GEPs (e.g. `store 0, getelementptr(@prefixSum2, 0, 0)`) in local_ptrs.
    ce_state = std::vector<uint8_t>(mod.values.size(), 0);
    for (uint32_t vi = 0; vi < mod.values.size(); ++vi) {
        if (mod.values[vi].ce_rec_code != 0) resolve_ce(vi);
    }
}

}  // namespace machlator::gfx::metal::air
