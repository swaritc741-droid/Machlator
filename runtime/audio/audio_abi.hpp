#pragma once

#include <cstdint>
#include <cstring>

// The structs and constants of Apple's CoreAudio / AudioToolbox (arm64) that the audio code shares with the game.

namespace machlator::audio {

struct AudioBuffer {
    uint32_t mNumberChannels;
    uint32_t mDataByteSize;
    void* mData;
};

struct AudioBufferList {
    uint32_t mNumberBuffers;
    AudioBuffer mBuffers[1];  // mNumberBuffers of them
};
static_assert(sizeof(AudioBufferList) == 24);

struct AudioTimeStamp {
    double mSampleTime;
    uint64_t mHostTime;
    double mRateScalar;
    uint64_t mWordClockTime;
    uint8_t mSMPTETime[24];
    uint32_t mFlags;
    uint32_t mReserved;
};
static_assert(sizeof(AudioTimeStamp) == 64);

using AURenderCallback = int32_t (*)(void* inRefCon, uint32_t* ioActionFlags, const AudioTimeStamp* inTimeStamp,
                                     uint32_t inBusNumber, uint32_t inNumberFrames, AudioBufferList* ioData);

constexpr uint32_t fourcc(const char (&s)[5]) {
    return (static_cast<uint32_t>(static_cast<uint8_t>(s[0])) << 24) | (static_cast<uint32_t>(static_cast<uint8_t>(s[1])) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(s[2])) << 8) | static_cast<uint32_t>(static_cast<uint8_t>(s[3]));
}

// AudioStreamBasicDescription (CoreAudioBaseTypes.h), 40 bytes.
struct StreamDesc {
    double mSampleRate;
    uint32_t mFormatID;
    uint32_t mFormatFlags;
    uint32_t mBytesPerPacket;
    uint32_t mFramesPerPacket;
    uint32_t mBytesPerFrame;
    uint32_t mChannelsPerFrame;
    uint32_t mBitsPerChannel;
    uint32_t mReserved;
};
static_assert(sizeof(StreamDesc) == 40);

constexpr uint32_t kFormatLpcm = 0x6c70636dU;     // 'lpcm'
constexpr uint32_t kFormatMsAdpcm = 0x6d730002U;  // 'ms\0\2': a WAVE format tag, here Microsoft ADPCM

constexpr uint32_t kFmtFlagFloat = 0x1;
constexpr uint32_t kFmtFlagBigEndian = 0x2;
constexpr uint32_t kFmtFlagSignedInt = 0x4;
constexpr uint32_t kFmtFlagPacked = 0x8;
constexpr uint32_t kFmtFlagNonInterleaved = 0x20;

// AudioUnitRenderActionFlags
constexpr uint32_t kRenderFlagPreRender = 1U << 2;
constexpr uint32_t kRenderFlagPostRender = 1U << 3;
constexpr uint32_t kRenderFlagOutputIsSilence = 1U << 4;

constexpr uint32_t kMaxRenderChannels = 16;
constexpr uint32_t kMaxFramesPerSlice = 4096;

// The canonical client format of an audio unit on macOS: Float32, packed, non-interleaved, stereo; 48 kHz here.
constexpr StreamDesc default_stream_desc() {
    return StreamDesc{48000.0, kFormatLpcm, kFmtFlagFloat | kFmtFlagPacked | kFmtFlagNonInterleaved, 4, 1, 4, 2, 32, 0};
}

// Can read_pcm_sample read this format?
inline bool is_readable_pcm(const StreamDesc& d) {
    if (d.mFormatID != kFormatLpcm || d.mChannelsPerFrame < 1 || d.mChannelsPerFrame > kMaxRenderChannels) return false;
    if (d.mFormatFlags & kFmtFlagFloat) return d.mBitsPerChannel == 32 || d.mBitsPerChannel == 64;
    return d.mBitsPerChannel == 8 || d.mBitsPerChannel == 16 || d.mBitsPerChannel == 24 || d.mBitsPerChannel == 32;
}

// Bytes from one sample of a channel to the next sample in the same frame.
inline uint32_t pcm_sample_bytes(const StreamDesc& d) {
    const uint32_t per_frame = (d.mFormatFlags & kFmtFlagNonInterleaved) ? 1 : (d.mChannelsPerFrame ? d.mChannelsPerFrame : 1);
    const uint32_t packed = (d.mBitsPerChannel + 7) / 8;
    return d.mBytesPerFrame >= packed * per_frame ? d.mBytesPerFrame / per_frame : packed;
}

// One sample as a float of -1..1. `p` need not be aligned.
inline float read_pcm_sample(const StreamDesc& d, const uint8_t* p) {
    uint8_t raw[8];
    const uint32_t n = d.mBitsPerChannel / 8;
    if (d.mFormatFlags & kFmtFlagBigEndian) {
        for (uint32_t i = 0; i < n; ++i) raw[i] = p[n - 1 - i];
    } else {
        std::memcpy(raw, p, n);
    }
    if (d.mFormatFlags & kFmtFlagFloat) {
        if (n == 8) {
            double v;
            std::memcpy(&v, raw, 8);
            return static_cast<float>(v);
        }
        float v;
        std::memcpy(&v, raw, 4);
        return v;
    }
    const bool is_signed = (d.mFormatFlags & kFmtFlagSignedInt) != 0;
    // Into the high end of 32 bits, where every size has the same scale.
    uint32_t u = 0;
    for (uint32_t i = 0; i < n; ++i) u |= static_cast<uint32_t>(raw[i]) << (8 * (4 - n + i));
    if (!is_signed) u ^= 0x80000000U;
    return static_cast<float>(static_cast<int32_t>(u)) * (1.0f / 2147483648.0f);
}

// `n` samples, each `step` bytes after the one before, as read_pcm_sample reads them, into every `out_step`-th float of `out`
// (which must not lie over them). What a game plays comes through here. The two formats games were seen to use, 32-bit float
// and 16-bit, are asked for once a run; read_pcm_sample asks at each sample and calls memcpy, whose length it cannot know.
inline void read_pcm_samples(const StreamDesc& d, const uint8_t* p, size_t step, size_t n, float* out, size_t out_step = 1) {
    const uint32_t kind = d.mFormatFlags & (kFmtFlagFloat | kFmtFlagBigEndian | kFmtFlagSignedInt);
    if ((kind & ~kFmtFlagSignedInt) == kFmtFlagFloat && d.mBitsPerChannel == 32) {
        for (size_t i = 0; i < n; ++i) std::memcpy(out + i * out_step, p + i * step, sizeof(float));
    } else if (kind == kFmtFlagSignedInt && d.mBitsPerChannel == 16) {
        for (size_t i = 0; i < n; ++i) {
            int16_t v;
            std::memcpy(&v, p + i * step, sizeof(v));
            out[i * out_step] = static_cast<float>(v) * (1.0f / 32768.0f);
        }
    } else {
        for (size_t i = 0; i < n; ++i) out[i * out_step] = read_pcm_sample(d, p + i * step);
    }
}

}  // namespace machlator::audio
