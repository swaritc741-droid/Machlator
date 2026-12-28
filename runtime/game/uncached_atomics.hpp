#pragma once

namespace machlator::loader {
struct LoadedImage;
}

namespace machlator::game {

// Where the graphics driver has only uncached memory for the game's buffers (core/uncached_memory.hpp is on): every atomic
// instruction in the image's code asks first whether its address lies there. Nothing where it is off. Call it before any
// of that code runs, but after everything that finds its places by the original instructions.
void guard_uncached_atomics(loader::LoadedImage* img);

}  // namespace machlator::game
