// Part of frameworks_core.cpp (included there behind the other parts).
//
// What Swift's standard library asks of the runtime's strings, arrays, dictionaries and sets when a program hands it one:
// String, Array, Dictionary and Set keep the object they were made from and read it through these methods. Most are plain
// Foundation that no game has asked for, some are private agreements between the library and Foundation (the names with an
// underscore). They are given to programs with Swift's libraries only (objc::raw_class_identity): a game that asks with
// -respondsToSelector: gets the answer it always got.
namespace {

// The characters of `s` from `range` on as `encoding` (NSStringEncoding), at most `room` bytes, whole characters only.
// Without `out` they are only counted. `*rest`: where the text goes on. False: no such encoding, or nothing was turned.
bool string_bytes(const void* s, uint8_t* out, uint64_t room, uint64_t* used, uint64_t encoding, ItemRange range, ItemRange* rest) {
    enum : uint64_t { kAscii = 1, kUtf8 = 4, kLatin1 = 5, kUtf16 = 10, kUtf16Little = 0x94000100 };
    std::u16string made;
    const std::u16string_view text = string_units(s, made);
    const size_t begin = std::min<size_t>(range.location, text.size());
    const size_t end = begin + std::min<size_t>(range.length, text.size() - begin);
    const uint64_t limit = out ? room : UINT64_MAX;
    size_t i = begin;
    uint64_t n = 0;
    if (encoding != kAscii && encoding != kUtf8 && encoding != kLatin1 && encoding != kUtf16 && encoding != kUtf16Little) return false;
    while (i < end) {
        const bool pair = (text[i] & 0xFC00) == 0xD800 && i + 1 < end && (text[i + 1] & 0xFC00) == 0xDC00;
        const char32_t c = pair ? 0x10000 + ((char32_t(text[i]) - 0xD800) << 10) + (char32_t(text[i + 1]) - 0xDC00) : char32_t(text[i]);
        uint8_t b[4];
        unsigned size;
        if (encoding == kUtf16 || encoding == kUtf16Little) {
            size = pair ? 4 : 2;
            std::memcpy(b, &text[i], size);
        } else if (encoding != kUtf8) {
            if (c >= (encoding == kAscii ? 0x80u : 0x100u)) break;  // has none in this encoding
            b[0] = static_cast<uint8_t>(c);
            size = 1;
        } else if (c < 0x80) {
            b[0] = static_cast<uint8_t>(c);
            size = 1;
        } else {
            if ((c & 0xFFFFF800) == 0xD800) break;  // half a pair
            size = c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
            for (unsigned k = size; k-- > 1;) b[k] = static_cast<uint8_t>(0x80 | ((c >> (6 * (size - 1 - k))) & 0x3F));
            b[0] = static_cast<uint8_t>((0xF00 >> size) | (c >> (6 * (size - 1))));
        }
        if (n + size > limit) break;
        if (out) std::memcpy(out + n, b, size);
        n += size;
        i += pair ? 2 : 1;
    }
    if (used) *used = n;
    if (rest) *rest = ItemRange{i, end - i};
    return i > begin || begin == end;
}

// "{\n    key = value;\n}" and "{(\n    object\n)}", as Foundation prints them; what is within is moved in by four.
std::string moved_in(const std::string& text) {
    std::string out;
    for (char c : text) {
        out += c;
        if (c == '\n') out += "    ";
    }
    return out;
}
std::string describe_dictionary(const CFDictObj* d) {
    std::map<std::string, std::string> lines;  // in one order for one contents
    for (const auto& [k, v] : d->kv) {
        void* const key = key_object(d->kv, k);
        lines[ns_describe(key) + '\n' + k] = "    " + moved_in(ns_describe(key)) + " = " + moved_in(ns_describe(v)) + ";\n";
        if (key_is_made(key)) release_any(key);
    }
    std::string out = "{\n";
    for (const auto& [k, line] : lines) out += line;
    return out + "}";
}
}  // namespace

void register_swift_containers(loader::SymbolResolver& resolver) {
    using objc::ObjcClass;
    using objc::ObjcObject;
    using objc::SEL;
#define M(cls, sel, ...) MLR_CONTAINER_METHOD(cls, sel, __VA_ARGS__)
    ObjcClass* const nsobj = objc::lookup_class("NSObject");
    ObjcClass* const s = g_cls_nsstring;
    ObjcClass* const a = g_cls_nsarray;
    ObjcClass* const d = g_cls_nsdict;
    ObjcClass* const set = set_class(false);

    // --- Copies: an object that never changes is its own ---------------------------------------------------------------
    M(s, "copyWithZone:", +[](void* self, SEL, void*) -> void* {
        return instance_of(self, g_cls_nsmutablestring) ? make_nsstring(cf_string_utf8(self)) : retain_any(self);
    });
    M(s, "mutableCopyWithZone:", +[](void* self, SEL, void*) -> void* { return fw_msg(self, "mutableCopy"); });
    // One that does not hold its items (made by the runtime) is copied: the copy does.
    M(a, "copyWithZone:", +[](CFArrayObj* self, SEL, void*) -> void* {
        return self->owns_values && !instance_of(self, g_cls_nsmutable_array) ? retain_any(self) : fw_msg(self, "copy");
    });
    M(a, "mutableCopyWithZone:", +[](CFArrayObj* self, SEL, void*) -> void* { return fw_msg(self, "mutableCopy"); });
    M(d, "copyWithZone:", +[](CFDictObj* self, SEL, void*) -> void* {
        return self->owns_values && !instance_of(self, g_cls_nsmutable_dict) ? retain_any(self) : fw_msg(self, "copy");
    });
    M(d, "mutableCopyWithZone:", +[](CFDictObj* self, SEL, void*) -> void* { return fw_msg(self, "mutableCopy"); });
    M(g_cls_nsnumber, "copyWithZone:", +[](void* self, SEL, void*) -> void* { return retain_any(self); });
    M(g_cls_nsdata, "copyWithZone:", +[](CFDataObj* self, SEL, void*) -> void* {
        return instance_of(self, g_cls_nsmutable_data) ? fw_msg(self, "copy") : retain_any(self);
    });
    M(g_cls_nsdata, "mutableCopyWithZone:", +[](CFDataObj* self, SEL, void*) -> void* { return fw_msg(self, "mutableCopy"); });

    // --- NSString ------------------------------------------------------------------------------------------------------
    objc::register_method(nsobj, "isNSString__", reinterpret_cast<objc::IMP>(+[](void*, SEL) -> int8_t { return 0; }));
    M(s, "isNSString__", +[](void*, SEL) -> int8_t { return 1; });
    // The text where it lies, if it is ASCII and stays there as long as the string does.
    M(s, "_fastCStringContents:", +[](void* self, SEL, int8_t) -> const char* {
        if (is_foreign_string(static_cast<ObjcObject*>(self)) || instance_of(self, g_cls_nsmutablestring)) return nullptr;
        std::string made;
        const std::string_view text = cf_string_view(self, made);
        if (text.data() == made.data() || text.data()[text.size()] != 0) return nullptr;
        return std::all_of(text.begin(), text.end(), [](char c) { return c > 0; }) ? text.data() : nullptr;
    });
    M(s, "_fastCharacterContents", +[](void*, SEL) -> const char16_t* { return nullptr; });
    M(s, "getBytes:maxLength:usedLength:encoding:options:range:remainingRange:",
      +[](void* self, SEL, uint8_t* out, uint64_t room, uint64_t* used, uint64_t encoding, uint64_t, ItemRange range, ItemRange* rest) -> bool {
          return string_bytes(self, out, room, used, encoding, range, rest);
      });
    M(s, "compare:options:range:locale:", +[](void* self, SEL, void* other, uint64_t options, ItemRange range, void*) -> int64_t {
        if (!(options & 2)) return fw_msg<int64_t>(self, "compare:options:range:", other, options, range.location, range.length);
        std::u16string made;
        const std::u16string theirs = cf_string_utf16(other);
        const std::u16string_view mine = string_units(self, made);  // NSLiteralSearch: unit by unit
        const int order = mine.substr(std::min<size_t>(range.location, mine.size()), range.length).compare(theirs);
        return order < 0 ? -1 : order > 0;
    });
    // Asked of a class whether it can pack a short text into the pointer: none can here.
    objc::register_class_method(s, "newTaggedNSStringWithASCIIBytes_:length_:",
                                reinterpret_cast<objc::IMP>(+[](ObjcClass*, SEL, const void*, uint64_t) -> void* { return nullptr; }));
    // The hash of Swift's strings, as they answer it to -hash: the number -[NSString hash] gives for the same text.
    resolver.register_host_library_symbol("CoreFoundation", "_CFStringHashNSString", reinterpret_cast<void*>(+[](const void* text) -> uint64_t {
        std::string made;
        return std::hash<std::string_view>{}(cf_string_view(text, made));
    }));
    resolver.register_host_library_symbol("CoreFoundation", "_CFStringHashCString", reinterpret_cast<void*>(+[](const char* text, long n) -> uint64_t {
        return std::hash<std::string_view>{}(std::string_view(text, n > 0 ? static_cast<size_t>(n) : 0));
    }));

    // --- NSArray, NSDictionary, NSSet -------------------------------------------------------------------------------------
    M(a, "getObjects:range:", +[](CFArrayObj* self, SEL, void** out, ItemRange range) {
        for (uint64_t i = 0; out && i < range.length && range.location + i < self->items.size(); ++i) out[i] = self->items[range.location + i];
    });
    M(a, "isEqual:", +[](CFArrayObj* self, SEL, void* other) -> bool { return objects_equal(self, other); });
    M(a, "hash", +[](CFArrayObj* self, SEL) -> uint64_t { return self->items.size(); });
    // The keys come in the order a for-in loop gets them, and are the same objects.
    M(d, "getObjects:andKeys:count:", +[](CFDictObj* self, SEL, void** values, void** keys, uint64_t room) {
        const size_t n = std::min<size_t>(self->kv.size(), room);
        if (keys && n) {
            FastEnumState walk{};
            dict_fast_enum(self, nullptr, &walk, keys, n);
        }
        size_t i = 0;
        for (auto it = self->kv.begin(); values && i < n; ++it) values[i++] = it->second;
    });
    M(d, "isEqual:", +[](CFDictObj* self, SEL, void* other) -> bool { return objects_equal(self, other); });
    M(d, "hash", +[](CFDictObj* self, SEL) -> uint64_t { return self->kv.size(); });
    M(d, "description", +[](CFDictObj* self, SEL) -> void* { return objc::autorelease_made(make_nsstring(describe_dictionary(self))); });
    M(set, "getObjects:count:", +[](SetObj* self, SEL, void** out, uint64_t room) {
        uint64_t n = 0;
        for (void* o : objects_in_set(self)) {
            if (out && n < room) out[n++] = o;
        }
    });
    M(set, "getObjects:", +[](SetObj* self, SEL, void** out) {
        for (void* o : objects_in_set(self)) *out++ = o;
    });
    M(set, "description", +[](SetObj* self, SEL) -> void* {
        std::vector<std::string> lines;
        for (void* o : objects_in_set(self)) lines.push_back(moved_in(ns_describe(o)));
        std::sort(lines.begin(), lines.end());
        std::string out = "{(";
        for (size_t i = 0; i < lines.size(); ++i) out += (i ? ",\n    " : "\n    ") + lines[i];
        return objc::autorelease_made(make_nsstring(out + "\n)}"));
    });
#undef M
}
