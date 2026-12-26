#pragma once

// What the runtime has to know of a translated shader besides its SPIR-V: which inputs it reads, what it writes, whether
// it can be left out of a depth-only pass. Read from the words once, when they are there, and kept with the function and
// in the function index (function_index.hpp), so that a shader the driver has compiled before is known again without its
// words being read. No Vulkan here: the same code runs in the PC tests.
//
// This file is part of the translator id (tools/build_apk.py): a change here empties the shader cache, and the index with
// it.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "metal_shaders.hpp"
#include "varying_link.hpp"

namespace machlator::gfx::metal {

// Plain data: the function index writes it to its file as it is.
struct ShaderFacts {
    // EXP kExpQcomUboCbuffers: kUboSet bindings the module declares; 0 = none.
    uint32_t ubo_mask = 0;
    uint32_t vertex_input_mask = 0;  // vertex shaders: Input Locations ([[attribute(n)]]) the SPIR-V reads
    uint32_t vertex_input_int_mask = 0;   // ... of those, integer-typed inputs
    uint32_t vertex_input_sint_mask = 0;  // ... of those, signed integer inputs
    // Vertex shaders: Output Locations of the varyings (not BuiltIn). varyings_scanned: frag_input_mask and this one were
    // read from the SPIR-V; a pipeline compares the two stages (note_varying_gap).
    uint32_t vert_output_mask = 0;
    // What the varying at each Location is known by (varying_link.hpp), a vertex shader's outputs, a fragment shader's
    // inputs; 0 = by the Location.
    uint32_t varying_tags[32] = {};
    // Fragment shaders: Input Locations of the [[stage_in]] varyings (vec4 / flat uvec4, air_lower_interface.cpp) and
    // their interpolation decorations. Used by the G-buffer null-FS experiment (build_null_fs_spirv).
    uint32_t frag_input_mask = 0;
    uint32_t frag_input_int_mask = 0;
    uint32_t frag_input_flat_mask = 0;
    uint32_t frag_input_noperspective_mask = 0;
    uint32_t frag_input_centroid_mask = 0;
    uint32_t frag_input_sample_mask = 0;
    // Framebuffer fetch ([[color(n)]] parameters): color attachments the SPIR-V reads as input attachments (bit n =
    // InputAttachmentIndex n, set kFetchSet). Pipelines of such a stage use g_fetch_pipeline_layout.
    uint32_t fb_fetch_mask = 0;
    // Kernels: the [[threadgroup(n)]] parameters whose memory gets its length from the encoder (kThreadgroupSpecBase).
    uint32_t threadgroup_args = 0;
    bool varyings_scanned = false;
    // Fragment shaders: nothing but color outputs can come out of it (spirv_fs_no_effects): no discard / demote, no
    // BuiltIn output (depth, stencil ref, sample mask), no store outside Function / Private / Output memory, no image
    // write, no atomic. In a pass without color attachments such a stage changes nothing and is left out
    // (MetalDebugOptions::depth_only_no_fs).
    bool frag_no_effects = false;
    bool writes_layer = false;  // the SPIR-V decorates a BuiltIn Layer ([[render_target_array_index]])
    // Vertex shaders: the game's skinning (spirv_vs_skinned: a uvec4 bone-index attribute and weights normalised by their
    // sum). Statistics only (skin_stats).
    bool skinned = false;
    // Post-tessellation vertex function (its SPIR-V is a TessellationEvaluation module): domain 1 = triangle, 2 = quad
    // (0 = a plain vertex function), and the patch size. vertex_input_* then describe its control-point fields, which the
    // pass-through vertex stage reads (metal_tess.cpp).
    uint8_t tess_domain = 0;
    uint8_t tess_cps = 0;
};

// Whether a fragment module can affect anything but its color outputs (ShaderFacts::frag_no_effects). Conservative:
// any discard / demote / terminate, any BuiltIn Output variable (FragDepth, SampleMask, FragStencilRefEXT), an image
// write, an atomic, interlock, or a store / memory copy whose pointer is not known to be Function, Private or Output
// memory makes it false. Pointer storage classes are followed through variables, access chains, loads, copies,
// bitcasts, phis, selects, parameters and calls; a pointer of unknown origin counts as memory.
inline bool spirv_fs_no_effects(const std::vector<uint32_t>& spv) {
    if (spv.size() < 5) return false;
    std::unordered_map<uint32_t, uint32_t> ptr_sc;   // pointer type id -> storage class
    std::unordered_map<uint32_t, uint32_t> id_type;  // value id -> its type id (pointer-producing instructions)
    std::unordered_set<uint32_t> builtin, out_vars;
    std::vector<uint32_t> store_ptrs;
    for (size_t i = 5; i < spv.size();) {
        const uint32_t op = spv[i] & 0xFFFF, wc = spv[i] >> 16;
        if (wc == 0 || i + wc > spv.size()) return false;
        const uint32_t* a = &spv[i + 1];
        switch (op) {
            case 71:  // OpDecorate BuiltIn
                if (wc >= 3 && a[1] == 11) builtin.insert(a[0]);
                break;
            case 32:  // OpTypePointer
                if (wc >= 4) ptr_sc[a[0]] = a[1];
                break;
            case 39:  // OpTypeForwardPointer
                if (wc >= 3) ptr_sc[a[0]] = a[1];
                break;
            case 59:  // OpVariable
                if (wc >= 4) {
                    id_type[a[1]] = a[0];
                    if (a[2] == 3) out_vars.insert(a[1]);
                }
                break;
            case 55: case 57: case 61: case 65: case 66: case 67: case 70: case 83: case 120: case 124: case 169:
            case 245:  // FunctionParameter, FunctionCall, Load, access chains, CopyObject, ConvertUToPtr, Bitcast,
                       // Select, Phi: result type, result id
                if (wc >= 3) id_type[a[1]] = a[0];
                break;
            case 62: case 63: case 64:  // OpStore / OpCopyMemory / OpCopyMemorySized: target pointer first
                if (wc >= 2) store_ptrs.push_back(a[0]);
                break;
            case 99:                                   // OpImageWrite
            case 252: case 4416: case 5380:            // OpKill, OpTerminateInvocation, OpDemoteToHelperInvocation
            case 318: case 319:                        // OpAtomicFlagTestAndSet / Clear
            case 5364: case 5365: case 5366: case 5367:  // fragment shader interlock
            case 5614: case 5615: case 6035:           // OpAtomicFMin / FMax / FAdd (EXT)
                return false;
            default:
                if (op >= 227 && op <= 242) return false;  // OpAtomicLoad .. OpAtomicXor
                break;
        }
        i += wc;
    }
    for (uint32_t v : out_vars) {
        if (builtin.count(v)) return false;
    }
    for (uint32_t p : store_ptrs) {
        const auto t = id_type.find(p);
        if (t == id_type.end()) return false;
        const auto sc = ptr_sc.find(t->second);
        if (sc == ptr_sc.end()) return false;
        if (sc->second != 7 /*Function*/ && sc->second != 6 /*Private*/ && sc->second != 3 /*Output*/) return false;
    }
    return true;
}

// The game's skinned vertex shaders (vs_462a017f7dc9 in AIR: four bone indices from a uint4 attribute, three float4 rows
// of each bone matrix read from a device buffer, weights divided by dot(weights, 1)). Signature in our SPIR-V: an Input
// uvec4 variable that is loaded, and an OpDot with the constant vec4(1). Over the shader cache (14672 vertex functions,
// 4272 distinct) it marks 2212 as skinned, among them every vertex shader named as skinning in earlier analyses.
inline bool spirv_vs_skinned(const std::vector<uint32_t>& spv) {
    if (spv.size() < 5) return false;
    std::unordered_set<uint32_t> u32, f32, v4u, v4f, ptr_in_v4u, bone_vars, ones;
    std::unordered_map<uint32_t, uint32_t> fconst;  // id -> bits
    bool load_bone = false, dot_ones = false;
    for (size_t i = 5; i < spv.size();) {
        const uint32_t op = spv[i] & 0xFFFF, wc = spv[i] >> 16;
        if (wc == 0 || i + wc > spv.size()) break;
        const uint32_t* a = &spv[i + 1];
        switch (op) {
            case 21: if (wc >= 4 && a[1] == 32 && a[2] == 0) u32.insert(a[0]); break;  // OpTypeInt
            case 22: if (wc >= 3 && a[1] == 32) f32.insert(a[0]); break;               // OpTypeFloat
            case 23:                                                                    // OpTypeVector
                if (wc >= 4 && a[2] == 4) {
                    if (u32.count(a[1])) v4u.insert(a[0]);
                    else if (f32.count(a[1])) v4f.insert(a[0]);
                }
                break;
            case 32: if (wc >= 4 && a[1] == 1 && v4u.count(a[2])) ptr_in_v4u.insert(a[0]); break;  // OpTypePointer Input
            case 43: if (wc >= 4 && f32.count(a[0])) fconst[a[1]] = a[2]; break;                  // OpConstant
            case 44:                                                                               // OpConstantComposite
                if (wc == 7 && v4f.count(a[0])) {
                    bool all_one = true;
                    for (int k = 2; k < 6; ++k) {
                        auto it = fconst.find(a[k]);
                        all_one = all_one && it != fconst.end() && it->second == 0x3F800000u;
                    }
                    if (all_one) ones.insert(a[1]);
                }
                break;
            case 59: if (wc >= 4 && a[2] == 1 && ptr_in_v4u.count(a[0])) bone_vars.insert(a[1]); break;  // OpVariable
            case 61: if (wc >= 4 && bone_vars.count(a[2])) load_bone = true; break;                     // OpLoad
            case 148: if (wc >= 5 && (ones.count(a[2]) || ones.count(a[3]))) dot_ones = true; break;    // OpDot
            default: break;
        }
        if (load_bone && dot_ones) return true;
        i += wc;
    }
    return false;
}

// OpDecorate <id> BuiltIn Layer: the stage picks the layer / 3D slice of a layered pass (checked there).
inline bool spirv_writes_layer(const std::vector<uint32_t>& spirv) {
    for (size_t i = 5; i + 3 < spirv.size();) {
        const uint32_t w = spirv[i];
        const uint32_t len = w >> 16;
        if ((w & 0xffff) == 71 /* OpDecorate */ && len >= 4 && spirv[i + 2] == 11 /* BuiltIn */ &&
            spirv[i + 3] == 9 /* Layer */) {
            return true;
        }
        if ((w & 0xffff) == 72 /* OpMemberDecorate */ && len >= 5 && i + 4 < spirv.size() && spirv[i + 3] == 11 &&
            spirv[i + 4] == 9) {
            return true;
        }
        if (len == 0) break;
        i += len;
    }
    return false;
}

// [[threadgroup(n)]] parameters: OpDecorate <id> SpecId kThreadgroupSpecBase + n.
inline uint32_t spirv_threadgroup_args(const std::vector<uint32_t>& spv) {
    uint32_t mask = 0;
    for (size_t i = 5; i < spv.size();) {
        const uint32_t op = spv[i] & 0xFFFF, wc = spv[i] >> 16;
        if (wc == 0 || i + wc > spv.size() || op == 54 /* OpFunction */) break;
        if (op == 71 /* OpDecorate */ && wc >= 4 && spv[i + 2] == 1 /* SpecId */ && spv[i + 3] >= kThreadgroupSpecBase &&
            spv[i + 3] < kThreadgroupSpecBase + kThreadgroupArgs) {
            mask |= 1u << (spv[i + 3] - kThreadgroupSpecBase);
        }
        i += wc;
    }
    return mask;
}

// Input Locations a translated vertex shader reads (non-BuiltIn Input variables) and their numeric class; for a
// fragment shader, its varying inputs and their interpolation (frag_input_*). `of_the_game`: no stub and no module made
// by the runtime.
inline ShaderFacts read_shader_facts(const std::vector<uint32_t>& spv, ShaderStage stage, bool of_the_game) {
    ShaderFacts facts;
    ShaderFacts* const fn = &facts;
    // EXP kExpQcomUboCbuffers: which push-descriptor UBO bindings the module reads (bound at every draw / dispatch).
    fn->ubo_mask = ubo_cbuffers() ? spirv_ubo_binding_mask(spv) : 0u;
    const bool fragment = stage == ShaderStage::Fragment;
    // Framebuffer fetch: colour attachments the fragment shader reads as input attachments (set kFetchSet).
    fn->fb_fetch_mask = fragment ? spirv_fetch_attachment_mask(spv) : 0u;
    fn->frag_no_effects = fragment && of_the_game && spirv_fs_no_effects(spv);
    fn->skinned = stage == ShaderStage::Vertex && spirv_vs_skinned(spv);
    fn->writes_layer = spirv_writes_layer(spv);
    fn->threadgroup_args = stage == ShaderStage::Compute && of_the_game ? spirv_threadgroup_args(spv) : 0u;
    if (spv.size() < 5 || (stage != ShaderStage::Vertex && !fragment)) return facts;
    // A post-tessellation vertex function is translated to a TessellationEvaluation module (exec model 2): its
    // control-point inputs are arrays (of tess_cps vec4) and stand for the vertex inputs of the pass-through
    // vertex stage (metal_tess.cpp), which the vertex descriptor feeds.
    std::unordered_map<uint32_t, uint32_t> arr_elem, arr_len, u32_const;
    bool tes = false;
    std::unordered_map<uint32_t, uint32_t> loc, ptr_pointee, vec_comp, int_sign;
    std::unordered_map<uint32_t, uint32_t> interp;  // bit 0 Flat, 1 NoPerspective, 2 Centroid, 3 Sample
    std::unordered_set<uint32_t> builtin;
    std::unordered_map<uint32_t, uint32_t> tags;      // variable id -> the tag in its OpName
    std::vector<std::pair<uint32_t, uint32_t>> vars;  // (variable id, pointer type id)
    std::vector<uint32_t> out_vars;
    for (size_t i = 5; i < spv.size();) {
        const uint32_t op = spv[i] & 0xFFFF, wc = spv[i] >> 16;
        if (wc == 0 || i + wc > spv.size() || op == 54 /*OpFunction: globals end*/) break;
        const uint32_t* a = &spv[i + 1];
        switch (op) {
            case 5:  // OpName
                if (const uint32_t tag = wc >= 3 ? varying_tag_in_name(a + 1, wc - 2) : 0) tags[a[0]] = tag;
                break;
            case 71:  // OpDecorate
                if (wc >= 4 && a[1] == 30) loc[a[0]] = a[2];
                else if (wc >= 3 && a[1] == 11) builtin.insert(a[0]);
                else if (wc >= 3 && a[1] == 14) interp[a[0]] |= 1u;
                else if (wc >= 3 && a[1] == 13) interp[a[0]] |= 2u;
                else if (wc >= 3 && a[1] == 16) interp[a[0]] |= 4u;
                else if (wc >= 3 && a[1] == 17) interp[a[0]] |= 8u;
                break;
            case 15: tes = tes || (wc >= 3 && a[0] == 2); break;                    // OpEntryPoint TessEval
            case 16:                                                                // OpExecutionMode
                if (wc >= 3 && (a[1] == 22 || a[1] == 24)) fn->tess_domain = a[1] == 22 ? 1 : 2;
                break;
            case 43: if (wc >= 4) u32_const[a[1]] = a[2]; break;                   // OpConstant
            case 28: if (wc >= 4) { arr_elem[a[0]] = a[1]; arr_len[a[0]] = a[2]; } break;  // OpTypeArray
            case 21: if (wc >= 4) int_sign[a[0]] = a[2]; break;                    // OpTypeInt
            case 23: if (wc >= 4) vec_comp[a[0]] = a[1]; break;                    // OpTypeVector
            case 32: if (wc >= 4 && a[1] == 1) ptr_pointee[a[0]] = a[2]; break;    // OpTypePointer Input
            case 59:                                                                // OpVariable
                if (wc >= 4 && a[2] == 1) vars.emplace_back(a[1], a[0]);            // Input
                else if (wc >= 4 && a[2] == 3) out_vars.push_back(a[1]);            // Output
                break;
            default: break;
        }
        i += wc;
    }
    const auto tag_of = [&](uint32_t var) {
        const auto it = tags.find(var);
        return it != tags.end() ? it->second : 0u;
    };
    for (const auto& [var, ptr] : vars) {
        auto li = loc.find(var);
        if (builtin.count(var) || li == loc.end() || li->second >= 32) continue;
        const uint32_t bit = 1u << li->second;
        auto pi = ptr_pointee.find(ptr);
        uint32_t comp = pi != ptr_pointee.end() ? pi->second : 0u;
        if (auto ai = arr_elem.find(comp); tes && ai != arr_elem.end()) {
            if (fn->tess_cps == 0) {
                auto ci = u32_const.find(arr_len[comp]);
                fn->tess_cps = ci != u32_const.end() ? static_cast<uint8_t>(std::min<uint32_t>(ci->second, 32)) : 0;
            }
            comp = ai->second;
        }
        if (auto vi = vec_comp.find(comp); vi != vec_comp.end()) comp = vi->second;
        auto ii = int_sign.find(comp);
        if (fragment) {
            fn->frag_input_mask |= bit;
            fn->varying_tags[li->second] = tag_of(var);
            if (ii != int_sign.end()) fn->frag_input_int_mask |= bit;
            const auto it = interp.find(var);
            const uint32_t f = it != interp.end() ? it->second : 0u;
            if (f & 1u) fn->frag_input_flat_mask |= bit;
            if (f & 2u) fn->frag_input_noperspective_mask |= bit;
            if (f & 4u) fn->frag_input_centroid_mask |= bit;
            if (f & 8u) fn->frag_input_sample_mask |= bit;
            continue;
        }
        fn->vertex_input_mask |= bit;
        if (pi == ptr_pointee.end()) continue;
        if (ii != int_sign.end()) {
            fn->vertex_input_int_mask |= bit;
            if (ii->second) fn->vertex_input_sint_mask |= bit;
        }
    }
    if (!fragment) {
        for (uint32_t var : out_vars) {
            const auto li = loc.find(var);
            if (builtin.count(var) || li == loc.end() || li->second >= 32) continue;
            fn->vert_output_mask |= 1u << li->second;
            fn->varying_tags[li->second] = tag_of(var);
        }
    }
    fn->varyings_scanned = !tes;
    if (!tes) {
        fn->tess_domain = fn->tess_cps = 0;
    } else {
        if (fn->tess_domain == 0) fn->tess_domain = 1;
        if (fn->tess_cps == 0) fn->tess_cps = fn->tess_domain == 2 ? 4 : 3;  // no control-point inputs at all
    }
    return facts;
}

}  // namespace machlator::gfx::metal
