#include "nxnative_movies.hpp"

#include <algorithm>
#include <iterator>

namespace machlator::engines::nxnative {
namespace {

// Bindings and grids are the network's: its last layer runs groups of 128 threads over tiles of 16 x 8 pixels, four to a
// group; the enlargement runs one group for 32 x 8 pixels. The layers between have nothing to do.
constexpr const char* kSource = R"msl(
#include <metal_stdlib>
using namespace metal;

struct Tiles { uint width, height, across, down; };  // width and height in blocks of 2 x 2 pixels

kernel void out_16(constant Tiles& tiles [[buffer(4)]],
                   texture2d<float, access::read> movie [[texture(0)]],
                   texture2d<float, access::write> shown [[texture(1)]],
                   uint group [[threadgroup_position_in_grid]],
                   uint member [[thread_index_in_threadgroup]]) {
    const uint tile = group * 4 + member / 32;
    const uint2 corner = uint2(tile % tiles.across * 16, tile / tiles.across * 8);
    const uint2 block = corner + uint2(member % 8 * 2, member / 8 % 4 * 2);
    if (block.x >= tiles.width * 2 || block.y >= tiles.height * 2) return;
    for (uint i = 0; i < 4; ++i) {
        const uint2 at = block + uint2(i & 1, i >> 1);
        shown.write(movie.read(at), at);
    }
}

struct Enlarge { int4 from, to; float4 step, unused; int4 flip, noise_on; };  // step.zw: a pixel in texture coordinates

kernel void resample(constant Enlarge& how [[buffer(3)]],
                     texture2d<float, access::sample> picture [[texture(0)]],
                     texture2d<float, access::read> noise [[texture(1)]],
                     texture2d<float, access::write> shown [[texture(2)]],
                     uint2 group [[threadgroup_position_in_grid]],
                     uint member [[thread_index_in_threadgroup]]) {
    constexpr sampler smooth(coord::normalized, address::clamp_to_edge, filter::linear);
    const uint y = group.y * 8 + member / 16;
    const uint row = how.flip.w != 0 ? uint(how.flip.z - int(y)) : y;
    for (uint i = 0; i < 2; ++i) {
        const uint x = group.x * 32 + member % 16 * 2 + i;
        const float2 at = (float2(float(x), float(y)) + 0.5f) * how.step.zw;
        const float3 color = picture.sample(smooth, at, level(0.0f)).xyz;
        const float3 grain = noise.read(uint2(x & 511, y & 511)).xyz * 2.0f - 1.0f;
        shown.write(float4(rint(color * 255.0f + grain) / 255.0f, 1.0f), uint2(x, row));
    }
}

kernel void pack_input() {}
kernel void conv3s_16_16() {}
kernel void conv3s_32_32() {}
kernel void conv3s_64_64() {}
kernel void down_16_32() {}
kernel void down_32_64() {}
kernel void up_64_32() {}
kernel void up_32_16() {}
kernel void rs_luma() {}
kernel void cmp_img() {}
)msl";

constexpr const char* kFunctions[] = {"cmp_img",    "conv3s_16_16", "conv3s_32_32", "conv3s_64_64", "down_16_32", "down_32_64",
                                      "out_16",     "pack_input",   "resample",     "rs_luma",      "up_32_16",   "up_64_32"};

}  // namespace

const char* plain_movie_kernels(const std::vector<std::string>& functions) {
    std::vector<std::string> names = functions;
    std::sort(names.begin(), names.end());
    return std::equal(names.begin(), names.end(), std::begin(kFunctions), std::end(kFunctions)) ? kSource : nullptr;
}

}  // namespace machlator::engines::nxnative