#pragma once

#include <locale.h>

#include <string>
#include <string_view>

// The C library's locales as a Mac program knows them. macOS numbers the categories and the masks of newlocale differently
// (LC_CTYPE is 2 there and 0 on Linux: passed on as it was, setlocale(LC_CTYPE, ...) set the time category and reported
// success), and it has all of its locale names where Android has two and a Linux device those that were installed.
//
// The character type stays UTF-8 in every locale, "C" too: the runtime's own text is UTF-8, and glibc starts in a locale in which
// no wide character past ASCII can be converted (Path of Exile 2 ended before its login). What a program reads back are the
// names it gave.
namespace machlator::darwin {

void init_guest_locale();  // before the program runs
bool is_mac_locale_name(std::string_view name);  // "de_DE", "en_GB.UTF-8"
char* guest_setlocale(int darwin_category, const char* name);
std::string host_charset_name(const char* name);  // for iconv: Apple's names for this machine's byte order
// As on a Mac: a new object each time, `base` stays the caller's; no base is the current locale, no name the C locale.
locale_t guest_newlocale(int darwin_mask, const char* name, locale_t base);
locale_t guest_duplocale(locale_t from);  // null: the current locale. The host's reads through the pointer
int guest_freelocale(locale_t l);         // 0, or -1 for one that cannot be freed (null, the global one)

}  // namespace machlator::darwin
