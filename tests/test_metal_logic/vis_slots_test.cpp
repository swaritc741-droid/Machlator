// vis_slots.hpp: which occlusion query slot answers "visible" when a draw under it was left out, which slots one copy answers,
// and which draws may mark a slot themselves (MACHLATOR_VIS_MARK).

#include <cstdio>

#include "graphics/metal/metal_runtime_vis_join.hpp"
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

    // Marked by their draws (no query was begun at that index) and counted by queries.
    std::vector<VisQuery> m{{0, 2, 4, true}, {8, 2, 5, true}, {16, 2, 6, true}, {24, 2, 7, true}, {40, 2, 8, true}, {48, 2, 10, true}};
    check(vis_run(m, 0) == 4 && vis_run(m, 4) == 1 && vis_run(m, 5) == 1, "a run ends where offsets or indices jump");
    vis_answer_by_query(m, 5);
    check(!m[1].marked && m[1].query == 5 && m[0].marked && m[2].marked, "a query begun after all answers its slot alone");
    check(vis_run(m, 0) == 1 && vis_run(m, 1) == 1 && vis_run(m, 2) == 2, "marks and queries are never copied together");
    vis_answer_by_query(m, 99);
    vis_answer_by_query(m, kVisNoQuery);
    check(m[0].marked && !m[1].marked && m[2].marked && m[3].marked, "no such slot: nothing changes");
    check(vis_answer_visible(m, 6) && m[2].query == kVisNoQuery, "a marked slot can answer visible too");

    VisDraw box;  // Unreal's: a box tested against the depth, no colour, nothing written
    box.plain_pipeline = box.only_colours = box.depth_tested = true;
    check(vis_draw_can_mark(box), "a box that is only tested");
    const auto not_with = [&](auto change, const char* what) {
        VisDraw d = box;
        change(d);
        check(!vis_draw_can_mark(d), what);
    };
    check(!vis_draw_can_mark(VisDraw{}), "nothing known: no");
    not_with([](VisDraw& d) { d.plain_pipeline = false; }, "tessellation, mesh functions, framebuffer fetch");
    not_with([](VisDraw& d) { d.only_colours = false; }, "a fragment function that discards, moves the depth or writes memory");
    not_with([](VisDraw& d) { d.colours_written = true; }, "a draw that is also seen");
    not_with([](VisDraw& d) { d.alpha_to_coverage = true; }, "alpha to coverage");
    not_with([](VisDraw& d) { d.depth_tested = false; }, "without a depth test every pixel counts");
    not_with([](VisDraw& d) { d.depth_written = true; }, "a draw that writes the depth");
    not_with([](VisDraw& d) { d.samples = 4; }, "several samples a pixel are counted one by one");
    not_with([](VisDraw& d) { d.pixels_a_fragment = 4; }, "a fragment for several pixels");
    // One render pass for two encoders (MACHLATOR_JOIN_PASSES). Unreal gives nearly every pass the buffer and asks in few.
    check(vis_may_stay_open(0, false), "a pass that asked nothing may stay open");
    check(!vis_may_stay_open(3, true), "a pass that asked copies its answers behind its end");
    check(!vis_may_stay_open(1, false) && !vis_may_stay_open(0, true), "asked, or a slot to write: the pass ends");
    check(vis_may_go_on(false, true), "without a buffer nothing is asked, whatever passes like it did");
    check(vis_may_go_on(true, false), "a buffer, and passes like it ask nothing");
    check(!vis_may_go_on(true, true), "passes like it ask: its queries are reset in front of a pass of its own");
    std::printf("vis_slots: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
