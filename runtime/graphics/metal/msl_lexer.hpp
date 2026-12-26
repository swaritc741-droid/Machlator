// MSL source compiler, step 2: tokens of the preprocessed source (msl_preprocess.hpp).
//
// Identifiers / keywords, integer literals (decimal, hex, octal; u, l and ul suffixes), floating literals (f / h suffix; an
// unsuffixed one is a float, Metal has no double), punctuators. Every token keeps the line:column it starts at.
// `]]` is never one token: `a[b[c]]` is two closing brackets, the parser recognises `[[ attr ]]` from two `[`.
// Part of the MSL -> AIR compiler (msl_to_air.hpp).

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace machlator::gfx::metal::msl {

// The characters of the C locale, without a call for each.
struct CharClasses {
    enum : uint8_t { kSpace = 1, kDigit = 2, kLetter = 4 };  // kLetter: _ too
    std::array<uint8_t, 256> of{};
    constexpr CharClasses() {
        for (const char c : {' ', '\t', '\n', '\v', '\f', '\r'}) of[static_cast<uint8_t>(c)] = kSpace;
        for (int c = '0'; c <= '9'; ++c) of[static_cast<size_t>(c)] = kDigit;
        for (int c = 0; c < 26; ++c) of[static_cast<size_t>('a' + c)] = of[static_cast<size_t>('A' + c)] = kLetter;
        of['_'] = kLetter;
    }
};
inline constexpr CharClasses kCharClasses;
inline bool is_space(char c) { return kCharClasses.of[static_cast<uint8_t>(c)] == CharClasses::kSpace; }
inline bool is_digit(char c) { return c >= '0' && c <= '9'; }
inline bool is_ident_start(char c) { return kCharClasses.of[static_cast<uint8_t>(c)] == CharClasses::kLetter; }
inline bool is_ident_char(char c) { return kCharClasses.of[static_cast<uint8_t>(c)] >= CharClasses::kDigit; }

struct SrcLoc {
    uint32_t line = 0;
    uint32_t col = 0;
};

struct Token {
    enum Kind : uint8_t { Ident, IntLit, FloatLit, Punct, End };
    Kind kind = End;
    bool is_unsigned = false; // IntLit: u suffix, or a hex / octal value that only fits an unsigned int
    bool is_long = false;     // IntLit: l suffix, or a value that does not fit 32 bits
    char float_suffix = 0;    // FloatLit: 'f', 'h' or 0
    SrcLoc loc;
    std::string_view text;    // in the source the token was read from, which must live as long, or a literal
    uint64_t int_value = 0;   // IntLit
    double float_value = 0;   // FloatLit
};

// Tokenizes `src`; false with "line:col: message" in `err` on a character or literal the lexer does not know.
bool tokenize(const std::string& src, std::vector<Token>& out, std::string& err);
bool tokenize(std::string&& src, std::vector<Token>& out, std::string& err) = delete;  // the tokens point into it

}  // namespace machlator::gfx::metal::msl
