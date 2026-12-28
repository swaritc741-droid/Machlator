// A value the game gives one of its function constants, lowered to a limit: for a game's profile whose shaders take from a
// constant how finely they draw (Assassin's Creed Shadows, runtime/profiles/acshadows). None by default.
//
// Its ground is split into triangles by functions of Apple's shader converter. Their constant max_tessellation_factor_fc is
// the most parts an edge may be cut into: the game sets 64, its ground asks for 8 at the most. Lowered to 4 an edge has half
// as many. Both sides of an edge get the same number, so the pieces still meet.
//
// No Vulkan here: tests/test_metal_logic/constant_limit_test.cpp runs it on a PC.
#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace machlator::gfx::metal {

struct ConstantLimit {
    std::string name;  // empty: nothing is limited
    uint32_t most = 0;
};

// Set before the game's code runs, read by the threads that make its functions.
inline ConstantLimit g_constant_limit;
inline void limit_function_constant(std::string_view name, uint32_t most) { g_constant_limit = {std::string(name), most}; }

template <typename T>
bool lower_number(T most, std::vector<uint8_t>& bytes) {
    T v;
    if (bytes.size() != sizeof(v)) return false;
    std::memcpy(&v, bytes.data(), sizeof(v));
    if (!(v > most)) return false;
    std::memcpy(bytes.data(), &most, sizeof(most));
    return true;
}

// `bytes`: the value, of MTLDataType `type`. True: it was above the limit and is the limit now. Single numbers only.
inline bool lower_to_limit(const ConstantLimit& limit, std::string_view name, uint32_t type, std::vector<uint8_t>& bytes) {
    if (limit.name.empty() || name != limit.name) return false;
    switch (type) {
        case 3: return lower_number(static_cast<float>(limit.most), bytes);     // MTLDataTypeFloat
        case 29: return lower_number(static_cast<int32_t>(limit.most), bytes);  // Int
        case 33: return lower_number(limit.most, bytes);                        // UInt
        default: return false;
    }
}

}  // namespace machlator::gfx::metal
