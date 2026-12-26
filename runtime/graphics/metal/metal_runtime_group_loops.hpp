// Barriers in loops that the threads of a group leave at different times, for Arm's Mali (SPIR-V in, SPIR-V out; the rest of
// its rules: metal_runtime_group_rules.hpp).
//
//     for (uint i = thread; i < count; i += 32) { ...; threadgroup_barrier(); ... }
//
// With 40 things to do, 8 of the 32 threads come round once more than the others and wait at a barrier the others will never
// reach. Apple's and Qualcomm's chips count the threads that are left; a Mali ends the submission with fault 0x55
// (INSTR_BARRIER_FAULT). RE Engine's CS_MiniClusterCompaction is such a kernel, and was in every command buffer that stopped so.
//
// hold_loops() keeps every thread in the loop until the last one is done. One that would have left skips all work from then
// on and only comes to the barriers. For this the body is cut at its barriers, each part stands under "is this thread still
// at work", and at the end of a round the threads count who has left. All of them meet the same barriers in the same order,
// which is what SPIR-V asks for. A loop that all threads leave together (its end depends on nothing a thread has of its own) stays
// as it is.
//
// The same kernel asks "which of my SIMD-group's 32 threads ..." (simd_ballot). Where 16 threads run together the driver
// answers for 16. group_ballots() asks through group memory instead: each thread sets its bit, all wait, all read.
//
// What does not have the form known here is left alone, and `why_not` says why. Nothing here knows of Vulkan or the runtime.
// Tested by tests/test_metal_logic/group_loops_test.cpp, which runs the kernels thread by thread.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace machlator::gfx::metal::group_rules {

struct Held {
    uint32_t loops = 0;     // loops with a barrier
    uint32_t together = 0;  // of these, all threads leave at once: as they were
    uint32_t held = 0;      // of these, changed
    uint32_t ballots = 0;   // questions to a SIMD-group that go through group memory now
    const char* why_not = nullptr;  // set: the kernel is as it was
    bool changed() const { return held || ballots; }
};

namespace loops {

using Words = std::vector<uint32_t>;

enum Op : uint32_t {
    kUndef = 1, kExtInst = 12, kEntryPoint = 15, kExecutionMode = 16, kTypeBool = 20, kTypeInt = 21, kTypeImage = 25, kTypeSampler = 26,
    kTypeSampledImage = 27, kTypeArray = 28, kTypePointer = 32, kConstantTrue = 41, kConstantFalse = 42, kConstant = 43,
    kSpecConstantOp = 52, kFunction = 54, kISub = 130, kFunctionEnd = 56, kFunctionCall = 57, kVariable = 59, kLoad = 61, kStore = 62,
    kAccessChain = 65, kDecorate = 71, kVectorShuffle = 79, kCompositeConstruct = 80, kCompositeExtract = 81, kCompositeInsert = 82,
    kCopyObject = 83, kSampledImage = 86, kImage = 100, kConvertUToPtr = 120, kIMul = 132, kLogicalNotEqual = 165, kLogicalNot = 168,
    kSelect = 169, kIEqual = 170, kUGreaterThanEqual = 174, kShiftRight = 194, kShiftLeft = 196, kBitAnd = 199, kNot = 200, kControlBarrier = 224,
    kAtomicStore = 228, kAtomicIAdd = 234, kAtomicAnd = 240, kAtomicOr = 241, kPhi = 245, kLoopMerge = 246, kSelectionMerge = 247,
    kLabel = 248, kBranch = 249, kBranchConditional = 250, kSwitch = 251, kReturn = 253, kUnreachable = 255, kBallot = 339,
};
constexpr uint32_t kInput = 1, kUniform = 2, kWorkgroup = 4, kFunctionClass = 7, kPushConstant = 9, kPhysicalStorage = 5349;  // storage classes
constexpr uint32_t kDecBuiltIn = 11, kBiNumWorkgroups = 24, kBiWorkgroupSize = 25, kBiWorkgroupId = 26, kBiLocalIndex = 29,
                   kBiSubgroupFirst = 36, kBiSubgroupLane = 41, kBiSubgroupMasks = 4416;

inline uint32_t op_of(const Words& w, size_t at) { return w[at] & 0xffffu; }
inline uint32_t size_of(const Words& w, size_t at) { return w[at] >> 16; }
inline void put(Words& out, uint32_t op, std::initializer_list<uint32_t> operands) {
    out.push_back(static_cast<uint32_t>(operands.size() + 1) << 16 | op);
    out.insert(out.end(), operands);
}

inline bool ends_block(uint32_t op) { return op >= kBranch && op <= kUnreachable; }
// Instructions of a function that have a result, behind its type.
inline bool has_result(uint32_t op) {
    return op != kStore && op != 63 && op != 99 && op != kControlBarrier && op != 225 && op != kAtomicStore && op != kLoopMerge &&
           op != kSelectionMerge && op != kLabel && !ends_block(op);
}

// The words of an instruction that are ids of values: [first, last), for a phi every second one. False: not known here.
struct Uses {
    size_t first = 0, last = 0, step = 1;
};
inline bool uses_of(const Words& w, size_t at, Uses& u) {
    const uint32_t op = op_of(w, at);
    const size_t n = size_of(w, at), end = at + n;
    const auto image = [&](size_t before_mask) {  // the image operands' mask is a number
        u = {at + 3, std::min(end, at + before_mask), 1};
        return n <= before_mask;                  // with more operands: left alone (a mask, then ids)
    };
    switch (op) {
    case kUndef: case kVariable: case kLoopMerge: case kSelectionMerge: case kLabel: case kBranch: case kReturn: case kUnreachable:
    case kControlBarrier: case 225: u = {}; return true;
    case kExtInst: u = {at + 5, end, 1}; return true;
    case kLoad: u = {at + 3, at + 4, 1}; return true;
    case kStore: case 63: u = {at + 1, at + 3, 1}; return true;                                 // 63: OpCopyMemory
    case kVectorShuffle: case kCompositeInsert: u = {at + 3, at + 5, 1}; return true;
    case kCompositeExtract: u = {at + 3, at + 4, 1}; return true;
    case kBranchConditional: case kSwitch: u = {at + 1, at + 2, 1}; return true;
    case kPhi: u = {at + 3, end, 2}; return true;
    case kAtomicStore: u = {at + 1, end, 1}; return true;
    case 99: u = {at + 1, std::min(end, at + 4), 1}; return n <= 4;                             // OpImageWrite
    case 87: case 88: case 91: case 92: case 95: case 98: {                                     // samples, fetch, read
        if (image(5)) return true;
        u = {at + 3, end, 1};
        // A mask of Bias / Lod / Grad / ConstOffset and the like is small: an id of that value would be a type or a constant,
        // which is never renamed.
        return w[at + 5] < 0x80;
    }
    case 89: case 90: case 93: case 94: case 96: case 97: {
        if (image(6)) return true;
        u = {at + 3, end, 1};
        return w[at + 6] < 0x80;
    }
    case 342: u = {at + 5, end, 1}; return true;                                                // ballot bit count
    default: break;
    }
    if (op >= 349 && op <= 364) {
        u = {at + 5, end, 1};
        return true;
    }
    if (op >= 333 && op <= 366) {
        u = {at + 4, end, 1};
        return true;
    }
    if (op == kFunctionCall || (op >= 65 && op <= 70 && op != 68 && op != 69) || (op >= 77 && op <= 86) || (op >= 100 && op <= 107) ||
        (op >= 109 && op <= 205) || (op >= 207 && op <= 215) || op == 227 || (op >= 229 && op <= 242) || op == 400 || op == 60) {
        u = {at + 3, end, 1};
        return true;
    }
    return false;
}

struct Block {
    uint32_t id = 0;
    std::vector<size_t> ins;  // its instructions, the label first
    uint32_t merge = 0;       // of its merge instruction
    uint32_t again = 0;       // the continue target: the block is the head of a loop
    std::vector<uint32_t> succ;
    bool barrier = false;
    size_t last() const { return ins.back(); }
};

using Set = std::unordered_set<uint32_t>;

struct Module {
    const Words& w;
    uint32_t entry = 0;
    size_t entry_at = 0, decl_end = 0, begin = 0, end = 0;  // OpEntryPoint, the first function, the entry function
    std::vector<Block> blocks;
    std::unordered_map<uint32_t, size_t> index;     // label -> blocks
    std::unordered_map<uint32_t, size_t> def;       // id -> its instruction, of the declarations and the entry function
    std::unordered_map<uint32_t, uint32_t> builtin; // variable or constant -> BuiltIn
    std::unordered_map<uint32_t, Set> inside;       // head of a loop -> its blocks, those on the way out of it too
    std::unordered_map<uint32_t, Set> round;        // head of a loop -> the blocks one can come round from
    std::unordered_map<uint32_t, uint32_t> value;   // OpConstant
    uint32_t t_bool = 0, t_uint = 0, size_id = 0;
    uint32_t local_size[3] = {};
    bool barrier_elsewhere = false, ballot_elsewhere = false;
    const char* bad = nullptr;

    const Block& at(uint32_t id) const { return blocks[index.at(id)]; }
    bool conditional(const Block& b) const { return op_of(w, b.last()) == kBranchConditional || op_of(w, b.last()) == kSwitch; }

    explicit Module(const Words& words) : w(words) {
        if (w.size() < 5 || w[0] != 0x07230203u) {
            bad = "no SPIR-V";
            return;
        }
        uint32_t fn = 0;
        for (size_t i = 5; i < w.size(); i += size_of(w, i)) {
            const uint32_t n = size_of(w, i), op = op_of(w, i);
            if (!n || n > w.size() - i) {
                bad = "cut SPIR-V";
                return;
            }
            if (op == kFunction) {
                fn = w[i + 2];
                if (!decl_end) decl_end = i;
                if (fn == entry) begin = i;
            } else if (op == kFunctionEnd) {
                if (fn == entry) end = i;
                fn = 0;
            }
            if (!decl_end) {
                if (op == kEntryPoint && !entry) {
                    entry = w[i + 2];
                    entry_at = i;
                } else if (op == kExecutionMode && n == 6 && w[i + 2] == 17) {
                    std::copy_n(&w[i + 3], 3, local_size);
                } else if (op == kDecorate && n == 4 && w[i + 2] == kDecBuiltIn) {
                    builtin[w[i + 1]] = w[i + 3];
                    if (w[i + 3] == kBiWorkgroupSize) size_id = w[i + 1];
                } else if (op == kTypeBool) {
                    t_bool = w[i + 1];
                    def[w[i + 1]] = i;
                } else if (op == kTypeInt && w[i + 2] == 32 && w[i + 3] == 0) {
                    t_uint = w[i + 1];
                    def[w[i + 1]] = i;
                } else if (op >= 19 && op <= 39) {
                    def[w[i + 1]] = i;
                } else if ((op >= kConstantTrue && op <= kSpecConstantOp) || op == kVariable || op == kUndef) {
                    def[w[i + 2]] = i;
                    if (op == kConstant && n == 4) value[w[i + 2]] = w[i + 3];
                }
                continue;
            }
            if (fn != entry) {
                barrier_elsewhere = barrier_elsewhere || op == kControlBarrier;
                ballot_elsewhere = ballot_elsewhere || (op >= 333 && op <= 366);
                continue;
            }
            if (op == kFunction) continue;
            if (op == kLabel) {
                index[w[i + 1]] = blocks.size();
                blocks.emplace_back().id = w[i + 1];
            }
            if (blocks.empty()) continue;
            Block& b = blocks.back();
            if (op == kFunctionEnd) continue;
            b.ins.push_back(i);
            if (op == kControlBarrier) b.barrier = true;
            if (op == kLoopMerge) b.again = w[i + 2];
            if (op == kLoopMerge || op == kSelectionMerge) b.merge = w[i + 1];
            if (op == kBranch) b.succ = {w[i + 1]};
            if (op == kBranchConditional) b.succ = {w[i + 2], w[i + 3]};
            if (op == kSwitch) {
                for (uint32_t k = 2; k < n; k += 2) b.succ.push_back(w[i + k]);
            }
            Uses u;
            if (!ends_block(op) && !uses_of(w, i, u)) bad = "an instruction that is not known here";
            if (op == 252 || op == 254) bad = "a kernel that ends in another way than by a return";
            if (has_result(op)) def[w[i + 2]] = i;
        }
        if (bad) return;
        if (!begin || !end || blocks.empty() || !t_bool || !t_uint) {
            bad = "no entry point of the usual form";
            return;
        }
        for (const Block& b : blocks) {
            if (b.ins.size() < 2 || !ends_block(op_of(w, b.last()))) bad = "a block without an end";
            for (uint32_t s : b.succ) {
                if (!index.count(s)) bad = "a way to a block that is not there";
            }
            if (b.merge && !index.count(b.merge)) bad = "a merge block that is not there";
            if (b.again && !index.count(b.again)) bad = "a continue block that is not there";
        }
        if (bad) return;
        std::unordered_map<uint32_t, std::vector<uint32_t>> from;
        for (const Block& b : blocks) {
            for (uint32_t s : b.succ) from[s].push_back(b.id);
        }
        for (const Block& b : blocks) {
            if (!b.again) continue;
            Set& in = inside[b.id];
            in.insert(b.id);
            std::vector<uint32_t> open{b.id};
            while (!open.empty()) {
                const uint32_t x = open.back();
                open.pop_back();
                for (uint32_t s : at(x).succ) {
                    if (s != b.merge && in.insert(s).second) open.push_back(s);
                }
            }
            Set& back = round[b.id];
            back.insert(b.id);
            for (uint32_t s : from[b.id]) {
                if (in.count(s) && back.insert(s).second) open.push_back(s);
            }
            while (!open.empty()) {
                const uint32_t x = open.back();
                open.pop_back();
                for (uint32_t s : from[x]) {
                    if (in.count(s) && back.insert(s).second) open.push_back(s);
                }
            }
        }
    }

    bool is_end(const Block& head, uint32_t id) const { return id == head.merge || id == head.again; }
};

// The blocks of a choice in a loop, without those that are reached only by leaving the loop or going round it.
inline Set own_blocks(const Module& m, const Block& choice, const Block& loop) {
    Set in;
    std::vector<uint32_t> open;
    const auto go = [&](uint32_t s) {
        if (s == choice.merge || m.is_end(loop, s)) return;
        if (in.insert(s).second) open.push_back(s);
    };
    for (uint32_t s : choice.succ) go(s);
    while (!open.empty()) {
        const uint32_t x = open.back();
        open.pop_back();
        for (uint32_t s : m.at(x).succ) go(s);
    }
    return in;
}

// What is the same for all threads of a group: values, and whether they come to a block together. A block depends on a choice
// when one way from there leads to it for certain and another does not; threads that choose differently do not come to such a
// block together, nor to one that depends on it. The end of a loop is a choice like any other, on which its head depends.
struct Same {
    const Module& m;
    const Set& known;            // values that are the same, whatever they look like
    Set differ;                  // ids that may differ from thread to thread
    Set alone;                   // blocks some threads may come to without the others
    const char* bad = nullptr;
    struct Choice {
        const Block* block;
        std::vector<uint32_t> depend;  // blocks that depend on it
    };
    std::vector<Choice> choices;
    struct Written {
        uint32_t block, value;
        size_t pointer;          // the word that names it
    };
    std::unordered_map<uint32_t, std::vector<Written>> written;  // variable of the function -> its stores
    Set given_away;              // variables whose address goes somewhere else

    Same(const Module& module, const Set& same) : m(module), known(same) {
        depend();
        if (bad) return;
        for (const Block& b : m.blocks) {
            for (size_t at : b.ins) look_at_pointers(b, at);
        }
        for (bool again = true; again;) {
            again = false;
            for (const Choice& c : choices) {
                if (!alone.count(c.block->id) && !differ.count(m.w[c.block->last() + 1])) continue;
                for (uint32_t id : c.depend) again = alone.insert(id).second || again;
            }
            for (const auto& [id, at] : m.def) {
                if (!differ.count(id) && !known.count(id) && may_differ(id, at)) {
                    differ.insert(id);
                    again = true;
                }
            }
        }
    }

    bool together(uint32_t id) const { return !alone.count(id); }

    // Which blocks depend on which choice, by the blocks every way to the end goes through.
    void depend() {
        const size_t n = m.blocks.size(), end = n;
        std::vector<std::vector<size_t>> to(n + 1), from(n + 1);
        Set reached{m.blocks[0].id};
        for (std::vector<uint32_t> open{m.blocks[0].id}; !open.empty();) {
            const size_t b = m.index.at(open.back());
            open.pop_back();
            for (uint32_t s : m.blocks[b].succ) {
                to[b].push_back(m.index.at(s));
                if (reached.insert(s).second) open.push_back(s);
            }
            if (m.blocks[b].succ.empty()) to[b].push_back(end);
            for (size_t s : to[b]) from[s].push_back(b);
        }
        std::vector<size_t> number(n + 1, 0), next(n + 1, n + 1), order;  // the end has the highest number
        {
            std::vector<std::pair<size_t, size_t>> stack{{end, 0}};
            std::vector<uint8_t> seen(n + 1, 0);
            seen[end] = 1;
            while (!stack.empty()) {
                auto& [b, k] = stack.back();
                if (k < from[b].size()) {
                    const size_t s = from[b][k++];
                    if (!seen[s]) {
                        seen[s] = 1;
                        stack.push_back({s, 0});
                    }
                } else {
                    number[b] = order.size();
                    order.push_back(b);
                    stack.pop_back();
                }
            }
        }
        if (order.size() != reached.size() + 1) {
            bad = "a loop without an end";
            return;
        }
        next[end] = end;
        for (bool again = true; again;) {
            again = false;
            for (size_t i = order.size() - 1; i-- > 0;) {
                const size_t b = order[i];
                size_t meet = n + 1;
                for (size_t s : to[b]) {
                    if (next[s] == n + 1) continue;
                    if (meet == n + 1) meet = s;
                    for (size_t o = s; o != meet;) {
                        if (number[o] < number[meet]) o = next[o];
                        else meet = next[meet];
                    }
                }
                if (meet != n + 1 && next[b] != meet) {
                    next[b] = meet;
                    again = true;
                }
            }
        }
        for (const Block& b : m.blocks) {
            const size_t i = m.index.at(b.id);
            if (!m.conditional(b) || !reached.count(b.id)) continue;
            Choice c{&b, {}};
            for (size_t s : to[i]) {
                for (; s != next[i] && s != end; s = next[s]) c.depend.push_back(m.blocks[s].id);
            }
            choices.push_back(std::move(c));
        }
    }

    const Block* innermost(uint32_t id) const {
        const Block* best = nullptr;
        for (const auto& [head, in] : m.inside) {
            if (in.count(id) && (!best || in.size() < m.inside.at(best->id).size())) best = &m.at(head);
        }
        return best;
    }

    uint32_t root_of(uint32_t pointer) const {
        for (int depth = 0; depth < 32; ++depth) {
            const auto it = m.def.find(pointer);
            if (it == m.def.end()) return 0;
            const uint32_t op = op_of(m.w, it->second);
            if (op == kVariable) return pointer;
            if (op != kAccessChain && op != 66) return 0;
            pointer = m.w[it->second + 3];
        }
        return 0;
    }

    void look_at_pointers(const Block& b, size_t at) {
        const uint32_t op = op_of(m.w, at);
        if (op == kLoad || op == kVariable || op == kLabel || op == kAccessChain || op == 66) return;
        if (op == kStore) {
            if (const uint32_t root = root_of(m.w[at + 1])) written[root].push_back({b.id, m.w[at + 2], at + 1});
            if (const uint32_t root = root_of(m.w[at + 2])) given_away.insert(root);
            return;
        }
        Uses u;
        uses_of(m.w, at, u);
        for (size_t k = u.first; k < u.last; k += u.step) {
            if (const uint32_t root = root_of(m.w[k])) given_away.insert(root);
        }
    }

    bool may_differ(uint32_t id, size_t at) const {
        const Words& w = m.w;
        const uint32_t op = op_of(w, at);
        if (op == kVariable) {  // of the function: what is in it; of others: the address, which is the same
            if (w[at + 3] != kFunctionClass) return false;
            if (given_away.count(id)) return true;
            const auto it = written.find(id);
            if (it == written.end()) return false;
            return std::any_of(it->second.begin(), it->second.end(), [&](const Written& s) {
                return differ.count(s.value) || differ.count(w[s.pointer]) || alone.count(s.block);
            });
        }
        if (at < m.decl_end) return false;
        if (op == kLoad) {
            if (differ.count(w[at + 3])) return true;
            const uint32_t root = root_of(w[at + 3]);
            if (!root) {
                // A buffer, read by its address, which is the same: so is what they read. Threads that wrote there meanwhile
                // would be a race in the game's own kernel.
                const auto p = m.def.find(w[at + 3]);
                const auto type = p == m.def.end() ? m.def.end() : m.def.find(w[p->second + 1]);
                return type == m.def.end() || op_of(w, type->second) != kTypePointer || w[type->second + 2] != kPhysicalStorage;
            }
            const uint32_t place = w[m.def.at(root) + 3];
            if (place == 0 || place == kUniform || place == kPushConstant || place == kFunctionClass) return false;
            const auto b = m.builtin.find(root);
            return !(place == kInput && b != m.builtin.end() && (b->second == kBiNumWorkgroups || b->second == kBiWorkgroupId));
        }
        if (op == kPhi) {  // the same when all threads come here from the same block, and with the same
            for (size_t k = at + 3; k < at + size_of(w, at); k += 2) {
                if (differ.count(w[k]) || alone.count(w[k + 1])) return true;
            }
            return false;
        }
        const bool plain = op == kUndef || op == kExtInst || op == kAccessChain || op == 66 || (op >= 77 && op <= 84) ||
                           op == 67 || (op >= 109 && op <= 205 && op != 117);
        if (!plain) return true;
        Uses u;
        if (!uses_of(w, at, u)) return true;
        for (size_t k = u.first; k < u.last; k += u.step) {
            if (differ.count(w[k])) return true;
        }
        return false;
    }
};

// New declarations and variables of a module that is being changed.
struct Additions {
    uint32_t bound = 0;
    Words decls;                   // in front of the first function
    Words vars;                    // variables of the function
    std::vector<uint32_t> shared;  // new variables of the group: they belong to the entry point's interface
    std::unordered_map<uint32_t, uint32_t> pointers;  // type -> pointer to one in a function

    uint32_t id() { return bound++; }
    uint32_t number(uint32_t type, uint32_t v) {
        const uint32_t i = id();
        put(decls, kConstant, {type, i, v});
        return i;
    }
    uint32_t local(uint32_t type) {
        uint32_t& p = pointers[type];
        if (!p) {
            p = id();
            put(decls, kTypePointer, {p, kFunctionClass, type});
        }
        const uint32_t v = id();
        put(vars, kVariable, {p, v, kFunctionClass});
        return v;
    }
    uint32_t group(uint32_t type) {
        const uint32_t p = id(), v = id();
        put(decls, kTypePointer, {p, kWorkgroup, type});
        put(decls, kVariable, {p, v, kWorkgroup});
        shared.push_back(v);
        return v;
    }
    // The threads of a group, as the pipeline has them; 0: not known.
    uint32_t threads(const Module& m) {
        const auto s = m.def.find(m.size_id);
        if (m.size_id && s != m.def.end() && size_of(m.w, s->second) == 6) {
            const uint32_t xy = id(), all = id();
            put(decls, kSpecConstantOp, {m.t_uint, xy, kIMul, m.w[s->second + 3], m.w[s->second + 4]});
            put(decls, kSpecConstantOp, {m.t_uint, all, kIMul, xy, m.w[s->second + 5]});
            return all;
        }
        return m.local_size[0] ? number(m.t_uint, m.local_size[0] * m.local_size[1] * m.local_size[2]) : 0;
    }
    // The module with the function's words `body` in place of its own (from its first label on).
    Words module(const Module& m, const Words& body) const {
        const Words& w = m.w;
        Words out;
        out.reserve(w.size() + decls.size() + vars.size() + body.size() / 8 + 64);
        const size_t entry_end = m.entry_at + size_of(w, m.entry_at);
        out.insert(out.end(), w.begin(), w.begin() + static_cast<ptrdiff_t>(entry_end));
        if (w[1] >= 0x00010400u) {
            out[m.entry_at] += static_cast<uint32_t>(shared.size()) << 16;
            out.insert(out.end(), shared.begin(), shared.end());
        }
        out.insert(out.end(), w.begin() + static_cast<ptrdiff_t>(entry_end), w.begin() + static_cast<ptrdiff_t>(m.decl_end));
        out.insert(out.end(), decls.begin(), decls.end());
        out.insert(out.end(), w.begin() + static_cast<ptrdiff_t>(m.decl_end),
                   w.begin() + static_cast<ptrdiff_t>(m.blocks[0].ins[0]));
        out.insert(out.end(), body.begin(), body.end());
        out.insert(out.end(), w.begin() + static_cast<ptrdiff_t>(m.end), w.end());
        out[3] = bound;
        return out;
    }
};

inline void copy(Words& out, const Words& w, size_t at) {
    out.insert(out.end(), w.begin() + static_cast<ptrdiff_t>(at), w.begin() + static_cast<ptrdiff_t>(at + size_of(w, at)));
}

// Changes the loop with this head. An answer other than null: it was not possible, and `out` is not to be used.
// `all_gone`: the value that ends it now, the same for all.
inline const char* hold(const Module& m, const Same& same, const Block& head, Words& out, uint32_t& all_gone) {
    const Words& w = m.w;
    const Set& in = m.inside.at(head.id);
    for (const auto& [other, blocks] : m.inside) {
        if (other != head.id && blocks.count(head.id)) return "it stands in another loop";
    }
    // Every thread has to come to the loop: the threads wait for the count to be full.
    const Block* before = nullptr;
    for (const Block& b : m.blocks) {
        for (uint32_t s : b.succ) {
            if (s != head.id || in.count(b.id)) continue;
            if (before) return "it is entered from two blocks";
            before = &b;
        }
    }
    if (!before || op_of(w, before->last()) != kBranch || !same.together(before->id)) return "not all threads may come to it";
    const auto has_phi = [&](const Block& b) { return b.ins.size() > 1 && op_of(w, b.ins[1]) == kPhi; };
    const Block& after = m.at(head.merge);
    const Block& again = m.at(head.again);
    if (head.ins.size() != 3 || op_of(w, head.last()) != kBranch) return "its head does something";
    if (again.ins.size() != 2 || again.succ[0] != head.id) return "its continue block does something";
    if (has_phi(after)) return "a phi behind it";

    // The body from barrier to barrier: the blocks every round comes through, and what stands between them.
    enum class End { kBarrier, kSoft, kLast };
    struct Part {
        uint32_t start = 0;    // label of its first block
        uint32_t end = 0;      // label of the block behind it, where all threads are again
        End how = End::kLast;
        size_t barrier = 0;    // the instruction
    };
    std::vector<Part> parts;
    std::unordered_map<size_t, uint32_t> part_of;  // instruction -> part
    std::unordered_map<uint32_t, uint32_t> last_label;  // block that was cut -> label its end has now
    Additions add;
    add.bound = w[3];
    uint32_t part = 0;
    bool barrier = false;
    parts.push_back({head.succ[0], add.id()});
    if (parts[0].start == head.merge || parts[0].start == head.again) return "it has no body";
    Set seen;
    const auto belongs = [&](const Set& set) -> const char* {
        for (uint32_t id : set) {
            const Block& b = m.at(id);
            if (!seen.insert(id).second) continue;
            if (b.barrier) return "a barrier in a choice or in a loop within it";
            if (op_of(w, b.last()) == kReturn) return "a return out of it";
            for (size_t at : b.ins) part_of[at] = part;
        }
        return nullptr;
    };
    for (uint32_t id = head.succ[0]; id;) {
        if (!in.count(id) || !seen.insert(id).second) return "a body of another form";
        const Block& b = m.at(id);
        if (has_phi(b) && id == parts[part].start) return "a phi where a part begins";
        for (size_t at : b.ins) {
            if (op_of(w, at) == kControlBarrier) {
                parts[part].how = End::kBarrier;
                parts[part].barrier = at;
                parts.push_back({add.id(), add.id()});
                ++part;
                barrier = true;
                last_label[id] = parts[part].start;
            } else {
                part_of[at] = part;
            }
        }
        const uint32_t op = op_of(w, b.last());
        if (b.merge) {
            Set own;
            if (b.again) {
                own = m.inside.at(id);
                own.erase(id);
            } else {
                own = own_blocks(m, b, head);
            }
            if (const char* why = belongs(own)) return why;
            const Block& next = m.at(b.merge);
            if (op_of(w, next.last()) == kUnreachable) {  // both ways leave the round: the end
                seen.insert(next.id);
                for (size_t at : next.ins) part_of[at] = part;
                break;
            }
            id = b.merge;
        } else if (op == kBranch) {
            if (m.is_end(head, b.succ[0])) break;
            id = b.succ[0];
        } else if (op == kBranchConditional) {
            const bool a = m.is_end(head, b.succ[0]), c = m.is_end(head, b.succ[1]);
            if (a && c) break;
            if (!a && !c) return "a choice without a merge";
            id = a ? b.succ[1] : b.succ[0];
            parts[part].how = End::kSoft;
            parts.push_back({id, add.id()});
            ++part;
        } else {
            return "a round that ends in another way";
        }
    }
    if (!barrier) return "no barrier every round comes to";
    for (uint32_t id : in) {
        if (id == head.id || id == head.again || seen.count(id)) continue;
        return "a block that is not on its way";
    }
    // Ways out of an inner loop or an inner switch: SPIR-V has no branch over two of them.
    for (uint32_t id : in) {
        if (id == head.id || id == head.again) continue;
        const Block& b = m.at(id);
        for (uint32_t s : b.succ) {
            if (!m.is_end(head, s)) continue;
            if (op_of(w, b.last()) == kSwitch) return "a switch that ends a round";
            if (b.merge && op_of(w, b.last()) == kBranchConditional) return "a choice whose side is the end of the round";
            const Block* inner = same.innermost(id);
            if (inner != &head) return "a way out of a loop within it";
            for (uint32_t x : in) {
                const Block& c = m.at(x);
                if (op_of(w, c.last()) == kSwitch && own_blocks(m, c, head).count(id)) return "a way out of a switch within it";
            }
            if (op_of(w, b.last()) == kBranchConditional && part_of.at(b.last()) != part) {
                const Part& p = parts[part_of.at(b.last())];
                if (p.how != End::kSoft) return "a way out in the middle of a choice";
            }
        }
    }

    // Values made in one part and used in another: a thread that is done skips the first, so they go through variables. What
    // cannot be kept in one (addresses, textures) is made again.
    constexpr uint32_t kOutside = ~0u, kAfter = ~0u - 1;
    const auto def_part = [&](uint32_t id) {
        const auto d = m.def.find(id);
        if (d == m.def.end()) return kOutside;
        const auto p = part_of.find(d->second);
        return p == part_of.end() ? kOutside : p->second;
    };
    std::unordered_map<uint32_t, uint32_t> kept;                         // value -> variable
    std::map<uint32_t, std::unordered_map<uint32_t, uint32_t>> names;    // part -> value -> its name there
    std::map<uint32_t, Words> first;                                     // part -> what stands at its start
    const char* why = nullptr;
    std::function<uint32_t(uint32_t, uint32_t)> name = [&](uint32_t id, uint32_t there) -> uint32_t {
        const uint32_t from = def_part(id);
        if (from == kOutside || from == there) return id;
        auto& known = names[there];
        if (const auto it = known.find(id); it != known.end()) return it->second;
        const size_t at = m.def.at(id);
        const uint32_t op = op_of(w, at), type = w[at + 1];
        const auto t = m.def.find(type);
        const uint32_t kind = t == m.def.end() ? 0 : op_of(w, t->second);
        const bool keepable = kind && kind != kTypePointer && kind != kTypeImage && kind != kTypeSampler && kind != kTypeSampledImage;
        const uint32_t own = add.id();
        if (keepable) {
            uint32_t& v = kept[id];
            if (!v) v = add.local(type);
            put(first[there], kLoad, {type, own, v});
        } else if ((op >= 65 && op <= 67) || op == 70 || op == kConvertUToPtr || op == kCopyObject || op == kSampledImage || op == kImage ||
                   op == kLoad) {
            Words clone(w.begin() + static_cast<ptrdiff_t>(at), w.begin() + static_cast<ptrdiff_t>(at + size_of(w, at)));
            Uses u;
            uses_of(clone, 0, u);
            for (size_t k = u.first; k < u.last; k += u.step) clone[k] = name(clone[k], there);
            clone[2] = own;
            first[there].insert(first[there].end(), clone.begin(), clone.end());
        } else {
            why = "a value that cannot be kept from one part to the next";
        }
        names[there][id] = own;
        return own;
    };
    const auto end_part = [&](const Block& b) {  // the part a block ends in
        const auto it = part_of.find(b.last());
        return it == part_of.end() ? (in.count(b.id) ? kOutside : kAfter) : it->second;
    };
    for (const Block& b : m.blocks) {
        for (size_t at : b.ins) {
            const uint32_t op = op_of(w, at);
            Uses u;
            uses_of(w, at, u);
            const auto p = part_of.find(at);
            for (size_t k = u.first; k < u.last; k += u.step) {
                const uint32_t there = op == kPhi ? end_part(m.at(w[k + 1])) : p != part_of.end() ? p->second : kAfter;
                if (def_part(w[k]) != kOutside && there != kOutside) name(w[k], there);
            }
        }
    }
    if (why) return why;

    const uint32_t threads = add.threads(m);
    if (!threads) return "the size of its group is not known";
    const uint32_t c0 = add.number(m.t_uint, 0), c1 = add.number(m.t_uint, 1), scope = add.number(m.t_uint, 2),
                   semantics = add.number(m.t_uint, 0x108);  // group memory, acquire and release
    const uint32_t yes = add.id(), no = add.id();
    put(add.decls, kConstantTrue, {m.t_bool, yes});
    put(add.decls, kConstantFalse, {m.t_bool, no});
    const uint32_t on = add.local(m.t_bool);     // this thread is still in the loop
    const uint32_t go = add.local(m.t_bool);     // and still at work in this round
    const uint32_t gone = add.group(m.t_uint);   // how many have left
    const uint32_t round = add.id(), on_first = add.id();

    Words body;
    body.reserve(w.size());
    const auto enter = [&](uint32_t p, uint32_t condition) {
        const uint32_t which = add.id();
        put(body, kSelect, {m.t_uint, which, condition, c1, c0});
        put(body, kSelectionMerge, {parts[p].end, 0});
        put(body, kSwitch, {which, parts[p].end, 1, parts[p].start});
    };
    // The end of part p, where all threads are, and the way into the next one.
    const auto finish = [&](uint32_t p) {
        put(body, kLabel, {parts[p].end});
        if (parts[p].how == End::kLast) {
            const uint32_t now = add.id(), left = add.id(), n = add.id(), old = add.id(), all = add.id(), done = add.id();
            all_gone = done;
            put(body, kLoad, {m.t_bool, now, on});
            put(body, kLogicalNotEqual, {m.t_bool, left, now, on_first});
            put(body, kSelect, {m.t_uint, n, left, c1, c0});
            put(body, kAtomicIAdd, {m.t_uint, old, gone, scope, c0, n});
            put(body, kControlBarrier, {scope, scope, semantics});
            put(body, kLoad, {m.t_uint, all, gone});
            put(body, kIEqual, {m.t_bool, done, all, threads});
            put(body, kBranchConditional, {done, head.merge, head.again});
            return;
        }
        if (parts[p].how == End::kBarrier) {
            // As it was, and for group memory too: the first count has to come after every thread's "nobody has left yet".
            const size_t at = parts[p].barrier;
            const auto old = m.value.find(w[at + 3]);
            const uint32_t means = (old == m.value.end() ? 0 : old->second) | 0x100u;
            put(body, kControlBarrier, {w[at + 1], w[at + 2], (means & 0x1eu) ? add.number(m.t_uint, means) : semantics});
        }
        const uint32_t still = add.id();
        put(body, kLoad, {m.t_bool, still, go});
        enter(p + 1, still);
    };
    const auto start = [&](uint32_t p) {
        if (const auto it = first.find(p); it != first.end()) body.insert(body.end(), it->second.begin(), it->second.end());
    };
    bool last_written = false;
    for (const Block& b : m.blocks) {
        if ((b.id == head.merge || b.id == head.again) && !last_written) {
            finish(part);
            last_written = true;
        }
        std::vector<std::pair<uint32_t, uint32_t>> stores;  // of phis: behind the last one
        const auto store_all = [&] {
            for (const auto& [variable, id] : stores) put(body, kStore, {variable, id});
            stores.clear();
        };
        for (size_t at : b.ins) {
            const uint32_t op = op_of(w, at);
            const auto p = part_of.find(at);
            if (op != kPhi && op != kLabel) store_all();
            if (op == kControlBarrier && in.count(b.id)) {
                uint32_t p_end = 0;
                while (parts[p_end].barrier != at) ++p_end;
                put(body, kBranch, {parts[p_end].end});
                finish(p_end);
                put(body, kLabel, {parts[p_end + 1].start});
                start(p_end + 1);
                continue;
            }
            const bool ends = ends_block(op);
            if (ends && in.count(b.id) && p != part_of.end()) {
                const uint32_t here = p->second;
                const auto leave = [&](uint32_t to) {  // the round is over for this thread, the loop too if `to` is behind it
                    if (to == head.merge) put(body, kStore, {on, no});
                    if (here != part) put(body, kStore, {go, no});
                };
                if (op == kBranch && m.is_end(head, w[at + 1])) {
                    leave(w[at + 1]);
                    put(body, kBranch, {parts[here].end});
                    continue;
                }
                if (op == kBranchConditional && (m.is_end(head, w[at + 2]) || m.is_end(head, w[at + 3]))) {
                    const uint32_t condition = name(w[at + 1], here), opposite = add.id();
                    put(body, kLogicalNot, {m.t_bool, opposite, condition});
                    for (int side = 0; side < 2; ++side) {
                        const uint32_t to = w[at + 2 + static_cast<size_t>(side)], stays = side == 0 ? opposite : condition;
                        if (to == head.merge) put(body, kStore, {on, stays});
                        if (m.is_end(head, to) && here != part) put(body, kStore, {go, stays});
                    }
                    put(body, kBranch, {parts[here].end});
                    finish(here);
                    last_written = last_written || here == part;
                    continue;
                }
            }
            if (&b == before && ends) {
                put(body, kStore, {on, yes});
                put(body, kAtomicStore, {gone, scope, c0, c0});
            }
            if (b.id == head.id && ends) {
                put(body, kBranch, {round});
                put(body, kLabel, {round});
                put(body, kLoad, {m.t_bool, on_first, on});
                put(body, kStore, {go, on_first});
                enter(0, on_first);
                continue;
            }
            const size_t copied = body.size();
            copy(body, w, at);
            Uses u;
            uses_of(body, copied, u);
            for (size_t k = u.first; k < u.last; k += u.step) {
                if (op == kPhi) {
                    const Block& from = m.at(body[k + 1]);
                    const uint32_t there = end_part(from);
                    if (there != kOutside) body[k] = name(body[k], there);
                    if (const auto it = last_label.find(from.id); it != last_label.end()) body[k + 1] = it->second;
                } else {
                    body[k] = name(body[k], p != part_of.end() ? p->second : kAfter);
                }
            }
            if (op == kLabel) {
                if (b.id == m.blocks[0].id) continue;
                if (b.id == head.merge) start(kAfter);
                for (uint32_t q = 1; q < parts.size(); ++q) {
                    if (parts[q].start == b.id) start(q);
                }
            }
            if (has_result(op) && op != kVariable && p != part_of.end()) {
                if (const auto k = kept.find(w[at + 2]); k != kept.end()) stores.push_back({k->second, w[at + 2]});
            }
        }
    }
    // The new variables stand with the function's own, behind its first label.
    body.insert(body.begin() + 2, add.vars.begin(), add.vars.end());
    out = add.module(m, body);
    return nullptr;
}

// Every simd_ballot of the kernel through group memory. 0: there is none, or one that is not to be asked so.
inline uint32_t group_ballots(Words& w) {
    const Module m(w);
    if (m.bad || m.ballot_elsewhere) return 0;
    uint32_t index = 0, sites = 0;
    Set lanes, other;  // variables: SubgroupLocalInvocationId, the other numbers of subgroups
    for (const auto& [id, what] : m.builtin) {
        if (what == kBiLocalIndex) index = id;
        else if (what == kBiSubgroupLane) lanes.insert(id);
        else if ((what >= kBiSubgroupFirst && what < kBiSubgroupLane) || what >= kBiSubgroupMasks) other.insert(id);
    }
    uint32_t t_answer = 0;
    for (const Block& b : m.blocks) {
        for (size_t at : b.ins) {
            const uint32_t op = op_of(w, at);
            if (op == kBallot) {
                ++sites;
                t_answer = w[at + 1];
            } else if (op >= 333 && op <= 366) {
                return 0;
            }
            Uses u;
            uses_of(w, at, u);
            for (size_t k = u.first; k < u.last; k += u.step) {
                if (other.count(w[k]) || (lanes.count(w[k]) && op != kLoad)) return 0;
            }
        }
    }
    if (!sites || !index) return 0;
    Additions add;
    add.bound = w[3];
    const uint32_t c0 = add.number(m.t_uint, 0), c1 = add.number(m.t_uint, 1), scope = add.number(m.t_uint, 2), five = add.number(m.t_uint, 5),
                   c31 = add.number(m.t_uint, 31), c32 = add.number(m.t_uint, 32), semantics = add.number(m.t_uint, 0x108);
    const uint32_t t_bits = add.id(), t_pointer = add.id();
    put(add.decls, kTypeArray, {t_bits, m.t_uint, c32});  // one word for each 32 of up to 1024 threads
    put(add.decls, kTypePointer, {t_pointer, kWorkgroup, m.t_uint});
    const uint32_t threads = add.threads(m), every = add.number(m.t_uint, ~0u);
    if (!threads) return 0;
    const uint32_t place = add.id(), lane = add.id(), number = add.id(), bit = add.id(), others = add.id();
    std::vector<uint32_t> words;
    Words start;
    put(start, kLoad, {m.t_uint, place, index});
    put(start, kBitAnd, {m.t_uint, lane, place, c31});
    put(start, kShiftRight, {m.t_uint, number, place, five});
    put(start, kShiftLeft, {m.t_uint, bit, c1, lane});
    put(start, kNot, {m.t_uint, others, bit});
    // The last SIMD-group may have less than 32 threads: nobody sets or clears the bits of the others.
    const uint32_t before = add.id(), rest = add.id(), full = add.id(), power = add.id(), low = add.id(), there = add.id();
    put(start, kShiftLeft, {m.t_uint, before, number, five});
    put(start, kISub, {m.t_uint, rest, threads, before});
    put(start, kUGreaterThanEqual, {m.t_bool, full, rest, c32});
    const uint32_t few = add.id();
    put(start, kBitAnd, {m.t_uint, few, rest, c31});
    put(start, kShiftLeft, {m.t_uint, power, c1, few});
    put(start, kISub, {m.t_uint, low, power, c1});
    put(start, kSelect, {m.t_uint, there, full, every, low});
    for (uint32_t i = 0; i < sites; ++i) {
        const uint32_t bits = add.group(t_bits), word = add.id();
        put(start, kAccessChain, {t_pointer, word, bits, number});
        put(start, kAtomicAnd, {m.t_uint, add.id(), word, scope, c0, others});  // group memory comes with anything in it
        words.push_back(word);
    }
    Words body;
    body.reserve(w.size());
    uint32_t site = 0;
    bool started = false;
    for (const Block& b : m.blocks) {
        for (size_t at : b.ins) {
            const uint32_t op = op_of(w, at);
            if (!started && op != kLabel && op != kVariable) {
                body.insert(body.end(), start.begin(), start.end());
                started = true;
            }
            if (op == kLoad && lanes.count(w[at + 3])) {
                put(body, kCopyObject, {w[at + 1], w[at + 2], lane});
            } else if (op == kBallot) {
                // The bit is taken back only when all have read it. So a thread that comes here no more has none set.
                const uint32_t word = words[site++], mine = add.id(), all = add.id(), answer = add.id();
                put(body, kSelect, {m.t_uint, mine, w[at + 4], bit, c0});
                put(body, kAtomicOr, {m.t_uint, add.id(), word, scope, c0, mine});
                put(body, kControlBarrier, {scope, scope, semantics});
                put(body, kLoad, {m.t_uint, all, word});
                put(body, kBitAnd, {m.t_uint, answer, all, there});
                put(body, kCompositeConstruct, {t_answer, w[at + 2], answer, c0, c0, c0});
                put(body, kControlBarrier, {scope, scope, semantics});
                put(body, kAtomicAnd, {m.t_uint, add.id(), word, scope, c0, others});
            } else {
                copy(body, w, at);
            }
        }
    }
    Words out = add.module(m, body);
    w.swap(out);
    return sites;
}

// All loops with a barrier; then whether every barrier is met by all threads now.
inline Held hold_all(Words& w, uint32_t ballots) {
    Held r;
    r.ballots = ballots;
    Set known, done;
    for (bool first = true;; first = false) {
        const Module m(w);
        const auto refuse = [&r](const char* why) {
            r.why_not = why;
            return r;
        };
        if (m.bad) return refuse(m.bad);
        std::vector<const Block*> with;  // heads of loops that come to a barrier again and again
        for (const Block& b : m.blocks) {
            if (!b.again) continue;
            const Set& in = m.round.at(b.id);
            if (std::any_of(in.begin(), in.end(), [&](uint32_t id) { return m.at(id).barrier; })) with.push_back(&b);
        }
        if (with.empty() && !ballots) return r;
        if (first) r.loops = static_cast<uint32_t>(with.size());
        if (m.barrier_elsewhere) return refuse("a barrier in a function it calls");
        const Same same(m, known);
        if (same.bad) return refuse(same.bad);
        const Block* next = nullptr;
        for (const Block* h : with) {
            const Set& in = m.round.at(h->id);
            const bool right = std::all_of(in.begin(), in.end(), [&](uint32_t id) { return !m.at(id).barrier || same.together(id); });
            if (first) r.together += right;
            if (!right && !next) next = h;
        }
        if (!next) {
            for (const Block& b : m.blocks) {
                if (b.barrier && !same.together(b.id)) return refuse("a barrier outside of its loops that not every thread comes to");
            }
            return r;
        }
        if (!done.insert(next->id).second) return refuse("a loop that is uneven still");
        Words out;
        uint32_t all_gone = 0;
        if (const char* why = hold(m, same, *next, out, all_gone)) return refuse(why);
        known.insert(all_gone);
        ++r.held;
        w.swap(out);
    }
}

}  // namespace loops

// Changes `w` only when the answer says so. `lanes`: the threads that run together, 0 when that is no matter.
inline Held hold_loops(std::vector<uint32_t>& w, uint32_t lanes) {
    std::vector<uint32_t> own = w;
    const uint32_t ballots = lanes >= 2 && lanes < 32 ? loops::group_ballots(own) : 0;
    Held r = loops::hold_all(own, ballots);
    if (r.why_not && ballots) {  // the barriers alone are worth it: without them the GPU is lost
        own = w;
        r = loops::hold_all(own, 0);
    }
    if (r.why_not) r.held = r.ballots = 0;
    if (r.changed()) w.swap(own);
    return r;
}

}  // namespace machlator::gfx::metal::group_rules
