// recorder_time.hpp: the shown times of recorded frames and the mixed sound track. recorder_picture.hpp: a picture laid out
// as an encoder wants it.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <random>
#include <vector>

#include "media/recorder_picture.hpp"
#include "media/recorder_time.hpp"

using namespace machlator::media;

static int g_failed = 0, g_checks = 0;
#define CHECK(c)                                                  \
    do {                                                          \
        ++g_checks;                                               \
        if (!(c)) {                                               \
            ++g_failed;                                           \
            std::printf("FAIL line %d: %s\n", __LINE__, #c);      \
        }                                                         \
    } while (0)

// Every pixel where the encoder looks for it, nothing past what it said its buffer has.
static void pictures() {
    struct { uint32_t w, h, row, rows; } const kinds[] = {{720, 1280, 768, 1280}, {720, 1280, 720, 1280}, {1078, 486, 1152, 512}, {2, 2, 2, 2}};
    for (const auto& k : kinds) {
        for (const bool planar : {false, true}) {
            const uint32_t from_row = (k.w + 15) & ~15u;
            std::vector<uint8_t> from(static_cast<size_t>(from_row) * k.h * 3 / 2, 0xEE);
            auto y_at = [](uint32_t x, uint32_t y) { return static_cast<uint8_t>(x * 7 + y * 13); };
            auto c_at = [](uint32_t x, uint32_t y, int which) { return static_cast<uint8_t>(x * 5 + y * 3 + which * 101); };
            for (uint32_t y = 0; y < k.h; ++y) {
                for (uint32_t x = 0; x < k.w; ++x) from[static_cast<size_t>(y) * from_row + x] = y_at(x, y);
            }
            for (uint32_t y = 0; y < k.h / 2; ++y) {
                for (uint32_t x = 0; x < k.w; ++x) from[static_cast<size_t>(k.h + y) * from_row + x] = c_at(x / 2, y, x & 1);
            }
            const PictureLayout l{k.w, k.h, k.row, k.rows, planar};
            CHECK(l.valid());
            CHECK(l.least_bytes() <= l.bytes());
            std::vector<uint8_t> out(l.least_bytes() + 16, 0x5A);
            put_picture(from.data(), from_row, l, out.data());
            bool same = true;
            for (uint32_t y = 0; y < k.h; ++y) {
                for (uint32_t x = 0; x < k.w; ++x) same &= out[static_cast<size_t>(y) * k.row + x] == y_at(x, y);
            }
            CHECK(same);
            const size_t luma = static_cast<size_t>(k.row) * k.rows;
            for (uint32_t y = 0; y < k.h / 2; ++y) {
                for (uint32_t x = 0; x < k.w / 2; ++x) {
                    for (int which = 0; which < 2; ++which) {
                        const size_t at = planar ? luma + which * (luma / 4) + static_cast<size_t>(y) * (k.row / 2) + x
                                                 : luma + static_cast<size_t>(y) * k.row + x * 2 + which;
                        same &= out[at] == c_at(x, y, which);
                    }
                }
            }
            CHECK(same);
            for (size_t i = l.least_bytes(); i < out.size(); ++i) same &= out[i] == 0x5A;
            CHECK(same);
        }
    }
    CHECK(!(PictureLayout{720, 1280, 700, 1280, false}.valid()));
    CHECK(!(PictureLayout{720, 1280, 768, 1200, false}.valid()));
    CHECK(!(PictureLayout{0, 0, 0, 0, false}.valid()));
}

static void times() {
    // 120 frames a second, handed over 2 to 14 ms late, stamped somewhere inside the hand-over, every seventh one lost.
    std::mt19937 rnd(7);
    auto in = [&](int64_t a, int64_t b) { return a + static_cast<int64_t>(rnd() % static_cast<uint32_t>(b - a)); };
    ShownTimes t;
    std::vector<int64_t> stamps, want;
    int64_t last_to = 0;
    for (int i = 0; i < 2000; ++i) {
        const int64_t shown = 1'000'000'000 + i * 8'333'333LL;
        const int64_t from = std::max(shown + in(2'000'000, 14'000'000), last_to + 2'100'000), to = from + in(50'000, 900'000);
        last_to = to;
        t.sent(from, to, shown);
        if (i % 7 == 3) continue;
        stamps.push_back(in(from, to) / 1000 * 1000);
        want.push_back(shown);
        if (stamps.size() == 5) {  // the encoder is a few frames behind
            int bad = 0;
            for (size_t k = 0; k < stamps.size(); ++k) bad += t.shown(stamps[k]) != want[k];
            CHECK(bad == 0);
            stamps.clear();
            want.clear();
        }
    }
    // A stamp nothing is known of stays as it is, and time never goes back.
    ShownTimes u;
    CHECK(u.shown(5'000'000'000) == 5'000'000'000);
    CHECK(u.shown(4'000'000'000) == 5'000'001'000);
    u.sent(6'000'000'000, 6'000'100'000, 5'990'000'000);
    CHECK(u.shown(6'000'050'000) == 5'990'000'000);
}

// Pictures `fps` a second, each up to `jitter` ms late, on a screen with refreshes of `period`.
struct Placed {
    std::vector<int64_t> calls, file;
    ScreenBeat beat;
    int off_grid = 0, backwards = 0;
    double farthest = 0.0;  // refreshes between a hand-over and its moment in the file
};
static Placed place(double fps, double jitter, int64_t period, bool every, double seconds, int bunch = 1) {
    std::mt19937 rnd(11);
    Placed r;
    int64_t before = 0;
    for (int i = 0; i < fps * seconds; ++i) {
        // `bunch` pictures leave together, as a generated frame and the real one behind it.
        const double due = (i - i % bunch) / fps * 1e9 + (i % bunch) * 2e6;
        const int64_t at = std::max(before + 100'000, 1'000'000'000 + static_cast<int64_t>(due + jitter * 1e6 * (rnd() % 1000) / 1000.0));
        before = at;
        r.calls.push_back(at);
        const int64_t t = r.beat.place(at, period, every);
        if (t < 0) continue;
        if (!r.file.empty()) {
            const int64_t d = t - r.file.back(), n = (d + period / 2) / period;
            r.off_grid += std::abs(d - n * period) > 2;
            r.backwards += d <= 0;
        }
        r.farthest = std::max(r.farthest, std::abs(static_cast<double>(at - t)) / static_cast<double>(period));
        r.file.push_back(t);
    }
    return r;
}

// How often a picture stands for another number of refreshes than the one before it when a player with a screen of 60 Hz shows
// the file: each refresh the newest picture whose time has come. Also counts the pictures it never shows.
static int uneven(const std::vector<int64_t>& t, int* skipped) {
    const double p = 1e9 / 60.0;
    int changes = 0, last = 0;
    *skipped = 0;
    int64_t slot = 0;
    for (size_t i = 0; i + 1 < t.size(); ++i) {
        const auto at = [&](size_t k) { return static_cast<int64_t>(std::ceil(static_cast<double>(t[k] - t[0]) / p + 0.3)); };
        slot = at(i + 1) - at(i);
        if (slot == 0) ++*skipped;
        changes += i > 0 && slot != last;
        last = static_cast<int>(slot);
    }
    return changes;
}

static void beats() {
    constexpr int64_t k60 = 16'630'000, k120 = 8'279'000;
    int lost = 0;
    {
        // Resident Evil Village: 57.5 a second on 60 Hz, 12 to 30 ms apart. The rates alone ask for a second refresh now and then.
        const Placed r = place(57.5, 12.0, k60, false, 60.0);
        const double needed = (1e9 / k60 - 57.5) * 60.0;
        CHECK(r.off_grid == 0 && r.backwards == 0 && r.beat.beyond == 0);
        CHECK(r.beat.steps[2] == 0 && r.beat.steps[3] == 0);
        CHECK(static_cast<double>(r.beat.steps[1]) < needed + 4.0);
        CHECK(r.farthest < 2.0);
        const int before = uneven(r.calls, &lost), lost_before = lost, now = uneven(r.file, &lost);
        std::printf("  57.5 fps on 60 Hz, 60 s: changes of pace %d -> %d, pictures a player skips %d -> %d\n", before, now, lost_before, lost);
        CHECK(now * 2 < before && lost * 4 < lost_before);
    }
    {
        // A menu at 106 a second: every refresh has a picture, the others are left out.
        const Placed r = place(106.0, 3.0, k60, false, 60.0);
        CHECK(r.off_grid == 0 && r.backwards == 0);
        CHECK(r.beat.steps[1] + r.beat.steps[2] + r.beat.steps[3] == 0);
        CHECK(std::abs(static_cast<double>(r.file.size()) - 60.0 * 1e9 / k60) < 5.0);
        CHECK(r.file.size() + r.beat.beyond == r.calls.size());
        const int before = uneven(r.calls, &lost), now = uneven(r.file, &lost);
        std::printf("  106 fps on 60 Hz, 60 s: changes of pace %d -> %d, %zu of %zu pictures kept\n", before, now, r.file.size(), r.calls.size());
        CHECK(now * 4 < before);
    }
    // Steady speeds stay steady whatever the hand-over does.
    CHECK(place(30.0, 9.0, k60, false, 60.0).beat.steps[1] > 1790);
    CHECK(place(60.0, 9.0, k60, true, 60.0).beat.beyond == 0);
    {
        const Placed r = place(120.0, 5.0, k120, false, 60.0);
        CHECK(r.off_grid == 0 && r.beat.beyond < 30 && r.beat.steps[1] < 90);
    }
    {
        // The queue shows both pictures of a pair that left together, at two refreshes.
        const Placed r = place(60.0, 1.0, k60, true, 60.0, 2);
        CHECK(r.off_grid == 0 && r.backwards == 0 && r.beat.beyond == 0 && r.file.size() == r.calls.size());
        CHECK(r.beat.steps[0] > 3500);
    }
    {
        // The game speeds up, slows down, stops for two seconds: the file stays beside it.
        ScreenBeat b;
        int64_t at = 5'000'000'000, last = 0;
        double worst = 0.0;
        for (int i = 0; i < 4000; ++i) {
            at += i == 1000 ? 2'000'000'000 : i < 1500 ? 17'400'000 : i < 2500 ? 41'000'000 : 9'500'000;
            const int64_t t = b.place(at, k60, false);
            if (t < 0) continue;
            CHECK(t > last);
            last = t;
            worst = std::max(worst, std::abs(static_cast<double>(at - t)) / k60);
        }
        CHECK(worst < 2.0);
    }
    // A screen said to be half as fast as it is: the file does not run away from the game.
    CHECK(place(120.0, 1.0, k60, true, 60.0).farthest < 5.0);
    // No refresh known: every picture keeps its moment.
    ScreenBeat b;
    CHECK(b.place(1'000'000'000, 0, false) == 1'000'000'000);
    CHECK(b.place(1'003'000'000, 0, false) == 1'003'000'000);
}

static constexpr double kPi = 3.14159265358979;

// Plays a 440 Hz tone at `rate` in blocks, `ppm` off the clock, with jittered callback times; returns the track.
static std::vector<float> play(uint32_t rate, uint32_t block, double ppm, double seconds, SoundTrack& track) {
    std::mt19937 rnd(3);
    SoundTrack::Voice v;
    std::vector<float> pcm(block * 2), out, part(4096 * 2);
    uint64_t n = 0;
    const double real = rate * (1.0 + ppm * 1e-6);
    while (static_cast<double>(n) / real < seconds) {
        const double at = static_cast<double>(n) / real + static_cast<double>(rnd() % 3000) * 1e-6;
        for (uint32_t f = 0; f < block; ++f, ++n) {
            pcm[f * 2] = pcm[f * 2 + 1] = 0.5f * static_cast<float>(std::sin(2 * kPi * 440.0 * static_cast<double>(n) / rate));
        }
        const int64_t now = static_cast<int64_t>(at * 1e9);
        track.add(v, now, pcm.data(), block, rate);
        for (uint32_t got; (got = track.take(part.data(), 4096, now - 250'000'000)) != 0;) {
            out.insert(out.end(), part.begin(), part.begin() + got * 2);
        }
    }
    return out;
}

// The largest difference from a sine of the same pitch over windows of 100 ms, the phase fitted.
static double worst_error(const std::vector<float>& x, size_t from) {
    double worst = 0.0;
    constexpr size_t kWin = 4800;
    for (size_t s = from; (s + kWin) * 2 < x.size(); s += kWin) {
        double a = 0, b = 0;
        for (size_t f = 0; f < kWin; ++f) {
            const double w = 2 * kPi * 440.0 * static_cast<double>(f) / SoundTrack::kRate;
            a += static_cast<double>(x[(s + f) * 2]) * std::sin(w);
            b += static_cast<double>(x[(s + f) * 2]) * std::cos(w);
        }
        a *= 2.0 / kWin;
        b *= 2.0 / kWin;
        for (size_t f = 0; f < kWin; ++f) {
            const double w = 2 * kPi * 440.0 * static_cast<double>(f) / SoundTrack::kRate;
            worst = std::max(worst, std::abs(static_cast<double>(x[(s + f) * 2]) - a * std::sin(w) - b * std::cos(w)));
        }
    }
    return worst;
}

static void sound() {
    for (uint32_t rate : {48000u, 44100u, 96000u, 24000u}) {
        SoundTrack track(0);
        const std::vector<float> x = play(rate, 480, 0.0, 5.0, track);
        CHECK(x.size() / 2 > 4.6 * 48000);
        const double e = worst_error(x, 4800);
        if (e > 0.01) std::printf("  rate %u: error %.4f\n", rate, e);
        CHECK(e < 0.01);  // no seam, no click
    }
    // A device clock 300 ppm off over ten minutes (180 ms): no jump, and at the end still beside the clock.
    {
        SoundTrack track(0);
        const std::vector<float> x = play(48000, 960, 300.0, 600.0, track);
        double jump = 0.0;
        for (size_t f = 9600; f + 1 < x.size() / 2; ++f) jump = std::max(jump, static_cast<double>(std::abs(x[f * 2 + 2] - x[f * 2])));
        CHECK(jump < 0.05);  // a 440 Hz tone of 0.5 moves by 0.029 a frame
    }
    // Two streams add up; a pause is silence and the stream comes back at the clock's place.
    {
        SoundTrack track(1'000'000'000);
        SoundTrack::Voice a, b;
        std::vector<float> one(480 * 2, 0.25f), out(48000 * 2);
        for (int i = 0; i < 20; ++i) {
            track.add(a, 1'000'000'000 + i * 10'000'000LL, one.data(), 480, 48000);
            track.add(b, 1'000'000'000 + i * 10'000'000LL, one.data(), 480, 48000);
        }
        for (int i = 60; i < 70; ++i) track.add(a, 1'000'000'000 + i * 10'000'000LL, one.data(), 480, 48000);
        const uint32_t n = track.take(out.data(), 48000, 2'000'000'000);
        CHECK(n == 48000);
        CHECK(std::abs(out[4800 * 2] - 0.5f) < 1e-4f);
        CHECK(out[20000 * 2] == 0.0f);
        CHECK(std::abs(out[31000 * 2] - 0.25f) < 1e-4f);
        CHECK(out[28700 * 2] == 0.0f);
        CHECK(track.take(out.data(), 48000, 2'000'000'000) == 0);
    }
    // What comes from before the beginning or too late is left out, loud sums are held at full scale.
    {
        SoundTrack track(0);
        SoundTrack::Voice a, b;
        std::vector<float> loud(4800 * 2, 0.9f), out(9600 * 2);
        track.add(a, -50'000'000, loud.data(), 4800, 48000);
        track.add(b, 0, loud.data(), 4800, 48000);
        CHECK(track.take(out.data(), 9600, 100'000'000) == 4800);
        float top = 0.0f;
        for (float s : out) top = std::max(top, std::abs(s));
        CHECK(top <= 1.0f && top > 0.99f);
        track.add(b, 0, loud.data(), 480, 48000);  // long taken
        CHECK(track.take(out.data(), 9600, 200'000'000) == 4800);
    }
}

// Two encoders at the beginning of a recording: pictures at `shown` a second, finished at `block` and `cpu` a second after
// `late` seconds. Returns the choice and when it was made.
static int contest(double shown, double block, double cpu, double late, double* at = nullptr, double ends_at = 1e9) {
    EncoderContest c;
    for (int ms = 0; ms < 20000; ms += 8) {
        const double t = ms * 1e-3;
        const auto n = [&](double rate, double from) { return static_cast<uint64_t>(std::max(0.0, (t - from) * rate)); };
        const uint64_t given = n(shown, 0.0);
        const int k = c.look(static_cast<int64_t>(ms) * 1'000'000, given, std::min(given, n(block, late)), std::min(given, n(cpu, 0.05)), t >= ends_at);
        if (k >= 0) {
            if (at) *at = t;
            return k;
        }
    }
    return -1;
}

static void contests() {
    double at = 0.0;
    CHECK(contest(37, 19.3, 100, 0.22, &at) == 1 && at > 2.1 && at < 2.3);  // log 212135: 19 of 37 pictures a second, the processor goes on
    CHECK(contest(37, 9.4, 100, 0.3) == 1);  // an encoder at 9 of 37
    CHECK(contest(37, 220, 100, 0.22) == 0 && contest(60, 59, 100, 0.22) == 0);  // an encoder that keeps up stays
    CHECK(contest(60, 40, 42, 0.2) == 0);  // both too slow and much the same: the phone's
    CHECK(contest(60, 30, 50, 0.2) == 1);  // both too slow: the better one
    CHECK(contest(37, 19.3, 0, 0.2) == 0);  // nothing from the processor's
    CHECK(contest(8, 4, 100, 0.2, &at) == 1 && at > 2.8 && at < 3.2);  // few pictures: it looks for longer
    CHECK(contest(1, 0.5, 100, 0.2, &at) == 0 && at < 6.1);  // hardly any (a loading screen): the phone's, and not later than that
    CHECK(contest(37, 19.3, 100, 0.22, &at, 0.5) == 0 && at < 0.6);  // the recording ends at once
    CHECK(contest(37, 19.3, 100, 0.22, &at, 1.8) == 1 && at < 1.9);  // it ends while they are counted
}

int main() {
    contests();
    pictures();
    times();
    beats();
    sound();
    std::printf("recorder_time: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
