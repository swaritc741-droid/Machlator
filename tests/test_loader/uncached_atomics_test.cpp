// Atomics on uncached GPU memory (runtime/core/uncached_memory.*) and the stubs the game's atomic instructions branch to
// (runtime/game/atomic_stubs.hpp), on the PC. The stubs are ARM code: a small interpreter runs them here, and "the
// instruction itself" is what uncached::run() does. Built and run by run_uncached_atomics_test.py.

#include <sys/mman.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <random>
#include <thread>
#include <vector>

#include "../../runtime/core/uncached_memory.hpp"
#include "../../runtime/game/atomic_stubs.hpp"

namespace un = machlator::core::uncached;
namespace at = machlator::game::atomics;
using Ins = un::Instruction;

static int g_n = 0, g_bad = 0;

static void check(bool ok, const char* what) {
    ++g_n;
    if (!ok) ++g_bad;
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
}

// ---- which words are atomics (the words are clang's) -------------------------------------------------------------------

struct Known {
    uint32_t word;
    const char* text;
    Ins::Kind kind;
    unsigned bytes;
};
static const Known kYes[] = {
    {0xF8E300A4, "ldaddal x3, x4, [x5]", Ins::kAdd, 8},    {0xB86300A4, "ldaddl w3, w4, [x5]", Ins::kAdd, 4},
    {0x78A300A4, "ldaddah w3, w4, [x5]", Ins::kAdd, 2},    {0x382300A4, "ldaddb w3, w4, [x5]", Ins::kAdd, 1},
    {0xF8E310A4, "ldclral x3, x4, [x5]", Ins::kClr, 8},    {0xB86310A4, "ldclrl w3, w4, [x5]", Ins::kClr, 4},
    {0x78A310A4, "ldclrah w3, w4, [x5]", Ins::kClr, 2},    {0x382310A4, "ldclrb w3, w4, [x5]", Ins::kClr, 1},
    {0xF8E320A4, "ldeoral x3, x4, [x5]", Ins::kEor, 8},    {0xB86320A4, "ldeorl w3, w4, [x5]", Ins::kEor, 4},
    {0x78A320A4, "ldeorah w3, w4, [x5]", Ins::kEor, 2},    {0x382320A4, "ldeorb w3, w4, [x5]", Ins::kEor, 1},
    {0xF8E330A4, "ldsetal x3, x4, [x5]", Ins::kSet, 8},    {0xB86330A4, "ldsetl w3, w4, [x5]", Ins::kSet, 4},
    {0x78A330A4, "ldsetah w3, w4, [x5]", Ins::kSet, 2},    {0x382330A4, "ldsetb w3, w4, [x5]", Ins::kSet, 1},
    {0xF8E340A4, "ldsmaxal x3, x4, [x5]", Ins::kSmax, 8},  {0xB86340A4, "ldsmaxl w3, w4, [x5]", Ins::kSmax, 4},
    {0x78A340A4, "ldsmaxah w3, w4, [x5]", Ins::kSmax, 2},  {0x382340A4, "ldsmaxb w3, w4, [x5]", Ins::kSmax, 1},
    {0xF8E350A4, "ldsminal x3, x4, [x5]", Ins::kSmin, 8},  {0xB86350A4, "ldsminl w3, w4, [x5]", Ins::kSmin, 4},
    {0x78A350A4, "ldsminah w3, w4, [x5]", Ins::kSmin, 2},  {0x382350A4, "ldsminb w3, w4, [x5]", Ins::kSmin, 1},
    {0xF8E360A4, "ldumaxal x3, x4, [x5]", Ins::kUmax, 8},  {0xB86360A4, "ldumaxl w3, w4, [x5]", Ins::kUmax, 4},
    {0x78A360A4, "ldumaxah w3, w4, [x5]", Ins::kUmax, 2},  {0x382360A4, "ldumaxb w3, w4, [x5]", Ins::kUmax, 1},
    {0xF8E370A4, "lduminal x3, x4, [x5]", Ins::kUmin, 8},  {0xB86370A4, "lduminl w3, w4, [x5]", Ins::kUmin, 4},
    {0x78A370A4, "lduminah w3, w4, [x5]", Ins::kUmin, 2},  {0x382370A4, "lduminb w3, w4, [x5]", Ins::kUmin, 1},
    {0xF8E380A4, "swpal x3, x4, [x5]", Ins::kSwp, 8},      {0xB82380A4, "swp w3, w4, [x5]", Ins::kSwp, 4},
    {0x78E380A4, "swpalh w3, w4, [x5]", Ins::kSwp, 2},     {0x386380A4, "swplb w3, w4, [x5]", Ins::kSwp, 1},
    {0xF8FF8100, "swpal xzr, x0, [x8]", Ins::kSwp, 8},     {0xC8E3FCA4, "casal x3, x4, [x5]", Ins::kCas, 8},
    {0x88A37CA4, "cas w3, w4, [x5]", Ins::kCas, 4},        {0x48E37CA4, "casah w3, w4, [x5]", Ins::kCas, 2},
    {0x08A3FCA4, "caslb w3, w4, [x5]", Ins::kCas, 1},      {0xC8E8FD20, "casal x8, x0, [x9]", Ins::kCas, 8},
    {0x4862FCC4, "caspal x2, x3, x4, x5, [x6]", Ins::kCasp, 16}, {0x08227CC4, "casp w2, w3, w4, w5, [x6]", Ins::kCasp, 8},
    {0xF82300BF, "stadd x3, [x5]", Ins::kAdd, 8},          {0x386310BF, "stclrlb w3, [x5]", Ins::kClr, 1},
    {0xF8F003D1, "ldaddal x16, x17, [x30]", Ins::kAdd, 8},
};
static const std::pair<uint32_t, const char*> kNo[] = {
    {0xF8BFC0A3, "ldapr x3, [x5]"},      {0x38BFC0A3, "ldaprb w3, [x5]"},        {0xC8DFFCA3, "ldar x3, [x5]"},
    {0xC89FFCA3, "stlr x3, [x5]"},       {0xC85F7CA3, "ldxr x3, [x5]"},          {0x885FFCA3, "ldaxr w3, [x5]"},
    {0xC8027CA3, "stxr w2, x3, [x5]"},   {0x8802FCA3, "stlxr w2, w3, [x5]"},     {0xC87F0CA2, "ldxp x2, x3, [x5]"},
    {0xC8210CA2, "stxp w1, x2, x3, [x5]"}, {0x085FFCA3, "ldaxrb w3, [x5]"},      {0xF86668A3, "ldr x3, [x5, x6]"},
    {0xF82678A3, "str x3, [x5, x6, lsl #3]"}, {0xF84084A3, "ldr x3, [x5], #8"},  {0xF8408CA3, "ldr x3, [x5, #8]!"},
    {0xF84010A3, "ldur x3, [x5, #1]"},   {0xF84008A3, "ldtr x3, [x5]"},          {0xF82004A3, "ldraa x3, [x5]"},
    {0xA9400CA2, "ldp x2, x3, [x5]"},    {0x3CA668A3, "str q3, [x5, x6]"},       {0xC8DF7CA3, "ldlar x3, [x5]"},
    {0xC89F7CA3, "stllr x3, [x5]"},      {0xF83FD0A2, "ld64b x2, [x5]"},         {0xF83F90A2, "st64b x2, [x5]"},
    {0xF821B0A2, "st64bv x1, x2, [x5]"}, {0xD503201F, "nop"},                    {0xD94080A3, "ldapur x3, [x5, #8]"},
    {0xEB04007F, "cmp x3, x4"},          {0x8B050083, "add x3, x4, x5"},         {0xB8A668A3, "ldrsw x3, [x5, x6]"},
};

static void decoding() {
    bool ok = true;
    for (const Known& k : kYes) {
        Ins i;
        const bool is = un::decode(k.word, i);
        if (is && i.kind == k.kind && i.bytes == k.bytes && i.rt == (k.word & 31) && i.rn == ((k.word >> 5) & 31) && i.rs == ((k.word >> 16) & 31)) continue;
        ok = false;
        std::printf("     %s is read wrong\n", k.text);
    }
    check(ok, "every atomic instruction is found, with its size and registers");
    ok = true;
    for (const auto& [word, text] : kNo) {
        Ins i;
        if (!un::decode(word, i)) continue;
        ok = false;
        std::printf("     %s is taken for one\n", text);
    }
    check(ok, "loads, stores, exclusive pairs and the rest are not taken for one");
}

// Tables of constants between functions: random words, half of them zeros in the second.
static void constants() {
    std::mt19937 rnd(5);
    const auto no_data = [](size_t) { return false; };
    int hits = 0, taken = 0;
    for (int turn = 0; turn < 400; ++turn) {
        std::vector<uint32_t> table(512);
        for (auto& w : table) w = turn & 1 && rnd() % 2 ? 0 : static_cast<uint32_t>(rnd());
        for (size_t i = 0; i < table.size(); ++i) {
            Ins ins;
            if (!un::decode(table[i], ins)) continue;
            ++hits;
            taken += at::among_code(table.data(), table.size(), i, no_data);
        }
    }
    std::printf("     %d words of 204800 look like atomics, %d are taken for one\n", hits, taken);
    check(hits > 50 && taken <= 2, "a constant that looks like an atomic is left alone");
    std::vector<uint32_t> code(64, 0x910003FDu);  // mov x29, sp
    code[30] = 0xF8E300A4u;
    check(at::among_code(code.data(), 64, 30, no_data) && at::among_code(code.data(), 31, 30, no_data) && at::among_code(code.data() + 30, 1, 0, no_data),
          "one in a function is not, also at the end of the code");
    code[40] = 0;
    check(!at::among_code(code.data(), 64, 30, no_data) && at::among_code(code.data(), 64, 30, [](size_t j) { return j == 40; }),
          "a jump table that the program lists as data does not count");
    code[40] = code[29];
    code[47] = 0;
    check(at::among_code(code.data(), 64, 30, no_data), "nor does what is far away");
}

// ---- what they do -----------------------------------------------------------------------------------------------------

struct Regs {
    uint64_t x[31] = {};
    un::Registers view() {
        un::Registers r;
        for (int n = 0; n < 31; ++n) r.x[n] = &x[n];
        return r;
    }
};

static uint64_t masked(uint64_t v, unsigned bytes) { return bytes >= 8 ? v : v & ((1ull << (bytes * 8)) - 1); }
static int64_t as_signed(uint64_t v, unsigned bytes) { return static_cast<int64_t>(v << (64 - bytes * 8)) >> (64 - bytes * 8); }

// The architecture's words for it, apart from the code under test.
static uint64_t expected(Ins::Kind k, uint64_t old, uint64_t v, unsigned bytes) {
    switch (k) {
        case Ins::kAdd: return masked(old + v, bytes);
        case Ins::kClr: return old & ~v;
        case Ins::kEor: return old ^ v;
        case Ins::kSet: return old | v;
        case Ins::kSmax: return as_signed(old, bytes) > as_signed(v, bytes) ? old : v;
        case Ins::kSmin: return as_signed(old, bytes) < as_signed(v, bytes) ? old : v;
        case Ins::kUmax: return old > v ? old : v;
        case Ins::kUmin: return old < v ? old : v;
        default: return v;
    }
}

static uint8_t* g_uncached;                  // registered
alignas(16) static uint8_t g_plain[4096];    // not
constexpr size_t kUncachedBytes = 4u << 20;  // 2 MiB and what lies beside

static void semantics() {
    std::mt19937_64 rnd(7);
    bool ok = true;
    for (int turn = 0; turn < 200000 && ok; ++turn) {
        const Known& k = kYes[rnd() % std::size(kYes)];
        uint32_t w = k.word;
        const bool pair = k.kind == Ins::kCasp;
        // Any registers, xzr and the same one twice among them; the base apart so that the address stays known.
        uint32_t rs = static_cast<uint32_t>(rnd() % 32), rt = static_cast<uint32_t>(rnd() % 32), rn = static_cast<uint32_t>(rnd() % 31);
        if (pair) rs &= 0x1E, rt &= 0x1E;
        if (pair && (rs == 30 || rt == 30)) continue;
        w = (w & ~0x1F03FFu) | rs << 16 | rn << 5 | rt;
        uint8_t* const p = (turn & 1 ? g_uncached + kUncachedBytes / 2 + 64 : g_plain + 64) + (rnd() % 4) * 16;
        uint8_t before[48];
        for (auto& b : before) b = static_cast<uint8_t>(rnd());
        Regs r;
        for (auto& x : r.x) x = rnd() % 3 ? rnd() : rnd() % 4;
        r.x[rn] = reinterpret_cast<uintptr_t>(p);
        const unsigned half = pair ? k.bytes / 2 : k.bytes;
        const auto value = [&](const Regs& from, uint32_t n) { return n == 31 ? 0 : masked(from.x[n], half); };
        // A compare that holds every second time.
        if ((k.kind == Ins::kCas || pair) && rnd() % 2 && rs != rn && (!pair || (rs + 1 != rn))) {
            const uint64_t a = value(r, rs), b = pair ? value(r, rs + 1) : 0;
            std::memcpy(before + 16, &a, half);
            if (pair) std::memcpy(before + 16 + half, &b, half);
        }
        std::memcpy(p - 16, before, sizeof(before));
        uint64_t old[2] = {};
        std::memcpy(&old[0], before + 16, half);
        if (pair) std::memcpy(&old[1], before + 16 + half, half);
        Regs want = r;
        uint8_t after[48];
        std::memcpy(after, before, sizeof(after));
        const auto set = [&](uint32_t n, uint64_t v) {
            if (n != 31) want.x[n] = v;
        };
        if (k.kind == Ins::kCas || pair) {
            const bool same = old[0] == value(r, rs) && (!pair || old[1] == value(r, rs + 1));
            const uint64_t put[2] = {value(r, rt), pair ? value(r, rt + 1) : 0};
            if (same) std::memcpy(after + 16, &put[0], half);
            if (same && pair) std::memcpy(after + 16 + half, &put[1], half);
            set(rs, old[0]);
            if (pair) set(rs + 1, old[1]);
        } else {
            const uint64_t now = expected(k.kind, old[0], value(r, rs), k.bytes);
            std::memcpy(after + 16, &now, k.bytes);
            set(rt, old[0]);
        }
        ok = un::run(w, r.view()) && std::memcmp(r.x, want.x, sizeof(r.x)) == 0 && std::memcmp(p - 16, after, sizeof(after)) == 0;
        if (!ok) std::printf("     %s with rs %u rt %u rn %u, turn %d\n", k.text, rs, rt, rn, turn);
    }
    check(ok, "each does to its memory and its registers what the CPU would, and nothing else");
    Regs r;
    check(!un::run(0xF9400000u, r.view()) && !un::run(0xF8E303E4u, r.view()), "another instruction, or one on the stack, is not done");
}

static void no_needless_store() {
    auto* const page = static_cast<uint8_t*>(mmap(nullptr, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    un::add(page, 4096);
    Regs r;
    r.x[5] = reinterpret_cast<uintptr_t>(page);
    r.x[3] = 0;
    r.x[4] = 9;
    bool ok = un::run(0xF8E380A4u, r.view()) && r.x[4] == 0;  // swpal of the 0 that is there: a store would fault
    r.x[3] = 5;
    r.x[4] = 9;
    ok = ok && un::run(0xC8E3FCA4u, r.view()) && r.x[3] == 0;  // a compare that fails
    r.x[3] = 0;
    ok = ok && un::run(0xF8E300A4u, r.view());
    ok = ok && !un::cas(reinterpret_cast<uint32_t*>(page), 1u, 2u);
    un::remove(page);
    munmap(page, 4096);
    check(ok, "a value that does not change is not written");
}

static void threads() {
    constexpr int kThreads = 8, kTurns = 20000;
    auto* const p = g_uncached + 256;
    std::memset(p, 0, 128);
    auto* const counter = reinterpret_cast<uint64_t*>(p);
    auto* const lock = reinterpret_cast<uint32_t*>(p + 16);
    auto* const guarded = reinterpret_cast<uint64_t*>(p + 64);  // plain, under the lock
    auto* const looped = reinterpret_cast<uint64_t*>(p + 32);
    auto* const bytes = p + 40;
    std::vector<std::thread> all;
    for (int t = 0; t < kThreads; ++t) {
        all.emplace_back([=] {
            Regs r;
            const auto ins = [&](uint32_t word, void* where, uint64_t x3, uint64_t x4) {
                r.x[3] = x3;
                r.x[4] = x4;
                r.x[5] = reinterpret_cast<uintptr_t>(where);
                un::run(word, r.view());
            };
            for (int i = 0; i < kTurns; ++i) {
                ins(0xF8E300A4u, counter, 1, 0);
                ins(0x382300A4u, bytes + t % 4, 1, 0);  // neighbours in one word
                for (;;) {  // swpal of 1 to take the lock, a plain store to give it back
                    ins(0xB82380A4u, lock, 1, 0);
                    if (r.x[4] == 0) break;
                    std::this_thread::yield();
                }
                *guarded = *guarded + 1;
                __atomic_store_n(lock, 0u, __ATOMIC_RELEASE);
                for (uint64_t seen = __atomic_load_n(looped, __ATOMIC_RELAXED);;) {
                    ins(0xC8E3FCA4u, looped, seen, seen + 1);
                    if (r.x[3] == seen) break;
                    seen = r.x[3];
                }
                if (t == 0) un::rmw(counter, [](uint64_t v) { return v + 1; });
            }
        });
    }
    for (auto& t : all) t.join();
    constexpr uint64_t kAll = uint64_t{kThreads} * kTurns;
    check(*counter == kAll + kTurns, "eight threads that add lose nothing, the runtime's own adds among them");
    check(*guarded == kAll, "a lock taken with an exchange and given back with a plain store holds");
    check(*looped == kAll, "loops of compare-and-swap lose nothing");
    const auto each = static_cast<uint8_t>(2 * kTurns);
    check(bytes[0] == each && bytes[1] == each && bytes[2] == each && bytes[3] == each, "neighbouring bytes do not disturb each other");
}

// ---- which memory -----------------------------------------------------------------------------------------------------

static void ranges() {
    auto* const room = static_cast<uint8_t*>(mmap(nullptr, 16u << 20, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0));
    auto* const base = reinterpret_cast<uint8_t*>((reinterpret_cast<uintptr_t>(room) + (2u << 20) - 1) & ~uintptr_t{(2u << 20) - 1});
    uint8_t *const a = base + 4096, *const b = base + (1u << 20), *const c = base + (3u << 20);
    un::add(a, 8192);
    un::add(b, 4u << 20);  // from the same 2 MiB as a into the third
    check(un::holds(a) && un::holds(a + 8191) && !un::holds(a - 1) && !un::holds(a + 8192), "a range begins and ends where it was mapped");
    check(un::holds(b) && un::holds(c) && un::holds(b + (4u << 20) - 1) && !un::holds(b + (4u << 20)), "and another one beside it");
    check(un::holds(reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(c) | 0xB4ull << 56)), "an address with a tag is the same address");
    un::remove(b);
    check(!un::holds(b) && !un::maybe(c) && un::maybe(b) && un::holds(a), "what is unmapped is gone, its neighbour in the same 2 MiB stays");
    un::remove(b);
    un::remove(a + 1);
    check(un::holds(a), "what was never there is not taken away");
    un::add(a - 4096, 4u << 20);  // a was unmapped unseen, and its address given out again
    check(un::holds(a) && un::holds(c), "a new range takes the place of an old one");
    un::remove(a - 4096);
    check(!un::maybe(a) && !un::maybe(c), "and goes as a whole");
    munmap(room, 16u << 20);
}

// ---- the stubs --------------------------------------------------------------------------------------------------------

constexpr uint64_t kSlowFn = 0x7200000000, kPool = 0x7400000000;

struct Machine {
    Regs r;
    uint64_t sp = 0, pc = 0, sp0 = 0;
    std::map<uint64_t, uint32_t> code;
    uint32_t instruction = 0;  // the game's, run as itself
    int slow = 0, itself = 0;
    const char* error = nullptr;

    uint64_t load(uint64_t a) {
        const auto w = code.find(a);
        if (w != code.end()) return w->second | static_cast<uint64_t>(code[a + 4]) << 32;
        uint64_t v;
        std::memcpy(&v, reinterpret_cast<const void*>(a), 8);
        return v;
    }
    void store(uint64_t a, uint64_t v) {
        if (a + 8 > sp0 - 128) error = "a write into the red zone";
        if (a < sp) error = "a write below sp";
        std::memcpy(reinterpret_cast<void*>(a), &v, 8);
    }
    static int64_t sext(uint64_t v, unsigned bits) { return static_cast<int64_t>(v << (64 - bits)) >> (64 - bits); }

    bool run(uint64_t until) {
        for (int steps = 0; pc != until; ++steps) {
            if (steps > 60) error = "never comes back";
            if (error) return false;
            if (pc == kSlowFn) {  // mlr_atomic_slow
                ++slow;
                if (sp % 16) error = "sp is not aligned in the slow path";
                const uint32_t word = code[r.x[30] - (at::kReturnWord - at::kInstructionWord) * 4];
                if (word != instruction) error = "the slow path finds another instruction";
                un::Registers v = r.view();
                v.x[16] = reinterpret_cast<uint64_t*>(sp);
                v.x[17] = reinterpret_cast<uint64_t*>(sp + 8);
                v.x[30] = reinterpret_cast<uint64_t*>(sp + 16);
                if (!un::run(word, v)) error = "the slow path does not know the instruction";
                pc = r.x[30];
                continue;
            }
            const auto it = code.find(pc);
            if (it == code.end()) {
                error = "ran out of the stub";
                return false;
            }
            const uint32_t w = it->second, t = w & 31, n = (w >> 5) & 31;
            uint64_t next = pc + 4;
            if (w == instruction) {
                ++itself;
                if (sp != sp0) error = "the instruction runs with another sp";
                if (!un::run(w, r.view())) error = "not an instruction";
            } else if ((w & 0xFFC003FFu) == 0xD10003FFu) {
                sp -= (w >> 10) & 0xFFF;
            } else if ((w & 0xFFC003FFu) == 0x910003FFu) {
                sp += (w >> 10) & 0xFFF;
            } else if ((w & 0xFFC003E0u) == 0xA90003E0u) {  // stp Xt, Xt2, [sp, #imm]
                const uint64_t a = sp + static_cast<uint64_t>(sext((w >> 15) & 0x7F, 7) * 8);
                store(a, r.x[t]);
                store(a + 8, r.x[(w >> 10) & 31]);
            } else if ((w & 0xFFC003E0u) == 0xA94003E0u) {
                const uint64_t a = sp + static_cast<uint64_t>(sext((w >> 15) & 0x7F, 7) * 8);
                r.x[t] = load(a);
                r.x[(w >> 10) & 31] = load(a + 8);
            } else if ((w & 0xFFC003E0u) == 0xF90003E0u) {
                store(sp + ((w >> 10) & 0xFFF) * 8, r.x[t]);
            } else if ((w & 0xFFC003E0u) == 0xF94003E0u) {
                r.x[t] = load(sp + ((w >> 10) & 0xFFF) * 8);
            } else if ((w & 0xFFC00000u) == 0xD3400000u) {  // ubfx
                const unsigned lsb = (w >> 16) & 63, last = (w >> 10) & 63;
                r.x[t] = (r.x[n] >> lsb) & ((1ull << (last - lsb + 1)) - 1);
            } else if ((w & 0xFF000000u) == 0x58000000u) {
                r.x[t] = load(pc + static_cast<uint64_t>(sext((w >> 5) & 0x7FFFF, 19) * 4));
            } else if ((w & 0xFFE0FC00u) == 0x38606800u) {  // ldrb Wt, [Xn, Xm]
                r.x[t] = *reinterpret_cast<const uint8_t*>(r.x[n] + r.x[(w >> 16) & 31]);
            } else if ((w & 0xFF000000u) == 0x35000000u) {  // cbnz Wt
                if (static_cast<uint32_t>(r.x[t]) != 0) next = pc + static_cast<uint64_t>(sext((w >> 5) & 0x7FFFF, 19) * 4);
            } else if ((w & 0xFC000000u) == 0x14000000u) {
                next = pc + static_cast<uint64_t>(sext(w & 0x3FFFFFF, 26) * 4);
            } else if ((w & 0xFFFFFC1Fu) == 0xD63F0000u) {
                next = r.x[n];
                r.x[30] = pc + 4;
            } else {
                error = "an instruction the stubs are not made of";
            }
            pc = next;
        }
        return !error;
    }
};

static void stubs() {
    alignas(16) static uint8_t stack[4096];
    std::mt19937_64 rnd(11);
    constexpr size_t kStubs = at::kMaxStubs;
    std::vector<uint32_t> pool(at::pool_words(kStubs));
    bool same = true, way = true;
    const char* why = nullptr;
    for (int turn = 0; turn < 20000 && same && way; ++turn) {
        const Known& k = kYes[rnd() % std::size(kYes)];
        const bool pair = k.kind == Ins::kCasp;
        uint32_t rs = static_cast<uint32_t>(rnd() % 32), rt = static_cast<uint32_t>(rnd() % 32), rn = static_cast<uint32_t>(rnd() % 31);
        // The registers the stub itself uses, more often.
        if (rnd() % 2) (rnd() % 2 ? rs : rt) = std::array<uint32_t, 3>{16, 17, 30}[rnd() % 3];
        if (rnd() % 4 == 0) rn = std::array<uint32_t, 3>{16, 17, 30}[rnd() % 3];
        if (pair) rs &= 0x1E, rt &= 0x1E;
        if (pair && (rs == 30 || rt == 30)) continue;
        const uint32_t w = (k.word & ~0x1F03FFu) | rs << 16 | rn << 5 | rt;
        const bool uncached = turn & 1;
        uint8_t* const p = (uncached ? g_uncached + 512 : g_plain + 512) + (rnd() % 4) * 16;
        // The first and the last stub of a full pool, the code 100 MiB above or below it.
        const size_t index = rnd() % 2 ? 0 : kStubs - 1;
        const uint64_t site = kPool + (rnd() % 2 ? 100ll << 20 : -(100ll << 20)) + (rnd() % 1000) * 4;
        const size_t first = at::kPoolHeadWords + index * at::kStubWords;
        at::write_pool_head(pool.data(), reinterpret_cast<uint64_t>(un::g_regions.load()), kSlowFn);
        at::write_stub(&pool[first], kPool + first * 4, kPool, site, w);

        Machine m;
        for (size_t i = 0; i < at::kPoolHeadWords; ++i) m.code[kPool + i * 4] = pool[i];
        for (size_t i = first; i < first + at::kStubWords; ++i) m.code[kPool + i * 4] = pool[i];
        m.instruction = w;
        for (auto& x : m.r.x) x = rnd() % 2 ? rnd() : rnd() % 3;
        m.r.x[rn] = reinterpret_cast<uintptr_t>(p);
        uint64_t memory[2] = {rnd(), rnd() % 3};
        std::memcpy(p, memory, 16);
        Regs plain = m.r;  // the same without the stub
        un::run(w, plain.view());
        uint64_t after[2];
        std::memcpy(after, p, 16);
        std::memcpy(p, memory, 16);
        m.sp = m.sp0 = reinterpret_cast<uintptr_t>(stack + 2048);
        m.pc = kPool + first * 4;
        const bool back = m.run(site + 4);
        why = m.error ? m.error : k.text;
        same = back && m.sp == m.sp0 && std::memcmp(m.r.x, plain.x, sizeof(plain.x)) == 0 && std::memcmp(p, after, 16) == 0;
        way = m.slow == (uncached ? 1 : 0) && m.itself == (uncached ? 0 : 1);
    }
    if (!same || !way) std::printf("     %s\n", why);
    check(same, "through a stub an instruction leaves every register, sp and the memory as without it");
    check(way, "ordinary memory gets the instruction itself, uncached memory the slow path");
}

int main() {
    check(!un::on() && !un::holds(g_plain), "off until it is asked for");
    check(un::enable() && un::on() && un::enable(), "it can be switched on");
    g_uncached = static_cast<uint8_t*>(mmap(nullptr, kUncachedBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    un::add(g_uncached, kUncachedBytes);
    decoding();
    constants();
    ranges();
    semantics();
    no_needless_store();
    threads();
    stubs();
    std::printf("%d checks, %d failed\n", g_n, g_bad);
    return g_bad != 0;
}
