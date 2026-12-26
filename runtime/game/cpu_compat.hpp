#pragma once

// CPU compatibility patches of the main executable: macOS ARM64 games are built for Apple M1 (ARMv8.5 with SHA3 and
// FRINTTS) and use its instructions unconditionally; phones with older cores get equivalent code instead. The sites
// are found by instruction encoding, so this works for any game.

#include <cstddef>

namespace machlator::loader {
struct LoadedImage;
}

namespace machlator::game {

// Applies whatever this CPU needs (nothing on a CPU that has the features). Called once the image is mapped, before
// any of its code runs.
void apply_cpu_compat_patches(loader::LoadedImage* img);

// The same for code a program put into memory by itself (a game's modules it maps without dyld), just before that memory
// becomes executable: its reads of the Mac's thread register, and pointer signing with the key that Android makes anew for
// each thread (pac_a_key.hpp). The memory is made readable and writable here; the caller sets the protection the program
// asked for afterwards. See darwin::set_exec_memory_hook.
void patch_memory_made_executable(void* addr, size_t len);

// Rewrites every LDAPR in the image's code to LDAR. Call it before any of that code runs, but after the profile's own
// patches: they find their places by the original instructions (one Cyberpunk 2077 signature is anchored on an LDAPRB).
void strengthen_acquire_loads(loader::LoadedImage* img);

}  // namespace machlator::game
