// map_stub_pool: a free gap anywhere in branch reach of the sites, off the 1 MiB steps the old search tried; the room kept
// beside code that is still to come (add_stub_room). tpidrro_stubs.hpp: the code a read of the Mac's thread register
// branches to, run here by a small interpreter of the few instructions it is made of. pac_a_key.hpp: what stands in for
// pointer signing with the key IA.
// Run: python tests/test_loader/run_stub_pool_test.py (Linux, or WSL on Windows: it needs /proc/self/maps)

#include <sys/mman.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>

#include "../../runtime/game/pac_a_key.hpp"
#include "../../runtime/game/stub_pool.hpp"
#include "../../runtime/game/tpidrro_stubs.hpp"

using machlator::game::add_stub_room;
using machlator::game::map_stub_pool;
namespace tpidrro = machlator::game::tpidrro;

static int g_n = 0, g_bad = 0;

static void check(bool ok, const char* what) {
    ++g_n;
    if (!ok) ++g_bad;
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
}

// ---- the stubs -------------------------------------------------------------------------------------------------------

struct Cpu {
    uint64_t x[31] = {}, sp = 0, pc = 0;
};

constexpr uint64_t kTls = 0x7000000000, kTable = 0x7100000000, kSlowFn = 0x7200000000, kStackTop = 0x7300001000;

struct Machine {
    Cpu cpu;
    std::map<uint64_t, uint32_t> code;
    std::map<uint64_t, uint64_t> memory;  // 8-byte cells
    uint64_t slot = 0;                    // TLS_SLOT_APP
    int slow_calls = 0, steps = 0;
    uint64_t lowest_sp_free = 0;  // nothing may be written at or above it but by the code itself (the red zone)
    const char* error = nullptr;

    uint64_t load(uint64_t a) {
        if (a == kTls + 16) return slot;
        auto w = code.find(a);
        if (w != code.end()) return w->second | static_cast<uint64_t>(code[a + 4]) << 32;
        if (!memory.count(a)) error = "a read of memory nothing was stored in";
        return memory[a];
    }
    void store(uint64_t a, uint64_t v) {
        if (a >= lowest_sp_free) error = "a write into the red zone";
        memory[a] = v;
    }

    static int64_t sext(uint64_t v, unsigned bits) { return static_cast<int64_t>(v << (64 - bits)) >> (64 - bits); }

    // Until pc is `until`; false when something is wrong.
    bool run(uint64_t until) {
        for (steps = 0; cpu.pc != until; ++steps) {
            if (steps > 100) error = "never comes back";
            if (error) return false;
            if (cpu.pc == kSlowFn) {  // mlr_tsd_slow: x30 is where it returns to, the rest stays
                ++slow_calls;
                slot = kTable;
                if (cpu.sp % 16) error = "sp is not aligned in the slow path";
                cpu.pc = cpu.x[30];
                continue;
            }
            auto it = code.find(cpu.pc);
            if (it == code.end()) {
                error = "ran out of the stubs";
                return false;
            }
            const uint32_t w = it->second, t = w & 31, n = (w >> 5) & 31;
            uint64_t next = cpu.pc + 4;
            if ((w & 0xFFFFFFE0u) == 0xD53BD040u) {
                cpu.x[t] = kTls;
            } else if ((w & 0xFFC00000u) == 0xF9400000u) {  // ldr Xt, [Xn, #imm]
                cpu.x[t] = load(cpu.x[n] + ((w >> 10) & 0xFFF) * 8);
            } else if ((w & 0xFF000000u) == 0xB4000000u) {
                if (cpu.x[t] == 0) next = cpu.pc + sext((w >> 5) & 0x7FFFF, 19) * 4;
            } else if ((w & 0xFC000000u) == 0x14000000u || (w & 0xFC000000u) == 0x94000000u) {
                next = cpu.pc + sext(w & 0x3FFFFFF, 26) * 4;
                if (w >> 31) cpu.x[30] = cpu.pc + 4;
            } else if ((w & 0xFFE00FFFu) == 0xF8000FFEu) {  // str x30, [sp, #imm]!
                cpu.sp += sext((w >> 12) & 0x1FF, 9);
                store(cpu.sp, cpu.x[30]);
            } else if ((w & 0xFFE00FFFu) == 0xF84007FEu) {  // ldr x30, [sp], #imm
                cpu.x[30] = load(cpu.sp);
                cpu.sp += sext((w >> 12) & 0x1FF, 9);
            } else if ((w & 0xFF000000u) == 0x58000000u) {
                cpu.x[t] = load(cpu.pc + sext((w >> 5) & 0x7FFFF, 19) * 4);
            } else if ((w & 0xFFFFFC1Fu) == 0xD63F0000u) {
                next = cpu.x[n];
                cpu.x[30] = cpu.pc + 4;
            } else if ((w & 0xFFFFFC1Fu) == 0xD65F0000u) {
                next = cpu.x[n];
            } else if ((w & 0xFFC003FFu) == 0xD10003FFu) {  // sub sp, sp, #imm
                cpu.sp -= (w >> 10) & 0xFFF;
            } else if ((w & 0xFFC003FFu) == 0x910003FFu) {  // add sp, sp, #imm
                cpu.sp += (w >> 10) & 0xFFF;
            } else {
                error = "an instruction the stubs are not made of";
            }
            cpu.pc = next;
        }
        return !error;
    }
};

static void stubs() {
    // One read of every register, in the order of the pool; the code 90 MiB above the pool, then 90 MiB below it.
    for (const int64_t away : {90ll << 20, -(90ll << 20)}) {
        constexpr uint64_t kPool = 0x7400000000;
        std::vector<uint32_t> pool(tpidrro::pool_words(31));
        tpidrro::write_pool_head(pool.data(), kSlowFn);
        const uint64_t reads = kPool + away;
        for (uint32_t t = 0; t < 31; ++t) {
            const size_t at = tpidrro::kPoolHeadWords + t * tpidrro::kStubWords;
            tpidrro::write_stub(&pool[at], kPool + at * 4, kPool, reads + t * 64, t);
        }
        bool first = true, later = true, kept = true, once = true, line = true;
        const char* why = nullptr;
        for (uint32_t t = 0; t < 31; ++t) {
            Machine m;
            for (size_t i = 0; i < pool.size(); ++i) m.code[kPool + i * 4] = pool[i];
            for (uint32_t r = 0; r < 31; ++r) m.cpu.x[r] = 0xA000 + r;
            m.cpu.sp = kStackTop;
            m.lowest_sp_free = kStackTop - 128;
            const uint64_t stub = kPool + (tpidrro::kPoolHeadWords + t * tpidrro::kStubWords) * 4;
            line = line && stub % 32 == 0;
            for (int pass = 0; pass < 2; ++pass) {  // the thread's first read, then one like all the others
                m.cpu.x[t] = 0xDEAD;
                m.cpu.pc = stub;
                const bool ok = m.run(reads + t * 64 + 4) && m.cpu.x[t] == kTable;
                if (m.error) why = m.error;
                (pass ? later : first) = (pass ? later : first) && ok && (!pass || m.steps == 4);
                once = once && m.slow_calls == 1;
                for (uint32_t r = 0; r < 31; ++r) kept = kept && (r == t || m.cpu.x[r] == 0xA000 + r);
                kept = kept && m.cpu.sp == kStackTop;
            }
        }
        if (why) std::printf("     %s\n", why);
        check(first, "a thread's first read makes its table and gives its address, for x0 - x30");
        check(later, "a later read gives the address after four instructions");
        check(kept, "every other register and sp stay");
        check(once, "the slow path runs once a thread");
        check(line, "a stub starts on a 32-byte boundary");
    }
}

// ---- pointer signing -------------------------------------------------------------------------------------------------

// The words are llvm-mc's (-triple=aarch64 -mattr=+pauth).
static void signing() {
    using machlator::game::pac::without_key_ia;
    struct Case {
        uint32_t word, want;
        const char* text;
    };
    constexpr uint32_t kNop = 0xD503201F;
    const Case with_ia[] = {
        {0xDAC10130, kNop, "pacia x16, x9"},   {0xDAC103E0, kNop, "pacia x0, sp"},    {0xDAC11130, kNop, "autia x16, x9"},
        {0xDAC113FE, kNop, "autia x30, sp"},   {0xDAC123E3, kNop, "paciza x3"},       {0xDAC133E3, kNop, "autiza x3"},
        {0xD503233F, kNop, "paciasp"},         {0xD50323BF, kNop, "autiasp"},         {0xD503231F, kNop, "paciaz"},
        {0xD503239F, kNop, "autiaz"},          {0xD503211F, kNop, "pacia1716"},       {0xD503219F, kNop, "autia1716"},
        {0xD65F0BFF, 0xD65F03C0, "retaa"},     {0xD71F0864, 0xD61F0060, "braa x3, x4"},
        {0xD73F0864, 0xD63F0060, "blraa x3, x4"}, {0xD61F087F, 0xD61F0060, "braaz x3"}, {0xD63F087F, 0xD63F0060, "blraaz x3"},
    };
    bool ok = true;
    for (const Case& c : with_ia) {
        if (without_key_ia(c.word) == c.want) continue;
        ok = false;
        std::printf("     %s: %08x, not %08x\n", c.text, without_key_ia(c.word), c.want);
    }
    check(ok, "signing with the key IA leaves the address, a checked branch only branches");
    const Case others[] = {
        {0xDAC10530, 0, "pacib x16, x9"}, {0xDAC10930, 0, "pacda x16, x9"}, {0xDAC10D30, 0, "pacdb x16, x9"},
        {0xDAC11530, 0, "autib x16, x9"}, {0xDAC11930, 0, "autda x16, x9"}, {0xDAC11C41, 0, "autdb x1, x2"},
        {0xDAC127E3, 0, "pacizb x3"},     {0xDAC12BE3, 0, "pacdza x3"},     {0xDAC12FE3, 0, "pacdzb x3"},
        {0xDAC137E3, 0, "autizb x3"},     {0xDAC13BE3, 0, "autdza x3"},     {0xDAC13FE3, 0, "autdzb x3"},
        {0xDAC143E3, 0, "xpaci x3"},      {0xDAC147E3, 0, "xpacd x3"},      {0x9AC43062, 0, "pacga x2, x3, x4"},
        {0xD503237F, 0, "pacibsp"},       {0xD50323FF, 0, "autibsp"},       {0xD503235F, 0, "pacibz"},
        {0xD50323DF, 0, "autibz"},        {0xD503215F, 0, "pacib1716"},     {0xD50321DF, 0, "autib1716"},
        {0xD50320FF, 0, "xpaclri"},       {0xD65F0FFF, 0, "retab"},         {0xD503201F, 0, "nop"},
        {0xD65F03C0, 0, "ret"},           {0xDAC00083, 0, "rbit x3, x4"},   {0xDAC01083, 0, "clz x3, x4"},
        {0xDAC00C83, 0, "rev x3, x4"},    {0xD503245F, 0, "bti c"},         {0xD61F0060, 0, "br x3"},
        {0xD63F0060, 0, "blr x3"},        {0xD71F0C64, 0, "brab x3, x4"},   {0xD73F0C64, 0, "blrab x3, x4"},
        {0xD61F0C7F, 0, "brabz x3"},      {0xD63F0C7F, 0, "blrabz x3"},     {0, 0, "udf #0"},
    };
    ok = true;
    for (const Case& c : others) {
        if (without_key_ia(c.word) == 0) continue;
        ok = false;
        std::printf("     %s is changed\n", c.text);
    }
    check(ok, "the other keys, plain branches and everything else stay");

    // The words of Zelda's fiber code (sdk + 0x16d0dc.. and + 0x16d3f4..): made in one thread, first run in another.
    const uint32_t code[] = {0xD503201F, 0x10FE0B10, 0xB2400210, 0xDAC10130, 0xD503201F, 0x10FE0A91, 0xB2400231, 0xDAC10131,
                             0xEB11021F, 0x54000040, 0x910003E2, 0xF2F00602, 0x9AC23002, 0x9AC233C2, 0xEB01005F, 0x54000121,
                             0xD50323BF, 0xD24003DE, 0xD503201F, 0x10FDF142, 0xEB0203DF, 0x54000061, 0x17FFEF87};
    int changed = 0;
    for (const uint32_t w : code) changed += without_key_ia(w) != 0;
    check(changed == 3, "of a fiber's start: its two PACIA and its AUTIASP, nothing else");
}

// ---- the pools -------------------------------------------------------------------------------------------------------

constexpr uintptr_t kMiB = 1u << 20;

static void gaps() {
    const uintptr_t page = static_cast<uintptr_t>(getpagesize());
    // 512 MiB taken around a 10 MiB "image" at +200 MiB: everything in reach of its sites is mapped but one hole.
    void* r = mmap(nullptr, 512 * kMiB, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (r == MAP_FAILED) return check(false, "reserve 512 MiB");
    const auto base = (reinterpret_cast<uintptr_t>(r) + kMiB - 1) & ~(kMiB - 1);
    const uintptr_t lo = base + 200 * kMiB, hi = base + 210 * kMiB;
    const uintptr_t hole = base + 150 * kMiB + 3 * page;  // not on a 1 MiB step from the image
    munmap(reinterpret_cast<void*>(hole), 2 * page);

    check(map_stub_pool(lo, hi, 4 * page) == nullptr, "no pool larger than the only free gap in reach");

    uint32_t* pool = map_stub_pool(lo, hi, 2 * page);
    check(reinterpret_cast<uintptr_t>(pool) == hole, "the pool takes the one free gap in reach");
    if (pool) {
        pool[0] = 0xd503201fu;  // nop
        check(pool[0] == 0xd503201fu, "the pool is writable");
    }
    check(map_stub_pool(lo, hi, 2 * page) == nullptr, "the gap, once taken, is not offered again");

    // The hole free again, 150 MiB below sites at +300 MiB; above them the reservation goes on past +428 MiB.
    munmap(reinterpret_cast<void*>(hole), 2 * page);
    check(map_stub_pool(base + 300 * kMiB, base + 301 * kMiB, 2 * page) == nullptr, "no pool out of branch reach");
}

// The Legend of Zelda: Ocarina of Time, 2026-12-23: 104.6 MB of modules with 81,086 reads in three of them, and not
// enough free memory in reach of any. The same with 26 MiB kept on each side.
static void rooms() {
    const uintptr_t page = static_cast<uintptr_t>(getpagesize());
    constexpr uintptr_t kModules = 0x63c4000, kRoom = 26 * kMiB;
    struct Part {
        uintptr_t off, size;
        size_t reads;
    };
    const Part parts[] = {{0x4EC0000, 0x254000, 51720}, {0x5208000, 0x24000, 3371}, {0x62C0000, 0x100000, 25995}};
    void* r = mmap(nullptr, 1024 * kMiB, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (r == MAP_FAILED) return check(false, "reserve 1 GiB");
    const uintptr_t modules = ((reinterpret_cast<uintptr_t>(r) + kMiB - 1) & ~(kMiB - 1)) + 400 * kMiB;
    auto bytes = [&](size_t reads) { return (tpidrro::pool_words(reads) * 4 + page - 1) & ~(page - 1); };
    auto find = [&](const Part& p) {
        return reinterpret_cast<uintptr_t>(map_stub_pool(modules + p.off, modules + p.off + p.size, bytes(p.reads)));
    };
    check(!find(parts[0]) && !find(parts[1]) && !find(parts[2]), "without room beside the modules: no pool (the log)");

    add_stub_room(reinterpret_cast<void*>(modules + kModules), kRoom, true);
    add_stub_room(reinterpret_cast<void*>(modules - kRoom), kRoom, false);
    uintptr_t next = modules + kModules;
    bool packed = true, writable = true;
    for (const Part& p : parts) {
        const uintptr_t at = find(p);
        packed = packed && at == next;
        next += bytes(p.reads);
        if (at) std::memset(reinterpret_cast<void*>(at), 0xA5, bytes(p.reads));
        writable = writable && at != 0;
    }
    check(packed, "with it: the three pools stand one after another behind the modules");
    check(writable, "they are writable");

    // Code at the front of a reservation of 150 MiB: what lies behind it is out of reach, the room before it is not.
    const uintptr_t front = modules + kModules - 150 * kMiB;
    const uintptr_t at = reinterpret_cast<uintptr_t>(map_stub_pool(front, front + kMiB, bytes(1000)));
    check(at == modules - bytes(1000), "the room below the code is used from its upper end");
    check(map_stub_pool(modules + kModules - kMiB, modules + kModules, 27 * kMiB) == nullptr,
          "a pool larger than what is left of the rooms is refused");
}

// Hogwarts Legacy, the same night: 218 MB of modules, the reads of the largest all at its front (78,412), those of the
// other two at the end. Neither room reaches everything; each of the three finds its place in one of them.
static void rooms_of_a_long_reservation() {
    const uintptr_t page = static_cast<uintptr_t>(getpagesize());
    constexpr uintptr_t kModules = 0xd024000, kRoom = 52 * kMiB;
    void* r = mmap(nullptr, 1024 * kMiB, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (r == MAP_FAILED) return check(false, "reserve 1 GiB");
    const uintptr_t modules = ((reinterpret_cast<uintptr_t>(r) + kMiB - 1) & ~(kMiB - 1)) + 400 * kMiB;
    add_stub_room(reinterpret_cast<void*>(modules + kModules), kRoom, true);
    add_stub_room(reinterpret_cast<void*>(modules - kRoom), kRoom, false);
    auto bytes = [&](size_t reads) { return (tpidrro::pool_words(reads) * 4 + page - 1) & ~(page - 1); };
    auto find = [&](uintptr_t off, uintptr_t size, size_t reads) {
        return reinterpret_cast<uintptr_t>(map_stub_pool(modules + off, modules + off + size, bytes(reads)));
    };
    check(find(0x10000, 0x32C000, 78412) == modules - bytes(78412), "reads at the front of 218 MB: the pool lies before them");
    check(find(0xC33C000, 0x60000, 9216) == modules + kModules, "reads at its end: the pool lies behind them");
    check(find(0xCF90000, 0x90000, 13612) == modules + kModules + bytes(9216), "and the next one after it");
}

int main() {
    stubs();
    signing();
    gaps();
    rooms();
    rooms_of_a_long_reservation();
    std::printf("%d/%d\n", g_n - g_bad, g_n);
    return g_bad ? 1 : 0;
}
