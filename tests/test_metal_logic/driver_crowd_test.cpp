// Turns for the driver's compiler (runtime/graphics/metal/metal_runtime_driver_crowd.hpp): workers of concurrent queues
// wait for one, other threads never do, and nobody is left waiting.
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <utility>
#include <vector>

#include "graphics/metal/metal_runtime_driver_crowd.hpp"

using machlator::gfx::metal::DriverCrowd;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

static void check(bool ok, const char* what) {
    if (ok) return;
    std::printf("FAILED: %s\n", what);
    std::exit(1);
}
static void raise_to(std::atomic<int>& most, int v) {
    int had = most.load();
    while (v > had && !most.compare_exchange_weak(had, v)) {}
}

int main() {
    constexpr long kMiB = 1024;
    check(DriverCrowd::limit(7, 4096 * kMiB) == 7, "memory enough: one compile per core");
    check(DriverCrowd::limit(7, -1) == 7, "memory not known: one per core");
    check(DriverCrowd::limit(7, 1023 * kMiB) == 3, "under 1 GiB: half of them");
    check(DriverCrowd::limit(7, 511 * kMiB) == 2, "under 512 MiB: two");
    check(DriverCrowd::limit(1, 4096 * kMiB) == 2 && DriverCrowd::limit(0, -1) == 2, "never fewer than two");

    {  // 38 workers, 7 turns: never more than 7 at once, and all of them get through.
        DriverCrowd crowd;
        std::atomic<int> in{0}, most{0}, done{0};
        std::vector<std::thread> ts;
        for (int i = 0; i < 38; ++i) {
            ts.emplace_back([&] {
                for (int k = 0; k < 4; ++k) {
                    crowd.enter(true, [] { return 7u; });
                    raise_to(most, ++in);
                    std::this_thread::sleep_for(3ms);
                    --in;
                    crowd.leave(true);
                    ++done;
                }
            });
        }
        for (auto& t : ts) t.join();
        check(done == 38 * 4, "every compile was made");
        check(most <= 7, "no more at once than the limit");
        check(most >= 4, "and the turns are used");
        const auto s = crowd.stats();
        check(s.inside == 0 && s.most <= 7 && s.waited_count > 0 && s.waited_ns > 0, "the figures for the log");
    }
    {  // The thread that draws goes straight in, however many compile.
        DriverCrowd crowd;
        for (int i = 0; i < 2; ++i) check(crowd.enter(true, [] { return 2u; }) == 0, "a free turn costs nothing");
        const auto t0 = Clock::now();
        for (int i = 0; i < 9; ++i) check(crowd.enter(false, [] { return 2u; }) == 0, "other threads do not wait");
        check(Clock::now() - t0 < 100ms, "other threads do not wait (time)");
        for (int i = 0; i < 9; ++i) crowd.leave(false);
        for (int i = 0; i < 2; ++i) crowd.leave(true);
        check(crowd.stats().inside == 0, "all out");
    }
    {  // Other threads hold every turn for good: two queue workers still compile.
        DriverCrowd crowd;
        for (int i = 0; i < 12; ++i) crowd.enter(false, [] { return 7u; });
        std::atomic<int> in{0};
        std::thread a([&] { crowd.enter(true, [] { return 7u; }); ++in; });
        std::thread b([&] { crowd.enter(true, [] { return 7u; }); ++in; });
        a.join();
        b.join();
        check(in == 2, "two queue workers go in beside a full house");
        std::thread c([&] { crowd.enter(true, [] { return 7u; }); ++in; });
        std::this_thread::sleep_for(100ms);
        check(in == 2, "the third waits");
        crowd.leave(true);
        c.join();
        check(in == 3, "and gets the turn that was given back");
    }
    {  // The limit grows while a thread waits (memory came back): it goes in without anyone leaving.
        DriverCrowd crowd;
        std::atomic<uint32_t> limit{2};
        const auto now = [&] { return limit.load(); };
        crowd.enter(true, now);
        crowd.enter(true, now);
        std::atomic<bool> in{false};
        std::thread t([&] { crowd.enter(true, now); in = true; });
        std::this_thread::sleep_for(100ms);
        check(!in, "waits at two");
        limit = 3;
        t.join();
        check(in, "goes in once three may");
    }
    std::printf("driver_crowd: all checks passed\n");
    return 0;
}
