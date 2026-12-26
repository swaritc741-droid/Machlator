#pragma once

// Texts between Java and the runtime. JNI's own calls (NewStringUTF, GetStringUTFChars) speak modified UTF-8, which spells
// a character beyond U+FFFF (an emoji in a folder's name) as two 3-byte surrogates: a path read that way names no file,
// and CheckJNI ends the process on real UTF-8 or on a sequence that was cut. These go through UTF-16 instead.
// Free of JNI: tests/test_frameworks/jni_text_test.cpp runs it on the PC.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace machlator::jni {

// A byte that starts no complete sequence becomes U+FFFD, and the bytes after it are read as they are.
inline std::u16string utf16_from_utf8(std::string_view s) {
    std::u16string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        const auto byte = [&](size_t k) { return static_cast<uint8_t>(s[i + k]); };
        const uint8_t c = byte(0);
        size_t n = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 0;
        uint32_t cp = n < 2 ? c : c & (0x7Fu >> n);
        bool whole = n != 0 && n <= s.size() - i;
        for (size_t k = 1; whole && k < n; ++k) {
            whole = (byte(k) & 0xC0) == 0x80;
            cp = cp << 6 | (byte(k) & 0x3Fu);
        }
        if (!whole || cp > 0x10FFFF) {
            cp = 0xFFFD;
            n = 1;
        }
        i += n;
        if (cp >= 0x10000) {
            out.push_back(static_cast<char16_t>(0xD800 + ((cp - 0x10000) >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00 + ((cp - 0x10000) & 0x3FF)));
        } else {
            out.push_back(static_cast<char16_t>(cp));
        }
    }
    return out;
}

template <typename Char16>  // jchar or char16_t
std::string utf8_from_utf16(const Char16* p, size_t n) {
    std::string out;
    out.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        uint32_t cp = static_cast<uint16_t>(p[i]);
        if (cp >= 0xD800 && cp < 0xDC00 && i + 1 < n && p[i + 1] >= 0xDC00 && p[i + 1] < 0xE000) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (static_cast<uint16_t>(p[i + 1]) - 0xDC00);
            ++i;
        }
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }
    return out;
}

}  // namespace machlator::jni
