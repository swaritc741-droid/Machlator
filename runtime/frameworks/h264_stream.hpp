#pragma once

// H.264 as VideoToolbox's callers hand it over: a sequence parameter set (picture size, colour) and access units whose
// NAL units carry their length in front ("avcC" form), which Android's decoders want with start codes ("Annex B").
// No Android and no Objective-C here: tests/test_frameworks/picture_decoder_test.cpp runs it on a PC.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace machlator::frameworks::av {

struct SpsInfo {
    bool ok = false;
    int profile = 0, level = 0;
    int width = 0, height = 0;  // the picture shown: the coded size without the cropped border
    int matrix = 0;             // YCbCr matrix the stream names: 601, 709, 2020; 0: it does not say
    bool full_range = false;
};

namespace h264_detail {
// Bits of a NAL unit's payload (the emulation prevention bytes taken out). Past the end it reads zeros and says so.
class Bits {
public:
    explicit Bits(std::vector<uint8_t> bytes) : b_(std::move(bytes)) {}
    uint32_t u(int n) {
        uint32_t v = 0;
        for (int i = 0; i < n; ++i) v = (v << 1) | bit();
        return v;
    }
    uint32_t ue() {
        int zeros = 0;
        while (!bit()) {
            if (++zeros > 31 || past_) {
                past_ = true;
                return 0;
            }
        }
        return zeros ? ((1u << zeros) - 1) + u(zeros) : 0;
    }
    int32_t se() {
        const uint32_t k = ue();
        return k & 1 ? static_cast<int32_t>((k + 1) / 2) : -static_cast<int32_t>(k / 2);
    }
    bool past() const { return past_; }
    size_t at() const { return at_; }
    uint32_t bit_at(size_t i) const { return i < b_.size() * 8 ? (b_[i / 8] >> (7 - i % 8)) & 1u : 0u; }

private:
    uint32_t bit() {
        if (at_ >= b_.size() * 8) {
            past_ = true;
            return 0;
        }
        const uint32_t v = (b_[at_ / 8] >> (7 - at_ % 8)) & 1u;
        ++at_;
        return v;
    }
    std::vector<uint8_t> b_;
    size_t at_ = 0;
    bool past_ = false;
};

class BitWriter {
public:
    void u(uint32_t v, int bits) {
        for (int i = bits - 1; i >= 0; --i) {
            if (n_ % 8 == 0) b_.push_back(0);
            b_.back() = static_cast<uint8_t>(b_.back() | (((v >> i) & 1u) << (7 - n_ % 8)));
            ++n_;
        }
    }
    void ue(uint32_t v) {
        int len = 0;
        while (((v + 1) >> len) > 1) ++len;
        u(0, len);
        u(v + 1, len + 1);
    }
    // The unit: `header`, the bits, the stop bit, with emulation prevention bytes.
    std::vector<uint8_t> unit(uint8_t header) {
        u(1, 1);
        std::vector<uint8_t> out{header};
        int zeros = 0;
        for (const uint8_t c : b_) {
            if (zeros >= 2 && c <= 3) {
                out.push_back(3);
                zeros = 0;
            }
            out.push_back(c);
            zeros = c == 0 ? zeros + 1 : 0;
        }
        return out;
    }

private:
    std::vector<uint8_t> b_;
    size_t n_ = 0;
};

inline std::vector<uint8_t> payload_of(const uint8_t* nal, size_t n) {
    std::vector<uint8_t> payload;
    payload.reserve(n);
    int zeros = 0;
    for (size_t i = 1; i < n; ++i) {
        if (zeros >= 2 && nal[i] == 3) {
            zeros = 0;
            continue;
        }
        zeros = nal[i] == 0 ? zeros + 1 : 0;
        payload.push_back(nal[i]);
    }
    return payload;
}

// H.264 7.3.2.1.1 up to the VUI's colour description. vui_at: where the flag "there is a VUI" stands; refs: reference frames.
inline SpsInfo read_sps(Bits& b, size_t* vui_at, uint32_t* refs) {
    SpsInfo s;
    s.profile = static_cast<int>(b.u(8));
    b.u(8);  // constraint flags
    s.level = static_cast<int>(b.u(8));
    b.ue();  // its id
    uint32_t chroma = 1;
    bool separate_planes = false;
    switch (s.profile) {
        case 100: case 110: case 122: case 244: case 44: case 83: case 86: case 118: case 128: case 138: case 139:
        case 134: case 135: {
            chroma = b.ue();
            if (chroma == 3) separate_planes = b.u(1) != 0;
            b.ue();  // bits of luma, of chroma
            b.ue();
            b.u(1);
            if (b.u(1)) {  // scaling lists
                for (int i = 0; i < (chroma == 3 ? 12 : 8); ++i) {
                    if (!b.u(1)) continue;
                    int last = 8, next = 8;
                    for (int j = 0; j < (i < 6 ? 16 : 64) && !b.past(); ++j) {
                        if (next != 0) next = (last + b.se() + 256) % 256;
                        if (next != 0) last = next;
                    }
                }
            }
            break;
        }
        default: break;
    }
    b.ue();  // log2_max_frame_num
    const uint32_t order = b.ue();
    if (order == 0) {
        b.ue();
    } else if (order == 1) {
        b.u(1);
        b.se();
        b.se();
        const uint32_t cycle = b.ue();
        for (uint32_t i = 0; i < cycle && i < 256 && !b.past(); ++i) b.se();
    }
    *refs = b.ue();
    b.u(1);
    const uint32_t mbs_wide = b.ue() + 1, units_high = b.ue() + 1;
    const uint32_t frames_only = b.u(1);
    if (!frames_only) b.u(1);
    b.u(1);
    uint32_t left = 0, right = 0, top = 0, bottom = 0;
    if (b.u(1)) {
        left = b.ue();
        right = b.ue();
        top = b.ue();
        bottom = b.ue();
    }
    if (b.past() || mbs_wide > 1024 || units_high > 1024) return s;
    const uint32_t type = separate_planes ? 0 : chroma;
    const uint32_t unit_x = type == 1 || type == 2 ? 2 : 1;
    const uint32_t unit_y = (type == 1 ? 2 : 1) * (2 - frames_only);
    const uint64_t cut_x = (static_cast<uint64_t>(left) + right) * unit_x, cut_y = (static_cast<uint64_t>(top) + bottom) * unit_y;
    const uint32_t wide = mbs_wide * 16, high = units_high * 16 * (2 - frames_only);
    if (cut_x >= wide || cut_y >= high) return s;
    s.width = static_cast<int>(wide - cut_x);
    s.height = static_cast<int>(high - cut_y);
    s.ok = true;
    *vui_at = b.at();
    if (!b.u(1)) return s;  // no VUI
    if (b.u(1) && b.u(8) == 255) b.u(32);  // pixel aspect ratio
    if (b.u(1)) b.u(1);                    // overscan
    if (b.u(1)) {
        b.u(3);
        const bool full = b.u(1) != 0;
        uint32_t matrix = 2;
        if (b.u(1)) {
            b.u(16);
            matrix = b.u(8);
        }
        if (!b.past()) {
            s.full_range = full;
            s.matrix = matrix == 1 ? 709 : matrix == 5 || matrix == 6 ? 601 : matrix == 9 || matrix == 10 ? 2020 : 0;
        }
    }
    return s;
}

inline void skip_hrd(Bits& b) {
    const uint32_t buffers = b.ue();
    b.u(8);
    for (uint32_t i = 0; i <= buffers && i < 32 && !b.past(); ++i) {
        b.ue();
        b.ue();
        b.u(1);
    }
    b.u(20);
}
}  // namespace h264_detail

// H.264 7.3.2.1.1. `nal`: the unit with its header byte, without a start code.
inline SpsInfo read_sps(const uint8_t* nal, size_t n) {
    if (!nal || n < 5 || (nal[0] & 31) != 7) return {};
    h264_detail::Bits b(h264_detail::payload_of(nal, n));
    size_t vui_at = 0;
    uint32_t refs = 0;
    return h264_detail::read_sps(b, &vui_at, &refs);
}

// What a stream asks a decoder to hold back (E.2.1, bitstream restriction). told: it says so at all.
struct SpsOrder {
    bool ok = false, told = false;
    uint32_t reorder = 0, frames = 0;  // pictures that may come before one shown earlier; pictures kept
};

// `nal` with "no picture is shown before one decoded earlier" (max_num_reorder_frames = 0), everything else as it was. For a
// decoder whose pictures are matched by their time stamps: it then gives each at once instead of waiting for later ones, which
// a VideoToolbox session does not have yet. `was`: what the stream said. A unit that cannot be read comes back unchanged.
inline std::vector<uint8_t> without_reordering(const std::vector<uint8_t>& nal, SpsOrder* was = nullptr) {
    using namespace h264_detail;
    SpsOrder order;
    if (was) *was = order;
    if (nal.size() < 5 || (nal[0] & 31) != 7) return nal;
    Bits b(payload_of(nal.data(), nal.size()));
    size_t vui_at = 0;
    uint32_t refs = 0;
    if (!read_sps(b, &vui_at, &refs).ok) return nal;
    const bool vui = b.bit_at(vui_at) != 0;
    uint32_t over_edges = 1, bytes = 2, bits = 1, wide = 16, high = 16;  // what holds when the stream does not say (E.2.1)
    size_t keep = vui_at;
    if (vui) {
        if (b.u(1)) b.ue(), b.ue();             // where the chroma samples lie
        if (b.u(1)) b.u(32), b.u(32), b.u(1);   // timing
        const bool hrd = b.u(1) != 0;
        if (hrd) skip_hrd(b);
        const bool vcl_hrd = b.u(1) != 0;
        if (vcl_hrd) skip_hrd(b);
        if (hrd || vcl_hrd) b.u(1);
        b.u(1);  // picture structure
        keep = b.at();
        if (b.u(1)) {
            order.told = true;
            over_edges = b.u(1);
            bytes = b.ue();
            bits = b.ue();
            wide = b.ue();
            high = b.ue();
            order.reorder = b.ue();
            order.frames = b.ue();
        }
    }
    if (b.past()) return nal;
    order.ok = true;
    if (was) *was = order;
    BitWriter w;
    for (size_t i = 0; i < keep; ++i) w.u(b.bit_at(i), 1);
    if (!vui) {
        w.u(1, 1);
        w.u(0, 8);  // no aspect, overscan, signal, chroma place, timing, two HRDs, picture structure
    }
    w.u(1, 1);
    w.u(over_edges, 1);
    for (const uint32_t v : {bytes, bits, wide, high, 0u, std::max(order.told ? order.frames : refs, 1u)}) w.ue(v);
    return w.unit(nal[0]);
}

inline void add_start_code(std::vector<uint8_t>* out) {
    const uint8_t code[4] = {0, 0, 0, 1};
    out->insert(out->end(), code, code + 4);
}

// One access unit from lengths (`length_bytes` of them, big endian) to start codes. key_frame: it holds an IDR slice.
// false: the lengths do not add up, `out` is then empty.
inline bool to_annex_b(const uint8_t* p, size_t n, int length_bytes, std::vector<uint8_t>* out, bool* key_frame) {
    out->clear();
    *key_frame = false;
    if (!p || n == 0 || (length_bytes != 1 && length_bytes != 2 && length_bytes != 4)) return false;
    out->reserve(n + 64);
    size_t at = 0;
    while (at < n) {
        if (n - at < static_cast<size_t>(length_bytes)) break;
        size_t len = 0;
        for (int i = 0; i < length_bytes; ++i) len = (len << 8) | p[at + static_cast<size_t>(i)];
        at += static_cast<size_t>(length_bytes);
        if (len > n - at) {
            at = n + 1;
            break;
        }
        if (len == 0) continue;
        if ((p[at] & 31) == 5) *key_frame = true;
        add_start_code(out);
        out->insert(out->end(), p + at, p + at + len);
        at += len;
    }
    if (at != n || out->empty()) {
        out->clear();
        *key_frame = false;
        return false;
    }
    return true;
}

}  // namespace machlator::frameworks::av
