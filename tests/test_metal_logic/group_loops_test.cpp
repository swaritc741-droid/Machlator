// runtime/graphics/metal/metal_runtime_group_loops.hpp: kernels whose threads leave a loop with barriers one after another.
// Kernels are made at random, changed, and then run thread by thread under Mali's rule: all threads of a group have to stand
// at the same barrier, and none may have returned. What they compute has to be what the kernel means, which is worked out
// apart from any SPIR-V. With "<folder> <n>" it writes n of them, before and after, for spirv-val.
// Then runtime/graphics/metal/metal_runtime_group_join.hpp in the same way: groups with more threads than the device takes.
#include "graphics/metal/metal_runtime_group_join.hpp"
#include "graphics/metal/metal_runtime_group_loops.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

using namespace machlator::gfx::metal::group_rules;

namespace {
int g_failed = 0, g_checks = 0;
bool check(bool ok, const char* what, uint32_t which = 0) {
    ++g_checks;
    if (!ok && ++g_failed < 20) std::printf("FAIL %s (%u)\n", what, which);
    return ok;
}

struct Rng {
    uint32_t seed;
    uint32_t operator()(uint32_t n) {
        seed = seed * 1664525u + 1013904223u;
        return (seed >> 8) % n;
    }
};

// --- A kernel, as it is meant ---

constexpr uint32_t kVars = 4, kSlots = 128;  // variables of a thread; slots of group memory, one for each thread

struct Sum {  // c + v * var[a] + t * thread + (value >= 0 ? w * values[value] : 0)
    uint32_t c = 0, v = 0, a = 0, t = 0, w = 0;
    int value = -1;
};
struct Test {  // sum % of < below, and round < only_before
    Sum sum;
    uint32_t of = 2, below = 1, only_before = ~0u;
    bool all = false;       // the sum is c + 3 * round: the same for all threads
};
enum class Do { kSet, kLet, kLetEither, kLetSlot, kWrite, kRead, kChoose, kTurns, kLeave, kBarrier, kAsk };
enum class Way { kInChoice, kPlain };  // how a thread leaves: from the side of a choice, or by a branch without one
struct Step {
    Do what = Do::kSet;
    uint32_t dst = 0;       // variable, or value
    Sum sum, other;
    Test test;
    std::vector<Step> yes, no;
    uint32_t far = 0;       // kRead: how far the neighbour is
    bool has_no = false, by_slot = false, goes_round = false, phi = false;
    Way way = Way::kPlain;
};
enum class End { kChoice, kPlain, kAlways };  // the end of a round
struct Kernel {
    std::vector<Step> before, body, after;
    End end = End::kChoice;
    Test stays;             // the end of a round: come round again
    uint32_t values = 0, threads = 32, rows = 1;
    bool size_by_constants = true;
    bool carries = false;   // the loop carries a value in a phi: thread, then 3 * it + thread each round; var 0 gets it added
    uint32_t number_from = 29;  // the built-in the thread's number is from: LocalInvocationIndex, 27 its id, 28 the global one
};

struct Thread {
    uint32_t index = 0, round = 0, carried = 0;
    uint32_t vars[kVars] = {};
    std::vector<uint32_t> values;
};

uint32_t eval(const Sum& s, const Thread& t) {
    return s.c + s.v * t.vars[s.a] + s.t * t.index + (s.value >= 0 ? s.w * t.values[static_cast<size_t>(s.value)] : 0);
}
bool eval(const Test& c, const Thread& t) {
    return (c.all ? c.sum.c + 3 * t.round : eval(c.sum, t)) % c.of < c.below && t.round < c.only_before;
}

enum class Left { kNo, kRound, kLoop };
Left mean(const Step& s, Thread& t, std::vector<uint32_t>& slots, uint32_t threads) {
    switch (s.what) {
    case Do::kSet: t.vars[s.dst] = eval(s.sum, t); break;
    case Do::kLet: t.values[s.dst] = eval(s.sum, t); break;
    case Do::kLetEither: t.values[s.dst] = eval(s.test, t) ? eval(s.sum, t) : eval(s.other, t); break;
    case Do::kWrite: slots[t.index] = eval(s.sum, t); break;
    case Do::kRead: t.vars[s.dst] = slots[(t.index + s.far) % threads]; break;
    case Do::kChoose: {
        const bool yes = eval(s.test, t);
        for (const Step& x : yes ? s.yes : s.no) mean(x, t, slots, threads);
        break;
    }
    case Do::kTurns:
        for (uint32_t j = 0; j < (t.index & 3); ++j) t.vars[s.dst] = eval(s.sum, t);
        break;
    case Do::kLeave:
        if (!eval(s.test, t)) break;
        for (const Step& x : s.yes) mean(x, t, slots, threads);
        return s.goes_round ? Left::kRound : Left::kLoop;
    default: break;
    }
    return Left::kNo;
}

// What each thread has in the end.
std::vector<uint32_t> mean(const Kernel& k) {
    std::vector<uint32_t> slots(kSlots, 0), out;
    std::vector<Thread> threads(k.threads);
    for (uint32_t i = 0; i < k.threads; ++i) {
        threads[i].index = threads[i].carried = i;
        threads[i].values.assign(k.values, 0);
    }
    const auto line = [&](const std::vector<Step>& steps, std::vector<Left>& left) {
        for (const Step& s : steps) {
            if (s.what == Do::kAsk) {
                std::vector<uint32_t> answer((k.threads + 31) / 32, 0);
                for (Thread& t : threads) {
                    if (left[t.index] == Left::kNo && eval(s.test, t)) answer[t.index / 32] |= 1u << (t.index % 32);
                }
                for (Thread& t : threads) {
                    if (left[t.index] == Left::kNo) t.values[s.dst] = answer[t.index / 32];
                }
                continue;
            }
            for (Thread& t : threads) {
                if (left[t.index] == Left::kNo) left[t.index] = mean(s, t, slots, k.threads);
            }
        }
    };
    std::vector<Left> none(k.threads, Left::kNo), left = none;
    line(k.before, none);
    for (bool any = true; any;) {
        for (Left& l : left) l = l == Left::kRound ? Left::kNo : l;
        line(k.body, left);
        any = false;
        for (Thread& t : threads) {
            if (left[t.index] == Left::kNo && k.end != End::kAlways && !eval(k.stays, t)) left[t.index] = Left::kLoop;
            if (left[t.index] == Left::kLoop) continue;
            ++t.round;
            t.carried = 3 * t.carried + t.index;
            any = true;
        }
    }
    for (Thread& t : threads) t.vars[0] += k.carries ? t.carried : 0;
    line(k.after, none);
    for (const Thread& t : threads) out.insert(out.end(), t.vars, t.vars + kVars);
    return out;
}

// --- The same kernel as SPIR-V, in the shape the translator gives it ---

struct Writer {
    std::vector<uint32_t> decls, code, vars;
    uint32_t bound = 1;
    uint32_t v = 0, fn_type = 0, u = 0, b = 0, v3 = 0, v4 = 0, p_in3 = 0, p_in = 0, p_fn = 0, p_wg = 0, p_wga = 0, p_sb = 0, p_out = 0;
    uint32_t group_id = 0, number = 0, count = 0, lane = 0, slots = 0, buffer = 0, main = 0, sizes[3] = {}, size = 0, place = 0, global = 0;
    uint32_t var[kVars] = {}, round = 0, turn = 0;
    std::map<uint32_t, uint32_t> numbers;
    std::vector<uint32_t> values, own_slots;  // ids of values; of pointers to the thread's slot
    uint32_t block = 0, index = 0;
    uint32_t loop_merge = 0, loop_again = 0;
    uint32_t slot = 0;                        // a pointer made in the loop, or 0

    uint32_t id() { return bound++; }
    static void put(std::vector<uint32_t>& w, uint32_t op, std::initializer_list<uint32_t> o) { loops::put(w, op, o); }
    void op(uint32_t o, std::initializer_list<uint32_t> w) { put(code, o, w); }
    uint32_t val(uint32_t o, uint32_t type, std::initializer_list<uint32_t> w) {
        const uint32_t i = id();
        code.push_back(static_cast<uint32_t>(w.size() + 3) << 16 | o);
        code.push_back(type);
        code.push_back(i);
        code.insert(code.end(), w);
        return i;
    }
    uint32_t num(uint32_t n) {
        uint32_t& i = numbers[n];
        if (!i) {
            i = id();
            put(decls, 43, {u, i, n});
        }
        return i;
    }
    void label(uint32_t l) {
        op(248, {l});
        block = l;
    }
    uint32_t sum(const Sum& s) {
        const uint32_t a = val(132, u, {val(61, u, {var[s.a]}), num(s.v)});
        const uint32_t own = s.t ? val(128, u, {val(132, u, {index, num(s.t)}), num(s.c)}) : num(s.c);
        uint32_t r = val(128, u, {a, own});
        if (s.value >= 0) r = val(128, u, {r, val(132, u, {values[static_cast<size_t>(s.value)], num(s.w)})});
        return r;
    }
    uint32_t test(const Test& t) {
        const uint32_t of = t.all ? val(128, u, {val(132, u, {val(61, u, {round}), num(3)}), num(t.sum.c)}) : sum(t.sum);
        const uint32_t r = val(176, b, {val(137, u, {of, num(t.of)}), num(t.below)});
        if (t.only_before == ~0u) return r;
        return val(167, b, {r, val(176, b, {val(61, u, {round}), num(t.only_before)})});
    }
    void steps(const std::vector<Step>& all) {
        for (const Step& s : all) step(s);
    }
    void step(const Step& s) {
        switch (s.what) {
        case Do::kSet: op(62, {var[s.dst], sum(s.sum)}); break;
        case Do::kLet: values[s.dst] = sum(s.sum); break;
        case Do::kLetEither: {
            const uint32_t yes = id(), no = id(), end = id();
            uint32_t other = 0, other_block = 0;
            const uint32_t c = test(s.test);
            if (!s.has_no) {
                other = sum(s.other);
                other_block = block;
            }
            op(247, {end, 0});
            op(250, {c, yes, s.has_no ? no : end});
            label(yes);
            const uint32_t one = sum(s.sum), one_block = block;
            op(249, {end});
            if (s.has_no) {
                label(no);
                other = sum(s.other);
                other_block = block;
                op(249, {end});
            }
            label(end);
            values[s.dst] = val(245, u, {one, one_block, other, other_block});
            break;
        }
        case Do::kLetSlot: slot = val(65, p_wg, {slots, index}); break;
        case Do::kWrite: op(62, {s.by_slot && slot ? slot : val(65, p_wg, {slots, index}), sum(s.sum)}); break;
        case Do::kRead: {
            const uint32_t at = val(137, u, {val(128, u, {index, num(s.far)}), threads()});
            op(62, {var[s.dst], val(61, u, {val(65, p_wg, {slots, at})})});
            break;
        }
        case Do::kChoose: {
            const uint32_t yes = id(), no = id(), end = id();
            const uint32_t c = test(s.test);
            op(247, {end, 0});
            op(250, {c, yes, s.has_no ? no : end});
            label(yes);
            steps(s.yes);
            op(249, {end});
            if (s.has_no) {
                label(no);
                steps(s.no);
                op(249, {end});
            }
            label(end);
            break;
        }
        case Do::kTurns: {
            const uint32_t head = id(), body = id(), work = id(), again = id(), end = id();
            const uint32_t n = val(199, u, {index, num(3)});
            const uint32_t before = block, up = id();
            uint32_t j = 0;
            if (!s.phi) op(62, {turn, num(0)});
            op(249, {head});
            label(head);
            if (s.phi) j = val(245, u, {num(0), before, up, again});
            op(246, {end, again, 0});
            op(249, {body});
            label(body);
            if (!s.phi) j = val(61, u, {turn});
            op(250, {val(176, b, {j, n}), work, end});
            label(work);
            op(62, {var[s.dst], sum(s.sum)});
            if (!s.phi) op(62, {turn, val(128, u, {j, num(1)})});
            op(249, {again});
            label(again);
            if (s.phi) op(128, {u, up, j, num(1)});
            op(249, {head});
            label(end);
            break;
        }
        case Do::kLeave: {
            const uint32_t to = s.goes_round ? loop_again : loop_merge, next = id();
            const uint32_t c = test(s.test);
            // The number of the round goes up when a thread comes round, whichever way.
            if (s.way == Way::kInChoice) {
                const uint32_t yes = id();
                op(247, {next, 0});
                op(250, {c, yes, next});
                label(yes);
                steps(s.yes);
                if (s.goes_round) count_round();
                op(249, {to});
            } else {
                if (s.goes_round) {  // by a choice of values: this block has no side to do it in
                    const uint32_t r = val(61, u, {round});
                    op(62, {round, val(169, u, {c, val(128, u, {r, num(1)}), r})});
                }
                op(250, {c, to, next});
            }
            label(next);
            break;
        }
        case Do::kBarrier: op(224, {num(2), num(2), num(264)}); break;
        case Do::kAsk:
            values[s.dst] = val(81, u, {val(339, v4, {num(3), test(s.test)}), 0});
            break;
        }
    }
    uint32_t threads() { return num(threads_number); }
    void count_round() { op(62, {round, val(128, u, {val(61, u, {round}), num(1)})}); }

    uint32_t threads_number = 0;
    std::vector<uint32_t> kernel(const Kernel& k) {
        threads_number = k.threads;
        v = id(), fn_type = id(), u = id(), b = id(), v3 = id(), v4 = id(), p_in3 = id(), p_in = id(), p_fn = id(), p_wg = id(), p_wga = id();
        const uint32_t arr = id(), run = id(), st = id();
        p_sb = id(), p_out = id(), group_id = id(), number = id(), count = id(), lane = id(), slots = id(), buffer = id(), main = id();
        for (uint32_t& s : sizes) s = id();
        size = id();
        place = id(), global = id();
        const uint32_t many = id();
        put(decls, 19, {v});
        put(decls, 33, {fn_type, v});
        put(decls, 21, {u, 32, 0});
        put(decls, 20, {b});
        put(decls, 23, {v3, u, 3});
        put(decls, 23, {v4, u, 4});
        put(decls, 32, {p_in3, 1, v3});
        put(decls, 32, {p_in, 1, u});
        put(decls, 32, {p_fn, 7, u});
        put(decls, 32, {p_wg, 4, u});
        put(decls, 43, {u, many, kSlots});
        put(decls, 28, {arr, u, many});
        put(decls, 32, {p_wga, 4, arr});
        put(decls, 29, {run, u});
        put(decls, 30, {st, run});
        put(decls, 32, {p_sb, 12, st});
        put(decls, 32, {p_out, 12, u});
        const uint32_t dims[3] = {k.threads / k.rows, k.rows, 1};
        for (int i = 0; i < 3; ++i) put(decls, k.size_by_constants ? 50 : 43, {u, sizes[i], dims[i]});
        if (k.size_by_constants) put(decls, 51, {v3, size, sizes[0], sizes[1], sizes[2]});
        put(decls, 59, {p_in3, group_id, 1});
        put(decls, 59, {p_in, number, 1});
        put(decls, 59, {p_in3, count, 1});
        put(decls, 59, {p_in, lane, 1});
        put(decls, 59, {p_in3, place, 1});
        put(decls, 59, {p_in3, global, 1});
        put(decls, 59, {p_wga, slots, 4});
        put(decls, 59, {p_sb, buffer, 12});
        values.assign(k.values, 0);

        const uint32_t start = id();
        const auto local = [&] {
            const uint32_t i = id();
            put(vars, 59, {p_fn, i, 7});
            return i;
        };
        for (uint32_t& x : var) x = local();
        round = local();
        turn = local();
        label(start);
        // A group outside of the dispatch goes at once, as in every translated kernel.
        const uint32_t out_of = id(), in = id();
        const uint32_t g = val(81, u, {val(61, v3, {group_id}), 0}), n = val(81, u, {val(61, v3, {count}), 0});
        if (k.number_from == 29) {
            index = val(61, u, {number});
        } else {  // its place in the row, and in the column
            const uint32_t at = val(61, v3, {k.number_from == 27 ? place : global});
            const uint32_t x = val(137, u, {val(81, u, {at, 0}), num(dims[0])}), y = val(137, u, {val(81, u, {at, 1}), num(k.rows)});
            index = val(128, u, {val(132, u, {y, num(dims[0])}), x});
        }
        const uint32_t outside = val(174, b, {g, n});
        op(247, {in, 0});
        op(250, {outside, out_of, in});
        label(out_of);
        op(253, {});
        label(in);
        for (uint32_t x : var) op(62, {x, num(0)});
        op(62, {round, num(0)});
        steps(k.before);
        const uint32_t head = id(), body = id(), carried_on = id(), before_loop = block;
        uint32_t carried = 0;
        loop_merge = id(), loop_again = id();
        op(249, {head});
        label(head);
        if (k.carries) carried = val(245, u, {index, before_loop, carried_on, loop_again});
        op(246, {loop_merge, loop_again, 0});
        op(249, {body});
        label(body);
        steps(k.body);
        const uint32_t c = k.end == End::kAlways ? 0 : test(k.stays);
        if (k.end == End::kChoice) {
            const uint32_t yes = id(), no = id(), never = id();
            op(247, {never, 0});
            op(250, {c, yes, no});
            label(yes);
            count_round();
            op(249, {loop_again});
            label(no);
            op(249, {loop_merge});
            label(never);
            op(255, {});
        } else {
            count_round();
            if (k.end == End::kPlain) op(250, {c, loop_again, loop_merge});
            else op(249, {loop_again});
        }
        label(loop_again);
        if (k.carries) op(128, {u, carried_on, val(132, u, {carried, num(3)}), index});
        op(249, {head});
        label(loop_merge);
        slot = 0;
        if (k.carries) op(62, {var[0], val(128, u, {val(61, u, {var[0]}), carried})});
        steps(k.after);
        for (uint32_t i = 0; i < kVars; ++i) {
            const uint32_t at = val(128, u, {val(132, u, {index, num(kVars)}), num(i)});
            op(62, {val(65, p_out, {buffer, num(0), at}), val(61, u, {var[i]})});
        }
        op(253, {});

        std::vector<uint32_t> w{0x07230203u, 0x00010500u, 0, 0, 0};
        put(w, 17, {1});
        put(w, 17, {61});
        put(w, 17, {64});
        put(w, 14, {0, 1});
        put(w, 15, {5, main, 0x6e69616du, 0, group_id, number, count, lane, place, global, slots, buffer});
        put(w, 16, {main, 17, dims[0], dims[1], 1});
        if (k.size_by_constants) {
            for (uint32_t i = 0; i < 3; ++i) put(w, 71, {sizes[i], 1, i});
            put(w, 71, {size, 11, 25});
        }
        put(w, 71, {group_id, 11, 26});
        put(w, 71, {number, 11, 29});
        put(w, 71, {count, 11, 24});
        put(w, 71, {lane, 11, 41});
        put(w, 71, {place, 11, 27});
        put(w, 71, {global, 11, 28});
        put(w, 71, {index, 0});  // something said of a value
        put(w, 71, {run, 6, 4});
        put(w, 71, {st, 2});
        put(w, 72, {st, 0, 35, 0});
        put(w, 71, {buffer, 34, 0});
        put(w, 71, {buffer, 33, 0});
        w.insert(w.end(), decls.begin(), decls.end());
        put(w, 54, {v, main, 0, fn_type});
        w.insert(w.end(), code.begin(), code.begin() + 2);
        w.insert(w.end(), vars.begin(), vars.end());
        w.insert(w.end(), code.begin() + 2, code.end());
        put(w, 56, {});
        w[3] = bound;
        return w;
    }
};

// --- A group of threads that runs SPIR-V ---

struct Run {
    std::string wrong;              // empty: it ended
    std::vector<uint32_t> out;
    uint32_t barriers = 0;
};
// `threads` run, in rows of the length the module says; `of_kernel`: the threads the kernel counts, when they are more.
Run run(const std::vector<uint32_t>& w, uint32_t threads, Rng& rnd, uint32_t of_kernel = 0) {
    using V = std::vector<uint32_t>;  // a value; a pointer: the variable and the place in it
    struct Pointer {
        uint32_t what = 0, at = 0;
    };
    struct T {
        size_t pc = 0;
        uint32_t block = 0, came_from = 0;
        std::unordered_map<uint32_t, V> v;
        std::unordered_map<uint32_t, uint32_t> locals;
        size_t waits = 0;
        bool done = false;
    };
    Run r;
    r.out.assign((of_kernel ? of_kernel : threads) * kVars, 0xdeadu);
    uint32_t row = threads;
    std::unordered_map<uint32_t, V> constants, shared;
    std::unordered_map<uint32_t, uint32_t> what_is, place;  // built-ins; storage classes of variables
    std::unordered_map<uint32_t, size_t> labels;
    size_t begin = 0;
    for (size_t i = 5; i < w.size(); i += w[i] >> 16) {
        const uint32_t op = w[i] & 0xffffu;
        if (!(w[i] >> 16)) {
            r.wrong = "cut";
            return r;
        }
        if (op == 71 && w[i + 2] == 11) what_is[w[i + 1]] = w[i + 3];
        if (op == 16) row = w[i + 3];
        if (op == 43 || op == 50) constants[w[i + 2]] = {w[i + 3]};
        if (op == 41) constants[w[i + 2]] = {1};
        if (op == 42) constants[w[i + 2]] = {0};
        if (op == 52) constants[w[i + 2]] = {constants[w[i + 4]].at(0) * constants[w[i + 5]].at(0)};
        if (op == 59) {
            place[w[i + 2]] = w[i + 3];
            if (w[i + 3] == 4) {
                V& m = shared[w[i + 2]];
                m.resize(kSlots);
                for (uint32_t& x : m) x = rnd(1u << 20) * 4097u;  // nobody clears it
            }
        }
        if (op == 248) {
            labels[w[i + 1]] = i;
            if (!begin) begin = i;
        }
    }
    std::vector<T> ts(threads);
    for (T& t : ts) t.pc = begin;
    uint64_t steps = 0;
    uint32_t done = 0, waiting = 0;
    while (done < threads) {
        const uint32_t who = rnd(threads);
        T& t = ts[who];
        if (t.done || t.waits) continue;
        for (uint32_t n = 1 + rnd(24); n && !t.done && !t.waits; --n) {
            if (++steps > 40'000'000) {
                r.wrong = "it does not end";
                return r;
            }
            const size_t i = t.pc;
            const uint32_t op = w[i] & 0xffffu;
            t.pc = i + (w[i] >> 16);
            const auto val = [&](uint32_t id) -> const V& {
                if (const auto it = constants.find(id); it != constants.end()) return it->second;
                const auto it = t.v.find(id);
                if (it == t.v.end()) {
                    r.wrong = "a value nobody made";
                    static const V none(4, 0);
                    return none;
                }
                return it->second;
            };
            const auto a = [&](size_t k) { return val(w[i + k])[0]; };
            const auto set = [&](uint32_t x) { t.v[w[i + 2]] = {x}; };
            const auto pointer = [&](uint32_t id) -> Pointer {
                if (place.count(id)) return {id, 0};
                const V& p = val(id);
                return {p[0], p.size() > 1 ? p[1] : 0};
            };
            const auto cell = [&](uint32_t id) -> uint32_t* {
                const Pointer p = pointer(id);
                if (place[p.what] == 7) return &t.locals[p.what];
                if (place[p.what] == 4 && p.at < kSlots) return &shared[p.what][p.at];
                if (place[p.what] == 12 && p.at < r.out.size()) return &r.out[p.at];
                r.wrong = "a pointer to nowhere";
                static uint32_t none;
                return &none;
            };
            const auto go = [&](uint32_t to) {
                t.came_from = t.block;
                t.pc = labels.at(to);
            };
            switch (op) {
            case 248: t.block = w[i + 1]; break;
            case 59: case 246: case 247: break;
            case 61: {
                const auto b = what_is.find(w[i + 3]);
                if (b == what_is.end()) set(*cell(w[i + 3]));
                else if (b->second == 26) t.v[w[i + 2]] = {2, 1, 0};
                else if (b->second == 24) t.v[w[i + 2]] = {3, 2, 1};
                else if (b->second == 27) t.v[w[i + 2]] = {who % row, who / row, 0};
                else if (b->second == 28) t.v[w[i + 2]] = {2 * row + who % row, threads / row + who / row, 0};
                else if (b->second == 29) set(who);
                else r.wrong = "a number of a subgroup";
                break;
            }
            case 62: *cell(w[i + 1]) = val(w[i + 2])[0]; break;
            case 65: t.v[w[i + 2]] = {w[i + 3], val(w[i + (w[i] >> 16) - 1])[0]}; break;
            case 80: {
                V all;
                for (size_t k = 3; k < (w[i] >> 16); ++k) all.push_back(a(k));
                t.v[w[i + 2]] = all;
                break;
            }
            case 81: set(val(w[i + 3]).at(w[i + 4])); break;
            case 82: {  // a value put into a vector
                V x = val(w[i + 4]);
                x.at(w[i + 5]) = a(3);
                t.v[w[i + 2]] = x;
                break;
            }
            case 83: { const V x = val(w[i + 3]); t.v[w[i + 2]] = x; break; }
            case 128: set(a(3) + a(4)); break;
            case 130: set(a(3) - a(4)); break;
            case 132: set(a(3) * a(4)); break;
            case 137: set(a(4) ? a(3) % a(4) : 0); break;
            case 165: set(a(3) != a(4)); break;
            case 167: set(a(3) && a(4)); break;
            case 168: set(!a(3)); break;
            case 169: { const V x = a(3) ? val(w[i + 4]) : val(w[i + 5]); t.v[w[i + 2]] = x; break; }
            case 170: set(a(3) == a(4)); break;
            case 174: set(a(3) >= a(4)); break;
            case 176: set(a(3) < a(4)); break;
            case 194: set(a(3) >> (a(4) & 31)); break;
            case 196: set(a(3) << (a(4) & 31)); break;
            case 199: set(a(3) & a(4)); break;
            case 200: set(~a(3)); break;
            case 224: t.waits = i; break;
            case 228: *cell(w[i + 1]) = a(4); break;
            case 234: case 240: case 241: {
                uint32_t* c = cell(w[i + 3]);
                const uint32_t old = *c, x = a(6);
                *c = op == 234 ? old + x : op == 240 ? old & x : old | x;
                set(old);
                break;
            }
            case 245: {
                bool found = false;
                for (size_t k = 3; k + 1 < (w[i] >> 16); k += 2) {
                    if (w[i + k + 1] != t.came_from) continue;
                    const V x = val(w[i + k]);
                    t.v[w[i + 2]] = x;
                    found = true;
                }
                if (!found) r.wrong = "a phi that does not know the block";
                break;
            }
            case 249: go(w[i + 1]); break;
            case 250: go(a(1) ? w[i + 2] : w[i + 3]); break;
            case 251: {
                uint32_t to = w[i + 2];
                for (size_t k = 3; k + 1 < (w[i] >> 16); k += 2) {
                    if (w[i + k] == a(1)) to = w[i + k + 1];
                }
                go(to);
                break;
            }
            case 253: t.done = true; break;
            default: r.wrong = "instruction " + std::to_string(op); break;
            }
            if (!r.wrong.empty()) return r;
        }
        done += t.done;
        waiting += t.waits != 0;
        if (waiting && done) {
            r.wrong = "fault 0x55: a thread has returned, another waits";
            return r;
        }
        if (waiting < threads) continue;
        for (const T& x : ts) {
            if (x.waits != ts[0].waits) r.wrong = "fault 0x55: the threads wait at different barriers";
        }
        if (!r.wrong.empty()) return r;
        for (T& x : ts) x.waits = 0;
        waiting = 0;
        ++r.barriers;
    }
    return r;
}

// --- Kernels at random ---

Kernel random_kernel(Rng& rnd, bool ask) {
    Kernel k;
    constexpr uint32_t sizes[] = {32, 64, 48, 8, 40, 1};
    k.threads = sizes[rnd(rnd(8) ? 5 : 6)];
    k.size_by_constants = rnd(4) != 0;
    std::vector<int> known;       // values made so far
    const auto sum = [&](bool with_thread = true) {
        Sum s;
        s.c = rnd(1000);
        s.v = rnd(8) + 1;
        s.a = rnd(kVars);
        s.t = with_thread ? rnd(7) : 0;
        if (!known.empty() && rnd(2)) {
            s.value = known[rnd(static_cast<uint32_t>(known.size()))];
            s.w = rnd(5) + 1;
        }
        return s;
    };
    const auto test = [&] {
        Test t;
        t.sum = sum();
        t.of = rnd(5) + 2;
        t.below = rnd(t.of) + 1;
        return t;
    };
    const auto simple = [&](bool reads) {
        Step s;
        s.dst = rnd(kVars);
        s.sum = sum();
        s.what = reads ? Do::kRead : Do::kWrite;
        s.far = rnd(kSlots);
        if (rnd(2)) s.what = Do::kSet;
        return s;
    };
    const auto barrier = [] {
        Step s;
        s.what = Do::kBarrier;
        return s;
    };
    Step first;
    first.what = Do::kWrite;  // each slot has something in it before anyone reads
    first.sum = sum();
    k.before = {first, barrier()};
    std::vector<int> safe;    // values made before the first way out: known behind the loop
    bool may_have_left = false, slot = false;
    const uint32_t parts = 2 + rnd(3);
    for (uint32_t p = 0; p < parts; ++p) {
        // Between two barriers threads either write their own slot or read those of others.
        const bool reads = rnd(2);
        for (uint32_t n = rnd(5); n; --n) {
            Step s = simple(reads);
            const uint32_t what = rnd(12);
            if (what == 0) {
                s.what = Do::kLet;
                s.dst = k.values++;
            } else if (what == 1) {
                s.what = Do::kLetEither;
                s.test = test();
                s.other = sum();
                s.has_no = rnd(2);
                s.dst = k.values++;
            } else if (what == 2) {
                s.what = Do::kLetSlot;
                slot = true;
            } else if (what == 3 || what == 4) {
                s.what = Do::kChoose;
                s.test = test();
                s.yes = {simple(reads), simple(reads)};
                s.has_no = rnd(2);
                if (s.has_no) s.no = {simple(reads)};
            } else if (what == 5) {
                s.what = Do::kTurns;
            } else if (what == 6 || what == 7) {
                s.what = Do::kLeave;
                s.test = test();
                s.goes_round = rnd(2);
                s.way = rnd(2) ? Way::kInChoice : Way::kPlain;
                if (s.goes_round) s.test.only_before = 4;
                if (s.way == Way::kInChoice && rnd(2)) s.yes = {simple(reads)};
                may_have_left = true;
            } else if (what <= 9 && ask) {
                s.what = Do::kAsk;
                s.test = test();
                s.dst = k.values++;
            }
            if (s.what == Do::kWrite) s.by_slot = slot;
            const bool made = s.what == Do::kLet || s.what == Do::kLetEither || s.what == Do::kAsk;
            const int value = static_cast<int>(s.dst);
            k.body.push_back(std::move(s));
            if (made) {
                known.push_back(value);
                if (!may_have_left) safe.push_back(value);
            }
        }
        if (p + 1 < parts) k.body.push_back(barrier());
    }
    k.end = rnd(2) ? End::kChoice : End::kPlain;
    k.stays = test();
    k.stays.only_before = 5;
    if (rnd(5) == 0) {  // a loop without a check at its end: a way out in the middle, which every thread takes in time
        Step s;
        s.what = Do::kLeave;
        s.test.sum.t = rnd(3) + 1;
        s.test.of = 5;
        s.test.below = 5;
        s.way = rnd(2) ? Way::kInChoice : Way::kPlain;
        k.body.insert(k.body.begin(), s);
        k.end = End::kAlways;  // leave_late() says in which round
        safe.clear();
    }
    known = safe;
    const bool reads = rnd(2);
    k.after = {barrier(), simple(reads), simple(reads)};
    return k;
}

// A loop without an end check leaves in the middle, thread t in round t * c % 5: var 0 counts the rounds.
void leave_late(Kernel& k) {
    if (k.end != End::kAlways) return;
    Step count;
    count.what = Do::kSet;
    count.dst = 0;
    count.sum = {1, 1, 0, 0, 0, -1};
    std::vector<Step> body;
    Step out = k.body.front();
    const uint32_t c = out.test.sum.t;
    out.test.sum = {c, 1, 0, c, 0, -1};
    out.test.of = 5;
    out.test.below = 1;
    body.push_back(out);
    body.push_back(count);
    for (size_t i = 1; i < k.body.size(); ++i) {
        Step s = k.body[i];
        const auto spare = [](Step& x) {  // nobody else touches the counter
            if ((x.what == Do::kSet || x.what == Do::kRead || x.what == Do::kTurns) && x.dst == 0) x.dst = 1;
        };
        spare(s);
        for (Step& x : s.yes) spare(x);
        for (Step& x : s.no) spare(x);
        if (s.what == Do::kLeave && s.goes_round) s.goes_round = false;
        body.push_back(std::move(s));
    }
    k.body = std::move(body);
}

bool valid_words(const std::vector<uint32_t>& w) {
    size_t i = 5;
    while (i < w.size() && (w[i] >> 16)) i += w[i] >> 16;
    return i == w.size();
}
uint32_t count_op(const std::vector<uint32_t>& w, uint32_t op) {
    uint32_t n = 0;
    for (size_t i = 5; i < w.size() && (w[i] >> 16); i += w[i] >> 16) n += (w[i] & 0xffffu) == op;
    return n;
}

void random_kernels(uint32_t rounds, const char* folder) {
    uint32_t held = 0, asked = 0, faults = 0, together = 0;
    std::map<std::string, uint32_t> refused;
    for (uint32_t n = 0; n < rounds && g_failed < 20; ++n) {
        Rng rnd{n * 7919u + 17u};
        const bool ask = n % 3 == 0;
        Kernel k = random_kernel(rnd, ask);
        leave_late(k);
        const std::vector<uint32_t> before = Writer{}.kernel(k);
        std::vector<uint32_t> w = before;
        const Held h = hold_loops(w, 16);
        if (folder) {
            for (const std::vector<uint32_t>* x : {&before, static_cast<const std::vector<uint32_t>*>(&w)}) {
                std::ofstream(std::string(folder) + "/" + std::to_string(n) + (x == &w ? "_after.spv" : "_before.spv"), std::ios::binary)
                    .write(reinterpret_cast<const char*>(x->data()), static_cast<std::streamsize>(x->size() * 4));
            }
        }
        if (h.why_not) {
            ++refused[h.why_not];
            check(w == before && !h.changed(), "a refused kernel stays as it is", n);
            continue;
        }
        if (h.held) ++held;
        if (h.ballots) ++asked;
        together += h.loops != h.held;
        check(valid_words(w) && count_op(w, 339) == 0, "whole, and no question to a subgroup is left", n);
        if (count_op(before, 339) == 0) {
            const Run was = run(before, k.threads, rnd);
            faults += !was.wrong.empty();
            check(was.wrong.empty() || was.wrong.rfind("fault", 0) == 0, was.wrong.c_str(), n);
        }
        const std::vector<uint32_t> meant = mean(k);
        for (int again = 0; again < 2; ++again) {
            const Run now = run(w, k.threads, rnd);
            if (!check(now.wrong.empty(), now.wrong.c_str(), n)) break;
            if (!check(now.out == meant, "every thread has what the kernel means", n)) break;
        }
        std::vector<uint32_t> twice = w;
        check(!hold_loops(twice, 16).ballots && count_op(twice, 339) == 0, "no question a second time", n);
    }
    std::printf("%u kernels: %u loops held, %u with questions, %u the threads leave together, %u stopped a Mali before\n", rounds, held,
                asked, together, faults);
    for (const auto& [why, n] : refused) std::printf("  %u left alone: %s\n", n, why.c_str());
    check(held > rounds / 2 && asked > rounds / 8 && faults > rounds / 8, "most of them are of the kind this is for");
}

// The kernel this is for: for (i = thread; i < count; i += 32), with a question in each round.
Kernel stream(uint32_t threads, uint32_t count) {
    Kernel k;
    k.threads = threads;
    Step s;
    const auto barrier = [&k](std::vector<Step>& to) {
        Step b;
        b.what = Do::kBarrier;
        to.push_back(b);
    };
    s.what = Do::kWrite;
    k.before.push_back(s);
    barrier(k.before);
    s.what = Do::kAsk;
    s.dst = k.values++;
    s.test.sum = {0, 1, 1, 1, 0, -1};
    s.test.of = 3;
    s.test.below = 1;
    k.body.push_back(s);
    s = Step{};
    s.what = Do::kWrite;
    s.sum = {1, 1, 2, 3, 5, 0};
    k.body.push_back(s);
    barrier(k.body);
    s = Step{};
    s.what = Do::kRead;
    s.dst = 2;
    s.far = 1;
    k.body.push_back(s);
    s = Step{};
    s.what = Do::kSet;
    s.dst = 1;
    s.sum = {threads, 1, 1, 0, 0, -1};  // var 1 = i - thread
    k.body.push_back(s);
    barrier(k.body);
    k.end = End::kPlain;
    k.stays.sum = {0, 1, 1, 1, 0, -1};  // i % huge < count
    k.stays.of = 1u << 20;
    k.stays.below = count;
    return k;
}

void the_stream() {
    for (const uint32_t count : {1u, 31u, 32u, 33u, 40u, 64u, 200u}) {
        const Kernel k = stream(32, count);
        std::vector<uint32_t> w = Writer{}.kernel(k);
        const Held h = hold_loops(w, 16);
        check(h.loops == 1 && h.held == 1 && h.ballots == 1 && !h.why_not, "the loop is held, the question goes through group memory", count);
        Rng rnd{count};
        const Run now = run(w, 32, rnd);
        check(now.wrong.empty(), now.wrong.c_str(), count);
        check(now.out == mean(k), "count", count);
        // Two barriers and two for the question in a round, one at its end, and the one in front.
        check(now.barriers == 1 + 5 * ((count + 31) / 32), "all threads stay for as many rounds as the slowest", now.barriers);
    }
    // Where 32 threads run together the driver is asked, and only the loop changes.
    std::vector<uint32_t> w = Writer{}.kernel(stream(32, 40));
    const Held h = hold_loops(w, 0);
    check(h.held == 1 && h.ballots == 0 && count_op(w, 339) == 1, "without a number of lanes the question stays");
}

// Groups of `parts` times the threads the device takes. All threads leave the loop together.
Kernel random_large(Rng& rnd, uint32_t parts) {
    Kernel k = random_kernel(rnd, false);
    if (k.end == End::kAlways) {
        k.body.erase(k.body.begin());
        k.end = End::kChoice;
    }
    constexpr uint32_t sizes[] = {8, 16, 32, 20};
    k.threads = parts * sizes[rnd(4)];
    k.rows = rnd(3) ? 1 : 4;
    k.number_from = 27 + rnd(3);
    k.carries = rnd(2);
    const auto same_for_all = [&rnd](Test& t) {
        t.all = true;
        t.sum = {rnd(100), 0, 0, 0, 0, -1};
    };
    same_for_all(k.stays);
    for (Step& s : k.body) {
        if (s.what == Do::kLeave) same_for_all(s.test);
        if (s.what == Do::kTurns) s.phi = rnd(2);
        // A choice they all take, with a barrier on one side.
        if (s.what == Do::kChoose && rnd(3) == 0) {
            same_for_all(s.test);
            Step barrier;
            barrier.what = Do::kBarrier;
            s.yes.insert(s.yes.begin() + 1, barrier);
        }
    }
    Step barrier;  // a thread that has come round waits before it writes: others may still read
    barrier.what = Do::kBarrier;
    k.body.insert(k.body.begin(), barrier);
    return k;
}

void joined(uint32_t rounds, const char* folder) {
    uint32_t regions = 0, barriers = 0, rows = 0;
    for (uint32_t n = 0; n < rounds && g_failed < 20; ++n) {
        Rng rnd{n * 6971u + 5u};
        const uint32_t parts = 2 + n % 3;
        const Kernel k = random_large(rnd, parts);
        const std::vector<uint32_t> before = Writer{}.kernel(k);
        std::vector<uint32_t> w = before;
        const Joined j = join_threads(w, k.threads / k.rows, k.rows, 1, k.threads / k.rows % parts ? 1 : parts);
        if (k.threads / k.rows % parts) {
            check(j.why_not && w == before, "a row that cannot be divided", n);
            continue;
        }
        if (!check(!j.why_not, j.why_not ? j.why_not : "", n)) continue;
        if (folder) {
            std::ofstream(std::string(folder) + "/" + std::to_string(n) + "_joined.spv", std::ios::binary)
                .write(reinterpret_cast<const char*>(w.data()), static_cast<std::streamsize>(w.size() * 4));
        }
        check(valid_words(w) && count_op(w, 224) == count_op(before, 224), "whole, and with the same barriers", n);
        check(count_op(w, 71) == count_op(before, 71) - (k.size_by_constants ? 1 : 0) + parts - 1, "what was said of a value is said of all", n);
        regions += j.regions, barriers += j.barriers, rows += k.rows > 1;
        const std::vector<uint32_t> meant = mean(k);
        const Run was = run(before, k.threads, rnd);
        check(was.wrong.empty() && was.out == meant, was.wrong.c_str(), n);
        for (int again = 0; again < 2; ++again) {
            const Run now = run(w, k.threads / parts, rnd, k.threads);
            if (!check(now.wrong.empty(), now.wrong.c_str(), n)) break;
            if (!check(now.out == meant && now.barriers == was.barriers, "each of the threads joined has what the kernel means", n)) break;
        }
    }
    std::printf("%u large groups: %u regions, %u barriers, %u of several rows\n", rounds, regions, barriers, rows);
    check(regions > rounds && barriers > rounds && rows > rounds / 8, "they have what there is to do");
}

void not_joined() {
    const auto stays = [](const Kernel& k, const char* what, const char* why) {
        const std::vector<uint32_t> before = Writer{}.kernel(k);
        std::vector<uint32_t> w = before;
        const Joined j = join_threads(w, k.threads, 1, 1, 2);
        if (!j.why_not || std::strcmp(j.why_not, why)) std::printf("  %s\n", j.why_not ? j.why_not : "-");
        check(j.why_not && !std::strcmp(j.why_not, why) && w == before, what);
    };
    Kernel late = stream(64, 100);
    stays(late, "a question to a SIMD-group", "it uses SIMD-group operations");
    late.body.erase(late.body.begin());
    late.values = 0;
    for (Step& s : late.body) s.sum.value = -1;
    stays(late, "threads that leave one after another", "its threads may come to different barriers");
    Rng rnd{77};
    Kernel some = random_large(rnd, 2);
    some.rows = 1;
    Step choice, barrier;
    barrier.what = Do::kBarrier;
    choice.what = Do::kChoose;
    choice.test.sum.t = 1;
    choice.yes = {barrier};
    some.after.push_back(choice);
    stays(some, "a barrier only some come to", "its threads may come to different barriers");
    some.after.pop_back();
    const std::vector<uint32_t> whole = Writer{}.kernel(some);
    std::vector<uint32_t> w = whole;
    check(join_threads(w, some.threads, 1, 1, 5).why_not && join_threads(w, some.threads + 1, 1, 1, 2).why_not && w == whole, "nonsense in, nothing done");
    for (size_t n = 0; n < whole.size(); n += 1 + n / 40) {
        std::vector<uint32_t> cut(whole.begin(), whole.begin() + static_cast<ptrdiff_t>(n));
        const std::vector<uint32_t> was = cut;
        check(join_threads(cut, some.threads, 1, 1, 2).why_not && cut == was, "a cut module is not joined", static_cast<uint32_t>(n));
    }
}

// What is left as it is.
void left_alone() {
    const auto same = [](const Kernel& k, const char* what, const char* why) {
        const std::vector<uint32_t> before = Writer{}.kernel(k);
        std::vector<uint32_t> w = before;
        const Held h = hold_loops(w, 16);
        const bool right = why ? h.why_not && !std::strcmp(h.why_not, why) : !h.why_not && h.loops == h.together;
        if (!right) std::printf("  loops %u together %u held %u: %s\n", h.loops, h.together, h.held, h.why_not ? h.why_not : "-");
        check(right && w == before && !h.changed(), what);
    };
    Kernel k = stream(32, 40);
    k.body.erase(k.body.begin());
    k.values = 0;
    for (Step& s : k.body) s.sum.value = -1;
    Kernel even = k;
    even.stays.sum.t = 0;  // the same i for all
    same(even, "all threads leave together: not a word changes", nullptr);
    Step quiet;
    Kernel none = k;
    for (std::vector<Step>* part : {&none.before, &none.body}) {
        for (Step& s : *part) s = s.what == Do::kBarrier ? quiet : s;
    }
    std::vector<uint32_t> w = Writer{}.kernel(none);
    const std::vector<uint32_t> before = w;
    const Held h = hold_loops(w, 16);
    check(h.loops == 0 && !h.changed() && w == before, "no barrier: nothing to do");

    Kernel inside = k;
    Step choice;
    choice.what = Do::kChoose;
    choice.test.sum.t = 1;
    Step b;
    b.what = Do::kBarrier;
    choice.yes = {b};
    inside.body.push_back(choice);
    same(inside, "a barrier only some come to within the loop", "a barrier in a choice or in a loop within it");
    Kernel behind = even;
    behind.after.push_back(choice);
    same(behind, "a barrier only some come to behind the loop", "a barrier outside of its loops that not every thread comes to");

    // A question only some of the threads ask: it stays, and the loop is held all the same.
    Kernel some = k;
    Step ask;
    ask.what = Do::kAsk;
    ask.dst = some.values++;
    choice.yes = {ask};
    some.after.push_back(choice);
    w = Writer{}.kernel(some);
    const Held s = hold_loops(w, 16);
    check(s.held == 1 && s.ballots == 0 && !s.why_not && count_op(w, 339) == 1, "a question in a choice stays, the loop is held");

    // Cut anywhere, a module is left as it is.
    const std::vector<uint32_t> whole = Writer{}.kernel(k);
    for (size_t n = 0; n < whole.size(); n += 1 + n / 40) {
        std::vector<uint32_t> cut(whole.begin(), whole.begin() + static_cast<ptrdiff_t>(n));
        const std::vector<uint32_t> was = cut;
        check(!hold_loops(cut, 16).changed() && cut == was, "a cut module", static_cast<uint32_t>(n));
    }
}
}  // namespace

int main(int argc, char** argv) {
    if (argc == 7 && !std::strcmp(argv[1], "join")) {  // join <in.spv> <out.spv> <x> <y> <parts>: a game's kernel, by hand
        std::ifstream in(argv[2], std::ios::binary);
        const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        std::vector<uint32_t> w(bytes.size() / 4);
        std::memcpy(w.data(), bytes.data(), w.size() * 4);
        const auto n = [&](int i) { return static_cast<uint32_t>(std::atoi(argv[i])); };
        const Joined j = join_threads(w, n(4), n(5), 1, n(6));
        std::printf("%s, %u barriers, %u regions, %zu words\n", j.why_not ? j.why_not : "joined", j.barriers, j.regions, w.size());
        if (!j.why_not) std::ofstream(argv[3], std::ios::binary).write(reinterpret_cast<const char*>(w.data()), static_cast<std::streamsize>(w.size() * 4));
        return j.why_not ? 1 : 0;
    }
    if (argc == 3) {
        joined(static_cast<uint32_t>(std::atoi(argv[2])), argv[1]);
        random_kernels(static_cast<uint32_t>(std::atoi(argv[2])), argv[1]);
        return g_failed ? 1 : 0;
    }
    the_stream();
    left_alone();
    random_kernels(800, nullptr);
    joined(900, nullptr);
    not_joined();
    std::printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
