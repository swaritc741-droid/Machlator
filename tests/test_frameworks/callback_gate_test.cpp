// callback_gate.hpp: a cancel waits for the callback that runs, none starts after it, and nobody waits for ever.
#include "frameworks/callback_gate.hpp"

#include <atomic>
#include <cstdio>
#include <memory>
#include <stdexcept>

using machlator::frameworks::CallbackGate;
using Clock = std::chrono::steady_clock;

static int g_failed = 0, g_checks = 0;
static void check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) ++g_failed;
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
}

int main() {
    {
        CallbackGate g;
        int n = 0;
        check(g.call([&] { ++n; }) && n == 1, "a callback runs");
        check(g.cancel() && !g.call([&] { ++n; }) && n == 1, "none runs after a cancel");
    }
    {
        CallbackGate g;
        const auto t = Clock::now();
        g.call([&] { check(g.cancel(), "a cancel from inside the callback"); });
        check(Clock::now() - t < CallbackGate::kLongestWait, "does not wait for itself");
    }
    {
        // What the callback uses is freed right after the cancel, many times over.
        bool ok = true;
        for (int i = 0; i < 300; ++i) {
            auto g = std::make_shared<CallbackGate>();
            auto used = std::make_unique<std::atomic<int>>(1);
            std::atomic<int>* p = used.get();
            std::atomic<bool> bad{false};
            std::thread worker([&, g] {
                for (int k = 0; k < 50; ++k) {
                    g->call([&] {
                        if (p->load() != 1) bad = true;
                        std::this_thread::yield();
                    });
                }
            });
            if (i % 3) std::this_thread::sleep_for(std::chrono::microseconds(i % 40));
            ok = g->cancel() && ok;
            p->store(0);
            used.reset();
            worker.join();
            ok = ok && !bad;
        }
        check(ok, "nothing is used after the cancel came back");
    }
    {
        // The callback waits for the thread that cancels: dispatch_sync to the main queue.
        CallbackGate g;
        std::atomic<bool> inside{false}, main_free{false};
        std::thread worker([&] {
            g.call([&] {
                inside = true;
                while (!main_free) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            });
        });
        while (!inside) std::this_thread::yield();
        const auto t = Clock::now();
        const bool done = g.cancel();
        const auto waited = Clock::now() - t;
        main_free = true;
        worker.join();
        check(!done && waited < CallbackGate::kLongestWait * 4, "two that wait for each other go on");
        check(!g.call([] {}), "and no further callback comes");
    }
    {
        CallbackGate g;
        try {
            g.call([] { throw std::runtime_error("x"); });
        } catch (const std::runtime_error&) {
        }
        const auto t = Clock::now();
        std::thread([&] { check(g.cancel(), "a callback left by an exception is over"); }).join();
        check(Clock::now() - t < CallbackGate::kLongestWait, "and nobody waits for it");
    }
    std::printf("callback gate: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
