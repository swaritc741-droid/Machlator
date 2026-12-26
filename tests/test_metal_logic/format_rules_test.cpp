// The rules for formats and samples Vulkan does not offer as Metal does (metal_runtime_format_rules.hpp): A8Unorm images,
// copies with the screen's image, the samples of a pass, resolving depth and stencil. The passes themselves run in
// tests/test_shaders/resolve_exec.cpp.
#include "graphics/metal/metal_runtime_format_rules.hpp"

#include <cstdio>
#include <vector>

using namespace machlator::gfx::metal::format_rules;

namespace {

int g_failed = 0;
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_failed;
}

void alpha_textures() {
    check(!alpha_format_fits(0, false, true), "A8 without a usage stays R8: it may be viewed as R8Unorm");
    check(alpha_format_fits(0x1, false, false), "A8 that is only read");
    check(alpha_format_fits(0x5, false, false), "A8 a pass draws into");
    check(!alpha_format_fits(0x11, false, true), "A8 declared for views in other formats stays R8");
    check(!alpha_format_fits(0x1, true, true), "A8 over a buffer stays R8");
    check(alpha_format_fits(0x3, false, true) && !alpha_format_fits(0x3, false, false), "A8 written by shaders: as the driver can");
    check(!alpha_format_fits(0x20, false, false), "A8 with shader atomics on a driver without storage");
}

void vertex_formats() {
    check(scaled_vertex_format(VK_FORMAT_R8_UINT) == VK_FORMAT_R8_USCALED && scaled_vertex_format(VK_FORMAT_R8G8B8A8_SINT) == VK_FORMAT_R8G8B8A8_SSCALED,
          "bytes a shader reads as floats are converted");
    check(scaled_vertex_format(VK_FORMAT_R16G16_SINT) == VK_FORMAT_R16G16_SSCALED && scaled_vertex_format(VK_FORMAT_R16G16B16A16_UINT) == VK_FORMAT_R16G16B16A16_USCALED,
          "and so are 16 bit numbers");
    check(scaled_vertex_format(VK_FORMAT_R32_UINT) == VK_FORMAT_UNDEFINED && scaled_vertex_format(VK_FORMAT_R8_UNORM) == VK_FORMAT_UNDEFINED &&
          scaled_vertex_format(VK_FORMAT_UNDEFINED) == VK_FORMAT_UNDEFINED, "32 bit numbers and formats that are floats already are not");
}

void screen_copies() {
    constexpr VkFormat bgra = VK_FORMAT_B8G8R8A8_UNORM, rgba = VK_FORMAT_R8G8B8A8_UNORM, rgb10 = VK_FORMAT_A2R10G10B10_UNORM_PACK32;
    check(screen_copy(true, bgra, rgba, false, true) == ScreenCopy::kConverted, "BGRA8 into the RGBA8 screen: converted");
    check(screen_copy(true, rgb10, rgba, false, true) == ScreenCopy::kConverted, "10 bits a colour into the RGBA8 screen: converted");
    check(screen_copy(true, rgba, rgba, false, true) == ScreenCopy::kPlain, "the screen's own format: a plain copy");
    check(screen_copy(false, bgra, rgba, false, true) == ScreenCopy::kPlain, "no screen in it: the bits, as Metal has it");
    check(screen_copy(true, VK_FORMAT_B8G8R8A8_SRGB, rgba, true, true) == ScreenCopy::kBits, "sRGB into the screen: the bits, once");
    check(screen_copy(true, bgra, rgba, false, false) == ScreenCopy::kBits, "a format the driver does not blit: the bits, once");
}

uint32_t samples_of(const std::vector<uint32_t>& attachments) {
    uint32_t s = 1;
    for (uint32_t a : attachments) s = pass_samples(s, a);
    return s;
}

void depth() {
    constexpr VkFormat d32 = VK_FORMAT_D32_SFLOAT, d32s8 = VK_FORMAT_D32_SFLOAT_S8_UINT, d24s8 = VK_FORMAT_D24_UNORM_S8_UINT;
    check(depth_formats_fit(d32, d32) && depth_formats_fit(d32s8, d32s8) && depth_formats_fit(d32s8, d32), "depth formats that fit");
    check(!depth_formats_fit(d32, d32s8), "D32 -> D32S8: no pass can, there is no stencil to resolve");
    check(!depth_formats_fit(d24s8, d32s8) && !depth_formats_fit(VK_FORMAT_D16_UNORM, d32), "depths of another size do not");
    check(!depth_formats_fit(VK_FORMAT_S8_UINT, VK_FORMAT_S8_UINT) && !depth_formats_fit(d32, VK_FORMAT_R32_SFLOAT), "nor what is no depth");

    VkPhysicalDeviceDepthStencilResolveProperties p{};
    p.supportedDepthResolveModes = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT | VK_RESOLVE_MODE_MIN_BIT;
    p.supportedStencilResolveModes = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
    p.independentResolveNone = VK_TRUE;
    check(depth_goes_aside(d32s8, false) && depth_goes_aside(d24s8, false), "depth alone into a texture with a stencil: aside");
    check(!depth_goes_aside(d32s8, true) && !depth_goes_aside(d32, false), "both, or a texture without a stencil: straight into it");
    DepthModes m = depth_modes(p, d32s8, 1, false);
    check(m.depth == VK_RESOLVE_MODE_MIN_BIT && m.stencil == VK_RESOLVE_MODE_NONE, "depth alone, a driver that can: the mode asked for");
    m = depth_modes(p, d32s8, 1, true);
    check(m.depth == VK_RESOLVE_MODE_SAMPLE_ZERO_BIT && m.stencil == VK_RESOLVE_MODE_SAMPLE_ZERO_BIT,
          "both, a driver that wants one mode for both: sample 0");
    p.independentResolve = VK_TRUE;
    m = depth_modes(p, d32s8, 1, true);
    check(m.depth == VK_RESOLVE_MODE_MIN_BIT && m.stencil == VK_RESOLVE_MODE_SAMPLE_ZERO_BIT, "both, a driver that takes two modes");
    m = depth_modes(p, d32, 2, true);
    check(m.depth == VK_RESOLVE_MODE_SAMPLE_ZERO_BIT && m.stencil == VK_RESOLVE_MODE_NONE,
          "a mode the driver lacks: sample 0; no stencil in the texture: none resolved");
    p.independentResolve = p.independentResolveNone = VK_FALSE;
    m = depth_modes(p, d32s8, 1, false);
    check(m.depth == m.stencil && m.depth == VK_RESOLVE_MODE_SAMPLE_ZERO_BIT,
          "a driver that resolves both or nothing: both, in one mode");
    m = depth_modes(p, d32, 1, false);
    check(m.depth == VK_RESOLVE_MODE_MIN_BIT && m.stencil == VK_RESOLVE_MODE_NONE, "the same driver, depth without a stencil");
}

}  // namespace

int main() {
    alpha_textures();
    vertex_formats();
    screen_copies();
    check(samples_of({}) == 1 && samples_of({1, 1}) == 1 && samples_of({4, 4, 4}) == 4, "a pass whose attachments agree");
    check(samples_of({1, 4, 4}) == 4 && samples_of({4, 1, 4}) == 4, "one format without samples: the others keep theirs");
    depth();
    std::printf(g_failed ? "%d FAILED\n" : "all passed\n", g_failed);
    return g_failed ? 1 : 0;
}
