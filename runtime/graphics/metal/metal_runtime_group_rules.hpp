// Three rules of a thread group that Apple's and Qualcomm's chips do not have and Arm's Mali does, met by a change of the
// translated shader (SPIR-V in, SPIR-V out). Nothing here knows of Vulkan or of the runtime, so it is tested on the PC.
//
// 1. Every thread of a group has to come to every barrier. A thread that has returned already, or went round a barrier,
//    ends the whole submission on a Mali: "INSTR_BARRIER_FAULT" (0x55), and the device is lost. The chips the games were
//    written for wait for the threads that are left. even_barriers() gives each way through a kernel the same number of
//    barriers: one that has fewer gets the missing ones where it joins the others or returns.
// 2. A group has at most 512 threads there; Metal allows 1024, and RE Engine's WhitePointCS uses them. split_group() makes
//    the kernel of one part of such a group: the same groups are then dispatched once for each part. Only for a kernel
//    whose threads neither wait for each other nor share group memory; for the others there is no such way.
// 3. Sixteen threads run together there, not 64. The translator makes Metal's SIMD-group, 32 threads, of half a wave of 64:
//    a sum over a cluster of 32 is undefined in a subgroup of 16, and every SIMD-group of a thread group gets the number 0
//    (SubgroupSize / 32). narrow_simd_groups() makes the subgroup the SIMD-group: sums over all of it, numbers of its own.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace machlator::gfx::metal::group_rules {

namespace detail {

enum Op : uint32_t {
    kOpEntryPoint = 15,
    kOpExecutionMode = 16,
    kOpCapability = 17,
    kOpTypeInt = 21,
    kOpConstant = 43,
    kOpFunction = 54,
    kOpFunctionEnd = 56,
    kOpFunctionCall = 57,
    kOpVariable = 59,
    kOpLoad = 61,
    kOpDecorate = 71,
    kOpCompositeExtract = 81,
    kOpCompositeInsert = 82,
    kOpIAdd = 128,
    kOpIMul = 132,
    kOpShiftRightLogical = 194,
    kOpControlBarrier = 224,
    kOpPhi = 245,
    kOpLoopMerge = 246,
    kOpSelectionMerge = 247,
    kOpLabel = 248,
    kOpBranch = 249,
    kOpBranchConditional = 250,
    kOpSwitch = 251,
    kOpReturn = 253,
};
constexpr uint32_t kMagic = 0x07230203u;
constexpr uint32_t kWorkgroupClass = 4;

inline uint32_t head(uint32_t op, uint32_t count) { return (count << 16) | op; }

struct Block {
    uint32_t id = 0;
    size_t begin = 0;       // its OpLabel
    size_t tail = 0;        // where something can be put at its end: the merge instruction, or else the terminator
    size_t terminator = 0;
    std::vector<uint32_t> succ;
    uint32_t barriers = 0;
    uint32_t before = 0;    // the most barriers on a way from the start of the function to this block
    bool reachable = false;
};

struct Barrier {
    uint32_t words[3] = {};  // execution scope, memory scope, semantics: ids of constants
};

struct Function {
    std::vector<Block> blocks;
    std::unordered_map<uint32_t, size_t> index;
    Barrier barrier;         // the first one of the function
    uint32_t barriers = 0;
    bool calls_barrier = false;
};

// The words of an instruction that name the blocks it goes to: [first, last) in steps of `step`.
struct Targets {
    size_t first = 0, last = 0, step = 1;
};
inline Targets targets_of(const std::vector<uint32_t>& w, size_t at) {
    const uint32_t op = w[at] & 0xffffu, count = w[at] >> 16;
    if (op == kOpBranch) return {at + 1, at + 2, 1};
    if (op == kOpBranchConditional) return {at + 2, at + 4, 1};
    if (op == kOpSwitch) return {at + 2, at + count, 2};  // default, then literal and label: 32-bit selectors only
    return {};
}

}  // namespace detail

struct Facts {
    bool parsed = false;
    uint32_t barriers = 0;      // OpControlBarrier in the kernel
    bool looped = false;        // one of them in a loop, or in a function the kernel calls: not evened out
    bool shared_memory = false; // it has threadgroup memory
    uint32_t added = 0;         // barriers even_barriers() put in
    uint32_t returns = 0;       // of these, how many places are a return
};

// What a kernel does with its group, without a change.
inline Facts facts_of(const std::vector<uint32_t>& w) {
    using namespace detail;
    Facts f;
    if (w.size() < 5 || w[0] != kMagic) return f;
    for (size_t i = 5; i < w.size();) {
        const uint32_t count = w[i] >> 16, op = w[i] & 0xffffu;
        if (count == 0 || count > w.size() - i) return Facts{};
        if (op == kOpControlBarrier) ++f.barriers;
        if (op == kOpVariable && count >= 4 && w[i + 3] == kWorkgroupClass) f.shared_memory = true;
        i += count;
    }
    f.parsed = true;
    return f;
}

// Rule 1. Changes `w` only when the answer's `added` is not 0.
inline Facts even_barriers(std::vector<uint32_t>& w) {
    using namespace detail;
    Facts facts = facts_of(w);
    if (!facts.parsed || facts.barriers == 0) return facts;
    uint32_t entry = 0;
    size_t entry_begin = 0, entry_end = 0;
    bool elsewhere = false;  // a barrier in a function that is not the entry point's
    {
        uint32_t current = 0;
        size_t begin = 0;
        for (size_t i = 5; i < w.size(); i += w[i] >> 16) {
            const uint32_t op = w[i] & 0xffffu;
            if (op == kOpEntryPoint && !entry) entry = w[i + 2];
            if (op == kOpFunction) {
                current = w[i + 2];
                begin = i;
            }
            if (op == kOpControlBarrier && current != entry) elsewhere = true;
            if (op == kOpFunctionEnd && current == entry) {
                entry_begin = begin;
                entry_end = i;
            }
        }
    }
    if (!entry_end || elsewhere) {
        facts.looped = true;
        return facts;
    }
    Function f;
    for (size_t i = entry_begin; i < entry_end; i += w[i] >> 16) {
        const uint32_t op = w[i] & 0xffffu;
        if (op == kOpLabel) {
            Block b;
            b.id = w[i + 1];
            b.begin = i;
            f.index[b.id] = f.blocks.size();
            f.blocks.push_back(std::move(b));
            continue;
        }
        if (f.blocks.empty()) continue;
        Block& b = f.blocks.back();
        if (op == kOpControlBarrier) {
            if (f.barriers++ == 0) std::copy_n(&w[i + 1], 3, f.barrier.words);
            ++b.barriers;
        } else if (op == kOpLoopMerge || op == kOpSelectionMerge) {
            b.tail = i;
        } else if (op >= kOpBranch && op <= 255) {  // OpBranch ... OpUnreachable
            b.terminator = i;
            if (!b.tail) b.tail = i;
            const Targets t = targets_of(w, i);
            for (size_t k = t.first; k < t.last; k += t.step) {
                if (std::find(b.succ.begin(), b.succ.end(), w[k]) == b.succ.end()) b.succ.push_back(w[k]);
            }
        }
    }
    if (f.blocks.empty()) return facts;
    for (const Block& b : f.blocks) {
        if (!b.terminator) return facts;
        for (uint32_t s : b.succ) {
            if (!f.index.count(s)) return facts;
        }
    }
    // An order in which a block comes after all that lead to it (the way back in a loop left out), and which edges those
    // ways back are.
    std::vector<size_t> order;
    std::unordered_set<uint64_t> back;
    {
        std::vector<uint8_t> state(f.blocks.size(), 0);  // 1: on the way, 2: done
        struct Step {
            size_t block, next;
        };
        std::vector<Step> stack{{0, 0}};
        state[0] = 1;
        while (!stack.empty()) {
            Step& s = stack.back();
            const Block& b = f.blocks[s.block];
            if (s.next < b.succ.size()) {
                const size_t to = f.index[b.succ[s.next++]];
                if (state[to] == 1) back.insert((static_cast<uint64_t>(s.block) << 32) | to);
                if (state[to] == 0) {
                    state[to] = 1;
                    stack.push_back({to, 0});
                }
            } else {
                state[s.block] = 2;
                order.push_back(s.block);
                stack.pop_back();
            }
        }
        std::reverse(order.begin(), order.end());
    }
    for (size_t b : order) f.blocks[b].reachable = true;
    // A barrier inside a loop is met as often as the loop goes round, which nobody knows here.
    for (size_t start : order) {
        if (!f.blocks[start].barriers) continue;
        std::vector<uint8_t> seen(f.blocks.size(), 0);
        std::vector<size_t> open{start};
        while (!open.empty()) {
            const size_t b = open.back();
            open.pop_back();
            for (uint32_t s : f.blocks[b].succ) {
                const size_t to = f.index[s];
                if (to == start) {
                    facts.looped = true;
                    return facts;
                }
                if (!seen[to]) {
                    seen[to] = 1;
                    open.push_back(to);
                }
            }
        }
    }
    std::vector<uint32_t> ways_in(f.blocks.size(), 0);
    uint32_t most = 0;
    for (size_t b : order) {
        const uint32_t after = f.blocks[b].before + f.blocks[b].barriers;
        for (uint32_t s : f.blocks[b].succ) {
            const size_t to = f.index[s];
            ++ways_in[to];
            if (!back.count((static_cast<uint64_t>(b) << 32) | to)) f.blocks[to].before = std::max(f.blocks[to].before, after);
        }
        if ((w[f.blocks[b].terminator] & 0xffffu) == kOpReturn) most = std::max(most, after);
    }
    // What goes where: barriers at the end of a block, and new blocks on edges that have none of their own.
    struct Edge {
        size_t from, to;
        uint32_t id, count;
    };
    std::unordered_map<size_t, uint32_t> at_end;  // block -> barriers
    std::vector<Edge> edges;
    uint32_t bound = w[3];
    for (size_t b : order) {
        const Block& from = f.blocks[b];
        const uint32_t after = from.before + from.barriers;
        if ((w[from.terminator] & 0xffffu) == kOpReturn && after < most) {
            at_end[b] += most - after;
            facts.added += most - after;
            ++facts.returns;
        }
        for (uint32_t s : from.succ) {
            const size_t to = f.index[s];
            if (back.count((static_cast<uint64_t>(b) << 32) | to) || f.blocks[to].before <= after) continue;
            const uint32_t missing = f.blocks[to].before - after;
            facts.added += missing;
            if (from.succ.size() == 1) {
                at_end[b] += missing;
            } else {
                edges.push_back({b, to, bound++, missing});
            }
        }
    }
    if (!facts.added) return facts;
    const auto put_barriers = [&f](std::vector<uint32_t>& out, uint32_t n) {
        for (uint32_t i = 0; i < n; ++i) {
            out.push_back(head(kOpControlBarrier, 4));
            out.insert(out.end(), f.barrier.words, f.barrier.words + 3);
        }
    };
    std::vector<uint32_t> out;
    out.reserve(w.size() + facts.added * 4 + edges.size() * 8);
    out.insert(out.end(), w.begin(), w.begin() + static_cast<ptrdiff_t>(f.blocks[0].begin));
    for (size_t b = 0; b < f.blocks.size(); ++b) {
        const Block& block = f.blocks[b];
        const size_t next = b + 1 < f.blocks.size() ? f.blocks[b + 1].begin : entry_end;
        const auto end = at_end.find(b);
        for (size_t i = block.begin; i < next; i += w[i] >> 16) {
            if (i == block.tail && end != at_end.end()) put_barriers(out, end->second);
            const size_t copy = out.size();
            const uint32_t count = w[i] >> 16, op = w[i] & 0xffffu;
            out.insert(out.end(), w.begin() + static_cast<ptrdiff_t>(i), w.begin() + static_cast<ptrdiff_t>(i + count));
            if (op == kOpPhi) {  // value, block it comes from, ...
                for (const Edge& e : edges) {
                    if (e.to != b) continue;
                    for (uint32_t k = 4; k < count; k += 2) {
                        if (out[copy + k] == f.blocks[e.from].id) out[copy + k] = e.id;
                    }
                }
            } else if (i == block.terminator) {
                const Targets t = targets_of(out, copy);
                for (const Edge& e : edges) {
                    if (e.from != b) continue;
                    for (size_t k = t.first; k < t.last; k += t.step) {
                        if (out[k] == f.blocks[e.to].id) out[k] = e.id;
                    }
                }
            }
        }
        // The new blocks stand right after the one they are entered from.
        for (const Edge& e : edges) {
            if (e.from != b) continue;
            out.push_back(head(kOpLabel, 2));
            out.push_back(e.id);
            put_barriers(out, e.count);
            out.push_back(head(kOpBranch, 2));
            out.push_back(f.blocks[e.to].id);
        }
    }
    out.insert(out.end(), w.begin() + static_cast<ptrdiff_t>(entry_end), w.end());
    out[3] = bound;
    w.swap(out);
    return facts;
}

struct Narrowed {
    uint32_t reductions = 0;  // over a cluster larger than the subgroup: now over the subgroup
    uint32_t numbers = 0;     // SubgroupSize / 32: now SubgroupSize / lanes
    uint32_t shuffles = 0;     // absolute/xor shuffles: lane operands are narrowed to actual lanes
    bool changed() const { return reductions || numbers || shuffles; }
};

// Rule 3, for a device whose subgroups have `lanes` threads, fewer than 32. Changes `w` only when the answer says so.
inline Narrowed narrow_simd_groups(std::vector<uint32_t>& w, uint32_t lanes) {
    using namespace detail;
    constexpr uint32_t kArithmetic = 63, kClustered = 67;  // capabilities GroupNonUniform...
    constexpr uint32_t kReduce = 0, kClusteredReduce = 3;  // group operations
    constexpr uint32_t kBuiltIn = 11, kSubgroupSize = 36;
    constexpr uint32_t kSimdShift = 5;                     // log2(32)
    Narrowed n;
    if (w.size() < 5 || w[0] != kMagic || lanes < 2 || lanes >= 32 || (lanes & (lanes - 1))) return n;
    std::unordered_map<uint32_t, uint32_t> constants;  // id -> value
    std::unordered_set<uint32_t> size_vars, sizes;     // the built-in's variables, and what was loaded from them
    uint32_t shift_id = 0;                             // the constant 5 the first of those numbers is shifted by
    uint32_t u32_type = 0;
    bool arithmetic = false;
    const auto wide = [&](size_t i, uint32_t op, uint32_t count) {
        if (op < 349 || op > 364 || count < 7 || w[i + 4] != kClusteredReduce) return false;  // IAdd ... LogicalXor
        const auto c = constants.find(w[i + 6]);
        return c != constants.end() && c->second > lanes;
    };
    const auto number = [&](size_t i, uint32_t op, uint32_t count) {
        if (op != kOpShiftRightLogical || count != 5 || !sizes.count(w[i + 3])) return false;
        const auto c = constants.find(w[i + 4]);
        return c != constants.end() && c->second == kSimdShift;
    };
    for (size_t i = 5; i < w.size();) {
        const uint32_t count = w[i] >> 16, op = w[i] & 0xffffu;
        if (count == 0 || count > w.size() - i) return Narrowed{};
        if (op == kOpCapability && w[i + 1] == kArithmetic) arithmetic = true;
        if (op == 32 /* OpTypeInt */ && count >= 4 && w[i + 2] == 32 && w[i + 3] == 0) u32_type = w[i + 1];
        if ((op == 345 /* OpGroupNonUniformShuffle */ || op == 346 /* OpGroupNonUniformShuffleXor */) &&
            count >= 7) ++n.shuffles;
        if (op == kOpDecorate && count == 4 && w[i + 2] == kBuiltIn && w[i + 3] == kSubgroupSize) size_vars.insert(w[i + 1]);
        if (op == kOpConstant && count == 4) constants[w[i + 2]] = w[i + 3];
        if (op == kOpLoad && size_vars.count(w[i + 3])) sizes.insert(w[i + 2]);
        if (wide(i, op, count)) ++n.reductions;
        if (number(i, op, count)) {
            ++n.numbers;
            if (!shift_id) shift_id = w[i + 4];
        }
        i += count;
    }
    if (!n.changed()) return n;
    uint32_t lanes_shift = 0;
    while ((1u << lanes_shift) < lanes) ++lanes_shift;
    const uint32_t base_bound = w[3];
    const uint32_t lanes_id = base_bound;  // the new lanes constant
    uint32_t mask_id = 0, next_lane_id = 0;
    std::vector<uint32_t> lane_ids;
    lane_ids.reserve(n.shuffles);
    if (n.shuffles && u32_type) {
        mask_id = base_bound + 1;
        next_lane_id = base_bound + 2;
        lane_ids.resize(n.shuffles);
        for (uint32_t& id : lane_ids) id = next_lane_id++;
        w[3] = next_lane_id;
    }
    std::vector<uint32_t> out;
    out.reserve(w.size() + 8);
    out.insert(out.end(), w.begin(), w.begin() + 5);
    out[3] = w[3];
    uint32_t shuffled = 0;
    for (size_t i = 5; i < w.size(); i += w[i] >> 16) {
        const uint32_t count = w[i] >> 16, op = w[i] & 0xffffu;
        if (n.shuffles && u32_type && (op == 345 || op == 346) && count >= 7) {
            const uint32_t lane_id = lane_ids[shuffled++];
            out.push_back(head(197, 5));  // OpBitwiseAnd
            out.push_back(u32_type);
            out.push_back(lane_id);
            out.push_back(w[i + 5]);      // original lane/mask operand
            out.push_back(mask_id);
        }
        const size_t copy = out.size();
        out.insert(out.end(), w.begin() + static_cast<ptrdiff_t>(i), w.begin() + static_cast<ptrdiff_t>(i + count));
        if (n.shuffles && u32_type && op == 32 && w[i + 1] == u32_type) {
            out.push_back(head(43, 4));  // OpConstant u32
            out.push_back(u32_type);
            out.push_back(mask_id);
            out.push_back(lanes - 1);
        }
        if (n.shuffles && u32_type && (op == 345 || op == 346) && count >= 7) {
            out[copy + 5] = lane_ids[shuffled - 1];
        }
        if (wide(i, op, count)) {  // type, result, scope, operation, value, cluster size
            out[copy + 4] = kReduce;
            out.erase(out.begin() + static_cast<ptrdiff_t>(copy + 6));
            out[copy] = head(op, count - 1);
        } else if (number(i, op, count)) {
            out[copy + 4] = lanes_id;
        } else if (n.reductions && !arithmetic && op == kOpCapability && w[i + 1] == kClustered) {
            out.push_back(head(kOpCapability, 2));
            out.push_back(kArithmetic);
            arithmetic = true;
        } else if (n.numbers && op == kOpConstant && w[i + 2] == shift_id) {
            out.insert(out.end(), {head(kOpConstant, 4), w[i + 1], lanes_id, lanes_shift});
        }
    }
    if (n.numbers) ++out[3];
    w.swap(out);
    return n;
}

// Into how many parts a group of x * y * z threads has to go for a device with these limits, by its width. 1: it fits,
// 0: it cannot be done.
inline uint32_t parts_of_group(uint32_t x, uint32_t y, uint32_t z, const uint32_t max_size[3], uint32_t max_threads) {
    if (!x || !y || !z || !max_threads || y > max_size[1] || z > max_size[2]) return 0;
    const uint64_t threads = static_cast<uint64_t>(x) * y * z;
    for (uint32_t parts = 1; parts <= 16 && parts <= x; ++parts) {
        if (x % parts == 0 && x / parts <= max_size[0] && threads / parts <= max_threads) return parts;
    }
    return 0;
}

enum class Split { kDone, kWaits, kSharesMemory, kSubgroups, kUnknownForm };
inline const char* split_text(Split s) {
    switch (s) {
    case Split::kDone: return "split";
    case Split::kWaits: return "its threads wait for each other";
    case Split::kSharesMemory: return "its threads share group memory";
    case Split::kSubgroups: return "it uses SIMD-group operations";
    case Split::kUnknownForm: return "its form is not the translator's";
    }
    return "?";
}

// Rule 2: the kernel of part `part` of `parts` of a group of x * y * z threads. The specialisation constants of the group's
// size keep saying x, y, z: what the kernel calculates from them stays true.
inline Split split_group(std::vector<uint32_t>& w, uint32_t x, uint32_t y, uint32_t z, uint32_t parts, uint32_t part) {
    using namespace detail;
    const Facts facts = facts_of(w);
    if (!facts.parsed || !parts || part >= parts || x % parts != 0) return Split::kUnknownForm;
    if (facts.barriers) return Split::kWaits;
    if (facts.shared_memory) return Split::kSharesMemory;
    constexpr uint32_t kDecBuiltIn = 11, kBiWorkgroupSize = 25, kBiWorkgroupId = 26, kBiLocalId = 27, kBiGlobalId = 28,
                       kBiLocalIndex = 29, kBiSubgroupFirst = 36, kBiSubgroupLast = 41;
    uint32_t t_uint = 0, workgroup_id = 0, local_id = 0, global_id = 0, local_index = 0;
    size_t size_decoration = 0, size_mode = 0, first_function = 0;
    for (size_t i = 5; i < w.size(); i += w[i] >> 16) {
        const uint32_t count = w[i] >> 16, op = w[i] & 0xffffu;
        if (op >= 333 && op <= 366) return Split::kSubgroups;
        if (op == kOpDecorate && count >= 4 && w[i + 2] == kDecBuiltIn) {
            const uint32_t what = w[i + 3];
            if (what >= kBiSubgroupFirst && what <= kBiSubgroupLast) return Split::kSubgroups;
            if (what == kBiWorkgroupSize) size_decoration = i;
            if (what == kBiWorkgroupId) workgroup_id = w[i + 1];
            if (what == kBiLocalId) local_id = w[i + 1];
            if (what == kBiGlobalId) global_id = w[i + 1];
            if (what == kBiLocalIndex) local_index = w[i + 1];
        } else if (op == kOpExecutionMode && count == 6 && w[i + 2] == 17) {
            size_mode = i;
        } else if (op == kOpTypeInt && w[i + 2] == 32 && w[i + 3] == 0) {
            t_uint = w[i + 1];
        } else if (op == kOpFunction && !first_function) {
            first_function = i;
        } else if (first_function && op != kOpLoad) {
            // A variable read in another way than as a whole. Literals are looked at too: a kernel is refused for nothing
            // at worst, and only where a number is the same as one of these ids.
            if ((op == 65 || op == 66 || op == kOpFunctionCall) && count >= 4) {
                for (uint32_t k = 3; k < count; ++k) {
                    const uint32_t id = w[i + k];
                    if (id == local_id || id == global_id || id == local_index) return Split::kUnknownForm;
                }
            }
        }
    }
    if (!size_decoration || !size_mode || !first_function || !t_uint || !local_id || !workgroup_id) return Split::kUnknownForm;
    uint32_t bound = w[3];
    const uint32_t c_x = bound++, c_y = bound++, c_first = bound++;
    std::vector<uint32_t> out;
    out.reserve(w.size() + 256);
    const auto put = [&out](uint32_t op, std::initializer_list<uint32_t> operands) {
        out.push_back(head(op, static_cast<uint32_t>(operands.size()) + 1));
        out.insert(out.end(), operands);
    };
    out.insert(out.end(), w.begin(), w.begin() + 5);
    // The type of a variable's value, from the load of any of the three-lane ones; 0 when none of them is read.
    uint32_t t_uvec3 = 0;
    for (size_t i = first_function; i < w.size() && !t_uvec3; i += w[i] >> 16) {
        if ((w[i] & 0xffffu) == kOpLoad && (w[i + 3] == workgroup_id || w[i + 3] == local_id || w[i + 3] == global_id)) {
            t_uvec3 = w[i + 1];
        }
    }
    for (size_t i = 5; i < w.size(); i += w[i] >> 16) {
        const uint32_t count = w[i] >> 16, op = w[i] & 0xffffu;
        if (i == size_decoration) continue;  // the constant stays, but it is not the size of what runs any more
        if (i == size_mode) {
            put(kOpExecutionMode, {w[i + 1], 17, x / parts, y, z});
            continue;
        }
        if (i == first_function) {
            put(kOpConstant, {t_uint, c_x, x});
            put(kOpConstant, {t_uint, c_y, y});
            put(kOpConstant, {t_uint, c_first, x / parts * part});
        }
        const uint32_t from = op == kOpLoad ? w[i + 3] : 0;
        if (!from || (from != local_id && from != global_id && from != local_index)) {
            out.insert(out.end(), w.begin() + static_cast<ptrdiff_t>(i), w.begin() + static_cast<ptrdiff_t>(i + count));
            continue;
        }
        if (!t_uvec3) return Split::kUnknownForm;
        const uint32_t type = w[i + 1], result = w[i + 2];
        // The thread's place in the whole group: its place in the part, and the threads of the parts before.
        const uint32_t local = bound++, in_part = bound++, lx = bound++;
        put(kOpLoad, {t_uvec3, local, local_id});
        put(kOpCompositeExtract, {t_uint, in_part, local, 0});
        put(kOpIAdd, {t_uint, lx, in_part, c_first});
        if (from == local_id) {
            put(kOpCompositeInsert, {type, result, lx, local, 0});
        } else if (from == global_id) {
            const uint32_t global = bound++, group = bound++, group_x = bound++, before = bound++, gx = bound++;
            put(kOpLoad, {t_uvec3, global, global_id});
            put(kOpLoad, {t_uvec3, group, workgroup_id});
            put(kOpCompositeExtract, {t_uint, group_x, group, 0});
            put(kOpIMul, {t_uint, before, group_x, c_x});
            put(kOpIAdd, {t_uint, gx, before, lx});
            put(kOpCompositeInsert, {type, result, gx, global, 0});
        } else {
            const uint32_t ly = bound++, lz = bound++, rows_z = bound++, rows = bound++, before = bound++;
            put(kOpCompositeExtract, {t_uint, ly, local, 1});
            put(kOpCompositeExtract, {t_uint, lz, local, 2});
            put(kOpIMul, {t_uint, rows_z, lz, c_y});
            put(kOpIAdd, {t_uint, rows, rows_z, ly});
            put(kOpIMul, {t_uint, before, rows, c_x});
            put(kOpIAdd, {type, result, before, lx});
        }
    }
    out[3] = bound;
    w.swap(out);
    return Split::kDone;
}

}  // namespace machlator::gfx::metal::group_rules
