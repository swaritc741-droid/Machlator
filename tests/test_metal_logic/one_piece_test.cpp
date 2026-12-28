// Tests of runtime/graphics/metal/metal_runtime_one_piece.hpp with a shared file in memory in the place of the graphics
// driver's object. A program protects pages and writes while its memory is put together again: every write must be there
// afterwards, and every write into a protected page must have been refused.

#include "graphics/metal/metal_runtime_one_piece.hpp"

#include <signal.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

using namespace machlator::gfx::metal;

namespace {

int g_failed = 0, g_checks = 0;
void check(bool ok, int line) {
    ++g_checks;
    if (ok) return;
    std::printf("FAIL line %d\n", line);
    ++g_failed;
}
#define CHECK(x) check((x), __LINE__)

const size_t kPage = static_cast<size_t>(::getpagesize());
constexpr int kRw = PROT_READ | PROT_WRITE;

int shared_file(size_t size) {
    const int fd = static_cast<int>(::syscall(SYS_memfd_create, "object", 0));
    return fd >= 0 && ::ftruncate(fd, static_cast<off_t>(size)) == 0 ? fd : -1;
}

struct Line {
    uintptr_t lo, hi;
    int prot;
};
std::vector<Line> lines(uintptr_t lo, uintptr_t hi) {
    std::vector<Line> out;
    std::FILE* f = std::fopen("/proc/self/maps", "re");
    char text[512];
    Line l{};
    while (f && std::fgets(text, sizeof(text), f)) {
        if (range_of_line(text, l.lo, l.hi, l.prot) && l.hi > lo && l.lo < hi) out.push_back(l);
    }
    if (f) std::fclose(f);
    return out;
}

void lines_and_protections() {
    uintptr_t lo = 0, hi = 0;
    int prot = 0;
    CHECK(range_of_line("341ae00000-341ae04000 r--s 004d2000 00:17 1234   /dev/kgsl-3d0\n", lo, hi, prot));
    CHECK(lo == 0x341ae00000 && hi == 0x341ae04000 && prot == PROT_READ);
    CHECK(range_of_line("1000-2000 rwxp 00000000 00:00 0\n", lo, hi, prot) && prot == (PROT_READ | PROT_WRITE | PROT_EXEC));
    CHECK(range_of_line("1000-2000 ---p 00000000 00:00 0\n", lo, hi, prot) && prot == 0);
    CHECK(!range_of_line("", lo, hi, prot) && !range_of_line("1000-2000 r", lo, hi, prot) && !range_of_line("of a long path\n", lo, hi, prot));

    PageProtections p(0x10000, 0x18000, 0x1000);
    CHECK(p.parts().empty());
    p.set(0, 0x20000, kRw);  // cut to the range
    CHECK(p.parts().size() == 1 && p.parts()[0].lo == 0x10000 && p.parts()[0].hi == 0x18000);
    p.set(0x12000, 0x13000, PROT_READ);
    p.set(0x17000, 0x19000, PROT_READ);
    CHECK(p.parts().size() == 4 && p.parts()[1].lo == 0x12000 && p.parts()[1].hi == 0x13000 && p.parts()[3].prot == PROT_READ);
    p.set(0x12000, 0x13000, kRw);
    CHECK(p.parts().size() == 2 && p.parts()[0].hi == 0x17000);
    p.set(0x9000, 0x10000, PROT_READ);
    p.set(0x18000, 0x19000, kRw);
    CHECK(p.parts().size() == 2);
}

void a_piece_in_place() {
    const size_t pages = 64, size = pages * kPage;
    const int fd = shared_file(size);
    const MemoryObject o{fd, 0, size};
    auto* const own = static_cast<uint8_t*>(::mmap(nullptr, size, kRw, MAP_SHARED, fd, 0));
    const auto at = reinterpret_cast<uintptr_t>(own);
    for (size_t i = 0; i < pages; ++i) own[i * kPage] = static_cast<uint8_t>(i + 1);
    ::mprotect(own + 20 * kPage, 4 * kPage, PROT_READ);
    ::mprotect(own + 30 * kPage, kPage, PROT_NONE);
    const size_t from = 16 * kPage, len = 32 * kPage;
    PageProtections p(at + from, at + from + len, kPage);
    for (const Line& l : lines(at, at + size)) p.set(l.lo, l.hi, l.prot);
    CHECK(p.parts().size() == 5);
    {
        OnePiece whole(o, from, len, kPage);
        CHECK(whole.ready());
        own[17 * kPage + 5] = 99;  // written after the piece was mapped a second time
        CHECK(whole.move_to(p.parts()));
        CHECK(!whole.move_to(p.parts()));
    }
    std::vector<Line> now = lines(at + from, at + from + len);
    CHECK(now.size() == 5 && now[1].lo == at + 20 * kPage && now[1].hi == at + 24 * kPage && now[1].prot == PROT_READ);
    CHECK(now.size() == 5 && now[3].lo == at + 30 * kPage && now[3].prot == 0);
    ::mprotect(own + 30 * kPage, kPage, PROT_READ);
    bool same = own[17 * kPage + 5] == 99;
    for (size_t i = 0; i < pages; ++i) same &= own[i * kPage] == static_cast<uint8_t>(i + 1);
    CHECK(same);
    // Refused, with nothing changed: parts of another length, an unknown page, no object.
    PageProtections shorter(at, at + 3 * kPage, kPage), unknown(at, at + len, kPage);
    shorter.set(at, at + size, kRw);
    OnePiece again(o, 0, len, kPage), none({-1, 0, size}, 0, len, kPage);
    CHECK(!again.move_to(shorter.parts()) && !again.move_to(unknown.parts()) && !none.ready());
    CHECK(own[0] == 1);
    ::munmap(own, size);
    ::close(fd);
}

// The program: threads write into pages at random; a page is protected now and then, and the fault handler opens it again
// and counts. As nxnative's tracker, every page's number of writes since its protection must be known.
constexpr size_t kPages = 512;
uint8_t* g_mem = nullptr;
std::mutex g_lock;  // the runtime's g_mtx
std::atomic<uint32_t> g_state[kPages];  // 1 = protected
std::atomic<uint64_t> g_faults{0}, g_strange{0};
std::vector<PageProtections::Part>* g_noted = nullptr;  // changes made while a piece is on its way
bool g_too_many = false;  // more of them than there is room for: the piece is given up, as the runtime does

void set_page(size_t i, int prot) {  // g_lock held
    ::mprotect(g_mem + i * kPage, kPage, prot);
    const uintptr_t at = reinterpret_cast<uintptr_t>(g_mem) + i * kPage;
    if (!g_noted) return;
    if (g_noted->size() < g_noted->capacity()) g_noted->push_back({at, at + kPage, prot});
    else g_too_many = true;
}
void on_segv(int, siginfo_t* info, void*) {
    const auto a = reinterpret_cast<uintptr_t>(info->si_addr), b = reinterpret_cast<uintptr_t>(g_mem);
    if (a < b || a >= b + kPages * kPage) _exit(3);
    const size_t i = (a - b) / kPage;
    std::lock_guard lock(g_lock);
    if (g_state[i].load() == 1) {
        g_state[i].store(0);
        g_faults.fetch_add(1);
        set_page(i, kRw);
    } else {
        g_strange.fetch_add(1);  // another thread's fault opened it just now
    }
}

void while_a_program_writes() {
    const size_t size = kPages * kPage;
    const int fd = shared_file(size);
    const MemoryObject o{fd, 0, size};
    g_mem = static_cast<uint8_t*>(::mmap(nullptr, size, kRw, MAP_SHARED, fd, 0));
    const auto at = reinterpret_cast<uintptr_t>(g_mem);
    struct sigaction sa {}, old {};
    sa.sa_sigaction = on_segv;
    sa.sa_flags = SA_SIGINFO;
    ::sigaction(SIGSEGV, &sa, &old);
    constexpr int kThreads = 3;
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> unseen{0};
    std::vector<std::thread> writers;
    // Each thread has words of its own in every page: what it wrote last must be there.
    for (int t = 0; t < kThreads; ++t) {
        writers.emplace_back([&, t] {
            std::mt19937 rng(static_cast<unsigned>(t + 1));
            std::vector<uint32_t> last(kPages, 0);
            uint32_t n = 0;
            while (!stop.load(std::memory_order_relaxed)) {
                const size_t i = rng() % kPages;
                auto* const w = reinterpret_cast<std::atomic<uint32_t>*>(g_mem + i * kPage + 64 * static_cast<size_t>(t));
                if (w->load(std::memory_order_relaxed) != last[i]) unseen.fetch_add(1);
                w->store(last[i] = ++n, std::memory_order_relaxed);
            }
            for (size_t i = 0; i < kPages; ++i) {
                if (*reinterpret_cast<uint32_t*>(g_mem + i * kPage + 64 * static_cast<size_t>(t)) != last[i]) unseen.fetch_add(1);
            }
        });
    }
    // Protects pages and looks after a while: a page still marked as protected must hold what it held then.
    std::atomic<uint64_t> missed{0};
    std::thread protector([&] {
        std::mt19937 rng(77);
        while (!stop.load(std::memory_order_relaxed)) {
            const size_t i = rng() % kPages;
            {
                std::lock_guard lock(g_lock);
                if (g_state[i].load() == 0) {
                    g_state[i].store(1);
                    set_page(i, PROT_READ);
                }
            }
            std::vector<uint32_t> a(kThreads), b(kThreads);
            const auto look = [&](std::vector<uint32_t>& v) {
                for (int t = 0; t < kThreads; ++t) {
                    v[static_cast<size_t>(t)] = reinterpret_cast<std::atomic<uint32_t>*>(g_mem + i * kPage + 64 * static_cast<size_t>(t))->load();
                }
            };
            look(a);
            for (int k = 0; k < 50; ++k) sched_yield();
            look(b);
            std::lock_guard lock(g_lock);
            if (g_state[i].load() == 1 && a != b) {
                // The protection is there for every thread once mprotect has returned.
                missed.fetch_add(1);
            }
        }
    });
    std::mt19937 rng(5);
    int moves = 0, rounds = 0, given_up = 0;
    size_t wrong = 0;
    // On a busy computer 400 rounds may be over before the writers have met the protection often enough.
    for (; rounds - given_up < 400 || (g_faults.load() <= 100 && rounds < 20000); ++rounds) {
        const size_t first = (rng() % (kPages / 64)) * 64, n = 64;
        const uintptr_t lo = at + first * kPage, hi = lo + n * kPage;
        PageProtections p(lo, hi, kPage);
        std::vector<PageProtections::Part> noted;
        noted.reserve(1u << 16);
        {
            std::lock_guard lock(g_lock);
            g_noted = &noted;
            g_too_many = false;
        }
        for (const Line& l : lines(lo, hi)) p.set(l.lo, l.hi, l.prot);  // without the lock, as the runtime
        OnePiece whole(o, first * kPage, n * kPage, kPage);
        std::lock_guard lock(g_lock);
        g_noted = nullptr;
        for (const auto& c : noted) p.set(c.lo, c.hi, c.prot);
        // The list of the mappings is read piece by piece while others change them: once in some 200,000 rounds a page is not
        // in it. The runtime leaves such a piece as it is (join_piece), and so does this.
        if (g_too_many || p.parts().empty()) {
            ++given_up;
            continue;
        }
        // What was read, with the changes noted since, is what the program believes.
        for (const auto& part : p.parts()) {
            for (uintptr_t a = part.lo; a < part.hi; a += kPage) {
                wrong += (g_state[(a - at) / kPage].load() == 1) != (part.prot == PROT_READ);
            }
        }
        moves += whole.move_to(p.parts());
    }
    stop.store(true);
    for (auto& t : writers) t.join();
    protector.join();
    ::sigaction(SIGSEGV, &old, nullptr);
    if (moves != rounds - given_up || wrong != 0) {
        std::printf("%d of %d pieces moved, %d given up, %zu pages with another protection\n", moves, rounds, given_up, wrong);
    }
    CHECK(moves == rounds - given_up && wrong == 0);
    CHECK(given_up <= 4 + rounds / 100);
    CHECK(unseen.load() == 0);
    CHECK(missed.load() == 0);
    CHECK(g_faults.load() > 100);
    ::munmap(g_mem, size);
    ::close(fd);
}

}  // namespace

int main() {
    lines_and_protections();
    a_piece_in_place();
    while_a_program_writes();
    std::printf("one_piece: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
