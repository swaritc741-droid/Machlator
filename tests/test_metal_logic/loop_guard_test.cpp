// runtime/graphics/metal/metal_runtime_loop_guard.hpp: loops of a pixel shader end at a limit, and nothing else about it
// changes. The shaders here are written word by word and run by a small interpreter. With "<in.spv> <out.spv> [most
// [record_at [searched]]]" it changes a module from a file, for spirv-val or a driver's own compiler.
//
// metal_runtime_loop_search.hpp: what a shader is to be kept from is found, and never two stops of the GPU come close together.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "../../runtime/graphics/metal/metal_runtime_loop_guard.hpp"
#include "../../runtime/graphics/metal/metal_runtime_loop_search.hpp"

using namespace machlator::gfx::metal;

namespace {

int g_failed = 0, g_checks = 0;
void check(bool ok, const char* what) {
    ++g_checks;
    if (ok) return;
    ++g_failed;
    std::printf("FAILED: %s\n", what);
}

// Ids 1 .. 19 are the module's own, 20 .. the function's.
enum Id : uint32_t { kMain = 1, kVoid, kFn, kBool, kU32, kPtr, kZero, kOne, kCount, kU64, kF32, kPcStruct, kPcPtr, kPc, kTable, kFree = 20 };

struct Module {
    std::vector<uint32_t> w{0x07230203u, 0x00010600u, 0, 0, 0};
    uint32_t next = kFree;
    void op(uint32_t code, std::initializer_list<uint32_t> args) {
        w.push_back(static_cast<uint32_t>((args.size() + 1) << 16) | code);
        w.insert(w.end(), args);
    }
    explicit Module(uint32_t count, uint32_t model = 4) {
        op(17, {1});
        op(17, {11});    // Int64
        op(17, {5347});  // PhysicalStorageBufferAddresses
        op(14, {5348, 1});
        op(15, {model, kMain, 0x6e69616d, 0, kPc});
        op(19, {kVoid});
        op(33, {kFn, kVoid});
        op(20, {kBool});
        op(21, {kU32, 32, 0});
        op(21, {kU64, 64, 0});
        op(22, {kF32, 32});
        op(32, {kPtr, 7, kU32});
        op(43, {kU32, kZero, 0});
        op(43, {kU32, kOne, 1});
        if (count > 1) op(43, {kU32, kCount, count});
        op(30, {kPcStruct, kU64, kU64, kU64, kU64});
        op(32, {kPcPtr, 9, kPcStruct});
        op(59, {kPcPtr, kPc, 9});
        op(54, {kVoid, kMain, 0, kFn});
    }
    uint32_t id() { return next++; }
    uint32_t make(uint32_t code, uint32_t type, std::initializer_list<uint32_t> args) {
        const uint32_t r = id();
        w.push_back(static_cast<uint32_t>((args.size() + 3) << 16) | code);
        w.push_back(type);
        w.push_back(r);
        w.insert(w.end(), args);
        return r;
    }
    std::vector<uint32_t> done() {
        op(56, {});
        w[3] = next;
        return w;
    }
};

struct Run {
    std::map<uint32_t, uint32_t> memory;  // what the function's variables hold at the end
    bool ended = false, broken = false;
    uint32_t told = 0, most = 0;  // what the shader's own words got: both counters together, the most turns
    std::vector<uint32_t> looked;  // the numbers it took descriptors by, in order
};

// Runs the function. The far side of the record (derivatives, addresses, atomics) counts what it is told; `limit` is the word a
// load through an address gives; with `reads` and `skip` those come after it.
Run run(const std::vector<uint32_t>& w, uint32_t limit = 0, uint64_t steps = 4'000'000, uint32_t reads = ~0u, uint32_t skip = ~0u) {
    Run r;
    uint32_t far_loads = 0;
    uint32_t here = 0, from = 0;  // blocks
    std::map<uint32_t, uint32_t> v;
    std::map<uint32_t, size_t> labels;
    size_t start = 0;
    for (size_t i = 5; i < w.size(); i += w[i] >> 16) {
        const uint32_t op = w[i] & 0xFFFF;
        if (op == 43) v[w[i + 2]] = w[i + 3];
        if (op == 46) v[w[i + 2]] = 0;
        if (op == 248) labels[w[i + 1]] = i;
        if (op == 54) start = i;
    }
    const auto get = [&](uint32_t id) {
        if (!v.count(id)) r.broken = true;
        return v[id];
    };
    for (size_t i = start; i < w.size() && steps-- > 0;) {
        const uint32_t op = w[i] & 0xFFFF, n = w[i] >> 16;
        const uint32_t *a = &w[i];
        size_t to = i + n;
        switch (op) {
            case 54: case 246: case 247: break;
            case 248: from = here; here = a[1]; break;
            case 245: {
                bool known = false;
                for (uint32_t k = 3; k < n; k += 2) {
                    if (a[k + 1] == from) { v[a[2]] = get(a[k]); known = true; }
                }
                if (!known) r.broken = true;
                break;
            }
            case 59: r.memory[a[2]] = n > 4 ? get(a[4]) : 0; break;
            case 61:
                if (n > 4) v[a[2]] = far_loads == 0 ? limit : far_loads == 1 ? reads : skip;
                else v[a[2]] = r.memory[a[3]];
                far_loads += n > 4;
                break;
            case 62: r.memory[a[1]] = get(a[2]); break;
            case 65:
                if (a[3] == kTable) r.looked.push_back(get(a[4]));
                [[fallthrough]];
            case 120: v[a[2]] = 0; break;
            case 128: v[a[2]] = get(a[3]) + get(a[4]); break;
            case 166: v[a[2]] = get(a[3]) | get(a[4]); break;
            case 167: v[a[2]] = get(a[3]) & get(a[4]); break;
            case 169: v[a[2]] = get(a[3]) ? get(a[4]) : get(a[5]); break;
            case 170: v[a[2]] = get(a[3]) == get(a[4]); break;
            case 171: v[a[2]] = get(a[3]) != get(a[4]); break;
            case 174: v[a[2]] = get(a[3]) >= get(a[4]); break;
            case 176: v[a[2]] = get(a[3]) < get(a[4]); break;
            case 182: v[a[2]] = get(a[3]) != get(a[4]); break;
            case 207: case 208: get(a[3]); v[a[2]] = 0; break;
            case 234: r.told += get(a[6]); v[a[2]] = 0; break;
            case 239: r.most = std::max(r.most, get(a[6])); v[a[2]] = 0; break;
            case 249: to = labels.at(a[1]); break;
            case 250: to = labels.at(get(a[1]) ? a[2] : a[3]); break;
            case 253: r.ended = true; return r;
            default: r.broken = true; return r;
        }
        i = to;
    }
    return r;
}

// Every id made once, below the bound, and before its use in the function; one terminator a block.
bool sound(const std::vector<uint32_t>& w) {
    std::set<uint32_t> made;
    const std::set<uint32_t> typed{43, 46, 59, 239, 61, 65, 120, 128, 166, 167, 169, 170, 171, 174, 176, 182, 207, 208, 234, 54};
    const std::set<uint32_t> plain{19, 20, 21, 22, 30, 32, 33, 248};
    bool open = false, ok = true;
    for (size_t i = 5; i < w.size(); i += w[i] >> 16) {
        const uint32_t op = w[i] & 0xFFFF, n = w[i] >> 16;
        if (n == 0 || i + n > w.size()) return false;
        const uint32_t id = typed.count(op) ? w[i + 2] : plain.count(op) ? w[i + 1] : 0;
        if (id) ok = ok && id < w[3] && made.insert(id).second;
        if (op == 248) { ok = ok && !open; open = true; }
        if (op == 249 || op == 250 || op == 253) { ok = ok && open; open = false; }
        if (typed.count(op) && op != 43 && op != 46 && op != 54 && op != 59) {
            for (uint32_t k = 3; k < n; ++k) ok = ok && made.count(w[i + k]);
        }
    }
    return ok && !open;
}

// for (i = 0; ; ) { ++i; if (!(i < count)) break; }: the test in the middle, the exit on its false side. `flip`: `if (i >= count)
// break`, the exit on its true side.
std::vector<uint32_t> counted(uint32_t count, bool flip, uint32_t model = 4) {
    Module m(count, model);
    const uint32_t entry = m.id(), i = m.id(), head = m.id(), body = m.id(), turn = m.id(), end = m.id();
    m.op(248, {entry});
    m.op(59, {kPtr, i, 7, kZero});
    m.op(249, {head});
    m.op(248, {head});
    m.op(246, {end, turn, 0});
    m.op(249, {body});
    m.op(248, {body});
    const uint32_t now = m.make(128, kU32, {m.make(61, kU32, {i}), kOne});
    m.op(62, {i, now});
    const uint32_t test = m.make(flip ? 174 : 176, kBool, {now, kCount});
    if (flip) m.op(250, {test, end, turn});
    else m.op(250, {test, turn, end});
    m.op(248, {turn});
    m.op(249, {head});
    m.op(248, {end});
    m.op(253, {});
    return m.done();
}

void one_loop() {
    for (const bool flip : {false, true}) {
        for (const uint32_t count : {2u, 7u, 99u, 100u, 101u, 5000u}) {
            const std::vector<uint32_t> was = counted(count, flip);
            for (const uint32_t record : {0u, 4096u}) {
                std::vector<uint32_t> w = was;
                const loop_guard::Guarded g = loop_guard::end_loops(w, 100, record);
                check(g.loops == 1 && g.guarded == 1 && g.records == (record != 0), "one loop, one guard");
                check(sound(w), "one loop: a sound module");
                const Run before = run(was), after = run(w, 100);
                check(before.ended && !before.broken && before.memory.at(kFree + 1) == count, "the interpreter counts");
                check(after.ended && !after.broken, "one loop: ends");
                check(after.memory.at(kFree + 1) == std::min(count, 100u), "as many turns as asked for, or the limit");
                check(after.told == (record && count >= 100 ? 1u : 0u), "told of the limit when it was met");
            }
        }
    }
}

// An outer loop of `count` turns; in each an inner one of `count` turns. The limit is for both together.
std::vector<uint32_t> nested(uint32_t count) {
    Module m(count);
    const uint32_t entry = m.id(), i = m.id(), k = m.id(), all = m.id(), h1 = m.id(), b1 = m.id(), h2 = m.id(), b2 = m.id(), t2 = m.id(),
                   e2 = m.id(), t1 = m.id(), e1 = m.id();
    const auto more = [&](uint32_t var) {
        const uint32_t now = m.make(128, kU32, {m.make(61, kU32, {var}), kOne});
        m.op(62, {var, now});
        return now;
    };
    m.op(248, {entry});
    for (const uint32_t v : {i, k, all}) m.op(59, {kPtr, v, 7, kZero});
    m.op(249, {h1});
    m.op(248, {h1});
    m.op(246, {e1, t1, 0});
    m.op(249, {b1});
    m.op(248, {b1});
    m.op(62, {k, kZero});
    m.op(249, {h2});
    m.op(248, {h2});
    m.op(246, {e2, t2, 0});
    m.op(249, {b2});
    m.op(248, {b2});
    more(all);
    const uint32_t inner = m.make(170, kBool, {more(k), kCount});  // ends at its count and at no other number
    m.op(250, {inner, e2, t2});
    m.op(248, {t2});
    m.op(249, {h2});
    m.op(248, {e2});
    const uint32_t outer = m.make(170, kBool, {more(i), kCount});
    m.op(250, {outer, e1, t1});
    m.op(248, {t1});
    m.op(249, {h1});
    m.op(248, {e1});
    m.op(253, {});
    return m.done();
}

void two_loops() {
    for (const uint32_t count : {3u, 10u, 1000u, 4'000'000'000u}) {
        std::vector<uint32_t> w = nested(count);
        const loop_guard::Guarded g = loop_guard::end_loops(w, 500, 64);
        check(g.loops == 2 && g.guarded == 2, "both loops");
        check(sound(w), "nested: a sound module");
        const Run r = run(w, 500);
        check(r.ended && !r.broken, "nested: ends");
        check(r.most == (count * uint64_t{count} + count >= loop_guard::kManyTurns ? std::min<uint64_t>(count * uint64_t{count} + count, r.most) : 0) &&
              (r.most == 0) == (count * uint64_t{count} + count < loop_guard::kManyTurns), "nested: many turns are told");
        const uint32_t all = r.memory.at(kFree + 3);
        if (count * uint64_t{count} + count < 500) check(all == count * count, "nested: every turn there was");
        else check(all <= 500, "nested: the limit is for both loops together");
    }
}

// for (;;) { ++i; if (i == count) { if (i == count) break; } }: the only way out is one a turn may pass by. Left as it is.
void exit_passed_by() {
    Module m(5);
    const uint32_t entry = m.id(), i = m.id(), head = m.id(), body = m.id(), in = m.id(), turn = m.id(), end = m.id();
    m.op(248, {entry});
    m.op(59, {kPtr, i, 7, kZero});
    m.op(249, {head});
    m.op(248, {head});
    m.op(246, {end, turn, 0});
    m.op(249, {body});
    m.op(248, {body});
    const uint32_t now = m.make(128, kU32, {m.make(61, kU32, {i}), kOne});
    m.op(62, {i, now});
    const uint32_t there = m.make(170, kBool, {now, kCount});
    m.op(247, {turn, 0});
    m.op(250, {there, in, turn});
    m.op(248, {in});
    m.op(250, {m.make(170, kBool, {now, kCount}), end, turn});
    m.op(248, {turn});
    m.op(249, {head});
    m.op(248, {end});
    m.op(253, {});
    std::vector<uint32_t> w = m.done();
    const std::vector<uint32_t> was = w;
    const loop_guard::Guarded g = loop_guard::end_loops(w, 100, 64);
    check(g.loops == 1 && g.guarded == 0 && !g.records, "a way out that a turn may pass by is not taken for the end");
    check(w == was, "and nothing changes");
}

// i = phi(0 from the first block, i + 1 from the turn): the first block's successor names it. An output of its own is written at
// the end.
std::vector<uint32_t> with_phi(uint32_t count, uint32_t* output, uint32_t* got) {
    Module m(count);
    const uint32_t p_out = m.id(), out = m.id(), entry = m.id(), head = m.id(), body = m.id(), turn = m.id(), end = m.id(), i = m.id(),
                   more = m.id();
    const std::vector<uint32_t> function(m.w.end() - 5, m.w.end());
    m.w.resize(m.w.size() - 5);
    m.op(32, {p_out, 3, kU32});
    m.op(59, {p_out, out, 3});
    m.w.insert(m.w.end(), function.begin(), function.end());
    m.op(248, {entry});
    m.op(249, {head});
    m.op(248, {head});
    m.op(245, {kU32, i, kZero, entry, more, turn});
    m.op(246, {end, turn, 0});
    m.op(249, {body});
    m.op(248, {body});
    m.op(128, {kU32, more, i, kOne});
    m.op(250, {m.make(176, kBool, {more, kCount}), turn, end});
    m.op(248, {turn});
    m.op(249, {head});
    m.op(248, {end});
    m.op(62, {out, more});
    m.op(253, {});
    *output = out;
    *got = more;
    return m.done();
}

// The limit is a word in memory: the same shader ends sooner when it says so, down to not beginning at all.
void lowered() {
    for (const uint32_t count : {5u, 200u, 3000u}) {
        uint32_t out = 0, more = 0;
        const std::vector<uint32_t> was = with_phi(count, &out, &more);
        std::vector<uint32_t> w = was;
        const loop_guard::Guarded g = loop_guard::end_loops(w, loop_guard::kMostTurns, 256);
        check(g.loops == 1 && g.guarded == 1 && g.records, "a loop that counts with a phi");
        const Run plain = run(was);
        check(plain.ended && !plain.broken && plain.memory.at(out) == count, "as it was");
        for (const uint32_t limit : {1024u, 64u, 1u, 0u}) {
            const Run r = run(w, limit);
            check(r.ended && !r.broken, "the first block's successors know where they come from");
            check(r.memory.at(out) == std::min(count, std::max(limit, 1u)), "as many turns as the word says; the first test is always reached");
            check(r.told == (count >= std::max(limit, 1u) ? 1u : 0u), "told");
            const uint32_t took = std::min(count, std::max(limit, 1u));
            check(r.most == (took >= limit || took >= loop_guard::kManyTurns ? took : 0u), "the most turns: at the limit, and from 128 on");
        }
        const Run gone = run(w, loop_guard::kLeaveAtOnce);
        check(gone.ended && !gone.broken && gone.memory.at(out) == 0 && gone.told == 0 && gone.most == 0, "nothing is done, the output is 0");
    }
    uint32_t limit = loop_guard::kMostTurns;
    for (const uint32_t next : {64u, 0u, loop_guard::kLeaveAtOnce, loop_guard::kLeaveAtOnce}) {
        limit = loop_guard::limit_of_step(loop_guard::step_of(limit) + 1);
        check(limit == next, "the steps down");
    }
}

// Eight lookups in a table of textures, the numbers computed (100, 101, ..), one of them by a constant, all marked as not the
// same for every pixel.
std::vector<uint32_t> lookups() {
    Module m(50);
    std::vector<uint32_t> function(m.w.end() - 5, m.w.end());
    m.w.resize(m.w.size() - 5);
    // The decorations go in front of the types.
    const uint32_t entry = m.id(), first = m.next;
    m.next += 8;
    std::vector<uint32_t> marks;
    for (uint32_t k = 0; k < 8; ++k) marks.insert(marks.end(), {(3u << 16) | 71, first + k, 5300});
    size_t types = 5;
    while ((m.w[types] & 0xFFFF) != 19) types += m.w[types] >> 16;
    m.w.insert(m.w.begin() + static_cast<ptrdiff_t>(types), marks.begin(), marks.end());
    const uint32_t image = m.id(), array = m.id(), p_array = m.id(), p_image = m.id(), hundred = m.id();
    m.op(25, {image, kF32, 1, 0, 0, 0, 1, 0});
    m.op(29, {array, image});
    m.op(32, {p_array, 0, array});
    m.op(32, {p_image, 0, image});
    m.op(59, {p_array, kTable, 0});
    m.op(43, {kU32, hundred, 100});
    m.w.insert(m.w.end(), function.begin(), function.end());
    m.op(248, {entry});
    uint32_t number = hundred;
    for (uint32_t k = 0; k < 8; ++k) {
        m.op(128, {kU32, first + k, number, k == 0 ? kZero : kOne});
        number = first + k;
        m.make(65, p_image, {kTable, number});
    }
    m.make(65, p_image, {kTable, kOne});
    m.op(253, {});
    return m.done();
}

void numbered() {
    const std::vector<uint32_t> was = lookups();
    std::vector<uint32_t> w = was;
    check(!loop_guard::end_loops(w, 100, 64).records && w == was, "no loop and not searched: as it is");
    const loop_guard::Guarded g = loop_guard::end_loops(w, 100, 64, true);
    check(g.records && g.loops == 0 && g.reads == 8, "eight numbers, the constant is none");
    check(sound(w), "searched: a sound module");
    std::set<uint32_t> marked, taken;
    for (size_t i = 5; i < w.size(); i += w[i] >> 16) {
        if ((w[i] & 0xFFFF) == 71) marked.insert(w[i + 1]);
        if ((w[i] & 0xFFFF) == 65 && w[i + 3] == kTable) taken.insert(w[i + 4]);
    }
    taken.erase(kOne);
    check(taken.size() == 8 && std::includes(marked.begin(), marked.end(), taken.begin(), taken.end()), "marked like the numbers they stand for");
    for (const uint32_t reads : {0u, 1u, 5u, 8u, ~0u}) {
        for (const uint32_t skip : {0u, 4u, 7u, ~0u}) {
            const Run r = run(w, 100, 4'000'000, reads, skip);
            bool right = r.ended && !r.broken && r.looked.size() == 9;
            for (uint32_t k = 0; right && k < 8; ++k) right = r.looked[k] == (k < reads && k != skip ? 100 + k : 0u);
            check(right && r.looked[8] == 1, "the first so many, without the one");
        }
    }
    check(run(w, loop_guard::kLeaveAtOnce).looked.empty(), "at once: nothing is looked up");
}

// A GPU that stops where `bad` says so, 25 frames a second.
struct Gpu {
    bool (*bad)(const loop_guard::Setting&);
    uint32_t reads;
};
struct Found {
    loop_guard::Setting setting;
    uint32_t stops = 0;
    bool too_close = false, found = false, hopeless = false;
    double seconds = 0;
};
Found play(const Gpu& gpu, bool save_often = false) {
    using loop_guard::Search;
    Found r;
    Search s;
    s.set_reads(gpu.reads);
    std::string saved;
    int64_t last_stop = -10'000'000'000, now = 0;
    for (constexpr int64_t kFrame = 40'000'000; now < 300'000'000'000; now += kFrame) {
        if (gpu.bad(s.now())) {
            r.too_close |= now - last_stop < 2'000'000'000;
            last_stop = now;
            ++r.stops;
            s.stopped(now + 5'000'000);
            if (s.hopeless()) break;
        }
        if (save_often && s.text() != saved) {  // the game is closed and started again after every step
            Search again;
            if (!again.read(s.text().c_str())) return {};
            again.set_reads(gpu.reads);
            if (!s.held()) {
                s = again;
                saved = s.text();
            }
        }
        if (s.found() && !s.held()) break;
        s.tick(now + kFrame, kFrame, true, true);
    }
    r.setting = s.now();
    r.found = s.found() && !s.held();
    r.hopeless = s.hopeless();
    r.seconds = static_cast<double>(now) / 1e9;
    return r;
}

void searches() {
    using loop_guard::Setting;
    using loop_guard::kAllReads;
    const auto leaves = [](const Setting& s) { return s.limit == loop_guard::kLeaveAtOnce; };
    static uint32_t s_one = 0;
    static_assert(loop_guard::Search::kHoldNs > 2'000'000'000);

    Found f = play({[](const Setting& s) { return s.limit != loop_guard::kLeaveAtOnce && s.limit > 64; }, 142});
    check(f.found && f.setting == Setting{.limit = 64} && f.stops == 1, "loops that run too long");

    f = play({[](const Setting& s) { return s.limit != loop_guard::kLeaveAtOnce && s.limit != 0; }, 142});
    check(f.found && f.setting == Setting{.limit = 0} && !f.too_close, "something in the loops that is no texture");

    f = play({[](const Setting& s) { return s.limit != loop_guard::kLeaveAtOnce; }, 142});
    check(f.found && leaves(f.setting) && !f.too_close && !f.hopeless, "something around the loops that is no texture");

    f = play({[](const Setting&) { return true; }, 142});
    check(f.hopeless && f.stops == 2, "not this shader at all");

    uint32_t most = 0;
    double longest = 0;
    for (s_one = 0; s_one < 142; ++s_one) {
        // A texture that is read in the loops, and one read outside them.
        const bool often = s_one % 3 == 0;
        f = play({[](const Setting& s) { return s.limit != loop_guard::kLeaveAtOnce && s.limit != 0 && s_one < s.reads && s_one != s.skip; }, 142}, often);
        check(f.found && f.setting == Setting{.skip = s_one} && !f.too_close, "the texture in the loops is found");
        most = std::max(most, f.stops);
        longest = std::max(longest, f.seconds);
        f = play({[](const Setting& s) { return s.limit != loop_guard::kLeaveAtOnce && s_one < s.reads && s_one != s.skip; }, 142}, often);
        check(f.found && f.setting == Setting{.skip = s_one} && !f.too_close, "the texture outside them is found");
        most = std::max(most, f.stops);
        longest = std::max(longest, f.seconds);
    }
    std::printf("one texture of 142: %u stops at the most, %.0f s at the longest\n", most, longest);

    f = play({[](const Setting& s) { return s.limit != loop_guard::kLeaveAtOnce && ((s.reads > 30 && s.skip != 30) || (s.reads > 90 && s.skip != 90)); }, 142});
    check(f.found && !f.too_close && f.setting.reads == 30, "two textures: only what is in front of the first");

    // Built without the choice (no shader is, before it was under suspicion), and the next run with it.
    loop_guard::Search s;
    int64_t now = 0;
    for (; !s.found() && now < 60'000'000'000; now += 40'000'000) {
        if (s.now().limit != loop_guard::kLeaveAtOnce && s.now().limit != 0) s.stopped(now);
        s.tick(now, 40'000'000, true, true);
    }
    check(s.found() && s.now() == Setting{.limit = 0}, "without the choice: no loops");
    loop_guard::Search next;
    check(next.read(s.text().c_str()) && next.found() && next.now() == s.now(), "the next run begins with it");
    next.set_reads(9);
    check(!next.found() && next.now() == Setting{.limit = 64, .reads = 0}, "and goes on");
    check(!next.read("7 1 2 3 4 5 6 7") && !next.read("x") && !next.read("4 9 5 3 64 64 4 4294967295"), "a file that makes no sense");

    // Another one's turn: held back until then, and as it was after it.
    loop_guard::Search other;
    other.hold(0);
    check(other.held() && leaves(other.now()) && !other.tick(9'000'000'000, 1, true, false), "not its turn");
    check(other.tick(9'000'000'000, 1, true, true) && other.now() == Setting{}, "its turn");
    for (int k = 0; k < 200 && !other.found(); ++k) other.tick(9'000'000'000 + k * 40'000'000ll, 40'000'000, k % 2 == 0, true);
    check(other.found() && other.now() == Setting{}, "good as it is");
    loop_guard::Search unseen;
    unseen.stopped(0);
    unseen.tick(3'000'000'000, 1, false, true);
    for (int k = 0; k < 500; ++k) unseen.tick(3'000'000'000 + k * 40'000'000ll, 40'000'000, false, true);
    check(!unseen.found() && unseen.now() == Setting{.limit = 64}, "a shader that does not run proves nothing");
}

void left_alone() {
    std::vector<uint32_t> compute = counted(50, false, 5), was = compute;
    check(loop_guard::end_loops(compute, 10).loops == 0 && compute == was, "a kernel stays as it is");
    std::vector<uint32_t> vertex = counted(50, false, 0);
    was = vertex;
    check(loop_guard::end_loops(vertex, 10).loops == 0 && vertex == was, "a vertex shader stays as it is");
    std::vector<uint32_t> cut = counted(50, false);
    cut.resize(cut.size() - 3);
    was = cut;
    loop_guard::end_loops(cut, 10);
    check(cut == was || sound(cut), "words that stop in the middle");
    std::vector<uint32_t> none;
    check(loop_guard::end_loops(none).loops == 0 && none.empty(), "no words");
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 2) {
        std::ifstream f(argv[1], std::ios::binary);
        const std::vector<char> bytes((std::istreambuf_iterator<char>(f)), {});
        std::vector<uint32_t> w(bytes.size() / 4);
        std::memcpy(w.data(), bytes.data(), w.size() * 4);
        const loop_guard::Guarded g = loop_guard::end_loops(w, argc > 3 ? static_cast<uint32_t>(std::atoi(argv[3])) : loop_guard::kMostTurns,
                                                            argc > 4 ? static_cast<uint32_t>(std::atoi(argv[4])) : 0, argc > 5);
        std::printf("%u loops, %u end at the limit, records %d, %u numbers of textures\n", g.loops, g.guarded, g.records, g.reads);
        std::ofstream(argv[2], std::ios::binary).write(reinterpret_cast<const char*>(w.data()), static_cast<std::streamsize>(w.size() * 4));
        return 0;
    }
    one_loop();
    two_loops();
    exit_passed_by();
    lowered();
    numbered();
    searches();
    left_alone();
    std::printf("loop_guard: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
