#pragma once
// Where in a command buffer a GPU fault stopped the GPU, told from its timestamps. Each unit of work (a render pass, a
// dispatch) has the time of its end written into a query slot. After a fault the kernel skips what is left of the submission,
// so the slots of the units it skipped stay as they were: empty, or with the time of their last use, many frames ago.
//
// metal_runtime*: not a part of the translator, whose shaders stay as they are. No Vulkan here (fault_point_test.cpp).

#include <cstddef>
#include <cstdint>

namespace machlator::gfx::metal {

// The first of the `n` units whose end was not written, `n` = all were. ts / written: the slots in the order of the work.
// `after`: a time the GPU had reached before this command buffer (0 = not known). `slack`: how much earlier than the latest
// one a time may be and still count (the same unit as ts); a slot's last use lies far more than that behind.
inline size_t first_unwritten(const uint64_t* ts, const uint8_t* written, size_t n, uint64_t after, uint64_t slack) {
    uint64_t latest = after;
    for (size_t i = 0; i < n; ++i) {
        if (!written[i] || ts[i] + slack < latest) return i;
        if (ts[i] > latest) latest = ts[i];
    }
    return n;
}

// The same for one command buffer after another, in the order they ended: remembers how far the GPU has got. Its clock may
// begin anew when the kernel resets the GPU after a fault; then every time would look old, so after several command buffers
// that lie wholly behind the time remembered is dropped.
//
// `apart`: how long before the end of the one collected last a command buffer may have begun. With two queues whose parts
// take turns by events one of them always begins long before the other has ended. 0.6.8 to 0.6.31 allowed `slack` (1 ms) here
// as well: every command buffer of the second queue counted as skipped and was missing from the GPU profile, and its work
// showed as pauses (Assassin's Creed Shadows, log 014230: 7.5 ms a frame).
struct FaultPoints {
    static constexpr uint32_t kBehindMost = 8;
    uint64_t reached = 0;
    uint32_t behind = 0;

    size_t look(const uint64_t* ts, const uint8_t* written, size_t n, uint64_t slack, uint64_t apart = 0) {
        const size_t at = first_unwritten(ts, written, n, reached > apart ? reached - apart : 0, slack);
        if (at == n) {
            if (n != 0 && ts[n - 1] > reached) reached = ts[n - 1];
            behind = 0;
        } else if (at != 0) {
            behind = 0;
        } else if (++behind >= kBehindMost) {
            reached = 0;
            behind = 0;
        }
        return at;
    }
    // The GPU's clock is taken to have begun anew: nothing is known of what came before.
    void begin_anew() {
        reached = 0;
        behind = 0;
    }
};

// Whether command buffer `submit_seq` may be named as the place of a fault that was seen when number `seen_at` was done; `at`:
// what look() said of it. One that ended some of its units and then no more was cut short, and the completion thread may be a
// few numbers behind the GPU. One that ended none was skipped behind the faulting one; further on that is the clock which began
// anew with the GPU's reset (0.6.8 named such command buffers, 11 to 28 numbers behind the fault).
constexpr uint64_t kFaultNear = 16;
constexpr bool may_name(uint64_t submit_seq, uint64_t seen_at, size_t at) {
    return submit_seq >= seen_at && submit_seq - seen_at <= (at == 0 ? 1 : kFaultNear);
}

// Is every frame to be timed now, not one in several? For a while after a fault, as they tend to come again, until enough of
// them have been named. `fault_ns`: when the last fault was seen, 0 = none yet.
constexpr int64_t kFaultWatchNs = 20'000'000'000;
constexpr uint32_t kFaultsNamedMost = 16;
constexpr bool watch_for_faults(int64_t now_ns, int64_t fault_ns, uint32_t named) {
    return fault_ns != 0 && now_ns - fault_ns < kFaultWatchNs && named < kFaultsNamedMost;
}

}  // namespace machlator::gfx::metal
