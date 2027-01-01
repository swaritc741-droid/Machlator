// Occlusion queries and render passes that are joined (metal_runtime_rec_pass_join.inl). Not in vis_slots.hpp: that file counts
// for the number of the shader translator (tools/translator_id.py).

#pragma once

#include <cstdint>

namespace machlator::gfx::metal {

// One render pass for two encoders (pass_join, metal_runtime_rec_pass_join.inl). Unreal gives nearly every pass a result
// buffer and asks in few of them, so having one says nothing.
// May the pass of an encoder that ended stay open? Not when it asked: the answers are copied behind the pass.
inline bool vis_may_stay_open(uint32_t asked, bool has_slots) { return asked == 0 && !has_slots; }
// May an encoder go on in the open pass? Not when passes with its attachments ask: the queries are reset in front of a pass.
// One that asks for the first time finds none reserved, as in a pass of its own: "visible" once, and reserved from then on.
inline bool vis_may_go_on(bool has_buffer, bool expected_to_ask) { return !has_buffer || !expected_to_ask; }

}  // namespace machlator::gfx::metal
