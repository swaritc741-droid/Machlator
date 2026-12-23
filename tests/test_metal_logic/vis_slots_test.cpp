// vis_slots.hpp: which occlusion query slot answers "visible" when a draw under it was left out.

#include <cstdio>

#include "graphics/metal/vis_slots.hpp"

namespace {
int g_checks = 0, g_failed = 0;
void check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) {
        ++g_failed;
        std::printf("FAILED: %s\n", what);
    }
}
}  // namespace

int main() {
    using namespace machlator::gfx::metal;
    std::vector<VisQuery> s{{0, 2, 10}, {8, 2, 11}, {16, 1, 12}, {24, 2, kVisNoQuery}};
    check(vis_answer_visible(s, 11), "the open query");
    check(s[1].query == kVisNoQuery && s[1].offset == 8 && s[1].mode == 2, "its slot keeps its place and mode");
    check(s[0].query == 10 && s[2].query == 12, "the others keep their GPU answers");
    check(!vis_answer_visible(s, 11), "a second draw left out under it changes nothing");
    check(!vis_answer_visible(s, kVisNoQuery), "a slot without a query");
    check(!vis_answer_visible(s, 99), "a query of another pass");
    check(vis_answer_visible(s, 10) && s[0].query == kVisNoQuery, "the first of the pass");
    std::vector<VisQuery> none;
    check(!vis_answer_visible(none, 0), "a pass without queries");
    std::printf("vis_slots: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
