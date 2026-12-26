// The empty fragment stage of depth-only pipelines (metal_runtime_empty_fragment.hpp): is it the module it says it is? With an
// argument the words are written to that file as well (for spirv-val).
#include "../../runtime/graphics/metal/metal_runtime_empty_fragment.hpp"

#include <cstdio>
#include <cstring>
#include <iterator>

int main(int argc, char** argv) {
    const auto& w = machlator::gfx::metal::kEmptyFragment;
    const size_t n = std::size(w);
    int bad = 0, entries = 0, functions = 0, open = 0;
    const auto check = [&](bool ok, const char* what) {
        if (ok) return;
        std::printf("FAILED: %s\n", what);
        ++bad;
    };
    check(w[0] == 0x07230203, "magic");
    size_t i = 5;
    while (i < n) {
        const uint32_t words = w[i] >> 16, op = w[i] & 0xFFFF;
        if (words == 0 || i + words > n) {
            check(false, "an instruction runs past the end");
            break;
        }
        for (uint32_t k = 1; k < words && op != 15 && op != 17 && op != 14 && op != 16; ++k) check(w[i + k] < w[3], "an id beyond the bound");
        if (op == 15 /* OpEntryPoint */) {
            ++entries;
            check(w[i + 1] == 4 /* Fragment */, "the entry point is a fragment function");
            check(std::strcmp(reinterpret_cast<const char*>(&w[i + 3]), "main") == 0, "it is called main");
            check(words == 5, "it has no inputs and no outputs");
        }
        if (op == 54) ++functions, ++open;
        if (op == 56) --open;
        check(op != 59 /* OpVariable */ && op != 62 /* OpStore */, "it does nothing");
        i += words;
    }
    check(i == n && entries == 1 && functions == 1 && open == 0, "one whole function");
    if (argc > 1) {
        std::FILE* f = std::fopen(argv[1], "wb");
        check(f && std::fwrite(w, 4, n, f) == n, "the file was written");
        if (f) std::fclose(f);
    }
    std::printf("empty_fragment: %s\n", bad ? "FAILED" : "passed");
    return bad != 0;
}
