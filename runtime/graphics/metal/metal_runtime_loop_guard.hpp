// An end for every loop of a pixel shader, whatever its count says (SPIR-V in, SPIR-V out). Nothing here knows of Vulkan or of
// the runtime, so it is tested on the PC.
//
// Assassin's Creed Shadows lost the GPU with Qualcomm's driver 891.17 in five runs of five (2026-12-26): in the draw of the
// night sky's stars, and in the last run first in the draw of a character's eyes. The kernel says "no page fault: a shader
// that does not end". Both pixel shaders are lit surfaces with the same five loops (lights of a screen cell, and the shadow
// cascades, whose number is read from memory again each turn). With the right numbers all of them end after a few turns;
// which number is wrong there is not known.
//
// So the turns of all loops of a pixel are counted in one variable, and the test a loop ends by is also met when there were
// `most` of them. No edge of the shader changes, only that condition. A shader that needs fewer turns gives the same picture.
//
// With `record_at` the limit is a number in memory instead, so that it can be lowered while the game runs, and the shader tells
// of pixels that came to it. Eight words of its own lie `record_at` bytes behind the address in push constant word pair
// kNullPagePc (the same number in every run, so that the driver's cache keeps the pipelines):
//   0  pixels stopped at the limit
//   1  pixels whose neighbour was (a helper pixel's own stores have no effect, so only its neighbours can speak for it)
//   2  the limit; kLeaveAtOnce: the shader ends before it has read anything, all it gives is 0
//   3  the most turns a pixel took, told from kManyTurns on
// and of a shader that is `searched` (metal_runtime_loop_search.hpp):
//   4  the first so many of the numbers it finds its textures and samplers by are the game's, the others 0, the empty texture
//   5  one more that is 0
//   6  1: a pixel of it ran
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace machlator::gfx::metal::loop_guard {

// Far more than a scene needs (words of 32 lights each, the lights of one cell, a few cascades). Not more than that: with
// garbage in the lists every turn is a whole light, some 600 instructions with shadow lookups, and 4096 of them hold a wave
// for tens of milliseconds.
constexpr uint32_t kMostTurns = 1024;
constexpr uint32_t kNullPagePc = 3;  // PushConstantsData::null_bda, in 64-bit words

constexpr uint32_t kFewTurns = 64;  // still enough for most pixels
constexpr uint32_t kLeaveAtOnce = 0x80000000u;
constexpr uint32_t kManyTurns = 128;
constexpr uint32_t kWords = 8;  // a shader
constexpr uint32_t kAllReads = ~0u;

// What the GPU gets after it has stopped in a shader with this limit: 1024 turns, 64, none, nothing at all. Where it goes on says
// what it stopped in: loops that run too long, what is inside them, or what is around them.
constexpr uint32_t step_of(uint32_t limit) {
    return limit == kLeaveAtOnce ? 3 : limit == 0 ? 2 : limit <= kFewTurns ? 1 : 0;
}
constexpr uint32_t limit_of_step(uint32_t step) {
    return step == 0 ? kMostTurns : step == 1 ? kFewTurns : step == 2 ? 0 : kLeaveAtOnce;
}

struct Guarded {
    uint32_t loops = 0;    // in the shader
    uint32_t guarded = 0;  // that end at the limit now
    uint32_t reads = 0;    // numbers of textures and samplers that can be taken from it
    bool records = false;
};

namespace detail {

constexpr uint32_t head(uint32_t op, uint32_t count) { return (count << 16) | op; }

struct Block {
    uint32_t label = 0;
    size_t first = 0, merge = 0, last = 0;  // word positions: OpLabel, the merge instruction (or `last`), the terminator
    uint32_t loop_merge = 0, loop_continue = 0;
    std::vector<uint32_t> next;  // labels
};

}  // namespace detail

inline Guarded end_loops(std::vector<uint32_t>& w, uint32_t most = kMostTurns, uint32_t record_at = 0, bool searched = false) {
    using detail::Block;
    using detail::head;
    Guarded out;
    if (w.size() < 5 || w[0] != 0x07230203u) return out;

    // --- the module's types and constants, and the entry function's blocks ---
    uint32_t entry = 0, entries = 0, t_u32 = 0, t_u64 = 0, t_f32 = 0, t_bool = 0, p_local = 0, p_far = 0, p_pc = 0, pc = 0;
    size_t functions_at = 0, body_at = 0;                   // body_at: behind the function's variables
    std::unordered_map<uint32_t, uint32_t> output_types;    // pointer type -> what it points to
    std::vector<std::pair<uint32_t, uint32_t>> outputs;     // variable, its type
    bool far_addresses = false;
    size_t names_at = 0;                                        // the first OpDecorate
    std::unordered_set<uint32_t> tables, not_uniform, of_u32, fixed;  // arrays of descriptors; ids so marked, of that type, constant
    std::vector<size_t> lookups;                                // OpAccessChain into one of `tables` by a number that is computed
    std::unordered_map<uint32_t, uint32_t> constants;  // of t_u32, by value
    std::vector<Block> blocks;
    std::vector<size_t> returns;
    bool in_entry = false;
    for (size_t i = 5; i < w.size();) {
        const uint32_t op = w[i] & 0xFFFFu, n = w[i] >> 16;
        if (n == 0 || i + n > w.size()) return out;
        if (in_entry && blocks.size() == 1 && body_at == 0 && op != 59 && op != 8 && op != 317) body_at = i;
        if (searched && n >= 3 && t_u32 != 0 && w[i + 1] == t_u32) of_u32.insert(w[i + 2]);
        switch (op) {
            case 15:  // OpEntryPoint
                ++entries;
                if (n >= 3 && w[i + 1] == 4 /* Fragment */) entry = w[i + 2];
                break;
            case 17: far_addresses |= n >= 2 && w[i + 1] == 5347; break;  // OpCapability PhysicalStorageBufferAddresses
            case 20: t_bool = w[i + 1]; break;                            // OpTypeBool
            case 21:                                                      // OpTypeInt
                if (n >= 4 && w[i + 2] == 32 && w[i + 3] == 0) t_u32 = w[i + 1];
                if (n >= 4 && w[i + 2] == 64 && w[i + 3] == 0) t_u64 = w[i + 1];
                break;
            case 22:  // OpTypeFloat
                if (n >= 3 && w[i + 2] == 32) t_f32 = w[i + 1];
                break;
            case 32:  // OpTypePointer
                if (n >= 4 && w[i + 2] == 7 /* Function */ && w[i + 3] == t_u32) p_local = w[i + 1];
                if (n >= 4 && w[i + 2] == 5349 /* PhysicalStorageBuffer */ && w[i + 3] == t_u32) p_far = w[i + 1];
                if (n >= 4 && w[i + 2] == 9 /* PushConstant */ && w[i + 3] == t_u64) p_pc = w[i + 1];
                if (n >= 4 && w[i + 2] == 3 /* Output */) output_types.emplace(w[i + 1], w[i + 3]);
                break;
            case 43:  // OpConstant
                if (n >= 4 && w[i + 1] == t_u32) constants.emplace(w[i + 3], w[i + 2]);
                fixed.insert(w[i + 2]);
                break;
            case 54:  // OpFunction
                if (functions_at == 0) functions_at = i;
                in_entry = n >= 3 && w[i + 2] == entry;
                break;
            case 56: in_entry = false; break;  // OpFunctionEnd
            case 59:                           // OpVariable
                if (n >= 4 && w[i + 3] == 9 /* PushConstant */) pc = w[i + 2];
                if (n >= 4 && w[i + 3] == 3 /* Output */) outputs.push_back({w[i + 2], w[i + 1]});
                if (n >= 4 && w[i + 3] == 0 /* UniformConstant */) tables.insert(w[i + 2]);
                break;
            case 65:  // OpAccessChain
                if (searched && in_entry && n == 5 && tables.count(w[i + 3]) && of_u32.count(w[i + 4]) && !fixed.count(w[i + 4])) {
                    lookups.push_back(i);
                }
                break;
            case 71:  // OpDecorate
                if (names_at == 0) names_at = i;
                if (n >= 3 && w[i + 2] == 5300 /* NonUniform */) not_uniform.insert(w[i + 1]);
                break;
            case 246:  // OpLoopMerge
                if (in_entry && !blocks.empty()) {
                    blocks.back().merge = i;
                    blocks.back().loop_merge = w[i + 1];
                    blocks.back().loop_continue = w[i + 2];
                }
                break;
            case 247:  // OpSelectionMerge
                if (in_entry && !blocks.empty()) blocks.back().merge = i;
                break;
            case 248:  // OpLabel
                if (in_entry) {
                    blocks.push_back({});
                    blocks.back().label = w[i + 1];
                    blocks.back().first = i;
                }
                break;
            default: break;
        }
        if (in_entry && !blocks.empty() && ((op >= 249 && op <= 255) || op == 4416 /* OpTerminateInvocation */)) {
            Block& b = blocks.back();
            b.last = i;
            if (b.merge == 0) b.merge = i;
            if (op == 249) b.next = {w[i + 1]};
            if (op == 250) b.next = {w[i + 2], w[i + 3]};
            if (op == 251) {
                b.next = {w[i + 2]};
                for (uint32_t k = 4; k < n; k += 2) b.next.push_back(w[i + k]);  // 32-bit selectors
            }
            if (op == 253) returns.push_back(i);
        }
        i += n;
    }
    if (entry == 0 || entries != 1 || blocks.empty() || t_u32 == 0 || t_bool == 0 || most == 0) return out;

    std::unordered_map<uint32_t, uint32_t> at;  // label -> block
    for (uint32_t b = 0; b < blocks.size(); ++b) at.emplace(blocks[b].label, b);
    std::vector<std::vector<uint32_t>> next(blocks.size()), before(blocks.size());
    for (uint32_t b = 0; b < blocks.size(); ++b) {
        for (const uint32_t label : blocks[b].next) {
            const auto it = at.find(label);
            if (it == at.end()) return out;
            next[b].push_back(it->second);
            before[it->second].push_back(b);
        }
    }
    // The blocks that `edges` lead to from `from`, not through `shut` (two blocks; the same one twice for one).
    const auto reached = [&](const std::vector<std::vector<uint32_t>>& edges, uint32_t from, uint32_t shut, uint32_t shut2) {
        std::vector<bool> seen(blocks.size(), false);
        if (from == shut || from == shut2) return seen;
        std::vector<uint32_t> work{from};
        seen[from] = true;
        while (!work.empty()) {
            const uint32_t b = work.back();
            work.pop_back();
            for (const uint32_t t : edges[b]) {
                if (t == shut || t == shut2 || seen[t]) continue;
                seen[t] = true;
                work.push_back(t);
            }
        }
        return seen;
    };

    // --- the test each loop ends by: a branch every turn comes to, with one side that does not come round again ---
    struct Exit {
        uint32_t block = 0;
        bool on_true = false;
    };
    std::vector<Exit> exits;
    for (uint32_t h = 0; h < blocks.size(); ++h) {
        if (blocks[h].loop_merge == 0) continue;
        const auto turn_at = at.find(blocks[h].loop_continue), end_at = at.find(blocks[h].loop_merge);
        if (turn_at == at.end() || end_at == at.end()) continue;
        const uint32_t turn = turn_at->second, end = end_at->second;
        const std::vector<bool> inside = reached(next, h, end, end), round = reached(before, h, end, end);
        if (!inside[turn]) continue;  // goes through once: the translator's way to leave a tangle of branches
        ++out.loops;
        Exit found{};
        bool any = false, straight = false;
        for (uint32_t b = 0; b < blocks.size() && !straight; ++b) {
            if (!inside[b] || (w[blocks[b].last] & 0xFFFFu) != 250 || next[b][0] == next[b][1]) continue;
            const bool on_true = !round[next[b][0]], on_false = !round[next[b][1]];
            if (on_true == on_false) continue;
            if (b != h && b != turn && reached(next, h, end, b)[turn]) continue;  // a turn can pass it by
            straight = next[b][on_true ? 0 : 1] == end;
            if (!any || straight) found = {b, on_true};
            any = true;
        }
        if (!any) continue;
        ++out.guarded;
        if (std::none_of(exits.begin(), exits.end(), [&](const Exit& e) { return e.block == found.block; })) exits.push_back(found);
    }
    if (exits.empty() && !searched) return out;

    // --- the new words ---
    uint32_t next_id = w[3];
    std::vector<uint32_t> globals;
    const auto add = [&](std::vector<uint32_t>& to, uint32_t op, std::initializer_list<uint32_t> args) {
        to.push_back(head(op, static_cast<uint32_t>(args.size()) + 1));
        to.insert(to.end(), args);
    };
    const auto u32 = [&](uint32_t v) {
        auto [it, fresh] = constants.emplace(v, next_id);
        if (fresh) add(globals, 43, {t_u32, next_id++, v});
        return it->second;
    };
    if (p_local == 0) add(globals, 32, {p_local = next_id++, 7, t_u32});
    const uint32_t zero = u32(0), one = u32(1), turns = next_id++;
    std::vector<std::pair<size_t, std::vector<uint32_t>>> puts;  // word position -> what goes in before it
    puts.push_back({blocks[0].first + 2, {}});
    add(puts.back().second, 59, {p_local, turns, 7, zero});
    const auto make = [&](std::vector<uint32_t>& c, uint32_t op, uint32_t type, std::initializer_list<uint32_t> args) {
        const uint32_t id = next_id++;
        c.push_back(head(op, static_cast<uint32_t>(args.size()) + 3));
        c.push_back(type);
        c.push_back(id);
        c.insert(c.end(), args);
        return id;
    };
    out.records = record_at != 0 && returns.size() == 1 && far_addresses && t_u64 != 0 && t_f32 != 0 && pc != 0 && body_at != 0;
    if (exits.empty() && !out.records) return out;
    uint32_t limit = 0, page = 0;
    const auto word_at = [&](uint32_t k) {
        const uint32_t id = next_id++;
        add(globals, 43, {t_u64, id, record_at + k * 4, 0});
        return id;
    };
    if (out.records) {
        if (p_far == 0) add(globals, 32, {p_far = next_id++, 5349, t_u32});
        if (p_pc == 0) add(globals, 32, {p_pc = next_id++, 9, t_u64});
        const uint32_t page_at = u32(kNullPagePc), limit_at = word_at(2), away = u32(kLeaveAtOnce);
        std::vector<uint32_t> c;
        page = make(c, 61, t_u64, {make(c, 65, p_pc, {pc, page_at})});
        const uint32_t from = make(c, 120 /* OpConvertUToPtr */, p_far, {make(c, 128, t_u64, {page, limit_at})});
        limit = make(c, 61, t_u32, {from, 2 /* Aligned */, 4});
        const uint32_t leave = make(c, 174, t_bool, {limit, away});
        const uint32_t gone = next_id++, stay = next_id++;
        add(c, 247, {stay, 0});
        add(c, 250, {leave, gone, stay});
        add(c, 248, {gone});
        std::unordered_map<uint32_t, uint32_t> nothing;  // type -> its zero
        for (const auto& [variable, pointer] : outputs) {
            const auto to = output_types.find(pointer);
            if (to == output_types.end()) continue;
            const auto [it, fresh] = nothing.emplace(to->second, next_id);
            if (fresh) add(globals, 46 /* OpConstantNull */, {to->second, next_id++});
            add(c, 62, {variable, it->second});
        }
        add(c, 253, {});
        add(c, 248, {stay});
        uint32_t reads = 0, skip = 0;
        if (searched) {
            const uint32_t reads_at = word_at(4), skip_at = word_at(5), ran_at = word_at(6);
            const auto far_word = [&](uint32_t at) { return make(c, 120, p_far, {make(c, 128, t_u64, {page, at})}); };
            reads = make(c, 61, t_u32, {far_word(reads_at), 2, 4});
            skip = make(c, 61, t_u32, {far_word(skip_at), 2, 4});
            add(c, 62, {far_word(ran_at), one, 2, 4});
        }
        puts.push_back({body_at, std::move(c)});
        std::vector<uint32_t> marks;
        for (const size_t i : lookups) {
            const uint32_t nth = u32(out.reads++);
            puts.push_back({i, {}});
            std::vector<uint32_t>& own = puts.back().second;
            const uint32_t taken = make(own, 167, t_bool, {make(own, 176, t_bool, {nth, reads}), make(own, 171, t_bool, {nth, skip})});
            const uint32_t number = make(own, 169, t_u32, {taken, w[i + 4], zero});
            if (not_uniform.count(w[i + 4]) || not_uniform.count(w[i + 2])) add(marks, 71, {number, 5300});
            w[i + 4] = number;
        }
        if (!marks.empty()) puts.push_back({names_at, std::move(marks)});
        // What came from the first block comes from `stay` now.
        for (size_t i = blocks[0].first; i < blocks.back().last;) {
            const uint32_t n = w[i] >> 16;
            if ((w[i] & 0xFFFFu) == 245 /* OpPhi */) {
                for (uint32_t k = 4; k < n; k += 2) {
                    if (w[i + k] == blocks[0].label) w[i + k] = stay;
                }
            }
            i += n;
        }
    } else {
        limit = u32(most);
    }
    for (const Exit& e : exits) {
        const Block& x = blocks[e.block];
        puts.push_back({x.merge, {}});
        std::vector<uint32_t>& c = puts.back().second;
        const uint32_t had = next_id++, now = next_id++, test = next_id++, both = next_id++;
        add(c, 61, {t_u32, had, turns});
        add(c, 128, {t_u32, now, had, one});
        add(c, 62, {turns, now});
        add(c, e.on_true ? 174 /* OpUGreaterThanEqual */ : 176 /* OpULessThan */, {t_bool, test, now, limit});
        add(c, e.on_true ? 166 /* OpLogicalOr */ : 167 /* OpLogicalAnd */, {t_bool, both, w[x.last + 1], test});
        w[x.last + 1] = both;
    }
    if (out.records) {
        const uint32_t f_one = next_id++, f_zero = next_id++, own_at = word_at(0), near_at = word_at(1), most_at = word_at(3);
        const uint32_t many = u32(kManyTurns);
        add(globals, 43, {t_f32, f_one, 0x3f800000u});
        add(globals, 43, {t_f32, f_zero, 0});
        puts.push_back({returns[0], {}});
        std::vector<uint32_t>& c = puts.back().second;
        const uint32_t took = make(c, 61, t_u32, {turns});
        const uint32_t any = make(c, 171 /* OpINotEqual */, t_bool, {took, zero});
        const uint32_t own = make(c, 167, t_bool, {any, make(c, 174, t_bool, {took, limit})});
        const uint32_t f = make(c, 169 /* OpSelect */, t_f32, {own, f_one, f_zero});
        const uint32_t dx = make(c, 207, t_f32, {f}), dy = make(c, 208, t_f32, {f});  // OpDPdx, OpDPdy
        const uint32_t far_x = make(c, 182 /* OpFOrdNotEqual */, t_bool, {dx, f_zero}), far_y = make(c, 182, t_bool, {dy, f_zero});
        const uint32_t tell = make(c, 166, t_bool, {make(c, 166, t_bool, {own, make(c, 174, t_bool, {took, many})}),
                                                    make(c, 166, t_bool, {far_x, far_y})});
        const uint32_t yes = next_id++, done = next_id++;
        add(c, 247, {done, 0});
        add(c, 250, {tell, yes, done});
        add(c, 248, {yes});
        const uint32_t own_p = make(c, 120, p_far, {make(c, 128, t_u64, {page, own_at})});
        const uint32_t near_p = make(c, 120, p_far, {make(c, 128, t_u64, {page, near_at})});
        const uint32_t most_p = make(c, 120, p_far, {make(c, 128, t_u64, {page, most_at})});
        const uint32_t other = make(c, 166, t_bool, {far_x, far_y});
        make(c, 234 /* OpAtomicIAdd */, t_u32, {own_p, one, zero, make(c, 169, t_u32, {own, one, zero})});
        make(c, 234, t_u32, {near_p, one, zero, make(c, 169, t_u32, {own, zero, make(c, 169, t_u32, {other, one, zero})})});
        make(c, 239 /* OpAtomicUMax */, t_u32, {most_p, one, zero, took});
        add(c, 249, {done});
        add(c, 248, {done});
    }
    puts.push_back({functions_at, std::move(globals)});
    std::stable_sort(puts.begin(), puts.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<uint32_t> made;
    made.reserve(w.size() + 64 + exits.size() * 32);
    size_t from = 0;
    for (const auto& [where, words] : puts) {
        made.insert(made.end(), w.begin() + static_cast<ptrdiff_t>(from), w.begin() + static_cast<ptrdiff_t>(where));
        made.insert(made.end(), words.begin(), words.end());
        from = where;
    }
    made.insert(made.end(), w.begin() + static_cast<ptrdiff_t>(from), w.end());
    made[3] = next_id;
    w = std::move(made);
    return out;
}

}  // namespace machlator::gfx::metal::loop_guard
