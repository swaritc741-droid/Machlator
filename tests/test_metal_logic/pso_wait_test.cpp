// runtime/graphics/metal/metal_runtime_pso_wait.hpp: background pipeline builds, and who waits for them.
#include "graphics/metal/metal_runtime_pso_wait.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <vector>

using namespace machlator::gfx::metal;

namespace {
std::atomic<int> g_failed{0};
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_failed;
}

struct Build {
    std::shared_ptr<int> held;  // stands for the functions a build holds
    int value = 0;
    std::atomic<bool>* begun = nullptr;
    std::atomic<bool>* go = nullptr;  // the build ends when this is set
};
using Pool = CompilePool<Build, int>;
std::atomic<int> g_published{0}, g_discarded{0}, g_owner_hits{0};
std::atomic<int> g_order[8], g_order_n{0};
std::vector<std::thread>* g_threads = nullptr;
int g_thread_count = 2;

int compile(Build& b) {
    if (b.begun) *b.begun = true;
    while (b.go && !*b.go) std::this_thread::yield();
    const int n = g_order_n++;
    if (n < 8) g_order[n] = b.value;
    return b.value;
}
void published(Build&, void* owner) {
    ++g_published;
    if (owner) ++*static_cast<std::atomic<int>*>(owner);
}
void discard(int) { ++g_discarded; }
void start_threads(Pool& pool) {
    for (int i = 0; i < g_thread_count; ++i) g_threads->emplace_back([&pool, i] { pool.work(static_cast<uint32_t>(i)); });
}
const Pool::Hooks kHooks{&compile, &published, &discard, &start_threads};

struct Run {
    std::vector<std::thread> threads;
    Pool pool{kHooks};
    explicit Run(int n) {
        g_threads = &threads;
        g_thread_count = n;
        g_published = g_discarded = g_order_n = 0;
    }
    ~Run() {
        pool.stop(std::chrono::milliseconds(10000));
        for (auto& t : threads) t.join();
    }
};
struct Zeroed {  // a slot in calloc'ed memory, as in a pipeline state object
    Pool::Slot* s = static_cast<Pool::Slot*>(std::calloc(1, sizeof(Pool::Slot)));
    ~Zeroed() { std::free(s); }
};
void until(const std::atomic<bool>& b) {
    while (!b) std::this_thread::yield();
}

// A build that says how urgent it is (late_pipelines.cpp).
struct Ranked {
    int value = 0;
    const std::atomic<uint64_t>* urgent = nullptr;
    BuildRank at = BuildRank::kCount;
    uint64_t urgency() const { return *urgent; }
    void begun(BuildRank r) { at = r; }
};
using RankedPool = CompilePool<Ranked, int>;
std::atomic<bool> g_ranked_go{false};
std::atomic<int> g_ranked_now{0}, g_ranked_most{0};
std::mutex g_ranked_mtx;
std::vector<std::pair<int, BuildRank>> g_ranked;  // in the order they were begun by the one thread
int compile_ranked(Ranked& b) {
    const int now = ++g_ranked_now;
    int most = g_ranked_most;
    while (now > most && !g_ranked_most.compare_exchange_weak(most, now)) {}
    {
        std::lock_guard lock(g_ranked_mtx);
        g_ranked.push_back({b.value, b.at});
    }
    while (!g_ranked_go) std::this_thread::yield();
    --g_ranked_now;
    return b.value;
}

// A build that says how much there is to compile.
struct Sized {
    int value = 0;
    uint64_t words = 0;
    std::atomic<bool>* begun = nullptr;
    std::atomic<bool>* go = nullptr;
    uint64_t size() const { return words; }
};
using SizedPool = CompilePool<Sized, int>;
int compile_sized(Sized& b) {
    if (b.begun) *b.begun = true;
    while (b.go && !*b.go) std::this_thread::sleep_for(std::chrono::microseconds(200));
    return b.value;
}
struct SizedRun {
    std::vector<std::thread> threads;
    SizedPool pool{SizedPool::Hooks{&compile_sized, [](Sized&, void*) {}, [](int) {}, [](SizedPool&) {}}};
    SizedRun(int n, uint32_t usual) {
        pool.set_limits(usual, static_cast<uint32_t>(n));
        for (int i = 0; i < n; ++i) threads.emplace_back([this, i] { pool.work(static_cast<uint32_t>(i)); });
    }
    ~SizedRun() {
        pool.stop(std::chrono::milliseconds(10000));
        for (auto& t : threads) t.join();
    }
};
void a_moment() { std::this_thread::sleep_for(std::chrono::milliseconds(40)); }
}  // namespace

// The small builds do not wait behind the ones that take seconds.
void test_long_builds() {
    using std::chrono::milliseconds;
    {
        SizedRun r(5, 2);
        r.pool.set_long_build(std::chrono::hours(1));
        std::atomic<bool> begun[8]{}, go[8]{};
        SizedPool::Slot s[8]{};
        const uint64_t words[8] = {60000, 50000, 40000, 0, 3000, 2000, 3000, 900};
        const auto submit = [&](int i) { r.pool.submit(s[i], Sized{i + 1, words[i], &begun[i], &go[i]}, nullptr, true); };
        submit(0);
        submit(1);
        until(begun[0]);
        until(begun[1]);
        for (int i = 2; i < 7; ++i) submit(i);
        r.pool.missing(s[2], BuildRank::kWanted);
        r.pool.missing(s[5], BuildRank::kWanted);
        a_moment();
        check(r.pool.stats.running == 2 && r.pool.long_builds().n == 0, "two threads of five build: the others wait behind them");
        r.pool.set_long_build(milliseconds(1));
        until(begun[5]);
        a_moment();
        check(r.pool.stats.beside == 1 && !begun[2] && !begun[3] && !begun[4] && !begun[6],
              "both take long: one more thread does a small one that a draw lacks, not the large one, and no second");
        check(r.pool.long_builds().n == 3 && r.pool.long_builds().size == 60000 && r.pool.long_builds().oldest >= milliseconds(1),
              "the log can say what takes so long");
        submit(7);
        until(begun[7]);
        a_moment();
        check(!begun[4] && !begun[6], "that one takes long as well: beside it only what is much smaller again");
        go[7] = go[5] = true;
        until(begun[4]);
        go[4] = true;
        until(begun[6]);
        go[6] = true;
        while (s[4].pending() || s[6].pending()) std::this_thread::yield();
        a_moment();
        check(r.pool.stats.beside == 4 && r.pool.stats.by_pool == 4 + 2 && !begun[2] && !begun[3],
              "then the other small ones; the large one and the one of unknown size wait");
        r.pool.missing(s[3], BuildRank::kNeeded);
        until(begun[3]);
        check(r.pool.stats.beside == 4, "what a pass needs is built whatever its size, and is not counted as a small one");
        for (auto& g : go) g = true;
        bool all = true;
        for (int i = 0; i < 8; ++i) all = r.pool.wait(s[i]) == i + 1 && all;
        check(all, "all are there in the end");
    }
    {
        // The game loads, so all three threads may build: the third takes the small ones first, then the large one.
        SizedRun r(3, 2);
        r.pool.set_long_build(milliseconds(1));
        r.pool.hurry(true);
        std::atomic<bool> begun[4]{}, go[4]{};
        SizedPool::Slot s[4]{};
        const uint64_t words[4] = {60000, 60000, 50000, 100};
        std::atomic<bool> held_begun{false}, held_go{false};
        SizedPool::Slot held{};
        r.pool.submit(held, Sized{9, 0, &held_begun, &held_go}, nullptr, true);
        until(held_begun);
        for (int i = 0; i < 2; ++i) r.pool.submit(s[i], Sized{i + 1, words[i], &begun[i], &go[i]}, nullptr, true);
        until(begun[0]);
        until(begun[1]);
        for (int i = 2; i < 4; ++i) r.pool.submit(s[i], Sized{i + 1, words[i], &begun[i], &go[i]}, nullptr, true);
        a_moment();
        check(!begun[2] && !begun[3], "three threads, three builds");
        held_go = true;
        until(begun[3]);
        a_moment();
        check(!begun[2], "the small one goes ahead of the large one that was there before it");
        go[3] = true;
        until(begun[2]);
        check(r.pool.stats.running == 3, "then the large one: no thread stands idle while the game loads");
        for (auto& g : go) g = true;
        for (int i = 0; i < 4; ++i) check(r.pool.wait(s[i]) == i + 1, "built");
    }
    {
        // Every build counts as long: each is still done once, and the end comes.
        SizedRun r(4, 2);
        r.pool.set_long_build(std::chrono::nanoseconds(0));
        std::vector<SizedPool::Slot> s(4000);
        unsigned x = 99;
        for (size_t i = 0; i < s.size(); ++i) {
            x = x * 1103515245u + 12345u;
            r.pool.submit(s[i], Sized{static_cast<int>(i) + 1, (x >> 12) % 5000}, nullptr, true);
            if (x >> 30 == 1) r.pool.missing(s[i], BuildRank::kWanted);
            if (x >> 28 == 0) r.pool.missing(s[i], BuildRank::kNeeded);
        }
        while (r.pool.busy()) std::this_thread::yield();
        bool all = true;
        for (size_t i = 0; i < s.size(); ++i) all = all && !s[i].pending() && s[i].value == static_cast<int>(i) + 1;
        check(all && r.pool.stats.by_pool == 4000, "4000 of all sizes: each built once");
    }
}

void test_ahead_rule() {
    constexpr int64_t kS = 1'000'000'000;
    check(!AheadRule::stands(0, 0, 100 * kS) && AheadRule::stands(1, 0, 100 * kS), "the game stands while a dispatch waits");
    check(AheadRule::stands(0, 100 * kS, 100 * kS + kS / 2) && !AheadRule::stands(0, 100 * kS, 102 * kS), "and for a second after a long wait");
    // Log 190210, 19:02:44: ten kernels waited for one after another, all made within 1.5 s, among others of 30 s before.
    const std::vector<int64_t> made{10, 11, 12, 40, 41, 42, 43, 70, 71};
    const auto at = [&made](size_t i) { return made[i] * kS; };
    check(AheadRule::pick(made.size(), 41 * kS, at) == 4, "the one made with what the game waits for");
    std::vector<int64_t> left = made;
    std::vector<int64_t> order;
    while (!left.empty()) {
        const size_t i = AheadRule::pick(left.size(), 41 * kS, [&left](size_t k) { return left[k] * kS; });
        order.push_back(left[i]);
        left.erase(left.begin() + static_cast<std::ptrdiff_t>(i));
    }
    check(order[0] == 41 && order[1] + order[2] == 82 && order[3] == 43 && order.back() == 10, "its neighbours next, the far ones last");
    check(AheadRule::pick(made.size(), 0, at) == 8 && AheadRule::pick(1, 0, at) == 0, "nobody waits: the newest");
    check(AheadRule::rest_ns(0, kS) == 0 && AheadRule::rest_ns(2, kS) == 0 && AheadRule::rest_ns(3, kS) == kS && AheadRule::rest_ns(4, kS) == 2 * kS,
          "a hot phone rests at least as long as it worked");
}

int main() {
    test_ahead_rule();
    test_long_builds();
    {
        Run r(2);
        Zeroed a;
        check(!a.s->pending() && r.pool.wait(*a.s) == 0, "zeroed memory is a slot without a value");
        check(!r.pool.submit(*a.s, Build{nullptr, 5}, nullptr, false) && a.s->pending(),
              "a build that is not for the background");
        check(r.pool.wait(*a.s) == 5 && !a.s->pending(), "is done by the thread that waits");
        check(r.threads.empty() && r.pool.stats.by_caller == 1 && g_published == 1, "and starts no threads");
    }
    {
        Run r(1);
        std::atomic<bool> begun{false}, go{false};
        Zeroed a, b, c, d, n;
        std::atomic<int> owner{0};
        r.pool.submit(*a.s, Build{nullptr, 1, &begun, &go}, &owner, true);
        until(begun);
        check(r.pool.missing(*a.s, BuildRank::kWanted) && r.pool.missing(*a.s, BuildRank::kNeeded), "still being built");
        check(!r.pool.wait_for(*a.s, 1000), "waiting for a moment ends without it");
        check(!r.pool.take_over(*a.s), "a build that has begun is not taken over");
        {
            Zeroed e;
            check(r.pool.submit(*e.s, Build{nullptr, 9, nullptr, nullptr}, nullptr, true), "the only thread is busy");
            check(r.pool.take_over(*e.s) && !e.s->pending() && e.s->value == 9 && r.pool.take_over(*e.s),
                  "so the thread that needs the next one builds it");
            g_order_n = 0;
        }
        r.pool.submit(*b.s, Build{nullptr, 2}, nullptr, true);
        r.pool.submit(*c.s, Build{nullptr, 3}, nullptr, true);
        r.pool.submit(*d.s, Build{nullptr, 4}, nullptr, true);
        r.pool.submit(*n.s, Build{nullptr, 5}, nullptr, true);
        check(r.pool.missing(*d.s, BuildRank::kWanted), "a draw is left out for want of the fourth");
        check(r.pool.missing(*n.s, BuildRank::kWanted) && r.pool.missing(*n.s, BuildRank::kNeeded) &&
                  r.pool.missing(*n.s, BuildRank::kWanted), "a pass cannot end without the last");
        check(r.pool.stats.queued == 4 && r.pool.stats.wanted == 2 && r.pool.unfinished() == 5, "four wait, two of them asked for");
        go = true;
        check(r.pool.wait(*a.s) == 1 && owner == 1, "a waiting thread gets the value, the owner is told");
        while (b.s->pending() || c.s->pending() || d.s->pending() || n.s->pending()) std::this_thread::yield();
        check(g_order[0] == 1 && g_order[1] == 5 && g_order[2] == 4 && g_order[3] == 2 && g_order[4] == 3,
              "the needed one went first, then the wanted one, then the others in turn");
        check(!r.pool.missing(*d.s, BuildRank::kWanted) && d.s->value == 4 && r.pool.wait_for(*d.s, 1), "and they are there");
    }
    {
        // Of those draws are left out for, the one most of them lack goes first, not the oldest.
        Run r(1);
        std::atomic<bool> begun{false}, go{false};
        Zeroed a, s[4];
        r.pool.submit(*a.s, Build{nullptr, 1, &begun, &go}, nullptr, true);
        until(begun);
        for (int i = 0; i < 4; ++i) r.pool.submit(*s[i].s, Build{nullptr, i + 2}, nullptr, true);
        const int draws[4] = {1, 9, 3, 0};
        for (int i = 0; i < 4; ++i) {
            for (int k = 0; k < draws[i]; ++k) r.pool.missing(*s[i].s, BuildRank::kWanted);
        }
        check(r.pool.stats.wanted == 3 && r.pool.stats.queued == 4, "draws lack three of the four");
        go = true;
        for (auto& z : s) {
            while (z.s->pending()) std::this_thread::yield();
        }
        check(g_order[1] == 3 && g_order[2] == 4 && g_order[3] == 2 && g_order[4] == 5, "nine draws, three, one, none");
        check(r.pool.stats.wanted_done == 3 && r.pool.stats.wanted_ns >= r.pool.stats.wanted_max_ns && r.pool.stats.wanted_max_ns > 0,
              "and the time until they came is counted");
        r.pool.submit(*s[0].s, Build{nullptr, 6}, nullptr, true);
        check(s[0].s->asks == 0 && r.pool.wait(*s[0].s) == 6 && r.pool.stats.wanted_done == 3, "a new build starts anew");
    }
    {
        // Releasing the owner never waits.
        Run r(1);
        std::atomic<bool> begun{false}, go{false};
        auto held = std::make_shared<int>(1);
        Zeroed b;
        {
            Zeroed a;
            r.pool.submit(*a.s, Build{held, 1, &begun, &go}, nullptr, true);
            until(begun);
            r.pool.submit(*b.s, Build{held, 2}, nullptr, true);
            check(held.use_count() == 3, "both builds hold what they need");
            r.pool.cancel(*b.s);
            check(!b.s->pending() && held.use_count() == 2, "a queued build is dropped and lets go of it");
            r.pool.cancel(*a.s);
            check(!a.s->pending() && a.s->value == 0, "a running one is left to itself");
        }
        go = true;
        while (held.use_count() != 1) std::this_thread::yield();
        check(g_discarded == 1 && g_published == 0, "its value is discarded");
        r.pool.submit(*b.s, Build{nullptr, 7}, nullptr, true);
        check(r.pool.wait(*b.s) == 7, "the slot can be used again");
    }
    {
        Run r(1);
        std::atomic<bool> begun{false}, go{false};
        Zeroed a, b;
        r.pool.submit(*a.s, Build{nullptr, 1, &begun, &go}, nullptr, true);
        until(begun);
        r.pool.submit(*b.s, Build{nullptr, 2}, nullptr, true);
        std::thread t([&] {
            while (b.s->pending()) std::this_thread::yield();
            go = true;
        });
        check(r.pool.stop(std::chrono::milliseconds(10000)) == 1, "stop drops what has not begun");
        t.join();
        check(!b.s->pending() && b.s->value == 0 && !a.s->pending() && a.s->value == 1, "and waits for what has");
        check(!r.pool.submit(*b.s, Build{nullptr, 3}, nullptr, true), "afterwards no thread does it");
        check(r.pool.wait(*b.s) == 3, "the caller builds");
    }
    {
        // Many pipeline states made, drawn with and released by several threads at once.
        Run r(3);
        std::atomic<int> wrong{0};
        std::vector<std::thread> game;
        for (int t = 0; t < 4; ++t) {
            game.emplace_back([&r, &wrong, t] {
                unsigned x = 1234u + static_cast<unsigned>(t);
                for (int i = 1; i <= 3000; ++i) {
                    x = x * 1103515245u + 12345u;
                    Zeroed s;
                    r.pool.submit(*s.s, Build{std::make_shared<int>(i), i}, &g_owner_hits, (x >> 8) % 5 != 0);
                    switch ((x >> 16) % 4) {
                        case 0: if (r.pool.wait(*s.s) != i) ++wrong; break;
                        case 1:
                            for (int k = 0; k < 20; ++k) {
                                if (!r.pool.missing(*s.s, (x >> 20) % 2 ? BuildRank::kNeeded : BuildRank::kWanted)) {
                                    if (s.s->value != i) ++wrong;
                                    break;
                                }
                            }
                            break;
                        case 2: if (r.pool.wait_for(*s.s, 20000) && s.s->value != i) ++wrong; break;
                        default: break;
                    }
                    r.pool.cancel(*s.s);
                }
            });
        }
        for (auto& t : game) t.join();
        check(wrong == 0, "four threads, 12 000 pipeline states: every value read is the right one");
    }
    {
        // Several threads draw with one state.
        Run r(2);
        std::atomic<int> wrong{0};
        for (int i = 1; i <= 300; ++i) {
            Zeroed s;
            r.pool.submit(*s.s, Build{nullptr, i}, nullptr, i % 2 == 0);
            std::vector<std::thread> t;
            for (int k = 0; k < 3; ++k) t.emplace_back([&] { if (r.pool.wait(*s.s) != i) ++wrong; });
            for (auto& x : t) x.join();
        }
        check(wrong == 0 && r.pool.stats.by_caller + r.pool.stats.by_pool == 300, "each is built once");
    }
    {
        // Two of the four threads build as a rule, all of them while a draw waits.
        Run r(4);
        r.pool.set_limits(2, 4);
        std::atomic<bool> begun[7]{}, go[7]{};
        Zeroed s[7];
        check(!r.pool.busy(), "nothing to build: idle");
        for (int i = 0; i < 7; ++i) r.pool.submit(*s[i].s, Build{nullptr, i + 1, &begun[i], &go[i]}, nullptr, true);
        until(begun[0]);
        until(begun[1]);
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        check(r.pool.busy() && !begun[2] && r.pool.stats.running == 2, "four threads, two build");
        std::thread draw([&] { if (r.pool.wait(*s[0].s) != 1) ++g_failed; });
        until(begun[2]);
        until(begun[3]);
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        check(!begun[4] && r.pool.stats.running == 4, "a draw waits: four");
        go[0] = true;
        draw.join();
        go[1] = go[2] = go[3] = true;
        until(begun[4]);
        until(begun[5]);
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        check(!begun[6] && r.pool.stats.running == 2, "it has its pipeline: back to two");
        go[4] = go[5] = go[6] = true;
        for (int i = 1; i < 7; ++i) {
            if (r.pool.wait(*s[i].s) != i + 1) ++g_failed;
        }
        while (r.pool.busy()) std::this_thread::yield();
        check(r.pool.stats.by_pool + r.pool.stats.by_caller == 7 && r.pool.stats.stood_ns >= r.pool.stats.wait_ns,
              "every build is done once, and the time stood is counted");
    }
    {
        // Nobody stands yet, but a pass will: the other threads begin as soon as its builds are queued.
        Run r(3);
        r.pool.set_limits(1, 3);
        std::atomic<bool> begun[5]{}, go{false};
        Zeroed s[5];
        for (int i = 0; i < 5; ++i) r.pool.submit(*s[i].s, Build{nullptr, i + 1, &begun[i], &go}, nullptr, true);
        until(begun[0]);
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        check(!begun[1] && r.pool.missing(*s[3].s, BuildRank::kWanted) && !begun[3], "a draw left out: one thread goes on");
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        check(!begun[3] && r.pool.missing(*s[4].s, BuildRank::kNeeded), "a pass needs the last one");
        until(begun[4]);
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        check(r.pool.stats.running == 2 && !begun[3], "a second thread builds it, and no more than that");
        r.pool.hurry(true);
        until(begun[3]);
        check(r.pool.stats.running == 3 && !begun[1], "the game loads: all threads");
        r.pool.hurry(false);
        go = true;
        for (int i = 0; i < 5; ++i) {
            if (r.pool.wait(*s[i].s) != i + 1) ++g_failed;
        }
    }
    {
        // A pass lacks four pipelines: two are being built, the other two are built by the thread that waits.
        Run r(2);
        std::atomic<bool> begun[2]{}, go{false}, done{false};
        Zeroed s[5];
        for (int i = 0; i < 2; ++i) r.pool.submit(*s[i].s, Build{nullptr, i + 1, &begun[i], &go}, nullptr, true);
        until(begun[0]);
        until(begun[1]);
        g_order_n = 0;
        for (int i = 2; i < 5; ++i) r.pool.submit(*s[i].s, Build{nullptr, i + 1}, nullptr, true);
        Pool::Slot* const lacks[]{s[0].s, s[3].s, s[1].s, s[2].s, s[3].s};
        std::thread pass([&] {
            r.pool.wait_all(lacks, std::size(lacks));
            done = true;
        });
        while (s[2].s->pending() || s[3].s->pending()) std::this_thread::yield();
        check(g_order[0] == 4 && g_order[1] == 3 && !done && s[4].s->pending(), "it builds its own in turn, and no other's");
        go = true;
        pass.join();
        bool all = true;
        for (int i = 0; i < 4; ++i) all = all && !s[i].s->pending() && s[i].s->value == i + 1;
        check(all && r.pool.stats.waits == 1 && r.pool.stats.by_caller == 2 && r.pool.stats.waiting == 0, "and waits for the others");
        check(r.pool.wait(*s[4].s) == 5, "the last one is built as well");
    }
    {
        constexpr int64_t ms = PsoCreateWait::kMs;
        PsoCreateWait w;
        w.start = 10000 * ms;
        check(w.more(w.start, 0, 16 * ms, false) > 0 && w.more(w.start + 5000 * ms, 0, 16 * ms, false) > 0,
              "before the first frame, all threads busy: waits");
        check(w.more(w.start + 4000 * ms, w.start - 2000 * ms, 16 * ms, false) > 0, "while loading: the same");
        check(w.more(w.start, 0, 16 * ms, true) == 0 && w.more(w.start + 1 * ms, w.start - 2000 * ms, 16 * ms, true) == 0,
              "a thread is free: returns, and the next one is built beside it");
        check(w.more(w.start + 10 * ms, w.start + 2 * ms, 16 * ms, true) > 0, "frames keep coming: waits");
        check(w.more(w.start + 26 * ms, w.start, 16 * ms, true) == 0, "a frame is late at 60 fps: returns");
        check(w.more(w.start + 60 * ms, w.start, 50 * ms, true) > 0 && w.more(w.start + 76 * ms, w.start, 50 * ms, true) == 0,
              "late is measured by the game's own speed");
        check(w.more(w.start + 151 * ms, w.start, 1000 * ms, true) == 0, "but never more than 150 ms");
        check(w.more(w.start + 20 * ms, w.start - 4 * ms, 16 * ms, true) <= 1 * ms, "it looks again when the frame would be late");
        check(w.more(w.start + 100 * ms, w.start + 99 * ms, 16 * ms, true) > 0, "frames that start again: waits again");
        check(w.loading(0) && w.loading(w.start - 2000 * ms) && !w.loading(w.start - 100 * ms) && !w.loading(w.start + 5 * ms),
              "loading: no frame yet, or none for long when the call began");
        w.draws = true;
        check(!w.loading(0), "the drawing thread is never loading");
        check(w.more(w.start, w.start - 5 * ms, 16 * ms, true) > 0 && w.more(w.start + 4 * ms, w.start - 5 * ms, 16 * ms, true) == 0,
              "the drawing thread waits only as long as a cached pipeline takes");
        w.not_cached = true;
        check(w.more(w.start, w.start - 5 * ms, 16 * ms, true) == 0, "and not at all for a real compile");
        w.draws = false;
        w.for_draw = true;
        check(w.loading(0) && w.more(w.start, 0, 16 * ms, true) == 0 && w.more(w.start, 0, 16 * ms, false) > 0,
              "a program that makes pipelines for its draws: before its first frame as every other");
        check(!w.loading(w.start - 5000 * ms) && w.more(w.start, w.start - 5000 * ms, 16 * ms, false) == 0,
              "then a frame that is seconds late is no loading: the call returns, whether a thread is free or not");
        check(w.more(w.start, w.start - 2 * ms, 16 * ms, true) == 0, "nor does it wait while frames keep coming");
        w.not_cached = false;
        check(w.more(w.start + 1 * ms, w.start - 2 * ms, 16 * ms, true) > 0 && w.more(w.start + 4 * ms, w.start - 2 * ms, 16 * ms, true) == 0,
              "what the driver may have in its cache gets the time for it");
    }
    {
        PassHistory h;
        check(!h.redrawn(10, 1, 7, true) && !h.redrawn(10, 1, 7, false) && !h.redrawn(11, 1, 7, true), "a new pass: not yet");
        check(h.redrawn(12, 1, 7, true) && h.redrawn(12, 1, 7, false), "in its third frame: redrawn");
        check(!h.redrawn(12, 2, 7, false) && !h.redrawn(13, 2, 7, false), "another pass over the same depth counts for itself");
        check(!h.redrawn(14, 2, 7, false), "and stops when the depth buffer is no longer started anew");
        h.redrawn(15, 3, 7, true);
        check(h.redrawn(16, 2, 7, false), "a start in the last frame is enough");
        check(!h.redrawn(30, 1, 7, true), "back after a pause: from the beginning");
        // Two sets of attachments used in turns, as a double-buffered target is.
        bool last = false;
        for (uint64_t f = 40; f < 50; ++f) last = h.redrawn(f, 100 + f % 2, 50 + f % 2, true);
        check(last, "attachments used in turns count");
        // A shadow map rendered once and kept: the same attachments, its depth never started again.
        bool kept = false;
        h.redrawn(60, 9, 9, true);
        for (uint64_t f = 61; f < 70; ++f) kept = f > 61 && (kept || h.redrawn(f, 9, 9, false));
        check(!kept, "a depth buffer that is kept is not drawn again");
    }
    {
        check(view_shaped(1280, 720, 1280, 720) && view_shaped(896, 504, 1280, 720) && view_shaped(640, 360, 1280, 720),
              "the view at render scales of 100, 70 and 50 %");
        check(view_shaped(1576, 720, 2362, 1080) && view_shaped(424, 240, 1280, 720), "rounded to whole blocks");
        check(!view_shaped(1024, 1024, 1280, 720) && !view_shaped(2048, 1024, 1280, 720) && !view_shaped(2048, 1024, 2362, 1080),
              "squares and 2:1 atlases are something else");
        check(!view_shaped(256, 144, 1280, 720) && !view_shaped(504, 896, 1280, 720), "so are thumbnails and upright pictures");
        check(!view_shaped(896, 504, 0, 0) && !view_shaped(0, 0, 1280, 720), "nothing is known before the first drawable");
    }
    {
        // A level loads or the resolution changes: the view is drawn into new attachments (Oceanhorn 3).
        constexpr bool kView = true;
        PassHistory h;
        check(!h.redrawn(1, 1, 7, true, kView) && !h.redrawn(2, 1, 7, true, kView), "the first scene of the run waits");
        check(h.redrawn(3, 1, 7, true, kView), "until it has been drawn again");
        check(h.redrawn(4, 2, 8, true, kView) && h.redrawn(4, 2, 8, false, kView), "new attachments of the view: at once");
        check(h.redrawn(900, 3, 9, true, kView), "also after a loading screen without a scene");
        check(!h.redrawn(900, 4, 10, true), "a shadow map or a capture: not at once");
        // The first moving object brings a pass the view did not have before.
        check(h.redrawn(900, 7, 9, false, kView) && h.redrawn(901, 10, 11, true, kView),
              "a new pass of the view: at once, over its depth buffer or one the pass starts itself");
        check(!h.redrawn(901, 8, 9, false), "not a pass of another shape over it");
        check(!h.redrawn(905, 6, 9, false, kView), "nor a view over a depth buffer that is kept");
        PassHistory other;
        for (uint64_t f = 1; f < 9; ++f) other.redrawn(f, 1, 7, true);
        check(!other.redrawn(9, 2, 8, true, kView), "a shadow map drawn again says nothing about the view");
    }
    {
        // Effects at half the size over a depth buffer nobody clears (Hogwarts Legacy): a draw or a copy fills it.
        constexpr bool kView = true;
        PassHistory h;
        for (uint64_t f = 1; f < 5; ++f) h.redrawn(f, 1, 7, true, kView);  // the scene itself
        check(!h.redrawn(5, 2, 8, false, kView) && !h.redrawn(6, 2, 8, false, kView), "a depth buffer nothing is known of: kept");
        check(h.look(6, 2, 8).depth_age == -1 && h.look(6, 2, 8).frames == 2, "and the log can say so");
        h.depth_started(7, 8);
        check(h.redrawn(7, 2, 8, false, kView) && h.redrawn(8, 2, 8, false, kView), "filled in this frame or the last: drawn again");
        check(h.look(8, 2, 8).depth_age == 1, "its age");
        check(!h.redrawn(9, 2, 8, false, kView), "no longer filled: kept again");
        check(h.redrawn(9, 2, 8, true, kView), "filled inside the pass: the answer changes there");
        h.depth_started(20, 9);
        check(h.redrawn(19, 3, 9, false, kView), "a thread one frame behind the one that filled it");
        PassHistory atlas;
        bool any = false;
        for (uint64_t f = 1; f < 9; ++f) any = atlas.redrawn(f, 1, 7, false) || any;
        check(!any, "a shadow atlas nobody fills as a whole stays one that is kept");
    }
    {
        // A draw left out in the last frame of a pass: what it drew keeps the hole.
        PassHistory h;
        for (uint64_t f = 1; f < 10; ++f) {
            for (uint64_t pass : {1, 2, 3}) h.redrawn(f, pass, 7, true);
            if (f == 5) h.lacks(f, 1);
            if (f == 9) h.lacks(f, 2);
        }
        check(h.not_again(9) == 0, "it may still be drawn again");
        for (uint64_t f = 10; f < 400; ++f) h.redrawn(f, 3, 7, true);
        check(h.not_again(9 + PassHistory::kAgain - 1) == 0, "for a while");
        check(h.not_again(400) == 1 && h.not_again(1000) == 0, "the pass that never came back is told, once");
        h.lacks(400, 99);
        h.redrawn(401, 4, 7, true);
        h.lacks(401, 4);
        h.redrawn(900, 4, 7, true);  // drawn again after a long pause
        check(h.not_again(2000) == 0, "one that came back late, or that nothing is known of, is not");
    }
    {
        // The pass's colours are cleared in every frame, its depth buffer is kept.
        constexpr bool kView = true;
        using Colour = PassHistory::Colour;
        PassHistory h;
        const Colour cleared[]{{50, true}, {51, true}}, loaded[]{{50, false}, {51, false}}, one[]{{50, true}, {52, false}};
        for (uint64_t f = 1; f < 3; ++f) {
            h.redrawn(f, 2, 8, false);
            check(!h.recoloured(f, 2, cleared, 2, false), "colours cleared, but a new pass: not yet");
        }
        h.redrawn(3, 2, 8, false);
        check(h.recoloured(3, 2, cleared, 2, false), "in its third frame: a draw that only colours can be left out");
        check(h.recoloured(3, 2, loaded, 2, false) && h.recoloured(4, 2, loaded, 2, false), "the pass goes on after a break");
        h.redrawn(5, 2, 8, false);
        check(!h.recoloured(5, 2, loaded, 2, false), "colours no longer cleared: they are kept");
        check(!h.recoloured(5, 2, one, 2, false), "one of them kept is enough");
        check(!h.recoloured(5, 2, nullptr, 0, false), "a pass without colours has none to clear");
        check(!h.recoloured(5, 77, cleared, 2, kView), "a pass nobody asked about");
        PassHistory v;
        for (uint64_t f = 1; f < 5; ++f) v.redrawn(f, 1, 7, true, kView);
        v.redrawn(5, 2, 8, false, kView);
        check(v.recoloured(5, 2, cleared, 2, kView) && !v.recoloured(5, 2, cleared, 2, false), "the view's: from its first frame");
    }
    {
        check(stands_for_pass(0, 0, 960, 540, 960, 540, 1920, 1080), "all of the pass");
        check(stands_for_pass(-8, 0, 968, 540, 960, 540, 1920, 1080), "and more than that");
        check(stands_for_pass(0, 0, 640, 360, 960, 540, 1920, 1080), "the view's part of a target kept at the largest size");
        check(!stands_for_pass(0, 0, 320, 180, 960, 540, 1920, 1080), "not a thumbnail in its corner");
        check(!stands_for_pass(320, 0, 960, 360, 960, 540, 1920, 1080), "nor a part somewhere else");
        check(!stands_for_pass(0, 0, 960, 300, 960, 540, 1920, 1080), "nor its upper half");
        check(stands_for_pass(0, 0, 2048, 2048, 2048, 2048, 1920, 1080), "the whole of a shadow map");
        check(!stands_for_pass(0, 0, 1024, 1024, 2048, 2048, 1920, 1080), "not one tile of an atlas");
        check(!stands_for_pass(0, 0, 1024, 576, 2048, 2048, 1920, 1080), "of whatever shape");
        check(!stands_for_pass(0, 0, 0, 0, 960, 540, 1920, 1080) && !stands_for_pass(0, 0, 10, 10, 0, 0, 1920, 1080), "nothing");
        const StencilUse keeps{}, marks{7, 0, 0, 2, 0xFF}, masked{7, 0, 0, 2, 0}, fails{2, 1, 0, 0, 0xFF}, never{7, 1, 0, 0, 0xFF};
        check(!keeps.writes() && marks.writes() && !masked.writes() && fails.writes() && !never.writes(), "what writes a stencil");
    }
    {
        // One pixel under draws of one class, in two orders: the same depth, stencil and colours must be left.
        struct Draw {
            uint32_t z, cmp, ref, read, colour, masks;
            bool write;
            StencilUse st;
        };
        struct Pixel {
            uint32_t z, stencil, colour[2];
            bool operator==(const Pixel&) const = default;
        };
        auto test = [](uint32_t cmp, uint32_t a, uint32_t b) {  // a <cmp> b
            return ((cmp & 1) && a < b) || ((cmp & 2) && a == b) || ((cmp & 4) && a > b);
        };
        auto op = [](uint32_t what, uint32_t old, uint32_t ref) {
            return what == 0 ? old : what == 1 ? 0u : what == 2 ? ref : what == 5 ? ~old & 0xFF : (old + 1) & 0xFF;
        };
        auto draw = [&](Pixel p, const Draw& d) {
            const bool st = test(d.st.cmp, d.ref & d.read, p.stencil & d.read), z = test(d.cmp, d.z, p.z);
            const uint32_t s = op(!st ? d.st.fail : !z ? d.st.depth_fail : d.st.pass, p.stencil, d.ref);
            p.stencil = (p.stencil & ~d.st.write_mask) | (s & d.st.write_mask);
            if (!st || !z) return p;
            if (d.write) p.z = d.z;
            for (int c = 0; c < 2; ++c) {
                const uint32_t m = d.masks >> (4 * c) & 0xF;
                p.colour[c] = (p.colour[c] & ~m) | (d.colour >> (4 * c) & m);
            }
            return p;
        };
        uint32_t x = 12345;
        auto rnd = [&x](uint32_t n) {
            x ^= x << 13, x ^= x >> 17, x ^= x << 5;
            return x % n;
        };
        auto any = [&] {
            constexpr uint32_t kOps[]{0, 0, 0, 1, 2, 2, 3, 5}, kMasks[]{0xFF, 0xFF, 0x0F, 0}, kColours[]{0xFF, 0xFF, 0x0F, 0xF3, 0};
            Draw d{0, rnd(8), rnd(256), rnd(2) ? 0xFFu : 0x11u, rnd(256), kColours[rnd(5)], rnd(2) == 0, {}};
            if (rnd(2)) d.st = {rnd(2) ? 7 : rnd(8), kOps[rnd(8)], kOps[rnd(8)], kOps[rnd(8)], kMasks[rnd(4)]};
            return d;
        };
        auto cls = [](const Draw& d) {
            const StencilUse both[2]{d.st, d.st};
            return draw_order_class(d.cmp, d.write, both, d.masks);
        };
        uint64_t pairs = 0, wrong = 0, marked = 0;
        std::unordered_set<uint64_t> classes;
        for (int i = 0; i < 2'000'000; ++i) {
            Draw a = any(), b = any();
            if (rnd(2)) b.st = a.st, b.masks = a.masks, b.cmp = a.cmp ^ rnd(2) << 1, b.write = a.write;
            a.z = rnd(8);
            b.z = (a.z + 1 + rnd(7)) % 8;  // two surfaces at two depths
            const uint64_t k = cls(a);
            if (!k || k != cls(b)) continue;
            const Pixel p{rnd(8), rnd(256), {rnd(16), rnd(16)}};
            ++pairs;
            marked += (k >> 2 & 0xFF) != 0;
            classes.insert(k);
            wrong += !(draw(draw(p, a), b) == draw(draw(p, b), a));
        }
        check(pairs > 5000 && marked > 100 && classes.size() > 15 && wrong == 0, "draws of one class can change places");
        const StencilUse off[2]{}, mark[2]{{7, 0, 0, 2, 0xFF}, {7, 0, 0, 2, 0xFF}}, one_face[2]{{7, 0, 0, 2, 0xFF}, {}};
        check(draw_order_class(6, true, off, 0) && draw_order_class(3, true, mark, 0xFF) && draw_order_class(2, false, off, 0xF),
              "shadow maps, a scene that marks its pixels, a second pass over its depth");
        check(!draw_order_class(7, true, off, 0xF) && !draw_order_class(6, false, off, 0xF) && !draw_order_class(3, true, one_face, 0),
              "not a clear, nor what is drawn over the scene, nor a mark on one side only");
        check(draw_order_class(6, true, off, 0xF) != draw_order_class(6, true, off, 0xFF) &&
                  draw_order_class(6, true, off, 0xF) != draw_order_class(6, true, mark, 0xF),
              "what they write sets classes apart");
    }
    {
        // Which full compile is wanted most: what was drawn with since the last look counts, and less with every look.
        UseHeat menu, level, never;
        for (uint64_t n = 1; n <= 20; ++n) menu.look(n * 500);
        level.look(0);
        check(menu.heat > 900 && menu.heat < 1000 && level.heat == 0, "a pipeline drawn with for long is warm, and no more than that");
        menu.look(10'000);  // the player has left the menu
        level.look(600);
        check(level.heat > menu.heat, "one look later the new place goes first");
        for (int i = 0; i < 12; ++i) menu.look(10'000), level.look(600 + static_cast<uint64_t>(i) * 600);
        check(menu.heat == 0 && level.heat > 1000, "what is no longer drawn with gets cold");
        never.look(0);
        never.look(0);
        check(never.heat == 0, "what never was stays cold");
        never.look(40);
        never.look(7);  // a lost count may make it smaller
        check(never.heat == 20, "a count that went back adds nothing");
        UseHeat frame, seldom;
        for (uint64_t n = 1; n <= 12; ++n) frame.look(n * 5), seldom.look(n / 2);
        check(frame.every_frame() && !seldom.every_frame(), "one draw a frame at 20 fps is every frame, two a second are not");
    }
    {
        // Builds set aside: nobody has asked for them.
        static std::atomic<bool> s_spare{false};
        const Pool::Hooks hooks{&compile, &published, &discard, &start_threads, [] { return s_spare.load(); }};
        auto nap = [] { std::this_thread::sleep_for(std::chrono::milliseconds(40)); };
        std::vector<std::thread> threads;
        g_threads = &threads;
        g_thread_count = 2;
        g_published = g_discarded = g_order_n = 0;
        Pool pool{hooks};
        pool.set_ahead_of_need(3);
        Zeroed s[10];
        auto aside = [&](int i) { return pool.submit(*s[i].s, Build{nullptr, i + 1}, nullptr, true, BuildRank::kAside); };
        bool taken = true;
        for (int i = 0; i < 7; ++i) taken = aside(i) && taken;
        nap();
        check(taken && pool.stats.aside == 7 && pool.stats.aside_now == 7 && g_order_n == 0, "set aside: not built");
        check(!pool.busy() && pool.unfinished() == 0 && pool.stats.submitted == 0 && pool.stats.queued == 0, "and the pool is idle all the same");
        check(pool.missing(*s[0].s, BuildRank::kWanted), "a draw asks for one");
        check(pool.wait_for(*s[0].s, 10'000'000'000) && s[0].s->value == 1, "then a thread builds it");
        check(pool.wait(*s[1].s) == 2 && pool.stats.aside_wanted == 2 && pool.stats.submitted == 2, "a thread that waits for one gets it");
        pool.cancel(*s[2].s);
        check(!s[2].s->pending() && pool.stats.aside_gone == 1 && pool.stats.aside_now == 4, "one released unbuilt is counted");
        while (pool.busy()) std::this_thread::yield();
        nap();
        g_order_n = 0;
        s_spare = true;
        check(pool.submit(*s[7].s, Build{nullptr, 8}, nullptr, true), "a wanted build wakes the pool");
        for (int i = 0; i < 2000 && pool.stats.aside_built != 3; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        nap();
        check(pool.stats.aside_built == 3 && pool.stats.aside_now == 1 && g_order[0] == 8 && g_order[1] == 7 && g_order[2] == 6 &&
                  g_order[3] == 5, "with time to spare: after it the newest three, and no more");
        s_spare = false;
        check(aside(8) && pool.stop(std::chrono::milliseconds(10000)) == 2 && !s[3].s->pending() && !s[8].s->pending(),
              "stop drops those left");
        check(!aside(9) && pool.wait(*s[9].s) == 10, "afterwards the caller builds");
        for (auto& t : threads) t.join();
    }
    {
        // Set aside and taken back by several threads, with time to spare.
        static const Pool::Hooks hooks{&compile, &published, &discard, &start_threads, [] { return true; }};
        std::vector<std::thread> threads;
        g_threads = &threads;
        g_thread_count = 3;
        Pool pool{hooks};
        pool.set_ahead_of_need(64);
        std::atomic<int> wrong{0};
        std::vector<std::thread> game;
        for (int t = 0; t < 4; ++t) {
            game.emplace_back([&pool, &wrong, t] {
                unsigned x = 99u + static_cast<unsigned>(t);
                for (int i = 1; i <= 3000; ++i) {
                    x = x * 1103515245u + 12345u;
                    Zeroed a;
                    pool.submit(*a.s, Build{std::make_shared<int>(i), i}, &g_owner_hits, true,
                                (x >> 8) % 4 ? BuildRank::kAside : BuildRank::kCreated);
                    if ((x >> 16) % 3 == 0 && pool.wait(*a.s) != i) ++wrong;
                    if ((x >> 16) % 3 == 1 && !pool.missing(*a.s, BuildRank::kWanted) && a.s->value != i) ++wrong;
                    if ((x >> 22) % 64 == 0) pool.hurry((x >> 28) % 2);
                    pool.cancel(*a.s);
                }
            });
        }
        for (auto& t : game) t.join();
        pool.stop(std::chrono::milliseconds(10000));
        for (auto& t : threads) t.join();
        check(wrong == 0 && pool.stats.aside_now == 0 && pool.stats.running == 0 && pool.stats.queued == 0, "four threads: nothing lost");
    }
    {
        // The thread builds none set aside while somebody waits. It ends the awaited build and looks again before the one
        // who waits has woken: the end of that wait has to tell it.
        Run r(1);
        r.pool.set_ahead_of_need(8);
        Zeroed needed, aside;
        std::atomic<bool> begun{false}, go{false};
        r.pool.submit(*needed.s, Build{nullptr, 1, &begun, &go}, nullptr, true);
        until(begun);
        r.pool.submit(*aside.s, Build{nullptr, 2}, nullptr, true, BuildRank::kAside);
        std::thread later([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));  // the wait below has begun
            go = true;
        });
        r.pool.wait(*needed.s);
        later.join();
        check(r.pool.wait_for(*aside.s, 3'000'000'000), "one set aside is built once nobody waits any more");
        r.pool.cancel(*aside.s);  // its slot goes before the pool
    }
    {
        check(!AsideRule::set_aside(50, 12000, 10, 0), "little is recorded: all are built");
        check(!AsideRule::set_aside(600, 200, 0, 0), "a few new ones: built");
        check(AsideRule::set_aside(600, 400, 20, 0), "hundreds that nothing draws with: set aside");
        check(!AsideRule::set_aside(600, 1000, 300, 0), "a game that draws with much of what it makes: built");
        check(!AsideRule::set_aside(600, 12000, 20, 64), "a game that releases them, to fill the driver's cache: built");
    }
    {
        // What is drawn most goes first, and only so many threads work for what nothing has drawn with yet.
        static std::vector<std::thread> threads;
        static int count = 1;
        const RankedPool::Hooks hooks{&compile_ranked, [](Ranked&, void*) {}, [](int) {}, [](RankedPool& pool) {
            for (int i = 0; i < count; ++i) threads.emplace_back([&pool, i] { pool.work(static_cast<uint32_t>(i)); });
        }};
        auto working = [](int n) {
            for (int i = 0; i < 2000 && g_ranked_now != n; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            return g_ranked_now == n;
        };
        {
            RankedPool pool{hooks};
            Zeroed s[6];
            std::atomic<uint64_t> urgent[6]{};
            auto slot = [&](int i) { return reinterpret_cast<RankedPool::Slot*>(s[i].s); };
            for (int i = 0; i < 6; ++i) pool.submit(*slot(i), Ranked{i, &urgent[i]}, nullptr, true);
            check(working(1), "the thread has the first");
            for (int i : {1, 3, 4, 5}) pool.missing(*slot(i), BuildRank::kWanted);
            urgent[3] = 5;
            urgent[4] = 9;
            urgent[5] = 5;
            g_ranked_go = true;
            for (int i = 0; i < 6; ++i) (void)pool.wait_for(*slot(i), 10'000'000'000);
            const BuildRank c = BuildRank::kCreated, w = BuildRank::kWanted;
            check(g_ranked == std::vector<std::pair<int, BuildRank>>{{0, c}, {4, w}, {3, w}, {5, w}, {1, w}, {2, c}},
                  "then the most urgent, the older of two alike, and the build is told its rank");
            pool.stop(std::chrono::milliseconds(10000));
            for (auto& t : threads) t.join();
            threads.clear();
        }
        {
            g_ranked_go = false;
            g_ranked_now = g_ranked_most = 0;
            count = 4;
            RankedPool pool{hooks};
            pool.set_limits(3, 4, 1);
            Zeroed s[8];
            std::atomic<uint64_t> urgent{0};
            auto slot = [&](int i) { return reinterpret_cast<RankedPool::Slot*>(s[i].s); };
            for (int i = 0; i < 8; ++i) pool.submit(*slot(i), Ranked{i, &urgent}, nullptr, true);
            check(working(1), "one thread builds ahead");
            pool.missing(*slot(6), BuildRank::kWanted);
            check(working(2), "a second one comes for what a draw asked for, and no more than that");
            pool.set_limits(3, 4, 3);
            check(working(3), "three ahead");
            pool.hurry(true);
            check(working(4), "all of them while the game loads");
            pool.hurry(false);
            g_ranked_go = true;
            pool.stop(std::chrono::milliseconds(10000));
            for (auto& t : threads) t.join();
            check(g_ranked_most == 4, "never more");
        }
    }
    std::printf(g_failed ? "%d FAILED\n" : "all passed\n", g_failed.load());
    return g_failed ? 1 : 0;
}