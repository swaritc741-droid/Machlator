// The sizes of texels and blocks (runtime/graphics/vulkan/format_blocks.hpp): ASTC in all its block sizes, the rows and
// levels of a texture made of them, and the pairs of sRGB / UNORM formats.
#include "../../runtime/graphics/vulkan/format_blocks.hpp"

#include <cstdio>
#include <string>
#include <tuple>

using namespace machlator::gfx::vk::format_blocks;

namespace {
int g_failed = 0;
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_failed;
}

struct Named {
    VkFormat unorm, srgb, hdr;
    uint32_t w, h;
};
#define ASTC(w, h) {VK_FORMAT_ASTC_##w##x##h##_UNORM_BLOCK, VK_FORMAT_ASTC_##w##x##h##_SRGB_BLOCK, VK_FORMAT_ASTC_##w##x##h##_SFLOAT_BLOCK, w, h}
constexpr Named kNamed[] = {ASTC(4, 4),  ASTC(5, 4),  ASTC(5, 5),  ASTC(6, 5),   ASTC(6, 6),   ASTC(8, 5),   ASTC(8, 6),
                            ASTC(8, 8),  ASTC(10, 5), ASTC(10, 6), ASTC(10, 8),  ASTC(10, 10), ASTC(12, 10), ASTC(12, 12)};

void astc() {
    bool sizes = true, pairs = true, hdr = true;
    for (const Named& n : kNamed) {
        for (const VkFormat f : {n.unorm, n.srgb, n.hdr}) sizes = sizes && shape(f) == Shape{16, n.w, n.h};
        pairs = pairs && srgb_pair(n.unorm) == n.srgb && srgb_pair(n.srgb) == n.unorm && is_srgb(n.srgb) && !is_srgb(n.unorm);
        hdr = hdr && astc_hdr_as_ldr(n.hdr) == n.unorm && srgb_pair(n.hdr) == n.hdr && !is_srgb(n.hdr) && !astc_ldr(n.hdr);
    }
    check(sizes, "ASTC: every block size, by the name of its format");
    check(pairs, "ASTC: each sRGB format and its UNORM one are a pair");
    check(hdr, "ASTC HDR: no pair, and the LDR format of the same size");
}

void rows() {
    // Two levels of a 1024x1024 ASTC 5x4 texture lay 839680 bytes apart in a game's upload buffer.
    const Shape s = shape(VK_FORMAT_ASTC_5x4_SRGB_BLOCK);
    check(s.across(1024) == 205 && s.down(1024) == 256 && s.bytes_of(1024, 1024) == 839680, "1024x1024 in 5x4 blocks");
    check(s.across(512) == 103 && s.down(512) == 128 && s.bytes_of(1, 1) == 16 && s.bytes_of(2, 5) == 32, "its smaller levels");
    check(s.row_bytes(1024) / s.bytes * s.width == 1025, "a row in texels is whole blocks, not below the width");
    const Shape bc = shape(VK_FORMAT_BC7_UNORM_BLOCK), rgba = shape(VK_FORMAT_R8G8B8A8_UNORM);
    check(bc.bytes_of(1024, 1024) == 1048576 && bc.bytes_of(1, 1) == 16 && bc.block(), "BC7");
    check(rgba.bytes_of(1920, 1080) == 1920 * 1080 * 4 && !rgba.block() && rgba.down(0) == 1, "RGBA8");
    check(shape(VK_FORMAT_BC1_RGBA_SRGB_BLOCK) == Shape{8, 4, 4} && shape(VK_FORMAT_R16_SFLOAT) == Shape{2, 1, 1} &&
          shape(VK_FORMAT_R32G32B32A32_SFLOAT) == Shape{16, 1, 1} && shape(static_cast<VkFormat>(1000470001)) == Shape{1, 1, 1}, "others");
    check(shape(VK_FORMAT_UNDEFINED).bytes == 0 && shape(VK_FORMAT_G8B8G8R8_422_UNORM).bytes == 0, "a format that is not in the table");
}

void pairs() {
    int n = 0;
    bool both = true;
    for (int i = 1; i <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK; ++i) {
        const VkFormat f = static_cast<VkFormat>(i), o = srgb_pair(f);
        if (o == f) continue;
        ++n;
        both = both && srgb_pair(o) == f && is_srgb(o) != is_srgb(f) && shape(o) == shape(f);
    }
    check(both && n == 2 * (2 + 4 + 3 + 14), "every pair holds in both directions, with one size");
    check(srgb_pair(VK_FORMAT_R8_SRGB) == VK_FORMAT_R8_SRGB && is_srgb(VK_FORMAT_R8_SRGB), "R8 sRGB has its one-way rule elsewhere");
}

// The runtime's own table, read from its source: each ASTC format under Metal's number for it.
void table() {
    std::string path = __FILE__;
    path.erase(path.rfind("tests/test_metal_logic"));
    path += "runtime/graphics/metal/metal_runtime_pixel_formats.inl";
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return check(false, "metal_runtime_pixel_formats.inl can be read");
    std::string text;
    char buf[4096];
    for (size_t got; (got = std::fread(buf, 1, sizeof(buf), f)) > 0;) text.append(buf, got);
    std::fclose(f);
    // MTLPixelFormat.h: 186 + i sRGB, 204 + i LDR, 222 + i HDR; no format has the number of i = 5.
    constexpr int kAt[14] = {0, 1, 2, 3, 4, 6, 7, 8, 9, 10, 11, 12, 13, 14};
    bool all = true;
    for (int i = 0; i < 14; ++i) {
        for (const auto& [base, vk, name] : {std::tuple{186, "SRGB", "sRGB"}, std::tuple{204, "UNORM", "LDR"}, std::tuple{222, "SFLOAT", "HDR"}}) {
            char want[128];
            std::snprintf(want, sizeof(want), "{%d, VK_FORMAT_ASTC_%ux%u_%s_BLOCK, \"ASTC_%ux%u_%s\"},", base + kAt[i], kNamed[i].w,
                          kNamed[i].h, vk, kNamed[i].w, kNamed[i].h, name);
            if (text.find(want) == std::string::npos) {
                std::printf("     missing: %s\n", want);
                all = false;
            }
        }
    }
    check(all, "the table of the runtime has all 42 ASTC formats under Metal's numbers");
}
}  // namespace

int main() {
    astc();
    rows();
    pairs();
    table();
    std::printf(g_failed ? "%d FAILED\n" : "all passed\n", g_failed);
    return g_failed ? 1 : 0;
}
