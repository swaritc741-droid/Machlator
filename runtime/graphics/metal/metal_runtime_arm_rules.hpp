// Two mistakes of the shader compiler in Arm's own driver, met by a change of the translated shader that gives the same results
// (SPIR-V in, SPIR-V out). Which versions have them: vk::ArmDriverFixes. Nothing here knows of Vulkan or of the runtime, so it is
// tested on the PC.
//
// 1. and / or / xor / not / shifts of an integer VECTOR whose operand was put together of parts, turned round or is made of
//    constants come out wrong (Arm 3843237). scalar_bit_ops() does each lane by itself. RE Village has one in 466 of its 581
//    shaders, most of them the test "is this colour a number": (bits & 0x7fffffff) of three lanes at once.
// 2. min, max or clamp with a limit of zero, of a value picked from constants while the shader runs, becomes the other of the
//    two (Arm 3779215). fold_zero_limits() works the limit out here, for each of the constants: max(c ? -1.0 : 2.0, 0.0) is
//    c ? 0.0 : 2.0. A value read from a table of constants is left as it is.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace machlator::gfx::metal::arm_rules {

namespace detail {
enum Op : uint32_t {
    kOpExtInstImport = 11,
    kOpExtInst = 12,
    kOpTypeInt = 21,
    kOpTypeFloat = 22,
    kOpTypeVector = 23,
    kOpConstant = 43,
    kOpConstantComposite = 44,
    kOpConstantNull = 46,
    kOpFunction = 54,
    kOpCompositeConstruct = 80,
    kOpCompositeExtract = 81,
    kOpCopyObject = 83,
    kOpSelect = 169,
    kOpShiftRightLogical = 194,
    kOpNot = 200,
    kOpPhi = 245,
};
constexpr uint32_t kMagic = 0x07230203u;
inline uint32_t head(uint32_t op, uint32_t count) { return (count << 16) | op; }
inline void put(std::vector<uint32_t>& out, uint32_t op, std::initializer_list<uint32_t> operands) {
    out.push_back(head(op, static_cast<uint32_t>(operands.size()) + 1));
    out.insert(out.end(), operands);
}
// Every instruction whole: the only thing the two functions take for granted.
inline bool well_formed(const std::vector<uint32_t>& w) {
    if (w.size() < 5 || w[0] != kMagic) return false;
    for (size_t i = 5; i < w.size();) {
        const uint32_t count = w[i] >> 16;
        if (count == 0 || count > w.size() - i) return false;
        i += count;
    }
    return true;
}
}  // namespace detail

// How many operations were taken apart. `w` is changed only when there are any.
inline uint32_t scalar_bit_ops(std::vector<uint32_t>& w) {
    using namespace detail;
    if (!well_formed(w)) return 0;
    struct Vec {
        uint32_t lane = 0, lanes = 0;  // type of one, number
    };
    std::unordered_map<uint32_t, bool> ints;       // integer types
    std::unordered_map<uint32_t, Vec> vectors;     // vectors of them
    std::unordered_map<uint32_t, uint32_t> types;  // value -> its type, where that is one of those vectors
    std::unordered_map<uint32_t, std::vector<uint32_t>> parts;  // value -> its lanes, where they have names of their own
    uint32_t done = 0, bound = w[3];
    std::vector<uint32_t> out;
    size_t copied = 0;  // up to here `w` is in `out`; `out` stays empty until the first one is found
    for (size_t i = 5; i < w.size(); i += w[i] >> 16) {
        const uint32_t count = w[i] >> 16, op = w[i] & 0xffffu;
        if (op == kOpTypeInt && count == 4) {
            ints[w[i + 1]] = true;
            continue;
        }
        if (op == kOpTypeVector && count == 4) {
            if (ints.count(w[i + 2])) vectors[w[i + 1]] = {w[i + 2], w[i + 3]};
            continue;
        }
        // Names and decorations stand in front of the types: no word here is taken for a type that is not one.
        if (count < 3) continue;
        const auto v = vectors.find(w[i + 1]);
        if (v == vectors.end()) continue;
        const Vec vec = v->second;
        const uint32_t type = w[i + 1], result = w[i + 2];
        types[result] = type;
        if ((op == kOpConstantComposite || op == kOpCompositeConstruct) && count - 3 == vec.lanes) {
            parts[result].assign(w.begin() + static_cast<ptrdiff_t>(i) + 3, w.begin() + static_cast<ptrdiff_t>(i + count));
        }
        if (op < kOpShiftRightLogical || op > kOpNot) continue;
        const uint32_t operands = count - 3;
        bool known = operands == (op == kOpNot ? 1u : 2u);
        for (uint32_t k = 0; known && k < operands; ++k) known = types.count(w[i + 3 + k]) != 0;
        if (!known) continue;
        out.insert(out.end(), w.begin() + static_cast<ptrdiff_t>(copied), w.begin() + static_cast<ptrdiff_t>(i));
        copied = i + count;
        ++done;
        const auto lane_of = [&](uint32_t value, uint32_t lane) {
            if (const auto p = parts.find(value); p != parts.end()) return p->second[lane];
            const uint32_t id = bound++;
            put(out, kOpCompositeExtract, {vectors[types[value]].lane, id, value, lane});
            return id;
        };
        std::vector<uint32_t> lanes(vec.lanes);
        for (uint32_t l = 0; l < vec.lanes; ++l) {
            const uint32_t a = lane_of(w[i + 3], l), b = operands == 2 ? lane_of(w[i + 4], l) : 0;
            lanes[l] = bound++;
            if (operands == 2) put(out, op, {vec.lane, lanes[l], a, b});
            else put(out, op, {vec.lane, lanes[l], a});
        }
        out.push_back(head(kOpCompositeConstruct, 3 + vec.lanes));
        out.insert(out.end(), {type, result});
        out.insert(out.end(), lanes.begin(), lanes.end());
        parts[result] = std::move(lanes);
    }
    if (!done) return 0;
    out.insert(out.end(), w.begin() + static_cast<ptrdiff_t>(copied), w.end());
    out[3] = bound;
    w.swap(out);
    return done;
}

// How many limits were worked out. `w` is changed only when there are any.
inline uint32_t fold_zero_limits(std::vector<uint32_t>& w) {
    using namespace detail;
    if (!well_formed(w)) return 0;
    struct Type {
        bool floating = false;
        uint32_t width = 0;       // 0: not a type handled here
        uint32_t lane = 0, lanes = 1;
    };
    std::unordered_map<uint32_t, Type> types;
    std::unordered_map<uint32_t, size_t> defs;  // constants, OpSelect, OpPhi -> where they are
    uint32_t glsl = 0;
    size_t first_function = 0;
    const auto width_ok = [](uint32_t bits) { return bits == 8 || bits == 16 || bits == 32; };
    for (size_t i = 5; i < w.size(); i += w[i] >> 16) {
        const uint32_t count = w[i] >> 16, op = w[i] & 0xffffu;
        if (op == kOpExtInstImport && count == 6 && std::memcmp(&w[i + 2], "GLSL.std.450", 13) == 0) glsl = w[i + 1];
        if (op == kOpTypeInt && count == 4 && width_ok(w[i + 2])) types[w[i + 1]] = {false, w[i + 2], w[i + 1], 1};
        if (op == kOpTypeFloat && count == 3 && width_ok(w[i + 2])) types[w[i + 1]] = {true, w[i + 2], w[i + 1], 1};
        if (op == kOpTypeVector) {
            if (const auto t = types.find(w[i + 2]); t != types.end()) types[w[i + 1]] = {t->second.floating, t->second.width, w[i + 2], w[i + 3]};
        }
        if (op == kOpFunction && !first_function) first_function = i;
        if ((op >= kOpConstant && op <= kOpConstantComposite) || op == kOpConstantNull || op == kOpSelect || op == kOpPhi) defs[w[i + 2]] = i;
    }
    if (!glsl || !first_function) return 0;
    const auto op_at = [&](size_t i) { return w[i] & 0xffffu; };
    // The number a scalar constant is, as a double: exact for 32 bits and fewer.
    const auto value_of = [&](uint32_t id, bool as_signed, double& v) {
        const auto d = defs.find(id);
        if (d == defs.end()) return false;
        const size_t i = d->second;
        const auto t = types.find(w[i + 1]);
        if (t == types.end() || t->second.lanes != 1) return false;
        if (op_at(i) == kOpConstantNull) {
            v = 0;
            return true;
        }
        if (op_at(i) != kOpConstant || (w[i] >> 16) != 4) return false;
        const uint32_t bits = w[i + 3], width = t->second.width;
        if (t->second.floating) {
            if (width == 32) {
                float f = 0;
                std::memcpy(&f, &bits, 4);
                v = f;
                return true;
            }
            if (width != 16) return false;
            const uint32_t e = bits >> 10 & 31, m = bits & 1023;
            double x = e == 0 ? m / 16777216.0 : (1024 + m) / 1024.0;
            for (uint32_t k = e; e != 0 && k > 15; --k) x *= 2;
            for (uint32_t k = e; e != 0 && k < 15; ++k) x /= 2;
            if (e == 31) return false;  // infinite or no number
            v = bits & 0x8000 ? -x : x;
            return true;
        }
        const uint32_t kept = width == 32 ? bits : bits & ((1u << width) - 1);
        v = kept;
        if (as_signed && (kept >> (width - 1) & 1)) v = static_cast<double>(kept) - (width == 32 ? 4294967296.0 : static_cast<double>(1u << width));
        return true;
    };
    uint32_t bound = w[3], done = 0;
    std::vector<uint32_t> constants;  // new ones, in front of the first function
    // Lane `lane` of a constant and its number; 0 = cannot be said, kNameless = the zero of a vector of zeros.
    constexpr uint32_t kNameless = ~0u;
    const auto lane_id = [&](uint32_t id, uint32_t lane, bool as_signed, double& v) -> uint32_t {
        const size_t i = defs.at(id);
        uint32_t at = id;
        if (op_at(i) == kOpConstantComposite) {
            at = 3 + lane < (w[i] >> 16) ? w[i + 3 + lane] : 0;
        } else if (const auto t = types.find(w[i + 1]); t == types.end()) {
            return 0;
        } else if (t->second.lanes != 1) {
            v = 0;
            return op_at(i) == kOpConstantNull ? kNameless : 0;
        }
        return at && value_of(at, as_signed, v) && v == v ? at : 0;
    };
    const auto is_constant = [&](uint32_t id) {
        const auto d = defs.find(id);
        return d != defs.end() && op_at(d->second) != kOpSelect && op_at(d->second) != kOpPhi;
    };
    struct Limit {
        uint32_t lo = 0, hi = 0;  // constants, 0 = none
        bool as_signed = false;
    };
    // The constant a limited constant is; 0 = cannot be said. Of a scalar it is one of the constants that are there.
    const auto limited = [&](uint32_t id, const Limit& l) -> uint32_t {
        const size_t i = defs.at(id);
        const uint32_t type = w[i + 1], lanes = types.at(type).lanes;
        std::vector<uint32_t> picked(lanes);
        for (uint32_t k = 0; k < lanes; ++k) {
            double v = 0;
            uint32_t at = lane_id(id, k, l.as_signed, v);
            if (!at) return 0;
            for (const bool low : {true, false}) {
                const uint32_t limit = low ? l.lo : l.hi;
                if (!limit) continue;
                double t = 0;
                const uint32_t to = lane_id(limit, k, l.as_signed, t);
                if (!to) return 0;
                if (low ? v < t : v > t) {
                    v = t;
                    at = to;
                }
            }
            picked[k] = at;
        }
        if (lanes != 1) {
            uint32_t zero = 0;
            for (uint32_t& at : picked) {
                if (at != kNameless) continue;
                if (!zero) put(constants, kOpConstantNull, {types.at(type).lane, zero = bound++});
                at = zero;
            }
        }
        if (lanes == 1) return picked[0];
        const uint32_t made = bound++;
        constants.push_back(head(kOpConstantComposite, 3 + lanes));
        constants.insert(constants.end(), {type, made});
        constants.insert(constants.end(), picked.begin(), picked.end());
        return made;
    };
    struct Choice {
        uint32_t id = 0;             // the new value
        std::vector<uint32_t> here;  // instructions for the place of the limit
        std::vector<std::pair<size_t, std::vector<uint32_t>>> phis;  // and for behind an OpPhi
    };
    // `id` (an OpSelect or OpPhi between constants, or between more of such) with the limit worked into its constants.
    const auto choose = [&](auto&& self, uint32_t id, uint32_t type, const Limit& l, Choice& c, int depth) -> uint32_t {
        const auto d = defs.find(id);
        if (d == defs.end() || depth > 8 || w[d->second + 1] != type) return 0;
        if (is_constant(id)) return limited(id, l);
        const size_t i = d->second;
        const uint32_t count = w[i] >> 16;
        if (op_at(i) == kOpSelect) {
            const uint32_t yes = self(self, w[i + 4], type, l, c, depth + 1);
            const uint32_t no = yes ? self(self, w[i + 5], type, l, c, depth + 1) : 0;
            if (!no) return 0;
            const uint32_t made = bound++;
            put(c.here, kOpSelect, {type, made, w[i + 3], yes, no});
            return made;
        }
        std::vector<uint32_t> phi{head(kOpPhi, count), type, bound++};
        for (uint32_t k = 3; k + 1 < count; k += 2) {
            const uint32_t v = is_constant(w[i + k]) && w[defs[w[i + k]] + 1] == type ? limited(w[i + k], l) : 0;
            if (!v) return 0;
            phi.insert(phi.end(), {v, w[i + k + 1]});
        }
        const uint32_t made = phi[2];
        c.phis.emplace_back(i, std::move(phi));
        return made;
    };
    const auto is_zero = [&](uint32_t id) {
        if (!id || !is_constant(id)) return false;
        const auto t = types.find(w[defs.at(id) + 1]);
        double v = 1;
        for (uint32_t k = 0; t != types.end() && k < t->second.lanes; ++k) {
            if (lane_id(id, k, true, v) && v == 0) return true;  // of one lane is enough
        }
        return false;
    };
    std::unordered_map<size_t, Choice> at_limit;                // where the min, max or clamp is
    std::unordered_map<size_t, std::vector<uint32_t>> at_phi;   // what goes behind an OpPhi
    for (size_t i = first_function; i < w.size(); i += w[i] >> 16) {
        const uint32_t count = w[i] >> 16;
        if (op_at(i) != kOpExtInst || count < 7 || w[i + 3] != glsl) continue;
        const uint32_t what = w[i + 4], type = w[i + 1];
        Limit l;
        uint32_t value = 0;
        const bool is_min = what == 37 || what == 38 || what == 39 || what == 79, is_max = what == 40 || what == 41 || what == 42 || what == 80;
        if (is_min || is_max) {
            const uint32_t a = w[i + 5], b = w[i + 6];
            if (is_constant(a) == is_constant(b)) continue;
            value = is_constant(a) ? b : a;
            (is_max ? l.lo : l.hi) = is_constant(a) ? a : b;
        } else if ((what == 43 || what == 44 || what == 45 || what == 81) && count == 8) {
            value = w[i + 5];
            l.lo = w[i + 6];
            l.hi = w[i + 7];
            if (is_constant(value) || !is_constant(l.lo) || !is_constant(l.hi)) continue;
        } else {
            continue;
        }
        l.as_signed = what == 39 || what == 42 || what == 45;
        if ((!is_zero(l.lo) && !is_zero(l.hi)) || !types.count(type)) continue;
        bool same = true;  // of integers with and without a sign the types may differ
        for (const uint32_t limit : {l.lo, l.hi}) same = same && (!limit || w[defs.at(limit) + 1] == type);
        if (!same) continue;
        Choice c;
        const uint32_t bound_before = bound;
        const size_t constants_before = constants.size();
        c.id = choose(choose, value, type, l, c, 0);
        if (!c.id) {
            bound = bound_before;
            constants.resize(constants_before);
            continue;
        }
        for (auto& [at, words] : c.phis) at_phi[at].insert(at_phi[at].end(), words.begin(), words.end());
        at_limit[i] = std::move(c);
        ++done;
    }
    if (!done) return 0;
    std::vector<uint32_t> out;
    out.reserve(w.size() + constants.size() + done * 16);
    out.insert(out.end(), w.begin(), w.begin() + 5);
    for (size_t i = 5; i < w.size(); i += w[i] >> 16) {
        if (i == first_function) out.insert(out.end(), constants.begin(), constants.end());
        if (const auto l = at_limit.find(i); l != at_limit.end()) {
            out.insert(out.end(), l->second.here.begin(), l->second.here.end());
            put(out, kOpCopyObject, {w[i + 1], w[i + 2], l->second.id});
            continue;
        }
        out.insert(out.end(), w.begin() + static_cast<ptrdiff_t>(i), w.begin() + static_cast<ptrdiff_t>(i + (w[i] >> 16)));
        if (const auto p = at_phi.find(i); p != at_phi.end()) out.insert(out.end(), p->second.begin(), p->second.end());
    }
    out[3] = bound;
    w.swap(out);
    return done;
}

// For the names of files that belong to modules changed so ("arm1bz"); "" = nothing is changed.
inline std::string form(bool scalar_bits, bool zero_limits) {
    if (!scalar_bits && !zero_limits) return {};
    return std::string("arm1") + (scalar_bits ? "b" : "") + (zero_limits ? "z" : "");
}

}  // namespace machlator::gfx::metal::arm_rules
