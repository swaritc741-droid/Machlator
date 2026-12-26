#pragma once

// What a pipeline has to know and to change in the SPIR-V of a mesh function and of the fragment function behind it
// (metal_runtime_mesh_desc.inl). No Vulkan here: the same code runs in the PC tests (tests/test_shaders/mesh_exec_test.py).
//
//   - Where the mesh function's varyings lie and what they are called, for varying_link.hpp.
//   - Which of its outputs are one per primitive. Vulkan wants the fragment function to say so too (PerPrimitiveEXT), and
//     the fragment function is translated without knowing the mesh function: its inputs are marked when the pipeline is made.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "metal_shaders.hpp"
#include "varying_link.hpp"

namespace machlator::gfx::metal {

struct MeshOutputs {
    uint32_t mask = 0;            // Locations of the varyings
    uint32_t per_primitive = 0;   // ... of those, the ones with one value for a primitive
    uint32_t tags[32] = {};       // as ShaderFacts::varying_tags
    bool primitive_id = false;    // built-in outputs a fragment function may read, all of them per primitive
    bool layer = false;
    bool viewport = false;
    uint32_t max_vertices = 0, max_primitives = 0;
    uint32_t threadgroup_params = 0;  // [[threadgroup(n)]] parameters, a bit for each n (an object function's)
    bool any_per_primitive() const { return per_primitive != 0 || primitive_id || layer || viewport; }
};

namespace mesh_stages_detail {
constexpr uint32_t kPerPrimitive = 5271, kCapability = 5283;
constexpr uint32_t kSpecId = 1, kBuiltIn = 11, kLocation = 30;
constexpr uint32_t kPrimitiveId = 7, kLayer = 9, kViewport = 10;

// Every instruction in front of the first function.
template <class F>
void each_global(const std::vector<uint32_t>& spv, F&& f) {
    for (size_t i = 5; i < spv.size();) {
        const uint32_t op = spv[i] & 0xFFFF, wc = spv[i] >> 16;
        if (wc == 0 || i + wc > spv.size() || op == 54 /* OpFunction */) break;
        f(i, op, wc, &spv[i + 1]);
        i += wc;
    }
}
}  // namespace mesh_stages_detail

inline MeshOutputs read_mesh_outputs(const std::vector<uint32_t>& spv) {
    using namespace mesh_stages_detail;
    std::unordered_map<uint32_t, uint32_t> loc, builtin, tags;
    std::unordered_set<uint32_t> per_primitive;
    std::vector<uint32_t> vars;
    MeshOutputs out;
    each_global(spv, [&](size_t, uint32_t op, uint32_t wc, const uint32_t* a) {
        if (op == 5 /* OpName */ && wc >= 3) {
            if (const uint32_t tag = varying_tag_in_name(a + 1, wc - 2)) tags[a[0]] = tag;
        } else if (op == 71 /* OpDecorate */ && wc >= 3) {
            if (a[1] == kPerPrimitive) per_primitive.insert(a[0]);
            if (wc >= 4 && a[1] == kSpecId && a[2] - kMeshThreadgroupSpecBase < kMeshThreadgroupSlots) {
                out.threadgroup_params |= 1u << (a[2] - kMeshThreadgroupSpecBase);
            }
            if (wc >= 4 && a[1] == kLocation) loc[a[0]] = a[2];
            if (wc >= 4 && a[1] == kBuiltIn) builtin[a[0]] = a[2];
        } else if (op == 59 /* OpVariable */ && wc >= 4 && a[2] == 3 /* Output */) {
            vars.push_back(a[1]);
        } else if (op == 16 /* OpExecutionMode */ && wc >= 4) {
            if (a[1] == 26 /* OutputVertices */) out.max_vertices = a[2];
            if (a[1] == 5270 /* OutputPrimitivesEXT */) out.max_primitives = a[2];
        }
    });
    for (const uint32_t v : vars) {
        if (const auto b = builtin.find(v); b != builtin.end()) {
            out.primitive_id |= b->second == kPrimitiveId;
            out.layer |= b->second == kLayer;
            out.viewport |= b->second == kViewport;
            continue;
        }
        const auto l = loc.find(v);
        if (l == loc.end() || l->second >= 32) continue;
        out.mask |= 1u << l->second;
        if (per_primitive.count(v)) out.per_primitive |= 1u << l->second;
        if (const auto t = tags.find(v); t != tags.end()) out.tags[l->second] = t->second;
    }
    return out;
}

// The Locations of `mask` once `link` has moved the outputs.
inline uint32_t moved_mask(uint32_t mask, const VaryingLink& link) {
    if (!link.moved) return mask;
    uint32_t to = 0;
    for (uint32_t v = 0; v < 32; ++v) {
        if (mask >> v & 1u) to |= 1u << link.to[v];
    }
    return to;
}

// Marks the inputs of a fragment module that come from outputs per primitive: those at the Locations of `per_primitive`
// (after the link) and the built-in ones the mesh function writes. The number of inputs marked; 0 = `spv` is as it was.
inline uint32_t mark_per_primitive_inputs(std::vector<uint32_t>& spv, uint32_t per_primitive, const MeshOutputs& mesh) {
    using namespace mesh_stages_detail;
    if (spv.size() < 5) return 0;
    std::unordered_set<uint32_t> wanted, inputs, done;
    size_t caps_end = 5, first_decoration = 0, first_type = 0;
    bool has_cap = false, has_ext = false;
    static constexpr char kName[] = "SPV_EXT_mesh_shader";
    constexpr size_t kNameWords = sizeof(kName) / 4;  // with its closing zero: 20 bytes
    static_assert(sizeof(kName) % 4 == 0);
    each_global(spv, [&](size_t i, uint32_t op, uint32_t wc, const uint32_t* a) {
        if (op == 17 /* OpCapability */) {
            caps_end = i + wc;
            has_cap |= a[0] == kCapability;
        } else if (op == 10 /* OpExtension */) {
            has_ext |= wc == 1 + kNameWords && std::memcmp(a, kName, sizeof(kName)) == 0;
        } else if (op == 71 /* OpDecorate */) {
            if (!first_decoration) first_decoration = i;
            if (wc >= 4 && a[1] == kLocation && a[2] < 32 && (per_primitive >> a[2] & 1u)) wanted.insert(a[0]);
            if (wc >= 4 && a[1] == kBuiltIn &&
                ((a[2] == kPrimitiveId && mesh.primitive_id) || (a[2] == kLayer && mesh.layer) || (a[2] == kViewport && mesh.viewport))) {
                wanted.insert(a[0]);
            }
            if (wc >= 3 && a[1] == kPerPrimitive) done.insert(a[0]);
        } else if (op >= 19 && op <= 39 && !first_type) {  // OpTypeVoid ... OpTypeForwardPointer
            first_type = i;
        } else if (op == 59 /* OpVariable */ && wc >= 4 && a[2] == 1 /* Input */) {
            inputs.insert(a[1]);
        }
    });
    std::vector<uint32_t> marks;
    uint32_t n = 0;
    for (const uint32_t v : wanted) {
        if (!inputs.count(v) || done.count(v)) continue;
        marks.insert(marks.end(), {3u << 16 | 71u, v, kPerPrimitive});
        ++n;
    }
    const size_t at = first_decoration ? first_decoration : first_type;
    if (n == 0 || at == 0) return 0;
    std::vector<uint32_t> head;
    if (!has_cap) head.insert(head.end(), {2u << 16 | 17u, kCapability});
    if (!has_ext) {  // the first extension: right behind the capabilities
        uint32_t name[kNameWords];
        std::memcpy(name, kName, sizeof(kName));
        head.push_back(static_cast<uint32_t>(1 + kNameWords) << 16 | 10u);
        head.insert(head.end(), name, name + kNameWords);
    }
    spv.insert(spv.begin() + static_cast<ptrdiff_t>(at), marks.begin(), marks.end());
    spv.insert(spv.begin() + static_cast<ptrdiff_t>(caps_end), head.begin(), head.end());
    return n;
}

}  // namespace machlator::gfx::metal
