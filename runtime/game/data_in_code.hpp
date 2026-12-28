#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <utility>
#include <vector>

#include "../loader/dyld_compat.hpp"

namespace machlator::game {

// LC_DATA_IN_CODE: the jump tables and constants the compiler put between the instructions. A word there that looks
// like a searched instruction is data, and patching it would change it.
class DataInCode {
public:
    explicit DataInCode(const loader::LoadedImage* img) {
        struct Entry {
            uint32_t offset;  // from the Mach-O header, which is mapped at img->base
            uint16_t length, kind;
        };
        const auto& lc = img->parsed.data_in_code;
        const uint8_t* at = img->parsed.slice_data();
        if (!at || lc.datasize < sizeof(Entry) ||
            static_cast<uint64_t>(lc.dataoff) + lc.datasize > img->parsed.slice_size) return;
        ranges_.reserve(lc.datasize / sizeof(Entry));
        for (size_t i = 0; i + sizeof(Entry) <= lc.datasize; i += sizeof(Entry)) {
            Entry e;
            std::memcpy(&e, at + lc.dataoff + i, sizeof(e));
            const uintptr_t lo = static_cast<uintptr_t>(img->base) + e.offset;
            ranges_.push_back({lo, lo + e.length});
        }
        std::sort(ranges_.begin(), ranges_.end());
    }
    bool covers(const void* p) const {
        const auto a = reinterpret_cast<uintptr_t>(p);
        auto it = std::upper_bound(ranges_.begin(), ranges_.end(), std::pair<uintptr_t, uintptr_t>{a, ~uintptr_t{0}});
        return it != ranges_.begin() && a < std::prev(it)->second;
    }

private:
    std::vector<std::pair<uintptr_t, uintptr_t>> ranges_;
};

}  // namespace machlator::game
