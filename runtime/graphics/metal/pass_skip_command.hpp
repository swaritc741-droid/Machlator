#pragma once

#include <string_view>

namespace machlator::gfx::metal::pass_skip_detail {

inline bool is_dump_word(std::string_view word) { return word.starts_with("dump:"); }

inline bool dump_word_matches(std::string_view word, std::string_view shader_tag) {
    constexpr std::string_view kPrefix = "dump:";
    if (!word.starts_with(kPrefix)) return false;
    const std::string_view requested_tag = word.substr(kPrefix.size());
    return requested_tag.size() > 3 && shader_tag.starts_with(requested_tag);
}

}  // namespace machlator::gfx::metal::pass_skip_detail
