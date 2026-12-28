#pragma once

// The network of Arm's Neural Frame Rate Upscaling (NFRU) v1 for the phone's NPU: reads the file of 8-bit weights as Arm
// publishes it (a PyTorch archive the player downloads in the launcher; it is in neither the app nor the repository) and
// writes the network down for one picture size in the form libmlr_fsr4lite.so's loader takes (.wpack, fsr4_qnn.h).
//
// The network: 16 values a pixel in, 15 convolutions with batch norm and a ReLU, one more for the answer, 4 values out; two
// joins of layers and one doubling of the size. The batch norm goes into the weights, the ReLU into the range of the 8 bits.
//
// No Android, no Vulkan: tests/test_metal_logic/nfru_net_test.cpp.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace machlator::gfx::nfru {

constexpr uint32_t kNetLayers = 16;
constexpr uint32_t kNetIn = 16, kNetOut = 4;  // values a pixel

struct NetLayer {
    std::vector<int8_t> weights;  // [y][x][in][out]
    std::vector<int32_t> bias;
    double weight_scale = 0, out_scale = 0;  // of one step
    int32_t out_zero = 0;                    // the step that means 0
};
struct NetData {
    double in_scale = 0;
    std::array<NetLayer, kNetLayers> layers;
    float answer_step() const { return static_cast<float>(layers[kNetLayers - 1].out_scale); }
};

namespace detail {

constexpr int8_t kFromInput = -1, kNone = -2;
constexpr int8_t kDoubled = 12;  // the layer whose answer is taken at twice its size
// What the archive does not say: how the layers hang together. source: the layers whose answers a layer gets, side by side.
struct LayerSpec {
    uint16_t in, out;
    uint8_t kernel, pad, stride;
    int8_t source[4];
    uint16_t scale_entry;  // the archive's entry with the scale of the weights; + 7 and + 8: scale and zero of the answer
};
constexpr LayerSpec kLayers[kNetLayers] = {
    {16, 32, 3, 1, 1, {kFromInput, kNone, kNone, kNone}, 101},
    {32, 16, 5, 2, 1, {0, kNone, kNone, kNone}, 115},
    {16, 16, 3, 1, 1, {1, kNone, kNone, kNone}, 129},
    {16, 16, 3, 1, 1, {2, kNone, kNone, kNone}, 143},
    {16, 16, 5, 2, 2, {2, kNone, kNone, kNone}, 157},
    {16, 16, 1, 0, 1, {4, kNone, kNone, kNone}, 171},
    {16, 16, 3, 1, 1, {4, kNone, kNone, kNone}, 185},
    {16, 16, 7, 3, 1, {4, kNone, kNone, kNone}, 199},
    {16, 16, 7, 3, 1, {7, kNone, kNone, kNone}, 213},
    {16, 16, 7, 3, 1, {4, kNone, kNone, kNone}, 227},
    {16, 16, 7, 3, 1, {9, kNone, kNone, kNone}, 241},
    {16, 16, 7, 3, 1, {10, kNone, kNone, kNone}, 255},
    {64, 16, 1, 0, 1, {5, 6, 8, 11}, 276},
    {16, 16, 3, 1, 1, {12, kNone, kNone, kNone}, 297},
    {32, 16, 3, 1, 1, {13, 3, kNone, kNone}, 318},
    {16, 4, 5, 2, 1, {14, kNone, kNone, kNone}, 332},
};
constexpr uint16_t kInputScaleEntry = 94;
// Layer l < 15: entries 4 l .. 4 l + 3 = weights, bias, gamma, beta; 62 + 2 l and the next = mean, variance. Layer 15 has no
// batch norm: entries 60 and 61.
constexpr uint32_t kNormEntries = 62, kLastWeights = 60;

struct Entry {
    size_t at = 0, bytes = 0;
};

inline uint32_t u16(const std::vector<uint8_t>& f, size_t at) { return f[at] | uint32_t(f[at + 1]) << 8; }
inline uint32_t u32(const std::vector<uint8_t>& f, size_t at) { return u16(f, at) | u16(f, at + 2) << 16; }

// The numbered entries ("<name>/data/<number>") of an archive without compression, by its central directory.
inline bool entries_of(const std::vector<uint8_t>& f, std::map<uint32_t, Entry>& out) {
    constexpr size_t kEnd = 22, kDir = 46, kLocal = 30;
    if (f.size() < kEnd) return false;
    size_t end = f.size() - kEnd;
    const size_t lowest = f.size() > kEnd + 65535 ? f.size() - kEnd - 65535 : 0;
    while (u32(f, end) != 0x06054b50) {
        if (end == lowest) return false;
        --end;
    }
    size_t at = u32(f, end + 16);
    for (uint32_t left = u16(f, end + 10); left != 0; --left) {
        if (at + kDir > f.size() || u32(f, at) != 0x02014b50) return false;
        const uint32_t method = u16(f, at + 10), packed = u32(f, at + 20), size = u32(f, at + 24);
        const uint32_t name = u16(f, at + 28), local = u32(f, at + 42);
        if (at + kDir + name > f.size()) return false;
        const std::string path(reinterpret_cast<const char*>(f.data()) + at + kDir, name);
        at += size_t(kDir) + name + u16(f, at + 30) + u16(f, at + 32);
        const size_t slash = path.rfind("/data/");
        if (slash == std::string::npos) continue;
        const std::string number = path.substr(slash + 6);
        if (number.empty() || number.size() > 5 || number.find_first_not_of("0123456789") != std::string::npos) continue;
        if (method != 0 || packed != size || size_t(local) + kLocal > f.size() || u32(f, local) != 0x04034b50) return false;
        const size_t data = size_t(local) + kLocal + u16(f, local + 26) + u16(f, local + 28);
        if (data + size > f.size()) return false;
        out[static_cast<uint32_t>(std::stoul(number))] = {data, size};
    }
    return true;
}

}  // namespace detail

// False: `why` says what is wrong with the file.
inline bool read_network(const std::vector<uint8_t>& file, NetData& net, std::string& why) {
    std::map<uint32_t, detail::Entry> entries;
    if (!detail::entries_of(file, entries)) {
        why = "the network's file is not the archive it should be";
        return false;
    }
    bool ok = true;
    const auto floats = [&](uint32_t entry, size_t count) {
        std::vector<double> v(count, 0.0);
        const auto it = entries.find(entry);
        if (it == entries.end() || it->second.bytes != count * 4) {
            if (ok) why = "the network's file has no " + std::to_string(count) + " numbers in its entry " + std::to_string(entry);
            ok = false;
            return v;
        }
        for (size_t i = 0; i < count; ++i) {
            float x;
            std::memcpy(&x, file.data() + it->second.at + i * 4, 4);
            v[i] = x;
        }
        return v;
    };
    const auto whole = [&](uint32_t entry) {
        const auto it = entries.find(entry);
        int32_t x = 0;
        if (it == entries.end() || it->second.bytes != 4) {
            if (ok) why = "the network's file has no number in its entry " + std::to_string(entry);
            ok = false;
        } else {
            std::memcpy(&x, file.data() + it->second.at, 4);
        }
        return x;
    };
    net.in_scale = floats(detail::kInputScaleEntry, 1)[0];
    for (uint32_t l = 0; l < kNetLayers && ok; ++l) {
        const detail::LayerSpec& s = detail::kLayers[l];
        NetLayer& y = net.layers[l];
        const bool last = l + 1 == kNetLayers;
        const uint32_t first = last ? detail::kLastWeights : l * 4;
        const size_t k = s.kernel, in = s.in, out = s.out;
        const std::vector<double> w = floats(first, out * in * k * k), b = floats(first + 1, out);
        std::vector<double> gain(out, 1.0), mean(out, 0.0), beta(out, 0.0);
        if (!last) {
            const std::vector<double> gamma = floats(first + 2, out), var = floats(detail::kNormEntries + l * 2 + 1, out);
            beta = floats(first + 3, out);
            mean = floats(detail::kNormEntries + l * 2, out);
            for (size_t o = 0; o < out; ++o) gain[o] = gamma[o] / std::sqrt(var[o] + 1e-5);
        }
        y.weight_scale = floats(s.scale_entry, 1)[0];
        y.out_scale = floats(s.scale_entry + 7u, 1)[0];
        y.out_zero = whole(s.scale_entry + 8u) + 128;  // the archive counts from -128
        const double in_scale = s.source[0] == detail::kFromInput ? net.in_scale : net.layers[size_t(s.source[0])].out_scale;
        if (!ok) break;
        for (const int8_t source : s.source) {
            if (source >= 0 && net.layers[size_t(source)].out_scale != in_scale) {
                why = "the network joins layers of different scales";
                return false;
            }
        }
        if (!(y.weight_scale > 0) || !(y.out_scale > 0) || !(in_scale > 0) || y.out_zero < 0 || y.out_zero > 255) {
            why = "the network's file has a scale that cannot be";
            return false;
        }
        y.weights.resize(k * k * in * out);
        y.bias.resize(out);
        for (size_t o = 0; o < out; ++o) {
            for (size_t i = 0; i < in; ++i) {
                for (size_t yx = 0; yx < k * k; ++yx) {
                    const double v = std::nearbyint(w[(o * in + i) * k * k + yx] * gain[o] / y.weight_scale);
                    y.weights[(yx * in + i) * out + o] = static_cast<int8_t>(std::clamp(v, -127.0, 127.0));
                }
            }
            const double v = std::nearbyint(((b[o] - mean[o]) * gain[o] + beta[o]) / (in_scale * y.weight_scale));
            y.bias[o] = static_cast<int32_t>(std::clamp(v, -2147483647.0, 2147483647.0));
        }
    }
    return ok;
}

// The network of the size w x h (its input's; both even), in the form of fsr4_qnn.h: WlWpkHeader, the first pass of FSR 4
// Lite's network (not used: zeros), the tensors, the operations, the data. Empty: a size that does not go.
inline std::vector<uint8_t> describe_network(const NetData& net, uint32_t w, uint32_t h) {
    std::vector<uint8_t> tensors, operations, data;
    if (w < 8 || h < 8 || (w & 1u) || (h & 1u)) return {};
    // fsr4_qnn.h's WPK_TK_* and WPK_OP_*, WL_FSR4_PASS0_WB_BYTES.
    enum : uint32_t { kInput = 0, kOutput = 1, kInner = 2, kBias = 4, kWeights = 8 };
    enum : uint32_t { kConv = 1, kJoin = 4, kDepthToSpace = 6 };
    constexpr size_t kFirstPassBytes = 1056;
    const auto put = [](std::vector<uint8_t>& to, const auto v) {
        static_assert(sizeof(v) == 4 || sizeof(v) == 8);
        const size_t at = to.size();
        to.resize(at + sizeof(v));
        std::memcpy(to.data() + at, &v, sizeof(v));
    };
    uint32_t next_tensor = 0, next_operation = 0;
    const auto tensor = [&](uint32_t kind, std::initializer_list<uint32_t> dims, double scale, int32_t offset, const void* bytes,
                            size_t size) {
        data.resize((data.size() + 63) & ~size_t(63));
        put(tensors, next_tensor);
        put(tensors, kind);
        for (size_t i = 0; i < 4; ++i) put(tensors, i < dims.size() ? dims.begin()[i] : 0u);
        put(tensors, static_cast<uint32_t>(dims.size()));
        put(tensors, static_cast<float>(scale));
        put(tensors, offset);
        put(tensors, size ? static_cast<uint32_t>(data.size()) : 0u);
        put(tensors, static_cast<uint32_t>(size));
        const auto* p = static_cast<const uint8_t*>(bytes);
        data.insert(data.end(), p, p + size);
        return next_tensor++;
    };
    const auto operation = [&](uint32_t type, std::initializer_list<uint32_t> in, uint32_t out, uint32_t p0, uint32_t p1) {
        put(operations, type);
        for (size_t i = 0; i < 3; ++i) put(operations, i < in.size() ? in.begin()[i] : 0u);
        put(operations, static_cast<uint32_t>(in.size()));
        put(operations, out);
        put(operations, p0);
        put(operations, p1);
        put(operations, 0u);
        put(operations, 0u);
        ++next_operation;
    };
    struct Map {
        uint32_t id = 0, h = 0, w = 0, channels = 0;
    };
    std::array<Map, kNetLayers> of{};
    const Map input{tensor(kInput, {1, h, w, kNetIn}, net.in_scale, 0, nullptr, 0), h, w, kNetIn};
    for (uint32_t l = 0; l < kNetLayers; ++l) {
        const detail::LayerSpec& s = detail::kLayers[l];
        const NetLayer& y = net.layers[l];
        const auto source = [&](int8_t i) -> const Map& { return i == detail::kFromInput ? input : of[size_t(i)]; };
        const double in_scale = s.source[0] == detail::kFromInput ? net.in_scale : net.layers[size_t(s.source[0])].out_scale;
        std::vector<Map> parts;
        for (const int8_t i : s.source) {
            if (i != detail::kNone) parts.push_back(source(i));
        }
        while (parts.size() > 1) {  // the loader joins three at most
            Map all{0, parts[0].h, parts[0].w, 0};
            const size_t n = std::min<size_t>(3, parts.size());
            for (size_t i = 0; i < n; ++i) all.channels += parts[i].channels;
            all.id = tensor(kInner, {1, all.h, all.w, all.channels}, in_scale, 0, nullptr, 0);
            if (n == 3) operation(kJoin, {parts[0].id, parts[1].id, parts[2].id}, all.id, 3, 0);
            else operation(kJoin, {parts[0].id, parts[1].id}, all.id, 3, 0);
            parts.erase(parts.begin(), parts.begin() + static_cast<std::ptrdiff_t>(n));
            parts.insert(parts.begin(), all);
        }
        const Map from = parts[0];
        // The size is doubled by repeating every value: four equal copies of the layer, laid out as the four pixels.
        const uint32_t copies = l == uint32_t(detail::kDoubled) ? 4 : 1;
        const uint32_t k = s.kernel, out = s.out * copies;
        std::vector<int8_t> weights(y.weights.size() * copies);
        std::vector<int32_t> bias(y.bias.size() * copies);
        for (size_t i = 0; i < weights.size(); ++i) weights[i] = y.weights[i / out * s.out + i % out % s.out];
        for (size_t i = 0; i < bias.size(); ++i) bias[i] = y.bias[i % s.out];
        const uint32_t wt = tensor(kWeights, {k, k, s.in, out}, y.weight_scale, 0, weights.data(), weights.size());
        const uint32_t bt = tensor(kBias, {out}, in_scale * y.weight_scale, 0, bias.data(), bias.size() * 4);
        Map to{0, (from.h + 2u * s.pad - k) / s.stride + 1, (from.w + 2u * s.pad - k) / s.stride + 1, out};
        to.id = tensor(l + 1 == kNetLayers ? kOutput : kInner, {1, to.h, to.w, out}, y.out_scale, -y.out_zero, nullptr, 0);
        operation(kConv, {from.id, wt, bt}, to.id, s.stride, s.pad);
        if (copies == 4) {
            const Map twice{tensor(kInner, {1, to.h * 2, to.w * 2, s.out}, y.out_scale, 0, nullptr, 0), to.h * 2, to.w * 2, s.out};
            operation(kDepthToSpace, {to.id}, twice.id, 2, 0);
            to = twice;
        }
        of[l] = to;
    }
    const Map& answer = of[kNetLayers - 1];
    if (answer.h != h || answer.w != w || answer.channels != kNetOut) return {};
    std::vector<uint8_t> file;
    put(file, uint64_t{0x314B505734525346});  // WPK_MAGIC
    for (const uint32_t v : {1u, h, w, kNetIn, h, w, kNetOut, next_tensor, next_operation, input.id}) put(file, v);
    put(file, static_cast<float>(net.in_scale));
    put(file, static_cast<float>(net.layers[kNetLayers - 1].out_scale));
    put(file, answer.id);
    put(file, static_cast<uint32_t>(data.size()));
    file.resize(file.size() + kFirstPassBytes);
    file.insert(file.end(), tensors.begin(), tensors.end());
    file.insert(file.end(), operations.begin(), operations.end());
    file.insert(file.end(), data.begin(), data.end());
    return file;
}

// The size of the network's input for a picture: a quarter of it, even.
constexpr uint32_t net_side(uint32_t picture) { return (picture + 7) / 8 * 2; }

}  // namespace machlator::gfx::nfru
