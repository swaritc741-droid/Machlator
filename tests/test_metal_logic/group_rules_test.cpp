// runtime/graphics/metal/metal_runtime_group_rules.hpp: every way through a kernel meets the same number of barriers, and
// a group too large for the device goes in parts, and SIMD-groups fit a subgroup of 16. With "<in.spv> <out.spv>
// [lanes | x y z parts part]" it changes a module from a file, for spirv-val or a driver's own compiler.
#include "graphics/metal/metal_runtime_group_rules.hpp"
#include "graphics/metal/metal_subgroup_safety.hpp"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <map>
#include <set>
#include <vector>

using namespace machlator::gfx::metal::group_rules;

namespace {
int g_failed = 0, g_checks = 0;
void check(bool ok, const char* what) {
    ++g_checks;
    if (ok) return;
    std::printf("FAIL %s\n", what);
    ++g_failed;
}

constexpr uint32_t kVoid = 10, kFnType = 11, kUint = 12, kBool = 13, kVec3 = 14, kPtrIn = 15, kPtrUint = 16;
constexpr uint32_t kTwo = 20, kSemantics = 21, kTrue = 22, kSx = 23, kSy = 24, kSz = 25, kSize = 26;
constexpr uint32_t kGroupId = 30, kLocalId = 31, kGlobalId = 32, kIndex = 33;
constexpr uint32_t kMain = 40;

struct Module {
    std::vector<uint32_t> w{0x07230203u, 0x00010500u, 0, 1000, 0};
    void op(uint32_t code, std::initializer_list<uint32_t> operands) {
        w.push_back(static_cast<uint32_t>((operands.size() + 1) << 16) | code);
        w.insert(w.end(), operands.begin(), operands.end());
    }
    Module() {
        op(17, {1});
        op(14, {0, 1});
        op(15, {5, kMain, 0x6e69616du, 0, kGroupId, kLocalId, kGlobalId, kIndex});
        op(16, {kMain, 17, 8, 8, 1});
        op(71, {kSx, 1, 0});
        op(71, {kSy, 1, 1});
        op(71, {kSz, 1, 2});
        op(71, {kSize, 11, 25});
        op(71, {kGroupId, 11, 26});
        op(71, {kLocalId, 11, 27});
        op(71, {kGlobalId, 11, 28});
        op(71, {kIndex, 11, 29});
        op(19, {kVoid});
        op(33, {kFnType, kVoid});
        op(21, {kUint, 32, 0});
        op(20, {kBool});
        op(23, {kVec3, kUint, 3});
        op(32, {kPtrIn, 1, kVec3});
        op(32, {kPtrUint, 1, kUint});
        op(43, {kUint, kTwo, 2});
        op(43, {kUint, kSemantics, 264});
        op(41, {kBool, kTrue});
        op(50, {kUint, kSx, 8});
        op(50, {kUint, kSy, 8});
        op(50, {kUint, kSz, 1});
        op(51, {kVec3, kSize, kSx, kSy, kSz});
        op(59, {kPtrIn, kGroupId, 1});
        op(59, {kPtrIn, kLocalId, 1});
        op(59, {kPtrIn, kGlobalId, 1});
        op(59, {kPtrUint, kIndex, 1});
        op(54, {kVoid, kMain, 0, kFnType});
    }
    void label(uint32_t id) { op(248, {id}); }
    void barrier() { op(224, {kTwo, kTwo, kSemantics}); }
    void go(uint32_t to) { op(249, {to}); }
    void merge(uint32_t to) { op(247, {to, 0}); }
    void either(uint32_t a, uint32_t b) { op(250, {kTrue, a, b}); }
    void ret() { op(253, {}); }
    void end() { op(56, {}); }
};

// Walks every way through the kernel (each block at most `rounds` times) and gives the numbers of barriers they meet.
std::set<uint32_t> barrier_counts(const std::vector<uint32_t>& w, uint32_t rounds = 2) {
    struct B {
        uint32_t barriers = 0;
        std::vector<uint32_t> succ;
        bool ends = false;
    };
    std::map<uint32_t, B> blocks;
    uint32_t first = 0, now = 0;
    bool whole = true;
    size_t i = 5;
    for (; i < w.size(); i += w[i] >> 16) {
        const uint32_t op = w[i] & 0xffffu;
        if (!(w[i] >> 16)) {
            whole = false;
            break;
        }
        if (op == 248) {
            now = w[i + 1];
            if (!first) first = now;
            blocks[now];
        }
        if (op == 224) ++blocks[now].barriers;
        if (op == 249) blocks[now].succ = {w[i + 1]};
        if (op == 250) blocks[now].succ = {w[i + 2], w[i + 3]};
        if (op == 251) {
            for (uint32_t k = 2; k < (w[i] >> 16); k += 2) blocks[now].succ.push_back(w[i + k]);
        }
        if (op == 253) blocks[now].ends = true;
    }
    check(whole && i == w.size(), "the module is whole");
    std::set<uint32_t> counts;
    std::map<uint32_t, uint32_t> seen;
    std::function<void(uint32_t, uint32_t)> go = [&](uint32_t id, uint32_t n) {
        const auto it = blocks.find(id);
        if (it == blocks.end()) {
            check(false, "a branch goes to a block that is there");
            return;
        }
        if (seen[id] >= rounds) return;
        ++seen[id];
        n += it->second.barriers;
        if (it->second.ends) counts.insert(n);
        for (uint32_t s : it->second.succ) go(s, n);
        --seen[id];
    };
    go(first, 0);
    return counts;
}

void early_return() {
    Module m;
    m.label(50);
    m.merge(52);
    m.either(51, 52);
    m.label(51);
    m.ret();
    m.label(52);
    m.barrier();
    m.go(53);
    m.label(53);
    m.barrier();
    m.ret();
    m.end();
    check(barrier_counts(m.w) == std::set<uint32_t>({0, 2}), "before: a thread returns without the two barriers");
    const Facts f = even_barriers(m.w);
    check(f.added == 2 && f.returns == 1 && !f.looped && f.barriers == 2, "the return gets two");
    check(barrier_counts(m.w) == std::set<uint32_t>({2}), "after: every way has two");
}

void one_side() {
    // if (c) { barrier } else { } ... with a value chosen by the side: the phi has to name the new block.
    Module m;
    m.label(50);
    m.merge(52);
    m.either(51, 52);
    m.label(51);
    m.barrier();
    m.go(52);
    m.label(52);
    m.op(245, {kUint, 60, kTwo, 51, kSemantics, 50});
    m.ret();
    m.end();
    const Facts f = even_barriers(m.w);
    check(f.added == 1 && f.returns == 0, "the side without a barrier gets one");
    check(barrier_counts(m.w) == std::set<uint32_t>({1}), "both sides have one");
    uint32_t from = 0, block = 0, now = 0;
    for (size_t i = 5; i < m.w.size(); i += m.w[i] >> 16) {
        if ((m.w[i] & 0xffffu) == 248) now = m.w[i + 1];
        if ((m.w[i] & 0xffffu) == 245) from = m.w[i + 6];
        if ((m.w[i] & 0xffffu) == 249 && now >= 1000) block = now;
    }
    check(from == block && from >= 1000 && m.w[3] == from + 1, "the phi names the new block, and the bound has grown");
}

void both_sides_to_one_block() {
    // A switch of which two cases go to the merge itself.
    Module m;
    m.label(50);
    m.merge(53);
    m.op(251, {kTwo, 53, 1, 51, 2, 53, 3, 52});
    m.label(51);
    m.barrier();
    m.go(53);
    m.label(52);
    m.barrier();
    m.barrier();
    m.go(53);
    m.label(53);
    m.barrier();
    m.ret();
    m.end();
    const Facts f = even_barriers(m.w);
    check(f.added == 3, "two for the cases that go straight on, one for the first case");
    check(barrier_counts(m.w) == std::set<uint32_t>({3}), "every case of the switch has three");
}

void loops() {
    // A loop without a barrier, left by a break or by a return, then a barrier: evened. A barrier in the loop: left alone.
    for (const bool inside : {false, true}) {
        Module m;
        m.label(50);
        m.go(51);
        m.label(51);
        m.op(246, {56, 55, 0});
        m.go(52);
        m.label(52);
        m.merge(54);
        m.either(53, 54);
        m.label(53);
        m.ret();
        m.label(54);
        if (inside) m.barrier();
        m.either(55, 56);
        m.label(55);
        m.go(51);
        m.label(56);
        m.barrier();
        m.ret();
        m.end();
        const std::vector<uint32_t> before = m.w;
        const Facts f = even_barriers(m.w);
        if (inside) {
            check(f.looped && f.added == 0 && m.w == before, "a barrier in a loop: the kernel stays as it is");
        } else {
            check(!f.looped && f.added == 1 && f.returns == 1, "a return out of a loop gets the barrier after it");
            check(barrier_counts(m.w) == std::set<uint32_t>({1}), "with a loop: every way has one");
        }
    }
}

void nothing_to_do() {
    Module m;
    m.label(50);
    m.barrier();
    m.ret();
    m.end();
    const std::vector<uint32_t> before = m.w;
    check(even_barriers(m.w).added == 0 && m.w == before, "even already: not a word changes");
    Module none;
    none.label(50);
    none.ret();
    none.end();
    check(even_barriers(none.w).barriers == 0, "no barrier at all");
    std::vector<uint32_t> broken = m.w;
    broken.resize(broken.size() - 3);  // in the middle of the barrier
    check(!even_barriers(broken).parsed, "a cut module is not touched");
    std::vector<uint32_t> empty;
    check(!even_barriers(empty).parsed, "no words");
}

void random_kernels() {
    // Nested ifs with barriers, returns and dead ends at random; 32-bit LCG so that a failure comes again.
    uint32_t seed = 12345;
    const auto rnd = [&seed](uint32_t n) {
        seed = seed * 1664525u + 1013904223u;
        return (seed >> 8) % n;
    };
    for (int round = 0; round < 3000 && g_failed == 0; ++round) {
        Module m;
        uint32_t next = 100;
        std::function<bool(int)> body = [&](int depth) {  // false: the block has ended with a return
            for (uint32_t n = rnd(3); n; --n) m.barrier();
            const uint32_t what = rnd(depth > 0 ? 6 : 3);
            if (what == 0) {
                m.ret();
                return false;
            }
            if (what >= 3) {
                const uint32_t a = next++, b = next++, end = next++;
                const bool has_else = rnd(2);
                m.merge(end);
                m.either(a, has_else ? b : end);
                m.label(a);
                const bool a_goes_on = body(depth - 1);
                if (a_goes_on) m.go(end);
                bool b_goes_on = !has_else;
                if (has_else) {
                    m.label(b);
                    if (body(depth - 1)) {
                        b_goes_on = true;
                        m.go(end);
                    }
                }
                m.label(end);
                if (!a_goes_on && !b_goes_on) {
                    m.op(255, {});
                    return false;
                }
                for (uint32_t n = rnd(2); n; --n) m.barrier();
            }
            return true;
        };
        m.label(50);
        if (body(4)) m.ret();
        m.end();
        const std::set<uint32_t> before = barrier_counts(m.w);
        const Facts f = even_barriers(m.w);
        const std::set<uint32_t> after = barrier_counts(m.w);
        if (f.barriers == 0) continue;
        check(!f.looped && after.size() <= 1, "random kernel: every way meets the same number");
        check(before.empty() || after.empty() || *after.begin() >= *before.rbegin(), "random kernel: no barrier is lost");
        check((before.size() <= 1) || f.added > 0, "random kernel: an uneven one was changed");
    }
}

void parts() {
    const uint32_t mali[3] = {512, 512, 512};
    check(parts_of_group(1024, 1, 1, mali, 512) == 2, "1024 x 1 x 1 goes in two");
    check(parts_of_group(512, 1, 1, mali, 512) == 1, "512 fits");
    check(parts_of_group(32, 32, 1, mali, 512) == 2, "32 x 32 goes in two");
    check(parts_of_group(1024, 1, 1, mali, 384) == 4, "1024 of 384: four, three does not divide it");
    check(parts_of_group(1, 1024, 1, mali, 512) == 0, "too tall: not by its width");
    check(parts_of_group(0, 1, 1, mali, 512) == 0 && parts_of_group(64, 1, 1, mali, 0) == 0, "nonsense in, 0 out");
    const auto kernel = [](bool barrier, uint32_t extra) {
        Module m;
        m.label(50);
        m.op(61, {kVec3, 60, kLocalId});
        m.op(61, {kUint, 61, kIndex});
        m.op(61, {kVec3, 62, kGlobalId});
        if (extra == 1) m.op(65, {kPtrUint, 63, kLocalId, kTwo});
        if (extra == 2) m.op(349, {kUint, 63, kTwo, 0, 61});
        if (barrier) m.barrier();
        m.ret();
        m.end();
        return m.w;
    };
    std::vector<uint32_t> w = kernel(false, 0);
    check(split_group(w, 1024, 1, 1, 2, 1) == Split::kDone, "a plain kernel is split");
    bool size = false, decorated = false;
    for (size_t i = 5; i < w.size(); i += w[i] >> 16) {
        if ((w[i] & 0xffffu) == 16) size = w[i + 3] == 512 && w[i + 4] == 1 && w[i + 5] == 1;
        if ((w[i] & 0xffffu) == 71 && w[i + 2] == 11 && w[i + 3] == 25) decorated = true;
    }
    check(size && !decorated, "it runs 512 threads, and the constant of the size is only a number now");
    std::vector<uint32_t> same = kernel(true, 0), copy = same;
    check(split_group(same, 1024, 1, 1, 2, 0) == Split::kWaits && same == copy, "a barrier: not split, not touched");
    same = kernel(false, 1);
    check(split_group(same, 1024, 1, 1, 2, 0) == Split::kUnknownForm, "one lane read by its address: refused");
    same = kernel(false, 2);
    check(split_group(same, 1024, 1, 1, 2, 0) == Split::kSubgroups, "a SIMD-group operation: refused");
    same = kernel(false, 0);
    check(split_group(same, 1023, 1, 1, 2, 0) == Split::kUnknownForm, "a width two does not divide: refused");
}

// What the loads of a split kernel give, thread by thread: together the parts are the whole group, each thread once.
void every_thread_once() {
    constexpr uint32_t X = 32, Y = 6, Z = 2, parts = 4;
    using V = std::vector<uint32_t>;
    const V group{3, 5, 1};
    std::set<V> seen;
    bool right = true;
    for (uint32_t part = 0; part < parts; ++part) {
        Module m;
        m.label(50);
        m.op(61, {kVec3, 60, kLocalId});
        m.op(61, {kUint, 61, kIndex});
        m.op(61, {kVec3, 62, kGlobalId});
        m.op(61, {kVec3, 63, kGroupId});
        m.ret();
        m.end();
        check(split_group(m.w, X, Y, Z, parts, part) == Split::kDone, "a part of four");
        for (uint32_t t = 0; t < X / parts * Y * Z; ++t) {
            const V local{t % (X / parts), t / (X / parts) % Y, t / (X / parts) / Y};
            std::map<uint32_t, V> v{{kLocalId, local}, {kGroupId, group}, {kIndex, {t}},
                                    {kGlobalId, {group[0] * (X / parts) + local[0], group[1] * Y + local[1], group[2] * Z + local[2]}}};
            for (size_t i = 5; i < m.w.size(); i += m.w[i] >> 16) {
                const uint32_t* a = &m.w[i + 1];
                switch (m.w[i] & 0xffffu) {
                case 43: v[a[1]] = {a[2]}; break;
                case 61: v[a[1]] = v.at(a[2]); break;
                case 81: v[a[1]] = {v.at(a[2])[a[3]]}; break;
                case 82: { V c = v.at(a[3]); c[a[4]] = v.at(a[2])[0]; v[a[1]] = c; break; }
                case 128: v[a[1]] = {v.at(a[2])[0] + v.at(a[3])[0]}; break;
                case 132: v[a[1]] = {v.at(a[2])[0] * v.at(a[3])[0]}; break;
                default: break;
                }
            }
            const V l = v.at(60);
            right = right && v.at(61)[0] == l[2] * X * Y + l[1] * X + l[0] && v.at(63) == group &&
                    v.at(62) == V({group[0] * X + l[0], group[1] * Y + l[1], group[2] * Z + l[2]}) && l[0] < X && l[1] < Y && l[2] < Z;
            seen.insert(l);
        }
    }
    check(right, "place in the group, index and place in the grid agree for every thread");
    check(seen.size() == static_cast<size_t>(X) * Y * Z, "all threads of the group, each once");
}

// A shader as the translator writes it: a sum over a cluster of 32, one over a quad, the number of the SIMD-group, and a
// shift by five that has nothing to do with it.
std::vector<uint32_t> simd_shader(bool arithmetic, bool clustered) {
    constexpr uint32_t kFive = 50, kThirtyTwo = 51, kFour = 52, kThree = 53, kSizeVar = 54, kNumberVar = 55;
    Module m;
    std::vector<uint32_t> w(m.w.begin(), m.w.begin() + 5);
    const auto op = [&w](uint32_t code, std::initializer_list<uint32_t> operands) {
        w.push_back(static_cast<uint32_t>((operands.size() + 1) << 16) | code);
        w.insert(w.end(), operands.begin(), operands.end());
    };
    op(17, {1});
    op(17, {61});
    if (arithmetic) op(17, {63});
    if (clustered) op(17, {67});
    for (size_t i = 5; i < m.w.size(); i += m.w[i] >> 16) {
        const uint32_t code = m.w[i] & 0xffffu;
        if (code == 17) continue;
        if (code == 19) {  // the first type: decorations end here
            op(71, {kSizeVar, 11, 36});
            op(71, {kNumberVar, 11, 40});
        }
        if (code == 54) {  // the function: constants and variables end here
            op(43, {kUint, kFive, 5});
            op(43, {kUint, kThirtyTwo, 32});
            op(43, {kUint, kFour, 4});
            op(43, {kUint, kThree, 3});
            op(59, {kPtrUint, kSizeVar, 1});
            op(59, {kPtrUint, kNumberVar, 1});
        }
        w.insert(w.end(), m.w.begin() + static_cast<ptrdiff_t>(i), m.w.begin() + static_cast<ptrdiff_t>(i + (m.w[i] >> 16)));
    }
    op(248, {60});
    op(61, {kUint, 61, kSizeVar});
    op(61, {kUint, 62, kNumberVar});
    op(194, {kUint, 63, 61, kFive});
    op(132, {kUint, 64, 62, 63});
    op(194, {kUint, 65, 62, kFive});
    if (clustered) {
        op(349, {kUint, 66, kThree, 3, 64, kThirtyTwo});
        op(349, {kUint, 67, kThree, 3, 66, kFour});
    }
    op(253, {});
    op(56, {});
    return w;
}

void subgroup_safety() {
    using machlator::gfx::metal::safe_simd_delta;
    using machlator::gfx::metal::simd_cluster_count;
    using machlator::gfx::metal::subgroup_cache_suffix;

    check(simd_cluster_count(16) == 1, "a 16-lane subgroup has no upper SIMD cluster");
    check(simd_cluster_count(32) == 2, "the translated 64-lane wave has two SIMD clusters");
    check(subgroup_cache_suffix(32).empty(), "the default translated width keeps its cache path");
    check(subgroup_cache_suffix(16) == "_s16", "a narrow subgroup gets a distinct shader-cache path");
    check(safe_simd_delta(15, 16) == 15, "the last valid relative-shuffle delta is preserved");
    check(safe_simd_delta(16, 16) == 15, "an out-of-range relative-shuffle delta is clamped");
    check(safe_simd_delta(UINT32_MAX, 16) == 15, "a wrapped relative-shuffle delta is clamped");
    check(safe_simd_delta(0, 0) == 0, "zero subgroup width has a safe delta");
}

void simd_groups() {
    const auto find = [](const std::vector<uint32_t>& w, uint32_t code, uint32_t result) {
        for (size_t i = 5; i < w.size(); i += w[i] >> 16) {
            if ((w[i] & 0xffffu) == code && (w[i] >> 16) > 2 && w[i + 2] == result) return i;
        }
        return size_t{0};
    };
    const auto capabilities = [](const std::vector<uint32_t>& w, uint32_t which) {
        uint32_t n = 0;
        for (size_t i = 5; i < w.size(); i += w[i] >> 16) n += (w[i] & 0xffffu) == 17 && w[i + 1] == which;
        return n;
    };
    for (const bool arithmetic : {false, true}) {
        const std::vector<uint32_t> before = simd_shader(arithmetic, true);
        std::vector<uint32_t> w = before;
        const Narrowed n = narrow_simd_groups(w, 16);
        check(n.reductions == 1 && n.numbers == 1, "one sum and one number change");
        size_t i = 5;
        while (i < w.size() && (w[i] >> 16)) i += w[i] >> 16;
        check(i == w.size() && w[3] == before[3] + 1, "the module is whole");
        const size_t sum = find(w, 349, 66), quad = find(w, 349, 67), size = find(w, 194, 63), other = find(w, 194, 65);
        check(sum && (w[sum] >> 16) == 6 && w[sum + 4] == 0 && w[sum + 5] == 64, "the sum goes over the whole subgroup");
        check(quad && (w[quad] >> 16) == 7 && w[quad + 4] == 3 && w[quad + 6] == 52, "the sum over a quad stays");
        check(size && w[size + 4] == before[3], "SubgroupSize is shifted by another constant");
        const size_t four = find(w, 43, before[3]);
        check(four && w[four + 3] == 4 && four < size, "which is log2(16)");
        check(other && w[other + 4] == 50, "another shift by five stays");
        check(capabilities(w, 63) == 1 && capabilities(w, 67) == 1, "the capabilities it needs, each once");
        check(!narrow_simd_groups(w, 16).changed(), "a second time there is nothing to do");
    }
    std::vector<uint32_t> w = simd_shader(false, false);
    const std::vector<uint32_t> before = w;
    check(!narrow_simd_groups(w, 32).changed() && !narrow_simd_groups(w, 64).changed() && !narrow_simd_groups(w, 0).changed() &&
              !narrow_simd_groups(w, 12).changed() && w == before, "other subgroup sizes: as it was");
    check(narrow_simd_groups(w, 16).numbers == 1 && capabilities(w, 63) == 0, "without a sum no capability is added");
    std::vector<uint32_t> cut = simd_shader(true, true);
    cut.pop_back();
    cut.back() = 0x00090000u | 253u;  // the last instruction says it has nine words
    const std::vector<uint32_t> cut_before = cut;
    check(!narrow_simd_groups(cut, 16).changed() && cut == cut_before, "a cut module is left alone");
}

std::vector<uint32_t> load(const char* path) {
    std::ifstream in(path, std::ios::binary);
    const std::vector<char> b((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::vector<uint32_t> w(b.size() / 4);
    for (size_t i = 0; i < w.size() * 4; ++i) reinterpret_cast<char*>(w.data())[i] = b[i];
    return w;
}
}  // namespace

int main(int argc, char** argv) {
    if (argc == 3 || argc == 4 || argc == 8) {
        std::vector<uint32_t> w = load(argv[1]);
        if (argc == 3) {
            const Facts f = even_barriers(w);
            std::printf("barriers %u looped %d shared %d added %u returns %u\n", f.barriers, f.looped, f.shared_memory, f.added, f.returns);
        } else if (argc == 4) {
            const Narrowed n = narrow_simd_groups(w, static_cast<uint32_t>(std::atoi(argv[3])));
            std::printf("reductions %u numbers %u\n", n.reductions, n.numbers);
        } else {
            const auto n = [argv](int i) { return static_cast<uint32_t>(std::atoi(argv[i])); };
            std::printf("%s\n", split_text(split_group(w, n(3), n(4), n(5), n(6), n(7))));
        }
        std::ofstream(argv[2], std::ios::binary).write(reinterpret_cast<const char*>(w.data()), static_cast<std::streamsize>(w.size() * 4));
        return 0;
    }
    early_return();
    one_side();
    both_sides_to_one_block();
    loops();
    nothing_to_do();
    random_kernels();
    parts();
    every_thread_once();
    simd_groups();
    subgroup_safety();
    std::printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}