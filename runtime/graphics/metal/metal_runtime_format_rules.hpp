// Which format, sample count and way of copying a texture gets where Vulkan does not offer what Metal does. Rules only, and
// the render pass that resolves the samples of an earlier one: no state of the runtime, so tests/test_metal_logic
// (format_rules) checks the rules on a PC, and tests/test_shaders/resolve_exec.cpp the passes on the PC's Vulkan driver.
#pragma once

#include <vulkan/vulkan.h>

#include <cstdint>

namespace machlator::gfx::metal::format_rules {

// --- A8Unorm ---
// Whether an A8Unorm texture may be an image of Vulkan's alpha format. It stays R8 where that would take something away:
// views in the other 8-bit formats (Vulkan keeps the alpha format in a class of its own), shader writes on a driver that
// cannot do them in it, a buffer's memory. `usage`: MTLTextureUsage; 0 is MTLTextureUsageUnknown, a texture for any use,
// such views among them (0x10 is PixelFormatView, 0x22 ShaderWrite and ShaderAtomic).
constexpr bool alpha_format_fits(uint64_t usage, bool over_a_buffer, bool can_store) {
    if (usage == 0 || (usage & 0x10) || over_a_buffer) return false;
    return !(usage & 0x22) || can_store;
}

// --- Vertex data ---
// Whole numbers of 8 and 16 bits that the vertex function reads as floats: Metal converts them (200 -> 200.0), and Vulkan has
// formats of their own for that. As integer formats their bits came through as they are, 200 as 2.8e-43.
constexpr VkFormat scaled_vertex_format(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R8_UINT: return VK_FORMAT_R8_USCALED;
        case VK_FORMAT_R8_SINT: return VK_FORMAT_R8_SSCALED;
        case VK_FORMAT_R8G8_UINT: return VK_FORMAT_R8G8_USCALED;
        case VK_FORMAT_R8G8_SINT: return VK_FORMAT_R8G8_SSCALED;
        case VK_FORMAT_R8G8B8_UINT: return VK_FORMAT_R8G8B8_USCALED;
        case VK_FORMAT_R8G8B8_SINT: return VK_FORMAT_R8G8B8_SSCALED;
        case VK_FORMAT_R8G8B8A8_UINT: return VK_FORMAT_R8G8B8A8_USCALED;
        case VK_FORMAT_R8G8B8A8_SINT: return VK_FORMAT_R8G8B8A8_SSCALED;
        case VK_FORMAT_R16_UINT: return VK_FORMAT_R16_USCALED;
        case VK_FORMAT_R16_SINT: return VK_FORMAT_R16_SSCALED;
        case VK_FORMAT_R16G16_UINT: return VK_FORMAT_R16G16_USCALED;
        case VK_FORMAT_R16G16_SINT: return VK_FORMAT_R16G16_SSCALED;
        case VK_FORMAT_R16G16B16_UINT: return VK_FORMAT_R16G16B16_USCALED;
        case VK_FORMAT_R16G16B16_SINT: return VK_FORMAT_R16G16B16_SSCALED;
        case VK_FORMAT_R16G16B16A16_UINT: return VK_FORMAT_R16G16B16A16_USCALED;
        case VK_FORMAT_R16G16B16A16_SINT: return VK_FORMAT_R16G16B16A16_SSCALED;
        default: return VK_FORMAT_UNDEFINED;  // Metal does not take 32 bits there either
    }
}

// --- Copies with the screen's image ---
// A swapchain image has the screen's format (RGBA8), whatever format the game's layer has: BGR10A2 or BGRA8 bits copied as
// they are gave wrong colours (Control at the screen's own size: the frozen picture behind its menus; BGRA8: red and blue
// swapped). Such a copy converts. An sRGB format would be decoded by that: those bits are copied as before, and drawables
// have textures of their own format from the next one on.
enum class ScreenCopy : uint8_t {
    kPlain,      // as between any two textures
    kConverted,  // by a blit
    kBits,       // as it is, and the next drawables get textures of their own format
};
constexpr ScreenCopy screen_copy(bool one_is_the_screens, VkFormat src, VkFormat dst, bool any_srgb, bool can_blit) {
    if (!one_is_the_screens || src == dst) return ScreenCopy::kPlain;
    return can_blit && !any_srgb ? ScreenCopy::kConverted : ScreenCopy::kBits;
}

// --- Samples of a pass ---
// Metal and Vulkan want one count for all attachments of a pass. Two are left where a format has no multisampling on this
// device (integers on some): the pass takes the larger one and goes without that attachment alone. With the first
// attachment's count an integer colour 0 cost the pass its depth and every other colour.
constexpr uint32_t pass_samples(uint32_t so_far, uint32_t attachment) { return attachment > so_far ? attachment : so_far; }

// --- Resolving depth and stencil ---
constexpr bool has_stencil(VkFormat f) {
    return f == VK_FORMAT_S8_UINT || f == VK_FORMAT_D16_UNORM_S8_UINT || f == VK_FORMAT_D24_UNORM_S8_UINT ||
           f == VK_FORMAT_D32_SFLOAT_S8_UINT;
}
constexpr VkFormat depth_part(VkFormat f) {
    switch (f) {
        case VK_FORMAT_D16_UNORM: case VK_FORMAT_D16_UNORM_S8_UINT: return VK_FORMAT_D16_UNORM;
        case VK_FORMAT_X8_D24_UNORM_PACK32: case VK_FORMAT_D24_UNORM_S8_UINT: return VK_FORMAT_X8_D24_UNORM_PACK32;
        case VK_FORMAT_D32_SFLOAT: case VK_FORMAT_D32_SFLOAT_S8_UINT: return VK_FORMAT_D32_SFLOAT;
        default: return VK_FORMAT_UNDEFINED;
    }
}
// A pass can resolve `src` into `dst`: the same depth, and a stencil in `dst` only where `src` has one too.
constexpr bool depth_formats_fit(VkFormat src, VkFormat dst) {
    return depth_part(src) != VK_FORMAT_UNDEFINED && depth_part(src) == depth_part(dst) && (!has_stencil(dst) || has_stencil(src));
}

// Only the depth is resolved, into a texture that has a stencil: that stencil has to stay as it is. Not every driver resolves
// one of the two alone (Mesa's software driver writes the stencil even when told not to), so the pass goes into an image
// aside and the depth is copied from there.
constexpr bool depth_goes_aside(VkFormat dst, bool with_stencil) { return has_stencil(dst) && !with_stencil; }

struct DepthModes {
    VkResolveModeFlagBits depth = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
    VkResolveModeFlagBits stencil = VK_RESOLVE_MODE_NONE;
};
// `filter`: MTLMultisampleDepthResolveFilter (sample 0, min, max). `with_stencil`: the game resolves the stencil into the
// same texture. Sample 0 is the one mode every driver has; one that cannot resolve depth or stencil alone resolves both.
constexpr DepthModes depth_modes(const VkPhysicalDeviceDepthStencilResolveProperties& p, VkFormat dst, uint32_t filter,
                                 bool with_stencil) {
    DepthModes m;
    if (has_stencil(dst) && (with_stencil || !(p.independentResolveNone || p.independentResolve))) {
        m.stencil = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
    }
    const VkResolveModeFlagBits asked = filter == 1   ? VK_RESOLVE_MODE_MIN_BIT
                                        : filter == 2 ? VK_RESOLVE_MODE_MAX_BIT
                                                      : VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
    const bool alone = m.stencil == VK_RESOLVE_MODE_NONE || p.independentResolve;
    if ((p.supportedDepthResolveModes & asked) && alone) m.depth = asked;
    return m;
}

// --- The pass that resolves alone ---
// It draws nothing: it loads the samples and resolves them at its end, a colour attachment or a depth one. The samples are in
// src_layout before and after it, the resolved image in dst_layout after it.
struct ResolvePass {
    VkFormat src = VK_FORMAT_UNDEFINED, dst = VK_FORMAT_UNDEFINED;  // of the attachments' views
    uint32_t samples = 4;
    VkImageLayout src_layout = VK_IMAGE_LAYOUT_GENERAL, dst_layout = VK_IMAGE_LAYOUT_GENERAL;
    DepthModes modes;  // of depth
};
inline VkResult make_resolve_pass(PFN_vkCreateRenderPass2 create, VkDevice dev, const ResolvePass& want, VkRenderPass* out) {
    const bool depth = depth_part(want.src) != VK_FORMAT_UNDEFINED;
    VkAttachmentDescription2 ads[2]{};
    for (VkAttachmentDescription2& a : ads) a.sType = VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2;
    ads[0].format = want.src;
    ads[0].samples = static_cast<VkSampleCountFlagBits>(want.samples);
    ads[0].loadOp = ads[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    ads[0].storeOp = ads[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
    ads[0].initialLayout = ads[0].finalLayout = want.src_layout;
    ads[1].format = want.dst;
    ads[1].samples = VK_SAMPLE_COUNT_1_BIT;
    ads[1].loadOp = ads[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    ads[1].storeOp = ads[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
    ads[1].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;  // all of the level is written
    ads[1].finalLayout = want.dst_layout;
    VkAttachmentReference2 refs[2]{};
    for (uint32_t i = 0; i < 2; ++i) {
        refs[i].sType = VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2;
        refs[i].attachment = i;
        refs[i].layout = depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        refs[i].aspectMask = depth ? 0 : VK_IMAGE_ASPECT_COLOR_BIT;
    }
    VkSubpassDescriptionDepthStencilResolve rs{};
    rs.sType = VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_DEPTH_STENCIL_RESOLVE;
    rs.depthResolveMode = want.modes.depth;
    rs.stencilResolveMode = want.modes.stencil;
    rs.pDepthStencilResolveAttachment = &refs[1];
    VkSubpassDescription2 sub{};
    sub.sType = VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_2;
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    if (depth) {
        sub.pNext = &rs;
        sub.pDepthStencilAttachment = &refs[0];
    } else {
        sub.colorAttachmentCount = 1;
        sub.pColorAttachments = &refs[0];
        sub.pResolveAttachments = &refs[1];
    }
    // The resolve itself counts as colour attachment output (Vulkan, "Render Pass Multisample Resolve Operations").
    constexpr VkPipelineStageFlags kStages = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
                                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    constexpr VkAccessFlags kOwn = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                   VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    VkSubpassDependency2 deps[2]{};
    deps[0].sType = deps[1].sType = VK_STRUCTURE_TYPE_SUBPASS_DEPENDENCY_2;
    deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    deps[0].srcStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    deps[0].srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    deps[0].dstStageMask = kStages;
    deps[0].dstAccessMask = kOwn;
    deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    deps[1].srcStageMask = kStages;
    deps[1].srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    deps[1].dstStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    deps[1].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    VkRenderPassCreateInfo2 ci{};
    ci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2;
    ci.attachmentCount = 2;
    ci.pAttachments = ads;
    ci.subpassCount = 1;
    ci.pSubpasses = &sub;
    ci.dependencyCount = 2;
    ci.pDependencies = deps;
    return create(dev, &ci, nullptr, out);
}

}  // namespace machlator::gfx::metal::format_rules
