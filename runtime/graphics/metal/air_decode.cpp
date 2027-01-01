// AIR bitcode decoder: LLVM bitstream -> AirModule (air_module.hpp).
// Split out of air_to_spirv.cpp in 0.1.231 (docs/runtime-audit.md, phase 5, S16).

#include "air_module.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "../../core/logger.hpp"

namespace machlator::gfx::metal::air {

namespace {

uint64_t decode_signed_vbr(uint64_t v) {
    if (v & 1ULL) {
        uint64_t mag = v >> 1;
        return (mag == 0) ? (1ULL << 63) : static_cast<uint64_t>(-static_cast<int64_t>(mag));
    }
    return v >> 1;
}

std::string read_strtab(const std::string& st, uint64_t off, uint64_t len) {
    if (off > st.size() || len > st.size() - off) return {};  // a damaged file may give any two numbers
    return st.substr(static_cast<size_t>(off), static_cast<size_t>(len));
}

// Whether types and constants are made of others to a sensible depth. In a damaged file one may be a part of itself, and what
// goes through the parts of a type never came back. A pointer to a type is not made of it.
template <typename Parts>
bool parts_end(size_t count, const Parts& parts_of) {
    constexpr size_t kDeepest = 200;
    enum : uint8_t { kNew, kOpen, kDone };
    std::vector<uint8_t> state(count, kNew);
    std::vector<std::pair<uint32_t, size_t>> open;  // what is being gone through, and its next part
    for (uint32_t i = 0; i < count; ++i) {
        const std::vector<uint32_t>* first = state[i] == kNew ? parts_of(i) : nullptr;
        if (!first || first->empty()) continue;
        state[i] = kOpen;
        open.assign(1, {i, 0});
        while (!open.empty()) {
            const uint32_t at = open.back().first;
            const std::vector<uint32_t>* parts = parts_of(at);
            if (!parts || open.back().second >= parts->size()) {
                state[at] = kDone;
                open.pop_back();
                continue;
            }
            const uint32_t part = (*parts)[open.back().second++];
            if (part >= count || state[part] == kDone) continue;
            if (state[part] == kOpen || open.size() >= kDeepest) return false;
            state[part] = kOpen;
            open.emplace_back(part, 0);
        }
    }
    return true;
}

bool types_and_constants_end(const AirModule& mod) {
    return parts_end(mod.types.size(), [&](uint32_t i) {
               const AirType& t = mod.types[i];
               return t.kind == AirType::Struct || t.kind == AirType::Array || t.kind == AirType::Vector ? &t.elems : nullptr;
           }) &&
           parts_end(mod.values.size(), [&](uint32_t i) { return mod.values[i].kind == AirValue::Const ? &mod.values[i].elems : nullptr; });
}

// Every block number the code names is one the function declares, and there are no more blocks than instructions (each ends in
// one). The passes that move blocks about go by these numbers; a file with a wrong one made them write past their tables, and
// one that declares four billion blocks filled the memory.
bool blocks_in_range(const AirModule& mod) {
    const uint32_t n = mod.num_bbs;
    if (n > mod.insts.size()) return false;
    for (const AirInst& in : mod.insts) {
        if (in.bb_idx >= n) return false;
        for (size_t k = 0; k < in.args.size(); ++k) {
            const bool only_target = in.rec_code == 11 /* BR */ && in.args.size() == 1;
            if ((only_target || in.names_block(k)) && in.args[k] >= n) return false;
        }
        for (const auto& c : in.switch_cases) {
            if (c.second >= n) return false;
        }
        for (const auto& p : in.phi_incoming) {
            if (p.second >= n) return false;
        }
    }
    return true;
}

// Relative operand id as LLVM's writer emits it: (InstID - ValID) in 32-bit unsigned arithmetic, so a forward
// reference (ValID >= InstID) wraps around (BitcodeReader: ValNo = InstNum - (unsigned)Record[Slot]).
uint32_t resolve_rel_id(uint32_t cur_id, uint64_t rel_op) {
    return cur_id - static_cast<uint32_t>(rel_op);
}

// ---- function constants and the static initializer ----

struct ScalarKind {
    bool ok = false;
    bool is_float = false;
    uint32_t bits = 0;
};

ScalarKind scalar_kind(const AirModule& m, uint32_t tid) {
    ScalarKind k;
    if (tid >= m.types.size()) return k;
    const AirType& t = m.types[tid];
    if (t.kind == AirType::Int) k = {true, false, std::max<uint32_t>(t.bits, 1)};
    else if (t.kind == AirType::Bool) k = {true, false, 1};
    else if (t.kind == AirType::Float) k = {true, true, 32};
    else if (t.kind == AirType::Half) k = {true, true, 16};
    return k;
}

uint64_t mask_bits(uint64_t v, uint32_t bits) {
    return bits >= 64 ? v : (v & ((1ULL << bits) - 1));
}

int64_t sext_bits(uint64_t v, uint32_t bits) {
    if (bits >= 64 || bits == 0) return static_cast<int64_t>(v);
    const unsigned sh = 64u - bits;
    return static_cast<int64_t>(v << sh) >> sh;
}

uint16_t f32_to_f16_bits(float f) {
    uint32_t x = 0;
    std::memcpy(&x, &f, 4);
    const uint32_t sign = (x >> 16) & 0x8000u;
    const int32_t e = static_cast<int32_t>((x >> 23) & 0xFF) - 127 + 15;
    uint32_t m = x & 0x7FFFFFu;
    if (((x >> 23) & 0xFF) == 0xFF) return static_cast<uint16_t>(sign | 0x7C00u | (m ? 0x200u : 0u));
    if (e >= 31) return static_cast<uint16_t>(sign | 0x7C00u);
    if (e <= 0) {
        if (e < -10) return static_cast<uint16_t>(sign);
        m |= 0x800000u;
        const uint32_t shift = static_cast<uint32_t>(14 - e);
        uint32_t h = m >> shift;
        if ((m >> (shift - 1)) & 1u) ++h;
        return static_cast<uint16_t>(sign | h);
    }
    uint32_t h = (static_cast<uint32_t>(e) << 10) | (m >> 13);
    if (m & 0x1000u) ++h;  // round half up (enough for constants)
    return static_cast<uint16_t>(sign | h);
}

float f16_bits_to_f32(uint16_t h) {
    const uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
    float v = 0.0f;
    if (e == 0) v = std::ldexp(static_cast<float>(m), -24);
    else if (e == 31) v = m ? std::numeric_limits<float>::quiet_NaN() : std::numeric_limits<float>::infinity();
    else v = std::ldexp(static_cast<float>(m | 1024), static_cast<int>(e) - 25);
    return s ? -v : v;
}

double bits_to_double(uint64_t bits, const ScalarKind& k) {
    if (k.bits == 16) return f16_bits_to_f32(static_cast<uint16_t>(bits));
    return widen_float(static_cast<uint32_t>(bits));
}

uint64_t double_to_bits(double d, const ScalarKind& k) {
    if (k.bits == 16) return f32_to_f16_bits(static_cast<float>(d));
    return narrow_double(d);
}

// The specialised values (or 0) of the function constants listed in !air.function_constants become the initializers
// of their globals; fc_defined records which have one (air.is_function_constant_defined).
void apply_function_constants(AirModule& mod, const std::string& fn_name) {
    const auto it = mod.named_md.find("air.function_constants");
    if (it == mod.named_md.end()) return;
    auto md = [&](uint32_t one_based) -> const AirMdNode* {
        return one_based == 0 || one_based > mod.md_nodes.size() ? nullptr : &mod.md_nodes[one_based - 1];
    };
    for (uint32_t node0 : it->second) {  // NAMED_NODE: 0-based ids
        if (node0 >= mod.md_nodes.size()) continue;
        const AirMdNode& n = mod.md_nodes[node0];
        const AirMdNode* g = n.elems.size() >= 4 ? md(n.elems[0]) : nullptr;
        if (!g || !g->is_val || g->val_idx >= mod.values.size() || mod.values[g->val_idx].kind != AirValue::Global) {
            MLR_LOGW("AIR2SPV", "%s: !air.function_constants entry %u is not {global, type, name, index}: skipped",
                     fn_name.c_str(), node0);
            continue;
        }
        const AirMdNode* ty = md(n.elems[1]);
        const AirMdNode* nm = md(n.elems[2]);
        const AirMdNode* ix = md(n.elems[3]);
        uint32_t index = UINT32_MAX;
        if (ix && ix->is_val && ix->val_idx < mod.values.size()) index = static_cast<uint32_t>(mod.values[ix->val_idx].u_val);
        const std::string name = nm ? nm->str : std::string();
        const uint32_t gid = g->val_idx;
        const uint32_t tid = mod.values[gid].type_id;
        uint32_t comps = 1, etid = tid;
        if (tid < mod.types.size() && mod.types[tid].kind == AirType::Vector && !mod.types[tid].elems.empty()) {
            comps = mod.types[tid].count;
            etid = mod.types[tid].elems[0];
        }
        const ScalarKind k = scalar_kind(mod, etid);
        if (!k.ok) {
            MLR_LOGW("AIR2SPV", "%s: function constant %s (index %u, %s) has a type the translator does not specialise: "
                     "left undefined", fn_name.c_str(), name.c_str(), index, ty ? ty->str.c_str() : "?");
            mod.fc_globals.insert(gid);
            continue;
        }
        const FunctionConstantValue* v = find_function_constant(mod.fc_values, index, name);
        std::vector<uint64_t> words(comps, 0);
        if (v) {
            for (uint32_t c = 0; c < comps; ++c) {
                bool is_f = false;
                double f = 0;
                int64_t i = 0;
                if (!function_constant_component(*v, c, is_f, f, i)) continue;
                if (k.bits == 1) words[c] = (is_f ? f != 0.0 : i != 0) ? 1 : 0;
                else if (k.is_float) words[c] = double_to_bits(is_f ? f : static_cast<double>(i), k);
                else words[c] = mask_bits(static_cast<uint64_t>(is_f ? static_cast<int64_t>(f) : i), k.bits);
            }
            if (function_constant_components(v->type) != comps) {
                MLR_LOGW("AIR2SPV", "%s: function constant %s (index %u) is %s, the value given has MTLDataType %u",
                         fn_name.c_str(), name.c_str(), index, ty ? ty->str.c_str() : "?", v->type);
            }
            mod.fc_defined.insert(gid);
        }
        mod.fc_globals.insert(gid);
        mod.global_init_words[gid] = std::move(words);
    }
}

// One value in words: what it is and its type, for a store the initializer cannot evaluate and for the trace below.
std::string describe_value(const AirModule& mod, uint32_t id) {
    if (id >= mod.values.size()) return "?";
    const AirValue& v = mod.values[id];
    const char* kind = v.kind == AirValue::Global  ? "global"
                       : v.kind == AirValue::Param ? "param"
                       : v.kind == AirValue::Inst  ? "instruction"
                                                   : "const";
    std::string ty = "?";
    if (v.type_id < mod.types.size()) {
        const AirType& t = mod.types[v.type_id];
        ty = std::to_string(static_cast<int>(t.kind));
        if (t.kind == AirType::Pointer && t.pointee < mod.types.size())
            ty = "ptr to " + std::to_string(static_cast<int>(mod.types[t.pointee].kind));
    }
    char buf[112];
    std::snprintf(buf, sizeof buf, "%s (type %s, const expr %d, %zu elems)", kind, ty.c_str(),
                  static_cast<int>(v.ce_rec_code), v.elems.size());
    return buf;
}

// A store the static initializer does not evaluate yet, in words: what the destination and the value are (an element
// of an array global is an instruction, `getelementptr @table, 0, i`). Logged once per shader, so the support for
// the next shape is written from what the game actually emits, not from a guess.
std::string store_shape(const AirModule& mod, uint32_t dst_id, uint32_t val_id) {
    return "a store to " + describe_value(mod, dst_id) + " of " + describe_value(mod, val_id);
}

// MACHLATOR_AIR_STATIC_INIT_TRACE=1: the instruction stream of the first static initializers that could not be
// evaluated (record code, operation, explicit type and arguments, each argument described), so the shapes a game uses
// are known before the interpreter grows support for them. 8 modules, 80 instructions each.
bool static_init_trace_enabled() {
    static const bool on = [] {
        const char* v = std::getenv("MACHLATOR_AIR_STATIC_INIT_TRACE");
        return v && *v && std::strcmp(v, "0") != 0;
    }();
    return on;
}

void trace_static_init(const AirModule& mod, const std::vector<AirInst>& insts, const std::vector<AirValue>& locals,
                       uint32_t base, const std::string& why) {
    static std::atomic<int> s_traced{0};
    if (s_traced.fetch_add(1) >= 8) return;
    MLR_LOGW("AIRTRACE", "static init not run (%s): %zu instruction(s), %zu value(s), base %u", why.c_str(), insts.size(),
             locals.size(), base);
    int n = 0;
    for (const AirInst& in : insts) {
        if (++n > 80) {
            MLR_LOGW("AIRTRACE", "  ... (%zu more)", insts.size() - 80);
            break;
        }
        std::string args;
        for (uint32_t a : in.args) {
            if (!args.empty()) args += ", ";
            std::string d;
            if (a >= base && a - base < locals.size()) {
                const AirValue& lv = locals[a - base];
                d = "value #" + std::to_string(a - base) + " (type " + std::to_string(lv.type_id) + ")";
            } else {
                d = describe_value(mod, a);
            }
            args += std::to_string(a) + "(" + d + ")";
        }
        MLR_LOGW("AIRTRACE", "  rec %d op %d val %d type %d args %zu: %s", static_cast<int>(in.rec_code),
                 static_cast<int>(in.op_kind), static_cast<int>(in.val_idx), static_cast<int>(in.explicit_type),
                 in.args.size(), args.c_str());
    }
}

// Evaluates the static initializer (straight-line scalar code: loads of globals, air.is_function_constant_defined,
// integer / float arithmetic, compares, casts, selects, stores to globals). Its stores become the globals'
// initializers. Anything else leaves every global as declared (logged).
void run_static_init(AirModule& mod, const std::string& fn_name, const std::vector<AirInst>& insts,
                     const std::vector<AirValue>& locals, uint32_t base) {
    struct Val {
        bool ok = false;
        uint64_t bits = 0;
        uint32_t global = ~0u;
    };
    std::vector<Val> lv(locals.size());
    auto type_of = [&](uint32_t id) -> uint32_t {
        if (id < base) return id < mod.values.size() ? mod.values[id].type_id : ~0u;
        return id - base < locals.size() ? locals[id - base].type_id : ~0u;
    };
    auto get = [&](uint32_t id, Val& out) -> bool {
        out = Val{};
        // A pointer cast constant expression around a global (typed-pointer AIR: `bitcast (i32 addrspace(2)* @fc to
        // i8 addrspace(2)*)`, the argument of air.is_function_constant_defined) stands for the global.
        for (int depth = 0; depth < 4; ++depth) {
            const AirValue* cv = id < base ? (id < mod.values.size() ? &mod.values[id] : nullptr)
                                           : (id - base < locals.size() ? &locals[id - base] : nullptr);
            if (!cv || cv->kind != AirValue::Const || cv->ce_rec_code != 11 /* CE_CAST */ || cv->elems.size() != 1) break;
            id = cv->elems[0];
        }
        if (id >= base) {
            if (id - base < lv.size() && lv[id - base].ok) {
                out = lv[id - base];
                return true;
            }
            if (id - base >= locals.size()) return false;
            const AirValue& v = locals[id - base];
            if (v.kind != AirValue::Const || v.ce_rec_code != 0 || !v.elems.empty() || !v.data_words.empty())
                return false;
            const ScalarKind k = scalar_kind(mod, v.type_id);
            if (!k.ok) return false;
            out.ok = true;
            if (v.is_null || v.is_undef) return true;
            out.bits = k.is_float && k.bits == 32 ? double_to_bits(v.f_val, k) : mask_bits(v.u_val, k.bits);
            return true;
        }
        if (id >= mod.values.size()) return false;
        const AirValue& v = mod.values[id];
        if (v.kind == AirValue::Global) {
            out.ok = true;
            out.global = id;
            return true;
        }
        if (v.kind != AirValue::Const || v.ce_rec_code != 0 || !v.elems.empty() || !v.data_words.empty()) return false;
        const ScalarKind k = scalar_kind(mod, v.type_id);
        if (!k.ok) return false;
        out.ok = true;
        if (v.is_null || v.is_undef) return true;
        out.bits = k.is_float && k.bits == 32 ? double_to_bits(v.f_val, k) : mask_bits(v.u_val, k.bits);
        return true;
    };
    // Current value of a scalar global: a store earlier in the initializer, a function constant, or its initializer.
    std::unordered_map<uint32_t, uint64_t> stores;
    auto load_global = [&](uint32_t g, Val& out) -> bool {
        if (auto s = stores.find(g); s != stores.end()) {
            out.bits = s->second;
        } else if (auto w = mod.global_init_words.find(g); w != mod.global_init_words.end() && w->second.size() == 1) {
            out.bits = w->second[0];
        } else {
            const AirValue& gv = mod.values[g];
            Val init;
            if (gv.init_id == 0 || !get(gv.init_id - 1, init)) return false;
            out.bits = init.bits;
        }
        out.ok = true;
        out.global = ~0u;
        return true;
    };
    std::string why;
    int skipped_stores = 0;  // stores through pointers the evaluator does not resolve (see the STORE case)
    int elem_stores = 0;     // element-level stores into aggregate globals via constant GEP
    auto value_of = [&](uint32_t id) -> const AirValue* {
        if (id < base) return id < mod.values.size() ? &mod.values[id] : nullptr;
        return id - base < locals.size() ? &locals[id - base] : nullptr;
    };
    // Resolves a constant GEP (CE_GEP=12 / CE_INBOUNDS_GEP=20, possibly wrapped in CE_CAST) rooted at a global
    // with leading index 0 into `(global_id, sub-element index path)`.
    auto resolve_global_gep = [&](uint32_t id, uint32_t& out_global, std::vector<uint32_t>& out_indices) -> bool {
        out_indices.clear();
        for (int depth = 0; depth < 4; ++depth) {
            const AirValue* cv = value_of(id);
            if (!cv || cv->kind != AirValue::Const || cv->ce_rec_code != 11 /* CE_CAST */ || cv->elems.size() != 1)
                break;
            id = cv->elems[0];
        }
        const AirValue* cv = value_of(id);
        if (!cv || cv->kind != AirValue::Const || (cv->ce_rec_code != 12 && cv->ce_rec_code != 20) ||
            cv->elems.size() < 3) {
            return false;
        }
        uint32_t base_id = cv->elems[0];
        for (int depth = 0; depth < 4; ++depth) {
            const AirValue* bv = value_of(base_id);
            if (!bv || bv->kind != AirValue::Const || bv->ce_rec_code != 11 || bv->elems.size() != 1) break;
            base_id = bv->elems[0];
        }
        if (base_id >= mod.values.size() || mod.values[base_id].kind != AirValue::Global) return false;
        // First GEP index dereferences the pointer to the global and must be 0.
        Val idx0;
        if (!get(cv->elems[1], idx0) || idx0.global != ~0u || idx0.bits != 0) return false;
        for (size_t k = 2; k < cv->elems.size(); ++k) {
            Val idx;
            if (!get(cv->elems[k], idx) || idx.global != ~0u || idx.bits > 0xFFFFu) return false;
            out_indices.push_back(static_cast<uint32_t>(idx.bits));
        }
        out_global = base_id;
        return !out_indices.empty();
    };
    // Extracts raw scalar or vector component bit patterns from a constant or evaluated value.
    auto extract_words = [&](uint32_t id, std::vector<uint64_t>& out_words) -> bool {
        out_words.clear();
        Val sv;
        if (get(id, sv) && sv.global == ~0u) {
            out_words.push_back(sv.bits);
            return true;
        }
        const AirValue* cv = value_of(id);
        if (!cv || cv->kind != AirValue::Const || cv->ce_rec_code != 0) return false;
        if (cv->type_id >= mod.types.size()) return false;
        const AirType& ct = mod.types[cv->type_id];
        if (ct.kind != AirType::Vector || ct.elems.empty()) return false;
        const ScalarKind ek = scalar_kind(mod, ct.elems[0]);
        if (!ek.ok) return false;
        if (cv->is_null || cv->is_undef) {
            out_words.assign(ct.count, 0);
            return !out_words.empty();
        }
        if (!cv->data_words.empty()) {
            out_words.reserve(cv->data_words.size());
            for (uint64_t w : cv->data_words) out_words.push_back(mask_bits(w, ek.bits));
            return out_words.size() == ct.count;
        }
        if (!cv->elems.empty()) {
            out_words.reserve(cv->elems.size());
            for (uint32_t eid : cv->elems) {
                Val ev;
                if (!get(eid, ev) || ev.global != ~0u) return false;
                out_words.push_back(ev.bits);
            }
            return out_words.size() == ct.count;
        }
        return false;
    };
    std::unordered_map<uint32_t, std::vector<AirModule::GlobalInitPatch>> patches;
    for (const AirInst& in : insts) {
        Val a, b, c, r;
        const uint32_t rt = in.val_idx != ~0u ? type_of(in.val_idx) : ~0u;
        const ScalarKind rk = scalar_kind(mod, rt);
        switch (in.rec_code) {
            case 20: /* LOAD */
                // A load that cannot be evaluated leaves its value unknown (ok = false): only a store that needs it
                // fails then. A load through a pointer the interpreter does not resolve (a local, one of the
                // initializer's parameters) reading nothing a global is made of must not discard the initializer.
                if (!in.args.empty() && get(in.args[0], a) && a.global != ~0u && rk.ok) load_global(a.global, r);
                break;
            case 24:
            case 44: /* STORE */
                if (in.args.size() < 2) {
                    why = "a store with " + std::to_string(in.args.size()) + " argument(s)";
                    break;
                }
                if (const bool got_dst = get(in.args[0], a); !got_dst || a.global == ~0u) {
                    // Check for a constant GEP into a global aggregate (e.g. Metal's static matrix/array constructors
                    // storing each column vector into a zero-initialized global like `static const float3x3`).
                    uint32_t pg = ~0u;
                    std::vector<uint32_t> pidx;
                    std::vector<uint64_t> pwords;
                    if (resolve_global_gep(in.args[0], pg, pidx) && extract_words(in.args[1], pwords)) {
                        patches[pg].push_back(AirModule::GlobalInitPatch{std::move(pidx), std::move(pwords)});
                        ++elem_stores;
                    } else {
                        // A store through a pointer the interpreter does not resolve: a local, an alloca, or one of the
                        // initializer's own parameters. Skip instead of discarding the whole initializer.
                        ++skipped_stores;
                    }
                } else if (const bool got_val = get(in.args[1], b); !got_val) {
                    why = "a store to " + describe_value(mod, in.args[0]) + " of " +
                          describe_value(mod, in.args[1]) + " (value: no value)";
                } else if (a.global != ~0u && b.global != ~0u &&
                           type_of(a.global) == type_of(b.global)) {
                    // A whole global copied over another (`store @table, @table2`, the aggregate tables Metal fills at
                    // creation): the destination's initializer is the source's. Its value is resolved at lowering.
                    mod.global_init_alias[a.global] = b.global;
                } else if (a.global == ~0u || b.global != ~0u ||
                           !scalar_kind(mod, mod.values[a.global].type_id).ok) {
                    why = store_shape(mod, in.args[0], in.args[1]);
                } else {
                    stores[a.global] = b.bits;
                }
                break;
            case 34: { /* CALL */
                const std::string& cn = in.callee_val_idx < mod.values.size() ? mod.values[in.callee_val_idx].name : "";
                if (cn.rfind("air.is_function_constant_defined", 0) == 0 && !in.args.empty() && get(in.args[0], a) &&
                    a.global != ~0u) {
                    r.ok = true;
                    r.bits = mod.fc_defined.count(a.global) ? 1 : 0;
                } else if (cn.rfind("air.normalize_function_constant_predicate.", 0) == 0 && !in.args.empty() &&
                           get(in.args[0], a) && a.global == ~0u) {
                    // The predicate of a [[function_constant(c)]] output or parameter, as 0 or 1. Unknown until 0.5.63,
                    // which left every global of such a module as declared: in the shaders of nxnative (Mario Kart 8) the
                    // alpha test, the logic operation and the integer targets were off whatever the game asked for.
                    r.ok = true;
                    r.bits = a.bits != 0 ? 1 : 0;
                } else {
                    why = "a call of " + (cn.empty() ? std::string("?") : cn) + " (" + std::to_string(in.args.size()) +
                          " args, first " + (in.args.empty() ? std::string("-") : std::to_string(in.args[0])) +
                          ", base " + std::to_string(base) + ")";
                }
                break;
            }
            case 5:
            case 29: /* SELECT: [true, false, cond] */
                if (in.args.size() < 3 || !get(in.args[0], a) || !get(in.args[1], b) || !get(in.args[2], c) ||
                    a.global != ~0u || b.global != ~0u) {
                    why = "a select of non-scalars";
                } else {
                    r = (c.bits & 1) ? a : b;
                }
                break;
            case 2: { /* BINOP */
                const ScalarKind k = scalar_kind(mod, in.explicit_type);
                if (in.args.size() < 2 || !k.ok || !get(in.args[0], a) || !get(in.args[1], b)) {
                    why = "a binary operation on non-scalars";
                    break;
                }
                r.ok = true;
                if (k.is_float) {
                    const double x = bits_to_double(a.bits, k), y = bits_to_double(b.bits, k);
                    double z = 0;
                    switch (in.op_kind) {
                        case 0: z = x + y; break;
                        case 1: z = x - y; break;
                        case 2: z = x * y; break;
                        case 4: z = x / y; break;
                        default: why = "float binary operation " + std::to_string(in.op_kind);
                    }
                    r.bits = double_to_bits(z, k);
                    break;
                }
                const uint64_t x = a.bits, y = b.bits;
                const int64_t sx = sext_bits(x, k.bits), sy = sext_bits(y, k.bits);
                uint64_t z = 0;
                switch (in.op_kind) {
                    case 0: z = x + y; break;
                    case 1: z = x - y; break;
                    case 2: z = x * y; break;
                    case 3: if (y) z = x / y; else why = "division by zero"; break;
                    case 4:  // by -1: a negation, for the smallest integer has no positive twin (a trap on x86)
                        if (sy) z = sy == -1 ? 0 - x : static_cast<uint64_t>(sx / sy); else why = "division by zero";
                        break;
                    case 5: if (y) z = x % y; else why = "division by zero"; break;
                    case 6: if (sy) z = sy == -1 ? 0 : static_cast<uint64_t>(sx % sy); else why = "division by zero"; break;
                    case 7: z = y < 64 ? x << y : 0; break;
                    case 8: z = y < 64 ? x >> y : 0; break;
                    case 9: z = static_cast<uint64_t>(sx >> (y < 63 ? y : 63)); break;
                    case 10: z = x & y; break;
                    case 11: z = x | y; break;
                    case 12: z = x ^ y; break;
                    default: why = "binary operation " + std::to_string(in.op_kind);
                }
                r.bits = mask_bits(z, k.bits);
                break;
            }
            case 28: { /* CMP2 */
                const ScalarKind k = scalar_kind(mod, in.explicit_type);
                if (in.args.size() < 2 || !k.ok || !get(in.args[0], a) || !get(in.args[1], b)) {
                    why = "a compare of non-scalars";
                    break;
                }
                bool z = false;
                if (k.is_float) {
                    const double x = bits_to_double(a.bits, k), y = bits_to_double(b.bits, k);
                    const bool uno = std::isnan(x) || std::isnan(y);
                    switch (in.op_kind) {  // FCMP: 1 OEQ, 2 OGT, 3 OGE, 4 OLT, 5 OLE, 6 ONE, 7 ORD, 8 UNO, 9 UEQ ...
                        case 1: z = !uno && x == y; break;
                        case 2: z = !uno && x > y; break;
                        case 3: z = !uno && x >= y; break;
                        case 4: z = !uno && x < y; break;
                        case 5: z = !uno && x <= y; break;
                        case 6: z = !uno && x != y; break;
                        case 14: z = uno || x != y; break;
                        default: why = "float compare " + std::to_string(in.op_kind);
                    }
                } else {
                    const uint64_t x = a.bits, y = b.bits;
                    const int64_t sx = sext_bits(x, k.bits), sy = sext_bits(y, k.bits);
                    switch (in.op_kind) {
                        case 32: z = x == y; break;
                        case 33: z = x != y; break;
                        case 34: z = x > y; break;
                        case 35: z = x >= y; break;
                        case 36: z = x < y; break;
                        case 37: z = x <= y; break;
                        case 38: z = sx > sy; break;
                        case 39: z = sx >= sy; break;
                        case 40: z = sx < sy; break;
                        case 41: z = sx <= sy; break;
                        default: why = "integer compare " + std::to_string(in.op_kind);
                    }
                }
                r.ok = true;
                r.bits = z ? 1 : 0;
                break;
            }
            case 3: { /* CAST */
                const ScalarKind from = in.args.empty() ? ScalarKind{} : scalar_kind(mod, type_of(in.args[0]));
                const ScalarKind to = scalar_kind(mod, in.explicit_type);
                if (in.args.empty() || !from.ok || !to.ok || !get(in.args[0], a) || a.global != ~0u) {
                    why = "a cast of non-scalars";
                    break;
                }
                r.ok = true;
                switch (in.op_kind) {
                    case 0: /* trunc */
                    case 1: /* zext */ r.bits = mask_bits(a.bits, to.bits); break;
                    case 2: /* sext */ r.bits = mask_bits(static_cast<uint64_t>(sext_bits(a.bits, from.bits)), to.bits); break;
                    case 3: /* fptoui */
                    case 4: /* fptosi */ {
                        // NaN is 0 and a value out of range the nearest end, as on Apple's GPUs (undefined in C++).
                        const double d = bits_to_double(a.bits, from);
                        const bool sgn = in.op_kind == 4;
                        const double end = std::ldexp(1.0, static_cast<int>(to.bits) - (sgn ? 1 : 0));  // first above
                        const uint64_t top = (uint64_t{1} << (to.bits - 1)) - 1;
                        uint64_t z = 0;
                        if (std::isnan(d)) z = 0;
                        else if (d >= end) z = sgn ? top : ~uint64_t{0};
                        else if (sgn) z = d <= -end ? ~top : static_cast<uint64_t>(static_cast<int64_t>(d));
                        else z = d <= 0 ? 0 : static_cast<uint64_t>(d);
                        r.bits = mask_bits(z, to.bits);
                        break;
                    }
                    case 5: /* uitofp */ r.bits = double_to_bits(static_cast<double>(a.bits), to); break;
                    case 6: /* sitofp */ r.bits = double_to_bits(static_cast<double>(sext_bits(a.bits, from.bits)), to); break;
                    case 7: /* fptrunc */
                    case 8: /* fpext */ r.bits = double_to_bits(bits_to_double(a.bits, from), to); break;
                    case 11: /* bitcast */ r.bits = a.bits; break;
                    default: why = "cast " + std::to_string(in.op_kind);
                }
                break;
            }
            case 58: /* FREEZE */
                if (in.args.empty() || !get(in.args[0], r)) why = "a freeze of an unknown value";
                break;
            case 10: /* RET */
                break;
            default:
                why = "instruction record " + std::to_string(in.rec_code);
        }
        if (!why.empty()) break;
        if (in.val_idx != ~0u && in.val_idx >= base && in.val_idx - base < lv.size()) {
            if (!r.ok) {
                // An uncomputed value is only fatal where a global is filled from it: a load the evaluator cannot
                // follow (through a pointer it does not resolve) is left unknown, and a store that needs it fails.
                if (in.rec_code != 20 /* LOAD */) {
                    why = "a value it cannot compute (record " + std::to_string(in.rec_code) + ")";
                    break;
                }
            } else {
                lv[in.val_idx - base] = r;
            }
        }
        if (in.rec_code == 10) break;
    }
    if (!why.empty()) {
        MLR_LOGW("AIR2SPV", "%s: the static initializer (air.static_init) has %s: not run, the globals keep their "
                 "declared initializers", fn_name.c_str(), why.c_str());
        if (static_init_trace_enabled()) trace_static_init(mod, insts, locals, base, why);
        return;
    }
    for (const auto& [g, bits] : stores) mod.global_init_words[g] = {bits};
    for (auto& [g, ps] : patches) mod.global_init_patches[g] = std::move(ps);
    MLR_LOGI("AIR2SPV", "%s: static initializer run: %zu global(s) set, %d element store(s), %zu copied, %d store(s) "
             "through pointers skipped",
             fn_name.c_str(), stores.size(), elem_stores, mod.global_init_alias.size(), skipped_stores);
}

constexpr uint32_t kNoBody = ~0u - 1;  // decode_air_module's body_fn for decode_air_declarations

}  // namespace

bool decode_air_module(const MetallibFunction& fn_in, AirModule& mod, std::string& out_error, uint32_t body_fn) {
    {
        AirModule fresh;  // keeps the memory of the long lists (AirLowering::take_memory)
        fresh.values = std::move(mod.values);
        fresh.insts = std::move(mod.insts);
        fresh.spare_insts = std::move(mod.spare_insts);
        fresh.md_nodes = std::move(mod.md_nodes);
        fresh.values.clear();
        fresh.insts.clear();
        fresh.md_nodes.clear();
        mod = std::move(fresh);
    }
    mod.stage = fn_in.stage;
    // A function specialised with function constant values: the values, then the library's bitcode.
    MetallibFunction spec_inner;
    std::vector<FunctionConstantValue> spec_values;
    const bool specialized = split_specialized_function(fn_in, &spec_values, &spec_inner);
    const MetallibFunction& fn = specialized ? spec_inner : fn_in;
    mod.fc_values = std::move(spec_values);

    // Static initializer (a function in section "air.static_init", @llvm.global_ctors): SPIRV-Cross output computes
    // constants derived from function constants there (Lies of P Global cs Main_000026bf: spvLinearTextureAlignment =
    // is_function_constant_defined(Override) ? Override : 4). It comes before the entry function in the module; it is
    // decoded on its own (init_*), evaluated after the module is read, and its stores become initializers.
    std::vector<std::string> section_names;      // MODULE_CODE_SECTIONNAME, 1-based in FUNCTION records
    std::unordered_set<uint32_t> static_init_fns;  // function values in section air.static_init
    bool capturing_init = false;
    uint32_t init_value_base = 0;
    size_t init_md_base = 0;
    std::vector<AirInst> init_insts;
    std::vector<AirValue> init_values;
    bool init_after_entry = false;  // a static initializer after the entry function: not decoded (logged)
    std::string pending_struct_name;
    // LLVM 3.x OLD_NODE operands that are values: they have no metadata id of their own, so they become value nodes
    // after the module's nodes once the walk is done; until then a node names one as kOldNodeValue | its index here.
    constexpr uint32_t kOldNodeValue = 1u << 31;
    std::vector<AirMdNode> old_node_values;
    uint32_t cur_const_type = 0;
    bool in_func = false;
    bool entry_func_decoded = false;
    uint32_t func_def_seen = 0;
    uint32_t func_inst_bb = 0;
    std::unordered_map<uint64_t, uint32_t> vector_types;  // vector_type's answers: element type << 32 | lanes -> type
    std::unordered_map<uint32_t, uint32_t> bool_types;    // bool_type's: lanes (0 = scalar) -> type
    uint32_t func_start_val_idx = 0;
    uint32_t cur_fn_idx = 0;

    // Tail-call splice. Metal Shader Converter emits every ray-generation kernel (rgs_*, 84 in the static cache) as
    // a wrapper that loads four pointers from its argument and ends in
    //     call fastcc void @<name>.internal(...) ; ret void
    // with the whole shader in <name>.internal. The module model holds one function body, so the callee's body is
    // decoded in place of that call: its entry block continues the caller's last block, its other blocks follow.
    // A function numbers its own values from the module's value count again, so the callee's ids are translated
    // (xl below): module-level ids stay, a parameter becomes the call's argument, the rest are appended.
    std::vector<uint32_t> defined_fns;  // values of the defined functions; the k-th FUNCTION_BLOCK is the k-th's body
    uint32_t func_blocks_seen = 0;
    uint32_t inline_callee = ~0u;       // function the entry function ends in a tail call to (until its body comes)
    std::vector<uint32_t> inline_args;  // that call's arguments
    uint32_t inline_bb = 0;             // block the call was in
    uint32_t inline_bb_base = 0;        // callee block j > 0 becomes block inline_bb_base + j - 1
    uint32_t inline_value_base = 0;     // mod.values index of the callee's first own value
    bool inlining = false;

    std::vector<uint32_t> block_stack;
    std::string record_error;  // first record the decoder cannot represent faithfully (fails the translation)
    std::vector<std::pair<uint32_t, std::string>> vst_names;  // module VALUE_SYMTAB of pre-v2 modules: value id, name

    bool ok = walk_llvm_bitcode(
        fn.bitcode.data(), fn.bitcode.size(),
        [&](const BitcodeRecord& ev) {
            if (ev.kind == BitcodeRecord::Kind::EnterSubblock) {
                block_stack.push_back(ev.block_id);
                if (ev.block_id == 12 /* FUNCTION_BLOCK_ID */) {
                    const uint32_t this_fn =
                        func_blocks_seen < defined_fns.size() ? defined_fns[func_blocks_seen] : ~0u;
                    ++func_blocks_seen;
                    if (body_fn == kNoBody && !static_init_fns.count(this_fn)) {
                        // The first of them is the entry function's, as below.
                        for (; !entry_func_decoded && cur_fn_idx < mod.values.size(); ++cur_fn_idx) {
                            const AirValue& v = mod.values[cur_fn_idx];
                            if (v.kind != AirValue::Global || v.type_id >= mod.types.size() ||
                                mod.types[v.type_id].kind != AirType::Function || v.init_id != 0) {
                                continue;
                            }
                            mod.entry_fn_val_idx = cur_fn_idx;
                            mod.first_local_value = static_cast<uint32_t>(mod.values.size());
                            break;
                        }
                        entry_func_decoded = true;
                        *ev.skip_block = true;
                        block_stack.pop_back();
                        return;
                    }
                    if (body_fn != ~0u && body_fn != kNoBody && this_fn != body_fn) {
                        in_func = false;
                        *ev.skip_block = true;  // another function's body: not even read
                        block_stack.pop_back();
                        return;
                    }
                    if (body_fn != ~0u && body_fn != kNoBody) cur_fn_idx = body_fn;
                    in_func = !entry_func_decoded;
                    if (this_fn != ~0u && static_init_fns.count(this_fn)) {
                        if (entry_func_decoded) {
                            init_after_entry = true;
                            in_func = false;
                            return;
                        }
                        capturing_init = true;
                        init_value_base = static_cast<uint32_t>(mod.values.size());
                        init_md_base = mod.md_nodes.size();
                        func_inst_bb = 0;
                        func_start_val_idx = init_value_base;
                        // Its value is not the entry's: the entry search below starts after it.
                        while (cur_fn_idx < mod.values.size() && cur_fn_idx <= this_fn) ++cur_fn_idx;
                        return;
                    }
                    if (entry_func_decoded && inline_callee != ~0u && this_fn == inline_callee) {
                        in_func = inlining = true;
                        inline_callee = ~0u;
                        func_inst_bb = 0;
                        inline_value_base = static_cast<uint32_t>(mod.values.size());
                    } else if (in_func) {
                        func_inst_bb = 0;
                        func_start_val_idx = static_cast<uint32_t>(mod.values.size());
                        mod.first_local_value = func_start_val_idx;
                        // Find the matching function definition value (params belong right at func_start_val_idx)
                        while (cur_fn_idx < mod.values.size()) {
                            const auto& v = mod.values[cur_fn_idx];
                            if (v.kind == AirValue::Global && v.type_id < mod.types.size() &&
                                mod.types[v.type_id].kind == AirType::Function && v.init_id == 0 /* def */) {
                                // Add parameters as AirValues!
                                const auto& ft = mod.types[v.type_id];
                                for (size_t p = 1; p < ft.elems.size(); ++p) {
                                    AirValue pv;
                                    pv.kind = AirValue::Param;
                                    pv.type_id = ft.elems[p];
                                    pv.param_idx = static_cast<uint32_t>(p - 1);
                                    mod.values.push_back(std::move(pv));
                                }
                                mod.entry_fn_val_idx = cur_fn_idx;
                                ++cur_fn_idx;
                                break;
                            }
                            ++cur_fn_idx;
                        }
                    }
                    if (!in_func) {  // the body of a function that is called: inline_module_functions reads it by itself
                        *ev.skip_block = true;
                        block_stack.pop_back();
                    }
                }
                return;
            }
            if (ev.kind == BitcodeRecord::Kind::EndBlock) {
                if (!block_stack.empty()) {
                    if (block_stack.back() == 12 && capturing_init) {
                        // The static initializer's body is set aside; its local values go (the entry function numbers
                        // its own from the module's value count again).
                        capturing_init = false;
                        in_func = false;
                        init_insts = std::move(mod.insts);
                        mod.insts.clear();
                        init_values.assign(mod.values.begin() + init_value_base, mod.values.end());
                        mod.values.resize(init_value_base);
                        mod.md_nodes.resize(init_md_base);
                        mod.num_bbs = 0;
                        mod.fwd_ref_types.clear();
                        mod.has_fwd_ref = false;
                        block_stack.pop_back();
                        return;
                    }
                    if (block_stack.back() == 12 && in_func) {
                        in_func = false;
                        const size_t n = mod.insts.size();
                        if (inlining) {
                            inlining = false;
                        } else if (body_fn == ~0u && !entry_func_decoded && n >= 2 && mod.insts[n - 1].rec_code == 10 /* RET */ &&
                                   mod.insts[n - 1].args.empty() && mod.insts[n - 2].rec_code == 34 /* CALL */ &&
                                   mod.insts[n - 2].val_idx == ~0u &&
                                   mod.insts[n - 2].bb_idx == mod.insts[n - 1].bb_idx) {
                            const AirInst& call = mod.insts[n - 2];
                            const uint32_t callee = call.callee_val_idx;
                            // Only the converter's own pair <name> / <name>.internal: a fragment shader may end
                            // in a tail call to its internal irconverter_discard just as well (222 in the main
                            // cache), and that call has its own lowering. Names live in the string table at
                            // the end of the module, so it is fetched early for the few modules that get here.
                            bool is_internal_twin = false;
                            if (callee != mod.entry_fn_val_idx &&
                                std::find(defined_fns.begin(), defined_fns.end(), callee) != defined_fns.end() &&
                                callee < mod.values.size() && mod.values[callee].type_id < mod.types.size() &&
                                mod.types[mod.values[callee].type_id].elems.size() == call.args.size() + 1) {
                                // Pre-v2 modules name them in the module's VALUE_SYMTAB, also at the end.
                                std::string strtab = mod.strtab, ignored, entry_vst, callee_vst;
                                if (strtab.empty()) {
                                    std::vector<uint32_t> blocks;
                                    walk_llvm_bitcode(
                                        fn.bitcode.data(), fn.bitcode.size(),
                                        [&](const BitcodeRecord& r) {
                                            if (r.kind == BitcodeRecord::Kind::EnterSubblock) {
                                                blocks.push_back(r.block_id);
                                            } else if (r.kind == BitcodeRecord::Kind::EndBlock) {
                                                if (!blocks.empty()) blocks.pop_back();
                                            } else if (r.ops && r.block_id == 23 /* STRTAB_BLOCK_ID */ &&
                                                       r.rec_code == 1 && r.blob && !r.blob->empty()) {
                                                strtab.assign(reinterpret_cast<const char*>(r.blob->data()),
                                                              r.blob->size());
                                            } else if (r.ops && r.block_id == 14 && blocks.size() >= 2 &&
                                                       blocks[blocks.size() - 2] == 8 &&
                                                       (r.rec_code == 1 || r.rec_code == 3)) {
                                                const size_t first = r.rec_code == 1 ? 1 : 2;
                                                const auto& o = *r.ops;
                                                if (o.size() <= first) return;
                                                std::string* dst = o[0] == mod.entry_fn_val_idx ? &entry_vst
                                                                   : o[0] == callee             ? &callee_vst
                                                                                                : nullptr;
                                                if (!dst) return;
                                                dst->clear();
                                                for (size_t i = first; i < o.size(); ++i) {
                                                    dst->push_back(static_cast<char>(o[i]));
                                                }
                                            }
                                        },
                                        ignored);
                                }
                                const AirValue& ev_fn = mod.values[mod.entry_fn_val_idx];
                                const AirValue& cv_fn = mod.values[callee];
                                const std::string entry_name =
                                    mod.version >= 2 ? read_strtab(strtab, ev_fn.strtab_off, ev_fn.strtab_len) : entry_vst;
                                const std::string callee_name =
                                    mod.version >= 2 ? read_strtab(strtab, cv_fn.strtab_off, cv_fn.strtab_len) : callee_vst;
                                is_internal_twin = !entry_name.empty() && callee_name == entry_name + ".internal";
                            }
                            if (is_internal_twin) {
                                inline_callee = callee;
                                inline_args.assign(call.args.begin(), call.args.end());
                                inline_bb = call.bb_idx;
                                inline_bb_base = mod.num_bbs;
                                mod.insts.pop_back();
                                mod.insts.pop_back();
                            }
                        }
                        entry_func_decoded = true;
                    }
                    block_stack.pop_back();
                }
                return;
            }
            if (!ev.ops || block_stack.empty()) return;
            uint32_t bid = ev.block_id;
            const auto& ops = *ev.ops;
            uint32_t rc = ev.rec_code;
            // Ids and blocks of the spliced callee in the merged function (identity outside the splice).
            auto xl = [&](uint32_t id) -> uint32_t {
                if (!inlining || id < func_start_val_idx) return id;
                const uint32_t local = id - func_start_val_idx;
                if (local < inline_args.size()) return inline_args[local];
                return inline_value_base + (local - static_cast<uint32_t>(inline_args.size()));
            };
            auto xbb = [&](uint32_t b) -> uint32_t {
                return !inlining ? b : (b == 0 ? inline_bb : inline_bb_base + b - 1);
            };

            // Module records of version 2 (LLVM 5+) begin with the name's place in the string table; older ones
            // (Metal's AIR for macOS 10.13 and the like) have no such pair and name their values in the module's
            // VALUE_SYMTAB instead. Until 0.4.59 the old ones were read as new: the type and "declaration only" came
            // from the wrong fields, no function had a body, and every shader fell back (Mina the Hollower, issue 56).
            const size_t sb = mod.version >= 2 ? 2 : 0;
            if (bid == 23 /* STRTAB_BLOCK_ID */ && rc == 1 && ev.blob && !ev.blob->empty()) {
                mod.strtab.assign(reinterpret_cast<const char*>(ev.blob->data()), ev.blob->size());
            } else if (bid == 14 /* VALUE_SYMTAB_BLOCK_ID */ && block_stack.size() >= 2 &&
                       block_stack[block_stack.size() - 2] == 8 /* the module's own, not a function's */) {
                // VST_CODE_ENTRY [valueid, namechar...], VST_CODE_FNENTRY [valueid, offset, namechar...]
                const size_t first = rc == 1 ? 1 : rc == 3 ? 2 : 0;
                if (first && ops.size() > first) {
                    std::string s;
                    s.reserve(ops.size() - first);
                    for (size_t i = first; i < ops.size(); ++i) s.push_back(static_cast<char>(ops[i]));
                    vst_names.emplace_back(static_cast<uint32_t>(ops[0]), std::move(s));
                }
            } else if (bid == 8 /* MODULE_BLOCK_ID */) {
                if (rc == 1 && !ops.empty()) {
                    mod.version = static_cast<uint32_t>(ops[0]);
                } else if (rc == 5 /* SECTIONNAME: [chars] */) {
                    std::string s;
                    for (uint64_t c : ops) s.push_back(static_cast<char>(c));
                    section_names.push_back(std::move(s));
                } else if (rc == 7 /* GLOBALVAR */ && ops.size() >= sb + 3) {
                    AirValue gv;
                    gv.kind = AirValue::Global;
                    if (sb) {
                        gv.strtab_off = ops[0];
                        gv.strtab_len = ops[1];
                        gv.name = read_strtab(mod.strtab, ops[0], ops[1]);
                    }
                    uint32_t raw_ty = static_cast<uint32_t>(ops[sb]);
                    // ops[sb + 1] = addrspace << 2 | explicit_type << 1 | is_constant
                    uint32_t explicit_flag = static_cast<uint32_t>(ops[sb + 1]);
                    gv.type_id = raw_ty;
                    if (!(explicit_flag & 2u) && raw_ty < mod.types.size() &&
                        mod.types[raw_ty].kind == AirType::Pointer) {
                        gv.type_id = mod.types[raw_ty].pointee;
                    }
                    gv.addrspace = (explicit_flag & 2u) ? ((explicit_flag >> 2) & 0xFFFFFFu)
                                                        : (raw_ty < mod.types.size() ? mod.types[raw_ty].addrspace : 0u);
                    gv.init_id = static_cast<uint32_t>(ops[sb + 2]);
                    mod.values.push_back(std::move(gv));
                } else if (rc == 8 /* FUNCTION */ && ops.size() >= sb + 3) {
                    AirValue fv;
                    fv.kind = AirValue::Global;
                    if (sb) {
                        fv.strtab_off = ops[0];
                        fv.strtab_len = ops[1];
                        fv.name = read_strtab(mod.strtab, ops[0], ops[1]);
                    }
                    fv.type_id = static_cast<uint32_t>(ops[sb]);
                    // Bitcode before LLVM 3.7 gave the function's pointer type here.
                    if (fv.type_id < mod.types.size() && mod.types[fv.type_id].kind == AirType::Pointer &&
                        mod.types[fv.type_id].pointee < mod.types.size() &&
                        mod.types[mod.types[fv.type_id].pointee].kind == AirType::Function) {
                        fv.type_id = mod.types[fv.type_id].pointee;
                    }
                    bool is_proto = (ops[sb + 2] != 0);
                    fv.init_id = is_proto ? 1u : 0u;  // 0 == defined, 1 == proto
                    if (!is_proto) {
                        ++func_def_seen;
                        defined_fns.push_back(static_cast<uint32_t>(mod.values.size()));
                        // [(strtab offset, size,) type, cc, isproto, linkage, paramattr, alignment, section, ...]
                        const size_t sec = sb + 6;
                        if (ops.size() > sec && ops[sec] != 0 && ops[sec] <= section_names.size() &&
                            section_names[ops[sec] - 1] == "air.static_init") {
                            static_init_fns.insert(static_cast<uint32_t>(mod.values.size()));
                        }
                    }
                    mod.values.push_back(std::move(fv));
                }
            } else if (bid == 17 /* TYPE_BLOCK_ID */) {
                AirType t;
                switch (rc) {
                    case 1: return;  // NUMENTRY
                    case 2: t.kind = AirType::Void; break;
                    case 3: t.kind = AirType::Float; t.bits = 32; break;
                    case 4: t.kind = AirType::Double; t.bits = 64; break;
                    case 5: t.kind = AirType::Metadata; break;  // LABEL
                    case 6: t.kind = AirType::Opaque; break;
                    case 7: t.kind = AirType::Int; t.bits = ops.empty() ? 32 : static_cast<uint32_t>(ops[0]); break;
                    case 8:
                        t.kind = AirType::Pointer;
                        t.pointee = ops.empty() ? 0 : static_cast<uint32_t>(ops[0]);
                        t.addrspace = ops.size() > 1 ? static_cast<uint32_t>(ops[1]) : 0;
                        break;
                    case 10: t.kind = AirType::Half; t.bits = 16; break;
                    case 11:
                        t.kind = AirType::Array;
                        t.count = ops.empty() ? 0 : static_cast<uint32_t>(ops[0]);
                        if (ops.size() > 1) t.elems.push_back(static_cast<uint32_t>(ops[1]));
                        break;
                    case 12:
                        t.kind = AirType::Vector;
                        t.count = ops.empty() ? 0 : static_cast<uint32_t>(ops[0]);
                        if (ops.size() > 1) t.elems.push_back(static_cast<uint32_t>(ops[1]));
                        break;
                    case 16: t.kind = AirType::Metadata; break;
                    case 18:
                        t.kind = AirType::Struct;
                        t.packed = !ops.empty() && ops[0] != 0;
                        for (size_t i = 1; i < ops.size(); ++i) t.elems.push_back(static_cast<uint32_t>(ops[i]));
                        break;
                    case 19:
                        pending_struct_name.clear();
                        for (uint64_t c : ops) pending_struct_name.push_back(static_cast<char>(c));
                        return;
                    case 20:
                        t.kind = AirType::Struct;
                        t.name = std::move(pending_struct_name);
                        pending_struct_name.clear();
                        t.packed = !ops.empty() && ops[0] != 0;
                        for (size_t i = 1; i < ops.size(); ++i) t.elems.push_back(static_cast<uint32_t>(ops[i]));
                        break;
                    case 21:
                        t.kind = AirType::Function;
                        for (size_t i = 1; i < ops.size(); ++i) t.elems.push_back(static_cast<uint32_t>(ops[i]));
                        break;
                    case 25:
                        t.kind = AirType::Pointer;
                        t.is_opaque_ptr = true;
                        t.addrspace = ops.empty() ? 0 : static_cast<uint32_t>(ops[0]);
                        break;
                    default:
                        t.kind = AirType::Opaque;
                        break;
                }
                mod.types.push_back(std::move(t));
            } else if (bid == 11 /* CONSTANTS_BLOCK_ID */ && (!entry_func_decoded || in_func)) {
                if (rc == 1 && !ops.empty()) {
                    cur_const_type = static_cast<uint32_t>(ops[0]);
                    return;
                }
                AirValue cv;
                cv.kind = AirValue::Const;
                cv.type_id = cur_const_type;
                if (rc == 2) {
                    cv.is_null = true;
                } else if (rc == 3 || rc == 26 /* UNDEF / POISON */) {
                    cv.is_undef = true;
                } else if (rc == 4 && !ops.empty()) {
                    uint64_t sv = decode_signed_vbr(ops[0]);
                    cv.u_val = sv;
                    cv.i_val = static_cast<int64_t>(sv);
                } else if (rc == 6 && !ops.empty()) {
                    uint32_t bits = static_cast<uint32_t>(ops[0]);
                    if (cur_const_type < mod.types.size() && mod.types[cur_const_type].kind == AirType::Half) {
                        cv.u_val = bits;
                    } else if (cur_const_type < mod.types.size() && mod.types[cur_const_type].kind == AirType::Double) {
                        double d = 0.0;
                        std::memcpy(&d, &ops[0], 8);
                        cv.f_val = d;
                    } else {
                        cv.f_val = widen_float(bits);
                    }
                } else if (rc == 7) {
                    for (uint64_t e : ops) cv.elems.push_back(static_cast<uint32_t>(e));
                } else if (rc == 10 /* CE_BINOP: [opcode, lhs, rhs] */ && ops.size() >= 3) {
                    cv.ce_rec_code = rc;
                    cv.ce_opcode = static_cast<uint32_t>(ops[0]);
                    cv.elems = {static_cast<uint32_t>(ops[1]), static_cast<uint32_t>(ops[2])};
                } else if (rc == 11 /* CE_CAST: [opcode, opty, opval] */ && ops.size() >= 3) {
                    cv.ce_rec_code = rc;
                    cv.ce_opcode = static_cast<uint32_t>(ops[0]);
                    cv.ce_src_elem_ty = static_cast<uint32_t>(ops[1]);
                    cv.elems = {static_cast<uint32_t>(ops[2])};
                } else if ((rc == 12 /* CE_GEP */ || rc == 20 /* CE_INBOUNDS_GEP */) && ops.size() >= 2) {
                    cv.ce_rec_code = rc;
                    size_t i = 0;
                    if (ops.size() % 2 == 1) {
                        cv.ce_src_elem_ty = static_cast<uint32_t>(ops[i++]);
                    } else if (ops[0] < mod.types.size() && mod.types[ops[0]].kind == AirType::Pointer) {
                        cv.ce_src_elem_ty = mod.types[ops[0]].pointee;
                    }
                    for (; i + 1 < ops.size(); i += 2) {
                        cv.elems.push_back(static_cast<uint32_t>(ops[i + 1]));
                    }
                } else if ((rc == 24 || rc == 32) && ops.size() >= 4 && ops.size() % 2 == 0) {
                    // CE_GEP_WITH_INRANGE_INDEX and the CE_GEP of newer LLVM: [source type, flags, n x (type, value)].
                    cv.ce_rec_code = 20 /* CE_INBOUNDS_GEP */;
                    cv.ce_src_elem_ty = static_cast<uint32_t>(ops[0]);
                    for (size_t i = 2; i + 1 < ops.size(); i += 2) cv.elems.push_back(static_cast<uint32_t>(ops[i + 1]));
                } else if (rc == 22) {
                    cv.data_words = ops;
                } else if ((rc == 8 || rc == 9)) {
                    for (uint64_t e : ops) cv.data_words.push_back(e);
                } else {
                    MLR_LOGW("AIR2SPV", "%s: unhandled CONSTANTS_BLOCK_ID rc=%u (%zu ops)",
                             fn.name.c_str(), rc, ops.size());
                }
                if (inlining && rc != 22 && rc != 8 && rc != 9) {  // operands of the callee's own constants
                    for (uint32_t& e : cv.elems) e = xl(e);
                }
                mod.values.push_back(std::move(cv));
            } else if (bid == 15 /* METADATA_BLOCK_ID */) {
                if (rc == 35 /* STRINGS */ && ops.size() >= 2 && ev.blob && ops[1] <= ev.blob->size()) {
                    const uint8_t* bdata = ev.blob->data();
                    size_t str_pos = static_cast<size_t>(ops[1]);
                    size_t bit_pos = 0;
                    auto read_bits = [&](uint32_t n) -> uint64_t {
                        uint64_t out = 0;
                        for (uint32_t i = 0; i < n; ++i) {
                            size_t by = bit_pos >> 3;
                            if (by >= ops[1]) return out;
                            out |= static_cast<uint64_t>((bdata[by] >> (bit_pos & 7)) & 1) << i;
                            ++bit_pos;
                        }
                        return out;
                    };
                    auto read_vbr6 = [&]() -> uint64_t {
                        uint64_t res = 0, sh = 0;
                        while (true) {
                            uint64_t p = read_bits(6);
                            if (sh < 64) res |= (p & 31ULL) << sh;
                            if (!(p & 32ULL)) return res;
                            sh += 5;
                        }
                    };
                    for (uint64_t s = 0; s < ops[0] && (bit_pos >> 3) < ops[1]; ++s) {  // no more than there are lengths
                        uint64_t L = read_vbr6();
                        AirMdNode mn;
                        mn.is_str = true;
                        if (str_pos <= ev.blob->size() && L <= ev.blob->size() - str_pos) {
                            mn.str.assign(reinterpret_cast<const char*>(bdata + str_pos), static_cast<size_t>(L));
                        }
                        str_pos += static_cast<size_t>(L);
                        mod.md_nodes.push_back(std::move(mn));
                    }
                } else if (rc == 1 /* OLD STRING */) {
                    AirMdNode mn;
                    mn.is_str = true;
                    for (uint64_t c : ops) mn.str.push_back(static_cast<char>(c));
                    mod.md_nodes.push_back(std::move(mn));
                } else if (rc == 2 /* VALUE */ && ops.size() >= 2) {
                    AirMdNode mn;
                    mn.is_val = true;
                    mn.val_type = static_cast<uint32_t>(ops[0]);
                    mn.val_idx = static_cast<uint32_t>(ops[1]);
                    mod.md_nodes.push_back(std::move(mn));
                } else if (rc == 3 /* NODE */ || rc == 5 /* DISTINCT_NODE */) {
                    AirMdNode mn;
                    mn.elems.reserve(ops.size());
                    for (uint64_t e : ops) mn.elems.push_back(static_cast<uint32_t>(e));
                    mod.md_nodes.push_back(std::move(mn));
                } else if (rc == 8 /* OLD_NODE: [n x (type, value)] */) {
                    // A metadata type names a node by its id (not id + 1), void none, any other type a value.
                    AirMdNode mn;
                    for (size_t i = 0; i + 1 < ops.size(); i += 2) {
                        const uint32_t ty = static_cast<uint32_t>(ops[i]);
                        const uint32_t val = static_cast<uint32_t>(ops[i + 1]);
                        const AirType::Kind kind = ty < mod.types.size() ? mod.types[ty].kind : AirType::Void;
                        if (kind == AirType::Metadata) {
                            mn.elems.push_back(val + 1);
                        } else if (kind == AirType::Void) {
                            mn.elems.push_back(0);
                        } else {
                            AirMdNode vn;
                            vn.is_val = true;
                            vn.val_type = ty;
                            vn.val_idx = val;
                            mn.elems.push_back(kOldNodeValue | static_cast<uint32_t>(old_node_values.size()));
                            old_node_values.push_back(std::move(vn));
                        }
                    }
                    mod.md_nodes.push_back(std::move(mn));
                } else if (rc == 4 /* NAME */) {
                    pending_struct_name.clear();
                    for (uint64_t c : ops) pending_struct_name.push_back(static_cast<char>(c));
                } else if (rc == 10 /* NAMED_NODE */) {
                    if (!pending_struct_name.empty()) {
                        auto& dst = mod.named_md[pending_struct_name];
                        for (uint64_t e : ops) dst.push_back(static_cast<uint32_t>(e));
                        pending_struct_name.clear();
                    }
                } else if (rc == 6 /* KIND */ || rc == 11 /* ATTACHMENT */ || rc == 36 /* GLOBAL_DECL_ATTACHMENT */ ||
                           rc == 38 /* INDEX_OFFSET */ || rc == 39 /* INDEX */) {
                    // No metadata id of their own.
                } else if (rc == 7 /* LOCATION */ || rc == 9 /* OLD_FN_NODE */ ||
                           (rc >= 12 && rc <= 34) /* GENERIC_DEBUG .. MACRO_FILE */ || rc == 37 /* GLOBAL_VAR_EXPR */ ||
                           rc == 40 /* LABEL */ || rc == 41 /* STRING_TYPE */ || (rc >= 44 && rc <= 47)
                           /* COMMON_BLOCK, GENERIC_SUBRANGE, ARG_LIST, ASSIGN_ID */) {
                    // Debug info and other records the translator does not read still take the next metadata id: a
                    // placeholder keeps the ids of later nodes (the air.* argument / output descriptions) right.
                    // Until cache v43 they were dropped, and code 12 (GENERIC_DEBUG) was read as DISTINCT_NODE (5).
                    mod.md_nodes.emplace_back();
                } else if (record_error.empty()) {
                    record_error = "Unsupported or malformed metadata record " + std::to_string(rc) +
                                   " (later metadata ids unknown)";
                }
            } else if (bid == 12 /* FUNCTION_BLOCK_ID */ && in_func) {
                if (rc == 1 /* DECLAREBLOCKS */ && !ops.empty()) {
                    mod.num_bbs = inlining ? inline_bb_base + static_cast<uint32_t>(ops[0]) - 1
                                           : static_cast<uint32_t>(ops[0]);
                    return;
                }
                // real_id: where this instruction's value lands. cur_id: its number in the function being read
                // (the same thing, except in a spliced callee), which relative operands count back from.
                const uint32_t real_id = static_cast<uint32_t>(mod.values.size());
                const uint32_t cur_id =
                    inlining ? func_start_val_idx + static_cast<uint32_t>(inline_args.size()) +
                                   (real_id - inline_value_base)
                             : real_id;
                AirInst inst;
                inst.bb_idx = xbb(func_inst_bb);
                inst.rec_code = rc;
                bool produces_val = true;

                // The first vector type of `n` x `elem`, and the first i1 or <n x i1>: ~0u where the module has none. A
                // shuffle or a compare asks for one each time, over a type table of hundreds of entries.
                auto vector_type = [&](uint32_t elem, uint32_t n) -> uint32_t {
                    const auto [it, fresh] = vector_types.try_emplace(static_cast<uint64_t>(elem) << 32 | n, ~0u);
                    for (uint32_t ti = 0; fresh && ti < mod.types.size() && it->second == ~0u; ++ti) {
                        const auto& tt = mod.types[ti];
                        if (tt.kind == AirType::Vector && tt.count == n && !tt.elems.empty() && tt.elems[0] == elem) it->second = ti;
                    }
                    return it->second;
                };
                auto bool_type = [&](uint32_t n) -> uint32_t {
                    const auto [it, fresh] = bool_types.try_emplace(n, ~0u);
                    for (uint32_t ti = 0; fresh && ti < mod.types.size() && it->second == ~0u; ++ti) {
                        const auto& tt = mod.types[ti];
                        const AirType* e = n == 0 ? &tt
                                           : tt.kind == AirType::Vector && tt.count == n && !tt.elems.empty() &&
                                                   tt.elems[0] < mod.types.size()
                                               ? &mod.types[tt.elems[0]]
                                               : nullptr;
                        if (e && e->kind == AirType::Int && e->bits == 1) it->second = ti;
                    }
                    return it->second;
                };

                // Operand readers mirroring LLVM's writer. pushValueAndType operands (vt) carry the operand's
                // type after the id when they are forward references; pushValue operands (v) never do (their
                // type follows from another operand). Reading a forward vt operand as a plain id shifts every
                // later field of the record.
                size_t pos = 0;
                auto vt = [&]() -> uint32_t {
                    if (pos >= ops.size()) return UINT32_MAX;
                    const uint32_t id = resolve_rel_id(cur_id, ops[pos++]);
                    if (id >= cur_id) {
                        if (pos < ops.size()) mod.fwd_ref_types[xl(id)] = static_cast<uint32_t>(ops[pos++]);
                        mod.has_fwd_ref = true;
                    }
                    return xl(id);
                };
                auto v = [&]() -> uint32_t {
                    if (pos >= ops.size()) return UINT32_MAX;
                    const uint32_t id = resolve_rel_id(cur_id, ops[pos++]);
                    if (id >= cur_id) mod.has_fwd_ref = true;
                    return xl(id);
                };
                auto lit = [&]() -> uint32_t { return pos < ops.size() ? static_cast<uint32_t>(ops[pos++]) : 0u; };
                // LOAD / STORE alignment field: log2(align) + 1, 0 = not given (LLVM's encodeAlign).
                auto align_lit = [&]() -> uint32_t {
                    const uint32_t a = lit();
                    return a >= 1 && a <= 31 ? 1u << (a - 1) : 0u;
                };
                auto type_of = [&](uint32_t id) -> uint32_t {
                    if (id < mod.values.size()) return mod.values[id].type_id;
                    auto it = mod.fwd_ref_types.find(id);
                    return it != mod.fwd_ref_types.end() ? it->second : 0u;
                };
                // The type a pointer points to, which LLVM 3.x records leave out (kUnknown: 0 is a type id): an
                // alloca's or a global's own type, a GEP's source element type walked through its indices, else the
                // typed pointer's pointee.
                constexpr uint32_t kUnknown = UINT32_MAX;
                auto pointee_of = [&](uint32_t id) -> uint32_t {
                    for (auto it = mod.insts.rbegin(); it != mod.insts.rend(); ++it) {
                        if (it->val_idx != id) continue;
                        // One of two GEPs (which carry no pointer type here): the first one's.
                        if ((it->rec_code == 5 || it->rec_code == 29) /* SELECT */ && !it->args.empty() && it->args[0] < id) {
                            id = it->args[0];
                            continue;
                        }
                        if (it->rec_code == 19 /* ALLOCA */) {
                            return id < mod.values.size() ? mod.values[id].local_alloca_elem_air_type : kUnknown;
                        }
                        if (it->rec_code != 43 /* GEP */) break;
                        uint32_t cur = it->explicit_type;
                        for (size_t k = 2; k < it->args.size(); ++k) {
                            if (cur >= mod.types.size() || mod.types[cur].elems.empty()) return kUnknown;
                            const AirType& ct = mod.types[cur];
                            if (ct.kind == AirType::Struct) {
                                const uint32_t arg = it->args[k];
                                const uint64_t f = arg < mod.values.size() ? mod.values[arg].u_val : ~0ull;
                                if (f >= ct.elems.size()) return kUnknown;
                                cur = ct.elems[f];
                            } else if (ct.kind == AirType::Array || ct.kind == AirType::Vector) {
                                cur = ct.elems[0];
                            } else {
                                return kUnknown;
                            }
                        }
                        return cur;
                    }
                    if (id < mod.values.size() && mod.values[id].kind == AirValue::Global) {
                        return mod.values[id].type_id;
                    }
                    const uint32_t t = type_of(id);
                    const bool is_ptr = t < mod.types.size() && mod.types[t].kind == AirType::Pointer;
                    return is_ptr ? mod.types[t].pointee : kUnknown;
                };
                // The pointee an LLVM 3.x record needs; unknown fails the translation rather than guess a type.
                auto required_pointee = [&](uint32_t id) -> uint32_t {
                    const uint32_t t = pointee_of(id);
                    if (t == kUnknown && record_error.empty()) {
                        record_error = "Record " + std::to_string(rc) + ": the type its pointer points to is unknown";
                    }
                    return t;
                };

                switch (rc) {
                    case 2: /* BINOP: [opval(vt), opval(v), opcode, (flags)] */ {
                        if (ops.size() < 3) break;
                        inst.args.push_back(vt());
                        inst.args.push_back(v());
                        inst.op_kind = lit();
                        if (pos < ops.size()) inst.binop_flags = static_cast<uint8_t>(lit());
                        inst.explicit_type = type_of(inst.args[0]);
                        break;
                    }
                    case 3: /* CAST: [opval(vt), destty, castopc] */ {
                        if (ops.size() < 3) break;
                        inst.args.push_back(vt());
                        inst.explicit_type = lit();
                        inst.op_kind = lit();
                        break;
                    }
                    case 5: /* SELECT */
                    case 29: /* VSELECT: [true(vt), false(v), cond(vt)] */ {
                        if (ops.size() < 3) break;
                        inst.args.push_back(vt());  // true
                        inst.args.push_back(v());   // false
                        inst.args.push_back(vt());  // cond
                        inst.explicit_type = type_of(inst.args[0]);
                        break;
                    }
                    case 6: /* EXTRACTELT: [vec(vt), idx(vt)] */ {
                        if (ops.size() < 2) break;
                        inst.args.push_back(vt());  // vec
                        inst.args.push_back(vt());  // idx
                        uint32_t vty = type_of(inst.args[0]);
                        if (vty < mod.types.size() && !mod.types[vty].elems.empty()) {
                            inst.explicit_type = mod.types[vty].elems[0];
                        }
                        break;
                    }
                    case 7: /* INSERTELT: [vec(vt), elt(v), idx(vt)] */ {
                        if (ops.size() < 3) break;
                        inst.args.push_back(vt());  // vec
                        inst.args.push_back(v());   // elt
                        inst.args.push_back(vt());  // idx
                        inst.explicit_type = type_of(inst.args[0]);
                        break;
                    }
                    case 8: /* SHUFFLEVEC: [v0(vt), v1(v), mask(vt)] */ {
                        if (ops.size() < 3) break;
                        inst.args.push_back(vt());
                        inst.args.push_back(v());
                        inst.args.push_back(vt());
                        // Result type: <mask_len x elem(v0)>; find it in the module type table.
                        uint32_t v0t = type_of(inst.args[0]);
                        uint32_t mt = type_of(inst.args[2]);
                        inst.explicit_type = v0t;
                        if (v0t < mod.types.size() && mt < mod.types.size() && !mod.types[v0t].elems.empty()) {
                            uint32_t elem = mod.types[v0t].elems[0];
                            uint32_t n = mod.types[mt].count;
                            if (const uint32_t ti = vector_type(elem, n); ti != ~0u) inst.explicit_type = ti;
                        }
                        break;
                    }
                    case 10: /* RET */ {
                        produces_val = false;
                        if (!ops.empty()) inst.args.push_back(vt());
                        ++func_inst_bb;
                        break;
                    }
                    case 11: /* BR */ {
                        produces_val = false;
                        if (ops.size() == 1) {
                            inst.args.push_back(xbb(static_cast<uint32_t>(ops[0])));  // target BB
                        } else if (ops.size() >= 3) {
                            inst.args.push_back(xbb(static_cast<uint32_t>(ops[0])));  // true BB
                            inst.args.push_back(xbb(static_cast<uint32_t>(ops[1])));  // false BB
                            pos = 2;
                            inst.args.push_back(v());  // cond
                        }
                        ++func_inst_bb;
                        break;
                    }
                    case 12: /* SWITCH */ {
                        produces_val = false;
                        // LLVM writer: [opty, cond(rel), default_bb, (case_value_id(abs), case_bb)*]
                        if (ops.size() >= 3) {
                            inst.explicit_type = static_cast<uint32_t>(ops[0]);
                            pos = 1;
                            inst.args.push_back(v());  // cond
                            inst.args.push_back(xbb(static_cast<uint32_t>(ops[2])));  // default BB
                            for (size_t i = 3; i + 1 < ops.size(); i += 2) {
                                uint64_t case_val = 0;
                                uint32_t cvid = xl(static_cast<uint32_t>(ops[i]));
                                if (cvid < mod.values.size()) case_val = mod.values[cvid].u_val;
                                inst.switch_cases.emplace_back(case_val, xbb(static_cast<uint32_t>(ops[i + 1])));
                            }
                        }
                        ++func_inst_bb;
                        break;
                    }
                    case 16: /* PHI */ {
                        if (!ops.empty()) {
                            inst.explicit_type = static_cast<uint32_t>(ops[0]);
                            inst.phi_incoming.reserve(ops.size() / 2);
                            for (size_t i = 1; i + 1 < ops.size(); i += 2) {
                                int64_t target = static_cast<int64_t>(cur_id - decode_signed_vbr(ops[i]));
                                if (inlining && target >= 0) target = xl(static_cast<uint32_t>(target));
                                inst.phi_incoming.emplace_back(target, xbb(static_cast<uint32_t>(ops[i + 1])));
                            }
                        }
                        break;
                    }
                    case 19: /* ALLOCA */ {
                        // [elem ty, size ty, size, flags]; without the explicit-type bit (LLVM 3.x), ops[0] is the
                        // pointer type.
                        uint32_t elem = kUnknown;
                        if (ops.size() >= 4) {
                            inst.explicit_type = static_cast<uint32_t>(ops[1]);
                            if (ops[3] & (1u << 6)) {
                                elem = static_cast<uint32_t>(ops[0]);
                            } else if (ops[0] < mod.types.size() && mod.types[ops[0]].kind == AirType::Pointer) {
                                elem = mod.types[ops[0]].pointee;
                            }
                        }
                        if (elem == kUnknown && record_error.empty()) {
                            record_error = "Record 19: an alloca without its element type";
                        }
                        // The number of elements is a value's absolute id. Metal's compiler writes an array type instead.
                        if (ops.size() >= 4 && !inlining && ops[2] < mod.values.size()) {
                            const AirValue& n = mod.values[ops[2]];
                            if ((n.kind != AirValue::Const || n.is_null || n.u_val != 1) && record_error.empty()) {
                                record_error = "Record 19: an alloca of a number of elements";
                            }
                        }
                        inst.op_kind = elem;
                        break;
                    }
                    case 20: /* LOAD */ {
                        // [ptr(vt), ty, align, vol]; LLVM 3.x has no ty: the type is the pointer's pointee.
                        if (ops.size() >= 3) {
                            inst.args.push_back(vt());
                            inst.explicit_type = ops.size() - pos >= 3 ? lit() : required_pointee(inst.args[0]);
                            inst.align = align_lit();
                        }
                        break;
                    }
                    case 24: /* OLD STORE: [ptr(vt), val(v), align, vol] */ {
                        produces_val = false;
                        if (ops.size() >= 2) {
                            inst.args.push_back(vt());  // ptr
                            inst.args.push_back(v());   // val
                            inst.align = align_lit();
                        }
                        break;
                    }
                    case 44: /* STORE: [ptr(vt), val(vt), align, vol] */ {
                        produces_val = false;
                        if (ops.size() >= 2) {
                            inst.args.push_back(vt());  // ptr
                            inst.args.push_back(vt());  // val
                            inst.align = align_lit();
                        }
                        break;
                    }
                    case 26: /* EXTRACTVAL: [agg(vt), indices...] */ {
                        if (ops.size() >= 2) {
                            inst.args.push_back(vt());
                            for (size_t i = pos; i < ops.size(); ++i) inst.indices.push_back(static_cast<uint32_t>(ops[i]));
                            uint32_t agg_t = type_of(inst.args[0]);
                            for (uint32_t idx : inst.indices) {
                                if (agg_t >= mod.types.size()) break;
                                const AirType& at = mod.types[agg_t];
                                if (at.kind == AirType::Array && !at.elems.empty()) {
                                    agg_t = at.elems[0];  // one element type for every index
                                } else if (idx < at.elems.size()) {
                                    agg_t = at.elems[idx];
                                }
                            }
                            inst.explicit_type = agg_t;
                        }
                        break;
                    }
                    case 27: /* INSERTVAL: [agg(vt), val(vt), indices...] */ {
                        if (ops.size() >= 3) {
                            inst.args.push_back(vt());  // agg
                            inst.args.push_back(vt());  // val
                            for (size_t i = pos; i < ops.size(); ++i) inst.indices.push_back(static_cast<uint32_t>(ops[i]));
                            inst.explicit_type = type_of(inst.args[0]);
                        }
                        break;
                    }
                    case 28: /* CMP2: [lhs(vt), rhs(v), pred, (flags)] */ {
                        if (ops.size() >= 3) {
                            inst.args.push_back(vt());
                            inst.args.push_back(v());
                            inst.op_kind = lit();  // predicate
                            // Type is bool or vector<N x bool>
                            inst.explicit_type = type_of(inst.args[0]);
                        }
                        break;
                    }
                    case 34: /* CALL */ {
                        // CALL: [attr, ccinfo, (fmf if bit 17), (explicit fn_type if bit 15), callee(vt), fixed args(v)...]
                        if (ops.size() >= 3) {
                            uint64_t ccinfo = ops[1];
                            pos = 2;
                            if (ccinfo & (1ULL << 17)) {
                                if (pos < ops.size()) ++pos;  // FastMathFlags
                            }
                            uint32_t fn_ty_id = UINT32_MAX;
                            if (ccinfo & (1ULL << 15)) {
                                if (pos < ops.size()) fn_ty_id = static_cast<uint32_t>(ops[pos++]);
                            }
                            if (pos < ops.size()) {
                                inst.callee_val_idx = vt();
                                if (fn_ty_id == UINT32_MAX && inst.callee_val_idx < mod.values.size()) {
                                    fn_ty_id = mod.values[inst.callee_val_idx].type_id;
                                }
                                // A metadata argument (llvm.dbg.value of a library built with -g) is the number of a metadata
                                // node, not of a value: taken as one it is a reference forward, and the whole shader was
                                // refused for it. The callee stands in its place; such calls are left out by their name.
                                const AirType* ft = fn_ty_id < mod.types.size() ? &mod.types[fn_ty_id] : nullptr;
                                if (ft && ft->kind == AirType::Pointer && ft->pointee < mod.types.size()) ft = &mod.types[ft->pointee];
                                if (ft && ft->kind != AirType::Function) ft = nullptr;
                                for (size_t i = 1; pos < ops.size(); ++i) {  // AIR calls are never varargs; elems[0]: the result
                                    if (ft && i < ft->elems.size() && ft->elems[i] < mod.types.size() &&
                                        mod.types[ft->elems[i]].kind == AirType::Metadata) {
                                        ++pos;
                                        inst.args.push_back(inst.callee_val_idx);
                                    } else {
                                        inst.args.push_back(v());
                                    }
                                }
                            }
                            if (fn_ty_id < mod.types.size() && mod.types[fn_ty_id].kind == AirType::Function &&
                                !mod.types[fn_ty_id].elems.empty()) {
                                inst.explicit_type = mod.types[fn_ty_id].elems[0];
                                if (inst.explicit_type < mod.types.size() && mod.types[inst.explicit_type].kind == AirType::Void) {
                                    produces_val = false;
                                }
                            }
                        }
                        break;
                    }
                    case 43: /* GEP: [inbounds, source elem ty, operands(vt)...] */ {
                        if (ops.size() >= 3) {
                            inst.op_kind = lit();        // inbounds
                            inst.explicit_type = lit();  // source element type
                            while (pos < ops.size()) inst.args.push_back(vt());
                        }
                        break;
                    }
                    case 30: /* INBOUNDS_GEP_OLD: [operands(vt)...] (LLVM 3.x AIR: SDL 2's built-in shaders) */ {
                        // The modern GEP without its source element type, which is the base pointer's pointee.
                        if (!ops.empty()) {
                            inst.rec_code = 43;
                            inst.op_kind = 1;  // inbounds
                            while (pos < ops.size()) inst.args.push_back(vt());
                            inst.explicit_type = required_pointee(inst.args[0]);
                        }
                        break;
                    }
                    case 56: /* UNOP: [opval(vt), opcode, (fmf)] */ {
                        if (ops.size() >= 2) {
                            inst.args.push_back(vt());
                            inst.op_kind = lit();  // 0 == fneg
                            inst.explicit_type = type_of(inst.args[0]);
                        }
                        break;
                    }
                    case 58: /* FREEZE: [opval(vt)] -> value passthrough */ {
                        if (!ops.empty()) {
                            inst.args.push_back(vt());
                            inst.explicit_type = type_of(inst.args[0]);
                        }
                        break;
                    }
                    case 38: /* ATOMICRMW_OLD: [ptr(vt), val(v), op, volatile, ordering, ssid] */ {
                        if (ops.size() >= 3) {
                            inst.args.push_back(vt());  // ptr
                            inst.args.push_back(v());   // val
                            inst.op_kind = lit();
                            uint32_t vt_id = type_of(inst.args[1]);
                            if (vt_id == 0) {
                                uint32_t pt = type_of(inst.args[0]);
                                if (pt < mod.types.size() && mod.types[pt].kind == AirType::Pointer &&
                                    mod.types[pt].pointee < mod.types.size()) {
                                    vt_id = mod.types[pt].pointee;
                                }
                            }
                            inst.explicit_type = vt_id;
                        }
                        break;
                    }
                    case 59: /* ATOMICRMW: [ptr(vt), val(vt), op, volatile, ordering, ssid, align] */ {
                        if (ops.size() >= 3) {
                            inst.args.push_back(vt());  // ptr
                            inst.args.push_back(vt());  // val
                            inst.op_kind = lit();
                            inst.explicit_type = type_of(inst.args[1]);
                        }
                        break;
                    }
                    case 46: /* CMPXCHG: [ptr(vt), cmp(vt), new(v), volatile, ordering, ssid, fail ordering, weak, align] */ {
                        if (ops.size() >= 3) {
                            inst.args.push_back(vt());  // ptr
                            inst.args.push_back(vt());  // cmp
                            inst.args.push_back(v());   // new
                            // The value is { T, i1 }: an unpacked literal struct of the module's type table.
                            const uint32_t ct = type_of(inst.args[1]);
                            bool found = false;
                            for (uint32_t ti = 0; ti < mod.types.size() && !found; ++ti) {
                                const AirType& st = mod.types[ti];
                                if (st.kind != AirType::Struct || st.packed || st.elems.size() != 2 || st.elems[0] != ct ||
                                    st.elems[1] >= mod.types.size()) {
                                    continue;
                                }
                                const AirType& bt = mod.types[st.elems[1]];
                                if (bt.kind == AirType::Int && bt.bits == 1) {
                                    inst.explicit_type = ti;
                                    found = true;
                                }
                            }
                            if (!found && record_error.empty()) record_error = "CMPXCHG without its { T, i1 } type";
                        } else if (record_error.empty()) {
                            record_error = "Short CMPXCHG record (" + std::to_string(ops.size()) + " operands)";
                        }
                        break;
                    }
                    case 15: /* UNREACHABLE */ {
                        produces_val = false;
                        ++func_inst_bb;
                        break;
                    }
                    default:
                        produces_val = false;
                        // Debug locations, operand bundles and block-address users define no value and do nothing.
                        if (rc == 33 /* DEBUG_LOC_AGAIN */ || rc == 35 /* DEBUG_LOC */ || rc == 55 /* OPERAND_BUNDLE */ ||
                            rc == 60 /* BLOCKADDR_USERS */ || (rc >= 61 && rc <= 65) /* DEBUG_RECORD_* */) {
                            return;
                        }
                        // Anything else the decoder does not model fails the translation: skipping a record that
                        // defines a value (CMPXCHG_OLD, VAARG, LANDINGPAD, the pre-LLVM-3.3 GEP / CMP forms, ...) shifts
                        // every later relative operand id and gives wrong code that still validates; FENCE defines
                        // none but orders memory, which would be dropped (until cache v43 all of them were skipped
                        // with a debug-level log line).
                        if (record_error.empty()) {
                            record_error = "Unsupported function record " + std::to_string(rc) + " (" +
                                           std::to_string(ops.size()) + " operands)";
                        }
                        break;
                }

                if (produces_val) {
                    inst.val_idx = real_id;
                    AirValue iv;
                    iv.kind = AirValue::Inst;
                    iv.type_id = inst.explicit_type;
                    if (rc == 19) iv.local_alloca_elem_air_type = inst.op_kind;
                    if (rc == 28 /* CMP2 */) {
                        // explicit_type holds the operand type; the value itself is i1 / <N x i1>.
                        uint32_t n = 0;
                        if (inst.explicit_type < mod.types.size() && mod.types[inst.explicit_type].kind == AirType::Vector) {
                            n = mod.types[inst.explicit_type].count;
                        }
                        if (const uint32_t ti = bool_type(n); ti != ~0u) iv.type_id = ti;
                    }
                    mod.values.push_back(std::move(iv));
                } else {
                    inst.val_idx = ~0u;  // void instruction (AirInst defaults to 0, which is a real value id)
                }
                mod.insts.push_back(std::move(inst));
            }
        },
        out_error);

    if (!old_node_values.empty()) {
        const uint32_t base = static_cast<uint32_t>(mod.md_nodes.size());
        for (AirMdNode& n : mod.md_nodes) {
            for (uint32_t& e : n.elems) {
                if (e & kOldNodeValue) e = base + (e & ~kOldNodeValue) + 1;
            }
        }
        for (AirMdNode& v : old_node_values) mod.md_nodes.push_back(std::move(v));
    }
    if (ok && mod.version == 0) {
        // Version 0 numbers operands absolutely; every instruction reader here takes them as relative (version 1+).
        out_error = "Bitcode module version 0 (absolute value ids) is not supported";
        return false;
    }
    if (!ok || mod.entry_fn_val_idx == ~0u) {
        if (out_error.empty()) out_error = "No entry function body decoded";
        return false;
    }
    if (inline_callee != ~0u) {  // the call and the ret are already gone: the module has no end
        out_error = "The body of the function the entry function tail-calls does not follow it in the module";
        return false;
    }
    if (!record_error.empty()) {
        out_error = record_error;
        return false;
    }
    if (!types_and_constants_end(mod)) {
        out_error = "Damaged module: a type or a constant that is a part of itself";
        return false;
    }
    if (body_fn != kNoBody && !blocks_in_range(mod)) {
        out_error = "Damaged module: a block number out of range";
        return false;
    }

    // Resolve symbol names from STRTAB_BLOCK (which typically appears at the end of the module).
    if (!mod.strtab.empty()) {
        for (auto& v : mod.values) {
            if (v.kind == AirValue::Global && v.name.empty() && v.strtab_len > 0) {
                v.name = read_strtab(mod.strtab, v.strtab_off, v.strtab_len);
            }
        }
    }
    for (AirValue& v : init_values) {
        if (v.kind == AirValue::Global && v.name.empty() && v.strtab_len > 0) {
            v.name = read_strtab(mod.strtab, v.strtab_off, v.strtab_len);
        }
    }
    // Pre-v2 modules: names from the module's value symbol table (module-level value ids, as mod.values is numbered).
    for (auto& [id, name] : vst_names) {
        if (id < mod.values.size() && mod.values[id].kind == AirValue::Global && mod.values[id].name.empty()) {
            mod.values[id].name = std::move(name);
        }
    }
    apply_function_constants(mod, fn.name);
    if (!init_insts.empty()) run_static_init(mod, fn.name, init_insts, init_values, init_value_base);
    if (init_after_entry) {
        MLR_LOGW("AIR2SPV", "%s: the static initializer (air.static_init) follows the entry function and is not run: "
                 "the globals it sets keep their declared initializers", fn.name.c_str());
    }

    // Parse AIR metadata (!air.vertex / !air.fragment / !air.kernel / !air.mesh / !air.object)
    auto get_md_str = [&](uint32_t one_based_id) -> const std::string& {
        static const std::string empty;
        if (one_based_id == 0 || one_based_id > mod.md_nodes.size()) return empty;
        return mod.md_nodes[one_based_id - 1].str;
    };
    const char* stage_md_name =
        (mod.stage == ShaderStage::Vertex) ? "air.vertex" :
        (mod.stage == ShaderStage::Fragment) ? "air.fragment" :
        (mod.stage == ShaderStage::Mesh) ? "air.mesh" :
        (mod.stage == ShaderStage::Object) ? "air.object" : "air.kernel";
    auto mit = mod.named_md.find(stage_md_name);
    if (mit != mod.named_md.end() && !mit->second.empty()) {
        uint32_t root_idx = mit->second[0];  // NAMED_NODE stores 0-based metadata node indices
        if (root_idx < mod.md_nodes.size() && body_fn == ~0u && !mod.md_nodes[root_idx].elems.empty()) {
            // The metadata says which function is the stage's. It is the first one defined in every module Apple's compilers
            // wrote (113 of 113 with more than one); in another the body read above belongs to a helper.
            const uint32_t named = mod.md_nodes[root_idx].elems[0];
            if (named > 0 && named <= mod.md_nodes.size() && mod.md_nodes[named - 1].is_val) {
                const uint32_t entry = mod.md_nodes[named - 1].val_idx;
                if (entry != mod.entry_fn_val_idx &&
                    std::find(defined_fns.begin(), defined_fns.end(), entry) != defined_fns.end()) {
                    MLR_LOGW("AIR2SPV", "%s: the stage's function is not the first of its module", fn.name.c_str());
                    return decode_air_module(fn_in, mod, out_error, entry);
                }
            }
        }
        if (root_idx < mod.md_nodes.size()) {
            const auto& root = mod.md_nodes[root_idx];
            // root.elems: [entry_fn_md, outputs_node, inputs_node, function attributes...]
            // Attributes are strings (kernels carry a metadata node there instead, which reads as an empty string).
            // The only one in the game's shaders is "early_fragment_tests" (439 times in shadermetal_final.cache):
            // Metal then runs the depth / stencil tests and their writes before the fragment function, so the
            // function's buffer and texture writes happen only for fragments that pass. Without the execution mode
            // Vulkan runs them after it, and a function with side effects has to run for hidden fragments too.
            auto md_u32 = [&](uint32_t one_based_id) -> uint32_t {
                if (one_based_id == 0 || one_based_id > mod.md_nodes.size() || !mod.md_nodes[one_based_id - 1].is_val) {
                    return 0;
                }
                const uint32_t vid = mod.md_nodes[one_based_id - 1].val_idx;
                return vid < mod.values.size() ? static_cast<uint32_t>(mod.values[vid].u_val) : 0;
            };
            // [[function_constant(c)]] on an output or a parameter: !"air.function_constant", !{ptr @predicate, ...}. The
            // predicate is a function constant or a global the static initializer computed from them. True when it is
            // known to be false: the function has no such output or parameter.
            auto switched_off = [&](uint32_t one_based_id) -> bool {
                if (one_based_id == 0 || one_based_id > mod.md_nodes.size() || mod.md_nodes[one_based_id - 1].elems.empty()) {
                    return false;
                }
                const uint32_t gid = mod.md_nodes[one_based_id - 1].elems[0];
                if (gid == 0 || gid > mod.md_nodes.size() || !mod.md_nodes[gid - 1].is_val) return false;
                const auto w = mod.global_init_words.find(mod.md_nodes[gid - 1].val_idx);
                return w != mod.global_init_words.end() && w->second.size() == 1 && (w->second[0] & 1) == 0;
            };
            for (size_t k = 3; k < root.elems.size(); ++k) {
                const uint32_t nid = root.elems[k];
                if (mod.stage == ShaderStage::Vertex && nid > 0 && nid <= mod.md_nodes.size() &&
                    mod.md_nodes[nid - 1].elems.size() >= 4 && get_md_str(mod.md_nodes[nid - 1].elems[0]) == "air.patch") {
                    // [[patch(triangle, N)]]: a post-tessellation vertex function.
                    const auto& pn = mod.md_nodes[nid - 1];
                    const std::string& kind = get_md_str(pn.elems[1]);
                    mod.patch_type = kind == "triangle" ? 1u : kind == "quad" ? 2u : 0u;
                    if (get_md_str(pn.elems[2]) == "air.patch_control_point") mod.patch_cps = md_u32(pn.elems[3]);
                    if (mod.patch_type == 0) {
                        MLR_LOGW("AIR2SPV", "%s: patch kind '%s' is not handled", fn.name.c_str(), kind.c_str());
                    }
                    continue;
                }
                const std::string& attr = get_md_str(nid);
                if (attr.empty()) continue;
                if (attr == "early_fragment_tests" && mod.stage == ShaderStage::Fragment) {
                    mod.early_fragment_tests = true;
                } else {
                    MLR_LOGW("AIR2SPV", "%s: function attribute '%s' of !%s is not handled", fn.name.c_str(),
                             attr.c_str(), stage_md_name);
                }
            }
            if (root.elems.size() >= 2 && root.elems[1] > 0 && root.elems[1] <= mod.md_nodes.size()) {
                const auto& outs = mod.md_nodes[root.elems[1] - 1];
                for (uint32_t fidx = 0; fidx < outs.elems.size(); ++fidx) {
                    uint32_t oid = outs.elems[fidx];
                    if (oid == 0 || oid > mod.md_nodes.size()) continue;
                    const auto& onode = mod.md_nodes[oid - 1];
                    AirOutputMeta om;
                    om.field_idx = fidx;
                    bool off = false;
                    for (size_t k = 0; k < onode.elems.size(); ++k) {
                        const std::string& s = get_md_str(onode.elems[k]);
                        if (s == "air.function_constant" && k + 1 < onode.elems.size()) {
                            off = switched_off(onode.elems[++k]);
                        } else if (s == "air.position" || s == "air.depth" || s == "air.sample_mask" || s == "air.stencil" ||
                            s == "air.clip_distance" || s == "air.render_target_array_index" ||
                            s == "air.viewport_array_index" || s == "air.point_size") {
                            om.semantic = s;
                        } else if (s == "air.invariant") {
                            om.invariant = true;
                        } else if (s == "air.vertex_output" && k + 1 < onode.elems.size()) {
                            om.semantic = s;
                            const std::string& u = get_md_str(onode.elems[++k]);  // "user(texcoord3)"
                            if (u.size() > 6 && u.rfind("user(", 0) == 0 && u.back() == ')') {
                                om.user_name = u.substr(5, u.size() - 6);
                            } else if (u.rfind("generated(", 0) == 0) {
                                om.user_name = u;  // no [[user()]]: the compiler's name, the same in both stages
                            }
                        } else if (s == "air.clip_distance_array_size" && k + 1 < onode.elems.size()) {
                            uint32_t mid = onode.elems[++k];
                            if (mid > 0 && mid <= mod.md_nodes.size() && mod.md_nodes[mid - 1].is_val) {
                                uint32_t vid = mod.md_nodes[mid - 1].val_idx;
                                if (vid < mod.values.size()) om.clip_array_size = static_cast<uint32_t>(mod.values[vid].u_val);
                            }
                        } else if (s == "air.depth_qualifier" && k + 1 < onode.elems.size()) {
                            om.depth_qualifier = get_md_str(onode.elems[++k]);
                        } else if (s == "air.arg_type_name" && k + 1 < onode.elems.size()) {
                            om.type_name = get_md_str(onode.elems[++k]);
                        } else if (s == "air.render_target") {
                            om.semantic = s;
                            if (k + 1 < onode.elems.size() && onode.elems[k + 1] > 0 &&
                                onode.elems[k + 1] <= mod.md_nodes.size()) {
                                const AirMdNode& rn = mod.md_nodes[onode.elems[k + 1] - 1];
                                const uint32_t rtid = rn.is_val ? rn.val_idx : UINT32_MAX;
                                if (rtid < mod.values.size()) om.render_target = static_cast<uint32_t>(mod.values[rtid].u_val);
                            }
                            // !{!"air.render_target", i32 <color>, i32 <index>, ...}
                            if (k + 2 < onode.elems.size() && onode.elems[k + 2] > 0 &&
                                onode.elems[k + 2] <= mod.md_nodes.size()) {
                                const AirMdNode& in = mod.md_nodes[onode.elems[k + 2] - 1];  // older AIR: the next name, no index
                                const uint32_t ixid = in.is_val ? in.val_idx : UINT32_MAX;
                                if (ixid < mod.values.size()) om.rt_index = static_cast<uint32_t>(mod.values[ixid].u_val);
                            }
                        } else if (s == "air.arg_name" && k + 1 < onode.elems.size()) {
                            om.arg_name = get_md_str(onode.elems[++k]);
                        } else if (s.rfind("air.", 0) == 0 && om.unknown.empty()) {
                            // Until cache v43 skipped without a word (air.invariant among them).
                            om.unknown = s;
                        }
                    }
                    if (!om.unknown.empty()) {
                        MLR_LOGW("AIR2SPV", "%s: output field %u attribute '%s' is not handled (ignored)", fn.name.c_str(),
                                 om.field_idx, om.unknown.c_str());
                    }
                    // nxnative (Mario Kart 8) declares every colour output three times, float4 / uint4 / int4 at the same
                    // render target, each behind a function constant. All three were kept: the first took the target's
                    // Location and the other two the numbers of their fields, so the integer ones wrote to targets that
                    // were not there. A varying stays declared: the fragment side gives out Locations from the names.
                    if (off && om.semantic != "air.vertex_output" && om.semantic != "air.position") om.semantic = "air.no_output";
                    mod.output_meta.push_back(std::move(om));
                }
            }
            size_t inp_slot = (root.elems.size() >= 3) ? root.elems[2] : 0;
            if (inp_slot > 0 && inp_slot <= mod.md_nodes.size()) {
                const auto& inps = mod.md_nodes[inp_slot - 1];
                for (uint32_t iid : inps.elems) {
                    if (iid == 0 || iid > mod.md_nodes.size()) continue;
                    const auto& inode = mod.md_nodes[iid - 1];
                    if (inode.elems.empty()) continue;
                    AirParamMeta pm;
                    uint32_t a0 = inode.elems[0];
                    if (a0 > 0 && a0 <= mod.md_nodes.size() && mod.md_nodes[a0 - 1].is_val) {
                        uint32_t vid = mod.md_nodes[a0 - 1].val_idx;
                        if (vid < mod.values.size()) pm.arg_idx = static_cast<uint32_t>(mod.values[vid].u_val);
                    }
                    // Every semantic the parameter materializer understands. Anything else used to be dropped
                    // here and the parameter silently became 0 -- e.g. air.thread_index_in_threadgroup in 309
                    // compute shaders, so "if (tindex == 0)" ran in every thread (cs:9e8b appended each tile
                    // 64x, overran its list into the indirect-args buffer -> giant dispatch -> DEVICE_LOST).
                    static const char* const kKnownSemantics[] = {
                        "air.vertex_id", "air.instance_id", "air.position", "air.buffer", "air.indirect_buffer",
                        "air.texture", "air.sampler", "air.fragment_input",
                        "air.thread_position_in_grid", "air.thread_position_in_threadgroup",
                        "air.threadgroup_position_in_grid", "air.thread_index_in_threadgroup",
                        "air.threads_per_threadgroup", "air.threadgroups_per_grid", "air.threads_per_grid",
                        "air.thread_index_in_simdgroup", "air.simdgroup_index_in_threadgroup",
                        "air.thread_index_in_quadgroup", "air.threads_per_simdgroup", "air.simdgroups_per_threadgroup",
                        // [[attribute(n)]] stage-in (location_index = n; Metal Shader Converter starts at 11)
                        // and [[front_facing]]: read as 0 until 0.1.15 -- every stage-in vertex position was 0.
                        "air.vertex_input", "air.front_facing",
                        // [[base_vertex]] / [[base_instance]] (UE4 vertex factories, ~900 vertex shaders in Lies of P):
                        // BuiltIn BaseVertex / BaseInstance since cache v57 (read as 0 before).
                        "air.base_vertex", "air.base_instance",
                        // Fragment [[render_target_array_index]] / [[viewport_array_index]]: BuiltIn Layer /
                        // ViewportIndex inputs (layered passes, cache v57).
                        "air.render_target_array_index", "air.viewport_array_index", "air.primitive_id",
                        // Post-tessellation vertex function: the control points, [[position_in_patch]], [[patch_id]];
                        // compute [[stage_in]] (hull kernels fetching through an MTLStageInputOutputDescriptor).
                        "air.patch_control_point_input", "air.position_in_patch", "air.patch_id", "air.stage_in",
                        // Fragment [[sample_mask]] input (SV_Coverage; Control's materialPS, 133 shaders in the
                        // 0.1.94 log): BuiltIn SampleMask since 0.1.96, read as 0 before (A/B legacy_sample_mask).
                        "air.sample_mask_in", "air.barycentric_coord",
                        // Mesh and object functions: the mesh being written, the payload, the grid of mesh threadgroups.
                        "air.mesh", "air.payload", "air.mesh_grid_properties"};
                    auto known = [](const std::string& s) {
                        for (const char* n : kKnownSemantics) {
                            if (s == n) return true;
                        }
                        return false;
                    };
                    size_t first = 1;  // where the semantic stands
                    bool off = false;
                    for (size_t k = 1; k < inode.elems.size(); ++k) {
                        const std::string& s = get_md_str(inode.elems[k]);
                        const uint32_t sub = inode.elems[k];
                        if (k == 1 && s == "air.function_constant" && k + 1 < inode.elems.size()) {
                            off = switched_off(inode.elems[++k]);
                            first = k + 1;
                            continue;
                        }
                        if (pm.semantic == "air.patch_control_point_input" && sub > 0 && sub <= mod.md_nodes.size() &&
                            mod.md_nodes[sub - 1].elems.size() >= 2 &&
                            get_md_str(mod.md_nodes[sub - 1].elems[0]) == "air.location_index") {
                            // !{!"air.location_index", i32 L, i32 1, !"generated(..)", !"air.arg_type_name", !"float4", ..}
                            const auto& cn = mod.md_nodes[sub - 1];
                            AirModule::PatchCpInput ci;
                            ci.location = md_u32(cn.elems[1]);
                            for (size_t q = 2; q + 1 < cn.elems.size(); ++q) {
                                if (get_md_str(cn.elems[q]) == "air.arg_type_name") ci.type_name = get_md_str(cn.elems[q + 1]);
                            }
                            mod.patch_cp_inputs.push_back(std::move(ci));
                            continue;
                        }
                        if (s == "air.render_target" && k + 1 < inode.elems.size()) {
                            // Framebuffer fetch: a fragment parameter [[color(n)]] reads the pixel's current value of
                            // color attachment n. !{i32 arg, !"air.render_target", i32 <color>, i32 <index>, ...}
                            pm.semantic = s;
                            const uint32_t mid = inode.elems[k + 1];
                            if (mid > 0 && mid <= mod.md_nodes.size() && mod.md_nodes[mid - 1].is_val) {
                                const uint32_t vid = mod.md_nodes[mid - 1].val_idx;
                                if (vid < mod.values.size()) pm.location_idx = static_cast<uint32_t>(mod.values[vid].u_val);
                            }
                        } else if (known(s)) {
                            pm.semantic = s;
                        } else if (k == first && s.rfind("air.", 0) == 0) {
                            pm.unknown = s;
                        } else if (s == "air.location_index" && k + 1 < inode.elems.size()) {
                            uint32_t mid = inode.elems[k + 1];
                            if (mid > 0 && mid <= mod.md_nodes.size() && mod.md_nodes[mid - 1].is_val) {
                                uint32_t vid = mod.md_nodes[mid - 1].val_idx;
                                if (vid < mod.values.size()) pm.location_idx = static_cast<uint32_t>(mod.values[vid].u_val);
                                if (k + 2 < inode.elems.size()) {
                                    pm.location_count = std::max<uint32_t>(1, md_u32(inode.elems[k + 2]));
                                }
                            }
                        } else if (s == "air.read" || s == "air.read_write" || s == "air.write") {
                            pm.access = s;
                        } else if (s == "air.arg_unused") {
                            pm.unused = true;
                        } else if (s == "air.arg_type_size" && k + 1 < inode.elems.size()) {
                            pm.arg_size = md_u32(inode.elems[k + 1]);
                        } else if (s == "air.arg_type_align_size" && k + 1 < inode.elems.size()) {
                            pm.arg_align = md_u32(inode.elems[k + 1]);
                        } else if (s == "air.struct_type_info" && k + 1 < inode.elems.size()) {
                            // The struct a buffer points to: groups of {i32 offset, i32 size, i32 array, !"type",
                            // !"name"}, a group followed by !"air.struct_type_info", !{...} when the member is a struct
                            // itself and, in an argument buffer, by !"air.indirect_argument", !{i32 n, !"air.texture",
                            // !"air.location_index", i32 id, i32 count, ...} when it is a resource the encoder sets.
                            std::function<void(uint32_t, int, std::vector<AirParamMeta::StructMember>&)> members_of =
                                [&](uint32_t sid, int depth, std::vector<AirParamMeta::StructMember>& out) {
                                if (sid == 0 || sid > mod.md_nodes.size() || depth > 8) return;
                                const auto& sn = mod.md_nodes[sid - 1];
                                for (size_t q = 0; q + 4 < sn.elems.size();) {
                                    AirParamMeta::StructMember m;
                                    m.offset = md_u32(sn.elems[q]);
                                    m.size = md_u32(sn.elems[q + 1]);
                                    m.count = md_u32(sn.elems[q + 2]);
                                    m.type = get_md_str(sn.elems[q + 3]);
                                    m.name = get_md_str(sn.elems[q + 4]);
                                    q += 5;
                                    while (q + 1 < sn.elems.size()) {
                                        const std::string& tag = get_md_str(sn.elems[q]);
                                        const uint32_t sub = sn.elems[q + 1];
                                        if (tag == "air.struct_type_info") {
                                            members_of(sub, depth + 1, m.members);
                                        } else if (tag == "air.indirect_argument" && sub > 0 && sub <= mod.md_nodes.size()) {
                                            const auto& an = mod.md_nodes[sub - 1];
                                            if (an.elems.size() >= 2) m.kind = get_md_str(an.elems[1]);
                                            for (size_t r = 2; r + 1 < an.elems.size(); ++r) {
                                                if (get_md_str(an.elems[r]) == "air.location_index") {
                                                    m.id = md_u32(an.elems[r + 1]);
                                                    break;
                                                }
                                            }
                                        } else if (tag.rfind("air.", 0) != 0) {
                                            break;  // the next member's offset
                                        }
                                        q += 2;
                                    }
                                    out.push_back(std::move(m));
                                }
                            };
                            members_of(inode.elems[k + 1], 0, pm.struct_members);
                            // Argument buffer members (MTLArgumentEncoder, 0.2.57, Resident Evil Village).
                            if (pm.semantic == "air.indirect_buffer") {
                                for (const AirParamMeta::StructMember& sm : pm.struct_members) {
                                    pm.arg_members.push_back(
                                        {sm.offset, sm.size, sm.id, std::max(1u, sm.count), sm.kind, sm.name});
                                }
                            }
                        } else if (s == "air.arg_name" && k + 1 < inode.elems.size()) {
                            pm.arg_name = get_md_str(inode.elems[++k]);
                        } else if (s == "air.arg_type_name" && k + 1 < inode.elems.size()) {
                            pm.type_name = get_md_str(inode.elems[++k]);
                        } else if (s.size() > 6 && s.rfind("user(", 0) == 0 && s.back() == ')') {
                            pm.user_name = s.substr(5, s.size() - 6);
                        } else if (pm.semantic == "air.fragment_input" && s.rfind("generated(", 0) == 0) {
                            pm.user_name = s;
                        } else if (s == "air.flat") {
                            pm.interp_flat = true;
                        } else if (s == "air.no_perspective") {
                            pm.interp_no_perspective = true;
                        } else if (s == "air.centroid") {
                            pm.interp_centroid = true;
                        } else if (s == "air.sample") {
                            pm.interp_sample = true;
                        }
                    }
                    if (off) pm.unused = true;  // nothing is bound to it, and the code reads it nowhere it gets to
                    mod.param_meta.push_back(std::move(pm));
                }
            }
        }
    }

    return true;
}

bool decode_air_declarations(const MetallibFunction& fn, AirModule& mod, std::string& out_error) {
    return decode_air_module(fn, mod, out_error, kNoBody);
}

bool air_argument_buffer_layout(const MetallibFunction& fn, uint32_t buffer_index, AirParamMeta& out, std::string& err) {
    AirModule mod;
    if (!decode_air_declarations(fn, mod, err)) return false;
    for (AirParamMeta& pm : mod.param_meta) {
        if (pm.semantic == "air.indirect_buffer" && pm.location_idx == buffer_index) {
            out = std::move(pm);
            return true;
        }
    }
    err = "no argument buffer at this buffer index";
    return false;
}

bool air_vertex_attributes(const MetallibFunction& fn, std::vector<AirVertexAttrInfo>& out) {
    out.clear();
    AirModule mod;
    std::string err;
    if (!decode_air_declarations(fn, mod, err)) return false;
    for (const AirParamMeta& pm : mod.param_meta) {
        if (pm.semantic == "air.vertex_input" && !pm.unused && pm.location_idx < 32) {
            out.push_back({pm.location_idx, pm.arg_name, pm.type_name});
        }
    }
    return true;
}

bool air_function_params(const MetallibFunction& fn, std::vector<AirParamMeta>& out, std::string& err) {
    AirModule mod;
    if (!decode_air_declarations(fn, mod, err)) return false;
    out = std::move(mod.param_meta);
    return true;
}

}  // namespace machlator::gfx::metal::air
