// Mesh and object functions: AIR !air.mesh / !air.object -> SPIR-V MeshEXT / TaskEXT (SPV_EXT_mesh_shader).
//
// Both are compute functions with something added, so AirLowering lowers them as ShaderStage::Compute (threadgroup memory,
// barriers, SIMD-group functions, atomics) with mesh_kind set, and the few places where they differ ask for mesh_kind. What
// is only theirs is here: the outputs, the payload, the counts.
//
// The two APIs disagree about counts and indices, so a pass over the decoded module (mesh_plan) settles them first:
//   - Metal's set_primitive_count may stand anywhere and is usually called by one thread; OpSetMeshOutputsEXT runs once, in
//     every thread, before the first output is written. The pass looks for a block that all threads of the threadgroup go
//     through together, after the count and before the outputs. Where there is none, but the count is made of nothing the other
//     threads have a part in, it is worked out at the start (CountAhead). Else the function announces its limits there and the
//     primitives above the count are made empty at the end.
//   - Metal sets indices one by one, from any thread; Vulkan takes a primitive's indices as a whole. They are gathered in
//     threadgroup memory and written after the last of them, or at once where one thread has all of a primitive's.
//   - OpEmitMeshTasksEXT ends the task shader; the grid Metal's object function sets on the way is kept until then.
//
// The files and marked parts of the translator that concern mesh functions alone have a number of their own
// (tools/translator_id.py mesh_translator_id), so a change here does not empty the shader cache of games without them.

#include "air_lower.hpp"

#include <algorithm>
#include <functional>
#include <map>
#include <unordered_map>
#include <unordered_set>

#include "../../core/logger.hpp"

namespace machlator::gfx::metal::air {
namespace {

constexpr uint32_t kCapMeshShadingEXT = 5283;
constexpr uint32_t kStorageTaskPayload = 5402;
constexpr uint32_t kDecPerPrimitive = 5271;
constexpr uint32_t kOpEmitMeshTasks = 5294;
constexpr uint32_t kOpSetMeshOutputs = 5295;
constexpr uint32_t kBuiltInPointIndices = 5294, kBuiltInLineIndices = 5295, kBuiltInTriangleIndices = 5296;
constexpr uint32_t kBuiltInCullPrimitive = 5299;

// Instructions the pass puts into the module (AirInst::rec_code; LLVM's own end far below).
enum MeshRec : uint32_t {
    kNop = 1000,
    kCountInit,      // threadgroup copy of the count / grid = 0, then a barrier
    kCountStore,     // args[0] -> the threadgroup copy
    kSetOutputs,     // OpSetMeshOutputsEXT: args[0] primitives; none: no primitives; args[1] vertices; none: the limit
    kSetOutputsWg,   // the same from the threadgroup copy, after a barrier
    kSetOutputsMax,  // the limits
    kPutIndices,     // a barrier, then the gathered indices go to the output
    kPutPrimitive,   // primitive args[0] has the indices args[1 ..]
};

struct Cfg {
    uint32_t n = 0;  // blocks; number n stands for the end of the function
    std::vector<std::vector<uint32_t>> succ, pred;
    std::vector<uint32_t> idom, ipdom;
    std::vector<std::vector<uint8_t>> after;  // after[b][t]: a thread that leaves b can come to t

    static std::vector<uint32_t> dominators(uint32_t count, uint32_t root, const std::vector<std::vector<uint32_t>>& s,
                                            const std::vector<std::vector<uint32_t>>& p) {
        std::vector<uint32_t> order, num(count, UINT32_MAX);
        std::vector<std::pair<uint32_t, size_t>> st{{root, 0}};
        std::vector<uint8_t> seen(count, 0);
        seen[root] = 1;
        while (!st.empty()) {
            const uint32_t b = st.back().first;
            if (st.back().second < s[b].size()) {
                const uint32_t t = s[b][st.back().second++];
                if (!seen[t]) {
                    seen[t] = 1;
                    st.push_back({t, 0});
                }
            } else {
                num[b] = static_cast<uint32_t>(order.size());
                order.push_back(b);
                st.pop_back();
            }
        }
        std::vector<uint32_t> dom(count, UINT32_MAX);
        dom[root] = root;
        for (bool changed = true; changed;) {
            changed = false;
            for (size_t i = order.size(); i-- > 0;) {
                const uint32_t b = order[i];
                if (b == root) continue;
                uint32_t d = UINT32_MAX;
                for (uint32_t q : p[b]) {
                    if (dom[q] == UINT32_MAX) continue;
                    if (d == UINT32_MAX) {
                        d = q;
                        continue;
                    }
                    uint32_t a = q;
                    while (a != d) {
                        while (num[a] < num[d]) a = dom[a];
                        while (num[d] < num[a]) d = dom[d];
                    }
                }
                if (d != dom[b]) {
                    dom[b] = d;
                    changed = true;
                }
            }
        }
        return dom;
    }

    explicit Cfg(const AirModule& mod) : n(std::max(1u, mod.num_bbs)) {
        succ.resize(n + 1);
        pred.resize(n + 1);
        for (const AirInst& in : mod.insts) {
            if (in.bb_idx >= n) continue;
            auto& s = succ[in.bb_idx];
            auto to = [&](uint32_t t) {
                if (t < n && std::find(s.begin(), s.end(), t) == s.end()) s.push_back(t);
            };
            if (in.rec_code == 11 /* BR */) {
                if (!in.args.empty()) to(in.args[0]);
                if (in.args.size() >= 3) to(in.args[1]);
            } else if (in.rec_code == 12 /* SWITCH */ && in.args.size() >= 2) {
                to(in.args[1]);
                for (const auto& c : in.switch_cases) to(c.second);
            } else if (in.rec_code == 10 /* RET */) {
                s.push_back(n);
            }
        }
        for (uint32_t b = 0; b < n; ++b) {
            for (uint32_t t : succ[b]) pred[t].push_back(b);
        }
        idom = dominators(n + 1, 0, succ, pred);
        ipdom = dominators(n + 1, n, pred, succ);
        after.assign(n + 1, std::vector<uint8_t>(n + 1, 0));
        for (uint32_t b = 0; b < n; ++b) {
            std::vector<uint32_t> q(succ[b].begin(), succ[b].end());
            while (!q.empty()) {
                const uint32_t t = q.back();
                q.pop_back();
                if (after[b][t]) continue;
                after[b][t] = 1;
                q.insert(q.end(), succ[t].begin(), succ[t].end());
            }
        }
    }
    bool dominates(uint32_t a, uint32_t b) const {
        while (b != a) {
            if (b >= idom.size() || idom[b] == UINT32_MAX || idom[b] == b) return false;
            b = idom[b];
        }
        return true;
    }
    bool in_loop(uint32_t b) const { return after[b][b] != 0; }
    uint32_t next_postdom(uint32_t b) const { return ipdom[b] == b || ipdom[b] == UINT32_MAX ? n : ipdom[b]; }
};

AirInst make_inst(uint32_t rec, uint32_t bb, uint32_t arg = ~0u) {
    AirInst in;
    in.rec_code = rec;
    in.bb_idx = bb;
    in.val_idx = ~0u;
    if (arg != ~0u) in.args.push_back(arg);
    return in;
}

using Insertions = std::vector<std::pair<uint32_t, AirInst>>;  // before this instruction

void insert_all(AirModule& mod, Insertions& put) {
    if (put.empty()) return;
    std::stable_sort(put.begin(), put.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<AirInst> all;
    all.reserve(mod.insts.size() + put.size());
    size_t p = 0;
    for (uint32_t i = 0; i < mod.insts.size(); ++i) {
        for (; p < put.size() && put[p].first == i; ++p) all.push_back(std::move(put[p].second));
        all.push_back(std::move(mod.insts[i]));
    }
    mod.insts = std::move(all);
}

}  // namespace

// The function's code with the functions it calls in it, as begin() has it for the other stages.
bool AirLowering::mesh_decode() {
    if (!decode_air_module(*mesh_fn, mod, out_error)) return false;
    split_resource_array_params(mod);
    if (!inline_module_functions(mod, *mesh_fn, out_error)) return false;
    if (linked != nullptr) {
        if (!stage_in_link(mod, *linked, out_error, linked_uses)) return false;
        linked = nullptr;  // from here on it means a ray tracing kernel
        linked_uses = nullptr;
    }
    mod.stage = ShaderStage::Compute;
    return true;
}

uint32_t AirLowering::mesh_md_u32(uint32_t id) const {
    if (id == 0 || id > mod.md_nodes.size() || !mod.md_nodes[id - 1].is_val) return 0;
    const uint32_t vid = mod.md_nodes[id - 1].val_idx;
    return vid < mod.values.size() ? static_cast<uint32_t>(mod.values[vid].u_val) : 0;
}

const std::string& AirLowering::mesh_md_str(uint32_t id) const {
    static const std::string empty;
    return id == 0 || id > mod.md_nodes.size() ? empty : mod.md_nodes[id - 1].str;
}

// !{!"air.mesh_type_info", !vertex fields, !primitive fields, i32 max vertices, i32 max primitives, !"air.triangle"}
bool AirLowering::mesh_read_type() {
    const AirMdNode* info = nullptr;
    for (const AirMdNode& n : mod.md_nodes) {
        if (n.elems.size() >= 6 && mesh_md_str(n.elems[0]) == "air.mesh_type_info") {
            info = &n;
            break;
        }
    }
    if (info == nullptr) {
        out_error = "Mesh function without air.mesh_type_info";
        return false;
    }
    auto fields = [&](uint32_t id, bool primitive) {
        if (id == 0 || id > mod.md_nodes.size()) return;
        for (uint32_t f : mod.md_nodes[id - 1].elems) {
            if (f == 0 || f > mod.md_nodes.size()) continue;
            const AirMdNode& md = mod.md_nodes[f - 1];
            MeshField mf;
            mf.primitive = primitive;
            for (size_t k = 0; k < md.elems.size(); ++k) {
                const std::string& s = mesh_md_str(md.elems[k]);
                const uint32_t next = k + 1 < md.elems.size() ? md.elems[k + 1] : 0;
                if (s == "air.mesh_vertex_data" || s == "air.mesh_primitive_data") {
                    mf.semantic = "data";
                    mf.index = mesh_md_u32(next);
                } else if (s == "air.arg_type_name") {
                    mf.type_name = mesh_md_str(next);
                    ++k;
                } else if (s == "air.arg_name") {
                    ++k;
                } else if (s == "air.invariant") {
                    mf.invariant = true;
                } else if (s == "air.clip_distance_array_size") {
                    mf.clip_count = mesh_md_u32(next);
                } else if (s.size() > 6 && s.rfind("user(", 0) == 0 && s.back() == ')') {
                    mf.user_name = s.substr(5, s.size() - 6);
                } else if (s.rfind("generated(", 0) == 0) {
                    mf.user_name = s;
                } else if (mf.semantic.empty() && s.rfind("air.", 0) == 0) {
                    mf.semantic = s;
                }
            }
            mesh_fields.push_back(std::move(mf));
        }
    };
    fields(info->elems[1], false);
    fields(info->elems[2], true);
    mesh_max_verts = mesh_md_u32(info->elems[3]);
    mesh_max_prims = mesh_md_u32(info->elems[4]);
    const std::string& topo = mesh_md_str(info->elems[5]);
    mesh_corners = topo == "air.triangle" ? 3u : topo == "air.line" ? 2u : topo == "air.point" ? 1u : 0u;
    if (mesh_corners == 0 || mesh_max_verts == 0 || mesh_max_prims == 0) {
        out_error = "Mesh of an unknown kind (" + topo + ", " + std::to_string(mesh_max_verts) + " vertices, " +
                    std::to_string(mesh_max_prims) + " primitives)";
        return false;
    }
    return true;
}

// See the head of the file. Runs after the module passes, before the lowering looks at the blocks.
bool AirLowering::mesh_plan() {
    const bool mesh = mesh_kind == MeshKind::Mesh;
    if (mesh && !mesh_read_type()) return false;
    // One way out for all returns: threads that leave early meet the others there.
    if (std::count_if(mod.insts.begin(), mod.insts.end(), [](const AirInst& in) { return in.rec_code == 10 /* RET */; }) > 1) {
        const uint32_t out = std::max(1u, mod.num_bbs);
        for (AirInst& in : mod.insts) {
            if (in.rec_code == 10) in = make_inst(11 /* BR */, in.bb_idx, out);
        }
        mod.insts.push_back(make_inst(10, out));
        mod.num_bbs = out + 1;
    }
    const Cfg g(mod);
    std::vector<int32_t> def(mod.values.size(), -1);
    std::vector<uint32_t> counts, outs, idxs, rets;  // instructions
    std::vector<uint32_t> first(g.n, UINT32_MAX);    // per block: its first instruction after the phis
    std::vector<uint32_t> term(g.n, UINT32_MAX);
    std::vector<uint8_t> uniform(g.n + 1, 0);  // blocks the threadgroup goes through as a whole
    for (uint32_t i = 0; i < mod.insts.size(); ++i) {
        const AirInst& in = mod.insts[i];
        if (in.val_idx != ~0u && in.val_idx < def.size()) def[in.val_idx] = static_cast<int32_t>(i);
        if (in.bb_idx >= g.n) continue;
        const uint32_t rc = in.rec_code;
        if (rc != 16 /* PHI */ && first[in.bb_idx] == UINT32_MAX && i >= mod.entry_uniform_prefix) first[in.bb_idx] = i;
        if (rc == 10 /* RET */) rets.push_back(i);
        if (rc == 10 || rc == 11 /* BR */ || rc == 12 /* SWITCH */ || rc == 15 /* UNREACHABLE */) term[in.bb_idx] = i;
        if (rc != 34 /* CALL */ || in.callee_val_idx >= mod.values.size()) continue;
        const std::string& n = mod.values[in.callee_val_idx].name;
        if (n.rfind("air.wg.barrier", 0) == 0) uniform[in.bb_idx] = 1;  // every thread has to come here, in Metal too
        if (n.rfind(mesh ? "air.set_primitive_count_mesh" : "air.set_threadgroups_per_grid_mesh", 0) == 0) {
            counts.push_back(i);
        } else if (mesh && n.rfind("air.set_ind", 0) == 0) {
            idxs.push_back(i);
        } else if (mesh && n.rfind("air.set_", 0) == 0 && n.find("_mesh") != std::string::npos) {
            outs.push_back(i);
        }
    }
    const uint32_t start = first[0];
    if (rets.empty() || start == UINT32_MAX) {
        out_error = "Mesh / object function that never returns";
        return false;
    }
    // Is this value the same in all threads of the threadgroup?
    std::vector<int8_t> same_known(mod.values.size(), -1);
    std::function<bool(uint32_t, int)> same = [&](uint32_t x, int depth) -> bool {
        if (x >= mod.values.size() || depth > 200) return false;
        if (same_known[x] >= 0) return same_known[x] != 0;
        same_known[x] = 0;  // what depends on itself (a loop's counter) is not
        const AirValue& v = mod.values[x];
        if (v.kind == AirValue::Param) {
            for (const AirParamMeta& pm : mod.param_meta) {
                if (pm.arg_idx != v.param_idx) continue;
                return (same_known[x] = pm.semantic == "air.threadgroup_position_in_grid" || pm.semantic == "air.threadgroups_per_grid" ||
                                        pm.semantic == "air.threads_per_threadgroup" || pm.semantic == "air.payload" ||
                                        pm.semantic == "air.buffer" || pm.semantic == "air.indirect_buffer") != 0;
            }
            return false;
        }
        if (v.kind == AirValue::Global || def[x] < 0) return (same_known[x] = 1) != 0;  // an address or a constant
        const AirInst& in = mod.insts[static_cast<size_t>(def[x])];
        switch (in.rec_code) {
            case 20: /* LOAD: of memory no thread writes */ {
                const uint32_t root = mesh_pointer_root(in.args[0]);
                if (root >= mod.values.size() || mod.values[root].kind != AirValue::Param) return false;
                const uint32_t t = mod.values[root].type_id;
                const uint32_t space = t < mod.types.size() ? mod.types[t].addrspace : 0;
                if (space != 2 /* constant */ && !(space == 6 /* payload */ && mesh)) return false;
                break;
            }
            case 2: case 3: case 5: case 6: case 7: case 8: case 26: case 28: case 29: case 43: case 56: break;
            default: return false;
        }
        for (uint32_t a : in.args) {
            if (!same(a, depth + 1)) return false;
        }
        return (same_known[x] = 1) != 0;
    };
    uniform[0] = 1;
    for (bool changed = true; changed;) {
        changed = false;
        for (uint32_t b = 0; b < g.n; ++b) {
            if (g.idom[b] == UINT32_MAX) continue;
            // Every thread of b comes to t, and to t one comes only through b: both or neither.
            for (uint32_t t = g.next_postdom(b); t < g.n; t = g.next_postdom(t)) {
                if (uniform[t] != uniform[b] && g.dominates(b, t) && g.in_loop(b) == g.in_loop(t)) {
                    uniform[t] = uniform[b] = 1;
                    changed = true;
                }
            }
            if (!uniform[b]) continue;
            // All go one way or none: then all or none go the other. So they do when they all see the same condition.
            const auto& s = g.succ[b];
            if (term[b] != UINT32_MAX && mod.insts[term[b]].rec_code == 11 /* BR */ && mod.insts[term[b]].args.size() >= 3 &&
                s.size() == 2 && same(mod.insts[term[b]].args[2], 0)) {
                for (uint32_t t : s) {
                    if (t < g.n && g.pred[t].size() == 1 && !uniform[t]) uniform[t] = changed = true;
                }
            }
            if (s.size() == 2 && s[0] < g.n && s[1] < g.n && g.pred[s[0]].size() == 1 && g.pred[s[1]].size() == 1 &&
                uniform[s[0]] != uniform[s[1]]) {
                uniform[s[0]] = uniform[s[1]] = 1;
                changed = true;
            }
        }
    }
    // Is this value 0 / this condition true in the threadgroup's first thread?
    std::function<bool(uint32_t, int)> first_zero = [&](uint32_t x, int depth) -> bool {
        if (x >= mod.values.size() || depth > 8) return false;
        if (mod.values[x].kind == AirValue::Param) {
            for (const AirParamMeta& pm : mod.param_meta) {
                if (pm.arg_idx == mod.values[x].param_idx) {
                    return pm.semantic == "air.thread_index_in_threadgroup" || pm.semantic == "air.thread_position_in_threadgroup";
                }
            }
            return false;
        }
        if (def[x] < 0) return is_const_zero(x);
        const AirInst& in = mod.insts[static_cast<size_t>(def[x])];
        if (in.rec_code == 6 /* EXTRACTELT */ || in.rec_code == 3 /* CAST */) return first_zero(in.args[0], depth + 1);
        if (in.rec_code != 2 /* BINOP */ || in.args.size() < 2) return false;
        const bool a = first_zero(in.args[0], depth + 1), b = first_zero(in.args[1], depth + 1);
        if (in.op_kind == 10 /* and */ || in.op_kind == 2 /* mul */) return a || b;
        return (in.op_kind == 11 /* or */ || in.op_kind == 0 /* add */) && a && b;
    };
    std::function<bool(uint32_t, int)> first_true = [&](uint32_t v, int depth) -> bool {
        if (v >= def.size() || def[v] < 0 || depth > 8) return false;
        const AirInst& in = mod.insts[static_cast<size_t>(def[v])];
        if (in.args.size() < 2) return false;
        if (in.rec_code == 28 /* CMP2 */ && in.op_kind == 32 /* eq */) {
            return first_zero(in.args[0], 0) && first_zero(in.args[1], 0);
        }
        return in.rec_code == 2 && in.op_kind == 10 && first_true(in.args[0], depth + 1) && first_true(in.args[1], depth + 1);
    };
    // The value a count call gives, if the first thread has it at block `b` without asking the others; else ~0u. (Both
    // Vulkan instructions take the first thread's.)
    auto known_at = [&](uint32_t call, uint32_t b) -> uint32_t {
        const AirInst& in = mod.insts[call];
        const uint32_t x = in.args.size() > 1 ? in.args[1] : ~0u;
        if (x == ~0u) return ~0u;
        if (g.dominates(in.bb_idx, b)) return x;
        if (g.pred[in.bb_idx].size() != 1) return ~0u;
        const uint32_t from = g.pred[in.bb_idx][0];
        if (from >= g.n || term[from] == UINT32_MAX || !uniform[from] || !g.dominates(from, b)) return ~0u;
        if (x < def.size() && def[x] >= 0 && !g.dominates(mod.insts[static_cast<size_t>(def[x])].bb_idx, from)) return ~0u;
        const AirInst& br = mod.insts[term[from]];
        if (br.rec_code != 11 || br.args.size() < 3 || br.args[0] != in.bb_idx || br.args[1] == in.bb_idx) return ~0u;
        return first_true(br.args[2], 0) ? x : ~0u;
    };
    auto count_arg = [&](uint32_t call) { return mod.insts[call].args.size() > 1 ? mod.insts[call].args[1] : ~0u; };
    Insertions put;

    if (!mesh) {
        if (counts.empty()) return true;  // no mesh threadgroups
        bool direct = counts.size() == 1;
        for (uint32_t r : rets) direct = direct && known_at(counts[0], mod.insts[r].bb_idx) != ~0u;
        if (direct) {
            const uint32_t x = count_arg(counts[0]);
            for (uint32_t r : rets) mod.insts[r].args.push_back(x);  // mesh_ret
            mod.insts[counts[0]] = make_inst(kNop, mod.insts[counts[0]].bb_idx);
            return true;
        }
        for (uint32_t r : rets) {
            if (!uniform[mod.insts[r].bb_idx]) {
                out_error = "Object function with returns that not all threads take together";
                return false;
            }
        }
        mesh_count_wg = true;
        for (uint32_t c : counts) mod.insts[c] = make_inst(kCountStore, mod.insts[c].bb_idx, count_arg(c));
        put.push_back({start, make_inst(kCountInit, 0)});
        insert_all(mod, put);
        return true;
    }

    const bool gather = mesh_corners > 1;
    std::vector<uint32_t> writes = outs;  // what has to come after OpSetMeshOutputsEXT
    if (!gather || outs.empty()) writes.insert(writes.end(), idxs.begin(), idxs.end());
    // Where the outputs are announced: the block above all output writes, or one further up. A threadgroup that goes round it
    // announces none (aside): hardware may wait for the announcement, so every way through the function has exactly one.
    uint32_t at = UINT32_MAX, at_block = UINT32_MAX;
    uint32_t top = UINT32_MAX;
    for (uint32_t i : writes) {
        const uint32_t b = mod.insts[i].bb_idx;
        if (g.idom[b] == UINT32_MAX) continue;  // code nobody comes to
        if (top == UINT32_MAX) top = b;
        while (!g.dominates(top, b)) top = g.idom[top];
    }
    for (uint32_t b = top; b != UINT32_MAX && !counts.empty(); b = b == 0 ? UINT32_MAX : g.idom[b]) {
        if (!uniform[b] || g.in_loop(b) || first[b] == UINT32_MAX) continue;
        uint32_t pos = first[b];
        bool ok = true, any = false;
        for (uint32_t c : counts) {
            const uint32_t cb = mod.insts[c].bb_idx;
            ok = ok && !g.after[b][cb];
            if (cb == b) pos = std::max(pos, c + 1);
            any = any || cb == b || g.after[cb][b];
        }
        for (uint32_t i : writes) ok = ok && (mod.insts[i].bb_idx != b || i >= pos);
        if (!ok || !any) continue;
        at = pos;
        at_block = b;
        break;
    }
    // Where the gathered indices go out: the first block all threads come to after the last of them.
    uint32_t q = UINT32_MAX, q_block = UINT32_MAX;
    auto find_q = [&](bool late) {
        for (uint32_t b = at_block; b < g.n; b = g.next_postdom(b)) {
            bool ok = !g.in_loop(b) && first[b] != UINT32_MAX;
            uint32_t pos = b == at_block ? at : first[b];
            auto past = [&](const std::vector<uint32_t>& list) {
                for (uint32_t i : list) {
                    ok = ok && !g.after[b][mod.insts[i].bb_idx];
                    if (mod.insts[i].bb_idx == b) pos = std::max(pos, i + 1);
                }
            };
            past(idxs);
            past(counts);
            if (late) past(outs);
            if (!ok) continue;
            q = pos;
            q_block = b;
            return g.dominates(at_block, b);  // no thread comes here that went round the announcement
        }
        return false;
    };
    // The ways round it: each leaves the blocks that still lead there by one edge.
    std::vector<std::pair<uint32_t, uint32_t>> aside;
    auto find_aside = [&] {
        for (uint32_t p = 0; p < g.n; ++p) {
            if (g.idom[p] == UINT32_MAX || !g.after[p][at_block]) continue;
            for (uint32_t t : g.succ[p]) {
                if (t >= g.n || t == at_block || g.after[t][at_block]) continue;
                bool together = uniform[t] && g.pred[t].size() == 1;
                if (uniform[p]) {
                    together = together || g.succ[p].size() == 1;
                    for (uint32_t o : g.succ[p]) {  // the other way is one for all or none
                        together = together || (g.succ[p].size() == 2 && o != t && o < g.n && uniform[o] && g.pred[o].size() == 1);
                    }
                    const AirInst& br = mod.insts[term[p]];
                    together = together || (br.rec_code == 11 && br.args.size() >= 3 && same(br.args[2], 0)) ||
                               (br.rec_code == 12 && !br.args.empty() && same(br.args[0], 0));
                }
                if (!together || (g.pred[t].size() != 1 && g.in_loop(t))) return false;
                aside.push_back({p, t});
            }
        }
        return true;
    };
    mesh_late_count = at == UINT32_MAX || (gather && !idxs.empty() && !find_q(false)) || !find_aside();

    // A count set after the outputs, by the first thread, and made of what is known from the start: worked out there, as that
    // thread would. Metal Shader Converter's domain functions count so (Direct3D's tessellation: the ground of Assassin's Creed
    // Shadows): with the limits instead, every threadgroup had its 224 vertices and triangles made and thrown away again,
    // however few there were to draw.
    struct CountAhead {
        uint32_t count = ~0u, verts = ~0u;   // values; verts ~0: not known, the limit
        std::vector<uint32_t> insts;         // what they are made of, each after what it needs
        std::vector<std::vector<uint32_t>> whole;  // the calls that set one primitive's indices, by corner: all of a function's, or none
    } ahead;
    const auto inst_of = [&](uint32_t v) -> const AirInst* { return v < def.size() && def[v] >= 0 ? &mod.insts[static_cast<size_t>(def[v])] : nullptr; };
    const auto is_thread = [&](uint32_t v) {
        if (v >= mod.values.size() || mod.values[v].kind != AirValue::Param) return false;
        for (const AirParamMeta& pm : mod.param_meta) {
            if (pm.arg_idx == mod.values[v].param_idx) return pm.semantic == "air.thread_index_in_threadgroup";
        }
        return false;
    };
    const auto find_count_ahead = [&]() -> bool {
        if (counts.size() != 1) return false;
        const uint32_t cb = mod.insts[counts[0]].bb_idx, x = count_arg(counts[0]);
        uint32_t from = cb;
        if (cb >= g.n || g.idom[cb] == UINT32_MAX || g.in_loop(cb)) return false;
        if (uniform[cb]) {
            if (!same(x, 0)) return false;  // set by all of them: which one's would count?
        } else {
            if (g.pred[cb].size() != 1) return false;
            from = g.pred[cb][0];
            if (from >= g.n || term[from] == UINT32_MAX || !uniform[from] || g.in_loop(from)) return false;
            const AirInst& br = mod.insts[term[from]];
            if (br.rec_code != 11 || br.args.size() < 3 || br.args[0] != cb || br.args[1] == cb || !first_true(br.args[2], 0)) return false;
        }
        bool always = from == 0;
        for (uint32_t b = g.next_postdom(0); b < g.n && !always; b = g.next_postdom(b)) always = b == from;
        if (!always) return false;
        // Everything it is made of stands on the first thread's way here, so doing it earlier does nothing that was not done.
        std::unordered_set<uint32_t> seen;
        std::function<bool(uint32_t, int)> known = [&](uint32_t v, int depth) -> bool {
            if (v >= mod.values.size() || depth > 64) return false;
            const AirValue& val = mod.values[v];
            if (val.kind == AirValue::Param) {
                if (same(v, 0)) return true;
                return first_zero(v, 0);  // the thread's number in the threadgroup: 0
            }
            if (def[v] < 0) return val.kind == AirValue::Const && val.ce_rec_code == 0;
            const uint32_t i = static_cast<uint32_t>(def[v]);
            if (seen.count(i)) return true;
            const AirInst& in = mod.insts[i];
            switch (in.rec_code) {
                case 20 /* LOAD */:
                    if (!same(v, 0)) return false;  // of memory no thread writes, at an address all have
                    break;
                case 2: case 3: case 5: case 6: case 7: case 8: case 26: case 28: case 29: case 43: case 56: break;
                case 34 /* CALL */: {
                    const std::string& n = mod.values[in.callee_val_idx].name;
                    if (n.rfind("air.min.", 0) != 0 && n.rfind("air.max.", 0) != 0) return false;
                    break;
                }
                default: return false;
            }
            for (uint32_t a : in.args) {
                if (!known(a, depth + 1)) return false;
            }
            seen.insert(i);
            ahead.insts.push_back(i);
            return true;
        };
        if (!known(x, 0)) return false;
        ahead.count = x;

        // count = min(all - (group's first + 0), limit), and a thread is at work only if all > group's first + its number: it
        // writes the vertex and the primitive of its number, which are below the count then.
        uint32_t left = x;
        if (const AirInst* m = inst_of(x); m != nullptr && m->rec_code == 34 && m->args.size() == 2 &&
                                           mod.values[m->callee_val_idx].name == "air.min.u.i32") {
            const auto limit = [&](uint32_t v) {
                return mod.values[v].kind == AirValue::Const && mod.values[v].ce_rec_code == 0 && mod.values[v].u_val >= mesh_max_prims;
            };
            left = limit(m->args[1]) ? m->args[0] : limit(m->args[0]) ? m->args[1] : ~0u;
        }
        const AirInst* sub = inst_of(left);
        if (sub == nullptr || sub->rec_code != 2 || sub->op_kind != 1 /* sub */ || sub->args.size() < 2) return true;
        const uint32_t all = sub->args[0], mine = sub->args[1];
        const AirInst* sum = inst_of(mine);
        if (!same(all, 0) || sum == nullptr || sum->rec_code != 2 || sum->op_kind != 0 /* add */ || sum->args.size() < 2) return true;
        const uint32_t t = is_thread(sum->args[1]) ? sum->args[1] : sum->args[0], group = t == sum->args[1] ? sum->args[0] : sum->args[1];
        if (!is_thread(t) || !same(group, 0)) return true;
        const auto at_work = [&](uint32_t b) {
            for (; b != 0 && b < g.n && g.idom[b] != UINT32_MAX; b = g.idom[b]) {
                if (g.pred[b].size() != 1 || term[g.pred[b][0]] == UINT32_MAX) continue;
                const AirInst& br = mod.insts[term[g.pred[b][0]]];
                if (br.rec_code != 11 || br.args.size() < 3 || br.args[0] != b || br.args[1] == b) continue;
                const AirInst* c = inst_of(br.args[2]);
                if (c == nullptr || c->rec_code != 28 || c->args.size() < 2) continue;
                if ((c->op_kind == 34 /* ugt */ && c->args[0] == all && c->args[1] == mine) ||
                    (c->op_kind == 36 /* ult */ && c->args[0] == mine && c->args[1] == all)) {
                    return true;
                }
            }
            return false;
        };
        bool below = true;
        for (uint32_t i : outs) {
            const AirInst& in = mod.insts[i];
            const std::string& n = mod.values[in.callee_val_idx].name;
            const bool numbered = n.find("_data_mesh") != std::string::npos || n.find("clip_distance") != std::string::npos;
            const size_t where = numbered ? 2 : 1;
            below = below && in.args.size() > where && in.args[where] == t && at_work(in.bb_idx);
        }
        if (below && !outs.empty()) ahead.verts = left;
        // The indices, if each thread sets all of its primitive's in one place.
        if (!below || !gather || idxs.empty() || idxs.size() % mesh_corners != 0) return true;
        std::map<std::pair<uint32_t, uint32_t>, std::vector<uint32_t>> by_place;  // {block, the first index's number} -> calls
        for (uint32_t i : idxs) {
            const AirInst& in = mod.insts[i];
            if (mod.values[in.callee_val_idx].name.rfind("air.set_index_mesh", 0) != 0 || in.args.size() != 3 || !at_work(in.bb_idx)) return true;
            uint32_t base = in.args[1], corner = 0;
            const AirInst* a = inst_of(base);
            if (a != nullptr && a->rec_code == 2 && a->op_kind == 0 && a->args.size() >= 2 && def[a->args[1]] < 0 &&
                mod.values[a->args[1]].kind == AirValue::Const) {
                corner = static_cast<uint32_t>(mod.values[a->args[1]].u_val);
                base = a->args[0];
                a = inst_of(base);
            }
            if (a == nullptr || a->rec_code != 2 || a->op_kind != 2 /* mul */ || a->args.size() < 2 || a->args[0] != t ||
                !is_const_u32(a->args[1], mesh_corners) || corner >= mesh_corners) {
                return true;
            }
            auto& calls = by_place[{in.bb_idx, base}];
            calls.resize(mesh_corners, UINT32_MAX);
            if (calls[corner] != UINT32_MAX) return true;
            calls[corner] = i;
        }
        for (const auto& [place, calls] : by_place) {
            if (std::find(calls.begin(), calls.end(), UINT32_MAX) != calls.end()) return true;
        }
        for (auto& [place, calls] : by_place) ahead.whole.push_back(calls);
        return true;
    };
    const auto first_index = [&](uint32_t call) { return mod.insts[call].args[1]; };  // of corner 0: 3 * the primitive's number
    bool is_ahead = false;
    if (mesh_late_count && find_count_ahead()) {
        at = start;
        at_block = 0;
        q = UINT32_MAX;
        is_ahead = !gather || idxs.empty() || !ahead.whole.empty() || find_q(false);
        if (is_ahead) mesh_late_count = false;
    }
    bool need_init = false;
    if (mesh_late_count) {
        at = start;
        at_block = 0;
        put.push_back({at, make_inst(kSetOutputsMax, 0)});
        need_init = true;
        q = UINT32_MAX;
        if (!find_q(true)) q = UINT32_MAX;
    } else if (is_ahead) {
        std::unordered_map<uint32_t, uint32_t> now;  // value -> the first thread's
        const auto added = [&](AirValue v) {
            mod.values.push_back(std::move(v));
            return static_cast<uint32_t>(mod.values.size() - 1);
        };
        for (uint32_t i : ahead.insts) {
            AirInst in = mod.insts[i];
            in.bb_idx = 0;
            for (uint32_t& a : in.args) {
                if (now.count(a) == 0 && mod.values[a].kind == AirValue::Param && !same(a, 0)) {
                    AirValue zero;
                    zero.kind = AirValue::Const;
                    zero.type_id = mod.values[a].type_id;
                    zero.is_null = true;
                    now[a] = added(std::move(zero));
                }
                if (const auto it = now.find(a); it != now.end()) a = it->second;
            }
            now[in.val_idx] = added(mod.values[in.val_idx]);
            in.val_idx = now[in.val_idx];
            put.push_back({at, std::move(in)});
        }
        const auto of_first = [&](uint32_t v) { return now.count(v) != 0 ? now[v] : v; };
        AirInst set = make_inst(kSetOutputs, at_block, of_first(ahead.count));
        if (ahead.verts != ~0u) set.args.push_back(of_first(ahead.verts));
        put.push_back({at, std::move(set)});
        for (const std::vector<uint32_t>& calls : ahead.whole) {
            AirInst one = make_inst(kPutPrimitive, mod.insts[calls[0]].bb_idx, inst_of(first_index(calls[0]))->args[0]);
            for (uint32_t c : calls) one.args.push_back(mod.insts[c].args[2]);
            const uint32_t last = *std::max_element(calls.begin(), calls.end());
            for (uint32_t c : calls) mod.insts[c] = make_inst(kNop, mod.insts[c].bb_idx);
            mod.insts[last] = std::move(one);
        }
        mesh_whole_primitives = !ahead.whole.empty();
    } else {
        for (const auto& [p, t] : aside) {
            if (g.pred[t].size() == 1) {
                put.push_back({first[t], make_inst(kSetOutputs, t)});
                continue;
            }
            const uint32_t between = mod.num_bbs++;  // a block of its own on this edge
            AirInst& br = mod.insts[term[p]];
            if (br.rec_code == 11) {
                if (br.args[0] == t) br.args[0] = between;
                if (br.args.size() >= 3 && br.args[1] == t) br.args[1] = between;
            } else {
                if (br.args[1] == t) br.args[1] = between;
                for (auto& c : br.switch_cases) {
                    if (c.second == t) c.second = between;
                }
            }
            for (AirInst& in : mod.insts) {
                if (in.rec_code != 16 /* PHI */ || in.bb_idx != t) continue;
                for (auto& way : in.phi_incoming) {
                    if (way.second == p) way.second = between;
                }
            }
            mod.insts.push_back(make_inst(kSetOutputs, between));
            mod.insts.push_back(make_inst(11 /* BR */, between, t));
        }
        std::vector<uint32_t> before;
        for (uint32_t c : counts) {
            const uint32_t cb = mod.insts[c].bb_idx;
            if (cb == at_block || g.after[cb][at_block]) before.push_back(c);
        }
        const uint32_t x = before.size() == 1 ? known_at(before[0], at_block) : ~0u;
        if (x != ~0u) {
            put.push_back({at, make_inst(kSetOutputs, at_block, x)});
        } else {
            put.push_back({at, make_inst(kSetOutputsWg, at_block)});
            mesh_count_wg = need_init = true;
        }
    }
    if ((gather && !idxs.empty() && !mesh_whole_primitives) || mesh_late_count) {
        if (q == UINT32_MAX) {
            out_error = "Mesh function whose threads do not meet after the last index";
            return false;
        }
        mesh_count_wg = true;
        need_init = need_init || !g.dominates(at_block, q_block);
        put.push_back({q, make_inst(kPutIndices, q_block)});
    }
    for (uint32_t c : counts) {
        const uint32_t cb = mod.insts[c].bb_idx, x = count_arg(c);
        mod.insts[c] = mesh_count_wg ? make_inst(kCountStore, cb, x) : make_inst(kNop, cb);
    }
    if (mesh_count_wg && need_init) put.insert(put.begin(), {start, make_inst(kCountInit, 0)});
    insert_all(mod, put);
    return true;
}

// Outputs, payload and the threadgroup copies. In declare_stage_interface, after the compute built-ins.
void AirLowering::mesh_declare() {
    spv.add_capability(kCapMeshShadingEXT);
    spv.add_extension("SPV_EXT_mesh_shader");
    auto workgroup = [&](uint32_t t) {
        const uint32_t v = spv.add_variable(spv.type_pointer(kSpvStorageWorkgroup, t), kSpvStorageWorkgroup);
        iface_vars.push_back(v);
        return v;
    };
    for (const AirParamMeta& pm : mod.param_meta) {
        const bool payload = pm.semantic == "air.payload";
        uint32_t vid = 0;
        while (vid < mod.values.size() && (mod.values[vid].kind != AirValue::Param || mod.values[vid].param_idx != pm.arg_idx)) ++vid;
        if (vid == mod.values.size()) continue;
        const AirValue& v = mod.values[vid];
        // [[threadgroup(n)]]: threadgroup memory whose length the encoder gives
        const bool shared = pm.semantic == "air.buffer" && v.type_id < mod.types.size() &&
                            mod.types[v.type_id].kind == AirType::Pointer && mod.types[v.type_id].addrspace == 3;
        if ((!payload && !shared) || pm.unused) continue;
        if (shared && pm.location_idx >= kMeshThreadgroupSlots) {
            fail_reason = "Threadgroup memory at index " + std::to_string(pm.location_idx);
            continue;
        }
        ByteMemory m;
        m.storage = payload ? kStorageTaskPayload : kSpvStorageWorkgroup;
        const uint32_t words = payload ? spv.const_u32(std::max(1u, (pm.arg_size + 3) / 4))
                                       : spv.spec_const_u32(t_u32, 4, kMeshThreadgroupSpecBase + pm.location_idx);
        const uint32_t arr = spv.type_array(t_u32, words);
        m.var = spv.add_variable(spv.type_pointer(m.storage, arr), m.storage);
        iface_vars.push_back(m.var);
        if (payload) mesh_payload_var = m.var;
        mesh_bytes[vid] = m;
    }
    // Threadgroup variables of words (or anything else) that the function also reaches byte by byte.
    auto by_bytes = [&](uint32_t base, uint32_t elem) {
        if (elem >= mod.types.size() || mod.types[elem].kind != AirType::Int || mod.types[elem].bits != 8) return;
        const uint32_t root = mesh_pointer_root(base);
        if (root >= mod.values.size() || mod.values[root].kind != AirValue::Global || mod.values[root].addrspace != 3 ||
            mesh_bytes.count(root)) {
            return;
        }
        uint32_t leaf = mod.values[root].type_id;
        while (leaf < mod.types.size() && mod.types[leaf].kind != AirType::Int && !mod.types[leaf].elems.empty()) {
            leaf = mod.types[leaf].elems[0];
        }
        if (leaf < mod.types.size() && mod.types[leaf].kind == AirType::Int && mod.types[leaf].bits == 8) return;
        ByteMemory m;
        m.storage = kSpvStorageWorkgroup;
        const uint64_t bytes = air_type_byte_size(mod, mod.values[root].type_id);
        m.var = workgroup(spv.type_array(t_u32, spv.const_u32(static_cast<uint32_t>((bytes + 3) / 4))));
        mesh_bytes[root] = m;
        mod.values[root].spv_id = spv.const_u64(0);
        mod.values[root].spv_type = t_u64;
    };
    for (const AirInst& in : mod.insts) {
        if (in.rec_code == 43 /* GEP */ && !in.args.empty()) by_bytes(in.args[0], in.explicit_type);
    }
    for (uint32_t i = 0; i < mod.values.size(); ++i) {
        const AirValue& v = mod.values[i];
        if ((v.ce_rec_code == 12 || v.ce_rec_code == 20) && !v.elems.empty()) by_bytes(v.elems[0], v.ce_src_elem_ty);
    }
    // A local variable reached by byte offsets with values of other types: the vertex Metal Shader Converter's domain
    // function fills and its mesh function reads back as a struct.
    for (const AirInst& al : mod.insts) {
        if (al.rec_code != 19 /* ALLOCA */ || al.val_idx >= mod.values.size()) continue;
        const uint32_t t = mod.values[al.val_idx].local_alloca_elem_air_type;
        if (t >= mod.types.size() || (mod.types[t].kind != AirType::Array && mod.types[t].kind != AirType::Struct)) continue;
        const auto is_byte = [&](uint32_t ty) {
            return ty < mod.types.size() && mod.types[ty].kind == AirType::Int && mod.types[ty].bits == 8;
        };
        const bool of_bytes = mod.types[t].kind == AirType::Array && !mod.types[t].elems.empty() && is_byte(mod.types[t].elems[0]);
        const auto points_in = [&](uint32_t v) { return mesh_pointer_root(v) == al.val_idx; };
        const auto wider = [&](uint32_t ty) { return of_bytes && ty < mod.types.size() && air_type_byte_size(mod, ty) != 1; };
        bool wide = false, plain = true;
        for (const AirInst& in : mod.insts) {
            if (in.args.empty() || in.rec_code == 11 /* BR */ || in.rec_code == 12 /* SWITCH */) continue;
            if (in.rec_code == 43 /* GEP */ && !of_bytes && is_byte(in.explicit_type)) wide = wide || points_in(in.args[0]);
            if (in.rec_code == 20 /* LOAD */ && points_in(in.args[0])) wide = wide || wider(in.explicit_type);
            if ((in.rec_code == 44 || in.rec_code == 24) /* STORE */ && in.args.size() >= 2) {
                if (points_in(in.args[0]) && in.args[1] < mod.values.size()) wide = wide || wider(mod.values[in.args[1]].type_id);
            }
            if (in.rec_code == 34 /* CALL */ && in.callee_val_idx < mod.values.size() &&
                mod.values[in.callee_val_idx].name.rfind("llvm.lifetime", 0) != 0) {
                for (uint32_t a : in.args) plain = plain && !points_in(a);
            }
        }
        if (!wide || !plain) continue;
        ByteMemory m;
        m.storage = kSpvStoragePrivate;
        const uint32_t words = static_cast<uint32_t>((air_type_byte_size(mod, t) + 3) / 4);
        m.var = spv.add_variable(spv.type_pointer(m.storage, spv.type_array(t_u32, spv.const_u32(words))), m.storage);
        iface_vars.push_back(m.var);
        mesh_bytes[al.val_idx] = m;
        mod.values[al.val_idx].spv_id = spv.const_u64(0);
        mod.values[al.val_idx].spv_type = t_u64;
    }
    if (mesh_kind == MeshKind::Object) {
        if (mesh_count_wg) mesh_count_var = workgroup(t_v3u32);
        return;
    }
    if (mesh_count_wg) mesh_count_var = workgroup(t_u32);

    auto output = [&](uint32_t elem_t, uint32_t count) {
        const uint32_t v = spv.add_variable(
            spv.type_pointer(kSpvStorageOutput, spv.type_array(elem_t, spv.const_u32(count))), kSpvStorageOutput);
        iface_vars.push_back(v);
        return v;
    };
    out_pos = output(t_v4f32, mesh_max_verts);
    spv.add_decorate(out_pos, kSpvDecBuiltIn, {kSpvBuiltInPosition});
    clip_emul = clip_distance_emulated();
    if (clip_emul) {
        out_clip = output(t_v4f32, mesh_max_verts);
        spv.add_decorate(out_clip, kSpvDecLocation, {kClipEmulLocation});
    }
    std::vector<std::string> names;
    for (const MeshField& f : mesh_fields) {
        if (f.semantic == "data") names.push_back(f.user_name);
    }
    const std::vector<uint32_t> locs = assign_varying_locations(names);
    size_t name_idx = 0;
    for (MeshField& f : mesh_fields) {
        const uint32_t count = f.primitive ? mesh_max_prims : mesh_max_verts;
        if (f.semantic == "data") {
            const uint32_t loc = locs[name_idx++];
            if (loc == UINT32_MAX) {
                MLR_LOGW("AIR2SPV", "%s: mesh output user(%s): no Location left, dropped", fn.name.c_str(), f.user_name.c_str());
                continue;
            }
            f.is_int = varying_is_int(f.type_name);
            f.var = output(f.is_int ? t_v4u32 : t_v4f32, count);
            spv.add_decorate(f.var, kSpvDecLocation, {loc});
            name_varying(f.var, f.user_name, loc);
        } else if (f.semantic == "air.position") {
            if (f.invariant) spv.add_decorate(out_pos, 18 /* Invariant */);
        } else if (f.semantic == "air.point_size") {
            f.var = output(t_f32, count);
            spv.add_decorate(f.var, kSpvDecBuiltIn, {1 /* PointSize */});
        } else if (f.semantic == "air.clip_distance") {
            out_clip_count = std::clamp<uint32_t>(f.clip_count, 1, 8);
            if (clip_emul) {
                out_clip_count = std::min(out_clip_count, kClipEmulMax);
                f.var = out_clip;
            } else {
                spv.add_capability(32 /* ClipDistance */);
                f.var = out_clip = output(spv.type_array(t_f32, spv.const_u32(out_clip_count)), count);
                spv.add_decorate(out_clip, kSpvDecBuiltIn, {3 /* ClipDistance */});
            }
        } else if (f.semantic == "air.render_target_array_index" || f.semantic == "air.viewport_array_index" ||
                   f.semantic == "air.primitive_id") {
            f.var = output(t_u32, count);
            spv.add_decorate(f.var, kSpvDecBuiltIn,
                             {f.semantic == "air.render_target_array_index" ? 9u /* Layer */
                              : f.semantic == "air.viewport_array_index"    ? 10u /* ViewportIndex */
                                                                            : 7u /* PrimitiveId */});
        } else if (f.semantic == "air.primitive_culled") {
            f.var = mesh_cull_var = output(t_bool, count);
            spv.add_decorate(f.var, kSpvDecBuiltIn, {kBuiltInCullPrimitive});
        } else {
            MLR_LOGW("AIR2SPV", "%s: mesh output '%s' is not supported: dropped", fn.name.c_str(), f.semantic.c_str());
            continue;
        }
        if (f.primitive && f.var != 0) spv.add_decorate(f.var, kDecPerPrimitive);
    }
    if (mesh_late_count && mesh_corners == 1) {
        if (mesh_cull_var != 0) fail_reason = "Mesh function of points that culls them and counts them after writing them";
        mesh_cull_var = output(t_bool, mesh_max_prims);
        spv.add_decorate(mesh_cull_var, kSpvDecBuiltIn, {kBuiltInCullPrimitive});
        spv.add_decorate(mesh_cull_var, kDecPerPrimitive);
    }
    mesh_index_t = mesh_corners == 1 ? t_u32 : spv.type_vector(t_u32, mesh_corners);
    mesh_index_out = output(mesh_index_t, mesh_max_prims);
    spv.add_decorate(mesh_index_out, kSpvDecBuiltIn,
                     {mesh_corners == 3 ? kBuiltInTriangleIndices : mesh_corners == 2 ? kBuiltInLineIndices : kBuiltInPointIndices});
    if (mesh_corners > 1 && !mesh_whole_primitives) {
        mesh_index_wg = workgroup(spv.type_array(t_u32, spv.const_u32(mesh_max_prims * mesh_corners)));
    }
}

void AirLowering::mesh_execution_modes() {
    if (mesh_kind != MeshKind::Mesh) return;
    spv.add_execution_mode(main_id, 26 /* OutputVertices */, {mesh_max_verts});
    spv.add_execution_mode(main_id, 5270 /* OutputPrimitivesEXT */, {mesh_max_prims});
    spv.add_execution_mode(main_id, mesh_corners == 3 ? 5298u : mesh_corners == 2 ? 5269u : 27u);
}

// Parameters only these functions have, and those that would be read from the wrong place. False: an ordinary one.
bool AirLowering::mesh_bind_parameter(AirValue& v, const AirParamMeta& pm) {
    const bool shared = pm.semantic == "air.buffer" && v.type_id < mod.types.size() &&
                        mod.types[v.type_id].kind == AirType::Pointer && mod.types[v.type_id].addrspace == 3;
    if (shared || pm.semantic == "air.payload" || pm.semantic == "air.mesh" ||
        pm.semantic == "air.mesh_grid_properties") {
        v.spv_id = spv.const_u64(0);  // payload and threadgroup memory: a pointer is a byte offset (mesh_byte_root)
        return true;
    }
    if (mesh_kind == MeshKind::Object && (pm.semantic == "air.buffer" || pm.semantic == "air.indirect_buffer") &&
        pm.location_idx < kPcInlineBufs) {
        // The inline buffer addresses of the push constants are the mesh function's: the object function reads its table.
        const uint32_t addr = spv.alloc_id();
        spv.emit_op(128 /* OpIAdd */, {t_u64, addr, stage_args_bda, spv.const_u64(pm.location_idx * 8ULL)});
        v.spv_id = emit_stage_args_load(t_u64, 8, addr);
        v.guarded_spv_id = guard_addr(v.spv_id, &v.guard_mask);
        v.guarded_off = 0;
        v.guarded_root = v.guarded_spv_id;
        v.is_physical_ptr = true;
        return true;
    }
    return false;
}

// drawMeshThreads with a grid that is no multiple of the threadgroup (kMeshThreadsConstant): the threads outside it run,
// for the others wait for them at barriers, and write nothing.
void AirLowering::mesh_grid_clip() {
    std::vector<FunctionConstantValue> values;
    if (!split_specialized_function(*mesh_fn, &values, nullptr) ||
        find_function_constant(values, UINT32_MAX, kMeshThreadsConstant) == nullptr) {
        return;
    }
    const uint32_t gaddr = spv.alloc_id();
    spv.emit_op(128 /* OpIAdd */, {t_u64, gaddr, stage_args_bda, spv.const_u64(kStageArgsGridOffset)});
    const uint32_t grid = emit_stage_args_load(t_v3u32, 4, gaddr);
    const uint32_t gid = spv.alloc_id(), ge = spv.alloc_id();
    spv.emit_op(61 /* OpLoad */, {t_v3u32, gid, in_gid});
    spv.emit_op(174 /* OpUGreaterThanEqual */, {spv.type_vector(t_bool, 3), ge, gid, grid});
    thread_inactive = spv.alloc_id();
    spv.emit_op(154 /* OpAny */, {t_bool, thread_inactive, ge});
    write_sink = spv.alloc_id();
    spv.emit_op(128 /* OpIAdd */, {t_u64, write_sink, null_bda, spv.const_u64(kWriteSinkOffset)});
}

void AirLowering::mesh_barrier() {
    spv.emit_op(224 /* OpControlBarrier */,
                {spv.const_u32(2 /* Workgroup */), spv.const_u32(2), spv.const_u32(0x108 /* AcquireRelease | WorkgroupMemory */)});
}

// SIMD-group functions. Fragment and compute shaders are pinned to waves of 64 lanes and read as two SIMD-groups of 32;
// no driver has to offer that for mesh shaders, whose waves may be 32, 64 or 128 lanes. The word of the ballot this lane's
// SIMD-group is in, and reads from a lane of it, for any of these.
uint32_t AirLowering::mesh_ballot_word(uint32_t bal) {
    const uint32_t group = spv.alloc_id(), w = spv.alloc_id();
    spv.emit_op(194 /* OpShiftRightLogical */, {t_u32, group, sg_wave_lane(), spv.const_u32(5)});
    spv.emit_op(77 /* OpVectorExtractDynamic */, {t_u32, w, bal, group});
    return w;
}

uint32_t AirLowering::mesh_group_read(uint32_t val, uint32_t rt, uint32_t air_t, uint32_t lane) {
    const uint32_t src = spv.alloc_id();
    spv.emit_op(197 /* OpBitwiseOr */, {t_u32, src, sg_and(sg_wave_lane(), ~31u), sg_and(lane, 31u)});
    return sg_shuffle(val, rt, air_t, src);
}

// The value in the first lane of this SIMD-group whose bit is set in `bal`; the lane's own when there is none.
uint32_t AirLowering::mesh_group_first(uint32_t val, uint32_t rt, uint32_t air_t, uint32_t bal) {
    const uint32_t w = mesh_ballot_word(bal);
    const uint32_t first = spv.alloc_id(), none = spv.alloc_id(), lane = spv.alloc_id();
    spv.emit_op(12 /* OpExtInst */, {t_u32, first, glsl_ext, 73 /* FindILsb */, w});
    spv.emit_op(170 /* OpIEqual */, {t_bool, none, w, spv.const_u32(0)});
    spv.emit_op(169 /* OpSelect */, {t_u32, lane, none, sg_wave_lane(), first});
    return mesh_group_read(val, rt, air_t, lane);
}

uint32_t AirLowering::mesh_to_u32(uint32_t vid) {
    const uint32_t v = get_val(vid);
    const uint32_t t = map_type(mod.values[vid].type_id);
    if (t == t_u32) return v;
    const uint32_t r = spv.alloc_id();
    if (t == t_bool) {
        spv.emit_op(169 /* OpSelect */, {t_u32, r, v, spv.const_u32(1), spv.const_u32(0)});
    } else {
        spv.emit_op(113 /* OpUConvert */, {t_u32, r, v});
    }
    return r;
}

// A scalar or vector as the four 32-bit lanes a varying travels in (lower_ret's rule for vertex outputs).
uint32_t AirLowering::mesh_lanes(uint32_t vid, bool is_int) {
    const uint32_t val = get_val(vid);
    const uint32_t air_t = mod.values[vid].type_id;
    const uint32_t zero = is_int ? spv.const_u32(0) : spv.const_f32(0.0f);
    uint32_t lanes[4] = {zero, zero, zero, is_int ? zero : spv.const_f32(1.0f)};
    if (air_t >= mod.types.size()) return spv.const_null(is_int ? t_v4u32 : t_v4f32);
    const AirType& at = mod.types[air_t];
    if (map_type(air_t) == (is_int ? t_v4u32 : t_v4f32)) return val;
    auto cast = [&](uint16_t op, uint32_t to, uint32_t v) {
        const uint32_t r = spv.alloc_id();
        spv.emit_op(op, {to, r, v});
        return r;
    };
    auto lane = [&](uint32_t e, uint32_t et_id) -> uint32_t {
        const AirType& et = mod.types[et_id];
        if (et.kind == AirType::Bool || (et.kind == AirType::Int && et.bits == 1)) {
            const uint32_t r = spv.alloc_id();
            spv.emit_op(169 /* OpSelect */, {is_int ? t_u32 : t_f32, r, e, is_int ? spv.const_u32(1) : spv.const_f32(1.0f), zero});
            return r;
        }
        if (et.kind == AirType::Half) e = cast(115 /* OpFConvert */, t_f32, e);
        if (et.kind == AirType::Half || et.kind == AirType::Float) return is_int ? cast(124 /* OpBitcast */, t_u32, e) : e;
        if (et.kind != AirType::Int) return zero;
        if (et.bits != 32) e = cast(113 /* OpUConvert */, t_u32, e);
        return is_int ? e : cast(124, t_f32, e);
    };
    if (at.kind == AirType::Vector && !at.elems.empty() && at.elems[0] < mod.types.size()) {
        const uint32_t et = map_type(at.elems[0]);
        for (uint32_t k = 0; k < std::min(4u, at.count); ++k) {
            const uint32_t e = spv.alloc_id();
            spv.emit_op(81 /* OpCompositeExtract */, {et, e, val, k});
            lanes[k] = lane(e, at.elems[0]);
        }
    } else {
        lanes[0] = lane(val, air_t);
    }
    const uint32_t r = spv.alloc_id();
    spv.emit_op(80 /* OpCompositeConstruct */, {is_int ? t_v4u32 : t_v4f32, r, lanes[0], lanes[1], lanes[2], lanes[3]});
    return r;
}

// var[path...] = val; in a function of its own where a thread may have to leave it out (a branch would split the block).
void AirLowering::mesh_store(uint32_t var, uint32_t storage, uint32_t elem_t, const std::vector<uint32_t>& path, uint32_t val) {
    if (thread_inactive == 0) {
        const uint32_t p = spv.alloc_id();
        std::vector<uint32_t> ops{spv.type_pointer(storage, elem_t), p, var};
        ops.insert(ops.end(), path.begin(), path.end());
        spv.emit_op(65 /* OpAccessChain */, ops);
        spv.emit_op(62 /* OpStore */, {p, val});
        return;
    }
    MeshStoreFn& f = mesh_store_fns[{var, static_cast<uint32_t>(path.size())}];
    if (f.id == 0) {
        f.id = spv.alloc_id();
        f.storage = storage;
        f.elem_t = elem_t;
        std::vector<uint32_t> params{t_bool, elem_t};
        params.insert(params.end(), path.size(), t_u32);
        f.fn_t = spv.type_function(t_void, params);
    }
    std::vector<uint32_t> ops{t_void, spv.alloc_id(), f.id, thread_inactive, val};
    ops.insert(ops.end(), path.begin(), path.end());
    spv.emit_op(57 /* OpFunctionCall */, ops);
}

// The parameter, global or alloca a pointer into it comes from, ~0u if that cannot be said. Both sides of a phi / select are taken
// to be the same memory.
uint32_t AirLowering::mesh_pointer_root(uint32_t vid) {
    for (int depth = 0; depth < 64 && vid < mod.values.size(); ++depth) {
        const AirValue& v = mod.values[vid];
        if (v.kind == AirValue::Global) return vid;
        // (An address instruction's own type is not a pointer type here: the decoder keeps what it points to.)
        if (v.kind != AirValue::Inst && (v.type_id >= mod.types.size() || mod.types[v.type_id].kind != AirType::Pointer)) return ~0u;
        if (v.kind == AirValue::Param) return vid;
        if (v.kind == AirValue::Const) {
            if (v.elems.empty() || (v.ce_rec_code != 12 && v.ce_rec_code != 20 /* GEP */ && v.ce_rec_code != 11 /* cast */)) return ~0u;
            vid = v.elems[0];
            continue;
        }
        const AirInst* d = def_of(vid);
        if (d == nullptr) return ~0u;
        if (d->rec_code == 19 /* ALLOCA */) return vid;
        if (d->rec_code == 16 /* PHI */) {
            uint32_t next = ~0u;
            for (const auto& [in, bb] : d->phi_incoming) {
                if (in >= 0 && static_cast<uint32_t>(in) != vid) {
                    next = static_cast<uint32_t>(in);
                    break;
                }
            }
            vid = next;
        } else if ((d->rec_code == 29 || d->rec_code == 5 /* SELECT */) && d->args.size() >= 3) {
            vid = d->args[1];
        } else if ((d->rec_code == 43 /* GEP */ || (d->rec_code == 3 /* CAST */ && d->op_kind >= 9 /* of pointers */)) && !d->args.empty()) {
            vid = d->args[0];
        } else {
            return ~0u;
        }
    }
    return ~0u;
}

// The memory in mesh_bytes a pointer points into, or nullptr. Such a pointer's value is a byte offset (u64), so phis and
// selects of it need nothing special.
const AirLowering::ByteMemory* AirLowering::mesh_byte_root(uint32_t vid) {
    if (mesh_bytes.empty()) return nullptr;
    const auto it = mesh_bytes.find(mesh_pointer_root(vid));
    return it == mesh_bytes.end() ? nullptr : &it->second;
}

// Pointer to the word that holds byte `at` + `add`.
uint32_t AirLowering::mesh_word_ptr(const ByteMemory& m, uint32_t at, uint32_t add) {
    uint32_t b = at;
    if (add != 0) {
        b = spv.alloc_id();
        spv.emit_op(128 /* OpIAdd */, {t_u32, b, at, spv.const_u32(add)});
    }
    const uint32_t w = spv.alloc_id(), p = spv.alloc_id();
    spv.emit_op(194 /* OpShiftRightLogical */, {t_u32, w, b, spv.const_u32(2)});
    spv.emit_op(65 /* OpAccessChain */, {spv.type_pointer(m.storage, t_u32), p, m.var, w});
    return p;
}

// Where in its word a value of 1 or 2 bytes begins, in bits.
uint32_t AirLowering::mesh_bit_shift(uint32_t at, uint32_t add, uint32_t bytes) {
    const uint32_t sum = spv.alloc_id(), low = spv.alloc_id(), sh = spv.alloc_id();
    spv.emit_op(128 /* OpIAdd */, {t_u32, sum, at, spv.const_u32(add)});
    spv.emit_op(199 /* OpBitwiseAnd */, {t_u32, low, sum, spv.const_u32(bytes == 2 ? 2 : 3)});
    spv.emit_op(196 /* OpShiftLeftLogical */, {t_u32, sh, low, spv.const_u32(3)});
    return sh;
}

// A value of AIR type `air_t` at byte `at` + `add`; 0 for a type it does not know.
uint32_t AirLowering::mesh_bytes_load(const ByteMemory& m, uint32_t air_t, uint32_t at, uint32_t add) {
    if (air_t >= mod.types.size()) return 0;
    const AirType& t = mod.types[air_t];
    const uint32_t st = map_type(air_t);
    if (t.kind == AirType::Vector || t.kind == AirType::Array || t.kind == AirType::Struct) {
        const bool strct = t.kind == AirType::Struct;
        const uint32_t n = strct ? static_cast<uint32_t>(t.elems.size()) : t.count;
        if (n == 0 || n > 256 || t.elems.empty()) return 0;
        std::vector<uint32_t> ops{st, 0};
        for (uint32_t k = 0; k < n; ++k) {
            const uint32_t et = t.elems[strct ? k : 0];
            const uint64_t off = strct ? air_struct_field_offset(mod, air_t, k) : k * air_type_byte_size(mod, et);
            const uint32_t e = mesh_bytes_load(m, et, at, add + static_cast<uint32_t>(off));
            if (e == 0) return 0;
            ops.push_back(e);
        }
        ops[1] = spv.alloc_id();
        spv.emit_op(80 /* OpCompositeConstruct */, ops);
        return ops[1];
    }
    const uint32_t bytes = static_cast<uint32_t>(air_type_byte_size(mod, air_t));
    const uint32_t w = spv.alloc_id(), r = spv.alloc_id();
    const uint32_t ptr = mesh_word_ptr(m, at, add);
    spv.emit_op(61 /* OpLoad */, {t_u32, w, ptr});
    if (bytes == 8) {
        const uint32_t hi = spv.alloc_id(), v2 = spv.alloc_id(), ptr2 = mesh_word_ptr(m, at, add + 4);
        spv.emit_op(61 /* OpLoad */, {t_u32, hi, ptr2});
        spv.emit_op(80 /* OpCompositeConstruct */, {spv.type_vector(t_u32, 2), v2, w, hi});
        spv.emit_op(124 /* OpBitcast */, {t_u64, r, v2});
        return st == t_u64 ? r : 0;
    }
    if (bytes == 4) {
        if (st == t_u32) return w;
        spv.emit_op(124 /* OpBitcast */, {st, r, w});
        return r;
    }
    const uint32_t sh = mesh_bit_shift(at, add, bytes), part = spv.alloc_id(), s = spv.alloc_id();
    spv.emit_op(194 /* OpShiftRightLogical */, {t_u32, part, w, sh});
    if (st == t_bool) {
        spv.emit_op(199 /* OpBitwiseAnd */, {t_u32, s, part, spv.const_u32(1)});
        spv.emit_op(171 /* OpINotEqual */, {t_bool, r, s, spv.const_u32(0)});
    } else if (t.kind == AirType::Half) {
        spv.emit_op(113 /* OpUConvert */, {t_i16, s, part});
        spv.emit_op(124 /* OpBitcast */, {st, r, s});
    } else {
        spv.emit_op(113 /* OpUConvert */, {st, r, part});
    }
    return r;
}

bool AirLowering::mesh_bytes_store(const ByteMemory& m, uint32_t air_t, uint32_t val, uint32_t at, uint32_t add) {
    if (air_t >= mod.types.size()) return false;
    const AirType& t = mod.types[air_t];
    if (t.kind == AirType::Vector || t.kind == AirType::Array || t.kind == AirType::Struct) {
        const bool strct = t.kind == AirType::Struct;
        const uint32_t n = strct ? static_cast<uint32_t>(t.elems.size()) : t.count;
        if (n > 256 || t.elems.empty()) return false;
        for (uint32_t k = 0; k < n; ++k) {
            const uint32_t et = t.elems[strct ? k : 0];
            const uint64_t off = strct ? air_struct_field_offset(mod, air_t, k) : k * air_type_byte_size(mod, et);
            const uint32_t e = spv.alloc_id();
            spv.emit_op(81 /* OpCompositeExtract */, {map_type(et), e, val, k});
            if (!mesh_bytes_store(m, et, e, at, add + static_cast<uint32_t>(off))) return false;
        }
        return true;
    }
    const uint32_t st = map_type(air_t);
    const uint32_t bytes = static_cast<uint32_t>(air_type_byte_size(mod, air_t));
    auto put = [&](uint32_t word, uint32_t extra) {
        const uint32_t b = spv.alloc_id(), w = spv.alloc_id();
        spv.emit_op(128 /* OpIAdd */, {t_u32, b, at, spv.const_u32(add + extra)});
        spv.emit_op(194 /* OpShiftRightLogical */, {t_u32, w, b, spv.const_u32(2)});
        mesh_store(m.var, m.storage, t_u32, {w}, word);
    };
    if (bytes == 8) {
        if (st != t_u64) return false;
        const uint32_t v2 = spv.alloc_id(), lo = spv.alloc_id(), hi = spv.alloc_id();
        spv.emit_op(124 /* OpBitcast */, {spv.type_vector(t_u32, 2), v2, val});
        spv.emit_op(81 /* OpCompositeExtract */, {t_u32, lo, v2, 0});
        spv.emit_op(81, {t_u32, hi, v2, 1});
        put(lo, 0);
        put(hi, 4);
        return true;
    }
    uint32_t w = val;
    if (bytes == 4) {
        if (st != t_u32) {
            w = spv.alloc_id();
            spv.emit_op(124 /* OpBitcast */, {t_u32, w, val});
        }
        put(w, 0);
        return true;
    }
    // A part of a word: other threads may be writing its neighbours.
    w = spv.alloc_id();
    if (st == t_bool) {
        spv.emit_op(169 /* OpSelect */, {t_u32, w, val, spv.const_u32(1), spv.const_u32(0)});
    } else if (t.kind == AirType::Half) {
        const uint32_t s = spv.alloc_id();
        spv.emit_op(124 /* OpBitcast */, {t_i16, s, val});
        spv.emit_op(113 /* OpUConvert */, {t_u32, w, s});
    } else {
        spv.emit_op(113 /* OpUConvert */, {t_u32, w, val});
    }
    const uint32_t sh = mesh_bit_shift(at, add, bytes), mask = spv.alloc_id();
    uint32_t keep = spv.alloc_id(), bits = spv.alloc_id();
    spv.emit_op(196 /* OpShiftLeftLogical */, {t_u32, mask, spv.const_u32(bytes == 2 ? 0xFFFFu : 0xFFu), sh});
    spv.emit_op(200 /* OpNot */, {t_u32, keep, mask});
    spv.emit_op(196, {t_u32, bits, w, sh});
    if (thread_inactive != 0) {
        const uint32_t k2 = spv.alloc_id(), b2 = spv.alloc_id();
        spv.emit_op(169 /* OpSelect */, {t_u32, k2, thread_inactive, spv.const_u32(~0u), keep});
        spv.emit_op(169, {t_u32, b2, thread_inactive, spv.const_u32(0), bits});
        keep = k2;
        bits = b2;
    }
    const uint32_t p = mesh_word_ptr(m, at, add), a1 = spv.alloc_id(), a2 = spv.alloc_id();
    if (m.storage == kSpvStoragePrivate) {  // nobody else's
        const uint32_t old = spv.alloc_id();
        spv.emit_op(61 /* OpLoad */, {t_u32, old, p});
        spv.emit_op(199 /* OpBitwiseAnd */, {t_u32, a1, old, keep});
        spv.emit_op(197 /* OpBitwiseOr */, {t_u32, a2, a1, bits});
        spv.emit_op(62 /* OpStore */, {p, a2});
        return true;
    }
    spv.emit_op(240 /* OpAtomicAnd */, {t_u32, a1, p, spv.const_u32(2 /* Workgroup */), spv.const_u32(0), keep});
    spv.emit_op(241 /* OpAtomicOr */, {t_u32, a2, p, spv.const_u32(2), spv.const_u32(0), bits});
    return true;
}

// air.atomic.local.<operation>[.s|.u].i32(pointer, [value,] order, scope, volatile).
bool AirLowering::mesh_bytes_atomic(const ByteMemory& m, const AirInst& inst, uint32_t at) {
    const std::string& name = mod.values[inst.callee_val_idx].name;
    static constexpr char kPrefix[] = "air.atomic.local.";
    if (name.rfind(kPrefix, 0) != 0 || name.size() < 4 || name.compare(name.size() - 4, 4, ".i32") != 0 || thread_inactive != 0 ||
        m.storage == kSpvStoragePrivate) {
        return false;
    }
    const std::string op = name.substr(sizeof(kPrefix) - 1, name.size() - sizeof(kPrefix) - 3);
    static const std::pair<const char*, uint16_t> kOps[] = {
        {"load", 227},  {"store", 228}, {"xchg", 229},  {"add.s", 234}, {"add.u", 234}, {"sub.s", 235}, {"sub.u", 235},
        {"min.s", 236}, {"min.u", 237}, {"max.s", 238}, {"max.u", 239}, {"and.s", 240}, {"and.u", 240}, {"or.s", 241},
        {"or.u", 241},  {"xor.s", 242}, {"xor.u", 242}};
    for (const auto& [text, code] : kOps) {
        if (op != text) continue;
        const uint32_t p = mesh_word_ptr(m, at, 0), scope = spv.const_u32(2 /* Workgroup */), relaxed = spv.const_u32(0);
        if (code == 228) {
            const uint32_t v = get_val(inst.args[1]);
            spv.emit_op(code, {p, scope, relaxed, v});
            return true;
        }
        const uint32_t v = code == 227 ? 0 : get_val(inst.args[1]), r = spv.alloc_id();
        if (code == 227) spv.emit_op(code, {t_u32, r, p, scope, relaxed});
        else spv.emit_op(code, {t_u32, r, p, scope, relaxed, v});
        if (inst.val_idx != ~0u) {
            mod.values[inst.val_idx].spv_id = r;
            mod.values[inst.val_idx].spv_type = t_u32;
        }
        return true;
    }
    return false;
}

// An instruction that touches the payload or a threadgroup parameter. False: it touches neither, or needs nothing special.
bool AirLowering::mesh_lower_memory(const AirInst& inst) {
    const uint32_t rc = inst.rec_code;
    if (mesh_bytes.empty() || rc >= kNop || rc == 16 /* PHI */ || rc == 11 /* BR */ || rc == 12 /* SWITCH */ ||
        rc == 29 || rc == 5 /* SELECT */ || rc == 28 /* CMP2 */ || rc == 58 /* FREEZE */ || rc == 10 /* RET */) {
        return false;
    }
    bool any = false;
    for (uint32_t a : inst.args) any = any || mesh_byte_root(a) != nullptr;
    if (!any) return false;
    auto offset32 = [&](uint32_t vid) {
        const uint32_t v = get_val(vid), r = spv.alloc_id();
        spv.emit_op(113 /* OpUConvert */, {t_u32, r, v});
        return r;
    };
    const ByteMemory* m = mesh_byte_root(inst.args[0]);
    AirValue* out = inst.val_idx != ~0u ? &mod.values[inst.val_idx] : nullptr;
    if (m != nullptr && rc == 34 /* CALL */ && mod.values[inst.callee_val_idx].name.rfind("llvm.lifetime", 0) == 0) return true;
    if (m != nullptr && out && rc == 3 /* CAST */ && map_type(out->type_id) == t_u64) {
        out->spv_id = get_val(inst.args[0]);
        out->spv_type = t_u64;
        return true;
    }
    if (m != nullptr && out && rc == 43 /* GEP */) {
        uint32_t cur = inst.explicit_type;
        uint64_t fixed = 0;
        uint32_t sum = get_val(inst.args[0]);
        for (size_t k = 1; k < inst.args.size(); ++k) {
            const AirValue& iv = mod.values[inst.args[k]];
            if (k > 1) {
                if (cur >= mod.types.size() || mod.types[cur].elems.empty()) {
                    fail_reason = "Payload address into an unknown type";
                    return true;
                }
                if (mod.types[cur].kind == AirType::Struct) {
                    const uint32_t f = std::min(static_cast<uint32_t>(iv.u_val), static_cast<uint32_t>(mod.types[cur].elems.size() - 1));
                    fixed += air_struct_field_offset(mod, cur, f);
                    cur = mod.types[cur].elems[f];
                    continue;
                }
                cur = mod.types[cur].elems[0];
            }
            const uint64_t stride = air_type_byte_size(mod, cur);
            if (iv.kind == AirValue::Const && iv.ce_rec_code == 0 && !iv.is_undef) {
                fixed += static_cast<uint64_t>(iv.i_val) * stride;
                continue;
            }
            const uint32_t index = gep_index_u64(inst.args[k]), term = spv.alloc_id(), next = spv.alloc_id();
            spv.emit_op(132 /* OpIMul */, {t_u64, term, index, spv.const_u64(stride)});
            spv.emit_op(128 /* OpIAdd */, {t_u64, next, sum, term});
            sum = next;
        }
        if (fixed != 0) {
            const uint32_t next = spv.alloc_id();
            spv.emit_op(128 /* OpIAdd */, {t_u64, next, sum, spv.const_u64(fixed)});
            sum = next;
        }
        out->spv_id = sum;
        out->spv_type = t_u64;
        return true;
    }
    if (m != nullptr && out && rc == 20 /* LOAD */) {
        out->spv_id = mesh_bytes_load(*m, inst.explicit_type, offset32(inst.args[0]), 0);
        out->spv_type = map_type(inst.explicit_type);
        if (out->spv_id == 0) fail_reason = "Load of an unsupported type from the payload";
        return true;
    }
    if (m != nullptr && (rc == 44 || rc == 24 /* STORE */) && inst.args.size() >= 2 && mesh_byte_root(inst.args[1]) == nullptr) {
        const uint32_t val = get_val(inst.args[1]);
        if (!mesh_bytes_store(*m, mod.values[inst.args[1]].type_id, val, offset32(inst.args[0]), 0)) {
            fail_reason = "Store of an unsupported type into the payload";
        }
        return true;
    }
    if (m != nullptr && rc == 34 /* CALL */ && mesh_bytes_atomic(*m, inst, offset32(inst.args[0]))) return true;
    fail_reason = "Unsupported use of a payload / threadgroup pointer (" +
                  (rc == 34 ? mod.values[inst.callee_val_idx].name : "rc=" + std::to_string(rc)) + ")";
    return true;
}

// The calls and planned instructions of mesh and object functions. False: an ordinary instruction.
bool AirLowering::mesh_lower_inst(const AirInst& inst) {
    if (mesh_lower_memory(inst)) return true;
    switch (inst.rec_code) {
        case kNop: return true;
        case kCountInit:
            spv.emit_op(62 /* OpStore */,
                        {mesh_count_var, spv.const_null(mesh_kind == MeshKind::Object ? t_v3u32 : t_u32)});
            mesh_barrier();
            return true;
        case kCountStore: {
            const uint32_t v = mesh_kind == MeshKind::Object ? get_val(inst.args[0]) : mesh_to_u32(inst.args[0]);
            mesh_store(mesh_count_var, kSpvStorageWorkgroup, mesh_kind == MeshKind::Object ? t_v3u32 : t_u32, {}, v);
            return true;
        }
        case kSetOutputsMax:
            spv.emit_op(kOpSetMeshOutputs, {spv.const_u32(mesh_max_verts), spv.const_u32(mesh_max_prims)});
            return true;
        case kSetOutputs:
        case kSetOutputsWg: {
            uint32_t n = 0;
            if (inst.rec_code == kSetOutputsWg) {
                mesh_barrier();
                n = spv.alloc_id();
                spv.emit_op(61 /* OpLoad */, {t_u32, n, mesh_count_var});
            } else if (inst.args.empty()) {
                spv.emit_op(kOpSetMeshOutputs, {spv.const_u32(0), spv.const_u32(0)});
                return true;
            } else {
                n = mesh_to_u32(inst.args[0]);
            }
            // All vertices even without primitives: the function may write them all the same, unless it is known not to.
            const uint32_t prims = spv.alloc_id();
            spv.emit_op(12 /* OpExtInst */, {t_u32, prims, glsl_ext, 38 /* UMin */, n, spv.const_u32(mesh_max_prims)});
            uint32_t verts = spv.const_u32(mesh_max_verts);
            if (inst.rec_code == kSetOutputs && inst.args.size() > 1) {
                const uint32_t v = mesh_to_u32(inst.args[1]);
                spv.emit_op(12, {t_u32, verts = spv.alloc_id(), glsl_ext, 38, v, spv.const_u32(mesh_max_verts)});
            }
            spv.emit_op(kOpSetMeshOutputs, {verts, prims});
            return true;
        }
        case kPutPrimitive: {
            std::vector<uint32_t> ops{mesh_index_t, 0};
            for (size_t k = 1; k < inst.args.size(); ++k) ops.push_back(mesh_to_u32(inst.args[k]));
            const uint32_t which = mesh_to_u32(inst.args[0]);
            ops[1] = spv.alloc_id();
            spv.emit_op(80 /* OpCompositeConstruct */, ops);
            mesh_store(mesh_index_out, kSpvStorageOutput, mesh_index_t, {which}, ops[1]);
            return true;
        }
        case kPutIndices: {
            mesh_barrier();
            const uint32_t raw = spv.alloc_id(), n = spv.alloc_id();
            spv.emit_op(61 /* OpLoad */, {t_u32, raw, mesh_count_var});
            spv.emit_op(12 /* OpExtInst */, {t_u32, n, glsl_ext, 38 /* UMin */, raw, spv.const_u32(mesh_max_prims)});
            mesh_index_fn = spv.alloc_id();
            mesh_index_fn_t = spv.type_function(t_void, {t_u32});
            spv.emit_op(57 /* OpFunctionCall */, {t_void, spv.alloc_id(), mesh_index_fn, n});
            return true;
        }
        default: break;
    }
    if (inst.rec_code != 34 /* CALL */ || inst.callee_val_idx >= mod.values.size()) return false;
    const std::string& name = mod.values[inst.callee_val_idx].name;
    if (name == "llvm.bswap.i32" && inst.args.size() == 1 && inst.val_idx != ~0u) {
        const uint32_t v = get_val(inst.args[0]);
        auto op2 = [&](uint16_t op, uint32_t a, uint32_t b) {
            const uint32_t r = spv.alloc_id();
            spv.emit_op(op, {t_u32, r, a, b});
            return r;
        };
        const uint32_t hi = op2(196 /* shl */, v, spv.const_u32(24)), lo = op2(194 /* lshr */, v, spv.const_u32(24));
        const uint32_t s1 = op2(196, v, spv.const_u32(8)), s2 = op2(194, v, spv.const_u32(8));
        const uint32_t b1 = op2(199 /* and */, s1, spv.const_u32(0xFF0000)), b2 = op2(199, s2, spv.const_u32(0xFF00));
        const uint32_t o1 = op2(197 /* or */, hi, lo), o2 = op2(197, b1, b2);
        mod.values[inst.val_idx].spv_id = op2(197, o1, o2);
        mod.values[inst.val_idx].spv_type = t_u32;
        return true;
    }
    if (mesh_kind != MeshKind::Mesh || name.rfind("air.set_", 0) != 0 || name.find("_mesh") == std::string::npos) return false;
    auto is = [&](const char* s) { return name.rfind(s, 0) == 0; };
    const std::vector<uint32_t> a(inst.args.begin(), inst.args.end());
    auto field = [&](const char* semantic, bool primitive, uint32_t index) -> const MeshField* {
        for (const MeshField& f : mesh_fields) {
            if (f.semantic == semantic && f.primitive == primitive && f.index == index) return &f;
        }
        return nullptr;
    };
    const uint32_t index_var = mesh_corners == 1 ? mesh_index_out : mesh_index_wg;
    const uint32_t index_storage = mesh_corners == 1 ? kSpvStorageOutput : kSpvStorageWorkgroup;
    if (is("air.set_index_mesh") && a.size() == 3) {
        const uint32_t i = mesh_to_u32(a[1]), v = mesh_to_u32(a[2]);
        mesh_store(index_var, index_storage, t_u32, {i}, v);
        return true;
    }
    if (is("air.set_indices_mesh") && a.size() == 3) {
        const uint32_t vt = mod.values[a[2]].type_id;
        if (vt < mod.types.size() && mod.types[vt].kind == AirType::Vector && !mod.types[vt].elems.empty()) {
            const uint32_t v = get_val(a[2]), i = mesh_to_u32(a[1]), et = map_type(mod.types[vt].elems[0]);
            for (uint32_t k = 0; k < mod.types[vt].count; ++k) {
                uint32_t e = spv.alloc_id();
                spv.emit_op(81 /* OpCompositeExtract */, {et, e, v, k});
                if (et != t_u32) {
                    const uint32_t w = spv.alloc_id();
                    spv.emit_op(113 /* OpUConvert */, {t_u32, w, e});
                    e = w;
                }
                const uint32_t at = spv.alloc_id();
                spv.emit_op(128 /* OpIAdd */, {t_u32, at, i, spv.const_u32(k)});
                mesh_store(index_var, index_storage, t_u32, {at}, e);
            }
            return true;
        }
    }
    if (is("air.set_position_mesh") && a.size() == 3) {
        const uint32_t i = mesh_to_u32(a[1]), v = mesh_lanes(a[2], false);
        mesh_store(out_pos, kSpvStorageOutput, t_v4f32, {i}, v);
        if (clip_emul && out_clip_count == 0) {  // every fragment function reads it: keep
            const uint32_t one = spv.const_f32(1.0f);
            mesh_store(out_clip, kSpvStorageOutput, t_v4f32, {i}, spv.const_composite(t_v4f32, {one, one, one, one}));
        }
        return true;
    }
    if (is("air.set_point_size_mesh") && a.size() == 3) {
        if (const MeshField* f = field("air.point_size", false, 0); f && f->var) {
            const uint32_t i = mesh_to_u32(a[1]), v = as_f32(a[2]);
            mesh_store(f->var, kSpvStorageOutput, t_f32, {i}, v);
        }
        return true;
    }
    if (is("air.set_clip_distance_mesh") && a.size() == 4) {
        // (mesh, which distance, vertex, value), the order set_vertex_data_mesh has them in. No function seen has it.
        if (out_clip != 0) {
            const uint32_t k = mesh_to_u32(a[1]), i = mesh_to_u32(a[2]), v = as_f32(a[3]);
            mesh_store(out_clip, kSpvStorageOutput, t_f32, {i, k}, v);
        }
        return true;
    }
    if ((is("air.set_vertex_data_mesh") || is("air.set_primitive_data_mesh")) && a.size() == 4) {
        const MeshField* f = field("data", is("air.set_primitive_data_mesh"), static_cast<uint32_t>(mod.values[a[1]].u_val));
        if (mod.values[a[1]].kind != AirValue::Const || f == nullptr) {
            fail_reason = "Mesh output " + name + " of an unknown field";
        } else if (f->var != 0) {
            const uint32_t i = mesh_to_u32(a[2]), v = mesh_lanes(a[3], f->is_int);
            mesh_store(f->var, kSpvStorageOutput, f->is_int ? t_v4u32 : t_v4f32, {i}, v);
        }
        return true;
    }
    struct Scalar {
        const char *call, *semantic;
    };
    static const Scalar kScalars[] = {{"air.set_render_target_array_index_mesh", "air.render_target_array_index"},
                                      {"air.set_viewport_array_index_mesh", "air.viewport_array_index"},
                                      {"air.set_primitive_id_mesh", "air.primitive_id"},
                                      {"air.set_primitive_culled_mesh", "air.primitive_culled"}};
    for (const Scalar& s : kScalars) {
        if (!is(s.call) || a.size() != 3) continue;
        const MeshField* f = field(s.semantic, true, 0);
        if (f == nullptr || f->var == 0) return true;
        const uint32_t i = mesh_to_u32(a[1]);
        uint32_t v = mesh_to_u32(a[2]);
        if (f->var == mesh_cull_var) {
            const uint32_t w = v;
            v = spv.alloc_id();
            spv.emit_op(171 /* OpINotEqual */, {t_bool, v, w, spv.const_u32(0)});
        }
        mesh_store(f->var, kSpvStorageOutput, f->var == mesh_cull_var ? t_bool : t_u32, {i}, v);
        return true;
    }
    fail_reason = "Unsupported mesh call " + name + " (argc=" + std::to_string(a.size()) + ")";
    return true;
}

// The end of the function. An object function starts its mesh threadgroups here.
void AirLowering::mesh_ret(const AirInst& inst) {
    block_terminated = true;
    if (mesh_kind == MeshKind::Mesh) {
        spv.emit_op(253 /* OpReturn */, {});
        return;
    }
    uint32_t grid = spv.const_null(t_v3u32);
    if (mesh_count_wg) {
        mesh_barrier();
        grid = spv.alloc_id();
        spv.emit_op(61 /* OpLoad */, {t_v3u32, grid, mesh_count_var});
    } else if (!inst.args.empty()) {
        grid = get_val(inst.args[0]);
    }
    uint32_t c[3];
    for (uint32_t k = 0; k < 3; ++k) {
        c[k] = spv.alloc_id();
        spv.emit_op(81 /* OpCompositeExtract */, {t_u32, c[k], grid, k});
    }
    if (mesh_payload_var != 0) {
        spv.emit_op(kOpEmitMeshTasks, {c[0], c[1], c[2], mesh_payload_var});
    } else {
        spv.emit_op(kOpEmitMeshTasks, {c[0], c[1], c[2]});
    }
}

void AirLowering::mesh_emit_functions() {
    for (const auto& [key, f] : mesh_store_fns) {
        spv.begin_function(t_void, f.id, f.fn_t);
        const uint32_t off = spv.alloc_id(), val = spv.alloc_id(), p = spv.alloc_id();
        spv.emit_op(55 /* OpFunctionParameter */, {t_bool, off});
        spv.emit_op(55, {f.elem_t, val});
        std::vector<uint32_t> chain{spv.type_pointer(f.storage, f.elem_t), p, key.first};
        for (uint32_t k = 0; k < key.second; ++k) {
            chain.push_back(spv.alloc_id());
            spv.emit_op(55, {t_u32, chain.back()});
        }
        const uint32_t go = spv.alloc_id(), end = spv.alloc_id();
        spv.add_label();
        spv.emit_op(247 /* OpSelectionMerge */, {end, 0});
        spv.emit_op(250 /* OpBranchConditional */, {off, end, go});
        spv.add_label_id(go);
        spv.emit_op(65 /* OpAccessChain */, chain);
        spv.emit_op(62 /* OpStore */, {p, val});
        spv.emit_op(249 /* OpBranch */, {end});
        spv.add_label_id(end);
        spv.emit_op(253 /* OpReturn */, {});
        spv.end_function();
    }
    if (mesh_index_fn == 0) return;
    // for (p = thread; p < count; p += threads) out[p] = gathered[p]; with a late count over all primitives, those above it
    // empty.
    spv.begin_function(t_void, mesh_index_fn, mesh_index_fn_t);
    const uint32_t count = spv.alloc_id();
    spv.emit_op(55 /* OpFunctionParameter */, {t_u32, count});
    const uint32_t entry = spv.add_label();
    const uint32_t start = spv.alloc_id();
    spv.emit_op(61 /* OpLoad */, {t_u32, start, in_lidx});
    uint32_t c[3];
    for (uint32_t k = 0; k < 3; ++k) {
        c[k] = spv.alloc_id();
        spv.emit_op(81 /* OpCompositeExtract */, {t_u32, c[k], wg_size_const, k});
    }
    const uint32_t xy = spv.alloc_id(), step = spv.alloc_id();
    spv.emit_op(132 /* OpIMul */, {t_u32, xy, c[0], c[1]});
    spv.emit_op(132, {t_u32, step, xy, c[2]});
    const uint32_t head = spv.alloc_id(), body = spv.alloc_id(), cont = spv.alloc_id(), end = spv.alloc_id();
    const uint32_t p = spv.alloc_id(), next = spv.alloc_id(), more = spv.alloc_id();
    spv.emit_op(249 /* OpBranch */, {head});
    spv.add_label_id(head);
    spv.emit_op(245 /* OpPhi */, {t_u32, p, start, entry, next, cont});
    spv.emit_op(176 /* OpULessThan */, {t_bool, more, p, mesh_late_count ? spv.const_u32(mesh_max_prims) : count});
    spv.emit_op(246 /* OpLoopMerge */, {end, cont, 0});
    spv.emit_op(250 /* OpBranchConditional */, {more, body, end});
    spv.add_label_id(body);
    uint32_t drawn = 0;
    if (mesh_late_count) {
        drawn = spv.alloc_id();
        spv.emit_op(176 /* OpULessThan */, {t_bool, drawn, p, count});
    }
    if (mesh_corners > 1) {
        std::vector<uint32_t> ops{mesh_index_t, 0};
        const uint32_t base = spv.alloc_id();
        spv.emit_op(132 /* OpIMul */, {t_u32, base, p, spv.const_u32(mesh_corners)});
        for (uint32_t k = 0; k < mesh_corners; ++k) {
            const uint32_t i = spv.alloc_id(), ptr = spv.alloc_id();
            uint32_t v = spv.alloc_id();
            spv.emit_op(128 /* OpIAdd */, {t_u32, i, base, spv.const_u32(k)});
            spv.emit_op(65 /* OpAccessChain */, {spv.type_pointer(kSpvStorageWorkgroup, t_u32), ptr, mesh_index_wg, i});
            spv.emit_op(61 /* OpLoad */, {t_u32, v, ptr});
            if (drawn != 0) {
                const uint32_t s = spv.alloc_id();
                spv.emit_op(169 /* OpSelect */, {t_u32, s, drawn, v, spv.const_u32(0)});
                v = s;
            }
            ops.push_back(v);
        }
        ops[1] = spv.alloc_id();
        spv.emit_op(80 /* OpCompositeConstruct */, ops);
        const uint32_t ptr = spv.alloc_id();
        spv.emit_op(65 /* OpAccessChain */, {spv.type_pointer(kSpvStorageOutput, mesh_index_t), ptr, mesh_index_out, p});
        spv.emit_op(62 /* OpStore */, {ptr, ops[1]});
    } else if (drawn != 0) {
        // Two stores of constants: Mesa's software driver (the tests) cannot compile the store of a computed bool.
        const uint32_t ptr = spv.alloc_id(), keep = spv.alloc_id(), cull = spv.alloc_id(), both = spv.alloc_id();
        spv.emit_op(65 /* OpAccessChain */, {spv.type_pointer(kSpvStorageOutput, t_bool), ptr, mesh_cull_var, p});
        spv.emit_op(247 /* OpSelectionMerge */, {both, 0});
        spv.emit_op(250 /* OpBranchConditional */, {drawn, keep, cull});
        for (const uint32_t way : {keep, cull}) {
            spv.add_label_id(way);
            spv.emit_op(62 /* OpStore */, {ptr, spv.const_bool(way == cull)});
            spv.emit_op(249 /* OpBranch */, {both});
        }
        spv.add_label_id(both);
    }
    spv.emit_op(249 /* OpBranch */, {cont});
    spv.add_label_id(cont);
    spv.emit_op(128 /* OpIAdd */, {t_u32, next, p, step});
    spv.emit_op(249 /* OpBranch */, {head});
    spv.add_label_id(end);
    spv.emit_op(253 /* OpReturn */, {});
    spv.end_function();
}

}  // namespace machlator::gfx::metal::air

namespace machlator::gfx::metal {

bool lower_mesh_function_to_spirv(const MetallibFunction& fn, std::vector<uint32_t>& out_spirv, std::string& out_error,
                                  const std::vector<const MetallibFunction*>* linked, std::vector<uint32_t>* linked_uses) {
    MetallibFunction as_compute;  // the lowering takes its name and stage; the code comes from fn
    as_compute.name = fn.name;
    as_compute.stage = ShaderStage::Compute;
    as_compute.hash = fn.hash;
    air::AirLowering lowering(as_compute, out_spirv, out_error, linked, linked_uses);
    lowering.set_mesh(fn);
    return lowering.run();
}

}  // namespace machlator::gfx::metal
