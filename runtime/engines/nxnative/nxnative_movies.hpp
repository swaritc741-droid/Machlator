#pragma once

// The movies of games packed by nxnative. Several Switch 2 games send every picture of a movie through a neural network
// (nn::ndve), and nxnative computes it with twelve small kernels of its own. The network only adds a correction to the
// decoded picture, and it costs more than ten billion multiplications a picture, 60 times a second: compiled for an Adreno
// 825 its layers alone come to 30 to 40 ms a picture (estimated from the machine code, 2026-12-23). So the kernels are
// replaced by ones that show the decoded picture as it is and enlarge it with plain linear filtering.
// MACHLATOR_MOVIE_NETWORK=1 keeps the network.

#include <string>
#include <vector>

namespace machlator::engines::nxnative {

// The Metal source to use in place of a library with these functions; nullptr when it is not the movies' library.
const char* plain_movie_kernels(const std::vector<std::string>& functions);

}  // namespace machlator::engines::nxnative