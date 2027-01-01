// The sounds of macOS' OpenAL (runtime/audio/openal_mixer.hpp), on a PC.

#include "audio/openal_mixer.hpp"

#include <cstdio>

using namespace machlator::audio::openal;

namespace {
int g_failed = 0;
void check(bool good, const char* what) {
    if (!good) {
        std::printf("FAILED: %s\n", what);
        ++g_failed;
    }
}
bool near(float a, float b, float by = 0.002f) { return std::fabs(a - b) <= by; }

BufferRef sound(int32_t format, int32_t rate, const std::vector<int16_t>& v) {
    auto b = std::make_shared<Buffer>();
    check(make_buffer(*b, format, v.data(), static_cast<int32_t>(v.size() * 2), rate), "a format of OpenAL");
    return b;
}
std::vector<float> run(World& w, uint32_t frames, uint32_t piece = 64) {
    std::vector<float> out(static_cast<size_t>(frames) * 2, 0.0f);
    for (uint32_t at = 0; at < frames; at += piece) mix(w, out.data() + at * 2, std::min(piece, frames - at), 48000);
    return out;
}
}  // namespace

int main() {
    {  // A sound plays once, both sides full, and has stopped afterwards.
        World w;
        Source& s = w.sources[1];
        s.queue.push_back({7, sound(0x1101, 48000, std::vector<int16_t>(100, 16384))});
        s.rewind();
        s.state = kPlaying;
        const auto out = run(w, 256);
        check(near(out[0], 0.5f) && near(out[1], 0.5f), "it begins at once");
        check(near(out[90 * 2], 0.5f) && near(out[120 * 2], 0.0f), "it is as long as it was given");
        check(s.state == kStopped && s.processed() == 1, "it has stopped, its buffer is processed");
    }
    {  // Half the rate: twice as long, and a slope stays one.
        World w;
        std::vector<int16_t> v(200);
        for (size_t i = 0; i < v.size(); ++i) v[i] = static_cast<int16_t>(i * 100);
        Source& s = w.sources[1];
        s.queue.push_back({1, sound(0x1101, 24000, {v.begin(), v.begin() + 100})});
        s.queue.push_back({2, sound(0x1101, 24000, {v.begin() + 100, v.end()})});
        s.rewind();
        s.state = kPlaying;
        const auto out = run(w, 380);
        bool smooth = true;
        for (size_t i = 2; i < 370; ++i) smooth = smooth && near(out[i * 2], static_cast<float>(i) * 50.0f / 32768.0f);
        check(smooth, "two buffers behind one another sound as one");
        check(s.state == kPlaying && s.processed() == 1, "the first is processed, the second plays");
        check(s.frame_in_queue() > 185 && s.frame_in_queue() < 200, "the place in the queue");
    }
    {  // Places: right of the listener, far away, and one that goes with the listener.
        World w;
        Source& s = w.sources[1];
        s.queue.push_back({1, sound(0x1101, 48000, std::vector<int16_t>(4000, 16384))});
        s.looping = true;
        s.position = {1, 0, 0};
        s.rewind();
        s.state = kPlaying;
        auto out = run(w, 64);
        check(near(out[1], 0.5f) && near(out[0], 0.0f), "right of the listener: the right side only");
        s.position = {0, 0, -4};
        run(w, 64);
        out = run(w, 64);
        check(near(out[0], 0.125f) && near(out[1], 0.125f), "four times as far, a quarter as loud");
        w.listener.at = {0, 0, 1};
        s.position = {1, 0, 0};
        run(w, 64);
        out = run(w, 64);
        check(near(out[0], 0.5f) && near(out[1], 0.0f), "the listener turned round: now on the left");
        run(w, 20000);
        check(s.state == kPlaying && s.processed() == 0, "a loop goes on");
    }
    {  // Two channels keep their sides; 8 bits.
        World w;
        const uint8_t v[] = {192, 128, 192, 128, 192, 128, 192, 128, 192, 128, 192, 128, 192, 128, 192, 128};
        auto b = std::make_shared<Buffer>();
        check(make_buffer(*b, 0x1102, v, sizeof(v), 48000) && b->frames() == 8 && b->bytes() == 16, "eight frames of 8 bits");
        Source& s = w.sources[1];
        s.position = {5, 0, 0};
        s.queue.push_back({1, b});
        s.rewind();
        s.state = kPlaying;
        const auto out = run(w, 64);
        check(near(out[0], 0.5f) && near(out[1], 0.0f), "a stereo sound has no place");
        check(!make_buffer(*b, 0x1234, v, sizeof(v), 48000), "an unknown format is refused");
    }
    {  // Moving to an offset, a queue of nothing, and a loop of nothing.
        World w;
        Source& s = w.sources[1];
        s.queue.push_back({0, nullptr});
        s.queue.push_back({1, sound(0x1101, 48000, std::vector<int16_t>(50, 100))});
        check(s.seek(20) && s.at == 1 && s.frame == 20, "seek into the second buffer");
        check(!s.seek(50), "past the end");
        Source& e = w.sources[2];
        e.queue.push_back({0, nullptr});
        e.looping = true;
        e.rewind();
        e.state = kPlaying;
        run(w, 64);
        check(e.state == kStopped, "nothing to play ends");
    }
    std::printf(g_failed ? "openal_test: %d failed\n" : "openal_test: all passed\n", g_failed);
    return g_failed ? 1 : 0;
}
