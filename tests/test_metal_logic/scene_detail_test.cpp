// metal_runtime_scene_detail.hpp: which draws are left out or drawn in part (run_metal_logic_test.py).
// With arguments: the kind of each SPIR-V file named (<path> ...), for a look at real shaders.
#include "graphics/metal/metal_runtime_scene_detail.hpp"

#include <cstdio>
#include <fstream>
#include <iterator>
#include <utility>

using namespace machlator::gfx::metal;

static int g_checks = 0, g_failed = 0;
#define CHECK(x)                                              \
    do {                                                      \
        ++g_checks;                                           \
        if (!(x)) {                                           \
            ++g_failed;                                       \
            std::printf("FAILED line %d: %s\n", __LINE__, #x); \
        }                                                     \
    } while (0)

static std::vector<uint32_t> read_words(const char* path) {
    std::ifstream f(path, std::ios::binary);
    const std::vector<char> bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    std::vector<uint32_t> words(bytes.size() / 4);
    std::memcpy(words.data(), bytes.data(), words.size() * 4);
    return words;
}

// A vertex shader's declarations: `floats` vec4 attributes, bones or none, one built-in input, `waves` sines and cosines.
static std::vector<uint32_t> shader(uint32_t floats, bool bones, uint32_t waves) {
    std::vector<uint32_t> w{0x07230203, 0x10300, 0, 1000, 0};
    const auto op = [&w](uint32_t code, std::vector<uint32_t> args) {
        w.push_back(static_cast<uint32_t>(args.size() + 1) << 16 | code);
        w.insert(w.end(), args.begin(), args.end());
    };
    op(71, {100, 11, 42});     // the built-in: BuiltIn VertexIndex
    op(22, {1, 32});           // float
    op(21, {2, 32, 0});        // uint
    op(23, {3, 1, 4});         // vec4
    op(23, {4, 2, 4});         // uvec4
    op(32, {5, 1, 3});         // pointers to inputs
    op(32, {6, 1, 4});
    op(32, {7, 1, 2});
    op(59, {7, 100, 1});
    for (uint32_t i = 0; i < floats; ++i) op(59, {5, 200 + i, 1});
    if (bones) op(59, {6, 300, 1});
    for (uint32_t i = 0; i < waves; ++i) op(12, {1, 400 + i, 9, i % 2 ? 13u : 14u, 200});
    op(12, {1, 500, 9, 31, 200});  // another instruction of the set: Sqrt
    return w;
}

int main(int argc, char** argv) {
    if (argc > 1) {
        for (int i = 1; i < argc; ++i) {
            const KernelKind k = vertex_kind(read_words(argv[i]));
            std::printf("%s %s\n", k == KernelKind::Swaying ? "plant  " : k == KernelKind::Skinned ? "bones  " : "scenery", argv[i]);
        }
        return 0;
    }
    using K = KernelKind;
    using S = ShadowDetail;
    CHECK(vertex_kind(shader(5, false, 10)) == K::Swaying);
    CHECK(vertex_kind(shader(5, false, 0)) == K::None);
    CHECK(vertex_kind(shader(5, false, 2)) == K::None);   // turned about an axis
    CHECK(vertex_kind(shader(1, false, 10)) == K::None);  // no mesh: a full-screen picture with waves in it
    CHECK(vertex_kind(shader(5, true, 0)) == K::Skinned);
    CHECK(vertex_kind(shader(5, true, 10)) == K::Skinned);
    CHECK(vertex_kind({}) == K::None && vertex_kind({1, 2, 3, 4, 5, 0}) == K::None);
    std::vector<uint32_t> cut = shader(5, false, 10);
    cut.resize(cut.size() - 2);
    CHECK(vertex_kind(cut) == K::Swaying);  // a last instruction that is not all there is not read

    CHECK(is_shadow_map(2048, 2048) && is_shadow_map(1024, 1024) && !is_shadow_map(640, 360) && !is_shadow_map(1080, 1080) &&
          !is_shadow_map(2048, 1024) && !is_shadow_map(256, 256));

    // As the game draws it, unless something is asked for.
    for (const K k : {K::None, K::Skinned, K::Swaying}) {
        CHECK(quarters_drawn(k, true, S::kAll, 4) == 4 && quarters_drawn(k, false, S::kAll, 4) == 4);
        CHECK(quarters_drawn(k, false, S::kNone, 4) == 4);  // only shadow maps have less
        CHECK(quarters_drawn(k, true, S::kNone, 4) == 0);
    }
    CHECK(quarters_drawn(K::Skinned, true, S::kMoving, 1) == 4 && quarters_drawn(K::None, true, S::kMoving, 4) == 0 &&
          quarters_drawn(K::Swaying, true, S::kMoving, 4) == 0);
    CHECK(quarters_drawn(K::None, true, S::kNoPlants, 4) == 4 && quarters_drawn(K::Swaying, true, S::kNoPlants, 4) == 0);
    CHECK(quarters_drawn(K::Swaying, true, S::kThinPlants, 4) == 2 && quarters_drawn(K::Swaying, true, S::kThinPlants, 1) == 1 &&
          quarters_drawn(K::None, true, S::kThinPlants, 4) == 4);
    CHECK(quarters_drawn(K::Swaying, false, S::kNone, 3) == 3 && quarters_drawn(K::Swaying, true, S::kAll, 3) == 3 &&
          quarters_drawn(K::None, false, S::kAll, 1) == 4);

    // The pieces: in order, inside the mesh, whole triangles, about the share asked for, and the same every time.
    for (const uint32_t indices : {480u, 483u, 2316u, 12564u, 14496u, 19080u, 20868u, 3'000'000'000u}) {
        for (uint32_t quarters = 1; quarters <= 4; ++quarters) {
            std::vector<std::pair<uint32_t, uint32_t>> runs, again;
            const uint32_t drawn = draw_part(indices, quarters, [&runs](uint32_t first, uint32_t count) { runs.push_back({first, count}); });
            draw_part(indices, quarters, [&again](uint32_t first, uint32_t count) { again.push_back({first, count}); });
            CHECK(runs == again && !runs.empty() && runs.size() == (quarters == 4 ? 1u : quarters == 2 ? 8u : 4u));
            uint64_t sum = 0, end = 0;
            bool ordered = true;
            for (const auto& [first, count] : runs) {
                ordered = ordered && first >= end && first % 6 == 0 && count % 3 == 0 && count != 0;
                end = uint64_t{first} + count;
                sum += count;
            }
            CHECK(ordered && end <= indices && sum == drawn);
            const double share = static_cast<double>(drawn) / indices;
            CHECK(share > quarters / 4.0 - 0.06 && share < quarters / 4.0 + 0.06);
        }
    }
    uint32_t small = 0, calls = 0;
    draw_part(300, 1, [&](uint32_t first, uint32_t count) { small = first + count, ++calls; });
    CHECK(small == 300 && calls == 1);

    std::printf("scene detail: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
