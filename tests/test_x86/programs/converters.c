// libc++'s converters between UTF-8, UTF-16 and UTF-32 (std::wstring_convert, std::codecvt_utf8_utf16): the library's functions
// called by their names, with an object laid out as the library's headers lay it out.
#include "bench.h"

typedef unsigned short char16;
typedef unsigned int char32;
struct Facet {
    void* table;
    long owners;
    unsigned long most;  // the largest code that is let through
    unsigned mode;
};

int in16(const struct Facet*, void*, const char*, const char*, const char**, char16*, char16*, char16**)
    __asm__("__ZNKSt3__120__codecvt_utf8_utf16IDsE5do_inER11__mbstate_tPKcS5_RS5_PDsS7_RS7_");
int out16(const struct Facet*, void*, const char16*, const char16*, const char16**, char*, char*, char**)
    __asm__("__ZNKSt3__120__codecvt_utf8_utf16IDsE6do_outER11__mbstate_tPKDsS5_RS5_PcS7_RS7_");
int length16(const struct Facet*, void*, const char*, const char*, size_t)
    __asm__("__ZNKSt3__120__codecvt_utf8_utf16IDsE9do_lengthER11__mbstate_tPKcS5_m");
int in32(const struct Facet*, void*, const char*, const char*, const char**, char32*, char32*, char32**)
    __asm__("__ZNKSt3__114__codecvt_utf8IDiE5do_inER11__mbstate_tPKcS5_RS5_PDiS7_RS7_");
void* gone(struct Facet*) __asm__("__ZNSt3__17codecvtIDsc11__mbstate_tED2Ev");
extern void* const kLongDouble[2] __asm__("__ZTIe");

int main(void)
{
    static const char kText[] = "A\xC3\xA9\xF0\x9F\x98\x80";  // A, e with an accent, a face outside the first plane
    const char* const end = kText + sizeof(kText) - 1;
    static const char16 kWide[] = {0x41, 0xE9, 0xD83D, 0xDE00};
    struct Facet f = {NULL, 0, 0x10FFFF, 0};
    long long state[16] = {0};
    const char* from = NULL;
    char16 wide[8] = {0};
    char16* to = NULL;
    check(in16(&f, state, kText, end, &from, wide, wide + 8, &to) == 0 && from == end && to == wide + 4 && memcmp(wide, kWide, 8) == 0,
          "UTF-8 to UTF-16");
    char narrow[16] = {0};
    char* put = NULL;
    const char16* read = NULL;
    check(out16(&f, state, wide, wide + 4, &read, narrow, narrow + 16, &put) == 0 && read == wide + 4 && put == narrow + 7 &&
              strcmp(narrow, kText) == 0, "and back");
    check(length16(&f, state, kText, end, 2) == 3, "how many bytes two of them take");
    check(in16(&f, state, kText, end, &from, wide, wide + 1, &to) == 1 && from == kText + 1 && to == wide + 1, "no more room: told so");
    char32 whole[8] = {0};
    char32* at = NULL;
    check(in32(&f, state, kText, end, &from, whole, whole + 8, &at) == 0 && at == whole + 3 && whole[1] == 0xE9 && whole[2] == 0x1F600,
          "UTF-8 to UTF-32");
    check(gone(&f) == &f, "a converter's end");
    check(kLongDouble[0] != NULL && strcmp((const char*)((size_t)kLongDouble[1] & ~(1ul << 63)), "e") == 0, "the type information of long double");
    exit(finish());
}
