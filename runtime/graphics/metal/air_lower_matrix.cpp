// SIMD-group matrices (MSL simdgroup_half8x8 / simdgroup_float8x8, AIR <64 x half> / <64 x float>).
//
// An 8x8 matrix is spread over the 32 lanes of a SIMD-group, two elements a lane. AIR keeps it in one <64 x T> value of
// which a thread may touch elements 0 and 1 only, its own two (thread_elements()). Which two they are is Apple's layout;
// Metal does not document it, but programs count on it (nxnative's video network writes its results with it):
//     row = 4 * bit4(lane) + bits 2:1 of the lane,   column = 4 * bit3(lane) + 2 * bit0(lane)   and the next one.
//
// A product needs a whole row of A and two whole columns of B in every lane. Vulkan has no such operation, and asking
// the other lanes for them takes ten shuffles, so a matrix that comes from memory reads them there itself: a value
// carries up to three forms, and only those somebody asks for are made (mat_need):
//     own   2 elements: (row, column), (row, column + 1)
//     row   8 elements of the lane's row, for a left operand
//     cols  8 x 2 elements of the lane's two columns, for a right operand
// A value that is not known to come from memory or a constant (mat_ready) has its own two only; its row or columns are
// then gathered from the other lanes where they are used, which is where Metal wants every lane of the group too.
// Part of the AIR -> SPIR-V lowering (class air::AirLowering, air_lower.hpp).

#include "air_lower.hpp"

#include <algorithm>
#include <functional>

#include "../../core/logger.hpp"

namespace machlator::gfx::metal::air {

namespace {

constexpr uint8_t kMatOwn = 1, kMatRow = 2, kMatCols = 4;
constexpr const char* kMatPrefix = "air.simdgroup_matrix_8x8_";

bool starts(const std::string& s, const char* p) { return s.rfind(p, 0) == 0; }

}  // namespace

bool AirLowering::is_matrix_type(uint32_t tid) const {
    if (tid >= mod.types.size()) return false;
    const AirType& t = mod.types[tid];
    if (t.kind != AirType::Vector || t.count != 64 || t.elems.empty() || t.elems[0] >= mod.types.size()) return false;
    const auto k = mod.types[t.elems[0]].kind;
    return k == AirType::Half || k == AirType::Float;
}

// The callee of a CALL when it is one of the matrix functions, without the common prefix ("load.v64f16.p1f16").
std::string AirLowering::matrix_call(const AirInst& inst) const {
    if (inst.rec_code != 34 /* CALL */ || inst.callee_val_idx >= mod.values.size()) return {};
    const std::string& n = mod.values[inst.callee_val_idx].name;
    return starts(n, kMatPrefix) ? n.substr(std::char_traits<char>::length(kMatPrefix)) : std::string();
}

// Which forms every matrix value has to carry, and which can be had without asking other lanes. Before the first
// map_type of a matrix: the forms decide its type.
void AirLowering::plan_matrices() {
    mat_used = false;
    type_ids.clear();
    for (const AirInst& in : mod.insts) {
        if (!matrix_call(in).empty()) {
            mat_used = true;
            break;
        }
    }
    if (!mat_used) return;
    const size_t nv = mod.values.size();
    // The local variable behind a pointer, or ~0u (device memory, a phi or select of pointers).
    auto root_of = [&](uint32_t vid) -> uint32_t {
        for (int depth = 0; depth < 64 && vid < nv; ++depth) {
            const AirInst* d = def_of(vid);
            if (d == nullptr) return ~0u;
            if (d->rec_code == 19 /* ALLOCA */) return vid;
            if ((d->rec_code == 43 /* GEP */ || (d->rec_code == 3 /* CAST */ && d->op_kind == 11)) && !d->args.empty()) {
                vid = d->args[0];
                continue;
            }
            return ~0u;
        }
        return ~0u;
    };
    auto is_mat = [&](uint32_t vid) { return vid < nv && is_matrix_type(mod.values[vid].type_id); };
    auto store_args = [&](const AirInst& in, uint32_t& ptr, uint32_t& val) {
        if ((in.rec_code != 24 && in.rec_code != 44) || in.args.size() < 2) return false;
        ptr = in.args[0];
        val = in.args[1];
        if (is_mat(ptr)) std::swap(ptr, val);
        return is_mat(val);
    };
    auto is_const = [&](uint32_t vid) {
        const AirValue& v = mod.values[vid];
        return v.kind == AirValue::Const && (v.is_null || v.is_undef);
    };

    // A struct or an array with a matrix in it.
    const std::function<bool(uint32_t, int)> holds_matrix = [&](uint32_t t, int depth) {
        if (depth > 8 || t >= mod.types.size()) return false;
        const AirType& at = mod.types[t];
        if (at.kind != AirType::Struct && at.kind != AirType::Array) return false;
        return std::any_of(at.elems.begin(), at.elems.end(), [&](uint32_t e) { return is_matrix_type(e) || holds_matrix(e, depth + 1); });
    };

    // The forms a local variable has to hold. What reads it whole (memcpy, a load of the struct around the matrix), or
    // through a pointer that cannot be followed (any_need), takes the matrix's own two elements from it.
    std::vector<uint8_t> root_need(nv, 0);
    uint8_t any_need = 0;

    // Ready: assumed for whatever only passes a value on, then taken back until nothing changes.
    mat_ready.assign(nv, 0);
    std::vector<uint8_t> root_ready(nv, 1);
    bool any_root_ready = true;  // false after a store through a pointer that cannot be followed
    std::vector<const AirInst*> work;
    for (const AirInst& in : mod.insts) {
        uint32_t p = 0, v = 0;
        const bool st = store_args(in, p, v);
        const bool def = in.val_idx != ~0u && in.val_idx < nv && is_matrix_type(in.explicit_type);
        if (st || def) work.push_back(&in);
        if (def) {
            const std::string c = matrix_call(in);
            const uint32_t rc = in.rec_code;
            mat_ready[in.val_idx] = starts(c, "load.") || starts(c, "init_filled.") || rc == 20 /* LOAD */ ||
                                    rc == 16 /* PHI */ || rc == 58 /* FREEZE */ || rc == 5 || rc == 29 /* SELECT */;
        }
        if (in.rec_code == 20 && !in.args.empty() && holds_matrix(in.explicit_type, 0)) {
            const uint32_t r = root_of(in.args[0]);
            (r == ~0u ? any_need : root_need[r]) |= kMatOwn;
        } else if ((in.rec_code == 24 || in.rec_code == 44) && in.args.size() >= 2 && !st) {  // a whole struct stored
            for (int k = 0; k < 2; ++k) {
                const uint32_t v2 = in.args[k];
                if (v2 >= nv || !holds_matrix(mod.values[v2].type_id, 0) || is_const(v2)) continue;
                if (const uint32_t r = root_of(in.args[1 - k]); r != ~0u) root_ready[r] = 0;
                else any_root_ready = false;
            }
        }
        // A local handed to a function (memcpy, memset): its contents are not followed.
        if (in.rec_code == 34 && in.callee_val_idx < nv && !starts(mod.values[in.callee_val_idx].name, "llvm.lifetime.")) {
            for (uint32_t a : in.args) {
                if (const uint32_t r = root_of(a); r != ~0u) {
                    root_ready[r] = 0;
                    root_need[r] = kMatOwn;
                }
            }
        }
    }
    auto ready = [&](uint32_t vid) { return vid < nv && (is_const(vid) || mat_ready[vid] != 0); };
    for (bool changed = true; changed;) {
        changed = false;
        for (const AirInst* in : work) {
            uint32_t p = 0, v = 0;
            if (store_args(*in, p, v)) {
                if (ready(v)) continue;
                const uint32_t r = root_of(p);
                if (r == ~0u ? any_root_ready : root_ready[r] != 0) changed = true;
                if (r == ~0u) any_root_ready = false;
                else root_ready[r] = 0;
                continue;
            }
            if (mat_ready[in->val_idx] == 0) continue;
            bool ok = true;
            if (in->rec_code == 20) {
                const uint32_t r = in->args.empty() ? ~0u : root_of(in->args[0]);
                ok = any_root_ready && r != ~0u && root_ready[r] != 0;
            } else if (in->rec_code == 16) {
                for (const auto& i : in->phi_incoming) ok = ok && i.first >= 0 && ready(static_cast<uint32_t>(i.first));
            } else if (in->rec_code == 58) {
                ok = !in->args.empty() && ready(in->args[0]);
            } else if (in->rec_code == 5 || in->rec_code == 29) {
                ok = in->args.size() >= 2 && ready(in->args[0]) && ready(in->args[1]);
            }
            if (!ok) {
                mat_ready[in->val_idx] = 0;
                changed = true;
            }
        }
    }

    // Need: what the uses ask for, handed back to where the value comes from.
    mat_need.assign(nv, 0);
    auto want = [&](uint32_t vid, uint8_t bits) {
        if (vid >= nv || !is_mat(vid) || (mat_need[vid] & bits) == bits) return false;
        mat_need[vid] |= bits;
        return true;
    };
    mat_carry_row = mat_carry_cols = false;
    for (const AirInst& in : mod.insts) {
        const std::string c = matrix_call(in);
        if (starts(c, "multiply") && in.args.size() >= 2) {
            for (uint32_t k = 0; k < in.args.size(); ++k) {
                const uint32_t v = in.args[k];
                const bool forms = k < 2 && ready(v);
                want(v, !forms ? kMatOwn : k == 0 ? kMatRow : kMatCols);
                if (!forms || is_const(v)) continue;
                const AirInst* d = def_of(v);
                if (d != nullptr && !matrix_call(*d).empty()) continue;  // its forms are at hand (mat_forms)
                (k == 0 ? mat_carry_row : mat_carry_cols) = true;
            }
            continue;
        }
        const uint32_t rc = in.rec_code;
        if (rc == 20 || rc == 24 || rc == 44 || rc == 16 || rc == 58 || rc == 5 || rc == 29) continue;
        for (uint32_t a : in.args) want(a, kMatOwn);
    }
    for (bool changed = true; changed;) {
        changed = false;
        for (const AirInst* in : work) {
            uint32_t p = 0, v = 0;
            if (store_args(*in, p, v)) {
                const uint32_t r = root_of(p);
                const uint8_t bits = r == ~0u ? kMatOwn : root_need[r] | any_need;
                changed = want(v, bits) || changed;
                continue;
            }
            const uint8_t bits = mat_need[in->val_idx];
            if (bits == 0) continue;
            if (in->rec_code == 20 && !in->args.empty()) {
                const uint32_t r = root_of(in->args[0]);
                uint8_t& need = r == ~0u ? any_need : root_need[r];
                if ((need & bits) != bits) {
                    need |= bits;
                    changed = true;
                }
            } else if (in->rec_code == 16) {
                for (const auto& i : in->phi_incoming) {
                    if (i.first >= 0) changed = want(static_cast<uint32_t>(i.first), bits) || changed;
                }
            } else if (in->rec_code == 58 || in->rec_code == 5 || in->rec_code == 29) {
                for (size_t k = 0; k < in->args.size() && k < 2; ++k) changed = want(in->args[k], bits) || changed;
            }
        }
    }
}

// Loops that go through arrays of matrices. A driver that does not unroll them keeps the matrices in an indexed array of
// registers, or spills them (Turnip: 100 of 170 instructions of a convolution's inner loop went into reading that array),
// so they are marked for unrolling; Metal's own compiler unrolls them too.
// A loop of two rounds is written by the compiler as a flag, phi [true, entry], [false, latch], beside a counter,
// phi [0, entry], [1, latch]. Drivers find the number of rounds only from a counter that grows by itself: the flag becomes counter + 1 < 2,
// and the latch stores counter + 1. Only where the flag ends the loop: in a longer one it says "the first round" and the
// counter stays 1.
void AirLowering::plan_matrix_loops() {
    if (!mat_used || !struct_cfg) return;
    mat_unroll_bb.assign(struct_phis_of_bb.size(), 0);
    auto of_matrices = [&](uint32_t vid) {  // a local variable that holds matrices
        const AirInst* d = vid < mod.values.size() ? def_of(vid) : nullptr;
        if (d == nullptr || d->rec_code != 19 /* ALLOCA */) return false;
        uint32_t t = mod.values[vid].local_alloca_elem_air_type;
        for (int depth = 0; depth < 8 && t < mod.types.size(); ++depth) {
            if (is_matrix_type(t)) return true;
            const AirType& at = mod.types[t];
            if ((at.kind != AirType::Array && at.kind != AirType::Struct) || at.elems.empty()) return false;
            t = at.elems[0];
        }
        return false;
    };
    for (const AirInst& gep : mod.insts) {
        if (gep.rec_code != 43 /* GEP */ || gep.args.empty() || !of_matrices(gep.args[0])) continue;
        std::vector<std::pair<uint32_t, int>> todo;
        for (size_t k = 1; k < gep.args.size(); ++k) todo.emplace_back(gep.args[k], 0);
        while (!todo.empty()) {
            const auto [vid, depth] = todo.back();
            todo.pop_back();
            const AirInst* d = vid < mod.values.size() ? def_of(vid) : nullptr;
            if (d == nullptr || depth > 6) continue;
            if (d->rec_code == 16 /* PHI */) {
                if (d->bb_idx < mat_unroll_bb.size()) mat_unroll_bb[d->bb_idx] = 1;
            } else if (d->rec_code == 2 /* BINOP */ || d->rec_code == 3 /* CAST */) {
                for (uint32_t a : d->args) todo.emplace_back(a, depth + 1);
            }
        }
    }
    auto constant = [&](const AirInst& phi, uint32_t k, uint64_t& v) {
        const int64_t id = phi.phi_incoming[k].first;
        if (id < 0 || static_cast<size_t>(id) >= mod.values.size()) return false;
        const AirValue& c = mod.values[static_cast<size_t>(id)];
        if (c.kind != AirValue::Const || c.is_undef || c.ce_rec_code != 0) return false;
        v = c.is_null ? 0 : c.u_val;
        return true;
    };
    // Whether the loop at `head` can come round through `latch` in a round whose flag is false.
    auto goes_on = [&](uint32_t head, uint32_t latch, uint32_t flag) {
        std::vector<uint8_t> seen(struct_term_inst.size(), 0);
        std::vector<uint32_t> todo{head};
        while (!todo.empty()) {
            const uint32_t b = todo.back();
            todo.pop_back();
            if (b >= seen.size() || seen[b] || struct_term_inst[b] < 0) continue;
            seen[b] = 1;
            const AirInst& t = mod.insts[static_cast<size_t>(struct_term_inst[b])];
            const size_t from = todo.size();
            if (t.rec_code == 12 /* SWITCH */) {
                todo.push_back(static_cast<uint32_t>(t.args[1]));
                for (const auto& c : t.switch_cases) todo.push_back(static_cast<uint32_t>(c.second));
            } else {
                if (t.args.size() < 3 || t.args[2] != flag) todo.push_back(static_cast<uint32_t>(t.args[0]));
                if (t.args.size() >= 3) todo.push_back(static_cast<uint32_t>(t.args[1]));
            }
            if (b == latch && std::find(todo.begin() + static_cast<ptrdiff_t>(from), todo.end(), head) != todo.end()) return true;
        }
        return false;
    };
    for (const auto& phis : struct_phis_of_bb) {
        for (uint32_t pi : phis) {
            const AirInst& flag = mod.insts[pi];
            uint64_t a = 0, b = 0;
            if (flag.phi_incoming.size() != 2 || map_type(flag.explicit_type) != t_bool) continue;
            if (!constant(flag, 0, a) || !constant(flag, 1, b) || (a & 1) == (b & 1)) continue;
            const uint32_t first = (a & 1) != 0 ? 0 : 1;
            const uint32_t entry = flag.phi_incoming[first].second, latch = flag.phi_incoming[1 - first].second;
            for (uint32_t ci : phis) {
                const AirInst& count = mod.insts[ci];
                if (count.phi_incoming.size() != 2 || map_type(count.explicit_type) != t_u32) continue;
                const uint32_t e = count.phi_incoming[0].second == entry ? 0 : 1;
                if (count.phi_incoming[e].second != entry || count.phi_incoming[1 - e].second != latch) continue;
                if (!constant(count, e, a) || !constant(count, 1 - e, b) || a != 0 || b != 1) continue;
                if (goes_on(flag.bb_idx, latch, flag.val_idx)) break;
                two_step_first[flag.val_idx] = count.val_idx;
                two_step_latch[count.val_idx] = latch;
                break;
            }
        }
    }
}

// The SPIR-V type of a matrix of `scalar`: its own two elements, and behind them the forms some value has to carry
// through a variable, a phi or a select.
uint32_t AirLowering::matrix_type(uint32_t scalar) {
    const uint32_t v2 = spv.type_vector(scalar, 2);
    if (!mat_carry_row && !mat_carry_cols) return v2;
    std::vector<uint32_t> ms{v2};
    if (mat_carry_row) ms.insert(ms.end(), 2, spv.type_vector(scalar, 4));
    if (mat_carry_cols) ms.insert(ms.end(), 8, v2);
    return spv.type_struct(ms);
}

// The lane's place in a matrix, in the entry block.
void AirLowering::setup_matrix_lane() {
    if (!mat_used || var_sg_lane == 0) return;
    auto op = [&](uint32_t opcode, uint32_t type, uint32_t a, uint32_t b) {
        const uint32_t id = spv.alloc_id();
        spv.emit_op(opcode, {type, id, a, b});
        return id;
    };
    const uint32_t lane = sg_wave_lane();
    auto bits = [&](int shift, uint32_t mask) {  // (lane >> shift) & mask, a negative shift to the left
        const uint32_t s = shift == 0 ? lane
                                      : op(shift > 0 ? 194 /* OpShiftRightLogical */ : 196 /* OpShiftLeftLogical */, t_u32,
                                           lane, spv.const_u32(static_cast<uint32_t>(shift > 0 ? shift : -shift)));
        return sg_and(s, mask);
    };
    mat_lane_row = op(197 /* OpBitwiseOr */, t_u32, bits(2, 4), bits(1, 3));
    mat_lane_col = op(197 /* OpBitwiseOr */, t_u32, bits(1, 4), bits(-1, 2));
    static constexpr uint32_t kLaneBit[5] = {1, 8, 2, 4, 16};  // column / 2: bits 0, 1; row: bits 0, 1, 2
    for (uint32_t k = 0; k < 5; ++k) {
        mat_lane_bit[k] = op(171 /* OpINotEqual */, t_bool, sg_and(lane, kLaneBit[k]), spv.const_u32(0));
    }
}

uint32_t AirLowering::matrix_scalar_air(uint32_t vid) const {
    return mod.types[mod.values[vid].type_id].elems[0];
}

// The forms a value was made with, when its definition dominates this use.
const AirLowering::MatForms* AirLowering::matrix_forms_here(uint32_t vid) const {
    auto it = mat_forms.find(vid);
    if (it == mat_forms.end()) return nullptr;
    if (struct_spill && vid < spill_escapes.size() && spill_escapes[vid] && spill_def_bb[vid] != spill_cur_bb) return nullptr;
    return &it->second;
}

uint32_t AirLowering::matrix_member(uint32_t vid, uint32_t member, uint32_t type) {
    const uint32_t r = spv.alloc_id();
    spv.emit_op(81 /* OpCompositeExtract */, {type, r, get_val(vid), member});
    return r;
}

uint32_t AirLowering::matrix_own(uint32_t vid) {
    if (const MatForms* f = matrix_forms_here(vid); f != nullptr && f->own != 0) return f->own;
    const uint32_t s = map_type(matrix_scalar_air(vid));
    if (!mat_carry_row && !mat_carry_cols) return get_val(vid);
    if (mod.values[vid].kind == AirValue::Const) return spv.const_null(spv.type_vector(s, 2));
    return matrix_member(vid, 0, spv.type_vector(s, 2));
}

// The own elements of `n` lanes of this lane's group, one per combination of the lane bits `bit` (indices into
// mat_lane_bit), in the order of those bits' values: element k is what the lane with the bits of k has.
std::vector<uint32_t> AirLowering::matrix_gather(uint32_t own, uint32_t scalar, std::initializer_list<uint32_t> bit) {
    static constexpr uint32_t kLaneBit[5] = {1, 8, 2, 4, 16};
    spv.add_capability(61 /* GroupNonUniform */);
    spv.add_capability(65 /* GroupNonUniformShuffle */);
    const uint32_t v2 = spv.type_vector(scalar, 2);
    const bool half = scalar != t_f32;
    const uint32_t pt = half ? t_u32 : v2;  // two halves travel as one word
    uint32_t packed = own;
    if (half) {
        packed = spv.alloc_id();
        spv.emit_op(124 /* OpBitcast */, {pt, packed, own});
    }
    std::vector<uint32_t> got(size_t{1} << bit.size(), packed);
    for (uint32_t k = 1; k < got.size(); ++k) {
        uint32_t mask = 0, i = 0;
        for (uint32_t b : bit) {
            if ((k >> i++) & 1u) mask |= kLaneBit[b];
        }
        got[k] = spv.alloc_id();
        spv.emit_op(346 /* OpGroupNonUniformShuffleXor */, {pt, got[k], spv.const_u32(3 /* Subgroup */), packed, spv.const_u32(mask)});
    }
    // got[k] is the lane whose bits differ from this lane's by k: exchange by each set bit of this lane.
    uint32_t i = 0;
    for (uint32_t b : bit) {
        std::vector<uint32_t> next(got.size());
        for (uint32_t k = 0; k < got.size(); ++k) {
            next[k] = spv.alloc_id();
            uint32_t cond = mat_lane_bit[b];
            if (!half) {
                const uint32_t b2 = spv.alloc_id();
                spv.emit_op(80 /* OpCompositeConstruct */, {spv.type_vector(t_bool, 2), b2, cond, cond});
                cond = b2;
            }
            spv.emit_op(169 /* OpSelect */, {pt, next[k], cond, got[k ^ (1u << i)], got[k]});
        }
        got = std::move(next);
        ++i;
    }
    if (half) {
        for (uint32_t& g : got) {
            const uint32_t u = spv.alloc_id();
            spv.emit_op(124 /* OpBitcast */, {v2, u, g});
            g = u;
        }
    }
    return got;
}

// The 8 elements of the lane's row, as scalars.
std::vector<uint32_t> AirLowering::matrix_row(uint32_t vid) {
    const uint32_t s = map_type(matrix_scalar_air(vid));
    std::vector<uint32_t> parts;  // vectors that make up the row
    const MatForms* f = matrix_forms_here(vid);
    if (f != nullptr && f->row[0] != 0) {
        parts = {f->row[0], f->row[1]};
    } else if (is_const_zero(vid)) {
        return std::vector<uint32_t>(8, spv.const_null(s));
    } else if (mat_carry_row && vid < mat_ready.size() && mat_ready[vid] && (mat_need[vid] & kMatRow)) {
        const uint32_t v4 = spv.type_vector(s, 4);
        parts = {matrix_member(vid, 1, v4), matrix_member(vid, 2, v4)};
    } else {
        parts = matrix_gather(matrix_own(vid), s, {0, 1});
    }
    std::vector<uint32_t> out;
    const uint32_t per = 8 / static_cast<uint32_t>(parts.size());
    for (uint32_t c = 0; c < 8; ++c) {
        out.push_back(spv.alloc_id());
        spv.emit_op(81 /* OpCompositeExtract */, {s, out.back(), parts[c / per], c % per});
    }
    return out;
}

// The lane's two columns: for each of the 8 rows a vector of the two elements.
std::vector<uint32_t> AirLowering::matrix_cols(uint32_t vid) {
    const uint32_t s = map_type(matrix_scalar_air(vid));
    const uint32_t v2 = spv.type_vector(s, 2);
    const MatForms* f = matrix_forms_here(vid);
    if (f != nullptr && f->cols[0] != 0) return std::vector<uint32_t>(f->cols, f->cols + 8);
    if (is_const_zero(vid)) return std::vector<uint32_t>(8, spv.const_null(v2));
    if (mat_carry_cols && vid < mat_ready.size() && mat_ready[vid] && (mat_need[vid] & kMatCols)) {
        std::vector<uint32_t> out;
        for (uint32_t k = 0; k < 8; ++k) out.push_back(matrix_member(vid, (mat_carry_row ? 3 : 1) + k, v2));
        return out;
    }
    return matrix_gather(matrix_own(vid), s, {2, 3, 4});
}

// A new matrix value of the forms in `f`.
void AirLowering::set_matrix(const AirInst& inst, uint32_t scalar, const MatForms& f) {
    AirValue& v = mod.values[inst.val_idx];
    const uint32_t t = matrix_type(scalar);
    const uint32_t v2 = spv.type_vector(scalar, 2);
    const uint32_t own = f.own != 0 ? f.own : spv.const_undef(v2);
    mat_forms[inst.val_idx] = f;
    v.spv_type = t;
    if (t == v2) {
        v.spv_id = own;
        return;
    }
    Words w{t, spv.alloc_id(), own};
    if (mat_carry_row) {
        const uint32_t v4 = spv.type_vector(scalar, 4);
        for (uint32_t r : f.row) w.push_back(r != 0 ? r : spv.const_undef(v4));
    }
    if (mat_carry_cols) {
        for (uint32_t c : f.cols) w.push_back(c != 0 ? c : spv.const_undef(v2));
    }
    spv.emit_op(80 /* OpCompositeConstruct */, w);
    v.spv_id = w[1];
}

// The path of a local pointer down to a scalar that is an array element (index 0 of every aggregate on the way).
bool AirLowering::local_scalar_path(uint32_t pvi, LocalPtrPath& p, uint32_t& scalar_air) {
    auto lp = local_ptrs.find(pvi);
    auto pp = local_paths.find(pvi);
    if (lp == local_ptrs.end() || pp == local_paths.end()) return false;
    p = pp->second;
    uint32_t at = lp->second.elem_air_type;
    if (wg_u32_spv_arr_types.count(lp->second.elem_spv_type) != 0 ||
        (at < mod.types.size() && lp->second.elem_spv_type != map_type(at))) {
        return false;  // declared as another type than AIR's
    }
    for (int depth = 0; depth < 8 && at < mod.types.size(); ++depth) {
        const AirType& t = mod.types[at];
        if ((t.kind != AirType::Array && t.kind != AirType::Struct && t.kind != AirType::Vector) || t.elems.empty()) break;
        p.idxs.push_back(spv.const_u32(0));
        p.idx_types.push_back(t_u32);
        p.last_count = t.kind == AirType::Struct ? 0 : t.count;
        at = t.elems[0];
    }
    scalar_air = at;
    return p.last_count > 0 && !p.idxs.empty() && at < mod.types.size();
}

// Element (row, column) of the matrix in memory is at pointer + (origin.x + column) * strides.x + (origin.y + row) *
// strides.y, in elements (a transposed load has the strides the other way round).
struct AirLowering::MatMemory {
    bool local = false;
    uint32_t scalar = 0;       // SPIR-V type of an element
    uint32_t bytes = 2;        // ... and its size
    uint32_t pvi = 0;          // the pointer
    LocalPtrPath path;         // local: the last index is the matrix's first element, clamped for the whole matrix
    bool clamp_each = false;   // local: the array is smaller than the matrix
    // Local: halves kept in an array of 32-bit words, two in each (`(threadgroup half*)words`). The path's last index and
    // last_count then count halves; even: ids known to be even numbers.
    bool words = false;
    std::unordered_set<uint32_t> even;
    uint32_t base = 0;         // device: guarded address (u64) of the first element
    bool read_only = false;
    uint32_t sx = 0, sy = 0;   // strides (u32 ids), and their values when constant
    uint32_t csx = 0, csy = 0;
    bool cx = false, cy = false;
};

bool AirLowering::matrix_memory(const AirInst& inst, uint32_t first_arg, uint32_t scalar, bool store, MatMemory& m) {
    if (inst.args.size() < first_arg + 4) return false;
    m.pvi = inst.args[first_arg];
    m.scalar = scalar;
    m.bytes = scalar == t_f32 ? 4 : 2;
    // Component k of a <2 x i64> operand as u32; *cv = its value when constant.
    auto comp = [&](uint32_t vid, uint32_t k, uint32_t& cv, bool& is_c) -> uint32_t {
        const AirValue& v = mod.values[vid];
        is_c = false;
        if (v.kind == AirValue::Const && v.ce_rec_code == 0) {
            is_c = true;
            cv = 0;
            if (!v.is_null && !v.is_undef) {
                if (k < v.data_words.size()) cv = static_cast<uint32_t>(v.data_words[k]);
                else if (k < v.elems.size()) cv = static_cast<uint32_t>(mod.values[v.elems[k]].u_val);
                else is_c = false;
            }
            if (is_c) return spv.const_u32(cv);
        }
        const uint32_t e = spv.alloc_id(), u = spv.alloc_id();
        spv.emit_op(81 /* OpCompositeExtract */, {t_u64, e, get_val(vid), k});
        spv.emit_op(113 /* OpUConvert */, {t_u32, u, e});
        return u;
    };
    uint32_t cox = 0, coy = 0;
    bool kox = false, koy = false;
    m.sx = comp(inst.args[first_arg + 2], 0, m.csx, m.cx);
    m.sy = comp(inst.args[first_arg + 2], 1, m.csy, m.cy);
    const uint32_t ox = comp(inst.args[first_arg + 3], 0, cox, kox);
    const uint32_t oy = comp(inst.args[first_arg + 3], 1, coy, koy);
    // The matrix's first element, counted from the pointer.
    uint32_t origin = 0, c_origin = 0;
    if (kox && koy && m.cx && m.cy) {
        c_origin = cox * m.csx + coy * m.csy;
    } else {
        const uint32_t a = spv.alloc_id(), b = spv.alloc_id();
        origin = spv.alloc_id();
        spv.emit_op(132 /* OpIMul */, {t_u32, a, ox, m.sx});
        spv.emit_op(132 /* OpIMul */, {t_u32, b, oy, m.sy});
        spv.emit_op(128 /* OpIAdd */, {t_u32, origin, a, b});
    }
    if (c_origin != 0) origin = spv.const_u32(c_origin);
    if (local_ptrs.count(m.pvi)) {
        uint32_t scalar_air = 0;
        if (!local_scalar_path(m.pvi, m.path, scalar_air)) return false;
        m.words = map_type(scalar_air) == t_u32 && scalar != t_f32 && m.path.last_count < 0x40000000u;
        if (map_type(scalar_air) != scalar && !m.words) return false;
        m.local = true;
        uint32_t first = index_u32(m.path.idxs.back(), m.path.idx_types.back());
        bool even = false;
        if (m.words) {
            const uint32_t w = first;
            first = spv.alloc_id();
            spv.emit_op(196 /* OpShiftLeftLogical */, {t_u32, first, w, spv.const_u32(1)});
            m.path.last_count *= 2;
            even = origin == 0 || (c_origin != 0 && c_origin % 2 == 0);
        }
        if (origin != 0) {
            const uint32_t s = spv.alloc_id();
            spv.emit_op(128 /* OpIAdd */, {t_u32, s, first, origin});
            first = s;
        }
        // One clamp for the whole matrix: neighbouring elements stay neighbours for the driver, which then reads them
        // together.
        const uint64_t span = m.cx && m.cy ? 7ull * m.csx + 7ull * m.csy : ~0ull;
        m.clamp_each = span >= m.path.last_count;
        if (!m.clamp_each) {
            const uint32_t c = spv.alloc_id();
            spv.emit_op(12 /* OpExtInst */, {t_u32, c, glsl_ext, 38 /* UMin */, first,
                                             spv.const_u32(m.path.last_count - 1 - static_cast<uint32_t>(span))});
            first = c;
            even = even && (m.path.last_count - 1 - span) % 2 == 0;
        }
        if (even) m.even.insert(first);
        m.path.idxs.back() = first;
        m.path.idx_types.back() = t_u32;
        return true;
    }
    if (multi_ptrs.count(m.pvi)) return false;
    if (store) {
        m.base = get_val(m.pvi);  // each element's address goes through store_addr
    } else {
        m.base = has_guard_here(m.pvi) ? mod.values[m.pvi].guarded_spv_id : guard_addr(get_val(m.pvi));
        m.read_only = is_constant_ptr(m.pvi);
    }
    if (origin != 0) {
        const uint32_t b = spv.alloc_id(), w = spv.alloc_id(), s = spv.alloc_id();
        spv.emit_op(132 /* OpIMul */, {t_u32, b, origin, spv.const_u32(m.bytes)});
        spv.emit_op(113 /* OpUConvert */, {t_u64, w, b});
        spv.emit_op(128 /* OpIAdd */, {t_u64, s, m.base, w});
        m.base = s;
    }
    return true;
}

// r * strides.y + c * strides.x: `lane_row` / `lane_col` add the lane's own row / column to the constant ones.
uint32_t AirLowering::matrix_offset(MatMemory& m, bool lane_row, bool lane_col) {
    uint32_t sum = 0;
    const bool even = m.words && (!lane_row || (m.cy && m.csy % 2 == 0));  // the lane's column is an even number
    auto add = [&](uint32_t what, uint32_t stride, bool is_c, uint32_t cv) {
        uint32_t t = what;
        if (!is_c || cv != 1) {
            t = spv.alloc_id();
            spv.emit_op(132 /* OpIMul */, {t_u32, t, what, stride});
        }
        if (sum != 0) {
            const uint32_t s = spv.alloc_id();
            spv.emit_op(128 /* OpIAdd */, {t_u32, s, sum, t});
            t = s;
        }
        sum = t;
    };
    if (lane_row) add(mat_lane_row, m.sy, m.cy, m.csy);
    if (lane_col) add(mat_lane_col, m.sx, m.cx, m.csx);
    if (even) m.even.insert(sum);
    return sum;
}

// `n` (1, 2 or 4) neighbouring elements, the first one at `off` (matrix_offset) + row * strides.y + col * strides.x.
uint32_t AirLowering::matrix_fetch(const MatMemory& m, uint32_t off, uint32_t row, uint32_t col, uint32_t n) {
    uint32_t at = off;
    if (!(m.cx && m.cy)) {
        for (const auto& [k, s] : {std::pair{row, m.sy}, std::pair{col, m.sx}}) {
            if (k == 0) continue;
            const uint32_t t = spv.alloc_id(), a = spv.alloc_id();
            spv.emit_op(132 /* OpIMul */, {t_u32, t, spv.const_u32(k), s});
            spv.emit_op(128 /* OpIAdd */, {t_u32, a, at, t});
            at = a;
        }
    }
    const uint32_t c = m.cx && m.cy ? row * m.csy + col * m.csx : 0;
    const uint32_t vt = n == 1 ? m.scalar : spv.type_vector(m.scalar, n);
    if (!m.local) {
        // The address of the row or column first, the constant part last: the driver puts that into the instruction.
        auto it = mat_addr_of.find({m.base, at});
        uint32_t a = it != mat_addr_of.end() && it->second.second == spv.blocks_begun() ? it->second.first : 0;
        if (a == 0) {
            const uint32_t b = spv.alloc_id(), w = spv.alloc_id();
            a = spv.alloc_id();
            spv.emit_op(132 /* OpIMul */, {t_u32, b, at, spv.const_u32(m.bytes)});
            spv.emit_op(113 /* OpUConvert */, {t_u64, w, b});
            spv.emit_op(128 /* OpIAdd */, {t_u64, a, m.base, w});
            mat_addr_of[{m.base, at}] = {a, spv.blocks_begun()};
        }
        if (c != 0) {
            const uint32_t s = spv.alloc_id();
            spv.emit_op(128 /* OpIAdd */, {t_u64, s, a, spv.const_u64(uint64_t{c} * m.bytes)});
            a = s;
        }
        return emit_phys_load(vt, m.bytes, a, true, m.read_only);
    }
    std::vector<uint32_t> es;
    if (m.words && !m.clamp_each && n % 2 == 0 && c % 2 == 0 && m.even.count(at) && m.even.count(m.path.idxs.back())) {
        for (uint32_t k = 0; k < n; k += 2) {  // whole words
            const uint32_t u = spv.alloc_id();
            es.push_back(spv.alloc_id());
            spv.emit_op(61 /* OpLoad */, {t_u32, u, matrix_local_ptr(m, at, c + k)});
            spv.emit_op(124 /* OpBitcast */, {spv.type_vector(m.scalar, 2), es.back(), u});
        }
        if (n == 2) return es[0];
        Words w{vt, spv.alloc_id()};
        w.insert(w.end(), es.begin(), es.end());
        spv.emit_op(80 /* OpCompositeConstruct */, w);
        return w[1];
    }
    for (uint32_t k = 0; k < n; ++k) {
        const uint32_t e = spv.alloc_id();
        if (m.words) {
            uint32_t bit = 0;
            const uint32_t u = spv.alloc_id(), s = spv.alloc_id(), v = spv.alloc_id();
            spv.emit_op(61 /* OpLoad */, {t_u32, u, matrix_local_ptr(m, at, c + k, &bit)});
            spv.emit_op(194 /* OpShiftRightLogical */, {t_u32, s, u, bit});
            spv.emit_op(124 /* OpBitcast */, {spv.type_vector(m.scalar, 2), v, s});
            spv.emit_op(81 /* OpCompositeExtract */, {m.scalar, e, v, 0});
            es.push_back(e);
            continue;
        }
        spv.emit_op(61 /* OpLoad */, {m.scalar, e, matrix_local_ptr(m, at, c + k)});
        es.push_back(e);
    }
    if (n == 1) return es[0];
    Words w{vt, spv.alloc_id()};
    w.insert(w.end(), es.begin(), es.end());
    spv.emit_op(80 /* OpCompositeConstruct */, w);
    return w[1];
}

// Index of a matrix element in the local array: the matrix's first element + `at` + `c`.
uint32_t AirLowering::matrix_local_index(const MatMemory& m, uint32_t at, uint32_t c) {
    uint32_t i = spv.alloc_id();
    spv.emit_op(128 /* OpIAdd */, {t_u32, i, m.path.idxs.back(), at});
    if (c != 0) {
        const uint32_t s = spv.alloc_id();
        spv.emit_op(128 /* OpIAdd */, {t_u32, s, i, spv.const_u32(c)});
        i = s;
    }
    if (m.clamp_each) {
        const uint32_t s = spv.alloc_id();
        spv.emit_op(12 /* OpExtInst */, {t_u32, s, glsl_ext, 38 /* UMin */, i, spv.const_u32(m.path.last_count - 1)});
        i = s;
    }
    return i;
}

// bit: m.words: where the half starts in its word.
uint32_t AirLowering::matrix_local_ptr(const MatMemory& m, uint32_t at, uint32_t c, uint32_t* bit) {
    uint32_t i = matrix_local_index(m, at, c);
    if (m.words) {
        const uint32_t w = spv.alloc_id();
        spv.emit_op(194 /* OpShiftRightLogical */, {t_u32, w, i, spv.const_u32(1)});
        if (bit != nullptr) {
            const uint32_t odd = spv.alloc_id();
            *bit = spv.alloc_id();
            spv.emit_op(199 /* OpBitwiseAnd */, {t_u32, odd, i, spv.const_u32(1)});
            spv.emit_op(196 /* OpShiftLeftLogical */, {t_u32, *bit, odd, spv.const_u32(4)});
        }
        i = w;
    }
    const uint32_t p = spv.alloc_id();
    Words w{spv.type_pointer(local_ptrs[m.pvi].storage, m.words ? t_u32 : m.scalar), p, m.path.root};
    w.insert(w.end(), m.path.idxs.begin(), m.path.idxs.end() - 1);
    w.push_back(i);
    spv.emit_op(65 /* OpAccessChain */, w);
    return p;
}

void AirLowering::matrix_load(const AirInst& inst, uint32_t scalar) {
    MatMemory m;
    if (!matrix_memory(inst, 0, scalar, false, m)) {
        fail_reason = "SIMD-group matrix load: unsupported pointer or operands";
        return;
    }
    uint8_t need = inst.val_idx < mat_need.size() ? mat_need[inst.val_idx] : kMatOwn;
    // Its forms are out of reach of a use past a relocated block, which then asks the other lanes for them.
    if (struct_spill && inst.val_idx < spill_escapes.size() && spill_escapes[inst.val_idx]) need |= kMatOwn;
    const uint32_t v2 = spv.type_vector(scalar, 2), v4 = spv.type_vector(scalar, 4);
    auto join = [&](uint32_t t, std::initializer_list<uint32_t> es) {
        Words w{t, spv.alloc_id()};
        w.insert(w.end(), es.begin(), es.end());
        spv.emit_op(80 /* OpCompositeConstruct */, w);
        return w[1];
    };
    const bool along_rows = m.cx && m.csx == 1;  // the elements of a row are neighbours in memory
    const bool along_cols = m.cy && m.csy == 1;
    MatForms f;
    if (need & kMatOwn) {
        const uint32_t off = matrix_offset(m, true, true);
        f.own = along_rows ? matrix_fetch(m, off, 0, 0, 2)
                           : join(v2, {matrix_fetch(m, off, 0, 0, 1), matrix_fetch(m, off, 0, 1, 1)});
    }
    if (need & kMatRow) {
        const uint32_t off = matrix_offset(m, true, false);
        for (uint32_t h = 0; h < 2; ++h) {
            f.row[h] = along_rows ? matrix_fetch(m, off, 0, 4 * h, 4)
                                  : join(v4, {matrix_fetch(m, off, 0, 4 * h, 1), matrix_fetch(m, off, 0, 4 * h + 1, 1),
                                              matrix_fetch(m, off, 0, 4 * h + 2, 1), matrix_fetch(m, off, 0, 4 * h + 3, 1)});
        }
    }
    if (need & kMatCols) {
        const uint32_t off = matrix_offset(m, false, true);
        if (along_cols && !along_rows) {
            for (uint32_t h = 0; h < 2; ++h) {
                const uint32_t a = matrix_fetch(m, off, 4 * h, 0, 4), b = matrix_fetch(m, off, 4 * h, 1, 4);
                for (uint32_t k = 0; k < 4; ++k) {
                    f.cols[4 * h + k] = spv.alloc_id();
                    spv.emit_op(79 /* OpVectorShuffle */, {v2, f.cols[4 * h + k], a, b, k, 4 + k});
                }
            }
        } else {
            for (uint32_t k = 0; k < 8; ++k) {
                f.cols[k] = along_rows ? matrix_fetch(m, off, k, 0, 2)
                                       : join(v2, {matrix_fetch(m, off, k, 0, 1), matrix_fetch(m, off, k, 1, 1)});
            }
        }
    }
    set_matrix(inst, scalar, f);
}

void AirLowering::matrix_store(const AirInst& inst, uint32_t scalar) {
    MatMemory m;
    if (!matrix_memory(inst, 1, scalar, true, m)) {
        fail_reason = "SIMD-group matrix store: unsupported pointer or operands";
        return;
    }
    const uint32_t own = matrix_own(inst.args[0]);
    const uint32_t off = matrix_offset(m, true, true);
    if (m.words && m.cx && m.csx == 1 && m.cy && !m.clamp_each && m.even.count(off) && m.even.count(m.path.idxs.back())) {
        // The lane's two elements fill a word.
        const uint32_t u = spv.alloc_id(), i = spv.alloc_id();
        spv.emit_op(124 /* OpBitcast */, {t_u32, u, own});
        spv.emit_op(194 /* OpShiftRightLogical */, {t_u32, i, matrix_local_index(m, off, 0), spv.const_u32(1)});
        std::vector<uint32_t> idxs = m.path.idxs;
        idxs.back() = i;
        if (!guarded_wg_store_path(m.pvi, m.path.root, idxs, m.path.idx_types, {}, t_u32, u)) {
            spv.emit_op(62 /* OpStore */, {matrix_local_ptr(m, off, 0), u});
        }
        return;
    }
    for (uint32_t k = 0; k < 2; ++k) {
        const uint32_t e = spv.alloc_id();
        spv.emit_op(81 /* OpCompositeExtract */, {scalar, e, own, k});
        uint32_t at = off;
        if (k == 1 && !(m.cx && m.cy)) {
            at = spv.alloc_id();
            spv.emit_op(128 /* OpIAdd */, {t_u32, at, off, m.sx});
        }
        const uint32_t c = m.cx && m.cy ? k * m.csx : 0;
        if (m.words) {
            // Another lane may write the word's other half at the same time: clear this one, then set it.
            uint32_t bit = 0;
            const uint32_t p = matrix_local_ptr(m, at, c, &bit);
            const auto op = [&](uint16_t code, std::initializer_list<uint32_t> as) {
                Words w{t_u32, spv.alloc_id()};
                w.insert(w.end(), as.begin(), as.end());
                spv.emit_op(code, w);
                return w[1];
            };
            const uint32_t v = spv.alloc_id();
            spv.emit_op(80 /* OpCompositeConstruct */, {spv.type_vector(scalar, 2), v, e, spv.const_null(scalar)});
            const uint32_t set = op(196 /* OpShiftLeftLogical */, {op(124 /* OpBitcast */, {v}), bit});
            const uint32_t keep = op(200 /* OpNot */, {op(196 /* OpShiftLeftLogical */, {spv.const_u32(0xFFFFu), bit})});
            const uint32_t scope = spv.const_u32(2 /* Workgroup */), relaxed = spv.const_u32(0);
            op(240 /* OpAtomicAnd */, {p, scope, relaxed, wg_atomic_operand(240, t_u32, keep)});
            op(241 /* OpAtomicOr */, {p, scope, relaxed, wg_atomic_operand(241, t_u32, set)});
            continue;
        }
        if (m.local) {
            std::vector<uint32_t> idxs = m.path.idxs;
            idxs.back() = matrix_local_index(m, at, c);
            if (guarded_wg_store_path(m.pvi, m.path.root, idxs, m.path.idx_types, {}, scalar, e)) continue;
            const uint32_t p = spv.alloc_id();
            Words w{spv.type_pointer(local_ptrs[m.pvi].storage, scalar), p, m.path.root};
            w.insert(w.end(), idxs.begin(), idxs.end());
            spv.emit_op(65 /* OpAccessChain */, w);
            spv.emit_op(62 /* OpStore */, {p, e});
            continue;
        }
        uint32_t i = at;
        if (c != 0) {
            i = spv.alloc_id();
            spv.emit_op(128 /* OpIAdd */, {t_u32, i, at, spv.const_u32(c)});
        }
        const uint32_t b = spv.alloc_id(), w = spv.alloc_id(), a = spv.alloc_id(), p = spv.alloc_id();
        spv.emit_op(132 /* OpIMul */, {t_u32, b, i, spv.const_u32(m.bytes)});
        spv.emit_op(113 /* OpUConvert */, {t_u64, w, b});
        spv.emit_op(128 /* OpIAdd */, {t_u64, a, m.base, w});
        const uint32_t sa = store_addr(a);
        spv.emit_op(120 /* OpConvertUToPtr */, {spv.type_pointer(kSpvStoragePhysicalStorageBuffer, scalar), p, sa});
        spv.emit_op(62 /* OpStore */, {p, e, 0x2 /* Aligned */, m.bytes});
    }
}

// A * B, + C with a third operand. Products of halves are summed as halves: programs cut the result to half between
// two products anyway (thread_elements), and Adreno multiplies halves twice as fast.
void AirLowering::matrix_multiply(const AirInst& inst, uint32_t res_scalar) {
    const uint32_t a = inst.args[0], b = inst.args[1];
    const uint32_t s = map_type(matrix_scalar_air(a));
    if (map_type(matrix_scalar_air(b)) != s) {
        fail_reason = "SIMD-group matrix product of two element types";
        return;
    }
    const std::vector<uint32_t> row = matrix_row(a);
    const std::vector<uint32_t> cols = matrix_cols(b);
    const uint32_t v2 = spv.type_vector(s, 2), rv2 = spv.type_vector(res_scalar, 2);
    uint32_t acc = 0, acc_after = 0;  // C before the products, or after them when it is wider than they are
    if (inst.args.size() >= 3 && !is_const_zero(inst.args[2])) {
        (map_type(matrix_scalar_air(inst.args[2])) == s ? acc : acc_after) = matrix_own(inst.args[2]);
    }
    for (uint32_t k = 0; k < 8; ++k) {
        const uint32_t p = spv.alloc_id();
        spv.emit_op(142 /* OpVectorTimesScalar */, {v2, p, cols[k], row[k]});
        if (acc == 0) {
            acc = p;
            continue;
        }
        const uint32_t sum = spv.alloc_id();
        spv.emit_op(129 /* OpFAdd */, {v2, sum, acc, p});
        acc = sum;
    }
    if (res_scalar != s) {
        const uint32_t w = spv.alloc_id();
        spv.emit_op(115 /* OpFConvert */, {rv2, w, acc});
        acc = w;
    }
    if (acc_after != 0) {
        if (map_type(matrix_scalar_air(inst.args[2])) != res_scalar) {
            const uint32_t w = spv.alloc_id();
            spv.emit_op(115 /* OpFConvert */, {rv2, w, acc_after});
            acc_after = w;
        }
        const uint32_t sum = spv.alloc_id();
        spv.emit_op(129 /* OpFAdd */, {rv2, sum, acc_after, acc});
        acc = sum;
    }
    MatForms f;
    f.own = acc;
    set_matrix(inst, res_scalar, f);
}

// air.simdgroup_matrix_8x8_{load, store, multiply, multiply_accumulate, init_filled}.*
bool AirLowering::call_simdgroup_matrix(const AirInst& inst, const std::string& cname) {
    const std::string c = matrix_call(inst);
    if (c.empty()) return false;
    auto unsupported = [&]() {
        fail_reason = "Unsupported call " + cname + " (argc=" + std::to_string(inst.args.size()) + ")";
        return true;
    };
    if (fn.stage != ShaderStage::Compute || mat_lane_row == 0) return unsupported();
    if (starts(c, "store.")) {
        if (inst.args.size() != 5 || !is_matrix_type(mod.values[inst.args[0]].type_id)) return unsupported();
        matrix_store(inst, map_type(matrix_scalar_air(inst.args[0])));
        return true;
    }
    if (inst.val_idx == ~0u || !is_matrix_type(inst.explicit_type)) return unsupported();
    const uint32_t scalar = map_type(mod.types[inst.explicit_type].elems[0]);
    if (starts(c, "load.")) {
        const uint32_t dt = inst.args.size() == 4 ? mod.values[inst.args[1]].type_id : ~0u;
        if (dt >= mod.types.size() || mod.types[dt].kind != AirType::Vector) return unsupported();
        matrix_load(inst, scalar);
        return true;
    }
    if (starts(c, "init_filled.")) {
        if (inst.args.size() != 1) return unsupported();
        const uint32_t x = get_val(inst.args[0]);
        MatForms f;
        f.own = spv.alloc_id();
        const uint32_t v4 = spv.type_vector(scalar, 4), r = spv.alloc_id();
        spv.emit_op(80 /* OpCompositeConstruct */, {spv.type_vector(scalar, 2), f.own, x, x});
        spv.emit_op(80 /* OpCompositeConstruct */, {v4, r, x, x, x, x});
        f.row[0] = f.row[1] = r;
        std::fill(std::begin(f.cols), std::end(f.cols), f.own);
        set_matrix(inst, scalar, f);
        return true;
    }
    if (starts(c, "multiply.") || starts(c, "multiply_accumulate.")) {
        const size_t want = starts(c, "multiply.") ? 2 : 3;
        if (inst.args.size() != want) return unsupported();
        for (uint32_t a : inst.args) {
            if (!is_matrix_type(mod.values[a].type_id)) return unsupported();
        }
        matrix_multiply(inst, scalar);
        return true;
    }
    return unsupported();
}

// thread_elements()[i] read: element i (0 or 1) of the lane's own two.
void AirLowering::matrix_extract(const AirInst& inst) {
    const uint32_t scalar = map_type(inst.explicit_type);
    const uint32_t own = matrix_own(inst.args[0]);
    const AirValue& iv = mod.values[inst.args[1]];
    const uint32_t r = spv.alloc_id();
    if (iv.kind == AirValue::Const && iv.ce_rec_code == 0) {
        if (iv.u_val > 1) {
            fail_reason = "SIMD-group matrix element " + std::to_string(iv.u_val) + " of a thread that has two";
            return;
        }
        spv.emit_op(81 /* OpCompositeExtract */, {scalar, r, own, static_cast<uint32_t>(iv.u_val)});
    } else {
        const uint32_t i = index_u32(get_val(inst.args[1]), iv.spv_type ? iv.spv_type : map_type(iv.type_id));
        spv.emit_op(77 /* OpVectorExtractDynamic */, {scalar, r, own, sg_and(i, 1)});
    }
    mod.values[inst.val_idx].spv_id = r;
    mod.values[inst.val_idx].spv_type = scalar;
}

void AirLowering::matrix_insert(const AirInst& inst) {
    const uint32_t scalar = map_type(mod.types[inst.explicit_type].elems[0]);
    const uint32_t v2 = spv.type_vector(scalar, 2);
    const AirValue& base = mod.values[inst.args[0]];
    const uint32_t own = base.kind == AirValue::Const && base.is_undef ? spv.const_undef(v2) : matrix_own(inst.args[0]);
    const uint32_t e = get_val(inst.args[1]);
    const AirValue& iv = mod.values[inst.args[2]];
    MatForms f;
    f.own = spv.alloc_id();
    if (iv.kind == AirValue::Const && iv.ce_rec_code == 0) {
        if (iv.u_val > 1) {
            fail_reason = "SIMD-group matrix element " + std::to_string(iv.u_val) + " of a thread that has two";
            return;
        }
        spv.emit_op(82 /* OpCompositeInsert */, {v2, f.own, e, own, static_cast<uint32_t>(iv.u_val)});
    } else {
        const uint32_t i = index_u32(get_val(inst.args[2]), iv.spv_type ? iv.spv_type : map_type(iv.type_id));
        spv.emit_op(78 /* OpVectorInsertDynamic */, {v2, f.own, own, e, sg_and(i, 1)});
    }
    set_matrix(inst, scalar, f);
}

}  // namespace machlator::gfx::metal::air
