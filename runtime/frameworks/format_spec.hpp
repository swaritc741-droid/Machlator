// One conversion of a printf-like format, `%[n$][flags][width][.precision][length]conversion`, as macOS (and Android) read it:
// flags, width, precision and length in any order. PLCrashReporter's text of a crash writes "%18#llx" (Sleeping Dogs prints
// its last crash that way at the start).

#pragma once

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

namespace machlator::frameworks {

struct FormatSpec {
    int place = 0;  // `%2$@`: the number of the argument, from 1; 0: the next one
    std::string flags, width, length;
    int precision = -1;

    // Without the length, which depends on what the caller hands to snprintf.
    std::string text() const { return "%" + flags + width + (precision >= 0 ? "." + std::to_string(precision) : std::string()); }
    bool wide() const { return length.find_first_of("lqzjt") != std::string::npos; }
};

// p: behind the '%'. Returns where the conversion's letter stands (the end of the string when there is none).
// star(place): the value of a `*`, of the next argument when place is 0.
template <typename Star>
const char* read_format_spec(const char* p, FormatSpec& out, Star&& star) {
    const auto digit = [](char c) { return c >= '0' && c <= '9'; };
    const auto place = [&](const char*& at) {
        const char* q = at;
        while (digit(*q)) ++q;
        if (q == at || *q != '$') return 0;
        const int n = std::atoi(at);
        at = q + 1;
        return n;
    };
    out = FormatSpec{};
    out.place = place(p);
    while (*p) {
        if (std::strchr("-+ #0'", *p)) {
            if (out.flags.find(*p) == std::string::npos) out.flags += *p;
            ++p;
        } else if (digit(*p)) {
            out.width.clear();
            while (digit(*p)) out.width += *p++;
        } else if (*p == '*') {
            ++p;
            const int n = star(place(p));
            out.width = std::to_string(n < 0 ? -static_cast<int64_t>(n) : n);
            if (n < 0) out.flags += '-';
        } else if (*p == '.') {
            ++p;
            if (*p == '*') {
                ++p;
                const int n = star(place(p));
                out.precision = n < 0 ? -1 : n;
            } else {
                out.precision = std::atoi(p);
                while (digit(*p)) ++p;
            }
        } else if (std::strchr("hlqLzjt", *p)) {
            out.length += *p++;
        } else {
            break;
        }
    }
    return p;
}

}  // namespace machlator::frameworks
