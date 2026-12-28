// metal_runtime_constant_limit.hpp: a function constant lowered to a limit (run_metal_logic_test.py).
#include "graphics/metal/metal_runtime_constant_limit.hpp"

#include <cstdio>

using namespace machlator::gfx::metal;

static int g_bad = 0;
#define CHECK(x) \
    do { \
        if (!(x)) { \
            std::printf("FAIL line %d: %s\n", __LINE__, #x); \
            ++g_bad; \
        } \
    } while (0)

template <typename T>
static std::vector<uint8_t> bytes_of(T v) {
    std::vector<uint8_t> b(sizeof(v));
    std::memcpy(b.data(), &v, sizeof(v));
    return b;
}

int main() {
    const char* const kFactor = "max_tessellation_factor_fc";
    const ConstantLimit none;
    auto b = bytes_of(64.0f);
    CHECK(!lower_to_limit(none, kFactor, 3, b) && b == bytes_of(64.0f));
    CHECK(!lower_to_limit(none, "", 3, b));

    const ConstantLimit four{kFactor, 4};
    CHECK(lower_to_limit(four, kFactor, 3, b) && b == bytes_of(4.0f));
    CHECK(!lower_to_limit(four, kFactor, 3, b));  // at the limit already
    b = bytes_of(2.0f);
    CHECK(!lower_to_limit(four, kFactor, 3, b) && b == bytes_of(2.0f));
    b = bytes_of(64.0f);
    CHECK(!lower_to_limit(four, "vertex_shader_output_size_fc", 3, b) && b == bytes_of(64.0f));
    CHECK(!lower_to_limit(four, "", 3, b));
    CHECK(!lower_to_limit(four, kFactor, 4, b) && b == bytes_of(64.0f));  // a vector's type
    b = bytes_of(uint32_t{64});
    CHECK(lower_to_limit(four, kFactor, 33, b) && b == bytes_of(uint32_t{4}));
    b = bytes_of(int32_t{-1});
    CHECK(!lower_to_limit(four, kFactor, 29, b) && b == bytes_of(int32_t{-1}));
    std::vector<uint8_t> empty;  // a constant set without a value
    CHECK(!lower_to_limit(four, kFactor, 3, empty) && empty.empty());

    limit_function_constant(kFactor, 4);
    b = bytes_of(64.0f);
    CHECK(lower_to_limit(g_constant_limit, kFactor, 3, b) && b == bytes_of(4.0f));

    if (g_bad) std::printf("%d checks failed\n", g_bad);
    else std::printf("constant_limit: all checks passed\n");
    return g_bad ? 1 : 0;
}
