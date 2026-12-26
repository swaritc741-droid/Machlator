// MSL lexer (msl_lexer.hpp).

#include "msl_lexer.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

namespace machlator::gfx::metal::msl {
namespace {

// How long the punctuator at the start of `s` is (the longest one that fits), 0: there is none.
size_t punct_length(std::string_view s) {
    const char c = s[0], d = s.size() > 1 ? s[1] : 0, e = s.size() > 2 ? s[2] : 0;
    switch (c) {
        case '.': return d == '.' && e == '.' ? 3 : 1;
        case '<':
        case '>': return d == c ? (e == '=' ? 3 : 2) : d == '=' ? 2 : 1;
        case ':': return d == ':' ? 2 : 1;
        case '-': return d == '>' || d == '-' || d == '=' ? 2 : 1;
        case '+':
        case '&':
        case '|': return d == c || d == '=' ? 2 : 1;
        case '=':
        case '!':
        case '*':
        case '/':
        case '%':
        case '^': return d == '=' ? 2 : 1;
        case '{': case '}': case '(': case ')': case '[': case ']': case ';': case ',': case '?': case '~': case '#': return 1;
        default: return 0;
    }
}

// The value of a decimal literal, as strtod reads it. Up to 2^53 over (or times) a power of ten up to 22 is one exact
// operation; what is longer goes to strtod.
double decimal_value(std::string_view s) {
    static constexpr double kPow10[] = {1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,  1e8,  1e9,  1e10, 1e11,
                                        1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22};
    uint64_t m = 0;
    int digits = 0, scale = 0;
    size_t i = 0;
    bool point = false;
    for (; i < s.size() && (is_digit(s[i]) || (s[i] == '.' && !point)); ++i) {
        if (s[i] == '.') {
            point = true;
            continue;
        }
        m = m * 10 + static_cast<uint64_t>(s[i] - '0');
        digits += m != 0;
        scale -= point;
        if (digits > 18) break;
    }
    if (i < s.size() && digits <= 18 && (s[i] == 'e' || s[i] == 'E')) {
        const bool minus = ++i < s.size() && s[i] == '-';
        if (i < s.size() && (s[i] == '-' || s[i] == '+')) ++i;
        int e = 0;
        const size_t first = i;
        for (; i < s.size() && is_digit(s[i]) && e < 1000; ++i) e = e * 10 + (s[i] - '0');
        if (i == first) i = s.size() + 1;
        scale += minus ? -e : e;
    }
    if (i == s.size() && digits <= 18 && m <= uint64_t{1} << 53 && scale >= -22 && scale <= 22) {
        const double v = static_cast<double>(m);
        return scale < 0 ? v / kPow10[-scale] : v * kPow10[scale];
    }
    return std::strtod(std::string(s).c_str(), nullptr);
}

bool is_hex(char c) { return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }

}  // namespace

bool tokenize(const std::string& src, std::vector<Token>& out, std::string& err) {
    out.clear();
    err.clear();
    uint32_t line = 1;
    size_t i = 0, line_start = 0;
    const size_t n = src.size();
    const std::string_view all = src;
    out.reserve(n / 4 + 16);
    auto fail = [&](uint32_t l, uint32_t c, const std::string& m) {
        err = std::to_string(l) + ":" + std::to_string(c) + ": " + m;
        return false;
    };
    while (i < n) {
        const char c = src[i];
        if (is_space(c)) {
            ++i;
            if (c == '\n') {
                ++line;
                line_start = i;
            }
            continue;
        }
        const uint32_t col = static_cast<uint32_t>(i - line_start) + 1;
        Token& t = out.emplace_back();
        t.loc = {line, col};
        if (is_ident_start(c)) {
            size_t j = i + 1;
            while (j < n && is_ident_char(src[j])) ++j;
            t.kind = Token::Ident;
            t.text = all.substr(i, j - i);
            i = j;
            continue;
        }
        if (is_digit(c) ||
            (c == '.' && i + 1 < n && is_digit(src[i + 1]))) {
            size_t j = i;
            const bool bin = c == '0' && i + 2 < n && (src[i + 1] == 'b' || src[i + 1] == 'B') && (src[i + 2] == '0' || src[i + 2] == '1');
            const bool hex = bin || (c == '0' && i + 1 < n && (src[i + 1] == 'x' || src[i + 1] == 'X'));
            bool is_float = false;
            uint64_t bits = 0;
            if (bin) {
                for (j += 2; j < n && (src[j] == '0' || src[j] == '1'); ++j) {
                    if (bits >> 63) return fail(line, col, "binary literal of more than 64 bits");
                    bits = bits << 1 | static_cast<uint64_t>(src[j] - '0');
                }
            } else if (hex) {
                j += 2;
                while (j < n && is_hex(src[j])) ++j;
                if (j < n && (src[j] == '.' || src[j] == 'p' || src[j] == 'P')) {  // 0x1.8p-2
                    is_float = true;
                    if (src[j] == '.') ++j;
                    while (j < n && is_hex(src[j])) ++j;
                    size_t k = j + 1;
                    if (k < n && (src[k] == '+' || src[k] == '-')) ++k;
                    if (j >= n || (src[j] != 'p' && src[j] != 'P') || k >= n || !is_digit(src[k])) {
                        return fail(line, col, "hexadecimal floating literal without an exponent");
                    }
                    for (j = k; j < n && is_digit(src[j]);) ++j;
                }
            } else {
                while (j < n && is_digit(src[j])) ++j;
                if (j < n && src[j] == '.') {
                    is_float = true;
                    ++j;
                    while (j < n && is_digit(src[j])) ++j;
                }
                if (j < n && (src[j] == 'e' || src[j] == 'E')) {
                    size_t k = j + 1;
                    if (k < n && (src[k] == '+' || src[k] == '-')) ++k;
                    if (k < n && is_digit(src[k])) {
                        is_float = true;
                        j = k;
                        while (j < n && is_digit(src[j])) ++j;
                    }
                }
            }
            std::string_view digits = all.substr(i, j - i);
            char buf[24];
            if (bin) {  // read below as the hexadecimal literal of the same value
                std::snprintf(buf, sizeof(buf), "0x%llx", static_cast<unsigned long long>(bits));
                digits = buf;
            }
            const size_t after = j;
            while (j < n && is_ident_char(src[j])) ++j;
            const std::string_view suffix = all.substr(after, j - after);
            t.text = all.substr(i, j - i);
            const auto float_value = [&] { return hex ? std::strtod(std::string(digits).c_str(), nullptr) : decimal_value(digits); };
            if (is_float) {
                t.kind = Token::FloatLit;
                t.float_value = float_value();
                if (suffix == "f" || suffix == "F") {
                    t.float_suffix = 'f';
                } else if (suffix == "h" || suffix == "H") {
                    t.float_suffix = 'h';
                } else if (!suffix.empty()) {
                    return fail(t.loc.line, t.loc.col, "unsupported floating literal suffix '" + std::string(suffix) + "'");
                }
            } else {
                if (!hex && (suffix == "f" || suffix == "F" || suffix == "h" || suffix == "H")) {
                    // `1f` is not C++ but some generators write it; read it as the floating value.
                    t.kind = Token::FloatLit;
                    t.float_value = float_value();
                    t.float_suffix = suffix[0] == 'f' || suffix[0] == 'F' ? 'f' : 'h';
                } else {
                    t.kind = Token::IntLit;
                    errno = 0;
                    const bool octal = !hex && digits.size() > 1 && digits[0] == '0';
                    if (!hex && !octal && digits.size() < 19) {
                        for (const char ch : digits) t.int_value = t.int_value * 10 + static_cast<uint64_t>(ch - '0');
                    } else {
                        t.int_value = std::strtoull(std::string(digits).c_str(), nullptr, hex ? 16 : (octal ? 8 : 10));
                    }
                    if (errno == ERANGE) {
                        return fail(t.loc.line, t.loc.col, "integer literal '" + std::string(t.text) + "' does not fit 64 bits");
                    }
                    // C++: the first type of int, [uint,] long, [ulong] the value fits; the unsigned ones for a hex / octal
                    // literal or a u suffix only.
                    std::string sfx;
                    for (char ch : suffix) sfx += ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : ch;
                    if (!sfx.empty() && sfx != "u" && sfx != "l" && sfx != "ul" && sfx != "lu") {
                        return fail(t.loc.line, t.loc.col, "unsupported integer literal suffix '" + std::string(suffix) + "'");
                    }
                    t.is_unsigned = sfx.find('u') != std::string::npos;
                    t.is_long = sfx.find('l') != std::string::npos;
                    const bool may_be_unsigned = t.is_unsigned || hex || octal;
                    if (!t.is_long && t.int_value > 0x7FFFFFFFull) {
                        if (may_be_unsigned && t.int_value <= 0xFFFFFFFFull) {
                            t.is_unsigned = true;
                        } else {
                            t.is_long = true;
                        }
                    }
                    if (t.is_long && t.int_value > 0x7FFFFFFFFFFFFFFFull) {
                        if (!may_be_unsigned) {
                            return fail(t.loc.line, t.loc.col, "integer literal '" + std::string(t.text) + "' does not fit a long");
                        }
                        t.is_unsigned = true;
                    }
                }
            }
            i = j;
            continue;
        }
        if (c == '"' || c == '\'') return fail(line, col, "string and character literals are not supported");
        const size_t length = punct_length(all.substr(i));
        if (length == 0) return fail(line, col, std::string("unexpected character '") + c + "'");
        t.kind = Token::Punct;
        t.text = all.substr(i, length);
        i += length;
    }
    Token e;
    e.kind = Token::End;
    e.loc = {line, static_cast<uint32_t>(i - line_start) + 1};
    out.push_back(e);
    return true;
}

}  // namespace machlator::gfx::metal::msl
