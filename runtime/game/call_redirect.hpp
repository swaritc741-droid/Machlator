#pragma once

// Calls of a guest image that go to a function of the runtime instead. A BL reaches 128 MB and the runtime's library lies
// further away, so each call goes to a stub near the image that jumps on; the link register still points after the call.

#include <cstddef>
#include <cstdint>

namespace machlator::loader {
struct LoadedImage;
}

namespace machlator::game {

struct CallRedirect {
    const char* name;
    uint64_t at;  // the BL, as a mapped address
    void* to;     // takes the arguments of the function that was called
};

// All of them or none: every word must still be a BL, the stubs are written first and then the calls as one group
// (apply_patch_group). To be used before the program runs. A failure is logged and leaves the program as it was.
bool redirect_calls(const loader::LoadedImage& img, const CallRedirect* calls, size_t count, const char* group);

}  // namespace machlator::game
