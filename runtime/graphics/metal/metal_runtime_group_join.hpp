// Thread groups with more threads than the device takes, whose threads wait for each other or share group memory (SPIR-V in,
// SPIR-V out). Those that do neither are dispatched in parts: split_group(), metal_runtime_group_rules.hpp.
//
// Metal allows 1024 threads in a group, Arm's Mali takes 512. RE Engine's WhitePointCS, which measures how bright the picture
// is and writes the exposure, has 1024 that wait for each other at every step of a sum over the whole group.
//
// join_threads() gives each thread of the device the work of `parts` threads of the game. Between two barriers it does what
// the first of them does, then what the second does, and so on; at a barrier it waits for all of them at once. In what order
// threads run between two barriers is nobody's promise, so one after another is as good as any:
//
//     a; barrier; if (x) { b } c; barrier     becomes     a a'; barrier; if (x) { b } c  if (x') { b' } c'; barrier
//
// A choice or a loop without a barrier in it is a region: it stands there once for each of the threads joined. One with a
// barrier stands there once, and all threads go the way of the first; so its condition has to be the same for all of them,
// which is what Metal asks for, and is proved here (loops::Same). A kernel that leaves it open is not joined.
//
// Nothing here knows of Vulkan or the runtime. Tested by tests/test_metal_logic/group_loops_test.cpp.
#pragma once

#include "metal_runtime_group_loops.hpp"

namespace machlator::gfx::metal::group_rules {

struct Joined {
    const char* why_not = nullptr;  // set: the kernel is as it was
    uint32_t barriers = 0;          // in its code
    uint32_t regions = 0;           // choices and loops that stand there once for each thread
};

namespace join {

using namespace loops;

constexpr uint32_t kBiLocalId = 27, kBiGlobalId = 28, kDecorateId = 332, kPrivate = 6;

// A choice or a loop without a barrier: one way in, one way out.
struct Region {
    bool loop = false;  // it begins with the label of its head; the one of a choice behind the last barrier of the head
    uint32_t exit = 0;
    Set blocks;         // a loop's head is one of them, a choice's is not
};

// Which blocks all threads go through together, and what lies between those.
struct Plan {
    const Module& m;
    const Same& same;
    std::unordered_map<uint32_t, std::vector<uint32_t>> from;
    std::unordered_map<uint32_t, Region> regions;    // by the head
    std::unordered_map<uint32_t, uint32_t> exit_of;  // the block behind a region -> its head
    Set owned;                                       // blocks that are written with their region
    const char* bad = nullptr;

    Plan(const Module& module, const Same& s) : m(module), same(s) {
        for (const Block& b : m.blocks) {
            for (uint32_t to : b.succ) {
                std::vector<uint32_t>& f = from[to];
                if (std::find(f.begin(), f.end(), b.id) == f.end()) f.push_back(b.id);
            }
        }
        Set seen{m.blocks[0].id};
        std::vector<uint32_t> open{m.blocks[0].id};
        const auto next = [&](uint32_t to) {
            if (seen.insert(to).second) open.push_back(to);
        };
        while (!open.empty() && !bad) {
            const Block& b = m.at(open.back());
            open.pop_back();
            Region r;
            if (b.merge && region_of(b, r)) {
                next(r.exit);
                exit_of[r.exit] = b.id;
                owned.insert(r.blocks.begin(), r.blocks.end());
                regions.emplace(b.id, std::move(r));
                continue;
            }
            if (m.conditional(b) && (same.differ.count(m.w[b.last() + 1]) || !same.together(b.id))) {
                bad = "its threads may come to different barriers";
            }
            for (uint32_t to : b.succ) next(to);
        }
        // The values a loop starts with come from the blocks before it. Where each thread has a loop of its own there is one
        // such block, and it has to be known.
        for (const auto& [id, r] : regions) {
            if (!r.loop || op_of(m.w, m.at(id).ins[1]) != kPhi) continue;
            size_t before = 0;
            for (uint32_t f : from[id]) before += !r.blocks.count(f);
            if (before != 1 || exit_of.count(id)) bad = "a loop with more than one way in";
        }
    }

    bool region_of(const Block& head, Region& r) const {
        r.loop = head.again != 0;
        r.exit = head.merge;
        if (!r.loop && !m.conditional(head)) return false;
        std::vector<uint32_t> open;
        bool ends = false;
        const auto go = [&](uint32_t to) {
            if (to == r.exit) ends = true;
            else if (r.blocks.insert(to).second) open.push_back(to);
        };
        if (r.loop) go(head.id);
        else for (uint32_t to : head.succ) go(to);
        while (!open.empty()) {
            const Block& b = m.at(open.back());
            open.pop_back();
            if (b.barrier || op_of(m.w, b.last()) == kReturn || (!r.loop && b.id == head.id)) return false;
            for (uint32_t to : b.succ) go(to);
            // The end of a choice both sides of which leave is reached by nobody, and belongs to it all the same.
            if (b.merge && b.id != head.id) go(b.merge);
            if (b.again) go(b.again);
        }
        if (!ends) return false;
        // Nothing else leads into it, nor to the block behind it.
        const auto inside = [&](uint32_t f) { return f == head.id || r.blocks.count(f); };
        for (uint32_t id : r.blocks) {
            const auto f = from.find(id);
            if (id != head.id && f != from.end() && !std::all_of(f->second.begin(), f->second.end(), inside)) return false;
        }
        const std::vector<uint32_t>& f = from.at(r.exit);
        return std::all_of(f.begin(), f.end(), inside);
    }
};

struct Writer {
    const Module& m;
    const Plan& plan;
    const Words& w;
    Words out;
    uint32_t bound = 0, parts = 0;
    std::vector<std::unordered_map<uint32_t, uint32_t>> names;  // of the second thread and those after it
    uint32_t local_id = 0, group_id = 0, t_uvec3 = 0, c_x = 0, c_y = 0;
    std::vector<uint32_t> c_first;                              // the place in the group's row of a thread's first

    Writer(const Module& module, const Plan& p, uint32_t n) : m(module), plan(p), w(module.w), bound(module.w[3]), parts(n), names(n) {
        for (const Block& b : m.blocks) {
            for (size_t i : b.ins) {
                if (!has_result(op_of(w, i))) continue;
                for (uint32_t k = 1; k < parts; ++k) names[k][w[i + 2]] = bound++;
            }
            if (!plan.owned.count(b.id)) continue;
            for (uint32_t k = 1; k < parts; ++k) names[k][b.id] = bound++;
        }
    }

    uint32_t name(uint32_t k, uint32_t id) const {
        const auto it = names[k].find(id);
        return it == names[k].end() ? id : it->second;
    }

    uint32_t builtin_of(size_t i) const {
        if (op_of(w, i) != kLoad) return 0;
        const auto it = m.builtin.find(w[i + 3]);
        return it == m.builtin.end() ? 0 : it->second;
    }

    void copy(size_t i, uint32_t k) {
        const uint32_t builtin = builtin_of(i);
        if (builtin == kBiLocalId || builtin == kBiGlobalId || builtin == kBiLocalIndex) return number(i, k, builtin);
        const size_t at = out.size(), n = size_of(w, i);
        out.insert(out.end(), w.begin() + static_cast<ptrdiff_t>(i), w.begin() + static_cast<ptrdiff_t>(i + n));
        if (!k) return;
        Uses u;
        uses_of(w, i, u);
        for (size_t j = u.first; j < u.last; j += u.step) out[at + (j - i)] = name(k, w[j]);
        if (has_result(op_of(w, i))) out[at + 2] = name(k, w[i + 2]);
    }

    // The number a thread has in the group, in the dispatch or in the row of all of the group, as the game's threads count.
    void number(size_t i, uint32_t k, uint32_t builtin) {
        const uint32_t type = w[i + 1], result = name(k, w[i + 2]);
        const uint32_t local = bound++, own_x = bound++, x = bound++;
        put(out, kLoad, {t_uvec3, local, local_id});
        put(out, kCompositeExtract, {m.t_uint, own_x, local, 0});
        put(out, 128, {m.t_uint, x, own_x, c_first[k]});
        if (builtin == kBiLocalId) {
            put(out, kCompositeInsert, {type, result, x, local, 0});
        } else if (builtin == kBiGlobalId) {
            const uint32_t global = bound++, group = bound++, group_x = bound++, before = bound++, gx = bound++;
            put(out, kLoad, {type, global, w[i + 3]});
            put(out, kLoad, {t_uvec3, group, group_id});
            put(out, kCompositeExtract, {m.t_uint, group_x, group, 0});
            put(out, kIMul, {m.t_uint, before, group_x, c_x});
            put(out, 128, {m.t_uint, gx, before, x});
            put(out, kCompositeInsert, {type, result, gx, global, 0});
        } else {
            const uint32_t y = bound++, z = bound++, planes = bound++, rows = bound++, before = bound++;
            put(out, kCompositeExtract, {m.t_uint, y, local, 1});
            put(out, kCompositeExtract, {m.t_uint, z, local, 2});
            put(out, kIMul, {m.t_uint, planes, z, c_y});
            put(out, 128, {m.t_uint, rows, planes, y});
            put(out, kIMul, {m.t_uint, before, rows, c_x});
            put(out, 128, {type, result, before, x});
        }
    }

    template <class Label>
    void phis(const Block& b, uint32_t k, const Label& label) {
        for (size_t j = 1; j < b.ins.size() && op_of(w, b.ins[j]) == kPhi; ++j) {
            const size_t at = out.size(), n = size_of(w, b.ins[j]);
            copy(b.ins[j], k);
            for (size_t x = 4; x < n; x += 2) out[at + x] = label(w[b.ins[j] + x]);
        }
    }

    // How a block ends, with the names of the blocks it goes to changed.
    template <class Label>
    void end(const Block& b, uint32_t k, const Label& label) {
        for (size_t i : b.ins) {
            const uint32_t op = op_of(w, i);
            if (op != kSelectionMerge && op != kLoopMerge && i != b.last()) continue;
            const size_t at = out.size(), n = size_of(w, i);
            out.insert(out.end(), w.begin() + static_cast<ptrdiff_t>(i), w.begin() + static_cast<ptrdiff_t>(i + n));
            const auto rename = [&](size_t x) { out[at + x] = label(w[i + x]); };
            if (op == kSelectionMerge || op == kLoopMerge || op == kBranch) rename(1);
            if (op == kLoopMerge || op == kBranchConditional || op == kSwitch) rename(2);
            if (op == kBranchConditional) rename(3);
            for (size_t x = 4; op == kSwitch && x < n; x += 2) rename(x);
            if (op == kBranchConditional || op == kSwitch) out[at + 1] = name(k, w[i + 1]);
        }
    }

    static bool plain(uint32_t op) {
        return op != kLabel && op != kPhi && op != kVariable && op != kSelectionMerge && op != kLoopMerge && !ends_block(op);
    }

    // A region, once for each thread. For a choice `first` is where its head goes on behind the last barrier. Returns the block
    // the last copy is entered from, or begins in.
    uint32_t region(const Block& head, size_t first) {
        const Region& r = plan.regions.at(head.id);
        const Block& behind = m.at(r.exit);
        uint32_t enter = head.id;  // the block a thread's copy is entered from (a loop), or begins in (a choice)
        for (uint32_t k = 0; k < parts; ++k) {
            const uint32_t exit = k + 1 == parts ? r.exit : bound++;
            const auto label = [&](uint32_t id) {
                if (id == r.exit) return exit;
                if (r.blocks.count(id)) return name(k, id);
                return r.loop && !k ? id : enter;
            };
            const auto body = [&](const Block& b) {
                for (size_t i : b.ins) {
                    if (plain(op_of(w, i))) copy(i, k);
                }
                end(b, k, label);
            };
            if (!r.loop) {
                for (size_t j = first; j < head.ins.size(); ++j) {
                    if (plain(op_of(w, head.ins[j]))) copy(head.ins[j], k);
                }
                end(head, k, label);
            }
            for (const Block& b : m.blocks) {
                if (!r.blocks.count(b.id)) continue;
                put(out, kLabel, {name(k, b.id)});
                phis(b, k, label);
                body(b);
            }
            if (k + 1 == parts) break;  // the block behind it is written in its turn, with the last thread's values
            put(out, kLabel, {exit});
            phis(behind, k, label);
            if (r.loop) put(out, kBranch, {name(k + 1, head.id)});
            enter = exit;
        }
        return enter;
    }

    // A block all threads come to together.
    void together(const Block& b) {
        put(out, kLabel, {b.id});
        if (const auto e = plan.exit_of.find(b.id); e != plan.exit_of.end()) {
            const Region& r = plan.regions.at(e->second);
            const uint32_t last = parts - 1;
            phis(b, last, [&](uint32_t id) { return r.blocks.count(id) ? name(last, id) : entered.at(e->second); });
        } else {
            for (uint32_t k = 0; k < parts; ++k) phis(b, k, [](uint32_t id) { return id; });
        }
        for (uint32_t k = 0; k < parts; ++k) {
            for (size_t i : b.ins) {
                if (op_of(w, i) == kVariable) copy(i, k);
            }
        }
        size_t first = 1;
        const auto stretch = [&](size_t to) {
            for (uint32_t k = 0; k < parts; ++k) {
                for (size_t j = first; j < to; ++j) {
                    if (plain(op_of(w, b.ins[j]))) copy(b.ins[j], k);
                }
            }
        };
        for (size_t j = 1; j < b.ins.size(); ++j) {
            if (op_of(w, b.ins[j]) != kControlBarrier) continue;
            stretch(j);
            copy(b.ins[j], 0);
            first = j + 1;
        }
        if (plan.regions.count(b.id)) {
            entered[b.id] = region(b, first);
        } else {
            stretch(b.ins.size());
            end(b, 0, [](uint32_t id) { return id; });
        }
    }

    std::unordered_map<uint32_t, uint32_t> entered;  // head of a choice -> the block its last copy begins in
};

}  // namespace join

// The kernel of a group of x * y * z threads, for groups of (x / parts) * y * z. The specialisation constants of the group's
// size keep saying x, y, z. Changes `words` only when the answer has no `why_not`.
inline Joined join_threads(std::vector<uint32_t>& words, uint32_t x, uint32_t y, uint32_t z, uint32_t parts) {
    using namespace join;
    Joined j;
    const auto no = [&j](const char* why) {
        j.why_not = why;
        return j;
    };
    const Module m(words);
    if (m.bad) return no(m.bad);
    if (parts < 2 || parts > 4 || !x || !y || !z || x % parts) return no("its size cannot be divided");
    if (m.barrier_elsewhere) return no("a barrier in a function it calls");
    if (m.ballot_elsewhere) return no("it uses SIMD-group operations");
    const Words& w = words;
    uint32_t local_id = 0, group_id = 0;
    Set numbers, lanes;  // the variables with a thread's own numbers; with those of its SIMD-group
    for (const auto& [id, what] : m.builtin) {
        if ((what >= kBiSubgroupFirst && what <= kBiSubgroupLane) || (what >= kBiSubgroupMasks && what < kBiSubgroupMasks + 5)) lanes.insert(id);
        if (what == kBiLocalId) local_id = id;
        if (what == kBiWorkgroupId) group_id = id;
        if (what == kBiLocalId || what == kBiGlobalId || what == kBiLocalIndex) numbers.insert(id);
    }
    if (!m.local_size[0] || !m.def.count(local_id) || !m.def.count(group_id)) return no("its form is not the translator's");
    for (size_t i = 5; i < w.size(); i += size_of(w, i)) {
        const uint32_t op = op_of(w, i);
        if (i < m.decl_end) {
            if (op == kVariable && w[i + 3] == kPrivate) return no("a variable of the thread outside of its functions");
            continue;
        }
        if (i > m.begin && i < m.end) {
            if ((op >= 333 && op <= 366) || (op == kLoad && lanes.count(w[i + 3]))) return no("it uses SIMD-group operations");
            if (op == kControlBarrier) ++j.barriers;
            Uses u;
            if (op == kLoad || ends_block(op) || !uses_of(w, i, u)) continue;
            for (size_t k = u.first; k < u.last; k += u.step) {
                if (numbers.count(w[k]) || lanes.count(w[k])) return no("a thread's number read by its address");
            }
        } else {  // a function it calls: a word that only looks like one of these ids refuses it for nothing, at worst
            for (uint32_t k = 1; k < size_of(w, i); ++k) {
                if (numbers.count(w[i + k]) || lanes.count(w[i + k])) return no("a function it calls asks for the thread's number");
            }
        }
    }
    const Set known;
    const Same same(m, known);
    if (same.bad) return no(same.bad);
    const Plan plan(m, same);
    if (plan.bad) return no(plan.bad);
    j.regions = static_cast<uint32_t>(plan.regions.size());

    join::Writer to(m, plan, parts);
    to.local_id = local_id;
    to.group_id = group_id;
    to.t_uvec3 = w[m.def.at(w[m.def.at(local_id) + 1]) + 3];
    to.c_x = to.bound++;
    to.c_y = to.bound++;
    for (uint32_t k = 0; k < parts; ++k) to.c_first.push_back(to.bound++);
    Words& out = to.out;
    out.reserve(w.size() * parts + 256);
    const auto take = [&](size_t first, size_t last) {
        out.insert(out.end(), w.begin() + static_cast<ptrdiff_t>(first), w.begin() + static_cast<ptrdiff_t>(last));
    };
    take(0, 5);
    for (size_t i = 5; i < m.decl_end; i += size_of(w, i)) {
        const uint32_t op = op_of(w, i), n = size_of(w, i);
        // The constant with the size stays, but it is not the size of what runs any more.
        if (op == kDecorate && n == 4 && w[i + 2] == kDecBuiltIn && w[i + 3] == kBiWorkgroupSize) continue;
        if (op == kExecutionMode && n == 6 && w[i + 2] == 17) {
            put(out, kExecutionMode, {w[i + 1], 17, x / parts, y, z});
            continue;
        }
        take(i, i + n);
        if (op != kDecorate && op != kDecorateId) continue;
        for (uint32_t k = 1; k < parts; ++k) {  // what is said of a value holds for the other threads' values too
            const uint32_t name = to.name(k, w[i + 1]);
            if (name == w[i + 1]) continue;
            const size_t at = out.size();
            take(i, i + n);
            out[at + 1] = name;
        }
    }
    put(out, kConstant, {m.t_uint, to.c_x, x});
    put(out, kConstant, {m.t_uint, to.c_y, y});
    for (uint32_t k = 0; k < parts; ++k) put(out, kConstant, {m.t_uint, to.c_first[k], x / parts * k});
    take(m.decl_end, m.begin + size_of(w, m.begin));
    for (const Block& b : m.blocks) {
        const auto r = plan.regions.find(b.id);
        if (r != plan.regions.end() && r->second.loop) to.region(b, 0);
        else if (!plan.owned.count(b.id)) to.together(b);
    }
    take(m.end, w.size());
    out[3] = to.bound;
    words.swap(out);
    return j;
}

}  // namespace machlator::gfx::metal::group_rules
