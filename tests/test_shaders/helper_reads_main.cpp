// Applies runtime/graphics/metal/spirv_helpers.hpp to a module: <in.spv> <out.spv> [each | writes]: a swap behind each read
// whatever the shader is like, or the trial that keeps the one swap at the end of a shader that writes an image.
// For run_helper_reads_exec_test.py.
#include "graphics/metal/spirv_helpers.hpp"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>

int main(int argc, char** argv) {
    if (argc != 3 && argc != 4) return 2;
    std::ifstream in(argv[1], std::ios::binary);
    const std::vector<char> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::vector<uint32_t> words(bytes.size() / 4);
    std::memcpy(words.data(), bytes.data(), words.size() * 4);
    const bool each = argc == 4 && std::strcmp(argv[3], "each") == 0, writes = argc == 4 && std::strcmp(argv[3], "writes") == 0;
    if (argc == 4 && !each && !writes) return 2;
    const auto kept = machlator::gfx::metal::keep_helpers_through_reads(words, each, writes);
    std::ofstream(argv[2], std::ios::binary)
        .write(reinterpret_cast<const char*>(words.data()), static_cast<std::streamsize>(words.size() * 4));
    std::printf("%u %s\n", kept.reads, kept.at_end ? "end" : "each");
    return 0;
}