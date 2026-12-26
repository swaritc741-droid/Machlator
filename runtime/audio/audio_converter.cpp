#include "audio_converter.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <vector>

#include "audio_resampler.hpp"

namespace machlator::audio {
namespace {

constexpr int32_t kParamError = -50;
constexpr int32_t kFormatNotSupported = 0x666d743f;     // 'fmt?'
constexpr int32_t kPropertyNotSupported = 0x70726f70;   // 'prop'
constexpr int32_t kBadPropertySize = 0x2173697a;        // '!siz'
constexpr int32_t kInvalidOutputSize = 0x6f74737a;      // 'otsz'

constexpr uint32_t kPropMagicCookie = 0x646d6763;     // 'dmgc'
constexpr uint32_t kPropChannelMap = 0x63686d70;      // 'chmp'
constexpr uint32_t kPropMaxOutputPacket = 0x786f7073;  // 'xops'
constexpr uint32_t kPropMaxInputPacket = 0x78697073;   // 'xips'
constexpr uint32_t kPropMinInputBuffer = 0x6d696273;   // 'mibs'
constexpr uint32_t kPropMinOutputBuffer = 0x6d6f6273;  // 'mobs'
constexpr uint32_t kPropCurrentOutput = 0x61636f64;    // 'acod'
constexpr uint32_t kPropCurrentInput = 0x61636964;     // 'acid'
constexpr uint32_t kPropCalcOutputSize = 0x636f6273;   // 'cobs'
constexpr uint32_t kPropCalcInputSize = 0x63696273;    // 'cibs'

constexpr uint32_t kChunk = 4096;

using Coefs = std::array<int16_t, 2>;
constexpr std::array<Coefs, 7> kMsAdpcmCoefs{{{256, 0}, {512, -256}, {0, 0}, {192, 64}, {240, 0}, {460, -208}, {392, -232}}};

void write_pcm_sample(const StreamDesc& d, uint8_t* p, float v) {
    const uint32_t n = d.mBitsPerChannel / 8;
    uint8_t raw[8];
    if (d.mFormatFlags & kFmtFlagFloat) {
        if (n == 8) {
            const double x = v;
            std::memcpy(raw, &x, 8);
        } else {
            std::memcpy(raw, &v, 4);
        }
    } else {
        const double full = static_cast<double>(1U << (d.mBitsPerChannel - 1));
        const double x = std::clamp(std::nearbyint(static_cast<double>(v) * full), -full, full - 1.0);
        uint32_t u = static_cast<uint32_t>(static_cast<int32_t>(x));
        if (!(d.mFormatFlags & kFmtFlagSignedInt)) u ^= 1U << (d.mBitsPerChannel - 1);
        for (uint32_t i = 0; i < n; ++i) raw[i] = static_cast<uint8_t>(u >> (8 * i));
    }
    if (d.mFormatFlags & kFmtFlagBigEndian) std::reverse(raw, raw + n);
    std::memcpy(p, raw, n);
}

}  // namespace

class AudioConverter {
public:
    AudioConverter(const StreamDesc& src, const StreamDesc& dst) : src_(src), dst_(dst) {
        (void)SincTables::get();
        if (src.mSampleRate > 0 && dst.mSampleRate > 0) step_ = src.mSampleRate / dst.mSampleRate;
        rs_.init(src.mChannelsPerFrame);
        planes_.resize(static_cast<size_t>(src.mChannelsPerFrame) * kChunk);
        map_.resize(dst.mChannelsPerFrame);
        // One channel goes to all of them; more channels keep their places, those without a source are silent.
        for (size_t c = 0; c < map_.size(); ++c) {
            map_[c] = src.mChannelsPerFrame == 1 ? 0 : c < src.mChannelsPerFrame ? static_cast<int32_t>(c) : -1;
        }
        coefs_.assign(kMsAdpcmCoefs.begin(), kMsAdpcmCoefs.end());
    }

    const StreamDesc& src() const { return src_; }
    const StreamDesc& dst() const { return dst_; }
    double step() const { return step_; }

    void reset() {
        rs_.reset();
        ended_ = false;
    }
    bool set_channel_map(const int32_t* map, size_t n) {
        if (n != map_.size()) return false;
        for (size_t i = 0; i < n; ++i) {
            if (map[i] >= static_cast<int32_t>(src_.mChannelsPerFrame)) return false;
        }
        map_.assign(map, map + n);
        return true;
    }
    const std::vector<int32_t>& channel_map() const { return map_; }

    // The decoder's description of an ADPCM stream: somewhere in it stands the WAVE header's WAVEFORMATEX with the
    // predictor table. Without one the standard table stands.
    void set_cookie(const uint8_t* p, size_t n) {
        if (src_.mFormatID != kFormatMsAdpcm) return;
        for (size_t i = 0; i + 4 + 22 <= n; ++i) {
            uint32_t id;
            std::memcpy(&id, p + i, 4);
            if (id != kFormatMsAdpcm) continue;
            const uint8_t* wfx = p + i + 4;  // after the atom's type
            uint16_t tag, channels, count;
            std::memcpy(&tag, wfx, 2);
            std::memcpy(&channels, wfx + 2, 2);
            std::memcpy(&count, wfx + 20, 2);  // the header of 18 bytes, the block's frames, the number of pairs
            if (tag != 2 || channels != src_.mChannelsPerFrame) continue;
            if (count == 0 || count > 256 || i + 4 + 22 + static_cast<size_t>(count) * 4 > n) continue;
            coefs_.resize(count);
            std::memcpy(coefs_.data(), wfx + 22, static_cast<size_t>(count) * 4);
            return;
        }
    }

    int32_t fill(ConverterInputProc proc, void* user, uint32_t* io_packets, AudioBufferList* out) {
        const bool planar = (dst_.mFormatFlags & kFmtFlagNonInterleaved) != 0;
        const uint32_t out_ch = dst_.mChannelsPerFrame;
        auto* buffers = reinterpret_cast<AudioBuffer*>(reinterpret_cast<uint8_t*>(out) + 8);
        const uint32_t sample_bytes = pcm_sample_bytes(dst_);
        const uint32_t frame_bytes = planar ? sample_bytes : sample_bytes * out_ch;
        const uint32_t n_buffers = planar ? std::min(out_ch, out->mNumberBuffers) : 1;
        uint32_t want = *io_packets;
        for (uint32_t b = 0; b < n_buffers; ++b) want = std::min(want, buffers[b].mDataByteSize / frame_bytes);
        if (n_buffers == 0 || (want == 0 && *io_packets != 0)) {
            *io_packets = 0;
            return kInvalidOutputSize;
        }
        std::array<float*, kMaxRenderChannels> planes{};
        const uint32_t in_ch = src_.mChannelsPerFrame;
        for (uint32_t c = 0; c < in_ch; ++c) planes[c] = planes_.data() + static_cast<size_t>(c) * kChunk;

        uint32_t done = 0;
        int32_t err = 0;
        while (done < want) {
            const uint32_t n = std::min(want - done, kChunk);
            if (const uint32_t need = err == 0 && !ended_ ? rs_.frames_needed(n, step_) : 0; need > 0) {
                err = read_input(proc, user, need);
                if (ended_) rs_.finish();
                continue;
            }
            const uint32_t got = rs_.pull(planes.data(), n, step_);
            if (got == 0) break;
            for (uint32_t c = 0; c < out_ch; ++c) {
                if (planar && c >= n_buffers) break;
                auto* p = static_cast<uint8_t*>(buffers[planar ? c : 0].mData);
                if (!p) continue;
                p += static_cast<size_t>(done) * frame_bytes + (planar ? 0 : static_cast<size_t>(c) * sample_bytes);
                const float* in = map_[c] < 0 ? nullptr : planes[static_cast<size_t>(map_[c])];
                for (uint32_t f = 0; f < got; ++f) write_pcm_sample(dst_, p + static_cast<size_t>(f) * frame_bytes, in ? in[f] : 0.0f);
            }
            done += got;
        }
        for (uint32_t b = 0; b < n_buffers; ++b) buffers[b].mDataByteSize = done * frame_bytes;
        *io_packets = done;
        return err;
    }

private:
    // One call of the game's input procedure. No packets: the input is over, until AudioConverterReset.
    int32_t read_input(ConverterInputProc proc, void* user, uint32_t frames) {
        const bool adpcm = src_.mFormatID == kFormatMsAdpcm;
        const bool planar = !adpcm && (src_.mFormatFlags & kFmtFlagNonInterleaved) != 0;
        const uint32_t ch = src_.mChannelsPerFrame;
        uint32_t packets = adpcm ? (frames + src_.mFramesPerPacket - 1) / src_.mFramesPerPacket : frames;
        const uint32_t asked = packets;
        alignas(16) uint8_t storage[8 + sizeof(AudioBuffer) * kMaxRenderChannels]{};
        auto* abl = reinterpret_cast<AudioBufferList*>(storage);
        auto* buffers = reinterpret_cast<AudioBuffer*>(storage + 8);
        abl->mNumberBuffers = planar ? ch : 1;
        for (uint32_t b = 0; b < abl->mNumberBuffers; ++b) buffers[b] = {planar ? 1 : ch, 0, nullptr};
        const int32_t err = proc(this, &packets, abl, nullptr, user);
        if (err != 0) return err;
        (void)asked;  // more than was asked for is taken too
        const uint32_t sample_bytes = adpcm ? 0 : pcm_sample_bytes(src_);
        const uint32_t packet_bytes = adpcm ? src_.mBytesPerPacket : planar ? sample_bytes : sample_bytes * ch;
        for (uint32_t b = 0; b < abl->mNumberBuffers; ++b) {
            packets = buffers[b].mData ? std::min(packets, buffers[b].mDataByteSize / packet_bytes) : 0;
        }
        if (packets == 0) {
            ended_ = true;
            return 0;
        }
        const uint32_t n = adpcm ? packets * src_.mFramesPerPacket : packets;
        std::array<float*, kMaxRenderChannels> out{};
        for (uint32_t c = 0; c < ch; ++c) out[c] = rs_.space(c, n);
        if (adpcm) {
            const auto* p = static_cast<const uint8_t*>(buffers[0].mData);
            for (uint32_t k = 0; k < packets; ++k) {
                decode_ms_adpcm(p + static_cast<size_t>(k) * packet_bytes, out.data(), k * src_.mFramesPerPacket);
            }
        } else {
            for (uint32_t c = 0; c < ch; ++c) {
                const auto* p = static_cast<const uint8_t*>(buffers[planar ? c : 0].mData);
                if (!planar) p += static_cast<size_t>(c) * sample_bytes;
                read_pcm_samples(src_, p, packet_bytes, n, out[c]);
            }
        }
        rs_.commit(n);
        return 0;
    }

    // One block: for every channel a predictor, a step and two samples, then a nibble per sample, the channels in turn.
    void decode_ms_adpcm(const uint8_t* p, float* const* out, uint32_t at) const {
        static constexpr int kAdapt[16] = {230, 230, 230, 230, 307, 409, 512, 614, 768, 614, 512, 409, 307, 230, 230, 230};
        constexpr float kScale = 1.0f / 32768.0f;
        const uint32_t ch = src_.mChannelsPerFrame;
        const auto s16 = [](const uint8_t* q) { return static_cast<int16_t>(q[0] | (q[1] << 8)); };
        struct State {
            Coefs coef{};
            int delta = 0, s1 = 0, s2 = 0;
        } st[2];
        for (uint32_t c = 0; c < ch; ++c) {
            st[c].coef = coefs_[std::min<size_t>(p[c], coefs_.size() - 1)];
            st[c].delta = s16(p + ch + c * 2);
            st[c].s1 = s16(p + ch * 3 + c * 2);
            st[c].s2 = s16(p + ch * 5 + c * 2);
            out[c][at] = static_cast<float>(st[c].s2) * kScale;
            out[c][at + 1] = static_cast<float>(st[c].s1) * kScale;
        }
        const uint8_t* q = p + ch * 7;
        const uint8_t* const end = p + src_.mBytesPerPacket;
        uint32_t nibble = 0;
        for (uint32_t f = 2; f < src_.mFramesPerPacket; ++f) {
            for (uint32_t c = 0; c < ch; ++c, ++nibble) {
                State& s = st[c];
                const uint8_t* b = q + nibble / 2;
                if (b >= end) {
                    out[c][at + f] = 0.0f;
                    continue;
                }
                const int raw = nibble % 2 == 0 ? *b >> 4 : *b & 15;
                const int value = raw >= 8 ? raw - 16 : raw;
                const int guess = (s.s1 * s.coef[0] + s.s2 * s.coef[1]) / 256;
                const int v = std::clamp(guess + value * s.delta, -32768, 32767);
                s.s2 = s.s1;
                s.s1 = v;
                s.delta = std::clamp(s.delta * kAdapt[raw] / 256, 16, 1 << 24);
                out[c][at + f] = static_cast<float>(v) * kScale;
            }
        }
    }

    StreamDesc src_, dst_;
    double step_ = 1.0;
    Resampler rs_;
    std::vector<float> planes_;
    std::vector<int32_t> map_;
    std::vector<Coefs> coefs_;
    bool ended_ = false;
};

int32_t audio_converter_new(const StreamDesc* src, const StreamDesc* dst, AudioConverter** out) {
    if (out) *out = nullptr;
    if (!src || !dst || !out) return kParamError;
    bool ok = is_readable_pcm(*dst);
    if (src->mFormatID == kFormatMsAdpcm) {
        const uint32_t ch = src->mChannelsPerFrame;
        ok = ok && (ch == 1 || ch == 2) && src->mBytesPerPacket > ch * 7 && src->mBytesPerPacket <= 65536 &&
             src->mFramesPerPacket >= 2 && src->mFramesPerPacket <= 2 + (src->mBytesPerPacket - ch * 7) * 2 / ch;
    } else {
        ok = ok && is_readable_pcm(*src);
    }
    if (ok && src->mSampleRate > 0 && dst->mSampleRate > 0) {
        const double step = src->mSampleRate / dst->mSampleRate;
        ok = step >= 1.0 / 256.0 && step <= 256.0;
    }
    if (!ok) return kFormatNotSupported;
    *out = new AudioConverter(*src, *dst);
    return 0;
}

int32_t audio_converter_dispose(AudioConverter* c) {
    if (!c) return kParamError;
    delete c;
    return 0;
}

int32_t audio_converter_reset(AudioConverter* c) {
    if (!c) return kParamError;
    c->reset();
    return 0;
}

int32_t audio_converter_set_property(AudioConverter* c, uint32_t prop, uint32_t size, const void* data) {
    if (!c || (!data && size != 0)) return kParamError;
    if (prop == kPropMagicCookie) {
        c->set_cookie(static_cast<const uint8_t*>(data), size);
        return 0;
    }
    if (prop == kPropChannelMap) {
        std::vector<int32_t> map(size / 4);
        if (size) std::memcpy(map.data(), data, map.size() * 4);
        return c->set_channel_map(map.data(), map.size()) ? 0 : kBadPropertySize;
    }
    return 0;  // quality, priming, dither: how well it is done, not what comes out
}

int32_t audio_converter_get_property(AudioConverter* c, uint32_t prop, uint32_t* io_size, void* out) {
    if (!c || !io_size || !out) return kParamError;
    const auto put = [&](const void* v, uint32_t n) {
        if (*io_size < n) return kBadPropertySize;
        std::memcpy(out, v, n);
        *io_size = n;
        return int32_t{0};
    };
    const auto packet = [](const StreamDesc& d) {
        if (d.mFormatID != kFormatLpcm) return d.mBytesPerPacket;
        return pcm_sample_bytes(d) * ((d.mFormatFlags & kFmtFlagNonInterleaved) ? 1 : d.mChannelsPerFrame);
    };
    const uint32_t in_packet = packet(c->src()), out_packet = packet(c->dst());
    const uint32_t in_frames = c->src().mFormatID == kFormatLpcm ? 1 : c->src().mFramesPerPacket;
    switch (prop) {
        case kPropMaxOutputPacket:
        case kPropMinOutputBuffer: return put(&out_packet, 4);
        case kPropMaxInputPacket:
        case kPropMinInputBuffer: return put(&in_packet, 4);
        case kPropCurrentInput: return put(&c->src(), sizeof(StreamDesc));
        case kPropCurrentOutput: return put(&c->dst(), sizeof(StreamDesc));
        case kPropChannelMap: return put(c->channel_map().data(), static_cast<uint32_t>(c->channel_map().size() * 4));
        case kPropCalcOutputSize:
        case kPropCalcInputSize: {  // in: bytes on one side; out: bytes on the other
            uint32_t bytes;
            if (*io_size < 4) return kBadPropertySize;
            std::memcpy(&bytes, out, 4);
            const bool to_out = prop == kPropCalcOutputSize;
            const double frames = to_out ? std::ceil(static_cast<double>(bytes / in_packet) * in_frames / c->step())
                                         : std::ceil(static_cast<double>(bytes / out_packet) * c->step() / in_frames);
            bytes = static_cast<uint32_t>(std::min(frames * (to_out ? out_packet : in_packet), 4294967295.0));
            return put(&bytes, 4);
        }
        default: return kPropertyNotSupported;
    }
}

int32_t audio_converter_get_property_info(AudioConverter* c, uint32_t prop, uint32_t* out_size, uint8_t* out_writable) {
    if (!c) return kParamError;
    uint32_t size = 4;
    if (prop == kPropCurrentInput || prop == kPropCurrentOutput) size = sizeof(StreamDesc);
    else if (prop == kPropChannelMap) size = static_cast<uint32_t>(c->channel_map().size() * 4);
    else if (prop != kPropMaxOutputPacket && prop != kPropMaxInputPacket && prop != kPropMinInputBuffer &&
             prop != kPropMinOutputBuffer && prop != kPropCalcOutputSize && prop != kPropCalcInputSize) {
        return kPropertyNotSupported;
    }
    if (out_size) *out_size = size;
    if (out_writable) *out_writable = prop == kPropChannelMap ? 1 : 0;
    return 0;
}

int32_t audio_converter_fill_complex_buffer(AudioConverter* c, ConverterInputProc proc, void* user, uint32_t* io_packets,
                                            AudioBufferList* out, AudioStreamPacketDescription*) {
    if (!c || !proc || !io_packets || !out) return kParamError;
    return c->fill(proc, user, io_packets, out);
}

namespace {
struct OneInput {
    const AudioBufferList* list;
    uint32_t packets;
    bool given = false;
};
// The whole input at the first call, then its end.
int32_t one_input(AudioConverter*, uint32_t* io_packets, AudioBufferList* io_data, AudioStreamPacketDescription**, void* user) {
    auto* in = static_cast<OneInput*>(user);
    if (in->given) {
        *io_packets = 0;
        return 0;
    }
    in->given = true;
    *io_packets = in->packets;
    const uint32_t n = std::min(io_data->mNumberBuffers, in->list->mNumberBuffers);
    std::memcpy(reinterpret_cast<uint8_t*>(io_data) + 8, reinterpret_cast<const uint8_t*>(in->list) + 8, n * sizeof(AudioBuffer));
    return 0;
}
}  // namespace

int32_t audio_converter_convert_buffer(AudioConverter* c, uint32_t in_size, const void* in, uint32_t* io_out_size, void* out) {
    if (!c || !in || !io_out_size || !out) return kParamError;
    uint32_t in_packet = 4, out_packet = 4, sz = 4;
    audio_converter_get_property(c, kPropMaxInputPacket, &sz, &in_packet);
    audio_converter_get_property(c, kPropMaxOutputPacket, &sz, &out_packet);
    AudioBufferList src{1, {{c->src().mChannelsPerFrame, in_size, const_cast<void*>(in)}}};
    AudioBufferList dst{1, {{c->dst().mChannelsPerFrame, *io_out_size, out}}};
    OneInput input{&src, in_size / in_packet};
    uint32_t packets = *io_out_size / out_packet;
    c->reset();
    const int32_t err = c->fill(one_input, &input, &packets, &dst);
    c->reset();
    *io_out_size = packets * out_packet;
    return err;
}

int32_t audio_converter_convert_complex_buffer(AudioConverter* c, uint32_t frames, const AudioBufferList* in,
                                               AudioBufferList* out) {
    if (!c || !in || !out) return kParamError;
    if (c->step() != 1.0) return kFormatNotSupported;  // Apple: no rate change in this call
    OneInput input{in, frames};
    c->reset();
    const int32_t err = c->fill(one_input, &input, &frames, out);
    c->reset();
    return err;
}

}  // namespace machlator::audio
