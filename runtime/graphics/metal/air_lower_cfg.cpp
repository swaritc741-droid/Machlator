// Control flow.
//
// Block-order structure (selection / loop merges), the structurizer plan (air_cfg_struct.hpp) and its
// execution, spilled values, the emission sequence, BR / PHI / SWITCH / UNREACHABLE.
// Part of the AIR -> SPIR-V lowering (class air::AirLowering, air_lower.hpp), split out of the former
// lower_air_bitcode_to_spirv function in 0.1.231 (docs/runtime-audit.md, phase 5, S16).

#include "air_lower.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>

#include "../../core/logger.hpp"

namespace machlator::gfx::metal::air {

uint32_t AirLowering::new_entry_var(uint32_t ty) {
    uint32_t id = spv.alloc_id();
    uint32_t pty = spv.type_pointer(kSpvStorageFunction, ty);
    entry_var_words.push_back((4u << 16) | 59u /* OpVariable */);
    entry_var_words.push_back(pty);
    entry_var_words.push_back(id);
    entry_var_words.push_back(kSpvStorageFunction);
    return id;
}

uint32_t AirLowering::struct_brk_var() {
    if (struct_brk == 0) {
        struct_brk = spv.alloc_id();
        entry_var_words.push_back((5u << 16) | 59u /* OpVariable */);
        entry_var_words.push_back(spv.type_pointer(kSpvStorageFunction, t_u32));
        entry_var_words.push_back(struct_brk);
        entry_var_words.push_back(kSpvStorageFunction);
        entry_var_words.push_back(spv.const_u32(0));
    }
    return struct_brk;
}

void AirLowering::struct_br_to(uint32_t target, bool to_loop, bool flag_set) {
    if (!to_loop && sctx.size() >= 2 &&
        (sctx.back().kind == cfg::Op::IfBegin || sctx.back().kind == cfg::Op::SwitchBegin) && sctx.back().sel) {
        const SCtx& S = sctx[sctx.size() - 2];
        if (S.node == target) {
            // The plan only marks blocks whose every branch to y is at this level; a re-dispatched break
            // (flag_set) sits in a selection of its own and could not leave it to y.
            if (flag_set && fail_reason.empty()) fail_reason = "Structured CFG: selection merge reached from a dispatch";
            spv.emit_op(249 /* OpBranch */, {S.merge});
            block_terminated = true;
            return;
        }
    }
    SCtx* L = nullptr;
    for (auto it = sctx.rbegin(); it != sctx.rend(); ++it) {
        if (it->sel) continue;
        if (it->kind == cfg::Op::BlockBegin || it->kind == cfg::Op::LoopBegin) {
            L = &*it;
            break;
        }
    }
    if (L == nullptr) {
        if (fail_reason.empty()) fail_reason = "Structured CFG: branch outside every construct";
        spv.emit_op(255 /* OpUnreachable */, {});
        block_terminated = true;
        return;
    }
    const bool direct = to_loop ? (L->kind == cfg::Op::LoopBegin && L->node == target)
                                : (L->kind == cfg::Op::BlockBegin && L->node == target);
    const bool fall_break = !to_loop && L->kind == cfg::Op::LoopBegin && L->fall == target;
    if (direct || fall_break) {
        if (flag_set) spv.emit_op(62 /* OpStore */, {struct_brk_var(), spv.const_u32(0)});
        spv.emit_op(249 /* OpBranch */, {(direct && to_loop) ? L->cont : L->merge});
    } else {
        const uint32_t id = to_loop ? mod.num_bbs + 1 + target : target + 1;
        if (!flag_set) spv.emit_op(62 /* OpStore */, {struct_brk_var(), spv.const_u32(id)});
        if (std::find(L->pending.begin(), L->pending.end(), id) == L->pending.end()) L->pending.push_back(id);
        spv.emit_op(249 /* OpBranch */, {L->merge});
    }
    block_terminated = true;
}

void AirLowering::struct_close_loop() {
    SCtx c = std::move(sctx.back());
    if (!block_terminated) spv.emit_op(249 /* OpBranch */, {c.merge});
    spv.add_label_id(c.cont);
    spv.emit_op(249 /* OpBranch */, {c.hdr});
    sctx.pop_back();
    spv.add_label_id(c.merge);
    block_terminated = false;
    for (uint32_t id : c.pending) {
        uint32_t cur = spv.alloc_id();
        spv.emit_op(61 /* OpLoad */, {t_u32, cur, struct_brk_var()});
        uint32_t eq = spv.alloc_id();
        spv.emit_op(170 /* OpIEqual */, {t_bool, eq, cur, spv.const_u32(id)});
        uint32_t hit = spv.alloc_id(), next = spv.alloc_id();
        spv.emit_op(247 /* OpSelectionMerge */, {next, 0});
        spv.emit_op(250 /* OpBranchConditional */, {eq, hit, next});
        spv.add_label_id(hit);
        block_terminated = false;
        if (id > mod.num_bbs) struct_br_to(id - mod.num_bbs - 1, true, true);
        else struct_br_to(id - 1, false, true);
        spv.add_label_id(next);
        block_terminated = false;
    }
}

void AirLowering::struct_exec(const cfg::PlanItem& it) {
    using cfg::Op;
    // These read values of block it.a (phi incomings, branch condition / selector) at a point its code
    // dominates; a block of only a terminator emits no instruction that would have set spill_cur_bb.
    if (it.op == Op::StorePhis || it.op == Op::IfBegin || it.op == Op::SwitchBegin) spill_cur_bb = it.a;
    switch (it.op) {
        case Op::Code:
            break;  // expanded into instructions when the emission sequence is built
        case Op::BlockBegin:
            if (it.sel) {
                SCtx c;
                c.kind = Op::BlockBegin;
                c.node = it.a;
                c.fall = it.a;
                c.sel = true;
                c.merge = spv.alloc_id();
                if (block_terminated) {  // the code below needs a block (unreachable here)
                    spv.add_label_id(spv.alloc_id());
                    block_terminated = false;
                }
                sctx.push_back(std::move(c));
                break;
            }
            [[fallthrough]];
        case Op::LoopBegin: {
            SCtx c;
            c.kind = it.op;
            c.node = it.a;
            c.fall = it.op == Op::LoopBegin ? it.fall : it.a;
            c.hdr = spv.alloc_id();
            c.merge = spv.alloc_id();
            c.cont = spv.alloc_id();
            uint32_t body = spv.alloc_id();
            if (!block_terminated) spv.emit_op(249 /* OpBranch */, {c.hdr});
            spv.add_label_id(c.hdr);
            const bool unroll = it.op == Op::LoopBegin && it.a < mat_unroll_bb.size() && mat_unroll_bb[it.a] != 0;
            spv.emit_op(246 /* OpLoopMerge */, {c.merge, c.cont, unroll ? 1u /* Unroll */ : 0u});
            spv.emit_op(249 /* OpBranch */, {body});
            spv.add_label_id(body);
            block_terminated = false;
            sctx.push_back(std::move(c));
            break;
        }
        case Op::BlockEnd:
        case Op::LoopEnd:
            if (sctx.empty() || (sctx.back().kind != Op::BlockBegin && sctx.back().kind != Op::LoopBegin)) {
                fail_reason = "Structured CFG: unbalanced construct";
                break;
            }
            if (sctx.back().sel) {
                if (!block_terminated) spv.emit_op(249 /* OpBranch */, {sctx.back().merge});
                spv.add_label_id(sctx.back().merge);
                block_terminated = false;
                sctx.pop_back();
                break;
            }
            struct_close_loop();
            break;
        case Op::StorePhis: {
            if (it.b >= struct_phis_of_bb.size()) break;
            std::vector<std::pair<uint32_t, uint32_t>> stores;  // var, value
            for (uint32_t pi : struct_phis_of_bb[it.b]) {
                const AirInst& phi = mod.insts[pi];
                if (same_ptr_phis.count(phi.val_idx)) continue;  // lowered as its one pointer in its own block
                if (auto lit = struct_local_phis.find(phi.val_idx); lit != struct_local_phis.end()) {
                    // Phi of local pointers: store this edge's candidate index and access-chain indices.
                    StructLocalPhi& sp = lit->second;
                    size_t ii = 0;
                    while (ii < phi.phi_incoming.size() && phi.phi_incoming[ii].second != it.a) ++ii;
                    // A relocated plan reloads spilled values per block, so the access-chain indices of an incoming
                    // pointer are only known valid here when that pointer is a constant expression or is computed
                    // in this edge's own block (Global cs Main_000045d4, CACAO: a pointer into a constant table
                    // selected in a loop; cache v59).
                    bool edge_local = false;
                    if (ii < phi.phi_incoming.size() && phi.phi_incoming[ii].first >= 0) {
                        const uint32_t iv = static_cast<uint32_t>(phi.phi_incoming[ii].first);
                        static_local_root(iv, 0);  // fills lp_inst_of_val
                        const int32_t di = iv < lp_inst_of_val.size() ? lp_inst_of_val[iv] : -1;
                        edge_local = di < 0 || mod.insts[static_cast<size_t>(di)].bb_idx == it.a;
                    }
                    // A relocated plan only invalidates SSA values, never constants: when every access-chain
                    // index of the incoming pointer is a constant (Cronos UE5: lookup-table rows picked by
                    // if-else-if chains — constant row indices in a dominating block), the edge store is valid
                    // in the emitted order no matter where the relocation moved the block.
                    if (struct_spill && !edge_local && ii < phi.phi_incoming.size() && phi.phi_incoming[ii].first >= 0) {
                        const uint32_t pv = static_cast<uint32_t>(phi.phi_incoming[ii].first);
                        if (auto pp = local_paths.find(pv); pp != local_paths.end()) {
                            // Proven by the declaration: a value no type was recorded for (a placeholder patched
                            // later) is not a constant.
                            edge_local = std::all_of(pp->second.idxs.begin(), pp->second.idxs.end(), [&](uint32_t id) {
                                uint32_t cop = 0;
                                std::vector<uint32_t> cv;
                                return spv.find_decl(id, cop, cv) && cop == 43 /* OpConstant */;
                            });
                        }
                    }
                    if (sp.roots.empty() || (struct_spill && !edge_local) || ii == phi.phi_incoming.size()) {
                        fail_reason = sp.roots.empty() ? "Phi of local pointers: unsupported incoming (structured CFG)"
                                      : struct_spill   ? "Phi of local pointers: relocated (spilled) structured CFG"
                                                       : "Phi of local pointers: no incoming for this edge";
                        break;
                    }
                    const uint32_t v = static_cast<uint32_t>(phi.phi_incoming[ii].first);
                    const bool dyn_roots = ii < sp.cand_of.size() && sp.cand_of[ii] == UINT32_MAX;
                    auto pit = local_paths.find(v);
                    const MultiLocalPtr* dm = nullptr;
                    if (dyn_roots) {
                        auto mit = multi_ptrs.find(v);
                        if (mit == multi_ptrs.end() || !mit->second.cands.empty() || mit->second.roots.empty()) {
                            fail_reason = "Phi of local pointers: unsupported incoming (structured CFG)";
                            break;
                        }
                        dm = &mit->second;
                    } else if (pit == local_paths.end() || !local_ptrs.count(v)) {
                        fail_reason = "Phi of local pointers: incoming not lowered before its edge";
                        break;
                    }
                    if (sp.per_cand) {
                        if (dyn_roots) {
                            fail_reason = "Phi of local pointers: unsupported incoming (structured CFG)";
                            break;
                        }
                        const auto& cs = sp.cand_specs[ii];
                        if (pit->second.idxs.size() != cs.idx_vars.size()) {
                            fail_reason = "Phi of local pointers: incoming path shape mismatch";
                            break;
                        }
                        if (sp.sel_var) stores.emplace_back(sp.sel_var, spv.const_u32(static_cast<uint32_t>(ii)));
                        for (size_t j = 0; j < cs.idx_vars.size(); ++j) {
                            if (cs.idx_vars[j] == 0) {
                                if (pit->second.idxs[j] != cs.const_idx[j]) {
                                    fail_reason = "Phi of local pointers: operands select different struct members";
                                    break;
                                }
                                continue;
                            }
                            uint32_t iv = pit->second.idxs[j];
                            if (pit->second.idx_types[j] != cs.idx_types[j]) {
                                const uint32_t b_src = spv.numeric_type_bits(pit->second.idx_types[j]);
                                const uint32_t b_dst = spv.numeric_type_bits(cs.idx_types[j]);
                                if (b_src == b_dst && b_src != 0) {
                                    const uint32_t bc = spv.alloc_id();
                                    spv.emit_op(124 /* OpBitcast */, {cs.idx_types[j], bc, iv});
                                    iv = bc;
                                } else {
                                    fail_reason = "Phi of local pointers: incoming index type mismatch";
                                    break;
                                }
                            }
                            stores.emplace_back(cs.idx_vars[j], iv);
                        }
                        if (!fail_reason.empty()) break;
                        continue;
                    }
                    uint32_t in_storage = 0;
                    uint32_t in_elem_spv_type = 0;
                    uint32_t in_elem_air_type = UINT32_MAX;
                    uint32_t in_root_type = 0;
                    const std::vector<uint32_t>* in_idxs = nullptr;
                    const std::vector<uint32_t>* in_idx_types = nullptr;
                    if (dyn_roots) {
                        in_storage = dm->storage;
                        in_elem_spv_type = dm->elem_spv_type;
                        in_elem_air_type = dm->elem_air_type;
                        in_root_type = dm->root_type;
                        in_idxs = &dm->idxs;
                        in_idx_types = &dm->idx_types;
                    } else {
                        const LocalPtrRef& lp = local_ptrs[v];
                        in_storage = lp.storage;
                        in_elem_spv_type = lp.elem_spv_type;
                        in_elem_air_type = lp.elem_air_type;
                        in_root_type = pit->second.root_type;
                        in_idxs = &pit->second.idxs;
                        in_idx_types = &pit->second.idx_types;
                    }
                    if (!sp.shaped) {
                        sp.shaped = true;
                        sp.shape.storage = in_storage;
                        sp.shape.elem_spv_type = in_elem_spv_type;
                        sp.shape.elem_air_type = in_elem_air_type;
                        sp.shape.root_type = in_root_type;
                        sp.shape.idx_types = *in_idx_types;
                        if (sp.roots.size() > 1) sp.sel_var = new_entry_var(t_u32);
                        // Walk the root type along the indices: a struct member index stays this edge's constant
                        // (OpAccessChain into a struct takes only constants; SPIRV-Cross's spvUnsafeArray wraps
                        // every array in a struct), checked equal on the other edges below.
                        uint32_t cur_t = sp.shape.root_type;
                        for (size_t j = 0; j < sp.shape.idx_types.size(); ++j) {
                            const uint32_t t = sp.shape.idx_types[j];
                            if (t == 0) {
                                fail_reason = "Phi of local pointers: index of unknown type";
                                break;
                            }
                            uint32_t op = 0;
                            std::vector<uint32_t> ops;
                            const bool known = cur_t != 0 && spv.find_decl(cur_t, op, ops);
                            if (known && op == 30 /* OpTypeStruct */) {
                                uint32_t cop = 0;
                                std::vector<uint32_t> cv;
                                const uint32_t ci = (*in_idxs)[j];
                                if (!spv.find_decl(ci, cop, cv) || cop != 43 /* OpConstant */ || cv.empty() ||
                                    cv[0] >= ops.size()) {
                                    fail_reason = "Phi of local pointers: struct member index is not a constant";
                                    break;
                                }
                                sp.const_idx.push_back(ci);
                                sp.idx_vars.push_back(0);
                                cur_t = ops[cv[0]];
                                continue;
                            }
                            sp.const_idx.push_back(0);
                            sp.idx_vars.push_back(new_entry_var(t));
                            cur_t = !known ? 0
                                    : (op == 28 || op == 29 || op == 23 || op == 24) && !ops.empty() ? ops[0]
                                                                                                      : 0;
                        }
                        if (!fail_reason.empty()) break;
                    } else if (in_storage != sp.shape.storage || in_elem_spv_type != sp.shape.elem_spv_type ||
                               in_root_type != sp.shape.root_type || *in_idx_types != sp.shape.idx_types) {
                        fail_reason = "Phi of local pointers: operands point into differently typed locals";
                        break;
                    }
                    if (sp.sel_var) {
                        uint32_t sv = spv.const_u32(dyn_roots ? 0 : sp.cand_of[ii]);
                        if (dyn_roots) {
                            auto outer_of = [&](uint32_t root) {
                                auto ri = std::find(sp.roots.begin(), sp.roots.end(), root);
                                return ri == sp.roots.end() ? UINT32_MAX
                                                            : static_cast<uint32_t>(ri - sp.roots.begin());
                            };
                            const uint32_t first = outer_of(dm->roots[0]);
                            if (first == UINT32_MAX) {
                                fail_reason = "Phi of local pointers: unsupported incoming (structured CFG)";
                                break;
                            }
                            sv = spv.const_u32(first);
                            for (size_t c = 1; c < dm->roots.size(); ++c) {
                                const uint32_t outer = outer_of(dm->roots[c]);
                                if (outer == UINT32_MAX || dm->sel == 0) {
                                    fail_reason = "Phi of local pointers: unsupported incoming (structured CFG)";
                                    break;
                                }
                                const uint32_t eq = spv.alloc_id();
                                spv.emit_op(170 /* OpIEqual */, {t_bool, eq, dm->sel, spv.const_u32(static_cast<uint32_t>(c))});
                                const uint32_t ns = spv.alloc_id();
                                spv.emit_op(169 /* OpSelect */, {t_u32, ns, eq, spv.const_u32(outer), sv});
                                sv = ns;
                            }
                            if (!fail_reason.empty()) break;
                        }
                        stores.emplace_back(sp.sel_var, sv);
                    }
                    for (size_t j = 0; j < sp.idx_vars.size(); ++j) {
                        if (sp.idx_vars[j] == 0) {
                            if ((*in_idxs)[j] != sp.const_idx[j]) {
                                fail_reason = "Phi of local pointers: operands select different struct members";
                                break;
                            }
                            continue;
                        }
                        stores.emplace_back(sp.idx_vars[j], (*in_idxs)[j]);
                    }
                    if (!fail_reason.empty()) break;
                    continue;
                }
                if (phi.val_idx == ~0u || phi.val_idx >= struct_phi_var.size() || struct_phi_var[phi.val_idx] == 0) continue;
                const uint32_t ty = struct_phi_type[phi.val_idx];
                uint32_t val = 0;
                for (const auto& inc : phi.phi_incoming) {
                    if (inc.second != it.a) continue;
                    if (inc.first >= 0 && static_cast<size_t>(inc.first) < mod.values.size()) {
                        val = get_val(static_cast<uint32_t>(inc.first));
                    }
                    break;
                }
                if (val == 0) val = spv.const_undef(ty);
                if (auto two = two_step_latch.find(phi.val_idx); two != two_step_latch.end() && two->second == it.a) {
                    const uint32_t now = get_val(phi.val_idx);  // 0 here: the same 1, as a step the driver can count
                    val = spv.alloc_id();
                    spv.emit_op(128 /* OpIAdd */, {ty, val, now, spv.const_u32(1)});
                }
                stores.emplace_back(struct_phi_var[phi.val_idx], val);
            }
            for (const auto& [var, val] : stores) spv.emit_op(62 /* OpStore */, {var, val});
            break;
        }
        case Op::Br:
            struct_br_to(it.a, it.to_loop, false);
            break;
        case Op::IfBegin: {
            const int32_t ti = it.a < struct_term_inst.size() ? struct_term_inst[it.a] : -1;
            if (ti < 0 || mod.insts[ti].args.size() < 3) {
                fail_reason = "Structured CFG: conditional branch missing";
                break;
            }
            const uint32_t cond = get_val(mod.insts[ti].args[2]);
            SCtx c;
            c.kind = Op::IfBegin;
            c.node = it.a;
            if (!sctx.empty() && sctx.back().sel && sctx.back().kind == Op::BlockBegin) {
                c.sel = true;
                c.merge = sctx.back().merge;
            } else {
                c.merge = spv.alloc_id();
            }
            c.lbls = {spv.alloc_id(), spv.alloc_id()};
            spv.emit_op(247 /* OpSelectionMerge */, {c.merge, 0});
            spv.emit_op(250 /* OpBranchConditional */, {cond, c.lbls[0], c.lbls[1]});
            block_terminated = true;
            sctx.push_back(std::move(c));
            break;
        }
        case Op::SwitchBegin: {
            const int32_t ti = it.a < struct_term_inst.size() ? struct_term_inst[it.a] : -1;
            if (ti < 0 || mod.insts[ti].args.size() < 2 || it.targets.empty()) {
                fail_reason = "Structured CFG: switch missing";
                break;
            }
            const AirInst& sw = mod.insts[ti];
            uint32_t sel = get_val(sw.args[0]);
            const uint32_t sel_air_t = mod.values[sw.args[0]].type_id;
            const uint32_t sel_bits = (sel_air_t < mod.types.size()) ? mod.types[sel_air_t].bits : 32;
            if (sel_bits == 1 || air_is_bool(sel_air_t)) {
                // `switch i1`: a value of i1 is an OpTypeBool here, and OpSwitch takes an integer only. Mesa refuses the
                // whole module, and Turnip crashed on the missing shader (Path of Exile 2, 2026-12-22). Until cache v73
                // the bool went into OpSwitch as it was.
                const uint32_t as_int = spv.alloc_id();
                spv.emit_op(169 /* OpSelect */, {t_u32, as_int, sel, spv.const_u32(1), spv.const_u32(0)});
                sel = as_int;
            }
            SCtx c;
            c.kind = Op::SwitchBegin;
            c.node = it.a;
            if (!sctx.empty() && sctx.back().sel && sctx.back().kind == Op::BlockBegin) {
                c.sel = true;  // y is the switch's merge (cache v46, runtime-audit S14)
                c.merge = sctx.back().merge;
            } else {
                c.merge = spv.alloc_id();
            }
            for (size_t k = 0; k < it.targets.size(); ++k) c.lbls.push_back(spv.alloc_id());
            auto lbl_of = [&](uint64_t tgt) {
                for (size_t k = 0; k < it.targets.size(); ++k) {
                    if (it.targets[k] == tgt) return c.lbls[k];
                }
                return c.lbls[0];
            };
            Words ops{sel, c.lbls[0]};
            for (const auto& [cv, tgt] : sw.switch_cases) {
                if (sel_bits > 32) {
                    ops.push_back(static_cast<uint32_t>(cv));
                    ops.push_back(static_cast<uint32_t>(cv >> 32));
                } else {
                    const uint64_t mask = sel_bits >= 32 ? 0xFFFFFFFFull : ((1ull << sel_bits) - 1);
                    ops.push_back(static_cast<uint32_t>(cv & mask));
                }
                ops.push_back(lbl_of(tgt));
            }
            spv.emit_op(247 /* OpSelectionMerge */, {c.merge, 0});
            spv.emit_op(251 /* OpSwitch */, ops);
            block_terminated = true;
            sctx.push_back(std::move(c));
            break;
        }
        case Op::ArmBegin:
        case Op::CaseBegin: {
            const Op want = it.op == Op::ArmBegin ? Op::IfBegin : Op::SwitchBegin;
            if (sctx.empty() || sctx.back().kind != want || it.a >= sctx.back().lbls.size()) {
                fail_reason = "Structured CFG: arm outside its construct";
                break;
            }
            spv.add_label_id(sctx.back().lbls[it.a]);
            block_terminated = false;
            break;
        }
        case Op::ArmEnd:
        case Op::CaseEnd:
            if (block_terminated) break;
            if (it.fall == cfg::kNoBlock) {
                spv.emit_op(255 /* OpUnreachable */, {});
                block_terminated = true;
            } else {
                struct_br_to(it.fall, false, false);
            }
            break;
        case Op::IfEnd:
        case Op::SwitchEnd: {
            const Op want = it.op == Op::IfEnd ? Op::IfBegin : Op::SwitchBegin;
            if (sctx.empty() || sctx.back().kind != want) {
                fail_reason = "Structured CFG: unbalanced selection";
                break;
            }
            if (!block_terminated) spv.emit_op(255 /* OpUnreachable */, {});
            if (sctx.back().sel) {  // the merge label is the enclosing block's, placed by its BlockEnd
                block_terminated = true;
                sctx.pop_back();
                break;
            }
            spv.add_label_id(sctx.back().merge);
            spv.emit_op(255 /* OpUnreachable */, {});  // every arm leaves through a break / return
            block_terminated = true;
            sctx.pop_back();
            break;
        }
        case Op::Unreachable:
            if (!block_terminated) {
                spv.emit_op(255 /* OpUnreachable */, {});
                block_terminated = true;
            }
            break;
    }
}

void AirLowering::lower_unreachable(const AirInst& /*inst*/) {
    spv.emit_op(255 /* OpUnreachable */, {});
    block_terminated = true;
}

void AirLowering::lower_br(const AirInst& inst) {
    if (mod.num_bbs <= 1) return;
    auto bb_lbl = [&](uint32_t b) -> uint32_t {
        return (b < bb_labels.size()) ? bb_labels[b] : dummy_exit_lbl;
    };
    if (inst.args.size() == 1 && inst.args[0] < bb_labels.size()) {
        if (loop_hdr_merge_cont[cur_bb].first != UINT32_MAX) {
            uint32_t m_bb = loop_hdr_merge_cont[cur_bb].first;
            uint32_t c_bb = loop_hdr_merge_cont[cur_bb].second;
            spv.emit_op(246 /* OpLoopMerge */, {bb_lbl(m_bb), bb_lbl(c_bb), 0});
        }
        spv.emit_op(249 /* OpBranch */, {bb_labels[inst.args[0]]});
        block_terminated = true;
    } else if (inst.args.size() >= 3 && inst.args[0] < bb_labels.size() && inst.args[1] < bb_labels.size()) {
        if (loop_hdr_merge_cont[cur_bb].first != UINT32_MAX) {
            uint32_t m_bb = loop_hdr_merge_cont[cur_bb].first;
            uint32_t c_bb = loop_hdr_merge_cont[cur_bb].second;
            spv.emit_op(246 /* OpLoopMerge */, {bb_lbl(m_bb), bb_lbl(c_bb), 0});
        } else if (sel_merge_bb[cur_bb] != UINT32_MAX) {
            spv.emit_op(247 /* OpSelectionMerge */, {bb_lbl(sel_merge_bb[cur_bb]), 0});
        }
        uint32_t cond = get_val(inst.args[2]);
        spv.emit_op(250 /* OpBranchConditional */, {cond, bb_labels[inst.args[0]], bb_labels[inst.args[1]]});
        block_terminated = true;
    }
}

void AirLowering::lower_phi(const AirInst& inst) {
    if (auto sp = same_ptr_phis.find(inst.val_idx); sp != same_ptr_phis.end()) {
        // All incomings are one pointer (plan_local_phis): lower it here as that GEP, or alias that value.
        const uint32_t rep = sp->second;
        if (const AirInst* d = def_of(rep); d != nullptr && d->rec_code == 43 /* GEP */) {
            AirInst g = *d;
            g.val_idx = inst.val_idx;
            g.bb_idx = inst.bb_idx;
            lower_gep(g);
            return;
        }
        if (auto lp = local_ptrs.find(rep); lp != local_ptrs.end()) local_ptrs[inst.val_idx] = lp->second;
        if (auto pp = local_paths.find(rep); pp != local_paths.end()) local_paths[inst.val_idx] = pp->second;
        mod.values[inst.val_idx].spv_id = mod.values[rep].spv_id;
        mod.values[inst.val_idx].spv_type = mod.values[rep].spv_type;
        return;
    }
    bool local_phi = false;
    for (const auto& in : inst.phi_incoming) {
        if (in.first >= 0 && static_cast<size_t>(in.first) < mod.values.size() &&
            (local_ptrs.count(static_cast<uint32_t>(in.first)) ||
             multi_ptrs.count(static_cast<uint32_t>(in.first)))) {
            local_phi = true;
        }
    }
    if (struct_cfg) {
        if (auto lit = struct_local_phis.find(inst.val_idx); lit != struct_local_phis.end()) {
            const StructLocalPhi& sp = lit->second;
            // A relocated plan: the selector / indices loaded here are plain SSA ids, valid only where this block
            // dominates in the emitted order, so every use must be in the phi's own block (cache v59).
            bool uses_local = true;
            if (struct_spill) {
                for (const auto& u : mod.insts) {
                    if (u.bb_idx == inst.bb_idx) continue;
                    bool uses = std::find(u.args.begin(), u.args.end(), inst.val_idx) != u.args.end();
                    for (const auto& in : u.phi_incoming) uses = uses || (in.first == static_cast<int64_t>(inst.val_idx));
                    if (uses) {
                        uses_local = false;
                        break;
                    }
                }
            }
            if (sp.roots.empty() || !sp.shaped || (struct_spill && !uses_local)) {
                fail_reason = "Phi of local pointers: unsupported incoming (structured CFG)";
                return;
            }
            MultiLocalPtr m = sp.shape;
            if (sp.per_cand) {
                if (sp.sel_var) {
                    m.sel = spv.alloc_id();
                    spv.emit_op(61 /* OpLoad */, {t_u32, m.sel, sp.sel_var});
                }
                for (const auto& cs : sp.cand_specs) {
                    MultiLocalCand c;
                    c.root = cs.root;
                    c.storage = cs.storage;
                    c.elem_spv_type = cs.elem_spv_type;
                    c.elem_air_type = cs.elem_air_type;
                    c.last_count = cs.last_count;
                    c.last_struct = cs.last_struct;
                    c.last_field = cs.last_field;
                    c.idx_types = cs.idx_types;
                    for (size_t j = 0; j < cs.idx_vars.size(); ++j) {
                        if (cs.idx_vars[j] == 0) {
                            c.idxs.push_back(cs.const_idx[j]);
                            continue;
                        }
                        const uint32_t ld = spv.alloc_id();
                        spv.emit_op(61 /* OpLoad */, {cs.idx_types[j], ld, cs.idx_vars[j]});
                        c.idxs.push_back(ld);
                    }
                    m.cands.push_back(std::move(c));
                }
                mod.values[inst.val_idx].spv_id = m.sel ? m.sel : spv.const_u32(0);
                mod.values[inst.val_idx].spv_type = t_u32;
                multi_ptrs[inst.val_idx] = std::move(m);
                return;
            }
            m.roots = sp.roots;
            if (sp.sel_var) {
                m.sel = spv.alloc_id();
                spv.emit_op(61 /* OpLoad */, {t_u32, m.sel, sp.sel_var});
            }
            for (size_t j = 0; j < sp.idx_vars.size(); ++j) {
                if (sp.idx_vars[j] == 0) {
                    m.idxs.push_back(sp.const_idx[j]);
                    continue;
                }
                const uint32_t ld = spv.alloc_id();
                spv.emit_op(61 /* OpLoad */, {m.idx_types[j], ld, sp.idx_vars[j]});
                m.idxs.push_back(ld);
            }
            mod.values[inst.val_idx].spv_id = m.sel ? m.sel : spv.const_u32(0);
            mod.values[inst.val_idx].spv_type = t_u32;
            multi_ptrs[inst.val_idx] = std::move(m);
            return;
        }
    }
    if (local_phi) {
        // phi of local pointers -> phi of the root index and of each access-chain index.
        if (struct_cfg) {
            fail_reason = "Phi of local pointers in a restructured CFG";
            return;
        }
        std::vector<uint32_t> vals;
        for (const auto& in : inst.phi_incoming) {
            if (in.first < 0 || static_cast<size_t>(in.first) >= mod.values.size()) {
                fail_reason = "Phi of local pointers with an undefined incoming value";
                break;
            }
            vals.push_back(static_cast<uint32_t>(in.first));
        }
        if (!fail_reason.empty()) return;
        MultiLocalPtr m;
        std::vector<uint32_t> cand;
        const std::string why = multi_shape(vals, m, cand);
        if (!why.empty()) {
            fail_reason = "Phi of local pointers: " + why;
            return;
        }
        auto edge_lbl = [&](uint32_t pred_bb) {
            return pred_bb < bb_labels.size() ? bb_labels[pred_bb] : entry_lbl;
        };
        if (m.cand_count() > 1) {
            m.sel = spv.alloc_id();
            Words ops{t_u32, m.sel};
            for (size_t i = 0; i < vals.size(); ++i) {
                ops.push_back(spv.const_u32(cand[i]));
                ops.push_back(edge_lbl(inst.phi_incoming[i].second));
            }
            spv.emit_op(245 /* OpPhi */, ops);
        }
        if (m.cands.empty()) {
            for (size_t j = 0; j < m.idx_types.size(); ++j) {
                const uint32_t first = local_paths[vals[0]].idxs[j];
                bool same = true;
                for (uint32_t v : vals) same = same && local_paths[v].idxs[j] == first;
                if (same) {
                    m.idxs.push_back(first);
                    continue;
                }
                const uint32_t ph = spv.alloc_id();
                Words ops{m.idx_types[j], ph};
                for (size_t i = 0; i < vals.size(); ++i) {
                    ops.push_back(local_paths[vals[i]].idxs[j]);
                    ops.push_back(edge_lbl(inst.phi_incoming[i].second));
                }
                spv.emit_op(245 /* OpPhi */, ops);
                m.idxs.push_back(ph);
            }
        }
        mod.values[inst.val_idx].spv_id = m.sel ? m.sel : spv.const_u32(0);
        mod.values[inst.val_idx].spv_type = t_u32;
        multi_ptrs[inst.val_idx] = std::move(m);
        return;
    }
    if (struct_cfg) {
        const uint32_t ty = struct_phi_type[inst.val_idx];
        const uint32_t res = spv.alloc_id();
        if (auto two = two_step_first.find(inst.val_idx); two != two_step_first.end()) {
            const uint32_t now = spv.alloc_id(), next = spv.alloc_id();
            spv.emit_op(61 /* OpLoad */, {t_u32, now, struct_phi_var[two->second]});
            spv.emit_op(128 /* OpIAdd */, {t_u32, next, now, spv.const_u32(1)});
            spv.emit_op(176 /* OpULessThan */, {t_bool, res, next, spv.const_u32(2)});
        } else {
            spv.emit_op(61 /* OpLoad */, {ty, res, struct_phi_var[inst.val_idx]});
        }
        mod.values[inst.val_idx].spv_id = res;
        mod.values[inst.val_idx].spv_type = ty;
        return;
    }
    uint32_t rt = map_type(inst.explicit_type);
    uint32_t res = spv.alloc_id();
    size_t start = spv.emit_placeholder_op(245 /* OpPhi */, 2 + inst.phi_incoming.size() * 2);
    spv.patch_function_word(start, rt);
    spv.patch_function_word(start + 1, res);
    PendingPhi pp;
    pp.op_start = start + 2;
    pp.incoming = inst.phi_incoming;
    pending_phis.push_back(std::move(pp));
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
}

void AirLowering::lower_switch(const AirInst& /*inst*/, uint32_t rc) {
    // A block terminator: the structured plan lowers switches (struct_exec), so none gets here.
    fail_reason = "Unsupported complex opcode rec=" + std::to_string(rc);
}

// Block-order structure, or the structurizer plan when the block order cannot express the CFG; spills of a relocated plan.
bool AirLowering::plan_control_flow() {
    sel_merge_bb = std::vector<uint32_t>(std::max<uint32_t>(1, mod.num_bbs), UINT32_MAX);
    loop_hdr_merge_cont = std::vector<std::pair<uint32_t, uint32_t>>(std::max<uint32_t>(1, mod.num_bbs), {UINT32_MAX, UINT32_MAX});
    if (mod.num_bbs > 1) {
        bb_labels.resize(mod.num_bbs, 0);
        bb_labels[0] = bb0_lbl;
        for (uint32_t b = 1; b < mod.num_bbs; ++b) bb_labels[b] = spv.alloc_id();
        dummy_exit_lbl = spv.alloc_id();
    }
    for (const auto& ins : mod.insts) {
        if (ins.rec_code == 12 /* SWITCH */) has_switch = true;
    }
    // Structure in block order. Not looked for where the structurizer runs in any case: only the unstructured emission
    // reads what this finds.
    if (mod.num_bbs > 1 && !has_switch && !mod.has_fwd_ref) {
        std::vector<std::vector<uint32_t>> succs(mod.num_bbs);
        for (const auto& ins : mod.insts) {
            if (ins.bb_idx >= mod.num_bbs) continue;
            if (ins.rec_code == 11 /* BR */) {
                if (ins.args.size() == 1 && ins.args[0] < mod.num_bbs) {
                    succs[ins.bb_idx].push_back(ins.args[0]);
                } else if (ins.args.size() >= 3) {
                    if (ins.args[0] < mod.num_bbs) succs[ins.bb_idx].push_back(ins.args[0]);
                    if (ins.args[1] < mod.num_bbs) succs[ins.bb_idx].push_back(ins.args[1]);
                }
            } else if (ins.rec_code == 12 /* SWITCH */) {
                if (!ins.args.empty() && ins.args[1] < mod.num_bbs) succs[ins.bb_idx].push_back(ins.args[1]);
                for (const auto& c : ins.switch_cases) {
                    if (c.second < mod.num_bbs) succs[ins.bb_idx].push_back(c.second);
                }
            }
        }

        auto fwd_reach = [&](uint32_t start) {
            std::vector<uint8_t> vis(mod.num_bbs, 0);
            std::vector<uint32_t> q{start};
            if (start < mod.num_bbs) vis[start] = 1;
            for (size_t qi = 0; qi < q.size(); ++qi) {
                uint32_t u = q[qi];
                for (uint32_t v : succs[u]) {
                    if (v > u && v < mod.num_bbs && !vis[v]) {
                        vis[v] = 1;
                        q.push_back(v);
                    }
                }
            }
            return vis;
        };

        std::vector<uint8_t> merge_claimed(mod.num_bbs + 1, 0);

        // An edge to a block laid out earlier is a loop only if there is no way to its source around that block. Without
        // that check a function whose blocks lie in another order got a loop header that does not dominate its latch.
        for (uint32_t v = 0; v < mod.num_bbs && !shared_merge_conflict; ++v) {
            std::vector<uint8_t> seen;
            for (uint32_t u = v + 1; u < mod.num_bbs && !shared_merge_conflict; ++u) {
                if (std::find(succs[u].begin(), succs[u].end(), v) == succs[u].end()) continue;
                if (v == 0) break;  // the entry dominates every block
                if (seen.empty()) {
                    seen.assign(mod.num_bbs, 0);
                    std::vector<uint32_t> work{0};
                    seen[0] = 1;
                    while (!work.empty()) {
                        const uint32_t x = work.back();
                        work.pop_back();
                        for (uint32_t s : succs[x]) {
                            if (s == v || seen[s]) continue;
                            seen[s] = 1;
                            work.push_back(s);
                        }
                    }
                }
                if (seen[u]) shared_merge_conflict = true;
            }
        }

        // Loops via backedges u -> v (v <= u). A header with backedges from two blocks has no structured form here
        // (a SPIR-V loop has one back-edge block, the continue target): the structurizer takes that function. Until
        // 2026-12-09 the last latch silently became the continue target and the others were invalid backedges.
        for (uint32_t u = 0; u < mod.num_bbs; ++u) {
            for (uint32_t v : succs[u]) {
                if (v <= u) {
                    if (loop_hdr_merge_cont[v].second != UINT32_MAX && loop_hdr_merge_cont[v].second != u) {
                        shared_merge_conflict = true;
                    }
                    if (loop_hdr_merge_cont[v].second == UINT32_MAX || u > loop_hdr_merge_cont[v].second) {
                        loop_hdr_merge_cont[v].second = u;
                    }
                }
            }
        }
        for (uint32_t v = 0; v < mod.num_bbs; ++v) {
            uint32_t cont = loop_hdr_merge_cont[v].second;
            if (cont == UINT32_MAX) continue;
            uint32_t m = UINT32_MAX;
            for (uint32_t b = v; b <= cont && b < mod.num_bbs; ++b) {
                for (uint32_t s : succs[b]) {
                    if (s > cont && s < m) m = s;
                }
            }
            if (m == UINT32_MAX) {
                need_dummy_exit = true;
                m = mod.num_bbs;  // sentinel for dummy_exit_lbl
            }
            // A loop left to two places (the body's exit and the latch's exit go to different blocks) has no form in
            // block order: m is the first of them, and a branch to the other leaves the loop, or from the continue
            // block its continue construct, not via the merge (spirv-val: "exits the continue headed by ..., but not
            // via a structured exit"). The structurizer gives it one merge. Found in Ubisoft's Anvil compute shaders
            // (Assassin's Creed Shadows 2026-12-18, MPHPartialSWClearCull*_cs): Turnip crashed compiling the invalid
            // module (SIGSEGV in vkCreateComputePipelines).
            for (uint32_t b = v; b <= cont && b < mod.num_bbs && !shared_merge_conflict; ++b) {
                for (uint32_t s : succs[b]) {
                    if (s > cont && s != m) {
                        shared_merge_conflict = true;
                        break;
                    }
                }
            }
            if (merge_claimed[m]) shared_merge_conflict = true;
            merge_claimed[m] = 1;
            loop_hdr_merge_cont[v].first = m;
        }

        // Selection merges for forward conditional branches (never on loop latches / backedges)
        for (uint32_t b = 0; b < mod.num_bbs && !shared_merge_conflict; ++b) {
            if (succs[b].size() < 2 || loop_hdr_merge_cont[b].first != UINT32_MAX) continue;
            bool has_backedge = false;
            for (uint32_t s : succs[b]) {
                if (s <= b) { has_backedge = true; break; }
            }
            if (has_backedge) continue;
            std::vector<uint8_t> common = fwd_reach(succs[b][0]);
            for (size_t k = 1; k < succs[b].size(); ++k) {
                auto rk = fwd_reach(succs[b][k]);
                for (uint32_t i = 0; i < mod.num_bbs; ++i) common[i] = common[i] & rk[i];
            }
            uint32_t m = UINT32_MAX;
            for (uint32_t i = b + 1; i < mod.num_bbs; ++i) {
                if (common[i]) { m = i; break; }
            }
            if (m == UINT32_MAX) {
                need_dummy_exit = true;
                m = mod.num_bbs;
            }
            if (merge_claimed[m]) shared_merge_conflict = true;
            merge_claimed[m] = 1;
            sel_merge_bb[b] = m;
        }

        // Verify strict structured nesting: inner headers inside loop [v..cont] cannot merge at or past loop cont/merge.
        for (uint32_t v = 0; v < mod.num_bbs; ++v) {
            uint32_t m_loop = loop_hdr_merge_cont[v].first;
            uint32_t cont = loop_hdr_merge_cont[v].second;
            if (m_loop == UINT32_MAX) continue;
            if (m_loop <= cont) shared_merge_conflict = true;
            for (uint32_t b = v + 1; b <= cont && b < mod.num_bbs; ++b) {
                uint32_t m_in_loop = loop_hdr_merge_cont[b].first;
                if (m_in_loop != UINT32_MAX && m_in_loop >= cont) shared_merge_conflict = true;
                uint32_t m_in_sel = sel_merge_bb[b];
                if (m_in_sel != UINT32_MAX && (m_in_sel > m_loop || m_in_sel == cont)) shared_merge_conflict = true;
            }
        }
        // Selections nest too: a header inside selection [b..m) whose own merge lies past m leaves b's construct
        // other than through m (short-circuit `a && b`: the inner header branches to the outer merge). spirv-val:
        // "branches to the selection construct, but not to the selection header" (Chunk2, cache v58).
        for (uint32_t b = 0; b < mod.num_bbs && !shared_merge_conflict; ++b) {
            const uint32_t m = sel_merge_bb[b];
            if (m == UINT32_MAX || m >= mod.num_bbs) continue;
            const std::vector<uint8_t> in = fwd_reach(b);
            for (uint32_t h = b + 1; h < m; ++h) {
                if (!in[h]) continue;
                const uint32_t mh = sel_merge_bb[h] != UINT32_MAX ? sel_merge_bb[h] : loop_hdr_merge_cont[h].first;
                if (mh != UINT32_MAX && mh < mod.num_bbs && mh > m) {
                    shared_merge_conflict = true;
                    break;
                }
                // The arms of h meet nowhere (one of them returns), and the other goes on to m: it leaves h's construct, whose merge
                // is the block nobody reaches, for the outer one's merge, which only a loop's may be left for. spirv-val: "exits the
                // selection headed by ..., but not via a structured exit"; Mesa: "Unable to identify branch type", so Turnip
                // refused the pipeline (Elden Ring through nxnative, 2026-12-26: `if (a) { ...; if (b) return; } ...`).
                if (sel_merge_bb[h] == mod.num_bbs && fwd_reach(h)[m]) {
                    shared_merge_conflict = true;
                    break;
                }
            }
        }
    }
    // Forward references: some value is used in a block laid out before its (dominating) definition block, so
    // block-order emission would read it before it exists; the structured plan emits in dominator order.
    needs_structurizer = mod.num_bbs > 1 && (shared_merge_conflict || has_switch || mod.has_fwd_ref);
    if (needs_structurizer) {
        const uint32_t nb = mod.num_bbs;
        std::vector<cfg::BlockTerm> terms(nb);
        struct_block_insts.assign(nb, {});
        struct_term_inst.assign(nb, -1);
        struct_phis_of_bb.assign(nb, {});
        bool ok = true;
        std::string serr;
        for (size_t ii = 0; ii < mod.insts.size() && ok; ++ii) {
            const auto& ins = mod.insts[ii];
            if (ins.bb_idx >= nb) {
                ok = false;
                serr = "instruction outside the block range";
                break;
            }
            cfg::BlockTerm& t = terms[ins.bb_idx];
            const uint32_t idx = static_cast<uint32_t>(ii);
            if (ins.rec_code == 11 /* BR */ || ins.rec_code == 12 /* SWITCH */) {
                if (struct_term_inst[ins.bb_idx] >= 0 || t.kind == cfg::TermKind::Ret) {
                    ok = false;
                    serr = "block with two terminators";
                    break;
                }
                struct_term_inst[ins.bb_idx] = static_cast<int32_t>(ii);
                if (ins.rec_code == 11) {
                    if (ins.args.size() == 1) {
                        t.kind = cfg::TermKind::Br;
                        t.succ = {static_cast<uint32_t>(ins.args[0])};
                    } else if (ins.args.size() >= 3) {
                        t.kind = cfg::TermKind::CondBr;
                        t.succ = {static_cast<uint32_t>(ins.args[0]), static_cast<uint32_t>(ins.args[1])};
                    } else {
                        ok = false;
                        serr = "malformed br";
                    }
                } else {
                    if (ins.args.size() < 2) {
                        ok = false;
                        serr = "malformed switch";
                        break;
                    }
                    t.kind = cfg::TermKind::Switch;
                    t.succ = {static_cast<uint32_t>(ins.args[1])};
                    for (const auto& c : ins.switch_cases) t.succ.push_back(static_cast<uint32_t>(c.second));
                }
                continue;
            }
            if (ins.rec_code == 10 /* RET */) t.kind = cfg::TermKind::Ret;
            if (ins.rec_code == 16 /* PHI */) struct_phis_of_bb[ins.bb_idx].push_back(idx);
            struct_block_insts[ins.bb_idx].push_back(idx);
        }
        cfg::PlanStats sst;
        if (ok) ok = cfg::build_structured_plan(terms, struct_plan, sst, serr, &struct_place_parent);
        if (ok) {
            struct_cfg = true;
            struct_spill = sst.relocated > 0;
            const size_t nv = mod.values.size();
            struct_phi_var.assign(nv, 0);
            struct_phi_type.assign(nv, 0);
            for (const auto& ins : mod.insts) {
                if (ins.rec_code != 16 /* PHI */ || ins.val_idx == ~0u || ins.val_idx >= nv) continue;
                const uint32_t ty = map_type(ins.explicit_type);
                struct_phi_var[ins.val_idx] = new_entry_var(ty);
                struct_phi_type[ins.val_idx] = ty;
            }
            plan_matrix_loops();
            MLR_LOGD("AIR2SPV",
                     "CFG structured: %s blocks=%u reachable=%u merges=%u (selection %u) loops=%u loop_exits_moved=%u "
                     "switch=%d",
                     fn.name.c_str(), nb, sst.blocks, sst.merges, sst.sel_merges, sst.loops, sst.relocated,
                     has_switch ? 1 : 0);
        } else {
            // Irreducible control flow (or a malformed block): there is no structured form. Until 0.1.231 such a
            // function became a flattened "dispatch loop" (workgroup-scheduled when it had barriers); no shader
            // of the game's two caches ever needed it, so that path is gone (docs/runtime-audit.md, S16).
            MLR_LOGD("AIR2SPV", "CFG not structurable: %s blocks=%u switch=%d shared_merge=%d (structurizer: %s)",
                     fn.name.c_str(), mod.num_bbs, has_switch ? 1 : 0, shared_merge_conflict ? 1 : 0, serr.c_str());
            out_error = "Control flow cannot be structured: " + serr;
            return false;
        }
    }
    if (struct_spill) {
        const size_t nv = mod.values.size();
        spill_def_bb.assign(nv, UINT32_MAX);
        spill_escapes.assign(nv, 0);
        spill_defined.assign(nv, 0);
        spill_var.assign(nv, 0);
        spill_var_type.assign(nv, 0);
        spill_inst_of_val.assign(nv, -1);
        for (size_t ii = 0; ii < mod.insts.size(); ++ii) {
            const auto& ins = mod.insts[ii];
            if (ins.val_idx != ~0u && ins.val_idx < nv) {
                spill_def_bb[ins.val_idx] = ins.bb_idx;
                spill_inst_of_val[ins.val_idx] = static_cast<int32_t>(ii);
            }
        }
        // d dominates u in the lowered SPIR-V iff d is u or a placement ancestor of u.
        auto place_dominates = [&](uint32_t d, uint32_t u) {
            for (uint32_t x = u, guard = 0; x < struct_place_parent.size() && guard <= mod.num_bbs; ++guard) {
                if (x == d) return true;
                x = struct_place_parent[x];
            }
            return false;
        };
        uint32_t spilled = 0;
        auto note_use = [&](int64_t v, uint32_t use_bb) {
            if (v < 0 || static_cast<size_t>(v) >= nv || spill_escapes[v]) return;
            const uint32_t d = spill_def_bb[v];
            if (d == UINT32_MAX || d == 0 || d == use_bb || place_dominates(d, use_bb)) return;
            spill_escapes[v] = 1;
            ++spilled;
        };
        for (const auto& ins : mod.insts) {
            switch (ins.rec_code) {
                case 11: /* BR */
                    if (ins.args.size() >= 3) note_use(ins.args[2], ins.bb_idx);
                    break;
                case 12: /* SWITCH */
                    if (!ins.args.empty()) note_use(ins.args[0], ins.bb_idx);
                    break;
                case 16: /* PHI */
                    for (const auto& inc : ins.phi_incoming) note_use(inc.first, inc.second);
                    break;
                default:
                    for (uint32_t a : ins.args) note_use(a, ins.bb_idx);
                    break;
            }
        }
        // Escaping local-pointer GEPs are re-emitted in the using block (logical pointers cannot be stored),
        // so their operands must be readable there as well.
        for (bool changed = true; changed;) {
            changed = false;
            for (const auto& ins : mod.insts) {
                if (ins.rec_code != 43 /* GEP */ || ins.val_idx == ~0u || ins.val_idx >= nv) continue;
                if (!spill_escapes[ins.val_idx]) continue;
                for (uint32_t a : ins.args) {
                    if (a < nv && !spill_escapes[a] && spill_def_bb[a] != UINT32_MAX && spill_def_bb[a] != 0) {
                        spill_escapes[a] = 1;
                        changed = true;
                    }
                }
            }
        }
        MLR_LOGD("AIR2SPV", "CFG structured: %s spills %u value(s) used after a loop they are defined in",
                 fn.name.c_str(), spilled);
    }
    return true;
}

// Phis of local pointers in a structured CFG: selector / index variables.
void AirLowering::plan_local_phis() {
    if (struct_cfg) {
        // A phi whose incomings are all one pointer (0.2.61, Resident Evil Village's CS_MiniClusterBoundingBox and
        // CS_BuildGroundNodeList: `phi [gep @normals, 0, %i, 1], [gep @normals, 0, %i, 1], ...` and GEPs of one
        // alloca with the same constant indices, the same GEP repeated in each predecessor): the phi is that GEP,
        // lowered again in the phi's block. Its base and indices are SSA values used in every predecessor, so they
        // dominate the phi's block. Until 0.2.60 such a phi failed a relocated (spilled) structured plan.
        for (const auto& phi : mod.insts) {
            if (phi.rec_code != 16 /* PHI */ || phi.val_idx == ~0u || phi.phi_incoming.empty()) continue;
            const uint32_t pt = mod.values[phi.val_idx].type_id;
            if (pt >= mod.types.size() || mod.types[pt].kind != AirType::Pointer) continue;
            bool same = true;
            uint32_t rep = ~0u;
            const AirInst* rep_gep = nullptr;
            for (const auto& in : phi.phi_incoming) {
                if (in.first < 0 || static_cast<size_t>(in.first) >= mod.values.size() ||
                    static_cast<uint32_t>(in.first) == phi.val_idx) {
                    same = false;
                    break;
                }
                const uint32_t v = static_cast<uint32_t>(in.first);
                if (rep == ~0u) {
                    rep = v;
                    const AirInst* d = def_of(v);
                    rep_gep = (d != nullptr && d->rec_code == 43 /* GEP */) ? d : nullptr;
                    continue;
                }
                if (v == rep) continue;
                const AirInst* d = def_of(v);
                if (rep_gep == nullptr || d == nullptr || d->rec_code != 43 /* GEP */ ||
                    d->explicit_type != rep_gep->explicit_type || d->args != rep_gep->args) {
                    same = false;
                    break;
                }
            }
            // A single value on every edge that is not a GEP (an alloca, a global) is used as it is.
            if (!same || rep == ~0u || (rep_gep == nullptr && def_of(rep) != nullptr)) continue;
            // Local pointers only (threadgroup / thread memory): a device pointer phi stays an ordinary phi.
            const uint32_t r = static_local_root(rep, 0);
            if (r == ~0u || r == ~1u) continue;
            same_ptr_phis[phi.val_idx] = rep;
        }
        if (!same_ptr_phis.empty()) lp_root_memo.clear();  // roots through these phis are recomputed via rep
        for (const auto& phi : mod.insts) {
            if (phi.rec_code != 16 /* PHI */ || phi.val_idx == ~0u) continue;
            if (same_ptr_phis.count(phi.val_idx)) continue;
            StructLocalPhi sp;
            bool any_local = false;
            for (const auto& in : phi.phi_incoming) {
                const uint32_t r = (in.first >= 0) ? static_local_root(static_cast<uint32_t>(in.first), 0)
                                                   : ~0u;
                any_local = any_local || r != ~0u;
            }
            if (!any_local) continue;
            struct StaticStep {
                bool is_const = false;
                uint32_t const_u32 = 0;
                uint32_t type_spv = 0;
            };
            struct StaticTrace {
                uint32_t root_var = 0;
                std::vector<uint32_t> root_vars;
                uint32_t root_air_t = 0;
                uint32_t storage = kSpvStorageFunction;
                uint32_t elem_air_t = UINT32_MAX;
                uint32_t elem_spv_t = 0;
                uint32_t last_count = 0;
                uint32_t last_struct = UINT32_MAX;
                uint32_t last_field = 0;
                std::vector<StaticStep> steps;
            };
            std::function<bool(uint32_t, StaticTrace&, int)> trace_cand = [&](uint32_t vid, StaticTrace& tr,
                                                                               int depth) -> bool {
                if (depth > 64) return false;
                if (const AirInst* sd = def_of(vid);
                    sd != nullptr && (sd->rec_code == 29 || sd->rec_code == 5 /* SELECT */) && sd->args.size() >= 2) {
                    StaticTrace ta, tb;
                    if (!trace_cand(sd->args[0], ta, depth + 1) || !trace_cand(sd->args[1], tb, depth + 1)) {
                        return false;
                    }
                    bool same = ta.storage == tb.storage && ta.elem_spv_t == tb.elem_spv_t &&
                                map_type(ta.root_air_t) == map_type(tb.root_air_t) && ta.steps.size() == tb.steps.size();
                    if (same) {
                        for (size_t j = 0; j < ta.steps.size(); ++j) {
                            if (ta.steps[j].is_const != tb.steps[j].is_const ||
                                ta.steps[j].const_u32 != tb.steps[j].const_u32 ||
                                ta.steps[j].type_spv != tb.steps[j].type_spv) {
                                same = false;
                                break;
                            }
                        }
                    }
                    if (!same) return false;
                    tr = ta;
                    for (uint32_t rv : tb.root_vars) {
                        if (std::find(tr.root_vars.begin(), tr.root_vars.end(), rv) == tr.root_vars.end()) {
                            tr.root_vars.push_back(rv);
                        }
                    }
                    return true;
                }
                std::vector<AirInst> chain;
                uint32_t cur = vid;
                for (int depth = 0; depth < 64; ++depth) {
                    if (auto spp = same_ptr_phis.find(cur); spp != same_ptr_phis.end()) {
                        cur = spp->second;
                        continue;
                    }
                    if (alloca_vars.count(cur) || global_priv_vars.count(cur)) break;
                    if (cur >= mod.values.size()) return false;
                    const AirValue& av = mod.values[cur];
                    if ((av.ce_rec_code == 12 || av.ce_rec_code == 20) && !av.elems.empty()) {
                        AirInst gi;
                        gi.rec_code = 43 /* GEP */;
                        gi.explicit_type = av.ce_src_elem_ty != UINT32_MAX ? av.ce_src_elem_ty : 0;
                        gi.args = av.elems;
                        chain.push_back(std::move(gi));
                        cur = av.elems[0];
                        continue;
                    }
                    if (av.ce_rec_code == 11 && av.ce_opcode == 11 && !av.elems.empty()) {
                        cur = av.elems[0];
                        continue;
                    }
                    const AirInst* di = def_of(cur);
                    if (!di) return false;
                    if (di->rec_code == 3 /* CAST */ && di->op_kind == 11 /* BITCAST */ && !di->args.empty()) {
                        cur = di->args[0];
                        continue;
                    }
                    if (di->rec_code == 43 /* GEP */ && !di->args.empty()) {
                        chain.push_back(*di);
                        cur = di->args[0];
                        continue;
                    }
                    return false;
                }
                if (!alloca_vars.count(cur) && !global_priv_vars.count(cur)) return false;
                tr.root_var = root_var_of(cur);
                tr.root_vars.push_back(tr.root_var);
                tr.storage = alloca_vars.count(cur)
                                 ? kSpvStorageFunction
                                 : (global_wg_vars.count(cur) ? kSpvStorageWorkgroup : kSpvStoragePrivate);
                tr.root_air_t = alloca_vars.count(cur) ? mod.values[cur].local_alloca_elem_air_type : mod.values[cur].type_id;
                tr.elem_air_t = tr.root_air_t;
                tr.elem_spv_t = map_type(tr.elem_air_t);
                std::reverse(chain.begin(), chain.end());
                for (const AirInst& gi : chain) {
                    uint32_t cur_air_t = gi.explicit_type;
                    const uint32_t base_air = tr.elem_air_t;
                    const bool same_type =
                        base_air == gi.explicit_type ||
                        (base_air < mod.types.size() && gi.explicit_type < mod.types.size() &&
                         map_type(base_air) == map_type(gi.explicit_type));
                    const bool array_view =
                        !same_type && base_air < mod.types.size() &&
                        (mod.types[base_air].kind == AirType::Array || mod.types[base_air].kind == AirType::Vector) &&
                        mod.types[base_air].count > 0 && !mod.types[base_air].elems.empty() &&
                        (mod.types[base_air].elems[0] == gi.explicit_type ||
                         map_type(mod.types[base_air].elems[0]) == map_type(gi.explicit_type));
                    bool had_fold = false;
                    bool fold_const = false;
                    uint64_t fold_n = 0;
                    std::vector<StaticStep> gsteps;
                    uint32_t lc = 0, ls = UINT32_MAX, lf = 0;
                    for (size_t k = 1; k < gi.args.size(); ++k) {
                        const uint32_t av_i = gi.args[k];
                        if (av_i >= mod.values.size()) return false;
                        const auto& idx_av = mod.values[av_i];
                        if (k == 1) {
                            const bool zero = idx_av.kind == AirValue::Const && idx_av.ce_rec_code == 0 && idx_av.u_val == 0;
                            if (array_view && (!zero || gi.args.size() > 2)) {
                                const uint32_t cnt = mod.types[base_air].count;
                                gsteps.push_back({false, 0, t_u32});
                                lc = cnt;
                                ls = UINT32_MAX;
                                continue;
                            }
                            if (zero) continue;
                            if (!same_type) return false;
                            had_fold = true;
                            fold_const = idx_av.kind == AirValue::Const && idx_av.ce_rec_code == 0;
                            fold_n = idx_av.u_val;
                            continue;
                        }
                        if (cur_air_t < mod.types.size()) {
                            if (mod.types[cur_air_t].kind == AirType::Struct) {
                                const uint32_t fi = static_cast<uint32_t>(idx_av.u_val);
                                gsteps.push_back({true, spv.const_u32(fi), t_u32});
                                lc = 0;
                                ls = cur_air_t;
                                lf = fi;
                                cur_air_t = (fi < mod.types[cur_air_t].elems.size()) ? mod.types[cur_air_t].elems[fi] : 0;
                                continue;
                            }
                            if (mod.types[cur_air_t].kind == AirType::Array ||
                                mod.types[cur_air_t].kind == AirType::Vector) {
                                const uint32_t cnt = mod.types[cur_air_t].count;
                                const uint32_t iv_t = cnt > 0 ? t_u32 : map_type(idx_av.type_id);
                                gsteps.push_back({false, 0, iv_t});
                                lc = cnt;
                                ls = UINT32_MAX;
                                cur_air_t = mod.types[cur_air_t].elems.empty() ? 0 : mod.types[cur_air_t].elems[0];
                                continue;
                            }
                        }
                        gsteps.push_back({false, 0, map_type(idx_av.type_id)});
                    }
                    if (had_fold) {
                        if (!tr.steps.empty() && tr.last_count != 0) {
                            tr.steps.back() = {false, 0, t_u32};
                        } else if (fold_const && fold_n != 0 && !tr.steps.empty() && tr.last_struct < mod.types.size()) {
                            const AirType& st = mod.types[tr.last_struct];
                            if (st.kind != AirType::Struct || st.packed || tr.last_field >= st.elems.size()) return false;
                            const uint64_t to = static_cast<uint64_t>(tr.last_field) + fold_n;
                            if (to >= st.elems.size()) return false;
                            for (uint64_t f = tr.last_field + 1; f <= to; ++f) {
                                if (st.elems[f] != st.elems[tr.last_field]) return false;
                            }
                            tr.steps.back() = {true, spv.const_u32(static_cast<uint32_t>(to)), t_u32};
                            tr.last_field = static_cast<uint32_t>(to);
                        } else {
                            return false;
                        }
                    }
                    tr.steps.insert(tr.steps.end(), gsteps.begin(), gsteps.end());
                    if (!gsteps.empty()) {
                        tr.elem_air_t = cur_air_t;
                        tr.elem_spv_t = map_type(cur_air_t);
                        tr.last_count = lc;
                        tr.last_struct = ls;
                        tr.last_field = lf;
                    }
                }
                return true;
            };
            std::vector<StaticTrace> traces(phi.phi_incoming.size());
            bool all_ok = !phi.phi_incoming.empty();
            for (size_t ii = 0; ii < phi.phi_incoming.size() && all_ok; ++ii) {
                if (phi.phi_incoming[ii].first < 0 ||
                    !trace_cand(static_cast<uint32_t>(phi.phi_incoming[ii].first), traces[ii], 0)) {
                    all_ok = false;
                }
            }
            if (all_ok) {
                for (size_t ii = 0; ii < traces.size(); ++ii) {
                    if (traces[ii].root_vars.empty()) {
                        all_ok = false;
                        break;
                    }
                    uint32_t first = UINT32_MAX;
                    for (uint32_t rv : traces[ii].root_vars) {
                        auto it = std::find(sp.roots.begin(), sp.roots.end(), rv);
                        if (it == sp.roots.end()) {
                            sp.roots.push_back(rv);
                            it = sp.roots.end() - 1;
                        }
                        if (first == UINT32_MAX) first = static_cast<uint32_t>(it - sp.roots.begin());
                    }
                    sp.cand_of.push_back(traces[ii].root_vars.size() == 1 ? first : UINT32_MAX);
                }
            }
            if (!all_ok) sp.roots.clear();  // reported when the phi is lowered
            if (all_ok) {
                bool need_per_cand = false;
                bool compat = true;
                const StaticTrace& t0 = traces[0];
                for (size_t ii = 1; ii < traces.size(); ++ii) {
                    const StaticTrace& ti = traces[ii];
                    const bool same_sig = ti.storage == t0.storage && ti.elem_spv_t == t0.elem_spv_t &&
                                          map_type(ti.root_air_t) == map_type(t0.root_air_t) &&
                                          ti.steps.size() == t0.steps.size();
                    bool same_steps = same_sig;
                    if (same_steps) {
                        for (size_t j = 0; j < t0.steps.size(); ++j) {
                            if (ti.steps[j].is_const != t0.steps[j].is_const ||
                                ti.steps[j].const_u32 != t0.steps[j].const_u32 ||
                                ti.steps[j].type_spv != t0.steps[j].type_spv) {
                                same_steps = false;
                                break;
                            }
                        }
                    }
                    if (!same_steps) {
                        need_per_cand = true;
                        const bool both_wg =
                            (ti.storage == kSpvStorageWorkgroup) && (t0.storage == kSpvStorageWorkgroup);
                        const bool both_priv =
                            (ti.storage != kSpvStorageWorkgroup) && (t0.storage != kSpvStorageWorkgroup);
                        const uint32_t b0 = spv.numeric_type_bits(t0.elem_spv_t);
                        const uint32_t bi = spv.numeric_type_bits(ti.elem_spv_t);
                        const bool compat_elem = ti.elem_spv_t == t0.elem_spv_t || (b0 != 0 && b0 == bi);
                        if (!((both_wg || both_priv) && compat_elem)) compat = false;
                    }
                }
                if (need_per_cand && compat) {
                    sp.per_cand = true;
                    sp.shaped = true;
                    sp.shape.storage = t0.storage;
                    sp.shape.elem_spv_type = t0.elem_spv_t;
                    sp.shape.elem_air_type = t0.elem_air_t;
                    if (traces.size() > 1) sp.sel_var = new_entry_var(t_u32);
                    for (const StaticTrace& ti : traces) {
                        StructLocalCandSpec cs;
                        cs.root = ti.root_var;
                        cs.storage = ti.storage;
                        cs.elem_spv_type = ti.elem_spv_t;
                        cs.elem_air_type = ti.elem_air_t;
                        cs.last_count = ti.last_count;
                        cs.last_struct = ti.last_struct;
                        cs.last_field = ti.last_field;
                        for (const StaticStep& st : ti.steps) {
                            cs.idx_types.push_back(st.type_spv);
                            if (st.is_const) {
                                cs.const_idx.push_back(st.const_u32);
                                cs.idx_vars.push_back(0);
                            } else {
                                cs.const_idx.push_back(0);
                                cs.idx_vars.push_back(new_entry_var(st.type_spv));
                            }
                        }
                        sp.cand_specs.push_back(std::move(cs));
                    }
                }
            }
            struct_local_phis[phi.val_idx] = std::move(sp);
        }
    }
}

// Emission order (plan order for a structured CFG) and the grid clip position.
void AirLowering::build_emit_sequence() {
    if (struct_cfg) {
        for (size_t k = 0; k < struct_plan.size(); ++k) {
            const auto& it = struct_plan[k];
            if (it.op == cfg::Op::Code) {
                if (it.a < struct_block_insts.size()) {
                    for (uint32_t ii : struct_block_insts[it.a]) emit_seq.push_back(ii);
                }
            } else {
                emit_seq.push_back(-static_cast<int64_t>(k) - 1);
            }
        }
    } else {
        emit_seq.resize(mod.insts.size());
        for (size_t ii = 0; ii < mod.insts.size(); ++ii) emit_seq[ii] = static_cast<int64_t>(ii);
    }
    // Move the entry block's uniform constant-load chain ahead of leading structured-CFG BlockBegin items
    // (loop-once / selection wrappers that exist only to receive early breaks out of the entry block).
    // Doing this for every stage (not only compute shaders with a grid clip) keeps hoisted uniform loads
    // in the SPIR-V entry block instead of trapping them inside an OpLoopMerge, so Turnip's nir_opt_preamble
    // can hoist them into the constant file on fragment and vertex shaders too.
    if (struct_cfg && mod.entry_uniform_prefix > 0) {
        size_t lead = 0;  // leading BlockBegin plan items
        while (lead < emit_seq.size() && emit_seq[lead] < 0 &&
               struct_plan[static_cast<size_t>(-(emit_seq[lead] + 1))].op == cfg::Op::BlockBegin) {
            ++lead;
        }
        size_t k = lead;
        for (; k < emit_seq.size(); ++k) {
            const int64_t e = emit_seq[k];
            if (e < 0) break;
            if (static_cast<uint64_t>(e) >= mod.entry_uniform_prefix || mod.insts[static_cast<size_t>(e)].bb_idx != 0) break;
        }
        if (k > lead && k < emit_seq.size()) {
            // [lead plan items][chain run][rest] -> [chain run][lead plan items][rest]
            std::rotate(emit_seq.begin(), emit_seq.begin() + static_cast<std::ptrdiff_t>(lead),
                        emit_seq.begin() + static_cast<std::ptrdiff_t>(k));
            if (grid_clip_cond != 0) clip_seq_pos = k - lead;
        }
        if (grid_clip_cond != 0) {
            // How many chain members run before the clip (0 = clip at the top, as before v41).
            size_t before = 0;
            for (size_t j = 0; j < clip_seq_pos; ++j) before += emit_seq[j] >= 0 ? 1 : 0;
            // What stopped the walk: a plan item (its op) or an instruction (index, block).
            long stop_op = -1, stop_inst = -1, stop_bb = -1;
            if (k < emit_seq.size()) {
                if (emit_seq[k] < 0) {
                    stop_op = static_cast<long>(struct_plan[static_cast<size_t>(-(emit_seq[k] + 1))].op);
                } else {
                    stop_inst = static_cast<long>(emit_seq[k]);
                    stop_bb = static_cast<long>(mod.insts[static_cast<size_t>(emit_seq[k])].bb_idx);
                }
            }
            size_t lead_loop = 0;  // non-selection BlockBegins among them (v41 kept the clip on top for these)
            for (size_t j = 0; clip_seq_pos > 0 && j < lead; ++j) {
                lead_loop += struct_plan[static_cast<size_t>(-(emit_seq[clip_seq_pos + j] + 1))].sel ? 0 : 1;
            }
            MLR_LOGD("AIR2SPV",
                     "%s: grid clip after %zu of %u uniform chain members, moved past %zu leading plan items (%zu loop-once) "
                     "(stop: plan op %ld, inst %ld bb %ld)",
                     fn.name.c_str(), before, mod.entry_uniform_prefix, clip_seq_pos > 0 ? lead : size_t{0}, lead_loop,
                     stop_op, stop_inst, stop_bb);
        }
    } else if (grid_clip_cond != 0) {
        size_t k = 0;
        for (; k < emit_seq.size(); ++k) {
            const int64_t e = emit_seq[k];
            if (e < 0) break;
            if (static_cast<uint64_t>(e) >= mod.entry_uniform_prefix || mod.insts[static_cast<size_t>(e)].bb_idx != 0) break;
        }
        if (k > 0 && k < emit_seq.size()) clip_seq_pos = k;
    }
}

}  // namespace machlator::gfx::metal::air
