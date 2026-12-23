// NSScanner, NSNumberFormatter, CATransaction and single methods of classes that live elsewhere (included by
// frameworks_foundation_more.inl, inside its namespace, after frameworks_pointer_tables.inl).

// NSScanner over UTF-8: numbers and fixed words from the front of a string, blanks and line ends before them left out.
struct ScannerObj : objc::ObjcObject {
    std::string text;
    size_t at = 0;

    size_t start() const {
        size_t i = at;
        while (i < text.size() && std::isspace(static_cast<unsigned char>(text[i]))) ++i;
        return i;
    }
    // Reads one number with `parse` (strtoll, strtod); the place stays where it was when there is none.
    template <class T, class Parse>
    bool number(T* out, Parse parse) {
        const char* from = text.c_str() + start();
        char* end = nullptr;
        const T v = parse(from, &end);
        if (end == from) return false;
        at = static_cast<size_t>(end - text.c_str());
        if (out) *out = v;
        return true;
    }
};

// NSNumberFormatter: whole and decimal numbers, with the thousands apart when asked (the decimal style does).
struct NumberFormatterObj : objc::ObjcObject {
    int64_t style = 0;  // 0 none, 1 decimal, 3 percent
    int64_t min_fraction = -1, max_fraction = -1;  // -1 = the style's own
    int64_t min_integer = 1;
    bool grouping = false;
};

std::string format_number(const NumberFormatterObj& f, double v, bool whole, int64_t as_int) {
    if (f.style == 3) v *= 100.0, whole = false;
    const int64_t most = f.max_fraction >= 0 ? f.max_fraction : f.style == 1 ? 3 : 0;
    const int64_t least = std::max<int64_t>(f.min_fraction, 0);
    char b[400];
    if (whole) std::snprintf(b, sizeof(b), "%lld", static_cast<long long>(as_int));
    else std::snprintf(b, sizeof(b), "%.*f", static_cast<int>(std::clamp<int64_t>(std::max(most, least), 0, 15)), v);
    std::string s = b;
    std::string fraction;
    if (const size_t dot = s.find('.'); dot != std::string::npos) {
        fraction = s.substr(dot + 1);
        s.resize(dot);
    }
    while (static_cast<int64_t>(fraction.size()) > least && !fraction.empty() && fraction.back() == '0') fraction.pop_back();
    while (static_cast<int64_t>(fraction.size()) < std::min<int64_t>(least, 15)) fraction += '0';
    const bool minus = !s.empty() && s[0] == '-';
    if (minus) s.erase(0, 1);
    while (static_cast<int64_t>(s.size()) < std::min<int64_t>(f.min_integer, 40)) s.insert(0, "0");
    if (f.grouping || f.style == 1) {
        for (size_t i = s.size(); i > 3; i -= 3) s.insert(i - 3, ",");
    }
    if (!fraction.empty()) s += "." + fraction;
    if (minus && s.find_first_not_of("0.,") != std::string::npos) s.insert(0, "-");
    return f.style == 3 ? s + "%" : s;
}

std::string format_number(const NumberFormatterObj& f, const void* number) {
    const double v = number_as_double(number);
    const int64_t i = number_as_int(number);
    return format_number(f, v, static_cast<double>(i) == v, i);
}

void register_small_classes() {
    using objc::IMP;
    using objc::ObjcClass;
    using objc::SEL;
    ObjcClass* const nsobj = objc::lookup_class("NSObject");
    const auto cls_for = [&](const char* name) {
        ObjcClass* c = objc::lookup_class(name);
        return c ? c : objc::register_class(name, nsobj);
    };
#define M(cls, sel, ...) objc::register_method(cls, sel, reinterpret_cast<IMP>(__VA_ARGS__))
#define CM(cls, sel, ...) objc::register_class_method(cls, sel, reinterpret_cast<IMP>(__VA_ARGS__))
#define AM(cls, sel, ...) add_method(cls, sel, reinterpret_cast<IMP>(__VA_ARGS__))

    // --- NSScanner --------------------------------------------------------------------------------------------------
    ObjcClass* const sc = cls_for("NSScanner");
    CM(sc, "alloc", +[](ObjcClass* c, SEL) -> void* { return objc::make_object<ScannerObj>(c); });
    for (const char* sel : {"scannerWithString:", "localizedScannerWithString:"}) {
        CM(sc, sel, +[](ObjcClass* c, SEL, void* str) -> void* {
            auto* s = objc::make_object<ScannerObj>(c);
            s->text = cf_string_utf8(str);
            return objc::autorelease_object(s);
        });
    }
    M(sc, "initWithString:", +[](ScannerObj* s, SEL, void* str) -> void* {
        if (s) s->text = cf_string_utf8(str);
        return s;
    });
    M(sc, "string", +[](ScannerObj* s, SEL) -> void* { return make_nsstring(s ? s->text : std::string()); });
    M(sc, "isAtEnd", +[](ScannerObj* s, SEL) -> bool { return !s || s->start() >= s->text.size(); });
    const auto whole = [](const char* from, char** end) { return static_cast<int64_t>(std::strtoll(from, end, 10)); };
    static const auto s_whole = whole;
    M(sc, "scanLongLong:", +[](ScannerObj* s, SEL, int64_t* out) -> bool { return s && s->number(out, s_whole); });
    M(sc, "scanInteger:", +[](ScannerObj* s, SEL, int64_t* out) -> bool { return s && s->number(out, s_whole); });
    M(sc, "scanInt:", +[](ScannerObj* s, SEL, int32_t* out) -> bool {
        int64_t v = 0;
        if (!s || !s->number(&v, s_whole)) return false;
        if (out) *out = static_cast<int32_t>(std::clamp<int64_t>(v, INT32_MIN, INT32_MAX));
        return true;
    });
    M(sc, "scanHexInt:", +[](ScannerObj* s, SEL, uint32_t* out) -> bool {
        uint64_t v = 0;
        if (!s || !s->number(&v, [](const char* from, char** end) { return static_cast<uint64_t>(std::strtoull(from, end, 16)); })) return false;
        if (out) *out = static_cast<uint32_t>(std::min<uint64_t>(v, UINT32_MAX));
        return true;
    });
    M(sc, "scanDouble:", +[](ScannerObj* s, SEL, double* out) -> bool {
        return s && s->number(out, [](const char* from, char** end) { return std::strtod(from, end); });
    });
    M(sc, "scanString:intoString:", +[](ScannerObj* s, SEL, void* word, void** out) -> bool {
        const std::string w = cf_string_utf8(word);
        if (!s || w.empty()) return false;
        const size_t i = s->start();
        if (s->text.compare(i, w.size(), w) != 0) return false;
        s->at = i + w.size();
        if (out) *out = make_nsstring(w);
        return true;
    });

    // --- NSNumberFormatter ------------------------------------------------------------------------------------------
    ObjcClass* const nf = cls_for("NSNumberFormatter");
    CM(nf, "alloc", +[](ObjcClass* c, SEL) -> void* { return objc::make_object<NumberFormatterObj>(c); });
    CM(nf, "localizedStringFromNumber:numberStyle:", +[](ObjcClass*, SEL, void* number, int64_t style) -> void* {
        NumberFormatterObj f;
        f.style = style;
        return number ? make_nsstring(format_number(f, number)) : nullptr;
    });
    M(nf, "init", +[](NumberFormatterObj* f, SEL) -> void* { return f; });
    M(nf, "stringFromNumber:", +[](NumberFormatterObj* f, SEL, void* number) -> void* {
        return f && number ? make_nsstring(format_number(*f, number)) : nullptr;
    });
    M(nf, "numberStyle", +[](NumberFormatterObj* f, SEL) -> int64_t { return f ? f->style : 0; });
    M(nf, "setNumberStyle:", +[](NumberFormatterObj* f, SEL, int64_t v) { if (f) f->style = v; });
    M(nf, "setMinimumFractionDigits:", +[](NumberFormatterObj* f, SEL, int64_t v) { if (f) f->min_fraction = v; });
    M(nf, "setMaximumFractionDigits:", +[](NumberFormatterObj* f, SEL, int64_t v) { if (f) f->max_fraction = v; });
    M(nf, "setMinimumIntegerDigits:", +[](NumberFormatterObj* f, SEL, int64_t v) { if (f) f->min_integer = v; });
    M(nf, "setUsesGroupingSeparator:", +[](NumberFormatterObj* f, SEL, bool v) { if (f) f->grouping = v; });
    M(nf, "setLocale:", +[](void*, SEL, void*) {});

    // --- CATransaction: layers here change at once, there is nothing to group or to animate -------------------------------
    ObjcClass* const ca = cls_for("CATransaction");
    for (const char* sel : {"begin", "commit", "flush", "lock", "unlock"}) CM(ca, sel, +[](ObjcClass*, SEL) {});
    CM(ca, "setDisableActions:", +[](ObjcClass*, SEL, bool) {});
    CM(ca, "disableActions", +[](ObjcClass*, SEL) -> bool { return true; });
    CM(ca, "setAnimationDuration:", +[](ObjcClass*, SEL, double) {});
    CM(ca, "animationDuration", +[](ObjcClass*, SEL) -> double { return 0.0; });
    CM(ca, "setValue:forKey:", +[](ObjcClass*, SEL, void*, void*) {});

    // --- Single methods -----------------------------------------------------------------------------------------------
    // The errors an error came from: one under NSUnderlyingError, several under the other key.
    AM(g_cls_nserror, "underlyingErrors", +[](void* self, SEL) -> void* {
        CFArrayObj* r = new_owning_array();
        void* info = fw_msg(self, "userInfo");
        if (info && cf_kind_of(info) == CfKind::kDictionary) {
            const auto& kv = static_cast<CFDictObj*>(info)->kv;
            if (const auto it = kv.find("NSUnderlyingError"); it != kv.end()) arr_insert(r, r->items.size(), it->second);
            if (const auto it = kv.find("NSMultipleUnderlyingErrorsKey"); it != kv.end()) {
                for (void* e : objects_of(it->second)) arr_insert(r, r->items.size(), e);
            }
        }
        return objc::autorelease_object(r);
    });
    const auto replace_bytes = +[](CFDataObj* self, SEL, NsRange range, const void* bytes, size_t len) {
        if (!self) return;
        std::vector<uint8_t>& to = self->bytes;
        const size_t from = std::min<size_t>(range.location, to.size());
        const size_t gone = std::min<size_t>(range.length, to.size() - from);
        // The new bytes may lie in this very data.
        const auto* p = static_cast<const uint8_t*>(bytes);
        const std::vector<uint8_t> in(p ? p : nullptr, p ? p + len : nullptr);
        to.erase(to.begin() + static_cast<ptrdiff_t>(from), to.begin() + static_cast<ptrdiff_t>(from + gone));
        to.insert(to.begin() + static_cast<ptrdiff_t>(from), in.begin(), in.end());
    };
    AM(g_cls_nsmutable_data, "replaceBytesInRange:withBytes:length:", replace_bytes);
    AM(g_cls_nsmutable_data, "replaceBytesInRange:withBytes:", +[](CFDataObj* self, SEL, NsRange range, const void* bytes) {
        if (!self || !bytes || range.length == 0) return;
        if (self->bytes.size() < range.location + range.length) self->bytes.resize(range.location + range.length, 0);
        std::memmove(self->bytes.data() + range.location, bytes, range.length);
    });
    AM(g_cls_nsmutable_data, "resetBytesInRange:", +[](CFDataObj* self, SEL, NsRange range) {
        if (!self || range.length == 0) return;
        if (self->bytes.size() < range.location + range.length) self->bytes.resize(range.location + range.length, 0);
        std::memset(self->bytes.data() + range.location, 0, range.length);
    });
    AM(g_cls_nsurl, "removeAllCachedResourceValues", +[](void*, SEL) {});  // nothing is kept: every value is read when asked
    AM(g_cls_nsstring, "stringByAbbreviatingWithTildeInPath", +[](void* self, SEL) -> void* {
        std::string t = cf_string_utf8(self);
        const char* home = std::getenv("HOME");
        const std::string h = home ? home : "";
        if (h.size() > 1 && t.compare(0, h.size(), h) == 0 && (t.size() == h.size() || t[h.size()] == '/')) t = "~" + t.substr(h.size());
        return make_nsstring(t);
    });
    // The one volume a program sees here.
    AM(g_cls_nsfilemanager, "mountedVolumeURLsIncludingResourceValuesForKeys:options:", +[](void*, SEL, void*, uint64_t) -> void* {
        CFArrayObj* r = new_owning_array();
        void* root = fw_msg(static_cast<void*>(g_cls_nsurl), "fileURLWithPath:", make_nsstring("/"));
        if (root) arr_insert(r, 0, root);
        return objc::autorelease_object(r);
    });
#undef AM
#undef CM
#undef M
}
