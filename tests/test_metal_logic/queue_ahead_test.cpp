// A frame handed to the GPU piece by piece, so that compute work of a second MTLCommandQueue gets in front of the rest
// (metal_runtime_queue_ahead.hpp), on a PC. Built and run by run_metal_logic_test.py.

#include <algorithm>
#include <cstdio>
#include <deque>
#include <iterator>
#include <utility>
#include <vector>

#include "../../runtime/graphics/metal/metal_runtime_queue_ahead.hpp"

using namespace machlator::gfx::metal;

static int g_failed = 0;
#define CHECK(x) \
    do { \
        if (!(x)) { \
            std::printf("FAILED %s:%d  %s\n", __FILE__, __LINE__, #x); \
            ++g_failed; \
        } \
    } while (0)

static constexpr int64_t kUs = 1'000, kMs = 1'000'000;
static int g_frames_queue, g_other_queue, g_third_queue;

// A GPU that takes command buffers one after another, and a game that commits a frame at once, waits for the culling of the
// next one, works on and commits again. Time goes in steps of 10 us.
struct Sim {
    struct Buf {
        int id = 0;
        const void* queue = nullptr;
        bool alone = false, presents = false;
        int64_t ns = 0;
        uint64_t seq = 0;
        bool apart = false, goes_on = false;
        int64_t committed = 0, done = 0;
    };
    bool hold = true;
    QueueAhead rule;
    std::deque<Buf> all;           // by id
    std::deque<int> gpu;           // submitted, not done
    std::vector<int> order;        // submitted, in order
    int64_t now = 1'000'000'000, left = 0, idle = 0;
    uint64_t seq = 0, submissions = 0;
    size_t most_held = 0;
    bool join = true;  // short ones that go one behind the other are one submission

    // What the submission in front of the queue takes: the GPU says nothing before all of it is done.
    int64_t front_ns() const {
        int64_t ns = 0;
        for (int id : gpu) {
            ns += all[static_cast<size_t>(id)].ns;
            if (!all[static_cast<size_t>(id)].goes_on) break;
        }
        return ns;
    }
    void submit(int id, bool goes_on = false) {
        Buf& b = all[static_cast<size_t>(id)];
        b.seq = ++seq;
        b.goes_on = goes_on;
        rule.submitted(b.seq, b.apart, b.presents, now, goes_on);
        const bool first = gpu.empty();
        gpu.push_back(id);
        order.push_back(id);
        if (!goes_on) ++submissions;
        if (first || in_first) left = front_ns();
        in_first = (first || in_first) && goes_on;
    }
    bool in_first = false;  // the submission that is being put together is the one the GPU will run
    int commit(const void* queue, int64_t ns, bool alone = false, bool renders = true, bool presents = false, bool joins = false) {
        const int id = static_cast<int>(all.size());
        all.push_back({id, queue, alone, presents, ns, 0, false, false, now, 0});
        QueueAhead::Commit c{&all.back(), queue, alone, renders, presents, joins};
        if (rule.stands(c, hold, now, &all.back().apart)) {
            rule.hold(c, now);
            most_held = std::max(most_held, rule.size());
        } else {
            submit(id);
        }
        return id;
    }
    // One thread hands on what may go, a submission in 0.15 ms (174427: 0.08 ms of it in the driver), 0.05 ms for each
    // further command buffer in it.
    int64_t pump_at = 0;
    size_t pump_n = 0;
    bool all_go = false;     // until nothing is held
    int64_t hitch = 0;       // that thread is kept so long after the next present ...
    int64_t kept_until = 0;
    void step() {
        constexpr int64_t kStep = 10 * kUs;
        now += kStep;
        if (gpu.empty()) {
            idle += kStep;
        } else if ((left -= kStep) <= 0) {
            const int64_t ran = front_ns();
            for (bool more = true, first = true; more; first = false) {
                Buf& b = all[static_cast<size_t>(gpu.front())];
                gpu.pop_front();
                b.done = now;
                more = b.goes_on;
                rule.finished(b.seq, first ? ran : 0, now);  // as the completion thread sees it
            }
            left = front_ns();
        }
        if (rule.empty()) all_go = false;
        if (now < kept_until) return;
        if (!rule.next(all_go, now)) {
            pump_at = 0;
        } else if (pump_at == 0) {
            pump_n = join && !all_go ? rule.together() : 1;
            pump_at = now + (100 + 50 * static_cast<int64_t>(pump_n)) * kUs;
        } else if (now >= pump_at) {
            pump_at = 0;
            for (; pump_n != 0; --pump_n) {
                const int id = static_cast<const Buf*>(rule.held(0).cb)->id;
                submit(id, pump_n != 1);
                rule.gone();
                if (all[static_cast<size_t>(id)].presents) kept_until = now + std::exchange(hitch, 0);
            }
        }
    }
    void run(int64_t ns) {
        for (const int64_t end = now + ns; now < end;) step();
    }
    void wait(int id) {
        for (int n = 0; all[static_cast<size_t>(id)].done == 0 && n < 1'000'000; ++n) step();
    }
};

struct Result {
    double idle_ms = 0, wait_ms = 0, frame_ms = 0, passed = 0, submissions = 0;
    size_t held = 0;
    int64_t work_ns = 0;
};
// What a wait of the CPU for a command buffer that is done does to the held ones: nothing, or what it did in 0.6.31.
enum class Wait { kNothing, kAllGo };
// Death Stranding's frame as the runs 124728 (0.6.30, in the order of -commit) and 174427 (0.6.31, piece by piece) show it.
// In microseconds, the GPU's part: the G-buffer is one command buffer of 7.4 ms, the depth pyramid the one behind it.
constexpr int kFrame[] = {300, 150, 400, 150, 200, 350, 300, 250, 300, 7400, 500, 200, 200, 200, 200, 200, 400, 400, 400, 500, 300,
                          200, 500, 1300, 400, 1400, 300, 1600, 500, 300, 400, 300, 300, 1300, 1500, 200, 200, 200, 200, 200, 200, 200};
constexpr size_t kPyramid = 10;
// The main thread: works on, waits for the first command buffer of the frame before (done long ago), works on, waits for the
// depth pyramid of that frame, commits two command buffers of culling, waits for them, encodes the frame and commits it at
// once. `cpu`: 1 is the speed of 124728; in 174427 its core ran at 2.4 GHz instead of 2.75, and it took a fifth longer.
static Result play(bool hold, Wait waits, double cpu, int frames, int64_t hitch = 0, bool join = true) {
    Sim s;
    s.hold = hold;
    s.join = join;
    uint32_t r = 1;
    const auto work = [&](int64_t us) {  // a fifth more or less from frame to frame
        r = r * 1103515245u + 12345u;
        s.run(static_cast<int64_t>(static_cast<double>(us * kUs) * cpu * (0.8 + 0.4 * ((r >> 16) & 1023) / 1023.0)));
    };
    int first = -1, pyramid = -1, last_present = -1;
    int64_t t0 = 0, waited = 0;
    size_t passed = 0;
    int measured = 0;
    for (int f = 0; f < frames; ++f) {
        if (f == frames / 2) {
            t0 = s.now;
            s.idle = waited = 0;
            s.submissions = 0;
            measured = 0;
            passed = 0;
        }
        if (f == frames * 3 / 4) s.hitch = hitch;
        work(6500);
        if (first >= 0) {
            if (waits == Wait::kAllGo) s.all_go = true;
            s.rule.let_go(&s.all[static_cast<size_t>(first)]);
            s.wait(first);
        }
        work(2600);
        if (pyramid >= 0) s.wait(pyramid);
        work(300);
        const int64_t w0 = s.now;
        int cull = -1;
        for (int i = 0; i < 2; ++i) {
            cull = s.commit(&g_other_queue, 250 * kUs, /*alone=*/true, /*renders=*/false);
            passed += s.rule.empty() ? 0 : 1;
        }
        s.wait(cull);
        waited += s.now - w0;
        ++measured;
        work(5200);
        int present = -1;
        for (size_t i = 0; i < std::size(kFrame); ++i) {
            const bool last = i + 1 == std::size(kFrame);
            present = s.commit(&g_frames_queue, kFrame[i] * kUs, false, true, last, !last && i != kPyramid);
            if (i == 0) first = present;
            if (i == kPyramid) pyramid = present;
            s.run(20 * kUs);
        }
        // One frame ahead of the GPU at most: until the present before this one is done.
        if (last_present >= 0) s.wait(last_present);
        last_present = present;
    }
    const int64_t span = s.now - t0, idle = s.idle;
    const double submissions = static_cast<double>(s.submissions) / measured;
    s.wait(last_present);
    // The order of -commit is kept but for the culling.
    int before = -1;
    for (int id : s.order) {
        if (s.all[static_cast<size_t>(id)].apart) continue;
        CHECK(id > before);
        before = id;
    }
    CHECK(s.order.size() == s.all.size());
    return {static_cast<double>(idle) / measured / 1e6, static_cast<double>(waited) / measured / 1e6,
            static_cast<double>(span) / measured / 1e6, static_cast<double>(passed) / 2 / measured, submissions, s.most_held,
            s.rule.work_ns()};
}

static void show(const char* what, const Result& r) {
    std::printf("%s GPU idle %.2f ms a frame, waited %.1f ms for the culling, a frame %.2f ms, %.0f %% of the culling in front of held "
                "ones, %.1f submissions a frame\n", what, r.idle_ms, r.wait_ms, r.frame_ms, r.passed * 100, r.submissions);
}
static bool near(double x, double want, double off) { return x > want - off && x < want + off; }

static void test_frame() {
    // The logs: 5.7 ms idle, 15.2 ms for the culling, a frame of 31.3 ms; then, when a wait let everything go, 4.0, 9.9 and 28.9.
    const Result before = play(false, Wait::kNothing, 1.0, 200), run = play(true, Wait::kAllGo, 1.23, 200, 0, /*join=*/false);
    show("in the order of -commit (124728):   ", before);
    show("a wait lets all go (174427, 0.6.31):", run);
    CHECK(near(before.idle_ms, 5.7, 1.0) && near(before.wait_ms, 15.2, 1.0) && near(before.frame_ms, 31.3, 1.0));
    CHECK(near(run.idle_ms, 4.0, 1.0) && near(run.wait_ms, 9.9, 1.0) && near(run.frame_ms, 28.9, 1.0));
    CHECK(before.held == 0);
    CHECK(near(before.submissions, 44.0, 0.1));
    for (double cpu : {1.0, 1.23, 1.35}) {
        const Result now = play(true, Wait::kNothing, cpu, 200), single = play(true, Wait::kNothing, cpu, 200, 0, /*join=*/false);
        std::printf("the CPU takes %.2f times as long:\n", cpu);
        show("  each a submission of its own:     ", single);
        show("  short ones together:              ", now);
        CHECK(now.idle_ms < (cpu < 1.3 ? 0.3 : 1.2));
        CHECK(now.wait_ms < 3.5);
        CHECK(now.passed > 0.99);
        CHECK(now.frame_ms < (cpu < 1.3 ? 26.1 : 26.8));  // the GPU's work: 25.0 ms and the culling
        CHECK(now.submissions < 30.0 && near(single.submissions, 44.0, 0.1));
        CHECK(now.work_ns == QueueAhead::kWorkNs);
    }
}

// Nothing is held in a game without such work, whatever is on its way.
static void test_not_armed() {
    Sim s;
    for (int f = 0; f < 20; ++f) {
        for (int i = 0; i < 40; ++i) s.commit(&g_frames_queue, 2 * kMs, false, true, i == 39);
        s.commit(&g_third_queue, kMs, false, false);  // copies of a loading thread
        s.run(30 * kMs);
    }
    CHECK(s.most_held == 0);
    // Compute work with an event in the queue the frames are drawn in: it has its place there.
    for (int f = 0; f < 20; ++f) {
        for (int i = 0; i < 40; ++i) s.commit(&g_frames_queue, 2 * kMs, i % 7 == 0, i % 7 != 0, i == 39);
        s.run(30 * kMs);
    }
    CHECK(s.most_held == 0);
    for (size_t i = 0; i < s.order.size(); ++i) CHECK(s.order[i] == static_cast<int>(i));
}

static void arm(Sim& s) {
    s.commit(&g_frames_queue, 100 * kUs, false, true, true);
    for (uint32_t i = 0; i < QueueAhead::kArmAfter; ++i) {
        s.commit(&g_other_queue, 100 * kUs, true, false);
        s.run(kMs);
    }
    CHECK(s.rule.armed(s.now));
}

static void test_order() {
    Sim s;
    arm(s);
    // The place of a frame says what it takes only after one frame.
    for (int f = 0; f < 2; ++f) {
        for (int i = 0; i < 20; ++i) s.commit(&g_frames_queue, 2 * kMs, false, true, i == 19);
        s.commit(&g_other_queue, 100 * kUs, true, false);
        s.run(60 * kMs);
    }
    CHECK(s.rule.empty());
    const size_t from = s.order.size();
    std::vector<int> frame;
    for (int i = 0; i < 20; ++i) frame.push_back(s.commit(&g_frames_queue, 2 * kMs, false, true, i == 19));
    CHECK(s.rule.size() == 18);  // two of 2 ms: the second because one is fewer than kLeast
    CHECK(s.rule.last_present() != 0);
    CHECK(s.rule.holds(&s.all[static_cast<size_t>(frame[19])]) && !s.rule.holds(&s.all[static_cast<size_t>(frame[0])]));
    // Copies of a third queue keep their place, compute work of the other queue does not ...
    const int copies = s.commit(&g_third_queue, kMs, false, false);
    const int cull = s.commit(&g_other_queue, 100 * kUs, true, false);
    CHECK(s.order.back() == cull);
    // ... unless something of its own queue stands.
    const int upload = s.commit(&g_other_queue, 100 * kUs, false, false);
    const int late = s.commit(&g_other_queue, 100 * kUs, true, false);
    CHECK(s.order.back() == cull);
    s.run(80 * kMs);
    CHECK(s.rule.empty());
    std::vector<int> want(frame.begin(), frame.begin() + 2);
    want.push_back(cull);
    want.insert(want.end(), frame.begin() + 2, frame.end());
    want.insert(want.end(), {copies, upload, late});
    CHECK(std::vector<int>(s.order.begin() + static_cast<ptrdiff_t>(from), s.order.end()) == want);
}

// The CPU waits for one that is held: it goes with those before it, the rest stays. A wait for another one changes nothing.
static void test_wait() {
    Sim s;
    arm(s);
    for (int f = 0; f < 2; ++f) {
        for (int i = 0; i < 20; ++i) s.commit(&g_frames_queue, 2 * kMs, false, true, i == 19);
        s.commit(&g_other_queue, 100 * kUs, true, false);
        s.run(60 * kMs);
    }
    std::vector<int> frame;
    for (int i = 0; i < 20; ++i) frame.push_back(s.commit(&g_frames_queue, 2 * kMs, false, true, i == 19));
    const auto buf = [&](size_t i) { return &s.all[static_cast<size_t>(frame[i])]; };
    CHECK(s.rule.size() == 18 && s.rule.next(false, s.now) == nullptr);
    CHECK(!s.rule.let_go(buf(0)) && !s.rule.let_go(nullptr) && s.rule.next(false, s.now) == nullptr);
    CHECK(s.rule.let_go(buf(9)) && s.rule.let_go(buf(5)));  // the earlier one does not take anything back
    for (size_t i = 2; i < 10; ++i) {
        const QueueAhead::Held* h = s.rule.next(false, s.now);
        CHECK(h && h->cb == buf(i));
        if (!h) return;
        s.submit(frame[i]);
        s.rule.gone();
    }
    CHECK(s.rule.size() == 10 && s.rule.next(false, s.now) == nullptr);
}

// The other queue's work stops coming: what is held goes, and nothing is held after that. The same when holding is not
// allowed any more.
static void test_let_go() {
    Sim s;
    arm(s);
    for (int f = 0; f < 2; ++f) {
        for (int i = 0; i < 20; ++i) s.commit(&g_frames_queue, 2 * kMs, false, true, i == 19);
        s.commit(&g_other_queue, 100 * kUs, true, false);
        s.run(60 * kMs);
    }
    for (int i = 0; i < 20; ++i) s.commit(&g_frames_queue, 2 * kMs, false, true, i == 19);
    CHECK(!s.rule.empty());
    CHECK(s.rule.next(false, s.now) == nullptr);
    CHECK(s.rule.next(true, s.now) != nullptr);
    CHECK(s.rule.next(false, s.now + QueueAhead::kArmedForNs + 60 * kMs) != nullptr);
    bool apart = true;
    CHECK(s.rule.stands({nullptr, &g_frames_queue, false, true, false}, false, s.now, &apart) && !apart);  // behind the held ones
    s.run(400 * kMs);
    CHECK(s.rule.empty());
    CHECK(!s.rule.armed(s.now));
    s.most_held = 0;
    for (int i = 0; i < 40; ++i) s.commit(&g_frames_queue, 2 * kMs, false, true, i == 39);
    CHECK(s.most_held == 0);
}

// Short command buffers go together, and what the CPU waits for is the last of its submission.
static void test_together() {
    Sim s;
    arm(s);
    // 0.2 ms each, the tenth 3 ms, the fourteenth one the CPU waits for, the last one a present.
    const auto frame = [&s](std::vector<int>* ids) {
        for (int i = 0; i < 24; ++i) {
            const int id = s.commit(&g_frames_queue, i == 9 ? 3 * kMs : 200 * kUs, false, true, i == 23, i != 13 && i != 23);
            if (ids) ids->push_back(id);
        }
    };
    for (int f = 0; f < 3; ++f) {
        frame(nullptr);
        s.commit(&g_other_queue, 100 * kUs, true, false);
        s.run(60 * kMs);
    }
    CHECK(s.rule.empty());
    const uint64_t before = s.submissions;
    std::vector<int> ids;
    frame(&ids);
    const size_t direct = ids.size() - s.rule.size();
    CHECK(direct == 10);  // 2 ms of them, the last of these the one of 3 ms
    CHECK(s.rule.together() == 4);  // up to the one the CPU waits for
    s.run(40 * kMs);
    CHECK(s.rule.empty());
    // Ten alone; 10 - 13; 14 - 18 and 19 - 23, five of 0.2 ms each.
    CHECK(s.submissions - before == 13);
    const auto buf = [&](size_t i) { return s.all[static_cast<size_t>(ids[i])]; };
    CHECK(buf(10).done == buf(13).done && buf(13).done < buf(14).done && buf(14).done == buf(18).done);
    CHECK(buf(18).done < buf(19).done && buf(19).done == buf(23).done);
    for (size_t i = 1; i < ids.size(); ++i) CHECK(buf(i).seq == buf(i - 1).seq + 1);

    // A wait for one of the middle: nothing behind it is in its submission.
    ids.clear();
    frame(&ids);
    CHECK(s.rule.let_go(&s.all[static_cast<size_t>(ids[11])]) && s.rule.together() == 2);
    s.run(40 * kMs);
    CHECK(buf(11).done < buf(12).done);
    // Of a place nothing is known about, that one goes alone.
    QueueAhead r;
    bool apart = false;
    int cb[4]{};
    r.stands({&cb[0], &g_frames_queue, false, true, false, true}, true, s.now, &apart);
    for (int& c : cb) r.hold({&c, &g_frames_queue, false, true, false, true}, s.now);
    CHECK(r.together() == 1);
}

// The time of a submission is shared out as its command buffers took it before, and settles when they change.
static void test_shares() {
    QueueAhead r;
    int64_t now = 1'000'000'000;
    uint64_t seq = 0;
    // Alone once: 0.1, 0.3 and 0.4 ms (the first number of a place is taken as it is).
    for (int i = 0; i < 3; ++i) r.submitted(++seq, false, i == 2, now);
    r.finished(1, 100 * kUs, now);
    r.finished(2, 300 * kUs, now);
    r.finished(3, 400 * kUs, now);
    CHECK(r.flying_ns() == 0);
    // Together 1.6 ms, twice as much.
    for (int i = 0; i < 3; ++i) r.submitted(++seq, false, i == 2, now, i != 2);
    CHECK(r.flying_ns() == 800 * kUs);
    r.finished(4, 1600 * kUs, now);
    CHECK(r.flying_ns() == 0);  // all of it is done with the first
    r.finished(5, 0, now);
    r.finished(6, 0, now);
    r.submitted(++seq, false, false, now);
    CHECK(near(static_cast<double>(r.flying_ns()), 150e3, 100));
    r.submitted(++seq, false, false, now);
    CHECK(near(static_cast<double>(r.flying_ns()), 600e3, 100));
    r.submitted(++seq, false, true, now);
    CHECK(near(static_cast<double>(r.flying_ns()), 1200e3, 100));
    r.finished(seq, -1, now);  // the time is not known: nothing changes but that they are done
    CHECK(r.flying_ns() == 0);
}

// Frames that take far less than the ones before: the GPU gets through its share early. Once is a hitch, again and again the
// share is too small.
static void test_dry() {
    QueueAhead r;
    int64_t now = 1'000'000'000;
    bool apart = false;
    int cb = 0;
    r.stands({&cb, &g_frames_queue, false, true, true}, true, now, &apart);
    for (uint32_t i = 0; i < QueueAhead::kArmAfter; ++i) r.stands({&cb, &g_other_queue, true, false, false}, true, now, &apart);
    CHECK(apart);
    uint64_t seq = 0;
    for (int i = 0; i < 6; ++i) r.submitted(++seq, false, i == 5, now);
    for (uint64_t q = 1; q <= seq; ++q) r.finished(q, 1500 * kUs, now += 1500 * kUs);
    r.stands({&cb, &g_other_queue, true, false, false}, true, now, &apart);
    int n = 0;
    while (!r.stands({&cb, &g_frames_queue, false, true, false}, true, now, &apart)) {
        r.submitted(++seq, false, false, now);
        ++n;
    }
    CHECK(n == 2);
    r.hold({&cb, &g_frames_queue, false, true, false}, now);
    for (uint64_t q = seq - 1; q <= seq; ++q) r.finished(q, 10 * kUs, now += 10 * kUs);
    CHECK(r.next(false, now) != nullptr);
    now += 500 * kUs;
    r.submitted(++seq, false, false, now);
    r.gone();
    int64_t dry = 0;
    CHECK(r.take_dry(&dry) == 1 && dry == 500 * kUs);
    CHECK(r.take_dry(&dry) == 0 && dry == 0);
    // The GPU running out with nothing held is the game's doing, not ours.
    r.finished(seq, 10 * kUs, now += 10 * kUs);
    r.submitted(++seq, false, false, now += 5 * kMs);
    CHECK(r.take_dry(&dry) == 0);
    r.finished(seq, 10 * kUs, now);

    // A pause of `ns` in the middle of each frame of 30 ms.
    const auto frames = [&](int count, int64_t ns) {
        for (int i = 0; i < count; ++i) {
            r.submitted(++seq, false, false, now);
            r.hold({&cb, &g_frames_queue, false, true, false}, now);
            r.finished(seq, 10 * kUs, now += 15 * kMs);
            r.submitted(++seq, false, false, now += ns);
            r.gone();
            r.finished(seq, 10 * kUs, now += 15 * kMs - ns);
        }
    };
    CHECK(r.work_ns() == QueueAhead::kWorkNs);
    // A hitch of a second, and five short pauses in ten seconds (195350): the share stays as it is.
    frames(20, 0);
    frames(1, 1000 * kMs);
    for (int i = 0; i < 5; ++i) {
        frames(1, 800 * kUs);
        frames(66, 0);
    }
    CHECK(r.take_dry(&dry) == 6 && dry == 1004 * kMs);
    CHECK(r.work_ns() == QueueAhead::kWorkNs);
    // Half a millisecond in every frame is not: more and more, up to the most.
    frames(40, 500 * kUs);
    CHECK(r.work_ns() > QueueAhead::kWorkNs && r.work_ns() <= QueueAhead::kWorkNs + 2 * QueueAhead::kWorkStepNs);
    frames(400, 500 * kUs);
    CHECK(r.work_ns() == QueueAhead::kWorkMostNs);
    // With no more of them it is the share of the start again, and no less.
    frames(1000, 0);
    CHECK(r.work_ns() == QueueAhead::kWorkNs);
}

// The thread that hands on is kept for 76 ms once, as the log lines did it in 174427: the GPU has nothing to do for as long.
// So nothing of the kind may run there (metal_runtime_submit_queue_ahead.inl: show_main).
static void test_kept() {
    const Result free = play(true, Wait::kNothing, 1.23, 200), kept = play(true, Wait::kNothing, 1.23, 200, 76 * kMs);
    std::printf("the thread that hands on is kept for 76 ms once: GPU idle %.0f ms more, the share stays at %.1f ms\n",
                (kept.idle_ms - free.idle_ms) * 100, static_cast<double>(kept.work_ns) / 1e6);
    CHECK(kept.work_ns == QueueAhead::kWorkNs);
    CHECK((kept.idle_ms - free.idle_ms) * 100 > 40);
}

int main() {
    test_frame();
    test_not_armed();
    test_order();
    test_wait();
    test_let_go();
    test_together();
    test_shares();
    test_dry();
    test_kept();
    std::printf(g_failed ? "queue_ahead: %d checks FAILED\n" : "queue_ahead: all checks passed\n", g_failed);
    return g_failed ? 1 : 0;
}
