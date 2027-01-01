// runtime/darwin/thread_placement_logic.hpp: cores for the frame threads and the background work, which thread is
// which, and when the frame threads' clock is raised. No devices, no system calls.
//   g++ -std=c++20 -O2 tests/test_darwin/thread_placement_test.cpp && ./a.out

#include <cstdio>
#include <string>
#include <vector>

#include "../../runtime/darwin/thread_placement_logic.hpp"

using namespace machlator::darwin::placement;

static int g_failed = 0, g_checks = 0;
#define CHECK(cond)                                                    \
    do {                                                               \
        ++g_checks;                                                    \
        if (!(cond)) {                                                 \
            ++g_failed;                                                \
            std::printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        }                                                              \
    } while (0)

static CoreMask cores(std::initializer_list<int> list) {
    CoreMask m = 0;
    for (int c : list) m |= CoreMask{1} << c;
    return m;
}

// Slowest first, as darwin_threads.cpp reads them.
static const std::vector<CoreClass> k8sGen4 = {{2016000, cores({0, 1})}, {2803200, cores({5, 6})},
                                               {3014400, cores({2, 3, 4})}, {3206400, cores({7})}};
static const std::vector<CoreClass> k8Elite = {{3532800, cores({0, 1, 2, 3, 4, 5})}, {4320000, cores({6, 7})}};
static const std::vector<CoreClass> k8Gen2 = {{2016000, cores({0, 1, 2})}, {2803200, cores({3, 4, 5, 6})},
                                              {3187200, cores({7})}};

// A thread's Darwin policy and priority, set by pthread_attr_setschedparam, as a nice value.
static void darwin_priorities() {
    CHECK(sched_to_nice(kDarwinPolicyOther, kDarwinDefaultPriority) == 0);
    CHECK(sched_to_nice(kDarwinPolicyOther, 10) == 0);
    CHECK(sched_to_nice(kDarwinPolicyOther, 47) == -4);
    CHECK(sched_to_nice(kDarwinPolicyRoundRobin, 47) == -8);  // Wwise's sound threads
    CHECK(sched_to_nice(kDarwinPolicyFifo, 63) == -8);
    CHECK(sched_to_nice(kDarwinPolicyFifo, kDarwinDefaultPriority) == -4);
}

static void masks() {
    const CoreMask all = 0xFF;
    Masks m = pick_masks(k8sGen4, all, 2);
    CHECK(m.frame == cores({2, 3, 4, 7}));
    CHECK(m.background == cores({0, 1, 5, 6}));
    CHECK(m.helper == m.background);
    CHECK(pick_masks(k8sGen4, all, 1) == m);  // one frame thread or four: the same cores
    CHECK(pick_masks(k8sGen4, all, 4) == m);

    m = pick_masks(k8Elite, all, 2);  // main + render thread: the two prime cores
    CHECK(m.frame == cores({6, 7}));
    CHECK(m.background == cores({0, 1, 2, 3, 4, 5}));
    CHECK(m.helper == 0);
    m = pick_masks(k8Elite, all, 3);  // they would need every core: free, background work still leaves the prime ones
    CHECK(m.frame == 0);
    CHECK(m.background == cores({0, 1, 2, 3, 4, 5}));

    m = pick_masks(k8Gen2, all, 2);
    CHECK(m.frame == cores({3, 4, 5, 6, 7}));
    CHECK(m.background == cores({0, 1, 2}));
    CHECK(m.helper == 0);  // only small cores are left: touch and overlay stay free

    // The player's own choice of cores.
    CHECK(pick_masks(k8sGen4, cores({3, 7}), 2) == Masks{});
    CHECK(pick_masks(k8sGen4, cores({7}), 2) == Masks{});
    m = pick_masks(k8sGen4, cores({2, 3, 4, 5, 6}), 2);
    CHECK(m.frame == cores({2, 3, 4}));
    CHECK(m.background == cores({5, 6}));
    m = pick_masks(k8sGen4, cores({2, 3, 4, 7}), 2);  // the four fast ones only
    CHECK((m.frame & ~cores({2, 3, 4, 7})) == 0);
    CHECK((m.background & ~cores({2, 3, 4, 7})) == 0);
    // One class, or nothing readable: nothing is bound.
    CHECK(pick_masks({{2000000, 0xFF}}, all, 2) == Masks{});
    CHECK(pick_masks({}, all, 2) == Masks{});
}

// The busiest frame thread's own core, while the phone holds the other fast cores down.
static void lead() {
    const std::vector<CoreClass> oppo = {{2016000, cores({0, 1}), 569}, {2803200, cores({5, 6}), 792},
                                         {3014400, cores({2, 3, 4}), 852}, {3206400, cores({7}), 1024}};
    const CoreMask frame = cores({2, 3, 4, 7});
    CHECK(lead_cores(oppo, {1080000, 2210000, 2210000, 3206400}, frame, 2) == cores({7}));
    CHECK(lead_cores(oppo, {1080000, 2210000, 2210000, 3206400}, frame, 4) == cores({7}));
    CHECK(lead_cores(oppo, {1080000, 2210000, 2210000, 3206400}, frame, 5) == 0);      // four others on three cores
    CHECK(lead_cores(oppo, {2016000, 2803200, 3014400, 3206400}, frame, 2) == 0);      // nothing is held down
    CHECK(lead_cores(oppo, {1080000, 2210000, 2210000, 2000000}, frame, 2) == 0);      // the fastest core is held down too
    CHECK(lead_cores(oppo, {0, 0, 0, 0}, frame, 2) == 0);                              // the files are closed
    CHECK(lead_cores(oppo, {}, frame, 2) == 0);
    CHECK(lead_cores(oppo, {1080000, 2210000, 2210000, 3206400}, cores({2, 3, 4}), 2) == 0);  // core 7 is not the game's
    CHECK(lead_cores(oppo, {1080000, 2210000, 2210000, 3206400}, 0, 2) == 0);
    CHECK(lead_cores(k8Elite, {2000000, 4320000}, cores({6, 7}), 2) == 0);             // both frame cores are alike
    // Without cpu_capacity the clocks alone decide.
    CHECK(lead_cores(k8sGen4, {2016000, 2803200, 2210000, 3206400}, frame, 2) == cores({7}));
    CHECK(lead_cores(k8sGen4, {2016000, 2803200, 2500000, 3206400}, frame, 2) == 0);
}

// A loading game: the main thread alone keeps a core busy.
static void solo() {
    SoloJudge j;
    CHECK(!j.tick(0.97));
    CHECK(j.tick(0.97));
    CHECK(j.tick(0.55) && j.tick(0.55) && j.tick(0.70));  // two short waits do not end it
    CHECK(j.tick(0.10) && j.tick(0.10) && !j.tick(0.10));
    CHECK(!j.tick(0.90) && !j.tick(0.80) && !j.tick(0.90));
    const std::vector<CoreClass> oppo = {{2016000, cores({0, 1}), 569}, {2803200, cores({5, 6}), 792},
                                         {3014400, cores({2, 3, 4}), 852}, {3206400, cores({7}), 1024}};
    const CoreMask all = 0xFF;
    CHECK(lead_cores(oppo, {1080000, 2320000, 2320000, 3206400}, all, 1) == cores({7}));
    CHECK(lead_cores(k8Elite, {2000000, 4320000}, all, 1) == cores({6, 7}));
    CHECK(lead_cores(k8Elite, {3532800, 4320000}, all, 1) == 0);
    CHECK(free_cores(all, cores({7})) == cores({0, 1, 2, 3, 4, 5, 6}));
    CHECK(free_cores(all, 0) == all);
    CHECK(free_cores(cores({4, 5, 6, 7}), cores({7})) == cores({4, 5, 6, 7}));  // few cores: nothing to keep off
}

static void compile_threads() {
    const CoreMask all = 0xFF;
    const std::vector<CoreClass> k4x4 = {{2000000, cores({0, 1, 2, 3})}, {2600000, cores({4, 5, 6, 7})}};
    CHECK(compile_cores(CompileCores::kMiddle, k8sGen4, all) == cores({2, 3, 4, 5, 6}));
    CHECK(compile_cores(CompileCores::kFast, k8sGen4, all) == cores({2, 3, 4, 5, 6, 7}));
    CHECK(compile_cores(CompileCores::kBulk, k8sGen4, all) == cores({0, 1, 2, 3, 4, 5, 6}));
    CHECK(compile_cores(CompileCores::kSlow, k8sGen4, all) == cores({0, 1}));
    CHECK(compile_cores(CompileCores::kMiddle, k8Gen2, all) == cores({3, 4, 5, 6}));
    CHECK(compile_cores(CompileCores::kFast, k8Gen2, all) == cores({3, 4, 5, 6, 7}));
    CHECK(compile_cores(CompileCores::kSlow, k8Gen2, all) == cores({0, 1, 2}));
    // Two classes: there is no middle, and two prime cores are too few for what is urgent.
    CHECK(compile_cores(CompileCores::kMiddle, k8Elite, all) == 0);
    CHECK(compile_cores(CompileCores::kFast, k8Elite, all) == 0);
    CHECK(compile_cores(CompileCores::kBulk, k8Elite, all) == cores({0, 1, 2, 3, 4, 5}));
    CHECK(compile_cores(CompileCores::kSlow, k8Elite, all) == cores({0, 1, 2, 3, 4, 5}));
    CHECK(compile_cores(CompileCores::kFast, k4x4, all) == cores({4, 5, 6, 7}));
    CHECK(compile_cores(CompileCores::kBulk, k4x4, all) == 0);  // without its faster half it would take twice as long
    CHECK(compile_cores(CompileCores::kSlow, k4x4, all) == cores({0, 1, 2, 3}));
    // The player's own choice of cores is never left; nothing of a class in it = every core it has.
    CHECK(compile_cores(CompileCores::kMiddle, k8sGen4, cores({2, 3, 4, 7})) == cores({2, 3, 4}));
    CHECK(compile_cores(CompileCores::kSlow, k8sGen4, cores({2, 3, 4, 7})) == 0);
    for (const auto which : {CompileCores::kMiddle, CompileCores::kFast, CompileCores::kBulk, CompileCores::kSlow}) {
        CHECK(compile_cores(which, {{2000000, 0xFF}}, all) == 0);
        CHECK(compile_cores(which, {}, all) == 0);
    }
}

// A game that compiles its pipelines on threads of its own (Path of Exile, log 20261214_201641).
static void game_compilers() {
    const CoreMask all = 0xFF;
    std::vector<CoreClass> gen4 = k8sGen4, gen2 = k8Gen2, elite = k8Elite;
    const uint64_t c4[] = {560, 780, 840, 1024}, c2[] = {325, 800, 1024}, ce[] = {700, 1024};
    for (size_t i = 0; i < gen4.size(); ++i) gen4[i].capacity = c4[i];
    for (size_t i = 0; i < gen2.size(); ++i) gen2[i].capacity = c2[i];
    for (size_t i = 0; i < elite.size(); ++i) elite[i].capacity = ce[i];
    const CoreMask frame4 = pick_masks(gen4, all, 2).frame, frame2 = pick_masks(gen2, all, 2).frame;
    CHECK(game_compile_cores(gen4, all, frame4, false) == cores({0, 1, 5, 6}));
    CHECK(game_compile_cores(gen4, all, frame4, true) == cores({0, 1}));
    // Small cores alone would take several times as long: everything but the fastest core.
    CHECK(game_compile_cores(gen2, all, frame2, false) == cores({0, 1, 2, 3, 4, 5, 6}));
    CHECK(game_compile_cores(gen2, all, frame2, true) == cores({0, 1, 2, 3, 4, 5, 6}));
    CHECK(game_compile_cores(elite, all, cores({6, 7}), true) == cores({0, 1, 2, 3, 4, 5}));
    CHECK(game_compile_cores(elite, all, 0, false) == all);
    // Nothing known of what the cores can do: never onto the slowest alone.
    CHECK(game_compile_cores(k8sGen4, all, frame4, true) == cores({5, 6}));
    // The player's own choice of cores is never left.
    CHECK(game_compile_cores(gen4, cores({2, 3, 4, 7}), 0, true) == cores({2, 3, 4, 7}));
    CHECK(game_compile_cores(gen4, cores({3, 7}), cores({3, 7}), true) == 0);
    CHECK(game_compile_cores({{2000000, 0xFF}}, all, 0, true) == 0);
    CHECK(game_compile_cores({}, all, 0, true) == 0);

    CompileJudge j;
    CHECK(!j.tick(0.97));  // one long compile is no habit
    CHECK(!j.tick(0.0));
    CHECK(!j.tick(0.5) && j.tick(0.5));
    for (int i = 0; i < 4; ++i) CHECK(j.tick(0.0));  // the next one may take a while
    CHECK(j.tick(0.10));
    for (int i = 0; i < 4; ++i) CHECK(j.tick(0.01));
    CHECK(!j.tick(0.01));

    const float unknown = __builtin_nanf("");
    HeatJudge h;
    h.tick(false, unknown);
    CHECK(!h.sparing && !h.resting);
    h.tick(true, 0.3f);
    CHECK(h.sparing && !h.resting);
    h.tick(false, 0.3f);
    CHECK(!h.sparing);
    for (float heat : {0.82f, 0.92f, 1.10f}) {  // without a limit the shaders come first, however warm it is
        h.tick(false, heat);
        CHECK(!h.sparing && !h.resting);
    }
    h.tick(true, 0.85f);
    CHECK(h.sparing && !h.resting);
    h.tick(true, 0.92f);
    CHECK(h.sparing && h.resting);
    h.tick(true, 0.85f);
    CHECK(h.sparing && h.resting);
    h.tick(true, 0.75f);
    CHECK(h.sparing && !h.resting);
    h.tick(true, 0.95f);
    CHECK(h.resting);
    h.tick(false, 0.95f);  // the limit is taken off while the phone is hot
    CHECK(!h.sparing && !h.resting);
    h.tick(true, unknown);
    CHECK(h.sparing && !h.resting);
}

static ThreadInfo thread(int tid, const char* name, double share) {
    ThreadInfo t;
    t.tid = tid;
    t.name = name;
    t.share = share;
    return t;
}

static void roles() {
    // Death Must Die, log 20261213_190353.
    std::vector<ThreadInfo> ts;
    ts.push_back(thread(18796, "tid_496c", 0.45)), ts.back().main = true;
    ts.push_back(thread(18867, "UnityGfxDeviceW", 0.17)), ts.back().commits = true;
    ts.push_back(thread(18900, "CVDisplayLink", 0.01)), ts.back().commits = ts.back().presents = true;
    for (int i = 0; i < 7; ++i) ts.push_back(thread(18841 + i, ("Job.Worker " + std::to_string(i)).c_str(), 0.06));
    for (int i = 0; i < 16; ++i) ts.push_back(thread(18850 + i, ("Background Job." + std::to_string(i)).c_str(), 0.0));
    ts.push_back(thread(16699, ".Machlator:game", 0.15)), ts.back().app = true;
    ts.push_back(thread(18761, "RenderThread", 0.18)), ts.back().app = true, ts.back().frame_name = true;
    ts.push_back(thread(18865, "Loading.AsyncRe", 0.05));
    std::vector<Role> r = assign_roles(ts);
    CHECK(r[0] == Role::kFrame && r[1] == Role::kFrame && r[2] == Role::kFrame);
    for (int i = 0; i < 7; ++i) CHECK(r[3 + i] == Role::kFree);
    for (int i = 0; i < 16; ++i) CHECK(r[10 + i] == Role::kBackground);
    CHECK(r[26] == Role::kHelper && r[27] == Role::kHelper);  // Android's HWUI thread is no frame thread by its name
    CHECK(r[28] == Role::kFree);

    // Unreal: the engine's names; its main thread only waits.
    ts.clear();
    ts.push_back(thread(1, "main", 0.01)), ts.back().main = true;
    ts.push_back(thread(2, "GameThread", 0.8)), ts.back().frame_name = true;
    ts.push_back(thread(3, "RenderThread 1", 0.7)), ts.back().frame_name = true;
    ts.push_back(thread(4, "RHIThread", 0.4)), ts.back().frame_name = ts.back().commits = ts.back().presents = true;
    ts.push_back(thread(5, "FAsyncPurge", 0.0)), ts.back().low_class = true;
    r = assign_roles(ts);
    CHECK(r[0] == Role::kFree);
    CHECK(r[1] == Role::kFrame && r[2] == Role::kFrame && r[3] == Role::kFrame);
    CHECK(r[4] == Role::kBackground);

    // Workers that commit (an engine that encodes in parallel) are a pool, whatever else they are.
    ts.clear();
    ts.push_back(thread(1, "GameThread", 0.5)), ts.back().main = true;
    for (int i = 1; i <= 7; ++i) {
        ts.push_back(thread(1 + i, ("redDispatcher" + std::to_string(i)).c_str(), 0.6));
        ts.back().commits = ts.back().frame_name = true;
    }
    r = assign_roles(ts);
    CHECK(r[0] == Role::kFrame);
    for (int i = 1; i <= 7; ++i) CHECK(r[static_cast<size_t>(i)] == Role::kFree);

    // Near the line: a frame thread stays one until it is nearly idle.
    ts.clear();
    ts.push_back(thread(1, "a", 0.03)), ts.back().main = true;
    CHECK(assign_roles(ts)[0] == Role::kFree);
    ts[0].before = Role::kFrame;
    CHECK(assign_roles(ts)[0] == Role::kFrame);
    ts[0].share = 0.01;
    CHECK(assign_roles(ts)[0] == Role::kFree);

    // Never more than kMaxFrameThreads; the presenting one is among them.
    ts.clear();
    const char* names[] = {"a", "b", "c", "d", "e", "f"};
    for (int i = 0; i < 6; ++i) ts.push_back(thread(i + 1, names[i], 0.9 - 0.1 * i)), ts.back().commits = true;
    ts.back().presents = true;
    r = assign_roles(ts);
    CHECK(std::count(r.begin(), r.end(), Role::kFrame) == static_cast<long>(kMaxFrameThreads));
    CHECK(r[5] == Role::kFrame && r[0] == Role::kFrame && r[4] == Role::kFree);
}

// An engine that names no thread (Dying Light, log of 2026-12-30): all of them carry the first one's name.
static void unnamed_roles() {
    std::vector<ThreadInfo> ts;
    const double share[] = {0.18, 0.94, 0.93, 0.83, 0.48, 0.47, 0.46, 0.44, 0.43, 0.02};
    for (int i = 0; i < 10; ++i) {
        ts.push_back(thread(17507 + i, "MachlatorGame", share[i]));
        ts.back().unnamed = true;
        ts.back().commits = i >= 4 && i < 9;  // five encode in parallel
    }
    ts[0].main = ts[0].presents = true;
    std::vector<Role> r = assign_roles(ts);
    for (int i = 0; i < 4; ++i) CHECK(r[static_cast<size_t>(i)] == Role::kFrame);
    for (int i = 4; i < 10; ++i) CHECK(r[static_cast<size_t>(i)] == Role::kFree);
    // One of the three does less for a while and stays; one that never was one needs more than that.
    for (int i = 0; i < 4; ++i) ts[static_cast<size_t>(i)].before = Role::kFrame;
    ts[3].share = 0.55, ts[4].share = 0.55;
    r = assign_roles(ts);
    CHECK(r[3] == Role::kFrame && r[4] == Role::kFree);
    ts[3].share = 0.45;
    CHECK(assign_roles(ts)[3] == Role::kFree);
    // Workers the game has named are a pool, however busy.
    for (ThreadInfo& t : ts) t.unnamed = false;
    ts[1].before = Role::kFree;
    CHECK(assign_roles(ts)[1] == Role::kFree);
    // Busy with work no frame waits for.
    ts[1].unnamed = ts[2].unnamed = true;
    ts[1].low_class = true, ts[2].compiles = true;
    r = assign_roles(ts);
    CHECK(r[1] == Role::kBackground && r[2] == Role::kBackground);
}

static void compiler_roles() {
    std::vector<ThreadInfo> ts;
    for (int i = 0; i < 6; ++i) ts.push_back(thread(18885 + i, "MachlatorGame", 0.1));
    ts[0].main = true, ts[0].share = 0.16;
    ts[1].presents = ts[1].commits = true;
    ts[2].compiles = ts[3].compiles = true, ts[2].share = ts[3].share = 0.98;
    ts[0].compiles = true;  // the main thread stays what it is, whatever it compiles
    for (ThreadInfo& t : ts) t.unnamed = true;
    const std::vector<Role> r = assign_roles(ts);
    CHECK(r[0] == Role::kFrame && r[1] == Role::kFrame);
    CHECK(r[2] == Role::kBackground && r[3] == Role::kBackground);
    CHECK(r[4] == Role::kFree && r[5] == Role::kFree);
}

using Event = BoostController::Event;
static BoostInput in(double period, double gpu, double cpu, bool hot = false) {
    return BoostInput{period, 16.56, gpu, cpu, hot};
}

static void boost() {
    {  // Death Must Die: 25 ms a frame, GPU 6 ms, main thread 11 ms; full clock brings 18 ms.
        BoostController b;
        CHECK(b.tick(in(25, 6, 11)) == Event::kNone);
        CHECK(b.tick(in(25, 6, 11)) == Event::kNone);
        CHECK(b.tick(in(25, 6, 11)) == Event::kTrial);
        CHECK(b.level() == BoostController::kFull);
        CHECK(b.tick(in(24, 6, 11)) == Event::kNone);  // the change itself is not judged
        CHECK(b.tick(in(18, 6, 7)) == Event::kNone);
        CHECK(b.tick(in(18, 6, 7)) == Event::kNone);
        CHECK(b.tick(in(18, 6, 7)) == Event::kNone);
        CHECK(b.tick(in(18, 6, 7)) == Event::kKept);
        CHECK(b.before_ms() > 24.9 && b.before_ms() < 25.1 && b.after_ms() > 17.9 && b.after_ms() < 18.1);
        for (int i = 0; i < 300; ++i) CHECK(b.tick(in(18, 6, 7)) == Event::kNone);
        CHECK(b.level() == BoostController::kFull);
        // The game keeps its rate now: down step by step, up again when it misses frames.
        Event e = Event::kNone;
        int ticks = 0;
        while (e == Event::kNone && ticks++ < 50) e = b.tick(in(16.6, 6, 6.5));
        CHECK(e == Event::kLowered && b.level() < BoostController::kFull && b.active());
        CHECK(b.tick(in(20, 6, 9)) == Event::kRaised);
        CHECK(b.level() == BoostController::kFull);
        e = Event::kNone;
        int longer = 0;
        while (e == Event::kNone && longer++ < 100) e = b.tick(in(16.6, 6, 6.5));
        CHECK(e == Event::kLowered && longer > ticks);  // it waits longer before it tries again
    }
    {  // A game that caps itself at 30: no gain, and the trials get rare.
        BoostController b;
        int boosted = 0, trials = 0;
        for (int i = 0; i < 600; ++i) {
            if (b.tick(in(33.1, 6, 10)) == Event::kTrial) ++trials;
            boosted += b.active();
        }
        CHECK(trials >= 3 && trials <= 6);
        CHECK(boosted < 40);
    }
    {  // The GPU holds the frames back, or the CPU has nothing to do: never tried.
        BoostController b;
        for (int i = 0; i < 100; ++i) CHECK(b.tick(in(30, 28, 12)) == Event::kNone);
        for (int i = 0; i < 100; ++i) CHECK(b.tick(in(33, 5, 4)) == Event::kNone);
        for (int i = 0; i < 100; ++i) CHECK(b.tick(in(16.6, 5, 9)) == Event::kNone);
        CHECK(!b.active());
    }
    {  // Divinity: 34 ms a frame, 5 ms on the busiest thread, 53 ms on all of them: each waits for the one before.
        auto chain = [](double period, double gpu, double cpu, double all) {
            BoostInput v = in(period, gpu, cpu);
            v.all_cpu_ms = all;
            return v;
        };
        BoostController b;
        for (int i = 0; i < 2; ++i) CHECK(b.tick(chain(45, 1.5, 5, 53)) == Event::kNone);
        CHECK(b.tick(chain(45, 1.5, 5, 53)) == Event::kTrial);
        for (int i = 0; i < 4; ++i) CHECK(b.tick(chain(28, 1.3, 5, 45)) == Event::kNone);
        CHECK(b.tick(chain(28, 1.3, 5, 45)) == Event::kKept);
        for (int i = 0; i < 100; ++i) CHECK(b.tick(chain(34, 1.5, 5, 50)) == Event::kNone);
        CHECK(b.active());
        // Little work on all threads together, or a GPU with half a frame to do: as before.
        for (int i = 0; i < 3; ++i) CHECK(b.tick(chain(34, 1.5, 5, 12)) == Event::kNone);
        CHECK(b.tick(chain(34, 1.5, 5, 12)) == Event::kOff);
        for (int i = 0; i < 100; ++i) CHECK(b.tick(chain(34, 20, 5, 50)) == Event::kNone);
        // A game with a limit of 30 of its own: tried now and then, never kept.
        BoostController c;
        int boosted = 0;
        for (int i = 0; i < 600; ++i) {
            c.tick(chain(33.1, 2, 5, 40));
            boosted += c.active();
        }
        CHECK(boosted < 40);
    }
    {  // Heat ends it at once and for a while; a pause (loading) ends it too.
        BoostController b;
        for (int i = 0; i < 3; ++i) b.tick(in(25, 6, 11));
        CHECK(b.active());
        CHECK(b.tick(in(25, 6, 11, true)) == Event::kHot);
        CHECK(!b.active());
        for (int i = 0; i < 20; ++i) CHECK(b.tick(in(25, 6, 11)) == Event::kNone);
        CHECK(!b.active());
        BoostController c;
        for (int i = 0; i < 3; ++i) c.tick(in(25, 6, 11));
        c.pause();
        CHECK(!c.active() && c.level() == 0);
        CHECK(c.tick(in(25, 6, 11)) == Event::kNone);
    }
    {  // Kept, then the scene changes to one the GPU limits: off after a few seconds.
        BoostController b;
        for (int i = 0; i < 3; ++i) b.tick(in(25, 6, 11));
        for (int i = 0; i < 5; ++i) b.tick(in(18, 6, 7));
        CHECK(b.active());
        Event e = Event::kNone;
        for (int i = 0; i < 4 && e == Event::kNone; ++i) e = b.tick(in(30, 29, 7));
        CHECK(e == Event::kOff && !b.active());
    }
    {  // Raised for 60 fps, then the player limits the game to 30: off at once, and judged afresh.
        BoostController b;
        for (int i = 0; i < 3; ++i) b.tick(in(25, 6, 11));
        for (int i = 0; i < 5; ++i) b.tick(in(18, 6, 7));
        CHECK(b.active());
        const BoostInput slow{33.3, 33.3, 23, 12, false};
        CHECK(b.tick(slow) == Event::kNewTarget && !b.active() && b.level() == 0);
        for (int i = 0; i < 100; ++i) CHECK(b.tick(slow) == Event::kNone);
        CHECK(!b.active());
        // The limit is lifted: nothing was raised, and it may be tried again at once.
        CHECK(b.tick(in(25, 6, 11)) == Event::kNone);
        for (int i = 0; i < 2; ++i) CHECK(b.tick(in(25, 6, 11)) == Event::kNone);
        CHECK(b.tick(in(25, 6, 11)) == Event::kTrial);
        // The display link's tick moves a little all the time: no new target.
        BoostInput near = in(18, 6, 7);
        near.target_ms = 17.2;
        CHECK(b.tick(near) == Event::kNone && b.active());
    }
    {  // Cronos, a heavy view under a limit of 40: the GPU is busy 91 % of the frame, but stands idle 2.5 ms of it with
       // nothing to do because the CPU at half its clock is not ready. The CPU is worth raising although "GPU-bound".
        const BoostInput starved{28.4, 25.0, 25.8, 6.3, false, 2.5};
        BoostInput full = starved;
        full.starved_ms = 0.0;
        BoostController never;
        for (int i = 0; i < 100; ++i) CHECK(never.tick(full) == Event::kNone);
        BoostController b;
        Event e = Event::kNone;
        int ticks = 0;
        while (e == Event::kNone && ticks++ < 10) e = b.tick(starved);
        CHECK(e == Event::kTrial && ticks == 2 && b.starving());
        // The GPU has work all the time now: 2 ms less a frame is all there was to win, and it is kept.
        const BoostInput fed{26.4, 25.0, 25.8, 4.5, false, 0.4};
        e = Event::kNone;
        for (int i = 0; i < 6 && e == Event::kNone; ++i) e = b.tick(fed);
        CHECK(e == Event::kKept);
        for (int i = 0; i < 100; ++i) CHECK(b.tick(fed) == Event::kNone);  // the wait it cured does not end it
        CHECK(b.active());
        // At the limit: down again step by step, and off.
        const BoostInput held{25.0, 25.0, 20.0, 4.5, false, 0.0};
        for (int i = 0; i < 300 && b.active(); ++i) b.tick(held);
        CHECK(!b.active() && !b.starving());
        // A clock that does not shorten the frames is given up here too.
        BoostController c;
        for (int i = 0; i < 2; ++i) c.tick(starved);
        CHECK(c.active());
        e = Event::kNone;
        for (int i = 0; i < 6 && e == Event::kNone; ++i) e = c.tick(starved);
        CHECK(e == Event::kNoGain && !c.active() && !c.starving());
        // In time: an idle GPU is what a limit is for.
        BoostController d;
        for (int i = 0; i < 100; ++i) CHECK(d.tick(BoostInput{25.1, 25.0, 18.0, 6.0, false, 5.0}) == Event::kNone);
        // The game's own limit of 30 under ours of 60: the GPU is idle for half of the frame, and no clock changes that.
        for (const bool hold : {false, true}) {
            BoostInput own{33.3, 16.7, 15.0, 4.0, false, 17.0};
            own.hold = hold;
            BoostController g;
            for (int i = 0; i < 100; ++i) CHECK(g.tick(own) == Event::kNone);
        }
    }
    {  // Held: raised at once, not given up when the view gets heavier, never fully off at the limit, back up in a second.
        BoostInput heavy{28.4, 25.0, 25.8, 6.3, false, 2.5};
        heavy.hold = true;
        BoostController b;
        CHECK(b.tick(heavy) == Event::kStarved && b.level() == BoostController::kFull);
        BoostInput heavier = heavy;
        heavier.period_ms = 33.0;
        for (int i = 0; i < 100; ++i) CHECK(b.tick(heavier) == Event::kNone && b.level() == BoostController::kFull);
        BoostInput held{25.0, 25.0, 20.0, 4.5, false, 0.0};
        held.hold = true;
        for (int i = 0; i < 300; ++i) b.tick(held);
        CHECK(b.active() && b.level() < BoostController::kFull);
        CHECK(b.tick(heavy) == Event::kRaised && b.level() == BoostController::kFull);
        heavy.hot = true;
        CHECK(b.tick(heavy) == Event::kHot && !b.active());
        BoostInput full = heavy;  // a GPU with work all the time is no reason
        full.hot = false;
        full.starved_ms = 0.0;
        BoostController c;
        for (int i = 0; i < 100; ++i) CHECK(c.tick(full) == Event::kNone);
    }
    {  // Held, a warm phone: an easy second is judged by the lower heat limit. It must not close the way for the heavy
       // second after it (Cronos walks H2, H3, 2026-12-22: raised 20 s late, in the heaviest part of the route).
        BoostInput easy{20.0, 16.7, 19.9, 6.0, true, 0.1};
        easy.hold = true;
        BoostInput heavy{25.0, 16.7, 23.0, 6.3, false, 2.0};
        heavy.hold = true;
        BoostController b;
        for (int i = 0; i < 5; ++i) CHECK(b.tick(easy) == Event::kNone);
        CHECK(b.tick(heavy) == Event::kStarved && b.active());
        // Too hot while raised: off, and for a while.
        heavy.hot = true;
        CHECK(b.tick(heavy) == Event::kHot && !b.active());
        heavy.hot = false;
        for (int i = 0; i < 20; ++i) CHECK(b.tick(heavy) == Event::kNone);
    }
    {  // No numbers: nothing happens.
        BoostController b;
        CHECK(b.tick(BoostInput{}) == Event::kNone);
    }
}

int main() {
    darwin_priorities();
    masks();
    lead();
    solo();
    compile_threads();
    game_compilers();
    roles();
    unnamed_roles();
    compiler_roles();
    boost();
    std::printf("thread_placement_test: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
