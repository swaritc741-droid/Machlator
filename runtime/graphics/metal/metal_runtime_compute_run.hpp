#pragma once

// Which barrier a dispatch of the game needs, and which the end of a compute encoder.
//
// The end of an encoder makes what its dispatches wrote visible to everything that may follow (draws, copies, indirect
// arguments), and the first dispatch of an encoder waits for everything that came before. Where one compute encoder follows
// another, both were recorded with nothing in between, up to 0.6.5: two waits, and two times the shader caches emptied, for
// what one compute -> compute barrier does. Now the end of an encoder only owes its barrier (CmdHandle::owes): whoever takes
// the command buffer's handle to record anything records it first, except the first dispatch of the next encoder, which goes
// on as if the encoder before had not ended.
//
// This part decides; it knows no Vulkan (tests/test_metal_logic/compute_run_test.cpp). metal_runtime*: not a part of the
// translator (tools/translator_id.py), a change here leaves the shader cache alone.

namespace machlator::gfx::metal::compute_run {

enum class Before {
    kNothing,     // the encoder is concurrent and its dispatches are independent of each other
    kDispatches,  // compute writes -> compute (and the indirect arguments, if the dispatch has some)
    kAll,         // draws, copies and dispatches -> compute (and the indirect arguments)
};

struct Dispatch {
    bool after_dispatches = false;  // the last thing recorded was a dispatch, and its writes are visible to nobody else yet
    bool went_on = false;           // ... of an encoder that has ended since
    bool concurrent = false;        // the game made the encoder a concurrent one
    bool barrier_due = false;       // its first dispatch, or the first after a barrier of the game
    bool indirect = false;
    bool indirect_ready = false;    // the encoder's last barrier held for indirect arguments as well
};

inline Before before(const Dispatch& d) {
    if (d.concurrent && !d.barrier_due && d.after_dispatches && (!d.indirect || d.indirect_ready)) return Before::kNothing;
    if (!d.after_dispatches) return Before::kAll;
    // The arguments may come from the work in front of the encoder before, whose first barrier did not hold for them.
    if (d.went_on && d.indirect) return Before::kAll;
    return Before::kDispatches;
}

}  // namespace machlator::gfx::metal::compute_run
