// PC test of graphics/nfru/nfru_net.hpp. A made-up network of the same layers in the same kind of archive: its description is
// read back by a plain interpreter that knows only the file, and has to give what the network gives when it is counted in
// ordinary numbers, with its batch norm and ReLU.
#include "graphics/nfru/nfru_net.hpp"

#include <cstdio>
#include <random>

using namespace machlator::gfx::nfru;

namespace {
int g_failed = 0;
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_failed;
}

struct Layer {
    std::vector<float> w, b, gamma, beta, mean, var;
    double top = 1, low = 0;  // of its answers, for the scales
};
struct Picture {
    size_t h = 0, w = 0, c = 0;
    std::vector<double> v;
    double& at(size_t y, size_t x, size_t k) { return v[(y * w + x) * c + k]; }
    double get(long y, long x, size_t k) const {
        return y < 0 || x < 0 || y >= long(h) || x >= long(w) ? 0.0 : v[(size_t(y) * w + size_t(x)) * c + k];
    }
};

// The network in ordinary numbers.
std::vector<Picture> count(std::vector<Layer>& net, const Picture& x) {
    std::vector<Picture> out(kNetLayers);
    for (size_t l = 0; l < kNetLayers; ++l) {
        const detail::LayerSpec& s = detail::kLayers[l];
        Picture in{};
        for (const int8_t i : s.source) {
            if (i == detail::kNone) continue;
            Picture part = i == detail::kFromInput ? x : out[size_t(i)];
            if (i == detail::kDoubled) {
                Picture big{part.h * 2, part.w * 2, part.c, std::vector<double>(part.v.size() * 4)};
                for (size_t y = 0; y < big.h; ++y)
                    for (size_t u = 0; u < big.w; ++u)
                        for (size_t k = 0; k < big.c; ++k) big.at(y, u, k) = part.get(long(y / 2), long(u / 2), k);
                part = big;
            }
            if (in.c == 0) { in = part; continue; }
            Picture both{in.h, in.w, in.c + part.c, std::vector<double>(in.h * in.w * (in.c + part.c))};
            for (size_t y = 0; y < both.h; ++y)
                for (size_t u = 0; u < both.w; ++u)
                    for (size_t k = 0; k < both.c; ++k) both.at(y, u, k) = k < in.c ? in.at(y, u, k) : part.at(y, u, k - in.c);
            in = both;
        }
        Picture& r = out[l];
        r.h = (in.h + 2 * s.pad - s.kernel) / s.stride + 1;
        r.w = (in.w + 2 * s.pad - s.kernel) / s.stride + 1;
        r.c = s.out;
        r.v.assign(r.h * r.w * r.c, 0);
        Layer& n = net[l];
        n.top = 1e-3;
        n.low = 0;
        for (size_t y = 0; y < r.h; ++y) {
            for (size_t u = 0; u < r.w; ++u) {
                for (size_t o = 0; o < r.c; ++o) {
                    double a = n.b[o];
                    for (size_t i = 0; i < s.in; ++i)
                        for (long ky = 0; ky < s.kernel; ++ky)
                            for (long kx = 0; kx < s.kernel; ++kx)
                                a += n.w[(o * s.in + i) * s.kernel * s.kernel + size_t(ky) * s.kernel + size_t(kx)] *
                                     in.get(long(y * s.stride) + ky - s.pad, long(u * s.stride) + kx - s.pad, i);
                    if (l + 1 < kNetLayers) a = std::max(0.0, (a - n.mean[o]) / std::sqrt(n.var[o] + 1e-5) * n.gamma[o] + n.beta[o]);
                    r.at(y, u, o) = a;
                    n.top = std::max(n.top, a);
                    n.low = std::min(n.low, a);
                }
            }
        }
    }
    return out;
}

void word(std::vector<uint8_t>& f, uint32_t v, int bytes) {
    for (int i = 0; i < bytes; ++i) f.push_back(uint8_t(v >> (8 * i)));
}
// An archive without compression, as PyTorch writes one: padding in the local headers' extra fields.
struct Archive {
    std::vector<uint8_t> file, dir;
    uint32_t count = 0;
    void add(const std::string& name, const void* data, size_t size) {
        const uint32_t at = uint32_t(file.size()), pad = uint32_t(64 - (at + 30 + name.size()) % 64);
        word(file, 0x04034b50, 4);
        for (int i = 0; i < 2; ++i) word(file, 0, 4);
        word(file, 0, 2);
        word(file, 0, 4);
        word(file, uint32_t(size), 4);
        word(file, uint32_t(size), 4);
        word(file, uint32_t(name.size()), 2);
        word(file, pad, 2);
        file.insert(file.end(), name.begin(), name.end());
        file.insert(file.end(), pad, 'Z');
        const auto* p = static_cast<const uint8_t*>(data);
        file.insert(file.end(), p, p + size);
        word(dir, 0x02014b50, 4);
        word(dir, 0, 4);
        word(dir, 0, 4);
        word(dir, 0, 4);
        word(dir, 0, 4);
        word(dir, uint32_t(size), 4);
        word(dir, uint32_t(size), 4);
        word(dir, uint32_t(name.size()), 2);
        word(dir, 0, 2);
        word(dir, 0, 2);
        word(dir, 0, 4);
        word(dir, 0, 4);
        word(dir, at, 4);
        dir.insert(dir.end(), name.begin(), name.end());
        ++count;
    }
    std::vector<uint8_t> whole() const {
        std::vector<uint8_t> f = file;
        const uint32_t at = uint32_t(f.size());
        f.insert(f.end(), dir.begin(), dir.end());
        word(f, 0x06054b50, 4);
        word(f, 0, 4);
        word(f, count, 2);
        word(f, count, 2);
        word(f, uint32_t(dir.size()), 4);
        word(f, at, 4);
        word(f, 0, 2);
        return f;
    }
};

template <typename T>
T read(const std::vector<uint8_t>& f, size_t at) {
    T v;
    std::memcpy(&v, f.data() + at, sizeof(v));
    return v;
}
struct Tensor {
    uint32_t id, kind, dims[4], rank;
    float scale;
    int32_t offset;
    uint32_t at, bytes;
};
struct Operation {
    uint32_t type, in[3], inputs, out, p[4];
};
struct Header {
    uint64_t magic;
    uint32_t version, in_h, in_w, in_c, out_h, out_w, out_c, tensors, operations, in;
    float in_scale, out_scale;
    uint32_t out, payload;
};
static_assert(sizeof(Tensor) == 44 && sizeof(Operation) == 40 && sizeof(Header) == 64);

// Knows nothing of the network. Empty: the file is not in order.
std::vector<double> interpret(const std::vector<uint8_t>& f, const std::vector<uint8_t>& x) {
    const auto h = read<Header>(f, 0);
    const size_t t0 = 64 + 1056, o0 = t0 + h.tensors * 44u, d0 = o0 + h.operations * 40u;
    if (h.magic != 0x314B505734525346 || h.version != 1 || f.size() != d0 + h.payload) return {};
    std::vector<Tensor> t;
    for (uint32_t i = 0; i < h.tensors; ++i) {
        t.push_back(read<Tensor>(f, t0 + i * 44u));
        if (t[i].id != i || t[i].at % 64 || size_t(t[i].at) + t[i].bytes > h.payload) return {};
    }
    std::vector<std::vector<double>> v(h.tensors);
    v[h.in].assign(x.begin(), x.end());
    for (uint32_t i = 0; i < h.operations; ++i) {
        const auto o = read<Operation>(f, o0 + i * 40u);
        const Tensor &a = t[o.in[0]], &r = t[o.out];
        std::vector<double>& out = v[o.out];
        out.resize(size_t(r.dims[1]) * r.dims[2] * r.dims[3]);
        for (uint32_t k = 0; k < (o.type == 1 ? 1 : o.inputs); ++k)
            if (v[o.in[k]].empty()) return {};
        if (o.type == 1) {
            const Tensor &w = t[o.in[1]], &b = t[o.in[2]];
            if (w.kind != 8 || b.kind != 4 || w.bytes != w.dims[0] * w.dims[1] * w.dims[2] * w.dims[3] || w.dims[2] != a.dims[3] ||
                w.dims[3] != r.dims[3] || b.bytes != r.dims[3] * 4 || std::abs(b.scale / (a.scale * w.scale) - 1) > 1e-5)
                return {};
            const auto* wd = reinterpret_cast<const int8_t*>(f.data() + d0 + w.at);
            const long stride = o.p[0], pad = o.p[1];
            for (long y = 0; y < long(r.dims[1]); ++y)
                for (long u = 0; u < long(r.dims[2]); ++u)
                    for (uint32_t c = 0; c < r.dims[3]; ++c) {
                        double s = read<int32_t>(f, d0 + b.at + c * 4u);
                        for (long ky = 0; ky < long(w.dims[0]); ++ky)
                            for (long kx = 0; kx < long(w.dims[1]); ++kx) {
                                const long yy = y * stride + ky - pad, xx = u * stride + kx - pad;
                                if (yy < 0 || xx < 0 || yy >= long(a.dims[1]) || xx >= long(a.dims[2])) continue;
                                for (uint32_t k = 0; k < a.dims[3]; ++k)
                                    s += (v[a.id][(size_t(yy) * a.dims[2] + size_t(xx)) * a.dims[3] + k] + a.offset) *
                                         wd[((size_t(ky) * w.dims[1] + size_t(kx)) * w.dims[2] + k) * w.dims[3] + c];
                            }
                        out[(size_t(y) * r.dims[2] + size_t(u)) * r.dims[3] + c] =
                            std::clamp(std::nearbyint(s * a.scale * w.scale / r.scale) - r.offset, 0.0, 255.0);
                    }
        } else if (o.type == 4) {
            size_t at = 0;
            for (size_t p = 0; p < size_t(r.dims[1]) * r.dims[2]; ++p)
                for (uint32_t k = 0; k < o.inputs; ++k)
                    for (uint32_t c = 0; c < t[o.in[k]].dims[3]; ++c) out[at++] = v[o.in[k]][p * t[o.in[k]].dims[3] + c];
            if (at != out.size()) return {};
        } else if (o.type == 6) {
            const size_t c = r.dims[3];
            for (size_t y = 0; y < r.dims[1]; ++y)
                for (size_t u = 0; u < r.dims[2]; ++u)
                    for (size_t k = 0; k < c; ++k)
                        out[(y * r.dims[2] + u) * c + k] = v[a.id][((y / 2) * a.dims[2] + u / 2) * a.dims[3] + (y % 2 * 2 + u % 2) * c + k];
        } else {
            return {};
        }
    }
    return v[h.out];
}
}  // namespace

int main() {
    std::mt19937 rnd(5);
    std::normal_distribution<float> any(0.f, 1.f);
    std::vector<Layer> net(kNetLayers);
    for (size_t l = 0; l < kNetLayers; ++l) {
        const detail::LayerSpec& s = detail::kLayers[l];
        const size_t n = size_t(s.in) * s.kernel * s.kernel;
        for (size_t i = 0; i < n * s.out; ++i) net[l].w.push_back(any(rnd) / std::sqrt(float(n)));
        for (size_t o = 0; o < s.out; ++o) {
            net[l].b.push_back(any(rnd) * 0.1f);
            net[l].gamma.push_back(1.f + any(rnd) * 0.2f);
            net[l].beta.push_back(any(rnd) * 0.2f + 0.3f);
            net[l].mean.push_back(any(rnd) * 0.1f);
            net[l].var.push_back(0.5f + std::abs(any(rnd)));
        }
    }
    constexpr uint32_t W = 24, H = 14;
    std::vector<uint8_t> x(size_t(W) * H * kNetIn);
    for (uint8_t& v : x) v = uint8_t(rnd() & 255);
    Picture in{H, W, kNetIn, std::vector<double>(x.begin(), x.end())};
    for (double& v : in.v) v /= 255;
    const std::vector<Picture> right = count(net, in);

    // The scales: of layers that are joined the same one.
    std::vector<double> top(kNetLayers);
    for (size_t l = 0; l < kNetLayers; ++l) top[l] = net[l].top;
    top[5] = top[6] = top[8] = top[11] = std::max({top[5], top[6], top[8], top[11]});
    top[13] = top[3] = std::max(top[13], top[3]);
    Archive a;
    const auto floats = [&](uint32_t entry, const std::vector<float>& v) {
        a.add("some_name/data/" + std::to_string(entry), v.data(), v.size() * 4);
    };
    a.add("some_name/data.pkl", "not looked at", 13);
    floats(94, {1.f / 255.f});
    for (uint32_t l = 0; l < kNetLayers; ++l) {
        const bool last = l + 1 == kNetLayers;
        floats(last ? 60 : l * 4, net[l].w);
        floats(last ? 61 : l * 4 + 1, net[l].b);
        if (!last) {
            floats(l * 4 + 2, net[l].gamma);
            floats(l * 4 + 3, net[l].beta);
            floats(62 + l * 2, net[l].mean);
            floats(63 + l * 2, net[l].var);
        }
        float most = 0;
        for (size_t o = 0; o < detail::kLayers[l].out; ++o) {
            const size_t n = net[l].w.size() / detail::kLayers[l].out;
            const double g = last ? 1.0 : net[l].gamma[o] / std::sqrt(net[l].var[o] + 1e-5);
            for (size_t i = 0; i < n; ++i) most = std::max(most, float(std::abs(net[l].w[o * n + i] * g)));
        }
        const double span = last ? net[l].top - net[l].low : top[l];
        const int32_t zero = (last ? int32_t(std::lround(-net[l].low / span * 255)) : 0) - 128;
        floats(detail::kLayers[l].scale_entry, {most / 127});
        floats(detail::kLayers[l].scale_entry + 7u, {float(span / 255)});
        a.add("some_name/data/" + std::to_string(detail::kLayers[l].scale_entry + 8u), &zero, 4);
    }
    const std::vector<uint8_t> file = a.whole();

    NetData data;
    std::string why;
    check(read_network(file, data, why), "the archive is read");
    if (!why.empty()) std::printf("     %s\n", why.c_str());
    const std::vector<uint8_t> wpack = describe_network(data, W, H);
    const std::vector<double> got = interpret(wpack, x);
    check(got.size() == size_t(W) * H * kNetOut, "its description is in order");
    double sum = 0, power = 0;
    for (size_t i = 0; i < got.size(); ++i) {
        const double g = (got[i] - data.layers[15].out_zero) * data.layers[15].out_scale, r = right[15].v[i];
        sum += (g - r) * (g - r);
        power += (r - net[15].low) * (r - net[15].low);
    }
    const double off = std::sqrt(sum / std::max(power, 1e-9));
    std::printf("     off by %.2f %% of its answers\n", off * 100);
    check(!got.empty() && off < 0.05, "and it gives the network's answers");
    check(describe_network(data, 480, 270).size() == wpack.size(), "the file is as long for any size");
    check(describe_network(data, 33, 20).empty() && describe_network(data, 4, 4).empty(), "sizes that do not go are refused");
    check(net_side(1920) == 480 && net_side(1080) == 270 && net_side(1284) == 322 && net_side(9) == 4, "the size for a picture");

    // Damaged files.
    std::vector<uint8_t> bad(file.begin(), file.end() - 30);
    check(!read_network(bad, data, why), "a file cut short is refused");
    check(!read_network({}, data, why) && !read_network(std::vector<uint8_t>(100, 7), data, why), "so is something else");
    bool safe = true;
    for (int i = 0; i < 300; ++i) {  // the sanitizer builds would tell of a read outside
        bad = file;
        const size_t from = bad.size() - 12000;
        for (int k = 0; k < 4; ++k) bad[from + rnd() % 12000] = uint8_t(rnd());
        NetData d;
        if (read_network(bad, d, why)) safe = safe && describe_network(d, W, H).size() == wpack.size();
    }
    check(safe, "wrong bytes in the directory do no harm");
    std::printf(g_failed ? "%d FAILED\n" : "all right\n", g_failed);
    return g_failed ? 1 : 0;
}