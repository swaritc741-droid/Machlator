// How much of the scene is drawn: for a game's profile whose graphics settings do not go low enough for a phone
// (Path of Exile 2, runtime/profiles/pathofexile). Off by default: every draw is made as the game asked for it.
//
// Path of Exile 2 at its lowest settings (0.5.68, log 174309, Adreno 825, 31 ms of GPU time a frame): 23.7 million indices a
// frame, 17.9 million of them four plants, drawn in the depth prepass, the shadow map and the main pass. The passes that
// write only depth take 1 ms for 1.15 million indices, at 640x360 as at 2048x2048 and with a long vertex shader as with a
// short one: the GPU's intake of geometry is the limit. So a smaller shadow map or a shorter shader gives nothing, and
// neither does a vertex shader that throws triangles away, for by then they were taken in. Fewer triangles do.
//
// Two settings:
//   * shadows: what is drawn into shadow maps;
//   * plants: how much of each plant's mesh is drawn, in quarters. The mesh is cut into 16 pieces and the same ones are left
//     out of every pass, so the prepass, the shadow and the picture agree. Leaving out whole plants would not do: which
//     instances a draw has changes with the view, and they would come and go.
// A plant is told by its vertex shader: it sways in the wind (at least four sines and cosines, over the attributes of a mesh)
// and has no bones. What moves by itself (heroes, monsters) has them.
//
// No Vulkan here: tests/test_metal_logic/scene_detail_test.cpp runs it on a PC. The recording is in
// metal_runtime_rec_encoder_types.inl (scene_detail) and metal_runtime_rec_draw_dispatch.inl.
#pragma once

#include <algorithm>
#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "metal_runtime_particles.hpp"  // KernelKind

namespace machlator::gfx::metal {

enum class ShadowDetail : int {
    kNone = 0,        // the shadow map stays empty: everything is lit
    kMoving = 1,      // only what has bones
    kNoPlants = 2,
    kThinPlants = 3,  // every plant with half its mesh
    kAll = 4,         // as the game draws it
};
constexpr uint32_t kWholePlants = 4;  // quarters of a plant's mesh

// --- For a game's profile, at any time: the next pass follows ---
void set_shadow_detail(ShadowDetail detail);
void set_plant_detail(uint32_t quarters);  // 1 .. kWholePlants

// --- Telling the vertex shaders ---
// From the SPIR-V of a vertex function: KernelKind::Swaying, KernelKind::Skinned or None.
inline KernelKind vertex_kind(const std::vector<uint32_t>& spirv) {
    constexpr uint32_t kInput = 1, kSin = 13, kCos = 14;       // storage class; GLSL.std.450
    constexpr uint32_t kMinWaves = 4, kMinAttributes = 3;
    std::unordered_set<uint32_t> built_in, uints;
    std::unordered_map<uint32_t, bool> vectors_of_uint4;       // type id -> uvec4
    std::unordered_map<uint32_t, bool> inputs;                 // pointer type id -> to a uvec4
    uint32_t waves = 0, attributes = 0;
    bool bones = false;
    for (size_t i = 5; i < spirv.size();) {
        const uint32_t op = spirv[i] & 0xFFFF, words = spirv[i] >> 16;
        if (words == 0 || i + words > spirv.size()) break;
        const uint32_t* a = &spirv[i + 1];
        switch (op) {
            case 71:  // OpDecorate <id> BuiltIn ...
                if (words >= 4 && a[1] == 11) built_in.insert(a[0]);
                break;
            case 21:  // OpTypeInt 32 0
                if (words >= 4 && a[1] == 32 && a[2] == 0) uints.insert(a[0]);
                break;
            case 23:  // OpTypeVector
                if (words >= 4) vectors_of_uint4[a[0]] = a[2] == 4 && uints.count(a[1]) != 0;
                break;
            case 32:  // OpTypePointer
                if (words >= 4 && a[1] == kInput) {
                    const auto v = vectors_of_uint4.find(a[2]);
                    inputs[a[0]] = v != vectors_of_uint4.end() && v->second;
                }
                break;
            case 59:  // OpVariable
                if (words >= 4 && a[2] == kInput && !built_in.count(a[1])) {
                    ++attributes;
                    const auto p = inputs.find(a[0]);
                    bones = bones || (p != inputs.end() && p->second);
                }
                break;
            case 12:  // OpExtInst <type> <id> <set> <instruction>
                if (words >= 5 && (a[3] == kSin || a[3] == kCos)) ++waves;
                break;
            default: break;
        }
        i += words;
    }
    if (bones) return KernelKind::Skinned;
    return waves >= kMinWaves && attributes >= kMinAttributes ? KernelKind::Swaying : KernelKind::None;
}

// --- What is drawn ---
// Is a target of this size, in a pass that writes only depth, a shadow map? The scene's own depth has the picture's shape.
constexpr bool is_shadow_map(uint32_t width, uint32_t height) {
    return width == height && width >= 512 && (width & (width - 1)) == 0;
}
// How many quarters of its triangles a draw keeps; 0 = it is left out.
constexpr uint32_t quarters_drawn(KernelKind shader, bool shadow_map, ShadowDetail shadows, uint32_t plants) {
    const bool plant = shader == KernelKind::Swaying;
    if (shadow_map) {
        if (shadows == ShadowDetail::kNone) return 0;
        if (shadows == ShadowDetail::kMoving && shader != KernelKind::Skinned) return 0;
        if (shadows == ShadowDetail::kNoPlants && plant) return 0;
        if (shadows == ShadowDetail::kThinPlants && plant) return std::min(plants, 2u);
    }
    return plant ? plants : kWholePlants;
}

// A mesh drawn in part: `draw(first, count)` for each run of indices that stays, of a list of triangles. Cut between pairs of
// triangles, so that the two halves of a leaf stay together where the mesh has them side by side. Returns the indices drawn.
constexpr uint32_t kPieces = 16;
constexpr uint32_t kThinFrom = 480;  // a smaller mesh is drawn whole: it costs nothing
template <typename Draw>
uint32_t draw_part(uint32_t indices, uint32_t quarters, Draw&& draw) {
    if (quarters >= kWholePlants || indices < kThinFrom) {
        draw(0u, indices);
        return indices;
    }
    // Of every four pieces: one, two that are not side by side, or three.
    const auto stays = [quarters](uint32_t piece) {
        const uint32_t at = piece % 4;
        return quarters == 3 ? at != 3 : quarters == 2 ? at % 2 == 0 : at == 0;
    };
    const uint32_t pairs = indices / 6;
    const auto start = [pairs, indices](uint32_t piece) {
        return piece == kPieces ? indices : static_cast<uint32_t>(uint64_t{pairs} * piece / kPieces) * 6;
    };
    uint32_t drawn = 0;
    for (uint32_t piece = 0; piece < kPieces;) {
        if (!stays(piece)) {
            ++piece;
            continue;
        }
        const uint32_t first = start(piece);
        while (piece < kPieces && stays(piece)) ++piece;
        draw(first, start(piece) - first);
        drawn += start(piece) - first;
    }
    return drawn;
}

}  // namespace machlator::gfx::metal
