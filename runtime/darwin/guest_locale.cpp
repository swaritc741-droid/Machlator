#include "guest_locale.hpp"

#include <langinfo.h>
#include <strings.h>

#include <array>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>

namespace machlator::darwin {
namespace {

struct Category {
    const char* variable;
    int guest_mask;
    int host;
    int host_mask;
};

constexpr int kDarwinAll = 0;
constexpr int kDarwinCtype = 2;
constexpr int kDarwinLast = 7;
constexpr int kDarwinAllMask = 0x3f;
constexpr const char* kUtf8Locale = "C.UTF-8";

constexpr std::array<Category, kDarwinLast> kCategories{{
    {"LC_ALL", kDarwinAllMask, LC_ALL, LC_ALL_MASK},
    {"LC_COLLATE", 1 << 0, LC_COLLATE, LC_COLLATE_MASK},
    {"LC_CTYPE", 1 << 1, LC_CTYPE, LC_CTYPE_MASK},
    {"LC_MONETARY", 1 << 3, LC_MONETARY, LC_MONETARY_MASK},
    {"LC_NUMERIC", 1 << 4, LC_NUMERIC, LC_NUMERIC_MASK},
    {"LC_TIME", 1 << 5, LC_TIME, LC_TIME_MASK},
    {"LC_MESSAGES", 1 << 2, LC_MESSAGES, LC_MESSAGES_MASK},
}};

struct Choice {
    std::string guest;
    std::string host;
};

struct State {
    std::mutex mutex;
    std::array<std::string, kDarwinLast> names;
    std::array<std::string, kDarwinLast> returned;
    State() { names.fill("C"); }
};

State& state() {
    static State* s = new State;
    return *s;
}

std::string environment_name(int category) {
    if (category != kDarwinCtype) return "C";
    for (const char* variable : {"LC_ALL", kCategories[category].variable, "LANG"}) {
        const char* value = std::getenv(variable);
        if (value && *value) return value;
    }
    return "C";
}

bool host_has(int category, const std::string& name) {
    locale_t made = ::newlocale(kCategories[category].host_mask, name.c_str(), nullptr);
    if (!made) return false;
    const bool usable = category != kDarwinCtype || ::strcasecmp(::nl_langinfo_l(CODESET, made), "UTF-8") == 0;
    ::freelocale(made);
    return usable;
}

std::optional<Choice> choose(int category, const std::string& requested) {
    const std::string name = requested.empty() ? environment_name(category) : requested;
    const char* fallback = category == kDarwinCtype ? kUtf8Locale : "C";
    if (name == "C" || name == "POSIX") return Choice{name, fallback};
    if (host_has(category, name)) return Choice{name, name};
    if (is_mac_locale_name(name) || (category == kDarwinCtype && name == "UTF-8")) return Choice{name, fallback};
    if (requested.empty()) return Choice{"C", fallback};
    return std::nullopt;
}

std::string all_names(const std::array<std::string, kDarwinLast>& names) {
    std::string joined = names[1];
    bool same = true;
    for (int i = 2; i < kDarwinLast; ++i) {
        same = same && names[i] == names[1];
        joined += "/" + names[i];
    }
    return same ? names[1] : joined;
}

std::array<std::string, kDarwinLast> split_names(const std::string& text) {
    std::array<std::string, kDarwinLast> parts;
    size_t from = 0;
    for (int i = 1; i < kDarwinLast; ++i) {
        if (from == std::string::npos) {
            parts[i] = parts[i - 1];
            continue;
        }
        const size_t slash = text.find('/', from);
        parts[i] = text.substr(from, slash == std::string::npos ? slash : slash - from);
        from = slash == std::string::npos ? slash : slash + 1;
    }
    return parts;
}

}  // namespace

void init_guest_locale() { ::setlocale(LC_CTYPE, kUtf8Locale); }

bool is_mac_locale_name(std::string_view n) {
    const auto lower = [](char c) { return c >= 'a' && c <= 'z'; };
    const auto upper = [](char c) { return c >= 'A' && c <= 'Z'; };
    return n.size() >= 5 && lower(n[0]) && lower(n[1]) && n[2] == '_' && upper(n[3]) && upper(n[4]) &&
           (n.size() == 5 || n[5] == '.' || n[5] == '@');
}

char* guest_setlocale(int category, const char* name) {
    if (category < kDarwinAll || category >= kDarwinLast) {
        errno = EINVAL;
        return nullptr;
    }
    State& s = state();
    std::lock_guard lock(s.mutex);
    if (name) {
        std::array<std::string, kDarwinLast> requested;
        std::array<std::optional<Choice>, kDarwinLast> chosen;
        if (category == kDarwinAll) requested = split_names(name);
        else requested[category] = name;
        const int first = category == kDarwinAll ? 1 : category;
        const int last = category == kDarwinAll ? kDarwinLast - 1 : category;
        for (int i = first; i <= last; ++i) {
            chosen[i] = choose(i, requested[i]);
            if (!chosen[i]) return nullptr;
        }
        for (int i = first; i <= last; ++i) {
#if !defined(__BIONIC__)
            // Bionic has one setting for all categories, ASCII or UTF-8: for a moment every thread would be without UTF-8.
            if (i != kDarwinCtype) ::setlocale(kCategories[i].host, chosen[i]->host.c_str());
#endif
            s.names[i] = chosen[i]->guest;
        }
        ::setlocale(LC_CTYPE, choose(kDarwinCtype, s.names[kDarwinCtype])->host.c_str());
    }
    s.returned[category] = category == kDarwinAll ? all_names(s.names) : s.names[category];
    return s.returned[category].data();
}

std::string host_charset_name(const char* name) {
    const std::string_view full(name ? name : "");
    const std::string_view base = full.substr(0, full.find("//"));
    const std::string suffix(full.substr(base.size()));
    const auto is = [&](std::string_view known) {
        return base.size() == known.size() && ::strncasecmp(base.data(), known.data(), known.size()) == 0;
    };
    if (is("UCS-4-INTERNAL") || is("UTF-32-INTERNAL")) return "UTF-32LE" + suffix;
    if (is("UCS-2-INTERNAL") || is("UTF-16-INTERNAL")) return "UTF-16LE" + suffix;
    return std::string(full);
}

locale_t guest_newlocale(int mask, const char* name, locale_t base) {
    mask &= kDarwinAllMask;
    std::array<std::optional<Choice>, kDarwinLast> chosen;
    for (int i = 1; i < kDarwinLast; ++i) {
        if (!(mask & kCategories[i].guest_mask)) continue;
        chosen[i] = choose(i, name ? name : "C");
        if (!chosen[i]) {
            errno = ENOENT;
            return nullptr;
        }
    }
#if defined(__BIONIC__)
    // A locale of Bionic says ASCII or UTF-8 and nothing else, and its newlocale neither reads nor frees `base`: built category
    // by category as below, every object but the last would be lost (224 bytes a call).
    (void)base;
    return ::newlocale(LC_ALL_MASK, kUtf8Locale, nullptr);
#else
    locale_t made;
    if (mask == kDarwinAllMask) {  // `base` does not count
        made = ::newlocale(LC_ALL_MASK, "C", nullptr);
        if (made) {
            if (locale_t utf8 = ::newlocale(LC_CTYPE_MASK, kUtf8Locale, made)) made = utf8;
        }
    } else {
        made = guest_duplocale(base);
    }
    for (int i = 1; made && i < kDarwinLast; ++i) {
        if (!chosen[i]) continue;
        locale_t next = ::newlocale(kCategories[i].host_mask, chosen[i]->host.c_str(), made);
        if (!next) {
            const int why = errno;
            ::freelocale(made);
            errno = why;
        }
        made = next;
    }
    return made;
#endif
}

locale_t guest_duplocale(locale_t from) { return ::duplocale(from ? from : ::uselocale(nullptr)); }

int guest_freelocale(locale_t l) {
    if (!l || l == LC_GLOBAL_LOCALE) {
        errno = EINVAL;
        return -1;
    }
    ::freelocale(l);
    return 0;
}

}  // namespace machlator::darwin
