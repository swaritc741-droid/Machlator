#include "charset.hpp"

#include <strings.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <string_view>

namespace machlator::charset {
namespace {

#include "charset_tables.inl"

enum class Form : uint8_t { kAscii, kLatin1, kTable, kUtf8, kUtf16, kUcs2, kUtf32 };

constexpr int kCut = 0;       // decode: the character goes on past the input (EINVAL)
constexpr int kInvalid = -1;  // decode: no character (EILSEQ)
constexpr size_t kRoom = 32;  // encode / substitute never write more

size_t put16(uint16_t v, bool little, char* out) {
    out[little ? 0 : 1] = static_cast<char>(v & 0xFF);
    out[little ? 1 : 0] = static_cast<char>(v >> 8);
    return 2;
}
size_t put32(uint32_t v, bool little, char* out) {
    for (int i = 0; i < 4; ++i) out[little ? i : 3 - i] = static_cast<char>(v >> (8 * i));
    return 4;
}
bool is_surrogate(char32_t c) { return c >= 0xD800 && c <= 0xDFFF; }

// The nearest ASCII text of a character; null when there is none.
const char* plain_text(char32_t c) {
    if (c >= 0xC0 && c < 0x180) return *kPlainLatin[c - 0xC0] == '?' ? nullptr : kPlainLatin[c - 0xC0];
    switch (c) {
        case 0x00A0: case 0x2002: case 0x2003: case 0x2009: case 0x202F: case 0x3000: return " ";
        case 0x00A9: return "(C)";
        case 0x00AB: return "<<";
        case 0x00AD: case 0x2010: case 0x2011: case 0x2012: case 0x2013: case 0x2014: case 0x2015: case 0x2212: return "-";
        case 0x00AE: return "(R)";
        case 0x00B4: case 0x2018: case 0x2019: case 0x201A: case 0x201B: case 0x2032: return "'";
        case 0x00B7: return ".";
        case 0x00BB: return ">>";
        case 0x00BC: return "1/4";
        case 0x00BD: return "1/2";
        case 0x00BE: return "3/4";
        case 0x201C: case 0x201D: case 0x201E: case 0x201F: case 0x2033: return "\"";
        case 0x2022: return "o";
        case 0x2026: return "...";
        case 0x2039: return "<";
        case 0x203A: return ">";
        case 0x20AC: return "EUR";
        case 0x2116: return "No";
        case 0x2122: return "TM";
        default: return nullptr;
    }
}

}  // namespace

struct Converter::Set {
    const char* names;  // separated by a blank, compared without regard to case
    Form form;
    bool little = false;
    bool mark = false;  // the input may begin with a byte order mark (and, for UTF-16 / UTF-32, the output does)
    const uint16_t* high = nullptr;
};

const Converter::Set* Converter::find(const char* name, bool* transliterate, bool* discard) {
    static constexpr Set kSets[] = {
        {"UTF-8 UTF8 CHAR", Form::kUtf8},
        {"UTF-32LE UCS-4LE UCS-4-INTERNAL UTF-32-INTERNAL WCHAR_T", Form::kUtf32, true},
        {"UTF-32BE UCS-4BE UCS-4 ISO-10646-UCS-4 CSUCS4 UCS-4-SWAPPED", Form::kUtf32, false},
        {"UTF-32", Form::kUtf32, false, true},
        {"UTF-16LE UTF-16-INTERNAL", Form::kUtf16, true},
        {"UTF-16BE", Form::kUtf16, false},
        {"UTF-16", Form::kUtf16, false, true},
        {"UCS-2LE UNICODELITTLE UCS-2-INTERNAL", Form::kUcs2, true},
        {"UCS-2BE UNICODE-1-1 UNICODEBIG CSUNICODE11 UCS-2-SWAPPED", Form::kUcs2, false},
        {"UCS-2 ISO-10646-UCS-2 CSUNICODE", Form::kUcs2, false, true},
        {"US-ASCII ASCII ISO646-US ISO_646.IRV:1991 ISO-IR-6 ANSI_X3.4-1968 ANSI_X3.4-1986 CP367 IBM367 US CSASCII 646", Form::kAscii},
        {"ISO-8859-1 ISO_8859-1 ISO8859-1 ISO_8859-1:1987 ISO-IR-100 CP819 IBM819 LATIN1 L1 CSISOLATIN1", Form::kLatin1},
        {"CP1250 WINDOWS-1250 MS-EE", Form::kTable, false, false, kCp1250},
        {"CP1251 WINDOWS-1251 MS-CYRL", Form::kTable, false, false, kCp1251},
        {"CP1252 WINDOWS-1252 MS-ANSI", Form::kTable, false, false, kCp1252},
        {"CP1253 WINDOWS-1253 MS-GREEK", Form::kTable, false, false, kCp1253},
        {"CP1254 WINDOWS-1254 MS-TURK", Form::kTable, false, false, kCp1254},
        {"CP1255 WINDOWS-1255 MS-HEBR", Form::kTable, false, false, kCp1255},
        {"CP1256 WINDOWS-1256 MS-ARAB", Form::kTable, false, false, kCp1256},
        {"CP1257 WINDOWS-1257 WINBALTRIM", Form::kTable, false, false, kCp1257},
        {"CP1258 WINDOWS-1258", Form::kTable, false, false, kCp1258},
        {"MACROMAN MACINTOSH MAC CSMACINTOSH", Form::kTable, false, false, kMacRoman},
        {"MACCYRILLIC", Form::kTable, false, false, kMacCyrillic},
        {"ISO-8859-2 ISO_8859-2 ISO8859-2 ISO-IR-101 LATIN2 L2 CSISOLATIN2", Form::kTable, false, false, kIso8859_2},
        {"ISO-8859-5 ISO_8859-5 ISO8859-5 ISO-IR-144 CYRILLIC CSISOLATINCYRILLIC", Form::kTable, false, false, kIso8859_5},
        {"ISO-8859-7 ISO_8859-7 ISO8859-7 ISO-IR-126 GREEK GREEK8 CSISOLATINGREEK", Form::kTable, false, false, kIso8859_7},
        {"ISO-8859-9 ISO_8859-9 ISO8859-9 ISO-IR-148 LATIN5 L5 CSISOLATIN5", Form::kTable, false, false, kIso8859_9},
        {"ISO-8859-15 ISO_8859-15 ISO8859-15 ISO-IR-203 LATIN-9", Form::kTable, false, false, kIso8859_15},
        {"KOI8-R CSKOI8R", Form::kTable, false, false, kKoi8R},
        {"KOI8-U", Form::kTable, false, false, kKoi8U},
        {"CP437 IBM437 437 CSPC8CODEPAGE437", Form::kTable, false, false, kCp437},
        {"CP850 IBM850 850 CSPC850MULTILINGUAL", Form::kTable, false, false, kCp850},
        {"CP866 IBM866 866 CSIBM866", Form::kTable, false, false, kCp866},
    };
    std::string_view base(name ? name : "");
    for (size_t at; (at = base.rfind("//")) != std::string_view::npos; base = base.substr(0, at)) {
        const std::string_view suffix = base.substr(at + 2);
        if (suffix.size() == 8 && ::strncasecmp(suffix.data(), "TRANSLIT", 8) == 0) *transliterate = true;
        if (suffix.size() == 6 && ::strncasecmp(suffix.data(), "IGNORE", 6) == 0) *discard = true;
    }
    if (base.empty()) return &kSets[0];
    for (const Set& set : kSets) {
        for (std::string_view rest(set.names); !rest.empty();) {
            const std::string_view known = rest.substr(0, rest.find(' '));
            if (known.size() == base.size() && ::strncasecmp(known.data(), base.data(), base.size()) == 0) return &set;
            rest.remove_prefix(std::min(rest.size(), known.size() + 1));
        }
    }
    return nullptr;
}

std::unique_ptr<Converter> Converter::open(const char* to, const char* from) {
    auto c = std::make_unique<Converter>();
    bool ignored = false;  // the suffixes of the set converted from say nothing
    c->to_ = find(to, &c->transliterate, &c->discard);
    c->from_ = find(from, &ignored, &ignored);
    if (!c->to_ || !c->from_) return nullptr;
    c->little_in_ = c->from_->little;
    return c;
}

// The bytes of the character at s, the character in *c; kCut or kInvalid. A byte order mark reads as U+FEFF with its
// order taken over, and convert() leaves it out.
int Converter::decode(const unsigned char* s, size_t n, char32_t* c) {
    const auto unit16 = [&](size_t at) -> uint32_t { return little_in_ ? s[at] | s[at + 1] << 8 : s[at] << 8 | s[at + 1]; };
    switch (from_->form) {
        case Form::kAscii:
        case Form::kLatin1:
        case Form::kTable:
            *c = s[0];
            if (s[0] < 0x80 || from_->form == Form::kLatin1) return 1;
            if (from_->form == Form::kAscii || from_->high[s[0] - 0x80] == 0xFFFF) return kInvalid;
            *c = from_->high[s[0] - 0x80];
            return 1;
        case Form::kUtf8: {
            const unsigned char b = s[0];
            if (b < 0x80) { *c = b; return 1; }
            const int len = b >= 0xC2 && b <= 0xDF ? 2 : (b & 0xF0) == 0xE0 ? 3 : b >= 0xF0 && b <= 0xF4 ? 4 : 0;
            if (len == 0) return kInvalid;
            char32_t v = b & (0x7F >> len);
            for (int i = 1; i < len; ++i) {
                if (static_cast<size_t>(i) >= n) return kCut;
                if ((s[i] & 0xC0) != 0x80) return kInvalid;
                v = v << 6 | (s[i] & 0x3F);
            }
            if ((len == 3 && (v < 0x800 || is_surrogate(v))) || (len == 4 && (v < 0x10000 || v > 0x10FFFF))) return kInvalid;
            *c = v;
            return len;
        }
        case Form::kUtf16:
        case Form::kUcs2: {
            if (n < 2) return kCut;
            uint32_t v = unit16(0);
            if (from_->mark && v == 0xFFFE) {
                little_in_ = !little_in_;
                v = 0xFEFF;
            }
            *c = v;
            if (!is_surrogate(v)) return 2;
            if (from_->form == Form::kUcs2 || v >= 0xDC00) return kInvalid;
            if (n < 4) return kCut;
            const uint32_t low = unit16(2);
            if (low < 0xDC00 || low > 0xDFFF) return kInvalid;
            *c = 0x10000 + ((v - 0xD800) << 10) + (low - 0xDC00);
            return 4;
        }
        case Form::kUtf32: {
            if (n < 4) return kCut;
            uint32_t v = 0;
            for (int i = 0; i < 4; ++i) v |= static_cast<uint32_t>(s[little_in_ ? i : 3 - i]) << (8 * i);
            if (from_->mark && v == 0xFFFE0000u) {
                little_in_ = !little_in_;
                v = 0xFEFF;
            }
            *c = v;
            return v > 0x10FFFF || is_surrogate(v) ? kInvalid : 4;
        }
    }
    return kInvalid;
}

// The character in the wanted set: how many bytes were written, 0 when the set lacks it.
size_t Converter::encode(char32_t c, char* out) const {
    switch (to_->form) {
        case Form::kAscii:
        case Form::kLatin1:
        case Form::kTable: {
            if (c < 0x80 || (to_->form == Form::kLatin1 && c < 0x100)) {
                *out = static_cast<char>(c);
                return 1;
            }
            if (to_->form != Form::kTable || c >= 0xFFFF) return 0;
            const uint16_t* const end = to_->high + 128;
            const uint16_t* const at = std::find(to_->high, end, static_cast<uint16_t>(c));
            if (at == end) return 0;
            *out = static_cast<char>(0x80 + (at - to_->high));
            return 1;
        }
        case Form::kUtf8:
            if (c < 0x80) { out[0] = static_cast<char>(c); return 1; }
            if (c < 0x800) {
                out[0] = static_cast<char>(0xC0 | c >> 6);
                out[1] = static_cast<char>(0x80 | (c & 0x3F));
                return 2;
            }
            if (c < 0x10000) {
                out[0] = static_cast<char>(0xE0 | c >> 12);
                out[1] = static_cast<char>(0x80 | (c >> 6 & 0x3F));
                out[2] = static_cast<char>(0x80 | (c & 0x3F));
                return 3;
            }
            out[0] = static_cast<char>(0xF0 | c >> 18);
            out[1] = static_cast<char>(0x80 | (c >> 12 & 0x3F));
            out[2] = static_cast<char>(0x80 | (c >> 6 & 0x3F));
            out[3] = static_cast<char>(0x80 | (c & 0x3F));
            return 4;
        case Form::kUtf16:
        case Form::kUcs2:
            if (c < 0x10000) return put16(static_cast<uint16_t>(c), to_->little, out);
            if (to_->form == Form::kUcs2) return 0;
            put16(static_cast<uint16_t>(0xD800 + ((c - 0x10000) >> 10)), to_->little, out);
            put16(static_cast<uint16_t>(0xDC00 + ((c - 0x10000) & 0x3FF)), to_->little, out + 2);
            return 4;
        case Form::kUtf32:
            return put32(static_cast<uint32_t>(c), to_->little, out);
    }
    return 0;
}

size_t Converter::substitute(char32_t c, char* out) const {
    const char* text = plain_text(c);
    if (!text) {
        if (discard) return 0;
        text = "?";
    }
    size_t n = 0;
    for (; *text; ++text) n += encode(static_cast<unsigned char>(*text), out + n);
    return n;
}

size_t Converter::emit(char32_t c, char* out) {
    size_t n = 0;
    if (!started_ && to_->mark && to_->form != Form::kUcs2) n = encode(0xFEFF, out);
    const size_t written = encode(c, out + n);
    return written ? n + written : 0;
}

size_t Converter::convert(char** in, size_t* inleft, char** out, size_t* outleft) {
    if (!in || !*in) {  // back to the state at the start
        little_in_ = from_->little;
        started_ = false;
        return 0;
    }
    size_t changed = 0;
    while (*inleft > 0) {
        const auto* const s = reinterpret_cast<const unsigned char*>(*in);
        char32_t c = 0;
        int used = decode(s, *inleft, &c);
        if (used == kCut) {
            errno = EINVAL;
            return static_cast<size_t>(-1);
        }
        char piece[kRoom];
        size_t n = 0;
        if (used == kInvalid) {
            if (!discard) {
                errno = EILSEQ;
                return static_cast<size_t>(-1);
            }
            const size_t unit = from_->form == Form::kUtf32 ? 4 : from_->form == Form::kUtf16 || from_->form == Form::kUcs2 ? 2 : 1;
            used = static_cast<int>(unit);
            ++changed;
        } else if (c == 0xFEFF && from_->mark) {
            // the byte order mark
        } else {
            n = emit(c, piece);
            if (n == 0) {
                if (transliterate) n = substitute(c, piece);
                if (n == 0 && !discard) {
                    errno = EILSEQ;
                    return static_cast<size_t>(-1);
                }
                ++changed;
            }
        }
        if (n > *outleft) {
            errno = E2BIG;
            return static_cast<size_t>(-1);
        }
        if (n > 0) {
            std::memcpy(*out, piece, n);
            started_ = true;
        }
        *out += n;
        *outleft -= n;
        *in += used;
        *inleft -= static_cast<size_t>(used);
    }
    return changed;
}

}  // namespace machlator::charset
