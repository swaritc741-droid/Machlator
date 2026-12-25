#include "graphics/metal/pass_skip_command.hpp"

#include <array>
#include <cstdio>
#include <string_view>

using machlator::gfx::metal::pass_skip_detail::dump_word_matches;
using machlator::gfx::metal::pass_skip_detail::is_dump_word;

int main() {
    constexpr std::array<std::string_view, 3> kCommandFile = {
        "vs:0d2d83a4093f", "vs:910d24c58d81", "dump:cs:5977d86494cc"};
    std::array<std::string_view, 2> skip_words{};
    size_t n_skips = 0;
    size_t n_dumps = 0;
    for (std::string_view word : kCommandFile) {
        if (is_dump_word(word)) {
            ++n_dumps;
        } else if (n_skips < skip_words.size()) {
            skip_words[n_skips++] = word;
        }
    }
    int failed = 0;
    auto check = [&](bool ok, const char* name) {
        std::printf("%s %s\n", ok ? "ok  " : "FAIL", name);
        failed += !ok;
    };
    check(n_skips == 2 && skip_words[0] == "vs:0d2d83a4093f" && skip_words[1] == "vs:910d24c58d81",
          "dump command preserves both built-in crash skips");
    check(n_dumps == 1, "dump command is not treated as a skip");
    check(dump_word_matches("dump:cs:5977d8", "cs:5977d86494cc"), "short shader tag prefix matches");
    check(!dump_word_matches("dump:cs:", "cs:5977d86494cc"), "empty shader tag does not match");
    check(!dump_word_matches("dump:cs:5977", "vs:5977d86494cc"), "different shader stage does not match");
    check(!dump_word_matches("dump:cs:5977", "cs:12a"), "different tag prefix does not match");
    check(!is_dump_word("vs:0d2d83a4093f"), "ordinary skip word is not a dump command");
    return failed == 0 ? 0 : 1;
}
