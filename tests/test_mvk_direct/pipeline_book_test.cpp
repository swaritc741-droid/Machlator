// The pipelines a game made, written down and built again (runtime/graphics/mvk/pipeline_book.cpp).
//
// Against a made-up driver, which describes everything it is given in words of its own: what it gets from the book must be
// what the game gave, for hundreds of random pipelines. Then on this PC's GPU, with and without folded descriptor sets: after
// a rebuild into an empty VkPipelineCache the driver must find every pipeline of the game there.

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "../../runtime/graphics/mvk/pipeline_book.hpp"
#include "../../runtime/graphics/mvk/set_fold.hpp"
#include "gpu.hpp"

namespace book = machlator::gfx::mvk::book;
namespace fold = machlator::gfx::mvk::fold;

namespace {

using Text = std::string;
template <typename... T>
void put(Text& o, const T&... v) { (o.append(reinterpret_cast<const char*>(&v), sizeof(v)), ...); }

std::string g_said;
void said(bool warning, const char* t) {
    if (warning) (g_said += t) += '\n';
}

std::string file(const char* name) {
    const std::string p = (std::filesystem::temp_directory_path() / (std::string("mlr_book_") + name)).string();
    std::filesystem::remove(p);
    return p;
}

// --- the made-up driver ---

// Pointers Vulkan ignores have small numbers in the game below: reading one is a crash.
bool there(const void* p) { return reinterpret_cast<uintptr_t>(p) > 0xFFFF; }
template <typename T>
const T* nowhere() { return reinterpret_cast<const T*>(uintptr_t{0x40}); }

struct Driver {
    std::mutex m;
    std::unordered_map<uint64_t, Text> alive;
    std::vector<uint64_t> freed;  // used again, the newest first
    std::vector<Text> pipelines;
    std::set<uint64_t> shaders;
    uint64_t last = 0x100;
    size_t wrong = 0, most_shaders = 0;

    uint64_t add(Text t, bool shader = false) {
        std::lock_guard lock(m);
        uint64_t h = ++last;
        if (!freed.empty()) {
            h = freed.back();
            freed.pop_back();
        }
        alive[h] = std::move(t);
        if (shader) shaders.insert(h);
        most_shaders = std::max(most_shaders, shaders.size());
        return h;
    }
    void remove(uint64_t h) {
        std::lock_guard lock(m);
        wrong += alive.erase(h) != 1;
        shaders.erase(h);
        freed.push_back(h);
    }
    Text use(uint64_t h) {
        if (h == 0) return "none";
        std::lock_guard lock(m);
        const auto it = alive.find(h);
        if (it != alive.end()) return it->second;
        ++wrong;
        return "?";
    }
};
Driver* g_driver = nullptr;
template <typename H>
Text use(H h) { return g_driver->use((uint64_t)h); }

void chain(Text& o, const void* p) {
    for (auto* n = static_cast<const VkBaseInStructure*>(p); n; n = n->pNext) {
        switch (n->sType) {
            case VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO:
            case VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO: continue;
            default: break;
        }
        put(o, n->sType);
        switch (n->sType) {
            case VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO: {
                const auto& x = *reinterpret_cast<const VkPipelineRenderingCreateInfo*>(n);
                put(o, x.viewMask, x.colorAttachmentCount, x.depthAttachmentFormat, x.stencilAttachmentFormat);
                for (uint32_t i = 0; i < x.colorAttachmentCount; ++i) put(o, x.pColorAttachmentFormats[i]);
                break;
            }
            case VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT: {
                const auto& x = *reinterpret_cast<const VkPipelineVertexInputDivisorStateCreateInfoEXT*>(n);
                for (uint32_t i = 0; i < x.vertexBindingDivisorCount; ++i) {
                    put(o, x.pVertexBindingDivisors[i].binding, x.pVertexBindingDivisors[i].divisor);
                }
                break;
            }
            case VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO: {
                const auto& x = *reinterpret_cast<const VkDescriptorSetLayoutBindingFlagsCreateInfo*>(n);
                put(o, x.bindingCount);
                for (uint32_t i = 0; i < x.bindingCount; ++i) put(o, x.pBindingFlags[i]);
                break;
            }
            case VK_STRUCTURE_TYPE_RENDER_PASS_MULTIVIEW_CREATE_INFO: {
                const auto& x = *reinterpret_cast<const VkRenderPassMultiviewCreateInfo*>(n);
                put(o, x.subpassCount, x.dependencyCount, x.correlationMaskCount);
                for (uint32_t i = 0; i < x.subpassCount; ++i) put(o, x.pViewMasks[i]);
                for (uint32_t i = 0; i < x.correlationMaskCount; ++i) put(o, x.pCorrelationMasks[i]);
                break;
            }
            case VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO:
                put(o, reinterpret_cast<const VkPipelineShaderStageRequiredSubgroupSizeCreateInfo*>(n)->requiredSubgroupSize);
                break;
            case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_LINE_STATE_CREATE_INFO_EXT: {
                const auto& x = *reinterpret_cast<const VkPipelineRasterizationLineStateCreateInfoEXT*>(n);
                put(o, x.lineRasterizationMode, x.stippledLineEnable, x.lineStippleFactor, x.lineStipplePattern);
                break;
            }
            case VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO:
                put(o, reinterpret_cast<const VkSamplerReductionModeCreateInfo*>(n)->reductionMode);
                break;
            default: o += "unknown"; break;
        }
    }
    o += ";";
}

Text text(const VkShaderModuleCreateInfo& c) {
    Text o = "shader";
    put(o, c.flags, c.codeSize);
    o.append(reinterpret_cast<const char*>(c.pCode), c.codeSize);
    chain(o, c.pNext);
    return o;
}
Text text(const VkSamplerCreateInfo& c) {
    Text o = "sampler";
    put(o, c.flags, c.magFilter, c.minFilter, c.mipmapMode, c.addressModeU, c.addressModeV, c.addressModeW, c.mipLodBias,
        c.anisotropyEnable, c.maxAnisotropy, c.compareEnable, c.compareOp, c.minLod, c.maxLod, c.borderColor,
        c.unnormalizedCoordinates);
    chain(o, c.pNext);
    return o;
}
Text text(const VkDescriptorSetLayoutCreateInfo& c) {
    Text o = "set";
    put(o, c.flags, c.bindingCount);
    for (uint32_t i = 0; i < c.bindingCount; ++i) {
        const auto& b = c.pBindings[i];
        put(o, b.binding, b.descriptorType, b.descriptorCount, b.stageFlags);
        for (uint32_t k = 0; there(b.pImmutableSamplers) && k < b.descriptorCount; ++k) o += use(b.pImmutableSamplers[k]);
    }
    chain(o, c.pNext);
    return o;
}
Text text(const VkPipelineLayoutCreateInfo& c) {
    Text o = "layout";
    put(o, c.flags, c.setLayoutCount, c.pushConstantRangeCount);
    for (uint32_t i = 0; i < c.setLayoutCount; ++i) o += use(c.pSetLayouts[i]);
    for (uint32_t i = 0; i < c.pushConstantRangeCount; ++i) {
        put(o, c.pPushConstantRanges[i].stageFlags, c.pPushConstantRanges[i].offset, c.pPushConstantRanges[i].size);
    }
    chain(o, c.pNext);
    return o;
}
Text text(const VkRenderPassCreateInfo& c) {
    Text o = "pass";
    put(o, c.flags, c.attachmentCount, c.subpassCount, c.dependencyCount);
    for (uint32_t i = 0; i < c.attachmentCount; ++i) {
        const auto& a = c.pAttachments[i];
        put(o, a.flags, a.format, a.samples, a.loadOp, a.storeOp, a.stencilLoadOp, a.stencilStoreOp, a.initialLayout, a.finalLayout);
    }
    for (uint32_t i = 0; i < c.subpassCount; ++i) {
        const auto& s = c.pSubpasses[i];
        put(o, s.flags, s.pipelineBindPoint, s.inputAttachmentCount, s.colorAttachmentCount, s.preserveAttachmentCount);
        auto refs = [&o](const VkAttachmentReference* r, uint32_t n) {
            o += there(r) && n ? "+" : "-";  // a list of nothing is none
            for (uint32_t k = 0; there(r) && k < n; ++k) put(o, r[k].attachment, r[k].layout);
        };
        refs(s.pInputAttachments, s.inputAttachmentCount);
        refs(s.pColorAttachments, s.colorAttachmentCount);
        refs(s.pResolveAttachments, s.colorAttachmentCount);
        refs(s.pDepthStencilAttachment, 1);
        for (uint32_t k = 0; k < s.preserveAttachmentCount; ++k) put(o, s.pPreserveAttachments[k]);
    }
    for (uint32_t i = 0; i < c.dependencyCount; ++i) {
        const auto& d = c.pDependencies[i];
        put(o, d.srcSubpass, d.dstSubpass, d.srcStageMask, d.dstStageMask, d.srcAccessMask, d.dstAccessMask, d.dependencyFlags);
    }
    chain(o, c.pNext);
    return o;
}
Text text(const VkPipelineShaderStageCreateInfo& s) {
    Text o = "stage";
    put(o, s.flags, s.stage);
    (o += s.pName) += '\0';
    Text code = use(s.module);
    for (auto* n = static_cast<const VkBaseInStructure*>(s.pNext); n && s.module == VK_NULL_HANDLE; n = n->pNext) {
        if (n->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) code = text(*reinterpret_cast<const VkShaderModuleCreateInfo*>(n));
    }
    o += code;
    if (const auto* p = s.pSpecializationInfo) {
        put(o, p->mapEntryCount, p->dataSize);
        for (uint32_t i = 0; i < p->mapEntryCount; ++i) put(o, p->pMapEntries[i].constantID, p->pMapEntries[i].offset, p->pMapEntries[i].size);
        o.append(static_cast<const char*>(p->pData), p->dataSize);
    }
    chain(o, s.pNext);
    return o;
}
constexpr VkPipelineCreateFlags kDerive = VK_PIPELINE_CREATE_DERIVATIVE_BIT;
Text text(const VkComputePipelineCreateInfo& c) {
    Text o = "compute";
    put(o, c.flags & ~kDerive);
    o += text(c.stage);
    o += use(c.layout);
    chain(o, c.pNext);
    return o;
}
Text text(const VkGraphicsPipelineCreateInfo& c) {
    Text o = "graphics";
    put(o, c.flags & ~kDerive, c.stageCount, c.subpass);
    for (uint32_t i = 0; i < c.stageCount; ++i) o += text(c.pStages[i]);
    auto with = [&o](const auto* s, auto&& each) {
        o += there(s) ? "+" : "-";
        if (!there(s)) return;
        each(*s);
        chain(o, s->pNext);
    };
    with(c.pVertexInputState, [&o](const auto& s) {
        put(o, s.flags, s.vertexBindingDescriptionCount, s.vertexAttributeDescriptionCount);
        for (uint32_t i = 0; i < s.vertexBindingDescriptionCount; ++i) {
            const auto& b = s.pVertexBindingDescriptions[i];
            put(o, b.binding, b.stride, b.inputRate);
        }
        for (uint32_t i = 0; i < s.vertexAttributeDescriptionCount; ++i) {
            const auto& a = s.pVertexAttributeDescriptions[i];
            put(o, a.location, a.binding, a.format, a.offset);
        }
    });
    with(c.pInputAssemblyState, [&o](const auto& s) { put(o, s.flags, s.topology, s.primitiveRestartEnable); });
    with(c.pTessellationState, [&o](const auto& s) { put(o, s.flags, s.patchControlPoints); });
    with(c.pViewportState, [&o](const auto& s) {
        put(o, s.flags, s.viewportCount, s.scissorCount);
        for (uint32_t i = 0; there(s.pViewports) && i < s.viewportCount; ++i) {
            const auto& v = s.pViewports[i];
            put(o, v.x, v.y, v.width, v.height, v.minDepth, v.maxDepth);
        }
        for (uint32_t i = 0; there(s.pScissors) && i < s.scissorCount; ++i) {
            const auto& r = s.pScissors[i];
            put(o, r.offset.x, r.offset.y, r.extent.width, r.extent.height);
        }
    });
    with(c.pRasterizationState, [&o](const auto& s) {
        put(o, s.flags, s.depthClampEnable, s.rasterizerDiscardEnable, s.polygonMode, s.cullMode, s.frontFace, s.depthBiasEnable,
            s.depthBiasConstantFactor, s.depthBiasClamp, s.depthBiasSlopeFactor, s.lineWidth);
    });
    with(c.pMultisampleState, [&o](const auto& s) {
        put(o, s.flags, s.rasterizationSamples, s.sampleShadingEnable, s.minSampleShading, s.alphaToCoverageEnable, s.alphaToOneEnable);
        if (s.pSampleMask) put(o, s.pSampleMask[0]);
    });
    with(c.pDepthStencilState, [&o](const auto& s) {
        put(o, s.flags, s.depthTestEnable, s.depthWriteEnable, s.depthCompareOp, s.depthBoundsTestEnable, s.stencilTestEnable,
            s.minDepthBounds, s.maxDepthBounds);
        for (const VkStencilOpState& f : {s.front, s.back}) {
            put(o, f.failOp, f.passOp, f.depthFailOp, f.compareOp, f.compareMask, f.writeMask, f.reference);
        }
    });
    with(c.pColorBlendState, [&o](const auto& s) {
        put(o, s.flags, s.logicOpEnable, s.logicOp, s.attachmentCount, s.blendConstants[0], s.blendConstants[1], s.blendConstants[2],
            s.blendConstants[3]);
        for (uint32_t i = 0; i < s.attachmentCount; ++i) {
            const auto& b = s.pAttachments[i];
            put(o, b.blendEnable, b.srcColorBlendFactor, b.dstColorBlendFactor, b.colorBlendOp, b.srcAlphaBlendFactor,
                b.dstAlphaBlendFactor, b.alphaBlendOp, b.colorWriteMask);
        }
    });
    with(c.pDynamicState, [&o](const auto& s) {
        put(o, s.flags, s.dynamicStateCount);
        for (uint32_t i = 0; i < s.dynamicStateCount; ++i) put(o, s.pDynamicStates[i]);
    });
    o += use(c.layout);
    o += use(c.renderPass);
    chain(o, c.pNext);
    return o;
}

#define DRIVER_PAIR(Object, shader)                                                                                         \
    VKAPI_ATTR VkResult VKAPI_CALL create_##Object(VkDevice, const Vk##Object##CreateInfo* ci, const VkAllocationCallbacks*, \
                                                   Vk##Object* out) {                                                       \
        *out = (Vk##Object)g_driver->add(text(*ci), shader);                                                                \
        return VK_SUCCESS;                                                                                                  \
    }                                                                                                                       \
    VKAPI_ATTR void VKAPI_CALL destroy_##Object(VkDevice, Vk##Object h, const VkAllocationCallbacks*) {                      \
        g_driver->remove((uint64_t)h);                                                                                      \
    }
DRIVER_PAIR(ShaderModule, true)
DRIVER_PAIR(Sampler, false)
DRIVER_PAIR(DescriptorSetLayout, false)
DRIVER_PAIR(PipelineLayout, false)
DRIVER_PAIR(RenderPass, false)
VKAPI_ATTR void VKAPI_CALL destroy_Pipeline(VkDevice, VkPipeline h, const VkAllocationCallbacks*) { g_driver->remove((uint64_t)h); }
template <typename Info>
VKAPI_ATTR VkResult VKAPI_CALL create_pipelines(VkDevice, VkPipelineCache, uint32_t n, const Info* ci, const VkAllocationCallbacks*,
                                                VkPipeline* out) {
    for (uint32_t i = 0; i < n; ++i) {
        Text t = text(ci[i]);
        {
            std::lock_guard lock(g_driver->m);
            g_driver->pipelines.push_back(t);
        }
        out[i] = (VkPipeline)g_driver->add(std::move(t));
    }
    return VK_SUCCESS;
}
PFN_vkVoidFunction made_up(const char* name) {
    const std::string s = name;
#define FN(Object)                                                                                  \
    if (s == "vkCreate" #Object) return reinterpret_cast<PFN_vkVoidFunction>(&create_##Object); \
    if (s == "vkDestroy" #Object) return reinterpret_cast<PFN_vkVoidFunction>(&destroy_##Object);
    FN(ShaderModule) FN(Sampler) FN(DescriptorSetLayout) FN(PipelineLayout) FN(RenderPass)
#undef FN
    return s == "vkDestroyPipeline" ? reinterpret_cast<PFN_vkVoidFunction>(&destroy_Pipeline) : nullptr;
}

// Runs of zeros put together: shaders have enough of them.
size_t pack(const void* from, size_t n, void* to, size_t room) {
    const auto* f = static_cast<const uint8_t*>(from);
    auto* t = static_cast<uint8_t*>(to);
    size_t at = 0;
    for (size_t i = 0; i < n;) {
        size_t zeros = 0;
        while (i + zeros < n && zeros < 255 && f[i + zeros] == 0) ++zeros;
        if (at + 2 > room) return 0;
        t[at++] = f[i];
        if (zeros) t[at++] = static_cast<uint8_t>(zeros);
        i += std::max<size_t>(zeros, 1);
    }
    return at;
}
bool unpack(const void* from, size_t n, void* to, size_t want) {
    const auto* f = static_cast<const uint8_t*>(from);
    auto* t = static_cast<uint8_t*>(to);
    size_t at = 0;
    for (size_t i = 0; i < n; ++i) {
        const uint8_t v = f[i];
        const size_t count = v != 0 ? 1 : ++i < n ? f[i] : 0;
        if (count == 0 || at + count > want) return false;
        memset(t + at, v, count);
        at += count;
    }
    return at == want;
}

// --- the game ---

struct Random {
    uint32_t s;
    uint32_t operator()(uint32_t n) {
        s = s * 1664525u + 1013904223u;
        return (s >> 12) % n;
    }
};

// Calls as a game makes them, the same for the same seed. Everything between and behind the members is filled with `junk`.
class Game {
public:
    Game(uint32_t seed, uint8_t junk) : rnd{seed}, junk(junk) {}
    std::map<std::string, Text> by_name;   // what the driver was given, by the pipeline's name in the book
    std::map<Text, std::string> by_text;
    std::vector<std::string> order;

    void run(int pipelines) {
        for (int i = 0; i < 3; ++i) samplers.push_back(sampler());
        renew();
        for (int i = 0; i < pipelines; ++i) {
            if (i % 60 == 59) renew();
            if (rnd(5) == 0) compute();
            else graphics();
        }
        clear();
        for (VkSampler s : samplers) call<PFN_vkDestroySampler>("vkDestroySampler")(nullptr, s, nullptr);
        samplers.clear();
    }

private:
    Random rnd;
    uint8_t junk;
    std::vector<VkSampler> samplers;
    std::vector<VkDescriptorSetLayout> sets;
    std::vector<VkPipelineLayout> layouts;
    struct Pass {
        VkRenderPass h;
        std::vector<uint32_t> colors;
        std::vector<bool> depth;
    };
    std::vector<Pass> passes;

    template <typename F>
    static F call(const char* name) {
        const PFN_vkVoidFunction f = book::function(name);
        EXPECT_NE(f, nullptr) << name;
        return reinterpret_cast<F>(f);
    }
    template <typename T>
    void fill(T& s) { memset(static_cast<void*>(&s), junk, sizeof(s)); }
    template <typename T>
    void fill(T& s, VkStructureType t) {
        fill(s);
        s.sType = t;
        s.pNext = nullptr;
    }
    float some() { return static_cast<float>(rnd(1000)) / 8.0f; }
    template <typename E>
    E one(uint32_t n) { return static_cast<E>(rnd(n)); }

    VkSampler sampler() {
        VkSamplerReductionModeCreateInfo red;
        fill(red, VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO);
        red.reductionMode = one<VkSamplerReductionMode>(3);
        VkSamplerCreateInfo c;
        fill(c, VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO);
        if (rnd(2)) c.pNext = &red;
        c.flags = 0;
        c.magFilter = c.minFilter = one<VkFilter>(2);
        c.mipmapMode = one<VkSamplerMipmapMode>(2);
        c.addressModeU = c.addressModeV = c.addressModeW = one<VkSamplerAddressMode>(4);
        c.mipLodBias = some(), c.anisotropyEnable = rnd(2), c.maxAnisotropy = some(), c.compareEnable = rnd(2);
        c.compareOp = one<VkCompareOp>(8), c.minLod = 0, c.maxLod = some(), c.borderColor = one<VkBorderColor>(6);
        c.unnormalizedCoordinates = 0;
        VkSampler h;
        call<PFN_vkCreateSampler>("vkCreateSampler")(nullptr, &c, nullptr, &h);
        return h;
    }

    void clear() {
        for (auto h : layouts) call<PFN_vkDestroyPipelineLayout>("vkDestroyPipelineLayout")(nullptr, h, nullptr);
        for (auto h : sets) call<PFN_vkDestroyDescriptorSetLayout>("vkDestroyDescriptorSetLayout")(nullptr, h, nullptr);
        for (auto& p : passes) call<PFN_vkDestroyRenderPass>("vkDestroyRenderPass")(nullptr, p.h, nullptr);
        layouts.clear(), sets.clear(), passes.clear();
    }
    void renew() {
        clear();
        for (int i = 0; i < 6; ++i) {
            VkDescriptorSetLayoutBinding b[4];
            VkDescriptorBindingFlags flags[4];
            VkDescriptorSetLayoutCreateInfo c;
            fill(c, VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
            c.flags = 0;
            c.bindingCount = rnd(5);
            c.pBindings = c.bindingCount ? b : nullptr;
            for (uint32_t k = 0; k < c.bindingCount; ++k) {
                fill(b[k]);
                flags[k] = rnd(4);
                b[k].binding = k * 3, b[k].stageFlags = 1u << rnd(6);
                b[k].descriptorType = one<VkDescriptorType>(8);
                b[k].descriptorCount = 1 + rnd(3);
                const bool samples = b[k].descriptorType <= VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                b[k].pImmutableSamplers = !samples ? nowhere<VkSampler>() : rnd(2) ? samplers.data() : nullptr;
            }
            VkDescriptorSetLayoutBindingFlagsCreateInfo f;
            fill(f, VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO);
            f.bindingCount = c.bindingCount, f.pBindingFlags = flags;
            if (rnd(3) == 0) c.pNext = &f;
            call<PFN_vkCreateDescriptorSetLayout>("vkCreateDescriptorSetLayout")(nullptr, &c, nullptr, &sets.emplace_back());
        }
        for (int i = 0; i < 5; ++i) {
            VkPushConstantRange push[2] = {{1, 0, 4 + 4 * rnd(8)}, {16, 64, 16}};
            VkDescriptorSetLayout use[10];
            VkPipelineLayoutCreateInfo c;
            fill(c, VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
            c.flags = 0;
            c.setLayoutCount = rnd(11);
            for (uint32_t k = 0; k < c.setLayoutCount; ++k) use[k] = sets[rnd(6)];
            c.pSetLayouts = use;
            c.pushConstantRangeCount = rnd(3);
            c.pPushConstantRanges = push;
            call<PFN_vkCreatePipelineLayout>("vkCreatePipelineLayout")(nullptr, &c, nullptr, &layouts.emplace_back());
        }
        for (int i = 0; i < 5; ++i) {
            VkAttachmentDescription a[4];
            VkAttachmentReference color[2][3], resolve[3], depth{3, VK_IMAGE_LAYOUT_GENERAL}, none{VK_ATTACHMENT_UNUSED, {}};
            VkSubpassDescription s[2];
            const uint32_t keep = 2, views[2] = {3, 3}, together = 3;
            for (auto& x : a) {
                fill(x);
                x.flags = 0, x.format = one<VkFormat>(100), x.samples = VK_SAMPLE_COUNT_1_BIT;
                x.loadOp = x.stencilLoadOp = one<VkAttachmentLoadOp>(3), x.storeOp = x.stencilStoreOp = one<VkAttachmentStoreOp>(2);
                x.initialLayout = one<VkImageLayout>(8), x.finalLayout = VK_IMAGE_LAYOUT_GENERAL;
            }
            VkRenderPassCreateInfo c;
            fill(c, VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO);
            c.flags = 0, c.attachmentCount = 4, c.pAttachments = a;
            c.subpassCount = 1 + rnd(2), c.pSubpasses = s;
            Pass p;
            for (uint32_t k = 0; k < c.subpassCount; ++k) {
                fill(s[k]);
                s[k].flags = 0, s[k].pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
                s[k].inputAttachmentCount = k, s[k].pInputAttachments = &depth;
                s[k].colorAttachmentCount = rnd(4), s[k].pColorAttachments = color[k];
                bool used = false;
                for (uint32_t j = 0; j < 3; ++j) {
                    color[k][j] = rnd(3) ? VkAttachmentReference{j, VK_IMAGE_LAYOUT_GENERAL} : none;
                    resolve[j] = none;
                    used = used || (j < s[k].colorAttachmentCount && color[k][j].attachment != VK_ATTACHMENT_UNUSED);
                }
                s[k].pResolveAttachments = rnd(2) ? resolve : nullptr;
                const uint32_t d = rnd(3);
                s[k].pDepthStencilAttachment = d == 0 ? nullptr : d == 1 ? &none : &depth;
                s[k].preserveAttachmentCount = k, s[k].pPreserveAttachments = &keep;
                p.colors.push_back(used ? s[k].colorAttachmentCount : 0);
                p.depth.push_back(d == 2);
            }
            VkSubpassDependency dep{0, 1, 1, 2, 4, 8, rnd(2)};
            c.dependencyCount = c.subpassCount - 1, c.pDependencies = &dep;
            VkRenderPassMultiviewCreateInfo mv;
            fill(mv, VK_STRUCTURE_TYPE_RENDER_PASS_MULTIVIEW_CREATE_INFO);
            mv.subpassCount = c.subpassCount, mv.pViewMasks = views;
            mv.dependencyCount = 0, mv.pViewOffsets = nullptr;
            mv.correlationMaskCount = 1, mv.pCorrelationMasks = &together;
            if (rnd(3) == 0) c.pNext = &mv;
            call<PFN_vkCreateRenderPass>("vkCreateRenderPass")(nullptr, &c, nullptr, &p.h);
            passes.push_back(p);
        }
    }

    // A stage and everything it points to; its module goes with it.
    struct Stage {
        std::vector<uint32_t> code;
        VkShaderModuleCreateInfo ci;
        VkShaderModule h = VK_NULL_HANDLE;
        std::string name;
        std::vector<VkSpecializationMapEntry> entries;
        std::vector<uint32_t> data;
        VkSpecializationInfo spec;
        VkPipelineShaderStageRequiredSubgroupSizeCreateInfo size;
        ~Stage() {
            if (h != VK_NULL_HANDLE) call<PFN_vkDestroyShaderModule>("vkDestroyShaderModule")(nullptr, h, nullptr);
        }
    };
    void stage(Stage& s, VkPipelineShaderStageCreateInfo& out, VkShaderStageFlagBits bit) {
        const uint32_t which = rnd(40);  // few shaders, used in many pipelines
        s.code.assign(5 + which * 11, 0);
        for (size_t i = 0; i < s.code.size(); i += 1 + i % 3) s.code[i] = which * 7919u + static_cast<uint32_t>(i);
        fill(s.ci, VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
        s.ci.flags = 0, s.ci.codeSize = s.code.size() * 4, s.ci.pCode = s.code.data();
        fill(out, VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
        out.flags = 0, out.stage = bit, out.module = VK_NULL_HANDLE;
        if (rnd(6) == 0) out.pNext = &s.ci;  // no module of its own
        else call<PFN_vkCreateShaderModule>("vkCreateShaderModule")(nullptr, &s.ci, nullptr, &s.h);
        out.module = s.h;
        if (rnd(8) == 0) {
            fill(s.size, VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO);
            s.size.requiredSubgroupSize = 16u << rnd(4);
            s.size.pNext = const_cast<void*>(out.pNext);
            out.pNext = &s.size;
        }
        s.name = rnd(4) ? "main" : "a_longer_name_" + std::to_string(which);
        out.pName = s.name.c_str();
        out.pSpecializationInfo = nullptr;
        if (rnd(3) == 0) {
            const uint32_t n = 1 + rnd(5);
            for (uint32_t i = 0; i < n; ++i) {
                s.entries.push_back({i, i * 4, 4});
                s.data.push_back(rnd(1000));
            }
            fill(s.spec);
            s.spec = {n, s.entries.data(), n * 4, s.data.data()};
            out.pSpecializationInfo = &s.spec;
        }
    }

    void keep(const book::Id& id) {
        ASSERT_TRUE(id) << g_said;
        const Text t = g_driver->pipelines.back();
        const std::string name = id.text();
        if (by_name.emplace(name, t).second) order.push_back(name);
        EXPECT_EQ(by_name[name], t) << "two pipelines of one name";
        EXPECT_EQ(by_text.emplace(t, name).first->second, name) << "two names of one pipeline";
    }

    void compute() {
        Stage s;
        VkComputePipelineCreateInfo c;
        fill(c, VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO);
        c.flags = rnd(4) == 0 ? kDerive : 0;
        stage(s, c.stage, VK_SHADER_STAGE_COMPUTE_BIT);
        c.layout = layouts[rnd(5)];
        VkPipeline p;
        create_pipelines(nullptr, nullptr, 1, &c, nullptr, &p);
        keep(book::made(c));
        destroy_Pipeline(nullptr, p, nullptr);
    }

    void graphics() {
        Stage st[4];
        VkPipelineShaderStageCreateInfo si[4];
        uint32_t n = 0;
        const bool tess = rnd(6) == 0;
        stage(st[n], si[n], VK_SHADER_STAGE_VERTEX_BIT), ++n;
        if (tess) {
            stage(st[n], si[n], VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT), ++n;
            stage(st[n], si[n], VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT), ++n;
        }
        const bool discard = rnd(8) == 0;
        if (!discard && rnd(5)) stage(st[n], si[n], VK_SHADER_STAGE_FRAGMENT_BIT), ++n;

        VkVertexInputBindingDescription vb[3];
        VkVertexInputAttributeDescription va[5];
        for (uint32_t i = 0; i < 3; ++i) vb[i] = {i, 4 * rnd(16), one<VkVertexInputRate>(2)};
        for (uint32_t i = 0; i < 5; ++i) va[i] = {i, i % 3, one<VkFormat>(120), 4 * rnd(8)};
        const VkVertexInputBindingDivisorDescriptionEXT dv{1, rnd(4)};
        VkPipelineVertexInputDivisorStateCreateInfoEXT vd;
        fill(vd, VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT);
        vd.vertexBindingDivisorCount = 1, vd.pVertexBindingDivisors = &dv;
        VkPipelineVertexInputStateCreateInfo vi;
        fill(vi, VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO);
        if (rnd(5) == 0) vi.pNext = &vd;
        vi.flags = 0;
        vi.vertexBindingDescriptionCount = rnd(4), vi.pVertexBindingDescriptions = vb;
        vi.vertexAttributeDescriptionCount = rnd(6), vi.pVertexAttributeDescriptions = va;
        VkPipelineInputAssemblyStateCreateInfo ia;
        fill(ia, VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO);
        ia.flags = 0, ia.topology = one<VkPrimitiveTopology>(10), ia.primitiveRestartEnable = rnd(2);
        VkPipelineTessellationStateCreateInfo ts;
        fill(ts, VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO);
        ts.flags = 0, ts.patchControlPoints = 3 + rnd(2);

        VkDynamicState dyn[4];
        uint32_t nd = 0;
        const bool dyn_vp = rnd(3) != 0, dyn_sc = rnd(3) != 0;
        if (dyn_vp) dyn[nd++] = VK_DYNAMIC_STATE_VIEWPORT;
        if (dyn_sc) dyn[nd++] = VK_DYNAMIC_STATE_SCISSOR;
        if (rnd(2)) dyn[nd++] = VK_DYNAMIC_STATE_STENCIL_REFERENCE;
        VkPipelineDynamicStateCreateInfo ds;
        fill(ds, VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO);
        ds.flags = 0, ds.dynamicStateCount = nd, ds.pDynamicStates = dyn;
        const VkViewport vp{some(), some(), some(), some(), 0, 1};
        const VkRect2D sc{{3, 4}, {rnd(2000), rnd(2000)}};
        VkPipelineViewportStateCreateInfo vs;
        fill(vs, VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO);
        vs.flags = 0, vs.viewportCount = vs.scissorCount = 1;
        vs.pViewports = dyn_vp ? nowhere<VkViewport>() : &vp;
        vs.pScissors = dyn_sc ? nowhere<VkRect2D>() : &sc;

        VkPipelineRasterizationLineStateCreateInfoEXT ln;
        fill(ln, VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_LINE_STATE_CREATE_INFO_EXT);
        ln.lineRasterizationMode = one<VkLineRasterizationModeEXT>(4), ln.stippledLineEnable = rnd(2);
        ln.lineStippleFactor = rnd(256), ln.lineStipplePattern = static_cast<uint16_t>(rnd(65536));
        VkPipelineRasterizationStateCreateInfo rs;
        fill(rs, VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO);
        if (rnd(6) == 0) rs.pNext = &ln;
        rs.flags = 0, rs.depthClampEnable = rnd(2), rs.rasterizerDiscardEnable = discard, rs.polygonMode = one<VkPolygonMode>(3);
        rs.cullMode = rnd(4), rs.frontFace = one<VkFrontFace>(2), rs.depthBiasEnable = rnd(2);
        rs.depthBiasConstantFactor = some(), rs.depthBiasClamp = some(), rs.depthBiasSlopeFactor = some(), rs.lineWidth = 1;
        const VkSampleMask mask = rnd(16);
        VkPipelineMultisampleStateCreateInfo ms;
        fill(ms, VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO);
        ms.flags = 0, ms.rasterizationSamples = static_cast<VkSampleCountFlagBits>(1u << rnd(4)), ms.sampleShadingEnable = rnd(2);
        ms.minSampleShading = some(), ms.pSampleMask = rnd(2) ? &mask : nullptr, ms.alphaToCoverageEnable = rnd(2);
        ms.alphaToOneEnable = rnd(2);
        VkPipelineDepthStencilStateCreateInfo dz;
        fill(dz, VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO);
        dz.flags = 0, dz.depthTestEnable = rnd(2), dz.depthWriteEnable = rnd(2), dz.depthCompareOp = one<VkCompareOp>(8);
        dz.depthBoundsTestEnable = 0, dz.stencilTestEnable = rnd(2), dz.minDepthBounds = 0, dz.maxDepthBounds = 1;
        dz.front = {one<VkStencilOp>(8), one<VkStencilOp>(8), one<VkStencilOp>(8), one<VkCompareOp>(8), rnd(256), rnd(256), rnd(256)};
        dz.back = dz.front;
        dz.back.reference = rnd(256);

        const Pass& pass = passes[rnd(5)];
        VkGraphicsPipelineCreateInfo c;
        fill(c, VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO);
        c.flags = rnd(4) == 0 ? kDerive : 0;  // of basePipelineHandle, which is junk
        c.stageCount = n, c.pStages = si;
        c.renderPass = pass.h, c.subpass = rnd(static_cast<uint32_t>(pass.colors.size()));
        uint32_t colors = pass.colors[c.subpass];
        bool depth = pass.depth[c.subpass];
        const VkFormat formats[3] = {one<VkFormat>(50), one<VkFormat>(50), one<VkFormat>(50)};
        VkPipelineRenderingCreateInfo rc;
        fill(rc, VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO);
        if (rnd(5) == 0) {  // without a render pass
            colors = rnd(4), depth = rnd(2);
            c.renderPass = VK_NULL_HANDLE, c.subpass = 0, c.pNext = &rc;
            rc.viewMask = 0, rc.colorAttachmentCount = colors, rc.pColorAttachmentFormats = formats;
            rc.depthAttachmentFormat = depth ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_UNDEFINED;
            rc.stencilAttachmentFormat = VK_FORMAT_UNDEFINED;
        }
        VkPipelineCreationFeedback back{}, backs[4]{};
        VkPipelineCreationFeedbackCreateInfo fb;
        fill(fb, VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO);
        fb.pPipelineCreationFeedback = &back, fb.pipelineStageCreationFeedbackCount = n, fb.pPipelineStageCreationFeedbacks = backs;
        if (rnd(4) == 0) {
            fb.pNext = c.pNext;
            c.pNext = &fb;
        }
        VkPipelineColorBlendAttachmentState ba[3];
        for (auto& b : ba) {
            b = {rnd(2), one<VkBlendFactor>(15), one<VkBlendFactor>(15), one<VkBlendOp>(5), one<VkBlendFactor>(15),
                 one<VkBlendFactor>(15), one<VkBlendOp>(5), rnd(16)};
        }
        VkPipelineColorBlendStateCreateInfo cb;
        fill(cb, VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO);
        cb.flags = 0, cb.logicOpEnable = 0, cb.logicOp = one<VkLogicOp>(16), cb.attachmentCount = colors, cb.pAttachments = ba;
        for (float& x : cb.blendConstants) x = some();

        c.pVertexInputState = &vi, c.pInputAssemblyState = &ia, c.pRasterizationState = &rs;
        c.pTessellationState = tess ? &ts : nowhere<VkPipelineTessellationStateCreateInfo>();
        c.pViewportState = discard ? nowhere<VkPipelineViewportStateCreateInfo>() : &vs;
        c.pMultisampleState = discard ? nowhere<VkPipelineMultisampleStateCreateInfo>() : &ms;
        c.pDepthStencilState = discard || !depth ? nowhere<VkPipelineDepthStencilStateCreateInfo>() : &dz;
        c.pColorBlendState = discard || colors == 0 ? nowhere<VkPipelineColorBlendStateCreateInfo>() : &cb;
        c.pDynamicState = nd ? &ds : nullptr;
        c.layout = layouts[rnd(5)];
        VkPipeline p;
        create_pipelines(nullptr, nullptr, 1, &c, nullptr, &p);
        keep(book::made(c));
        destroy_Pipeline(nullptr, p, nullptr);
    }
};

constexpr book::Packing kPacked{&pack, &unpack};

std::vector<book::Id> ids() {
    std::vector<book::Id> r;
    for (const auto& k : book::pipelines()) r.push_back(k.id);
    return r;
}
// Builds what the file has, one after the other, and compares with what the game gave.
void compare(const std::map<std::string, Text>& want, size_t least) {
    Driver driver;
    g_driver = &driver;
    const std::vector<book::Id> all = ids();
    EXPECT_GE(all.size(), least);
    {
        book::Rebuild rebuild(all, &create_pipelines<VkGraphicsPipelineCreateInfo>, &create_pipelines<VkComputePipelineCreateInfo>, {});
        for (const auto& id : all) {
            ASSERT_EQ(rebuild.build(id), book::Rebuild::Result::kBuilt) << id.text();
            const auto it = want.find(id.text());
            ASSERT_NE(it, want.end());
            const Text &got = driver.pipelines.back(), &gave = it->second;
            const size_t at = std::mismatch(got.begin(), got.end(), gave.begin(), gave.end()).first - got.begin();
            ASSERT_TRUE(got == gave) << id.text() << " differs at " << at << ": " << testing::PrintToString(got.substr(at < 40 ? 0 : at - 40, 80))
                                     << " instead of " << testing::PrintToString(gave.substr(at < 40 ? 0 : at - 40, 80));
        }
        EXPECT_TRUE(driver.shaders.empty()) << "a shader module outlived its last pipeline";
    }
    EXPECT_TRUE(driver.alive.empty());
    EXPECT_EQ(driver.wrong, 0u);
}

TEST(PipelineBook, GivesBackWhatTheGameGave) {
    for (const bool packed : {false, true}) {
        g_said.clear();
        const std::string path = file(packed ? "packed" : "plain");
        const book::Packing packing = packed ? kPacked : book::Packing{};
        Driver driver;
        g_driver = &driver;
        ASSERT_TRUE(book::open(nullptr, path, &made_up, &said, packing));
        Game a(5, 0xCD), again(5, 0x31), more(99, 0);
        a.run(700);
        const uint64_t size = std::filesystem::file_size(path);
        again.run(700);
        EXPECT_EQ(a.order, again.order) << "names differ from run to run";
        EXPECT_EQ(std::filesystem::file_size(path), size) << "written down twice";
        EXPECT_GT(a.order.size(), 600u);
        more.run(100);
        EXPECT_EQ(driver.wrong, 0u);
        EXPECT_TRUE(driver.alive.empty());
        EXPECT_EQ(g_said, "");

        std::map<std::string, Text> want = a.by_name;
        want.insert(more.by_name.begin(), more.by_name.end());
        std::vector<std::string> order = a.order;
        for (const auto& n : more.order) {
            if (!a.by_name.count(n)) order.push_back(n);
        }
        // The next start, and the one after it in the middle of which new ones come.
        ASSERT_TRUE(book::open(nullptr, path, &made_up, &said, packing));
        std::vector<std::string> got;
        for (const auto& id : ids()) got.push_back(id.text());
        EXPECT_EQ(got, order);
        compare(want, order.size());
        std::printf("%s: %s, file %.2f MiB\n", packed ? "packed" : "plain", book::summary().c_str(),
                    static_cast<double>(std::filesystem::file_size(path)) / 1048576.0);

        // From many threads, some of the pipelines left out.
        Driver many;
        g_driver = &many;
        const std::vector<book::Id> all = ids();
        std::atomic<size_t> next{0}, built{0};
        {
            book::Rebuild rebuild(all, &create_pipelines<VkGraphicsPipelineCreateInfo>,
                                  &create_pipelines<VkComputePipelineCreateInfo>, {});
            std::vector<std::thread> pool;
            for (int t = 0; t < 8; ++t) {
                pool.emplace_back([&] {
                    for (size_t i = next++; i < all.size(); i = next++) {
                        if (i % 10 == 3) rebuild.leave(all[i]);
                        else built += rebuild.build(all[i]) == book::Rebuild::Result::kBuilt;
                    }
                });
            }
            for (auto& t : pool) t.join();
            EXPECT_TRUE(many.shaders.empty());
        }
        EXPECT_EQ(built, all.size() - (all.size() + 6) / 10);
        EXPECT_EQ(many.pipelines.size(), built);
        for (const Text& t : many.pipelines) EXPECT_TRUE(a.by_text.count(t) || more.by_text.count(t));
        EXPECT_TRUE(many.alive.empty());
        EXPECT_EQ(many.wrong, 0u);
        ASSERT_TRUE(book::open(nullptr, file("other"), &made_up, &said));  // lets go of the file
        std::filesystem::remove(path);
    }
}

TEST(PipelineBook, DamagedFile) {
    const std::string path = file("damaged");
    Driver driver;
    g_driver = &driver;
    ASSERT_TRUE(book::open(nullptr, path, &made_up, &said, kPacked));
    Game a(12, 0x77);
    a.run(150);
    auto leave = [] { ASSERT_TRUE(book::open(nullptr, file("other"), &made_up, &said)); };
    leave();
    std::ifstream f(path, std::ios::binary);
    const std::string whole{std::istreambuf_iterator<char>(f), {}};
    f.close();
    auto write = [&path](const std::string& s) { std::ofstream(path, std::ios::binary | std::ios::trunc) << s; };

    // Cut anywhere, as by a killed process: what was whole is there, and the game's next run adds the rest again.
    Random rnd{3};
    size_t before = 0;
    for (size_t at : {size_t{0}, size_t{5}, size_t{8}, size_t{30}, whole.size() / 3, whole.size() / 2, whole.size() - 1}) {
        write(whole.substr(0, at));
        ASSERT_TRUE(book::open(nullptr, path, &made_up, &said, kPacked));
        const size_t have = ids().size();
        EXPECT_GE(have, before);
        before = have;
        compare(a.by_name, 0);
        Driver d;
        g_driver = &d;
        Game b(12, 0x11);
        b.run(150);
        leave();
        ASSERT_TRUE(book::open(nullptr, path, &made_up, &said, kPacked));
        EXPECT_EQ(ids().size(), a.order.size()) << "cut at " << at;
        compare(a.by_name, a.order.size());
        leave();
    }
    EXPECT_GT(before, 100u);

    // Bytes turned over: never anything but what the game gave.
    size_t missing = 0;
    for (int round = 0; round < 60; ++round) {
        std::string s = whole;
        for (int k = 0; k < 4; ++k) s[8 + rnd(static_cast<uint32_t>(s.size() - 8))] ^= static_cast<char>(1 + rnd(255));
        write(s);
        ASSERT_TRUE(book::open(nullptr, path, &made_up, &said, kPacked));
        Driver d;
        g_driver = &d;
        const auto all = ids();
        {
            book::Rebuild rebuild(all, &create_pipelines<VkGraphicsPipelineCreateInfo>,
                                  &create_pipelines<VkComputePipelineCreateInfo>, {});
            for (const auto& id : all) {
                const size_t n = d.pipelines.size();
                const auto r = rebuild.build(id);
                missing += r == book::Rebuild::Result::kMissing;
                ASSERT_EQ(d.pipelines.size() != n, r == book::Rebuild::Result::kBuilt);
                if (d.pipelines.size() != n) ASSERT_TRUE(a.by_text.count(d.pipelines.back()));
            }
        }
        EXPECT_TRUE(d.alive.empty());
        leave();
    }
    EXPECT_GT(missing, 0u);
    std::filesystem::remove(path);
}

// What a game may keep in read-only memory.
const uint32_t kCode[6] = {0x07230203u, 0x00010000u, 0, 1, 0, 0};
const VkShaderModuleCreateInfo kShader{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(kCode), kCode};
const VkSpecializationMapEntry kEntry{0, 0, 4};
const VkSpecializationInfo kSpec{1, &kEntry, 4, kCode};

TEST(PipelineBook, WhatItDoesNotKnowStaysOut) {
    const std::string path = file("unknown");
    Driver driver;
    g_driver = &driver;
    g_said.clear();
    ASSERT_TRUE(book::open(nullptr, path, &made_up, &said));
    VkShaderModule module;
    reinterpret_cast<PFN_vkCreateShaderModule>(book::function("vkCreateShaderModule"))(nullptr, &kShader, nullptr, &module);
    const VkPipelineLayoutCreateInfo li{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    VkPipelineLayout layout;
    reinterpret_cast<PFN_vkCreatePipelineLayout>(book::function("vkCreatePipelineLayout"))(nullptr, &li, nullptr, &layout);
    VkComputePipelineCreateInfo c{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    c.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, module, "main", &kSpec};
    c.layout = layout;
    EXPECT_TRUE(book::made(c));
    EXPECT_EQ(ids().size(), 1u);

    VkPipelineRobustnessCreateInfoEXT strange{VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO_EXT};
    c.pNext = &strange;
    EXPECT_FALSE(book::made(c));
    EXPECT_NE(g_said.find(std::to_string(strange.sType)), std::string::npos) << g_said;
    c.pNext = nullptr;
    c.layout = (VkPipelineLayout)uint64_t{0x7777};
    EXPECT_FALSE(book::made(c));
    EXPECT_NE(g_said.find("pipeline layout"), std::string::npos) << g_said;
    c.layout = layout;
    c.stage.module = VK_NULL_HANDLE;
    EXPECT_FALSE(book::made(c));
    EXPECT_EQ(ids().size(), 1u);
    ASSERT_TRUE(book::open(nullptr, file("other"), &made_up, &said));
    std::filesystem::remove(path);
}

// A pipeline built after the game's call: only once its shader is in the file, and one that cannot wait holds nothing back.
TEST(PipelineBook, WhatCannotWaitHoldsNothing) {
    const std::string path = file("later");
    Driver driver;
    g_driver = &driver;
    g_said.clear();
    ASSERT_TRUE(book::open(nullptr, path, &made_up, &said));
    auto shader = reinterpret_cast<PFN_vkCreateShaderModule>(book::function("vkCreateShaderModule"));
    auto layout = reinterpret_cast<PFN_vkCreatePipelineLayout>(book::function("vkCreatePipelineLayout"));
    auto end = reinterpret_cast<PFN_vkDestroyPipelineLayout>(book::function("vkDestroyPipelineLayout"));
    const VkPipelineLayoutCreateInfo li{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    VkShaderModule module;
    shader(nullptr, &kShader, nullptr, &module);
    VkPipelineShaderStageCreateInfo stage{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
                                          VK_SHADER_STAGE_VERTEX_BIT, module, "main", nullptr};
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.rasterizerDiscardEnable = VK_TRUE;
    VkPipelineRenderingCreateInfo rc{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    VkGraphicsPipelineCreateInfo c{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    c.pNext = &rc, c.stageCount = 1, c.pStages = &stage;
    c.pVertexInputState = &vi, c.pInputAssemblyState = &ia, c.pRasterizationState = &rs;
    auto there_is = [&driver](uint64_t h) {
        std::lock_guard lock(driver.m);
        return driver.alive.count(h) != 0;
    };

    // Not written down yet: it cannot wait, and the layout is the game's alone again.
    layout(nullptr, &li, nullptr, &c.layout);
    EXPECT_FALSE(book::keep(c));
    end(nullptr, c.layout, nullptr);
    EXPECT_FALSE(there_is((uint64_t)c.layout));

    // Made with callbacks of the game: neither may it wait, and nothing of it is counted.
    const VkAllocationCallbacks own{};
    layout(nullptr, &li, &own, &c.layout);
    EXPECT_TRUE(book::made(c)) << g_said;
    EXPECT_FALSE(book::keep(c));
    end(nullptr, c.layout, &own);
    EXPECT_FALSE(there_is((uint64_t)c.layout));

    layout(nullptr, &li, nullptr, &c.layout);
    EXPECT_TRUE(book::made(c));
    {
        const book::Later l = book::keep(c);
        ASSERT_TRUE(l);
        end(nullptr, c.layout, nullptr);
        EXPECT_TRUE(there_is((uint64_t)c.layout)) << "destroyed under a build that waits";
        VkPipeline p;
        EXPECT_EQ(l.build(&create_pipelines<VkGraphicsPipelineCreateInfo>, nullptr, &p), VK_SUCCESS);
    }
    EXPECT_FALSE(there_is((uint64_t)c.layout));
    EXPECT_EQ(driver.wrong, 0u);
    ASSERT_TRUE(book::open(nullptr, file("other"), &made_up, &said));
    std::filesystem::remove(path);
}

// --- the GPU ---

struct Made {
    uint32_t pipelines = 0, from_cache = 0;
};

// Every shader of set_fold.glsl in a compute and a graphics pipeline, made by the game.
Made play_on_gpu(VkPipelineCache cache, PFN_vkCreateGraphicsPipelines graphics, PFN_vkCreateComputePipelines compute) {
    Made r;
#define CALL(n) reinterpret_cast<PFN_##n>(book::function(#n))
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    VkSampler sampler;
    EXPECT_EQ(VK_SUCCESS, CALL(vkCreateSampler)(g_dev, &si, nullptr, &sampler));
    VkDescriptorSetLayout dsl[kSets];
    for (uint32_t s = 0; s < kSets; ++s) {
        std::vector<VkDescriptorSetLayoutBinding> b;
        for (const B& x : kShape[s]) b.push_back({x.binding, x.type, x.count, VK_SHADER_STAGE_ALL, s == 0 ? &sampler : nullptr});
        VkDescriptorSetLayoutCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        ci.bindingCount = static_cast<uint32_t>(b.size());
        ci.pBindings = b.data();
        EXPECT_EQ(VK_SUCCESS, CALL(vkCreateDescriptorSetLayout)(g_dev, &ci, nullptr, &dsl[s]));
    }
    const VkPushConstantRange push{VK_SHADER_STAGE_ALL, 0, 4};
    VkPipelineLayout layout[3];
    for (int i = 0; i < 3; ++i) {
        VkPipelineLayoutCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        ci.setLayoutCount = kLayoutSets[i], ci.pSetLayouts = dsl;
        ci.pushConstantRangeCount = 1, ci.pPushConstantRanges = &push;
        EXPECT_EQ(VK_SUCCESS, CALL(vkCreatePipelineLayout)(g_dev, &ci, nullptr, &layout[i]));
    }
    const VkAttachmentDescription at{0, VK_FORMAT_R8G8B8A8_UNORM, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_CLEAR,
                                     VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
                                     VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL};
    const VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub{};
    sub.colorAttachmentCount = 1, sub.pColorAttachments = &ref;
    VkRenderPassCreateInfo rpi{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rpi.attachmentCount = 1, rpi.pAttachments = &at;
    rpi.subpassCount = 1, rpi.pSubpasses = &sub;
    VkRenderPass rp;
    EXPECT_EQ(VK_SUCCESS, CALL(vkCreateRenderPass)(g_dev, &rpi, nullptr, &rp));
    auto module = [](const std::string& name) {
        const auto code = spirv(name);
        VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        ci.codeSize = code.size() * 4, ci.pCode = code.data();
        VkShaderModule m = VK_NULL_HANDLE;
        EXPECT_EQ(VK_SUCCESS, CALL(vkCreateShaderModule)(g_dev, &ci, nullptr, &m));
        return m;
    };
    VkPipelineCreationFeedback back{}, stages[2]{};
    VkPipelineCreationFeedbackCreateInfo fb{VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO};
    fb.pPipelineCreationFeedback = &back, fb.pPipelineStageCreationFeedbacks = stages;
    auto count = [&](VkResult made, VkPipeline p) {
        EXPECT_EQ(VK_SUCCESS, made);
        ++r.pipelines;
        EXPECT_TRUE(back.flags & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT);
        r.from_cache += (back.flags & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT) != 0;
        back = {};
        drv<PFN_vkDestroyPipeline>("vkDestroyPipeline")(g_dev, p, nullptr);
    };
    for (int i = 0; i < kPipelines; ++i) {
        const VkShaderModule v = module("vert"), c = module("comp" + std::to_string(kShaderSets[i])),
                             f = module("frag" + std::to_string(kShaderSets[i]));
        VkPipeline p = VK_NULL_HANDLE;
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, &fb};
        ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, c, "main", nullptr};
        ci.layout = layout[kPipelineLayout[i]];
        fb.pipelineStageCreationFeedbackCount = 1;
        count(compute(g_dev, cache, 1, &ci, nullptr, &p), p);
        EXPECT_TRUE(book::made(ci)) << g_said;

        VkPipelineShaderStageCreateInfo st[2] = {
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, v, "main", nullptr},
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, f, "main", nullptr}};
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo vs{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vs.viewportCount = vs.scissorCount = 1;
        const VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        ds.dynamicStateCount = 2, ds.pDynamicStates = dyn;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.lineWidth = 1;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState ba{};
        ba.colorWriteMask = i + 1;
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.attachmentCount = 1, cb.pAttachments = &ba;
        VkGraphicsPipelineCreateInfo gi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &fb};
        gi.stageCount = 2, gi.pStages = st;
        gi.pVertexInputState = &vi, gi.pInputAssemblyState = &ia, gi.pViewportState = &vs, gi.pRasterizationState = &rs;
        gi.pMultisampleState = &ms, gi.pColorBlendState = &cb, gi.pDynamicState = &ds;
        gi.layout = layout[kPipelineLayout[i]], gi.renderPass = rp;
        fb.pipelineStageCreationFeedbackCount = 2;
        count(graphics(g_dev, cache, 1, &gi, nullptr, &p), p);
        EXPECT_TRUE(book::made(gi)) << g_said;
        for (VkShaderModule m : {v, c, f}) CALL(vkDestroyShaderModule)(g_dev, m, nullptr);
    }
    for (auto l : layout) CALL(vkDestroyPipelineLayout)(g_dev, l, nullptr);
    for (auto l : dsl) CALL(vkDestroyDescriptorSetLayout)(g_dev, l, nullptr);
    CALL(vkDestroyRenderPass)(g_dev, rp, nullptr);
    CALL(vkDestroySampler)(g_dev, sampler, nullptr);
#undef CALL
    return r;
}

bool g_folded = false;
PFN_vkVoidFunction next_on_gpu(const char* n) {
    if (g_folded) {
        if (PFN_vkVoidFunction f = fold::function(n)) return f;
    }
    return g_gdpa(g_dev, n);
}

TEST(PipelineBook, TheDriverFindsTheGamesPipelinesInTheCache) {
    if (!device()) GTEST_SKIP() << "no Vulkan GPU with ten descriptor sets here";
    if (!g_feedback) GTEST_SKIP() << "the driver does not say where a pipeline came from";
    auto new_cache = [](const std::vector<char>& data) {
        VkPipelineCacheCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
        ci.initialDataSize = data.size(), ci.pInitialData = data.data();
        VkPipelineCache c = VK_NULL_HANDLE;
        EXPECT_EQ(VK_SUCCESS, drv<PFN_vkCreatePipelineCache>("vkCreatePipelineCache")(g_dev, &ci, nullptr, &c));
        return c;
    };
    auto drop = [](VkPipelineCache c) { drv<PFN_vkDestroyPipelineCache>("vkDestroyPipelineCache")(g_dev, c, nullptr); };
    const std::string path = file("gpu");
    size_t sets = 0;
    for (const uint32_t limit : {0u, 7u, 4u}) {  // 0: the game's sets as they are
        g_folded = limit != 0;
        if (g_folded) {
            ASSERT_TRUE(fold::start(g_dev, limit, [](const char* n) { return g_gdpa(g_dev, n); }, &said));
        }
        const auto graphics = reinterpret_cast<PFN_vkCreateGraphicsPipelines>(next_on_gpu("vkCreateGraphicsPipelines"));
        const auto compute = reinterpret_cast<PFN_vkCreateComputePipelines>(next_on_gpu("vkCreateComputePipelines"));
        // The first run, on another driver as it were: its cache is thrown away.
        g_said.clear();
        ASSERT_TRUE(book::open(g_dev, path, &next_on_gpu, &said));
        EXPECT_EQ(ids().size(), sets == 0 ? 0u : 8u) << "one file for every driver";
        ++sets;
        VkPipelineCache cache = new_cache({});
        const Made first = play_on_gpu(cache, graphics, compute);
        EXPECT_EQ(first.pipelines, 8u);
        EXPECT_EQ(first.from_cache, 0u) << "an empty cache";
        drop(cache);

        // The start builds them, saves the cache ...
        ASSERT_TRUE(book::open(g_dev, path, &next_on_gpu, &said));
        const auto all = ids();
        EXPECT_EQ(all.size(), 8u);
        cache = new_cache({});
        {
            book::Rebuild rebuild(all, graphics, compute, cache);
            for (const auto& id : all) EXPECT_EQ(rebuild.build(id), book::Rebuild::Result::kBuilt);
        }
        size_t n = 0;
        const auto get = drv<PFN_vkGetPipelineCacheData>("vkGetPipelineCacheData");
        ASSERT_EQ(VK_SUCCESS, get(g_dev, cache, &n, nullptr));
        std::vector<char> data(n);
        ASSERT_EQ(VK_SUCCESS, get(g_dev, cache, &n, data.data()));
        // ... and the game finds all of them there, also after the file was read again.
        const Made now = play_on_gpu(cache, graphics, compute);
        EXPECT_EQ(now.from_cache, now.pipelines);
        drop(cache);
        cache = new_cache(data);
        const Made later = play_on_gpu(cache, graphics, compute);
        EXPECT_EQ(later.from_cache, later.pipelines);
        drop(cache);
        EXPECT_EQ(ids().size(), 8u);
        EXPECT_EQ(g_said, "");
        std::printf("sets %u: %u of %u from the cache after the rebuild, %u of %u after a restart, cache %zu bytes\n", limit,
                    now.from_cache, now.pipelines, later.from_cache, later.pipelines, data.size());
    }
    g_folded = false;
    ASSERT_TRUE(book::open(nullptr, file("other"), &made_up, &said));
    std::filesystem::remove(path);
}

}  // namespace
