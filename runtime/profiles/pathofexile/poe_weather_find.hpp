#pragma once

// Path of Exile 2, setting "Weather". What falls and drifts around the hero (rain, snow, dust, mist) belongs to the area's
// environment file: it names the objects under three keys, and the game's program registers the keys from UTF-32 texts of
// its own. An area without such a key has no weather, so for the switch the first letter of the three texts is changed in
// memory before the program runs: the files' keys are then unknown ones. The rain on the ground (rain_*) and the fog
// (ssf_*) are left alone: without their keys they would get the program's defaults, which are not zero.

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace machlator::profiles::pathofexile {

constexpr std::array<std::u32string_view, 3> kWeatherKeys{U"player_environment_ao", U"player_environment_ao2", U"global_particle_effect"};
constexpr size_t kNoText = ~size_t{0};

// Where `text` stands as a whole text (a zero on both sides) in `words`; kNoText when it is not there or there twice.
inline size_t find_whole_text(const uint32_t* words, size_t count, std::u32string_view text) {
    size_t found = kNoText;
    for (size_t i = 0; i + text.size() < count; ++i) {
        if (words[i] != text[0] || (i && words[i - 1] != 0) || words[i + text.size()] != 0) continue;
        size_t k = 1;
        while (k < text.size() && words[i + k] == text[k]) ++k;
        if (k < text.size()) continue;
        if (found != kNoText) return kNoText;
        found = i;
    }
    return found;
}

}  // namespace machlator::profiles::pathofexile
