#pragma once

// Which functions of a source to compile when its library is made (newLibraryWithSource:).
//
// Metal compiles all of them there, for the errors. A program that writes its sources with a generator puts every variant of
// a shader into one source and takes one or two: nxnative's have up to fourteen vertex functions (one per depth convention,
// vertex layout and kind of pass), and of 6370 functions in 2749 libraries of Hogwarts Legacy 2601 were made (log
// 20261223_033442). The others were 37 of the 52 ms a source took on a PC, on the threads its pictures wait for.
//
// So what the program takes from its libraries is counted by the function's name, and a name it hardly ever takes is
// compiled when it asks for it. A library nothing was taken from yet says nothing (sources loaded ahead of their use). One
// function of a source is always compiled, the one taken most: a source this compiler refuses is still refused as a whole.
// No Vulkan here, so tests/test_metal_logic runs it on a PC.

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace machlator::gfx::metal::msl {

class EntryHabit {
public:
    static constexpr uint32_t kEnough = 16;  // libraries with that name used before it is judged
    static constexpr uint32_t kRare = 4;     // taken from fewer than one in so many: compiled when asked for

    // The program takes function `index` of a library with these functions. `taken`: the library's own note of what was
    // taken from it, zero at first.
    void take(const std::vector<std::string>& names, size_t index, uint64_t& taken) {
        if (names.size() < 2 || index >= names.size() || index >= 64) return;
        std::lock_guard lock(mtx_);
        if (taken >> index & 1) return;
        if (taken == 0) {
            for (const std::string& n : names) ++uses_[n].offered;
        }
        taken |= uint64_t{1} << index;
        ++uses_[names[index]].taken;
    }

    // For each function of a new library: compile it now?
    std::vector<bool> now(const std::vector<std::string>& names) const {
        std::vector<bool> out(names.size(), true);
        if (names.size() < 2) return out;
        std::lock_guard lock(mtx_);
        size_t best = 0, n = 0;
        uint32_t most = 0;
        for (size_t i = 0; i < names.size(); ++i) {
            const auto it = uses_.find(names[i]);
            const Use u = it == uses_.end() ? Use{} : it->second;
            out[i] = u.offered < kEnough || u.taken * kRare >= u.offered;
            n += out[i];
            if (u.taken > most) {
                most = u.taken;
                best = i;
            }
        }
        if (n == 0) out[best] = true;
        return out;
    }

private:
    struct Use {
        uint32_t offered = 0, taken = 0;  // libraries something was taken from: with such a function; this one taken
    };
    mutable std::mutex mtx_;
    std::unordered_map<std::string, Use> uses_;
};

}  // namespace machlator::gfx::metal::msl
