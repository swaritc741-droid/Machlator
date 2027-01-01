// Conversions between code sets for iconv(3). Android's own iconv knows Unicode's forms and ASCII alone; a Mac's knows
// the Windows, DOS, ISO 8859 and Macintosh sets too. Borderlands 2 takes every name of the engine through CP1252: with
// the set refused each name came out empty, and the engine ended in the registration of its classes.
#pragma once

#include <cstddef>
#include <memory>

namespace machlator::charset {

class Converter {
public:
    // Null when one of the names is not a set this knows. A name's "//TRANSLIT" and "//IGNORE" count as on a Mac; "" is
    // the locale's set (UTF-8).
    static std::unique_ptr<Converter> open(const char* to, const char* from);

    // iconv(3): the same results, pointers and errno values (this system's numbers).
    size_t convert(char** in, size_t* inleft, char** out, size_t* outleft);

    // iconvctl(3). Transliterating: a character the wanted set lacks becomes the nearest text of it, at last '?'.
    // Discarding: such a character, and input that is no character at all, is left out.
    bool transliterate = false;
    bool discard = false;

private:
    struct Set;
    static const Set* find(const char* name, bool* transliterate, bool* discard);
    int decode(const unsigned char* s, size_t n, char32_t* c);
    size_t encode(char32_t c, char* out) const;
    size_t substitute(char32_t c, char* out) const;
    size_t emit(char32_t c, char* out);

    const Set* to_ = nullptr;
    const Set* from_ = nullptr;
    bool little_in_ = false;   // byte order of the input: the set's own, or what a byte order mark said
    bool started_ = false;     // the byte order mark of UTF-16 / UTF-32 is written
};

}  // namespace machlator::charset
