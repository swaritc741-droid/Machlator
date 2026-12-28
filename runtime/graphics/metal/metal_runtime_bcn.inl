// Part of metal_runtime.cpp: BC textures on GPUs whose driver has no textureCompressionBC (Mali; docs/workarounds.md).
// Included there, inside namespace machlator::gfx::metal, after the MTLPixelFormat table: one translation unit, so
// everything defined above it is visible here.
//
// The game's textures are BC1-BC7 / BC6H (Apple GPUs and every desktop GPU sample them natively). Where the driver
// cannot, each BC format is created as an uncompressed format of the same channels (bcn::decoded_format, used by
// mtl_pixel_format_to_vk) and every upload is decoded on the GPU first (shaders/bcn_decode.comp): the BC blocks are
// read from the game's buffer (blit copyFromBuffer:toTexture:) or from a staging buffer (replaceRegion), the texels
// are written into a temporary buffer and copied into the image as before. Nothing here runs when the driver has BC:
// emulated() is false on every Adreno unless MACHLATOR_BC_DECODE=1 (Debug > Runtime switches) forces it: a look at the
// pictures of this path on a phone that has BC. Costs: decoded textures take 2-8 times the memory of the BC data, and every
// upload one dispatch plus one barrier pair. Where the driver samples ASTC 4x4 (every Mali), BC1 / BC2 / BC3 / BC7 are
// re-encoded to ASTC 4x4 by the same dispatch instead of being stored as RGBA8 (2026-12-09, a Mali-G720 log: 580 MiB
// of BC data had become 2073 MiB of texels): the BC size again (BC1: twice), and a quarter of the bandwidth of every
// sample. Re-encoding loses a little (shaders/astc_encode.glsl; on photos 45-61 dB PSNR against the BC decode).
// BC4, BC5 and unsigned BC6H likewise become EAC R11, EAC RG11 and ASTC 4x4 HDR (2026-12-27, shaders/bcn_small.glsl), one block
// for one block: as texels they took 2, 2 and 8 times their size, and 126 of the 1136 MiB of Resident Evil Village's textures on
// a Mali-G720 were 16 pictures in BC6H. Signed BC6H stays RGBA16F: ASTC HDR has no numbers below zero.
namespace bcn {

constexpr uint32_t kDecodeSpv[] = {
#include "shaders/bcn_decode.spv.inc"
};
constexpr uint32_t kSmallSpv[] = {
#include "shaders/bcn_small.spv.inc"
};

// What a BC MTLPixelFormat becomes: shader mode (bcn_decode.comp kMode*), BC block size, decoded texel size, format.
// out_block: the bytes of the block written for each BC block instead of texels (ASTC 4x4, EAC), 0 = texels.
// small: by the second shader (bcn_small.glsl) instead of bcn_decode.comp's own.
struct Kind {
    uint32_t mode = 0;
    uint32_t block_bytes = 0;
    uint32_t texel_bytes = 0;
    VkFormat decoded = VK_FORMAT_UNDEFINED;
    uint32_t out_block = 0;
    bool small = false;
};

constexpr uint32_t kAstcOut = 0x100;  // bcn_decode.comp kAstcOut
// The RGBA8 BC formats are stored as ASTC 4x4 where the driver samples it (decided in emulated()): 1 byte a texel
// instead of 4, the size of BC2 / BC3 / BC7 and twice that of BC1 (shaders/astc_encode.glsl re-encodes each block).
std::atomic<bool> g_astc{false};
// BC4 and BC5 as EAC, unsigned BC6H as ASTC 4x4 HDR (decided there too).
std::atomic<bool> g_eac{false}, g_hdr{false};

bool kind_of_raw(uint64_t mtl_fmt, Kind& k);
bool kind_of(uint64_t mtl_fmt, Kind& k) {
    if (!kind_of_raw(mtl_fmt, k)) return false;
    if (k.texel_bytes == 4 && g_astc.load(std::memory_order_relaxed)) {
        const bool srgb = k.decoded == VK_FORMAT_R8G8B8A8_SRGB;
        k.decoded = srgb ? VK_FORMAT_ASTC_4x4_SRGB_BLOCK : VK_FORMAT_ASTC_4x4_UNORM_BLOCK;
        k.out_block = 16;
    } else if (mtl_fmt >= 140 && mtl_fmt <= 143 && g_eac.load(std::memory_order_relaxed)) {
        constexpr VkFormat kEac[] = {VK_FORMAT_EAC_R11_UNORM_BLOCK, VK_FORMAT_EAC_R11_SNORM_BLOCK, VK_FORMAT_EAC_R11G11_UNORM_BLOCK,
                                     VK_FORMAT_EAC_R11G11_SNORM_BLOCK};
        k.decoded = kEac[mtl_fmt - 140];
        k.out_block = k.block_bytes;
        k.small = true;
    } else if (mtl_fmt == 151 && g_hdr.load(std::memory_order_relaxed)) {
        k.decoded = VK_FORMAT_ASTC_4x4_SFLOAT_BLOCK;
        k.out_block = 16;
        k.small = true;
    }
    return true;
}

bool kind_of_raw(uint64_t mtl_fmt, Kind& k) {
    switch (mtl_fmt) {
        case 130: k = {1, 8, 4, VK_FORMAT_R8G8B8A8_UNORM}; return true;    // BC1_RGBA
        case 131: k = {1, 8, 4, VK_FORMAT_R8G8B8A8_SRGB}; return true;     // BC1_RGBA_sRGB
        case 132: k = {2, 16, 4, VK_FORMAT_R8G8B8A8_UNORM}; return true;   // BC2_RGBA
        case 133: k = {2, 16, 4, VK_FORMAT_R8G8B8A8_SRGB}; return true;    // BC2_RGBA_sRGB
        case 134: k = {3, 16, 4, VK_FORMAT_R8G8B8A8_UNORM}; return true;   // BC3_RGBA
        case 135: k = {3, 16, 4, VK_FORMAT_R8G8B8A8_SRGB}; return true;    // BC3_RGBA_sRGB
        case 140: k = {4, 8, 1, VK_FORMAT_R8_UNORM}; return true;          // BC4_RUnorm
        case 141: k = {5, 8, 1, VK_FORMAT_R8_SNORM}; return true;          // BC4_RSnorm
        case 142: k = {6, 16, 2, VK_FORMAT_R8G8_UNORM}; return true;       // BC5_RGUnorm
        case 143: k = {7, 16, 2, VK_FORMAT_R8G8_SNORM}; return true;       // BC5_RGSnorm
        case 150: k = {9, 16, 8, VK_FORMAT_R16G16B16A16_SFLOAT}; return true;  // BC6H_RGBFloat (signed)
        case 151: k = {8, 16, 8, VK_FORMAT_R16G16B16A16_SFLOAT}; return true;  // BC6H_RGBUfloat
        case 152: k = {10, 16, 4, VK_FORMAT_R8G8B8A8_UNORM}; return true;  // BC7_RGBAUnorm
        case 153: k = {10, 16, 4, VK_FORMAT_R8G8B8A8_SRGB}; return true;   // BC7_RGBAUnorm_sRGB
        default: return false;
    }
}

std::atomic<bool> g_force{false};  // launcher A/B: decode even though the driver has BC (MetalDebugOptions)
std::atomic<int> g_state{-1};      // -1 not decided yet, 0 the driver samples BC, 1 decoded on the GPU
std::mutex g_mtx;                  // decision and pipeline
VkDevice g_dev = VK_NULL_HANDLE;
VkPipeline g_pipes[2] = {};  // bcn_decode.comp, bcn_small.glsl
bool g_pipe_failed[2] = {};
char g_small_mark[512] = {};  // there while the driver compiles bcn_small.glsl: see small_formats

void set_force(bool on) {
    const bool was = g_force.exchange(on, std::memory_order_relaxed);
    if (was != on && g_state.load(std::memory_order_relaxed) >= 0) {
        MLR_LOGW(kTag, "BC textures: A/B decode switch changed to %s after the first texture: applies on the next start",
                 on ? "on" : "off");
    }
}
std::atomic<uint64_t> g_stat_blits{0}, g_stat_replace{0}, g_stat_bytes_in{0}, g_stat_bytes_out{0}, g_stat_skipped{0};

// The memory of a 1024x1024 BC1 texture with one level, by what the driver asks for it; the blocks are 512 KiB. 0: unknown.
constexpr uint64_t kProbeBlocks = 512 * 1024;
uint64_t probe_bytes() {
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    ici.extent = {1024, 1024, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkImage img = VK_NULL_HANDLE;
    if (vkCreateImage(g_vk->device(), &ici, nullptr, &img) != VK_SUCCESS) return 0;
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(g_vk->device(), img, &req);
    vkDestroyImage(g_vk->device(), img, nullptr);
    return req.size;
}

// Which of the small formats this driver samples as the texture images need it. MACHLATOR_BC_SMALL=0: none (BC4, BC5 and BC6H are
// stored as texels, as up to 0.6.40). None either when the driver ended the game while it compiled the shader in an earlier run.
void small_formats(const VkPhysicalDeviceFeatures& f, VkFormatFeatureFlags need) {
    if (const char* v = std::getenv("MACHLATOR_BC_SMALL"); v && std::strcmp(v, "0") == 0) {
        MLR_LOGI(kTag, "BC textures: BC4, BC5 and BC6H stay texels (MACHLATOR_BC_SMALL=0)");
        return;
    }
    VkPhysicalDeviceProperties p{};
    vkGetPhysicalDeviceProperties(g_vk->physical_device(), &p);
    if (!g_debug_opts.pso_library_dir.empty()) {
        std::snprintf(g_small_mark, sizeof(g_small_mark), "%s/bcn_small_%x_%x", g_debug_opts.pso_library_dir.c_str(), p.vendorID,
                      p.driverVersion);
        if (::access(g_small_mark, F_OK) == 0) {
            MLR_LOGW(kTag, "BC textures: BC4, BC5 and BC6H stay texels, an earlier run ended while the driver compiled the shader for "
                     "them (%s)", g_small_mark);
            return;
        }
    }
    const auto has = [&](std::initializer_list<VkFormat> formats) {
        return std::all_of(formats.begin(), formats.end(), [&](VkFormat vf) { return (vk_format_features(vf) & need) == need; });
    };
    g_eac.store(f.textureCompressionETC2 == VK_TRUE && has({VK_FORMAT_EAC_R11_UNORM_BLOCK, VK_FORMAT_EAC_R11_SNORM_BLOCK,
                                                           VK_FORMAT_EAC_R11G11_UNORM_BLOCK, VK_FORMAT_EAC_R11G11_SNORM_BLOCK}),
                std::memory_order_relaxed);
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    if (p.apiVersion >= VK_API_VERSION_1_3) {
        VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f13};
        vkGetPhysicalDeviceFeatures2(g_vk->physical_device(), &f2);
    }
    g_hdr.store(f13.textureCompressionASTC_HDR == VK_TRUE && has({VK_FORMAT_ASTC_4x4_SFLOAT_BLOCK}), std::memory_order_relaxed);
}

// Decided once, on the first question after the Vulkan device exists (the first texture): the driver's BC feature
// and the format features of every BC format the game uses (SAMPLED + TRANSFER_DST).
// A driver can also offer BC on a GPU that has none, and unpack the blocks itself: PanVK builds for Android do so on Mali.
// Its textures then take the memory of their texels. Resident Evil Village on a Mali-G720 (logs of 2026-12-25): 1549 MiB in
// 1908 textures with such a driver, 1136 MiB in 1967 with Arm's driver and the ASTC blocks made here, on an 8 GB phone
// that had 1.3 GB of the game swapped out. Where ASTC can be used, such a driver is treated as one without BC.
bool emulated() {
    const int s = g_state.load(std::memory_order_acquire);
    if (s >= 0) return s == 1;
    if (!g_vk || g_vk->device() == VK_NULL_HANDLE) return false;
    std::lock_guard lock(g_mtx);
    if (g_state.load(std::memory_order_relaxed) >= 0) return g_state.load(std::memory_order_relaxed) == 1;
    VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    vkGetPhysicalDeviceFeatures2(g_vk->physical_device(), &f2);
    const VkPhysicalDeviceFeatures& f = f2.features;
    std::string missing;
    constexpr uint64_t kBcIds[] = {130, 131, 132, 133, 134, 135, 140, 141, 142, 143, 150, 151, 152, 153};
    for (uint64_t id : kBcIds) {
        const VkFormat vf = find_mtl_format(id)->vk;  // the BC VkFormat of the table (not the decoded one)
        const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        if ((vk_format_features(vf) & need) != need) {
            missing += missing.empty() ? "" : ",";
            missing += mtl_pixel_format_name(id);
        }
    }
    const VkFormatFeatureFlags need_astc = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT |
                                           VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
                                           VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    const bool has_astc = f.textureCompressionASTC_LDR == VK_TRUE &&
                          (vk_format_features(VK_FORMAT_ASTC_4x4_UNORM_BLOCK) & need_astc) == need_astc &&
                          (vk_format_features(VK_FORMAT_ASTC_4x4_SRGB_BLOCK) & need_astc) == need_astc;
    const bool offered = f.textureCompressionBC == VK_TRUE && missing.empty();
    const uint64_t probed = offered && !g_vk->gpu().adreno() ? probe_bytes() : 0;  // every Adreno has BC
    const bool unpacked = probed >= 2 * kProbeBlocks && has_astc && g_vk->supports_bda();
    const bool native = offered && !unpacked;
    const char* const asked = std::getenv("MACHLATOR_BC_DECODE");
    const bool force = g_force.load(std::memory_order_relaxed) || (asked && std::strcmp(asked, "1") == 0);
    bool decode = !native || force;
    if (decode && !g_vk->supports_bda()) {
        MLR_LOGE(kTag, "BC textures: the driver cannot sample them and has no buffer device address, which the GPU "
                 "decoder needs: BC textures stay BC and will not work");
        decode = false;
    }
    // ASTC 4x4 for the RGBA8 BC formats: needs everything the texture images ask of their format.
    bool astc = false;
    if (decode) {
        astc = has_astc;
        g_astc.store(astc, std::memory_order_relaxed);
        small_formats(f, need_astc);
    }
    if (probed != 0) {
        MLR_LOGI(kTag, "BC textures: this driver gives a 1024x1024 BC1 texture %llu KiB, its blocks are %llu KiB",
                 static_cast<unsigned long long>(probed >> 10), static_cast<unsigned long long>(kProbeBlocks >> 10));
    }
    if (!decode) {
        MLR_LOGI(kTag, "BC textures: sampled natively by the driver (textureCompressionBC)");
    } else {
        MLR_LOGW(kTag, "BC textures: DECODED ON THE GPU (%s): BC1/2/3/7 -> %s, BC4 and BC5 -> %s, BC6H -> %s; "
                 "every upload runs a decode dispatch",
                 force && native ? "MACHLATOR_BC_DECODE=1, a test; the driver has BC"
                 : unpacked ? "the driver unpacks them itself, into several times the memory"
                 : f.textureCompressionBC != VK_TRUE
                     ? "the driver has no textureCompressionBC"
                     : ("formats without SAMPLED/TRANSFER_DST: " + missing).c_str(),
                 astc ? "ASTC 4x4 (re-encoded on the GPU: 1 byte a texel, as BC2/3/7)"
                      : "RGBA8 (4 bytes a texel: the driver has no usable ASTC 4x4)",
                 g_eac.load(std::memory_order_relaxed) ? "EAC (their own size)" : "R8 and RG8 (twice their size)",
                 g_hdr.load(std::memory_order_relaxed) ? "ASTC 4x4 HDR (its own size)" : "RGBA16F (8 times its size)");
    }
    // What else a non-Adreno GPU (Mali) lacks that the port relies on: one line, so a friend's first log says it.
    {
        VkPhysicalDeviceProperties p{};
        vkGetPhysicalDeviceProperties(g_vk->physical_device(), &p);
        const uint32_t wave = g_vk->translated_subgroup_size();
        const bool wave_ok = wave == 64;
        const bool arm = g_vk->gpu().mali();
        if (!wave_ok || !native || arm) {
            MLR_LOGW(kTag, "GPU compatibility (%s, vendor 0x%x): BC textures %s; subgroup size seen by translated "
                     "shaders %u (%s); %s", p.deviceName, p.vendorID, native ? "native" : "DECODED",
                     wave, wave_ok ? "as the translator assumes" : "the translator assumes 64: subgroup operations of "
                     "the game's shaders may give wrong results", arm ? "ARM Mali: basic support, tested by players only" : "");
        } else {
            MLR_LOGI(kTag, "GPU compatibility: BC textures native, subgroup size 64 as the translator assumes");
        }
    }
    g_state.store(decode ? 1 : 0, std::memory_order_release);
    return decode;
}

// VkFormat the image of a BC MTLPixelFormat is created in: the decoded format when emulated, else `vk`.
VkFormat decoded_format(uint64_t mtl_fmt, VkFormat vk) {
    if (mtl_fmt < 130 || mtl_fmt > 153) return vk;  // cheap test first: called for every format lookup
    Kind k;
    return emulated() && kind_of(mtl_fmt, k) ? k.decoded : vk;  // emulated() first: it decides g_astc
}

// A 3D texture's format, `vk` being decoded_format's answer: ASTC and EAC blocks are for flat images, a driver need not take them
// for volumes. Where it does not, the texture is stored as texels.
VkFormat volume_format(uint64_t mtl_fmt, VkFormat vk) {
    if (mtl_fmt < 130 || mtl_fmt > 153) return vk;
    Kind k, texels;
    if (!emulated() || !kind_of(mtl_fmt, k) || !k.out_block || !kind_of_raw(mtl_fmt, texels)) return vk;
    static std::atomic<uint8_t> s_takes[24]{};  // by pixel format: 0 not asked yet, 1 yes, 2 no
    std::atomic<uint8_t>& takes = s_takes[mtl_fmt - 130];
    if (takes.load(std::memory_order_relaxed) == 0) {
        VkImageFormatProperties ifp{};
        const bool ok = vkGetPhysicalDeviceImageFormatProperties(
                            g_vk->physical_device(), k.decoded, VK_IMAGE_TYPE_3D, VK_IMAGE_TILING_OPTIMAL,
                            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, 0, &ifp) == VK_SUCCESS;
        if (takes.exchange(ok ? 1 : 2, std::memory_order_relaxed) == 0) {
            MLR_LOGI(kTag, "BC textures: %s volumes are stored as %s", mtl_pixel_format_name(mtl_fmt),
                     ok ? "blocks, like flat ones" : "texels, the driver takes no such blocks in 3D");
        }
    }
    return takes.load(std::memory_order_relaxed) == 1 ? vk : texels.decoded;
}
// The format of a view onto an image of format `image`: a volume's may be the one volume_format gave it.
VkFormat view_format(uint64_t mtl_fmt, VkFormat vk, VkFormat image) {
    if (mtl_fmt < 130 || mtl_fmt > 153 || vk == image) return vk;
    Kind texels;
    return emulated() && kind_of_raw(mtl_fmt, texels) && srgb_to_unorm(texels.decoded) == srgb_to_unorm(image) ? texels.decoded : vk;
}

// The texture's uploads go through the decoder (its MTLPixelFormat is BC and BC is emulated).
bool upload_kind(const MlrMTLTexture* t, Kind& k) {
    if (!t || t->mtl_pixel_format < 130 || t->mtl_pixel_format > 153 || !emulated() || !kind_of(t->mtl_pixel_format, k)) return false;
    return t->vk_img.format == k.decoded || (kind_of_raw(t->mtl_pixel_format, k) && t->vk_img.format == k.decoded);
}

// Compute pipeline of the kind's shader on the shared pipeline layout (push range VK_SHADER_STAGE_ALL, 168 bytes; the
// shaders use the first 48, descriptor sets are not touched).
VkPipeline pipeline(const Kind& k) {
    std::lock_guard lock(g_mtx);
    const VkDevice dev = g_vk->device();
    if (g_dev != dev) {
        g_dev = dev;
        for (VkPipeline& p : g_pipes) p = VK_NULL_HANDLE;
        for (bool& f : g_pipe_failed) f = false;
    }
    VkPipeline& pipe = g_pipes[k.small];
    bool& failed = g_pipe_failed[k.small];
    if (pipe != VK_NULL_HANDLE || failed) return pipe;
    failed = true;  // until created
    if (g_shared_pipeline_layout == VK_NULL_HANDLE) {
        MLR_LOGE(kTag, "BC decode: no shared pipeline layout yet");
        failed = false;  // try again on the next upload
        return VK_NULL_HANDLE;
    }
    const char* const name = k.small ? "bcn_small.glsl" : "bcn_decode.comp";
    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smci.codeSize = k.small ? sizeof(kSmallSpv) : sizeof(kDecodeSpv);
    smci.pCode = k.small ? kSmallSpv : kDecodeSpv;
    VkShaderModule mod = VK_NULL_HANDLE;
    if (vkCreateShaderModule(dev, &smci, nullptr, &mod) != VK_SUCCESS) {
        MLR_LOGE(kTag, "BC decode: vkCreateShaderModule failed: BC textures stay empty");
        return VK_NULL_HANDLE;
    }
    VkComputePipelineCreateInfo cpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = mod;
    cpci.stage.pName = "main";
    cpci.layout = g_shared_pipeline_layout;
    if (k.small && g_small_mark[0]) {
        if (const int fd = ::open(g_small_mark, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644); fd >= 0) ::close(fd);
    }
    const int64_t t0 = mono_now_ns();
    const VkResult r = vkCreateComputePipelines(dev, g_vk->pipeline_cache(), 1, &cpci, nullptr, &pipe);
    vkDestroyShaderModule(dev, mod, nullptr);
    if (r != VK_SUCCESS) {  // the mark stays: the next run stores texels
        pipe = VK_NULL_HANDLE;
        MLR_LOGE(kTag, "BC decode: vkCreateComputePipelines failed (%d) for %s: its textures stay empty%s", static_cast<int>(r), name,
                 k.small && g_small_mark[0] ? " in this run, the next one stores them as texels" : "");
        return VK_NULL_HANDLE;
    }
    if (k.small && g_small_mark[0]) ::unlink(g_small_mark);
    failed = false;
    MLR_LOGI(kTag, "BC decode: pipeline ready (shaders/%s, %zu bytes of SPIR-V, %.0f ms)", name, smci.codeSize,
             static_cast<double>(mono_now_ns() - t0) / 1e6);
    return pipe;
}

// One decode: geometry of the region in blocks and both buffers' pitches.
struct Job {
    uint64_t src_addr = 0, dst_addr = 0;
    uint32_t src_row = 0, src_slice = 0, dst_row = 0, dst_slice = 0;
    uint32_t blocks_x = 0, blocks_y = 0, depth = 1;
    uint32_t mode = 0;
};

struct Push {
    uint64_t src, dst;
    uint32_t src_row, src_slice, dst_row, dst_slice, blocks_x, blocks_y, mode, pad;
};
static_assert(sizeof(Push) == 48, "push block must match bcn_decode.comp");
static_assert(sizeof(Push) <= sizeof(PushConstantsData), "inside the shared push range");

// Fills `j` for a region of `w` x `h` x `depth` texels whose BC data starts at `src_addr` with the given pitches
// (0 = packed). Returns the decoded buffer's size, 0 when the region cannot be decoded (logged).
uint64_t plan(const Kind& k, uint64_t src_addr, uint64_t bpr, uint64_t bpi, uint64_t w, uint64_t h, uint32_t depth,
              Job& j, uint64_t& src_bytes) {
    j.blocks_x = static_cast<uint32_t>((w + 3) / 4);
    j.blocks_y = static_cast<uint32_t>((h + 3) / 4);
    j.depth = std::max(1u, depth);
    const uint64_t row = bpr ? bpr : uint64_t(j.blocks_x) * k.block_bytes;
    const uint64_t slice = bpi ? bpi : row * j.blocks_y;
    src_bytes = slice * (j.depth - 1) + row * (j.blocks_y - 1) + uint64_t(j.blocks_x) * k.block_bytes;
    if ((src_addr & 3) || (row & 3) || (slice & 3) || row > UINT32_MAX || slice > UINT32_MAX ||
        row < uint64_t(j.blocks_x) * k.block_bytes) {
        g_stat_skipped.fetch_add(1, std::memory_order_relaxed);
        static std::atomic<uint32_t> s_warn{0};
        if (s_warn.fetch_add(1, std::memory_order_relaxed) < 10) {
            MLR_LOGW(kTag, "BC decode: region %llux%llux%u skipped: source 0x%llx / row %llu / slice %llu not 4-byte "
                     "aligned or too short", static_cast<unsigned long long>(w), static_cast<unsigned long long>(h),
                     j.depth, static_cast<unsigned long long>(src_addr), static_cast<unsigned long long>(row),
                     static_cast<unsigned long long>(slice));
        }
        return 0;
    }
    j.src_addr = src_addr;
    j.src_row = static_cast<uint32_t>(row);
    j.src_slice = static_cast<uint32_t>(slice);
    if (k.out_block) {  // one ASTC or EAC block per BC block: dst_row = bytes between block rows
        j.dst_row = j.blocks_x * k.out_block;
        j.dst_slice = j.dst_row * j.blocks_y;
        j.mode = k.small ? k.mode : k.mode | kAstcOut;
    } else {
        j.dst_row = j.blocks_x * 4u * k.texel_bytes;
        j.dst_slice = j.dst_row * j.blocks_y * 4u;
        j.mode = k.mode;
    }
    return uint64_t(j.dst_slice) * j.depth;
}

// Records the decode into `cmd`: earlier writes -> the shader's reads, the dispatch, its writes -> transfer reads.
void record(VkCommandBuffer cmd, VkPipeline pipe, const Job& j) {
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0,
                         nullptr, 0, nullptr);
    const Push pc{j.src_addr, j.dst_addr, j.src_row, j.src_slice, j.dst_row, j.dst_slice, j.blocks_x, j.blocks_y,
                  j.mode, 0};
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    vkCmdPushConstants(cmd, g_shared_pipeline_layout, VK_SHADER_STAGE_ALL, 0, sizeof(pc), &pc);
    vkCmdDispatch(cmd, (j.blocks_x + 7) / 8, (j.blocks_y + 7) / 8, j.depth);
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0,
                         nullptr, 0, nullptr);
}

void note(const char* path, const Kind& k, const Job& j, uint64_t in_bytes, uint64_t out_bytes, uint64_t n) {
    g_stat_bytes_in.fetch_add(in_bytes, std::memory_order_relaxed);
    g_stat_bytes_out.fetch_add(out_bytes, std::memory_order_relaxed);
    if (n <= 5 || (n & (n - 1)) == 0) {
        MLR_LOGI(kTag, "BC decode #%llu (%s): mode %u%s, %ux%u blocks x %u, %llu -> %llu bytes (totals: %llu blits, %llu "
                 "replaceRegion, %llu MiB -> %llu MiB, %llu skipped)", static_cast<unsigned long long>(n), path,
                 k.mode, !k.out_block ? "" : !k.small ? " -> ASTC 4x4" : k.mode == 8 ? " -> ASTC 4x4 HDR" : " -> EAC", j.blocks_x,
                 j.blocks_y, j.depth,
                 static_cast<unsigned long long>(in_bytes),
                 static_cast<unsigned long long>(out_bytes),
                 static_cast<unsigned long long>(g_stat_blits.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_stat_replace.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_stat_bytes_in.load(std::memory_order_relaxed) >> 20),
                 static_cast<unsigned long long>(g_stat_bytes_out.load(std::memory_order_relaxed) >> 20),
                 static_cast<unsigned long long>(g_stat_skipped.load(std::memory_order_relaxed)));
    }
}

// Readback of a decoded texture (texture -> buffer, getBytes): the game would expect BC blocks. Not done; logged.
bool refuse_readback(const MlrMTLTexture* t, const char* what) {
    Kind k;
    if (!upload_kind(t, k)) return false;
    static std::atomic<uint32_t> s_warn{0};
    if (s_warn.fetch_add(1, std::memory_order_relaxed) < 10) {
        MLR_LOGW(kTag, "%s from a BC texture (%s) that is stored decoded: skipped, the game would read BC blocks",
                 what, mtl_pixel_format_name(t->mtl_pixel_format));
    }
    return true;
}

}  // namespace bcn
