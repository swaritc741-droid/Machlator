// What the ways to keep x86's order of memory cost on each kind of core of this phone (speed_test.cpp, into the log only):
// the translator writes a load as ldapr and a store as stlr, and which stores that slows down differs from core to core.
#if defined(__aarch64__)
struct OrderCost {
    const char* name;
    void (*run)(uint8_t* memory, long times);  // eight accesses, or pairs of them, a time
};
#define MLR_EIGHT(x) x x x x x x x x
#define MLR_COST(NAME, BODY)                                                                                     \
    {NAME, +[](uint8_t* p, long n) {                                                                             \
         long at = 0;                                                                                            \
         __asm__ volatile("1:\n" MLR_EIGHT(BODY) "subs %[n], %[n], #1\nb.ne 1b\n"                               \
                          : [n] "+r"(n), [at] "+r"(at) : [p] "r"(p) : "x9", "x10", "x11", "x12", "memory", "cc"); \
     }}
// the next element of an array of 16 KB: its address in x10
#define MLR_NEXT(SIZE) "and x9, %[at], #0x3fff\nadd %[at], %[at], #" SIZE "\nadd x10, %[p], x9\n"
constexpr OrderCost kOrderCosts[] = {
    // a counter in memory
    MLR_COST("counter plain", "ldr w11, [%[p]]\nadd w11, w11, #1\nstr w11, [%[p]]\n"),
    MLR_COST("counter acquire+release", "ldapr w11, [%[p]]\nadd w11, w11, #1\nstlr w11, [%[p]]\n"),
    MLR_COST("counter plain+release", "ldr w11, [%[p]]\nadd w11, w11, #1\nstlr w11, [%[p]]\n"),
    MLR_COST("counter acquire+plain", "ldapr w11, [%[p]]\nadd w11, w11, #1\nstr w11, [%[p]]\n"),
    MLR_COST("counter acquire+barrier", "ldapr w11, [%[p]]\nadd w11, w11, #1\ndmb ishst\nstr w11, [%[p]]\n"),
    // an array written
    MLR_COST("write plain", MLR_NEXT("4") "str w9, [x10]\n"),
    MLR_COST("write release", MLR_NEXT("4") "stlr w9, [x10]\n"),
    MLR_COST("write barrier", MLR_NEXT("4") "dmb ishst\nstr w9, [x10]\n"),
    MLR_COST("write bytes plain", MLR_NEXT("1") "strb w9, [x10]\n"),
    MLR_COST("write bytes release", MLR_NEXT("1") "stlrb w9, [x10]\n"),
    // and read
    MLR_COST("read plain", MLR_NEXT("4") "ldr w11, [x10]\n"),
    MLR_COST("read acquire", MLR_NEXT("4") "ldapr w11, [x10]\n"),
    // one read and one written, 16 KB apart
    MLR_COST("copy plain", MLR_NEXT("8") "add x12, x10, #0x4000\nldr x11, [x10]\nstr x11, [x12]\n"),
    MLR_COST("copy acquire+release", MLR_NEXT("8") "add x12, x10, #0x4000\nldapr x11, [x10]\nstlr x11, [x12]\n"),
    MLR_COST("copy acquire+plain", MLR_NEXT("8") "add x12, x10, #0x4000\nldapr x11, [x10]\nstr x11, [x12]\n"),
    // what was written 32 bytes ago read again
    MLR_COST("reread plain", MLR_NEXT("8") "add x12, x10, #0x20\nldr x11, [x10]\nstr x11, [x12]\n"),
    MLR_COST("reread acquire+release", MLR_NEXT("8") "add x12, x10, #0x20\nldapr x11, [x10]\nstlr x11, [x12]\n"),
    // the barriers themselves
    MLR_COST("barriers of a loop", "dmb ishld\ndmb ishst\n"),
    MLR_COST("full barrier", "dmb ish\n"),
};
#undef MLR_NEXT
#undef MLR_COST
#undef MLR_EIGHT

double order_cost_of(const OrderCost& c, uint8_t* memory) {
    constexpr long kTimes = 6000;
    double best = 1e9;
    for (int i = 0; i < 6; ++i) {
        const auto from = own::side_nanoseconds();
        c.run(memory, kTimes);
        best = std::min(best, static_cast<double>(own::side_nanoseconds() - from) / (kTimes * 8));
    }
    return best;
}

// One core of each speed, the fastest last. The thread may run where it did afterwards.
std::string order_costs(const std::vector<std::pair<long, int>>& cores) {
    std::string out;
    cpu_set_t before;
    CPU_ZERO(&before);
    if (sched_getaffinity(0, sizeof(before), &before) != 0) return out;
    alignas(64) static uint8_t memory[0x8000 + 64];
    std::memset(memory, 1, sizeof(memory));
    long done = -1;
    for (const auto& [khz, core] : cores) {
        if (khz == done) continue;
        done = khz;
        cpu_set_t one;
        CPU_ZERO(&one);
        CPU_SET(core, &one);
        if (sched_setaffinity(0, sizeof(one), &one) != 0) continue;
        const auto warm = own::side_nanoseconds();  // the clock of an idle core rises first
        while (own::side_nanoseconds() - warm < 30000000) own::hashes(20000);
        char line[96];
        const auto from = own::side_nanoseconds();
        const auto sum = own::hashes(400000);
        std::snprintf(line, sizeof(line), "# order, core %d, up to %ld MHz (hash %.3f ns%s):", core, khz / 1000,
                      static_cast<double>(own::side_nanoseconds() - from) / 400000, sum ? "" : ".");
        out += line;
        for (const OrderCost& c : kOrderCosts) {
            std::snprintf(line, sizeof(line), " %s %.2f;", c.name, order_cost_of(c, memory));
            out += line;
        }
        out += "\n";
    }
    sched_setaffinity(0, sizeof(before), &before);
    return out;
}
#else
std::string order_costs(const std::vector<std::pair<long, int>>&) { return {}; }
#endif
