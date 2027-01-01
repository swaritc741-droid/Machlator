// The parts of CoreFoundation a program of the C++ kind lives on: it keeps its text, its data, its dates and the places of
// its files in CoreFoundation's own objects and changes them there. Part of darwin_compat_shims.cpp; Rise of the Tomb Raider
// (Feral's own layer over the system, 2026-12-30) was the first to ask for most of them.

// Functions with arguments after the named ones: the arm64 Mac passes those on the stack, in slots of eight bytes.
extern "C" void compat_cf_calendar_compose(void* calendar, double* at, const char* parts, ...);
extern "C" void compat_cf_calendar_decompose(void* calendar, double at, const char* parts, ...);
#if defined(__aarch64__)
#define MLR_CF_VA_STUB(name, reg)        \
    ".globl " #name "\n"                 \
    ".type " #name ", %function\n"       \
    ".p2align 2\n" #name ":\n"           \
    "    mov " #reg ", sp\n"             \
    "    b " #name "_impl\n"             \
    ".size " #name ", .-" #name "\n"
// The date of the second is in d0.
__asm__(".text\n"
        MLR_CF_VA_STUB(compat_cf_calendar_compose, x3)
        MLR_CF_VA_STUB(compat_cf_calendar_decompose, x2));
#undef MLR_CF_VA_STUB
#endif

namespace {
namespace cf_more {

constexpr double kReferenceDate = 978307200.0;  // 2001-01-01 00:00:00 UTC after 1970
constexpr uint64_t kTypeIdNull = 16, kTypeIdBundle = 28, kTypeIdUrl = 29, kTypeIdDate = 42;

struct Range {
    long at, length;
};
void* kept(void* obj) {  // what a "Create" or "Copy" function hands out: the caller releases it
    if (obj) objc::retain_object(static_cast<objc::ObjcObject*>(obj));
    return obj;
}
std::string text_of(const void* s) { return s ? cf_string_utf8(s) : std::string(); }
void* url_class() { return objc::lookup_class("NSURL"); }

// ---- text
void change(void* s, Range r, const void* with) {
    if (s) msg<void>(s, "replaceCharactersInRange:withString:", r.at, r.length, with);
}
void* mutable_copy(const void* s) {
    void* const made = msg(msg(objc::lookup_class("NSMutableString"), "alloc"), "init");
    if (made && s) msg<void>(made, "setString:", s);
    return made;
}
uint8_t find(const void* s, const void* what, Range within, uint64_t options, Range* found) {
    if (!s || !what) return 0;
    const Range r = msg<Range>(s, "rangeOfString:options:range:", what, options, within.at, within.length);
    if (r.at < 0 || r.at == INT64_MAX || r.length <= 0) return 0;  // NSNotFound
    if (found) *found = r;
    return 1;
}
long find_and_replace(void* s, const void* what, const void* with, Range within, uint64_t options) {
    const long added = msg<long>(with, "length");
    long count = 0;
    Range hit{};
    constexpr uint64_t kBackwards = 4, kAnchored = 8;
    while (find(s, what, within, options, &hit)) {
        change(s, hit, with);
        ++count;
        if (options & kAnchored) break;
        if (options & kBackwards) {
            within.length = hit.at - within.at;
        } else {
            const long end = within.at + within.length;
            within.at = hit.at + added;
            within.length = end - (hit.at + hit.length);
        }
        if (within.length <= 0) break;
    }
    return count;
}
// The letters of U+00C0 .. U+017F without their accents; '.' = a letter of its own.
const char kPlainLetters[] =
    "AAAAAA.CEEEEIIII.NOOOOO..UUUUY..aaaaaa.ceeeeiiii.nooooo..uuuuy.y"
    "AaAaAaCcCcCcCcDd..EeEeEeEeEeGgGgGgGgHh..IiIiIiIiI...JjKk.LlLlLl."
    "...NnNnNn...OoOoOo..RrRrRrSsSsSsSsTtTt..UuUuUuUuUuUuWwYyYZzZzZz.";
static_assert(sizeof(kPlainLetters) == 0x180 - 0xC0 + 1);
std::string without_accents(const std::string& from) {
    std::string out;
    for (size_t i = 0; i < from.size(); ++i) {
        const auto a = static_cast<uint8_t>(from[i]), b = i + 1 < from.size() ? static_cast<uint8_t>(from[i + 1]) : uint8_t{0};
        const uint32_t c = (a & 0xE0) == 0xC0 ? (a & 0x1Fu) << 6 | (b & 0x3Fu) : 0;
        if (c >= 0x300 && c < 0x370) {  // an accent that stands apart
            ++i;
        } else if (c >= 0xC0 && c < 0x180 && kPlainLetters[c - 0xC0] != '.') {
            out += kPlainLetters[c - 0xC0];
            ++i;
        } else {
            out += from[i];
        }
    }
    return out;
}
uint8_t transform(void* s, Range* range, const void* how, uint8_t reverse) {
    const std::string name = text_of(how);
    if (!s || reverse || (name.find("Diacritics") == std::string::npos && name.find("CombiningMarks") == std::string::npos)) {
        UE4_ONCE("CFStringTransform", "only the removal of accents is done here: not transformed");
        return 0;
    }
    const long length = msg<long>(s, "length");
    const Range r = range ? *range : Range{0, length};
    if (r.at < 0 || r.length < 0 || r.at + r.length > length) return 0;
    void* const plain = cf_make_string(without_accents(text_of(msg(s, "substringWithRange:", r.at, r.length))));
    change(s, r, plain);
    if (range) range->length = msg<long>(plain, "length");
    objc::release_object(static_cast<objc::ObjcObject*>(plain));
    return 1;
}

// ---- dates. A zone has a name; the phone's own does the arithmetic, and "UTC" and "GMT" are what they are.
struct GregorianDate {
    int32_t year;
    int8_t month, day, hour, minute;
    double second;
};
void* (*g_zone_name)(void*) = nullptr;
bool utc(void* zone) {
    if (!zone) return true;
    const std::string name = text_of(g_zone_name ? g_zone_name(zone) : nullptr);
    return name == "UTC" || name == "GMT" || name == "Etc/UTC" || name == "Etc/GMT";
}
std::tm parts_of(void* zone, double at) {
    const auto t = static_cast<std::time_t>(std::floor(at + kReferenceDate));
    std::tm tm{};
    if (utc(zone)) gmtime_r(&t, &tm);
    else localtime_r(&t, &tm);
    return tm;
}
double time_of(void* zone, int64_t year, int64_t month, int64_t day, int64_t hour, int64_t minute, double second) {
    std::tm tm{};
    tm.tm_year = static_cast<int>(year - 1900);
    tm.tm_mon = static_cast<int>(month - 1);
    tm.tm_mday = static_cast<int>(day);
    tm.tm_hour = static_cast<int>(hour);
    tm.tm_min = static_cast<int>(minute);
    tm.tm_isdst = -1;
    return static_cast<double>(utc(zone) ? timegm(&tm) : mktime(&tm)) + second - kReferenceDate;
}
GregorianDate gregorian(double at, void* zone) {
    const std::tm tm = parts_of(zone, at);
    const double whole = std::floor(at);
    return {tm.tm_year + 1900,
            static_cast<int8_t>(tm.tm_mon + 1),
            static_cast<int8_t>(tm.tm_mday),
            static_cast<int8_t>(tm.tm_hour),
            static_cast<int8_t>(tm.tm_min),
            tm.tm_sec + (at - whole)};
}

struct Calendar : objc::ObjcObject {
    void* zone = nullptr;  // null here: the phone's
    ~Calendar() {
        if (zone) objc::release_object(static_cast<objc::ObjcObject*>(zone));
    }
};
objc::ObjcClass* g_calendar = nullptr;
void* (*g_own_zone)() = nullptr;
void* zone_of(Calendar* c) {
    if (c && c->zone) return c->zone;
    static void* const s_own = g_own_zone ? g_own_zone() : nullptr;
    return s_own;
}

// A date by one of Unicode's patterns ("yyyy-MM-dd HH:mm"); the names of months and days are English.
std::string date_text(const std::string& pattern, double at, void* zone) {
    static const char* const kMonths[] = {"January", "February", "March",     "April",   "May",      "June",
                                          "July",    "August",   "September", "October", "November", "December"};
    static const char* const kDays[] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
    const std::tm tm = parts_of(zone, at);
    std::string out;
    const auto number = [&](int v, size_t width) {
        std::string d = std::to_string(v);
        out.append(d.size() < width ? width - d.size() : 0, '0');
        out += d;
    };
    for (size_t i = 0; i < pattern.size();) {
        const char c = pattern[i];
        if (c == '\'') {  // plain text between quotes; two quotes are one
            const size_t end = pattern.find('\'', i + 1);
            if (end == i + 1) out += '\'';
            else out += pattern.substr(i + 1, end == std::string::npos ? end : end - i - 1);
            i = end == std::string::npos ? pattern.size() : end + 1;
            continue;
        }
        size_t n = 1;
        while (i + n < pattern.size() && pattern[i + n] == c) ++n;
        i += n;
        const int h = tm.tm_hour;
        switch (c) {
            case 'y': case 'Y': case 'u': number(n == 2 ? (tm.tm_year + 1900) % 100 : tm.tm_year + 1900, n); break;
            case 'M': case 'L':
                if (n < 3) number(tm.tm_mon + 1, n);
                else out += std::string(kMonths[tm.tm_mon]).substr(0, n == 3 ? 3 : n == 5 ? 1 : std::string::npos);
                break;
            case 'd': number(tm.tm_mday, n); break;
            case 'D': number(tm.tm_yday + 1, n); break;
            case 'E': case 'e': case 'c': out += std::string(kDays[tm.tm_wday]).substr(0, n < 4 ? 3 : std::string::npos); break;
            case 'a': out += h < 12 ? "AM" : "PM"; break;
            case 'H': number(h, n); break;
            case 'k': number(h ? h : 24, n); break;
            case 'h': number(h % 12 ? h % 12 : 12, n); break;
            case 'K': number(h % 12, n); break;
            case 'm': number(tm.tm_min, n); break;
            case 's': number(tm.tm_sec, n); break;
            case 'S': {
                char digits[16];
                std::snprintf(digits, sizeof(digits), "%09d", static_cast<int>((at - std::floor(at)) * 1e9));
                out += std::string(digits).substr(0, std::min<size_t>(n, 9));
                break;
            }
            case 'z': case 'v': out += utc(zone) ? "GMT" : tm.tm_zone ? tm.tm_zone : ""; break;
            case 'Z': case 'x': case 'X': {
                const long off = utc(zone) ? 0 : tm.tm_gmtoff / 60;
                char z[16];
                std::snprintf(z, sizeof(z), "%c%02ld%02ld", off < 0 ? '-' : '+', std::labs(off) / 60, std::labs(off) % 60);
                out += z;
                break;
            }
            default: out.append(n, c); break;
        }
    }
    return out;
}
struct DateFormatter : objc::ObjcObject {
    std::string format;
    void* zone = nullptr;
    ~DateFormatter() {
        if (zone) objc::release_object(static_cast<objc::ObjcObject*>(zone));
    }
};
objc::ObjcClass* g_date_formatter = nullptr;
void* format_date(DateFormatter* f, double at) {
    return f ? cf_make_string(date_text(f->format, at, f->zone ? f->zone : zone_of(nullptr))) : nullptr;
}

#include "core_foundation_streams.inl"
#include "core_services_more.inl"

// ---- addresses
bool url_letter(char c) { return std::isalnum(static_cast<unsigned char>(c)) || std::strchr("-_.!~*'();/?:@&=+$,", c) != nullptr; }
void* escaped(const void* s, const void* leave, const void* also) {
    const std::string text = text_of(s), kept_as_is = text_of(leave), wanted = text_of(also);
    std::string out;
    for (const char c : text) {
        const bool plain = c && ((url_letter(c) && wanted.find(c) == std::string::npos) || kept_as_is.find(c) != std::string::npos);
        if (plain) {
            out += c;
        } else {
            char code[4];
            std::snprintf(code, sizeof(code), "%%%02X", static_cast<unsigned char>(c));
            out += code;
        }
    }
    return cf_make_string(out);
}
void* unescaped(const void* s, const void* leave) {
    if (!s) return nullptr;
    const std::string text = text_of(s), kept_as_is = text_of(leave);
    if (!leave) return cf_make_string(text);  // nothing is replaced then, says CFURL.h
    std::string out;
    for (size_t i = 0; i < text.size(); ++i) {
        const bool code = text[i] == '%' && i + 2 < text.size() && std::isxdigit(static_cast<unsigned char>(text[i + 1])) &&
                          std::isxdigit(static_cast<unsigned char>(text[i + 2]));
        const char c = code ? static_cast<char>(std::stoi(text.substr(i + 1, 2), nullptr, 16)) : text[i];
        if (code && kept_as_is.find(c) != std::string::npos) {
            out += text.substr(i, 3);
            i += 2;
            continue;
        }
        out += c;
        if (code) i += 2;
    }
    return cf_make_string(out);
}
std::string bundle_path(const void* bundle) {
    void* const url = bundle ? msg(bundle, "bundlePath") : nullptr;
    const std::string p = text_of(url);
    return p.empty() ? bundle_dir() : p;
}

void register_strings(auto& reg) {
    const char* const cf = "CoreFoundation";
    reg(cf, "_CFStringAppendCharacters", +[](void* s, const uint16_t* text, long n) {
        if (s && text && n > 0) msg<void>(s, "appendString:", msg(objc::lookup_class("NSString"), "stringWithCharacters:length:", text, static_cast<uint64_t>(n)));
    });
    reg(cf, "_CFStringAppend", +[](void* s, const void* more) {
        if (s && more) msg<void>(s, "appendString:", more);
    });
    // CFStringAppendFormat(string, options, format, ...) has the arguments where CFStringCreateWithFormat has them.
    reg(cf, "_CFStringInsert", +[](void* s, long at, const void* what) { change(s, {at, 0}, what); });
    reg(cf, "_CFStringDelete", +[](void* s, Range r) {
        if (s) msg<void>(s, "deleteCharactersInRange:", r.at, r.length);
    });
    reg(cf, "_CFStringReplace", &change);
    reg(cf, "_CFStringReplaceAll", +[](void* s, const void* with) {
        if (s && with) msg<void>(s, "setString:", with);
    });
    reg(cf, "_CFStringCreateMutableCopy", +[](void*, long, const void* s) -> void* { return mutable_copy(s); });
    reg(cf, "_CFStringCreateWithFileSystemRepresentation",
        +[](void*, const char* path) -> void* { return path ? cf_make_string(path) : nullptr; });
    reg(cf, "_CFStringLowercase", +[](void* s, const void*) {
        if (s) msg<void>(s, "setString:", msg(s, "lowercaseString"));
    });
    reg(cf, "_CFStringUppercase", +[](void* s, const void*) {
        if (s) msg<void>(s, "setString:", msg(s, "uppercaseString"));
    });
    reg(cf, "_CFStringCompareWithOptions", +[](const void* a, const void* b, Range r, uint64_t options) -> long {
        return a && b ? msg<long>(a, "compare:options:range:", b, options, r.at, r.length) : 0;
    });
    reg(cf, "_CFStringFindWithOptions", &find);
    reg(cf, "_CFStringFind", +[](const void* s, const void* what, uint64_t options) -> Range {
        Range r{-1, 0};
        if (s) find(s, what, {0, msg<long>(s, "length")}, options, &r);
        return r;
    });
    reg(cf, "_CFStringFindAndReplace", &find_and_replace);
    reg(cf, "_CFStringTransform", &transform);

    reg(cf, "_CFAttributedStringCreateMutable",
        +[](void*, long) -> void* { return msg(msg(objc::lookup_class("NSMutableAttributedString"), "alloc"), "init"); });
    reg(cf, "_CFAttributedStringReplaceString", +[](void* s, Range r, const void* with) { change(s, r, with); });
    reg(cf, "_CFAttributedStringSetAttribute", +[](void* s, Range r, const void* name, const void* value) {
        if (s) msg<void>(s, "addAttribute:value:range:", name, value, r.at, r.length);
    });
}

void register_containers(auto& reg) {
    const char* const cf = "CoreFoundation";
    reg(cf, "_CFArrayInsertValueAtIndex", +[](void* a, long at, const void* value) {
        if (a && at >= 0) msg<void>(a, "insertObject:atIndex:", value, at);
    });
    reg(cf, "_CFArrayRemoveValueAtIndex", +[](void* a, long at) {
        if (a && at >= 0 && at < msg<long>(a, "count")) msg<void>(a, "removeObjectAtIndex:", at);
    });
    reg(cf, "_CFArrayRemoveAllValues", +[](void* a) {
        if (a) msg<void>(a, "removeAllObjects");
    });
}

void register_dates(auto& reg) {
    const char* const cf = "CoreFoundation";
    reg(cf, "_CFAbsoluteTimeGetGregorianDate", &gregorian);
    reg(cf, "_CFGregorianDateGetAbsoluteTime", +[](GregorianDate d, void* zone) -> double {
        return time_of(zone, d.year, d.month, d.day, d.hour, d.minute, d.second);
    });
    reg(cf, "_CFAbsoluteTimeGetDayOfWeek", +[](double at, void* zone) -> int32_t {
        const int day = parts_of(zone, at).tm_wday;
        return day ? day : 7;  // Monday is 1
    });
    reg(cf, "_CFTimeZoneGetSecondsFromGMT",
        +[](void* zone, double at) -> double { return utc(zone) ? 0.0 : static_cast<double>(parts_of(zone, at).tm_gmtoff); });
    reg(cf, "_CFTimeZoneIsDaylightSavingTime", +[](void* zone, double at) -> uint8_t { return parts_of(zone, at).tm_isdst > 0; });
    reg(cf, "_CFTimeZoneGetDaylightSavingTimeOffset",
        +[](void* zone, double at) -> double { return parts_of(zone, at).tm_isdst > 0 ? 3600.0 : 0.0; });
    // The next change of the clocks, or 0 when none comes within a year.
    reg(cf, "_CFTimeZoneGetNextDaylightSavingTimeTransition", +[](void* zone, double at) -> double {
        if (utc(zone)) return 0;
        const auto offset = [zone](double t) { return parts_of(zone, t).tm_gmtoff; };
        const long now = offset(at);
        constexpr double kDay = 86400;
        for (double t = at; t < at + 366 * kDay; t += kDay) {
            if (offset(t + kDay) == now) continue;
            double lo = t, hi = t + kDay;
            while (hi - lo > 0.5) (offset((lo + hi) / 2) == now ? lo : hi) = (lo + hi) / 2;
            return std::floor(hi);
        }
        return 0;
    });
    reg(cf, "_CFTimeZoneCopyLocalizedName", +[](void* zone, long, void*) -> void* {
        return kept(g_zone_name && zone ? g_zone_name(zone) : nullptr);
    });

    reg(cf, "_CFCalendarCreateWithIdentifier", +[](void*, void*) -> void* { return objc::make_object<Calendar>(g_calendar); });
    reg(cf, "_CFCalendarCopyCurrent", +[]() -> void* { return objc::make_object<Calendar>(g_calendar); });
    reg(cf, "_CFCalendarSetTimeZone", +[](Calendar* c, void* zone) {
        if (!c) return;
        void* const old = c->zone;
        c->zone = kept(zone);
        if (old) objc::release_object(static_cast<objc::ObjcObject*>(old));
    });

    reg(cf, "_CFDateFormatterCreate", +[](void*, void*, long date, long time) -> void* {
        auto* const f = objc::make_object<DateFormatter>(g_date_formatter);
        f->format = date ? "yyyy-MM-dd" : "";
        if (time) f->format += std::string(date ? " " : "") + (time == 1 ? "HH:mm" : "HH:mm:ss");
        return f;
    });
    reg(cf, "_CFDateFormatterSetFormat", +[](DateFormatter* f, const void* format) {
        if (f) f->format = text_of(format);
    });
    reg(cf, "_CFDateFormatterSetProperty", +[](DateFormatter* f, const void* key, void* value) {
        if (!f || text_of(key).find("TimeZone") == std::string::npos) return;
        if (f->zone) objc::release_object(static_cast<objc::ObjcObject*>(f->zone));
        f->zone = kept(value);
    });
    reg(cf, "_CFDateFormatterCreateStringWithAbsoluteTime", +[](void*, DateFormatter* f, double at) -> void* { return format_date(f, at); });
    reg(cf, "_CFDateFormatterCreateStringWithDate", +[](void*, DateFormatter* f, const void* date) -> void* {
        return date ? format_date(f, msg<double>(date, "timeIntervalSinceReferenceDate")) : nullptr;
    });

    static void* (*s_number)(void*, long, const void*) = nullptr;
    s_number = reinterpret_cast<decltype(s_number)>(g_resolver->find("CoreFoundation", "_CFNumberCreate"));
    reg(cf, "_CFNumberFormatterCreate", +[](void*, void*, long style) -> void* {
        void* const f = msg(msg(objc::lookup_class("NSNumberFormatter"), "alloc"), "init");
        if (f) msg<void>(f, "setNumberStyle:", style);
        return f;
    });
    reg(cf, "_CFNumberFormatterCreateStringWithNumber",
        +[](void*, void* f, const void* number) -> void* { return f && number ? kept(msg(f, "stringFromNumber:", number)) : nullptr; });
    reg(cf, "_CFNumberFormatterCreateStringWithValue", +[](void*, void* f, long type, const void* value) -> void* {
        void* const number = f && value && s_number ? s_number(nullptr, type, value) : nullptr;
        if (!number) return nullptr;
        void* const text = kept(msg(f, "stringFromNumber:", number));
        objc::release_object(static_cast<objc::ObjcObject*>(number));
        return text;
    });
    reg(cf, "_CFNumberFormatterSetProperty", +[](void* f, const void* key, const void* value) {
        if (!f || !value) return;
        const std::string name = text_of(key);
        const auto is = [&](const char* end) { return name.find(end) != std::string::npos; };
        if (is("MaxFractionDigits")) msg<void>(f, "setMaximumFractionDigits:", msg<int64_t>(value, "longLongValue"));
        else if (is("MinFractionDigits")) msg<void>(f, "setMinimumFractionDigits:", msg<int64_t>(value, "longLongValue"));
        else if (is("MinIntegerDigits")) msg<void>(f, "setMinimumIntegerDigits:", msg<int64_t>(value, "longLongValue"));
        else if (is("UseGroupingSeparator")) msg<void>(f, "setUsesGroupingSeparator:", msg<bool>(value, "boolValue"));
    });
}

void register_urls(auto& reg) {
    const char* const cf = "CoreFoundation";
    reg(cf, "_CFURLCopyAbsoluteURL", +[](void* url) -> void* { return url ? kept(msg(url, "absoluteURL")) : nullptr; });
    reg(cf, "_CFURLCopyHostName", +[](void* url) -> void* { return url ? kept(msg(url, "host")) : nullptr; });
    reg(cf, "_CFURLCopyScheme", +[](void* url) -> void* { return url ? kept(msg(url, "scheme")) : nullptr; });
    reg(cf, "_CFURLGetString", +[](void* url) -> void* {
        if (!url || msg<bool>(url, "isKindOfClass:", url_class())) return url ? msg(url, "relativeString") : nullptr;
        // Some of the runtime's functions hand out a file's place as plain text.
        const std::string at = text_of(url);
        return at.empty() || at[0] != '/' ? url : msg(msg(url_class(), "fileURLWithPath:", url), "absoluteString");
    });
    reg(cf, "_CFURLCreateFromFSRef", +[](void*, const uint8_t* ref) -> void* {
        uint32_t tag = 0, at = 0;
        if (ref) {
            std::memcpy(&tag, ref, 4);
            std::memcpy(&at, ref + 4, 4);
        }
        if (tag != old_mac::kPathRefTag) return nullptr;
        return kept(path_to_url(cf_make_string(old_mac::path_of_ref(at))));
    });
    reg(cf, "_CFURLCreateWithFileSystemPathRelativeToBase", +[](void*, const void* path, long style, uint8_t folder, void* base) -> void* {
        if (!path) return nullptr;
        std::string at = plain_path(text_of(path), style);
        if (base && (at.empty() || at[0] != '/')) {
            const std::string from = text_of(msg(base, "path"));
            at = from + (from.empty() || from.back() == '/' ? "" : "/") + at;
        }
        return kept(msg(url_class(), "fileURLWithPath:isDirectory:", cf_make_string(at), folder != 0));
    });
    reg(cf, "_CFURLCreateStringByAddingPercentEscapes",
        +[](void*, const void* s, const void* leave, const void* also, uint32_t) -> void* { return s ? escaped(s, leave, also) : nullptr; });
    reg(cf, "_CFURLCreateStringByReplacingPercentEscapes", +[](void*, const void* s, const void* leave) -> void* { return unescaped(s, leave); });
    // Bookmarks: the place of a file kept over its moves. None is made; a program that is told so keeps the path.
    reg(cf, "_CFURLCreateBookmarkData", +[](void*, void*, uint64_t, void*, void*, void** error) -> void* {
        if (error) *error = nullptr;
        return nullptr;
    });
    reg(cf, "_CFURLWriteBookmarkDataToFile", +[](void*, void*, uint64_t, void** error) -> uint8_t {
        if (error) *error = nullptr;
        return 0;
    });

    // Parts of a bundle.
    reg(cf, "_CFBundleCopyAuxiliaryExecutableURL", +[](void* bundle, const void* name) -> void* {
        const std::string at = bundle_path(bundle) + "/Contents/MacOS/" + text_of(name);
        std::error_code ec;
        return name && std::filesystem::exists(at, ec) ? kept(path_to_url(cf_make_string(at))) : nullptr;
    });
    reg(cf, "_CFBundleCopyBundleLocalizations", +[](void*) -> void* { return kept(msg(main_bundle(), "localizations")); });
    reg(cf, "_CFBundleCopyPreferredLocalizationsFromArray", +[](void* names) -> void* {
        return names ? kept(msg(objc::lookup_class("NSBundle"), "preferredLocalizationsFromArray:", names)) : nullptr;
    });
    reg(cf, "_CFBundleCopyResourceURLsOfType", +[](void* bundle, const void* type, const void* folder) -> void* {
        const std::string at = bundle_path(bundle) + "/Contents/Resources" + (folder ? "/" + text_of(folder) : std::string());
        const std::string end = type ? "." + text_of(type) : std::string();
        std::vector<std::string> names;
        std::error_code ec;
        for (const auto& e : std::filesystem::directory_iterator(at, ec)) {
            const std::string p = e.path().string();
            if (p.size() >= end.size() && p.compare(p.size() - end.size(), end.size(), end) == 0) names.push_back(p);
        }
        std::sort(names.begin(), names.end());
        std::vector<void*> urls;
        for (const std::string& p : names) urls.push_back(path_to_url(cf_make_string(p)));
        return make_array(urls);
    });
}

// The processes, files and events of Carbon that are still named beside CoreFoundation.
void register_carbon(auto& reg) {
    const char* const cs = "CoreServices";
    const char* const as = "ApplicationServices";
    constexpr int32_t kParam = -50, kNotFound = -43, kDenied = -5000;
    reg(as, "_GetProcessBundleLocation", +[](const uint32_t* number, uint8_t* ref) -> int32_t {
        return number ? old_mac::path_make_ref(bundle_dir().c_str(), ref, nullptr) : kParam;
    });
    reg(as, "_GetFrontProcess", +[](uint32_t* number) -> int32_t {
        if (!number) return kParam;
        number[0] = 0;
        number[1] = 2;  // kCurrentProcess, as GetCurrentProcess says
        return 0;
    });
    reg(as, "_SameProcess", +[](const uint32_t* a, const uint32_t* b, uint8_t* same) -> int32_t {
        if (!a || !b || !same) return kParam;
        *same = a[0] == b[0] && a[1] == b[1];
        return 0;
    });
    reg(as, "_LaunchApplication", +[](void*) -> int32_t { return kNotFound; });
    reg(cs, "_AEInstallEventHandler", +[](uint32_t, uint32_t, void*, void*, uint8_t) -> int32_t { return 0; });
    reg(cs, "_AERemoveEventHandler", +[](uint32_t, uint32_t, void*, uint8_t) -> int32_t { return 0; });
    reg(cs, "_FSCompareFSRefs", +[](const uint8_t* a, const uint8_t* b) -> int32_t {
        if (!a || !b) return kParam;
        return std::memcmp(a, b, 8) == 0 ? 0 : -1303;  // diffVolErr: not the same file
    });
    reg(cs, "_FSIsAliasFile", +[](const uint8_t* ref, uint8_t* alias, uint8_t* folder) -> int32_t {
        if (!ref) return kParam;
        if (alias) *alias = 0;
        uint32_t at = 0;
        std::memcpy(&at, ref + 4, 4);
        std::error_code ec;
        if (folder) *folder = std::filesystem::is_directory(old_mac::path_of_ref(at), ec);
        return 0;
    });
    reg(cs, "_FSResolveAliasFile", +[](const uint8_t* ref, uint8_t, uint8_t* folder, uint8_t* alias) -> int32_t {
        if (!ref) return kParam;
        if (alias) *alias = 0;
        uint32_t at = 0;
        std::memcpy(&at, ref + 4, 4);
        std::error_code ec;
        if (folder) *folder = std::filesystem::is_directory(old_mac::path_of_ref(at), ec);
        return 0;
    });
    reg(cs, "_FSGetCatalogInfo", +[](const uint8_t* ref, uint32_t, void* info, void* name, void*, uint8_t* parent) -> int32_t {
        uint32_t tag = 0, at = 0;
        if (ref) {
            std::memcpy(&tag, ref, 4);
            std::memcpy(&at, ref + 4, 4);
        }
        const std::filesystem::path path = tag == old_mac::kPathRefTag ? old_mac::path_of_ref(at) : std::string();
        if (path.empty()) return kNotFound;
        if (info) {
            UE4_ONCE("FSGetCatalogInfo", "only the name and the folder of a file are told: the record is zeros");
            std::memset(info, 0, 144);  // FSCatalogInfo
        }
        if (name) {  // HFSUniStr255
            const std::u16string u = cf_string_utf16(cf_make_string(path.filename().string()));
            const auto n = static_cast<uint16_t>(std::min<size_t>(u.size(), 255));
            std::memcpy(name, &n, 2);
            std::memcpy(static_cast<uint8_t*>(name) + 2, u.data(), n * size_t{2});
        }
        return parent ? old_mac::path_make_ref(path.parent_path().c_str(), parent, nullptr) : 0;
    });
    reg(cs, "_FSPathMoveObjectToTrashSync", +[](const char*, char** out, uint32_t) -> int32_t {
        if (out) *out = nullptr;
        return kDenied;
    });
    reg(cs, "_LSCopyDisplayNameForURL", +[](const void* url, void** name) -> int32_t {
        if (!url || !name) return kParam;
        *name = kept(msg(url, "lastPathComponent"));
        return 0;
    });
    // LSItemInfoRecord: flags, filetype, creator, extension, iconFileName, kindID, all left out
    reg(cs, "_LSCopyItemInfoForURL", +[](const void* url, uint32_t, void* info) -> int32_t {
        if (!url || !info) return kParam;
        std::memset(info, 0, 40);
        return 0;
    });
    reg(cs, "_LSOpenFromRefSpec", +[](const void*, uint8_t*) -> int32_t { return -10814; });  // kLSApplicationNotFoundErr
    // LongDateTime: seconds since 1904, by the clock on the wall
    reg(cs, "_UCConvertCFAbsoluteTimeToLongDateTime", +[](double at, int64_t* out) -> int32_t {
        if (!out) return kParam;
        *out = static_cast<int64_t>(std::floor(at)) + 3061152000 + parts_of(zone_of(nullptr), at).tm_gmtoff;
        return 0;
    });
    reg(cs, "_UCConvertLongDateTimeToCFAbsoluteTime", +[](int64_t from, double* out) -> int32_t {
        if (!out) return kParam;
        const auto at = static_cast<double>(from - 3061152000);
        *out = at - static_cast<double>(parts_of(zone_of(nullptr), at).tm_gmtoff);
        return 0;
    });
}

// ---- Windows' numbers of the languages, for programs that came from there
constexpr std::pair<const char*, uint32_t> kWindowsLocales[] = {
    {"ar_SA", 0x0401}, {"bg_BG", 0x0402}, {"ca_ES", 0x0403}, {"zh_TW", 0x0404}, {"cs_CZ", 0x0405}, {"da_DK", 0x0406}, {"de_DE", 0x0407},
    {"el_GR", 0x0408}, {"en_US", 0x0409}, {"fi_FI", 0x040B}, {"fr_FR", 0x040C}, {"he_IL", 0x040D}, {"hu_HU", 0x040E}, {"is_IS", 0x040F},
    {"it_IT", 0x0410}, {"ja_JP", 0x0411}, {"ko_KR", 0x0412}, {"nl_NL", 0x0413}, {"nb_NO", 0x0414}, {"pl_PL", 0x0415}, {"pt_BR", 0x0416},
    {"ro_RO", 0x0418}, {"ru_RU", 0x0419}, {"hr_HR", 0x041A}, {"sk_SK", 0x041B}, {"sv_SE", 0x041D}, {"th_TH", 0x041E}, {"tr_TR", 0x041F},
    {"id_ID", 0x0421}, {"uk_UA", 0x0422}, {"be_BY", 0x0423}, {"sl_SI", 0x0424}, {"et_EE", 0x0425}, {"lv_LV", 0x0426}, {"lt_LT", 0x0427},
    {"vi_VN", 0x042A}, {"hi_IN", 0x0439}, {"ms_MY", 0x043E}, {"kk_KZ", 0x043F}, {"zh_CN", 0x0804}, {"de_CH", 0x0807}, {"en_GB", 0x0809},
    {"es_MX", 0x080A}, {"fr_BE", 0x080C}, {"it_CH", 0x0810}, {"nl_BE", 0x0813}, {"pt_PT", 0x0816}, {"zh_HK", 0x0C04}, {"de_AT", 0x0C07},
    {"en_AU", 0x0C09}, {"es_ES", 0x0C0A}, {"fr_CA", 0x0C0C}, {"zh_SG", 0x1004}, {"en_CA", 0x1009}, {"fr_CH", 0x100C}, {"en_NZ", 0x1409},
    {"en_IE", 0x1809}};
// "en-US", "en_US", "zh-Hans-CN": the number of language and region; without a known region the language's own; 0 = unknown.
uint32_t windows_locale(const void* name) {
    std::string s = text_of(name);
    s.resize(std::min(s.find_first_of("@."), s.size()));
    std::replace(s.begin(), s.end(), '-', '_');
    const std::string language = s.substr(0, s.find('_'));
    const std::string region = s.find('_') == std::string::npos ? std::string() : s.substr(s.rfind('_') + 1);
    if (language == "zh" && region.size() != 2) return s.find("Hant") == std::string::npos ? 0x0004 : 0x7C04;
    uint32_t of_language = 0;
    for (const auto& [known, number] : kWindowsLocales) {
        if (language != std::string_view(known, 2)) continue;
        if (region == known + 3) return number;
        of_language = number & 0x3FF;
    }
    return of_language;
}
void register_locales(auto& reg) {
    const char* const cf = "CoreFoundation";
    reg(cf, "_CFLocaleGetWindowsLocaleCodeFromLocaleIdentifier", &windows_locale);
    reg(cf, "_CFLocaleCreateLocaleIdentifierFromWindowsLocaleCode", +[](void*, uint32_t code) -> void* {
        for (const auto& [known, number] : kWindowsLocales) {
            if (number == code) return cf_make_string(known);
        }
        for (const auto& [known, number] : kWindowsLocales) {
            if ((number & 0x3FF) == code) return cf_make_string(std::string(known, 2));
        }
        return nullptr;
    });
}

// Everything that is not there on a phone and is answered as a Mac without it would.
void register_absent(auto& reg) {
    const char* const sec = "Security";
    const char* const net = "CFNetwork";
    constexpr int32_t kNoItem = -25300, kNoKeychain = -25291, kNoRight = -60005;
    reg(sec, "_AuthorizationCreate", +[](const void*, const void*, uint32_t, void** out) -> int32_t {
        if (out) *out = nullptr;
        return kNoRight;
    });
    reg(sec, "_AuthorizationCopyRights", +[](void*, const void*, const void*, uint32_t, void** out) -> int32_t {
        if (out) *out = nullptr;
        return kNoRight;
    });
    reg(sec, "_AuthorizationExecuteWithPrivileges", +[](void*, const char*, uint32_t, char* const*, void**) -> int32_t { return kNoRight; });
    reg(sec, "_AuthorizationFree", +[](void*, uint32_t) -> int32_t { return 0; });
    reg(sec, "_SecKeychainFindGenericPassword",
        +[](const void*, uint32_t, const char*, uint32_t, const char*, uint32_t* length, void** data, void** item) -> int32_t {
            if (length) *length = 0;
            if (data) *data = nullptr;
            if (item) *item = nullptr;
            return kNoItem;
        });
    reg(sec, "_SecKeychainAddGenericPassword",
        +[](const void*, uint32_t, const char*, uint32_t, const char*, uint32_t, const void*, void** item) -> int32_t {
            if (item) *item = nullptr;
            return kNoKeychain;
        });
    reg(sec, "_SecKeychainItemModifyContent", +[](void*, const void*, uint32_t, const void*) -> int32_t { return kNoKeychain; });
    reg(sec, "_SecKeychainItemCopyAttributesAndData", +[](void*, void*, uint32_t*, void**, uint32_t*, void**) -> int32_t { return kNoItem; });
    reg(sec, "_SecKeychainItemFreeAttributesAndData", +[](void*, void*) -> int32_t { return 0; });
    reg(sec, "_SecKeychainItemDelete", +[](void*) -> int32_t { return 0; });
    reg(sec, "_SecIdentityCreateWithCertificate", +[](const void*, void*, void** out) -> int32_t {
        if (out) *out = nullptr;
        return kNoItem;
    });
    reg(sec, "_SecTrustSettingsSetTrustSettings", +[](void*, uint32_t, void*) -> int32_t { return kNoRight; });
    reg(sec, "_SecTrustSetOptions", +[](void*, uint32_t) -> int32_t { return 0; });

    // Bonjour: the search for programs of the same kind in the house finds nobody.
    for (const char* name : {"_CFNetServiceBrowserCreate", "_CFNetServiceCreate"}) reg(net, name, +[](void*, void*, void*) -> void* { return make_opaque(); });
    for (const char* name : {"_CFNetServiceBrowserSearchForDomains", "_CFNetServiceBrowserSearchForServices"}) {
        reg(net, name, +[](void*, void*, void*, int32_t* error) -> uint8_t {
            UE4_ONCE("CFNetServiceBrowserSearch", "there is no Bonjour here: the search does not start");
            if (error) *error = -72000;  // kCFNetServicesErrorUnknown
            return 0;
        });
    }
    for (const char* name : {"_CFNetServiceBrowserInvalidate", "_CFNetServiceCancel"}) reg(net, name, +[](void*) {});
    reg(net, "_CFNetServiceBrowserStopSearch", +[](void*, const void*) {});
    for (const char* name : {"_CFNetServiceBrowserScheduleWithRunLoop", "_CFNetServiceBrowserUnscheduleFromRunLoop",
                             "_CFNetServiceScheduleWithRunLoop", "_CFNetServiceUnscheduleFromRunLoop"}) {
        reg(net, name, +[](void*, void*, void*) {});
    }
    for (const char* name : {"_CFNetServiceGetName", "_CFNetServiceGetTXTData"}) reg(net, name, +[](void*) -> void* { return nullptr; });
    reg(net, "_CFNetServiceCreateDictionaryWithTXTData", +[](void*, void*) -> void* { return nullptr; });
    reg(net, "_CFNetServiceSetClient", +[](void*, void*, void*) -> uint8_t { return 1; });
    reg("CoreFoundation", "_CFStreamCreatePairWithSocketToNetService", +[](void*, void*, void** read, void** write) {
        if (read) *read = nullptr;
        if (write) *write = nullptr;
    });

    reg("AppKit", "_NSDisableScreenUpdates", +[]() {});
    reg("AppKit", "_NSEnableScreenUpdates", +[]() {});
    reg("IOKit", "_IODestroyPlugInInterface", +[](void*) -> int32_t { return 0; });
    reg("IOKit", "_IORegistryEntryCopyFromPath", +[](uint32_t, const void*) -> uint32_t { return 0; });
    reg("IOKit", "_IOServiceNameMatching", +[](const char*) -> void* { return make_empty_dict(); });
    reg("CoreGraphics", "_CGRectEqualToRect", +[](NSRectD a, NSRectD b) -> bool {
        const auto same = [](double p, double q, double r, double s) { return std::min(p, p + q) == std::min(r, r + s) && std::fabs(q) == std::fabs(s); };
        return same(a.x, a.w, b.x, b.w) && same(a.y, a.h, b.y, b.h);
    });
    reg("CoreGraphics", "_CGRectGetMaxX", +[](NSRectD r) -> double { return r.w < 0 ? r.x : r.x + r.w; });
}

// Called when the shared runtime's own CoreFoundation is registered and g_resolver is known.
void register_all(loader::SymbolResolver& resolver) {
    objc::ObjcClass* const object = objc::lookup_class("NSObject");
    g_calendar = objc::register_class("__NSCFCalendar", object, sizeof(Calendar));
    g_date_formatter = objc::register_class("__NSCFDateFormatter", object, sizeof(DateFormatter));
    g_stream = objc::register_class("__NSCFStream", object, sizeof(Stream));
    g_http_message = objc::register_class("__NSCFHTTPMessage", object, sizeof(HttpMessage));
    g_zone_name = reinterpret_cast<decltype(g_zone_name)>(resolver.find("CoreFoundation", "_CFTimeZoneGetName"));
    g_own_zone = reinterpret_cast<decltype(g_own_zone)>(resolver.find("CoreFoundation", "_CFTimeZoneCopySystem"));

    auto reg = [&](const char* lib, const char* name, auto fn) {
        resolver.register_host_library_symbol(lib, name, ::machlator::x86::host_fn(fn));
    };
    register_strings(reg);
    register_containers(reg);
    register_dates(reg);
    register_urls(reg);
    register_streams(reg);
    register_carbon(reg);
    register_event_loop(reg);
    register_apple_events(reg);
    register_names(reg);
    register_locales(reg);
    register_absent(reg);

    const char* const cf = "CoreFoundation";
    using x86::Varargs;
#if defined(__aarch64__)
    resolver.register_host_library_symbol(cf, "_CFCalendarComposeAbsoluteTime",
        x86::host_varargs<uint8_t (*)(void*, double*, const char*)>(reinterpret_cast<const void*>(&compat_cf_calendar_compose), Varargs::kWords, 0));
    resolver.register_host_library_symbol(cf, "_CFCalendarDecomposeAbsoluteTime",
        x86::host_varargs<uint8_t (*)(void*, double, const char*)>(reinterpret_cast<const void*>(&compat_cf_calendar_decompose), Varargs::kWords, 0));
#endif

    register_cf_type_id(objc::lookup_class("NSDate"), kTypeIdDate);
    register_cf_type_id(objc::lookup_class("NSURL"), kTypeIdUrl);
    register_cf_type_id(objc::lookup_class("NSBundle"), kTypeIdBundle);
    register_cf_type_id(objc::lookup_class("NSNull"), kTypeIdNull);
    register_cf_type_id(g_http_message, kTypeIdHttpMessage);
    reg(cf, "_CFDateGetTypeID", +[]() -> uint64_t { return kTypeIdDate; });
    reg(cf, "_CFURLGetTypeID", +[]() -> uint64_t { return kTypeIdUrl; });
    reg(cf, "_CFBundleGetTypeID", +[]() -> uint64_t { return kTypeIdBundle; });
    reg(cf, "_CFNullGetTypeID", +[]() -> uint64_t { return kTypeIdNull; });
    static void* s_null = msg(objc::lookup_class("NSNull"), "null");
    resolver.register_host_library_symbol(cf, "_kCFNull", &s_null);
    static void* s_malloc_zone = nullptr;  // an allocator that is asked for nothing: the default one
    resolver.register_host_library_symbol(cf, "_kCFAllocatorMallocZone", &s_malloc_zone);

    // Names that stand for themselves: they are compared with each other and looked for by their end above.
    for (const char* name : {"_kCFGregorianCalendar", "_kCFNumberFormatterCurrencyCode", "_kCFNumberFormatterMaxFractionDigits",
                             "_kCFNumberFormatterMinFractionDigits", "_kCFNumberFormatterMinIntegerDigits",
                             "_kCFNumberFormatterUseGroupingSeparator", "_kCFDateFormatterTimeZone", "_kCFStreamPropertyAppendToFile",
                             "_kCFStreamSocketSecurityLevelNegotiatedSSL", "_kCFStreamPropertySSLSettings", "_kCFStreamSSLIsServer",
                             "_kCFStreamSSLLevel", "_kCFStreamSSLPeerName", "_kCFStreamSSLValidatesCertificateChain",
                             "_kCFStringTransformStripDiacritics", "_kCFStringTransformStripCombiningMarks",
                             "_kCFStreamPropertyFileCurrentOffset", "_kCFStreamPropertyHTTPResponseHeader", "_kCFStreamPropertyHTTPFinalURL",
                             "_kCFStreamPropertyHTTPFinalRequest", "_kCFStreamPropertyHTTPShouldAutoredirect",
                             "_kCFStreamPropertyHTTPAttemptPersistentConnection", "_kCFStreamPropertyHTTPProxy",
                             "_kCFStreamPropertyHTTPProxyHost", "_kCFStreamPropertyHTTPProxyPort", "_kCFStreamPropertyHTTPSProxyHost",
                             "_kCFStreamPropertyHTTPSProxyPort", "_kCFErrorDomainCFNetwork"}) {
        auto* const slot = new void*(cf_make_string(name + 1));
        resolver.register_host_library_symbol(cf, name, slot);
    }
    for (const auto& [name, text] : {std::pair{"_kCFHTTPVersion1_0", "HTTP/1.0"}, std::pair{"_kCFHTTPVersion1_1", "HTTP/1.1"},
                                     std::pair{"_kCFHTTPVersion2_0", "HTTP/2.0"}, std::pair{"_kCFBundleExecutableKey", "CFBundleExecutable"}}) {
        resolver.register_host_library_symbol(cf, name, new void*(cf_make_string(text)));
    }
    // the keys -[NSLocale objectForKey:] knows
    for (const auto& [name, key] : {std::pair{"_kCFLocaleCurrencyCode", "kCFLocaleCurrencyCodeKey"}, std::pair{"_kCFLocaleIdentifier", "kCFLocaleIdentifierKey"}}) {
        resolver.register_host_library_symbol(cf, name, new void*(cf_make_string(key)));
    }
}

}  // namespace cf_more
}  // namespace

// CFCalendarComposeAbsoluteTime(calendar, &at, "yMdHms", year, month, ...) and its opposite, which is given places to put
// the numbers at. The letters: y year, M month, d day, H hour (0 - 23), h hour (0 - 11), m minute, s second, E day of the week.
extern "C" uint8_t compat_cf_calendar_compose_impl(void* calendar, double* at, const char* parts, const uint64_t* va) {
    if (!at || !parts) return 0;
    int64_t y = 1, mo = 1, d = 1, h = 0, mi = 0, s = 0;
    for (; *parts; ++parts, ++va) {
        const auto v = static_cast<int32_t>(*va);
        switch (*parts) {
            case 'y': y = v; break;
            case 'M': mo = v; break;
            case 'd': d = v; break;
            case 'H': case 'h': h = v; break;
            case 'm': mi = v; break;
            case 's': s = v; break;
            default: break;
        }
    }
    *at = cf_more::time_of(cf_more::zone_of(static_cast<cf_more::Calendar*>(calendar)), y, mo, d, h, mi, static_cast<double>(s));
    return 1;
}
extern "C" uint8_t compat_cf_calendar_decompose_impl(void* calendar, const char* parts, const uint64_t* va, double at) {
    if (!parts) return 0;
    const std::tm tm = cf_more::parts_of(cf_more::zone_of(static_cast<cf_more::Calendar*>(calendar)), at);
    for (; *parts; ++parts, ++va) {
        int32_t v = 0;
        switch (*parts) {
            case 'G': v = 1; break;
            case 'y': v = tm.tm_year + 1900; break;
            case 'M': v = tm.tm_mon + 1; break;
            case 'd': v = tm.tm_mday; break;
            case 'H': v = tm.tm_hour; break;
            case 'h': v = tm.tm_hour % 12; break;
            case 'm': v = tm.tm_min; break;
            case 's': v = tm.tm_sec; break;
            case 'E': v = tm.tm_wday + 1; break;
            default: break;
        }
        if (auto* const out = reinterpret_cast<int32_t*>(*va)) *out = v;
    }
    return 1;
}
