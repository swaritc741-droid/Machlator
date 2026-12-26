#pragma once
// The text of a library made from Metal source (newLibraryWithSource:), kept while the game holds the library. A function
// is made from the whole text (msl::make_msl_function), and a source has several entry points: SPIRV-Cross with nxnative's
// tools writes six, in some 80 KB. Until 0.5.98 the library kept the text once for every entry point, about
// 500 KB a shader, each piece in a mapping of its own: Elden Ring reached the 65530 mappings a process may have at some
// 6000 of its 21000 shaders and ended (logs of 2026-12-24). Now it is one copy of the text, packed (17 KB of 80 on average),
// and a function's bytes are put together when the game asks for the function.
// No Vulkan and no Objective-C here: tests/test_msl/msl_test.cpp.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "msl_to_air.hpp"

namespace machlator::gfx::metal::msl {

// zlib's two calls, given from outside: Android's own library is opened by name. Without them the text stays as it is.
struct TextPacking {
    size_t (*pack)(const void* from, size_t size, void* to, size_t room) = nullptr;     // bytes written, 0 = did not fit
    bool (*unpack)(const void* from, size_t size, void* to, size_t result) = nullptr;   // false = damaged
};

class SourceText {
public:
    SourceText(const std::string& source, MslOptions opts, const TextPacking& packing)
        : size_(source.size()), opts_(std::move(opts)), packing_(packing) {
        if (packing.pack && packing.unpack && size_ >= kWorthPacking) {
            std::vector<uint8_t> room(size_ - size_ / 4);  // less than a quarter saved is not worth the unpacking
            if (const size_t n = packing.pack(source.data(), size_, room.data(), room.size()); n != 0 && n <= room.size()) {
                bytes_.assign(room.begin(), room.begin() + static_cast<std::ptrdiff_t>(n));
                packed_ = true;
                return;
            }
        }
        bytes_.assign(source.begin(), source.end());
    }

    // The function `f` of the library (its name, stage and stage_in_attrs) with its bytes, as make_msl_function gives them.
    // false: the text cannot be read back.
    bool function(const MetallibFunction& f, MetallibFunction& out) const {
        std::string source;
        if (packed_) {
            source.resize(size_);
            if (!packing_.unpack(bytes_.data(), bytes_.size(), source.data(), size_)) return false;
        } else {
            source.assign(bytes_.begin(), bytes_.end());
        }
        make_msl_function(source, opts_, MslEntryPoint{f.name, f.stage}, out);
        out.stage_in_attrs = f.stage_in_attrs;
        return true;
    }

    size_t kept_bytes() const { return bytes_.size(); }
    size_t text_bytes() const { return size_; }

private:
    static constexpr size_t kWorthPacking = 2048;
    size_t size_ = 0;
    bool packed_ = false;
    std::vector<uint8_t> bytes_;
    MslOptions opts_;
    TextPacking packing_;
};

}  // namespace machlator::gfx::metal::msl