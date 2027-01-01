// The nodes of an AVAudioEngine that play buffers, add them up and work on the sum (runtime/audio/av_graph.hpp): what comes
// out as stereo, when a buffer goes back to the program, and that taking a node out while the sound is made is safe.
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

#include "../../runtime/audio/av_graph.hpp"

using namespace machlator::audio;

namespace {
int g_checks = 0, g_failed = 0;
#define CHECK(x)                                              \
    do {                                                      \
        ++g_checks;                                           \
        if (!(x)) {                                           \
            ++g_failed;                                       \
            std::printf("FAILED line %d: %s\n", __LINE__, #x); \
        }                                                     \
    } while (0)
bool near(double a, double b, double eps = 1e-5) { return std::fabs(a - b) <= eps; }
constexpr float k = 0.70710678f;

// What came back: the owners in order, and how many of them with their handler due.
struct Back {
    std::vector<int> owners;
    int due = 0, type = -1;
} g_back;
void back(void* owner, void*, int type, bool call) {
    g_back.owners.push_back(*static_cast<int*>(owner));
    g_back.due += call;
    g_back.type = type;
}

struct Sound {
    int id = 0;
    std::vector<float> data;
    PlayerState::Item item(uint32_t channels, bool interleaved = false, bool loops = false) {
        PlayerState::Item it;
        it.pcm.channels = channels;
        it.pcm.frames = static_cast<uint32_t>(data.size()) / channels;
        it.pcm.interleaved = interleaved;
        for (uint32_t c = 0; c < channels; ++c) it.pcm.planes[c] = data.data() + (interleaved ? 0 : c * it.pcm.frames);
        if (interleaved) {
            for (uint32_t c = 1; c < channels; ++c) it.pcm.planes[c] = nullptr;
        }
        it.owner = &id;
        it.loops = loops;
        it.callback_type = 2;
        return it;
    }
};
Sound flat(int id, uint32_t frames, std::vector<float> levels) {
    Sound s{id, {}};
    for (const float v : levels) s.data.insert(s.data.end(), frames, v);
    return s;
}

struct Player {
    std::shared_ptr<NodeLevel> level = std::make_shared<NodeLevel>();
    std::shared_ptr<PlayerState> state = std::make_shared<PlayerState>(&back);
};
GraphFormat mono(double rate = 0) { return {1, 0, {kLblMono}, rate}; }
GraphFormat stereo(double rate = 0) { return {2, 0, {kLblLeft, kLblRight}, rate}; }
GraphFormat six(double rate = 0) {
    return {6, 0, {kLblLeft, kLblRight, kLblCenter, kLblLFE, kLblLeftSurround, kLblRightSurround}, rate};
}
std::vector<float> made(NodeGraph& g, uint32_t frames, double rate = 48000) {
    std::vector<float> out(2 * frames, 0.0f);
    g.render(out.data(), frames, rate);
    return out;
}

// Names for objects the graph only compares.
int g_names[16];
void* const kEngine = &g_names[0];
void* const kOutput = &g_names[1];
void* const kMain = &g_names[2];
void* const kA = &g_names[3];
void* const kB = &g_names[4];
void* const kMix = &g_names[5];
void* const kFx = &g_names[6];
void* const kFx2 = &g_names[7];

void test_samples() {
    const float f[] = {0.5f, -0.5f, 0.25f, 1.0f};
    const double d[] = {0.5, -0.5};
    const int16_t s[] = {16384, -32768, 0, 8192};
    const int32_t l[] = {1 << 30, INT32_MIN};
    float out[2];
    PcmView v;
    v.channels = 2;
    v.interleaved = true;
    v.planes[0] = f;
    v.read(1, 0, 2, out);
    CHECK(out[0] == -0.5f && out[1] == 1.0f);
    v.kind = SampleKind::S16;
    v.planes[0] = s;
    v.read(0, 0, 2, out);
    CHECK(out[0] == 0.5f && out[1] == 0.0f);
    v.read(1, 1, 1, out);
    CHECK(out[0] == 0.25f);
    v.channels = 1;
    v.interleaved = false;
    v.kind = SampleKind::F64;
    v.planes[0] = d;
    v.read(0, 0, 2, out);
    CHECK(out[0] == 0.5f && out[1] == -0.5f);
    v.kind = SampleKind::S32;
    v.planes[0] = l;
    v.read(0, 0, 2, out);
    CHECK(out[0] == 0.5f && out[1] == -1.0f);
}

void test_player() {
    NodeGraph g;
    Player p;
    g.add_player(kA, p.level, p.state);
    CHECK(g.has(kA) && !g.has(kB) && !g.active());
    g.attach(kEngine, kA);
    g.connect(kEngine, kA, kMain, stereo(44100));
    CHECK(!g.active());  // the engine does not run yet
    CHECK(g.rate_of(kEngine) == 44100 && g.rate_of(kMain) == 0);
    g.connect(kEngine, kA, kMain, stereo());
    g.set_running(kEngine, true);
    CHECK(g.active());

    g_back = {};
    Sound one = flat(1, 100, {0.25f, 0.5f}), two = flat(2, 50, {-0.25f, -0.5f});
    p.state->schedule(one.item(2));
    p.state->schedule(two.item(2));
    auto out = made(g, 100);
    CHECK(out[0] == 0.0f && p.state->waiting() == 2);  // not told to play
    p.state->play();
    out = made(g, 120);
    CHECK(out[0] == 0.25f && out[1] == 0.5f && out[199] == 0.5f && out[200] == -0.25f && out[239] == -0.5f);
    CHECK(g_back.owners == std::vector<int>{1} && g_back.due == 1 && g_back.type == 2);
    p.state->pause();
    CHECK(made(g, 10)[0] == 0.0f && p.state->waiting() == 1);
    p.state->play();
    out = made(g, 700);  // more than one slice, and the buffer ends inside it
    CHECK(out[2 * 29] == -0.25f && out[2 * 30] == 0.0f && out[1399] == 0.0f);
    CHECK((g_back.owners == std::vector<int>{1, 2}) && p.state->played() == 150);

    // One that loops goes round until another is to take its place at its end.
    Sound loop{3, {0.1f, 0.2f, 0.3f}};
    Sound after{4, {0.9f}};
    p.state->schedule(loop.item(1, false, true));
    out = made(g, 7);
    CHECK(near(out[0], 0.1) && near(out[4], 0.3) && near(out[6], 0.1) && near(out[12], 0.1) && near(out[13], 0.1));
    p.state->schedule(after.item(1), false, true);
    out = made(g, 4);
    CHECK(near(out[0], 0.2) && near(out[2], 0.3) && near(out[4], 0.9) && out[6] == 0.0f);
    CHECK((g_back.owners == std::vector<int>{1, 2, 3, 4}));

    // One that takes the place of all others at once, and a stop: both hand back what was not played.
    p.state->schedule(one.item(2));
    p.state->schedule(two.item(2));
    p.state->schedule(after.item(1), true);
    CHECK((g_back.owners == std::vector<int>{1, 2, 3, 4, 1, 2}) && g_back.due == 6 && p.state->waiting() == 1);
    p.state->stop();
    CHECK(g_back.owners.back() == 4 && g_back.due == 7 && !p.state->playing());

    // A buffer without frames is over at once and does not hold up the next.
    Sound none{5, {}};
    p.state->schedule(none.item(1));
    p.state->schedule(after.item(1));
    p.state->play();
    CHECK(near(made(g, 1)[0], 0.9) && g_back.owners.back() == 4);

    p.state->schedule(one.item(2));
    g.set_running(kEngine, false);
    CHECK(!g.active() && made(g, 10)[0] == 0.0f);
    const int due = g_back.due;
    g.forget(kA);
    p.state = nullptr;  // the player goes: what it held goes back, the program is not called
    CHECK(g_back.owners.back() == 1 && g_back.due == due && !g.has(kA));
}

void test_mixing() {
    NodeGraph g;
    Player a, b;
    auto mix = std::make_shared<NodeLevel>();
    g.add_player(kA, a.level, a.state);
    g.add_player(kB, b.level, b.state);
    g.add_mixer(kMix, mix);
    for (void* n : {kA, kB, kMix}) g.attach(kEngine, n);
    g.connect(kEngine, kA, kMix, stereo());
    g.connect(kEngine, kB, kMix, mono());
    g.set_running(kEngine, true);
    a.state->play();
    b.state->play();
    Sound one = flat(1, 4096, {0.5f, 0.25f}), two = flat(2, 4096, {0.5f});
    a.state->schedule(one.item(2, false, true));
    b.state->schedule(two.item(1, false, true));
    CHECK(!g.active());  // the mixer leads nowhere yet
    g.connect(kEngine, kMix, kOutput, stereo());
    CHECK(g.active());
    auto out = made(g, 1);
    CHECK(near(out[0], 0.5 + 0.5 * k) && near(out[1], 0.25 + 0.5 * k));
    mix->volume = 0.5f;
    b.level->volume = 0.0f;
    a.level->volume = 0.5f;
    out = made(g, 1);
    CHECK(near(out[0], 0.125) && near(out[1], 0.0625));
    a.level->pan = 1.0f;
    out = made(g, 1);
    CHECK(out[0] == 0.0f && near(out[1], 0.0625));
    a.level->pan = -0.5f;
    out = made(g, 1);
    CHECK(near(out[0], 0.125) && near(out[1], 0.03125));
    const auto c = g.count(kEngine);
    CHECK(c.players == 2 && c.mixers == 1 && c.effects == 0);

    // A mixer in a circle with another one is not followed for ever.
    auto other = std::make_shared<NodeLevel>();
    g.add_mixer(kFx, other);
    g.attach(kEngine, kFx);
    g.connect(kEngine, kMix, kFx, stereo());
    g.connect(kEngine, kFx, kMix, stereo());
    CHECK(!g.active());
    g.connect(kEngine, kFx, kOutput, stereo());
    CHECK(g.active());
    g.disconnect_inputs(kMix);
    CHECK(!g.active());
    g.connect(kEngine, kA, kMix, stereo());
    CHECK(g.active());
    g.detach(kMix);
    CHECK(!g.active());
}

// An effect that halves what comes in and keeps note of what it was given.
struct Fx {
    int calls = 0, rc = 0;
    uint64_t time = 0;
    uint32_t frames = 0, channels = 0;
    float in[6] = {};
};
int32_t halve(void* ctx, uint64_t time, double, uint32_t frames, float* const* planes, uint32_t channels, NodeGraph::Pull pull, void* pc) {
    auto* f = static_cast<Fx*>(ctx);
    ++f->calls;
    f->time = time;
    f->frames = frames;
    f->channels = channels;
    pull(pc, frames, planes, channels);
    for (uint32_t c = 0; c < channels; ++c) {
        if (c < 6) f->in[c] = planes[c][0];
        for (uint32_t i = 0; i < frames; ++i) planes[c][i] *= 0.5f;
    }
    return f->rc;
}

void test_effect() {
    // As a game of the Asura engine has it: players into a mixer, the mixer into its own unit of six channels, that to the output.
    NodeGraph g;
    Player a, b;
    g.add_player(kA, a.level, a.state);
    g.add_player(kB, b.level, b.state);
    g.add_mixer(kMix, std::make_shared<NodeLevel>());
    g.add_effect(kFx, std::make_shared<NodeLevel>());
    for (void* n : {kA, kB, kMix, kFx}) g.attach(kEngine, n);
    g.connect(kEngine, kFx, kOutput, six(48000));
    g.connect(kEngine, kMix, kFx, six(48000));
    g.connect(kEngine, kA, kMix, six(48000));
    g.connect(kEngine, kB, kMix, stereo(48000));
    g.set_running(kEngine, true);
    Sound bed = flat(1, 1024, {0.1f, 0.2f, 0.3f, 0.4f, 0.5f, 0.6f}), side = flat(2, 1024, {0.05f, 0.0f});
    a.state->schedule(bed.item(6, false, true));
    b.state->schedule(side.item(2, false, true));
    a.state->play();
    b.state->play();
    // Without anything to run the sound goes through as it is.
    auto out = made(g, 8);
    CHECK(near(out[0], 0.15 + k * 0.3 + k * 0.5) && near(out[1], 0.2 + k * 0.3 + k * 0.6));
    Fx fx;
    g.set_effect(kFx, &halve, &fx);
    out = made(g, 1300);
    CHECK(fx.calls == 3 && fx.channels == 6 && fx.frames == 1300 - 1024 && fx.time == 8 + 1024);
    CHECK(near(fx.in[0], 0.15) && near(fx.in[1], 0.2) && near(fx.in[3], 0.4) && near(fx.in[5], 0.6));
    CHECK(near(out[0], 0.5 * (0.15 + k * 0.3 + k * 0.5)) && near(out[2599], 0.5 * (0.2 + k * 0.3 + k * 0.6)));
    fx.rc = -10876;
    CHECK(made(g, 4)[0] == 0.0f);
    fx.rc = 0;

    // Two in a row, and two that lead into each other.
    Fx second;
    g.add_effect(kFx2, std::make_shared<NodeLevel>());
    g.set_effect(kFx2, &halve, &second);
    g.attach(kEngine, kFx2);
    g.connect(kEngine, kFx, kFx2, six(48000));
    g.connect(kEngine, kFx2, kMain, stereo(48000));
    out = made(g, 4);
    CHECK(near(second.in[0], 0.5 * (0.15 + k * 0.3 + k * 0.5)) && near(out[0], 0.5 * second.in[0]));
    const int calls = second.calls;
    g.connect(kEngine, kFx2, kFx, six(48000));
    CHECK(made(g, 4)[0] == 0.0f && second.calls == calls);
    g.forget(kFx2);
    g.connect(kEngine, kFx, kOutput, six(48000));
    CHECK(made(g, 4)[0] != 0.0f);
    g.forget_engine(kEngine);
    CHECK(!g.active() && g.count(kEngine).players == 0);
}

void test_rates() {
    // A sound of 24 kHz on a stream of 48 kHz: the same pitch, and the buffers follow each other without a gap.
    std::vector<Sound> parts;  // before the graph: it gives back what is still queued when it goes
    NodeGraph g;
    Player p;
    g.add_player(kA, p.level, p.state);
    g.attach(kEngine, kA);
    g.connect(kEngine, kA, kMain, stereo(24000));
    g.set_running(kEngine, true);
    constexpr double kPi = 3.14159265358979323846;
    int at = 0;
    for (int i = 0; i < 12; ++i) {
        Sound s{i, std::vector<float>(2 * 500)};
        for (int f = 0; f < 500; ++f, ++at) s.data[f] = s.data[500 + f] = static_cast<float>(std::sin(2 * kPi * 440 * at / 24000.0));
        parts.push_back(std::move(s));
    }
    for (auto& s : parts) p.state->schedule(s.item(2));
    p.state->play();
    double worst = 0;
    int frame = 0;
    for (int i = 0; i < 40; ++i) {
        const auto out = made(g, 240);
        for (int f = 0; f < 240; ++f, ++frame) {
            if (frame > 64) worst = std::max(worst, std::fabs(out[2 * f] - std::sin(2 * kPi * 440 * frame / 48000.0)));
        }
    }
    CHECK(worst < 0.01);
    std::printf("24 kHz on 48 kHz: off by %.5f at most\n", worst);
}

void test_threads() {
    // The sound is made while players come and go, buffers are handed over and an effect is taken out: what is out of the
    // graph is not used any more.
    NodeGraph g;
    std::atomic<bool> stop{false};
    g.set_running(kEngine, true);
    static std::atomic<int> g_out{0};
    g_out = 0;
    std::thread sound([&] {
        std::vector<float> out(2 * 256);
        while (!stop) {
            if (g.active()) g.render(out.data(), 256, 48000);
            // A pause between two pieces, as a stream has it: a lock taken again at once lets nobody else in.
            const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(20);
            while (std::chrono::steady_clock::now() < until) std::this_thread::yield();
        }
    });
    static int owner = 7;
    int given = 0;
    for (int round = 0; round < 300; ++round) {
        auto state = std::make_shared<PlayerState>(+[](void*, void*, int, bool) { ++g_out; });
        auto fx = std::make_unique<Fx>();
        g.add_effect(kFx, std::make_shared<NodeLevel>());
        g.set_effect(kFx, &halve, fx.get());
        g.attach(kEngine, kFx);
        g.connect(kEngine, kFx, kOutput, six(48000));
        g.add_player(kA, std::make_shared<NodeLevel>(), state);
        g.attach(kEngine, kA);
        g.connect(kEngine, kA, kFx, stereo(48000));
        auto data = std::make_unique<std::vector<float>>(2 * 100, 0.1f);
        for (int i = 0; i < 20; ++i) {
            PlayerState::Item it;
            it.pcm.channels = 2;
            it.pcm.frames = 100;
            it.pcm.planes[0] = data->data();
            it.pcm.planes[1] = data->data() + 100;
            it.owner = &owner;
            state->schedule(it);
            ++given;
            if (i == 3) state->play();
        }
        g.forget(kFx);
        fx = nullptr;
        if (round & 1) state->stop();
        g.forget(kA);
        state = nullptr;
        data = nullptr;
    }
    stop = true;
    sound.join();
    CHECK(g_out.load() == given);
}
}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    test_samples();
    test_player();
    test_mixing();
    test_effect();
    test_rates();
    test_threads();
    std::printf("av_graph: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
