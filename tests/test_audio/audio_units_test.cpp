// Mixer units, sample rate change and AudioConverter (runtime/audio), used as eON's DirectSound uses them: one 3D mixer, a
// bus per sound, a converter per bus that reads a (looping) buffer.
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#include "../../runtime/audio/audio_converter.hpp"
#include "../../runtime/audio/audio_mixer.hpp"

using namespace machlator::audio;

namespace {
int g_checks = 0, g_failed = 0;
void check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) {
        ++g_failed;
        std::printf("FAILED: %s\n", what);
    }
}
bool near(double a, double b, double eps) { return std::fabs(a - b) <= eps; }
constexpr double kPi = 3.14159265358979323846;

StreamDesc pcm16(double rate, uint32_t ch) {
    return {rate, kFormatLpcm, kFmtFlagSignedInt | kFmtFlagPacked, 2 * ch, 1, 2 * ch, ch, 16, 0};
}

// A game's sound buffer and what its callbacks do with it.
struct Sound {
    AudioConverter* conv = nullptr;
    std::vector<uint8_t> data;
    uint32_t packet = 0, at = 0;
    bool loop = false, over = false;
    int32_t error = 0;
    int calls = 0;
};
int32_t input(AudioConverter*, uint32_t* io, AudioBufferList* abl, AudioStreamPacketDescription**, void* user) {
    auto* s = static_cast<Sound*>(user);
    ++s->calls;
    if (s->error) return s->error;
    const uint32_t left = (static_cast<uint32_t>(s->data.size()) - s->at) / s->packet;
    *io = std::min(*io, left);
    abl->mBuffers[0].mData = *io ? s->data.data() + s->at : nullptr;
    abl->mBuffers[0].mDataByteSize = *io * s->packet;
    s->at += *io * s->packet;
    if (s->loop && s->data.size() - s->at < s->packet) s->at = 0;
    return 0;
}
int32_t render(void* ref, uint32_t* flags, const AudioTimeStamp*, uint32_t, uint32_t, AudioBufferList* abl) {
    auto* s = static_cast<Sound*>(ref);
    const uint32_t frames = abl->mBuffers[0].mDataByteSize / 4;
    auto* bufs = abl->mBuffers;
    uint32_t done = 0;
    while (done < frames && !s->over) {
        struct {
            uint32_t n;
            AudioBuffer b[2];
        } part{2, {{1, (frames - done) * 4, static_cast<float*>(bufs[0].mData) + done},
                   {1, (frames - done) * 4, static_cast<float*>(bufs[1].mData) + done}}};
        uint32_t n = frames - done;
        const int32_t e = audio_converter_fill_complex_buffer(s->conv, input, s, &n, reinterpret_cast<AudioBufferList*>(&part), nullptr);
        done += n;
        if (e) return e;
        if (done < frames) audio_converter_reset(s->conv);
        if (n == 0 && !s->loop) s->over = true;
    }
    if (done == 0) *flags |= kRenderFlagOutputIsSilence;
    for (int c = 0; c < 2; ++c) std::memset(static_cast<float*>(bufs[c].mData) + done, 0, (frames - done) * 4);
    return 0;
}
std::vector<uint8_t> sine16(double rate, double hz, uint32_t frames, uint32_t ch, double level) {
    std::vector<uint8_t> v(static_cast<size_t>(frames) * ch * 2);
    for (uint32_t f = 0; f < frames; ++f) {
        const auto s = static_cast<int16_t>(std::lround(std::sin(2 * kPi * hz * f / rate) * level * 32767));
        for (uint32_t c = 0; c < ch; ++c) std::memcpy(v.data() + (static_cast<size_t>(f) * ch + c) * 2, &s, 2);
    }
    return v;
}
double rms(const std::vector<float>& v, size_t from, size_t to) {
    double s = 0;
    for (size_t i = from; i < to; ++i) s += static_cast<double>(v[i]) * v[i];
    return std::sqrt(s / static_cast<double>(to - from));
}
// Level of one tone in v and, as `rest`, of everything else.
double tone(const std::vector<float>& v, size_t from, size_t to, double hz, double* rest) {
    double a = 0, b = 0;
    const double n = static_cast<double>(to - from);
    for (size_t i = from; i < to; ++i) {
        a += v[i] * std::sin(2 * kPi * hz * static_cast<double>(i) / 48000);
        b += v[i] * std::cos(2 * kPi * hz * static_cast<double>(i) / 48000);
    }
    const double level = 2 * std::sqrt(a * a + b * b) / n;
    const double r = rms(v, from, to);
    *rest = std::sqrt(std::max(0.0, r * r - level * level / 2));
    return level;
}
void run(MixerUnit& m, std::vector<float>& l, std::vector<float>& r, uint32_t frames, uint32_t step) {
    l.clear();
    r.clear();
    std::vector<float> a(step), b(step);
    for (uint32_t f = 0; f < frames; f += step) {
        m.render(a.data(), b.data(), step, 0);
        l.insert(l.end(), a.begin(), a.end());
        r.insert(r.end(), b.begin(), b.end());
    }
}
int32_t start(MixerUnit& m, uint32_t bus, Sound& s) {
    CallbackStruct cb{render, &s};
    return m.set_property(kAUPropSetRenderCallback, kAUScopeInput, bus, &cb, sizeof(cb));
}

// --- tests ---
void test_engine_start() {
    MixerUnit m(MixerUnit::Kind::Spatial);
    uint32_t n = 128, size = 0;
    uint8_t out[64];
    check(m.set_property(kAUPropElementCount, kAUScopeInput, 0, &n, 4) == 0, "128 buses accepted");
    check(m.get_property(kAUPropElementCount, kAUScopeInput, 0, out, size) == 0 && size == 4 && std::memcmp(out, &n, 4) == 0, "128 buses read back");
    StreamDesc d;
    check(m.get_property(kAUPropStreamFormat, kAUScopeInput, 0, out, size) == 0 && size == 40, "input format given");
    std::memcpy(&d, out, 40);
    check(d.mFormatFlags == 0x29 && d.mChannelsPerFrame == 2 && d.mBytesPerFrame == 4 && d.mSampleRate == 48000, "float, a buffer per channel, stereo");
    MixerDistanceParams p;
    check(m.get_property(kAUProp3DMixerDistanceParams, kAUScopeInput, 0, out, size) == 0 && size == 12, "distance parameters given");
    std::memcpy(&p, out, 12);
    check(p.mReferenceDistance == 1.0f && p.mMaxDistance > 1.0f && p.mMaxAttenuation > 0.0f, "they make sense");
    check(m.set_parameter(3, kAUScopeInput, 127, 1.0f) == 0, "the last bus takes a gain");
    check(m.set_parameter(3, kAUScopeInput, 128, 1.0f) == kAUInvalidElementError, "no bus 128");
    check(m.set_parameter(77, kAUScopeInput, 0, 1.0f) == kAUInvalidParameterError, "no parameter 77");
    n = 0;
    check(m.set_property(kAUPropElementCount, kAUScopeInput, 0, &n, 4) != 0, "0 buses refused");
    std::vector<float> l, r;
    run(m, l, r, 1024, 256);
    check(rms(l, 0, l.size()) == 0, "no sounds, silence");
}

void test_sound(double rate, uint32_t ch) {
    MixerUnit m(MixerUnit::Kind::Spatial);
    Sound s;
    s.data = sine16(rate, 1000, static_cast<uint32_t>(rate), ch, 0.5);  // a second: whole periods, so it loops seamlessly
    s.packet = 2 * ch;
    s.loop = true;
    const StreamDesc src = pcm16(rate, ch), dst = default_stream_desc();
    check(audio_converter_new(&src, &dst, &s.conv) == 0, "converter made");
    check(start(m, 5, s) == 0, "sound started");
    std::vector<float> l, r;
    run(m, l, r, 48000 * 3 / 2, 192);
    double rest;
    const double level = tone(l, 2000, l.size(), 1000, &rest);
    char text[160];
    std::snprintf(text, sizeof(text), "%.0f Hz, %u ch: level %.4f (0.5), the rest %.5f", rate, ch, level, rest);
    check(near(level, 0.5, 0.005) && rest < 0.003, text);
    check(l == r, "the same in both ears");
    check(m.stats().playing == 1 && m.stats().errors == 0, "one sound counted");
    audio_converter_dispose(s.conv);
}

void test_gain_place_rate() {
    MixerUnit m(MixerUnit::Kind::Spatial);
    Sound s;
    s.data = sine16(44100, 1000, 44100, 1, 0.5);
    s.packet = 2;
    s.loop = true;
    const StreamDesc src = pcm16(44100, 1), dst = default_stream_desc();
    audio_converter_new(&src, &dst, &s.conv);
    start(m, 0, s);
    std::vector<float> l, r;
    double rest;
    m.set_parameter(3, kAUScopeInput, 0, -20.0f);
    run(m, l, r, 24000, 480);
    check(near(tone(l, 2000, l.size(), 1000, &rest), 0.05, 0.001), "-20 dB is a tenth");
    m.set_parameter(3, kAUScopeInput, 0, 0.0f);
    m.set_parameter(0, kAUScopeInput, 0, 90.0f);
    run(m, l, r, 24000, 480);
    check(rms(l, 2000, l.size()) < 1e-4 && near(rms(r, 2000, r.size()), 0.3535, 0.005), "azimuth 90: the right ear only");
    m.set_parameter(0, kAUScopeInput, 0, -90.0f);
    run(m, l, r, 24000, 480);
    check(rms(r, 2000, r.size()) < 1e-4 && near(rms(l, 2000, l.size()), 0.3535, 0.005), "azimuth -90: the left ear only");
    m.set_parameter(0, kAUScopeInput, 0, 0.0f);
    // eON: the loss at the greatest distance is what 1 / distance gives there.
    const MixerDistanceParams p{2.0f, 200.0f, 40.0f};
    check(m.set_property(kAUProp3DMixerDistanceParams, kAUScopeInput, 0, &p, sizeof(p)) == 0, "distance parameters taken");
    m.set_parameter(2, kAUScopeInput, 0, 20.0f);
    run(m, l, r, 24000, 480);
    check(near(tone(l, 2000, l.size(), 1000, &rest), 0.05, 0.001), "ten times the reference distance: a tenth");
    m.set_parameter(2, kAUScopeInput, 0, 1.0f);
    run(m, l, r, 24000, 480);
    check(near(tone(l, 2000, l.size(), 1000, &rest), 0.5, 0.005), "nearer than the reference: full");
    m.set_parameter(4, kAUScopeInput, 0, 1.5f);
    run(m, l, r, 24000, 480);
    run(m, l, r, 24000, 480);
    check(near(tone(l, 0, l.size(), 1500, &rest), 0.5, 0.006) && rest < 0.005, "rate 1.5: 1000 Hz sounds as 1500 Hz");
    CallbackStruct none{};
    check(m.set_property(kAUPropSetRenderCallback, kAUScopeInput, 0, &none, sizeof(none)) == 0, "sound taken off");
    run(m, l, r, 960, 480);
    check(rms(l, 0, l.size()) == 0 && m.stats().playing == 0, "then silence");
    audio_converter_dispose(s.conv);
}

void test_end_and_notify() {
    MixerUnit m(MixerUnit::Kind::Spatial);
    Sound s;
    s.data = sine16(22050, 500, 2205, 1, 0.5);  // 0.1 s
    s.packet = 2;
    const StreamDesc src = pcm16(22050, 1), dst = default_stream_desc();
    audio_converter_new(&src, &dst, &s.conv);
    struct Seen {
        MixerUnit* m;
        Sound* s;
        int pre = 0, post = 0, stopped = 0;
        bool order = true;
    } seen{&m, &s};
    // As eON: a sound that is over is taken off its bus, and its converter freed, in the notification after the slice.
    m.add_notify({[](void* ref, uint32_t* flags, const AudioTimeStamp* ts, uint32_t, uint32_t n, AudioBufferList* abl) -> int32_t {
                      auto* x = static_cast<Seen*>(ref);
                      if (*flags & kRenderFlagPreRender) ++x->pre;
                      if (!(*flags & kRenderFlagPostRender)) return 0;
                      ++x->post;
                      x->order = x->order && x->pre == x->post && ts->mFlags == 7 && abl->mNumberBuffers == 2 && abl->mBuffers[1].mDataByteSize == n * 4;
                      if (x->s->over && x->s->conv) {
                          CallbackStruct none{};
                          x->m->set_property(kAUPropSetRenderCallback, kAUScopeInput, 3, &none, sizeof(none));
                          audio_converter_dispose(x->s->conv);
                          x->s->conv = nullptr;
                          ++x->stopped;
                      }
                      x->m->set_parameter(3, kAUScopeInput, 3, 0.0f);
                      return 0;
                  },
                  &seen});
    start(m, 3, s);
    std::vector<float> l, r;
    run(m, l, r, 9600, 480);
    check(seen.pre == 20 && seen.post == 20 && seen.order, "told before and after every slice");
    check(seen.stopped == 1 && m.stats().playing == 0, "the sound's end stops it once");
    check(near(rms(l, 200, 4600), 0.3535, 0.01), "all of it was heard");
    check(rms(l, 5400, l.size()) == 0, "nothing after its end");
}

void test_errors_and_threads() {
    MixerUnit m(MixerUnit::Kind::Spatial);
    Sound bad, good;
    const StreamDesc src = pcm16(44100, 1), dst = default_stream_desc();
    bad.data = good.data = sine16(44100, 1000, 44100, 1, 0.25);
    bad.packet = good.packet = 2;
    bad.loop = good.loop = true;
    bad.error = -42;
    audio_converter_new(&src, &dst, &bad.conv);
    audio_converter_new(&src, &dst, &good.conv);
    start(m, 0, bad);
    start(m, 1, good);
    std::vector<float> l, r;
    run(m, l, r, 24000, 512);
    double rest;
    check(near(tone(l, 2000, l.size(), 1000, &rest), 0.25, 0.004), "a failing sound does not touch the others");
    check(m.stats().errors > 0 && m.stats().last_error == -42, "and is counted");
    // Sounds come and go while the mixer plays; a sound taken off may be freed at once.
    std::atomic<bool> stop{false};
    std::thread audio([&] {
        std::vector<float> a(256), b(256);
        while (!stop.load()) m.render(a.data(), b.data(), 256, 0);
    });
    for (int i = 0; i < 400; ++i) {
        auto s = std::make_unique<Sound>();
        s->data = sine16(22050, 700, 2205, 1, 0.1);
        s->packet = 2;
        s->loop = true;
        audio_converter_new(&src, &dst, &s->conv);
        const uint32_t bus = 2 + static_cast<uint32_t>(i) % 30;
        start(m, bus, *s);
        m.set_parameter(0, kAUScopeInput, bus, static_cast<float>(i));
        std::this_thread::yield();
        CallbackStruct none{};
        m.set_property(kAUPropSetRenderCallback, kAUScopeInput, bus, &none, sizeof(none));
        audio_converter_dispose(s->conv);
        std::fill(s->data.begin(), s->data.end(), uint8_t{0xff});
    }
    stop.store(true);
    audio.join();
    check(true, "400 sounds started and stopped beside the audio thread");
    audio_converter_dispose(bad.conv);
    audio_converter_dispose(good.conv);
}

void test_other_mixers() {
    MixerUnit inner(MixerUnit::Kind::MultiChannel), outer(MixerUnit::Kind::Stereo);
    const double half = 24000;
    check(inner.set_property(kAUPropSampleRate, kAUScopeOutput, 0, &half, sizeof(half)) == 0, "a mixer at 24 kHz");
    StreamDesc f = pcm16(24000, 1);
    check(inner.set_property(kAUPropStreamFormat, kAUScopeInput, 0, &f, sizeof(f)) == 0, "16-bit mono input");
    f.mFormatID = fourcc("aac ");
    check(inner.set_property(kAUPropStreamFormat, kAUScopeInput, 0, &f, sizeof(f)) != 0, "a compressed input is refused");
    double phase = 0;
    const CallbackStruct cb{[](void* ref, uint32_t*, const AudioTimeStamp*, uint32_t, uint32_t n, AudioBufferList* abl) -> int32_t {
                                auto* p = static_cast<double*>(ref);
                                auto* out = static_cast<int16_t*>(abl->mBuffers[0].mData);
                                for (uint32_t i = 0; i < n; ++i, *p += 1) out[i] = static_cast<int16_t>(std::lround(std::sin(2 * kPi * 1000 * *p / 24000) * 16384));
                                return 0;
                            },
                            &phase};
    inner.set_property(kAUPropSetRenderCallback, kAUScopeInput, 0, &cb, sizeof(cb));
    inner.set_parameter(0, kAUScopeInput, 0, 0.5f);
    check(outer.set_source(1, &inner) == 0, "a mixer feeds a mixer");
    outer.set_parameter(1, kAUScopeInput, 1, 0.5f);  // the stereo mixer's middle
    std::vector<float> l, r;
    run(outer, l, r, 48000, 480);
    double rest;
    check(near(tone(l, 2000, l.size(), 1000, &rest), 0.25, 0.004) && rest < 0.003, "volume and rate through both");
    inner.set_parameter(1, kAUScopeInput, 0, 0.0f);
    run(outer, l, r, 9600, 480);
    check(rms(l, 4800, l.size()) < 1e-5, "a switched-off bus is silent");
    outer.set_source(0, &outer);
    inner.set_source(1, &outer);
    run(outer, l, r, 480, 480);
    check(true, "mixers in a circle end");
}

// Microsoft ADPCM as the WAVE format describes it; the encoder here takes the best nibble for every sample.
void encode_block(const int16_t* in, uint32_t frames, uint32_t ch, std::vector<uint8_t>& out) {
    static constexpr int adapt[16] = {230, 230, 230, 230, 307, 409, 512, 614, 768, 614, 512, 409, 307, 230, 230, 230};
    static constexpr int coef[2] = {512, -256};
    int delta[2] = {256, 256}, s1[2], s2[2];
    const auto w16 = [&](int v) {
        out.push_back(static_cast<uint8_t>(v));
        out.push_back(static_cast<uint8_t>(v >> 8));
    };
    for (uint32_t c = 0; c < ch; ++c) out.push_back(1);
    for (uint32_t c = 0; c < ch; ++c) w16(delta[c]);
    for (uint32_t c = 0; c < ch; ++c) w16(s1[c] = in[ch + c]);
    for (uint32_t c = 0; c < ch; ++c) w16(s2[c] = in[c]);
    uint32_t k = 0;
    for (uint32_t f = 2; f < frames; ++f) {
        for (uint32_t c = 0; c < ch; ++c, ++k) {
            const int guess = (s1[c] * coef[0] + s2[c] * coef[1]) / 256;
            const int n = std::clamp(static_cast<int>(std::lround(static_cast<double>(in[f * ch + c] - guess) / delta[c])), -8, 7);
            const int v = std::clamp(guess + n * delta[c], -32768, 32767);
            s2[c] = s1[c];
            s1[c] = v;
            delta[c] = std::max(16, delta[c] * adapt[n & 15] / 256);
            if (k % 2 == 0) out.push_back(static_cast<uint8_t>((n & 15) << 4));
            else out.back() = static_cast<uint8_t>(out.back() | (n & 15));
        }
    }
}
void test_adpcm(uint32_t ch) {
    const uint32_t block = ch == 1 ? 512 : 1024, frames = (block - 7 * ch) * 2 / ch + 2;
    std::vector<int16_t> pcm;
    for (uint32_t f = 0; f < frames * 40; ++f) {
        for (uint32_t c = 0; c < ch; ++c) pcm.push_back(static_cast<int16_t>(std::lround(std::sin(2 * kPi * (c ? 600 : 300) * f / 48000) * 12000)));
    }
    Sound s;
    for (uint32_t b = 0; b < 40; ++b) encode_block(pcm.data() + static_cast<size_t>(b) * frames * ch, frames, ch, s.data);
    check(s.data.size() == static_cast<size_t>(block) * 40, "test blocks have the right size");
    s.packet = block;
    const StreamDesc src{48000, kFormatMsAdpcm, 0, block, frames, 0, ch, 0, 0}, dst = default_stream_desc();
    check(audio_converter_new(&src, &dst, &s.conv) == 0, "ADPCM converter made");
    // eON's cookie: 'frma' atom, then the format atom with the WAVEFORMATEX and the predictor table.
    std::vector<uint8_t> cookie(0x18);
    const uint32_t id = kFormatMsAdpcm, frma = fourcc("frma");
    std::memcpy(cookie.data() + 8, &frma, 4);
    std::memcpy(cookie.data() + 12, &id, 4);
    std::memcpy(cookie.data() + 20, &id, 4);
    const auto w16 = [&](uint32_t v) {
        cookie.push_back(static_cast<uint8_t>(v));
        cookie.push_back(static_cast<uint8_t>(v >> 8));
    };
    for (uint32_t v : {2U, ch, 48000U & 0xffff, 0U, 0U, 0U, block, 4U, 32U, frames, 7U}) w16(v);
    for (int v : {256, 0, 512, -256, 0, 0, 192, 64, 240, 0, 460, -208, 392, -232}) w16(static_cast<uint32_t>(v));
    cookie.resize(cookie.size() + 12);
    check(audio_converter_set_property(s.conv, 0x646d6763, static_cast<uint32_t>(cookie.size()), cookie.data()) == 0, "cookie taken");
    std::vector<float> l(frames * 40), r(frames * 40);
    uint32_t done = 0;
    while (done < l.size()) {
        struct {
            uint32_t n;
            AudioBuffer b[2];
        } out{2, {{1, 4 * 500, l.data() + done}, {1, 4 * 500, r.data() + done}}};
        uint32_t n = std::min<uint32_t>(500, static_cast<uint32_t>(l.size()) - done);
        if (audio_converter_fill_complex_buffer(s.conv, input, &s, &n, reinterpret_cast<AudioBufferList*>(&out), nullptr) != 0 || n == 0) break;
        done += n;
    }
    check(done == l.size(), "all ADPCM frames came out");
    double worst = 0;
    for (size_t f = 0; f < l.size(); ++f) {
        worst = std::max(worst, std::fabs(l[f] - pcm[f * ch] / 32768.0));
        worst = std::max(worst, std::fabs(r[f] - pcm[f * ch + ch - 1] / 32768.0));
    }
    char text[96];
    std::snprintf(text, sizeof(text), "ADPCM %u ch: worst difference %.4f", ch, worst);
    check(worst < 0.02, text);
    audio_converter_dispose(s.conv);
}

void test_converter_calls() {
    AudioConverter* c = nullptr;
    StreamDesc a = pcm16(44100, 2), b = default_stream_desc();
    a.mFormatID = fourcc("aac ");
    check(audio_converter_new(&a, &b, &c) == 0x666d743f && !c, "AAC: 'fmt?'");
    // Samples of every kind there and back.
    const StreamDesc kinds[] = {pcm16(48000, 2),
                                {48000, kFormatLpcm, kFmtFlagSignedInt | kFmtFlagPacked | kFmtFlagBigEndian, 4, 1, 4, 2, 16, 0},
                                {48000, kFormatLpcm, kFmtFlagSignedInt | kFmtFlagPacked, 6, 1, 6, 2, 24, 0},
                                {48000, kFormatLpcm, kFmtFlagSignedInt | kFmtFlagPacked, 8, 1, 8, 2, 32, 0},
                                {48000, kFormatLpcm, kFmtFlagFloat | kFmtFlagPacked, 8, 1, 8, 2, 32, 0},
                                {48000, kFormatLpcm, kFmtFlagFloat | kFmtFlagPacked, 16, 1, 16, 2, 64, 0}};
    const int16_t in[8] = {0, 1, -1, 32767, -32768, 100, -12345, 12345};
    for (const StreamDesc& k : kinds) {
        AudioConverter *there = nullptr, *back = nullptr;
        check(audio_converter_new(&kinds[0], &k, &there) == 0 && audio_converter_new(&k, &kinds[0], &back) == 0, "PCM converters made");
        uint8_t mid[64]{};
        int16_t out[8]{};
        uint32_t n = sizeof(mid), m = sizeof(out);
        check(audio_converter_convert_buffer(there, sizeof(in), in, &n, mid) == 0 && n == 4 * k.mBytesPerFrame, "converted there");
        check(audio_converter_convert_buffer(back, n, mid, &m, out) == 0 && m == sizeof(out) && std::memcmp(in, out, sizeof(in)) == 0, "and back, bit for bit");
        audio_converter_dispose(there);
        audio_converter_dispose(back);
    }
    // 8 bits without a sign, as in a WAVE file: 128 is silence.
    const StreamDesc u8{48000, kFormatLpcm, kFmtFlagPacked, 1, 1, 1, 1, 8, 0};
    b = pcm16(48000, 1);
    audio_converter_new(&u8, &b, &c);
    const uint8_t three[3] = {128, 255, 0};
    int16_t got[3];
    uint32_t n = sizeof(got);
    audio_converter_convert_buffer(c, 3, three, &n, got);
    check(got[0] == 0 && got[1] == 127 * 256 && got[2] == -32768, "unsigned 8-bit samples");
    uint32_t size = 4, v = 100;
    check(audio_converter_get_property(c, 0x636f6273, &size, &v) == 0 && v == 200, "output size for 100 bytes of input");
    check(audio_converter_get_property(c, 0x12345678, &size, &v) == 0x70726f70, "unknown property: 'prop'");
    audio_converter_dispose(c);
}

// A run of samples is what read_pcm_sample gives one by one: every format, distances, starts that are not aligned.
void test_sample_runs() {
    std::vector<uint8_t> in(4096);
    uint32_t seed = 1;
    for (uint8_t& b : in) b = static_cast<uint8_t>((seed = seed * 1664525u + 1013904223u) >> 24);
    for (const uint32_t bits : {8u, 16u, 24u, 32u, 64u}) {
        for (uint32_t flags = 0; flags < 8; ++flags) {
            if (bits == 64 && !(flags & kFmtFlagFloat)) continue;
            if (bits < 32 && (flags & kFmtFlagFloat)) continue;
            const StreamDesc d{48000, kFormatLpcm, flags, 0, 1, 0, 1, bits, 0};
            bool same = true;
            for (const size_t n : {0, 1, 2, 3, 7, 8, 63}) {
                for (const size_t step : {bits / 8, bits / 8 * 2, bits / 8 * 6}) {
                    for (const size_t out_step : {1, 2, 3}) {
                        for (const size_t start : {0, 1, 2, 3}) {
                            std::vector<float> want(n * out_step + 1, 7.0f), got = want;
                            for (size_t i = 0; i < n; ++i) want[i * out_step] = read_pcm_sample(d, in.data() + start + i * step);
                            read_pcm_samples(d, in.data() + start, step, n, got.data(), out_step);
                            same = same && std::memcmp(want.data(), got.data(), want.size() * sizeof(float)) == 0;
                        }
                    }
                }
            }
            check(same, "a run of samples is the samples one by one");
        }
    }
}
}  // namespace

int main() {
    test_engine_start();
    for (double rate : {8000.0, 11025.0, 22050.0, 44100.0, 48000.0, 96000.0}) {
        test_sound(rate, 1);
        test_sound(rate, 2);
    }
    test_gain_place_rate();
    test_end_and_notify();
    test_errors_and_threads();
    test_other_mixers();
    test_adpcm(1);
    test_adpcm(2);
    test_converter_calls();
    test_sample_runs();
    std::printf("audio units: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
