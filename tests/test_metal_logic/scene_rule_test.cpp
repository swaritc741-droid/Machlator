// Which picture the FSR 3.1 frame generation may take for the scene without the interface (metal_runtime_scene_rule.hpp):
// whole frames of different engines, pass by pass, into drawables that still hold what was shown seven frames ago. The copy
// made before the first pass allowed must hold this frame's scene and nothing of its interface.
#include "graphics/metal/metal_runtime_scene_rule.hpp"

#include <cstdio>
#include <string>
#include <vector>

using namespace machlator::gfx::metal;

namespace {

enum class Load { kKeep, kClear, kAny };
struct Pass {
    Load load;
    uint32_t draws;
    char what;          // s = the scene over the whole drawable, u = interface on top, e = something before the upscaler pass
    bool copy = false;  // a blit copy instead of a render pass
};
struct Picture {
    int scene = -1;   // the frame whose scene it holds, -1 = none (black)
    int over = 0;     // interface passes drawn on it
};
struct Engine {
    const char* name;
    std::vector<Pass> passes;
    bool has_copy;  // a scene without the interface can be had
};

int g_failed = 0;
void check(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++g_failed;
}

void run(const Engine& e) {
    constexpr int kImages = 7, kFrames = 40;
    Picture images[kImages];
    int copies = 0, wrong = 0;
    uint64_t newest = 0;
    for (int f = 0; f < kFrames; ++f) {
        Picture& d = images[f % kImages];
        uint64_t held = 0;  // layer_next_drawable
        bool copied = false;
        for (const Pass& p : e.passes) {
            if (p.what != 'e') newest = static_cast<uint64_t>(f) + 1;  // the upscaler pass comes before the scene
            if (p.load == Load::kKeep && !p.copy && !copied && scene_rule::scene_in(held, newest) != 0) {
                copied = true;
                ++copies;
                if (d.scene != f || d.over != 0) ++wrong;
            }
            if (!p.copy && p.load != Load::kKeep) d = Picture{};
            if (p.draws > 0 || p.copy) {
                if (p.what == 's') d = Picture{f, 0};
                else ++d.over;
            }
            held = p.copy ? scene_rule::after_copy(newest)
                          : scene_rule::after_pass(held, p.load == Load::kKeep, p.draws, newest);
        }
    }
    check(wrong == 0, std::string(e.name) + ": every copy is this frame's scene (" + std::to_string(copies) + " copies, " +
                          std::to_string(wrong) + " wrong)");
    check((copies == kFrames) == e.has_copy && (copies == 0) == !e.has_copy,
          std::string(e.name) + (e.has_copy ? ": one in every frame" : ": none, the whole picture is used"));
}

}  // namespace

int main() {
    run({"RE Engine: cleared early, then one pass over the drawable", {{Load::kClear, 0, 'e'}, {Load::kKeep, 1, 's'}}, false});
    run({"Cyberpunk 2077: one pass that loads, nothing before it", {{Load::kKeep, 1, 's'}}, false});
    run({"Unreal: the scene, then the interface", {{Load::kAny, 1, 's'}, {Load::kKeep, 40, 'u'}}, true});
    run({"the scene with a pass that loads, then the interface", {{Load::kKeep, 1, 's'}, {Load::kKeep, 9, 'u'}}, true});
    run({"cleared, the scene, the interface in two passes",
         {{Load::kClear, 0, 's'}, {Load::kKeep, 1, 's'}, {Load::kKeep, 9, 'u'}, {Load::kKeep, 2, 'u'}}, true});
    run({"the scene copied in, then the interface", {{Load::kKeep, 0, 's', true}, {Load::kKeep, 12, 'u'}}, true});
    run({"something drawn before the upscaler pass, then the scene", {{Load::kClear, 3, 'e'}, {Load::kKeep, 1, 's'}}, false});
    run({"the same, then the interface",
         {{Load::kClear, 3, 'e'}, {Load::kKeep, 1, 's'}, {Load::kKeep, 5, 'u'}}, true});
    run({"the scene drawn and cleared again", {{Load::kAny, 1, 's'}, {Load::kClear, 0, 's'}, {Load::kKeep, 5, 'u'}}, false});
    check(scene_rule::scene_in(0, 0) == 0, "no upscaler pass yet: no copy");

    using scene_rule::Between;
    using scene_rule::between_draws;
    check(between_draws(0, 0, false, false) == Between::kNotYet && between_draws(0, 0, false, true) == Between::kNotYet,
          "one pass for both: nothing before the scene is drawn");
    check(between_draws(1, 3, true, true) == Between::kHere && between_draws(1, 6, true, true) == Between::kHere,
          "one pass for both: a copy between the scene and the first pipeline that blends");
    check(between_draws(1, 3, true, false) == Between::kNever, "one pass for both: what follows does not blend, no copy");
    check(between_draws(1, 3, false, true) == Between::kNever, "one pass for both: the first draw does not fill the screen, no copy");
    check(between_draws(1, 3000, true, true) == Between::kNever && between_draws(40, 9000, true, true) == Between::kNever,
          "a 3D scene drawn straight into the drawable: no copy before its first glass");
    check(between_draws(2, 6, true, true) == Between::kNever, "something more was drawn over the scene already: no copy");
    std::printf(g_failed ? "%d FAILED\n" : "all passed\n", g_failed);
    return g_failed ? 1 : 0;
}