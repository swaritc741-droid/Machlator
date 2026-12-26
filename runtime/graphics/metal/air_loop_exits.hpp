// Counted loops that end at or past their count (Arm Mali, metal_shaders.hpp set_loop_exit_bounds).
//
// LLVM writes `for (uint i = 0; i < n; ++i)` as `do { ... } while (++i != n)`: the loop ends when the counter equals the
// count, and at no other value. A counter that is wrong once then runs on for up to four billion turns. That is what Resident
// Evil Village did on a Mali-G720 with Arm's own driver (r49p1, 2026-12-25): PS_Forward's loop over the lights of a screen
// cell, whose count is `texel & 255`, read lights five million places behind the table; 61 page faults, frames of 0.8 s. Why
// the number was wrong is not known (the shader needs all registers there is; the same two shaders had trouble with helper
// pixels on Adreno).
//
// So `i + 1 == n` becomes `i + 1 >= n` where the counter starts at 0 and goes up by one, every turn makes the test and n does
// not change inside the loop: the counter takes 1, 2, 3 ... and meets n first either way, for any n but 0. With n = 0 the
// loop as written makes 2^32 turns; now it makes one. And where the count is a value with a mask of its own, `x & 255`, the
// loop also ends at the mask, so a wrong count cannot carry it on either.
//
// 0.6.17 and 0.6.18 wrote just that, and two such phones had the same faults (140 and 35, 2026-12-25): frames of 0.74 s, and
// the far addresses again about five million turns into the loop. Arm's compiler cannot be looked into, but LLVM 19 at -O2
// takes such a test out: n is `x & 255`, so a test against 255 says nothing new, and a loop whose count is known gets the
// test "equal", the very loop of before. So the counter goes into the test together with a zero the compiler cannot know
// (`AirLowering::loop_zero`, the low bits of an address that comes with the push constants), and the mask is tested by bits
// of its own, not against the same number: `(i ^ zero) >= n` or `(i & (~255 ^ zero)) != 0`. LLVM keeps both. No result
// changes; four or five instructions a turn, in a loop that reads dozens of words each turn. Only where the count is not a
// constant: a loop of four turns is unrolled as it was.
#pragma once

#include <cstdint>
#include <vector>

#include "air_module.hpp"

namespace machlator::gfx::metal::air {

// Returns how many comparisons changed. After the last pass that moves or copies instructions.
inline uint32_t bound_loop_exits(AirModule& mod) {
    constexpr uint32_t kBinop = 2, kBr = 11, kSwitch = 12, kPhi = 16, kCmp = 28, kCmpOld = 9;
    constexpr uint32_t kEq = 32, kNe = 33, kUge = 35, kUlt = 36;
    constexpr uint32_t kNone = ~0u;
    std::vector<uint32_t> def;                 // value -> the instruction that makes it
    std::vector<std::vector<uint32_t>> preds;  // block -> the blocks that branch to it
    const auto def_of = [&](uint32_t v) -> const AirInst* {
        return v < def.size() && def[v] != kNone ? &mod.insts[def[v]] : nullptr;
    };
    // An i32 constant's value; `known` false for anything else.
    const auto const_u32 = [&](uint32_t v, bool& known) -> uint32_t {
        known = false;
        if (v >= mod.values.size()) return 0;
        const AirValue& c = mod.values[v];
        if (c.kind != AirValue::Const || c.is_undef || c.ce_rec_code != 0 || !c.elems.empty() || !c.data_words.empty()) return 0;
        known = true;
        return c.is_null ? 0 : static_cast<uint32_t>(c.u_val);
    };
    const auto is_u32 = [&](uint32_t v) {
        if (v >= mod.values.size() || mod.values[v].type_id >= mod.types.size()) return false;
        const AirType& t = mod.types[mod.values[v].type_id];
        return t.kind == AirType::Int && t.bits == 32;
    };
    // The most `x & C` can be; 0: not such a value.
    const auto mask_of = [&](uint32_t v) -> uint32_t {
        const AirInst* d = def_of(v);
        if (d == nullptr || d->rec_code != kBinop || d->op_kind != 10 /* and */ || d->args.size() != 2) return 0;
        for (size_t k = 0; k < 2; ++k) {
            bool known = false;
            const uint32_t c = const_u32(d->args[k], known);
            if (known && c != ~0u) return c;
        }
        return 0;
    };
    // The counter a loop's test looks at: the phi itself, or phi + 1. Null for anything else.
    const auto counter = [&](uint32_t v, bool& stepped) -> const AirInst* {
        const AirInst* d = def_of(v);
        stepped = false;
        if (d != nullptr && d->rec_code == kBinop && d->op_kind == 0 /* add */ && d->args.size() == 2) {
            bool known = false;
            const size_t other = const_u32(d->args[1], known) == 1 && known ? 0 : 1;
            if (other == 1 && !(const_u32(d->args[0], known) == 1 && known)) return nullptr;
            d = def_of(d->args[other]);
            stepped = true;
        }
        return d != nullptr && d->rec_code == kPhi ? d : nullptr;
    };

    uint32_t changed = 0;
    std::vector<uint32_t> branches;
    for (uint32_t i = 0; i < mod.insts.size(); ++i) {
        if (mod.insts[i].rec_code == kBr && mod.insts[i].args.size() >= 3) branches.push_back(i);
    }
    if (branches.empty()) return 0;
    def.assign(mod.values.size(), kNone);
    for (uint32_t i = 0; i < mod.insts.size(); ++i) {
        const uint32_t v = mod.insts[i].val_idx;
        if (v < def.size()) def[v] = i;
    }
    for (const uint32_t bi : branches) {
        const uint32_t block = mod.insts[bi].bb_idx, if_true = mod.insts[bi].args[0], if_false = mod.insts[bi].args[1];
        const uint32_t cond = mod.insts[bi].args[2];
        if (cond >= def.size() || def[cond] == kNone || if_true == if_false) continue;
        AirInst& cmp = mod.insts[def[cond]];
        if ((cmp.rec_code != kCmp && cmp.rec_code != kCmpOld) || cmp.args.size() < 2 || !is_u32(cmp.args[0])) continue;
        if (cmp.op_kind == kUlt || cmp.op_kind == kUge) {
            // Already ends past its count; a wrong count is still the count.
            bool stepped = false;
            if (counter(cmp.args[0], stepped) != nullptr && cmp.exit_bound == 0) {
                cmp.exit_bound = mask_of(cmp.args[1]);
                cmp.exit_opaque = cmp.exit_bound != 0;
                changed += cmp.exit_bound != 0;
            }
            continue;
        }
        if (cmp.op_kind != kEq && cmp.op_kind != kNe) continue;
        const uint32_t header = cmp.op_kind == kEq ? if_false : if_true;  // where the loop goes on
        for (size_t side = 0; side < 2; ++side) {
            const uint32_t next = cmp.args[side], count = cmp.args[1 - side];
            bool stepped = false;
            const AirInst* phi = counter(next, stepped);
            if (phi == nullptr || !stepped || phi->bb_idx != header) continue;
            bool fits = false;  // the counter: 0 from outside, `next` from this block and no other
            for (const auto& in : phi->phi_incoming) {
                if (in.second == block && in.first == static_cast<int64_t>(next)) {
                    fits = true;
                    continue;
                }
                bool known = false;
                if (in.first < 0 || const_u32(static_cast<uint32_t>(in.first), known) != 0 || !known) {
                    fits = false;
                    break;
                }
            }
            if (!fits) continue;
            bool known = false;
            const uint32_t n = const_u32(count, known);
            if (known && n == 0) continue;  // counts through all numbers, as written
            if (const AirInst* d = def_of(count); d != nullptr) {
                // Made inside the loop, it may be another number each turn. The loop: what reaches `block` without the header.
                if (preds.empty()) {
                    preds.resize(size_t{mod.num_bbs} + 1);
                    const auto edge = [&](uint32_t from, uint32_t to) {
                        if (to < preds.size()) preds[to].push_back(from);
                    };
                    for (const AirInst& t : mod.insts) {
                        if (t.rec_code == kBr && !t.args.empty()) {
                            edge(t.bb_idx, t.args[0]);
                            if (t.args.size() >= 3) edge(t.bb_idx, t.args[1]);
                        } else if (t.rec_code == kSwitch && t.args.size() >= 2) {
                            edge(t.bb_idx, t.args[1]);
                            for (const auto& c : t.switch_cases) edge(t.bb_idx, c.second);
                        }
                    }
                }
                if (block >= preds.size() || header >= preds.size()) continue;
                std::vector<bool> in_loop(preds.size(), false);
                std::vector<uint32_t> work{block};
                in_loop[header] = in_loop[block] = true;
                while (!work.empty()) {
                    const uint32_t b = work.back();
                    work.pop_back();
                    if (b == header) continue;
                    for (const uint32_t p : preds[b]) {
                        if (p < in_loop.size() && !in_loop[p]) {
                            in_loop[p] = true;
                            work.push_back(p);
                        }
                    }
                }
                if (d->bb_idx >= in_loop.size() || in_loop[d->bb_idx]) continue;
            }
            cmp.op_kind = cmp.op_kind == kEq ? kUge : kUlt;
            cmp.args[0] = next;
            cmp.args[1] = count;
            cmp.exit_bound = mask_of(count);
            cmp.exit_opaque = !known;
            ++changed;
            break;
        }
    }
    return changed;
}

}  // namespace machlator::gfx::metal::air
