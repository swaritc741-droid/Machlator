// Part of frameworks_core.cpp, after frameworks_app_extra.inl (BinaryPlist): NSPropertyListSerialization, both ways and
// in both formats macOS writes (XML 1.0 and binary "bplist00"), registered with the other extras; the dictionaries and
// arrays made from a file (part of the core's set) and a bundle's Info.plist.
//
// Found with The Witcher: Enhanced Edition (0.5.8 log): eON keeps the Windows registry, the game's settings with it, in
// one file of this kind, and nothing was ever written.
namespace {

constexpr uint64_t kPlistMutableContainers = 1, kPlistMutableLeaves = 2;
constexpr uint64_t kPlistXml = 100, kPlistBinary = 200;
constexpr int kPlistMaxDepth = 512;

// Makes the objects of a list: changeable ones where the caller asked for them. Everything is +1.
struct PlistObjects {
    bool containers = false, leaves = false;
    explicit PlistObjects(uint64_t options)
        : containers((options & (kPlistMutableContainers | kPlistMutableLeaves)) != 0), leaves((options & kPlistMutableLeaves) != 0) {}
    void* text(const std::string& s) const { return leaves ? make_string_of_class(g_cls_nsmutablestring, s) : make_nsstring(s); }
    void* data(const std::string& bytes) const {
        CFDataObj* d = new_data(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size());
        if (leaves && g_cls_nsmutable_data) d->isa = g_cls_nsmutable_data;
        return d;
    }
    CFArrayObj* array() const {
        return static_cast<CFArrayObj*>(make_owning_array(new_array(containers ? g_cls_nsmutable_array : g_cls_nsarray)));
    }
    CFDictObj* dict() const {
        return static_cast<CFDictObj*>(make_owning_dict(new_dict(containers ? g_cls_nsmutable_dict : g_cls_nsdict)));
    }
    static void* boolean(bool b) { return b ? g_cf_boolean_true_ptr : g_cf_boolean_false_ptr; }
    static void* real(double v) { return new_number(std::abs(v) < 9.2e18 ? static_cast<int64_t>(v) : 0, v, true); }
    static void* integer(int64_t v) { return new_number(v, static_cast<double>(v), false); }
    static void* date(double since_2001) {
        auto* d = static_cast<NSDateObj*>(objc::alloc_object(objc::lookup_class("NSDate"), sizeof(NSDateObj)));
        d->abs_time = since_2001;
        return d;
    }
};

// --- reading -----------------------------------------------------------------------------------------------------------
class XmlPlistReader {
public:
    XmlPlistReader(const std::string& text, const PlistObjects& make) : s_(text), make_(make) {}
    // The value (+1), or nullptr with the reason in `error`.
    void* read(std::string* error) {
        void* v = nullptr;
        Tag t;
        if (next_tag(t)) {
            if (t.name != "plist") {
                v = value(t, 0);
            } else if (t.empty || !next_tag(t)) {
                fail("no value in the list");
            } else {
                v = value(t, 0);
            }
        }
        if (!v) *error = (error_.empty() ? "unexpected end of file" : error_) + " around character " + std::to_string(p_);
        return v;
    }

private:
    struct Tag {
        std::string name;  // "/dict" for a closing one
        bool empty = false;  // <true/>
    };
    void fail(const std::string& why) {
        if (error_.empty()) error_ = why;
    }
    bool skip_past(const char* what) {
        const size_t e = s_.find(what, p_);
        if (e == std::string::npos) return false;
        p_ = e + std::strlen(what);
        return true;
    }
    // The next tag; only space, comments and the prologue may lie before it.
    bool next_tag(Tag& t) {
        for (;;) {
            while (p_ < s_.size() && std::strchr(" \t\r\n", s_[p_]) && s_[p_]) ++p_;
            if (p_ == 0 && s_.compare(0, 3, "\xEF\xBB\xBF") == 0) {
                p_ = 3;
                continue;
            }
            if (p_ >= s_.size()) return false;
            if (s_[p_] != '<') return fail("text where a tag belongs"), false;
            if (s_.compare(p_, 4, "<!--") == 0) {
                if (!skip_past("-->")) return false;
            } else if (s_.compare(p_, 2, "<?") == 0) {
                if (!skip_past("?>")) return false;
            } else if (s_.compare(p_, 2, "<!") == 0) {
                if (!skip_past(">")) return false;
            } else {
                break;
            }
        }
        const size_t e = s_.find('>', p_);
        if (e == std::string::npos) return false;
        std::string inside = s_.substr(p_ + 1, e - p_ - 1);
        p_ = e + 1;
        t.empty = !inside.empty() && inside.back() == '/';
        if (t.empty) inside.pop_back();
        t.name = inside.substr(0, inside.find_first_of(" \t\r\n"));  // attributes mean nothing here
        return true;
    }
    // Everything up to the closing tag of `name`.
    bool text_of(const Tag& t, std::string& out) {
        out.clear();
        if (t.empty) return true;
        while (p_ < s_.size()) {
            const char c = s_[p_];
            if (c == '&') {
                const size_t e = s_.find(';', p_);
                if (e == std::string::npos || e - p_ > 12) return fail("a lone &"), false;
                const std::string n = s_.substr(p_ + 1, e - p_ - 1);
                p_ = e + 1;
                if (n == "lt") out += '<';
                else if (n == "gt") out += '>';
                else if (n == "amp") out += '&';
                else if (n == "quot") out += '"';
                else if (n == "apos") out += '\'';
                else if (n.size() > 1 && n[0] == '#') {
                    const bool hex = n[1] == 'x';
                    append_utf32(out, static_cast<uint32_t>(std::strtoul(n.c_str() + (hex ? 2 : 1), nullptr, hex ? 16 : 10)));
                } else {
                    return fail("unknown entity &" + n + ";"), false;
                }
            } else if (c != '<') {
                out += c;
                ++p_;
            } else if (s_.compare(p_, 9, "<![CDATA[") == 0) {
                const size_t from = p_ + 9, e = s_.find("]]>", from);
                if (e == std::string::npos) return false;
                out.append(s_, from, e - from);
                p_ = e + 3;
            } else if (s_.compare(p_, 4, "<!--") == 0) {
                if (!skip_past("-->")) return false;
            } else {
                Tag end;
                if (!next_tag(end)) return false;
                return end.name == "/" + t.name ? true : (fail("<" + end.name + "> inside <" + t.name + ">"), false);
            }
        }
        return false;
    }
    void* value(const Tag& t, int depth) {
        if (depth > kPlistMaxDepth) return fail("too many nested containers"), nullptr;
        if (t.name == "dict") return dict(t, depth);
        if (t.name == "array") return array(t, depth);
        std::string text;
        if (!text_of(t, text)) return nullptr;
        if (t.name == "string") return make_.text(text);
        if (t.name == "true" || t.name == "false") return PlistObjects::boolean(t.name == "true");
        if (t.name == "data") return data(text);
        const char* from = text.c_str();
        char* end = nullptr;
        if (t.name == "integer") {
            const size_t first = text.find_first_not_of(" \t\r\n+-");
            const int base = first != std::string::npos && (text.compare(first, 2, "0x") == 0 || text.compare(first, 2, "0X") == 0) ? 16 : 10;
            errno = 0;
            long long v = std::strtoll(from, &end, base);
            if (errno == ERANGE) v = static_cast<long long>(std::strtoull(from, &end, base));
            return end != from ? PlistObjects::integer(v) : (fail("not an integer: " + text), nullptr);
        }
        if (t.name == "real") {
            const double v = std::strtod(from, &end);
            return end != from ? PlistObjects::real(v) : (fail("not a number: " + text), nullptr);
        }
        if (t.name == "date") {
            struct tm tm{};
            if (std::sscanf(from, "%d-%d-%dT%d:%d:%d", &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &tm.tm_hour, &tm.tm_min, &tm.tm_sec) != 6) {
                return fail("not a date: " + text), nullptr;
            }
            tm.tm_year -= 1900;
            tm.tm_mon -= 1;
            return PlistObjects::date(static_cast<double>(::timegm(&tm)) - kReferenceDateUnix);
        }
        return fail("unknown tag <" + t.name + ">"), nullptr;
    }
    void* data(const std::string& text) {
        std::string out;
        uint32_t bits = 0;
        int have = 0;
        for (const char c : text) {
            const int v = c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 : c >= '0' && c <= '9' ? c - '0' + 52
                        : c == '+' ? 62 : c == '/' ? 63 : -1;
            if (v < 0) {
                if (c == '=' || c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
                return fail("data that is not base64"), nullptr;
            }
            bits = bits << 6 | static_cast<uint32_t>(v);
            if ((have += 6) >= 8) out += static_cast<char>(bits >> (have -= 8) & 0xFF);
        }
        return make_.data(out);
    }
    void* array(const Tag& t, int depth) {
        CFArrayObj* a = make_.array();
        if (t.empty) return a;
        for (Tag item; next_tag(item);) {
            if (item.name == "/array") return a;
            void* v = value(item, depth + 1);
            if (!v) break;
            a->items.push_back(v);  // its +1 is the array's
        }
        objc::release_object(a);
        return nullptr;
    }
    void* dict(const Tag& t, int depth) {
        CFDictObj* d = make_.dict();
        if (t.empty) return d;
        for (Tag item; next_tag(item);) {
            if (item.name == "/dict") return d;
            std::string key;
            if (item.name != "key") fail("<" + item.name + "> where a key belongs");
            if (item.name != "key" || !text_of(item, key) || !next_tag(item)) break;
            void* v = value(item, depth + 1);
            if (!v) break;
            void*& slot = d->kv[key];
            release_any(slot);  // the last of equal keys stays
            slot = v;
        }
        objc::release_object(d);
        return nullptr;
    }

    const std::string& s_;
    const PlistObjects& make_;
    size_t p_ = 0;
    std::string error_;
};

// Object `i` of a binary list (+1); nullptr: damaged, or a kind no property list has (a keyed archive's reference).
void* binary_plist_value(const BinaryPlist& b, uint64_t i, const PlistObjects& make, int depth, size_t& budget) {
    // The same object may be used many times over: a small file must not become endless.
    if (depth > kPlistMaxDepth || budget == 0) return nullptr;
    --budget;
    switch (b.kind(i)) {
        case BinaryPlist::kBool: return PlistObjects::boolean(b.boolean(i));
        case BinaryPlist::kInteger: return PlistObjects::integer(b.integer(i));
        case BinaryPlist::kReal: return PlistObjects::real(b.real(i));
        case BinaryPlist::kDate: return PlistObjects::date(b.real(i));
        case BinaryPlist::kData: return make.data(b.data(i));
        case BinaryPlist::kText: return make.text(b.text(i));
        case BinaryPlist::kArray: {
            CFArrayObj* a = make.array();
            for (const uint64_t item : b.array(i)) {
                void* v = binary_plist_value(b, item, make, depth + 1, budget);
                if (!v) return objc::release_object(a), nullptr;
                a->items.push_back(v);
            }
            return a;
        }
        case BinaryPlist::kDict: {
            CFDictObj* d = make.dict();
            for (const auto& [k, item] : b.entries(i)) {
                void* v = b.kind(k) == BinaryPlist::kText ? binary_plist_value(b, item, make, depth + 1, budget) : nullptr;
                if (!v) return objc::release_object(d), nullptr;
                void*& slot = d->kv[b.text(k)];
                release_any(slot);
                slot = v;
            }
            return d;
        }
        default: return nullptr;
    }
}

// The whole list in `bytes`, XML or binary (+1); nullptr with the reason in `why`.
void* read_property_list(const std::string& bytes, const PlistObjects& make, std::string* why) {
    if (bytes.compare(0, 6, "bplist") != 0) return XmlPlistReader(bytes, make).read(why);
    const BinaryPlist b(bytes);
    size_t budget = 16 * 1024 * 1024;
    void* const v = b.ok() ? binary_plist_value(b, b.top(), make, 0, budget) : nullptr;
    if (!v) *why = "a damaged binary list";
    return v;
}

// --- files -------------------------------------------------------------------------------------------------------------
bool read_location(const void* where, std::vector<uint8_t>* out, void** error);  // frameworks_foundation_more.inl

// The property list in the file or at the URL `where` when its top is a `kind` (+1), otherwise nullptr: +[NSDictionary
// dictionaryWithContentsOfFile:] and the methods like it. Up to 0.5.77 that one gave the top-level strings alone and the
// others were not there: NxNative marks a game it has prepared with <true/> in an Info.plist and did not find the mark.
//
// SystemVersion.plist: No Man's Sky 4.70 crashed without it. PlayFab Party reads /System/Library/CoreServices/
// SystemVersion.plist for "ProductVersion" and builds a std::string from [[dictionary objectForKey:@"ProductVersion"]
// UTF8String] with no nil check: a strlen(NULL) in Party's event tracer ~16 s into the game (mac-experiment/recon/
// 03-boot-log.md, standalone: the framework was linked, so the offline-Party dlsym stub could not answer it). Every Mac
// has that file and the runtime has no /System, so the standard contents - the version the rest of the runtime reports
// (kern.osproductversion "15.5", kern.osversion "24F74", -[NSProcessInfo operatingSystemVersion]) - are answered for it
// when the disk has no copy. The text is darwin::system_version_plist(); remap_darwin_path also serves it as a file.
void* property_list_at(const void* where, CfKind kind, bool changeable, void** error) {
    if (error) *error = nullptr;
    const std::string path = where ? host_path(where) : std::string();
    if (path.empty()) return nullptr;
    const char* const what = kind == CfKind::kArray ? "NSArray" : "NSDictionary";
    std::vector<uint8_t> read;
    const bool found = read_location(where, &read, error);
    std::string bytes(read.begin(), read.end());
    bool synthetic = false;
    if (bytes.empty() && path == "/System/Library/CoreServices/SystemVersion.plist") {
        bytes = darwin::system_version_plist();
        synthetic = true;
        if (error) *error = nullptr;
    }
    if (!found && !synthetic) {
        MLR_LOGW(kTag, "%s with the contents of '%s': not readable, nil", what, path.c_str());
        return nullptr;
    }
    std::string why;
    void* v = read_property_list(bytes, PlistObjects(changeable ? kPlistMutableContainers : 0), &why);
    if (v && cf_kind_of(v) != kind) {
        why = std::string("its top is ") + objc_class_name(v);
        release_any(v);
        v = nullptr;
    }
    if (!v) {
        MLR_LOGW(kTag, "%s with the contents of '%s': %zu bytes, nil: %s", what, path.c_str(), bytes.size(), why.c_str());
        set_cocoa_error(error, 3840, "The data couldn\xE2\x80\x99t be read because it isn\xE2\x80\x99t in the correct format. " + why);
        return nullptr;
    }
    MLR_LOGI(kTag, "%s with the contents of '%s': %zu value(s)%s", what, path.c_str(),
             kind == CfKind::kArray ? static_cast<CFArrayObj*>(v)->items.size() : static_cast<CFDictObj*>(v)->kv.size(),
             synthetic ? " (the standard macOS SystemVersion.plist; the runtime has no /System)" : "");
    return v;
}
// +dictionaryWithContents..., +arrayWithContents...
void* list_with_contents(const objc::ObjcClass* cls, const void* where, CfKind kind, void** error) {
    const bool changeable = class_is_kind(cls, kind == CfKind::kArray ? g_cls_nsmutable_array : g_cls_nsmutable_dict);
    void* const v = property_list_at(where, kind, changeable, error);
    return v ? objc::autorelease_made(static_cast<objc::ObjcObject*>(v)) : nullptr;
}
// -initWithContents...: the values go into the allocated object, which may be of a class of the game's own.
void* init_dict_with_contents(CFDictObj* self, const void* where, void** error) {
    if (!self) return nullptr;
    void* const made = property_list_at(where, CfKind::kDictionary, class_is_kind(self->isa, g_cls_nsmutable_dict), error);
    if (!made) return release_any(self), nullptr;
    make_owning_dict(nsdict_init(self, nullptr));
    for (const auto& [k, v] : static_cast<CFDictObj*>(made)->kv) dict_put(self, k, v);
    release_any(made);
    return self;
}
void* init_array_with_contents(CFArrayObj* self, const void* where, void** error) {
    if (!self) return nullptr;
    void* const made = property_list_at(where, CfKind::kArray, class_is_kind(self->isa, g_cls_nsmutable_array), error);
    if (!made) return release_any(self), nullptr;
    make_owning_array(nsarr_init(self, nullptr));
    for (void* v : static_cast<CFArrayObj*>(made)->items) arr_insert(self, self->items.size(), v);
    release_any(made);
    return self;
}
// Part of the core's own set (register_framework_shims): games without the extras ask for them too.
void register_property_list_files() {
    using objc::IMP;
    using objc::ObjcClass;
    using objc::SEL;
    for (const char* sel : {"dictionaryWithContentsOfFile:", "dictionaryWithContentsOfURL:"}) {
        objc::register_class_method(g_cls_nsdict, sel, ::machlator::x86::host_fn(+[](ObjcClass* c, SEL, void* where) -> void* {
            return list_with_contents(c, where, CfKind::kDictionary, nullptr);
        }));
    }
    objc::register_class_method(g_cls_nsdict, "dictionaryWithContentsOfURL:error:",
        ::machlator::x86::host_fn(+[](ObjcClass* c, SEL, void* where, void** error) -> void* {
            return list_with_contents(c, where, CfKind::kDictionary, error);
        }));
    for (const char* sel : {"arrayWithContentsOfFile:", "arrayWithContentsOfURL:"}) {
        objc::register_class_method(g_cls_nsarray, sel, ::machlator::x86::host_fn(+[](ObjcClass* c, SEL, void* where) -> void* {
            return list_with_contents(c, where, CfKind::kArray, nullptr);
        }));
    }
    objc::register_class_method(g_cls_nsarray, "arrayWithContentsOfURL:error:",
        ::machlator::x86::host_fn(+[](ObjcClass* c, SEL, void* where, void** error) -> void* {
            return list_with_contents(c, where, CfKind::kArray, error);
        }));
    for (const char* sel : {"initWithContentsOfFile:", "initWithContentsOfURL:"}) {
        objc::register_method(g_cls_nsdict, sel, ::machlator::x86::host_fn(+[](CFDictObj* self, SEL, void* where) -> void* {
            return init_dict_with_contents(self, where, nullptr);
        }));
        objc::register_method(g_cls_nsarray, sel, ::machlator::x86::host_fn(+[](CFArrayObj* self, SEL, void* where) -> void* {
            return init_array_with_contents(self, where, nullptr);
        }));
    }
    objc::register_method(g_cls_nsdict, "initWithContentsOfURL:error:",
        ::machlator::x86::host_fn(+[](CFDictObj* self, SEL, void* where, void** error) -> void* {
            return init_dict_with_contents(self, where, error);
        }));
    objc::register_method(g_cls_nsarray, "initWithContentsOfURL:error:",
        ::machlator::x86::host_fn(+[](CFArrayObj* self, SEL, void* where, void** error) -> void* {
            return init_array_with_contents(self, where, error);
        }));
}
}  // namespace
void* cf_info_dictionary(const std::string& bytes) {
    const PlistObjects make(0);
    std::string why;
    void* const v = bytes.empty() ? nullptr : read_property_list(bytes, make, &why);
    if (v && cf_kind_of(v) == CfKind::kDictionary) return v;
    release_any(v);
    CFDictObj* d = make.dict();
    for (const auto& [k, text] : plist_top_strings(bytes)) d->kv[k] = make_nsstring(text);
    if (!bytes.empty()) {
        MLR_LOGW(kTag, "Info.plist: not a dictionary that can be read whole (%s): its %zu strings alone", why.c_str(), d->kv.size());
    }
    return d;
}
std::string info_plist_string(const std::string& bytes, const std::string& key) {
    const auto strings = plist_top_strings(bytes);
    const auto it = strings.find(key);
    return it != strings.end() ? it->second : std::string();
}
std::string cf_info_string(const void* info, const std::string& key) {
    const auto& kv = static_cast<const CFDictObj*>(info)->kv;
    const auto it = kv.find(key);
    return it != kv.end() && cf_is_string(it->second) ? cf_string_utf8(it->second) : std::string();
}
namespace {

// --- writing -----------------------------------------------------------------------------------------------------------
// Calls `w` for the value's kind; false with `why`: no property list can hold it.
template <class Writer>
bool plist_visit(const void* v, Writer& w, int depth, std::string& why) {
    if (depth > kPlistMaxDepth) return why = "too many nested containers", false;
    switch (cf_kind_of(v)) {
        case CfKind::kString: return w.text(cf_string_utf8(v)), true;
        case CfKind::kBoolean: return w.boolean(v == g_cf_boolean_true_ptr), true;
        case CfKind::kNumber: {
            CfNumberValue n;
            if (!cf_number_value(v, &n)) return why = "an unreadable number", false;
            if (n.is_float) w.real(n.f);
            else w.integer(n.i, n.is_unsigned);
            return true;
        }
        case CfKind::kData: {
            const Readable<CFDataObj> d(v);
            const auto& bytes = d->bytes;
            return w.data(bytes.data(), bytes.size()), true;
        }
        case CfKind::kArray: {
            const Readable<CFArrayObj> a(v);
            const auto& items = a->items;
            const auto mark = w.begin_array(items.size(), depth);
            for (const void* item : items) {
                w.item(mark, depth);
                if (!plist_visit(item, w, depth + 1, why)) return false;
            }
            return w.end_array(mark, depth), true;
        }
        case CfKind::kDictionary: {
            const Readable<CFDictObj> d(v);
            const auto& kv = d->kv;
            const std::map<std::string, void*> sorted(kv.begin(), kv.end());
            const auto mark = w.begin_dict(sorted.size(), depth);
            for (const auto& [key, item] : sorted) {
                if (!cf_key_is_string(key)) return why = "a key that is not a string", false;
                w.key(mark, key, depth);
                if (!plist_visit(item, w, depth + 1, why)) return false;
            }
            return w.end_dict(mark, depth), true;
        }
        default: break;
    }
    static objc::ObjcClass* const s_date = objc::lookup_class("NSDate");
    if (v && s_date && static_cast<const objc::ObjcObject*>(v)->isa == s_date) {
        return w.date(static_cast<const NSDateObj*>(v)->abs_time), true;
    }
    why = std::string("an object of class ") + (v ? objc_class_name(v) : "nil");
    return false;
}

struct XmlPlistWriter {
    std::string out =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\">\n";
    void indent(int levels) { out.append(static_cast<size_t>(levels), '\t'); }
    void escaped(const std::string& s) {
        for (const char c : s) {
            if (c == '<') out += "&lt;";
            else if (c == '>') out += "&gt;";
            else if (c == '&') out += "&amp;";
            else out += c;
        }
    }
    void line(const char* tag, const std::string& s) { out.append("<").append(tag).append(">").append(s).append("</").append(tag).append(">\n"); }
    void text(const std::string& s) {
        out += "<string>";
        escaped(s);
        out += "</string>\n";
    }
    void boolean(bool b) { out += b ? "<true/>\n" : "<false/>\n"; }
    void integer(int64_t v, bool is_unsigned) {
        line("integer", is_unsigned ? std::to_string(static_cast<uint64_t>(v)) : std::to_string(v));
    }
    void real(double v) {
        char b[40];
        for (int digits = 15; digits <= 17; ++digits) {  // the shortest text that reads back as the same number
            std::snprintf(b, sizeof(b), "%.*g", digits, v);
            if (std::strtod(b, nullptr) == v) break;
        }
        line("real", b);
    }
    void date(double since_2001) {
        const auto t = static_cast<time_t>(std::floor(since_2001 + kReferenceDateUnix));
        struct tm tm{};
        ::gmtime_r(&t, &tm);
        char b[64];
        std::snprintf(b, sizeof(b), "%04d-%02d-%02dT%02d:%02d:%02dZ", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
        line("date", b);
    }
    void data(const uint8_t* p, size_t n) {
        static constexpr char kDigits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        out += "<data>\n";
        for (size_t i = 0; i < n; i += 3) {
            const uint32_t v = static_cast<uint32_t>(p[i]) << 16 | (i + 1 < n ? p[i + 1] << 8 : 0) | (i + 2 < n ? p[i + 2] : 0);
            out += kDigits[v >> 18 & 63];
            out += kDigits[v >> 12 & 63];
            out += i + 1 < n ? kDigits[v >> 6 & 63] : '=';
            out += i + 2 < n ? kDigits[v & 63] : '=';
            if (i % 57 == 54 || i + 3 >= n) out += '\n';
        }
        out += "</data>\n";
    }
    size_t begin_array(size_t n, int) { return out += n ? "<array>\n" : "<array/>\n", n; }
    void item(size_t, int depth) { indent(depth + 1); }
    void end_array(size_t n, int depth) {
        if (n) indent(depth), out += "</array>\n";
    }
    size_t begin_dict(size_t n, int) { return out += n ? "<dict>\n" : "<dict/>\n", n; }
    void key(size_t, const std::string& k, int depth) {
        indent(depth + 1);
        out += "<key>";
        escaped(k);
        out += "</key>\n";
        indent(depth + 1);
    }
    void end_dict(size_t n, int depth) {
        if (n) indent(depth), out += "</dict>\n";
    }
    std::string finish() { return std::move(out) + "</plist>\n"; }
};

// Objects are numbered as they come; a container's bytes are its numbers, whose width is known only at the end.
struct BinaryPlistWriter {
    struct Object {
        std::string bytes;             // a container: its head alone
        std::vector<uint64_t> keys, items;
    };
    std::vector<Object> objects;
    std::vector<size_t> open;  // the containers being filled
    std::unordered_map<std::string, uint64_t> texts;

    static void be(std::string& to, uint64_t v, size_t n) {
        for (size_t k = n; k-- > 0;) to += static_cast<char>(v >> (8 * k) & 0xFF);
    }
    static std::string int_bytes(uint64_t v, bool negative) {
        const int log2 = negative ? 3 : v <= 0xFF ? 0 : v <= 0xFFFF ? 1 : v <= 0xFFFFFFFF ? 2 : 3;
        std::string b(1, static_cast<char>(0x10 | log2));
        be(b, v, size_t{1} << log2);
        return b;
    }
    static std::string head(int type, size_t n) {
        std::string b(1, static_cast<char>(type << 4 | (n < 15 ? n : 15)));
        return n < 15 ? b : b + int_bytes(n, false);
    }
    uint64_t add(std::string bytes) {
        objects.push_back({std::move(bytes), {}, {}});
        return objects.size() - 1;
    }
    void put(uint64_t i) {  // into the container being filled
        if (!open.empty()) objects[open.back()].items.push_back(i);
    }
    uint64_t text_object(const std::string& s) {
        if (const auto it = texts.find(s); it != texts.end()) return it->second;
        std::string b;
        if (std::all_of(s.begin(), s.end(), [](char c) { return static_cast<unsigned char>(c) < 0x80; })) {
            b = head(5, s.size()) + s;
        } else {
            const std::u16string u = utf8_to_utf16(s);
            b = head(6, u.size());
            for (const char16_t c : u) be(b, c, 2);
        }
        return texts[s] = add(std::move(b));
    }
    void text(const std::string& s) { put(text_object(s)); }
    void boolean(bool b) { put(add(std::string(1, b ? '\x09' : '\x08'))); }
    void integer(int64_t v, bool is_unsigned) {
        if (is_unsigned && v < 0) {  // past the signed range: 16 bytes
            std::string b(1, '\x14');
            be(b, 0, 8);
            be(b, static_cast<uint64_t>(v), 8);
            return put(add(std::move(b)));
        }
        put(add(int_bytes(static_cast<uint64_t>(v), v < 0)));
    }
    void real_as(char marker, double v) {
        std::string b(1, marker);
        uint64_t bits;
        std::memcpy(&bits, &v, 8);
        be(b, bits, 8);
        put(add(std::move(b)));
    }
    void real(double v) { real_as('\x23', v); }
    void date(double v) { real_as('\x33', v); }
    void data(const uint8_t* p, size_t n) { put(add(head(4, n).append(reinterpret_cast<const char*>(p), n))); }
    size_t begin(int type, size_t n) {
        const uint64_t i = add(head(type, n));
        put(i);
        open.push_back(i);
        return i;
    }
    size_t begin_array(size_t n, int) { return begin(10, n); }
    void item(size_t, int) {}
    void end_array(size_t, int) { open.pop_back(); }
    size_t begin_dict(size_t n, int) { return begin(13, n); }
    void key(size_t mark, const std::string& k, int) {
        const uint64_t i = text_object(k);
        objects[mark].keys.push_back(i);
    }
    void end_dict(size_t, int) { open.pop_back(); }
    static size_t width(uint64_t v) { return v <= 0xFF ? 1 : v <= 0xFFFF ? 2 : v <= 0xFFFFFFFF ? 4 : 8; }
    std::string finish() {
        std::string out = "bplist00";
        const size_t ref = width(objects.size());
        std::vector<uint64_t> at;
        for (const Object& o : objects) {
            at.push_back(out.size());
            out += o.bytes;
            for (const uint64_t k : o.keys) be(out, k, ref);
            for (const uint64_t i : o.items) be(out, i, ref);
        }
        const uint64_t table = out.size();
        const size_t off = width(table);
        for (const uint64_t a : at) be(out, a, off);
        out.append(6, '\0');
        out += static_cast<char>(off);
        out += static_cast<char>(ref);
        be(out, objects.size(), 8);
        be(out, 0, 8);  // the top object
        be(out, table, 8);
        return out;
    }
};

void register_property_lists(loader::SymbolResolver& resolver) {
    using objc::IMP;
    using objc::ObjcClass;
    using objc::SEL;
#define CM(cls, sel, ...) objc::register_class_method(cls, sel, ::machlator::x86::host_fn(__VA_ARGS__))
    ObjcClass* c = objc::lookup_class("NSPropertyListSerialization");
    if (!c) c = objc::register_class("NSPropertyListSerialization", objc::lookup_class("NSObject"), sizeof(objc::ObjcObject));
    resolver.register_host_symbol("_OBJC_CLASS_$_NSPropertyListSerialization", c);
    resolver.register_host_symbol("_OBJC_METACLASS_$_NSPropertyListSerialization", c->isa);
    CM(c, "propertyListWithData:options:format:error:",MLR_READING_CONTAINERS(
       +[](ObjcClass*, SEL, CFDataObj* data, uint64_t options, uint64_t* format, void** error) -> void* {
        objc::vouch_unkept(data);
        if (error) *error = nullptr;
        const std::string bytes = data ? std::string(data->bytes.begin(), data->bytes.end()) : std::string();
        std::string why;
        if (void* v = read_property_list(bytes, PlistObjects(options), &why)) {
            if (format) *format = bytes.compare(0, 6, "bplist") == 0 ? kPlistBinary : kPlistXml;
            return objc::autorelease_object(static_cast<objc::ObjcObject*>(v));
        }
        MLR_LOGW(kTag, "NSPropertyListSerialization: %zu bytes are not a property list: %s", bytes.size(), why.c_str());
        set_cocoa_error(error, 3840, "The data couldn\xE2\x80\x99t be read because it isn\xE2\x80\x99t in the correct format. " + why);
        return nullptr;
    }));
    CM(c, "dataWithPropertyList:format:options:error:",
       +[](ObjcClass*, SEL, void* list, uint64_t format, uint64_t, void** error) -> void* {
        if (error) *error = nullptr;
        std::string out, why;
        bool ok = false;
        if (format == kPlistBinary) {
            BinaryPlistWriter w;
            ok = plist_visit(list, w, 0, why);
            if (ok) out = w.finish();
        } else if (format == kPlistXml) {
            XmlPlistWriter w;
            ok = plist_visit(list, w, 0, why);
            if (ok) out = w.finish();
        } else {
            why = "format " + std::to_string(format) + " cannot be written";  // the old text format: macOS refuses it too
        }
        if (ok) return objc::autorelease_object(new_data(reinterpret_cast<const uint8_t*>(out.data()), out.size()));
        MLR_LOGW(kTag, "NSPropertyListSerialization: not written: %s", why.c_str());
        set_cocoa_error(error, 3851, "Property list invalid for format: " + why);
        return nullptr;
    });
    CM(c, "propertyList:isValidForFormat:", +[](ObjcClass*, SEL, void* list, uint64_t format) -> bool {
        std::string why;
        BinaryPlistWriter w;
        return (format == kPlistXml || format == kPlistBinary) && plist_visit(list, w, 0, why);
    });
    // CFPropertyListCreateFromXMLData(allocator, data, mutability, errorString): CoreFoundation's older way to the same
    // reader; in spite of its name it takes a binary list too, as on macOS. The mutability values are the options above.
    // The caller releases the list and, when there is none, the reason in *errorString.
    resolver.register_host_library_symbol("CoreFoundation", "_CFPropertyListCreateFromXMLData",
        ::machlator::x86::host_fn(+[](void*, void* data, uint64_t options, void** error) -> void* {
        if (error) *error = nullptr;
        std::string bytes, why;
        if (data && cf_kind_of(data) == CfKind::kData) {
            const Readable<CFDataObj> d(data);
            const auto& b = d->bytes;
            bytes.assign(b.begin(), b.end());
        }
        void* const v = bytes.empty() ? nullptr : read_property_list(bytes, PlistObjects(options), &why);
        if (v) return v;
        if (bytes.empty()) why = "Cannot parse a NULL or zero-length data";
        MLR_LOGW(kTag, "CFPropertyListCreateFromXMLData: %zu bytes are not a property list: %s", bytes.size(), why.c_str());
        if (error) *error = make_nsstring(why);
        return nullptr;
    }));
#undef CM
}
}  // namespace
