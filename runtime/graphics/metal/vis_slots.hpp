#pragma once

// The result slots of a pass's occlusion queries (enc_set_visibility_result_mode, metal_runtime_rec_draw_dispatch.inl).
// No Vulkan here: tests/test_metal_logic/vis_slots_test.cpp.

#include <cstddef>
#include <cstdint>
#include <vector>

namespace machlator::gfx::metal {

// The slot is written "visible": no GPU query stands behind it, or its answer must not be believed.
inline constexpr uint32_t kVisNoQuery = UINT32_MAX;

struct VisQuery {
    uint64_t offset;
    uint32_t mode;   // MTLVisibilityResultMode: 1 Boolean, 2 Counting
    uint32_t query;  // index in the pass's pool, or kVisNoQuery
    bool marked = false;  // the answer is what the draws wrote to the pool's marks at that index; no query was begun there
};

// The open slot of index `query`: null when it answers "visible" already.
inline VisQuery* vis_slot_of(std::vector<VisQuery>& slots, uint32_t query) {
    if (query == kVisNoQuery) return nullptr;
    for (auto it = slots.rbegin(); it != slots.rend(); ++it) {  // the open one is among the last
        if (it->query == query) return &*it;
    }
    return nullptr;
}

// The slot's query is begun after all: one of its draws cannot mark.
inline void vis_answer_by_query(std::vector<VisQuery>& slots, uint32_t query) {
    if (VisQuery* s = vis_slot_of(slots, query)) s->marked = false;
}

// A draw was left out while `query` counted, because its pipeline is still being built. The count is then lower than what the
// game asked about, and it would act on "nothing visible": the slot answers "visible" instead, which only costs culling.
// False: no such query (its slot answers "visible" already).
inline bool vis_answer_visible(std::vector<VisQuery>& slots, uint32_t query) {
    VisQuery* s = vis_slot_of(slots, query);
    if (!s) return false;
    s->query = kVisNoQuery;
    return true;
}

// How many of the slots from `at` on one copy can answer: indices and offsets that follow each other, from the same source.
inline size_t vis_run(const std::vector<VisQuery>& slots, size_t at) {
    size_t n = 1;
    while (at + n < slots.size() && slots[at + n].query == slots[at + n - 1].query + 1 &&
           slots[at + n].offset == slots[at + n - 1].offset + 8 && slots[at + n].marked == slots[at].marked) {
        ++n;
    }
    return n;
}

// A draw under an open slot. May its own fragments say that it was seen (MACHLATOR_VIS_MARK)? Its fragment function is
// replaced by one that writes the slot and is run after the depth and stencil tests, so the game's must have nothing to do.
struct VisDraw {
    bool plain_pipeline = false;   // rasterized, from a vertex and at most a fragment function; no framebuffer fetch
    bool only_colours = false;     // nothing but colours comes out of the fragment function: no discard, depth, memory writes
    bool colours_written = false;  // an attachment takes them
    bool alpha_to_coverage = false;
    bool depth_tested = false;
    bool depth_written = false;
    uint32_t samples = 1;             // a fragment that covers several samples counts for each of them
    uint32_t pixels_a_fragment = 1;   // variable rate shading
};
inline bool vis_draw_can_mark(const VisDraw& d) {
    return d.plain_pipeline && d.only_colours && !d.colours_written && !d.alpha_to_coverage && d.depth_tested && !d.depth_written &&
           d.samples == 1 && d.pixels_a_fragment == 1;
}

}  // namespace machlator::gfx::metal
