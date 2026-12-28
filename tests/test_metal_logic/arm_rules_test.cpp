// runtime/graphics/metal/metal_runtime_arm_rules.hpp: the changed module gives the same results (a small interpreter runs
// both), nothing of what Arm's compiler gets wrong is left, and a module without it stays as it was. With "<in dir> <out dir>" it
// changes every *.spv of a folder and writes the changed ones, for spirv-val.
#include "graphics/metal/metal_runtime_arm_rules.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <random>

using namespace machlator::gfx::metal::arm_rules;

namespace {
int g_failed = 0, g_checks = 0;
void check(bool ok, const std::string& what) {
    ++g_checks;
    if (ok) return;
    std::printf("FAIL %s\n", what.c_str());
    ++g_failed;
}

// 5 is GLSL.std.450; the parameters of the function (kIn ...) are its inputs, their values given to run().
constexpr uint32_t kGlsl = 5, kVoid = 10, kBool = 11, kUint = 12, kInt = 13, kFloat = 14, kHalf = 15, kUvec3 = 16, kIvec3 = 17,
                   kVec3 = 18, kFn = 19, kShort = 9, kBvec3 = 8;
constexpr uint32_t kMain = 40, kIn = 41;  // 41, 42 ... parameters
enum : uint32_t { FMin = 37, UMin, SMin, FMax, UMax, SMax, FClamp, UClamp, SClamp, NMin = 79, NMax, NClamp };

uint32_t bits_of(float f) {
    uint32_t b = 0;
    std::memcpy(&b, &f, 4);
    return b;
}
float float_of(uint32_t b) {
    float f = 0;
    std::memcpy(&f, &b, 4);
    return f;
}
float half_of(uint32_t h) {
    const int e = h >> 10 & 31;
    const float m = static_cast<float>(h & 1023);
    const float v = e ? std::ldexp(1.0f + m / 1024.0f, e - 15) : std::ldexp(m / 1024.0f, -14);
    return h & 0x8000 ? -v : v;
}

struct Module {
    std::vector<uint32_t> w{0x07230203u, 0x00010500u, 0, 1000, 0};
    uint32_t next = 200;
    void op(uint32_t code, std::vector<uint32_t> operands) {
        w.push_back(static_cast<uint32_t>((operands.size() + 1) << 16) | code);
        w.insert(w.end(), operands.begin(), operands.end());
    }
    uint32_t make(uint32_t code, uint32_t type, std::vector<uint32_t> operands) {
        operands.insert(operands.begin(), {type, next});
        op(code, std::move(operands));
        return next++;
    }
    uint32_t number(uint32_t type, uint32_t bits) { return make(43, type, {bits}); }
    uint32_t real(float f) { return number(kFloat, bits_of(f)); }
    uint32_t all(uint32_t type, std::vector<uint32_t> of) { return make(44, type, std::move(of)); }
    uint32_t ext(uint32_t what, uint32_t type, std::vector<uint32_t> of) {
        of.insert(of.begin(), {kGlsl, what});
        return make(12, type, std::move(of));
    }
    Module() {
        op(17, {1});
        op(17, {5});
        op(17, {9});
        op(17, {22});
        w.insert(w.end(), {6u << 16 | 11, kGlsl});
        const char name[16] = "GLSL.std.450";
        w.resize(w.size() + 4);
        std::memcpy(&w[w.size() - 4], name, 16);
        op(14, {0, 1});
        op(19, {kVoid});
        op(20, {kBool});
        op(21, {kUint, 32, 0});
        op(21, {kInt, 32, 1});
        op(21, {kShort, 16, 1});
        op(22, {kFloat, 32});
        op(22, {kHalf, 16});
        op(23, {kUvec3, kUint, 3});
        op(23, {kIvec3, kInt, 3});
        op(23, {kVec3, kFloat, 3});
        op(23, {kBvec3, kBool, 3});
    }
    // The function with parameters of these types.
    void begin(std::vector<uint32_t> types) {
        std::vector<uint32_t> fn{kFn, kVoid};
        fn.insert(fn.end(), types.begin(), types.end());
        op(33, fn);
        op(54, {kVoid, kMain, 0, kFn});
        for (uint32_t i = 0; i < types.size(); ++i) op(55, {types[i], kIn + i});
        op(248, {100});
    }
    void end() {
        op(253, {});
        op(56, {});
    }
};

using Value = std::vector<uint32_t>;  // bits, one word a lane

// Runs the function; gives every value it made.
std::map<uint32_t, Value> run(const std::vector<uint32_t>& w, const std::vector<Value>& in) {
    std::map<uint32_t, Value> v;
    std::map<uint32_t, uint32_t> lanes, lane_type;  // of vector types
    std::map<uint32_t, bool> is_half, is_float;
    std::map<uint32_t, size_t> labels;
    for (size_t i = 5; i < w.size(); i += w[i] >> 16) {
        const uint32_t op = w[i] & 0xffff;
        if (op == 23) lanes[w[i + 1]] = w[i + 3], lane_type[w[i + 1]] = w[i + 2];
        if (op == 22) is_float[w[i + 1]] = true, is_half[w[i + 1]] = w[i + 2] == 16;
        if (op == 43) v[w[i + 2]] = {w[i + 3]};
        if (op == 46) v[w[i + 2]] = Value(lanes.count(w[i + 1]) ? lanes[w[i + 1]] : 1, 0);
        if (op == 44) {
            Value x;
            for (uint32_t k = 3; k < w[i] >> 16; ++k) x.push_back(v.at(w[i + k])[0]);
            v[w[i + 2]] = x;
        }
        if (op == 55) v[w[i + 2]] = in.at(w[i + 2] - kIn);
        if (op == 248) labels[w[i + 1]] = i;
    }
    uint32_t block = 0, from = 0;
    size_t i = labels.at(100);
    for (int steps = 0; steps < 10000; ++steps) {
        const uint32_t op = w[i] & 0xffff, count = w[i] >> 16;
        const uint32_t type = w[i + 1];
        const auto lane_kind = [&] { return lane_type.count(type) ? lane_type[type] : type; };
        const auto number = [&](uint32_t b) { return is_half[lane_kind()] ? half_of(b) : float_of(b); };
        if (op == 253) return v;
        if (op == 247) {
            i += count;
            continue;
        }
        if (op == 248) {
            from = block;
            block = w[i + 1];
        } else if (op == 249) {
            i = labels.at(w[i + 1]);
            continue;
        } else if (op == 250) {
            i = labels.at(v.at(w[i + 1])[0] ? w[i + 2] : w[i + 3]);
            continue;
        } else if (op == 245) {
            bool found = false;
            for (uint32_t k = 3; k + 1 < count; k += 2) {
                if (w[i + k + 1] == from) v[w[i + 2]] = v.at(w[i + k]), found = true;
            }
            check(found, "a phi knows where it comes from");
        } else if (op == 80) {
            Value x;
            for (uint32_t k = 3; k < count; ++k) x.push_back(v.at(w[i + k]).at(0));
            check(x.size() == lanes.at(type), "a vector of as many lanes as its type");
            v[w[i + 2]] = x;
        } else if (op == 81) {
            v[w[i + 2]] = {v.at(w[i + 3]).at(w[i + 4])};
        } else if (op == 83 || op == 124) {
            v[w[i + 2]] = v.at(w[i + 3]);
        } else if (op == 169) {
            const Value &c = v.at(w[i + 3]), &a = v.at(w[i + 4]), &b = v.at(w[i + 5]);
            Value x(a.size());
            for (size_t l = 0; l < x.size(); ++l) x[l] = (c.size() == 1 ? c[0] : c[l]) ? a[l] : b[l];
            v[w[i + 2]] = x;
        } else if (op >= 194 && op <= 200) {
            const Value &a = v.at(w[i + 3]), &b = op == 200 ? a : v.at(w[i + 4]);
            check(a.size() == b.size(), "operands of the same size");
            Value x(a.size());
            for (size_t l = 0; l < x.size(); ++l) {
                x[l] = op == 194   ? a[l] >> b[l]
                       : op == 195 ? static_cast<uint32_t>(static_cast<int32_t>(a[l]) >> b[l])
                       : op == 196 ? a[l] << b[l]
                       : op == 197 ? a[l] | b[l]
                       : op == 198 ? a[l] ^ b[l]
                       : op == 199 ? a[l] & b[l]
                                   : ~a[l];
            }
            v[w[i + 2]] = x;
        } else if (op == 12) {
            const uint32_t what = w[i + 4];
            Value x = v.at(w[i + 5]);
            const auto at = [&](uint32_t k, size_t l) { return v.at(w[i + 5 + k])[l]; };
            for (size_t l = 0; l < x.size(); ++l) {
                const auto pick = [&](uint32_t a, uint32_t b, bool larger, uint32_t kind) {  // kind 0 float, 1 unsigned, 2 signed
                    const bool less = kind == 0 ? number(a) < number(b) : kind == 1 ? a < b
                                      : lane_kind() == kShort ? static_cast<int16_t>(a) < static_cast<int16_t>(b)
                                                              : static_cast<int32_t>(a) < static_cast<int32_t>(b);
                    return less == larger ? b : a;
                };
                const uint32_t kind = what >= NMin ? 0 : (what - FMin) % 3;
                const uint32_t family = what >= NMin ? what - NMin : (what - FMin) / 3;  // 0 min, 1 max, 2 clamp
                x[l] = family == 2 ? pick(pick(x[l], at(1, l), true, kind), at(2, l), false, kind)
                                   : pick(x[l], at(1, l), family == 1, kind);
            }
            v[w[i + 2]] = x;
        } else {
            check(false, "the interpreter knows operation " + std::to_string(op));
            return v;
        }
        i += count;
    }
    check(false, "the function ends");
    return v;
}

bool same_number(uint32_t a, uint32_t b) { return a == b || (float_of(a) == 0 && float_of(b) == 0); }

// Every value of the module as it was has its number in the changed one.
void same_results(const Module& before, const std::vector<uint32_t>& after, const std::vector<std::vector<Value>>& inputs,
                  const std::string& what) {
    bool same = true;
    for (const auto& in : inputs) {
        const auto a = run(before.w, in), b = run(after, in);
        for (const auto& [id, value] : a) {
            const auto o = b.find(id);
            same = same && o != b.end() && o->second.size() == value.size() &&
                   std::equal(value.begin(), value.end(), o->second.begin(), same_number);
        }
    }
    check(same, what + ": the same results");
}

// Vector bit operations; min / max / clamp with a constant of zero next to a choice.
uint32_t vector_bit_ops(const std::vector<uint32_t>& w) {
    std::map<uint32_t, bool> vec;
    uint32_t n = 0;
    for (size_t i = 5; i < w.size(); i += w[i] >> 16) {
        const uint32_t op = w[i] & 0xffff;
        if (op == 23) vec[w[i + 1]] = true;
        n += op >= 194 && op <= 200 && vec.count(w[i + 1]);
    }
    return n;
}
uint32_t limits(const std::vector<uint32_t>& w) {
    uint32_t n = 0;
    for (size_t i = 5; i < w.size(); i += w[i] >> 16) n += (w[i] & 0xffff) == 12;
    return n;
}
bool ids_in_bound(const std::vector<uint32_t>& w) {
    std::map<uint32_t, int> made;
    for (size_t i = 5; i < w.size(); i += w[i] >> 16) {
        const uint32_t op = w[i] & 0xffff;
        if (op == 12 || op == 43 || op == 44 || op == 46 || (op >= 80 && op <= 83) || op == 124 || op == 169 || (op >= 194 && op <= 200) || op == 245) {
            if (w[i + 2] >= w[3] || made[w[i + 2]]++) return false;
        }
    }
    return true;
}

void bit_ops() {
    std::mt19937 rng(7);
    std::vector<std::vector<Value>> inputs;
    for (int i = 0; i < 50; ++i) {
        Value a(3), b(3), s(1);
        for (uint32_t& x : a) x = static_cast<uint32_t>(rng());
        for (uint32_t& x : b) x = rng() & 31;
        s[0] = rng() & 31;
        inputs.push_back({a, b, s, {static_cast<uint32_t>(rng() & 1)}});
    }
    Module m;
    const uint32_t mask = m.number(kUint, 0x7fffffff), five = m.number(kUint, 5), masks = m.all(kUvec3, {mask, mask, mask});
    const uint32_t zeros = m.make(46, kUvec3, {});
    m.begin({kUvec3, kUvec3, kUint, kBool});
    const uint32_t a = kIn, b = kIn + 1, s = kIn + 2;
    const uint32_t joined = m.make(80, kUvec3, {s, five, s});
    const uint32_t masked = m.make(199, kUvec3, {a, masks});
    const uint32_t seen = m.make(124, kIvec3, {masked});
    m.make(195, kIvec3, {seen, joined});
    const uint32_t left = m.make(196, kUvec3, {a, joined}), right = m.make(194, kUvec3, {masked, b});
    const uint32_t either = m.make(197, kUvec3, {left, right});
    const uint32_t un = m.make(200, kUvec3, {either});
    m.make(198, kUvec3, {un, zeros});
    m.make(199, kUint, {s, mask});  // a scalar one stays
    // Over a branch: the parts of a value from the block above are there below.
    m.op(247, {102, 0});
    m.op(250, {kIn + 3, 101, 102});
    m.op(248, {101});
    const uint32_t inner = m.make(198, kUvec3, {either, joined});
    m.op(249, {102});
    m.op(248, {102});
    const uint32_t phi = m.make(245, kUvec3, {either, 100, inner, 101});
    m.make(199, kUvec3, {phi, masks});
    m.end();
    std::vector<uint32_t> w = m.w;
    check(vector_bit_ops(w) == 9, "the test's own nine");
    check(scalar_bit_ops(w) == 9 && vector_bit_ops(w) == 0, "all of them taken apart");
    check(ids_in_bound(w), "new names once each, inside the bound");
    same_results(m, w, inputs, "bit operations");
    std::vector<uint32_t> again = w;
    check(scalar_bit_ops(again) == 0 && again == w, "nothing left to do");

    Module none;
    none.begin({kUint, kUint});
    none.make(199, kUint, {kIn, kIn + 1});
    none.end();
    w = none.w;
    check(scalar_bit_ops(w) == 0 && fold_zero_limits(w) == 0 && w == none.w, "a module without them stays as it was");
}

void zero_limits() {
    std::vector<std::vector<Value>> inputs;
    for (uint32_t i = 0; i < 8; ++i) inputs.push_back({{i & 1}, {i >> 1 & 1}, {i & 1, i >> 1 & 1, i >> 2 & 1}, {bits_of(static_cast<float>(i) - 3)}});
    const std::vector<uint32_t> types{kBool, kBool, kBvec3, kFloat};
    const uint32_t c = kIn, d = kIn + 1, c3 = kIn + 2, x = kIn + 3;
    const auto fold = [&](const Module& m, uint32_t folded, const std::string& what) {
        std::vector<uint32_t> w = m.w;
        const uint32_t had = limits(w), n = fold_zero_limits(w);
        check(n == folded && limits(w) == had - folded, what + ": " + std::to_string(n) + " of " + std::to_string(folded));
        check((n != 0) == (w != m.w) && ids_in_bound(w), what + ": changed only then");
        same_results(m, w, inputs, what);
    };
    {
        Module m;
        const uint32_t zero = m.real(0), two = m.real(2), minus = m.real(-1), one = m.real(1), null = m.make(46, kFloat, {});
        m.begin(types);
        const uint32_t v = m.make(169, kFloat, {c, minus, two}), nested = m.make(169, kFloat, {d, v, one});
        for (const uint32_t z : {zero, null}) {
            for (const uint32_t what : {uint32_t{FMax}, uint32_t{FMin}, uint32_t{NMax}, uint32_t{NMin}}) {
                m.ext(what, kFloat, {v, z});
                m.ext(what, kFloat, {z, nested});
            }
        }
        m.ext(FClamp, kFloat, {nested, zero, one});
        m.ext(FClamp, kFloat, {v, minus, zero});
        m.ext(NClamp, kFloat, {v, zero, one});
        m.end();
        fold(m, 19, "floats");
    }
    {
        Module m;
        const uint32_t zero = m.real(0), two = m.real(2), one = m.real(1);
        m.begin(types);
        const uint32_t v = m.make(169, kFloat, {c, one, two}), mixed = m.make(169, kFloat, {c, one, x});
        m.ext(FMax, kFloat, {x, zero});       // not picked from constants
        m.ext(FMax, kFloat, {mixed, zero});   // only half of it
        m.ext(FMax, kFloat, {v, one});        // not zero
        m.ext(FMin, kFloat, {v, x});          // not a constant
        m.ext(FClamp, kFloat, {v, x, one});
        m.ext(FMax, kFloat, {zero, two});     // nothing is picked
        m.end();
        fold(m, 0, "what is left alone");
    }
    {
        Module m;
        const uint32_t zero = m.real(0), two = m.real(2), minus = m.real(-1), one = m.real(1);
        const uint32_t va = m.all(kVec3, {minus, two, one}), vb = m.all(kVec3, {one, minus, minus}), z3 = m.all(kVec3, {zero, zero, zero});
        const uint32_t null = m.make(46, kVec3, {}), high = m.all(kVec3, {one, one, two});
        m.begin(types);
        for (const uint32_t cond : {c, c3}) {
            const uint32_t v = m.make(169, kVec3, {cond, va, vb});
            m.ext(FMax, kVec3, {v, z3});
            m.ext(FMin, kVec3, {null, v});
            m.ext(FClamp, kVec3, {v, z3, high});
        }
        m.end();
        fold(m, 6, "vectors");
    }
    {
        Module m;
        const uint32_t zero = m.number(kInt, 0), minus = m.number(kInt, ~0u), seven = m.number(kInt, 7), uzero = m.number(kUint, 0),
                       big = m.number(kUint, ~0u), useven = m.number(kUint, 7), szero = m.number(kShort, 0),
                       sminus = m.number(kShort, 0xfffffffe), sthree = m.number(kShort, 3), hzero = m.number(kHalf, 0),
                       hminus = m.number(kHalf, 0xbc00), htwo = m.number(kHalf, 0x4000), hsmall = m.number(kHalf, 0x0001);
        m.begin(types);
        const uint32_t v = m.make(169, kInt, {c, minus, seven}), u = m.make(169, kUint, {c, big, useven});
        const uint32_t s = m.make(169, kShort, {c, sminus, sthree}), h = m.make(169, kHalf, {c, hminus, htwo});
        const uint32_t tiny = m.make(169, kHalf, {c, hminus, hsmall});
        m.ext(SMax, kInt, {v, zero});
        m.ext(SMin, kInt, {v, zero});
        m.ext(SClamp, kInt, {v, zero, seven});
        m.ext(UMax, kUint, {u, uzero});
        m.ext(UMin, kUint, {u, uzero});
        m.ext(SMax, kShort, {s, szero});
        m.ext(SMin, kShort, {szero, s});
        m.ext(FMax, kHalf, {h, hzero});
        m.ext(FMin, kHalf, {h, hzero});
        m.ext(FMax, kHalf, {tiny, hzero});
        m.end();
        fold(m, 10, "integers and halves");
    }
    {
        Module m;
        const uint32_t zero = m.real(0), two = m.real(2), minus = m.real(-1), one = m.real(1), nan = m.number(kFloat, 0x7fc00000);
        m.begin(types);
        m.op(247, {103, 0});
        m.op(250, {c, 101, 102});
        m.op(248, {101});
        m.op(249, {103});
        m.op(248, {102});
        m.op(249, {103});
        m.op(248, {103});
        const uint32_t phi = m.make(245, kFloat, {minus, 101, two, 102}), other = m.make(245, kFloat, {one, 101, minus, 102});
        const uint32_t loose = m.make(245, kFloat, {x, 101, minus, 102});
        m.ext(FMax, kFloat, {phi, zero});
        m.ext(FMin, kFloat, {phi, zero});
        const uint32_t picked = m.make(169, kFloat, {d, phi, other});
        m.ext(FMax, kFloat, {picked, zero});
        m.ext(FMax, kFloat, {loose, zero});  // stays
        const uint32_t odd = m.make(169, kFloat, {c, nan, two});
        (void)odd;
        m.end();
        fold(m, 3, "choices of a branch");

        Module n;
        const uint32_t nzero = n.real(0), nnan = n.number(kFloat, 0x7fc00000), ntwo = n.real(2);
        n.begin(types);
        const uint32_t v = n.make(169, kFloat, {c, nnan, ntwo});
        n.ext(FMax, kFloat, {v, nzero});
        n.end();
        std::vector<uint32_t> w = n.w;
        check(fold_zero_limits(w) == 0 && w == n.w, "no number among the constants: left alone");
    }
    std::vector<uint32_t> bad{0x07230203u, 0x00010500u, 0, 10, 0, 9u << 16 | 199, 1};
    const std::vector<uint32_t> was = bad;
    check(scalar_bit_ops(bad) == 0 && fold_zero_limits(bad) == 0 && bad == was, "a damaged module stays as it was");
    check(form(false, false).empty() && form(true, false) == "arm1b" && form(true, true) == "arm1bz", "names");
}

int change_folder(const char* in, const char* out) {
    namespace fs = std::filesystem;
    fs::create_directories(out);
    uint64_t files = 0, changed = 0, ops = 0, folded = 0, before = 0, after = 0;
    for (const auto& e : fs::directory_iterator(in)) {
        if (e.path().extension() != ".spv") continue;
        std::ifstream f(e.path(), std::ios::binary);
        const std::string bytes((std::istreambuf_iterator<char>(f)), {});
        std::vector<uint32_t> w(bytes.size() / 4);
        std::memcpy(w.data(), bytes.data(), w.size() * 4);
        const size_t was = w.size();
        const uint32_t a = scalar_bit_ops(w), b = fold_zero_limits(w);
        ++files;
        ops += a;
        folded += b;
        if (!a && !b) continue;
        ++changed;
        before += was;
        after += w.size();
        std::ofstream o(fs::path(out) / e.path().filename(), std::ios::binary);
        o.write(reinterpret_cast<const char*>(w.data()), static_cast<std::streamsize>(w.size() * 4));
    }
    std::printf("%s: %llu files, %llu changed (%llu vector operations, %llu limits), words %llu -> %llu\n", in,
                static_cast<unsigned long long>(files), static_cast<unsigned long long>(changed), static_cast<unsigned long long>(ops),
                static_cast<unsigned long long>(folded), static_cast<unsigned long long>(before), static_cast<unsigned long long>(after));
    return 0;
}
}  // namespace

int main(int argc, char** argv) {
    if (argc == 3) return change_folder(argv[1], argv[2]);
    bit_ops();
    zero_limits();
    std::printf("arm_rules: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
