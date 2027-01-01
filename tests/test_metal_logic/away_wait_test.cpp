// The game while its screen is hidden: how long a drawable request waits (metal_runtime_away.hpp), and the clock that
// stands with the sound (hidden_sound.hpp).
#include <cstdio>
#include <thread>
#include <vector>

#include "../../runtime/audio/hidden_sound.hpp"
#include "../../runtime/graphics/metal/metal_runtime_away.hpp"

using namespace machlator;
using gfx::metal::AwayWait;
using Clock = std::chrono::steady_clock;
using ms = std::chrono::milliseconds;

static int g_failed = 0;
#define CHECK(x) \
    do { if (!(x)) { ++g_failed; std::printf("line %d: %s\n", __LINE__, #x); } } while (0)

struct Screen {
    std::mutex mtx;
    std::condition_variable cv;
    std::atomic<AwayWait> how{AwayWait::kASecond};
    bool back = false;

    void set(AwayWait h) {
        { std::lock_guard l(mtx); how.store(h); }
        cv.notify_all();
    }
    void show() {
        { std::lock_guard l(mtx); back = true; }
        cv.notify_all();
    }
    // What the request got, and how long it took.
    std::pair<bool, ms> ask(ms second = ms(300), ms brief = ms(30)) {
        const auto t0 = Clock::now();
        std::unique_lock lk(mtx);
        const bool got = gfx::metal::away::wait(lk, cv, how, [&] { return back; }, second, brief);
        return {got, std::chrono::duration_cast<ms>(Clock::now() - t0)};
    }
};

static void test_waits() {
    {  // a second, then nothing
        Screen s;
        const auto [got, t] = s.ask();
        CHECK(!got && t >= ms(299));
    }
    {  // already there
        Screen s;
        s.show();
        const auto [got, t] = s.ask();
        CHECK(got && t < ms(250));
    }
    {  // standing still: longer than any limit, until the surface is there
        Screen s;
        s.set(AwayWait::kUntilBack);
        std::thread later([&] { std::this_thread::sleep_for(ms(600)); s.show(); });
        const auto [got, t] = s.ask();
        later.join();
        CHECK(got && t >= ms(590));
    }
    {  // the screen comes back, its surface a moment later: the request still has its whole second for it
        Screen s;
        s.set(AwayWait::kUntilBack);
        std::thread later([&] {
            std::this_thread::sleep_for(ms(500));
            s.set(AwayWait::kASecond);
            std::this_thread::sleep_for(ms(100));
            s.show();
        });
        const auto [got, t] = s.ask();
        later.join();
        CHECK(got && t >= ms(590));
    }
    {  // the game is asked to end while it stands still: it goes on at once, without a picture
        Screen s;
        s.set(AwayWait::kUntilBack);
        std::thread later([&] { std::this_thread::sleep_for(ms(200)); s.set(AwayWait::kShort); });
        const auto [got, t] = s.ask(ms(5000));
        later.join();
        CHECK(!got && t >= ms(220) && t < ms(3000));
        const auto [again, t2] = s.ask(ms(5000));
        CHECK(!again && t2 >= ms(29) && t2 < ms(3000));
    }
}

static int64_t at(const audio::HeldClock& c, int64_t now) { return c.read([=] { return now; }); }

static void test_clock() {
    audio::HeldClock c;
    CHECK(at(c, 1000) == 1000 && !c.held());
    c.go(1500);  // it runs already
    CHECK(at(c, 2000) == 2000);
    c.hold(2000);
    c.hold(2600);  // it stands already
    CHECK(c.held() && at(c, 3000) == 2000 && at(c, 9000) == 2000);
    c.go(5000);
    CHECK(!c.held() && at(c, 5000) == 2000 && at(c, 5007) == 2007);
    c.hold(5010);
    c.go(6010);
    CHECK(at(c, 6011) == 2011);

    // Readers while it is stopped and started: their time never goes back, and it is never ahead of the clock given.
    audio::HeldClock run;
    std::atomic<bool> stop{false};
    std::atomic<int64_t> now{1000000};
    std::atomic<int> bad{0};
    std::vector<std::thread> readers;
    for (int i = 0; i < 3; ++i)
        readers.emplace_back([&] {
            int64_t last = 1000000;
            while (!stop.load()) {
                const int64_t t = run.read([&] { return now.load(); });
                if (t < last || t > now.load()) bad.fetch_add(1);
                last = t;
            }
        });
    const auto shown = [&] { return run.read([&] { return now.load(); }); };
    for (int i = 0; i < 20000; ++i) {
        run.hold(now.load());
        const int64_t stood = shown();
        now.fetch_add(3);
        if (shown() != stood) bad.fetch_add(1);
        run.go(now.load());
        if (shown() != stood) bad.fetch_add(1);
        now.fetch_add(3);
    }
    stop = true;
    for (auto& t : readers) t.join();
    CHECK(bad.load() == 0);
}

static void test_sound() {
    using audio::HiddenSound;
    CHECK(audio::hidden_sound() == HiddenSound::kHeard);
    CHECK(!audio::set_hidden_sound(HiddenSound::kHeard, 100));
    CHECK(audio::set_hidden_sound(HiddenSound::kMuted, 200) && !audio::g_movie_clock.held());  // a movie goes on unheard
    CHECK(audio::set_hidden_sound(HiddenSound::kHeld, 300) && at(audio::g_movie_clock, 900) == 300);
    CHECK(audio::set_hidden_sound(HiddenSound::kMuted, 1000) && at(audio::g_movie_clock, 1001) == 301);  // asked to end
    CHECK(audio::set_hidden_sound(HiddenSound::kHeard, 1100) && at(audio::g_movie_clock, 1100) == 400);
}

int main() {
    test_waits();
    test_clock();
    test_sound();
    std::printf("away wait: %s\n", g_failed ? "FAILED" : "ok");
    return g_failed != 0;
}
