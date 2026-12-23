#pragma once

// The result slots of a pass's occlusion queries (enc_set_visibility_result_mode, metal_runtime_rec_draw_dispatch.inl).
// No Vulkan here: tests/test_metal_logic/vis_slots_test.cpp.

#include <cstdint>
#include <vector>

namespace machlator::gfx::metal {

// The slot is written "visible": no GPU query stands behind it, or its answer must not be believed.
inline constexpr uint32_t kVisNoQuery = UINT32_MAX;

struct VisQuery {
    uint64_t offset;
    uint32_t mode;   // MTLVisibilityResultMode: 1 Boolean, 2 Counting
    uint32_t query;  // index in the pass's pool, or kVisNoQuery
};

// A draw was left out while `query` counted, because its pipeline is still being built. The count is then lower than what the
// game asked about, and it would act on "nothing visible": the slot answers "visible" instead, which only costs culling.
// False: no such query (its slot answers "visible" already).
inline bool vis_answer_visible(std::vector<VisQuery>& slots, uint32_t query) {
    if (query == kVisNoQuery) return false;
    for (auto it = slots.rbegin(); it != slots.rend(); ++it) {  // the open one is among the last
        if (it->query != query) continue;
        it->query = kVisNoQuery;
        return true;
    }
    return false;
}

}  // namespace machlator::gfx::metal
