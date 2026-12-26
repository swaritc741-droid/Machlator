// Which bounds checks of a shader ask about the same element of a buffer.
//
// Metal's shader converter reads every field of a structured buffer's element behind a check of its own:
//     %i = add i32 (mul i32 %slot, 55), 34
//     %p = select (icmp ult i32 %i, (lshr i32 %bytes, 2)), ptr %buffer, ptr null
//     load (getelementptr float, ptr %p, i64 (sext %i))
// and a compiler cannot tell that the checks of the element's other fields say the same. In the end each field has its own
// comparison, its own two selects and its own 64-bit address: about 12 instructions. A material shader of Assassin's Creed
// Shadows reads 24 fields of each decal of a pixel that way (2026-12-24).
//
// An element lies in the buffer as a whole or not at all, so one check of its first and last checked words answers for all of
// them: first + (last - first) < words, written `first < max(words, d) - d` with d = last - first, which has no overflow. It
// never lets through a word its own check would have stopped. The other way round there is one difference: of an element that is
// only partly in the buffer (its end cuts it), the words that are there read as 0 too, and what is written to them is dropped.
//
// "Element" = what the word number is counted from is a sum of terms with constant factors, and their greatest common divisor g
// is known: words with the same (number / g) are in one element of g words. Where no factor is known (an offset the shader has
// read somewhere) nothing is joined: such words may be neighbours in a plain list, whose last ones may well be missing.
//
// "Read beside the check" (FieldCheck::reads): where all that is done with a check's pointer is to read a word or two at the
// number that was checked, in the check's block, the buffer's address stays as it is and the value read is made 0 out of
// range. A float field is read through a pointer cast of its address (`bitcast i32* to float*`), which counts as such a read
// since 2026-12-25 (find(, casts); before, every float field got the form with a selected address). A phi that takes the
// pointer or the address is another use, and was not seen as one until then: seven culling kernels of Assassin's Creed
// Shadows and six more passed a checked address through a phi and read it behind it, and where the check failed they read
// the buffer's first words in place of 0.
//
// Runs (find(run), kTranslatorAbJoinedRuns, vertex functions only, off by default): there such words do share a check when
// they are read in one block and their numbers follow each other, at most `run` of them. That is how a game that decodes its
// vertices itself reads them from a raw buffer (Assassin's Creed Shadows: a switch over vertex formats, each word of a
// position, a normal, a packed colour behind its own check), and a vertex lies in its buffer as a whole. Once the check is
// one, the words are constant offsets of one address and the driver reads the run at once: offline Turnip (Adreno 830), the
// game's 36 dumped vertex functions, 40692 -> 36314 instructions and 1952 -> 1219 memory reads. The difference is the one
// above: of a run that the buffer's end cuts, the words that are there read as 0 too. Kernels keep a check a word: their
// lists are the plain ones (a neighbour that is missing is no reason to lose the word before it), and they gain 1 %.
#pragma once

#include <algorithm>
#include <bit>
#include <cstdint>
#include <map>
#include <numeric>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "air_module.hpp"

namespace machlator::gfx::metal::air {

// The numbers are values of the module (AirModule::values) where nothing else is said.
struct FieldCheck {
    uint32_t index = 0;   // the i32 word number that is checked
    uint32_t buffer = 0;  // the pointer that is selected
    uint32_t words = 0;   // the buffer's length in words (i32, below 2^30)
    uint32_t base = 0;    // i32 value the fields are counted from
    bool base_bytes = false;  // `base` is in bytes: word number = (base + 4 * first) >> 2, else base + first
    uint32_t first = 0;   // a number of words: the group's first checked one, from `base`
    uint32_t span = 0;    // the last checked word - the first
    uint32_t field = 0;   // this check's word - the first
    uint32_t group = 0;
    // Of the group: what its pointers are for is a word or two read beside the check. Then the buffer's address can stay as it
    // is: word 0 is read where the number is out of range, and the result made 0.
    bool reads = false;
};

class FieldChecks {
public:
    explicit FieldChecks(const AirModule& m) : mod_(m) {}

    // By the value of the select. A check that shares its element with no other is a group of its own. `run`: words without a
    // known element that follow each other in one block share a check, at most that many of them (0, 1: none do). `casts`: a
    // word read through a pointer cast of its address is a word read (false: kTranslatorAbCastEndsReads).
    std::unordered_map<uint32_t, FieldCheck> find(uint32_t run = 0, bool casts = true) {
        casts_ = casts;
        struct Found {
            const AirInst* select;
            FieldCheck c;
        };
        std::vector<const AirInst*> selects;
        for (const AirInst& in : mod_.insts) {
            if ((in.rec_code == 29 || in.rec_code == 5) /* SELECT */ && in.args.size() >= 3 && in.val_idx < mod_.values.size() &&
                is_null(in.args[1])) {
                selects.push_back(&in);
            }
        }
        std::unordered_map<uint32_t, FieldCheck> out;
        if (selects.empty()) return out;
        def_.assign(mod_.values.size(), nullptr);
        for (const AirInst& in : mod_.insts) {
            if (in.val_idx < def_.size()) def_[in.val_idx] = &in;
        }
        note_uses(selects);
        same_.assign(mod_.values.size(), UINT32_MAX);
        zeros_.assign(mod_.values.size(), kUnknown);
        factor_.assign(mod_.values.size(), 0);
        std::map<std::vector<uint32_t>, std::vector<Found>> groups;
        std::map<std::vector<uint32_t>, std::vector<Found>> lists;  // words counted from one value in one block (`run`)
        const auto alone = [&](Found f) {  // no element is known: the word by itself
            f.c.base = f.c.index;
            f.c.base_bytes = false;
            f.c.field = 0;
            uint32_t c = 0;
            if (const AirInst* d = def(f.c.index); d != nullptr && d->rec_code == 2 /* BINOP */ && d->op_kind == 8 /* lshr */ &&
                                                   d->args.size() >= 2 && constant(d->args[1], c) && c == 2) {
                f.c.base = d->args[0];
                f.c.base_bytes = true;
            }
            groups[{same(f.c.buffer, 0), same(f.c.words, 0), same(f.c.index, 0), 2u, 0u}].push_back(f);
        };
        for (const AirInst* s : selects) {
            Found f{s, {}};
            f.c.buffer = s->args[0];
            const AirInst* cmp = def(s->args[2]);
            if (cmp == nullptr || (cmp->rec_code != 28 && cmp->rec_code != 9) /* CMP */ || cmp->op_kind != 36 /* ult */ ||
                cmp->args.size() < 2 || !is_i32(cmp->args[0]) || !below_2_30(cmp->args[1])) {
                continue;
            }
            f.c.index = cmp->args[0];
            f.c.words = cmp->args[1];
            uint32_t at = 0, g = 0;
            const bool counted = split(f.c.index, f.c.base, f.c.base_bytes, at);
            if (counted) {
                g = factor(f.c.base, 0);
                if (f.c.base_bytes) g = (g & 3u) != 0 ? 0 : g / 4;
            }
            f.c.field = at;  // from `base`, until the group is known
            if (g < 2) {
                if (run > 1 && counted) {
                    lists[{same(f.c.buffer, 0), same(f.c.words, 0), same(f.c.base, 0), f.c.base_bytes ? 1u : 0u, s->bb_idx}].push_back(f);
                } else {
                    alone(f);
                }
                continue;
            }
            groups[{same(f.c.buffer, 0), same(f.c.words, 0), same(f.c.base, 0), f.c.base_bytes ? 1u : 0u, at / g}].push_back(f);
        }
        // Each list in the order of its words: neighbours make a run, a word with no neighbour stays by itself. The key of a
        // run is one element longer than any other, so it meets no group above.
        uint32_t runs = 0;
        for (auto& [key, l] : lists) {
            std::stable_sort(l.begin(), l.end(), [](const Found& a, const Found& b) { return a.c.field < b.c.field; });
            for (size_t i = 0; i < l.size();) {
                size_t j = i;
                while (j + 1 < l.size() && l[j + 1].c.field - l[j].c.field <= 1 && l[j + 1].c.field - l[i].c.field < run) ++j;
                if (l[j].c.field == l[i].c.field) {
                    for (size_t q = i; q <= j; ++q) alone(l[q]);
                } else {
                    std::vector<uint32_t> k = key;
                    k.push_back(runs++);
                    for (size_t q = i; q <= j; ++q) groups[k].push_back(l[q]);
                }
                i = j + 1;
            }
        }
        uint32_t number = 0;
        for (auto& [_, g] : groups) {
            uint32_t lo = UINT32_MAX, hi = 0;
            for (const Found& f : g) lo = std::min(lo, f.c.field), hi = std::max(hi, f.c.field);
            uint32_t loads = 0;  // UINT32_MAX: not only loads
            std::vector<uint32_t> blocks;
            for (const Found& f : g) {
                const uint32_t n = words_read(*f.select, f.c.index);
                loads = n == UINT32_MAX || loads == UINT32_MAX ? UINT32_MAX : loads + n;
                if (std::find(blocks.begin(), blocks.end(), f.select->bb_idx) == blocks.end()) blocks.push_back(f.select->bb_idx);
            }
            for (Found& f : g) {
                f.c.first = lo;
                f.c.span = hi - lo;
                f.c.field -= lo;
                f.c.group = number;
                f.c.reads = loads <= kFewWords * blocks.size() && hi - lo < 16;
                out.emplace(f.select->val_idx, f.c);
            }
            ++number;
        }
        return out;
    }

private:
    // To pick between two addresses takes two operations and a pair of registers, to make a word 0 one operation.
    static constexpr size_t kFewWords = 2;

    const AirModule& mod_;
    std::vector<const AirInst*> def_;
    std::unordered_map<uint32_t, std::vector<const AirInst*>> uses_;  // of the selects and of what is made of them (level_)

    // The uses of the selects, then those of the addresses made of them, then those of the addresses' pointer casts
    // (`bitcast i32* to float*`: every float field is read through one). A phi that takes one of them is a use as well.
    void note_uses(const std::vector<const AirInst*>& selects) {
        uses_.clear();
        level_.clear();
        for (const AirInst* s : selects) uses_[s->val_idx];
        const int steps = casts_ ? 3 : 2;
        for (int step = 0; step < steps; ++step) {
            std::vector<uint32_t> made;
            const auto use = [&](uint32_t a, const AirInst& in) {
                const auto it = uses_.find(a);
                if (it == uses_.end() || (!it->second.empty() && it->second.back() == &in)) return;
                const auto l = level_.find(a);
                if ((l == level_.end() ? 0 : l->second) != step) return;
                it->second.push_back(&in);
                if (in.val_idx >= mod_.values.size()) return;
                if (step == 0 && in.rec_code == 43 /* GEP */) made.push_back(in.val_idx);
                if (step == 1 && steps == 3 && in.rec_code == 3 /* CAST */ && in.op_kind == 11 /* bitcast */ && is_pointer(in.val_idx)) {
                    made.push_back(in.val_idx);
                }
            };
            for (const AirInst& in : mod_.insts) {
                for (const uint32_t a : in.args) use(a, in);
                for (const auto& from : in.phi_incoming) {
                    if (from.first >= 0 && static_cast<uint64_t>(from.first) < mod_.values.size()) use(static_cast<uint32_t>(from.first), in);
                }
            }
            for (const uint32_t v : made) {
                if (uses_.count(v) != 0) continue;  // a value of an earlier step keeps its level
                uses_[v];
                level_[v] = step + 1;
            }
        }
    }
    // How many words are read through a select's pointer, all of them in its block at the number that was checked. UINT32_MAX:
    // something else is done with it.
    uint32_t words_read(const AirInst& select, uint32_t index) const {
        uint32_t n = 0;
        const auto word_load = [&](const AirInst* load) {
            return load->rec_code == 20 /* LOAD */ && load->bb_idx == select.bb_idx && is_word(load->explicit_type) && load->align % 4 == 0 &&
                   !load->args.empty();
        };
        for (const AirInst* gep : uses_.at(select.val_idx)) {
            if (gep->rec_code != 43 /* GEP */ || gep->args.size() != 2 || gep->args[0] != select.val_idx || gep->bb_idx != select.bb_idx ||
                gep->clamp_array_indices || !is_word(gep->explicit_type)) {
                return UINT32_MAX;
            }
            uint32_t idx = gep->args[1];
            if (const AirInst* d = def(idx); d != nullptr && d->rec_code == 3 /* CAST */ && (d->op_kind == 1 || d->op_kind == 2) && !d->args.empty()) {
                idx = d->args[0];  // zext, sext
            }
            const auto users = uses_.find(gep->val_idx);
            if (idx != index || users == uses_.end()) return UINT32_MAX;
            for (const AirInst* load : users->second) {
                const auto cast = level_.find(load->val_idx);
                if (cast != level_.end() && cast->second == 2 && load->rec_code == 3 /* CAST */ && load->bb_idx == select.bb_idx &&
                    load->args.size() == 1 && load->args[0] == gep->val_idx) {
                    // The address as a pointer to another word type: what is read through it is the checked word all the same.
                    for (const AirInst* through : uses_.at(load->val_idx)) {
                        if (!word_load(through) || through->args[0] != load->val_idx) return UINT32_MAX;
                        ++n;
                    }
                    continue;
                }
                if (!word_load(load) || load->args[0] != gep->val_idx) return UINT32_MAX;
                ++n;
            }
        }
        return n;
    }
    bool is_word(uint32_t type) const {
        return type < mod_.types.size() && (mod_.types[type].kind == AirType::Int || mod_.types[type].kind == AirType::Float) &&
               mod_.types[type].bits == 32;
    }
    std::unordered_map<uint32_t, int> level_;  // 1: an address made of a select, 2: a pointer cast of such an address
    bool casts_ = true;
    std::vector<uint32_t> same_;
    std::map<std::vector<uint32_t>, uint32_t> made_;

    // Each value is worked out once: a hash written out in a shader uses every step twice.
    static constexpr uint8_t kUnknown = 0xFF;
    std::vector<uint8_t> zeros_;
    std::vector<uint32_t> factor_;

    static constexpr int kDeep = 24;

    const AirInst* def(uint32_t vid) const { return vid < def_.size() ? def_[vid] : nullptr; }
    bool is_null(uint32_t vid) const {
        if (vid >= mod_.values.size()) return false;
        const AirValue& v = mod_.values[vid];
        return v.kind == AirValue::Const && v.is_null && !v.is_undef && v.type_id < mod_.types.size() &&
               mod_.types[v.type_id].kind == AirType::Pointer;
    }
    bool is_i32(uint32_t vid) const {
        if (vid >= mod_.values.size()) return false;
        const uint32_t t = mod_.values[vid].type_id;
        return t < mod_.types.size() && mod_.types[t].kind == AirType::Int && mod_.types[t].bits == 32;
    }
    bool constant(uint32_t vid, uint32_t& c) const {
        if (!is_i32(vid)) return false;
        const AirValue& v = mod_.values[vid];
        if (v.kind != AirValue::Const || v.ce_rec_code != 0 || !v.elems.empty() || v.is_undef) return false;
        c = v.is_null ? 0u : static_cast<uint32_t>(v.i_val);
        return true;
    }
    // x >> 2 or more, or that and'ed with something.
    bool below_2_30(uint32_t vid) const {
        uint32_t c = 0;
        if (constant(vid, c)) return c < (1u << 30);
        const AirInst* d = def(vid);
        if (d == nullptr || d->rec_code != 2 /* BINOP */ || d->args.size() < 2 || !is_i32(vid)) return false;
        if (d->op_kind == 8 /* lshr */) return constant(d->args[1], c) && c >= 2 && c < 32;
        if (d->op_kind == 10 /* and */) return below_2_30(d->args[0]) || (constant(d->args[1], c) && c < (1u << 30));
        return false;
    }
    // How many low bits of an i32 are surely 0.
    uint32_t zeros(uint32_t vid, int depth) {
        if (vid >= zeros_.size()) return 0;
        if (zeros_[vid] == kUnknown) zeros_[vid] = static_cast<uint8_t>(work_out_zeros(vid, depth));
        return zeros_[vid];
    }
    uint32_t work_out_zeros(uint32_t vid, int depth) {
        uint32_t c = 0;
        if (constant(vid, c)) return c == 0 ? 32u : static_cast<uint32_t>(std::countr_zero(c));
        const AirInst* d = def(vid);
        if (depth > kDeep || d == nullptr || d->rec_code != 2 /* BINOP */ || d->args.size() < 2) return 0;
        switch (d->op_kind) {
            case 0: case 1: case 11: case 12: return std::min(zeros(d->args[0], depth + 1), zeros(d->args[1], depth + 1));
            case 2: return std::min(32u, zeros(d->args[0], depth + 1) + zeros(d->args[1], depth + 1));
            case 10: return std::max(zeros(d->args[0], depth + 1), zeros(d->args[1], depth + 1));
            case 7: return constant(d->args[1], c) && c < 32 ? std::min(32u, zeros(d->args[0], depth + 1) + c) : 0;
            case 8: {
                const uint32_t z = zeros(d->args[0], depth + 1);
                return constant(d->args[1], c) && c < 32 && z >= c ? (z == 32 ? 32u : z - c) : 0;
            }
            default: return 0;
        }
    }
    // The word number as `base` and a constant `at` counted from it, exactly (modulo 2^32, and for a base in bytes modulo 2^30
    // words, as in the shader).
    bool split(uint32_t vid, uint32_t& base, bool& bytes, uint32_t& at) {
        constexpr uint32_t kMost = 1u << 14;  // words; a field further away is left alone
        bytes = false;
        at = 0;
        bool added = false;  // in words, with a possible carry: (x >> 2) + 1 is not (x + 4) >> 2 at the top of the range
        for (int step = 0; step < 12; ++step) {
            const AirInst* d = def(vid);
            uint32_t c = 0;
            if (d == nullptr || d->rec_code != 2 /* BINOP */ || d->args.size() < 2 || !is_i32(vid) || !constant(d->args[1], c)) break;
            const uint32_t from = d->args[0];
            if (d->op_kind == 10 /* and */ && !bytes && c == 0x3FFFFFFFu && below_2_30(from)) {
                vid = from;
            } else if (d->op_kind == 8 /* lshr */ && !bytes && !added && c == 2) {
                bytes = true;
                vid = from;
            } else if ((d->op_kind == 0 /* add */ || (d->op_kind == 11 /* or */ && static_cast<uint32_t>(std::bit_width(c)) <= zeros(from, 0))) &&
                       c < kMost * 4 && (!bytes || (c & 3u) == 0)) {
                if (d->op_kind == 0 && !bytes) added = true;
                at += bytes ? c / 4 : c;
                vid = from;
            } else {
                break;
            }
        }
        base = vid;
        uint32_t c = 0;
        return at < kMost && !constant(vid, c);
    }
    // The greatest common divisor of the constant factors of a sum's terms, 1 = none known. Of a term without one: the power
    // of two its low zero bits make (an offset kept in units of 16 bytes: (x << 4) & 0xFFFF0).
    uint32_t factor(uint32_t vid, int depth) {
        uint32_t c = 0;
        if (constant(vid, c)) return c;  // 0: any number divides it
        if (vid >= factor_.size()) return 1;
        if (factor_[vid] == 0) factor_[vid] = work_out_factor(vid, depth);
        return factor_[vid];
    }
    uint32_t work_out_factor(uint32_t vid, int depth) {
        uint32_t c = 0;
        const uint32_t bits = 1u << std::min(zeros(vid, depth), 15u);
        const AirInst* d = def(vid);
        if (depth > kDeep || d == nullptr || d->rec_code != 2 /* BINOP */ || d->args.size() < 2) return bits;
        const uint32_t a = d->args[0], b = d->args[1];
        uint64_t f = 0;
        if (d->op_kind == 0 /* add */) {
            return std::gcd(factor(a, depth + 1), factor(b, depth + 1));
        } else if (d->op_kind == 2 /* mul */ && (constant(b, c) || constant(a, c))) {
            f = uint64_t{factor(constant(b, c) ? a : b, depth + 1)} * c;
        } else if (d->op_kind == 7 /* shl */ && constant(b, c) && c <= 15) {
            f = uint64_t{factor(a, depth + 1)} << c;
        }
        return f != 0 && f < (1u << 16) ? static_cast<uint32_t>(f) : bits;
    }
    uint32_t same(uint32_t vid, int depth) {
        if (vid >= same_.size()) return vid;
        if (same_[vid] != UINT32_MAX) return same_[vid];
        const AirInst* d = def(vid);
        uint32_t r = vid;
        if (d != nullptr && depth < kDeep && (d->rec_code == 2 /* BINOP */ || d->rec_code == 3 /* CAST */) && !d->args.empty()) {
            if (d->rec_code == 3 && d->op_kind == 11 /* bitcast */ && is_pointer(vid) && is_pointer(d->args[0])) {
                r = same(d->args[0], depth + 1);
            } else {
                std::vector<uint32_t> key{d->rec_code, d->op_kind, mod_.values[vid].type_id};
                for (const uint32_t a : d->args) key.push_back(same(a, depth + 1));
                r = made_.emplace(std::move(key), vid).first->second;
            }
        }
        return same_[vid] = r;
    }
    bool is_pointer(uint32_t vid) const {
        if (vid >= mod_.values.size()) return false;
        const uint32_t t = mod_.values[vid].type_id;
        return t < mod_.types.size() && mod_.types[t].kind == AirType::Pointer;
    }
};

}  // namespace machlator::gfx::metal::air
