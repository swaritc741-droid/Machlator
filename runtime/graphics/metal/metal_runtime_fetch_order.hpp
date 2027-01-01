// A pass whose colour attachments some of its fragment functions read back ([[color(n)]]), on a driver that orders those
// reads only for the pipelines made with it (g_fetch_readers): what the other draws write has to be made visible to a draw
// that reads, and a draw that writes has to wait for the reads before it. Which draw needs which barrier. No Vulkan here, so
// tests/test_metal_logic runs it on a PC.
//
// Two reading draws in a row need none: the driver orders them, as it orders the fragments of one draw. That it still does
// when a draw of the other kind stood between them is not known, so such a draw ends the row even when it wrote no colour.
#pragma once

#include <cstdint>

namespace machlator::gfx::metal {

// All zero = in the middle of a pass and nothing known (a secondary command buffer): both kinds wait at their first draw.
class FetchOrder {
public:
    enum class Wait : uint8_t {
        kNone,
        kForWrites,  // the colour writes so far, before this draw's reads
        kForReads,   // the reads so far, before this draw's colour writes
    };

    // What the pass loads or clears counts as written.
    void begin_pass() {
        shown_ = false;
        settled_ = true;
        reading_ = false;
    }

    // The next draw: does it read the attachments, does it write any?
    Wait draw(bool reads, bool writes) {
        if (reads) {
            const bool wait = !shown_ && !reading_;
            shown_ = (shown_ || wait) && !writes;
            settled_ = false;
            reading_ = true;
            return wait ? Wait::kForWrites : Wait::kNone;
        }
        reading_ = false;
        if (!writes) return Wait::kNone;
        shown_ = false;
        const bool wait = !settled_;
        settled_ = true;
        return wait ? Wait::kForReads : Wait::kNone;
    }

private:
    bool shown_ = false;    // all that was written is visible to a draw that reads
    bool settled_ = false;  // no read may still be under way
    bool reading_ = false;  // the draw before was a reading one
};

}  // namespace machlator::gfx::metal
