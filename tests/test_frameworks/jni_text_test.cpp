// jni_text.hpp: texts between Java and the runtime, also those with an emoji and those cut in the middle of a character.
#include "jni_text.hpp"

#include <algorithm>
#include <cstdio>

using machlator::jni::utf16_from_utf8;
using machlator::jni::utf8_from_utf16;

static int g_failed = 0, g_checks = 0;
static void check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) ++g_failed;
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
}
static std::string back(const std::u16string& u) { return utf8_from_utf16(u.data(), u.size()); }

int main() {
    const std::string mixed = "/sdcard/\xD0\x98\xD0\xB3\xD1\x80\xD1\x8B/\xE2\x82\xAC \xF0\x9F\x8E\xAE.app";
    check(back(utf16_from_utf8(mixed)) == mixed, "Cyrillic, a euro sign and an emoji come back as they were");
    check(utf16_from_utf8("\xF0\x9F\x8E\xAE") == u"\U0001F3AE", "an emoji is a surrogate pair");
    check(utf16_from_utf8("").empty() && back(u"").empty(), "empty");
    bool prefixes = true;
    for (size_t n = 0; n <= mixed.size(); ++n) {
        const std::string got = back(utf16_from_utf8(std::string_view(mixed).substr(0, n)));
        const size_t whole = std::min(got.find("\xEF\xBF\xBD"), got.size());
        prefixes = prefixes && whole + 3 >= n && whole <= n && got.compare(0, whole, mixed, 0, whole) == 0;
    }
    check(prefixes, "a text cut anywhere keeps what is whole");
    check(utf16_from_utf8("ab\xF0\x9F") == u"ab\uFFFD\uFFFD", "cut in the middle of an emoji");
    check(utf16_from_utf8("\xE2\x82" "cd") == u"\uFFFD\uFFFD" u"cd", "the letters after a cut character stay");
    check(utf16_from_utf8("\xFF\x80z\xF7\xBF\xBF\xBF") == u"\uFFFD\uFFFDz\uFFFD\uFFFD\uFFFD\uFFFD", "bytes that are no UTF-8");
    const char16_t lone[] = {0xD83C, u'x'};
    check(utf16_from_utf8(utf8_from_utf16(lone, 2)) == std::u16string(lone, 2), "a lone surrogate survives both ways");
    std::printf("jni text: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
