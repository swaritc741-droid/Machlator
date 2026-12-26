// runtime/core/heap_guard.cpp on the PC, linked with the same --wrap options as the APK (run_heap_guard_test.sh): damage
// done on purpose is found and named, sound use is not reported, and blocks of both allocators can be freed.
#include <malloc.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "core/heap_guard.hpp"
#include "core/mac_blocks.hpp"

namespace hg = machlator::core::heap_guard;

namespace {
char g_log[1 << 20];
size_t g_len = 0;
int g_addrs = 0, g_failed = 0;

void line(const char* l) {
    const size_t n = std::strlen(l);
    if (g_len + n < sizeof(g_log)) {
        std::memcpy(g_log + g_len, l, n + 1);
        g_len += n;
    }
}
void addr(uintptr_t, const char*) { ++g_addrs; }
void expect(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_failed;
}
bool logged(const char* t) { return std::strstr(g_log, t) != nullptr; }

// A system allocator as on some phones with Android 17: small blocks at multiples of 8 bytes only (issue 156). `worst`: all.
struct Badly {
    static inline bool worst = false;
    static inline int live = 0;
    struct Head { size_t size, back; };
    static void* put(size_t n, size_t shift) {
        auto* raw = static_cast<char*>(::aligned_alloc(16, (sizeof(Head) + shift + n + 31) / 16 * 16));
        char* u = raw + sizeof(Head) + shift;
        reinterpret_cast<Head*>(u)[-1] = {n, sizeof(Head) + shift};
        std::memset(u, 0xAA, n);
        ++live;
        return u;
    }
    static void* malloc(size_t n) { return put(n, worst || n <= 8 ? 8 : 0); }
    static void* calloc(size_t a, size_t b) {
        size_t n = 0;
        return __builtin_mul_overflow(a, b, &n) ? nullptr : std::memset(malloc(n), 0, n);
    }
    static void* realloc(void* p, size_t n) {
        if (!p) return malloc(n);
        if (n == 0) return free(p), nullptr;
        void* q = malloc(n);
        std::memcpy(q, p, std::min(n, static_cast<Head*>(p)[-1].size));
        free(p);
        return q;
    }
    static void free(void* p) {
        if (!p) return;
        --live;
        ::free(static_cast<char*>(p) - static_cast<Head*>(p)[-1].back);
    }
    static void* aligned(size_t n) { return put(n, 0); }
};

void blocks_of_a_mac() {
    namespace mac = machlator::core::mac_blocks;
    for (bool worst : {false, true}) {
        Badly::worst = worst;
        bool well = true, zero = true, kept = true;
        for (size_t n = 0; n < 300; ++n) {
            void* a = mac::make<Badly>(n);
            auto* b = static_cast<unsigned char*>(mac::make_zeroed<Badly>(n, 3));
            for (size_t i = 0; i < 3 * n; ++i) zero = zero && b[i] == 0;
            for (size_t i = 0; i < 3 * n; ++i) b[i] = static_cast<unsigned char>(i * 7);
            const size_t to = n % 2 ? n + 1 : 5 * n + 3;
            well = well && mac::lies_well(a) && mac::lies_well(b);
            b = static_cast<unsigned char*>(mac::resize<Badly>(b, to));
            for (size_t i = 0; i < std::min(3 * n, to); ++i) kept = kept && b[i] == static_cast<unsigned char>(i * 7);
            void* c = mac::resize<Badly>(nullptr, n);
            well = well && mac::lies_well(b) && mac::lies_well(c);
            Badly::free(a);
            Badly::free(b);
            Badly::free(c);
        }
        expect(well && zero && kept, worst ? "an allocator of multiples of 8: the game gets multiples of 16" : "only its small blocks so: the same");
        expect(mac::resize<Badly>(mac::make<Badly>(3), 0) == nullptr && Badly::live == 0, "every block of it is freed once");
        expect(mac::make_zeroed<Badly>(~size_t{0} / 2, 4) == nullptr, "a size past the end is refused");
    }
    bool well = true;
    std::vector<void*> own;
    for (size_t n = 0; n < 64; ++n) own.push_back(std::malloc(n % 9));
    for (void* p : own) well = well && mac::lies_well(p);
    for (void* p : own) std::free(p);
    expect(well, "the program's own malloc: multiples of 16");
    std::printf("     the system's: multiples of %d\n", hg::system_alignment());
}

void fresh() {
    g_len = 0;
    g_log[0] = '\0';
    g_addrs = 0;
}
template <class T>
T* hide(T* p) {  // the compiler must not see what these tests do to the block
    asm volatile("" : "+r"(p) : : "memory");
    return p;
}

void churn(unsigned seed) {
    std::vector<std::pair<unsigned char*, size_t>> have;
    for (int i = 0; i < 120000; ++i) {
        seed = seed * 1103515245u + 12345u;
        const unsigned r = seed >> 8;
        if (have.size() < 300 || (r & 1)) {
            const size_t n = r % 400;
            auto* p = static_cast<unsigned char*>(hide(std::malloc(n)));
            std::memset(p, static_cast<int>(n & 0xff), n);
            have.emplace_back(p, n);
        } else {
            auto& e = have[r % have.size()];
            if (r & 2) {
                const size_t n = r % 380;
                auto* q = static_cast<unsigned char*>(hide(std::realloc(e.first, n + 1)));
                for (size_t k = 0; k < std::min(n + 1, e.second); ++k) {
                    if (q[k] != (e.second & 0xff)) std::abort();
                }
                std::memset(q, static_cast<int>((n + 1) & 0xff), n + 1);
                e = {q, n + 1};
            } else {
                for (size_t k = 0; k < e.second; ++k) {
                    if (e.first[k] != (e.second & 0xff)) std::abort();
                }
                std::free(e.first);
                e = have.back();
                have.pop_back();
            }
        }
        if (have.size() > 2000) {
            for (auto& e : have) std::free(e.first);
            have.clear();
        }
    }
    for (auto& e : have) std::free(e.first);
}
}  // namespace

int main(int argc, char**) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);  // a crash does not take the lines before it along
    if (argc > 1) {  // as in the APK: the module's own thread checks while threads come and go
        expect(hg::start(&line, &addr), "start with the checking thread");
        for (unsigned round = 0; round < 30; ++round) {
            std::vector<std::thread> ts;
            for (unsigned t = 0; t < 4; ++t) ts.emplace_back(churn, round * 31u + t * 7919u + 1u);
            for (auto& t : ts) t.join();
        }
        expect(hg::check() == 0 && g_len == 0, "120 threads one after the other: no false report");
        return g_failed ? 1 : 0;
    }
    blocks_of_a_mac();
    void* early = hide(std::malloc(40));  // the system's, freed after the check started
    expect(!hg::owns(early), "nothing comes from the arena before the start");
    expect(hg::start(&line, &addr, /*thread=*/false), "start");
    std::free(early);

    void* p = hide(std::malloc(72));
    expect(hg::owns(p) && malloc_usable_size(p) == 72 && (reinterpret_cast<uintptr_t>(p) & 15) == 0, "a small block is the arena's");
    void* big = hide(std::malloc(4000));
    expect(!hg::owns(big), "a large one is not");
    std::free(big);
    std::free(p);
    auto* s = hide(new std::string(70, 'x'));
    expect(hg::owns(s->data()), "operator new reaches the arena too");
    delete s;
    expect(hg::check() == 0, "sound use is not reported");

    // The RoboCop crash: one zero byte at the start of a 72-byte block freed before.
    auto* c = static_cast<char*>(hide(std::malloc(72)));
    std::memset(c, 0x10, 72);
    std::free(c);
    c = hide(c);
    c[0] = 0;
    fresh();
    expect(hg::check() == 1 && logged("72-byte freed block") && logged("written after it was freed, 1 byte(s) from +0") &&
               logged("was 10 10") && logged("now 00 10") && logged("allocated by") && logged("freed by"),
           "a write into a freed block is named");
    expect(g_addrs >= 2, "with both call stacks");
    fresh();
    expect(hg::check() == 1 && g_len == 0, "and told once");

    // The other explanation: a terminating zero one byte past the end.
    c = static_cast<char*>(hide(std::malloc(80)));
    c = hide(c);
    c[80] = 0;
    fresh();
    expect(hg::check() == 2 && logged("80-byte live block") && logged("written past its end, 1 byte(s) from +80"),
           "a write past the end of a live block is named");
    std::free(c);
    c = static_cast<char*>(hide(std::malloc(33)));
    c[33] = 1;
    std::free(c);
    fresh();
    expect(hg::check() == 3 && logged("33-byte") && logged("from +33"), "past an odd size, found when it is freed");

    c = static_cast<char*>(hide(std::malloc(64)));
    c = hide(c);
    c[-1] = static_cast<char>(c[-1] + 1);
    fresh();
    expect(hg::check() == 4 && logged("written before its start"), "a write before the start is named");
    std::free(c);

    c = static_cast<char*>(hide(std::malloc(48)));
    std::free(c);
    std::free(hide(c));
    fresh();
    expect(hg::check() == 5 && logged("freed a second time") && logged("freed again by"), "a second free is named and does nothing");

    // Found also when the block leaves the queue of freed ones, without a check in between.
    c = static_cast<char*>(hide(std::malloc(200)));
    std::memset(c, 7, 200);
    std::free(c);
    c = hide(c);
    c[100] = 9;
    for (int i = 0; i < 200000; ++i) std::free(hide(std::malloc(200)));
    fresh();
    expect(hg::check() == 6 && logged("200-byte freed block") && logged("from +100"), "found when the block is used again");

    char* ln = static_cast<char*>(hide(std::malloc(8)));
    size_t cap = 8;
    char text[] = "a line that is longer than the buffer the caller brought along\n";
    FILE* f = fmemopen(text, sizeof(text) - 1, "r");
    // By its address, as the game's symbol table takes it (glibc's header inlines a direct call as __getdelim).
    const auto read_line = hide(&getline);
    const ssize_t got = read_line(&ln, &cap, f);
#if defined(__BIONIC__)  // linked statically: the libc's own realloc passes the check too
    const bool left = true;
#else
    const bool left = !hg::owns(ln);
#endif
    expect(got == 63 && left && std::strncmp(ln, "a line that", 11) == 0, "getline with a block of the arena");
    std::free(ln);
    std::fclose(f);

    void* z = hide(std::realloc(nullptr, 10));
    z = hide(std::realloc(z, 3000));
    expect(!hg::owns(z), "a block grows out of the arena");
    std::free(z);
    auto* cz = static_cast<unsigned char*>(hide(std::calloc(5, 13)));
    bool zero = true;
    for (int i = 0; i < 65; ++i) zero = zero && cz[i] == 0;
    expect(zero && hg::owns(cz), "calloc is zero");
    std::free(cz);

    uintptr_t regs[3] = {1, reinterpret_cast<uintptr_t>(cz) + 8, 0};
    fresh();
    hg::report_from_crash(regs, 3);
    expect(logged("lies at +8 of a FREED 65-byte block"), "the crash report says whose block a register points at");

    // A thread's own variables with the check on: the NDK's thread_local takes their memory from malloc.
    bool own = false;
    std::thread([&own] {
        thread_local int t_mine[40] = {7};
        own = hide(&t_mine[0])[0] == 7 && hg::owns(hide(std::malloc(24)));
    }).join();
    expect(own, "a new thread with thread_local variables");

    std::vector<std::thread> ts;
    for (unsigned t = 0; t < 6; ++t) ts.emplace_back(churn, t * 7919u + 1u);
    for (int i = 0; i < 40; ++i) {
        hg::check();
        usleep(5000);
    }
    for (auto& t : ts) t.join();
    expect(hg::check() == 6, "six threads, checked meanwhile: no false report");

    std::printf(g_failed ? "%d FAILED\n" : "all passed\n", g_failed);
    return g_failed ? 1 : 0;
}
