#include "../../runtime/darwin/guest_locale.hpp"

#include <iconv.h>
#include <langinfo.h>
#include <malloc.h>

#include <clocale>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <string>

using namespace machlator::darwin;

static int g_failed = 0;
#define CHECK(x)                                               \
    do {                                                       \
        if (!(x)) {                                            \
            ++g_failed;                                        \
            std::printf("FAILED line %d: %s\n", __LINE__, #x); \
        }                                                      \
    } while (0)

enum { kAll, kCollate, kCtype, kMonetary, kNumeric, kTime, kMessages };

static std::string narrow(const wchar_t* text) {
    char out[64] = {};
    const size_t n = std::wcstombs(out, text, sizeof(out) - 1);
    return n == static_cast<size_t>(-1) ? "FAILED" : std::string(out, n);
}
static std::wstring wide(const char* text) {
    wchar_t out[64] = {};
    const size_t n = std::mbstowcs(out, text, 63);
    return n == static_cast<size_t>(-1) ? L"FAILED" : std::wstring(out, n);
}
static bool converts() {
    char out[64];
    std::snprintf(out, sizeof(out), "%ls", L"日本");
    return narrow(L"abc") == "abc" && narrow(L"é") == "\xC3\xA9" && narrow(L"日本") == "\xE6\x97\xA5\xE6\x9C\xAC" &&
           narrow(L"\U0001F600") == "\xF0\x9F\x98\x80" && wide("\xC3\xA9") == L"é" &&
           std::string(out) == "\xE6\x97\xA5\xE6\x9C\xAC";
}
static std::string current(int category) {
    const char* name = guest_setlocale(category, nullptr);
    return name ? name : "NULL";
}
static std::string decimal() {
    char out[16];
    std::snprintf(out, sizeof(out), "%.1f", 1.5);
    return out;
}

static std::string recode(const char* to, const char* from, const void* text, size_t bytes) {
    iconv_t cd = ::iconv_open(host_charset_name(to).c_str(), host_charset_name(from).c_str());
    if (cd == reinterpret_cast<iconv_t>(-1)) return "REFUSED";
    char out[64];
    char* in = static_cast<char*>(const_cast<void*>(text));
    char* at = out;
    size_t left = sizeof(out);
    const size_t r = ::iconv(cd, &in, &bytes, &at, &left);
    ::iconv_close(cd);
    return r == static_cast<size_t>(-1) ? "FAILED" : std::string(out, sizeof(out) - left);
}
static void check_charsets() {
    const std::string utf8 = "a\xC3\xA9\xF0\x9F\x98\x80";
    const std::u32string u32 = U"a\u00e9\U0001F600";
    const std::u16string u16 = u"a\u00e9\U0001F600";
    const std::string bytes32(reinterpret_cast<const char*>(u32.data()), u32.size() * 4);
    const std::string bytes16(reinterpret_cast<const char*>(u16.data()), u16.size() * 2);
    for (const char* name : {"UCS-4-INTERNAL", "ucs-4-internal", "UTF-32-INTERNAL"}) {
        CHECK(recode("UTF-8", name, bytes32.data(), bytes32.size()) == utf8);
        CHECK(recode(name, "UTF-8", utf8.data(), utf8.size()) == bytes32);
    }
    for (const char* name : {"UCS-2-INTERNAL", "UTF-16-INTERNAL"}) {
        CHECK(recode("UTF-8", name, bytes16.data(), bytes16.size()) == utf8);
        CHECK(recode(name, "UTF-8", utf8.data(), utf8.size()) == bytes16);
    }
    CHECK(host_charset_name("UCS-4-INTERNAL//IGNORE") == "UTF-32LE//IGNORE");
    for (const char* name : {"", "UTF-8", "UTF-8-MAC", "UTF-16", "UTF-32", "ISO-8859-1//TRANSLIT", "INTERNAL"}) {
        CHECK(host_charset_name(name) == name);
    }
    CHECK(host_charset_name(nullptr).empty());
}

int main() {
    check_charsets();
    for (const char* v : {"LC_ALL", "LC_CTYPE", "LC_NUMERIC", "LANG"}) ::unsetenv(v);
#if defined(__GLIBC__)
    CHECK(narrow(L"é") == "FAILED");  // Android starts in UTF-8
#endif
    init_guest_locale();
    CHECK(converts());
    CHECK(current(kAll) == "C");
    CHECK(current(kCtype) == "C");

    CHECK(guest_setlocale(kCtype, "en_US.UTF-8") != nullptr);
    CHECK(converts());
    CHECK(current(kCtype) == "en_US.UTF-8");
    CHECK(current(kTime) == "C");
    CHECK(current(kAll) == "C/en_US.UTF-8/C/C/C/C");
    const std::string saved = current(kAll);
    CHECK(guest_setlocale(kAll, "C") != nullptr && current(kAll) == "C" && converts());
    CHECK(guest_setlocale(kAll, saved.c_str()) != nullptr && current(kAll) == saved && converts());

    CHECK(guest_setlocale(kCtype, "UTF-8") != nullptr && converts());
    CHECK(guest_setlocale(kCtype, "ja_JP") != nullptr && converts());
    CHECK(guest_setlocale(kCtype, "no such locale") == nullptr);
    CHECK(current(kCtype) == "ja_JP" && converts());
    CHECK(guest_setlocale(kAll, "no such locale") == nullptr && converts());
    CHECK(guest_setlocale(7, "C") == nullptr && guest_setlocale(-1, "C") == nullptr);

    CHECK(guest_setlocale(kAll, "C") != nullptr);
    ::setenv("LANG", "de_DE.UTF-8", 1);
    CHECK(guest_setlocale(kAll, "") != nullptr);
    CHECK(converts() && decimal() == "1.5");
    CHECK(current(kCtype) == "de_DE.UTF-8" && current(kNumeric) == "C");
    ::setenv("LANG", "nonsense", 1);
    CHECK(guest_setlocale(kAll, "") != nullptr && current(kAll) == "C" && converts());

#if defined(__GLIBC__)  // Android has no locale but its own two
    if (locale_t german = ::newlocale(LC_NUMERIC_MASK, "de_DE.UTF-8", nullptr)) {
        ::freelocale(german);
        const struct { int guest, guest_mask, host; } pairs[] = {
            {1, 0x01, LC_COLLATE}, {2, 0x02, LC_CTYPE}, {3, 0x08, LC_MONETARY},
            {4, 0x10, LC_NUMERIC}, {5, 0x20, LC_TIME},  {6, 0x04, LC_MESSAGES},
        };
        for (const auto& pair : pairs) {
            CHECK(guest_setlocale(kAll, "C") != nullptr);
            CHECK(guest_setlocale(pair.guest, "de_DE.UTF-8") != nullptr);
            locale_t made = guest_newlocale(pair.guest_mask, "de_DE.UTF-8", nullptr);
            CHECK(made != nullptr);
            for (const auto& other : pairs) {
                const bool same = other.host == pair.host;
                CHECK((std::string(std::setlocale(other.host, nullptr)) == "de_DE.UTF-8") == same);
                CHECK((std::string(::nl_langinfo_l(NL_LOCALE_NAME(other.host), made)) == "de_DE.UTF-8") == same);
            }
            ::freelocale(made);
        }
        CHECK(guest_setlocale(kAll, "C") != nullptr);
        CHECK(guest_setlocale(kNumeric, "de_DE.UTF-8") != nullptr && decimal() == "1,5" && converts());
        locale_t dots = guest_newlocale(1 << 4, "C", nullptr);
        locale_t before = ::uselocale(dots);
        CHECK(decimal() == "1.5" && converts());
        ::uselocale(before);
        CHECK(decimal() == "1,5");
        ::freelocale(dots);
        CHECK(guest_setlocale(kNumeric, "C") != nullptr && decimal() == "1.5");
    } else {
        std::printf("no German locale here: decimal comma not checked\n");
    }
#endif

    for (const char* name : {"C", "en_US.UTF-8", "UTF-8"}) {
        locale_t made = guest_newlocale(1 << 1, name, nullptr);
        CHECK(made != nullptr);
        locale_t before = ::uselocale(made);
        CHECK(converts());
        ::uselocale(before);
        locale_t copy = guest_newlocale(1 << 5, "C", made);
        CHECK(copy != nullptr && copy != made);
        ::freelocale(copy);
        ::freelocale(made);
    }
    locale_t plain = guest_newlocale(0x3f, nullptr, nullptr);
    CHECK(plain != nullptr);
    locale_t before = ::uselocale(plain);
    CHECK(converts() && decimal() == "1.5");
    ::uselocale(before);
    ::freelocale(plain);
    CHECK(guest_newlocale(1 << 1, "no such locale", nullptr) == nullptr);

    // A copy of no locale is one of the current locale; the host's duplocale would read through the pointer.
    locale_t copied = guest_duplocale(nullptr);
    CHECK(copied != nullptr);
    before = ::uselocale(copied);
    CHECK(converts());
    ::uselocale(before);
    CHECK(guest_freelocale(copied) == 0);
    CHECK(guest_freelocale(nullptr) == -1 && guest_freelocale(LC_GLOBAL_LOCALE) == -1);
    // Nothing is left behind, whatever the C library does with `base`. (With LOCPATH set glibc's own newlocale leaves some.)
    for (const int mask : {0x3f, 1 << 1, (1 << 1) | (1 << 4), 0}) {
        if (std::getenv("LOCPATH")) break;
        const auto rounds = [mask](int n) {
            for (int i = 0; i < n; ++i) guest_freelocale(guest_newlocale(mask, "en_US.UTF-8", nullptr));
            return ::mallinfo().uordblks;
        };
        const auto first = rounds(100);
        CHECK(rounds(20000) - first < 20000);
    }

    std::printf("guest locale: %s\n", g_failed ? "FAILED" : "passed");
    return g_failed != 0;
}
