// Which shader is compiled ahead next (runtime/graphics/metal/metal_runtime_shaders_ahead.hpp).
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include "graphics/metal/metal_runtime_shaders_ahead.hpp"

using machlator::gfx::metal::ShadersAhead;

static void check(bool ok, const char* what) {
    if (ok) return;
    std::printf("FAILED: %s\n", what);
    std::exit(1);
}

int main() {
    int fn[8] = {};
    {
        ShadersAhead a;
        ShadersAhead::Next n;
        check(!a.next(n), "nothing offered");
        check(a.offer("A", "main0", &fn[0]) && a.offer("B", "main0", &fn[1]) && a.offer("C", "main0_gs", &fn[2]), "three are taken");
        check(!a.offer("A", "main0", &fn[3]), "the same shader once");
        check(a.next(n) && n.key == "C" && n.fn == &fn[2] && !n.needless, "no pipeline yet: the newest");
        a.done("C");
        check(a.offer("D", "main0_gs", &fn[3]), "one more");
        check(a.used("Z", "main0").to_do == 2, "a name's first pipeline: those of that name");
        check(a.next(n) && n.key == "B", "a name pipelines have goes first, its newest");
        const auto used = a.used("B", "main0");
        check(!used.ahead && used.to_do == 0, "wanted while it is being compiled: not in time");
        a.done("B");
        check(!a.used("B", "main0").ahead, "and counts once");
        check(!a.used("A", "main0").ahead, "wanted while it waits");
        check(a.next(n) && n.key == "A" && n.needless, "then it is only let go");
        check(a.used("C", "main0_gs").ahead, "compiled ahead");
        const auto c = a.counts();
        check(c.waiting == 1 && c.left == 0 && c.used_ahead == 1 && c.used_first == 3, "counts");
    }
    {
        ShadersAhead a;
        ShadersAhead::Next n;
        a.offer("A", "main0", &fn[0]);
        a.offer("G", "main0_gs", &fn[1]);
        for (uint64_t i = 0; i < ShadersAhead::kTold; ++i) a.used("P" + std::to_string(i), "main0");
        a.offer("H", "main0_gs", &fn[2]);
        check(a.next(n) && n.key == "A", "of the name pipelines have");
        check(!a.next(n), "a name none of many pipelines had is left alone");
        check(a.counts().waiting == 2 && a.counts().left == 2, "and stays");
        check(a.used("I", "main0_gs").to_do == 2, "until one has it");
        check(a.next(n) && n.key == "H" && a.next(n) && n.key == "G" && !a.next(n), "then they are compiled");
    }
    {
        ShadersAhead a;  // little memory: nothing is lost, and it is asked for once a second at most
        ShadersAhead::Next n;
        constexpr int64_t kSecond = 1'000'000'000;
        int asked = 0;
        bool memory = false;
        const auto enough = [&] { return ++asked, memory; };
        a.offer("A", "main0", &fn[0]);
        a.offer("B", "main0", &fn[1]);
        check(a.take_up(5 * kSecond, enough) == 0 && asked == 0, "nothing put off: memory is not asked for");
        a.put_off();
        a.put_off();
        check(a.counts().put_off == 2 && a.counts().waiting == 2, "both shaders keep their places");
        check(a.take_up(5 * kSecond, enough) == 0 && asked == 1, "still too little");
        memory = true;
        check(a.take_up(6 * kSecond - 1, enough) == 0 && asked == 1, "not asked again within the second");
        check(a.take_up(6 * kSecond, enough) == 2 && asked == 2 && a.counts().put_off == 0, "both jobs are queued again");
        check(a.take_up(8 * kSecond, enough) == 0 && asked == 2, "once");
        check(a.next(n) && n.key == "B" && !n.needless && a.next(n) && n.key == "A" && !n.needless, "and find their shaders");
        a.done("A");
        check(a.used("A", "main0").ahead, "which are ready for the draw");
    }
    {
        ShadersAhead a;  // threads that offer, compile and use at once: each shader is given exactly once
        std::atomic<int> given{0};
        std::vector<std::thread> ts;
        for (int t = 0; t < 3; ++t) {
            ts.emplace_back([&, t] {
                for (int i = 0; i < 400; ++i) a.offer(std::to_string(t) + "." + std::to_string(i), "main0", &fn[t]);
            });
            ts.emplace_back([&] {
                ShadersAhead::Next n;
                for (int i = 0; i < 4000; ++i) {
                    if (!a.next(n)) continue;
                    ++given;
                    a.done(n.key);
                }
            });
            ts.emplace_back([&, t] {
                for (int i = 0; i < 400; ++i) (void)a.used(std::to_string(t) + "." + std::to_string(i), "main0");
            });
        }
        for (auto& t : ts) t.join();
        ShadersAhead::Next n;
        while (a.next(n)) ++given;
        // One a pipeline had before the game offered it is known already and not taken.
        check(given > 0 && given <= 1200 && a.counts().waiting == 0, "from several threads");
        check(a.counts().used_ahead + a.counts().used_first == 1200, "each is counted once");
    }
    {
        using machlator::gfx::metal::AheadCrowd;
        constexpr int64_t kSecond = 1'000'000'000;
        AheadCrowd c;
        check(c.most(0, kSecond) == 2 && c.most(1, 2 * kSecond) == 2, "a cool phone: two at once");
        check(c.most(2, 3 * kSecond) == 1, "a warm one: one");
        check(c.most(0, 5 * kSecond) == 1 && c.most(0, 13 * kSecond - 1) == 1, "and one while the phone may still be warm");
        check(c.most(0, 13 * kSecond) == 2, "two again after ten seconds");
        // The chip's temperature as in the log: above and below the level by turns, every two seconds.
        int twos = 0;
        for (int i = 0; i < 60; ++i) twos += c.most(i % 2 ? 1 : 4, (20 + 2 * i) * kSecond) == 2;
        check(twos == 0, "a temperature that swings changes nothing");
    }
    std::printf("ok\n");
}
