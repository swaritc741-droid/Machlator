// Split out of air_to_spirv.cpp in 0.1.231 (docs/runtime-audit.md, phase 5, S16).

#include "air_module.hpp"

#include <algorithm>
#include <cmath>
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

// Clang stores a constant array whose end is all zeros as a packed struct of the filled part and the rest,
// `<{ [155 x i8], [101 x i8] }>`, sometimes with single elements in front, while the code goes on indexing it as
// [256 x i8]. In SPIR-V the index of a structure's member has to be a constant: the global was a structure, and every
// module with such a table was invalid. The vertex shaders nxnative makes that fetch their vertices themselves (Mario
// Kart 8: 4425 of them) all have one, the table of vertex formats.
void join_split_arrays(AirModule& mod) {
    auto elem_of = [&](uint32_t t, uint32_t& elem) -> uint32_t {  // elements in a member, 0 = it does not fit
        if (t >= mod.types.size()) return 0;
        const AirType& m = mod.types[t];
        const bool arr = m.kind == AirType::Array && !m.elems.empty();
        const uint32_t e = arr ? m.elems[0] : t;
        if (elem == ~0u) elem = e;
        // An array of arrays: `<{ [4 x i8], [3 x [4 x i8]] }>` starts with a single element that is an array itself.
        if (e != elem) return t == elem ? 1 : 0;
        return arr ? m.count : 1;
    };
    const size_t globals = std::min<size_t>(mod.values.size(), mod.first_local_value ? mod.first_local_value : mod.values.size());
    for (uint32_t g = 0; g < globals; ++g) {
        if (mod.values[g].kind != AirValue::Global || mod.values[g].type_id >= mod.types.size()) continue;
        const uint32_t whole = mod.values[g].type_id;
        const uint32_t init = mod.values[g].init_id;
        if (mod.types[whole].kind != AirType::Struct || !mod.types[whole].packed || mod.types[whole].elems.size() < 2) continue;
        if (init == 0 || init - 1 >= mod.values.size()) continue;
        if (mod.global_init_words.count(g) || mod.global_init_patches.count(g) || mod.global_init_alias.count(g)) continue;
        const std::vector<uint32_t> members = mod.types[whole].elems;
        uint32_t elem = ~0u;
        uint64_t total = 0;
        bool ok = true;
        // The last member tells the element's type: it is the array of the zeros.
        if (const uint32_t last = members.back(); last < mod.types.size() && mod.types[last].kind == AirType::Array &&
                                                  !mod.types[last].elems.empty()) {
            elem = mod.types[last].elems[0];
        }
        std::vector<uint32_t> counts;
        for (uint32_t m : members) {
            const uint32_t n = elem_of(m, elem);
            ok = ok && n != 0;
            total += n;
            counts.push_back(n);
        }
        if (!ok || total > (1u << 20) || elem >= mod.types.size()) continue;
        // The code has to see the array: an access that goes through the structure needs it as it is.
        auto through = [&](uint32_t t) { return t == whole; };
        for (const AirInst& in : mod.insts) {
            if (in.rec_code == 43 /* GEP */ && through(in.explicit_type) && !in.args.empty() && in.args[0] == g) ok = false;
        }
        for (const AirValue& v : mod.values) {
            if ((v.ce_rec_code == 12 || v.ce_rec_code == 20) && through(v.ce_src_elem_ty) && !v.elems.empty() && v.elems[0] == g) {
                ok = false;
            }
        }
        const AirValue from = mod.values[init - 1];
        if (!ok || from.kind != AirValue::Const || from.ce_rec_code != 0) continue;
        const AirType et = mod.types[elem];
        const bool scalar = et.kind == AirType::Int || et.kind == AirType::Half || et.kind == AirType::Float;
        AirValue made;
        made.kind = AirValue::Const;
        if (from.is_null || from.is_undef) {
            made.is_null = true;
        } else if (from.elems.size() != members.size()) {
            continue;
        } else {
            uint32_t zero = ~0u;  // a null element of a type that is not a scalar
            for (size_t i = 0; ok && i < members.size(); ++i) {
                if (from.elems[i] >= mod.values.size()) { ok = false; break; }
                const AirValue v = mod.values[from.elems[i]];
                if (v.kind != AirValue::Const || v.ce_rec_code != 0) { ok = false; break; }
                const bool nothing = v.is_null || v.is_undef;
                if (!scalar) {
                    if (nothing) {
                        if (zero == ~0u) {
                            AirValue z;
                            z.kind = AirValue::Const;
                            z.type_id = elem;
                            z.is_null = true;
                            zero = static_cast<uint32_t>(mod.values.size());
                            mod.values.push_back(std::move(z));
                        }
                        made.elems.insert(made.elems.end(), counts[i], zero);
                    } else if (members[i] == elem) {
                        made.elems.push_back(from.elems[i]);
                    } else if (v.elems.size() == counts[i]) {
                        made.elems.insert(made.elems.end(), v.elems.begin(), v.elems.end());
                    } else {
                        ok = false;
                    }
                    continue;
                }
                const size_t end = made.data_words.size() + counts[i];
                auto bits_of = [&](const AirValue& s) -> uint64_t {
                    if (s.is_null || s.is_undef) return 0;
                    if (et.kind != AirType::Float) return s.u_val;
                    const float f = static_cast<float>(s.f_val);
                    uint32_t b = 0;
                    std::memcpy(&b, &f, 4);
                    return b;
                };
                if (nothing) {
                } else if (!v.data_words.empty()) {
                    if (v.data_words.size() > counts[i]) { ok = false; break; }
                    made.data_words.insert(made.data_words.end(), v.data_words.begin(), v.data_words.end());
                } else if (members[i] == elem) {
                    made.data_words.push_back(bits_of(v));
                } else {
                    for (uint32_t e : v.elems) {
                        if (e >= mod.values.size() || mod.values[e].kind != AirValue::Const || mod.values[e].ce_rec_code != 0) {
                            ok = false;
                            break;
                        }
                        made.data_words.push_back(bits_of(mod.values[e]));
                    }
                    if (v.elems.size() != counts[i]) ok = false;
                }
                made.data_words.resize(end, 0);  // a C string's closing zero is not in its record
            }
            if (!ok) continue;
        }
        uint32_t arr = ~0u;
        for (uint32_t t = 0; t < mod.types.size() && arr == ~0u; ++t) {
            const AirType& ty = mod.types[t];
            if (ty.kind == AirType::Array && ty.count == total && !ty.elems.empty() && ty.elems[0] == elem) arr = t;
        }
        if (arr == ~0u) {
            AirType ty;
            ty.kind = AirType::Array;
            ty.count = static_cast<uint32_t>(total);
            ty.elems = {elem};
            arr = static_cast<uint32_t>(mod.types.size());
            mod.types.push_back(std::move(ty));
        }
        made.type_id = arr;
        mod.values.push_back(std::move(made));
        mod.values[g].type_id = arr;
        mod.values[g].init_id = static_cast<uint32_t>(mod.values.size());  // 1-based
    }
}

// Metal Shader Converter uses 64-bit scratch cells as type-punned storage: the expected value of
// air.atomic.*.cmpxchg is one `alloca <4 x i64>` accessed as i32, and packed pairs of 32-bit outputs are one
// `alloca i64` viewed through a GEP as an aggregate of two i32 lanes. A 32-bit access to a 64-bit lane has no
// SPIR-V access chain ("Mismatched local alloca OpStore type"). A conservatively proven alloca becomes the type
// it is used with: the widest type accessed for the atomic cell, or the one aggregate view type of the i64 pair.
void retype_scratch_allocas(AirModule& mod) {
    const size_t nv = mod.values.size();
    auto lanes32 = [&](uint32_t t) -> uint32_t {  // 32-bit lanes of a scalar / vector type, 0 = another type
        if (t >= mod.types.size()) return 0;
        uint32_t n = 1;
        if (mod.types[t].kind == AirType::Vector && !mod.types[t].elems.empty()) {
            n = mod.types[t].count;
            t = mod.types[t].elems[0];
            if (t >= mod.types.size()) return 0;
        }
        const AirType& s = mod.types[t];
        return s.kind == AirType::Float || (s.kind == AirType::Int && s.bits == 32) ? n : 0;
    };
    auto bitcast_ptrs = [&](uint32_t root) {
        std::unordered_set<uint32_t> ptrs{root};
        for (bool grew = true; grew;) {
            grew = false;
            for (const AirInst& in : mod.insts) {
                if (in.rec_code == 3 /* CAST */ && in.op_kind == 11 /* BITCAST */ && in.val_idx < nv && !in.args.empty() &&
                    ptrs.count(in.args[0])) {
                    grew |= ptrs.insert(in.val_idx).second;
                }
            }
        }
        return ptrs;
    };
    for (AirInst& al : mod.insts) {
        if (al.rec_code != 19 /* ALLOCA */ || al.val_idx >= nv) continue;
        const uint32_t et = mod.values[al.val_idx].local_alloca_elem_air_type;
        if (et >= mod.types.size() || mod.types[et].kind != AirType::Vector || mod.types[et].elems.empty()) continue;
        const uint32_t lane = mod.types[et].elems[0];
        if (lane >= mod.types.size() || mod.types[lane].kind != AirType::Int || mod.types[lane].bits != 64) continue;
        std::unordered_set<uint32_t> ptrs = bitcast_ptrs(al.val_idx);
        uint32_t best = ~0u, best_n = 0, vec_t = ~0u;
        bool ok = true;
        auto access = [&](uint32_t t) {
            const uint32_t n = lanes32(t);
            if (n == 0 || (n > 1 && vec_t != ~0u && vec_t != t)) {
                ok = false;
                return;
            }
            if (n > 1) vec_t = t;
            if (n > best_n) {
                best = t;
                best_n = n;
            }
        };
        for (const AirInst& in : mod.insts) {
            for (const auto& pi : in.phi_incoming) {
                if (pi.first >= 0 && ptrs.count(static_cast<uint32_t>(pi.first))) ok = false;
            }
            for (size_t k = 0; k < in.args.size() && ok; ++k) {
                if (!ptrs.count(in.args[k])) continue;
                if (in.rec_code == 3 /* CAST */ && in.op_kind == 11 /* BITCAST */) continue;
                if (in.rec_code == 20 /* LOAD */ && k == 0) {
                    access(in.explicit_type);
                } else if ((in.rec_code == 44 || in.rec_code == 24) /* STORE */ && k == 0 && in.args.size() >= 2 &&
                           in.args[1] < nv) {
                    access(mod.values[in.args[1]].type_id);
                } else if (in.rec_code == 34 /* CALL */ && in.callee_val_idx < nv) {
                    const std::string& n = mod.values[in.callee_val_idx].name;
                    if (n.rfind("llvm.lifetime.", 0) == 0) continue;
                    if (k == 1 && n.rfind("air.atomic.", 0) == 0 && n.find(".cmpxchg.") != std::string::npos &&
                        in.args.size() >= 3 && in.args[2] < nv) {
                        access(mod.values[in.args[2]].type_id);
                    } else {
                        ok = false;
                    }
                } else {
                    ok = false;
                }
            }
            if (!ok) break;
        }
        if (!ok || best == ~0u || best_n * 4ull > air_type_byte_size(mod, et)) continue;
        mod.values[al.val_idx].local_alloca_elem_air_type = best;
        al.op_kind = best;
    }

    auto two_lanes32 = [&](uint32_t t) {
        if (t >= mod.types.size() || air_type_byte_size(mod, t) != 8) return false;
        if (mod.types[t].kind != AirType::Struct && mod.types[t].kind != AirType::Array) return false;
        uint8_t have[2] = {};
        bool ok = true;
        auto walk = [&](auto& self, uint32_t tt, uint64_t off, int depth) -> void {
            if (!ok || off >= 8) return;
            if (tt >= mod.types.size() || depth > 8) {
                ok = false;
                return;
            }
            const AirType& at = mod.types[tt];
            if (at.kind == AirType::Struct) {
                for (uint32_t f = 0; f < at.elems.size(); ++f) {
                    self(self, at.elems[f], off + air_struct_field_offset(mod, tt, f), depth + 1);
                }
            } else if ((at.kind == AirType::Array || at.kind == AirType::Vector) && !at.elems.empty()) {
                const uint64_t es = air_type_byte_size(mod, at.elems[0]);
                if (es == 0) {
                    ok = false;
                    return;
                }
                for (uint32_t i = 0; i < at.count && off + i * es < 8; ++i) {
                    self(self, at.elems[0], off + i * es, depth + 1);
                }
            } else if ((at.kind == AirType::Float || (at.kind == AirType::Int && at.bits == 32)) &&
                       (off & 3) == 0 && off + 4 <= 8) {
                have[off / 4] = 1;
            } else {
                ok = false;
            }
        };
        walk(walk, t, 0, 0);
        return ok && have[0] && have[1];
    };
    for (AirInst& al : mod.insts) {
        if (al.rec_code != 19 /* ALLOCA */ || al.val_idx >= nv) continue;
        const uint32_t et = mod.values[al.val_idx].local_alloca_elem_air_type;
        if (et >= mod.types.size() || mod.types[et].kind != AirType::Int || mod.types[et].bits != 64) continue;
        std::unordered_set<uint32_t> ptrs = bitcast_ptrs(al.val_idx);
        uint32_t view_t = ~0u;
        bool ok = true;
        for (const AirInst& in : mod.insts) {
            for (const auto& pi : in.phi_incoming) {
                if (pi.first >= 0 && ptrs.count(static_cast<uint32_t>(pi.first))) ok = false;
            }
            for (size_t k = 0; k < in.args.size() && ok; ++k) {
                if (!ptrs.count(in.args[k])) continue;
                if (in.rec_code == 3 /* CAST */ && in.op_kind == 11 /* BITCAST */) continue;
                if (in.rec_code == 20 /* LOAD */ && k == 0) {
                    if (in.explicit_type == et || lanes32(in.explicit_type) == 1) continue;
                    ok = false;
                } else if ((in.rec_code == 44 || in.rec_code == 24) /* STORE */ && k == 0 && in.args.size() >= 2 &&
                           in.args[1] < nv) {
                    const uint32_t vt = mod.values[in.args[1]].type_id;
                    if (vt == et || lanes32(vt) == 1) continue;
                    ok = false;
                } else if (in.rec_code == 43 /* GEP */ && k == 0 && in.args.size() >= 2 && in.args[1] < nv) {
                    const AirValue& iv = mod.values[in.args[1]];
                    if (iv.kind != AirValue::Const || iv.u_val != 0 || !two_lanes32(in.explicit_type)) {
                        ok = false;
                        continue;
                    }
                    if (view_t == ~0u) {
                        view_t = in.explicit_type;
                    } else if (view_t != in.explicit_type) {
                        ok = false;
                    }
                } else if (in.rec_code == 34 /* CALL */ && in.callee_val_idx < nv) {
                    const std::string& n = mod.values[in.callee_val_idx].name;
                    if (n.rfind("llvm.lifetime.", 0) != 0) ok = false;
                } else {
                    ok = false;
                }
            }
            if (!ok) break;
        }
        if (!ok || view_t == ~0u) continue;
        mod.values[al.val_idx].local_alloca_elem_air_type = view_t;
        al.op_kind = view_t;
    }
}

// Promotes read-only local allocas that are field-for-field copies of a `constant` (addrspace 2) buffer parameter
// (created when Apple's compiler passes a large uniform struct with arrays by value to an inlined helper function,
// and the callee spills it to a local alloca to dynamically index an array member). Rewriting the alloca's GEPs to
// index the constant parameter directly and pruning the dead copy eliminates giant register arrays and inner-loop
// stp/ldp spills (e.g. NMS SSR fs:dd3710a910dd: two 1184-byte allocas -> 36 stp / 180 ldp spills in Hi-Z march).
void promote_const_buffer_allocas(AirModule& mod, const std::string& fn_name) {
    const size_t nv = mod.values.size();
    const size_t ni = mod.insts.size();
    if (ni == 0) return;

    bool has_agg_alloca = false;
    for (const auto& ins : mod.insts) {
        if (ins.rec_code == 19 /* ALLOCA */ && ins.val_idx < nv) {
            const uint32_t et = mod.values[ins.val_idx].local_alloca_elem_air_type;
            if (et < mod.types.size() &&
                (mod.types[et].kind == AirType::Struct || mod.types[et].kind == AirType::Array)) {
                has_agg_alloca = true;
                break;
            }
        }
    }
    if (!has_agg_alloca) return;

    std::vector<int32_t> def(nv, -1);
    for (size_t i = 0; i < ni; ++i) {
        if (mod.insts[i].val_idx < nv) def[mod.insts[i].val_idx] = static_cast<int32_t>(i);
    }

    auto is_plain_const = [&](uint32_t vid) {
        if (vid >= nv) return false;
        const AirValue& v = mod.values[vid];
        return v.kind == AirValue::Const && v.ce_rec_code == 0 && !v.is_undef && v.elems.empty() &&
               v.data_words.empty();
    };

    // The value a chain of extractvalue / insertvalue ends at, or UINT32_MAX where that is only a part of a value (a
    // member of a loaded struct) and not a value of its own.
    auto resolve_agg = [&](auto& self, uint32_t vid, std::vector<uint32_t> path, int depth) -> uint32_t {
        if (depth > 96 || vid >= nv || def[vid] < 0) return path.empty() ? vid : UINT32_MAX;
        const AirInst& ins = mod.insts[static_cast<size_t>(def[vid])];
        if (ins.rec_code == 26 /* EXTRACTVAL */ && !ins.args.empty()) {
            std::vector<uint32_t> np(ins.indices.begin(), ins.indices.end());
            np.insert(np.end(), path.begin(), path.end());
            return self(self, ins.args[0], std::move(np), depth + 1);
        }
        if (ins.rec_code == 27 /* INSERTVAL */ && ins.args.size() >= 2 && !path.empty()) {
            if (ins.indices.size() <= path.size() &&
                std::equal(ins.indices.begin(), ins.indices.end(), path.begin())) {
                std::vector<uint32_t> rest(path.begin() + static_cast<std::ptrdiff_t>(ins.indices.size()), path.end());
                if (rest.empty()) return ins.args[1];
                return self(self, ins.args[1], std::move(rest), depth + 1);
            }
            if (ins.indices.size() > path.size() && std::equal(path.begin(), path.end(), ins.indices.begin())) {
                return UINT32_MAX;  // the insertion changes a part of what is asked for
            }
            return self(self, ins.args[0], std::move(path), depth + 1);
        }
        return path.empty() ? vid : UINT32_MAX;
    };

    // The instructions that use each value (arguments and phi inputs), in order: users[first_user[v] .. first_user[v + 1]).
    // Every alloca is checked against the users of its own pointers only; until 2026-12-23 each one went through all
    // instructions of the function three times, looking every argument up in two hash sets.
    std::vector<uint32_t> first_user(nv + 1, 0), users;
    auto each_operand = [&](const AirInst& ins, auto&& f) {
        for (uint32_t a : ins.args) {
            if (a < nv) f(a);
        }
        for (const auto& pi : ins.phi_incoming) {
            if (pi.first >= 0 && static_cast<size_t>(pi.first) < nv) f(static_cast<uint32_t>(pi.first));
        }
    };
    for (const AirInst& ins : mod.insts) each_operand(ins, [&](uint32_t a) { ++first_user[a + 1]; });
    for (size_t v = 0; v < nv; ++v) first_user[v + 1] += first_user[v];
    users.resize(first_user[nv]);
    {
        std::vector<uint32_t> at(first_user.begin(), first_user.end() - 1);
        for (size_t i = 0; i < ni; ++i) {
            each_operand(mod.insts[i], [&](uint32_t a) { users[at[a]++] = static_cast<uint32_t>(i); });
        }
    }
    // What a value is to the alloca being checked: a pointer into it, or a cast of its address for a lifetime marker.
    enum : uint8_t { kPtr = 1, kLifetime = 2 };
    std::vector<uint8_t> role(nv, 0);
    std::vector<uint32_t> with_role, uses;

    std::unordered_map<uint32_t, uint32_t> promote;  // alloca val_idx -> addrspace-2 Param val_idx
    std::vector<uint8_t> dead_inst(ni, 0);

    for (size_t ai = 0; ai < ni; ++ai) {
        const AirInst& ains = mod.insts[ai];
        if (ains.rec_code != 19 /* ALLOCA */ || ains.val_idx >= nv) continue;
        const uint32_t av = ains.val_idx;
        const uint32_t aet = mod.values[av].local_alloca_elem_air_type;
        if (aet >= mod.types.size() ||
            (mod.types[aet].kind != AirType::Struct && mod.types[aet].kind != AirType::Array)) {
            continue;
        }
        std::vector<size_t> dead_for_alloca;
        bool ok = true;
        uint32_t src_param = UINT32_MAX;
        int matched_stores = 0;
        // Every pointer into the alloca first (its direct GEPs, the bitcasts of lifetime markers), then the uses: the
        // instructions are in block order, not dominance order, so a use listed before the GEP that defines its
        // pointer would otherwise go unchecked.
        for (uint32_t v : with_role) role[v] = 0;
        with_role.assign(1, av);
        role[av] = kPtr;
        uses.clear();
        for (size_t w = 0; w < with_role.size(); ++w) {
            const uint32_t v = with_role[w];
            for (uint32_t u = first_user[v]; u < first_user[v + 1]; ++u) {
                uses.push_back(users[u]);
                const AirInst& ins = mod.insts[users[u]];
                if (ins.val_idx >= nv || ins.args.empty() || ins.args[0] != v || role[ins.val_idx] != 0) continue;
                if (v == av && ins.rec_code == 43 /* GEP */ && ins.explicit_type == aet) {
                    role[ins.val_idx] = kPtr;
                } else if ((v == av || role[v] == kLifetime) && ins.rec_code == 3 /* CAST */ &&
                           ins.op_kind == 11 /* BITCAST */) {
                    role[ins.val_idx] = kLifetime;
                } else {
                    continue;
                }
                with_role.push_back(ins.val_idx);
            }
        }
        std::sort(uses.begin(), uses.end());
        uses.erase(std::unique(uses.begin(), uses.end()), uses.end());
        auto is_ptr = [&](uint32_t v) { return v < nv && role[v] == kPtr; };
        auto is_lifetime = [&](uint32_t v) { return v < nv && role[v] == kLifetime; };

        for (const size_t i : uses) {
            const AirInst& ins = mod.insts[i];
            for (const auto& pi : ins.phi_incoming) {
                if (pi.first >= 0 && static_cast<size_t>(pi.first) < nv && role[static_cast<size_t>(pi.first)] != 0) {
                    ok = false;
                    break;
                }
            }
            if (!ok) break;
            bool uses_ptr = false, uses_lt = false;
            for (uint32_t a : ins.args) {
                if (is_ptr(a)) uses_ptr = true;
                if (is_lifetime(a)) uses_lt = true;
            }
            if (!uses_ptr && !uses_lt) continue;

            if (ins.rec_code == 3 /* CAST */ && ins.op_kind == 11 /* BITCAST */ && !ins.args.empty() &&
                (ins.args[0] == av || is_lifetime(ins.args[0])) && ins.val_idx < nv) {
                dead_for_alloca.push_back(i);
            } else if (ins.rec_code == 34 /* CALL */ && ins.callee_val_idx < nv &&
                       (mod.values[ins.callee_val_idx].name.rfind("llvm.lifetime.start.", 0) == 0 ||
                        mod.values[ins.callee_val_idx].name.rfind("llvm.lifetime.end.", 0) == 0)) {
                dead_for_alloca.push_back(i);
            } else if (uses_lt) {
                ok = false;
                break;
            } else if (ins.rec_code == 43 /* GEP */ && !ins.args.empty() && ins.args[0] == av && ins.val_idx < nv &&
                       ins.explicit_type == aet) {
                for (size_t k = 1; k < ins.args.size(); ++k) if (is_ptr(ins.args[k])) ok = false;
                if (!ok) break;
            } else if ((ins.rec_code == 24 || ins.rec_code == 44) /* STORE */ && ins.args.size() >= 2 &&
                       is_ptr(ins.args[0]) && ins.args[0] != av && !is_ptr(ins.args[1])) {
                const int32_t gdi = def[ins.args[0]];
                if (gdi < 0) { ok = false; break; }
                const AirInst& dst_g = mod.insts[static_cast<size_t>(gdi)];
                const uint32_t leaf = resolve_agg(resolve_agg, ins.args[1], {}, 0);
                bool store_ok = false;
                if (leaf < nv && def[leaf] >= 0 && mod.insts[static_cast<size_t>(def[leaf])].rec_code == 20 /* LOAD */) {
                    const AirInst& lins = mod.insts[static_cast<size_t>(def[leaf])];
                    if (!lins.args.empty() && lins.args[0] < nv && def[lins.args[0]] >= 0) {
                        const AirInst& src_g = mod.insts[static_cast<size_t>(def[lins.args[0]])];
                        if (src_g.rec_code == 43 && !src_g.args.empty() && src_g.explicit_type == aet &&
                            src_g.args.size() == dst_g.args.size()) {
                            const uint32_t sp = src_g.args[0];
                            if (sp < nv && mod.values[sp].kind == AirValue::Param &&
                                mod.values[sp].type_id < mod.types.size() &&
                                mod.types[mod.values[sp].type_id].kind == AirType::Pointer &&
                                mod.types[mod.values[sp].type_id].addrspace == 2) {
                                bool eq = true;
                                for (size_t k = 1; k < src_g.args.size(); ++k) {
                                    if (!is_plain_const(src_g.args[k]) || !is_plain_const(dst_g.args[k]) ||
                                        mod.values[src_g.args[k]].i_val != mod.values[dst_g.args[k]].i_val) {
                                        eq = false;
                                        break;
                                    }
                                }
                                if (eq && (src_param == UINT32_MAX || src_param == sp)) {
                                    src_param = sp;
                                    store_ok = true;
                                }
                            }
                        }
                    }
                }
                if (!store_ok) { ok = false; break; }
                dead_for_alloca.push_back(i);
                ++matched_stores;
            } else if (ins.rec_code == 20 /* LOAD */ && !ins.args.empty() && is_ptr(ins.args[0]) &&
                       ins.args[0] != av) {
                // Valid load through a GEP of `av`.
            } else {
                ok = false;
                break;
            }
        }
        if (ok && src_param != UINT32_MAX && matched_stores > 0) {
            promote[av] = src_param;
            dead_inst[ai] = 1;
            for (size_t si : dead_for_alloca) dead_inst[si] = 1;
        }
    }
    if (promote.empty()) return;
    // Rewrite every surviving GEP whose base is a promoted alloca to index the `constant` Param directly.
    uint32_t rewritten_geps = 0;
    for (size_t i = 0; i < ni; ++i) {
        if (dead_inst[i]) continue;
        AirInst& ins = mod.insts[i];
        if (ins.rec_code == 43 /* GEP */ && !ins.args.empty()) {
            if (auto it = promote.find(ins.args[0]); it != promote.end()) {
                ins.args[0] = it->second;
                ins.clamp_array_indices = true;  // the local array's index was clamped; the buffer's must be too
                ++rewritten_geps;
            }
        }
    }

    // Eliminate dead pure instructions (now-unused GEPs, extractval, insertval, and side-effect-free
    // constant-buffer LOADs that only existed to populate the promoted allocas).
    auto is_pure_dce = [](uint32_t rc) {
        return rc == 43 /* GEP */ || rc == 26 /* EXTRACTVAL */ || rc == 27 /* INSERTVAL */ || rc == 20 /* LOAD */;
    };
    uint32_t removed = 0;
    for (size_t i = 0; i < ni; ++i) removed += dead_inst[i];
    std::vector<uint32_t> use_count(nv, 0);
    for (size_t i = 0; i < ni; ++i) {
        if (dead_inst[i]) continue;
        each_operand(mod.insts[i], [&](uint32_t a) { ++use_count[a]; });
        if (mod.insts[i].callee_val_idx < nv) ++use_count[mod.insts[i].callee_val_idx];
    }
    auto removable = [&](size_t i) {
        if (dead_inst[i]) return false;
        const AirInst& ins = mod.insts[i];
        if (ins.val_idx >= nv || use_count[ins.val_idx] != 0 || !is_pure_dce(ins.rec_code)) return false;
        if (ins.rec_code != 20) return true;
        if (ins.args.empty() || ins.args[0] >= nv) return false;
        uint32_t root = ins.args[0];
        if (def[root] >= 0 && mod.insts[static_cast<size_t>(def[root])].rec_code == 43 &&
            !mod.insts[static_cast<size_t>(def[root])].args.empty()) {
            root = mod.insts[static_cast<size_t>(def[root])].args[0];
        }
        const uint32_t pt = mod.values[ins.args[0]].type_id;
        const uint32_t rpt = root < nv ? mod.values[root].type_id : 0;
        return (pt < mod.types.size() && mod.types[pt].kind == AirType::Pointer && mod.types[pt].addrspace == 2) ||
               (rpt < mod.types.size() && mod.types[rpt].kind == AirType::Pointer && mod.types[rpt].addrspace == 2);
    };
    std::vector<uint32_t> work;
    for (size_t i = 0; i < ni; ++i) {
        if (removable(i)) work.push_back(static_cast<uint32_t>(i));
    }
    while (!work.empty()) {
        const uint32_t i = work.back();
        work.pop_back();
        if (dead_inst[i]) continue;
        dead_inst[i] = 1;
        ++removed;
        each_operand(mod.insts[i], [&](uint32_t a) {
            if (--use_count[a] == 0 && def[a] >= 0 && removable(static_cast<size_t>(def[a]))) {
                work.push_back(static_cast<uint32_t>(def[a]));
            }
        });
    }

    std::vector<AirInst> kept;
    kept.reserve(ni - removed);
    for (size_t i = 0; i < ni; ++i) {
        if (!dead_inst[i]) kept.push_back(std::move(mod.insts[i]));
    }
    mod.insts = std::move(kept);
    MLR_LOGI("AIR2SPV", "%s: promoted %zu constant-buffer alloca(s) (%u GEPs rewritten, %u dead insts removed)",
             fn_name.c_str(), promote.size(), rewritten_geps, removed);
}

// Uniform constant-buffer loads hoisted into the entry block.
//
// A `constant` (addrspace 2) load at a constant offset from a uniform root (a buffer parameter, or a pointer
// loaded from constant memory at a uniform address, e.g. a cbuffer pointer out of the top-level argument buffer)
// reads the same value in every invocation. ir3 keeps such values in the constant file only when nir_opt_preamble
// can move them into the preamble, and it moves a load out of non-uniform control flow (or out of any loop) only
// when the load is ACCESS_CAN_SPECULATE, which spirv_to_nir never sets for PhysicalStorageBuffer loads. So the
// cbuffer reads inside per-pixel branches stayed in the main shader: a 64-bit root copied into a register pair, a
// round trip to memory, and the result in full per-fiber registers (fs:7249, the 1080p lighting pass: 128 such
// scalar loads in 24 blocks, 48 registers / 4 waves, log 125910).
//
// Executing them unconditionally is safe: constant memory is read-only for the whole draw / dispatch, the root is
// guarded (nil / wild roots read the null buffer's zero region, whose size covers every offset allowed here), and
// the offsets stay inside 64 KiB, the cbuffer size limit of the D3D-style code these shaders come from. Moving them
// to the end of the entry block (it dominates every block) puts them in uniform control flow, where Turnip's
// preamble pass picks them up. kHoistBudgetWords bounds the constant-file space they can claim; a load the
// preamble does not take would stay live from the top of the shader.
//
// Since v37 the pass also orders every uniform constant-load chain of the entry block (hoisted or not, also in
// single-block shaders) by load level at the top of the entry block; see the comment above kLevelBudgetWords.
//
// Checked reads (2026-12-25). Metal's shader converter reads a constant-buffer field behind a check of the buffer's length:
//     %c = icmp ugt i32 %bytes, 1203          ; %bytes = the length, read from the buffer's descriptor
//     %p = select i1 %c, ptr addrspace(2) %cbuffer, ptr addrspace(2) null
//     %v = load float, getelementptr float, ptr %p, i64 301
// The select was no uniform address here, so no such read was a uniform constant load: in a kernel it stayed behind the
// thread-in-grid branch, out of which the driver's preamble pass takes nothing, and ran in every thread (a cloud shadow
// kernel of Assassin's Creed Shadows: 25 memory reads a thread, 1 without the branch); in a fragment or vertex function it
// stayed in whatever branch or loop the game has it. Now a select between a uniform address and nil whose condition is made
// of constants, uniform constant loads and integer arithmetic of those is a uniform address, and what its condition is made
// of moves with it. The check itself stays: where it fails the load reads the null buffer, as before. What it gives is with
// kTranslatorAbCheckedAccess in metal_shaders.hpp (nearly all of the kernels' and the fragment functions' part there is
// this pass's). kTranslatorAbNoCheckedHoist takes it back. A function without such selects is translated as before.
void hoist_uniform_constant_loads(AirModule& mod, const std::string& fn_name, bool kernel) {
    // set_const_hoist(false), or MLR_NO_CONST_HOIST: each a disk cache variant of its own.
    if (!const_hoist() || (translator_env_switches() & 1u)) return;
    const bool checked = (translator_ab() & kTranslatorAbNoCheckedHoist) == 0;
    // 64 vec4 of constant file. The a7xx FS / CS constant file holds ~448-512 vec4; fs:7249 used 16 vec4 of push
    // constants + preamble and ~31 vec4 of immediates (log 125910), so the preamble takes all of them.
    constexpr uint32_t kHoistBudgetWords = 256;
    // A kernel with checked reads: its loads stand ahead of the grid branch or run in every thread, and none of that game's
    // kernels has more than 512 words of them. A fragment function with a larger budget pays in registers (8 of 106 lost
    // waves at 1024), so the other stages keep theirs.
    constexpr uint32_t kCheckedKernelBudgetWords = 1024;
    constexpr int64_t kMaxCbufferBytes = 0x10000;
    const size_t nv = mod.values.size();
    const size_t ni = mod.insts.size();
    std::vector<int32_t> def(nv, -1);
    for (size_t i = 0; i < ni; ++i) {
        const uint32_t vi = mod.insts[i].val_idx;
        if (vi < nv) def[vi] = static_cast<int32_t>(i);
    }
    auto inst_of = [&](uint32_t vid) -> const AirInst* {
        return (vid < nv && def[vid] >= 0) ? &mod.insts[static_cast<size_t>(def[vid])] : nullptr;
    };
    auto is_plain_const = [&](uint32_t vid) {
        if (vid >= nv) return false;
        const AirValue& v = mod.values[vid];
        return v.kind == AirValue::Const && v.ce_rec_code == 0 && !v.is_undef && v.elems.empty() &&
               v.data_words.empty();
    };
    auto type_kind = [&](uint32_t tid) { return tid < mod.types.size() ? mod.types[tid].kind : AirType::Void; };
    auto is_select = [](const AirInst& in) { return (in.rec_code == 29 || in.rec_code == 5) && in.args.size() >= 3; };
    auto null_ptr = [&](uint32_t x) {
        return x < nv && mod.values[x].kind == AirValue::Const && mod.values[x].is_null && !mod.values[x].is_undef &&
               type_kind(mod.values[x].type_id) == AirType::Pointer;
    };
    // Address space of a pointer value (GEP values carry their source element type, so look through to the base; a select
    // has the type of its first value, which may be such an address).
    auto ptr_as = [&](auto& self, uint32_t vid, int depth) -> int {
        if (vid >= nv || depth > 16) return -1;
        if (const AirInst* d = inst_of(vid); d != nullptr && d->rec_code == 43 /* GEP */ && !d->args.empty()) {
            return self(self, d->args[0], depth + 1);
        } else if (checked && d != nullptr && is_select(*d) && null_ptr(d->args[1]) && !null_ptr(d->args[0])) {
            return self(self, d->args[0], depth + 1);
        }
        const uint32_t t = mod.values[vid].type_id;
        return type_kind(t) == AirType::Pointer ? static_cast<int>(mod.types[t].addrspace) : -1;
    };
    // Byte offset of a constant-index GEP from its base (false when an index is not a constant).
    auto gep_const_offset = [&](const AirInst& g, int64_t& off) -> bool {
        uint32_t cur = g.explicit_type;
        for (size_t k = 1; k < g.args.size(); ++k) {
            if (!is_plain_const(g.args[k])) return false;
            const AirValue& iv = mod.values[g.args[k]];
            if (k == 1) {
                off += iv.i_val * static_cast<int64_t>(air_type_byte_size(mod, cur));
                continue;
            }
            if (cur >= mod.types.size()) return false;
            const AirType& ct = mod.types[cur];
            if (ct.kind == AirType::Struct) {
                const uint32_t f = static_cast<uint32_t>(iv.u_val);
                if (f >= ct.elems.size()) return false;
                off += static_cast<int64_t>(air_struct_field_offset(mod, cur, f));
                cur = ct.elems[f];
            } else if ((ct.kind == AirType::Array || ct.kind == AirType::Vector) && !ct.elems.empty()) {
                off += iv.i_val * static_cast<int64_t>(air_type_byte_size(mod, ct.elems[0]));
                cur = ct.elems[0];
            } else {
                return false;
            }
        }
        return true;
    };
    // Uniform constant-memory address: (root, byte offset from root). Roots are buffer parameters and pointers
    // loaded from constant memory at a uniform address.
    std::vector<uint8_t> memo(nv, 0);  // 0 unknown, 1 uniform, 2 not
    std::vector<int64_t> memo_off(nv, 0);
    std::function<bool(uint32_t, int)> uniform_val;  // set below: it needs uniform_const_load
    uint32_t n_checks = 0;  // selects that are uniform addresses
    auto uniform_addr = [&](auto& self, uint32_t vid, int depth) -> bool {
        if (vid >= nv || depth > 32) return false;
        if (memo[vid] != 0) return memo[vid] == 1;
        bool ok = false;
        int64_t off = 0;
        const AirValue& v = mod.values[vid];
        if (v.kind == AirValue::Param) {
            ok = type_kind(v.type_id) == AirType::Pointer && mod.types[v.type_id].addrspace == 2;
        } else if (const AirInst* d = inst_of(vid); d != nullptr && !d->args.empty()) {
            if (d->rec_code == 43 /* GEP */) {
                ok = self(self, d->args[0], depth + 1) && gep_const_offset(*d, off);
                if (ok) off += memo_off[d->args[0]];
            } else if (checked && is_select(*d) && null_ptr(d->args[0]) != null_ptr(d->args[1])) {
                // The converter's check: the buffer or nil. Uniform when what decides is.
                const uint32_t p = null_ptr(d->args[1]) ? d->args[0] : d->args[1];
                memo[vid] = 2;  // while it is worked out
                ok = self(self, p, depth + 1) && uniform_val(d->args[2], depth + 1);
                if (ok) {
                    off = memo_off[p];
                    ++n_checks;
                }
            } else if (d->rec_code == 3 /* CAST */ && d->op_kind == 11 /* BITCAST */ &&
                       type_kind(d->explicit_type) == AirType::Pointer) {
                ok = self(self, d->args[0], depth + 1);
                if (ok) off = memo_off[d->args[0]];
            } else if (d->rec_code == 20 /* LOAD */ && type_kind(d->explicit_type) == AirType::Pointer &&
                       ptr_as(ptr_as, d->args[0], 0) == 2) {
                // A pointer read from constant memory at a uniform address is a new root.
                ok = self(self, d->args[0], depth + 1) && memo_off[d->args[0]] >= 0 &&
                     memo_off[d->args[0]] + 8 <= kMaxCbufferBytes;
            }
        }
        memo[vid] = ok ? 1 : 2;
        memo_off[vid] = off;
        return ok;
    };
    // Words of a hoistable load result (0: not a scalar / small vector / pointer).
    auto load_words = [&](uint32_t tid) -> uint32_t {
        if (tid >= mod.types.size()) return 0;
        const AirType& t = mod.types[tid];
        switch (t.kind) {
            case AirType::Int:
            case AirType::Float:
            case AirType::Half:
            case AirType::Double:
                return t.bits > 32 || t.kind == AirType::Double ? 2u : 1u;
            case AirType::Pointer:
                return 2;
            case AirType::Vector: {
                const uint64_t bytes = air_type_byte_size(mod, tid);
                if (t.elems.empty() || bytes > 16) return 0;
                const AirType::Kind ek = type_kind(t.elems[0]);
                if (ek != AirType::Int && ek != AirType::Float && ek != AirType::Half) return 0;
                return static_cast<uint32_t>((bytes + 3) / 4);
            }
            default:
                return 0;
        }
    };

    // A load of `w` words from constant memory at a uniform address within the cbuffer limit (scalar, small vector or
    // pointer result).
    auto uniform_const_load = [&](const AirInst& in) -> bool {
        if (in.rec_code != 20 /* LOAD */ || in.args.empty() || in.val_idx >= nv) return false;
        const uint32_t w = load_words(in.explicit_type);
        if (w == 0 || ptr_as(ptr_as, in.args[0], 0) != 2 || !uniform_addr(uniform_addr, in.args[0], 0)) return false;
        const int64_t off = memo_off[in.args[0]];
        return off >= 0 && off + 4 * static_cast<int64_t>(w) <= kMaxCbufferBytes;
    };
    // An integer that is the same in every invocation: a constant, a uniform constant load, and what trunc / zext / sext,
    // add / sub / mul, the shifts, and / or / xor and the integer comparisons make of such (nothing that can trap).
    std::vector<uint8_t> uval(nv, 0);  // 0 unknown, 1 uniform, 2 not
    auto int_like = [&](uint32_t vid) {
        const AirType::Kind k = vid < nv ? type_kind(mod.values[vid].type_id) : AirType::Void;
        return k == AirType::Int || k == AirType::Bool;
    };
    uniform_val = [&](uint32_t vid, int depth) -> bool {
        if (vid >= nv || depth > 48) return false;
        if (uval[vid] != 0) return uval[vid] == 1;
        bool ok = false;
        const AirValue& v = mod.values[vid];
        if (v.kind == AirValue::Const) {
            ok = int_like(vid) && !v.is_undef && v.ce_rec_code == 0 && v.elems.empty() && v.data_words.empty();
        } else if (const AirInst* d = inst_of(vid); d != nullptr) {
            uval[vid] = 2;  // while it is worked out
            if (d->rec_code == 20 /* LOAD */) {
                ok = int_like(vid) && uniform_const_load(*d);
            } else if (d->rec_code == 3 /* CAST */ && d->op_kind <= 2 /* trunc, zext, sext */ && d->args.size() == 1 && int_like(vid)) {
                ok = uniform_val(d->args[0], depth + 1);
            } else if (d->rec_code == 2 /* BINOP */ && d->args.size() == 2 && int_like(vid) &&
                       (d->op_kind <= 2 /* add, sub, mul */ || (d->op_kind >= 7 && d->op_kind <= 12) /* shl .. xor */)) {
                ok = uniform_val(d->args[0], depth + 1) && uniform_val(d->args[1], depth + 1);
            } else if ((d->rec_code == 28 || d->rec_code == 9) /* CMP */ && d->args.size() == 2 && d->op_kind >= 32 /* integers */ &&
                       int_like(d->args[0])) {
                ok = uniform_val(d->args[0], depth + 1) && uniform_val(d->args[1], depth + 1);
            }
        }
        uval[vid] = ok ? 1 : 2;
        return ok;
    };
    // What may stand in a chain: an address, a load, and (checked reads) what a check is made of.
    auto chain_member = [&](const AirInst& in) {
        if (in.val_idx >= nv) return false;
        if (in.rec_code == 20 /* LOAD */) return uniform_const_load(in);
        if (in.rec_code == 43 /* GEP */ || (in.rec_code == 3 /* CAST */ && in.op_kind == 11 /* BITCAST */) || is_select(in)) {
            return uniform_addr(uniform_addr, in.val_idx, 0);
        }
        return uniform_val(in.val_idx, 0);
    };

    std::vector<uint8_t> hoist(ni, 0);
    uint32_t n_loads = 0, n_words = 0;
    // Marks the not-yet-hoisted address chain of `vid` (outside the entry block); returns the load words it adds
    // (UINT32_MAX: something in it may not move).
    auto chain_words = [&](auto& self, uint32_t vid, std::vector<int32_t>& out, int depth) -> uint32_t {
        if (depth > 32) return 0;
        const AirInst* d = inst_of(vid);
        if (d == nullptr || d->bb_idx == 0) return 0;
        const int32_t ii = def[vid];
        if (hoist[static_cast<size_t>(ii)] || std::find(out.begin(), out.end(), ii) != out.end()) return 0;
        uint32_t w = d->rec_code == 20 /* LOAD */ ? load_words(d->explicit_type) : 0;
        if (!checked) {
            if (!d->args.empty()) w += self(self, d->args[0], out, depth + 1);
        } else {
            // A select brings its condition, and that what it is made of.
            if (!chain_member(*d)) return UINT32_MAX;
            for (size_t a = 0; a < d->args.size(); ++a) {
                const uint32_t more = self(self, d->args[a], out, depth + 1);
                if (more == UINT32_MAX) return UINT32_MAX;
                w += more;
            }
        }
        out.push_back(ii);
        return w;
    };
    // The budget of loads brought in from other blocks. A kernel's is the larger one from its first chain with a check on.
    uint32_t budget = kHoistBudgetWords;
    bool larger = false;
    auto budget_of = [&](const std::vector<int32_t>& chain) {
        if (kernel && checked && !larger) {
            for (const int32_t c : chain) {
                if (is_select(mod.insts[static_cast<size_t>(c)])) {
                    larger = true;
                    budget += kCheckedKernelBudgetWords - kHoistBudgetWords;
                    break;
                }
            }
        }
        return budget;
    };
    if (mod.num_bbs > 1) {
        for (size_t i = 0; i < ni; ++i) {
            const AirInst& in = mod.insts[i];
            if (in.bb_idx == 0 || hoist[i] || !uniform_const_load(in)) continue;
            std::vector<int32_t> chain;
            const uint32_t cw = chain_words(chain_words, in.val_idx, chain, 0);
            if (cw == UINT32_MAX || cw > budget_of(chain)) continue;
            budget -= cw;
            n_words += cw;
            for (int32_t c : chain) {
                hoist[static_cast<size_t>(c)] = 1;
                if (mod.insts[static_cast<size_t>(c)].rec_code == 20 /* LOAD */) ++n_loads;
            }
        }
    }

    // Entry-block terminator (the entry block is the leading run of bb_idx 0 instructions).
    int32_t term = -1;
    for (size_t i = 0; i < ni && mod.insts[i].bb_idx == 0; ++i) {
        const uint32_t rc = mod.insts[i].rec_code;
        if (rc == 10 /* RET */ || rc == 11 /* BR */ || rc == 12 /* SWITCH */ || rc == 15 /* UNREACHABLE */) {
            term = static_cast<int32_t>(i);
        }
    }
    if (term < 0) return;

    // Level ordering of the uniform constant-load chains (0.1.92). Argument-buffer code chases pointers
    // (buffer -> argument buffer -> nested argument buffer -> cbuffer), and the AIR interleaves the levels: load a
    // pointer from A, dereference it, load the next field of A, dereference that, ... Turnip moves these uniform loads
    // into the preamble, which one fiber runs per draw before any wave of the draw, and ir3 issues them in that
    // program order with a (sy) wait before each dependent use. Fields of A that were ready after the first round
    // were requested in rounds 3, 4 and 5 (fs:ebb0b26502a1: A+0, A+88, A+64), so the preamble waited 9-14 memory
    // round trips per FS and 6-11 per VS (IR3 dumps of 15 pipelines). That chain is the fixed per-draw cost of the
    // G-buffer: 5.7 us per draw on top of 1.4 ns per vertex (log 185457; shadow draws without FS: 2 us). Placing
    // every chain member right after the chain members it depends on, level by level (all loads whose address
    // needs k loaded pointers before those needing k + 1), makes each preamble round issue every load that is
    // already addressable, so the number of rounds becomes the real pointer depth.
    //
    // Chain members: entry-block instructions whose value is a uniform constant address (GEP / pointer bitcast /
    // pointer loaded from constant memory) or a uniform constant load, plus the hoisted instructions. They depend
    // only on parameters, constants and each other, and constant memory is read-only for the draw, so moving them to
    // the top of the entry block keeps the semantics. Their values become live from the top of the shader; the
    // preamble normally takes them, and kLevelBudgetWords bounds the data loads moved (pointer loads are always
    // moved: they set the depth).
    constexpr uint32_t kLevelBudgetWords = 256;
    std::vector<uint8_t> in_c(ni, 0);
    auto is_ptr_value_inst = [&](const AirInst& in) {
        if (in.val_idx >= nv) return false;
        // GEP values carry their source element type, not a pointer type: uniform_addr checks the base and the
        // constant offsets (GEP) or the pointer result type (bitcast).
        if (in.rec_code == 43 /* GEP */ || (in.rec_code == 3 /* CAST */ && in.op_kind == 11 /* BITCAST */) || (checked && is_select(in))) {
            return uniform_addr(uniform_addr, in.val_idx, 0);
        }
        return false;
    };
    uint32_t leaf_words = 0;
    for (int32_t i = 0; i < term; ++i) {
        const AirInst& in = mod.insts[static_cast<size_t>(i)];
        if (uniform_const_load(in)) {
            in_c[static_cast<size_t>(i)] = 1;
            if (type_kind(in.explicit_type) != AirType::Pointer) leaf_words += load_words(in.explicit_type);
        } else if (is_ptr_value_inst(in)) {
            in_c[static_cast<size_t>(i)] = 1;
        }
    }
    // Checked reads: what the condition of a member select is made of. The integers of the entry block among it become
    // members (those of other blocks are in the hoisted chains), the data loads among it are `needed`: without them the
    // select would stay where it is, and every address and load behind it.
    std::vector<uint8_t> needed(ni, 0);
    bool checks = false;  // the function has member selects
    if (checked && n_checks != 0) {
        std::vector<uint32_t> work;
        for (size_t i = 0; i < ni; ++i) {
            if ((in_c[i] || hoist[i]) && is_select(mod.insts[i])) work.push_back(mod.insts[i].args[2]);
        }
        checks = !work.empty();
        while (!work.empty()) {
            const uint32_t v = work.back();
            work.pop_back();
            if (v >= nv || def[v] < 0 || needed[static_cast<size_t>(def[v])]) continue;
            const size_t d = static_cast<size_t>(def[v]);
            needed[d] = 1;
            const AirInst& in = mod.insts[d];
            if (in.rec_code == 20 /* LOAD */) continue;  // a member by itself, and so is its address
            if (static_cast<int32_t>(d) < term && uniform_val(in.val_idx, 0)) in_c[d] = 1;
            for (const uint32_t a : in.args) work.push_back(a);
        }
    }
    const uint32_t level_budget = kernel && checks ? kCheckedKernelBudgetWords : kLevelBudgetWords;
    if (leaf_words + n_words > level_budget && checks) {
        // Too much data to keep live from the top. The loads are kept in their order until the budget is used up, those a
        // check needs first: dropping all of them, as below, would drop every check and what stands behind it.
        uint32_t left = level_budget > n_words ? level_budget - n_words : 0;
        for (int pass = 0; pass < 2; ++pass) {
            for (int32_t i = 0; i < term; ++i) {
                const size_t ii = static_cast<size_t>(i);
                const AirInst& in = mod.insts[ii];
                if (!in_c[ii] || in.rec_code != 20 /* LOAD */ || type_kind(in.explicit_type) == AirType::Pointer) continue;
                if ((pass == 0) != (needed[ii] != 0)) continue;
                const uint32_t w = load_words(in.explicit_type);
                if (w <= left) {
                    left -= w;
                } else {
                    in_c[ii] = 0;
                }
            }
        }
    } else if (leaf_words + n_words > level_budget) {
        // Too much data to keep live from the top: move only the pointer skeleton (pointer loads and addresses).
        for (int32_t i = 0; i < term; ++i) {
            const AirInst& in = mod.insts[static_cast<size_t>(i)];
            if (in_c[static_cast<size_t>(i)] && in.rec_code == 20 /* LOAD */ && type_kind(in.explicit_type) != AirType::Pointer) {
                in_c[static_cast<size_t>(i)] = 0;
            }
        }
    }
    for (size_t i = 0; i < ni; ++i) {
        if (hoist[i]) in_c[i] = 1;
    }
    // Closure: a member whose operand is an instruction outside the set stays where it is (fixpoint).
    for (bool changed = true; changed;) {
        changed = false;
        for (size_t i = 0; i < ni; ++i) {
            if (!in_c[i]) continue;
            for (uint32_t a : mod.insts[i].args) {
                if (a < nv && def[a] >= 0 && !in_c[static_cast<size_t>(def[a])]) {
                    in_c[i] = 0;
                    hoist[i] = 0;
                    changed = true;
                    break;
                }
            }
        }
    }
    // Level = number of loads on the longest operand path (a load is one level above its address).
    std::vector<int32_t> level(ni, -1);
    auto level_of = [&](auto& self, size_t ii, int depth) -> int32_t {
        if (level[ii] >= 0 || depth > 64) return std::max<int32_t>(level[ii], 0);
        int32_t lv = 0;
        for (uint32_t a : mod.insts[ii].args) {
            if (a < nv && def[a] >= 0 && in_c[static_cast<size_t>(def[a])]) {
                lv = std::max(lv, self(self, static_cast<size_t>(def[a]), depth + 1));
            }
        }
        if (mod.insts[ii].rec_code == 20 /* LOAD */) ++lv;
        level[ii] = lv;
        return lv;
    };
    int32_t max_level = 0;
    size_t n_c = 0;
    for (size_t i = 0; i < ni; ++i) {
        if (!in_c[i]) continue;
        max_level = std::max(max_level, level_of(level_of, i, 0));
        ++n_c;
    }
    if (n_c == 0) return;

    // New order: chain members by level (operands first, original order within a level), the rest of the entry
    // block, the entry terminator, the other blocks without the hoisted instructions.
    std::vector<uint32_t> order;
    order.reserve(ni);
    std::vector<uint8_t> placed(ni, 0);
    auto place = [&](auto& self, uint32_t ii) -> void {
        if (placed[ii]) return;
        placed[ii] = 1;
        for (uint32_t a : mod.insts[ii].args) {
            if (a < nv && def[a] >= 0 && in_c[static_cast<size_t>(def[a])]) self(self, static_cast<uint32_t>(def[a]));
        }
        order.push_back(ii);
    };
    for (int32_t lv = 0; lv <= max_level; ++lv) {
        for (size_t i = 0; i < ni; ++i) {
            if (in_c[i] && level[i] == lv) place(place, static_cast<uint32_t>(i));
        }
    }
    for (int32_t i = 0; i < term; ++i) {
        if (!in_c[static_cast<size_t>(i)]) order.push_back(static_cast<uint32_t>(i));
    }
    order.push_back(static_cast<uint32_t>(term));
    for (size_t i = static_cast<size_t>(term) + 1; i < ni; ++i) {
        if (!in_c[i]) order.push_back(static_cast<uint32_t>(i));
    }
    if (order.size() != ni) return;  // defensive: never drop or duplicate an instruction
    std::vector<AirInst> insts = std::move(mod.spare_insts);
    insts.clear();
    insts.reserve(ni);
    for (uint32_t ii : order) {
        insts.push_back(std::move(mod.insts[ii]));
        if (in_c[ii]) insts.back().bb_idx = 0;
    }
    mod.insts.swap(insts);
    insts.clear();
    mod.spare_insts = std::move(insts);
    mod.entry_uniform_prefix = static_cast<uint32_t>(n_c);  // `order` starts with exactly the n_c chain members
    MLR_LOGD("AIR2SPV", "%s: hoisted %u uniform constant loads (%u words) into the entry block; %zu chain members in %d "
             "load levels moved to its top", fn_name.c_str(), n_loads, n_words, n_c, max_level);
}

}  // namespace machlator::gfx::metal::air
