#pragma once

#include <cstdint>

// The channels of an AudioChannelLayout and what each of them is in a stereo mix.

namespace machlator::audio {

// kAudioChannelLabel_* (CoreAudioBaseTypes.h)
enum : uint32_t {
    kLblUnknown = 0xFFFFFFFFu,
    kLblLeft = 1, kLblRight = 2, kLblCenter = 3, kLblLFE = 4, kLblLeftSurround = 5, kLblRightSurround = 6,
    kLblLeftCenter = 7, kLblRightCenter = 8, kLblCenterSurround = 9, kLblLeftSurroundDirect = 10,
    kLblRightSurroundDirect = 11, kLblTopCenterSurround = 12, kLblVerticalHeightLeft = 13,
    kLblVerticalHeightCenter = 14, kLblVerticalHeightRight = 15, kLblTopBackLeft = 16, kLblTopBackCenter = 17,
    kLblTopBackRight = 18, kLblRearSurroundLeft = 33, kLblRearSurroundRight = 34, kLblLeftWide = 35,
    kLblRightWide = 36, kLblLFE2 = 37, kLblLeftTotal = 38, kLblRightTotal = 39, kLblMono = 42,
    kLblLeftTopMiddle = 49, kLblRightTopMiddle = 51, kLblLeftTopRear = 52, kLblCenterTopRear = 53,
    kLblRightTopRear = 54, kLblAmbisonicW = 200, kLblAmbisonicX = 201, kLblAmbisonicY = 202,
    kLblAmbisonicZ = 203, kLblHeadphonesLeft = 301, kLblHeadphonesRight = 302,
    kLblHoaAcn0 = 2u << 16,  // kAudioChannelLabel_HOA_ACN_0 (| ACN index)
};
constexpr uint32_t kTagUseChannelDescriptions = 0;
constexpr uint32_t kTagUseChannelBitmap = 1u << 16;
constexpr uint32_t kTagHoaAcnSn3d = 190u << 16;
constexpr uint32_t kTagHoaAcnN3d = 191u << 16;

// Stereo downmix of one labelled channel: front channels at unity on their side, centre / surround / rear / height
// channels at -3 dB, LFE dropped (the AVAudioEngine mixer's downmix of a multichannel bed to a stereo device).
inline void label_gains(uint32_t label, uint32_t tag, float& gl, float& gr) {
    constexpr float k = 0.70710678f;
    switch (label) {
        case kLblLeft: case kLblLeftCenter: case kLblLeftWide: case kLblLeftTotal: case kLblHeadphonesLeft:
            gl = 1.0f; gr = 0.0f; return;
        case kLblRight: case kLblRightCenter: case kLblRightWide: case kLblRightTotal: case kLblHeadphonesRight:
            gl = 0.0f; gr = 1.0f; return;
        case kLblLeftSurround: case kLblLeftSurroundDirect: case kLblRearSurroundLeft: case kLblVerticalHeightLeft:
        case kLblTopBackLeft: case kLblLeftTopMiddle: case kLblLeftTopRear:
            gl = k; gr = 0.0f; return;
        case kLblRightSurround: case kLblRightSurroundDirect: case kLblRearSurroundRight: case kLblVerticalHeightRight:
        case kLblTopBackRight: case kLblRightTopMiddle: case kLblRightTopRear:
            gl = 0.0f; gr = k; return;
        case kLblCenter: case kLblCenterSurround: case kLblTopCenterSurround: case kLblVerticalHeightCenter:
        case kLblTopBackCenter: case kLblCenterTopRear: case kLblMono:
            gl = k; gr = k; return;
        case kLblLFE: case kLblLFE2:
            gl = 0.0f; gr = 0.0f; return;
        // First-order B-format (FuMa: W carries -3 dB, so it gets +3 dB here to match the ACN/SN3D decode below).
        case kLblAmbisonicW: gl = 1.0f; gr = 1.0f; return;
        case kLblAmbisonicY: gl = 0.5f; gr = -0.5f; return;
        case kLblAmbisonicX: case kLblAmbisonicZ: gl = 0.0f; gr = 0.0f; return;
        default: break;
    }
    // Higher-order ambisonics, ACN channel order (Wwise ambisonic bed: AmbiX = ACN + SN3D). Stereo decode from the
    // first-order components: L/R = 0.707*W +- 0.5*Y (Y, ACN 1, points left). A source straight ahead lands at
    // -3 dB per side like a centre channel, a source at 90 degrees mostly on its side. Orders >= 2 only sharpen the
    // image on a speaker array; a two-channel decode does not use them. N3D scales order 1 by sqrt(3).
    if ((label & 0xFFFF0000u) == kLblHoaAcn0) {
        const uint32_t acn = label & 0xFFFFu;
        const float y_scale = (tag & 0xFFFF0000u) == kTagHoaAcnN3d ? 0.57735027f : 1.0f;
        if (acn == 0) { gl = k; gr = k; return; }
        if (acn == 1) { gl = 0.5f * y_scale; gr = -0.5f * y_scale; return; }
        gl = 0.0f; gr = 0.0f;
        return;
    }
    gl = k; gr = k;
}

}  // namespace machlator::audio
