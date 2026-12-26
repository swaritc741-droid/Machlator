#pragma once

// The time side of the screen recorder (game_recorder.cpp): which moment a frame coming out of the encoder was shown at,
// and the game's sound streams mixed into one track on the same clock. No Android here
// (tests/test_audio/recorder_time_test.cpp).

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <utility>
#include <vector>

namespace machlator::media {

// A frame enters the encoder's surface a little after it was shown (the copy has to finish first), by a different amount
// each time, and the surface stamps it with that moment. Frame by frame the moment it was shown is put back: what the
// player saw at even distances stays at even distances in the file.
class ShownTimes {
public:
    // The frame shown at `shown` was handed to the surface between `from` and `to` (all ns of one clock).
    void sent(int64_t from, int64_t to, int64_t shown) {
        sent_.push_back({from, to, shown});
        if (sent_.size() > 256) sent_.pop_front();
    }
    // `stamp`: the surface's stamp of a frame, read back from the encoder in order. Always later than the one before.
    int64_t shown(int64_t stamp) {
        constexpr int64_t kSlack = 1'000'000;  // the encoder's times are whole microseconds
        while (!sent_.empty() && sent_.front().to + kSlack < stamp) sent_.pop_front();
        int64_t t = stamp;
        if (!sent_.empty() && stamp >= sent_.front().from - kSlack) {
            t = sent_.front().shown;
            sent_.pop_front();
        }
        last_ = std::max(t, last_ + 1000);
        return last_;
    }

private:
    struct Sent {
        int64_t from, to, shown;
    };
    std::deque<Sent> sent_;
    int64_t last_ = INT64_MIN / 2;
};

// The moment a picture has in the file. The game hands its pictures over whenever they are done, the screen changes only at its
// own beat: Resident Evil Village (log 160810) gave them 12 to 65 ms apart, and on the screen of 60 Hz nearly all stood for one
// refresh. A file with the moments of the hand-over stutters where the player saw none, because the screen it is played on has a
// beat too. So the pictures go to the refreshes of the screen: one at a time, the same number of refreshes after each other as
// long as the game's speed allows it. What a game shows beyond the screen's rate (106 a second in a menu) is left out, as the
// screen left it out.
class ScreenBeat {
public:
    // A picture handed to the screen at `at` (ns). `period`: a refresh; 0 = not known, the moment stays as it is. `every`: the
    // screen's queue shows each picture (FIFO), none takes the place of another. Returns its moment, later than the one before, or
    // -1: the screen has no refresh for it.
    int64_t place(int64_t at, int64_t period, bool every) {
        const int64_t since = at - std::exchange(before_, at);
        if (period <= 0 || !begun_) {
            begun_ = true;
            last_ = std::max(at, last_ + 1000);
            return last_;
        }
        const double p = static_cast<double>(period);
        const double apart = std::clamp(static_cast<double>(since) / p, 0.0, 8.0);
        step_ = step_ < 0.0 ? apart : step_ + (apart - step_) / 8.0;
        const double off = static_cast<double>(at - last_) / p;
        // As many refreshes as the pictures are apart on average, until the file is a whole one away from the game.
        double n = std::max(1.0, std::round(step_));
        if (std::abs(off - n) > 1.0) n = std::max(1.0, std::round(off));
        // The one before has this refresh already. A queue goes on to the next, unless it is so far ahead that the refresh cannot
        // be what it was said to be.
        if (off < (every ? -3.0 : 0.0)) n = 0.0;
        if (n < 1.0) {
            ++beyond;
            return -1;
        }
        last_ += std::llround(n * p);
        ++steps[n < 4.0 ? static_cast<size_t>(n) - 1 : 3];
        return last_;
    }

    uint64_t steps[4]{};  // for the log: pictures 1, 2, 3 and more refreshes after the one before
    uint64_t beyond = 0;  // left out

private:
    int64_t last_ = INT64_MIN / 2, before_ = 0;
    double step_ = -1.0;  // refreshes from picture to picture, smoothed; -1: not known yet
    bool begun_ = false;
};

// Which of two encoders a recording goes on with: the phone's encoder block (0) or the one on the processor (1). For the first
// two seconds both get every picture. Path of Exile 2 (log 212135) keeps the GPU 100 % busy; the block then finished 19 pictures
// a second of 37, idle it does over 200, and the phone's report had each picture in it for 0.9 s. Why is not known.
class EncoderContest {
public:
    static constexpr int64_t kWarmNs = 1'000'000'000;     // the first pictures only fill the encoders
    static constexpr int64_t kLookNs = 1'200'000'000;     // then they are counted for so long,
    static constexpr int64_t kLongestNs = 6'000'000'000;  // longer when the game shows few
    static constexpr uint64_t kFewest = 15;

    // `since`: since the first picture. `pictures`: given out so far; `block`, `cpu`: finished so far. -1: not decided yet.
    int look(int64_t since, uint64_t pictures, uint64_t block, uint64_t cpu, bool ends) {
        if (!warm_ && since >= kWarmNs) {
            warm_ = true;
            from_ = {pictures, block, cpu};
        }
        if (!warm_) return ends ? 0 : -1;
        counted = {pictures - from_.pictures, block - from_.block, cpu - from_.cpu};
        const bool enough = since >= kWarmNs + kLookNs && counted.pictures >= kFewest;
        if (!enough && !ends && since < kLongestNs) return -1;
        // The block costs the game less: it stays while it keeps up, or while the other is not clearly better.
        if (counted.pictures < kFewest || counted.block * 10 >= counted.pictures * 9) return 0;
        return counted.cpu * 100 > counted.block * 115 ? 1 : 0;
    }

    struct Counts {
        uint64_t pictures = 0, block = 0, cpu = 0;
    };
    Counts counted;  // for the log

private:
    Counts from_;
    bool warm_ = false;
};

// Every stream the game plays (each with its own rate) on one 48 kHz stereo track. A stream is laid where the clock says it
// was played and goes on from there without a seam; a small drift of its device's clock is taken up by a pitch change too
// small to hear, a pause starts it at the clock's place again.
class SoundTrack {
public:
    static constexpr uint32_t kRate = 48000;
    static constexpr int64_t kSize = 1 << 17;  // 2.7 s

    struct Voice {
        bool placed = false;
        double at = 0.0;       // where the next input frame goes, in output frames
        double off = 0.0;      // how far `at` is from the clock, smoothed
        bool pulling = false;  // `off` is being taken up
        float h[4][2]{};       // the last four input frames, newest last
    };

    explicit SoundTrack(int64_t start_ns) : start_(start_ns), mix_(static_cast<size_t>(kSize) * 2, 0.0f) {}

    // `frames` stereo frames the stream played from `time_ns` on.
    void add(Voice& v, int64_t time_ns, const float* pcm, uint32_t frames, uint32_t rate) {
        if (frames == 0 || rate < 4000) return;
        const double clock = place(time_ns);
        const double ratio = static_cast<double>(kRate) / rate;
        if (!v.placed || std::abs(clock - v.at) > kRate / 5) {
            v = Voice{};
            v.placed = true;
            v.at = std::floor(clock);
        }
        v.off += (clock - v.at - v.off) * 0.05;
        if (std::abs(v.off) > kRate * 0.06) v.pulling = true;
        if (std::abs(v.off) < kRate * 0.005) v.pulling = false;
        const double step = v.pulling ? ratio * (v.off > 0 ? 1.002 : 0.998) : ratio;
        for (uint32_t f = 0; f < frames; ++f) {
            for (int k = 0; k < 3; ++k) {
                v.h[k][0] = v.h[k + 1][0];
                v.h[k][1] = v.h[k + 1][1];
            }
            v.h[3][0] = pcm[f * 2];
            v.h[3][1] = pcm[f * 2 + 1];
            // Output frames after input frame 1 and up to input frame 2 (a delay of one input frame: nothing to hear).
            const double to = v.at, from = v.at - step;
            for (int64_t o = static_cast<int64_t>(std::floor(from)) + 1; static_cast<double>(o) <= to; ++o) {
                if (o < taken_ || o >= taken_ + kSize) continue;
                const float t = static_cast<float>((static_cast<double>(o) - from) / step);
                float* const m = &mix_[static_cast<size_t>(o % kSize) * 2];
                for (int c = 0; c < 2; ++c) m[c] += curve(v.h[0][c], v.h[1][c], v.h[2][c], v.h[3][c], t);
            }
            v.at += step;
        }
    }

    // The finished track up to `until_ns`, at most `max` frames, silence where nothing played. Returns the frames given.
    uint32_t take(float* out, uint32_t max, int64_t until_ns) {
        const int64_t ready = static_cast<int64_t>(std::floor(place(until_ns))) - taken_;
        const uint32_t n = static_cast<uint32_t>(std::clamp<int64_t>(ready, 0, max));
        for (uint32_t f = 0; f < n; ++f, ++taken_) {
            float* const m = &mix_[static_cast<size_t>(taken_ % kSize) * 2];
            for (int c = 0; c < 2; ++c) {
                out[f * 2 + static_cast<uint32_t>(c)] = std::clamp(m[c], -1.0f, 1.0f);
                m[c] = 0.0f;
            }
        }
        return n;
    }

    int64_t taken() const { return taken_; }

private:
    double place(int64_t ns) const { return static_cast<double>(ns - start_) * (kRate / 1e9); }
    // The curve through b and c with a and d beside them (Catmull-Rom); t = 0 is b, t = 1 is c.
    static float curve(float a, float b, float c, float d, float t) {
        return b + 0.5f * t * (c - a + t * (2.0f * a - 5.0f * b + 4.0f * c - d + t * (3.0f * (b - c) + d - a)));
    }

    int64_t start_;
    int64_t taken_ = 0;
    std::vector<float> mix_;
};

}  // namespace machlator::media
