// Part of frameworks_core.cpp (included there inside its anonymous namespace, behind the structures of the containers).
//
// The boundary to containers that are not ours. Everything in frameworks_core.cpp and its parts reads an NSArray as a
// CFArrayObj, an NSString as a CFStringObj and so on. A program may have classes of its own below NSArray, NSString,
// NSDictionary, NSSet, NSData, NSNumber or NSError that answer the cluster's primitive methods and keep nothing of ours:
// Swift's arrays, strings and dictionaries are such objects as soon as they are handed to Objective-C
// (objc::set_storage_class says how one is told).
//
// Such an object enters our code in two ways, and each has one gate:
//  - as the receiver of a method of ours that its class does not have (-firstObject of a Swift array). The look-up of the
//    method finds an adapter instead (container_method): it reads the object through its primitives into one of ours,
//    sends that the same message and drops it. A method that changes the receiver has its changes carried over.
//  - as an argument. A method whose parameter is typed as one of our structures gets a reader in front of it (also
//    container_method); a function that is handed a void* and asks for its kind reads it through Readable<T>.
// Strings need no reader: cf_string_utf8 and its kin know them (is_foreign_string).
//
// Without such a class in the program a Readable costs the test of one flag (objc::foreign_seen); with one, an object of our
// own passes it with one or two comparisons of its isa. It never meets an adapter.

struct SetObj;  // frameworks_foundation_more.inl
CFStringObj* make_nsstring(const std::string& s);
CFStringObj* make_string_of_class(const void* cls, const std::string& s);
CFNumberObj* new_number(int64_t i, double f, bool is_float);
bool instance_of(const void* obj, const objc::ObjcClass* cls);
bool plausible_object(const void* p);
void* make_owning_array(void* raw);
void* make_owning_dict(void* raw);
void* nsarr_cls_array(objc::ObjcClass* cls, objc::SEL);
void* nsdict_cls_dict(objc::ObjcClass* cls, objc::SEL);
void dict_put(CFDictObj* d, const std::string& k, void* v, void* key);
void* key_object(const DictStore& kv, const std::string& k);
bool key_is_made(const void* key);
void* make_error(void* domain, int64_t code, void* user_info);
bool is_set(const void* o);
bool game_equality(const void* o);
std::string object_key(const DictStore& kv, const void* key);
objc::ObjcClass* set_class(bool editable);
void* set_of_objects(const std::vector<void*>& objects, bool editable);  // +1
std::vector<void*> objects_in_set(const void* set);

template <typename R = void*, typename... A>
R ask(const void* obj, objc::SEL sel, A... args) {
    using Fn = R (*)(const void*, objc::SEL, A...);
    return reinterpret_cast<Fn>(&objc::mlr_objc_msgSend)(obj, sel, args...);
}
struct ItemRange {  // NSRange
    uint64_t location, length;
};
#define MLR_SEL(name)                                               \
    ([]() -> objc::SEL {                                            \
        static const objc::SEL s_sel = objc::register_selector(name); \
        return s_sel;                                               \
    }())

// --- Reading a foreign object through its primitives, in one call where its class offers that ------------------------------
std::string foreign_string(const void* s) {
    if (objc::has_own_method(s, "_fastUTF8StringContents:utf8Length:")) {  // Swift's strings: UTF-8, and they say where
        uint64_t n = 0;
        const char* const at = ask<const char*>(s, MLR_SEL("_fastUTF8StringContents:utf8Length:"), int8_t{0}, &n);
        if (at) return std::string(at, n);
    }
    std::u16string units(ask<uint64_t>(s, MLR_SEL("length")), u'\0');
    if (!units.empty() && objc::has_own_method(s, "getCharacters:range:")) {
        ask<void>(s, MLR_SEL("getCharacters:range:"), units.data(), ItemRange{0, units.size()});
    } else {
        for (uint64_t i = 0; i < units.size(); ++i) units[i] = ask<uint16_t>(s, MLR_SEL("characterAtIndex:"), i);
    }
    return utf16_to_utf8(units.data(), units.size());
}
CFArrayObj* copy_foreign_array(const void* from, bool editable) {
    auto* a = static_cast<CFArrayObj*>(nsarr_cls_array(editable ? g_cls_nsmutable_array : g_cls_nsarray, nullptr));
    a->items.resize(ask<uint64_t>(from, MLR_SEL("count")));
    if (!a->items.empty() && objc::has_own_method(from, "getObjects:range:")) {
        ask<void>(from, MLR_SEL("getObjects:range:"), a->items.data(), ItemRange{0, a->items.size()});
    } else {
        for (uint64_t i = 0; i < a->items.size(); ++i) a->items[i] = ask(from, MLR_SEL("objectAtIndex:"), i);
    }
    make_owning_array(a);
    return a;
}
CFDictObj* copy_foreign_dictionary(const void* from, bool editable) {
    auto* d = static_cast<CFDictObj*>(nsdict_cls_dict(editable ? g_cls_nsmutable_dict : g_cls_nsdict, nullptr));
    make_owning_dict(d);
    const uint64_t n = ask<uint64_t>(from, MLR_SEL("count"));
    std::vector<void*> keys(n), values(n);
    if (n != 0 && objc::has_own_method(from, "getObjects:andKeys:count:")) {
        ask<void>(from, MLR_SEL("getObjects:andKeys:count:"), values.data(), keys.data(), n);
    } else if (n != 0) {
        void* const walk = ask(from, MLR_SEL("keyEnumerator"));
        for (uint64_t i = 0; i < n && (keys[i] = ask(walk, MLR_SEL("nextObject"))); ++i) {
            values[i] = ask(from, MLR_SEL("objectForKey:"), keys[i]);
        }
    }
    for (uint64_t i = 0; i < n; ++i) {
        if (keys[i] && values[i]) dict_put(d, object_key(d->kv, keys[i]), values[i], keys[i]);
    }
    return d;
}
void* copy_foreign_set(const void* from, bool editable) {
    std::vector<void*> objects;
    void* const walk = ask(from, MLR_SEL("objectEnumerator"));
    while (void* o = ask(walk, MLR_SEL("nextObject"))) objects.push_back(o);
    return set_of_objects(objects, editable);
}
CFDataObj* copy_foreign_data(const void* from, bool editable) {
    auto* d = static_cast<CFDataObj*>(objc::alloc_object(editable ? g_cls_nsmutable_data : g_cls_nsdata, sizeof(CFDataObj)));
    const uint64_t n = ask<uint64_t>(from, MLR_SEL("length"));
    const auto* const at = n ? ask<const uint8_t*>(from, MLR_SEL("bytes")) : nullptr;
    new (&d->bytes) std::vector<uint8_t>();
    if (at) d->bytes.assign(at, at + n);
    objc::set_object_dtor(d, &cf_data_obj_dtor);
    return d;
}
bool foreign_number(const void* n, CfNumberValue* out) {
    const char* const type = ask<const char*>(n, MLR_SEL("objCType"));
    alignas(16) uint8_t raw[16] = {};
    ask<void>(n, MLR_SEL("getValue:"), static_cast<void*>(raw));
    const auto read = [&]<typename T>(T v) {
        std::memcpy(&v, raw, sizeof(v));
        *out = CfNumberValue{static_cast<int64_t>(v), static_cast<double>(v), std::is_floating_point_v<T>,
                             std::is_unsigned_v<T> && sizeof(T) == 8};
        return true;
    };
    switch (type ? type[0] : 0) {
        case 'B': case 'C': return read(uint8_t{});
        case 'c': return read(int8_t{});
        case 's': return read(int16_t{});
        case 'S': return read(uint16_t{});
        case 'i': return read(int32_t{});
        case 'I': return read(uint32_t{});
        case 'l': case 'q': return read(int64_t{});
        case 'L': case 'Q': return read(uint64_t{});
        case 'f': return read(float{});
        case 'd': return read(double{});
        default: return false;
    }
}

// An object of ours, +1, that holds what the foreign `obj` does; nullptr for one that is not foreign.
void* own_copy(const void* obj, bool editable) {
    if (!obj || !objc::is_foreign(obj)) return nullptr;
    if (instance_of(obj, g_cls_nsstring)) {
        return make_string_of_class(editable ? g_cls_nsmutablestring : g_cls_nsstring, foreign_string(obj));
    }
    if (instance_of(obj, g_cls_nsarray)) return copy_foreign_array(obj, editable);
    if (instance_of(obj, g_cls_nsdict)) return copy_foreign_dictionary(obj, editable);
    if (instance_of(obj, g_cls_nsdata)) return copy_foreign_data(obj, editable);
    if (is_set(obj)) return copy_foreign_set(obj, editable);
    if (instance_of(obj, g_cls_nsnumber)) {
        CfNumberValue v;
        foreign_number(obj, &v);
        return new_number(v.i, v.f, v.is_float);
    }
    if (instance_of(obj, g_cls_nserror)) {
        return make_error(ask(obj, MLR_SEL("domain")), ask<int64_t>(obj, MLR_SEL("code")), ask(obj, MLR_SEL("userInfo")));
    }
    return nullptr;
}

// `made` (+1, taken over) lives until the thread's pool goes: for what points into it. In every program, also where an
// autorelease of our containers is not honoured (objc::set_pool_managed).
void keep_until_pool(void* made) {
    struct HeldObj : objc::ObjcObject {
        void* made;
    };
    static objc::ObjcClass* const s_cls = [] {
        auto* c = objc::register_class("MLRHeldUntilPool", objc::lookup_class("NSObject"), sizeof(HeldObj));
        objc::set_pool_managed(c, true);
        return c;
    }();
    auto* h = static_cast<HeldObj*>(objc::alloc_object(s_cls, sizeof(HeldObj)));
    h->made = made;
    objc::set_object_dtor(h, +[](objc::ObjcObject* o) {
        objc::release_object(static_cast<objc::ObjcObject*>(static_cast<HeldObj*>(o)->made));
    });
    objc::autorelease_object(h);
}
// A container made for the call that asked for it (-arrayByAddingObject:). The pool has it in a program with Swift's
// libraries; elsewhere it goes by its class, as ever (ObjcClass::pool_managed).
void* handed_out(objc::ObjcObject* made) { return objc::raw_class_identity() ? objc::autorelease_made(made) : objc::autorelease_object(made); }
// The text as a C string: the one the string has itself, or nullptr.
const char* foreign_own_c_string(const void* s) {
    uint64_t n = 0;
    return objc::has_own_method(s, "_fastUTF8StringContents:utf8Length:")
               ? ask<const char*>(s, MLR_SEL("_fastUTF8StringContents:utf8Length:"), int8_t{1}, &n)
               : nullptr;
}
// The same, or a copy that stays until the pool goes, as Foundation's -UTF8String promises.
const char* foreign_c_string(const void* s) {
    if (const char* const at = foreign_own_c_string(s)) return at;
    CFStringObj* const copy = make_nsstring(foreign_string(s));
    keep_until_pool(copy);
    return copy->utf8.c_str();
}

// --- An argument ----------------------------------------------------------------------------------------------------------
template <typename T>
struct StorageOf;
template <>
struct StorageOf<CFArrayObj> {
    static bool plain(const objc::ObjcClass* isa) { return isa == g_cls_nsarray || isa == g_cls_nsmutable_array; }
    static bool kind(const void* obj) { return instance_of(obj, g_cls_nsarray); }
};
template <>
struct StorageOf<CFDictObj> {
    static bool plain(const objc::ObjcClass* isa) { return isa == g_cls_nsdict || isa == g_cls_nsmutable_dict; }
    static bool kind(const void* obj) { return instance_of(obj, g_cls_nsdict); }
};
template <>
struct StorageOf<CFDataObj> {
    static bool plain(const objc::ObjcClass* isa) { return isa == g_cls_nsdata || isa == g_cls_nsmutable_data; }
    static bool kind(const void* obj) { return instance_of(obj, g_cls_nsdata); }
};
template <>
struct StorageOf<SetObj> {
    static bool plain(const objc::ObjcClass* isa) { return isa == set_class(false) || isa == set_class(true); }
    static bool kind(const void* obj) { return is_set(obj); }
};
template <typename T>
bool is_foreign_storage(const void* obj) {
    if (!objc::foreign_seen()) [[likely]] return false;
    if (!obj || !plausible_object(obj) || StorageOf<T>::plain(static_cast<const objc::ObjcObject*>(obj)->isa)) [[likely]] return false;
    return objc::is_foreign(obj) && StorageOf<T>::kind(obj);
}
// `obj` as the structure T while this lives: itself, or a copy of a foreign one. What a method keeps of it are the items,
// never the structure, so nothing outlives the copy. Any other object goes through as it is: the caller has asked for
// its kind, or will.
template <typename T>
class Readable {
public:
    explicit Readable(const void* obj) : obj_(static_cast<T*>(const_cast<void*>(obj))) {
        if (!is_foreign_storage<T>(obj)) [[likely]] return;
        if (void* const copy = own_copy(obj, false)) {
            obj_ = static_cast<T*>(copy);
            made_ = true;
        }
    }
    ~Readable() {
        if (made_) [[unlikely]] objc::release_object(reinterpret_cast<objc::ObjcObject*>(obj_));
    }
    Readable(const Readable&) = delete;
    Readable& operator=(const Readable&) = delete;
    operator T*() const { return obj_; }
    T* operator->() const { return obj_; }

private:
    T* obj_;
    bool made_ = false;
};

// --- The receiver ---------------------------------------------------------------------------------------------------------
class ForeignReceiver {
public:
    ForeignReceiver(void* self, bool edits) : self_(self), copy_(own_copy(self, edits)) {
        if (copy_ && edits) before_ = Before(copy_);
    }
    ~ForeignReceiver() {
        if (copy_) objc::release_object(static_cast<objc::ObjcObject*>(copy_));
    }
    ForeignReceiver(const ForeignReceiver&) = delete;
    ForeignReceiver& operator=(const ForeignReceiver&) = delete;
    void* copy() const { return copy_; }
    void hold() { keep_until_pool(std::exchange(copy_, nullptr)); }
    void write_back();

private:
    struct Before {  // what the copy held; the receiver still holds the objects
        std::vector<void*> items;
        DictStore entries;
        std::vector<uint8_t> bytes;
        std::string text;
        Before() = default;
        explicit Before(const void* copy);
    };
    bool can(const char* sel) const;
    void* self_;
    void* copy_;
    Before before_;
};
ForeignReceiver::Before::Before(const void* copy) {
    switch (cf_kind_of(copy)) {
        case CfKind::kArray: items = static_cast<const CFArrayObj*>(copy)->items; break;
        case CfKind::kDictionary: entries = static_cast<const CFDictObj*>(copy)->kv; break;
        case CfKind::kData: bytes = static_cast<const CFDataObj*>(copy)->bytes; break;
        case CfKind::kString: text = static_cast<const CFStringObj*>(copy)->utf8; break;
        default:
            if (is_set(copy)) items = objects_in_set(copy);
            break;
    }
}
// Only a method of the class itself: one it gets from us would come back here.
bool ForeignReceiver::can(const char* sel) const {
    if (objc::has_own_method(self_, sel)) return true;
    cf_log_once_per_class("A mutable container of the program's own without a primitive for changing it (left as it is)", self_, nullptr);
    return false;
}
// The changes a method of ours has made to the copy, made to the receiver through the primitives of its mutable class.
void ForeignReceiver::write_back() {
    switch (cf_kind_of(copy_)) {
        case CfKind::kArray: {
            const std::vector<void*> &was = before_.items, &now = static_cast<CFArrayObj*>(copy_)->items;
            size_t head = 0, tail = 0;
            const size_t shorter = std::min(was.size(), now.size());
            while (head < shorter && was[head] == now[head]) ++head;
            while (tail < shorter - head && was[was.size() - 1 - tail] == now[now.size() - 1 - tail]) ++tail;
            if (head + tail < was.size() && can("removeObjectAtIndex:")) {
                for (uint64_t i = was.size() - tail; i-- > head;) ask<void>(self_, MLR_SEL("removeObjectAtIndex:"), i);
            }
            if (head + tail < now.size() && can("insertObject:atIndex:")) {
                for (uint64_t i = head; i < now.size() - tail; ++i) ask<void>(self_, MLR_SEL("insertObject:atIndex:"), now[i], i);
            }
            break;
        }
        case CfKind::kDictionary: {
            const DictStore &was = before_.entries, &now = static_cast<CFDictObj*>(copy_)->kv;
            const auto with_key = [](const DictStore& in, const std::string& k, const auto& use) {
                void* const key = key_object(in, k);
                use(key);
                if (key_is_made(key)) objc::release_object(static_cast<objc::ObjcObject*>(key));
            };
            for (const auto& [k, v] : was) {
                if (now.count(k) != 0 || !can("removeObjectForKey:")) continue;
                with_key(was, k, [&](void* key) { ask<void>(self_, MLR_SEL("removeObjectForKey:"), key); });
            }
            for (const auto& [k, v] : now) {
                const auto old = was.find(k);
                if ((old != was.end() && old->second == v) || !can("setObject:forKey:")) continue;
                with_key(now, k, [&](void* key) { ask<void>(self_, MLR_SEL("setObject:forKey:"), v, key); });
            }
            break;
        }
        case CfKind::kData: {
            const auto& now = static_cast<CFDataObj*>(copy_)->bytes;
            if (now == before_.bytes || !can("setLength:") || !can("mutableBytes")) break;
            ask<void>(self_, MLR_SEL("setLength:"), static_cast<uint64_t>(now.size()));
            if (!now.empty()) std::memcpy(ask(self_, MLR_SEL("mutableBytes")), now.data(), now.size());
            break;
        }
        case CfKind::kString: {
            if (static_cast<CFStringObj*>(copy_)->utf8 == before_.text || !can("replaceCharactersInRange:withString:")) break;
            ask<void>(self_, MLR_SEL("replaceCharactersInRange:withString:"), ItemRange{0, ask<uint64_t>(self_, MLR_SEL("length"))}, copy_);
            break;
        }
        default: {
            if (!is_set(copy_)) break;
            const std::vector<void*> now = objects_in_set(copy_);
            for (void* o : before_.items) {
                if (std::find(now.begin(), now.end(), o) == now.end() && can("removeObject:")) ask<void>(self_, MLR_SEL("removeObject:"), o);
            }
            for (void* o : now) {
                if (std::find(before_.items.begin(), before_.items.end(), o) == before_.items.end() && can("addObject:")) {
                    ask<void>(self_, MLR_SEL("addObject:"), o);
                }
            }
            break;
        }
    }
}

// The primitives a mutable class changes itself by.
constexpr std::string_view kEditing[] = {
    "insertObject:atIndex:", "removeObjectAtIndex:", "addObject:", "removeObject:", "removeLastObject", "replaceObjectAtIndex:withObject:",
    "setObject:forKey:", "removeObjectForKey:", "setLength:", "mutableBytes", "replaceCharactersInRange:withString:"};
// A class that has none of them answers for its items, and maybe counts who asks, but they are with us: a change is made there.
bool edits_itself(const void* self) {
    return std::any_of(std::begin(kEditing), std::end(kEditing), [&](std::string_view sel) { return objc::has_own_method(self, sel.data()); });
}
template <typename R, typename S, typename... A>
R in_our_storage(S self, objc::SEL op, A... args) {
    const objc::IMP own = objc::storage_method(self, op);
    return own ? reinterpret_cast<R (*)(S, objc::SEL, A...)>(own)(self, op, args...) : R();
}

// What stands in for a method of ours: the same message to a copy.
template <bool kEdits, typename R, typename S, typename... A>
R foreign_call(S self, objc::SEL op, A... args) {
    if (kEdits && !edits_itself(self)) return in_our_storage<R, S, A...>(self, op, args...);
    ForeignReceiver receiver(const_cast<void*>(static_cast<const void*>(self)), kEdits);
    if (!receiver.copy()) return in_our_storage<R, S, A...>(self, op, args...);  // it has our structure after all
    if constexpr (std::is_void_v<R>) {
        ask<R>(receiver.copy(), op, args...);
        if constexpr (kEdits) receiver.write_back();
        if (std::strstr(op, "andKeys:")) receiver.hold();  // the key objects it gives out are the copy's
    } else {
        const R result = ask<R>(receiver.copy(), op, args...);
        if constexpr (kEdits) receiver.write_back();
        if constexpr (std::is_pointer_v<R>) {
            // A pointer into the copy, the copy itself, or an enumerator, which walks what it was asked for.
            constexpr bool kInner = !std::is_same_v<R, void*>;
            if (result && (kInner || result == receiver.copy() || std::strstr(op, "numerator"))) receiver.hold();
        }
        return result;
    }
}
// One of kEditing. A foreign class has most of them; one it left out goes through a copy like any other method. For one it
// has, the message came by [super ...]: that means the storage here.
template <typename R, typename S, typename... A>
R foreign_edit(S self, objc::SEL op, A... args) {
    if (!objc::has_own_method(self, op)) return foreign_call<true, R, S, A...>(self, op, args...);
    return in_our_storage<R, S, A...>(self, op, args...);
}
// -copy / -mutableCopy and the forms with a zone: the class's own where it has one.
void* foreign_copy(void* self, objc::SEL op, void* zone) {
    const bool editable = op[0] == 'm';
    const char* const own = editable ? "mutableCopyWithZone:" : "copyWithZone:";
    if (std::strcmp(op, own) != 0 && objc::has_own_method(self, own)) return ask(self, objc::register_selector(own), static_cast<void*>(nullptr));
    if (void* const copy = own_copy(self, editable)) return copy;
    const objc::IMP ours = objc::storage_method(self, op);
    return ours ? reinterpret_cast<void* (*)(void*, objc::SEL, void*)>(ours)(self, op, zone) : nullptr;
}
// A for-in loop: walks a copy that is made at its start and kept in the last word of the loop's state.
uint64_t foreign_walk(void* self, objc::SEL op, void* state, void** room, uint64_t n) {
    auto* const words = static_cast<uint64_t*>(state);  // state, items, mutations, extra[5]
    if (!words) return 0;
    if (words[0] == 0) {
        void* const copy = own_copy(self, false);
        if (!copy) {
            const objc::IMP ours = objc::storage_method(self, op);
            return ours ? reinterpret_cast<uint64_t (*)(void*, objc::SEL, void*, void**, uint64_t)>(ours)(self, op, state, room, n) : 0;
        }
        keep_until_pool(copy);
        words[7] = reinterpret_cast<uint64_t>(copy);
    }
    return ask<uint64_t>(objc::is_foreign(self) ? reinterpret_cast<void*>(words[7]) : self, op, state, room, n);
}

// --- Registration -----------------------------------------------------------------------------------------------------------
template <typename T>
inline constexpr bool kIsContainer = std::is_same_v<T, CFArrayObj*> || std::is_same_v<T, CFDictObj*> ||
                                     std::is_same_v<T, CFDataObj*> || std::is_same_v<T, SetObj*>;
template <typename T>
decltype(auto) readable(std::type_identity_t<T>& arg) {
    if constexpr (kIsContainer<T>) return Readable<std::remove_pointer_t<T>>(arg);
    else return static_cast<T&&>(arg);
}
struct Adapters {  // for a foreign receiver of a method that reads, that changes, and that is one of kEditing
    objc::IMP reads = nullptr, edits = nullptr, primitive = nullptr;
};
// F: a function object without state that answers the method's function, so that the reader in front can call it directly.
template <typename F, typename Fn>
struct MethodOf {  // a function with a variable number of arguments: as it is
    static objc::IMP own() { return reinterpret_cast<objc::IMP>(F{}()); }
    static Adapters adapters() { return {}; }
};
template <typename F, typename R, typename S, typename... A>
struct MethodOf<F, R (*)(S, objc::SEL, A...)> {
    static R reading(S self, objc::SEL op, A... args) { return F{}()(self, op, readable<A>(args)...); }
    static objc::IMP own() {
        if constexpr ((kIsContainer<A> || ...)) return reinterpret_cast<objc::IMP>(&reading);
        else return reinterpret_cast<objc::IMP>(F{}());
    }
    static Adapters adapters() {
        return {reinterpret_cast<objc::IMP>(&foreign_call<false, R, S, A...>), reinterpret_cast<objc::IMP>(&foreign_call<true, R, S, A...>),
                reinterpret_cast<objc::IMP>(&foreign_edit<R, S, A...>)};
    }
};
// The method as registered, and its adapter for the classes whose methods read a structure.
void put_container_method(objc::ObjcClass* cls, const char* sel, objc::IMP own, const Adapters& by) {
    objc::register_method(cls, sel, own);
    const bool changes = cls == g_cls_nsmutablestring || cls == g_cls_nsmutable_data || cls == g_cls_nsmutable_array ||
                         cls == g_cls_nsmutable_dict || cls == set_class(true);
    if (!by.reads || !(changes || !cls->primitives.empty())) return;
    const std::string_view name(sel);
    const bool copies = name == "copy" || name == "mutableCopy" || name == "copyWithZone:" || name == "mutableCopyWithZone:";
    if (cls == g_cls_nsstring && !copies) return;  // its methods read any kind of string (cf_string_utf8)
    if (name.rfind("init", 0) == 0) return;  // of an object that is being made: it has our structure or will not ask
    // The cluster's primitives: a foreign class has them all, and [super ...] from them means the storage here.
    if (std::any_of(cls->primitives.begin(), cls->primitives.end(), [&](objc::SEL p) { return name == p; })) return;
    objc::IMP adapter = changes ? by.edits : by.reads;
    if (changes && std::find(std::begin(kEditing), std::end(kEditing), name) != std::end(kEditing)) {
        adapter = by.primitive;
    } else if (copies) {
        adapter = reinterpret_cast<objc::IMP>(&foreign_copy);
    } else if (name == "countByEnumeratingWithState:objects:count:") {
        adapter = reinterpret_cast<objc::IMP>(&foreign_walk);
    }
    objc::set_foreign_method(cls, sel, own, adapter);
}
template <typename F>
void container_method(objc::ObjcClass* cls, const char* sel, F) {
    using Method = MethodOf<F, decltype(F{}())>;
    if (cls) put_container_method(cls, sel, Method::own(), Method::adapters());
}
// Of a class that is no container, or a class method: only its arguments may be foreign.
template <typename F>
objc::IMP reading_containers(F) {
    return MethodOf<F, decltype(F{}())>::own();
}
#define MLR_CONTAINER_FN(...) [] { return __VA_ARGS__; }
#define MLR_CONTAINER_METHOD(cls, sel, ...) container_method(cls, sel, MLR_CONTAINER_FN(__VA_ARGS__))
#define MLR_READING_CONTAINERS(...) reading_containers(MLR_CONTAINER_FN(__VA_ARGS__))
